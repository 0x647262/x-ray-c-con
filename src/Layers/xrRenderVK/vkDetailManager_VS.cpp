// vkDetailManager_VS.cpp : the detail-object draw path under USE_VK.
// Counterpart of xrRenderDX10/dx10DetailManager_VS.cpp, the same way
// vkResourceManager_Resources.cpp is the counterpart of its dx10 file. The
// geometry half (hw_Load_Geom / hw_Unload) is shared and stays in
// xrRender/DetailManager_VS.cpp; only what talks to the backend lives here.
//
// Differences from the dx10 file, all of them things R5 does not have rather
// than choices:
//   - apply_lmaterial IS called after the element bind, matching the dx10
//     twin: details pack the G-buffer material word from L_material.w.
//   - the GENERAL (non-shadow-pass) is_sector_visible reject that dx10
//     applies unconditionally to every instance has a counterpart here:
//     GMBase itself is never populated on R5 (no DSGraphManager walk), so
//     the port reads the camera's own TraverseSectors result,
//     m_camera_sector_frustums - the same reject r5.cpp's render_scene_flat
//     admission test applies to statics - seeded at pLastSector exactly as
//     GMBase.traverse is on dx10. See the instance loop below
//     (hw_Render_dump) for the actual check. The PHASE_SMAP-scoped
//     light_sector_visible reject a few hundred lines down has one too - see
//     that field's own comment (DetailManager.h) for how R5 answers it
//     without a GMLight to dereference. The per-slot HOM test in the shared
//     visibility walk is separately live on R5.
//   - no PHASE_SMAP arm of its own: r5.cpp's r5_render_spot_smap_detail sets
//     fade_distance/light_position/light_range and calls hw_Render(nullptr)
//     from inside render_spot_smap's PHASE_SMAP scope, so this file draws the
//     grass/detail caster for shadowed spot lights. `L` itself is always
//     null - no light instance is ever built for R5, so there is nothing to
//     pass. The `fade_distance <= -1` branch a few hundred lines down is NOT
//     that reject, and must not be read as one: it fades by a hardcoded
//     0.005 coefficient against XZ distance only, regardless of the light's
//     actual range, and `break`s rather than `continue`s - it serves the
//     normal (non-shadow) scene pass and is left alone. The real
//     DX11-equivalent reject - 3D distance_to_sqr against the light's actual
//     range, `continue` per instance, matching the dx10
//     CDetailManager::hw_Render_dump range/sector reject (which is itself
//     not `#if RENDER==R_R2`-gated; that ifdef guards only the *other*,
//     non-DX10/DX11/VK copy in DetailManager_VS.cpp, which never compiles
//     for R4 at all) - is the separate PHASE_SMAP-gated block next to the
//     fade branch below, driven off light_position/light_range since there
//     is no `light*` to dereference here.

#include "stdafx.h"
#include "../xrRender/RenderDebug.h"
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"

//	_mm_prefetch, for the instance walk in hw_Render_dump. DetailManager.cpp
//	pulls the same header in for the same reason.
#include <xmmintrin.h>

// Wind state of the previous frame, for motion vectors. Same file-scope shape
// the dx10 path uses.
static u32 prev_frame = -1;
static float prev_time = 0;
static Fvector4 prev_dir1 = {0, 0, 0}, prev_dir2 = {0, 0, 0};

const int quant = 16384;
const int c_hdr = 10;
const int c_size = 4;

static float GoToValue(float& current, float go_to)
{
	//	dx10DetailManager_VS.cpp's GoToValue exactly: 1x fTimeDelta step per frame,
	//	snapped to go_to (not just zero-returned) once the remaining delta is
	//	inside that one step. The prior body here scaled the rate by 3x and
	//	never wrote `current`, which both sped the fade up 3x against R4 and
	//	left the final ~1-frame's worth of diff permanently unresolved (alpha
	//	asymptotically approaches alpha_target but never reaches it exactly).
	float diff = _abs(current - go_to);

	float r_value = Device.fTimeDelta;

	if (diff - r_value <= 0)
	{
		current = go_to;
		return 0;
	}

	return current < go_to ? r_value : -r_value;
}

// Every per-draw constant in the dump below is looked up by name, not through a
// resolved handle, and that is deliberate: the draw loop binds a different
// element on every object and pass, so the lookup has to re-resolve against
// whatever table is currently bound. An R_constant records an offset inside one
// specific table, so a handle resolved off details\set would write at the wrong
// place once a per-object detail shader is bound. (The hwc_* members are the
// DX9 path's; dx10 resolves them and then never uses them in its dump.)
//
// The cost of by-name is that a miss is silent. On R4 those tables come from
// the D3D reflection of a shader compiled from the same HLSL, so a miss is not
// a thing that happens. On R5 they come from SPIR-V reflection of DXC
// output, where a constant the compiler folded away, or one that landed in a
// differently-named block, simply is not there - and the failure mode is grass
// drawn with a zero transform, i.e. no grass, no error and nothing from the
// validation layer. So the first element R5 binds for details reports every
// name it did or did not find.
//
// One Msg per constant, and c_str() checked before it is passed anywhere, so
// the report can never itself be the fault: an empty name is the interesting
// finding rather than a null handed to a string function.
static void report_constant(shared_str& n)
{
	LPCSTR name = n.c_str();
	//	get_c answers null both for "no table bound" and "name not in it", which
	//	is the same outcome for every setter below, so one word covers both.
	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		"[DETAILS] %s = %s", name ? name : "<empty>", (name && RCache.get_c(n)) ? "ok" : "MISSING");
}

//	R4 walks S->E[i]->passes[0]->constants unguarded, and on DX11 that is safe:
//	a shader that failed to compile never gets this far. On R5 an element whose
//	single pass failed to build leaves an empty pass list behind, so the same
//	three dereferences are three ways to take the process down during a level
//	load. The table is optional here anyway - the draw path sets constants by
//	name off the bound element, not through these refs - so a missing one is
//	worth a log line, not a crash.
static R_constant_table* detail_ctable(ref_shader& S, u32 element)
{
	if (!S || !S->E[element] || S->E[element]->passes.empty())
		return nullptr;
	return &*S->E[element]->passes[0]->constants;
}

void CDetailManager::hw_Load_Shaders()
{
	// Create shader to access constant storage
	ref_shader S;
	S.create("details\\set");

	R_constant_table* T0 = detail_ctable(S, 0);
	R_constant_table* T1 = detail_ctable(S, 1);
	if (T0)
	{
		hwc_consts = T0->get("consts");
		hwc_wave = T0->get("wave");
		hwc_wind = T0->get("dir2D");
		hwc_array = T0->get("array");
	}
	if (T1)
	{
		hwc_s_consts = T1->get("consts");
		hwc_s_xform = T1->get("xform");
		hwc_s_array = T1->get("array");
	}

	// Checked at load rather than at first draw: if details\set itself reflects
	// none of these, no detail object's shader will either, and the log says so
	// before a single frame of missing grass has been blamed on the geometry.
	if (!T0 || !T1)
	{
		if (RenderDebug::Enabled())
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
				"[DETAILS] details\\set has no usable %s element - "
			    "the detail shader did not build",
			    T0 ? "still (E[1])" : "wave (E[0])");
	}
	if (RenderDebug::Enabled())
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			"[DETAILS] details\\set constants - wave(consts %s, wave %s, dir2D %s, array %s), "
		    "still(consts %s, xform %s, array %s)",
		    hwc_consts ? "ok" : "MISSING", hwc_wave ? "ok" : "MISSING",
		    hwc_wind ? "ok" : "MISSING", hwc_array ? "ok" : "MISSING",
		    hwc_s_consts ? "ok" : "MISSING", hwc_s_xform ? "ok" : "MISSING",
		    hwc_s_array ? "ok" : "MISSING");
}

//	Detail census. Device.Statistic->RenderDUMP_DT_Count (see hw_Render's own
//	comment a few lines down for where it resets, and hw_Render_dump's
//	PHASE_SMAP early-return further below) is NOT a per-frame total on
//	either backend: it is whatever the LAST hw_Render() episode of the frame
//	left behind, and that episode is - on both backends, by construction
//	(r4_R_render.cpp's render_lights(LP_pending) call runs last; r5.cpp's
//	phase_accumulate per-light loop runs after render_scene_smap, last) -
//	almost always a per-light PHASE_SMAP shadow pass, not the scene pass.
//	Under PHASE_SMAP the Still dump (var_id 0) always early-returns before
//	touching the counter on both backends (each file's own copy of
//	`if (phase == PHASE_SMAP && var_id == 0) return;`), so what survives is
//	only the two wave variants' contribution - and the two backends disagree
//	on HOW MUCH of that survives: dx10DetailManager_VS.cpp resets `= 0`
//	INSIDE hw_Render_dump itself, once PER dump call, so its second wave dump
//	wipes whatever the first wave dump counted there - only the second
//	survives. This file resets once per hw_Render episode, before all three
//	dumps (see that reset's own comment below), so both wave variants
//	survive, summed. Same shadow pass, same admitted set, ~2x the displayed
//	count, for a reason that has nothing to do with how much grass is
//	actually drawn. This census makes that visible directly rather than by
//	code reading: it tracks the TRUE per-frame total (every episode, every
//	variant, never reset mid-frame) alongside the SAME phase/variant split
//	the two resets differ on, so one log line settles whether a given
//	frame's gap is this artifact or a genuinely larger admitted list. Fed
//	from hw_Render_dump's two `Device.Statistic->RenderDUMP_DT_Count +=`
//	sites.
struct SDetailCensusFrame
{
	u32 frame = 0xffffffff;
	u32 episodes = 0; // hw_Render() calls this frame
	u32 episodes_smap = 0; // ...of those, called with RImplementation.phase == PHASE_SMAP
	u32 instances[2][3] = {}; // [0]=PHASE_NORMAL,[1]=PHASE_SMAP ; [var_id 0=still,1=wave0,2=wave1]
	u32 batches[2] = {}; // same phase split, summed across variants
};
static SDetailCensusFrame s_detail_census; // accumulating: the frame in progress
static SDetailCensusFrame s_detail_census_closed; // snapshot: the last fully-closed frame

//	W5-D3 window counters (see SVkDetailsD3 in DetailManager.h for the fields and
//	who writes them). Flushed + reset together with the census line below, under
//	the same ~1 s throttle; nothing is printed when the window saw no
//	CDetailManager::Render() frame.
SVkDetailsD3 g_vk_details_d3;
//	Cross-agent contract with r5.cpp: it times r5_vk_demand_touch_details()
//	inside the R5P_details bracket (once per frame, under dxdebug) into these.
//	Plain globals, reset by the D3 flush below.
u64 g_vk_details_touch_ticks = 0;
u64 g_vk_details_touch_calls = 0;

void CDetailManager::hw_Render(light* L)
{
	PROF_EVENT("CDetailManager::hw_Render");

	//	Census bookkeeping: frame-boundary snapshot + ~1 Hz throttled log. See
	//	the census struct's own comment (just above this function) for what
	//	this proves. File-local throttle rather than r5.h's r5_throttled
	//	helper: pulling that in would forward-declare a symbol this file
	//	does not otherwise depend on, for one counter (vkDraw.cpp already
	//	does that for its own reasons - this file has none).
	if (RenderDebug::Enabled())
	{
		if (Device.dwFrame != s_detail_census.frame)
		{
			s_detail_census_closed = s_detail_census;
			s_detail_census = SDetailCensusFrame();
			s_detail_census.frame = Device.dwFrame;

			static u32 s_census_last = 0;
			if (s_detail_census_closed.frame != 0xffffffff && RenderDebug::Throttled(s_census_last, 1000))
			{
				const u32 scene_total = s_detail_census_closed.instances[0][0] +
				                        s_detail_census_closed.instances[0][1] +
				                        s_detail_census_closed.instances[0][2];
				const u32 smap_total = s_detail_census_closed.instances[1][0] +
				                       s_detail_census_closed.instances[1][1] +
				                       s_detail_census_closed.instances[1][2];
				//	Read BEFORE this episode's own reset below touches it: this is
				//	exactly the value an overlay/-dxdebug capture would have shown
				//	for the frame that just closed - the "displayed DT_CNT" this
				//	whole census exists to explain.
				RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
				    "VK detail census: frame %u closed - %u episodes (%u smap) | TRUE total %u instances, "
				    "%u batches | scene %u (still %u/wave0 %u/wave1 %u) | smap %u (still %u/wave0 %u/wave1 "
				    "%u) | displayed DT_CNT %u (last episode+dump only - see this file's reset comment above)",
				    s_detail_census_closed.frame, s_detail_census_closed.episodes,
				    s_detail_census_closed.episodes_smap, scene_total + smap_total,
				    s_detail_census_closed.batches[0] + s_detail_census_closed.batches[1],
				    scene_total, s_detail_census_closed.instances[0][0], s_detail_census_closed.instances[0][1],
				    s_detail_census_closed.instances[0][2],
				    smap_total, s_detail_census_closed.instances[1][0], s_detail_census_closed.instances[1][1],
				    s_detail_census_closed.instances[1][2],
				    Device.Statistic->RenderDUMP_DT_Count);

				//	W5-D3: sub-phase split of the details frame. Per-frame figures use
				//	d3.frames (Render() calls) as the denominator, except cell_stay,
				//	which is over the frames whose compute actually ran (stay+move;
				//	equal to d3.frames unless a frame was skipped, d3.mt_skip).
				//	mt_hit% = 100 - inline% - wait% - skip%.
				SVkDetailsD3& d3 = g_vk_details_d3;
				if (d3.frames)
				{
					const double ms_per_tick = 1000.0 / double(CPU::qpc_freq ? CPU::qpc_freq : 1);
					const double inv_f = 1.0 / double(d3.frames);
					const u32 cells = d3.cell_stay + d3.cell_move;
					RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
					    "VK details split: mt=%.2f(inline=%.0f%% wait=%.0f%%) pack=%.2f submit=%.2f touch=%.2f | "
					    "cell_stay=%.0f%% decomp=%.1f/f ringMB=%.2f/f",
					    double(d3.mt_ticks) * ms_per_tick * inv_f,
					    100.0 * double(d3.mt_inline) * inv_f, 100.0 * double(d3.mt_wait) * inv_f,
					    double(d3.pack_ticks) * ms_per_tick * inv_f,
					    double(d3.submit_ticks) * ms_per_tick * inv_f,
					    double(g_vk_details_touch_ticks) * ms_per_tick * inv_f,
					    cells ? 100.0 * double(d3.cell_stay) / double(cells) : 0.0,
					    double(d3.decomp) * inv_f,
					    double(d3.ring_bytes) / (1024.0 * 1024.0) * inv_f);
				}
				d3 = SVkDetailsD3();
				g_vk_details_touch_ticks = 0;
				g_vk_details_touch_calls = 0;
			}
		}
		++s_detail_census.episodes;
		if (RImplementation.phase == CRender::PHASE_SMAP)
			++s_detail_census.episodes_smap;
	}

	// Render-prepare
	//	Update timer
	//	Can't use Device.fTimeDelta since it is smoothed! Don't know why, but smoothed value looks more choppy!
	float fDelta = Device.fTimeGlobal - m_global_time_old;
	if ((fDelta < 0) || (fDelta > 1)) fDelta = 0.03f;
	m_global_time_old = Device.fTimeGlobal;

	m_time_rot_1 += (PI_MUL_2 * fDelta / swing_current.rot1);
	m_time_rot_2 += (PI_MUL_2 * fDelta / swing_current.rot2);
	m_time_pos += fDelta * swing_current.speed;

	float tm_rot1 = m_time_rot_1;
	float tm_rot2 = m_time_rot_2;

	Fvector4 dir1, dir2;
	dir1.set(_sin(tm_rot1), 0, _cos(tm_rot1), 0).normalize().mul(swing_current.amp1);
	dir2.set(_sin(tm_rot2), 0, _cos(tm_rot2), 0).normalize().mul(swing_current.amp2);

	// Setup geometry and DMA
	RCache.set_CullMode(CULL_NONE);
	RCache.set_xform_world(Fidentity);
	RCache.set_Geometry(hw_Geom);

	//	Zeroed once per hw_Render episode, not per dump. hw_Render_dump runs
	//	three times a frame (wave0, wave1, still), so a per-dump reset would
	//	discard what the previous two counted and the DT_Vis/Cnt overlay would
	//	only ever show the still-LOD's instances - a third of the grass, which
	//	reads as the detail load being small. This is the number the user is
	//	asked to compare against D3D11, so it has to mean "instances drawn
	//	this frame". dx10DetailManager_VS.cpp resets per dump instead; that
	//	file owns its own counter.
	Device.Statistic->RenderDUMP_DT_Count = 0;

	float scale = 1.f / float(quant);
	Fvector4 wave, prev_wave;
	Fvector4 consts;

	// Wave0
	consts.set(scale, scale, ps_r__Detail_l_aniso, ps_r__Detail_l_ambient);
	wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, m_time_pos);
	prev_wave.set(1.f / 5.f, 1.f / 7.f, 1.f / 3.f, prev_time);
	hw_Render_dump(consts, wave.div(PI_MUL_2), dir1, prev_wave.div(PI_MUL_2), prev_dir1, 1, 0, L);

	// Wave1
	wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, m_time_pos);
	prev_wave.set(1.f / 3.f, 1.f / 7.f, 1.f / 5.f, prev_time);
	hw_Render_dump(consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), prev_dir2, 2, 0, L);

	// Still
	consts.set(scale, scale, scale, 1.f);
	hw_Render_dump(consts, wave.div(PI_MUL_2), dir2, prev_wave.div(PI_MUL_2), prev_dir2, 0, 1, L);

	if (prev_frame != Device.dwFrame)
	{
		prev_frame = Device.dwFrame;

		// Prev Frame swing time
		prev_time = m_time_pos;

		// Prev frame dir
		prev_dir1.set(dir1);
		prev_dir2.set(dir2);
	}

	RCache.set_CullMode(CULL_CCW);
}

//	W7-P4 dedupe stamp: a (table, dump call) pair per table whose invariant set
//	(dump parameters, xform, grass_align, benders) hw_Render_dump has already
//	written during that call. Eight slots, round-robin; an evicted table only
//	costs a rewrite, never a wrong value.
struct SVkDetailInvariantStamp
{
	const R_constant_table* table;
	u32 call;
};
static SVkDetailInvariantStamp s_invariant_stamp[8];
static u32 s_invariant_next = 0;
static u32 s_dump_call = 0;

void CDetailManager::hw_Render_dump(const Fvector4& consts, const Fvector4& wave, const Fvector4& wind,
                                    const Fvector4& prev_wave, const Fvector4& prev_wind, u32 var_id, u32 lod_id,
                                    light* L)
{
	if (RImplementation.phase == CRender::PHASE_SMAP && var_id == 0)
		return;

	//	Where the detail frame actually goes. DT_RENDER measures the whole of
	//	CDetailManager::Render (shared DetailManager.cpp); this narrows it to the
	//	dump and divides by batches, which is the number that matters because the
	//	batch count is fixed by the shader (`array` is 61 instances wide, see
	//	hw_Load_Geom) and cannot be traded against per-batch cost without touching
	//	the shader.
	//
	//	No per-batch CTimer pair anywhere in this function, deliberately:
	//	CTimer::GetElapsed_sec brackets its arithmetic with FPU::m64r()/m24r() -
	//	two control-word writes, each a pipeline-serialising instruction - on top
	//	of two QueryPerformanceCounter calls. A grass-heavy view issues thousands
	//	of batches a frame, so a per-batch pair costs on the order of a
	//	millisecond of the frame it is measuring, and charges that cost to
	//	whichever half it was meant to exonerate. Wall-clock throttled, no
	//	switch, because a number nobody can see is a number nobody checks.
	static float s_t_dump = 0.f;
	static u32 s_batches = 0, s_last_dump_ms = 0;

	//	DT_RENDER submit-vs-fill split. Submit ticks bracket ONLY the two
	//	RCache.Render() call sites below - two raw CPU::QPC() reads per batch,
	//	never CTimer::GetElapsed_sec, for the reason the comment above this one
	//	gives. Fill is derived (total dump time minus submit), never separately
	//	timed, so the hot per-instance loop below carries zero added
	//	instrumentation cost. Gather is read from the existing DX-standard
	//	DetailManager.cpp timers (RenderDUMP_DT_VIS/DT_Cache - shared code,
	//	identical cost model on both backends) rather than re-measured here.
	static u64 s_probe_submit_ticks = 0;
	static u32 s_probe_items = 0;
	static u32 s_probe_batches = 0;
	//	Timer started only under -dxdebug: its result feeds nothing but the
	//	dxdebug-gated VK details log below, and Start() is a QPC read.
	CTimer t_total;
	if (RenderDebug::Enabled())
		t_total.Start();

	//	W5-D3 ring-bytes bracket: ONE read pair per dump call, no per-write work.
	//	ConstantRingVK.cursor only resets in OnFrameBegin (never inside a frame),
	//	so within this call it cannot wrap; when the primary slice fills,
	//	VK_ConstantRing::Alloc spills to a separate buffer tracked by spill_cursor,
	//	which is counted too. A mid-dump EnsureSpill() that swaps the spill
	//	buffer restarts spill_cursor at 0, so a changed spill_buffer handle means
	//	"bytes since the swap" (spill_cursor after) - bytes written to the retired
	//	spill buffer before the swap are not recoverable and are not counted
	//	(an under-count only on a frame that spills, which also trips the ring's
	//	own spill diagnostics).
	const VkDeviceSize d3_ring0 = RenderDebug::Enabled() ? ConstantRingVK.cursor : 0;
	const VkDeviceSize d3_spill0 = RenderDebug::Enabled() ? ConstantRingVK.spill_cursor : 0;
	const VkBuffer d3_spill_buf0 = RenderDebug::Enabled() ? ConstantRingVK.spill_buffer : VK_NULL_HANDLE;

	//	Function-local rather than file-scope, and that is not a style choice.
	//	g_pStringContainer is created at runtime, by xrMemory::_initialize, so
	//	any file-scope shared_str runs its constructor before the container
	//	exists. _set stores a null in that case rather than faulting, so the
	//	object is permanently empty and every lookup below misses in silence -
	//	which draws as grass with no transform, no error, no validation message.
	//	Linkage is irrelevant: this holds in a DLL exactly as in the exe. A local
	//	static initialises on first call, long after xrCore is up. Same reason
	//	dx10DetailManager_VS.cpp declares its copies inside this function.
	static shared_str strConsts("consts");
	static shared_str strWave("wave");
	static shared_str strDir2D("dir2D");
	static shared_str strArray("array");
	static shared_str strXForm("xform");

	// Vanilla grass/trees wind
	static shared_str strWavePrev("wave_prev");
	static shared_str strDir2DPrev("dir2D_prev");

	// Grass Benders
	static shared_str strPrevPos("benders_prevpos");
	static shared_str strPos("benders_pos");
	static shared_str strGrassSetup("benders_setup");

	static shared_str strExData("exdata");
	static shared_str strGrassAlign("grass_align");

	// Grass benders data
	IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;
	Fvector4 player_pos = {0, 0, 0, 0};
	int BendersQty = _min(16, ps_ssfx_grass_interactive.y + 1);

	// Add Player?
	if (ps_ssfx_grass_interactive.x > 0)
		player_pos.set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);

	// Matrices and offsets
	u32 vOffset = 0;
	u32 iOffset = 0;

	vis_list& list = m_visibles[var_id];

	//	Once per dump: neither operand of the sector-visibility test below,
	//	nor light_sector_visible, is written anywhere reachable from this
	//	function for the length of one hw_Render_dump call - pOutdoorSector/
	//	pLastSector only change in LoadSectors/UnloadSectors (level load) and
	//	once per frame in CRender::Calculate; m_camera_sector_frustums is
	//	only cleared+refilled by render_scene_flat (R5P_flat, a sibling
	//	top-level phase never called from here); light_sector_visible is a
	//	caller-set member, written only by r5.cpp immediately around its own
	//	hw_Render(...) call sites (saved/restored there), never inside this
	//	file. Every instance in this dump would recompute the identical
	//	value the old per-instance reads used, so both are hoisted once per
	//	dump/light instead of once per instance. The per-instance
	//	light-RANGE test, cleanup and offset-advancement below are
	//	untouched.
	const bool sector_reject = RImplementation.pOutdoorSector != RImplementation.pLastSector &&
	    !RImplementation.m_camera_sector_frustums.is_reached(RImplementation.pOutdoorSector);
	const bool smap_light_visible = light_sector_visible;
	const bool smap_phase = RImplementation.phase == CRender::PHASE_SMAP;
	//	Both reject tests are per-dump constants, so when either holds EVERY
	//	instance of every object would `continue`: skip the pass loop (binds,
	//	constant maps, blade loop) outright. The per-object `vis.clear_not_free()`
	//	below still runs - skipping it would leave m_visibles pointing into the
	//	pool next frame.
	const bool skip_batches = sector_reject || (smap_phase && !smap_light_visible);
	const float light_range_sq = _sqr(light_range);
	//	Per-call identity for the invariant stamp. Keyed on the call, not on
	//	(table, var_id, frame): hw_Render runs several times a frame, and
	//	prev_wave/prev_wind change between those calls (prev_time advances at the
	//	end of each frame's first call), so a frame-keyed stamp would keep the
	//	first call's prev values for the rest of the frame.
	const u32 dump_call = ++s_dump_call;
	//	Hoisted out of the blade loop: fade_distance is not written by anything
	//	reachable from this dump, so the test is the same for every instance.
	const bool fade_by_light = fade_distance <= -1;

	// Iterate
	for (u32 O = 0; O < objects.size(); O++)
	{
		CDetail& Object = *objects[O];
		xr_vector<SlotItemVec*>& vis = list[O];
		if (!vis.empty())
		{
			//	A detail whose shader never produced this LOD element cannot
			//	draw. The visible list is still cleared below and the VB/IB
			//	offsets still advance at the bottom of the loop, so one broken
			//	detail shader costs its own grass and nothing else's.
			ShaderElement* E = Object.shader ? Object.shader->E[lod_id]._get() : nullptr;
			//	DX11 dereferences this element unguarded, so it is never null
			//	there - a null here is R5 failing to build something R4 built,
			//	and it costs exactly this model's grass everywhere it grows.
			//	Patchy detail that moves with the view looks identical to
			//	culling from the outside, so count it rather than infer it.
			if (!E)
			{
				static u32 reported = 0;
				//	dxdebug MUST short-circuit first, same reason as
				//	vkDraw.cpp's r5_report_sentinels: ++reported spends this
				//	topic's budget, so evaluating it while un-instrumented
				//	would burn all 4 slots on ordinary play before a
				//	-dxdebug run ever gets to see one.
				if (RenderDebug::Enabled() && reported < 4)
				{
					++reported;
					RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
						"[DETAILS] model %u has no element %u - its grass never draws",
					    O, lod_id);
				}
			}
			for (u32 iPass = 0; E && !skip_batches && iPass < E->passes.size(); ++iPass)
			{
				RCache.set_Element(E, iPass);
				//	Same call the dx10 detail manager makes after its bind:
				//	without it the grass packs whatever material the previous
				//	walker applied.
				RImplementation.apply_lmaterial();
				//	Probed here rather than at shader load because this is the
				//	element the constants actually go to; details\set reflecting
				//	a name says nothing about what a detail shader reflected.
				//	Same dxdebug-first ordering as the reported-count guard
				//	above: constants_reported is this topic's one-shot budget.
				static bool constants_reported = false;
				if (RenderDebug::Enabled() && !constants_reported)
				{
					constants_reported = true;
					report_constant(strConsts);
					report_constant(strWave);
					report_constant(strDir2D);
					report_constant(strArray);
					report_constant(strXForm);
					report_constant(strWavePrev);
					report_constant(strDir2DPrev);
					report_constant(strPrevPos);
					report_constant(strPos);
					report_constant(strGrassSetup);
					report_constant(strExData);
					report_constant(strGrassAlign);
				}

				//	W7-P4: the dump parameters, xform, grass_align and the benders are
				//	identical for every object and pass of this call, so they are written
				//	once per bound table per call instead of once per pass.
				bool write_invariants = true;
				for (const SVkDetailInvariantStamp& st : s_invariant_stamp)
				{
					if (st.table == RCache.get_ctable() && st.call == dump_call)
					{
						write_invariants = false;
						break;
					}
				}
				if (write_invariants)
				{
					s_invariant_stamp[s_invariant_next] = {RCache.get_ctable(), dump_call};
					s_invariant_next = (s_invariant_next + 1) % 8;

					RCache.set_c(strConsts, consts);
					RCache.set_c(strWave, wave);
					RCache.set_c(strDir2D, wind);
					RCache.set_c(strXForm, Device.mFullTransform);
					RCache.set_c(strGrassAlign, ps_ssfx_terrain_grass_align);

					RCache.set_c(strWavePrev, prev_wave);
					RCache.set_c(strDir2DPrev, prev_wind);
				}

				//	W5-D3 pack bracket: ONE QPC pair per (object, pass) from the first
				//	by-name get_ConstantDirect through the last batch flush, minus the
				//	RCache.Render() ticks (submit_ticks) that ran inside it. The two
				//	closes are the `!c_storage` continue and the end of the pass body.
				const u64 d3_pk_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
				const u64 d3_pk_sub0 = g_vk_details_d3.submit_ticks;

				if (write_invariants && ps_ssfx_grass_interactive.y > 0)
				{
					RCache.set_c(strGrassSetup, ps_ssfx_int_grass_params_1);

					Fvector4* c_grass;
					{
						void* GrassData;
						RCache.get_ConstantDirect(strPos, BendersQty * sizeof(Fvector4) * 2, &GrassData, 0, 0);
						c_grass = (Fvector4*)GrassData;
					}

					if (c_grass)
					{
						c_grass[0].set(player_pos);
						c_grass[16].set(0.0f, -99.0f, 0.0f, 1.0f);

						for (int Bend = 1; Bend < BendersQty; Bend++)
						{
							c_grass[Bend].set(GData.pos[Bend].x, GData.pos[Bend].y, GData.pos[Bend].z,
							                  GData.radius_curr[Bend]);
							c_grass[Bend + 16].set(GData.dir[Bend].x, GData.dir[Bend].y, GData.dir[Bend].z,
							                       GData.str[Bend]);
						}
					}

					Fvector4* c_prev_grass;
					{
						void* prev_GrassData;
						RCache.get_ConstantDirect(strPrevPos, BendersQty * sizeof(Fvector4) * 2, &prev_GrassData, 0, 0);
						c_prev_grass = (Fvector4*)prev_GrassData;
					}

					if (c_prev_grass)
					{
						for (int Bend = 0; Bend < BendersQty; Bend++)
						{
							c_prev_grass[Bend].set(GData.prev_pos[Bend]);
							c_prev_grass[Bend + 16].set(GData.prev_dir[Bend]);
						}
					}
				}

				//	`exdata` is an SSFX addition; the stock r3 detail shader does
				//	not declare it, and then this resolves to null for every batch
				//	of every object for the whole level. Whether it exists is a
				//	property of the bound element, not of the batch, so it is
				//	settled once here and the per-batch remap below is skipped
				//	when it does not - which is the vanilla shader set.
				//	The two constants every batch re-arms, resolved ONCE for the table this
				//	pass bound (set_Element above): the by-name lookup per batch bought the
				//	same answer every time. Only the R_constant* is cached - the data
				//	pointers (pVData/pExtraData) are ring memory that changes at every
				//	batch flush and are re-fetched through these on each one.
				R_constant* const C_exdata = RCache.get_c(strExData);
				R_constant* const C_array = RCache.get_c(strArray);
				Fvector4* c_ExData = 0;
				{
					void* pExtraData;
					RCache.get_ConstantDirect(C_exdata, hw_BatchSize * sizeof(Fvector4), &pExtraData, 0, 0);
					c_ExData = (Fvector4*)pExtraData;
				}
				const bool have_exdata = (0 != c_ExData);

				//	The per-instance transform array. A null here means the
				//	whole batch would draw at the origin with a zero matrix, so
				//	there is nothing to salvage - skip the pass instead of
				//	filling a null pointer. The resolve report above already
				//	named it.
				Fvector4* c_storage = 0;
				{
					void* pVData;
					RCache.get_ConstantDirect(C_array, hw_BatchSize * sizeof(Fvector4) * 4, &pVData, 0, 0);
					c_storage = (Fvector4*)pVData;
				}
				if (!c_storage)
				{
					if (RenderDebug::Enabled())
						g_vk_details_d3.pack_ticks += (CPU::QPC() - d3_pk_t0) -
						    (g_vk_details_d3.submit_ticks - d3_pk_sub0);
					continue;
				}

				u32 dwBatch = 0;

				xr_vector<SlotItemVec*>::iterator _vI = vis.begin();
				xr_vector<SlotItemVec*>::iterator _vE = vis.end();
				for (; _vI != _vE; _vI++)
				{
					SlotItemVec* items = *_vI;
					SlotItemVecIt _iI = items->begin();
					SlotItemVecIt _iE = items->end();
					for (; _iI != _iE; _iI++)
					{
						//	The list holds POINTERS into the SlotItem pool, so the
						//	hardware prefetcher sees a linear walk of the pointer
						//	array and nothing about the ~180-byte objects it names.
						//	Each iteration reads mRotY_calculated and writes alpha,
						//	which is two to three lines at an address the CPU could
						//	not have guessed. This is the loop's dominant cost -
						//	roughly 37 ns per instance measured, against a handful
						//	of arithmetic ops and 64 bytes written.
						//
						//	Four ahead: at ~180 bytes an item that is ~11 lines of
						//	lookahead, enough to cover a DRAM hit at this loop's
						//	issue rate without evicting what the current iteration
						//	still needs. Reading one past the end is why the bound
						//	is checked - _mm_prefetch on a wild address is defined
						//	(it never faults), but the pointer load that feeds it
						//	is not. Written as a distance rather than `_iI + 4 <
						//	_iE` so a debug-iterator build does not trip forming
						//	the past-the-end iterator it would then reject.
						if ((_iE - _iI) > 4)
							_mm_prefetch((const char*)_iI[4], _MM_HINT_T0);

						SlotItem& Instance = **_iI;

						//	The GENERAL (every phase, not just PHASE_SMAP)
						//	is_sector_visible reject the dx10 twin applies
						//	unconditionally to every instance -
						//	`!RImplementation.GMBase.is_sector_visible(
						//	pOutdoorSector)` -> continue, where is_sector_
						//	visible itself is `sector == i_start || (found
						//	in m_sector_frustums)`. GMBase is never
						//	populated on R5 (no DSGraphManager walk), so
						//	this reads the camera's own TraverseSectors
						//	result instead - m_camera_sector_frustums,
						//	filled ONCE a frame by render_scene_flat seeded
						//	at pLastSector, the exact camera walk
						//	GMBase.traverse(pLastSector, ...) feeds on dx10
						//	- with pLastSector standing in for i_start (it
						//	IS the seed) and map membership standing in for
						//	m_sector_frustums, matching the established R5
						//	answer to this same question for statics
						//	(render_scene_flat's admission test) and for
						//	dynamics/particles. Those sites skip the
						//	`sector == i_start` fast path because they never
						//	test the seed sector against itself; this one
						//	can (pOutdoorSector legitimately IS pLastSector
						//	on a single-sector level), so it is kept
						//	explicit rather than relying on the walk's own
						//	first-frustum push to make the map membership
						//	test alone agree with it. A null pOutdoorSector
						//	(no level loaded) equals a null pLastSector the
						//	same way dx10's both-null `sector == i_start`
						//	does, so this never rejects before a level owns
						//	sectors either.
						//	sector_reject and the shadow pass's light-sector
						//	test are handled once per dump via skip_batches.

						//	The real per-instance range reject, mirroring the
						//	dx10 twin's `L->position.distance_to_sqr(
						//	Instance.position) >= _sqr(L->range)` -> continue
						//	without dereferencing a `light*` - no light instance
						//	is ever built on R5. r5_render_spot_smap_detail is the
						//	only caller that runs inside PHASE_SMAP, so the phase
						//	check alone is enough to scope this to the shadow pass;
						//	it never fires for the normal scene draw, which is what
						//	the fade branch below still handles unchanged.
						//	R4's OTHER shadow-pass reject, `!L->GMLight.
						//	is_sector_visible(pOutdoorSector)`, is the
						//	smap_light_visible half of skip_batches above (see
						//	light_sector_visible's comment in DetailManager.h).
						if (smap_phase && Instance.position.distance_to_sqr(light_position) >= light_range_sq)
							continue;

						u32 base = dwBatch * 4;

						//	Steady-state instances are already at their target and GoToValue
						//	would return 0 and write the same value back, so skip the call and
						//	keep their SlotItem lines clean.
						if (Instance.alpha != Instance.alpha_target)
							Instance.alpha += GoToValue(Instance.alpha, Instance.alpha_target);

						float scale = 1.f;

						// Sort of fade using the scale
						// fade_distance == -1 use light_position to define "fade", anything else uses fade_distance
						if (fade_by_light)
							scale *= 1.0f - Instance.position.distance_to_xz_sqr(light_position) * 0.005f;
						else if (Instance.distance > fade_distance)
							scale *= 1.0f - _abs(Instance.distance - fade_distance) * 0.005f;

						if (scale <= 0 || Instance.alpha <= 0)
							break;

						// Build matrix ( 3x4 matrix, last row - color )
						Fmatrix& M = Instance.mRotY_calculated;
						c_storage[base + 0].set(M._11 * scale, M._21 * scale, M._31 * scale, M._41);
						c_storage[base + 1].set(M._12 * scale, M._22 * scale, M._32 * scale, M._42);
						c_storage[base + 2].set(M._13 * scale, M._23 * scale, M._33 * scale, M._43);

						// Build color
						// R2 only needs hemisphere
						float h = Instance.c_hemi;
						float s = Instance.c_sun;
						c_storage[base + 3].set(s, s, s, h);

						if (c_ExData)
							c_ExData[dwBatch].set(Instance.normal.x, Instance.normal.y, Instance.normal.z,
							                      Instance.alpha);

						dwBatch++;
						if (dwBatch == hw_BatchSize)
						{
							// flush
							Device.Statistic->RenderDUMP_DT_Count += dwBatch;
							if (RenderDebug::Enabled())
							{
								const u32 cp = (RImplementation.phase == CRender::PHASE_SMAP) ? 1u : 0u;
								s_detail_census.instances[cp][var_id] += dwBatch;
								++s_detail_census.batches[cp];
							}
							u32 dwCNT_verts = dwBatch * Object.number_vertices;
							u32 dwCNT_prims = (dwBatch * Object.number_indices) / 3;
							{
								const u64 probe_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
								RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
								if (RenderDebug::Enabled())
								{
									const u64 probe_dt = CPU::QPC() - probe_t0;
									s_probe_submit_ticks += probe_dt;
									g_vk_details_d3.submit_ticks += probe_dt;
								}
							}
							if (RenderDebug::Enabled())
							{
								++s_batches;
								s_probe_items += dwBatch;
								++s_probe_batches;
							}
							RCache.stat.r.s_details.add(dwCNT_verts);

							// restart
							dwBatch = 0;

							//	Re-arm the constant block after the flush. On D3D
							//	this genuinely remapped a buffer the draw had
							//	consumed; under VK it does the same thing again -
							//	VK_ConstantBufferShadow::AccessDirect hands this
							//	block RING memory, and the batch just flushed
							//	recorded a draw naming that slice, so this call is
							//	what takes the next one. Before the write-through
							//	it was still load-bearing for a weaker reason (the
							//	dirty flag Access() sets, without which every batch
							//	after the first drew with the first batch's
							//	transforms). Either way it must not be hoisted out
							//	of the loop.
							{
								void* pVData;
								RCache.get_ConstantDirect(C_array, hw_BatchSize * sizeof(Fvector4) * 4, &pVData, 0, 0);
								c_storage = (Fvector4*)pVData;
							}
							if (!c_storage)
								break;

							//	Only when the bound element declares it; see the
							//	note where c_ExData is first resolved. Null stays
							//	null, so re-asking every batch bought a failed name
							//	lookup per batch and nothing else.
							if (have_exdata)
							{
								void* pExtraData;
								RCache.get_ConstantDirect(C_exdata, hw_BatchSize * sizeof(Fvector4), &pExtraData, 0,
								                          0);
								c_ExData = (Fvector4*)pExtraData;
							}
						}
					}

					if (!c_storage)
						break;
				}
				// flush if nessecary
				if (dwBatch && c_storage)
				{
					Device.Statistic->RenderDUMP_DT_Count += dwBatch;
					if (RenderDebug::Enabled())
					{
						const u32 cp = (RImplementation.phase == CRender::PHASE_SMAP) ? 1u : 0u;
						s_detail_census.instances[cp][var_id] += dwBatch;
						++s_detail_census.batches[cp];
					}
					u32 dwCNT_verts = dwBatch * Object.number_vertices;
					u32 dwCNT_prims = (dwBatch * Object.number_indices) / 3;
					{
						const u64 probe_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
						RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, dwCNT_verts, iOffset, dwCNT_prims);
						if (RenderDebug::Enabled())
						{
							const u64 probe_dt = CPU::QPC() - probe_t0;
							s_probe_submit_ticks += probe_dt;
							g_vk_details_d3.submit_ticks += probe_dt;
						}
					}
					if (RenderDebug::Enabled())
					{
						++s_batches;
						s_probe_items += dwBatch;
						++s_probe_batches;
					}
					RCache.stat.r.s_details.add(dwCNT_verts);
				}
				if (RenderDebug::Enabled())
					g_vk_details_d3.pack_ticks += (CPU::QPC() - d3_pk_t0) -
					    (g_vk_details_d3.submit_ticks - d3_pk_sub0);
			}
			// Clean up
			// KD: we must not clear vis on r2 since we want details shadows
			if (ps_ssfx_grass_shadows.x <= 0)
			{
				if (!psDeviceFlags2.test(rsGrassShadow) || RImplementation.PHASE_NORMAL == RImplementation.phase)
					vis.clear_not_free();
			}
		}
		vOffset += hw_BatchSize * Object.number_vertices;
		iOffset += hw_BatchSize * Object.number_indices;
	}

	//	Accumulated across every call this frame: hw_Render_dump runs once per
	//	detail variant and LOD, so one call's numbers would say nothing. One timer
	//	pair per dump, three a frame - never one per batch, for the reason the
	//	note at the top of the function gives.
	//
	//	Read this ONLY from a run without -dxvalidate. Validation cost is
	//	per-command and this path issues a push-descriptor plus a draw per batch,
	//	so the layers land almost entirely in here and would frame a validation
	//	artefact as a draw-path defect.
	if (RenderDebug::Enabled())
	{
		VkDeviceSize ring_bytes = ConstantRingVK.cursor - d3_ring0;
		ring_bytes += (ConstantRingVK.spill_buffer == d3_spill_buf0) ? (ConstantRingVK.spill_cursor - d3_spill0)
		                                                              : ConstantRingVK.spill_cursor;
		g_vk_details_d3.ring_bytes += ring_bytes;
	}

	if (RenderDebug::Enabled())
		s_t_dump += t_total.GetElapsed_sec() * 1000.f;
	if (RenderDebug::Enabled() && RenderDebug::Throttled(s_last_dump_ms, 10000))
	{
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "VK details: %u batches in %.2f ms, %.1f us per batch | validation %s",
		    s_batches, s_t_dump,
		    s_batches ? s_t_dump * 1000.f / float(s_batches) : 0.f,
		    RenderDebug::ValidationEnabled() ? "ON - figures are void" : "off");

		//	The gather/submit/fill split. 'gather' is the shared
		//	UpdateVisibleM+cache_Update walk (DetailManager.cpp, byte-identical
		//	code on both backends - printed for context, not itself a
		//	VK-specific cost). 'submit' is measured directly (see the statics'
		//	own comment above this function). 'fill' is derived: total dump time
		//	minus submit, i.e. everything else in the dump (element/pass bind,
		//	per-instance transform+colour build, constant remaps). Read only from
		//	a run without -dxvalidate - the validation layers tax every vkCmd
		//	call; -dxdebug alone does not void these figures.
		{
			const float submit_ms = float(double(s_probe_submit_ticks) * 1000.0 / double(CPU::qpc_freq ? CPU::qpc_freq : 1));
			const float fill_ms = s_t_dump - submit_ms;
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "VK detail probe: gather %.2f/%.2f ms (vis/cache) | fill %.2f ms | submit %.2f ms (%.1f us/batch) | "
			    "%u items, %u batches | validation %s",
			    Device.Statistic->RenderDUMP_DT_VIS.result, Device.Statistic->RenderDUMP_DT_Cache.result,
			    fill_ms, submit_ms,
			    s_probe_batches ? submit_ms * 1000.f / float(s_probe_batches) : 0.f,
			    s_probe_items, s_probe_batches,
			    RenderDebug::ValidationEnabled() ? "ON - figures are void" : "off");
		}

		s_t_dump = 0.f;
		s_batches = 0;
		s_probe_submit_ticks = 0;
		s_probe_items = 0;
		s_probe_batches = 0;
	}
}
