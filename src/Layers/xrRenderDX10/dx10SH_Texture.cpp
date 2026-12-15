#include "stdafx.h"
#pragma hdrstop

#include "../xrRender/ResourceManager.h"

void fix_texture_name(LPSTR fn);

#ifndef _EDITOR
#include "../../xrEngine/render.h"
#endif

#include "../../xrEngine/tntQAVI.h"
#include "../../xrEngine/xrTheora_Surface.h"
#include "../xrRender/gifPlayer.h"

#include "../xrRender/dxRenderDeviceRender.h"
#include "../xrRender/RenderDebug.h"
#include "dx10DebugName.h"

#include "StateManager/dx10ShaderResourceStateCache.h"

#define		PRIORITY_HIGH	12
#define		PRIORITY_NORMAL	8
#define		PRIORITY_LOW	4

#if XRCORE_PROFILER == PROFILER_OPTICK
// Waits out a running async load inside a zone, so the zone fires only when the thread blocks
#define		PROF_WAIT_LOADING()	\
	if (flags.bLoading) \
	{ \
		PROF_EVENT("CTexture wait for load", PROF_CAT(Wait)); \
		while (flags.bLoading) \
			SwitchToThread(); \
	}
#else
#define		PROF_WAIT_LOADING()
#endif

// Background PPL task group used to (re)load textures off the calling thread.
// Defined in dx10ResourceManager_Resources.cpp; CResourceManager::_CreateTexture
// dispatches brand-new textures' initial Load() through it whenever the device is
// ready. apply_load() below reuses the same queue for evicted textures instead of
// calling Load() inline.
extern xr_task_group textures_load_tasks;
// -dxdebug memory telemetry (xray-cpp-style skill's "telemetry conventions"):
// DXGI's own device-memory budget/usage snapshot, and a per-format-bucket
// texture byte census, throttled to ~1 Hz and shaped to mirror VK's own
// "VK memory:" / "VK memory attribution:" / "VK textures:" triad
// (vkDraw.cpp VkStatsFormat) field-for-field wherever a DX11/DX10 analogue
// exists, so the two dedicated logs diff line-for-line. R4 previously
// emitted no memory telemetry at all - this lane exists to answer whether
// R5 consumes more device memory than R4 for the same content, which was
// otherwise unanswerable from any capture.
#include <dxgi1_4.h>	//	DXGI_MEMORY_SEGMENT_GROUP / DXGI_QUERY_VIDEO_MEMORY_INFO

// Defined in dx10HW.cpp, which owns HW.m_pAdapter; same cross-file
// forward-decl convention vkResidency.cpp uses (fix_texture_name).
extern bool dx10_dxdebug_query_video_memory(DXGI_MEMORY_SEGMENT_GROUP group, u64& usage_bytes, u64& budget_bytes);

namespace
{
	// Fixed classification for the per-format byte census ("R4 textures:"
	// line below) - order and names MUST match VK_TextureRegistry's own
	// fixed bucket list (vkTexture.h/vkDraw.cpp "VK textures:" line): the
	// whole point of this census is a line an operator can diff directly
	// against that one.
	enum EDxTexFormatBucket : u32
	{
		eDxTexBC1, eDxTexBC2, eDxTexBC3, eDxTexBC4, eDxTexBC5, eDxTexBC6H, eDxTexBC7,
		eDxTexRGBA8, eDxTexHDR, eDxTexCh12, eDxTexOther, eDxTexBucketCount
	};

	const LPCSTR k_dx_tex_bucket_names[eDxTexBucketCount] =
	{
		"BC1", "BC2", "BC3", "BC4", "BC5", "BC6H", "BC7", "RGBA8", "HDR16/32", "ch1-2", "other"
	};

	struct SDxFormatInfo { EDxTexFormatBucket bucket; u32 block_dim; u32 block_bytes; };

	//	Bucket + exact block/texel shape for every DXGI format this engine's
	//	texture pipeline is known to create (D3DX-loaded DDS assets plus
	//	engine-created render/staging surfaces) - DXGI's own documented
	//	block/texel sizes, never measured or guessed. A format NOT in this
	//	table returns false: the caller excludes that texture from every
	//	byte total instead of fabricating a size for it (see
	//	dx10_dxdebug_census_textures' unclassified_count).
	bool dx10_dxdebug_format_info(DXGI_FORMAT fmt, SDxFormatInfo& out)
	{
		switch (fmt)
		{
		case DXGI_FORMAT_BC1_TYPELESS: case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB:
			out = { eDxTexBC1, 4, 8 }; return true;
		case DXGI_FORMAT_BC2_TYPELESS: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB:
			out = { eDxTexBC2, 4, 16 }; return true;
		case DXGI_FORMAT_BC3_TYPELESS: case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB:
			out = { eDxTexBC3, 4, 16 }; return true;
		case DXGI_FORMAT_BC4_TYPELESS: case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC4_SNORM:
			out = { eDxTexBC4, 4, 8 }; return true;
		case DXGI_FORMAT_BC5_TYPELESS: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM:
			out = { eDxTexBC5, 4, 16 }; return true;
		case DXGI_FORMAT_BC6H_TYPELESS: case DXGI_FORMAT_BC6H_UF16: case DXGI_FORMAT_BC6H_SF16:
			out = { eDxTexBC6H, 4, 16 }; return true;
		case DXGI_FORMAT_BC7_TYPELESS: case DXGI_FORMAT_BC7_UNORM: case DXGI_FORMAT_BC7_UNORM_SRGB:
			out = { eDxTexBC7, 4, 16 }; return true;

		case DXGI_FORMAT_R8G8B8A8_TYPELESS: case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_UINT: case DXGI_FORMAT_R8G8B8A8_SNORM: case DXGI_FORMAT_R8G8B8A8_SINT:
		case DXGI_FORMAT_B8G8R8A8_TYPELESS: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8X8_TYPELESS: case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
			out = { eDxTexRGBA8, 1, 4 }; return true;

		case DXGI_FORMAT_R32G32B32A32_TYPELESS: case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_UINT: case DXGI_FORMAT_R32G32B32A32_SINT:
			out = { eDxTexHDR, 1, 16 }; return true;
		case DXGI_FORMAT_R32G32B32_TYPELESS: case DXGI_FORMAT_R32G32B32_FLOAT:
		case DXGI_FORMAT_R32G32B32_UINT: case DXGI_FORMAT_R32G32B32_SINT:
			out = { eDxTexHDR, 1, 12 }; return true;
		case DXGI_FORMAT_R16G16B16A16_TYPELESS: case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_UNORM: case DXGI_FORMAT_R16G16B16A16_UINT:
		case DXGI_FORMAT_R16G16B16A16_SNORM: case DXGI_FORMAT_R16G16B16A16_SINT:
			out = { eDxTexHDR, 1, 8 }; return true;
		case DXGI_FORMAT_R11G11B10_FLOAT: case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
			out = { eDxTexHDR, 1, 4 }; return true;

		case DXGI_FORMAT_R8G8_TYPELESS: case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_R8G8_UINT:
		case DXGI_FORMAT_R8G8_SNORM: case DXGI_FORMAT_R8G8_SINT:
			out = { eDxTexCh12, 1, 2 }; return true;
		case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_UINT:
		case DXGI_FORMAT_R8_SNORM: case DXGI_FORMAT_R8_SINT: case DXGI_FORMAT_A8_UNORM:
			out = { eDxTexCh12, 1, 1 }; return true;

		//	Known formats that do not fit a named family above - real,
		//	computed bytes, bucketed "other" the same way VK's own
		//	catch-all bucket works.
		case DXGI_FORMAT_R10G10B10A2_TYPELESS: case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_UINT:
			out = { eDxTexOther, 1, 4 }; return true;
		case DXGI_FORMAT_R32G32_TYPELESS: case DXGI_FORMAT_R32G32_FLOAT:
		case DXGI_FORMAT_R32G32_UINT: case DXGI_FORMAT_R32G32_SINT:
			out = { eDxTexOther, 1, 8 }; return true;
		case DXGI_FORMAT_R16G16_TYPELESS: case DXGI_FORMAT_R16G16_FLOAT: case DXGI_FORMAT_R16G16_UNORM:
		case DXGI_FORMAT_R16G16_UINT: case DXGI_FORMAT_R16G16_SNORM: case DXGI_FORMAT_R16G16_SINT:
			out = { eDxTexOther, 1, 4 }; return true;
		case DXGI_FORMAT_R32_TYPELESS: case DXGI_FORMAT_D32_FLOAT: case DXGI_FORMAT_R32_FLOAT:
		case DXGI_FORMAT_R32_UINT: case DXGI_FORMAT_R32_SINT:
			out = { eDxTexOther, 1, 4 }; return true;
		case DXGI_FORMAT_R16_TYPELESS: case DXGI_FORMAT_D16_UNORM: case DXGI_FORMAT_R16_FLOAT:
		case DXGI_FORMAT_R16_UNORM: case DXGI_FORMAT_R16_UINT: case DXGI_FORMAT_R16_SNORM: case DXGI_FORMAT_R16_SINT:
			out = { eDxTexOther, 1, 2 }; return true;
		case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM:
			out = { eDxTexOther, 1, 2 }; return true;

		default:
			return false;	//	unrecognized format - caller excludes this texture rather than guessing a size
		}
	}

	u64 dx10_dxdebug_mip_chain_bytes(u32 width, u32 height, u32 mip_levels, u32 array_size, const SDxFormatInfo& shape)
	{
		const u32 mips = mip_levels ? mip_levels : 1;
		u64 total = 0;
		for (u32 mip = 0; mip < mips; ++mip)
		{
			const u32 w = _max(1u, width >> mip);
			const u32 h = _max(1u, height >> mip);
			total += (4 == shape.block_dim)
				? u64((w + 3) / 4) * ((h + 3) / 4) * shape.block_bytes
				: u64(w) * h * shape.block_bytes;
		}
		return total * _max(1u, array_size);
	}

	struct SDxTexCensus
	{
		u32 count[eDxTexBucketCount] = {};
		u64 bytes[eDxTexBucketCount] = {};
		u32 live_total = 0;
		u64 bytes_total = 0;
		//	Loaded textures whose dimension has no size formula below
		//	(D3D_RESOURCE_DIMENSION_BUFFER/UNKNOWN - never produced by this
		//	engine's CTexture path today), whose format is not in
		//	dx10_dxdebug_format_info's table, or whose surface_get_raw()
		//	raced to null. Excluded from every count/bytes total above
		//	rather than folded in with a guessed size.
		u32 unclassified_count = 0;
		//	false when DEV (the resource manager) was unreachable - the
		//	whole census below is then untaken, not a true zero.
		bool available = false;
		//	false when the bounded batch walk hit k_max_batches before the
		//	cursor wrapped - the registry holds more textures than this
		//	pass covered, so every total above is a TRUNCATED undercount,
		//	not the true live set. The caller must not publish it as one.
		bool complete = false;
	};

	//	Bounded, cursor-resumed batches - CResourceManager::SnapshotTextures,
	//	the SAME primitive VK's residency auto-controller uses to avoid one
	//	unbounded scan under the registry lock (ResourceManager.h's own
	//	comment on that method). Looped here to a FULL pass every call
	//	because this only runs on the ~1 Hz throttled tick below, never
	//	per-draw; k_max_batches bounds the walk even against a registry that
	//	somehow never reports an empty cursor.
	void dx10_dxdebug_census_textures(SDxTexCensus& out)
	{
		if (!DEV)
			return;
		out.available = true;

		const u32 k_batch_size = 1024;
		const u32 k_max_batches = 64;	//	65536 textures - far beyond any real registry
		xr_vector<ref_texture> batch;
		batch.reserve(k_batch_size);
		shared_str cursor;

		for (u32 pass = 0; pass < k_max_batches; ++pass)
		{
			DEV->SnapshotTextures(cursor, k_batch_size, batch);
			for (const ref_texture& t : batch)
			{
				if (!t || !t->flags.bLoaded || t->flags.bLoading)
					continue;

				//	surface_get_raw(): borrowed pointer, no ref taken, no
				//	loading wait - safe here because the bLoaded/!bLoading
				//	filter above already establishes the surface is
				//	published and stable for this snapshot instant.
				ID3DBaseTexture* surf = t->surface_get_raw();
				if (!surf)
				{
					//	Loaded but no surface: an inconsistent snapshot (race
					//	with a concurrent reload) rather than a shape this
					//	backend never produces - still excluded, never
					//	guessed, but counted so it is visible on the line.
					out.unclassified_count++;
					continue;
				}

				D3D_RESOURCE_DIMENSION dim;
				surf->GetType(&dim);

				u32 width = 0, height = 1, mips = 0, array_size = 1;
				DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
				if (D3D_RESOURCE_DIMENSION_TEXTURE1D == dim)
				{
					D3D_TEXTURE1D_DESC d;
					((ID3DTexture1D*)surf)->GetDesc(&d);
					width = d.Width; mips = d.MipLevels; array_size = d.ArraySize; fmt = d.Format;
				}
				else if (D3D_RESOURCE_DIMENSION_TEXTURE2D == dim)
				{
					D3D_TEXTURE2D_DESC d;
					((ID3DTexture2D*)surf)->GetDesc(&d);
					width = d.Width; height = d.Height; mips = d.MipLevels; array_size = d.ArraySize; fmt = d.Format;
				}
				else if (D3D_RESOURCE_DIMENSION_TEXTURE3D == dim)
				{
					D3D_TEXTURE3D_DESC d;
					((ID3DTexture3D*)surf)->GetDesc(&d);
					width = d.Width; height = d.Height; mips = d.MipLevels;
					array_size = 1;	//	volumes have no array slices
					fmt = d.Format;
				}
				else
				{
					//	BUFFER/UNKNOWN: not a sampled-texture shape - no
					//	width/height/mip formula applies. Counted as
					//	unclassified rather than silently dropped.
					out.unclassified_count++;
					continue;
				}

				SDxFormatInfo shape;
				if (!dx10_dxdebug_format_info(fmt, shape))
				{
					out.unclassified_count++;
					continue;
				}

				const u64 bytes = dx10_dxdebug_mip_chain_bytes(width, height, mips, array_size, shape);
				out.count[shape.bucket]++;
				out.bytes[shape.bucket] += bytes;
				out.live_total++;
				out.bytes_total += bytes;
			}

			if (0 == cursor.size())
			{
				out.complete = true;
				break;
			}
		}
	}

	//	One-shot per-image dump - mirrors VK_TextureRegistry::DumpByFormat
	//	(vkTexture.cpp) row-for-row: same per-image line shape (bucket |
	//	name | WxH | mips | layers | bytes), sorted descending by bytes,
	//	so a captured pair can diff one NAMED asset's computed size
	//	directly instead of only the per-format aggregate the "<gen>
	//	textures:" line already gives. Two fields VK's row carries -
	//	priority tier and dedicated/shared - have no DX equivalent at all
	//	(this backend has neither concept), so they are reported "n/a"
	//	with the reason, same convention as every other backend-
	//	inapplicable field in this triad, never dropped or renamed.
	//
	//	Walks the SAME registry the per-format census above walks (a
	//	second SnapshotTextures pass, not a shared one - the walk is
	//	cursor-bounded and only runs at the ~1 Hz throttled tick, so a
	//	second pass costs nothing measurable there), and prices every
	//	image with the IDENTICAL dx10_dxdebug_mip_chain_bytes formula the
	//	aggregate census uses, so this dump and the "<gen> textures:" line
	//	can never disagree by construction - same rationale as
	//	vkTexture.cpp's DumpByFormat comment.
	void dx10_dxdebug_dump_textures()
	{
		if (!DEV)
			return;

		//	`fmt` is the raw DXGI_FORMAT, not just the bucket name: several
		//	formats sharing one bucket (eDxTexOther in particular) carry
		//	DIFFERENT block_bytes, so the bucket name alone cannot verify
		//	which entry in dx10_dxdebug_format_info priced this row. Same
		//	"fmt dxgi:%u" convention the paired texture mip/LOD diagnostic
		//	(R_Backend_Runtime.cpp's "tex lod auto" lines) already uses.
		struct SDxDumpRow { EDxTexFormatBucket bucket; shared_str name; u32 width, height, mips, array_size; u64 bytes; DXGI_FORMAT fmt; };
		xr_vector<SDxDumpRow> rows;

		const u32 k_batch_size = 1024;
		const u32 k_max_batches = 64;
		xr_vector<ref_texture> batch;
		batch.reserve(k_batch_size);
		shared_str cursor;

		for (u32 pass = 0; pass < k_max_batches; ++pass)
		{
			DEV->SnapshotTextures(cursor, k_batch_size, batch);
			for (const ref_texture& t : batch)
			{
				if (!t || !t->flags.bLoaded || t->flags.bLoading)
					continue;

				ID3DBaseTexture* surf = t->surface_get_raw();
				if (!surf)
					continue;

				D3D_RESOURCE_DIMENSION dim;
				surf->GetType(&dim);

				u32 width = 0, height = 1, mips = 0, array_size = 1;
				DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
				if (D3D_RESOURCE_DIMENSION_TEXTURE1D == dim)
				{
					D3D_TEXTURE1D_DESC d;
					((ID3DTexture1D*)surf)->GetDesc(&d);
					width = d.Width; mips = d.MipLevels; array_size = d.ArraySize; fmt = d.Format;
				}
				else if (D3D_RESOURCE_DIMENSION_TEXTURE2D == dim)
				{
					D3D_TEXTURE2D_DESC d;
					((ID3DTexture2D*)surf)->GetDesc(&d);
					width = d.Width; height = d.Height; mips = d.MipLevels; array_size = d.ArraySize; fmt = d.Format;
				}
				else if (D3D_RESOURCE_DIMENSION_TEXTURE3D == dim)
				{
					D3D_TEXTURE3D_DESC d;
					((ID3DTexture3D*)surf)->GetDesc(&d);
					width = d.Width; height = d.Height; mips = d.MipLevels;
					array_size = 1;	//	volumes have no array slices
					fmt = d.Format;
				}
				else
					continue;	//	BUFFER/UNKNOWN: matches the census walk's own exclusion

				SDxFormatInfo shape;
				if (!dx10_dxdebug_format_info(fmt, shape))
					continue;

				SDxDumpRow row;
				row.bucket = shape.bucket;
				row.name = t->cName;
				row.width = width; row.height = height; row.mips = mips; row.array_size = array_size;
				row.bytes = dx10_dxdebug_mip_chain_bytes(width, height, mips, array_size, shape);
				row.fmt = fmt;
				rows.push_back(row);
			}

			if (0 == cursor.size())
				break;
		}

		std::sort(rows.begin(), rows.end(),
		    [](const SDxDumpRow& a, const SDxDumpRow& b) { return a.bytes > b.bytes; });

#if RENDER == R_R4
		const LPCSTR generation = "R4";
#else
		const LPCSTR generation = "R3";
#endif
		const ERendererLogVisibility vis = ERendererLogVisibility::DedicatedOnly;
		const u32 n = u32(rows.size());
		for (u32 i = 0; i < n; ++i)
		{
			const SDxDumpRow& row = rows[i];
			DxLog(ELogCategory::Memory, ELogSeverity::Info, vis,
			    "%s texture census #%u/%u: %s | '%s' | %ux%u | %u mips | %u layers | fmt dxgi:%u | %llu B | "
			    "tier n/a (no DX priority tiers) | alloc n/a (no dedicated/shared split)",
			    generation, i + 1, n, k_dx_tex_bucket_names[row.bucket], row.name.c_str(),
			    row.width, row.height, row.mips, row.array_size, u32(row.fmt), (unsigned long long)row.bytes);
		}
	}

}
//	-dxdebug memory telemetry: throttled to ~1 Hz, mirroring the
//	"VK memory:" / "VK memory attribution:" / "VK textures:" triad
//	(vkDraw.cpp VkStatsFormat) field-for-field wherever a DX11/DX10 analogue
//	exists. Called from CTexture::Apply below, which runs far more often
//	than once a second - the dxdebug flag test and the wall-clock deadline
//	compare are the only cost paid when the flag is off or the window has
//	not elapsed; the registry census and DXGI query only run past both gates.
void dx10_dxdebug_memory_tick()
{
	if (!Core.ParamsData.test(ECoreParams::dxdebug))
		return;

	static u32 s_next_tick = 0;
	if (Device.dwTimeGlobal < s_next_tick)
		return;
	s_next_tick = Device.dwTimeGlobal + 1000;

#if RENDER == R_R4
	const LPCSTR generation = "R4";
#else
	const LPCSTR generation = "R3";
#endif
	const ERendererLogVisibility vis = ERendererLogVisibility::DedicatedOnly;

	//	"<gen> memory:" mirrors "VK memory:" clause-for-clause, same names
	//	and order, so the two lines diff directly: "device-local" is real
	//	(same units/percent shape as VK's), "effective target" and "VMA
	//	all-heaps" are named "n/a" because neither concept exists on this
	//	backend (no residency controller, no user-mode sub-allocator) -
	//	never omitted, never a fabricated number. "non-local" is an
	//	explicitly labelled DX-specific tail DXGI exposes that VK has no
	//	counterpart for.
	char local_part[64];
	u64 local_usage = 0, local_budget = 0;
	if (dx10_dxdebug_query_video_memory(DXGI_MEMORY_SEGMENT_GROUP_LOCAL, local_usage, local_budget) && local_budget)
		xr_sprintf(local_part, sizeof(local_part), "%llu/%llu MB (%u%%)",
		    (unsigned long long)(local_usage >> 20), (unsigned long long)(local_budget >> 20),
		    u32((local_usage * 100) / local_budget));
	else
		xr_strcpy(local_part, sizeof(local_part), "n/a");

	char nonlocal_part[64];
	u64 nonlocal_usage = 0, nonlocal_budget = 0;
	if (dx10_dxdebug_query_video_memory(DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, nonlocal_usage, nonlocal_budget) && nonlocal_budget)
		xr_sprintf(nonlocal_part, sizeof(nonlocal_part), "%llu/%llu MB (%u%%)",
		    (unsigned long long)(nonlocal_usage >> 20), (unsigned long long)(nonlocal_budget >> 20),
		    u32((nonlocal_usage * 100) / nonlocal_budget));
	else
		xr_strcpy(nonlocal_part, sizeof(nonlocal_part), "n/a");

	DxLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	    "%s memory: device-local %s (DXGI CurrentUsage/Budget, LOCAL segment group - NOT shown "
	    "comparable to VK's device-local, see dx10HW.cpp's dx10_dxdebug_query_video_memory) | "
	    "effective target n/a (no DX residency controller) | "
	    "VMA all-heaps n/a (no DX sub-allocator) | non-local %s (DX-specific tail, no VK counterpart)",
	    generation, local_part, nonlocal_part);

	//	"<gen> memory attribution:" mirrors "VK memory attribution:" clause-
	//	for-clause, same category order (textures | static buffers | RT |
	//	staging) and the SAME sub-fields within each category
	//	(steady+candidate+retired / live+retired / live+retired /
	//	current+peak) - every sub-field this backend cannot answer is a
	//	literal "n/a", never renamed, dropped, or collapsed. This engine
	//	has no per-texture residency tier, so "steady" is the only real
	//	sub-figure: every loaded texture counts once there, and
	//	candidate/retired are genuinely inapplicable rather than zero.
	//	Static-buffer and RT bookkeeping live in
	//	dx10ResourceManager_Resources.cpp, which this slice does not own.
	SDxTexCensus census;
	dx10_dxdebug_census_textures(census);

	//	One-shot per-image dump gate - mirrors vkDraw.cpp's
	//	s_texture_dump_* state and threshold enum verbatim (dumping too
	//	early catches a still-loading registry; wait for either a
	//	stability run or a hard ceiling). Reachable only when
	//	census.available && census.complete - a per-image dump built from
	//	a truncated or unreachable scan would misrepresent an unknown
	//	slice as a full one, the same guard the aggregate lines below
	//	already apply.
	if (census.available && census.complete)
	{
		static u32 s_dump_periodic_windows = 0;
		static u64 s_dump_last_bytes[eDxTexBucketCount] = {};
		static u32 s_dump_last_images[eDxTexBucketCount] = {};
		static u32 s_dump_stable_windows = 0;
		static bool s_dump_fired = false;

		if (!s_dump_fired)
		{
			++s_dump_periodic_windows;

			bool identical = census.live_total > 0;
			for (u32 i = 0; identical && i < eDxTexBucketCount; ++i)
				identical = (census.count[i] == s_dump_last_images[i]) &&
				            (census.bytes[i] == s_dump_last_bytes[i]);
			s_dump_stable_windows = identical ? s_dump_stable_windows + 1 : 0;

			memcpy(s_dump_last_images, census.count, sizeof(s_dump_last_images));
			memcpy(s_dump_last_bytes, census.bytes, sizeof(s_dump_last_bytes));

			enum { k_dump_min_windows = 30 };     //	floor: keeps the dump off a still-empty registry
			enum { k_dump_stable_windows = 8 };   //	consecutive identical windows = settled
			enum { k_dump_force_windows = 240 };  //	ceiling: emit even if churn never quiets
			enum { k_dump_pending_every = 60 };   //	pending-state cadence, so this is never silent

			const bool settled = (s_dump_periodic_windows >= u32(k_dump_min_windows)) &&
			                     (s_dump_stable_windows >= u32(k_dump_stable_windows));
			const bool forced = (s_dump_periodic_windows >= u32(k_dump_force_windows));

			if (settled || forced)
			{
				s_dump_fired = true;
				DxLog(ELogCategory::Memory, ELogSeverity::Info, vis,
				    "%s texture census: dumping after %u periodic windows - %s (stable run %u)",
				    generation, s_dump_periodic_windows,
				    settled ? "population settled"
				            : "FORCED at ceiling, population STILL CHANGING, snapshot is NOT settled",
				    s_dump_stable_windows);
				dx10_dxdebug_dump_textures();
			}
			else if (0 == (s_dump_periodic_windows % u32(k_dump_pending_every)))
			{
				DxLog(ELogCategory::Memory, ELogSeverity::Info, vis,
				    "%s texture census: dump pending - %u periodic windows, stable run %u/%u, forced at %u",
				    generation, s_dump_periodic_windows, s_dump_stable_windows,
				    u32(k_dump_stable_windows), u32(k_dump_force_windows));
			}
		}
	}

	//	`available`/`complete` gate every number below: DEV unreachable or a
	//	truncated batch walk both mean "this pass did not see the whole
	//	registry", which must never be presented as a real total (a
	//	truncated walk in particular covers an UNKNOWN, non-representative
	//	slice - reporting it as-is could read as a real total that is
	//	actually arbitrarily wrong). A per-texture `unclassified_count` is a
	//	different, weaker case: the scan DID cover the whole registry, and
	//	only named-and-bounded individual textures were excluded, so the
	//	remaining figure is reported as the real partial measurement it is.
	char textures_part[144];
	if (!census.available)
		xr_strcpy(textures_part, sizeof(textures_part),
		    "n/a steady n/a MB (resource manager unavailable) + n/a candidate n/a MB + n/a retired n/a MB");
	else if (!census.complete)
		xr_strcpy(textures_part, sizeof(textures_part),
		    "n/a steady n/a MB (registry scan truncated - see textures line) + n/a candidate n/a MB + n/a retired n/a MB");
	else if (census.unclassified_count)
		xr_sprintf(textures_part, sizeof(textures_part),
		    "%u steady %llu MB (%u excluded, unclassified) + n/a candidate n/a MB + n/a retired n/a MB",
		    census.live_total, (unsigned long long)(census.bytes_total >> 20), census.unclassified_count);
	else
		xr_sprintf(textures_part, sizeof(textures_part),
		    "%u steady %llu MB + n/a candidate n/a MB + n/a retired n/a MB",
		    census.live_total, (unsigned long long)(census.bytes_total >> 20));

	DxLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	    "%s memory attribution: textures %s | "
	    "static buffers n/a live n/a MB + n/a retired n/a MB (dx10ResourceManager_Resources.cpp) | "
	    "RT n/a live n/a MB + n/a retired n/a MB (dx10ResourceManager_Resources.cpp) | "
	    "staging current/peak n/a/n/a MB",
	    generation, textures_part);

	//	"<gen> textures:" mirrors "VK textures:" bucket-for-bucket (same
	//	names, same order, same "%u/%llu MB" shape) - the one line in this
	//	triad with a real DX analogue for every VK field. Same cursor-advance
	//	idiom vkDraw.cpp's own build uses: no heap allocation, runs only at
	//	this throttled cadence, never per-draw. Gated by the same
	//	available/complete check as the attribution line above - never a
	//	bucket breakdown built from a truncated or unreachable scan.
	char classes[448];
	if (!census.available)
		xr_strcpy(classes, sizeof(classes), "n/a (resource manager unavailable)");
	else if (!census.complete)
		xr_strcpy(classes, sizeof(classes), "n/a (registry scan truncated - more textures than one batch walk covers)");
	else
	{
		char* cursor_ptr = classes;
		size_t remaining = sizeof(classes);
		classes[0] = 0;
		for (u32 i = 0; i < eDxTexBucketCount && remaining > 1; ++i)
		{
			const int n = xr_sprintf(cursor_ptr, remaining, "%s%s %u/%llu MB",
			    i ? ", " : "", k_dx_tex_bucket_names[i], census.count[i], (unsigned long long)(census.bytes[i] >> 20));
			if (n <= 0 || size_t(n) >= remaining)
				break;
			cursor_ptr += n;
			remaining -= size_t(n);
		}
		if (census.unclassified_count && remaining > 1)
		{
			const int n = xr_sprintf(cursor_ptr, remaining, ", %u unclassified (format/dimension not in the size table)",
			    census.unclassified_count);
			if (n > 0 && size_t(n) < remaining)
			{
				cursor_ptr += n;
				remaining -= size_t(n);
			}
		}
	}
	DxLog(ELogCategory::Stats, ELogSeverity::Info, vis, "%s textures: %s", generation, classes);
}

void resptrcode_texture::create(LPCSTR _name)
{
	PROF_EVENT("resptrcode_texture::create", PROF_CAT(Streaming));
	_set(DEV->_CreateTexture(_name));
}


//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
CTexture::CTexture()
{
	pSurface = NULL;
	m_pSRView = NULL;
	pAVI = NULL;
	pTheora = NULL;
    gifPlayer = nullptr;
	desc_cache = 0;
	ZeroMemory(&desc, sizeof(desc));
	seqMSPF = 0;
	flags.MemoryUsage = 0;
	flags.bLoaded = false;
	flags.bLoading = false;
	flags.bUser = false;
	flags.seqCycles = FALSE;
	flags.bLoadedAsStaging = FALSE;
	m_material = 1.0f;
	bind = xr_make_delegate(this, &CTexture::apply_load);
}

CTexture::~CTexture()
{
	Unload();

	// release external reference
	DEV->_DeleteTexture(this);
}

void CTexture::surface_set(ID3DBaseTexture* surf)
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}

	if (cName.size() && strstr(cName.c_str(), "$user$"))
		flags.bUser = true;
	if (surf) surf->AddRef();
	_RELEASE(pSurface);
	_RELEASE(m_pSRView);

	pSurface = surf;

	if (pSurface)
	{
		desc_update();

		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		if (D3D_RESOURCE_DIMENSION_TEXTURE2D == type)
		{
			D3D_SHADER_RESOURCE_VIEW_DESC ViewDesc;

			if (desc.MiscFlags & D3D_RESOURCE_MISC_TEXTURECUBE)
			{
				ViewDesc.ViewDimension = D3D_SRV_DIMENSION_TEXTURECUBE;
				ViewDesc.TextureCube.MostDetailedMip = 0;
				ViewDesc.TextureCube.MipLevels = desc.MipLevels;
			}
			else
			{
				if (desc.SampleDesc.Count <= 1)
				{
					ViewDesc.ViewDimension = D3D_SRV_DIMENSION_TEXTURE2D;
					ViewDesc.Texture2D.MostDetailedMip = 0;
					ViewDesc.Texture2D.MipLevels = desc.MipLevels;
				}
				else
				{
					ViewDesc.ViewDimension = D3D_SRV_DIMENSION_TEXTURE2DMS;
					ViewDesc.Texture2D.MostDetailedMip = 0;
					ViewDesc.Texture2D.MipLevels = desc.MipLevels;
				}
			}

			ViewDesc.Format = DXGI_FORMAT_UNKNOWN;

			switch (desc.Format)
			{
			case DXGI_FORMAT_R24G8_TYPELESS:
				ViewDesc.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
				break;
			case DXGI_FORMAT_R32_TYPELESS:
				ViewDesc.Format = DXGI_FORMAT_R32_FLOAT;
				break;
			}

			// this would be supported by DX10.1 but is not needed for stalker
			// if( ViewDesc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS )
			if ((desc.SampleDesc.Count <= 1) || (ViewDesc.Format != DXGI_FORMAT_R24_UNORM_X8_TYPELESS))
				CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, &ViewDesc, &m_pSRView));
			else
				m_pSRView = 0;
		}
		else
			CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, NULL, &m_pSRView));
	}
}

// binds a resource through a view made for it, for buffers the default view cannot describe
void CTexture::view_set(ID3DBaseTexture* surf, ID3DShaderResourceView* view)
{
	surface_set(nullptr);
	if (!surf || !view)
		return;
	surf->AddRef();
	view->AddRef();
	pSurface = surf;
	m_pSRView = view;
	desc_update();
}

ID3DBaseTexture* CTexture::surface_get()
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	if (flags.bLoadedAsStaging)
		ProcessStaging();

	if (pSurface) pSurface->AddRef();
	return pSurface;
}

void CTexture::PostLoad()
{
	if (pTheora) bind = xr_make_delegate(this, &CTexture::apply_theora);
	else if (pAVI) bind = xr_make_delegate(this, &CTexture::apply_avi);
	else if (!seqDATA.empty()) bind = xr_make_delegate(this, &CTexture::apply_seq);
	else if (gifPlayer) bind = xr_make_delegate(this, &CTexture::apply_gif);
	else bind = xr_make_delegate(this, &CTexture::apply_normal);
}

void CTexture::apply_load(u32 dwStage)
{
    if (!flags.bLoaded)
    {
        // Never loaded, or just dropped by EvictStalledTextures(). Load() ends up in
        // D3DX11CreateTextureFromMemory, which races the resource thread if run inline
        // here (this can run on the render thread mid-gameplay just as easily as on a
        // loading-screen thread during level load - neither is safe in the MT build).
        // Queue the (re)load the same way _CreateTexture() does for new textures instead;
        // bLoading guards against re-queuing every call while that's in flight.
        if (!flags.bLoading)
        {
#ifdef DEBUG
            Msg("* [TexReload] queued: %s", cName.c_str());
#endif // DEBUG
            CTexture* self = this;
            static DWORD this_thread_id = 0;
            this_thread_id = GetCurrentThreadId();
            textures_load_tasks.run([self]()
            {
                if (this_thread_id != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
                self->Load();
            });
        }
        // Bind nothing (or whatever is already there, e.g. mid-flight from an
        // in-flight Load()) for this call. apply_normal() waits out any in-flight
        // load, so this never touches D3D resources that are being created
        // concurrently. Once the queued Load() completes, PostLoad() re-points
        // `bind` at the real apply_* handler and subsequent calls stop landing here.
        apply_normal(dwStage);
        return;
    }

    PostLoad();
    if (bind == xr_make_delegate(this, &CTexture::apply_load))
    {
        // This should not happen - if bind is still apply_load, fall back to apply_normal
        // which will just apply the (potentially unloaded) surface
        apply_normal(dwStage);
    }
    else
    {
        bind(dwStage);
    }
};

void CTexture::ProcessStaging()
{
	VERIFY(pSurface);
	VERIFY(flags.bLoadedAsStaging);

	ID3DBaseTexture* pTargetSurface = 0;

	D3D_RESOURCE_DIMENSION type;
	pSurface->GetType(&type);

	switch (type)
	{
	case D3D_RESOURCE_DIMENSION_TEXTURE2D:
		{
			ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
			D3D_TEXTURE2D_DESC TexDesc;
			T->GetDesc(&TexDesc);
			TexDesc.Usage = D3D_USAGE_DEFAULT;
			TexDesc.BindFlags = D3D_BIND_SHADER_RESOURCE;
			TexDesc.CPUAccessFlags = 0;

			T = 0;

			CHK_DX(HW.pDevice->CreateTexture2D( &TexDesc, // Texture desc
				NULL, // Initial data
				&T )); // [out] Texture

			pTargetSurface = T;
		}
		break;
	case D3D_RESOURCE_DIMENSION_TEXTURE3D:
		{
			ID3DTexture3D* T = (ID3DTexture3D*)pSurface;
			D3D_TEXTURE3D_DESC TexDesc;
			T->GetDesc(&TexDesc);
			TexDesc.Usage = D3D_USAGE_DEFAULT;
			TexDesc.BindFlags = D3D_BIND_SHADER_RESOURCE;
			TexDesc.CPUAccessFlags = 0;

			T = 0;

			CHK_DX(HW.pDevice->CreateTexture3D( &TexDesc, // Texture desc
				NULL, // Initial data
				&T )); // [out] Texture

			pTargetSurface = T;
		}
		break;
	default:
		VERIFY(!"CTexture::ProcessStaging unsupported dimensions.");
	}

	HW.pContext->CopyResource(pTargetSurface, pSurface);
	/*
	for( int i=0; i<iNumSubresources; ++i)
	{
		HW.pDevice->CopySubresourceRegion(
			pTargetSurface,
			i,
			0,
			0,
			0,
			pSurface,
			i,
			0
			);
	}
	*/


	flags.bLoadedAsStaging = FALSE;

	//	Check if texture was not copied _before_ it was converted.
	ULONG RefCnt = pSurface->Release();
	pSurface = 0;

	VERIFY(!RefCnt);

	surface_set(pTargetSurface);

	_RELEASE(pTargetSurface);
}

void CTexture::Apply(u32 dwStage)
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	dwLastUsedFrame = RDEVICE.dwFrame;

	//	-dxdebug memory telemetry: the flag test at THIS call site, not the
	//	one inside dx10_dxdebug_memory_tick(), is what keeps Apply() - the
	//	highest-frequency call site this slice owns - provably inert when
	//	the flag is off: the callee is never even invoked, so the off-path
	//	cost is exactly the one bitset test below, never a cross-function
	//	call. The callee re-checks the same flag itself only as a defensive
	//	guard for any future caller that forgets this gate.
	if (Core.ParamsData.test(ECoreParams::dxdebug))
		dx10_dxdebug_memory_tick();

	if (flags.bLoadedAsStaging)
		ProcessStaging();

	//if( !RImplementation.o.dx10_msaa )
	//   VERIFY( !((!pSurface)^(!m_pSRView)) );	//	Both present or both missing
	//else
	//{
	//if( ((!pSurface)^(!m_pSRView)) )
	//   return;
	//}

	if (dwStage < rstVertex) //	Pixel shader stage resources
	{
		//HW.pDevice->PSSetShaderResources(dwStage, 1, &m_pSRView);
		SRVSManager.SetPSResource(dwStage, m_pSRView);
	}
	else if (dwStage < rstGeometry) //	Vertex shader stage resources
	{
		//HW.pDevice->VSSetShaderResources(dwStage-rstVertex, 1, &m_pSRView);
		SRVSManager.SetVSResource(dwStage - rstVertex, m_pSRView);
	}
	else if (dwStage < rstHull) //	Geometry shader stage resources
	{
		//HW.pDevice->GSSetShaderResources(dwStage-rstGeometry, 1, &m_pSRView);
		SRVSManager.SetGSResource(dwStage - rstGeometry, m_pSRView);
	}
#ifdef USE_DX11
	else if (dwStage < rstDomain) //	Geometry shader stage resources
	{
		SRVSManager.SetHSResource(dwStage - rstHull, m_pSRView);
	}
	else if (dwStage < rstCompute) //	Geometry shader stage resources
	{
		SRVSManager.SetDSResource(dwStage - rstDomain, m_pSRView);
	}
	else if (dwStage < rstInvalid) //	Geometry shader stage resources
	{
		SRVSManager.SetCSResource(dwStage - rstCompute, m_pSRView);
	}
#endif
	else
		VERIFY("Invalid stage");
}

void CTexture::apply_theora(u32 dwStage)
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	if (pTheora->Update(m_play_time != 0xFFFFFFFF ? m_play_time : Device.dwTimeContinual))
	{
		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		R_ASSERT(D3D_RESOURCE_DIMENSION_TEXTURE2D == type);
		ID3DTexture2D* T2D = (ID3DTexture2D*)pSurface;
		D3D_MAPPED_TEXTURE2D mapData;
		RECT rect;
		rect.left = 0;
		rect.top = 0;
		rect.right = pTheora->Width(true);
		rect.bottom = pTheora->Height(true);

		u32 _w = pTheora->Width(false);

		//R_CHK				(T2D->LockRect(0,&R,&rect,0));
#ifdef USE_DX11
		R_CHK(HW.pContext->Map(T2D, 0, D3D_MAP_WRITE_DISCARD, 0, &mapData));
#else
		R_CHK(T2D->Map(0,D3D_MAP_WRITE_DISCARD,0,&mapData));
#endif
		//R_ASSERT			(R.Pitch == int(pTheora->Width(false)*4));
		R_ASSERT(mapData.RowPitch == int(pTheora->Width(false)*4));
		int _pos = 0;
		pTheora->DecompressFrame((u32*)mapData.pData, _w - rect.right, _pos);
		VERIFY(u32(_pos) == rect.bottom*_w);
		//R_CHK				(T2D->UnlockRect(0));
#ifdef USE_DX11
		HW.pContext->Unmap(T2D, 0);
#else
		T2D->Unmap(0);
#endif
	}
	Apply(dwStage);
	//CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
};

void CTexture::apply_avi(u32 dwStage)
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	if (pAVI->NeedUpdate())
	{
		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		R_ASSERT(D3D_RESOURCE_DIMENSION_TEXTURE2D == type);
		ID3DTexture2D* T2D = (ID3DTexture2D*)pSurface;
		D3D_MAPPED_TEXTURE2D mapData;

		// AVI
		//R_CHK	(T2D->LockRect(0,&R,NULL,0));
#ifdef USE_DX11
		R_CHK(HW.pContext->Map(T2D, 0, D3D_MAP_WRITE_DISCARD, 0, &mapData));
#else
		R_CHK(T2D->Map(0,D3D_MAP_WRITE_DISCARD,0,&mapData));
#endif
		R_ASSERT(mapData.RowPitch == int(pAVI->m_dwWidth*4));
		BYTE* ptr;
		pAVI->GetFrame(&ptr);
		CopyMemory(mapData.pData, ptr, pAVI->m_dwWidth*pAVI->m_dwHeight*4);
		//R_CHK	(T2D->UnlockRect(0));
#ifdef USE_DX11
		HW.pContext->Unmap(T2D, 0);
#else
		T2D->Unmap(0);
#endif
	}
	//CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
	Apply(dwStage);
};

void CTexture::apply_seq(u32 dwStage)
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	// SEQ
	u32 frame = Device.dwTimeContinual / seqMSPF; //Device.dwTimeGlobal
	u32 frame_data = seqDATA.size();
	if (flags.seqCycles)
	{
		u32 frame_id = frame % (frame_data * 2);
		if (frame_id >= frame_data) frame_id = (frame_data - 1) - (frame_id % frame_data);
		pSurface = seqDATA[frame_id];
		m_pSRView = m_seqSRView[frame_id];
	}
	else
	{
		u32 frame_id = frame % frame_data;
		pSurface = seqDATA[frame_id];
		m_pSRView = m_seqSRView[frame_id];
	}
	//CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
	Apply(dwStage);
};

void CTexture::apply_gif(u32 dwStage)
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	if (gifPlayer->UpdateFrame())
	{
        const CGIFAnimationPlayer::Frame* const gifFrame = gifPlayer->GetActiveFrame();
        R_ASSERT(gifFrame);

        pSurface = gifFrame->surface;
        m_pSRView = gifFrame->srv;
	}
	Apply(dwStage);
}

void CTexture::apply_normal(u32 dwStage)
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	//CHK_DX(HW.pDevice->SetTexture(dwStage,pSurface));
	Apply(dwStage);
};

void CTexture::Preload()
{
	if (!Core.ParamsData.test(ECoreParams::r4_dev))
	{
	// Store only on change so a Load() on a worker never writes it while bump_get() reads it
	shared_str bump = DEV->m_textures_description.GetBumpName(cName);
	if (!m_bumpmap.equal(bump)) m_bumpmap = bump;
	}
	m_material = DEV->m_textures_description.GetMaterial(cName);
}

void CTexture::Load()
{
	PROF_EVENT("CTexture::Load", PROF_CAT(Streaming));

	if (flags.bLoaded || flags.bLoading) return;
	flags.bLoading = true;
	flags.bLoaded = false;
	desc_cache = 0;
	if (pSurface)
	{
		flags.bLoading = false;
		flags.bLoaded = true;
		return;
	}

	flags.bUser = false;
	flags.MemoryUsage = 0;
	if (0 == stricmp(*cName, "$null"))
	{
		flags.bLoading = false;
		flags.bLoaded = true;
		return;
	}
	if (0 != strstr(*cName, "$user$"))
	{
		flags.bUser = true;
		flags.bLoading = false;
		flags.bLoaded = true;
		return;
	}

	Preload();

	bool bCreateView = true;

	// Check for OGM
	string_path fn;
	if (FS.exist(fn, "$game_textures$", *cName, ".ogm"))
	{
		// AVI
		pTheora = xr_new<CTheoraSurface>();
		m_play_time = 0xFFFFFFFF;

		if (!pTheora->Load(fn))
		{
			xr_delete(pTheora);
			FATAL("Can't open video stream");
		}
		else
		{
			flags.MemoryUsage = pTheora->Width(true) * pTheora->Height(true) * 4;
			pTheora->Play(TRUE, Device.dwTimeContinual);

			// Now create texture
			ID3DTexture2D* pTexture = 0;
			u32 _w = pTheora->Width(false);
			u32 _h = pTheora->Height(false);

			//			HRESULT hrr = HW.pDevice->CreateTexture(
			//				_w, _h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &pTexture, NULL );
			D3D_TEXTURE2D_DESC desc;
			desc.Width = _w;
			desc.Height = _h;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.SampleDesc.Quality = 0;
			desc.Usage = D3D_USAGE_DYNAMIC;
			desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
			desc.CPUAccessFlags = D3D_CPU_ACCESS_WRITE;
			desc.MiscFlags = 0;
			HRESULT hrr = HW.pDevice->CreateTexture2D(&desc, 0, &pTexture);

			pSurface = pTexture;
			if (FAILED(hrr))
			{
				FATAL("Invalid video stream");
				R_CHK(hrr);
				xr_delete(pTheora);
				pSurface = 0;
				m_pSRView = 0;
			}
			else
			{
				CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, 0, &m_pSRView));
			}
		}
	}
	else if (FS.exist(fn, "$game_textures$", *cName, ".avi"))
	{
		// AVI
		pAVI = xr_new<CAviPlayerCustom>();

		if (!pAVI->Load(fn))
		{
			xr_delete(pAVI);
			FATAL("Can't open video stream");
		}
		else
		{
			flags.MemoryUsage = pAVI->m_dwWidth * pAVI->m_dwHeight * 4;

			// Now create texture
			ID3DTexture2D* pTexture = 0;
			//HRESULT hrr = HW.pDevice->CreateTexture(
			//pAVI->m_dwWidth,pAVI->m_dwHeight,1,0,D3DFMT_A8R8G8B8,D3DPOOL_MANAGED,
			//	&pTexture,NULL
			//	);
			D3D_TEXTURE2D_DESC desc;
			desc.Width = pAVI->m_dwWidth;
			desc.Height = pAVI->m_dwHeight;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			desc.SampleDesc.Count = 1;
			desc.SampleDesc.Quality = 0;
			desc.Usage = D3D_USAGE_DYNAMIC;
			desc.BindFlags = D3D_BIND_SHADER_RESOURCE;
			desc.CPUAccessFlags = D3D_CPU_ACCESS_WRITE;
			desc.MiscFlags = 0;
			HRESULT hrr = HW.pDevice->CreateTexture2D(&desc, 0, &pTexture);

			pSurface = pTexture;
			if (FAILED(hrr))
			{
				FATAL("Invalid video stream");
				R_CHK(hrr);
				xr_delete(pAVI);
				pSurface = 0;
				m_pSRView = 0;
			}
			else
			{
				CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, 0, &m_pSRView));
			}
		}
	}
	else if (FS.exist(fn, "$game_textures$", *cName, ".seq"))
	{
		// Sequence
		string256 buffer;
		IReader* _fs = FS.r_open(fn);

		flags.seqCycles = FALSE;
		_fs->r_string(buffer, sizeof(buffer));
		if (0 == stricmp(buffer, "cycled"))
		{
			flags.seqCycles = TRUE;
			_fs->r_string(buffer, sizeof(buffer));
		}
		u32 fps = atoi(buffer);
		seqMSPF = 1000 / fps;

		// Resolved name of each seqDATA entry. A frame file that repeats is loaded once:
		// later entries share its surface and view, each holding its own reference, so
		// Unload() still releases every entry once. MemoryUsage counts it once.
		xr_vector<shared_str> seq_names;
		while (!_fs->eof())
		{
			_fs->r_string(buffer, sizeof(buffer));
			_Trim(buffer);
			if (buffer[0])
			{
				string_path resolved;
				xr_strcpy(resolved, buffer);
				fix_texture_name(resolved);
				xr_strlwr(resolved);
				const shared_str name = resolved;

				const auto it = std::find(seq_names.begin(), seq_names.end(), name);
				if (it != seq_names.end())
				{
					const size_t first = it - seq_names.begin();
					seqDATA.push_back(seqDATA[first]);
					seqDATA.back()->AddRef();
					m_seqSRView.push_back(m_seqSRView[first]);
					if (m_seqSRView.back())
						m_seqSRView.back()->AddRef();
					seq_names.push_back(name);
					continue;
				}

				// Load another texture
				u32 mem = 0;
				pSurface = ::RImplementation.texture_load(buffer, mem);
				if (pSurface)
				{
					// pSurface->SetPriority	(PRIORITY_LOW);
					seqDATA.push_back(pSurface);
					m_seqSRView.push_back(0);
					HW.pDevice->CreateShaderResourceView(seqDATA.back(), NULL, &m_seqSRView.back());
					flags.MemoryUsage += mem;
					seq_names.push_back(name);
				}
			}
		}
		pSurface = 0;
		FS.r_close(_fs);
	}
    else if (FS.exist(fn, "$game_textures$", *cName, ".gif"))
    {
        gifPlayer = xr_new<CGIFAnimationPlayer>();
        if (!gifPlayer->Load(fn))
        {
            xr_delete(gifPlayer);
            pSurface = nullptr;
            m_pSRView = nullptr;
        }
        else
        {
            flags.MemoryUsage = gifPlayer->GetUsedMemory();

            gifPlayer->Play();

            const CGIFAnimationPlayer::Frame* const gifFrame = gifPlayer->GetActiveFrame();
            pSurface = gifFrame->surface;
            m_pSRView = gifFrame->srv;
        }
    }
	else
	{
		// Normal texture
		u32 mem = 0;
		//pSurface = ::RImplementation.texture_load	(*cName,mem);
		pSurface = ::RImplementation.texture_load(*cName, mem, true,
		    &src_lod_width, &src_lod_height, &src_lod_mips, &src_lod_format, &src_lod_format_known);

		if (GetUsage() == D3D_USAGE_STAGING)
		{
			flags.bLoadedAsStaging = TRUE;
			bCreateView = false;
		}

		// Calc memory usage and preload into vid-mem
		if (pSurface)
		{
			// pSurface->SetPriority	(PRIORITY_NORMAL);
			flags.MemoryUsage = mem;
#ifdef USE_DX11
			if (RenderDebug::MarkersEnabled())
				dx10_set_debug_name(pSurface, cName.c_str());
#endif
		}
		
		if (pSurface && bCreateView)
			CHK_DX(HW.pDevice->CreateShaderResourceView(pSurface, NULL, &m_pSRView));
		//	Free: the same D3DX*_IMAGE_INFO texture_load already parsed out
		//	of the file header above, handed back through its out-params
		//	rather than making this Load() reopen and reparse the same file
		//	a second time (SH_Texture.h's src_lod_* comment). Populated on
		//	every load, unconditionally - never gated on a debug switch,
		//	because there is no incremental cost left to gate.
		//	src_lod_format_known is FALSE, not just Width/Height/Mips left
		//	stale, whenever texture_load fell back to the missing-texture
		//	stand-in (ed_not_existing_texture) - that header must never be
		//	reported as this name's source (dx10Texture.cpp). ANDing it in
		//	here is what keeps a "not found" load from reporting a fake
		//	source instead of n/a.
		src_lod_known = (nullptr != pSurface) && src_lod_format_known;
	}
	PostLoad();
	flags.bLoading = false;
	flags.bLoaded = true;
}

void CTexture::Unload()
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}

	// Already unloaded or never loaded: nothing to do.
	if (!flags.bLoaded)
		return;
	//	A reload may read a different file (texture_lod / reduce_lod_
	//	texture_list, or the asset itself changed on disk) - stale source
	//	facts from the previous load must not survive into the next one.
	//	Both reset together: R_Backend_Runtime.cpp's DX emit path also
	//	gates the format field on src_lod_known directly (never trusting
	//	this field alone), but a stale TRUE here must not linger regardless.
	src_lod_known = FALSE;
	src_lod_format_known = FALSE;
#ifdef DEBUG
	string_path				msg_buff;
	xr_sprintf				(msg_buff,sizeof(msg_buff),"* Unloading texture [%s] pSurface RefCount=",cName.c_str());
#endif // DEBUG

	//.	if (flags.bLoaded)		Msg		("* Unloaded: %s",cName.c_str());

	flags.bLoaded = FALSE;
	flags.bLoadedAsStaging = FALSE;
	if (!seqDATA.empty())
	{
		for (u32 I = 0; I < seqDATA.size(); I++)
		{
			_RELEASE(seqDATA[I]);
			_RELEASE(m_seqSRView[I]);
		}
		seqDATA.clear();
		m_seqSRView.clear();
		pSurface = 0;
		m_pSRView = 0;
	}

    if (gifPlayer)
    {
        xr_delete(gifPlayer);
        pSurface = nullptr;
        m_pSRView = nullptr;
    }

#ifdef DEBUG
	_SHOW_REF		(msg_buff, pSurface);
#endif // DEBUG
	_RELEASE(pSurface);
	_RELEASE(m_pSRView);

	xr_delete(pAVI);
	xr_delete(pTheora);

	bind = xr_make_delegate(this, &CTexture::apply_load);
}

void CTexture::desc_update()
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	desc_cache = pSurface;
	if (pSurface)
	{
		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		if (D3D_RESOURCE_DIMENSION_TEXTURE2D == type)
		{
			ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
			T->GetDesc(&desc);
		}
	}
}

D3D_USAGE CTexture::GetUsage()
{
	D3D_USAGE res = D3D_USAGE_DEFAULT;

	if (pSurface)
	{
		D3D_RESOURCE_DIMENSION type;
		pSurface->GetType(&type);
		switch (type)
		{
		case D3D_RESOURCE_DIMENSION_TEXTURE1D:
			{
				ID3DTexture1D* T = (ID3DTexture1D*)pSurface;
				D3D_TEXTURE1D_DESC descr;
				T->GetDesc(&descr);
				res = descr.Usage;
			}
			break;

		case D3D_RESOURCE_DIMENSION_TEXTURE2D:
			{
				ID3DTexture2D* T = (ID3DTexture2D*)pSurface;
				D3D_TEXTURE2D_DESC descr;
				T->GetDesc(&descr);
				res = descr.Usage;
			}
			break;

		case D3D_RESOURCE_DIMENSION_TEXTURE3D:
			{
				ID3DTexture3D* T = (ID3DTexture3D*)pSurface;
				D3D_TEXTURE3D_DESC descr;
				T->GetDesc(&descr);
				res = descr.Usage;
			}
			break;

		default:
			VERIFY(!"Unknown texture format???");
		}
	}

	return res;
}

void CTexture::video_Play(BOOL looped, u32 _time)
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	if (pTheora) pTheora->Play(looped, (_time != 0xFFFFFFFF) ? (m_play_time = _time) : Device.dwTimeContinual);
}

void CTexture::video_Pause(BOOL state)
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	if (pTheora) pTheora->Pause(state);
}

void CTexture::video_Stop()
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	if (pTheora) pTheora->Stop();
}

BOOL CTexture::video_IsPlaying()
{
	PROF_WAIT_LOADING()
	while (flags.bLoading)
	{
		SwitchToThread();
	}
	return (pTheora) ? pTheora->IsPlaying() : FALSE;
}
