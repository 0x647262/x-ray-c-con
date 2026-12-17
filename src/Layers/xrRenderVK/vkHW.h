// vkHW.h: Vulkan hardware bring-up for R5.
// Device-layer analog of xrRenderDX10's HW surface: instance, device, queues,
// swapchain. Shared-layer (xrRender) integration via USE_VK comes later; this
// header is self-contained on purpose.

#pragma once

#define VK_USE_PLATFORM_WIN32_KHR
#include <vulkan/vulkan.h>
#include "vk_mem_alloc.h"
#include <atomic>
#include <memory>
#include "vkLog2Hist.h"

#include "../xrRender/stats_manager.h"

// Diagnostics are gated by RenderDebug::Enabled() (-dxdebug; -vkdebug is a
// deprecated alias), the single cross-renderer gate: it decides whether
// periodic/debug producers run AND whether the dedicated *-r5-*.log sink
// opens. VK_HW::SelectPhysicalDevice opens the sink exactly once when
// Enabled() && !-nolog; otherwise the sink stays closed for the process.
// There is no runtime console toggle. This keeps every debug capture
// self-contained instead of letting a later DX11 launch overwrite the shared
// *-xray-*.log path.
//
// Failures and correctness-degrading fallbacks sent with
// MainAndDedicated remain unconditional in the main log, independent of
// the gate. Routine DedicatedOnly analysis exists only in a -dxdebug run
// because that is the only state where the dedicated sink is admitted.

// GPU crash breadcrumbs (-gpu_breadcrumbs, never implied by -dxdebug): which
// mechanism the device negotiated. NvCheckpoint = VK_NV_device_diagnostic_
// checkpoints (no buffers, read back through the queue after VK_ERROR_DEVICE_
// LOST); AmdMarker = VK_AMD_buffer_marker into a small host-coherent ring read
// by plain memory loads. The core vkCmdFillBuffer fallback is deliberately not
// implemented: a transfer write cannot be recorded inside a dynamic-rendering
// scope and a correct one needs an ALL_COMMANDS->TRANSFER barrier that ends the
// scope and stalls the GPU, so it would change the very timing under study.
enum class EGpuBreadcrumbs : u8 { Off, NvCheckpoint, AmdMarker };

// Frames in flight and the GPU timestamp table's phase cap both need to be
// visible to VK_HW (query pool sizing) and to VK_FrameLoop (frame_index), so
// they live above both classes.
constexpr u32 R5_FRAMES_IN_FLIGHT = 2;
// Number of PassCost rows (the first rows of VK_RenderScope's pass table)
// that carry a GPU timestamp pair. VK_RenderScope::k_pass_table_size (128) is
// asserted >= this there: only rows below k_max_gpu_phases get GPU timing,
// later rows are CPU-only. A query pair per GPU row keeps the two tables
// keyed identically.
constexpr u32 k_max_gpu_phases = 32;

// Queries per frame slot: one begin/end pair per phase row, PLUS one extra
// pair at index k_max_gpu_phases for the WHOLE-FRAME span. The per-phase
// pairs are deliberately first-open-only (see gpu_begin_written below), which
// makes them a lower bound on a pass rather than its total - useful for
// relative shape, not for totalling anything. The frame pair carries no such
// limit: it brackets the entire recorded command buffer exactly once, so
// frame_gpu_ms is a true per-frame total rather than a lower bound. That is
// the ONLY property the contrast establishes; the scope caveat below applies
// to the frame pair in full.
//
// It is NOT full frame latency. The span starts after the query reset and
// ends after the last recorded command, so it excludes the acquire wait,
// compositor/present idle, and any GPU work between submits. Subtracting it
// from the frame period does not yield a stall. What it supports is one
// direction only: frame_gpu_ms well below the period means the recorded GPU
// work completes early, so the limiter is elsewhere - it does not identify
// where, since driver CPU cost, engine work and present pacing all sit
// outside this span.
constexpr u32 k_gpu_queries_per_slot = 2 * (k_max_gpu_phases + 1);
constexpr u32 k_gpu_frame_phase = k_max_gpu_phases;

// Occlusion queries (4B-HWOCC). One VK_QUERY_TYPE_OCCLUSION pool of
// R5_FRAMES_IN_FLIGHT * R5_OCCQ_PER_SLOT queries; frame slot `s` owns
// [s*R5_OCCQ_PER_SLOT, (s+1)*R5_OCCQ_PER_SLOT) exactly like the timestamp
// pool's per-slot ranges. Non-precise (control flags 0), so no device feature
// is required. R5_OCCQ_NONE is what VK_HW::OccqBegin returns when it did not
// record a query (pool missing, frame not open, slot full): every consumer
// treats it as "no information, fail open".
constexpr u32 R5_OCCQ_PER_SLOT = 512;
constexpr u32 R5_OCCQ_NONE = ~0u;

// Outcome of one occlusion query of a completed frame use. Invalid means "no
// usable answer" (query unavailable, cancelled by the caller, results call
// failed, pool missing) and must be read as VISIBLE by every consumer: only
// Hidden may cull anything.
enum class EOccqResult : u8
{
	Hidden = 0, // available, zero samples passed
	Visible,    // available, at least one sample passed
	Invalid
};

// -dxdebug window counters of the occlusion primitives, drained by
// VK_HW::OccqLogWindow. Render thread only; bumped only under
// RenderDebug::Enabled().
struct VK_OccqStats
{
	u32 issued = 0;    // OccqBegin calls that recorded a query
	u32 harvested = 0; // entries produced by harvests (= hidden + visible + invalid)
	u32 hidden = 0;
	u32 visible = 0;
	u32 invalid = 0;
	u32 overflow = 0;  // OccqBegin calls refused because the slot's 512 were used
};

// What the last harvest read, kept for the -vkdebug flip report (r5.cpp,
// CRender::occq_apply_harvest). Captured by OccqCollectSlot BEFORE
// OccqResetSlot overwrites the slot's per-use bookkeeping for the NEW use, so
// it describes the use whose results were read. Written unconditionally (a
// handful of stores per frame); only the report is gated on RenderDebug.
struct VK_OccqHarvestInfo
{
	u32 reset_frame = 0;   // Device.dwFrame the READ use's slot reset was recorded
	u32 collect_frame = 0; // Device.dwFrame of the harvest read
	u32 used = 0;          // queries the read use issued
	s32 vk_result = 0;     // vkGetQueryPoolResults' VkResult (0 = SUCCESS, 1 = NOT_READY); 0 when no read happened
	bool reset_cmd = false; // the READ use's reset was vkCmdResetQueryPool (else vkResetQueryPool on the host)
	bool read = false;     // a vkGetQueryPoolResults call happened for this harvest
};

// Where a VK_QueueGuard acquisition of VK_HW::queue_guard happens, for the
// -dxdebug 'VK lock:' census. Submit is the frame-end scope in
// VK_FrameLoop::EndFrame: upload flush + vkQueueSubmit2 + vkQueuePresentKHR
// run under ONE acquisition, so there is no separate present site. Upload is
// VK_HW::SubmitClosedUploadBatches. Other is the queue-idle recovery after a
// failed upload timeline wait.
enum class EVkQueueSite : u32
{
	Submit = 0,
	Upload,
	Other,
	Count
};

// Window counters for VK_QueueGuard, collected only under RenderDebug::Enabled(). "Main"
// is the thread Device.main_thread_id names; everyone else (loader threads)
// is "other" and only counted. Wait time is the blocking acquire after a
// failed try-lock, so uncontended acquisitions cost nothing to time.
struct VK_QueueLockStats
{
	std::atomic<u32> main_acquisitions{0};
	std::atomic<u32> main_contended{0};
	std::atomic<u32> other_contended{0};
	std::atomic<u64> site_wait_us[u32(EVkQueueSite::Count)];
	SLog2UsStats main_wait; // contended main-thread acquisitions only, us
	// An array of std::atomic cannot take a `= {}` default member initializer
	// under MSVC (copy-initialising each element needs the deleted copy
	// ctor, C2280); zero the elements explicitly, the same way SLog2UsStats
	// does.
	VK_QueueLockStats()
	{
		for (auto& s : site_wait_us)
			s.store(0, std::memory_order_relaxed);
	}
};

// Reserve components folded OUT of the driver's live budget by
// DeviceLocalStreamingBudget - both to floor the RAW headroom signal
// (vkResidency.cpp's emergency-OOM guard) and, now, to derive the default
// effective streaming TARGET itself (see DeviceLocalStreamingBudget's own
// comment). One computation, shared by every caller, so the raw-headroom
// reserve and the target's own reserve can never drift into two different
// numbers for the same live state. Filled whenever `out_reserve` is
// supplied; callers that only need the totals may pass nullptr.
//
// rt_bytes is DIAGNOSTIC ONLY and deliberately excluded from total_bytes.
// Render targets are vmaCreateImage'd through the SAME vma_allocator this
// file reads for `usage` (VK_RenderTargets::Stats vs LargestDeviceLocalHeapBudget,
// vkHW.cpp) - so rt_bytes is already fully inside `usage` every caller
// compares against `target`/`raw_free`. Adding it into total_bytes as well
// double-subtracted the same bytes: once because usage already carries them,
// once again because the reserve carved them back out of raw_budget - which
// measured evidence traced directly to the load-time top-mip-skip overshoot
// (a run's target read 13729 MB while usage read up to 14914 MB, 108%, with
// rt_bytes alone 864 of the 1201 MB reserve). Nothing in this port gates RT
// creation itself on this reserve/target - only the texture loader
// (HeapPressureSkip) and the residency controller read it - so the
// "reset/resize overlap" margin the old comment described was never actually
// spent protecting a render-target allocation; it only ever cost texture
// quality. Kept as a field so the evidence (VkLog breakdown) still shows it
// next to the terms that ARE counted.
struct VK_StreamingReserve
{
	u64 rt_bytes = 0;             // diagnostic only - already inside `usage`; see this struct's own comment above
	u64 swapchain_bytes = 0;      // measured swapchain footprint, 0 when the format is unrecognized - NOT vma-tracked, so counted
	bool swapchain_known = false; // FALSE = swapchain_bytes folded into safety_margin_bytes instead of measured
	u64 staging_growth_bytes = 0; // diagnostic only - host staging lives in system RAM, not this heap; excluded from total_bytes (F5)
	u64 safety_margin_bytes = 0;  // fixed floor; doubled by an extra fixed term while swapchain_known is false
	u64 total_bytes = 0;          // swapchain + safety_margin ONLY - rt_bytes and staging_growth excluded, see above
};

class VK_HW
{
public:
	// The one process-wide instance is HWVK; it owns the device, queue, VMA
	// allocator and every handle below, so copies are meaningless.
	VK_HW() = default;
	VK_HW(const VK_HW&) = delete;
	VK_HW& operator=(const VK_HW&) = delete;

	// Shared geometry code (FVisual, FSkinned, DetailManager, D3DUtils) reports
	// every buffer it creates and drops here as HW.stats_manager; the totals
	// surface in the memory statistics. Same member name D3D's HW carries.
	stats_manager stats_manager;

	VkInstance instance = VK_NULL_HANDLE;
	VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
	// TRUE when VK_EXT_debug_utils was actually enabled on the instance. It is
	// requested whenever RenderDebug::MarkersEnabled() (or the validation
	// layer) wants it, independent of validation and of debug_messenger (the
	// messenger exists only under -dxvalidate). By construction it implies
	// MarkersEnabled(): the extension is never enabled otherwise, and the
	// marker causes are sticky for the process.
	bool ext_debug_utils = false;
	// Names a Vulkan object for validation messages and capture tools. No-op
	// unless ext_debug_utils && RenderDebug::MarkersEnabled(); the name is
	// copied by the layer. Name each object once, at creation. Safe from any
	// thread that owns `handle` (vkSetDebugUtilsObjectNameEXT needs no
	// external lock beyond that).
	void SetObjectName(VkObjectType type, uint64_t handle, const char* name);
	// Opens a command-buffer label region; returns TRUE iff one was opened.
	// The caller MUST call LabelEnd exactly when this returned TRUE and not
	// otherwise: gate the close on the result, never on a flag that can change
	// between the two calls. No-op (FALSE) unless ext_debug_utils.
	bool LabelBegin(VkCommandBuffer cmd, const char* name)
	{
		return ext_debug_utils && LabelBeginImpl(cmd, name);
	}
	void LabelEnd(VkCommandBuffer cmd)
	{
		if (ext_debug_utils)
			LabelEndImpl(cmd);
	}
	// Single-point label (vkCmdInsertDebugUtilsLabelEXT): legal anywhere, inside
	// or outside a render-pass instance, and needs no pairing - use it for
	// phase markers that do not nest with render scopes. No-op unless
	// ext_debug_utils.
	void LabelInsert(VkCommandBuffer cmd, const char* name)
	{
		if (ext_debug_utils)
			LabelInsertImpl(cmd, name);
	}
	// Resolves the VK_EXT_debug_utils entry points; called once by
	// CreateInstance right after vkCreateInstance succeeded.
	void InitDebugUtils();
	// Out-of-line halves of LabelBegin/LabelEnd (vkRenderDebug.cpp); call the
	// inline wrappers, not these.
	bool LabelBeginImpl(VkCommandBuffer cmd, const char* name);
	void LabelEndImpl(VkCommandBuffer cmd);
	void LabelInsertImpl(VkCommandBuffer cmd, const char* name);

	// -gpu_breadcrumbs only (otherwise breadcrumb_mode is Off and every call
	// below is an inlined compare). Records "the GPU reached this point" into
	// the command buffer; after a hang/device loss ReportBreadcrumbs names the
	// last point it provably got to. `name` MUST have static storage duration
	// (a literal): the NV path stores its address in the command buffer and the
	// AMD path in a host table read at crash time. Render thread, between
	// BeginFrame and EndFrame.
	EGpuBreadcrumbs breadcrumb_mode = EGpuBreadcrumbs::Off;
	void Breadcrumb(VkCommandBuffer cmd, const char* name)
	{
		if (EGpuBreadcrumbs::Off != breadcrumb_mode)
			BreadcrumbImpl(cmd, name);
	}
	// Called once per frame-slot use by BeginFrame, after the slot's previous
	// submit is known complete (rewinds that slot's ring).
	void BreadcrumbResetSlot(u32 slot)
	{
		if (EGpuBreadcrumbs::AmdMarker == breadcrumb_mode)
			BreadcrumbResetSlotImpl(slot);
	}
	// Logs the breadcrumb state. query_driver = FALSE reads host memory only
	// (crash-handler safe); TRUE may also call into the driver (NV checkpoint
	// readback) and is for r5_wsi_fatal, where the process is still healthy.
	void ReportBreadcrumbs(bool query_driver);
	// Mode negotiation happens in CreateDevice (extension probe); these two own
	// the entry points and the AMD marker ring's lifetime.
	void InitBreadcrumbs();
	void ShutdownBreadcrumbs();
	void BreadcrumbImpl(VkCommandBuffer cmd, const char* name);
	void BreadcrumbResetSlotImpl(u32 slot);
	VkPhysicalDevice physical_device = VK_NULL_HANDLE;
	VkDevice device = VK_NULL_HANDLE;
	VkPhysicalDeviceProperties physical_device_props{};

	u32 queue_family_graphics = u32(-1);
	VkQueue queue_graphics = VK_NULL_HANDLE;

	VkSurfaceKHR surface = VK_NULL_HANDLE;
	// Set by any classified VK_ERROR_SURFACE_LOST_KHR result. Checked by
	// RecreateSwapchain() before it rebuilds the swapchain: a rebuild
	// against the OLD surface would only re-fail identically. Stays set
	// across a failed rebuild attempt; clears only once the surface,
	// swapchain, and frame loop have all been recreated successfully.
	BOOL surface_recreate_pending = FALSE;
	VkSwapchainKHR swapchain = VK_NULL_HANDLE;
	VkFormat swapchain_format = VK_FORMAT_UNDEFINED;
	VkExtent2D swapchain_extent{};
	xr_vector<VkImage> swapchain_images;
	xr_vector<VkImageView> swapchain_views;
	VkColorSpaceKHR swapchain_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	// HDR10 negotiation. CreateSwapchain requests HDR10 when the shared
	// console var ps_r4_hdr10_on is set (R4's switch, read the same way) and
	// grants it only for VK_FORMAT_A2B10G10R10_UNORM_PACK32 +
	// VK_COLOR_SPACE_HDR10_ST2084_EXT - the one pair the dev-mt PQ/Rec.2020
	// output shaders target. There is deliberately no scRGB/FP16 fallback: that
	// would present PQ-encoded values as linear scRGB. An unsupported request
	// falls back to the SDR pair.
	//
	// hdr10_requested is the request CreateSwapchain last honoured. A full
	// teardown/rebuild (vid_restart, resize, surface loss) re-reads the console
	// var, because it also recreates the render targets that read it; the
	// in-place same-shape rebuild (RebuildSwapchainSameShape) keeps targets
	// and therefore keeps this value, so toggling the cvar only takes effect
	// on the next full rebuild (vid_restart, resize or surface loss), as in R4.
	BOOL hdr10_requested = FALSE;
	// TRUE only while the live swapchain actually negotiated
	// A2B10G10R10_UNORM_PACK32 + HDR10_ST2084_EXT. FALSE when HDR10 was not
	// requested, was requested but unsupported, or no swapchain exists.
	BOOL hdr10_negotiated = FALSE;
	bool hdr10_active() const { return !!hdr10_negotiated; }

	VmaAllocator vma_allocator = VK_NULL_HANDLE;
	// Largest DEVICE_LOCAL heap (index, physical size), resolved once right
	// after vma_allocator is created and cleared in DestroyDevice, so a device
	// recreate re-resolves it. Valid only while vma_allocator is non-null.
	u32 device_local_heap_index = 0;
	u64 device_local_heap_size = 0;

	// Per-draw texture, sampler and constant binding goes through this rather
	// than through allocated descriptor sets: it reproduces D3D11's slot-bind
	// semantics with no set lifetime to manage. maxPushDescriptors is small
	// (32 on the desktop vendors), so the descriptor set layout has to be built
	// from what a shader actually reflects, never from the full slot range.
	PFN_vkCmdPushDescriptorSetKHR vkCmdPushDescriptorSet = nullptr;
	u32 max_push_descriptors = 0;

	// VK_EXT_swapchain_colorspace, probed and enabled at INSTANCE creation
	// (unlike every other probed flag on this class, which is device-level)
	// because the extension only adds VkColorSpaceKHR enum values - without
	// it enabled the spec limits vkGetPhysicalDeviceSurfaceFormatsKHR to
	// reporting VK_COLOR_SPACE_SRGB_NONLINEAR_KHR alone, and using any other
	// VkColorSpaceKHR value in vkCreateSwapchainKHR is spec-undefined
	// without it. Prerequisite for CreateSwapchain's HDR10 negotiation (gated
	// by ps_r4_hdr10_on) to see or select anything beyond the SDR pair at all.
	BOOL ext_swapchain_colorspace = FALSE;

	// tessellationShader, probed at device creation and enabled only when the
	// physical device actually reports it. FALSE degrades: the pipeline layer
	// must not bake a patch-topology pipeline and the tess.hs/tess.ds blenders
	// render flat, matching what R4 does on a pre-FL11 card - it must never
	// reach vkCreateDevice as a hard requirement, because doing so would fail
	// device creation outright on hardware that boots everything else fine.
	BOOL has_tessellation = FALSE;

	// VK_GOOGLE_hlsl_functionality1 / VK_GOOGLE_user_type: optional decoration-
	// only device extensions, enabled in CreateDevice when advertised. DXC's
	// -fspv-reflect output uses the matching SPV_GOOGLE_* extensions and
	// *DecorateString instructions; a device without them rejects those words
	// (VUID-VkShaderModuleCreateInfo-pCode-08742), so CreateShaderModule hands
	// the driver a stripped in-memory copy whenever either is FALSE. The
	// stored/hashed/reflected SPIR-V (VK_ShaderCache, .spv on disk) is never
	// touched.
	BOOL ext_google_hlsl_functionality1 = FALSE;
	BOOL ext_google_user_type = FALSE;

	// Negotiated Vulkan API version (VK-14). instance_api_version is what
	// vkCreateInstance was asked for (1.4 when the loader reports it, else 1.3;
	// -vkapi13 pins 1.3); device_api_version = min(instance, the physical
	// device's apiVersion) is the core level the logical device actually
	// provides. Everything R5 calls is 1.3 core - 1.4-only core entry points
	// are never called without a device_api_version >= VK_API_VERSION_1_4
	// guard, so a 1.3 driver (Pascal/Polaris/Win10) behaves exactly as before.
	u32 instance_api_version = VK_API_VERSION_1_3;
	u32 device_api_version = VK_API_VERSION_1_3;

	// hostQueryReset (Vulkan 1.2 core feature), enabled whenever reported. TRUE
	// means vkResetQueryPool may be used: the timestamp and occlusion pools are
	// reset on the HOST at BeginFrame (after the slot's timeline wait) instead of
	// recording vkCmdResetQueryPool into every frame's command buffer. FALSE
	// keeps the command-buffer reset.
	BOOL has_host_query_reset = FALSE;
	// occlusionQueryPrecise reported (and therefore enabled) by the device.
	BOOL has_occlusion_query_precise = FALSE;

	// Optional extension capabilities, probed at device creation and enabled only
	// when the device both advertises the extension and reports the feature. This
	// round publishes flags + a capability log line only; no consumer is wired
	// (consumers must read the flag, never the extension name).
	//  - has_maintenance5: VK_KHR_maintenance5.
	//  - has_host_image_copy: VK_EXT_host_image_copy (vkCopyMemoryToImageEXT /
	//    vkTransitionImageLayoutEXT: zero-staging small uploads). Its entry points
	//    are not loaded yet.
	//  - has_eds3_polygon_mode / has_eds3_color_write_mask:
	//    VK_EXT_extended_dynamic_state3 with extendedDynamicState3PolygonMode /
	//    extendedDynamicState3ColorWriteMask enabled (and only those two).
	//  - has_custom_border_color(_without_format) + max_custom_border_color_samplers:
	//    VK_EXT_custom_border_color (customBorderColors /
	//    customBorderColorWithoutFormat, maxCustomBorderColorSamplers).
	BOOL has_maintenance5 = FALSE;
	BOOL has_host_image_copy = FALSE;
	BOOL has_eds3_polygon_mode = FALSE;
	BOOL has_eds3_color_write_mask = FALSE;
	BOOL has_custom_border_color = FALSE;
	BOOL has_custom_border_color_without_format = FALSE;
	u32 max_custom_border_color_samplers = 0;

	// geometryShader, probed at device creation like tessellationShader
	// above, but with no degrade path: the fluid simulation's base grid
	// pass binds a real geometry-shader module with no CPU-side substitute,
	// so r5_device_suitable rejects a device that does not report this
	// before CreateDevice ever runs. Stays TRUE by construction; probed and
	// logged anyway so a future change to that gate cannot silently start
	// requesting an unreported feature.
	BOOL has_geometry_shader = FALSE;

	// samplerAnisotropy, probed for the same reason as geometryShader above:
	// VK_SamplerCache::GetOrCreate enables anisotropic sampling whenever the
	// console aniso setting is above 1x with no feature check of its own, so
	// an unsupported device would hit VUID-VkSamplerCreateInfo-
	// anisotropyEnable-01070 the first time an anisotropic sampler is
	// created. r5_device_suitable rejects such a device outright instead of
	// letting that happen.
	BOOL has_sampler_anisotropy = FALSE;

	// fillModeNonSolid, probed at device creation. Degrades like
	// tessellationShader: FALSE means VK_POLYGON_MODE_LINE/POINT is illegal
	// (VUID-VkPipelineRasterizationStateCreateInfo-polygonMode-01507), so every
	// pipeline must clamp polygonMode to FILL. Live non-solid callers exist
	// (R5DebugRender::SetFillMode, uber_deffer wireframe states via
	// VK_PipelineKey::fill_mode -> r5_polygon_mode in vkPipeline.cpp).
	BOOL has_fill_mode_non_solid = FALSE;

	// independentBlend, probed and enabled when reported (core 1.0 feature,
	// universal on desktop). TRUE lets VK_PipelineManager::Build give each colour
	// attachment its own blend/write-mask entry, which is what masks off an
	// attachment the pixel shader declares no output for (a PS that writes only
	// SV_Target0 into a scope with rt_Heat / motion vectors attached:
	// ModuleFragmentOutputMask). FALSE keeps the one canonical entry for every
	// attachment (VUID-VkPipelineColorBlendStateCreateInfo-pAttachments-00605),
	// and Build falls back to it whenever the per-attachment masks would differ.
	BOOL has_independent_blend = FALSE;

	// samplerMirrorClampToEdge (Vulkan 1.2 core feature, VUID-VkSamplerCreateInfo-
	// addressModeU-01079): probed at device creation and enabled only when the
	// device reports it. FALSE = a sampler must not use
	// VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE; VK_SamplerCache falls back
	// to CLAMP_TO_EDGE (closest remaining D3D MIRRORONCE behaviour).
	BOOL has_mirror_clamp_to_edge = FALSE;

	// imageCubeArray, probed at device creation. Degrades like
	// tessellationShader: nothing in this backend creates a
	// VK_IMAGE_VIEW_TYPE_CUBE_ARRAY view (point-light shadows are six flat
	// 2D targets, env cubes are a plain VK_IMAGE_VIEW_TYPE_CUBE), so FALSE
	// here has no observable effect today.
	BOOL has_image_cube_array = FALSE;

	// multiDrawIndirect, probed at device creation. Gates VK_IndirectRing
	// (vkIndirectRing.h): without it a vkCmdDrawIndexedIndirect with
	// drawCount > 1 is illegal, so the ring is never created and the 5B
	// shadow groups use the direct vkCmdDrawIndexed loop instead.
	BOOL has_multi_draw_indirect = FALSE;

	// shaderStorageImageExtendedFormats, probed alongside tessellationShader.
	// R16_SFLOAT (rt_ssao, for the HDAO-ultra compute kernel) is not in
	// Vulkan's core-mandatory storage-image format set, so creating that
	// image with VK_IMAGE_USAGE_STORAGE_BIT is only portable when this is
	// TRUE. FALSE means the HDAO-ultra path must fall back to the
	// pixel-shader HDAO kernel rather than create the storage image.
	BOOL has_storage_ext_formats = FALSE;

	// Texel-buffer format features for the shader bus buffer lanes
	// (r5_bus_buffers.cpp), probed from VkFormatProperties::bufferFeatures at
	// device creation. The Vulkan core guarantees most of these, but the bus
	// asks the device rather than assuming, and refuses its buffer lanes
	// cleanly when a feature is missing.
	//   has_bus_texel_srv:    UNIFORM_TEXEL_BUFFER on R32G32B32A32_SFLOAT and
	//                         R32G32B32A32_UINT (Buffer<float4> / Buffer<uint4>).
	//   has_bus_texel_uav:    STORAGE_TEXEL_BUFFER on those two and on R32_UINT
	//                         (RWBuffer<float4> / RWBuffer<uint4> / RWBuffer<uint>).
	//   has_bus_texel_atomic: STORAGE_TEXEL_BUFFER_ATOMIC on R32_UINT
	//                         (InterlockedAdd on a RWBuffer<uint>).
	BOOL has_bus_texel_srv = FALSE;
	BOOL has_bus_texel_uav = FALSE;
	BOOL has_bus_texel_atomic = FALSE;

	//	VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT on A2B10G10R10 UINT, SINT and SNORM,
	//	the family D3DDECLTYPE_UDEC3 / DEC3N elements fetch (VUID-00623). Off
	//	means those elements are refused as unmapped (vkVertexLayout.cpp).
	BOOL has_vertex_fetch_a2b10g10r10 = FALSE;
	//	A2B10G10R10_SINT vertex fetch, probed apart from UINT/SNORM above: it is
	//	only reached by the signedness coercion (VUID-00623) and is often absent
	//	on AMD/Intel where UDEC3/DEC3N themselves are fine.
	BOOL has_vertex_fetch_a2b10g10r10_sint = FALSE;
	//	VK_EXT_vertex_attribute_robustness with vertexAttributeRobustness
	//	enabled: a VS input with no attribute description reads (0,0,0,1), so
	//	VK_VertexLayout adds no placeholder attribute (vkVertexLayout.h).
	BOOL has_vertex_attribute_robustness = FALSE;

	// shaderStorageImageReadWithoutFormat / shaderStorageImageWriteWithoutFormat,
	// probed and enabled alongside the two above. A mounted compute kernel that
	// declares RWTexture2D<...> without a [[vk::image_format]] attribute
	// compiles to an OpTypeImage with Unknown format. The shader compiler
	// probes DXC for that support once per DLL load; when unsupported,
	// ordinary shaders still compile without the flag and shaders declaring
	// unformatted storage images are refused, so the bytecode contract stays
	// device-independent, and Unknown is only legal to read or write with
	// these features present.
	// has_unformatted_storage_images is the gate callers want: HLSL RWTexture
	// access lowers to OpImageRead for a load and OpImageWrite for a store, so
	// an unformatted storage image needs both halves. The halves are kept
	// separately so the refusal can name which one is missing.
	// FALSE does not degrade quietly: VK_ConstantTable::ParseResources refuses
	// any module declaring an unformatted storage image, because there is no
	// correct descriptor to bind for one and a guessed format would be wrong
	// silently. A kernel that names its format explicitly is unaffected.
	BOOL has_storage_image_read_without_format = FALSE;
	BOOL has_storage_image_write_without_format = FALSE;
	BOOL has_unformatted_storage_images = FALSE;

	// DXGI factory-level tearing capability (IDXGIFactory5::
	// CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING)), queried
	// once in CreateDevice via a dynamically-loaded dxgi.dll so this
	// Vulkan-only translation unit needs no static dxgi.lib link. An OS/
	// driver capability answer, not proof the attached monitor supports
	// VRR. Present-mode selection also requires Vulkan's own
	// VK_PRESENT_MODE_IMMEDIATE_KHR to be enumerated - neither alone is
	// sufficient.
	BOOL supports_present_allow_tearing = FALSE;

	// VK_EXT_graphics_pipeline_library: NOT currently probed or enabled.
	// CreateDevice neither queries nor requests this extension, and no
	// capability flag for it exists on this class - the pipeline-library
	// split (vertex-input libraries per declaration, fragment-output
	// libraries per render-target format set) a future pre-warm design could
	// use remains unimplemented. Pipeline creation stays monolithic.

	// Residency accelerator flags (optional, parallel with the portable
	// full-image streamer that remains the correctness baseline). Probed and
	// enabled at device creation exactly like has_tessellation /
	// has_storage_ext_formats above: TRUE only when the driver both advertises
	// the extension AND reports the matching VkPhysicalDeviceFeatures2-chained
	// feature TRUE. No texture policy, pool or per-resource priority call is
	// implied by these flags - a priority-pool consumer reads them to decide
	// whether it has anything to call at all.
	//
	// ext_pageable_device_local_memory depends on ext_memory_priority (the
	// device extension and its VkPhysicalDevicePageableDeviceLocalMemoryFeaturesEXT
	// feature are only meaningful together per spec), so it can only be TRUE
	// when ext_memory_priority is also TRUE. ext_memory_priority may be TRUE on
	// its own: VMA can use
	// VK_EXT_memory_priority for its own priority hinting
	// (VMA_ALLOCATOR_CREATE_EXT_MEMORY_PRIORITY_BIT below) independently of
	// whether pageable device-local memory is ever available.
	BOOL ext_memory_priority = FALSE;
	BOOL ext_pageable_device_local_memory = FALSE;

	// vkSetDeviceMemoryPriorityEXT is not loaded: its only caller
	// (VK_TextureRegistry::SetPriority) was never invoked and has been removed.
	// A future per-resource priority pool loads it itself, gated on
	// ext_pageable_device_local_memory.

	// One depth-stencil token for the whole renderer. R4 uses
	// D24_UNORM_S8_UINT, which AMD and Intel do not expose as a depth-stencil
	// attachment at all - probing per vendor would make R5 behave differently
	// per machine, and any shader reconstructing from depth would see a
	// different format depending on who ran it. D32_SFLOAT_S8_UINT is
	// universal; verified against the device at create, not assumed.
	VkFormat depth_stencil_format = VK_FORMAT_D32_SFLOAT_S8_UINT;

	// D32_SFLOAT DEPTH-ONLY capability, probed once at device create beside
	// depth_stencil_format above. Vulkan only guarantees that at least one
	// of X8_D24_UNORM_PACK32 or D32_SFLOAT supports
	// DEPTH_STENCIL_ATTACHMENT_BIT - D32_SFLOAT alone is not
	// unconditionally mandated, so this is queried rather than assumed.
	// SAMPLED_IMAGE_BIT is checked too because shadow maps are sampled, not
	// just rendered into; attachment support alone would not answer whether
	// the format is usable for them. DIAGNOSTIC ONLY: nothing branches on
	// these two members. The shadow-map format choice (vkSH_RT.cpp's
	// r5_shadow_depth_format, behind r5_d3dfmt_to_vk's D32F_LOCKABLE token)
	// queries VK_FORMAT_D32_SFLOAT itself because it also needs
	// SAMPLED_IMAGE_FILTER_LINEAR, which this probe does not record; they
	// only feed the device-capability log line. depth_stencil_format above is
	// untouched by this probe.
	BOOL depth_only_d32_attachment_capable = FALSE;
	BOOL depth_only_d32_sampled_capable = FALSE;

	// Fallback target for graphics-stage buffer descriptors the renderer does
	// not populate yet (PAR-09 / VK-22: StructuredBuffer / Buffer<T> SRVs and
	// RWBuffer/RWStructuredBuffer UAVs): one 16-byte ZEROED buffer plus texel
	// views of it, created in CreateDevice and destroyed in DestroyDevice. They
	// are members of the HWVK global, so the ADDRESS of each view is stable for
	// pTexelBufferView for as long as the device lives; VK_NULL_HANDLE when
	// creation failed (callers must skip the draw then, never write a null
	// descriptor - VUID-08114 needs robustness2/nullDescriptor).
	//  - dummy_buffer: UNIFORM_TEXEL | STORAGE_TEXEL | STORAGE | UNIFORM buffer
	//    usage, so it is also bindable as a plain storage/uniform buffer
	//    (VK_WHOLE_SIZE = 16 bytes).
	//  - dummy_texel_view_uniform / dummy_texel_view_storage: one R32G32B32A32_SFLOAT
	//    texel (the whole buffer) for float4 Buffer<T> / RWBuffer<T>.
	//  - dummy_texel_view_uint / dummy_texel_view_sint: R32_UINT / R32_SINT (4
	//    texels each) for Buffer<uint> and Buffer<int> (and RWBuffer<>): the
	//    view's numeric type must match the shader's declared Sampled Type, so
	//    VK_BufferBind::elem (reflected) picks the view, never a guess.
	// The contents are never written by the renderer; a PS UAV that writes to
	// it just scribbles on this scratch (never read back as scene data).
	VkBuffer dummy_buffer = VK_NULL_HANDLE;
	VmaAllocation dummy_buffer_alloc = VK_NULL_HANDLE;
	VkBufferView dummy_texel_view_uniform = VK_NULL_HANDLE;
	VkBufferView dummy_texel_view_storage = VK_NULL_HANDLE;
	VkBufferView dummy_texel_view_uint = VK_NULL_HANDLE;
	VkBufferView dummy_texel_view_sint = VK_NULL_HANDLE;

	// One-shot command pool for load-time transfers, under queue_guard: the
	// render-target registry's initial layout transition, texture mip uploads
	// and static geometry buffers all record here and submit on the graphics
	// queue. Deliberately not a dedicated transfer queue: uploads are consumed
	// by the graphics queue itself and ordered by barriers, so a second queue
	// buys no overlap while requiring a per-resource ownership release/acquire
	// pair the validation layers do not reliably police.
	// Load-time only; the frame loop has its own per-frame pools.
	// Externally synchronized by m_upload_batch_guard (NOT queue_guard): every
	// allocate, record, end and free of an upload command buffer happens under
	// it - see the batched upload API below.
	VkCommandPool upload_pool = VK_NULL_HANDLE;

	// A VkQueue is externally synchronized, and three unrelated paths submit:
	// the frame loop, the upload batches and the render-target one-shots,
	// all on the graphics queue. During a level load all of them run at once -
	// loader threads uploading while the render thread submits the loading
	// screen - so every vkQueueSubmit2, wait-idle and present takes this lock.
	// It does NOT cover upload recording any more (that is the upload batch
	// guard's job); it is taken only briefly to submit a closed batch.
	xrCriticalSection queue_guard;
	// -dxdebug lock census fed by VK_QueueGuard, drained by the stats window.
	VK_QueueLockStats queue_lock_stats;

	// Dedicated upload timeline semaphore - separate from FrameLoopVK.timeline
	// (per-frame, owned by the frame loop). Every submit signals its own
	// never-repeated monotonic value and there is no reset step, so a host
	// wait on a value runs with queue_guard released - a loader thread
	// waiting for its OWN already-submitted GPU work never stalls the render
	// thread's next submit/present. Nothing in the renderer waits on the GPU
	// with queue_guard held. Created/destroyed alongside upload_pool in
	// CreateDevice/DestroyDevice.
	VkSemaphore upload_timeline = VK_NULL_HANDLE;
	// Highest upload_timeline value RESERVED so far: the value the currently
	// open upload batch will signal when it is submitted (3.5C-1), or the last
	// submitted batch's value when none is open. A batch reserves its value
	// when it OPENS, so a caller that stamps "my upload retires at most at this
	// value" before the batch is submitted still names a value that WILL
	// signal - every wait or retire on it flushes the batch first
	// (WaitUploadCmd, FlushUploadBatch). A batch whose submit fails is still
	// signalled (signal-only submit) so no reserved value is ever left dangling.
	// std::atomic because VK_TextureRegistry::Release and DestroyStaticBuffer
	// sample it WITHOUT any lock (they must not take one under their own
	// guards); the only writer is the batch-open path, under
	// m_upload_batch_guard.
	std::atomic<u64> upload_timeline_next{0};

	// Batched upload command-buffer API (3.5C-1), built on upload_pool and
	// upload_timeline above. Copies from every loader thread are recorded into
	// ONE shared "batch" command buffer which is submitted with a single
	// vkQueueSubmit2 and a single upload_timeline value, instead of one command
	// buffer + one submit per copy. A caller's span is:
	//
	//   1. AllocateUploadCmd - returns the open batch's command buffer (opening
	//      a new batch, and reserving its timeline value, if none is open) and
	//      returns with m_upload_batch_guard HELD by the calling thread.
	//      FALSE (nothing held) if no command buffer could be allocated.
	//   2. Caller records into it (vkCmdCopyBufferToImage, barriers, ...).
	//      The held batch guard - NOT queue_guard - is what serializes
	//      recording: a VkCommandPool is externally synchronized for recording
	//      into any command buffer allocated from it, and every pool operation
	//      (open, record, end, free) happens under that one guard.
	//   3a. SubmitUploadCmdAsync - joins the copy to the batch, releases the
	//       guard, and flushes the batch if it is full. Never waits. Takes
	//       ownership of `staging` (committed against the BATCH's reserved
	//       value). No host wait, no queue_guard needed by the caller.
	//   3b. SubmitUploadCmd (synchronous callers: the screenshot read-back) -
	//       joins, closes the batch, releases the guard, submits and returns
	//       the batch's value for WaitUploadCmd. FALSE if that batch failed.
	//   4. WaitUploadCmd(value) - flushes the batch first if `value` has not
	//      been submitted yet, then host-waits it with NO lock held (finite
	//      timeout slices that re-check for device loss).
	//
	// A span MUST end in 3a or 3b once step 1 returned TRUE, and nothing
	// between 1 and 3 may call back into this API, wait, or take queue_guard
	// first (see lock order below).
	//
	// A batch is flushed (closed and submitted) when ANY of: its staged bytes
	// reach 16 MiB; its copy count reaches 64; BeginFrame/EndFrame
	// (VK_FrameLoop) run; a WaitUploadCmd / StagingAcquire wait / DrainUploads
	// needs a value that is not submitted yet; DestroyStagingRing discards
	// it at teardown. FlushUploadBatch() is public so any code about to
	// destroy resources the batch may name, or to vkDeviceWaitIdle, can
	// force it (DrainUploads additionally waits for completion).
	//
	// Lock order (outermost first), proven free of inversion by construction:
	//   queue_guard -> m_upload_batch_guard -> { m_upload_list_guard,
	//                                            m_staging_ring_guard }
	// m_upload_batch_guard is NEVER held while queue_guard is taken: a flush
	// closes the batch under the batch guard, RELEASES it, and only then takes
	// queue_guard to submit the closed batches (strictly in timeline-value
	// order, from the m_upload_closed list). A caller that already holds
	// queue_guard (the render-target one-shot, the frame loop) may therefore
	// still enter the span - queue_guard -> batch guard is the allowed
	// direction. m_upload_list_guard and m_staging_ring_guard are leaves.
	//
	// Failure: a batch that cannot be ended or submitted is logged once,
	// counted via r5_note_hard_failure, recorded as failed, and its reserved
	// value is still signalled by a signal-only submit so no wait or retire
	// hangs; SubmitUploadCmd/WaitUploadCmd then return FALSE for that value,
	// and the SubmitUploadCmdAsync that triggered the flush returns FALSE.
	// Copies that joined the batch earlier already returned TRUE and are lost
	// (the one counted hard failure is how that is reported).
	//
	// FreeUploadCmd is a no-op: the command buffer belongs to the batch and
	// is freed once the batch's value has signalled (ReapUploadCmds). It is
	// kept only so the synchronous callers outside this file's owners need no
	// change.
	[[nodiscard]] BOOL AllocateUploadCmd(VkCommandBuffer& out_cmd);
	[[nodiscard]] BOOL SubmitUploadCmd(VkCommandBuffer cmd, u64& out_value);
	[[nodiscard]] BOOL WaitUploadCmd(u64 value);
	void FreeUploadCmd(VkCommandBuffer cmd);
	// Closes the open batch (if any) and submits every closed batch, in value
	// order. Cheap (two atomic loads) when nothing is pending. Never waits for
	// the GPU. Safe to call with or without queue_guard held.
	void FlushUploadBatch();
	// FlushUploadBatch + host-wait until every reserved upload value has
	// signalled. For paths that free resources unconditionally (force
	// collects, teardown) or that are about to vkDeviceWaitIdle: call it
	// BEFORE the idle wait / before the frees. FALSE only if the wait failed.
	[[nodiscard]] BOOL DrainUploads();

	// ---- Persistent staging ring + asynchronous upload submit (plan 2-1) ----
	//
	// The 1-3/5 sequence above ends in a host wait per upload. The ring
	// replaces that: staging memory comes from a few large persistently mapped
	// chunks, sub-allocated linearly and recycled only once the upload
	// timeline has passed the last submit that read them, and the submit
	// itself is never waited on. That is sound without a host wait because
	// every consumer (frame loop, residency, buffer reads) runs on the same
	// graphics queue AFTER the upload in submission order, and the final
	// barrier of each upload makes the data visible to them; only the staging
	// bytes and the command buffer need a completion proof, and the ring
	// provides it.
	//
	// Usage (NO lock held at the acquire - it may block on the GPU):
	//   HWVK.StagingAcquire(bytes, slice); memcpy(slice.mapped, src, bytes);
	//   HWVK.StagingFlush(slice);
	//   VkCommandBuffer cmd;
	//   if (HWVK.AllocateUploadCmd(cmd)) { /* vkCmdCopy*(cmd, slice.buffer, slice.offset ...) + barriers */
	//     ok = HWVK.SubmitUploadCmdAsync(cmd, &slice); } else HWVK.StagingAbandon(slice);
	//   // after SubmitUploadCmdAsync neither `cmd` nor `slice` may be touched again.
	struct StagingChunk;
	struct StagingSlice
	{
		VkBuffer buffer = VK_NULL_HANDLE; // copy source
		VkDeviceSize offset = 0;          // bufferOffset of the slice's first byte; multiple of the copy alignment
		VkDeviceSize size = 0;            // bytes requested
		void* mapped = nullptr;           // CPU pointer to the first byte (write-combined: write only)
		StagingChunk* chunk = nullptr;    // ring-internal
	};
	// Reserves `bytes` of staging. May block waiting for the GPU to finish an
	// earlier upload (flushing the pending batch first if the value it waits
	// for has not been submitted), so the caller must hold NO lock
	// (queue_guard and the upload-batch guard in particular). FALSE only if a
	// chunk could not be created or the wait failed (device lost). The slice
	// is exclusively the caller's until SubmitUploadCmdAsync/StagingAbandon.
	[[nodiscard]] BOOL StagingAcquire(VkDeviceSize bytes, StagingSlice& out);
	// Makes CPU writes to the slice visible to the device (no-op on coherent memory).
	void StagingFlush(const StagingSlice& slice);
	// Gives back a slice whose copy was never submitted.
	void StagingAbandon(StagingSlice& slice);
	// Ends the caller's span (see the batched API above) WITHOUT waiting.
	// CALLER HOLDS NO LOCK of its own (it may hold queue_guard; it need not):
	// the batch guard taken by AllocateUploadCmd is released here. Takes
	// ownership of `cmd` and `staging` (which may be null for upload commands
	// with no staging) on BOTH outcomes: the slice is committed against the
	// batch's reserved value and recycles once the timeline reaches it. Returns
	// TRUE when the copy joined the batch; FALSE only when this very call
	// flushed the batch (full) and that batch failed to submit.
	BOOL SubmitUploadCmdAsync(VkCommandBuffer cmd, StagingSlice* staging);
	// Declares that the open upload span copied into a vertex/index buffer
	// (call between AllocateUploadCmd and SubmitUploadCmdAsync/SubmitUploadCmd,
	// i.e. with the batch guard held). The batch then records ONE
	// TRANSFER_WRITE -> VERTEX_ATTRIBUTE_READ|INDEX_READ memory barrier right
	// before vkEndCommandBuffer instead of one buffer barrier per copy: a batch
	// is never waited on and the buffers are only ever read by LATER
	// submissions, so a single end-of-batch barrier orders them identically.
	void NoteUploadedGeometryBuffer() { m_upload_geometry_barrier_pending = true; }
	// Pipeline stages that may consume a freshly uploaded image - the
	// destination scope of an upload's final barrier (narrower than
	// ALL_COMMANDS): every shader stage that can sample it, plus TRANSFER (the
	// umbrella over copy/blit/resolve/clear, so a direct vkCmdBlitImage reader
	// is ordered too) for transfer readers. Pair with
	// SHADER_SAMPLED_READ (| TRANSFER_READ). Since
	// the upload is no longer host-waited, this scope is what orders EVERY
	// consumer after the copy, so a stage missing here is a race, not a
	// missed optimisation. Compute and geometry shaders always exist on this
	// device; tessellation stages only when the feature was enabled.
	VkPipelineStageFlags2 UploadConsumerStages() const
	{
		VkPipelineStageFlags2 stages = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
			VK_PIPELINE_STAGE_2_GEOMETRY_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
			VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		if (has_tessellation)
			stages |= VK_PIPELINE_STAGE_2_TESSELLATION_CONTROL_SHADER_BIT |
				VK_PIPELINE_STAGE_2_TESSELLATION_EVALUATION_SHADER_BIT;
		return stages;
	}

	// Static geometry buffers. A VkBuffer carries no allocation record and the
	// shared layer only ever holds the handle, so the allocation lives here -
	// same reason VK_TextureRegistry exists for images.
	void RegisterStaticBuffer(VkBuffer buffer, VmaAllocation alloc);
	// retires against the frame timeline; the free happens in CollectStaticBuffers
	void DestroyStaticBuffer(VkBuffer buffer);
	// force = TRUE ignores the timeline and frees everything retired. Only
	// legal with the device idle - a level transition, never mid-frame.
	void CollectStaticBuffers(BOOL force = FALSE);
	void DestroyAllStaticBuffers();
	// live/retired counts and bytes, for the leak dump on allocation failure
	void StaticBufferStats(u32& live, u32& retired, u64& bytes) const;
	// Attribution-only bytes retained by the deferred-free list.
	u64 StaticBufferRetiredBytes() const;

	// Largest DEVICE_LOCAL heap's raw VmaBudget - factored out of
	// HeapPressureSkip (below) so the automatic residency controller reads the
	// SAME heap/budget/usage HeapPressureSkip's load-time skip decision does,
	// rather than re-deriving heap selection a second time and risking the two
	// disagreeing about which heap "the" pressure heap is. FALSE (both
	// outputs left 0) before vma_allocator exists - matches
	// HeapPressureSkip's own early-out.
	BOOL LargestDeviceLocalHeapBudget(u64& out_budget, u64& out_usage, u64* out_internal_slack = nullptr);
	// EFFECTIVE STREAMING TARGET, the soft ceiling the demand-aware
	// residency controller (vkResidency.cpp) steers usage toward:
	//
	//   default  = raw VmaBudget::budget - reserve (see VK_StreamingReserve),
	//              floored at 0
	//   ceiling  = VkMemoryHeap::size * r__vk_streaming_budget (the heap's
	//              PHYSICAL size, which never moves for a given device)
	//   out_target = min(default, ceiling)
	//
	// `default` is what the driver is ACTUALLY willing to hand out right
	// now, minus the same reserve the raw-headroom signal already carves
	// out (swapchain footprint, staging growth to its peak, a fixed safety
	// margin - NOT render-target bytes, which are already inside `usage`
	// itself and would double-subtract if folded into the reserve too; see
	// VK_StreamingReserve's own comment) - so it reacts to real external
	// pressure (another application, the desktop compositor, holding VRAM)
	// instead of assuming the whole physical heap is always available.
	// `ceiling` is the configurable r__vk_streaming_budget fraction of the
	// FIXED physical size: it no longer IS the target, it BOUNDS it, so a
	// driver that briefly over-reports its live budget can still never
	// push the default past a known fraction of physical VRAM (never
	// silently consuming the entire WDDM budget). Supply
	// `out_physical_target` when telemetry must distinguish that ceiling
	// from the effective `out_target`; `out_target < out_physical_target`
	// then means exactly "the live-budget-derived default is the binding
	// term this call", not "the driver clipped it" (the old single-clip
	// reading) - both are still worth telling apart in the evidence, which
	// `out_reserve` (when supplied) exists to do component-by-component.
	//
	// SOFT target, not a cap. Fixed allocations - render targets, static
	// buffers, the swapchain, constant rings - are not demotable, so if they
	// alone exceed it nothing in this port can bring usage back under, and
	// the controller must stay bounded rather than demote every texture
	// chasing an unreachable number (see vkResidency.cpp's soft-target
	// invariant). Nothing here enforces the target; it is a signal.
	//
	// HeapPressureSkip below deliberately does NOT use it for its own
	// decision - that gate reads raw budget only, because a load-time
	// decision cannot be undone. It still reads `out_target`/
	// `out_physical_target`/`out_reserve` for its own (rare, band-change-
	// gated) log line, so the two gates' evidence never disagrees about
	// what "the" effective target currently is.
	// Trailing out_heap_size / out_budget_fraction / out_staging_current /
	// out_staging_peak duplicate values this function already computes
	// internally (the heap's fixed physical size, the clamped
	// r__vk_streaming_budget fraction that derives `ceiling`, and the
	// StagingCurrentBytes()/StagingPeakBytes() pair `reserve.staging_growth_bytes`
	// is derived from) - added purely as extra OUTPUT, no new computation,
	// so VK_HW::HeapPressureSkip's own budget log line reads the same
	// single computation instead of re-deriving any of them and risking a
	// second copy that drifts from this one.
	BOOL DeviceLocalStreamingBudget(u64& out_target, u64& out_usage,
	                                u64* out_raw_budget = nullptr, u64* out_internal_slack = nullptr,
	                                u64* out_physical_target = nullptr,
	                                VK_StreamingReserve* out_reserve = nullptr,
	                                u64* out_heap_size = nullptr, float* out_budget_fraction = nullptr,
	                                u64* out_staging_current = nullptr, u64* out_staging_peak = nullptr);

	// Detailed VMA block occupancy for the SAME heap - answers whether
	// demotion slack is trapped inside mixed live blocks (blocks stay
	// non-empty, driver cannot reclaim them) or is accumulating in blocks
	// VMA could return. vmaCalculateStatistics walks every allocation:
	// callers MUST throttle (residency's ~1 Hz gauge, never per-draw).
	BOOL DeviceLocalBlockStats(u32& out_block_count, u32& out_alloc_count, u64& out_block_bytes, u64& out_alloc_bytes);

	// Read-only snapshot of the memory-adjacent quantities VK_HW owns,
	// taken once per reset phase. Static-buffer and staging fields are
	// coherent within their respective guards. VMA is one API sample; its
	// counters and the separate owner domains are not globally atomic -
	// matching VK_RenderTargets::SnapshotMemory / VK_TextureRegistry::
	// SnapshotMemory / r5_vk_residency_telemetry, each its own owner-locked
	// domain. vma_valid is TRUE only when both vma_allocator and
	// physical_device are present and a DEVICE_LOCAL heap was selected;
	// otherwise every vma_* field stays at its zero default, distinct from
	// a selected heap that genuinely reports zero usage.
	struct ResetMemorySnapshot
	{
		BOOL vma_valid = FALSE;
		u32 vma_heap = 0;
		u32 vma_block_count = 0;
		u32 vma_allocation_count = 0;
		u32 static_live_count = 0;
		u32 static_retired_count = 0;
		u64 vma_usage = 0;
		u64 vma_budget = 0;
		u64 vma_block_bytes = 0;
		u64 vma_allocation_bytes = 0;
		u64 vma_slack_bytes = 0;
		u64 static_live_bytes = 0;
		u64 static_retired_bytes = 0;
		u64 staging_current_bytes = 0;
		u64 staging_peak_bytes = 0;
	};
	// Selects the current physical_device's largest DEVICE_LOCAL heap
	// directly (never device_local_heap_index or its non-device-local
	// fallback - LargestDeviceLocalHeapBudget/DeviceLocalBlockStats above
	// still use that member; this normally selects the same heap). Reads
	// vmaGetHeapBudgets once for it.
	ResetMemorySnapshot SnapshotResetMemory() const;

	// Extra top-mip skip the texture loader should apply right now, from
	// device-heap pressure. R4 needs no such thing: WDDM pages device memory,
	// so an oversubscribed D3D11 texture set degrades into bus traffic instead
	// of failing. Vulkan reports the real budget and vmaCreateImage fails
	// outright - and an optimal-tiling image often cannot be placed in host
	// memory at all, because memoryTypeBits is the driver's call. So R5 keeps
	// the set inside the budget by loading smaller mips once the heap fills.
	//
	// Reads the RAW driver budget, never the physical target above: a
	// load-time mip decision cannot be undone by the loader, so driving it
	// from the lower target would let load ORDER decide which textures stay
	// blurred forever. Latched into bands with downward hysteresis so the
	// driver's own budget jitter cannot flap it mid-level-load. Safe to call
	// from several loader threads at once.
	u32 HeapPressureSkip();
	// One-shot dump of the memory types, so a logged memoryTypeBits mask is
	// decodable after the fact.
	void LogMemoryTypes();

	[[nodiscard]] BOOL CreateInstance(BOOL enable_validation);
	// full bring-up: surface, physical device, logical device, queues, swapchain
	[[nodiscard]] BOOL CreateDevice(HWND hwnd, u32 width, u32 height);
	// WSI surface-loss recovery: destroys the current swapchain (a
	// swapchain outliving its surface is invalid) and the dead VkSurfaceKHR,
	// creates a fresh Win32 surface on the same hwnd, and re-validates
	// present support on the already-selected graphics/present queue
	// family. Physical device/logical device/instance are untouched - only
	// the surface and swapchain are believed lost, never the device itself.
	// Caller (RecreateSwapchain, r5_stubs.cpp) still calls CreateSwapchain
	// afterward; this only replaces `surface`.
	[[nodiscard]] BOOL RecreateSurface(HWND hwnd);
	// also handles resize: passes the old swapchain to vkCreateSwapchainKHR
	// relatch_hdr10_request: TRUE re-reads ps_r4_hdr10_on (full rebuild, which
	// also recreates the render targets that read it); FALSE keeps the request
	// the live swapchain was created with (in-place rebuild, targets kept).
	[[nodiscard]] BOOL CreateSwapchain(u32 width, u32 height, BOOL relatch_hdr10_request = TRUE);
	// Cheap preflight for CreateSwapchain's surface-capability refusals (image
	// usage, composite alpha): FALSE when the existing surface cannot back the
	// swapchain, so a caller can decline before destroying anything. TRUE when
	// supported or when the surface is lost/unqueryable (the rebuild decides).
	// log_reason logs the refusal at Error severity.
	[[nodiscard]] BOOL SwapchainRequestSupported(BOOL log_reason = FALSE) const;
	// Swapchain-only rebuild: TRUE iff the replacement swapchain has the same
	// extent/format/colour space/image count as the one it replaced (see the
	// definition for the preconditions and the FALSE contract).
	[[nodiscard]] BOOL RebuildSwapchainSameShape(u32 width, u32 height);
	void DestroySwapchain();
	void DestroyDevice();

	// standalone probe for renderer-list support checks: can we get a
	// Vulkan 1.3 device with the features R5 requires? Leaves no state behind.
	static BOOL test_hw();

	// VK_NULL_HANDLE on failure, after logging what failed and for which shader.
	// Every stage goes through here: the shader traits, and create_shader_vk for
	// vs/ps/gs. Also classifies the fragment stage's kill/demote usage and mints
	// the module's identity number (m_module_records below) - the single choke
	// point where the raw SPIR-V words are still in hand.
	[[nodiscard]] VkShaderModule CreateShaderModule(const void* spv, size_t spv_size, LPCSTR debug_name);

	// TRUE if the module contains OpKill/OpTerminateInvocation/
	// OpDemoteToHelperInvocation(EXT) - i.e. an alpha-tested corpus PS
	// (shadow_direct_base_aref.ps and friends) that discards fragments and so
	// must keep running even with zero colour attachments bound - or a
	// BuiltIn FragDepth decoration (an SV_Depth writer such as
	// models_scope_zwrite.ps), which is the draw's depth output and must keep
	// running for the same reason. The name stays "discard"; the contract is
	// "has an effect on the depth attachment, never strip it". FALSE for
	// every module CreateShaderModule has not classified (non-fragment
	// stages, or VK_NULL_HANDLE) - vkPipeline.cpp's caller only asks this for
	// a non-null key.ps, so the safe default there is "assume no discard,
	// module never even reached this map" cannot happen in practice, but
	// treating an unknown handle as "no discard" (rather than "has discard")
	// is still the conservative direction for the ONE caller that matters:
	// the pipeline builder only ever OMITS a fragment stage on the strength of
	// this answer, never adds discard behaviour that was not compiled in.
	bool ModuleHasDiscard(VkShaderModule m) const;

	// Bit i set = the fragment module writes colour output Location i (an
	// OpVariable in the Output storage class decorated Location, arrays
	// expanded to every location they cover) - the SV_Target slots the PS
	// declares. ~0u means "unknown, do not mask": a handle with no record, a
	// non-fragment module, or an output interface the scan does not model (a
	// struct-typed output, an undecorated one). Recorded from the SPIR-V
	// words in CreateShaderModule, so it is a pure function of the module and
	// the PSO cache key's ps_id already names it. VK_NULL_HANDLE answers 0:
	// no fragment stage writes nothing.
	u32 ModuleFragmentOutputMask(VkShaderModule m) const;

	// The identity number CreateShaderModule minted for this module, as printed
	// by its "VK module:" record. 0 for VK_NULL_HANDLE and for any handle this
	// device never created, which is what makes the pipeline record able to say
	// "module unknown" instead of naming module 0 as if it were real. The
	// pipeline identity record carries these numbers rather than re-deriving a
	// name, because a corpus name is not unique across option sets and the
	// number is.
	u32 ModuleId(VkShaderModule m) const;

	// A fragment module for the pair (vs, ps) in which every user-defined
	// input the vertex module does not write is a zero-initialised Private
	// variable: D3D11 reads an unmatched VS->PS input as zero, Vulkan leaves it
	// undefined and the layer reports VUID-RuntimeSpirv-OpEntryPoint-08743
	// (see vkInterfaceFill.h). VK_NULL_HANDLE - and *out_filled 0 - when
	// nothing needs filling (the common case: every input has an output, an
	// interface the scan does not model, or an unknown module). Otherwise a
	// NEW module the caller owns and destroys with vkDestroyShaderModule after
	// the pipeline create call; it has no record, uid or pipeline-cache entry.
	// *out_filled = bitmask of the filled Locations.
	[[nodiscard]] VkShaderModule CreateInterfaceFilledFragment(VkShaderModule vs, VkShaderModule ps,
	                                                           u32* out_filled) const;

	// Monotonic 64-bit identity of a live module, 0 for VK_NULL_HANDLE and for
	// any handle with no record. Unlike the handle it is NEVER reused: a driver
	// recycles VkShaderModule values, so a pipeline or layout cache keyed on
	// the handle could hand a destroyed module's pipeline to its successor.
	// VK_PipelineManager keys on these. ModuleUids resolves n handles under
	// one lock acquisition (out[i] = uid of in[i]).
	u64 ModuleUid(VkShaderModule m) const;
	void ModuleUids(const VkShaderModule* in, u64* out, u32 n) const;

	// vkDestroyShaderModule for a module CreateShaderModule made: drops its
	// record and purges every pipeline-manager entry built from it, then
	// destroys it. Null-safe. Every destroy site should come through here; one
	// that calls vkDestroyShaderModule directly is still SAFE (the next
	// CreateShaderModule that is handed the same handle value notices the stale
	// record and purges then, and a stale record's uid can never match the new
	// module's) but leaves its record and PSOs until that happens.
	//
	// The actual vkDestroyShaderModule is DEFERRED to a retire list: a pipeline
	// create reading this module runs without the manager's lock, and the module
	// must stay alive until that call returns (VUID-vkDestroyShaderModule-
	// module-00697). The destroy never waits: it queues the module and tries to
	// flush. A flush that finds a create in flight leaves the list for the next
	// one, at VK_FrameLoop::BeginFrame or the next DestroyShaderModule; forced
	// only in DestroyDevice, where the device is idle.
	void DestroyShaderModule(VkShaderModule m);
	// Destroys the deferred modules while no pipeline create is in flight. Not
	// forced: a create running now leaves them queued (try-lock, never waits).
	// force = TRUE waits for in-flight creates and is for device teardown only.
	// Cheap (one atomic load) when nothing is retired. Must not be called from
	// inside a pipeline create (PipelineManagerVK build gate held).
	void FlushRetiredShaderModules(BOOL force = FALSE);

	// The bookkeeping half of DestroyShaderModule, for a caller that destroys
	// the module itself (or whose module is already gone). Idempotent.
	void ForgetShaderModule(VkShaderModule m);

	// counts validation-layer warnings+errors; smoke tests assert it stays 0
	u32 validation_messages = 0;

	// Mutually-exclusive classification of validation_messages:
	// every callback invocation lands in exactly one of these five, so they
	// sum to validation_messages. device_lost/surface_lost are two more
	// counters driven separately (VkResult checks at submit/present, not
	// the callback) since neither condition need log a validation message.
	u32 vuid_errors = 0;
	u32 sync_hazards = 0;
	u32 pipeline_errors = 0;
	u32 descriptor_layout_errors = 0;
	// Atomic: bumped lock-free from loader threads (WaitUploadCmd,
	// SubmitUploadCmdAsync) as well as the render thread; relaxed, it is a
	// statistic that orders nothing.
	std::atomic<u32> device_lost{0};
	// Occurrence count for VK_ERROR_SURFACE_LOST_KHR across this file's
	// WSI call sites - see surface_recreate_pending below for the actual
	// recovery this drives.
	// Atomic: bumped on the render thread, read by the exit-summary/crash
	// report from whichever thread runs it.
	std::atomic<u32> surface_lost{0};
	u32 other_warnings = 0;

	// Upload submit/wait counters: every vkQueueSubmit2 of an upload BATCH
	// (one per batch, not one per copy), WaitUploadCmd every host wait
	// on the upload timeline. No host wait runs under queue_guard (WaitUploadCmd
	// is documented to be called without it; only its rare queue-idle recovery
	// after a FAILED wait takes the lock), so waits here are not lock-held waits.
	// Never reset - a whole-run total. Atomic (relaxed): bumped from every
	// loader thread that uploads and read lock-free by the -dxdebug heartbeat.
	std::atomic<u32> upload_submits{0};
	std::atomic<u32> upload_waits{0};

	// Staging ring occupancy for the -dxdebug heartbeat: chunks currently
	// owned (ring + one-off oversized) and the whole-run count of acquires
	// that had to wait for the GPU. Bytes: StagingCurrentBytes()/StagingPeakBytes().
	void StagingRingStats(u32& chunks, u32& stalls);

	// Static-buffer frees, accumulated per report interval instead of
	// announced one line at a time. A single teardown drops over ten thousand
	// wrappers, so a per-free Trace line naming each one would bury every other
	// record in the same -dxdebug log. R5_Buffer::Release only counts;
	// r5_report_sentinels
	// drains both fields and prints ONE summary on the cadence it already has
	// - the -dxdebug heartbeat plus the unconditional shutdown census, which
	// is what flushes the last interval. The over-release ERROR keeps its own
	// immediate per-event line: that one reports a use-after-free, and still
	// names the wrapper and VkBuffer handle.
	//
	// Interval fields, not whole-run totals like the counters above: a drain
	// zeroes both. Buffers die on loader threads as well as the render thread
	// (see R5_Buffer::AddRef), so both are read and written only under
	// buffers_freed_guard - and the PAIR moves together. Two independent
	// atomics were tried and rejected: draining them one at a time publishes
	// one free's bytes against another free's count, so the run's totals add
	// up while every individual record lies. The guard is a leaf - nothing is
	// called while it is held, and the drain copies out and logs after
	// releasing it. Caller-held, like queue_guard above.
	u32 buffers_freed_interval = 0;
	u64 buffers_freed_bytes_interval = 0;
	xrCriticalSection buffers_freed_guard;

	// Unrecoverable resource-creation failures (render targets, pipelines,
	// descriptor/pipeline layouts) - the whole-run total, same never-reset
	// convention as upload_submits/upload_waits just above. This is the
	// counter that stays live regardless of any log setting: every hard
	// failure site pairs its own one-shot VkLog(Resource, Error,
	// MainAndDedicated) line with an unconditional r5_note_hard_failure()
	// call. That line names the FIRST failure of its kind and then goes
	// quiet; this counter is how many actually happened, which a one-shot
	// line cannot say. So r5_report_sentinels always has SOMETHING to
	// report even when the failure text itself was never read.
	// Atomic (relaxed): render-target, pipeline and shader failures are
	// reported from loader/worker threads as well as the render thread.
	std::atomic<u32> hard_failures{0};
	// Identity of the FIRST hard failure this run, nullptr until one hits.
	// The first is the diagnostically interesting one - later failures are
	// usually consequences of it (a missing render target cascades into
	// missing pipelines that reference it) - so later hits never overwrite
	// this. Always a string literal: r5_note_hard_failure stores the
	// pointer itself, and it is read back at shutdown/on-command long after
	// the failing call's stack frame is gone, so anything with a shorter
	// lifetime (a formatted buffer, a shared_str, a local) would dangle.
	// Atomic so the first-wins latch (compare_exchange in r5_note_hard_failure)
	// and the unlocked readers agree across threads.
	std::atomic<LPCSTR> hard_failure_first{nullptr};

	// TEXTURE ALLOCATOR refusals only - deliberately NOT folded into
	// hard_failures. That counter is the generic "resource does not exist
	// afterwards" aggregate, and a texture can end up absent for reasons
	// that say nothing about memory: missing file, malformed DDS,
	// unsupported format. Those must never be readable as evidence about
	// residency or paging.
	//
	// This counts ONLY the site where BOTH placements were refused by the
	// allocator (vkTexture.cpp) - device-local first, then the host
	// fallback that optimal-tiled images usually cannot satisfy because
	// they expose no host-visible memory type. That is the exact failure
	// VK_HW::HeapPressureSkip's load-time degradation exists to prevent,
	// so it is the exact failure a run with that gate bypassed
	// (r__vk_pressure_skip 0) has to be judged on.
	//
	// Atomic (relaxed): texture creation runs on the textures_load_tasks
	// workers, several at once. Bump with fetch_add(1, std::memory_order_relaxed).
	std::atomic<u32> texture_alloc_failures{0};

	// The two VkResults that produced each refusal (device placement and
	// host placement) live in vkTexture.cpp as file-local statics and are
	// read through VK_TextureRegistry::AllocFailureStats - that file owns
	// both call sites, and duplicating the host result here as well only
	// created two fields that could drift apart.

	// Pipelines that BUILT but whose vertex input is incomplete - either the
	// declaration feeds only part of the VS signature, or no declaration
	// reached Build() at all and every attribute reads zero. Deliberately
	// NOT folded into hard_failures: the resource exists, and these fire
	// per pipeline build (early and often), so they would win the
	// hard_failure_first slot and mask a later, rarer creation failure.
	// Kept because the symptom is invisible otherwise - an unfed input
	// reads as garbage, which is how displaced geometry and missing flora
	// present, with nothing in validation to say so.
	std::atomic<u32> vertex_input_gaps{0}; // pipeline builds run on worker threads

	// GPU phase timestamps. has_gpu_timestamps is the capability
	// gate: FALSE (queue reports timestampValidBits == 0, vanishingly rare on
	// real desktop hardware) makes every method below a no-op rather than
	// asserting or writing to a pool that was never created.
	BOOL has_gpu_timestamps = FALSE;
	u32 queue_timestamp_valid_bits = 0;
	float timestamp_period_ns = 0.f;
	VkQueryPool gpu_query_pool = VK_NULL_HANDLE;
	// One VkQueryPool of R5_FRAMES_IN_FLIGHT * 2 * k_max_gpu_phases queries;
	// slot `frame_index` owns queries [slot*2*k_max_gpu_phases,
	// (slot+1)*2*k_max_gpu_phases) exclusively - begin/end pairs back to back
	// per phase index, that index being the phase's row in
	// VK_RenderScope::PassCost.
	//
	// gpu_begin_written/gpu_complete are per-slot, one bit per phase index.
	// GpuTimestampResetSlot clears both for a slot at the start of the frame
	// that will reuse it; GpuTimestampBegin/End set the matching bit as they
	// write, so a phase that opens its render scope more than once in a frame
	// only gets ITS FIRST begin/end pair recorded - rewriting an unreset query
	// is a validation error, so a repeat open this frame goes unmeasured
	// rather than risk that. gpu_complete is read (and the phase's delta
	// resolved) by GpuTimestampReadSlot at the one point BeginFrame already
	// knows that slot's previous submit finished.
	u32 gpu_begin_written[R5_FRAMES_IN_FLIGHT] = {};
	u32 gpu_complete[R5_FRAMES_IN_FLIGHT] = {};
	// Latched by GpuTimestampResetSlot from RenderDebug::Enabled() && has_gpu_timestamps.
	// False = the slot's queries were not reset this use, so no timestamp
	// method writes or reads them (queries are only recorded under -dxdebug).
	bool gpu_ts_slot_active[R5_FRAMES_IN_FLIGHT] = {};

	// Whole-frame GPU span, one pair per slot at k_gpu_frame_phase. Unlike
	// the per-phase pairs these are written exactly once per frame (first
	// command recorded, last command before vkEndCommandBuffer), so the delta
	// is the full GPU execution time for the frame's command buffer.
	// frame_gpu_ms_total/frame_gpu_samples accumulate across frames and are
	// drained by the stats reporter; a slot that never completed a pair
	// contributes nothing rather than a false zero.
	bool gpu_frame_begin_written[R5_FRAMES_IN_FLIGHT] = {};
	bool gpu_frame_complete[R5_FRAMES_IN_FLIGHT] = {};
	double frame_gpu_ms_total = 0.0;
	u32 frame_gpu_samples = 0;

	// GPU idle gap between consecutive frames' command buffers: begin_ts[N] -
	// end_ts[N-1] of the whole-frame pair, histogrammed in microseconds
	// (over_a = above 1 ms, over_b = above 4 ms) and drained by the stats
	// window with gpu_idle_skipped. One queue submit per frame, so the
	// per-slot pairs are one per frame. Evaluated in GpuTimestampReadSlot, so
	// it inherits the per-slot latch gpu_ts_slot_active and never reads
	// RenderDebug::Enabled() directly.
	//
	// Pairing is by use number, not by slot: GpuTimestampResetSlot stamps each
	// slot use with a monotonic gpu_ts_seq (inactive uses included) and the
	// gpu_idle_epoch current at that moment. A gap is only formed when the
	// previous READ frame has seq-1 and the same epoch; anything else (first
	// frame, a frame that was never read, a use while the latch was off, a
	// swapchain rebuild or vk_stats reset in between via GpuIdleInvalidate, a
	// repeated read of the same use) counts into gpu_idle_skipped instead of
	// pairing with a stale end timestamp. The last end timestamp is therefore
	// device-global here, not per slot.
	SLog2UsStats gpu_idle_stats{1000, 4000};
	std::atomic<u32> gpu_idle_skipped{0};
	u32 gpu_ts_seq[R5_FRAMES_IN_FLIGHT] = {};
	u32 gpu_ts_epoch[R5_FRAMES_IN_FLIGHT] = {};
	u32 gpu_ts_seq_next = 0;
	u32 gpu_idle_epoch = 0;
	u32 gpu_idle_last_seq = 0;   // 0 = none read yet
	u32 gpu_idle_last_epoch = 0;
	u64 gpu_idle_last_end_ts = 0; // masked timestamp ticks of the last read frame's end
	bool gpu_idle_last_end_valid = false;
	// Breaks the pairing chain: the next read frame pairs with nothing.
	void GpuIdleInvalidate() { ++gpu_idle_epoch; }
	void GpuIdleNote(u32 slot, bool available, u64 begin_ts, u64 end_ts, u64 valid_mask);

	// Written as the first and last commands of the frame's command buffer.
	// Separate from GpuTimestampBegin/End because those are keyed by pass row
	// and carry the first-open-only rule; these two are unconditional.
	void GpuTimestampFrameBegin(VkCommandBuffer cmd, u32 slot);
	void GpuTimestampFrameEnd(VkCommandBuffer cmd, u32 slot);

	// First command after vkBeginCommandBuffer for the frame reusing `slot` -
	// resets this slot's whole query range: on the host (vkResetQueryPool) when
	// has_host_query_reset - legal because BeginFrame has already waited out the
	// slot's previous submit - else recorded as vkCmdResetQueryPool into cmd.
	void GpuTimestampResetSlot(VkCommandBuffer cmd, u32 slot);
	// Called from VK_RenderScope::Set/SetFrameTarget right after
	// vkCmdBeginRendering, and VK_RenderScope::End right before
	// vkCmdEndRendering. TOP_OF_PIPE (begin) / ALL_COMMANDS (end) bound the scope's span on
	// the timeline; they do not measure the phase's true GPU occupancy within
	// it - a note repeated at the call sites, not just here, because it is the
	// one caveat that makes these numbers "safe" rather than "precise".
	void GpuTimestampBegin(VkCommandBuffer cmd, u32 slot, u32 phase_index);
	void GpuTimestampEnd(VkCommandBuffer cmd, u32 slot, u32 phase_index);
	// Host-side read, called from VK_FrameLoop::BeginFrame immediately after
	// it waits out slot `slot`'s previous submit - the one point a completed
	// query is guaranteed available. Never sets VK_QUERY_RESULT_WAIT_BIT:
	// VK_NOT_READY and a zero availability word both mean "skip this phase
	// this read", never "report zero".
	void GpuTimestampReadSlot(u32 slot);

	// ---- Occlusion queries (4B-HWOCC-1) ------------------------------------
	// THREADING: every method below runs on the render thread only - the
	// thread that drives VK_FrameLoop::BeginFrame/EndFrame (Begin()/End() in
	// r5_stubs.cpp, the engine's main frame loop). No lock, no atomic: the
	// per-slot bookkeeping is single-writer. (The device_lost bump is the
	// existing atomic.)
	//
	// A query is issued into the CURRENT frame slot (FrameLoopVK.frame_index)
	// between BeginFrame and EndFrame, and its result is readable only after
	// that slot's submit has completed on the GPU - the next time the slot
	// comes round, i.e. two frames later. Everything below is a safe no-op that
	// reports "unavailable" when the pool does not exist (creation failed).
	//
	// Begin/End of one query must be recorded in the SAME render-pass instance
	// (VUID: a query begun inside a rendering scope ends in it) and must not be
	// nested with another occlusion query: callers bracket exactly one draw.
	VkQueryPool occq_pool = VK_NULL_HANDLE;
	// Per frame slot, current use. used = queries issued since the slot's reset
	// was recorded; submitted = EndFrame submitted this use's command buffer
	// (set ONLY after vkQueueSubmit2 succeeded - a use whose
	// vkEndCommandBuffer failed never executes its reset or its queries, so its
	// pool range still holds the use BEFORE it); epoch = FrameLoopVK.timeline_epoch
	// when the use started (a swapchain/frame-loop Create() bumps the epoch and
	// restarts the timeline values, so an entry from an older epoch must never
	// be harvested); harvested = this slot's previous use was already read
	// (BeginFrame can return FALSE after its wait and be retried).
	u32 occq_used[R5_FRAMES_IN_FLIGHT] = {};
	bool occq_submitted[R5_FRAMES_IN_FLIGHT] = {};
	u64 occq_epoch[R5_FRAMES_IN_FLIGHT] = {};
	bool occq_harvested[R5_FRAMES_IN_FLIGHT] = {};
	// OccqCancel marks, one bit per query of the slot's current use.
	u64 occq_invalid[R5_FRAMES_IN_FLIGHT][R5_OCCQ_PER_SLOT / 64] = {};
	// Result cache of the last harvest: index = query index OccqBegin returned
	// for that use. Filled by OccqCollectSlot (BeginFrame), read through
	// OccqHarvest. Survives the slot's reset (the reset for the NEW use is
	// recorded in the same BeginFrame, after the collect).
	EOccqResult occq_result[R5_OCCQ_PER_SLOT] = {};
	// Raw sample counts of the last harvest, parallel to occq_result; only
	// meaningful where the result is not Invalid.
	u64 occq_raw_samples[R5_OCCQ_PER_SLOT] = {};
	u32 occq_result_count = 0;
	u32 occq_harvest_slot = R5_OCCQ_NONE; // slot occq_result belongs to
	u64 occq_result_epoch = 0;
	VK_OccqStats occq_stats;
	// Per slot, the CURRENT use: which frame its reset was recorded in and
	// whether that reset was the GPU command (r__vk_occq_cmd_reset 1 or no host
	// reset support) rather than the host call. Moved into occq_harvest_info when
	// the use is harvested; see VK_OccqHarvestInfo.
	u32 occq_reset_frame[R5_FRAMES_IN_FLIGHT] = {};
	bool occq_reset_cmd[R5_FRAMES_IN_FLIGHT] = {};
	VK_OccqHarvestInfo occq_harvest_info;
	const VK_OccqHarvestInfo& OccqHarvestInfo() const { return occq_harvest_info; }

	// TRUE when the pool exists. FALSE = every primitive is a no-op.
	bool OccqAvailable() const { return VK_NULL_HANDLE != occq_pool; }

	// Resets the slot's whole range - on the host (vkResetQueryPool) when
	// has_host_query_reset and r__vk_occq_cmd_reset is 0, else by recording
	// vkCmdResetQueryPool (the cvar is the S2.7a A/B for a driver that
	// mishandles host reset; 0 = the original behaviour) - and zeroes the slot's
	// current-use bookkeeping (used, submitted, harvested, cancel marks) and
	// stamps its epoch. Called by BeginFrame next to GpuTimestampResetSlot:
	// outside any render scope, unconditional (not gated on RenderDebug::Enabled()).
	void OccqResetSlot(VkCommandBuffer cmd, u32 slot);

	// vkCmdBeginQuery on the next free query of the current slot; returns its
	// index (0..R5_OCCQ_PER_SLOT-1) or R5_OCCQ_NONE (no pool, no open frame, or
	// the slot's queries are used up - counted in occq_stats.overflow).
	u32 OccqBegin(VkCommandBuffer cmd);
	// vkCmdEndQuery for an index OccqBegin returned. R5_OCCQ_NONE is a no-op.
	void OccqEnd(VkCommandBuffer cmd, u32 idx);
	// The bracketed draw recorded nothing (PrepareDrawVK refused it, etc.): its
	// query will read 0 samples, which would wrongly mean "hidden". Marks the
	// query of the CURRENT use invalid so the harvest reports Invalid. The
	// begin/end stay recorded. R5_OCCQ_NONE / out-of-range is a no-op.
	void OccqCancel(u32 idx);

	// Called by EndFrame right after vkQueueSubmit2 succeeded and
	// frames[slot].timeline_value was stored.
	void OccqNoteSubmitted(u32 slot);

	// Non-blocking: TRUE iff the slot's current-or-last use was submitted in
	// the current timeline epoch and the frame timeline semaphore has reached
	// frames[slot].timeline_value (vkGetSemaphoreCounterValue). The ONLY safe
	// "results are final" test: query availability alone proves nothing, because
	// until the GPU executes a use's reset the slot's pool range still holds
	// the previous use's available results.
	bool OccqSlotComplete(u32 slot);

	// BeginFrame only, immediately after the slot's timeline wait and BEFORE
	// OccqResetSlot: reads the slot's previous use with ONE
	// vkGetQueryPoolResults (64-bit, WITH_AVAILABILITY, no WAIT) into
	// occq_result. Idempotent per slot use (occq_harvested): a retried
	// BeginFrame keeps the cached results instead of reading again.
	void OccqCollectSlot(u32 slot);

	// The slot whose previous use the last BeginFrame harvested: the slot that
	// BeginFrame just acquired. R5_OCCQ_NONE before the first harvest and after
	// a frame-loop Create()/device teardown.
	u32 OccqHarvestSlot() const { return occq_harvest_slot; }

	// Copies the cached harvest of `slot` into out[0..n): out[i] = outcome of
	// query i of that use; returns the number of entries (0 = nothing to apply:
	// slot is not the harvested one, nothing was issued, the use was never
	// submitted, the epoch changed, or the pool is missing). Repeatable: a
	// second call returns the SAME cached entries (not zero), so a retried Begin
	// is harmless - the caller must apply a given harvest once per frame.
	u32 OccqHarvest(u32 slot, EOccqResult* out, u32 n_max) const;

	// Same contract as OccqHarvest, for the raw vkGetQueryPoolResults sample
	// counts (diagnostics only: out[i] is meaningful only where OccqHarvest's
	// out[i] is not Invalid). A non-precise query's count is any non-zero value,
	// so consumers must not threshold it.
	u32 OccqRawSamples(u32 slot, u64* out, u32 n_max) const;

	// Drops all slot bookkeeping and the result cache (frame-loop Create,
	// device teardown).
	void OccqClearBookkeeping();

	// One "VK occq: ..." line for the window and zeroes the counters. Nothing
	// is printed when the window saw no activity. to_main routes it like the
	// stats window's other lines (MainAndDedicated vs DedicatedOnly).
	void OccqLogWindow(bool to_main);

	// vk_stats memory section: transient
	// load-time staging buffers (VK_TextureRegistry::Upload/UploadPayload in
	// vkTexture.cpp, r5_create_static_buffer in vkBufferUtils.cpp) each
	// vmaCreateBuffer+vmaDestroyBuffer within a single call, from whichever
	// loader thread is running it - there is no persistent registry to walk
	// the way m_static_buffers/VK_TextureRegistry::m_records are. Every one
	// of those three call sites brackets its staging lifetime with
	// NoteStagingAlloc/NoteStagingFree; StagingPeakBytes() answers the
	// highest concurrent total observed this run (never reset, same
	// lifetime convention as upload_submits/upload_waits above). Guarded,
	// not interlocked: multiple loader threads can race the alloc/free
	// pair, and m_staging_guard is already the class's idiom for a shared
	// counter multiple threads touch (see m_static_buffer_guard) - this is
	// load-time-only, never a per-draw path, so a critical section costs
	// nothing on the hot per-frame/per-scope instrumentation paths that
	// must stay allocation-free and lock-free.
	void NoteStagingAlloc(u64 bytes);
	void NoteStagingFree(u64 bytes);
	u64 StagingPeakBytes() const;
	u64 StagingCurrentBytes() const;

	// TRUE when an optimal-tiling image of this colour format can carry
	// VK_IMAGE_USAGE_STORAGE_BIT on this device: the format reports
	// VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT and, for a format outside the core
	// storage set (everything but RGBA8, RGBA16 UINT/SINT/SFLOAT and the
	// 32-bit-channel formats), shaderStorageImageExtendedFormats was enabled
	// (has_storage_ext_formats).
	BOOL FormatSupportsStorageImage(VkFormat format) const;

private:
	// Destroys dummy_buffer and its views; idempotent. Device idle / creation failure only.
	void DestroyDummyBuffer();
	BOOL SelectPhysicalDevice();
	BOOL SelectQueueFamilies();

	struct RetiredBuffer
	{
		VkBuffer buffer;
		u64 timeline_value;
		// upload_timeline value at retire time: the buffer's own (possibly
		// still in flight) staging copy was submitted at or before it, so the
		// free also waits for the upload timeline to reach it.
		u64 upload_value;
	};

	xr_unordered_map<VkBuffer, VmaAllocation> m_static_buffers;
	xr_vector<RetiredBuffer> m_retired_buffers;
	// Membership mirror of m_retired_buffers (same buffers, same guard): makes
	// the double-destroy check in DestroyStaticBuffer O(1). Inserted with the
	// push_back, erased when CollectStaticBuffers reaps the entry.
	xr_unordered_set<VkBuffer> m_retired_buffer_set;

	// Staging ring storage (see StagingAcquire). m_staging_ring_guard is a
	// leaf lock: held only around ring bookkeeping, never across a GPU wait.
	// Lock order where both are taken: queue_guard -> m_upload_batch_guard ->
	// m_staging_ring_guard (StagingCommit runs inside an upload span).
	xr_vector<StagingChunk*> m_staging_chunks;
	StagingChunk* m_staging_current = nullptr;
	xrCriticalSection m_staging_ring_guard;

	// ---- Upload batch state (3.5C-1); lock order documented at the API ----
	static constexpr u32 k_upload_batch_max_copies = 64;
	static constexpr u64 k_upload_batch_max_bytes = u64(16) << 20;
	// The open batch: a command buffer in the recording state plus the
	// timeline value it will signal. cmd == VK_NULL_HANDLE means no batch is
	// open. Guarded by m_upload_batch_guard, which is also the external
	// synchronization of upload_pool (every allocate/record/end/free).
	struct UploadBatch
	{
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		u64 value = 0;
		u32 copies = 0;
		u64 bytes = 0; // staged bytes joined so far
	};
	xrCriticalSection m_upload_batch_guard;
	UploadBatch m_upload_batch;
	// A copy into a vertex/index buffer joined the open batch (batch guard).
	bool m_upload_geometry_barrier_pending = false;
	// A batch whose recording is ended and that waits for its submit. Values
	// strictly increase along the deque (batches close in the order they
	// opened, one open at a time), so submitting from the front keeps submit
	// order == timeline-value order.
	struct ClosedUploadBatch
	{
		u64 value;
		VkCommandBuffer cmd;
		bool end_failed; // vkEndCommandBuffer failed: never submittable
	};
	// Submitted upload command buffers awaiting a completion proof before they
	// can be freed, in strictly increasing value order (a failed batch is in
	// here too, once its signal-only submit lands).
	struct PendingUploadCmd
	{
		u64 value;
		VkCommandBuffer cmd;
	};
	// Leaf lock for the three containers below. NEVER held across a Vulkan
	// call that can block, and never while taking queue_guard or the batch
	// guard.
	xrCriticalSection m_upload_list_guard;
	xr_deque<ClosedUploadBatch> m_upload_closed;
	xr_deque<PendingUploadCmd> m_pending_upload_cmds;
	// Values whose batch failed to end/submit (bounded; overflow latches
	// m_upload_dead). Consulted by SubmitUploadCmd/WaitUploadCmd.
	xr_vector<u64> m_upload_failed_values;
	// Closed-but-not-yet-submitted batch count, decremented AFTER the submit
	// so "0" really means every closed batch has reached the queue: lets
	// SubmitClosedUploadBatches skip queue_guard when idle.
	std::atomic<u32> m_upload_closed_count{0};
	// Highest value whose batch has been submitted (or failed and been
	// signalled). upload_timeline_next > this <=> a batch is open or closed
	// but not yet on the queue.
	std::atomic<u64> m_upload_submitted{0};
	std::atomic<u32> m_upload_failed_count{0};
	// Both a failed batch and its signal-only recovery failed (or the failed
	// list overflowed): waits fail fast instead of waiting for a value that
	// may never signal. Cleared by CreateDevice.
	std::atomic<bool> m_upload_dead{false};

	// batch guard held, batch open: end recording, move it to m_upload_closed.
	void CloseUploadBatchLocked();
	// Submits every closed batch in value order under queue_guard (taken
	// here, recursive if the caller holds it). Batch guard must NOT be held.
	void SubmitClosedUploadBatches();
	// queue_guard held: submit one closed batch (or fail it) and publish it.
	void SubmitUploadBatchLocked(const ClosedUploadBatch& b);
	// queue_guard held: signal-only submit of `value` after its batch failed.
	BOOL SignalUploadValueLocked(u64 value);
	BOOL UploadValueFailed(u64 value);
	// batch guard held (by AllocateUploadCmd, which reaps when it opens a batch)
	void ReapUploadCmds();
	// Records that `slice`'s copy joined the batch reserving `value`; recycles
	// it once the upload timeline reaches value. Clears the slice. Batch guard held.
	void StagingCommit(StagingSlice& slice, u64 value);
	// Teardown only, device idle: discards every unsubmitted/pending upload
	// command buffer (NOT submitting them - the resources they name may be
	// gone) and frees every chunk.
	void DiscardUploadBatches();
	void DestroyStagingRing();
	StagingChunk* CreateStagingChunk(VkDeviceSize capacity, bool transient); // ring guard held
	mutable xrCriticalSection m_static_buffer_guard;

	// What CreateShaderModule learned about each module it returned, keyed by
	// the handle. DestroyShaderModule/ForgetShaderModule erase the entry (the
	// SH_Atomic.cpp shader-resource destructors route through it). A destroy
	// site that bypasses them leaves a stale entry, which is made harmless by
	// identity rather than by cleanup: every record carries a never-reused
	// `uid`, the pipeline manager keys on that, and a recycled handle value
	// overwrites the stale record in CreateShaderModule with a fresh uid (and
	// purges the old uid's pipelines there).
	struct ModuleRecord
	{
		// OpKill/OpTerminateInvocation/OpDemoteToHelperInvocation(EXT) present
		// in the SPIR-V - see ModuleHasDiscard for what depends on it.
		bool discards = false;
		// Colour output locations a fragment module writes; see
		// ModuleFragmentOutputMask. ~0u = unknown.
		u32 frag_outputs = ~0u;
		// Vertex module: Location bitmask of its user-defined outputs
		// (R5_IFACE_UNKNOWN = not modelled, reads as "writes everything").
		u32 vs_outputs = ~0u;
		// Fragment module: Location bitmask of the inputs the interface
		// zero-fill can rewrite, and the words (as handed to the driver) it
		// rewrites from. Empty/0 when there is nothing to rewrite.
		u32 fill_candidates = 0;
		std::shared_ptr<const xr_vector<u32>> fragment_words;
		// The creation-context number of the vkCreateShaderModule call that
		// made this module, which is also its identity: one create call mints
		// exactly one context, so a second numbering would carry nothing the
		// first does not. Printed by the module identity record and carried
		// into the pipeline identity record. Never 0 for a module that was
		// created, so 0 read back is unambiguously "not ours".
		u32 id = 0;
		// Monotonic 64-bit module identity (m_module_uid_next), never reused
		// within a process. What the pipeline/layout caches key on instead of
		// the recyclable handle. Never 0 for a record that exists.
		u64 uid = 0;
	};
	// Modules awaiting vkDestroyShaderModule: every DestroyShaderModule queues
	// here and FlushRetiredShaderModules destroys them once no pipeline create
	// holds the build gate (see VK_PipelineManager::LockBuildGate).
	// m_retired_module_count mirrors the list size so the flush can early-out
	// lock-free.
	xr_vector<VkShaderModule> m_retired_shader_modules;
	xrCriticalSection m_retired_modules_guard;
	std::atomic<u32> m_retired_module_count{0};
	xr_unordered_map<VkShaderModule, ModuleRecord> m_module_records;
	u64 m_module_uid_next = 0; // guarded by m_module_records_guard
	mutable xrCriticalSection m_module_records_guard;

	u64 m_staging_bytes_current = 0;
	u64 m_staging_bytes_peak = 0;
	mutable xrCriticalSection m_staging_guard;
};

extern VK_HW HWVK;

// RAII over one upload-batch span (VK_HW::AllocateUploadCmd ... SubmitUploadCmdAsync).
// Construction opens the span (and so HOLDS the batch guard when valid()); every
// exit path closes it exactly once: SubmitAsync does so explicitly, and a
// scope that is destroyed without it (early return) joins an empty copy to
// the batch so the guard is never leaked. A staging slice the caller never
// handed to SubmitAsync stays the caller's to StagingAbandon. While a scope is
// valid() nothing may call back into the upload API, wait, or take queue_guard
// (see the lock order at the API in this header).
class VK_UploadBatchScope
{
public:
	VK_UploadBatchScope() { m_valid = HWVK.AllocateUploadCmd(m_cmd) != FALSE; }
	~VK_UploadBatchScope()
	{
		if (m_valid && !m_closed)
			HWVK.SubmitUploadCmdAsync(m_cmd, nullptr);
	}
	VK_UploadBatchScope(const VK_UploadBatchScope&) = delete;
	VK_UploadBatchScope& operator=(const VK_UploadBatchScope&) = delete;

	bool valid() const { return m_valid; }
	VkCommandBuffer cmd() const { return m_cmd; }
	// Joins the recorded work to the batch (taking ownership of `staging`, may
	// be null) and releases the guard. FALSE only if this call flushed a full
	// batch that failed to submit.
	BOOL SubmitAsync(VK_HW::StagingSlice* staging)
	{
		m_closed = true;
		return HWVK.SubmitUploadCmdAsync(m_cmd, staging);
	}

private:
	VkCommandBuffer m_cmd = VK_NULL_HANDLE;
	bool m_valid = false;
	bool m_closed = false;
};

// Move-only owner of a VkShaderModule made by VK_HW::CreateShaderModule.
// Destruction goes through HWVK.DestroyShaderModule (record drop, pipeline
// purge, and the in-flight-build deferral), never a raw vkDestroyShaderModule.
// Null-safe: a default/moved-from/null-holding instance destroys nothing.
class UniqueVkShaderModule
{
public:
	UniqueVkShaderModule() = default;
	explicit UniqueVkShaderModule(VkShaderModule m) noexcept : m_module(m) {}
	~UniqueVkShaderModule() { reset(); }
	UniqueVkShaderModule(const UniqueVkShaderModule&) = delete;
	UniqueVkShaderModule& operator=(const UniqueVkShaderModule&) = delete;
	UniqueVkShaderModule(UniqueVkShaderModule&& o) noexcept : m_module(o.m_module) { o.m_module = VK_NULL_HANDLE; }
	UniqueVkShaderModule& operator=(UniqueVkShaderModule&& o) noexcept
	{
		if (this != &o)
		{
			reset(o.m_module);
			o.m_module = VK_NULL_HANDLE;
		}
		return *this;
	}

	VkShaderModule get() const noexcept { return m_module; }
	explicit operator bool() const noexcept { return VK_NULL_HANDLE != m_module; }
	// Gives up ownership without destroying (the caller now owns the handle).
	VkShaderModule release() noexcept
	{
		const VkShaderModule m = m_module;
		m_module = VK_NULL_HANDLE;
		return m;
	}
	// Destroys the held module (if any) and adopts `m`.
	void reset(VkShaderModule m = VK_NULL_HANDLE)
	{
		const VkShaderModule old = m_module;
		m_module = m;
		if (VK_NULL_HANDLE != old)
			HWVK.DestroyShaderModule(old);
	}

private:
	VkShaderModule m_module = VK_NULL_HANDLE;
};

// RAII over a xrCriticalSection (same recursive CRITICAL_SECTION semantics,
// same scope) that feeds HWVK.queue_lock_stats under -dxdebug. Without
// RenderDebug::Enabled() the constructor is a plain Enter(). With it: try-lock first; only
// a failed try-lock is timed around the blocking Enter(), attributed to
// `site` when the caller is the main thread, counted when it is not. The
// release is always one Leave(), regardless of how the lock was obtained.
class VK_QueueGuard
{
public:
	VK_QueueGuard(xrCriticalSection& cs, EVkQueueSite site);
	~VK_QueueGuard() { m_cs.Leave(); }
	VK_QueueGuard(const VK_QueueGuard&) = delete;
	VK_QueueGuard& operator=(const VK_QueueGuard&) = delete;

private:
	xrCriticalSection& m_cs;
};

// Records one unrecoverable resource-creation failure: bumps
// HWVK.hard_failures unconditionally (no RenderDebug::Enabled() gate) and latches
// HWVK.hard_failure_first the first time only. `what` MUST be a string
// literal - see hard_failure_first's comment on VK_HW for why. Called once
// per hard-failure site, alongside that site's own one-shot
// VkLog(Resource, Error, MainAndDedicated) line; this function never logs
// or formats anything itself, so it is the aggregate and the call site is
// the message. The counters are what a whole-run total needs that a
// per-site one-shot line cannot give: the line names the FIRST failure of
// its kind, the counter says how many happened.
void r5_note_hard_failure(LPCSTR what);

// Creation-context window. r5_creation_context_open mints the next monotonic
// context number and publishes it with `what` (a string literal naming the
// object being created) for the validation callback to read;
// r5_creation_context_close retires it. The window MUST bracket exactly one
// vkCreate* call and nothing else.
//
// This exists because the creation-time VUIDs
// (VUID-VkShaderModuleCreateInfo-pCode-*, the VUID-RuntimeSpirv-* family) name
// no object the message text can be joined to, and a command-buffer debug
// label cannot help: nothing is being recorded. The published context is the
// ONLY renderer state r5_debug_callback is allowed to consult, and only
// because its live window is one create call on the calling thread - it is
// per-thread state, since the loader creates modules on worker threads while
// the render thread builds pipelines, and a shared slot would cross-attribute
// them. Anything wider in scope (a render-scope handle, a bound target set)
// would be read stale by a creation-time message and is forbidden here.
u32 r5_creation_context_open(LPCSTR what);
void r5_creation_context_close();

// Reports the classified validation counters (and, if full_census, every
// distinct VUID/message id seen with its true occurrence count) via
// VkLog(Validation, Info, DedicatedOnly, ...) - visible in the dedicated
// log (*-r5-*.log), not the main log (a full
// VUID census and repeated-message summaries are routine analysis
// evidence, not failures). Called from the sentinel report every
// heartbeat (full_census = FALSE) and unconditionally at shutdown
// (full_census = TRUE). No-op silently if -dxvalidate never ran (all-zero
// counters still print - a run with a clean log is exactly what should
// show 0).
void r5_report_validation(BOOL full_census = FALSE);

// One log record naming what the GPU/frame loop was doing: the active render
// scope's pass, frame slot, and the submitted vs completed timeline values.
// `why` says who asked. query_driver = FALSE reads host state only (safe from
// the crash handler, which may be running inside a driver call); TRUE also asks
// the driver for the completed value (vkGetSemaphoreCounterValue) and is for
// paths where the process is still healthy (r5_wsi_fatal).
void r5_log_gpu_state(LPCSTR why, bool query_driver);

// Registers/unregisters R5's crash-handler slot (xrDebug::AddCrashHandler):
// RenderDebug::OnCrash() plus r5_log_gpu_state and the breadcrumb report, all
// from host state only. Installed by CreateInstance, removed by DestroyDevice.
void r5_crash_handler_install();
void r5_crash_handler_remove();

// Frame pacing and per-frame command recording. Timeline semaphore paces
// frames-in-flight (no fences, no queue waits); binary semaphores handle the
// WSI handoff (acquire -> submit -> present). The render backend records into
// cmd between BeginFrame and EndFrame; for bring-up EndFrame clears the
// swapchain image via dynamic rendering.
// R5_FRAMES_IN_FLIGHT is declared above VK_HW now (query pool sizing needs it
// too).

// Allocated-set fallback for the per-draw set (3.5C-3). "Set 0" in these names
// is historical: since VK-07/PAR-02 the per-draw set is set 1 of a graphics
// pipeline layout (set 0 holds the canonical samplers) and set 0 of a compute
// one (vkConstantTable.h, R5_SET_*); the names kept their meaning, not their
// index. A shader whose per-draw binding count
// exceeds maxPushDescriptors cannot use a push descriptor layout, so its set
// is a NORMAL layout and each draw/dispatch takes a set from the current frame
// slot's resettable pools (VK_FrameLoop::AllocSet0). This is the per-layout
// description those pools are sized from: the layout, and how many descriptors
// of each type ONE set of it needs (non-zero types only). Owned by the
// pipeline manager's layout cache; the pointer in VK_PipelineManager::Entry is
// weak with the layout's lifetime. Never built for a push layout.
constexpr u32 R5_SET0_MAX_DESC_TYPES = 11; // VK_DESCRIPTOR_TYPE_SAMPLER..INPUT_ATTACHMENT
struct VK_Set0Layout
{
	VkDescriptorSetLayout layout = VK_NULL_HANDLE;
	VkDescriptorPoolSize per_set[R5_SET0_MAX_DESC_TYPES] = {};
	u32 per_set_count = 0;
};

class VK_FrameLoop
{
public:
	// Owns the per-slot command pools, semaphores and Set-0 pools of the one
	// process-wide FrameLoopVK; copies are meaningless.
	VK_FrameLoop() = default;
	VK_FrameLoop(const VK_FrameLoop&) = delete;
	VK_FrameLoop& operator=(const VK_FrameLoop&) = delete;

	//	One pool of the slot's set-0 arena, sized for exactly one fallback
	//	layout: descriptorCount = per-set count x max_sets for every type, so a
	//	pool can only run out of SETS, never of descriptors of a type.
	//	`full` is set when an allocation failed with out-of-pool-memory and
	//	cleared when the slot is reset, so a full chunk is not probed again
	//	within the frame.
	struct Set0Chunk
	{
		VkDescriptorPool pool = VK_NULL_HANDLE;
		VkDescriptorSetLayout layout = VK_NULL_HANDLE; // identity only; never dereferenced
		u32 max_sets = 0;
		bool full = false;
	};

	struct Frame
	{
		VkCommandPool pool = VK_NULL_HANDLE;
		VkCommandBuffer cmd = VK_NULL_HANDLE;
		VkSemaphore acquire = VK_NULL_HANDLE; // binary, WSI image acquire
		u64 timeline_value = 0;               // completion value of this frame's submit
		//	Set-0 fallback pools of this slot. Reset (vkResetDescriptorPool) by
		//	BeginFrame right after the slot's timeline wait succeeds - the same
		//	point vkResetCommandPool runs - and kept afterwards, so a steady
		//	state creates nothing. Empty until a fallback layout first draws.
		xr_vector<Set0Chunk> set0_chunks;
	};

	VkSemaphore timeline = VK_NULL_HANDLE;
	std::atomic<u64> timeline_next{0}; // render thread stores; workers stamp retirements via load
	std::atomic<u64> timeline_epoch{0}; // identity of the current timeline semaphore epoch
	Frame frames[R5_FRAMES_IN_FLIGHT];
	u32 frame_index = 0; // cycles 0..R5_FRAMES_IN_FLIGHT-1
	// Bumped by every BeginFrame that starts a recording (vkBeginCommandBuffer). A command
	// buffer HANDLE does not identify a recording: the slot's buffer is reset and re-begun each
	// time it comes round, and Create() can hand back a freed buffer's handle. State memos about
	// "what this command buffer already holds" (vkDraw.cpp VK_DrawStateCache) key on this.
	u64 record_serial = 0;
	u32 image_index = 0; // acquired swapchain image, valid between Begin/EndFrame
	// binary, per swapchain image: submit signals, present waits
	xr_vector<VkSemaphore> render_done;
	// TRUE only between a successful BeginFrame and its EndFrame. EndFrame is
	// a no-op otherwise: image_index and the command buffer are both stale.
	BOOL m_frame_valid = FALSE;
	// Set by EndFrame when vkEndCommandBuffer fails: the just-acquired image
	// never got its COLOR_ATTACHMENT->PRESENT_SRC barrier submitted (EndFrame
	// is the only place that barrier is recorded), so nothing can legally
	// present it, and this slot's f.acquire is left signaled with nothing
	// ever going to wait on it. Neither is fixable in place - the image is
	// only freed by destroying the swapchain that owns it, and a binary
	// semaphore is only "unsignaled" by destroying and recreating it - so the
	// next BeginFrame checks this FIRST and returns FALSE without touching
	// the slot at all, routing through the SAME recreate-and-retry path
	// CRenderDeviceRenderR5::Begin (r5_stubs.cpp) already runs on
	// VK_ERROR_OUT_OF_DATE_KHR. Stays set across any number of failed
	// recreate attempts (e.g. a still-minimized window); only a genuinely
	// successful Create() clears it, since that is the one point the slot
	// (fresh semaphores, fresh swapchain) is actually usable again.
	BOOL m_recreate_pending = FALSE;
	// Meaningful only while m_recreate_pending is set: TRUE when EVERY cause
	// that armed it is benign for the swapchain-only fast path (a live
	// rs_v_sync toggle, or VK_SUBOPTIMAL_KHR after a completed present) - no
	// stranded acquire/present, no lost surface, no failed command buffer.
	// Any other arm (ArmRecreate(FALSE)) clears it, Destroy()/Create() reset
	// it, and RecreateSwapchainBracket consults it to decide whether to try
	// VK_HW::RebuildSwapchainSameShape before the full teardown/rebuild.
	BOOL m_recreate_swapchain_only = FALSE;
	// TRUE only from a fully successful Create() until the matching
	// Destroy() - guards every slot's pool/cmd/acquire semaphore and the
	// timeline semaphore themselves, as opposed to m_recreate_pending's
	// narrower WSI-only damage. Destroy() clears this UNCONDITIONALLY
	// (before it tears anything down), because a torn-down slot is unsafe
	// for an offscreen BeginFrame exactly as it is for a presenting one -
	// m_recreate_pending alone would let an offscreen call bypass the check
	// and touch null pool/cmd/semaphore handles between a Destroy() and its
	// matching Create(). Checked first in BeginFrame, before the
	// presentation-only m_recreate_pending gate.
	BOOL m_ready = FALSE;
	// Accumulated time blocked waiting for a frame slot's previous submit, and
	// the frames it covers. Read and reset by the R5 heartbeat: it is the one
	// number that separates "the GPU (or WDDM paging it) is the bottleneck"
	// from "the CPU is", which no engine-side counter answers on R5.
	float gpu_wait_ms = 0.f;
	u32 gpu_wait_frames = 0;
	// The four blocking / queue calls at the frame edges, in QPC ticks, for the
	// LAST frame only - overwritten, never accumulated, so a reader that misses
	// a frame cannot be handed a stale sum. The R5 phase census (r5.h:eR5Phase)
	// picks these up once per frame and averages them itself.
	//
	// They are the other half of the fixed-cost hypothesis and no counter
	// covered them: a submit or a present that costs milliseconds regardless of
	// what was recorded looks exactly like an expensive post-process chain from
	// inside CRender::Render, and nothing inside that function can tell the two
	// apart.
	u64 edge_wait = 0, edge_acquire = 0, edge_submit = 0, edge_present = 0;
	// ---- Lazy frame-target open + DiscardNextOpen (VK-08) -------------------
	//
	// BeginFrame no longer records vkCmdBeginRendering on the frame target (the
	// acquired swapchain view, or the offscreen final-frame view). It records
	// the UNDEFINED -> COLOR_ATTACHMENT_OPTIMAL barrier (swapchain; unconditional)
	// and DEFERS the frame's one clear: m_frame_open_pending is TRUE until the
	// first scope open on that view, which then takes the clear instead of
	// LOAD. A normal frame's first swapchain open is set_RT_present's
	// SetFrameTarget after the scene/combine passes, so the frame no longer
	// spends a full-screen clear + store pass up front; menu/loading/UI-only
	// frames still clear because their first draw (or, failing that,
	// EndFrame) opens the scope with the clear.
	//
	// The deferral contract every consumer relies on:
	//  - VK_RenderScope::SetFrameTarget MUST call TakePendingFrameClear(view,..)
	//    and, when it returns TRUE, open with CLEAR to that colour (the
	//    explicit `clear` argument stays honoured too).
	//  - A draw that finds no scope open (VK_RenderScope::IsOpen() FALSE) must
	//    try OpenPendingFrameScope() before giving up: the pending frame scope
	//    is "the scope that was open at frame start" for every draw that never
	//    switched targets.
	//  - A reader of the frame image (output grade, screenshot mirror) runs
	//    after the composite pass has drawn into it, which consumed the pending
	//    clear; if it can ever run with nothing drawn, it must call
	//    OpenPendingFrameScope() (then RenderScopeVK.End) first. ActiveColorImage()
	//    counts such reads in m_pending_reads (-dxdebug visible).
	//  - EndFrame opens+clears+closes a still-pending frame target so the image
	//    is defined before PRESENT_SRC.
	// Startup safety valve: -vkeagerframe restores the old eager open.
	BOOL FrameOpenPending() const { return m_frame_open_pending; }
	// Consumes the deferred clear when `view` is the frame's active view;
	// writes the clear colour. FALSE (outputs untouched) when nothing is
	// pending or `view` is another target.
	BOOL TakePendingFrameClear(VkImageView view, float& r, float& g, float& b)
	{
		if (!m_frame_open_pending || view != m_active_view)
			return FALSE;
		m_frame_open_pending = FALSE;
		r = m_pending_clear[0];
		g = m_pending_clear[1];
		b = m_pending_clear[2];
		return TRUE;
	}
	// Opens the pending frame scope (clear load op) when one is pending and
	// the frame is valid. TRUE iff it opened one. Render thread only.
	BOOL OpenPendingFrameScope();

	// One-shot: the NEXT scope open of a colour attachment records
	// LOAD_OP_DONT_CARE and (registered targets) a transition from
	// oldLayout UNDEFINED with srcAccessMask 0 instead of preserving the old
	// contents, which saves the read/clear on a pass that overwrites every
	// pixel. The consumer is VK_RenderScope::Set/SetFrameTarget via
	// TakeDiscardNextOpen(); a latch nobody consumed is dropped at EndFrame.
	// SAFE-USE LIST (calling this wrongly silently corrupts the frame):
	//   ONLY a pass that is full-viewport (renderArea == the target, no
	//   scissor/sub-rect, ScaleFactor == 1), has NO stencil test/dependence on
	//   the old contents, is opaque (blend off / the shader replaces the
	//   destination) and writes 100% of the pixels (no discard/clip, no
	//   coverage holes). Verified candidates: output grade, ssfx_ssr gloss,
	//   ssfx_ao blur 1-4, full-RT ssfx_bloom, ssfx_copy, ssfx_prevpos, and
	//   ssfx_ao/il/ssr ONLY at ScaleFactor == 1.
	//   NEVER: combine_1 (runs over sky/clouds with a stencil LESSEQUAL 0x01
	//   test), any ScaleFactor > 1 sub-viewport pass (w / ScaleFactor leaves
	//   the rest of the target undefined), anything blended or stencilled.
	void DiscardNextOpen() { m_discard_next_open = TRUE; }
	BOOL TakeDiscardNextOpen()
	{
		const BOOL d = m_discard_next_open;
		m_discard_next_open = FALSE;
		return d;
	}

	// Count of ActiveColorImage() calls made while the frame clear was still
	// pending (the image holds no defined contents yet). Non-zero means some
	// reader ran before anything drew; see the contract above. Never reset.
	u32 m_pending_reads = 0;
	// The view THIS frame's (lazily opened) frame scope targets - the acquired
	// swapchain view in presentation mode, or the offscreen_target argument
	// in suppressed mode. Every consumer that used to read
	// HWVK.swapchain_views[image_index] directly (set_RT_present,
	// RenderToTarget, the screenshot mirror, output grade, the menu/degrade
	// reopen paths) reads ActiveColorView() instead, so a suppressed frame's
	// captures/reopens target the image the frame actually drew into rather
	// than an unrelated (or, mid-suppression, meaningless) acquired image.
	// VK_NULL_HANDLE outside BeginFrame/EndFrame, same validity window as
	// image_index.
	VkImageView m_active_view = VK_NULL_HANDLE;
	// Lazy-open state (see the block above ActiveColorView's neighbours:
	// FrameOpenPending/TakePendingFrameClear). Render thread only.
	BOOL m_frame_open_pending = FALSE;
	float m_pending_clear[3] = {0.f, 0.f, 0.f};
	BOOL m_discard_next_open = FALSE;
	// TRUE while m_active_view is the offscreen final-frame target rather
	// than an acquired swapchain image - i.e. this frame's presentation is
	// suppressed (CRenderDeviceRenderR5::Begin's IsSVPFrame()/isCamReady
	// latch, r5_stubs.cpp). Gates every WSI-only step in BeginFrame/EndFrame
	// (acquire, the acquire-semaphore wait, the render_done signal, the
	// PRESENT_SRC barrier, vkQueuePresentKHR) - an offscreen frame still
	// waits/resets its slot's timeline value, records commands, uploads
	// video, times GPU phases, flushes the constant ring and signals the
	// timeline semaphore exactly like a presenting one.
	BOOL m_offscreen_active = FALSE;

	[[nodiscard]] BOOL Create();
	void Destroy(); // waits device idle; teardown only
	// Arms m_recreate_pending. swapchain_only = TRUE only for causes the
	// swapchain-only fast path may handle; FALSE for everything else.
	// Combines with an already-pending arm: the fast path stays allowed only
	// if every arm since the last Create() allowed it.
	void ArmRecreate(BOOL swapchain_only)
	{
		m_recreate_swapchain_only = swapchain_only && (!m_recreate_pending || m_recreate_swapchain_only);
		m_recreate_pending = TRUE;
	}
	// Swapchain-only counterpart of Destroy()+Create(): keeps the timeline,
	// command pools and timeline_epoch, replaces render_done (sized to the new
	// swapchain's image count) and each slot's acquire semaphore, clears
	// m_recreate_pending. Preconditions: device idle, no frame open, swapchain
	// just replaced by a same-shape rebuild. FALSE leaves everything as it was.
	[[nodiscard]] BOOL RebuildSwapchainSync();
	// waits this slot's previous submit, begins cmd and arms the frame
	// target's DEFERRED open with (r,g,b) as its clear (see "Lazy frame-target
	// open" above; -vkeagerframe opens immediately). offscreen_target ==
	// VK_NULL_HANDLE (default) acquires a swapchain image and targets it; a
	// registered view instead skips acquire entirely and targets that view -
	// see m_offscreen_active above for what else that suppresses. Checked against m_ready first (see that flag's own
	// comment) - unsafe in either mode while the slot is torn down. FALSE
	// on swapchain out-of-date, OR on a pending recreate left by the
	// previous EndFrame's vkEndCommandBuffer failure: recreate swapchain
	// and retry. m_recreate_pending itself is a WSI-only concern (a
	// stranded acquire semaphore / an unrebuilt swapchain) an offscreen
	// call never touches, so it additionally gates presentation mode only -
	// it does not block an offscreen frame from recording/submitting while
	// it waits for the next presenting frame's recreate.
	// Recording of the frame's first scope open is LAZY - see m_frame_open_pending.
	BOOL BeginFrame(float r, float g, float b, VkImageView offscreen_target = VK_NULL_HANDLE);
	// closes the rendering scope; submits with sync2 and signals the frame
	// timeline in both modes; presentation mode additionally waits the
	// acquire semaphore, signals render_done, and presents - all skipped in
	// offscreen mode (see m_offscreen_active above).
	BOOL EndFrame();

	// The view/image this frame's scope is actually open on - see
	// m_active_view above. Guarded on m_frame_valid, not just m_active_view
	// != VK_NULL_HANDLE: the top-of-EndFrame early return (frame never
	// began) and vkQueueSubmit2's r5_wsi_fatal path (terminates the process)
	// never reach the tail that clears m_active_view, so m_frame_valid is
	// the one flag every invalid state actually clears.
	// ActiveColorImage() is out-of-line (vkHW.cpp): the offscreen case
	// resolves through RenderTargetsVK, which this header cannot see
	// without a circular include against vkRenderTarget.h.
	VkImageView ActiveColorView() const { return m_frame_valid ? m_active_view : VK_NULL_HANDLE; }
	VkImage ActiveColorImage();

	// Allocates one Set-0 descriptor set for the CURRENT frame slot from its
	// per-layout pool chain: tries the slot's non-full chunks for this layout,
	// and when they are out of sets creates one more (twice the previous size,
	// capped) and keeps it in the slot's list - the draw is never dropped for
	// exhaustion. VK_NULL_HANDLE only when the driver fails (pool creation or
	// allocation error other than pool exhaustion): logged once, counted in
	// set0_alloc_failures and noted as a hard failure; the caller drops that
	// draw/dispatch. The set is valid until the slot's next BeginFrame - it
	// must be fully written before it is bound and never updated afterwards.
	// Render thread only.
	VkDescriptorSet AllocSet0(const VK_Set0Layout& layout);

	// Destroys every slot's Set-0 pools. Caller guarantees the device is idle
	// (VK_PipelineManager::Invalidate: level unload / device reset, which also
	// retires the layouts the pools were sized for) - DestroyResources does it
	// too. Idempotent.
	void DestroySet0Pools();

	// Monotonic since process start; read by the vk_stats window (vkDraw.cpp).
	u32 set0_allocs = 0;         // sets allocated by the fallback
	u32 set0_pool_creates = 0;   // pools created (first per layout and slot, and every grow)
	u32 set0_alloc_failures = 0; // allocations that failed past pool growth - draw dropped

private:
	void DestroyResources();

public:
	Frame& current() { return frames[frame_index]; }
};

extern VK_FrameLoop FrameLoopVK;

// Compute chain (defined in vkDraw.cpp): between begin and end, consecutive dispatches of a
// multi-run pass keep their storage images in GENERAL and are ordered by a compute-to-compute
// barrier; end restores each image to shader-read once. Nothing but those dispatches may be
// recorded between the two calls.
void vk_compute_chain_begin();
void vk_compute_chain_end();
