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
//	`continue` in render_scene_static owns a counter, and the throttled report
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
#include "r5_internal.h"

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
float r_dtex_range = 50.f;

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
//	it. Every leaf draw in the main static walk (render_scene_static), the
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

//	Console controls, defined and registered here (r5-only) rather
//	than in the shared xrRender_console.cpp, so the DX11 build never sees them.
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
//	Both are bisect switches: live variables only under R5_DEV_TOOLS
//	(vkDevTools.h), constants otherwise.
#ifdef R5_DEV_TOOLS
int r__vk_mt_smap_cull = 1;
int r__vk_point_face_cull = 1;
#endif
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
//	  r__vk_smap_dyn_apply  5A-1 (wave5a §2.3), shadow-caster dynamic draws only;
//	                    the scene walk is untouched. 0 = apply_object then
//	                    apply_lmaterial, as before. 1 (default) = ROS pump only
//	                    (CROS_impl::update_smooth), apply_lmaterial skipped - the
//	                    hemi/material outputs it writes are not read by any
//	                    shadow element shader. Live toggle, no restart.
//	5B: see the declaration comment in r5.h. Default 1 = grouped static shadow replay
//	(0 = the per-draw replay).
#ifdef R5_DEV_TOOLS
int r__vk_smap_dyn_apply = 1;
int r__vk_shadow_mdi = 1;
int r__vk_shadow_mdi_indirect = 1;
#endif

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
#ifdef R5_DEV_TOOLS
		CMD4(CCC_R5IntNoSave, "r__vk_mt_smap_cull", &r__vk_mt_smap_cull, 0, 1);
		CMD4(CCC_R5IntNoSave, "r__vk_point_face_cull", &r__vk_point_face_cull, 0, 1);
#endif
		CMD4(CCC_R5IntNoSave, "r__vk_light_occq", &r__vk_light_occq, 0, 2);
		CMD4(CCC_R5IntNoSave, "r__vk_light_occq_hysteresis", &r__vk_light_occq_hysteresis, 1, 8);
		CMD4(CCC_R5IntNoSave, "r__vk_light_occq_precise", &r__vk_light_occq_precise, 0, 1);
#ifdef R5_DEV_TOOLS
		CMD4(CCC_R5IntNoSave, "r__vk_smap_dyn_apply", &r__vk_smap_dyn_apply, 0, 1);
		CMD4(CCC_R5IntNoSave, "r__vk_shadow_mdi", &r__vk_shadow_mdi, 0, 1);
		CMD4(CCC_R5IntNoSave, "r__vk_shadow_mdi_indirect", &r__vk_shadow_mdi_indirect, 0, 1);
		//	Developer override of the shader bus object masks (r5_bus_mask.h): 0 follows the shader
		//	bus, 1 off, 2 on with every dynamic object tagged, 3 also through the forward and hidden
		//	paths; _dbg narrows the particle mask (1 no depth test, 2 plain shader).
		CMD4(CCC_R5IntNoSave, "r__vk_bus_mask_dev", &r__vk_bus_mask_dev, 0, 3);
		CMD4(CCC_R5IntNoSave, "r__vk_bus_mask_dbg", &r__vk_bus_mask_dbg, 0, 2);
#endif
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
static R5MdiProbe s_mdi_probe;
R5MdiProbe& r5_mdi_probe()
{
	return s_mdi_probe;
}

//	Decided once per frame, at the first site that asks.
bool r5_mdi_key_frame()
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
bool r5_mdi_table_has_lod(R_constant_table* t)
{
	for (R_constant_table::c_table::iterator c = t->table.begin(); c != t->table.end(); ++c)
	{
		R_constant* Cs = &**c;
		if (Cs && Cs->handler == &binder_LOD)
			return true;
	}
	return false;
}

bool r5_mdi_pass_has_lod(SPass* p)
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

//	'VK mdi probe:' once per window that held a key frame, then reset. tot/
//	elig/tree/lod are per census frame; contig/sorted/elim are per key frame
//	(elim = elig_s - sorted, both per key frame - exactly the draws a key-
//	ordered static MDI would remove on a sampled frame). `other` (type not
//	MDI-capable) is tot - elig - tree - lod.
void r5_mdi_probe_flush(u32 census_frames)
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
//	argument builder are defined below (render_scene_static's neighbourhood), but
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
		    "heap-pressure mip skip %u | fade portals %u",
		    world, hud, cam_imm + cam_sorted, cam_imm, cam_sorted, water_drawn, water_unique,
		    Device.dwWidth, Device.dwHeight, hp.x, hp.y, hp.z, hp.w,
		    HWVK.HeapPressureSkip(), fade_portals_drained);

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
//	render_scene_static, dynamic render_scene_dynamic, particle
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
//	spot/point/rain:'. Labeled distinct from render_scene_static's 'VK
//	flora:' and render_scene_smap's 'VK flora sun-smap:' - all three feed
//	the SAME RCache.stat.r.s_flora accumulator, none is the total alone.
static u32 s_flora_smap_agg_frame = 0xFFFFFFFFu;
static u32 s_flora_smap_agg_considered = 0, s_flora_smap_agg_admitted = 0,
    s_flora_smap_agg_rej_type_filter = 0, s_flora_smap_agg_rej_frustum = 0,
    s_flora_smap_agg_rej_ssa = 0, s_flora_smap_agg_rej_no_element = 0,
    s_flora_smap_agg_rej_starved = 0;

void r5_flora_smap_census_add(u32 considered, u32 admitted, u32 rej_type_filter, u32 rej_frustum,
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

void CRender::render_scene_static()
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

	//	Per-level walk tables, rebuilt when the level changes. g_pGameLevel is a
	//	fresh IGame_Level instance every load (x_ray.cpp:
	//	NEW_INSTANCE(CLSID_GAME_LEVEL)), including a same-level
	//	reload/quickload, so comparing it catches every case that would
	//	otherwise leave the tables pointing at visuals level_Unload already
	//	freed via xr_delete. The size check is not redundant with the pointer
	//	test: xr_delete followed by NEW_INSTANCE can hand back the SAME address
	//	for the new IGame_Level, in which case the pointer compare alone would
	//	keep a table built against the previous level's Visuals[]. level_Unload
	//	clears the pair for the same reason it clears m_distort.
	if ((void*)g_pGameLevel != m_walk_level || m_walk_child_begin.size() != Visuals.size() + 1)
	{
		m_walk_level = (void*)g_pGameLevel;
		xr_unordered_map<dxRender_Visual*, u32> index_of;
		index_of.reserve(Visuals.size());
		for (u32 i = 0; i < Visuals.size(); ++i)
			index_of[Visuals[i]] = i;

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

		//	Dense walk tables (r5.h's m_walk_* comment), same rebuild, same
		//	index_of. CSR child lists from get_children() (null and out-of-
		//	Visuals[] children dropped) and each sector's root as a Visuals[]
		//	index. Read-only until the next level, so the shadow-cull workers
		//	share them lock-free.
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

	//	With the per-level tables current, start the sun-cascade culls so they
	//	overlap the camera walk below; render_scene_smap joins them.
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

	//	Hierarchical camera walk: R4's add_Static recursion from each reached
	//	sector's root (per-node frustum with mask propagation, HOM pruning whole
	//	occluded subtrees, MT_LOD child gate) yields the Visuals[] indices the
	//	admission loop below processes, in ascending order. The per-level tables
	//	are rebuilt above, so they are unready only for a level with no visuals.
	m_camera_walk_vis.clear();
	if (walk_tables_ready())
	{
		const u64 hier_t0 = RenderDebug::Enabled() ? CPU::QPC() : 0;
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
		//	Every visual the recursion pruned (sector unreached, frustum,
		//	HOM, LOD gate) is a named disposition for the residual check
		//	below: the loop only accounts for what it is handed.
		culled += u32(Visuals.size()) - u32(m_camera_walk_vis.size());
		if (RenderDebug::Enabled())
			t_walk_ticks += CPU::QPC() - hier_t0;
	}

	const u32 loop_n = u32(m_camera_walk_vis.size());
	for (u32 loop_i = 0; loop_i < loop_n; ++loop_i)
	{
		const u32 vi = m_camera_walk_vis[loop_i];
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

		//	Walk done (the recursion applied the hierarchy/LOD-child gate, sector
		//	reach, frustum and HOM tests), admission resolve starts here - Split
		//	boundary, see the guard's own comment above the loop.
		step_tick.Switch(&t_admit_ticks);

		//	MT_LOD substitution, R4's case (r__dsgraph_build.cpp). R4 weights
		//	the parent's screen-space area by lod_factor (the fraction of the
		//	bounding sphere the billboard's box really covers, computed in
		//	FLOD::Load) and:
		//	  - below r_ssaLOD_A the object is replaced by a camera-facing
		//	    billboard (mapLOD), unless it is below the SSA discard outright;
		//	  - above r_ssaLOD_B the children are added instead, full detail;
		//	  - between the two BOTH draw - that is the crossfade band, and it
		//	    is deliberate; do not collapse it to an either/or.
		//	The children half of the selection is made by R5StaticWalk::lod,
		//	which only recurses into an MT_LOD's children when `ssa >
		//	r_ssaLOD_B`. All this arm has to do is the billboard half, and never
		//	draw the parent itself (R4 never draws the parent through the normal
		//	path either).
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
	//	stage: render_scene_static drew in Visuals[] load order, so two adjacent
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
	R5MdiRun probe_mdi(r5_mdi_probe().site[0], false);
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
		//	same kind of fold render_scene_static's own walk/admit split already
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
			//	pointer and would mark the block changed for a probe that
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
//	immediately is the same spirit as render_scene_static: no dsgraph, just the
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
	//	Fed unconditionally, matching render_scene_static's own call above.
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
	//	Fed unconditionally, matching render_scene_static/render_scene_dynamic's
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
		//	render_scene_static) for why this is summed across every
		//	render_smap_static call this frame instead of printed per-call,
		//	and why it is explicitly NOT the flora total (render_scene_static's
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
//	(render_scene_static): R4 has the gradient only in r_dsgraph_insert_STATIC.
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
		//	drained and cleared m_forward, and render_scene_static clears the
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
			//	like the static walk's own wmark arm (render_scene_static) and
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
						//	(its outputs are dead for shadow element shaders). Mode 1
						//	keeps the ROS pump - update_smooth feeds get_luminocity()
						//	and rain for casters outside the camera frustum.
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
	//	render_scene_static read ViewBase without anything ever writing it. A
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
			render_scene_static();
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
			//	(render_scene_static's residual) + walk + admit + sort + draw
			//	(render_scene_static's four sub-phases) + fluid (the
			//	volumetricfog update loop between flat and dynamic) + dyn +
			//	partG + hud + lods + details. Any gap between SUM and vk_stats'
			//	own "scene begin" cpu figure is the loop housekeeping the
			//	ScopedStepTick guards do not cover (render_scene_static's own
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
