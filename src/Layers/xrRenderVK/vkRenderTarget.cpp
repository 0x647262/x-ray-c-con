// vkRenderTarget.cpp - VK_RenderTargets (attachment image storage behind the
// ID3DRenderTargetView alias) and VK_RenderScope (the one open
// vkCmdBeginRendering scope). Contracts and rationale are in vkRenderTarget.h;
// this file is the implementation.
//
// The invariant that catches people: an attachment set IS a scope, so changing
// targets ends one scope and begins another, and layout transitions are only
// legal at that boundary. Everything follows from it.
//
// - Set() is where a target moves between attachment and shader-read layout.
//   Nothing else may transition a target while a scope is open.
// - ClearNextOpen/ClearDepthNextOpen only ARM a load op. It is consumed by the
//   next Set(), which only happens when something actually binds and draws - a
//   pass that draws nothing leaves the flag armed for whatever opens next and
//   keeps the previous frame's content. Callers that must clear regardless
//   force the scope open with no draw (CBackend::set_RT_apply).
// - Every scope open or close bumps Generation(); the draw path memoises
//   command-buffer state and discards the memo when that changes, so any code
//   that ends a scope by hand must go through End()/Set() rather than calling
//   vkCmdEndRendering directly.

#include "stdafx.h"
#include "vkRenderTarget.h"
#include "vkConstantRing.h"
#include "vkDraw.h"
#include "vkLog.h"
#include "../xrRender/RenderDebug.h"

#include <algorithm>
#include <cstring>

VK_RenderTargets RenderTargetsVK;
VK_RenderScope RenderScopeVK;

//	See this function's declaration in vkRenderTarget.h for why it exists.
//	Static literal table, same shape as the interned
//	PassCost table it feeds: fixed strings so each slot's PassCost row is
//	stable across frames (a name built fresh every call would hash to a new
//	bucket and claim a new row every frame, saturating the table in seconds).
LPCSTR VK_SpotSmapSlotName(u32 slot0based)
{
	static const LPCSTR names[8] = {
		"spot smap begin 0", "spot smap begin 1", "spot smap begin 2", "spot smap begin 3",
		"spot smap begin 4", "spot smap begin 5", "spot smap begin 6", "spot smap begin 7",
	};
	return (slot0based < 8) ? names[slot0based] : "spot smap begin";
}

static BOOL r5_format_has_stencil_rt(VkFormat f)
{
	return f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT ||
		f == VK_FORMAT_D32_SFLOAT_S8_UINT || f == VK_FORMAT_S8_UINT;
}

static VkImageAspectFlags r5_aspect_of(VkFormat f)
{
	switch (f)
	{
	case VK_FORMAT_D16_UNORM:
	case VK_FORMAT_D32_SFLOAT:
	case VK_FORMAT_X8_D24_UNORM_PACK32:
		return VK_IMAGE_ASPECT_DEPTH_BIT;
	case VK_FORMAT_D16_UNORM_S8_UINT:
	case VK_FORMAT_D24_UNORM_S8_UINT:
	case VK_FORMAT_D32_SFLOAT_S8_UINT:
		return VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
	case VK_FORMAT_S8_UINT:
		return VK_IMAGE_ASPECT_STENCIL_BIT;
	default:
		return VK_IMAGE_ASPECT_COLOR_BIT;
	}
}

// ---------------------------------------------------------------------------
//	Debug names and pass labels go through HWVK.SetObjectName / LabelBegin /
//	LabelEnd (vkRenderDebug.cpp). VK_EXT_debug_utils is enabled whenever markers
//	are wanted (RenderDebug::MarkersEnabled()), not only under validation, so
//	RenderDoc / Nsight see the pass hierarchy without the validation overhead.
//	What it buys under validation too: the layer copies the active
//	command-buffer label region and the bound objects' names into every message
//	it reports, so a draw-time complaint names the pass and the target instead
//	of a bare handle.
//
//	Names one object with the target name its creator already carries - the
//	same string DumpTargets and the create lines below print, so a layer
//	message joins to them by name with no translation.
static void r5_debug_object_name(VkObjectType type, u64 handle, LPCSTR name)
{
	HWVK.SetObjectName(type, handle, name);
}
// ---------------------------------------------------------------------------
// DumpTargets() support: bytes/texel for the small, FIXED set of formats a
// render target can carry - see r5_d3dfmt_to_vk (vkSH_RT.cpp) for the full
// D3DFORMAT->VkFormat table this mirrors. Deliberately separate from
// vkTexture.cpp's own r5_texel_size/r5_block_size: those cover loaded-asset
// formats (BC*, RGBA8, HDR16/32) with no entry for a depth/stencil or
// single/dual-channel float format a target carries, and reaching into that
// file-local static hoping every future target format lands in both
// switches identically is worse than the handful of duplicated colour cases
// below. No symbolic VkFormat name table exists anywhere in this file or
// vkSH_RT.cpp - DumpTargets() below reports the numeric VkFormat alone
// rather than inventing one.
//
// DEPTH/STENCIL SIZE IS A STATED ASSUMPTION, NOT A MEASUREMENT. The Vulkan
// spec does not require a combined depth/stencil format's D and S
// components to be tightly packed or contiguous - an implementation may pad
// either aspect, or store them as two separate planes. VK_FORMAT_D24_UNORM_
// S8_UINT is assumed here at its natural 4 B/texel (24+8 bits, the packing
// every desktop driver observed for this port uses). VK_FORMAT_D32_SFLOAT_
// S8_UINT - HWVK.depth_stencil_format's default, before the D24 fallback -
// is assumed at 8 B/texel: 4 B depth + 1 B stencil, padded by the
// implementation to an 8-byte-aligned texel (the layout every desktop
// driver observed for this port uses), NOT the naive 5 B the two
// components sum to unpadded. Neither assumption is provable from the
// Vulkan API alone. DumpTargets() below reports this dimension-derived
// figure ALONGSIDE Record::alloc_bytes - VMA's own vmaGetAllocationInfo
// size, captured at Create()/Create3D() time, which reflects whatever the
// driver actually did - labelled, rather than trusting the assumption
// silently.
static u32 r5_rt_texel_size(VkFormat f)
{
	switch (f)
	{
	case VK_FORMAT_R8_UNORM:
		return 1;
	case VK_FORMAT_R8G8_SNORM:
	case VK_FORMAT_R16_SFLOAT:
	case VK_FORMAT_D16_UNORM:
		return 2;
	case VK_FORMAT_B8G8R8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_R8G8B8A8_SNORM:
	case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
	case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
	case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
	case VK_FORMAT_R32_SFLOAT:
	case VK_FORMAT_R16G16_UNORM:
	case VK_FORMAT_R16G16_SFLOAT:
	case VK_FORMAT_X8_D24_UNORM_PACK32:
	case VK_FORMAT_D32_SFLOAT:
	case VK_FORMAT_D24_UNORM_S8_UINT: // ASSUMPTION - see comment above
		return 4;
	case VK_FORMAT_R16G16B16A16_UNORM:
	case VK_FORMAT_R16G16B16A16_SFLOAT:
	case VK_FORMAT_D32_SFLOAT_S8_UINT: // ASSUMPTION - see comment above
		return 8;
	case VK_FORMAT_R32G32B32A32_SFLOAT:
		return 16;
	default:
		return 0; // unmapped: reported as 0 B, never a guess
	}
}

// Family classification for DumpTargets() - derived from the target's own
// registry NAME (an r2_RT_* constant or a "$user$..." literal - see
// r5_rendertarget.cpp and xrRenderPC_R4/r2_types.h), NEVER a hardcoded size
// or dimension table: a shadow bucket's SIZE is exactly the thing under
// investigation (spot/point buckets run 768/1024/1280/1536, sun cascades
// track o.smapsize), so classifying by size would beg the question this
// dump exists to answer.
//
// Substring match, checked in this order (spot/point/rain before the more
// generic "smap_" substring, which all three would otherwise also match),
// against the literal names r5_rendertarget.cpp actually creates:
//   - "spot_smap"  -> per-light spot shadow bucket ($user$spot_smap_%u)
//   - "point_smap" -> per-face point shadow bucket ($user$point_smap_%u_%u)
//   - "rain_smap"  -> the rain shelter shadow map ($user$rain_smap) - NOT
//     "$user$rain_patch", an unrelated colour scratch buffer this
//     deliberately does not match
//   - "smap_depth" or "smap_minmax" -> sun cascades (r2_RT_smap_depth =
//     "$user$smap_depth", its "_1"/"_2" cascade suffixes) plus their minmax
//     reduction, which is its OWN "$user$smap_minmax" literal
//     (r5_rendertarget.cpp), not the r2_RT_smap_depth_minmax macro - that
//     macro is declared in r2_types.h but this file does not call it, so
//     matching only "smap_depth" would silently drop the minmax target into
//     "other".
//   - an EXACT-name G-buffer set: CRenderTarget's own base-pass MRT members
//     (position/albedo/heat/depth/motion-vectors) - exact match, same idiom
//     vkTexture.cpp's r5_create2d_tier uses for its own small literal set,
//     because a substring match on "depth" would also catch every shadow
//     depth target already classified above
//   - "bloom" substring -> the HDR/bloom chain (r2_RT_bloom1/2, every
//     ssfx_bloom* stage, pp_bloom)
//   - everything else -> "other"
enum class ER5RTFamily
{
	SunCascade,
	Rain,
	SpotBucket,
	PointBucket,
	GBuffer,
	HdrBloom,
	Other,
	Count
};

static ER5RTFamily r5_rt_family_of(LPCSTR name)
{
	if (!name || !name[0])
		return ER5RTFamily::Other;
	if (strstr(name, "spot_smap"))
		return ER5RTFamily::SpotBucket;
	if (strstr(name, "point_smap"))
		return ER5RTFamily::PointBucket;
	if (strstr(name, "rain_smap"))
		return ER5RTFamily::Rain;
	if (strstr(name, "smap_depth") || strstr(name, "smap_minmax"))
		return ER5RTFamily::SunCascade;
	if (0 == xr_strcmp(name, "$user$position") || 0 == xr_strcmp(name, "$user$albedo") ||
	    0 == xr_strcmp(name, "$user$heat") || 0 == xr_strcmp(name, "$user$depth") ||
	    0 == xr_strcmp(name, "$user$ssfx_motion_vectors"))
		return ER5RTFamily::GBuffer;
	if (strstr(name, "bloom"))
		return ER5RTFamily::HdrBloom;
	return ER5RTFamily::Other;
}

//	VK_EXT_memory_priority hint for a render-target allocation.
//	VMA only honours VmaAllocationCreateInfo::priority on dedicated
//	allocations and only when the allocator was created with
//	VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT (vkHW.cpp); targets of at
//	least r5_rt_wants_dedicated's threshold are forced dedicated, so they carry
//	it. Smaller ones suballocate from a shared block and inherit that block's
//	priority - they are a few MB in total, so losing the hint there costs
//	nothing next to the fullscreen chain. Left at the 0.0 default the large
//	ones were the first things the driver demoted under VRAM pressure, below
//	textures at 0.5.
//	Shadow targets are re-rendered every frame and tolerate a short stall
//	better than the main frame chain, so they sit just under it.
static float r5_rt_memory_priority(LPCSTR name)
{
	switch (r5_rt_family_of(name))
	{
	case ER5RTFamily::SunCascade:
	case ER5RTFamily::Rain:
	case ER5RTFamily::SpotBucket:
	case ER5RTFamily::PointBucket:
		return 0.9f;
	default:
		return 1.0f;
	}
}

//	Dedicated allocation only where it pays. Every target used to be forced
//	dedicated, which gives each of the dozens of small utility targets (luminance
//	chain, 1x1/64x64 helpers, low-res bloom stages) its own vkAllocateMemory and
//	counts against maxMemoryAllocationCount for no benefit. The fullscreen
//	colour/depth chain, the G-buffer and the large shadow maps are the cases
//	that do gain (driver can place them contiguously and apply the memory
//	priority); a 4 MiB floor (1024x1024 RGBA8) keeps those dedicated - every
//	full-frame target at 1024x1024 or above - while the smaller helper and
//	low-res targets suballocate. An unmapped format (texel size 0) cannot be
//	sized and stays dedicated, and anything the driver itself prefers or
//	requires dedicated is still promoted by VMA on its own.
static bool r5_rt_wants_dedicated(u64 texels, VkFormat format, u32 samples)
{
	constexpr u64 k_dedicated_min_bytes = 4ull << 20;
	const u32 texel_size = r5_rt_texel_size(format);
	if (0 == texel_size)
		return true;
	return texels * texel_size * (samples ? samples : 1) >= k_dedicated_min_bytes;
}

static LPCSTR r5_rt_family_name(ER5RTFamily fam)
{
	switch (fam)
	{
	case ER5RTFamily::SunCascade: return "sun cascade";
	case ER5RTFamily::Rain: return "rain";
	case ER5RTFamily::SpotBucket: return "spot bucket";
	case ER5RTFamily::PointBucket: return "point bucket";
	case ER5RTFamily::GBuffer: return "G-buffer";
	case ER5RTFamily::HdrBloom: return "HDR/bloom chain";
	default: return "other";
	}
}

//	Vulkan 1.2 core (this backend targets 1.3; see vkHW.cpp's device create),
//	queried fresh rather than cached on VK_HW - RT creation is cold-path, so
//	this keeps the one thing that needs it local instead of growing VK_HW's
//	surface for a single caller.
static VkResolveModeFlags r5_depth_resolve_modes()
{
	VkPhysicalDeviceVulkan12Properties p12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
	VkPhysicalDeviceProperties2 props2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &p12};
	vkGetPhysicalDeviceProperties2(HWVK.physical_device, &props2);
	return p12.supportedDepthResolveModes;
}

//	Extent of one mip level: halved per level, never below one texel.
static u32 r5_mip_extent(u32 base, u32 level)
{
	const u32 v = base >> level;
	return v ? v : 1;
}

//	The usage every Create3D volume carries, named once so the capability
//	probe and the image it is meant to validate can never disagree.
//	TRANSFER_DST is what the creation-time zero-clear needs; SAMPLED is what
//	the 3D view is for.
static constexpr VkImageUsageFlags k_3d_target_usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
	VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

VkImageView VK_RenderTargets::Create(LPCSTR debug_name, u32 width, u32 height, VkFormat format,
                                     BOOL depth, BOOL uav, VkSampleCountFlagBits samples, BOOL shadow_map,
                                     u32 mip_levels)
{
	if (0 == width || 0 == height || VK_FORMAT_UNDEFINED == format)
	{
		r5_note_hard_failure("VK RT: bad create params");
		static volatile LONG s_reported_bad_params = 0;
		if (0 == ::InterlockedExchange(&s_reported_bad_params, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK RT: bad create params for '%s' (%ux%u fmt %u)", debug_name, width, height, format);
		return VK_NULL_HANDLE;
	}

	//	A UAV target carries VK_IMAGE_USAGE_STORAGE_BIT, which the format must
	//	support (VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT, plus
	//	shaderStorageImageExtendedFormats for the formats outside the core set:
	//	rgb10a2, r11g11b10f, rg16f, r16f ...). Adding the usage anyway makes
	//	vkCreateImage fail inside the driver or yields an image no storage
	//	descriptor may name, so an unsupported UAV format fails the create
	//	cleanly here and the caller (a bus target, the HDAO path) reports it.
	//	This is deliberately not r5_note_hard_failure: the device is fine.
	if (uav && !HWVK.FormatSupportsStorageImage(format))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "VK RT: '%s' (%ux%u fmt %u) cannot be a UAV target - the format has no storage-image support "
		    "(extended formats %s)",
		    debug_name, width, height, u32(format), HWVK.has_storage_ext_formats ? "enabled" : "not enabled");
		return VK_NULL_HANDLE;
	}

	//	MSAA: probe-and-degrade, same idiom as the
	//	STORAGE_IMAGE format probe in vkTexture.cpp's fallback-texture Init.
	//	Every existing caller passes the default 1x, so `use_samples` is
	//	`samples` unchanged and this whole block is a no-op for them.
	VkSampleCountFlagBits use_samples = samples;
	if (use_samples > VK_SAMPLE_COUNT_1_BIT)
	{
		const VkSampleCountFlags supported = depth
			? HWVK.physical_device_props.limits.framebufferDepthSampleCounts
			: HWVK.physical_device_props.limits.framebufferColorSampleCounts;
		if (!(supported & use_samples))
		{
			if (RenderDebug::Enabled())
				VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				    "VK RT: %ux MSAA unsupported for '%s' (supported mask 0x%X) - degrading to 1x",
				    u32(use_samples), debug_name, supported);
			use_samples = VK_SAMPLE_COUNT_1_BIT;
		}
		else if (depth && !(r5_depth_resolve_modes() & VK_RESOLVE_MODE_SAMPLE_ZERO_BIT))
		{
			//	SAMPLE_ZERO is what the scope switcher below asks for on a
			//	depth resolve (exact depth, not an average - the later
			//	LESSEQUAL test needs a real sample's value). No support means
			//	no way to ever read this target back, so there is no point
			//	creating it multisampled at all.
			if (RenderDebug::Enabled())
				VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
				    "VK RT: no SAMPLE_ZERO depth resolve support for '%s' - degrading to 1x", debug_name);
			use_samples = VK_SAMPLE_COUNT_1_BIT;
		}
	}

	//	The resolve companion is created FIRST, before the multisample image
	//	it will be paired with: on failure this just degrades `use_samples`
	//	back to 1x and the rest of the function runs the plain single-image
	//	path below, rather than leaving a multisample image with no
	//	resolve target and no way anything downstream can ever sample it.
	VkImage resolve_image = VK_NULL_HANDLE;
	VmaAllocation resolve_alloc = VK_NULL_HANDLE;
	u64 resolve_alloc_bytes = 0;
	if (use_samples > VK_SAMPLE_COUNT_1_BIT)
	{
		VkImageCreateInfo rici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
		rici.imageType = VK_IMAGE_TYPE_2D;
		rici.format = format;
		rici.extent = {width, height, 1};
		rici.mipLevels = 1;
		rici.arrayLayers = 1;
		rici.samples = VK_SAMPLE_COUNT_1_BIT;
		rici.tiling = VK_IMAGE_TILING_OPTIMAL;
		rici.usage = VK_IMAGE_USAGE_SAMPLED_BIT |
			VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
			(depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
		if (uav)
			rici.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
		rici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

		VmaAllocationCreateInfo raci{};
		raci.usage = VMA_MEMORY_USAGE_AUTO;
		raci.flags = r5_rt_wants_dedicated(u64(width) * height, format, 1) ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT : 0;
		raci.priority = r5_rt_memory_priority(debug_name);

		if (VK_SUCCESS != vmaCreateImage(HWVK.vma_allocator, &rici, &raci, &resolve_image, &resolve_alloc, nullptr))
		{
			if (RenderDebug::Enabled())
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK RT: resolve image failed for '%s' - degrading to 1x", debug_name);
			use_samples = VK_SAMPLE_COUNT_1_BIT;
			resolve_image = VK_NULL_HANDLE;
			resolve_alloc = VK_NULL_HANDLE;
		}
	}
	if (resolve_alloc != VK_NULL_HANDLE)
	{
		VmaAllocationInfo resolve_info{};
		vmaGetAllocationInfo(HWVK.vma_allocator, resolve_alloc, &resolve_info);
		resolve_alloc_bytes = resolve_info.size;
	}
	const BOOL have_resolve = (VK_NULL_HANDLE != resolve_image);

	//	Mip chain: single-sample colour targets only (a depth target and a
	//	multisample attachment/resolve pair stay one level, same degrade idiom
	//	as the sample count above), clamped to the full chain for the extent -
	//	1 + floor(log2(max(w, h))), the most Vulkan allows for a 2D image.
	u32 levels = 1;
	if (mip_levels > 1 && !depth && !have_resolve && VK_SAMPLE_COUNT_1_BIT == use_samples)
	{
		u32 full = 1;
		for (u32 m = (width > height ? width : height); m > 1; m >>= 1)
			++full;
		levels = (mip_levels < full) ? mip_levels : full;
	}

	Record rec;
	rec.name = debug_name;
	rec.format = format;
	rec.width = width;
	rec.height = height;
	rec.depth = depth;
	rec.shadow_map = depth ? shadow_map : FALSE;
	rec.samples = use_samples;
	rec.mips = levels;
	rec.mips_dirty = (levels > 1) ? TRUE : FALSE;

	VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = format;
	ici.extent = {width, height, 1};
	ici.mipLevels = levels;
	ici.arrayLayers = 1;
	ici.samples = use_samples;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	//	SAMPLED on every target, not just the ones that look like textures:
	//	X-Ray's deferred phases read the whole G-buffer back, including depth.
	//	TRANSFER_SRC/DST on every target too: the exposure instrument reads a
	//	target back with vkCmdCopyImageToBuffer and CRender::RenderToTarget
	//	blits the backbuffer INTO one ($user$ui, the 3D PDA screen). Both are
	//	transfer ops on an image that carried neither bit, which is a usage
	//	violation the validation layers flag and some drivers refuse.
	//	Except when a resolve companion exists: this image is then the
	//	multisample attachment, never sampled or copied directly (nothing in
	//	this shader layer declares sampler2DMS), so it drops SAMPLED and
	//	STORAGE and keeps only what rendering into it actually needs.
	ici.usage = (have_resolve ? 0 : VK_IMAGE_USAGE_SAMPLED_BIT) |
		VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
		(depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
	if (uav && !have_resolve)
		ici.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	//	Attachments are the classic case for a dedicated allocation, and VMA
	//	only makes that call itself for allocations over its heuristic size, so
	//	the large ones ask for it explicitly (see r5_rt_wants_dedicated).
	aci.flags = r5_rt_wants_dedicated(u64(width) * height, format, u32(use_samples)) ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT : 0;
	aci.priority = r5_rt_memory_priority(debug_name);

	if (VK_SUCCESS != vmaCreateImage(HWVK.vma_allocator, &ici, &aci, &rec.image, &rec.alloc, nullptr))
	{
		r5_note_hard_failure("VK RT: vmaCreateImage");
		static volatile LONG s_reported_vma_image = 0;
		if (0 == ::InterlockedExchange(&s_reported_vma_image, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK RT: vmaCreateImage failed for '%s' (%ux%u fmt %u)", debug_name, width, height, format);
		if (have_resolve)
			vmaDestroyImage(HWVK.vma_allocator, resolve_image, resolve_alloc);
		return VK_NULL_HANDLE;
	}

	VmaAllocationInfo alloc_info{};
	vmaGetAllocationInfo(HWVK.vma_allocator, rec.alloc, &alloc_info);
	rec.alloc_bytes = alloc_info.size;

	VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = rec.image;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
	vci.format = format;
	vci.subresourceRange = {r5_aspect_of(format), 0, 1, 0, 1};
	if (VK_SUCCESS != vkCreateImageView(HWVK.device, &vci, nullptr, &rec.view))
	{
		r5_note_hard_failure("VK RT: vkCreateImageView");
		static volatile LONG s_reported_image_view = 0;
		if (0 == ::InterlockedExchange(&s_reported_image_view, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK RT: vkCreateImageView failed for '%s'", debug_name);
		vmaDestroyImage(HWVK.vma_allocator, rec.image, rec.alloc);
		if (have_resolve)
			vmaDestroyImage(HWVK.vma_allocator, resolve_image, resolve_alloc);
		return VK_NULL_HANDLE;
	}

	rec.sampled_view = rec.view;
	if (levels > 1)
	{
		//	The attachment view above covers mip 0 only (a render scope needs
		//	levelCount 1), so a chained target samples through a second view
		//	spanning every level. Failure degrades to the mip-0 view: the
		//	target still samples, just without its chain.
		VkImageViewCreateInfo mci = vci;
		mci.subresourceRange.levelCount = levels;
		VkImageView chain_view = VK_NULL_HANDLE;
		if (VK_SUCCESS == vkCreateImageView(HWVK.device, &mci, nullptr, &chain_view))
			rec.sampled_view = chain_view;
		else
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK RT: mip-chain sampled view failed for '%s', it will sample mip 0 only", debug_name);

		VkFormatProperties fp{};
		vkGetPhysicalDeviceFormatProperties(HWVK.physical_device, format, &fp);
		const VkFormatFeatureFlags blit_need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
		rec.can_blit = (blit_need == (fp.optimalTilingFeatures & blit_need)) ? TRUE : FALSE;
		if (!rec.can_blit)
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "VK RT: format %u of '%s' cannot be blitted, GenerateMips will refuse its chain", format, debug_name);
		rec.blit_linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) ? TRUE : FALSE;
	}
	if (have_resolve)
	{
		//	Full-aspect attachment view on the resolve image - what
		//	VkRenderingAttachmentInfo::resolveImageView binds. A failure here
		//	is treated as a hard create failure rather than a further
		//	degrade: the multisample image above already committed to
		//	dropping SAMPLED, so there is no cheap way back to a plain 1x
		//	target at this point.
		VkImageViewCreateInfo rvci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
		rvci.image = resolve_image;
		rvci.viewType = VK_IMAGE_VIEW_TYPE_2D;
		rvci.format = format;
		rvci.subresourceRange = {r5_aspect_of(format), 0, 1, 0, 1};
		if (VK_SUCCESS != vkCreateImageView(HWVK.device, &rvci, nullptr, &rec.resolve_view))
		{
			r5_note_hard_failure("VK RT: resolve vkCreateImageView");
			static volatile LONG s_reported_resolve_view = 0;
			if (0 == ::InterlockedExchange(&s_reported_resolve_view, 1))
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK RT: resolve view failed for '%s'", debug_name);
			vkDestroyImageView(HWVK.device, rec.view, nullptr);
			vmaDestroyImage(HWVK.vma_allocator, rec.image, rec.alloc);
			vmaDestroyImage(HWVK.vma_allocator, resolve_image, resolve_alloc);
			return VK_NULL_HANDLE;
		}
		rec.resolve_image = resolve_image;
		rec.resolve_alloc = resolve_alloc;
		rec.resolve_alloc_bytes = resolve_alloc_bytes;

		//	Same single-aspect requirement as the plain depth path below,
		//	now applied to the resolve image instead of the attachment image
		//	directly - it is the resolve image whose contents get sampled.
		rec.sampled_view = rec.resolve_view;
		//	A depth-only format (D32_SFLOAT shadow/MSAA depth) already has a
		//	single-aspect resolve view, so no second view is needed.
		if (depth && (r5_aspect_of(format) & VK_IMAGE_ASPECT_STENCIL_BIT))
		{
			VkImageViewCreateInfo dci = rvci;
			dci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
			VkImageView depth_only = VK_NULL_HANDLE;
			if (VK_SUCCESS == vkCreateImageView(HWVK.device, &dci, nullptr, &depth_only))
				rec.sampled_view = depth_only;
			else if (RenderDebug::Enabled())
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK RT: resolve depth-only view failed for '%s', it will not be sampleable", debug_name);
		}
	}
	else if (depth && (r5_aspect_of(format) & VK_IMAGE_ASPECT_STENCIL_BIT))
	{
		//	A combined depth/stencil target needs a second view to be sampleable.
		//	The attachment view above carries DEPTH|STENCIL, and a
		//	combined-image-sampler descriptor rejects any view with more than
		//	one aspect (VUID-VkDescriptorImageInfo-imageView-01976). A
		//	depth-only format (shadow maps) skips this: its attachment view is
		//	already single-aspect, so `sampled_view = view` above stands.
		VkImageViewCreateInfo dci = vci;
		dci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
		if (VK_SUCCESS != vkCreateImageView(HWVK.device, &dci, nullptr, &rec.sampled_view))
		{
			if (RenderDebug::Enabled())
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK RT: depth-only view failed for '%s', it will not be sampleable", debug_name);
			rec.sampled_view = rec.view;
		}
	}

	//	A target is sampleable from the moment it exists, before any phase has
	//	rendered into it: r3 binds the whole G-buffer to shaders that run before
	//	the pass filling it, and D3D11 is happy to sample an untouched target.
	//	Vulkan is not - an image left at UNDEFINED that a descriptor names as
	//	SHADER_READ_ONLY_OPTIMAL is a draw-time error. So it starts in the same
	//	resting layout Transition(..., FALSE) returns it to. The contents are
	//	undefined either way; only the layout has to be legal.
	//	The multisample image itself skips this: nothing ever samples it (see
	//	the SAMPLED-bit note above), so rec.layout stays UNDEFINED and the
	//	first Transition(..., TRUE) call legally moves it straight to
	//	attachment-optimal instead.
	if (have_resolve)
		InitialTransition(rec.resolve_image, rec.format, rec.resolve_layout);
	else
		InitialTransition(rec.image, rec.format, rec.layout, FALSE, levels);

	//	Every handle this record owns carries the target's own name, so a
	//	layer message about it prints '<name>' instead of a handle. Same name
	//	on the image and on its views deliberately: the message already says
	//	which object TYPE it is talking about, and a distinguishing suffix
	//	would mean building a string per target for no added identity.
	r5_debug_object_name(VK_OBJECT_TYPE_IMAGE, u64(uintptr_t(rec.image)), debug_name);
	r5_debug_object_name(VK_OBJECT_TYPE_IMAGE_VIEW, u64(uintptr_t(rec.view)), debug_name);
	if (rec.sampled_view != rec.view)
		r5_debug_object_name(VK_OBJECT_TYPE_IMAGE_VIEW, u64(uintptr_t(rec.sampled_view)), debug_name);
	if (have_resolve)
	{
		r5_debug_object_name(VK_OBJECT_TYPE_IMAGE, u64(uintptr_t(rec.resolve_image)), debug_name);
		r5_debug_object_name(VK_OBJECT_TYPE_IMAGE_VIEW, u64(uintptr_t(rec.resolve_view)), debug_name);
	}

	xrCriticalSectionGuard guard(m_guard);
	m_records[rec.view] = rec;
	m_by_image[rec.image] = rec.view;
	++m_creation_generation;
	//	A freshly created target is about to be bound and drawn into by
	//	future frames, so any later Destroy()/DestroyAll() must re-earn its
	//	idle wait rather than trust one already spent before this image
	//	existed. See m_idle_pending's declaration (vkRenderTarget.h) for the
	//	full contract.
	m_idle_pending = true;
	if (RenderDebug::Enabled())
		VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK RT: '%s' %ux%u fmt %u%s%s%s", debug_name, width, height, format, depth ? " (depth)" : "",
		    have_resolve ? " (MSAA+resolve)" : "", levels > 1 ? " (mip chain)" : "");
	return rec.view;
}

BOOL VK_RenderTargets::Supports3D(VkFormat format, u32 width, u32 height, u32 depth, BOOL need_blend) const
{
	if (0 == width || 0 == height || 0 == depth || VK_FORMAT_UNDEFINED == format)
		return FALSE;

	//	VUID-VkRenderingInfo-layerCount-07817: a layered scope over this volume
	//	asks for `depth` layers. A device whose framebuffer layer limit is below
	//	that could never render every slice, and rendering a prefix of a
	//	simulation volume is worse than not rendering it at all.
	if (depth > HWVK.physical_device_props.limits.maxFramebufferLayers)
		return FALSE;

	VkFormatProperties fp{};
	vkGetPhysicalDeviceFormatProperties(HWVK.physical_device, format, &fp);
	const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
		VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
		VkFormatFeatureFlags(need_blend ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT : 0);
	if (need != (fp.optimalTilingFeatures & need))
		return FALSE;

	//	The COMBINATION, not just the format: 3D plus COLOR_ATTACHMENT is a
	//	legal but uncommon pairing, and the extents a driver allows for it are
	//	lower than the 2D ones - which is why the caller's own dimensions are
	//	checked here rather than assumed to fit.
	VkImageFormatProperties ifp{};
	if (VK_SUCCESS != vkGetPhysicalDeviceImageFormatProperties(HWVK.physical_device, format,
	        VK_IMAGE_TYPE_3D, VK_IMAGE_TILING_OPTIMAL, k_3d_target_usage,
	        VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT, &ifp))
		return FALSE;

	return (width <= ifp.maxExtent.width && height <= ifp.maxExtent.height && depth <= ifp.maxExtent.depth)
		? TRUE : FALSE;
}

BOOL VK_RenderTargets::SupportsColorBlend(VkFormat format) const
{
	if (VK_FORMAT_UNDEFINED == format)
		return FALSE;
	VkFormatProperties fp{};
	vkGetPhysicalDeviceFormatProperties(HWVK.physical_device, format, &fp);
	const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
		VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
	return need == (fp.optimalTilingFeatures & need) ? TRUE : FALSE;
}

VkImageView VK_RenderTargets::Create3D(LPCSTR debug_name, u32 width, u32 height, u32 depth,
                                       VkFormat format, VkImageView* out_sample_view, VkImage* out_image)
{
	if (!out_sample_view || !out_image)
	{
		r5_note_hard_failure("VK RT: Create3D without both out params");
		return VK_NULL_HANDLE;
	}
	*out_sample_view = VK_NULL_HANDLE;
	*out_image = VK_NULL_HANDLE;

	//	Re-asked even of a caller that already gated its whole set on it: this
	//	is the only place that can promise nothing was registered and nothing
	//	leaked when the answer is no.
	if (!Supports3D(format, width, height, depth, FALSE))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK RT: no 3D colour-attachment support for '%s' (%ux%ux%u fmt %u)",
		    debug_name, width, height, depth, format);
		return VK_NULL_HANDLE;
	}

	Record rec;
	rec.name = debug_name;
	rec.format = format;
	rec.width = width;
	rec.height = height;
	rec.layers = depth;
	rec.sampled_view_type = VK_IMAGE_VIEW_TYPE_3D;

	VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	//	VUID-VkImageViewCreateInfo-image-06723: without this flag a 3D image
	//	cannot carry a 2D_ARRAY view at all, so the layered attachment view
	//	below depends on it entirely.
	ici.flags = VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
	ici.imageType = VK_IMAGE_TYPE_3D;
	ici.format = format;
	ici.extent = {width, height, depth};
	ici.mipLevels = 1;
	//	A 3D image has exactly one array layer; its SLICES are what the
	//	attachment view exposes as layers.
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = k_3d_target_usage;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = r5_rt_wants_dedicated(u64(width) * height * depth, format, 1) ? VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT : 0;
	aci.priority = r5_rt_memory_priority(debug_name);

	if (VK_SUCCESS != vmaCreateImage(HWVK.vma_allocator, &ici, &aci, &rec.image, &rec.alloc, nullptr))
	{
		r5_note_hard_failure("VK RT: vmaCreateImage (3D)");
		static volatile LONG s_reported_vma_image_3d = 0;
		if (0 == ::InterlockedExchange(&s_reported_vma_image_3d, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK RT: vmaCreateImage failed for 3D '%s' (%ux%ux%u fmt %u)",
			    debug_name, width, height, depth, format);
		return VK_NULL_HANDLE;
	}

	VmaAllocationInfo alloc_info{};
	vmaGetAllocationInfo(HWVK.vma_allocator, rec.alloc, &alloc_info);
	rec.alloc_bytes = alloc_info.size;

	//	Attachment view: one layer per depth slice, so a layered scope can
	//	address slice N as layer N and a geometry shader's Layer output routes
	//	a primitive there. levelCount MUST be 1
	//	(VUID-VkImageViewCreateInfo-image-04970), and baseArrayLayer/layerCount
	//	are bounded by extent.depth rather than arrayLayers
	//	(VUID-VkImageViewCreateInfo-image-02724, -subresourceRange-02725).
	VkImageViewCreateInfo vci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
	vci.image = rec.image;
	vci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
	vci.format = format;
	vci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, depth};
	if (VK_SUCCESS != vkCreateImageView(HWVK.device, &vci, nullptr, &rec.view))
	{
		r5_note_hard_failure("VK RT: vkCreateImageView (3D attachment)");
		static volatile LONG s_reported_layered_view = 0;
		if (0 == ::InterlockedExchange(&s_reported_layered_view, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK RT: layered attachment view failed for '%s'", debug_name);
		vmaDestroyImage(HWVK.vma_allocator, rec.image, rec.alloc);
		return VK_NULL_HANDLE;
	}

	//	Sample view: the same image as one volume texture. Required, not a
	//	convenience - the 2D_ARRAY view above cannot back a Texture3D sample.
	VkImageViewCreateInfo sci = vci;
	sci.viewType = VK_IMAGE_VIEW_TYPE_3D;
	sci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	if (VK_SUCCESS != vkCreateImageView(HWVK.device, &sci, nullptr, &rec.sampled_view))
	{
		r5_note_hard_failure("VK RT: vkCreateImageView (3D sample)");
		static volatile LONG s_reported_volume_view = 0;
		if (0 == ::InterlockedExchange(&s_reported_volume_view, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK RT: volume sample view failed for '%s'", debug_name);
		vkDestroyImageView(HWVK.device, rec.view, nullptr);
		vmaDestroyImage(HWVK.vma_allocator, rec.image, rec.alloc);
		return VK_NULL_HANDLE;
	}

	//	Sampleable AND zeroed from the moment it exists: same resting-layout
	//	reason as Create's call, plus the defined initial contents a volume
	//	needs (see InitialTransition's declaration).
	InitialTransition(rec.image, rec.format, rec.layout, TRUE);

	//	Same naming contract as Create: image plus both views, one name.
	r5_debug_object_name(VK_OBJECT_TYPE_IMAGE, u64(uintptr_t(rec.image)), debug_name);
	r5_debug_object_name(VK_OBJECT_TYPE_IMAGE_VIEW, u64(uintptr_t(rec.view)), debug_name);
	r5_debug_object_name(VK_OBJECT_TYPE_IMAGE_VIEW, u64(uintptr_t(rec.sampled_view)), debug_name);

	xrCriticalSectionGuard guard(m_guard);
	m_records[rec.view] = rec;
	m_by_image[rec.image] = rec.view;
	++m_creation_generation;
	m_idle_pending = true;
	if (RenderDebug::Enabled())
		VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK RT: '%s' %ux%ux%u fmt %u (3D, %u layers)", debug_name, width, height, depth, format, depth);

	*out_sample_view = rec.sampled_view;
	*out_image = rec.image;
	return rec.view;
}

void VK_RenderTargets::InitialTransition(VkImage image, VkFormat format, VkImageLayout& out_layout,
                                         BOOL zero_first, u32 mips)
{
	//	Load-time one-shot joining the shared upload batch. Allocate, record
	//	and submit are one span under the batch's own guard (the pool is
	//	externally synchronized for recording too); queue_guard is taken only
	//	inside the batch's submit (see vkHW.h), not here. The transition is
	//	never host-waited: every consumer is a later submit on the same
	//	graphics queue, and the barrier below, with UploadConsumerStages() as
	//	its destination scope, orders them after it.
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	if (!HWVK.AllocateUploadCmd(cmd))
		return;

	//	A 3D image's slices are covered by layerCount 1: arrayLayers is 1 for
	//	VK_IMAGE_TYPE_3D and a barrier/clear range counts array layers, not
	//	depth slices. levelCount covers the whole mip chain (1 for every image
	//	but a Create() that asked for one).
	const VkImageSubresourceRange whole = {r5_aspect_of(format), 0, mips, 0, 1};

	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
	b.srcAccessMask = 0;
	b.dstStageMask = HWVK.UploadConsumerStages();
	b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = whole;

	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;

	if (zero_first)
	{
		//	UNDEFINED -> TRANSFER_DST, clear, TRANSFER_DST -> shader-read. The
		//	second barrier is the one declared above, re-aimed at the clear it
		//	now has to wait on rather than at nothing.
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.dstStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
		b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier2(cmd, &di);

		const VkClearColorValue zero{};
		vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &whole);

		b.srcStageMask = VK_PIPELINE_STAGE_2_CLEAR_BIT;
		b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		b.dstStageMask = HWVK.UploadConsumerStages();
		b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
	}
	vkCmdPipelineBarrier2(cmd, &di);

	//	Owns cmd from here on, success or failure: a failed end/submit frees it
	//	inside SubmitUploadCmdAsync, and a successful one recycles it once the
	//	upload timeline passes the submit.
	if (HWVK.SubmitUploadCmdAsync(cmd, nullptr))
		out_layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	else
	{
		r5_note_hard_failure("VK RT: upload submit (initial transition)");
		static volatile LONG s_reported_transition_submit = 0;
		if (0 == ::InterlockedExchange(&s_reported_transition_submit, 1))
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK RT: initial transition submit failed for image %p fmt %u - initial transition skipped",
			    (void*)image, format);
	}
}

void VK_RenderTargets::Destroy(VkImageView view)
{
	if (VK_NULL_HANDLE == view)
		return;
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(view);
	if (it == m_records.end())
		return;
	Record& rec = it->second;
	m_by_image.erase(rec.image);

	//	Retire, never free inline. An immediate vkDestroyImageView/
	//	vmaDestroyImage here would be guarded only by m_idle_pending's
	//	vkDeviceWaitIdle, which guards against a destroy racing SUBMITTED queue
	//	work and does nothing for a destroy racing the CURRENTLY-recording frame
	//	command buffer - that buffer has not been submitted yet, so
	//	vkDeviceWaitIdle has nothing to wait on. A target released mid-frame
	//	(the shadow buckets ensure_spot_smap_size/ensure_point_smap_size used
	//	to destroy()+create() per light now repoint cached buckets instead)
	//	may already be bound into the still-open command buffer by an earlier
	//	pass this same frame - freeing it here corrupts that CB for every
	//	command recorded into it from this point on, through vkEndCommandBuffer
	//	(VUID-vkEndCommandBuffer-commandBuffer-00059).
	//
	//	Retirement is the same shape VK_TextureRegistry::Release()/
	//	CollectGarbage() (vkTexture.cpp) uses for exactly this problem. Keyed to
	//	FrameLoopVK.timeline_next + 1 - the value the CURRENTLY-open frame's own
	//	submit will signal once VK_FrameLoop::EndFrame (vkHW.cpp) actually
	//	submits it - not timeline_next by itself, which until that submit still
	//	holds the LAST frame's already-submitted value and would let
	//	CollectGarbage() below free this the moment that older, unrelated
	//	submission completes, still inside the very frame this Destroy() call is
	//	protecting.
	Retired r;
	r.image = rec.image;
	r.sampled_view = rec.sampled_view;
	r.view = rec.view;
	r.alloc = rec.alloc;
	r.alloc_bytes = rec.alloc_bytes;
	r.resolve_image = rec.resolve_image;
	r.resolve_view = rec.resolve_view;
	r.resolve_alloc = rec.resolve_alloc;
	r.resolve_alloc_bytes = rec.resolve_alloc_bytes;
	r.timeline_value = FrameLoopVK.timeline_next + 1;
	//	The target's initial transition is an asynchronous upload (no host
	//	wait) submitted at or before this value; the free must also wait for
	//	the upload timeline to reach it, as VK_TextureRegistry::Destroy does.
	r.upload_value = HWVK.upload_timeline_next.load();
	m_retired.push_back(r);

	m_records.erase(it);
}

//	The one place both CollectGarbage() and DestroyAll() actually free a
//	retired target's GPU objects.
void VK_RenderTargets::FreeRetired(Retired& r)
{
	if (r.sampled_view != r.view && r.sampled_view != r.resolve_view)
		vkDestroyImageView(HWVK.device, r.sampled_view, nullptr);
	vkDestroyImageView(HWVK.device, r.view, nullptr);
	vmaDestroyImage(HWVK.vma_allocator, r.image, r.alloc);
	if (r.resolve_image != VK_NULL_HANDLE)
	{
		vkDestroyImageView(HWVK.device, r.resolve_view, nullptr);
		vmaDestroyImage(HWVK.vma_allocator, r.resolve_image, r.resolve_alloc);
	}
}

void VK_RenderTargets::CollectGarbage(BOOL force)
{
	//	A force collect frees unconditionally (and may vkDeviceWaitIdle first),
	//	and an open upload batch can still name a retired target (its initial
	//	transition): submit it and wait it out. Before m_guard is taken, so no
	//	upload lock is ever acquired under it.
	if (force)
		HWVK.DrainUploads();
	xrCriticalSectionGuard guard(m_guard);
	if (m_retired.empty())
		return;

	if (force)
	{
		//	Every force caller either already waited the device idle itself
		//	(r5_loader.cpp's level unload, right before its own call) or is
		//	DestroyAll() below, which does the identical m_idle_pending
		//	check - this one is the belt-and-braces case where a target was
		//	retired without either. Latched exactly like the old per-Destroy()
		//	check: first call since the last Create() blocks, not every one.
		if (m_idle_pending)
		{
			vkDeviceWaitIdle(HWVK.device);
			m_idle_pending = false;
		}
		for (Retired& r : m_retired)
			FreeRetired(r);
		m_retired.clear();
		return;
	}

	//	Regular per-frame path: no device-wide wait, ever - the timeline
	//	semaphore already says exactly which retired entries are safe.
	u64 completed = 0, upload_completed = 0;
	vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);
	vkGetSemaphoreCounterValue(HWVK.device, HWVK.upload_timeline, &upload_completed);

	for (u32 i = 0; i < m_retired.size();)
	{
		if (m_retired[i].timeline_value <= completed && m_retired[i].upload_value <= upload_completed)
		{
			FreeRetired(m_retired[i]);
			m_retired[i] = m_retired.back();
			m_retired.pop_back();
		}
		else
			++i;
	}
}

void VK_RenderTargets::Stats(u32& live, u64& live_bytes, u32& retired, u64& retired_bytes) const
{
	xrCriticalSectionGuard guard(m_guard);
	live = u32(m_records.size());
	live_bytes = 0;
	for (const auto& kv : m_records)
		live_bytes += kv.second.alloc_bytes + kv.second.resolve_alloc_bytes;
	retired = u32(m_retired.size());
	retired_bytes = 0;
	for (const Retired& r : m_retired)
		retired_bytes += r.alloc_bytes + r.resolve_alloc_bytes;
}

// Retirement snapshot for the reset-memory record: retire_min/retire_max
// are the smallest/largest Retired::timeline_value this call observed,
// not a byte size. See the declaration (vkRenderTarget.h) for the
// zero-vs-no-retiree contract. One m_guard scope covers both walks,
// same population Stats() sums.
VK_RenderTargets::MemorySnapshot VK_RenderTargets::SnapshotMemory() const
{
	MemorySnapshot snap;
	xrCriticalSectionGuard guard(m_guard);
	snap.live_count = u32(m_records.size());
	for (const auto& kv : m_records)
		snap.live_bytes += kv.second.alloc_bytes + kv.second.resolve_alloc_bytes;

	snap.retired_count = u32(m_retired.size());
	bool any_retired = false;
	for (const Retired& r : m_retired)
	{
		snap.retired_bytes += r.alloc_bytes + r.resolve_alloc_bytes;
		if (!any_retired || r.timeline_value < snap.retire_min)
			snap.retire_min = r.timeline_value;
		if (!any_retired || r.timeline_value > snap.retire_max)
			snap.retire_max = r.timeline_value;
		any_retired = true;
	}
	return snap;
}

u32 VK_RenderTargets::CreationGeneration() const
{
	xrCriticalSectionGuard guard(m_guard);
	return m_creation_generation;
}

// One-shot per-target dump - see the declaration (vkRenderTarget.h) for the
// full contract and re-arm mechanism. Walks the SAME m_records Stats()
// above sums.
void VK_RenderTargets::DumpTargets()
{
	struct DumpRow
	{
		shared_str name;
		ER5RTFamily family = ER5RTFamily::Other;
		u32 width = 0, height = 0, layers = 1, mips = 1;
		VkFormat format = VK_FORMAT_UNDEFINED;
		VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
		VkImageAspectFlags aspect = 0;
		bool has_stencil = false;
		u64 dim_bytes = 0;   // dimension-derived, this file's own formula
		u64 alloc_bytes = 0; // VMA-actual, vmaGetAllocationInfo at creation
	};

	xr_vector<DumpRow> rows;
	u64 family_dim_bytes[size_t(ER5RTFamily::Count)] = {};
	u64 family_alloc_bytes[size_t(ER5RTFamily::Count)] = {};
	u32 family_images[size_t(ER5RTFamily::Count)] = {};
	u64 total_dim_bytes = 0, total_alloc_bytes = 0;
	// Cross-family: how much memory targets carrying a stencil aspect hold
	// cuts ACROSS families (the scene depth target always does; shadow maps
	// only when the device refused the depth-only D32_SFLOAT they ask for),
	// so no single family subtotal above can answer it - see the
	// stencil-aggregate VkLog below for the full reasoning and its caveat.
	u64 stencil_dim_bytes = 0, stencil_alloc_bytes = 0;
	u32 stencil_images = 0;

	{
		xrCriticalSectionGuard guard(m_guard);
		// ONE-SHOT: reserve() to the live record count, same acceptable-
		// allocation reasoning as vkTexture.cpp's DumpByFormat - this walk
		// runs at most once per settled RT population, never per frame.
		rows.reserve(m_records.size());
		for (const auto& kv : m_records)
		{
			const Record& r = kv.second;
			DumpRow row;
			row.name = r.name;
			row.family = r5_rt_family_of(r.name.c_str());
			row.width = r.width;
			row.height = r.height;
			row.layers = r.layers;
			row.mips = r.mips;
			row.format = r.format;
			row.samples = r.samples;
			row.aspect = r5_aspect_of(r.format);
			row.has_stencil = 0 != (row.aspect & VK_IMAGE_ASPECT_STENCIL_BIT);

			// Dimension-derived: texel size * samples * layers * the summed
			// extent of every level (one term for a single-mip target, the
			// only kind apart from a Create() mip chain). PLUS the resolve
			// companion's own single-sample WxH image when one exists
			// (r.resolve_image != VK_NULL_HANDLE) - the multisample
			// attachment and its resolve target are two distinct GPU
			// allocations behind one logical CRT, and counting only one of
			// them would silently undercount the exact MSAA case Create()
			// already supports even though nothing requests it yet.
			const u64 texel = u64(r5_rt_texel_size(r.format));
			u64 level_texels = 0;
			for (u32 level = 0; level < r.mips; ++level)
				level_texels += u64(r5_mip_extent(r.width, level)) * r5_mip_extent(r.height, level);
			u64 dim = texel * level_texels * u64(r.samples) * u64(r.layers);
			if (VK_NULL_HANDLE != r.resolve_image)
				dim += texel * u64(r.width) * u64(r.height); // resolve: always 1x, 1 layer
			row.dim_bytes = dim;
			row.alloc_bytes = r.alloc_bytes + r.resolve_alloc_bytes;

			total_dim_bytes += row.dim_bytes;
			total_alloc_bytes += row.alloc_bytes;
			family_dim_bytes[size_t(row.family)] += row.dim_bytes;
			family_alloc_bytes[size_t(row.family)] += row.alloc_bytes;
			++family_images[size_t(row.family)];
			if (row.has_stencil)
			{
				stencil_dim_bytes += row.dim_bytes;
				stencil_alloc_bytes += row.alloc_bytes;
				++stencil_images;
			}

			rows.push_back(row);
		}
	}

	// Sorted DESCENDING by dimension-derived bytes - same reasoning
	// vkTexture.cpp's DumpByFormat gives for its own descending sort. The RT
	// population is dozens, not thousands, so no line cap is imposed here.
	// Ties (equal dim_bytes - every same-size same-format bucket, e.g. two
	// 1024 spot buckets) fall back to name, so this dump's row order is
	// deterministic across runs rather than inheriting m_records' unordered
	// hash-map iteration order.
	std::sort(rows.begin(), rows.end(),
	    [](const DumpRow& a, const DumpRow& b)
	    {
		    if (a.dim_bytes != b.dim_bytes)
			    return a.dim_bytes > b.dim_bytes;
		    return xr_strcmp(a.name.c_str(), b.name.c_str()) < 0;
	    });

	const u32 n = u32(rows.size());
	for (u32 i = 0; i < n; ++i)
	{
		const DumpRow& row = rows[i];
		const bool has_depth = 0 != (row.aspect & VK_IMAGE_ASPECT_DEPTH_BIT);
		const bool has_stencil = 0 != (row.aspect & VK_IMAGE_ASPECT_STENCIL_BIT);
		const char* aspect_str = (has_depth && has_stencil) ? "depth+stencil"
			: has_depth ? "depth" : has_stencil ? "stencil" : "colour";
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK RT census #%u/%u: %s | '%s' | %ux%u | fmt %u | mips %u | layers %u | %ux MSAA | %s "
		    "| dim %llu B | VMA-actual %llu B",
		    i + 1, n, r5_rt_family_name(row.family), row.name.c_str(), row.width, row.height,
		    u32(row.format), row.mips, row.layers, u32(row.samples), aspect_str,
		    (unsigned long long)row.dim_bytes, (unsigned long long)row.alloc_bytes);
	}

	// Per-family subtotals: an operator answers "are the lazily-created
	// spot/point buckets a large share of RT memory" at a glance, with no
	// arithmetic, by comparing these MB figures directly.
	for (u32 b = 0; b < u32(ER5RTFamily::Count); ++b)
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK RT census subtotal: %s %u images | dim %llu MB | VMA-actual %llu MB",
		    r5_rt_family_name(ER5RTFamily(b)), family_images[b],
		    (unsigned long long)(family_dim_bytes[b] / (1024 * 1024)),
		    (unsigned long long)(family_alloc_bytes[b] / (1024 * 1024)));

	// Cross-family stencil-aspect aggregate - the whole allocation cost of
	// every target whose format carries VK_IMAGE_ASPECT_STENCIL_BIT, sized
	// BOTH ways. This is NOT evidence the stencil aspect goes unused - the
	// render scope DOES bind it (VK_RenderScope::Set sets
	// ri.pStencilAttachment whenever r5_format_has_stencil_rt(m_depth_format)
	// is true, sharing pDepthAttachment's load/store ops except on a shadow
	// map, whose never-read stencil opens DONT_CARE - see that function,
	// this file). What this census cannot do is isolate
	// the S8 plane's OWN cost from the D24/D32 plane it shares a texel with -
	// that is exactly why the dimension-derived figure below is this file's
	// STATED byte-per-texel ASSUMPTION for the combined format (see
	// r5_rt_texel_size), not a separately-measured stencil-plane cost.
	// Compare it against VMA-actual to see whether the assumption over- or
	// under-states what the driver actually allocated.
	VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK RT census stencil aspect: %u images carry a stencil aspect | dim %llu MB | VMA-actual %llu MB",
	    stencil_images, (unsigned long long)(stencil_dim_bytes / (1024 * 1024)),
	    (unsigned long long)(stencil_alloc_bytes / (1024 * 1024)));

	// Grand total, BOTH populations, labelled - never one silently standing
	// in for the other (see r5_rt_texel_size's own comment for why they can
	// legitimately differ on any depth/stencil target). VMA-actual is the
	// SAME formula (alloc_bytes + resolve_alloc_bytes) over the SAME
	// m_records walk Stats() sums for "VK memory attribution"'s own
	// "RT %u live %llu MB" line (vkDraw.cpp) - it reconciles with that
	// figure exactly, not approximately, because both read the one
	// Record::alloc_bytes field captured by vmaGetAllocationInfo at
	// creation. The dimension-derived total does NOT reconcile with it in
	// general - only when every live target's driver-actual allocation
	// happens to match this file's stated depth/stencil-size assumption.
	VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK RT census total: %u images | dimension-derived %llu MB (WxH*texel*samples*layers, "
	    "depth/stencil size ASSUMED - see r5_rt_texel_size) | VMA-actual %llu MB "
	    "(vmaGetAllocationInfo at creation - reconciles exactly with 'VK memory attribution's "
	    "RT live MB, same m_records walk and the same alloc_bytes+resolve_alloc_bytes formula)",
	    n, (unsigned long long)(total_dim_bytes / (1024 * 1024)),
	    (unsigned long long)(total_alloc_bytes / (1024 * 1024)));
}

//	Not a registry view: the only other views bound as attachments are the
//	swapchain's, and they all carry the swapchain format. UNDEFINED for
//	anything else.
static VkFormat r5_swapchain_format_of(VkImageView view)
{
	for (VkImageView v : HWVK.swapchain_views)
		if (v == view)
			return HWVK.swapchain_format;
	return VK_FORMAT_UNDEFINED;
}

VkFormat VK_RenderTargets::FormatOf(VkImageView view) const
{
	if (VK_NULL_HANDLE == view)
		return VK_FORMAT_UNDEFINED;
	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_records.find(view);
		if (it != m_records.end())
			return it->second.format;
	}
	return r5_swapchain_format_of(view);
}

VkImageAspectFlags VK_RenderTargets::AspectOf(VkImageView view) const
{
	return r5_aspect_of(FormatOf(view));
}

VkExtent2D VK_RenderTargets::ExtentOf(VkImageView view) const
{
	if (view != VK_NULL_HANDLE)
	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_records.find(view);
		if (it != m_records.end())
			return {it->second.width, it->second.height};
	}
	//	Not ours, or nothing bound: the swapchain is the only other thing that
	//	ends up as an attachment, and it is the right answer for the base RT.
	return HWVK.swapchain_extent;
}

u32 VK_RenderTargets::LayersOf(VkImageView view) const
{
	if (VK_NULL_HANDLE == view)
		return 1;
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(view);
	//	1 for an unknown view too: a swapchain image is single-layer, and that
	//	is the only other thing bound as an attachment.
	return (it != m_records.end()) ? it->second.layers : 1;
}

VkImageView VK_RenderTargets::SampledViewOf(VkImage image) const
{
	if (VK_NULL_HANDLE == image)
		return VK_NULL_HANDLE;
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_by_image.find(image);
	if (it == m_by_image.end())
		return VK_NULL_HANDLE;

	//	The sampled view, which differs from the attachment view for a depth
	//	target - see the note on Record::sampled_view.
	auto rec = m_records.find(it->second);
	return (rec != m_records.end()) ? rec->second.sampled_view : it->second;
}

VkImageView VK_RenderTargets::StorageViewOf(VkImage image) const
{
	if (VK_NULL_HANDLE == image)
		return VK_NULL_HANDLE;
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_by_image.find(image);
	if (it == m_by_image.end())
		return VK_NULL_HANDLE;
	//	The map's value is the target's own attachment view: mip 0 only, identity
	//	swizzle, the view CRT::pRT hands out.
	auto rec = m_records.find(it->second);
	return (rec != m_records.end() && !rec->second.depth) ? it->second : VK_NULL_HANDLE;
}

VkImageViewType VK_RenderTargets::SampledViewTypeOf(VkImage image) const
{
	if (VK_NULL_HANDLE == image)
		return VK_IMAGE_VIEW_TYPE_MAX_ENUM;
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_by_image.find(image);
	if (it == m_by_image.end())
		return VK_IMAGE_VIEW_TYPE_MAX_ENUM; // not a target of ours
	auto rec = m_records.find(it->second);
	return (rec != m_records.end()) ? rec->second.sampled_view_type : VK_IMAGE_VIEW_TYPE_2D;
}

VkImage VK_RenderTargets::ImageOf(VkImageView view) const
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(view);
	return (it != m_records.end()) ? it->second.image : VK_NULL_HANDLE;
}

//	Source scope for leaving a tracked layout: the stage/access pairs the last
//	writer (or, for SHADER_READ_ONLY, the last readers) of an image resting in
//	that layout used. The layouts a record can rest in are SHADER_READ_ONLY
//	(the resting layout; every stage that can sample it, so a VS/CS reader is
//	ordered before a following attachment/compute write too),
//	COLOR_ATTACHMENT_OPTIMAL / DEPTH_STENCIL_ATTACHMENT_OPTIMAL (a scope wrote
//	it and End() does not transition), GENERAL (a compute write, see
//	TransitionForCompute) and the transfer layouts. UNDEFINED has no prior
//	access. Returns false for any layout this table does not understand; a
//	caller that cannot refuse uses r5_src_scope below instead.
static bool r5_prior_scope(VkImageLayout layout, VkPipelineStageFlags2& stage, VkAccessFlags2& access)
{
	switch (layout)
	{
	case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
		//	Every stage an upload hands a texture to (geometry and tessellation
		//	too), so a GS/DS reader is ordered before a following attachment
		//	or compute write as well.
		stage = HWVK.UploadConsumerStages();
		access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
		return true;
	case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
		stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
		access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
		return true;
	case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
		stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
		access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
		return true;
	case VK_IMAGE_LAYOUT_GENERAL:
		stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		access = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
		return true;
	case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
		stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		access = VK_ACCESS_2_TRANSFER_READ_BIT;
		return true;
	case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
		stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
		return true;
	case VK_IMAGE_LAYOUT_UNDEFINED:
		stage = VK_PIPELINE_STAGE_2_NONE;
		access = VK_ACCESS_2_NONE;
		return true;
	default:
		return false;
	}
}

//	r5_prior_scope with a conservative answer for a layout it does not know:
//	everything before, every prior access - never a narrower mask than needed.
static void r5_src_scope(VkImageLayout layout, VkPipelineStageFlags2& stage, VkAccessFlags2& access)
{
	if (!r5_prior_scope(layout, stage, access))
	{
		stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
		access = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
	}
}

//	The attachment<->shader-read barrier for one image, factored out so the
//	MSAA path can apply it to the resolve image (which behaves exactly like
//	any other single-sample target) without duplicating it, and so a scope
//	switch can collect every image's barrier into one vkCmdPipelineBarrier2.
//	Fills `b` and advances `layout` and returns TRUE, or returns FALSE and
//	leaves `b` untouched when the image is already where it needs to be - so a
//	caller owning N slots of storage needs exactly N, never N+1.
static bool r5_transition_barrier(VkImageMemoryBarrier2& b, VkImage image, VkFormat format, BOOL depth,
                                  VkImageLayout& layout, BOOL to_attachment, BOOL discard_old = FALSE,
                                  u32 mips = 1)
{
	const VkImageLayout want = to_attachment
		? (depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
		: VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	if (layout == want)
		return false;

	b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	if (to_attachment)
	{
		//	From UNDEFINED (first use - incl. the never-sampled MSAA
		//	attachment image, whose only transitions are UNDEFINED->
		//	ATTACHMENT once) there is no prior access to wait on: NONE/0
		//	is the precise source scope, and claiming FRAGMENT/SAMPLED_READ
		//	there was misleading self-documentation (reviewer nit, slice B).
		//	From a real prior layout the source scope is that layout's own
		//	(r5_src_scope): for the SHADER_READ_ONLY resting layout every
		//	stage that can sample it - a vertex or compute reader is a
		//	write-after-read hazard against the attachment write otherwise.
		r5_src_scope(layout, b.srcStageMask, b.srcAccessMask);
		b.dstStageMask = depth
			? (VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT)
			: VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
		b.dstAccessMask = depth
			? VkAccessFlags2(VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT)
			: VkAccessFlags2(VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
	}
	else
	{
		//	Source from the tracked layout (attachment write for the common
		//	case, compute write for GENERAL). Destination: every stage that
		//	can read it - the same set an upload hands its consumers, which
		//	already carries COMPUTE and TRANSFER - with COMPUTE named for the
		//	fluid/SSFX chains that sample a target straight after a scope.
		r5_src_scope(layout, b.srcStageMask, b.srcAccessMask);
		b.dstStageMask = HWVK.UploadConsumerStages() | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
	}
	//	Discarding the old contents (a pass that overwrites every pixel):
	//	UNDEFINED lets the driver skip the decompress/preserve work. The source
	//	stage and access above are kept so the transition is still ordered
	//	after whatever last read or wrote the image.
	b.oldLayout = (to_attachment && discard_old) ? VK_IMAGE_LAYOUT_UNDEFINED : layout;
	b.newLayout = want;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = {r5_aspect_of(format), 0, mips, 0, 1};

	layout = want;
	return true;
}

u32 VK_RenderTargets::AppendTransition(Record& rec, BOOL to_attachment, VkImageMemoryBarrier2* out,
                                       BOOL discard_old)
{
	u32 n = 0;
	if (rec.resolve_image != VK_NULL_HANDLE)
	{
		//	MSAA: the multisample image (`rec.image`)
		//	only ever needs to BE an attachment - nothing samples it, see the
		//	SAMPLED-bit note in Create() - so it is moved to attachment-
		//	optimal on the way in and simply left there on the way out
		//	(the next attachment-bound transition no-ops on an unchanged
		//	layout, same as any other target). What phases actually read is
		//	the resolve companion, which gets the exact same attachment<->
		//	shader-read barrier a plain single-sample target would.
		if (to_attachment && r5_transition_barrier(out[n], rec.image, rec.format, rec.depth, rec.layout, TRUE, discard_old))
			++n;
		//	A resolve pair never carries a chain (Create() keeps it at 1 level).
		if (r5_transition_barrier(out[n], rec.resolve_image, rec.format, rec.depth, rec.resolve_layout, to_attachment, discard_old))
			++n;
		return n;
	}

	//	Entering attachment layout means mip 0 is about to be written, which
	//	stales any chain below it. Set even if the transition below no-ops
	//	(already attachment-optimal): the scope that bound it is still writing.
	if (to_attachment && rec.mips > 1)
		rec.mips_dirty = TRUE;
	if (r5_transition_barrier(out[n], rec.image, rec.format, rec.depth, rec.layout, to_attachment, discard_old, rec.mips))
		++n;
	return n;
}

void VK_RenderTargets::Transition(VkCommandBuffer cmd, VkImageView view, BOOL to_attachment, BOOL discard_old)
{
	if (VK_NULL_HANDLE == view)
		return;

	VkImageMemoryBarrier2 barriers[2];
	u32 n = 0;
	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_records.find(view);
		if (it == m_records.end())
			return; // swapchain views are driven by the frame loop
		n = AppendTransition(it->second, to_attachment, barriers, discard_old);
	}
	if (0 == n)
		return;

	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = n;
	di.pImageMemoryBarriers = barriers;
	vkCmdPipelineBarrier2(cmd, &di);
}

void VK_RenderTargets::TransitionScope(VkCommandBuffer cmd, const VkImageView to_read[k_scope_slots],
                                       const VkImageView to_attach[k_scope_slots],
                                       ScopeAttachment out_attach[k_scope_slots], u32 discard_mask)
{
	//	Worst case: every outgoing slot one barrier, every incoming slot two
	//	(an MSAA target entering attachment layout: multisample image plus its
	//	resolve companion). AppendTransition only writes a slot it counts.
	VkImageMemoryBarrier2 barriers[3 * k_scope_slots];
	u32 n = 0;
	//	Incoming views this registry does not own: the only other thing a scope
	//	binds is a swapchain view, resolved below outside the lock, exactly as
	//	FormatOf does.
	bool foreign[k_scope_slots] = {};
	{
		xrCriticalSectionGuard guard(m_guard);
		for (u32 i = 0; i < k_scope_slots; ++i)
		{
			if (VK_NULL_HANDLE == to_read[i])
				continue;
			auto it = m_records.find(to_read[i]);
			if (it != m_records.end())
				n += AppendTransition(it->second, FALSE, barriers + n);
		}
		for (u32 i = 0; i < k_scope_slots; ++i)
		{
			out_attach[i] = ScopeAttachment{};
			if (VK_NULL_HANDLE == to_attach[i])
				continue;
			auto it = m_records.find(to_attach[i]);
			if (it == m_records.end())
			{
				foreign[i] = true;
				continue;
			}
			Record& rec = it->second;
			n += AppendTransition(rec, TRUE, barriers + n, 0 != (discard_mask & (1u << i)));
			out_attach[i].format = rec.format;
			out_attach[i].resolve_view = rec.resolve_view;
			out_attach[i].samples = rec.samples;
			out_attach[i].shadow_map = rec.shadow_map;
		}
	}
	for (u32 i = 0; i < k_scope_slots; ++i)
		if (foreign[i])
			out_attach[i].format = r5_swapchain_format_of(to_attach[i]);

	if (0 == n)
		return;
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = n;
	di.pImageMemoryBarriers = barriers;
	vkCmdPipelineBarrier2(cmd, &di);
}

BOOL VK_RenderTargets::CopyColor(VkCommandBuffer cmd, VkImageView src_view, VkImageView dst_view)
{
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == src_view || VK_NULL_HANDLE == dst_view ||
	    src_view == dst_view)
		return FALSE;

	VkImageMemoryBarrier2 pre[2];
	VkImageMemoryBarrier2 post[2];
	VkImage src_image = VK_NULL_HANDLE;
	VkImage dst_image = VK_NULL_HANDLE;
	VkExtent3D extent{};
	{
		xrCriticalSectionGuard guard(m_guard);
		auto s_it = m_records.find(src_view);
		auto d_it = m_records.find(dst_view);
		if (s_it == m_records.end() || d_it == m_records.end())
			return FALSE;
		Record& s = s_it->second;
		Record& d = d_it->second;
		//	Plain single-sample, single-layer colour only. `layers`/
		//	sampled_view_type guard Create3D volumes, whose image carries no
		//	transfer usage at all.
		if (s.depth || d.depth || s.samples != VK_SAMPLE_COUNT_1_BIT || d.samples != VK_SAMPLE_COUNT_1_BIT ||
		    s.resolve_image != VK_NULL_HANDLE || d.resolve_image != VK_NULL_HANDLE ||
		    s.layers != 1 || d.layers != 1 || s.image == d.image || s.format != d.format ||
		    s.width != d.width || s.height != d.height)
			return FALSE;
		//	A source with no defined contents has nothing to copy; the draw
		//	fallback would sample garbage too, but it is not this path's job
		//	to hide that by transitioning out of UNDEFINED.
		if (VK_IMAGE_LAYOUT_UNDEFINED == s.layout)
			return FALSE;

		VkPipelineStageFlags2 s_stage, d_stage;
		VkAccessFlags2 s_access, d_access;
		if (!r5_prior_scope(s.layout, s_stage, s_access) || !r5_prior_scope(d.layout, d_stage, d_access))
			return FALSE;

		//	The barriers move the WHOLE image (every level of a mip chain), so
		//	the tracked layout stays one value per image; the copy itself
		//	touches mip 0 only.
		auto fill = [](VkImageMemoryBarrier2& b, VkImage image, u32 levels, VkImageLayout from, VkImageLayout to,
		               VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
		               VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
		{
			b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
			b.srcStageMask = src_stage;
			b.srcAccessMask = src_access;
			b.dstStageMask = dst_stage;
			b.dstAccessMask = dst_access;
			b.oldLayout = from;
			b.newLayout = to;
			b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			b.image = image;
			b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
		};
		const VkPipelineStageFlags2 read_stages = HWVK.UploadConsumerStages();
		fill(pre[0], s.image, s.mips, s.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		     s_stage, s_access, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
		//	The copy overwrites every texel of the destination (extent matched
		//	above), so its prior contents are dead and oldLayout can be
		//	UNDEFINED. The source stage and access stay the prior scope's: a
		//	destination last written as a colour attachment still needs that
		//	write ordered before the transfer write (WAW).
		fill(pre[1], d.image, d.mips, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		     d_stage, d_access, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
		//	The source was only read by the transfer, so nothing needs making
		//	available: a read-to-read dependency needs the execution and layout
		//	ordering alone, no source-side access flush.
		fill(post[0], s.image, s.mips, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		     VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
		     read_stages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
		fill(post[1], d.image, d.mips, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
		     read_stages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

		src_image = s.image;
		dst_image = d.image;
		extent = {s.width, s.height, 1};
		//	Both records end the recorded sequence in the shader-read resting
		//	layout. The images are only retired (never freed inline) by
		//	Destroy(), stamped past this frame's submit, so the handles stay
		//	valid for the commands recorded below once the lock drops.
		s.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		d.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		//	Mip 0 of the destination was overwritten: its chain is stale.
		if (d.mips > 1)
			d.mips_dirty = TRUE;
	}

	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 2;
	di.pImageMemoryBarriers = pre;
	vkCmdPipelineBarrier2(cmd, &di);

	VkImageCopy region{};
	region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.extent = extent;
	vkCmdCopyImage(cmd, src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst_image,
	               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

	di.pImageMemoryBarriers = post;
	vkCmdPipelineBarrier2(cmd, &di);
	return TRUE;
}

VK_RenderTargets::BufferCopy VK_RenderTargets::CopyColorToBuffer(VkCommandBuffer cmd, VkImageView view, VkBuffer dst,
                                                                  u32 x, u32 y, u32 w, u32 h)
{
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == view || VK_NULL_HANDLE == dst)
		return BufferCopy::Unavailable;

	VkImageMemoryBarrier2 pre{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	VkImageMemoryBarrier2 post{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	VkImage image = VK_NULL_HANDLE;
	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_records.find(view);
		if (it == m_records.end())
			return BufferCopy::Unavailable;
		const Record& s = it->second;
		if (s.depth || s.samples != VK_SAMPLE_COUNT_1_BIT || s.resolve_image != VK_NULL_HANDLE || s.layers != 1 ||
		    !w || !h || x > s.width || w > s.width - x || y > s.height || h > s.height - y)
			return BufferCopy::Refused;
		if (VK_IMAGE_LAYOUT_UNDEFINED == s.layout)
			return BufferCopy::Unavailable;

		VkPipelineStageFlags2 stage;
		VkAccessFlags2 access;
		r5_src_scope(s.layout, stage, access);

		//	The barriers span every level of a chain so the tracked layout stays one value; the
		//	copy reads mip 0 only.
		pre.srcStageMask = stage;
		pre.srcAccessMask = access;
		pre.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		pre.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
		pre.oldLayout = s.layout;
		pre.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		pre.image = s.image;
		pre.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, s.mips, 0, 1};

		//	The copy only read the image: no source access to make available, the next user of the
		//	layout it came from gets the access it will use.
		post = pre;
		post.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		post.srcAccessMask = 0;
		post.dstStageMask = stage;
		post.dstAccessMask = access;
		if (VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL == s.layout)
			post.dstAccessMask |= VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT;
		post.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		post.newLayout = s.layout;
		image = s.image;
	}

	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &pre;
	vkCmdPipelineBarrier2(cmd, &di);

	VkBufferImageCopy region{};
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.imageOffset = {s32(x), s32(y), 0};
	region.imageExtent = {w, h, 1};
	vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, 1, &region);

	di.pImageMemoryBarriers = &post;
	vkCmdPipelineBarrier2(cmd, &di);
	return BufferCopy::Recorded;
}

u32 VK_RenderTargets::MipsOf(VkImageView view) const
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(view);
	return (it != m_records.end()) ? it->second.mips : 1;
}

BOOL VK_RenderTargets::MipsDirty(VkImageView view) const
{
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(view);
	return (it != m_records.end()) ? it->second.mips_dirty : FALSE;
}

VK_MipChainJob VK_RenderTargets::TakeDirtyMipChain(VkImageView view)
{
	VK_MipChainJob job;
	xrCriticalSectionGuard guard(m_guard);
	auto it = m_records.find(view);
	if (it == m_records.end())
		return job;

	Record& rec = it->second;
	const bool regenerable = rec.mips > 1 && rec.mips_dirty && rec.can_blit &&
		VK_IMAGE_LAYOUT_UNDEFINED != rec.layout;
	if (!regenerable)
		return job;

	job.image = rec.image;
	job.extent = {rec.width, rec.height};
	job.levels = rec.mips;
	job.filter = rec.blit_linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
	job.prior_layout = rec.layout;

	rec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	rec.mips_dirty = FALSE;
	return job;
}

static VkImageMemoryBarrier2 r5_mip_barrier(VkImage image, u32 first_level, u32 level_count,
                                            VkImageLayout from, VkImageLayout to,
                                            VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                            VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access)
{
	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = src_stage;
	b.srcAccessMask = src_access;
	b.dstStageMask = dst_stage;
	b.dstAccessMask = dst_access;
	b.oldLayout = from;
	b.newLayout = to;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, first_level, level_count, 0, 1};
	return b;
}

static void r5_record_barriers(VkCommandBuffer cmd, const VkImageMemoryBarrier2* barriers, u32 count)
{
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = count;
	di.pImageMemoryBarriers = barriers;
	vkCmdPipelineBarrier2(cmd, &di);
}

static VkImageBlit r5_mip_blit(VkExtent2D base, u32 src_level)
{
	const u32 dst_level = src_level + 1;
	VkImageBlit blit{};
	blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, src_level, 0, 1};
	blit.srcOffsets[1] = {s32(r5_mip_extent(base.width, src_level)), s32(r5_mip_extent(base.height, src_level)), 1};
	blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, dst_level, 0, 1};
	blit.dstOffsets[1] = {s32(r5_mip_extent(base.width, dst_level)), s32(r5_mip_extent(base.height, dst_level)), 1};
	return blit;
}

//	Level i is written as a blit destination, then becomes the source for
//	level i + 1; the last level is the only one still a destination at the end.
static void r5_record_mip_chain(VkCommandBuffer cmd, const VK_MipChainJob& job)
{
	constexpr VkPipelineStageFlags2 transfer = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	const VkPipelineStageFlags2 read_stages = HWVK.UploadConsumerStages();
	const u32 last = job.levels - 1;

	VkPipelineStageFlags2 prior_stage;
	VkAccessFlags2 prior_access;
	r5_src_scope(job.prior_layout, prior_stage, prior_access);

	//	Levels 1.. are dead contents about to be overwritten, so they leave UNDEFINED.
	const VkImageMemoryBarrier2 begin[2] = {
		r5_mip_barrier(job.image, 0, 1, job.prior_layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		               prior_stage, prior_access, transfer, VK_ACCESS_2_TRANSFER_READ_BIT),
		r5_mip_barrier(job.image, 1, last, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		               prior_stage, prior_access, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT)};
	r5_record_barriers(cmd, begin, 2);

	for (u32 src = 0; src < last; ++src)
	{
		const VkImageBlit blit = r5_mip_blit(job.extent, src);
		vkCmdBlitImage(cmd, job.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, job.image,
		               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, job.filter);
		const bool is_last_blit = (src + 1 == last);
		if (is_last_blit)
			continue;
		const VkImageMemoryBarrier2 next_source = r5_mip_barrier(job.image, src + 1, 1,
			VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
			transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, transfer, VK_ACCESS_2_TRANSFER_READ_BIT);
		r5_record_barriers(cmd, &next_source, 1);
	}

	const VkImageMemoryBarrier2 finish[2] = {
		r5_mip_barrier(job.image, 0, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
		               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		               transfer, 0, read_stages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
		r5_mip_barrier(job.image, last, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
		               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		               transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, read_stages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT)};
	r5_record_barriers(cmd, finish, 2);
}

BOOL VK_RenderTargets::GenerateMips(VkCommandBuffer cmd, VkImageView view)
{
	if (VK_NULL_HANDLE == cmd)
		return FALSE;
	const VK_MipChainJob job = TakeDirtyMipChain(view);
	if (VK_NULL_HANDLE == job.image)
		return FALSE;
	r5_record_mip_chain(cmd, job);
	return TRUE;
}

BOOL VK_RenderTargets::ClearColor(VkCommandBuffer cmd, VkImageView view, const float rgba[4])
{
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == view)
		return FALSE;

	VkImage image = VK_NULL_HANDLE;
	u32 levels = 1;
	VkImageLayout prior = VK_IMAGE_LAYOUT_UNDEFINED;
	{
		xrCriticalSectionGuard guard(m_guard);
		auto it = m_records.find(view);
		if (it == m_records.end())
			return FALSE;
		Record& rec = it->second;
		//	Plain single-sample, single-layer colour only, the same set CopyColor takes.
		if (rec.depth || rec.samples != VK_SAMPLE_COUNT_1_BIT || rec.resolve_image != VK_NULL_HANDLE || rec.layers != 1)
			return FALSE;
		image = rec.image;
		levels = rec.mips;
		prior = rec.layout;
		//	Every level takes the one value, so a chain is consistent afterwards.
		rec.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		rec.mips_dirty = FALSE;
	}

	constexpr VkPipelineStageFlags2 transfer = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	const VkPipelineStageFlags2 read_stages = HWVK.UploadConsumerStages();
	VkPipelineStageFlags2 prior_stage;
	VkAccessFlags2 prior_access;
	r5_src_scope(prior, prior_stage, prior_access);

	//	The old contents are dead, so the image leaves UNDEFINED; the prior scope's
	//	stage and access still order an earlier attachment or sampled use before the write.
	const VkImageMemoryBarrier2 to_dst = r5_mip_barrier(image, 0, levels, VK_IMAGE_LAYOUT_UNDEFINED,
	                                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                                                    prior_stage, prior_access, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT);
	r5_record_barriers(cmd, &to_dst, 1);

	VkClearColorValue value{};
	memcpy(value.float32, rgba, sizeof(value.float32));
	const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, levels, 0, 1};
	vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value, 1, &range);

	const VkImageMemoryBarrier2 to_read = r5_mip_barrier(image, 0, levels, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	                                                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
	                                                     transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT,
	                                                     read_stages, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
	r5_record_barriers(cmd, &to_read, 1);
	return TRUE;
}

void VK_RenderTargets::TransitionForCompute(VkCommandBuffer cmd, VkImage image, BOOL writing)
{
	VkImageMemoryBarrier2 b[2];
	const u32 n = AppendTransitionForCompute(image, writing, b);
	if (0 == n)
		return;

	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = n;
	di.pImageMemoryBarriers = b;
	vkCmdPipelineBarrier2(cmd, &di);
}

u32 VK_RenderTargets::AppendTransitionForCompute(VkImage image, BOOL writing, VkImageMemoryBarrier2* out)
{
	if (VK_NULL_HANDLE == image)
		return 0;

	xrCriticalSectionGuard guard(m_guard);
	auto by_image = m_by_image.find(image);
	if (by_image == m_by_image.end())
		return 0; // not one of ours - a plain loaded texture never gets a UAV binding

	auto it = m_records.find(by_image->second);
	if (it == m_records.end())
		return 0;

	Record& rec = it->second;
	if (!writing)
	{
		//	Back to the resting layout. MSAA: a shader only ever reads the
		//	resolve companion (the multisample image has no SAMPLED usage), and
		//	AppendTransition already owns that attachment->shader-read barrier
		//	for it - and the same one for a plain single-sample target.
		return AppendTransition(rec, FALSE, out);
	}
	const VkImageLayout want = VK_IMAGE_LAYOUT_GENERAL;
	if (rec.layout == want)
		return 0;

	VkImageMemoryBarrier2& b = out[0];
	b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	{
		//	Source scope comes from the layout the image is actually in, not
		//	an assumed sampled-read: a target a scope just rendered to rests
		//	in COLOR_ATTACHMENT_OPTIMAL (attachment-output write), a depth one
		//	in DEPTH_STENCIL_ATTACHMENT_OPTIMAL, a sampled one in SHADER_READ_
		//	ONLY (FRAGMENT|VERTEX|COMPUTE readers - a compute dispatch that
		//	sampled the target in the fluid/SSFX chains must finish before it
		//	is recycled for a compute write). UNDEFINED has no prior access.
		r5_src_scope(rec.layout, b.srcStageMask, b.srcAccessMask);
		b.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		b.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
	}
	b.oldLayout = rec.layout;
	b.newLayout = want;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = rec.image;
	b.subresourceRange = {r5_aspect_of(rec.format), 0, rec.mips, 0, 1};

	//	A compute write may land on any level; treat the chain as stale.
	if (rec.mips > 1)
		rec.mips_dirty = TRUE;
	rec.layout = want;
	return 1;
}

void VK_RenderTargets::DestroyAll()
{
	//	Same reason as CollectGarbage(force): the teardown below frees every
	//	target unconditionally, and an open upload batch may still reference
	//	one. Ahead of m_guard so no upload lock is taken under it.
	HWVK.DrainUploads();
	xrCriticalSectionGuard guard(m_guard);
	//	Same latch Destroy() uses, same contract - see m_idle_pending's
	//	declaration. Covers the DestroyHW() call site directly: if every RT was
	//	already retired individually through Destroy() above this is a no-op,
	//	and if not (e.g. a caller skips straight to DestroyAll), the wait still
	//	lands before the first image in the map goes away.
	if (m_idle_pending)
	{
		vkDeviceWaitIdle(HWVK.device);
		m_idle_pending = false;
	}
	//	Retired-but-not-yet-collected targets first: a target resized late in
	//	the run's last frame may never have run through a regular
	//	CollectGarbage() pass before this teardown call. The device is idle
	//	above, so unconditional is correct.
	for (Retired& r : m_retired)
		FreeRetired(r);
	m_retired.clear();
	for (auto& kv : m_records)
	{
		Record& rec = kv.second;
		if (rec.sampled_view != rec.view && rec.sampled_view != rec.resolve_view)
			vkDestroyImageView(HWVK.device, rec.sampled_view, nullptr);
		vkDestroyImageView(HWVK.device, rec.view, nullptr);
		vmaDestroyImage(HWVK.vma_allocator, rec.image, rec.alloc);
		if (rec.resolve_image != VK_NULL_HANDLE)
		{
			vkDestroyImageView(HWVK.device, rec.resolve_view, nullptr);
			vmaDestroyImage(HWVK.vma_allocator, rec.resolve_image, rec.resolve_alloc);
		}
	}
	m_records.clear();
	m_by_image.clear();
}

// ---------------------------------------------------------------------------
BOOL VK_RenderScope::DepthHasStencil() const
{
	return r5_format_has_stencil_rt(m_depth_format) && !m_depth_shadow_map;
}

void VK_RenderScope::End(VkCommandBuffer cmd)
{
	if (!m_open)
		return;

	//	GpuTimestampEnd writes at ALL_COMMANDS (it waits for every earlier
	//	command, not just the pass's own), so the span it closes bounds the pass
	//	on the timeline without measuring its true GPU occupancy (see
	//	VK_HW::GpuTimestampEnd). Written inside the scope, mirroring
	//	GpuTimestampBegin at Set/SetFrameTarget's open below.
	//
	//	The row was interned ONCE, at this scope's open (BeginPassRow below),
	//	so the GPU begin, this GPU end and the CPU accounting after
	//	vkCmdEndRendering cannot disagree about which row the scope belongs
	//	to - and neither of the two closing uses costs a lookup. Rows at or
	//	past k_max_gpu_phases have no query pair reserved; GpuTimestampEnd
	//	rejects those indices itself, which is exactly the first-32 contract
	//	documented on NoteGpuPhaseTime.
	PassCost* const row = m_pass_row_at_open;
	if (row)
		HWVK.GpuTimestampEnd(cmd, FrameLoopVK.frame_index, u32(row - m_pass_costs));

	//	The debug label region BeginPassRow opened for this scope, closed
	//	inside the same rendering scope that carries it. Driven off
	//	m_label_open and NEVER off the availability gate: m_label_open can
	//	only be TRUE if HWVK.LabelBegin opened one, and an unbalanced region
	//	is a validation error in its own right, so the close must not be
	//	re-conditioned on anything that could have changed since.
	if (m_label_open)
	{
		HWVK.LabelEnd(cmd);
		m_label_open = FALSE;
	}

	vkCmdEndRendering(cmd);
	m_open = FALSE;
	++m_generation;

	//	Coarse per-pass ring-bytes/CPU-time accounting. The row exists only
	//	under -dxdebug (BeginPassRow) - and not when the table is saturated -
	//	so an ordinary run reads no clock here at all.
	if (row)
	{
		//	Saturating: OnFrameBegin resets the ring cursor to 0 every frame, so a
		//	scope spanning a frame boundary would otherwise underflow the u64 delta.
		const u64 ring_now = u64(ConstantRingVK.cursor);
		const u64 ring_bytes = (ring_now >= m_ring_at_open) ? (ring_now - m_ring_at_open) : 0;
		const u64 cpu_ticks = CPU::QPC() - m_qpc_at_open;
		//	PassAttribution: DrawStatsVK.draws/draw_verts/draw_polys are
		//	monotonic and never reset per frame (unlike ConstantRingVK.cursor
		//	above) - a plain subtract is correct with no saturating check,
		//	same as cpu_ticks just above.
		const u32 draws = DrawStatsVK.draws - m_draws_at_open;
		const u64 verts = DrawStatsVK.draw_verts - m_verts_at_open;
		const u64 polys = DrawStatsVK.draw_polys - m_polys_at_open;
		NotePassCost(row, ring_bytes, cpu_ticks, m_ring_at_open, draws, verts, polys);
	}
	m_pass_name = nullptr;
	//	Close path: the cached row dies with the scope. Every other way out of
	//	an open scope (Invalidate, a Set that binds nothing) clears it too, so
	//	a scope that opens without a name can never inherit this one's row.
	m_pass_row_at_open = nullptr;
}

VK_RenderScope::PassCost* VK_RenderScope::FindOrCreatePassCost(LPCSTR name)
{
	//	One hash of the name, then a linear probe over the fixed bucket table.
	//	Cost is O(name length + probes), independent of k_pass_table_size: the
	//	old linear xr_strcmp scan is gone, which is what let the CPU table grow
	//	from 32 to 128 rows without widening the 327,984-scope-opens/second
	//	path the plan's invariant 9 protects. No allocation, no lock, no
	//	rehash - render-thread-only, same as every other member here.
	const u32 hash = PassNameHash(name);
	u32 slot = hash & (k_pass_bucket_count - 1);
	//	Bounded by the bucket count purely as a belt-and-braces stop: the
	//	0.5 load factor asserted in the header guarantees a free bucket, so
	//	the loop always exits through one of the two returns below.
	for (u32 probe = 0; probe < k_pass_bucket_count; ++probe)
	{
		PassBucket& b = m_pass_buckets[slot];
		if (k_pass_row_none == b.row)
		{
			//	First sight of this name: claim the next row, first-come
			//	first-served, exactly as the linear table did - so row 0..31
			//	still go to the first 32 names the run opens, and those are
			//	the rows that carry GPU timings.
			if (m_pass_rows_used >= k_pass_table_size)
			{
				//	vk_stats PassCost baselines: the one thing NOT silent -
				//	a monotonic saturation counter vk_stats baselines and
				//	windows, so a full table shows up as pass_row_drops
				//	instead of a quietly missing pass.
				++m_pass_row_saturations;
				return nullptr;
			}
			const u32 row = m_pass_rows_used++;
			m_pass_costs[row].name = name;
			b.hash = hash;
			b.row = row;
			return &m_pass_costs[row];
		}
		//	Hash first: a non-matching bucket costs a u32 compare, never an
		//	xr_strcmp. On a hash match the strings must still be compared -
		//	two different pass names sharing a hash would otherwise merge
		//	their rows. The pointer test in front of it is the common case
		//	(every call site passes a string literal or a VK_SpotSmapSlotName
		//	static), not a substitute for it.
		if (b.hash == hash)
		{
			PassCost& e = m_pass_costs[b.row];
			if (e.name == name || 0 == xr_strcmp(e.name, name))
				return &e;
		}
		slot = (slot + 1) & (k_pass_bucket_count - 1);
	}
	//	Unreachable while the load factor holds; counted rather than asserted
	//	so a future constant change degrades into a visible drop, not a hang.
	++m_pass_row_saturations;
	return nullptr;
}

void VK_RenderScope::NotePassCost(PassCost* e, u64 ring_bytes, u64 cpu_ticks, u64 entry_cursor, u32 draws, u64 verts, u64 polys)
{
	//	Takes the row, not the name: End() already has the row this scope was
	//	interned to at open, so there is nothing left to look up here.
	if (!e)
		return;
	e->ring_bytes += ring_bytes;
	e->cpu_ticks += cpu_ticks;
	++e->opens;
	e->entry_cursor_last = entry_cursor;
	if (entry_cursor > e->entry_cursor_max)
		e->entry_cursor_max = entry_cursor;
	e->draws += draws;
	e->verts += verts;
	e->polys += polys;
}

void VK_RenderScope::BeginPassRow(VkCommandBuffer cmd)
{
	//	The scope's name: an explicit SetPassName override, else whoever
	//	armed the clear. Interned
	//	ONCE here - the GPU end and the CPU accounting in End() both read the
	//	cached row instead of repeating this.
	LPCSTR name = PassName();
	//	Draw-time validation attribution: the layer reports the active label
	//	region with every message recorded inside it, so a complaint about a
	//	draw names this pass. The label string is the pass name itself, so it
	//	joins the per-pass cost table and every census line keyed on the same
	//	name. Both entry points are required before opening one - closing is
	//	not optional, so a loader that resolved only the begin must not open.
	//	Closed by End(), the one site that closes a scope.
	if (name && HWVK.LabelBegin(cmd, name))
		m_label_open = TRUE;
	//	-gpu_breadcrumbs only: pass names are the same static literals the
	//	pass-cost table interns, which is the lifetime Breadcrumb requires.
	if (name)
		HWVK.Breadcrumb(cmd, name);
	//	The pass-cost row (a name hash, a probe and, at close, two clock reads)
	//	is -dxdebug telemetry; the label above is independent of it and only
	//	needs the extension. No-name, gate-off and table-saturated all land on
	//	nullptr, so an unnamed scope can never inherit the previous scope's row.
	m_pass_row_at_open = (name && RenderDebug::Enabled()) ? FindOrCreatePassCost(name) : nullptr;
	if (!m_pass_row_at_open)
		return;
	//	GpuTimestampBegin bounds the open of this pass's span; see End()
	//	for the ALL_COMMANDS close. Rows >= k_max_gpu_phases get no pair -
	//	GpuTimestampBegin bounds-checks the index itself and returns, leaving
	//	that row's gpu_samples at 0 (reported as ABSENT, not as zero cost).
	HWVK.GpuTimestampBegin(cmd, FrameLoopVK.frame_index, u32(m_pass_row_at_open - m_pass_costs));
}

void VK_RenderScope::NoteGpuPhaseTime(u32 phase_index, double ms)
{
	//	First-32 contract (see NoteGpuPhaseTime in the header): only rows
	//	below k_max_gpu_phases can ever have had a begin/end pair written,
	//	because VK_HW::GpuTimestampBegin/End reject anything above that. A
	//	higher index here means VK_HW and this table have drifted apart -
	//	drop it rather than credit a row that never ran a query.
	if (phase_index >= k_max_gpu_phases)
		return;
	PassCost& e = m_pass_costs[phase_index];
	if (!e.name)
		return; // row was never claimed - VK_HW should not have this index at all
	e.gpu_ms_total += ms;
	++e.gpu_samples;
}

void VK_RenderScope::NoteBudgetBreak(LPCSTR name, VkDeviceSize allowance, VkDeviceSize cursor_at_break)
{
	if (!name)
		return;
	//	cursor_at_break is not stored separately: entry_cursor_last/_max
	//	(set by NotePassCost from the pass's own scope-open cursor) already
	//	answer "where in the slice did this pass start" for the report.
	//	The break-time cursor within an already-open pass has no field of its
	//	own, because no caller passes a real value for it.
	(void)cursor_at_break;
	PassCost* e = FindOrCreatePassCost(name);
	if (!e)
		return;
	++e->budget_breaks;
	e->allowance_last = allowance;
}

void VK_RenderScope::SetFrameTarget(VkCommandBuffer cmd, VkImageView view, VkExtent2D extent,
                                    float r, float g, float b, BOOL clear)
{
	End(cmd);

	//	BeginFrame no longer opens the frame target (VK-08, vkHW.h "Lazy
	//	frame-target open"): the frame's one clear is deferred to the first
	//	open of that view, which is this one if nothing drew into it earlier.
	//	It wins over the caller's own arguments - they describe a mid-frame
	//	return, the pending clear describes the frame start.
	float pr = 0.f, pg = 0.f, pb = 0.f;
	if (FrameLoopVK.TakePendingFrameClear(view, pr, pg, pb))
	{
		r = pr;
		g = pg;
		b = pb;
		clear = TRUE;
	}
	//	DiscardNextOpen latch: consumed by every real open so it cannot leak to
	//	a later, unrelated pass. An explicit/pending clear outranks it.
	const BOOL discard = FrameLoopVK.TakeDiscardNextOpen();

	//	Incoming-transition only, mirroring Set()'s own incoming half: the
	//	offscreen final-frame target is a registered VK_RenderTargets record
	//	(unlike the swapchain) and rests at SHADER_READ_ONLY_OPTIMAL between
	//	uses (Create()'s initial transition, or wherever the last frame that
	//	bound it left it - see r5_active_frame_side's own comment,
	//	r5_rendertarget.cpp, for why that is always COLOR_ATTACHMENT_OPTIMAL
	//	in practice), so it needs the same attachment-layout barrier any
	//	other target gets on the way in. Transition() no-ops for an
	//	unregistered view, so this call costs nothing extra for the swapchain
	//	case - the WSI-only UNDEFINED->COLOR_ATTACHMENT_OPTIMAL transition for
	//	a freshly acquired image is still the frame loop's own barrier
	//	(BeginFrame, vkHW.cpp), recorded before this call runs.
	//
	//	No outgoing colour transition (depth is handled below): every caller either already ran the outgoing
	//	half through Set(nulls) (set_RT_present, via ApplyRTandZB) or is
	//	reopening the SAME view it just raw-End()ed (the PDA/SVP/screenshot/
	//	output-grade reopen paths, and BeginFrame's own frame-to-frame case,
	//	where a still-suppressed run rebinds the identical offscreen view).
	RenderTargetsVK.Transition(cmd, view, TRUE, discard);

	//	The frame target opens with no depth. A depth view still recorded from the
	//	scope that was just ended (a frame whose last scope kept one attached, e.g.
	//	the full-resolution HUD depth when the post chain was skipped) is handed
	//	back to its readable layout here, outside any scope; Transition no-ops
	//	when it is already there, and a later Set() re-attaches from the tracked
	//	layout either way.
	if (m_zb)
		RenderTargetsVK.Transition(cmd, m_zb, FALSE, FALSE);

	for (u32 i = 0; i < 4; ++i)
	{
		m_rt[i] = (0 == i) ? view : VK_NULL_HANDLE;
		m_color_formats[i] = (0 == i) ? RenderTargetsVK.FormatOf(view) : VK_FORMAT_UNDEFINED;
	}
	m_zb = VK_NULL_HANDLE;
	m_depth_format = VK_FORMAT_UNDEFINED;
	m_depth_shadow_map = FALSE;
	m_color_count = 1;
	//	Neither the swapchain nor the offscreen final-frame target is ever
	//	multisampled - explicit rather than relying on the member default, so
	//	a scope switch away from an MSAA target resets this the same way it
	//	resets every other scope-shaped field above.
	m_samples = VK_SAMPLE_COUNT_1_BIT;
	//	Both are single-layer, and the literal below says so too.
	m_layers = 1;
	m_extent = extent;

	VkRenderingAttachmentInfo color{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	color.imageView = view;
	color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	//	The frame's one clear, as a load op rather than a command: on a tiler
	//	that is the difference between discarding the previous contents and
	//	reading them back in. Only the frame loop asks for it - a mid-frame
	//	return to the frame target must LOAD, or it wipes everything drawn
	//	before the phase that switched away.
	color.loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR
		: (discard ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD);
	color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
	color.clearValue.color = {{r, g, b, 1.f}};

	VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
	ri.renderArea = {{0, 0}, extent};
	ri.layerCount = 1;
	ri.colorAttachmentCount = 1;
	ri.pColorAttachments = &color;

	vkCmdBeginRendering(cmd, &ri);
	m_open = TRUE;
	++m_generation;
	++m_opens;
	m_ring_at_open = u64(ConstantRingVK.cursor);
	m_qpc_at_open = RenderDebug::Enabled() ? CPU::QPC() : 0;
	m_draws_at_open = DrawStatsVK.draws;
	m_verts_at_open = DrawStatsVK.draw_verts;
	m_polys_at_open = DrawStatsVK.draw_polys;

	//	Same leak guard as Set(): this open consumes no armed latch (its clear
	//	is the `clear` load op above), so it must not report whoever armed an
	//	EARLIER scope's - PassName() and the per-pass table fall back to
	//	m_clear_armed_by while a scope is open. A latch still armed for a
	//	later Set() keeps its name. Before BeginPassRow, which interns the name.
	if (!(m_clear_next || m_clear_depth_next || m_use_color_mask))
		m_clear_armed_by = nullptr;

	//	One interning lookup for this scope, cached for
	//	End()'s GPU close and CPU accounting.
	BeginPassRow(cmd);
}

void VK_RenderScope::Set(VkCommandBuffer cmd, VkImageView const rt[4], VkImageView zb, u32 width, u32 height,
                         u32 layers)
{
	//	Resolved BEFORE the same-set early-out below, so the comparison is
	//	against what would actually be opened rather than against the raw
	//	request - otherwise a caller asking every pass for more layers than its
	//	target has would restart the scope every pass forever.
	//
	//	VUID-VkRenderingInfo-viewMask-10859: with no viewMask, every bound
	//	attachment view must cover at least the scope's layer count. Clamping
	//	to the smallest bound view keeps a mismatched request legal - it shows
	//	up as slices that never got written, not as an invalid
	//	vkCmdBeginRendering that takes the frame with it. `layers == 1` (every
	//	caller but a layered-volume one) is already the floor, so it costs no
	//	lookups at all.
	u32 use_layers = 1;
	if (layers > 1)
	{
		use_layers = layers;
		for (u32 i = 0; i < 4; ++i)
			if (rt[i])
				use_layers = _min(use_layers, RenderTargetsVK.LayersOf(rt[i]));
		if (zb)
			use_layers = _min(use_layers, RenderTargetsVK.LayersOf(zb));
	}

	//	Same attachment set as the open scope: nothing to do. Worth the check -
	//	set_RT/set_ZB fire per pass and most passes rebind what is already
	//	there, and a needless scope restart would break every load op.
	//	Forced-open bypass: a per-slot clear-mask caller
	//	(ClearColorSlotsNextOpen) must always get a real reopen here, or an
	//	unlucky match against the set already open would silently drop its
	//	forced clear - see that method's header comment.
	if (!m_use_color_mask && m_open && zb == m_zb && use_layers == m_layers &&
		rt[0] == m_rt[0] && rt[1] == m_rt[1] && rt[2] == m_rt[2] && rt[3] == m_rt[3])
	{
		//	Stale-latch leak path: a phase that arms ClearNextOpen/
		//	ClearDepthNextOpen and then binds the set already open leaves the
		//	latch armed for whoever switches next. Counted here, not fixed.
		if (m_clear_next || m_clear_depth_next)
			++m_stale_clear_latches;
		//	A discard request cannot apply mid-scope (the contents are live), and
		//	left armed it would wipe the NEXT, unrelated open - drop it.
		(void)FrameLoopVK.TakeDiscardNextOpen();
		return;
	}
	m_layers = use_layers;

	End(cmd);

	//	DiscardNextOpen (VK-08): taken only here, where a scope really opens,
	//	and applied to colour attachments only - never depth/stencil.
	const BOOL discard = FrameLoopVK.TakeDiscardNextOpen();

	//	Outgoing targets become readable, incoming ones become writable. Both
	//	must happen with no scope open, which is exactly here - and both are
	//	ONE registry pass and ONE vkCmdPipelineBarrier2: the retained
	//	attachments (in the outgoing set AND the incoming one) are excluded
	//	from the read-out half exactly as before, and the same pass hands back
	//	the format/resolve view/sample count/shadow flag of every incoming
	//	attachment, so nothing below takes the registry lock again. Slot 4 is
	//	the depth view in both arrays.
	VkImageView outgoing[VK_RenderTargets::k_scope_slots] = {};
	for (u32 i = 0; i < 4; ++i)
		if (m_rt[i] && m_rt[i] != rt[0] && m_rt[i] != rt[1] && m_rt[i] != rt[2] && m_rt[i] != rt[3])
			outgoing[i] = m_rt[i];
	if (m_zb && m_zb != zb)
		outgoing[4] = m_zb;
	const VkImageView incoming[VK_RenderTargets::k_scope_slots] = {rt[0], rt[1], rt[2], rt[3], zb};
	VK_RenderTargets::ScopeAttachment info[VK_RenderTargets::k_scope_slots];
	RenderTargetsVK.TransitionScope(cmd, outgoing, incoming, info, discard ? 0xFu : 0u);

	for (u32 i = 0; i < 4; ++i)
		m_rt[i] = rt[i];
	m_zb = zb;

	//	Slot INDICES are preserved, never compacted: pColorAttachments[X] maps
	//	directly to fragment-shader Location X, so compacting a null slot 1
	//	would land a shader's SV_Target2 write on physical index 1 and
	//	silently discard it (rain's velocity/mask write, phase_forward_begin,
	//	r5_rendertarget.cpp). A hole is a valid VkRenderingAttachmentInfo with
	//	imageView = VK_NULL_HANDLE - core-legal WITHOUT VK_EXT_dynamic_
	//	rendering_unused_attachments ONLY because the pipeline side keeps the
	//	NULL-ness/format match exact: m_color_formats[hole] stays
	//	VK_FORMAT_UNDEFINED, vkDraw.cpp keys the PSO on all four per-index
	//	formats, and vkPipeline.cpp emits pColorAttachmentFormats[hole] =
	//	UNDEFINED (the 08910/08911-family draw-time VUIDs demand exactly that
	//	format pairing). The hole's colour WRITE MASK is NOT zeroed, and
	//	cannot be: vkPipeline.cpp leaves independentBlend disabled, so
	//	VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605 forces
	//	every blend entry byte-identical to slot 0's, holes included. What
	//	makes a hole harmless is that no view is bound to it, NOT a masked-off
	//	write - so a fragment shader still declaring that Location has an
	//	output this scope cannot consume, and the layer says so.
	VkRenderingAttachmentInfo color[4]{};
	m_color_count = 0;
	for (u32 i = 0; i < 4; ++i)
	{
		color[i] = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
		m_color_formats[i] = VK_FORMAT_UNDEFINED;
		if (!rt[i])
			continue;
		VkRenderingAttachmentInfo& a = color[i];
		a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
		a.imageView = rt[i];
		a.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		//	LOAD by default: X-Ray clears explicitly when it wants to, and a
		//	scope switch mid-pass must never discard what the pass already drew.
		//	ClearNextOpen is how a phase asks for the one clear it does want.
		a.loadOp = (m_use_color_mask ? (0 != (m_color_clear_mask & (1u << i))) : !!m_clear_next)
		           ? VK_ATTACHMENT_LOAD_OP_CLEAR
		           : (discard ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_LOAD);
		a.clearValue.color = {{m_clear_value[0], m_clear_value[1], m_clear_value[2], m_clear_value[3]}};
		a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		//	MSAA: a resolve companion (see
		//	VK_RenderTargets::Create) means this target has samples > 1, and
		//	wiring resolveImageView here is what makes vkCmdEndRendering
		//	perform the resolve. AVERAGE for normalized/float colour;
		//	INTEGER formats MUST use SAMPLE_ZERO instead
		//	(VUID-VkRenderingAttachmentInfo-imageView-06130 - AVERAGE is
		//	illegal on UINT/SINT). No integer colour RT exists today, so
		//	the branch is armed-but-idle; without it, the first
		//	multisampled integer target would be a runtime validation
		//	error with no compile signal (reviewer finding, slice B).
		//	VK_RESOLVE_MODE_NONE (the {} default above) when rt[i] has no
		//	companion - every target today.
		const VkImageView resolve_view = info[i].resolve_view;
		if (resolve_view)
		{
			const VkFormat rf = info[i].format;
			//	Complete UINT/SINT coverage per component block (the VK
			//	enum lays each block's UINT/SINT adjacently). vkSH_RT's
			//	D3DFMT table emits NO integer colour format today, so
			//	every branch here is defensive; kept complete anyway so
			//	a future table addition cannot silently pick AVERAGE.
			const bool integer_fmt =
				(rf >= VK_FORMAT_R8_UINT && rf <= VK_FORMAT_R8_SINT) ||
				(rf >= VK_FORMAT_R8G8_UINT && rf <= VK_FORMAT_R8G8_SINT) ||
				(rf >= VK_FORMAT_R8G8B8A8_UINT && rf <= VK_FORMAT_R8G8B8A8_SINT) ||
				(rf >= VK_FORMAT_R16_UINT && rf <= VK_FORMAT_R16_SINT) ||
				(rf >= VK_FORMAT_R16G16_UINT && rf <= VK_FORMAT_R16G16_SINT) ||
				(rf >= VK_FORMAT_R16G16B16A16_UINT && rf <= VK_FORMAT_R16G16B16A16_SINT) ||
				(rf >= VK_FORMAT_R32_UINT && rf <= VK_FORMAT_R32_SINT) ||
				(rf >= VK_FORMAT_R32G32_UINT && rf <= VK_FORMAT_R32G32_SINT) ||
				(rf >= VK_FORMAT_R32G32B32_UINT && rf <= VK_FORMAT_R32G32B32_SINT) ||
				(rf >= VK_FORMAT_R32G32B32A32_UINT && rf <= VK_FORMAT_R32G32B32A32_SINT) ||
				rf == VK_FORMAT_A2B10G10R10_UINT_PACK32 || rf == VK_FORMAT_A2R10G10B10_UINT_PACK32 ||
				rf == VK_FORMAT_A2B10G10R10_SINT_PACK32 || rf == VK_FORMAT_A2R10G10B10_SINT_PACK32;
			a.resolveMode = integer_fmt ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_AVERAGE_BIT;
			a.resolveImageView = resolve_view;
			a.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
		}
		m_color_formats[i] = info[i].format;
		m_color_count = i + 1; // highest occupied slot + 1; interior holes stay UNDEFINED/null
	}

	VkRenderingAttachmentInfo depth{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
	m_depth_format = VK_FORMAT_UNDEFINED;
	m_depth_shadow_map = FALSE;
	m_open_depth_clear = FALSE;
	if (zb)
	{
		depth.imageView = zb;
		depth.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		//	Depth is cleared only when a phase asks for it specifically, never
		//	off the colour clear flag: a shared flag would wipe the depth buffer
		//	for any phase that only wanted a colour clear, discarding the scene
		//	depth the post-composite forward pass tests against - silently,
		//	because everything drawing in those phases passes a 1.0-cleared test
		//	anyway.
		depth.loadOp = m_clear_depth_next ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
		m_open_depth_clear = m_clear_depth_next;
		//	Depth clears to 1.0 against a LESSEQUAL test; stencil starts at 0.
		depth.clearValue.depthStencil = {m_clear_depth_value, 0};
		depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
		//	Same resolve wiring as the colour loop above, on the struct that
		//	pStencilAttachment below reuses - Create()'s probe already
		//	refused to make an MSAA depth target unless SAMPLE_ZERO resolve
		//	is supported, so this is always a valid mode when it fires.
		const VkImageView depth_resolve_view = info[4].resolve_view;
		if (depth_resolve_view)
		{
			depth.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
			depth.resolveImageView = depth_resolve_view;
			depth.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
		}
		m_depth_format = info[4].format;
		m_depth_shadow_map = info[4].shadow_map;
	}

	//	The sample count every bound attachment shares (Vulkan
	//	requires them uniform within one scope, so whichever is bound first
	//	speaks for all of them) - see VK_RenderScope::Samples() in the
	//	header for what reads this. Slot 0 specifically, as before: an unbound
	//	slot 0 answers 1x.
	m_samples = m_color_count ? info[0].samples
		: (zb ? info[4].samples : VK_SAMPLE_COUNT_1_BIT);

	if (0 == m_color_count && VK_NULL_HANDLE == zb)
	{
		//	Stale-latch leak path: End() above already ran, so the scope is
		//	closed, but a latch armed for this call is still set and will
		//	wrongly apply to whatever opens next. set_RT_present
		//	(vkR_Backend_Runtime.h) drives exactly this shape en route to
		//	SetFrameTarget. Counted, not fixed.
		if (m_clear_next || m_clear_depth_next || m_use_color_mask)
			++m_stale_clear_latches;
		return; // nothing bound: leave the scope closed
	}

	m_extent = {width, height};
	//	Count the clear where it is CONSUMED, not where it was armed - see
	//	ColorClearOpens in the header for why those two differ.
	//	Mask path: a clear is "consumed" here the same way the uniform latch
	//	is - any requested slot fired this call, not that every slot did.
	if ((m_use_color_mask ? (0 != m_color_clear_mask) : !!m_clear_next) && m_color_count)
	{
		++m_color_clear_opens;
		m_last_color_clear_view = color[0].imageView;
	}
	//	A scope that consumes no armed clear must not inherit whoever armed an
	//	EARLIER scope's: PassName() and the per-pass table fall back to
	//	m_clear_armed_by while a scope is open, and nothing else clears it, so
	//	an unnamed scope would otherwise report the prior pass's name.
	if (!(m_clear_next || m_clear_depth_next || m_use_color_mask))
		m_clear_armed_by = nullptr;

	//	Latch reset, and the one place it happens: m_color_clear_mask holds
	//	"which BOUND colour slots take a CLEAR load op at the next real open"
	//	(bit i = slot i, valid only while m_use_color_mask is TRUE), and it -
	//	like m_clear_next, m_clear_depth_next and the clear value - is armed
	//	by a phase and consumed HERE, at each open that actually binds
	//	something. A latch that survives to the next open would clear a
	//	target for a phase that never asked; the counters above are what make
	//	that visible when it happens.
	m_clear_next = FALSE;
	m_clear_depth_next = FALSE;
	m_clear_depth_value = 1.f;
	m_use_color_mask = FALSE;
	m_color_clear_mask = 0;
	m_clear_value[0] = m_clear_value[1] = m_clear_value[2] = m_clear_value[3] = 0.f;

	VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
	ri.renderArea = {{0, 0}, m_extent};
	//	VUID-VkRenderingInfo-viewMask-06069 needs this non-zero; the clamp at
	//	the top of this function guarantees it and bounds it to what the bound
	//	views cover.
	ri.layerCount = m_layers;
	ri.colorAttachmentCount = m_color_count;
	ri.pColorAttachments = m_color_count ? color : nullptr;
	//	The stencil attachment reuses the depth one - same view, layout and
	//	resolve wiring are required to match - except for a shadow map: its
	//	stencil aspect (only present when the device refused a depth-only
	//	format, see r5_d3dfmt_to_vk) is never sampled (the sampled view is
	//	depth-only), never tested against a prior value (no shadow caster
	//	state reads stencil), and never read after the pass, so neither its old
	//	contents nor its result need to survive: DONT_CARE both ways, which
	//	also drops the stencil clear a depth clear would otherwise carry.
	//	A depth-only shadow map (D32_SFLOAT) has no stencil aspect at all and
	//	gets no stencil attachment.
	const bool has_stencil = zb && r5_format_has_stencil_rt(m_depth_format);
	VkRenderingAttachmentInfo stencil = depth;
	if (has_stencil && info[4].shadow_map)
	{
		stencil.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
		stencil.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
	}
	ri.pDepthAttachment = zb ? &depth : nullptr;
	ri.pStencilAttachment = has_stencil ? &stencil : nullptr;

	vkCmdBeginRendering(cmd, &ri);
	m_open = TRUE;
	++m_generation;
	++m_opens;
	if (m_open_depth_clear)
	{
		m_last_depth_clear_frame = Device.dwFrame;
		m_last_depth_clear_opens = m_opens;
		m_last_depth_clear_view = zb;
		m_last_depth_clear_who = m_clear_armed_by;
	}
	m_ring_at_open = u64(ConstantRingVK.cursor);
	m_qpc_at_open = RenderDebug::Enabled() ? CPU::QPC() : 0;
	m_draws_at_open = DrawStatsVK.draws;
	m_verts_at_open = DrawStatsVK.draw_verts;
	m_polys_at_open = DrawStatsVK.draw_polys;

	//	One interning lookup for this scope, cached for
	//	End()'s GPU close and CPU accounting.
	BeginPassRow(cmd);
}
