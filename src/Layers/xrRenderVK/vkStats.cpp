// vkStats.cpp : -dxdebug telemetry - capped gap reports, sentinel census, one-second stats window, skinned-draw and spike probes.

#include "stdafx.h"
#include "../xrRender/RenderDebug.h"
#include "vkDraw.h"
#include "vkStats.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "vkPipeline.h"
#include "vkState.h"
#include "vkConstantRing.h"
#include "vkIndirectRing.h"
#include "vkConstantBuffer.h"
#include "vkSkinBones.h"
#include "vkSH_Texture.h"
#include "vkConstantTable.h"
#include "vkTexture.h"
#include "vkResidency.h"
#include "vkRenderTarget.h"
#include "vkLog.h"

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

bool r5_slot_once(LPCSTR name)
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
static const u32 R5_SkinArrayBytes = (256 - 22) * 16;

R5SkinProbe s_skin;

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

//	One 'VK skin probe:' line per window that held a skinned draw, then reset the
//	window (the running Set-0 maxima come from vkPipeline.cpp and never reset).
void r5_skin_probe_flush()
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
void r5_spike_probe_flush()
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

void r5_skin_bone_hist_flush()
{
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
}
