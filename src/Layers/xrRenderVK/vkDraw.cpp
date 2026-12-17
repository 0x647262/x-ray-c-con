// vkDraw.cpp : draw submission - pipeline bind, descriptor writes, dynamic state.

#include "stdafx.h"
#include "../xrRender/RenderDebug.h"
#include "vkDraw.h"
//	r5_resources() + CResourceManager::FindTexture, for the name-driven
//	unbound-slot resolution below.
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "vkPipeline.h"
#include "vkState.h"
#include "vkConstantRing.h"
#include "vkIndirectRing.h"
#include "vkConstantBuffer.h"
#include "vkSkinBones.h"
#include "vkSH_Texture.h" // MarkUsedThisFrame

//	Viewport depth range, [0,1] except while the HUD draws - see the note at
//	the viewport below. Written by CRender::rmNear/rmNormal.
float r5_vp_depth_min = 0.f;
float r5_vp_depth_max = 1.f;
// R5_VK_SHIFT_B: the b-register shift the descriptor set layout is built with.
#include "vkConstantTable.h"
#include "vkTexture.h"
#include "vkResidency.h"
#include "vkRenderTarget.h"
#include "vkLog.h"

VK_DrawStats DrawStatsVK;

// One budget table for every capped diagnostic, keyed by the message pointer
// (all keys are string literals with static storage). Counts the occurrences
// actually reported, so "report at most N times" is one mechanism for both the
// one-shot draw gaps (limit 1) and the probe budgets (limit 8).
struct R5_ReportEntry
{
	LPCSTR what = nullptr;
	u32 count = 0;
};
static R5_ReportEntry s_reports[32];

bool r5_report_once(LPCSTR what, u32 limit)
{
	for (R5_ReportEntry& e : s_reports)
	{
		if (e.what == what)
		{
			//	Count EVERY occurrence and gate only the printing. A count that
			//	froze at the limit would make a fault firing once and one firing
			//	every frame produce byte-identical logs, so a gap happening 60
			//	times a second would read exactly like a one-off at boot.
			++e.count;
			return e.count <= limit;
		}
		if (!e.what)
		{
			e.what = what;
			e.count = 1;
			return true;
		}
	}
	//	32 topics is far past what the renderer knows; reaching here is a
	//	wiring bug. Report rather than drop - silence is the failure mode this
	//	table exists to prevent.
	return true;
}

//	The budget above counts OCCURRENCES against one key, so a slot that misses
//	every frame starves the rest: a 12-report budget spent entirely on two
//	recurring slots hides however many others miss once. These diagnostics want
//	one line per distinct slot instead, so they dedupe on the constant name -
//	a shared_str, whose c_str() pointer is stable for the constant's lifetime.
//	Cleared by r5_report_reset with everything else, so a level transition
//	re-arms it rather than reporting the first level's slots forever.
static LPCSTR s_slot_seen[64];

static bool r5_slot_once(LPCSTR name)
{
	for (LPCSTR& e : s_slot_seen)
	{
		if (e == name)
			return false;
		if (!e)
		{
			e = name;
			return true;
		}
	}
	return false;
}

void r5_report_gap(LPCSTR what)
{
	//	dxdebug MUST short-circuit first: r5_report_once() has the side
	//	effect of marking `what` as seen and spending its budget slot, so
	//	evaluating it while un-instrumented would silently consume the
	//	first occurrence and leave a later -dxdebug run permanently
	//	suppressed for that topic.
	if (RenderDebug::Enabled() && r5_report_once(what))
		RendererLog(ELogCategory::Gap, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: %s", what);
}

//	Totals for every gap topic seen so far, for the -dxdebug frame census. A
//	gap's RATE is what separates a boot-time one-off from a per-frame fault,
//	and the report itself is rate-limited, so the count has to be surfaced
//	separately or the log cannot tell those apart.
void r5_report_dump()
{
	for (const R5_ReportEntry& e : s_reports)
	{
		if (!e.what)
			break;
		if (e.count > 1)
			RendererLog(ELogCategory::Gap, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK gap tally: %u x %s", e.count, e.what);
	}
}

void r5_report_reset()
{
	for (R5_ReportEntry& e : s_reports)
	{
		e.what = nullptr;
		e.count = 0;
	}
	//	The per-slot set is capped; without this it fills during the loading
	//	screen and goes permanently silent, which reads as "no problem".
	for (LPCSTR& e : s_slot_seen)
		e = nullptr;
}

void r5_report_sentinels(BOOL full_census)
{
	//	Allocator-refusal VkResults live in vkTexture.cpp (it owns both call
	//	sites); VK_HW carries only the event count. Device-side result first:
	//	it is the call pageable memory is supposed to rescue, so
	//	OUT_OF_DEVICE_MEMORY there is the pass/fail reading for a
	//	r__vk_pressure_skip=0 run. A host-side refusal is expected for
	//	optimal-tiled images and proves nothing on its own.
	LONG alloc_dev_result = 0, alloc_host_result = 0;
	TexturesVK.AllocFailureStats(alloc_dev_result, alloc_host_result);

	//	The refusal count alone CANNOT settle the pressure_skip=0 experiment.
	//	r5_create_image can fail device-local, then SUCCEED via
	//	AUTO_PREFER_HOST: the call returns success, no refusal is counted,
	//	and the image lives in system memory. Zero refusals with a non-zero
	//	demotion count means the bypass merely relocated the allocations
	//	across PCIe - a performance cliff, not the driver paging on our
	//	behalf. Only zero refusals AND zero demotions supports "the driver
	//	handled it (or there was no pressure)".
	u32 demoted_images = 0;
	u64 demoted_bytes = 0;
	TexturesVK.DemotedStats(demoted_images, demoted_bytes);
	u32 ram_payload_count = 0;
	u64 ram_payload_bytes = 0;
	r5_ram_payload_snapshot(ram_payload_count, ram_payload_bytes);
	//	Uploads: no host wait runs under queue_guard any more (the render-target
	//	transition and every texture/buffer upload submit asynchronously; the
	//	screenshot readback and mip demotion wait on the upload timeline with
	//	the guard released), so the only upload figures are submit/wait totals
	//	and the staging ring's own occupancy.
	u32 staging_chunks = 0, staging_stalls = 0;
	HWVK.StagingRingStats(staging_chunks, staging_stalls);

	RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "VK sentinels: %u scope opens, %u colour clears consumed, %u stale clear latches | "
	    "%u draws no scope, %u no pipeline, %u bad tess (of %u skipped) | %u UI flushes with no scope | "
	    "%u scissor rects clamped to a non-negative offset | "
	    "ring %u lost total, %u spilled(grown) total, %u budget drops total (last %s) | uploads %u submits, "
	    "%u timeline waits (none lock-held) | staging ring %u chunks, %llu MB now, %llu MB peak, %u stalls | "
	    "ram_ready cpu=%u/%lluB (awaiting upload, not GPU/upload staging) | "
	    "%u hard failures (first: %s), %u vertex-input gaps | "
	    "%u texture allocator refusals (last device VkResult %d, host %d) | "
	    "%u images demoted to system memory (%u MB)",
	    RenderScopeVK.Opens(), RenderScopeVK.ColorClearOpens(), RenderScopeVK.StaleClearLatches(),
	    DrawStatsVK.draws_no_scope, DrawStatsVK.draws_no_pipeline, DrawStatsVK.draws_bad_tess,
	    DrawStatsVK.draws_skipped, DrawStatsVK.ui_flushes_no_scope,
	    DrawStatsVK.scissor_clamped,
	    ConstantRingVK.overflows_total, ConstantRingVK.spills_total, ConstantRingVK.budget_drops_total,
	    ConstantRingVK.last_drop_pass ? ConstantRingVK.last_drop_pass : "-",
	    HWVK.upload_submits.load(std::memory_order_relaxed), HWVK.upload_waits.load(std::memory_order_relaxed),
	    staging_chunks, (unsigned long long)(HWVK.StagingCurrentBytes() / (1024 * 1024)),
	    (unsigned long long)(HWVK.StagingPeakBytes() / (1024 * 1024)), staging_stalls,
		ram_payload_count, (unsigned long long)ram_payload_bytes,
	    HWVK.hard_failures.load(std::memory_order_relaxed),
	    HWVK.hard_failure_first.load(std::memory_order_acquire) ? HWVK.hard_failure_first.load(std::memory_order_acquire) : "-",
	    HWVK.vertex_input_gaps.load(std::memory_order_relaxed),
	    u32(HWVK.texture_alloc_failures), int(alloc_dev_result), int(alloc_host_result),
	    demoted_images, u32(demoted_bytes >> 20));

	//	Buffer frees are counted rather than logged one by one (vkHW.h), so
	//	this function's two cadences - the -dxdebug heartbeat and the
	//	shutdown census - are the only things that ever speak for them. Count
	//	and bytes leave together under the guard: a record has to describe one
	//	set of frees, not this interval's count against the next interval's
	//	bytes. Logged after the guard is released, and zeroed together, so a
	//	quiet interval has nothing to say and says nothing.
	u32 buffers_freed = 0;
	u64 buffers_freed_bytes = 0;
	{
		xrCriticalSectionGuard guard(HWVK.buffers_freed_guard);
		buffers_freed = HWVK.buffers_freed_interval;
		buffers_freed_bytes = HWVK.buffers_freed_bytes_interval;
		HWVK.buffers_freed_interval = 0;
		HWVK.buffers_freed_bytes_interval = 0;
	}
	if (buffers_freed)
		RendererLog(ELogCategory::Memory, ELogSeverity::Trace, ERendererLogVisibility::DedicatedOnly,
		    "VK buffers freed: %u buffers, %llu bytes",
		    buffers_freed, (unsigned long long)buffers_freed_bytes);

	if (full_census)
	{
		//	True high-water, not the heartbeat's point sample of cursor.
		//	frame_peak is last frame's slice fill; frame_peak_max is the worst
		//	ever, with the frame it happened on so a report can say how long
		//	ago. grows is how many times self-sizing has doubled the slice this
		//	run.
		//	DVB (vertex) high-water is bytes; DIB (index) is index count - the
		//	two streams' mPosition units differ (R_DStreams.h), so they get
		//	their own labelled fields rather than a summed total that would
		//	mean nothing.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			"VK ring high-water: %llu KB last frame, %llu KB peak (frame %u) | %u grows || "
		    "DVB %u B last, %u B peak (frame %u), %u grows | DIB %u idx last, %u idx peak (frame %u), %u grows",
		    ConstantRingVK.frame_peak / 1024, ConstantRingVK.frame_peak_max / 1024,
		    ConstantRingVK.frame_peak_max_frame, ConstantRingVK.grows,
		    RCache.Vertex.vk.FramePeak(), RCache.Vertex.vk.FramePeakMax(), RCache.Vertex.vk.FramePeakMaxFrame(), RCache.Vertex.vk.Grows(),
		    RCache.Index.vk.FramePeak(), RCache.Index.vk.FramePeakMax(), RCache.Index.vk.FramePeakMaxFrame(), RCache.Index.vk.Grows());

		//	Top-by-bytes, 16 entries at most: an insertion sort on a stack copy
		//	is plenty. Coarse per-pass accounting only - ring bytes and CPU
		//	ticks per named scope, not a full profile.
		VK_RenderScope::PassCost sorted[VK_RenderScope::k_pass_table_size];
		const VK_RenderScope::PassCost* src = RenderScopeVK.PassCosts();
		u32 n = 0;
		for (u32 i = 0; i < VK_RenderScope::k_pass_table_size; ++i)
			if (src[i].name)
				sorted[n++] = src[i];
		for (u32 i = 1; i < n; ++i)
		{
			VK_RenderScope::PassCost key = sorted[i];
			u32 j = i;
			while (j > 0 && sorted[j - 1].ring_bytes < key.ring_bytes)
			{
				sorted[j] = sorted[j - 1];
				--j;
			}
			sorted[j] = key;
		}
		//	The pass table is only fed while RenderDebug::Enabled() (VK_RenderScope
		//	skips its QPC pair and the name lookup otherwise), so without -dxdebug
		//	it is empty by design: say so instead of printing nothing.
		if (!RenderDebug::Enabled())
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			    "VK pass cost: requires -dxdebug");
		for (u32 i = 0; i < n; ++i)
		{
			const double ms = 1000.0 * double(sorted[i].cpu_ticks) / double(CPU::qpc_freq ? CPU::qpc_freq : 1);
			//	Entry cursor (last/max) says where in the ring slice this pass
			//	started - "expensive" (ring_bytes) and "ran late in a full
			//	slice" (entry cursor) are different faults. budget_breaks and
			//	allowance_last stay zero until a producer feeds NoteBudgetDrop
			//	real values.
			//
			//	GPU figure appended to the same line so a pass's CPU and GPU
			//	cost read side by side rather than from two tables. It is a
			//	FIRST-SCOPE-PER-FRAME sample, not a total: gpu_begin_written is
			//	a per-slot bit, one per phase index, cleared once at BeginFrame,
			//	so a phase that opens its named scope more than once a frame
			//	("smap begin" across cascades, "spot smap begin" per light) only
			//	gets a timestamp pair from its first open that frame and
			//	gpu_samples undercounts opens by every extra open. Labelled
			//	gpu1st and printed beside opens so the coverage ratio is visible
			//	in the line instead of being read as a total. A pass with
			//	gpu_samples == 0 (timestamps unsupported, no completed
			//	begin/end pair, or every attempt hit VK_NOT_READY or the sanity
			//	ceiling) prints "n/a", never 0.00: an absent phase must be
			//	invisible, not a false zero.
			char gpu_part[48];
			if (sorted[i].gpu_samples)
				xr_sprintf(gpu_part, sizeof(gpu_part), "%.3f ms gpu1st", sorted[i].gpu_ms_total);
			else
				xr_sprintf(gpu_part, sizeof(gpu_part), "gpu n/a");
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				"VK pass cost: %s | %llu KB ring, %u opens (%u gpu1st), %.2f ms cpu total, "
			    "entry %llu/%llu KB last/max, %u budget breaks (allowance %llu KB), %s",
			    sorted[i].name, sorted[i].ring_bytes / 1024, sorted[i].opens, sorted[i].gpu_samples, ms,
			    sorted[i].entry_cursor_last / 1024, sorted[i].entry_cursor_max / 1024,
			    sorted[i].budget_breaks, sorted[i].allowance_last / 1024, gpu_part);
		}
	}

	r5_report_validation(full_census);
}

// ---------------------------------------------------------------------------
// vk_stats: fixed one-second performance window over existing
// draw/geometry/frame-edge/pipeline/ring/PassCost counters, independent of
// r5_report_sentinels above (that one is the -dxdebug heartbeat; this one is a
// window with an immutable published snapshot). Every symbol below is
// static/anonymous-namespace - vkDraw.h's r5_vk_stats_* functions are the
// entire public surface.
//
// Ownership: the render thread - r5_vk_stats_end_frame, called once from
// CRenderDeviceRenderR5::End() - is the sole reader of every live counter
// here and the sole owner of s_baseline/s_window. Every other function only
// ever touches s_published behind s_snapshot_guard, or one of the two
// atomic control flags. Publication takes s_snapshot_guard
// only for the POD copy - no formatting and no live-counter reads happen
// under it.
// ---------------------------------------------------------------------------
namespace
{

// Tri-state instead of a bare valid/invalid BOOL: `dump`/periodic output
// must tell "never had a window this run" (prints "VK stats: no completed
// window") apart from "a reset just invalidated the last one" (prints
// "VK stats: reset applied; no completed post-reset window") - both
// print different text even though neither has data to format.
enum class VK_StatsState : u8
{
	Empty,
	ResetPending,
	Ready,
};

// One PassCost row's window delta, POD, same shape as
// VK_RenderScope::PassCost minus entry_cursor_max: that field is a lifetime
// high-water mark, so it is excluded from the output rather than presented
// as a window maximum.
struct VK_StatsPassRow
{
	LPCSTR name = nullptr;
	u64 ring_bytes = 0;          // window delta
	u64 cpu_ticks = 0;           // window delta, QPC ticks
	u32 opens = 0;               // window delta
	u32 draws = 0;                // window delta - PassAttribution
	u64 verts = 0;                // window delta - PassAttribution
	u64 polys = 0;                // window delta - PassAttribution
	u64 entry_cursor_last = 0;   // last value, never subtracted
	u32 budget_breaks = 0;       // window delta
	VkDeviceSize allowance_last = 0; // last value, never subtracted
	double gpu_ms_total = 0.0;   // window delta
	u32 gpu_samples = 0;         // window delta
};

// Every windowed distribution whose accumulator lives outside this file
// (xrEngine's Device, VK_HW, the pipeline manager, the frame bracket in
// r5_stubs.cpp). Filled ONLY by VkStatsDrainExternal, which both window close
// (kept) and window prime (discarded) call, so all of these reset at exactly
// the points the secondary_tasks.wait() histogram does. Plain POD.
struct VK_StatsExternal
{
#if R5_ENGINE_DIAG
	SLog2UsSample sec_wait;           // Device.secondary_tasks.wait()
	SEngineFrameDiagSample engine;    // FrameMove, tail, per-task duration/lateness
	SEngineSplitSample engine_split;  // FrameMove broken into the engine's own CStatTimers (W6-E)
	SEngineClientsSample engine_clients; // time per seqFrame client inside FrameMove (W6-E)
	SEngineSectionsSample engine_sections; // time per section inside those clients (W6-F)
	SEngineCallbacksSample engine_callbacks; // time per engine-to-Lua callback name (W6-G)
#endif
	SLog2UsSample gpu_idle;           // GPU idle gap between frames; over_a/over_b = above 1 ms/4 ms
	u32 gpu_idle_skipped;
	SLog2UsSample frame_seqrender;    // frame bracket, see VK_FrameDistStats
	SLog2UsSample frame_engine_gap;
	SLog2UsSample frame_period;
	u32 lock_main_acquisitions;       // queue_guard
	u32 lock_main_contended;
	u32 lock_other_contended;
	u64 lock_site_wait_us[u32(EVkQueueSite::Count)];
	SLog2UsSample lock_main_wait;
	SLog2UsSample pso_main;           // in-frame pipeline builds on the main thread; over_a/over_b = above 2 ms/8 ms
	u32 pso_other;
};

// One immutable, fixed-size window. Copied whole under s_snapshot_guard by
// both periodic output and `vk_stats dump` - the guard covers only that POD
// copy, per the ownership note above.
struct VK_StatsSnapshot
{
	VK_StatsState state = VK_StatsState::Empty;

	// Snapshot point and cadence
	u32 first_frame = 0, last_frame = 0, frames = 0;
	u32 submitted_frames = 0, submit_failures = 0;
	u32 elapsed_ms = 0, published_at_ms = 0;

	// Per-window frame accumulation
	u64 calls = 0, verts = 0, polys = 0;
	u64 edge_wait_ticks = 0, edge_acquire_ticks = 0, edge_submit_ticks = 0, edge_present_ticks = 0;
	u32 edge_samples = 0, edge_sample_drops = 0;
	u64 edge_p50_ticks[4] = {}, edge_p95_ticks[4] = {}, edge_p99_ticks[4] = {}, edge_p100_ticks[4] = {};
	VK_StatsExternal ext = {}; // externally accumulated distributions, drained at window close
	VkDeviceSize ring_peak_bytes = 0; // max ConstantRingVK.frame_peak this window
	VkDeviceSize ring_slice_size = 0; // current, not windowed
	u32 dvb_peak_bytes = 0;           // max RCache.Vertex.vk.FramePeak()
	u32 dib_peak_indices = 0;         // max RCache.Index.vk.FramePeak()

	// Draw/backend monotonic deltas (VK_DrawStats)
	u32 draws = 0, draws_skipped = 0, dispatches = 0, dispatches_skipped = 0;
	u32 draws_no_scope = 0, draws_no_pipeline = 0, draws_bad_tess = 0;
	u32 pipeline_binds_skipped = 0, pipeline_lookups_skipped = 0, dynstate_skipped = 0, buffer_binds_skipped = 0;
	u32 descriptor_pushes = 0, descriptor_pushes_skipped = 0;
	u32 direct_writethrough = 0;
	u64 direct_bytes_saved = 0;
	u32 ui_flushes = 0, ui_empty_flushes = 0, ui_flushes_no_scope = 0;
	u32 scissor_clamped = 0;

	// HWVK-sourced window deltas. The sentinel line above prints
	// HWVK.hard_failures/vertex_input_gaps as whole-run totals - how many EVER;
	// these say how many THIS WINDOW, by the same monotonic-baseline-subtract
	// mechanism as every other delta in this struct, just sourced from VK_HW
	// instead of VK_DrawStats. Both belong here because both are silent-failure
	// counters that a reader has to localize to a timeframe.
	// hard_failure_first is deliberately NOT mirrored: it identifies the first
	// hard failure of the whole RUN, and a window has no standing to claim a
	// "first ever" identity for an event it may not have witnessed.
	u32 hard_failures = 0;
	u32 vertex_input_gaps = 0;

	// Set-0 allocated-set fallback (3.5C-3), window deltas from
	// VK_FrameLoop: sets allocated, pools created (first per layout/slot and
	// every grow), allocations that failed past growth (draw/dispatch dropped).
	// All zero while no shader exceeds maxPushDescriptors.
	u32 set0_allocs = 0, set0_pool_creates = 0, set0_alloc_failures = 0;

	// Pipeline manager deltas
	u32 pso_builds = 0, pso_hits = 0, pso_failures = 0;

	// Rings/streams deltas + current context
	u32 ring_overflows = 0, ring_spills = 0, ring_budget_drops = 0, ring_grows = 0;
	u32 dvb_grows = 0, dib_grows = 0;
	LPCSTR last_drop_pass = nullptr;

	// PassCost coverage + rows
	u32 pass_rows_claimed = 0;
	u64 pass_row_drops = 0;
	u32 pass_row_count = 0;
	VK_StatsPassRow pass_rows[VK_RenderScope::k_pass_table_size];

	// Whole-frame GPU span for this window (VK_HW::GpuTimestampFrame*).
	// Window DELTAS, computed at close from the cumulative HWVK counters
	// against the baseline, so the snapshot stays immutable and a read-only
	// `vk_stats dump` cannot drain them. frame_gpu_samples == 0 means no
	// pair completed in this window - the formatter prints "n/a", never a
	// zero, the same convention gpu1st and vma_available already use.
	//
	// RECORDED GPU WORK, not frame latency: the span excludes acquire wait,
	// present/compositor idle and inter-submit GPU time (vkHW.h documents the
	// scope in full). Unlike the per-pass gpu1st numbers it is not
	// first-open-only, so it is a true frame total - but `ms/frame` minus
	// this is not a stall figure.
	double frame_gpu_ms_total = 0.0;
	u32 frame_gpu_samples = 0;

	// Memory census. Populated once at window close from existing
	// registries/VMA queries below (VkStatsCloseWindow) - never on a
	// per-draw path, same invariant as everything else in this snapshot.
	// vma_available == FALSE means HWVK.vma_allocator was not ready yet -
	// the formatter prints "n/a", never a zero that would misread as an
	// actually-empty heap (same convention gpu_samples == 0 already uses).
	BOOL vma_available = FALSE;
	u64 vma_used_bytes = 0;         // sum of VmaBudget.usage across heaps
	u64 vma_total_bytes = 0;        // sum of VmaBudget.budget across heaps
	u32 texture_live = 0, texture_retired = 0, texture_candidates = 0, texture_steady_live = 0;
	u64 texture_bytes = 0;          // live resident-content attribution, includes candidates
	u64 texture_steady_bytes = 0, texture_retired_bytes = 0;
	u64 texture_candidate_bytes = 0; // temporary replacement-pool subset of live attribution
	// Per-format breakdown of the same live record set
	// (VK_TextureRegistry::StatsByFormat) - sums to texture_bytes and
	// texture_live exactly.
	u64 texture_format_bytes[VK_TextureRegistry::FormatBucketCount] = {};
	u32 texture_format_images[VK_TextureRegistry::FormatBucketCount] = {};
	u32 buffer_live = 0, buffer_retired = 0;
	u64 buffer_bytes = 0;           // live static-buffer attribution
	u64 buffer_retired_bytes = 0;   // timeline-retired static-buffer attribution
	u32 render_target_live = 0, retired_targets_pending = 0;
	u64 render_target_live_bytes = 0, retired_targets_bytes = 0;
	u64 staging_current_bytes = 0, staging_peak_bytes = 0;
	// Primary constant/DVB/DIB allocations are outside the static registry.
	// ConstantRing is exact from its exposed slice geometry; DStreams expose
	// no total allocation size without changing their foreign wrapper.
	VkDeviceSize constant_ring_primary_bytes = 0;
	BOOL dvb_primary_bytes_available = FALSE, dib_primary_bytes_available = FALSE;

	// Residency slow-tick telemetry. Queue/worker/status fields are close-time
	// snapshots; manual+auto action fields are monotonic deltas below.
	// residency_pending_worker_textures is the in-flight worker count, never a
	// total tracked/resident-texture census - see
	// VK_ResidencyTelemetry::pending_worker_textures for that contract.
	u32 residency_completion_count = 0, residency_worker_count = 0, residency_pending_worker_textures = 0;
	u64 residency_completion_bytes = 0, residency_worker_bytes = 0;
	u64 residency_requested_skip_sum = 0, residency_wanted_skip_sum = 0;
	u64 residency_resident_skip_sum = 0, residency_pending_skip_sum = 0;
	u32 residency_promotion_requests = 0, residency_demotion_requests = 0;
	u32 residency_promotion_publishes = 0, residency_demotion_publishes = 0;
	u32 residency_promotion_failures = 0, residency_demotion_failures = 0, residency_stale_discards = 0;

	// Automatic-controller scan/rank telemetry, monotonic window deltas - same
	// baseline-subtract mechanism as the action fields above. Scope labels:
	// "scanned"/"eligible"/"*_candidates" cover THIS window's cursor-resumed
	// batch coverage only, never a whole-corpus census - the controller keeps
	// none.
	u32 residency_auto_scanned = 0, residency_auto_eligible = 0;
	u32 residency_auto_demote_candidates = 0, residency_auto_promote_candidates = 0;
	u32 residency_auto_reject_ineligible = 0, residency_auto_reject_pending = 0;
	u32 residency_auto_reject_dwell = 0, residency_auto_reject_no_fit = 0;
	u32 residency_auto_emergency_evictions = 0; // cold Unload()s this window - last-resort headroom creation

	// Diagnostic gate state AT WINDOW CLOSE. Counter scope must be provably
	// comparable before two numbers are compared, and the validation layers tax
	// every vkCmd call by roughly an order of magnitude, so a -dxvalidate
	// window is not comparable with a clean one: two windows may only be
	// compared against each other when every field here matches. Read once per
	// window close, never per draw or per frame - same cadence as the rest of
	// this struct's non-accumulated fields.
	BOOL gate_dxdebug = FALSE;      // dxdebug
	BOOL gate_dxvalidate = FALSE;   // RenderDebug::ValidationEnabled() - validation layers
	BOOL gate_vkheapcheck = FALSE;  // Core.ParamsData.test(ECoreParams::vkheapcheck)
};

// Monotonic captures as of the current window's start; every window value is
// a delta against these. One PassCost baseline row per fixed table slot,
// matched to the live row by name rather than by index alone - xr_strcmp, not
// pointer identity, because the same literal text can live at different
// addresses across translation units. A row whose name is absent from the
// baseline, or does not match the current row, takes a zero baseline.
struct VK_StatsBaseline
{
	u32 draws = 0, draws_skipped = 0, dispatches = 0, dispatches_skipped = 0;
	u32 draws_no_scope = 0, draws_no_pipeline = 0, draws_bad_tess = 0;
	u32 pipeline_binds_skipped = 0, pipeline_lookups_skipped = 0, dynstate_skipped = 0, buffer_binds_skipped = 0;
	u32 descriptor_pushes = 0, descriptor_pushes_skipped = 0;
	u32 direct_writethrough = 0;
	u64 direct_bytes_saved = 0;
	u32 ui_flushes = 0, ui_empty_flushes = 0, ui_flushes_no_scope = 0;
	u32 scissor_clamped = 0;

	// Baselines for the HWVK-sourced window deltas above (VK_StatsSnapshot::
	// hard_failures/vertex_input_gaps) - same capture-at-window-start,
	// subtract-at-window-close mechanism as every other field in this
	// struct, just reading HWVK instead of VK_DrawStats/ConstantRingVK.
	u32 hard_failures = 0;
	u32 vertex_input_gaps = 0;
	u32 set0_allocs = 0, set0_pool_creates = 0, set0_alloc_failures = 0;
	double frame_gpu_ms_total = 0.0;
	u32 frame_gpu_samples = 0;

	u32 pso_builds = 0, pso_hits = 0, pso_failures = 0;

	u32 ring_overflows = 0, ring_spills = 0, ring_budget_drops = 0, ring_grows = 0;
	u32 dvb_grows = 0, dib_grows = 0;

	u64 pass_row_drops = 0;
	u32 residency_promotion_requests = 0, residency_demotion_requests = 0;
	u32 residency_promotion_publishes = 0, residency_demotion_publishes = 0;
	u32 residency_promotion_failures = 0, residency_demotion_failures = 0, residency_stale_discards = 0;
	u32 residency_auto_scanned = 0, residency_auto_eligible = 0;
	u32 residency_auto_demote_candidates = 0, residency_auto_promote_candidates = 0;
	u32 residency_auto_reject_ineligible = 0, residency_auto_reject_pending = 0;
	u32 residency_auto_reject_dwell = 0, residency_auto_reject_no_fit = 0;
	u32 residency_auto_emergency_evictions = 0;

	struct Row
	{
		LPCSTR name = nullptr;
		u64 ring_bytes = 0;
		u64 cpu_ticks = 0;
		u32 opens = 0;
		u32 draws = 0;
		u64 verts = 0;
		u64 polys = 0;
		u32 budget_breaks = 0;
		double gpu_ms_total = 0.0;
		u32 gpu_samples = 0;
	};
	Row pass_rows[VK_RenderScope::k_pass_table_size];
};

// Running sums/maxima for the currently-open window - one accumulation step
// per frame, from the render thread only.
// Fixed storage keeps the render path allocation-free. A full sample set is
// more useful than a lossy reservoir for a one-second window; overflow is
// surfaced rather than silently biasing percentiles.
enum { R5_VkStatsEdgeSampleCap = 256 };
struct VK_StatsWindow
{
	u32 first_frame = 0, last_frame = 0, frames = 0;
	u32 submitted_frames = 0, submit_failures = 0;
	u32 window_start_ms = 0;
	u64 calls = 0, verts = 0, polys = 0;
	u64 edge_wait_ticks = 0, edge_acquire_ticks = 0, edge_submit_ticks = 0, edge_present_ticks = 0;
	u32 edge_samples = 0, edge_sample_drops = 0;
	u64 edge_wait_samples[R5_VkStatsEdgeSampleCap] = {};
	u64 edge_acquire_samples[R5_VkStatsEdgeSampleCap] = {};
	u64 edge_submit_samples[R5_VkStatsEdgeSampleCap] = {};
	u64 edge_present_samples[R5_VkStatsEdgeSampleCap] = {};
	VkDeviceSize ring_peak_bytes = 0;
	u32 dvb_peak_bytes = 0, dib_peak_indices = 0;
};

xrCriticalSection s_snapshot_guard;
VK_StatsSnapshot s_published;
std::atomic<bool> s_periodic_enabled{false};
std::atomic<bool> s_reset_requested{false};

// Render-thread-only; touched exclusively from r5_vk_stats_end_frame and the
// static helpers it calls, per the ownership contract above.
bool s_have_baseline = false;
VK_StatsBaseline s_baseline;
VK_StatsWindow s_window;

// vk_stats owns exactly one frame counter, independent of FrameLoopVK's
// R5_FRAMES_IN_FLIGHT-cycling frame_index and of r5_stubs.cpp's own
// heartbeat counter - "first_frame"/"last_frame" name THIS collector's
// frame ordinal, so a window's range means something on its own.
u32 s_frame_ordinal = 0;

// One-shot per-image texture census dump detector state (VkStatsFormat's
// "VK textures:" block below fires TexturesVK.DumpByFormat through this) -
// file-scope, not function-local, so it persists for the process lifetime
// exactly once regardless of how many VK_StatsSnapshot windows publish.
// Touched only from VkStatsFormat, itself only ever called from
// r5_vk_stats_report on the render thread, so no separate guard is needed -
// same single-writer contract as s_frame_ordinal above.
u32 s_texture_dump_periodic_windows = 0;
u64 s_texture_dump_last_bytes[VK_TextureRegistry::FormatBucketCount] = {};
u32 s_texture_dump_last_images[VK_TextureRegistry::FormatBucketCount] = {};
u32 s_texture_dump_stable_windows = 0;
BOOL s_texture_dump_fired = FALSE;

// One-shot-per-settled-population RT census dump detector state (mirrors
// the texture dump state immediately above, VkStatsFormat's "VK RT census"
// block below fires RenderTargetsVK.DumpTargets() through this) - file-
// scope, touched only from VkStatsFormat on the render thread, same
// single-writer contract.
//
// UNLIKE the texture dump, this is NOT a pure one-shot: s_rt_dump_fired can
// go back to FALSE and re-arm. Render targets are created at load AND on
// resize - ensure_spot_smap_size/ensure_point_smap_size (r5_rendertarget.cpp)
// lazily create a new shadow-bucket target the FIRST time a light asks for
// a size this run has not seen yet, which can happen minutes into a
// session, long after any load-time settle window already closed and fired
// a dump. A pure one-shot would systematically miss every bucket created
// after that point - exactly the lazily-created spot/point buckets this
// dump exists to attribute. s_rt_dump_fired_generation remembers
// RenderTargetsVK.CreationGeneration() at the moment a dump fired; VkStatsFormat
// compares it against the CURRENT generation each periodic window and, on a
// mismatch, clears s_rt_dump_fired and resets the floor/stability counters
// so the settle logic runs again against the population that now includes
// the new target(s) - see that call site for the full re-arm sequence.
u32 s_rt_dump_periodic_windows = 0;
u32 s_rt_dump_last_live = 0;
u64 s_rt_dump_last_bytes = 0;
u32 s_rt_dump_stable_windows = 0;
BOOL s_rt_dump_fired = FALSE;
u32 s_rt_dump_fired_generation = 0;

// Shared one-shot-dump settle/ceiling CONSTANTS and DECISION STEP - the
// texture census trigger below was built first against a session where the
// only hash-matched capture ran its full 264 published PERIODIC windows
// (~340 s) with the logged population (8113 images, 10663 MB) STILL
// changing at the end; a stability-only trigger provably would not have
// fired on that session, and a floor set to that same observed count would
// not have either. So: a small floor keeps a dump off a still-empty
// population at load start, a run of this many consecutive IDENTICAL
// periodic windows is the genuine "loading settled" signal, and a hard
// ceiling guarantees the dump ALWAYS lands in a long enough session even if
// churn never quiets.
//
// Both the texture and RT census triggers in VkStatsFormat below key off
// this SAME constant set and call this SAME decision function - a render
// target census that reused only the texture dump's SHAPE while keeping its
// own private copy of the floor/stable/ceiling numbers would still be a
// second mechanism, just a parallel one with identical values; sharing the
// function and the constants is what makes a future retune apply to both
// dumps at once instead of silently drifting them apart.
enum
{
	k_dump_min_windows = 30,     // floor: keeps a dump off a still-empty population
	k_dump_stable_windows = 8,   // consecutive identical PERIODIC windows = settled
	k_dump_force_windows = 240,  // ceiling: emit even if churn never quiets
	k_dump_pending_every = 60,   // pending-state cadence, so this is never silent
};

enum class EVkDumpDecision { Pending, Settled, Forced };

// One settle/ceiling step. `identical` is the CALLER's own per-window
// population-unchanged test (texture: per-bucket image counts AND byte
// totals - residency's DemoteMips/promote swap one VkImage record for
// another 1:1, so the live count can plateau while bytes drift, which is
// why byte totals are compared too; RT: live target count AND live target
// bytes, same reasoning). Advances `periodic_windows`/`stable_windows` in
// place and returns which of the three states this window landed in - the
// caller decides what "settled"/"forced" MEANS (which registry to dump,
// what generation to remember), this function only decides WHEN, and it
// decides it identically for both callers.
static EVkDumpDecision VkDumpSettleStep(bool identical, u32& periodic_windows, u32& stable_windows)
{
	++periodic_windows;
	stable_windows = identical ? stable_windows + 1 : 0;
	if (periodic_windows >= u32(k_dump_min_windows) && stable_windows >= u32(k_dump_stable_windows))
		return EVkDumpDecision::Settled;
	if (periodic_windows >= u32(k_dump_force_windows))
		return EVkDumpDecision::Forced;
	return EVkDumpDecision::Pending;
}

// Unsigned-safe delta: a producer counter below its baseline means the
// renderer or device was recreated, so the current value IS the delta and the
// baseline rebases. Unsigned underflow must never manufacture a false spike.
inline u32 VkStatsDeltaU32(u32 current, u32 baseline) { return (current >= baseline) ? (current - baseline) : current; }
inline u64 VkStatsDeltaU64(u64 current, u64 baseline) { return (current >= baseline) ? (current - baseline) : current; }
inline double VkStatsDeltaF64(double current, double baseline) { return (current >= baseline) ? (current - baseline) : current; }

void VkStatsCaptureBaseline(VK_StatsBaseline& b)
{
	const VK_DrawStats& d = DrawStatsVK;
	b.draws = d.draws; b.draws_skipped = d.draws_skipped;
	b.dispatches = d.dispatches; b.dispatches_skipped = d.dispatches_skipped;
	b.draws_no_scope = d.draws_no_scope; b.draws_no_pipeline = d.draws_no_pipeline; b.draws_bad_tess = d.draws_bad_tess;
	b.pipeline_binds_skipped = d.pipeline_binds_skipped;
	b.pipeline_lookups_skipped = d.pipeline_lookups_skipped;
	b.dynstate_skipped = d.dynstate_skipped;
	b.buffer_binds_skipped = d.buffer_binds_skipped;
	b.descriptor_pushes = d.descriptor_pushes;
	b.descriptor_pushes_skipped = d.descriptor_pushes_skipped;
	b.direct_writethrough = d.direct_writethrough;
	b.direct_bytes_saved = d.direct_bytes_saved;
	b.ui_flushes = d.ui_flushes; b.ui_empty_flushes = d.ui_empty_flushes; b.ui_flushes_no_scope = d.ui_flushes_no_scope;
	b.scissor_clamped = d.scissor_clamped;

	b.hard_failures = HWVK.hard_failures;
	b.vertex_input_gaps = HWVK.vertex_input_gaps;
	b.set0_allocs = FrameLoopVK.set0_allocs;
	b.set0_pool_creates = FrameLoopVK.set0_pool_creates;
	b.set0_alloc_failures = FrameLoopVK.set0_alloc_failures;
	b.frame_gpu_ms_total = HWVK.frame_gpu_ms_total;
	b.frame_gpu_samples = HWVK.frame_gpu_samples;

	PipelineManagerVK.GetStats(b.pso_builds, b.pso_hits, b.pso_failures);

	b.ring_overflows = ConstantRingVK.overflows_total;
	b.ring_spills = ConstantRingVK.spills_total;
	b.ring_budget_drops = ConstantRingVK.budget_drops_total;
	b.ring_grows = ConstantRingVK.grows;
	b.dvb_grows = RCache.Vertex.vk.Grows();
	b.dib_grows = RCache.Index.vk.Grows();

	b.pass_row_drops = RenderScopeVK.PassRowSaturations();
	VK_ResidencyTelemetry residency;
	r5_vk_residency_telemetry(residency);
	b.residency_promotion_requests = residency.promotion_requests;
	b.residency_demotion_requests = residency.demotion_requests;
	b.residency_promotion_publishes = residency.promotion_publishes;
	b.residency_demotion_publishes = residency.demotion_publishes;
	b.residency_promotion_failures = residency.promotion_failures;
	b.residency_demotion_failures = residency.demotion_failures;
	b.residency_stale_discards = residency.stale_discards;
	b.residency_auto_scanned = residency.auto_scanned;
	b.residency_auto_eligible = residency.auto_eligible;
	b.residency_auto_demote_candidates = residency.auto_demote_candidates;
	b.residency_auto_promote_candidates = residency.auto_promote_candidates;
	b.residency_auto_reject_ineligible = residency.auto_reject_ineligible;
	b.residency_auto_reject_pending = residency.auto_reject_pending;
	b.residency_auto_reject_dwell = residency.auto_reject_dwell;
	b.residency_auto_reject_no_fit = residency.auto_reject_no_fit;
	b.residency_auto_emergency_evictions = residency.auto_emergency_evictions;

	const VK_RenderScope::PassCost* rows = RenderScopeVK.PassCosts();
	for (u32 i = 0; i < VK_RenderScope::k_pass_table_size; ++i)
	{
		b.pass_rows[i].name = rows[i].name;
		b.pass_rows[i].ring_bytes = rows[i].ring_bytes;
		b.pass_rows[i].cpu_ticks = rows[i].cpu_ticks;
		b.pass_rows[i].opens = rows[i].opens;
		b.pass_rows[i].draws = rows[i].draws;
		b.pass_rows[i].verts = rows[i].verts;
		b.pass_rows[i].polys = rows[i].polys;
		b.pass_rows[i].budget_breaks = rows[i].budget_breaks;
		b.pass_rows[i].gpu_ms_total = rows[i].gpu_ms_total;
		b.pass_rows[i].gpu_samples = rows[i].gpu_samples;
	}
}

void VkStatsDrainExternal(VK_StatsExternal& out);

// Starts a fresh window at `frame_id`/`now_ms` with no accumulation yet -
// used both for the very first observed frame and for the first frame
// after a consumed reset. Neither of those frames is included in a partial
// boot window: they only establish baselines.
void VkStatsPrimeWindow(u32 frame_id, u32 now_ms)
{
	VkStatsCaptureBaseline(s_baseline);
	s_window = VK_StatsWindow{};
	{
		// Device-side wait histogram (and every other VK_StatsExternal
		// distribution) is drained, not baselined: discard whatever
		// accumulated outside a window (cold start, consumed reset) so the next
		// close reports only frames of its own window.
		VK_StatsExternal discard;
		VkStatsDrainExternal(discard);
	}
	s_window.first_frame = frame_id;
	s_window.last_frame = frame_id;
	s_window.window_start_ms = now_ms;
}

void VkStatsAccumulateFrame(u32 frame_id, BOOL submitted)
{
	s_window.last_frame = frame_id;
	++s_window.frames;
	if (submitted)
		++s_window.submitted_frames;
	else
		++s_window.submit_failures;

	// Accumulate before the next RCache.stat reset: CBackend::Begin() resets
	// stat.{calls,verts,polys} for the NEXT frame and this runs at the tail of
	// End() for the CURRENT one, so the values are still this frame's.
	s_window.calls += RCache.stat.calls;
	s_window.verts += RCache.stat.verts;
	s_window.polys += RCache.stat.polys;

	// FrameLoopVK's edge timings are overwritten each frame, never accumulated,
	// so summing them here is what gives vk_stats its own window total,
	// independent of the heartbeat's gpu_wait_ms/gpu_wait_frames.
	s_window.edge_wait_ticks += FrameLoopVK.edge_wait;
	s_window.edge_acquire_ticks += FrameLoopVK.edge_acquire;
	s_window.edge_submit_ticks += FrameLoopVK.edge_submit;
	s_window.edge_present_ticks += FrameLoopVK.edge_present;
	if (s_window.edge_samples < R5_VkStatsEdgeSampleCap)
	{
		const u32 sample = s_window.edge_samples++;
		s_window.edge_wait_samples[sample] = FrameLoopVK.edge_wait;
		s_window.edge_acquire_samples[sample] = FrameLoopVK.edge_acquire;
		s_window.edge_submit_samples[sample] = FrameLoopVK.edge_submit;
		s_window.edge_present_samples[sample] = FrameLoopVK.edge_present;
	}
	else
		++s_window.edge_sample_drops;

	if (ConstantRingVK.frame_peak > s_window.ring_peak_bytes)
		s_window.ring_peak_bytes = ConstantRingVK.frame_peak;
	const u32 dvb_peak = RCache.Vertex.vk.FramePeak();
	if (dvb_peak > s_window.dvb_peak_bytes)
		s_window.dvb_peak_bytes = dvb_peak;
	const u32 dib_peak = RCache.Index.vk.FramePeak();
	if (dib_peak > s_window.dib_peak_indices)
		s_window.dib_peak_indices = dib_peak;
}

void VkStatsEdgePercentiles(const u64* values, u32 count, u64& p50, u64& p95, u64& p99, u64& p100)
{
	p50 = p95 = p99 = p100 = 0;
	if (!count)
		return;
	u64 sorted[R5_VkStatsEdgeSampleCap];
	for (u32 i = 0; i < count; ++i)
		sorted[i] = values[i];
	for (u32 i = 1; i < count; ++i)
	{
		u64 key = sorted[i];
		u32 j = i;
		while (j && sorted[j - 1] > key)
		{
			sorted[j] = sorted[j - 1];
			--j;
		}
		sorted[j] = key;
	}
	auto rank = [count](u32 percent) { return ((count * percent + 99) / 100) - 1; };
	p50 = sorted[rank(50)];
	p95 = sorted[rank(95)];
	p99 = sorted[rank(99)];
	p100 = sorted[count - 1];
}

// Percentile of a SLog2UsStats log2 histogram, in ms. Reports the
// UPPER BOUND of the bucket holding the rank (bucket k = [2^(k-1), 2^k) us, so
// the bound is 2^k us; bucket 0 -> 1 us), clamped to the exact window max so
// the open-ended last bucket and coarse bounds never exceed what was observed.
double VkStatsWaitPercentileMs(const SLog2UsSample& w, u32 percent)
{
	if (!w.count)
		return 0.0;
	const u64 rank = (u64(w.count) * percent + 99) / 100; // 1-based, ceil
	u64 cum = 0;
	for (u32 k = 0; k < SLog2UsSample::BUCKETS; ++k)
	{
		cum += w.hist[k];
		if (cum >= rank)
		{
			u64 upper_us = (k + 1 < SLog2UsSample::BUCKETS) ? (1ull << k) : u64(w.max_us);
			if (upper_us > w.max_us)
				upper_us = w.max_us;
			return double(upper_us) / 1000.0;
		}
	}
	return double(w.max_us) / 1000.0;
}

// " mean= p50= p95= p99= max=" (ms, 3 decimals) for the new 'VK ' distribution
// lines, or "" for an empty histogram so a window with n=0 prints n=0 alone.
// Caller supplies the "n=%u" part (some lines put another field after it).
void VkStatsHistFields(char (&out)[128], const SLog2UsSample& h)
{
	if (!h.count)
	{
		out[0] = '\0';
		return;
	}
	xr_sprintf(out, sizeof(out), " mean=%.3f p50=%.3f p95=%.3f p99=%.3f max=%.3f",
	           double(h.total_us) / 1000.0 / double(h.count),
	           VkStatsWaitPercentileMs(h, 50), VkStatsWaitPercentileMs(h, 95), VkStatsWaitPercentileMs(h, 99),
	           double(h.max_us) / 1000.0);
}

// Drains every accumulator outside this file into `out` and resets it: one
// call per window close (kept) and per prime (discarded). Render thread only,
// like everything else here; the accumulators themselves are atomic because
// their writers are not.
void VkStatsDrainExternal(VK_StatsExternal& out)
{
#if R5_ENGINE_DIAG
	Device.secondary_wait_stats.SnapshotAndReset(out.sec_wait);
	Device.frame_diag.SnapshotAndReset(out.engine);
	EngineSplitSnapshotAndReset(out.engine_split);
	EngineClientsSnapshotAndReset(out.engine_clients);
	EngineSectionsSnapshotAndReset(out.engine_sections);
	EngineCallbacksSnapshotAndReset(out.engine_callbacks);
#endif

	HWVK.gpu_idle_stats.SnapshotAndReset(out.gpu_idle);
	out.gpu_idle_skipped = HWVK.gpu_idle_skipped.exchange(0, std::memory_order_relaxed);

	FrameDistVK.seqrender.SnapshotAndReset(out.frame_seqrender);
	FrameDistVK.engine_gap.SnapshotAndReset(out.frame_engine_gap);
	FrameDistVK.period.SnapshotAndReset(out.frame_period);

	VK_QueueLockStats& ql = HWVK.queue_lock_stats;
	out.lock_main_acquisitions = ql.main_acquisitions.exchange(0, std::memory_order_relaxed);
	out.lock_main_contended = ql.main_contended.exchange(0, std::memory_order_relaxed);
	out.lock_other_contended = ql.other_contended.exchange(0, std::memory_order_relaxed);
	for (u32 i = 0; i < u32(EVkQueueSite::Count); ++i)
		out.lock_site_wait_us[i] = ql.site_wait_us[i].exchange(0, std::memory_order_relaxed);
	ql.main_wait.SnapshotAndReset(out.lock_main_wait);

	PipelineManagerVK.build_main_stats.SnapshotAndReset(out.pso_main);
	out.pso_other = PipelineManagerVK.build_other_count.exchange(0, std::memory_order_relaxed);
}

void VkStatsCloseWindow(VK_StatsSnapshot& snap, u32 now_ms)
{
	const VK_DrawStats& d = DrawStatsVK;
	snap.state = VK_StatsState::Ready;
	snap.first_frame = s_window.first_frame;
	snap.last_frame = s_window.last_frame;
	snap.frames = s_window.frames;
	snap.submitted_frames = s_window.submitted_frames;
	snap.submit_failures = s_window.submit_failures;
	snap.elapsed_ms = now_ms - s_window.window_start_ms; // unsigned, wraparound-safe
	snap.published_at_ms = now_ms;

	// Gate state as of THIS window's close, read once here and never on the
	// per-frame path VkStatsAccumulateFrame runs: a probe must not perturb what
	// it measures. The once-per-process log header records the same gates, but
	// only this copy travels with a snapshot.
	snap.gate_dxdebug = RenderDebug::Enabled();
	snap.gate_dxvalidate = RenderDebug::ValidationEnabled() ? TRUE : FALSE;
	snap.gate_vkheapcheck = Core.ParamsData.test(ECoreParams::vkheapcheck) ? TRUE : FALSE;

	snap.calls = s_window.calls;
	snap.verts = s_window.verts;
	snap.polys = s_window.polys;
	snap.edge_wait_ticks = s_window.edge_wait_ticks;
	snap.edge_acquire_ticks = s_window.edge_acquire_ticks;
	snap.edge_submit_ticks = s_window.edge_submit_ticks;
	snap.edge_present_ticks = s_window.edge_present_ticks;
	snap.edge_samples = s_window.edge_samples;
	snap.edge_sample_drops = s_window.edge_sample_drops;
	VkStatsEdgePercentiles(s_window.edge_wait_samples, s_window.edge_samples, snap.edge_p50_ticks[0], snap.edge_p95_ticks[0], snap.edge_p99_ticks[0], snap.edge_p100_ticks[0]);
	VkStatsEdgePercentiles(s_window.edge_acquire_samples, s_window.edge_samples, snap.edge_p50_ticks[1], snap.edge_p95_ticks[1], snap.edge_p99_ticks[1], snap.edge_p100_ticks[1]);
	VkStatsEdgePercentiles(s_window.edge_submit_samples, s_window.edge_samples, snap.edge_p50_ticks[2], snap.edge_p95_ticks[2], snap.edge_p99_ticks[2], snap.edge_p100_ticks[2]);
	VkStatsEdgePercentiles(s_window.edge_present_samples, s_window.edge_samples, snap.edge_p50_ticks[3], snap.edge_p95_ticks[3], snap.edge_p99_ticks[3], snap.edge_p100_ticks[3]);
	VkStatsDrainExternal(snap.ext);
	snap.ring_peak_bytes = s_window.ring_peak_bytes;
	snap.ring_slice_size = ConstantRingVK.slice_size;
	snap.dvb_peak_bytes = s_window.dvb_peak_bytes;
	snap.dib_peak_indices = s_window.dib_peak_indices;

	snap.draws = VkStatsDeltaU32(d.draws, s_baseline.draws);
	snap.draws_skipped = VkStatsDeltaU32(d.draws_skipped, s_baseline.draws_skipped);
	snap.dispatches = VkStatsDeltaU32(d.dispatches, s_baseline.dispatches);
	snap.dispatches_skipped = VkStatsDeltaU32(d.dispatches_skipped, s_baseline.dispatches_skipped);
	snap.draws_no_scope = VkStatsDeltaU32(d.draws_no_scope, s_baseline.draws_no_scope);
	snap.draws_no_pipeline = VkStatsDeltaU32(d.draws_no_pipeline, s_baseline.draws_no_pipeline);
	snap.draws_bad_tess = VkStatsDeltaU32(d.draws_bad_tess, s_baseline.draws_bad_tess);
	snap.pipeline_binds_skipped = VkStatsDeltaU32(d.pipeline_binds_skipped, s_baseline.pipeline_binds_skipped);
	snap.pipeline_lookups_skipped = VkStatsDeltaU32(d.pipeline_lookups_skipped, s_baseline.pipeline_lookups_skipped);
	snap.dynstate_skipped = VkStatsDeltaU32(d.dynstate_skipped, s_baseline.dynstate_skipped);
	snap.buffer_binds_skipped = VkStatsDeltaU32(d.buffer_binds_skipped, s_baseline.buffer_binds_skipped);
	snap.descriptor_pushes = VkStatsDeltaU32(d.descriptor_pushes, s_baseline.descriptor_pushes);
	snap.descriptor_pushes_skipped = VkStatsDeltaU32(d.descriptor_pushes_skipped, s_baseline.descriptor_pushes_skipped);
	snap.direct_writethrough = VkStatsDeltaU32(d.direct_writethrough, s_baseline.direct_writethrough);
	snap.direct_bytes_saved = VkStatsDeltaU64(d.direct_bytes_saved, s_baseline.direct_bytes_saved);
	snap.ui_flushes = VkStatsDeltaU32(d.ui_flushes, s_baseline.ui_flushes);
	snap.ui_empty_flushes = VkStatsDeltaU32(d.ui_empty_flushes, s_baseline.ui_empty_flushes);
	snap.ui_flushes_no_scope = VkStatsDeltaU32(d.ui_flushes_no_scope, s_baseline.ui_flushes_no_scope);
	snap.scissor_clamped = VkStatsDeltaU32(d.scissor_clamped, s_baseline.scissor_clamped);

	snap.hard_failures = VkStatsDeltaU32(HWVK.hard_failures, s_baseline.hard_failures);
	snap.vertex_input_gaps = VkStatsDeltaU32(HWVK.vertex_input_gaps, s_baseline.vertex_input_gaps);
	snap.set0_allocs = VkStatsDeltaU32(FrameLoopVK.set0_allocs, s_baseline.set0_allocs);
	snap.set0_pool_creates = VkStatsDeltaU32(FrameLoopVK.set0_pool_creates, s_baseline.set0_pool_creates);
	snap.set0_alloc_failures = VkStatsDeltaU32(FrameLoopVK.set0_alloc_failures, s_baseline.set0_alloc_failures);
	//	Cumulative-minus-baseline, same mechanism as every other delta here.
	//	The counters are monotonic in VK_HW, so the formatter never mutates
	//	them and a read-only dump cannot consume another window's samples.
	snap.frame_gpu_samples = VkStatsDeltaU32(HWVK.frame_gpu_samples, s_baseline.frame_gpu_samples);
	snap.frame_gpu_ms_total = HWVK.frame_gpu_ms_total - s_baseline.frame_gpu_ms_total;
	if (snap.frame_gpu_ms_total < 0.0)
		snap.frame_gpu_ms_total = 0.0;

	u32 builds, hits, failures;
	PipelineManagerVK.GetStats(builds, hits, failures);
	snap.pso_builds = VkStatsDeltaU32(builds, s_baseline.pso_builds);
	snap.pso_hits = VkStatsDeltaU32(hits, s_baseline.pso_hits);
	snap.pso_failures = VkStatsDeltaU32(failures, s_baseline.pso_failures);

	snap.ring_overflows = VkStatsDeltaU32(ConstantRingVK.overflows_total, s_baseline.ring_overflows);
	snap.ring_spills = VkStatsDeltaU32(ConstantRingVK.spills_total, s_baseline.ring_spills);
	snap.ring_budget_drops = VkStatsDeltaU32(ConstantRingVK.budget_drops_total, s_baseline.ring_budget_drops);
	snap.ring_grows = VkStatsDeltaU32(ConstantRingVK.grows, s_baseline.ring_grows);
	snap.dvb_grows = VkStatsDeltaU32(RCache.Vertex.vk.Grows(), s_baseline.dvb_grows);
	snap.dib_grows = VkStatsDeltaU32(RCache.Index.vk.Grows(), s_baseline.dib_grows);
	snap.last_drop_pass = ConstantRingVK.last_drop_pass;

	snap.pass_rows_claimed = RenderScopeVK.PassRowsClaimed();
	snap.pass_row_drops = VkStatsDeltaU64(RenderScopeVK.PassRowSaturations(), s_baseline.pass_row_drops);

	const VK_RenderScope::PassCost* rows = RenderScopeVK.PassCosts();
	u32 n = 0;
	for (u32 i = 0; i < VK_RenderScope::k_pass_table_size; ++i)
	{
		if (!rows[i].name)
			continue;
		const VK_StatsBaseline::Row& base = s_baseline.pass_rows[i];
		const bool have_base = base.name && (0 == xr_strcmp(base.name, rows[i].name));
		VK_StatsPassRow& out = snap.pass_rows[n++];
		out.name = rows[i].name;
		out.ring_bytes = have_base ? VkStatsDeltaU64(rows[i].ring_bytes, base.ring_bytes) : rows[i].ring_bytes;
		out.cpu_ticks = have_base ? VkStatsDeltaU64(rows[i].cpu_ticks, base.cpu_ticks) : rows[i].cpu_ticks;
		out.opens = have_base ? VkStatsDeltaU32(rows[i].opens, base.opens) : rows[i].opens;
		out.draws = have_base ? VkStatsDeltaU32(rows[i].draws, base.draws) : rows[i].draws;
		out.verts = have_base ? VkStatsDeltaU64(rows[i].verts, base.verts) : rows[i].verts;
		out.polys = have_base ? VkStatsDeltaU64(rows[i].polys, base.polys) : rows[i].polys;
		out.budget_breaks = have_base ? VkStatsDeltaU32(rows[i].budget_breaks, base.budget_breaks) : rows[i].budget_breaks;
		out.entry_cursor_last = rows[i].entry_cursor_last; // last-value, never subtracted
		out.allowance_last = rows[i].allowance_last;       // last-value, never subtracted
		out.gpu_ms_total = have_base ? VkStatsDeltaF64(rows[i].gpu_ms_total, base.gpu_ms_total) : rows[i].gpu_ms_total;
		out.gpu_samples = have_base ? VkStatsDeltaU32(rows[i].gpu_samples, base.gpu_samples) : rows[i].gpu_samples;
	}
	snap.pass_row_count = n;

	// Memory census: once per window close, same cadence as everything else
	// above - never on a per-draw path.
	// vmaGetHeapBudgets is documented "fast to calculate" (vk_mem_alloc.h);
	// TexturesVK.Stats/HWVK.StaticBufferStats walk their live registries,
	// same cost class as the existing on-failure "VK budget:" dump
	// (vkBufferUtils.cpp) this reuses verbatim, just moved onto a
	// once-a-second cadence instead of an alloc-failure one-shot.
	if (VK_NULL_HANDLE != HWVK.vma_allocator)
	{
		VkPhysicalDeviceMemoryProperties props{};
		vkGetPhysicalDeviceMemoryProperties(HWVK.physical_device, &props);
		VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
		vmaGetHeapBudgets(HWVK.vma_allocator, budgets);
		u64 used = 0, total = 0;
		for (u32 h = 0; h < props.memoryHeapCount; ++h)
		{
			used += budgets[h].usage;
			total += budgets[h].budget;
		}
		snap.vma_available = TRUE;
		snap.vma_used_bytes = used;
		snap.vma_total_bytes = total;
	}
	else
	{
		// Not yet created (should not happen once vk_stats is collecting -
		// vma_allocator is created at device bring-up, before any frame
		// runs) - "n/a", never a false zero.
		snap.vma_available = FALSE;
		snap.vma_used_bytes = 0;
		snap.vma_total_bytes = 0;
	}

	TexturesVK.Stats(snap.texture_live, snap.texture_retired, snap.texture_bytes);
	snap.texture_retired_bytes = TexturesVK.RetiredBytes();
	TexturesVK.CandidateStats(snap.texture_candidates, snap.texture_candidate_bytes);
	snap.texture_steady_live = snap.texture_live - snap.texture_candidates;
	snap.texture_steady_bytes = snap.texture_bytes - snap.texture_candidate_bytes;
	TexturesVK.StatsByFormat(snap.texture_format_bytes, snap.texture_format_images);
	HWVK.StaticBufferStats(snap.buffer_live, snap.buffer_retired, snap.buffer_bytes);
	snap.buffer_retired_bytes = HWVK.StaticBufferRetiredBytes();
	RenderTargetsVK.Stats(snap.render_target_live, snap.render_target_live_bytes,
		snap.retired_targets_pending, snap.retired_targets_bytes);
	snap.staging_current_bytes = HWVK.StagingCurrentBytes();
	snap.staging_peak_bytes = HWVK.StagingPeakBytes();
	snap.constant_ring_primary_bytes = ConstantRingVK.slice_size * R5_FRAMES_IN_FLIGHT;
	VK_ResidencyTelemetry residency;
	r5_vk_residency_telemetry(residency);
	snap.residency_completion_count = residency.completion_count;
	snap.residency_completion_bytes = residency.completion_bytes;
	snap.residency_worker_count = residency.worker_count;
	snap.residency_worker_bytes = residency.worker_bytes;
	snap.residency_pending_worker_textures = residency.pending_worker_textures;
	snap.residency_requested_skip_sum = residency.requested_skip_sum;
	snap.residency_wanted_skip_sum = residency.wanted_skip_sum;
	snap.residency_resident_skip_sum = residency.resident_skip_sum;
	snap.residency_pending_skip_sum = residency.pending_skip_sum;
	snap.residency_promotion_requests = VkStatsDeltaU32(residency.promotion_requests, s_baseline.residency_promotion_requests);
	snap.residency_demotion_requests = VkStatsDeltaU32(residency.demotion_requests, s_baseline.residency_demotion_requests);
	snap.residency_promotion_publishes = VkStatsDeltaU32(residency.promotion_publishes, s_baseline.residency_promotion_publishes);
	snap.residency_demotion_publishes = VkStatsDeltaU32(residency.demotion_publishes, s_baseline.residency_demotion_publishes);
	snap.residency_promotion_failures = VkStatsDeltaU32(residency.promotion_failures, s_baseline.residency_promotion_failures);
	snap.residency_demotion_failures = VkStatsDeltaU32(residency.demotion_failures, s_baseline.residency_demotion_failures);
	snap.residency_stale_discards = VkStatsDeltaU32(residency.stale_discards, s_baseline.residency_stale_discards);
	snap.residency_auto_scanned = VkStatsDeltaU32(residency.auto_scanned, s_baseline.residency_auto_scanned);
	snap.residency_auto_eligible = VkStatsDeltaU32(residency.auto_eligible, s_baseline.residency_auto_eligible);
	snap.residency_auto_demote_candidates = VkStatsDeltaU32(residency.auto_demote_candidates, s_baseline.residency_auto_demote_candidates);
	snap.residency_auto_promote_candidates = VkStatsDeltaU32(residency.auto_promote_candidates, s_baseline.residency_auto_promote_candidates);
	snap.residency_auto_reject_ineligible = VkStatsDeltaU32(residency.auto_reject_ineligible, s_baseline.residency_auto_reject_ineligible);
	snap.residency_auto_reject_pending = VkStatsDeltaU32(residency.auto_reject_pending, s_baseline.residency_auto_reject_pending);
	snap.residency_auto_reject_dwell = VkStatsDeltaU32(residency.auto_reject_dwell, s_baseline.residency_auto_reject_dwell);
	snap.residency_auto_reject_no_fit = VkStatsDeltaU32(residency.auto_reject_no_fit, s_baseline.residency_auto_reject_no_fit);
	snap.residency_auto_emergency_evictions = VkStatsDeltaU32(residency.auto_emergency_evictions, s_baseline.residency_auto_emergency_evictions);
}

void VkStatsFormatPassRow(const VK_StatsPassRow& r, u32 frames, ERendererLogVisibility vis)
{
	const double freq = CPU::qpc_freq ? double(CPU::qpc_freq) : 1.0;
	const double cpu_ms_per_frame = frames ? (1000.0 * double(r.cpu_ticks) / freq) / double(frames) : 0.0;
	char gpu_part[48];
	if (r.gpu_samples)
		xr_sprintf(gpu_part, sizeof(gpu_part), "%.3f ms/sample", r.gpu_ms_total / double(r.gpu_samples));
	else
		xr_sprintf(gpu_part, sizeof(gpu_part), "n/a");
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK pass: %s | cpu %.2f ms/frame | gpu1st %s (%u/%u) | %llu KB ring/frame | %u opens | "
	      "%u budget breaks | %u draws, %llu verts, %llu prims",
	      r.name, cpu_ms_per_frame, gpu_part, r.gpu_samples, frames,
	      frames ? (unsigned long long)(r.ring_bytes / 1024) / frames : 0ull, r.opens, r.budget_breaks,
	      r.draws, (unsigned long long)r.verts, (unsigned long long)r.polys);
}

void VkStatsFormatPassTable(const VK_StatsSnapshot& s, EVkStatsOutput mode, ERendererLogVisibility vis)
{
	// Stack copy + insertion sort by cpu_ticks descending, capped by
	// VK_RenderScope::k_pass_table_size (never a hardcoded literal, so this
	// tracks whatever k_pass_table_size/k_max_gpu_phases are paired at).
	// Stack arrays and insertion sort keep the formatter allocation-free.
	VK_StatsPassRow sorted[VK_RenderScope::k_pass_table_size];
	u32 n = 0;
	for (u32 i = 0; i < s.pass_row_count; ++i)
	{
		const VK_StatsPassRow& r = s.pass_rows[i];
		// "A pass with no CPU ticks, no GPU samples and no ring bytes is omitted."
		if (0 == r.cpu_ticks && 0 == r.gpu_samples && 0 == r.ring_bytes)
			continue;
		sorted[n++] = r;
	}
	for (u32 i = 1; i < n; ++i)
	{
		VK_StatsPassRow key = sorted[i];
		u32 j = i;
		while (j > 0 && sorted[j - 1].cpu_ticks < key.cpu_ticks)
		{
			sorted[j] = sorted[j - 1];
			--j;
		}
		sorted[j] = key;
	}

	// Periodic output prints at most the top six active pass rows; an explicit
	// dump may print every active row.
	const u32 shown = (mode == EVkStatsOutput::Periodic) ? _min(n, 6u) : n;
	for (u32 i = 0; i < shown; ++i)
		VkStatsFormatPassRow(sorted[i], s.frames, vis);

	// Every report prints pass_rows_claimed against k_pass_table_size and
	// pass_row_drops; a non-zero drop count marks the window invalid.
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK pass coverage: %u/%u rows claimed, %llu row drops%s",
	      s.pass_rows_claimed, VK_RenderScope::k_pass_table_size, s.pass_row_drops,
	      s.pass_row_drops ? " [INVALID WINDOW: pass table saturated]" : "");
}

void VkStatsFormat(const VK_StatsSnapshot& s, EVkStatsOutput mode, ERendererLogVisibility vis)
{
	const double ms_per_frame = s.frames ? double(s.elapsed_ms) / double(s.frames) : 0.0;
	//	RECORDED GPU WORK for this window, read from the IMMUTABLE snapshot
	//	like every other field here - the deltas were computed once in
	//	VkStatsCloseWindow. The formatter must not touch HWVK: it runs for the
	//	on-demand `vk_stats dump` as well as the periodic report, and draining
	//	live counters here would let a read-only dump steal the next periodic
	//	window's samples, besides racing the render thread.
	//
	//	SCOPE, and why the label says "gpu work" rather than "gpu": the span
	//	starts after the frame's query reset and ends after its last recorded
	//	command, so it covers ONLY the work in this command buffer. It
	//	excludes the acquire wait, compositor/present idle, and anything the
	//	GPU does between submits. It is NOT end-to-end frame latency, and
	//	`ms/frame - gpu work` is NOT a stall figure.
	//
	//	What it legitimately supports: gpu work well below ms/frame means the
	//	GPU finishes its recorded work early, so the frame is limited
	//	elsewhere. It cannot by itself prove where - driver CPU cost, engine
	//	work and present pacing all sit outside this span.
	//
	//	Distinct from the per-pass "gpu1st" figures, which are first-open-only
	//	and bound a single scope rather than totalling a frame.
	//	"n/a" when no pair completed - never a false zero.
	char gpu_part[56];
	if (s.frame_gpu_samples)
		xr_sprintf(gpu_part, sizeof(gpu_part), "%.2f ms gpu work (%u samples)",
		           s.frame_gpu_ms_total / double(s.frame_gpu_samples), s.frame_gpu_samples);
	else
		xr_strcpy(gpu_part, sizeof(gpu_part), "gpu work n/a");

	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK stats [frames %u-%u, %u / %u ms]: %.2f ms/frame, %s, %u submitted, %u failed",
	      s.first_frame, s.last_frame, s.frames, s.elapsed_ms, ms_per_frame, gpu_part,
	      s.submitted_frames, s.submit_failures);

	// Gate state this window was captured under: two windows are only
	// comparable if this line matches between them. The validation layers tax
	// every vkCmd call by roughly an order of magnitude, so a -dxvalidate
	// window is marked void the same unmissable way pass-table saturation is,
	// rather than printing plausible-looking but meaningless timings.
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK gates: dxdebug %s, dxvalidate %s, vkheapcheck %s%s",
	      s.gate_dxdebug ? "on" : "off",
	      s.gate_dxvalidate ? "ON - figures are void" : "off",
	      s.gate_vkheapcheck ? "on" : "off",
	      s.gate_dxvalidate ? " [INVALID WINDOW: validation active]" : "");

	const double calls_pf = s.frames ? double(s.calls) / double(s.frames) : 0.0;
	const double verts_pf = s.frames ? double(s.verts) / double(s.frames) : 0.0;
	const double polys_pf = s.frames ? double(s.polys) / double(s.frames) : 0.0;
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK work: %u draws, %u dropped [scope %u pipeline %u tess %u] | %u dispatches, %u dropped | "
	      "%.0f calls/frame, %.0f verts/frame, %.0f polys/frame",
	      s.draws, s.draws_skipped, s.draws_no_scope, s.draws_no_pipeline, s.draws_bad_tess,
	      s.dispatches, s.dispatches_skipped, calls_pf, verts_pf, polys_pf);

	{
		const double freq = CPU::qpc_freq ? double(CPU::qpc_freq) : 1.0;
		const double frames = s.frames ? double(s.frames) : 1.0;
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
		      "VK edges: wait %.2f, acquire %.2f, submit %.2f, present %.2f ms/frame",
		      1000.0 * double(s.edge_wait_ticks) / freq / frames,
		      1000.0 * double(s.edge_acquire_ticks) / freq / frames,
		      1000.0 * double(s.edge_submit_ticks) / freq / frames,
		      1000.0 * double(s.edge_present_ticks) / freq / frames);
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
		      "VK edge percentiles (%u/%u samples, %u dropped) ms: wait p50 %.2f p95 %.2f p99 %.2f max %.2f | "
		      "acquire p50 %.2f p95 %.2f p99 %.2f max %.2f | submit p50 %.2f p95 %.2f p99 %.2f max %.2f | "
		      "present p50 %.2f p95 %.2f p99 %.2f max %.2f",
		      s.edge_samples, R5_VkStatsEdgeSampleCap, s.edge_sample_drops,
		      1000.0 * double(s.edge_p50_ticks[0]) / freq, 1000.0 * double(s.edge_p95_ticks[0]) / freq, 1000.0 * double(s.edge_p99_ticks[0]) / freq, 1000.0 * double(s.edge_p100_ticks[0]) / freq,
		      1000.0 * double(s.edge_p50_ticks[1]) / freq, 1000.0 * double(s.edge_p95_ticks[1]) / freq, 1000.0 * double(s.edge_p99_ticks[1]) / freq, 1000.0 * double(s.edge_p100_ticks[1]) / freq,
		      1000.0 * double(s.edge_p50_ticks[2]) / freq, 1000.0 * double(s.edge_p95_ticks[2]) / freq, 1000.0 * double(s.edge_p99_ticks[2]) / freq, 1000.0 * double(s.edge_p100_ticks[2]) / freq,
		      1000.0 * double(s.edge_p50_ticks[3]) / freq, 1000.0 * double(s.edge_p95_ticks[3]) / freq, 1000.0 * double(s.edge_p99_ticks[3]) / freq, 1000.0 * double(s.edge_p100_ticks[3]) / freq);
	}

#if R5_ENGINE_DIAG
	//	Main-thread block time in Device.secondary_tasks.wait() (end of on_idle):
	//	how long PreRender/CalculateBones/Game/LuaGC outlive the render. Percentiles
	//	are histogram bucket upper bounds, see VkStatsWaitPercentileMs.
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK wait: secondary_tasks.wait() n=%u mean=%.3f p50=%.3f p95=%.3f p99=%.3f max=%.3f",
	      s.ext.sec_wait.count,
	      s.ext.sec_wait.count ? double(s.ext.sec_wait.total_us) / 1000.0 / double(s.ext.sec_wait.count) : 0.0,
	      VkStatsWaitPercentileMs(s.ext.sec_wait, 50), VkStatsWaitPercentileMs(s.ext.sec_wait, 95),
	      VkStatsWaitPercentileMs(s.ext.sec_wait, 99), double(s.ext.sec_wait.max_us) / 1000.0);

#endif

	//	Per-frame distributions (every figure ms; percentiles are histogram
	//	bucket upper bounds clamped to max, see VkStatsWaitPercentileMs; a
	//	histogram with no samples prints n=0 and no mean/percentiles).
	{
		char f[128];

		//	GPU idle between consecutive frames' command buffers (begin of N
		//	minus end of N-1). Frames not counted: first, previous not read,
		//	unavailable pair, gap above 2000 ms. over1ms/over4ms: integer
		//	percent of counted frames.
		VkStatsHistFields(f, s.ext.gpu_idle);
		if (s.ext.gpu_idle.count)
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
			      "VK gpu idle: n=%u skipped=%u%s over1ms=%u%% over4ms=%u%%",
			      s.ext.gpu_idle.count, s.ext.gpu_idle_skipped, f,
			      u32(u64(s.ext.gpu_idle.over_a) * 100 / s.ext.gpu_idle.count),
			      u32(u64(s.ext.gpu_idle.over_b) * 100 / s.ext.gpu_idle.count));
		else
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
			      "VK gpu idle: n=0 skipped=%u", s.ext.gpu_idle_skipped);
		//	Occlusion-query window counters (VK_HW::OccqLogWindow, 4B-HWOCC-1): prints
		//	nothing while no query was issued or harvested, and zeroes them either way.
		HWVK.OccqLogWindow(vis == ERendererLogVisibility::MainAndDedicated);

		//	Frame bracket per frame (r5_stubs.cpp Begin()/End()): seqrender is
		//	Begin-entry to End-exit, engine_gap End-exit to the next Begin-entry,
		//	period Begin-entry to Begin-entry. over2000ms = frames above 2 s
		//	(level load), also counted in n and the percentiles.
		VkStatsHistFields(f, s.ext.frame_seqrender);
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis, "VK frame dist: seqrender n=%u%s over2000ms=%u",
		      s.ext.frame_seqrender.count, f, s.ext.frame_seqrender.over_a);
		VkStatsHistFields(f, s.ext.frame_engine_gap);
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis, "VK frame dist: engine_gap n=%u%s over2000ms=%u",
		      s.ext.frame_engine_gap.count, f, s.ext.frame_engine_gap.over_a);
		VkStatsHistFields(f, s.ext.frame_period);
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis, "VK frame dist: period n=%u%s over2000ms=%u",
		      s.ext.frame_period.count, f, s.ext.frame_period.over_a);

#if R5_ENGINE_DIAG
		//	Main-thread phases of the engine frame; the wait stays on 'VK wait:'.
		//	tail = end of secondary_tasks.wait() to the start of the next
		//	FrameMove (see SEngineFrameDiag::tail).
		char t[128];
		VkStatsHistFields(f, s.ext.engine.framemove);
		VkStatsHistFields(t, s.ext.engine.tail);
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis, "VK main phases: framemove n=%u%s | tail n=%u%s",
		      s.ext.engine.framemove.count, f, s.ext.engine.tail.count, t);

		//	FrameMove split (W6-E), ms per frame as mean/max over the n frames of
		//	the window, taken from the engine's own CStatTimer accumulators as
		//	per-frame deltas inside FrameMove (never the smoothed .result).
		//	framemove = the whole call. The parts before 'unacc' are disjoint, so
		//	framemove = sum(parts) + unacc: uclient = CObjectList::Update (all
		//	UpdateCL), input, sound (main thread only), netrx = ClientReceive,
		//	bullets, netsend = ClientSend, netsrv = Server->Update. unacc is what
		//	no timer covers (CGamePersistent/Level/HUD OnFrame, spatial update,
		//	console, ...). 'nested' lines are subsets of uclient (or of nothing,
		//	when a timer runs in the secondary tasks) and are not summed.
		//	Collected only with -dxdebug in the R5 engine build; n=0 otherwise.
		{
			const SEngineSplitSample& e = s.ext.engine_split;
			if (!e.frames)
			{
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis, "VK engine split: n=0");
			}
			else
			{
				typedef SEngineSplitSample ES;
				const double inv = 1.0 / 1000.0 / double(e.frames);
				double m[ES::PARTS], x[ES::PARTS];
				for (u32 i = 0; i < ES::PARTS; ++i)
				{
					m[i] = double(e.part_total_us[i]) * inv;
					x[i] = double(e.part_max_us[i]) / 1000.0;
				}
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
				      "VK engine split: n=%u framemove %.2f/%.2f | uclient %.2f/%.2f input %.2f/%.2f "
				      "sound %.2f/%.2f netrx %.2f/%.2f bullets %.2f/%.2f netsend %.2f/%.2f netsrv %.2f/%.2f | "
				      "unacc %.2f/%.2f",
				      e.frames, double(e.fm_total_us) * inv, double(e.fm_max_us) / 1000.0,
				      m[ES::P_UCLIENT], x[ES::P_UCLIENT], m[ES::P_INPUT], x[ES::P_INPUT],
				      m[ES::P_SOUND], x[ES::P_SOUND], m[ES::P_NETRX], x[ES::P_NETRX],
				      m[ES::P_BULLETS], x[ES::P_BULLETS], m[ES::P_NETSEND], x[ES::P_NETSEND],
				      m[ES::P_NETSRV], x[ES::P_NETSRV],
				      double(e.unacc_total_us) * inv, double(e.unacc_max_us) / 1000.0);
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
				      "VK engine nested: physics %.2f/%.2f ph_col %.2f/%.2f ph_core %.2f/%.2f anim %.2f/%.2f "
				      "ai_think %.2f/%.2f ai_vis %.2f/%.2f ai_path %.2f/%.2f ai_node %.2f/%.2f "
				      "ray %.2f/%.2f box %.2f/%.2f frustum %.2f/%.2f",
				      m[ES::P_PHYSICS], x[ES::P_PHYSICS], m[ES::P_PH_COL], x[ES::P_PH_COL],
				      m[ES::P_PH_CORE], x[ES::P_PH_CORE], m[ES::P_ANIM], x[ES::P_ANIM],
				      m[ES::P_AI_THINK], x[ES::P_AI_THINK], m[ES::P_AI_VIS], x[ES::P_AI_VIS],
				      m[ES::P_AI_PATH], x[ES::P_AI_PATH], m[ES::P_AI_NODE], x[ES::P_AI_NODE],
				      m[ES::P_RAY], x[ES::P_RAY], m[ES::P_BOX], x[ES::P_BOX],
				      m[ES::P_FRUSTUM], x[ES::P_FRUSTUM]);
			}
		}

		//	seqFrame clients inside FrameMove (W6-E): top 6 by mean, ms per frame
		//	as mean/max over the n frames of the window. A class is one entry; the
		//	names are the clients' C++ class names. sum = mean of all clients
		//	together, to set against framemove above; active = clients that took
		//	time in the window; overflow = client calls the 32-slot table could
		//	not hold. Same collection gate as 'VK engine split:'.
		{
			const SEngineClientsSample& c = s.ext.engine_clients;
			if (c.frames)
			{
				const double inv = 1.0 / 1000.0 / double(c.frames);
				bool taken[SEngineClientsSample::SLOTS] = {};
				u64 sum_us = 0;
				u32 active = 0;
				for (u32 i = 0; i < SEngineClientsSample::SLOTS; ++i)
				{
					sum_us += c.client[i].total_us;
					if (c.client[i].total_us)
						++active;
				}
				char list[512];
				list[0] = '\0';
				for (u32 k = 0; k < 6; ++k)
				{
					u32 best = SEngineClientsSample::SLOTS;
					for (u32 i = 0; i < SEngineClientsSample::SLOTS; ++i)
						if (!taken[i] && c.client[i].total_us &&
							(best == SEngineClientsSample::SLOTS || c.client[i].total_us > c.client[best].total_us))
							best = i;
					if (best == SEngineClientsSample::SLOTS)
						break;
					taken[best] = true;
					char one[96];
					xr_sprintf(one, sizeof(one), " %s %.2f/%.2f ms", c.client[best].name,
					           double(c.client[best].total_us) * inv, double(c.client[best].max_us) / 1000.0);
					xr_strcat(list, one);
				}
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
				      "VK engine clients: n=%u sum=%.2f active=%u overflow=%u |%s",
				      c.frames, double(sum_us) * inv, active, c.overflow, list);
			}
		}

		//	Sections inside those clients (W6-F): top 16 by window mean, ms per
		//	frame as mean/max over the n frames, named <client>.<section>. The
		//	figures are SELF time (a section nested in another is taken out of
		//	the outer one), so a client's sections add up to at most its figure
		//	on the clients line; what they leave is code no section names.
		//	hitch = frames in which one execution of a section took over
		//	EngineSectionHitchMs (each such execution also gets a 'VK engine
		//	hitch:' event line, capped); overflow = executions the 64-slot table
		//	could not hold; active = sections that took time in the window. Same
		//	collection gate as the clients line.
		{
			const SEngineSectionsSample& c = s.ext.engine_sections;
			if (c.frames)
			{
				typedef SEngineSectionsSample ESec;
				const double inv = 1.0 / 1000.0 / double(c.frames);
				bool taken[ESec::SLOTS] = {};
				u32 active = 0;
				for (u32 i = 0; i < ESec::SLOTS; ++i)
					if (c.section[i].total_us)
						++active;
				//	16 entries of at most 95 characters each (one[96]) fit 2048 with room to spare
				char list[2048];
				list[0] = '\0';
				for (u32 k = 0; k < 16; ++k)
				{
					u32 best = ESec::SLOTS;
					for (u32 i = 0; i < ESec::SLOTS; ++i)
						if (!taken[i] && c.section[i].total_us &&
							(best == ESec::SLOTS || c.section[i].total_us > c.section[best].total_us))
							best = i;
					if (best == ESec::SLOTS)
						break;
					taken[best] = true;
					char one[96];
					xr_sprintf(one, sizeof(one), " %s %.2f/%.2f", c.section[best].name,
					           double(c.section[best].total_us) * inv, double(c.section[best].max_us) / 1000.0);
					xr_strcat(list, one);
				}
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
				      "VK engine sections: n=%u hitch=%u overflow=%u active=%u | mean/max ms:%s",
				      c.frames, c.hitch_frames, c.overflow, active, list);
			}
		}

		//	Engine-to-Lua callbacks by name (W6-G): top 8 by window total. Per
		//	name: calls in the window, mean/max ms per call, and frame = ms per
		//	FrameMove frame (total over the n frames). Self time (a callback
		//	fired inside another is taken out of the outer one). Names: "cb:<x>" =
		//	CGameObject::callback type (Lua's callback.<x>), "binder.update" =
		//	the Lua object_binder:update (the actor's runs every actor_on_update
		//	handler), "_G.<x>" = a hook looked up by name. Only calls made on the
		//	FrameMove thread inside a client are counted. Same collection gate as
		//	the sections line.
		{
			const SEngineCallbacksSample& c = s.ext.engine_callbacks;
			if (c.frames)
			{
				typedef SEngineCallbacksSample ECb;
				const double inv = 1.0 / 1000.0 / double(c.frames);
				bool taken[ECb::SLOTS] = {};
				u32 active = 0;
				for (u32 i = 0; i < ECb::SLOTS; ++i)
					if (c.cb[i].calls)
						++active;
				char list[1536];
				list[0] = '\0';
				for (u32 k = 0; k < 8; ++k)
				{
					u32 best = ECb::SLOTS;
					for (u32 i = 0; i < ECb::SLOTS; ++i)
						if (!taken[i] && c.cb[i].calls &&
							(best == ECb::SLOTS || c.cb[i].total_us > c.cb[best].total_us))
							best = i;
					if (best == ECb::SLOTS)
						break;
					taken[best] = true;
					char one[192];
					xr_sprintf(one, sizeof(one), " %s calls=%u mean/max=%.3f/%.2f frame=%.2f", c.cb[best].name,
					           c.cb[best].calls, double(c.cb[best].total_us) / 1000.0 / double(c.cb[best].calls),
					           double(c.cb[best].max_us) / 1000.0, double(c.cb[best].total_us) * inv);
					xr_strcat(list, one);
				}
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
				      "VK engine callbacks: n=%u active=%u overflow=%u |%s",
				      c.frames, active, c.overflow, list);
			}
		}
#endif
	}

#if R5_ENGINE_DIAG
	//	Which secondary task is late: duration, and lateness = how far past the
	//	end of the render (Device.isRendering cleared) the task finished.
	//	late_n counts the frames it finished after that point; late_mean and
	//	late_max cover those frames only (0.000 when late_n=0). One line per
	//	task that ran at least once in the window.
	{
		static const LPCSTR k_task_names[SEngineFrameDiag::TASK_COUNT] = {
			"pre_render", "post_transforms", "bones", "game", "lua_gc"};
		for (u32 i = 0; i < SEngineFrameDiag::TASK_COUNT; ++i)
		{
			const SLog2UsSample& dur = s.ext.engine.task_dur[i];
			const SLog2UsSample& late = s.ext.engine.task_late[i];
			if (!dur.count)
				continue;
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
			      "VK task: %s n=%u dur_mean=%.3f dur_p95=%.3f dur_max=%.3f late_n=%u late_mean=%.3f late_max=%.3f",
			      k_task_names[i], dur.count, double(dur.total_us) / 1000.0 / double(dur.count),
			      VkStatsWaitPercentileMs(dur, 95), double(dur.max_us) / 1000.0, late.count,
			      late.count ? double(late.total_us) / 1000.0 / double(late.count) : 0.0,
			      double(late.max_us) / 1000.0);
		}
	}
#endif

	//	queue_guard as seen from the main thread: every acquisition, how many
	//	had to block (a failed try-lock), the blocking time of those, and the
	//	call site that waited longest (none when nothing blocked). The wait_*
	//	fields read 0.000 when contended=0. 'other' = loader-thread
	//	acquisitions that blocked, counted only.
	{
		static const LPCSTR k_site_names[u32(EVkQueueSite::Count)] = {"submit", "upload", "other"};
		u32 worst = u32(EVkQueueSite::Count);
		u64 worst_us = 0;
		for (u32 i = 0; i < u32(EVkQueueSite::Count); ++i)
			if (s.ext.lock_site_wait_us[i] > worst_us)
			{
				worst_us = s.ext.lock_site_wait_us[i];
				worst = i;
			}
		const SLog2UsSample& w = s.ext.lock_main_wait;
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
		      "VK lock: queue_guard main acq=%u contended=%u wait_total=%.3f wait_mean=%.3f wait_p95=%.3f wait_max=%.3f "
		      "worst_site=%s | other contended=%u",
		      s.ext.lock_main_acquisitions, s.ext.lock_main_contended, double(w.total_us) / 1000.0,
		      w.count ? double(w.total_us) / 1000.0 / double(w.count) : 0.0, VkStatsWaitPercentileMs(w, 95),
		      double(w.max_us) / 1000.0, worst < u32(EVkQueueSite::Count) ? k_site_names[worst] : "none",
		      s.ext.lock_other_contended);
	}

	//	In-frame pipeline builds (cache misses that built), split by thread.
	//	Main thread: ms histogram plus how many took over 2 ms / over 8 ms;
	//	every other thread is counted only. Graphics and compute combined.
	{
		const SLog2UsSample& p = s.ext.pso_main;
		if (p.count)
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
			      "VK pso builds: main n=%u mean=%.3f p95=%.3f max=%.3f over2ms=%u over8ms=%u | other n=%u",
			      p.count, double(p.total_us) / 1000.0 / double(p.count), VkStatsWaitPercentileMs(p, 95),
			      double(p.max_us) / 1000.0, p.over_a, p.over_b, s.ext.pso_other);
		else
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis, "VK pso builds: main n=0 | other n=%u",
			      s.ext.pso_other);
	}

	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK state: PSO +%u build, +%u hit, +%u fail | elided bind %u lookup %u dyn %u buffers %u | "
	      "descriptors %u issued / %u reused | set0 fallback %u sets +%u pool %u failed",
	      s.pso_builds, s.pso_hits, s.pso_failures,
	      s.pipeline_binds_skipped, s.pipeline_lookups_skipped, s.dynstate_skipped, s.buffer_binds_skipped,
	      s.descriptor_pushes, s.descriptor_pushes_skipped,
	      s.set0_allocs, s.set0_pool_creates, s.set0_alloc_failures);

	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK rings: constants %llu/%llu KB peak, %u overflow, %u spill, %u budget drop, +%u grow | "
	      "DVB %u KB peak +%u grow | DIB %u idx peak +%u grow",
	      (unsigned long long)(s.ring_peak_bytes / 1024), (unsigned long long)(s.ring_slice_size / 1024),
	      s.ring_overflows, s.ring_spills, s.ring_budget_drops, s.ring_grows,
	      s.dvb_peak_bytes / 1024, s.dvb_grows,
	      s.dib_peak_indices, s.dib_grows);

	// Skipped and dropped work belongs in every report, in two tiers. A ring
	// overflow or budget drop makes the window invalid as performance evidence;
	// a spill-only window is degraded, not invalid. The hard-failure and
	// vertex-input-gap pair follows the same convention: a hard failure is an
	// unrecoverable resource-creation failure and invalidates the window, while
	// a vertex-input gap is non-fatal (the pipeline still built) and only
	// degrades it. The wording is deliberately "this window" - the sentinel
	// line owns the whole-run phrasing, and the two scopes must never read as
	// interchangeable.
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK dropped: UI %u flushes (%u empty, %u no-scope) | scissor clamped %u | "
	      "ring overflow %u spill %u budget-drop %u (last pass %s)%s | "
	      "%u hard failures this window%s, %u vertex-input gaps this window%s",
	      s.ui_flushes, s.ui_empty_flushes, s.ui_flushes_no_scope, s.scissor_clamped,
	      s.ring_overflows, s.ring_spills, s.ring_budget_drops,
	      s.last_drop_pass ? s.last_drop_pass : "-",
	      (s.ring_overflows || s.ring_budget_drops) ? " [INVALID WINDOW: ring overflow/budget-drop]"
	      : (s.ring_spills ? " [degraded: spill only]" : ""),
	      s.hard_failures, s.hard_failures ? " [INVALID WINDOW: hard failure]" : "",
	      s.vertex_input_gaps, s.vertex_input_gaps ? " [degraded: vertex-input gap]" : "");

	// vk_stats memory section. "n/a", never a zero, when the allocator was
	// not ready at snapshot time - same convention gpu1st already uses for
	// gpu_samples == 0 above.
	{
		char vma_part[48];
		if (s.vma_available)
			xr_sprintf(vma_part, sizeof(vma_part), "%llu/%llu MB",
			    (unsigned long long)(s.vma_used_bytes / (1024 * 1024)),
			    (unsigned long long)(s.vma_total_bytes / (1024 * 1024)));
		else
			xr_sprintf(vma_part, sizeof(vma_part), "n/a");
		u64 device_local_budget = 0, device_local_usage = 0;
		char device_local_part[64];
		if (HWVK.LargestDeviceLocalHeapBudget(device_local_budget, device_local_usage) && device_local_budget)
			xr_sprintf(device_local_part, sizeof(device_local_part), "%llu/%llu MB (%u%%)",
			    (unsigned long long)(device_local_usage / (1024 * 1024)),
			    (unsigned long long)(device_local_budget / (1024 * 1024)),
			    u32((device_local_usage * 100) / device_local_budget));
		else
			xr_sprintf(device_local_part, sizeof(device_local_part), "n/a");

		u64 effective_target = 0, target_usage = 0;
		char target_part[64];
		// The BOOL return alone gates availability - target == 0 is now a
		// legitimate reading (live budget fully consumed by the reserve
		// under severe pressure, VK_HW::DeviceLocalStreamingBudget), never
		// "the allocator is not ready yet". Treating it as failure would
		// hide the status line exactly when the effective target is most
		// interesting to read. usage/0 has no real percentage, so a zero
		// target reports the byte pair with an explicit marker rather than
		// a fabricated number (100% understates an unbounded overshoot,
		// 0% would falsely read as "no usage").
		if (HWVK.DeviceLocalStreamingBudget(effective_target, target_usage))
		{
			if (effective_target)
				xr_sprintf(target_part, sizeof(target_part), "%llu/%llu MB (%u%%)",
					(unsigned long long)(target_usage / (1024 * 1024)),
					(unsigned long long)(effective_target / (1024 * 1024)),
					u32((target_usage * 100) / effective_target));
			else
				xr_sprintf(target_part, sizeof(target_part), "%llu/0 MB (target exhausted)",
					(unsigned long long)(target_usage / (1024 * 1024)));
		}
		else
			xr_sprintf(target_part, sizeof(target_part), "n/a");

		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
		      "VK memory: device-local %s | effective target %s | VMA all-heaps %s "
		      "(device-local is VkPhysicalDeviceMemoryBudgetPropertiesEXT::heapUsage via "
		      "vmaGetHeapBudgets - a driver estimate, NOT shown comparable to R4's DXGI "
		      "CurrentUsage; see VK_HW::LargestDeviceLocalHeapBudget. Registry lines below "
		      "are attribution; never sum into pressure)",
		      device_local_part, target_part, vma_part);
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
		      "VK memory attribution: textures %u steady %llu MB + %u candidate %llu MB + %u retired %llu MB | "
		      "static buffers %u live %llu MB + %u retired %llu MB | RT %u live %llu MB + %u retired %llu MB | "
		      "staging current/peak %llu/%llu MB",
		      s.texture_steady_live, (unsigned long long)(s.texture_steady_bytes / (1024 * 1024)),
		      s.texture_candidates, (unsigned long long)(s.texture_candidate_bytes / (1024 * 1024)),
		      s.texture_retired, (unsigned long long)(s.texture_retired_bytes / (1024 * 1024)),
		      s.buffer_live, (unsigned long long)(s.buffer_bytes / (1024 * 1024)),
		      s.buffer_retired, (unsigned long long)(s.buffer_retired_bytes / (1024 * 1024)),
		      s.render_target_live, (unsigned long long)(s.render_target_live_bytes / (1024 * 1024)),
		      s.retired_targets_pending, (unsigned long long)(s.retired_targets_bytes / (1024 * 1024)),
		      (unsigned long long)(s.staging_current_bytes / (1024 * 1024)),
		      (unsigned long long)(s.staging_peak_bytes / (1024 * 1024)));
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
		      "VK primary buffers outside registry: constants %llu MB exact | DVB %s | DIB %s",
		      (unsigned long long)(s.constant_ring_primary_bytes / (1024 * 1024)),
		      s.dvb_primary_bytes_available ? "measured" : "n/a (wrapper total not exposed)",
		      s.dib_primary_bytes_available ? "measured" : "n/a (wrapper total not exposed)");
	}

	// "VK textures:" - per-format breakdown of the same live set the "VK
	// memory:" line above already counts (vk_stats memory section follow-up
	// group 2, additive). Built on the stack with the same cursor-advance
	// idiom xrDebugNew.cpp's assertion formatter uses - no heap allocation,
	// and this only ever runs at window-close/dump cadence, never per-draw.
	// Bucket byte totals sum to s.texture_bytes exactly: both walk the same
	// m_records with the same per-mip formula (vkTexture.cpp Stats/
	// StatsByFormat).
	{
		static const char* const k_bucket_names[VK_TextureRegistry::FormatBucketCount] = {
			"BC1", "BC2", "BC3", "BC4", "BC5", "BC6H", "BC7", "RGBA8", "HDR16/32", "ch1-2", "other"
		};
		char classes[384];
		char* cursor = classes;
		size_t remaining = sizeof(classes);
		classes[0] = 0;
		for (u32 i = 0; i < VK_TextureRegistry::FormatBucketCount && remaining > 1; ++i)
		{
			const int n = xr_sprintf(cursor, remaining, "%s%s %u/%llu MB",
			    i ? ", " : "", k_bucket_names[i], s.texture_format_images[i],
			    (unsigned long long)(s.texture_format_bytes[i] / (1024 * 1024)));
			if (n <= 0 || size_t(n) >= remaining)
				break;
			cursor += n;
			remaining -= size_t(n);
		}
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis, "VK textures: %s", classes);
	}

	// One-shot per-IMAGE texture census dump (see VK_TextureRegistry::
	// DumpByFormat, vkTexture.h/.cpp) - names the individual assets behind
	// the per-bucket sums the "VK textures:" line above can only total.
	// Rides this same VkStatsFormat call, so it inherits that line's own
	// -dxdebug gate for free (VkStatsFormat is only ever reached from
	// r5_vk_stats_report, itself a no-op without dxdebug - see that
	// function) - never a second, independently-cached gate.
	//
	// SETTLE CONDITION. Three gates, because the only hash-matched capture
	// this was built against ran its FULL 264 published PERIODIC windows
	// (~340 s) with the logged population (8113 images, 10663 MB) still
	// changing at the end. Two consequences drove this shape: a
	// stability-only trigger provably would NOT have fired on the one
	// session on record, and a floor set to that same observed count would
	// not have either. Both failure modes produce the worst outcome a
	// diagnostic can have - silence that reads as "nothing to report".
	//
	// So: a small floor keeps the dump off a still-empty registry at load
	// start; the stability run is the genuine "loading settled" signal;
	// and a hard ceiling guarantees the dump ALWAYS lands in a long enough
	// session even if churn never quiets. The provenance line emitted
	// alongside names which gate fired, so a forced, still-changing
	// snapshot can never be read as a settled one.
	//
	// Stability compares per-bucket image counts AND byte totals, not
	// counts alone: residency's DemoteMips/promote swap one VkImage record
	// for another 1:1, so the live count can plateau while bytes drift.
	//
	// Only EVkStatsOutput::Periodic windows advance or satisfy any gate -
	// an operator's own `vk_stats dump` (Explicit) can land at any moment
	// mid-load, including window 1, and must never be mistaken for a run
	// of quiet periodic windows.
	if (EVkStatsOutput::Periodic == mode)
	{
		if (!s_texture_dump_fired)
		{
			bool identical = s.texture_live > 0;
			for (u32 i = 0; identical && i < VK_TextureRegistry::FormatBucketCount; ++i)
				identical = (s.texture_format_images[i] == s_texture_dump_last_images[i]) &&
				            (s.texture_format_bytes[i] == s_texture_dump_last_bytes[i]);

			memcpy(s_texture_dump_last_images, s.texture_format_images, sizeof(s_texture_dump_last_images));
			memcpy(s_texture_dump_last_bytes, s.texture_format_bytes, sizeof(s_texture_dump_last_bytes));

			const EVkDumpDecision decision =
				VkDumpSettleStep(identical, s_texture_dump_periodic_windows, s_texture_dump_stable_windows);

			if (EVkDumpDecision::Pending == decision)
			{
				if (0 == (s_texture_dump_periodic_windows % u32(k_dump_pending_every)))
					RendererLog(ELogCategory::Memory, ELogSeverity::Info, vis,
					      "VK texture census: dump pending - %u periodic windows, stable run %u/%u, forced at %u",
					      s_texture_dump_periodic_windows, s_texture_dump_stable_windows,
					      u32(k_dump_stable_windows), u32(k_dump_force_windows));
			}
			else
			{
				s_texture_dump_fired = TRUE;
				RendererLog(ELogCategory::Memory, ELogSeverity::Info, vis,
				      "VK texture census: dumping after %u periodic windows - %s (stable run %u)",
				      s_texture_dump_periodic_windows,
				      EVkDumpDecision::Settled == decision
				          ? "population settled"
				          : "FORCED at ceiling, population STILL CHANGING, snapshot is NOT settled",
				      s_texture_dump_stable_windows);
				TexturesVK.DumpByFormat(VK_TextureRegistry::DumpDefaultMask);
			}
		}
	}

	// One-shot-per-settled-population per-TARGET census dump (see
	// VK_RenderTargets::DumpTargets, vkRenderTarget.h/.cpp) - names the
	// individual render targets behind "VK memory attribution"'s own
	// "RT %u live %llu MB" figure. Rides this same VkStatsFormat call and
	// calls the SAME VkDumpSettleStep the texture dump above just called,
	// with the SAME k_dump_* constants (declared once, next to that
	// function) - only the per-window "is this window's population
	// identical to last window's" test differs (live target count + live
	// target bytes, since a render target has no per-format bucket array
	// the way a texture does), and the RE-ARM below, which the texture dump
	// has no equivalent of.
	//
	// RE-ARM, NOT A PURE ONE-SHOT. A render target is created at load AND on
	// resize: ensure_spot_smap_size/ensure_point_smap_size (r5_rendertarget.cpp)
	// lazily create a new shadow-bucket target the FIRST time a light asks
	// for a size this run has not seen yet - the log evidence motivating
	// this dump shows 7 such creations in a single frame, well after load.
	// A pure one-shot keyed only on "settled once" would systematically miss
	// every bucket created after that first settle - exactly the
	// lazily-created spot/point buckets this dump exists to attribute. So:
	// every periodic window compares RenderTargetsVK.CreationGeneration()
	// (bumped once per successful Create()/Create3D(), never on Destroy())
	// against the generation captured at the LAST fired dump; a mismatch
	// means a new target has appeared since, and re-arms by clearing
	// s_rt_dump_fired and the floor/stability counters so the settle logic
	// runs again against the population that now includes it. The dump
	// therefore fires once per settled population, and again each time the
	// population changes and re-settles - never per-frame, and never
	// silently stale after a lazy creation.
	if (EVkStatsOutput::Periodic == mode)
	{
		if (s_rt_dump_fired && s_rt_dump_fired_generation != RenderTargetsVK.CreationGeneration())
		{
			s_rt_dump_fired = FALSE;
			s_rt_dump_periodic_windows = 0;
			s_rt_dump_stable_windows = 0;
		}

		if (!s_rt_dump_fired)
		{
			const bool identical = (s.render_target_live > 0) &&
				(s.render_target_live == s_rt_dump_last_live) &&
				(s.render_target_live_bytes == s_rt_dump_last_bytes);

			s_rt_dump_last_live = s.render_target_live;
			s_rt_dump_last_bytes = s.render_target_live_bytes;

			const EVkDumpDecision decision =
				VkDumpSettleStep(identical, s_rt_dump_periodic_windows, s_rt_dump_stable_windows);

			if (EVkDumpDecision::Pending == decision)
			{
				if (0 == (s_rt_dump_periodic_windows % u32(k_dump_pending_every)))
					RendererLog(ELogCategory::Memory, ELogSeverity::Info, vis,
					      "VK RT census: dump pending - %u periodic windows, stable run %u/%u, forced at %u",
					      s_rt_dump_periodic_windows, s_rt_dump_stable_windows,
					      u32(k_dump_stable_windows), u32(k_dump_force_windows));
			}
			else
			{
				s_rt_dump_fired = TRUE;
				s_rt_dump_fired_generation = RenderTargetsVK.CreationGeneration();
				RendererLog(ELogCategory::Memory, ELogSeverity::Info, vis,
				      "VK RT census: dumping after %u periodic windows - %s (stable run %u, "
				      "creation generation %u)",
				      s_rt_dump_periodic_windows,
				      EVkDumpDecision::Settled == decision
				          ? "population settled"
				          : "FORCED at ceiling, population STILL CHANGING, snapshot is NOT settled",
				      s_rt_dump_stable_windows, s_rt_dump_fired_generation);
				RenderTargetsVK.DumpTargets();
			}
		}
	}

	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK residency: completions %u/%llu MB, workers %u/%llu MB, candidate pool %u/%llu MB | "
	      "pending-workers %u | in-flight skip sums requested/wanted/resident/pending %llu/%llu/%llu/%llu",
	      s.residency_completion_count, (unsigned long long)(s.residency_completion_bytes / (1024 * 1024)),
	      s.residency_worker_count, (unsigned long long)(s.residency_worker_bytes / (1024 * 1024)),
	      s.texture_candidates, (unsigned long long)(s.texture_candidate_bytes / (1024 * 1024)),
	      s.residency_pending_worker_textures,
	      (unsigned long long)s.residency_requested_skip_sum, (unsigned long long)s.residency_wanted_skip_sum,
	      (unsigned long long)s.residency_resident_skip_sum, (unsigned long long)s.residency_pending_skip_sum);
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK residency actions this window: promote %u request/%u publish/%u fail | "
	      "demote %u request/%u publish/%u fail | stale discard %u | emergency evictions %u",
	      s.residency_promotion_requests, s.residency_promotion_publishes, s.residency_promotion_failures,
	      s.residency_demotion_requests, s.residency_demotion_publishes, s.residency_demotion_failures,
	      s.residency_stale_discards, s.residency_auto_emergency_evictions);
	// Automatic-controller scan/rank coverage this window: the
	// "scanned"/"eligible"/candidate counts are the cursor-resumed BATCH this
	// window actually covered, never a whole-corpus census - the controller
	// keeps none. All read 0 with r__vk_residency_auto off.
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis,
	      "VK residency auto scan: scanned %u, eligible %u, demote candidates %u, promote candidates %u | "
	      "reject: ineligible %u, pending %u, dwell %u, no-fit %u",
	      s.residency_auto_scanned, s.residency_auto_eligible,
	      s.residency_auto_demote_candidates, s.residency_auto_promote_candidates,
	      s.residency_auto_reject_ineligible, s.residency_auto_reject_pending,
	      s.residency_auto_reject_dwell, s.residency_auto_reject_no_fit);

	VkStatsFormatPassTable(s, mode, vis);
}

} // namespace

// Per-frame frame-bracket distributions, fed from r5_stubs.cpp, drained by
// VkStatsDrainExternal (above). Declared in vkDraw.h.
VK_FrameDistStats FrameDistVK;

void r5_vk_stats_end_frame(BOOL submitted)
{
	// vk_stats is fully gated behind -dxdebug: no collection, no window
	// advancement, no publication without it. VK_HW::SelectPhysicalDevice
	// auto-enables PERIODIC OUTPUT the instant dxdebug resolves TRUE, so
	// collection and output turn on together for a -dxdebug run; a runtime
	// `vk_stats off` only silences output for that run and collection keeps
	// running underneath it - s_periodic_enabled is a pure output gate and
	// never touches s_have_baseline/s_window/s_published. Without -dxdebug
	// everything in THIS function is skipped, including the per-format
	// StatsByFormat walk (its census is published by the -dxdebug window close
	// only - a plain run never calls it).
	if (!RenderDebug::Enabled())
	{
		return;
	}

	const u32 frame_id = s_frame_ordinal++;
	const u32 now_ms = Device.dwTimeContinual;

	// The render thread MUST consume reset_requested every frame regardless of
	// s_periodic_enabled, and before this frame's counters enter any window.
	if (s_reset_requested.exchange(false))
		s_have_baseline = false;

	if (!s_have_baseline)
	{
		// Cold start, or the first frame after a consumed reset: prime
		// baselines/window from the counters as they stand AFTER this
		// frame's own draws already landed in them, so this frame's own
		// contribution baselines itself out of the window that follows
		// rather than appearing as a one-frame "partial boot window".
		// first_frame is set to the NEXT ordinal (this frame itself never
		// calls VkStatsAccumulateFrame), so frames ==
		// last_frame - first_frame + 1
		// holds the same way it does across an ordinary rollover below.
		//	Cold start or consumed `vk_stats reset`: GPU idle gaps must not
		//	pair a frame across this point (vkHW.h, gpu_idle_epoch).
		HWVK.GpuIdleInvalidate();
		VkStatsPrimeWindow(frame_id + 1, now_ms);
		s_have_baseline = true;
		return;
	}

	VkStatsAccumulateFrame(frame_id, submitted);

	if (now_ms - s_window.window_start_ms < 1000) // unsigned, wraparound-safe
		return;

	VK_StatsSnapshot snap;
	VkStatsCloseWindow(snap, now_ms);
	{
		xrCriticalSectionGuard guard(s_snapshot_guard);
		s_published = snap;
	}

	// Immediate rollover: baselines rebase to what the just-closed window ended
	// on, so the next window starts counting from zero with no gap frame. An
	// empty snapshot is never published, on ordinary rollover or on reset.
	VkStatsPrimeWindow(frame_id + 1, now_ms);

	if (s_periodic_enabled.load())
		r5_vk_stats_report(EVkStatsOutput::Periodic);
}

void r5_vk_stats_set_enabled(BOOL enabled)
{
	// Gated with r5_vk_stats_end_frame above: collection never runs
	// without -dxdebug, so toggling the periodic-output flag without it
	// would only ever arm a producer that can never fire. `vk_stats on`
	// without -dxdebug reports through r5_vk_stats_report's own gate
	// instead (Msg("- vk_stats on") still prints at the console call
	// site regardless - this only controls whether output ever follows).
	if (!RenderDebug::Enabled())
		return;
	s_periodic_enabled.store(enabled ? true : false);
}

BOOL r5_vk_stats_enabled()
{
	return s_periodic_enabled.load() ? TRUE : FALSE;
}

void r5_vk_stats_request_reset()
{
	// Gated with r5_vk_stats_end_frame above: no live baseline/window
	// exists to reset without -dxdebug, and s_published never leaves
	// VK_StatsState::Empty for r5_vk_stats_report to need "reset applied"
	// phrasing for.
	if (!RenderDebug::Enabled())
		return;
	// Atomically set the request, invalidate the published snapshot under the
	// guard, and return. Callable from any thread: the render thread consumes
	// the flag on its own next frame, and this never touches a live counter.
	s_reset_requested.store(true);
	xrCriticalSectionGuard guard(s_snapshot_guard);
	s_published.state = VK_StatsState::ResetPending;
}

void r5_vk_stats_report(EVkStatsOutput mode)
{
	// Without -dxdebug this reports the missing prerequisite instead of
	// no-oping silently: `vk_stats`/`vk_stats dump` is a console-requested
	// report, and the caller has to learn WHY nothing printed. Periodic output
	// can never reach this branch - it is only requested from
	// r5_vk_stats_end_frame, itself a no-op without dxdebug.
	if (!RenderDebug::Enabled())
	{
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK stats: requires -dxdebug");
		return;
	}

	VK_StatsSnapshot copy;
	{
		xrCriticalSectionGuard guard(s_snapshot_guard);
		copy = s_published;
	}

	const ERendererLogVisibility vis = (mode == EVkStatsOutput::Periodic)
		? ERendererLogVisibility::PreferDedicated
		: ERendererLogVisibility::MainAndDedicated;

	if (copy.state == VK_StatsState::Empty)
	{
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis, "VK stats: no completed window");
		return;
	}
	if (copy.state == VK_StatsState::ResetPending)
	{
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, vis, "VK stats: reset applied; no completed post-reset window");
		return;
	}

	VkStatsFormat(copy, mode, vis);
}

// `vk_stats` / `vk_stats dump`: == r5_vk_stats_report(EVkStatsOutput::Explicit)
// - inherits report's own -dxdebug gate, no separate check needed here.
void r5_vk_stats_dump()
{
	r5_vk_stats_report(EVkStatsOutput::Explicit);
}

// ---------------------------------------------------------------------------
// Per-command-buffer record memo.
//
// Consecutive draws are byte-identical in nearly everything PrepareDrawVK
// records - the same pipeline, the same fourteen dynamic states, the same
// vertex and index binding - and R5 is CPU-bound at level scale, so every one
// of those re-records is pure cost. This remembers what was last recorded and
// skips the command whenever the value it would set is identical.
//
// Two Vulkan rules make that safe. Dynamic state, the bound pipeline and the
// vertex/index bindings are command-buffer state: they persist until changed or
// until the buffer is reset. And a pipeline bind only clobbers dynamic state
// that the newly bound pipeline declares STATIC - every R5 pipeline is built
// from the single dynamic_states list in VK_PipelineManager::Build, so no bind
// can clobber any of it.
//
// The memo is dropped whenever the recording context changes: a different
// command buffer, or a different rendering scope. Scope changes do not strictly
// require it - that state survives vkCmdBeginRendering - but the cost is a few
// dozen full re-records a frame against thousands of draws, and taking it makes
// every scope switch self-invalidating: u_setrt, the frame loop, and
// r5_rendertarget.cpp's own End+SetFrameTarget pair around the PDA screen all
// bump VK_RenderScope::Generation without knowing this memo exists. Command
// buffer begin is covered twice over: by the handle compare, and by
// VK_FrameLoop::BeginFrame opening the swapchain scope immediately after
// vkBeginCommandBuffer.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// The descriptor set is the one per-draw cost the memo above does not touch:
// the write list is rebuilt and pushed per draw, which is the structural
// difference against D3D11 (which binds a constant buffer once and leaves it
// bound). Within a state-sorted run of static draws that list is identical
// draw after draw - the run hoists set_Textures/apply_lmaterial, the static arm
// of r_dsgraph_render_graph deliberately does not call
// set_xform_world/apply_object per item, and Fvisual::Render only does
// set_Geometry + Render, so no constant is written between draws, the upload
// gate below does not fire and the ring offset does not move.
//
// Two layers, not one. VK_DrawStateCache::DescriptorsMatch below compares
// the assembled list against what the last push actually recorded into THIS
// command buffer, by VALUE - pBufferInfo/pImageInfo name storage rebuilt every
// assembly, so those pointers compare equal while potentially naming different
// contents - and skips the push when they agree. VK_DescAssemblyCache (below
// DrawStatsVK's fields, just above PrepareDrawVK) sits in FRONT of that: it
// skips the ASSEMBLY itself - the two walks that build the list, including
// their texture-view/sampler resolution and constant-ring upload decisions -
// when a cheap per-entry fingerprint proves none of the shader's declared
// inputs (see that struct's own comment for the exhaustive list) changed
// since the list currently cached there was built. A clean assembly still
// owes the constant shadows their MarkDrawn/upload bookkeeping exactly once -
// it gets that from whichever draw last rebuilt the list, not from every
// draw that reuses it; see PrepareDrawVK's clean-check for why that is sound.
// ---------------------------------------------------------------------------

//	Storage for one draw's writes: R5_MaxDescriptorWrites (vkPipeline.h), 64
//	slots for at most maxPushDescriptors (32 on the desktop vendors) actual
//	writes on the push path; see the note at the assembly site.

//	The four values vkCmdSetStencilOp takes, as one unit: one command records
//	them, so one comparison decides whether to record them.
struct VK_StencilOps
{
	VkStencilOp fail, pass, zfail;
	VkCompareOp func;
};

//	The blend constants (r5_set_blend_constants, vkDraw.h). A struct rather than float[4] so the
//	state cache's ChangedBytes can assign it. The stamp is the engine frame the value was set in;
//	a stale stamp reads as zeros, which is this slot's frame-begin reset: no per-frame hook in
//	this file runs unconditionally (r5_vk_stats_end_frame is -dxdebug gated, and resetting with the
//	draw cache would wipe a live value when a frame splits its command buffer), and the stamp needs
//	none.
struct VK_BlendConstants
{
	float v[4];
};
static VK_BlendConstants s_blend_constants = {{0.0f, 0.0f, 0.0f, 0.0f}};
static u32 s_blend_constants_frame = 0;

void r5_set_blend_constants(const float rgba[4])
{
	memcpy(s_blend_constants.v, rgba, sizeof(s_blend_constants.v));
	s_blend_constants_frame = Device.dwFrame;
}

void r5_blend_constants_reset()
{
	memset(s_blend_constants.v, 0, sizeof(s_blend_constants.v));
	s_blend_constants_frame = Device.dwFrame;
}

static VK_BlendConstants r5_blend_constants_current()
{
	static const VK_BlendConstants zero = {{0.0f, 0.0f, 0.0f, 0.0f}};
	return s_blend_constants_frame == Device.dwFrame ? s_blend_constants : zero;
}

struct VK_DrawStateCache
{
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	//	FrameLoopVK.record_serial of the recording the slots below describe. The handle alone
	//	cannot tell recordings apart: BeginFrame resets and re-begins the slot's buffer every
	//	round, and a frame loop rebuilt by a device reset allocates new buffers that may reuse a
	//	freed handle - an equal handle with a stale `primed` skips every vkCmdSet* on a command
	//	buffer that holds none (VUID-vkCmdDraw-None-07831 and friends).
	u64 record_serial = 0;
	u32 scope_generation = 0;
	//	PipelineManagerVK.PurgeEpoch() as last seen by this memo. A change means
	//	a module was destroyed/replaced or the pipelines were dropped, so the
	//	key/entry/pipeline/descriptor memos below describe objects that may be
	//	gone - and a recycled module or pipeline handle would still compare
	//	equal. Checked per draw, independent of the scope/cmd reset.
	u64 purge_epoch = 0;
	//	FALSE until a draw has recorded the whole dynamic-state block into this
	//	command buffer. The value slots below mean nothing until then - the
	//	command buffer's real state is simply unknown - so nothing may be
	//	skipped on the strength of them. The handle slots need no such flag:
	//	VK_NULL_HANDLE never matches anything a draw binds.
	BOOL primed = FALSE;
	//	Same contract for the four stencil value slots, which are only recorded
	//	while the stencil test is on: `primed` can already be TRUE (an earlier
	//	draw had the test off) while this command buffer has never been handed a
	//	stencil op/mask/reference, and the slots then hold a previous command
	//	buffer's values.
	BOOL stencil_primed = FALSE;

	//	Pipeline lookup memo. VK_PipelineKey is memcmp-comparable by
	//	construction, so an unchanged key skips the FNV hash over its ~100
	//	bytes, the manager's lock and the map probe, not just the bind.
	VK_PipelineKey key;
	VK_PipelineManager::Entry entry;
	BOOL key_valid = FALSE;

	VkPipeline pipeline = VK_NULL_HANDLE;
	VkViewport vp{};
	VkRect2D scissor{};
	VkCullModeFlags cull = 0;
	VkPrimitiveTopology topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
	VkBool32 depth_test = VK_FALSE, depth_write = VK_FALSE;
	VkCompareOp depth_op = VK_COMPARE_OP_NEVER;
	VkBool32 stencil_test = VK_FALSE;
	VK_StencilOps stencil_ops{};
	u32 stencil_mask = 0, stencil_writemask = 0, stencil_ref = 0;
	VK_BlendConstants blend_const = {{0.0f, 0.0f, 0.0f, 0.0f}};

	VkBuffer vb = VK_NULL_HANDLE, ib = VK_NULL_HANDLE;
	VkDeviceSize vb_offset = 0, ib_offset = 0;

	//	The write list the last push recorded into this command buffer, by value.
	//	FALSE means the buffer's per-draw set contents are unknown and nothing may be
	//	skipped on the strength of the slots below - same contract as `primed`.
	BOOL desc_valid = FALSE;
	VkPipelineLayout desc_layout = VK_NULL_HANDLE;
	u32 desc_count = 0;
	u32 desc_binding[R5_MaxDescriptorWrites];
	VkDescriptorType desc_type[R5_MaxDescriptorWrites];
	VkDescriptorBufferInfo desc_buffer[R5_MaxDescriptorWrites];
	VkDescriptorImageInfo desc_image[R5_MaxDescriptorWrites];
	VkBufferView desc_texel[R5_MaxDescriptorWrites]; // the one view of a texel-buffer write

	//	Set 0 (the canonical samplers, SamplerCacheVK.CanonSet()) as this command
	//	buffer last bound it, or VK_NULL_HANDLE when unknown. The set layout is
	//	the same VkDescriptorSetLayout in every graphics pipeline layout and
	//	set 0 is the lowest set, so a bind of it is never disturbed by a pipeline
	//	bind or by a push/bind of set 1 through any graphics layout (Vulkan's
	//	descriptor-set binding rule only disturbs HIGHER sets). One bind per
	//	command buffer therefore suffices; the handle changes when a console
	//	aniso/bias change rebuilds the set. Reset() and the PurgeEpoch/bisect
	//	resets in PrepareDrawVK clear it, like desc_valid.
	VkDescriptorSet canon_set = VK_NULL_HANDLE;

	//	Full re-arm: a new command buffer, or any scope switch while the
	//	elision cache is bisected off. Only the handles need clearing; `primed`
	//	covers every value slot at once. A scope switch on the SAME command
	//	buffer with elision on does NOT come here - vkCmdEndRendering/
	//	vkCmdBeginRendering leave pipeline, dynamic state, vertex/index and push
	//	descriptor bindings alone, so only scope_generation moves.
	void Reset(VkCommandBuffer c, u32 generation, u64 serial)
	{
		cmd = c;
		record_serial = serial;
		scope_generation = generation;
		primed = FALSE;
		stencil_primed = FALSE;
		key_valid = FALSE;
		entry = VK_PipelineManager::Entry();
		pipeline = VK_NULL_HANDLE;
		vb = ib = VK_NULL_HANDLE;
		vb_offset = ib_offset = 0;
		desc_valid = FALSE;
		canon_set = VK_NULL_HANDLE;
	}

	//	TRUE when the assembled list is byte-for-byte what this command buffer's
	//	set 0 already holds, so pushing it again would record a no-op.
	//	The layout is part of the identity because a push descriptor set is
	//	invalidated by binding a pipeline whose layout is not compatible with the
	//	one it was pushed with. PrepareDrawVK drops the memo on a pipeline bind
	//	whose VkPipelineLayout handle differs from desc_layout and keeps it when
	//	the handle is the same: layouts are deduplicated by binding signature, so
	//	one handle means identically defined set layouts, i.e. compatible. See
	//	the pipeline-bind site.
	BOOL DescriptorsMatch(VkPipelineLayout layout, const VkWriteDescriptorSet* w, u32 n) const
	{
		if (!desc_valid || desc_layout != layout || desc_count != n)
			return FALSE;
		for (u32 i = 0; i < n; ++i)
		{
			//	Type first: it decides which of the two payload arrays below is
			//	the live one, so a type change must return before either is read.
			if (desc_binding[i] != w[i].dstBinding || desc_type[i] != w[i].descriptorType)
				return FALSE;
			if (w[i].pBufferInfo)
			{
				const VkDescriptorBufferInfo& b = *w[i].pBufferInfo;
				if (desc_buffer[i].buffer != b.buffer || desc_buffer[i].offset != b.offset ||
				    desc_buffer[i].range != b.range)
					return FALSE;
			}
			else if (w[i].pImageInfo)
			{
				const VkDescriptorImageInfo& m = *w[i].pImageInfo;
				if (desc_image[i].sampler != m.sampler || desc_image[i].imageView != m.imageView ||
				    desc_image[i].imageLayout != m.imageLayout)
					return FALSE;
			}
			else if (w[i].pTexelBufferView)
			{
				if (desc_texel[i] != *w[i].pTexelBufferView)
					return FALSE;
			}
			else
				//	Neither payload: a write shape this compare does not model.
				//	Record it rather than guess.
				return FALSE;
		}
		return TRUE;
	}

	//	Called only where the push is actually issued, so the memo always names
	//	what the command buffer holds - a draw that returns early (no pipeline,
	//	ring full) leaves it describing the last real push, which is still true.
	void DescriptorsRecorded(VkPipelineLayout layout, const VkWriteDescriptorSet* w, u32 n)
	{
		desc_layout = layout;
		desc_count = n;
		for (u32 i = 0; i < n; ++i)
		{
			desc_binding[i] = w[i].dstBinding;
			desc_type[i] = w[i].descriptorType;
			if (w[i].pBufferInfo)
				desc_buffer[i] = *w[i].pBufferInfo;
			else if (w[i].pImageInfo)
				desc_image[i] = *w[i].pImageInfo;
			else if (w[i].pTexelBufferView)
				desc_texel[i] = *w[i].pTexelBufferView;
		}
		desc_valid = TRUE;
	}

	//	TRUE when the command must be recorded - the value differs from the one
	//	recorded last, or nothing has been recorded into this buffer yet.
	//	Counts the skip otherwise; that count is what the elision line reports.
	//	`id` names which of the 14 dynamic states this call guards
	//	(VK_DynStateId, vkDraw.h) so DrawStatsVK.dynstate_issued/_elided can
	//	report per-state instead of only the lumped dynstate_skipped total.
	template <class T>
	BOOL Changed(T& slot, const T& value, VK_DynStateId id)
	{
		return Changed(slot, value, id, primed);
	}

	//	`armed` is the flag that vouches for this slot: `primed` for the
	//	always-recorded states, `stencil_primed` for the stencil values.
	template <class T>
	BOOL Changed(T& slot, const T& value, VK_DynStateId id, BOOL armed)
	{
		if (armed && slot == value)
		{
			++DrawStatsVK.dynstate_skipped;
			++DrawStatsVK.dynstate_elided[id];
			return FALSE;
		}
		slot = value;
		++DrawStatsVK.dynstate_issued[id];
		return TRUE;
	}

	//	Same, for the C structs Vulkan gives no operator== : all of them are
	//	trivially copyable and padding-free (VkViewport is six floats, VkRect2D
	//	four int32, VK_StencilOps four enums), so a byte compare is the whole
	//	comparison. Floats compare bitwise on purpose - each draw recomputes
	//	them from the same inputs, so equal inputs give identical bits.
	template <class T>
	BOOL ChangedBytes(T& slot, const T& value, VK_DynStateId id)
	{
		return ChangedBytes(slot, value, id, primed);
	}

	template <class T>
	BOOL ChangedBytes(T& slot, const T& value, VK_DynStateId id, BOOL armed)
	{
		if (armed && 0 == memcmp(&slot, &value, sizeof(T)))
		{
			++DrawStatsVK.dynstate_skipped;
			++DrawStatsVK.dynstate_elided[id];
			return FALSE;
		}
		slot = value;
		++DrawStatsVK.dynstate_issued[id];
		return TRUE;
	}
};

static VK_DrawStateCache s_draw_cache;

// ---------------------------------------------------------------------------
// CTexture's resolved-view cache (SH_Texture.h m_vk_view*), as used by the
// descriptor walk. A view type satisfies a slot's declared dim the way
// TexturesVK.ViewFor does: 2D takes whatever the record carries (2D or
// 2D_ARRAY here - cube/3D never match a 2D slot and so are never cached,
// leaving that rare case on the unchanged slow path), cube and 3D need their
// own type.
// ---------------------------------------------------------------------------
// Fills `w` (and `info`, for a non-texel type) with a write of HWVK's 16-byte
// zeroed dummy for one buffer resource the draw/dispatch paths have no binder
// for. False when the dummy (or the view that type needs) failed to create.
// pTexelBufferView names the HWVK member, whose address is stable.
static bool r5_write_dummy_buffer(const VK_BufferBind& bb, VkDescriptorBufferInfo& info, VkWriteDescriptorSet& w)
{
	w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
	w.dstBinding = bb.binding;
	w.descriptorCount = 1;
	w.descriptorType = bb.type;
	switch (bb.type)
	{
	case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
	case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:
	{
		//	The view's format numeric type must match the shader's Sampled Type
		//	(bb.elem, from reflection): one float view for Buffer<float*>, an
		//	R32_UINT view for Buffer<uint*>, an R32_SINT one for Buffer<int*>.
		//	The same view serves the uniform and the storage descriptor type -
		//	the buffer carries both usages.
		const VkBufferView* view;
		switch (bb.elem)
		{
		case R5_VK_ELEM_UINT: view = &HWVK.dummy_texel_view_uint; break;
		case R5_VK_ELEM_SINT: view = &HWVK.dummy_texel_view_sint; break;
		default:
			view = (VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER == bb.type) ? &HWVK.dummy_texel_view_uniform
			                                                              : &HWVK.dummy_texel_view_storage;
			break;
		}
		w.pTexelBufferView = view;
		return VK_NULL_HANDLE != *view;
	}
	default:
		info = {HWVK.dummy_buffer, 0, VK_WHOLE_SIZE};
		w.pBufferInfo = &info;
		return VK_NULL_HANDLE != HWVK.dummy_buffer;
	}
}

// ---------------------------------------------------------------------------
// Live texel buffers. The shader bus (r5_bus_buffers.cpp, xrRenderPC_R5, which
// this layer cannot include) registers a resolver; the draw and dispatch paths
// ask it for the VkBufferView behind each Buffer<T> / RWBuffer<T> binding
// before falling back to HWVK's dummy view. The answer is a function of the
// bound alias CTexture's name, the declaring name and the binding's shape, so
// the resolver owns every naming rule ($user$busbuf_<id>, $user$busbufu_<id>,
// bus_<id>).
// ---------------------------------------------------------------------------
static VK_TexelBufferResolver s_texel_resolver = nullptr;

void vk_set_texel_buffer_resolver(VK_TexelBufferResolver fn)
{
	s_texel_resolver = fn;
}

// TRUE with `out` filled when the resolver has a live view for this binding.
// `bound` is the CTexture the blender recorded at the binding's slot (null for
// none); a name-only lookup still runs when it is null.
static bool r5_resolve_texel_bind(const VK_BufferBind& bb, const CTexture* bound, VK_TexelBufferBinding& out)
{
	out = VK_TexelBufferBinding();
	if (!s_texel_resolver ||
	    (VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER != bb.type && VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER != bb.type))
		return false;
	if (!s_texel_resolver(bound ? bound->cName.c_str() : nullptr, bb.name.c_str(), bb.type, bb.elem,
	                      bb.components, out) ||
	    VK_NULL_HANDLE == out.view)
	{
		out = VK_TexelBufferBinding();
		return false;
	}
	return true;
}

// TRUE for a binding the shader bus owns: the lane alias the blender bound
// ($user$busbuf_<id> / $user$busbufu_<id>) or the declaring name bus_<id>, the
// two spellings the resolver (r5_bus_buffers.cpp bus_buffer_resolve) accepts.
// Such a binding that resolves to nothing is an empty lane, not a missing binder.
static bool r5_is_bus_buffer_bind(const VK_BufferBind& bb, const CTexture* bound)
{
	return (bound && 0 == strncmp(bound->cName.c_str(), "$user$busbuf", 12)) ||
	       0 == strncmp(bb.name.c_str(), "bus_", 4);
}

// Fills `w` for one buffer bind with the live view when the resolver has one
// (the view is copied into `view_slot`, whose address the write names), else
// with the dummy. `live` carries the fingerprint (zero for the dummy).
static bool r5_write_buffer_bind(const VK_BufferBind& bb, const CTexture* bound, VkDescriptorBufferInfo& info,
                                 VkBufferView& view_slot, VkWriteDescriptorSet& w, VK_TexelBufferBinding& live)
{
	if (r5_resolve_texel_bind(bb, bound, live))
	{
		w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
		w.dstBinding = bb.binding;
		w.descriptorCount = 1;
		w.descriptorType = bb.type;
		view_slot = live.view;
		w.pTexelBufferView = &view_slot;
		return true;
	}
	return r5_write_dummy_buffer(bb, info, w);
}

static bool r5_view_type_fits_dim(u32 view_type, u16 dim)
{
	switch (dim)
	{
	case R_constant::VK_DIM_CUBE: return VK_IMAGE_VIEW_TYPE_CUBE == view_type;
	case R_constant::VK_DIM_3D: return VK_IMAGE_VIEW_TYPE_3D == view_type;
	default: return VK_IMAGE_VIEW_TYPE_2D == view_type || VK_IMAGE_VIEW_TYPE_2D_ARRAY == view_type;
	}
}

//	Fast hits / fills / -dxdebug audit results. File-local: read only by the
//	per-second -dxdebug line in the elision pulse.
static u32 s_view_cache_hits = 0, s_view_cache_fills = 0;
static u32 s_view_cache_audits = 0, s_view_cache_audit_bad = 0;

// ---------------------------------------------------------------------------
// Descriptor ASSEMBLY cache. VK_DrawStateCache above elides the PUSH when an
// assembled list matches what is already recorded into this command buffer -
// but only after rebuilding the list from scratch to know that. The two walks
// that build it (PrepareDrawVK's constants block, then its
// textures-and-samplers block) would otherwise run on every prep call,
// thousands a frame, whether or not the push that follows is elided.
//
// This cache sits in FRONT of that: it remembers the list the last walk
// built and, when every input the walk reads is proven unchanged, hands the
// same list back without re-running either walk - skipping the constant
// ring upload decision, the texture-view/sampler resolution and the struct
// building, not merely the push.
//
// Correctness argument - every input the two walks (the `assemble` lambda
// inside PrepareDrawVK) read, so nothing below may claim "unchanged" without
// re-checking every one of these on every draw:
//   1. ctable->m_VKBlocks              - which cbuffer slots the bound
//                                         shader declares. Pure function of
//                                         the ctable pointer: CBackend::
//                                         set_Constants (vkR_Backend_Runtime.h)
//                                         early-returns when the same ctable
//                                         rebinds, so this list - and each
//                                         block's ActiveSize() (dependency 2)
//                                         - cannot change while `ctable`
//                                         holds the same pointer.
//   2. m_aStageConstants[bt][index]    - CBackend's ACTIVE POINTER for one
//      .Changed()/.RingFrame()/          declared cbuffer slot, reseated by
//      .RingSize()/.ActiveSize()/        set_Constants onto the CURRENTLY
//      .RingBuffer()/.RingOffset()       bound table's OWN vk_block_record::
//                                         shadow (r_constants.h) - never
//                                         shared with any other table.
//                                         Dependency 1 already proves the
//                                         pointer cannot move while `ctable`
//                                         is unchanged, so what this clean-
//                                         check re-tests is the SHADOW'S OWN
//                                         Changed()/RingFrame()/RingSize()
//                                         triple - whether THIS shader's own
//                                         bytes still sit at the ring offset
//                                         they were last uploaded to, since
//                                         a redraw of the same shader can
//                                         still have re-set a constant
//                                         (Changed() true again) or lost its
//                                         ring slice to a new frame
//                                         (RingFrame() stale) - and separately
//                                         compares the live (buffer, offset,
//                                         size) triple against the cached
//                                         VkDescriptorBufferInfo byte for
//                                         byte, belt and suspenders against
//                                         exactly that.
//   3. pso.samplers (*VK_SamplerBind)  - which texture/sampler slots the
//                                         shader declares, and their
//                                         (stage, slot, type) triples. Pure
//                                         function of the ctable, resolved
//                                         once in VK_PipelineManager and
//                                         handed back by pointer - part of
//                                         the cache key (way.samplers ==
//                                         pso.samplers), same as ctable.
//   4. textures_ps/vs/gs/hs/ds/cs[slot]- the CTexture* each SAMPLED_IMAGE
//                                         binding resolves to off CBackend.
//                                         Written by CBackend::set_Texture
//                                         (a real change only) and zeroed by
//                                         CBackend::Invalidate, called from
//                                         OnFrameBegin/OnFrameEnd twice a
//                                         frame - all three in shared backend
//                                         code this cache cannot hook. It
//                                         instead RE-READS the live slot
//                                         every draw via the same
//                                         find_texture lookup the walk uses,
//                                         and compares it against the value
//                                         the cached entry was built from -
//                                         a fingerprint, not a notified
//                                         generation, so there is nothing for
//                                         it to miss: the value it trusts IS
//                                         the live value.
//   5. CTexture::surface_get_for_bind() - the resolved slot's VkImage,
//                                         re-read fresh every draw even when
//                                         the CTexture* pointer (4) is
//                                         unchanged, so a texture mutated in
//                                         place (stream/resize keeping the
//                                         same CTexture object) still
//                                         invalidates the entry. The handle
//                                         alone is not enough: the allocator
//                                         may hand a recreated target the
//                                         VkImage value its predecessor had,
//                                         so the entry also keeps the
//                                         texture's vk_view_token(), which
//                                         every pSurface write (surface_set,
//                                         hence every render-target
//                                         recreate) moves even when the
//                                         handle compares equal.
//   6. state->samplers[stage][slot]    - the VkSampler each SAMPLER binding
//      (state == CBackend::state, cast   resolves to. Not re-read at all:
//      to vkState*)                      `state` is already part of the
//                                         cache key (way.state ==
//                                         draw_state) and, unlike a texture,
//                                         a vkState's sampler array is
//                                         filled once by InitSamplers at
//                                         Create and rewritten after only by
//                                         VK_RefreshStateSamplers (vkState.cpp),
//                                         which r5_sync_sampler_generation
//                                         runs on an r__tf_aniso/r__tf_mipbias
//                                         change and which invalidates this
//                                         whole cache via sampler_generation
//                                         - so an unchanged pointer plus an
//                                         unchanged generation proves an
//                                         unchanged handle, and re-deriving
//                                         it would only waste the cheap
//                                         array read it saves.
//   7. pso.layout                      - which descriptor set layout the
//                                         writes are pushed against; part of
//                                         the cache key together with
//                                         ctable and samplers (both already
//                                         imply it - GetLayout builds all
//                                         three from the same ctable - but
//                                         the actual enforcement of "a
//                                         pipeline bind drops the push
//                                         memo" is VK_DrawStateCache::
//                                         desc_valid above; this cache only
//                                         has to agree with it, not
//                                         duplicate it).
//   8. The two name-driven fallbacks   - find_texture returning null and
//      (r5_resources()->FindTexture,     falling back to
//      the s_tonemap hack)               r5_resources()->FindTexture(s.name)
//                                         / "$user$tonemap". Both consult
//                                         the resource manager's registry.
//                                         A texture can register under a
//                                         watched name between two draws
//                                         with the CBackend slot staying
//                                         null throughout, so the registry
//                                         carries a generation
//                                         (CResourceManager::
//                                         TextureRegistryGen, bumped under
//                                         creationGuard on every insert and
//                                         erase). Any entry that took this
//                                         path is marked `name_fallback`
//                                         with the generation read BEFORE
//                                         its lookup; the cached result
//                                         (a texture or null) stays valid
//                                         only while the slot is still
//                                         null, the generation is
//                                         unchanged, and the resolved
//                                         texture's surface is unchanged.
//
// Not a dependency, and deliberately absent above: dynamic state (viewport/
// scissor/cull/depth/stencil - VK_DrawStateCache's own slots), vertex/index
// buffer bindings, and the pipeline HANDLE itself - none of them feed a
// VkWriteDescriptorSet.
//
// PER-PART VALIDITY: every fingerprint listed above is still re-checked, but a
// MISS invalidates only its own half of the list. Ring offsets (dependency 2)
// move on the large majority of draws - the constant ring restarts every
// frame and most shaders write at least one changed constant a frame - so one
// flag covering both halves would cap the cache at the draws where NOTHING
// changed, which is exactly the push-elision rate: a clean assembly is a
// prerequisite for a matching push and can never be better than it. The two
// halves validate independently:
//   - A buffer entry (dependency 2) is refreshed from its live shadow every
//     draw - never fingerprint-compared against a stale cached value, so it
//     can never itself force a rebuild. This still produces the exact byte
//     sequence a full assemble() would: the write struct's pBufferInfo
//     already points at this entry's slot in the persistent `buffers` array
//     (set once, when the entry was first appended), so overwriting that
//     slot's contents - buffer/offset/range read fresh off the shadow,
//     through the identical upload-or-not branch assemble()'s own buffer
//     loop uses - is observationally identical to rebuilding the write from
//     nothing. There is no cached buffer VALUE to go stale, only a cached
//     BINDING (shadow pointer, dstBinding, descriptorType), and dependency
//     1 already proves that binding cannot change while `same_shader` holds.
//   - An image/sampler entry (dependencies 3-8) is validated in full. On a
//     `same_shader` draw a miss - texture identity, surface, or a stale
//     name-fallback result - re-resolves ONLY the missed SAMPLED_IMAGE
//     entries in place (assemble()'s PARTIAL MODE: the same per-entry code a
//     full walk runs, so the view lookup and its dim check are unchanged,
//     MarkUsedThisFrame still fires, and dc.writes[i].pImageInfo keeps
//     pointing at dc.images[i]); the buffer entries are refreshed as always.
//     A shader change, or a partial walk that does not land on the cached
//     entry count, falls back to a full assemble().
//
// dxdebug VERIFICATION MODE, SAMPLED: a draw that avoided a full assemble()
// may additionally re-run the real walk into scratch storage and memcmp it
// against the list about to be reused. Doing that on every such draw costs
// back exactly what the cache saves, and it sits inside `prep`'s own QPC
// bracket, so it is sampled at 1-in-64 (R5_DescAuditSampleMask): against
// millions of draws a session, a systematic fingerprint miss still surfaces
// within seconds at far less distortion. The audit's own cost is timed
// separately - one CPU::QPC() pair, taken only on an audited draw, accumulated
// into the file-scope s_desc_audit_ticks - so vk_submit_draw's report can
// subtract it back out of `prep` and print it as its own field, leaving `prep`
// readable as real assembly cost even under -dxdebug. Compare-only: it changes
// no CBackend or GPU state beyond what the fast path's own re-tested
// Changed()/RingFrame() conditions (dependency 2) and live
// find_texture()/surface_get_for_bind() reads (dependencies 4/5) already guarantee
// are a no-op. Zero `stale` across a capture is this cache's own evidence that
// dependencies 1-8 are the complete list; a nonzero count means they are not,
// and that draw is wrong for as long as the bad entry survives.
//
// 4 WAYS (4B-P3). What is cached is the HOST-SIDE write list (the
// VkWriteDescriptorSet array plus the buffer/image infos it points into), not
// a VkDescriptorSet: a shader of <= maxPushDescriptors bindings is pushed
// (vkCmdPushDescriptorSet copies the writes at record time), and a Set-0
// fallback layout (pso.set0) takes a FRESH set from FrameLoopVK.AllocSet0 on
// every push-memo miss and rewrites dstSet in the list in place. So no cached
// object outlives a frame slot's descriptor pool or can be read by the GPU
// while rewritten - there is no pooled set in the cache to protect.
// The single slot above thrashed whenever the draw order alternated between a
// few shaders (A B A B ...): every switch was a full assemble. The cache is
// now R5_DescWays self-contained ways (s_desc_ways), true-LRU, each one exactly the
// old single slot (own arrays, own pBufferInfo/pImageInfo targets, so
// switching ways moves no data). A key hit on the most recently used way
// behaves exactly as before. A key hit on another way (a "restore") runs
// the SAME per-entry validation as above on the way's list, so dependencies
// 2/4/5/8 are re-read live; three more guards cover what a longer-dormant list
// could additionally miss:
//   - Pointer/handle recycling: the key holds raw pointers (ctable, samplers,
//     state) and a VkPipelineLayout, and the entries hold CBackend shadow
//     pointers. PipelineManagerVK.PurgeEpoch() moves when a module is retired
//     or the layout table is cleared (level unload, which destroys the
//     ctables, pipeline layouts and - next to it - the textures); every way is
//     dropped when it moves. A way is also dropped once it has gone unused for
//     more than R5_DescWayMaxAgeFrames frames, which bounds how long any
//     recycled texture/view handle could be compared against an old list.
//   - Dependency 6 on a restore: the VkSampler of every SAMPLER entry is
//     re-read from the live state (cheap: a handful of array reads, restores
//     only), instead of trusting pointer identity of `state` across draws
//     that touched other states in between.
//   - The audit samples restores at 1-in-8 (on top of the ordinary 1-in-64)
//     and a restore whose audit disagrees is logged as an error and counted
//     (s_desc_cache_stale, the `stale` field of the `VK desc cache` line).
// Not cached either way, as before: ring offsets (refreshed every draw).
// ---------------------------------------------------------------------------
//	Way headers, split out of VK_DescAssemblyCache. A lookup probes every way's
//	key, LRU stamp and age; with those inside the multi-KB payload each probe
//	landed on another cache line. Here they are one contiguous array under 1 KB,
//	so a full probe touches a few lines. Index k describes s_desc_ways[k]; the two
//	are always used together.
struct VK_DescWayHeader
{
	//	Cache key: which shader (and pipeline layout) the list below was
	//	built for. A miss on any of the four is a different shader by
	//	construction, and the list is rebuilt from nothing.
	const R_constant_table* ctable = nullptr;
	const xr_vector<VK_SamplerBind>* samplers = nullptr;
	const vkState* state = nullptr;
	VkPipelineLayout layout = VK_NULL_HANDLE;
	//	s_sampler_sweep_gen at build time. A sampler entry is never re-read
	//	(dependency 6), so a sweep that rewrote state->samplers in place has to
	//	invalidate the whole list instead.
	u32 sampler_generation = 0;
	//	FALSE until the first successful assembly - same "nothing may be
	//	trusted yet" contract VK_DrawStateCache::primed/desc_valid use.
	BOOL valid = FALSE;
	//	LRU stamp (s_desc_hdr): written when this way stops being the most
	//	recently used one.
	u64 stamp = 0;
	//	Age: the frame this way last served a draw.
	u32 last_frame = 0;
};

//	Field-wise VkDescriptorImageInfo compare (the struct has 4 padding bytes).
static inline bool r5_image_info_equal(const VkDescriptorImageInfo& a, const VkDescriptorImageInfo& b)
{
	return a.imageView == b.imageView && a.sampler == b.sampler && a.imageLayout == b.imageLayout;
}

struct VK_DescAssemblyCache
{
	//	The list itself: storage the cached VkWriteDescriptorSet entries'
	//	pBufferInfo/pImageInfo point into. It has to outlive the draw that
	//	built it, since a later clean draw reuses it untouched.
	u32 write_count = 0;
	VkDescriptorBufferInfo buffers[R5_MaxDescriptorWrites];
	VkDescriptorImageInfo images[R5_MaxDescriptorWrites];
	//	Storage for the VkBufferView a live texel-buffer write names
	//	(pTexelBufferView == &views[i]); set once with the entry, like images.
	VkBufferView views[R5_MaxDescriptorWrites];
	VkWriteDescriptorSet writes[R5_MaxDescriptorWrites];

	//	One fingerprint per entry in writes[0..write_count), same order,
	//	naming exactly the live inputs that produced it - dependencies 2 and
	//	4/5/6/8 above. Re-checked in full every draw before an image/sampler
	//	entry is trusted, or refreshed unconditionally for a buffer entry;
	//	see PrepareDrawVK's per-part validity block.
	struct Entry
	{
		BOOL is_buffer = FALSE;
		//	--- constant-buffer entry (dependency 2) ---
		//	Stable for as long as `ctable` (the cache key) is cached: this IS
		//	the currently bound table's own vk_block_record::shadow address
		//	(r_constants.h), which does not move while that table stays
		//	alive and bound - m_VKBlocks is only ever appended to during
		//	parse_vk/merge, both long finished by the time a table is handed
		//	to set_Constants for drawing.
		VK_ConstantBufferShadow* shadow = nullptr;
		//	--- texture/sampler entry (dependencies 3/4/5/6/8) ---
		u8 stage = 0;
		u8 slot = 0;
		VkDescriptorType type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
		CTexture* texture = nullptr;      // raw find_texture() result at build time; SAMPLED_IMAGE only
		VkImage surface = VK_NULL_HANDLE; // resolved from `texture` at build time; SAMPLED_IMAGE only
		//	CTexture::vk_view_token() as of this entry's build, read BEFORE the surface
		//	(texture non-null only). A recycled VkImage value cannot hide a surface write:
		//	every one moves the token. The token this entry's own view-cache fill produces
		//	is folded in at build time (assemble), so only a later write mismatches.
		u32 view_token = 0;
		BOOL name_fallback = FALSE;       // dependency 8 fired for this entry (slot was null at build; see below)
		//	r5_resources()->TextureRegistryGen() read BEFORE the name lookup that
		//	produced `texture`/`surface` (only meaningful when name_fallback). The
		//	fallback result stays valid while the CBackend slot is still null AND the
		//	registry generation still matches this AND the resolved texture's surface
		//	is unchanged. A null `texture` is a cached "no such registered texture".
		u64 name_fallback_reg_gen = 0;
		//	D1 attribution only (see VK_DrawStats::descriptor_full_rebuild_rt_generation) -
		//	not read by the clean-check above, so stamping/reading these never
		//	changes full_rebuild. Sampled once, in assemble(), the same moment
		//	`surface` is captured: `rt_generation_at_build` is only meaningful
		//	when `surface_is_rt` is TRUE.
		BOOL surface_is_rt = FALSE;
		u32 rt_generation_at_build = 0;
		//	--- texel-buffer SRV entry (dependency 9) ---
		//	The VK_BufferBind of a graphics Buffer<T> binding (null for every
		//	other entry), with the view and creation token the resolver answered
		//	at build time. A buffer's create, resize and recreate each move the
		//	token (a recycled VkBufferView handle compares equal otherwise), so
		//	the clean-check re-resolves and compares both every draw; (stage,
		//	slot) above name the CBackend slot whose alias CTexture it reads.
		const VK_BufferBind* bind = nullptr;
		VkBufferView texel_view = VK_NULL_HANDLE;
		u64 texel_token = 0;
	};
	Entry entries[R5_MaxDescriptorWrites];
};
//	Way count. 16 thrashed on a live l05_bar run (every miss evicted a still-usable way:
//	`VK desc cache: hits 11754 misses 3169 (78.8%) evicted 3169` per second), i.e. the
//	per-frame set of distinct (ctable, samplers, state, layout) keys exceeded the ways.
//	Cost of a way: roughly 14 KB of static storage (R5_MaxDescriptorWrites writes + buffer/
//	image/view infos + entry fingerprints; ~0.9 MB at 64 ways, default-initialised at startup)
//	and 56 bytes of header.
//	Lookup cost: the probe loop runs only when the most recently used way did not match, walks
//	the contiguous 56-byte headers (R5_DescWays * 56 B = 3.5 KB at 64) and stops at the first
//	key match; a miss walks all of them (~64 compares, well under 1 us) and is followed by a
//	full assemble that costs far more. Nothing else depends on the count: the key, the
//	LRU stamps, the age cut-off and the purge-epoch invalidation are per way.
static constexpr u32 R5_DescWays = 64;
//	A way unused for more than this many frames is dropped at lookup. Texture and
//	view retirement is frame-delayed, and a dormant list names handles that were
//	live when it was built: this bounds the window in which a recycled handle
//	could be compared against it. Ways of the working set are touched every frame.
static constexpr u32 R5_DescWayMaxAgeFrames = 2;
static VK_DescAssemblyCache s_desc_ways[R5_DescWays];
static VK_DescWayHeader s_desc_hdr[R5_DescWays];
static u32 s_desc_mru = 0;               // way that served the previous draw
static u64 s_desc_way_clock = 0;         // LRU clock, ticks on every most-recently-used change
static u64 s_desc_ways_purge_epoch = 0;  // PipelineManagerVK.PurgeEpoch() the ways were built under

//	Window counters for the `VK desc cache` line. Lookups happen only on a draw whose
//	most recently used way did not match: `hits` found the key in another way,
//	`misses` did not (full assemble into a victim), `evicted` = misses whose victim
//	held a live list, `stale` = audited hits (restores) the audit found out of date.
static u32 s_desc_cache_hits = 0, s_desc_cache_misses = 0, s_desc_cache_evicted = 0;
static u32 s_desc_cache_stale = 0, s_desc_cache_hit_audits = 0;
//	Audited lists whose only difference was a texture that finished streaming in between this
//	draw's validation and the audit's own re-resolve (see PrepareDrawVK's audit); window counter.
static u32 s_desc_cache_stream_race = 0;

static void r5_desc_ways_invalidate()
{
	for (VK_DescWayHeader& w : s_desc_hdr)
		w.valid = FALSE;
}

//	Audit sampling: free-running, persists across draws - see PrepareDrawVK's
//	dxdebug verification block for why 1-in-64 still catches a real dependency
//	miss within seconds against millions of draws a session, and why the audit's
//	own cost has to be pulled out from under `prep`'s bracket to keep prep
//	readable as real assembly cost. s_desc_audit_ticks is a window total, read
//	and zeroed by vk_submit_draw's split report exactly like
//	s_split_prep_ticks/s_split_cmd_ticks there; it lives at file scope rather
//	than as a local static because both functions need it.
enum { R5_DescAuditSampleMask = 63 }; // 1 in 64 (2^6) of the draws that avoid a full assemble()
static u32 s_desc_audit_counter = 0;
static u64 s_desc_audit_ticks = 0;

//	4A-0a bone-count histogram, fed by CSkeletonX::_Render (shared
//	SkeletonX.cpp, under USE_VK) once per skinned draw. Class 0 = PHASE_NORMAL,
//	class 1 = every other phase (shadow maps). Buckets: <=8 <=16 <=24 <=32 <=48
//	<=65 >65 - 65 is the stack-chunk size of the bulk palette write.
struct VK_SkinBoneHist
{
	enum { Buckets = 7 };
	std::atomic<u32> calls[2][Buckets];
	std::atomic<u64> bones[2];
	VK_SkinBoneHist()
	{
		// std::atomic arrays cannot take `= {}` under MSVC (C2280); see VK_QueueLockStats.
		for (auto& row : calls)
			for (auto& c : row)
				c.store(0, std::memory_order_relaxed);
		for (auto& b : bones)
			b.store(0, std::memory_order_relaxed);
	}
};
static VK_SkinBoneHist s_skin_bone_hist;

void vk_note_skin_bones(u32 bone_count, bool normal_phase)
{
	const u32 cls = normal_phase ? 0u : 1u;
	const u32 b = bone_count <= 8 ? 0u : bone_count <= 16 ? 1u : bone_count <= 24 ? 2u
	    : bone_count <= 32 ? 3u : bone_count <= 48 ? 4u : bone_count <= 65 ? 5u : 6u;
	s_skin_bone_hist.calls[cls][b].fetch_add(1, std::memory_order_relaxed);
	s_skin_bone_hist.bones[cls].fetch_add(bone_count, std::memory_order_relaxed);
}

//	5A-0a skinned-draw probe (-dxdebug only): what one skinned draw costs in
//	ConstantRingVK, how much of the declared palette it writes, how submeshes of
//	one skeleton share (or do not share) the palette. CSkeletonX::_Render (shared
//	SkeletonX.cpp, under USE_VK) brackets exactly one RCache.Render with
//	vk_skin_probe_begin/_end; while the bracket is open (`active`) vk_submit_draw
//	measures the ring bytes PrepareDrawVK consumed and the two constant-block
//	Alloc sites report their block size. Everything is render-thread state: plain
//	counters, one fixed table, no heap after start. class 0 = PHASE_NORMAL,
//	class 1 = every other phase (shadow maps), the same split as s_skin_bone_hist.
//
//	Per-frame submesh table: key = (CKinematics*, class), valid for the frame in
//	`cur_frame`. A frame change folds the finished frame into the window counters
//	and frees every slot; a draw whose probe run (R5_SkinProbes slots) is full
//	is counted in table_overflow and skipped by the table only. `run_*` tracks
//	consecutive skinned draws of one parent, which is one skeleton in one pass
//	(sun cascades, local lights and the scene each draw the skeleton again, so
//	the per-frame table sums them while a run does not).
//
//	R5_SkinArrayBytes: GAMMA's r3/skin.h declares sbones_array[256-22] (and
//	sbones_array_prev) as float4 globals that DXC folds into $Globals; the figure
//	is the declared size of ONE such array, `blk` below is what the draw really
//	copied, so a wrong constant shows up as blk < declared.
enum { R5_SkinTable = 512, R5_SkinProbes = 8 };
static const u32 R5_SkinArrayBytes = (256 - 22) * 16;

struct R5SkinSlot
{
	const void* parent;
	u32 cls;
	u32 draws;
	u32 last_time;
	u32 distinct;
};

struct R5SkinWin
{
	u32 draws[2], reached[2], ring_draws[2], submit_skipped;
	u64 ring_bytes[2], blk_bytes[2], written_bytes[2], declared_bytes[2], bones_uploaded[2], bones_used[2];
	u32 remapped, direct;
	u32 tbl_draws, table_overflow, ucalc_values, time_changed_parents;
	u32 skels[2], sub_sum[2], sub_max[2];
	u32 run_count[2], run_draws[2], run_max[2];
	u32 skin_frames;
};

struct R5SkinProbe
{
	R5SkinSlot slots[R5_SkinTable];
	u32 cur_frame;
	u32 win_frame0;
	// The draw in flight.
	bool active;
	u32 cls;
	u32 blk_max;
	// The run in progress.
	const void* run_parent;
	u32 run_cls;
	u32 run_len;
	R5SkinWin w;
};
static R5SkinProbe s_skin;

static void r5_skin_close_run()
{
	R5SkinProbe& P = s_skin;
	if (!P.run_len)
		return;
	++P.w.run_count[P.run_cls];
	P.w.run_draws[P.run_cls] += P.run_len;
	if (P.run_len > P.w.run_max[P.run_cls])
		P.w.run_max[P.run_cls] = P.run_len;
	P.run_len = 0;
}

static void r5_skin_fold_frame()
{
	R5SkinProbe& P = s_skin;
	bool any = false;
	for (R5SkinSlot& s : P.slots)
	{
		if (!s.parent)
			continue;
		any = true;
		++P.w.skels[s.cls];
		P.w.sub_sum[s.cls] += s.draws;
		if (s.draws > P.w.sub_max[s.cls])
			P.w.sub_max[s.cls] = s.draws;
		if (s.distinct > 1)
			++P.w.time_changed_parents;
		s.parent = nullptr;
	}
	if (any)
		++P.w.skin_frames;
}

void vk_skin_probe_begin(const void* parent, u32 ucalc_time, u32 bone_count, u32 used_bones, bool normal_phase,
                         u32 arrays_declared, bool prev_written, bool remapped)
{
	R5SkinProbe& P = s_skin;
	const u32 cls = normal_phase ? 0u : 1u;
	if (Device.dwFrame != P.cur_frame)
	{
		r5_skin_fold_frame();
		P.cur_frame = Device.dwFrame;
	}
	P.active = true;
	P.cls = cls;
	P.blk_max = 0;

	R5SkinWin& w = P.w;
	++w.draws[cls];
	w.bones_uploaded[cls] += bone_count;
	w.bones_used[cls] += used_bones;
	// 3 float4 rows (48 B) per bone, once for the current palette and once more for the previous one.
	w.written_bytes[cls] += u64(bone_count) * 48u * (prev_written ? 2u : 1u);
	w.declared_bytes[cls] += u64(arrays_declared) * R5_SkinArrayBytes;
	if (remapped)
		++w.remapped;
	else
		++w.direct;

	if (parent != P.run_parent || cls != P.run_cls)
	{
		r5_skin_close_run();
		P.run_parent = parent;
		P.run_cls = cls;
	}
	++P.run_len;

	const u32 h = u32((reinterpret_cast<uintptr_t>(parent) >> 4) * 2654435761u) + cls * 40503u;
	R5SkinSlot* slot = nullptr;
	for (u32 i = 0; i < R5_SkinProbes; ++i)
	{
		R5SkinSlot& s = P.slots[(h + i) & (R5_SkinTable - 1)];
		if (!s.parent)
		{
			s.parent = parent;
			s.cls = cls;
			s.draws = 0;
			s.last_time = ucalc_time;
			s.distinct = 0;
			slot = &s;
			break;
		}
		if (s.parent == parent && s.cls == cls)
		{
			slot = &s;
			break;
		}
	}
	if (!slot)
	{
		++w.table_overflow;
		return;
	}
	++slot->draws;
	++w.tbl_draws;
	if (1 == slot->draws || slot->last_time != ucalc_time)
	{
		slot->last_time = ucalc_time;
		++slot->distinct;
		++w.ucalc_values;
	}
}

void vk_skin_probe_end()
{
	R5SkinProbe& P = s_skin;
	if (!P.active)
		return;
	P.w.blk_bytes[P.cls] += P.blk_max;
	P.active = false;
}

//	The two constant-block Alloc sites in PrepareDrawVK call this with the block
//	size they just copied; the largest one of a skinned draw is its VS $Globals.
static inline void r5_skin_note_block(u32 bytes)
{
	if (s_skin.active && bytes > s_skin.blk_max)
		s_skin.blk_max = bytes;
}

static void r5_skin_note_submit(bool prepared, u64 ring_bytes)
{
	R5SkinProbe& P = s_skin;
	++P.w.reached[P.cls];
	P.w.ring_bytes[P.cls] += ring_bytes;
	if (ring_bytes)
		++P.w.ring_draws[P.cls];
	if (!prepared)
		++P.w.submit_skipped;
}

//	One 'VK skin probe:' line per window that held a skinned draw, then reset the
//	window (the running Set-0 maxima come from vkPipeline.cpp and never reset).
static void r5_skin_probe_flush()
{
	R5SkinProbe& P = s_skin;
	const R5SkinWin& w = P.w;
	const u32 frames = (Device.dwFrame > P.win_frame0) ? (Device.dwFrame - P.win_frame0) : 1u;
	P.win_frame0 = Device.dwFrame;
	if (w.draws[0] + w.draws[1])
	{
		auto dv = [](double a, double b) { return b > 0.0 ? a / b : 0.0; };
		const double f = double(frames);
		const VK_Set0BindingProbe s0 = vk_set0_binding_probe();
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK skin probe: draws/f normal=%.1f smap=%.1f reached=%u/%u skipped=%u | "
		    "skel/f normal=%.1f smap=%.1f, submeshes/skel avg normal=%.2f smap=%.2f max normal=%u smap=%u, "
		    "per-pass run avg normal=%.2f smap=%.2f max normal=%u smap=%u, table overflow=%u | "
		    "ring B/draw normal=%.0f smap=%.0f, KB/f normal=%.1f smap=%.1f, blk B/draw normal=%.0f smap=%.0f, "
		    "%u/%u draws allocated | bone B/draw written normal=%.0f smap=%.0f declared normal=%.0f smap=%.0f "
		    "(written/declared %.1f%%/%.1f%%, used/uploaded bones %.1f%%/%.1f%%) | "
		    "palette remapped=%u direct=%u | ucalc distinct=%u of %u tracked draws, skeleton-frames changed=%u of %u | "
		    "set0 skin max=%u layouts=%u ge28=%u over-push=%u, all max=%u layouts=%u ge28=%u over-push=%u, "
		    "push limit=%u write cap=%u | %u skin frames of %u",
		    dv(double(w.draws[0]), f), dv(double(w.draws[1]), f), w.reached[0], w.reached[1], w.submit_skipped,
		    dv(double(w.skels[0]), f), dv(double(w.skels[1]), f),
		    dv(double(w.sub_sum[0]), double(w.skels[0])), dv(double(w.sub_sum[1]), double(w.skels[1])),
		    w.sub_max[0], w.sub_max[1],
		    dv(double(w.run_draws[0]), double(w.run_count[0])), dv(double(w.run_draws[1]), double(w.run_count[1])),
		    w.run_max[0], w.run_max[1], w.table_overflow,
		    dv(double(w.ring_bytes[0]), double(w.draws[0])), dv(double(w.ring_bytes[1]), double(w.draws[1])),
		    dv(double(w.ring_bytes[0]) / 1024.0, f), dv(double(w.ring_bytes[1]) / 1024.0, f),
		    dv(double(w.blk_bytes[0]), double(w.draws[0])), dv(double(w.blk_bytes[1]), double(w.draws[1])),
		    w.ring_draws[0], w.ring_draws[1],
		    dv(double(w.written_bytes[0]), double(w.draws[0])), dv(double(w.written_bytes[1]), double(w.draws[1])),
		    dv(double(w.declared_bytes[0]), double(w.draws[0])), dv(double(w.declared_bytes[1]), double(w.draws[1])),
		    100.0 * dv(double(w.written_bytes[0]), double(w.declared_bytes[0])),
		    100.0 * dv(double(w.written_bytes[1]), double(w.declared_bytes[1])),
		    100.0 * dv(double(w.bones_used[0]), double(w.bones_uploaded[0])),
		    100.0 * dv(double(w.bones_used[1]), double(w.bones_uploaded[1])),
		    w.remapped, w.direct, w.ucalc_values, w.tbl_draws, w.time_changed_parents,
		    w.skels[0] + w.skels[1],
		    s0.skin_max, s0.skin_layouts, s0.skin_ge28, s0.skin_over_push,
		    s0.all_max, s0.all_layouts, s0.all_ge28, s0.all_over_push,
		    HWVK.max_push_descriptors, u32(R5_MaxDescriptorWrites), w.skin_frames, frames);
	}
	r5_skin_close_run();
	P.w = R5SkinWin{};
}

//	5A-0c: first-bind texture creation and UCalc_Mutex wait probes (-dxdebug only).
//	Two suspects for a single-visual 44 ms hitch that had no PSO build, residency
//	action or upload stall: the synchronous TexturesVK.CreatePrepared inside
//	CTexture::surface_get_for_bind_impl (kind 0), and the wait to acquire a
//	skeleton's UCalc_Mutex (kind 1; sites 0 = CSkeletonX::_Render, 1 =
//	CKinematics::CalculateBones, 2 = CKinematics::Bone_GetAnimPos). Either can
//	run off the render thread (the bones task, the game task, a loader), so the
//	counters are relaxed atomics, and the one-event-line budget is a shared
//	4-per-second cap. A window is count, total, max and count over 2 ms.
enum { R5_SpikeCreatePrepared = 0, R5_SpikeUCalc = 1, R5_SpikeKinds = 2, R5_UCalcSites = 3 };

struct R5SpikeStat
{
	std::atomic<u32> n;
	std::atomic<u32> over;
	std::atomic<u64> total;
	std::atomic<u64> max;
};

struct R5SpikeProbe
{
	R5SpikeStat kind[R5_SpikeKinds];
	std::atomic<u32> site_n[R5_UCalcSites];
	std::atomic<u32> site_over[R5_UCalcSites];
};
static R5SpikeProbe s_spike;

bool vk_spike_note(u32 kind, u32 site, u64 ticks)
{
	R5SpikeStat& s = s_spike.kind[kind < R5_SpikeKinds ? kind : 0];
	const bool over = ticks >= (CPU::qpc_freq / 500); // 2 ms
	s.n.fetch_add(1, std::memory_order_relaxed);
	s.total.fetch_add(ticks, std::memory_order_relaxed);
	if (over)
		s.over.fetch_add(1, std::memory_order_relaxed);
	u64 cur = s.max.load(std::memory_order_relaxed);
	while (cur < ticks && !s.max.compare_exchange_weak(cur, ticks, std::memory_order_relaxed))
	{
	}
	if (R5_SpikeUCalc == kind && site < R5_UCalcSites)
	{
		s_spike.site_n[site].fetch_add(1, std::memory_order_relaxed);
		if (over)
			s_spike.site_over[site].fetch_add(1, std::memory_order_relaxed);
	}
	return over;
}

//	Call only when vk_spike_note returned true: `name` is the texture cName or the
//	skeleton visual's debug name (built by the caller only for such an event).
void vk_spike_event(u32 kind, u32 site, const char* name, u64 ticks)
{
	static std::atomic<u64> s_second{0};
	static std::atomic<u32> s_in_second{0};
	const u64 sec = GetTickCount64() / 1000;
	u64 cur = s_second.load(std::memory_order_relaxed);
	if (cur != sec && s_second.compare_exchange_strong(cur, sec, std::memory_order_relaxed))
		s_in_second.store(0, std::memory_order_relaxed);
	if (s_in_second.fetch_add(1, std::memory_order_relaxed) >= 4)
		return;
	const double ms = 1000.0 * double(ticks) / double(CPU::qpc_freq ? CPU::qpc_freq : 1);
	if (R5_SpikeCreatePrepared == kind)
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK spike event: CreatePrepared texture=\"%s\" tid=%u dur=%.3f ms", name ? name : "<null>",
		    u32(GetCurrentThreadId()), ms);
	else
	{
		static const char* const s_site[R5_UCalcSites] = {"render", "calcbones", "animpos"};
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK spike event: UCalc_Mutex@%s visual=\"%s\" tid=%u dur=%.3f ms",
		    s_site[site < R5_UCalcSites ? site : 0], name ? name : "<null>", u32(GetCurrentThreadId()), ms);
	}
}

//	W6-F: one event line per FrameMove client section execution over
//	EngineSectionHitchMs, naming the section (the clients/sections lines only
//	give a window's mean and max). Capped at 2 lines per second with its own
//	counter, so a hitch run cannot use up the texture/UCalc spike budget above.
//	Called by FrameMove, on its thread, after the clients ran.
void vk_engine_hitch_event(const char* label, u64 ticks, u32 frame)
{
	static std::atomic<u64> s_second{0};
	static std::atomic<u32> s_in_second{0};
	const u64 sec = GetTickCount64() / 1000;
	u64 cur = s_second.load(std::memory_order_relaxed);
	if (cur != sec && s_second.compare_exchange_strong(cur, sec, std::memory_order_relaxed))
		s_in_second.store(0, std::memory_order_relaxed);
	if (s_in_second.fetch_add(1, std::memory_order_relaxed) >= 2)
		return;
	const double ms = 1000.0 * double(ticks) / double(CPU::qpc_freq ? CPU::qpc_freq : 1);
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "VK engine hitch: %s %.2f ms frame=%u tid=%u", label ? label : "<null>", ms, frame,
	    u32(GetCurrentThreadId()));
}

//	One 'VK spike probes:' line per window with at least one sample, then reset.
static void r5_spike_probe_flush()
{
	R5SpikeProbe& S = s_spike;
	u32 n[R5_SpikeKinds], over[R5_SpikeKinds];
	u64 total[R5_SpikeKinds], mx[R5_SpikeKinds];
	for (u32 k = 0; k < R5_SpikeKinds; ++k)
	{
		n[k] = S.kind[k].n.exchange(0, std::memory_order_relaxed);
		over[k] = S.kind[k].over.exchange(0, std::memory_order_relaxed);
		total[k] = S.kind[k].total.exchange(0, std::memory_order_relaxed);
		mx[k] = S.kind[k].max.exchange(0, std::memory_order_relaxed);
	}
	u32 sn[R5_UCalcSites], so[R5_UCalcSites];
	for (u32 i = 0; i < R5_UCalcSites; ++i)
	{
		sn[i] = S.site_n[i].exchange(0, std::memory_order_relaxed);
		so[i] = S.site_over[i].exchange(0, std::memory_order_relaxed);
	}
	if (!n[0] && !n[1])
		return;
	const double km = 1000.0 / double(CPU::qpc_freq ? CPU::qpc_freq : 1);
	RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "VK spike probes: CreatePrepared n=%u over2ms=%u max=%.3f ms | UCalc_Mutex n=%u over2ms=%u max=%.3f ms | "
	    "total CreatePrepared=%.3f ms UCalc_Mutex=%.3f ms | UCalc sites n/over2ms render=%u/%u calcbones=%u/%u "
	    "animpos=%u/%u",
	    n[0], over[0], double(mx[0]) * km, n[1], over[1], double(mx[1]) * km, double(total[0]) * km,
	    double(total[1]) * km, sn[0], so[0], sn[1], so[1], sn[2], so[2]);
}

//	Wall-clock throttle shared by every periodic diagnostic (r5.h). Declared
//	rather than included: r5.h is the renderer layer above this one, and the two
//	link into the same binary.
bool r5_throttled(u32& next, u32 period_ms);

//	Console r__tf_aniso / r__tf_mipbias change: SamplerCacheVK bumps its
//	generation, and the next draw or dispatch rewrites every live vkState's
//	samplers against the new values before anything reads them. The superseded
//	VkSamplers are retired against the open frame's timeline value inside
//	VK_RefreshStateSamplers and freed here once the GPU passed it. Render
//	thread only, like every other state in this file.
static u32 s_sampler_sweep_gen = 0;
static void r5_sync_sampler_generation()
{
	const u32 gen = SamplerCacheVK.Generation();
	if (gen != s_sampler_sweep_gen)
	{
		VK_RefreshStateSamplers(gen);
		s_sampler_sweep_gen = gen;
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK samplers: states re-resolved for aniso %u bias %.2f (generation %u) | live %u",
		    SamplerCacheVK.GetMaxAnisotropy(), SamplerCacheVK.GetMipLodBias(), gen,
		    SamplerCacheVK.LiveCount());
	}
	//	Set 0 follows the same generation the sweep above just consumed: a console
	//	aniso/bias change swaps in a set whose samplers carry the new value, so the
	//	canonical samplers move with every other sampler instead of freezing at the
	//	value they were built with. One compare when nothing changed.
	SamplerCacheVK.SyncCanon(gen);
	if (SamplerCacheVK.HasRetired())
	{
		static u32 s_last_collect_frame = 0xFFFFFFFFu;
		if (Device.dwFrame != s_last_collect_frame)
		{
			s_last_collect_frame = Device.dwFrame;
			SamplerCacheVK.CollectGarbage();
		}
	}
}

void vk_sync_sampler_generation()
{
	r5_sync_sampler_generation();
}

//	-dxdebug audit of the canonical samplers (3B-3; smp_nofilter / smp_rtlinear,
//	set 0). A shader's canonical sampler is supplied by the canonical set,
//	whatever its blender or R5 pass programmed into the state; this prints, once
//	per (state, sampler), every case where that is not a no-op: a state that
//	never programmed the slot (the per-draw set used to feed the 1x
//	trilinear-wrap fallback there) or one whose min/mag/mip filter, addresses,
//	comparison, LOD range or border colour differ. W is not compared: both
//	canonical samplers sample 2D images, where it is unobservable and the R5
//	passes leave it defaulted.
//	mipLodBias and anisotropy are the console-folded values and never part of
//	the comparison. The provenance table in vkSamplerCache.cpp is the static
//	half of this; an empty log here is the live half.
static void r5_audit_canon_samplers(const VK_PipelineManager::Entry& pso, const vkState* state,
                                   LPCSTR vs_name, LPCSTR ps_name)
{
	if (!pso.canon_samplers)
		return;
	static struct { const vkState* state; u32 binding; } s_seen[96];
	static u32 s_seen_count = 0;
	for (const VK_SamplerBind& s : *pso.canon_samplers)
	{
		const VK_SamplerDesc want = r5_canon_sampler_desc(s.binding);
		const VkSampler held = (state && s.stage < R5_SS_COUNT && s.slot < R5_MAX_SAMPLER_SLOTS)
		    ? state->samplers[s.stage][s.slot] : VK_NULL_HANDLE;
		VK_SamplerDesc got;
		LPCSTR why = nullptr;
		if (VK_NULL_HANDLE == held)
			why = "its state never programmed the slot (the per-draw set fed the fallback sampler there)";
		else if (!SamplerCacheVK.Find(held, got))
			why = "its state holds a sampler the cache does not own";
		else if (got.filter != want.filter || got.addressU != want.addressU || got.addressV != want.addressV ||
		         got.comparisonFunc != want.comparisonFunc || got.minLod != want.minLod ||
		         got.maxLod != want.maxLod || got.borderColor != want.borderColor)
			why = "its state differs from the canonical sampler";
		if (!why)
			continue;
		bool seen = false;
		for (u32 i = 0; i < s_seen_count && !seen; ++i)
			seen = s_seen[i].state == state && s_seen[i].binding == s.binding;
		if (seen)
			continue;
		if (s_seen_count < u32(std::size(s_seen)))
			s_seen[s_seen_count++] = {state, s.binding};
		RendererLog(ELogCategory::Pipeline, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK canon set: '%s' (set 0 binding %u) in shader '%s': %s - the canonical sampler replaces it "
		    "[canonical filter 0x%02X addr %u/%u/%u; state filter 0x%02X addr %u/%u/%u]",
		    s.name.c_str(), s.binding, ps_name ? ps_name : (vs_name ? vs_name : "?"), why,
		    want.filter, want.addressU, want.addressV, want.addressW,
		    held ? got.filter : 0u, held ? got.addressU : 0u, held ? got.addressV : 0u, held ? got.addressW : 0u);
	}
}

//	Render-thread L1 in front of PipelineManagerVK.GetGraphics(). The per-draw
//	memo in PrepareDrawVK holds one key, so a batch alternating between shaders
//	missed it on most switches and took the manager's mutex and hash probe each
//	time. These direct-mapped slots answer those misses locally. All of them are
//	dropped when the manager's purge epoch moves: a retired module or layout can
//	come back under the same handle, and the key compares equal by value.
struct R5_PsoL1Slot
{
	VK_PipelineKey key;
	VK_PipelineManager::Entry entry;
	BOOL valid = FALSE;
};
static constexpr u32 R5_PsoL1Slots = 32;
static R5_PsoL1Slot s_pso_l1[R5_PsoL1Slots];
static u64 s_pso_l1_epoch = 0;

static u32 r5_pso_l1_index(const VK_PipelineKey& k)
{
	//	Module/state/declaration identities, then the scalar fields that separate
	//	pipelines sharing those. A collision only costs one GetGraphics call; the
	//	full key compare in r5_pso_l1_get keeps it correct.
	u64 h = u64(uintptr_t(k.vs));
	h = h * 0x9E3779B97F4A7C15ull + u64(uintptr_t(k.ps));
	h = h * 0x9E3779B97F4A7C15ull + u64(uintptr_t(k.gs));
	h = h * 0x9E3779B97F4A7C15ull + u64(uintptr_t(k.hs));
	h = h * 0x9E3779B97F4A7C15ull + u64(uintptr_t(k.ds));
	h = h * 0x9E3779B97F4A7C15ull + k.state_uid;
	h = h * 0x9E3779B97F4A7C15ull + k.decl_uid;
	h = h * 0x9E3779B97F4A7C15ull + (u64(k.colorwrite_mask) | (u64(k.fill_mode) << 8) |
	                                 (u64(k.color_count) << 16) | (u64(k.samples) << 24) |
	                                 (u64(k.color[0]) << 32) | (u64(k.depth) << 48));
	return u32((h * 0x9E3779B97F4A7C15ull) >> 59);
}

static VK_PipelineManager::Entry r5_pso_l1_get(const VK_PipelineKey& key, u64 purge_epoch, const VK_PipelineBuildInfo& info)
{
	if (s_pso_l1_epoch != purge_epoch)
	{
		s_pso_l1_epoch = purge_epoch;
		for (R5_PsoL1Slot& s : s_pso_l1)
			s.valid = FALSE;
	}
	R5_PsoL1Slot& slot = s_pso_l1[r5_pso_l1_index(key)];
	if (slot.valid && slot.key == key)
		return slot.entry;
	slot.entry = PipelineManagerVK.GetGraphics(key, info);
	slot.key = key;
	//	A VK_NULL_HANDLE is either a permanent failure, which the manager caches
	//	itself, or a transient OOM that must be retried after its backoff; only
	//	a real pipeline is worth memoising here.
	slot.valid = (VK_NULL_HANDLE != slot.entry.pipeline) ? TRUE : FALSE;
	return slot.entry;
}

BOOL CBackend::PrepareDrawVK(BOOL indexed)
{
	//	A palette set by vk_skin_bones_begin is for this draw only: cleared on every
	//	return path, so it can never reach the draw after this one.
	struct R5_SkinPendingGuard
	{
		~R5_SkinPendingGuard() { vk_skin_clear_pending(); }
	} skin_pending_guard;
	r5_sync_sampler_generation();

	//	The scope object is the authority now, not the frame-loop flag: u_setrt
	//	can legitimately leave no scope open (all targets unbound), and a draw
	//	recorded outside one is invalid.
	//	BeginFrame no longer opens the frame-target scope: a draw that never switched
	//	targets (menu, loading, UI-only frames) opens the deferred one here.
	if (!RenderScopeVK.IsOpen() && !FrameLoopVK.OpenPendingFrameScope())
	{
		++DrawStatsVK.draws_no_scope;
		r5_report_gap("draw reached the backend with no rendering scope open - skipped");
		//	WHICH draw. The tally above proves skipped draws are recurring but
		//	not what they are, and "a draw was skipped" is only actionable once
		//	the pass is named - a skipped post-process blit is harmless, a
		//	skipped light accumulation is a light missing for that frame.
		//	Deduped per distinct shader name, so one line per offender rather
		//	than one per occurrence.
		{
			LPCSTR who = ps_name ? ps_name : (vs_name ? vs_name : "?");
			if (RenderDebug::Enabled() && r5_slot_once(who))
				RendererLog(ELogCategory::Gap, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
					"VK: skipped-draw shader was '%s'", who);
		}
		return FALSE;
	}

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;

	//	Everything below is recorded against what this command buffer already
	//	holds; a different buffer or a scope switch means it holds something
	//	else. See the note on VK_DrawStateCache.
	VK_DrawStateCache& c = s_draw_cache;
	//	Split rather than one OR'd counter: proves or refutes "the cache
	//	resets on nearly every draw" (candidate mechanism, DynStateChurn
	//	assignment) by naming which half of the condition fires. cmd only
	//	changes at most once a frame (FrameLoopVK.current() is keyed by
	//	frame_index, bumped once per frame) - a cmd-reset rate anywhere near
	//	draws/second would itself be the finding. scope only changes on a
	//	VK_RenderScope::Set/End/SetFrameTarget that actually altered the bound
	//	targets (both guard redundant rebinds - vkRenderTarget.cpp's
	//	VK_RenderScope::Set,
	//	SetFrameTarget has no such guard, see the note there) - compare this
	//	against RenderScopeVK.Opens() deltas in the same window to see which
	//	scope-open sites are doing the bumping.
	const u64 record_serial = FrameLoopVK.record_serial;
	const bool cmd_changed = (c.cmd != cmd) || (c.record_serial != record_serial);
	const bool scope_changed = (c.scope_generation != RenderScopeVK.Generation());
	if (cmd_changed)
		++DrawStatsVK.dynstate_cache_reset_cmd;
	if (scope_changed)
		++DrawStatsVK.dynstate_cache_reset_scope;
	//	A scope switch on the same command buffer keeps everything the cache
	//	holds (Vulkan 1.3 dynamic rendering does not touch pipeline, dynamic
	//	state, vertex/index or push-descriptor bindings); only the full-record
	//	bisect path (r__vkdebug_elision 0) keeps the old reset-on-scope
	//	behaviour. What the new scope can change is recomputed per draw from the
	//	live scope below (extent, depth format, key attachment formats).
	extern int r__vkdebug_elision;
	if (cmd_changed || (scope_changed && !r__vkdebug_elision))
		c.Reset(cmd, RenderScopeVK.Generation(), record_serial);
	else if (scope_changed)
		c.scope_generation = RenderScopeVK.Generation();
	//	Pipelines/modules retired since this memo last looked: the key, entry,
	//	bound pipeline and pushed descriptors may name freed objects, and a
	//	recycled module or pipeline handle would still compare equal.
	const u64 purge_epoch = PipelineManagerVK.PurgeEpoch();
	if (c.purge_epoch != purge_epoch)
	{
		c.purge_epoch = purge_epoch;
		c.key_valid = FALSE;
		c.entry = VK_PipelineManager::Entry();
		c.pipeline = VK_NULL_HANDLE;
		c.desc_valid = FALSE;
		//	Rebinding the canonical set is free insurance across a purge (the
		//	layouts it was bound through may have been destroyed).
		c.canon_set = VK_NULL_HANDLE;
	}
	//	Bisect switch: 0 forces every draw down the full-record path, turning
	//	"is the elision cache lying" from a theory into one console toggle.
	//	The cache is the only state between a healthy walk and a draw, so a
	//	defect that heals under 0 is convicted, and one that survives 0 has
	//	exonerated the whole cache in a single run.
	//	The same switch also disables the constant write-through
	//	(vkConstantBuffer.cpp:AccessDirect), the descriptor-ASSEMBLY cache
	//	(VK_DescAssemblyCache above) and the descriptor-push elision below,
	//	so 0 takes the whole CPU-saving layer out at once; the write-through
	//	and descriptor counts on the elision line below are what separate
	//	them afterwards.
	if (!r__vkdebug_elision)
	{
		++DrawStatsVK.dynstate_cache_reset_bisect;
		c.primed = FALSE;
		c.stencil_primed = FALSE;
		c.key_valid = FALSE;
		c.desc_valid = FALSE;
		c.canon_set = VK_NULL_HANDLE;
		r5_desc_ways_invalidate();
	}

	// --- pipeline ----------------------------------------------------------
	const bool tessellated = hs != nullptr && ds != nullptr;
	if ((hs != nullptr) != (ds != nullptr))
	{
		++DrawStatsVK.draws_bad_tess;
		r5_report_gap("draw has only one tessellation stage bound - skipped");
		return FALSE;
	}

	//	A pixel shader the compiler rejected has no module (SPS::vk_compile_failed,
	//	set through set_PS(ref_ps&)). Without this the null module would build a
	//	VS-only depth pipeline and draw into the G-buffer. The caller counts the
	//	skip in draws_skipped.
	if (ps_compile_failed)
	{
		r5_report_gap("bound pixel shader failed to compile - draw skipped");
		return FALSE;
	}

	VK_PipelineKey key;
	key.vs = (VkShaderModule)vs;
	key.ps = (VkShaderModule)ps;
	key.gs = (VkShaderModule)gs;
	key.hs = (VkShaderModule)hs;
	key.ds = (VkShaderModule)ds;
	key.SetState((const vkState*)state);
	key.SetDecl(decl);
	key.colorwrite_mask = colorwrite_mask;
	key.colorwrite_override = colorwrite_override;
	key.fill_mode = fill_mode;

	key.topology_class = r5_topology_class(m_PrimitiveTopology, tessellated);
	//	Every tessellated path in the r3 corpus feeds triangle patches; the hull
	//	shader's [outputcontrolpoints] would be the authority if one ever did
	//	otherwise, and reflection can supply it.
	key.patch_control_points = tessellated ? 3 : 0;

	//	Attachment formats come from the scope that is actually open, because a
	//	pipeline bakes them and they must match what vkCmdBeginRendering was
	//	handed - a mismatch builds a valid pipeline and an invalid draw. Same
	//	reasoning for samples: rasterizationSamples must match the attachments'
	//	real sample count or the draw is invalid the same way a format mismatch
	//	is. VK_SAMPLE_COUNT_1_BIT for every scope - see VK_RenderScope::Samples()
	//	for why.
	key.color_count = RenderScopeVK.ColorCount();
	for (u32 i = 0; i < 4; ++i)
		key.color[i] = RenderScopeVK.ColorFormat(i);
	key.depth = RenderScopeVK.DepthFormat();
	key.samples = RenderScopeVK.Samples();

	//	A batch's draws all carry the same key, and the manager's answer is a
	//	pure function of it, so the previous answer stands. Worth memoising for
	//	the lookup rather than the bind: the key is hashed byte by byte and
	//	probed under a lock, which is more work than the memcmp that replaces it.
	VK_PipelineManager::Entry pso;
	if (c.key_valid && c.key == key)
	{
		pso = c.entry;
		++DrawStatsVK.pipeline_lookups_skipped;
	}
	else
	{
		VK_PipelineBuildInfo info;
		info.vs_inputs = m_pVSSignature;
		info.d3d_elements = (decl && !decl->dcl_code.empty()) ? decl->dcl_code.data() : nullptr;
		//	ps_name is the shader's file name (SPS::cName) and is available in
		//	release under VK on purpose - see the note in R_Backend.h.
		info.debug_name = ps_name ? ps_name : vs_name;
		info.vs_name = vs_name;
		info.ps_name = ps_name;
		info.ctable = ctable;
		info.state = (const vkState*)state;
		info.stages = VK_SHADER_STAGE_VERTEX_BIT;
		if (ps) info.stages |= VK_SHADER_STAGE_FRAGMENT_BIT;
		if (gs) info.stages |= VK_SHADER_STAGE_GEOMETRY_BIT;
		if (hs) info.stages |= VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT;
		if (ds) info.stages |= VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT;

		pso = r5_pso_l1_get(key, purge_epoch, info);
		//	Same rule as r5_pso_l1_get: a failed build is looked up again, so a
		//	transient OOM recovers once its backoff passes.
		c.key = key;
		c.entry = pso;
		c.key_valid = (VK_NULL_HANDLE != pso.pipeline) ? TRUE : FALSE;
	}

	if (VK_NULL_HANDLE == pso.pipeline)
	{
		++DrawStatsVK.draws_no_pipeline;
		r5_report_gap("no pipeline for the recorded state - draw skipped");
		return FALSE;
	}

	//	Every graphics pipeline layout names the canonical set at set 0, and a
	//	remapped module reads its canonical samplers from it: with no set to bind
	//	the draw would read unwritten descriptors, so it is dropped (SyncCanon
	//	already logged why).
	if (VK_NULL_HANDLE == SamplerCacheVK.CanonSet())
	{
		++DrawStatsVK.draws_no_pipeline;
		r5_report_gap("canonical sampler set unavailable - draw skipped");
		return FALSE;
	}

	if (c.pipeline != pso.pipeline)
	{
		vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso.pipeline);
		c.pipeline = pso.pipeline;
		if (RenderDebug::Enabled())
			r5_audit_canon_samplers(pso, (const vkState*)state, vs_name, ps_name);
		//	A bound descriptor set (push or allocated) survives a pipeline bind
		//	exactly when the new pipeline's layout is compatible with the layout
		//	it was recorded under. Layouts are deduplicated by their binding
		//	signature (VK_PipelineManager::GetSigLayout), so an identical
		//	VkPipelineLayout handle IS the compatibility proof: the same
		//	VkDescriptorSetLayout objects in every set. The memo therefore stays
		//	across a shader change that keeps the layout, and DescriptorsMatch
		//	still compares the new draw's write list by value against what was
		//	last recorded, so a different shader or resource pushes as before.
		//	Why it cannot be stale:
		//	- a push descriptor set is only disturbed by a push/bind through a
		//	  layout incompatible for that set, never by vkCmdBindPipeline
		//	  itself, and the set-1 bind and the push below drop the memo
		//	  themselves when they go through another layout;
		//	- an allocated set (pso.set0, 3.5C-3) is written once before it is
		//	  bound and never rewritten (AllocSet0 hands out a fresh set per
		//	  miss; the pool is reset only after the slot's timeline wait), so
		//	  what the memo's write list names IS the set's content;
		//	- a layout this memo does not name, any new command buffer, scope
		//	  bisect or PurgeEpoch move clears it (Reset/PrepareDrawVK above).
		//	The stale-descriptor audit (descriptor_audit_*) checks the assembled
		//	write list against a fresh walk, which this does not touch.
		if (c.desc_layout != pso.layout)
			c.desc_valid = FALSE;
	}
	else
		++DrawStatsVK.pipeline_binds_skipped;

	// --- dynamic state -----------------------------------------------------
	//	c.primed here is the same value every Changed()/ChangedBytes() call
	//	below will see: entering this block unprimed means none of the 14 can
	//	elide this draw no matter how unchanged the values are (both gate on
	//	`primed` before comparing). primed_entries+unprimed_entries == every
	//	draw that reaches here, split by whether elision was even possible.
	if (c.primed)
		++DrawStatsVK.dynstate_cache_primed_entries;
	else
		++DrawStatsVK.dynstate_cache_unprimed_entries;
	//	Negative height flips NDC Y to where D3D has it; the origin moves to the
	//	bottom edge to compensate. See R5_FRONT_FACE for the winding half of the
	//	same convention.
	const VkExtent2D scope_extent = RenderScopeVK.Extent();
	//	Depth range set by rmNear/rmFar/rmNormal. HUD weapons draw compressed
	//	into the nearest slice so they cannot z-fight the world geometry the
	//	scene pass already wrote - without it a gun clips into any grass or
	//	wall the camera stands close to (dx10 does this via RSSetViewports'
	//	MinZ/MaxZ, r4.cpp's CRender::rmNear, 0/0.02f viewport).
	extern float r5_vp_depth_min, r5_vp_depth_max;
	//	Reduced-resolution parity (AO/IL/SSR): a caller that armed
	//	CBackend::set_ViewportSizeOverride wants this draw rasterized into only
	//	the top-left override.x x override.y of the bound scope, not the scope's
	//	own full extent - see that member's declaration for the contract. (0,0),
	//	the default, means the full scope extent.
	const Fvector2& vp_override = m_viewport_size_override;
	const bool vp_overridden = vp_override.x > 0.f && vp_override.y > 0.f;
	const float vp_w = vp_overridden ? vp_override.x : float(scope_extent.width);
	const float vp_h = vp_overridden ? vp_override.y : float(scope_extent.height);
	VkViewport vp{};
	vp.x = 0.0f;
	vp.y = vp_h;
	vp.width = vp_w;
	vp.height = -vp_h;
	vp.minDepth = r5_vp_depth_min;
	vp.maxDepth = r5_vp_depth_max;
	if (c.ChangedBytes(c.vp, vp, VK_DYNSTATE_VIEWPORT))
		vkCmdSetViewport(cmd, 0, 1, &vp);

	VkRect2D sc{};
	//	The raw rect the producer handed set_Scissor, kept only for the
	//	clamp-arm report below: the rescale runs before the clamp, so this and
	//	the rescaled corners can disagree about which side is out of range.
	const Irect scissor_producer_rect = m_scissor;
	s32 diag_dw = 0, diag_dh = 0;
	//	Rescaled corners in s64, pre-clamp, kept for the report below. s64 is
	//	required, not cosmetic: the multiply below would overflow in s32 - signed
	//	overflow being UB, not merely a wrong answer - the moment a producer rect
	//	holds garbage, which is exactly the case this diagnostic exists to catch.
	//	scissor_producer_rect above is a direct copy of m_scissor with no
	//	arithmetic, so it stays trustworthy whatever these corners hold.
	s64 raw_x1 = 0, raw_x2 = 0, raw_y1 = 0, raw_y2 = 0;
	bool scissor_out_of_range = false;
	if (m_scissor_enabled)
	{
		//	Scissor rects arrive in DEVICE pixels from both producers - the UI
		//	(ui_core::PushScissor -> dxUIRender::SetScissor, rects scaled by
		//	Device.dwWidth/UI_BASE_WIDTH) and the light bounds
		//	(CRenderTarget::phase_accumulate, off m_width/m_height). The scope
		//	is not always Device-sized: under borderless render-scale the
		//	swapchain is the monitor while Device is the vid_mode, and the UI
		//	stretches across it, so a raw rect would clip that stretched UI to a
		//	Device-sized corner - a 2x-and-cropped menu, the same shape the
		//	boot-path extent mismatch produced. Every Device-sized scope divides
		//	out to 1, so this is identity everywhere else.
		const s32 dw = s32(Device.dwWidth ? Device.dwWidth : scope_extent.width);
		const s32 dh = s32(Device.dwHeight ? Device.dwHeight : scope_extent.height);
		diag_dw = dw;
		diag_dh = dh;
		//	m_scissor.x1*width overflows s32 the moment a producer's rect is
		//	garbage (float bits reinterpreted as int32 land around 1e9 in
		//	magnitude), and signed overflow is UB rather than merely a wrong
		//	answer, so the multiply MUST happen in s64. Both corners are then
		//	clamped into [0,extent] in s64 BEFORE narrowing to s32: clamping the
		//	corners, not a separately-computed extent, is what keeps a
		//	deeply-negative x1 from yielding a huge positive (x2-x1) extent.
		const s64 sw64 = s64(scope_extent.width);
		const s64 sh64 = s64(scope_extent.height);
		//	Device-sized scope (the ordinary case): the rescale factor is exactly 1,
		//	so the four s64 multiply+divide pairs are an identity - skip them.
		if (sw64 == s64(dw) && sh64 == s64(dh))
		{
			raw_x1 = s64(m_scissor.x1);
			raw_x2 = s64(m_scissor.x2);
			raw_y1 = s64(m_scissor.y1);
			raw_y2 = s64(m_scissor.y2);
		}
		else
		{
			raw_x1 = s64(m_scissor.x1) * sw64 / s64(dw);
			raw_x2 = s64(m_scissor.x2) * sw64 / s64(dw);
			raw_y1 = s64(m_scissor.y1) * sh64 / s64(dh);
			raw_y2 = s64(m_scissor.y2) * sh64 / s64(dh);
		}
		//	Defense in depth: every producer above is expected to hand back a
		//	rect already inside [0,extent) - r5_light_scissor clamps both bounds
		//	of every side for exactly this reason. A rect out of range reaching
		//	here means a producer's contract broke (a numerically unstable
		//	projection, an unclamped UI/ImGui clip rect, or uninitialised memory
		//	landing in an Irect), and VUID-vkCmdSetScissor-x-00595 fails the
		//	whole draw - which for a light accumulation pass is a light silently
		//	missing that frame, worse than the clamped rect this settles for.
		//	Both corners are clamped into [0,extent] in s64 BEFORE narrowing to
		//	s32/u32, and the extent is derived from the CLAMPED corners rather
		//	than clamped separately.
		const s64 x1 = std::clamp<s64>(raw_x1, 0, sw64);
		const s64 x2 = std::clamp<s64>(raw_x2, 0, sw64);
		const s64 y1 = std::clamp<s64>(raw_y1, 0, sh64);
		const s64 y2 = std::clamp<s64>(raw_y2, 0, sh64);
		if (x1 != raw_x1 || x2 != raw_x2 || y1 != raw_y1 || y2 != raw_y2)
		{
			++DrawStatsVK.scissor_clamped;
			scissor_out_of_range = true;
		}
		sc.offset = {s32(x1), s32(y1)};
		sc.extent = {u32(_max(x2 - x1, s64(0))), u32(_max(y2 - y1, s64(0)))};
	}
	else
	{
		//	Vulkan has no scissor-off switch; the full render area is what
		//	D3D's SCISSORTESTENABLE FALSE amounts to.
		sc.offset = {0, 0};
		sc.extent = scope_extent;
	}
	//	Attribute the clamp to its producer rather than absorbing it silently:
	//	`who` names the CBackend::set_Scissor call site that wrote m_scissor, so
	//	the producer never has to be inferred from the rect's shape after the
	//	fact.
	if (RenderDebug::Enabled() && scissor_out_of_range &&
	    r5_report_once("VK scissor clamp: rect out of range from producer", 8))
	{
		RendererLog(ELogCategory::Gap, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			"VK scissor clamp: producer rect [%d,%d]-[%d,%d] (m_scissor, device px), who=%s, "
		    "scope %ux%u, device %ux%u, rescaled pre-clamp corners (%lld,%lld)-(%lld,%lld), "
		    "post-clamp offset (%d,%d) extent %ux%u",
		    scissor_producer_rect.x1, scissor_producer_rect.y1, scissor_producer_rect.x2,
		    scissor_producer_rect.y2, m_scissor_who ? m_scissor_who : "?", scope_extent.width,
		    scope_extent.height, diag_dw, diag_dh, s64(raw_x1), s64(raw_y1), s64(raw_x2), s64(raw_y2),
		    sc.offset.x, sc.offset.y, sc.extent.width, sc.extent.height);
	}

	if (c.ChangedBytes(c.scissor, sc, VK_DYNSTATE_SCISSOR))
		vkCmdSetScissor(cmd, 0, 1, &sc);

	const VkCullModeFlags cull = r5_cull_mode(cull_mode);
	if (c.Changed(c.cull, cull, VK_DYNSTATE_CULL_MODE))
		vkCmdSetCullMode(cmd, cull);

	//	vkCmdSetPrimitiveTopology may only move within the topology class the
	//	bound pipeline was built with (VUID-vkCmdDraw-primitiveTopology-03420 -
	//	dynamicPrimitiveTopologyUnrestricted, which would lift this, is not one
	//	of R5's required features). key.topology_class above already forces
	//	PATCH_LIST into the pipeline for a tessellated draw, but D3D_PRIMITIVE_
	//	TOPOLOGY (vkCommonTypes.h) has no patch member for m_PrimitiveTopology
	//	to hold, so r5_topology() alone can never produce it - every tessellated
	//	draw would dynamically set TRIANGLE_LIST against a PATCH_LIST pipeline
	//	and fail validation (or draw nothing) on any driver that checks. Mirror
	//	the pipeline key's own "tessellated" test here instead of trusting the
	//	D3D value.
	const VkPrimitiveTopology topology = tessellated ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST
	                                                  : r5_topology(m_PrimitiveTopology);
	if (c.Changed(c.topology, topology, VK_DYNSTATE_PRIMITIVE_TOPOLOGY))
		vkCmdSetPrimitiveTopology(cmd, topology);

	//	D3D semantics: with no DSV bound, depth test and write silently no-op.
	//	Vulkan makes them invalid instead - depthTestEnable against a scope with
	//	no depth attachment is undefined and drivers drop the draw. A pass such
	//	as the sky2 dome carries z_enable into the depth-less rt_Sky layer scope
	//	while the same draw is legal in the depth-attached rt_Color pass, so any
	//	state reaching a depth-less scope gets the D3D behaviour instead.
	const bool scope_has_depth = (VK_FORMAT_UNDEFINED != RenderScopeVK.DepthFormat());
	const VkBool32 depth_test = (z_enable && scope_has_depth) ? VK_TRUE : VK_FALSE;
	if (c.Changed(c.depth_test, depth_test, VK_DYNSTATE_DEPTH_TEST_ENABLE))
		vkCmdSetDepthTestEnable(cmd, depth_test);
	//	Depth write is the one depth state CBackend has no override field for -
	//	nothing calls a set_ZWrite - so it comes straight off the state block.
	const vkState* const draw_vk_state = (const vkState*)state;
	const VkBool32 depth_write = (draw_vk_state && draw_vk_state->z_write && scope_has_depth) ? VK_TRUE : VK_FALSE;
	if (c.Changed(c.depth_write, depth_write, VK_DYNSTATE_DEPTH_WRITE_ENABLE))
		vkCmdSetDepthWriteEnable(cmd, depth_write);
	const VkCompareOp depth_op = r5_compare_op(z_func);
	if (c.Changed(c.depth_op, depth_op, VK_DYNSTATE_DEPTH_COMPARE_OP))
		vkCmdSetDepthCompareOp(cmd, depth_op);

	//	Stencil gets the same treatment as depth above: D3D no-ops the stencil
	//	test with no DSV bound, and every vkState defaults stencil_enable TRUE
	//	(mirroring dx10's ResetDescription), so nearly every draw that reaches a
	//	depth-less scope carries it. A depth-only scope (a D32_SFLOAT shadow
	//	map) has no stencil aspect to test either, so it needs the format to
	//	carry one, not merely a depth attachment to exist.
	const VkBool32 stencil_test =
		(stencil_enable && scope_has_depth && RenderScopeVK.DepthHasStencil()) ? VK_TRUE : VK_FALSE;
	if (c.Changed(c.stencil_test, stencil_test, VK_DYNSTATE_STENCIL_TEST_ENABLE))
		vkCmdSetStencilTestEnable(cmd, stencil_test);
	if (stencil_test)
	{
		//	One set for both faces: the blender records separate CCW ops, but
		//	dx10StateManager::SetStencil writes front and back identically and
		//	every r3 blender is written against that.
		//	Only recorded while the test is on, as before - the stencil VUIDs
		//	that demand these commands are all conditioned on stencilTestEnable.
		//	A draw with the test off therefore leaves both the command buffer's
		//	stencil state and the cached copy of it untouched, which is why they
		//	still agree when the next draw turns the test back on.
		const VK_StencilOps ops = {r5_stencil_op(stencil_fail), r5_stencil_op(stencil_pass),
		                           r5_stencil_op(stencil_zfail), r5_compare_op(stencil_func)};
		//	Gated on stencil_primed, not primed: an earlier draw in this
		//	command buffer may have run with the test off, leaving the slots
		//	holding values this buffer never recorded.
		if (c.ChangedBytes(c.stencil_ops, ops, VK_DYNSTATE_STENCIL_OP, c.stencil_primed))
			vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_AND_BACK,
			                  ops.fail, ops.pass, ops.zfail, ops.func);
		if (c.Changed(c.stencil_mask, stencil_mask, VK_DYNSTATE_STENCIL_COMPARE_MASK, c.stencil_primed))
			vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_mask);
		if (c.Changed(c.stencil_writemask, stencil_writemask, VK_DYNSTATE_STENCIL_WRITE_MASK, c.stencil_primed))
			vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_writemask);
		if (c.Changed(c.stencil_ref, stencil_ref, VK_DYNSTATE_STENCIL_REFERENCE, c.stencil_primed))
			vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, stencil_ref);
		c.stencil_primed = TRUE;
	}

	//	Front face is a compile-time constant (R5_FRONT_FACE), recorded once per
	//	command buffer. The blend constants are {0,0,0,0} unless a bus object mask
	//	replay set a factor (r5_set_blend_constants); VK_DYNAMIC_STATE_BLEND_CONSTANTS
	//	is in every pipeline, so they are recorded on the first draw of a command
	//	buffer even when nothing set them, and afterwards only when the value
	//	changes. This sits outside `!c.primed` so a mask draw records its factor
	//	mid-buffer, and before `c.primed = TRUE` so ChangedBytes sees the
	//	pre-record flag (unprimed: always issues, counts issued, like before).
	if (!c.primed)
	{
		vkCmdSetFrontFace(cmd, R5_FRONT_FACE);
		++DrawStatsVK.dynstate_issued[VK_DYNSTATE_FRONT_FACE];
	}
	else
	{
		++DrawStatsVK.dynstate_skipped;
		++DrawStatsVK.dynstate_elided[VK_DYNSTATE_FRONT_FACE];
	}
	{
		const VK_BlendConstants bc = r5_blend_constants_current();
		if (c.ChangedBytes(c.blend_const, bc, VK_DYNSTATE_BLEND_CONSTANTS))
			vkCmdSetBlendConstants(cmd, c.blend_const.v);
	}
	//	Last statement of the block on purpose: every Changed() above has to see
	//	the pre-record value of this flag.
	c.primed = TRUE;

	// --- descriptor assembly (constants + textures/samplers) ---------------
	//	See VK_DescAssemblyCache above (declared next to VK_DrawStateCache,
	//	with the full dependency list and dxdebug verification contract) for
	//	the correctness argument this section rests on. Short version: `dc`
	//	remembers the list assembled for whichever shader last built one. A
	//	draw whose shader is unchanged (`same_shader`) validates each entry
	//	independently below - a buffer entry is refreshed from its live
	//	shadow unconditionally, an image/sampler entry is reused untouched
	//	when its fingerprint still matches - and falls back to the full walks
	//	only when the shader changed or an image/sampler entry did not validate.
	//	Way selection (see "4 WAYS" in the cache's comment). `mru_hit` is the old
	//	single-slot `same_shader`; `restored` is a key hit on a different way.
	//	Retired pipeline layouts/modules (level unload) invalidate every way: the
	//	key's pointers and handles may be recycled by whatever comes next.
	if (s_desc_ways_purge_epoch != purge_epoch)
	{
		s_desc_ways_purge_epoch = purge_epoch;
		r5_desc_ways_invalidate();
	}
	const vkState* draw_state = (const vkState*)state;
	const u32 frame_now = Device.dwFrame;
	auto way_usable = [frame_now](const VK_DescWayHeader& w) -> bool
	{
		return w.valid && (frame_now - w.last_frame) <= R5_DescWayMaxAgeFrames;
	};
	auto way_matches = [&](const VK_DescWayHeader& w) -> bool
	{
		return way_usable(w) && w.ctable == ctable && w.samplers == pso.samplers && w.state == draw_state &&
		       w.layout == pso.layout && w.sampler_generation == s_sampler_sweep_gen;
	};
	u32 way_index = s_desc_mru;
	const BOOL mru_hit = way_matches(s_desc_hdr[way_index]);
	BOOL restored = FALSE;
	if (!mru_hit)
	{
		//	The way that just stopped being the most recently used one is now the
		//	newest entry of the LRU order; the lowest stamp (unusable ways first,
		//	stamp 0 never having been used) is the victim of a miss.
		s_desc_hdr[way_index].stamp = ++s_desc_way_clock;
		u32 found = R5_DescWays;
		//	An unusable most recently used way (an assemble failure dropped it) is free: take it first.
		u32 victim = way_usable(s_desc_hdr[way_index]) ? R5_DescWays : way_index;
		for (u32 k = 0; k < R5_DescWays; ++k)
		{
			if (k == way_index)
				continue;
			const VK_DescWayHeader& w = s_desc_hdr[k];
			if (way_matches(w))
			{
				found = k;
				break;
			}
			if (R5_DescWays == victim)
				victim = k;
			else
			{
				const VK_DescWayHeader& v = s_desc_hdr[victim];
				const bool w_free = !way_usable(w), v_free = !way_usable(v);
				if ((w_free && !v_free) || (w_free == v_free && w.stamp < v.stamp))
					victim = k;
			}
		}
		if (R5_DescWays != found)
		{
			way_index = found;
			restored = TRUE;
			++s_desc_cache_hits;
		}
		else
		{
			way_index = victim;
			++s_desc_cache_misses;
			if (way_usable(s_desc_hdr[victim]))
				++s_desc_cache_evicted;
		}
		s_desc_mru = way_index;
	}
	VK_DescWayHeader& dh = s_desc_hdr[way_index];
	dh.last_frame = frame_now;
	VK_DescAssemblyCache& dc = s_desc_ways[way_index];
	const BOOL same_shader = mru_hit || restored;

	//	Resolves one binding's raw inputs off CBackend - shared by the real
	//	walk below and the clean-check, which is the whole point: both must
	//	read the exact same thing or the cache could trust a value the walk
	//	would not itself have produced.
	auto find_texture = [this](u8 stage, u32 slot) -> CTexture*
	{
		if (slot >= mtMaxPixelShaderTextures)
			return nullptr;
		switch (stage)
		{
		case R5_SS_PIXEL: return textures_ps[slot];
		case R5_SS_VERTEX: return textures_vs[slot];
		case R5_SS_GEOMETRY: return textures_gs[slot];
		case R5_SS_HULL: return textures_hs[slot];
		case R5_SS_DOMAIN: return textures_ds[slot];
		default: return textures_cs[slot];
		}
	};
	auto find_sampler = [draw_state](u8 stage, u32 slot) -> VkSampler
	{
		if (!draw_state || slot >= R5_MAX_SAMPLER_SLOTS)
			return VK_NULL_HANDLE;
		return draw_state->samplers[stage][slot];
	};

	//	The real walk. Writes through the caller's output pointers and records
	//	one VK_DescAssemblyCache::Entry fingerprint per write when `out_entries`
	//	is non-null. Two callers: rebuilding `dc` on a dirty draw, and the
	//	dxdebug verification pass's scratch copy (out_entries == nullptr - a
	//	verify pass is never itself reused). A draw that is both clean and not
	//	under dxdebug never calls this at all, which is the entire saving.
	//	Returns FALSE only when the constant ring is genuinely full - the one
	//	failure PrepareDrawVK answers by dropping the whole draw.
	//	PARTIAL MODE (partial_mask != 0, only ever with out_* == dc's own storage and
	//	out_entries == dc.entries): re-walks ONLY the texture/sampler half and
	//	re-resolves just the SAMPLED_IMAGE entries whose bit is set in partial_mask
	//	(bit i = write/entry index i), through exactly the code a full walk runs for
	//	them - same name fallback, same view lookup/dim check, same MarkUsedThisFrame.
	//	The first `partial_buffer_count` entries are the constant-buffer entries a full
	//	walk emitted first; they are left untouched (the refresh below handles them),
	//	as is every image/sampler entry whose bit is clear. Each rewritten entry keeps
	//	pImageInfo == &out_images[i]: the arrays are never reallocated or reordered.
	//	The caller checks that out_count lands on the old write_count, which is what
	//	proves the walk and the cached list still agree.
	auto assemble = [this, &pso, find_texture, find_sampler](
	    VkDescriptorBufferInfo* out_buffers, VkDescriptorImageInfo* out_images, VkBufferView* out_views,
	    VkWriteDescriptorSet* out_writes, VK_DescAssemblyCache::Entry* out_entries, u32& out_count,
	    u64 partial_mask, u32 partial_buffer_count) -> BOOL
	{
		const bool partial = 0 != partial_mask;
		out_count = partial ? partial_buffer_count : 0;

		// --- constants -------------------------------------------------
		//	Every shadow the bound table declares is appended to this frame's
		//	ring slice and named by a descriptor write. Upload and push are
		//	not separable: a slice written now and pushed later would be
		//	overwritten by the next draw's constants before the GPU ever
		//	read it.
		if (!partial && ctable && ConstantRingVK.buffer)
		{
			for (const R_constant_table::vk_block_record& b : ctable->m_VKBlocks)
			{
				if (out_count >= R5_MaxDescriptorWrites)
				{
					r5_report_gap("cbuffer descriptor writes exceed storage - walks diverged from GetLayout");
					break;
				}

				const u32 index = b.key & CB_BufferIndexMask;
				if (index >= MaxCBuffers)
					continue;

				R_constants::BufferType bt;
				switch (b.key & CB_BufferTypeMask)
				{
				case CB_BufferPixelShader: bt = R_constants::BT_PixelBuffer; break;
				case CB_BufferVertexShader: bt = R_constants::BT_VertexBuffer; break;
				case CB_BufferGeometryShader: bt = R_constants::BT_GeometryBuffer; break;
				case CB_BufferHullShader: bt = R_constants::BT_HullBuffer; break;
				case CB_BufferDomainShader: bt = R_constants::BT_DomainBuffer; break;
				case CB_BufferComputeShader: bt = R_constants::BT_Compute; break;
				default: continue;
				}

				//	Per-stage window: a VS b0 and a PS b0 are DIFFERENT blocks
				//	with different members, and each has its own binding. The
				//	dedup below stays only as a guard against a genuinely
				//	duplicated record, which would otherwise burn a second
				//	write slot.
				const u32 binding = index + r5_vk_b_base(b.key & CB_BufferTypeMask);
				bool seen = false;
				for (u32 i = 0; i < out_count; ++i)
					if (out_writes[i].dstBinding == binding)
					{
						seen = true;
						break;
					}
				if (seen)
					continue;

				VK_ConstantBufferShadow* shadow_ptr = m_aStageConstants[bt][index];
				if (!shadow_ptr || 0 == shadow_ptr->ActiveSize())
					continue;
				VK_ConstantBufferShadow& shadow = *shadow_ptr;

				//	A palette set for this draw (vkSkinBones.h) already sits in its ring
				//	slice: bind that and leave the shadow alone.
				const VK_SkinBind* skin = vk_skin_pending_for(&shadow);
				u32 offset = shadow.RingOffset();
				VkBuffer offset_buffer = shadow.RingBuffer();
				VkDeviceSize range = shadow.ActiveSize();
				if (skin)
				{
					offset = skin->offset;
					offset_buffer = skin->buffer;
					range = R5_SKIN_BLOCK_BYTES;
				}
				//	Only re-upload a block whose bytes actually changed, or
				//	whose cached offset does not survive into this frame.
				else if (shadow.Changed() || shadow.RingFrame() != Device.dwFrame ||
				    shadow.RingSize() < shadow.ActiveSize())
				{
					shadow.SyncFromRing();
					void* dst = ConstantRingVK.Alloc(shadow.ActiveSize(), offset, offset_buffer);
					if (!dst)
					{
						r5_report_gap("constant ring slice full - draw skipped");
						out_count = 0;
						return FALSE;
					}
					memcpy(dst, shadow.Data(), shadow.ActiveSize());
					r5_skin_note_block(u32(shadow.ActiveSize()));
					shadow.MarkUploaded(offset_buffer, offset, Device.dwFrame, shadow.ActiveSize());
				}
				//	This command reads that slice when the GPU reaches it, so
				//	the next direct write has to take a fresh one.
				if (!skin)
					shadow.MarkDrawn();

				out_buffers[out_count] = {offset_buffer, offset, range};

				VkWriteDescriptorSet& w = out_writes[out_count];
				w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
				w.dstBinding = binding;
				w.descriptorCount = 1;
				w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
				w.pBufferInfo = &out_buffers[out_count];

				if (out_entries)
				{
					out_entries[out_count] = VK_DescAssemblyCache::Entry();
					out_entries[out_count].is_buffer = TRUE;
					out_entries[out_count].shadow = &shadow;
				}
				++out_count;
			}
		}

		// --- textures and samplers --------------------------------------
		//	Every binding the layout has must be written or the shader reads
		//	an unwritten push descriptor, so a missing texture becomes the
		//	1x1 transparent-black fallback and a missing sampler becomes the
		//	default trilinear-wrap one, rather than either being skipped.
		if (pso.samplers)
		{
			for (const VK_SamplerBind& s : *pso.samplers)
			{
				if (out_count >= R5_MaxDescriptorWrites)
				{
					r5_report_gap("descriptor writes exceed storage - walks diverged from GetLayout");
					break;
				}

				const u32 binding = s.binding;
				const VkDescriptorType type = s.type;

				if (partial && (VK_DESCRIPTOR_TYPE_SAMPLER == type || VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == type) &&
				    0 == ((partial_mask >> out_count) & 1))
				{
					++out_count; // untouched cached entry
					continue;
				}

				VkDescriptorImageInfo& img = out_images[out_count];
				img = {};
				//	Fingerprint payload for a SAMPLED_IMAGE entry; left at
				//	their defaults (unused) for a SAMPLER entry, which the
				//	clean-check never reads - see dependency 6's note above.
				CTexture* fp_texture = nullptr;
				VkImage fp_surface = VK_NULL_HANDLE;
				bool fp_name_fallback = false;
				u64 fp_reg_gen = 0;
				u32 fp_view_token = 0;
				//	D1 attribution only - see VK_DescAssemblyCache::Entry::
				//	surface_is_rt/rt_generation_at_build and
				//	VK_DrawStats::descriptor_full_rebuild_rt_generation. Left
				//	at their defaults (unused) for a SAMPLER entry, same as
				//	fp_texture/fp_surface above.
				bool fp_surface_is_rt = false;
				u32 fp_rt_generation = 0;

				if (VK_DESCRIPTOR_TYPE_SAMPLER == type)
				{
					img.sampler = find_sampler(s.stage, s.slot);
					if (VK_NULL_HANDLE == img.sampler)
						img.sampler = TexturesVK.FallbackSampler();
				}
				else if (VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == type)
				{
					//	DX11 resolves every shader-declared texture NAME through
					//	the resource registry even when the blender's list never
					//	bound the slot - that is how a registered $user$ target
					//	reaches a shader whose blender predates it. Find-only: a
					//	draw-time miss must never trigger a disk load.
					CTexture* t = find_texture(s.stage, s.slot);
					if (!t)
					{
						fp_name_fallback = true;
						//	Generation FIRST, lookup second: an insert/erase landing between
						//	the two leaves fp_reg_gen behind the live value, so the cached
						//	result fails its next check instead of being trusted.
						fp_reg_gen = r5_resources()->TextureRegistryGen();
						t = r5_resources()->FindTexture(s.name.c_str());
						//	A shader-bus lane declared `Texture2D bus_<id>` that no
						//	blender list bound reads its `$user$bus_<id>` alias.
						if (!t)
							t = r5_bus_alias_texture(s.name.c_str());
					}
					if (!t && 0 == xr_strcmp(s.name.c_str(), "s_tonemap"))
						t = r5_resources()->FindTexture("$user$tonemap");
					fp_texture = t;
					//	Token before the surface read: a surface write landing after it leaves
					//	the fingerprint behind the live token, so it can only read as stale.
					fp_view_token = t ? t->vk_view_token() : 0;
					if (t)
						MarkUsedThisFrame(t); // evaluated for this draw's descriptors - see vkSH_Texture.h
					fp_surface = t ? (VkImage)t->surface_get_for_bind() : VK_NULL_HANDLE;
					//	D1 attribution only - see VK_DescAssemblyCache::Entry::
					//	surface_is_rt/rt_generation_at_build and
					//	VK_DrawStats::descriptor_full_rebuild_rt_generation.
					//	Cost is real and confined to descriptor REBUILDS: for a
					//	registered texture View() returns straight from the
					//	texture registry, so this SampledViewOf is a separate
					//	render-target-guard lookup that did not exist before.
					//	Ordinary clean hits never reach this block; -dxdebug
					//	sampled audits do. Measure it, do not assume it free.
					//	Pure attribution (rebuild-cause counters only), and the lookup
					//	takes the RT registry lock - so it runs under -dxdebug only; with
					//	it off an RT swap is counted as SurfaceGeneration instead.
					fp_surface_is_rt = RenderDebug::Enabled() && fp_surface
					    && (VK_NULL_HANDLE != RenderTargetsVK.SampledViewOf(fp_surface));
					fp_rt_generation = fp_surface_is_rt ? RenderTargetsVK.CreationGeneration() : 0;

					// Static GAMMA materials source packed hemi from a named lmap*.
					// Capture a bounded unique sample; once full this adds no scan.
					if (RenderDebug::Enabled() && t && fp_surface && 0 == xr_strcmp(s.name.c_str(), "s_hemi"))
					{
						static CTexture* seen[32] = {};
						static u32 seen_count = 0;
						bool known = seen_count >= u32(std::size(seen));
						for (u32 i = 0; !known && i < seen_count; ++i)
							known = seen[i] == t;
						if (!known)
						{
							seen[seen_count++] = t;
							u32 w = 0, h = 0, mips = 0, layers = 0, depth = 0;
							const BOOL shaped = TexturesVK.Shape(fp_surface, w, h, mips, layers, depth);
							RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
							    "VK s_hemi: '%s' image %p | shape %s %ux%u mips %u layers %u depth %u%s",
							    t->cName.c_str(), fp_surface, shaped ? "ok" : "missing", w, h, mips, layers, depth,
							    fp_name_fallback ? " [shader-name fallback]" : "");
						}
					}
					//	An unbound slot takes the stand-in whose view type
					//	matches what the shader declared; a bound one is
					//	checked the same way now - ViewFor substitutes the
					//	dim-correct stand-in instead of a real but wrong-typed
					//	view (VUID-vkCmdDrawIndexed-viewType-07752), and names
					//	the pass, stage, constant and slot when it does. This
					//	descriptor walk is the only place all four are in hand
					//	at once, which is why the attribution is filled here
					//	rather than instrumented per pass.
					//	CTexture's own cache of the answer first: it spares the
					//	registry lock and record probe on every rebuilt slot. A
					//	texture mid-load (vk_is_loading) or whose surface moved since
					//	the fill misses by construction - every pSurface write
					//	invalidates it (vkSH_Texture.cpp).
					//	vk_view_try_get is a seqlock read (loader workers invalidate the
					//	entry concurrently): it fails on a torn read, a mid-load texture
					//	or a surface mismatch, and the registry answers instead.
					u64 cached_view = 0;
					u32 cached_type = 0;
					if (fp_surface && t->vk_view_try_get((ID3DBaseTexture*)fp_surface, cached_view, cached_type) &&
					    r5_view_type_fits_dim(cached_type, s.dim))
					{
						img.imageView = (VkImageView)(uintptr_t)cached_view;
						++s_view_cache_hits;
						//	desc audit: every 16th hit, re-resolve through the
						//	registry and compare. A mismatch means a pSurface
						//	write missed invalidate_vk_view_cache() - heal it
						//	and say so, once per texture.
						if (RenderDebug::Enabled() && 0 == (s_view_cache_hits & 15))
						{
							++s_view_cache_audits;
							const VkImageView truth = TexturesVK.ViewFor(fp_surface, s.dim);
							if (truth != img.imageView)
							{
								++s_view_cache_audit_bad;
								if (r5_slot_once(t->cName.c_str()))
									RendererLog(ELogCategory::Resource, ELogSeverity::Error,
									    ERendererLogVisibility::MainAndDedicated,
									    "VK desc audit: texture '%s' cached view %p != registry view %p "
									    "for image %p - a pSurface write skipped invalidate_vk_view_cache",
									    t->cName.c_str(), (void*)img.imageView, (void*)truth, (void*)fp_surface);
								t->invalidate_vk_view_cache();
								img.imageView = truth;
							}
						}
					}
					else
					{
						VK_ViewSlot who;
						who.pass = RenderScopeVK.PassName();
						//	Only these two stages carry a name outside DEBUG (see
						//	R_Backend.h); the rest report the stage alone.
						who.shader = (R5_SS_PIXEL == s.stage) ? ps_name
						    : (R5_SS_VERTEX == s.stage) ? vs_name : nullptr;
						who.resource = s.name.c_str();
						who.texture = t ? t->cName.c_str() : nullptr;
						who.slot = s.slot;
						who.stage = s.stage;
						VkImageViewType resolved_type = VK_IMAGE_VIEW_TYPE_MAX_ENUM;
						//	Token BEFORE the registry resolve: vk_view_publish drops the fill if
						//	anything wrote the entry (invalidate / another fill) since.
						const u32 view_token = fp_surface ? t->vk_view_token() : 0;
						img.imageView = fp_surface ? TexturesVK.ViewFor(fp_surface, s.dim, &who, &resolved_type)
						                            : TexturesVK.FallbackViewFor(s.dim);
						//	Fill only with a real view: resolved_type is MAX_ENUM
						//	for every stand-in (unknown image, dim mismatch), so
						//	those keep going through ViewFor and keep logging.
						//	publish re-checks loading and pSurface under the seqlock, so a
						//	Load/Unload/seq repoint that started while the view resolved
						//	never leaves a fill for the old surface behind.
						u32 published_token = 0;
						const bool published = fp_surface && VK_NULL_HANDLE != img.imageView &&
						    VK_IMAGE_VIEW_TYPE_MAX_ENUM != resolved_type &&
						    r5_view_type_fits_dim(resolved_type, s.dim) &&
						    t->vk_view_publish((ID3DBaseTexture*)fp_surface, u32(resolved_type),
						                       (u64)(uintptr_t)img.imageView, view_token, &published_token);
						if (published)
							++s_view_cache_fills;
						//	A winning publish stores exactly the token it reports; fold that in
						//	only when nothing else wrote since the build-time read
						//	(view_token == fp_view_token). Any other write leaves the
						//	fingerprint behind, so the next draw re-resolves.
						if (published && view_token == fp_view_token)
							fp_view_token = published_token;
					}
					img.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

					//	Two different silent failures end in the same stand-in:
					//	a slot the blender bound whose texture has no surface,
					//	and a slot the shader declares that the blender never
					//	bound at all. Deduped per distinct slot; see r5_slot_once.
					if (RenderDebug::Enabled() && t && VK_NULL_HANDLE == fp_surface && r5_slot_once(s.name.c_str()))
					{
						RendererLog(ELogCategory::Descriptor, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
							"VK slot: '%s' t%u is bound to texture '%s' with no surface (shader '%s')",
						    s.name.c_str(), s.index, t->cName.c_str(),
						    ps_name ? ps_name : (vs_name ? vs_name : "?"));
					}
					else if (RenderDebug::Enabled() && !t && r5_slot_once(s.name.c_str()))
					{
						RendererLog(ELogCategory::Descriptor, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
							"VK slot: '%s' t%u is declared by the shader but the "
						    "blender bound no texture there - reads as the %s stand-in "
						    "(shader '%s')",
						    s.name.c_str(), s.index,
						    (R_constant::VK_DIM_CUBE == s.dim) ? "cube" : "2D",
						    ps_name ? ps_name : (vs_name ? vs_name : "?"));
					}
				}
				else if (VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == type)
				{
					//	Storage images belong to the compute path; no graphics
					//	shader in the r3 corpus declares one. The engine state
					//	for one exists (CBackend::textures_uav is per stage),
					//	but nothing here performs the GENERAL transition and the
					//	post-draw restore that a storage-image bind needs (and a
					//	transition cannot be recorded inside the open scope), so a
					//	real UAV is not bound. The binding is still statically
					//	used by the shader, so leaving it unwritten is
					//	VUID-vkCmdDraw-None-08114: it takes the storage-capable
					//	stand-in (resting in GENERAL permanently), which keeps the
					//	draw legal - writes land in the stand-in, reads see zero.
					r5_report_gap("graphics shader declares a UAV - bound to the storage stand-in");
					img.imageView = TexturesVK.FallbackViewForStorage(s.dim);
					img.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
					if (VK_NULL_HANDLE == img.imageView)
					{
						r5_report_gap("graphics UAV has no storage stand-in - draw skipped");
						out_count = 0;
						return FALSE;
					}
				}
				else
					continue;

				VkWriteDescriptorSet& w = out_writes[out_count];
				w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
				w.dstBinding = binding;
				w.descriptorCount = 1;
				w.descriptorType = type;
				w.pImageInfo = &img;

				if (out_entries)
				{
					out_entries[out_count] = VK_DescAssemblyCache::Entry();
					out_entries[out_count].is_buffer = FALSE;
					out_entries[out_count].stage = s.stage;
					out_entries[out_count].slot = s.slot;
					out_entries[out_count].type = type;
					out_entries[out_count].texture = fp_texture;
					out_entries[out_count].surface = fp_surface;
					out_entries[out_count].view_token = fp_view_token;
					out_entries[out_count].name_fallback = fp_name_fallback;
					out_entries[out_count].name_fallback_reg_gen = fp_reg_gen;
					out_entries[out_count].surface_is_rt = fp_surface_is_rt;
					out_entries[out_count].rt_generation_at_build = fp_rt_generation;
				}
				++out_count;
			}
		}

		// --- buffer resources -------------------------------------------
		//	StructuredBuffer / RWStructuredBuffer / Buffer<T> / RWBuffer<T> are
		//	declared in the layout (pso.buffers). A statically used binding left
		//	unwritten is VUID-vkCmdDraw-None-08114, so each takes either the live
		//	shader bus view the resolver answers for a Buffer<T> SRV (named by the
		//	alias CTexture the blender bound at the binding's slot, or by the
		//	declaring name) or HWVK's 16-byte zeroed dummy (reads zero, writes
		//	land in the dummy). A graphics-stage UAV never takes a live buffer:
		//	the bus writes its lanes from compute only, and a pixel-stage write
		//	would have no barrier. The list's shape never changes while this
		//	cache way is valid (it is keyed on the layout), but a live SRV's view
		//	does, so a partial walk re-resolves exactly the entries whose bit is
		//	set in partial_mask and only counts the rest. A missing dummy skips
		//	the draw.
		if (pso.buffers)
		{
			for (const VK_BufferBind& bb : *pso.buffers)
			{
				if (out_count >= R5_MaxDescriptorWrites)
				{
					r5_report_gap("buffer descriptor writes exceed storage - walks diverged from GetLayout");
					break;
				}
				if (partial && 0 == ((partial_mask >> out_count) & 1))
				{
					++out_count; // untouched cached entry
					continue;
				}

				const bool live_srv = !bb.uav && VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER == bb.type;
				VK_TexelBufferBinding live;
				const BOOL written = live_srv
					? r5_write_buffer_bind(bb, find_texture(bb.stage, bb.slot), out_buffers[out_count],
					                       out_views[out_count], out_writes[out_count], live)
					: r5_write_dummy_buffer(bb, out_buffers[out_count], out_writes[out_count]);
				if (!written)
				{
					r5_report_gap("buffer resource has no dummy buffer/view - draw skipped");
					out_count = 0;
					return FALSE;
				}
				// a bus lane the script has not populated yet (or an optional mod is off) is the normal
				// dummy case; every other unresolved buffer is a missing binder
				if (VK_NULL_HANDLE == live.view && !(live_srv && r5_is_bus_buffer_bind(bb, find_texture(bb.stage, bb.slot))))
					r5_report_gap("buffer resource has no draw-path binder - bound to the dummy buffer");

				if (out_entries)
				{
					out_entries[out_count] = VK_DescAssemblyCache::Entry();
					out_entries[out_count].is_buffer = FALSE;
					out_entries[out_count].type = bb.type;
					out_entries[out_count].stage = bb.stage;
					out_entries[out_count].slot = bb.slot;
					out_entries[out_count].bind = live_srv ? &bb : nullptr;
					out_entries[out_count].texel_view = live.view;
					out_entries[out_count].texel_token = live.token;
				}
				++out_count;
			}
		}
		return TRUE;
	};

	//	PER-PART VALIDITY: a buffer entry is refreshed from its live shadow
	//	unconditionally below and can never by itself force `full_rebuild` - see
	//	VK_DescAssemblyCache's PER-PART note above for why that still keeps the
	//	pushed list byte-identical to a full assemble(). An image/sampler entry
	//	is validated in full, and only a failed validation or a shader change
	//	forces the full walks below.
	//	D1 attribution only - see VK_DrawStats::descriptor_full_rebuild_*
	//	for the population/invariant this exists to prove; reading/writing it
	//	never changes full_rebuild itself. Defaults to Other: the !same_shader
	//	path below never runs the per-entry loop, so it has no entry-level
	//	fingerprint to blame - same bucket a first-use pipeline/shader-key
	//	miss would report.
	enum class R5_DescRebuildCause : u8 { NameFallback, TextureIdentity, SurfaceGeneration, RtGeneration, Other };
	R5_DescRebuildCause rebuild_cause = R5_DescRebuildCause::Other;
	BOOL full_rebuild = !same_shader;
	//	Image entries whose fingerprint failed this draw: bit i = dc.entries[i]
	//	(R5_MaxDescriptorWrites is 64, so a u64 covers every entry). Instead of
	//	the first failure forcing a whole-list assemble(), every failed entry is
	//	re-resolved on its own below - see assemble()'s PARTIAL MODE.
	u64 stale_mask = 0;
	u32 stale_count = 0;
	u32 buffer_entry_count = 0;
	if (!full_rebuild)
	{
		u64 reg_gen = 0;
		bool reg_gen_read = false;
		for (u32 i = 0; i < dc.write_count; ++i)
		{
			const VK_DescAssemblyCache::Entry& e = dc.entries[i];
			if (e.is_buffer)
			{
				++buffer_entry_count; // buffer entries are always the leading run of the list
				continue; // refreshed below regardless of validity - never forces a rebuild
			}
			if (e.bind)
			{
				//	Dependency 9: a graphics Buffer<T> SRV. Re-resolve through the same
				//	call the walk makes; the view and the creation token must both
				//	match what the entry was built from (a buffer recreated under a
				//	recycled VkBufferView handle moves the token).
				VK_TexelBufferBinding lb;
				r5_resolve_texel_bind(*e.bind, find_texture(e.stage, e.slot), lb);
				if (lb.view != e.texel_view || lb.token != e.texel_token)
				{
					stale_mask |= u64(1) << i;
					++stale_count; // cause stays Other if the partial path has to fall back
				}
				continue;
			}
			if (VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE != e.type)
			{
				//	VK_DESCRIPTOR_TYPE_SAMPLER: nothing to re-check on the most recently used
				//	way - dependency 6. A restored way re-reads the live VkSampler instead of
				//	trusting `state`'s pointer identity across draws that used other states.
				if (restored && VK_DESCRIPTOR_TYPE_SAMPLER == e.type)
				{
					VkSampler live = find_sampler(e.stage, e.slot);
					if (VK_NULL_HANDLE == live)
						live = TexturesVK.FallbackSampler();
					if (live != dc.images[i].sampler)
					{
						stale_mask |= u64(1) << i;
						++stale_count; // cause stays Other if the partial path has to fall back
					}
				}
				continue;
			}

			CTexture* slot_t = find_texture(e.stage, e.slot);
			CTexture* t = nullptr; // the texture this entry's descriptor names, if it is still valid
			R5_DescRebuildCause cause = R5_DescRebuildCause::Other;
			bool stale = false;
			if (e.name_fallback)
			{
				//	Dependency 8. The slot was null when this entry was built and the
				//	name lookup (find-only, registry-backed) resolved `e.texture`
				//	(possibly null). That result stays valid while: the slot is STILL
				//	null (a bound slot wins over the name), the registry generation is
				//	unchanged (no texture registered or died since - the only way the
				//	lookup could answer differently), and, below, the resolved
				//	texture's surface is unchanged.
				if (!reg_gen_read)
				{
					reg_gen = r5_resources()->TextureRegistryGen();
					reg_gen_read = true;
				}
				if (slot_t || e.name_fallback_reg_gen != reg_gen)
				{
					stale = true;
					cause = R5_DescRebuildCause::NameFallback;
				}
				else
					t = e.texture;
			}
			else if (!slot_t || slot_t != e.texture)
			{
				stale = true;
				cause = R5_DescRebuildCause::TextureIdentity;
			}
			else
				t = slot_t;

			if (!stale && t)
			{
				const VkImage new_surface = (VkImage)t->surface_get_for_bind();
				if (new_surface != e.surface || t->vk_view_token() != e.view_token)
				{
					stale = true;
					//	Proven, not guessed: only call this an RT regeneration
					//	when the entry's surface was itself resolved through
					//	VK_RenderTargets at build time AND the registry's
					//	creation counter has since moved past that sample -
					//	see VK_DescAssemblyCache::Entry::rt_generation_at_build.
					//	A surface swap the RT registry never owned, or an
					//	RT-owned surface whose generation has not moved, is
					//	SurfaceGeneration instead.
					cause =
					    (e.surface_is_rt && RenderTargetsVK.CreationGeneration() != e.rt_generation_at_build)
					        ? R5_DescRebuildCause::RtGeneration
					        : R5_DescRebuildCause::SurfaceGeneration;
				}
				else
				{
					//	Entry validated: this exact texture is reused for this
					//	draw without a full assemble() - still evaluated for the
					//	descriptor, so it must not read as stale (see
					//	vkSH_Texture.h's MarkUsedThisFrame comment).
					MarkUsedThisFrame(t);
				}
			}
			if (stale)
			{
				stale_mask |= u64(1) << i;
				if (0 == stale_count++)
					rebuild_cause = cause; // reported only if the partial path below has to fall back
			}
		}

		if (stale_count)
		{
			//	Same shader (ctable/layout/samplers/state/sampler generation), so the
			//	write list's shape is unchanged and only texture slots moved: re-resolve
			//	just the failed SAMPLED_IMAGE entries in place. Anything that does not
			//	line up (the walk ends somewhere other than the cached count) falls back
			//	to the full rebuild below, which rewrites everything.
			u32 walked = 0;
			const BOOL ok = assemble(dc.buffers, dc.images, dc.views, dc.writes, dc.entries, walked, stale_mask,
			    buffer_entry_count);
			if (ok && walked == dc.write_count)
			{
				++DrawStatsVK.descriptor_partial_rebuilds;
				DrawStatsVK.descriptor_partial_entries += stale_count;
				DrawStatsVK.descriptor_image_entries_rebuilt += stale_count;
			}
			else
				full_rebuild = TRUE;
		}
	}

	if (full_rebuild)
	{
		if (!assemble(dc.buffers, dc.images, dc.views, dc.writes, dc.entries, dc.write_count, 0, 0))
		{
			dh.valid = FALSE;
			return FALSE;
		}
		dh.ctable = ctable;
		dh.samplers = pso.samplers;
		dh.state = draw_state;
		dh.layout = pso.layout;
		dh.sampler_generation = s_sampler_sweep_gen;
		dh.valid = TRUE;
		++DrawStatsVK.descriptor_full_assembles_performed;
		switch (rebuild_cause)
		{
		case R5_DescRebuildCause::NameFallback: ++DrawStatsVK.descriptor_full_rebuild_name_fallback; break;
		case R5_DescRebuildCause::TextureIdentity: ++DrawStatsVK.descriptor_full_rebuild_texture_identity; break;
		case R5_DescRebuildCause::SurfaceGeneration: ++DrawStatsVK.descriptor_full_rebuild_surface_generation; break;
		case R5_DescRebuildCause::RtGeneration: ++DrawStatsVK.descriptor_full_rebuild_rt_generation; break;
		default: ++DrawStatsVK.descriptor_full_rebuild_other; break;
		}
		for (u32 i = 0; i < dc.write_count; ++i)
		{
			if (dc.entries[i].is_buffer)
				++DrawStatsVK.descriptor_buffer_entries_rebuilt;
			else
				++DrawStatsVK.descriptor_image_entries_rebuilt;
		}
	}
	else
	{
		++DrawStatsVK.descriptor_full_assembles_avoided;
		//	Image entries need no refresh on a hit: each was validated above (a stale one
		//	was re-resolved or forced the full rebuild), so only the reused count moves.
		//	Refresh every buffer entry in place. dc.writes[i].pBufferInfo
		//	already points at dc.buffers[i] - set once, the draw this entry
		//	was first appended - so overwriting this struct's contents is
		//	sufficient; the write itself names the same binding/type it
		//	always did (dependency 1: unchanged while `same_shader` holds)
		//	and does not need touching. Mirrors assemble()'s own buffer loop
		//	exactly - same upload-or-not branch, same MarkDrawn cadence - so
		//	a refreshed entry is byte-identical to what a full assemble() of
		//	this same live state would have produced.
		DrawStatsVK.descriptor_image_entries_reused += (dc.write_count - buffer_entry_count) - stale_count;
		for (u32 i = 0; i < buffer_entry_count; ++i)
		{
			VK_DescAssemblyCache::Entry& e = dc.entries[i];
			//	A palette set for this draw (vkSkinBones.h) is bound in place of the shadow.
			if (const VK_SkinBind* skin = vk_skin_pending_for(e.shadow))
			{
				dc.buffers[i] = {skin->buffer, skin->offset, R5_SKIN_BLOCK_BYTES};
				++DrawStatsVK.descriptor_buffer_entries_refreshed;
				continue;
			}
			VK_ConstantBufferShadow& shadow = *e.shadow;
			u32 offset = shadow.RingOffset();
			VkBuffer offset_buffer = shadow.RingBuffer();
			if (shadow.Changed() || shadow.RingFrame() != Device.dwFrame ||
			    shadow.RingSize() < shadow.ActiveSize())
			{
				shadow.SyncFromRing();
				void* dst = ConstantRingVK.Alloc(shadow.ActiveSize(), offset, offset_buffer);
				if (!dst)
				{
					//	Ring genuinely full - the same failure assemble()
					//	itself would hit walking this slot, and the same
					//	response: drop the draw.
					r5_report_gap("constant ring slice full - draw skipped");
					dh.valid = FALSE;
					return FALSE;
				}
				memcpy(dst, shadow.Data(), shadow.ActiveSize());
				r5_skin_note_block(u32(shadow.ActiveSize()));
				shadow.MarkUploaded(offset_buffer, offset, Device.dwFrame, shadow.ActiveSize());
			}
			//	This command reads that slice when the GPU reaches it, so the
			//	next direct write through this shadow must take a fresh one -
			//	the same bookkeeping assemble()'s buffer loop does, paid every
			//	draw because the refresh happens every draw.
			shadow.MarkDrawn();
			dc.buffers[i] = {offset_buffer, offset, shadow.ActiveSize()};
			++DrawStatsVK.descriptor_buffer_entries_refreshed;
		}
	}

	//	VERIFICATION MODE (dxdebug only, compare-only, SAMPLED 1-in-64 -
	//	R5_DescAuditSampleMask): only reachable when the fast path above
	//	avoided a full assemble() - the `if (full_rebuild)` branch already IS
	//	the real walk, comparing it against itself would only prove memcpy
	//	works. Re-runs it into scratch storage and diffs the result against
	//	what the fast path is about to let the push section below reuse.
	//	Timed with its own QPC pair, taken only on a sampled draw, so its
	//	cost reads separately from `prep` (s_desc_audit_ticks, subtracted
	//	back out by vk_submit_draw's report) instead of silently inflating
	//	it. None of assemble()'s Alloc()/memcpy/MarkUploaded side effects can
	//	fire here for a buffer entry: the refresh above already re-tested
	//	and, if needed, acted on the exact same condition against the exact
	//	same live shadow a few lines up, so MarkUploaded already cleared
	//	Changed() and this rerun takes the no-reupload branch.
	//	A draw that took the partial path is audited at 1-in-8 of such draws on top of
	//	the ordinary 1-in-64 of every non-full draw: the partial rewrite is the newest
	//	way an entry can end up wrong, and its draws are far rarer than clean ones.
	static u32 s_desc_partial_audit_counter = 0;
	const bool partial_audit = RenderDebug::Enabled() && stale_count && !full_rebuild && 0 == (s_desc_partial_audit_counter++ & 7);
	//	A restored way (cache hit on a non-MRU way) is audited at 1-in-8 as well: it is the
	//	newest way a list can be reused, and restores are a small fraction of draws.
	static u32 s_desc_hit_audit_counter = 0;
	const bool hit_audit = RenderDebug::Enabled() && restored && !full_rebuild && 0 == (s_desc_hit_audit_counter++ & 7);
	//	Hoisted out of the condition so the STALE line below can say which sampling rule fired.
	//	The counter still ticks exactly once per (dxdebug && !full_rebuild) draw; partial_audit
	//	and hit_audit already carry both of those operands.
	const bool audit_sampled =
	    RenderDebug::Enabled() && !full_rebuild && 0 == (s_desc_audit_counter++ & R5_DescAuditSampleMask);
	if (audit_sampled || partial_audit || hit_audit)
	{
		const u64 t_audit0 = CPU::QPC();
		static VkDescriptorBufferInfo s_verify_buffers[R5_MaxDescriptorWrites];
		static VkDescriptorImageInfo s_verify_images[R5_MaxDescriptorWrites];
		static VkBufferView s_verify_views[R5_MaxDescriptorWrites];
		static VkWriteDescriptorSet s_verify_writes[R5_MaxDescriptorWrites];
		//	Fingerprints of the live re-resolve, recorded only so the STALE line can say what the
		//	walk saw (texture, surface, name-fallback); assemble() writes them and reads nothing back.
		static VK_DescAssemblyCache::Entry s_verify_entries[R5_MaxDescriptorWrites];
		u32 verify_count = 0;
		const BOOL verify_ok = assemble(s_verify_buffers, s_verify_images, s_verify_views, s_verify_writes, s_verify_entries, verify_count, 0, 0);

		BOOL mismatch = !verify_ok || (verify_count != dc.write_count);
		u32 bad_index = ~0u;
		for (u32 i = 0; !mismatch && i < verify_count; ++i)
		{
			if (s_verify_writes[i].dstBinding != dc.writes[i].dstBinding ||
			    s_verify_writes[i].descriptorType != dc.writes[i].descriptorType)
			{
				mismatch = TRUE;
				bad_index = i;
				break;
			}
			if (s_verify_writes[i].pBufferInfo)
			{
				if (0 != memcmp(&s_verify_buffers[i], &dc.buffers[i], sizeof(VkDescriptorBufferInfo)))
				{
					mismatch = TRUE;
					bad_index = i;
					break;
				}
			}
			else if (s_verify_writes[i].pImageInfo)
			{
				if (!r5_image_info_equal(s_verify_images[i], dc.images[i]))
				{
					mismatch = TRUE;
					bad_index = i;
					break;
				}
			}
			else if (s_verify_writes[i].pTexelBufferView)
			{
				//	Compared by value: the dummy's write names an HWVK member, a live one names
				//	views[i], and a stale cached view is the fault this audit exists to catch.
				if (!dc.writes[i].pTexelBufferView || *s_verify_writes[i].pTexelBufferView != *dc.writes[i].pTexelBufferView)
				{
					mismatch = TRUE;
					bad_index = i;
					break;
				}
			}
		}
		//	Stream-race classification (4B-P3f). Every differing entry must be a SAMPLED_IMAGE
		//	whose cached side is the stand-in for a texture that had NO surface when this draw
		//	resolved it, and whose live side is that same texture's real surface, now loaded:
		//	the texture finished streaming between this draw's validation (which re-reads
		//	surface_get_for_bind() for every non-fallback image entry, every draw) and the audit's
		//	second resolve. Anything else - a buffer, a binding/type/count change, a name-fallback
		//	entry, a different texture, a nonzero cached surface, a layout or sampler difference, a
		//	texture not yet loaded - keeps the STALE error path below.
		if (mismatch && verify_ok && verify_count == dc.write_count)
		{
			BOOL stream_race = TRUE, any_image_diff = FALSE;
			for (u32 i = 0; stream_race && i < verify_count; ++i)
			{
				const VkWriteDescriptorSet& cw = dc.writes[i];
				const VkWriteDescriptorSet& lw = s_verify_writes[i];
				if (lw.dstBinding != cw.dstBinding || lw.descriptorType != cw.descriptorType)
				{
					stream_race = FALSE;
					break;
				}
				if (lw.pBufferInfo)
				{
					if (0 != memcmp(&s_verify_buffers[i], &dc.buffers[i], sizeof(VkDescriptorBufferInfo)))
						stream_race = FALSE;
					continue;
				}
				if (!lw.pImageInfo || r5_image_info_equal(s_verify_images[i], dc.images[i]))
					continue;
				any_image_diff = TRUE;
				const VkDescriptorImageInfo& ci = dc.images[i];
				const VkDescriptorImageInfo& li = s_verify_images[i];
				const VK_DescAssemblyCache::Entry& ce = dc.entries[i];
				const VK_DescAssemblyCache::Entry& le = s_verify_entries[i];
				CTexture* lt = le.texture;
				const VK_SamplerBind* sb = nullptr;
				if (pso.samplers)
					for (const VK_SamplerBind& s : *pso.samplers)
						if (s.binding == cw.dstBinding && s.type == cw.descriptorType)
						{
							sb = &s;
							break;
						}
				const VkImageView standin = sb ? TexturesVK.FallbackViewFor(sb->dim) : VK_NULL_HANDLE;
				stream_race = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == cw.descriptorType && lt && ce.texture == lt &&
				    !ce.name_fallback && !le.name_fallback && VK_NULL_HANDLE == ce.surface &&
				    VK_NULL_HANDLE != le.surface && standin && ci.imageView == standin && li.imageView != standin &&
				    ci.imageLayout == li.imageLayout && ci.sampler == li.sampler && lt->flags.bLoaded.load() &&
				    !lt->vk_is_loading() && (VkImage)lt->surface_get_raw() == le.surface;
			}
			if (stream_race && any_image_diff)
			{
				++s_desc_cache_stream_race;
				mismatch = FALSE;
			}
		}
		if (restored)
		{
			++s_desc_cache_hit_audits;
			if (mismatch)
				++s_desc_cache_stale;
		}
		if (mismatch)
		{
			++DrawStatsVK.descriptor_stale_mismatches;
			//	Budgeted: a dependency miss is systematic, one line per way kind is plenty.
			static u32 s_stale_logged = 0;
			if (s_stale_logged < 16)
			{
				++s_stale_logged;
				//	Detail of the FIRST mismatching entry, appended after the original text so log
				//	parsers keyed on that prefix keep matching. Handles print raw (%llx); "cached" is
				//	what the draw would have pushed, "live" is the audit's own re-resolve a moment later.
				auto hv = [](auto v) -> unsigned long long { return (unsigned long long)(uintptr_t)v; };
				auto dtype_name = [](VkDescriptorType t) -> const char*
				{
					switch (t)
					{
					case VK_DESCRIPTOR_TYPE_SAMPLER: return "SAMPLER";
					case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: return "SAMPLED_IMAGE";
					case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return "STORAGE_IMAGE";
					case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return "UNIFORM_BUFFER";
					default: return "OTHER";
					}
				};
				string2048 detail;
				detail[0] = 0;
				if (!verify_ok)
					xr_strcpy(detail, "live re-resolve failed (constant ring full)");
				else if (verify_count != dc.write_count || bad_index >= verify_count)
					xr_sprintf(detail, "list shape differs: cached %u writes, live %u (no single bad entry)",
					    dc.write_count, verify_count);
				else
				{
					const VkWriteDescriptorSet& cw = dc.writes[bad_index];
					const VkWriteDescriptorSet& lw = s_verify_writes[bad_index];
					const VK_DescAssemblyCache::Entry& ce = dc.entries[bad_index];
					const VK_DescAssemblyCache::Entry& le = s_verify_entries[bad_index];
					if (lw.dstBinding != cw.dstBinding || lw.descriptorType != cw.descriptorType)
						xr_sprintf(detail, "set 1 binding differs: cached %u %s, live %u %s",
						    cw.dstBinding, dtype_name(cw.descriptorType), lw.dstBinding,
						    dtype_name(lw.descriptorType));
					else if (lw.pTexelBufferView)
					{
						xr_sprintf(detail,
						    "set 1 binding %u %s (texel buffer entry, resource '%s') | cached view %llx token %llu | "
						    "live view %llx token %llu",
						    cw.dstBinding, dtype_name(cw.descriptorType),
						    ce.bind ? ce.bind->name.c_str() : "?", hv(ce.texel_view), (unsigned long long)ce.texel_token,
						    hv(le.texel_view), (unsigned long long)le.texel_token);
					}
					else if (lw.pBufferInfo)
					{
						const VkDescriptorBufferInfo& cb = dc.buffers[bad_index];
						const VkDescriptorBufferInfo& lb = s_verify_buffers[bad_index];
						const VK_ConstantBufferShadow* sh = ce.shadow;
						xr_sprintf(detail,
						    "set 1 binding %u %s (cbuffer entry) | cached buffer %llx offset %llu range %llu | "
						    "live buffer %llx offset %llu range %llu | shadow %p ring frame %u size %u active %u "
						    "changed %d (live shadow %p)",
						    cw.dstBinding, dtype_name(cw.descriptorType), hv(cb.buffer), (unsigned long long)cb.offset,
						    (unsigned long long)cb.range, hv(lb.buffer), (unsigned long long)lb.offset,
						    (unsigned long long)lb.range, (const void*)sh, sh ? sh->RingFrame() : 0u,
						    sh ? sh->RingSize() : 0u, sh ? sh->ActiveSize() : 0u, sh ? int(sh->Changed()) : -1,
						    (const void*)le.shadow);
					}
					else
					{
						const VkDescriptorImageInfo& ci = dc.images[bad_index];
						const VkDescriptorImageInfo& li = s_verify_images[bad_index];
						const VK_SamplerBind* sb = nullptr;
						if (pso.samplers)
							for (const VK_SamplerBind& s : *pso.samplers)
								if (s.binding == cw.dstBinding && s.type == cw.descriptorType)
								{
									sb = &s;
									break;
								}
						const VkImageView standin = sb ? TexturesVK.FallbackViewFor(sb->dim) : VK_NULL_HANDLE;
						//	The cached texture is only dereferenced when it is the very texture the live walk
						//	resolved (validated this draw); otherwise its pointer is printed bare.
						CTexture* lt = le.texture;
						const bool same_tex = ce.texture == le.texture;
						//	Consistent snapshot of the texture's view cache entry (seqlock), same
						//	dereference rule as `lt` above.
						ID3DBaseTexture* peek_surface = nullptr;
						u64 peek_view = 0;
						u32 peek_type = 0;
						const bool peek_ok = lt && lt->vk_view_peek(peek_surface, peek_view, peek_type);
						xr_sprintf(detail,
						    "set 1 binding %u %s resource '%s' stage %u slot %u | texture cached %p '%s' live %p '%s' | "
						    "surface cached %llx live %llx raw-now %llx | name-fallback cached %d live %d reg-gen "
						    "cached %llu live %llu | view cached %llx live %llx stand-in %d/%d | layout cached %d live %d | "
						    "sampler cached %llx live %llx | differs: sampler %d view %d layout %d | "
						    "texture state loading %d loaded %d view-cache surface %llx view %llx",
						    cw.dstBinding, dtype_name(cw.descriptorType), sb ? sb->name.c_str() : "?",
						    u32(ce.stage), u32(ce.slot), (void*)ce.texture,
						    (same_tex && lt) ? lt->cName.c_str() : "<n/a>", (void*)le.texture,
						    lt ? lt->cName.c_str() : "<none>", hv(ce.surface), hv(le.surface),
						    lt ? hv(lt->surface_get_raw()) : 0ull, int(ce.name_fallback), int(le.name_fallback),
						    (unsigned long long)ce.name_fallback_reg_gen, (unsigned long long)le.name_fallback_reg_gen,
						    hv(ci.imageView), hv(li.imageView),
						    (standin && ci.imageView == standin) ? 1 : (standin ? 0 : -1),
						    (standin && li.imageView == standin) ? 1 : (standin ? 0 : -1), int(ci.imageLayout),
						    int(li.imageLayout), hv(ci.sampler), hv(li.sampler), int(ci.sampler != li.sampler),
						    int(ci.imageView != li.imageView), int(ci.imageLayout != li.imageLayout),
						    lt ? int(lt->vk_is_loading()) : -1, lt ? int(lt->flags.bLoaded.load()) : -1,
						    peek_ok ? hv(peek_surface) : 0ull, peek_ok ? (unsigned long long)peek_view : 0ull);
					}
				}
				RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				    "VK desc cache: STALE list on %s (way %u, entry %d of %u, verify count %u, shader '%s') - "
				    "an input of the assembled descriptor list is not covered by the cache's checks | "
				    "frame %u pass '%s' ps '%s' vs '%s' audit %s%s%s stale-entries-this-draw %u buffer-entries %u | %s",
				    restored ? "a cache hit (restored way)" : "the most recently used way", way_index,
				    int(bad_index), dc.write_count, verify_count, ps_name ? ps_name : (vs_name ? vs_name : "?"),
				    frame_now, RenderScopeVK.PassName() ? RenderScopeVK.PassName() : "?", ps_name ? ps_name : "?",
				    vs_name ? vs_name : "?", audit_sampled ? "[1-in-64]" : "", partial_audit ? "[partial 1-in-8]" : "",
				    hit_audit ? "[restore 1-in-8]" : "", stale_count, buffer_entry_count, detail);
			}
		}
		++DrawStatsVK.descriptor_audit_samples;
		s_desc_audit_ticks += CPU::QPC() - t_audit0;
	}

	// --- set 0 (canonical samplers) -----------------------------------------
	//	Bound once per command buffer, and again only when the set itself was
	//	rebuilt by a console aniso/bias change. Every graphics layout names the
	//	same VkDescriptorSetLayout at set 0 and set 0 is the lowest set, so
	//	neither a pipeline bind nor the set-1 push below (through any layout)
	//	ever disturbs it, and rebinding it through the current layout leaves a
	//	set 1 recorded under another compatible layout valid (the binding rule
	//	only disturbs HIGHER sets, and only when the replaced set was bound
	//	through an incompatible layout - never the case here). Nothing is
	//	written per draw - the set is complete when it is allocated.
	{
		const VkDescriptorSet canon = SamplerCacheVK.CanonSet();
		if (c.canon_set != canon)
		{
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso.layout, R5_SET_GRAPHICS_CANON, 1,
			                        &canon, 0, nullptr);
			c.canon_set = canon;
		}
	}

	// --- set 1 (per-draw push set) -------------------------------------------
	//	The push itself reads dc.writes/dc.write_count: whether `dc` was just
	//	rebuilt above or reused unchanged, it names exactly what this draw's
	//	shader needs. VK_DrawStateCache::DescriptorsMatch still
	//	runs every draw: it answers a DIFFERENT question (does the command
	//	buffer already hold this content), which a clean assembly does not
	//	answer by itself - a cmd/scope reset or an intervening pipeline bind
	//	can drop that memo while this cache's own list stays perfectly valid.
	//	pso.set0 (3.5C-3) means set 1 is a normal set layout because the shader
	//	declares more bindings than maxPushDescriptors: the same write list is
	//	written into a set allocated from this frame slot's pool and bound,
	//	instead of pushed. The by-value memo applies unchanged - an identical
	//	list under the same layout means the command buffer already has a set
	//	with this content bound, so neither the allocation nor the bind repeats.
	//	Layouts with set0 == nullptr (every shader of <= maxPushDescriptors
	//	bindings) never leave the push branch below.
	if (dc.write_count || pso.set0)
	{
		if (c.DescriptorsMatch(pso.layout, dc.writes, dc.write_count))
			++DrawStatsVK.descriptor_pushes_skipped;
		else
		{
			if (pso.set0)
			{
				const VkDescriptorSet set0 = FrameLoopVK.AllocSet0(*pso.set0);
				if (VK_NULL_HANDLE == set0)
				{
					//	AllocSet0 already logged and counted it (set0_alloc_failures,
					//	hard failure). Exhaustion of a pool never reaches here - it
					//	grows a new one - so this is a genuine driver failure.
					r5_report_gap("per-draw fallback descriptor set unavailable - draw skipped");
					return FALSE;
				}
				//	dstSet is the only field that differs from the push form; the
				//	cached list is rewritten in place (push ignores it, and the
				//	memo and the audit never read it).
				for (u32 i = 0; i < dc.write_count; ++i)
					dc.writes[i].dstSet = set0;
				if (dc.write_count)
					vkUpdateDescriptorSets(HWVK.device, dc.write_count, dc.writes, 0, nullptr);
				vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso.layout, R5_SET_GRAPHICS_DRAW, 1,
				                        &set0, 0, nullptr);
			}
			else
				HWVK.vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pso.layout, R5_SET_GRAPHICS_DRAW,
				                            dc.write_count, dc.writes);
			c.DescriptorsRecorded(pso.layout, dc.writes, dc.write_count);
			++DrawStatsVK.descriptor_pushes;
		}
	}
	//	A draw that pushes nothing changes nothing, so the memo keeps naming what
	//	the buffer holds and is deliberately left alone here.

	// --- geometry ----------------------------------------------------------
	//	The dynamic streams slice their allocation per frame in flight and hand
	//	out offsets relative to the current slice, so the slice base goes on the
	//	bind. It cannot be folded into the base-vertex value instead: a byte
	//	base is not generally a multiple of the stride.
	if (vb)
	{
		VkBuffer buf = (VkBuffer)vb->handle;
		VkDeviceSize offset = (vb == Vertex.vk.Buffer()) ? Vertex.vk.FrameBase() : 0;
		//	A batch draws out of one buffer at one slice base, so this is the
		//	same handle and offset draw after draw. A draw with no vertex buffer
		//	rebinds nothing and leaves the cache alone, which stays true because
		//	the binding it describes is still what the buffer holds.
		if (buf != c.vb || offset != c.vb_offset)
		{
			c.vb = buf;
			c.vb_offset = offset;
			vkCmdBindVertexBuffers(cmd, 0, 1, &buf, &offset);
			++DrawStatsVK.buffer_binds_issued;
		}
		else
			++DrawStatsVK.buffer_binds_skipped;
	}

	if (indexed && ib)
	{
		VkBuffer buf = (VkBuffer)ib->handle;
		VkDeviceSize offset = (ib == Index.vk.Buffer()) ? Index.vk.FrameBase() : 0;
		//	16-bit throughout: _IndexStream and every static index buffer the
		//	engine builds are u16 - so the index type is not part of the
		//	identity, the handle and offset are the whole binding.
		if (buf != c.ib || offset != c.ib_offset)
		{
			c.ib = buf;
			c.ib_offset = offset;
			vkCmdBindIndexBuffer(cmd, buf, offset, VK_INDEX_TYPE_UINT16);
			++DrawStatsVK.buffer_binds_issued;
		}
		else
			++DrawStatsVK.buffer_binds_skipped;
	}

	return TRUE;
}

void vk_submit_draw(u32 count, u32 first, u32 baseVertex, BOOL indexed, u32 verts, u32 polys)
{
	//	Draw-cost split. The renderer's own 'VK draw split:' report times
	//	d.v->Render(LOD) as one 'submit' bucket and cannot tell, from that side
	//	of the call, whether the cost sits inside PrepareDrawVK (pipeline
	//	lookup/bind, the 14 dynamic states, the constant ring walk, the
	//	texture/sampler descriptor assembly and push, the vertex/index bind) or
	//	in the vkCmdDrawIndexed/vkCmdDraw call itself. These two ticks answer
	//	that.
	//
	//	Two ticks, not five: at thousands of draws a frame, a five-bucket split
	//	would cost ten CPU::QPC() reads per draw - measurement heavy enough to
	//	distort the thing measured. `prep` times the whole PrepareDrawVK call and
	//	`cmd` times only the draw command, four CPU::QPC() reads total, whether or
	//	not the draw is later skipped. Whether `prep` is dominated by descriptor
	//	assembly, geometry rebinding or ring upload is answered by the POD
	//	counters the report below prints alongside it, never by a third tick:
	//	time the whole path and separate the steps with counters.
	//
	//	Phase-gated to PHASE_NORMAL: vk_submit_draw is the ONE submission funnel
	//	for every VK draw in a frame, not only the sorted flat draw loop the
	//	'submit' bucket measures - smap generation
	//	(PHASE_SMAP/PHASE_POINT/PHASE_SPOT) alone walks tens of thousands of
	//	visuals a frame and would otherwise swamp SUM with draws that bucket
	//	never counts. PHASE_NORMAL still admits HUD/water/emissive/forward/
	//	detail/LOD draws alongside the sorted flat loop, so this window is a
	//	SUPERSET of the 'submit' bucket's population rather than an exact match -
	//	which is why the report below prints an explicit gap against that figure
	//	instead of asserting parity.
	static u64 s_split_prep_ticks = 0, s_split_cmd_ticks = 0;
	static u32 s_split_draws = 0, s_split_frames = 0, s_split_last_frame = 0xFFFFFFFFu;
	static u64 s_split_ring_bytes = 0;
	static u32 s_split_ring_draws = 0;
	static u32 s_split_next_pulse = 0;
	//	The renderer layer's own accumulators for the bucket this reconciles
	//	against - non-static, external linkage, read-only here. Same
	//	forward-declare-without-including pattern r5_throttled and
	//	r__vkdebug_elision below use.
	extern u64 g_draw_split_submit_ticks;
	extern u32 g_draw_split_draws;

	//	Four QPC reads per draw: only on top of -dxdebug AND r__debug_verbose, so a
	//	plain -dxdebug run keeps its draw path unperturbed.
	const bool split_track = RenderDebug::VerboseEnabled() && (RImplementation.phase == CRender::PHASE_NORMAL);
	const u64 t_prep0 = split_track ? CPU::QPC() : 0;
	//	5A-0a: a skinned draw (s_skin.active, set by CSkeletonX::_Render under
	//	-dxdebug) measures its own ring bytes, spill included, in any phase.
	const bool skin_track = s_skin.active;
	const VkDeviceSize ring0 = (split_track || skin_track) ? ConstantRingVK.cursor : 0;
	const VkDeviceSize skin_spill0 = skin_track ? ConstantRingVK.spill_cursor : 0;
	const VkBuffer skin_spill_buf0 = skin_track ? ConstantRingVK.spill_buffer : VK_NULL_HANDLE;

	const BOOL prepared = RCache.PrepareDrawVK(indexed);

	if (skin_track)
	{
		VkDeviceSize skin_bytes = ConstantRingVK.cursor - ring0;
		skin_bytes += (ConstantRingVK.spill_buffer == skin_spill_buf0)
		    ? (ConstantRingVK.spill_cursor - skin_spill0)
		    : ConstantRingVK.spill_cursor;
		r5_skin_note_submit(FALSE != prepared, u64(skin_bytes));
	}

	if (split_track)
	{
		s_split_prep_ticks += CPU::QPC() - t_prep0;
		const VkDeviceSize ring1 = ConstantRingVK.cursor;
		if (ring1 != ring0)
		{
			s_split_ring_bytes += u64(ring1 - ring0);
			++s_split_ring_draws;
		}
		++s_split_draws;
		if (Device.dwFrame != s_split_last_frame)
		{
			s_split_last_frame = Device.dwFrame;
			++s_split_frames;
		}
	}

	if (!prepared)
	{
		++DrawStatsVK.draws_skipped;
		return;
	}

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	const u64 t_cmd0 = split_track ? CPU::QPC() : 0;
	if (indexed)
		vkCmdDrawIndexed(cmd, count, 1, first, baseVertex, 0);
	else
		vkCmdDraw(cmd, count, 1, first, 0);
	if (split_track)
		s_split_cmd_ticks += CPU::QPC() - t_cmd0;

	++DrawStatsVK.draws;
	DrawStatsVK.draw_verts += verts;
	DrawStatsVK.draw_polys += polys;

	//	Elision rate, throttled on wall clock like the frame heartbeat
	//	(r5_stubs.cpp:End) and for the same reason: a per-frame line stretches
	//	with the framerate. Per second, against the draws of that second, how
	//	many commands a re-record-everything draw path would have issued never
	//	reached the driver. A pipeline-bind or dynamic-state figure that
	//	collapses toward zero means something upstream started alternating state
	//	between draws - the batching regressed, not this cache.
	static u32 next_pulse = 0;
	static u32 prev_draws = 0, prev_binds = 0, prev_lookups = 0, prev_dyn = 0, prev_bufs = 0, prev_wt = 0;
	static u64 prev_wt_bytes = 0;
	//	Descriptor pushes report BOTH arms, not just the saving: the pair is the
	//	measurement this optimisation stands or falls on. Skipped/(skipped+pushed)
	//	near 1 says the assembled set is genuinely per-run rather than per-draw;
	//	near 0 says it is per-draw, the cost is irreducible here, and parallel
	//	command recording is the only remaining lever.
	static u32 prev_dskip = 0, prev_dpush = 0;
	//	DynStateChurn instrumentation: cache-reset reasons and the per-state
	//	issued/elided breakdown the aggregate dynstate figures above cannot
	//	distinguish. See vkDraw.h's VK_DrawStats fields for what each names.
	static u32 prev_reset_cmd = 0, prev_reset_scope = 0, prev_reset_bisect = 0;
	static u32 prev_primed = 0, prev_unprimed = 0;
	static u32 prev_issued[VK_DynStateCount] = {}, prev_elided[VK_DynStateCount] = {};
	if (RenderDebug::Enabled() && r5_throttled(next_pulse, 1000))
	{
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK elision: %u draws | %u pipeline binds, %u lookups | %u dynamic state calls | "
		    "%u buffer binds skipped | %u constant write-throughs, %llu KB not copied | "
		    "%u descriptor pushes skipped, %u issued (last second)",
		    DrawStatsVK.draws - prev_draws,
		    DrawStatsVK.pipeline_binds_skipped - prev_binds,
		    DrawStatsVK.pipeline_lookups_skipped - prev_lookups,
		    DrawStatsVK.dynstate_skipped - prev_dyn,
		    DrawStatsVK.buffer_binds_skipped - prev_bufs,
		    DrawStatsVK.direct_writethrough - prev_wt,
		    (DrawStatsVK.direct_bytes_saved - prev_wt_bytes) / 1024,
		    DrawStatsVK.descriptor_pushes_skipped - prev_dskip,
		    DrawStatsVK.descriptor_pushes - prev_dpush);
		prev_draws = DrawStatsVK.draws;
		prev_binds = DrawStatsVK.pipeline_binds_skipped;
		prev_lookups = DrawStatsVK.pipeline_lookups_skipped;
		prev_dyn = DrawStatsVK.dynstate_skipped;
		prev_bufs = DrawStatsVK.buffer_binds_skipped;
		prev_wt = DrawStatsVK.direct_writethrough;
		prev_wt_bytes = DrawStatsVK.direct_bytes_saved;
		prev_dskip = DrawStatsVK.descriptor_pushes_skipped;
		prev_dpush = DrawStatsVK.descriptor_pushes;

		//	Cumulative, not per second: the audit's point is that the mismatch
		//	count stays 0 across a whole session.
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"VK view cache: %u hits, %u fills | desc audit %u checked, %u mismatches (total)",
		    s_view_cache_hits, s_view_cache_fills, s_view_cache_audits, s_view_cache_audit_bad);

		//	Proves or refutes "the cache resets on nearly every draw": if
		//	unprimed tracks draws 1:1, cmd/scope/bisect below name which half
		//	of Reset()'s condition (or the bisect switch) is doing it -
		//	cmd should be ~0 (frame_index only moves once/frame), so a
		//	non-trivial cmd count here is itself the finding. If instead
		//	unprimed stays near zero while the per-state line below still
		//	shows near-zero elided counts, primed draws are individually
		//	failing Changed()/ChangedBytes() - real per-draw value churn,
		//	not a cache lifetime bug (see the note above this block on what
		//	that means).
		const u32 d_primed = DrawStatsVK.dynstate_cache_primed_entries - prev_primed;
		const u32 d_unprimed = DrawStatsVK.dynstate_cache_unprimed_entries - prev_unprimed;
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK dynstate reset: %u cmd | %u scope | %u bisect | %u primed draws, %u unprimed "
		    "(last second)",
		    DrawStatsVK.dynstate_cache_reset_cmd - prev_reset_cmd,
		    DrawStatsVK.dynstate_cache_reset_scope - prev_reset_scope,
		    DrawStatsVK.dynstate_cache_reset_bisect - prev_reset_bisect,
		    d_primed, d_unprimed);
		prev_reset_cmd = DrawStatsVK.dynstate_cache_reset_cmd;
		prev_reset_scope = DrawStatsVK.dynstate_cache_reset_scope;
		prev_reset_bisect = DrawStatsVK.dynstate_cache_reset_bisect;
		prev_primed = DrawStatsVK.dynstate_cache_primed_entries;
		prev_unprimed = DrawStatsVK.dynstate_cache_unprimed_entries;

		//	One issued/elided pair per VK_DynStateId, vkPipeline.cpp's
		//	VK_PipelineManager::Build dynamic_states[] declaration order - the
		//	state named "issued near 100% of draws" here is the
		//	one to chase; "elided near 100%" means that state's own Changed()
		//	guard is healthy and the aggregate figure above is being dragged
		//	down by a different one.
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK dynstate detail (issued/elided): vp %u/%u sc %u/%u cull %u/%u ff %u/%u "
		    "topo %u/%u zt %u/%u zw %u/%u zop %u/%u st %u/%u sop %u/%u scmp %u/%u swr %u/%u "
		    "bc %u/%u sref %u/%u (last second)",
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_VIEWPORT] - prev_issued[VK_DYNSTATE_VIEWPORT],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_VIEWPORT] - prev_elided[VK_DYNSTATE_VIEWPORT],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_SCISSOR] - prev_issued[VK_DYNSTATE_SCISSOR],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_SCISSOR] - prev_elided[VK_DYNSTATE_SCISSOR],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_CULL_MODE] - prev_issued[VK_DYNSTATE_CULL_MODE],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_CULL_MODE] - prev_elided[VK_DYNSTATE_CULL_MODE],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_FRONT_FACE] - prev_issued[VK_DYNSTATE_FRONT_FACE],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_FRONT_FACE] - prev_elided[VK_DYNSTATE_FRONT_FACE],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_PRIMITIVE_TOPOLOGY] -
		        prev_issued[VK_DYNSTATE_PRIMITIVE_TOPOLOGY],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_PRIMITIVE_TOPOLOGY] -
		        prev_elided[VK_DYNSTATE_PRIMITIVE_TOPOLOGY],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_DEPTH_TEST_ENABLE] -
		        prev_issued[VK_DYNSTATE_DEPTH_TEST_ENABLE],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_DEPTH_TEST_ENABLE] -
		        prev_elided[VK_DYNSTATE_DEPTH_TEST_ENABLE],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_DEPTH_WRITE_ENABLE] -
		        prev_issued[VK_DYNSTATE_DEPTH_WRITE_ENABLE],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_DEPTH_WRITE_ENABLE] -
		        prev_elided[VK_DYNSTATE_DEPTH_WRITE_ENABLE],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_DEPTH_COMPARE_OP] -
		        prev_issued[VK_DYNSTATE_DEPTH_COMPARE_OP],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_DEPTH_COMPARE_OP] -
		        prev_elided[VK_DYNSTATE_DEPTH_COMPARE_OP],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_STENCIL_TEST_ENABLE] -
		        prev_issued[VK_DYNSTATE_STENCIL_TEST_ENABLE],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_STENCIL_TEST_ENABLE] -
		        prev_elided[VK_DYNSTATE_STENCIL_TEST_ENABLE],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_STENCIL_OP] - prev_issued[VK_DYNSTATE_STENCIL_OP],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_STENCIL_OP] - prev_elided[VK_DYNSTATE_STENCIL_OP],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_STENCIL_COMPARE_MASK] -
		        prev_issued[VK_DYNSTATE_STENCIL_COMPARE_MASK],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_STENCIL_COMPARE_MASK] -
		        prev_elided[VK_DYNSTATE_STENCIL_COMPARE_MASK],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_STENCIL_WRITE_MASK] -
		        prev_issued[VK_DYNSTATE_STENCIL_WRITE_MASK],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_STENCIL_WRITE_MASK] -
		        prev_elided[VK_DYNSTATE_STENCIL_WRITE_MASK],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_BLEND_CONSTANTS] -
		        prev_issued[VK_DYNSTATE_BLEND_CONSTANTS],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_BLEND_CONSTANTS] -
		        prev_elided[VK_DYNSTATE_BLEND_CONSTANTS],
		    DrawStatsVK.dynstate_issued[VK_DYNSTATE_STENCIL_REFERENCE] -
		        prev_issued[VK_DYNSTATE_STENCIL_REFERENCE],
		    DrawStatsVK.dynstate_elided[VK_DYNSTATE_STENCIL_REFERENCE] -
		        prev_elided[VK_DYNSTATE_STENCIL_REFERENCE]);
		for (u32 i = 0; i < VK_DynStateCount; ++i)
		{
			prev_issued[i] = DrawStatsVK.dynstate_issued[i];
			prev_elided[i] = DrawStatsVK.dynstate_elided[i];
		}
	}

	//	SubmitSplit report: own throttle, independent of the elision pulse
	//	above (that pulse's cadence/content is unrelated and left untouched)
	//	but the same ~1 Hz period, so the two lines land close enough
	//	together in the log to read as one census. The whole-frame counters
	//	below (lookup/bind/dynstate/buffer-bind/descriptor) reuse
	//	PrepareDrawVK's own always-on DrawStatsVK fields exactly like the
	//	elision pulse does - they are NOT phase-gated (every phase's draws
	//	share the same PrepareDrawVK code, so they stay representative of
	//	it), unlike the prep/cmd ticks and the draws/frame count above,
	//	which are PHASE_NORMAL-only (see the note at the top of this
	//	function for why).
	if (RenderDebug::Enabled() && r5_throttled(s_split_next_pulse, 1000))
	{
		static u32 prev_draws_all = 0, prev_no_pipeline = 0;
		static u32 prev_lookup_skip = 0, prev_bind_skip = 0;
		static u32 prev_bufs_skip = 0, prev_bufs_issue = 0;
		static u32 prev_desc_skip = 0, prev_desc_push = 0;
		static u32 prev_full_avoided = 0, prev_full_performed = 0;
		static u32 prev_img_reused = 0, prev_img_rebuilt = 0;
		static u32 prev_buf_refreshed = 0, prev_buf_rebuilt = 0;
		static u32 prev_audit_samples = 0, prev_desc_stale = 0;
		static u32 prev_rebuild_name_fallback = 0, prev_rebuild_texture_identity = 0;
		static u32 prev_rebuild_surface_generation = 0, prev_rebuild_rt_generation = 0, prev_rebuild_other = 0;
		static u32 prev_partial_draws = 0, prev_partial_entries = 0;
		static u32 prev_dyn_issued2[VK_DynStateCount] = {}, prev_dyn_elided2[VK_DynStateCount] = {};

		const u32 draws_all = DrawStatsVK.draws - prev_draws_all;
		const u32 no_pipeline = DrawStatsVK.draws_no_pipeline - prev_no_pipeline;
		//	Lookup is attempted by every draw that reaches the pipeline-key
		//	block, which includes the ones later rejected for having no
		//	pipeline; bind, dynamic state, the constant/descriptor walk and
		//	the geometry rebind only run for draws that pass that gate.
		const u32 lookup_total = draws_all + no_pipeline;
		const u32 lookup_issued = lookup_total - (DrawStatsVK.pipeline_lookups_skipped - prev_lookup_skip);
		const u32 bind_issued = draws_all - (DrawStatsVK.pipeline_binds_skipped - prev_bind_skip);
		u32 dyn_issued = 0, dyn_elided = 0;
		for (u32 i = 0; i < VK_DynStateCount; ++i)
		{
			dyn_issued += DrawStatsVK.dynstate_issued[i] - prev_dyn_issued2[i];
			dyn_elided += DrawStatsVK.dynstate_elided[i] - prev_dyn_elided2[i];
		}
		const u32 bufs_issue = DrawStatsVK.buffer_binds_issued - prev_bufs_issue;
		const u32 bufs_skip = DrawStatsVK.buffer_binds_skipped - prev_bufs_skip;
		const u32 desc_push = DrawStatsVK.descriptor_pushes - prev_desc_push;
		const u32 desc_skip = DrawStatsVK.descriptor_pushes_skipped - prev_desc_skip;
		//	Per-part descriptor-cache figures. `full avoid`/`perf` is one
		//	population (a whole-list assemble() ran, or did not) and stays >= the
		//	push skip rate above, since a clean assembly is a prerequisite for a
		//	matching push. `img reuse`/`rebuild` and `buf refresh`/`rebuild` are
		//	each their own full population - X+Y is every entry of that kind seen
		//	this window - so X/(X+Y) is that HALF's own hit rate, which a single
		//	combined figure would conflate. Expect img reuse well above the
		//	whole-list avoid rate (it tracks the per-material run structure)
		//	while buf refresh sits near 100% of buffer entries every window,
		//	because a moving ring offset must not cost an image rebuild.
		//	`audit` is the sampled dxdebug soundness check (1-in-64 of `full
		//	avoid`'s population - see PrepareDrawVK's verification block); its
		//	own cost is the `audit` ms field above, already subtracted out of
		//	`prep`. `stale` is always expected to be 0 - see that block for what
		//	a nonzero value means.
		const u32 full_avoided = DrawStatsVK.descriptor_full_assembles_avoided - prev_full_avoided;
		const u32 full_performed = DrawStatsVK.descriptor_full_assembles_performed - prev_full_performed;
		const u32 img_reused = DrawStatsVK.descriptor_image_entries_reused - prev_img_reused;
		const u32 img_rebuilt = DrawStatsVK.descriptor_image_entries_rebuilt - prev_img_rebuilt;
		const u32 buf_refreshed = DrawStatsVK.descriptor_buffer_entries_refreshed - prev_buf_refreshed;
		const u32 buf_rebuilt = DrawStatsVK.descriptor_buffer_entries_rebuilt - prev_buf_rebuilt;
		const u32 audit_samples = DrawStatsVK.descriptor_audit_samples - prev_audit_samples;
		const u32 desc_stale = DrawStatsVK.descriptor_stale_mismatches - prev_desc_stale;
		//	D1 attribution - see VK_DrawStats::descriptor_full_rebuild_* for the
		//	invariant: these five sum to `full_performed` above.
		const u32 rebuild_name_fallback =
		    DrawStatsVK.descriptor_full_rebuild_name_fallback - prev_rebuild_name_fallback;
		const u32 rebuild_texture_identity =
		    DrawStatsVK.descriptor_full_rebuild_texture_identity - prev_rebuild_texture_identity;
		const u32 rebuild_surface_generation =
		    DrawStatsVK.descriptor_full_rebuild_surface_generation - prev_rebuild_surface_generation;
		const u32 rebuild_rt_generation =
		    DrawStatsVK.descriptor_full_rebuild_rt_generation - prev_rebuild_rt_generation;
		const u32 rebuild_other = DrawStatsVK.descriptor_full_rebuild_other - prev_rebuild_other;

		const double freq = double(CPU::qpc_freq ? CPU::qpc_freq : 1);
		const float k = s_split_frames ? float(1000.0 / (freq * double(s_split_frames))) : 0.f;
		//	s_desc_audit_ticks is this same window's accumulation (reset below
		//	alongside prep/cmd) of ONLY the dxdebug verification block's own
		//	CPU::QPC() pair. The audit runs inside PrepareDrawVK and therefore
		//	inside that bracket, so it is a subset of s_split_prep_ticks;
		//	subtracting it out here is what keeps `prep` a readable measure of
		//	real assembly cost even under -dxdebug, where the audit otherwise
		//	costs back exactly what the cache saves.
		const u64 audit_ticks = s_desc_audit_ticks;
		const float ms_audit = float(double(audit_ticks) * k);
		//	s_split_prep_ticks only advances under r__debug_verbose while the audit
		//	ticks advance under -dxdebug alone, so clamp rather than print a
		//	negative figure.
		const float ms_prep_raw = float(double(s_split_prep_ticks) * k) - ms_audit;
		const float ms_prep = ms_prep_raw > 0.f ? ms_prep_raw : 0.f;
		const float ms_cmd = float(double(s_split_cmd_ticks) * k);
		const float ms_sum = ms_prep + ms_cmd;
		const u32 draws_per_frame = s_split_frames ? u32(s_split_draws / s_split_frames) : 0;

		const float us_draw_ours = s_split_draws
		    ? float(double(s_split_prep_ticks - audit_ticks + s_split_cmd_ticks) * 1000000.0 /
		            (freq * double(s_split_draws)))
		    : 0.f;
		//	The renderer layer's own figure, read raw rather than delta'd: it
		//	resets g_draw_split_submit_ticks and g_draw_split_draws together on a
		//	cadence this file does not control. Numerator and denominator reset
		//	together, so the RATIO stays a valid instantaneous us/draw wherever
		//	in that window this read lands; only the absolute ticks would need
		//	alignment, and they are never used alone. Zero draws - this read
		//	landing exactly on a reset - prints as 0 rather than dividing by
		//	zero.
		const u32 r5_draws = g_draw_split_draws;
		const float us_draw_r5 = r5_draws
		    ? float(double(g_draw_split_submit_ticks) * 1000000.0 / (freq * double(r5_draws)))
		    : 0.f;
		const float gap_pct =
		    (r5_draws && us_draw_r5 > 0.f) ? (us_draw_ours - us_draw_r5) / us_draw_r5 * 100.f : 0.f;

		{
			//	One notice, not a repeated field: the line below keeps its exact
			//	format for the log parsers, and its prep/cmd figures read 0.000
			//	whenever the per-draw QPC bracket is off.
			static bool s_timing_off_noted = false;
			if (!RenderDebug::VerboseEnabled() && !s_timing_off_noted)
			{
				s_timing_off_noted = true;
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				    "VK submit split: per-draw prep/cmd timing is off (set r__debug_verbose 1); "
				    "those two fields read 0.000, the counters are live");
			}
		}
		RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK submit split: prep %.3f cmd %.3f audit %.3f ms/frame (audit excluded from prep) | "
		    "SUM %.3f ms/frame | draws %u/frame (PHASE_NORMAL "
		    "only, %u frames) | pipeline lookup issued %u/%u bind %u/%u | dynstate issued %u elided %u "
		    "| geom bind issued %u skipped %u | desc push %u skip %u | desc full avoid %u perf %u "
		    "| desc img reuse %u rebuild %u | desc buf refresh %u rebuild %u | desc audit %u/%u stale %u "
		    "| desc rebuild cause: fallback %u identity %u surf_gen %u rt_gen %u other %u "
		    "| ring alloc %u/%u draws, %uKB | "
		    "%.2f us/draw vs r5 submit %.2f us/draw (gap %.1f%%, r5_draws %u; both ~1 Hz, independently "
		    "windowed - approximate)",
		    ms_prep, ms_cmd, ms_audit, ms_sum, draws_per_frame, s_split_frames,
		    lookup_issued, lookup_total, bind_issued, draws_all,
		    dyn_issued, dyn_elided,
		    bufs_issue, bufs_skip, desc_push, desc_skip,
		    full_avoided, full_performed,
		    img_reused, img_rebuilt, buf_refreshed, buf_rebuilt,
		    audit_samples, full_avoided, desc_stale,
		    rebuild_name_fallback, rebuild_texture_identity, rebuild_surface_generation, rebuild_rt_generation,
		    rebuild_other,
		    s_split_ring_draws, s_split_draws, u32(s_split_ring_bytes / 1024),
		    us_draw_ours, us_draw_r5, gap_pct, r5_draws);

		prev_draws_all = DrawStatsVK.draws;
		prev_no_pipeline = DrawStatsVK.draws_no_pipeline;
		prev_lookup_skip = DrawStatsVK.pipeline_lookups_skipped;
		prev_bind_skip = DrawStatsVK.pipeline_binds_skipped;
		prev_bufs_skip = DrawStatsVK.buffer_binds_skipped;
		prev_bufs_issue = DrawStatsVK.buffer_binds_issued;
		prev_desc_skip = DrawStatsVK.descriptor_pushes_skipped;
		prev_desc_push = DrawStatsVK.descriptor_pushes;
		prev_full_avoided = DrawStatsVK.descriptor_full_assembles_avoided;
		prev_full_performed = DrawStatsVK.descriptor_full_assembles_performed;
		prev_img_reused = DrawStatsVK.descriptor_image_entries_reused;
		prev_img_rebuilt = DrawStatsVK.descriptor_image_entries_rebuilt;
		prev_buf_refreshed = DrawStatsVK.descriptor_buffer_entries_refreshed;
		prev_buf_rebuilt = DrawStatsVK.descriptor_buffer_entries_rebuilt;
		prev_audit_samples = DrawStatsVK.descriptor_audit_samples;
		prev_desc_stale = DrawStatsVK.descriptor_stale_mismatches;
		prev_rebuild_name_fallback = DrawStatsVK.descriptor_full_rebuild_name_fallback;
		prev_rebuild_texture_identity = DrawStatsVK.descriptor_full_rebuild_texture_identity;
		prev_rebuild_surface_generation = DrawStatsVK.descriptor_full_rebuild_surface_generation;
		prev_rebuild_rt_generation = DrawStatsVK.descriptor_full_rebuild_rt_generation;
		prev_rebuild_other = DrawStatsVK.descriptor_full_rebuild_other;
		for (u32 i = 0; i < VK_DynStateCount; ++i)
		{
			prev_dyn_issued2[i] = DrawStatsVK.dynstate_issued[i];
			prev_dyn_elided2[i] = DrawStatsVK.dynstate_elided[i];
		}

		s_split_prep_ticks = 0;
		s_split_cmd_ticks = 0;
		s_split_draws = 0;
		s_split_frames = 0;
		s_split_ring_bytes = 0;
		s_split_ring_draws = 0;
		s_desc_audit_ticks = 0;

		//	4A-0a Step-0 gate lines. New lines only - the `VK submit split` line
		//	above keeps its exact format (log parsers read it). Window deltas:
		//	each counter is drained (zeroed) here.
		{
			//	4B-P3: the R5_DescWays-way assembly cache (s_desc_ways). Population: draws whose most
			//	recently used way missed on the key.
			{
				const u32 ch = s_desc_cache_hits, cm = s_desc_cache_misses;
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
				    "VK desc cache: hits %u misses %u (%.1f%%) evicted %u stale %u [hit audits %u] | stream-race %u",
				    ch, cm, (ch + cm) ? 100.0f * float(ch) / float(ch + cm) : 0.f, s_desc_cache_evicted,
				    s_desc_cache_stale, s_desc_cache_hit_audits, s_desc_cache_stream_race);
				s_desc_cache_hits = s_desc_cache_misses = s_desc_cache_evicted = 0;
				s_desc_cache_stale = s_desc_cache_hit_audits = s_desc_cache_stream_race = 0;
			}

			//	4A-2 partial descriptor rebuilds (see VK_DrawStats::descriptor_partial_*).
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			    "VK desc partial: %u draws re-resolved %u image entries in place (full assemble avoided; "
			    "last second)",
			    DrawStatsVK.descriptor_partial_rebuilds - prev_partial_draws,
			    DrawStatsVK.descriptor_partial_entries - prev_partial_entries);
			prev_partial_draws = DrawStatsVK.descriptor_partial_rebuilds;
			prev_partial_entries = DrawStatsVK.descriptor_partial_entries;

			u32 sk[2][VK_SkinBoneHist::Buckets];
			u64 sk_bones[2];
			for (u32 cls = 0; cls < 2; ++cls)
			{
				for (u32 b = 0; b < VK_SkinBoneHist::Buckets; ++b)
					sk[cls][b] = s_skin_bone_hist.calls[cls][b].exchange(0, std::memory_order_relaxed);
				sk_bones[cls] = s_skin_bone_hist.bones[cls].exchange(0, std::memory_order_relaxed);
			}
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			    "VK skel bones (skinned draws by bone count <=8/16/24/32/48/65/>65): normal %u/%u/%u/%u/%u/%u/%u "
			    "(%llu bones) | shadow %u/%u/%u/%u/%u/%u/%u (%llu bones)",
			    sk[0][0], sk[0][1], sk[0][2], sk[0][3], sk[0][4], sk[0][5], sk[0][6], sk_bones[0],
			    sk[1][0], sk[1][1], sk[1][2], sk[1][3], sk[1][4], sk[1][5], sk[1][6], sk_bones[1]);

			//	4A-1: bulk bone-palette write + its 1-in-64-frame verify. `bad` must read 0;
			//	the total is cumulative so a single bad window stays visible.
			static u64 s_bp_bad_total = 0;
			const u32 bp_calls = BonePaletteStatsVK.bulk_calls.exchange(0, std::memory_order_relaxed);
			const u64 bp_rows = BonePaletteStatsVK.bulk_rows.exchange(0, std::memory_order_relaxed);
			const u32 bp_vcalls = BonePaletteStatsVK.verify_calls.exchange(0, std::memory_order_relaxed);
			const u64 bp_vrows = BonePaletteStatsVK.verify_rows.exchange(0, std::memory_order_relaxed);
			const u32 bp_bad_calls = BonePaletteStatsVK.verify_bad_calls.exchange(0, std::memory_order_relaxed);
			const u64 bp_bad_rows = BonePaletteStatsVK.verify_bad_rows.exchange(0, std::memory_order_relaxed);
			s_bp_bad_total += bp_bad_rows;
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
			    "VK bone palette: bulk set_ca_rows %u calls %llu rows | verify %u ranges %llu rows checked, "
			    "%u ranges / %llu rows MISMATCHED (total mismatched rows %llu)",
			    bp_calls, bp_rows, bp_vcalls, bp_vrows, bp_bad_calls, bp_bad_rows, s_bp_bad_total);

			//	5A-0a: skinned-draw bone/ring probe (new line; the lines above keep their format).
			r5_skin_probe_flush();
			//	5A-0c: first-bind texture creation / UCalc_Mutex wait spikes (new line).
			r5_spike_probe_flush();
		}
	}
}

// ---------------------------------------------------------------------------
// 5B: grouped submission. See vk_submit_draw_group in vkDraw.h.
// ---------------------------------------------------------------------------
static VkMdiWindow s_mdi_window = {};

//	The one place that names the ring's peak-usage accessor (commands written
//	in the frame before the last OnFrameBegin reset).
static u32 vk_mdi_ring_peak_cmds()
{
	return u32(IndirectRingVK.PeakCmds());
}

void vk_submit_draw_group(const VkDrawArgs* a, u32 n)
{
	if (!a || !n)
		return;

	//	Not phase-gated and no 'VK submit split' ticks: that report is
	//	PHASE_NORMAL-only (see vk_submit_draw).
	if (!RCache.PrepareDrawVK(TRUE))
	{
		DrawStatsVK.draws_skipped += n;
		return;
	}

	//	Defined (CCC_R5IntNoSave) in r5.cpp; same extern-from-r5 pattern as
	//	r__vkdebug_elision above.
	extern int r__vk_shadow_mdi_indirect;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	++s_mdi_window.groups;

	u32 sum_verts = 0, sum_polys = 0;
	for (u32 i = 0; i < n; ++i)
	{
		sum_verts += a[i].countV;
		sum_polys += a[i].PC;
	}

	u32 done = 0;
	if (n >= 2 && r__vk_shadow_mdi_indirect)
	{
		if (!HWVK.has_multi_draw_indirect)
		{
			++s_mdi_window.nofeature_groups;
		}
		else
		{
			const u32 max_k = _max(1u, HWVK.physical_device_props.limits.maxDrawIndirectCount);
			while (done < n)
			{
				const u32 k = _min(n - done, max_k);
				VkDeviceSize offset = 0;
				VkDrawIndexedIndirectCommand* cmds =
				    static_cast<VkDrawIndexedIndirectCommand*>(IndirectRingVK.Alloc(k, offset));
				if (!cmds)
				{
					++s_mdi_window.ring_full_groups;
					break;
				}
				for (u32 j = 0; j < k; ++j)
				{
					const VkDrawArgs& d = a[done + j];
					VkDrawIndexedIndirectCommand& c = cmds[j];
					c.indexCount = 3 * d.PC;
					c.instanceCount = 1;
					c.firstIndex = d.startI;
					c.vertexOffset = s32(d.baseV);
					c.firstInstance = 0;
				}
				vkCmdDrawIndexedIndirect(cmd, IndirectRingVK.buffer, offset, k, sizeof(VkDrawIndexedIndirectCommand));
				++s_mdi_window.indirect_calls;
				s_mdi_window.indirect_cmds += k;
				done += k;
			}
		}
	}

	for (u32 i = done; i < n; ++i)
		vkCmdDrawIndexed(cmd, 3 * a[i].PC, 1, a[i].startI, s32(a[i].baseV), 0);
	s_mdi_window.direct_cmds += n - done;

	DrawStatsVK.draws += n;
	DrawStatsVK.draw_verts += sum_verts;
	DrawStatsVK.draw_polys += sum_polys;
}

void vk_mdi_window_take(VkMdiWindow& out)
{
	out = s_mdi_window;
	out.ring_peak_cmds = vk_mdi_ring_peak_cmds();
	s_mdi_window = VkMdiWindow{};
}

// ---------------------------------------------------------------------------
// Dispatch. No VK_DrawStateCache-style elision: that cache earns its keep
// against the thousands of draws a command buffer records every frame, and a
// compute dispatch is nowhere near that frequent (one or two SSFX passes), so
// assembling and pushing every time is the right amount of machinery here.
// ---------------------------------------------------------------------------
//	Collects the image barriers one dispatch needs into a single
//	vkCmdPipelineBarrier2 (VK-09/VK-10) instead of one call per image; the final
//	Flush also carries the dispatch's buffer barriers, so a dispatch records one
//	barrier call before and one after. Each Add
//	asks both registries for the barrier(s) it would have recorded (neither
//	records anything, and each ignores an image it does not own or that already
//	rests in the wanted layout) and queues them; Flush emits the lot. An image
//	that is already queued in this batch flushes it first, so two transitions of
//	one image (a kernel that binds the same surface as t# and u#) still reach
//	the GPU as separate, ordered barriers exactly like the per-call sequence did.
//	The layout bookkeeping each registry does at Add time is unchanged.
struct R5_ComputeBarrierBatch
{
	enum { Cap = 32 };
	VkImageMemoryBarrier2 barriers[Cap];
	VkImage queued[Cap];
	u32 count = 0;
	u32 queued_count = 0;

	void Flush(VkCommandBuffer cmd, const VkBufferMemoryBarrier2* buffer_barriers = nullptr, u32 buffer_count = 0,
	           const VkMemoryBarrier2* memory_barrier = nullptr)
	{
		if (!count && !buffer_count && !memory_barrier)
			return;
		VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
		di.memoryBarrierCount = memory_barrier ? 1u : 0u;
		di.pMemoryBarriers = memory_barrier;
		di.bufferMemoryBarrierCount = buffer_count;
		di.pBufferMemoryBarriers = buffer_barriers;
		di.imageMemoryBarrierCount = count;
		di.pImageMemoryBarriers = barriers;
		vkCmdPipelineBarrier2(cmd, &di);
		count = 0;
		queued_count = 0;
	}

	void Add(VkCommandBuffer cmd, VkImage image, BOOL writing)
	{
		if (VK_NULL_HANDLE == image)
			return;
		for (u32 i = 0; i < queued_count; ++i)
			if (queued[i] == image)
			{
				Flush(cmd);
				break;
			}
		//	Each registry appends at most 2 barriers for one image.
		if (count + 4 > u32(Cap))
			Flush(cmd);
		const u32 before = count;
		count += RenderTargetsVK.AppendTransitionForCompute(image, writing, barriers + count);
		count += TexturesVK.AppendTransitionForCompute(image, writing, barriers + count);
		if (count != before)
			queued[queued_count++] = image;
	}
};

//	Compute chain (vk_compute_chain_begin/end): the dispatches of one multi-run pass bind the
//	same storage images every run, so they stay in GENERAL between runs instead of bouncing to
//	SHADER_READ_ONLY and back. `images` are the ones left in GENERAL (restored at the end);
//	while any is held, the next dispatch needs an explicit compute-to-compute barrier where
//	the layout round trip used to order the two.
static struct R5_ComputeChain
{
	bool active = false;
	u32 count = 0;
	VkImage images[R5_ComputeBarrierBatch::Cap];
} s_compute_chain;

void vk_compute_chain_begin()
{
	VERIFY(!s_compute_chain.active && 0 == s_compute_chain.count);
	s_compute_chain.active = true;
	s_compute_chain.count = 0;
}

void vk_compute_chain_end()
{
	R5_ComputeChain& c = s_compute_chain;
	c.active = false;
	if (!c.count)
		return;
	//	No recording frame (device lost / reset between begin and end): the images are being
	//	torn down with it, so there is nothing to restore into; drop the list.
	if (!FrameLoopVK.m_frame_valid)
	{
		c.count = 0;
		return;
	}
	//	Same restore the per-dispatch path records, now once after the last run: the source
	//	scope is the GENERAL one (compute storage write|read), which covers every run.
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
	{
		c.count = 0;
		return;
	}
	R5_ComputeBarrierBatch restore;
	for (u32 i = 0; i < c.count; ++i)
		restore.Add(cmd, c.images[i], FALSE);
	restore.Flush(cmd);
	c.count = 0;
}

//	One buffer barrier for a live shader bus texel buffer a dispatch binds.
//	`pre` (a buffer the dispatch writes): every earlier reader and writer of any
//	stage - earlier dispatches, draws of this and the previous frames, copies,
//	indirect reads - against this dispatch's reads and writes, which covers
//	write-after-read and write-after-write. Not needed for a buffer the dispatch
//	only reads: its writers (a dispatch, an upload, a fill) each end with their own
//	barrier into every consumer stage. `post` (a buffer the dispatch wrote): the
//	storage writes against every consumer, the later shader stages, copies for a
//	readback and indirect reads.
static VkPipelineStageFlags2 r5_texel_buffer_stages()
{
	return HWVK.UploadConsumerStages() | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
}

static void r5_texel_buffer_barrier(VkBufferMemoryBarrier2& b, VkBuffer buffer, BOOL post)
{
	b = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
	const VkAccessFlags2 all = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
		VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
	if (post)
	{
		b.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		b.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
		b.dstStageMask = r5_texel_buffer_stages();
		b.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT |
			VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
	}
	else
	{
		b.srcStageMask = r5_texel_buffer_stages();
		b.srcAccessMask = all;
		b.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
		b.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
	}
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.buffer = buffer;
	b.offset = 0;
	b.size = VK_WHOLE_SIZE;
}

//	The one dispatch implementation behind vk_submit_dispatch and
//	vk_submit_dispatch_indirect: same close-the-scope, pipeline, descriptor and
//	UAV-restore path; only the final command (and the args barrier) differs.
static void r5_dispatch_common(VkShaderModule cs, const R_constant_table* ctable,
                               CTexture* const* textures_cs, CTexture* const* uav_cs,
                               const vkState* state,
                               VK_ConstantBufferShadow* const* compute_constants,
                               u32 groupsX, u32 groupsY, u32 groupsZ,
                               BOOL indirect, VkBuffer args_buf, VkDeviceSize args_offset)
{
	//	CBackend cannot name R5_VK_StageOrdinal (shared header), so the UAV
	//	array's stage count is written out there; it has to match the ordinal
	//	the callers index it with.
	static_assert(CBackend::mtMaxUAVStages == R5_VK_STAGE_COUNT,
	              "CBackend::textures_uav must have one row per Vulkan resource stage");
	//	No recording command buffer outside a valid frame (skipped or minimized
	//	frame, device loss): the same window every other R5 pass gates on.
	if (!FrameLoopVK.m_frame_valid)
	{
		++DrawStatsVK.dispatches_skipped;
		return;
	}
	if (VK_NULL_HANDLE == cs)
	{
		r5_report_gap("dispatch reached the backend with no compute shader bound");
		++DrawStatsVK.dispatches_skipped;
		return;
	}
	if (indirect && (VK_NULL_HANDLE == args_buf || 0 != (args_offset & 3)))
	{
		r5_report_gap("indirect dispatch has no args buffer or an unaligned offset - dispatch skipped");
		++DrawStatsVK.dispatches_skipped;
		return;
	}

	r5_sync_sampler_generation();

	//	vkCmdDispatch is illegal inside a vkCmdBeginRendering scope
	//	(VUID-vkCmdDispatch-renderpass). A graphics phase can leave one open
	//	when a compute pass runs between its draws, so close it here rather
	//	than assert - the next set_RT/ApplyRTandZB reopens whatever it needs,
	//	exactly as set_RT_present already does at the swapchain boundary.
	//
	//	The pass identity is read BEFORE that close, because closing is what
	//	destroys it: End() nulls m_pass_name, and the clear-arm fallback stops
	//	speaking for a scope that is no longer open (VK_RenderScope::PassName).
	//	Read here it names the phase this dispatch runs inside; read after the
	//	End() below it would name nothing, or last frame's leftover latch.
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	const LPCSTR dispatch_pass = RenderScopeVK.PassName();
	if (RenderScopeVK.IsOpen())
	{
		RenderScopeVK.End(cmd);
		RCache.invalidate_RT();
	}

	VK_PipelineManager::Entry pso = PipelineManagerVK.GetCompute(cs, ctable);
	if (VK_NULL_HANDLE == pso.pipeline)
	{
		r5_report_gap("no compute pipeline for the recorded state - dispatch skipped");
		++DrawStatsVK.dispatches_skipped;
		return;
	}

	vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pso.pipeline);

	enum { MaxWrites = R5_MaxDescriptorWrites };
	VkDescriptorBufferInfo buffers[MaxWrites];
	VkDescriptorImageInfo images[MaxWrites];
	VkBufferView views[MaxWrites]; // what a live texel-buffer write's pTexelBufferView names
	VkWriteDescriptorSet writes[MaxWrites];
	u32 write_count = 0;

	//	Live shader bus buffers this dispatch binds (the resolver answered), with
	//	whether the binding is a storage one. Barriers around the dispatch are
	//	recorded for them; the dummy needs none.
	VkBuffer live_buffers[MaxWrites];
	BOOL live_written[MaxWrites];
	u32 live_count = 0;

	//	UAVs this dispatch moved to GENERAL, restored to shader-read once it
	//	returns - see the note on VK_RenderTargets::TransitionForCompute. Sized
	//	like the write arrays; a dispatch can name at most that many bindings,
	//	so it can name at most that many storage images.
	VkImage uav_images[MaxWrites];
	u32 uav_count = 0;
	//	Layout transitions for this dispatch, emitted as one barrier call before the
	//	descriptors are pushed and one after the dispatch (restore).
	R5_ComputeBarrierBatch pre_barriers;

	// --- constants -----------------------------------------------------
	if (ctable && ConstantRingVK.buffer)
	{
		for (const R_constant_table::vk_block_record& b : ctable->m_VKBlocks)
		{
			if (write_count >= MaxWrites)
			{
				r5_report_gap("compute cbuffer descriptor writes exceed storage - walks diverged from GetLayout");
				break;
			}

			//	A compute constant table only ever reflects CB_BufferComputeShader
			//	blocks (VK_ConstantTable::Parse tags by the single stage it
			//	parsed), but PrepareDrawVK's switch is what this mirrors, so the
			//	same filter stays here rather than assuming the invariant holds.
			if ((b.key & CB_BufferTypeMask) != CB_BufferComputeShader)
				continue;

			const u32 index = b.key & CB_BufferIndexMask;
			if (index >= CBackend::MaxCBuffers)
				continue;

			const u32 binding = index + r5_vk_b_base(b.key & CB_BufferTypeMask);

			VK_ConstantBufferShadow* shadow_ptr = compute_constants[index];
			if (!shadow_ptr || 0 == shadow_ptr->ActiveSize())
				continue;
			VK_ConstantBufferShadow& shadow = *shadow_ptr;

			u32 offset = shadow.RingOffset();
			VkBuffer offset_buffer = shadow.RingBuffer();
			if (shadow.Changed() || shadow.RingFrame() != Device.dwFrame ||
			    shadow.RingSize() < shadow.ActiveSize())
			{
				shadow.SyncFromRing();
				void* dst = ConstantRingVK.Alloc(shadow.ActiveSize(), offset, offset_buffer);
				if (!dst)
				{
					r5_report_gap("constant ring slice full - dispatch skipped");
					++DrawStatsVK.dispatches_skipped;
					return;
				}
				memcpy(dst, shadow.Data(), shadow.ActiveSize());
				shadow.MarkUploaded(offset_buffer, offset, Device.dwFrame, shadow.ActiveSize());
			}
			shadow.MarkDrawn();

			//	shadow.RingBuffer(), not ConstantRingVK.buffer: see the same
			//	note on the draw-path upload above this mirrors.
			buffers[write_count] = {offset_buffer, offset, shadow.ActiveSize()};

			VkWriteDescriptorSet& w = writes[write_count];
			w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
			w.dstBinding = binding;
			w.descriptorCount = 1;
			w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
			w.pBufferInfo = &buffers[write_count];
			++write_count;
		}
	}

	// --- textures, samplers and UAVs ------------------------------------
	if (pso.samplers)
	{
		for (const VK_SamplerBind& s : *pso.samplers)
		{
			if (write_count >= MaxWrites)
			{
				r5_report_gap("compute descriptor writes exceed storage - walks diverged from GetLayout");
				break;
			}

			VkDescriptorImageInfo& img = images[write_count];
			img = {};
			if (VK_DESCRIPTOR_TYPE_SAMPLER == s.type)
			{
				img.sampler = (state && s.slot < R5_MAX_SAMPLER_SLOTS)
					? state->samplers[R5_SS_COMPUTE][s.slot] : VK_NULL_HANDLE;
				if (VK_NULL_HANDLE == img.sampler)
					img.sampler = TexturesVK.FallbackSampler();
			}
			else if (VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == s.type || VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == s.type)
			{
				//	The class decides which array answers: a kernel that declares
				//	both t0 and u0 has two live resources at slot 0, and reading
				//	both out of one array would let whichever the blender
				//	recorded last stand in for the other. Same bound either way -
				//	every stage window is R5_VK_SHIFT_SPAN wide under VK, so
				//	mtMaxPixelShaderTextures is the shared width, not a
				//	pixel-stage-specific one.
				CTexture* const* const from =
					(VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == s.type) ? uav_cs : textures_cs;
				CTexture* t = (s.slot < CBackend::mtMaxPixelShaderTextures) ? from[s.slot] : nullptr;
				if (!t)
					t = r5_resources()->FindTexture(s.name.c_str());
				if (!t && VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE == s.type)
					t = r5_bus_alias_texture(s.name.c_str());
				if (t)
					MarkUsedThisFrame(t); // evaluated for this dispatch's descriptors - see vkSH_Texture.h
				VkImage surface = t ? (VkImage)t->surface_get_for_bind() : VK_NULL_HANDLE;

				if (VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == s.type)
				{
					//	GENERAL is the only layout VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
					//	accepts; moved back to shader-read after vkCmdDispatch
					//	below, because the graphics draw path hardcodes
					//	SHADER_READ_ONLY_OPTIMAL for every SAMPLED_IMAGE it pushes.
					//	Both registries' TransitionForCompute are no-ops on a
					//	surface they did not create (vkTexture.h's
					//	VK_TextureRegistry::TransitionForCompute contract), so calling
					//	both here - RenderTargetsVK for a render-target-owned UAV,
					//	TexturesVK for a registry storage volume (no creation path
					//	makes one today, so it no-ops) - is always safe regardless
					//	of which registry actually owns the bound image.
					if (surface != VK_NULL_HANDLE)
					{
						pre_barriers.Add(cmd, surface, TRUE);
						if (uav_count < MaxWrites)
							uav_images[uav_count++] = surface;
					}
					img.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
					//	No surface: FallbackViewFor's stand-ins rest at
					//	SHADER_READ_ONLY_OPTIMAL forever (every SAMPLED_IMAGE
					//	push assumes that), so they cannot double as a GENERAL
					//	target here - a dedicated storage-capable dummy avoids
					//	the layout clash (VUID-VkWriteDescriptorSet-descriptorType-00339).
					//	A render target (a bus UAV target) binds through its own level-0
					//	view: the sampled view of a mipped target spans the whole chain,
					//	and a storage image descriptor names one level.
					VkImageView rt_storage = surface ? RenderTargetsVK.StorageViewOf(surface) : VK_NULL_HANDLE;
					img.imageView = rt_storage ? rt_storage
					                           : (surface ? TexturesVK.View(surface) : TexturesVK.FallbackViewForStorage(s.dim));
				}
				else
				{
					//	A registry storage volume (an is_storage record)
					//	resting at GENERAL (left there by a compute pass
					//	that wrote it as a STORAGE_IMAGE and never got read
					//	back) needs one more transition before a plain
					//	Texture3D/Texture2D SAMPLED read of it is legal -
					//	the STORAGE_IMAGE branch above only primes bindings
					//	declared RWTexture*, not this one. No-op for every
					//	ordinary texture and for a volume already at
					//	SHADER_READ_ONLY_OPTIMAL (vkTexture.cpp's
					//	TransitionForCompute: not is_storage, or
					//	storage_layout already matches, both return early).
					//
					//	A render target sampled here rests in COLOR/DEPTH_
					//	ATTACHMENT_OPTIMAL after the scope that rendered it (End()
					//	does not transition), and nothing else moves it to
					//	SHADER_READ_ONLY before this push - so RenderTargetsVK
					//	gets the same call, no-op for a surface it does not own
					//	and for a target already at shader-read. The graphics
					//	scope was closed above, so no image here is inside an open
					//	render scope.
					if (surface != VK_NULL_HANDLE)
					{
						pre_barriers.Add(cmd, surface, FALSE);
					}
					img.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
					//	Same pass/stage/constant attribution the draw path
					//	fills, off the identity captured before this dispatch
					//	closed the graphics scope. No shader name to give: cs
					//	carries none outside DEBUG (CBackend::cs_name), so the
					//	pass name plus the compute stage is what identifies it.
					VK_ViewSlot who;
					who.pass = dispatch_pass;
					who.resource = s.name.c_str();
					who.texture = t ? t->cName.c_str() : nullptr;
					who.slot = s.slot;
					who.stage = u8(R5_SS_COMPUTE);
					img.imageView = surface ? TexturesVK.ViewFor(surface, s.dim, &who)
					                        : TexturesVK.FallbackViewFor(s.dim);
				}

				//	Same two silent-failure cases PrepareDrawVK reports, deduped
				//	the same way (r5_slot_once); no shader name here, cs carries
				//	none outside DEBUG (CBackend::cs_name). The class is named
				//	because the two now read different arrays - a u# miss and a
				//	t# miss at the same slot are separate faults.
				const char* cls = (VK_DESCRIPTOR_TYPE_STORAGE_IMAGE == s.type) ? "u" : "t";
				if (RenderDebug::Enabled() && t && VK_NULL_HANDLE == surface && r5_slot_once(s.name.c_str()))
					RendererLog(ELogCategory::Descriptor, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
						"VK slot: '%s' %s%u is bound to texture '%s' with no surface (compute)",
					    s.name.c_str(), cls, s.slot, t->cName.c_str());
				else if (RenderDebug::Enabled() && !t && r5_slot_once(s.name.c_str()))
					RendererLog(ELogCategory::Descriptor, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
						"VK slot: '%s' %s%u is declared by a compute shader but the blender "
					    "bound nothing there - reads as the %s stand-in",
					    s.name.c_str(), cls, s.slot,
					    (R_constant::VK_DIM_CUBE == s.dim) ? "cube" : "2D");
			}
			else
				continue;

			VkWriteDescriptorSet& w = writes[write_count];
			w = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
			w.dstBinding = s.binding;
			w.descriptorCount = 1;
			w.descriptorType = s.type;
			w.pImageInfo = &img;
			++write_count;
		}
	}

	//	Buffer resources. A statically used binding left unwritten is
	//	VUID-vkCmdDispatch-None-08114, so each takes the live shader bus view the
	//	resolver answers - named by the alias CTexture the blender bound at the
	//	binding's slot (t# from textures_cs, u# from uav_cs) or by the declaring
	//	name - or the dummy. A missing dummy drops the dispatch (the UAV restore
	//	still runs).
	BOOL set_ready = TRUE;
	if (pso.buffers)
	{
		for (const VK_BufferBind& bb : *pso.buffers)
		{
			if (write_count >= MaxWrites)
			{
				r5_report_gap("compute buffer descriptor writes exceed storage - walks diverged from GetLayout");
				break;
			}
			CTexture* const* const from = bb.uav ? uav_cs : textures_cs;
			const CTexture* const bound = (bb.slot < CBackend::mtMaxPixelShaderTextures) ? from[bb.slot] : nullptr;
			VK_TexelBufferBinding live;
			if (!r5_write_buffer_bind(bb, bound, buffers[write_count], views[write_count], writes[write_count], live))
			{
				r5_report_gap("compute buffer resource has no dummy buffer/view - dispatch skipped");
				set_ready = FALSE;
				break;
			}
			if (VK_NULL_HANDLE != live.view && VK_NULL_HANDLE != live.buffer && live_count < MaxWrites)
			{
				live_buffers[live_count] = live.buffer;
				live_written[live_count] = (VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER == bb.type);
				++live_count;
			}
			++write_count;
		}
	}

	//	Buffer barriers before the dispatch: each written live buffer against
	//	everything that touched it before (see r5_texel_buffer_barrier), and an
	//	indirect args buffer made visible to INDIRECT_COMMAND_READ - a compute
	//	write or a transfer (a CPU row upload) of it is the source.
	VkBufferMemoryBarrier2 pre[MaxWrites + 1];
	u32 pre_count = 0;
	if (set_ready)
	{
		for (u32 i = 0; i < live_count; ++i)
			if (live_written[i])
				r5_texel_buffer_barrier(pre[pre_count++], live_buffers[i], FALSE);
		if (indirect)
		{
			VkBufferMemoryBarrier2& a = pre[pre_count++];
			a = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
			a.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
			a.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
			a.dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
			a.dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
			a.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			a.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
			a.buffer = args_buf;
			a.offset = 0;
			a.size = VK_WHOLE_SIZE;
		}
	}
	//	A later run of a compute chain: the images are still in GENERAL from the run before
	//	(their transitions above were no-ops), so order that run's storage writes and reads
	//	against this one's. The pair of layout transitions this replaces gave the same
	//	dependency: compute storage write|read before compute storage read|write.
	VkMemoryBarrier2 chain_barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
	chain_barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	chain_barrier.srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
	chain_barrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
	chain_barrier.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT;
	const bool chain_follows = set_ready && s_compute_chain.active && s_compute_chain.count;

	//	Every layout transition the walk above queued, with those buffer barriers,
	//	in one call before anything reads or writes the resources (the push below
	//	only names them).
	pre_barriers.Flush(cmd, pre, pre_count, chain_follows ? &chain_barrier : nullptr);

	//	pso.set0 (3.5C-3): a kernel whose Set 0 exceeds maxPushDescriptors takes
	//	an allocated set (write it, bind it) instead of the push. The UAV
	//	restore below still runs if the set cannot be had, so a dropped
	//	dispatch never leaves a storage image in GENERAL.
	if (!set_ready)
	{
		//	A buffer resource had no dummy: nothing is pushed (a write naming a null
		//	handle is invalid) and the dispatch below is skipped.
	}
	else if (pso.set0)
	{
		const VkDescriptorSet set0 = FrameLoopVK.AllocSet0(*pso.set0);
		if (VK_NULL_HANDLE == set0)
		{
			r5_report_gap("compute Set 0 fallback descriptor set unavailable - dispatch skipped");
			set_ready = FALSE;
		}
		else
		{
			for (u32 i = 0; i < write_count; ++i)
				writes[i].dstSet = set0;
			if (write_count)
				vkUpdateDescriptorSets(HWVK.device, write_count, writes, 0, nullptr);
			vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pso.layout, R5_SET_COMPUTE_DRAW, 1,
			                        &set0, 0, nullptr);
		}
	}
	else if (write_count)
		HWVK.vkCmdPushDescriptorSet(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pso.layout, R5_SET_COMPUTE_DRAW,
		                            write_count, writes);

	VkBufferMemoryBarrier2 post[MaxWrites];
	u32 post_count = 0;
	if (set_ready)
	{
		if (indirect)
			vkCmdDispatchIndirect(cmd, args_buf, args_offset);
		else
			vkCmdDispatch(cmd, groupsX, groupsY, groupsZ);

		//	The storage writes of this dispatch against every later consumer of
		//	each written live buffer - the next dispatch of a multi-run pass, the
		//	draws that read the lane, a readback copy, an indirect args read.
		for (u32 i = 0; i < live_count; ++i)
			if (live_written[i])
				r5_texel_buffer_barrier(post[post_count++], live_buffers[i], TRUE);
	}

	//	Restore every UAV to the layout the graphics path assumes, so the draw
	//	that reads this dispatch's output next needs no special case for it.
	//	Both calls are no-ops on a surface their own registry did not create.
	//	The buffer barriers above go out in the same call.
	//	Inside a compute chain the restore waits for the chain's end (a full list restores
	//	immediately, as outside a chain).
	R5_ComputeBarrierBatch post_barriers;
	for (u32 i = 0; i < uav_count; ++i)
	{
		if (s_compute_chain.active)
		{
			R5_ComputeChain& c = s_compute_chain;
			u32 k = 0;
			while (k < c.count && c.images[k] != uav_images[i])
				++k;
			if (k < c.count)
				continue;
			if (c.count < u32(R5_ComputeBarrierBatch::Cap))
			{
				c.images[c.count++] = uav_images[i];
				continue;
			}
		}
		post_barriers.Add(cmd, uav_images[i], FALSE);
	}
	post_barriers.Flush(cmd, post, post_count);

	if (set_ready)
		++DrawStatsVK.dispatches;
	else
		++DrawStatsVK.dispatches_skipped;
}

void vk_submit_dispatch(VkShaderModule cs, const R_constant_table* ctable,
                        CTexture* const* textures_cs, CTexture* const* uav_cs,
                        const vkState* state,
                        VK_ConstantBufferShadow* const* compute_constants,
                        u32 groupsX, u32 groupsY, u32 groupsZ)
{
	r5_dispatch_common(cs, ctable, textures_cs, uav_cs, state, compute_constants, groupsX, groupsY, groupsZ,
	                   FALSE, VK_NULL_HANDLE, 0);
}

void vk_submit_dispatch_indirect(VkShaderModule cs, const R_constant_table* ctable,
                                 CTexture* const* textures_cs, CTexture* const* uav_cs,
                                 const vkState* state,
                                 VK_ConstantBufferShadow* const* compute_constants,
                                 VkBuffer args_buf, VkDeviceSize args_offset)
{
	r5_dispatch_common(cs, ctable, textures_cs, uav_cs, state, compute_constants, 0, 0, 0,
	                   TRUE, args_buf, args_offset);
}
