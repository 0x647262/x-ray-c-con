//	R5.cpp - CRender for the Vulkan renderer: the frame entry
//	(CRender::Render), the scene walks that stand in for R4's dsgraph, and the
//	shader-constant binders. Declarations and the member lists live in r5.h.
//	Two things to know before editing:
//	1. The phase order in CRender::Render is R4's and is load-bearing. Beyond
//	the obvious target dependencies, game code called from these passes has
//	ORDER-DEPENDENT SIDE EFFECTS: renderable_Render decides what an object
//	contributes from the phase it is called in, and CActor's shadow arm un-
//	hides head bones that the first-person body draw then re-hides. Moving a
//	call can change the picture in a way no draw-state census can see. 2. Every
//	`continue` in render_scene_flat owns a counter, and the throttled report
//	checks that the dispositions sum to the visual count. An uncounted exit is
//	geometry dropped without a name; that has happened.
//	The walks draw immediately rather than building a graph, so work a later
//	scope must own (distortion, emissive, forward-blended, wallmarks, LOD
//	impostors) is stashed in a member list here and drained by the pass holding
//	the right render scope. Under PHASE_SMAP those stashes are suppressed - see
//	add_Dynamic.

#include "stdafx.h"
#include "r5.h"
#include "r5_stubs.h"
#include "r5_vk_demand.h"
#include "../xrRender/FBasicVisual.h"
#include "../xrRender/FVisual.h" // Fvisual::m_fast/rm_geom - W5-D4 MDI legal-key probe
#include "../xrRender/FProgressive.h" // FProgressive::vk_resolve_draw - 5B R5MdiReplay
#include "../xrRender/DetailManager.h"
#include "../xrRender/DetailModel.h"
#include "r5_rendertarget.h"
#include "r5_ui3d_atlas.h"
#include "r5_fluid.h" // r5_fluid_update/r5_fluid_volumes - CRender::Render() below
#include "r5_bus_passes.h" // r5_bus_phase - the shader bus pass slots in CRender::Render() below
#include "r5_hdr10.h" // r5_hdr10_phase_bloom/_lens_flare - CRender::Render() below
#include "r5_bus_mask.h" // r5_bus_mask_* - the shader bus object masks: tag stamp, draw capture and replay
#include "r5_bus_readback.h" // r5_bus_readback_capture - the shader bus readback taps in CRender::Render() below
#include "r5_ssfx_special_pos.h"
#include "r5_ssfx_terrain.h"
#include "r5_ssfx_water_data.h"
#include "../xrRenderPC_R4/r2_types.h"
#include "../../xrEngine/environment.h"
#include "r5_create_shader.h"
#include "../xrRender/FHierrarhyVisual.h"
#include "../xrRender/SkeletonCustom.h"
#include "../xrRender/flod.h"
#include "../xrRender/ParticleGroup.h"
#include "../xrRender/ParticleEffect.h"
#include "../xrRender/CHudInitializer.h"
#include "../xrRender/CCustomFOVInitializer.h"
#include "../../xrEngine/xr_ioconsole.h" // Console (r5-only walk/cull switches below)
#include "../../xrEngine/xr_ioc_cmd.h"
//	g_hud, and CCustomHUD::Render_Last for the first-person weapon
#include "../../xrEngine/CustomHUD.h"
//	CParticlesAsync::Wait, the join for worker-built particle geometry
//	(r4_R_render.cpp includes it for the same reason).
#include "../../xrParticles/ParticlesAsyncManager.h"
// The spatial query for dynamic renderables needs both ISpatial.h (for the
// type bitmask and q_frustum) and IRenderable.h (for renderable_Render).
#include "../../xrCDB/ISpatial.h"
#include "../../xrEngine/IRenderable.h"
#include "../xrRenderVK/vkShaderCompiler.h"
#include "../xrRenderVK/vkShaderCache.h"
//	r5_report_once: the shared budget table the add_Dynamic diagnostic and
//	the level-transition re-arm go through.
#include "../xrRenderVK/vkDraw.h"
#include "../xrRenderVK/vkState.h" // vkState::z_enable/z_write/z_func - 5B pass legality
#include "../xrRenderVK/vkLog.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "../xrRenderVK/vkSH_Texture.h" // r5_texture_prefetch_stage - models_Prefetch below
//	CROS_impl, the per-object light tracer. Shared with R1/R2/R4; r4.cpp includes
//	it for the same two reasons - ros_create and apply_object. xr_object.h for
//	CObject, which render_scene_dynamic's view-entity pump dereferences.
#include "../xrRender/LightTrack.h"
#include "../../xrEngine/xr_object.h"

CRender RImplementation;
R5_ShaderOptions& r5_o = RImplementation.o;

//	ENGINE dims, not the swapchain extent. Every caller of these two is a
//	screen-pixel-space UI consumer - ui_core::pp_start (the PP-UI scale the main
//	menu lays out with, plus g_current_font_scale), GameFont's DI2PX/DI2PY,
//	CHUDCrosshair, CHUDTarget - and all of them have to agree with the number
//	the UI vertex shader divides by, which is screen_res = Device.dwWidth
//	(cl_screen_res in Blender_Recorder_StandartBinding.cpp feeding
//	stub_notransform_t.vs). Under borderless render-scale the swapchain is the
//	monitor while Device is the vid_mode, so answering from the swapchain made
//	pp_start lay the menu out in monitor pixels and screen_res then map them to
//	twice the NDC they should occupy: the 2x-and-cropped menu the boot-path
//	extent mismatch produced. It is also what R4 answers - its CRenderTarget
//	dwWidth/dwHeight is the bound RT (u_setrt), which at menu time is
//	Device.dwWidth, and on DX11 that IS the vid_mode backbuffer DXGI stretches.
u32 CRenderTargetR5::get_width() { return Device.dwWidth; }
u32 CRenderTargetR5::get_height() { return Device.dwHeight; }

//	The actor/camera post-process state. Written by CCameraManager::ApplyDevice
//	through the setters above, read by CRenderTarget::phase_pp.
R5_PPParams r5_pp;

CLight_R5::CLight_R5()
{
	//	Same registration light::light() does (light.cpp). Not optional: the
	//	ISpatialOwner destructor calls SpatialComponent->OwnerReset() with no
	//	null check, so a light that never registered crashes on delete.
	ISpatialOwner::spatial_create(g_SpatialSpaceLights, this, STYPE_LIGHTSOURCE);
}

CLight_R5::~CLight_R5()
{
	//	Deactivate and unregister here, in the destructor — ~light() does the
	//	same (light.cpp). The list erase cannot live only in destroy():
	//	resptr_base::_dec (xrCore/xr_resource.h) releases the last ref_light
	//	reference with a raw xr_delete that never reaches destroy(), so a light
	//	freed that way stayed in v_all_lights and phase_accumulate dereferenced
	//	the freed pointer on the first render of the next level (the second-
	//	save-load crash).
	set_active(false);
	//	4B-HWOCC-2: no pending occlusion query may keep naming this light -
	//	harvest dereferences entry.light, and a later light allocated at this
	//	address would otherwise inherit the dead light's results.
	RImplementation.occq_forget_light(this);
	RImplementation.v_all_lights.erase(
		std::remove(RImplementation.v_all_lights.begin(),
		            RImplementation.v_all_lights.end(), this),
		RImplementation.v_all_lights.end());
	//	RETIRED the call that used to sit here:
	//	Target->spot_smap_track_release_owner (this), which nulled this light's
	//	slot in the now-deleted m_spot_smap_track pool before this destructor
	//	finished. Preserved history: that hook existed because
	//	m_spot_smap_track's owner field was a pointer-identity tag into this
	//	light with no lifetime tie to it - without the release, a slot this
	//	light still held would stay keyed to its freed address until LRU-
	//	evicted, and if xr_new handed that address to a later light before
	//	eviction, the wait-ranking lookup (r5_rendertarget.cpp) would
	//	misattribute the dead light's xform and frames_since_render to the
	//	unrelated new light - a use-after-free-by-identity bug, not a
	//	dereference of freed memory. Moot now: m_spot_smap_track is gone with
	//	the ranking pool it tracked, so there is no pointer-identity slot left
	//	to misattribute.
}

//	Lazy per-light shadow-caster seed sector. Full contract/rationale on the
//	fields this reads (r5.h). Out-of-line because RImplementation (r5.h,
//	declared after this class) is the only way to reach CRender::detectSector -
//	the same reason the ctor/dtor/destroy above are out-of-line rather than
//	inline in the class body.
CSector_R5* CLight_R5::resolve_smap_sector() const
{
	if (m_smap_sector_dirty || m_smap_sector_gen != RImplementation.m_sectors_generation)
	{
		//	detectSector(const Fvector&) (r5_sectors.cpp) is the same call
		//	xrCDB/ISpatial.cpp's spatial_updatesector() makes for every OTHER
		//	spatial owner in the tree (objects, sounds, R4's own lights) - this
		//	is that same lookup, not a bespoke one.
		m_smap_sector = static_cast<CSector_R5*>(RImplementation.detectSector(stored_position));
		m_smap_sector_gen = RImplementation.m_sectors_generation;
		m_smap_sector_dirty = false;
	}
	return m_smap_sector;
}

void CLight_R5::destroy(bool /*deffered*/)
{
	//	R4 defers this into the renderer's delete queue because a light can die
	//	while a shadow pass still references it. R5 has no pass holding one, so
	//	the deferral would only be a queue that never drains.
	set_active(false);
	xr_delete(this);
}

//	How far a visual may be and still get its high-detail element, and the
//	parallax depth-texel scale the cl_parallax binder feeds the shader. R4
//	recomputes it every frame in R_calculate.cpp from screen area and FOV
//	(ps_r2_df_parallax_range * g_fSCREEN / (1024*768)); R5 does the same in
//	Calculate() below. The 50.f initializer matches R4's pre-Calculate value. The
//	parallax binder references this, so it must be declared before the binder
//	block — R4 puts it before its own binders too.
static float r_dtex_range = 50.f;

//	R4's progressive-mesh LOD band (r__dsgraph_render.cpp's calcLOD). Declared
//	here, before first use in calcLOD below; defined and computed in Calculate()
//	alongside r_ssaLOD_A/B, the same forward-then-define split that pair
//	already uses in this file.
extern float r_ssaGLOD_start, r_ssaGLOD_end;

//////////////////////////////////////////////////////////////////////////
//	Constant set-ups ported from r4.cpp. Every one of these constants is
//	declared by shipped Anomaly shaders; without a binder a shader reading the
//	name reads whatever the previous draw left in the constant ring — the
//	visible defect from unset constants ranges from black geometry
//	(pos_decompression_params) to white water (water_intensity). The maths are
//	R4's, verbatim: even a plausible-looking rewrite that packs components
//	differently reconstructs positions that look almost right, the hardest
//	class of bug to find. Four binders read live game state (sun shafts, water
//	intensity, hemi/wet surfaces) the same way R4 does, through
//	g_pGamePersistent->Environment(). The DEV macro in dxRenderDeviceRender.h
//	maps to r5_resources(), which is R5's own CResourceManager created in
//	r5_stubs.cpp. cl_LOD (triLOD) drives R4's set_LOD curve from a genuine per-
//	draw signal: see the class below, CRender::set_LOD, and calcLOD just after
//	it. Every leaf draw in the main static walk (render_scene_flat), the
//	dynamic walk (add_Dynamic) and the three shadow walks (sun/rain/spot+point)
//	computes calcLOD(ssa, R) and calls CRender::set_LOD with it immediately
//	before Visual::Render(LOD) - the same pairing r__dsgraph_render.cpp makes
//	per item. m_AlphaRef still sets 0.0 (no alpha clipping) because R5 has no
//	StateManager.

static class cl_parallax : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		float h = ps_r2_df_parallax_h;
		RCache.set_c(C, h, -h / 2.f, 1.f / r_dtex_range, 1.f / r_dtex_range);
	}
} binder_parallax;

//	R5's per-draw LOD driver - R4's R_Backend_LOD.cpp (R_LOD) ported without
//	the separate RCache.LOD wrapper class R5 has no analogue for. R4 splits
//	registration from the per-draw write so the constant handle only needs
//	resolving once per shader: `R_LOD::set_LOD(R_constant* C)` (the binder's
//	setup callback, called from CBackend::set_Constants whenever the bound
//	shader's constant table changes) just stores the handle; `R_LOD::
//	set_LOD(float LOD)` (called once per draw item, r__dsgraph_render.cpp)
//	computes R4's curve and writes through the stored handle. This binder's
//	setup() plays the first role; CRender::set_LOD below plays the second - every
//	draw site calls it directly, bypassing the setup-on-table-change cache the
//	same way R4's split does.
static R_constant* g_r5_lod_constant = nullptr;

static class cl_LOD : public R_constant_setup
{
	virtual void setup(R_constant* C) { g_r5_lod_constant = C; }
} binder_LOD;

//	R4's screen-area-to-progressive-LOD curve, verbatim. `R` is unused in R4's
//	own body too (its signature keeps it for the call-site shape,
//	`calcLOD(item.ssa, V->vis.sphere.R)`) - kept here for the same call-site
//	parity.
static float calcLOD(float ssa, float R)
{
	return _sqrt(clampr((ssa - r_ssaGLOD_end) / (r_ssaGLOD_start - r_ssaGLOD_end), 0.f, 1.f));
}

//	StaticLodDivergence investigation (VK-vs-DX rs_stats STATIC verts/dip):
//	cheap population-census bucket for an admitted static draw's ssa, no
//	transcendental call (log2f et al) so it is safe in the per-draw hot loops
//	below - a fixed-iteration (<=7) loop of multiplies and compares instead.
//	Bucket 0 sits right at the discard edge; each higher bucket doubles the
//	screen-space area of the one below it, so bucket 7 is >=128x the discard
//	threshold (a big, close object). Shared by render_scene_flat's G-buffer
//	walk and render_scene_smap's sun-cascade static-caster loop - the two
//	independently-reimplemented static-admission paths that both feed
//	RCache.stat.r.s_static - so their two census lines use identical edges and
//	stay directly comparable to each other and, run to run, to themselves.
static u32 r5_ssa_bucket(float ssa, float ssaDiscard)
{
	if (ssaDiscard <= 0.f || ssa <= ssaDiscard)
		return 0;
	float edge = ssaDiscard;
	u32 b = 0;
	while (b < 7 && ssa >= edge * 2.f)
	{
		edge *= 2.f;
		++b;
	}
	return b;
}

//	Wanted-controller prerequisite (r5_vk_demand.h/.cpp): the two category
//	checks EVERY admitted-draw call site below can make from fields already in
//	scope - V->Type (a plain enum read, MT_SKELETON_GEOMDEF_PM/_ST are the
//	skeleton-child-mesh values a skinned model's own recursion lands on, per
//	add_Dynamic's own "Type5Visual" comment) and E->flags.isLandscape (the same
//	bitfield r5.cpp's own HQ/LQ terrain-element selector already reads). Not a
//	lookup, not a recompute of ssa/distance - one bitfield and one enum
//	comparison.
static inline u32 r5_vk_demand_flags_for(dxRender_Visual* V, ShaderElement* E)
{
	u32 f = 0;
	if (V && (V->Type == MT_SKELETON_GEOMDEF_PM || V->Type == MT_SKELETON_GEOMDEF_ST))
		f |= vkDemandSkeleton;
	if (E && E->flags.isLandscape)
		f |= vkDemandLandscape;
	return f;
}

//	3A-3 / 3A-4 console controls, defined and registered here (r5-only) rather
//	than in the shared xrRender_console.cpp, so the DX11 build never sees them.
//	  r__vk_walk_hier   1 (default) = R4's hierarchical per-sector-root static
//	                    walk (add_Static/add_Static_MultiFrustum port) for the
//	                    camera walk and the sun cascades; 0 = the legacy flat
//	                    Visuals[] scan, kept until the live parity check clears.
//	  r__vk_walk_verify N>0 = for the next N frames run BOTH walks and log the
//	                    symmetric difference of their admitted visual sets
//	                    (camera walk + all sun cascades). Verify frames draw with
//	                    the legacy walk. Decrements itself to 0.
//	  r__vk_mt_smap_cull 1 (default) = sun-cascade and local-light static
//	                    caster culls run on worker tasks; 0 = the same code runs
//	                    serially on the render thread (A/B switch).
//	  r__vk_point_face_cull 1 (default) = a face whose wedge bounding box lies
//	                    wholly outside the CURRENT frame's camera frustum
//	                    (Device.mFullTransform, no near plane) is not rendered
//	                    or accumulated; volumetric and HUD lights are never
//	                    culled. 0 = every face of a shadowed point light
//	                    renders (the -dxdebug probe still counts would-cull
//	                    faces). See CRender::point_face_camera_culled.
int r__vk_walk_hier = 1;
int r__vk_walk_verify = 0;
int r__vk_mt_smap_cull = 1;
int r__vk_point_face_cull = 1;
//	  r__vk_light_occq  4B-HWOCC-2, async per-light occlusion queries (CRender::
//	                    occq_*, CRenderTarget::phase_occq). 0 = off: no
//	                    query issued, no state touched, one branch per frame.
//	                    1 (default) = GATE (4B-HWOCC-3): issue + harvest + census, and a
//	                    shadowed spot light / point face whose stored state says
//	                    not visible skips its shadow render AND its accumulation
//	                    (CRender::light_occq_visible). Volumetric, HUD and
//	                    player-torch lights, lights with get_occq_mode() cleared,
//	                    never-queried lights and SVP/scope frames are never gated.
//	                    2 = measure only: issue + harvest + keep state + the
//	                    -dxdebug 'VK light occq:' census; nothing is gated, what
//	                    is rendered does not change.
//	  r__vk_light_occq_hysteresis  consecutive Hidden results (1..8, default 4)
//	                    before a face's stored verdict becomes not-visible.
int r__vk_light_occq = 1;
int r__vk_light_occq_hysteresis = 4;
//	  r__vk_light_occq_precise  1 (default) = queries begin with
//	                    VK_QUERY_CONTROL_PRECISE_BIT (exact sample counts);
//	                    clamped to 0 when the device lacks occlusionQueryPrecise.
//	                    0 = flags 0 (non-precise: ANY non-zero count means visible,
//	                    never threshold it). Live logs on the RX 6950 XT showed
//	                    multi-second episodes where every light face flipped to
//	                    Visible with raw counts of only 1-2 (driver boolean) at
//	                    +3 ms of point-light shadow cost; real counts (184-677)
//	                    only appeared with precise on or during level load.
//	                    Read at every vkCmdBeginQuery, so it toggles live.
int r__vk_light_occq_precise = 1;
//	  r__vk_occq_cmd_reset  S2.7a diagnostic A/B for the occlusion pool reset
//	                    (VK_HW::OccqResetSlot). 0 (default) = the original
//	                    behaviour: vkResetQueryPool on the host where the device
//	                    supports hostQueryReset. 1 = record vkCmdResetQueryPool
//	                    into the frame's command buffer instead (what a device
//	                    without hostQueryReset always does). Tests the hypothesis
//	                    that the false-visible flips come from the driver's host
//	                    reset path; a harvest line's `reset=host|cmd` says which a
//	                    use really took. No effect on devices without host reset.
//	                    Re-read at every slot reset, so it toggles live.
int r__vk_occq_cmd_reset = 0;
//	  r__vk_smap_dyn_apply  5A-1 (wave5a §2.3), shadow-caster dynamic draws only;
//	                    the scene walk is untouched. 0 = apply_object then
//	                    apply_lmaterial, as before. 1 (default) = ROS pump only
//	                    (CROS_impl::update_smooth), apply_lmaterial skipped - the
//	                    hemi/material outputs it writes are not read by any
//	                    shadow element shader. 2 = skip both: measurement
//	                    ceiling only, freezes ROS of shadow-only casters. Live
//	                    toggle, no restart.
int r__vk_smap_dyn_apply = 1;
//	5B: see the declaration comment in r5.h. Default 1 = grouped static shadow replay
//	(0 = the per-draw replay, 2 = grouped + 1-in-64 cross-check).
int r__vk_shadow_mdi = 1;
int r__vk_shadow_mdi_indirect = 1;

//	Defined with Calculate() further down (recomputed per frame); the walker
//	below reads them.
extern float r_ssaDISCARD;
extern float r_ssaLOD_A, r_ssaLOD_B;

namespace
{
	//	Diagnostic/A-B switches must not latch into user.ltx.
	class CCC_R5IntNoSave : public CCC_Integer
	{
	public:
		CCC_R5IntNoSave(LPCSTR N, int* V, int _min, int _max) : CCC_Integer(N, V, _min, _max) {}
		virtual void Save(IWriter*) {}
	};

	void r5_register_walk_cvars()
	{
		static bool registered = false;
		if (registered)
			return;
		registered = true;
		CMD4(CCC_R5IntNoSave, "r__vk_walk_hier", &r__vk_walk_hier, 0, 1);
		CMD4(CCC_R5IntNoSave, "r__vk_walk_verify", &r__vk_walk_verify, 0, 600);
		CMD4(CCC_R5IntNoSave, "r__vk_mt_smap_cull", &r__vk_mt_smap_cull, 0, 1);
		CMD4(CCC_R5IntNoSave, "r__vk_point_face_cull", &r__vk_point_face_cull, 0, 1);
		CMD4(CCC_R5IntNoSave, "r__vk_light_occq", &r__vk_light_occq, 0, 2);
		CMD4(CCC_R5IntNoSave, "r__vk_light_occq_hysteresis", &r__vk_light_occq_hysteresis, 1, 8);
		CMD4(CCC_R5IntNoSave, "r__vk_light_occq_precise", &r__vk_light_occq_precise, 0, 1);
		CMD4(CCC_R5IntNoSave, "r__vk_occq_cmd_reset", &r__vk_occq_cmd_reset, 0, 1);
		CMD4(CCC_R5IntNoSave, "r__vk_smap_dyn_apply", &r__vk_smap_dyn_apply, 0, 2);
		CMD4(CCC_R5IntNoSave, "r__vk_shadow_mdi", &r__vk_shadow_mdi, 0, 2);
		CMD4(CCC_R5IntNoSave, "r__vk_shadow_mdi_indirect", &r__vk_shadow_mdi_indirect, 0, 1);
		//	Developer override of the shader bus object masks (r5_bus_mask.h): 0 follows the shader
		//	bus, 1 off, 2 on with every dynamic object tagged, 3 also through the forward and hidden
		//	paths; _dbg narrows the particle mask (1 no depth test, 2 plain shader).
		CMD4(CCC_R5IntNoSave, "r__vk_bus_mask_dev", &r__vk_bus_mask_dev, 0, 3);
		CMD4(CCC_R5IntNoSave, "r__vk_bus_mask_dbg", &r__vk_bus_mask_dbg, 0, 2);
	}

	constexpr u32 R5_FULLY_MASK = u32(-1);

	//	R4's add_Static / add_Static_MultiFrustum / add_leaf_Static
	//	(r__dsgraph_build.cpp) over the dense walk tables (CRender::m_walk_*),
	//	producing the set of Visuals[] indices that survive the WALK tests
	//	(sector-root reach, per-node frustum with mask propagation, HOM in the
	//	camera walk only, MT_LOD child gate) - NOT the admission resolve (SSA
	//	discard, element select, bucket routing), which the caller keeps.
	//
	//	Shadow walks (is_smap) take hom == nullptr: CHOM::visible writes
	//	vis.hom_frame/hom_tested, so a shadow walk must never call it - and that
	//	same absence is what lets shadow walks run on worker threads. A shadow
	//	walk reads the shared visuals strictly read-only: dedup lives in the
	//	per-walk R5_WalkScratch stamp table, never in V->vis.marker.
	//
	//	Eligibility is exactly the flat loops' per-leaf rule: a camera-walk leaf
	//	is any non-null Visuals[] entry (the admission loop rejects a missing
	//	shader); a shadow-walk leaf is what m_sun_castable admits - a shader and
	//	no eNoShadow flag, MT_HIERRARHY/MT_LOD never a leaf. eNoShadow is tested
	//	on LEAVES only, where R4 also prunes whole nodes carrying it: the flat
	//	sun path never did, and the walk must neither gain nor lose a caster
	//	against it.
	//
	//	Single-frustum sectors go through the multi-frustum body with n == 1:
	//	R4's add_Static (planes narrowed in place) and add_Static_MultiFrustum
	//	(per-frustum masks) admit identically for n == 1, so one body carries
	//	both and cannot drift.
	struct R5StaticWalk
	{
		const xr_vector<dxRender_Visual*>& visuals;
		const xr_vector<u32>& child_begin;
		const xr_vector<u32>& children;
		R5_WalkScratch& scratch;
		xr_vector<u32>& out;
		const bool is_smap;
		CHOM* hom; // camera walk only
		Fvector cam;
		u32 hom_tests = 0, hom_rasters = 0, hom_culled = 0, nodes = 0;

		bool hom_visible(dxRender_Visual* V)
		{
			++hom_tests;
			if (Device.dwFrame >= V->vis.hom_frame)
				++hom_rasters;
			if (hom->visible(V->vis))
				return true;
			++hom_culled;
			return false;
		}

		void leaf(u32 vi, dxRender_Visual* V)
		{
			//	Test BEFORE insert: a leaf rejected here (or pruned upstream)
			//	must stay admissible through another sector's frustum.
			if (scratch.seen(vi))
				return;
			if (is_smap && (!V->shader || V->flags.test(IRenderVisualFlags::eNoShadow)))
				return;
			scratch.mark(vi);
			out.push_back(vi);
		}

		void add_children_leafs(u32 vi)
		{
			for (u32 k = child_begin[vi], e = child_begin[vi + 1]; k < e; ++k)
				add_leaf(children[k]);
		}

		//	R4's MT_LOD arm. The camera walk records the LOD parent (the
		//	admission loop owns the billboard-vs-discard-vs-skip decision, the
		//	same arm the flat loop already runs) and descends only when
		//	ssa > r_ssaLOD_B; a shadow walk never records a billboard and always
		//	descends (R4's `|| i_mask[fl_shmap]`), so a caster never vanishes with
		//	its billboard. Descent carries no frustum test, so a LOD reached
		//	twice (two sectors) need only be processed once.
		void lod(u32 vi, dxRender_Visual* V)
		{
			if (scratch.seen(vi))
				return;
			scratch.mark(vi);
			if (is_smap)
			{
				add_children_leafs(vi);
				return;
			}
			FLOD* pV = static_cast<FLOD*>(V);
			const float dsq = cam.distance_to_sqr(pV->vis.sphere.P);
			const float ssa = (pV->vis.sphere.R * pV->vis.sphere.R / (dsq + EPS)) * pV->lod_factor;
			out.push_back(vi);
			if (ssa < r_ssaLOD_A && ssa < r_ssaDISCARD)
				return; // R4: below the discard the whole LOD group is dropped
			if (ssa > r_ssaLOD_B)
				add_children_leafs(vi);
		}

		//	add_leaf_Static: node already known inside the frustum(s), no
		//	frustum test; the camera walk keeps its HOM test.
		void add_leaf(u32 vi)
		{
			dxRender_Visual* V = visuals[vi];
			if (hom && !hom_visible(V))
				return;
			switch (V->Type)
			{
			case MT_HIERRARHY:
				add_children_leafs(vi);
				break;
			case MT_LOD:
				lod(vi, V);
				break;
			default:
				leaf(vi, V);
				break;
			}
		}

		void tree(u32 vi, const CFrustum* frs, const u32* masks, u32 n)
		{
			++nodes;
			dxRender_Visual* V = visuals[vi];
			//	Stack buffer for the per-frustum child masks; the heap fallback
			//	exists only for a sector entered through more than 16 portals.
			u32 child_buf[16];
			xr_vector<u32> child_big;
			u32* cm = child_buf;
			if (n > 16)
			{
				child_big.resize(n);
				cm = child_big.data();
			}
			bool any = false, fully = false;
			for (u32 i = 0; i < n; ++i)
			{
				cm[i] = 0;
				u32 pm = masks[i];
				if (!pm)
					continue;
				if (R5_FULLY_MASK == pm)
				{
					any = fully = true;
					cm[i] = R5_FULLY_MASK;
					continue;
				}
				//	testSAABB takes the centre by non-const reference: test a
				//	stack copy, never the shared visual's own field.
				Fvector c = V->vis.sphere.P;
				const EFC_Visible r = frs[i].testSAABB(c, V->vis.sphere.R, V->vis.box.data(), pm);
				if (fcvNone == r)
					continue;
				any = true;
				if (fcvFully == r)
				{
					fully = true;
					cm[i] = R5_FULLY_MASK;
				}
				else
					cm[i] = pm;
			}
			if (!any)
				return;
			//	Camera walk only: prunes the whole occluded subtree. Never in a
			//	shadow walk - CHOM::visible mutates vis.hom_frame/hom_tested.
			if (hom && !hom_visible(V))
				return;
			switch (V->Type)
			{
			case MT_HIERRARHY:
				if (fully)
					add_children_leafs(vi);
				else
					for (u32 k = child_begin[vi], e = child_begin[vi + 1]; k < e; ++k)
						tree(children[k], frs, cm, n);
				break;
			case MT_LOD:
				lod(vi, V);
				break;
			default:
				leaf(vi, V);
				break;
			}
		}

		//	One pass over every reached sector's root, R4's
		//	r_dsgraph_capture_static.
		void run(const R5_SectorFrustums& sf, const xr_vector<u32>& sector_root)
		{
			for (u32 sid : sf.reached_ids)
			{
				const u32 root = sector_root[sid];
				if (R5_NO_VISUAL == root)
					continue;
				const xr_vector<CFrustum>& frs = sf.by_sector[sid];
				const u32 n = u32(frs.size());
				u32 buf[16];
				xr_vector<u32> big;
				u32* masks = buf;
				if (n > 16)
				{
					big.resize(n);
					masks = big.data();
				}
				for (u32 i = 0; i < n; ++i)
					masks[i] = frs[i].getMask();
				tree(root, frs.data(), masks, n);
			}
		}
	};

	//	Symmetric difference of two ascending index lists: counts and the first
	//	few ids unique to each side.
	void r5_diff_sorted(const xr_vector<u32>& a, const xr_vector<u32>& b, u32& only_a, u32& only_b,
	                    u32* sample_a, u32* sample_b, u32 sample_cap)
	{
		only_a = only_b = 0;
		size_t i = 0, j = 0;
		while (i < a.size() || j < b.size())
		{
			if (j >= b.size() || (i < a.size() && a[i] < b[j]))
			{
				if (only_a < sample_cap)
					sample_a[only_a] = a[i];
				++only_a;
				++i;
			}
			else if (i >= a.size() || b[j] < a[i])
			{
				if (only_b < sample_cap)
					sample_b[only_b] = b[j];
				++only_b;
				++j;
			}
			else
			{
				++i;
				++j;
			}
		}
	}

	//	3A-3 parity self-check report (render thread, after any join): one
	//	summary line per walk, escalated to a warning when the two sets differ.
	//	`n_chosen`/`n_alt` are the driving walk's and the other walk's set sizes.
	void r5_walk_verify_log(const char* what, u32 idx, bool hier_drives, size_t n_chosen, size_t n_alt,
	                        u32 only_hier, u32 only_legacy, const u32* sample_hier, const u32* sample_legacy,
	                        const xr_vector<dxRender_Visual*>& visuals)
	{
		const size_t n_hier = hier_drives ? n_chosen : n_alt;
		const size_t n_legacy = hier_drives ? n_alt : n_chosen;
		char sh[192] = {}, sl[192] = {};
		auto fmt = [&](char* buf, size_t cap, const u32* ids, u32 total)
		{
			size_t off = 0;
			for (u32 k = 0; k < total && k < 8 && off + 24 < cap; ++k)
			{
				const dxRender_Visual* V = visuals[ids[k]];
				//	xr_sprintf returns -1 on truncation; adding that to the
				//	unsigned offset would wrap it and the next write would land
				//	far outside buf (no /GS here). Stop on anything but a clean fit.
				const int n = xr_sprintf(buf + off, cap - off, "%s%u(t%u)", k ? " " : "", ids[k], V ? u32(V->Type) : 0u);
				if (n <= 0 || size_t(n) >= cap - off)
					break;
				off += size_t(n);
			}
		};
		fmt(sh, sizeof(sh), sample_hier, only_hier);
		fmt(sl, sizeof(sl), sample_legacy, only_legacy);
		const bool diff = only_hier || only_legacy;
		VkLog(ELogCategory::Gap, diff ? ELogSeverity::Warning : ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		      "VK walk verify %s %u: hier %u legacy %u | only-hier %u [%s] only-legacy %u [%s] | %s",
		      what, idx, u32(n_hier), u32(n_legacy), only_hier, sh, only_legacy, sl,
		      diff ? "MISMATCH" : "parity");
	}

	//	3A-3d: explain every `VK walk verify` mismatch. Everything below runs on
	//	verify frames with RenderDebug::Enabled() only (the callers gate it), never alters a
	//	walk's behaviour, and re-tests each differing visual against the OTHER
	//	walk's predicates:
	//	  - R5HierExplain is a second, instrumented copy of R5StaticWalk's
	//	    traversal (same masks, same HOM calls in the same order, same LOD
	//	    gate). Instead of an admitted list it records, per Visuals[] index,
	//	    why the hierarchical walk did NOT admit it: the pruning node and the
	//	    predicate that pruned it. The caller cross-checks it against the real
	//	    walk's set (explain_mismatch in the summary), so drift between the two
	//	    copies shows up in the log instead of silently skewing a verdict.
	//	  - r5_legacy_reject_reason re-runs the flat walks' per-visual predicates
	//	    for an id the legacy walk dropped.
	//	Reasons are listed per predicate, in the order the walk applies them.
	enum R5WhyReason : u32
	{
		//	legacy walk rejected (ids only the hierarchical walk admitted)
		WR_NO_SECTOR,
		WR_UNREACHED,
		WR_FRUSTUM_FAIL,
		WR_SUN_GATE,
		WR_LOD_CHILD_GATE,
		WR_LEGACY_HOM,
		//	hierarchical walk rejected (ids only the legacy walk admitted)
		WR_SECTOR_ROOT_NOT_REACHED,
		WR_NODE_FRUSTUM_FAIL,
		WR_HOM_FAIL,
		WR_SSA_DISCARD,
		WR_LOD_SSA_GATE,
		WR_NOT_IN_CHILD_TREE,
		WR_SHADOW_LEAF_GATE,
		WR_OTHER,
		WR_COUNT
	};
	constexpr const char* const R5_WHY_NAMES[WR_COUNT] = {
		"no_sector", "unreached", "frustum_fail", "sun_gate", "lod_child_gate", "HOM_fail",
		"sector_root_not_reached", "node_frustum_fail", "HOM_fail", "ssa_discard", "lod_ssa_gate",
		"not_in_child_tree", "shadow_leaf_gate", "other"};

	enum R5WhyKind : u32
	{
		RK_CAM_ONLY_HIER,
		RK_CAM_ONLY_LEGACY,
		RK_SUN_ONLY_HIER,
		RK_SUN_ONLY_LEGACY,
		RK_COUNT
	};
	constexpr const char* const R5_WHY_KIND_NAMES[RK_COUNT] = {"camera only-hier", "camera only-legacy",
	                                                           "sun only-hier", "sun only-legacy"};

	struct R5WhyHist
	{
		u32 total = 0;
		u32 reason[WR_COUNT] = {};
		u32 type_count[4] = {}; // t0 NORMAL, t6 LOD, t7 TREE_ST, anything else

		void add(R5WhyReason r, const dxRender_Visual* V)
		{
			++total;
			++reason[r];
			const u32 t = V ? u32(V->Type) : 0u;
			++type_count[MT_NORMAL == t ? 0 : (MT_LOD == t ? 1 : (MT_TREE_ST == t ? 2 : 3))];
		}
	};

	//	One r__vk_walk_verify window. `frame` is the 0-based index of the verify
	//	frame inside it (the per-id `why` lines print for the first 4 only); the
	//	histograms accumulate every diff of every verify frame and print once, on
	//	the frame r__vk_walk_verify reaches 0. Render thread only.
	struct R5WhyWindow
	{
		bool open = false;
		u32 frame = 0;
		R5WhyHist hist[RK_COUNT];
		u32 explain_walks[2] = {}, explain_mismatch[2] = {}; // [0] camera, [1] sun
	};
	R5WhyWindow g_r5_why;

	void r5_walk_why_arm(bool armed)
	{
		if (!armed)
		{
			g_r5_why.open = false;
			return;
		}
		if (!g_r5_why.open)
		{
			g_r5_why = R5WhyWindow{};
			g_r5_why.open = true;
			return;
		}
		++g_r5_why.frame;
	}

	//	Per-visual result of R5HierExplain. why[vi]: 0 = never reached by the
	//	recursion (not in any sector's child tree), 1 = admitted,
	//	2 + R5WhyReason = pruned; blame[vi] = the node that pruned it (itself for
	//	a node-level prune); adm_sector[vi] = the sector whose recursion admitted it.
	struct R5HierWhy
	{
		static constexpr u8 W_UNSET = 0, W_OK = 1, W_BASE = 2;
		xr_vector<u8> why;
		xr_vector<u32> blame;
		xr_vector<u32> adm_sector;
	};

	struct R5HierExplain
	{
		const xr_vector<dxRender_Visual*>& visuals;
		const xr_vector<u32>& child_begin;
		const xr_vector<u32>& children;
		R5HierWhy& res;
		const bool is_smap;
		CHOM* hom; // camera walk only
		Fvector cam;
		u32 cur_sector = R5_NO_VISUAL;

		R5HierExplain(const xr_vector<dxRender_Visual*>& v, const xr_vector<u32>& cb, const xr_vector<u32>& ch,
		              R5HierWhy& r, bool smap, CHOM* h, const Fvector& c)
			: visuals(v), child_begin(cb), children(ch), res(r), is_smap(smap), hom(h), cam(c)
		{
			res.why.assign(visuals.size(), u8(R5HierWhy::W_UNSET));
			res.blame.assign(visuals.size(), R5_NO_VISUAL);
			res.adm_sector.assign(visuals.size(), R5_NO_VISUAL);
		}

		//	vi and every not-yet-classified descendant get reason r, blamed on `by`.
		void prune(u32 vi, R5WhyReason r, u32 by)
		{
			if (res.why[vi] != R5HierWhy::W_UNSET)
				return;
			res.why[vi] = u8(R5HierWhy::W_BASE + r);
			res.blame[vi] = by;
			for (u32 k = child_begin[vi], e = child_begin[vi + 1]; k < e; ++k)
				prune(children[k], r, by);
		}

		void prune_children(u32 vi, R5WhyReason r)
		{
			for (u32 k = child_begin[vi], e = child_begin[vi + 1]; k < e; ++k)
				prune(children[k], r, vi);
		}

		void admit(u32 vi)
		{
			res.why[vi] = R5HierWhy::W_OK;
			res.adm_sector[vi] = cur_sector;
		}

		void leaf(u32 vi, dxRender_Visual* V)
		{
			if (res.why[vi] == R5HierWhy::W_OK)
				return;
			if (is_smap && (!V->shader || V->flags.test(IRenderVisualFlags::eNoShadow)))
			{
				if (res.why[vi] == R5HierWhy::W_UNSET)
				{
					res.why[vi] = u8(R5HierWhy::W_BASE + WR_SHADOW_LEAF_GATE);
					res.blame[vi] = vi;
				}
				return;
			}
			admit(vi);
		}

		void add_children_leafs(u32 vi)
		{
			for (u32 k = child_begin[vi], e = child_begin[vi + 1]; k < e; ++k)
				add_leaf(children[k]);
		}

		void lod(u32 vi, dxRender_Visual* V)
		{
			if (res.why[vi] == R5HierWhy::W_OK)
				return;
			admit(vi);
			if (is_smap)
			{
				add_children_leafs(vi);
				return;
			}
			FLOD* pV = static_cast<FLOD*>(V);
			const float dsq = cam.distance_to_sqr(pV->vis.sphere.P);
			const float ssa = (pV->vis.sphere.R * pV->vis.sphere.R / (dsq + EPS)) * pV->lod_factor;
			if (ssa < r_ssaLOD_A && ssa < r_ssaDISCARD)
			{
				prune_children(vi, WR_SSA_DISCARD);
				return;
			}
			if (ssa > r_ssaLOD_B)
				add_children_leafs(vi);
			else
				prune_children(vi, WR_LOD_SSA_GATE);
		}

		void add_leaf(u32 vi)
		{
			dxRender_Visual* V = visuals[vi];
			if (hom && !hom->visible(V->vis))
			{
				prune(vi, WR_HOM_FAIL, vi);
				return;
			}
			switch (V->Type)
			{
			case MT_HIERRARHY:
				add_children_leafs(vi);
				break;
			case MT_LOD:
				lod(vi, V);
				break;
			default:
				leaf(vi, V);
				break;
			}
		}

		void tree(u32 vi, const CFrustum* frs, const u32* masks, u32 n)
		{
			dxRender_Visual* V = visuals[vi];
			u32 child_buf[16];
			xr_vector<u32> child_big;
			u32* cm = child_buf;
			if (n > 16)
			{
				child_big.resize(n);
				cm = child_big.data();
			}
			bool any = false, fully = false;
			for (u32 i = 0; i < n; ++i)
			{
				cm[i] = 0;
				u32 pm = masks[i];
				if (!pm)
					continue;
				if (R5_FULLY_MASK == pm)
				{
					any = fully = true;
					cm[i] = R5_FULLY_MASK;
					continue;
				}
				Fvector c = V->vis.sphere.P;
				const EFC_Visible r = frs[i].testSAABB(c, V->vis.sphere.R, V->vis.box.data(), pm);
				if (fcvNone == r)
					continue;
				any = true;
				if (fcvFully == r)
				{
					fully = true;
					cm[i] = R5_FULLY_MASK;
				}
				else
					cm[i] = pm;
			}
			if (!any)
			{
				prune(vi, WR_NODE_FRUSTUM_FAIL, vi);
				return;
			}
			if (hom && !hom->visible(V->vis))
			{
				prune(vi, WR_HOM_FAIL, vi);
				return;
			}
			switch (V->Type)
			{
			case MT_HIERRARHY:
				if (fully)
					add_children_leafs(vi);
				else
					for (u32 k = child_begin[vi], e = child_begin[vi + 1]; k < e; ++k)
						tree(children[k], frs, cm, n);
				break;
			case MT_LOD:
				lod(vi, V);
				break;
			default:
				leaf(vi, V);
				break;
			}
		}

		void run(const R5_SectorFrustums& sf, const xr_vector<u32>& sector_root)
		{
			for (u32 sid : sf.reached_ids)
			{
				const u32 root = sector_root[sid];
				if (R5_NO_VISUAL == root)
					continue;
				cur_sector = sid;
				const xr_vector<CFrustum>& frs = sf.by_sector[sid];
				const u32 n = u32(frs.size());
				u32 buf[16];
				xr_vector<u32> big;
				u32* masks = buf;
				if (n > 16)
				{
					big.resize(n);
					masks = big.data();
				}
				for (u32 i = 0; i < n; ++i)
					masks[i] = frs[i].getMask();
				tree(root, frs.data(), masks, n);
			}
			//	Unreached sectors last, so anything a reached sector admitted keeps
			//	its verdict; only the leftovers read "sector root not reached".
			for (u32 sid = 0; sid < u32(sector_root.size()); ++sid)
				if (!sf.is_reached(sid) && R5_NO_VISUAL != sector_root[sid])
					prune(sector_root[sid], WR_SECTOR_ROOT_NOT_REACHED, sector_root[sid]);
		}

		//	Self-check against the real walk: how many ids of `real` (ascending
		//	Visuals[] indices) this copy did not admit, plus the difference in
		//	admitted leaf counts. 0 = the two copies agree.
		u32 mismatch_vs(const xr_vector<u32>& real) const
		{
			u32 bad = 0;
			for (u32 vi : real)
				if (res.why[vi] != R5HierWhy::W_OK)
					++bad;
			u32 n_ok = 0;
			for (u32 vi = 0; vi < u32(visuals.size()); ++vi)
			{
				const dxRender_Visual* V = visuals[vi];
				if (res.why[vi] != R5HierWhy::W_OK || !V || MT_HIERRARHY == V->Type || (is_smap && MT_LOD == V->Type))
					continue;
				++n_ok;
			}
			return bad + (n_ok > real.size() ? n_ok - u32(real.size()) : u32(real.size()) - n_ok);
		}
	};

	//	Inputs of the legacy flat walks' per-visual predicates.
	struct R5LegacyCtx
	{
		const xr_vector<dxRender_Visual*>& visuals;
		const xr_vector<CSector_R5*>& sector_owner;
		const xr_vector<FLOD*>& lod_owner;
		const xr_unordered_map<FLOD*, FLOD*>& lod_parent_of;
		const R5_SectorFrustums& sf;
		bool is_smap;
		Fvector cam;
	};

	//	Re-runs the legacy walk's predicates, in its own order, for an id it
	//	dropped. Camera walk: LOD-ancestor gate, owner, owner reached, owner's
	//	frustums, HOM. HOM is read back from the visual's cache, which the legacy
	//	walk (the last HOM user this frame) left behind: a fresh hidden verdict
	//	is stamped hom_frame == dwFrame + 1 with hom_tested == dwFrame.
	R5WhyReason r5_legacy_reject_reason(const R5LegacyCtx& c, u32 vi)
	{
		dxRender_Visual* V = c.visuals[vi];
		if (c.is_smap)
		{
			if (MT_HIERRARHY == V->Type || MT_LOD == V->Type || !V->shader ||
			    V->flags.test(IRenderVisualFlags::eNoShadow))
				return WR_SUN_GATE;
		}
		else if (FLOD* lod_owner = (vi < c.lod_owner.size()) ? c.lod_owner[vi] : nullptr)
		{
			for (FLOD* cur = lod_owner; cur;)
			{
				const float dsq = c.cam.distance_to_sqr(cur->vis.sphere.P);
				const float cssa = (cur->vis.sphere.R * cur->vis.sphere.R / (dsq + EPS)) * cur->lod_factor;
				if (cssa <= r_ssaLOD_B)
					return WR_LOD_CHILD_GATE;
				auto it = c.lod_parent_of.find(cur);
				cur = (it != c.lod_parent_of.end()) ? it->second : nullptr;
			}
		}
		CSector_R5* owner = (vi < c.sector_owner.size()) ? c.sector_owner[vi] : nullptr;
		if (!owner)
			return WR_NO_SECTOR;
		const xr_vector<CFrustum>* reached = c.sf.frustums_of(owner);
		if (!reached)
			return WR_UNREACHED;
		bool admitted = false;
		for (const CFrustum& fr : *reached)
		{
			u32 mask = fr.getMask();
			Fvector centre = V->vis.sphere.P;
			if (fcvNone != fr.testSAABB(centre, V->vis.sphere.R, V->vis.box.data(), mask))
			{
				admitted = true;
				break;
			}
		}
		if (!admitted)
			return WR_FRUSTUM_FAIL;
		if (!c.is_smap && V->vis.hom_tested == Device.dwFrame && V->vis.hom_frame == Device.dwFrame + 1)
			return WR_LEGACY_HOM;
		return WR_OTHER;
	}

	//	Classifies every id of the symmetric difference of two ascending sets
	//	into the window histograms, and prints a per-id `why` line for the
	//	first 4 verify frames, at most 12 ids per list.
	void r5_walk_why_report(const char* what, u32 idx, bool camera, const xr_vector<u32>& hier_set,
	                        const xr_vector<u32>& legacy_set, const R5HierWhy& hw, const R5LegacyCtx& lc)
	{
		const xr_vector<dxRender_Visual*>& visuals = lc.visuals;
		const bool print = g_r5_why.frame < 4;
		u32 printed_hier = 0, printed_legacy = 0;
		auto one = [&](u32 vi, bool in_hier)
		{
			dxRender_Visual* V = visuals[vi];
			R5WhyReason r;
			if (in_hier)
				r = r5_legacy_reject_reason(lc, vi);
			else
			{
				const u8 w = hw.why[vi];
				if (R5HierWhy::W_UNSET == w)
					r = WR_NOT_IN_CHILD_TREE;
				else if (R5HierWhy::W_OK == w)
					r = WR_OTHER;
				else
					r = R5WhyReason(w - R5HierWhy::W_BASE);
			}
			const R5WhyKind kind = camera ? (in_hier ? RK_CAM_ONLY_HIER : RK_CAM_ONLY_LEGACY)
			                              : (in_hier ? RK_SUN_ONLY_HIER : RK_SUN_ONLY_LEGACY);
			g_r5_why.hist[kind].add(r, V);
			u32& printed = in_hier ? printed_hier : printed_legacy;
			if (!print || printed >= 12)
				return;
			++printed;
			char own[16];
			const CSector_R5* o = (vi < lc.sector_owner.size()) ? lc.sector_owner[vi] : nullptr;
			if (o)
				xr_sprintf(own, sizeof(own), "%u", o->id);
			else
				xr_strcpy(own, sizeof(own), "none");
			const char* sh = V->getDebugShader();
			if (!sh || !*sh)
				sh = "-";
			char extra[96];
			if (in_hier)
			{
				const bool lod_child = vi < lc.lod_owner.size() && lc.lod_owner[vi];
				const u32 via = hw.adm_sector[vi];
				xr_sprintf(extra, sizeof(extra), "hier_sector=%d lod_child=%d", R5_NO_VISUAL == via ? -1 : int(via),
				           int(lod_child));
			}
			else
			{
				const u32 by = hw.blame[vi];
				const dxRender_Visual* B = (R5_NO_VISUAL != by) ? visuals[by] : nullptr;
				if (camera)
				{
					//	The leaf's own HOM verdict as the legacy walk saw it: a leaf
					//	the legacy walk did not raster this frame rode its cached
					//	"visible" from an earlier frame.
					const bool fresh = V->vis.hom_tested == Device.dwFrame;
					xr_sprintf(extra, sizeof(extra), "blame=%d(t%u) leaf_hom=%s",
					           R5_NO_VISUAL == by ? -1 : int(by), B ? u32(B->Type) : 0u, fresh ? "fresh" : "cached");
				}
				else
					xr_sprintf(extra, sizeof(extra), "blame=%d(t%u)", R5_NO_VISUAL == by ? -1 : int(by),
					           B ? u32(B->Type) : 0u);
			}
			VkLog(ELogCategory::Gap, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			      "VK walk verify why %s %u: vi=%u type=%u shader=%s owner_sector=%s in_list=%s other_walk_reason=%s %s",
			      what, idx, vi, u32(V->Type), sh, own, in_hier ? "hier" : "legacy", R5_WHY_NAMES[r], extra);
		};
		size_t i = 0, j = 0;
		while (i < hier_set.size() || j < legacy_set.size())
		{
			if (j >= legacy_set.size() || (i < hier_set.size() && hier_set[i] < legacy_set[j]))
				one(hier_set[i++], true);
			else if (i >= hier_set.size() || legacy_set[j] < hier_set[i])
				one(legacy_set[j++], false);
			else
			{
				++i;
				++j;
			}
		}
	}

	//	Window histogram, one line per kind, printed on the last verify frame.
	//	`extra` is appended verbatim (the camera walk's flora counters).
	void r5_walk_why_summary(bool camera, const char* extra)
	{
		const u32 cam_i = camera ? 0u : 1u;
		for (u32 side = 0; side < 2; ++side)
		{
			const R5WhyKind kind = R5WhyKind((camera ? u32(RK_CAM_ONLY_HIER) : u32(RK_SUN_ONLY_HIER)) + side);
			const R5WhyHist& h = g_r5_why.hist[kind];
			char reasons[512] = {};
			size_t off = 0;
			for (u32 r = 0; r < WR_COUNT; ++r)
				if (h.reason[r] && off + 40 < sizeof(reasons))
				{
					//	-1 on truncation must not wrap the unsigned offset.
					const int n = xr_sprintf(reasons + off, sizeof(reasons) - off, "%s%s=%u", off ? " " : "",
					                         R5_WHY_NAMES[r], h.reason[r]);
					if (n > 0 && size_t(n) < sizeof(reasons) - off)
						off += size_t(n);
				}
			VkLog(ELogCategory::Gap, h.total ? ELogSeverity::Warning : ELogSeverity::Info,
			      EVkLogVisibility::DedicatedOnly,
			      "VK walk verify summary %s: frames %u diffs %u | reasons [%s] | types t0=%u t6=%u t7=%u other=%u | "
			      "explain_walks %u explain_mismatch %u%s%s",
			      R5_WHY_KIND_NAMES[kind], g_r5_why.frame + 1, h.total, reasons, h.type_count[0], h.type_count[1],
			      h.type_count[2], h.type_count[3], g_r5_why.explain_walks[cam_i], g_r5_why.explain_mismatch[cam_i],
			      extra && *extra ? " | " : "", extra ? extra : "");
		}
	}
}

//	W5-D3 cross-agent contract: the ticks CRender::Render spends in
//	r5_vk_demand_touch_details inside the R5P_details bracket, and the number
//	of calls, accumulated under RenderDebug::Enabled() only. Defined in
//	xrRenderVK/vkDetailManager_VS.cpp, which converts them to milliseconds and
//	prints/resets them on its 'VK details split:' window line.
extern u64 g_vk_details_touch_ticks;
extern u64 g_vk_details_touch_calls;

//	CDetailManager (grass/details) draws through its own hw_Render_dump batches
//	in vkDetailManager_VS.cpp, never through an r5.cpp `->Render(` site, so it
//	had zero demand coverage - the only category in this renderer that could
//	genuinely coast to "no demand signal at all" (vkResidency.cpp's
//	r5_vk_residency_auto_wanted) while its textures are visibly on screen.
//	vkDetailManager_VS.cpp is out of this port's edit scope, so this walks the
//	SAME public data hw_Render reads (CDetailManager::objects/m_visibles,
//	DetailManager.h) from r5.cpp instead of instrumenting the draw call itself
//	- the demand helper (r5_vk_demand.cpp) stays a pure pass-stamper with no
//	CDetailManager coupling. var_id/lod_id mapping verified against
//	vkDetailManager_VS.cpp's own hw_Render (the three hw_Render_dump call
//	sites): wave0 is m_visibles[1]->E[0], wave1 is m_visibles[2]->E[0], still
//	is m_visibles[0]->E[1] - NOT array order, the actual (var_id, lod_id)
//	arguments each dump call passes. ssa formula matches every other call
//	site's `sphere.R^2 / distSQ` shape: SlotItem::distance is already squared
//	(DetailManager.cpp, `Item.distance = dist_sq`), and the per-instance
//	effective radius is the model's bv_sphere.R scaled by the instance's own
//	SlotItem::scale (DetailManager.h's own SlotItem comment: "scale" per
//	bush/instance).
static void r5_vk_demand_touch_details(CDetailManager* Details)
{
	//	Same predicates CDetailManager::Render() itself gates on
	//	(DetailManager.cpp) - if Render() just early-returned, m_visibles is
	//	either empty (dtSlots never loaded) or a stale snapshot from the last
	//	frame grass actually rendered (rsDetails off): either way, stamping it
	//	here would be phantom demand for something not actually on screen this
	//	frame, so this mirrors the same gate rather than trusting Render()'s
	//	early-return alone.
	if (!RImplementation.has_details() || !psDeviceFlags.is(rsDetails))
		return;

	auto touch_list = [](CDetailManager* D, u32 var_id, u32 lod_id)
	{
		CDetailManager::vis_list& list = D->m_visibles[var_id];
		const size_t n = _min(D->objects.size(), list.size());
		for (size_t O = 0; O < n; ++O)
		{
			CDetail* Object = D->objects[O];
			if (!Object || !Object->shader)
				continue;
			xr_vector<CDetailManager::SlotItemVec*>& vis = list[O];
			if (vis.empty())
				continue;

			float max_ssa = 0.f;
			for (CDetailManager::SlotItemVec* items : vis)
			{
				if (!items)
					continue;
				for (CDetailManager::SlotItem* item : *items)
				{
					if (!item || item->distance <= 0.f)
						continue;
					const float r = Object->bv_sphere.R * item->scale;
					const float ssa = (r * r) / item->distance;
					if (ssa > max_ssa)
						max_ssa = ssa;
				}
			}
			if (max_ssa <= 0.f)
				continue;

			ShaderElement* E = Object->shader->E[lod_id]._get();
			if (!E)
				continue;
			for (u32 iPass = 0; iPass < E->passes.size(); ++iPass)
				r5_vk_demand_touch_pass(E->passes[iPass]._get(), max_ssa, 0, EVkDemandPath::Details);
		}
	};

	touch_list(Details, 1, 0); // wave0 -> E[0]
	touch_list(Details, 2, 0); // wave1 -> E[0]
	touch_list(Details, 0, 1); // still -> E[1]
}

//	R4's R_LOD::set_LOD(float), ported (R_Backend_LOD.cpp verbatim curve).
//	Every walk that draws a leaf visual calls this immediately before
//	Visual::Render(LOD) with the SAME LOD value, so the shader constant and
//	the geometry slide window this drives (FProgressive::Render) never
//	disagree about which detail level is on screen this draw.
void CRender::set_LOD(float LOD)
{
	if (!g_r5_lod_constant)
		return;
	float factor = clampr<float>(ceil(LOD * LOD * LOD * LOD * LOD * 8.0f), 1, 7);
	RCache.set_c(g_r5_lod_constant, factor);
}

static class cl_pos_decompress_params : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		float VertTan = -1.0f * tanf(deg2rad(Device.fFOV / 2.0f));
		float HorzTan = - VertTan / Device.fASPECT;

		RCache.set_c(C, HorzTan, VertTan, (2.0f * HorzTan) / (float)Device.dwWidth,
		             (2.0f * VertTan) / (float)Device.dwHeight);
	}
} binder_pos_decompress_params;

static class cl_pos_decompress_params2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, (float)Device.dwWidth, (float)Device.dwHeight, 1.0f / (float)Device.dwWidth,
		             1.0f / (float)Device.dwHeight);
	}
} binder_pos_decompress_params2;

static class cl_water_intensity : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue = E.m_fWaterIntensity;
		RCache.set_c(C, fValue, fValue, fValue, 0);
	}
} binder_water_intensity;

static class cl_sun_shafts_intensity : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue = E.m_fSunShaftsIntensity;
		RCache.set_c(C, fValue, fValue, fValue, 0);
	}
} binder_sun_shafts_intensity;

static class cl_alpha_ref : public R_constant_setup
{
	//	R4 uploads the active pass's alpha-reference token, normalized by 255,
	//	through dx10StateManager.cpp: SetAlphaRef/BindAlphaRef both push
	//	(float)m_uiAlphaRef / 255.0f whenever the applied state's
	//	D3DRS_ALPHAREF changes or a new constant table binds it. R5's shared
	//	state decoder already records the same token: tss_def.cpp's
	//	D3DRS_ALPHAREF case fills vkState::alpha_ref from the blender recorder,
	//	and set_States seeds CBackend::alpha_ref from it on every applied state
	//	- so RCache.get_AlphaRef() is already the live, per-pass value R4's
	//	m_uiAlphaRef would be. This binder previously ignored it and always
	//	uploaded 0.0f (clip(res - 0) never discards), so shaders clipping
	//	against m_AlphaRef passed every low-alpha texel R4 would have
	//	discarded.
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, float(RCache.get_AlphaRef()) / 255.0f);
	}
} binder_alpha_ref;

static class cl_meatchunks_stuff : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue1 = E.m_fHemiVibrance;
		float fValue2 = E.m_fHemiContrast;
		float fValue3 = E.m_fWetSurfaces;

		RCache.set_c(C, fValue1, fValue2, fValue3, 0);
	}
} binder_meatchunks_stuff;

//////////////////////////////////////////////////////////////////////////
//	Model pool. Same two lines r4.cpp run, minus the render-path members
//	(render target, occlusion, dsgraph, particle library) that have no R5
//	counterpart yet. The pool is what makes model_Create real, so the OGF
//	loaders above it are reachable.

void CRender::create()
{
	//	Re-run the option probes here, which is where r4.cpp create() does them.
	//	The device Create() call happens before the game's archives are mounted,
	//	so every FS.exist() probe there answers FALSE and the whole SSFX family -
	//	water, fog, terrain, glass - reports unavailable. The function resets
	//	the struct first, so running it twice is harmless.
	r5_setup_shader_options();
	Models = xr_new<CModelPool>();
	//	Right after the model pool, as in r4.cpp's component order. R4 builds
	//	this in level_Load and tears it down in level_Unload; R5 owns it for
	//	the renderer's lifetime instead and only moves the level data in and
	//	out of it, because MT_CALC dereferences RImplementation.Details from a
	//	worker thread and a pointer that only exists between two loads is one
	//	more race than the bring-up needs.
	//
	//	Reuse across levels is safe because Load() re-runs cache_Initialize(),
	//	which cache_Task's every slot: that recycles each slot's SlotItems back
	//	into the pool, re-reads its object ids from the new level's slot grid
	//	and marks it pending. The one piece of per-slot state Load does not
	//	touch is Slot::frame, and a slot only skips the refill while dwFrame is
	//	still below it - at most 30 frames, against the thousands the loading
	//	screen draws between two levels.
	Details = xr_new<CDetailManager>();
	//	Wallmark engine (bullet holes, blood, decals). Created here, not in
	//	the CRender constructor: RImplementation is a static global whose
	//	constructor runs before the device exists, and CWallmarksEngine's own
	//	constructor captures RCache's dynamic VB - which is null until the
	//	device layer creates it, so a ctor-time engine would hold a null
	//	geometry forever and every wallmark draw would bind nothing.
	//
	//	This create()/destroy() pair is now ONLY the process-start bootstrap and
	//	the final-teardown backstop, not the whole lifetime story an earlier
	//	version of this comment claimed. R4 creates/deletes Wallmarks once PER
	//	LEVEL, and R5's level_Load/ level_Unload (r5_loader.cpp) now do the same
	//	to m_wallmarks_engine - see either call site's own comment for why (stale
	//	cross-level decals referencing freed geometry). This instance exists only
	//	to give the unguarded accessor methods (add_StaticWallmark,
	//	clear_static_wallmarks, update_Wallmarks et al. - r5.h) something valid to
	//	dereference before the first level_Load ever runs and after the last
	//	level_Unload has torn its own instance down, exactly as R4's identically-
	//	unguarded accessors depend on Wallmarks being non-null only while a level
	//	is loaded.
	m_wallmarks_engine = xr_new<CWallmarksEngine>();
	PSLibrary.OnCreate();
	Target = xr_new<CRenderTarget>();
	Target->Create();
	Device.ModelDefferClear = xr_make_delegate(Models, &CModelPool::DeleteQueuedDeffer);
	//	Same registration and magic priority as r4.cpp. Without it OnFrame
	//	never fires and ModelsToDelete never drains - see OnFrame below.
	Device.seqFrame.Add(this, REG_PRIORITY_HIGH + 0x12345678);

	//	Shader-constant registrations, matching r4.cpp. The resource manager
	//	(r5_resources()) was created along with the device render in
	//	r5_stubs.cpp, before ::Render->create(), so it is alive at this point.
	//	Without these binders every shader that names one of these constants
	//	reads whatever the previous draw left in the constant ring.
	CResourceManager* RM = r5_resources();
	RM->RegisterConstantSetup("parallax", &binder_parallax);
	RM->RegisterConstantSetup("water_intensity", &binder_water_intensity);
	RM->RegisterConstantSetup("sun_shafts_intensity", &binder_sun_shafts_intensity);
	RM->RegisterConstantSetup("m_AlphaRef", &binder_alpha_ref);
	RM->RegisterConstantSetup("pos_decompression_params", &binder_pos_decompress_params);
	RM->RegisterConstantSetup("pos_decompression_params2", &binder_pos_decompress_params2);
	RM->RegisterConstantSetup("triLOD", &binder_LOD);
	RM->RegisterConstantSetup("hmodel_stuff", &binder_meatchunks_stuff);

}

// r5_loader.cpp: forgets the per-model pipeline warm memo (see its definition).
void r5_model_warm_reset_seen();

void CRender::destroy()
{
	Device.seqFrame.Remove(this);
	drop_ui_queues();
	Device.ModelDefferClear = nullptr;
	xr_delete(Target);
	xr_delete(Models);
	if (Details)
		Details->Unload();
	xr_delete(Details);
	xr_delete(m_wallmarks_engine);
	PSLibrary.OnDestroy();
	//	Release the interned apply_lmaterial keys while the shared_str
	//	container is still alive; see their declaration in r5.h.
	lmat_keys_release();
}

//	R4's reset pair (r4.cpp CRender::reset_begin/reset_end) minus what R5 does
//	not have: no HWOCC to destroy/recreate, and Details is owned for the
//	renderer's lifetime (see create()) rather than reloaded on a detail-option
//	change, so only the screen-sized target set turns over.
//	CResourceManager::reset_begin calls this first, so the Target's ref_rt
//	handles drop before the survivor loop walks what remains in the map. See
//	the declaration comment in r5.h: these live here so the downcast sees the
//	complete CKinematics and adjusts past the FHierrarhyVisual subobject.
void CRender::add_SkeletonWallmark(const Fmatrix* xf, IKinematics* obj, IWallMarkArray* pArray,
                                   const Fvector& start, const Fvector& dir, float size, float ttl, bool ignore_opt)
{
	dxWallMarkArray* pWMA = (dxWallMarkArray*)pArray;
	ref_shader* pShader = pWMA->dxGenerateWallmark();
	if (pShader)
		m_wallmarks_engine->AddSkeletonWallmark(xf, static_cast<CKinematics*>(obj), *pShader,
		                                        start, dir, size, ttl, ignore_opt);
}

void CRender::remove_SkeletonWallmarksFromObject(IKinematics* obj)
{
	m_wallmarks_engine->RemoveSkeletonWallmarksFromObject(static_cast<CKinematics*>(obj));
}

//	R4's reset pair (r4.cpp CRender::reset_begin/reset_end) minus the HWOCC R5
//	does not have. The Details reload is R4's AVO block verbatim: the condition
//	compares the live detail cvars against the snapshot the CDetailManager
//	constructor took (DetailManager.cpp syncs dm_size and the ps_current_* pair
//	there), so it only fires when the user changed a detail option before this
//	vid_restart - the reload is what makes r__detail_density take effect on
//	restart instead of next level load. Safe against the MT_CALC worker despite
//	create()'s renderer-lifetime ownership: Unload() drops the worker hook off
//	seqParallelRender before the delete, and nothing renders between
//	reset_begin and reset_end.
void CRender::reset_begin()
{
	drop_ui_queues();
	if (b_loaded && Details && ((dm_current_size != dm_size) || (ps_r__Detail_density != ps_current_detail_density) ||
		(ps_r__Detail_height != ps_current_detail_height)))
	{
		Details->Unload();
		xr_delete(Details);
	}
	//	rt_prev_color is a member of Target, about to be deleted, and
	//	m_prev_view/m_prev_project/m_prev_full/m_prev_cam_pos describe a frame
	//	drawn against a Target (and possibly a resolution) that is about to
	//	stop existing. Covers vid_restart; level_Load/level_Unload carry their
	//	own resets (r5_loader.cpp), so every path that invalidates the
	//	previous-frame history clears this flag - see m_history_valid's
	//	declaration (r5.h) for the full contract.
	m_history_valid = false;
	//	4B-HWOCC-2: pending queries belong to the frame loop this reset is about
	//	to rebuild; none may be applied against the new one.
	occq_clear_pending();
	//	The swapchain-reset bracket purges the pipeline cache; the per-model warm memo
	//	names those pipelines, so it must not outlive them.
	r5_model_warm_reset_seen();
	xr_delete(Target);
}

void CRender::reset_end()
{
	//	The reset bracket's CreateSwapchain just re-decided HDR10 (it re-reads
	//	r4_hdr10_on on a full rebuild), so re-derive o.dx11_hdr10 BEFORE the new
	//	CRenderTarget reads it: every target format, the hdr10 targets and the
	//	pp_begin claim all key on it.
	r5_refresh_hdr10_option();
	//	Two-step as in create(): Create() reads the post-reset
	//	Device.dwWidth/dwHeight, which is the point of the exercise.
	Target = xr_new<CRenderTarget>();
	Target->Create();
	//	Evaluated BEFORE the xr_new below re-syncs the snapshot in the
	//	constructor - the same order R4 depends on. Details is null here
	//	exactly when reset_begin's identical condition deleted it.
	if (b_loaded && !Details && ((dm_current_size != dm_size) || (ps_r__Detail_density != ps_current_detail_density) ||
		(ps_r__Detail_height != ps_current_detail_height)))
	{
		Details = xr_new<CDetailManager>();
		Details->Load();
	}

	//	R4's reset_end verbatim - "Set this flag true to skip the first render
	//	frame, that some data is not ready in the first frame (for example
	//	device camera position)". Consumed by CRender::Render()'s own early-
	//	return (m_bFirstFrameAfterReset's declaration, r5.h, has the full
	//	mechanism).
	m_bFirstFrameAfterReset = true;
}

//	Set by CRender::shader_compile whenever it records a manifest entry;
//	consumed by OnFrame below, which writes shaders_cache\vk\manifest.v2 once per
//	burst of compiles (a level's shader load, or a mid-game first appearance)
//	instead of once per shader. ShaderCompilerVK.Destroy() flushes what is left.
static std::atomic<bool> s_manifest_pending{false};

//	R4.cpp. Without this, every model_Delete lands in ModelsToDelete and
//	nothing ever drains it - a session's worth of discarded models (and the
//	VB/IB they hold live) accumulates. The deffer queue has its own hook
//	(ModelDefferClear in create()); this is the other one.
bool CRender::has_details() const
{
	return Details && Details->dtSlots;
}

void CRender::OnFrame()
{
	Models->DeleteQueue();
	//	R4's drain (r4.cpp): the console command only raises the flag, the
	//	rebuild runs here, at frame start, outside any render pass. Same
	//	Unload/delete/new/Load sequence reset_begin/reset_end already run.
	if (details_reload_pending)
	{
		details_reload_pending = false;
		if (b_loaded)
			details_reload(Details);
	}
	//	Persist the shader manifest once a burst of compiles (level shader load)
	//	is over. FlushManifest itself is a no-op when nothing changed.
	if (s_manifest_pending.exchange(false, std::memory_order_relaxed))
		VK_ShaderCache::FlushManifest();
	//	Advances the interactive grass-bender animation the detail shader reads
	//	(r4.cpp). Gated on Details for the same reason R4 gates it: with no
	//	detail manager there is nothing sampling the result.
	if (Details)
		g_pGamePersistent->GrassBendersUpdateAnimations();

	//	Rain.cpp (xrEngine) reads this to pick the SSFX drop length/width/speed
	//	and particle budget; R4 publishes it at the end of its OnFrame (r4.cpp),
	//	where o.ssfx_rain is the same file-probe result r5_setup_shader_options
	//	computes.
	g_pGamePersistent->ssfx_rain = o.ssfx_rain;

	//	Wall-clock-throttled visual and buffer accounting. Printed every ~1 s
	//	so live values appear rather than a one-shot main-menu snapshot. The
	//	first four fields are the paired set - same names, same order as R4's
	//	line (r4.cpp) behind -dxdebug, so one grep compares both renderers.
	//	The static-buffer census after them is explicitly labelled "vk static
	//	buffers" because it has NO R4 counterpart: D3D11 visual buffers are
	//	refcounted per visual and never pooled, so there is nothing on that
	//	side to compare against. R4's line used to carry the same slot filled
	//	with the literal "n/a", which reads as a measurement rather than an
	//	absent subsystem.
	{
		static CTimer throttle;
		if (RenderDebug::Enabled() && throttle.GetElapsed_sec() > 1.0f)
		{
			throttle.Start();
			u32 blive = 0, bret = 0;
			u64 bbytes = 0;
			HWVK.StaticBufferStats(blive, bret, bbytes);
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK visuals: %u base, %u reg, %u pool, %u queued | vk static buffers %u live, %u retired",
			    u32(Models->Models.size()), u32(Models->Registry.size()),
			    u32(Models->Pool.size()), u32(Models->ModelsToDelete.size()),
			    blive, bret);
		}
	}
}

IRenderVisual* CRender::model_CreatePE(LPCSTR name)
{
	PS::CPEDef* SE = PSLibrary.FindPED(name);
	R_ASSERT3(SE, "Particle effect doesn't exist", name);
	return Models->CreatePE(SE);
}

IRenderVisual* CRender::model_CreateParticles(LPCSTR name)
{
	PS::CPEDef* SE = PSLibrary.FindPED(name);
	if (SE)
		return Models->CreatePE(SE);

	PS::CPGDef* SG = PSLibrary.FindPGD(name);
	R_ASSERT3(SG, "Particle effect or group doesn't exist", name);
	return Models->CreatePG(SG);
}

//	R4's CRender::ExportParticles/ImportParticles (r4.cpp), verbatim - both
//	bodies drive only PSLibrary, which is renderer-agnostic.
void CRender::ExportParticles()
{
	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "Export particles with R5");
	PSLibrary.Reload();
	PSLibrary.Save2();
}

void CRender::ImportParticles()
{
	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "Import particles with R5");
	PSLibrary.OnDestroy();
	PSLibrary.Load2();
	PSLibrary.Save();
	PSLibrary.Reload();
}

//	Defined in r5_loader.cpp: warms the pipelines a late-created model (weapon HUD
//	skins and other dynamic models created after the level prewarm ran) will need,
//	so its first draw is a cache hit instead of a 10-60 ms main-thread build.
void r5_prewarm_model(IRenderVisual* iv);

IRenderVisual* CRender::model_Create(LPCSTR name, IReader* data)
{
	IRenderVisual* V = Models->Create(name, data);
	r5_prewarm_model(V);
	return V;
}
IRenderVisual* CRender::model_CreateChild(LPCSTR name, IReader* data) { return Models->CreateChild(name, data); }
IRenderVisual* CRender::model_Duplicate(IRenderVisual* V) { return Models->Instance_Duplicate((dxRender_Visual*)V); }
void CRender::model_Logging(BOOL bEnable) { Models->Logging(bEnable); }
//	IGame_Persistent::Prefetch starts here and ends with ResourcesDeferredUpload
//	(r5_stubs.cpp), which closes the stage this opens - see vkSH_Texture.h.
void CRender::models_Prefetch()
{
	r5_texture_prefetch_stage(true);
	Models->Prefetch();
}
void CRender::models_PrefetchOne(LPCSTR name, bool assert) { Models->Prefetch_One(name, assert); }
void CRender::models_Clear(BOOL b_complete) { Models->ClearPool(b_complete); }
bool CRender::models_Exists(LPCSTR name, bool no_prefetch) { return Models->Exists(name, no_prefetch); }

void CRender::model_Delete(IRenderVisual*& V, BOOL bDiscard)
{
	dxRender_Visual* pVisual = (dxRender_Visual*)V;
	if (Models)
		Models->Delete(pVisual, bDiscard);
	V = nullptr;
}

void CRender::model_Delete_Deffered(IRenderVisual*& V)
{
	dxRender_Visual* pVisual = (dxRender_Visual*)V;
	Models->DeleteDeffered(pVisual);
	V = nullptr;
}

IRender_DetailModel* CRender::model_CreateDM(IReader* F)
{
	CDetail* D = xr_new<CDetail>();
	D->Load(F);
	return D;
}

void CRender::model_Delete(IRender_DetailModel*& F)
{
	if (F)
	{
		CDetail* D = (CDetail*)F;
		D->Unload();
		xr_delete(D);
		F = nullptr;
	}
}

//////////////////////////////////////////////////////////////////////////
//	Level geometry accessors. Same bodies as r4.cpp's, with the VERIFY on the
//	id turned into a log-and-null: R4 reads past the vector in release builds,
//	which turns a level/engine version mismatch into a crash somewhere else.

D3DVERTEXELEMENT9* CRender::getVB_Format(int id, BOOL _alt)
{
	auto& dc = _alt ? xDC : nDC;
	if (id < 0 || u32(id) >= dc.size())
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: vertex format id %d out of range (%u)", id, u32(dc.size()));
		return nullptr;
	}
	return dc[id].begin();
}

ID3DVertexBuffer* CRender::getVB(int id, BOOL _alt)
{
	auto& vb = _alt ? xVB : nVB;
	if (id < 0 || u32(id) >= vb.size())
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: vertex buffer id %d out of range (%u)", id, u32(vb.size()));
		return nullptr;
	}
	return vb[id];
}

ID3DIndexBuffer* CRender::getIB(int id, BOOL _alt)
{
	auto& ib = _alt ? xIB : nIB;
	if (id < 0 || u32(id) >= ib.size())
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: index buffer id %d out of range (%u)", id, u32(ib.size()));
		return nullptr;
	}
	return ib[id];
}

FSlideWindowItem* CRender::getSWI(int id)
{
	if (id < 0 || u32(id) >= SWIs.size())
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: slide-window id %d out of range (%u)", id, u32(SWIs.size()));
		return nullptr;
	}
	return &SWIs[id];
}

ref_shader CRender::getShader(int id)
{
	VERIFY(id < int(Shaders.size()));
	return Shaders[id];
}

IRenderVisual* CRender::getVisual(int id)
{
	VERIFY(id < int(Visuals.size()));
	return Visuals[id];
}

//	DXC spends three or more physical lines on a single warning: the location,
//	the offending source line, and a caret column marker. The renderer sink
//	splits a record on every '\n' (log.cpp, SplitLogMessageLines), so one level
//	load's 186 warning-bearing shaders wrote 7,075 physical lines and buried
//	every other level-load record. The helpers below collapse that to one line
//	per shader, on the cold successful-compile path only: a FAILED compile still
//	logs its whole diagnostic verbatim, because there the text is the fix.
static const char R5_DXC_WARNING_TOKEN[] = "warning:";

struct R5_DxcDigest
{
	u32 warnings = 0;           //	clang-shaped "warning:" diagnostics
	u32 signatures = 0;         //	distinct warning messages among them
	u32 context_lines = 0;      //	source/caret/note lines carrying no warning
	xr_string first_warning;    //	"<file>:<line>:<col>: <message>"
	xr_string first_context;    //	evidence when nothing parsed as a warning
};

//	A renderer record is one physical line of a '|'-delimited log, so the control
//	bytes and '|' the compiler emits have to go before the text reaches VkLog -
//	not after, where the sink would split the record open again. Bounded here
//	too: one shader's evidence is a field of a line, not a page.
static void r5_dxc_make_inline(xr_string& text)
{
	for (char& c : text)
	{
		if (c == '|')
			c = '/';
		else if (static_cast<unsigned char>(c) < 0x20)
			c = ' ';
	}

	const size_t evidence_chars = 240;
	if (text.size() > evidence_chars)
	{
		text.erase(evidence_chars);
		text += "...";
	}
}

//	DXC writes "<file>:<line>:<col>: warning: <message>". Requiring the ": " (or
//	the line start) in front of the token keeps a quoted source line that merely
//	mentions the word out of the diagnostic count.
static LPCSTR r5_dxc_find_warning(LPCSTR begin, LPCSTR end)
{
	const ptrdiff_t token_len = sizeof(R5_DXC_WARNING_TOKEN) - 1;
	for (LPCSTR at = begin; (end - at) >= token_len; ++at)
	{
		if (0 != strncmp(at, R5_DXC_WARNING_TOKEN, size_t(token_len)))
			continue;
		const bool after_location = (at - begin) >= 2 &&
		    (at[-1] == ' ' || at[-1] == '\t') && at[-2] == ':';
		if (at == begin || after_location)
			return at;
	}
	return nullptr;
}

//	"C:\dir\file.hlsl:12:34: warning: msg [-Wflag]" becomes
//	"file.hlsl:12:34: msg [-Wflag]". The absolute path goes: every one of
//	these comes from the same shader tree, and basename plus line is what a
//	reader acts on. `at` points at the token r5_dxc_find_warning matched.
static xr_string r5_dxc_evidence(LPCSTR begin, LPCSTR at, LPCSTR end)
{
	LPCSTR location_end = at;
	while (location_end > begin && (location_end[-1] == ' ' || location_end[-1] == '\t'))
		--location_end;

	LPCSTR location = begin;
	for (LPCSTR p = begin; p < location_end; ++p)
		if (*p == '\\' || *p == '/')
			location = p + 1;

	LPCSTR message = at + (sizeof(R5_DXC_WARNING_TOKEN) - 1);
	while (message < end && (*message == ' ' || *message == '\t'))
		++message;

	xr_string evidence;
	if (location < location_end)
	{
		evidence.assign(location, size_t(location_end - location));
		evidence += ' ';
	}
	evidence.append(message, size_t(end - message));
	return evidence;
}

//	One pass over the blob DXC handed back, by pointer: no per-line temporary,
//	only the first-evidence strings and the distinct-message list are built.
static R5_DxcDigest r5_dxc_digest_of(const xr_string& diagnostics)
{
	R5_DxcDigest digest;
	xr_vector<xr_string> signatures;

	LPCSTR cursor = diagnostics.c_str();
	while (*cursor)
	{
		LPCSTR eol = strchr(cursor, '\n');
		LPCSTR begin = cursor;
		LPCSTR end = eol ? eol : cursor + xr_strlen(cursor);
		cursor = eol ? eol + 1 : end;

		while (begin < end && static_cast<unsigned char>(*begin) <= ' ')
			++begin;
		while (end > begin && static_cast<unsigned char>(end[-1]) <= ' ')
			--end;
		if (begin == end)
			continue;

		LPCSTR at = r5_dxc_find_warning(begin, end);
		if (at == nullptr)
		{
			++digest.context_lines;
			if (1 == digest.context_lines)
			{
				digest.first_context.assign(begin, size_t(end - begin));
				r5_dxc_make_inline(digest.first_context);
			}
			continue;
		}

		++digest.warnings;
		if (1 == digest.warnings)
		{
			digest.first_warning = r5_dxc_evidence(begin, at, end);
			r5_dxc_make_inline(digest.first_warning);
		}

		//	Signature is the message text, so the same warning raised at twenty
		//	call sites counts once. A handful per shader, so a linear scan beats
		//	standing up a hash set.
		LPCSTR message = at + (sizeof(R5_DXC_WARNING_TOKEN) - 1);
		while (message < end && (*message == ' ' || *message == '\t'))
			++message;
		const xr_string signature(message, u32(end - message));
		bool seen = false;
		for (const xr_string& known : signatures)
		{
			if (0 == xr_strcmp(known.c_str(), signature.c_str()))
			{
				seen = true;
				break;
			}
		}
		if (!seen)
			signatures.emplace_back(signature);
	}

	digest.signatures = u32(signatures.size());
	return digest;
}

//	The single record the successful-with-warnings path emits.
static void r5_dxc_report_warnings(LPCSTR name, LPCSTR target, const xr_string& diagnostics)
{
	const R5_DxcDigest digest = r5_dxc_digest_of(diagnostics);

	if (digest.warnings > 0)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
		    "VK: DXC warning in %s (%s): %u occurrences, %u unique, %u context lines | first: %s",
		    name, target, digest.warnings, digest.signatures, digest.context_lines,
		    digest.first_warning.c_str());
		return;
	}

	//	A successful compile whose diagnostic carries no warning header: notes,
	//	remarks, or a wording DXC changed under us. Still one line, and still the
	//	first line verbatim, so a new shape shows up instead of being swallowed.
	if (digest.context_lines > 0)
		VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
		    "VK: DXC diagnostic in %s (%s): %u lines, no warning header | first: %s",
		    name, target, digest.context_lines, digest.first_context.c_str());
}

//	r5_throttled for a `next` shared between threads: the stamp moves forward by
//	compare-exchange, so of several callers racing past the same deadline exactly
//	one wins the line. Same period semantics as r5_throttled (r5_stubs.cpp).
static bool r5_throttled_shared(std::atomic<u32>& next, u32 period_ms)
{
	const u32 now = Device.dwTimeGlobal;
	u32 deadline = next.load(std::memory_order_relaxed);
	do
	{
		if (now < deadline)
			return false;
	} while (!next.compare_exchange_weak(deadline, now + period_ms, std::memory_order_relaxed));
	return true;
}

HRESULT CRender::shader_compile(LPCSTR name, DWORD const* pSrcData, UINT SrcDataLen,
                                LPCSTR pFunctionName, LPCSTR pTarget, DWORD /*Flags*/, void*& result)
{
	if (!ShaderCompilerVK.IsLoaded())
	{
		if (!ShaderCompilerVK.Initialize())
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: DXC init failed for %s", name);
			return E_FAIL;
		}
	}

	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path sh_name;
	r5_build_shader_defines(defines, sh_name);

	// Per-shader options pushed by the blender around this compile
	// (uber_deffer's TESS_PN / USE_TDETAIL family). Appended after the global
	// set exactly as R4's shader_compile appends m_ShaderOptions, and part of
	// the cache key below by the same append.
	for (const auto& opt : m_ShaderOptions)
		defines.emplace_back(opt);

	//	Cache-path counters (self-diagnosing by construction): every call
	//	that reaches the Load() of the cold path below falls into exactly one of
	//	`hit`/`load_error`/`miss` - Load() either returns a blob (split into
	//	`hit`, which built successfully, and `load_error`, which did not) or
	//	returns nothing (`miss`). A warm-path hit (manifest answered, no Prepare)
	//	counts as `hit` too; a warm-path attempt that does not yield a module
	//	counts nothing and falls through, so the cold path counts it once.
	//	`fallback` is the one NESTED counter: a subset of `load_error`
	//	alone, counting how many of those recompiles then SUCCEEDED -
	//	fallback must never exceed load_error, and a gap between them
	//	means the recompile ALSO failed. Atomics: since 3B-4c the callers
	//	(CResourceManager::_CreateVS/_CreatePS/CreateShader<T>) no longer hold
	//	creationGuard across this call, so shader_compile can be entered from
	//	several threads at once and the counters and their throttle stamp are
	//	shared. Relaxed ordering: they are diagnostics, nothing is published
	//	through them.
	static std::atomic<u32> s_cache_hit{0}, s_cache_miss{0}, s_cache_load_error{0}, s_cache_fallback{0};
	static std::atomic<u32> s_cache_stats_next{0};
	const auto log_cache_stats = [&]()
	{
		if (RenderDebug::Enabled() && r5_throttled_shared(s_cache_stats_next, 10000))
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK shader cache: hit %u miss %u load_error %u fallback %u",
			    s_cache_hit.load(std::memory_order_relaxed), s_cache_miss.load(std::memory_order_relaxed),
			    s_cache_load_error.load(std::memory_order_relaxed), s_cache_fallback.load(std::memory_order_relaxed));
	};

	//	Warm path: the include-closure manifest names the .spv for this exact
	//	(raw source, name, defines, entry, profile, compiler, options) without
	//	running `dxc -P`. A hit needs every recorded include to still resolve to
	//	the file hash it had; anything else - a miss, an edited header, a missing
	//	or unusable .spv - falls through to the full Prepare() path below, which
	//	re-records the fresh answer. `fastKey` is set on every call (0 only when
	//	the cache is off) so that path records under it.
	u64 fastKey = 0;
	xr_string cacheKey;
	if (VK_ShaderCache::LookupPrepared(name, (LPCSTR)pSrcData, SrcDataLen, pFunctionName, pTarget,
	                                   defines, fastKey, cacheKey))
	{
		u32 warmSize = 0;
		void* warmData = VK_ShaderCache::Load(cacheKey.c_str(), warmSize);
		if (warmData)
		{
			const HRESULT hr_warm = create_shader_vk(pTarget, warmData, warmSize, name, result);
			xr_free(warmData);
			if (SUCCEEDED(hr_warm))
			{
				VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK: cache hit %s (%s) [manifest]", name, cacheKey.c_str());
				++s_cache_hit;
				log_cache_stats();
				return hr_warm;
			}
		}
	}

	// Preprocess once: applies the root-aware shim and include chain and
	// folds in the define set, so the cache key and the eventual codegen
	// both see the exact retained bytes DXC would compile - never the raw
	// mounted source, and never re-shimmed/re-included later. `closure` gets
	// every include the preprocess resolved, for the manifest record below.
	xr_string prepared, prepErrors;
	VK_IncludeClosure closure;
	const HRESULT hr_prep = ShaderCompilerVK.Prepare(name, (LPCSTR)pSrcData, SrcDataLen,
	                                                 pFunctionName, pTarget, defines,
	                                                 prepared, &prepErrors, &closure);
	//	A 0-byte / whitespace-only stage file: Prepare already warned and skipped
	//	DXC. No module exists, so leave `result` as the resource manager made it
	//	(module null, like the "null" shader) and report success.
	if (R5_E_BLANK_SHADER == hr_prep)
		return S_OK;
	if (FAILED(hr_prep))
	{
		if (!prepErrors.empty())
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: DXC error in %s (%s): %s", name, pTarget, prepErrors.c_str());
		else
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: DXC failed for %s (%s) hr=0x%08X", name, pTarget, hr_prep);
		return hr_prep;
	}
	//	A clean preparation still carries diagnostics (e.g. preprocessing
	//	warnings/notes): report them now, under the same successful-warning
	//	path codegen uses below, so they are never displaced by whatever the
	//	later CompilePrepared call writes into its own `errors`.
	if (RenderDebug::Enabled() && !prepErrors.empty())
		r5_dxc_report_warnings(name, pTarget, prepErrors);

	// Compute cache key from the retained prepared bytes and the same define
	// list, so a mod editing common.h or a changed quality setting both
	// invalidate the cached SPIR-V exactly as they invalidated preparation.
	cacheKey.clear();
	VK_ShaderCache::ComputeKey(prepared.c_str(), (UINT)prepared.size(),
	                           pFunctionName, pTarget, defines, cacheKey);

	//	Remember what this Prepare() produced so the next start can skip it. Only
	//	called once the .spv for `cacheKey` is known good on disk (cache hit that
	//	built, or a compile that was just stored); a zero fastKey is ignored.
	const auto record_manifest = [&]()
	{
		if (!fastKey)
			return;
		VK_ShaderCache::RecordPrepared(fastKey, cacheKey, closure);
		s_manifest_pending.store(true, std::memory_order_relaxed);
	};
	bool recovering_load_error = false;

	u32 cachedSize = 0;
	void* cachedData = VK_ShaderCache::Load(cacheKey.c_str(), cachedSize);
	if (cachedData)
	{
		// Same call the fresh-compile path below makes: a cached shader has to
		// end up as the same object a compiled one would, or the second run of
		// the game behaves differently from the first.
		const HRESULT hr_cached = create_shader_vk(pTarget, cachedData, cachedSize, name, result);
		xr_free(cachedData);
		if (SUCCEEDED(hr_cached))
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK: cache hit %s (%s)", name, cacheKey.c_str());
			++s_cache_hit;
			record_manifest();
			log_cache_stats();
			return hr_cached;
		}
		//	R4's own cache-hit retry (r4.cpp): a module-create failure on a
		//	cached blob (stale/corrupt for this driver) falls through to a
		//	fresh compile rather than propagating the stale failure. No
		//	delete-first step - the Store call below overwrites this exact
		//	key once the recompile succeeds. Recompiles the SAME prepared
		//	bytes computed above - never re-shimmed/re-included.
		VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK: cache load_error %s (%s), recompiling", name, cacheKey.c_str());
		++s_cache_load_error;
		recovering_load_error = true;
	}
	else
	{
		++s_cache_miss;
	}

	void* spirvData = nullptr;
	u32 spirvSize = 0;
	xr_string errors;

	HRESULT hr = ShaderCompilerVK.CompilePrepared(name, prepared.c_str(), (UINT)prepared.size(),
	                                              pFunctionName, pTarget,
	                                              &spirvData, &spirvSize, &errors);
	if (FAILED(hr))
	{
		if (!errors.empty())
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: DXC error in %s (%s): %s", name, pTarget, errors.c_str());
		else
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK: DXC failed for %s (%s) hr=0x%08X", name, pTarget, hr);
		return hr;
	}

	if (spirvData && spirvSize)
	{
		VK_ShaderCache::Store(cacheKey.c_str(), spirvData, spirvSize);
		record_manifest();
	}

	//	A warning-bearing compile that still succeeded. Summarised to one physical
	//	line - r5_dxc_report_warnings above says why the raw blob cannot go to the
	//	sink. RenderDebug::Enabled() first: without it the DedicatedOnly record is dropped
	//	anyway, so the parse must not run either.
	if (RenderDebug::Enabled() && !errors.empty())
		r5_dxc_report_warnings(name, pTarget, errors);

	VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK: compiled %s (%s), %u bytes [%s]", name, pTarget, spirvSize, cacheKey.c_str());

	const HRESULT hr_create = create_shader_vk(pTarget, spirvData, spirvSize, name, result);
	xr_free(spirvData);
	if (recovering_load_error && SUCCEEDED(hr_create))
		++s_cache_fallback;
	log_cache_stats();
	return hr_create;
}

//	Element selection, mirroring r4.cpp. A blender emits one element per detail
//	level, and which one a visual owns is up to the blender: plenty emit only the
//	low-detail arm, and terrain emits a third for the far distance. Asking every
//	visual for the high-detail element therefore skips whatever never produced
//	one - about a third of a level - and reports it as "no usable shader".
ShaderElement* CRender::rimp_select_sh_static(dxRender_Visual* pVisual, float cdist_sq)
{
	int id = SE_R2_SHADOW;
	if (CRender::PHASE_NORMAL == phase)
	{
		const float sec_dist = _sqrt(cdist_sq) - pVisual->vis.sphere.R;
		//	R4 reads the flags off E[0] unguarded. On R5 an element whose only
		//	pass failed to build leaves nothing behind, so the read has to be
		//	safe; a visual without E[0] simply takes the non-landscape arm.
		ShaderElement* hq = pVisual->shader->E[SE_R2_NORMAL_HQ]._get();
		if (hq && hq->flags.isLandscape)
		{
			id = (sec_dist < ps_ssfx_terrain_quality.x * 10) ? SE_R2_NORMAL_HQ : SE_R2_NORMAL_LQ;
			//	Terrain past this distance has its own minimal element.
			if (sec_dist > 240)
				id = 3;
		}
		else
			id = (sec_dist < r_dtex_range) ? SE_R2_NORMAL_HQ : SE_R2_NORMAL_LQ;
	}
	return pVisual->shader->E[id]._get();
}

ShaderElement* CRender::rimp_select_sh_dynamic(dxRender_Visual* pVisual, float cdist_sq)
{
	int id = SE_R2_SHADOW;
	if (CRender::PHASE_NORMAL == phase)
		id = ((_sqrt(cdist_sq) - pVisual->vis.sphere.R) < r_dtex_range) ? SE_R2_NORMAL_HQ
		                                                               : SE_R2_NORMAL_LQ;
	return pVisual->shader->E[id]._get();
}

//	Defined with Calculate() below, which recomputes it per frame.
extern float r_ssaDISCARD;
//	Fade-band shape, registered by the shared console (xrRender_console.cpp).
extern float ps_r__ssaDISCARD_fade_k;
extern float ps_r__ssaDISCARD_exp;
//	LOD impostor thresholds, also recomputed per frame in Calculate(). A is the
//	far bound (below it the billboard stands in for the object), B the near one
//	(above it the children draw at full detail); A > B, so between them R4
//	draws both and so does this walk.
extern float r_ssaLOD_A, r_ssaLOD_B;

//	Owned by vkDraw.cpp, applied to the dynamic viewport at every draw.
extern float r5_vp_depth_min, r5_vp_depth_max;

extern int r__vkdebug_gbuffer;

//	The feature is unconditional at head. Every SPOT light with is_shadowing()
//	true renders every frame it asks for one, gated at runtime only by
//	m_spot_smap_ok (r5_rendertarget.cpp) - deleted the R5_SPOT_SMAP_MAX_LIGHTS
//	cap this comment used to cite (see r5.h's retirement note on that define).
//	An earlier pass planned a per-light kill switch here, default OFF pending a
//	build/launch confirmation that never happened - that switch was never
//	registered (no CMD4, no extern, no definition anywhere in the tree) and
//	does not exist today. The shadow pass has since run for real, gained
//	-dxdebug probes (r5_spot_map_stats, r5_spot_shadow_probe) and a frame
//	census (`* VK lights:`), and had two shipped bugs fixed at the RT-reopen
//	site in r5_rendertarget.cpp (the wiped accumulator, the dead vertex
//	shader). Kept from that plan, verbatim, because it records a real shipped
//	bug and still applies to this file: Declared, not defined: the definition
//	and its CMD4 registration live in xrRender/xrRender_console.cpp beside the
//	other r5-only knobs. Defining it here instead is what broke the DX11 link -
//	that shared console file is compiled into every renderer, and r5.cpp is
//	not.

//	Phase census storage (r5.h:eR5Phase). Accumulates ticks across a report
//	window and is zeroed by the report at the tail of CRender::Render.
u64 g_r5_phase_ticks[R5P_COUNT] = {};
u64 g_r5_phase_child = 0;

//	Capture-tool phase markers (R5PhaseScope's ctor). Static names, one per
//	eR5Phase slot, so a marker costs no formatting or allocation. Single-point
//	labels (vkCmdInsertDebugUtilsLabelEXT), NOT begin/end regions: the G-buffer
//	VK_RenderScope opened inside R5P_scene_begin stays open across the following
//	phases, so a phase region would begin outside a render-pass instance and
//	end inside it (VUID-vkCmdEndDebugUtilsLabelEXT-commandBuffer-01914) and
//	its end would pop the scope's own label. A marker is legal wherever it
//	lands and nests under whatever pass label is open at that moment.
static const char* const k_r5_phase_marker[] = {
	"R5 phase: hom", "R5 phase: sky layer", "R5 phase: scene begin", "R5 phase: flat",
	"R5 phase: walk", "R5 phase: admit", "R5 phase: sort", "R5 phase: draw",
	"R5 phase: fluid", "R5 phase: dynamic", "R5 phase: particles gbuffer", "R5 phase: hud",
	"R5 phase: lods", "R5 phase: details", "R5 phase: wallmarks", "R5 phase: ssfx data", "R5 phase: sun smap",
	"R5 phase: rain", "R5 phase: ssfx sss", "R5 phase: sky depth", "R5 phase: water",
	"R5 phase: distort", "R5 phase: accumulate", "R5 phase: spot smap", "R5 phase: point smap",
	"R5 phase: spot volumetric", "R5 phase: emissive", "R5 phase: ssao", "R5 phase: composite",
	"R5 phase: ssfx ssr", "R5 phase: ssfx water", "R5 phase: ssfx rain", "R5 phase: forward",
	"R5 phase: volumetric sun", "R5 phase: sunshafts", "R5 phase: luminance", "R5 phase: bloom",
	"R5 phase: ssfx fog", "R5 phase: ssfx motion blur", "R5 phase: 3dss reticle", "R5 phase: pp chain",
	"R5 phase: smaa", "R5 phase: ssfx taa", "R5 phase: combine final", "R5 phase: flares",
	"R5 phase: pp", "R5 phase: ui3d", "R5 phase: ppui",
};
static_assert(sizeof(k_r5_phase_marker) / sizeof(k_r5_phase_marker[0]) == R5P_COUNT,
              "eR5Phase and the phase marker list are out of step");

//	Only reached with RenderDebug::MarkersEnabled(). The frame command buffer
//	is recording exactly between a successful BeginFrame and its EndFrame
//	(m_frame_valid); outside that window (skipped/minimized frame, loading
//	screen without a frame) current().cmd is stale or not recording, so no marker.
void r5_phase_marker(u32 id)
{
	if (!FrameLoopVK.m_frame_valid)
		return;
	HWVK.LabelInsert(FrameLoopVK.current().cmd, k_r5_phase_marker[id]);
}
//	See r5.h's own extern declaration comment.
u64 g_r5_scenebegin_visuals = 0;
u64 g_r5_scenebegin_admitted = 0;
//	Frames in the current report window on which the sky-velocity producer
//	(CRender::Render) actually ran, reported on the same 'VK scene begin:' line
//	and drained by it. File-local: increment, print and reset all sit in this
//	file. A capture showing this at the window's frame count with zero velocity
//	under rotation separates "the pass never ran" from "the pass ran and wrote
//	nothing", which the buffer alone cannot.
static u32 s_sky_mv_frames = 0;
//	Spot/point smap bucket-allocation census - see r5.h's own extern
//	declaration comment.
u32 g_r5_smap_resizes = 0;

//	W5-D1 (-dxdebug only, read-only): sun-cascade breakdown, projected-texel
//	histogram, opaque/aref split + shadow prep churn of the static replay, and
//	the C2 refit-stability metrics. Everything here is plain window counters
//	accumulated behind RenderDebug::Enabled() and drained by r5_sun_probe_flush from the
//	census block at the tail of CRender::Render (next to 'VK smap split: sun').
//	It adds NO QPC pair: every bucket reuses the pair the g_sun_split_*/
//	s_sun_* instruments already take around the same span (the value is read
//	back, not re-measured). dy is render_smap_dynamic's own query+render delta,
//	dt the m_smap_tsh drain, dd the grass/detail arm, su the scope open, st the
//	static replay loop.
struct R5SunProbe
{
	struct Window
	{
		u64 setup_t[R5_SMAP_CASCADES];
		u64 static_t[R5_SMAP_CASCADES];
		u64 dyn_t[R5_SMAP_CASCADES];
		u64 tsh_t[R5_SMAP_CASCADES];
		u64 det_t[R5_SMAP_CASCADES];
		u32 st_n[R5_SMAP_CASCADES];  // static draws (passes) replayed
		u32 dy_n[R5_SMAP_CASCADES];  // dynamic opaque draws
		u32 tsh_n[R5_SMAP_CASCADES]; // translucent drain draws
		u32 det_ran[R5_SMAP_CASCADES];
		u32 opq[R5_SMAP_CASCADES];   // static draw-passes whose PS has no discard
		u32 aref[R5_SMAP_CASCADES];  // static draw-passes whose PS discards
		u32 texel[R5_SMAP_CASCADES][4]; // non-flora draws by projected radius: <1, <2, <4, >=4 texels
		u32 flora[R5_SMAP_CASCADES];    // flora draws (MT_TREE_ST/PM), any radius
		u64 prep_full, prep_part, prep_push, prep_pso, prep_ring;
		u32 frames;
		u32 stab_frames, stab_reset, shift_n, deg_n;
		double shift_sum, deg_sum;
		float shift_max;
	} w;
	//	Element -> bitmask of passes (bit i = pass i) whose pixel shader
	//	discards. Filled once per unique element per window on the render
	//	thread, never from the cull worker.
	xr_unordered_map<const ShaderElement*, u32> aref_cache;
	Fvector prev_dir;
	bool prev_dir_valid;
};
static R5SunProbe s_sun_probe;

//	ModuleHasDiscard is a mutex + hash lookup, so it is asked once per unique
//	element per window (draws are sorted by element, so the replay loop only
//	consults this cache when the element changes), not once per draw.
//	Classification happens at replay rather than in sun_cascade_collect: the
//	worker has no business taking the module-record lock, and a null pixel
//	shader (depth-only) reads as opaque. Passes at index >= 32 read as opaque.
static u32 r5_sun_probe_aref_mask(ShaderElement* E)
{
	xr_unordered_map<const ShaderElement*, u32>::const_iterator it = s_sun_probe.aref_cache.find(E);
	if (it != s_sun_probe.aref_cache.end())
		return it->second;
	u32 mask = 0;
	const u32 n = u32(E->passes.size());
	for (u32 i = 0; i < n && i < 32; ++i)
	{
		SPass* P = E->passes[i]._get();
		SPS* ps = P ? P->ps._get() : nullptr;
		if (ps && ps->ps && HWVK.ModuleHasDiscard(ps->ps))
			mask |= 1u << i;
	}
	s_sun_probe.aref_cache.emplace(E, mask);
	return mask;
}

//	DrawStatsVK / ring snapshot around one cascade's static replay loop.
struct R5SunPrepSnap
{
	u32 draws, full, part, push, binds_skipped;
	VkDeviceSize ring;
};
static R5SunPrepSnap r5_sun_prep_snap()
{
	R5SunPrepSnap s;
	s.draws = DrawStatsVK.draws;
	s.full = DrawStatsVK.descriptor_full_assembles_performed;
	s.part = DrawStatsVK.descriptor_partial_rebuilds;
	s.push = DrawStatsVK.descriptor_pushes;
	s.binds_skipped = DrawStatsVK.pipeline_binds_skipped;
	s.ring = ConstantRingVK.cursor;
	return s;
}
static void r5_sun_prep_accum(const R5SunPrepSnap& s0)
{
	const R5SunPrepSnap s1 = r5_sun_prep_snap();
	R5SunProbe::Window& w = s_sun_probe.w;
	w.prep_full += s1.full - s0.full;
	w.prep_part += s1.part - s0.part;
	w.prep_push += s1.push - s0.push;
	//	pso = real pipeline binds issued: every drawn call records at most one
	//	bind, so issued = draws - skipped (the same identity the vk_stats
	//	census line uses; there is no pipeline_binds counter of its own).
	w.prep_pso += (s1.draws - s0.draws) - (s1.binds_skipped - s0.binds_skipped);
	if (s1.ring >= s0.ring)
		w.prep_ring += u64(s1.ring) - u64(s0.ring);
}

//	build_sun_xform's far-cascade hook: whether this frame forced reset_chain,
//	how far the final snapped box centre moved (world units, < 0 = no previous
//	centre yet) in units of that cascade's own texel, and how far the sun
//	direction turned since the last call. Called once per frame.
static void r5_sun_probe_c2_stab(bool reset_chain, float center_delta, float texel_world, const Fvector& sun_dir)
{
	R5SunProbe& P = s_sun_probe;
	R5SunProbe::Window& w = P.w;
	++w.stab_frames;
	if (reset_chain)
		++w.stab_reset;
	if (center_delta >= 0.f && texel_world > 0.f)
	{
		const float tx = center_delta / texel_world;
		w.shift_sum += double(tx);
		++w.shift_n;
		w.shift_max = _max(w.shift_max, tx);
	}
	if (P.prev_dir_valid)
	{
		//	atan2(|cross|, dot), not acos(dot): the per-frame turn is far below
		//	the float resolution of acos near 1.
		Fvector x;
		x.crossproduct(P.prev_dir, sun_dir);
		w.deg_sum += double(rad2deg(atan2f(x.magnitude(), P.prev_dir.dotproduct(sun_dir))));
		++w.deg_n;
	}
	P.prev_dir = sun_dir;
	P.prev_dir_valid = true;
}

//	Prints the three W5-D1 lines when the window held at least one sun frame,
//	then zeroes the window. `k` is the census block's ticks -> ms/frame factor
//	(1000 / (qpc_freq * frames)), so every ms figure is per census frame like
//	its 'VK smap split: sun' neighbours; counts are per census frame too.
static void r5_sun_probe_flush(double k, u32 census_frames)
{
	R5SunProbe::Window& w = s_sun_probe.w;
	if (w.frames && census_frames)
	{
		const double inv_f = 1.0 / double(census_frames);
		string1024 body;
		body[0] = 0;
		float su[R5_SMAP_CASCADES], dd[R5_SMAP_CASCADES];
		for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
		{
			su[c] = float(double(w.setup_t[c]) * k);
			dd[c] = float(double(w.det_t[c]) * k);
			const float st = float(double(w.static_t[c]) * k);
			const float dy = float(double(w.dyn_t[c]) * k);
			const float dt = float(double(w.tsh_t[c]) * k);
			string32 opq;
			if (w.opq[c] + w.aref[c])
				xr_sprintf(opq, "%.0f%%", 100.0 * double(w.opq[c]) / double(w.opq[c] + w.aref[c]));
			else
				xr_strcpy(opq, sizeof(opq), "n/a");
			string256 entry;
			xr_sprintf(entry, "c%u=%.3f(st=%.3f dy=%.3f dt=%.3f | n=%.1f/%.1f/%.1f opq=%s)%s", c,
			           su[c] + st + dy + dt + dd[c], st, dy, dt, double(w.st_n[c]) * inv_f,
			           double(w.dy_n[c]) * inv_f, double(w.tsh_n[c]) * inv_f, opq, c + 1 < R5_SMAP_CASCADES ? " " : "");
			xr_strcat(body, entry);
		}
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK sun casc[0..2]: %s ms/f | su=%.3f/%.3f/%.3f det=%.3f/%.3f/%.3f detran=%.2f/%.2f/%.2f | %u frames",
		    body, su[0], su[1], su[2], dd[0], dd[1], dd[2], double(w.det_ran[0]) * inv_f,
		    double(w.det_ran[1]) * inv_f, double(w.det_ran[2]) * inv_f, census_frames);
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK sun texel: c1[<1=%.1f <2=%.1f <4=%.1f >=4=%.1f flora=%.1f] c2[<1=%.1f <2=%.1f <4=%.1f >=4=%.1f "
		    "flora=%.1f] | prep[full=%.1f part=%.1f push=%.1f pso=%.1f ringKB=%.1f]",
		    double(w.texel[1][0]) * inv_f, double(w.texel[1][1]) * inv_f, double(w.texel[1][2]) * inv_f,
		    double(w.texel[1][3]) * inv_f, double(w.flora[1]) * inv_f, double(w.texel[2][0]) * inv_f,
		    double(w.texel[2][1]) * inv_f, double(w.texel[2][2]) * inv_f, double(w.texel[2][3]) * inv_f,
		    double(w.flora[2]) * inv_f, double(w.prep_full) * inv_f, double(w.prep_part) * inv_f,
		    double(w.prep_push) * inv_f, double(w.prep_pso) * inv_f, double(w.prep_ring) * inv_f / 1024.0);
		if (w.stab_frames)
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK sun c2 stab: shaft_reset=%.1f%% shift_tx=%.3f/%.3f sun_deg=%.5f",
			    100.0 * double(w.stab_reset) / double(w.stab_frames),
			    w.shift_n ? w.shift_sum / double(w.shift_n) : 0.0, double(w.shift_max),
			    w.deg_n ? w.deg_sum / double(w.deg_n) : 0.0);
	}
	w = R5SunProbe::Window{};
	s_sun_probe.aref_cache.clear();
}

//	W5-D4 (-dxdebug only, read-only): how many draw calls a static multi-draw-
//	indirect path could actually remove, measured on the three static replay
//	sites - 0 the main G-buffer m_flat_draws loop, 1 the sun-cascade static
//	replay (summed over C0..C2, each cascade its own pass), 2 the local-light
//	frozen replay (summed over lights/faces, each its own pass), 3 the rain
//	shadow-map walk (render_smap_static with SMAP_SPLIT_RAIN, one pass per
//	frame; it submits inline through V->Render, so this site only MEASURES what
//	a key-ordered grouping would remove).
//	A draw is MDI-eligible iff its visual is MT_NORMAL/MT_PROGRESSIVE (trees
//	write per-draw constants; every other type has its own Render) and its pass
//	does not declare the cl_LOD binder (set_LOD would write a per-draw constant).
//	An FProgressive slide window is only an index range, so it stays legal.
//	The legal key is the 64-bit hash of (SPass*, vb, ib, vertex declaration) of
//	the geometry the draw will really bind: m_fast->rm_geom in the shadow phase
//	when the visual has one (Fvisual::Render/FProgressive::Render), rm_geom
//	otherwise. Counts:
//	  tot/elig/tree/lod  every frame (a type test and a cached per-table bit)
//	  contig             on key frames: eligible draws whose key differs from the
//	                     previous eligible draw's, an ineligible draw breaking the
//	                     run - the draw count if only ADJACENT equals were merged
//	  sorted             on key frames: distinct keys, i.e. the draws left if the
//	                     replay were ordered by key (elim = elig_s - sorted)
//	A key frame is 1 frame in 64, plus the first frame of each report window so
//	every window has one; only key frames touch geometry or sort. The key
//	scratch is persistent, so nothing allocates after warm-up.
struct R5MdiSite
{
	u32 tot, elig, tree, lod; // window sums, every frame
	u32 contig, sorted, elig_s; // window sums, key frames only
};
struct R5MdiProbe
{
	R5MdiSite site[4];
	u32 keyframes;
	bool window_has_key;
	u32 counter;
	u32 frame_stamp; // Device.dwFrame + 1 of the last frame decided
	bool sample;
	xr_unordered_map<const R_constant_table*, bool> lod_cache;
	xr_vector<u64> scratch;
};
static R5MdiProbe s_mdi_probe;

//	Decided once per frame, at the first site that asks.
static bool r5_mdi_key_frame()
{
	R5MdiProbe& P = s_mdi_probe;
	if (P.frame_stamp != Device.dwFrame + 1)
	{
		P.frame_stamp = Device.dwFrame + 1;
		P.sample = !P.window_has_key || 0 == (++P.counter & 63u);
		if (P.sample)
		{
			P.window_has_key = true;
			++P.keyframes;
		}
	}
	return P.sample;
}

//	Does this pass bind the cl_LOD ('triLOD') binder? Exactly the constants
//	CBackend::set_Constants hands to a handler on bind, so exactly the passes
//	whose set_LOD writes a per-draw value. One answer per constant table, kept
//	for the report window (a table address can be reused after a level unload).
static bool r5_mdi_table_has_lod(R_constant_table* t)
{
	for (R_constant_table::c_table::iterator c = t->table.begin(); c != t->table.end(); ++c)
	{
		R_constant* Cs = &**c;
		if (Cs && Cs->handler == &binder_LOD)
			return true;
	}
	return false;
}

static bool r5_mdi_pass_has_lod(SPass* p)
{
	R_constant_table* t = p ? p->constants._get() : nullptr;
	if (!t)
		return false;
	xr_unordered_map<const R_constant_table*, bool>::const_iterator it = s_mdi_probe.lod_cache.find(t);
	if (it != s_mdi_probe.lod_cache.end())
		return it->second;
	const bool has = r5_mdi_table_has_lod(t);
	s_mdi_probe.lod_cache.emplace(t, has);
	return has;
}

//	One replay pass of one site. Construct before the draw loop, note() every
//	draw that is really submitted, finish() after the loop (the destructor
//	finishes too, idempotently). With -dxdebug off the constructor decides
//	nothing and note()/finish() are never reached.
struct R5MdiRun
{
	R5MdiSite& S;
	const bool shadow;
	const bool key;
	u64 prev;
	bool have_prev;
	SPass* last_p;
	bool last_p_lod;

	//	`on` false builds an inert run (no key decision, no scratch use): the
	//	caller must then not note() either.
	R5MdiRun(R5MdiSite& s, bool shadow_pass, bool on = true)
	    : S(s), shadow(shadow_pass), key(on && RenderDebug::Enabled() && r5_mdi_key_frame()), prev(0),
	      have_prev(false), last_p(nullptr), last_p_lod(false)
	{
		if (key)
			s_mdi_probe.scratch.clear();
	}
	static u64 mix(u64 h, u64 v)
	{
		h = (h + v) * 0x9E3779B97F4A7C15ull;
		return h ^ (h >> 29);
	}
	void note(dxRender_Visual* V, SPass* p)
	{
		++S.tot;
		const u32 t = V->Type;
		if (MT_TREE_ST == t || MT_TREE_PM == t)
		{
			++S.tree;
			have_prev = false;
			return;
		}
		if (MT_NORMAL != t && MT_PROGRESSIVE != t)
		{
			have_prev = false;
			return;
		}
		if (p != last_p)
		{
			last_p = p;
			last_p_lod = r5_mdi_pass_has_lod(p);
		}
		if (last_p_lod)
		{
			++S.lod;
			have_prev = false;
			return;
		}
		++S.elig;
		if (!key)
			return;
		++S.elig_s;
		Fvisual* F = static_cast<Fvisual*>(V);
		const SGeometry* g = (shadow && F->m_fast) ? F->m_fast->rm_geom._get() : F->rm_geom._get();
		u64 h = mix(0, u64(uintptr_t(p)));
		if (g)
		{
			h = mix(h, u64(uintptr_t(g->vb)));
			h = mix(h, u64(uintptr_t(g->ib)));
			h = mix(h, u64(uintptr_t(g->dcl._get())));
		}
		if (!have_prev || h != prev)
			++S.contig;
		prev = h;
		have_prev = true;
		s_mdi_probe.scratch.push_back(h);
	}
	void finish()
	{
		if (!key)
			return;
		xr_vector<u64>& v = s_mdi_probe.scratch;
		std::sort(v.begin(), v.end());
		S.sorted += u32(std::unique(v.begin(), v.end()) - v.begin());
		v.clear();
	}
	~R5MdiRun() { finish(); }
};

//	5B: grouped (shadow static) replay. The sun-cascade static replay and the
//	frozen local-light replay run the same draws as before, but with
//	r__vk_shadow_mdi != 0 an MT_NORMAL/MT_PROGRESSIVE draw whose pass is
//	depth-only and order-independent is not issued: R5MdiReplay::queue sets the
//	group's element and geometry once (at group start only), resolves the
//	draw's index/vertex ranges without drawing (vk_resolve_draw) and appends
//	them; flush() submits the whole run with ONE PrepareDrawVK
//	(CBackend::RenderGroupVK). Nothing may touch RCache between the group start
//	and its flush except the caller's counters and r5_vk_demand_touch_pass; any
//	draw the replay declines flushes first, so the per-draw path always starts
//	from a clean state. Everything per logical draw (counters, demand stamp,
//	forward_seen) stays in the caller.
enum R5MdiWhy : u8
{
	R5MDI_OK = 0,
	R5MDI_TREE,
	R5MDI_TYPE,
	R5MDI_LOD,
	R5MDI_STATE,
	R5MDI_NOGEOM,
	R5MDI_WHY_COUNT
};

//	Per stats window; reset by r5_mdi_stats_flush. site 0 = sun cascades, 1 = frozen local lights.
struct R5MdiStats
{
	u32 inelig[R5MDI_WHY_COUNT];
	u32 groups[2], draws[2];
	u32 xcheck, xcheck_bad;
	u32 plan_elig, plan_groups, plan_max; // mode 2 census frames: the group plan the cross-check saw
};
static R5MdiStats s_mdi_stats;

//	Mode decided once per frame at the first replay site that asks, plus the
//	per-pass legality memo: last-pass hit first, then a flat vector scanned
//	linearly (tens of distinct passes per frame), cleared each frame with its
//	capacity kept so nothing allocates after warm-up.
struct R5MdiFrame
{
	struct Ent
	{
		SPass* p;
		u8 why;
	};
	u32 stamp = 0; // Device.dwFrame + 1 of the last frame decided
	u8 mode = 0;
	bool xcheck = false; // mode 2 and a census frame: legacy per-draw path + cross-check
	SPass* last_p = nullptr;
	u8 last_why = R5MDI_OK;
	xr_vector<Ent> memo;
};
static R5MdiFrame s_mdi_frame;
static xr_vector<VkDrawArgs> s_mdi_args; // the open group's draws, capacity kept

static const R5MdiFrame& r5_mdi_frame()
{
	R5MdiFrame& F = s_mdi_frame;
	if (F.stamp != Device.dwFrame + 1)
	{
		F.stamp = Device.dwFrame + 1;
		F.mode = u8(r__vk_shadow_mdi);
		F.xcheck = (2 == F.mode) && 0 == (Device.dwFrame & 63u);
		F.last_p = nullptr;
		F.memo.clear();
	}
	return F;
}

//	Pass-level legality: no cl_LOD binder (set_LOD would write a per-draw
//	constant) and an order-independent depth state (z test + write, LESS or
//	LESSEQUAL), so reordering a group cannot change the depth result. A pass
//	with no state at all is ineligible, never assumed legal.
static u8 r5_mdi_pass_why(SPass* p)
{
	if (!p)
		return R5MDI_NOGEOM;
	R5MdiFrame& F = s_mdi_frame;
	if (p == F.last_p)
		return F.last_why;
	u8 why = 0xFFu;
	for (const R5MdiFrame::Ent& e : F.memo)
	{
		if (e.p == p)
		{
			why = e.why;
			break;
		}
	}
	if (0xFFu == why)
	{
		why = R5MDI_OK;
		R_constant_table* t = p->constants._get();
		if (t && r5_mdi_table_has_lod(t))
			why = R5MDI_LOD;
		else
		{
			const SState* ss = p->state._get();
			const vkState* s = ss ? ss->state : nullptr;
			if (!s || !s->z_enable || !s->z_write || (D3DCMP_LESS != s->z_func && D3DCMP_LESSEQUAL != s->z_func))
				why = R5MDI_STATE;
		}
		F.memo.push_back({p, why});
	}
	F.last_p = p;
	F.last_why = why;
	return why;
}

//	The arguments V->Render(LOD) would hand RCache.Render, without drawing.
static void r5_mdi_resolve(dxRender_Visual* V, float LOD, VkDrawArgs& a)
{
	if (MT_PROGRESSIVE == V->Type)
		static_cast<FProgressive*>(V)->vk_resolve_draw(LOD, a.baseV, a.countV, a.startI, a.PC);
	else
		static_cast<Fvisual*>(V)->vk_resolve_draw(LOD, a.baseV, a.countV, a.startI, a.PC);
}

//	rm_geom is a member of IRender_Mesh, which Fvisual (and FProgressive, derived from
//	it) inherits next to dxRender_Visual, so it is not reachable from a dxRender_Visual*.
//	Every caller has already checked V->Type is MT_NORMAL or MT_PROGRESSIVE.
static inline ref_geom& r5_mdi_rm_geom(dxRender_Visual* V)
{
	return static_cast<Fvisual*>(V)->rm_geom;
}

struct R5MdiReplay
{
	bool on; // queue() groups draws (mode != 0, not a cross-check frame)
	bool xcheck; // render() cross-checks eligible draws against vk_resolve_draw
	bool scope_ok; // the open scope has no colour attachment
	const u32 site;
	u64* const ticks; // -dxdebug: the draw-time bucket the end-of-pass flush is added to
	xr_vector<VkDrawArgs>& args;
	SPass* gp;
	const SGeometry* gg;
	SPass* xp; // cross-check frames: the group plan
	const SGeometry* xg;
	u32 xrun;

	R5MdiReplay(u32 site_, u64* flush_ticks)
	    : site(site_), ticks(flush_ticks), args(s_mdi_args), gp(nullptr), gg(nullptr), xp(nullptr),
	      xg(nullptr), xrun(0)
	{
		const R5MdiFrame& F = r5_mdi_frame();
		on = F.mode != 0 && !F.xcheck;
		xcheck = F.xcheck;
		scope_ok = F.mode != 0 && 0 == RenderScopeVK.ColorCount();
		args.clear();
	}
	~R5MdiReplay() { flush(false); }

	u8 classify(dxRender_Visual* V, ShaderElement* E, u32 iPass) const
	{
		const u32 t = V->Type;
		if (MT_TREE_ST == t || MT_TREE_PM == t)
			return R5MDI_TREE;
		if (MT_NORMAL != t && MT_PROGRESSIVE != t)
			return R5MDI_TYPE;
		if (!r5_mdi_rm_geom(V)._get())
			return R5MDI_NOGEOM;
		if (!scope_ok)
			return R5MDI_STATE;
		return r5_mdi_pass_why(E->passes[iPass]._get());
	}

	//	true: the draw was handled (queued, or a degenerate mesh with nothing to
	//	draw). false: the caller runs today's per-draw body; the open group has
	//	been flushed, so RCache is the caller's to change.
	bool queue(dxRender_Visual* V, ShaderElement* E, u32 iPass, float LOD)
	{
		const u8 why = classify(V, E, iPass);
		if (R5MDI_OK != why)
		{
			flush(false);
			++s_mdi_stats.inelig[why];
			return false;
		}
		SPass* p = E->passes[iPass]._get();
		const SGeometry* g = r5_mdi_rm_geom(V)._get();
		if (p != gp || g != gg)
		{
			flush(false);
			RCache.set_Element(E, iPass);
			RCache.set_Geometry(r5_mdi_rm_geom(V));
			gp = p;
			gg = g;
		}
		VkDrawArgs a;
		r5_mdi_resolve(V, LOD, a);
		if (a.PC)
			args.push_back(a);
		return true;
	}

	//	Submit the open group. `timed` only for the end-of-pass call: a flush
	//	reached through queue() is already inside the caller's per-draw span.
	void flush(bool timed)
	{
		gp = nullptr;
		gg = nullptr;
		const u32 n = u32(args.size());
		if (!n)
			return;
		const u64 t0 = (timed && RenderDebug::Enabled()) ? CPU::QPC() : 0;
		u32 sum_verts = 0;
		for (const VkDrawArgs& a : args)
			sum_verts += a.countV;
		RCache.RenderGroupVK(args.data(), n);
		RCache.stat.r.s_static.verts += sum_verts;
		RCache.stat.r.s_static.dips += n;
		++s_mdi_stats.groups[site];
		s_mdi_stats.draws[site] += n;
		args.clear();
		if (timed && RenderDebug::Enabled())
			*ticks += CPU::QPC() - t0;
	}
	void finish() { flush(true); }

	//	The per-draw path's V->Render(LOD). On a mode 2 census frame, eligible
	//	draws are also checked: the (draws, verts, polys) Render really added to
	//	DrawStatsVK must equal what vk_resolve_draw says for the same (V, LOD).
	//	A draws delta of 0 (PrepareDrawVK refused) is skipped.
	void render(dxRender_Visual* V, ShaderElement* E, u32 iPass, float LOD)
	{
		if (!xcheck)
		{
			V->Render(LOD);
			return;
		}
		if (R5MDI_OK != classify(V, E, iPass))
		{
			xp = nullptr;
			xg = nullptr;
			V->Render(LOD);
			return;
		}
		SPass* p = E->passes[iPass]._get();
		const SGeometry* g = r5_mdi_rm_geom(V)._get();
		++s_mdi_stats.plan_elig;
		if (p != xp || g != xg)
		{
			xp = p;
			xg = g;
			xrun = 0;
			++s_mdi_stats.plan_groups;
		}
		if (++xrun > s_mdi_stats.plan_max)
			s_mdi_stats.plan_max = xrun;
		const u32 d0 = DrawStatsVK.draws;
		const u64 v0 = DrawStatsVK.draw_verts;
		const u64 q0 = DrawStatsVK.draw_polys;
		V->Render(LOD);
		if (DrawStatsVK.draws == d0)
			return;
		VkDrawArgs a;
		r5_mdi_resolve(V, LOD, a);
		++s_mdi_stats.xcheck;
		const u32 dd = DrawStatsVK.draws - d0;
		const u64 dv = DrawStatsVK.draw_verts - v0;
		const u64 dq = DrawStatsVK.draw_polys - q0;
		if (1 != dd || dv != u64(a.countV) || dq != u64(a.PC))
		{
			++s_mdi_stats.xcheck_bad;
			if (r5_report_once("VK mdi xcheck: resolve mismatch", 8))
			{
				VkLog(ELogCategory::Gap, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
				    "VK mdi xcheck: visual type %u resolve verts %u polys %u, Render added draws %u verts %llu polys %llu",
				    u32(V->Type), a.countV, a.PC, dd, (unsigned long long)dv, (unsigned long long)dq);
			}
		}
	}
};

//	Re-sorts one local-light static cache slot in place: mdi = (SPass*,
//	SGeometry*, old index), else back to smap_static_collect's (E, iPass, V).
//	The keys and the permutation go through persistent scratch (grown to the
//	largest slot ever sorted, copied back so the slot's own buffer is kept),
//	so nothing allocates after warm-up.
struct R5MdiSortKey
{
	SPass* p;
	const SGeometry* g;
	u32 idx;
};
static void r5_static_cache_resort(xr_vector<CachedStaticCasterDraw>& cache, bool mdi)
{
	if (!mdi)
	{
		std::sort(cache.begin(), cache.end(),
		          [](const CachedStaticCasterDraw& a, const CachedStaticCasterDraw& b)
		          {
			          if (a.E != b.E)
				          return a.E < b.E;
			          if (a.iPass != b.iPass)
				          return a.iPass < b.iPass;
			          return a.V < b.V;
		          });
		return;
	}
	static xr_vector<R5MdiSortKey> keys;
	static xr_vector<CachedStaticCasterDraw> permuted;
	const u32 n = u32(cache.size());
	keys.clear();
	for (u32 i = 0; i < n; ++i)
	{
		const CachedStaticCasterDraw& D = cache[i];
		const u32 t = D.V->Type;
		const SGeometry* g = (MT_NORMAL == t || MT_PROGRESSIVE == t) ? r5_mdi_rm_geom(D.V)._get() : nullptr;
		keys.push_back({D.E->passes[D.iPass]._get(), g, i});
	}
	std::sort(keys.begin(), keys.end(),
	          [](const R5MdiSortKey& a, const R5MdiSortKey& b)
	          {
		          if (a.p != b.p)
			          return a.p < b.p;
		          if (a.g != b.g)
			          return a.g < b.g;
		          return a.idx < b.idx;
	          });
	permuted.clear();
	for (const R5MdiSortKey& k : keys)
		permuted.push_back(cache[k.idx]);
	std::copy(permuted.begin(), permuted.end(), cache.begin());
}

//	'VK mdi probe:' once per window that held a key frame, then reset. tot/
//	elig/tree/lod are per census frame; contig/sorted/elim are per key frame
//	(elim = elig_s - sorted, both per key frame - exactly the draws a key-
//	ordered static MDI would remove on a sampled frame). `other` (type not
//	MDI-capable) is tot - elig - tree - lod.
static void r5_mdi_probe_flush(u32 census_frames)
{
	R5MdiProbe& P = s_mdi_probe;
	if (P.keyframes && census_frames)
	{
		const double f = 1.0 / double(census_frames);
		const double kf = 1.0 / double(P.keyframes);
		const R5MdiSite& n = P.site[0];
		const R5MdiSite& s = P.site[1];
		const R5MdiSite& l = P.site[2];
		const R5MdiSite& r = P.site[3];
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK mdi probe: normal[tot=%.0f elig=%.0f tree=%.0f lod=%.0f contig=%.0f sorted=%.0f elim=%.0f] "
		    "sun[tot=%.0f elig=%.0f contig=%.0f sorted=%.0f elim=%.0f] "
		    "local[tot=%.0f elig=%.0f contig=%.0f sorted=%.0f elim=%.0f] "
		    "rain[tot=%.0f elig=%.0f contig=%.0f sorted=%.0f elim=%.0f] | keyframes=%u elig_s=%.0f/%.0f/%.0f/%.0f",
		    double(n.tot) * f, double(n.elig) * f, double(n.tree) * f, double(n.lod) * f, double(n.contig) * kf,
		    double(n.sorted) * kf, (double(n.elig_s) - double(n.sorted)) * kf, double(s.tot) * f,
		    double(s.elig) * f, double(s.contig) * kf, double(s.sorted) * kf,
		    (double(s.elig_s) - double(s.sorted)) * kf, double(l.tot) * f, double(l.elig) * f,
		    double(l.contig) * kf, double(l.sorted) * kf, (double(l.elig_s) - double(l.sorted)) * kf,
		    double(r.tot) * f, double(r.elig) * f, double(r.contig) * kf, double(r.sorted) * kf,
		    (double(r.elig_s) - double(r.sorted)) * kf, P.keyframes, double(n.elig_s) * kf,
		    double(s.elig_s) * kf, double(l.elig_s) * kf, double(r.elig_s) * kf);
	}
	for (R5MdiSite& x : P.site)
		x = R5MdiSite{};
	P.keyframes = 0;
	P.window_has_key = false;
	P.lod_cache.clear();
}

//	5B: 'VK mdi:' once per window that queued a draw or ran a cross-check, then
//	reset; the vk layer's half comes from vk_mdi_window_take (which also zeroes
//	it, so it is taken every window). Figures are per census frame except the
//	cross-check totals and the ring peak.
static void r5_mdi_stats_flush(u32 census_frames)
{
	R5MdiStats& S = s_mdi_stats;
	VkMdiWindow w;
	vk_mdi_window_take(w);
	if (census_frames && (w.groups || S.xcheck))
	{
		const double f = 1.0 / double(census_frames);
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK mdi: groups=%.0f logical=%.0f indirect=%.0f/%.0f direct=%.0f ring_full=%.0f nofeature=%.0f ring_peak=%u | "
		    "inelig[tree=%.0f type=%.0f lod=%.0f state=%.0f nogeom=%.0f] | sun[g=%.0f d=%.0f] local[g=%.0f d=%.0f] | "
		    "xcheck=%u bad=%u (per census frame; indirect = calls/cmds)",
		    double(w.groups) * f, double(S.draws[0] + S.draws[1]) * f, double(w.indirect_calls) * f,
		    double(w.indirect_cmds) * f, double(w.direct_cmds) * f, double(w.ring_full_groups) * f,
		    double(w.nofeature_groups) * f, w.ring_peak_cmds, double(S.inelig[R5MDI_TREE]) * f,
		    double(S.inelig[R5MDI_TYPE]) * f, double(S.inelig[R5MDI_LOD]) * f, double(S.inelig[R5MDI_STATE]) * f,
		    double(S.inelig[R5MDI_NOGEOM]) * f, double(S.groups[0]) * f, double(S.draws[0]) * f,
		    double(S.groups[1]) * f, double(S.draws[1]) * f, S.xcheck, S.xcheck_bad);
		if (S.plan_elig)
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK mdi plan: xcheck frames eligible=%u planned_groups=%u max_group=%u (window totals)",
			    S.plan_elig, S.plan_groups, S.plan_max);
	}
	S = R5MdiStats{};
}


void CRender::rmNear()
{
	r5_vp_depth_min = 0.f;
	r5_vp_depth_max = 0.02f;
}

void CRender::rmFar()
{
	r5_vp_depth_min = 0.99999f;
	r5_vp_depth_max = 1.f;
}

void CRender::rmNormal()
{
	r5_vp_depth_min = 0.f;
	r5_vp_depth_max = 1.f;
}

//	One cascade's world->shadow-clip transform, ported from R4's ACTUAL anchor
//	chain - R_sun.cpp (render_sun_cascade's Prepass block) + R_sun_support.h
//	(FixedConvexVolume::compute_caster_model_fixed) - not an independent R5
//	heuristic. The previous version anchored the box at `camPos +
//	0.6*radius*camDir`: forward-projected along the CAMERA'S FACING, so a pure
//	yaw with the camera standing still swept that anchor through an arc of
//	radius 0.6*radius (up to 48 m for cascade 2) every frame - the cascade-re-
//	fit-crawl CascadeFitCheck's cold-log read confirmed (0.62/1.26/5.05 m per-
//	cascade centre deltas under rotation). R4 never does this: its anchor is
//	the adapted sun light's OWN position (GetSunPosition() below - camera-
//	origin, pulled back along the FIXED light direction, never the volatile
//	view direction), refined by a geometric alignment shift and a final 4-pixel
//	viewport snap - both functions of the light direction and the actual view
//	frustum shape, never of an arbitrary forward-lean fraction. Conventions
//	ported 1 from R_sun.cpp/R_sun_support.h with R5's own state substituted for
//	R4's `light*`/GMCascade fields: L_pos/L_dir ->
//	GetSunPosition()/GetSunDirection() (r5.cpp already reproduce Light_DB.cpp's
//	AP/AD exactly - camera POSITION only, never camera facing) o.smapsize ->
//	Target->SmapSize() cascade.size -> `full` (ps_ssfx_shadow_cascades.{x,y,z},
//	R4's own cvar - unchanged from before) cascade.rays -> m_sun_rays[cascade]
//	(r5.h) cascade.reset_chain -> `cascade == 0` (see m_sun_rays' r5.h comment
//	for the one sunshafts-driven case this omits) ex_full_inverse ->
//	Device.mInvFullTransform (device.cpp already recomputes this every frame
//	via its own D3DXMatrixInverse call - not duplicated here, the same
//	substitution r5_fluid.cpp's fluid_prepare_render_config already uses)
//	D3DXMatrixInverse -> Fmatrix::invert(a), the affine (4x3) inverse, for
//	cull_xform_inv/m_viewport_inv: no R5/VK source links d3dx9.lib itself
//	(r5_fluid.cpp), and both those matrices ARE affine (ortho*view, and a pure
//	viewport scale+ translate, carry no true projective row) so the affine
//	inverse is exact - matching R4's OWN choice for these same two matrices; it
//	does not call D3DXMatrixInverse for them either.
void CRender::build_sun_xform(u32 cascade)
{
	//	R_sun.cpp's corner/facetable tables, ported verbatim - which frustum
	//	corner pairs (near_p/far edge) form each of the 6 faces of a D3D clip-
	//	space cube, used below to unproject the camera's actual view frustum
	//	into world space for cascade 0's ray seed.
	static const Fvector3 s_corners[8] = {
		{-1, -1, 0}, {-1, -1, +1},
		{-1, +1, +1}, {-1, +1, 0},
		{+1, +1, +1}, {+1, +1, 0},
		{+1, -1, +1}, {+1, -1, 0}
	};
	static const int s_facetable[6][4] = {
		{6, 7, 5, 4}, {1, 0, 7, 6},
		{1, 2, 3, 0}, {3, 2, 4, 5},
		//	Near and far planes
		{0, 3, 5, 7}, {1, 6, 4, 2},
	};
	//	R_sun.cpp's wform, verbatim - homogeneous transform + divide. Local
	//	(not a free function): R_sun.cpp never exposes it via a header, and
	//	this keeps it out of r5.cpp's global namespace.
	auto wform = [](const Fmatrix& m, const Fvector3& v) -> Fvector3
	{
		Fvector4 r;
		r.x = v.x * m._11 + v.y * m._21 + v.z * m._31 + m._41;
		r.y = v.x * m._12 + v.y * m._22 + v.z * m._32 + m._42;
		r.z = v.x * m._13 + v.y * m._23 + v.z * m._33 + m._43;
		r.w = v.x * m._14 + v.y * m._24 + v.z * m._34 + m._44;
		const float invW = 1.0f / r.w;
		return Fvector3().set(r.x * invW, r.y * invW, r.z * invW);
	};

	const float full = (0 == cascade) ? ps_ssfx_shadow_cascades.x
	                 : (1 == cascade) ? ps_ssfx_shadow_cascades.y
	                                  : ps_ssfx_shadow_cascades.z;
	m_smap_radius[cascade] = _max(full, 1.f) * 0.5f;

	//	L_dir/L_pos: R_sun.cpp - built from the adapted sun light's own
	//	position (GetSunPosition), which tracks camera POSITION only,
	//	never facing.
	Fvector L_dir = GetSunDirection();
	Fvector L_pos = GetSunPosition();

	//	R_sun.cpp's fixed light basis: right first (world X, falling back to
	//	world Z only when the light is nearly parallel to X), then up/right re-
	//	orthonormalised from it - not R5's old world-up-first pick. Kept
	//	exactly R4's order/axis choice for 1 parity (the choice cannot itself
	//	move under rotation either way, since L_dir is camera-independent).
	Fvector L_right; L_right.set(1.f, 0.f, 0.f);
	if (_abs(L_right.dotproduct(L_dir)) > .99f)
		L_right.set(0.f, 0.f, 1.f);
	Fvector L_up; L_up.crossproduct(L_dir, L_right); L_up.normalize();
	L_right.crossproduct(L_up, L_dir); L_right.normalize();

	Fmatrix mdir_View, mdir_Project;
	mdir_View.build_camera_dir(L_pos, L_dir, L_up);

	//	R_sun.cpp: distance from the camera to the plane through L_pos
	//	perpendicular to L_dir - always exactly the light's own pull-back (500
	//	m, GetSunPosition's own mad) since L_pos already sits on that plane by
	//	construction; kept as a live classify(), not the literal 500, so it stays
	//	correct if that constant ever moves.
	Fplane light_top_plane;
	light_top_plane.build_unit_normal(L_pos, L_dir);
	const float dist = light_top_plane.classify(Device.vCameraPosition);

	mdir_Project.build_projection_ortho(full, full, 0.1f, dist + full);
	//	Stash the REAL ortho far (was a shared-pullback approximation
	//	before D2; r5_rendertarget.cpp's c_shadow_bias derivation already
	//	assumed this exact `dist + full` form and only approximated it -
	//	see that function's own comment).
	m_smap_far[cascade] = dist + full;

	//	R_sun.cpp: the viewport matrix the 4-pixel snap below projects into,
	//	and its inverse. Both affine (see banner), so the Fmatrix::invert(a)
	//	4x3 fast path is exact for both.
	const u32 smap_px = Target ? Target->SmapSize() : 0;
	const float view_dim = float(smap_px);
	Fmatrix m_viewport = {
		view_dim / 2.f, 0.0f, 0.0f, 0.0f,
		0.0f, -view_dim / 2.f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		view_dim / 2.f, view_dim / 2.f, 0.0f, 1.0f
	};
	Fmatrix m_viewport_inv; m_viewport_inv.invert(m_viewport);

	Fmatrix cull_xform, cull_xform_inv;
	cull_xform.mul(mdir_Project, mdir_View);
	cull_xform_inv.invert(cull_xform);

#ifdef _DEBUG
	using t_cuboid = FixedConvexVolume<true>;
#else
	using t_cuboid = FixedConvexVolume<false>;
#endif
	static t_cuboid light_cuboid;
	light_cuboid.view_frustum_rays.clear();
	//	R_sun.cpp render_sun_cascades(): forces reset_chain true on the FAR
	//	cascade for exactly the frames where need_to_render_sunshafts()
	//	(r4_rendertarget.cpp: advancedpp - always TRUE on R5, r5_stubs.cpp - &&
	//	ps_sunshafts_mode != 0 && intensity > 0.0001) is true, then restores it
	//	afterward - so the far cascade gets a fresh full-frustum fit instead of
	//	cascade 1's chained remainder on exactly the frames a shaft march will
	//	actually read it. R4 saves/restores a stored per-cascade flag around
	//	the whole render_sun_cascades() call; R5 has no stored flag to save
	//	(`reset_chain` is a per-call local below), so the "restore" is implicit
	//	- the next frame's call recomputes `reset_chain` fresh and gets the
	//	normal chained value again when this predicate is false.
	const bool need_shaft_reset = g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv &&
	    (0 != ps_sunshafts_mode) && (g_pGamePersistent->Environment().CurrentEnv->m_fSunShaftsIntensity > 0.0001f);
	const bool reset_chain = (0 == cascade) || (need_shaft_reset && (cascade == R5_SMAP_CASCADES - 1));
	//	Census: the far-cascade override is invisible from the
	//	outside otherwise (no per-cascade state to screenshot), so log the
	//	exact frame it fires.
	if (cascade == R5_SMAP_CASCADES - 1)
	{
		static u32 s_shaft_reset_next = 0;
		if (RenderDebug::Enabled() && r5_throttled(s_shaft_reset_next, 5000))
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sun far-cascade: reset_chain %s (need_shaft_reset %s, ps_sunshafts_mode %u)",
			    reset_chain ? "FORCED (rank-33)" : "chained",
			    need_shaft_reset ? "yes" : "no", ps_sunshafts_mode);
	}
	{
		//	R_sun.cpp: cascade 0 always reseeds its rays fresh from the
		//	camera's actual view frustum corners (unprojected via
		//	Device.mInvFullTransform - the general perspective inverse
		//	device.cpp already maintains, see banner); cascades 1/2 pick up
		//	where the previous cascade's alignment left off
		//	(m_sun_rays[cascade], written by THAT cascade's own call below).
		if (reset_chain)
		{
			for (int p = 0; p < 4; p++)
			{
				Fvector3 near_p = wform(Device.mInvFullTransform, s_corners[s_facetable[4][p]]);
				Fvector3 edge_vec = wform(Device.mInvFullTransform, s_corners[s_facetable[5][p]]);
				edge_vec.sub(near_p);
				edge_vec.normalize();
				light_cuboid.view_frustum_rays.push_back(sun::ray(near_p, edge_vec));
			}
		}
		else
			light_cuboid.view_frustum_rays = m_sun_rays[cascade];

		light_cuboid.view_ray.P = Device.vCameraPosition;
		light_cuboid.view_ray.D = Device.vCameraDirection;
		light_cuboid.light_ray.P = L_pos;
		light_cuboid.light_ray.D = L_dir;
	}

	//	R_sun.cpp: light-space cuboid corners/side-planes, from THIS cascade's
	//	own (pre-shift) cull_xform_inv.
	for (int p = 0; p < 8; p++)
		light_cuboid.light_cuboid_points[p] = wform(cull_xform_inv, s_corners[p]);
	for (int plane = 0; plane < 4; plane++)
		for (int pt = 0; pt < 4; pt++)
			light_cuboid.light_cuboid_polys[plane].points[pt] = s_facetable[plane][pt];

	//	R_sun.cpp/R_sun_support.h: the actual alignment - how far to shift this
	//	fixed-size box so it best covers the view frustum slice, replacing the
	//	old `0.6*radius*camDir` guess with a real geometric fit. `reset_chain`,
	//	computed above.
	xr_vector<Fplane> cull_planes;
	Fvector lightXZshift;
	light_cuboid.compute_caster_model_fixed(cull_planes, lightXZshift, full, reset_chain);

	if (cascade < R5_SMAP_CASCADES - 1)
		m_sun_rays[cascade + 1] = light_cuboid.view_frustum_rays;

	//	R_sun.cpp: rebuild the view (and cull_xform) from the shifted light
	//	position - `translate_light_model` inside compute_caster_model_fixed
	//	already folded the shift into `cull_planes`/`light_ray`, so this
	//	rebuild does not disturb them.
	Fvector cam_shifted = L_pos; cam_shifted.add(lightXZshift);
	mdir_View.identity();
	mdir_View.build_camera_dir(cam_shifted, L_dir, L_up);
	cull_xform.identity();
	cull_xform.mul(mdir_Project, mdir_View);
	cull_xform_inv.invert(cull_xform);

	//	R_sun.cpp: the actual fitted culling frustum (up to 9 planes - 4 light-
	//	cuboid sides, up to 4 view-ray edges, 1 near-clip) replaces the old
	//	6-plane CreateFromMatrix box derived from the final xform - tighter,
	//	matching what R4's own GMCascade.traverse culls against;
	//	testSphere_dirty already handles an arbitrary plane count.
	m_sun_frustum[cascade]._clear();
	for (Fplane& p : cull_planes)
		m_sun_frustum[cascade]._add(p);

	//	R_sun.cpp: the 4-pixel viewport snap, verbatim. Ported because this -
	//	not R5's old world-axis texel floor - is what actually keeps the
	//	rendered box from crawling: it references a WORLD-space point rounded
	//	to a coarse (4 m) grid, not the continuous camera facing, so its result
	//	only changes in discrete steps and only when the camera moves far
	//	enough to cross one.
	{
		Fvector cam_proj = Device.vCameraPosition;
		const float align_aim_step_coef = 4.f;
		cam_proj.set(floorf(cam_proj.x / align_aim_step_coef) + align_aim_step_coef / 2,
		             floorf(cam_proj.y / align_aim_step_coef) + align_aim_step_coef / 2,
		             floorf(cam_proj.z / align_aim_step_coef) + align_aim_step_coef / 2);
		cam_proj.mul(align_aim_step_coef);
		Fvector cam_pixel = wform(cull_xform, cam_proj);
		cam_pixel = wform(m_viewport, cam_pixel);
		Fvector shift_proj = lightXZshift;
		cull_xform.transform_dir(shift_proj);
		m_viewport.transform_dir(shift_proj);

		const float align_granularity = 4.f;
		shift_proj.x = shift_proj.x > 0 ? align_granularity : -align_granularity;
		shift_proj.y = shift_proj.y > 0 ? align_granularity : -align_granularity;
		shift_proj.z = 0;

		cam_pixel.x = cam_pixel.x / align_granularity - floorf(cam_pixel.x / align_granularity);
		cam_pixel.y = cam_pixel.y / align_granularity - floorf(cam_pixel.y / align_granularity);
		cam_pixel.x *= align_granularity;
		cam_pixel.y *= align_granularity;
		cam_pixel.z = 0;

		cam_pixel.sub(shift_proj);

		m_viewport_inv.transform_dir(cam_pixel);
		cull_xform_inv.transform_dir(cam_pixel);
		Fvector diff = cam_pixel;
		const float sign_test = -1.f;
		diff.mul(sign_test);
		Fmatrix adjust;
		adjust.translate(diff);
		cull_xform.mulB_44(adjust);
	}

	m_sun_xform[cascade] = cull_xform;

	//	R4's receiver-side depth remap and TSM bias, re-derived onto a
	//	SEPARATE compare-only matrix - never onto cull_xform/m_sun_xform
	//	itself. R4 renders the shadow map with the RAW, unbiased combine
	//	(R_sun.cpp, RCache.set_xform_project(fuckingsun->X.D.combine)) and
	//	applies this remap ONLY on the receiving side (accum_direct_cascade's
	//	own m_shadow) - the deliberate receiver-bias anti-acne asymmetry. R5 shares
	//	ONE matrix for both roles (render_scene_smap's
	//	RCache.set_xform_project(m_sun_xform[c]) above), so baking the remap
	//	into m_sun_xform[cascade] itself would also rescale/bias what actually
	//	gets rasterized into rt_smap - wrong. m_TexelAdjust's X/Y UV bake
	//	(0.5/-0.5 diag + 0.5 translate) is NOT reproduced here: scene_shadow's
	//	own suv = sc.xy*float2(0.5,-0.5)+0.5 already does it in the shader, so
	//	only the Z row (_33 = fRange) and Z translation (_43 = fBias) need
	//	porting.
	{
		const float depth_scale = (0 == cascade) ? ps_r2_sun_depth_near_scale : ps_r2_sun_depth_far_scale;
		//	R4's CASCADE bias: R_sun.cpp sets cascade.bias = cascade.size *
		//	-0.0000025f and hands it to accum_direct_cascade, which is the only
		//	sun accumulator R_sun.cpp calls. ps_r2_sun_depth_near_bias and
		//	far_bias belong to the pre-cascade accum_direct paths, which the
		//	cascade sun never enters - reading them here biased every receiver
		//	that samples this matrix differently from the mounted sun
		//	accumulation, which already carries the cascade bias. `full` above
		//	is this cascade's extent, R4's cascade.size.
		const float depth_bias = full * -0.0000025f;
		Fmatrix depth_remap;
		depth_remap.identity();
		depth_remap._33 = depth_scale;
		depth_remap._43 = depth_bias;
		//	mul(A,B) applies B first, A second (this file's own established
		//	convention - see cull_xform.mul(mdir_Project, mdir_View) above,
		//	View-before-Project): cull_xform (world->raw NDC) runs first,
		//	depth_remap (the Z scale+bias) second - the exact order R4's
		//	xf_project.mul(m_TexelAdjust, combine) applies.
		m_sun_compare_xform[cascade].mul(depth_remap, cull_xform);
		//	Tsm-bias: R4's SE_SUN_FAR-only nudge, unconditional on o.HW_smap
		//	here - R5's o.HW_smap is TRUE unconditionally (r5_stubs.cpp). R4
		//	folds it in via m_shadow.mulB_44(bias_t) - mulB_44 PREPENDS its
		//	argument (_matrix.h: mulB_44 sets this = B*this, i.e. B runs on the
		//	INPUT before the existing chain), pushing the compare point along
		//	the light direction before the shadow projection itself runs - R4's
		//	L_dir there is view-space (accum_direct_cascade's own
		//	Device.mView.transform_dir); this cascade's own L_dir above
		//	is already WORLD-space, matching m_sun_compare_xform's world-space
		//	input (R5's wp, unlike R4's view-space P).
		if (cascade == R5_SMAP_CASCADES - 1)
		{
			Fvector tsm_offset; tsm_offset.mul(L_dir, ps_r2_sun_tsm_bias);
			Fmatrix bias_t;
			bias_t.translate(tsm_offset);
			m_sun_compare_xform[cascade].mulB_44(bias_t);
		}
	}

	//	(S1) / D2's acceptance instrument: the world point the FINAL (post-
	//	shift, post-snap) cull_xform's clip-space origin maps back to - read
	//	via one more affine invert (cull_xform is ortho*view*translate, still
	//	affine) purely so this delta reflects everything that can move the
	//	rendered box, not just the L_pos+lightXZshift term. Snapshot BEFORE
	//	overwriting the stored value - the delta is against what THIS cascade
	//	held last time this ran, not against itself.
	Fmatrix final_inv; final_inv.invert(cull_xform);
	Fvector center;
	final_inv.transform(center, Fvector().set(0.f, 0.f, 0.f));
	m_smap_center_delta[cascade] = m_smap_center_prev_valid[cascade]
	    ? center.distance_to(m_smap_center_prev[cascade]) : 0.f;
	//	W5-D1: far-cascade refit stability, once per frame (this function runs
	//	once per cascade per frame, see sun_prepare_xforms). The cascade's
	//	own texel is its ortho width over its target width; a -1 delta tells
	//	the probe there was no previous centre to diff against.
	if (RenderDebug::Enabled() && cascade == R5_SMAP_CASCADES - 1)
	{
		const float rt_w = (Target && Target->rt_smap[cascade]) ? float(Target->rt_smap[cascade]->dwWidth)
		                                                         : view_dim;
		r5_sun_probe_c2_stab(reset_chain, m_smap_center_prev_valid[cascade] ? m_smap_center_delta[cascade] : -1.f,
		                     rt_w > 0.f ? full / rt_w : 0.f, L_dir);
	}
	m_smap_center_prev[cascade] = center;
	m_smap_center_prev_valid[cascade] = true;
}

//	The sorted draw loop's own descriptor/state-churn (bind+ lmat+cull, charged
//	PER RUN on d.p!=cur_P) vs real submission (lod+ submit, charged PER DRAW)
//	split - see 'VK draw split:' (CRender:: Render's own census block, below)
//	for what this answers and render_scene_flat's draw loop for where each
//	bucket is charged. Accumulated across the whole 1-second census window,
//	drained/reset by the same report block that drains g_r5_phase_ticks.
//	`-dxdebug` only.
u64 g_draw_split_lod_ticks = 0;
u64 g_draw_split_bind_ticks = 0;
u64 g_draw_split_lmat_ticks = 0;
u64 g_draw_split_cull_ticks = 0;
u64 g_draw_split_submit_ticks = 0;
u32 g_draw_split_draws = 0;
u32 g_draw_split_runs = 0;
u64 g_draw_split_ring_bytes = 0;

//	SmapSplit: gather/cull/resolve/draw/setup breakdown for the shadow-map
//	kinds that share render_smap_static(_cached)/gather_sector_casters -
//	spot (one walk/light), point (one walk/face, six per light) and rain
//	(one walk/frame) - told apart by the ESmapSplitKind (r5.h) threaded
//	through those functions. Sun cascades have no shared caster-walk call
//	(render_scene_smap's own inline sector walk, see g_sun_split_* further
//	down) so they are not indexed here. See 'VK smap split:' (CRender::
//	Render's own census block, below). `-dxdebug` only.
u64 g_smap_split_gather_ticks[SMAP_SPLIT_COUNT] = {};
u64 g_smap_split_cull_ticks[SMAP_SPLIT_COUNT] = {};
u64 g_smap_split_resolve_ticks[SMAP_SPLIT_COUNT] = {};
u64 g_smap_split_draw_ticks[SMAP_SPLIT_COUNT] = {};
u64 g_smap_split_setup_ticks[SMAP_SPLIT_COUNT] = {};
u32 g_smap_split_sectors_reached[SMAP_SPLIT_COUNT] = {};
u32 g_smap_split_gathered[SMAP_SPLIT_COUNT] = {};
u32 g_smap_split_drawn[SMAP_SPLIT_COUNT] = {};
u32 g_smap_split_budget_breaks[SMAP_SPLIT_COUNT] = {};

//	4C-0 frozen-light static-depth cache telemetry ('VK smap frozen:' and
//	'VK smap static casters:' window lines). Pure measurement, `-dxdebug` only,
//	nothing here feeds a rendering or admission decision. 'Frozen' is the
//	predicate render_smap_static_cached itself branches on, per light per slot
//	(slot = point face, spot = 0): m_static_caster_gen == m_sectors_generation
//	&& m_static_caster_frames[slot] >= 32u, sampled AT ENTRY to that call
//	(g_smap_static_was_frozen), before the fresh walk's own post-increment
//	can flip it. _prev_dbg is the slot's m_smap_size before
//	r5_compute_smap_size overwrote it (0 = never computed).
bool g_smap_static_was_frozen = false;
u32 g_smap_size_prev_dbg = 0;
u64 g_smap_dyn_query_ticks_last = 0; // q_frustum span of the last r5_render_smap_dynamic call
u32 g_smap_frz_point_total = 0, g_smap_frz_point_frozen = 0, g_smap_frz_point_dyn0 = 0, g_smap_frz_point_dynN = 0;
u32 g_smap_frz_spot_total = 0, g_smap_frz_spot_frozen = 0, g_smap_frz_spot_dyn0 = 0, g_smap_frz_spot_dynN = 0;
u32 g_smap_frz_static_draws = 0;
u32 g_smap_frz_vtype[5] = {}; // MT_NORMAL(0), MT_LOD(6), MT_TREE_ST(7), MT_TREE_PM(11), other
u32 g_smap_frz_detail_faces = 0;
u32 g_smap_frz_size_changes = 0;
u64 g_smap_face_dynq_ticks = 0; // point-face dynamic bucket, query part
u64 g_smap_face_dynd_ticks = 0; // point-face dynamic bucket, draw + tsh-drain part

//	Multi-pass shadow-element census, per shadow-map kind, incremented in
//	render_smap_static once per element that survives the !E and empty-pass
//	guards and declares MORE THAN ONE pass. Two disjoint buckets, deliberately
//	NOT summed: `strict` is bStrictB2F, where the one-pass bound this walk
//	applies actually changes what goes out (for SMAP_SPLIT_RAIN it is the rain
//	skip that fires instead, so a non-zero strict count there means casters
//	dropped, not clipped); `forward` is the non-strict remainder, which keeps
//	every pass on every path and is here only to answer the separate question
//	of whether ordinary multi-pass shadow elements exist in the corpus at all.
//	Both read zero for a corpus whose shadow elements are all single-pass, and
//	a zero here is a measurement, not an absence of instrumentation.
//	POPULATION: the STATIC caster walk only. The dynamic translucent drain
//	(drain_smap_tsh) applies its own copy of the same one-pass bound and is
//	deliberately NOT counted here, so these are not a per-kind total over
//	everything the bound touches. Printed per frame on the matching
//	'VK smap split:' line as 'static multipass'. `-dxdebug` only.
static u32 s_smap_strict_multipass[SMAP_SPLIT_COUNT] = {};
static u32 s_smap_forward_multipass[SMAP_SPLIT_COUNT] = {};
//	Same pair for the sun cascades, dedicated rather than indexed for the
//	reason g_sun_split_* below is: the cascade walk has no ESmapSplitKind.
//	Summed over all cascades of the frame.
static u32 s_sun_strict_multipass = 0;
static u32 s_sun_forward_multipass = 0;

//	SmapSplit, sun cascades: replaced the former per-visual ScopedStepTick cull
//	bucket - constructed once PER VISUAL PER CASCADE (28,718 visuals x 3
//	cascades ~ 86k RAII objects/frame, ~172k raw CPU::QPC() calls/frame at
//	~20-25ns each, ~3.5-4ms of pure measurement overhead) - with ONE QPC pair
//	per cascade around the WHOLE admission walk (g_sun_split_loop_ticks) plus
//	plain POD counters for what the old per-visual guard used to separate. That
//	overhead ran INSIDE smap_t's own span too (render_scene_smap's wall clock,
//	which feeds R5P_smap - this split's own parent figure), which is why
//	removing it moves the parent, not just the buckets - see 'VK smap split:
//	sun' (this file's census block) for the reconciliation this fixed.
//	gather/setup keep their pre- existing one-QPC-pair-per-cascade shape
//	(O(cascades), never O(visuals)). resolve/draw also keep their own QPC
//	pairs, but only from the point an item has already cleared sector + frustum
//	- bounded by ADMITTED items per cascade (same order as
//	`drawn`, low hundreds on this project), never by the 28,718-visual TESTED
//	count, so their few-hundred QPC pairs/frame stay inside the "couple of
//	pairs per DRAWN caster" ceiling this fix was told to respect. Consequence:
//	g_sun_split_loop_ticks DOUBLE-COUNTS whatever resolve/draw already measured
//	(it wraps the whole iteration, their spans included) - the census block
//	derives the admission-testing cost by SUBTRACTING resolve+draw from
//	loop_ticks instead of adding a fourth timer for it, so the printed SUM
//	never adds the same span twice. "gathered" still has no sun equivalent (the
//	sector walk builds a frustum MAP, not a bounded caster list - every
//	Visuals[] entry is tested against it), unchanged from before.
u64 g_sun_split_gather_ticks = 0;
u64 g_sun_split_loop_ticks = 0;
u64 g_sun_split_resolve_ticks = 0;
u64 g_sun_split_draw_ticks = 0;
u64 g_sun_split_setup_ticks = 0;
//	Summed per-cascade cull CPU time (R5CascadeWork::cpu_ticks): the work the
//	cull does wherever it runs. With workers it overlaps the camera walk, so
//	it is NOT part of the SUM below - it is what the join hides.
u64 g_sun_split_cullcpu_ticks = 0;
u32 g_sun_split_sectors_reached = 0;
u32 g_sun_split_tested = 0;
u32 g_sun_split_rejected_type = 0;
u32 g_sun_split_rejected_no_sector = 0;
u32 g_sun_split_rejected_unreached = 0;
u32 g_sun_split_rejected_frustum = 0;
//	SSA-discard reject counter for the sun cascade's own static leaf (below,
//	render_scene_smap) - same shape as g_spot_smap_static_ssa_rejected/
//	g_point_smap_static_ssa_rejected (this file), one per static-caster kind.
u32 g_sun_split_rejected_ssa = 0;
u32 g_sun_split_resolved = 0;
u32 g_sun_split_drawn = 0;
//	4A-0b: attribution of the sun pass's REMAINDER (smap - gather - setup - loop,
//	the 'remainder' column of 'VK smap split: sun'). The loop bucket wraps only
//	the static replay, so everything below sits in that remainder:
//	  dyn_query   g_SpatialSpace->q_frustum in render_smap_dynamic, per cascade
//	  dyn_render  the renderable_Render loop that follows it (set_Object, the
//	              game's own renderable code, the scope-leak fence)
//	  tsh_drain   the translucent/strict-B2F m_smap_tsh sort + draw + clear
//	  details     the grass/detail hw_Render arm, when it actually fires
//	Two QPC pairs per cascade per bucket, none per object. dyn_casters is the
//	spatial-query result size summed over cascades, dyn_calls the renderable_Render
//	calls; s_sun_dyn_seen collects one pointer per call so the end of the pass can
//	report how many cascades each distinct renderable was rendered into (x1/x2/x3
//	- a renderable at x3 pays for its CalculateBones/draw setup three times).
//	Window counters, printed and zeroed by CRender::Render's census block.
//	`-dxdebug` only; none of it feeds any decision.
static u64 s_sun_dyn_query_ticks = 0;
static u64 s_sun_dyn_render_ticks = 0;
static u64 s_sun_tsh_drain_ticks = 0;
static u64 s_sun_details_ticks = 0;
static u32 s_sun_dyn_casters = 0;
static u32 s_sun_dyn_calls = 0;
static u32 s_sun_tsh_entries = 0;
static u32 s_sun_details_drawn = 0;
static u32 s_sun_dyn_mult[R5_SMAP_CASCADES + 1] = {};
static xr_vector<IRenderable*> s_sun_dyn_seen;

//	4A-0b: per-spot fixed-cost split for render_spot_smap, window counters.
//	  prep      build_spot_xform + ensure_spot_smap_size (before the scope opens)
//	  static    render_smap_static_cached, whole call (its internal split is the
//	            gather/cull/resolve/draw/setup columns of 'VK smap split: spot')
//	  dyn       r5_render_smap_dynamic + drain_smap_tsh (same span the existing
//	            draw column already contains)
//	  detail    r5_render_spot_smap_detail
//	  total     the whole render_spot_smap call; the scope-open span is the
//	            existing g_smap_split_setup_ticks[SMAP_SPLIT_SPOT]
//	`total` minus (prep + setup + static + dyn + detail) is the epilogue and any
//	untimed gap. Per spot, fixed = prep + setup (+ epilogue), draw = static + dyn
//	+ detail. `-dxdebug` only.
static u64 s_spot_prep_ticks = 0;
static u64 s_spot_static_ticks = 0;
static u64 s_spot_dyn_ticks = 0;
static u64 s_spot_detail_ticks = 0;
static u64 s_spot_total_ticks = 0;
static u32 s_spot_lights = 0;
static u32 s_spot_zero_draw = 0;

//	3A-4: the sun cascades' pure-CPU half (cull) split from their GPU half
//	(replay), so the cull can run concurrently. Shared-state hazards and their
//	handling (all seven from the Wave 3 spec):
//	 1. TraverseSectors debug globals (g_traverse_dbg_*): moved out of
//	    TraverseSectors into R5_TraverseReport; callers invoke it serially after
//	    the join (r5_sectors.cpp).
//	 2. CRender::phase read by rimp_select_sh_static: the cull resolves
//	    V->shader->E[SE_R2_SHADOW] directly - exactly what that function returns
//	    under PHASE_SMAP - and never reads `phase`.
//	 3. CFrustum::testSAABB/testSphere_dirty take a non-const Fvector&: every call
//	    tests a stack copy of V->vis.sphere.P, never the shared field.
//	 4. r5_vk_demand_touch_pass (non-atomic CTexture::vk_demand_*): runs ONLY in
//	    render_scene_smap's serial replay, never in sun_cascade_collect.
//	 5. render_smap_dynamic (val_pObject, m_smap_tsh, CalculateBones,
//	    s_dyn_casters): untouched, stays serial on the render thread inside each
//	    cascade's open scope.
//	 6. g_sun_split_*, s_sun_*_multipass, flora_smap_* and the smap_* totals:
//	    the cull accumulates into its own R5CascadeWork::n and
//	    render_scene_smap reduces them serially after the join.
//	 7. build_sun_xform (chains m_sun_rays, m_smap_center_prev, static
//	    light_cuboid): sun_prepare_xforms runs it for c = 0..2 serially BEFORE any
//	    task is spawned.
//	No RCache or Vulkan call exists on a worker: the cull reads Visuals[],
//	the per-level walk tables, m_sun_frustum/m_sun_xform and Device camera
//	fields, all fixed for the frame, and writes only its own R5CascadeWork.
void CRender::sun_prepare_xforms()
{
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
		build_sun_xform(c);
	//	R4's cull_COP, a quantity built for the cascade cull alone (NOT
	//	GetSunPosition()) - see render_scene_smap's own comment on why the
	//	pullback is 1200 m.
	m_sun_cull_cop = Fvector().mad(Device.vCameraPosition, GetSunDirection(), -1200.f);
	m_sun_xforms_ready = true;
}

bool CRender::walk_tables_ready() const
{
	return m_lod_owner_level == (void*)g_pGameLevel && m_walk_child_begin.size() == Visuals.size() + 1 &&
		m_walk_sector_root.size() == m_sectors.size();
}

void CRender::sun_cull_join()
{
	if (!m_sun_cull_pending)
		return;
	m_smap_tasks.wait();
	m_sun_cull_pending = false;
	m_sun_cull_collected = true;
}

void CRender::sun_cull_begin()
{
	m_sun_cull_pending = false;
	m_sun_cull_collected = false;
	m_sun_xforms_ready = false;
	//	Same gates render_scene_smap opens with: nothing is spawned for a frame
	//	that will record no cascade work.
	extern int r__vkdebug_smap;
	if (!r__vkdebug_smap || !m_bSUN)
		return;
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
		if (!Target->rt_smap[c])
			return; // render_scene_smap terminates on this, nothing to prepare
	sun_prepare_xforms();
	if (!r__vk_mt_smap_cull)
		return;
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
	{
		m_sun_work[c].verify = m_walk_verify_frame;
		m_smap_tasks.run([this, c]() { sun_cascade_collect(c, m_sun_work[c]); });
	}
	m_sun_cull_pending = true;
}

void CRender::sun_cascade_collect(u32 c, R5CascadeWork& W) const
{
	//	Worker wall time feeds only the -dxdebug cull census (g_sun_split_cullcpu_ticks).
	const bool dbg = RenderDebug::Enabled();
	const u64 t0 = dbg ? CPU::QPC() : 0;
	W.n = R5CascadeWork::Counters{};
	W.draws.clear();
	W.cand.clear();
	W.cand_alt.clear();
	W.verify_only_hier = W.verify_only_legacy = 0;
	W.sectors_visited_cb = 0;
	W.trav = SectorTraverseStats{};
	W.frustums.reset(m_sectors.size());

	//	Per-cascade sector traversal from pOutdoorSector with clipped frustums
	//	(R_sun.cpp's cascade.GMCascade.traverse), options 0 - see
	//	render_scene_smap's comment above its call for the vBase/xform choice.
	struct VisitCount
	{
		u32* count;
		void on_sector(CSector_R5*) { ++*count; }
	} visit_count{&W.sectors_visited_cb};
	TraverseSectors(pOutdoorSector, m_sun_frustum[c], m_sun_cull_cop, m_sun_xform[c],
	                xr_make_delegate(&visit_count, &VisitCount::on_sector), &W.trav, 0, nullptr, &W.frustums);

	const bool tables = walk_tables_ready();
	const bool use_hier = r__vk_walk_hier && tables;
	W.used_hier = use_hier;
	const u32 castable_total = u32(m_sun_castable.size());
	//	5B: read once so the entries' geom and the comparator agree.
	const bool mdi = 0 != r__vk_shadow_mdi;

	//	Hierarchical walk (3A-3): reached sector roots, per-node frustum with
	//	mask propagation, no HOM. Ascending order so the admission loop below
	//	visits candidates in the same order the flat m_sun_castable scan did.
	auto run_hier = [&](xr_vector<u32>& out)
	{
		out.clear();
		W.scratch.begin(Visuals.size());
		R5StaticWalk walk{Visuals, m_walk_child_begin, m_walk_children, W.scratch, out, true, nullptr,
		                  Device.vCameraPosition};
		walk.run(W.frustums, m_walk_sector_root);
		std::sort(out.begin(), out.end());
	};

	//	Legacy flat scan: m_sun_castable against the owning sector's reached
	//	frustums (last-write-wins m_sector_owner). `cnt` non-null only when
	//	this list is the one that drives the draw, so a verify frame does not
	//	count the two walks twice.
	auto run_legacy = [&](xr_vector<u32>& out, R5CascadeWork::Counters* cnt)
	{
		out.clear();
		for (u32 ci = 0; ci < castable_total; ++ci)
		{
			const u32 vi = m_sun_castable[ci];
			dxRender_Visual* V = Visuals[vi];
			const bool is_flora = (MT_TREE_ST == V->Type || MT_TREE_PM == V->Type);
			if (cnt)
			{
				++cnt->considered;
				if (is_flora)
					++cnt->flora_considered;
			}
			CSector_R5* owner = (vi < m_sector_owner.size()) ? m_sector_owner[vi] : nullptr;
			if (!owner)
			{
				if (cnt)
				{
					++cnt->no_sector;
					if (is_flora)
						++cnt->flora_no_sector;
				}
				continue;
			}
			const xr_vector<CFrustum>* reached = W.frustums.frustums_of(owner);
			if (!reached)
			{
				if (cnt)
				{
					++cnt->unreached;
					if (is_flora)
						++cnt->flora_unreached;
				}
				continue;
			}
			bool admitted = false;
			for (const CFrustum& fr : *reached)
			{
				u32 mask = fr.getMask();
				Fvector centre = V->vis.sphere.P;
				if (fcvNone != fr.testSAABB(centre, V->vis.sphere.R, V->vis.box.data(), mask))
				{
					admitted = true;
					break;
				}
			}
			if (!admitted)
			{
				if (cnt)
				{
					++cnt->frustum_culled;
					if (is_flora)
						++cnt->flora_frustum;
				}
				continue;
			}
			out.push_back(vi);
		}
	};

	if (W.verify && tables)
	{
		//	Parity self-check: both walks over this cascade's own frustums.
		xr_vector<u32>& hier_set = use_hier ? W.cand : W.cand_alt;
		xr_vector<u32>& legacy_set = use_hier ? W.cand_alt : W.cand;
		run_hier(hier_set);
		run_legacy(legacy_set, use_hier ? nullptr : &W.n);
		r5_diff_sorted(hier_set, legacy_set, W.verify_only_hier, W.verify_only_legacy, W.verify_sample_hier,
		               W.verify_sample_legacy, 8);
	}
	else if (use_hier)
		run_hier(W.cand);
	else
		run_legacy(W.cand, &W.n);

	if (use_hier)
	{
		//	The hierarchical walk prunes whole subtrees, so the per-reason
		//	reject split of the flat scan does not exist: `considered` keeps
		//	the flat scan's denominator (every castable) and everything the walk
		//	did not admit reads as frustum-culled.
		W.n.considered = castable_total;
		W.n.frustum_culled = castable_total - _min(castable_total, u32(W.cand.size()));
		for (u32 vi : W.cand)
		{
			const dxRender_Visual* V = Visuals[vi];
			if (MT_TREE_ST == V->Type || MT_TREE_PM == V->Type)
				++W.n.flora_considered;
		}
	}

	//	Admission resolve over the walk's output - the flat loop's post-frustum
	//	half verbatim (r_dsgraph_insert_static's SSA gate, element select,
	//	pass bound), with the shadow element taken directly (hazard 2).
	for (u32 vi : W.cand)
	{
		dxRender_Visual* V = Visuals[vi];
		const bool is_flora = (MT_TREE_ST == V->Type || MT_TREE_PM == V->Type);
		//	Distance from the camera, not the light: it is what the element
		//	selector means by distance, and the shadow arm ignores it anyway.
		const float distSQ = Device.vCameraPosition.distance_to_sqr(V->vis.sphere.P) + EPS;
		const float ssa = V->vis.sphere.R * V->vis.sphere.R / distSQ;

		//	R4 parity gate, r_dsgraph_insert_static verbatim: same exemption,
		//	hard cutoff then hash-weighted gradient fade as the spot/point/rain
		//	walks (apply_ssa_discard in render_smap_static).
		{
			const ShaderElement* sh_d = V->shader->E[4]._get();
			const bool exempt =
			    V->flags.test(IRenderVisualFlags::eIgnoreOptimization) || (sh_d && sh_d->flags.bEmissive);
			if (!exempt)
			{
				bool reject = ssa < r_ssaDISCARD;
				if (!reject)
				{
					const float fade_start = r_ssaDISCARD * ps_r__ssaDISCARD_fade_k;
					if (ssa < fade_start)
					{
						const float survival = (ssa - r_ssaDISCARD) / (fade_start - r_ssaDISCARD);
						const float val = GetFvectorHash(V->vis.sphere.P) * (1.f / 4294967296.f);
						reject = val > _powf(survival, ps_r__ssaDISCARD_exp);
					}
				}
				if (reject)
				{
					++W.n.ssa_rejected;
					if (is_flora)
						++W.n.flora_ssa;
					continue;
				}
			}
		}

		ShaderElement* E = V->shader->E[SE_R2_SHADOW]._get();
		if (!E)
		{
			++W.n.no_element;
			if (is_flora)
				++W.n.flora_no_element;
			continue;
		}
		++W.n.resolved;
		if (is_flora)
			++W.n.flora_admitted;

		//	R4 renders its priority-0 and forward shadow buckets through the
		//	same per-pass graph as the scene, so a multi-pass element draws every
		//	pass; a strict-B2F leaf is the exception - one pass, reached through
		//	set_Element's default pass argument (r_dsgraph_render_sorted). Null
		//	passes are skipped at replay: set_Element early-returns and the
		//	draw would go out with stale state. A passless element yields a
		//	zero bound.
		const u32 passes = E->passes.empty() ? 0u : (E->flags.bStrictB2F ? 1u : u32(E->passes.size()));
		if (RenderDebug::Enabled() && E->passes.size() > 1)
		{
			if (E->flags.bStrictB2F)
				++W.n.strict_multipass;
			else
				++W.n.forward_multipass;
		}
		const float LOD = calcLOD(ssa, V->vis.sphere.R);
		//	One entry per non-null pass (see R5SunDraw). geom only feeds the
		//	r__vk_shadow_mdi comparator below; null for types the grouped replay
		//	never queues.
		const SGeometry* geom = (mdi && (MT_NORMAL == V->Type || MT_PROGRESSIVE == V->Type)) ? r5_mdi_rm_geom(V)._get() : nullptr;
		for (u32 iPass = 0; iPass < passes; ++iPass)
		{
			SPass* pass = E->passes[iPass]._get();
			if (!pass)
				continue;
			W.draws.push_back({V, E, pass, geom, ssa, LOD, iPass, vi});
		}
	}

	//	Replay order, total in both modes so r__vk_mt_smap_cull 0 and 1 agree.
	//	Default: by element, then visual index, then pass - the order the
	//	per-element replay loop always drew in. r__vk_shadow_mdi: by (pass,
	//	geometry) so each pair is one contiguous group; the shadow passes are
	//	depth-only and order-independent (see R5MdiReplay).
	if (mdi)
		std::sort(W.draws.begin(), W.draws.end(),
		          [](const R5SunDraw& a, const R5SunDraw& b)
		          {
			          if (a.pass != b.pass)
				          return a.pass < b.pass;
			          if (a.geom != b.geom)
				          return a.geom < b.geom;
			          if (a.vi != b.vi)
				          return a.vi < b.vi;
			          return a.iPass < b.iPass;
		          });
	else
		std::sort(W.draws.begin(), W.draws.end(),
		          [](const R5SunDraw& a, const R5SunDraw& b)
		          {
			          if (a.E != b.E)
				          return a.E < b.E;
			          if (a.vi != b.vi)
				          return a.vi < b.vi;
			          return a.iPass < b.iPass;
		          });

	W.cpu_ticks = dbg ? CPU::QPC() - t0 : 0;
}
//	Depth-only walk from the sun. rimp_select_sh_static already hands back
//	SE_R2_SHADOW for any phase that is not PHASE_NORMAL, so the only thing this
//	changes is the camera and the target.
void CRender::render_scene_smap()
{
	//	3A-4: the cascade culls may have been running since render_scene_flat
	//	(sun_cull_begin). Always joined first, ahead of every early return, so a
	//	worker never outlives the frame that spawned it. The wait (normally
	//	zero: the culls overlap the camera walk) is charged to this pass.
	//	The join wait is charged to this pass's phase-census slot only; nothing
	//	but the -dxdebug census reads it.
	const u64 sun_join_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	sun_cull_join();
	const u64 sun_join_ticks = RenderDebug::Enabled() ? CPU::QPC() - sun_join_t0 : 0;

	//	Assume nothing until a draw has actually landed. The scope's clear is
	//	consumed by the first draw, so a pass that draws nothing leaves rt_smap
	//	holding undefined depth - and depth reading as 0 shadows every pixel in
	//	the world. Same trap rt_Distort had.
	m_smap_active_mask = 0;
	//	Diagnostic skip so this pass's cost stays attributable. Default is on;
	//	see the note in xrRender_console.cpp for why it exists.
	extern int r__vkdebug_smap;
	if (!r__vkdebug_smap)
		return;
	//	R2_sun 0 (or any other reason IsSun() reads false this frame) must
	//	record no cascade work. The mask reset above already leaves
	//	m_smap_active_mask at 0, so nothing downstream reads a stale cascade -
	//	r5_set_scene_shadow_constants zero-matrices every cascade and short-
	//	circuits c_shadow on an empty mask, and phase_volumetric_sun gates on
	//	the same mask bit (both verified by reading, r5_rendertarget.cpp).
	if (!m_bSUN)
		return;
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
	{
		if (!Target->rt_smap[c])
			Debug.do_exit(make_string("VK sun shadow cascade %u target unavailable - required map has no recovery path.", c));
	}

	CTimer smap_t;
	if (RenderDebug::Enabled())
		smap_t.Start();
	u32 smap_draws = 0;
	u32 smap_considered = 0;
	u32 smap_frustum_culled = 0;
	u32 smap_ssa_rejected = 0;
	u32 smap_dyn_considered = 0;
	u32 smap_detail_cascades = 0;
	u32 smap_tsh_draws = 0;
	//	StaticLodDivergence population census, this walk's half - see the
	//	print site (this function's RenderDebug::Enabled() report block) for the full
	//	rationale. Local, reset every call like the counters above.
	u32 static_smap_ssa_hist[8] = {};
	u32 static_smap_lod_hist[4] = {};
	m_smap_dyn_draws = 0;
	//	Sun-cascade flora census (RenderDebug::Enabled()-gated report at this function's
	//	tail): separate from render_scene_flat's own flora_* counters - this
	//	walk is a DIFFERENT admission path (m_sun_castable, no shared caster-
	//	list function per this file's own header comment above) that ALSO
	//	calls V->Render(LOD) on every admitted MT_TREE_ST/MT_TREE_PM caster,
	//	incrementing the SAME RCache.stat.r.s_flora accumulator the rs_stats
	//	FLORA line reads - once per sun cascade a tree is admitted into, not
	//	once per frame. Summed across all cascades this call runs (the
	//	per-cascade loop below), NOT reset per cascade, so the printed totals
	//	are this frame's whole-sun-pass flora contribution.
	u32 flora_smap_considered = 0, flora_smap_admitted = 0, flora_smap_rej_no_sector = 0,
	    flora_smap_rej_unreached = 0, flora_smap_rej_frustum = 0, flora_smap_rej_ssa = 0,
	flora_smap_rej_no_element = 0;

	const u32 saved = phase;
	phase = PHASE_SMAP;
	//	4A-0b: this frame's per-renderable cascade multiplicity starts empty.
	if (RenderDebug::Enabled())
		s_sun_dyn_seen.clear();

	//	Fix (RevSectorPost re-triage): R4's per-cascade portal walk
	//	(R_sun.cpp's `cascade.GMCascade.traverse(pOutdoorSector, cascade.
	//	cull_frustum, cascade.cull_COP, cascade.cull_xform)`) seeds vBase with
	//	`cull_COP` - R_sun.cpp's `cull_COP.mad(Device. vCameraPosition,
	//	fuckingsun->direction, -tweak_COP_initial_offs)`,
	//	`tweak_COP_initial_offs = 1200.f` - a quantity BUILT FOR this cull test
	//	alone, computed fresh every render_forward call and never stored on the
	//	light. This is NOT GetSunPosition()/L_pos: that is
	//	`fuckingsun->position`, Light_DB.cpp's AP/OP, pulled back only 500m for
	//	the light's own basis/xform math - a different R4 quantity the cascade
	//	cull walk never reads. Reusing GetSunPosition() here (500m) made R5's
	//	portal-derived cascade frustums measurably wider than R4's own 1200m
	//	cone, admitting geometry behind portals R4's narrower cone rejects -
	//	fail-open (can only over-admit, matches the mandate's allowance), but
	//	an unforced divergence from evidence this file already cites correctly
	//	elsewhere, so matched exactly rather than documented as a deviation.
	//	GetSunDirection() already reproduces fuckingsun-> direction 1 (this
	//	file's own GetSunDirection comment) - only the pullback distance
	//	differs from GetSunPosition(), hence a second, separate mad rather than
	//	a shared helper the light-position call sites would be wrong to reuse.
	//	Computed by sun_prepare_xforms (hazard 7: build_sun_xform for ALL cascades,
	//	serially, before any cull runs), either at render_scene_flat's
	//	sun_cull_begin or right here when nothing was spawned.
	if (!m_sun_xforms_ready)
		sun_prepare_xforms();
	m_sun_xforms_ready = false;
	const Fvector sun_cull_cop = m_sun_cull_cop;
	if (RenderDebug::Enabled())
		g_sun_split_gather_ticks += sun_join_ticks;

	//	Near to far. Each cascade is its own square box and its own map, so the
	//	near one spends all 2048 texels on 40 m instead of 160 - which is the
	//	whole point: one cascade over the full range is 7.8 cm per texel
	//	everywhere, and that is what read as blocky.
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
	{
		//	SmapSplit setup bucket: per-cascade depth-clear scope open (armed,
		const u32 cascade_overflow_before = ConstantRingVK.overflows_total;
		//	not necessarily consumed - see the comment two lines down) plus
		//	the three xform uploads, mirroring render_point_smap's own
		//	'scope' bucket (g_smap_face_scope_ticks) for the same span.
		const u64 sun_setup_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
		Target->phase_smap_begin(c);
		//	Open the scope NOW, not at the first draw: a cascade whose walks draw
		//	nothing - routine for cascade 2 in heavy scenes, where no caster
		//	draws, would otherwise never consume the staged clear. Two
		//	failures ride on that: the composite samples this map
		//	unconditionally and would read the PREVIOUS frame's depth, and the
		//	armed clear flags would survive to whatever scope opened next. The
		//	load op does the work; no draw is required. R4 clears its smap
		//	surface unconditionally per cascade for the same reason.
		RCache.set_RT_apply();
		RCache.set_xform_world(Fidentity);
		RCache.set_xform_view(Fidentity);
		RCache.set_xform_project(m_sun_xform[c]);
		if (RenderDebug::Enabled())
		{
			const u64 setup_dt = CPU::QPC() - sun_setup_t0;
			g_sun_split_setup_ticks += setup_dt;
			s_sun_probe.w.setup_t[c] += setup_dt;
		}

		//	(S1): per-cascade instrumentation base.
		//	considered/frustum_culled/draws below are shared counters
		//	accumulated across all three cascades (unchanged, pre-existing);
		//	this cascade's own slice is that counter's value here versus its
		//	value where the throttled report line below reads it - no new
		//	increment site, no behavioural change.
		const u32 cascade_considered_before = smap_considered;
		//	Per-cascade sector-rejection tallies, read by the -dxdebug report
		//	at the end of this cascade's visual loop below.
		u32 smap_no_sector = 0, smap_sector_unreached = 0;
		const u32 cascade_culled_before = smap_frustum_culled;
		const u32 cascade_ssa_rejected_before = smap_ssa_rejected;
		const u32 cascade_draws_before = smap_draws;

		//	Per-cascade portal traversal from pOutdoorSector with clipped
		//	frustums (R_sun.cpp's `cascade.GMCascade.traverse(pOutdoorSector,
		//	cascade.cull_frustum, cascade.cull_COP, cascade.cull_xform)`) plus the
		//	static caster cull and resolve: all of it is sun_cascade_collect
		//	(above), pure CPU. vBase/mFullXFORM are sun_cull_cop (see its own
		//	comment for why that is NOT GetSunPosition())/m_sun_xform[c], R4's
		//	cull_COP/cull_xform counterparts; options=0, GMCascade's own
		//	construction - no HOM/SSA/FADE for the sun walk. A sector reached by
		//	the CAMERA's portal walk is not necessarily reached by the SUN's
		//	(different seed, different frustum), so each cascade carries its OWN
		//	R5_SectorFrustums. Either a worker already produced W (spawned at
		//	render_scene_flat, joined at the top of this function) or it runs
		//	inline right here (r__vk_mt_smap_cull 0) - the same function, so the
		//	two modes produce identical caster lists.
		R5CascadeWork& W = m_sun_work[c];
		if (!m_sun_cull_collected)
		{
			W.verify = m_walk_verify_frame;
			//	SmapSplit gather bucket. With the cull on workers this bucket is
			//	only the render thread's wait at the join (the cull's own CPU
			//	time is W.cpu_ticks, overlapped with the camera walk), so SUM
			//	cannot exceed the parent pass; inline it is the whole cull.
			const u64 sun_gather_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
			sun_cascade_collect(c, W);
			if (RenderDebug::Enabled())
				g_sun_split_gather_ticks += CPU::QPC() - sun_gather_t0;
		}
		const SectorTraverseStats& sun_walk_stats = W.trav;
		const u32 sun_sectors_reached = W.sectors_visited_cb;
		if (RenderDebug::Enabled())
			g_sun_split_sectors_reached += sun_walk_stats.sectors_visited;

		//	Serial reduction (hazard 6) of everything the cull counted.
		smap_considered += W.n.considered;
		smap_no_sector += W.n.no_sector;
		smap_sector_unreached += W.n.unreached;
		smap_frustum_culled += W.n.frustum_culled;
		smap_ssa_rejected += W.n.ssa_rejected;
		flora_smap_considered += W.n.flora_considered;
		flora_smap_admitted += W.n.flora_admitted;
		flora_smap_rej_no_sector += W.n.flora_no_sector;
		flora_smap_rej_unreached += W.n.flora_unreached;
		flora_smap_rej_frustum += W.n.flora_frustum;
		flora_smap_rej_ssa += W.n.flora_ssa;
		flora_smap_rej_no_element += W.n.flora_no_element;
		if (RenderDebug::Enabled())
		{
			g_sun_split_cullcpu_ticks += W.cpu_ticks;
			R5_TraverseReport(pOutdoorSector, sun_cull_cop, 0, sun_walk_stats);
			g_sun_split_tested += W.n.considered;
			g_sun_split_rejected_no_sector += W.n.no_sector;
			g_sun_split_rejected_unreached += W.n.unreached;
			g_sun_split_rejected_frustum += W.n.frustum_culled;
			g_sun_split_rejected_ssa += W.n.ssa_rejected;
			g_sun_split_resolved += W.n.resolved;
			s_sun_strict_multipass += W.n.strict_multipass;
			s_sun_forward_multipass += W.n.forward_multipass;
		}
		if (W.verify)
		{
			r5_walk_verify_log("sun cascade", c, W.used_hier, W.cand.size(), W.cand_alt.size(),
			                   W.verify_only_hier, W.verify_only_legacy, W.verify_sample_hier,
			                   W.verify_sample_legacy, Visuals);
			if (RenderDebug::Enabled())
			{
				//	3A-3d: why-lines + window histogram over this cascade's own
				//	frustums (W.frustums is intact until the next frame's cull).
				const xr_vector<u32>& hier_set = W.used_hier ? W.cand : W.cand_alt;
				const xr_vector<u32>& legacy_set = W.used_hier ? W.cand_alt : W.cand;
				R5HierWhy sun_why;
				R5HierExplain ex(Visuals, m_walk_child_begin, m_walk_children, sun_why, true, nullptr,
				                 Device.vCameraPosition);
				ex.run(W.frustums, m_walk_sector_root);
				++g_r5_why.explain_walks[1];
				g_r5_why.explain_mismatch[1] += ex.mismatch_vs(hier_set);
				const R5LegacyCtx lc{Visuals, m_sector_owner, m_lod_owner, m_lod_parent_of, W.frustums, true,
				                     Device.vCameraPosition};
				r5_walk_why_report("sun cascade", c, false, hier_set, legacy_set, sun_why, lc);
				if (u32(R5_SMAP_CASCADES) - 1 == c && 0 == r__vk_walk_verify)
					r5_walk_why_summary(false, nullptr);
			}
		}

		if (RenderDebug::Enabled())
		{
			//	Fix (RevSectorPost re-triage): was a single function-scope
			//	static shared by all three cascade iterations of the SAME frame
			//	- cascade 0 always ran first and consumed the 10s window on
			//	every report, so cascades 1 and 2 never printed, defeating this
			//	port's own stated operator verification ("confirm 'reached' >
			//	1... per cascade"). Keyed per cascade, same shape
			//	s_cascade_next below already uses for the identical reason.
			static u32 s_sun_sector_next[R5_SMAP_CASCADES] = {};
			if (r5_throttled(s_sun_sector_next[c], 10000))
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sun sectors: cascade %u seed %p reached %u (visitor %u), "
				    "portals clipped %u, depth %u",
				    c, pOutdoorSector, sun_walk_stats.sectors_visited, sun_sectors_reached,
				    sun_walk_stats.portals_clipped, sun_walk_stats.max_depth);
		}

		//	Serial replay of the cascade's cull output: every RCache /
		//	Vulkan call, the demand stamp (hazard 4) and each V->Render stay
		//	on the render thread, in the cascade's open scope. ONE QPC pair for
		//	the whole replay (g_sun_split_loop_ticks) plus one per drawn item
		//	for the draw bucket - bounded by ADMITTED items per cascade (low
		//	hundreds), never by the castable count. loop_ticks still wraps the
		//	draw ticks, so the census derives its `cull~` remainder by
		//	subtracting them (see g_sun_split_loop_ticks' declaration); resolve
		//	is now part of the cull and reads 0 here.
		const u64 sun_loop_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
		//	W5-D1: shadow-prep churn snapshot around this cascade's static
		//	replay, the projected-texel scale (target texels per world unit:
		//	target width / the cascade's ortho width, 2*m_smap_radius, which
		//	build_sun_xform fitted) and the element-run cache for the
		//	aref/opaque split. C0 is not histogrammed (the spec's small-caster
		//	probe is C1/C2).
		R5SunPrepSnap probe_prep0 = {};
		float probe_inv_texel = 0.f;
		ShaderElement* probe_last_E = nullptr;
		u32 probe_aref_mask = 0;
		if (RenderDebug::Enabled())
		{
			probe_prep0 = r5_sun_prep_snap();
			if (c > 0)
				probe_inv_texel = float(Target->rt_smap[c]->dwWidth) / (2.f * m_smap_radius[c]);
		}
		//	W5-D4: this cascade's static replay is one pass for the MDI probe.
		R5MdiRun probe_mdi(s_mdi_probe.site[1], true);
		//	5B: grouped submission when r__vk_shadow_mdi != 0 (see R5MdiReplay);
		//	with it 0 replay.on is false and every draw takes the per-draw body.
		R5MdiReplay replay(0, &g_sun_split_draw_ticks);
		//	W.draws holds one entry per (visual, pass), so every counter below
		//	is still incremented once per logical draw.
		for (const R5SunDraw& D : W.draws)
		{
			const bool is_flora = (MT_TREE_ST == D.V->Type || MT_TREE_PM == D.V->Type);
			const u64 sun_draw_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
			if (RenderDebug::Enabled())
			{
				//	Per VISUAL, not per draw: counted at the visual's first
				//	drawable pass (a visual with no drawable pass has no entry
				//	and is not counted here).
				bool first_pass = true;
				for (u32 ip = 0; ip < D.iPass; ++ip)
				{
					if (D.E->passes[ip] != nullptr)
					{
						first_pass = false;
						break;
					}
				}
				if (c > 0 && first_pass)
				{
					if (is_flora)
						++s_sun_probe.w.flora[c];
					else
					{
						const float r_px = D.V->vis.sphere.R * probe_inv_texel;
						++s_sun_probe.w.texel[c][r_px < 1.f ? 0u : r_px < 2.f ? 1u : r_px < 4.f ? 2u : 3u];
					}
				}
				if (D.E != probe_last_E)
				{
					probe_last_E = D.E;
					probe_aref_mask = r5_sun_probe_aref_mask(D.E);
				}
			}
			//	StaticLodDivergence census: FTreeVisual_ST/PM::Render
			//	(shared FTreeVisual.cpp) increments s_flora, not
			//	s_static, so a flora caster must not count toward the
			//	STATIC bucket census - see the print site's own comment.
			if (!is_flora)
			{
				const u32 hist_ssa_b = r5_ssa_bucket(D.ssa, r_ssaDISCARD);
				const u32 hist_lod_b = u32(clampr(D.LOD, 0.f, 0.9999f) * 4.f);
				++static_smap_ssa_hist[hist_ssa_b];
				++static_smap_lod_hist[hist_lod_b];
			}
			//	Sun-cascade static shadow caster, an admitted draw
			//	sampling D.pass->T like any other (e.g. an
			//	alpha-test foliage shader's diffuse texture) - touched
			//	exactly like the colour-pass static walk. Real ssa, no
			//	HUD/forced flag. Stamped right before the draw is issued
			//	(or queued).
			bool queued = false;
			if (replay.on)
			{
				r5_vk_demand_touch_pass(D.pass, D.ssa, r5_vk_demand_flags_for(D.V, D.E),
				                        EVkDemandPath::SmapStatic);
				queued = replay.queue(D.V, D.E, D.iPass, D.LOD);
			}
			if (!queued)
			{
				RCache.set_Element(D.E, D.iPass);
				set_LOD(D.LOD);
				if (!replay.on)
					r5_vk_demand_touch_pass(D.pass, D.ssa, r5_vk_demand_flags_for(D.V, D.E),
					                        EVkDemandPath::SmapStatic);
				replay.render(D.V, D.E, D.iPass, D.LOD);
			}
			//	Mask publish moves to this cascade's tail (below the
			//	detail draw) now that a bit must reflect the WHOLE
			//	cascade's completion, not merely that ONE draw landed.
			++smap_draws;
			if (RenderDebug::Enabled())
			{
				++g_sun_split_drawn;
				if (D.iPass < 32 && ((probe_aref_mask >> D.iPass) & 1u))
					++s_sun_probe.w.aref[c];
				else
					++s_sun_probe.w.opq[c];
				probe_mdi.note(D.V, D.pass);
			}
			if (RenderDebug::Enabled())
				g_sun_split_draw_ticks += CPU::QPC() - sun_draw_t0;
		}
		//	5B: submit the open group before anything else touches RCache (the
		//	dynamic walk below, the next cascade's xforms/scope).
		replay.finish();
		if (RenderDebug::Enabled())
		{
			const u64 loop_dt = CPU::QPC() - sun_loop_t0;
			g_sun_split_loop_ticks += loop_dt;
			s_sun_probe.w.static_t[c] += loop_dt;
			r5_sun_prep_accum(probe_prep0);
			probe_mdi.finish();
		}
		if (RenderDebug::Enabled() && (smap_no_sector || smap_sector_unreached))
		{
			//	Fix (RevSectorPost re-triage): same shared-static collision as
			//	sun_sector_next above, same fix - keyed per cascade so the
			//	companion no-sector/sector-unreached line is observable for all
			//	three, not just cascade 0.
			static u32 s_sun_admit_next[R5_SMAP_CASCADES] = {};
			if (r5_throttled(s_sun_admit_next[c], 10000))
				VkLog(ELogCategory::Gap, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sun sectors: cascade %u - %u no-sector, %u sector-unreached "
				    "(of %u considered this cascade)",
				    c, smap_no_sector, smap_sector_unreached, smap_considered - cascade_considered_before);
		}

		//	Actor, NPCs, mutants, physics props. R4 collects them into the same
		//	cascade graph the statics go into (r__dsgraph_render.cpp
		//	r_dsgraph_capture_dynamic, called by R_sun.cpp
		//	render_sun_cascade's `GMCascade.r_dsgraph_capture(false, true)`),
		//	so this runs inside the cascade's open scope, under the cascade's
		//	own matrices, exactly as the static walk above does.
		const u32 before = m_smap_dyn_draws;
		//	This cascade's slice of the (also shared) dynamic-considered
		//	counter, same snapshot convention as the static one above.
		const u32 dyn_considered_before = smap_dyn_considered;
		//	Armed only for this call - see r5.h's m_smap_tsh_collect
		//	declaration comment for why spot/point smap must not inherit it.
		m_smap_tsh_collect = true;
		//	W5-D1: render_smap_dynamic already times its query and its
		//	renderable_Render loop into these two accumulators (RenderDebug::Enabled()
		//	only); the cascade's dynamic cost is their delta across the call.
		const u64 probe_dyn_ticks0 = RenderDebug::Enabled() ? s_sun_dyn_query_ticks + s_sun_dyn_render_ticks : 0;
		render_smap_dynamic(c, smap_dyn_considered);
		if (RenderDebug::Enabled())
			s_sun_probe.w.dyn_t[c] += s_sun_dyn_query_ticks + s_sun_dyn_render_ticks - probe_dyn_ticks0;
		m_smap_tsh_collect = false;

		//	Translucent/strict-B2F dynamic sun casters, drained here - R4's
		//	slot exactly: R_sun.cpp sets `transluent = TRUE`, calls
		//	`phase_smap_direct_tsh`, then draws graph(1) (secondary-priority
		//	opaque) followed by `r_dsgraph_render_sorted` (the strict-sorted
		//	bucket) TOGETHER under the same translucent draw state. add_Dynamic
		//	folds both R4 buckets into this single m_smap_tsh stand-in: a
		//	non-strict forward-priority (water-class) element and a strict
		//	one both land here when armed, sharing this one sorted drain
		//	instead of two separate ones. Sorted back to front, matching R4's
		//	r_dsgraph_render_sorted - same
		//	bounding-sphere-centre distance measure render_scene_forward's own
		//	strict-B2F tail uses, captured as distSQ at collect
		//	time in add_Dynamic. apply_object/apply_lmaterial mirror
		//	add_Dynamic's own immediate opaque-draw sequence exactly
		//	 rather than skip them as provably-inert for
		//	SE_R2_SHADOW's colour-write-disabled aref pass: cheap to keep, and
		//	keeps this draw structurally identical to its sibling instead of
		//	relying on a claim about what one specific shader variant happens
		//	to sample. Drained BEFORE the grass/detail draw below, ahead of
		//	R4's own order (R_sun.cpp draws grass before tsh):
		//	the grass gate below needs this walk's ACTUAL smap_tsh_draws count,
		//	not m_smap_tsh's pre-drain occupancy - an entry whose every pass is
		//	null (E->passes[iPass] == nullptr, checked below) collects but
		//	never draws, and gating on mere non-emptiness would false-positive
		//	the grass draw for a cascade with nothing visible. The two draws
		//	land in the same depth target and are order-independent for
		//	correctness, so swapping them changes nothing downstream.
		const u32 tsh_before = smap_tsh_draws;
		const u64 sun_tsh_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
		if (!m_smap_tsh.empty())
		{
			std::sort(m_smap_tsh.begin(), m_smap_tsh.end(),
			          [](const SmapTshEntry& a, const SmapTshEntry& b)
			          { return a.distSQ > b.distSQ; });
			for (const SmapTshEntry& t : m_smap_tsh)
			{
				//	Same two-half split as the local-light drain: R4's sun tsh
				//	phase runs r_dsgraph_render_graph(1) AND
				//	r_dsgraph_render_sorted() (R_sun.cpp), and
				//	r_dsgraph_insert_dynamic (r__dsgraph_build.cpp) routes a
				//	strict-B2F entry to the sorted list and returns, where
				//	set_Element's default draws pass 0 only. The forward-
				//	priority half is enqueued per pass, so every pass lands
				//	there.
				if (t.e->passes.empty())
					continue;
				const u32 tsh_passes = t.e->flags.bStrictB2F ? 1u : t.e->passes.size();
				for (u32 iPass = 0; iPass < tsh_passes; ++iPass)
				{
					if (t.e->passes[iPass] == nullptr)
						continue;
					RCache.set_xform_world(t.xform);
					RCache.set_Element(t.e, iPass);
					apply_object(t.robj);
					apply_lmaterial();
					{
						const float ssa = t.v->vis.sphere.R * t.v->vis.sphere.R / (t.distSQ + EPS);
						const float LOD = calcLOD(ssa, t.v->vis.sphere.R);
						set_LOD(LOD);
						//	Translucent sun-cascade shadow caster - same
						//	reasoning as the opaque static caster loop above.
						//	Stamped right before Render() below.
						r5_vk_demand_touch_pass(t.e->passes[iPass]._get(), ssa,
						    r5_vk_demand_flags_for(t.v, t.e), EVkDemandPath::SmapCasterTsh);
						t.v->Render(LOD);
					}
					++smap_tsh_draws;
				}
			}
		}
		if (RenderDebug::Enabled())
		{
			const u64 tsh_dt = CPU::QPC() - sun_tsh_t0;
			s_sun_tsh_entries += u32(m_smap_tsh.size());
			s_sun_tsh_drain_ticks += tsh_dt;
			s_sun_probe.w.tsh_t[c] += tsh_dt;
		}
		m_smap_tsh.clear();

		//	Grass/detail sun-cascade shadows. R4 reference: R_sun.cpp sets
		//	fade_distance = dm_fade*dm_fade*ps_ssfx_grass_shadows.y (the SAME
		//	formula for every cascade - it does not vary by cascade_ind), gates
		//	on rsGrassShadow and `cascade_ind <= ps_ssfx_grass_shadows.x`, and
		//	draws through Details->Render() - but ONLY inside `if
		//	(bDeffered_Shadows || bForward_Shadows)` (R_sun.cpp): R4 never
		//	draws grass shadows into a cascade with zero queued
		//	static/dynamic/translucent casters.
		//	`cascade_has_casters` below reproduces R4's outer condition from
		//	this cascade's own ACTUAL draw counts, taken above: smap_draws vs
		//	cascade_draws_before (static), m_smap_dyn_draws vs before (dynamic
		//	opaque), smap_tsh_draws vs tsh_before (translucent, just drained
		//	above). r2_sun_details is NOT this gate - whole-tree search
		//	(Phase4PlanScout, re-verified here) found it SET but never READ
		//	anywhere; the real gates are r__enable_grass_shadow (rsGrassShadow)
		//	and rs_detail (rsDetails). This port calls Details->hw_Render(nullptr)
		//	directly rather than R4's Details->Render() wrapper, mirroring the
		//	low-level route r5_render_spot_smap_detail (this file) already
		//	established for a PHASE_SMAP grass/detail draw: Render() folds in
		//	the beauty-pass-only wind-swing blend flag toggle, and it is
		//	already the only other in-tree PHASE_SMAP detail caller -
		//	hw_Render(nullptr) keeps both call sites structurally identical.
		//	Correction: bypassing Render() does NOT also skip a cull-mode
		//	dance - Render()'s own set_CullMode(CULL_NONE)/CULL_CCW bracket
		//	(DetailManager.cpp) is redundant with, not the only source of,
		//	that cull state: vkDetailManager_VS.cpp's hw_Render sets CULL_NONE
		//	at entry and CULL_CCW at exit itself, unconditionally, on this
		//	backend - so the cull mode is identical whichever route is called;
		//	only the wind-swing flag differs. Render()'s own internal
		//	`psDeviceFlags.is(rsDetails)` gate is bypassed by calling hw_Render
		//	directly, so it is re-opened explicitly below - the spot port
		//	inherits that gate for free only because ITS non-shadow sibling
		//	call (Details->Render() at this file's scene-phase site) is a
		//	different call, not because hw_Render checks it itself. No
		//	light_position/light_range: the sun is directional and R4 never
		//	touches either field for its sun call, only fade_distance.
		//	light_range therefore stays at CDetailManager's class default
		//	(99999, DetailManager.h) for this call - verified, not assumed,
		//	against vkDetailManager_VS.cpp's PHASE_SMAP reject:
		//	`distance_to_sqr(light_position) >= _sqr(light_range)` is false for
		//	every in-level instance once light_range is that large, regardless
		//	of whatever stale light_position a prior spot-light shadow pass
		//	left behind (r5_render_spot_smap_detail restores light_range but
		//	not light_position after its own call), so this needs no
		//	vkDetailManager_VS.cpp change - S2 contingency is not triggered.
		//	fade_distance is saved/restored around the call, mirroring
		//	r5_render_spot_smap_detail's protocol rather than R4's
		//	dirty-and-leave-it: cheaper than re-deriving per call site whether
		//	the next reader is safe against a stale value.
		const bool cascade_has_casters = (smap_draws != cascade_draws_before) ||
		    (m_smap_dyn_draws != before) || (smap_tsh_draws != tsh_before);
		const u32 detail_before = smap_detail_cascades;
		if (cascade_has_casters && has_details() &&
		    psDeviceFlags.is(rsDetails) && psDeviceFlags2.test(rsGrassShadow) &&
		    c <= ps_ssfx_grass_shadows.x)
		{
			const u64 sun_details_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
			const float saved_fade = Details->fade_distance;
			Details->fade_distance = dm_fade * dm_fade * ps_ssfx_grass_shadows.y;
			Details->hw_Render(nullptr);
			Details->fade_distance = saved_fade;
			++smap_detail_cascades;
			if (RenderDebug::Enabled())
			{
				const u64 details_dt = CPU::QPC() - sun_details_t0;
				s_sun_details_ticks += details_dt;
				++s_sun_details_drawn;
				s_sun_probe.w.det_t[c] += details_dt;
			}
		}

		//	Every sun caster stage above uses the ring's real primary/spill path.
		//	A genuine allocation failure makes this required cascade unusable;
		//	terminate before publishing an active bit for a partial map.
		if (ConstantRingVK.overflows_total != cascade_overflow_before)
			Debug.do_exit(make_string("VK sun shadow cascade %u lost a caster to a genuine constant-ring allocation failure - no recovery path.",
			                          c));
		if (cascade_has_casters)
			m_smap_active_mask |= (1 << c);
		//	W5-D1: this cascade's draw counts, the same deltas the throttled
		//	'VK smap cascade' line below prints.
		if (RenderDebug::Enabled())
		{
			s_sun_probe.w.st_n[c] += smap_draws - cascade_draws_before;
			s_sun_probe.w.dy_n[c] += m_smap_dyn_draws - before;
			s_sun_probe.w.tsh_n[c] += smap_tsh_draws - tsh_before;
			s_sun_probe.w.det_ran[c] += (smap_detail_cascades != detail_before) ? 1u : 0u;
		}
		//	(S1): the per-cascade line itself - -dxdebug only, throttled like
		//	every other diagnostic here, no behavioural change. Doubles as the
		//	operator's shadow-lag instrument: `centre delta` is
		//	build_sun_xform's frame-to-frame movement of THIS cascade's texel-
		//	snapped box centre (world-space units), captured there because that
		//	is where the centre is computed. A steady non-zero delta while the
		//	camera holds still is the cascade-re-fit-crawl hypothesis made
		//	visible (checklist world-axis texel snap vs R4's viewport/cam
		//	snap); a delta that only moves when the camera does is that
		//	hypothesis refuted for this row.
		static u32 s_cascade_next[R5_SMAP_CASCADES] = {};
		if (RenderDebug::Enabled() && r5_throttled(s_cascade_next[c], 1000))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap cascade %u/%u: %u considered, %u culled, %u ssa-rej, %u draws | "
			    "dyn %u considered, %u draws | detail %s | tsh %u draws | "
			    "active %s | centre delta %.4f",
			    c, (u32)R5_SMAP_CASCADES - 1,
			    smap_considered - cascade_considered_before,
			    smap_frustum_culled - cascade_culled_before,
			    smap_ssa_rejected - cascade_ssa_rejected_before,
			    smap_draws - cascade_draws_before,
			    smap_dyn_considered - dyn_considered_before,
			    m_smap_dyn_draws - before,
			    (smap_detail_cascades != detail_before) ? "yes" : "no",
			    smap_tsh_draws - tsh_before,
			    (m_smap_active_mask & (1u << c)) ? "yes" : "no",
			    m_smap_center_delta[c]);
		}
	}

	//	4A-0b: fold this frame's per-renderable cascade multiplicity into the
	//	window histogram. s_sun_dyn_seen holds one pointer per renderable_Render
	//	call across all cascades; after the sort, a run of N equal pointers is one
	//	renderable rendered into N cascades.
	if (RenderDebug::Enabled() && !s_sun_dyn_seen.empty())
	{
		std::sort(s_sun_dyn_seen.begin(), s_sun_dyn_seen.end());
		for (size_t i = 0, n = s_sun_dyn_seen.size(); i < n;)
		{
			size_t j = i + 1;
			while (j < n && s_sun_dyn_seen[j] == s_sun_dyn_seen[i])
				++j;
			const size_t run = j - i;
			++s_sun_dyn_mult[run < R5_SMAP_CASCADES ? run : R5_SMAP_CASCADES];
			i = j;
		}
		s_sun_dyn_seen.clear();
	}
	if (RenderDebug::Enabled())
		++s_sun_probe.w.frames;

	//	Restore the scene xforms before returning - the same epilogue
	//	render_rain_smap carries, and NOT optional. Several passes after this one
	//	(the rt_Color sky dome, water, the forward set) set only their WORLD
	//	matrix and inherit whatever view/projection is bound; left on a sun ortho
	//	they clip to nothing. That failure is silent - zero fragments is
	//	API-legal, and matrices ride the constant ring so no draw-state census
	//	sees it.
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);

	//	Same span, second consumer: the frame-wide phase census (r5.h:eR5Phase)
	//	takes this pass's cost from the timer that is already running rather than
	//	opening one of its own around the call site. The early returns above
	//	contribute nothing, which is correct - a skipped pass costs nothing.
	if (RenderDebug::Enabled())
		r5_phase_add(R5P_smap, smap_t.GetElapsed_ticks() + sun_join_ticks);
	m_sun_cull_collected = false;

	//	Wall-clock throttled, like every other diagnostic here. Reports the pass's
	//	OWN cost so its share of the frame is attributable instead of inferred -
	//	the scene-walk instrument times both walks together and cannot separate
	//	them.
	static CTimer smap_report;
	static bool smap_report_armed = false;
	if (RenderDebug::Enabled() && (!smap_report_armed || smap_report.GetElapsed_sec() > 1.0f))
	{
		smap_report_armed = true;
		smap_report.Start();
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap: %.2f ms | %u cascades | %u considered, %u frustum-culled, %u ssa-rej, %u draws | dyn %u considered, %u draws | detail %u cascades | tsh %u draws | %ux%u",
		    smap_t.GetElapsed_ms_f(), (u32)R5_SMAP_CASCADES, smap_considered,
		    smap_frustum_culled, smap_ssa_rejected, smap_draws, smap_dyn_considered, m_smap_dyn_draws,
		    smap_detail_cascades, smap_tsh_draws, Target->SmapSize(), Target->SmapSize());
		//	Sun-cascade flora census: labeled distinct from render_scene_
		//	flat's own 'VK flora:' line and from render_smap_static's spot/
		//	point/rain one below - this is ONE of three admission paths that
		//	feed the SAME RCache.stat.r.s_flora accumulator the rs_stats
		//	FLORA line reads (V->Render(LOD), shared FTreeVisual.cpp), so
		//	none of the three is "the" flora total on its own - all cascades
		//	this frame are summed into one line, not printed per-cascade.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK flora sun-smap: %u considered, %u admitted | rejected - %u "
		    "no-sector, %u unreached, %u frustum, %u ssa-discard, %u "
		    "no-element (summed over %u cascades)",
		    flora_smap_considered, flora_smap_admitted, flora_smap_rej_no_sector,
		    flora_smap_rej_unreached, flora_smap_rej_frustum, flora_smap_rej_ssa,
		    flora_smap_rej_no_element, (u32)R5_SMAP_CASCADES);
		//	Same StaticLodDivergence census as render_scene_flat's 'VK static
		//	census:' line (r5_ssa_bucket, same bucket edges, same lod
		//	quartiles), for the OTHER of the two independently-reimplemented
		//	static-admission paths that feed rs_stats' STATIC counter
		//	(RCache.stat.r.s_static, FVisual.cpp/FProgressive.cpp) - this one
		//	is the sun-cascade shadow-caster loop above, gated by its own
		//	per-cascade frustum+SSA-fade test (r_dsgraph_insert_static
		//	verbatim, see that loop's own header comment), never the G-buffer
		//	walk's HOM/portal machinery. The two paths sharing one counter but
		//	running two separately-ported admission tests is the leading
		//	remaining candidate for a VK-only population-mix shift (see this
		//	investigation's file:line verdict); comparing this line's bucket
		//	shape against the G-buffer line's, frame to frame, is what would
		//	confirm or rule it out.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK static census (sun smap): ssa-buckets(doubling from "
		    "r_ssaDISCARD) %u %u %u %u %u %u %u %u | lod-quartiles [0-.25) %u "
		    "[.25-.5) %u [.5-.75) %u [.75-1] %u",
		    static_smap_ssa_hist[0], static_smap_ssa_hist[1], static_smap_ssa_hist[2],
		    static_smap_ssa_hist[3], static_smap_ssa_hist[4], static_smap_ssa_hist[5],
		    static_smap_ssa_hist[6], static_smap_ssa_hist[7], static_smap_lod_hist[0],
		    static_smap_lod_hist[1], static_smap_lod_hist[2], static_smap_lod_hist[3]);
	}

	phase = saved;
}

//	The dynamic half of the sun walk: actor, NPCs, mutants, physics props. R4's
//	shape, verbatim where R5 has the same part: - the caster set is a spatial
//	frustum query with the SAME type mask R4's cascade graph carries -
//	r_sun_cascades.h builds GMCascade with doptions `STYPE_RENDERABLE +
//	STYPE_RENDERABLESHADOW`, and r_dsgraph_capture_dynamic feeds exactly that
//	as `i_doptions` into `g_SpatialSpace->q_frustum`; - the class gate is R4's,
//	quoted: r_dsgraph_capture_dynamic wraps the whole query in `if
//	(psDeviceFlags.test(rsDrawDynamic))`; - the per-object test is the cascade
//	frustum against the spatial sphere, R4's
//	`frustum.testSphere_dirty(spatial->spatial.sphere.P,...R)`; - the draw goes
//	through renderable_Render, not a private walk, because that call is where
//	the game decides WHAT a dynamic object contributes to a shadow pass.
//	CActor::renderable_Render branches on `::Render->active_phase() == 0` and
//	takes the AllowActorShadow arm otherwise, which is what puts the first-
//	person player's body, active item and attachments in the map at all. Its
//	own gate is `ps_actor_shadow_flags.test(1)` (the `r__actor_shadow` cvar)
//	plus `get_generation() == GENERATION_R2` - R5 reports R2 and a non-9.0 dx
//	level, so the arm fires here with no renderer-side flag of its own. Nothing
//	about the player is special-cased below; it comes free. HOM is deliberately
//	not consulted: R4 gates its HOM test on `i_mask[fl_normal]`, and the
//	cascade graph's mask has fl_normal FALSE
//	({true,false,false,false,true,false,false} in r_sun_cascades.h) - an
//	occluder between the CAMERA and a caster says nothing about the SUN. see
//	the header declaration comment. Behaviour-identical extraction of the
//	3x-duplicated render-scope-leak rebind.
void CRender::smap_leak_rebind(ID3DDepthStencilView* zb, const Fmatrix& xform)
{
	RCache.set_RT(nullptr, 0);
	RCache.set_RT(nullptr, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB(zb);
	RCache.set_RT_apply();
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Fidentity);
	RCache.set_xform_project(xform);
}

void CRender::render_smap_dynamic(u32 cascade, u32& considered)
{
	//	R4: `if (psDeviceFlags.test(rsDrawDynamic))` guards the whole dynamic
	//	capture (r__dsgraph_render.cpp, r_dsgraph_capture_dynamic).
	if (!g_SpatialSpace || !psDeviceFlags.test(rsDrawDynamic))
		return;

	//	Retained scratch (m_smap_dyn_casters, r5.h) instead of a fresh local:
	//	always empty on entry - every return past this point clears it
	//	before returning, so only capacity, never a reference, survives
	//	across calls.
	const u64 dyn_query_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	g_SpatialSpace->q_frustum(m_smap_dyn_casters, ISpatial_DB::O_ORDERED,
	                          STYPE_RENDERABLE | STYPE_RENDERABLESHADOW,
	                          m_sun_frustum[cascade]);
	//	4A-0b: query cost vs the renderable_Render loop below.
	const u64 dyn_render_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	if (RenderDebug::Enabled())
	{
		s_sun_dyn_query_ticks += dyn_render_t0 - dyn_query_t0;
		s_sun_dyn_casters += u32(m_smap_dyn_casters.size());
	}

	for (ISpatialShared& s : m_smap_dyn_casters)
	{
		++considered;
		IRenderable* r = s->dcast_Renderable();
		if (!r)
			continue;
		if (RenderDebug::Enabled())
		{
			++s_sun_dyn_calls;
			s_sun_dyn_seen.push_back(r);
		}

		//	Scope-integrity fence. Game code runs inside renderable_Render, and a
		//	renderable that switches the render scope mid-cascade would send
		//	every LATER caster's depth into whatever it bound, under this
		//	cascade's SUN matrices. Nothing in the vanilla set does it - the
		//	fence has never fired - but the cost is one integer compare per
		//	caster and the failure it prevents is silent. Rebinds WITHOUT the
		//	staged clear: a re-begin would wipe the casters already drawn.
		const u32 gen_before = RenderScopeVK.Generation();
		set_Object(r);
		//	Add_Dynamic draws on the spot and is already phase-aware: it hands
		//	back SE_R2_SHADOW off PHASE_NORMAL (rimp_select_sh_dynamic) and
		//	skips the scene-only bookkeeping while this phase is set.
		r->renderable_Render(this);
		set_Object();
		if (RenderScopeVK.Generation() != gen_before)
		{
			static u32 s_leak_next = 0;
			if (r5_throttled(s_leak_next, 1000))
			{
				CObject* obj = s->dcast_CObject();
				VkLog(ELogCategory::Gap, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK smap leak: renderable '%s' switched the render scope inside cascade %u - rebinding",
				    obj ? obj->cName().c_str() : "?", cascade);
			}
			smap_leak_rebind(Target->rt_smap[cascade]->pZRT, m_sun_xform[cascade]);
		}
	}

	if (RenderDebug::Enabled())
		s_sun_dyn_render_ticks += CPU::QPC() - dyn_render_t0;
	//	The spatial share-count is the only lock holding these alive; same
	//	release render_scene_dynamic does.
	m_smap_dyn_casters.clear();
}

//	R4's render_rain smap half (r4_R_rain.cpp), in R5's box idiom: R4 fits an
//	ortho to the view frustum hull and rents a sub-rect of the sun's map,
//	because it shares that map and re-renders the sun afterwards. A dedicated
//	target needs neither economy, so this is the sun walk's shape pointed
//	straight down over the wet range ahead of the camera. The texel snap is
//	kept from R4: without it the shelter mask crawls when the camera strafes.
void CRender::render_rain_smap()
{
	m_rain_smap_active = FALSE;
	if (!Target->rt_rain_smap)
		return;
	extern int r__vkdebug_rainpasses;
	if (r__vkdebug_rainpasses < 1)
		return;
	if (!ps_r2_ls_flags.test(R3FLAG_DYN_WET_SURF))
		return;
	//	R4's selector (r4_R_rain.cpp): method 0 drives the shelter off rain
	//	density, any other method off the accumulated wetness_factor instead.
	const float rain_factor = (ps_ssfx_gloss_method == 0)
	                               ? g_pGamePersistent->Environment().CurrentEnv->rain_density
	                               : g_pGamePersistent->Environment().wetness_factor;
	if (rain_factor < EPS_L)
		return;

	//	R4's far (r4_R_rain.cpp): this caster pass's far plane is
	//	ps_r3_dyn_wet_surf_far, unconditional - the gloss-method-gated
	//	fallback to a fixed 250 belongs only to the RECEIVER pass
	//	(r4_rendertarget_draw_rain.cpp), a different function that never
	//	feeds this shelter map. No floor here: the cvar is registered
	//	CCC_Float-clamped to [30,100] (xrRender_console.cpp), so a floor
	//	below 30 can never trigger.
	const float range = ps_r3_dyn_wet_surf_far;
	Fvector center = Device.vCameraPosition;
	center.x += Device.vCameraDirection.x * range * 0.5f;
	center.z += Device.vCameraDirection.z * range * 0.5f;
	const float texel = (2.f * range) / float(Target->m_rain_smap_size ? Target->m_rain_smap_size : 1);
	center.x = floorf(center.x / texel) * texel;
	center.z = floorf(center.z / texel) * texel;

	Fvector eye;
	//	+200/600 rather than R4's kilometre offsets: the depth bias is a CLIP
	//	fraction, so world bias = bias * range - a 1500 m range made 0.0015
	//	read as 2.25 m and would have opened the very deck gap the shelter
	//	exists to close. 200 up / 600 total keeps every plausible structure
	//	while the same clip bias lands at 0.3 m.
	eye.set(center.x, Device.vCameraPosition.y + 200.f, center.z);
	Fvector dir;
	dir.set(0.f, -1.f, 0.f);
	Fvector up;
	up.set(0.f, 0.f, 1.f);
	Fmatrix V, P;
	V.build_camera_dir(eye, dir, up);
	P.build_projection_ortho(range * 2.f, range * 2.f, 0.1f, 600.f);
	m_rain_xform.mul(P, V);
	CFrustum F;
	F.CreateFromMatrix(m_rain_xform, FRUSTUM_P_ALL);

	const u32 saved = phase;
	phase = PHASE_SMAP;
	//	SmapSplit setup bucket: scope open + the three xform uploads, same
	//	span render_spot_smap/render_point_smap charge to their own setup
	//	bucket for the identical reason.
	const u64 rain_setup_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	Target->phase_rain_smap_begin();
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Fidentity);
	RCache.set_xform_project(m_rain_xform);
	if (RenderDebug::Enabled())
		g_smap_split_setup_ticks[SMAP_SPLIT_RAIN] += CPU::QPC() - rain_setup_t0;

	//	Relative budget: this runs mid-frame with the ring already loaded, so
	//	an absolute threshold like the sun walk's would never admit a draw.
	const VkDeviceSize budget = ConstantRingVK.cursor + ConstantRingVK.slice_size / 8;
	//	Sector-scoped admission, R4 parity (r4_R_rain.cpp's `GMRainWet.
	//	traverse(pOutdoorSector, rainwet_cull_frustum, rainwet_cull_COP,
	//	rainwet_cull_xform)`) and the same retrofit spot/point shadows already
	//	got in (gather_sector_casters below) - this walk was never ported, so
	//	it kept sphere-testing and real- drawing every one of the level's
	//	~28,718 flat statics every rainy frame regardless of sector
	//	reachability. Seeded at pOutdoorSector (R4 seeds the same way, never
	//	the visible camera sector - rain shelter is an outdoor-only concept);
	//	`eye` as vBase, this pass's own shadow-view anchor, exactly what
	//	render_spot_smap/render_point_smap pass as vBase for their own L->
	//	get_position() and what build_sun_xform's caller passes GetSun
	//	Position() for; F/m_rain_xform the identical ortho box/combine already
	//	built above - no projection/fit/bias constant touched. Falls back to
	//	the flat Visuals[] walk when pOutdoorSector is null (no level loaded),
	//	gather_sector_casters' own documented contract.
	static xr_vector<dxRender_Visual*> rain_casters;
	//	SmapSplit gather bucket - see gather_sector_casters' own declaration
	//	comment (r5.h) for the sector-scoped candidate set this builds.
	const u64 rain_gather_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	SectorTraverseStats rain_gather_stats{};
	const bool gathered =
	    gather_sector_casters(pOutdoorSector, F, eye, m_rain_xform, rain_casters, &rain_gather_stats);
	//	Count lives in render_smap_static itself (casters.size(), the exact list
	//	this walk receives below) - not duplicated here.
	if (RenderDebug::Enabled())
	{
		g_smap_split_gather_ticks[SMAP_SPLIT_RAIN] += CPU::QPC() - rain_gather_t0;
		g_smap_split_sectors_reached[SMAP_SPLIT_RAIN] += rain_gather_stats.sectors_visited;
	}

	//	Render_smap_static is the exact cull/resolve/draw body the old inline
	//	loop duplicated (type/shader/noshadow skip, frustum test, budget break,
	//	then resolve+draw) - reusing it rather than forking a second copy of
	//	that logic for one caller. out_cache is required non-null but unused
	//	past this call: rain has no per-slot settle/ freeze cache like
	//	CLight_R5 (it re-walks every rainy frame either way), so a scratch sink
	//	is correct here, not a second cache. apply_ssa_discard=true here only.
	//	Re-derivation confirmed the sector-scoped candidate set (~28k on an
	//	open-exterior map) is essentially the full pre-flat Visuals[] walk
	//	again (pOutdoorSector's own root subtree already covers virtually the
	//	whole level outdoors), so this pass's only remaining admission filter
	//	was the plain ortho-frustum sphere test - unlike R4, whose
	//	r4_R_rain.cpp shelter capture goes through the SAME
	//	r_dsgraph_capture_static->add_Static-> r_dsgraph_insert_static path
	//	every other R4 static-shadow walk uses, which additionally rejects sub-
	//	pixel-on-screen casters via r_ssaDISCARD + its gradient fade. Rain's
	//	ortho box is wide enough (forward-biased square of side 2*range) for
	//	that gap to matter far more here than for a spot/ point light's narrow
	//	cone - see render_smap_static's own declaration comment (r5.h) for why
	//	spot/point are intentionally left at the default (false) this round: a
	//	documented, still-open R4 parity gap, not silently accepted.
	u32 considered = 0, draws = 0, ssa_rejected = 0;
	static xr_vector<CachedStaticCasterDraw> rain_draw_scratch;
	render_smap_static(gathered ? rain_casters : Visuals, F, budget, considered, draws, "rain", &rain_draw_scratch,
	                    true, &ssa_rejected, SMAP_SPLIT_RAIN);
	m_rain_smap_active = draws > 0;
	//	phase_rain_smap_begin armed a colour and a depth clear for the scope the first caster
	//	draw opens. With no caster nothing opens it, and the latch would stay armed until some
	//	unrelated later scope - the first shader bus stage target or phase_rain's own quads -
	//	took it and wiped what it holds. The sun, spot and point smaps open their scope eagerly
	//	for the same reason (set_RT_apply above); do it here too.
	RCache.set_RT_apply();

	if (RenderDebug::Enabled())
	{
		static u32 s_rain_census_next = 0;
		if (r5_throttled(s_rain_census_next, 2000))
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK rain smap: seed %s | candidates %u | considered %u, ssa-rejected %u, draws %u",
			    gathered ? "sector" : "flat-fallback",
			    gathered ? u32(rain_casters.size()) : u32(Visuals.size()), considered, ssa_rejected, draws);
	}
	phase = saved;

	//	The scene xforms come back before the caller's next pass.
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);
}

//	One spot light's world->shadow-clip transform. Same shape as
//	build_sun_xform (build_camera_dir for the view, a projection for the light)
//	but a real perspective frustum instead of an ortho box - a spot IS a
//	perspective light, R4's own light_render_spot builds its shadow frustum
//	from the same fFOV/near/far triple (r4_light_render_spot.cpp). get_cone() is
//	the FULL cone angle (accum_spot's own half_cone = get_cone()*0.5f above
//	confirms it), which is exactly what build_projection wants for fFOV -
//	CameraManager.cpp passes deg2rad(Device. fFOV) the same way.
void CRender::build_spot_xform(CLight_R5* L, Fmatrix& xform, CFrustum& frustum)
{
	const Fvector& pos = L->get_position();
	Fvector dir = L->get_direction();
	if (dir.square_magnitude() < EPS_S)
		dir.set(0.f, -1.f, 0.f);
	dir.normalize();

	//	The light's own roll when its owner supplied one, so the shadow frustum
	//	is oriented the same way the cookie and the light volume are. Building
	//	this from world up unconditionally rolled the shadow map against the
	//	beam it belongs to.
	const Fvector up = r5_light_basis_up(dir, L->get_right());

	Fmatrix V, P;
	V.build_camera_dir(pos, dir, up);
	//	R4's line, verbatim in shape (light.cpp:light::export_):
	//	build_projection(cone + tan_shift, 1.f, virtual_size, range + EPS_S)
	//	The near plane is the light's OWN virtual_size (default 0.1), not a
	//	hardcoded 0.05. That constant is what broke shadowed spot lights: a 500
	//	far/near ratio pushes almost all depth precision into the first few
	//	centimetres, and the probe measured a point 0.3 m out at NDC depth
	//	0.836 with the far probe at 0.998 - the entire rest of the light's
	//	range squeezed into 0.16 of the buffer. Surfaces metres apart then
	//	differ by thousandths, the flat 0.0015 bias swamps them, and the light
	//	shadows itself. Halving the ratio is not a tuning nicety here; it is
	//	the difference between a usable depth map and noise.
	//	tan_shift widens the shadow frustum past the lit cone so casters at the
	//	cone edge are captured. R4 uses 11.5 deg for POINT and 3.5 deg
	//	otherwise; R5 has no OMNIPART type, so the SPOT value applies here.
	const float tan_shift = 0.0610865f; // deg2rad(3.5f), R4's non-point value
	const float far_plane = _max(L->get_range(), 1.f) + EPS_S;
	const float near_plane = _max(L->get_virtual_size(), 0.01f);
	const float fov = _max(L->get_cone(), deg2rad(1.f)) + tan_shift;
	//	dev-mt light::export_: an ortho light gets build_projection_ortho(cone+shift,
	//	cone+shift, near, far) instead of the perspective frustum.
	if (L->m_ortho)
		P.build_projection_ortho(fov, fov, near_plane, far_plane);
	else
		P.build_projection(fov, 1.f, near_plane, far_plane);
	xform.mul(P, V);
	frustum.CreateFromMatrix(xform, FRUSTUM_P_ALL);
}

//	Face bases, +X,-X,+Y,-Y,+Z,-Z - the SAME six directions R4's static
//	cmDir[6] names, with cmNorm[6] folded in already: R4 derives each face's up
//	vector at runtime as cross(cmNorm[f], cmDir[f]) then re-orthogonalises
//	inside light::xform_calc's generic SPOT/OMNIPART path. Worked through by
//	hand once here (six 3-component cross products, verified against R4's own
//	D3D cube-face convention) rather than reproducing that two-step derivation
//	at runtime for a table that never changes - the six vectors ARE the
//	semantics R4's code computes, this just skips recomputing them every frame
//	for every point light.
static const Fvector r5_point_face_dir[6] = {
	{1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f},
	{0.f, 1.f, 0.f}, {0.f, -1.f, 0.f},
	{0.f, 0.f, 1.f}, {0.f, 0.f, -1.f},
};
static const Fvector r5_point_face_up[6] = {
	{0.f, 1.f, 0.f}, {0.f, 1.f, 0.f},
	{0.f, 0.f, -1.f}, {0.f, 0.f, 1.f},
	{0.f, 1.f, 0.f}, {0.f, 1.f, 0.f},
};

//	One face of a point light's six-face shadow decomposition - see the r5.h
//	declaration for what this ports and why. Same shape as build_spot_xform
//	immediately above (view + perspective projection + frustum), with two
//	substitutions: a fixed face axis instead of the light's own direction, and
//	cone = PI_DIV_2 (R4's omnipart[f]->set_cone, light.cpp - a face covers a
//	90 degree wedge, not the light's own cone).
//
//	Margin: R4's OMNIPART tan_shift of 0.3f (light.cpp xform_calc, "enlarge
//	the shadow map frustum to include also displaced pixels and the pixels
//	neighbor to the examining one"), applied verbatim. An earlier revision
//	replaced it with a 1 degree float-precision allowance, reasoning that
//	the wedge partition here is exact geometry (du_sphere_part hulls tile
//	the sphere with no overlap - true) and so the map only needs to contain
//	the wedge (false). The consumer is the mounted accum_base.ps: it pushes
//	the receiver along its normal (SSFX_SHADOWS bias, 0.025 + ssfx_shadow_bias
//	scaled) BEFORE projecting through m_shadow, then shadow.h's shadow_pcss
//	searches a PCSS_PIXEL-texel neighbourhood around that point. Both move
//	the tap past the wedge plane for receivers near it; with a 1 degree
//	margin those taps leave THIS face's map (each face is its own
//	rt_point_smap[f]) and smp_smap's CLAMP returns its edge texel - the
//	depth at the wedge plane, not the occluder on the receiver's own ray -
//	along every wedge boundary. Symptom:
//	straight dark/bright rays converging on every shadowed point light,
//	worst while the light moves (the clamped edge texel changes per frame).
//	The mechanism above is the shadow SAMPLING, derived from the consumer
//	rather than from an A/B: r__vk_point_unshadowed cannot separate sampling
//	from hull topology, because it forces point_shadow_active FALSE and that
//	also swaps this light's six R5_LV_SPHERE_PART wedge draws for one
//	R5_LV_SPHERE. What the probe does support is the one-way inference its
//	own comment records (point_shadow_active, r5_rendertarget.cpp).
//	The margin is the mechanism R4's 0.3f was calibrated for; both
//	renderers mount the same corpus. The camera-cull frustum below is built
//	from the same widened matrix, so the caster set widens with the map.
void CRender::build_point_xform(CLight_R5* L, u32 face, Fmatrix& xform, CFrustum& frustum,
                                Fvector& out_center, float& out_radius)
{
	VERIFY(face < 6);
	const Fvector& pos = L->get_position();
	const Fvector& dir = r5_point_face_dir[face];
	const Fvector& up = r5_point_face_up[face];

	Fmatrix V, P;
	V.build_camera_dir(pos, dir, up);
	//	R4's OMNIPART tan_shift (light.cpp xform_calc) - see the header
	//	comment above for why the margin is a sampling requirement, not a
	//	float-precision allowance.
	const float wedge_margin = 0.3f;
	const float far_plane = _max(L->get_range(), 1.f) + EPS_S;
	const float near_plane = _max(L->get_virtual_size(), 0.01f); // see build_spot_xform's own note above
	P.build_projection(PI_DIV_2 + wedge_margin, 1.f, near_plane, far_plane);
	xform.mul(P, V);
	frustum.CreateFromMatrix(xform, FRUSTUM_P_ALL);

	//	Camera-cull bound for this face. It must contain every pixel this face
	//	can LIGHT, because point_face_mask hard-partitions the sphere by
	//	dominant axis: if this face is culled, no other face's draw covers its
	//	wedge and those pixels stay black.
	//	R4's OMNIPART spatial sphere is NOT that bound - it is a registration
	//	sphere for the spatial DB, and R4 never camera-culls a face with it
	//	(its own per-omnipart check is an occlusion query on draw_volume, the
	//	full cube of side 2*range - strictly larger than this). Using it here
	//	under-bounds the wedge: the dominant-axis corner direction
	//	(1,1,1)/sqrt(3) at distance range lies 0.827*range from that centre,
	//	outside its 0.707*range radius.
	//	Minimising the enclosing radius over centres pos + t*dir: the axis
	//	extreme is (R - t), the corner extreme is sqrt(R^2 + t^2 -
	//	2*R*t*cos(54.7deg)); equating gives -2Rt = -1.1547Rt, so t = 0. The
	//	minimal bounding sphere of the lit wedge is centred on the light itself
	//	with radius = range.
	out_radius = _max(L->get_range(), 1.f) + EPS_S;
	out_center = pos;
}

//	4A-3: is this face's whole lit wedge outside the camera frustum `cam`?
//
//	`cam` MUST be built by the caller from the CURRENT frame's Device.
//	mFullTransform with FRUSTUM_P_LRTB | FRUSTUM_P_FAR and NO near plane - the
//	matrix phase_accumulate's accumulate draws project the wedge hull with
//	(r5_accum_set_volume_xform: wvp = Device.mFullTransform * hull world), not
//	the once-per-frame ViewBase the retired Tier-1 cull used (15affe51).
//
//	What it culls: the face's accumulate draw. That draw rasterises the
//	R5_LV_SPHERE_PART hull and nothing else (the shadow map of face f is
//	sampled only by face f's own hull draw; each draw reads one map), so if the
//	hull has no fragment inside the camera clip volume, face f's depth map and
//	draw cannot change the image.
//
//	Bound: a box that contains the hull for ANY orientation of its lateral
//	frame. Every hull vertex (du_sphere_part_vertices, scaled by 2*range)
//	satisfies (a) its offset from the light has length <= range*(1 + 1.6e-6)
//	and (b) its coordinate along the face axis is >= 0. A ball of radius R
//	around the light is inside the cube of half-width R on every world axis, so
//	the hull lies in [pos-m, pos+m] on the two lateral axes, [pos, pos+m] on the
//	face axis (+ face; mirrored for - faces), where R = max(range,1)+EPS_S >=
//	range (build_point_xform's own far/radius value) and m = 1.05*R is the 5%
//	margin. The face axis gets kApexSlack behind the light so a camera sitting
//	exactly on the light cannot be rejected by float noise in the plane test.
//	Deliberately NOT the shadow frustum: the map's widened (tan_shift 0.3)
//	pyramid reaches 1.36*R laterally, but pixels outside the hull are never
//	shaded from this face, so widening the bound to it would only cull less.
//
//	Mask: testAABB reads/clears test_mask bit i for planes[i]; the mask starts
//	as cam.getMask() = (1<<p_count)-1, the same convention every other frustum
//	caller in this file uses (e.g. the walk's `u32 mask = fr.getMask()`). Only
//	fcvNone rejects; fcvPartial and fcvFully both keep the face.
bool CRender::point_face_camera_culled(const CLight_R5* L, u32 face, const CFrustum& cam) const
{
	VERIFY(face < 6);
	const Fvector& pos = L->get_position();
	const Fvector& dir = r5_point_face_dir[face];
	const float R = _max(L->get_range(), 1.f) + EPS_S;
	const float m = R * 1.05f;
	constexpr float kApexSlack = 0.05f;
	const float p[3] = {pos.x, pos.y, pos.z};
	const float d[3] = {dir.x, dir.y, dir.z};
	//	Layout testAABB expects: min xyz, then max xyz.
	float bb[6];
	for (u32 i = 0; i < 3; ++i)
	{
		bb[i] = p[i] - m;
		bb[3 + i] = p[i] + m;
		if (d[i] > 0.f)
			bb[i] = p[i] - kApexSlack;
		else if (d[i] < 0.f)
			bb[3 + i] = p[i] + kApexSlack;
	}
	u32 mask = cam.getMask();
	return fcvNone == cam.testAABB(bb, mask);
}

//	R4's light::optimize_smap_size, ported. `sphere_P`/`sphere_R` are the
//	REGISTRATION sphere R4 reads out of SpatialComponent->spatial.sphere, and it
//	is not the same sphere for the two callers: a spot registers on its own
//	position/range, while one face of a shadowed point light registers as an
//	OMNIPART child - radius range*M_SQRT1_2, centred that far along the face
//	axis (CLight_R5::face_sphere). Passing it in rather than deriving it here is
//	what lets each caller supply its own without this helper knowing which kind
//	of light it is serving. The ssa NUMERATOR stays _sqr(range) - the light's
//	own range - for both, exactly as R4 writes it: only the distance and the
//	radius come from the sphere. `direction`/`cone` are the light's own aim/FOV
//	for a spot (get_direction()/get_cone()), or this face's fixed axis/PI_DIV_2
//	for a point face (light.cpp's omnipart set_cone(PI_DIV_2) - NOT this file's
//	own wedge_margin-padded projection FOV a few lines above, a different
//	R5-only construction for a different purpose). `slot` indexes
//	L->m_smap_size[] for R4's own hysteresis - spot uses slot 0 only, point one
//	independent slot per face. SMAP_adapt_min/optimal/max below are R4's own
//	literals, not re-derived constants - R5 has no equivalent header this
//	checkout shares with R4, so they are ported verbatim rather than computed.
//	Non-static: external linkage required to match the CLight_R5 friend
//	declaration (r5.h) that grants this helper m_smap_size access.
u32 r5_compute_smap_size(CLight_R5* L, const Fvector& sphere_P, float sphere_R,
                         const Fvector& direction, float cone, u32 slot)
{
	constexpr u32 SMAP_adapt_min = 768;
	constexpr u32 SMAP_adapt_optimal = 768;
	//	Shared with phase_accumulate's FULLSIZE-vs-NORMAL pick
	//	(r5_rendertarget.cpp) - see R5_SMAP_ADAPT_MAX's own comment (r5.h).
	constexpr u32 SMAP_adapt_max = R5_SMAP_ADAPT_MAX;

	//	R4's optimize_smap_size returns before touching anything for a HUD-mode
	//	light (light.cpp), so X.S.size keeps whatever it already held. The
	//	adaptation is a camera-relative heuristic - screen area and
	//	duelling-frusta dot - and a weapon light's world-space placement only
	//	exists for the duration of the walk's hud_to_world bracket, so R4
	//	declines to adapt it at all.
	//
	//	"Whatever it already held" is the whole contract, not a shortcut to the
	//	ceiling: set_hud_mode is live state (a script can flip it on a light
	//	that has been adapting for minutes), and R4's skip then preserves that
	//	light's last adapted bucket rather than upsizing it. m_smap_size[slot]
	//	is R5's X.S.size, with 0 meaning "never computed" - which is exactly
	//	the state R4's constructor leaves X.S.size = SMAP_adapt_max in, so the
	//	cold slot resolves to the same ceiling R4 starts from. The slot is not
	//	written, for the same reason R4 does not write X.S.size on this path.
	if (L->get_hud_mode())
	{
		const u32 held = L->m_smap_size[slot];
		if (RenderDebug::Enabled())
			g_smap_size_prev_dbg = held;
		return held ? held : SMAP_adapt_max;
	}

	const float range = L->get_range();
	const float R_sqr = sphere_R * sphere_R;
	const float dist_sqr = Device.vCameraPosition.distance_to_sqr(sphere_P);
	const float ssa = dist_sqr < R_sqr ? 1.f : clampr(_sqr(range) / (1.f + (dist_sqr - R_sqr)), 0.f, 1.f);

	const float duel_dot = 1.f - 0.5f * Device.vCameraDirection.dotproduct(direction);
	const float sizefactor = range / 8.f;
	const float widefactor = cone / deg2rad(90.f);

	const float factor0 = powf(ssa, 0.5f);
	const float factor2 = powf(duel_dot, 0.25f);
	const float factor3 = powf(sizefactor, 0.25f);
	const float factor4 = powf(widefactor, 0.5f);
	const float factor = ps_r2_ls_squality * factor0 * factor2 * factor3 * factor4;

	u32 size = u32(iFloor(factor * float(SMAP_adapt_optimal)));
	if (size < SMAP_adapt_min) size = SMAP_adapt_min;
	if (size > SMAP_adapt_max) size = SMAP_adapt_max;

	//	R4's own hysteresis: a cached size of 0 means "never computed for this
	//	slot" - always adopt the fresh value, matching R4's cold-start outcome
	//	(see the field's own r5.h comment) without needing a separate
	//	initialised flag.
	const u32 cached = L->m_smap_size[slot];
	if (RenderDebug::Enabled())
		g_smap_size_prev_dbg = cached;
	const int epsilon = iCeil(float(size) * 0.01f);
	const int diff = _abs(int(size) - int(cached));
	const u32 final_size = (cached != 0 && diff < epsilon) ? cached : size;
	L->m_smap_size[slot] = final_size;
	return final_size;
}

// File-local dynamic caster walk shared by spot and point shadow maps.
// The target is rebound after a render-scope leak; `who` identifies the
// light class in that diagnostic. Both local-light callers run uncapped.
static void r5_render_smap_dynamic(CLight_R5* L, const CFrustum& F,
                                    const Fmatrix& out_xform, u32& considered,
                                    u32& draws, ref_rt& zb_target, LPCSTR who);

// File-local grass/detail shadow arms. Their gates are independent of the
// dynamic caster walk and their callers run uncapped.
static void r5_render_spot_smap_detail(CLight_R5* L);
static void r5_render_point_smap_detail(CLight_R5* L, u32 face);

//	Per-light caster-count split (static/dynamic/detail), read by
//	r5_rendertarget.cpp's phase_accumulate light loop to build the per-slot
//	smap census. render_spot_smap's own considered/draws out-params are already
//	a per-light total (reset at the top of every call) but fold static+dynamic
//	together; splitting them without changing that out-param signature
//	(declared in r5.h, not owned by this port) means capturing the static
//	subtotal here, before the dynamic walk below adds to the same counters.
//	Plain externs rather than a new struct/header, same reasoning as
//	r5_render_smap_dynamic's own file-local scoping above: this stays inside
//	r5.cpp.
u32 g_spot_smap_static_considered = 0;
u32 g_spot_smap_static_draws = 0;
u32 g_spot_smap_dynamic_considered = 0;
u32 g_spot_smap_dynamic_draws = 0;
bool g_spot_smap_detail_ran = false;
//	SSA-discard reject count for render_smap_static_cached's slot-0 (spot)
//	call - mirrors g_spot_smap_static_draws' own reset/capture points exactly
//	(render_spot_smap zeroes it, then copies it right after the
//	render_smap_static_cached call below). Counts casters render_smap_static
//	rejected via the apply_ssa_discard gate (SSA<r_ssaDISCARD or the
//	gradient/hash fade band), which render_spot_smap's call passes as true,
//	matching R4's static-insert leaf gate for spot shadows.
u32 g_spot_smap_static_ssa_rejected = 0;

//	Same shape as the spot globals above, one call (render_point_smap) later -
//	a PER-FACE static subtotal, not a per-round one: render_point_smap runs
//	once per face, resets these at its own top (before its early-out guards,
//	matching g_spot_smap_static_considered's reset position), and the caller
//	(r5_rendertarget.cpp's phase_accumulate, which already sums
//	considered/draws across all six faces into
//	point_faces_considered/point_faces_drawn) accumulates these two into its
//	own point_faces_static_considered/_draws right after each of its six calls
//	- the acceptance bar the contract names ("considered = gathered- set size")
//	needs a value that is NOT also carrying the dynamic walk's delta the way
//	the combined per-face considered/draws out-params already do.
u32 g_point_smap_static_considered = 0;
u32 g_point_smap_static_draws = 0;
//	Per-face SSA-discard reject counter, same shape as
//	g_point_smap_static_draws above - reset at render_point_smap's own top,
//	summed by phase_accumulate's six-face loop into
//	point_faces_static_ssa_rejected. Counts casters rejected by the same
//	apply_ssa_discard gate render_point_smap's render_smap_static_cached
//	call passes as true (r5.h's declaration comment).
u32 g_point_smap_static_ssa_rejected = 0;
//	Per-face grass/detail census - set TRUE by r5_render_point_smap_detail when
//	it actually issues a draw for the face just rendered, reset at the top of
//	every render_point_smap call (same reset point as the static subtotal pair
//	above), read once by phase_accumulate right after that call before the next
//	face overwrites it.
bool g_point_smap_detail_ran = false;

//	Frozen-replay cost split, accumulated across every light and face in a
//	frame and drained once a second by CRender::Render's own census block (this
//	file) - see the probe's own comment in render_smap_static_cached for the
//	two refuted hypotheses this exists to settle. `-dxdebug` only.
u64 g_smap_replay_setelem_ticks = 0;
u64 g_smap_replay_render_ticks = 0;
u32 g_smap_replay_elem_switches = 0;
u32 g_smap_replay_draws = 0;
//	Settle-window branch census for the static-caster cache, incremented in
//	render_smap_static_cached and split by CLight_R5::get_hud_mode(): a HUD
//	light's world basis is rebuilt inside the accumulation bracket every frame
//	while a world light's is not, so the two populations settle differently and
//	one pooled ratio hides which is paying for the walk. Index 0 is a world
//	light, index 1 a HUD light.
//	DENOMINATOR for all three, identically: ONE render_smap_static_cached call,
//	i.e. one (light, slot) walk - a spot light contributes one per frame, a
//	point light one per face, so fresh+frozen is the walk total and the three
//	are directly comparable without rescaling.
//	`reset` is a SUBSET of `fresh`, not a fourth branch: the slot's settle
//	counter read zero while that slot's cache still held entries from an
//	earlier walk, so the frozen list is being discarded. It counts BOTH a real
//	invalidation (an eps-gated setter, a sector-generation change, the
//	device-reset flag, or the HUD basis move) AND a walk that keeps retrying
//	because the constant ring truncated it, since a truncated walk also leaves
//	the counter at zero with a prefix cache. It deliberately does not attribute
//	which - g_r5_hud_basis_resets below is the only cause-attributed reset
//	count, and comparing the two is the point.
static u32 s_static_cache_fresh[2] = {};
static u32 s_static_cache_frozen[2] = {};
static u32 s_static_cache_reset[2] = {};
//	The one cause-attributed reset count, incremented inside
//	CLight_R5::hud_to_world_apply (r5.h) at the basis-move branch itself, so it
//	answers "how often did the >EPS gate fire" and nothing else.
//	DENOMINATOR: g_r5_hud_basis_applies, HUD-light apply brackets per frame -
//	one per HUD light per frame, NOT light-slot walks. Never fold these two
//	into the walk-site group above; the populations differ.
u32 g_r5_hud_basis_resets = 0;
u32 g_r5_hud_basis_applies = 0;
//	Per-cause m_static_caster_frames reset counters - see r5.h's
//	own extern declaration comment for which reset SITE each counts and
//	its event-vs-slot-count multiplicity. Printed/reset alongside the HUD
//	basis counters above, same census window.
u32 g_r5_br_reset_position = 0;
u32 g_r5_br_reset_rotation = 0;
u32 g_r5_br_reset_cone = 0;
u32 g_r5_br_reset_range = 0;
u32 g_r5_br_reset_spot_activate = 0;
u32 g_r5_br_reset_point_shadow = 0;
//	Per-FACE step split for render_point_smap. The replay probe above accounted
//	for only ~1 ms of a 34 ms smapP, so the remaining ~2.1 ms per face pass has
//	to be one of these four steps.
u64 g_smap_face_size_ticks = 0;
u64 g_smap_face_scope_ticks = 0;
u64 g_smap_face_static_ticks = 0;
u64 g_smap_face_dynamic_ticks = 0;
u64 g_smap_face_detail_ticks = 0;
u32 g_smap_face_passes = 0;

//	4A-3 per-face camera-cull census. Written by CRenderTarget::phase_accumulate's
//	six-face loop (extern there), printed and zeroed by CRender::Render's census
//	block as 'VK point smap: X/Y faces camera-culled'. `tested` = faces of a
//	cull-eligible light (shadowed point light, not volumetric, not HUD) whose wedge
//	was tested; `hits` = of those, how many the test rejected - counted whether or
//	not r__vk_point_face_cull applies it, so a cvar-0 capture reads the would-cull
//	rate. `lights_all` = eligible lights with all six faces rejected. `failed` =
//	faces whose render_point_smap call returned rendered == FALSE (distinct from a
//	culled face, which is never submitted). `exempt` = shadowed point lights
//	kept unculled because they are volumetric or HUD. `-dxdebug` only.
u32 g_point_face_cull_tested = 0;
u32 g_point_face_cull_hits = 0;
u32 g_point_light_cull_tested = 0;
u32 g_point_light_cull_all = 0;
u32 g_point_face_failed = 0;
u32 g_point_light_cull_exempt = 0;
//	4B-HWOCC-2 occlusion census, -dxdebug only (every increment is gated on
//	RenderDebug::Enabled() at the site), printed and zeroed once per window next to the 4A-3
//	line above as 'VK light occq:'. Written by CRenderTarget::phase_occq (eligible,
//	queried, exempt, pop-in resets), CRender::occq_apply_harvest (res_*) and
//	CRenderTarget::phase_accumulate (shadowed_rendered, would_hide).
//	  faces_eligible   faces phase_occq would have queried had no schedule or
//	                   camera-inside rule intervened: an active shadowed
//	                   point/spot light that survived EVERY cheap reject
//	                   phase_accumulate applies (LOD, sector, fog, behind-Z,
//	                   off-screen scissor, 4A-3 camera cull) and is not exempt.
//	  faces_queried    of those, faces that got a hull draw + query this frame.
//	  faces_exempt     faces of otherwise-eligible lights skipped as exempt
//	                   (volumetric, player torch, HUD, !get_occq_mode()). Reported
//	                   because r5.h's set_volumetric forces every light volumetric
//	                   when ps_ssfx_volumetric.x > 0, which empties the eligible set.
//	  res_*            harvested results applied to a live entry; res_stale =
//	                   results (or whole entries when nothing was harvested) that
//	                   could not be applied: light freed, generation changed, epoch
//	                   changed.
//	  shadowed_rendered  R: shadowed faces phase_accumulate actually rendered a
//	                   shadow map for (one per rendered spot, one per rendered
//	                   point face) - EVERY such face, exempt lights included.
//	  would_hide       W: of those R faces, how many have a stored verdict of
//	                   NOT visible per CRender::light_occq_state_visible (the raw
//	                   verdict, mode-independent) at the moment they were rendered
//	                   (state from harvests up to this frame's Begin). W/R is the
//	                   gating decision number: the fraction of faces rendered after
//	                   every other cull that a gate would have skipped. Meaningful in
//	                   mode 2; in mode 1 the gated faces are no longer rendered, so
//	                   R and W shrink to the exempt lights' faces.
//	  pop_resets       stale-hidden faces reset to visible (R5_OCCQ_STALE_FRAMES).
//	  gated_faces      4B-HWOCC-3, mode 1 only (0 in mode 2): faces phase_accumulate
//	                   skipped on the gate (a spot counts as one face).
//	                   smap_static_prefetch is not counted: it only declines
//	                   worker jobs. Window total, printed per frame.
//	  gated_lights     mode 1 only: whole lights the gate removed from the frame -
//	                   a hidden spot, or a point light every one of whose six faces
//	                   was camera-culled or gated with at least one gated.
u32 g_occq_gated_faces = 0;
u32 g_occq_gated_lights = 0;
u32 g_occq_faces_eligible = 0;
u32 g_occq_faces_queried = 0;
u32 g_occq_faces_exempt = 0;
u32 g_occq_res_visible = 0;
u32 g_occq_res_hidden = 0;
u32 g_occq_res_invalid = 0;
u32 g_occq_res_stale = 0;
u32 g_occq_shadowed_rendered = 0;
u32 g_occq_would_hide = 0;
u32 g_occq_pop_resets = 0;

//	4B-HWOCC-2 pending table and harvest. Contract: r5.h (CRender::m_occq_pending),
//	primitives: vkHW.h (VK_HW::Occq*). Render thread only.
void CRender::occq_record(u32 idx, CLight_R5* L, u32 face, const OccqIssueDiag* diag)
{
	if (R5_OCCQ_NONE == idx || idx >= R5_OCCQ_PER_SLOT)
		return;
	//	OccqBegin put the query in FrameLoopVK.frame_index's range, so that is
	//	the table row. phase_occq runs between BeginFrame and EndFrame.
	const u32 slot = FrameLoopVK.frame_index;
	if (slot >= R5_FRAMES_IN_FLIGHT)
		return;
	OccqPending& p = m_occq_pending[slot][idx];
	p.light = L;
	p.face = face;
	p.light_gen = L->occq_generation();
	p.epoch = FrameLoopVK.timeline_epoch;
	if (idx + 1 > m_occq_pending_used[slot])
		m_occq_pending_used[slot] = idx + 1;
	if (RenderDebug::Enabled())
	{
		OccqIssueProbe& probe = m_occq_probe[slot];
		probe.frame = Device.dwFrame;
		probe.vp_zmin = r5_vp_depth_min;
		probe.vp_zmax = r5_vp_depth_max;
		probe.depth_format = u32(RenderScopeVK.DepthFormat());
		probe.precise = (r__vk_light_occq_precise && HWVK.has_occlusion_query_precise) ? 1 : 0;
		if (diag)
		{
			m_occq_diag[slot][idx] = *diag;
			m_occq_diag[slot][idx].valid = 1;
		}
	}
}

void CRender::occq_note_scope(const OccqScopeProbe& probe)
{
	const u32 slot = FrameLoopVK.frame_index;
	if (slot < R5_FRAMES_IN_FLIGHT)
		m_occq_scope[slot] = probe;
}

void CRender::occq_forget_light(const CLight_R5* L)
{
	for (u32 s = 0; s < R5_FRAMES_IN_FLIGHT; ++s)
	{
		OccqPending* row = m_occq_pending[s];
		for (u32 i = 0, n = m_occq_pending_used[s]; i < n; ++i)
		{
			if (row[i].light == L)
				row[i].light = nullptr;
		}
	}
}

void CRender::occq_clear_pending()
{
	for (u32 s = 0; s < R5_FRAMES_IN_FLIGHT; ++s)
	{
		if (m_occq_pending_used[s])
			ZeroMemory(m_occq_pending[s], m_occq_pending_used[s] * sizeof(OccqPending));
		m_occq_pending_used[s] = 0;
	}
}

void CRender::occq_apply_harvest()
{
	//	The slot BeginFrame just acquired: its previous use's queries are final
	//	(BeginFrame waited on that slot's timeline value). R5_OCCQ_NONE before the
	//	first harvest and after a frame-loop Create().
	const u32 slot = HWVK.OccqHarvestSlot();
	if (slot >= R5_FRAMES_IN_FLIGHT)
		return;
	const u32 used = m_occq_pending_used[slot];
	if (0 == used)
		return; // cvar 0 / nothing issued: the whole cost of the feature is this branch

	EOccqResult res[R5_OCCQ_PER_SLOT];
	const u32 n = HWVK.OccqHarvest(slot, res, R5_OCCQ_PER_SLOT);
	const u32 frame = Device.dwFrame;
	const u64 epoch = FrameLoopVK.timeline_epoch;
	const u32 hysteresis = u32(clampr(r__vk_light_occq_hysteresis, 1, 8));
	OccqPending* row = m_occq_pending[slot];
	u32 applied_visible = 0, applied_hidden = 0;

	for (u32 i = 0; i < used; ++i)
	{
		const OccqPending& p = row[i];
		CLight_R5* L = p.light;
		//	No result (not submitted, epoch changed, rebuilt device) or an entry
		//	that no longer describes a live query: drop, never apply. L is only
		//	dereferenced once non-null - ~CLight_R5 nulls every entry naming it.
		if (i >= n || !L || p.epoch != epoch || p.face >= R5_OCCQ_FACE_SLOTS ||
		    p.light_gen != L->occq_generation())
		{
			if (RenderDebug::Enabled())
				++g_occq_res_stale;
			continue;
		}
		CLight_R5::OccqFace& f = L->occq_face(p.face);
		switch (res[i])
		{
		case EOccqResult::Visible:
			//	!= 0 samples, an intentional difference from R4's `> 4`
			//	(light_vis.cpp cullfragments): R4 counts D3D precise samples and
			//	its threshold is an anti-flicker allowance; a non-precise Vulkan
			//	occlusion result is "any sample passed" and carries no count to
			//	threshold, so any pass means visible - slightly more
			//	conservative than R4, never culls more.
			f.visible = true;
			f.inv_streak = 0;
			f.last_result_frame = frame;
			f.frame2test = frame + ::Random.randI(10, 20); // R4 delay_large_min/max
			++applied_visible;
			if (RenderDebug::Enabled())
				++g_occq_res_visible;
			break;
		case EOccqResult::Hidden:
			if (f.inv_streak < 255)
				++f.inv_streak;
			if (f.inv_streak >= hysteresis)
				f.visible = false;
			f.last_result_frame = frame;
			f.frame2test = frame + 1; // R4: a hidden light is re-tested next frame
			++applied_hidden;
			if (RenderDebug::Enabled())
				++g_occq_res_hidden;
			break;
		default: // Invalid: no usable answer, state untouched
			if (RenderDebug::Enabled())
				++g_occq_res_invalid;
			break;
		}
	}
	//	Flip probe (see m_occq_probe, r5.h): a harvest of at least 4 results that
	//	all agree is a decisive one; a decisive harvest that disagrees with the
	//	previous decisive one is the moment the whole population changed verdict.
	//	S2.7a: that harvest gets the full report (occq_log_harvest), and any other
	//	harvest with results gets its summary once per 10 s as 'VK occq probe:'.
	if (RenderDebug::Enabled())
	{
		bool flip = false, to_visible = false;
		if (applied_visible + applied_hidden >= 4 && (0 == applied_visible || 0 == applied_hidden))
		{
			const u8 regime = applied_visible ? 1 : 2;
			flip = m_occq_regime && m_occq_regime != regime;
			to_visible = 1 == regime;
			m_occq_regime = regime;
		}
		static u32 s_occq_probe_next = 0;
		if (flip || ((applied_visible + applied_hidden) && r5_throttled(s_occq_probe_next, 10000)))
		{
			u64 raw[R5_OCCQ_PER_SLOT];
			const u32 n_raw = HWVK.OccqRawSamples(slot, raw, R5_OCCQ_PER_SLOT);
			occq_log_harvest(slot, res, raw, n_raw < n ? n_raw : n, applied_visible, applied_hidden, flip, to_visible);
		}
		ZeroMemory(m_occq_diag[slot], used * sizeof(OccqIssueDiag));
	}
	//	Once-only guarantee: the slot's range is empty from here, so a second call
	//	for the same slot (HWVK.OccqHarvest returns the same cache again) finds
	//	used == 0 and returns above.
	ZeroMemory(row, used * sizeof(OccqPending));
	m_occq_pending_used[slot] = 0;
}

//	S2.7a (occq false-visible root cause). Report of one harvest, -vkdebug only.
//	Lines (grep tokens), one flip = the first four kinds back to back:
//	  VK light occq flip: ...   unchanged legacy line (regime, counts, camera, raw min/p50/max).
//	  VK occq probe: ...        same summary for a non-flip harvest, at most once per 10 s.
//	  VK occq scope: ...        slot/frame provenance and the issuing frame's first-hull draw state.
//	  VK occq stats: ...        the discriminators below.
//	  VK occq row NN: ...       flip only, the first 16 non-Invalid queries in issue order.
//	Reading `stats` (each is a count of this harvest's non-Invalid results):
//	  distinct lights/raw/wvp/ring_off   how many different values the harvest holds. Identical raw
//	      counts across different lights with different wvp = the GPU measured the same pixels.
//	  same ring_off but different wvp (H2-GPU)   a hull whose constant-ring offset equals an earlier
//	      hull's though its matrix differs: the draw bound the earlier hull's constants.
//	  same wvp across different lights (H2-CPU)   the CPU built the same matrix for two lights.
//	  one light's faces with the same raw (H5)   faces of one light, with different matrices, that
//	      returned an identical count: a counter that repeated rather than measured.
//	  shadow!=wvp / ring!=shadow   the VS shadow, or the bytes read back from the ring slice, do not
//	      hold the matrix phase_occq set (ring reads cover the first R5_OCCQ_DIAG_RING_READS hulls
//	      of the frame only: write-combined memory).
//	Reading `scope`: `depth image == scene depth image` must read match; a depth cleared in the
//	issue frame with `opens earlier` small is normal (the G-buffer clear), one cleared AFTER the scene
//	pass or on another view is H1. `viewport override` must be 0x0 and `scissor` off for a hull.
void CRender::occq_log_harvest(u32 slot, const EOccqResult* res, const u64* raw, u32 n, u32 applied_visible,
                               u32 applied_hidden, bool flip, bool to_visible)
{
	const OccqIssueProbe& probe = m_occq_probe[slot];
	const OccqScopeProbe& sp = m_occq_scope[slot];
	const OccqIssueDiag* dg = m_occq_diag[slot];
	const VK_OccqHarvestInfo& hi = HWVK.OccqHarvestInfo();
	const u32 frame = Device.dwFrame;
	typedef unsigned long long ull;

	//	Non-Invalid results in issue order; `sorted` is the same raw counts for the percentiles.
	u32 idx[R5_OCCQ_PER_SLOT];
	u64 sorted[R5_OCCQ_PER_SLOT];
	u32 nv = 0;
	for (u32 i = 0; i < n && i < R5_OCCQ_PER_SLOT; ++i)
		if (EOccqResult::Invalid != res[i])
		{
			idx[nv] = i;
			sorted[nv] = raw[i];
			++nv;
		}
	u64 raw_min = 0, raw_p50 = 0, raw_max = 0;
	if (nv)
	{
		std::sort(sorted, sorted + nv);
		raw_min = sorted[0];
		raw_p50 = sorted[nv / 2];
		raw_max = sorted[nv - 1];
	}

	//	Raw counts of this harvest's non-Invalid results: all 1 = driver booleans,
	//	small = edge pixels, large = full-hull counts.
	if (flip)
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK light occq flip: %s | %u results in one harvest at frame %u, issued frame %u | issuing "
		    "frame's last hull ran with viewport depth [%.5f %.5f], scope depth format %u (0 = none) | "
		    "camera (%.2f %.2f %.2f) | raw samples over %u results min %llu p50 %llu max %llu, precise %d",
		    to_visible ? "hidden -> visible" : "visible -> hidden", applied_visible + applied_hidden, frame,
		    probe.frame, probe.vp_zmin, probe.vp_zmax, probe.depth_format, VPUSH(Device.vCameraPosition),
		    nv, ull(raw_min), ull(raw_p50), ull(raw_max), int(probe.precise));
	else
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK occq probe: %u visible %u hidden at frame %u, issued frame %u | issuing "
		    "frame's last hull ran with viewport depth [%.5f %.5f], scope depth format %u (0 = none) | "
		    "camera (%.2f %.2f %.2f) | raw samples over %u results min %llu p50 %llu max %llu, precise %d",
		    applied_visible, applied_hidden, frame, probe.frame, probe.vp_zmin, probe.vp_zmax, probe.depth_format,
		    VPUSH(Device.vCameraPosition), nv, ull(raw_min), ull(raw_p50), ull(raw_max), int(probe.precise));

	VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK occq scope: slot %u | issued frame %u (scope probe frame %u), harvested frame %u, slot reset in frame %u "
	    "via %s, results %s rc %d for %u queries | depth image 0x%llx vs scene depth image 0x%llx (%s), scope depth "
	    "view 0x%llx format %u, extent %ux%u | scope opens %u, depth last cleared in frame %u (%u opens before this "
	    "scope's first hull, armed by %s), this scope opened with a depth clear %d, scope already open at phase entry "
	    "%d | viewport override %.0fx%.0f, scissor %s [%d %d %d %d]",
	    slot, probe.frame, sp.frame, hi.collect_frame, hi.reset_frame, hi.reset_cmd ? "cmd" : "host",
	    hi.read ? "read" : "not read", int(hi.vk_result), hi.used, ull(sp.depth_image), ull(sp.scene_depth_image),
	    sp.depth_image == sp.scene_depth_image ? "match" : "DIFFERENT", ull(sp.depth_view), sp.depth_format,
	    sp.extent_w, sp.extent_h, sp.opens, sp.depth_clear_frame, sp.opens - sp.depth_clear_opens,
	    sp.depth_clear_who ? sp.depth_clear_who : "?", int(sp.open_cleared_depth), int(sp.scope_was_open),
	    sp.vp_override_w, sp.vp_override_h, sp.scissor_enabled ? "ON" : "off", sp.scissor.x1, sp.scissor.y1,
	    sp.scissor.x2, sp.scissor.y2);

	static const u64 k_hist_hi[7] = {0, 1, 4, 16, 256, 4096, 65536};
	u32 hist[8] = {};
	u32 d_lights = 0, d_raw = 0, d_wvp = 0, d_off = 0;
	u32 same_off_diff_wvp = 0, same_wvp_diff_light = 0, same_light_same_raw = 0;
	u32 shadow_bad = 0, ring_read = 0, ring_bad = 0, push_elided = 0, stale = 0, with_diag = 0;
	u64 mode_raw = 0;
	u32 mode_n = 0;
	for (u32 a = 0; a < nv; ++a)
	{
		const u32 i = idx[a];
		const OccqIssueDiag& d = dg[i];
		const u64 r = raw[i];
		u32 h = 0;
		while (h < 7 && r > k_hist_hi[h])
			++h;
		++hist[h];
		u32 cnt = 0;
		for (u32 b = 0; b < nv; ++b)
			if (raw[idx[b]] == r)
				++cnt;
		if (cnt > mode_n)
		{
			mode_n = cnt;
			mode_raw = r;
		}
		bool new_raw = true, new_light = true, new_wvp = true, new_off = true;
		bool off_dw = false, wvp_dl = false, light_raw = false;
		for (u32 b = 0; b < a; ++b)
		{
			const u32 j = idx[b];
			const OccqIssueDiag& e = dg[j];
			if (raw[j] == r)
				new_raw = false;
			if (!d.valid || !e.valid)
				continue;
			if (e.light_id == d.light_id)
			{
				new_light = false;
				if (raw[j] == r && e.face != d.face)
					light_raw = true;
			}
			if (e.wvp_hash == d.wvp_hash)
			{
				new_wvp = false;
				if (e.light_id != d.light_id)
					wvp_dl = true;
			}
			if (e.where == d.where && e.ring_off == d.ring_off)
			{
				new_off = false;
				if (e.wvp_hash != d.wvp_hash)
					off_dw = true;
			}
		}
		d_raw += new_raw ? 1u : 0u;
		if (!d.valid)
			continue;
		++with_diag;
		d_lights += new_light ? 1u : 0u;
		d_wvp += new_wvp ? 1u : 0u;
		d_off += new_off ? 1u : 0u;
		same_off_diff_wvp += off_dw ? 1u : 0u;
		same_wvp_diff_light += wvp_dl ? 1u : 0u;
		same_light_same_raw += light_raw ? 1u : 0u;
		shadow_bad += (d.flags & OCCQ_D_SHADOW_BAD) ? 1u : 0u;
		ring_read += (d.flags & OCCQ_D_RING_READ) ? 1u : 0u;
		ring_bad += (d.flags & OCCQ_D_RING_BAD) ? 1u : 0u;
		push_elided += (d.flags & OCCQ_D_PUSH_ELIDED) ? 1u : 0u;
		stale += (d.flags & OCCQ_D_STALE_FRAME) ? 1u : 0u;
	}
	VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK occq stats: %u results, %u with issue data | distinct lights %u raw %u wvp %u ring_off %u | most "
	    "common raw %llu x%u | raw histogram 0:%u 1:%u 2-4:%u 5-16:%u 17-256:%u 257-4096:%u 4097-65536:%u "
	    ">65536:%u | same ring_off but different wvp (H2-GPU) %u, same wvp across different lights (H2-CPU) %u, "
	    "one light's faces with the same raw (H5) %u | shadow!=wvp %u, ring reads %u (ring!=shadow %u), push "
	    "elided %u, stale ring frame %u",
	    nv, with_diag, d_lights, d_raw, d_wvp, d_off, ull(mode_raw), mode_n, hist[0], hist[1], hist[2], hist[3],
	    hist[4], hist[5], hist[6], hist[7], same_off_diff_wvp, same_wvp_diff_light, same_light_same_raw,
	    shadow_bad, ring_read, ring_bad, push_elided, stale);

	if (!flip)
		return;
	const u32 rows = nv < 16u ? nv : 16u;
	for (u32 k = 0; k < rows; ++k)
	{
		const u32 i = idx[k];
		const OccqIssueDiag& d = dg[i];
		if (!d.valid)
		{
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK occq row %02u: q%u %s raw=%llu (no issue data)", k, i,
			    EOccqResult::Visible == res[i] ? "visible" : "hidden", ull(raw[i]));
			continue;
		}
		char ring_hash[16];
		if (d.flags & OCCQ_D_RING_READ)
			xr_sprintf(ring_hash, sizeof(ring_hash), "%08x", d.ring_hash);
		else
			xr_strcpy(ring_hash, sizeof(ring_hash), "-");
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK occq row %02u: q%u L%06x f%u %s %s raw=%llu wvp=%08x off=%u%c ring=%s dist=%.1f range=%.1f "
		    "flags=0x%02x",
		    k, i, d.light_id, u32(d.face), d.is_spot ? "spot" : "point",
		    EOccqResult::Visible == res[i] ? "visible" : "hidden", ull(raw[i]), d.wvp_hash, d.ring_off,
		    char(d.where), ring_hash, d.dist, d.range, d.flags);
	}
}

//	The stored verdict, whatever the mode. The staleness rule is applied HERE too,
//	not only by phase_occq's write-back: a hidden face with no result for more than
//	R5_OCCQ_STALE_FRAMES frames reads as visible, so the answer never depends on
//	whether phase_occq (which runs earlier in the frame) has reset it yet.
bool CRender::light_occq_state_visible(const CLight_R5* L, u32 face) const
{
	const CLight_R5::OccqFace& f = L->occq_face(face < R5_OCCQ_FACE_SLOTS ? face : 0);
	return f.visible || (Device.dwFrame - f.last_result_frame) > R5_OCCQ_STALE_FRAMES;
}

//	THE gate predicate (4B-HWOCC-3). TRUE = render this face/light. Only mode 1
//	ever answers FALSE, and only for a shadowed face whose stored verdict is
//	not visible. Always TRUE for: cvar 0 and 2; SVP/scope frames (phase_occq never
//	queries them); lights phase_occq exempts (volumetric, HUD, player torch,
//	get_occq_mode() cleared - their state is never written, and a light that
//	BECAME exempt keeps an old verdict that must not apply); and every face the
//	state machine has not hidden yet (never queried, generation reset by
//	occq_reset, stale). !m_accum_ready needs no test: phase_occq does not run
//	before it, so no face has left its visible default. m_hud/m_occq are read
//	directly (CRender is a friend) - get_hud_mode()/get_occq_mode() are virtual
//	and non-const.
bool CRender::light_occq_visible(const CLight_R5* L, u32 face) const
{
	if (1 != r__vk_light_occq || m_svp_frame)
		return true;
	if (light_occq_state_visible(L, face))
		return true;
	return L->get_volumetric() || L->m_hud || L->m_is_playerlight || !L->m_occq;
}



//	One shadowed spot light's depth pass. Called from CRenderTarget::
//	phase_accumulate, once per light that wins the frame's
//	R5_SPOT_SMAP_MAX_LIGHTS cap - see r5.h's comment on that cap for why R5 has
//	one and R4 does not. Statics, THEN dynamics (r5_render_smap_dynamic below).
//	A spot's own light volume is small enough that this can afford a caster
//	walk R4 itself pays for every shadowed spot, unlike the sun's per-cascade
//	walk which is already the frame's expensive one (see render_smap_dynamic).
//	the static-caster walk (per-caster frustum cull, budget check,
//	ShaderElement select, pass loop) that render_spot_smap and
//	render_point_smap both run identically over Visuals[], differing only in
//	the NoteBudgetDrop pass name. raw threshold + break cursor rather than a
//	normalised fraction - see render_scene_smap's own budget-shape note for the
//	relative-vs-absolute reasoning.: the hierarchy-flattening half of the
//	sector-scoped caster gather. Recurses through IRenderVisual::
//	get_children() (Include/xrRender/RenderVisual.h - the default answers
//	nullptr; FHierrarhyVisual overrides it to return its own `children`, and
//	FLOD inherits that override unchanged) rather than switching on V->Type the
//	way shared CDSGraphManager::add_Static does (r__dsgraph_build.cpp): "has
//	children" and "is a container, not a caster" are the SAME question asked
//	once through polymorphism, not a MT_HIERRARHY/MT_LOD type check duplicated
//	here AND in render_smap_static's own filter below. Deliberately does NOT
//	filter or cull - no shader check, no F.testSphere_dirty, no
//	MT_HIERRARHY/MT_LOD reject. It only flattens: every node reachable from
//	`V`, containers included, lands in `out`, verbatim the same shape Visuals[]
//	itself has (a flat mix of container and leaf entries - LoadVisuals loads
//	both alike, r5_loader.cpp). render_smap_static's existing per-entry loop
//	already does every one of those checks correctly for a flat array;
//	duplicating any of them here would be a second copy of that logic to keep
//	in sync, not a simplification, and would also silently change what
//	`considered` counts (the task's own census expectation is "considered =
//	gathered-set size", not "gathered-and-already-culled-set size"). MT_LOD is
//	walked exactly like MT_HIERRARHY - never stopped at, never gated on
//	distance/SSA - because get_children() answers non-null for it too (FLOD:
//	FHierrarhyVisual, no override). This matches R4's own shadow-map-phase
//	behaviour, not just convenience: add_Static's MT_LOD case unconditionally
//	calls add_leafs_Static(pV->children) whenever i_mask[fl_shmap] is set,
//	regardless of the ssa < r_ssaLOD_A impostor branch above it - a shadow
//	caster walk always wants an LOD's full-detail children, never its billboard
//	geometry, and never skips them the way a flat array's "MT_LOD == Type"
//	reject would if this recursion stopped there instead of descending.
namespace
{
	//	Prune with the caller's frustum AT EVERY NODE, exactly as R4 does. R4's
	//	static shadow capture is a single add_Static(sector->root(), frustum,
	//	mask) call whose every level tests frustum.testSAABB(vis.sphere.P,
	//	vis.sphere.R, vis.box.data(), planes) and returns on fcvNone, recursing
	//	only into partially-visible containers and switching to the untested
	//	add_leafs_Static once a node is fcvFully inside. This enumeration
	//	previously had NO test: it flattened the whole reachable tree, one
	//	xr_set insert per visual, and left every check to render_smap_static's
	//	per-entry loop. Why that mattered, measured: an 8 m muzzle-flash point
	//	light moves every frame, so set_position zeroes m_static_caster_frames
	//	(r5.h) and the FRESH branch re-gathers all six faces every frame. On an
	//	open map the seed is pOutdoorSector, whose subtree is effectively the
	//	level's whole static set, so each face enumerated ~28,422 visuals -
	//	about 341,000 red-black inserts per frame across six faces and two
	//	lights. '* VK smap face' attributed 32.84 ms of a 33.15 ms smapP to
	//	this step while the caster draw loop inside it measured 0.72 ms (vk-
	//	cold-dxdebug.log 07, firing at the pond). Output- identical, which is
	//	why it is safe: vis.box encloses every descendant, so a node the
	//	frustum rejects cannot contain a leaf the frustum would accept - the
	//	same enclosure property R4's own recursion depends on.
	//	render_smap_static still applies its per-leaf testSphere_dirty, SSA
	//	gate and element resolve to everything that survives, so the admitted
	//	caster set does not change; only the number of candidates walked to
	//	find it does. NOTE for census readers: the 'considered' column
	//	therefore now counts the PRUNED candidate set (R4's own semantic - it
	//	never counted unreachable subtrees either), not the flat reachable-tree
	//	size it reported before this landed.
	//	3A-3: runs over the dense walk tables (CRender::m_walk_*) with a
	//	per-walk stamp for dedup instead of a per-call xr_set. Thread-safe: it
	//	reads the shared visuals strictly read-only, so independent calls with
	//	their own R5_WalkScratch run concurrently (3A-4 local-light jobs).
	struct R5GatherCtx
	{
		const xr_vector<dxRender_Visual*>& visuals;
		const xr_vector<u32>& child_begin;
		const xr_vector<u32>& children;
		const xr_vector<u32>& sector_root;
		R5_WalkScratch& seen;
		xr_vector<dxRender_Visual*>& out;
	};

	//	Subtree already known fully inside the frustum: no further tests
	//	(R4's add_leafs_Static). Candidates only - render_smap_static's own
	//	per-leaf testSphere_dirty still decides admission, so a skipped test can
	//	never add a caster the exact test would reject.
	void enumerate_visual_subtree(const R5GatherCtx& G, u32 vi)
	{
		if (G.seen.seen(vi))
			return;
		G.seen.mark(vi);
		G.out.push_back(G.visuals[vi]);
		for (u32 k = G.child_begin[vi], e = G.child_begin[vi + 1]; k < e; ++k)
			enumerate_visual_subtree(G, G.children[k]);
	}

	void enumerate_visual_tree(const R5GatherCtx& G, u32 vi, const CFrustum& F, u32 planes)
	{
		dxRender_Visual* V = G.visuals[vi];
		//	Non-const because CFrustum::testSAABB takes its centre by non-const
		//	reference and reduces test_mask in place; a stack copy keeps the
		//	shared visual untouched (hazard 3).
		Fvector c = V->vis.sphere.P;
		const EFC_Visible vis = F.testSAABB(c, V->vis.sphere.R, V->vis.box.data(), planes);
		if (fcvNone == vis)
			return;
		//	Test before insert: the stamp is set only for a node that passed the
		//	frustum, so a node pruned here stays reachable by a later sector.
		if (G.seen.seen(vi))
			return;
		G.seen.mark(vi);
		G.out.push_back(V);
		for (u32 k = G.child_begin[vi], e = G.child_begin[vi + 1]; k < e; ++k)
		{
			if (fcvFully == vis)
				enumerate_visual_subtree(G, G.children[k]);
			else
				enumerate_visual_tree(G, G.children[k], F, planes);
		}
	}

	//	Per-call scratch object SectorVisitor/xr_delegate binds to - a free
	//	function or object+member pair only, no capturing lambdas
	//	(r5_sectors.h's own comment on SectorVisitor explains why: no heap
	//	allocation, no captures).
	struct SectorCasterCollector
	{
		const R5GatherCtx* ctx;
		//	The caller's own shadow frustum, used to prune each sector subtree
		//	the way R4's add_Static does - see enumerate_visual_tree's comment
		//	above.
		const CFrustum* frustum = nullptr;
		//	Fix: piggybacked is_sector_visible(reach_target) answer - see
		//	gather_sector_casters' own declaration comment (r5.h).
		CSector_R5* reach_target = nullptr;
		bool* out_reached = nullptr;

		void on_sector(CSector_R5* S)
		{
			if (S && reach_target && S == reach_target && out_reached)
				*out_reached = true;
			if (S && frustum)
			{
				const u32 root = ctx->sector_root[S->id];
				if (R5_NO_VISUAL != root)
					enumerate_visual_tree(*ctx, root, *frustum, frustum->getMask());
			}
		}
	};
}

//	The gather itself, over caller-supplied traversal/dedup scratch so a worker
//	job and the serial entry point share one body. False when `seed` is null OR
//	the per-level walk tables are not built yet (first frame, before
//	render_scene_flat's rebuild): either way the caller falls back to the flat
//	Visuals[] walk rather than drawing zero casters.
static bool r5_gather_casters(const CRender& R, CSector_R5* seed, const CFrustum& F, const Fvector& vBase,
                              const Fmatrix& mFullXFORM, xr_vector<dxRender_Visual*>& out,
                              SectorTraverseStats* stats, CSector_R5* reach_target, bool* out_reached,
                              R5_SectorFrustums& frustums, R5_WalkScratch& scratch)
{
	out.clear();
	if (out_reached)
		*out_reached = false;
	if (!seed || !R.walk_tables_ready())
		return false;

	frustums.reset(R.m_sectors.size());
	scratch.begin(R.Visuals.size());
	R5GatherCtx ctx{R.Visuals, R.m_walk_child_begin, R.m_walk_children, R.m_walk_sector_root, scratch, out};
	SectorCasterCollector collector{&ctx, &F, reach_target, out_reached};
	TraverseSectors(seed, F, vBase, mFullXFORM, xr_make_delegate(&collector, &SectorCasterCollector::on_sector), stats,
	                0, nullptr, &frustums);
	return true;
}

bool CRender::gather_sector_casters(CSector_R5* seed, const CFrustum& F, const Fvector& vBase,
                                     const Fmatrix& mFullXFORM, xr_vector<dxRender_Visual*>& out,
                                     SectorTraverseStats* stats, CSector_R5* reach_target, bool* out_reached)
{
	const bool ok = r5_gather_casters(*this, seed, F, vBase, mFullXFORM, out, stats, reach_target, out_reached,
	                                  m_gather_frustums, m_gather_scratch);
	//	Render thread: the debug report for this traverse, fed the stats it just
	//	produced (the in-call logging was removed from TraverseSectors).
	if (ok && stats)
		R5_TraverseReport(seed, vBase, 0, *stats);
	return ok;
}

//	Forward declaration: the definition sits with the other flora-census
//	statics further down (near render_scene_flat, which owns the 1 Hz report),
//	but render_smap_static below is compiled first and calls it at both of its
//	returns. `static` here matches the definition's linkage - without this the
//	file does not compile (C3861).
static void r5_flora_smap_census_add(u32 considered, u32 admitted, u32 rej_type_filter, u32 rej_frustum,
                                      u32 rej_ssa, u32 rej_no_element, u32 rej_starved);

//	Out_cache records exactly what this loop resolves and draws - see
//	The generic walk returns false when its real budget cuts a bounded
//	caster list short; its caller must not advance any cache/progress state
//	on that truncated result. The local-light cached wrapper supplies an
//	unbounded boundary and retains its own fresh-walk completion handling.
//	The generic caller decides whether a bounded result may advance its own
//	progress state.
bool CRender::render_smap_static(const xr_vector<dxRender_Visual*>& casters, const CFrustum& F, u64 budget,
                                  u32& considered, u32& draws, LPCSTR budget_pass,
                                  xr_vector<CachedStaticCasterDraw>* out_cache, bool apply_ssa_discard,
                                  u32* out_ssa_rejected, ESmapSplitKind kind, bool* out_forward_seen)
{
	out_cache->clear();
	//	Flora-specific local tally, fed into r5_flora_smap_census_add (r5.cpp,
	//	ahead of render_scene_flat) at every return below - this function has
	//	no per-call report of its own (see that aggregator's own comment for
	//	why: too many calls/frame for a per-call print).
	u32 flora_considered = 0, flora_admitted = 0, flora_rej_type_filter = 0, flora_rej_frustum = 0,
	    flora_rej_ssa = 0, flora_rej_no_element = 0, flora_rej_starved = 0;
	//	SmapSplit: `kind` picks which per-kind bucket this walk's cull/
	//	resolve/draw ticks land in - SMAP_SPLIT_COUNT (no current caller) sinks
	//	into a call-local dummy instead of indexing the array out of bounds.
	//	`considered` param already counts every candidate visited (pre-
	//	existing); g_smap_split_gathered below is `casters.size()` - the
	//	candidate list BEFORE this walk's own cull, same distinction 'VK rain
	//	smap:' already draws between "candidates" and "considered".
	u64 split_dummy_ticks = 0;
	u32 split_dummy_count = 0;
	u64* cull_accum = (kind < SMAP_SPLIT_COUNT) ? &g_smap_split_cull_ticks[kind] : &split_dummy_ticks;
	u64* resolve_accum = (kind < SMAP_SPLIT_COUNT) ? &g_smap_split_resolve_ticks[kind] : &split_dummy_ticks;
	u64* draw_accum = (kind < SMAP_SPLIT_COUNT) ? &g_smap_split_draw_ticks[kind] : &split_dummy_ticks;
	u32* drawn_count = (kind < SMAP_SPLIT_COUNT) ? &g_smap_split_drawn[kind] : &split_dummy_count;
	if (RenderDebug::Enabled() && kind < SMAP_SPLIT_COUNT)
		g_smap_split_gathered[kind] += u32(casters.size());
	//	W5-D4 rain site (-dxdebug only, measures, never changes submission):
	//	one pass per call, finished by the destructor on every return below.
	const bool probe_rain = RenderDebug::Enabled() && SMAP_SPLIT_RAIN == kind;
	R5MdiRun probe_mdi(s_mdi_probe.site[3], true, probe_rain);
	for (dxRender_Visual* V : casters)
	{
		++considered;
		//	SmapSplit cull bucket (through resolve/draw below via Switch()) - see
		//	ScopedStepTick's own comment (r5.h) for why one guard covers every
		//	`continue`/`return` in this iteration untouched.
		ScopedStepTick step(cull_accum);
		//	Computed before either filter below so flora_considered counts
		//	every flora candidate THIS function actually receives, not just
		//	the survivors - gather_sector_casters (the caller) already did
		//	sector-owner/sector-reached filtering before building `casters`,
		//	so this function's own admission surface is exactly the two
		//	`continue`s below (type/shader/shadow-flag, then frustum) plus
		//	the ssa-discard/budget/element gates further down; nothing here
		//	duplicates a sector-level rejection because this function never
		//	sees one.
		const bool is_flora = (V && (MT_TREE_ST == V->Type || MT_TREE_PM == V->Type));
		if (is_flora)
			++flora_considered;
		if (!V || MT_HIERRARHY == V->Type || MT_LOD == V->Type || !V->shader ||
		    V->flags.test(IRenderVisualFlags::eNoShadow))
		{
			if (is_flora)
				++flora_rej_type_filter;
			continue;
		}
		if (!F.testSphere_dirty(V->vis.sphere.P, V->vis.sphere.R))
		{
			if (is_flora)
				++flora_rej_frustum;
			continue;
		}

		const float distSQ = Device.vCameraPosition.distance_to_sqr(V->vis.sphere.P) + EPS;

		//	R4 parity gate, r_dsgraph_insert_static verbatim - opt-in per
		//	caller (see the declaration comment in r5.h for which callers pass
		//	true). Same exemption, same hard-cutoff-then-gradient- fade shape
		//	render_scene_flat's own static walk already applies (r5.cpp) - a
		//	caster this rejects is one R4's own r_dsgraph_capture_static would
		//	never have drawn into ITS shadow/shelter map either, so this only
		//	removes casters R4 itself already excludes.
		if (apply_ssa_discard)
		{
			const ShaderElement* sh_d = V->shader->E[4]._get();
			const bool exempt =
			    V->flags.test(IRenderVisualFlags::eIgnoreOptimization) || (sh_d && sh_d->flags.bEmissive);
			if (!exempt)
			{
				const float ssa = V->vis.sphere.R * V->vis.sphere.R / distSQ;
				bool reject = ssa < r_ssaDISCARD;
				if (!reject)
				{
					const float fade_start = r_ssaDISCARD * ps_r__ssaDISCARD_fade_k;
					if (ssa < fade_start)
					{
						const float survival = (ssa - r_ssaDISCARD) / (fade_start - r_ssaDISCARD);
						const float val = GetFvectorHash(V->vis.sphere.P) * (1.f / 4294967296.f);
						reject = val > _powf(survival, ps_r__ssaDISCARD_exp);
					}
				}
				if (reject)
				{
					if (out_ssa_rejected)
						++*out_ssa_rejected;
				if (is_flora)
					++flora_rej_ssa;
					continue;
				}
			}
		}

		if (ConstantRingVK.cursor >= budget)
		{
			ConstantRingVK.NoteBudgetDrop(budget_pass, budget, ConstantRingVK.cursor);
			if (RenderDebug::Enabled() && kind < SMAP_SPLIT_COUNT)
				++g_smap_split_budget_breaks[kind];
			if (is_flora)
				++flora_rej_starved;
			r5_flora_smap_census_add(flora_considered, flora_admitted, flora_rej_type_filter,
			                          flora_rej_frustum, flora_rej_ssa, flora_rej_no_element,
			                          flora_rej_starved);
			return false;
		}

		step.Switch(resolve_accum);
		ShaderElement* E = rimp_select_sh_static(V, distSQ);
		if (!E)
		{
			if (is_flora)
				++flora_rej_no_element;
			continue;
		}
		if (is_flora)
			++flora_admitted;
		//	R4 bForward_Shadows half 1/2 (lights_render.cpp): a static leaf
		//	whose resolved element carries a forward-priority or strict-
		//	sorted flag is what r_dsgraph_insert_static routes into R4's
		//	mapStaticPasses[1][0]/mapStaticSorted.Sorted. Reported to the
		//	caller for its accumulation-time element pick (SE_L_TRANSLUENT vs
		//	NORMAL/FULLSIZE). The strict half of the same flag also changes
		//	what THIS walk submits - see the per-caller pass contract below.
		if (out_forward_seen && (E->flags.iPriority / 2 != 0 || E->flags.bStrictB2F))
			*out_forward_seen = true;
		step.Switch(draw_accum);
		//	Pass contract for a static leaf, and it is not the same for this
		//	walk's three call paths - render_spot_smap and render_point_smap
		//	through render_smap_static_cached, and render_rain_smap directly.
		//	r_dsgraph_insert_static (r__dsgraph_build.cpp) resolves the leaf's
		//	element and then routes on two properties of it: shader_priority
		//	(iPriority / 2) both gates admission, through
		//	i_mask[shader_priority], and selects the
		//	mapStaticPasses[shader_priority][iPass] bucket, while bStrictB2F
		//	diverts to mapStaticSorted.Sorted before any per-pass enqueue
		//	happens.
		//	Spot and point draw a strict leaf ONCE - their phases call
		//	r_dsgraph_render_graph_sorted (r__dsgraph_render.cpp), which
		//	reaches it through set_Element's default pass argument, and the
		//	sun's own inline cascade walk applies the same one-pass bound.
		//	RAIN draws NEITHER a strict nor a secondary-priority leaf, and for
		//	ONE reason rather than two special cases: R4's rain capture and
		//	its drain both cover the priority-0 per-pass graph and nothing
		//	else. Its graph is constructed with i_mask {deffered, shmap} only
		//	(GMRainWet, r4.h), so i_mask[fl_forward] is FALSE and a leaf whose
		//	shader_priority is non-zero is rejected at insert - it never
		//	enters the rain graph at all; and its draw is the single
		//	r_dsgraph_render_graph(0) call (r4_R_rain.cpp), so a strict leaf,
		//	which the insert filed into mapStaticSorted.Sorted, is never
		//	drained either. Both flags therefore mean the same thing here:
		//	nothing in R4's rain map, hence the skip below. Those two
		//	containers are still READ by that phase - they feed the
		//	bForward_Shadows test that decides whether to OPEN it - but
		//	nothing ever renders them.
		//	Nothing else is excluded, on any path: a non-strict, priority-0
		//	leaf is enqueued per pass and keeps every pass, rain included.
		//	The empty-pass guard is an invariant guard, not the strict-model
		//	case: it keeps the bound from indexing passes[0] on a NON-NULL
		//	element that declares no passes. CResourceManager::_CreateElement
		//	(ResourceManager.cpp) returns null for an empty pass list, so no
		//	such element exists today and the guard is defensive. The
		//	reachable case is a null ENTRY inside a non-empty list, handled
		//	per pass below.
		//	Why the one-pass bound is inert for the CURRENT corpus needs BOTH
		//	mechanisms named; either one alone has already misread as proof.
		//	(1) A C++ strict-sorting MODEL never reaches the bound:
		//	CBlender_deffer_model routes an oStrictSorting material to its
		//	FORWARD arm, whose element switch carries no SE_R2_SHADOW case, so
		//	the shadow element declares zero passes,
		//	CResourceManager::_CreateElement returns null, and the !E check
		//	above drops the leaf. (2) bStrictB2F is not a C++ constant that
		//	could be reasoned away corpus-wide: Shader.cpp initialises it
		//	FALSE and CBlender_Compile::SetParams (Blender_Recorder.cpp)
		//	overwrites it from the blender's serialised oStrictSorting, which
		//	CBlender::Compile passes for EVERY blender - so the flag is
		//	per-material data, not code, and any material may carry it.
		//	Together: the bound is inert only because the strict materials
		//	that exist resolve to a null shadow element, not because strictness
		//	is rare or compiled out. A MOUNTED (Lua) strict shadow element
		//	declaring several passes would reach it; whether the mounted
		//	corpus contains one is unaudited.
		if (E->passes.empty())
			continue;
		//	Multi-pass census before the rain skip on purpose: for rain the
		//	strict bucket is what the skip DROPS, and a count taken after it
		//	would always read zero.
		if (RenderDebug::Enabled() && kind < SMAP_SPLIT_COUNT && E->passes.size() > 1)
		{
			if (E->flags.bStrictB2F)
				++s_smap_strict_multipass[kind];
			else
				++s_smap_forward_multipass[kind];
		}
		if (SMAP_SPLIT_RAIN == kind && (E->flags.bStrictB2F || E->flags.iPriority / 2 != 0))
			continue;
		const u32 static_passes = E->flags.bStrictB2F ? 1u : E->passes.size();
		for (u32 iPass = 0; iPass < static_passes; ++iPass)
		{
			if (E->passes[iPass] == nullptr)
				continue;
			RCache.set_Element(E, iPass);
			{
				const float ssa = V->vis.sphere.R * V->vis.sphere.R / distSQ;
				const float LOD = calcLOD(ssa, V->vis.sphere.R);
				set_LOD(LOD);
				//	Spot/point smap static gather draw - same reasoning as the
				//	sun-cascade static caster loop. Stamped right before
				//	Render() below.
				r5_vk_demand_touch_pass(E->passes[iPass]._get(), ssa, r5_vk_demand_flags_for(V, E), EVkDemandPath::SmapStatic);
				if (probe_rain)
					probe_mdi.note(V, E->passes[iPass]._get());
				V->Render(LOD);
				out_cache->push_back({V, E, iPass, LOD, ssa});
			}
			++draws;
			if (RenderDebug::Enabled())
				++*drawn_count;
		}
	}
	r5_flora_smap_census_add(flora_considered, flora_admitted, flora_rej_type_filter, flora_rej_frustum,
	                          flora_rej_ssa, flora_rej_no_element, flora_rej_starved);
	return true;
}

//	3A-4: the pure-CPU cull half of render_smap_static for the local lights'
//	unbounded-budget fresh walk (no ConstantRingVK budget check - the cached
//	wrapper passes VkDeviceSize(-1), which can never trip), producing in `J`
//	exactly what that loop would have drawn, plus the counters it would have
//	accumulated. No RCache / Vulkan call, no globals written, `phase` never
//	read (the shadow element is taken directly: hazard 2), frustum tests on a
//	stack copy of the sphere centre (hazard 3) - so it runs on a worker or
//	inline unchanged. KEEP IN STEP with render_smap_static's per-visual
//	admission (type filter, testSphere_dirty, SSA gate, element, pass bound):
//	rain and the null-seed flat fallback still use that function.
void CRender::smap_static_collect(const xr_vector<dxRender_Visual*>& casters, const CFrustum& F,
                                  bool apply_ssa_discard, R5LightWalkJob& J) const
{
	J.items.clear();
	J.gathered = u32(casters.size());
	J.considered = J.ssa_rejected = 0;
	J.forward_seen = false;
	J.strict_multipass = J.forward_multipass = 0;
	J.flora_considered = J.flora_admitted = J.flora_rej_type_filter = J.flora_rej_frustum = 0;
	J.flora_rej_ssa = J.flora_rej_no_element = 0;
	for (dxRender_Visual* V : casters)
	{
		++J.considered;
		const bool is_flora = (V && (MT_TREE_ST == V->Type || MT_TREE_PM == V->Type));
		if (is_flora)
			++J.flora_considered;
		if (!V || MT_HIERRARHY == V->Type || MT_LOD == V->Type || !V->shader ||
		    V->flags.test(IRenderVisualFlags::eNoShadow))
		{
			if (is_flora)
				++J.flora_rej_type_filter;
			continue;
		}
		Fvector centre = V->vis.sphere.P;
		if (!F.testSphere_dirty(centre, V->vis.sphere.R))
		{
			if (is_flora)
				++J.flora_rej_frustum;
			continue;
		}
		const float distSQ = Device.vCameraPosition.distance_to_sqr(V->vis.sphere.P) + EPS;
		const float ssa = V->vis.sphere.R * V->vis.sphere.R / distSQ;
		if (apply_ssa_discard)
		{
			const ShaderElement* sh_d = V->shader->E[4]._get();
			const bool exempt =
			    V->flags.test(IRenderVisualFlags::eIgnoreOptimization) || (sh_d && sh_d->flags.bEmissive);
			if (!exempt)
			{
				bool reject = ssa < r_ssaDISCARD;
				if (!reject)
				{
					const float fade_start = r_ssaDISCARD * ps_r__ssaDISCARD_fade_k;
					if (ssa < fade_start)
					{
						const float survival = (ssa - r_ssaDISCARD) / (fade_start - r_ssaDISCARD);
						const float val = GetFvectorHash(V->vis.sphere.P) * (1.f / 4294967296.f);
						reject = val > _powf(survival, ps_r__ssaDISCARD_exp);
					}
				}
				if (reject)
				{
					++J.ssa_rejected;
					if (is_flora)
						++J.flora_rej_ssa;
					continue;
				}
			}
		}
		ShaderElement* E = V->shader->E[SE_R2_SHADOW]._get();
		if (!E)
		{
			if (is_flora)
				++J.flora_rej_no_element;
			continue;
		}
		if (is_flora)
			++J.flora_admitted;
		if (E->flags.iPriority / 2 != 0 || E->flags.bStrictB2F)
			J.forward_seen = true;
		if (E->passes.empty())
			continue;
		if (E->passes.size() > 1)
		{
			if (E->flags.bStrictB2F)
				++J.strict_multipass;
			else
				++J.forward_multipass;
		}
		//	Spot/point draw a strict-B2F leaf once (r_dsgraph_render_graph_sorted
		//	reaches it through set_Element's default pass) - see
		//	render_smap_static's pass-contract comment.
		const u32 static_passes = E->flags.bStrictB2F ? 1u : u32(E->passes.size());
		const float LOD = calcLOD(ssa, V->vis.sphere.R);
		for (u32 iPass = 0; iPass < static_passes; ++iPass)
		{
			if (E->passes[iPass] == nullptr)
				continue;
			J.items.push_back({V, E, iPass, LOD, ssa});
		}
	}
	//	State-grouped draw order, total (no two entries share a visual and
	//	pass), so the cached list - which the frozen replay reuses for 32+
	//	frames - is identical between the worker and inline schedulers.
	std::sort(J.items.begin(), J.items.end(),
	          [](const CachedStaticCasterDraw& a, const CachedStaticCasterDraw& b)
	          {
		          if (a.E != b.E)
			          return a.E < b.E;
		          if (a.iPass != b.iPass)
			          return a.iPass < b.iPass;
		          return a.V < b.V;
	          });
}

void CRender::smap_static_join()
{
	if (!m_lightpf_pending)
		return;
	m_lightpf_tasks.wait();
	m_lightpf_pending = false;
}

//	Claims the prefetched job for exactly this walk, or nullptr. Every input
//	the walk derives its result from must match what the job was built from:
//	light, slot, kind, seed sector, xform (which fixes the frustum) and apex,
//	all for THIS Device frame - anything else (a light that moved between the
//	prefetch and the call, a stale job from an earlier Render) falls back to
//	the inline walk.
R5LightWalkJob* CRender::smap_static_claim(CLight_R5* L, u32 slot, CSector_R5* seed, const Fvector& vBase,
                                           const Fmatrix& xform, ESmapSplitKind kind)
{
	if (!m_lightpf_count)
		return nullptr;
	smap_static_join();
	for (u32 i = 0; i < m_lightpf_count; ++i)
	{
		R5LightWalkJob& J = m_lightpf_jobs[i];
		if (J.consumed || J.L != L || J.slot != slot || J.kind != kind || J.seed != seed ||
		    J.frame != Device.dwFrame || 0 != memcmp(&J.xform, &xform, sizeof(Fmatrix)) ||
		    0 != memcmp(&J.vBase, &vBase, sizeof(Fvector)))
			continue;
		J.consumed = true;
		return &J;
	}
	return nullptr;
}

//	Builds a job for every unfrozen spot / point-face static walk the light
//	accumulation is about to request and runs their gather + cull on workers.
//	Called from Render() inside the hud_to_world bracket, right before
//	phase_accumulate, so light positions are the ones the walk will see. The
//	candidate set is a cheap superset of what phase_accumulate actually walks
//	(it also applies the sector-visibility and screen-rect gates, which this
//	does not replicate); a job nothing claims costs worker time only. Serial
//	part (hazard 7 analogue): per-light xform/frustum build and seed
//	resolution, both of which touch shared light state or the CDB ray query.
void CRender::smap_static_prefetch()
{
	smap_static_join();
	m_lightpf_count = 0;
	if (!r__vk_mt_smap_cull || !walk_tables_ready())
		return;
	const CEnvDescriptorMixer* fog_env =
	    (g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
	    ? g_pGamePersistent->Environment().CurrentEnv : nullptr;
	if (!fog_env)
		return;
	//	4A-3: the camera frustum phase_accumulate culls point faces against,
	//	built the same way (current Device.mFullTransform, LRTB + far, no near).
	CFrustum point_cull_cam;
	const bool point_cull_cam_ready = 0 != r__vk_point_face_cull;
	if (point_cull_cam_ready)
		point_cull_cam.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB | FRUSTUM_P_FAR);
	//	Fixed pool: tasks hold pointers into it, so it must never reallocate
	//	while they run.
	constexpr u32 kMaxJobs = 48;
	if (m_lightpf_jobs.size() != kMaxJobs)
		m_lightpf_jobs.resize(kMaxJobs);

	for (CLight_R5* L : v_all_lights)
	{
		if (!L->get_active())
			continue;
		const IRender_Light::LT type = L->get_type();
		if (type != IRender_Light::POINT && type != IRender_Light::SPOT)
			continue;
		if (!L->is_shadowing())
			continue;
		if (L->get_shadow() && !g_r5_noshadows && L->get_LOD() <= ps_r2_shadow_lod_min)
			continue;
		{
			Fvector fog_P;
			float fog_R;
			L->registration_sphere(fog_P, fog_R);
			if (Device.vCameraPosition.distance_to_sqr(fog_P) > _sqr(fog_env->fog_distance))
				continue;
		}
		{
			Fvector posVS;
			Device.mView.transform_tiny(posVS, L->get_position());
			if (posVS.z + L->get_range() * 0.95f < 0.f)
				continue;
		}
		const u32 first = 0;
		const u32 last = (IRender_Light::SPOT == type) ? 1u : 6u;
		CSector_R5* seed = nullptr;
		for (u32 slot = first; slot < last; ++slot)
		{
			//	4A-3: a face phase_accumulate will camera-cull (same eligibility,
			//	same current-frame matrix) never claims its job, so do not spend
			//	worker time on it. A mismatch with the accumulate-side decision
			//	is harmless: an unclaimed job costs worker time, a missing one
			//	falls back to the inline walk.
			if (point_cull_cam_ready && IRender_Light::POINT == type && !L->get_volumetric() &&
			    !L->get_hud_mode() && point_face_camera_culled(L, slot, point_cull_cam))
				continue;
			//	4B-HWOCC-3: a face (or spot) the occlusion gate will skip never
			//	claims its job either. The verdict read here is the one
			//	phase_accumulate reads: it is only written by Begin()'s harvest and
			//	by CRenderTarget::phase_occq (Render, before this call), and neither
			//	runs between here and the accumulate loop. Same predicate, so a
			//	mismatch cannot arise within a frame; an unclaimed job would only
			//	cost worker time.
			if (!light_occq_visible(L, slot))
				continue;
			//	Same settle test render_smap_static_cached applies, including its
			//	generation reset (read here, applied there).
			const u32 frames = (L->m_static_caster_gen != m_sectors_generation) ? 0u : u32(L->m_static_caster_frames[slot]);
			if (frames >= 32u)
				continue;
			if (m_lightpf_count >= kMaxJobs)
				break;
			if (!seed)
			{
				seed = L->resolve_smap_sector();
				if (!seed)
					break; // the flat fallback path owns this light
			}
			R5LightWalkJob& J = m_lightpf_jobs[m_lightpf_count++];
			J.L = L;
			J.slot = slot;
			J.kind = (IRender_Light::SPOT == type) ? SMAP_SPLIT_SPOT : SMAP_SPLIT_POINT;
			J.frame = Device.dwFrame;
			J.seed = seed;
			J.consumed = false;
			J.vBase = L->get_position();
			if (IRender_Light::SPOT == type)
				build_spot_xform(L, J.xform, J.F);
			else
			{
				Fvector centre;
				float radius;
				build_point_xform(L, slot, J.xform, J.F, centre, radius);
			}
		}
	}
	if (!m_lightpf_count)
		return;
	for (u32 i = 0; i < m_lightpf_count; ++i)
	{
		m_lightpf_tasks.run(
		    [this, i]()
		    {
			    R5LightWalkJob& J = m_lightpf_jobs[i];
			    r5_gather_casters(*this, J.seed, J.F, J.vBase, J.xform, J.casters, &J.trav, pOutdoorSector,
			                      &J.outdoor_reached, J.frustums, J.scratch);
			    smap_static_collect(J.casters, J.F, true, J);
		    });
	}
	m_lightpf_pending = true;
}

//	R4's light:: m_moving_frames static-caster cache, ported faithfully - see
//	CLight_R5::m_static_caster_cache's own comment (r5.h) for the full
//	mechanism this implements. Two branches: FRESH
//	(m_static_caster_frames[slot]<32u, R4's own threshold): the exact walk
//	render_spot_smap/render_point_smap always ran before this port -
//	gather_sector_casters' sector-scoped candidate set (or the flat Visuals[]
//	fallback when the light has no resolved seed sector, same fallback contract
//	gather_sector_casters' own comment documents) fed into render_smap_static,
//	which now ALSO records what it resolved into this light's cache slot.
//	Counter increments once per completed fresh walk, matching R4's
//	m_moving_frames progression. FROZEN (>=32) skips sector traversal and
//	replays the resolved (ShaderElement*, pass, LOD) list directly; the
//	replay has no budget branch in this local-light wrapper. The generic
//	render_smap_static implementation remains independently budgeted for
//	rain, while this wrapper supplies its local-light fresh walk an
//	unbounded value and preserves the completion result for cache progress.
void CRender::render_smap_static_cached(CLight_R5* L, u32 slot, CSector_R5* seed, const CFrustum& F,
                                         const Fvector& vBase, const Fmatrix& mFullXFORM,
                                         u32& considered, u32& draws,
                                         bool apply_ssa_discard, u32* out_ssa_rejected, ESmapSplitKind kind,
                                         bool* out_forward_seen)
{
	VERIFY(slot < 6);
	if (L->m_static_caster_gen != m_sectors_generation)
	{
		L->m_static_caster_gen = m_sectors_generation;
		for (u8& f : L->m_static_caster_frames) f = 0;
	}

	//	Admission callers use the resulting draw counters; this wrapper's
	//	fresh walk only advances the settle counter after the shared walk
	//	completes, and frozen replay reuses the settled cache.
	if (L->m_static_caster_frames[slot] < 32u)
	{
		//	5B: the single clear site of m_static_caster_mdi_order - every
		//	rewrite of this slot's cache (the gathered replay and
		//	render_smap_static below) happens in this branch, in the legacy
		//	order.
		L->m_static_caster_mdi_order[slot] = 0;
		//	Branch census - gate FIRST, because get_hud_mode() is virtual and
		//	must not be called on the shipping path. Sampled here rather than
		//	after the walk: render_smap_static clears out_cache at entry, so
		//	the "cache still held entries" half of the reset test is only
		//	observable before it runs.
		if (RenderDebug::Enabled())
		{
			g_smap_static_was_frozen = false;
			const u32 lk = L->get_hud_mode() ? 1u : 0u;
			++s_static_cache_fresh[lk];
			if (!L->m_static_caster_frames[slot] && !L->m_static_caster_cache[slot].empty())
				++s_static_cache_reset[lk];
		}
		//	3A-4: a gathered fresh walk goes through smap_static_collect (the
		//	pure-CPU cull half of render_smap_static) and a serial replay, whether
		//	a prefetch job already ran it on a worker or it runs inline here
		//	(r__vk_mt_smap_cull 0, or nothing claimable) - one cull, two
		//	schedulers, identical caster lists. A null seed (flat Visuals[]
		//	fallback) and the pre-first-frame no-tables case keep the original
		//	interleaved walk below.
		if (seed && apply_ssa_discard && walk_tables_ready())
		{
			R5LightWalkJob* job = smap_static_claim(L, slot, seed, vBase, mFullXFORM, kind);
			if (!job)
			{
				job = &m_inline_job;
				const u64 inline_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
				r5_gather_casters(*this, seed, F, vBase, mFullXFORM, job->casters, &job->trav, pOutdoorSector,
				                  &job->outdoor_reached, job->frustums, job->scratch);
				smap_static_collect(job->casters, F, apply_ssa_discard, *job);
				if (RenderDebug::Enabled() && kind < SMAP_SPLIT_COUNT)
					g_smap_split_gather_ticks[kind] += CPU::QPC() - inline_t0;
			}
			//	Serial reduction of everything the cull counted (hazard 6) -
			//	exactly what render_smap_static would have accumulated itself.
			if (RenderDebug::Enabled() && kind < SMAP_SPLIT_COUNT)
			{
				g_smap_split_sectors_reached[kind] += job->trav.sectors_visited;
				g_smap_split_gathered[kind] += job->gathered;
				s_smap_strict_multipass[kind] += job->strict_multipass;
				s_smap_forward_multipass[kind] += job->forward_multipass;
			}
			if (RenderDebug::Enabled())
				R5_TraverseReport(seed, vBase, 0, job->trav);
			L->m_static_caster_sector_visible[slot] = !pOutdoorSector || job->outdoor_reached;
			considered += job->considered;
			if (out_ssa_rejected)
				*out_ssa_rejected += job->ssa_rejected;
			if (out_forward_seen && job->forward_seen)
				*out_forward_seen = true;
			r5_flora_smap_census_add(job->flora_considered, job->flora_admitted, job->flora_rej_type_filter,
			                          job->flora_rej_frustum, job->flora_rej_ssa, job->flora_rej_no_element, 0);

			//	Serial replay (hazard 4: the demand stamp and every RCache call stay
			//	on the render thread); records the cache slot as it draws.
			const u64 replay_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
			L->m_static_caster_cache[slot].clear();
			for (const CachedStaticCasterDraw& D : job->items)
			{
				RCache.set_Element(D.E, D.iPass);
				set_LOD(D.LOD);
				r5_vk_demand_touch_pass(D.E->passes[D.iPass]._get(), D.ssa, r5_vk_demand_flags_for(D.V, D.E),
				                        EVkDemandPath::SmapStatic);
				D.V->Render(D.LOD);
				L->m_static_caster_cache[slot].push_back(D);
				++draws;
				if (RenderDebug::Enabled() && kind < SMAP_SPLIT_COUNT)
					++g_smap_split_drawn[kind];
			}
			if (RenderDebug::Enabled() && kind < SMAP_SPLIT_COUNT)
				g_smap_split_draw_ticks[kind] += CPU::QPC() - replay_t0;
			++L->m_static_caster_frames[slot];
			return;
		}

		static xr_vector<dxRender_Visual*> scratch;
		//	Fix (RevSectorPost re-triage): real portal reachability of
		//	pOutdoorSector from THIS walk's own seed+frustum, piggybacked onto
		//	the SAME TraverseSectors call the caster gather already pays for -
		//	see gather_sector_casters' declaration comment (r5.h) and
		//	m_static_caster_sector_visible's own comment (r5.h) for why this
		//	only updates on a fresh walk (R4-faithful staleness).
		bool outdoor_reached = false;
		//	SmapSplit gather bucket - count lives in render_smap_static itself
		//	(casters.size()), not duplicated here.
		const u64 split_gather_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
		//	SmapSplit sectors-reached: piggybacked on the same
		//	TraverseSectors call gather_sector_casters already pays for -
		//	same "free" reuse gather_sector_casters' own reach_target/
		//	out_reached pair already does for outdoor_reached above.
		SectorTraverseStats gather_stats{};
		const bool gathered = gather_sector_casters(seed, F, vBase, mFullXFORM, scratch, &gather_stats,
		                                             pOutdoorSector, &outdoor_reached);
		if (RenderDebug::Enabled() && kind < SMAP_SPLIT_COUNT)
		{
			g_smap_split_gather_ticks[kind] += CPU::QPC() - split_gather_t0;
			g_smap_split_sectors_reached[kind] += gather_stats.sectors_visited;
		}
		L->m_static_caster_sector_visible[slot] = !pOutdoorSector || (gathered && outdoor_reached);
		const bool complete = render_smap_static(gathered ? scratch : Visuals, F, VkDeviceSize(-1),
		                                          considered, draws, "smap cached",
		                                          &L->m_static_caster_cache[slot], apply_ssa_discard,
		                                          out_ssa_rejected, kind, out_forward_seen);
		if (complete)
			++L->m_static_caster_frames[slot];
		return;
	}

	if (RenderDebug::Enabled())
	{
		g_smap_static_was_frozen = true;
		++s_static_cache_frozen[L->get_hud_mode() ? 1u : 0u];
	}

	//	Split the frozen replay's CPU cost into its three candidate consumers,
	//	because two attribution guesses have already been refuted by
	//	measurement and a third must not be shipped unproven. Refuted so far:
	//	(1) SSA admission - `ssa-rej 0` on every point census line, the gate
	//	has nothing to reject for a small-radius light near the camera; (2)
	//	per-caster state setup - grouping the replay by (element, pass) and
	//	skipping redundant set_Element left smapP at 34.79 ms against
	//	34.01-37.66 ms before (reverted in). What this measures: distinct
	//	element switches (is the list actually element-diverse?), set_Element
	//	wall time, and V->Render wall time. `-dxdebug` only; the QPC pair costs
	//	nothing when the census is off.
	const bool probe = !!RenderDebug::Enabled();
	ShaderElement* probe_last_E = nullptr;
	u32 probe_last_pass = 0xffffffffu;
	//	5B: bring this slot's cache to the order r__vk_shadow_mdi wants. Not
	//	inside `if (mode)`: flipping the cvar 1 -> 0 must restore the legacy
	//	order too. Steady state is one byte compare; a re-sort happens once per
	//	freeze and once per cvar flip.
	const u8 want_mdi = u8(r5_mdi_frame().mode != 0 ? 1 : 0);
	if (L->m_static_caster_mdi_order[slot] != want_mdi)
	{
		r5_static_cache_resort(L->m_static_caster_cache[slot], want_mdi != 0);
		L->m_static_caster_mdi_order[slot] = want_mdi;
	}
	//	W5-D4: one frozen replay = one pass for the MDI probe (site 2).
	R5MdiRun probe_mdi(s_mdi_probe.site[2], true);
	//	5B: grouped submission when r__vk_shadow_mdi != 0 (see R5MdiReplay). The
	//	flush time joins the same draw bucket the per-draw span feeds.
	u64 replay_dummy_ticks = 0;
	R5MdiReplay replay(1, kind < SMAP_SPLIT_COUNT ? &g_smap_split_draw_ticks[kind] : &replay_dummy_ticks);
	for (const CachedStaticCasterDraw& D : L->m_static_caster_cache[slot])
	{
		//	Re-derived, not cached: D.E is the same resolved element the walk
		//	that froze this entry already checked in render_smap_static's own
		//	fresh-branch call above, so replaying the identical test here
		//	needs no new field on CachedStaticCasterDraw (r5.h).
		if (out_forward_seen && (D.E->flags.iPriority / 2 != 0 || D.E->flags.bStrictB2F))
			*out_forward_seen = true;
		if (probe)
		{
			if (D.E != probe_last_E || D.iPass != probe_last_pass)
			{
				++g_smap_replay_elem_switches;
				probe_last_E = D.E;
				probe_last_pass = D.iPass;
			}
			//	SmapSplit draw bucket: a frozen replay skips gather/cull/
			//	resolve entirely (the cache already resolved them, that is
			//	the whole point of freezing) - set_Element+Render is ALL the
			//	cost a replayed draw pays, so both halves of this existing
			//	probe pair fold into the one 'draw' bucket, same as a fresh
			//	walk's own bind+render fold into render_smap_static's draw
			//	bucket above.
			const u64 t0 = CPU::QPC();
			//	Frozen static-caster replay - D.ssa is the real ssa
			//	render_smap_static computed and carried forward into the cache
			//	entry (CachedStaticCasterDraw, r5.h) at the exact moment it
			//	produced D.LOD, so this is the same conversion the fresh static
			//	walk above uses, no recompute and no invented pixel estimate.
			//	Stamped right before the draw is issued (or queued).
			bool queued = false;
			if (replay.on)
			{
				r5_vk_demand_touch_pass(D.E->passes[D.iPass]._get(), D.ssa, r5_vk_demand_flags_for(D.V, D.E), EVkDemandPath::SmapStatic);
				queued = replay.queue(D.V, D.E, D.iPass, D.LOD);
			}
			u64 t2;
			if (queued)
				t2 = CPU::QPC();
			else
			{
				//	Per-draw body. A queued draw's set_Element/Render time is not
				//	split out: it never ran here (the setelem/render buckets
				//	describe the per-draw path only).
				RCache.set_Element(D.E, D.iPass);
				const u64 t1 = CPU::QPC();
				set_LOD(D.LOD);
				if (!replay.on)
					r5_vk_demand_touch_pass(D.E->passes[D.iPass]._get(), D.ssa, r5_vk_demand_flags_for(D.V, D.E), EVkDemandPath::SmapStatic);
				replay.render(D.V, D.E, D.iPass, D.LOD);
				t2 = CPU::QPC();
				g_smap_replay_setelem_ticks += t1 - t0;
				g_smap_replay_render_ticks += t2 - t1;
			}
			++g_smap_replay_draws;
			//	4C-0: frozen replays only (this branch is the frozen one), spot
			//	and point alike, by the replayed visual's own Type.
			++g_smap_frz_static_draws;
			probe_mdi.note(D.V, D.E->passes[D.iPass]._get());
			{
				const u32 vt = D.V->Type;
				++g_smap_frz_vtype[vt == MT_NORMAL ? 0u : vt == MT_LOD ? 1u : vt == MT_TREE_ST ? 2u : vt == MT_TREE_PM ? 3u : 4u];
			}
			if (kind < SMAP_SPLIT_COUNT)
			{
				g_smap_split_draw_ticks[kind] += t2 - t0;
				++g_smap_split_drawn[kind];
			}
		}
		else
		{
			bool queued = false;
			if (replay.on)
			{
				//	See the probe branch above - D.ssa carried forward from the
				//	walk that froze this cache entry.
				r5_vk_demand_touch_pass(D.E->passes[D.iPass]._get(), D.ssa, r5_vk_demand_flags_for(D.V, D.E), EVkDemandPath::SmapStatic);
				queued = replay.queue(D.V, D.E, D.iPass, D.LOD);
			}
			if (!queued)
			{
				RCache.set_Element(D.E, D.iPass);
				set_LOD(D.LOD);
				if (!replay.on)
					r5_vk_demand_touch_pass(D.E->passes[D.iPass]._get(), D.ssa, r5_vk_demand_flags_for(D.V, D.E), EVkDemandPath::SmapStatic);
				replay.render(D.V, D.E, D.iPass, D.LOD);
			}
		}
		++draws;
	}
	//	5B: submit the open group before the caller touches RCache again (the
	//	face's dynamic casters, the next face's xform/scope).
	replay.finish();
}

//	R4's translucent-shadow draw for a local light: lights_render.cpp sets
//	X.S.transluent=TRUE, calls phase_smap_spot_tsh, then draws the forward-
//	priority bucket and the strict-sorted bucket TOGETHER under one state, each
//	in a static and a dynamic half. add_Dynamic folds the DYNAMIC half of both
//	buckets into m_smap_tsh, so one back-to-front drain covers them - the same
//	stand-in render_scene_smap's own cascade drain already uses for the sun's
//	identical R4 pair, and it applies to those DYNAMIC halves only. The
//	static halves carry the same split, bounded at their own draw site:
//	r_dsgraph_insert_static (r__dsgraph_build.cpp) files a strict-B2F static
//	leaf into mapStaticSorted.Sorted and returns, and the only drain of that
//	list, r_dsgraph_render_graph_sorted (r__dsgraph_render.cpp), calls
//	set_Element with its default pass argument - so one pass is R4's own
//	count for such a leaf under a LOCAL light, and render_smap_static matches
//	it for its spot and point callers (its rain caller has a different R4
//	count - see that walk's own comment). The frozen
//	replay inherits the bound: render_smap_static is the only writer of
//	m_static_caster_cache, so a replay can only draw what that loop
//	recorded. The bound changes nothing for a C++ blender, but not because
//	every SE_R2_SHADOW arm emits one r_Pass: a strict-sorting MODEL has no
//	shadow element at all. CBlender_deffer_model routes any oStrictSorting
//	material to its FORWARD arm, whose element switch carries no
//	SE_R2_SHADOW case, so that element declares zero passes and
//	CResourceManager::_CreateElement returns null - so render_smap_static's
//	own !E check drops such a leaf before the bound is reached. Its
//	empty-pass guard is a separate invariant guard against a NON-NULL
//	passless element, which _CreateElement cannot produce; it does not
//	handle this case. bStrictB2F itself is not a C++
//	constant: Shader.cpp initialises it FALSE, and CBlender_Compile::SetParams
//	(Blender_Recorder.cpp) overwrites it from the blender's serialised
//	oStrictSorting, which CBlender::Compile passes for every blender - so any
//	material may carry it, and the bound is here for a MOUNTED (Lua) strict
//	shadow element that declares several passes. Whether the mounted corpus
//	contains such an element is unaudited.
//
//	No phase call precedes it, deliberately. R4's tsh phase is not a one-state
//	change: it re-enables colour writes, then for a real spot binds the light's
//	own SE_L_FILL element, fills a four-vertex quad covering the whole smap and
//	draws it, and for an OMNIPART clears the bound render target instead. Every
//	one of those touches the COLOUR half only. R5's local-light smap scope
//	binds NO colour attachment (phase_spot_smap_begin/phase_point_smap_begin),
//	so there is no surface for that quad or that clear to land in, and the
//	transluent accumulation element R5 selects samples depth alone - the whole
//	colour half has nothing to write into here. set_ColorWriteEnable would be
//	worse than inert: CBackend latches colorwrite_override until the next
//	set_States, so the call would leak an override into the accumulation draws
//	that follow. Depth, blend and cull come from each element's own state block
//	through set_Element, as they do in R4: its tsh pass binds the light's
//	SE_L_FILL element (r4_rendertarget_phase_smap_S.cpp), which installs that
//	element's whole state block for the quad it then draws, and the per-caster
//	set_Element in the drain below reprograms all three from the caster's own
//	block regardless. Casters reaching the depth map is the whole of the parity
//	this drain can deliver; coloured translucent shadows need that surface
//	first.
void CRender::drain_smap_tsh(u32& draws)
{
	if (m_smap_tsh.empty())
		return;
	// Back to front, R4's r_dsgraph_render_sorted order, on the same
	// bounding-sphere-centre distance add_Dynamic captured at collect time.
	//	bounding-sphere-centre distance add_Dynamic captured at collect time.
	std::sort(m_smap_tsh.begin(), m_smap_tsh.end(),
	          [](const SmapTshEntry& a, const SmapTshEntry& b) { return a.distSQ > b.distSQ; });
	for (const SmapTshEntry& t : m_smap_tsh)
	{
		//	R4 drains this population through TWO calls, and they differ in
		//	pass handling: r_dsgraph_render_sorted() draws the strict-B2F
		//	geoms through set_Element's default pass 0 (lights_render.cpp),
		//	while r_dsgraph_render_dynamic(1, true) draws the forward-priority
		//	bucket, which r__dsgraph_build enqueues per pass, so every pass
		//	lands. R5 folds both halves into one m_smap_tsh entry carrying the
		//	whole element, so the half has to be recovered here: bStrictB2F
		//	(Shader.h) is set exactly for the entries the strict branch
		//	admitted. The target is depth-only, so no pass count is visible in
		//	the result - this is submission parity, not a visual fix.
		//	Null-pass skipping is per pass below, matching the sun's drain: an
		//	element whose pass 0 is null may still carry a valid later pass,
		//	and for a forward-bucket entry that pass is one R4 would draw.
		if (t.e->passes.empty())
			continue;
		const u32 pass_count = t.e->flags.bStrictB2F ? 1u : t.e->passes.size();
		RCache.set_xform_world(t.xform);
		for (u32 iPass = 0; iPass < pass_count; ++iPass)
		{
			if (t.e->passes[iPass] == nullptr)
				continue;
			RCache.set_Element(t.e, iPass);
			apply_object(t.robj);
			apply_lmaterial();
			const float ssa = t.v->vis.sphere.R * t.v->vis.sphere.R / (t.distSQ + EPS);
			const float LOD = calcLOD(ssa, t.v->vis.sphere.R);
			set_LOD(LOD);
			//	Translucent local-light shadow caster - same demand stamp
			//	the sun's own tsh drain places, right before Render().
			r5_vk_demand_touch_pass(t.e->passes[iPass]._get(), ssa,
			    r5_vk_demand_flags_for(t.v, t.e), EVkDemandPath::SmapCasterTsh);
			t.v->Render(LOD);
			//	Counted per DRAW, not per entry: render_spot_smap and
			//	render_point_smap turn this count into out_any_casters
			//	(`draws > 0`), the ADMISSION gate - phase_accumulate drops a
			//	non-volumetric light, or a single point face, whose casters came
			//	back clear. An entry whose passes are all null must therefore
			//	not admit a light that drew nothing, and a multi-pass forward
			//	entry must not be undercounted as one. Which accumulation
			//	element gets selected is a SEPARATE signal (out_transluent, the
			//	OR of the static and dynamic forward-flag observations), not
			//	this counter.
			++draws;
		}
	}
	m_smap_tsh.clear();
}

//	Admission, re-derived from xrRender/lights_render.cpp: R4 only pushes a
//	shadowed light into L_spot_s (the batch that later gets accum_spot() +
//	render_indirect(), lights_render.cpp) when its RGraph capture found at least
//	one static OR dynamic caster (bDeffered_Shadows || bForward_Shadows); a
//	shadowed light whose capture came back EMPTY and is not volumetric hits
//	neither branch at / and is simply never accumulated that frame - not drawn
//	unshadowed either, its whole contribution drops. The else-if is the one
//	exception: a volumetric light with zero casters still joins L_spot_s so its
//	cone still marches (R4 draws it through the SAME shadowed accum_spot() path,
//	against a target that just never received a caster - depth stays at the
//	far-plane clear, so the shadow compare reads "nothing occludes").
//	out_any_casters lets the caller (phase_accumulate) apply this admission.
//	The local-light stages do not impose a separate ring-window cutoff.
//	A genuine allocation failure remains handled at this function's end;
//	the required map is never silently published as partial.
void CRender::render_spot_smap(CLight_R5* L, Fmatrix& out_xform, u32& considered, u32& draws,
                                BOOL& out_any_casters, BOOL& out_transluent)
{
	considered = 0;
	draws = 0;
	g_spot_smap_static_considered = 0;
	g_spot_smap_static_draws = 0;
	g_spot_smap_static_ssa_rejected = 0;
	g_spot_smap_dynamic_considered = 0;
	g_spot_smap_dynamic_draws = 0;
	g_spot_smap_detail_ran = false;
	out_any_casters = FALSE;
	out_transluent = FALSE;
	if (!L)
		return;
	//	Reached only when m_spot_smap_ok gated us in (phase_accumulate) and
	//	L->is_shadowing() - this light needs its map NOW. m_spot_smap_ok only
	//	verifies the ACCUMULATE pipeline's own s_smap reflection slot
	//	(r5_rendertarget.cpp's accum_init), never that rt_spot_smap itself
	//	still holds a real target - the two are independently derived, so a
	//	target that failed at CRenderTarget::create() (or was never
	//	recreated after a lost device) can reach here with m_spot_smap_ok
	//	still TRUE. Silently returning here used to leave `shadowed` TRUE
	//	(set by the caller right after this call) with no map to back it -
	//	a volumetric light would then march its cone against whatever
	//	rt_spot_smap last held, or a null texture. No lower-resolution
	//	fallback and no spill mechanism exists for a target image the way
	//	VK_ConstantRing has for constants, so this is the same "no recovery
	//	path" class vkHW.cpp's WSI failure already terminates on.
	if (!Target->rt_spot_smap)
		Debug.do_exit(make_string("VK spot shadow: light %p is shadowing but rt_spot_smap has no "
		                          "target - required map unavailable, no recovery path.",
		                          (const void*)L));

	//	Producer-boundary allocation-failure gate: sampled after the early-
	//	outs above (an untouched ring is not this call's problem) and
	//	compared once every stage below has run - see the check near this
	//	function's own end for what a nonzero delta means.
	const u32 overflow_before = ConstantRingVK.overflows_total;

	//	4A-0b: whole-call and prep timers (s_spot_* declaration comment).
	const u64 spot_all_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	CFrustum F;
	build_spot_xform(L, out_xform, F);

	//	Resize rt_spot_smap to this light's own R4-policy size BEFORE the
	//	depth-clear scope below opens - see ensure_spot_smap_size's own comment
	//	(r5_rendertarget.h) for why the ordering matters.
	//	A spot registers on its own position/range sphere, R4's spatial_move
	//	SPOT arm, so that is the sphere its size decision reads.
	const u32 spot_smap_size = r5_compute_smap_size(L, L->get_position(), L->get_range(),
	                                                L->get_direction(), L->get_cone(), 0);
	//	4C-0: this slot's previous size, left by r5_compute_smap_size (0 = cold).
	const bool dbg_size_changed = RenderDebug::Enabled() && g_smap_size_prev_dbg != 0 && g_smap_size_prev_dbg != spot_smap_size;
	Target->ensure_spot_smap_size(spot_smap_size);
	if (RenderDebug::Enabled())
		s_spot_prep_ticks += CPU::QPC() - spot_all_t0;

	const u32 saved = phase;
	phase = PHASE_SMAP;
	//	SmapSplit setup bucket: scope open (armed) + eager apply + the three
	//	xform uploads - the per-light fixed cost outside the caster walk,
	//	same span render_point_smap already isolates as its own 'scope'
	//	bucket (g_smap_face_scope_ticks).
	const u64 spot_setup_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	Target->phase_spot_smap_begin();
	//	Open the scope NOW, exactly as render_scene_smap does after
	//	phase_smap_begin (see this file's rule 1 in r5_rendertarget.cpp's
	//	header comment): set_RT/set_ZB only STAGE the target, the scope opens
	//	first draw, and the caster walk below is routinely empty - frustum
	//	culling can leave a shadowed spot with zero draws this frame.
	//	Without this call, a light that draws nothing never opens
	//	rt_spot_smap's scope, so the depth
	//	clear phase_spot_smap_begin just armed is never consumed and
	//	rt_spot_smap keeps holding whatever depth was in it before - the
	//	previous light's, or the previous frame's - while THIS light's
	//	'shadowed' flag is still TRUE and the accumulate shader compares
	//	against it, shadowing this light with another light's geometry.
	RCache.set_RT_apply();
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Fidentity);
	RCache.set_xform_project(out_xform);
	if (RenderDebug::Enabled())
		g_smap_split_setup_ticks[SMAP_SPLIT_SPOT] += CPU::QPC() - spot_setup_t0;

//	No local cap: a shadowing spot's required map uses the ring's real
//	primary/spill allocation path. Genuine allocation failure remains
//	handled by the overflow check at this function's end.

	//	R4's m_moving_frames static-caster cache, ported faithfully - see
	//	render_smap_static_cached's own comment (above) and
	//	CLight_R5::m_static_caster_cache's (r5.h) for the full mechanism. Slot
	//	0: a spot light has one walk, unlike render_point_smap's six per-face
	//	slots below. apply_ssa_discard=true - R4's r_dsgraph_insert_static SSA-
	//	discard/gradient-fade gate applies to every R4 static-shadow capture
	//	identically, spot included, so this was always the R4- faithful
	//	setting; census/measurement is g_spot_smap_static_ssa_rejected below,
	//	read by the '* VK smap slot N' line's new "(ssa-rej N)" column
	//	(r5_rendertarget.cpp).
	bool static_forward_seen = false;
	bool dbg_frozen = false;
	const u64 spot_static_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	render_smap_static_cached(L, 0, L->resolve_smap_sector(), F, L->get_position(), out_xform,
	                          considered, draws, true, &g_spot_smap_static_ssa_rejected,
	                          SMAP_SPLIT_SPOT, &static_forward_seen);
	if (RenderDebug::Enabled())
	{
		s_spot_static_ticks += CPU::QPC() - spot_static_t0;
		dbg_frozen = g_smap_static_was_frozen;
	}

	//	Static subtotal, captured before the dynamic walk below folds its own
	//	counts into the same considered/draws out-params.
	g_spot_smap_static_considered = considered;
	g_spot_smap_static_draws = draws;

//	The dynamic walk and translucent drain are also uncapped local-light
//	stages. Their fused work remains in this timing bucket.
	const u64 spot_dyn_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	m_smap_dyn_forward_seen = false;
	//	R4's transluent=TRUE half (lights_render.cpp) begins here: armed for
	//	this walk only, so add_Dynamic routes the forward-priority/strict-B2F
	//	casters it would otherwise merely observe into m_smap_tsh instead of
	//	dropping them. Disarmed the moment the walk returns - nothing after it
	//	may collect, and the drain below empties the list either way.
	m_smap_tsh_collect = true;
	r5_render_smap_dynamic(L, F, out_xform, considered, draws,
	                      Target->rt_spot_smap, "spot");
	m_smap_tsh_collect = false;
	//	R4's sorted drain, in R4's own slot. These casters are the dynamic
	//	walk's output, so their draws fold into the dynamic subtotal below and
	//	their cost into that walk's timing bucket rather than a third category.
	drain_smap_tsh(draws);
	if (RenderDebug::Enabled())
	{
		const u64 spot_dyn_ticks = CPU::QPC() - spot_dyn_t0;
		g_smap_split_draw_ticks[SMAP_SPLIT_SPOT] += spot_dyn_ticks;
		s_spot_dyn_ticks += spot_dyn_ticks;
	}

	//	Dynamic subtotal is the delta left after the static one above.
	g_spot_smap_dynamic_considered = considered - g_spot_smap_static_considered;
	g_spot_smap_dynamic_draws = draws - g_spot_smap_static_draws;

	//	Admission signal for the caller - captured BEFORE the detail/grass draw
	//	below, matching R4's own admission point: grass/detail casters never
	//	factor into whether R4 admits a light, only static+dynamic do. The tsh
	//	drain is inside that set, not beside it - R4 admits on
	//	bDeffered_Shadows || bForward_Shadows, and bForward_Shadows is the OR
	//	of a static and a dynamic half, of which this bucket is the dynamic
	//	one (the static half is drawn inline by the static walk above and
	//	reported through static_forward_seen) - so these draws count toward
	//	out_any_casters.
	out_any_casters = draws > 0;
	//	R4 bForward_Shadows (lights_render.cpp), OR of the static and dynamic
	//	halves observed above - selects SE_L_TRANSLUENT at accumulation
	//	(phase_accumulate, r5_rendertarget.cpp) instead of SE_L_FULLSIZE.
	out_transluent = static_forward_seen || m_smap_dyn_forward_seen;

	//	Grass/detail casters, its OWN gate - independent of dynamic walk above,
	//	per explicit instruction that grass/detail and translucent are separate
	//	subfeatures with independent gates. Sun cascade grass shadows are the
	//	sun path and are untouched by this call - it only ever runs from this
	//	spot-light depth pass.
	const u64 spot_detail_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	r5_render_spot_smap_detail(L);
	if (RenderDebug::Enabled())
		s_spot_detail_ticks += CPU::QPC() - spot_detail_t0;

	//	A real allocation failure inside this required map's own production:
	//	VK_ConstantRing::Alloc's primary slice was full AND its own spill
	//	buffer also failed to grow (out of device memory) somewhere in the
	//	static, dynamic, tsh or detail stage above. That stage's own draw
	//	silently lost its constants - Alloc's own documented contract is
	//	"the caller MUST skip the draw; there is no further recovery" - so
	//	rt_spot_smap now holds an unknowably incomplete map for a light
	//	whose shadow is required precisely because it must be trustworthy.
	//	Neither sampling it as a real shadow nor degrading to unshadowed is
	//	a defensible stand-in for whichever caster went missing: the same
	//	"no recovery path" class vkHW.cpp's WSI failure already terminates
	//	on, rather than papering over a corrupted local shadow map.
	if (ConstantRingVK.overflows_total != overflow_before)
		Debug.do_exit(make_string("VK spot shadow map for light %p lost a caster to a genuine "
		                          "constant-ring allocation failure mid-capture - no recovery path.",
		                          (const void*)L));

	//	Same restore render_scene_smap and render_rain_smap both carry:
	//	the caller (phase_accumulate) resumes drawing full-screen light
	//	quads right after this returns, under whatever xforms are bound.
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);
	phase = saved;
	if (RenderDebug::Enabled())
	{
		s_spot_total_ticks += CPU::QPC() - spot_all_t0;
		++s_spot_lights;
		if (!draws)
			++s_spot_zero_draw;
		//	4C-0: dyn0 = zero dynamic draws (g_spot_smap_dynamic_draws is the
		//	walk + tsh-drain delta computed above).
		++g_smap_frz_spot_total;
		if (dbg_frozen)
		{
			++g_smap_frz_spot_frozen;
			if (g_spot_smap_dynamic_draws)
				++g_smap_frz_spot_dynN;
			else
				++g_smap_frz_spot_dyn0;
			if (g_spot_smap_detail_ran)
				++g_smap_frz_detail_faces;
			if (dbg_size_changed)
				++g_smap_frz_size_changes;
		}
	}
}

//	The dynamic half of a shadowed spot's caster walk: actors, NPCs, mutants,
//	physics props. Structurally cloned from render_smap_dynamic (the sun
//	cascade's own dynamic walk, above) - same rsDrawDynamic gate, same
//	STYPE_RENDERABLE|STYPE_RENDERABLESHADOW query mask, same draw path through
//	set_Object/renderable_Render/set_Object rather than a private walk (that
//	call is where the game decides what a dynamic renderable contributes to a
//	shadow pass), and the same scope-integrity fence rebinding WITHOUT the
//	staged clear if a renderable switches scope mid-walk. Substituted: the
//	light's own frustum/xform for the cascade's, and rt_spot_smap's ZB for
//	rt_smap[cascade]'s in the fence's rebind. HOM omission carries over for the
//	same reason render_smap_dynamic gives. ignore_object: R4 passes
//	L->ignore_object into r_dsgraph_capture_dynamic so a light attached to an
//	object - the player's torch - does not shadow the hand carrying it. Read at
//	r5.h: CLight_R5:: set_ignore_object STORES the value in m_ignore, unlike
//	set_volumetric and its neighbours which deliberately discard theirs for R4
//	parity - so get_ignore_object() already holds the real object and is
//	honoured below with NO r5.h change. The gap flagged does not exist.
//	Decorative override: R4 renders ONLY L->decor_object[0..5] when any is
//	alive, skipping the spatial capture entirely. Read at r5.h:
//	CLight_R5::set_decor_object also STORES into m_decor[6] rather than
//	discarding, so the override is mirrored the same way below, through the
//	same set_Object/renderable_Render path (CObject IS-A IRenderable,
//	xr_object.h) - not R4's direct decor_object->renderable_Render(&GMLight)
//	This local-light walk uses the ring's real primary/spill capacity rather
//	than a second per-pass allowance. The caller's draw counters remain the
//	admission signal; the diagnostic census still folds dynamic work into
//	the same considered/draws totals.
//	considered/draws render_spot_smap already threads through, so the caller's
//	existing "VK lights:... %u statics, %u draws" fields (r5_rendertarget.cpp,
//	phase_accumulate) now read static+dynamic combined rather than a true
//	separate dynamic pair. That VkLog call, and the r5.h declaration a real
//	pair would need on render_spot_smap's own signature, both sit in the this
//	port's owned files - out of this port's file scope. A future edit there is
//	how the pair gets split out for real. R4's m_moving_frames-cached statics
//	do NOT apply to this function: it is the DYNAMIC walk
//	(r_dsgraph_capture_dynamic, lights_render.cpp) - actors, NPCs, physics
//	props - which R4 re-walks fresh every frame regardless of m_moving_frames,
//	unconditionally, every shadowed light, every frame (lights_render.cpp sits
//	OUTSIDE the `if (m_moving_frames<32u)` branch at that gates the STATIC walk
//	only). This function is unaffected by 's port for that reason, not because
//	the port was skipped: the static half of the SAME considered/draws pair
//	this function folds into is now cached, in render_smap_static_cached
//	`zb_target` lets this shared walk serve spot and point maps; `who` is
//	used only by the scope-leak diagnostic. Local-light callers are
//	uncapped, so admission is derived from the caller's draw count.
static void r5_render_smap_dynamic(CLight_R5* L, const CFrustum& F,
                                    const Fmatrix& out_xform, u32& considered,
                                    u32& draws, ref_rt& zb_target, LPCSTR who)
{
	if (!g_SpatialSpace || !psDeviceFlags.test(rsDrawDynamic))
		return;

	//	Decorative override: if any decor object is alive, R4 renders ONLY
	//	those and never falls through to the general capture for this light
	//	this frame - so the two branches below are mutually exclusive, R4's own
	//	if/else shape.
	CObject* decor[6];
	u32 n_decor = 0;
	for (int i = 0; i < 6; ++i)
	{
		CObject* d = L->get_decor_object(i);
		if (d && !d->getDestroy())
			decor[n_decor++] = d;
	}

	if (n_decor > 0)
	{
		for (u32 i = 0; i < n_decor; ++i)
		{
			++considered;
			IRenderable* r = decor[i];
			const u32 gen_before = RenderScopeVK.Generation();
			RImplementation.set_Object(r);
			r->renderable_Render(&RImplementation);
			RImplementation.set_Object();
			++draws;
			if (RenderScopeVK.Generation() != gen_before)
			{
				static u32 s_leak_next = 0;
				if (r5_throttled(s_leak_next, 1000))
					VkLog(ELogCategory::Gap, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK %s smap leak: decor renderable '%s' switched the render scope - rebinding",
					    who, decor[i]->cName().c_str());
				RImplementation.smap_leak_rebind(zb_target->pZRT, out_xform);
			}
		}
		return;
	}

	//	Retained scratch, function-static: this free function has no `this`
	//	to hold a member on, and its two call sites (spot, point walk below)
	//	never run concurrently or reenter each other - single render-thread
	//	walk, one light/face fully processed before the next starts. Always
//	Always empty on entry: every return past this point clears it
//	explicitly. The function-static vector avoids repeated capacity churn
//	within the single render-thread walk.
	static xr_vector<ISpatialShared> s_dyn_casters;
	const u64 dyn_query_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	g_SpatialSpace->q_frustum(s_dyn_casters, ISpatial_DB::O_ORDERED,
	                          STYPE_RENDERABLE | STYPE_RENDERABLESHADOW, F);
	if (RenderDebug::Enabled())
		g_smap_dyn_query_ticks_last = CPU::QPC() - dyn_query_t0;

	CObject* ignore = L->get_ignore_object();
	for (ISpatialShared& s : s_dyn_casters)
	{
		++considered;
		CObject* obj = s->dcast_CObject();
		if (ignore && obj == ignore)
			continue;
		IRenderable* r = s->dcast_Renderable();
		if (!r)
			continue;

		const u32 gen_before = RenderScopeVK.Generation();
		RImplementation.set_Object(r);
		r->renderable_Render(&RImplementation);
		RImplementation.set_Object();
		++draws;
		if (RenderScopeVK.Generation() != gen_before)
		{
			static u32 s_leak_next = 0;
			if (r5_throttled(s_leak_next, 1000))
			{
				VkLog(ELogCategory::Gap, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK %s smap leak: renderable '%s' switched the render scope inside a %s shadow walk - rebinding",
				    who, obj ? obj->cName().c_str() : "?", who);
			}
			RImplementation.smap_leak_rebind(zb_target->pZRT, out_xform);
		}
	}
	//	The spatial share-count is the only lock holding these alive; same
	//	release render_smap_dynamic's own version carries.
	s_dyn_casters.clear();
	return;
}
//	Grass/detail casters into a shadowed spot's depth map. R4 reference:
//	check_grass_shadow(light*, CFrustum) gates on ps_ssfx_grass_shadows.x < 3,
//	rsGrassShadow, L->vis.distance vs ps_ssfx_grass_shadows.z, and
//	ViewBase.testSphere(L->position, L->range*0.6f) - the VIEW frustum, not
//	the light's own shadow frustum, because a light can be lighting grass
//	that is itself off-camera and R4 does not want to pay for that.
//	vis.distance is the camera's distance to the light's registration-sphere
//	centre (light.cpp spatial_move's POINT/SPOT construction), not the raw
//	light position, and R4 leaves it stale-by-design and uninitialised for
//	!bOccq || bHudMode lights - metered from that same sphere centre below,
//	which is architectural parity with R4's basis, not a frame-exact match.
//	The draw site adds has_details(),
//	L->flags.bShadow, and !decorative_light, then sets fade_distance = -1 (the
//	sentinel hw_Render_dump reads as "use light_position for fade" -
//	vkDetailManager_VS.cpp) and light_position, and calls
//	Details->hw_Render(L). Rule 13, the clean route: fade_distance and
//	light_position are plain CDetailManager members, so this drives them
//	directly and passes nullptr for the light - no light instance, no light.h
//	include, no CLight_R5-to-light cast. hw_Render's declared parameter is
//	`light* L = nullptr` even under USE_VK: DetailManager.h's own USE_VK arm
//	forward-declares `class light;` instead of including light.h precisely so
//	this pointer can be passed through unresolved and never dereferenced.
//	fade_distance is restored after the draw rather than left dirty the way R4
//	does. R4 can leave it at -1 because its next consumer (the following
//	frame's grass draw) always sets it again first. R5's own equivalent,
//	CDetailManager::details_clear() (r5.cpp, called once at frame end after
//	composite/HUD), resets it to 99999 unconditionally - so leaving -1 here
//	would only be wrong for the sliver of the SAME frame between this call and
//	that reset, but multiple shadowed spots can each run this function in that
//	window, and an unrestored -1 would make the second light reuse the first
//	light's light_position through its OWN fade branch by accident.
//	Save/restore is one line and removes the ordering dependency entirely. The
//	per-instance reject, investigated rather than guessed (own instruction):
//	the obvious candidate, DetailManager_VS.cpp's
//	`L->position.distance_to_sqr(Instance.position) >= _sqr(L->range)`
//	continue, is `#if RENDER==R_R2`-only in THAT file - but that whole
//	hw_Render/hw_Render_dump block in DetailManager_VS.cpp is itself gated to
//	"not USE_DX10/DX11/VK", so it never compiles for R4 either. R4's actual
//	DX11 build takes hw_Render_dump from xrRenderDX10/dx10DetailManager_VS.cpp,
//	whose matching reject is NOT R2-gated - it is live DX11 behaviour, it is
//	just written against a dereferenced `light*` this codebase's rule 13
//	forbids porting as-is. The existing fade_distance/light_position branch in
//	vkDetailManager_VS.cpp is NOT that reject and must not be read as one - it
//	fades by a hardcoded coefficient against XZ distance only, regardless of
//	the light's actual range, and `break`s rather than `continue`s; it serves
//	the normal (non-shadow) scene pass, not this one. The real range cutoff
//	needs the light's range without dereferencing `light*`, so CDetailManager
//	now also carries light_range (DetailManager.h) alongside light_position,
//	set here from L->get_range() and read back in vkDetailManager_VS.cpp as a
//	This local-light detail arm has no per-instance budget: the caller's
//	required map uses the ring's real primary/spill allocation path, while
//	the independent grass/detail gates above remain live. It is not used by
//	the sun cascade path.
static void r5_render_spot_smap_detail(CLight_R5* L)
{
	CDetailManager* Details = RImplementation.Details;
	if (!RImplementation.has_details() || !L->is_shadowing())
		return;

	//	Check_grass_shadow's four conditions, R4 order preserved.
	if (ps_ssfx_grass_shadows.x < 3 || !psDeviceFlags2.test(rsGrassShadow))
		return;

	//	R4's vis.distance meters to the light's registration-sphere centre
	//	(light.cpp spatial_move), not the raw light position - see the header
	//	comment above for the stale-by-design caveat that keeps this
	//	architectural parity rather than a frame-exact match.
	Fvector sphere_P;
	float sphere_R;
	L->registration_sphere(sphere_P, sphere_R);
	const float distance = Device.vCameraPosition.distance_to(sphere_P);
	if (distance > ps_ssfx_grass_shadows.z)
		return;

	Fvector lpos = L->get_position();
	u32 mask = 0xff;
	if (!RImplementation.ViewBase.testSphere(lpos, L->get_range() * 0.6f, mask))
		return;

	//	Decorative override: a light restricted to specific decor objects does
	//	not cast a general grass shadow - same n_decor test
	//	r5_render_smap_dynamic already makes above.
	for (int i = 0; i < 6; ++i)
	{
		CObject* d = L->get_decor_object(i);
		if (d && !d->getDestroy())
			return;
	}


	const float saved_fade = Details->fade_distance;
	const float saved_range = Details->light_range;
	const bool saved_sector_visible = Details->light_sector_visible;
	Details->fade_distance = -1.f;
	Details->light_position = lpos;
	Details->light_range = L->get_range();
	//	Fix (RevSectorPost re-triage, was the seed-identity fast path only):
	//	real R4-faithful is_sector_visible(pOutdoorSector) - true if
	//	pOutdoorSector is portal-reachable from THIS light's own seed sector,
	//	not merely equal to it. render_smap_static_cached (above in this file)
	//	already runs a TraverseSectors walk from this exact seed+frustum to
	//	gather static casters (slot 0 for a spot); it now also records whether
	//	that walk's own recursion reached pOutdoorSector, into
	//	m_static_caster_sector_visible[0] (r5.h) - no second walk, and stale-
	//	on-freeze the same way R4's own GMLight. traverse only runs on a fresh
	//	(m_moving_frames<32u) frame, so is_sector_visible answers from whatever
	//	the LAST real traverse found on a frozen one too. A lamp seeded one
	//	portal inside a doorway now KEEPS its grass shadow here, matching R4,
	//	instead of losing it to the old identity-only reduction.
	Details->light_sector_visible = L->static_caster_sector_visible(0);
	//	Reached only past every early-out above, so "ran" here means this light
	//	actually issued a grass/detail draw, not just that the gate was open.
	g_spot_smap_detail_ran = true;
	Details->hw_Render(nullptr);
	Details->fade_distance = saved_fade;
	Details->light_range = saved_range;
	Details->light_sector_visible = saved_sector_visible;
}

//	Render_point_smap's per-face grass/detail arm, re-derived from
//	xrRender/lights_render.cpp and check_grass_shadow itself. R4 can
//	invoke check_grass_shadow/Details->hw_Render once per surviving
//	shadowed entry that also has queued shadow geometry; a shadowed
//	POINT light supplies up to six independent omnipart entries, so up
//	to six independent invocations, once per face.
//
//	check_grass_shadow's distance gate reads the light's own tracked
//	distance, metered to its REGISTERED spatial sphere - for an
//	OMNIPART sub-light that is the same face_sphere offset
//	CLight_R5::face_sphere already reproduces - so THAT gate can differ
//	per face. Its visibility gate (a frustum test against the light's
//	RAW shared position/range) reads the SAME inputs for every omnipart
//	child instead - never an offset sphere - so in isolation it returns
//	one identical answer to all six faces; see the visibility-gate call
//	site's own comment below for the cvar dependency on R4's side and
//	what this port does and does not reproduce of it. Both gates below
//	reproduce R4's actual shape exactly; visual parity outranks any
//	per-face draw-skip optimization a different sphere shape might buy.
static void r5_render_point_smap_detail(CLight_R5* L, u32 face)
{
	CDetailManager* Details = RImplementation.Details;
	if (!RImplementation.has_details() || !L->is_shadowing())
		return;

	//	Check_grass_shadow's four conditions, R4 order preserved - same gate
	//	r5_render_spot_smap_detail applies.
	if (ps_ssfx_grass_shadows.x < 3 || !psDeviceFlags2.test(rsGrassShadow))
		return;

	Fvector lpos = L->get_position();
	const float range = L->get_range();

	//	R4's own tracked distance meters from the light's REGISTERED
	//	spatial sphere, and for an OMNIPART sub-light that sphere is the
	//	same face_sphere offset CLight_R5::face_sphere already
	//	reproduces, never the raw shared position every omnipart child
	//	mirrors from its parent. check_grass_shadow's own distance gate
	//	reads that tracked value, so meter it the same way here.
	Fvector face_center;
	float face_radius;
	CLight_R5::face_sphere(lpos, r5_point_face_dir[face], range, face_center, face_radius);
	(void)face_radius; // face_sphere's shared signature; only the center is metered here
	const float distance = Device.vCameraPosition.distance_to(face_center);
	if (distance > ps_ssfx_grass_shadows.z)
		return;

	//	check_grass_shadow's own visibility test reads the light's RAW
	//	shared position/range against the camera frustum, deliberately
	//	NOT the per-face offset sphere the distance gate above uses. R4
	//	draws every omnipart child off that same shared position, so
	//	reproducing this as face_center would be a divergence, not a
	//	port.
	//
	//	There is no cvar branch at this R5 call site - both gates above
	//	run unconditionally every frame. On R4's side,
	//	r2_shadow_omnipart_vischeck selects which upstream occlusion-
	//	query state feeds a given omnipart entry before it can reach
	//	check_grass_shadow at all: at 1 (the default) each omnipart
	//	child runs its own query, independently updating both its own
	//	visibility AND its own tracked distance; at 0 only the parent's
	//	query runs, and only its visibility - never its distance - is
	//	copied onto all six children.
	//
	//	Neither mode's rendered-image equivalence is claimed here. This
	//	port's distance gate is source-proven to match R4's per-face
	//	metering only under vischeck=1, where R4 itself keeps a
	//	meaningful per-face distance; under vischeck=0 R4's own per-child
	//	distance is never refreshed, so what its distance compare
	//	actually sees in that mode was not traced, and this port's
	//	behaviour there is left unverified, not claimed equivalent.
	//
	//	Matching R4's actual gate SHAPE exactly (0.6 of the raw range
	//	about the raw position, replacing the previous ad-hoc
	//	offset/radius sphere) can still ADMIT faces the wider offset
	//	sphere previously rejected, raising grass-shadow draw cost on
	//	point lights whose camera-visible face now passes; no visual
	//	magnitude is claimed without a paired capture.
	u32 mask = 0xff;
	if (!RImplementation.ViewBase.testSphere(lpos, range * 0.6f, mask))
		return;

	//	Decorative override: same n_decor test render_point_smap's own
	//	dynamic walk and r5_render_spot_smap_detail both make.
	for (int i = 0; i < 6; ++i)
	{
		CObject* d = L->get_decor_object(i);
		if (d && !d->getDestroy())
			return;
	}


	const float saved_fade = Details->fade_distance;
	const float saved_range = Details->light_range;
	const bool saved_sector_visible = Details->light_sector_visible;
	Details->fade_distance = -1.f;
	Details->light_position = lpos;
	Details->light_range = range;
	//	Fix (RevSectorPost re-triage): real R4-faithful
	//	is_sector_visible(pOutdoorSector), per this face's own slot - see
	//	r5_render_spot_smap_detail's own comment for the full mechanism
	//	(piggybacked onto render_smap_static_cached's TraverseSectors walk,
	//	stale-on-freeze matching R4). `face` doubles as the slot index the same
	//	way it already does for render_smap_static_cached's caster cache just
	//	above (one independent walk/answer per omnipart face).
	Details->light_sector_visible = L->static_caster_sector_visible(face);
	g_point_smap_detail_ran = true;
	Details->hw_Render(nullptr);
	Details->fade_distance = saved_fade;
	Details->light_range = saved_range;
	Details->light_sector_visible = saved_sector_visible;
}

//	One face of the frame's single shadowed point light's caster walk - see
//	r5.h's declaration comment for the two-tier cull (camera-visibility
//	precheck, then per-caster frustum cull) and the per-face grass/detail arm -
//	see r5_render_point_smap_detail's own comment for that mechanism.
//	Structurally this combines the spot path's static, dynamic, and
//	grass/detail stages for one point face. Each omnipart face carries its
//	own admission signal; no local budget window is introduced.
//	omnipart[f] children into that queue as separate entries, never as one
//	unit. out_any_casters carries this face's own admission signal back to
//	the caller - see render_spot_smap's own comment for the full R4 re-
//	derivation shared by both callers.
void CRender::render_point_smap(CLight_R5* L, u32 face, Fmatrix& out_xform, u32& considered, u32& draws,
                                 BOOL& rendered, BOOL& out_any_casters, BOOL& out_transluent)
{
	considered = 0;
	draws = 0;
	g_point_smap_static_considered = 0;
	g_point_smap_static_draws = 0;
	g_point_smap_static_ssa_rejected = 0;
	g_point_smap_detail_ran = false;
	rendered = FALSE;
	out_any_casters = FALSE;
	out_transluent = FALSE;
	if (face >= 6 || !L)
		return;
	//	Reached only when m_point_smap_ok gated us in (phase_accumulate) and
	//	L->is_shadowing() - see render_spot_smap's own comment for why
	//	m_point_smap_ok (the accumulate pipeline's own reflection check)
	//	does not guarantee rt_point_smap[face] itself still holds a target,
	//	and why a missing one here is a Debug.do_exit rather than a silent
	//	early return that would leave this face's `shadowed`/`rendered`
	//	signals implying a map that does not exist.
	if (!Target->rt_point_smap[face])
		Debug.do_exit(make_string("VK point shadow: light %p face %u is shadowing but "
		                          "rt_point_smap[%u] has no target - required map unavailable, "
		                          "no recovery path.",
		                          (const void*)L, face, face));

	//	Producer-boundary allocation-failure gate, same contract as
	//	render_spot_smap's own: sampled after the early-outs above, compared
	//	once every stage below has run - see the check near this function's
	//	own end.
	const u32 overflow_before = ConstantRingVK.overflows_total;

	CFrustum F;
	Fvector out_center;
	float out_radius;
	build_point_xform(L, face, out_xform, F, out_center, out_radius);

	//	No whole-face camera cull here. The retired Tier-1 gate ("bound the
	//	point-shadow face cull to the lit wedge") tested ONE sphere - light
	//	position + full range, identical for all six faces - against ViewBase,
	//	which is built once per frame from Device. mFullTransform and is one
	//	frame stale during camera motion. All six faces therefore culled
	//	TOGETHER on pan frames, and phase_accumulate drew zero of the light's
	//	six wedges: the operator-visible whole-light dropout (black at night,
	//	gray by day). R4 has no such gate: its OMNIPART parts are individually
	//	captured with the CURRENT-frame frustum, HOM, and a fail-OPEN pending
	//	occlusion query (light_vis.cpp - an in-flight query retains the old
	//	verdict, never blanket-invisible). R5 has none of that machinery, so
	//	the R4-faithful behaviour is to render every requested face - receivers
	//	index a cube face by light-to-pixel direction, not by camera
	//	visibility, so any face can be sampled by on-screen pixels.
	rendered = TRUE;

	//	R4's point-light shadow visibility gate (r2_shadow_omnipart_vischeck,
	//	light.cpp + lights_render.cpp): R4's real consumer is
	//	light::vis_prepare()/vis_update() (xrRender/light_vis.cpp), a D3D occlusion
	//	QUERY (`ID3DQuery* Q`, light.h) with no Vulkan analogue anywhere in
	//	this tree - see CLight_R5::m_hom/m_occq's own comment (r5.h) for the
	//	full citation: building one would be inventing R4's missing Vulkan
	//	port, not porting R4's mechanism, and R4's own query is PROVABLY image-
	//	invariant regardless - it only ever gates a draw CALL, never a pixel,
	//	because every fragment it could reject is already rejected inline by
	//	the accumulate shader's own att<=0 discard (own derivation, r5.h). The
	//	cvar's ON/OFF split (independent per-face query vs. one shared query
	//	copied to all six omnipart children) is therefore a pure draw-count
	//	optimisation either way; per "superset, image-identical" rule, this
	//	function keeping `rendered` unconditionally TRUE already matches BOTH
	//	of R4's modes bit-for-bit, and adding a real admission branch here -
	//	with no occlusion query to drive it - would mean inventing a DIFFERENT
	//	test (an ad hoc HOM/frustum stand-in) that risks the exact whole-light
	//	dropout class the retired Tier-1 gate above already caused, in exchange
	//	for zero R4-observable behaviour. Consumed here as a census only, gated
	//	RenderDebug::Enabled()-first per the diagnostic-instrumentation rule, so the
	//	control is genuinely read rather than silently dead code.
	if (RenderDebug::Enabled())
	{
		static u32 s_vischeck_next = 0;
		if (r5_throttled(s_vischeck_next, 10000))
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK point smap: r2_shadow_omnipart_vischeck=%d (R4's per-face occlusion-query mode "
			    "select; image-invariant in R4 itself, LIGHT-09/r5.h - every face still renders here "
			    "either way)",
			    ps_r2_shadow_omnipart_vischeck);
	}

	//	This face's own R4-policy size (fixed PI_DIV_2 cone, matching
	//	light.cpp's omnipart set_cone - NOT the wedge_margin-padded FOV
	//	build_point_xform above used for its OWN projection) BEFORE the depth-
	//	clear scope below opens. size/bucket resolve.
	const u64 probe_t1 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	//	This face's OWN registration sphere, R4's spatial_move OMNIPART arm -
	//	optimize_smap_size runs per child in R4's vis pass and reads the child's
	//	sphere, so faces bucket by their own distance instead of the parent's.
	Fvector face_sphere_P;
	float face_sphere_R;
	CLight_R5::face_sphere(L->get_position(), r5_point_face_dir[face], L->get_range(),
	                       face_sphere_P, face_sphere_R);
	const u32 point_smap_size = r5_compute_smap_size(L, face_sphere_P, face_sphere_R,
	                                                 r5_point_face_dir[face], PI_DIV_2, face);
	//	4C-0: this face's previous size, left by r5_compute_smap_size (0 = cold).
	const bool dbg_size_changed = RenderDebug::Enabled() && g_smap_size_prev_dbg != 0 && g_smap_size_prev_dbg != point_smap_size;
	Target->ensure_point_smap_size(face, point_smap_size);
	const u64 probe_t2 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	if (RenderDebug::Enabled())
	{
		g_smap_face_size_ticks += probe_t2 - probe_t1;
		g_smap_split_setup_ticks[SMAP_SPLIT_POINT] += probe_t2 - probe_t1;
	}

	const u32 saved = phase;
	phase = PHASE_SMAP;
	//	Depth scope open (clear-armed) + eager apply + the three xform uploads.
	//	This is the per-face fixed cost the replay probe's 0.9 ms/frame could
	//	not account for.
	Target->phase_point_smap_begin(face);
	//	Same reasoning as render_spot_smap's own eager set_RT_apply() above - the
	//	walk below is routinely empty and an unconsumed scope would leave
	//	rt_point_smap[face] holding stale depth under a light that is still
	//	flagged shadowed.
	RCache.set_RT_apply();
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Fidentity);
	RCache.set_xform_project(out_xform);
	if (RenderDebug::Enabled())
	{
		g_smap_face_scope_ticks += CPU::QPC() - probe_t2;
		g_smap_split_setup_ticks[SMAP_SPLIT_POINT] += CPU::QPC() - probe_t2;
		++g_smap_face_passes;
	}

	//	Tier 2: per-caster cull against the face's OWN shadow frustum -
	//	F.testSphere_dirty, exactly render_spot_smap's static walk below it.
//	No local cap: this face's required map uses the ring's real
//	primary/spill allocation path. Genuine allocation failure remains
//	handled by the overflow check at the point-face caller's end.
	//	R4's m_moving_frames static-caster cache, ported faithfully - see
	//	render_smap_static_cached's own comment and
	//	CLight_R5::m_static_caster_cache's (r5.h) for the full mechanism.
	//	`face` doubles as the slot index: one independent settle counter per
	//	face, mirroring R4's six independent omnipart[f] sublights each
	//	carrying their own m_moving_frames - not a single counter shared across
	//	all six. apply_ssa_discard=true - the measured dominant term behind
	//	smapP's 34.5ms->49.5-70.3ms regression. R4's own point-light static-
	//	shadow capture (light::export_'s six omnipart[f] children,
	//	xrRender/light.cpp, each independently walked through
	//	CDSGraphManager::r_dsgraph_capture_static -> add_Static ->
	//	r_dsgraph_insert_static, lights_render.cpp) applies R4's
	//	SSA<r_ssaDISCARD hard reject + hash-weighted gradient fade to every
	//	leaf it captures - the SAME gate render_smap_static already ports (see
	//	its own r5.h declaration comment) but this call site never enabled. The
	//	measurement confirmed why this dominates over the per-face detail arm
	//	(never fired on this profile - grass shadows off) and over bucket
	//	sizing (formula-verified parity, quantization-only): a single settled
	//	point light replayed 816-884 static draws/frame across six faces with
	//	NO distance/SSA reduction at all, six faces multiplying whatever R4
	//	would already have discarded before it ever reached a face's
	//	m_static_caster_cache slot. `face` doubles as the settle slot the same
	//	way it already does two paragraphs up, so this closes the gap
	//	independently per face, matching R4's independent per-omnipart capture.
	//	Census: g_point_smap_static_ssa_rejected, read by phase_accumulate's
	//	point-face loop into point_faces_static_ssa_rejected, printed as '* VK
	//	point smap:... (ssa-rej N)...' (r5_rendertarget.cpp) - operator
	//	verification is comparing that line's "static N/M" M (draws) and smapP
	//	before/after this port on the same scene. the static caster walk/replay
	//	as a whole (the replay probe inside it already splits set_Element vs
	//	Render, so a gap between this total and that pair localises to the
	//	gather).
	const u64 probe_t3 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	bool static_forward_seen = false;
	render_smap_static_cached(L, face, L->resolve_smap_sector(), F, L->get_position(), out_xform,
	                          considered, draws, true, &g_point_smap_static_ssa_rejected,
	                          SMAP_SPLIT_POINT, &static_forward_seen);
	const u64 probe_t4 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	const bool dbg_frozen = RenderDebug::Enabled() && g_smap_static_was_frozen;
	//	Static subtotal, captured before the dynamic walk below folds its own
	//	counts into the same considered/draws out-params - same capture point
	//	as render_spot_smap's g_spot_smap_static_considered/draws above.
	g_point_smap_static_considered = considered;
	g_point_smap_static_draws = draws;
	//	4C-0: stays 0 if r5_render_smap_dynamic returns before its q_frustum.
	if (RenderDebug::Enabled())
		g_smap_dyn_query_ticks_last = 0;

//	The shared dynamic walk targets this face's map and remains uncapped;
//	its work is attributed to the face's dynamic timing bucket.
	m_smap_dyn_forward_seen = false;
	m_smap_tsh_collect = true;
	r5_render_smap_dynamic(L, F, out_xform, considered, draws,
	                      Target->rt_point_smap[face], "point");
	m_smap_tsh_collect = false;
	drain_smap_tsh(draws);
	const u64 probe_t5 = RenderDebug::Enabled() ? CPU::QPC() : 0;

//	Per-face grass/detail arm - see its header comment for the
//	camera-visibility gate that avoids drawing the same instances six times.
	r5_render_point_smap_detail(L, face);
	if (RenderDebug::Enabled())
	{
		g_smap_face_static_ticks += probe_t4 - probe_t3;
		g_smap_face_dynamic_ticks += probe_t5 - probe_t4;
		g_smap_face_detail_ticks += CPU::QPC() - probe_t5;
		//	4C-0: the same probe_t4..probe_t5 span split in two, so query +
		//	draw == the 'dynamic' bucket just above, exactly (draw is the
		//	remainder: walk, renderable draws and the tsh drain).
		g_smap_face_dynq_ticks += g_smap_dyn_query_ticks_last;
		g_smap_face_dynd_ticks += (probe_t5 - probe_t4) - g_smap_dyn_query_ticks_last;
		++g_smap_frz_point_total;
		if (dbg_frozen)
		{
			++g_smap_frz_point_frozen;
			if (draws > g_point_smap_static_draws)
				++g_smap_frz_point_dynN;
			else
				++g_smap_frz_point_dyn0;
			if (g_point_smap_detail_ran)
				++g_smap_frz_detail_faces;
			if (dbg_size_changed)
				++g_smap_frz_size_changes;
		}
		//	SmapSplit draw bucket: r5_render_smap_dynamic's fused walk folds
		//	in here too, same rationale as render_spot_smap's own fold.
		g_smap_split_draw_ticks[SMAP_SPLIT_POINT] += probe_t5 - probe_t4;
	}

	//	Admission signal for this face, ANDed by the caller with the other
	//	five before deciding this light's fate for the whole frame.
	out_any_casters = draws > 0;
	//	R4 bForward_Shadows (lights_render.cpp) for this face - see
	//	render_spot_smap's own comment for the shared derivation.
	out_transluent = static_forward_seen || m_smap_dyn_forward_seen;

	//	A real allocation failure inside this face's own required map
	//	production - see render_spot_smap's own end-of-function comment for
	//	the full contract; identical reasoning applies per face here.
	if (ConstantRingVK.overflows_total != overflow_before)
		Debug.do_exit(make_string("VK point shadow map for light %p face %u lost a caster to a "
		                          "genuine constant-ring allocation failure mid-capture - no "
		                          "recovery path.",
		                          (const void*)L, face));

	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);
	phase = saved;
}

//	R__dsgraph_render_lods.cpp, ported for m_lods. The _setup_zb = true arm
//	only (ascending ssa sort, LMODELS elements): R1's blended arm has no R5
//	analogue. Differences from R4, stated: entries carry their element resolved
//	at walk time, so redundancy grouping compares those pointers rather than
//	re-indexing shader->E per impostor - same grouping, one less indirection.
void CRender::render_scene_lods()
{
	if (m_lods.empty())
		return;

	std::sort(m_lods.begin(), m_lods.end(),
	          [](const LODEntry& a, const LODEntry& b) { return a.ssa < b.ssa; });

	FLOD* firstV = (FLOD*)m_lods[0].v;
	if (!firstV->geom)
		return;
	ShaderElement* cur_S = m_lods[0].e;
	float ssaRange = r_ssaLOD_A - r_ssaLOD_B;
	if (ssaRange < EPS_S)
		ssaRange = EPS_S;

	const u32 uiVertexPerImposter = 4;
	const u32 uiImpostersFit = RCache.Vertex.GetSize() / (firstV->geom->vb_stride * uiVertexPerImposter);
	if (!uiImpostersFit)
		return;

	static xr_vector<int> lod_groups;

	for (u32 i = 0; i < m_lods.size();)
	{
		const u32 iBatchSize = _min((u32)m_lods.size() - i, uiImpostersFit);
		const u32 batch_first = i;
		int cur_count = 0;
		u32 vOffset;
		FLOD::_hw* V = (FLOD::_hw*)RCache.Vertex.Lock(iBatchSize * uiVertexPerImposter,
		                                              firstV->geom->vb_stride, vOffset);

		for (u32 j = 0; j < iBatchSize; ++j, ++i)
		{
			LODEntry& P = m_lods[i];

			if (P.e == cur_S)
				cur_count++;
			else
			{
				lod_groups.push_back(cur_count);
				cur_S = P.e;
				cur_count = 1;
			}

			//	SSA-band crossfade alpha, verbatim.
			const float ssaDiff = P.ssa - r_ssaLOD_B;
			const float scale = ssaDiff / ssaRange;
			const int iA = iFloor((1 - scale) * 255.f);
			const u32 uA = u32(clampr(iA, 0, 255));

			FLOD* lodV = (FLOD*)P.v;
			Fvector Ldir, shift;
			Ldir.sub(lodV->vis.sphere.P, Device.vCameraPosition).normalize();
			shift.mul(Ldir, -.5f * lodV->vis.sphere.R);

			//	Two best-facing of the eight prebuilt facets.
			FLOD::_face* facets = lodV->facets;
			svector<std::pair<float, u32>, 8> selector;
			for (u32 s = 0; s < 8; s++)
				selector.push_back(mk_pair(Ldir.dotproduct(facets[s].N), s));
			static auto sort_pred = [](const std::pair<float, u32>& _1,
			                           const std::pair<float, u32>& _2) { return _1.first < _2.first; };
			std::sort(selector.begin(), selector.end(), sort_pred);

			const float fA = selector[7].first;
			const float fB = selector[6].first;
			const float fC = selector[5].first;
			const u32 id_best = selector[7].second;
			const u32 id_next = selector[6].second;

			const float alpha = 0.5f + 0.5f * (1 - (fB - fC) / (fA - fC));
			const int iF = iFloor(alpha * 255.5f);
			const u32 uF = u32(clampr(iF, 0, 255));

			FLOD::_face& FA = facets[id_best];
			FLOD::_face& FB = facets[id_next];
			static const int vid[4] = {3, 0, 2, 1};
			for (u32 vit = 0; vit < 4; vit++)
			{
				const int id = vid[vit];
				V->p0.add(FB.v[id].v, shift);
				V->p1.add(FA.v[id].v, shift);
				V->n0 = FB.N;
				V->n1 = FA.N;
				V->sun_af = color_rgba(FB.v[id].c_sun, FA.v[id].c_sun, uA, uF);
				V->t0 = FB.v[id].t;
				V->t1 = FA.v[id].t;
				V->rgbh0 = FB.v[id].c_rgb_hemi;
				V->rgbh1 = FA.v[id].c_rgb_hemi;
				V++;
			}
		}
		lod_groups.push_back(cur_count);
		RCache.Vertex.Unlock(iBatchSize * uiVertexPerImposter, firstV->geom->vb_stride);

		RCache.set_xform_world(Fidentity);
		//	No apply_lmaterial here ON PURPOSE: R4's render_lods draws its
		//	impostors the same way, so LOD pixels inherit the last-applied
		//	L_material on both renderers. Parity means the same picture.
		for (u32 uiPass = 0; uiPass < SHADER_PASSES_MAX; ++uiPass)
		{
			u32 current = batch_first;
			u32 vCurOffset = vOffset;
			for (const int p_count : lod_groups)
			{
				ShaderElement* E = m_lods[current].e;
				if (uiPass < E->passes.size())
				{
					RCache.set_Element(E, uiPass);
					RCache.set_Geometry(firstV->geom);
					//	This path draws through a raw batch rather than a
					//	per-visual render call, so the demand helper - which
					//	only instruments per-visual call sites - saw no touch
					//	here at all. m_lods is sorted
					//	ascending by ssa above and `lod_groups` groups are
					//	contiguous runs within that sorted order, so the LAST
					//	entry in this run carries the group's max ssa - no
					//	rescan needed. Impostor billboards, not walls/floors,
					//	but real textures with a real mip chain nonetheless.
					r5_vk_demand_touch_pass(E->passes[uiPass]._get(), m_lods[current + p_count - 1].ssa,
					    0, EVkDemandPath::Lods);
					RCache.Render(D3DPT_TRIANGLELIST, vCurOffset, 0, 4 * p_count, 0, 2 * p_count);
				}
				RCache.stat.r.s_flora_lods.add(4 * p_count);
				current += p_count;
				vCurOffset += 4 * p_count;
			}
		}
		lod_groups.clear();
	}
}

//	Forward declarations: the scope/shader output-layout guard and its staged-RT
//	argument builder are defined below (render_scene_flat's neighbourhood), but
//	render_scene_emissive - ahead of them in file order - needs the same check.
static void r5_report_scope_mismatch(const SPS* ps, u32 scope_attachments, bool forward_class = false);
static u32 r5_staged_color_count();

void CRender::render_scene_distort()
{
	//	Nothing distortive in view: no draws below, but rt_Distort is still
	//	cleared to the neutral (see the empty branch's own comment) rather than
	//	left untouched - c_final_ctl.y's scale still goes to zero too
	//	(m_distort_active below), so the composite would have been safe reading
	//	stale content either way; the clear is for mode 12's unscaled raw-
	//	rt_Distort debug decode, which has no scale gate.
	m_distort_active = !m_distort.empty();
	if (!m_distort_active)
	{
		//	Unconditional -
		//	phase_distort_begin() (r5_rendertarget.cpp) now forces its own scope
		//	open (RCache.set_RT_apply()) so this call always lands the
		//	127/127/0/127 neutral, whether m_distort is empty because
		//	-nodistort holds it empty for the WHOLE session (the original,
		//	narrower gate this replaces - session-long undefined memory for
		//	mode 12's raw-rt_Distort debug decode) or merely because NOTHING
		//	distortive happened to be in view THIS frame (the gap that gate
		//	left: distortion enabled, mode 12 would have shown the last frame
		//	that DID draw something, not this frame's true empty state). See
		//	phase_distort_begin's own comment for the force-open mechanism and
		//	R4 citation.
		Target->phase_distort_begin();
		return;
	}
	Target->phase_distort_begin();
	//	R4's own three-phase drain (r_dsgraph_render_distort): static, THEN
	//	non-HUD dynamic, THEN HUD (world projection covers the first two, one
	//	CHudInitializer swap for the third instead of per entry). Static and
	//	dynamic sort DESCENDING by distSQ - mapStaticSorted/ mapDynamicSorted
	//	are declared `mapSorted<float,true,false,false, true>`; the 4th
	//	template arg is the Distort field's Reverse (r__dsgraph_types.h's
	//	mapSorted<T, Reverse1,Reverse2,Reverse3,Reverse4> ctor list, Distort
	//	binds Reverse4), and DSGraphItem::operator< with Reverse=true compares
	//	`other.sortKey < sortKey` - ascending by THIS operator is descending by
	//	distSQ (opposite of Wmark/Emissive, same direction as the strict-B2F
	//	Sorted bucket). mapHUDSorted is declared differently -
	//	`mapSorted<float,true,false,false,false>` - Reverse4=FALSE, so its
	//	Distort list sorts ASCENDING: nearest first, nearest drawn LAST. Since
	//	the distortion write overwrites rather than blends (this same
	//	function's own comment above render_scene_distort), drawing nearest
	//	last is what makes the near element win an overlap; sorting HUD
	//	descending like the other two phases (as this loop used to) makes the
	//	FAR element win instead.
	static xr_vector<const DistortEntry*> s_distort_phase;
	const auto by_distSQ_desc = [](const DistortEntry* a, const DistortEntry* b)
	{ return a->distSQ > b->distSQ; };
	const auto by_distSQ_asc = [](const DistortEntry* a, const DistortEntry* b)
	{ return a->distSQ < b->distSQ; };
	for (int phase = 0; phase < 3; ++phase)
	{
		s_distort_phase.clear();
		for (const DistortEntry& d : m_distort)
		{
			const bool match = phase == 0 ? (!d.hud && !d.dynamic) :
			                    phase == 1 ? (!d.hud && d.dynamic) : BOOL(d.hud);
			if (match)
				s_distort_phase.push_back(&d);
		}
		if (s_distort_phase.empty())
			continue;
		//	Phase 2 (HUD) drains mapHUDSorted.Distort, ascending; phases 0/1
		//	(static/dynamic) drain mapStaticSorted/mapDynamicSorted.Distort,
		//	descending - see this loop's header comment for the R4 citation.
		if (phase == 2)
			std::sort(s_distort_phase.begin(), s_distort_phase.end(), by_distSQ_asc);
		else
			std::sort(s_distort_phase.begin(), s_distort_phase.end(), by_distSQ_desc);

		const bool hud_phase = phase == 2;
		CHudInitializer hud_xform(hud_phase);
		if (hud_phase)
			rmNear();
		for (const DistortEntry* d : s_distort_phase)
		{
			//	World before element: the table binders (m_texgen and the
			//	xform family) capture the CURRENT transform when set_Element
			//	applies the constant table, so an element set before its own
			//	world projects its projective lookups through the previous
			//	draw's world. R4 survives the reverse order only because its
			//	buckets pin Fidentity first. Do not re-swap these two lines.
			//	The entry's own field of view (R4's render_graph_sorted draws
			//	each item under CCustomFOVInitializer(item.fov)), set before
			//	the element so its table captures the custom projection. No
			//	depth change, as in R4's sorted drain.
			CCustomFOVInitializer fov_projection(d->fov);
			RCache.set_xform_world(d->xform);
			RCache.set_Element(d->e);
			apply_object(d->robj);
			apply_lmaterial();
			//	Distort stash drain. DistortEntry carries distSQ (every push
			//	site sets it from the same ssa-discard distance the collecting
			//	walk already computed - see DistortEntry's own header comment)
			//	- converted to ssa here exactly like every other call site, not
			//	forced. Stamped right before Render() below.
			r5_vk_demand_touch_element0(d->e, d->v->vis.sphere.R * d->v->vis.sphere.R / (d->distSQ + EPS),
			    r5_vk_demand_flags_for(d->v, d->e) | (hud_phase ? vkDemandHUD : 0), EVkDemandPath::Distort);
			d->v->Render(1.f);
		}
		if (hud_phase)
			rmNormal();
	}
	//	Periodic, wall-clock-throttled: the distort element count changes with
	//	the view, and a value printed at startup says nothing about the frame.
	//	Matched with R4's line in r4_rendertarget_phase_combine.cpp so one
	//	grep compares the two renderers.
	{
		static u32 distort_next = 0;
		if (RenderDebug::Enabled() && r5_throttled(distort_next, 1000))
		{
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK distort: %u elements | %u forward blended | def_distort 0.0500 | neutral 0.4980 | guard on",
			    (u32)m_distort.size(), m_forward_count);
		}
	}
	m_distort_count = (u32)m_distort.size();
	m_distort.clear();
}

//	Water surfaces drawn forward into the post-composite image with depth test
//	on and write off, occluded by the scene geometry the base pass already
//	wrote. The caller opens that scope with phase_forward_begin, so the colour
//	target is rt_scene while the bloom set is alive and the swapchain
//	otherwise, rt_MotionVectors sits at slot 2 and rt_Depth stays attached -
//	this pass binds no target of its own, and no rt_Distort is in the set, so
//	whatever distortion the element writes has nowhere to land here. The
//	colour contributed is whatever it emits, alpha-blended on top of the sky
//	and scene. Follows the same wind-constant set as the shared
//	r_dsgraph_render_water().
//
//	With o.ssfx_water set, ONE global shader draws every node instead of each
//	visual's own element - R4's own rule (r__dsgraph_render.cpp's mapWater
//	drain: `if (o.ssfx_water) RCache.set_Shader(Target->s_ssfx_water)` before
//	every V->Render). set_Shader is E[0] at pass 0, so it is a replacement,
//	not a merge, and set_Element(E[0]) here is the identical binding. Nothing
//	is lost by it: both shader scripts declare their own textures, samplers
//	and state, and neither reads the visual's texture list, so the override
//	arrives fully bound. The two differ in what they SAMPLE - the ssfx script
//	names the water-SSR reflection, the wave height map and the perlin/
//	caustics set, which is why the producer passes' output only reaches the
//	screen through it.
bool CRender::ssfx_ice_on() const
{
	return o.ssfx_ice && Target && Target->s_ssfx_ice._get();
}

void CRender::render_scene_water(bool ice)
{
	PROF_EVENT("render_scene_water");
	RCache.set_xform_world(Fidentity);
	const float WindDir = g_pGamePersistent->Environment().CurrentEnv->wind_direction;
	const float WindVel = g_pGamePersistent->Environment().CurrentEnv->wind_velocity;
	//	Resolved on first use, once per render-target generation, and only
	//	under R4's own activation condition - see s_ssfx_water's own header
	//	declaration (r5_rendertarget.h) for why the constructor cannot do it
	//	and why a failed resolve must latch instead of retrying. m_water is
	//	only ever populated while o.ssfx_water is set (the collecting walk's
	//	own gate below), so an install without the module never reaches the
	//	loop at all.
	ShaderElement* ssfx_e = nullptr;
	if (ice)
	{
		//	R4's r_dsgraph_render_water: `if (!o.ssfx_ice) s_ssfx_water else s_ssfx_ice`. The
		//	caller only asks for the ice drain when ssfx_ice_on(), so the element resolves.
		if (Target->s_ssfx_ice._get())
			ssfx_e = &*Target->s_ssfx_ice->E[0];
	}
	else if (o.ssfx_water && !m_water.empty())
	{
		if (!Target->m_ssfxwater_final_tried)
		{
			Target->m_ssfxwater_final_tried = TRUE;
			Target->ssfxwater_final_init();
		}
		if (Target->s_ssfx_water._get())
			ssfx_e = &*Target->s_ssfx_water->E[0];
	}
	//	R4 sorts mapWater ascending by its distSQ key before the drain; the ice draw
	//	here is that drain (and clears the list). The ordinary water path stays unsorted.
	if (ice)
		std::sort(m_water.begin(), m_water.end(),
		    [](const WaterEntry& a, const WaterEntry& b) { return a.distSQ < b.distSQ; });
	for (const WaterEntry& w : m_water)
	{
		//	Fallback is the per-visual element - never a placeholder shader,
		//	and never a configuration R4 has an answer for: neither renderer
		//	fills this list with o.ssfx_water clear (R4's collecting walk
		//	skips mapWater entirely, the push above is gated the same way), so
		//	the only way here is the flag set and the override unresolved.
		//	Drawing each visual's own water element is R5's choice for that
		//	case, chosen over aborting the pass.
		ShaderElement* e = ssfx_e ? ssfx_e : w.e;
		RCache.set_Element(e);
		apply_object(nullptr);
		apply_lmaterial();
		RCache.set_c("wind_setup", WindDir, WindVel, 0, 0);
		//	Water stash drain. WaterEntry.distSQ is R4's own mapWater sortKey,
		//	captured at push time (WaterEntry's own header comment) - converted
		//	to ssa here, not forced. Stamped for the element actually BOUND:
		//	the demand controller is a "these textures are being sampled"
		//	signal, and the override samples a different set from the
		//	per-visual element it replaces.
		r5_vk_demand_touch_element0(e, w.v->vis.sphere.R * w.v->vis.sphere.R / (w.distSQ + EPS),
		    r5_vk_demand_flags_for(w.v, e), EVkDemandPath::Water);
		w.v->Render(1.f);
	}
	//	R4's drain ends with mapWater.clear(): after the Part-0 ice draw nothing is left for the
	//	water SSR, the water blur/waves passes or the forward water slot.
	if (ice)
		m_water.clear();
	RCache.set_xform_world(Fidentity);
}

//	Self-illuminated elements drawn into the light accumulator, mirroring
//	R4's DEFER_SELF_ILLUM block (r4_R_render.cpp): the E[4] elements add
//	their colour on top of the dynamic lights phase_accumulate just wrote,
//	and the composite reads the sum in the same frame. The elements carry
//	their own blend state - additive for the emissive shaders - so set_Element
//	is all the pass needs to do. R4 additionally calls set_Stencil with
//	ALWAYS/REPLACE and ref 0x01 at this site (CRender::Render,
//	r4_R_render.cpp, both arms of its msaa branch), but the REPLACE never
//	executes. set_Stencil only mutates dx10StateManager's pending
//	depth-stencil DESC, and that desc becomes a state object only in
//	dx10StateManager::Apply, under m_bDSSChanged - which
//	SetDepthStencilState clears unconditionally, ahead of its own
//	pointer compare, so the first emissive element's set_Element ->
//	dx10State::Apply drops it whether or not the blender's state object was
//	already current. Only the stencil REFERENCE survives, through
//	SetStencilRef, and it is overridden again by any pass that declares one.
//	So the REPLACE never retires a marker, which is the only thing this site
//	was ever claimed to do; a bare reference writes nothing. The mounted E[4]
//	elements' own stencil programs were not read, so this says R4 retires no
//	marker BY THIS CALL, not that none is ever retired here. R5 omits the
//	write; the one
//	post-emissive stencil consumer is the scene-combine element
//	phase_composite draws (composite_init, r5_rendertarget.cpp). Its test is
//	LESSEQUAL with the REFERENCE as the left operand - 0x01 <= stencil,
//	through a full read mask - which is how it admits every G-buffer pixel
//	(bit 0 set) and rejects the sky at 0, so an un-retired marker of 7 or 9
//	passes it exactly as a retired 1 would. The accumulator
//	scope keeps the scene depth-stencil for the whole phase now; this pass
//	re-attaches rt_Depth for its own depth test so an occluded lamp does not
//	glow through a wall.
//	HUD entries re-apply the HUD projection, the same convention
//	render_scene_distort uses and the same one
//	CDSGraphManager::r_dsgraph_render_emissive uses for mapHUDSorted.Emissive.
void CRender::render_scene_emissive()
{
	m_emissive_drawn = 0;
	m_emissive_collected = (u32)m_emissive.size();
	//	R4's second r_dsgraph_render_emissive call into rt_ssfx_bloom_emissive
	//	runs inside `if (o.ssfx_bloom)` alone - the ClearRenderTargetView at
	//	r4_R_render.cpp has NO dependency on the emissive list, it clears every
	//	frame the feature is on. This block used to sit after the
	//	m_emissive.empty() early return below (/placement), so an emissive-free
	//	frame skipped it entirely and rt_ssfx_bloom_emissive kept whatever the
	//	LAST emissive frame left in it - that target is bound as s_emissive on
	//	the build/combine/flares passes (r5_rendertarget.cpp), so
	//	the stale image was actually sampled, not dead. Moved here, ahead of
	//	the early return, so it runs every frame o.ssfx_bloom is on regardless
	//	of what this frame collected - R4's unconditional-clear semantics
	//	restored. renderHUD=false verbatim; renderHUD is FALSE on BOTH R4 call
	//	sites (the accumulator draw below never passes it either -
	//	r4_R_render.cpp), so mapHUDSorted.Sorted never enters either draw and
	//	no R5 equivalent of that arm is needed. set_RT_apply forces the scope
	//	open with no draw - this file's own no-draw-clear idiom, which the SVP
	//	arm uses identically for the bloom target. Required here because em.cam
	//	entries are excluded from both hud_pass loops below: a list that is
	//	non-empty but entirely camera-attached emissive draws nothing in either
	//	loop, and without this call the ClearNextOpen armed two lines below
	//	would sit latched, unconsumed, for whatever scope opens next this frame
	//	to inherit as an unwanted clear - the stale-clear class this file's own
	//	header comment warns about.
	if (o.ssfx_bloom && Target->rt_ssfx_bloom_emissive)
	{
		RenderScopeVK.ClearNextOpen("emissive ssfx_bloom producer", 0.f);
		RCache.set_RT(Target->rt_ssfx_bloom_emissive->pRT, 0);
		RCache.set_RT(nullptr, 1);
		RCache.set_RT(nullptr, 2);
		RCache.set_RT(nullptr, 3);
		RCache.set_ZB(Target->rt_Depth->pZRT);
		RCache.set_RT_apply();
		for (int hud_pass = 0; hud_pass < 2; ++hud_pass)
		{
			bool any = false;
			for (const EmissiveEntry& em : m_emissive)
				if (BOOL(hud_pass) == em.hud && !em.cam) { any = true; break; }
			if (!any)
				continue;

			CHudInitializer hud_xform(hud_pass != 0);
			if (hud_pass)
				rmNear();
			for (const EmissiveEntry& em : m_emissive)
			{
				if (BOOL(hud_pass) != em.hud || em.cam)
					continue;
				//	Own field of view, as R4's sorted-graph drain (see render_scene_distort).
				CCustomFOVInitializer fov_projection(em.fov);
				RCache.set_xform_world(em.xform);
				RCache.set_Element(em.e);
				apply_object(em.robj);
				apply_lmaterial();
				//	Bloom-emissive stash drain. em.ssa is the admission ssa the
				//	collecting walk already computed (EmissiveEntry's own
				//	header comment) - not forced. Stamped right before Render()
				//	below.
				r5_vk_demand_touch_element0(em.e, em.ssa,
				    r5_vk_demand_flags_for(em.v, em.e) | vkDemandEmissive | (hud_pass ? vkDemandHUD : 0), EVkDemandPath::Emissive);
				em.v->Render(1.f);
			}
			if (hud_pass)
				rmNormal();
		}
		RCache.set_xform_world(Fidentity);
	}
	if (m_emissive.empty() || !Target->rt_Accumulator)
		return;
	PROF_EVENT("render_scene_emissive");
	//	Phase_accumulate opens the accumulator scope when it runs; if it early-
	//	returned (accumulator init failed) the scope is still the distortion
	//	one, so open the accumulator here rather than painting the emissive
	//	colour into rt_Distort.
	if (RCache.get_RT(0) != Target->rt_Accumulator->pRT)
	{
		//	Reopening is NORMAL here: the ssfx_bloom emissive producer above
		//	binds rt_ssfx_bloom_emissive on every frame that feature is on, and
		//	phase_accumulate may have early-returned without opening the
		//	accumulator at all. What is
		//	NOT normal is clearing on reopen - R4's accumulator clear is once
		//	per frame under dwAccumulatorClearMark: the first opener clears,
		//	every later opener LOADS. Clearing here on a frame phase_accumulate
		//	already ran discarded the whole frame's dynamic lighting whenever
		//	any emissive entry was in frustum (operator's pan-up gray-ground
		//	dropout). Only the genuine init-failure path (phase_accumulate
		//	early-returned, mark still FALSE) clears, so the composite never
		//	samples last frame's stale light.
		if (!Target->m_accum_cleared_frame)
		{
			if (RenderDebug::Enabled())
				r5_report_gap("emissive first-cleared rt_Accumulator - phase_accumulate never ran this frame");
			RenderScopeVK.ClearNextOpen("emissive first-clear", 0.f);
			Target->m_accum_cleared_frame = TRUE;
		}
		RCache.set_RT(Target->rt_Accumulator->pRT, 0);
		RCache.set_RT(nullptr, 1);
		RCache.set_RT(nullptr, 2);
		RCache.set_RT(nullptr, 3);
	}
	RCache.set_ZB(Target->rt_Depth->pZRT);
	RCache.set_xform_world(Fidentity);
	//	World entries first under the world projection, then the HUD entries
	//	under theirs - the same split render_scene_distort uses. R4's own
	//	r_dsgraph_render_emissive drains THREE independently-sorted lists
	//	(static, dynamic, mapHUDSorted.Emissive, each ascending by distSQ -
	//	r__dsgraph_render.cpp) rather than this single insertion-order pass;
	//	unlike Distort/Wmark, this is a deliberate non-port, not an oversight:
	//	every element here writes through the SAME additive blend state into
	//	rt_Accumulator (this function's own header comment - "additive for the
	//	emissive shaders"), and additive blending is commutative, so no draw
	//	order - R4's, R5's insertion order, or a distance sort - changes a
	//	single output pixel. Reordering would cost a static/dynamic split plus
	//	per-frame sorting for zero observable difference, unlike Distort (a
	//	non-blended write where overlapping elements really do overwrite each
	//	other) and Wmark (its own dedicated phase where R4's order is the only
	//	order that exists). em.cam entries are EXCLUDED from both passes below,
	//	on purpose: R4's own cam-attached emissive bucket,
	//	mapCamAttachedSorted.Emissive, is filled but has no consumer -
	//	r_dsgraph_render_emissive drains only static, dynamic and
	//	mapHUDSorted.Emissive, and a whole-tree grep for `mapCamAttached`
	//	returns four fill sites and two render sites, neither of them this one.
	//	The vestigial-feature rule says not to build a working consumer for an
	//	R4 feature that is itself vestigial, so this stays a documented drop
	//	rather than a third CHudInitializer(2) pass: the entries still land in
	//	m_emissive (there is no separate storage to route them into) and still
	//	count toward m_emissive_collected, so the collected/drawn gap is
	//	visible in the scene report exactly like any other accounted drop, but
	//	neither hud_pass draws them.
	for (int hud_pass = 0; hud_pass < 2; ++hud_pass)
	{
		bool any = false;
		for (const EmissiveEntry& em : m_emissive)
			if (BOOL(hud_pass) == em.hud && !em.cam) { any = true; break; }
		if (!any)
			continue;

		CHudInitializer hud_xform(hud_pass != 0);
		if (hud_pass)
			rmNear();
		for (const EmissiveEntry& em : m_emissive)
		{
			if (BOOL(hud_pass) != em.hud || em.cam)
				continue;
			//	Unchecked before this: the accumulator scope above binds
			//	exactly one colour attachment, and an E[4] self-illumination
			//	element compiled against the shared deffer PS (SV_Target1+)
			//	writes outputs this scope has no room for - the per-run triage
			//	item. Same lazy-argument gate as the sibling site.
			if (RenderDebug::Enabled() && em.e->passes[0] != nullptr)
				r5_report_scope_mismatch(em.e->passes[0]->ps._get(), r5_staged_color_count());
			//	World before element - see render_scene_distort for why that
			//	order is load-bearing. Do not re-swap these two lines.
			//	Own field of view, as R4's sorted-graph drain (see render_scene_distort).
			CCustomFOVInitializer fov_projection(em.fov);
			RCache.set_xform_world(em.xform);
			RCache.set_Element(em.e);
			apply_object(em.robj);
			apply_lmaterial();
			//	Accumulator emissive stash drain. em.ssa is the admission ssa
			//	the collecting walk already computed - not forced. Stamped
			//	right before Render() below.
			r5_vk_demand_touch_element0(em.e, em.ssa,
			    r5_vk_demand_flags_for(em.v, em.e) | vkDemandEmissive | (hud_pass ? vkDemandHUD : 0), EVkDemandPath::Emissive);
			em.v->Render(1.f);
			++m_emissive_drawn;
		}
		if (hud_pass)
			rmNormal();
	}
	RCache.set_xform_world(Fidentity);

	m_emissive.clear();
}

//	The HUD item / cam-attached 3D UI (detector and dosimeter screens, eSA_HUD and
//	eSA_CamAttached script UIs), drawn from render_scene_forward at R4's slot on
//	dev-mt: inside render_forward, into the LDR scene before phase_pp and combine_2
//	(which is what makes hud3d.ps correct under HDR10 - it emits unencoded
//	extended-gamma values that the post chain PQ-encodes with the rest of the
//	scene), AFTER the world sorted/fade_render draws and BEFORE the sorted HUD
//	pass (r_dsgraph_render_sorted_hud), so nearer HUD glass covers the screens.
//	10af33ea40 drew this after the whole of render_scene_forward, which folds the
//	sorted HUD into its hud_pass==1 walk, so the screens landed over the glass;
//	it now runs at the head of the hud_pass==1 iteration (and on the
//	m_forward.empty() early return), exactly once per frame.
//	CHudInitializer/rmNear/rmNormal are the whole of R4's r_dsgraph_render_hud_ui
//	and r_dsgraph_render_cam_ui wrappers (r__dsgraph_render.cpp is not built into
//	xrRender_R5), and CHudItem::render_item_3d_ui draws through UIRender with a
//	world transform, so the projection the initializer swaps in places it on the
//	weapon.
static void r5_render_hud_ui3d()
{
	if (!g_hud)
		return;
	R5_PHASE(R5P_ui3d);
	if (g_hud->RenderActiveItemUIQuery())
	{
		CHudInitializer hud_xform(true);
		RImplementation.rmNear();
		g_hud->RenderActiveItemUI();
		RImplementation.rmNormal();
	}

	//	The int overload, not the bool one: its switch maps 1 to
	//	SetHudMode and 2 to SetCamMode
	//	(CHudInitializer.cpp:CHudInitializer::CHudInitializer(int)),
	//	and cam-attached UI needs mViewCam/mProjectCam. `2` is an exact
	//	match for int, so the bool ctor does not steal the call.
	if (g_hud->RenderCamAttachedUIQuery())
	{
		CHudInitializer cam_xform(2);
		RImplementation.rmNear();
		g_hud->RenderCamAttachedUI();
		RImplementation.rmNormal();
	}
}

//	Forward-blended geometry held back from the G-buffer. These write
//	alpha-blended colour into the LDR image AFTER the composite has
//	tonemapped it - the swapchain on R5, rt_Generic_0 on R4 - so they
//	never pass through the tonemap curve, exposure or fog. The caller
//	binds that image at slot 0 with rt_Depth attached (phase_forward_begin).
//	Depth test on (the scene already wrote depth), write off (blended
//	surfaces do not occlude). Each element carries its own blend state
//	from its blender.
//	HUD entries re-apply the HUD projection, the same convention
//	render_scene_distort uses for its own HUD entries.
void CRender::render_scene_forward()
{
	PROF_EVENT("render_scene_forward");
	//	R4's r_dsgraph_render_sorted opens with the renderable UI drain, ahead of
	//	the strict-sorted geometry; the same slot here, ahead of m_forward.
	render_renderable_ui();
	m_forward_water_skipped = 0;
	if (m_forward.empty())
	{
		//	R4's render_forward calls fade_render() unconditionally between its
		//	priority-1 dynamic draw and its strict-sorted draw, regardless of
		//	whether either bucket had anything to draw - a frame with a faded
		//	portal in view but no other forward geometry still needs
		//	m_faded_portals drained here, at fade_render's own R4 slot, not
		//	skipped along with the rest of this function.
		fade_portals_render();
		//	No forward geometry, so no hud_pass==1 walk to hang the HUD UI on:
		//	draw it here, its only call on this path.
		r5_render_hud_ui3d();
		//	hidden objects redraw into the coverage targets whatever else is forward
		r5_bus_mask_replay_forward();
		return;
	}
	//	Only the strict-B2F half is depth-ordered, and that is R4's shape
	//	rather than a simplification. R4 files its non-strict forward elements
	//	into mapStaticPasses/mapDynamicPasses with the item's distance field
	//	literally 0 (r__dsgraph_build.cpp, r_dsgraph_insert_static /
	//	add_dynamic), then sorts each queue by R_dsgraph::RenderPacket's
	//	sortKey - which is built out of TRUNCATED RESOURCE POINTERS (state,
	//	GS/HS/DS, VS, PS, constant table, texture list; r__dsgraph_types.h),
	//	not out of distance. So those draw in state/pointer order, grouped to
	//	minimise state changes, and only the separate strict list -
	//	mapDynamicSorted.Sorted, drained by r_dsgraph_render_sorted - is back
	//	to front. R5 used to sort the WHOLE list, which reordered everything
	//	that landed here on the iPriority/2 half of the collection gate - water
	//	and the R1-era `vert` fences - against what DX11 draws.
	//	Stable_partition keeps the non-strict elements first in INSERTION
	//	order. That is an APPROXIMATION, not a copy: R4's order is a function
	//	of where the allocator happened to put those resources, so it is not
	//	reproducible here and is not stable on R4 either. It differs from R4
	//	only where two non-strict blended elements overlap on screen, which is
	//	a case R4 itself resolves arbitrarily.
	//	The non-strict-then-strict order is R4's too: render_forward
	//	(r4_R_render.cpp) runs r_dsgraph_render_static(1) / _dynamic(1) - the
	//	secondary priority buckets - and only then r_dsgraph_render_sorted.
	//	Back to front for the strict tail is what the flag asking for this pass
	//	literally means: bStrictB2F. These elements test depth but do not write
	//	it, so nothing in the pipeline resolves two blended layers against each
	//	other and draw order is the only thing that does. Left unsorted, a
	//	weapon lens and its reticle can land in either order and the reticle is
	//	intermittently occluded by the glass in front of it.
	//	Distance is measured to the visual's bounding-sphere centre in world
	//	space rather than to the origin of its transform, so an off-centre mesh
	//	sorts by where it actually sits.
	const auto strict_begin =
		std::stable_partition(m_forward.begin(), m_forward.end(),
		                      [](const ForwardEntry& f) { return !f.e->flags.bStrictB2F; });
	std::sort(strict_begin, m_forward.end(),
	          [](const ForwardEntry& a, const ForwardEntry& b)
	          {
		          Fvector ca, cb;
		          a.xform.transform_tiny(ca, a.v->vis.sphere.P);
		          b.xform.transform_tiny(cb, b.v->vis.sphere.P);
		          return ca.distance_to_sqr(Device.vCameraPosition) >
		                 cb.distance_to_sqr(Device.vCameraPosition);
	          });

	//	Census: fade_portals_render() below clears m_faded_portals the moment
	//	it drains it, so the count has to be snapshotted before the hud_pass
	//	loop reaches it - the '* VK forward:' line further down (RenderDebug::Enabled()) is
	//	the existing census line this rides along on.
	const u32 fade_portals_drained = u32(m_faded_portals.size());
	for (int hud_pass = 0; hud_pass < 2; ++hud_pass)
	{
		//	HUD item / cam-attached 3D UI at its R4 slot: after the world pass
		//	(hud_pass==0, including fade_portals_render and the strict-sorted
		//	half) and before the sorted HUD glass below. Ahead of the `any`
		//	check so a frame with no HUD forward entries still draws it, once.
		if (hud_pass == 1)
			r5_render_hud_ui3d();
		bool any = false;
		for (const ForwardEntry& f : m_forward)
			if (BOOL(hud_pass) == f.hud && !f.cam) { any = true; break; }
		if (!any)
		{
			//	Still fire fade_portals_render() at its R4 slot even when this
			//	hud_pass has nothing else to draw - see the m_forward.empty()
			//	early-return above for why an empty bucket must not silently
			//	skip the drain.
			if (hud_pass == 0)
				fade_portals_render();
			continue;
		}
		CHudInitializer hud_xform(hud_pass != 0);
		if (hud_pass)
			rmNear();
		//	R4's render_forward slot exactly - GMBase.
		//	r_dsgraph_render_dynamic(1) (priority-1 dynamic, the non-strict
		//	sub-loop below) then GMBase.fade_render() then GMBase.
		//	r_dsgraph_render_sorted(false) (strict-sorted, the second sub-loop
		//	below) - r4_R_render.cpp. m_forward's own partition above already
		//	lays out [non-strict entries][strict- B2F entries, back-to-front]
		//	in that physical order regardless of hud/cam flags, so splitting
		//	this hud_pass's filtered walk at strict_begin and firing
		//	fade_portals_render() once between the two halves - only on the
		//	world pass, hud_pass==0, fade_render's own R4 slot never touches
		//	HUD geometry; r_dsgraph_render_sorted_hud is a separate, later R4
		//	call this function does not reach - reproduces the exact relative
		//	order without changing what either half draws.
		auto draw_entry = [&](const ForwardEntry& f)
		{
			//	ps_r_vkwater_skip (console command vkwater_skip): A/B toggle
			//	for the water bug. With the water draws skipped, a still-black
			//	lakebed region means the composite already wrote black there
			//	(geometry fault); a revealed bed means the water draw itself
			//	produces the black. The walk accounting is untouched - water
			//	still counts as blended forward - and the skip is counted
			//	separately on the forward report line.
			if (f.e->flags.isWater && ps_r_vkwater_skip)
			{
				++m_forward_water_skipped;
				return;
			}
			//	World before element - see render_scene_distort for why that
			//	order is load-bearing. Do not re-swap these two lines.
			//	Own field of view: R4's queue-1 packet draw takes the near depth
			//	range with it, its strict-sorted drain does not, and a HUD entry
			//	already sits inside the HUD pass's near range.
			CCustomFOVInitializer fov_projection(f.fov, !f.hud && !f.e->flags.bStrictB2F);
			RCache.set_xform_world(f.xform);
			RCache.set_Element(f.e);
			apply_object(f.robj);
			apply_lmaterial();
			//	Forward stash drain. f.ssa is the admission ssa the collecting
			//	walk already computed (ForwardEntry's own header comment) - not
			//	forced. Stamped right before Render() below.
			r5_vk_demand_touch_element0(f.e, f.ssa, r5_vk_demand_flags_for(f.v, f.e) | (f.hud ? vkDemandHUD : 0), EVkDemandPath::Forward);
			f.v->Render(1.f);
		};
		for (auto it = m_forward.begin(); it != strict_begin; ++it)
		{
			const ForwardEntry& f = *it;
			if (BOOL(hud_pass) != f.hud || f.cam)
				continue;
			draw_entry(f);
		}
		if (hud_pass == 0)
			fade_portals_render();
		for (auto it = strict_begin; it != m_forward.end(); ++it)
		{
			const ForwardEntry& f = *it;
			if (BOOL(hud_pass) != f.hud || f.cam)
				continue;
			draw_entry(f);
		}
		if (hud_pass)
			rmNormal();
	}

	//	Third bucket - add_Dynamic's immediate-mode per-pass draw arm for non-
	//	sorted, non-strict-B2F eSA_CamAttached visuals used to draw inline
	//	under whatever projection was active when add_Dynamic ran - HUD, inside
	//	g_hud->Render_Last's CHudInitializer(true) bracket - instead of R4's
	//	CAM projection. add_Dynamic's `else if (E)` arm now stashes those
	//	entries into this same ForwardEntry list (cam carried alongside hud,
	//	bStrictB2F FALSE by construction of that arm) instead of drawing them;
	//	this bucket is R4's mapCamAttached slot for them, drained by
	//	r_dsgraph_render_hud BEFORE the strict-sorted tail - hence positioned
	//	ahead of the fourth bucket below, not after it. R4's own bracket there
	//	differs from the fourth bucket's fresh CHudInitializer(2): it reuses
	//	the CHudInitializer(true) already live for the whole of
	//	r_dsgraph_render_hud and just flips it to Cam mode via
	//	initializer.SetCamMode(), reverting only when that SAME initializer
	//	destructs at the function's end. A fresh nested CHudInitializer(2) here
	//	is equivalent, not a divergence: CHudInitializer::set()
	//	(CHudInitializer.cpp) snapshots the caller's matrices at CONSTRUCTION,
	//	and SetDefaultMode() restores that snapshot on destruction - the outer
	//	HUD bracket g_hud->Render_Last is holding, whether the object doing the
	//	restoring is that outer bracket or a nested one.
	//	r_dsgraph_render_graph_sorted<float,false> - mapCamAttached's own
	//	drain, r__dsgraph_render.cpp - std::sorts its graph on
	//	DSGraphItem::operator< before drawing, ascending on sortKey; build
	//	inserts these with sortKey = distSQ, so the order is front-to-back -
	//	the OPPOSITE of the fourth bucket's back-to-front sort. No new field to
	//	sort by: the same xform/ vis.sphere distance calculation the strict-B2F
	//	sort above already uses, just ascending, run over a scratch pointer
	//	list so the strict-B2F partition/sort above this bucket stays
	//	untouched. Single pass, not the full E->passes.size() loop the
	//	immediate arm used to run: R4's mapCamAttached drain calls set_Element
	//	with its default pass argument too (R_Backend.h, `pass = 0`), so a
	//	multi-pass cam-attached shader only ever shows its first pass on R4 as
	//	well - not a divergence introduced by deferring the draw.
	{
		static xr_vector<const ForwardEntry*> s_cam_plain;
		s_cam_plain.clear();
		for (const ForwardEntry& f : m_forward)
			if (f.cam && !f.e->flags.bStrictB2F)
				s_cam_plain.push_back(&f);
		if (!s_cam_plain.empty())
		{
			std::sort(s_cam_plain.begin(), s_cam_plain.end(),
			          [](const ForwardEntry* a, const ForwardEntry* b)
			          {
				          Fvector ca, cb;
				          a->xform.transform_tiny(ca, a->v->vis.sphere.P);
				          b->xform.transform_tiny(cb, b->v->vis.sphere.P);
				          return ca.distance_to_sqr(Device.vCameraPosition) <
				                 cb.distance_to_sqr(Device.vCameraPosition);
			          });
			CHudInitializer cam_plain_xform(2);
			rmNear();
			for (const ForwardEntry* f : s_cam_plain)
			{
				if (f->e->flags.isWater && ps_r_vkwater_skip)
				{
					++m_forward_water_skipped;
					continue;
				}
				//	Own field of view; the cam bracket already holds the near range.
				CCustomFOVInitializer fov_projection(f->fov);
				RCache.set_xform_world(f->xform);
				RCache.set_Element(f->e);
				apply_object(f->robj);
				apply_lmaterial();
				//	Cam-attached forward bucket. f->ssa is the admission ssa
				//	the collecting walk already computed - not forced.
				//	CHudInitializer(2) below is the CAM projection, HUD-
				//	adjacent (weapon-attached script effects) - flagged HUD
				//	like the plain forward drain's f.hud entries. Stamped right
				//	before Render().
				r5_vk_demand_touch_element0(f->e, f->ssa, r5_vk_demand_flags_for(f->v, f->e) | vkDemandHUD, EVkDemandPath::Forward);
				f->v->Render(1.f);
			}
			//	Shader bus object mask: the opaque cam-attached draws (priority 0, R4's mapCamAttached)
			//	redraw into the mask target under this projection, first pass only like the colour
			//	draw above (R4's r_dsgraph_render_hud_mask over mapCamAttached).
			if (g_r5_bus_hud || g_r5_bus_mask_on)
			{
				for (const ForwardEntry* f : s_cam_plain)
					if (f->bus_tag && f->e->flags.iPriority / 2 == 0)
						r5_bus_mask_capture(R5_BUSMASK_CAM, f->v, f->e, f->xform, f->robj, 1.f, f->fov, f->bus_tag);
				r5_bus_mask_replay_cam();
			}
			rmNormal();
		}
	}

	//	Fourth bucket - eSA_CamAttached script attachments whose element IS
	//	strict-B2F, R4's mapCamAttachedSorted.Sorted slot. Drawn after the
	//	plain bucket above, exactly where R4 draws it: at the tail of
	//	r_dsgraph_render_sorted, after r_dsgraph_render_sorted_hud. These
	//	entries carry hud==TRUE too (RenderCamAttached holds set_HUD(TRUE) for
	//	its whole call) but need the CAM projection, not HUD's, so they are
	//	excluded from the hud pass above and drawn here under
	//	CHudInitializer(2) - the int overload, which alone reaches SetCamMode
	//	(see the same note at the RenderCamAttachedUI call in r5_render_hud_ui3d above: "2 is an
	//	exact match for int, so the bool ctor does not steal the call").
	//	bStrictB2F is checked alongside cam here too, now that the bucket above
	//	shares the same cam flag for its own, non-strict entries - without it,
	//	every plain cam entry the bucket above already drew would draw a second
	//	time.
	{
		bool any_cam = false;
		for (const ForwardEntry& f : m_forward)
			if (f.cam && f.e->flags.bStrictB2F) { any_cam = true; break; }
		if (any_cam)
		{
			CHudInitializer cam_xform(2);
			rmNear();
			for (const ForwardEntry& f : m_forward)
			{
				if (!f.cam || !f.e->flags.bStrictB2F)
					continue;
				if (f.e->flags.isWater && ps_r_vkwater_skip)
				{
					++m_forward_water_skipped;
					continue;
				}
				//	Own field of view; the cam bracket already holds the near range.
				CCustomFOVInitializer fov_projection(f.fov);
				RCache.set_xform_world(f.xform);
				RCache.set_Element(f.e);
				apply_object(f.robj);
				apply_lmaterial();
				//	Cam-attached strict-B2F forward bucket. f.ssa, HUD- flagged
				//	- same reasoning as the plain cam bucket above. Stamped
				//	right before Render().
				r5_vk_demand_touch_element0(f.e, f.ssa, r5_vk_demand_flags_for(f.v, f.e) | vkDemandHUD, EVkDemandPath::Forward);
				f.v->Render(1.f);
			}
			rmNormal();
		}
	}

	//	Which pass each blended element actually drew in, and the two constants
	//	the reticle shader reads. The reticle is a pure screen-space fetch -
	//	s_base.Load(pos2d.xyz) sized from screen_res and m_hud_params - so a wrong
	//	factor walks the Load off the 512px texture and returns zero, which reads
	//	on screen as edges clipped by whatever happens to be behind. That is
	//	indistinguishable from depth occlusion by eye. Both classes are logged
	//	together so one
	//	run decides: hud 0 means the element never got the HUD depth range and
	//	depth is live; hud non-zero means depth is exonerated and the constants
	//	are the remaining suspect.
	static u32 s_fwd_next = 0;
	if (RenderDebug::Enabled() && r5_throttled(s_fwd_next, 10000))
	{
		u32 world = 0, hud = 0, cam_imm = 0, cam_sorted = 0, water_drawn = 0;
		//	Count unique water visuals: water entries with distinct
		//	v pointers. Small fixed-size table because this runs inside
		//	a wall-clock gate and the list is bounded per frame. Unique
		//	≈ total → distinct tiles; unique ≪ total → repeated draws.
		const dxRender_Visual* wv_seen[256] = {};
		u32 water_unique = 0;
		for (const ForwardEntry& f : m_forward)
		{
			//	Cam is checked first - cam entries carry hud==TRUE too (see the
			//	ForwardEntry comment), so this must stay an if/else-if chain,
			//	not independent counters, or a cam entry would double into both
			//	buckets. Split immediate (the plain bucket above, non-
			//	strict-B2F) from sorted (the strict-B2F tail bucket) - they now
			//	draw in different frame positions, so a single combined count
			//	can no longer say which one a given frame actually populated.
			if (f.cam)
				f.e->flags.bStrictB2F ? ++cam_sorted : ++cam_imm;
			else if (f.hud)
				++hud;
			else
				++world;
			if (f.e->flags.isWater)
			{
				++water_drawn;
				u32 j = 0;
				for (; j < water_unique; ++j)
					if (wv_seen[j] == f.v) break;
				if (j == water_unique && water_unique < 256)
					wv_seen[water_unique++] = f.v;
			}
		}
		const Fvector4& hp = g_pGamePersistent->m_pGShaderConstants->hud_params;
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK forward: %u world, %u hud, %u cam (%u imm, %u sorted) | water %u drawn (%u unique visuals) | "
		    "screen_res %ux%u | hud_params %.4f %.4f %.4f %.4f | "
		    "heap-pressure mip skip %u | water skipped %u | fade portals %u",
		    world, hud, cam_imm + cam_sorted, cam_imm, cam_sorted, water_drawn, water_unique,
		    Device.dwWidth, Device.dwHeight, hp.x, hp.y, hp.z, hp.w,
		    HWVK.HeapPressureSkip(), m_forward_water_skipped, fade_portals_drained);

		//	Every texture the HUD forward elements sample, with its ACTUAL extent.
		//	The reticle shader sizes its lookup from a hardcoded 512.0 and reads
		//	the result with s_base.Load, so a texture that arrived smaller than
		//	512 - which r5_texture_load_lod will do under heap pressure, on UI
		//	textures too, where R4 has no such term - sends the Load off the
		//	image and returns zero. That reads on screen as a displaced, partly
		//	missing reticle, which is indistinguishable by eye from depth
		//	occlusion.
		for (const ForwardEntry& f : m_forward)
		{
			if (!f.hud || !f.e || f.e->passes.empty())
				continue;
			SPass& P = *f.e->passes[0];
			if (!P.T._get() || P.T->empty())
				continue;
			for (u32 i = 0; i < P.T->size(); ++i)
			{
				CTexture* t = (*P.T)[i].second._get();
				if (!t)
					continue;
				//	IScopeLense is the field to read here. On DX11 it is
				//	dispatched FIRST in r__dsgraph_build, ahead of the HUD, B2F
				//	and water arms, and every non-zero case returns immediately
				//	pins the element to mapHUD keyed on EPS rather than distSQ,
				//	so a lens is forced to the front and never sorted at all; 2
				//	and 3 get their own passes, mapScopeHUDSorted with a
				//	dedicated rmNear/rmNormal bracket. The whole block is #if
				//	USE_DX11 and R5 implements none of it, so a lens falls
				//	through to the ordinary blended path and my distance sort
				//	then orders it against the glass in front of it. Non-zero
				//	here means the sort is the defect, not the depth range.
				VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK hud tex: '%s' slot %u  %ux%u | scope lens %u%s",
				    t->cName.c_str(), (*P.T)[i].first, t->get_Width(), t->get_Height(),
				    u32(f.e->flags.iScopeLense),
				    (512 == t->get_Width() || 0 == t->get_Width()) ? "" : "  <-- not 512, Load will miss");
			}
		}
	}
	//	Shader bus object masks, forward and sorted world meshes into the coverage targets, then
	//	forward HUD meshes under the HUD projection (R4's r_dsgraph_render_bus_forward; the HUD part
	//	extends it to the HUD entries R5 keeps in this list). Cam-attached entries redrew above.
	if (g_r5_bus_forward)
	{
		bool hud_any = false;
		for (const ForwardEntry& f : m_forward)
			if (!f.cam && r5_bus_mask_wants_forward(f.bus_tag))
			{
				hud_any = hud_any || f.hud;
				r5_bus_mask_capture(f.hud ? R5_BUSMASK_FORWARD_HUD : R5_BUSMASK_FORWARD, f.v, f.e, f.xform, f.robj, 1.f,
				                    f.fov, f.bus_tag);
			}
		if (hud_any)
		{
			CHudInitializer hud_xform(true);
			rmNear();
			r5_bus_mask_replay_forward_hud();
			rmNormal();
		}
	}
	r5_bus_mask_replay_forward();
	m_forward_count = (u32)m_forward.size();
	m_forward.clear();
}

//	--------------------------------------------------------------------------
//	3DSS types 1/2 (back/zwrite lens) - R4's r_dsgraph_render_hud. Called from
//	the R5P_hud block (below in this file) right after g_hud->Render_Last()
//	returns, while its CHudInitializer(true) bracket is still live - matching
//	R4's own CHudInitializer(true) held for the whole of r_dsgraph_render_hud.
//	Type 1 (m_scope_back) drains under rmNear() - the SAME near-range bracket the
//	R5P_hud block already opened around Render_Last(), so this runs INSIDE that
//	bracket, ahead of its own rmNormal() call below - matching R4's mapHUD drain,
//	which happens under the FIRST rmNear()/rmNormal() pair inside
//	r_dsgraph_render_hud, ahead of the mapScopeHUD block. FUNCTIONAL PARITY fix
//	(Sol finding 6): m_scope_back is R4's mapHUD itself, not a lens-only stand-
//	in for it - add_Dynamic's own plain HUD arm (this file) collects into the
//	SAME list, keyed on distSQ, instead of drawing immediately, so it sorts and
//	drains HERE alongside type 1 in one pass, exactly matching R4's single
//	r_dsgraph_render_graph_sorted(mapHUD) call (see ScopeLenseEntry's own
//	header comment in r5.h for the full shape). Type 2 (m_scope_zwrite) drains
//	AFTER this function's own rmNormal() call - R4's own mapScopeHUD block runs
//	after r_dsgraph_render_hud's first rmNormal(), under whatever depth range
//	that left (NORMAL, not near) while the SAME CHudInitializer(true) stays
//	alive, so the HUD projection matrices are unchanged even though the near-
//	plane compression is not applied. Gated on scope_3D_fake_enabled exactly as
//	R4 gates it; slot 3 is redirected to rt_ssfx_temp (R4's SAME registry alias
//	family - r5_rendertarget.h's own header comment) for the duration of the
//	drain, then restored to null or rt_MotionVectors depending on
//	o.ssfx_motionvectors, R4's own restore branch.
void CRender::render_scope_hud()
{
	if (!scope_3D_fake_enabled)
		return;

	//	Finding 5: R4's r_dsgraph_render_graph_sorted reads back item.ssa
	//	(threaded in unchanged from r__dsgraph_build.cpp's CalcSSA at routing
	//	time - see ScopeLenseEntry's own header comment) as
	//	`V->Render(calcLOD(item.ssa, V->vis.sphere.R))`. The forced Render(1.f)
	//	this replaced discarded that per-item SSA and always drew full detail,
	//	breaking the GLOD transition.
	auto draw_scope = [this](const ScopeLenseEntry& s)
	{
		//	Own field of view, as R4's sorted-graph drain draws mapHUD/
		//	mapScopeHUD items; the caller's bracket holds the near range.
		CCustomFOVInitializer fov_projection(s.fov);
		RCache.set_xform_world(s.xform);
		RCache.set_Element(s.e);
		apply_object(s.robj);
		apply_lmaterial();
		//	3DSS lens/zwrite drain (single-pass, s.e->passes[0] - matches
		//	set_Element(s.e)'s own implicit pass-0 default above). Real ssa is
		//	available here (s.ssa, the same value calcLOD below consumes) - not
		//	forced. Stamped right before Render().
		r5_vk_demand_touch_element0(s.e, s.ssa, r5_vk_demand_flags_for(s.v, s.e) | vkDemandHUD, EVkDemandPath::ScopeHud);
		s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
	};

	if (!m_scope_back.empty())
	{
		//	FUNCTIONAL PARITY fix (Sol finding 6): this list now mixes type-1
		//	lens entries (key=EPS, is_lens=true) with ordinary HUD geometry
		//	deferred from add_Dynamic's plain `else` arm (key=distSQ,
		//	is_lens=false, this file) - R4's SAME mapHUD shares both.
		//	DSGraphItem<float,false>:: operator< (R4's mapHUD is
		//	Reverse=false): plain ascending sortKey, matching R4's single
		//	std::sort(mapHUD) call. EPS is many orders of magnitude below any
		//	real distSQ, so every lens entry still sorts ahead of every
		//	ordinary entry here - R4's own observed order, not a coincidence of
		//	this sort being stable.
		std::sort(m_scope_back.begin(), m_scope_back.end(),
		          [](const ScopeLenseEntry& a, const ScopeLenseEntry& b) { return a.key < b.key; });
		rmNear();
		for (const ScopeLenseEntry& s : m_scope_back)
		{
			if (s.is_lens)
			{
				draw_scope(s);
				continue;
			}
			//	Ordinary HUD entry: the SAME per-pass shape add_Dynamic's own
			//	`else` arm drew inline before this fix (this file, the arm's
			//	own comment) - R4's mapDynamicPasses-equivalent immediate-mode
			//	loop, untouched, just replayed here instead of at collect
			//	time so it can share this drain's sort order with type 1.
			for (u32 iPass = 0; iPass < s.e->passes.size(); ++iPass)
			{
				if (s.e->passes[iPass] == nullptr)
					continue;
				if (RenderDebug::Enabled())
					r5_report_scope_mismatch(s.e->passes[iPass]->ps._get(), r5_staged_color_count());
				//	World before element - see render_scene_distort for why that
				//	order is load-bearing. Do not re-swap these two lines.
				CCustomFOVInitializer fov_projection(s.fov);
				RCache.set_xform_world(s.xform);
				RCache.set_Element(s.e, iPass);
				apply_object(s.robj);
				apply_lmaterial();
				const float LOD = calcLOD(s.ssa, s.v->vis.sphere.R);
				set_LOD(LOD);
				//	Ordinary HUD entry replay of add_Dynamic's own per- pass
				//	draw arm - real ssa (s.ssa), touched per pass like the
				//	dynamic immediate site. Stamped right before Render()
				//	below.
				r5_vk_demand_touch_pass(s.e->passes[iPass]._get(), s.ssa,
				    r5_vk_demand_flags_for(s.v, s.e) | vkDemandHUD, EVkDemandPath::ScopeHud);
				s.v->Render(LOD);
			}
		}
		rmNormal();
	}

	if (!m_scope_zwrite.empty() && Target && Target->rt_ssfx_temp)
	{
		//	DSGraphItem<float,false>::operator< (R4's mapScopeHUD is
		//	Reverse=false): plain ascending distSQ, nearest first.
		std::sort(m_scope_zwrite.begin(), m_scope_zwrite.end(),
		          [](const ScopeLenseEntry& a, const ScopeLenseEntry& b) { return a.key < b.key; });
		RCache.set_RT(Target->rt_ssfx_temp->pRT, 3);
		for (const ScopeLenseEntry& s : m_scope_zwrite)
			draw_scope(s);
		if (!o.ssfx_motionvectors)
			RCache.set_RT(nullptr, 3);
		else if (Target->rt_MotionVectors)
			RCache.set_RT(Target->rt_MotionVectors->pRT, 3);
	}
	RCache.set_xform_world(Fidentity);
}

//	--------------------------------------------------------------------------
//	3DSS type 3 (reticle) - R4's render_Reticle()/r_dsgraph_render_ScopeSorted():
//	strict back-to-front under HUD projection. Called from
//	CRenderTarget::phase_3DSSReticle() (r5_rendertarget.cpp), R4's own call shape
//	(RImplementation.render_Reticle() -> GMBase.r_dsgraph_render_ScopeSorted()).
void CRender::render_ScopeSorted()
{
	if (m_scope_reticle.empty())
		return;

	//	DSGraphItem<float,true>::operator<: `other.sortKey < sortKey`, so
	//	std::sort leaves the FARTHEST entry first - descending distSQ, R4's
	//	strict back-to-front (the same direction render_scene_forward's own
	//	strict-B2F tail sorts in).
	std::sort(m_scope_reticle.begin(), m_scope_reticle.end(),
	          [](const ScopeLenseEntry& a, const ScopeLenseEntry& b) { return a.key > b.key; });

	CHudInitializer initializer(true);
	rmNear();
	for (const ScopeLenseEntry& s : m_scope_reticle)
	{
		//	Own field of view, as R4's mapScopeHUDSorted drain.
		CCustomFOVInitializer fov_projection(s.fov);
		RCache.set_xform_world(s.xform);
		RCache.set_Element(s.e);
		apply_object(s.robj);
		apply_lmaterial();
		//	Finding 5, same R4 shape as render_scope_hud's draw_scope above.
		//	reticle drain, single-pass (set_Element(s.e) above defaults to pass
		//	0), real ssa. Stamped right before Render().
		r5_vk_demand_touch_element0(s.e, s.ssa, r5_vk_demand_flags_for(s.v, s.e) | vkDemandHUD, EVkDemandPath::ScopeHud);
		s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
	}
	rmNormal();
	RCache.set_xform_world(Fidentity);
}

//	--------------------------------------------------------------------------
//	R4's r_dsgraph_render_hudfull (o.ssfx_core): the ordinary HUD geometry the
//	G-buffer HUD draw already drew, redrawn without jitter so the upscaled
//	position pass has a jitter-free HUD depth. Same element, same transform,
//	element 0 only as R4 (the queue holds one entry per visual, not per pass).
//	R4 does not call apply_object/apply_lmaterial here; they are kept because
//	every R5 element draw stages them, and the constants they set are the same
//	ones the original HUD draw used.
void CRender::render_hudfull(bool scope_fix)
{
	if (!m_hud_mask.empty())
	{
		std::sort(m_hud_mask.begin(), m_hud_mask.end(),
		          [](const ScopeLenseEntry& a, const ScopeLenseEntry& b) { return a.key < b.key; });
		CHudInitializer hud_xform(true);
		rmNear();
		for (const ScopeLenseEntry& s : m_hud_mask)
		{
			RCache.set_xform_world(s.xform);
			RCache.set_Element(s.e);
			apply_object(s.robj);
			apply_lmaterial();
			//	No jitter here: R4's own override.
			RCache.set_c("ssfx_jitter", 0.f, 0.f, 0.f, 0.f);
			s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
		}
		rmNormal();
		RCache.set_xform_world(Fidentity);
	}
	m_hud_mask.clear();

	if (scope_fix)
		render_scope_fix(0);
}

//	R4's r_dsgraph_render_ScopeSorted_fix: the reticle entries redrawn with the
//	SSFX 3DSS mask shader (phase 0: depth-tested silhouette of the scope mesh)
//	or border shader (phase 1: the same mesh scaled 1.1x about its box centre,
//	drawing only the ring around the silhouette). The element is the shader's
//	E[0], bound the way the other global material overrides are
//	(render_scene_water). R4 queues these entries without a field of view, so
//	none is applied; the caller has staged the target and depth.
void CRender::render_scope_fix(int phase)
{
	if (m_scope_reticle.empty() || !Target)
		return;
	ref_shader& shader = (0 == phase) ? Target->s_ssfx_3dss_mask : Target->s_ssfx_3dss_edge;
	if (!shader._get() || !shader->E[0]._get())
		return;
	ShaderElement* e = &*shader->E[0];

	CHudInitializer hud_xform(true);
	rmNear();
	for (const ScopeLenseEntry& s : m_scope_reticle)
	{
		Fvector center;
		center.set(0.f, 0.f, 0.f);
		float scale = 1.f;
		if (0 != phase)
		{
			s.v->vis.box.getcenter(center);
			scale = 1.1f;
		}
		RCache.set_xform_world(s.xform);
		RCache.set_Element(e);
		apply_object(s.robj);
		apply_lmaterial();
		RCache.set_c("m_center", center.x, center.y, center.z, scale);
		s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
	}
	rmNormal();
	RCache.set_xform_world(Fidentity);
}

//	R4's r_dsgraph_render_afterupscaling (o.ssfx_core): the afterupscaling(true)
//	entries under HUD projection, without jitter, after TAA - so they land on
//	the resolved scene instead of being smeared by the temporal blend. Element
//	0 only, as R4.
void CRender::render_afterupscaling()
{
	if (m_after_upscaling.empty())
		return;
	CHudInitializer hud_xform(true);
	rmNear();
	for (const ScopeLenseEntry& s : m_after_upscaling)
	{
		RCache.set_xform_world(s.xform);
		RCache.set_Element(s.e);
		apply_object(s.robj);
		apply_lmaterial();
		RCache.set_c("ssfx_jitter", 0.f, 0.f, 0.f, 0.f);
		r5_vk_demand_touch_element0(s.e, s.ssa, r5_vk_demand_flags_for(s.v, s.e) | vkDemandHUD, EVkDemandPath::Forward);
		s.v->Render(calcLOD(s.ssa, s.v->vis.sphere.R));
	}
	rmNormal();
	RCache.set_xform_world(Fidentity);
	m_after_upscaling.clear();
}

//	--------------------------------------------------------------------------
//	Scope/shader output-layout guard, the named recurring class on this
//	project: an element whose pixel shader declares more SV_Target outputs than
//	the open render scope has attachments silently drops the extras
//	(deffer_particle in a 1-attachment scope wrote its packed position into
//	rt_Color and lost the colour target). N > M is the actionable direction; N
//	< M is legal wherever the caller has not proven otherwise (the
//	4-attachment G-buffer is filled by 2-output deffer shaders) - EXCEPT when
//	the caller already proved the element is forward-class (non-particle,
//	iPriority/2 != 0) and its pass declares exactly one output: that
//	combination can only mean a forward shader executing inside the deferred
//	scope, so callers that have not proven the class pass forward_class=false
//	and never trip it.
//	Wall-clock throttled, deduped per distinct shader name per window, and the
//	dedup set resets on the same tick a line prints - an unreset cap fills
//	during the loading screen and goes permanently silent, which has produced
//	four false negatives on this project.
static u32 s_scope_report_next = 0;
static LPCSTR s_scope_seen[16];

static void r5_report_scope_mismatch(const SPS* ps, u32 scope_attachments, bool forward_class)
{
	if (!ps)
		return;
	const bool over = ps->ps_outputs > scope_attachments;
	const bool under = forward_class && ps->ps_outputs == 1 && scope_attachments > 1;
	if (!over && !under)
		return;   // outputs all land in an attachment, or an unproven short-fall: not this class

	const u32 now = Device.dwTimeGlobal;
	if (now >= s_scope_report_next)
	{
		s_scope_report_next = now + 10000;   // 10 s window
		for (LPCSTR& e : s_scope_seen)
			e = nullptr;   // re-arm the dedup set on the same tick a line may print
	}
	LPCSTR name = ps->cName.c_str();
	for (LPCSTR& e : s_scope_seen)
	{
		if (e == name)
			return;   // already reported this window
		if (!e)
		{
			e = name;
			break;
		}
	}
	if (over)
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK scope: '%s' PS declares %u outputs, scope has %u attachments",
		    name, ps->ps_outputs, scope_attachments);
	else
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK scope: '%s' forward-class PS declares 1 output, deferred scope has %u attachments",
		    name, scope_attachments);
}

//	The STAGED render-target bindings are the scope the next draw will open:
//	the draw commits them on its first Render, which happens AFTER the mismatch
//	check runs. The committed scope (RenderScopeVK) is the wrong comparison
//	here - phase_scene_begin stages the G-buffer bindings without opening the
//	scope, so the first draw of every frame would be measured against the
//	previous scope (the one-attachment sky) and report a mismatch that never
//	happens at rasterization. The staged count is exactly what the scope Set()
//	opens with, so it answers the real question: will the shader's outputs land
//	in an attachment?
static u32 r5_staged_color_count()
{
	u32 count = 0;
	for (u32 i = 0; i < 4; ++i)
		if (RCache.get_RT(i))
			++count;
	return count;
}

//	Why this aggregator exists: HOM.visible(vis_data&) has two ways to answer
//	"not occluded" unconditionally that are SILENT from the admission side -
//	bEnabled false (Load() never reaching HOM.cpp, or an Unload() with no
//	matching reload), or Render_DB's frustum_query against the loaded .hom
//	model coming back empty, which leaves Raster with nothing rasterized for
//	_visible()'s Raster.test() to ever find. Neither shows in hom_tests/
//	hom_rasters: those count call attempts, not whether CHOM::Render() did real
//	work this frame. So this sums the three per-frame HOM walks (static
//	render_scene_flat, dynamic render_scene_dynamic, particle
//	render_scene_particles_gbuffer) into one line printed alongside
//	Device.Statistic->RenderCALC_HOM's own count/result, and one capture then
//	shows both sides. HOM does cull on this renderer: 'VK hom:' reports single
//	digits to several hundred `rejected` per frame against roughly 600-4500
//	`issued` (588 of 4468 in one sampled frame) with CHOM::Render called and
//	costing real milliseconds, and 'VK scene's own `occluded` field is nonzero
//	alongside it. A zero `rejected` beside a zero RenderCALC_HOM cost is the
//	fail-open signature this record was added to catch, not the normal state.
static u32 s_hom_agg_frame = 0xFFFFFFFFu;
static u32 s_hom_agg_issued = 0, s_hom_agg_resolved = 0, s_hom_agg_rejected = 0;

static void r5_hom_census_add(u32 issued, u32 resolved, u32 rejected)
{
	if (Device.dwFrame != s_hom_agg_frame)
	{
		s_hom_agg_frame = Device.dwFrame;
		s_hom_agg_issued = s_hom_agg_resolved = s_hom_agg_rejected = 0;
	}
	s_hom_agg_issued += issued;
	s_hom_agg_resolved += resolved;
	s_hom_agg_rejected += rejected;
}

//	Same frame-keyed aggregation shape as r5_hom_census_add just above,
//	scoped to flora: render_smap_static is the ONE caster-list function
//	shared by rain/spot/point (this file's own header comment on the
//	function), called many times a frame (once for rain, once per spot
//	light, up to six times per point light face) - a per-call print would
//	be spam, so each call's local flora tally is summed here and printed
//	once from the SAME 'VK hom:' report tail below (already this file's
//	established cross-cutting frame-aggregate print site) as 'VK flora
//	spot/point/rain:'. Labeled distinct from render_scene_flat's 'VK
//	flora:' and render_scene_smap's 'VK flora sun-smap:' - all three feed
//	the SAME RCache.stat.r.s_flora accumulator, none is the total alone.
static u32 s_flora_smap_agg_frame = 0xFFFFFFFFu;
static u32 s_flora_smap_agg_considered = 0, s_flora_smap_agg_admitted = 0,
    s_flora_smap_agg_rej_type_filter = 0, s_flora_smap_agg_rej_frustum = 0,
    s_flora_smap_agg_rej_ssa = 0, s_flora_smap_agg_rej_no_element = 0,
    s_flora_smap_agg_rej_starved = 0;

static void r5_flora_smap_census_add(u32 considered, u32 admitted, u32 rej_type_filter, u32 rej_frustum,
                                      u32 rej_ssa, u32 rej_no_element, u32 rej_starved)
{
	if (Device.dwFrame != s_flora_smap_agg_frame)
	{
		s_flora_smap_agg_frame = Device.dwFrame;
		s_flora_smap_agg_considered = s_flora_smap_agg_admitted = s_flora_smap_agg_rej_type_filter =
		    s_flora_smap_agg_rej_frustum = s_flora_smap_agg_rej_ssa = s_flora_smap_agg_rej_no_element =
		        s_flora_smap_agg_rej_starved = 0;
	}
	s_flora_smap_agg_considered += considered;
	s_flora_smap_agg_admitted += admitted;
	s_flora_smap_agg_rej_type_filter += rej_type_filter;
	s_flora_smap_agg_rej_frustum += rej_frustum;
	s_flora_smap_agg_rej_ssa += rej_ssa;
	s_flora_smap_agg_rej_no_element += rej_no_element;
	s_flora_smap_agg_rej_starved += rej_starved;
}


//	Sort keys for FlatDraw, see its declaration. Free functions so the collect
//	loop stays readable; both are called once per appended entry.
static u64 r5_flat_pipe_key(const SPass* P)
{
	const auto mix = [](u64 x)
	{
		x ^= x >> 33;
		x *= 0xff51afd7ed558ccdULL;
		x ^= x >> 33;
		return x;
	};
	const u64 vs = reinterpret_cast<uintptr_t>(P->vs._get());
	const u64 ps = reinterpret_cast<uintptr_t>(P->ps._get());
	const u64 st = reinterpret_cast<uintptr_t>(P->state._get());
	const u64 shader = mix(vs ^ (mix(ps) + 0x9E3779B97F4A7C15ULL));
	return (shader & 0xFFFFFFFF00000000ULL) | (mix(st) >> 32);
}

static u16 r5_flat_depth_q(float dist_sq)
{
	float d = _sqrt(dist_sq);
	//	Written so NaN (every comparison false) and +inf both take the clamp.
	if (!(d < 32767.f))
		d = 32767.f;
	if (!(d > 0.f))
		d = 0.f;
	return u16(d * 2.f);
}

void CRender::render_scene_flat()
{
	//	Dropped rather than drained: if a frame collects water, distortion,
	//	wallmarks, LOD billboards or emissive elements and never reaches the
	//	pass that draws them, these pointers must not survive into the next
	//	one - a level unload frees the visuals behind them.
	m_emissive.clear();
	m_water.clear();
	m_distort.clear();
	m_forward.clear();
	m_renderable_ui.clear();
	m_wmarks.clear();
	m_lods.clear();
	m_particles_forward.clear();
	m_flat_draws.clear();
	//	3DSS: dropped for the identical reason - an entry must never survive
	//	into the next frame. Cleared with the rest even when
	//	scope_3D_fake_enabled is off (a level-unload/vid_restart edge could
	//	otherwise strand a pointer from a frame where the cvar was on).
	m_scope_back.clear();
	m_scope_zwrite.clear();
	m_scope_reticle.clear();
	m_hud_mask.clear();
	m_after_upscaling.clear();
	//	Explicit rebind here, where R4's equivalent scene pass has none - R4's
	//	dsgraph draw relies on RCache's own SetCacheXform cache instead. Not a
	//	divergence in VALUE: nothing writes Device.mView between device.cpp's
	//	Matrices block and this frame's Render() call (see the D1 note at this
	//	function's ViewBase build, r5.cpp), so R4's cached read and this direct
	//	read are the same bytes. The explicit set is required here because R5's
	//	Vulkan constant upload has no equivalent of R4's implicit per-draw
	//	cache flush - VK needs the value pushed before the ring is consumed,
	//	not lazily on first access.
	RCache.set_xform_world(Fidentity);
	RCache.set_xform_view(Device.mView);
	RCache.set_xform_project(Device.mProject);

	//	Three quarters of the constant slice, so the scene cannot spend the whole
	//	ring. Running it dry mid-frame does not only truncate the scene: every
	//	pass after this one loses its constants too, and the UI drawing without
	//	them reads as the console and pause menu having stopped working. A
	//	partial level beats a dead UI, so the walk yields early.
	const VkDeviceSize budget = (ConstantRingVK.slice_size / 4) * 3;

	//	m_lod_owner rebuild, once per level (r5.h). g_pGameLevel is a fresh
	//	IGame_Level instance every load (x_ray.cpp:
	//	NEW_INSTANCE(CLSID_GAME_LEVEL)), including a same-level
	//	reload/quickload, so comparing it catches every case that would
	//	otherwise leave this index pointing at FLOD objects level_Unload
	//	already freed via xr_delete.
	//	A single forward pass suffices: FHierrarhyVisual::Load resolves each
	//	OGF_CHILDREN_L id through ::Render->getVisual(id), i.e. Visuals[id],
	//	which can only already be populated if that child loaded first - so by
	//	the time this scan reaches an MT_LOD parent, every one of its children
	//	has already gone into index_of below. One-time cost, not a per-frame
	//	one - the per-frame gate in the walk is a single array read. Size
	//	mismatch rebuilds too, and is not redundant with the pointer test:
	//	xr_delete followed by NEW_INSTANCE can hand back the SAME address for
	//	the new IGame_Level, in which case the pointer compare alone would keep
	//	a table built against the previous level's Visuals[]. level_Unload
	//	clears the pair for the same reason it clears m_distort.
	if ((void*)g_pGameLevel != m_lod_owner_level || m_lod_owner.size() != Visuals.size())
	{
		m_lod_owner_level = (void*)g_pGameLevel;
		m_lod_owner.assign(Visuals.size(), nullptr);
		//	Fix: rebuilt in lockstep with m_lod_owner above - see that field's
		//	own comment (r5.h) for the ancestor-chain gate it feeds.
		m_lod_parent_of.clear();
		xr_unordered_map<dxRender_Visual*, u32> index_of;
		index_of.reserve(Visuals.size());
		//	Replaces the ORIGINAL direct-child-only owner build with R4's
		//	real recursion semantics (r__dsgraph_build.cpp's MT_LOD case,
		//	dispatched through add_leafs_Static -> add_leaf_Static's own
		//	MT_HIERRARHY/MT_LOD switch, r__dsgraph_build.cpp) - a LOD child
		//	reached only through an intermediate MT_HIERRARHY container used to
		//	get NO owner at all (the outer rebuild loop below only starts
		//	recursion from an MT_LOD root, so an MT_HIERRARHY discovered as a
		//	Visuals[] entry in its own right was skipped by the `MT_LOD !=
		//	Vi->Type` continue, and the render walk's OWN unconditional
		//	skip_hier gate for MT_HIERRARHY never re-derives ownership either)
		//	- so that grandchild drew at any distance, ghosted full detail next
		//	to its own LOD's billboard exactly like the direct-child bug this
		//	table was built to fix. LodOwnerBuild::assign recurses THROUGH
		//	MT_HIERRARHY (it has no ssa test of its own - R4's add_leaf_Static
		//	falls through it unconditionally too) but STOPS at a nested MT_LOD,
		//	claiming only the nested LOD's own slot: a nested LOD makes its OWN
		//	independent billboard-vs-recurse decision once ITS enclosing LOD's
		//	gate admits it (the flat walk's m_lod_owner check re-applies per
		//	Visuals[] entry, so the nested LOD's OWN children get their OWN
		//	owner when the outer i-loop below reaches the nested LOD's own
		//	index - not here, and not transitively through this recursion).
		struct LodOwnerBuild
		{
			xr_vector<FLOD*>& owner;
			const xr_unordered_map<dxRender_Visual*, u32>& index_of;
			//	Fix (RevSectorPost re-triage): see m_lod_parent_of's own
			//	comment (r5.h) for why this exists and what the render-time
			//	gate does with it.
			xr_unordered_map<FLOD*, FLOD*>& parent_of;

			void assign(FLOD* lod, dxRender_Visual* v) const
			{
				if (!v)
					return;
				auto it = index_of.find(v);
				if (it == index_of.end())
					return;
				if (MT_HIERRARHY == v->Type)
				{
					FHierrarhyVisual* pv = static_cast<FHierrarhyVisual*>(v);
					for (IRenderVisual* c : pv->children)
						assign(lod, static_cast<dxRender_Visual*>(c));
					return;
				}
				owner[it->second] = lod;
				//	Nested MT_LOD: claim its own slot, above, record the
				//	ancestor link (m_lod_parent_of) so the render-time gate
				//	can walk the FULL enclosing-LOD chain, then stop - see
				//	this struct's header comment for why its OWN children
				//	are NOT recursed into from here (the outer i-loop's own
				//	visit to the nested LOD's index does that instead).
				if (MT_LOD == v->Type)
					parent_of[static_cast<FLOD*>(v)] = lod;
			}
		};
		LodOwnerBuild lod_builder{m_lod_owner, index_of, m_lod_parent_of};
		for (u32 i = 0; i < Visuals.size(); ++i)
		{
			dxRender_Visual* Vi = Visuals[i];
			index_of[Vi] = i;
			if (!Vi || MT_LOD != Vi->Type)
				continue;
			FLOD* pV = static_cast<FLOD*>(Vi);
			for (IRenderVisual* rv : pV->children)
				lod_builder.assign(pV, static_cast<dxRender_Visual*>(rv));
		}

		//	(r5.h's m_sector_owner comment): same rebuild, same index_of, same
		//	invalidation - this half assigns each Visuals[] leaf its OWNING
		//	sector by walking every CSector_R5:: root recursively, structurally
		//	mirroring shared add_Static/ add_leaf_Static's MT_HIERRARHY/MT_LOD
		//	switch with the frustum/HOM test itself left out (that runs per-
		//	frame below, against m_camera_sector_frustums). MT_HIERRARHY
		//	containers recurse without claiming their own Visuals[] slot - this
		//	walk's flat loop skips them unconditionally before ever reaching
		//	the sector-admission test (skip_hier, below), so they need no
		//	owner. MT_LOD nodes claim their OWN slot (the billboard-vs-recurse
		//	arm further down IS a real per-frame admission point for that slot)
		//	and then recurse into their children too, matching add_Static's
		//	MT_LOD case which still dispatches through the switch for each
		//	child rather than assuming every LOD child is a leaf.
		struct SectorOwnerBuild
		{
			xr_vector<CSector_R5*>& owner;
			const xr_unordered_map<dxRender_Visual*, u32>& index_of;

			void assign(CSector_R5* sector, dxRender_Visual* v) const
			{
				if (!v)
					return;
				auto it = index_of.find(v);
				if (it == index_of.end())
					return;
				if (MT_HIERRARHY == v->Type)
				{
					FHierrarhyVisual* pv = static_cast<FHierrarhyVisual*>(v);
					for (IRenderVisual* c : pv->children)
						assign(sector, static_cast<dxRender_Visual*>(c));
					return;
				}
				owner[it->second] = sector;
				if (MT_LOD == v->Type)
				{
					FLOD* pv = static_cast<FLOD*>(v);
					for (IRenderVisual* c : pv->children)
						assign(sector, static_cast<dxRender_Visual*>(c));
				}
			}
		};
		m_sector_owner.assign(Visuals.size(), nullptr);
		SectorOwnerBuild builder{m_sector_owner, index_of};
		for (CSector_R5& sec : m_sectors)
			builder.assign(&sec, sec.root);

		//	Same rebuild, same gate (r5.h's m_sun_castable comment) - a forward
		//	pass over the just-(re)built Visuals[], pre-evaluating
		//	render_scene_smap's sun-loop static gate once per level instead of
		//	once per cascade per frame (3x/frame). Any entry excluded here
		//	would have hit that loop's own first `continue` every time
		//	regardless of cascade, sector or frustum, so dropping it from the
		//	index is behaviour- preserving by construction, not an
		//	approximation.
		m_sun_castable.clear();
		m_sun_castable.reserve(Visuals.size());
		for (u32 i = 0; i < Visuals.size(); ++i)
		{
			dxRender_Visual* Vi = Visuals[i];
			if (!Vi || MT_HIERRARHY == Vi->Type || MT_LOD == Vi->Type || !Vi->shader ||
			    Vi->flags.test(IRenderVisualFlags::eNoShadow))
				continue;
			m_sun_castable.push_back(i);
		}
		m_sun_castable_excluded = u32(Visuals.size()) - u32(m_sun_castable.size());

		//	3A-3 dense walk tables (r5.h's m_walk_* comment), same rebuild, same
		//	index_of. CSR child lists from get_children() (null and out-of-
		//	Visuals[] children dropped - the flat loop never saw them either) and
		//	each sector's root as a Visuals[] index. Read-only until the next
		//	level, so the shadow-cull workers share them lock-free. The
		//	m_lod_owner/m_sector_owner/m_sun_castable scaffolding above stays:
		//	it still drives the legacy flat walk (r__vk_walk_hier 0) that the
		//	r__vk_walk_verify parity check compares against.
		m_walk_child_begin.assign(Visuals.size() + 1, 0);
		m_walk_children.clear();
		for (u32 i = 0; i < Visuals.size(); ++i)
		{
			m_walk_child_begin[i] = u32(m_walk_children.size());
			dxRender_Visual* Vi = Visuals[i];
			xr_vector<IRenderVisual*>* kids = Vi ? Vi->get_children() : nullptr;
			if (!kids)
				continue;
			for (IRenderVisual* c : *kids)
			{
				if (!c)
					continue;
				auto it = index_of.find(static_cast<dxRender_Visual*>(c));
				if (it != index_of.end())
					m_walk_children.push_back(it->second);
			}
		}
		m_walk_child_begin[Visuals.size()] = u32(m_walk_children.size());
		m_walk_sector_root.assign(m_sectors.size(), R5_NO_VISUAL);
		for (CSector_R5& sec : m_sectors)
		{
			if (!sec.root)
				continue;
			auto it = index_of.find(sec.root);
			if (it != index_of.end())
				m_walk_sector_root[sec.id] = it->second;
		}
	}

	//	r__vk_walk_verify: arm the parity self-check for this frame (the camera
	//	walk here and every sun cascade read m_walk_verify_frame) and burn one
	//	of the requested frames. Then, with the per-level tables current,
	//	start the sun-cascade culls so they overlap the camera walk below
	//	(3A-4); render_scene_smap joins them.
	m_walk_verify_frame = r__vk_walk_verify > 0 && walk_tables_ready();
	if (r__vk_walk_verify > 0)
		--r__vk_walk_verify;
	r5_walk_why_arm(m_walk_verify_frame);
	sun_cull_begin();

	//	ONE portal-clipped traverse per frame, seeded at the camera's current
	//	sector with the camera's own view frustum - R4's
	//	GMBase.traverse(RImplementation.pLastSector, ViewBase, Device.
	//	vCameraPosition, Device.mFullTransform), options TQ_HOM|TQ_SSA|TQ_FADE
	//	bit-identical to GMBase's own VQ_HOM+VQ_SSA+VQ_FADE. The resulting map
	//	feeds BOTH this walk's admission test below AND render_scene_dynamic/
	//	particles', same as R4's single GMBase.traverse() feeding both
	//	r_dsgraph_capture_static and r_dsgraph_capture_dynamic - neither of
	//	those re-traverses. `out_faded` -> &m_faded_portals: (fade-quad draw)
	//	drains it from render_scene_forward() (r5_sectors.cpp's
	//	fade_portals_render, R4's exact fade_render() slot) - every portal
	//	r__sector.cpp's `DM.fade_portal` would have stashed this frame lands
	//	here, cleared by fade_portals_render() itself once drawn.
	m_camera_sector_frustums.reset(m_sectors.size());
	u32 sectors_reached = 0;
	struct StaticSectorCollector
	{
		u32* count;
		void on_sector(CSector_R5*) { ++*count; }
	} sector_collector{&sectors_reached};
	SectorTraverseStats camera_walk_stats{};
	TraverseSectors(pLastSector, ViewBase, Device.vCameraPosition, Device.mFullTransform,
	                 xr_make_delegate(&sector_collector, &StaticSectorCollector::on_sector),
	                 &camera_walk_stats, TQ_HOM | TQ_SSA | TQ_FADE, &m_faded_portals, &m_camera_sector_frustums);
	R5_TraverseReport(pLastSector, Device.vCameraPosition, TQ_HOM | TQ_SSA | TQ_FADE, camera_walk_stats);

	u32 drawn = 0, skipped = 0, starved = 0, culled = 0, tiny = 0, occluded = 0,
	    skip_hier = 0, skip_lod = 0, skip_lod_child = 0, nulls = 0, b2f_forward = 0, water_ssfx = 0,
	    wmarks = 0, lods = 0, pass_draws = 0, no_sector = 0, sector_unreached = 0,
	    hom_tests = 0, hom_rasters = 0, admitted = 0;
	u32 by_type[16] = {};
	//	Population census for the same StaticLodDivergence investigation the
	//	print site (this function's -dxdebug report block, below) documents -
	//	local, not `static`, matching by_type's own per-frame-then-print
	//	convention right above.
	u32 static_ssa_hist[8] = {};
	u32 static_lod_hist[4] = {};
	//	Flora-specific census: partitions flora_considered exactly into
	//	flora_admitted (queued with >=1 real pass) + flora_routed (queued
	//	into the water/forward/wmark/3DSS-scope lists instead of
	//	m_flat_draws - a DIFFERENT pass still Renders() these, so they are
	//	NOT rejections, just diverted; tree materials never set these flags
	//	in practice, but the counter stays honest if one ever does) plus the
	//	real rejection buckets below, mirroring the generic walk/draw
	//	counters above but scoped to MT_TREE_ST/MT_TREE_PM so a paired VK/DX
	//	capture can tell which gate is actually responsible for a flora-
	//	count gap instead of guessing from type-blind totals. flora_drawn is
	//	the draw-time survivor count of THIS walk's own sorted draw loop
	//	ONLY - it does not (and cannot, without instrumenting render_scene_
	//	forward/phase_wallmarks/the water and 3DSS-scope draw loops too, all
	//	outside this function) see a flora_routed entry actually Render()ing
	//	in its own separate pass. So flora_drawn == flora_admitted -
	//	flora_rej_starved holds exactly WHEN flora_routed is 0, which every
	//	shipped tree blender (Blender_tree.cpp) guarantees today - the
	//	moment flora_routed reads nonzero in a real capture, flora_drawn
	//	legitimately undercounts total flora draws by that same amount, by
	//	design, and the log line below says so explicitly rather than
	//	implying one clean total.
	u32 flora_considered = 0, flora_admitted = 0, flora_routed = 0, flora_drawn = 0,
	    flora_rej_starved = 0, flora_rej_lod_child = 0, flora_rej_no_sector = 0,
	    flora_rej_unreached = 0, flora_rej_frustum = 0, flora_rej_occluded = 0,
	    flora_rej_no_shader = 0, flora_rej_ssa = 0, flora_rej_no_element = 0;
	//	Dedup sets for the capped diagnostics below. Function-scope statics so
	//	a name logged this frame is not repeated next frame, and CLEARED on the
	//	same wall-clock tick as the scene report - without that reset they fill
	//	during the first rendered frames, which are the spawn view, and then go
	//	permanently silent. Every later frame would log nothing no matter where
	//	the player walked, which makes the instrument useless exactly when it is
	//	being read. Same trap as a first-N-frames gate, arrived at from a
	//	different direction.
	static xr_set<u64> seen_tiny, seen_lod;
	//	Nearest thing each rejection disposition discarded this frame, so a close
	//	rejection stands out against the distant clutter that is meant to be
	//	dropped. Reset per frame, not per report window: the point is where the
	//	player is standing right now.
	float near_cull = 1e30f, near_occ = 1e30f, near_hier = 1e30f, near_lod = 1e30f;
	float near_nosector = 1e30f, near_unreached = 1e30f;
	dxRender_Visual* near_cull_v = nullptr;
	dxRender_Visual* near_occ_v = nullptr;
	dxRender_Visual* near_hier_v = nullptr;
	dxRender_Visual* near_lod_v = nullptr;
	dxRender_Visual* near_nosector_v = nullptr;
	dxRender_Visual* near_unreached_v = nullptr;
	CTimer walk, prof;
	if (RenderDebug::Enabled())
		walk.Start();
	//	Phase census (r5.h:eR5Phase), five spans over this one function: the
	//	walk, the admission resolve, the state sort and the sorted draw loop -
	//	plus R5P_flat itself as the residual. Raw QPC pairs rather than
	//	R5_PHASE scopes because a scope would need braces around a 350-line
	//	loop - the reindent is the whole diff, and the accounting is identical.
	//	The enclosing R5_PHASE(R5P_flat) at the call site subtracts all of
	//	these, so its own slot reads the residual: the stash clears above and
	//	the throttled report block below, nothing else. (scene-begin cost
	//	split): walk vs admission used to be one fused R5P_collect bucket -
	//	this loop tests sector/frustum/HOM (R4's add_Static equivalent,
	//	r__dsgraph_build.cpp) and then, for whatever survives, resolves
	//	SSA/LOD/element and files it into a bucket (R4's
	//	r_dsgraph_insert_static equivalent, r__dsgraph_build.cpp) IN THE SAME
	//	PER-VISUAL ITERATION with ~19 different early `continue`s between the
	//	two halves - wrapping either half in braces would be the same reindent
	//	the comment above already rules out. ScopedStepTick (r5.h) is a local
	//	RAII guard instead: C++ destroys a loop-body local at every exit from
	//	an iteration, `continue` included, not only at the closing brace, so
	//	one guard constructed right after `V` is read accounts every exit into
	//	t_walk_ticks with ZERO changes to any of the loop's existing `continue`
	//	statements; `Switch()` at the one point the two halves are genuinely
	//	distinguishable (walk tests done, admission resolve not yet started -
	//	right after the HOM occlusion check above) flushes the walk segment and
	//	starts the admission one. Gated on RenderDebug::Enabled() throughout, like every
	//	other QPC pair in this file. Promoted out of this function to r5.h so
	//	the sorted draw loop below and render_smap_static's caster walk (both
	//	'VK draw split:'/'VK smap split:', this function's own census block)
	//	can reuse the identical mechanism instead of a second one.
	u64 t_walk_ticks = 0, t_admit_ticks = 0;
	float t_element = 0.f, t_render = 0.f;

	//	3A-3 hierarchical camera walk: R4's add_Static recursion from each
	//	reached sector's root (per-node frustum with mask propagation, HOM
	//	pruning whole occluded subtrees, MT_LOD child gate) yields the Visuals[]
	//	indices the admission loop below processes, in ascending order - the
	//	loop body is the flat walk's own, minus the per-visual walk tests the
	//	recursion already applied. r__vk_walk_hier 0, a level whose tables are
	//	not built, and every r__vk_walk_verify frame (which must DRAW with the
	//	legacy walk it is checking against) use the flat Visuals[] scan.
	const bool walk_tables_ok = walk_tables_ready();
	const bool verify_walk = m_walk_verify_frame && walk_tables_ok;
	const bool use_hier = r__vk_walk_hier && walk_tables_ok && !verify_walk;
	m_camera_walk_vis.clear();
	m_camera_walk_vis_legacy.clear();
	R5HierWhy cam_why; // 3A-3d: filled on verify frames with RenderDebug::Enabled() only
	if (use_hier || verify_walk)
	{
		const u64 hier_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
		//	CHOM::visible answers TRUE for any visual it already tested this
		//	frame, so a second walk over the same visuals would see the first
		//	one's cache instead of the real occlusion verdicts. A verify frame
		//	therefore snapshots every visual's HOM cache before the hierarchical
		//	walk and restores it before the legacy walk runs, so both walks see
		//	the identical starting state.
		xr_vector<std::pair<u32, u32>> hom_snapshot;
		if (verify_walk)
		{
			hom_snapshot.resize(Visuals.size());
			for (u32 i = 0; i < Visuals.size(); ++i)
				if (dxRender_Visual* Vi = Visuals[i])
					hom_snapshot[i] = {Vi->vis.hom_frame, Vi->vis.hom_tested};
		}
		auto restore_hom = [&]()
		{
			for (u32 i = 0; i < Visuals.size(); ++i)
				if (dxRender_Visual* Vi = Visuals[i])
				{
					Vi->vis.hom_frame = hom_snapshot[i].first;
					Vi->vis.hom_tested = hom_snapshot[i].second;
				}
		};
		m_camera_walk_scratch.begin(Visuals.size());
		R5StaticWalk cam_walk{Visuals, m_walk_child_begin, m_walk_children, m_camera_walk_scratch,
		                      m_camera_walk_vis, false, &HOM, Device.vCameraPosition};
		cam_walk.run(m_camera_sector_frustums, m_walk_sector_root);
		std::sort(m_camera_walk_vis.begin(), m_camera_walk_vis.end());
		//	HOM tests/rasters feed the census; the nodes HOM culled are NOT added
		//	to `occluded` - they are already inside the pruned count below, and
		//	the residual check sums each visual exactly once.
		hom_tests += cam_walk.hom_tests;
		hom_rasters += cam_walk.hom_rasters;
		if (verify_walk)
			restore_hom();
		if (verify_walk && RenderDebug::Enabled())
		{
			//	3A-3d: instrumented replay of the hierarchical walk from the same
			//	starting HOM state, recording why each visual was not admitted; the
			//	HOM cache is put back before the legacy walk runs.
			R5HierExplain ex(Visuals, m_walk_child_begin, m_walk_children, cam_why, false, &HOM,
			                 Device.vCameraPosition);
			ex.run(m_camera_sector_frustums, m_walk_sector_root);
			++g_r5_why.explain_walks[0];
			g_r5_why.explain_mismatch[0] += ex.mismatch_vs(m_camera_walk_vis);
			restore_hom();
		}
		if (use_hier)
		{
			//	Every visual the recursion pruned (sector unreached, frustum,
			//	HOM, LOD gate) is a named disposition for the residual check
			//	below: the loop only accounts for what it is handed.
			culled += u32(Visuals.size()) - u32(m_camera_walk_vis.size());
		}
		if (RenderDebug::Enabled())
			t_walk_ticks += CPU::QPC() - hier_t0;
	}

	const u32 loop_n = use_hier ? u32(m_camera_walk_vis.size()) : u32(Visuals.size());
	for (u32 loop_i = 0; loop_i < loop_n; ++loop_i)
	{
		const u32 vi = use_hier ? m_camera_walk_vis[loop_i] : loop_i;
		dxRender_Visual* V = Visuals[vi];
		ScopedStepTick step_tick(&t_walk_ticks);
		//	An MT_HIERRARHY parent stands in for children that are separate
		//	top-level entries in this list (level hierarchy children are
		//	OGF_CHILDREN_L links resolved through Render->getVisual, see
		//	FHierrarhyVisual), so drawing the parent would draw the same geometry
		//	twice. The skip is free: the children draw instead, at full detail.
		//	The MT_LOD parent's own billboard-vs-children choice is handled
		//	further down, after the frustum and HOM tests, where R4's
		//	selection logic runs; the CHILD half of that same choice is the
		//	block just below, ahead of those tests, so a gated-out child never
		//	pays for them.
		if (!V)
		{
			++nulls;
			continue;
		}
		//	Flora-specific census (RenderDebug::Enabled()-gated report below): considered
		//	is every non-null MT_TREE_ST/MT_TREE_PM entry reaching this point;
		//	the rejection buckets below partition it exactly, so a future
		//	capture can name which gate is actually dropping flora instead of
		//	inferring it from the generic (type-blind) counters above. Cheap
		//	unconditional increments, same convention as near_cull/near_occ
		//	just below - only the PRINT is RenderDebug::Enabled()-gated/throttled.
		const bool is_flora = (MT_TREE_ST == V->Type || MT_TREE_PM == V->Type);
		if (is_flora)
			++flora_considered;
		//	The other half of MT_LOD, gating a CHILD rather than the parent
		//	below. R4 (r__dsgraph_build.cpp) only recurses into an MT_LOD's
		//	children when `ssa > r_ssaLOD_B`; R5's children are separate
		//	top-level Visuals[] entries with no link back to the parent that
		//	is supposed to gate them, and nothing enforced that gate here - a
		//	far LOD's children drew unconditionally alongside its billboard,
		//	the actual gap behind the "flat walk selects the same visuals"
		//	filing. m_lod_owner (rebuilt once per level above) supplies the
		//	missing link in O(1). Scoped to this walk only: render_scene_smap
		//	and render_rain_smap already leave every LOD child unconditional,
		//	which is correct - it is R4's `|| i_mask[fl_shmap]` half of the
		//	same test, a shadow caster must not vanish with its billboard.
		//	Bounds-checked, not indexed blind: the table is sized to Visuals[]
		//	as it stood when the level's rebuild ran, and this dereferences
		//	whatever it finds. A table that outlived its Visuals[] would read
		//	past the end or hand back an FLOD* level_Unload already freed, and
		//	both failures land here rather than where the staleness began.
		if (FLOD* owner = (!use_hier && vi < m_lod_owner.size()) ? m_lod_owner[vi] : nullptr)
		{
			//	Fix (RevSectorPost re-triage): walk the FULL enclosing-LOD
			//	chain, not just the immediate owner - R4's
			//	add_Static/add_leaf_Static recursion only reaches a nested
			//	LOD's children when EVERY enclosing LOD independently passed
			//	its OWN ssa>r_ssaLOD_B test, conjunctive across the whole
			//	chain, not per-level-independent. m_lod_parent_of (r5.h) links
			//	a nested LOD to ITS OWN owner; the overwhelmingly common non-
			//	nested case is one map lookup that misses and the loop ends
			//	immediately, same cost the old single-owner test paid.
			bool ancestor_gated = false;
			float gate_dsq = 0.f;
			for (FLOD* cur = owner; cur;)
			{
				gate_dsq = Device.vCameraPosition.distance_to_sqr(cur->vis.sphere.P);
				const float cssa = (cur->vis.sphere.R * cur->vis.sphere.R / (gate_dsq + EPS)) * cur->lod_factor;
				if (cssa <= r_ssaLOD_B)
				{
					ancestor_gated = true;
					break;
				}
				auto it = m_lod_parent_of.find(cur);
				cur = (it != m_lod_parent_of.end()) ? it->second : nullptr;
			}
			if (ancestor_gated)
			{
				++skip_lod_child;
				if (is_flora)
					++flora_rej_lod_child;
				continue;
			}
		}
		//	Nearest-rejected tracking. A distant object being dropped is expected;
		//	a CLOSE one being dropped is the bug, and a bare count cannot tell the
		//	two apart. A barbed-wire fence six metres away is missing on R5 and
		//	present on R4, and it appears in no rejection list - so record, per
		//	disposition, the closest thing that disposition threw away.
		const float dsq = Device.vCameraPosition.distance_to_sqr(V->vis.sphere.P);
		if (MT_HIERRARHY == V->Type)
		{
			++skip_hier;
			if (dsq < near_hier) { near_hier = dsq; near_hier_v = V; }
			continue;
		}

		//	Sector-graph admission, R4's real static-geometry gate -
		//	r__dsgraph_render.cpp's r_dsgraph_capture_static (which sector
		//	roots even get visited) composed with r__dsgraph_build.cpp's
		//	add_Static testSAABB (what part of a visited root's tree survives)
		//	- replacing the single ViewBase.testSphere_dirty sphere test that
		//	used to sit here. `owner` resolves the STRUCTURAL sector this
		//	Visuals[] entry sits under (m_sector_owner, built once per level
		//	above); a null owner means R4's add_Static would never have been
		//	called on this visual AT ALL - it is not reachable from any
		//	sector's root subtree, so no sector's r_dsgraph_capture_static pass
		//	would ever recurse into it, sector-graph-reached or not.
		CSector_R5* owner = (!use_hier && vi < m_sector_owner.size()) ? m_sector_owner[vi] : nullptr;
		if (!use_hier && !owner)
		{
			++no_sector;
			if (is_flora)
				++flora_rej_no_sector;
			if (dsq < near_nosector) { near_nosector = dsq; near_nosector_v = V; }
			continue;
		}

		//	Is_sector_visible: the owning sector must itself be one this
		//	frame's camera-seeded portal walk actually reached -
		//	m_camera_sector_frustums only holds entries for sectors
		//	TraverseSectors visited (r5_sectors.cpp's visit callback fires
		//	exactly once per reached sector), so a miss here is R4's
		//	is_sector_visible() returning false.
		const xr_vector<CFrustum>* reached = use_hier ? nullptr : m_camera_sector_frustums.frustums_of(owner);
		if (!use_hier && !reached)
		{
			++sector_unreached;
			if (is_flora)
				++flora_rej_unreached;
			if (dsq < near_unreached) { near_unreached = dsq; near_unreached_v = V; }
			continue;
		}

		//	TestSAABB against every clipped frustum the owning sector was
		//	entered through this frame - r__dsgraph_render.cpp's
		//	frustums.size()==1 vs >1 split collapses into one loop here: a
		//	single accumulated frustum already covers the size-1 case, and R4's
		//	own multi-frustum path (add_Static_MultiFrustum) still tests the
		//	SAME box against EVERY frustum in the list - only its mask-
		//	propagation is a hierarchy optimisation this per-leaf flat test has
		//	no parent node to propagate through. ANY match admits, matching
		//	add_Static_MultiFrustum's anyVisible union semantics.
		bool sector_admitted = use_hier; // the recursion already applied the frustum tests
		if (!use_hier)
			for (const CFrustum& fr : *reached)
			{
				u32 mask = fr.getMask();
				if (fcvNone != fr.testSAABB(V->vis.sphere.P, V->vis.sphere.R, V->vis.box.data(), mask))
				{
					sector_admitted = true;
					break;
				}
			}
		if (!sector_admitted)
		{
			++culled;
			if (is_flora)
				++flora_rej_frustum;
			if (dsq < near_cull) { near_cull = dsq; near_cull_v = V; }
			continue;
		}

		//	Occlusion. The frustum test keeps everything the camera points at
		//	whether or not a wall stands in front of it, which is why an open
		//	view cost the same as one facing a building. HOM answers that from
		//	the level's own occluder geometry, and caches its verdict in
		//	vis_data so a repeat query in the same frame is free.
		//	hom_tests/hom_rasters: `V->vis` is public (vis_data is a plain
		//	struct - vis_common.h), so the SAME hom_frame check
		//	CHOM::visible(vis_data&) makes internally can be peeked at here
		//	without touching shared HOM code, to prove the existing static-path
		//	cache actually skips most calls (rasters << tests) on the '* VK
		//	scene sectors' census line below.
		if (!use_hier)
		{
			++hom_tests;
			if (Device.dwFrame >= V->vis.hom_frame)
				++hom_rasters;
		}
		if (!use_hier && !HOM.visible(V->vis))
		{
			++occluded;
			if (is_flora)
				++flora_rej_occluded;
			if (dsq < near_occ) { near_occ = dsq; near_occ_v = V; }
			continue;
		}
		//	Walk done (hierarchy/LOD-child gate, sector owner+reach, frustum
		//	testSAABB, HOM occlusion), admission resolve starts here - Split
		//	boundary, see the guard's own comment above the loop.
		step_tick.Switch(&t_admit_ticks);
		if (verify_walk)
			m_camera_walk_vis_legacy.push_back(vi);

		//	MT_LOD substitution, R4's case (r__dsgraph_build.cpp). R4 weights
		//	the parent's screen-space area by lod_factor (the fraction of the
		//	bounding sphere the billboard's box really covers, computed in
		//	FLOD::Load) and:
		//	  - below r_ssaLOD_A the object is replaced by a camera-facing
		//	    billboard (mapLOD), unless it is below the SSA discard outright;
		//	  - above r_ssaLOD_B the children are added instead, full detail;
		//	  - between the two BOTH draw - that is the crossfade band, and it
		//	    is deliberate; do not collapse it to an either/or.
		//	R5's children are separate top-level entries in this list, so the
		//	children half of the selection happens on their own iteration - but
		//	NOT for free: that iteration has no idea it belongs to an MT_LOD
		//	unless told, so the m_lod_owner gate near the top of this loop is
		//	what actually applies `ssa > r_ssaLOD_B` to it. (A previous version
		//	of this comment claimed the band "falls out of the walk naturally" -
		//	it does not; nothing was gating the children, and they drew at any
		//	distance. Left as a record that a self-assessment here is a claim,
		//	not proof - it wasn't checked against a caller.) All this arm has
		//	to do is the billboard half, and never draw the parent itself (R4
		//	never draws the parent through the normal path either).
		if (MT_LOD == V->Type)
		{
			FLOD* pV = static_cast<FLOD*>(V);
			const float ssa = (pV->vis.sphere.R * pV->vis.sphere.R / (dsq + EPS)) * pV->lod_factor;

			if (ssa < r_ssaLOD_A)
			{
				//	R4 returns here outright: below the discard the billboard
				//	is not worth a draw. Counted as `too small` because it IS
				//	the same threshold the main arm counts, applied to the
				//	LOD-scaled value - one disposition, one counter.
				if (ssa < r_ssaDISCARD)
				{
					++tiny;
					continue;
				}
				//	The billboard element is E[SE_R1_LMODELS]: R4's deferred
				//	impostor pass is r_dsgraph_render_lods(true, true) and
				//	_setup_zb = true selects SE_R1_LMODELS - the G-buffer
				//	element; SE_R1_NORMAL_LQ is the R1 blended arm, not this
				//	one. A shader without the element
				//	cannot billboard - counted as the same fault as a missing
				//	selected element, and named once per shader.
				if (!pV->shader)
				{
					++skipped;
					++m_skip_no_shader;
					continue;
				}
				ShaderElement* E = pV->shader->E[SE_R1_LMODELS]._get();
				if (!E)
				{
					++skipped;
					++m_skip_no_element;
					//	A Shader carries no name at draw time - the level loader
					//	holds those strings (n_sh / n_tlist) and already reports
					//	shaders missing an element by name at load. Deduped on the
					//	shader pointer so a whole level of the same impostor
					//	reports once; cross-reference the loader's line for which.
					const u64 key = u64(size_t(pV->shader._get()));
					if (RenderDebug::Enabled() && seen_lod.size() < 24 && seen_lod.insert(key).second)
						VkLog(ELogCategory::Gap, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK lod: a shader has no LMODELS element at %.0fm - its "
						    "billboard cannot draw (see the level-load shader report "
						    "for the name)", _sqrt(dsq));
					continue;
				}
				++lods;
				m_lods.push_back({pV, E, ssa});
				continue;
			}
			//	Close: R4 recurses into the children, which in this walk are
			//	their own top-level entries and carry the draw themselves. The
			//	parent only has to stay out of the base pass.
			++skip_lod;
			if (dsq < near_lod) { near_lod = dsq; near_lod_v = V; }
			continue;
		}

		//	The constant-ring budget check used to sit HERE and is now at draw
		//	time (see the draw phase below). It cannot stay in the walk: the
		//	walk no longer draws, so ConstantRingVK.cursor does not move while
		//	it runs, and a test against a value that is constant for the whole
		//	loop either starves nothing or starves the entire scene.
		if (!V->shader)
		{
			++skipped;
			++m_skip_no_shader;
			if (is_flora)
				++flora_rej_no_shader;
			continue;
		}

		//	Distance decides which element this visual owns; the walk asked for
		//	the high-detail one unconditionally and dropped everything else.
		const float distSQ = Device.vCameraPosition.distance_to_sqr(V->vis.sphere.P) + EPS;
		//	Screen-space area, R4's CalcSSA (r__dsgraph_build.cpp) - same
		//	distSQ, same R*R/distSQ. Reused below both for the SSA-discard fade
		//	test and, on every FlatDraw this visual produces, as the calcLOD
		//	input the draw phase feeds to CRender::set_LOD + Visual::Render
		//	(r__dsgraph_render.cpp's item.ssa).
		const float ssa = V->vis.sphere.R * V->vis.sphere.R / distSQ;

		//	Screen-area discard, the test R4 applies to everything it inserts
		//	(r__dsgraph_build.cpp). Frustum rejection keeps whatever is in
		//	front of the camera, however small: on an open view that is
		//	thousands of visuals each paying a full element switch, descriptor
		//	push and draw to cover a handful of pixels. r_ssaDISCARD was
		//	already being computed every frame in Calculate() with nothing
		//	reading it.
		//
		//	Emissive visuals are exempt for the same reason R4 exempts them: a
		//	distant lamp or anomaly glow is a few pixels but is meant to be
		//	seen at range, and dropping it makes lights blink out as you back
		//	away. R4 reads that flag off the dynamic element, E[4].
		//
		//	Between r_ssaDISCARD and fade_k times it, a visual survives on a
		//	coin weighted by how far above the threshold it sits, so geometry
		//	thins out with distance instead of a whole ring of it appearing at
		//	one step. The coin is a hash of the visual's world position, which
		//	is what keeps the decision stable frame to frame - a per-frame
		//	random would make the same object flicker in and out.
		const ShaderElement* sh_d = V->shader->E[4]._get();
		const bool exempt = V->flags.test(IRenderVisualFlags::eIgnoreOptimization) ||
			(sh_d && sh_d->flags.bEmissive);
		if (!exempt)
		{
			//	Ssa computed above, shared with the calcLOD use further down.
			const float fade_start = r_ssaDISCARD * ps_r__ssaDISCARD_fade_k;
			bool reject = ssa < r_ssaDISCARD;
			if (!reject && ssa < fade_start)
			{
				const float survival = (ssa - r_ssaDISCARD) / (fade_start - r_ssaDISCARD);
				const float val = GetFvectorHash(V->vis.sphere.P) * (1.f / 4294967296.f);
				reject = val > _powf(survival, ps_r__ssaDISCARD_exp);
			}
			if (reject)
			{
				++tiny;
				if (is_flora)
					++flora_rej_ssa;
				//	Names what the screen-area discard actually removed. A count
				//	alone cannot answer "is my missing fence in here", and that
				//	question has been guessed at instead of measured. Texture
				//	names identify content where visual names are empty; deduped
				//	and capped so a dense frame cannot flood the log.
				if (V->shader)
				{
					const ShaderElement* se = V->shader->E[0]._get();
					SPass* P = (se && !se->passes.empty()) ? se->passes[0]._get() : nullptr;
					CTexture* t0 = (P && P->T._get() && !P->T->empty()) ? (*P->T)[0].second._get() : nullptr;
					const u64 key = u64(size_t(t0)) ^ (u64(V->Type) << 56);
					if (RenderDebug::Enabled() && seen_tiny.size() < 24 && seen_tiny.insert(key).second)
						VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssa-drop: type %u dist %.0f ssa %.5f (limit %.5f) tex '%s'",
						    u32(V->Type), _sqrt(distSQ), ssa, r_ssaDISCARD,
						    t0 ? t0->cName.c_str() : "?");
				}
				continue;
			}
		}
		ShaderElement* E = rimp_select_sh_static(V, distSQ);
		if (!E)
		{
			++skipped;
			++m_skip_no_element;
			if (is_flora)
				++flora_rej_no_element;
			continue;
		}
		//	3DSS (3D Shader Scopes) routing, static-walk counterpart of
		//	add_Dynamic's own switch (this file) - see that site's header
		//	comment for the full R4 citation and why the routing itself is
		//	gated on scope_3D_fake_enabled here rather than left ungated the
		//	way R4's own switch is. R4's r_dsgraph_insert_static has NO
		//	iScopeLense handling at all - a whole-tree grep for that field
		//	across shared xrRender/ returns exactly one switch, inside
		//	r_dsgraph_insert_dynamic. Every deployed 3DSS lens shader lives on
		//	a weapon scope mesh, which R5 (like R4) only ever reaches through
		//	add_Dynamic - the static walk's own Visuals[] database holds level
		//	architecture, never HUD-attached weapon geometry (see the R5P_hud
		//	call site's own comment: "the HUD manager hands its visuals
		//	straight to the graph manager" bypassing the spatial database
		//	entirely). This arm is therefore inert on every corpus any corpus
		//	survey verified - but it costs one pointer-flag test per static
		//	visual and closes the gap outright for the case R4 itself does not
		//	defend against either (a scope-lens material authored onto static
		//	geometry by mistake), which is strictly better than R4's own silent
		//	fall-through. No `m_in_hud`/cam gate: the static walk has no such
		//	concept - every entry here is world geometry, never HUD - so xform
		//	is Fidentity and robj is nullptr, matching this walk's own
		//	m_forward/m_wmarks static pushes a few lines below.
		if (scope_3D_fake_enabled && E->flags.iScopeLense)
		{
			switch (E->flags.iScopeLense)
			{
			case 1:
				m_scope_back.push_back({V, E, Fidentity, nullptr, EPS, ssa, true});
				if (is_flora)
					++flora_routed;
				continue;
			case 2:
				m_scope_zwrite.push_back({V, E, Fidentity, nullptr, distSQ, ssa});
				if (is_flora)
					++flora_routed;
				continue;
			case 3:
				m_scope_reticle.push_back({V, E, Fidentity, nullptr, distSQ, ssa});
				if (is_flora)
					++flora_routed;
				continue;
			default:
				break;
			}
		}

		//	Distortion is a separate shader element, not a mode of the visible
		//	one. Shader.h assigns E[4] to distortion or self-illumination, and
		//	that element writes a screen-space offset biased around the neutral
		//	value. The element this walk selected writes COLOUR, so pushing it
		//	into the distort scope makes the composite read its red channel as
		//	a horizontal offset - which is what made weapon red-dot sights warp
		//	the scene behind them instead of drawing. distSQ threaded
		//	explicitly (not the struct's 0.f default) - this walk already
		//	computed it above for the SSA discard/element select above, the
		//	same value the water push (`m_water.push_back({V, E, distSQ})`, a
		//	few lines below) and the wallmark push (`m_wmarks.push_back({V, E,
		//	Fidentity, FALSE, distSQ})`, further down) use. Leaving it
		//	defaulted made render_scene_distort's phase-0 std::sort a no-op
		//	over the WHOLE static bucket - the majority of every frame's
		//	distort elements - defeating the sort added it to drive.
		if (V->shader && o.distortion_enabled)
		{
			ShaderElement* Ed = &*V->shader->E[4];
			if (Ed && Ed->flags.bDistort)
				m_distort.push_back({V, Ed, Fidentity, FALSE, nullptr, FALSE, distSQ});
		}

		//	Gated exactly as r__dsgraph_build gates it, and the gate is the point.
		//	R4's water branch pushes to its water list and returns ONLY when
		//	ssfx_water is on; with the module off the early return never fires and
		//	water falls through to the ordinary path, ending up in the sorted
		//	back-to-front list below like any other transparent surface.
		//
		//	R5 previously took this branch unconditionally, so with ssfx_water off
		//	every water surface was pulled out of the ordinary path and forward
		//	rendered through water.ps while DX11 drew the same surfaces the normal
		//	way. That is a divergence, not a configuration difference, and it is
		//	why VK water read pale and transparent against a correct DX11 frame.
		if (E->flags.isWater && (o.ssfx_water || ssfx_ice_on()))
		{
			++water_ssfx;
			if (is_flora)
				++flora_routed;
			m_water.push_back({V, E, distSQ});
			continue;
		}
		//	Water that declines the gate above goes to the FORWARD list,
		//	exactly as it does on R4. The shipped script (effects_water.s)
		//	compiles the visible element with sorting(2, false): iPriority = 2,
		//	so iPriority / 2 = 1 - R4's secondary priority bucket, drawn by
		//	render_forward() into the LDR buffer after the combine. Water's
		//	element does not carry bStrictB2F, but the priority half of the
		//	gate below catches it all the same; the forward pass then draws it
		//	alpha-blended into the swapchain after the composite, with the
		//	scene depth attached for occlusion. Water never reaches the
		//	deferred base pass: the priority gate below fires before the base-
		//	pass insertion.

		//	Priority is what decides deferred vs forward, and R4 says so in a
		//	comment: r4_R_render.cpp's render_forward() is "Main render -
		//	second order geometry (the one, that doesn't support deffering)"
		//	and it calls r_dsgraph_render_static(1) /
		//	r_dsgraph_render_dynamic(1) - the SECONDARY priority bucket.
		//	r__dsgraph_build derives it as `iPriority / 2` and files each pass
		//	under mapStaticPasses[priority][pass], so priority 0 goes to the
		//	G-buffer and priority 1 goes forward, after the tonemap.
		//	This is the whole reason water and the metal fences were invisible
		//	before the gate existed: their elements are single-output alpha-
		//	blended forward shaders - `water_regular` and the R1-era `vert` -
		//	and the walk drew them into the 4-target base pass, where slot 0 is
		//	rt_Position. Their one SV_Target write landed in packed position
		//	data and nothing reached rt_Color, so they contributed no albedo
		//	and the composite showed nothing.
		//	BStrictB2F is NOT the gate; it is a finer back-to-front sort
		//	applied within the forward set, which is why it read zero on every
		//	frame while geometry was still going missing.
		if (E->flags.iPriority / 2 != 0 || E->flags.bStrictB2F)
		{
			++b2f_forward;
			if (is_flora)
				++flora_routed;
			//	Cam is always FALSE here: cam-attached buckets exist only for
			//	eSA_CamAttached script attachments (CActor::RenderCamAttached),
			//	which are dynamic-only - the static walk never reaches them.
			m_forward.push_back({V, E, Fidentity, FALSE, FALSE, nullptr, ssa, 0, 0.f});
			continue;
		}

		//	Self-illumination. R4 files the visual into the Emissive lists when
		//	the SELECTED element is flagged (r__dsgraph_build.cpp) and renders
		//	the E[4] element into the light accumulator (DEFER_SELF_ILLUM),
		//	which adds the material's own colour on top of the lights. The
		//	selected element also keeps drawing normally, so this arm only
		//	collects - the render_scene_emissive pass draws the list. Same
		//	placement as R4: after the water and strict-B2F returns, before the
		//	wmark one, so a B2F emissive goes to the forward list only.
		if (E->flags.bEmissive)
		{
			ShaderElement* Ee = &*V->shader->E[4];
			if (Ee)
				m_emissive.push_back({V, Ee, Fidentity, FALSE, FALSE, nullptr, ssa});
		}

		//	Wallmarks. R4 files the visual into mapStaticSorted.Wmark and
		//	returns before the per-pass insertion (r__dsgraph_build.cpp), then
		//	draws them in a dedicated phase after the scene. This arm only
		//	collects; CRenderTarget::phase_wallmarks drains m_wmarks at R4's
		//	slot. The flag comes off the selected element, exactly as R4 reads
		//	it; and like
		//	R4, the strict-B2F test above outranks this one, so a wallmark
		//	element with bStrictB2F still goes to the forward list.
		if (E->flags.bWmark)
		{
			++wmarks;
			if (is_flora)
				++flora_routed;
			m_wmarks.push_back({V, E, Fidentity, FALSE, distSQ});
			continue;
		}
		//	R4 files each visual once per pass into the graph buckets
		//	(r__dsgraph_build.cpp) and renders every pass bucket
		//	(r__dsgraph_render.cpp), so an element with more than one pass -
		//	detail maps, second UV layers - draws once per pass. Null passes
		//	are skipped exactly as R4 skips them at build time: set_Element
		//	early-returns on a null pass and the Render after it would go out
		//	with the previous pass's state.
		//
		//	COLLECT ONLY - the draw happens after the walk, in state order.
		//	This is the same split R4 has: r__dsgraph_build.cpp files, and
		//	r__dsgraph_render.cpp sorts and draws. See the draw phase below.
		++admitted;
		u32 pass_issues = 0;
		//	Bucket indices computed once (ssa/R do not vary per pass) and
		//	applied per push_back below - see r5_ssa_bucket's own comment for
		//	why the census below prints these, and the print site's own
		//	comment for why the increment lives here rather than at
		//	`++admitted` above (one push_back per real Render() call, matching
		//	RCache.stat.r.s_static.add's own per-draw granularity).
		const u32 hist_ssa_b = r5_ssa_bucket(ssa, r_ssaDISCARD);
		const u32 hist_lod_b = u32(clampr(calcLOD(ssa, V->vis.sphere.R), 0.f, 0.9999f) * 4.f);
		const u16 depth_q = r5_flat_depth_q(distSQ);
		for (u32 iPass = 0; iPass < E->passes.size(); ++iPass)
		{
			SPass* P = E->passes[iPass]._get();
			if (P == nullptr)
				continue;
			m_flat_draws.push_back({E, V, P, u16(iPass), pass_issues == 0, ssa,
			                        r5_flat_pipe_key(P), depth_q,
			                        static_cast<const void*>(P->constants._get()),
			                        static_cast<const void*>(P->T._get())});
			if (!is_flora)
			{
				++static_ssa_hist[hist_ssa_b];
				++static_lod_hist[hist_lod_b];
			}
			++pass_issues;
		}
		if (pass_issues)
		{
			if (is_flora)
				++flora_admitted;
			//	Pass-count mix for the throttled report: the per-pass port
			//	only changes a frame when an element declares 2+ passes.
			if (E->passes.size() > 1)
			{
				++m_pass2_visuals;
				if (E->passes.size() > m_pass_max)
					m_pass_max = u32(E->passes.size());
			}
			else
				++m_pass1_visuals;
		}
		else
		{
			if (is_flora)
				++flora_rej_no_element;
			//	An element whose passes are ALL null: nothing to collect, so no
			//	entry carries this visual's accounting and the residual check
			//	below would open up by one. It used to fall out of the walk
			//	counted by nothing at all - same silent hole, now named. Same
			//	disposition as a missing element, because that is what it is.
			++skipped;
			++m_skip_no_element;
		}
	}

	if (verify_walk)
	{
		//	Both walks' admitted sets over the SAME frame: hierarchical
		//	(m_camera_walk_vis) vs the legacy flat loop that just drew
		//	(m_camera_walk_vis_legacy). Anything in one and not the other is a
		//	named, intended difference (shared-geometry sector ownership, HOM
		//	pruning at a node vs its leaves) or a bug - the log says which ids.
		u32 only_hier = 0, only_legacy = 0, sample_hier[8] = {}, sample_legacy[8] = {};
		r5_diff_sorted(m_camera_walk_vis, m_camera_walk_vis_legacy, only_hier, only_legacy, sample_hier,
		               sample_legacy, 8);
		r5_walk_verify_log("camera walk", 0, true, m_camera_walk_vis.size(), m_camera_walk_vis_legacy.size(),
		                   only_hier, only_legacy, sample_hier, sample_legacy, Visuals);
		//	cam_why is filled only when the replay above ran for this frame.
		if (RenderDebug::Enabled() && cam_why.why.size() == Visuals.size())
		{
			const R5LegacyCtx lc{Visuals, m_sector_owner, m_lod_owner, m_lod_parent_of, m_camera_sector_frustums, false,
			                     Device.vCameraPosition};
			r5_walk_why_report("camera walk", 0, true, m_camera_walk_vis, m_camera_walk_vis_legacy, cam_why, lc);
			if (0 == r__vk_walk_verify)
			{
				char flora[192];
				xr_sprintf(flora, sizeof(flora),
				           "flora last frame: considered %u rej_lod_child %u rej_frustum %u rej_occluded %u rej_ssa %u",
				           flora_considered, flora_rej_lod_child, flora_rej_frustum, flora_rej_occluded,
				           flora_rej_ssa);
				r5_walk_why_summary(true, flora);
			}
		}
	}

	//	The former single R5P_collect bucket, split. t_walk_ticks/t_admit_ticks
	//	are the ScopedStepTick guard's totals - together they cover the whole
	//	loop above (every `continue` and the natural fall-through both fire the
	//	guard's destructor), so this pair sums to what R5P_collect used to
	//	report, to within the loop's own per-iteration housekeeping (array
	//	deref, for-condition test) that runs outside the guard's lifetime -
	//	immeasurably small against a 7-8 ms bracket.
	if (RenderDebug::Enabled())
	{
		r5_phase_add(R5P_walk, t_walk_ticks);
		r5_phase_add(R5P_admit, t_admit_ticks);
	}
	g_r5_scenebegin_visuals += Visuals.size();
	g_r5_scenebegin_admitted += admitted;

	//	Draw phase: state-sorted ----------------------------------------- R4's
	//	dsgraph is a sort, not a bag. r__dsgraph_render.cpp's
	//	r_dsgraph_render_graph walks each pass bucket, sorts it
	//	(`std::sort(queue.begin(), queue.end())`, "Sort by generated sort key to
	//	replicate previous fixed map behaviour") on a key built from
	//	state/GS/HS/DS in the high word and VS/PS/constants/textures in the low
	//	one, then re-binds only the fields that differ from the previous packet
	//	- `if (packet.pVS != pVS) RCache.set_VS(...)` and so on down the list.
	//	Consecutive draws therefore share state by construction. R5 had no such
	//	stage: render_scene_flat drew in Visuals[] load order, so two adjacent
	//	draws almost never shared an element. The sort key here is the resolved
	//	SPass* rather than R4's 128-bit packing, because on this renderer that
	//	ONE pointer is the state. set_Element(E, iPass) binds P.state, P.vs,
	//	P.ps, P.gs/hs/ds/cs, P.constants and P.T out of E->passes[iPass] and
	//	reads nothing else (R_Backend_Runtime.h: CBackend::set_Element) - every
	//	field R4 keys on, from one dereference. Keying on the PASS, not on
	//	(element, pass), is what gives R4's grouping granularity:
	//	CResourceManager::_CreatePass (ResourceManager_Resources.cpp) returns
	//	an existing SPass for any proto that compares `equal`, so a pass shared
	//	by two materials IS one object and two elements naming it bind byte-
	//	identical state. Under the old key those draws sat in different runs
	//	and re-bound the same element contents; now one run spans them. Equal
	//	SPass* is sufficient for identical pipeline, descriptors and constant
	//	table; it is still not necessary (two distinct passes can compile to
	//	the same pipeline), so the grouping stays conservative, never wrong.
	//	Legality: this is the deferred base pass, depth-tested, and everything
	//	order-dependent has already left the list - forward and strict-B2F by
	//	priority, ssfx water, wallmarks, distortion and emissive into their own
	//	stashes. Those stashes are filled at COLLECT time, so they still hold
	//	walk order and the passes that drain them are unaffected. R4 reorders
	//	this exact same set for this exact same reason. Total order, visual
	//	pointer as the tiebreak: the pass alone leaves thousands of ties and
	//	std::sort would permute them differently from frame to frame, which
	//	makes captures unrepeatable. The visual makes it total: one element per
	//	visual per walk, so (pass, v) is unique. No stable_sort: its per-call
	//	temporary buffer is an allocation this path exists to avoid.
	//
	//	Key order is (pass, pipe_key, ctable_key, tex_key, p, depth_q, v).
	//	`pass` leads so every element's pass 0 draws before its pass 1: a
	//	2-pass shader (r2_terrain_z_prepass: depth write in pass 0, ZFUNC EQUAL
	//	in pass 1) must not have pass 1 land in an earlier pipe_key run than
	//	its own pass 0. Single-pass elements all sit in pass 0, so their
	//	clustering is unchanged.
	//	pipe_key (hash of the pass's VS/PS, then its SState), ctable_key
	//	(p->constants) and tex_key (p->T) are all pure functions of p, copied
	//	into the entry at collect time, so p-runs stay contiguous within a pass
	//	group - the run boundary in the draw loop is still `d.p != cur_P` -
	//	while passes that share shaders/state cluster, then passes sharing a
	//	constant table,
	//	then passes sharing a texture list. That is what lets set_Constants
	//	(`ctable == C`) and set_Textures (`T == _T`) early-out across run
	//	boundaries and lets the apply_lmaterial tracker below skip runs. All
	//	three are stable for a given frame's pass set (addresses of live
	//	resources), so equal inputs sort equal; the (pass, v) pair still
	//	makes the order total. depth_q orders front-to-back
	//	ONLY inside one p-run, i.e. among draws that bind identical state, so
	//	it can never add a state change. Eligibility (see Legality above): the
	//	list is the opaque deferred base pass; priority>=2 and strict-B2F go to
	//	m_forward, water/wmark/distort/scope/emissive to their own stashes.
	//	Within a p-run the old order was the visual's heap address, i.e.
	//	already arbitrary, so no draw order that mattered is lost. Every key
	//	is an integer computed at append time: a strict weak order by
	//	construction, no NaN reaches the comparator, no allocation.
	const u64 t_sort0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	std::sort(m_flat_draws.begin(), m_flat_draws.end(),
	          [](const FlatDraw& a, const FlatDraw& b)
	          {
		          if (a.pass != b.pass)
			          return a.pass < b.pass;
		          if (a.pipe_key != b.pipe_key)
			          return a.pipe_key < b.pipe_key;
		          if (a.ctable_key != b.ctable_key)
			          return std::less<const void*>()(a.ctable_key, b.ctable_key);
		          if (a.tex_key != b.tex_key)
			          return std::less<const void*>()(a.tex_key, b.tex_key);
		          if (a.p != b.p)
			          return a.p < b.p;
		          if (a.depth_q != b.depth_q)
			          return a.depth_q < b.depth_q;
		          return a.v < b.v;
	          });
	//	The sort is the newest thing in this function and the only entry on the
	//	census that did not exist before the state-grouping change, so it carries
	//	its own number: an O(n log n) over ~14k entries has to be shown to be
	//	paying for the runs it buys rather than assumed to.
	if (RenderDebug::Enabled())
		r5_phase_add(R5P_sort, CPU::QPC() - t_sort0);

	const u64 t_draw0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	SPass* cur_P = nullptr;
	//	Fresh per loop: first run always applies. See apply_lmaterial_tracked.
	LmatTrack lmat_track;
	//	W5-D4: the main G-buffer draw loop is one pass for the MDI probe (site 0).
	R5MdiRun probe_mdi(s_mdi_probe.site[0], false);
	for (const FlatDraw& d : m_flat_draws)
	{
		//	Constant-ring budget, moved here from the walk. It has to be at
		//	draw time: the cursor only advances when something draws, so the
		//	same test inside the collect loop reads one value for the whole
		//	frame and degenerates into all-or-nothing.
		//
		//	FLAGGED, because the dropped SET changes shape: it used to be an
		//	arbitrary tail of Visuals[] load order, and it is now the tail of
		//	the sort - the last materials by SPass address. Same count of
		//	draws survives, but a starved frame now loses whole materials
		//	rather than a spatially random scatter. That is the trade the sort
		//	buys and it is the more visible failure of the two; the ring's own
		//	self-sizing (budget_drops) is what is meant to stop it happening.
		//	One further consequence of moving the test: a frame that entered
		//	this walk with the ring already past budget used to starve every
		//	visual before it could reach the water/forward/wmark/emissive
		//	stashes, and now fills them normally. Those passes carry their own
		//	budget checks, and a scene that starved from the first visual was
		//	blank either way.
		if (ConstantRingVK.cursor >= budget)
		{
			//	Raw threshold + break cursor. `budget` here is the ABSOLUTE one
			//	of the five - see render_scene_smap's budget-shape note for why
			//	the other four are relative to their walk's start cursor
			//	instead, and why this port passes both forms raw rather than
			//	force one shared "bytes granted" meaning onto them.
			ConstantRingVK.NoteBudgetDrop("scene flat", budget, ConstantRingVK.cursor);
			if (d.first)
			{
				++starved;
				if (d.v->Type == MT_TREE_ST || d.v->Type == MT_TREE_PM)
					++flora_rej_starved;
			}
			continue;
		}

		//	Descriptor/state-churn (bind+lmat+cull, charged PER RUN below, only
		//	when d.p!=cur_P) vs real submission (lod+ submit, charged PER DRAW)
		//	- see 'VK draw split:' (CRender:: Render's own census block) for
		//	what this answers. One ScopedStepTick per iteration, started on the
		//	lod bucket (so the `if (d.p != cur_P)` branch test itself, on a
		//	same-run iteration, is folded into lod as negligible overhead - the
		//	same kind of fold render_scene_flat's own walk/admit split already
		//	accepts for its loop's iteration housekeeping); Switch()ed through
		//	bind/lmat/cull on a run change, back to lod, then to submit right
		//	before Render(). ring0 spans the whole iteration so a run-starting
		//	draw's ring bytes include its state ring writes and a mid-run
		//	draw's include only its own object constants - deliberately NOT
		//	split further, 'ring bytes' is a single total.
		//	W5-D4: counted here, past the budget `continue` above, so only draws
		//	that are really submitted are keyed.
		if (RenderDebug::Enabled())
			probe_mdi.note(d.v, d.p);
		const VkDeviceSize draw_ring0 = RenderDebug::Enabled() ? ConstantRingVK.cursor : 0;
		ScopedStepTick draw_step(&g_draw_split_lod_ticks);
		//	The hoist. Everything below this branch is per-DRAW and stays per
		//	draw; only the element bind is per run.
		if (d.p != cur_P)
		{
			cur_P = d.p;
			draw_step.Switch(&g_draw_split_bind_ticks);
			if (RenderDebug::Enabled())
				r5_report_scope_mismatch(d.p->ps._get(), r5_staged_color_count());
			if (RenderDebug::Enabled())
				prof.Start();
			RCache.set_Element(d.e, d.pass);
			if (RenderDebug::Enabled())
				t_element += prof.GetElapsed_ms_f();
			//	R4's dsgraph applies the light-material after every element or
			//	texture change (r__dsgraph_render.cpp: the set_Textures arm
			//	calls apply_lmaterial right after) - a file R5 never runs
			//	('deliberately not a dsgraph'). Without it every static packed
			//	whatever L_material the LAST dynamic or detail draw left in
			//	RCache.hemi; draw order is camera-keyed, which was exactly the
			//	'materials change with view angle' report. Per RUN, not per
			//	draw, for R4's own reason: what invalidates it is set_Element
			//	re-running the constant handlers over the by-name value, and
			//	inside a run set_Element does not run. Visual::Render only
			//	pushes constants and geometry (Fvisual::Render,
			//	FTreeVisual::Render) - it never rebinds textures or a table.
			//	Elided when the run keeps the previous run's constant table
			//	and resolves to the same (L_material.w, hot, glow): the bytes
			//	apply_lmaterial would write are already in that table's
			//	persistent shadow. d.p->constants is the table set_Element
			//	just bound (set_Constants(P.constants)).
			draw_step.Switch(&g_draw_split_lmat_ticks);
			apply_lmaterial_tracked(static_cast<const void*>(d.p->constants._get()), lmat_track);
			//	Front-face convention: R5 pairs a negative viewport height with
			//	FRONT_FACE_CLOCKWISE. If that convention were ever inverted,
			//	every world triangle would be back-facing and the scene would
			//	be black with a perfectly healthy draw count - noted here
			//	since nothing else in this loop re-checks it. Per run, like
			//	the element: set_Element is what puts the blender's cull mode
			//	back.
			draw_step.Switch(&g_draw_split_cull_ticks);
			if (RenderDebug::Enabled())
				++g_draw_split_runs;
			draw_step.Switch(&g_draw_split_lod_ticks);
		}
		if (RenderDebug::Enabled())
			prof.Start();
		{
			const float LOD = calcLOD(d.ssa, d.v->vis.sphere.R);
			set_LOD(LOD);
			draw_step.Switch(&g_draw_split_submit_ticks);
			//	Static-sorted admitted draw, stamped immediately before the
			//	actual Render() call below - not at collect/ admission time,
			//	where this entry could still be dropped by the ring budget
			//	check further up this loop. d.p is the EXACT resolved pass this
			//	draw is about to bind (FlatDraw's own header comment) and d.ssa
			//	is the same screen-space-area value that just fed calcLOD above
			//	- no recompute.
			r5_vk_demand_touch_pass(d.p, d.ssa, r5_vk_demand_flags_for(d.v, d.e), EVkDemandPath::Static);
			d.v->Render(LOD);
		}
		if (RenderDebug::Enabled())
			t_render += prof.GetElapsed_ms_f();
		++pass_draws;
		if (RenderDebug::Enabled())
		{
			++g_draw_split_draws;
			g_draw_split_ring_bytes += u64(ConstantRingVK.cursor) - u64(draw_ring0);
		}

		//	Per-VISUAL accounting rides the visual's first non-null pass, so it
		//	fires exactly once however the sort scattered the rest. No
		//	set_xform_world / apply_object here on purpose: this list is static
		//	geometry, already in world space, and R4 skips both for it too -
		//	r_dsgraph_render_graph guards them with `if (!static_geometry)`.
		if (d.first)
		{
			++drawn;
			if (d.v->Type < 16)
				++by_type[d.v->Type];
			if (d.v->Type == MT_TREE_ST || d.v->Type == MT_TREE_PM)
				++flora_drawn;
			//	Tree ambient diagnostic (black-tree investigation). READ-ONLY:
			//	R_constant_table::get() is a plain search, not a mutation, so
			//	this cannot perturb the draw that just happened - unlike
			//	RCache.get_ConstantDirect, which hands out a writable ring
			//	pointer and would flip the block into producer/direct mode
			//	(vkConstantBuffer.h's AccessDirect contract) for a probe that
			//	never intends to write. That is why this reports PRESENCE and
			//	STAGE only, never the uploaded bytes: a safe by-value reader
			//	over vk_block_record/VK_ConstantBufferShadow would have to
			//	live in r_constants.h/xrRenderVK, neither of which this file
			//	owns.
			//	FTreeVisual::Render (FTreeVisual.cpp, shared) uploads its
			//	ambient entirely from baked OGF c_scale/c_bias/c_sun by name,
			//	NOT from RCache.hemi/L_material - deffer_tree_bump.vs computes
			//	`hemi = I.Nh.w * c_scale.w + c_bias.w` and (no lightmap texture
			//	on a tree material, so uber_deffer's `lmap` bool is FALSE and
			//	the compiled pair is deffer_tree/deffer_base, never the _lmh
			//	variant) `suno = I.Nh.w * c_sun.x + c_sun.y` under
			//	USE_R2_STATIC_SUN, entirely independent of this loop's own
			//	sticky o_hemi/o_sun. Logged anyway, once per window, so a
			//	capture can rule the sticky value in or out with evidence
			//	instead of by re-reading this comment.
			//	Lead retired (2026-08-31 L_material.x/y null-arm audit): the VK
			//	sticky pair this block logs (0.06/0.75, r5.h's own default
			//	member init) vs R4's 0/0 (r4.h has NO default init and
			//	apply_object(0) is a bare early-return - never a zeroing arm)
			//	is a real R4/R5 divergence, but grepping the FULL mounted r3
			//	shader corpus (every winning file per C:/GAMMA/vfs.txt) for
			//	L_material.x/.y/.r/.g finds no reader anywhere in
			//	deffer_tree_*.vs/.ps, hmodel.h, or gbuffer_stage.h. Readers
			//	do exist elsewhere but none are on the tree/deferred path:
			//	common_functions.h's calc_model_lq_lighting (.x and .y) is
			//	called from forward LQ model shaders model_def_lq.vs/
			//	model_env_lq.vs and from scope/lens/rain overlays
			//	(scope_custom_lens.h, models_reflex_lens.ps,
			//	models_scope_reticle(_precise).ps, effects_rain(_splash).ps);
			//	scope_3dss_common.h reads L_material.g directly; and the
			//	winning deffer_model_{flat,bump,hud_flat,hud_bump}.vs read
			//	L_material.y into O.tcdh.w, but only under
			//	`USE_R2_STATIC_SUN && !USE_LM_HEMI` - USE_R2_STATIC_SUN is
			//	not defined in this build, so that read is dead code here.
			//	None of these touch deffer_tree_*/hmodel.h. Confirms this
			//	comment block's own claim below: nothing a tree draws
			//	through ever reads o_hemi/o_sun. Do not re-chase this pair
			//	for black trees without a new mounted-corpus grep turning up
			//	an actual tree/hmodel reader.
			if (RenderDebug::Enabled() && (d.v->Type == MT_TREE_ST || d.v->Type == MT_TREE_PM) && d.p && d.p->constants)
			{
				static u32 s_tree_const_next = 0;
				if (r5_throttled(s_tree_const_next, 5000))
				{
					R_constant_table& ct = *d.p->constants;
					const LPCSTR names[] = {"m_xform", "m_xform_v", "consts", "wave",
					                         "wind", "c_scale", "c_bias", "c_sun"};
					char present[256] = {};
					u32 pn = 0;
					for (LPCSTR nm : names)
					{
						const R_constant* C = ct.get(nm);
						LPCSTR stage = !C ? "ABSENT" :
						    ((C->destination & RC_dest_vertex) && (C->destination & RC_dest_pixel)) ? "vs+ps" :
						    (C->destination & RC_dest_vertex) ? "vs" :
						    (C->destination & RC_dest_pixel) ? "ps" : "neither";
						//	-1 on truncation must not wrap the unsigned offset.
						const int n = xr_sprintf(present + pn, sizeof(present) - pn, "%s:%s ", nm, stage);
						if (n > 0 && u32(n) < sizeof(present) - pn)
							pn += u32(n);
					}
					VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
					    "VK tree ambient: type %u pass %p sticky o_hemi=%.4f o_sun=%.4f | reflected stages - %s",
					    d.v->Type, (void*)d.p, o_hemi, o_sun, present);
				}
			}
		}
	}

	if (RenderDebug::Enabled())
		r5_phase_add(R5P_draw, CPU::QPC() - t_draw0);
	//	W5-D4: the key sort (key frames only) is charged after the R5P_draw
	//	bracket closes, not into it.
	probe_mdi.finish();

	//	Where the frame actually goes. walk_total minus (element + render) is
	//	everything else in the loop: the frustum test, the type checks and the
	//	iteration itself over ~29k visuals.
	m_prof_element += t_element;
	m_prof_render += t_render;
	if (RenderDebug::Enabled())
		m_prof_walk += walk.GetElapsed_ms_f();
	//	Pass_draws, not drawn: the per-draw figure must divide by the number of
	//	set_Element/Render pairs, and drawn is one per visual.
	m_prof_draws += pass_draws;
	for (u32 t = 0; t < 16; ++t)
		m_prof_type[t] += by_type[t];
	//	Wall-clock window, not frame count: a frame gate ties the window to
	//	the framerate, so at 1500 fps on a menu it reports every quarter
	//	second and in a heavy scene once a minute. Ten seconds matches the
	//	scene report's own tick, so the two windows align and a short
	//	session still prints.
	++m_prof_frames;

	//	Fault counters, so NOT gated on -dxdebug and not folded into the census
	//	block below: a visual whose selected element - the low-detail arm,
	//	terrain's far one, or an MT_LOD parent's billboard element - did not
	//	build is geometry that silently does not draw. Own throttle, and it only
	//	speaks when there is something to say, so in a healthy frame it is one
	//	compare.
	{
		static u32 s_skip_next = 0;
		if ((m_skip_no_shader || m_skip_no_element) && r5_throttled(s_skip_next, 10000))
		{
			VkLog(ELogCategory::Gap, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK scene: skipped totals - no shader %u, selected element missing %u "
			    "(both are faults)",
			    m_skip_no_shader, m_skip_no_element);
			m_skip_no_shader = m_skip_no_element = 0;
		}
	}

	static u32 s_prof_next = 0;
	if (RenderDebug::Enabled() && r5_throttled(s_prof_next, 10000))
	{
		const float f = float(m_prof_frames);
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK scene: %u frames avg - walk %.2f ms (set_Element %.2f, Render %.2f, "
		    "other %.2f), %u draws/frame, %.1f us per draw",
		    m_prof_frames, m_prof_walk / f, m_prof_element / f, m_prof_render / f,
		    (m_prof_walk - m_prof_element - m_prof_render) / f,
		    u32(float(m_prof_draws) / f),
		    m_prof_draws ? (m_prof_element + m_prof_render) * 1000.f / float(m_prof_draws) : 0.f);
		//	MT_LOD omitted here for the same reason as the per-frame line above:
		//	the LOD arm `continue`s before m_prof_type is touched, so the slot can
		//	only ever read zero. `lod billboards` carries the real count.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK scene: %u frames avg by type - static %u, progressive %u, tree_st %u, "
		    "tree_pm %u, skeleton(anim %u rigid %u) (per frame)",
		    m_prof_frames,
		    u32(float(m_prof_type[MT_NORMAL]) / f), u32(float(m_prof_type[MT_PROGRESSIVE]) / f),
		    u32(float(m_prof_type[MT_TREE_ST]) / f), u32(float(m_prof_type[MT_TREE_PM]) / f),
		    u32(float(m_prof_type[MT_SKELETON_ANIM]) / f), u32(float(m_prof_type[MT_SKELETON_RIGID]) / f));
		m_prof_element = m_prof_render = m_prof_walk = 0.f;
		m_prof_frames = m_prof_draws = 0;
		ZeroMemory(m_prof_type, sizeof(m_prof_type));

	}

	//	Fed unconditionally (not gated on -dxdebug/RenderDebug::Enabled() like the reports
	//	below): the aggregate printed from render_scene_particles_gbuffer (last
	//	of the three per-frame HOM walks) needs every frame's real
	//	issued/resolved/rejected counts, not just the sampled ones a debug
	//	build happens to log.
	r5_hom_census_add(hom_tests, hom_rasters, occluded);

	//	Wall-clock throttled, NOT a first-N-frames gate. The gate this replaces
	//	fired only on frames 1 to 3, which are loading frames, so it never once
	//	printed a gameplay frame and the counts it produced could not answer why
	//	the draw totals differ from the D3D path. Same lesson the fog line taught.
	//	The residual check is NOT part of the census and is NOT gated on
	//	-dxdebug: it is a fault report, and one uncounted `continue` here once
	//	hid over a third of every visual in the level. It carries its own
	//	throttle so it stays budgeted on its own rather than borrowing the
	//	census window's.
	//
	//	The sum must equal `considered`. Every `continue` in the walk above owns
	//	a counter here; that is the whole point of the check, and three of these
	//	were added only after a disposition holding thousands of visuals per
	//	frame turned out to be invisible to every report.
	{
		const u32 accounted = drawn + culled + occluded + tiny + skip_hier + skip_lod +
			skip_lod_child + nulls + skipped + starved + b2f_forward +
			water_ssfx + wmarks + lods + no_sector + sector_unreached;
		static u32 s_accounted_next = 0;
		if (accounted != u32(Visuals.size()) && r5_throttled(s_accounted_next, 10000))
			VkLog(ELogCategory::Gap, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK scene: %u visuals unaccounted for - a disposition is missing a "
			    "counter and geometry is being dropped without a name",
			    u32(Visuals.size()) - accounted);
	}
	//	Same fault-report shape as the block above, scoped to flora: proves
	//	flora_considered really does equal flora_admitted + flora_routed plus
	//	every named rejection bucket, so a future gate added to the walk
	//	without a matching flora_rej_*/flora_routed counter shows up here
	//	instead of silently skewing the census. NOT gated on -dxdebug,
	//	matching the block above - this is a fault report, not a stats
	//	sample.
	{
		const u32 flora_accounted = flora_admitted + flora_routed + flora_rej_lod_child +
			flora_rej_no_sector + flora_rej_unreached + flora_rej_frustum + flora_rej_occluded +
			flora_rej_no_shader + flora_rej_ssa + flora_rej_no_element;
		static u32 s_flora_accounted_next = 0;
		if (flora_accounted != flora_considered && r5_throttled(s_flora_accounted_next, 10000))
			VkLog(ELogCategory::Gap, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK flora: %u considered vs %u accounted - a flora "
			    "disposition is missing a counter",
			    flora_considered, flora_accounted);
	}

	static u32 s_scene_next = 0;
	if (RenderDebug::Enabled() && r5_throttled(s_scene_next, 10000))
	{
		//	Re-arm the capped diagnostics so the next window lists what is around
		//	the player NOW, not what happened to be on screen at spawn.
		seen_tiny.clear();
		seen_lod.clear();
		//	Resolves a visual to its first texture name at report time, which is
		//	the only identity these level visuals reliably carry.
		auto name_of = [](dxRender_Visual* V) -> LPCSTR
		{
			if (!V || !V->shader)
				return "-";
			const ShaderElement* se = V->shader->E[0]._get();
			SPass* P = (se && !se->passes.empty()) ? se->passes[0]._get() : nullptr;
			CTexture* t = (P && P->T._get() && !P->T->empty()) ? (*P->T)[0].second._get() : nullptr;
			return t ? t->cName.c_str() : "?";
		};
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK nearest-dropped: frustum %.1fm '%s' | occluded %.1fm '%s' | "
		    "hier %.1fm '%s' | lod %.1fm '%s' | no-sector %.1fm '%s' | "
		    "sector-unreached %.1fm '%s'",
		    near_cull < 1e29f ? _sqrt(near_cull) : -1.f, name_of(near_cull_v),
		    near_occ < 1e29f ? _sqrt(near_occ) : -1.f, name_of(near_occ_v),
		    near_hier < 1e29f ? _sqrt(near_hier) : -1.f, name_of(near_hier_v),
		    near_lod < 1e29f ? _sqrt(near_lod) : -1.f, name_of(near_lod_v),
		    near_nosector < 1e29f ? _sqrt(near_nosector) : -1.f, name_of(near_nosector_v),
		    near_unreached < 1e29f ? _sqrt(near_unreached) : -1.f, name_of(near_unreached_v));
		//	Census: the camera-seeded portal walk's own breakdown for THIS
		//	frame (not the throttled aggregate r5_sectors.cpp already prints
		//	under -dxdebug for every TraverseSectors call) - sectors reached,
		//	portals clipped, and the new SSA-fade/HOM-reject columns, right
		//	beside the no-sector/sector-unreached counts they feed.
		//	`sectors_reached` is the visitor callback's own tally, proving
		//	`visit` fired the expected number of times independent of the stats
		//	struct. hom-tests/hom-rasters: the static walk's own
		//	HOM.visible(V->vis) calls just above, `rasters` << `tests` is the
		//	vis_data frame-delay cache actually skipping most of them, printed
		//	here rather than invented - dynamic/particle get their own hom-
		//	tests/hom-rasters pair on '* VK scene dynamic'/'* VK scene
		//	particles' below, from the new m_hom_dyn_cache (r5.h).
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK scene sectors: seed %p reached %u (visitor %u), portals clipped %u, "
		    "depth %u | faded %u ssa-faded %u ssa-rej %u band-rej %u hom-rej %u | "
		    "%u visuals no-sector, %u sector-unreached | %u hom-tests, %u hom-rasters",
		    pLastSector, camera_walk_stats.sectors_visited, sectors_reached,
		    camera_walk_stats.portals_clipped, camera_walk_stats.max_depth,
		    camera_walk_stats.portals_fade_full, camera_walk_stats.portals_ssa_faded,
		    camera_walk_stats.portals_ssa_rejected, camera_walk_stats.portals_rejected_ssa_band,
		    camera_walk_stats.portals_rejected_hom, no_sector, sector_unreached,
		    hom_tests, hom_rasters);
		++m_scene_reports;
		//	Every disposition is printed and the total is printed beside them, so
		//	the line proves its own arithmetic. An unaccounted-for difference
		//	between `considered` and the sum of the rest is a silent drop, which
		//	is the failure mode this check exists to catch. One uncounted
		//	`continue` here once hid over a third of every visual in the level.
		//
		//	`lod billboards` counts the objects substituted by a camera-facing
		//	impostor and handed to render_scene_lods; `lod skipped` counts only
		//	the close parents whose children draw at full detail instead;
		//	`lod child skipped` counts the children of a FAR parent (ssa at or
		//	below r_ssaLOD_B) that did NOT draw - the gate that used to be
		//	missing, so the billboard no longer had ghosted full-detail
		//	geometry standing next to it out to 2-3 km.
		//	The emissive pair is the PREVIOUS frame's: render_scene_emissive
		//	runs after this walk, so the current frame's draw count is not
		//	known here. Both numbers come from the same earlier frame, so the
		//	drawn-of-collected comparison is still a true one. The dtex range
		//	is this frame's live HQ/LQ switch distance.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK scene: frame %u - %u considered, %u drawn, %u frustum-culled, %u "
		    "occluded, %u too small, %u hier skipped, %u lod skipped, %u lod child "
		    "skipped, %u null, %u without a usable shader, %u past the constant "
		    "budget, %u pipelines, ring %u/%u KB | %u blended forward, %u ssfx-water, "
		    "%u wallmarks, %u lod billboards, %u no-sector, %u sector-unreached | "
		    "emissive %u/%u drawn | dtex %.1f m",
		    m_scene_reports, u32(Visuals.size()), drawn, culled, occluded, tiny,
		    skip_hier, skip_lod, skip_lod_child, nulls, skipped, starved,
		    u32(PipelineManagerVK.builds), u32(ConstantRingVK.cursor / 1024),
		    u32(ConstantRingVK.slice_size / 1024), b2f_forward, water_ssfx, wmarks, lods,
		    no_sector, sector_unreached, m_emissive_drawn, m_emissive_collected, r_dtex_range);
		//	Per-type counts, because a bare draw total says nothing about which
		//	subsystem owns the frame. Trees and skinned meshes cost far more per
		//	draw than a static mesh - trees push per-instance wind constants,
		//	skinned meshes push bone matrices - so the mix is what decides
		//	whether the fix is culling, batching or the flora path.
		//
		//	MT_LOD is deliberately absent. The LOD arm `continue`s before this
		//	array is touched, so printing by_type[MT_LOD] could only ever report
		//	zero - a counter that cannot vary is not evidence, and this one was
		//	briefly mistaken for proof that no billboard ever drew. The honest
		//	number is `lod billboards` on the line above.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK scene: frame %u by type - static %u, progressive %u, tree_st %u, "
		    "tree_pm %u, skeleton(anim %u rigid %u)",
		    m_scene_reports, by_type[MT_NORMAL], by_type[MT_PROGRESSIVE],
		    by_type[MT_TREE_ST], by_type[MT_TREE_PM], by_type[MT_SKELETON_ANIM],
		    by_type[MT_SKELETON_RIGID]);
		//	Whether the port above changes anything at all. If no drawn element
		//	declares more than one pass, the per-pass loop is correct but inert
		//	and frames draw exactly as before. The line is the evidence either
		//	way, not an assumption.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK scene: frame %u pass mix - %u visuals with 1 pass, %u with 2+, "
		    "max %u passes on one visual",
		    m_scene_reports, m_pass1_visuals, m_pass2_visuals, m_pass_max);
		m_pass1_visuals = m_pass2_visuals = m_pass_max = 0;
		//	Flora census (same throttle window as the block above):
		//	considered/admitted/routed/rejected-by-reason for MT_TREE_ST/
		//	MT_TREE_PM only, so a paired VK/DX capture showing fewer flora
		//	draws on VK can be traced to the exact gate instead of inferred
		//	from the type-blind counters above. flora_drawn is THIS walk's
		//	own sorted-draw-loop survivor count - it excludes any flora_
		//	routed entry (water/forward/wmark/3DSS-scope), which draws, if
		//	at all, from an entirely different pass this function does not
		//	see; flora_drawn + flora_rej_starved == flora_admitted holds
		//	exactly when flora_routed is 0, which every shipped tree blender
		//	guarantees today (Blender_tree.cpp never sets isWater/bWmark/
		//	bEmissive-forward/iScopeLense on a tree element).
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK flora: frame %u - %u considered, %u admitted, %u routed, %u "
		    "drawn, %u ring-starved | rejected - %u lod-child, %u no-sector, "
		    "%u unreached, %u frustum, %u occluded, %u no-shader, %u "
		    "ssa-discard, %u no-element",
		    m_scene_reports, flora_considered, flora_admitted, flora_routed,
		    flora_drawn, flora_rej_starved, flora_rej_lod_child, flora_rej_no_sector,
		    flora_rej_unreached, flora_rej_frustum, flora_rej_occluded,
		    flora_rej_no_shader, flora_rej_ssa, flora_rej_no_element);
		//	Static population census (StaticLodDivergence, VK-vs-DX vert/dip
		//	investigation): one increment per real Render() this walk's draw
		//	loop will issue for an admitted static visual (r5_ssa_bucket call
		//	site below, at m_flat_draws.push_back - the exact granularity
		//	RCache.stat.r.s_static.add fires at, FVisual.cpp/FProgressive.cpp),
		//	not one per visual. r_ssaDISCARD threshold and calcLOD's [0,1]
		//	output are both R4-verbatim (R_calculate.cpp/r__dsgraph_render.cpp
		//	calcLOD; this file's own copy is byte-identical, see calcLOD's own
		//	comment above) - a shift toward the high-ssa/high-lod end here
		//	between two paired captures, with rs_stats STATIC verts/dip rising
		//	to match, is the population-mix signature this census exists to
		//	catch: DX has no equivalent counter (there is no per-object DX
		//	admission trace to diff against), so absent a shared instrument the
		//	best a next capture can do is compare this histogram's OWN shape
		//	across two VK runs (or against a manually reconstructed DX
		//	expectation) rather than a byte-for-byte VK-vs-DX diff.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK static census: frame %u ssa-buckets(doubling from "
		    "r_ssaDISCARD) %u %u %u %u %u %u %u %u | lod-quartiles [0-.25) %u "
		    "[.25-.5) %u [.5-.75) %u [.75-1] %u",
		    m_scene_reports, static_ssa_hist[0], static_ssa_hist[1], static_ssa_hist[2],
		    static_ssa_hist[3], static_ssa_hist[4], static_ssa_hist[5], static_ssa_hist[6],
		    static_ssa_hist[7], static_lod_hist[0], static_lod_hist[1], static_lod_hist[2],
		    static_lod_hist[3]);
	}

}

//	--------------------------------------------------------------------------
//	Dynamic objects. The spatial query finds every renderable in the view
//	frustum and each one calls renderable_Render, which calls back through
//	add_Dynamic with the visual and its world-space transform. Drawing
//	immediately is the same spirit as render_scene_flat: no dsgraph, just the
//	parts underneath. Skinned visuals upload their bone matrices through the
//	shared SkeletonX constant-array path (set_ca into the vertex constant
//	buffer), which is live under USE_VK - skinning is not bind-pose on R5.
//	rsDrawDynamic: R4 gates its whole dynamic capture on this flag
//	(CDSGraphManager::r_dsgraph_capture_dynamic, r__dsgraph_render.cpp - `if
//	(psDeviceFlags.test(rsDrawDynamic)) { q_frustum(...); }`). R5's sibling
//	dynamic walks (render_scene_particles, render_scene_particles_gbuffer)
//	already carry the same test; this one had been checking only
//	g_SpatialSpace, so disabling dynamic drawing removed dynamic
//	shadows/particles but left NPCs/props/viewmodel visible. - see
//	m_hom_dyn_cache's comment (r5.h) for the rationale. Mirrors
//	CHOM::visible(vis_data&)'s exact algorithm: a never-seen key always tests
//	(hom_frame starts at 0, and Device.dwFrame < 0 is never true), a hit that
//	comes back visible schedules the NEXT test 10-25 frames out, and a hit that
//	comes back hidden schedules the next test for next frame - hidden objects
//	get no caching benefit, exactly as the static path's cache does not,
//	because an occluder disappearing must be noticed promptly.
bool CRender::hom_dynamic_visible(ISpatial* key, Fsphere& sphere, u32& tests, u32& rasters)
{
	++tests;
	//	R4's r__dsgraph_build.cpp gate (`if
	//	(ps_r__common_flags.test(RFLAG_HOM_DYNAMIC)) {... if
	//	(!RImplementation.HOM.visible(world_bb)) return; }`), ported.
	//	RFLAG_HOM_DYNAMIC defaults OFF (xrRender_console.cpp's `Flags32
	//	ps_r__common_flags = {0}`; own changelog: "r__hom_dynamic is disabled
	//	by default") - R4's own default is to SKIP the dynamic-HOM occlusion
	//	query entirely and fall through as visible, never touching CHOM at all
	//	for that candidate. Checked BEFORE the cache lookup below, not after: a
	//	cold gate must never create or touch an m_hom_dyn_cache entry for
	//	`key`, so that toggling the cvar back on mid-session finds every key
	//	exactly as if it had never been asked - never carrying a stale verdict
	//	frozen from while the gate was off.
	if (!ps_r__common_flags.test(RFLAG_HOM_DYNAMIC))
		return true;
	//	Defensive size cap in lieu of an explicit level-unload clear (see
	//	m_hom_dyn_cache's comment for why one is not otherwise needed) -
	//	a full clear is cheap relative to how rarely 8192 distinct live
	//	dynamic/particle spatials would ever be tracked at once.
	if (m_hom_dyn_cache.size() > 8192)
		m_hom_dyn_cache.clear();
	std::pair<u32, u32>& entry = m_hom_dyn_cache[key];
	if (Device.dwFrame < entry.first)
		return true;
	++rasters;
	BOOL result = HOM.visible(sphere);
	u32 delay = result ? ::Random.randI(5 * 2, 5 * 5) : 1;
	entry.first = Device.dwFrame + delay;
	entry.second = Device.dwFrame;
	return result != 0;
}

//	W5-D2 (-dxdebug only, read-only): where R5P_dynamic goes. R5P_dynamic
//	(CRender::Render, R5_PHASE) wraps exactly render_scene_dynamic() and nothing
//	else - the HUD, the G-buffer particles, the LODs and the wallmarks are
//	separate phases - so the buckets below tile that one function:
//	  ros    the view entity's CROS_impl::update
//	  sq     g_SpatialSpace->q_frustum
//	  hom    the per-item sector/frustum/HOM loop minus renderable_Render
//	  game   renderable_Render minus the time spent inside add_Dynamic (the
//	         game's own code: CalculateBones, animation, actor/AI)
//	  apply  apply_object inside add_Dynamic's immediate draw (CROS_impl::
//	         update_smooth, the light-trace pump)
//	  draw   the rest of add_Dynamic (element select, set_Element, Render)
//	  clear  the epilogue's m_scene_dyn_renderables.clear()
//	They sum to the function's wall clock (every bucket is a difference of the
//	same QPC readings) apart from the short census/log epilogue between the
//	loop and the clear. Cost: five QPCs per frame, one pair per visible
//	object, one pair per top-level add_Dynamic call and one per apply_object -
//	hundreds per frame at worst, never per static draw.
//	The worst object of the frame is tracked as a pointer plus three tick
//	values; its names are only built when a spike line is actually emitted.
struct R5DynProbe
{
	enum { B_ROS, B_SQ, B_HOM, B_GAME, B_APPLY, B_DRAW, B_CLEAR, B_COUNT };
	//	Armed (true) only while one object's renderable_Render runs, so
	//	add_Dynamic calls from the shadow walks, the HUD or the particle
	//	passes never see it.
	bool on;
	u32 depth;      // add_Dynamic nesting while armed
	u64 add_ticks;  // top-level add_Dynamic ticks inside the current object
	u64 apply_ticks; // apply_object ticks inside the current object
	struct Window
	{
		u64 sum[B_COUNT];
		u64 max_tot;
		u64 max_split[B_COUNT];
		u32 frames;
		u32 spikes;
	} w;
};
static R5DynProbe s_dyn_probe;

//	add_Dynamic is recursive (hierarchies, skeleton children, particle groups)
//	and renderable_Render may call it several times per object; only the
//	outermost call of each run is timed so nested time is never counted twice.
struct R5DynAddScope
{
	u64 t0;
	bool armed;
	R5DynAddScope() : t0(0), armed(s_dyn_probe.on)
	{
		if (armed && 0 == s_dyn_probe.depth++)
			t0 = CPU::QPC();
	}
	~R5DynAddScope()
	{
		if (armed && 0 == --s_dyn_probe.depth)
			s_dyn_probe.add_ticks += CPU::QPC() - t0;
	}
};

//	One 'VK dyn split:' line per window that held at least one dynamic frame.
//	ms/f here is per dynamic frame (a frame render_scene_dynamic ran past its
//	early return), not per census frame; max is the single slowest such frame
//	with its own split.
static void r5_dyn_probe_flush()
{
	R5DynProbe::Window& w = s_dyn_probe.w;
	if (w.frames)
	{
		const double k = 1000.0 / (double(CPU::qpc_freq) * double(w.frames));
		const double km = 1000.0 / double(CPU::qpc_freq);
		u64 tot = 0;
		for (u32 i = 0; i < R5DynProbe::B_COUNT; ++i)
			tot += w.sum[i];
		const u64* s = w.sum;
		const u64* m = w.max_split;
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK dyn split: avg=%.3f (ros=%.3f sq=%.3f hom=%.3f game=%.3f apply=%.3f draw=%.3f) | "
		    "max=%.3f (ros=%.3f sq=%.3f hom=%.3f game=%.3f apply=%.3f draw=%.3f) ms/f | clear=%.3f/%.3f "
		    "spikes=%u | %u frames",
		    double(tot) * k, double(s[R5DynProbe::B_ROS]) * k, double(s[R5DynProbe::B_SQ]) * k,
		    double(s[R5DynProbe::B_HOM]) * k, double(s[R5DynProbe::B_GAME]) * k,
		    double(s[R5DynProbe::B_APPLY]) * k, double(s[R5DynProbe::B_DRAW]) * k, double(w.max_tot) * km,
		    double(m[R5DynProbe::B_ROS]) * km, double(m[R5DynProbe::B_SQ]) * km,
		    double(m[R5DynProbe::B_HOM]) * km, double(m[R5DynProbe::B_GAME]) * km,
		    double(m[R5DynProbe::B_APPLY]) * km, double(m[R5DynProbe::B_DRAW]) * km,
		    double(s[R5DynProbe::B_CLEAR]) * k, double(m[R5DynProbe::B_CLEAR]) * km, w.spikes, w.frames);
	}
	w = R5DynProbe::Window{};
}

//	5A-0b (-dxdebug only): apply_object and apply_lmaterial inside add_Dynamic's
//	pass loop timed separately while smap == true, i.e. once per pass of every
//	dynamic shadow caster draw (sun cascades, spot/point lights). The main-scene
//	timing (s_dyn_probe above) is a separate path and untouched. Three QPC reads
//	per draw, only while RenderDebug::Enabled(); the counters are plain render-thread state.
struct R5SmapDynApply
{
	u64 obj_ticks;
	u64 lmat_ticks;
	u32 calls;
	u32 draws;
};
static R5SmapDynApply s_smap_dyn_apply;

//	One 'VK smap dyn apply:' line per window that held a timed call, ms/f and
//	counts per census frame, then reset.
static void r5_smap_dyn_apply_flush(u32 census_frames)
{
	R5SmapDynApply& a = s_smap_dyn_apply;
	if (a.calls && census_frames)
	{
		const double f = 1.0 / double(census_frames);
		const double km = 1000.0 / double(CPU::qpc_freq);
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK smap dyn apply: apply_object %.3f ms/f lmat %.3f ms/f calls %.1f/f of %.1f dynamic shadow draws/f",
		    double(a.obj_ticks) * km * f, double(a.lmat_ticks) * km * f, double(a.calls) * f, double(a.draws) * f);
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK smap dyn mode: %d", r__vk_smap_dyn_apply);
	}
	a = R5SmapDynApply{};
}

void CRender::render_scene_dynamic()
{
	if (!g_SpatialSpace || !psDeviceFlags.test(rsDrawDynamic))
		return;

	//	W5-D2: t0 opens the function's wall clock; t1/t2/tc/t_end are the
	//	other readings every bucket is a difference of.
	const u64 dyn_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	u64 dyn_obj_ticks = 0, dyn_add_ticks = 0, dyn_apply_ticks = 0, dyn_worst_ticks = 0;
	u64 dyn_worst_add = 0, dyn_worst_apply = 0;
	ISpatial* dyn_worst_sp = nullptr;
	IRenderable* dyn_worst_r = nullptr;

	//	The view entity's light trace, forced once per frame. R4 does exactly
	//	this in the normal phase of its dynamic collection
	//	(r__dsgraph_render.cpp: CurrentViewEntity -> CROS_impl::update), and it
	//	is not redundant with apply_object's pump: in first person the actor is
	//	never drawn, so nothing would ever call update_smooth on its ROS. Two
	//	game-side readers depend on it - GamePersistent.cpp's indoor test
	//	(actor hemi < 0.05f, which drives the ambient/effect set) and the HUD
	//	lamp indicator in UIMainIngameWnd. R4's round-robin over one more
	//	visible renderable per frame is deliberately NOT copied: smart_update
	//	already runs a 1-tick cadence until an object's 26 samples are filled,
	//	so a newly visible object converges without it.
	if (g_pGameLevel)
		if (CObject* view = g_pGameLevel->CurrentViewEntity())
			if (!view->getDestroy())
				if (CROS_impl* R = (CROS_impl*)view->ROS())
					R->update(view);
	const u64 dyn_t1 = RenderDebug::Enabled() ? CPU::QPC() : 0;

	//	Retained scratch (m_scene_dyn_renderables, r5.h) instead of a fresh
	//	local: this function has no early return once populated and always
	//	clears it unconditionally below before returning, so only capacity,
	//	never a reference, survives across frames.
	g_SpatialSpace->q_frustum(m_scene_dyn_renderables, ISpatial_DB::O_ORDERED,
	                          STYPE_RENDERABLE | STYPE_RENDERABLESHADOW,
	                          ViewBase);
	const u64 dyn_t2 = RenderDebug::Enabled() ? CPU::QPC() : 0;

	//	Sector-presence + camera-visible-sector + per-sector-frustum + HOM
	//	admission refinement, R4's r__dsgraph_render.cpp verbatim (the per-
	//	item loop AFTER its own broad-phase q_frustum(i_frustum) call above,
	//	the same two-layer shape R5's own q_frustum(ViewBase) call already has
	//	- only the per-item refinement was missing). `i_mask[fl_normal]` gates
	//	R4's HOM test; render_scene_dynamic only ever runs in the normal phase
	//	(shadow-map casters are a wholly separate walk, render_smap_dynamic),
	//	so that mask bit is always true here and the HOM test is unconditional.
	//	R4 runs HOM first, sector/frustum after (r__dsgraph_render.cpp
	//	precedes) - here the four gates are reordered cheap-first (sector-null,
	//	the O(1) reached-sector hash lookup, then the small per-sector frustum
	//	loop) with the HOM probe LAST, since it is the only one of the four
	//	that is not a hash lookup or a handful of plane tests. Final admission
	//	is still the AND of the same four conditions, so the admitted set is
	//	identical either way - reordering only skips a HOM probe for an item
	//	that was going to be rejected anyway by a cheaper gate, which is
	//	exactly what the "directional dip" (facing toward fewer reached
	//	sectors, so more of the broad-phase set fails the reached-sector check)
	//	should get for free. hom_dynamic_visible() (above) then caches the
	//	survivors' verdicts across frames instead of re-probing every one of
	//	them every frame.
	u32 dyn_no_sector = 0, dyn_unreached = 0, dyn_occluded = 0, dyn_frustum = 0, dyn_drawn = 0;
	u32 dyn_hom_tests = 0, dyn_hom_rasters = 0;
	for (ISpatialShared& s : m_scene_dyn_renderables)
	{
		IRenderable* r = s->dcast_Renderable();
		if (!r)
			continue;

		CSector_R5* sector = static_cast<CSector_R5*>(s->spatial.sector);
		if (!sector)
		{
			++dyn_no_sector;
			continue;
		}
		const xr_vector<CFrustum>* reached = m_camera_sector_frustums.frustums_of(sector);
		if (!reached)
		{
			++dyn_unreached;
			continue;
		}
		bool admitted = false;
		for (const CFrustum& fr : *reached)
		{
			if (fr.testSphere_dirty(s->spatial.sphere.P, s->spatial.sphere.R))
			{
				admitted = true;
				break;
			}
		}
		if (!admitted)
		{
			++dyn_frustum;
			continue;
		}
		//	An object on a mask layer draws into the layer target with no depth test, so
		//	occlusion culling must not drop it (R4's HOM exemption, r_dsgraph_insert_dynamic).
		if (!hom_dynamic_visible(s.get(), s->spatial.sphere, dyn_hom_tests, dyn_hom_rasters) &&
		    !r5_bus_mask_layer_bypass(r))
		{
			++dyn_occluded;
			continue;
		}

		set_Object(r);
		//	Particle objects are not in this query's mask; they are drawn by
		//	render_scene_particles in the forward section.
		//	W5-D2: one QPC pair per drawn object; add_Dynamic's own scope and
		//	apply_object's pair (armed by `on`) report back through s_dyn_probe.
		u64 dyn_obj_t0 = 0;
		if (RenderDebug::Enabled())
		{
			s_dyn_probe.add_ticks = 0;
			s_dyn_probe.apply_ticks = 0;
			s_dyn_probe.on = true;
			dyn_obj_t0 = CPU::QPC();
		}
		r->renderable_Render(this);
		if (RenderDebug::Enabled())
		{
			const u64 obj_dt = CPU::QPC() - dyn_obj_t0;
			s_dyn_probe.on = false;
			const u64 add_dt = _min(s_dyn_probe.add_ticks, obj_dt);
			const u64 apply_dt = _min(s_dyn_probe.apply_ticks, add_dt);
			dyn_obj_ticks += obj_dt;
			dyn_add_ticks += add_dt;
			dyn_apply_ticks += apply_dt;
			if (obj_dt > dyn_worst_ticks)
			{
				dyn_worst_ticks = obj_dt;
				dyn_worst_add = add_dt;
				dyn_worst_apply = apply_dt;
				dyn_worst_sp = s.get();
				dyn_worst_r = r;
			}
		}
		set_Object();
		++dyn_drawn;
	}
	//	Tagged objects the frame drew nowhere join the forward mask redraw (R4: the end of the
	//	dynamic capture).
	if (g_r5_bus_hidden)
		r5_bus_mask_gather_hidden();
	const u64 dyn_tc = RenderDebug::Enabled() ? CPU::QPC() : 0;
	//	Fed unconditionally, matching render_scene_flat's own call above.
	r5_hom_census_add(dyn_hom_tests, dyn_hom_rasters, dyn_occluded);
	if (RenderDebug::Enabled())
	{
		static u32 s_dyn_sector_next = 0;
		if (r5_throttled(s_dyn_sector_next, 10000))
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK scene dynamic: %u broad-phase, %u drawn, %u no-sector, %u "
			    "sector-unreached, %u HOM-occluded, %u frustum-rejected | %u hom-tests, "
			    "%u hom-rasters",
			    u32(m_scene_dyn_renderables.size()), dyn_drawn, dyn_no_sector, dyn_unreached,
			    dyn_occluded, dyn_frustum, dyn_hom_tests, dyn_hom_rasters);
	}
	//	W5-D2: the frame's split. The spike line is decided and printed before
	//	the clear so its names are built while the spatial share-count still
	//	pins the worst object; its `tot` is therefore the function minus the
	//	clear (a few microseconds of refcount drops, its own bucket below).
	u64 dyn_b[R5DynProbe::B_COUNT] = {};
	if (RenderDebug::Enabled())
	{
		dyn_b[R5DynProbe::B_ROS] = dyn_t1 - dyn_t0;
		dyn_b[R5DynProbe::B_SQ] = dyn_t2 - dyn_t1;
		dyn_b[R5DynProbe::B_HOM] = (dyn_tc - dyn_t2) - _min(dyn_obj_ticks, dyn_tc - dyn_t2);
		dyn_b[R5DynProbe::B_GAME] = dyn_obj_ticks - dyn_add_ticks;
		dyn_b[R5DynProbe::B_APPLY] = dyn_apply_ticks;
		dyn_b[R5DynProbe::B_DRAW] = dyn_add_ticks - dyn_apply_ticks;
		const u64 pre_clear_tot = dyn_tc - dyn_t0;
		if (pre_clear_tot > u64(4.0e-3 * double(CPU::qpc_freq)))
		{
			++s_dyn_probe.w.spikes;
			static u32 s_dyn_spike_next = 0;
			if (r5_throttled(s_dyn_spike_next, 1000))
			{
				CObject* obj = dyn_worst_sp ? dyn_worst_sp->dcast_CObject() : nullptr;
				shared_str vis_name;
				if (dyn_worst_r && dyn_worst_r->renderable.visual)
					vis_name = static_cast<dxRender_Visual*>(dyn_worst_r->renderable.visual)->getDebugName();
				const u64 w_game = dyn_worst_ticks - dyn_worst_add;
				const u64 w_draw = dyn_worst_add - dyn_worst_apply;
				const char* dom = (w_game >= dyn_worst_apply && w_game >= w_draw) ? "game"
				                : (dyn_worst_apply >= w_draw)                      ? "apply"
				                                                                   : "draw";
				const double km = 1000.0 / double(CPU::qpc_freq);
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK dyn spike: frame=%u tot=%.3fms worst=\"%s\" vis=\"%s\" obj=%.3fms dom=%s", Device.dwFrame,
				    double(pre_clear_tot) * km, obj ? obj->cNameSect_str() : "<non-obj>",
				    vis_name.size() ? vis_name.c_str() : "<none>", double(dyn_worst_ticks) * km, dom);
			}
		}
	}
	//	The spatial share-count is the only lock holding the renderable's
	//	reference alive across the query. Releasing them here is what the
	//	dsgraph's destructor does when the scope exits.
	const u64 dyn_clear_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
	m_scene_dyn_renderables.clear();
	if (RenderDebug::Enabled())
	{
		dyn_b[R5DynProbe::B_CLEAR] = CPU::QPC() - dyn_clear_t0;
		R5DynProbe::Window& w = s_dyn_probe.w;
		u64 tot = 0;
		for (u32 i = 0; i < R5DynProbe::B_COUNT; ++i)
		{
			w.sum[i] += dyn_b[i];
			tot += dyn_b[i];
		}
		if (tot > w.max_tot)
		{
			w.max_tot = tot;
			for (u32 i = 0; i < R5DynProbe::B_COUNT; ++i)
				w.max_split[i] = dyn_b[i];
		}
		++w.frames;
	}
}

//	Particles, drawn in the scope that matches their element's output layout.
//	The particle blender is shared and byte-identical on both renderers: for
//	the SET blend mode it emits the deffer_particle pass, a full G-buffer
//	shader whose PS declares two SV_Target outputs (position, then color/gloss
//	- gbuffer_stage.h's f_deffer). R4 files that element into
//	mapDynamicPasses[0] - the priority-0 bucket rendered inside
//	phase_scene_begin (r4_R_render.cpp) - so its two outputs land in
//	rt_Position and rt_Color and the particle is lit by the accumulation pass.
//	R5's walk used to draw every particle in the forward section, where slot 0
//	is rt_Color and slots 1-3 are null: the packed position landed in the
//	colour target and the colour output was dropped - the same "shader whose
//	output layout does not match the render scope" class as the sky and the
//	stub trap. The two passes below split on the element's actual output count,
//	which is the semantic version of R4's bucket arithmetic: a particle whose
//	selected element declares one output (the particle VS/PS the other blend
//	modes use) is forward-class: collected into m_particles_forward and drawn
//	here, after the scene, in the rt_Color scope it fits; - a particle whose
//	selected element declares more than one output (the deffer_particle
//	G-buffer shader) is G-buffer-class: drawn immediately in
//	render_scene_particles_gbuffer, inside the scene phase. Both passes route
//	per item, mirroring add_Dynamic's MT_PARTICLE_GROUP unwrap, because a group
//	owns no shader of its own - its items do, and a group can mix SET with
//	forward blend modes. Routing the group as a unit would put whichever class
//	is in the minority in the wrong scope.

//	--------------------------------------------------------------------------

void CRender::render_scene_particles()
{
	if (!g_SpatialSpace || !psDeviceFlags.test(rsDrawDynamic))
		return;

	//	Particle geometry is built on a worker; this is the join. R4 waits at
	//	the same point, just before its forward pass (r4_R_render.cpp).
	CParticlesAsync::Wait();

	//	The drain runs AFTER render_scene_distort and render_scene_emissive have
	//	drained and cleared their lists, so add_Dynamic's E[4] pushes here would
	//	be dead entries carrying raw visual pointers across the frame boundary
	//	(cleared unread next frame - no draw, no dangling deref, but a live trap
	//	the moment either clear moves). The
	//	distort element was already collected at classification time by
	//	r5_route_particle_item, so nothing is lost by suppressing the re-push.
	m_particles_draining = TRUE;
	for (const ParticleForwardEntry& e : m_particles_forward)
	{

		IRenderable* r = e.ref->dcast_Renderable();
		if (!r)
			continue;


		set_Object(r);
		//	E.visual is the item add_Dynamic was given when it was classified;
		//	drawing it here lands in the forward scope, matching the class.
		add_Dynamic(e.visual, (Fmatrix*)&e.xform);
		set_Object();
	}
	m_particles_draining = FALSE;

	//	Shader bus object mask: the forward-class particles' tags into the particle target.
	r5_bus_mask_replay_particles();

	m_particles_forward.clear();

	//	One line per 10s window, throttled on the wall clock like the frame
	//	pulse (r5_stubs.cpp End): a frame-count gate would stretch with the
	//	framerate and read the loading screen's numbers as gameplay.
}

//	The visual's drawable distortion element (E[4] with bDistort and a built
//	first pass), or null. A shader scripted with only an l_special function -
//	particles\xdistort and every other heat-haze effect - has no colour
//	element at all: this is its entire draw, filed into the distort pass.
static ShaderElement* r5_drawable_distort_element(const dxRender_Visual* V)
{
	ShaderElement* Ed = V->shader->E[4]._get();
	return (Ed && Ed->flags.bDistort && !Ed->passes.empty() && Ed->passes[0]) ? Ed : nullptr;
}

//	Routes one particle visual (or one group item) to the scope its element
//	fits. G-buffer class draws immediately - the caller runs inside the scene
//	phase, so the G-buffer scope is open. Forward class is stashed for
//	render_scene_particles. Mirrors add_Dynamic's group unwrap exactly, so the
//	per-item decision matches the per-item draw.
void CRender::r5_route_particle_item(dxRender_Visual* V, const Fmatrix& xform, const ISpatialShared& ref)
{
	if (!V)
		return;
	if (V->Type == MT_PARTICLE_GROUP)
	{
		PS::CParticleGroup* pG = (PS::CParticleGroup*)V->dcast_ParticleCustom();
		if (!pG)
			return;
		xrCriticalSectionGuard guard(&pG->onframe_lock);
		for (PS::CParticleGroup::SItem& I : pG->items)
		{
			r5_route_particle_item(I._effect, xform, ref);
			for (dxRender_Visual* c : I._children_related)
				r5_route_particle_item(c, xform, ref);
			for (dxRender_Visual* c : I._children_free)
				r5_route_particle_item(c, xform, ref);
		}
		return;
	}
	if (!V->shader)
	{
		m_particles_forward.push_back({ref, V, xform});
		return;
	}

	//	The distortion element, R4's contract: r_dsgraph_insert_dynamic files
	//	every visual whose E[4] carries bDistort into the Distort bucket IN
	//	ADDITION to its normal insert (r__dsgraph_build.cpp, sh_d = E[4]),
	//	independent of which colour element gets selected. The campfire and
	//	anomaly heat shimmer are particles whose ONLY visible product is that
	//	E[4] draw - the colour pass is a near-invisible sprite - and the class
	//	split below never looked at E[4], so every distort-class particle fell
	//	through to the forward list and rt_Distort stayed at its neutral clear
	//	for the feature's whole life (user mode-12 capture: black at the
	//	flame). Fired only on the forward-stash arms: the add_Dynamic arm
	//	collects E[4] itself, and a second push here would draw it twice.
	auto push_distort = [&]()
	{
		if (!o.distortion_enabled)
			return;
		if (ShaderElement* Ed = r5_drawable_distort_element(V))
			m_distort.push_back({V, Ed, xform, m_in_hud, val_pObject, TRUE,
			                      Device.vCameraPosition.distance_to_sqr(xform.c), val_fCustomFOV});
	};

	//	Select the element exactly as add_Dynamic does, so the class decision
	//	matches the element the draw would use.
	const float distSQ = Device.vCameraPosition.distance_to_sqr(xform.c);
	ShaderElement* E = rimp_select_sh_dynamic(V, distSQ);
	if (!E || E->passes.empty() || !E->passes[0])
	{
		push_distort();
		m_particles_forward.push_back({ref, V, xform});
		return;
	}
	const SPS* ps = E->passes[0]->ps._get();
	if (!ps || ps->ps_outputs <= 1)
	{
		push_distort();
		m_particles_forward.push_back({ref, V, xform});
		return;
	}

	//	Multi-output G-buffer shader: draw now, in the G-buffer scope.
	IRenderable* r = ref->dcast_Renderable();
	set_Object(r);
	add_Dynamic(V, (Fmatrix*)&xform);
	set_Object();
}

//	The G-buffer half of the particle split, called inside the scene phase
//	right after the dynamic walk (see the comment on render_scene_particles
//	for why the split exists). Classifies each particle's selected element by
//	its pixel shader's reflected output count; multi-output (G-buffer class)
//	particles draw here, where the G-buffer scope is open, and single-output
//	(forward class) particles are stashed for render_scene_particles.
void CRender::render_scene_particles_gbuffer()
{
	if (!g_SpatialSpace || !psDeviceFlags.test(rsDrawDynamic))
		return;

	//	Same join as the forward walk: particle geometry is built on a worker
	//	and the G-buffer-class particles draw now.
	CParticlesAsync::Wait();

	m_particles_forward.clear();

	//	Retained scratch (m_scene_particles_scratch, r5.h) instead of a
	//	fresh local: this function has no early return once populated and
	//	always clears it unconditionally below before returning, so only
	//	capacity, never a reference, survives across frames.
	g_SpatialSpace->q_frustum(m_scene_particles_scratch, ISpatial_DB::O_ORDERED, STYPE_PARTICLE, ViewBase);

	//	Same sector-presence + camera-visible-sector + per-sector- frustum +
	//	HOM admission refinement as render_scene_dynamic above, applied once
	//	here before routing (r5_route_particle_item) so BOTH the immediate
	//	G-buffer draw and the forward stash only ever see admitted particles -
	//	R4 files STYPE_PARTICLE through the identical r__dsgraph_render.cpp
	//	per-item loop as STYPE_RENDERABLE, just a different insert target
	//	(r_dsgraph_insert_dynamic routes by the visual's own priority/pass,
	//	same as add_Dynamic does here). One spatial entry per particle EFFECT
	//	object (this loop's `s`), never per individual particle inside it - the
	//	same object-level granularity R4's per-item loop has, confirmed against
	//	r__dsgraph_render.cpp, which iterates lstRenderables (one entry per
	//	spatial object) regardless of STYPE_RENDERABLE vs STYPE_PARTICLE. same
	//	cheap-first reorder as render_scene_dynamic above (sector-null,
	//	reached-sector hash lookup, frustum loop, THEN the cached HOM probe) -
	//	a rain/water-splash burst can put thousands of STYPE_PARTICLE spatials
	//	through the broad-phase query above in one frame, and most of the CPU
	//	saving from skipping unnecessary HOM probes lands here, not in
	//	render_scene_dynamic, since particle counts are the volatile part of
	//	the scene population.
	u32 part_no_sector = 0, part_unreached = 0, part_occluded = 0, part_frustum = 0, part_routed = 0;
	u32 part_hom_tests = 0, part_hom_rasters = 0;
	for (ISpatialShared& s : m_scene_particles_scratch)
	{
		IRenderable* r = s->dcast_Renderable();
		if (!r)
			continue;

		dxRender_Visual* V = static_cast<dxRender_Visual*>(r->renderable.visual);
		if (!V)
			continue;

		CSector_R5* sector = static_cast<CSector_R5*>(s->spatial.sector);
		if (!sector)
		{
			++part_no_sector;
			continue;
		}
		const xr_vector<CFrustum>* reached = m_camera_sector_frustums.frustums_of(sector);
		if (!reached)
		{
			++part_unreached;
			continue;
		}
		bool admitted = false;
		for (const CFrustum& fr : *reached)
		{
			if (fr.testSphere_dirty(s->spatial.sphere.P, s->spatial.sphere.R))
			{
				admitted = true;
				break;
			}
		}
		if (!admitted)
		{
			++part_frustum;
			continue;
		}
		if (!hom_dynamic_visible(s.get(), s->spatial.sphere, part_hom_tests, part_hom_rasters))
		{
			++part_occluded;
			continue;
		}

		++part_routed;
		r5_route_particle_item(V, r->renderable.xform, s);
	}
	//	Fed unconditionally, matching render_scene_flat/render_scene_dynamic's
	//	own calls above - this is the LAST of the three per-frame HOM walks
	//	(static, dynamic, then this one) in CRender::Render's own call order,
	//	so by this point the frame's aggregate is complete and safe to print.
	r5_hom_census_add(part_hom_tests, part_hom_rasters, part_occluded);
	{
		//	Not gated on RenderDebug::Enabled(): this is the one line the operator needs to
		//	confirm or refute the HOM fail-open seam without also needing
		//	-dxdebug for the per-walk breakdowns above. `resolved` sums
		//	hom_tests/dyn_hom_tests/part_hom_tests' sibling counters (calls
		//	where Device.dwFrame >= vis.hom_frame, i.e. NOT answered by the
		//	frame-delay cache - a genuine HOM.visible() body execution,
		//	HOM.cpp) and `rejected` sums the three walks' occluded counts.
		//	Device.Statistic-> RenderCALC_HOM is the SAME timer CHOM::Render()
		//	wraps and rs_stats' own "HOM: %.2fms, %d" line reads - printed here
		//	so one capture shows both sides: `resolved` nonzero while
		//	render_calls/render_ms stay at/near zero pins the seam to
		//	CHOM::Render() itself never doing real rasterization work this
		//	session (bEnabled false, HOM.cpp, or Render_DB's frustum_query
		//	against the .hom model coming back empty, HOM.cpp) rather than to a
		//	downstream verdict being dropped.
		static u32 s_hom_agg_next = 0;
		if (r5_throttled(s_hom_agg_next, 5000))
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK hom: frame %u - issued %u resolved %u rejected %u | "
			    "CHOM::Render calls %u cost %.2fms (rs_stats HOM line, HOM.cpp:283-288)",
			    s_hom_agg_frame, s_hom_agg_issued, s_hom_agg_resolved, s_hom_agg_rejected,
			    Device.Statistic->RenderCALC_HOM.count, Device.Statistic->RenderCALC_HOM.result);
		//	Spot/point/rain flora aggregate, own throttle state but the SAME
		//	5s period as the HOM line above (kept independent, not chained
		//	off s_hom_agg_next: r5_throttled mutates its `next` argument by
		//	reference on every call, so reusing that variable here would
		//	advance its deadline a second time and this line would never
		//	fire) - see r5_flora_smap_census_add's own comment (ahead of
		//	render_scene_flat) for why this is summed across every
		//	render_smap_static call this frame instead of printed per-call,
		//	and why it is explicitly NOT the flora total (render_scene_flat's
		//	'VK flora:' and render_scene_smap's 'VK flora sun-smap:' each
		//	feed the same rs_stats FLORA counter from their own admission
		//	surface).
		static u32 s_flora_smap_agg_next = 0;
		if (r5_throttled(s_flora_smap_agg_next, 5000))
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK flora spot/point/rain: frame %u - %u considered, %u "
			    "admitted | rejected - %u type/shader/noshadow, %u frustum, %u "
			    "ssa-discard, %u no-element, %u ring-starved",
			    s_flora_smap_agg_frame, s_flora_smap_agg_considered, s_flora_smap_agg_admitted,
			    s_flora_smap_agg_rej_type_filter, s_flora_smap_agg_rej_frustum, s_flora_smap_agg_rej_ssa,
			    s_flora_smap_agg_rej_no_element, s_flora_smap_agg_rej_starved);
	}
	if (RenderDebug::Enabled())
	{
		static u32 s_part_sector_next = 0;
		if (r5_throttled(s_part_sector_next, 10000))
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK scene particles: %u broad-phase, %u routed, %u no-sector, %u "
			    "sector-unreached, %u HOM-occluded, %u frustum-rejected | %u hom-tests, "
			    "%u hom-rasters",
			    u32(m_scene_particles_scratch.size()), part_routed, part_no_sector, part_unreached,
			    part_occluded, part_frustum, part_hom_tests, part_hom_rasters);
	}

	m_scene_particles_scratch.clear();
}

//	R4's ros_create (r4.cpp), verbatim. Every ROS in the process comes from here,
//	which is what licenses apply_object's unchecked downcast below - the same
//	guarantee R1/R2/R4 rely on. Do not reintroduce a second ROS class without
//	also making that cast checked.
IRender_ObjectSpecific* CRender::ros_create(IRenderable*) { return xr_new<CROS_impl>(); }

//	R4.h:CRender::apply_object, arm for arm. Two of the three reads look like
//	the interface calls this used to make and are not: get_hemi/get_sun are the
//	SMOOTHED values, and update_smooth(O) is the pump that runs the trace - the
//	IRender_ObjectSpecific accessors reach get_hemi() too, but only ever with a
//	null object (LightTrack.h), so through them the rays never fire.
//	get_sun() is the sun-occlusion term, and it is NOT get_luminocity(): the
//	latter is max(approximate) over ambient+hemi+sun colour, saturating in any
//	daylight, and is what the game reads for NPC vision (visual_memory_manager)
//	and the HUD lamp. Feeding it into o_sun was the standing divergence.
void CRender::apply_object(IRenderable* O)
{
	//	Shader Bus obj_ lanes: first, before every early-out, as dev-mt r4.h does -
	//	a null or ROS-less object still has to restore the lanes' defaults.
	RCache.bus_object.apply(O);
	if (!O || !O->renderable_ROS())
	{
		o_hotness_own = false;
		//	Restore the r5.h defaults rather than early-return: o_hemi, o_sun
		//	and o_hemi_cube are STICKY - the arm below is the only other writer
		//	- and every static drawn afterwards reads them through
		//	apply_lmaterial. On an early return the whole level is lit with the
		//	per-object occlusion of whichever dynamic happened to be drawn
		//	last, which is spatial-query iteration order. set_Object() brackets
		//	every dynamic draw with a null apply, so this one arm covers every
		//	caller.
		o_hemi = 0.75f * 0.08f;
		o_sun = 0.75f;
		const float sums[6] = {6.75194f, 10.11795f, 6.73050f, 6.75197f, 0.f, 6.73050f};
		for (int i = 0; i < 6; ++i)
			o_hemi_cube[i] = _max(sums[i] * ps_r2_dhemi_sky_scale, 1.f / 255.f);
		return;
	}

	CROS_impl& LT = *((CROS_impl*)O->renderable_ROS());
	LT.update_smooth(O);
	o_hemi = 0.75f * LT.get_hemi();
	o_sun = 0.75f * LT.get_sun();
	CopyMemory(o_hemi_cube, LT.get_hemi_cube(), sizeof(o_hemi_cube));
	//	R4's own two calls, same arm: per-object heat-vision/silencer-overheat
	//	terms. NOT sticky like o_hemi/o_sun/o_hemi_cube above - apply_lmaterial
	//	clears both on any material the object's own texture did not flag hot/
	//	glowing, so they never need a restore-on-null-O branch here.
	//	obj_hotness (Shader Bus) may replace the engine's value; `hotness` is
	//	in/out, and the return is true only for the object's own lane value.
	float hotness = O->GetHotness();
	o_hotness_own = ShaderBus::object_hotness(O->renderable.bus_values, hotness);
	RCache.hemi.set_hotness(hotness, O->GetTransparency(), 0.f, 0.f);
	RCache.hemi.set_glowing(sil_glow_color.x, sil_glow_color.y, sil_glow_color.z, O->GetGlowing());
}

//	5A-1: the ROS half of apply_object for a shadow caster (r__vk_smap_dyn_apply 1).
//	Same guarantee as apply_object's own downcast: ros_create makes every
//	ROS a CROS_impl.
static inline void r5_ros_pump(IRenderable* O)
{
	if (O)
		if (IRender_ObjectSpecific* r = O->renderable_ROS())
			static_cast<CROS_impl*>(r)->update_smooth(O);
}

//	Screen-area discard for dynamics, R4's gate verbatim.
//	R4 applies it in
//	r__dsgraph_build.cpp:CDSGraphManager::r_dsgraph_insert_dynamic - the leaf
//	every add_Dynamic default case falls into - as:
//	xform->transform_tiny(Center, pVisual->vis.sphere.P); float SSA =
//	CalcSSA(distSQ, Center, pVisual); // R*R / (dist_sq + EPS) if
//	(!(flags.test(eIgnoreOptimization) || (sh_d && sh_d->flags.bEmissive))) if
//	(SSA < r_ssaDISCARD) return;
//	R5's add_Dynamic has never had it, in any phase, so R5 was drawing dynamics
//	R4 discards as sub-pixel - the scene pass and, since the dynamic-shadow
//	walk landed, the sun walk too.
//	Hard cutoff, NOT the hash-weighted fade the flat static walk applies
//	(render_scene_flat): R4 has the gradient only in r_dsgraph_insert_STATIC.
//	Its dynamic insert is the plain comparison above, and a coin-flip fade on a
//	moving object would pop it in and out as it travels rather than as the
//	camera does.
//	Exemption is R4's, read off the dedicated E[4] element:
//	eIgnoreOptimization, and emissive materials, which are a handful of pixels
//	at range but are meant to be seen there.
static bool r5_ssa_discard_dynamic(dxRender_Visual* V, float distSQ)
{
	if (V->vis.sphere.R * V->vis.sphere.R / distSQ >= r_ssaDISCARD)
		return false;
	const ShaderElement* sh_d = V->shader ? V->shader->E[4]._get() : nullptr;
	return !(V->flags.test(IRenderVisualFlags::eIgnoreOptimization) ||
		(sh_d && sh_d->flags.bEmissive));
}

void CRender::add_Dynamic(IRenderVisual* piVisual, Fmatrix* xform)
{
	//	W5-D2: armed only inside render_scene_dynamic's renderable_Render under
	//	-dxdebug; otherwise a single bool test here and in the destructor.
	R5DynAddScope dyn_add_scope;
	if (!piVisual || !xform)
		return;

	dxRender_Visual* V = static_cast<dxRender_Visual*>(piVisual);
	if (!V)
		return;

	//	Sun-shadow walk. R4 keeps the two apart by giving each cascade its OWN
	//	dsgraph (r_sun_cascades.h's GMCascade) with its own bucket set, so a
	//	shadow capture can never file into the scene's lists; R5 draws
	//	immediately into one shared set of side lists, and the phase is what
	//	separates them here. Everything the scene pass DEFERS - distortion,
	//	self-illumination, the blended forward bucket - is scene-only: the
	//	lists are drained by passes that run long after this scope has closed,
	//	so an entry filed now would be drawn a second time with the wrong
	//	matrices, or dropped and leaked. The scope-mismatch instrument is muted
	//	for the same reason: the smap scope carries ZERO colour attachments
	//	(phase_smap_begin), so every shadow element with a pixel shader would
	//	trip it every window and say nothing true.
	const bool smap = (PHASE_SMAP == phase);

	//	$no_shadows content: R4 rejects it at every non-normal insertion path
	//	(r__dsgraph_build.cpp) - `!i_mask [fl_normal]
	//	&& eNoShadow`, i.e. any capture that is not the main scene pass. `smap`
	//	is that same condition for this walk: add_Dynamic only ever runs in
	//	PHASE_NORMAL (the scene) or PHASE_SMAP (a shadow cascade/spot/point
	//	capture), so `smap` alone reproduces R4's test here. FBasicVisual.cpp
	//	sets the flag for $no_shadows materials. Applies to every type this
	//	dispatch reaches (container or leaf), same as R4's own single check
	//	ahead of its switch.
	if (smap && V->flags.test(IRenderVisualFlags::eNoShadow))
		return;

	//	ESA_CamAttached script attachments push TRUE here while
	//	CActor::RenderCamAttached (Actor.cpp) walks them - set_CamAttached
	//	brackets exactly that loop, nested inside its own set_HUD(TRUE)/(FALSE)
	//	pair, so fl_cam reads TRUE for the whole subtree this call and its
	//	MT_HIERRARHY children draw. R4 stashes the same bit on the dsgraph item
	//	itself (i_mask[fl_cam], r__dsgraph_build.cpp) for the identical reason:
	//	cam-attached is a THIRD projection, not a flavour of HUD.
	const BOOL is_cam = i_mask[fl_cam];

	//	A particle group owns no geometry and no shader of its own - the
	//	drawable effects hang off its item list, so it has to be unwrapped
	//	before the shader test below or it returns having drawn nothing.
	//	r__dsgraph_build.cpp walks it identically, and under the same
	//	lock: the particle worker rebuilds items while the frame reads them.
	if (V->Type == MT_PARTICLE_GROUP)
	{
		PS::CParticleGroup* pG = (PS::CParticleGroup*)V->dcast_ParticleCustom();
		if (!pG)
			return;

		xrCriticalSectionGuard guard(&pG->onframe_lock);
		for (PS::CParticleGroup::SItem& I : pG->items)
		{
			add_Dynamic(I._effect, xform);
			for (dxRender_Visual* c : I._children_related)
				add_Dynamic(c, xform);
			for (dxRender_Visual* c : I._children_free)
				add_Dynamic(c, xform);
		}
		return;
	}

	//	Recurse into every child through
	//	add_Dynamic itself, exactly as R4's CDSGraphManager::add_Dynamic does
	//	(r__dsgraph_build.cpp for MT_HIERRARHY) - never a single flattened pass
	//	over H->children that reimplements the leaf draw inline. Re-entering
	//	add_Dynamic per child is what reaches every depth, not just one level:
	//	a grandchild hierarchy/skeleton nested inside a dynamic object's tree
	//	gets the SAME dispatch its parent got instead of being flattened away.
	//	It is also what preserves R4's leaf-only shader invariant: a container
	//	visual NEVER reaches rimp_select_sh_dynamic, which dereferences
	//	pVisual->shader unconditionally - R4's own default-case leaf insert
	//	does the same (VERIFY(shader), r__dsgraph_build.cpp) because only a
	//	leaf that fell through every container case reaches it. The previous
	//	single-level loop here called rimp_select_sh_dynamic on every immediate
	//	child without first checking child->shader, which crashed on a shader-
	//	less nested hierarchy/skeleton/LOD child and never visited a deeper
	//	drawable grandchild at all.
	if (V->Type == MT_HIERRARHY)
	{
		FHierrarhyVisual* H = static_cast<FHierrarhyVisual*>(V);
		for (IRenderVisual* rv : H->children)
			add_Dynamic(rv, xform);
		return;
	}

	//	Skeleton root: same recursive contract as MT_HIERRARHY.
	//	CalculateWallmarks mirrors R4's own gate exactly - i_mask[fl_normal],
	//	i.e. NOT this shadow-capture phase.
	if (V->Type == MT_SKELETON_ANIM || V->Type == MT_SKELETON_RIGID)
	{
		CKinematics* pV = static_cast<CKinematics*>(V);
		//	m_lod proxy substitution, R4's verbatim: a distant skinned model
		//	swaps its full skeleton for a cheaper static proxy visual below
		//	r_ssaLOD_A, measured against HALF the root sphere radius - R4's own
		//	comment: "assume dynamics never consume full sphere". R5 had been
		//	treating every skeleton like an ordinary hierarchy here, which
		//	drops R4's distant substitution entirely: full skeletal detail (and
		//	bone-matrix upload cost) at every distance.
		//	UI3D icons never substitute: R4 gates this on !get_UI3D() too.
		const bool ui3d = get_UI3D();
		BOOL use_lod = FALSE;
		if (pV->m_lod && !ui3d)
		{
			Fvector Tpos;
			xform->transform_tiny(Tpos, pV->vis.sphere.P);
			const float half_r = pV->vis.sphere.R * 0.5f;
			const float lod_ssa = half_r * half_r /
				(Device.vCameraPosition.distance_to_sqr(Tpos) + EPS);
			if (lod_ssa < r_ssaLOD_A)
				use_lod = TRUE;
		}
		if (use_lod)
		{
			add_Dynamic(pV->m_lod, xform);
		}
		else
		{
			//	CalculateWallmarks mirrors R4's own gate exactly -
			//	i_mask[fl_normal], i.e. NOT this shadow-capture phase; a UI3D
			//	icon is no world surface to mark. An icon's pose is computed
			//	here, exactly (R4's CalculateBones(TRUE)): nothing else ticks
			//	the skeleton of a CUI3dStatic model.
			//	A tagged object's pose is computed here too while the object mask runs (HUD-only
			//	tags excluded), and an object only the mask draws takes no wallmarks - R4's
			//	pair of gates, r__dsgraph_build.cpp.
			const bool bus_pose = !smap && (val_busTag & ~ShaderBus::hud_mask_bits) && r5_bus_mask_runs();
			if (ui3d || bus_pose)
				pV->CalculateBones(TRUE);
			if (!ui3d && !smap && !m_bus_mask_only)
				pV->CalculateWallmarks();
			for (IRenderVisual* rv : pV->children)
				add_Dynamic(rv, xform);
		}
		return;
	}

	//	Leaf. Everything that is not a particle group, a hierarchy or a
	//	skeleton root falls through to here - MT_LOD included, exactly as R4's
	//	own switch (r__dsgraph_build.cpp) has no MT_LOD case in add_Dynamic and
	//	lets it reach the `default:` leaf insert too. SSA-gated here, not at
	//	the top of this function, because this is where R4 reaches its gate: a
	//	leaf visual that owns geometry
	//	(CDSGraphManager::r_dsgraph_insert_dynamic). R4's add_Dynamic never
	//	tests a particle group, a hierarchy or a skeleton ROOT against SSA - it
	//	recurses and tests what it lands on - and testing a root here would
	//	have meant a model whose root sphere is stale or empty vanishing whole,
	//	which is a failure R4 cannot produce. R4's CalcSSA: ONE transformed
	//	sphere centre feeds both the selector and the ssa/LOD term, exactly as
	//	R4's `Fvector Center; xform->transform_tiny(Center,
	//	pVisual->vis.sphere.P); float SSA = CalcSSA(distSQ, Center, pVisual);`
	//	computes it once and threads the same distSQ through
	//	rimp_select_sh_dynamic and the queue record. The previous code read
	//	`xform->c` - the raw translation column, not the transformed sphere
	//	centre, and missing R4's `+ EPS` term - for distSQ and fed THAT to
	//	rimp_select_sh_dynamic, while separately computing the correct
	//	transformed centre only for ssa/LOD a few lines below: an off-centre
	//	mesh, or one whose xform carries rotation ahead of translation, picked
	//	its detail element off the wrong distance while its LOD curve read the
	//	right one. r5_ssa_discard_dynamic below now takes this same distSQ as
	//	a parameter instead of recomputing its own copy of the centre/distance
	//	transform, so this remains the only transform in this leaf.
	Fvector center;
	xform->transform_tiny(center, V->vis.sphere.P);
	const float distSQ = Device.vCameraPosition.distance_to_sqr(center) + EPS;
	//	First: an icon must never fall through to the immediate draw below, which
	//	would put it into the bound target under the world camera.
	if (get_UI3D())
	{
		queue_ui3d_icon(V, *xform, distSQ);
		return;
	}
	if (V->shader && !r5_ssa_discard_dynamic(V, distSQ))
	{
		ShaderElement* E = rimp_select_sh_dynamic(V, distSQ);
		const float ssa = V->vis.sphere.R * V->vis.sphere.R / distSQ;
		//	An object the game does not draw goes to the shader bus object mask alone (R4's
		//	bus_mask_only insert, after its SSA discard): listed for the coverage redraw, never drawn.
		if (m_bus_mask_only)
		{
			if (E)
				r5_bus_mask_hidden_add(V, E, *xform, val_pObject, calcLOD(ssa, V->vis.sphere.R), val_fCustomFOV,
				                       val_busTag);
			return;
		}
		//	3DSS (3D Shader Scopes) routing - R4's r__dsgraph_build.cpp switch
		//	on SH->flags.iScopeLense, reached right after R4 selects its own
		//	`sh` and BEFORE distortion/emissive/wallmark/ priority/strict-B2F
		//	routing - a nonzero case returns immediately in R4 and must never
		//	reach m_forward here either. R5-local queues (r5.h's
		//	ScopeLenseEntry, beside ForwardEntry) stand in for R4's
		//	mapHUD/mapScopeHUD/mapScopeHUDSorted; drained by render_scope_hud()
		//	(types 1/2, R5P_hud block) and render_ScopeSorted() (type 3,
		//	phase_3DSSReticle's call site) respectively. Routed only while
		//	scope_3D_fake_enabled is on. With it OFF, R5 has no zwrite/reticle
		//	pass, so types 2 and 3 are swallowed here - R4 would draw them as
		//	scope geometry, and they must never surface as stray HUD geometry.
		//	Type 1 falls through to the ordinary HUD draw, as R4's mapHUD does.
		//	Restricted to `m_in_hud` too - every deployed 3DSS lens shader
		//	lives on a HUD weapon scope mesh (scopelense() is only ever called
		//	from the 410-3DSS shader corpus's models_scope_*.s files), matching
		//	the survey's own "for HUD elements" framing; add_Dynamic's smap walk
		//	never sets m_in_hud, so this switch is already excluded from shadow
		//	passes.
		if (m_in_hud && E && E->flags.iScopeLense)
		{
			if (!scope_3D_fake_enabled)
			{
				if (E->flags.iScopeLense != 1)
					return;
			}
			else
			{
				switch (E->flags.iScopeLense)
				{
				case 1: // back lens - R4's mapHUD.emplace_back(EPS, SSA, ...): front-pinned
					m_scope_back.push_back({V, E, *xform, val_pObject, EPS, ssa, true, val_fCustomFOV});
					return;
				case 2: // zwrite lens - R4's mapScopeHUD.emplace_back(distSQ, SSA, ...): ascending
					m_scope_zwrite.push_back({V, E, *xform, val_pObject, distSQ, ssa, false, val_fCustomFOV});
					return;
				case 3: // reticle - R4's mapScopeHUDSorted.emplace_back(distSQ, SSA, ...): strict B2F
					m_scope_reticle.push_back({V, E, *xform, val_pObject, distSQ, ssa, false, val_fCustomFOV});
					return;
				default:
					break;
				}
			}
		}
		//	E[4] is the dedicated distortion element (Shader.h), not the
		//	selected element which writes colour. Pushing the selected
		//	element was what made the red-dot lens warp: the combine read
		//	its red channel as a horizontal offset instead of E[4]'s
		//	encoded depth. The guard matches the static walk.
		//	m_particles_draining: see render_scene_particles - the stash lists
		//	are already drained, a push here is a dead entry.
		if (!smap && !m_particles_draining && o.distortion_enabled)
		{
			ShaderElement* Ed = &*V->shader->E[4];
			if (Ed && Ed->flags.bDistort)
				m_distort.push_back({V, Ed, *xform, m_in_hud, val_pObject, TRUE, distSQ, val_fCustomFOV});
		}
		//	afterupscaling(true) shaders (SSS24 reflex reticles, PDA overlay), R4's
		//	r__dsgraph_build.cpp arm: past the lens switch and the distortion push,
		//	before the emissive/HUD/priority routing, and it returns. Under
		//	o.ssfx_core the entry is drawn once, after TAA, by
		//	CRenderTarget::phase_ssfx_afterupscaling; without it R4 never drains
		//	the queue, so the ordinary routing below keeps drawing the element.
		if (!smap && !m_particles_draining && o.ssfx_core && E && E->flags.afterUpscaling)
		{
			m_after_upscaling.push_back({V, E, *xform, val_pObject, EPS, ssa, false});
			return;
		}
		//	Self-illumination, same contract as the static walk: the selected
		//	element's flag selects, E[4] renders, the visual keeps drawing
		//	normally.
		//
		//	The gate is R4's, arm for arm (r__dsgraph_build.cpp, add_dynamic):
		//	on the HUD path BOTH branches file emissive - the strict-B2F one
		//	and the plain one - into mapHUDSorted.Emissive; only off the HUD
		//	does the strict-B2F return fire before the emissive arm is
		//	reached. Hence `m_in_hud ||` rather than a flat !bStrictB2F.
		//
		//	The old `!m_in_hud` here was wrong, and so was the comment that
		//	justified it: HUD emissive is NOT bloom-only on R4.
		//	CDSGraphManager::r_dsgraph_render_emissive draws
		//	mapHUDSorted.Emissive unconditionally, and R4's DEFER_SELF_ILLUM
		//	block (r4_R_render.cpp) calls it into the light accumulator every
		//	frame; the second, bloom-only call into rt_ssfx_bloom_emissive is
		//	an EXTRA pass gated on o.ssfx_bloom, not the only one. Dropping
		//	HUD emissive cost the illuminated reticles and sight inserts
		//	their glow in first person.
		if (!smap && !m_particles_draining && E && E->flags.bEmissive && (m_in_hud || !E->flags.bStrictB2F))
		{
			ShaderElement* Ee = &*V->shader->E[4];
			if (Ee)
			{
				//	R4's cam-attached emissive bucket,
				//	mapCamAttachedSorted.Emissive, is filled at
				//	r__dsgraph_build.cpp/ but never drawn -
				//	r_dsgraph_render_emissive drains only static, dynamic and
				//	mapHUDSorted.Emissive; a whole-tree grep for
				//	`mapCamAttached` returns four fills and two renders, and
				//	neither render is this one. Parity is therefore "R5 also
				//	does not draw them": the entry still lands in this single
				//	m_emissive vector (there is no separate bucket to route it
				//	into) and still counts toward m_emissive_collected, but
				//	render_scene_emissive excludes em.cam from both hud_pass
				//	draws below, so it is never rendered - see the exclusion
				//	comment there.
				m_emissive.push_back({V, Ee, *xform, m_in_hud, is_cam, val_pObject, ssa, val_fCustomFOV});
			}
		}
		//	Blended geometry is held for the forward pass, which draws after
		//	the composite into the LDR image (phase_forward_begin) where slot 0
		//	is the colour buffer rather than rt_Position. Particles are EXEMPT,
		//	exactly as R4 exempts them: its insert gate reads
		//	`sh->flags.bStrictB2F && !pVisual->dcast_ParticleCustom()`
		//	(r__dsgraph_build.cpp), so a particle whose shader asks for strict
		//	sorting still falls through to the per-priority bucket that
		//	render_forward draws. Without the exemption R5 loses the draw
		//	outright: the only caller that reaches here with a particle is
		//	render_scene_particles, which runs AFTER render_scene_forward has
		//	drained and cleared m_forward, and render_scene_flat clears the
		//	list again at the top of the next frame - so the entry is never
		//	drawn by anyone. That is why shell casings were absent while muzzle
		//	flash and campfire smoke were not: the shell effects compile
		//	against the `particles\blend` blender, one of only two particle
		//	blenders in the shipped shaders.xr with Strict sorting set (the
		//	other is `particles\xblend`; add, alpha_add, set, dark, xadd and
		//	xdistort all clear it). Dropping through to the else arm draws the
		//	particle where R5 means it to draw - inside render_scene_particles'
		//	forward scope, R4's slot for the same set. Under a shadow capture
		//	this bucket is R4's bForward_Shadows set, and every light class
		//	sends it through a second translucent pass: the sun via
		//	phase_smap_direct_tsh + r_dsgraph_render_sorted (R_sun.cpp), a
		//	local light via transluent=TRUE + phase_smap_spot_tsh + the same
		//	sorted drain (lights_render.cpp). m_smap_tsh is that counterpart
		//	for both - the sun drains it inline per cascade, spot and point
		//	through drain_smap_tsh. Still never m_forward under smap: that
		//	list drains post-composite under the SCENE's matrices, not this
		//	capture's, so an entry parked there would draw in the wrong place
		//	or too late.
		//	Computed once: reused by the strict and priority forward-vs-
		//	deferred routing below, and by the immediate G-buffer draw's own
		//	scope-mismatch classification further down.
		const bool is_particle = (V->dcast_ParticleCustom() != nullptr);
		if (E && E->flags.bStrictB2F && !is_particle)
		{
			if (!smap)
			{
				m_forward.push_back({V, E, *xform, m_in_hud, is_cam, val_pObject, ssa, val_busTag, val_fCustomFOV});
			}
			else
			{
				//	Two independent halves of R4's bForward_Shadows, both
				//	unconditional under a capture: the flag records that this
				//	walk SAW a translucent caster - render_spot_smap/
				//	render_point_smap read it for the accumulation-time
				//	SE_L_TRANSLUENT pick - and the collect arm is what gives
				//	the depth map the caster itself. Observation stays
				//	independent of arming so the element pick cannot change
				//	with it.
				m_smap_dyn_forward_seen = true;
				if (m_smap_tsh_collect)
					m_smap_tsh.push_back({V, E, *xform, distSQ, val_pObject});
			}
		}
		else if (E && !is_particle && (E->flags.iPriority / 2 != 0))
		{
			//	Non-strict forward-priority element (e.g. water, compiled
			//	sorting(2, false)): R4's insert gate keys the deferred-vs-
			//	forward split on iPriority/2 before it ever looks at
			//	bStrictB2F, so this class defers to the post-composite
			//	forward pass same as a strict one. Both R4 tsh phases drain
			//	graph(1) (this priority bucket) and the strict-sorted bucket
			//	TOGETHER under the same translucent draw state, so under a
			//	shadow capture this class shares the strict branch's
			//	m_smap_tsh stand-in - same payload, same sort - rather than a
			//	separate bucket.
			if (!smap)
			{
				m_forward.push_back({V, E, *xform, m_in_hud, is_cam, val_pObject, ssa, val_busTag, val_fCustomFOV});
			}
			//	Same two halves as the strict-B2F branch above, for this
			//	non-strict forward-priority class.
			else
			{
				m_smap_dyn_forward_seen = true;
				if (m_smap_tsh_collect)
					m_smap_tsh.push_back({V, E, *xform, distSQ, val_pObject});
			}
		}
		else if (E)
		{
			//	R4's wallmark gate: reached only here, past the strict-B2F
			//	return above - R4's own line order is strict-B2F first (returns
			//	before this gate exists), wmark second, so a shader combining
			//	both goes to the forward list, never to m_wmarks. Never under
			//	HUD either: R4's HUD branch returns before its own function
			//	ever reaches this gate, so wallmark-flagged HUD geometry draws
			//	as ordinary HUD, not through Wmark - `is_cam` implies
			//	`m_in_hud` (CActor::RenderCamAttached brackets it inside its
			//	own set_HUD(TRUE)), so `!m_in_hud` alone excludes both cam and
			//	plain HUD the same way R4's control flow does. A match files
			//	into m_wmarks and skips the ordinary draw entirely, exactly
			//	like the static walk's own wmark arm (render_scene_flat) and
			//	R4's `return` at.
			if (!smap && !m_in_hud && E->flags.bWmark)
			{
				m_wmarks.push_back({V, E, *xform, TRUE, distSQ});
			}
			//	A non- strict-B2F cam-attached visual used to draw here too,
			//	under whatever projection was active when add_Dynamic ran -
			//	HUD, inside g_hud->Render_Last's CHudInitializer(true) bracket
			//	- where R4 draws the equivalent plain bucket, mapCamAttached,
			//	under the CAM projection. Deferred into the same list the
			//	strict-B2F cam arm above already uses - ForwardEntry's cam flag
			//	- and drawn by render_scene_forward's own plain-cam bucket
			//	instead of here. `!smap` guards it exactly like the strict-B2F
			//	arm above: cam-attached is a HUD-time-only draw
			//	(CActor::RenderCamAttached only runs there), but if it were
			//	ever reached mid-smap, m_forward drains post-composite under
			//	the SCENE's matrices, not this cascade's - see the forward-
			//	bucket comment above for why that bucket must never see smap
			//	entries.
			else if (!smap && is_cam)
			{
				m_forward.push_back({V, E, *xform, m_in_hud, is_cam, val_pObject, ssa, val_busTag, val_fCustomFOV});
			}
			else
			{
				//	R4's HUDMask (r__dsgraph_build.cpp, `#if RENDER==R_R4`, filed with
				//	mapHUD for non-cam-attached HUD geometry; custom-FOV attachments
				//	leave through mapCustomFOV before this arm): the same entry is
				//	redrawn without jitter by the full-resolution HUD pass. R4 never
				//	files the back lens (iScopeLense 1) there: its switch returns first,
				//	and the drain skips it too. With the 3DSS cvar on the switch above
				//	already took it, so this only matters with the cvar off.
				if (o.ssfx_core && m_in_hud && val_fCustomFOV == 0.f && E->flags.iScopeLense != 1)
					m_hud_mask.push_back({V, E, *xform, val_pObject, distSQ, ssa, false});
				//	FUNCTIONAL PARITY fix (Sol finding 6): R4's plain mapHUD.
				//	emplace_back(distSQ,...) arm - the SAME container the
				//	type-1 back-lens arm above shares as mapHUD's EPS-keyed
				//	entry. Collect into m_scope_back instead of drawing
				//	immediately here so this entry and any type-1 lens entry
				//	this frame sort into ONE ascending sortKey order and drain
				//	together in render_scope_hud() - R4's single
				//	r_dsgraph_render_graph_sorted(mapHUD) call, not an
				//	immediate draw here plus a separate later one. EPS is many
				//	orders of magnitude below any real distSQ, so a lens entry
				//	still sorts ahead of ordinary HUD geometry in that shared
				//	drain, matching R4's own order: lens back plate first,
				//	weapon body/hands over it - the deployed
				//	models_scope_back.s zero/one blend + unconditional stencil
				//	replace makes that order semantic, not cosmetic. Only while
				//	m_in_hud AND armed - R4's mapHUD only ever holds HUD-
				//	flagged entries (i_mask[fl_hud], r__dsgraph_build.cpp), and
				//	a type-1 lens is only ever reached through this same
				//	m_in_hud-gated switch (that switch's own comment, above).
				//	Off-cvar or outside m_in_hud, this arm is never taken - the
				//	pass loop below runs exactly as before, byte-identical, for
				//	both the ordinary scene-dynamic walk and the smap walk.
				if (scope_3D_fake_enabled && m_in_hud)
				{
					//	The mask redraw of this plain HUD entry (the lens entries above carry no tag)
					if (r5_bus_mask_wants(true, val_busTag))
						r5_bus_mask_capture(R5_BUSMASK_HUD, V, E, *xform, val_pObject, calcLOD(ssa, V->vis.sphere.R),
						                    val_fCustomFOV, val_busTag);
					m_scope_back.push_back({V, E, *xform, val_pObject, distSQ, ssa, false, val_fCustomFOV});
				}
				else
				{
					//	Reached only by priority-0 content and by particles
					//	(exempt above): forward_class stays false here under
					//	correct routing - it is a live regression check on the
					//	split above, not an expected true outcome. See
					//	r5_report_scope_mismatch's own header comment.
					const bool forward_class = !is_particle && (E->flags.iPriority / 2 != 0);
					//	Shader bus object mask: a tagged opaque draw is recorded for the replay into
					//	the mask targets (r5_bus_mask.h); a HUD draw replays inside the HUD bracket.
					//	Not under a shadow capture; a forward-class particle drains after the replay
					//	site.
					if (!smap && !m_particles_draining && r5_bus_mask_wants(m_in_hud, val_busTag))
						r5_bus_mask_capture(m_in_hud ? R5_BUSMASK_HUD : R5_BUSMASK_WORLD, V, E, *xform, val_pObject,
						                    calcLOD(ssa, V->vis.sphere.R), val_fCustomFOV, val_busTag);
					//	A forward-class particle (drained by render_scene_particles) redraws into the
					//	particle target; a HUD particle takes no tag.
					if (m_particles_draining && is_particle && r5_bus_mask_wants_particle(val_busTag) &&
					    !V->dcast_ParticleCustom()->GetHudMode())
						r5_bus_mask_capture(R5_BUSMASK_PARTICLE, V, E, *xform, val_pObject,
						                    calcLOD(ssa, V->vis.sphere.R), val_fCustomFOV, val_busTag);
					//	R4 files dynamic visuals into mapDynamicPasses per pass and
					//	renders every pass bucket (r__dsgraph_build.cpp,
					//	r__dsgraph_render.cpp); drawing all passes here is the
					//	immediate-mode equivalent. Null passes are skipped the same
					//	way, so a draw cannot go out with stale state.
					for (u32 iPass = 0; iPass < E->passes.size(); ++iPass)
					{
						if (E->passes[iPass] == nullptr)
							continue;
						if (!smap && RenderDebug::Enabled())
							r5_report_scope_mismatch(E->passes[iPass]->ps._get(), r5_staged_color_count(), forward_class);
						//	World before element - see render_scene_distort for why that
						//	order is load-bearing. Do not re-swap these two lines.
						//	The object's own field of view (val_fCustomFOV, set by a
						//	script attachment), set before the element so its table
						//	captures the custom projection. R4 draws a HUD entry from
						//	mapCustomFOV inside the HUD bracket (near range already
						//	held) and a world entry through the queue-0 packet draw,
						//	which takes the near range itself. Never under a shadow
						//	capture, whose projection is the light's.
						CCustomFOVInitializer fov_projection(smap ? 0.f : val_fCustomFOV, !m_in_hud);
						RCache.set_xform_world(*xform);
						RCache.set_Element(E, iPass);
						//	W5-D2: apply_object (the ROS pump) timed on its own while
						//	render_scene_dynamic has the probe armed.
						const u64 dyn_apply_t0 = s_dyn_probe.on ? CPU::QPC() : 0;
						//	5A-0b: the same two calls timed separately for the shadow-caster capture.
						const bool smap_probe = smap && RenderDebug::Enabled();
						const u64 smap_t0 = smap_probe ? CPU::QPC() : 0;
						//	5A-1 (wave5a §2.3): a shadow caster skips apply_lmaterial
						//	(its outputs are dead for shadow element shaders) and, in
						//	mode 2, apply_object too. Mode 1 keeps the ROS pump -
						//	update_smooth feeds get_luminocity() and rain for casters
						//	outside the camera frustum - so it is never skipped.
						const bool smap_full = !smap || r__vk_smap_dyn_apply == 0;
						if (smap_full)
						{
							apply_object(val_pObject);
						}
						else
						{
							//	apply_object's first act, kept: the obj_ lanes of
							//	this element's table and the drawn-object pointer
							//	(particle tint) must follow the caster, or they
							//	carry the previous draw's values.
							RCache.bus_object.apply(val_pObject);
							if (r__vk_smap_dyn_apply == 1)
								r5_ros_pump(val_pObject);
						}
						if (s_dyn_probe.on)
							s_dyn_probe.apply_ticks += CPU::QPC() - dyn_apply_t0;
						const u64 smap_t1 = smap_probe ? CPU::QPC() : 0;
						if (smap_full)
							apply_lmaterial();
						if (smap_probe)
						{
							s_smap_dyn_apply.obj_ticks += smap_t1 - smap_t0;
							if (smap_full)
								s_smap_dyn_apply.lmat_ticks += CPU::QPC() - smap_t1;
							++s_smap_dyn_apply.calls;
						}
						{
							const float LOD = calcLOD(ssa, V->vis.sphere.R);
							set_LOD(LOD);
							//	Dynamic immediate admitted draw, stamped right
							//	before Render() below. This loop is shared with
							//	render_smap_dynamic's caster capture
							//	(smap==true) too - a shadow caster is still
							//	admitted work sampling E->passes[iPass]->T
							//	(e.g. an alpha-test shadow shader's diffuse
							//	texture), so it is touched exactly like the
							//	normal scene draw rather than carved out; no
							//	HUD projection is active during a shadow
							//	capture, so the HUD flag naturally stays off
							//	there. `ssa` is the identical value that just
							//	fed calcLOD above.
							r5_vk_demand_touch_pass(E->passes[iPass]._get(), ssa,
							    r5_vk_demand_flags_for(V, E) | (m_in_hud ? vkDemandHUD : 0),
							    V->Type == MT_PARTICLE_EFFECT ? EVkDemandPath::Particles : EVkDemandPath::Dynamic);
							V->Render(LOD);
						}
						if (smap)
						{
							++m_smap_dyn_draws;
							if (RenderDebug::Enabled())
								++s_smap_dyn_apply.draws;
						}
					}
				}
			}
		}
	}

	//	A leaf that reached add_Dynamic and drew nothing: no shader at all, or
	//	the shader's selected element came back null. An SSA-discarded leaf is
	//	NOT part of this population - the discard returns before the draw block
	//	above but still selects an element here - and the census below has to
	//	sum to the shared table's tally for the same key, so the two must not
	//	be conflated. Containers never reach this point (both recurse-and-
	//	return above), so there is no "or its children drew nothing" lookahead
	//	left to do: a container with an empty children list simply recursed
	//	zero times, exactly as R4's add_Dynamic does for the same input.
	//	Particle emitters (MT_PARTICLE_EFFECT) are not gated out - a one-shot
	//	effect is legitimately empty at collect time because its particles
	//	spawn later, while one that never draws is invisible content, and only
	//	the type histogram below separates those two populations.
	//
	//	Two bounded lines, one sink: the per-leaf warning is budgeted at 8
	//	through the shared report table (r5_report_once, keyed by the message)
	//	so a level transition re-arms it rather than a private static that
	//	fills during the loading screen and goes permanently silent; the census
	//	line carries the WHOLE population - both reasons plus the type
	//	histogram, cumulative since level load - at one line per 10s window,
	//	and only while that population is still growing. The two reason
	//	counters SUM to the tally r5_report_dump prints for the same key, which
	//	is the point: every occurrence past the 8-line print budget stays
	//	attributable by reason and by visual type instead of anonymous.
	//
	//	A leaf whose only element is a drawable distortion one (E[4], see
	//	r5_drawable_distort_element) is not part of this population either:
	//	it has no colour element by design, is filed into the distort pass at
	//	classification (r5_route_particle_item, or this function's own push
	//	above), and R4's insert drops its null colour element silently just
	//	the same. Counting it flagged every frame of every heat-haze particle
	//	in view as invisible content; the log's "particle" column was this
	//	population, not missing shaders.
	//
	//	`!smap` is a deliberate exclusion, not an oversight. Under a capture
	//	rimp_select_sh_dynamic selects E[SE_R2_SHADOW], and a forward-rendered
	//	material has none: blender_deffer_model.cpp and Blender_Model_EbB.cpp
	//	both skip that element for any oBlend/oStrictSorting material, and
	//	CResourceManager::_CreateElement returns 0 for an empty pass list. All
	//	three compile unchanged into R4 and R5, and R4's own leaf insert drops
	//	the same null silently in every phase - a null shadow element is the
	//	routine outcome for a translucent attachment, not a gap either renderer
	//	closes. A leaf with no element in the actual SCENE pass is invisible
	//	content, which is what this report exists to catch.
	if (!smap && RenderDebug::Enabled())
	{
		const bool no_shader = V->shader == nullptr;
		const bool no_element = !no_shader && rimp_select_sh_dynamic(V, distSQ) == nullptr &&
		    r5_drawable_distort_element(V) == nullptr;
		if (no_shader || no_element)
		{
			if (no_shader)
				++m_dyn_gap_no_shader;
			else
				++m_dyn_gap_no_element;
			//	Bounds-checked rather than assumed: the histogram is sized
			//	like m_prof_type, and a visual type past the enum would
			//	otherwise write past it. Such a leaf still counts in the
			//	reason totals and lands in the line's `other` column.
			if (u32(V->Type) < 16)
				++m_dyn_gap_type[V->Type];
			if (r5_report_once("VK add_Dynamic: nothing drawn", 8))
			{
				VkLog(ELogCategory::Gap, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK add_Dynamic: visual type %u, shader %s - nothing drawn",
				    u32(V->Type), V->shader ? "present" : "null");
			}
			if (r5_throttled(m_dyn_gap_next, 10000))
			{
				const u32 total = m_dyn_gap_no_shader + m_dyn_gap_no_element;
				//	`other` closes the histogram against the reason totals:
				//	the two must agree, so a type this line does not name
				//	(or one past the histogram) is still counted rather than
				//	silently dropped.
				const u32 listed = m_dyn_gap_type[MT_NORMAL] + m_dyn_gap_type[MT_PROGRESSIVE] +
				    m_dyn_gap_type[MT_SKELETON_GEOMDEF_ST] + m_dyn_gap_type[MT_SKELETON_GEOMDEF_PM] +
				    m_dyn_gap_type[MT_LOD] + m_dyn_gap_type[MT_TREE_ST] + m_dyn_gap_type[MT_TREE_PM] +
				    m_dyn_gap_type[MT_PARTICLE_EFFECT] + m_dyn_gap_type[MT_3DFLUIDVOLUME];
				VkLog(ELogCategory::Gap, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK add_Dynamic gap: %u nothing-drawn since level load (no shader %u, "
				    "element null %u) | by type - normal %u, progressive %u, skeleton_st %u, "
				    "skeleton_pm %u, lod %u, tree_st %u, tree_pm %u, particle %u, fluid %u, other %u",
				    total, m_dyn_gap_no_shader, m_dyn_gap_no_element,
				    m_dyn_gap_type[MT_NORMAL], m_dyn_gap_type[MT_PROGRESSIVE],
				    m_dyn_gap_type[MT_SKELETON_GEOMDEF_ST], m_dyn_gap_type[MT_SKELETON_GEOMDEF_PM],
				    m_dyn_gap_type[MT_LOD], m_dyn_gap_type[MT_TREE_ST], m_dyn_gap_type[MT_TREE_PM],
				    m_dyn_gap_type[MT_PARTICLE_EFFECT], m_dyn_gap_type[MT_3DFLUIDVOLUME],
				    total - listed);
			}
		}
	}
}

//	R4's icon classification and SSA test (r_dsgraph_insert_dynamic), which sit
//	outside the world's HOM culling.
void CRender::queue_ui3d_icon(dxRender_Visual* visual, const Fmatrix& xform, float distSQ)
{
	if (!visual->shader)
		return;
	if (visual->vis.sphere.R / distSQ <= r_ssaDISCARD)
		return;
	ShaderElement* element = rimp_select_sh_dynamic(visual, distSQ);
	if (!element)
		return;
	//	A strict back-to-front icon draws with this element itself, so it must
	//	own a first pass for set_Element to bind.
	ShaderElement* material = element->flags.bStrictB2F ? element : nullptr;
	if (material && (material->passes.empty() || !material->passes[0]))
		return;
	m_ui3d_queue.push_back({visual, xform, distSQ, material});
}

//	Per-pass state that RenderUI3DDirect borrows from the scene and gives back:
//	the icon camera, and the colour/depth set the icons draw into.
class R5Ui3dPass
{
public:
	//	bind_target false: the caller has already bound the colour/depth set
	//	(the icon atlas), only the icon camera is borrowed.
	explicit R5Ui3dPass(CRenderTarget& target, bool bind_target = true)
	    : m_target(target),
	      m_world(RCache.get_xform_world()),
	      m_view(RCache.get_xform_view()),
	      m_project(RCache.get_xform_project()),
	      m_full(Device.mFullTransform),
	      m_bind_target(bind_target)
	{
		Device.mFullTransform = Device.mFullTransform3DIcons;
		RCache.set_xform_view(Device.mView);
		RCache.set_xform_project(Device.mProject3DIcons);
		if (m_bind_target)
			m_previous_target = m_target.ui3d_begin();
	}
	~R5Ui3dPass()
	{
		if (m_bind_target)
			m_target.ui3d_end(m_previous_target);
		Device.mFullTransform = m_full;
		RCache.set_xform_world(m_world);
		RCache.set_xform_view(m_view);
		RCache.set_xform_project(m_project);
	}
	R5Ui3dPass(const R5Ui3dPass&) = delete;
	R5Ui3dPass& operator=(const R5Ui3dPass&) = delete;

private:
	CRenderTarget& m_target;
	const Fmatrix m_world, m_view, m_project, m_full;
	const bool m_bind_target;
	CRenderTarget::Ui3dBindings m_previous_target;
};

//	Plain icons first, strict back-to-front materials last (R4 draws
//	mapUI3DSorted after mapUI3D); each group far to near.
template <class IconQueue>
static void r5_sort_ui3d_queue(IconQueue& queue)
{
	const auto far_first = [](const auto& a, const auto& b) { return a.distSQ > b.distSQ; };
	const auto materials_begin =
	    std::stable_partition(queue.begin(), queue.end(), [](const auto& icon) { return !icon.material; });
	std::sort(queue.begin(), materials_begin, far_first);
	std::sort(materials_begin, queue.end(), far_first);
}

//	Binds the visual's own textures under the "ui_icons" element of its
//	skinning mode. False when this visual cannot be drawn as an icon.
static bool r5_bind_ui_icons_shader(CRenderTarget& target, dxRender_Visual* visual)
{
	if (visual->skinning < -1 || visual->skinning > 4)
		return false;
	Shader* icons = target.ui_icons_shader(visual->skinning);
	ShaderElement* own = visual->shader->E[0]._get();
	if (!icons || !own || own->passes.empty() || !own->passes[0])
		return false;
	RCache.set_Shader(icons);
	RCache.set_Textures(own->passes[0]->T);
	return true;
}

void CRender::draw_ui3d_icon(const Ui3dIcon& icon)
{
	dxRender_Visual* visual = icon.visual;
	const float ssa = visual->vis.sphere.R * visual->vis.sphere.R / icon.distSQ;
	//	World before element, see render_scene_distort.
	RCache.set_xform_world(icon.xform);
	if (icon.material)
		RCache.set_Element(icon.material);
	else if (!r5_bind_ui_icons_shader(*Target, visual))
		return;
	apply_object(nullptr);
	apply_lmaterial();
	ShaderElement* drawn = icon.material ? icon.material : visual->shader->E[0]._get();
	r5_vk_demand_touch_element0(drawn, ssa, r5_vk_demand_flags_for(visual, drawn), EVkDemandPath::Dynamic);
	visual->Render(icon.material ? calcLOD(ssa, visual->vis.sphere.R) : 0.f);
}

void CRender::RenderUI3DDirect()
{
	if (m_ui3d_queue.empty())
		return;
	//	Without a recording frame (minimized/skipped) the scope switch is a
	//	no-op, and ui3d_begin's depth-clear latch would leak into the next
	//	unrelated pass.
	if (Target && Target->Valid() && FrameLoopVK.m_frame_valid)
	{
		r5_sort_ui3d_queue(m_ui3d_queue);
		R5Ui3dPass pass(*Target);
		for (const Ui3dIcon& icon : m_ui3d_queue)
			draw_ui3d_icon(icon);
	}
	m_ui3d_queue.clear();
}

bool CRender::GetUI3DIconAtlasInfo(u32& width, u32& height, float& resolution)
{
	return r5_ui3d_atlas_info(width, height, resolution);
}

bool CRender::BeginUI3DIconAtlas()
{
	return Target && r5_ui3d_atlas_begin(*Target);
}

//	The atlas is one pass over every cell's queued icons (far to near, strict
//	back-to-front materials last), like R4's single r_dsgraph_render_ui_3d.
void CRender::EndUI3DIconAtlas()
{
	if (!r5_ui3d_atlas_active())
		return;
	if (r5_ui3d_atlas_bind())
	{
		r5_sort_ui3d_queue(m_ui3d_queue);
		R5Ui3dPass pass(*Target, false);
		for (const Ui3dIcon& icon : m_ui3d_queue)
			draw_ui3d_icon(icon);
	}
	m_ui3d_queue.clear();
	r5_ui3d_atlas_finish();
}

//	Only the main scene pass queues: R4's graphs for shadow captures leave the
//	normal mask off.
void CRender::add_RenderableUI(IRenderable* object)
{
	if (PHASE_NORMAL == phase)
		m_renderable_ui.push_back(object);
}

void CRender::render_renderable_ui()
{
	for (IRenderable* object : m_renderable_ui)
		object->renderable_RenderUI();
	m_renderable_ui.clear();
}

void CRender::drop_ui_queues()
{
	m_ui3d_queue.clear();
	m_renderable_ui.clear();
}

void CRender::set_Object(IRenderable* O)
{
	val_pObject = O;
	//	The object's live shader bus mask bits (R4's set_Object); one load while none is live.
	val_busTag = (O && g_r5_bus_live) ? r5_bus_mask_tag(O) : 0;
}

//	Screen-space-area discard threshold, in the units every ssa test in the
//	shared layer compares against. R4 computes it in R_calculate.cpp, which R5
//	does not compile - R5's own Calculate() (below) computes r_ssaDISCARD itself
//	and, camera-sector detection file also does; R5 still has no light database
//	for R_calculate.cpp's other job. The detail manager is R5's one consumer:
//	UpdateVisibleM rejects a blade whose projected area falls under this, and
//	left at zero nothing would ever be rejected, so every blade inside the
//	cache radius would be batched at any distance.
float r_ssaDISCARD = 0.f;

//	Screen-space-area thresholds for the MT_LOD billboard substitution, in the
//	same units as r_ssaDISCARD. R4 computes them in R_calculate.cpp, which R5
//	does not compile (R5's own Calculate() below computes these, and since the
//	camera-sector detect that file also does; R5 still has no light database).
//	Zero until the first frame, which the LOD arm reads as "never substitute";
//	recomputed in Calculate() below.
float r_ssaLOD_A = 0.f;
float r_ssaLOD_B = 0.f;
//	Progressive-mesh LOD band (r__dsgraph_render.cpp's calcLOD), same zero-
//	until-first-frame convention as r_ssaLOD_A/B above - calcLOD's clampr
//	denominator is (start - end), so both zero reads as "band degenerates to a
//	divide the clamp still bounds to [0,1]" until Calculate() runs once.
float r_ssaGLOD_start = 0.f;
float r_ssaGLOD_end = 0.f;

//	Screen-area denominator, R4's own global (R_calculate.cpp). R1 and R4 each
//	define it in their own translation unit; R5 compiles neither, so this is
//	the R5 definition and there is no second definition to clash with.
float g_fSCREEN;

void CRender::Calculate()
{
	IRender_Target* T = getTarget();
	const float fov_factor = _sqr(90.f / Device.fFOV);
	g_fSCREEN = float(T->get_width() * T->get_height()) * fov_factor * (EPS_S + ps_r__LOD);
	r_ssaDISCARD = _sqr(ps_r__ssaDISCARD) / g_fSCREEN;
	//	The LOD thresholds come from the same R4 formula (R_calculate.cpp), so
	//	the substitution band scales with resolution exactly as it does there.
	r_ssaLOD_A = _sqr(ps_r2_ssaLOD_A / 3) / g_fSCREEN;
	r_ssaLOD_B = _sqr(ps_r2_ssaLOD_B / 3) / g_fSCREEN;
	//	The HQ/LQ element-switch distance and the parallax depth-texel scale.
	//	R4's formula verbatim; before this line R5 fixed the value at 50 m,
	//	which at 1080p is roughly a seventh of where R4 switches. Progressive-
	//	mesh LOD band: R4's own formula (R_calculate.cpp), verbatim. Feeds
	//	calcLOD (this file, mirrors r__dsgraph_render.cpp), which every leaf
	//	draw in the main static walk, the dynamic walk and the three shadow
	//	walks now calls before Visual::Render - see CRender::set_LOD's own
	//	comment block. r_ssaDONTSORT and r_ssaHZBvsTEX still feed a sorted-list
	//	path and an HZB path R5 does not link, so those two remain uncomputed.
	r_ssaGLOD_start = _sqr(ps_r__GLOD_ssa_start / 3) / g_fSCREEN;
	r_ssaGLOD_end = _sqr(ps_r__GLOD_ssa_end / 3) / g_fSCREEN;
	r_dtex_range = ps_r2_df_parallax_range * g_fSCREEN / (1024.f * 768.f);

	//	Camera-sector detection changes callback, R4's R_calculate.cpp timing
	//	verbatim - same place in Calculate(), same vLastCameraPos motion gate
	//	(skip detection entirely while the camera hasn't moved, so this can
	//	never run, let alone fire the callback, while stationary), same "null
	//	keeps last" rule so a probe that misses (e.g. a frame where the ray
	//	grazes nothing) doesn't blank the cache.
	//	detectLastSector/translateSector are r5_sectors.cpp; this is the first
	//	caller that drives them from the camera every frame rather than on-
	//	demand the way ISpatial.cpp and WallmarksEngine.cpp already do.
	if (!vLastCameraPos.similar(Device.vCameraPosition, EPS_S))
	{
		CSector_R5* pSector = static_cast<CSector_R5*>(detectLastSector(Device.vCameraPosition));
		if (pSector && pSector != pLastSector)
		{
			const int id = translateSector(pSector);
			g_pGamePersistent->OnSectorChanged(id);

			//	dxdebug: the exact edge OnSectorChanged fires on, not a
			//	separate poll, so this can never print more often than the
			//	callback itself does. Still wall-clock throttled like every
			//	other -dxdebug line in this file (r5.h's r5_throttled), in case
			//	of rapid flapping right on a portal seam.
			static u32 s_sector_next = 0;
			if (RenderDebug::Enabled() && r5_throttled(s_sector_next, 250))
				VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sector: camera in #%d", id);
		}

		if (!pSector)
			pSector = pLastSector;
		pLastSector = pSector;
		vLastCameraPos.set(Device.vCameraPosition);
	}
}

void CRender::Render()
{
	//	r5-only 3A-3/3A-4 console switches (lazy: Console exists by now).
	r5_register_walk_cvars();

	//	Whole-body span, kept OUTSIDE the exclusive nesting so it cannot be
	//	perturbed by it. The census sum is compared against this, and the
	//	difference is the honestly unattributed remainder - the value of the
	//	line rests on that residual being printed rather than absorbed.
	const u64 t_render0 = RenderDebug::Enabled() ? CPU::QPC() : 0;

	//	The frustum every visibility test reads, built exactly where R4 builds
	//	it (r4_R_render.cpp) - top of the render entry, ahead of the scene
	//	phase, because HOM and the dsgraph traverse will want it here too.
	//	render_scene_flat read ViewBase without anything ever writing it. A
	//	default-constructed CFrustum carries zero planes, so testSphere_dirty
	//	iterates nothing and returns TRUE for every sphere: the walk rejected
	//	nothing and offered all 14023 visible-list entries to the backend every
	//	frame on swamps. The failure was invisible in the obvious place - the
	//	cull counter read a healthy 0 rather than something absurd - and it
	//	also starved the constant ring, which is what dropped 5317 draws a
	//	frame. D1 investigation (CameraSync): verified this is NOT a camera-
	//	frame split between scene and light rendering. Device.mView/mProject/
	//	mFullTransform are written exactly once per frame, by
	//	CCameraManager::ApplyDevice BEFORE device.cpp's own "Matrices" block
	//	computes mFullTransform and calls SetCacheXform. Nothing writes
	//	Device.mView again before CRender::Render() runs (device.cpp
	//	seqRender.Process, same on_idle iteration) or at any point during it -
	//	every read of Device.mView/mProject/mFullTransform anywhere in this
	//	frame's render, cached or direct, observes the SAME bytes. R4 builds
	//	its own ViewBase from Device.mFullTransform at this identical point in
	//	its render entry, and R4's light passes explicitly rebind
	//	Device.mView/mProject at their own entry - R5's phase_accumulate does
	//	the same. The rebind is redundant in both renderers (the value never
	//	changed since device.cpp), not a staleness fix. The confirmed cookie
	//	one-frame lag and campfire shadow wedge are NOT this mechanism - see
	//	CascadeAnchor (sun/cascade fit) and torch_inertion (Torch.cpp,
	//	intentional direction smoothing, default on - disable to isolate) for
	//	the actual causes.
	ViewBase.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB + FRUSTUM_P_FAR);
	//	Latched HERE, not read fresh at End() time, because this is the exact
	//	point the contract's evidence names - Device. mFullTransform above
	//	already carries CCameraManager::ApplyDevice's SVP projection swap when
	//	Device.m_SecondViewport.IsSVPFrame() is true. IsSVPFrame() itself is
	//	stable for the rest of this frame (it depends only on Device.dwFrame
	//	and the weapon-driven isActive/frameDelay state, neither of which this
	//	renderer changes), so one latch here is equivalent to re- checking it
	//	at End() and gives CRenderDeviceRenderR5::End() (r5_stubs.cpp) a single
	//	source of truth instead of a second direct Device read.
	m_svp_frame = Device.m_SecondViewport.IsSVPFrame();

	//	Shader bus object masks: this Render's latch of the live bits (R4's top of Render()).
	r5_bus_mask_frame(m_svp_frame);

	//	ContractReview2 finding 1 / r4_R_render.cpp's _menu_pp branch: R4 skips
	//	its ENTIRE scene pipeline whenever the PPUI overlay is up (pause menu
	//	in-level, or the main menu) and draws only render_menu(). R5 had no
	//	equivalent - it ran the full G-buffer/lighting/forward/ bloom/blur/SMAA
	//	pass and the whole phase_pp_chain every frame regardless, only skipping
	//	the duplicate in-level OnRenderPPUI_main call further down
	//	(ppui_drawn). The final image was already correct either way - the
	//	tail's menu compositor opaquely overwrites whatever the scene drew - so
	//	the gap was cost only, paid on every paused frame. Implemented as a
	//	FALL-THROUGH gate on the existing scene work, not a second early
	//	return: the tail below (menu compositor, retain cadence, phase census -
	//	all unchanged by this port) already has everything a menu-only frame
	//	needs, and is already reached unconditionally once the scene block is
	//	skipped (ppui_drawn stays FALSE, so the tail's own `!ppui_drawn &&
	//	g_pGamePersistent` branch runs exactly as it does today). Duplicating
	//	that branch at the top instead would have given OnRenderPPUI_PP a
	//	second call site, contradicting the tail comment's (and an earlier
	//	note's) claim that the tail is its only caller. Excludes m_svp_frame,
	//	which the line above just latched FRESH from
	//	Device.m_SecondViewport.IsSVPFrame() (a pure Device.dwFrame/frameDelay
	//	test - IsSVPActive() is NOT cleared just because the pause menu opened;
	//	Weapon.cpp's own arming guard retains whatever active state it last
	//	had, so an SVP frame CAN coincide with a paused OnRenderPPUI_query()).
	//	xrGame/Level.cpp independently re-checks IsSVPFrame() after this function
	//	returns and calls RenderToTarget(rtSVP) itself - a separate call path
	//	this file cannot see or gate, so the only safe contract is "never skip
	//	the scene on an SVP-latched frame", guaranteeing that call always finds
	//	a normally-rendered scene behind it. The excluded slice (paused AND
	//	SVP-latched) still pays the full pipeline cost exactly as before this
	//	landed - narrower than R4's unconditional early-out, but the only gate
	//	this function can prove correct without editing shared xrGame/xrEngine
	//	code.
	const bool menu_only = g_pGamePersistent && g_pGamePersistent->OnRenderPPUI_query() && !m_svp_frame;

	//	R4's second early-out, r4_R_render.cpp - `bMenu = pMainMenu ?
	//	pMainMenu-> CanSkipSceneRendering(): false; if (!(g_pGameLevel && g_hud)
	//	|| bMenu) { Target->u_setrt(...); return; }`. Structurally exclusive
	//	with menu_only above exactly as R4's own chain is: R4 only reaches this
	//	check once its OWN _menu_pp branch (menu_only's equivalent) has already
	//	tested false, so it is nested under `!menu_only` here too. bMenu is
	//	CanSkipSceneRendering() - IsActive() && !flGameSaveScreenshot - a STRICT
	//	SUBSET of OnRenderPPUI_query's own IsActive() && !flGameSaveScreenshot &&
	//	b_shniaganeed_pp: true whenever the main menu is up WITHOUT needing a
	//	post-processed game background behind it (the title screen, not an in-
	//	level ESC pause - that sets b_shniaganeed_pp and takes the menu_only
	//	path instead). When either this or the missing-level/-hud guard fires,
	//	R4 draws NOTHING through Render() - CMainMenu::OnRender(), the actual per-
	//	frame entry point that calls Render->Render(), draws the menu's 2D
	//	dialogs itself via DoRenderDialogs() right after Render() returns, gated on
	//	the SAME !OnRenderPPUI_query() this file's own tail ppui_drawn block
	//	already relies on (see that block's own comment, further down this
	//	function). R5's translation is a genuine hard return, not menu_only's
	//	fall-through: this file's Begin() (r5_stubs.cpp) has already opened and
	//	cleared the swapchain scope by the time Render() runs
	//	(FrameLoopVK.BeginFrame), so there is nothing left for THIS function to
	//	bind - R4's u_setrt has no VK equivalent to reach for here, since the
	//	frame's default scope already IS the swapchain. Ahead of the sun
	//	gate/UpdateStaticLightFeed/HOM below: R4 never reaches any of those
	//	either in this branch.
	if (!menu_only)
	{
		IMainMenu* pMainMenu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : nullptr;
		const bool bMenu = pMainMenu ? pMainMenu->CanSkipSceneRendering() : false;
		if (!(g_pGameLevel && g_hud) || bMenu)
			return;

		//	R4's THIRD early-out, r4_R_render.cpp, reached only once both
		//	branches above test false - same relative position R4 has it (right
		//	after its own g_pGameLevel/g_hud/ bMenu check, ahead of everything
		//	else). m_bFirstFrameAfterReset's own declaration (r5.h) carries the
		//	full mechanism.
		if (m_bFirstFrameAfterReset)
		{
			for (CLight_R5* L : v_all_lights)
				for (u8& f : L->m_static_caster_frames)
					f = 0;
			m_bFirstFrameAfterReset = false;
			return;
		}

		//	Mirrors r4_R_render.cpp, the fourth gate in this same chain
		//	(menu_only/bMenu/m_bFirstFrameAfterReset all tested false above,
		//	same as R4's own three early-outs ahead of its call).
		//	EvictStalledTextures (ResourceManager.cpp, shared) is itself gated
		//	on ps_r__tex_evict_enabled (default OFF, xrRender_console.cpp) -
		//	this tick costs nothing beyond the modulo test until an operator
		//	turns it on. DEV resolves to r5_resources() on this build
		//	(dxRenderDeviceRender.h), the same CResourceManager r5_loader.cpp
		//	already reaches through DEV for UnloadAllTexturesOnLevelUnload.
		if ((Device.dwFrame % (u32)ps_r__tex_evict_interval) == 0)
		{
			CResourceManager::TexEvictCensus cen;
			DEV->EvictStalledTextures(&cen);
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			 "VK tex evict: enabled=%d ran=%d map=%u scanned=%u evicted=%u freed_kb=%u | "
			 "skip refs=%u recent=%u unloaded=%u user=$user$=%u name=ui=%u",
			 ps_r__tex_evict_enabled, cen.ran, cen.map_size, cen.scanned, cen.evicted, cen.evicted_kb,
			 cen.skip_refs, cen.skip_recent, cen.skip_unloaded, cen.skip_user_name, cen.skip_name);
		}
	}

	//	One sun enable decision for the whole frame, read by both the cascade
	//	walk (render_scene_smap) and the composite's sun term
	//	(phase_composite). IsSun() now carries R4's full three-term bSUN,
	//	-r4_dev included.
	m_bSUN = IsSun() ? TRUE : FALSE;

	//	(SCENE-05): grows/shrinks v_static_feed against r2_allow_r1_lights and
	//	this frame's camera distance before Target->phase_accumulate() (below)
	//	walks v_all_lights - same relative position as the sun gate just above,
	//	the frame's one other "is this light-ish thing on" decision.
	UpdateStaticLightFeed();

	//	Rasterize the occluders for this frame's camera, ahead of the walk that
	//	tests against them. R4 calls it at the same point (r4_R_render.cpp);
	//	it is guarded internally and idempotent per frame, so calling it here
	//	rather than off a worker only costs the time it takes. Skipped on
	//	menu_only: a menu-only frame runs no visibility walk to feed.
	if (!menu_only)
	{
		R5_PHASE(R5P_hom);
		HOM.MT_RENDER();
	}

	//	Set by the forward block's OnRenderPPUI_main call below, read by the
	//	tail. The scene block is conditional and the menu path skips it whole,
	//	so the tail has to know whether the UI already went out.
	BOOL ppui_drawn = FALSE;

	if (!menu_only && b_loaded && Target && Target->Valid())
	{
		phase = PHASE_NORMAL;
		//	Frame-start plumbing before any phase reads the exposure pool: the
		//	one-time primes and the repoint of the tonemap alias at the completed
		//	pool entry. The LIT sky draws immediately before the combine, into
		//	the combine's own destination; the velocity-only sky pass below is a
		//	separate draw of the same dome into the motion-vector buffer.
		Target->phase_frame_begin();
		//	Shader bus stage 'frame': before the frame's first draw (R4: top of Render()).
		r5_bus_phase(ShaderBus::stage_frame);

		//	R4's sky-velocity producer, same position in the frame - after the
		//	frame-start plumbing, before the G-buffer bind (CRender::Render,
		//	r4_R_render.cpp). skybox_2t's E[1] (ssfx_sky_mv, the OnlyMV arm of
		//	dxEnvironmentRender::RenderSky) writes the dome's screen-space
		//	velocity from m_WVP against m_wvp_prev; without it the sky
		//	reprojects as static and smears against the geometry in front of
		//	it. The buffer has a real R4 consumer: CBlender_ssfx_taa binds it
		//	as s_mv. Grep for the FILE and not the class - that blender is
		//	defined in blender_smaa.cpp, whose own CBlender_smaa binds no
		//	motion vectors at all, and the name/file mismatch is exactly what
		//	makes this claim look false. R5's TAA resolve binds the same
		//	target under the same s_mv name.
		//
		//	Slot 2 alone with no depth-stencil, R4's own bind (u_setrt(w, h, 0,
		//	0, rt_ssfx_motion_vectors->pRT, 0)): ssfx_sky_mv.ps declares its one
		//	output as SV_Target2, and VK_RenderScope::Set never compacts slot
		//	indices, so location 2 lands in this attachment and slots 0/1/3 stay
		//	legal holes. Do not "simplify" this to r5_set_single_RT - that binds
		//	slot 0 and the velocity write would be discarded.
		//
		//	Mask-form clear plus a forced apply, not a bare draw: the mask so
		//	the one bound slot clears while the null rest stay LOAD, and the
		//	apply so the buffer is zero even on a frame this element draws
		//	nothing - a consumer must never sample undefined content. That is
		//	R4's explicit ClearRenderTargetView expressed as a load op.
		//
		//	R4's RCache.Index/Vertex.Flush() pair is deliberately NOT ported.
		//	Flush() parks mPosition at mSize, which is precisely the
		//	frame-begin sentinel _VertexStream::Lock and _IndexStream::Lock
		//	test for (R_DStreams.cpp), so the next Lock takes the wrap branch,
		//	resets to 0 and overwrites the sky's own vertices and indices in
		//	place - silently, because the mid-frame-wrap report only fires when
		//	mPosition != mSize. This backend records the draw and executes it
		//	at submit, so those bytes must survive the whole frame; R4 gets away
		//	with it because its driver keeps the discarded pages alive for
		//	queued draws.
		if (o.ssfx_motionvectors && Target->rt_MotionVectors)
		{
			RenderScopeVK.ClearColorSlotsNextOpen("sky motion vectors", 1u << 2);
			RCache.set_RT(nullptr, 0);
			RCache.set_RT(nullptr, 1);
			RCache.set_RT(Target->rt_MotionVectors->pRT, 2);
			RCache.set_RT(nullptr, 3);
			RCache.set_ZB(nullptr);
			RCache.set_RT_apply();

			RCache.set_Stencil(FALSE);
			g_pGamePersistent->Environment().RenderSky(true);

			RCache.set_xform_world(Fidentity);
			//	Read by phase_scene_begin (r5_rendertarget.cpp) to drop slot 3
			//	from its clear mask, so this velocity survives into the
			//	G-buffer pass exactly as it does on R4.
			Target->m_sky_mv_drawn = TRUE;
			if (RenderDebug::Enabled())
				++s_sky_mv_frames;
		}

		{
			R5_PHASE(R5P_scene_begin);
			Target->phase_scene_begin();
		}
		//	The Winter ice material decides how the walk routes water, so it is
		//	resolved before the walk (latched; a no-op without o.ssfx_ice).
		if (Target)
			Target->ssfx_ice_ensure();
		{
			R5_PHASE(R5P_flat);
			render_scene_flat();
		}
		//	(fluid-gate parity): R4's dx103DFluidVolume::Render() (the fluid
		//	visual's OWN Render() override) calls BOTH FluidManager.Update() and
		//	FluidManager.RenderFluid() from inside itself, and that visual is a
		//	plain hierarchy child of its sector's root - Render() is only ever
		//	invoked when the static-hierarchy walk reaches it (r4_loader.cpp
		//	attach; r__dsgraph_build.cpp's MT_HIERRARHY cases only descend into
		//	reached sectors/nodes and only visit leaves whose own bounds pass
		//	the per-object frustum test). An off-screen volume's Render() simply
		//	never runs - no separate decay/catch-up path exists - so its sim
		//	state freezes exactly where it was until the walk reaches it again.
		//	r5_fluid_visible() (r5_fluid.h/r5_fluid.cpp) is the R5-native
		//	equivalent of that same reached-by-visible-walk test (world-space
		//	bounding sphere vs ViewBase, AND sector_id reachable via
		//	TraverseSectors) - the identical gate r5_fluid_draw() itself applies
		//	later this frame (r5_rendertarget.cpp's phase_volumetric_spot()),
		//	shared/cached per Device.dwFrame so both call sites agree. Gated
		//	exactly like R4's own FluidManager. Initialize/Update
		//	(o.volumetricfog, r5_stubs.cpp).
		{
			R5_PHASE(R5P_fluid);
			if (RImplementation.o.volumetricfog)
			{
				const xr_vector<R5FluidVolume>& fluid_volumes = r5_fluid_volumes();
				for (u32 fi = 0, fn = u32(fluid_volumes.size()); fi < fn; ++fi)
				{
					if (r5_fluid_visible(fi))
						r5_fluid_update(fluid_volumes[fi], fi);
				}
			}
		}
		{
			R5_PHASE(R5P_dynamic);
			render_scene_dynamic();
		}
		//	Particles whose element is a multi-output G-buffer shader (the SET
		//	blend mode's deffer_particle pass) draw here, inside the G-buffer
		//	scope, exactly where R4's priority-0 bucket renders them. The
		//	forward-class particles are stashed and drawn in the forward
		//	section below.
		{
			R5_PHASE(R5P_part_gb);
			render_scene_particles_gbuffer();
		}

		//	R4's Part-0 ice block (r4_R_render.cpp: `if (o.ssfx_ice) { CopyResource(
		//	rt_ssfx_temp <- rt_Color); CopyResource(rt_ssfx_accum <- rt_Position);
		//	r_dsgraph_render_water(); }`), right after the opaque dynamics and before the
		//	3DSS depth snapshot: the water is drawn with the ice material into the
		//	G-buffer, against copies of the scene colour and position it sits in front
		//	of. Only when the s_ssfx_ice material resolved (ssfx_ice_on); a stock or
		//	GAMMA install has no ssfx_ice.ps and never gets here. R4 copies every
		//	frame; the copies only feed the water draw, so a frame without water
		//	skips them.
		if (ssfx_ice_on() && Target && !m_water.empty())
		{
			Target->ssfx_ice_snapshot();
			render_scene_water(true);
		}

		//	4B-HWOCC-2 (r__vk_light_occq 1/2; mode 1 additionally gates, see
		//	light_occq_visible): the per-light occlusion queries are issued HERE -
		//	after every opaque scene draw that writes the depth the hulls test
		//	against (flat walk, dynamics, particle G-buffer draws; the verified
		//	order is render_scene_dynamic ->
		//	render_scene_particles_gbuffer -> THIS -> Details ->
		//	gbuffer_prehud_snapshot -> HUD -> lods), still inside the G-buffer
		//	scope, strictly BEFORE the 3DSS depth snapshot and the HUD pass (the
		//	weapon never occludes a light) and well before phase_accumulate.
		//	SVP/scope frames never issue: the second camera's narrow FOV would
		//	read zero samples for lights outside it and write false verdicts.
		//	Cvar 0 costs this one branch.
		if (r__vk_light_occq && !m_svp_frame && Target)
			Target->phase_occq();

		//	R4's slot exactly (r4_R_render.cpp: `if (Details) Details->Render();`
		//	right after phase_scene_begin of its second G-buffer part, ahead of
		//	the rt_Position -> rt_Accumulator copy, the HUD and the lods), so the
		//	details land in the G-buffer with the depth already written by the
		//	terrain under them AND in the pre-HUD position snapshot taken just
		//	below, without any HUD geometry in it. CDetailManager::Render runs
		//	MT_CALC itself as its synchronization point, so there is no
		//	separate calculate call to place - the parallel hook is installed
		//	by Load() and drained by the engine's seqParallelRender.
		if (Details)
		{
			R5_PHASE(R5P_details);
			Details->Render();
			//	See r5_vk_demand_touch_details' own header comment. Post-
			//	Render, not pre-: Render() itself runs MT_CALC (cache_Update +
			//	UpdateVisibleM), so m_visibles here is the SAME data hw_Render
			//	just drew from, not last frame's.
			const u64 touch_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
			r5_vk_demand_touch_details(Details);
			if (RenderDebug::Enabled())
			{
				g_vk_details_touch_ticks += CPU::QPC() - touch_t0;
				++g_vk_details_touch_calls;
			}
		}

		//	3DSS (3D Shader Scopes) producer 1 of 2 - R4's own depth snapshot:
		//	"after main Part-0 scene draws, before the HUD/secondary scene
		//	pass". R5's equivalent boundary is here - after
		//	render_scene_dynamic()/render_scene_particles_gbuffer(), before the HUD
		//	block below - see CRenderTarget::gbuffer_prehud_snapshot()'s own
		//	header comment (r5_rendertarget.cpp) for the Vulkan barrier/copy
		//	mechanics and why the scene's G-buffer scope has to close and
		//	reopen around it. Gated on scope_3D_fake_enabled exactly as R4
		//	gates its own copy.
		//	The same scope break also takes the SSS24 pre-HUD Position snapshot
		//	(rt_Position -> rt_Accumulator) when the special-position module is active.
		//	prehud_pos pairs the snapshot with the special-position draw below: the accumulator
		//	holds last frame's lighting until a snapshot overwrites it.
		BOOL prehud_pos = FALSE;
		if ((scope_3D_fake_enabled || r5_ssfx_special_pos_active()) && Target)
			prehud_pos = Target->gbuffer_prehud_snapshot(scope_3D_fake_enabled);

		//	The weapon in the player's hands. It is not in the spatial database -
		//	the HUD manager hands its visuals straight to the graph manager - so
		//	nothing above reaches it and it was simply absent. R4 does this
		//	inside the scene phase too (r4_R_render.cpp), which is what
		//	puts the weapon in the same G-buffer and gets it lit.
		//
		//	R4 splits capture from render because its dsgraph enqueues; R5's
		//	add_Dynamic draws on the spot, so the one call covers both. set_HUD
		//	is handled by CHUDManager either side of the draw.
		//
		//	CHudInitializer is what makes it visible at all: HUD geometry sits
		//	centimetres from the camera and needs the much nearer HUD near
		//	plane, so the ctor swaps in mViewHud/mProjectHud and the dtor puts
		//	the world pair back (r__dsgraph_render.cpp does the same).
		if (g_hud)
		{
			R5_PHASE(R5P_hud);
			CHudInitializer hud_xform(true);
			rmNear();
			m_in_hud = TRUE;
			g_hud->Render_Last(this);
			m_in_hud = FALSE;
			//	3DSS types 1/2 - see render_scope_hud()'s own header comment for
			//	why this call sits here, still inside the CHudInitializer
			//	bracket this block opened above, ahead of the rmNormal() below.
			render_scope_hud();
			//	Shader bus HUD mask: redrawn into the mask target under the HUD projection and the
			//	near depth range, which render_scope_hud's own rmNormal() may have left.
			rmNear();
			r5_bus_mask_replay_hud();
			rmNormal();
			set_Object();
		}

		//	The impostor pass, R4's slot exactly (r4_R_render.cpp: Details,
		//	then the HUD walk, then the impostors). Deferred output: the LMODELS
		//	element writes the same G-buffer the full-detail children write,
		//	so distant trees pick up the whole lighting chain.
		{
			R5_PHASE(R5P_lods);
			render_scene_lods();
		}

		//	Shader bus object masks, world records: the scene depth is complete here (dynamics,
		//	impostors, details), still in the G-buffer scope. R4 redraws them right after the scene
		//	phase (r4_R_render.cpp). The HUD's own redraw is inside its bracket above.
		r5_bus_mask_replay_world();

		//	Wall marks: R4's slot exactly (r4_R_render.cpp) - after
		//	the scene phase, before the rain pass. phase_wallmarks binds
		//	rt_Color with the scene depth, sets R4's stencil/cull/colour-write
		//	state, and draws the level wallmarks collected in m_wmarks (R5's
		//	substitute for r_dsgraph_render_wmarks); the engine then draws the
		//	physics wallmarks (bullet holes) under the same state - wallmarks
		//	take priority over normal geometry, as R4's comment says.
		if (m_wallmarks_engine)
		{
			R5_PHASE(R5P_wmarks);
			Target->phase_wallmarks();
			m_wallmarks_engine->Render();
		}

		//	SSS24 data passes, R4's slot (r4_R_render.cpp): after wallmarks and before rain.
		//	$user$ssfx_pos_special (packed normal, no-HUD depth, material id) for SSS/AO, then
		//	the terrain height map (one-shot, waits for its textures). Both close the open
		//	scope and restore the staged targets; phase_rain below binds its own. Each is a
		//	cheap no-op when its module is gated off.
		{
			R5_PHASE(R5P_ssfx_data);
			if (prehud_pos)
				r5_ssfx_special_pos_draw();
			r5_ssfx_terrain_update();
		}

		//	R4's DEFER_RAIN slot: the G-buffer is complete, sky and the
		//	accumulator have not run. Wet normals and gloss land before AO
		//	and every lighting consumer.
		{
			R5_PHASE(R5P_rain);
			render_rain_smap();
			Target->phase_rain();
		}
		//	A mask target nothing drew into holds last frame's content: clear it before the first
		//	pass that can read it.
		r5_bus_mask_flush();
		//	Shader bus stage 'gbuffer': after the G-buffer and the rain (R4: after DEFER_RAIN).
		r5_bus_phase(ShaderBus::stage_gbuffer);

		//	R4's SSFX SSS arm (CRenderTarget::phase_ssfx_sss,
		//	rendertarget_phase_blur.cpp), R4's own position and gate: right
		//	after rain, well before the light loop - NOT inside phase_combine's
		//	AO/IL/SSAO block. `static bool sss_rendered` mirrors R4's own
		//	function-local static of the same name/purpose. The local-light
		//	(point/spot) counterpart, phase_ssfx_sss_ext, is wired into the
		//	SAME block right after it - R4's own position (r4_R_render.cpp,
		//	CRender::Render, immediately following the sun arm inside the same
		//	`if (o.ssfx_sss...)` guard) and its own quality threshold
		//	(ps_ssfx_sss_quality.w rather than .z). `static bool
		//	sss_extended_rendered` mirrors R4's own second function-local
		//	static.
		{
			R5_PHASE(R5P_ssfx_sss);
			static bool sss_rendered = false;
			static bool sss_extended_rendered = false;
			if (RImplementation.o.ssfx_sss && !Device.m_SecondViewport.IsSVPFrame())
			{
				if (ps_ssfx_sss_quality.z > 0.f)
				{
					Target->phase_ssfx_sss();
					sss_rendered = true;
				}
				else if (sss_rendered)
				{
					sss_rendered = false;
					Target->ssfx_sss_clear();
				}

				//	R__vkdebug_ssfx_mask bit 16: producer skip; the consumer
				//	side (accum's sss_id upload) is zeroed by the SAME bit in
				//	r5_ssfxsssext_slot_of, so no stale mask is ever applied.
				//	The else-arm's clear keeps running: a skipped producer
				//	whites the mask out exactly like quality.w dropping to 0.
				extern int r__vkdebug_ssfx_mask;
				if (ps_ssfx_sss_quality.w > 0.f && !(r__vkdebug_ssfx_mask & 16))
				{
					Target->phase_ssfx_sss_ext();
					sss_extended_rendered = true;
				}
				else if (sss_extended_rendered)
				{
					sss_extended_rendered = false;
					Target->ssfx_sss_ext_clear();
				}
			}
		}

		//	Sun shadow maps in R4's exact slot: after the scene walks, after
		//	rain, and after the SSS producers, immediately ahead of the
		//	lighting work. r4_R_render.cpp's CRender::Render orders
		//	render_rain, then the ssfx_sss arms, then render_sun_cascades;
		//	rain and SSS neither write nor read anything the cascades produce,
		//	so this is a submission-order match, not a data dependency.
		//	Staying BEHIND the scene walks is load-bearing beyond parity:
		//	renderable_Render has GAME-SIDE state effects - CActor's shadow arm
		//	calls m_legs_controller.update(this, true), which UN-HIDES the head
		//	bones for shadow correctness (Actor.cpp, renderable_Render), and
		//	the first-person body render that follows re-hides them. With the
		//	smap walk ahead of the scene, that un-hide landed BEFORE the g_legs
		//	body draw and the player saw their own head. Only the composite and
		//	the exposure meter sample these maps, and both run later; the xform
		//	restore epilogue inside render_scene_smap still matters for every
		//	draw after this point, and the explicit set_RT/set_ZB block below is
		//	what keeps the next scope from inheriting a cascade's shadow map as
		//	its depth buffer.
		render_scene_smap();

		//	The near cascade (rt_smap[0]) render_scene_smap just produced is
		//	already this frame's real depth here, satisfying the reduction's
		//	one producer-side requirement. Built ahead of phase_accumulate's
		//	sun_accum (which selects the minmax shader variant per cascade)
		//	and ahead of phase_composite/phase_volumetric_sun, so every
		//	same-frame consumer of m_smap_minmax_generated observes THIS
		//	frame's reduction rather than a stale one. phase_smap_minmax_build
		//	opens its own RT scope (rt_smap_minmax, via r5_set_single_RT) and
		//	does not restore the previous attachments itself - no explicit
		//	close or restore occurs here - so the explicit rt_Color/rt_Depth
		//	set_RT/set_ZB block immediately below is what replaces that scope
		//	with the real destination for everything that follows.
		Target->phase_smap_minmax_build();

		//	Everything from here to the composite is forward-blended into the
		//	visible buffer, so slot 0 has to be rt_Color rather than the
		//	G-buffer's rt_Position. The other three are dropped: none of these
		//	passes writes position, heat or motion, and leaving them attached
		//	only makes the pipeline advertise outputs no shader fills. Depth is
		//	bound explicitly below, so the scene still occludes the dome and
		//	the particles.
		//	The one blended list NOT here is the forward pass: it draws after
		//	the composite so the tonemap cannot touch it - see its call below.
		RCache.set_RT(Target->rt_Color->pRT, 0);
		RCache.set_RT(nullptr, 1);
		RCache.set_RT(nullptr, 2);
		RCache.set_RT(nullptr, 3);
		//	EXPLICIT, never inherited: the sun cascade walk immediately above
		//	leaves CASCADE 2'S SHADOW MAP as the bound ZB, so without this the
		//	sky dome depth-tests against the sun's view of the level - a
		//	treeline-silhouette black sky. Every scope-opening block owns ALL
		//	its attachments.
		RCache.set_ZB(Target->rt_Depth->pZRT);


		//	Particles and rain moved to the post-composite forward section
		//	below, joining the reticles: R4 draws its whole sorted/forward set
		//	AFTER phase_combine (r4_R_render.cpp), so those elements never pass
		//	through the tonemap. Drawing them here sent an additive quad
		//	through t(dst + src) instead of R4's t(dst) + src: against a bright
		//	sky the curve's knee swallowed the contribution and against dark
		//	geometry it amplified it, so every billboard's rectangle lit up
		//	exactly where the background luminance changed - the "blocky smoke"
		//	and the washed fire glow. Ordinary (non-SSFX) water moved too, to
		//	R4's actual slot after the SSR/blur/waves block below - see that
		//	call site's own comment for the R4 citation. It used to draw HERE,
		//	before the composite even ran; R4 never does that.

		//	Writes rt_Distort only. R4's own mask-production slot is post-
		//	forward, post-bloom - see the late call site, after
		//	Target->phase_bloom() below, for the normal bloom-enabled path, R4's
		//	actual slot. R5_NO_BLOOM has no equivalent late point: that
		//	composite owns the swapchain directly and samples s_distort itself,
		//	pre-forward (composite's own R5_NO_BLOOM shader arm,
		//	r5_rendertarget.cpp) - so THIS early call is R5's accepted
		//	degraded-path substitute for that one fallback shape, kept only
		//	because nothing later in a bloom-less frame ever reads rt_Distort
		//	again.
		if (!Target->BloomActive())
		{
			R5_PHASE(R5P_distort);
			render_scene_distort();
		}

		//	Dynamic light accumulation. Reads the G-buffer (rt_Position,
		//	rt_Color) and writes every visible point and spot light into
		//	rt_Accumulator, additive. Runs before the composite so the
		//	accumulator is consumed by scene_lit() in the same frame.
		//
		//	R4's hud_light_apply/hud_light_restore bracket (lights_render.cpp)
		//	around its ENTIRE per-light walk. A HUD-mode light's owner authors
		//	position/direction in the HUD projection; the accumulation
		//	constants, volume hull, scissor sphere, volumetric march, shadow
		//	LOD and sector seed all read them as world space.
		//	phase_accumulate below IS R5's whole walk, so it is the whole
		//	bracket, and restoring ahead of phase_ssfx_volumetric_blur below
		//	is R4's own restore point too. Every other place R5 reads a light
		//	this frame - the static-light fog gate, the fluid light gather,
		//	phase_ssfx_sss_ext - has an R4 call site outside render_lights as
		//	well, so those stay HUD-space on both renderers.
		//
		//	What this bracket covers on R5 and does NOT on R4 - an OPEN
		//	divergence, not a settled port. R4 builds a light's shadow view,
		//	projection, frustum and world matrix in light::xform_calc, which
		//	runs while the light is being CAPTURED (export_, reached from
		//	CLight_DB::add_light) - strictly before render_lights applies the
		//	HUD transform - and xform_calc's once-per-frame guard then makes
		//	the later call inside R4's spot accumulate a no-op. So on R4 only
		//	the accumulation-time position/direction and the caster-traverse
		//	origin see the transformed values; the smap frustum, the cookie
		//	projection and the caster gather are built from the
		//	UNTRANSFORMED, HUD-space basis. R5 has no separate capture pass:
		//	build_spot_xform reads get_position()/get_direction() live, inside
		//	this bracket, so R5's smap, hull, cookie and caster gather all use
		//	the transformed basis. R5 is the self-consistent one; R4 is the
		//	authority. The magnitude of the difference is unmeasured, so the
		//	pre-bracket basis must NOT be snapshotted on this reasoning alone
		//	- it takes a paired flashlight capture to decide.
		{
			R5_PHASE(R5P_accum);
			for (CLight_R5* L : v_all_lights)
				L->hud_to_world_apply();
			//	3A-4: start the unfrozen local lights' static-caster culls on
			//	workers now, with positions already in the walk's own (post-
			//	hud_to_world) space; render_smap_static_cached claims them as the
			//	accumulate loop reaches each light. Joined right after, so no task
			//	outlives the bracket (the restore below and any level unload see
			//	no worker).
			smap_static_prefetch();
			Target->phase_accumulate();
			smap_static_join();
			for (CLight_R5* L : v_all_lights)
				L->hud_to_world_restore();
		}

		//	Self-illuminated elements add on top of the accumulated lights,
		//	while the accumulator scope phase_accumulate opened is still the
		//	current one; the luminance meter and the composite below see the
		//	summed result. Ahead of the volumetric blur, which is R4's order
		//	(r4_R_render.cpp CRender::Render draws its DEFER_SELF_ILLUM
		//	emissive block before phase_ssfx_volumetric_blur).
		//	It cannot go further back than this, where R4 puts it - ahead of
		//	its render_lights calls - because R4's sun accumulation
		//	(render_sun_cascades + accum_direct_blend) has already run by that
		//	point while R5 folds sun accumulation INTO phase_accumulate, whose
		//	colour clear and no-blend sun element would erase anything drawn
		//	before it. So only the emissive-versus-volumetric-blur order is
		//	R4-matched here; emissive after the whole accumulate phase is a
		//	structural consequence of where R5's sun accumulation lives.
		{
			R5_PHASE(R5P_emissive);
			render_scene_emissive();
		}

		//	R4's phase_ssfx_volumetric_blur (r4_R_render.cpp: `if
		//	(o.ssfx_volumetric) Target->phase_ssfx_volumetric_blur();`), R4's own
		//	position - after the per-light loop and after the emissive block,
		//	well before phase_volumetric_spot()'s later combine-time slot. It
		//	reads rt_vol_spot/rt_ssfx_volumetric and writes rt_ssfx_accum, so it
		//	shares no target with the emissive pass above: the order between
		//	those two is submission parity, not a data dependency. Shares
		//	R5P_vol_spot with that later call (r5.h's own comment on the enum
		//	value already covers both halves).
		{
			R5_PHASE(R5P_vol_spot);
			if (RImplementation.o.ssfx_volumetric)
				Target->phase_ssfx_volumetric_blur();
		}

		//	Shader bus stage 'lighting': R4 runs it first thing in phase_combine, after the
		//	lights and volumetrics and before phase_ssao / the SSFX AO and IL passes, which
		//	read the light accumulator. R5's accumulate and volumetric blur are done here.
		r5_bus_readback_capture(ShaderBus::readback_light, Target->rt_Accumulator._get());
		r5_bus_phase(ShaderBus::stage_lighting);

		//	Ambient occlusion into rt_ssao. The G-buffer is complete and
		//	untouched by the accumulator, so AO can read it here; it must
		//	run before the composite, whose scene_lit consumes the result.
		//	The meter needs no ordering against it: it reads the composed
		//	image, which already carries the occlusion.
		bool ssfx_prevpos_required = false;
		{
			R5_PHASE(R5P_ssao);
			//	The downsampled depth first: the AO body in this same slot and the
			//	scene combine later in the frame both read it, so it has to be written
			//	before either. Accounted to this slot, which is where R4 accounts it.
			Target->phase_downsamp();
			Target->phase_ssao();

			//	R4's SSFX AO/IL arms, beside (not instead of) phase_ssao above
			//	- R4 runs its vanilla/HDAO SSAO unconditionally regardless of
			//	o.ssfx_ao (r4_rendertarget_phase_ssao.cpp has no such gate).
			//	R4's own call-site wraps BOTH arms in a single `if
			//	(!Device.m_SecondViewport.IsSVPFrame())` - "Disable when
			//	rendering SecondViewport", its own comment - not the
			//	`m_bAdvancedPP` guard a stale version of this comment used to
			//	claim (no such condition exists anywhere in that function). R5
			//	already applies this exact predicate to SSR below
			//	(R5P_ssfx_ssr) and to water/rain further down; AO/IL were the
			//	omission. Without it, a scope-camera (SVP) frame writes AO/IL's
			//	persistent history targets, and the following main-camera frame
			//	blends against a scope frame's occlusion/indirect-light data
			//	instead of its own. o.ssfx_ao/o.ssfx_il are FALSE on
			//	vanilla/stock 1.5.3 (r5_stubs.cpp, FS.exist against
			//	r3\ssfx_ao.ps / r3\ssfx_il.ps) - this block is a no-op there,
			//	matching R4.
			if (!Device.m_SecondViewport.IsSVPFrame())
			{
				BOOL ao_drawn = FALSE, il_drawn = FALSE;
				if (RImplementation.o.ssfx_ao && ps_ssfx_ao.y > 0.f)
				{
					ao_drawn = Target->phase_ssfx_ao();
					ssfx_prevpos_required = ao_drawn || ssfx_prevpos_required;
				}
				//	R__vkdebug_ssfx_mask bit 2 (IL) skips the IL stage. Its result
				//	IS consumed: the combine binds rt_ssfx_temp2 as ssfx_il, so the
				//	bit is visible.
				extern int r__vkdebug_ssfx_mask;
				if (RImplementation.o.ssfx_il && ps_ssfx_il.y > 0.f && !(r__vkdebug_ssfx_mask & 2))
				{
					il_drawn = Target->phase_ssfx_il();
					ssfx_prevpos_required = il_drawn || ssfx_prevpos_required;
				}
				//	R4 clears rt_ssfx_temp/rt_ssfx_temp2 to {0,0,0,1} on every
				//	non-SVP frame BEFORE the AO/IL arms (r4_rendertarget_phase_
				//	combine.cpp), so a disabled arm reads black-opaque in the
				//	combine. Here those two targets are scratch for SSR/SSS/water/
				//	TAA later in the frame, so a skipped arm would hand the combine
				//	last frame's leftovers; seed exactly the ones no arm wrote.
				//	Both targets are only ever read by the SSFX AO/IL combine
				//	inputs, which exist only when r3\ssfx_ao.ps / ssfx_il.ps do.
				if (RImplementation.o.ssfx_ao || RImplementation.o.ssfx_il)
					Target->ssfx_aoil_seed_black(!ao_drawn, !il_drawn);
			}
			//	The rt_ssfx_prevPos refresh moved past the composite/SSR block
			//	below - R4's own single end-of-phase_combine flush, not one per
			//	consumer. Refreshing here (as this block did before SSR
			//	existed) would feed phase_ssfx_ssr's "s_prev_pos" read THIS
			//	frame's position instead of last frame's.
		}

		//	The sky and the clouds, once, straight into the combine destination
		//	the staging below clears - R4's own order. The combine blends the lit
		//	scene over them by source alpha, so a fully fogged pixel converges
		//	onto the actual sky pixel rather than onto a fog colour.
		{
			R5_PHASE(R5P_sky_layer);
			Target->phase_scene_combine_begin();
			g_pGamePersistent->Environment().RenderSky();
			g_pGamePersistent->Environment().RenderClouds();
		}

		{
			R5_PHASE(R5P_composite);
			Target->phase_composite();
		}

		//	R4's SSFX SSR arm (CRenderTarget::phase_ssfx_ssr,
		//	rendertarget_phase_blur.cpp), R4's own position and gate: the
		//	composited-scene copy into rt_Generic_temp right after combine_1,
		//	then `if (o.ssfx_ssr && !IsSVPFrame()) { ssfx_PrevPos_Requiered =
		//	true; phase_ssfx_ssr(); }`.
		//	The copy is UNCONDITIONAL in R4 ("Copy previous rt", no gate): the
		//	water-SSR/blur/waves arms and the glass shader all read
		//	"$user$generic_temp" with SSR off, so a refresh gated on SSR left
		//	them a stale (or never-written) scene. Skipped only under the
		//	G-buffer visualiser, where nothing is composited to copy.
		{
			R5_PHASE(R5P_ssfx_ssr);
			if (!r__vkdebug_gbuffer)
				Target->ssfx_generic_temp_update();
			//	R__vkdebug_ssfx_mask bit 1: skip SSR entirely - its combine
			//	writes rt_scene in place, so skipping simply leaves the un-
			//	reflected composite; intermediates (rt_ssfx_temp*) have no
			//	other consumer this frame. PRIME suspect for the full-frame
			//	smear + reflective-wall report (SSR first ran the same build
			//	both symptoms appeared).
			extern int r__vkdebug_ssfx_mask;
			if (RImplementation.o.ssfx_ssr && !Device.m_SecondViewport.IsSVPFrame() && !r__vkdebug_gbuffer &&
			    !(r__vkdebug_ssfx_mask & 1))
			{
				ssfx_prevpos_required = true;
				Target->phase_ssfx_ssr();
			}
		}

		//	+ the water-SSR half: R4's SSFX water-SSR arm, BOTH halves -
		//	phase_ssfx_water_ssr (the reflection BUILD, the water-SSR half's
		//	own landing; see its own header declaration, r5_rendertarget.h, for
		//	the full citation) then
		//	phase_ssfx_water_blur()/phase_ssfx_water_waves (the post-process
		//	half), R4's own order (rendertarget_phase_combine.cpp: build, "Save
		//	Frame", THEN `phase_ssfx_water_blur(); phase_ssfx_water_waves();`) and
		//	position (right after the SSR block, before the final water render)
		//	and gate (`if (o.ssfx_water && !IsSVPFrame()) {...}`). Does NOT touch
		//	ssfx_prevpos_required - R4's own water block never sets
		//	ssfx_PrevPos_Requiered either.
		{
			R5_PHASE(R5P_ssfx_water);
			if (RImplementation.o.ssfx_water && !Device.m_SecondViewport.IsSVPFrame())
			{
				Target->phase_ssfx_water_ssr();
				//	SSS24 rain ripple simulation, R4's slot: right after the water-SSR
				//	save, before the blur. A no-op without rain or when gated off.
				r5_ssfx_rain_ripples();
				//	R4 skips the waves phase under o.ssfx_ice ("Disable waves phase"): the
				//	ice water was already drawn in Part 0 and the queue is empty.
				if (!ssfx_ice_on())
				{
					Target->phase_ssfx_water_blur();
					Target->phase_ssfx_water_waves();
				}
			}
		}

		//	Water ownership: R4's own forward-water slot -
		//	r4_rendertarget_phase_combine.cpp, `u_setrt(rt_Generic_0, 0, 0,
		//	HW.pBaseZB); RCache.set_xform_world(Fidentity);
		//	RImplementation.GMBase.r_dsgraph_render_water();` right after the
		//	water-SSR/blur/waves block above and before phase_ssfx_rain/
		//	RenderLast/the Forward rendering section below. Used to draw at the
		//	top of the scene block, before the composite even ran (see that old
		//	call site's own comment, now rewritten) - R4 never touches ordinary
		//	water that early; this is the ACTUAL R4 slot, not an approximation
		//	of it. R4's slot explicitly rebinds rt_Generic_0+pBaseZB right
		//	before the draw; this port omitted that rebind, so
		//	render_scene_water (which itself binds nothing - it only sets
		//	element/object state) inherited whatever the two blocks above left
		//	bound: phase_composite's dual-MRT rt_scene+rt_bloom_src with
		//	set_ZB(nullptr), or, with o.ssfx_water live,
		//	phase_ssfx_water_waves's 512x512 rt_ssfx_water_waves with no depth.
		//	phase_forward_begin() is already this file's own
		//	rt_scene/swapchain+rt_Depth stage (used again below, before
		//	render_scene_forward) - the exact R4 u_setrt equivalent - so call
		//	it here too instead of duplicating it.
		{
			R5_PHASE(R5P_water);
			Target->phase_forward_begin(FALSE);
			render_scene_water();
		}

		//	R4's SSFX rain arm (CRenderTarget::phase_ssfx_rain,
		//	rendertarget_phase_rain.cpp), R4's own position and gate
		//	(r4_rendertarget_phase_combine.cpp: `if (o.ssfx_rain) {
		//	phase_ssfx_rain(); u_setrt(...); } RenderLast();`) - right before the
		//	Environment().RenderLast() call below, R4's own slot for it
		//	(see that call site's own comment). No intensity/vector gate - R4's own has none. See
		//	phase_ssfx_rain's own header comment (r5_rendertarget.cpp) for its
		//	disposition against this file's landed vanilla wet-surface path
		//	(phase_rain): orthogonal, not arbitrated - R4 runs both
		//	unconditionally-independently.
		{
			R5_PHASE(R5P_ssfx_rain);
			if (RImplementation.o.ssfx_rain)
				Target->phase_ssfx_rain();
		}
		//	When the G-buffer visualiser is active, the composite writes raw
		//	buffer values rather than the lit frame. The forward pass draws
		//	alpha-blended geometry (water, glass, reticles) on top of the
		//	swapchain, contaminating the debug output - suppress it so each
		//	mode shows the buffer and nothing else.
		if (!r__vkdebug_gbuffer)
		{
			R5_PHASE(R5P_forward);
			//	The forward pass draws AFTER the tonemap, matching R4's
			//	ordering: R4's "Forward rendering" block runs inside
			//	phase_combine, once the combine has written the LDR buffer,
			//	and binds that buffer at slot 0 with the scene depth
			//	attached (u_setrt(rt_Generic_0, rt_Heat,
			//	rt_ssfx_motion_vectors, HW.pBaseZB) in
			//	r4_rendertarget_phase_combine.cpp). R5's LDR buffer is
			//	rt_scene when the bloom set is alive (the swapchain
			//	otherwise); phase_forward_begin binds it with rt_Depth
			//	still attached.
			//	Drawing these elements into rt_Color before the composite,
			//	as R5 did, sent them through the composite's tonemap curve,
			//	exposure and fog; R4 never touches them with any of those,
			//	which is why the reticles came out paler and less saturated
			//	than DX11's. The move also clears the s_position layout
			//	VUID: the G-buffer is already shader-read when this scope
			//	opens.
			//
			//	R4 draws RenderLast exactly once per frame:
			//	CRenderTarget::phase_combine (r4_rendertarget_phase_combine.cpp)
			//	calls it right after binding rt_Generic_0 (no heat target:
			//	u_setrt(rt_Generic_0, 0, rt_ssfx_motion_vectors, HW.pBaseZB)),
			//	before its forward set runs, unguarded. The call in
			//	CRender::render_forward (r4_R_render.cpp) is commented out. This
			//	call is that single slot: phase_forward_begin(FALSE) is the same
			//	heat-less binding, and the heat-bound forward set opens after it.
			Target->phase_forward_begin(FALSE);
			g_pGamePersistent->Environment().RenderLast();

			//	R4's "Update rt_Generic_temp (rain and water)" refresh
			//	(r4_rendertarget_phase_combine.cpp, `if (o.ssfx_glass)
			//	CopyResource(rt_Generic_temp, rt_Generic_0)`), right after
			//	RenderLast and before its forward block: the glass shader reads
			//	the scene INCLUDING the water, rain streaks, splashes and
			//	lightning drawn above, not the pre-water composite copy.
			//	Only meaningful while rt_scene is the image those draws landed
			//	on (BloomActive); without the bloom set they drew onto the
			//	swapchain / final-frame target and rt_scene still holds the
			//	pre-water composite that the first copy already captured.
			if (RImplementation.o.ssfx_glass && Target->BloomActive())
				Target->ssfx_generic_temp_update();
			Target->phase_forward_begin(TRUE);

			//	The HUD item / cam-attached 3D UI is drawn inside this call, at its
			//	R4 slot before the sorted HUD glass (see r5_render_hud_ui3d).
			render_scene_forward();

			//	The rest of R4's post-combine set, in R4's order: the sorted
			//	list (particles) after the forward elements. LDR on the
			//	swapchain, no tonemap, no exposure, no composite fog:
			//	identical treatment to DX11's. RenderLast (rain, lightning)
			//	already ran once above, R4's only slot for it.
			render_scene_particles();

			//	AUDIT-10: the post-process UI belongs HERE, inside the forward
			//	block, not in the tail. R4 fires it from
			//	r4_rendertarget_phase_combine.cpp's forward section the moment
			//	CRender::render_forward returns, with rt_Generic_0 still bound
			//	and combine_2's tonemap/AA still ahead of it - so on R4 the
			//	overlay is GRADED along with the scene under it. R5 drew it on
			//	the swapchain after phase_combine_final, i.e. an ungraded
			//	overlay on a graded scene. Safe as a plain move: rt_scene (R5's
			//	rt_Generic_0) and the swapchain carry the same VkFormat in SDR
			//	(vkSH_RT.cpp:r5_d3dfmt_to_vk maps both to B8G8R8A8_UNORM; under
			//	HDR10 they differ, which the pipeline cache absorbs because it
			//	keys on the bound colour format), so
			//	nothing about the UI's own drawing changes. The one difference
			//	is that a depth attachment is bound here and was not on the
			//	swapchain - which the format-keyed pipeline cache absorbs by
			//	building one more permutation on first use
			//	(vkPipeline.h:VK_PipelineKey). That is a one-time compile, not
			//	a correctness question. OnRenderPPUI_PP is never called from
			//	this in-level (forward) path - tail call site is the only place
			//	it runs, and only from that site's menu-compositor branch (see
			//	that site's own comment, and the call itself just below it).
			//	ppui_drawn, NOT an unconditional call: this whole
			//	block is inside `if (b_loaded && Target && Target->Valid())`, so
			//	in the MAIN MENU - no level loaded - it never runs, and a call
			//	placed only here left the menu undrawn on a black screen with
			//	just the cursor and the stats overlay (which device.cpp draws
			//	after seqRender). R4 does not hit this because it has TWO call
			//	sites: phase_combine for the in-level graded path and
			//	render_menu() for the menu, and R5 has no render_menu equivalent.
			//	The tail call below is that second site. NOT while the pause
			//	menu is up. OnRenderPPUI_query() is true exactly then, and
			//	drawing the menu HERE composites it over a live scene inside
			//	rt_scene, so the world bleeds through the menu art - which is
			//	what moving this call for AUDIT-10 caused. R4 does not hit
			//	that: its render_menu() path draws the menu against a FROZEN
			//	buffer, and R5 has no equivalent, so the honest substitute is
			//	to keep the menu on the tail call where it lands on the
			//	swapchain over the finished frame. The in-game PP-UI - the part
			//	AUDIT-10 was actually about - still draws here and still passes
			//	through combine_final's grading.
			if (g_pGamePersistent && !g_pGamePersistent->OnRenderPPUI_query())
			{
				R5_PHASE(R5P_ppui);
				g_pGamePersistent->OnRenderPPUI_main();
				ppui_drawn = true;
			}
		}

		//	The volumetric arm goes FIRST, R4's order: inside
		//	r4_rendertarget_phase_combine.cpp CRenderTarget::phase_combine the
		//	phase_combine_volumetric call sits above the phase_sunshafts one.
		//	Both run in "combined" mode, and the screen-space blend is
		//	ONE/INVSRCCOLOR - it reads the destination, so what it reads has to
		//	already include the march; phase_sunshafts below still runs after
		//	both.
		//	The sun march PRODUCES into the volumetric accumulator and the spot
		//	combine CONSUMES it, tonemapping the sum once, so the producer must
		//	run first or the shafts are written after the only pass that would
		//	read them. The accumulator is cleared earlier in the frame, so
		//	neither block needs a clear of its own.
		{
			R5_PHASE(R5P_volsun);
			Target->phase_volumetric_sun();
		}
		{
			//	R4's phase_combine_volumetric - the OTHER volumetric arm, spot
			//	lights rather than the sun cascade. Shares R5P_vol_spot with the
			//	per-light march phase_accumulate already timed (r5.h's comment
			//	on the enum value covers both halves), so the census line adds
			//	this combine draw's cost onto the same bucket the marches paid
			//	into, not a second one.
			R5_PHASE(R5P_vol_spot);
			Target->phase_volumetric_spot();
		}

		//	Shader bus stage 'scene': the combined scene before the bloom (R4: after the MSAA
		//	resolve, before phase_bloom). rt_scene is that scene here.
		r5_bus_phase(ShaderBus::stage_scene);
		r5_bus_readback_capture(ShaderBus::readback_scene, Target->rt_scene._get());

		//	R4's tail after its forward block
		//	(r4_rendertarget_phase_combine.cpp onward): phase_bloom builds the
		//	256x256 chain off the high image the composite wrote alongside the
		//	LDR scene - forward, particles and rain live in the LDR only,
		//	exactly as R4's rt_Generic_1 never sees render_forward - and
		//	combine_2 puts scene + bloom on the swapchain with Anomaly's image
		//	corrections (combine_2_naa.ps). Both run outside the visualiser
		//	gate: phase_bloom skips itself in debug, and phase_combine_final is
		//	what carries the offscreen debug image (and every real frame) to
		//	the swapchain. When the bloom set is unavailable both no-op and the
		//	composite owns the swapchain directly, the pre-bloom shape.
		//
		{
			R5_PHASE(R5P_bloom);
			Target->phase_bloom();
		}

		//	Distortion slot: R4's own mask-production point - post-
		//	forward, post-bloom (r4_rendertarget_phase_combine.cpp:
		//	`phase_bloom();` then the distortion-target clear and
		//	`r_dsgraph_render_distort()`), consumed only later by the final
		//	combine's E[3/4] element - r5's phase_combine_final, below. Gated
		//	the opposite way from the early call above: this is the normal
		//	path, where the bloom MRT set is alive and phase_combine_final does
		//	the actual displacement read.
		if (Target->BloomActive())
		{
			R5_PHASE(R5P_distort);
			render_scene_distort();
		}

		//	R4's slot for the screen-space sun shafts (its phase_combine calls
		//	phase_sunshafts right after the distortion pass): after the shader
		//	bus 'scene' stage and the readback have seen the pre-shaft
		//	radiance, before fog scattering. Neither bloom (reads
		//	rt_bloom_src) nor the distortion mask (writes rt_Distort) touches
		//	rt_scene, so only the bus view of the scene differs from running
		//	it earlier. Self-gating - no-ops unless the mode and the weather
		//	both ask for shafts.
		{
			R5_PHASE(R5P_shafts);
			Target->phase_sunshafts();
		}

		//	R4's SSFX fog scattering arm (CRenderTarget::
		//	phase_ssfx_fog_scattering, rendertarget_phase_blur.cpp), R4's own
		//	position and gate (r4_rendertarget_phase_combine.cpp: `if
		//	(o.ssfx_fog && ps_ssfx_fog_scattering > 0) {
		//	phase_ssfx_fog_scattering(); }`) - after bloom, before R4's own
		//	regular blur-pyramid rebuild (this file's phase_pp_chain).
		{
			R5_PHASE(R5P_ssfx_fog);
			if (RImplementation.o.ssfx_fog && ps_ssfx_fog_scattering > 0.f)
				Target->phase_ssfx_fog_scattering();
		}
		//	R4's SSFX motion blur arm (CRenderTarget::phase_ssfx_motion_blur,
		//	rendertarget_phase_blur.cpp), R4's own position and gate
		//	(r4_rendertarget_phase_combine.cpp: `if (o.ssfx_motionblur &&
		//	ps_ssfx_motionblur.y > 0) { phase_ssfx_motion_blur(); }`) -
		//	immediately after fog scattering, before R4's own blur-pyramid
		//	rebuild. See phase_ssfx_motion_blur's own header comment
		//	(r5_rendertarget.cpp) for the legacy-vs-SSFX mblur arbitration
		//	evidence: R4 has none, and this port does not invent one.
		{
			R5_PHASE(R5P_ssfx_mblur);
			if (RImplementation.o.ssfx_motionblur && ps_ssfx_motionblur.y > 0.f)
				Target->phase_ssfx_motion_blur();
		}
		//	Two post-combine pipelines, selected exactly as R4 selects them
		//	(r4_rendertarget_phase_combine.cpp: `if (!o.ssfx_core) { vanilla }
		//	else { SSS }`); the shared tail is combine_2.
		//
		//	Reset every frame, unconditionally, before TAA gets a chance to set
		//	it - CaptureFrameHistory (below, end of this function) reads this
		//	to decide whether phase_ssfx_taa already refreshed rt_prev_color
		//	itself this frame (see that copy's own comment,
		//	r5_rendertarget.cpp).
		m_taa_history_fresh = false;
		if (RImplementation.o.ssfx_core)
		{
			//	SSS path. R4 runs TAA first, on the scene as the combine and
			//	the fog/motion-blur stages left it, and everything after it -
			//	blur pyramid, bloom, DoF, LUT, gas mask, night/heat vision, fake
			//	scope - works on the TAA output. SMAA never runs here, whatever
			//	r2_smaa says. Neither ping-pong flag has moved yet this frame
			//	(phase_pp_chain resets m_pp_chain itself later; nothing sets
			//	m_smaa_drew on this path), so TAA reads and sharpens rt_scene
			//	in place and the chain starts from there.
			Target->ssfx_core_chain_reset();
			{
				R5_PHASE(R5P_ssfx_taa);
				if (RImplementation.o.ssfx_taa && ps_ssfx_taa.x > 0.f)
					Target->phase_ssfx_taa();
			}

			//	R4's ssfx_PrevPos_Requiered copy (`CopyResource(rt_ssfx_prevPos,
			//	rt_Position)`): AFTER TAA, which binds rt_ssfx_prevPos as
			//	s_previous_depth to reconstruct last frame's position for its
			//	disocclusion test - refreshing the copy before TAA would feed
			//	that test THIS frame's depth as "previous", collapsing the
			//	depth-delta check to zero. One refresh per frame, after every
			//	consumer (AO, IL, SSR, TAA) has read last frame's value, and
			//	before the HUD/scope passes below, none of which write
			//	rt_Position.
			if (ssfx_prevpos_required)
				Target->ssfx_prevpos_update();

			//	R4's order for the rest of the SSS block, counted in the 3DSS
			//	census slot: the full-resolution HUD pass (rt_ssfx_taa +
			//	rt_tempzb), the upscaled position/heat the pp chain's night/heat
			//	vision and fake scope sample, the 3DSS gap fix + reticle, and the
			//	afterupscaling(true) entries drawn on the resolved scene.
			{
				R5_PHASE(R5P_3dss_reticle);
				Target->phase_ssfx_hudfull();
				Target->phase_ssfx_upscale_pos();
				if (scope_3D_fake_enabled)
					Target->phase_3DSSReticle();
				Target->phase_ssfx_afterupscaling();
			}
			//	Foundation task: R4 runs seven separate phase functions in this
			//	slot; collapsing them into ONE call site here is what lets..07 each
			//	add their own stage inside phase_pp_chain() without ever touching
			//	this file again. phase_pp_chain() gates itself on
			//	Device.m_SecondViewport.IsSVPFrame() internally (its own header
			//	comment) - do not add a second IsSVPFrame() check here, it would be
			//	redundant with, not additive to, that gate.
			{
				R5_PHASE(R5P_ppchain);
				Target->phase_pp_chain();
			}
		}
		else
		{
			//	Vanilla path, R4's order: 3DSS reticle, the pp chain, then SMAA
			//	(r4_rendertarget_phase_combine.cpp: `if (scope_3D_fake_enabled)
			//	phase_3DSSReticle();` ... `if (ps_smaa_quality) phase_smaa();`).
			//	No TAA here: R4 only ever runs it on the SSS path.
			//	See CRenderTarget::phase_3DSSReticle()'s own header comment
			//	(r5_rendertarget.cpp) for the copy/bind/state/ drain sequence it
			//	ports.
			{
				R5_PHASE(R5P_3dss_reticle);
				if (scope_3D_fake_enabled)
					Target->phase_3DSSReticle();
			}
			{
				R5_PHASE(R5P_ppchain);
				Target->phase_pp_chain();
			}
			//	R4's SMAA slot exactly (r4_rendertarget_phase_combine.cpp: `if
			//	(ps_smaa_quality) { phase_smaa();... }`), which sits AFTER the
			//	forward/bloom block and BEFORE combine_2 - so the antialiasing runs
			//	on the tonemapped LDR frame and the grading runs on the antialiased
			//	one, the DX11 order. Self-gating on r2_smaa; with it off nothing
			//	here executes and combine_final keeps its rt_scene binding, so the
			//	frame is the pre-SMAA frame bit for bit.
			{
				R5_PHASE(R5P_smaa);
				Target->phase_smaa();
			}
			if (ssfx_prevpos_required)
				Target->ssfx_prevpos_update();
		}
		{
			R5_PHASE(R5P_combine2);
			Target->phase_combine_final();
			//	HDR10 half-res bloom, then lens flare, R4's slot exactly
			//	(r4_rendertarget_phase_combine.cpp): straight after combine_2, before the lens-flare
			//	sprites, the bus 'post' stage and phase_pp - so they work on the unencoded image and
			//	phase_pp's HDR10_ToDisplay_World() encodes the result. On R5 the image is in rt_pp
			//	(pp_begin claims every frame under o.dx11_hdr10), not R4's rt_Color. Counted in the
			//	combine2 census slot. Both no-op when ps_r4_hdr10_{bloom,flare}_on is 0 or the
			//	frame was not claimed.
			if (RImplementation.o.dx11_hdr10)
			{
				r5_hdr10_phase_bloom(*Target);
				r5_hdr10_phase_lens_flare(*Target);
			}
		}

		//	The lens flares and the sun's gradient glare, R4's slot exactly:
		//	after combine_2 (r4_rendertarget_phase_combine.cpp), so they
		//	draw onto the graded frame and never feed the bloom source. The
		//	small sun QUAD is not this call - it draws in the sky phase
		//	(dxEnvironmentRender.cpp, shared) - this is the R5-missing
		//	Render(FALSE, TRUE, TRUE) arm: the flare set and the wide
		//	gradient that make the sun read as a blazing disc on DX11.
		//	Same gate as R4; suppressed under the visualiser so instruments
		//	stay pure.
		if (ps_r2_anomaly_flags.test(R2_AN_FLAG_FLARES) && ps_r2_heatvision == 0 && !r__vkdebug_gbuffer)
		{
			R5_PHASE(R5P_flares);
			g_pGamePersistent->Environment().RenderFlares();
		}

		//	Shader bus stage 'post', R4's slot exactly: after combine_2 and the lens flares,
		//	immediately before phase_pp. The image is rt_pp; the final combine wrote it there
		//	because pp_begin() asks r5_bus_post_needs_image() (see r5_bus_passes.h).
		r5_bus_phase(ShaderBus::stage_post);

		//	The actor/camera post-process, R4's slot exactly
		//	(r4_rendertarget_phase_combine.cpp): after combine_2 AND
		//	after the lens flares, so the flares are inside the effect - on the
		//	PP_Complex path they drew into the same offscreen LDR image
		//	combine_2 wrote, which is precisely what phase_pp reads. Before the
		//	HUD 3D-UI below, which R4 also draws after phase_combine returns.
		//
		//	Self-gating: no-op unless CRenderTarget::pp_begin claimed the frame
		//	back in phase_combine_final, which it only does when an effector is
		//	actually live. With none, combine_2 owns the swapchain exactly as
		//	before and this costs one branch.
		{
			R5_PHASE(R5P_pp);
			Target->phase_pp();
		}

		//	The HUD item / cam-attached 3D UI no longer draws here: it moved into the
		//	forward block above (R5P_ui3d), R4's dev-mt slot before phase_pp, so the
		//	post chain grades and, under HDR10, PQ-encodes it with the scene.
	}

	//	R4_R_render.cpp, after the composite. Drops the fade distance and, when
	//	grass shadows kept the visible lists alive across the frame, frees
	//	them. Must run after the last pass that reads m_visibles.
	if (Details)
		Details->details_clear();

	//	The main menu draws through the post-process UI path, not through
	//	CMainMenu::OnRender: OnRenderPPUI_query() is true while the menu is up,
	//	which makes OnRender skip DoRenderDialogs entirely and leaves the menu
	//	to whoever calls OnRenderPPUI_main. The IN-LEVEL call moved to the
	//	forward block above (AUDIT-10) - the old text here said R5 draws it on
	//	the swapchain "which is where the composited result would have gone
	//	anyway", and that reasoning missed the point: the swapchain is where
	//	the composited result goes AFTER grading, so the overlay skipped every
	//	correction the scene beneath it received. See the comment at the new
	//	site. OnRenderPPUI_PP (the distortion mask pass) IS now called - closes
	//	the gap this comment used to describe. rt_Distort itself was always the
	//	wrong channel for it and still is: it carries heat-shimmer UV offsets
	//	for phase_combine_final, not a menu lens-warp mask, and feeding the
	//	menu's mask into that channel would have pushed garbage through the
	//	displacement read. The contract built instead: rt_menu_color
	//	("$user$menu_color") and rt_menu_mask ("$user$menu_mask"), own targets
	//	(r5_rendertarget.h/.cpp), R4's exact clear value (127/127/0/127) on the
	//	mask alone, and the corpus `distort` shader (r3\distort.ps/.s)
	//	composited to the swapchain - R4's render_menu() in R4's slot, the same
	//	three binds: colour, mask, composite. This call REMAINS, as the menu
	//	path, and is not redundant with the moved one. The forward block sits
	//	under `if (b_loaded && Target && Target->Valid())`, which is FALSE in the
	//	main menu - so moving the call there and deleting it here rendered the
	//	menu not at all: black screen with only the cursor and the stats
	//	overlay, both of which device.cpp draws after seqRender. R4 has this
	//	same two-site shape for this same reason - phase_combine in level,
	//	render_menu() for the menu - and R5 has no render_menu. ppui_drawn keeps
	//	exactly one of the two firing per frame. Nothing is lost by this path
	//	being ungraded: the composite never ran. Gated on OnRenderPPUI_query() -
	//	R4's exact _menu_pp condition. When it is false,
	//	CMainMenu::OnRenderPPUI_main's own internal query() guard draws nothing
	//	(no DoRenderDialogs/RenderFont call), because the menu already drew
	//	through the ordinary CMainMenu::OnRender -> DoRenderDialogs path
	//	earlier this frame - compositing rt_menu_color here would overwrite the
	//	swapchain with an empty target. The plain call in the else branch is
	//	exactly today's pre-behaviour for that case. Layered degrade: missing
	//	TARGET - menu_color_begin() returns FALSE, Create()'s own "menu compositor
	//	targets unavailable" case - costs the whole compositor, falling back to
	//	the direct OnRenderPPUI_main() below, today's exact path. A missing
	//	SHADER (the corpus distort.ps absent or failing to compile) is
	//	menu_distort_composite()'s own problem, not this call site's: it degrades
	//	to a raw copy of rt_menu_color, never to FALSE, because by the time it
	//	runs the menu has already drawn successfully.
	if (!ppui_drawn && g_pGamePersistent)
	{
		R5_PHASE(R5P_ppui);
		if (g_pGamePersistent->OnRenderPPUI_query() && Target && Target->menu_color_begin())
		{
			g_pGamePersistent->OnRenderPPUI_main();
			Target->menu_mask_begin();
			g_pGamePersistent->OnRenderPPUI_PP();
			Target->menu_distort_composite();
		}
		else
			g_pGamePersistent->OnRenderPPUI_main();
	}

	//	See m_prev_view's declaration (r5.h) for the full gating rationale.
	//	This runs only when THIS frame actually drew a real scene from the
	//	main camera - the same three-part gate the scene block itself used plus
	//	!m_svp_frame, matching R4's own !IsSVPFrame() guard on both its capture
	//	sites. This wires the history/reprojection MATRICES live - it does NOT
	//	by itself resolve the static/camera motion-vector arm, and this comment
	//	should not be read as claiming it does. R4's verified consumer-side
	//	path (r__dsgraph_render.cpp's cam_pos/ m_current/m_previous set_c
	//	binds) reads exactly this kind of matrix; R4's G-buffer PS does NOT
	//	ALSO write per-pixel static velocity into rt_ssfx_motion_vectors -
	//	confirmed, not unresolved (see rt_MotionVectors' own comment,
	//	r5_rendertarget.h, for the full contract: no BASE/STATIC-pass writer,
	//	rain's forward pass writes velocity/mask to slot 2 separately,
	//	dynamic/skinned production remains an open corpus prerequisite). What
	//	this call DOES do unambiguously: turn
	//	m_prev_view/m_prev_project/m_prev_full from declared-but-inert members
	//	into a real, live, per-frame, correctly-gated value a future screen-
	//	space consumer can read. The ELSE matters as much as the IF: camera
	//	cuts must not retain old history, which is exactly what a silent skip
	//	would violate. A menu_only frame, an SVP frame, or a not-yet-loaded/
	//	invalid Target frame is a gap a consumer must not bridge with a multi-
	//	frame-stale reference and reproject as if it were one frame old - TAA-
	//	style velocity clamping assumes ~one frame of motion, and a reference
	//	several seconds old (a paused menu) or from the wrong camera (SVP)
	//	would either explode the computed "motion" or reproject against the
	//	scope camera's geometry. Invalidating here forces the first REAL frame
	//	after any such gap to see m_history_valid == false and treat itself as
	//	frame one again, same as the literal first frame after a reset -
	//	exactly the contract "first frame contains no garbage" criterion, re-
	//	applied at every gap, not just at process start.
	if (!menu_only && b_loaded && Target && Target->Valid() && !m_svp_frame)
		CaptureFrameHistory();
	else
		m_history_valid = false;

	//	The in-game console, the stats block and the dialog path all draw after
	//	this returns, inheriting whatever scope is left open here - device.cpp
	//	runs them between seqRender and End(). If this is not an open scope on
	//	the swapchain image, their draws are recorded against nothing and the
	//	only symptom is missing UI, with no validation message. The menu is
	//	unaffected because it goes through OnRenderPPUI_main above, inside the
	//	scope. Wall-clock throttled like the other * VK instruments: a frame-
	//	count gate ties the cadence to the framerate, firing constantly on a
	//	menu and once a minute in a heavy scene.
	static u32 s_ui_next = 0;
	if (RenderDebug::Enabled() && r5_throttled(s_ui_next, 10000))
	{
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK UI handoff: scope %s, color[0] %s swapchain format",
		    RenderScopeVK.IsOpen() ? "open" : "CLOSED",
		    RenderScopeVK.ColorFormat(0) == HWVK.swapchain_format ? "==" : "!=");
	}

	//	Phase census -------------------------------------------------------
	//	Where the frame goes, per phase, once a second. The question it exists
	//	to answer: R5 beats DX11 on a heavy grass scene and loses to it by 6.5
	//	ms on a light one at the same geometry, which is the signature of a
	//	FIXED per-frame cost that does not scale with scene content. Per-draw
	//	work cannot produce that shape, so the cost has to be named pass by
	//	pass. Accumulated every frame, printed on a wall clock - never a frame
	//	count, for the reason every other instrument in this file gives.
	{
		static u64 s_edge[4] = {};
		static u64 s_render_ticks = 0;
		static u32 s_census_frames = 0;
		static u32 s_census_next = 0;
		static u32 s_smap_resizes = 0;
		//	Camera-basis motion for the window, using the SAME three vectors and
		//	the SAME epsilon CLight_R5::hud_to_world_apply's basis-move gate
		//	uses (r5.h), so the HUD reset-versus-apply ratio on the 'VK smap:'
		//	line can be read against whether the camera was moving at all
		//	during that window. s_cam_sampled, not s_census_frames, is the
		//	denominator: the first sampled frame has no previous basis to diff
		//	against, and the sample only runs under RenderDebug::Enabled(), so a window's
		//	comparable population is exactly the frames that had a live
		//	previous sample. Never derive a rate from s_census_frames here -
		//	that is the walk counters' denominator, not this one's.
		static Fvector s_cam_prev_pos = {0, 0, 0};
		static Fvector s_cam_prev_dir = {0, 0, 0};
		static Fvector s_cam_prev_right = {0, 0, 0};
		static bool s_cam_have_prev = false;
		static u32 s_cam_moved = 0;
		static u32 s_cam_sampled = 0;

		//	RenderDebug::Enabled() read at the site, never cached - the gate's own rule.
		if (RenderDebug::Enabled())
		{
			s_render_ticks += CPU::QPC() - t_render0;
			//	The edges are the PREVIOUS frame's submit and present and THIS
			//	frame's wait and acquire - EndFrame has not run yet when this
			//	executes. Over a one-second window that one-frame skew is not
			//	measurable, and pulling the report into EndFrame instead would put
			//	it outside the function whose phases it is describing.
			s_edge[0] += FrameLoopVK.edge_wait;
			s_edge[1] += FrameLoopVK.edge_acquire;
			s_edge[2] += FrameLoopVK.edge_submit;
			s_edge[3] += FrameLoopVK.edge_present;
			++s_census_frames;
			if (s_cam_have_prev)
			{
				++s_cam_sampled;
				if (!s_cam_prev_pos.similar(Device.vCameraPosition, EPS) ||
				    !s_cam_prev_dir.similar(Device.vCameraDirection, EPS) ||
				    !s_cam_prev_right.similar(Device.vCameraRight, EPS))
					++s_cam_moved;
			}
			s_cam_prev_pos.set(Device.vCameraPosition);
			s_cam_prev_dir.set(Device.vCameraDirection);
			s_cam_prev_right.set(Device.vCameraRight);
			s_cam_have_prev = true;
		}
		//	g_r5_smap_resizes is incremented live by
		//	ensure_spot_smap_size/ensure_point_smap_size (r5_rendertarget.cpp)
		//	- folded into the window sum and reset here so it never double-
		//	counts across two reports.
		s_smap_resizes += g_r5_smap_resizes;
		g_r5_smap_resizes = 0;
		//	Nothing owns the child accumulator between frames: render_scene_smap
		//	charges its slot from outside any scope, so the residue would ride
		//	into the next frame's first scope and be subtracted from it.
		g_r5_phase_child = 0;

		if (RenderDebug::Enabled() && s_census_frames && r5_throttled(s_census_next, 1000))
		{
			//	r5.h eR5Phase declaration order, so the line reads as a frame
			//	rather than as a leaderboard, and so every log ever captured
			//	stays column-comparable. Two slots are now out of execution
			//	order against it - 'smap' executes after 'rain' and 'ssfxSSS',
			//	matching R4's sequence - and the declaration order is kept
			//	anyway: reordering the columns would break line-for-line diffs
			//	against every earlier capture, which is worth more than the
			//	reading order of two adjacent numbers.
			static const char* const s_name[] =
			{
				"hom", "skyL", "sceneBg", "flat*", "walk", "admit", "sort", "draw", "fluid", "dyn",
				"partG", "hud", "lods", "details", "wmark", "ssfxData", "smap", "rain",
				//	The ssfx slots follow their enum positions exactly: sss
				//	right after rain, ssr/water right after comp, fog right
				//	after bloom (r5.h eR5Phase is the order contract). ssfxRain
				//	right after ssfxWat (R5P_ssfx_rain sits between
				//	R5P_ssfx_water and R5P_forward), ssfxM blur right after
				//	ssfxFog (R5P_ssfx_mblur sits between R5P_ssfx_fog and
				//	R5P_ppchain) - same "follow the enum" contract as the Wave
				//	3b slots above. ssfxTaa sits right after smaa (R5P_ssfx_taa
				//	is between R5P_smaa and R5P_combine2) - LAST of the three
				//	The late slots, matching this file's own TAA-last ordering
				//	clause.
				"ssfxSSS",
				//	SmapS/smapP sit right after accum because they are NESTED
				//	in it - the per-light depth passes run inside
				//	phase_accumulate, so accum's exclusive time already
				//	excludes them and reading them adjacently is what makes the
				//	set interpretable. smapP is the six-face point walk, one
				//	timer for all six faces same as smapS covers one spot
				//	light's walk regardless of caster count.
				"skyD", "water", "distort", "accum", "smapS", "smapP", "vspot", "emis", "ssao", "comp",
				"ssfxSSR", "ssfxWat", "ssfxRain",
				"fwd", "volsun", "shafts", "lum", "bloom", "ssfxFog", "ssfxMblur", "3dss", "ppchain", "smaa", "ssfxTaa", "comb2",
				"flares", "pp", "ui3d", "ppui"
			};
			//	Unsized on purpose: a slot added to eR5Phase without a name here
			//	would otherwise leave a null in the array and print through a
			//	null %s. This turns that into a build error.
			static_assert(sizeof(s_name) / sizeof(s_name[0]) == R5P_COUNT,
			              "eR5Phase and the census name list are out of step");
			const double k = 1000.0 / (double(CPU::qpc_freq) * double(s_census_frames));

			string4096 line;
			line[0] = 0;
			float total = 0.f, other = 0.f;
			for (u32 i = 0; i < R5P_COUNT; ++i)
			{
				const float ms = float(double(g_r5_phase_ticks[i]) * k);
				total += ms;
				//	Under 50 us a phase is noise against the 6-7 ms of real
				//	frame cost being measured, and thirty of them would push
				//	the real entries off the end of the line. Collapsed, not
				//	count toward TOTAL, so the arithmetic still closes.
				if (ms < 0.05f)
				{
					other += ms;
					continue;
				}
				string64 entry;
				xr_sprintf(entry, "%s %.2f ", s_name[i], ms);
				xr_strcat(line, entry);
			}
			{
				string64 entry;
				xr_sprintf(entry, "other %.2f", other);
				xr_strcat(line, entry);
			}

			const float render_ms = float(double(s_render_ticks) * k);
			//	TOTAL vs Render vs the overlay: Render here is this function's
			//	own wall clock, so `unattr` is what runs inside CRender::Render
			//	that no scope covers. The overlay's RENDER figure
			//	(xrEngine/Stats.cpp) is WIDER still - device.cpp times Begin() +
			//	seqRender + the stats draw + End() - so the edges below are
			//	inside RENDER too, and the comparison to make is (TOTAL +
			//	unattr + edges) against RENDER; whatever is left over is the
			//	engine's own per-frame work plus the console and UI draws that
			//	follow this function.
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK cost: %s | TOTAL %.2f of Render %.2f (unattr %.2f) | "
			    "edges wait %.2f acquire %.2f submit %.2f present %.2f | %u frames",
			    line, total, render_ms, render_ms - total,
			    float(double(s_edge[0]) * k), float(double(s_edge[1]) * k),
			    float(double(s_edge[2]) * k), float(double(s_edge[3]) * k),
			    s_census_frames);
			//	The scene-begin cost split. vk_stats' "scene begin" PassCost
			//	bracket (vkRenderTarget.h/.cpp) spans from
			//	RenderScopeVK.ClearColorSlotsNextOpen("scene begin",...) in
			//	CRenderTarget::phase_scene_begin (r5_rendertarget.cpp) to the
			//	next scope switch, which is phase_wallmarks' r5_set_single_RT
			//	(rt_Color+depth only, a different attachment set) - so every
			//	phase between those two points, and ONLY those phases, belong
			//	in this sum: sceneBg (the clears/binds themselves) + flat*
			//	(render_scene_flat's residual) + walk + admit + sort + draw
			//	(render_scene_flat's four sub-phases) + fluid (the
			//	volumetricfog update loop between flat and dynamic) + dyn +
			//	partG + hud + lods + details. Any gap between SUM and vk_stats'
			//	own "scene begin" cpu figure is the loop housekeeping the
			//	ScopedStepTick guards do not cover (render_scene_flat's own
			//	comment) plus whatever CRenderTarget::phase_scene_begin does
			//	outside its own R5_PHASE bracket - report it, do not absorb it.
			{
				const float ms_scene_begin = float(double(g_r5_phase_ticks[R5P_scene_begin]) * k);
				const float ms_flat = float(double(g_r5_phase_ticks[R5P_flat]) * k);
				const float ms_walk = float(double(g_r5_phase_ticks[R5P_walk]) * k);
				const float ms_admit = float(double(g_r5_phase_ticks[R5P_admit]) * k);
				const float ms_sort = float(double(g_r5_phase_ticks[R5P_sort]) * k);
				const float ms_draw = float(double(g_r5_phase_ticks[R5P_draw]) * k);
				const float ms_fluid = float(double(g_r5_phase_ticks[R5P_fluid]) * k);
				const float ms_dyn = float(double(g_r5_phase_ticks[R5P_dynamic]) * k);
				const float ms_partg = float(double(g_r5_phase_ticks[R5P_part_gb]) * k);
				const float ms_hud = float(double(g_r5_phase_ticks[R5P_hud]) * k);
				const float ms_lods = float(double(g_r5_phase_ticks[R5P_lods]) * k);
				const float ms_details = float(double(g_r5_phase_ticks[R5P_details]) * k);
				const float sum = ms_scene_begin + ms_flat + ms_walk + ms_admit + ms_sort + ms_draw +
					ms_fluid + ms_dyn + ms_partg + ms_hud + ms_lods + ms_details;
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK scene begin: sceneBg %.2f flat* %.2f walk %.2f admit %.2f "
				    "sort %.2f draw %.2f fluid %.2f dyn %.2f partG %.2f hud %.2f lods %.2f details %.2f | "
				    "SUM %.2f ms/frame (compare to vk_stats 'scene begin' cpu) | walk tested %u/frame, admitted %u/frame | sky-mv drew %u | %u frames",
				    ms_scene_begin, ms_flat, ms_walk, ms_admit, ms_sort, ms_draw, ms_fluid, ms_dyn,
				    ms_partg, ms_hud, ms_lods, ms_details, sum,
				    u32(g_r5_scenebegin_visuals / s_census_frames), u32(g_r5_scenebegin_admitted / s_census_frames),
				    s_sky_mv_frames, s_census_frames);
			}
			//	W5-D2: 'VK dyn split:' (nothing printed for a window with no
			//	dynamic frame), then reset.
			r5_dyn_probe_flush();
			//	5A-0b: 'VK smap dyn apply:' (nothing printed for a window with no
			//	timed shadow-caster call), then reset.
			r5_smap_dyn_apply_flush(s_census_frames);
			//	W5-D4: 'VK mdi probe:' (nothing printed for a window with no key
			//	frame), then reset.
			r5_mdi_probe_flush(s_census_frames);
			//	5B: 'VK mdi:' (nothing printed for a window with no queued
			//	draw and no cross-check), then reset.
			r5_mdi_stats_flush(s_census_frames);
			//	Of the ~1.3 us/admitted the cross-capture regression found in
			//	'draw', how much is descriptor/state churn (bind+lmat+cull,
			//	charged once PER RUN) versus real submission (lod+submit,
			//	charged PER DRAW)? SUM is compared to THIS report's own ms_draw
			//	above, not vk_stats, because ms_draw already IS the vk_stats-
			//	comparable figure ('VK scene begin:' prints it against
			//	'vk_stats scene begin cpu' one line up); remainder is loop
			//	iteration/budget-check housekeeping this split's buckets do not
			//	cover, same shape as walk/admit's own residual - printed, never
			//	absorbed into a bucket.
			{
				//	Recomputed rather than shared with the 'VK scene begin:'
				//	block above: that block's own ms_draw is a LOCAL closed
				//	over by its own braces, out of scope
				//	here - same g_r5_phase_ticks[R5P_draw]*k expression,
				//	still the identical window (g_r5_phase_ticks is not
				//	reset until the very end of this report, below).
				const float ms_draw = float(double(g_r5_phase_ticks[R5P_draw]) * k);
				const float ms_lod = float(double(g_draw_split_lod_ticks) * k);
				const float ms_bind = float(double(g_draw_split_bind_ticks) * k);
				const float ms_lmat = float(double(g_draw_split_lmat_ticks) * k);
				const float ms_cull = float(double(g_draw_split_cull_ticks) * k);
				const float ms_submit = float(double(g_draw_split_submit_ticks) * k);
				const float draw_sum = ms_lod + ms_bind + ms_lmat + ms_cull + ms_submit;
				const u32 draws_per_frame = u32(g_draw_split_draws / s_census_frames);
				const u64 draw_split_total_ticks = g_draw_split_lod_ticks + g_draw_split_bind_ticks +
					g_draw_split_lmat_ticks + g_draw_split_cull_ticks + g_draw_split_submit_ticks;
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK draw split: lod %.3f bind %.3f lmat %.3f cull %.3f "
				    "submit %.3f | SUM %.3f remainder %.3f ms/frame (draw %.3f) | draws %u runs %u ring %uKB | "
				    "%.2f us/draw | %u frames",
				    ms_lod, ms_bind, ms_lmat, ms_cull, ms_submit, draw_sum, ms_draw - draw_sum, ms_draw,
				    draws_per_frame, u32(g_draw_split_runs / s_census_frames),
				    u32(g_draw_split_ring_bytes / s_census_frames / 1024),
				    g_draw_split_draws ? float(double(draw_split_total_ticks) * 1000000.0 /
				                               (double(CPU::qpc_freq) * double(g_draw_split_draws)))
				                        : 0.f,
				    s_census_frames);
				//	Own line: the 'VK draw split:' format above is parsed.
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK lmat elide: lmat applied %u elided %u (%u frames, %u runs/frame, %.1f%% elided)",
				    m_lmat_applied, m_lmat_elided, s_census_frames,
				    u32((m_lmat_applied + m_lmat_elided) / s_census_frames),
				    (m_lmat_applied + m_lmat_elided)
				        ? 100.f * float(m_lmat_elided) / float(m_lmat_applied + m_lmat_elided)
				        : 0.f);
				m_lmat_applied = 0;
				m_lmat_elided = 0;
				g_draw_split_lod_ticks = 0;
				g_draw_split_bind_ticks = 0;
				g_draw_split_lmat_ticks = 0;
				g_draw_split_cull_ticks = 0;
				g_draw_split_submit_ticks = 0;
				g_draw_split_draws = 0;
				g_draw_split_runs = 0;
				g_draw_split_ring_bytes = 0;
			}
			//	Must read 0 once every bucket size a scene actually uses has
			//	been touched once (warm-up) - see ensure_spot_smap_size's own
			//	comment (r5_rendertarget.cpp) for what counts as a resize here
			//	(an actual GPU allocation, never a bucket-to-bucket repoint).
			//	THREE counter groups follow, kept visibly separate because
			//	their denominators differ: the walk-site group counts
			//	light-slot walks, the basis-gate group counts HUD-light apply
			//	brackets, and the camera lane counts frames that had a
			//	previous basis to diff against. Never divide one group's
			//	numerator by another group's denominator.
			//	The first two answer different questions - the gate says how
			//	often the >EPS basis-move test fired, the walk-site says what
			//	the walk then did - and a DISAGREEMENT between them is itself
			//	the finding: hud resets/frame well above hud gate resets/frame
			//	means something other than the basis move is driving the HUD
			//	walk, and gate resets with no matching walk reset means the
			//	gate fired on a slot that had nothing cached to drop. The
			//	camera lane is what makes the reset/apply ratio attributable:
			//	a window with resets == applies and a still camera means
			//	something other than movement is dropping the frozen list.
			//	`n/a`, never a zero rate, when a kind's walk population was
			//	EMPTY for the whole window. A 0.00 reads as "walks ran and
			//	none of them were fresh", a different and much stronger claim
			//	than "this kind never reached the walk". An empty HUD
			//	population is a NORMAL state rather than a defect:
			//	render_smap_static_cached is reached only from
			//	render_spot_smap and render_point_smap, both gated on
			//	CLight_R5::is_shadowing(), so a non-shadowing HUD light can
			//	never appear here at all, while a shadowing hud_mode light
			//	does appear whenever it is active and admitted. Both kinds
			//	keep identical field names and order either way, so the two
			//	stay diffable against each other line-for-line.
			string128 cache_row[2];
			for (u32 kind = 0; kind < 2; ++kind)
			{
				if (s_static_cache_fresh[kind] + s_static_cache_frozen[kind])
					xr_sprintf(cache_row[kind], "fresh %.2f frozen %.2f reset|retry %.2f",
					    float(s_static_cache_fresh[kind]) / float(s_census_frames),
					    float(s_static_cache_frozen[kind]) / float(s_census_frames),
					    float(s_static_cache_reset[kind]) / float(s_census_frames));
				else
					xr_sprintf(cache_row[kind], "fresh n/a frozen n/a reset|retry n/a");
			}
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap: %u resizes this frame (%.3f avg/frame over %u frames) | buckets 768/1024/1280/1536 | "
			    "static-cache per light-slot walk/frame - world %s, hud %s | hud basis gate per HUD-light apply/frame "
			    "(different denominator, do not compare to the counts left of this) - applies %.2f resets %.2f | "
			    "camera basis moved %u of %u sampled frames (third denominator, EPS gate, same test as hud basis)",
			    s_smap_resizes, float(s_smap_resizes) / float(s_census_frames), s_census_frames,
			    cache_row[0], cache_row[1],
			    float(g_r5_hud_basis_applies) / float(s_census_frames),
			    float(g_r5_hud_basis_resets) / float(s_census_frames),
			    s_cam_moved, s_cam_sampled);
			ZeroMemory(s_static_cache_fresh, sizeof(s_static_cache_fresh));
			ZeroMemory(s_static_cache_frozen, sizeof(s_static_cache_frozen));
			ZeroMemory(s_static_cache_reset, sizeof(s_static_cache_reset));
			g_r5_hud_basis_applies = 0;
			g_r5_hud_basis_resets = 0;
			//	Event counts, never slot counts - position/
			//	rotation/cone/range/point_shadow each zero all 6
			//	m_static_caster_frames slots per event; spot_activate
			//	zeroes exactly 1 (slot 0 only). See r5.h's own extern
			//	declaration comment for the reset site each counts.
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK caster reset causes (events, x6 slots unless noted): "
			    "position %u rotation %u cone %u range %u | spot_activate %u (x1 slot) | point_shadow_reenable %u",
			    g_r5_br_reset_position, g_r5_br_reset_rotation, g_r5_br_reset_cone, g_r5_br_reset_range,
			    g_r5_br_reset_spot_activate, g_r5_br_reset_point_shadow);
			g_r5_br_reset_position = 0;
			g_r5_br_reset_rotation = 0;
			g_r5_br_reset_cone = 0;
			g_r5_br_reset_range = 0;
			g_r5_br_reset_spot_activate = 0;
			g_r5_br_reset_point_shadow = 0;
			//	Window counters only - s_cam_have_prev and the stashed basis
			//	deliberately survive, so the first frame of the next window
			//	still has a predecessor to diff against.
			s_cam_moved = 0;
			s_cam_sampled = 0;
			//	The frozen shadow-replay cost split - see the probe's own
			//	comment (render_smap_static_cached, this file) for the
			//	hypotheses it settles. 'switches' vs 'draws' says whether the
			//	replay list is element-diverse (grouping can help) or already
			//	grouped (it cannot); set_Element vs Render says which side of
			//	the per-draw pair actually owns the time.
			if (g_smap_replay_draws)
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap replay: %u draws | %u element switches (%.1f%%) | "
				    "set_Element %.2f ms/frame | Render %.2f ms/frame | %.1f us/draw",
				    g_smap_replay_draws, g_smap_replay_elem_switches,
				    100.f * float(g_smap_replay_elem_switches) / float(g_smap_replay_draws),
				    float(double(g_smap_replay_setelem_ticks) * k),
				    float(double(g_smap_replay_render_ticks) * k),
				    float(double(g_smap_replay_setelem_ticks + g_smap_replay_render_ticks) * 1000.0 /
				          (double(CPU::qpc_freq) * double(g_smap_replay_draws)) * 1000.0));
			g_smap_replay_setelem_ticks = 0;
			g_smap_replay_render_ticks = 0;
			g_smap_replay_elem_switches = 0;
			g_smap_replay_draws = 0;
			//	SmapSplit: gather/cull/resolve/draw/setup breakdown per
			//	shadow-map kind, one line each so a heterogeneous format (sun
			//	has no "gathered" concept, point alone has a real "faces"
			//	count) does not have to be forced into one shared template.
			//	Each SUM is compared to the SAME g_r5_phase_ticks[] figure
			//	the top-level 'VK cost:' line already prints for that pass
			//	(smap/smapS/smapP/rain) - still valid here, not reset until
			//	below.
			{
				//	`cull` below is DERIVED (loop minus resolve minus draw),
				//	never measured directly - loop_ticks already contains
				//	resolve/draw's own span (see g_sun_split_loop_ticks'
				//	declaration comment), so adding a fourth measured bucket
				//	would double-count. `_max(0.f, ..)` is a DISPLAY-only clamp
				//	against float rounding on three independently-accumulated
				//	QPC sums; the unclamped subtraction still feeds nothing
				//	else, so it cannot hide a real negative here. Invariant:
				//	SUM never adds resolve/draw a second time
				//	(gather+setup+loop only - loop already covers
				//	cull+resolve+draw), remainder is ALWAYS signed (%+.3f), and
				//	a remainder < 0 (bucket exceeds parent, which the
				//	derivation above is meant to prevent) prints an explicit
				//	marker instead of a quiet negative number.
				const float ms_smap_sun = float(double(g_r5_phase_ticks[R5P_smap]) * k);
				const float ms_gather = float(double(g_sun_split_gather_ticks) * k);
				const float ms_loop = float(double(g_sun_split_loop_ticks) * k);
				const float ms_resolve = float(double(g_sun_split_resolve_ticks) * k);
				const float ms_draw = float(double(g_sun_split_draw_ticks) * k);
				const float ms_setup = float(double(g_sun_split_setup_ticks) * k);
				const float ms_cullcpu = float(double(g_sun_split_cullcpu_ticks) * k);
				const float ms_cull = _max(0.f, ms_loop - ms_resolve - ms_draw);
				const float sun_sum = ms_gather + ms_setup + ms_loop;
				const float sun_remainder = ms_smap_sun - sun_sum;
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap split: sun gather %.3f setup %.3f loop %.3f "
				    "(cull~%.3f resolve %.3f draw %.3f) | SUM %.3f remainder %+.3f ms/frame (smap %.3f%s, "
				    "independent census window vs vk_stats 'smap begin' cpu - treat close values as "
				    "corroboration, not identity) | sectors %u gathered n/a(map,not-list) castable %u/%u "
				    "excludedStatic %u (SunCastableList: precomputed once/level, no longer re-tested per "
				    "cascade) | tested %u "
				    "rejType %u rejNoSector %u rejUnreached %u rejFrustum %u resolved %u drawn %u "
				"budget-breaks n/a | static multipass elems/frame - strict %u forward %u | %u frames | "
				    "cull-cpu %.3f ms/frame (the cull's own CPU time, worker or inline; not in SUM)",
				    ms_gather, ms_setup, ms_loop, ms_cull, ms_resolve, ms_draw, sun_sum, sun_remainder,
				    ms_smap_sun, sun_remainder < 0.f ? " -- IMPOSSIBLE: bucket exceeds parent" : "",
				    u32(g_sun_split_sectors_reached / s_census_frames),
				    u32(m_sun_castable.size()), u32(Visuals.size()), m_sun_castable_excluded,
				    u32(g_sun_split_tested / s_census_frames),
				    u32(g_sun_split_rejected_type / s_census_frames),
				    u32(g_sun_split_rejected_no_sector / s_census_frames),
				    u32(g_sun_split_rejected_unreached / s_census_frames),
				    u32(g_sun_split_rejected_frustum / s_census_frames),
				    u32(g_sun_split_resolved / s_census_frames), u32(g_sun_split_drawn / s_census_frames),
				    u32(s_sun_strict_multipass / s_census_frames),
				    u32(s_sun_forward_multipass / s_census_frames), s_census_frames, ms_cullcpu);
				g_sun_split_gather_ticks = 0;
				g_sun_split_loop_ticks = 0;
				g_sun_split_resolve_ticks = 0;
				g_sun_split_draw_ticks = 0;
				g_sun_split_setup_ticks = 0;
				g_sun_split_cullcpu_ticks = 0;
				g_sun_split_sectors_reached = 0;
				g_sun_split_tested = 0;
				g_sun_split_rejected_type = 0;
				g_sun_split_rejected_no_sector = 0;
				g_sun_split_rejected_unreached = 0;
				g_sun_split_rejected_frustum = 0;
				g_sun_split_resolved = 0;
				g_sun_split_drawn = 0;
				s_sun_strict_multipass = 0;
				s_sun_forward_multipass = 0;
				//	4A-0b: where the sun remainder above goes - see the
				//	s_sun_dyn_* declaration comment for what each bucket spans.
				//	Printed as a separate line so the line above keeps its
				//	exact format. `unattributed` is what is still left of the
				//	remainder after these four buckets (signed).
				{
					const float ms_dyn_query = float(double(s_sun_dyn_query_ticks) * k);
					const float ms_dyn_render = float(double(s_sun_dyn_render_ticks) * k);
					const float ms_tsh_drain = float(double(s_sun_tsh_drain_ticks) * k);
					const float ms_details = float(double(s_sun_details_ticks) * k);
					const float ms_buckets = ms_dyn_query + ms_dyn_render + ms_tsh_drain + ms_details;
					VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap split: sun remainder dyn_query %.3f dyn_render %.3f "
					    "tsh_drain %.3f details %.3f | BUCKETS %.3f of remainder %+.3f, unattributed %+.3f ms/frame | "
					    "dyn casters %u renderable_Render calls %u /frame | distinct renderables by cascades "
					    "rendered into: x1 %u x2 %u x3+ %u /frame | tsh entries %u /frame | detail cascades %u /frame | "
					    "%u frames",
					    ms_dyn_query, ms_dyn_render, ms_tsh_drain, ms_details, ms_buckets, sun_remainder,
					    sun_remainder - ms_buckets, u32(s_sun_dyn_casters / s_census_frames),
					    u32(s_sun_dyn_calls / s_census_frames), u32(s_sun_dyn_mult[1] / s_census_frames),
					    u32(s_sun_dyn_mult[2] / s_census_frames),
					    u32(s_sun_dyn_mult[R5_SMAP_CASCADES] / s_census_frames),
					    u32(s_sun_tsh_entries / s_census_frames), u32(s_sun_details_drawn / s_census_frames),
					    s_census_frames);
					s_sun_dyn_query_ticks = 0;
					s_sun_dyn_render_ticks = 0;
					s_sun_tsh_drain_ticks = 0;
					s_sun_details_ticks = 0;
					s_sun_dyn_casters = 0;
					s_sun_dyn_calls = 0;
					s_sun_tsh_entries = 0;
					s_sun_details_drawn = 0;
					ZeroMemory(s_sun_dyn_mult, sizeof(s_sun_dyn_mult));
					//	W5-D1: 'VK sun casc[0..2]:' / 'VK sun texel:' / 'VK sun c2 stab:'
					//	(nothing printed for a window with no sun frame), then reset.
					r5_sun_probe_flush(k, s_census_frames);
				}
			}
			{
				const float ms_smap_spot = float(double(g_r5_phase_ticks[R5P_smap_spot]) * k);
				const float ms_gather = float(double(g_smap_split_gather_ticks[SMAP_SPLIT_SPOT]) * k);
				const float ms_cull = float(double(g_smap_split_cull_ticks[SMAP_SPLIT_SPOT]) * k);
				const float ms_resolve = float(double(g_smap_split_resolve_ticks[SMAP_SPLIT_SPOT]) * k);
				const float ms_draw = float(double(g_smap_split_draw_ticks[SMAP_SPLIT_SPOT]) * k);
				const float ms_setup = float(double(g_smap_split_setup_ticks[SMAP_SPLIT_SPOT]) * k);
				const float spot_sum = ms_gather + ms_cull + ms_resolve + ms_draw + ms_setup;
				const float spot_remainder = ms_smap_spot - spot_sum;
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap split: spot gather %.3f cull %.3f resolve %.3f "
				    "draw %.3f setup %.3f | SUM %.3f remainder %+.3f ms/frame (smapS %.3f%s, compare to "
				    "vk_stats 'spot smap begin' cpu) | sectors %u gathered %u drawn %u budget-breaks n/a | "
				    "static multipass elems/frame - strict %u forward %u | %u frames",
				    ms_gather, ms_cull, ms_resolve, ms_draw, ms_setup, spot_sum, spot_remainder,
				    ms_smap_spot, spot_remainder < 0.f ? " -- IMPOSSIBLE: bucket exceeds parent" : "",
				    u32(g_smap_split_sectors_reached[SMAP_SPLIT_SPOT] / s_census_frames),
				    u32(g_smap_split_gathered[SMAP_SPLIT_SPOT] / s_census_frames),
				    u32(g_smap_split_drawn[SMAP_SPLIT_SPOT] / s_census_frames),
				    u32(s_smap_strict_multipass[SMAP_SPLIT_SPOT] / s_census_frames),
				    u32(s_smap_forward_multipass[SMAP_SPLIT_SPOT] / s_census_frames), s_census_frames);
				//	4A-0b: the per-spot fixed cost vs draw cost the line above
				//	cannot separate (see the s_spot_* declaration comment).
				//	scope = the existing setup bucket read above; other = total
				//	minus every timed piece (epilogue + untimed gap); caller-side
				//	= what R5P_smap_spot holds beyond render_spot_smap itself
				//	(scissor, the scope reopen after it).
				{
					const float sp_prep = float(double(s_spot_prep_ticks) * k);
					const float sp_static = float(double(s_spot_static_ticks) * k);
					const float sp_dyn = float(double(s_spot_dyn_ticks) * k);
					const float sp_detail = float(double(s_spot_detail_ticks) * k);
					const float sp_total = float(double(s_spot_total_ticks) * k);
					const float sp_other = sp_total - sp_prep - ms_setup - sp_static - sp_dyn - sp_detail;
					const double per_spot = s_spot_lights ? double(s_census_frames) / double(s_spot_lights) : 0.0;
					VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap split: spot fixed prep %.3f scope %.3f other %+.3f | "
					    "draw static %.3f dyn %.3f detail %.3f | total %.3f (smapS %.3f, caller-side %+.3f) ms/frame | "
					    "per spot fixed %.3f draw %.3f ms | spots %.2f zero-draw %.2f /frame | %u frames",
					    sp_prep, ms_setup, sp_other, sp_static, sp_dyn, sp_detail, sp_total, ms_smap_spot,
					    ms_smap_spot - sp_total, float(double(sp_prep + ms_setup + sp_other) * per_spot),
					    float(double(sp_static + sp_dyn + sp_detail) * per_spot),
					    float(s_spot_lights) / float(s_census_frames),
					    float(s_spot_zero_draw) / float(s_census_frames), s_census_frames);
					s_spot_prep_ticks = 0;
					s_spot_static_ticks = 0;
					s_spot_dyn_ticks = 0;
					s_spot_detail_ticks = 0;
					s_spot_total_ticks = 0;
					s_spot_lights = 0;
					s_spot_zero_draw = 0;
				}
			}
			{
				const float ms_smap_point = float(double(g_r5_phase_ticks[R5P_smap_point]) * k);
				const float ms_gather = float(double(g_smap_split_gather_ticks[SMAP_SPLIT_POINT]) * k);
				const float ms_cull = float(double(g_smap_split_cull_ticks[SMAP_SPLIT_POINT]) * k);
				const float ms_resolve = float(double(g_smap_split_resolve_ticks[SMAP_SPLIT_POINT]) * k);
				const float ms_draw = float(double(g_smap_split_draw_ticks[SMAP_SPLIT_POINT]) * k);
				const float ms_setup = float(double(g_smap_split_setup_ticks[SMAP_SPLIT_POINT]) * k);
				const float point_sum = ms_gather + ms_cull + ms_resolve + ms_draw + ms_setup;
				const float point_remainder = ms_smap_point - point_sum;
				//	`faces` reuses g_smap_face_passes - read here, BEFORE its
				//	own reset a few lines below (that reset belongs to the
				//	pre-existing 'VK smap face:' line; this one only reads).
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap split: point gather %.3f cull %.3f resolve %.3f "
				    "draw %.3f setup %.3f | SUM %.3f remainder %+.3f ms/frame (smapP %.3f%s, compare to "
				    "vk_stats 'point smap begin' cpu) | sectors %u gathered %u drawn %u faces %u "
				    "budget-breaks n/a | static multipass elems/frame - strict %u forward %u | %u frames",
				    ms_gather, ms_cull, ms_resolve, ms_draw, ms_setup, point_sum, point_remainder,
				    ms_smap_point, point_remainder < 0.f ? " -- IMPOSSIBLE: bucket exceeds parent" : "",
				    u32(g_smap_split_sectors_reached[SMAP_SPLIT_POINT] / s_census_frames),
				    u32(g_smap_split_gathered[SMAP_SPLIT_POINT] / s_census_frames),
				    u32(g_smap_split_drawn[SMAP_SPLIT_POINT] / s_census_frames), g_smap_face_passes,
				    u32(s_smap_strict_multipass[SMAP_SPLIT_POINT] / s_census_frames),
				    u32(s_smap_forward_multipass[SMAP_SPLIT_POINT] / s_census_frames), s_census_frames);
			}
			{
				//	RainSmapAttrib finding (this capture): 'rain smap begin'
				//	(vk_stats) is expected to read a few tenths of a ms above
				//	this SUM even when everything below is correct, NOT just
				//	when it is broken. CRenderTarget::phase_rain()
				//	(r5_rendertarget.cpp, called right after render_rain_smap()
				//	under the SAME R5_PHASE(R5P_rain) scope) draws its E1/E2/
				//	E3 wet-surface compositing quads via r5_set_single_RT with
				//	NO ClearNextOpen/SetPassName call of its own - so
				//	VK_RenderScope::Set()/End()'s name fallback (m_pass_name ?
				//	m_pass_name: m_clear_armed_by) attributes that GPU/CPU cost
				//	to whichever name was LAST armed, which is still "rain smap
				//	begin" (render_rain_smap's own ClearNextOpen/
				//	ClearDepthNextOpen call, just above it in the same scope).
				//	This is vkRenderTarget.cpp's own documented "Leak path 1 of
				//	3" (counted via m_stale_clear_latches, not yet fixed - T10)
				//	- a vkRenderTarget.cpp/r5_rendertarget.cpp fix, out of this
				//	port's two files, so named here rather than silently
				//	absorbed: a POSITIVE remainder on this line is expected
				//	until that leak is closed; a NEGATIVE one is still the real
				//	invariant violation to chase.
				const float ms_rain = float(double(g_r5_phase_ticks[R5P_rain]) * k);
				const float ms_gather = float(double(g_smap_split_gather_ticks[SMAP_SPLIT_RAIN]) * k);
				const float ms_cull = float(double(g_smap_split_cull_ticks[SMAP_SPLIT_RAIN]) * k);
				const float ms_resolve = float(double(g_smap_split_resolve_ticks[SMAP_SPLIT_RAIN]) * k);
				const float ms_draw = float(double(g_smap_split_draw_ticks[SMAP_SPLIT_RAIN]) * k);
				const float ms_setup = float(double(g_smap_split_setup_ticks[SMAP_SPLIT_RAIN]) * k);
				const float rain_sum = ms_gather + ms_cull + ms_resolve + ms_draw + ms_setup;
				const float rain_remainder = ms_rain - rain_sum;
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap split: rain gather %.3f cull %.3f resolve %.3f "
				    "draw %.3f setup %.3f | SUM %.3f remainder %+.3f ms/frame (rain %.3f%s, compare to "
				    "vk_stats 'rain smap begin' cpu - that row also currently accumulates phase_rain()'s "
				    "E1/E2/E3 wet-surface compositing via a stale clear-latch, see this block's own "
				    "comment; expect it a few tenths of a ms ABOVE this SUM until that leak is fixed) | "
				    "sectors %u gathered %u drawn %u budget-breaks %u | static multipass elems/frame - "
				    "strict %u (SKIPPED here, not clipped) forward %u | %u frames",
				    ms_gather, ms_cull, ms_resolve, ms_draw, ms_setup, rain_sum, rain_remainder, ms_rain,
				    rain_remainder < 0.f ? " -- IMPOSSIBLE: bucket exceeds parent" : "",
				    u32(g_smap_split_sectors_reached[SMAP_SPLIT_RAIN] / s_census_frames),
				    u32(g_smap_split_gathered[SMAP_SPLIT_RAIN] / s_census_frames),
				    u32(g_smap_split_drawn[SMAP_SPLIT_RAIN] / s_census_frames),
				    u32(g_smap_split_budget_breaks[SMAP_SPLIT_RAIN] / s_census_frames),
				    u32(s_smap_strict_multipass[SMAP_SPLIT_RAIN] / s_census_frames),
				    u32(s_smap_forward_multipass[SMAP_SPLIT_RAIN] / s_census_frames), s_census_frames);
			}
			ZeroMemory(g_smap_split_gather_ticks, sizeof(g_smap_split_gather_ticks));
			ZeroMemory(g_smap_split_cull_ticks, sizeof(g_smap_split_cull_ticks));
			ZeroMemory(g_smap_split_resolve_ticks, sizeof(g_smap_split_resolve_ticks));
			ZeroMemory(g_smap_split_draw_ticks, sizeof(g_smap_split_draw_ticks));
			ZeroMemory(g_smap_split_setup_ticks, sizeof(g_smap_split_setup_ticks));
			ZeroMemory(g_smap_split_sectors_reached, sizeof(g_smap_split_sectors_reached));
			ZeroMemory(g_smap_split_gathered, sizeof(g_smap_split_gathered));
			ZeroMemory(g_smap_split_drawn, sizeof(g_smap_split_drawn));
			ZeroMemory(s_smap_strict_multipass, sizeof(s_smap_strict_multipass));
			ZeroMemory(s_smap_forward_multipass, sizeof(s_smap_forward_multipass));
			ZeroMemory(g_smap_split_budget_breaks, sizeof(g_smap_split_budget_breaks));
			//	Second pass: which step of the per-face pass owns the ~2.1 ms
			//	the replay probe cannot account for. 'static' minus the replay
			//	pair above isolates the gather; 'scope' is the depth-clear
			//	scope open plus eager apply plus three xform uploads; 'dynamic'
			//	is the per-face spatial query.
			if (g_smap_face_passes)
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap face: %u face passes | size %.2f | scope %.2f | static %.2f | "
				    "dynamic %.2f | detail %.2f ms/frame | %.1f us/face",
				    g_smap_face_passes,
				    float(double(g_smap_face_size_ticks) * k), float(double(g_smap_face_scope_ticks) * k),
				    float(double(g_smap_face_static_ticks) * k), float(double(g_smap_face_dynamic_ticks) * k),
				    float(double(g_smap_face_detail_ticks) * k),
				    float(double(g_smap_face_size_ticks + g_smap_face_scope_ticks + g_smap_face_static_ticks +
				                 g_smap_face_dynamic_ticks + g_smap_face_detail_ticks) *
				          1000000.0 / (double(CPU::qpc_freq) * double(g_smap_face_passes))));
			//	4C-0: frozen-light static-depth cache telemetry, one pair of new
			//	lines per window (the 'VK smap face:' line above is unchanged).
			//	Q+D = that line's 'dynamic' (point faces); frozen is
			//	m_static_caster_frames[slot] >= 32u per light per slot.
			if (g_smap_frz_point_total || g_smap_frz_spot_total)
			{
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap frozen: point faces total %u frozen %u (dyn0 %u dyn>0 %u) | "
				    "spot passes total %u frozen %u (dyn0 %u dyn>0 %u) | static draws in frozen faces %u | "
				    "dyn query ms/frame %.3f dyn draw ms/frame %.3f (%u frames)",
				    g_smap_frz_point_total, g_smap_frz_point_frozen, g_smap_frz_point_dyn0, g_smap_frz_point_dynN,
				    g_smap_frz_spot_total, g_smap_frz_spot_frozen, g_smap_frz_spot_dyn0, g_smap_frz_spot_dynN,
				    g_smap_frz_static_draws, float(double(g_smap_face_dynq_ticks) * k),
				    float(double(g_smap_face_dynd_ticks) * k), s_census_frames);
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap static casters: visual types [t0 %u t6 %u t7 %u t11 %u other %u] | "
				    "detail/grass faces %u | frozen-face size changes %u (window)",
				    g_smap_frz_vtype[0], g_smap_frz_vtype[1], g_smap_frz_vtype[2], g_smap_frz_vtype[3],
				    g_smap_frz_vtype[4], g_smap_frz_detail_faces, g_smap_frz_size_changes);
			}
			g_smap_frz_point_total = g_smap_frz_point_frozen = g_smap_frz_point_dyn0 = g_smap_frz_point_dynN = 0;
			g_smap_frz_spot_total = g_smap_frz_spot_frozen = g_smap_frz_spot_dyn0 = g_smap_frz_spot_dynN = 0;
			g_smap_frz_static_draws = 0;
			ZeroMemory(g_smap_frz_vtype, sizeof(g_smap_frz_vtype));
			g_smap_frz_detail_faces = 0;
			g_smap_frz_size_changes = 0;
			g_smap_face_dynq_ticks = 0;
			g_smap_face_dynd_ticks = 0;
			g_smap_face_size_ticks = 0;
			g_smap_face_scope_ticks = 0;
			g_smap_face_static_ticks = 0;
			g_smap_face_dynamic_ticks = 0;
			g_smap_face_detail_ticks = 0;
			g_smap_face_passes = 0;

			//	4A-3: window census of the per-face camera cull (see the g_point_face_cull_*
			//	declaration comment). Distinct from the per-light 'VK point smap: %u/6 faces
			//	camera-culled |' line, which keeps its own format; this one is window totals.
			if (g_point_face_cull_tested || g_point_light_cull_exempt || g_point_face_failed)
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK point smap: %u/%u faces camera-culled (window totals, "
				    "r__vk_point_face_cull %d%s) | lights fully culled %u/%u | failed faces %u | volumetric/HUD "
				    "lights exempt %u | %u frames",
				    g_point_face_cull_hits, g_point_face_cull_tested, r__vk_point_face_cull,
				    r__vk_point_face_cull ? "" : " - would-cull probe, nothing skipped", g_point_light_cull_all,
				    g_point_light_cull_tested, g_point_face_failed, g_point_light_cull_exempt, s_census_frames);
			g_point_face_cull_tested = 0;
			g_point_face_cull_hits = 0;
			g_point_light_cull_tested = 0;
			g_point_light_cull_all = 0;
			g_point_face_failed = 0;
			g_point_light_cull_exempt = 0;

			//	4B-HWOCC-2 census (see the g_occq_* declaration comment above for
			//	every definition). W and R are printed per frame of the window
			//	(window total / frames) and the ratio W/R is unaffected by that
			//	division. The 'exempt faces' tail is an addition to the specified
			//	line: it is what tells an empty eligible set (every light
			//	volumetric under ps_ssfx_volumetric.x > 0) from a scene with
			//	nothing to test.
			if (r__vk_light_occq || g_occq_faces_eligible || g_occq_faces_queried || g_occq_res_visible ||
			    g_occq_res_hidden || g_occq_res_invalid || g_occq_res_stale || g_occq_shadowed_rendered)
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK light occq: mode %d | faces eligible %u queried %u | results visible %u hidden %u "
				    "invalid %u stale-dropped %u | would-hide faces/frame %.3f (of rendered shadowed faces %.3f) | "
				    "pop-in resets %u | frames %u | exempt faces %u | gated faces/frame %.3f | "
				    "gated lights/frame %.3f",
				    r__vk_light_occq, g_occq_faces_eligible, g_occq_faces_queried, g_occq_res_visible,
				    g_occq_res_hidden, g_occq_res_invalid, g_occq_res_stale,
				    double(g_occq_would_hide) / double(s_census_frames),
				    double(g_occq_shadowed_rendered) / double(s_census_frames), g_occq_pop_resets, s_census_frames,
				    g_occq_faces_exempt, double(g_occq_gated_faces) / double(s_census_frames),
				    double(g_occq_gated_lights) / double(s_census_frames));
			g_occq_faces_eligible = 0;
			g_occq_faces_queried = 0;
			g_occq_faces_exempt = 0;
			g_occq_res_visible = 0;
			g_occq_res_hidden = 0;
			g_occq_res_invalid = 0;
			g_occq_res_stale = 0;
			g_occq_shadowed_rendered = 0;
			g_occq_would_hide = 0;
			g_occq_pop_resets = 0;
			g_occq_gated_faces = 0;
			g_occq_gated_lights = 0;

			ZeroMemory(g_r5_phase_ticks, sizeof(g_r5_phase_ticks));
			g_r5_scenebegin_visuals = 0;
			g_r5_scenebegin_admitted = 0;
			s_sky_mv_frames = 0;
			ZeroMemory(s_edge, sizeof(s_edge));
			s_render_ticks = 0;
			s_census_frames = 0;
			s_smap_resizes = 0;
		}
	}
}

//	---------------------------------------------------------------------------
//	Sun queries for the game logic, overriding IRender_interface. R4 returns
//	these from the adapted sun light in its light database. This renderer has
//	no light database, so these recompute the exact values that database would
//	have produced from the current environment.
//
//	What it writes into the adapted direction: the way the sun's light TRAVELS,
//	normalized, pointing DOWN. A static sun uses the adapted direction -
//	sun_dir biased toward straight down, so a sun near the horizon still gives
//	a usable shadow transform; a dynamic sun uses the raw one.
//
//	Two consumers: GetSunPosition below, and the game-side sun-value
//	calculation, which inverts it to get the ray toward the sun.
Fvector CRender::GetSunDirection()
{
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return Fvector().set(0.f, -1.f, 0.f);

	CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
	Fvector OD; OD.set(E.sun_dir).normalize();

	if (!is_sun_static())
		return OD; // Uses un-adapted direction if not static

	Fvector AD; AD.set(0.f, -.75f, 0.f).add(E.sun_dir);
	int counter = 0;
	while (AD.magnitude() < 0.001f && counter < 10)
	{
		AD.add(E.sun_dir);
		counter++;
	}
	AD.normalize();
	return AD;
}

Fvector CRender::GetSunPosition()
{
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return Fvector().set(0.f, 0.f, 0.f);

	//	Light_DB places the light 500m back along its own direction from the
	//	camera; the direction half is GetSunDirection above.
	return Fvector().mad(Device.vCameraPosition, GetSunDirection(), -500.f);
}

Fcolor CRender::GetSunColor()
{
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return Fcolor().set(0.f, 0.f, 0.f, 0.f);

	CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
	Fcolor c;
	c.set(
		E.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
		E.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
		E.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z,
		1.f
	);
	return c;
}

float CRender::GetSunIntensity()
{
	return GetSunColor().intensity();
}

bool CRender::IsSun()
{
	if (o.sunstatic)
		return false;
	//	(SCENE-05): m_has_sun_record mirrors R4's load-time invariant
	//	(Light_DB.cpp, R_ASSERT2(sun_original && sun_adapted, "Where is sun?"))
	//	- every level CLight_DB::Load successfully loads carries a directional
	//	record, and R4 has nothing to render a sun from otherwise. This only
	//	decides WHETHER a sun exists to recompute; GetSunDirection/ GetSunColor
	//	above are unchanged and still drive every value from the environment,
	//	never from the record.
	if (!m_has_sun_record)
		return false;
	Fcolor c = GetSunColor();
	//	R4's third bSUN term, verbatim: a generic -r4_dev command-line switch
	//	that ALSO forces noshadows and skips bumpmap loads - an R4/DX10-era
	//	developer shortcut for faster iteration, unconditional on renderer
	//	generation, so R5 reads the same flag rather than inventing its own.
	return (ps_r2_ls_flags.test(R2FLAG_SUN) && (u_diffuse2s(c.r, c.g, c.b) > EPS) &&
	        !Core.ParamsData.test(ECoreParams::r4_dev));
}

//	---------------------------------------------------------------------------
//	(SCENE-05): live consumption gate v_static (r5.h), R5's mirror of
//	CLight_DB::add_light's static arm: if (L->flags.bStatic &&
//	!ps_r2_ls_flags.test(R2FLAG_R1LIGHTS)) return; if
//	(Device.vCameraPosition.distance_to_sqr(...) > _sqr(fog_distance)) return;
//	L->export_(); R4 re-runs that gate every frame, per light, from the dsgraph
//	render walk (r__dsgraph_render.cpp's Lights.add_light(L)) - so both the
//	flag and the fog-distance test are live, not latched once. R5 has no per-
//	frame per-light traversal to hang the same call on, so this function is it,
//	called once per frame from CRender::Render() ahead of
//	Target->phase_accumulate(), the one thing that reads v_all_lights for this
//	purpose. v_static itself is never mutated or walked directly by the
//	accumulation loop - RImplementation.v_all_lights only ever holds CLight_R5
//	instances, so v_static_feed is the adapter: one CLight_R5 wrapper per live
//	v_static record, created the first frame the flag goes on and destroyed the
//	first frame it goes off (not merely deactivated), so that with the flag at
//	its default OFF, v_all_lights carries exactly what it would without this
//	feature - zero static fixtures, active or not, and every counter
//	phase_accumulate derives from it (held/inactive/reached the loop) reads
//	bit-for-bit as it did before this feature existed. ------------------------
//	-----------------------------------------------------
//
void CRender::UpdateStaticLightFeed()
{
	const bool want = ps_r2_ls_flags.test(R2FLAG_R1LIGHTS);

	if (want && v_static_feed.empty() && !v_static.empty())
	{
		v_static_feed.reserve(v_static.size());
		for (const SStaticLight& S : v_static)
		{
			CLight_R5* L = static_cast<CLight_R5*>(light_create());
			L->set_type(IRender_Light::POINT);
			L->set_position(S.position);
			L->set_range(S.range);
			L->set_color(S.color);
			//	R4's static arm, non-R1: always created shadowed,
			//	unconditionally - Light_DB.cpp never tests o.noshadows at load
			//	time. R4 applies -noshadows/ -r4_dev live, every export; R5's
			//	equivalent (shadow quality mode 2) lives in
			//	CLight_R5::is_shadowing() (r5.h), read every frame by every
			//	consumer downstream of this flag, so set_shadow(true) here is
			//	the load-time half of that same split, not the whole story.
			L->set_shadow(true);
			v_static_feed.push_back(L);
		}
	}
	else if (!want && !v_static_feed.empty())
	{
		for (CLight_R5* L : v_static_feed)
			L->destroy();
		v_static_feed.clear();
	}

	if (v_static_feed.empty())
		return;

	//	R4's fog-distance skip, re-tested every frame for the same reason the
	//	flag above is: camera movement, not just the console toggle, has to be
	//	able to bring a fixture in or drop it. R4 reads CurrentEnv unguarded
	//	here and would crash without one; R5 fails CLOSED instead - CurrentEnv
	//	missing means "gate everything inactive", never "admit every distance",
	//	so a frame caught between level_Load and the environment's first Update
	//	cannot light fixtures R4 could not have lit either.
	const CEnvDescriptor* env =
		(g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
		? g_pGamePersistent->Environment().CurrentEnv : nullptr;
	if (!env)
	{
		for (CLight_R5* L : v_static_feed)
			L->set_active(false);
		return;
	}
	const float fog_sq = _sqr(env->fog_distance);
	for (CLight_R5* L : v_static_feed)
		L->set_active(Device.vCameraPosition.distance_to_sqr(L->get_position()) <= fog_sq);
}
