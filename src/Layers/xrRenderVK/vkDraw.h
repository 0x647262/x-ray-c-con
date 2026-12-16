// vkDraw.h : the seam between CBackend's recorded state and the command buffer.
//
// CBackend::Render records topology, buffers, shaders and constants and then
// calls one of these. CBackend::PrepareDrawVK turns that record into a bound
// pipeline, a pushed descriptor set and dynamic state; these submit the draw
// itself. CBackend::Compute does the equivalent for dispatch, minus the
// per-draw elision cache below - PrepareDrawVK earns that back over thousands
// of draws a frame, dispatch is nowhere near that frequency.
//
// Texture and sampler descriptors are written every draw, not left unbound:
// PrepareDrawVK assembles a VkDescriptorImageInfo per binding (image view +
// sampler) and falls back to a stand-in view/sampler whenever CTexture has no
// surface or the blender left the slot unbound, rather than skipping the write.
//
// A draw or dispatch with no rendering scope open is also dropped: recording
// outside vkCmdBeginRendering is invalid, and the render-target layer is what
// opens one for anything other than the swapchain image. Dispatch runs the
// other way - vkCmdDispatch is illegal INSIDE one - so vk_submit_dispatch
// closes any open scope itself rather than asserting; the next set_RT/
// ApplyRTandZB reopens whatever it needs, same as set_RT_present already does.

#pragma once

#include "vkHW.h"

class R_constant_table;
class CTexture;
class vkState;
class VK_ConstantBufferShadow;

// indexed = TRUE  -> count is an index count, first is the first index,
//                    baseVertex is added to each fetched index
// indexed = FALSE -> count is a vertex count, first is the first vertex
// verts/polys - the exact CBackend::Render stat.verts/stat.polys
// contribution for THIS draw call (countV/PC, or 3*PC/PC for the
// non-indexed overload) - required, not defaulted, so a caller added later
// without them fails to compile instead of silently zeroing per-pass verts.
void vk_submit_draw(u32 count, u32 first, u32 baseVertex, BOOL indexed, u32 verts, u32 polys);

// 5B: n >= 1 indexed TRIANGLELIST draws that share one (SPass*, SGeometry*) and
// one RenderScopeVK. One PrepareDrawVK, then one vkCmdDrawIndexedIndirect per
// chunk out of IndirectRingVK (n >= 2, feature + cvar on) or a vkCmdDrawIndexed
// loop. Logical DrawStatsVK.draws/draw_verts/draw_polys advance by n draws'
// worth exactly as n x vk_submit_draw would. Not phase-gated, never touches
// the PHASE_NORMAL-only 'VK submit split' accumulators.
struct VkDrawArgs;
void vk_submit_draw_group(const VkDrawArgs* a, u32 n);

// 5B: per-stats-window group submission counters (this layer's half of the
// 'VK mdi:' line). vk_mdi_window_take returns the window and zeroes it;
// ring_peak_cmds is read from IndirectRingVK at take time (not zeroed here).
struct VkMdiWindow
{
	u32 groups, indirect_calls, indirect_cmds, direct_cmds, ring_full_groups, nofeature_groups, ring_peak_cmds;
};
void vk_mdi_window_take(VkMdiWindow& out);

// 4A-0a: -dxdebug bone-count histogram, called once per skinned draw from the
// shared CSkeletonX::_Render (under USE_VK there). Callers test dxdebug first.
void vk_note_skin_bones(u32 bone_count, bool normal_phase);

// 5A-0a: -dxdebug skinned-draw probe. CSkeletonX::_Render (under USE_VK, after
// testing dxdebug) brackets the one RCache.Render of a skinned draw with
// begin/end. `parent` is the CKinematics (identity only), `ucalc_time` its
// UCalc_Time, `bone_count` the palette rows/3 it uploaded, `used_bones` how many
// of those bones carry vertex influence, `arrays_declared` how many palette
// arrays (sbones_array, sbones_array_prev) the bound shader declares,
// `prev_written` whether the previous palette was written, `remapped` whether
// the draw used a per-child bone map instead of direct Parent bone indices.
void vk_skin_probe_begin(const void* parent, u32 ucalc_time, u32 bone_count, u32 used_bones, bool normal_phase,
                         u32 arrays_declared, bool prev_written, bool remapped);
void vk_skin_probe_end();

// 5A-0c: -dxdebug wait/creation spike probes, callable from any thread. `kind`
// 0 = synchronous TexturesVK.CreatePrepared in CTexture::surface_get_for_bind_impl,
// 1 = UCalc_Mutex acquisition wait (site 0 = CSkeletonX::_Render, 1 =
// CKinematics::CalculateBones, 2 = CKinematics::Bone_GetAnimPos). Callers test
// dxdebug, time with CPU::QPC(), call vk_spike_note(kind, site, ticks) and,
// only when it returns true (>= 2 ms), build the texture cName / visual debug
// name and call vk_spike_event (capped at 4 lines per second).
bool vk_spike_note(u32 kind, u32 site, u64 ticks);
void vk_spike_event(u32 kind, u32 site, const char* name, u64 ticks);

// W6-F: one 'VK engine hitch:' event line, called from the engine's FrameMove
// (device.cpp, which declares it itself) once a FrameMove client section
// execution exceeded EngineSectionHitchMs. `label` = "<client>.<section>", `ticks`
// = QPC ticks of its self time, `frame` = Device.dwFrame. Capped at 2 lines per
// second; main thread only.
void vk_engine_hitch_event(const char* label, u64 ticks, u32 frame);

// CBackend::Compute's only VK-side call. Takes what PrepareDrawVK reads off
// `this` directly, as explicit arguments instead - this is a free function in
// a file CBackend does not grant friendship to, and Compute() (mine to edit,
// vkR_Backend_Runtime.h) already has the private access to hand them over.
//   cs               - the bound compute shader, cast the same way PrepareDrawVK
//                       casts vs/ps/gs/hs/ds.
//   ctable           - the compute shader's reflected constant table (CBackend's
//                       single shared ctable field; set_CS + set_Constants leave
//                       it naming the compute shader by the time Compute() runs).
//   textures_cs      - CBackend::textures_cs, mtMaxComputeShaderTextures wide.
//                       Sampled images (t#) only.
//   uav_cs           - CBackend::textures_uav[R5_VK_STAGE_COMPUTE], same width.
//                       Storage images (u#) only. A separate array because the
//                       two classes share the local slot numbering: a kernel's
//                       t0 and u0 are different resources at the same slot.
//   state            - CBackend::state, cast to vkState* (samplers live here).
//   compute_constants - CBackend::m_aStageConstants[R_constants::BT_Compute],
//                       MaxCBuffers wide - active POINTERS into the bound
//                       compute table's own owned shadows (r_constants.h),
//                       reseated by set_Constants; a null entry means that
//                       block index is not declared by the bound table.
void vk_submit_dispatch(VkShaderModule cs, const R_constant_table* ctable,
                        CTexture* const* textures_cs, CTexture* const* uav_cs,
                        const vkState* state,
                        VK_ConstantBufferShadow* const* compute_constants,
                        u32 groupsX, u32 groupsY, u32 groupsZ);

// CBackend::ComputeIndirect(VkBuffer, VkDeviceSize)'s only VK-side call: the same
// binding path as vk_submit_dispatch (one shared implementation), ending in
// vkCmdDispatchIndirect. The group counts are three consecutive u32 at
// `args_offset` of `args_buf`, a buffer created with VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT
// (a shader bus args lane, r5_bus_buffers.h). A buffer barrier makes the args
// visible to INDIRECT_COMMAND_READ here, so a compute write or a CPU upload to
// the buffer needs no extra synchronisation from the caller. A null `args_buf`
// skips the dispatch (counted in dispatches_skipped).
void vk_submit_dispatch_indirect(VkShaderModule cs, const R_constant_table* ctable,
                                 CTexture* const* textures_cs, CTexture* const* uav_cs,
                                 const vkState* state,
                                 VK_ConstantBufferShadow* const* compute_constants,
                                 VkBuffer args_buf, VkDeviceSize args_offset);

// ---------------------------------------------------------------------------
// Live texel buffers behind Buffer<T> / RWBuffer<T> bindings.
//
// The shader bus (r5_bus_buffers.cpp, xrRenderPC_R5) owns the VkBuffer of each
// buffer lane and registers a resolver at device create; the draw and dispatch
// binders call it once per declared texel-buffer binding and write whatever it
// answers (falling back to HWVK's dummy view when it answers false).
//
//   alias_name  cName of the CTexture the blender bound at the binding's slot
//               ($user$busbuf_<id> / $user$busbufu_<id>), null for none.
//   hlsl_name   the declared HLSL name (bus_<id>), the lookup when alias_name is null.
//   type        VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER or ..._STORAGE_TEXEL_BUFFER.
//   elem        R5_VK_TexelElem of the declaration (0 float, 1 uint, 2 sint).
//   components  channels the declaration names (R_constant::components), 1 for a
//               RWBuffer<uint>, 4 for the 4-wide types.
//
// The resolver answers false for a lane it has no buffer for yet and for a lane
// whose kind does not match the declaration; `out` is then ignored.
// ---------------------------------------------------------------------------
struct VK_TexelBufferBinding
{
	VkBufferView view = VK_NULL_HANDLE;
	// The buffer behind `view`, for the barriers the dispatch records.
	VkBuffer buffer = VK_NULL_HANDLE;
	// Unique per buffer creation, never reused: a recycled VkBufferView handle
	// compares equal to the one it replaced, the token does not, so the
	// descriptor assembly cache fingerprints (view, token).
	u64 token = 0;
};

typedef bool (*VK_TexelBufferResolver)(LPCSTR alias_name, LPCSTR hlsl_name, VkDescriptorType type, u32 elem,
                                       u32 components, VK_TexelBufferBinding& out);

// Registers the resolver, null unregisters it. Render thread, at device create and destroy.
void vk_set_texel_buffer_resolver(VK_TexelBufferResolver fn);

// Blend constants (VK_DYNAMIC_STATE_BLEND_CONSTANTS is declared by every pipeline) for draws whose
// state uses D3DBLEND_BLENDFACTOR, the shader bus object masks (r5_bus_mask). VK-global, render
// thread only. PrepareDrawVK records them on the first draw of each command buffer and again
// whenever they differ from what the buffer last received, so a frame that never calls this
// still records exactly one vkCmdSetBlendConstants({0,0,0,0}) per command buffer.
// The value is valid for the engine frame (Device.dwFrame) it was set in only: a later frame reads
// zeros again without an explicit reset, so an unbalanced caller cannot leak a factor across frames.
void r5_set_blend_constants(const float rgba[4]);
// Back to {0,0,0,0}. Call at the end of a replay and from RCache.Invalidate-style resets.
void r5_blend_constants_reset();

// Re-resolves every live vkState's samplers if the console aniso/bias changed since the last draw
// (the sweep PrepareDrawVK runs first). For a caller that copies another state's sampler handles
// before its draw (the shader bus object masks' derived states), so it never copies handles the
// sweep is about to retire. Render thread only.
void vk_sync_sampler_generation();

// Names each of the 14 dynamic states VK_PipelineManager::Build declares, in
// that exact order, so VK_DrawStats::dynstate_issued/_elided below can report
// per state rather than as one aggregate rate - which cannot distinguish
// "every state churns" from "one state never elides". Keep in sync with that
// list by construction: a state declared there with no id here leaves its
// vkCmdSet* call uncounted, not miscounted.
enum VK_DynStateId
{
	VK_DYNSTATE_VIEWPORT = 0,
	VK_DYNSTATE_SCISSOR,
	VK_DYNSTATE_CULL_MODE,
	VK_DYNSTATE_FRONT_FACE,
	VK_DYNSTATE_PRIMITIVE_TOPOLOGY,
	VK_DYNSTATE_DEPTH_TEST_ENABLE,
	VK_DYNSTATE_DEPTH_WRITE_ENABLE,
	VK_DYNSTATE_DEPTH_COMPARE_OP,
	VK_DYNSTATE_STENCIL_TEST_ENABLE,
	VK_DYNSTATE_STENCIL_OP,
	VK_DYNSTATE_STENCIL_COMPARE_MASK,
	VK_DYNSTATE_STENCIL_WRITE_MASK,
	VK_DYNSTATE_BLEND_CONSTANTS,
	VK_DYNSTATE_STENCIL_REFERENCE,
	VK_DynStateCount,
};

// Frame counters, so the gap is visible in the log rather than silent.
struct VK_DrawStats
{
	u32 draws = 0;
	u32 draws_skipped = 0;
	u32 dispatches = 0;
	u32 dispatches_skipped = 0;

	// Per-pass draw/vert/prim attribution. Monotonic, session-lifetime,
	// incremented ONLY alongside a successful `draws` submission below - never
	// on a draws_skipped path - so VK_RenderScope can snapshot and delta them
	// exactly like `draws` itself, at scope open/close and with no per-draw
	// pass-row lookup. The per-draw contribution is threaded in from
	// CBackend::Render's own countV/PC (vk_submit_draw's `verts`/`polys`)
	// rather than derived from `count`: `count` is an index count for indexed
	// topology and does not equal RCache.stat.verts/.polys for every topology.
	u64 draw_verts = 0;
	u64 draw_polys = 0;

	// Breakdown of draws_skipped by the PrepareDrawVK guard that rejected the
	// draw. draws_skipped stays the total; these three name which guard fired.
	u32 draws_no_scope = 0;
	u32 draws_no_pipeline = 0;
	u32 draws_bad_tess = 0;

	// Elision counters (VK_DrawStateCache): commands a draw would have recorded
	// that were identical to the last one recorded into the same command
	// buffer, and so were not issued. `draws` is the divisor - each draw
	// records at most one pipeline bind and lookup, fourteen dynamic-state
	// calls and two buffer binds. Reported once a second by vk_submit_draw.
	u32 pipeline_binds_skipped = 0;
	u32 pipeline_lookups_skipped = 0;
	u32 dynstate_skipped = 0;
	u32 buffer_binds_skipped = 0;
	// Real vkCmdBindVertexBuffers/vkCmdBindIndexBuffer calls, so
	// buffer_binds_issued + buffer_binds_skipped is every bind attempt
	// PrepareDrawVK made this session: a skip count alone cannot state a rate
	// without the population it was measured against.
	u32 buffer_binds_issued = 0;

	// Per-state breakdown of the aggregate above, indexed by VK_DynStateId -
	// what lets the per-second census name WHICH of the 14 vkCmdSet* calls is
	// still firing every draw instead of reporting only the lumped rate.
	u32 dynstate_issued[VK_DynStateCount] = {};
	u32 dynstate_elided[VK_DynStateCount] = {};

	// VK_DrawStateCache::Reset() accounting. A draw that enters the
	// dynamic-state block with primed == FALSE cannot elide ANY of the 14 calls
	// no matter how unchanged the values are - Changed()/ChangedBytes() both
	// gate on `primed` first. cache_reset_cmd/_scope/_bisect are the three
	// independent reasons primed can be FALSE on entry; primed_entries +
	// unprimed_entries == draws, which separates "elision was possible but the
	// values differed" from "elision was never possible this draw".
	u32 dynstate_cache_reset_cmd = 0;
	u32 dynstate_cache_reset_scope = 0;
	u32 dynstate_cache_reset_bisect = 0;
	u32 dynstate_cache_primed_entries = 0;
	u32 dynstate_cache_unprimed_entries = 0;

	// Descriptor pushes (VK_DrawStateCache::DescriptorsMatch). The two are the
	// whole population of draws that assembled a non-empty write list, so
	// skipped/(skipped+issued) is the match rate the elision rests on. A LOW
	// match rate is a finding, not a fault: it means the assembled set
	// genuinely differs per draw, per-draw descriptor cost is irreducible on
	// this design, and parallel command recording is the remaining lever.
	u32 descriptor_pushes_skipped = 0;
	u32 descriptor_pushes = 0;

	// The image half and the buffer half of a cached descriptor list are
	// counted independently. A ring offset moving on one cbuffer entry must not
	// read as invalidating texture/sampler entries that did not change - one
	// all-or-nothing pair would tie the whole list's validity to whichever
	// fingerprint changes most often. image_reused+image_rebuilt and
	// buffer_refreshed+buffer_rebuilt are each a full population (every entry
	// of that kind seen), so X/(X+Y) is that half's own hit rate.
	// avoided/performed is the population a whole-list assemble() ran against;
	// a buffer entry never forces one by itself - see VK_DescAssemblyCache's
	// per-part note for why a buffer refresh in place leaves the pushed list
	// byte-identical to a full assemble().
	u32 descriptor_image_entries_reused = 0;
	u32 descriptor_image_entries_rebuilt = 0;
	u32 descriptor_buffer_entries_refreshed = 0;
	u32 descriptor_buffer_entries_rebuilt = 0;
	u32 descriptor_full_assembles_avoided = 0;
	u32 descriptor_full_assembles_performed = 0;
	// Cause split for descriptor_full_assembles_performed above - D1
	// attribution only, no new caching decision. Exactly one bucket is
	// incremented per full assemble() (PrepareDrawVK's validation loop
	// `break`s on the first entry that fails), so these five sum to the
	// same window's full_assembles_performed delta. `other` absorbs every
	// !same_shader rebuild (a shader/pipeline-key change, or the first
	// assemble ever) - no per-entry fingerprint exists to blame for those,
	// same population a first-use pipeline miss would report.
	// `rt_generation` requires proof, not a same-frame guess: it only fires
	// when the mismatched entry's surface was resolved through
	// VK_RenderTargets at build time AND RenderTargetsVK.CreationGeneration()
	// has since advanced past the value sampled at that build - see
	// VK_DescAssemblyCache::Entry::rt_generation_at_build. A surface swap on
	// a texture the RT registry never owned, or an RT-owned surface whose
	// generation has not moved, falls to `surface_generation` instead.
	u32 descriptor_full_rebuild_name_fallback = 0;
	u32 descriptor_full_rebuild_texture_identity = 0;
	u32 descriptor_full_rebuild_surface_generation = 0;
	u32 descriptor_full_rebuild_rt_generation = 0;
	u32 descriptor_full_rebuild_other = 0;
	// 4A-2 partial rebuild: draws on which the same-shader clean-check found failed
	// image entries and re-resolved only those in place (PARTIAL MODE of
	// PrepareDrawVK's assemble) instead of a full assemble(). Such a draw counts as
	// a full assemble AVOIDED and bumps NO descriptor_full_rebuild_* cause bucket;
	// its re-resolved entries are counted in descriptor_image_entries_rebuilt and
	// again in _partial_entries, the rest in descriptor_image_entries_reused.
	u32 descriptor_partial_rebuilds = 0;
	u32 descriptor_partial_entries = 0;
	// dxdebug-only soundness audit, SAMPLED: re-running the full walk on
	// every draw that avoided an assemble() and comparing it byte for byte
	// costs back exactly what this cache saves, and it runs inside `prep`'s own
	// timing bracket. Auditing 1-in-64 of those draws instead - see
	// PrepareDrawVK's verification block - still catches a systematic
	// dependency miss within seconds against the millions of draws a session
	// records, at far less distortion. `samples` is the population `stale` is
	// measured against, so stale/samples is the rate that matters, never
	// stale/draws. Compare-only either way: the audit never changes what is
	// bound.
	u32 descriptor_stale_mismatches = 0;
	u32 descriptor_audit_samples = 0;

	// Whole-block copies the constant write-through avoided (AccessDirect) -
	// one per direct epoch that took ring memory instead of the shadow, times
	// the bytes that copy would have moved.
	// Zero here with grass on screen means the admission rule rejected the
	// detail `array` block and the ring traffic is unchanged.
	u32 direct_writethrough = 0;
	u64 direct_bytes_saved = 0;

	// UI submission, counted in dxUIRender::FlushPrimitive. Separates "the UI
	// never asked us to draw" from "it asked and the draw was dropped" - the
	// two look identical from the draw counter alone, and the first is an
	// xrGame-side problem while the second is a backend one.
	u32 ui_flushes = 0;
	u32 ui_empty_flushes = 0;
	// A real flush with no scope open records into nothing. DX11 accepts a draw
	// at any time; Vulkan needs an open rendering scope, and the in-game
	// console, stats and pause all draw after CRender::Render has returned.
	u32 ui_flushes_no_scope = 0;

	// Times PrepareDrawVK's scissor clamp fired: a producer (light bound, UI,
	// ImGui) handed set_Scissor a rect whose offset went negative, which
	// VUID-vkCmdSetScissor-x-00595 forbids. The clamp keeps the draw legal;
	// this count is what keeps a bad producer visible instead of silently
	// absorbed - see r5_report_sentinels.
	u32 scissor_clamped = 0;
};

extern VK_DrawStats DrawStatsVK;

// ---------------------------------------------------------------------------
// Capped diagnostics: one budget table shared by every topic that reports a
// few times and then goes silent. A topic is keyed by the message pointer its
// caller passes (string literals have static storage, so identity is pointer
// equality) and reports at most `limit` times per level. One frame issues
// thousands of draws; a per-draw message would cost more than the draw did,
// and the first occurrences carry the information.
//
// Budgets are per level, not per process: the first rendered frames are the
// spawn/loading view, and a budget spent there silences the instrument for
// the gameplay a reader actually cares about. r5_report_reset() is that
// per-level tick, called at level load next to TexturesVK.ResetProbes()
// (r5_loader.cpp), for the same reason the texture registry resets its own.
//
// r5_report_once answers "should I emit now?" and leaves the message to the
// caller - for text with runtime content (texture names, multi-line dumps).
// r5_report_gap takes a constant message and emits it itself as "~ VK: %s",
// so a one-shot draw-drop site is a single call with no local state.
bool r5_report_once(LPCSTR what, u32 limit = 1);
void r5_report_gap(LPCSTR what);
void r5_report_reset();
void r5_report_dump();

// One "* VK sentinels:" line covering the renderer's failure counters (scope
// opens/clears/stale-latches, the three draws_skipped breakdowns, UI no-scope
// flushes, ring overflow/budget-drop totals, upload submit/wait totals), plus
// the "* VK validation:" line via r5_report_validation(). Called from the
// heartbeat (full_census = FALSE) and unconditionally at shutdown
// (full_census = TRUE, which dumps the per-VUID census too).
void r5_report_sentinels(BOOL full_census = FALSE);

// ---------------------------------------------------------------------------
// vk_stats: a fixed one-second performance window turned into an immutable
// published snapshot, gated behind -dxdebug and independent of
// r5_report_sentinels above. VK_HW::SelectPhysicalDevice auto-enables periodic
// output the instant dxdebug resolves TRUE for the run, so collection and
// output turn on together; a runtime `vk_stats off` afterward only silences
// output for that same debug run - collection keeps running underneath it.
// State is private to vkDraw.cpp; this is the whole public surface.
//
// Render-thread-only: r5_vk_stats_end_frame is the sole reader of every live
// renderer counter this collects and the sole owner of its baselines/window.
// Every other function here only ever touches the published snapshot behind
// a lock, or an atomic control flag - see vkDraw.cpp.
// ---------------------------------------------------------------------------
enum class EVkStatsOutput : u8
{
	Periodic, // completed-window auto-output while `vk_stats on` -> PreferDedicated
	Explicit, // `vk_stats` / `vk_stats dump` -> MainAndDedicated
};

// Called once, as the LAST statement in CRenderDeviceRenderR5::End()
// (r5_stubs.cpp), after every screenshot/mirror/grade-capture commit -
// `submitted` is FrameLoopVK.EndFrame()'s own return value. A plain no-op
// without dxdebug (no collection, no window advancement, no
// publication); with it, advances the window every frame regardless of
// whether periodic output or even a completed baseline exists yet - never
// separately gated on `vk_stats on`.
void r5_vk_stats_end_frame(BOOL submitted);

// Per-frame distributions of the R5 frame bracket (CRenderDeviceRenderR5::
// Begin()/End(), r5_stubs.cpp), every frame, in microseconds: unlike the
// 'VK frame bracket:' window MEANS these keep the per-frame shape (bimodal
// frames, spikes). Written only while dxdebug (callers test it), drained by
// the vk_stats window like everything else. Note seqrender here is the WHOLE
// bracket - Begin()-entry to End()-exit - not the narrower Begin-return to
// End-entry span the bracket line's own 'seqrender' mean reports; with
// engine_gap it sums exactly to period. over_a on each = above 2000 ms.
struct VK_FrameDistStats
{
	SLog2UsStats seqrender{2000000};  // Begin()-entry[N] -> End()-exit[N]
	SLog2UsStats engine_gap{2000000}; // End()-exit[N] -> Begin()-entry[N+1]
	SLog2UsStats period{2000000};     // Begin()-entry[N] -> Begin()-entry[N+1]
};
extern VK_FrameDistStats FrameDistVK;

// `vk_stats on|off`: enables/disables periodic output only, and only while
// dxdebug is set (a no-op otherwise - collection never runs to produce
// anything for periodic output to show). Collection, reset consumption,
// baseline advancement and publication are otherwise unaffected by this
// flag.
void r5_vk_stats_set_enabled(BOOL enabled);
BOOL r5_vk_stats_enabled();

// `vk_stats reset`: atomically requests a clean baseline at the next
// render-frame boundary and invalidates the currently published snapshot.
// Returns immediately; never touches a live renderer counter itself. A
// no-op without dxdebug - there is no live baseline/window to reset.
void r5_vk_stats_request_reset();

// Copies the published snapshot under lock, then formats and writes it
// through RendererLog after unlocking - the one formatter shared by periodic
// output and `vk_stats dump`. Never touches a live renderer counter.
// Without dxdebug, prints "VK stats: requires -dxdebug" instead - an
// explicit message, not a silent no-op, since this is always either the
// periodic-output call site (itself only reachable once collection is
// already gated on) or an explicit console-requested report.
void r5_vk_stats_report(EVkStatsOutput mode);

// `vk_stats` / `vk_stats dump`: == r5_vk_stats_report(EVkStatsOutput::Explicit)
// - inherits report's own -dxdebug gate.
void r5_vk_stats_dump();
