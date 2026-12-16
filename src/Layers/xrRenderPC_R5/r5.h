// r5.h : the R5 render implementation.
//
// Counterpart of xrRenderPC_R4/r4.h. The class is named CRender and the global
// RImplementation for the same reason every other spelling in this layer keeps
// its D3D name: shared xrRender code says `RImplementation.o.ssfx_water`,
// `RImplementation.getVB(id)` and `CRender::PHASE_SMAP` directly, so any other
// name would mean editing every one of those files to say the same thing.
//
// Only what R5 actually implements lives here. R4's members grow in as the
// phases behind them do, rather than being declared up front as null pointers.

#pragma once

#include "../../xrEngine/Render.h"
#include "../../xrEngine/fmesh.h"
#include "../xrRender/PSLibrary.h"
#include "../xrRender/HOM.h"
//	The wallmark engine and its shader-array type, for the forwarding
//	entry-points below. The engine itself lives in shared xrRender and is
//	compiled into this project; its header needs the full renderer include
//	surface (ref_geom, FVF, CDB), which the stdafx.h prelude provides.
#include "../xrRender/WallmarksEngine.h"
#include "../xrRender/dxWallMarkArray.h"
#include "../xrRender/dxUIShader.h"
#include "../xrRenderVK/vkLog.h"
//	R5-owned sector/portal element types. See that header for why they are not
//	the shared xrRender CSector/CPortal classes.
#include "r5_sectors.h"

//	R4's actual sun cascade fit is a frustum-fitted cuboid chain, not an
//	independent R5 box heuristic. That chain runs on a fixed convex volume
//	whose header hardcodes `sun::ray`/`xr_vector<sun::ray>` field types rather
//	than taking them as a template parameter, so this name must exist before
//	that header is included below.
//
//	This is deliberately NOT shared xrRender's sun::ray reused directly: that
//	header also declares `sun::cascade`, which embeds a dsgraph manager and
//	pulls in R4's scene-graph traversal machinery. R5 does not build against
//	that machinery - it has its own sector/portal types and Visuals-array
//	walking with frustum culling - and the cascade chaining only ever needs the
//	two-point ray POD, never the graph. Same fields and same constructor
//	signature as the shared type, so the convex volume's usage is
//	byte-identical to R4's; this TU never includes the shared cascade header,
//	so there is no redefinition risk.
namespace sun
{
	struct ray
	{
		ray() = default;
		ray(const Fvector3& _P, const Fvector3& _D): P(_P), D(_D) {}
		Fvector3 D;
		Fvector3 P;
	};
}
#include "../xrRender/R_sun_support.h"


class IBlender;
class CModelPool;
class dxRender_Visual;
class CRenderTarget;
class CDetailManager;
class IRender_DetailModel;
class FLOD;
//	The dynamic/particle per-item HOM cache (m_hom_dyn_cache below) is keyed by
//	the spatial object's identity, not by a full ISpatial definition, so a
//	forward declaration is enough for a pointer-keyed map. ISpatial.h itself is
//	only pulled in by r5.cpp.
class ISpatial;
//	rmPortals below only ever needs a pointer here; the full CDB::MODEL
//	definition lives in xrCDB.h, included by r5_sectors.cpp where it is
//	actually built/torn down.
namespace CDB { class MODEL; }

// ---------------------------------------------------------------------------
// Wall-clock throttle shared by every periodic diagnostic. Returns true once
// per `period_ms` of engine time, never more often; the caller owns the `next`
// deadline so each topic throttles independently. Clock-based, never
// frame-count-based: a frame-count gate stretches with the framerate, so the
// loading screen's numbers get read as gameplay once the level runs.
bool r5_throttled(u32& next, u32 period_ms);

// RenderDebug::Enabled() (-dxdebug) gates INSTRUMENTATION only - `! VK`
// failures and `~ VK` gap reports stay unconditional.
#include "../xrRender/RenderDebug.h"

// ---------------------------------------------------------------------------
// Per-frame phase census (reported by r5.cpp:CRender::Render). ONE QPC pair per
// PHASE - never per draw, never inside a loop. That rule is not style: the
// detail path once carried a per-batch CTimer pair that cost more than the
// batches it was measuring, and CTimer::GetElapsed_ticks flips the FPU control
// word twice on every read on top of the counter itself. Raw CPU::QPC here for
// the same reason - a load, a call and a subtract, no control-word churn.
//
// Slots are EXCLUSIVE: a scope charges itself its own span MINUS whatever
// nested scopes charged inside it, so phase_luminance (nested inside
// CRenderTarget::phase_bloom) and the walk/admit/sort/draw split (nested
// inside CRender::render_scene_flat) do not double-count and the printed
// TOTAL is a true sum rather than a number with the same milliseconds in it
// twice. walk/admit are the one exception to "never inside a loop": RenderDebug::Enabled()-
// gated per-iteration QPC over Visuals[] via a local RAII guard (render_
// scene_flat's own comment explains why a per-region scope was not viable),
// same gating t_element/t_render already use in the draw loop below it.
enum eR5Phase
{
	R5P_hom,        // HOM.MT_RENDER - occluder rasterisation
	R5P_sky_layer,  // phase_sky_begin + RenderSky/RenderClouds (the fog layer)
	R5P_scene_begin,// CRenderTarget::phase_scene_begin - the RT clears/binds
	                // OUTSIDE render_scene_flat proper; the "scene begin"
	                // PassCost bracket starts here, not at R5P_flat
	R5P_flat,       // render_scene_flat MINUS walk/admit/sort/draw: clears + report
	R5P_walk,       //   its walk over Visuals[] UP TO the point admission
	                //   starts - hierarchy/LOD-child gate, sector-owner and
	                //   sector-reached lookup, frustum testSAABB, HOM
	                // occlusion. R4's add_Static equivalent.
	R5P_admit,      //   per-visual admission from that point on - SSA/LOD
	                //   discard (r_ssaDISCARD fade), element select, water/
	                //   forward/emissive/wmark classification, pass bucket
	                // push. R4's static-insert equivalent.
	R5P_sort,       //   the (pipeline key, SPass*, depth) sort over m_flat_draws
	R5P_draw,       //   the sorted draw loop
	R5P_fluid,      // r5_fluid_update over visible volumetricfog volumes,
	                //   between render_scene_flat and render_scene_dynamic
	R5P_dynamic,    // render_scene_dynamic
	R5P_part_gb,    // render_scene_particles_gbuffer
	R5P_hud,        // g_hud->Render_Last (the viewmodel into the G-buffer)
	R5P_lods,       // render_scene_lods
	R5P_details,    // CDetailManager::Render (grass)
	R5P_wmarks,     // phase_wallmarks + the engine wallmark draw
	R5P_ssfx_data,  // SSS24 special-position draw + terrain height map update
	R5P_smap,       // render_scene_smap (fed from its own census timer)
	R5P_rain,       // render_rain_smap + phase_rain
	R5P_ssfx_sss,   // phase_ssfx_sss
	R5P_sky_depth,  // the depth-tested sky/cloud draw into rt_Color
	R5P_water,      // render_scene_water
	R5P_distort,    // render_scene_distort
	R5P_accum,      // phase_accumulate
	R5P_smap_spot,  //   per-light spot shadow depth pass, nested inside it -
	                //   see CRender::render_spot_smap
	R5P_smap_point, //   the six-face point shadow depth walk, nested inside
	                // phase_accumulate's point branch - see
	                // CRender::render_point_smap. One timer for all six
	                //   faces, same as R5P_smap_spot covers one light's walk
	                //   regardless of caster count.
	R5P_vol_spot,   //   per-light volumetric cone march, nested inside it too -
	                //   see CRenderTarget::phase_accumulate's spot branch; also
	                //   covers the standalone CRenderTarget::phase_volumetric_spot
	                //   combine draw called from the frame function
	R5P_emissive,   // render_scene_emissive
	R5P_ssao,       // phase_ssao
	R5P_composite,  // phase_composite
	R5P_ssfx_ssr,   // phase_ssfx_ssr
	R5P_ssfx_water, // phase_ssfx_water_blur + phase_ssfx_water_waves
	R5P_ssfx_rain,  // phase_ssfx_rain, R4's slot: right before the frame's
	                // Environment().RenderLast() call
	R5P_forward,    // phase_forward_begin + RenderLast + forward + particles
	R5P_volsun,     // phase_volumetric_sun
	R5P_shafts,     // phase_sunshafts
	R5P_lum,        // phase_luminance, all three stages (nested in phase_bloom)
	R5P_bloom,      // phase_bloom MINUS phase_luminance
	R5P_ssfx_fog,   // phase_ssfx_fog_scattering
	R5P_ssfx_mblur, // phase_ssfx_motion_blur, R4's slot immediately after fog
	                // scattering, before the blur-pyramid rebuild
	                // (R5P_ppchain)
	R5P_3dss_reticle, // phase_3DSSReticle (3D shader scopes), R4's slots:
	                // vanilla path, between motion blur and the pp chain;
	                // o.ssfx_core path, after TAA together with the
	                // upscaled-position pass (phase_ssfx_upscale_pos).
	                // Gated on scope_3D_fake_enabled as R4 gates it.
	R5P_ppchain,    // phase_pp_chain (blur/pp_bloom/dof/lut/gasmask/
	                // nightvision/heatvision/fakescope), R4's slot: before
	                // phase_smaa on the vanilla path, after TAA and the
	                // 3DSS stages on the o.ssfx_core path
	R5P_smaa,       // phase_smaa (vanilla path only)
	R5P_ssfx_taa,   // phase_ssfx_taa, R4's slot: first stage of the
	                // o.ssfx_core path, before the pp chain
	R5P_combine2,   // phase_combine_final
	R5P_flares,     // RenderFlares
	R5P_pp,         // phase_pp
	R5P_ui3d,       // the HUD item / cam-attached 3D UI tail
	R5P_ppui,       // OnRenderPPUI_main (menu, PP UI)
	R5P_COUNT
};

extern u64 g_r5_phase_ticks[R5P_COUNT];
extern u64 g_r5_phase_child;

//	Item counts for the R5P_walk/R5P_admit split, summed over the same
//	1-second window as g_r5_phase_ticks and zeroed alongside it, so the
//	ms/frame figures the "VK scene begin:" census prints and the average
//	visuals-tested/admitted counts beside them always come from the identical
//	window, never a mix of two report cadences.
extern u64 g_r5_scenebegin_visuals;
extern u64 g_r5_scenebegin_admitted;

// Per-bucket-allocation census for the spot/point shadow-map size-bucket
// cache. Incremented once per ACTUAL GPU allocation (a bucket's first-ever use
// this level), never per pointer-repoint bucket switch - read and reset once a
// second by the phase census block as '* VK smap: N resizes'.
extern u32 g_r5_smap_resizes;

// HUD-light basis-move census, incremented inside CLight_R5::hud_to_world_apply
// below and drained once a second by the phase census block on its '* VK smap:'
// line. `applies` is every accepted apply bracket (one per HUD light per frame)
// and is the DENOMINATOR for `resets`; `resets` is the subset where the >EPS
// basis-move gate fired and dropped that light's frozen static-caster window.
// Defined in r5.cpp beside the other shadow census counters. Both are
// RenderDebug::Enabled()-gated at the increment site, so they read zero without -dxdebug.
extern u32 g_r5_hud_basis_applies;
extern u32 g_r5_hud_basis_resets;

// Per-cause m_static_caster_frames reset counters, one per actual
// reset SITE below (set_position/set_rotation/set_cone/set_range's real-move
// branches, set_active's SPOT activation edge, set_shadow's POINT re-enable
// edge), so a rate drop is attributable to a named cause instead of merging
// into one undifferentiated total. EVENT counts, not slot counts: a
// position/rotation/cone/range/point_shadow reset zeroes all 6
// m_static_caster_frames slots per event; spot_activate zeroes exactly 1
// (slot 0 only, matching R4's set_active(true)->spatial_move() which never
// touches a SPOT's nonexistent omnipart children). Printed/reset once a
// second by the phase census block, beside the other shadow census
// counters. All six are RenderDebug::Enabled()-gated at the increment site.
extern u32 g_r5_br_reset_position;
extern u32 g_r5_br_reset_rotation;
extern u32 g_r5_br_reset_cone;
extern u32 g_r5_br_reset_range;
extern u32 g_r5_br_reset_spot_activate;
extern u32 g_r5_br_reset_point_shadow;

// Charge a slot from a timer that ALREADY exists over that code - the smap
// census, the collect/sort/draw spans - instead of opening a second timer over
// the same statements. Feeds the nesting accounting exactly as a scope does, so
// the enclosing scope still subtracts it.
ICF void r5_phase_add(u32 id, u64 ticks)
{
	g_r5_phase_ticks[id] += ticks;
	g_r5_phase_child += ticks;
}

//	Drops a capture-tool marker for phase `id` into the frame command buffer
//	(r5.cpp). Callers gate it on RenderDebug::MarkersEnabled().
void r5_phase_marker(u32 id);

//	The census is -dxdebug telemetry: without it the scope reads no clock and
//	touches no accumulator (the flag is fixed for the process, so ctor and dtor
//	always agree; `timed` is latched anyway so they provably cannot diverge).
struct R5PhaseScope
{
	u32 id;
	u64 t0, outer;
	bool timed;
	ICF R5PhaseScope(u32 i) : id(i), t0(0), outer(0), timed(RenderDebug::Enabled())
	{
		if (RenderDebug::MarkersEnabled())
			r5_phase_marker(i);
		if (timed)
		{
			t0 = CPU::QPC();
			outer = g_r5_phase_child;
			g_r5_phase_child = 0;
		}
	}
	ICF ~R5PhaseScope()
	{
		if (!timed)
			return;
		const u64 total = CPU::QPC() - t0;
		g_r5_phase_ticks[id] += total - (g_r5_phase_child < total ? g_r5_phase_child : total);
		g_r5_phase_child = outer + total;
	}
};

#define R5_PHASE(slot) R5PhaseScope _r5_phase_scope(slot)

// ---------------------------------------------------------------------------
// ScopedStepTick: a per-loop-iteration RAII step timer, shared by every loop
// that needs a finer split than one phase slot (the flat walk's walk/admit
// split, the static-caster walk, the sorted draw loop) instead of each opening
// its own mechanism. A fresh guard constructed at the top of a loop body
// accounts every exit from that iteration - `continue`, `break`, and the
// natural fall-through alike - into whichever accumulator is currently active,
// with ZERO changes to the loop's own early exits: C++ destroys a loop-body
// local on every exit from an iteration, not only at the closing brace, so the
// guard's destructor is the accounting site regardless of which
// `continue`/`break` fired.
// `Switch()` moves the active accumulator forward at the one point in the
// iteration where the caller can tell which step comes next (e.g. "cull tests
// are done, resolve is about to start"). Gated on RenderDebug::Enabled() throughout, like
// every other QPC pair in this file: the shipping path pays for the branch
// test only, never a QPC call.
struct ScopedStepTick
{
	u64 t0;
	u64* accum;
	explicit ScopedStepTick(u64* a) : t0(RenderDebug::Enabled() ? CPU::QPC() : 0), accum(a) {}
	void Switch(u64* next)
	{
		if (RenderDebug::Enabled())
		{
			*accum += CPU::QPC() - t0;
			t0 = CPU::QPC();
		}
		accum = next;
	}
	~ScopedStepTick() { if (RenderDebug::Enabled()) *accum += CPU::QPC() - t0; }
};

// Which shadow-map kind a shared caster-walk call
// (gather_sector_casters/render_smap_static/render_smap_static_cached) is
// currently serving, so its gather/cull/resolve/draw ticks land in the right
// kind's bucket. Sun cascades have no shared caster-walk call -
// render_scene_smap runs its own inline sector walk - so they are NOT a member
// here; sun gets its own dedicated, non-indexed counter set.
enum ESmapSplitKind
{
	SMAP_SPLIT_SPOT = 0,
	SMAP_SPLIT_POINT,
	SMAP_SPLIT_RAIN,
	SMAP_SPLIT_COUNT
};

// ---------------------------------------------------------------------------
// R5's counterpart of R4's CRender::_options: every knob that changes
// generated shader code. Only the members the define engine reads live here;
// most of R4's render-path-only flags are not duplicated.
// distortion_enabled is the one exception: render_scene_distort's collection
// sites need it to honour -nodistort, so it lives here rather than as a loose
// CRender member. R4's twin field o.distortion is NOT ported - it is written
// several times and read nowhere, so distortion_enabled alone is the
// parity-correct port.
// ---------------------------------------------------------------------------
struct R5_ShaderOptions
{
	u32 smapsize = 2048;
	BOOL no_ram_textures = FALSE;
	BOOL fp16_filter = FALSE, fp16_blend = FALSE;
	BOOL HW_smap = FALSE, HW_smap_PCF = FALSE, HW_smap_FETCH4 = FALSE;
	BOOL use_branching = FALSE, use_vtf = FALSE;
	BOOL sjitter = FALSE, Tshadows = FALSE, sunfilter = FALSE, sunstatic = FALSE;
	BOOL forceskinw = FALSE, advancedpp = FALSE;
	BOOL distortion_enabled = TRUE;

	BOOL ssao_blur_on = FALSE, ssao_half_data = FALSE, ssao_opt_data = FALSE;
	BOOL ssao_hbao = FALSE, ssao_hdao = FALSE, hbao_vectorized = FALSE;

	BOOL dx10_msaa = FALSE, dx10_msaa_opt = FALSE;
	u32 dx10_msaa_samples = 1, dx10_msaa_alphatest = 0;

	BOOL dx10_sm4_1 = FALSE, sm_5 = FALSE;
	u32 dx10_minmax_sm = 0;
	BOOL vendor_amd = FALSE, vendor_nvidia = FALSE;

	// file-probe feature flags, as R4 derives them. Engine-side pass gates,
	// never emitted as preprocessor defines - see the SSFX_* values instead.
	u32 ssfx_core = 0, ssfx_rain = 0, ssfx_blood = 0, ssfx_branches = 0;
	u32 ssfx_hud_raindrops = 0, ssfx_ssr = 0, ssfx_terrain = 0, ssfx_volumetric = 0;
	u32 ssfx_water = 0, ssfx_ice = 0, ssfx_ao = 0, ssfx_il = 0, ssfx_sss = 0, ssfx_bloom = 0;
	u32 ssfx_taa = 0, ssfx_fog = 0, ssfx_motionblur = 0, ssfx_motionvectors = 0;
	u32 ssfx_glass = 0;

	// Read by shared blender code, never by the define engine; here so that
	// RImplementation.o carries every bit shared files ask about.
	u32 no_detail_textures = 0;
	u32 dx11_hdr10 = 0;
	u32 dx11_enable_tessellation = 0;

	// R4's level.fog_vol load gate. Not a #define - no shader in the shipped
	// corpus reads it - just the renderer-local flag r5_fluid_load() tests
	// before touching the file, the same role o.no_detail_textures and
	// dx11_hdr10 play just above.
	u32 volumetricfog = 0;

	// R4's -volumetric1/-volumetric2/-volumetric4 launch switches, derived in
	// its own create(), divide the SSFX volumetric blur
	// target's resolution - default 8 (1/8-res), narrowed to 4/2/1 by
	// whichever switch is present. Derived once in r5_stubs.cpp's
	// r5_setup_shader_options(), consumed by rt_ssfx_volumetric/_tmp's
	// create-time size and phase_ssfx_volumetric_blur's blur_setup
	// dims (r5_rendertarget.cpp).
	u32 volsize = 8;
};

//	R4's CRenderTarget param_* post-process block (r4_rendertarget.h, the
//	set_blur/set_gray/... group), lifted out of the target object because on R5
//	the two halves live in different translation units: the engine writes them
//	through IRender_Target (CCameraManager::ApplyDevice, every frame) while the
//	pass that reads them is CRenderTarget::phase_pp in r5_rendertarget.cpp.
//
//	Seeded to pp_identity so a frame with no camera
//	manager yet - the main menu before a level loads - reads as a no-op rather
//	than as black. CCameraManager::ResetPP writes exactly these values back.
struct R5_PPParams
{
	float blur = 0.f;
	float gray = 0.f;
	float duality_h = 0.f;
	float duality_v = 0.f;
	float noise = 0.f;
	float noise_scale = 1.f;
	float noise_fps = 30.f;
	//	D3DCOLOR, as R4 stores them: SPPInfo::SColor::operator u32 quantises
	//	(.5,.5,.5) to 0x808080 and (.333,.333,.333) to 0x555555.
	u32 color_base = 0x00808080;
	u32 color_gray = 0x00555555;
	Fvector color_add = {};

	//	The colour-map .ppe arm (postprocess_cm.ps, s_grad0/s_grad1). R4's
	//	param_color_map_influence/interpolate; CCameraManager::ResetPP's
	//	identity is influence=0, interpolate=1, which is why cm_interpolate's
	//	default below is 1.f and not 0.f like every other param above.
	float cm_influence = 0.f;
	float cm_interpolate = 1.f;
	//	The two gradient textures R4's ColorMapManager aliases into
	//	$user$cmap0/$user$cmap1. R5 binds textures by explicit STextureList
	//	rather than a $user$ registry alias, so no ColorMapManager is needed
	//	here - just the name/ref_texture/dirty-flag idiom CLight_R5 already
	//	establishes for its projected spot texture: store the name, resolve
	//	lazily to a ref_texture on first read, empty name clears back to none.
	shared_str cm_tex0_name, cm_tex1_name;
	mutable ref_texture cm_tex0, cm_tex1;
	mutable bool cm_tex0_dirty = false, cm_tex1_dirty = false;

	const ref_texture& get_cm_tex0() const
	{
		if (cm_tex0_dirty)
		{
			if (cm_tex0_name.size())
				cm_tex0.create(cm_tex0_name.c_str());
			else
				cm_tex0.destroy();
			cm_tex0_dirty = false;
		}
		return cm_tex0;
	}
	const ref_texture& get_cm_tex1() const
	{
		if (cm_tex1_dirty)
		{
			if (cm_tex1_name.size())
				cm_tex1.create(cm_tex1_name.c_str());
			else
				cm_tex1.destroy();
			cm_tex1_dirty = false;
		}
		return cm_tex1;
	}
};

extern R5_PPParams r5_pp;

// Stands in for R4's render-target pool until R5 has one. get_width/get_height
// answer from the ENGINE dims - see the note at their definition in r5.cpp.
// The post-process setters store into r5_pp; CRenderTarget::phase_pp is what
// consumes them.
class CRenderTargetR5 : public IRender_Target
{
public:
	virtual void set_blur(float f) { r5_pp.blur = f; }
	virtual void set_gray(float f) { r5_pp.gray = f; }
	//	_abs, R4's (r4_rendertarget.h): a negative duality offset would
	//	shift the second image the wrong way and the effect is symmetric.
	//	set_noise_fps below is the same rule: R4/R3/R2/R1 all take the
	//	magnitude (_abs(f) + EPS_S), not a lower clamp, so a negative .ppe
	//	value still advances noise instead of freezing it against EPS_S.
	virtual void set_duality_h(float f) { r5_pp.duality_h = _abs(f); }
	virtual void set_duality_v(float f) { r5_pp.duality_v = _abs(f); }
	virtual void set_noise(float f) { r5_pp.noise = f; }
	virtual void set_noise_scale(float f) { r5_pp.noise_scale = f; }
	virtual void set_noise_fps(float f) { r5_pp.noise_fps = _abs(f) + EPS_S; }
	virtual void set_color_base(u32 f) { r5_pp.color_base = f; }
	virtual void set_color_gray(u32 f) { r5_pp.color_gray = f; }
	virtual void set_color_add(const Fvector& f) { r5_pp.color_add = f; }
	virtual u32 get_width();
	virtual u32 get_height();
	//	The colour-map arm (postprocess_cm.ps, s_grad0/s_grad1) is wired
	//	through: the shipped .ppe set does drive it (the anomaly/psy-effect
	//	set). State lives in R5_PPParams above; the shader arm and its texture
	//	binds live in CRenderTarget::pp_init/phase_pp.
	virtual void set_cm_imfluence(float f) { r5_pp.cm_influence = f; }
	virtual void set_cm_interpolate(float f) { r5_pp.cm_interpolate = f; }
	virtual void set_cm_textures(const shared_str& t0, const shared_str& t1)
	{
		if (!t0.equal(r5_pp.cm_tex0_name))
		{
			r5_pp.cm_tex0_name = t0;
			r5_pp.cm_tex0_dirty = true;
		}
		if (!t1.equal(r5_pp.cm_tex1_name))
		{
			r5_pp.cm_tex1_name = t1;
			r5_pp.cm_tex1_dirty = true;
		}
	}
};

// Per-object lighting state is CROS_impl (xrRender/LightTrack.h) on R5 too,
// the same class R1/R2/R4 hand out - see CRender::ros_create. ros_create MUST
// produce only CROS_impl, which is what lets apply_object make R4's own
// unchecked downcast; a second ROS class declared here would be a live
// foot-gun the moment anyone handed one out.
//
// Lights and glows are still stand-ins, and for a reason CROS did not share:
// they hold no traced state, only what the game sets. CTorch's constructor
// dereferences what light_create returns on the very next line, so these have
// to be objects, not nulls. R4's `light` carries a shadow-map slot, an
// occlusion query and a dsgraph package; none of that exists on R5, so these
// only hold the state the game sets and reads back. They still register in
// the spatial database, because ~ISpatialOwner dereferences SpatialComponent
// unconditionally.
//	One resolved static-caster draw command, the unit
//	CLight_R5::m_static_caster_cache below records - see that field's own
//	comment for the R4 settle-window port it exists for. Mirrors exactly what
//	render_smap_static already resolves per accepted (visual, pass) before
//	drawing it: the ShaderElement/pass CBackend::set_Element needs and the LOD
//	V->Render takes, frozen at the moment of the walk that produced them.
struct CachedStaticCasterDraw
{
	dxRender_Visual* V;
	ShaderElement* E;
	u32 iPass;
	float LOD;
	//	The ssa render_smap_static already computed for this draw (the same
	//	value that fed calcLOD into LOD above), carried forward so a frozen
	//	replay can feed the real demand-estimation conversion instead of
	//	inventing a pixel estimate from LOD alone.
	float ssa;
};

//	No Visuals[] entry (sector without a root, child outside Visuals[]).
constexpr u32 R5_NO_VISUAL = u32(-1);

//	Per-walk leaf dedup (3A-3): a monotonic stamp per walk replaces the
//	per-walk xr_set and, unlike R4's V->vis.marker, never mutates the shared
//	visual - so concurrently running shadow walks each carry their own. One
//	instance per walk context (camera walk, each sun cascade, each local-light
//	job). begin() is O(1) except when the visual count changes or the stamp
//	wraps.
struct R5_WalkScratch
{
	xr_vector<u32> seen_stamp;
	u32 stamp = 0;

	void begin(size_t visual_count)
	{
		if (seen_stamp.size() != visual_count)
		{
			seen_stamp.assign(visual_count, 0);
			stamp = 0;
		}
		if (++stamp == 0)
		{
			std::fill(seen_stamp.begin(), seen_stamp.end(), 0u);
			stamp = 1;
		}
	}
	bool seen(u32 vi) const { return seen_stamp[vi] == stamp; }
	void mark(u32 vi) { seen_stamp[vi] = stamp; }
};

//	One admitted sun-cascade static caster, resolved on the cull worker and
//	replayed serially on the render thread (3A-4).
//	5B: one entry per (visual, non-null pass) - the cull worker expands the
//	element's passes (all of them, one for a strict-B2F element, none for a
//	passless one) so the replay can group by pass. `pass`/`geom` are read from
//	E/V while the worker still holds them: `pass` is E->passes[iPass], `geom`
//	the visual's rm_geom for MT_NORMAL/MT_PROGRESSIVE and nullptr otherwise
//	(and nullptr whenever r__vk_shadow_mdi is 0, where nothing reads it).
struct R5SunDraw
{
	dxRender_Visual* V;
	ShaderElement* E;
	SPass* pass;
	const SGeometry* geom;
	float ssa;
	float LOD;
	u32 iPass;
	u32 vi;
};

//	Everything one sun cascade's cull produces. Persistent per cascade
//	(CRender::m_sun_work): the vectors keep their capacity across frames. The
//	worker owns it exclusively while the cull runs; the render thread reads it
//	only after the join, so no field needs synchronisation. Counters are plain
//	u32s reduced serially into the frame totals (hazard 6).
struct R5CascadeWork
{
	R5_SectorFrustums frustums;
	R5_WalkScratch scratch;
	xr_vector<u32> cand; // visual indices the chosen walk admitted, ascending
	xr_vector<u32> cand_alt; // verify only: the other walk's set, ascending
	xr_vector<R5SunDraw> draws;
	SectorTraverseStats trav;
	u32 sectors_visited_cb = 0; // TraverseSectors' visitor count
	u64 cpu_ticks = 0; // worker wall time for this cascade's cull
	bool verify = false; // run both walks and diff them
	bool used_hier = false;
	//	Verify output: first few ids unique to each walk, and the full counts.
	u32 verify_only_hier = 0, verify_only_legacy = 0;
	u32 verify_sample_hier[8] = {}, verify_sample_legacy[8] = {};
	//	Counters (reduced into render_scene_smap's frame totals).
	struct Counters
	{
		u32 considered = 0, no_sector = 0, unreached = 0, frustum_culled = 0, ssa_rejected = 0;
		u32 no_element = 0, resolved = 0, strict_multipass = 0, forward_multipass = 0;
		u32 flora_considered = 0, flora_admitted = 0, flora_no_sector = 0, flora_unreached = 0;
		u32 flora_frustum = 0, flora_ssa = 0, flora_no_element = 0;
	} n;
};

class CLight_R5;

//	One local-light (spot, or one point face) static-caster job (3A-4): inputs
//	are computed serially, the gather + cull + resolve runs on a worker, and
//	render_smap_static_cached consumes the result serially. `items` is exactly
//	what the inline path would have drawn and recorded into the light's cache
//	slot, in the same sorted order.
struct R5LightWalkJob
{
	CLight_R5* L = nullptr;
	u32 slot = 0;
	ESmapSplitKind kind = SMAP_SPLIT_COUNT;
	u32 frame = 0; // Device.dwFrame the inputs were built for
	CSector_R5* seed = nullptr;
	CFrustum F;
	Fmatrix xform;
	Fvector vBase;
	bool consumed = false;
	//	Worker output - valid only after the light task group has joined.
	xr_vector<CachedStaticCasterDraw> items;
	xr_vector<dxRender_Visual*> casters; // gather scratch (every node the walk visited)
	R5_SectorFrustums frustums;
	R5_WalkScratch scratch;
	SectorTraverseStats trav;
	bool outdoor_reached = false;
	u32 gathered = 0; // casters.size(), the g_smap_split_gathered column
	u32 considered = 0, ssa_rejected = 0;
	bool forward_seen = false;
	u32 strict_multipass = 0, forward_multipass = 0;
	u32 flora_considered = 0, flora_admitted = 0, flora_rej_type_filter = 0, flora_rej_frustum = 0;
	u32 flora_rej_ssa = 0, flora_rej_no_element = 0;
};

//	-noshadows/-r4_dev suppression of local/static shadows. R4 derives
//	`o.noshadows = -noshadows || -r4_dev` once at boot and re-applies it to
//	every light's flags.bShadow every frame in its add_light, for BOTH dynamic
//	and static lights, since add_light runs for every light-source spatial the
//	traversal reaches. R5 has no per-frame per-light traversal to hang a live
//	override on, so this is computed once at option-setup time - the same
//	create()-time block R4's own derivation lives in - and read by
//	CLight_R5::is_shadowing() below, the one accessor every shadow-facing
//	consumer in this tree already calls before doing anything
//	shadow-related.
extern bool g_r5_noshadows;

//	R4's progressive shadow-LOD curve, already ported for geometry as
//	calcLOD() - this is the SAME r_ssaGLOD_start/end pair, declared here too
//	so CLight_R5::get_LOD() below can read it from this header rather than
//	through calcLOD's own file-local forward declaration. Defined and
//	computed once per frame in CRender::Calculate(), alongside r_ssaLOD_A/B.
extern float r_ssaGLOD_start, r_ssaGLOD_end;

//	4B-HWOCC-2/-3 (async per-light occlusion queries).
//	r__vk_light_occq: 0 = off (no query issued, no state touched). 1 = GATE: issue
//	+ harvest + census, and a shadowed spot / point face whose stored verdict is
//	not visible is skipped (shadow render and accumulation) - see
//	CRender::light_occq_visible. 2 = measure only: issue + harvest + census,
//	nothing gated, render nothing differently.
//	r__vk_light_occq_hysteresis: consecutive hidden results before a face is
//	marked not visible (1..8). Both defined in r5.cpp, console only, never saved.
extern int r__vk_light_occq;
extern int r__vk_light_occq_hysteresis;
extern int r__vk_light_occq_precise; // A/B: 1 = VK_QUERY_CONTROL_PRECISE_BIT on light occlusion queries (r5.cpp)
extern int r__vk_occq_cmd_reset;     // A/B: 1 = reset the occlusion query pool with vkCmdResetQueryPool even where host reset exists (r5.cpp)
//	5B (shadow static multi-draw-indirect), console only, never saved.
//	r__vk_shadow_mdi: 0 = per-draw replay, 1 (default) = the sun-cascade and
//	frozen local-light static replays are ordered by (SPass*, SGeometry*) and
//	submitted one group per pair (CBackend::RenderGroupVK), 2 = 1 plus a
//	per-draw cross-check of the resolved arguments on every 64th frame.
//	r__vk_shadow_mdi_indirect: 1 (default) lets a group of two or more draws
//	use vkCmdDrawIndexedIndirect; 0 forces the direct-loop fallback so the
//	ring's own contribution can be A/B'd. Read by vkDraw.cpp.
extern int r__vk_shadow_mdi;
extern int r__vk_shadow_mdi_indirect;
//	A face that is not visible and has had no result for MORE than this many
//	frames is treated as visible again (review correction 9, the replacement for
//	the spec's fast-pan reset): its hull was off-screen or culled and never
//	re-queried, so its old `false` is stale. Used by CRender::light_occq_state_visible
//	(read-only) and by CRenderTarget::phase_occq (which writes the reset).
constexpr u32 R5_OCCQ_STALE_FRAMES = 4;
//	Per-light occlusion state slots: 6 point faces (R4's cmDir order), or slot 0
//	for a spot.
constexpr u32 R5_OCCQ_FACE_SLOTS = 7;

class CLight_R5 : public IRender_Light
{
	//	render_smap_static_cached reads and writes m_static_caster_frames/_gen/
	//	_cache below directly, the same way it and render_spot_smap/
	//	render_point_smap already read m_smap_sector_dirty/_gen indirectly
	//	through resolve_smap_sector()'s public wrapper. These three fields skip
	//	that wrapper because CRender is both their sole reader AND their sole
	//	writer - unlike the sector seed, which set_position/set_rotation also
	//	write - so a same-shaped public accessor pair would only be
	//	indirection with a single caller on each end.
	friend class CRender;
	//	r5_compute_smap_size is deliberately a FREE function in r5.cpp (the
	//	same file-local scoping precedent as the smap walk helpers), but it
	//	owns m_smap_size's read/write hysteresis, so it gets the same friend
	//	access CRender's members already have rather than a single-caller
	//	public accessor pair.
	friend u32 r5_compute_smap_size(CLight_R5* L, const Fvector& sphere_P, float sphere_R,
	                                const Fvector& direction, float cone, u32 slot);
	LT m_type = POINT;
	bool m_active = false, m_hud = false, m_occq = true;
	bool m_shadow = false;
	CObject* m_ignore = nullptr;
	CObject* m_decor[6] = {};
	vis_data m_hom{};

	//	4B-HWOCC-2: m_occq is now READ - by CRenderTarget::phase_occq, as R4's
	//	flags.bOccq (light::vis_prepare skips the test and keeps the light
	//	visible when it is clear). m_hom stays unused. The paragraph below is the
	//	historical reasoning for why R5 had no occlusion query and is kept as is,
	//	EXCEPT its claim that the query "only ever changes draw-call count": that
	//	holds for the per-pixel accumulate draw, but for a SHADOWED light the gate
	//	(r__vk_light_occq 1, 4B-HWOCC-3) also skips the whole shadow-map caster walk
	//	of a face whose hull the query proved invisible, which is where its CPU/GPU
	//	saving comes from. The image is unchanged because every pixel the skipped
	//	face's wedge could light is, by the query, hidden behind scene depth.
	//
	//	m_hom/get_homdata() and m_occq stay unused for actual culling, on
	//	purpose: they exist only because IRender_Light declares the virtuals
	//	and something has to back them. R4's own get_homdata() is equally
	//	dead - its only other in-tree call site is a commented-out distance
	//	calculation, never HOM.visible().
	//
	//	R4's REAL per-light visibility test is light::vis_prepare()/
	//	vis_update(), which is not this field: it owns a raw D3D occlusion
	//	query object with no Vulkan analogue anywhere in this tree. Building
	//	one to back this field would be inventing R4's missing Vulkan port
	//	rather than porting R4's mechanism, and by default it would not even
	//	run: ps_r2_ls_flags defaults R2FLAG_EXP_DONT_TEST_UNSHADOWED on, so R4
	//	skips the query entirely for every unshadowed point/spot light, which
	//	is most local lights.
	//
	//	Where it does run, it is provably redundant with image correctness: it
	//	is a binary "did any fragment of the light's volume pass depth test"
	//	readback that gates only whether the light's own draw call is skipped,
	//	and every pixel that draw could touch already carries the same reject
	//	inline - Ldynamic_pos.w = 1/range^2 feeds
	//	att = saturate(1 - distSq*invRangeSq), and att<=0 discards the pixel in
	//	the shader R5 already ported with the same formula. A light the query
	//	would reject contributes nothing through that formula either, so the
	//	query only ever changes draw-call count, never the image; it cannot be
	//	what makes a light inside a structure light geometry outside it.
	//
	//	That bleed is R4's shadow-map content gather instead: its per-light
	//	export traverses the light's own sector, so a shadowed light's map only
	//	ever contains geometry its sector graph reaches through portals.
	//	Consequence for this class: nothing here is a fake stand-in for either
	//	mechanism, and the accept/reject loop in phase_accumulate stays exactly
	//	as conservative as R4 - it draws every light R4 would draw, plus some
	//	R4's redundant query would have skipped for cost alone, never fewer.

	//	Stored light state, for the accumulation phase. The game sets these
	//	through the IRender_Light virtuals; R4's `light` class stores them and
	//	the accumulation pass reads them back, so every one of them MUST be
	//	kept - a discarded field is a light the accumulator cannot draw.
	//	R4's own unset-light defaults, verbatim (xrRender/light.cpp:21-25).
	//	These are not arbitrary: R4 parks a light that nobody has positioned
	//	yet 1000 m BELOW the world origin pointing straight down, so a light
	//	that gets activated before its owner's first Update contributes
	//	nothing. R5 previously defaulted to the origin pointing +Z, which is
	//	a REAL spot light standing at world (0,0,0) - the player torch is
	//	activated by CTorch before its transform is pushed, and the origin
	//	light drew a full static shadow walk from there (1170 considered,
	//	887 draws) with cone 115 and range 80 before the first Update
	//	corrected it. Parking it out of the world is what makes that frame
	//	inert instead of merely wrong.
	Fvector stored_position = {0, -1000, 0};
	Fvector stored_direction = {0, -1, 0};
	//	The light's own ROLL reference, supplied by the owner alongside the
	//	direction (a torch hands its camera's right vector). Either unit or
	//	exactly zero: zero means "none supplied", which is the state the basis
	//	builders answer with the world-up fallback. Discarding it collapsed
	//	every cookie and shadow frustum onto the fallback basis, so a light
	//	whose owner rolls it never rolled.
	Fvector stored_right = {0, 0, 0};
	float stored_range = 8.f;
	float stored_cone = deg2rad(60.f);
	Fcolor stored_color = {1.f, 1.f, 1.f, 1.f};

	//	4B-HWOCC-2 per-face occlusion state - R4's light::vis (light.h) with the
	//	pending bookkeeping moved OUT of the light: pending queries live in
	//	CRender::m_occq_pending, keyed by (light, face, generation), so no
	//	per-face pending index/ring is kept here (review correction 6).
	//	Defaults are the fail-open ones: visible, test due immediately.
	//	  visible            the stored verdict; true until `hysteresis`
	//	                     consecutive hidden results arrive.
	//	  inv_streak         consecutive Hidden results, saturating at 255.
	//	  frame2test         Device.dwFrame at/after which the face may be queried
	//	                     again (R4's vis.frame2test).
	//	  last_result_frame  Device.dwFrame a result for this face last LANDED
	//	                     (harvest or inside-volume rule); drives the
	//	                     R5_OCCQ_STALE_FRAMES staleness reset.
	//	The struct is public (callers name it); the array stays private.
public:
	struct OccqFace
	{
		u32 frame2test = 0;
		u32 last_result_frame = 0;
		u8 inv_streak = 0;
		bool visible = true;
	};
private:
	OccqFace m_occq_face[R5_OCCQ_FACE_SLOTS];
	//	Bumped by every event that makes older pending queries meaningless
	//	(set_active edge, set_shadow/set_type change, destruction). A pending
	//	entry whose recorded generation differs from this one is dropped at
	//	harvest instead of applied.
	u32 m_occq_gen = 1;

	//	R4's hud_light_apply/hud_light_restore save slot (lights_render.cpp).
	//	A HUD-mode light's owner authors position/direction in the HUD
	//	projection, while every consumer downstream of the light walk - shadow
	//	xform, volume hull, scissor sphere, accumulation constants, volumetric
	//	march, shadow LOD, sector seed - reads them as world space. The walk
	//	therefore transforms once at its top and restores once at its bottom
	//	(CRender::Render), so the HUD-space value is what the game's own
	//	setters keep comparing their next tick against. R4 keeps this in a
	//	per-call xr_map keyed by light pointer; here it lives on the light,
	//	which already owns the values being swapped, so the walk costs no
	//	allocation.
	//
	//	stored_right is transformed alongside them, which is a divergence from
	//	R4 rather than a port of it. R4's light carries a `right` of its own
	//	(light.h), and its xform_calc reads it to pick the basis - a
	//	non-degenerate one is re-orthonormalized against the direction, a zero
	//	one falls back to world up. What R4's HUD bracket saves and transforms
	//	is position and direction ONLY, so on R4 the roll reference keeps
	//	whatever space its owner authored it in.
	//
	//	Transforming it here keeps the basis internally consistent: a
	//	world-space aim crossed against a HUD-space right would roll the
	//	cookie and shadow frustum by the angle between the two spaces. But it
	//	is also a roll R4 never applies, so the two renderers frame a HUD
	//	light's cone differently by construction. Neither the roll angle nor
	//	its visual consequence has been measured, so this must not be settled
	//	from source: it takes a paired capture of the cone edge to decide
	//	whether this line stays or the bracket drops back to R4's two fields.
	//
	//	m_hud_xformed is what makes restore exact rather than flag-dependent:
	//	R4 re-tests get_hud_mode() on the way out, so a light whose owner
	//	clears the flag mid-walk keeps its transformed position forever.
	Fvector m_hud_saved_position = {0, 0, 0};
	Fvector m_hud_saved_direction = {0, 0, 0};
	Fvector m_hud_saved_right = {0, 0, 0};
	bool m_hud_xformed = false;

	//	The TRANSFORMED basis the last accepted hud_to_world_apply()
	//	installed. Compared against the fresh transform there to detect that
	//	the world-space basis MOVED between brackets - see that function for
	//	why a moved basis must drop the frozen static-caster list, and why
	//	the bracket running by itself must not.
	Fvector m_hud_world_position = {0, 0, 0};
	Fvector m_hud_world_direction = {0, 0, 0};
	Fvector m_hud_world_right = {0, 0, 0};

	//	The shadow-caster gather's per-light sector seed, lazily resolved from
	//	stored_position, plus the dirty bit that invalidates it. R4's
	//	equivalent is a chain, not a single field: light::spatial_move() updates
	//	the spatial DB then calls get_sectors(), which lazily resolves
	//	`SpatialComponent->spatial.sector` through
	//	ISpatial::spatial_updatesector() - whose body is exactly
	//	`::Render->detectSector(sector_point)`, the same entry point this
	//	renderer owns. R4 then seeds its per-light walk from that resolved
	//	sector every time a shadowed spot renders.
	//
	//	The fields live directly on CLight_R5 rather than in an external table
	//	keyed by light pointer, because CLight_R5 already IS the R5-native
	//	replacement for shared `light`: it carries
	//	stored_position/stored_direction/stored_range the identical way, and a
	//	side table would re-add exactly the pointer-keyed indirection this
	//	class exists to avoid. (The read-only level-data structs below make the
	//	opposite choice for the opposite reason.) No
	//	ISpatialOwner/SpatialComponent exists here to hang the cache off, so
	//	resolution reads stored_position directly.
	//
	//	Simplified from R4's dirty check: ISpatial::spatial_updatesector()
	//	re-resolves only when its sector point differs from a cached one by
	//	more than similar()'s epsilon, an optimization that exists because R4
	//	calls it unconditionally on every spatial_move(). This class instead
	//	uses a plain "moved -> stale" bit, set by set_position/set_rotation
	//	below and cleared by resolve_smap_sector() on the next actual read -
	//	equivalent laziness (a light that never renders never pays a
	//	detectSector ray probe) with no epsilon compare to get subtly wrong.
	//	Dirtied on ROTATION too, not just position: the seed sector itself
	//	depends only on position, but a light-frustum-dependent CONSUMER of
	//	this seed is invalidated by either move, and one bit covering both
	//	costs at most one extra detectSector call on a rotation-only frame.
	//	m_smap_sector_dirty must stay a conservative superset of "the seed
	//	might be stale", never an unsafe subset. mutable, because resolution
	//	happens from const-shaped get-style call sites even though it writes
	//	the cache.
	//
	//	Also re-armed by the sector-visibility admission gate's own
	//	seed_unresolved retry when resolve_smap_sector() itself found no
	//	seed: that function clears this bit unconditionally on every run,
	//	even a miss, so without a separate re-arm a light whose position
	//	resolves to no loaded sector would cache that miss forever instead
	//	of retrying once a sector loads.
	//
	//	m_smap_sector_gen guards the one hazard the dirty bit alone cannot: a
	//	light surviving a level transition with m_smap_sector_dirty still
	//	false. CRender::m_sectors is a by-value xr_vector<CSector_R5>, so
	//	UnloadSectors' clear() and the next LoadSectors' resize() both
	//	invalidate every CSector_R5* taken into it, silently - a resize can
	//	either reallocate (dangling pointer) or not (a pointer that reads as
	//	some unrelated sector of the NEW level, wrong rather than crashing, and
	//	therefore worse to leave unguarded). CRender::m_sectors_generation
	//	increments on both calls for exactly this reason; resolve_smap_sector()
	//	re-resolves whenever its own cached generation stamp disagrees,
	//	independent of the dirty bit.
	mutable CSector_R5* m_smap_sector = nullptr;
	mutable bool m_smap_sector_dirty = true;
	mutable u32 m_smap_sector_gen = 0;

	//	Owner-sector cache for the per-light sector-visibility admission
	//	gate in phase_accumulate (r5_rendertarget.cpp) - R5's port of
	//	light::has_light_visible_from_sectors' loop over light::m_sectors
	//	(xrRender/light.cpp), populated through detectSectorsBox (POINT) /
	//	detectSectorsFrustum (SPOT) the same way light::get_sectors() (same
	//	file) populates m_sectors through
	//	detectSectors_sphere/detectSectors_frustum. CRender::
	//	light_visible_from_sectors (r5_sectors.cpp) is this cache's sole
	//	reader and writer, reached through the same friend access
	//	render_smap_static_cached already uses on m_static_caster_cache
	//	above.
	//
	//	A SEPARATE dirty bit from m_smap_sector_dirty above, not a reuse of
	//	it: m_smap_sector_dirty is cleared by resolve_smap_sector() on
	//	whichever caller reaches it first each frame (render_spot_smap,
	//	render_point_smap, or this cache's own seed lookup, which also
	//	calls resolve_smap_sector()) - a shared bit would let one reader's
	//	clear silently starve the other's refresh the same frame.
	//	The volume cache also depends on range and cone. Keep its invalidation
	//	separate from shadow-seed refresh, including unresolved-owner retries.
	mutable xr_vector<CSector_R5*> m_light_sectors;
	mutable bool m_light_sectors_dirty = true;
	mutable u32 m_light_sectors_gen = 0;

	//	R4's static-caster cache, gated by its m_moving_frames settle counter,
	//	ported 1:1. R4 gates the sector/portal walk that resolves and buckets a
	//	light's static casters on `m_moving_frames < 32u`, incrementing after
	//	every walk and simply never re-entering the branch once it reaches 32:
	//	the static-pass containers that walk last populated are then rendered
	//	untouched every frame after.
	//	R5 has no dsgraph to leave alone, so the port is an explicit per-slot
	//	cache of the walk's OUTPUT: render_smap_static_cached resolves and
	//	records each caster's (ShaderElement*, pass, LOD) exactly as
	//	render_smap_static does, then on a frozen frame replays that recorded
	//	list directly - no sector traversal, no per-candidate frustum test,
	//	matching R4 skipping clear/traverse/capture together. LOD is frozen
	//	with everything else, because R4's own capture resolves shader and LOD
	//	once at traverse time and never touches them again while frozen: a
	//	static light's shadow casters keep whatever LOD they had at the last
	//	real walk until the light moves. Intentional parity, not a staleness
	//	bug.
	//
	//	Six slots: slot 0 for a SPOT light's one walk, slots [0..5] for a
	//	POINT light's six faces. R4's equivalent is six independent omnipart
	//	sublights, each carrying its OWN settle counter rather than one shared
	//	one, and a per-face array keeps that independence even though R5
	//	renders all six faces from the SAME CLight_R5 instance.
	//
	//	Invalidation mirrors R4's spatial_move() gate on ALL FOUR of its real
	//	triggers - set_position/set_rotation/set_range/set_cone - and NOT on
	//	m_smap_sector_dirty above, which is unconditional and would defeat this
	//	cache every frame for any light whose owner calls one of those setters
	//	every tick with an UNCHANGED value. Each of those four setters compares
	//	the incoming value against the stored one with the SAME eps R4 compares
	//	with before zeroing every slot's counter.
	//	m_static_caster_gen catches the one hazard R4 has no analogue for: a
	//	cached draw list holds raw dxRender_Visual* pointers into the CPU scene
	//	graph, which LoadSectors/UnloadSectors free and rebuild on every level
	//	transition, bumping RImplementation.m_sectors_generation as they go.
	//
	//	R2/R3/R4's device-reset arm - zeroing every light's settle counter on
	//	the first frame after a reset - is ported too:
	//	m_bFirstFrameAfterReset's own declaration has the mechanism.
	//	reset_end() sets the flag on vid_restart and the next Render() call
	//	zeroes every light's m_static_caster_frames before returning without
	//	doing scene work. The reason is R4's own: some data, camera position
	//	included, is not ready in the first frame - a data-freshness concern
	//	independent of what survives a device reset, and it applies to R5's
	//	camera-dependent static-caster walk exactly as it does to R4's.
	mutable u8 m_static_caster_frames[6] = {};
	mutable u32 m_static_caster_gen = 0;
	mutable xr_vector<CachedStaticCasterDraw> m_static_caster_cache[6];
	//	5B: 1 = this slot's cache is currently in (SPass*, SGeometry*) order,
	//	0 = the legacy (E, iPass, V) order every writer produces. Cleared at
	//	the ONE clear site, render_smap_static_cached's fresh branch, because
	//	every rewrite of m_static_caster_cache happens inside that branch; a new
	//	writer anywhere else must clear it too. The frozen replay re-sorts in
	//	place whenever this differs from r__vk_shadow_mdi != 0.
	mutable u8 m_static_caster_mdi_order[6] = {};

	//	R4's is_sector_visible(pOutdoorSector) answer for THIS slot's own walk,
	//	cached the same way m_static_caster_cache above is: refreshed only on a
	//	FRESH walk, held stale across FROZEN frames exactly as R4 itself holds
	//	it - R4's per-light traverse only runs inside its settle window, so its
	//	own sector-visibility answer reads whatever the LAST real traverse
	//	populated. One slot per m_static_caster_frames slot: a spot uses slot
	//	0, a point one independent slot per face, because the answer is
	//	per-walk and a point's six faces each run their OWN frustum/seed walk.
	//	Default true matches the detail manager's own light_sector_visible
	//	default, so every reader before the first walk, or with no outdoor
	//	sector loaded, sees "visible".
	mutable bool m_static_caster_sector_visible[6] = {true, true, true, true, true, true};

public:
	//	Public reader for m_static_caster_sector_visible above. Unlike
	//	m_static_caster_frames/_cache, its readers are the per-light detail
	//	shadow helpers, which are file-local free functions in r5.cpp that the
	//	`friend class CRender` grant above does not cover - and they cannot be
	//	added as named friends the way r5_compute_smap_size is, because a
	//	friend declaration here would be their FIRST declaration, with external
	//	linkage, conflicting with their later `static` forward declaration.
	//	CRender::render_smap_static_cached remains the sole WRITER, through its
	//	own friend access.
	bool static_caster_sector_visible(u32 slot) const { return m_static_caster_sector_visible[slot]; }
private:

	//	R4's own shadow-map size hysteresis, ported: a cached PREVIOUS size per
	//	light so a borderline light does not thrash its shadow-map resolution
	//	every frame on sub-1%-factor noise, and pay the destroy/create cost an
	//	actual resize carries. Six slots, the same shape
	//	m_static_caster_frames above carries for the identical R4 reason: a
	//	spot uses slot 0 only, a point uses one independent slot per face,
	//	because R4's six omnipart children each own their own size. Zero means
	//	"no cached size yet" - the size computation always adopts the fresh
	//	value on a slot's first call, which is the same practical outcome R4's
	//	own cold start has.
	mutable u32 m_smap_size[6] = {};

	//	Projected spot texture. R4's light::set_texture builds a dedicated
	//	shader per texture name; R5's accumulate pass is one embedded pipeline
	//	for every spot, so only the bound texture varies - the name selects a
	//	texture, not a shader. Resolved EAGERLY by set_texture below, at the
	//	owner's configuration call, because that is where R4 creates the
	//	cookie shader and therefore where R4's image load starts. Empty/null
	//	name clears back to no texture, matching R4's contract.
	shared_str m_texture_name;
	ref_texture m_texture;

	//	Volumetric cone state. R4's `light` class carries the same four fields
	//	(flags.bVolumetric, m_volumetric_quality/_intensity/_distance) set by
	//	the identical IRender_Light virtuals below - only designated lights
	//	(the player flashlight, some lamps) get set_volumetric(true) from their
	//	config, so this is a per-light opt-in, not every spot light.
	//	R4 initialises the distance to 0.1f, where it is the shadow
	//	projection's near plane. Same default here for the same reason.
	float m_virtual_size = 0.1f;

	bool m_volumetric = false;
	float m_volumetric_quality = 1.f;
	float m_volumetric_intensity = 1.f;
	float m_volumetric_distance = 15.f;

	//	Mirrors R4's own player-light flag on `light`. The torch and the
	//	flashlight both call set_is_playerlight(true); phase_accumulate
	//	reads this to apply the same headlamp intensity dim R4 applies in
	//	accum_volumetric.
	bool m_is_playerlight = false;

	//	IRender_Light::set_ortho/get_ortho. dev-mt's light::export_ builds the
	//	spot shadow projection with build_projection_ortho when this is set;
	//	build_spot_xform reads it directly (CRender is a friend) to do the same.
	//	Nothing in xrGame calls set_ortho today, so the default stays false.
	bool m_ortho = false;

	//	Reflected/GI photon-mapped bounce samples. Mirrors shared light.h's
	//	indirect vector and photon count minus the IRender_Sector* field: R5's
	//	synthetic reflected draw needs no sector, unlike R4's, because it never
	//	registers a real IRender_Light/SpatialComponent for the bounce sample.
	//	Regenerated lazily by CLight_R5::gi_generate() (out-of-line: it needs
	//	RImplementation's raycast DB the same way resolve_smap_sector() does)
	//	from gi_resolve_indirect() below, on the next accumulate that actually
	//	reads it.
	//
	//	SEVEN sets, because R4 has seven. A SPOT or an unshadowed POINT
	//	accumulates from the light's own set (INDIRECT_WHOLE). A SHADOWED point
	//	light accumulates from its six OMNIPART children's sets instead, one per
	//	face, each generated with that face's axis and PI_DIV_2 - R4 never draws
	//	the parent's set for such a light (light::export_ pushes only the
	//	children into v_shadowed).
	//
	//	m_indirect_built is one bit per slot, set once that slot has been built
	//	against the CURRENT light state and photon budget, and cleared wholesale
	//	at the SAME real-move gates R4's spatial_move() regenerates on (eps-gated
	//	set_position/_rotation/_range/_cone) plus set_active's activation edge.
	//	m_indirect_photon_budget remembers the count the sets were built with, so
	//	a live r2_gi_photons edit - R4's other trigger - is still honoured from
	//	gi_resolve_indirect() even though R5 has no vis_prepare/occlusion-query
	//	subsystem to host that check.
public:
	//	Public ONLY because r5_rendertarget.cpp's free functions (r5_render_
	//	indirect/r5_accum_reflected) need to name CLight_R5::Indirect
	//	explicitly for gi_resolve_indirect()'s return type below - the
	//	fields that actually STORE it stay private, immediately below.
	struct Indirect
	{
		Fvector P, D;
		float E;
	};
	//	Slots 0..5 are R4's cmDir face order (+X,-X,+Y,-Y,+Z,-Z); slot 6 is the
	//	light's own set.
	enum { INDIRECT_WHOLE = 6, INDIRECT_SLOTS = 7 };
private:
	mutable xr_vector<Indirect> m_indirect[INDIRECT_SLOTS];
	mutable int m_indirect_photon_budget = -1;
	mutable u32 m_indirect_built = 0;
	void gi_generate(u32 slot) const;

public:
	CLight_R5();
	virtual ~CLight_R5();

	virtual void set_type(LT type)
	{
		if (type != m_type)
			occq_reset();
		m_type = type;
	}
	virtual LT get_type() { return m_type; }
	//	4B-HWOCC-2 occlusion state access. Public because CRenderTarget::phase_occq
	//	(its own class, r5_rendertarget.cpp) writes it; CRender's harvest and
	//	accessor use the same entry points. `slot` < R5_OCCQ_FACE_SLOTS: point
	//	face 0..5, or 0 for a spot.
	OccqFace& occq_face(u32 slot) { return m_occq_face[slot]; }
	const OccqFace& occq_face(u32 slot) const { return m_occq_face[slot]; }
	u32 occq_generation() const { return m_occq_gen; }
	//	Every face back to visible/test-now, and a new generation so queries
	//	already in flight are ignored when they land.
	void occq_reset()
	{
		++m_occq_gen;
		for (OccqFace& f : m_occq_face)
			f = OccqFace();
	}
	//	Activation edge only, matching R4's set_active(true) ->
	//	spatial_register()+spatial_move(): the first indirect generation a
	//	newly-activated light gets. A light already active re-called with true
	//	is a no-op for R4's spatial_move() too (no position/rotation/range/cone
	//	changed), so this only fires on the false->true transition.
	virtual void set_active(bool b)
	{
		//	4B-HWOCC-2: any activation EDGE (torch toggles etc.) forces every
		//	face visible and orphans the queries still in flight. Edge only,
		//	not every call: an owner that re-asserts the same value each tick
		//	must not invalidate every pending result each frame.
		if (b != m_active)
			occq_reset();
		if (b && !m_active)
		{
			m_indirect_built = 0;
			//	R4's set_active(true) -> spatial_move() also zeroes
			//	m_moving_frames for a SPOT (light.cpp); a POINT's omnipart
			//	children are independent light* objects R4 never touches on
			//	the PARENT's activation, so only slot 0 (the spot walk's own
			//	slot) resets here - POINT face slots are untouched.
			//	This SPOT activation-edge reset touches 1 of the 6
			//	m_static_caster_frames slots per event (slot 0 only).
			if (SPOT == m_type)
			{
				if (RenderDebug::Enabled())
					++g_r5_br_reset_spot_activate;
				m_static_caster_frames[0] = 0;
			}
		}
		m_active = b;
	}
	virtual bool get_active() { return m_active; }
	//	R4's set_shadow(true) on a POINT deletes and recreates all six
	//	omnipart children (light.cpp) - fresh light* objects, fresh settle
	//	counters. Only the off->on transition gets fresh casters; repeated
	//	true and a SPOT's own toggle (no omnipart children) leave the
	//	cache untouched.
	//	This POINT shadow re-enable reset touches all 6
	//	m_static_caster_frames slots per event.
	virtual void set_shadow(bool b)
	{
		//	4B-HWOCC-2: a shadow toggle changes whether the light is queried at
		//	all (R4 recreates the omnipart children on it), so older state and
		//	pending queries are meaningless.
		if (b != m_shadow)
			occq_reset();
		if (b && !m_shadow && POINT == m_type)
		{
			if (RenderDebug::Enabled())
				++g_r5_br_reset_point_shadow;
			for (u8& f : m_static_caster_frames) f = 0;
		}
		m_shadow = b;
	}
	//	Raw m_shadow read, deliberately separate from is_shadowing():
	//	the full-admission-drop test in r5_rendertarget.cpp's
	//	phase_accumulate (progressive shadow-LOD residual) needs
	//	the light's OWN configured shadow flag, not is_shadowing()'s
	//	g_r5_noshadows-suppressed view of it - see that call site's own
	//	comment for why folding g_r5_noshadows in here would diverge
	//	from R4 under -noshadows.
	bool get_shadow() const { return m_shadow; }
	//	R4's light::spatial_move OMNIPART arm: the registration sphere of ONE
	//	face of a shadowed point light's six-way split. Both of R4's
	//	distance-driven per-face decisions read exactly this sphere and never
	//	the light's own position/range sphere, which belongs to the PARENT.
	//	`axis` is that face's cmDir[f].
	static void face_sphere(const Fvector& pos, const Fvector& axis, float range,
	                        Fvector& out_P, float& out_R)
	{
		out_R = range * M_SQRT1_2;
		out_P.mad(pos, axis, out_R);
	}
	//	R4's light::get_LOD() fade, evaluated against an EXPLICIT bounding
	//	sphere. R4 reads whatever sphere the spatial DB holds for the light the
	//	call lands on; a shadowed point light accumulates through its six
	//	OMNIPART children, whose spheres are face_sphere above, so the sphere is
	//	a parameter here instead of being derived from the light. R4's
	//	`distance = distSQ` side effect is not reproduced: its only consumer is
	//	the SSS-slot bookkeeping R5 answers with a fresh per-frame distance
	//	read instead of a cached field.
	static float lod_from_sphere(const Fvector& sphere_P, float sphere_R)
	{
		const float distSQ = Device.vCameraPosition.distance_to_sqr(sphere_P) + EPS;
		const float ssa = ps_r2_slight_fade * sphere_R / distSQ;
		return _sqrt(clampr((ssa - r_ssaGLOD_end) / (r_ssaGLOD_start - r_ssaGLOD_end), 0.f, 1.f));
	}
	//	R4's light::spatial_move POINT/SPOT arms: this light's OWN
	//	registration sphere. POINT is the trivial position/range sphere,
	//	SPOT the minimal enclosing cone sphere, obtuse (cone >= 90d) versus
	//	acute, exactly as R4 branches it. Every consumer that meters a camera
	//	distance to a light - the LOD fade below, grass-shadow admission,
	//	SSS-ext admission - is reproducing R4's vis.distance, which R4
	//	measures to this centre and never to the raw light position.
	void registration_sphere(Fvector& out_P, float& out_R) const
	{
		if (POINT == m_type)
		{
			out_P = stored_position;
			out_R = stored_range;
			return;
		}
		if (stored_cone >= PI_DIV_2)
		{
			out_P.mad(stored_position, stored_direction, stored_range);
			out_R = stored_range * tanf(stored_cone / 2.f);
			return;
		}
		out_R = stored_range / (2.f * _sqr(_cos(stored_cone / 2.f)));
		out_P.mad(stored_position, stored_direction, out_R);
	}
	//	R4's light::get_LOD(), ported. `if (!flags.bShadow) return 1` means
	//	this only ever matters for a shadowing light - unshadowed callers
	//	always see 1, never rejected and never faded. It reads this light's
	//	own registration sphere above. A shadowed point light's per-face
	//	draws do NOT use this: see face_sphere and phase_accumulate's
	//	per-face fade.
	float get_LOD() const
	{
		if (!m_shadow)
			return 1.f;
		Fvector sphere_P;
		float sphere_R;
		registration_sphere(sphere_P, sphere_R);
		return lod_from_sphere(sphere_P, sphere_R);
	}
	//	Progressive shadow-LOD fade and -noshadows/-r4_dev suppression, both
	//	folded onto this ONE accessor: every shadow-facing consumer in this
	//	tree already reads is_shadowing() before doing anything shadow-related
	//	(smap gates, volumetric-cone gate, shadowing census), and unlike
	//	get_active() this is NOT part of the IRender_Light interface, so
	//	xrGame never calls it - folding renderer-only admission logic in here
	//	cannot corrupt gameplay-visible state the way overloading get_active()
	//	would.
	//
	//	g_r5_noshadows: R4's -noshadows/-r4_dev suppression of local/static
	//	shadows, re-tested live here the same way R4 re-tests it on every
	//	export - see g_r5_noshadows's own declaration comment above.
	//
	//	get_LOD() > ps_r2_shadow_lod_min: R4's progressive-LOD admission gate.
	//	R4's gate drops a rejected light from the frame ENTIRELY - it never
	//	reaches Lights.add_light, so it casts no shadow AND contributes no
	//	unshadowed light either. R5's per-frame light admission loop lives in
	//	the render-target layer, so a light rejected here still accumulates
	//	unshadowed rather than dropping outright: a residual gap, smaller than
	//	full-strength shadow at any distance, not full closure.
	//	has_light_visible_from_sectors(*this), R4's other AND term on the same
	//	line, is ported separately as CRender::light_visible_from_sectors
	//	(r5_sectors.cpp), gated in phase_accumulate's own admission loop
	//	(r5_rendertarget.cpp) rather than folded into this accessor.
	bool is_shadowing() const
	{
		if (!m_shadow || g_r5_noshadows)
			return false;
		return get_LOD() > ps_r2_shadow_lod_min;
	}
	//	All three of these DISCARD the caller's value the way R4 does, and that
	//	is deliberate parity, not sloppiness. Storing the config value
	//	faithfully is the more "correct" reading of the interface and produces
	//	a visibly different game:
	//
	//	  * set_volumetric: R4 forces b TRUE for EVERY light whenever
	//	 ps_ssfx_volumetric.x > 0, and it ships at 1.0 - so on R4
	//	 essentially every light is volumetric. Honouring the per-light flag
	//	 instead leaves a camp full of lamps with a single volumetric light,
	//	 the player's torch.
	//	  * set_volumetric_intensity: R4 ignores the argument and re-reads the
	//	    global ps_ssfx_volumetric.y.
	//	 * set_volumetric_distance: R4 pins 1.0 unconditionally. Callers pass
	//	 a config value defaulting to 1.f, so it is 1.0 in practice anyway -
	//	 but authors never had to set that key, because the setter overrode
	//	 it regardless.
	//
	//	Keeping the caller's value here while phase_accumulate caps the march
	//	at min(range, distance) collapses the cone to one metre against R4's
	//	distance*range*0.95. See the cone-reach note there.
	virtual void set_volumetric(bool b)
	{
		if (ps_ssfx_volumetric.x > 0)
			b = true;
		m_volumetric = b;
	}
	virtual void set_volumetric_quality(float f) { m_volumetric_quality = f; }
	virtual void set_volumetric_intensity(float) { m_volumetric_intensity = ps_ssfx_volumetric.y; }
	virtual void set_volumetric_distance(float) { m_volumetric_distance = 1.0f; }
	//	The float is the interface's change-detection EPSILON, not a range:
	//	callers pass their own eps on every move, and treating it as a radius
	//	collapses the beam to a centimetre light. Range moves only through
	//	set_range.
	//	Both flip m_smap_sector_dirty (above) - see that field's comment for
	//	why rotation invalidates the seed cache too, not just position. Both
	//	also carry R4's OWN eps-gate, which resets m_static_caster_frames only
	//	on a REAL move - see that field's comment for why this second,
	//	eps-gated check exists separately from the always-dirty bit.
	//	R4's own compare-then-return: light::set_position returns before
	//	touching anything when the incoming value is within eps, so a
	//	sub-epsilon move neither re-stores the position nor re-seeds the
	//	smap sector (both below) - only a REAL move does either.
	virtual void set_position(const Fvector& P, const float eps = EPS)
	{
		if (stored_position.similar(P, eps))
			return;
		//	This real-move reset touches all 6 m_static_caster_frames
		//	slots per event.
		if (RenderDebug::Enabled())
			++g_r5_br_reset_position;
		for (u8& f : m_static_caster_frames) f = 0;
		m_indirect_built = 0;
		stored_position.set(P);
		m_smap_sector_dirty = true;
		m_light_sectors_dirty = true;
	}
	virtual void set_rotation(const Fvector& D, const Fvector& R, const float eps = EPS)
	{
		//	R4's own eps-gate (xrRender/light.cpp): the dot test reads the
		//	OLD stored direction against the raw incoming D, exactly as
		//	here, and on a real change gates BOTH the caster-frame reset
		//	and spatial_move()'s registration-sphere refresh - a SPOT's
		//	sphere is position+direction*R (light.cpp's SPOT arm), so a
		//	sub-epsilon rotation must not re-seed m_light_sectors any more
		//	than R4 re-registers the light. Counted as its own separate
		//	cause, never folded into the position/cone/range counters
		//	above/below.
		//	m_smap_sector_dirty stays unconditional below - see its own
		//	field comment for why rotation dirties it regardless of this
		//	gate.
		if (!fsimilar(1.f, stored_direction.dotproduct(D), eps))
		{
			if (RenderDebug::Enabled())
				++g_r5_br_reset_rotation;
			for (u8& f : m_static_caster_frames) f = 0;
			m_indirect_built = 0;
			m_light_sectors_dirty = true;
		}
		//	Normalized at store time, matching R4's own unconditional
		//	direction.normalize(D) (light.cpp): the basis builders'
		//	magnitude test must see a unit vector, never the raw caller
		//	input R4 never stores either.
		stored_direction.normalize(D);
		//	Right stays R5's own divergence from R4's unconditional
		//	right.normalize(R) - see stored_right's own declaration
		//	comment for why "none supplied" needs a safe zero state R4
		//	has no analogue for.
		if (R.square_magnitude() > EPS)
			stored_right.normalize(R);
		else
			stored_right.set(0.f, 0.f, 0.f);
		m_smap_sector_dirty = true;
	}
	//	R4's OWN eps-gate for range/cone resets m_static_caster_frames the same
	//	way set_position/set_rotation above do - see those comments and the
	//	field's own comment. R4's set_range scales its epsilon by the range
	//	itself (eps = max(range*0.1f, EPS)); set_cone compares with fsimilar's
	//	default EPS. Reproduced faithfully so a light whose owner calls
	//	set_range/set_cone every tick with an effectively-unchanged value
	//	(config re-application, idle zones) does not keep zeroing the 32-frame
	//	settle counters and starving static shadows the way an always-dirty
	//	gate would.
	//	R4's own compare-then-return, same shape as set_position above: a
	//	sub-epsilon cone/range does not re-store the value either, not just
	//	skip the caster-frames reset.
	virtual void set_cone(float angle)
	{
		if (fsimilar(stored_cone, angle))
			return;
		//	This real-move reset touches all 6 m_static_caster_frames
		//	slots per event.
		if (RenderDebug::Enabled())
			++g_r5_br_reset_cone;
		for (u8& f : m_static_caster_frames) f = 0;
		m_indirect_built = 0;
		stored_cone = angle;
		m_light_sectors_dirty = true;
	}
	virtual void set_range(float R)
	{
		float eps = _max(stored_range * 0.1f, EPS);
		if (fsimilar(stored_range, R, eps))
			return;
		//	This real-move reset touches all 6 m_static_caster_frames
		//	slots per event.
		if (RenderDebug::Enabled())
			++g_r5_br_reset_range;
		for (u8& f : m_static_caster_frames) f = 0;
		m_indirect_built = 0;
		stored_range = R;
		m_light_sectors_dirty = true;
	}
	//	STORED, not discarded: R4 uses virtual_size as the shadow projection's
	//	NEAR PLANE (its light export builds the projection from
	//	cone+tan_shift, 1.f, virtual_size, range+EPS_S), and its default is
	//	0.1. Substituting a hardcoded 0.05 there gives a 500:1 far/near ratio
	//	that crushes the usable depth range into the top 0.16 of the buffer -
	//	at that compression surfaces metres apart differ by thousandths, the
	//	flat bias swamps them, and shadowed lights read as self-occluded.
	virtual void set_virtual_size(float R) { m_virtual_size = R; }
	float get_virtual_size() const { return m_virtual_size; }
	//	Eager create, matching R4's light::set_texture (xrRender/light.cpp),
	//	which builds this light's cookie shader at the owner's configuration
	//	call and so starts the image load THERE. ref_texture::create both
	//	registers the texture and admits its load onto the loader pool
	//	(resptrcode_texture::create, xrRenderVK/vkSH_Texture.cpp); the load
	//	itself stays asynchronous, so this call never stalls. It MUST stay
	//	here rather than move to the first read: a resolve at the first
	//	accumulate starts the load from the very draw that needs it, and that
	//	draw then necessarily binds an unresident image.
	virtual void set_texture(LPCSTR name)
	{
		shared_str new_name = (name && name[0]) ? shared_str(name) : shared_str();
		if (new_name.equal(m_texture_name))
			return;
		m_texture_name = new_name;
		if (m_texture_name.size())
			m_texture.create(m_texture_name.c_str());
		else
			m_texture.destroy();
	}
	//	Plain accessor - null when the owner set no cookie, which is also the
	//	answer for a light that never reached set_texture.
	const ref_texture& get_texture() const { return m_texture; }
	virtual void set_color(const Fcolor& C) { stored_color.set(C); }
	virtual void set_color(float r, float g, float b) { stored_color.set(r, g, b, 1.f); }
	virtual void set_hud_mode(bool b) { m_hud = b; }
	//	Accumulation accessors. The shader reads the view-space position whose
	//	transform R4 does in accum_point/accum_spot via Device.mView; R5 does
	//	the same transform in phase_accumulate before upload.
	virtual const Fvector& get_position() const { return stored_position; }
	const Fvector& get_direction() const { return stored_direction; }
	//	IRender_Light::get_rotation: dev-mt's light::get_rotation returns
	//	direction_internal, the unit direction passed to set_rotation - the same
	//	value stored_direction holds - NOT the roll vector (that is get_right).
	virtual const Fvector& get_rotation() const { return stored_direction; }
	//	Unit, or exactly zero when the owner supplied none - see the field. Pass
	//	it to any basis builder whose result must carry the light's roll; pass a
	//	zero vector where the hull is roll-invariant, so the fallback branch is
	//	selected on purpose rather than by accident.
	virtual const Fvector& get_right() const { return stored_right; }
	float get_range() const { return stored_range; }
	virtual const float& get_cone() const { return stored_cone; }
	const Fcolor& get_color() const { return stored_color; }
	//	The seed sector for this light's shadow-caster gather - m_smap_sector's
	//	lazy resolution, out-of-line since it needs RImplementation. Called
	//	from render_spot_smap/render_point_smap once per light per frame.
	//	nullptr means the light's position resolved to no loaded sector
	//	(detectSector's documented miss case), which callers MUST treat as
	//	"fall back to the flat walk", never as "no casters".
	CSector_R5* resolve_smap_sector() const;
	//	Lazy-resolves one slot of m_indirect, out-of-line for the same reason
	//	resolve_smap_sector() above is (it needs RImplementation's raycast DB).
	//	Rebuilds that slot whenever it has not been built since the last real
	//	move or activation, or the live r2_gi_photons cvar no longer matches the
	//	budget the sets were last built with. Called once per drawn face of an
	//	admitted shadowed POINT, or once with INDIRECT_WHOLE for a spot or an
	//	unshadowed point, per frame - gated on R2FLAG_GI before this is reached.
	const xr_vector<Indirect>& gi_resolve_indirect(u32 slot = INDIRECT_WHOLE) const;
	bool get_volumetric() const { return m_volumetric; }
	float get_volumetric_quality() const { return m_volumetric_quality; }
	float get_volumetric_intensity() const { return m_volumetric_intensity; }
	float get_volumetric_distance() const { return m_volumetric_distance; }
	virtual bool get_hud_mode() { return m_hud; }
	//	R4's hud_light_apply/hud_light_restore, called once each by
	//	CRender::Render around the whole light walk - the m_hud_saved_* fields
	//	carry the contract. Idempotent both ways: a second apply cannot
	//	double-transform, and a restore without an apply is a no-op.
	void hud_to_world_apply()
	{
		if (!get_hud_mode() || m_hud_xformed)
			return;
		//	Denominator for g_r5_hud_basis_resets below: counted here, after
		//	the two early returns, so it is exactly the population that can
		//	reach that gate. RenderDebug::Enabled() read at the site, never cached.
		if (RenderDebug::Enabled())
			++g_r5_hud_basis_applies;
		m_hud_saved_position = stored_position;
		m_hud_saved_direction = stored_direction;
		m_hud_saved_right = stored_right;
		Device.hud_to_world(stored_position);
		Device.hud_to_world_dir(stored_direction);
		Device.hud_to_world_dir(stored_right);
		//	The settle counter is NOT reset merely because the bracket ran.
		//	R4's hud_light_apply (xrRender/lights_render.cpp) assigns
		//	light::position/direction as fields, not through a setter, so it
		//	reaches NONE of the paths that zero R4's m_moving_frames:
		//	neither light::spatial_move() (xrRender/light.cpp), which
		//	set_active/set_position/set_range/set_cone/set_rotation route
		//	through, nor the m_bFirstFrameAfterReset arm of CRender::Render
		//	(xrRenderPC_R4/r4_R_render.cpp), which zeroes it for every light
		//	in v_all_lights. An R4 HUD light therefore keeps refreshing its
		//	static casters through its ordinary settle window - from the
		//	transformed position, since the bracket runs ahead of the walk -
		//	and then freezes the last capture it took; zeroing on every
		//	bracket would instead pin the counter at 0, so the freeze is
		//	never reached and every frame pays a full sector traverse plus
		//	static walk that R4 does not.
		//
		//	It IS reset when the transformed basis itself moved. R4 builds a
		//	HUD light's shadow frustum in light::export_ (whose first act is
		//	xform_calc, itself frame-guarded), reached frame-guarded from
		//	CLight_DB::add_light BEFORE hud_light_apply runs - so R4 freezes
		//	its caster list against the very frustum that gathered it, and
		//	never rebuilds that frustum from the transformed basis. R5 has no
		//	such capture point: CRender::build_spot_xform/build_point_xform
		//	read get_position()/get_direction() LIVE, inside this bracket,
		//	every frame. Without this gate a frozen list could therefore be
		//	replayed under a frustum that has since moved, a state neither R4
		//	nor R5 without the freeze can reach. The epsilon is the
		//	eps-gated setters' own, so a bracket that reproduces the same
		//	world basis still costs nothing.
		//
		//	The settle counter is not the only thing reset: the sector seed
		//	and the GI photon set go with it. The reset must invalidate EVERY
		//	input keyed to the light's world placement, because R5 rebuilds
		//	all three from the transformed
		//	basis INSIDE this bracket. resolve_smap_sector() seeds the
		//	re-enabled static walk, and gi_generate() ray-casts from
		//	stored_position/stored_direction, both reached from
		//	phase_accumulate/render_spot_smap within it - where R4 computes
		//	its equivalents OUTSIDE, in spatial_move()'s get_sectors and
		//	gi_generate, so no R4-parity argument covers leaving them stale
		//	here. Nothing else refreshes them for a light placed once: this
		//	bracket assigns the fields directly, and the seed's only other
		//	writers are set_position/set_rotation. GI's severity is low only
		//	because R2FLAG_GI is off by default; the reset is still correct.
		if (!m_hud_world_position.similar(stored_position, EPS) ||
		    !m_hud_world_direction.similar(stored_direction, EPS) ||
		    !m_hud_world_right.similar(stored_right, EPS))
		{
			//	The one cause-attributed reset count: this branch, and only
			//	this branch, means the basis-move gate fired. The walk-site
			//	counters in r5.cpp cannot separate this cause from an
			//	eps-gated setter, a sector-generation change or a truncated
			//	retry, which is why both exist.
			if (RenderDebug::Enabled())
				++g_r5_hud_basis_resets;
			for (u8& f : m_static_caster_frames) f = 0;
			m_smap_sector_dirty = true;
			m_light_sectors_dirty = true;
			m_indirect_built = 0;
			m_hud_world_position = stored_position;
			m_hud_world_direction = stored_direction;
			m_hud_world_right = stored_right;
		}
		m_hud_xformed = true;
	}
	void hud_to_world_restore()
	{
		if (!m_hud_xformed)
			return;
		stored_position = m_hud_saved_position;
		stored_direction = m_hud_saved_direction;
		stored_right = m_hud_saved_right;
		m_hud_xformed = false;
	}
	virtual void set_is_playerlight(bool b) { m_is_playerlight = b; }
	virtual bool get_is_playerlight() { return m_is_playerlight; }
	virtual void set_ortho(bool b)
	{
		if (m_ortho == b)
			return;
		//	The shadow frustum changes shape, so any cached static casters were
		//	gathered against the old one (same reset set_cone does).
		for (u8& f : m_static_caster_frames) f = 0;
		m_ortho = b;
	}
	virtual bool get_ortho() { return m_ortho; }
	virtual vis_data& get_homdata() { return m_hom; }
	virtual void set_occq_mode(bool b) { m_occq = b; }
	virtual bool get_occq_mode() { return m_occq; }
	virtual void set_ignore_object(CObject* O) { m_ignore = O; }
	virtual CObject* get_ignore_object() { return m_ignore; }
	virtual void set_decor_object(CObject* O, int index = 0) { m_decor[index] = O; }
	virtual CObject* get_decor_object(int index = 0) { return m_decor[index]; }
	virtual void destroy(bool = true);
};

//	R4's light basis, in the one place both the shadow projection and the light
//	volume hull can reach it: whichever of them recomputed it on its own would
//	frame the beam differently from the other.
//
//	`right` non-degenerate means the owner supplied a roll reference, so the
//	basis is built from it and merely re-orthonormalized. A zero `right` selects
//	world up, biased onto Z when the light points nearly straight up or down.
//	Returns the UP vector build_camera_dir consumes; the right vector itself is
//	recovered from the cross product and is not an output.
IC Fvector r5_light_basis_up(const Fvector& dir, const Fvector& right)
{
	Fvector up;
	if (right.square_magnitude() > EPS)
	{
		up.crossproduct(dir, right);
		//	A right vector parallel to the direction leaves nothing to cross;
		//	that is not a supplied roll, so it falls through to world up.
		if (up.square_magnitude() > EPS)
		{
			up.normalize();
			return up;
		}
	}
	up.set(0.f, 1.f, 0.f);
	if (_abs(up.dotproduct(dir)) > .99f)
		up.set(0.f, 0.f, 1.f);
	Fvector fallback_right;
	fallback_right.crossproduct(up, dir);
	fallback_right.normalize();
	up.crossproduct(dir, fallback_right);
	up.normalize();
	return up;
}

class CGlow_R5 : public IRender_Glow
{
	bool m_active = false;

public:
	virtual void set_active(bool b) { m_active = b; }
	virtual bool get_active() { return m_active; }
	virtual void set_position(const Fvector&, const float = EPS_L) {}
	virtual void set_direction(const Fvector&) {}
	virtual void set_radius(float) {}
	virtual void set_texture(LPCSTR) {}
	virtual void set_color(const Fcolor&) {}
	virtual void set_color(float, float, float) {}
};

	//	A `build.lights` chunk-1 record: R5's copy of the fields R4's LoadHemi
	//	pulls off R_Light into a shared `light`. Deliberately NOT a `light` and
	//	NOT a CLight_R5 - the hemi set is read-only after level load, so it
	//	needs none of CLight_R5's mutable state, no ISpatialOwner
	//	registration, no `dcast_Light`. A free top-level struct (not nested in
	//	CRender) so xrRender/LightTrack.h can forward-declare it without
	//	including this header.
struct SHemiLight
{
	Fvector position;
	float range;
	Fcolor color;
	float attenuation0, attenuation1, attenuation2;
	float falloff;
};

	//	The R5-native record LoadStaticLights folds a non-directional
	//	fsL_LIGHT_DYNAMIC record into. R4's static-point branch sets only
	//	position/range/color for this case - no attenuation/falloff, unlike
	//	SHemiLight above - so that is everything this record carries.
	//	Deliberately NOT a CLight_R5 and NOT R4's `light`, the same boundary
	//	SHemiLight documents: this is read-only level data, not a live,
	//	spatially-registered dynamic light. CRender::v_static_feed is the one
	//	place a record ever becomes a CLight_R5, and only while
	//	r2_allow_r1_lights is set.
struct SStaticLight
{
	Fvector position;
	float range;
	Fcolor color;
};

class CRender : public IRender_interface, public IDSGraphManager, public pureFrame
{
public:
	// Shared blenders spell the A-test mode through this class; the values
	// are R4's.
	enum
	{
		MSAA_ATEST_NONE = 0x0,
		MSAA_ATEST_DX10_0_ATOC = 0x1,
		MSAA_ATEST_DX10_1_NATIVE = 0x2,
		MSAA_ATEST_DX10_1_ATOC = 0x3,
	};

	R5_ShaderOptions o;

	//	Height-map source names Blender_BmmD publishes for terrain blenders; only R4's
	//	blur blender consumes them, R5 just has to provide the slot.
	LPCSTR MapTextures[4] = {};

	// Null until the model layer joins; the console dump commands null-check
	// before dereferencing.
	CModelPool* Models = nullptr;
	CPSLibrary PSLibrary;
	CRenderTarget* Target = nullptr;
	// Grass and small bushes. Owned here the way R4 owns it; the
	// shared manager reads RImplementation.Details by name in MT_CALC, so the
	// spelling is not ours to choose.
	CDetailManager* Details = nullptr;
	//	True when a level.details is loaded. Details->Load() closes dtFS once the
	//	slots are copied out, so dtSlots is the loaded marker (as in R1-R4).
	bool has_details() const;
	//	Bullet holes, blood and decals - R4's Wallmarks, owned for the
	//	renderer's lifetime like Details above: created in CRender::create,
	//	because the constructor runs at static-init, before the device and
	//	RCache exist and the engine captures RCache's dynamic VB in its own
	//	ctor, and destroyed in destroy(). The entry-point virtuals below
	//	forward here.
	CWallmarksEngine* m_wallmarks_engine = nullptr;

	// Level-wide geometry, filled by the level loader and indexed by the ids
	// stored in every OGF. The `x`-prefixed set is the alternative (fast-path,
	// shadow-only) geometry a visual asks for with _alt = TRUE.

	//	Every registered dynamic light, for the accumulation phase to walk. R5
	//	has no dsgraph to capture lights, so the list is raw and unfiltered.
	xr_vector<CLight_R5*> v_all_lights;

	//	Static-hemi set, loaded once per level in level_Load (build.lights
	//	chunk 1, mirroring R4's LoadHemi) and cleared in level_Unload. The ONLY
	//	reader is CROS_impl::prepare_lights' R5 arm, a bounded linear scan,
	//	chosen so this never touches g_SpatialSpaceLights or CLight_R5.
	//
	//	INVARIANT: these records must NEVER be pushed into v_all_lights and
	//	must NEVER be walked by CRenderTarget::phase_accumulate. They are R4's
	//	`bStatic` hemi lights, and static lighting already lives in lightmaps
	//	(R4's own bStatic skip in add_light is exactly this rule) - so
	//	accumulating them here a second time as dynamic lights would
	//	double-light the level.
	//	Observable consequence of the invariant: the '* VK light list: %u held'
	//	count, which walks v_all_lights only, must stay numerically unchanged
	//	across a level load with a non-trivial hemi set, because nothing in
	//	this array ever calls light_create().
	xr_vector<SHemiLight> v_hemi;

	//	fsL_LIGHT_DYNAMIC's non-directional records (R4's static-point branch),
	//	loaded by LoadStaticLights from level_Load and cleared by
	//	UnloadStaticLights from level_Unload. Authoritative storage - never
	//	itself walked by CRenderTarget::phase_accumulate; see v_static_feed
	//	below for the only bridge into the light loop.
	xr_vector<SStaticLight> v_static;

	//	Whether fsL_LIGHT_DYNAMIC carried a directional record this level -
	//	R4's own load-time invariant ("Where is sun?") mirrored as a live flag
	//	so IsSun() has something to gate on rather than a hard
	//	assert-and-continue. The record's direction/color are NEVER read into
	//	GetSunDirection/GetSunColor: R5 recomputes those from the environment
	//	every frame with the identical adapted-direction formula R4's light
	//	database update uses. This flag only says a sun EXISTS to recompute,
	//	which is exactly what the directional record establishes.
	bool m_has_sun_record = false;

	//	The live bridge from v_static into RImplementation.v_all_lights, the
	//	one vector CRenderTarget::phase_accumulate walks. Grown/shrunk by
	//	UpdateStaticLightFeed (called from CRender::Render every frame) as
	//	r2_allow_r1_lights flips - empty whenever the flag is off, so the
	//	flag's default OFF state leaves v_all_lights, and every counter
	//	phase_accumulate derives from it, genuinely absent rather than
	//	present-but-inactive. Entries are CLight_R5 instances (light_create()'s
	//	product - the accumulation loop accepts no other concrete type), one
	//	per live v_static record; the record itself never becomes one.
	xr_vector<CLight_R5*> v_static_feed;
	typedef svector<D3DVERTEXELEMENT9, MAXD3DDECLLENGTH + 1> VertexDeclarator;
	xr_vector<VertexDeclarator> nDC, xDC;
	xr_vector<ID3DVertexBuffer*> nVB, xVB;
	xr_vector<ID3DIndexBuffer*> nIB, xIB;
	xr_vector<FSlideWindowItem> SWIs;
	xr_vector<ref_shader> Shaders;
	xr_vector<dxRender_Visual*> Visuals;

	//	R5-owned sector/portal storage. Loaded by LoadSectors from level_Load,
	//	torn down by UnloadSectors from level_Unload; r5_sectors.h owns the
	//	element types. m_portals is sized once from fsL_PORTALS's byte count
	//	before any sector references a portal by ID and never grows again for
	//	the level's lifetime, so pointers into it (CPortal_R5::front/back) stay
	//	valid without the per-portal xr_new/xr_delete pair R4's Portals[]
	//	needs. rmPortals keeps R4's own name for direct comparison.
	xr_vector<CPortal_R5> m_portals;
	xr_vector<CSector_R5> m_sectors;
	CDB::MODEL* rmPortals = nullptr;
	//	Largest-root-box sector, R4's outdoor-sector heuristic - no on-disk
	//	flag says which sector is outdoors.
	CSector_R5* pOutdoorSector = nullptr;
	//	R4's detectSector result cache, CRender::Calculate's frame-to-frame
	//	sector-change memory. Reset by LoadSectors/UnloadSectors; Calculate()
	//	is what advances it away from nullptr, once per frame the camera has
	//	actually moved.
	CSector_R5* pLastSector = nullptr;
	//	R4's vLastCameraPos: Calculate()'s motion gate for the block above -
	//	skips the detect ray entirely on a frame the camera hasn't moved, which
	//	is also what keeps OnSectorChanged from firing while stationary. Reset
	//	on BOTH level load and unload rather than R4's unload-only reset: the
	//	zero default member initializer already covers "never loaded a level
	//	yet", and an explicit reset at both load-boundary hooks is the stated
	//	contract here.
	Fvector vLastCameraPos = {0.f, 0.f, 0.f};
	//	Bumped by both LoadSectors and UnloadSectors -
	//	CLight_R5::resolve_smap_sector's guard against a light surviving a
	//	level transition with a cached CSector_R5* pointing into the OLD
	//	(freed or reused) m_sectors storage above. See that field's own comment
	//	for the full hazard.
	u32 m_sectors_generation = 0;

	// The four accessors the shared visual layer loads geometry through
	// (FVisual.cpp, FTreeVisual.cpp). Out of line in r5.cpp because they
	// range-check and report a bad id rather than reading past the vector: a
	// level built against a different engine version is the case that produces
	// one, and a silent overread there is unreadable in a crash log.
	D3DVERTEXELEMENT9* getVB_Format(int id, BOOL _alt = FALSE);
	ID3DVertexBuffer* getVB(int id, BOOL _alt = FALSE);
	ID3DIndexBuffer* getIB(int id, BOOL _alt = FALSE);
	FSlideWindowItem* getSWI(int id);
	//	R4's non-virtual accessor, same name and bounds-checked shape:
	//	CSector_R5::load calls this to resolve each fsP_Portals u16 ID to its
	//	pre-sized portal shell.
	IRender_Portal* getPortal(int id);
	//	Real count now that sectors actually load; the default in
	//	IRender_interface is a hardcoded 0. No in-tree R5 caller yet - the
	//	shared consumers are not compiled into this project - but this is R5's
	//	own SectorsCount, so keeping it truthful costs nothing.
	virtual size_t SectorsCount() { return m_sectors.size(); }
	virtual ref_shader getShader(int id);

private:
	void LoadBuffers(CStreamReader* fs, BOOL _alternative);
	void LoadVisuals(IReader* fs);
	void LoadSWIs(CStreamReader* fs);
	//	Builds the VkPipelines the level's own geometry will ask for, at load
	//	instead of mid-frame. See r5_loader.cpp for what it can and cannot warm.
	void PrewarmPipelines();
	//	Sector storage load/unload (r5_sectors.cpp). sector_at is declared
	//	here, separately from the public virtual getSector(int) below, on
	//	purpose: it is the load-time-only lookup LoadSectors uses to wire
	//	CPortal_R5::front/back from a portal record's u16 sector IDs. The
	//	two-arg direction-probe detectSector overload sits beside it - R4 keeps
	//	that one public, but nothing outside CRender::detectSector(P) calls it
	//	in-tree, so it gets the same private-helper treatment as sector_at.
	void LoadSectors(IReader* fs);
	void UnloadSectors();
	CSector_R5* sector_at(int id);
	IRender_Sector* detectSector(const Fvector& P, Fvector& dir);

	//	fsL_LIGHT_DYNAMIC load/unload, symmetric with LoadSectors/UnloadSectors
	//	just above - same private-helper treatment, called only from
	//	level_Load/level_Unload.
	void LoadStaticLights(IReader* fs);
	void UnloadStaticLights();
	//	Per-frame consumption gate (called from CRender::Render() ahead of
	//	Target->phase_accumulate()): grows/shrinks v_static_feed against
	//	r2_allow_r1_lights and re-tests every live entry's fog_distance each
	//	frame, mirroring R4's add_light static arm.
	void UpdateStaticLightFeed();

public:

	// Per-shader extra defines (uber_deffer's tessellation options). The R4
	// shape: blenders push options around a compile, shader_compile appends
	// them to the define set, then clearAllShaderOptions.
	xr_vector<std::pair<shared_str, shared_str>> m_ShaderOptions;
	void addShaderOption(const char* name, const char* value)
	{
		m_ShaderOptions.emplace_back(shared_str(name), shared_str(value));
	}
	void clearAllShaderOptions() { m_ShaderOptions.clear(); }

	// The CLSID switch from r2_blenders.cpp, reachable as
	// RImplementation.blender_create the way the shared palette code spells
	// it. Defined in r5_blenders.cpp; r2_blenders.cpp itself is not compiled,
	// because it defines these as members of R4's CRender.
	virtual IBlender* blender_create(CLASS_ID cls);
	virtual void blender_destroy(IBlender*& B);

	CRender()
	{
		hud_loading = false;
		m_MSAASample = -1;
	}

	virtual GenerationLevel get_generation() { return GENERATION_R2; }
	virtual bool is_sun_static() { return o.sunstatic; }
	//	MUST report R4's own top DX-level value (0x000A0001), not an R5-only
	//	class: shipped scripts test `render_get_dx_level() == 655361` for
	//	equality to select the DX10.1+/DX11 lighting path, so any higher value
	//	silently drops those branches. Nothing in-repo or in the audited script
	//	corpus tests an upper bound above it.
	virtual DWORD get_dx_level() { return 0x000A0001; }

	//	Sun values for the game-side Lua bindings (level.get_sun_*). R4 answers
	//	these from its adapted sun light; R5 has no light database, so the
	//	bodies recompute the same values from the same environment source that
	//	light is fed from. The direction half is not on the interface: it is
	//	shared with GetSunPosition and read by CROS_impl::calc_sun_value for
	//	the per-object sun-occlusion ray, where R4 reads its own adapted sun.
	Fvector GetSunDirection();
	virtual Fvector GetSunPosition();
	virtual Fcolor GetSunColor();
	virtual float GetSunIntensity();
	virtual bool IsSun();

	virtual void create();
	virtual void destroy();
	virtual void reset_begin();
	virtual void reset_end();

	virtual void level_Load(IReader*);
	virtual void level_Unload();

	// pureFrame - drains the model delete queue every frame, as R4 does.
	virtual void _BCL OnFrame();

	virtual HRESULT shader_compile(LPCSTR name, DWORD const* pSrcData, UINT SrcDataLen,
	                               LPCSTR pFunctionName, LPCSTR pTarget, DWORD Flags, void*& result);

	virtual LPCSTR getShaderPath() { return "r3\\"; }
	//	The public sector queries, filled from the private
	//	sector_at/detectSector(P,Fvector&) seams above (definitions in
	//	r5_sectors.cpp). translateSector sits with them because R4 declares all
	//	four together.
	virtual IRender_Sector* getSector(int id) { return sector_at(id); }
	virtual IRenderVisual* getVisual(int id);
	virtual IRender_Sector* detectSector(const Fvector& P);
	IRender_Sector* detectLastSector(const Fvector& P);
	//	Static-wallmark sector admission (WallmarksEngine.cpp's USE_VK
	//	branch): mirrors R4 CDSGraphManager::is_sector_visible
	//	(r__dsgraph_manager.h) - true for the traversal's start sector
	//	(pLastSector, including both null) or a sector with a non-empty
	//	m_camera_sector_frustums entry, false otherwise. Definition in
	//	r5_sectors.cpp beside detectLastSector.
	bool is_sector_visible(const IRender_Sector* sector) const;
	int translateSector(IRender_Sector* pSector);
	//	Non-recursive volume-touch helpers, public like translateSector and
	//	detectSector above and like R4's own detectSectors_sphere/frustum -
	//	the per-light shadow gather calls these directly, as R4's light code
	//	does. Definitions sit beside TraverseSectors in r5_sectors.cpp;
	//	SectorVisitor/SectorTraverseStats are declared in r5_sectors.h.
	void detectSectorsBox(CSector_R5* sector, const Fvector& center, const Fvector& half_dim, const SectorVisitor& visit);
	void detectSectorsFrustum(CSector_R5* sector, const CFrustum& frustum, const SectorVisitor& visit);
	//	R5's port of light::has_light_visible_from_sectors (xrRender/
	//	light.cpp) - phase_accumulate's own per-light admission loop
	//	(r5_rendertarget.cpp) is the call site this backs; the fail-open
	//	rules and the R4 citation live on the definition (r5_sectors.cpp).
	bool light_visible_from_sectors(CLight_R5* L);
	virtual IRender_Target* getTarget() { return &m_target; }

	virtual void flush() {}
	virtual void add_Occluder(Fbox2&) {}

	//	Wallmarks: R4's exact forwarding chain, inlined onto
	//	R5's engine instance. The two ref_shader overloads are R4 CRender
	//	members, not interface virtuals, but they carry the suppress_wm and
	//	VERIFY2 gates every other entry-point funnels through, so they exist
	//	here too and the interface virtuals route exactly as R4's do.
	virtual void add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V,
	                                float ttl = 0.f, bool ignore_opt = false, bool random_rotation = true)
	{
		add_StaticWallmark(S, P, s, T, V, ttl, ignore_opt, random_rotation ? ::Random.randF(-20.f, 20.f) : 0.f);
	}
	virtual void add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V,
	                                float ttl, bool ignore_opt, float rotation)
	{
		if (T->suppress_wm) return;
		VERIFY2(_valid(P) && _valid(s) && T && V && (s > EPS_L), "Invalid static wallmark params");
				m_wallmarks_engine->AddStaticWallmark(T, V, P, &*S, s, ttl, ignore_opt, rotation);
	}
	virtual void add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V,
	                                float ttl = 0.f, bool ignore_opt = false, bool random_rotation = true)
	{
		add_StaticWallmark(pArray, P, s, T, V, ttl, ignore_opt, random_rotation ? ::Random.randF(-20.f, 20.f) : 0.f);
	}
	virtual void add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V,
	                                float ttl, bool ignore_opt, float rotation)
	{
		dxWallMarkArray* pWMA = (dxWallMarkArray*)pArray;
		ref_shader* pShader = pWMA->dxGenerateWallmark();
		if (pShader) add_StaticWallmark(*pShader, P, s, T, V, ttl, ignore_opt, rotation);
			}
	virtual void add_StaticWallmark(const wm_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V)
	{
		dxUIShader* pShader = (dxUIShader*)&*S;
		add_StaticWallmark(pShader->hShader, P, s, T, V, 0.0f, false, true);
	}
	virtual void clear_static_wallmarks() { m_wallmarks_engine->clear(); }
	//	Bodies in r5.cpp, NOT inline here: the IKinematics* -> CKinematics*
	//	downcast must see the complete type. CKinematics inherits
	//	FHierrarhyVisual FIRST and IKinematics second, so the base pointer
	//	sits at a nonzero offset; with only a forward declaration a C-style
	//	cast silently degrades to reinterpret_cast, skips the adjustment, and
	//	every member read lands at the wrong offset. R4 makes the same cast
	//	where the skeleton header is included.
	virtual void add_SkeletonWallmark(const Fmatrix* xf, IKinematics* obj, IWallMarkArray* pArray,
	                                  const Fvector& start, const Fvector& dir, float size, float ttl, bool ignore_opt);
	virtual void remove_SkeletonWallmarksFromObject(IKinematics* obj);
	virtual void update_Wallmarks() { m_wallmarks_engine->UpdateWallmarks(); }
	virtual IRender_Light* light_create()
	{
		CLight_R5* L = xr_new<CLight_R5>();
		v_all_lights.push_back(L);
		return L;
	}

	//	Out of line: CROS_impl is only known to r5.cpp, which includes
	//	xrRender/LightTrack.h. Keeping the definition in one place is also what
	//	makes apply_object's downcast sound - see there.
	virtual IRender_ObjectSpecific* ros_create(IRenderable*);
	virtual void ros_destroy(IRender_ObjectSpecific*& p) { xr_delete(p); }
	virtual IRender_Glow* glow_create() { return xr_new<CGlow_R5>(); }

	//	Per-object lighting for model shaders. Static geometry samples its hemi
	//	term out of the level lightmap; a model has no lightmap, so with these
	//	left unset its hemi reads zero and the object goes black wherever the
	//	sun does not reach it.
	//
	//	Filled by apply_object from the object's CROS_impl, exactly as R4's own
	//	apply_object fills its three.
	//
	//	Initial values only - they cover frame zero and any draw whose object
	//	carries no ROS at all. They are R4's OPEN-SKY CEILING at the default
	//	r2_dhemi_sky_scale (0.08): the per-face sums of LightTrack's 26-entry
	//	`hdir` table with every ray reaching the sky, times that scale, floored
	//	at CROS_impl::update's own 1/255. No hdir entry points below the
	//	horizon, hence the floor on the down face. Face order is CROS_impl's:
	//	+X +Y +Z then -X -Y -Z. A real traced object lands at or below these.
	float o_hemi = 0.75f * 0.08f;
	float o_sun = 0.75f;
	float o_hemi_cube[6] = {0.540f, 0.809f, 0.538f, 0.540f, 1.f / 255.f, 0.538f};

	//	Shader Bus: apply_object sets this when the object's OWN obj_hotness
	//	lane value (ShaderBus::object_hotness) replaced the engine hotness, so
	//	the draw right after it skips the per-material hot-texture test below.
	//	Consumed (cleared) by the next apply_lmaterial/apply_lmaterial_tracked,
	//	exactly as dev-mt r4.h's o_hotness_own.
	bool o_hotness_own = false;

	//	Out of line: IRenderable is only forward-declared here.
	void apply_object(IRenderable* O);

	//	Out of line: r5.cpp's cl_LOD binder owns the constant handle this
	//	writes through. See r5.cpp's set_LOD/calcLOD comment block.
	void set_LOD(float LOD);

	//	By name rather than through RCache.hemi: that caches an R_constant* which
	//	the blender recorder only fills while a draw applies its table, so on
	//	R5's push-descriptor path the pointer would still belong to the previous
	//	shader. A name lookup always resolves against the table now bound.
	//	The four constant names apply_lmaterial resolves per call, interned
	//	ONCE as members so a call does table lookups only, never a string-
	//	container dock. Members and NOT function-local statics on purpose: the
	//	shared_str container is torn down before function-local statics at CRT
	//	atexit, so a static shared_str here would dereference a dead container
	//	at shutdown (xrstring.h's own note on str_container). Filled lazily on
	//	first use, released by CRender::destroy().
	shared_str m_lmat_k_base;
	shared_str m_lmat_k_pos;
	shared_str m_lmat_k_neg;
	shared_str m_lmat_k_mat;
	void lmat_keys_init()
	{
		m_lmat_k_base._set("s_base");
		m_lmat_k_pos._set("hemi_cube_pos_faces");
		m_lmat_k_neg._set("hemi_cube_neg_faces");
		m_lmat_k_mat._set("L_material");
	}
	void lmat_keys_release()
	{
		m_lmat_k_base = shared_str();
		m_lmat_k_pos = shared_str();
		m_lmat_k_neg = shared_str();
		m_lmat_k_mat = shared_str();
	}

	//	The texture bound at the CURRENT table's s_base sampler, or null.
	CTexture* lmat_base_texture()
	{
		if (!m_lmat_k_base)
			lmat_keys_init();
		if (R_constant* C = RCache.get_c(m_lmat_k_base))
			return RCache.get_ActiveTexture(u32(C->samp.index));
		return nullptr;
	}

	//	L_material.w carries the surface's material id, remapped the way
	//	R4 does so the shader's lookup lands on the same row.
	static float lmat_mtl_w(float mtl) { return (mtl < 5.f) ? (mtl + .5f) / 4.f : mtl; }

	//	Counters for the -dxdebug 'VK lmat elide:' line (r5.cpp): runs that
	//	applied vs runs apply_lmaterial_tracked skipped. -dxdebug only.
	u32 m_lmat_applied = 0;
	u32 m_lmat_elided = 0;

	//	What apply_lmaterial_tracked last wrote for the run loop that owns it.
	struct LmatTrack
	{
		const void* ctable = nullptr;
		float mtl_w = 0.f;
		bool hot = false;
		bool glow = false;
		bool valid = false;
	};

	//	The whole of apply_lmaterial's output is a function of exactly four
	//	inputs: the bound constant table (which constants exist and where the
	//	shadow is), L_material.w (s_base's texture m_material), and that
	//	texture's hot / glowing flags. o_hemi/o_sun/o_hemi_cube are constant
	//	across a draw loop (only apply_object moves them) and the writes land
	//	in the table's own persistent constant shadow, which nothing but a
	//	table switch (set_Constants - handlers re-seat, hemi.unmap()) or a
	//	later write touches. So a run that keeps the SAME table with the SAME
	//	(mtl_w, hot, glow) would rewrite the bytes already there.
	void lmat_write(float mtl_w, bool hot, bool glow)
	{
		//	R4's per-material heat/glow mask (r4.h apply_lmaterial): only the
		//	mounted texture xrGame flagged hot/glowing carries L_hotness/
		//	L_glowing: every other bound material clears both, so
		//	apply_object's per-object value cannot bleed onto a draw whose
		//	surface was never marked hot or glowing.
		if (!hot)
			RCache.hemi.set_hotness(0.f, 0.f, 0.f, 0.f);
		if (!glow)
			RCache.hemi.set_glowing(0.f, 0.f, 0.f, 0.f);

		//	RCache.hemi MUST be fed, not just the by-name constants: R5 runs
		//	the standard constant handlers at set_Constants, and
		//	binder_material/binder_hemi_cube_* upload RCache.hemi - so leaving
		//	it unwritten lets any element (re)bind after this call stomp
		//	L_material back to zero, packing material 0 into the G-buffer.
		//	Writing hemi makes the handler and the by-name set agree on every
		//	ordering, and set_Element-only paths inherit the last value exactly
		//	as R4's do.
		//	Face order is CROS_impl's: +X +Y +Z then -X -Y -Z.
		RCache.hemi.set_material(o_hemi, o_sun, 0.f, mtl_w);
		RCache.hemi.set_pos_faces(o_hemi_cube[0], o_hemi_cube[1], o_hemi_cube[2]);
		RCache.hemi.set_neg_faces(o_hemi_cube[3], o_hemi_cube[4], o_hemi_cube[5]);
		RCache.set_c(m_lmat_k_pos, o_hemi_cube[0], o_hemi_cube[1], o_hemi_cube[2], 0.f);
		RCache.set_c(m_lmat_k_neg, o_hemi_cube[3], o_hemi_cube[4], o_hemi_cube[5], 0.f);
		RCache.set_c(m_lmat_k_mat, o_hemi, o_sun, 0.f, mtl_w);
	}

	void apply_lmaterial()
	{
		//	Shader Bus obj_ lanes: a material step right after apply_object keeps
		//	that object's values, any other one restores the lanes' defaults
		//	(R_bus_object::apply_static; a single branch when the table has no
		//	obj_ lane). First, like dev-mt r4.h, ahead of every early-out.
		RCache.bus_object.apply_static();
		const bool hotness_own = o_hotness_own;
		o_hotness_own = false;
		CTexture* T = lmat_base_texture();
		const float mtl = T ? T->m_material : 0.f;
		lmat_write(lmat_mtl_w(mtl), hotness_own || (T && T->m_is_hot), T && T->m_is_glowing);
		if (RenderDebug::Enabled())
			lmat_note(T, mtl);
	}

	//	apply_lmaterial for a sorted run loop: skips the writes when the run
	//	keeps the previous run's table and resolves to the same (mtl_w, hot,
	//	glow). `ct` MUST be the table the run's set_Element just bound, and
	//	`last` MUST be fresh (valid == false) at loop start and be the only
	//	apply path used between its runs. The resolve itself (one s_base
	//	lookup + the texture's three fields) is still done per run: it is the
	//	input, so it cannot be skipped. Returns TRUE if it wrote.
	bool apply_lmaterial_tracked(const void* ct, LmatTrack& last)
	{
		//	Shader Bus: NOT covered by the elision below. The bus write is
		//	per material step and depends on R_bus_object's own state (whether
		//	an object draw just ran, the lane set of the table now bound), none
		//	of which is among the four inputs the elision keys on, so it runs
		//	on every call, before the test. It is one branch when the table
		//	declares no obj_ lane; with lanes it rewrites their defaults, which
		//	is what a run following an object draw or a table switch needs.
		RCache.bus_object.apply_static();
		const bool hotness_own = o_hotness_own;
		o_hotness_own = false;
		CTexture* T = lmat_base_texture();
		const float mtl = T ? T->m_material : 0.f;
		const float mtl_w = lmat_mtl_w(mtl);
		const bool hot = hotness_own || (T && T->m_is_hot);
		const bool glow = T && T->m_is_glowing;
		//	Float compare on purpose: a NaN material never matches and so
		//	always writes.
		if (last.valid && last.ctable == ct && last.mtl_w == mtl_w && last.hot == hot && last.glow == glow)
		{
			if (RenderDebug::Enabled())
				++m_lmat_elided;
			return false;
		}
		lmat_write(mtl_w, hot, glow);
		if (RenderDebug::Enabled())
		{
			++m_lmat_applied;
			lmat_note(T, mtl);
		}
		last.ctable = ct;
		last.mtl_w = mtl_w;
		last.hot = hot;
		last.glow = glow;
		last.valid = true;
		return true;
	}

	void lmat_note(CTexture* T, float mtl)
	{
		//	-dxdebug material telemetry, wall-clock throttled: per frame, the
		//	apply count and the distinct (base texture -> mtl) pairs. Splits an
		//	angular material flicker into "the value for a texture moved"
		//	(input instability) versus "values are stable but some draw path
		//	inherited another surface's material" (a set_Element-only path).
		//
		//	Gated on RenderDebug::Enabled(), never on a fresh command-line scan: this
		//	function runs once per state run in the sorted draw loop and once
		//	per dynamic object, so the gate must cost a load and a branch.
		if (RenderDebug::Enabled())
		{
			static u32 s_frame = 0, s_applies = 0, s_seen_n = 0, s_over = 0, s_next = 0;
			//	s_tex holds raw pointers ONLY for same-frame dedup comparison
			//	and MUST NEVER be dereferenced: the print below fires on a
			//	LATER frame, and across a level reload these textures are
			//	already freed - reading a name off one of them here crashes on
			//	every reload. The name is captured at insertion into s_name
			//	instead: shared_str is pool-refcounted, so the copy outlives
			//	the texture safely.
			static CTexture* s_tex[12];
			static shared_str s_name[12];
			static float s_mtl[12];
			if (Device.dwFrame != s_frame)
			{
				if (Device.dwTimeGlobal >= s_next && s_applies)
				{
					s_next = Device.dwTimeGlobal + 2000;
					VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK lmat: %u applies, %u distinct%s", s_applies, s_seen_n,
					    s_over ? " (+overflow)" : "");
					for (u32 k = 0; k < s_seen_n; ++k)
						VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK lmat:   '%s' mtl %.3f",
						    s_name[k].c_str() ? s_name[k].c_str() : "<none>", s_mtl[k]);
				}
				s_frame = Device.dwFrame;
				s_applies = 0; s_seen_n = 0; s_over = 0;
			}
			++s_applies;
			CTexture* T2 = T;
			bool found = false;
			for (u32 k = 0; k < s_seen_n; ++k)
				if (s_tex[k] == T2) { found = true; break; }
			if (!found)
			{
				if (s_seen_n < 12)
				{
					s_tex[s_seen_n] = T2;
					s_name[s_seen_n] = T2 ? T2->cName : shared_str("<none>");
					s_mtl[s_seen_n] = mtl;
					++s_seen_n;
				}
				else ++s_over;
			}
		}
	}
	IRenderVisual* model_CreatePE(LPCSTR name);
	virtual IRenderVisual* model_CreateParticles(LPCSTR name);
	//	R4's CRender::ExportParticles/ImportParticles (r4.cpp), ported: the
	//	base IRender no-op (xrEngine/Render.h) left the console's "export/
	//	import particles" commands (xr_ioc_cmd.cpp) silent on R5. PSLibrary is
	//	renderer-agnostic, so the bodies are R4's verbatim.
	virtual void ExportParticles();
	virtual void ImportParticles();
	virtual IRenderVisual* model_Create(LPCSTR name, IReader* data = 0);
	virtual IRenderVisual* model_CreateChild(LPCSTR name, IReader* data);
	virtual IRenderVisual* model_Duplicate(IRenderVisual* V);
	virtual void model_Delete(IRenderVisual*& V, BOOL bDiscard = FALSE);
	virtual void model_Delete_Deffered(IRenderVisual*& V);
	//	Detail models back the rain drop and the lightning bolt; both are
	//	CDetail geometry loaded straight from a reader, not scene visuals.
	virtual IRender_DetailModel* model_CreateDM(IReader* F);
	virtual void model_Delete(IRender_DetailModel*& F);
	virtual void model_Logging(BOOL bEnable);
	virtual void models_Prefetch();
	virtual void models_PrefetchOne(LPCSTR name, bool assert = true);
	virtual void models_Clear(BOOL b_complete);
	virtual bool models_Exists(LPCSTR name, bool no_prefetch = false);

	//	Lua level.take_screenshot. Implemented in r5_stubs.cpp, the same
	//	out-of-line convention as Screenshot()/ScreenshotImpl() below.
	virtual void TakeScreenshot(LPCSTR path, Fvector2 dimensions, DxEncoding encoding = eDXE_A8R8G8B8);

	//	Distortion draws held back for the rt_Distort scope. Statics carry
	//	identity; dynamics carry their world transform; HUD entries
	//	additionally need the HUD projection re-applied at draw time, since a
	//	lens sits centimetres from the camera and is clipped under the world
	//	near plane.
	//	R4's distort drain takes static, THEN dynamic, THEN HUD under its own
	//	CHudInitializer(true) bracket - three independent DESCENDING-distSQ
	//	sorts (the same direction as the strict-B2F Sorted bucket, opposite of
	//	Wmark/Emissive), never one merged sort. `dynamic` and `distSQ` are what
	//	render_scene_distort needs to reproduce that three-phase drain out of
	//	this single stash; both default to the static classification
	//	(FALSE/0.f).
	struct DistortEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		BOOL hud;
		//	R4 calls apply_object(item.pObject) before every draw in its sorted
		//	graph drain, so the object must be captured here: the drain runs
		//	after set_Object() has already moved on, the same reason
		//	SmapTshEntry carries this field. nullptr for every static push site
		//	(R4's static items carry a null pObject too), val_pObject for every
		//	dynamic one.
		IRenderable* robj;
		BOOL dynamic = FALSE;
		float distSQ = 0.f;
		//	val_fCustomFOV at push time (R4's item.fov), 0 for every static
		//	push site. The drain re-applies it through CCustomFOVInitializer
		//	per entry, like R4's render_graph_sorted.
		float fov = 0.f;
	};
	//	Water surfaces held back for the forward pass into rt_Color. Collected
	//	during the flat walk because drawing them into the G-buffer writes the
	//	distortion offset into position data, which the composite reads as a
	//	dark artifact. The forward pass draws them alpha-blended into rt_Color
	//	with depth test on and write off, like R4's combine-side water pass.
	//	distSQ is R4's own water sort key, captured at push time here for the
	//	same reason DistortEntry/WmarkEntry capture theirs: the SSR water pass
	//	needs R4's exact ascending order and this walk has already computed
	//	the value. Unused by render_scene_water's own unsorted drain.
	struct WaterEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		float distSQ = 0.f;
	};
	//	Forward-blended geometry held back from the G-buffer. Unlike water and
	//	distortion, these draw AFTER the composite, into the LDR image the
	//	composite just wrote (the swapchain; phase_forward_begin binds it), so
	//	the tonemap cannot touch them. Dynamics carry their world transform;
	//	HUD entries additionally need the HUD projection re-applied at draw
	//	time, the same convention render_scene_distort uses.
	struct ForwardEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		BOOL hud;
		//	i_mask[fl_cam] at push time - TRUE only for eSA_CamAttached script
		//	attachments, which CActor::RenderCamAttached brackets with
		//	set_CamAttached(TRUE)/(FALSE) while its own set_HUD(TRUE) is still
		//	held for the whole call, so hud is TRUE for these entries too.
		//	render_scene_forward treats cam as a THIRD bucket rather than
		//	folding it into the hud pass, drawn after hud under
		//	CHudInitializer(2) - R4's own slot for the same entries.
		BOOL cam;
		//	See DistortEntry::robj.
		IRenderable* robj;
		//	The ssa add_Dynamic/render_scene_flat already computed for this
		//	visual, carried forward so the forward drain's demand touch
		//	reflects genuine projected size instead of an assumed full-screen
		//	one. Every push site, static and dynamic alike, MUST set this from
		//	its own already-computed `ssa` local; none may default it to a
		//	fabricated value.
		float ssa;
		//	val_busTag and val_fCustomFOV at push time, for the shader bus object mask's
		//	redraw of this entry (r5_bus_mask.h). Every push site sets them; the static
		//	walk's have no object and pass 0.
		u32 bus_tag;
		float fov;
	};
	//	Self-illuminated elements (lamps, screens, anomaly glows), held back
	//	for the accumulator pass: the walk collects the E[4] element of every
	//	visual whose selected element is flagged emissive, and
	//	render_scene_emissive adds their colour into rt_Accumulator on top of
	//	the dynamic lights, mirroring R4's DEFER_SELF_ILLUM block. The
	//	accumulator is consumed by the composite in the same frame.
	//	HUD entries carry the flag for the same reason DistortEntry does: they
	//	need the HUD projection re-applied at draw time, which is what R4's
	//	own emissive drain does for its HUD-sorted bucket.
	struct EmissiveEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		BOOL hud;
		//	i_mask[fl_cam] at push time. R4's cam-attached emissive bucket is
		//	FILLED but never DRAWN: its emissive drain covers only static,
		//	dynamic and HUD-sorted emissive. render_scene_emissive matches
		//	that shape - the entry still lands in this single vector (there is
		//	no separate storage to route it into, and it still counts toward
		//	m_emissive_collected) but is EXCLUDED from every hud_pass draw, so
		//	it is never rendered. Filled without a consumer, exactly as in R4,
		//	not a working feature R4 itself lacks.
		BOOL cam;
		//	See DistortEntry::robj.
		IRenderable* robj;
		//	See ForwardEntry::ssa - identical contract, same push sites.
		float ssa;
		//	See DistortEntry::fov - the same R4 item.fov, 0 for static pushes.
		float fov = 0.f;
	};
	xr_vector<EmissiveEntry> m_emissive;
	//	Emissive draw counts, recorded by render_scene_emissive and printed by
	//	the scene report. Drawn of collected: a collected-but-not-drawn
	//	difference is the accumulator-less failure mode, and the emissive
	//	colour feeds the exposure meter, so the pair separates a brightness
	//	change caused by emissive from one caused by the exposure loop.
	u32 m_emissive_drawn = 0;
	u32 m_emissive_collected = 0;
	xr_vector<WaterEntry> m_water;
	xr_vector<DistortEntry> m_distort;
	xr_vector<ForwardEntry> m_forward;
	//	3DSS (3D Shader Scopes) queues. R4 switches on SH->flags.iScopeLense
	//	(1=back, 2=zwrite, 3=reticle) right after selecting the dynamic
	//	element and BEFORE distortion/emissive/wallmark/priority/strict-B2F
	//	routing, and every nonzero case returns immediately: a lens element
	//	never reaches R4's HUD/cam-attached containers the ordinary way, and
	//	must never reach m_forward here either. R5 has no shared dsgraph to
	//	route through, so these three stand in for R4's
	//	mapHUD/mapScopeHUD/mapScopeHUDSorted. `key` is EPS for the back lens
	//	(R4 front-pins it) or distSQ for the other two, ascending and
	//	strict-descending back-to-front respectively.
	//	No hud/cam flags: every 3DSS lens shader lives on a weapon scope mesh,
	//	reached almost always through add_Dynamic's own switch (gated on
	//	m_in_hud there). render_scene_flat's static walk carries the identical
	//	switch, ungated on m_in_hud since the static walk has no such concept,
	//	as a defensive counterpart R4 itself does not implement.
	//
	//	R4's mapHUD is ALSO where ordinary (non-strict-B2F, non-wallmark,
	//	non-cam) HUD geometry lands - the same container, same EPS-vs-distSQ
	//	ascending sort, same single sorted drain that type 1 uses. `is_lens`
	//	below is that discriminator: add_Dynamic's plain-HUD `else` arm
	//	collects into m_scope_back with is_lens=false instead of drawing
	//	immediately, so it sorts and drains alongside type 1 rather than
	//	always landing before it. EPS is orders of magnitude below any real
	//	distSQ, so a type-1 entry still sorts first in that shared drain,
	//	matching R4's own order.
	struct ScopeLenseEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		IRenderable* robj;
		float key;
		//	R4's item.ssa, threaded unchanged into its HUD/scope containers
		//	and read back at drain time as calcLOD(item.ssa, V->vis.sphere.R).
		//	Populated at routing time from the SAME already-computed SSA the
		//	surrounding walk uses - never recomputed here.
		float ssa;
		//	m_scope_back only: TRUE for a type-1 lens entry (the single-pass
		//	draw_scope shape, key=EPS), FALSE for an ordinary HUD entry
		//	deferred from add_Dynamic's plain `else` arm (the pass-loop shape,
		//	key=distSQ) - see render_scope_hud(). Ignored by
		//	m_scope_zwrite/m_scope_reticle, which never mix entry shapes.
		bool is_lens;
		//	val_fCustomFOV at push time (R4's item.fov on mapHUD/mapScopeHUD/
		//	mapScopeHUDSorted); 0 for the static walk's entries.
		float fov = 0.f;
	};
	//	Type 1 - back lens, AND ordinary HUD geometry deferred from
	//	add_Dynamic's plain `else` arm: R4's mapHUD is the SAME shared
	//	container for both (see ScopeLenseEntry above and render_scope_hud()
	//	for how the two are reconciled into one sort and drain).
	xr_vector<ScopeLenseEntry> m_scope_back;
	//	Type 2 - zwrite lens. R4's mapScopeHUD: drained under HUD projection
	//	with G-buffer colour slot 3 redirected to rt_ssfx_temp, gated on
	//	scope_3D_fake_enabled.
	xr_vector<ScopeLenseEntry> m_scope_zwrite;
	//	Type 3 - reticle. R4's mapScopeHUDSorted, drained strict back-to-front
	//	by phase_3DSSReticle, between motion blur and the blur-pyramid
	//	rebuild.
	xr_vector<ScopeLenseEntry> m_scope_reticle;
	//	o.ssfx_core only. R4's HUDMask: the ordinary opaque HUD geometry
	//	add_Dynamic's final arm draws into the G-buffer (not cam-attached, not
	//	a custom-FOV attachment, not a lens), collected a second time so the
	//	post-TAA full-resolution HUD pass (CRenderTarget::phase_ssfx_hudfull)
	//	can redraw it without jitter into rt_ssfx_taa + rt_tempzb. Ascending
	//	key = distSQ, as R4's mapDSGraphItems sort; cleared by render_hudfull and
	//	again with the other walk lists.
	xr_vector<ScopeLenseEntry> m_hud_mask;
	//	o.ssfx_core only. R4's RGraph.afterUpscaling: dynamic visuals whose
	//	selected element carries afterupscaling(true) (reflex reticles, PDA
	//	overlay). They are not drawn by the G-buffer or forward passes;
	//	CRenderTarget::phase_ssfx_afterupscaling draws them after TAA, without
	//	jitter, into the scene with the HUD depth. key is EPS (R4 sorts them by it).
	xr_vector<ScopeLenseEntry> m_after_upscaling;
	//	Water draws skipped in the forward pass while ps_r_vkwater_skip is
	//	set. Counted separately from every disposition so the scene report's
	//	accounting stays closing; reported on the forward line.
	u32 m_forward_water_skipped = 0;
	//	Particles whose selected element is a single-output forward shader,
	//	collected by the G-buffer-section particle pass and drawn by
	//	render_scene_particles in the forward section. The G-buffer-class
	//	particles (multi-output deffer shaders) are drawn immediately where
	//	they are classified, inside the G-buffer scope - which is R4's routing
	//	too, keyed here on the shader's actual output count rather than on
	//	bucket arithmetic. Cleared with the other walk lists, so a frame that
	//	never reaches the forward pass cannot carry pointers into freed
	//	visuals.
	//
	//	Per item, not per object: a particle group owns no shader, its items
	//	do, and a group can mix SET with forward blend modes - each item must
	//	land in the scope its own element fits.
	struct ParticleForwardEntry
	{
		ISpatialShared ref;     // keeps the renderable alive until the drain
		dxRender_Visual* visual = nullptr;   // the item to draw
		Fmatrix xform;                       // the transform it draws with
	};
	xr_vector<ParticleForwardEntry> m_particles_forward;
	//	Wallmark-flagged geometry: materials whose SELECTED element carries
	//	bWmark, the decal-like surfaces R4 defers past the base pass into
	//	their own priority phase. R4 routes both static (identity transform)
	//	and non-HUD dynamic wallmark-shader visuals here, and its control flow
	//	never reaches the wallmark gate for HUD/cam-attached geometry at all
	//	(the HUD branch returns first), so unlike Distort/Emissive this stash
	//	carries no hud flag - there is no HUD case to carry.
	//	R4 keeps static and dynamic wallmarks in separate pools and drains
	//	statics whole, THEN dynamics whole, each independently ascending by
	//	distSQ, rather than merging both into one sort: a static wallmark
	//	always draws before every dynamic one regardless of relative distance.
	//	`dynamic` is that partition key so this single stash reproduces the
	//	two-phase drain; distSQ is captured at insert time, R4's own sort key
	//	for this bucket.
	//	Default member initializers, not bare fields like the sibling stashes:
	//	xform defaults to identity (R4's own static-Wmark transform), dynamic
	//	to FALSE and distSQ to 0.f, so a 2-field aggregate push site stays
	//	correct for xform/dynamic and merely front-of-queue for distSQ -
	//	never wrong, never uninitialized.
	//	The physics wallmarks engine (m_wallmarks_engine) is R4's SEPARATE
	//	bullet-hole/blood-decal system, drawn in the same phase_wallmarks call
	//	right after this list - not this stash.
	struct WmarkEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform = Fidentity;
		BOOL dynamic = FALSE;
		float distSQ = 0.f;
	};
	xr_vector<WmarkEntry> m_wmarks;
	//	MT_LOD billboard substitutes, R4's mapLOD. R4 sorts LOD parents by
	//	screen-space area and draws camera-facing impostors inside the scene
	//	phase with E[SE_R1_LMODELS] - the LMODELS element, NOT NORMAL_LQ,
	//	which is R1's blended path. Entries keep the element resolved at walk
	//	time so a missing-element fault is visible there, and the ssa rides
	//	along for the sort and the crossfade alpha.
	struct LODEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		float ssa;
	};
	xr_vector<LODEntry> m_lods;

	//	The other half of R4's MT_LOD selection: a child only enters the graph
	//	when its parent's `ssa > r_ssaLOD_B`. R5's static walk sees LOD
	//	children as ordinary top-level Visuals[] entries carrying no link back
	//	to the parent whose ssa is supposed to gate them, so this index
	//	supplies one - slot `i` holds the FLOD parent that owns Visuals[i], or
	//	null for everything else. Built once per level (m_lod_owner_level
	//	tracks g_pGameLevel, a fresh object on every load including a
	//	same-level reload, which is what keeps a stale FLOD* from surviving
	//	level_Unload's delete of the previous level's visuals) rather than
	//	every frame.
	xr_vector<FLOD*> m_lod_owner;
	void* m_lod_owner_level = nullptr;
	//	A nested MT_LOD's OWN link to ITS enclosing LOD, keyed by the nested
	//	LOD's own FLOD*, built alongside m_lod_owner above exactly when a
	//	nested LOD is assigned an owner. R4's add_Static recursion only
	//	reaches a grandchild when EVERY enclosing LOD in the chain
	//	independently passed its OWN ssa>r_ssaLOD_B test - conjunctive across
	//	the whole ancestor chain, not just the immediate parent. The
	//	render-time gate walks owner -> parent_of[owner] -> ... until null,
	//	testing each link's own ssa, so a grandchild whose immediate owner
	//	passes but whose outer ancestor does not still loses its full-detail
	//	draw - the same double-draw ghosting m_lod_owner prevents, one level
	//	deeper. Empty for the common non-nested case: one map lookup, miss,
	//	chain ends at length 1.
	xr_unordered_map<FLOD*, FLOD*> m_lod_parent_of;

	//	Per-Visuals[]-index OWNING sector, built once per level in the SAME
	//	rebuild block as m_lod_owner above, sharing its g_pGameLevel and
	//	size-mismatch invalidation and its index_of map - a second stamp
	//	nothing writes would only misdescribe the two tables as independently
	//	invalidated.
	//	Purely structural: "which sector's root subtree reaches this
	//	Visuals[] entry". The recursive walk over each CSector_R5::root that
	//	fills it mirrors shared add_Static/add_leaf_Static's
	//	MT_HIERRARHY/MT_LOD switch structurally, with the frustum/HOM test
	//	left out - that test runs per frame, per leaf, against
	//	m_camera_sector_frustums below, inside render_scene_flat's walk.
	xr_vector<CSector_R5*> m_sector_owner;

	//	Precomputed subset of Visuals[] indices that pass render_scene_smap's
	//	sun-cascade static gate (!V || MT_HIERRARHY==V->Type ||
	//	MT_LOD==V->Type || !V->shader || V->flags.test(eNoShadow)). That gate
	//	is a property of the VISUAL, not of the frame or the cascade, so
	//	retesting it once per static per cascade every frame is pure waste for
	//	an answer that cannot change without a level reload.
	//	Built ONCE per level in the SAME rebuild block as m_lod_owner and
	//	m_sector_owner above (identical g_pGameLevel/size-mismatch gate), so
	//	it can never go stale independently of those two: Visuals[] has
	//	exactly three mutation sites - LoadVisuals' push_back and
	//	level_Unload's two clears - and every one of them already invalidates
	//	this same gate. The sun loop iterates THIS list instead of raw
	//	Visuals[] and must not re-run the gate at all.
	//	m_sun_castable_excluded is (Visuals.size() - m_sun_castable.size()) as
	//	of the last rebuild, so the work that no longer happens stays visible
	//	in the census instead of only showing up as a drop in `tested`.
	xr_vector<u32> m_sun_castable;
	u32 m_sun_castable_excluded = 0;

	//	3A-3 hierarchical static walk tables, rebuilt in the SAME per-level
	//	block as m_lod_owner/m_sector_owner/m_sun_castable (identical
	//	g_pGameLevel/size gate) and read-only for the rest of the level, so
	//	concurrent shadow-cull workers share them without synchronisation.
	//	CSR child lists indexed by Visuals[] index: visual `vi`'s children (as
	//	Visuals[] indices, null/foreign children dropped) are
	//	m_walk_children[m_walk_child_begin[vi] .. m_walk_child_begin[vi+1]).
	//	Built from get_children() for every visual; the walks only FOLLOW them
	//	for MT_HIERRARHY/MT_LOD, the same switch R4's add_Static has.
	//	m_walk_sector_root[sector id] is the Visuals[] index of that sector's
	//	root visual, or R5_NO_VISUAL. Sized Visuals.size()+1 / m_sectors.size()
	//	when valid and stamped with the live IGame_Level (m_lod_owner_level,
	//	nulled by level_Unload, so a same-size reload cannot reuse them); any
	//	other state means "not built yet" and the walks fall back to the legacy
	//	flat path. Defined in r5.cpp (needs g_pGameLevel).
	xr_vector<u32> m_walk_child_begin;
	xr_vector<u32> m_walk_children;
	xr_vector<u32> m_walk_sector_root;
	bool walk_tables_ready() const;
	//	Camera walk scratch (render thread only) and the serial gather's
	//	scratch (gather_sector_casters called without a worker context).
	R5_WalkScratch m_camera_walk_scratch;
	xr_vector<u32> m_camera_walk_vis;
	xr_vector<u32> m_camera_walk_vis_legacy;
	R5_SectorFrustums m_gather_frustums;
	R5_WalkScratch m_gather_scratch;

	//	This frame's reached-sector -> accumulated-clipped-portal-frustum-list
	//	map, R4's dsgraph-manager m_sector_frustums made explicit rather than
	//	reintroducing that class. Filled ONCE per frame by render_scene_flat's
	//	TraverseSectors call, with R4's main-camera-walk option bits, the same
	//	way R4's single camera traverse feeds BOTH its static and dynamic
	//	captures - render_scene_dynamic/particles read this same map instead
	//	of re-traversing.
	R5_SectorFrustums m_camera_sector_frustums;

	//	Per-item HOM cache for render_scene_dynamic and
	//	render_scene_particles_gbuffer. Their HOM.visible(Fsphere&) call is
	//	R4-faithful in CHOICE of overload - R4 genuinely re-probes every
	//	dynamic/particle candidate every frame against the raw spatial sphere,
	//	never a cached vis_data - but that probe is not free (8 corner
	//	transforms plus a raster rect test), and nothing here throttles how
	//	many transient particle systems can be alive at once: one rain or
	//	water-splash burst can push thousands of particle spatials through
	//	q_frustum in a single frame. R4's static geometry gets
	//	CHOM::visible(vis_data&)'s frame-delay cache for free because
	//	dxRender_Visual::vis is a stable per-visual slot; dynamic and particle
	//	spatials have no such slot, since their sphere moves.
	//
	//	This map gives each one an equivalent hom_frame/hom_tested pair keyed
	//	by its own ISpatial* identity, and hom_dynamic_visible() applies
	//	CHOM::visible(vis_data&)'s exact delay formula: visible -> skip
	//	re-test for Random.randI(10,25) frames, hidden -> re-test next frame.
	//	That is a deliberate departure from strict per-item fidelity in
	//	exchange for R4's own cost shape - bounded (<=25 frames, ~0.4s at
	//	60fps) visibility staleness on fast-moving objects, in exchange for
	//	collapsing the common case (a visible splash system in frame for its
	//	multi-second lifetime) from "probed every frame" to "probed roughly
	//	one frame in fifteen".
	//
	//	Admission SEMANTICS are unchanged: an entry starts at hom_frame=0 and
	//	Device.dwFrame < 0 is never true, so a never-seen pointer is always
	//	tested on first lookup, and a pointer reused by an unrelated spatial
	//	at a coincidentally identical address inherits at worst one stale
	//	verdict for the remainder of the old delay window - the same class of
	//	imprecision CHOM already accepts for static geometry. No level-unload
	//	clear is needed for that same reason, and the size cap in
	//	hom_dynamic_visible() bounds memory regardless.
	xr_map<ISpatial*, std::pair<u32, u32>> m_hom_dyn_cache;

	//	hom_dynamic_visible: cached counterpart of HOM.visible(Fsphere&) for
	//	render_scene_dynamic/render_scene_particles_gbuffer; see
	//	m_hom_dyn_cache's comment above for the algorithm and rationale.
	//	`tests`/`rasters` are the caller's per-frame census counters - `tests`
	//	counts every call, `rasters` only the calls that actually reach
	//	CHOM::visible instead of returning the cached verdict, so a caller can
	//	print rasters << tests as the cache's own proof of effect.
	bool hom_dynamic_visible(ISpatial* key, Fsphere& sphere, u32& tests, u32& rasters);

	//	This frame's collected fading-portal list - R4's dsgraph-manager
	//	f_portals (a critical-section-guarded member) made an explicit CRender
	//	member instead. No lock is needed here because the fill is
	//	single-threaded: render_scene_flat's one TraverseSectors call passes
	//	&m_faded_portals as out_faded and fills it synchronously, unlike R4's
	//	set_object entry points, which can call fade_portal from several
	//	threads. Drained and cleared every frame by fade_portals_render(), so
	//	no pointer here outlives the frame that filled it - the same lifetime
	//	discipline as m_camera_sector_frustums above.
	xr_vector<FadedPortal> m_faded_portals;

	//	R4's equivalent shader/geometry pair is created unconditionally when
	//	its dsgraph manager initializes, because its shader system is already
	//	live by then. These are lazily created instead, matching every other
	//	ad-hoc R5 shader/geometry pair: fade_portals_render() creates both the
	//	first time m_faded_portals is non-empty.
	ref_shader m_fade_shader;
	ref_geom m_fade_geom;

	//	Base-pass draw list. render_scene_flat's walk collects into this instead
	//	of drawing at visit time, then sorts it and draws the sorted runs - see
	//	the draw phase at the end of that function for why that is R4's own
	//	design and why it is legal here.
	//
	//	Member, not a local: cleared per frame so the capacity survives, which
	//	is the whole point - a per-frame xr_vector of ~10k entries on the hot
	//	path would trade the state saving straight back for allocator time.
	//	Drained inside render_scene_flat, so no pointer here outlives the frame
	//	that filled it.
	struct FlatDraw
	{
		ShaderElement* e;
		dxRender_Visual* v;
		//	The resolved e->passes[pass]. This, not (e, pass), is the sort key
		//	and the run boundary: CBackend::set_Element reads nothing but this
		//	object, and CResourceManager::_CreatePass dedupes identical passes
		//	into one SPass, so two different elements sharing a pass bind
		//	identical state and belong to the same run. Resolved once at
		//	collect time - the walk already dereferences it to skip null
		//	passes, and the sort comparator would otherwise chase two pointers
		//	per comparison.
		SPass* p;
		u16 pass;
		//	TRUE on the visual's LOWEST non-null pass, so exactly one entry per
		//	visual carries the per-VISUAL accounting (drawn / by_type / starved).
		//	The scene report's residual check sums dispositions per visual and
		//	must still close after the sort scatters a visual's passes across
		//	the array.
		bool first;
		//	R4's per-item screen-space area, captured at collect time from the
		//	same distSQ the SSA-discard test already computed. The draw phase
		//	turns this into calcLOD(ssa, R) and feeds it to CRender::set_LOD +
		//	Visual::Render, exactly as R4 does per item.
		float ssa;
		//	Sort-only keys, both computed ONCE at collect time (never in the
		//	comparator) from fields the walk already has in hand. They are
		//	pure functions of p (pipe_key) and of the visual's camera
		//	distance (depth_q), so adding them to the comparator ahead of /
		//	behind p cannot split a p-run.
		//	pipe_key: high 32 = hash of (p->vs, p->ps), low 32 = hash of
		//	p->state. A hash, not an ordering of the pointers: it only has
		//	to be equal for equal inputs. A collision merely interleaves two
		//	groups' runs at worst; it can never break the strict weak order
		//	because p still follows it in the comparison.
		u64 pipe_key;
		//	Camera distance in 0.5 m bands, clamped to [0, 65535]; NaN/inf
		//	land in the last band. Front-to-back among draws of ONE pass.
		u16 depth_q;
		//	Cluster keys, also pure functions of p (p->constants / p->T),
		//	copied here at collect time so the comparator reads them from the
		//	entry instead of chasing p twice per comparison. Raw pointers,
		//	compared by address only, never dereferenced after collect. They
		//	sit between pipe_key and p in the sort so distinct SPasses that
		//	share a constant table or a texture list land adjacent and
		//	set_Constants / set_Textures early-out between them.
		const void* ctable_key;
		const void* tex_key;
	};
	xr_vector<FlatDraw> m_flat_draws;

	//	The impostor pass: sort by ssa, batch-fill the dynamic VB with the two
	//	best-facing of each FLOD's eight prebuilt facets (crossfade factor in
	//	sun_af.w, SSA-band alpha in sun_af.z), draw grouped by element. Runs
	//	in the scene phase at R4's slot: after the HUD walk, before
	//	Details->Render().
	void render_scene_lods();
	//	TRUE while the HUD block in Render() draws, so add_Dynamic can tag the
	//	entries needing the HUD projection.
	BOOL m_in_hud = FALSE;
	//	TRUE while add_Dynamic meets an object the game does not draw, which goes to the shader bus
	//	object mask alone (R4's bus_mask_only): such an object takes no wallmarks. Raised by the
	//	hidden-object gather of the mask (r5_bus_mask.h); never raised before that lands.
	BOOL m_bus_mask_only = FALSE;
	//	TRUE only while render_scene_particles drains m_particles_forward
	//	through add_Dynamic: the distort/emissive stashes are already drained by
	//	then, so their push arms are suppressed (see the drain site).
	BOOL m_particles_draining = FALSE;
	//	Whether anything distortive drew this frame. The combine multiplies its
	//	offset by zero when nothing did, which is what makes skipping the
	//	rt_Distort clear safe.
	bool m_distort_active = false;
	u32 m_distort_count = 0;
	u32 m_forward_count = 0;
	//	Latched once per frame in CRender::Render(), right where ViewBase is
	//	built off Device.mFullTransform - the same transform
	//	CCameraManager::ApplyDevice rewrites on an SVP frame before Render()
	//	runs. CRenderDeviceRenderR5::End() reads this through RImplementation
	//	to decide the present-suppression diagnostic; it is a straight
	//	passthrough of Device.m_SecondViewport.IsSVPFrame(), never an
	//	independent decision, so it can never be true on a config that never
	//	arms SetSVPActive.
	bool m_svp_frame = false;
	//	R4's own first-frame-after-reset flag. CRender::reset_end() sets it
	//	TRUE after every vid_restart (resolution change, target recreation),
	//	and the NEXT CRender::Render() call consumes it: it resets every
	//	light's m_static_caster_frames (R5's m_moving_frames slot) and returns
	//	before HOM or any scene work runs. The reason is data freshness, not
	//	device-object lifetime - a vid_restart runs outside CRender::Render(),
	//	so the resolution and camera state the very next Render() call would
	//	read is not guaranteed settled yet.
	bool m_bFirstFrameAfterReset = false;

	//	Previous-frame state the SSFX temporal/screen-space stack reprojects
	//	against, kept as the raw VIEW / PROJECT / full VIEW*PROJECT and camera
	//	position OF LAST FRAME.
	//
	//	R4 stores an already-composed reprojection matrix instead:
	//	Matrix_previous = (previous frame's full view*project) composed with
	//	(this frame's inverse view), i.e. this-frame VIEW-SPACE position ->
	//	world -> last frame's CLIP space, with Matrix_current being this
	//	frame's PROJECT alone. That compose step needs THIS frame's invView,
	//	which only exists at the consumer's own call time, so it is left to
	//	the consumer here: R4's Matrix_previous is reconstructable as
	//	m_prev_project.mul(m_prev_view, <that consumer's current invView>).
	//
	//	Consumers use the pair exactly as R4's do: transform this frame's
	//	view-space position by the previous matrix to find where it was last
	//	frame, by the current one to get this frame's clip position, and diff
	//	the two. This is the BASE/STATIC-pass arm only. Vanilla's G-buffer PS
	//	writes no per-pixel static velocity target; rain's forward pass writes
	//	velocity/mask into its own motion-vector slot separately, and the
	//	dynamic/skinned arm is a different, shader-side mechanism - see
	//	rt_MotionVectors for those contracts.
	//
	//	Distinct from, not a duplicate of, the engine's own
	//	Device.mView_prev/mProject_prev/mFullTransform_prev and the
	//	RCache.xforms.m_v_prev/m_p_prev cache they feed through
	//	SetCacheXform_prev: that mechanism is engine-level and carries no
	//	SVP-frame guard, which is precisely what this capture must have.
	//
	//	Captured at the END of CRender::Render() (CaptureFrameHistory) from
	//	THIS frame's Device.mView/mProject/mFullTransform/vCameraPosition,
	//	after every pass this renderer draws, so next frame's "previous" is
	//	what this frame actually used, one frame lagged. MUST be skipped on an
	//	SVP frame (m_svp_frame, latched above) and whenever the scene block
	//	did not run (menu_only, or !b_loaded/!Target/!Target->Valid()): R4
	//	guards its own capture with the identical SVP test, and a frame that
	//	drew no scene has nothing valid to remember as "previous".
	Fmatrix m_prev_view, m_prev_project, m_prev_full;
	//	R4's Position_previous - CAMERA position, not object position -
	//	captured at the same site and frame as the matrices above. R4's
	//	consumers are the "cam_pos" shader constant and the blur/ssao passes'
	//	identical set_c calls.
	Fvector3 m_prev_cam_pos;
	//	False until CaptureFrameHistory() has run at least once with a real
	//	scene frame behind it - guards frame one and the frame right after a
	//	level load/unload or vid_restart. Reset at all three of those sites -
	//	reset_begin() (vid_restart) plus CRender::level_Load and
	//	CRender::level_Unload. A missed loader reset shows up as a one-frame
	//	stale cross-level reprojection artifact.
	bool m_history_valid = false;
	//	Set TRUE by CRenderTarget::phase_ssfx_taa when it has already
	//	refreshed rt_prev_color itself this frame from the PRE-sharpen
	//	resolve, which is R4's own position for that copy. Reset FALSE once
	//	per frame right before the phase_ssfx_taa call site so
	//	CaptureFrameHistory, running later the SAME frame, can tell whether
	//	TAA already did the job and must not stomp rt_prev_color again with
	//	this frame's now-SHARPENED composite source.
	bool m_taa_history_fresh = false;

#ifndef R5_SMAP_CASCADES
#define R5_SMAP_CASCADES 3
#endif
//	R4's SMAP_adapt_max literal (light.cpp), the ceiling r5_compute_smap_size
//	(r5.cpp) clamps a spot/point light's adaptive shadow-map bucket to.
//	Exposed here, not just local to r5_compute_smap_size, so
//	phase_accumulate's SE_L_FULLSIZE-vs-SE_L_NORMAL pick (r5_rendertarget.cpp)
//	reads the SAME ceiling rather than a second, driftable copy of the
//	literal.
//
//	That pick is NOT R4's test, and the difference is deliberate but real.
//	R4's bFullSize compares the light's adapted size against o.smapsize - the
//	configured shadow-atlas edge, 2048 unless the operator forces one of the
//	other buckets - so a light capped at this 1536 ceiling is NOT full-size on
//	a stock install and R4 lands on SE_L_NORMAL; only the 1536 atlas makes
//	SE_L_FULLSIZE reachable there. R5 has no shared atlas to compare against
//	and tests the bound per-light target's own edge against this ceiling
//	instead, so a light sitting in the top bucket DOES take SE_L_FULLSIZE.
//
//	A HUD light reaches that difference by a route of its own:
//	r5_compute_smap_size declines to adapt it (R4's optimize_smap_size
//	declines too), so its slot keeps whatever it already held - and a slot
//	that was never computed resolves to this ceiling, which is the state a
//	light that has been HUD-mode since creation stays in. Such a light takes
//	the FULLSIZE element on R5 and the NORMAL one on R4. A light that adapted
//	before its owner flipped the flag keeps its last bucket instead and may
//	land either side. Left as-is on purpose - aligning the test means adopting
//	R4's atlas-relative comparison, and R5 has no atlas to compare to.
#ifndef R5_SMAP_ADAPT_MAX
#define R5_SMAP_ADAPT_MAX 1536u
#endif
	//	Sun shadow, THREE cascades near to far. The count and the extents are
	//	R4's: its cascade init sets three cascades and takes each size from
	//	ps_ssfx_shadow_cascades, default {20, 40, 160}. That cvar lives in the
	//	shared console code R5 also compiles, so it is read live rather than
	//	copied and both renderers follow a change to it. HALF-extents are
	//	cached here because the box is built as radius*2 while R4's `size` is
	//	the full extent.
	Fmatrix m_sun_xform[R5_SMAP_CASCADES];
	//	The RECEIVER-side remap R4 applies ONLY to the compare/accumulate
	//	matrix, never to the one that rasterizes the shadow map: the texel
	//	adjust Z row/translation plus tsm bias, re-derived in
	//	build_sun_xform. m_sun_xform[c] above must stay the RAW render/cull
	//	matrix - it rasterizes rt_smap, and R4 never compares with the raw
	//	one.
	Fmatrix m_sun_compare_xform[R5_SMAP_CASCADES];
	CFrustum m_sun_frustum[R5_SMAP_CASCADES];
	float m_smap_radius[R5_SMAP_CASCADES] = {10.f, 20.f, 80.f};
	//	Ortho far = dist + full extent, R4's own near/far rather than a
	//	shared pullback - see build_sun_xform's banner.
	float m_smap_far[R5_SMAP_CASCADES] = {0.f, 0.f, 0.f};
	//	R4's per-cascade `cascade.rays`: the view-frustum-corner rays the
	//	fixed convex volume chains from one cascade to the next, so cascade
	//	N+1's cuboid picks up exactly where cascade N's left off. Cascade 0
	//	always reseeds its rays fresh from the camera frustum
	//	(build_sun_xform's `reset_chain`); cascades 1/2 read what the previous
	//	cascade wrote THIS SAME FRAME, which holds because the cascade walk is
	//	strictly 0,1,2 in order, as R4's is. Kept as a CRender member for the
	//	same reason R4 keeps it on its cascade object, and reset on level
	//	unload for the same reason m_smap_center_prev is.
	//
	//	R4 also forces reset_chain true on the FAR cascade whenever sunshafts
	//	need rendering, so a shaft march reads a fresh full-frustum fit rather
	//	than the chained remainder. build_sun_xform reproduces that: the far
	//	cascade takes cascade 0's fresh-reseed branch whenever the sunshaft
	//	mode is on and this frame's shaft intensity clears R4's floor. The
	//	predicate is recomputed every call rather than stored per cascade
	//	(R4's own shape), so no restore step is needed on a frame where it is
	//	false.
	xr_vector<sun::ray> m_sun_rays[R5_SMAP_CASCADES];
	//	build_sun_xform's per-cascade world-space anchor, sampled AFTER every
	//	step that can move it (R4's alignment shift AND the 4-pixel viewport
	//	snap) by reading back which world point the FINAL cull_xform's
	//	clip-space origin maps to, so the delta means "how far did the actual
	//	rendered box move" - the same question R4's snap exists to answer.
	//	Instrumentation only: nothing consumes it as an input, so it changes
	//	no rendered frame. A steady non-zero delta while the camera holds
	//	still means a re-fit crawl is still present; a delta that moves only
	//	with the camera, bounded to snap-residual scale under pure rotation,
	//	is the fit-stability condition.
	float m_smap_center_delta[R5_SMAP_CASCADES] = {};
	Fvector m_smap_center_prev[R5_SMAP_CASCADES];
	//	False until build_sun_xform has run at least once for that cascade
	//	this process - guards the first frame from reporting a bogus huge
	//	delta against default-constructed data. This array and
	//	m_smap_center_prev survive a level transition, so both MUST also be
	//	reset on level unload: otherwise the new level's first frame measures
	//	against the OLD level's stale centre.
	bool m_smap_center_prev_valid[R5_SMAP_CASCADES] = {};
	//	Per-cascade PUBLISHED mask: bit c set only after render_scene_smap's
	//	static, dynamic, translucent and detail stages have completed and at
	//	least one stage drew. Every stage uses the ring's primary/spill path;
	//	a genuine allocation failure terminates before this bit is published.
	//	An empty cascade remains clear, so consumers never sample a map with
	//	no admitted caster.
	u32 m_smap_active_mask = 0;
	//	The frame's one sun enable decision, set once in Render() from IsSun()
	//	and read by both consumers - the cascade walk (render_scene_smap) and
	//	the composite's sun term (phase_composite) - so neither can see the
	//	other's half of a stale decision.
	BOOL m_bSUN = FALSE;
	//	Dynamic draws that landed in the sun map this frame. Bumped inside
	//	add_Dynamic (the only place a dynamic visual is actually drawn), read
	//	by render_scene_smap's census line so the log proves the dynamic arm
	//	fired rather than only that it was called.
	u32 m_smap_dyn_draws = 0;
	//	Translucent/strict-B2F dynamic shadow casters, collected by add_Dynamic
	//	while m_smap_tsh_collect is armed, then sorted back to front and drawn
	//	into the depth map the walk that collected them owns - R4's
	//	bForward_Shadows draw, whichever light class raised it. The sun arms it
	//	around its own dynamic walk and drains it inline per cascade; spot and
	//	point arm it around theirs and drain it through drain_smap_tsh below.
	//	Always empty between walks - every drain clears it unconditionally - so
	//	one light can never inherit another's casters. Deliberately NOT
	//	m_forward: that list drains post-composite under the SCENE's matrices,
	//	not this capture's.
	struct SmapTshEntry
	{
		dxRender_Visual* v;
		ShaderElement* e;
		Fmatrix xform;
		//	Bounding-sphere-centre distance, squared - same measure
		//	render_scene_forward's own strict-B2F sort uses - so the drain
		//	can sort back to front exactly as R4's r_dsgraph_render_sorted
		//	does for this bucket.
		float distSQ;
		//	The object apply_object/apply_lmaterial need at draw time -
		//	captured here because the drain runs after set_Object() has
		//	already been reset by the caster walk that collected this entry.
		IRenderable* robj;
	};
	xr_vector<SmapTshEntry> m_smap_tsh;
	bool m_smap_tsh_collect = false;
	//	R4 bForward_Shadows, dynamic half: render_spot_smap/render_point_smap
	//	reset this FALSE before their own r5_render_smap_dynamic call and read
	//	it right after, to pick SE_L_TRANSLUENT over NORMAL/FULLSIZE at
	//	accumulation. add_Dynamic sets it TRUE, never clears it, for every
	//	caster it routes into the translucent bucket (bStrictB2F or forward-
	//	priority) - set independently of whether collection was armed, so the
	//	accumulation element pick cannot silently change with the arming. The
	//	sun sets it too and never reads it.
	bool m_smap_dyn_forward_seen = false;
	void build_sun_xform(u32 cascade);
	void render_scene_smap();
	//	3A-4 sun-cascade cull fan-out. sun_cull_begin (render thread, called
	//	from render_scene_flat once the per-level tables are current) runs
	//	build_sun_xform for ALL cascades serially (hazard 7: it chains
	//	m_sun_rays/m_smap_center_prev between cascades) and, when
	//	r__vk_mt_smap_cull is on, spawns one pure-CPU cull task per cascade on
	//	m_smap_tasks so the cull overlaps the camera walk. sun_cull_join (always
	//	safe, idempotent) waits for them; render_scene_smap calls it before
	//	anything else. sun_cascade_collect is the cull itself: traverse + walk +
	//	SSA/element/LOD resolve into `W`, no RCache/Vulkan call, no shared state
	//	written - the same function runs inline for r__vk_mt_smap_cull 0.
	void sun_prepare_xforms();
	void sun_cull_begin();
	void sun_cull_join();
	bool m_walk_verify_frame = false; // r__vk_walk_verify armed for this frame (set by render_scene_flat)
	void sun_cascade_collect(u32 cascade, R5CascadeWork& W) const;
	R5CascadeWork m_sun_work[R5_SMAP_CASCADES];
	xr_task_group m_smap_tasks;
	Fvector m_sun_cull_cop = {0.f, 0.f, 0.f};
	bool m_sun_xforms_ready = false; // build_sun_xform(0..2) ran for this frame
	bool m_sun_cull_pending = false; // tasks spawned, not yet joined
	bool m_sun_cull_collected = false; // m_sun_work[] holds this frame's collect
	//	3A-4 local-light static-caster prefetch. smap_static_prefetch (render
	//	thread, inside Render()'s hud_to_world bracket, ahead of
	//	phase_accumulate) builds a job for every unfrozen spot/point-face static
	//	walk the accumulate loop is likely to request and spawns the pure-CPU
	//	gather+cull on m_lightpf_tasks; render_smap_static_cached claims a
	//	matching job (same light/slot/seed/xform this frame) instead of walking
	//	inline, joining the group first. A job nothing claims is simply dropped.
	void smap_static_prefetch();
	void smap_static_join();
	R5LightWalkJob* smap_static_claim(CLight_R5* L, u32 slot, CSector_R5* seed, const Fvector& vBase,
	                                  const Fmatrix& xform, ESmapSplitKind kind);
	//	The cull half of render_smap_static for an unbounded-budget local-light
	//	walk, with no draw: shared by the worker jobs and the inline path.
	void smap_static_collect(const xr_vector<dxRender_Visual*>& casters, const CFrustum& F,
	                         bool apply_ssa_discard, R5LightWalkJob& J) const;
	xr_vector<R5LightWalkJob> m_lightpf_jobs;
	u32 m_lightpf_count = 0;
	xr_task_group m_lightpf_tasks;
	bool m_lightpf_pending = false;
	R5LightWalkJob m_inline_job;
	//	Dynamic half sun walk; it uses the ring's real primary/spill allocation
	//	path. Genuine allocation failure is checked by render_scene_smap before
	//	publishing the cascade's active bit.
	void render_smap_dynamic(u32 cascade, u32& considered);
	//	R4's translucent-shadow draw for a LOCAL light. Draws m_smap_tsh
	//	back to front into the currently bound depth target under the
	//	caller's matrices, folds its draws into `draws`, then clears the
	//	list. Local-light maps use the ring's real primary/spill capacity;
	//	genuine allocation failure is handled by the caller's overflow gate.
	//	R4's colour-write state change has no counterpart here: local-light
	//	smap scopes bind no colour attachment, and set_ColorWriteEnable()
	//	would latch an override into following accumulation draws.
	void drain_smap_tsh(u32& draws);
	//	Retained scratch for render_smap_dynamic's q_frustum result. The helper
	//	clears it on every return, so it is empty on entry/exit and only its
	//	underlying capacity survives the call boundary, avoiding a fresh query
	//	allocation every cascade.
	xr_vector<ISpatialShared> m_smap_dyn_casters;
	//	The render-scope-leak rebind (4x null RT + ZB + apply + 3x xform
	//	reset) every caster walk runs after a caster's renderable_Render
	//	unexpectedly switched the scope mid-walk. Callers keep their own
	//	throttled leak VkLog() call immediately before calling this - the
	//	wording legitimately differs per walk (cascade N / decor / general).
	void smap_leak_rebind(ID3DDepthStencilView* zb, const Fmatrix& xform);

	//	Rain shelter map: R4 borrows a sun-smap sub-rect and re-renders the
	//	sun afterwards; R5 gives rain its own small target so the sun map is
	//	never clobbered mid-frame, and is independent of it.
	Fmatrix m_rain_xform;
	BOOL m_rain_smap_active = FALSE;
	void render_rain_smap();

	//	Per-light spot shadow map: ONE physical target, reused serially.
	//	CRenderTarget::phase_accumulate already walks v_all_lights
	//	sequentially, so "render this light's depth, then accumulate this
	//	light, then move on" needs no atlas and no per-light pool at all, at
	//	the cost of one RT scope switch per shadowed light instead of one per
	//	whole batch - see CRender::render_spot_smap.
	//
	//	INVARIANT: every shadow-requesting spot renders fresh depth every
	//	frame it asks for one. No cap on concurrently-shadowed spots, no
	//	rotation, no persistent-slot tracking, no reuse of a prior frame's
	//	depth. This is R4 parity: R4's smap generation loop keeps opening new
	//	generations of its shared atlas until every shadow-requesting light is
	//	packed, never dropping one, and its render loop depth-renders every
	//	one of them in the SAME frame before accumulating it. Any scheme that
	//	reuses a stale map pairs a new beam position with an old shadow, and
	//	cannot represent a dynamic caster that entered a static light's cone
	//	since that map was rendered.
	//
	//	What makes the uncapped walk affordable is gather_sector_casters
	//	below: it bounds render_spot_smap's walk to the sector-scoped union
	//	TraverseSectors reaches - the same shape R4's own traverse gives it -
	//	instead of the flat Visuals[] array. It flattens the union of every
	//	sector TraverseSectors reaches from `seed` through
	//	`F`/`vBase`/`mFullXFORM` into `out`: every node, container AND leaf,
	//	reachable from each such sector's root visual, NOT pre-filtered or
	//	pre-culled. `out` is a smaller, sector-scoped stand-in for Visuals[]
	//	itself, fed to the SAME unchanged render_smap_static, which keeps
	//	doing its own per-entry type/shader/frustum/budget work.
	//	Returns false (leaving `out` empty) when `seed` is null: the caller's
	//	cue to fall back to the flat Visuals[] walk rather than draw zero
	//	casters, because a light outside the loaded sector graph still shadows
	//	on R4.
	//	`reach_target`/`out_reached` let a caller piggyback R4's
	//	is_sector_visible(pOutdoorSector) answer onto this SAME walk instead
	//	of paying a second traverse - the collector compares every sector it
	//	visits against `reach_target`. `*out_reached` stays false when `seed`
	//	is null, since the early return visits nothing.
	bool gather_sector_casters(CSector_R5* seed, const CFrustum& F, const Fvector& vBase,
	                            const Fmatrix& mFullXFORM, xr_vector<dxRender_Visual*>& out,
	                            SectorTraverseStats* stats = nullptr,
	                            CSector_R5* reach_target = nullptr, bool* out_reached = nullptr);
	//	The static-caster walk render_spot_smap and render_point_smap both
	//	need goes through this ONE shared entry point instead of each call
	//	site duplicating its own gather + render pair - see
	//	CLight_R5::m_static_caster_cache for the settle-window mechanism this
	//	ports, and this function's definition for the fresh-vs-frozen split.
	//	render_smap_static itself stays the shared cull/resolve/draw loop over
	//	a candidate list, and additionally feeds out_cache while walking
	//	fresh so the resolved draw list can be replayed without re-walking.
	//
	//	Fresh walks complete against the caller's local-light unbounded
	//	boundary, then advance the settle counter. Frozen replay skips the
	//	candidate walk and reuses the resolved cache list; the generic
	//	render_smap_static budget contract remains live for rain.
	//
	//	`apply_ssa_discard` ports R4's static-insert leaf gate - the hard
	//	SSA<r_ssaDISCARD reject plus the gradient/hash fade band every R4
	//	static-shadow capture applies - onto this shared walk, which
	//	otherwise would not apply it. All three caller kinds enable it:
	//	render_rain_smap passes it directly, and render_spot_smap /
	//	render_point_smap pass it through render_smap_static_cached. The
	//	signature default stays false only as a safe fallback for a caller
	//	that omits it explicitly; no current call site relies on that
	//	default.
	//	`kind` routes this walk's cull/resolve/draw ticks into the per-kind
	//	shadow-map split buckets; SMAP_SPLIT_COUNT (the default) means "do not
	//	attribute".
	//	`out_forward_seen`, when non-null, is set TRUE (never cleared) the
	//	moment a DRAWN caster's resolved element carries R4's own forward-
	//	shadow markers - (E->flags.iPriority/2)!=0 or E->flags.bStrictB2F,
	//	the exact two tests r_dsgraph_insert_static (r__dsgraph_build.cpp)
	//	uses to route a static leaf into R4's mapStaticPasses[1][0]/
	//	mapStaticSorted.Sorted, the two buckets whose non-emptiness is half
	//	of R4's own bForward_Shadows (lights_render.cpp). Pure observation of
	//	a caster this walk was already drawing - never gates or skips a
	//	draw, never widens or narrows the admitted set.
	bool render_smap_static(const xr_vector<dxRender_Visual*>& casters, const CFrustum& F, u64 budget,
	                         u32& considered, u32& draws, LPCSTR budget_pass,
	                         xr_vector<CachedStaticCasterDraw>* out_cache, bool apply_ssa_discard = false,
	                         u32* out_ssa_rejected = nullptr, ESmapSplitKind kind = SMAP_SPLIT_COUNT,
	                         bool* out_forward_seen = nullptr);
	//	Static-caster cache entry point, porting R4's m_moving_frames
	//	fresh-walk-then-freeze behaviour. `slot` is 0 for a spot light and
	//	0..5 for a point-light face. A fresh walk gathers and resolves the
	//	caster list into the slot; after 32 completed walks, frozen replay
	//	uses that resolved list without another sector traversal.
	//	`considered` is untouched by frozen replay, matching R4's absence of
	//	a candidate walk there. The local-light callers run uncapped, while
	//	the generic render_smap_static entry point remains budgeted for rain.
	//	`apply_ssa_discard`, `out_ssa_rejected`, `kind`, and
	//	`out_forward_seen` forward to the shared walk and replay observation.
	void render_smap_static_cached(CLight_R5* L, u32 slot, CSector_R5* seed, const CFrustum& F,
	                               const Fvector& vBase, const Fmatrix& mFullXFORM,
	                               u32& considered, u32& draws,
	                               bool apply_ssa_discard = false, u32* out_ssa_rejected = nullptr,
	                               ESmapSplitKind kind = SMAP_SPLIT_COUNT,
	                               bool* out_forward_seen = nullptr);
	void build_spot_xform(CLight_R5* L, Fmatrix& xform, CFrustum& frustum);
	//	Target->rt_spot_smap is a single physical target reused serially, not
	//	a tracked pool, so this signature carries no slot - see that member's
	//	own comment for the storage decision.
	//	out_any_casters lets the caller (phase_accumulate) re-derive R4's own
	//	admission rule instead of always treating a shadow walk as admitted -
	//	Local-light stages use the ring's real primary/spill capacity;
	//	a genuine allocation failure in this required map is unrecoverable
	//	and reaches the caller's Debug.do_exit overflow gate rather than
	//	publishing a partial shadow map.
	//	out_transluent mirrors R4's per-light X.S.transluent (lights_render.cpp
	//	bForward_Shadows): TRUE when this walk's admitted static OR dynamic
	//	casters included at least one R4 would have routed into its forward-
	//	priority or strict-sorted shadow buckets. Read-only classification of
	//	casters this walk already visited - see render_smap_static's own
	//	out_forward_seen comment and add_Dynamic's smap-drop branch (r5.cpp)
	//	for the two halves. Selects SE_L_TRANSLUENT at accumulation instead
	//	of SE_L_FULLSIZE/SE_L_NORMAL; never changes what this walk admits or
	//	draws.
	void render_spot_smap(CLight_R5* L, Fmatrix& out_xform, u32& considered, u32& draws,
	                       BOOL& out_any_casters, BOOL& out_transluent);

	//	One face of a point light's six-face shadow decomposition. R4's
	//	set_shadow(true) on a POINT allocates six child OMNIPART lights and
	//	builds each one's frustum through the SAME xform_calc a SPOT uses,
	//	with the OMNIPART tan_shift and a face-aligned direction/up instead
	//	of the light's own. R5 ports the semantics - six perspective frustums
	//	covering 4pi steradians - without the child-object class. face is
	//	0..5 in R4's cmDir order: +X,-X,+Y,-Y,+Z,-Z. out_center/out_radius is
	//	the light's own bounding sphere, derived here anyway and reported by
	//	the census paths; it must not be used for a whole-light camera cull
	//	(see render_point_smap).
	void build_point_xform(CLight_R5* L, u32 face, Fmatrix& xform, CFrustum& frustum,
	                       Fvector& out_center, float& out_radius);

	//	4A-3 (r__vk_point_face_cull): TRUE if face `face`'s whole lit wedge lies
	//	outside `cam`, so neither its shadow map nor its wedge accumulate draw
	//	can reach the image. `cam` is the CURRENT frame's Device.mFullTransform
	//	frustum, LRTB + far and no near plane, built by the caller. This is the
	//	per-face replacement for - not a revival of - the retired whole-light
	//	ViewBase sphere test (15affe51): that one tested a single sphere for all
	//	six faces against a once-per-frame ViewBase and so culled them together.
	//	Callers must exempt volumetric and HUD lights themselves. Definition and
	//	the containment argument: r5.cpp, after build_point_xform.
	bool point_face_camera_culled(const CLight_R5* L, u32 face, const CFrustum& cam) const;

	//	4B-HWOCC-2/-3 (r__vk_light_occq): per-light, per-face occlusion verdicts from
	//	async VkQueryPool queries. Mode 1 gates rendering on light_occq_visible;
	//	mode 2 only measures.
	//
	//	Pending table: m_occq_pending[slot][idx] describes query `idx` of frame
	//	slot `slot` (the same slot/index pair VK_HW::OccqBegin returns and
	//	vkHW.h's pool layout uses), so a harvest result i of slot s maps to
	//	m_occq_pending[s][i] with no search. An entry is {light, face, the
	//	light's generation at issue, the timeline epoch at issue}; `light` is
	//	nulled by ~CLight_R5 (occq_forget_light) so a freed or address-reused
	//	light is never dereferenced. m_occq_pending_used[s] is the high-water
	//	mark of entries written for slot s since it was last cleared, bounding
	//	every sweep.
	//
	//	All of it runs on the render thread: CRenderDeviceRenderR5::Begin()
	//	(harvest), CRenderTarget::phase_occq (issue) and ~CLight_R5 (sweep) are
	//	the only users, and the engine main loop drives Begin, Render and End.
	struct OccqPending
	{
		CLight_R5* light;
		u32 face;
		u32 light_gen;
		u64 epoch;
	};
	OccqPending m_occq_pending[R5_FRAMES_IN_FLIGHT][R5_OCCQ_PER_SLOT] = {};
	u32 m_occq_pending_used[R5_FRAMES_IN_FLIGHT] = {};
	//	-dxdebug flip probe. A live log showed every shadowed face turning
	//	Visible within a few frames of a static scene and camera, which no
	//	per-light state can explain, so the harvest reports the frame a whole
	//	harvest changes verdict together with the process-global draw state the
	//	issuing frame's last hull ran under: the viewport depth range (rmNear/
	//	rmFar leave it behind, nothing in phase_occq resets it) and the depth
	//	format of the open scope (0 = no depth attachment, where the backend
	//	silently turns the depth test off and every hull reads as visible).
	//	One entry per frame slot, written by occq_record; read by
	//	occq_apply_harvest. m_occq_regime: 0 none yet, 1 last decisive harvest
	//	was all Visible, 2 all Hidden.
	struct OccqIssueProbe
	{
		u32 frame;
		float vp_zmin, vp_zmax;
		u32 depth_format;
		//	r__vk_light_occq_precise as the issuing frame's queries began (the cvar
		//	may have changed by harvest time, a frame or more later).
		u8 precise;
	};
	OccqIssueProbe m_occq_probe[R5_FRAMES_IN_FLIGHT] = {};
	u8 m_occq_regime = 0;

	//	S2.7a root-cause diagnostics, all written only under RenderDebug::Enabled()
	//	(-vkdebug) and read only by occq_apply_harvest's report; none of it feeds
	//	back into any decision.
	//	OccqScopeProbe: the draw state of the issuing frame's FIRST hull, taken once
	//	per frame by phase_occq after it bound the G-buffer set. Separates H1 (the
	//	depth the hulls test against is not the scene's: wrong image, a clear since)
	//	and the viewport/scissor half of H2 from the per-query columns below.
	struct OccqScopeProbe
	{
		u32 frame;                 //	Device.dwFrame of the issuing frame
		u64 depth_view;            //	the open scope's depth attachment view (handle bits)
		u64 depth_image;           //	... and its VkImage
		u64 scene_depth_image;     //	VkImage of rt_Depth, what the hulls are meant to test against
		u32 extent_w, extent_h;    //	scope extent
		u32 opens;                 //	RenderScopeVK.Opens() at the first hull
		u32 depth_clear_frame;     //	frame of the last scope open that cleared depth
		u32 depth_clear_opens;     //	RenderScopeVK.Opens() at that open
		LPCSTR depth_clear_who;    //	ClearArmedBy() at that open (may name a later colour-clear armer)
		bool open_cleared_depth;   //	the scope the hulls drew in opened with a CLEAR depth/stencil load op
		bool scope_was_open;       //	a scope was already open when phase_occq entered (false = it had to reopen one)
		bool scissor_enabled;
		Irect scissor;             //	RCache.m_scissor as the hull draws saw it
		float vp_override_w, vp_override_h; //	CBackend::m_viewport_size_override (0,0 = full scope extent)
		u32 depth_format;
	};
	OccqScopeProbe m_occq_scope[R5_FRAMES_IN_FLIGHT] = {};
	//	OccqIssueDiag: one hull's identity and what its draw bound, indexed like
	//	m_occq_pending (slot, query index). `light_id` is the light's address >> 4
	//	(24 bits), NOT stable across a light's destruction and only meaningful to tell
	//	lights apart inside one report. wvp_hash hashes the hull matrix in the byte
	//	layout the VS block stores it; ring_off is the offset of the VS constant block
	//	the draw bound (VK_ConstantBufferShadow::RingOffset right after the draw), so
	//	two hulls with different wvp_hash and the same ring_off in one frame mean the
	//	second draw reused the first's constants (H2-GPU). ring_hash is the same
	//	matrix read BACK from the ring (only for the first R5_OCCQ_DIAG_RING_READS
	//	hulls of a frame - write-combined memory), shadow_hash the shadow's copy.
	static constexpr u32 R5_OCCQ_DIAG_RING_READS = 8;
	enum : u32
	{
		OCCQ_D_PROBE = 1,        //	vk_probe_constant found the VS m_WVP constant
		OCCQ_D_SHADOW_BAD = 2,   //	shadow_hash != wvp_hash: set_c did not leave the matrix in the shadow
		OCCQ_D_RING_READ = 4,    //	ring_hash is valid
		OCCQ_D_RING_BAD = 8,     //	ring_hash != shadow_hash: the ring slice does not hold the shadow's bytes
		OCCQ_D_PUSH_ELIDED = 16, //	the draw's descriptor push was skipped as identical to the previous draw's
		OCCQ_D_STALE_FRAME = 32  //	the ring offset belongs to an earlier engine frame
	};
	struct OccqIssueDiag
	{
		u32 light_id;
		u32 wvp_hash;
		u32 ring_off;
		u32 ring_hash;
		float dist, range;
		u32 flags;  //	OCCQ_D_*
		u8 face;
		u8 is_spot;
		u8 where;   //	'P' primary 'S' spill 'R' retired 'U' unmapped 'O' out-of-range 'N' never, '-' no probe
		u8 valid;   //	written by phase_occq this use; cleared at harvest
	};
	OccqIssueDiag m_occq_diag[R5_FRAMES_IN_FLIGHT][R5_OCCQ_PER_SLOT] = {};
	//	Records the query `idx` (returned by HWVK.OccqBegin for the CURRENT frame
	//	slot) as testing `face` of `L`. R5_OCCQ_NONE / out of range is a no-op.
	//	`diag` (null outside -vkdebug) is stored in m_occq_diag.
	void occq_record(u32 idx, CLight_R5* L, u32 face, const OccqIssueDiag* diag = nullptr);
	//	Stores the issuing frame's first-hull draw state (see OccqScopeProbe).
	void occq_note_scope(const OccqScopeProbe& probe);
	//	-vkdebug report of one harvest of `slot` (res/raw: HWVK.OccqHarvest/
	//	OccqRawSamples, n entries): the legacy 'VK light occq flip:' line when `flip`
	//	(to_visible = the new regime is Visible), else the 10 s 'VK occq probe:'
	//	heartbeat, then 'VK occq scope:' / 'VK occq stats:' and, on a flip, up to 16
	//	'VK occq row' lines. See r5.cpp for the formats and how to read them.
	void occq_log_harvest(u32 slot, const EOccqResult* res, const u64* raw, u32 n, u32 applied_visible,
	                      u32 applied_hidden, bool flip, bool to_visible);
	//	Nulls every pending entry that names `L`. Called from ~CLight_R5, which
	//	also covers address reuse (a later light allocated at the same address).
	void occq_forget_light(const CLight_R5* L);
	//	Drops every pending entry. Called from reset_begin and from device
	//	teardown (before HWVK.DestroyDevice). level_Unload (r5_loader.cpp) does not
	//	call it: lights freed with the level sweep their own entries through
	//	~CLight_R5, and entries of an older timeline epoch are dropped at harvest.
	void occq_clear_pending();
	//	Applies the harvest of the slot BeginFrame just acquired to the lights'
	//	state and clears that slot's table range. Called once per successful
	//	BeginFrame from CRenderDeviceRenderR5::Begin(); clearing the range is
	//	what makes a repeated call for the same slot a no-op (HWVK.OccqHarvest
	//	itself is idempotent and returns the same cached results twice).
	void occq_apply_harvest();
	//	The stored verdict regardless of mode: TRUE for a face with no state yet and
	//	for a face whose hidden verdict is stale (no result for more than
	//	R5_OCCQ_STALE_FRAMES frames - see CRenderTarget::phase_occq). `face` is the
	//	point face 0..5, or 0 for a spot. Read-only. The census's W counter reads
	//	this one, so it keeps working in mode 2 and does not see exemptions.
	bool light_occq_state_visible(const CLight_R5* L, u32 face) const;
	//	THE gate (4B-HWOCC-3): TRUE = this face/light must be rendered. FALSE only in
	//	mode 1, for a face whose stored verdict is not visible, on a light that is
	//	not exempt (volumetric, HUD, player torch, get_occq_mode() cleared) and not
	//	on an SVP frame. Read in phase_accumulate's spot branch and six-face point
	//	loop (a gated face is treated exactly as a 4A-3 camera-culled one) and in
	//	smap_static_prefetch. Read-only.
	bool light_occq_visible(const CLight_R5* L, u32 face) const;

	//	Renders one face's casters into Target->rt_point_smap[face]. ONE cull:
	//	the per-caster CFrustum::testSphere_dirty against the face's own
	//	shadow frustum, through the shared dynamic-caster walk plus an inline
	//	static walk mirroring render_spot_smap's. There must be NO whole-light
	//	camera cull: a single sphere test shared by all six faces culls them
	//	together during camera motion and the light's entire accumulation
	//	vanishes, and R4 has no such gate (its OMNIPARTs are captured
	//	per-part against the current frame's frustum).
	//
	//	Grass/detail arm: the shared detail-manager shadow reject is
	//	radius-only, not frustum-aware, so six unconditional per-face calls
	//	would redraw the same instances six times - R4 pays exactly that
	//	cost, since its per-child grass test uses the parent's position and
	//	range verbatim. The R5 per-face detail draw instead tests each face's
	//	own offset representative sphere (centred half a range along that
	//	face's axis, not at the light) against ViewBase, so a face pointing
	//	away from the camera's view volume skips its detail draw even when a
	//	sibling face, or the unconditional per-caster shadow walk, does not.
	//
	//	'rendered' is a separate signal from considered/draws: TRUE once the
	//	face proceeds (the depth clear is consumed), independent of whether
	//	the caster walk finds anything. FALSE only for invalid input or a
	//	missing target - by itself it never means "this face's wedge gets
	//	zero light".
	//
	//	out_any_casters carries the admission decision, which mirrors R4
	//	admitting each OMNIPART sub-light independently: a shadowed sub-light
	//	whose capture found NO caster is not drawn at all that frame unless
	//	the parent is volumetric - dropped outright, never drawn unshadowed.
	//	This face's local-light stages likewise use the ring's real
	//	primary/spill capacity; genuine allocation failure reaches the
	//	point-face Debug.do_exit overflow gate rather than degrading to
	//	an unshadowed face.
	//	out_transluent - see render_spot_smap's own declaration comment; the
	//	per-face analogue, reset at this face's own walk rather than shared
	//	across faces (each OMNIPART sub-light is independent, same reasoning
	//	as out_any_casters above).
	void render_point_smap(CLight_R5* L, u32 face, Fmatrix& out_xform, u32& considered, u32& draws, BOOL& rendered,
	                        BOOL& out_any_casters, BOOL& out_transluent);

	void render_scene_distort();
	//	ice: R4's Winter pack path (o.ssfx_ice): the collected water surfaces
	//	drawn with s_ssfx_ice inside the G-buffer scope at the end of Part 0 and
	//	dropped from the queue, so the later forward water slot, the water SSR
	//	blur and the waves pass have nothing left to draw. Default: the ordinary
	//	post-composite water slot.
	void render_scene_water(bool ice = false);
	//	o.ssfx_ice and the s_ssfx_ice material actually resolved. The Winter
	//	path is only taken when both hold, so a pack whose ssfx_ice.ps is present
	//	but whose ssfx_ice.s failed to load keeps drawing water the ordinary way
	//	instead of losing it.
	bool ssfx_ice_on() const;
	void render_scene_emissive();
	void render_scene_forward();
	//	3DSS types 1/2 (back/zwrite lens), drained at the R5P_hud call site
	//	right after g_hud->Render_Last() returns - R4's HUD dsgraph drain
	//	slot.
	void render_scope_hud();
	//	3DSS type 3 (reticle), strict back-to-front under HUD projection -
	//	R4's render_Reticle()/scope-sorted drain. Called from
	//	CRenderTarget::phase_3DSSReticle(), R4's own call shape.
	void render_ScopeSorted();
	//	R4's r_dsgraph_render_hudfull: m_hud_mask under HUD projection with
	//	ssfx_jitter zeroed, then (scope_fix) the 3DSS mask-only draw of the
	//	reticle entries. The caller has bound rt_ssfx_taa + rt_tempzb.
	void render_hudfull(bool scope_fix);
	//	R4's r_dsgraph_render_ScopeSorted_fix: the queued reticle entries redrawn
	//	with the SSFX 3DSS mask shader (phase 0, depth-tested scope silhouette) or
	//	the border shader (phase 1, the same mesh scaled 1.1x about its box
	//	centre).
	void render_scope_fix(int phase);
	//	R4's r_dsgraph_render_afterupscaling: m_after_upscaling under HUD
	//	projection with ssfx_jitter zeroed. The caller has bound the scene and
	//	a depth buffer.
	void render_afterupscaling();
	//	Hierarchical occlusion map. Self-contained: it reads level.hom into its
	//	own CDB tree and software-rasterizes the occluders, with no dependency on
	//	the sector/portal data R5 does not load. This is what answers "slow even
	//	when a wall is in the way" - frustum rejection keeps everything the
	//	camera points at, occluded or not.
	CHOM HOM;

	virtual BOOL occ_visible(vis_data& V) { return HOM.visible(V); }
	virtual BOOL occ_visible(Fbox& B) { return HOM.visible(B); }
	virtual BOOL occ_visible(sPoly& P) { return HOM.visible(P); }

	virtual void Calculate();
	virtual void Render();
	// the level walk behind Render(); see the note on the definition
	void render_scene_flat();
	//	Drains m_faded_portals (filled by render_scene_flat's TraverseSectors
	//	call) into one back-to-front triangle-fan draw, R4's fade_render
	//	ported - see the definition in r5_sectors.cpp. Called from
	//	render_scene_forward() at R4's exact slot: after the priority-1
	//	dynamic draw, before the strict-sorted draw.
	void fade_portals_render();
	// Dynamic-object walk; see the note on the definition.
	void render_scene_dynamic();
	//	Retained scratch for render_scene_dynamic's own q_frustum result,
	//	same empty-outside-the-call contract as m_smap_dyn_casters above:
	//	cleared unconditionally before every return that follows its
	//	population.
	xr_vector<ISpatialShared> m_scene_dyn_renderables;
	//	G-buffer-section particle pass: draws multi-output (G-buffer class)
	//	particles immediately in the G-buffer scope, stashes the single-output
	//	forward class for render_scene_particles. Called inside the scene
	//	phase, right after the dynamic walk - R4 renders its equivalent
	//	priority bucket at the same point.
	void render_scene_particles_gbuffer();
	//	Retained scratch for render_scene_particles_gbuffer's own q_frustum
	//	result - NOT m_particles_forward below, which is a genuine cross-
	//	call stash drained by render_scene_particles. Same empty-outside-
	//	the-call contract as m_smap_dyn_casters/m_scene_dyn_renderables.
	xr_vector<ISpatialShared> m_scene_particles_scratch;
	//	Forward-section particle pass: drains m_particles_forward.
	void render_scene_particles();
	//	Classifies one particle visual (or one group item) by its element's PS
	//	output count; G-buffer class draws now, forward class is stashed.
	void r5_route_particle_item(dxRender_Visual* V, const Fmatrix& xform, const ISpatialShared& ref);
	// IDSGraphManager stubs for the immediate-mode draw path the dynamic walk
	// uses instead of the dsgraph. add_Dynamic draws now rather than enqueuing;
	// add_Static is a no-op because the flat walk already handles statics.
	virtual void add_Static(IRenderVisual*, CFrustum&, u32) {}
	virtual void add_Dynamic(IRenderVisual* piVisual, Fmatrix* xform);
	virtual void set_Object(IRenderable* O = nullptr);

	//	3D UI icons (xrGame's CUI3dStatic). There is no separate icon graph: the
	//	renderer is its own UI3D graph, and add_Dynamic diverts into
	//	m_ui3d_queue while get_UI3D() is set, so nothing reaches the bound
	//	target under the world camera. RenderUI3DDirect draws and empties it.
	struct Ui3dIcon
	{
		dxRender_Visual* visual;
		//	Copied: the caller's matrix does not outlive its add_Dynamic call.
		Fmatrix xform;
		float distSQ;
		//	Non-null for a strict back-to-front material, drawn with its own
		//	element instead of the ui_icons shader (R4's mapUI3DSorted).
		ShaderElement* material;
	};
	xr_vector<Ui3dIcon> m_ui3d_queue;
	virtual IDSGraphManager* GetUI3DGraph() override { return this; }
	virtual void RenderUI3DDirect() override;
	//	R4's icon atlas (r5_ui3d_atlas.h). Begin only decides; the icons fill
	//	m_ui3d_queue as for the direct path and End draws them into the atlas.
	virtual bool GetUI3DIconAtlasInfo(u32& width, u32& height, float& resolution) override;
	virtual bool BeginUI3DIconAtlas() override;
	virtual void BeginUI3DIconAtlasItem() override {}
	virtual void EndUI3DIconAtlas() override;
	void queue_ui3d_icon(dxRender_Visual* visual, const Fmatrix& xform, float distSQ);
	void draw_ui3d_icon(const Ui3dIcon& icon);

	//	World-attached script UI (script_attachment::RenderUI), queued while the
	//	scene walk runs and drawn in the forward block, where R4 drains
	//	renderable_ui in r_dsgraph_render_sorted.
	xr_vector<IRenderable*> m_renderable_ui;
	virtual void add_RenderableUI(IRenderable* object) override;
	void render_renderable_ui();
	//	Both queues hold raw visual/renderable/element pointers that die with the
	//	level (or the renderer), so every teardown path drops them unrendered.
	void drop_ui_queues();
	// Which of a visual's shader elements to draw with, by distance and phase.
	// The shared dsgraph calls these by name, so the spelling matches R4's.
	ShaderElement* rimp_select_sh_static(dxRender_Visual* pVisual, float cdist_sq);
	ShaderElement* rimp_select_sh_dynamic(dxRender_Visual* pVisual, float cdist_sq);
	// first frames of each level get a scene report; reset by level_Load, or
	// the first level spends every print and later ones say nothing
	u32 m_scene_reports = 0;
	// Per-draw CPU cost, split between applying the shader element and
	// recording the draw - the two halves that can own a frame whose cost is
	// effectively all CPU. Averaged over 600 frames, so a load-adjacent
	// frame cannot dominate the figure.
	float m_prof_element = 0.f, m_prof_render = 0.f, m_prof_walk = 0.f;
	u32 m_prof_frames = 0, m_prof_draws = 0;
	// Flat-walk pass-count mix, accumulated between scene-report ticks and
	// reset when the report prints. Per-pass drawing only changes a frame
	// when m_pass2_visuals is non-zero; the report line is the evidence
	// either way.
	u32 m_pass1_visuals = 0, m_pass2_visuals = 0, m_pass_max = 0;
	// visuals skipped for the two distinct reasons the old counter conflated
	u32 m_skip_no_shader = 0, m_skip_no_element = 0;
	// by-visual-type draw mix, accumulated for the profiling report
	u32 m_prof_type[16] = {};
	//	add_Dynamic's "nothing drawn" population, attributed. Cumulative since
	//	level load, exactly like the shared report table's own tally
	//	(r5_report_dump), so the two reasons SUM to that tally's count and the
	//	unlogged remainder past the 8-line print budget stays attributable -
	//	the whole point of the census line. Type histogram indexed by MT_*
	//	(Fmesh.h), sized like m_prof_type above. Reset in level_Load beside
	//	r5_report_reset, never at print time.
	u32 m_dyn_gap_no_shader = 0, m_dyn_gap_no_element = 0;
	u32 m_dyn_gap_type[16] = {};
	//	The census line's own throttle deadline. A member rather than a
	//	function-local static because the counters it prints reset in
	//	level_Load: a process-lifetime deadline would suppress the first
	//	census of a freshly loaded level for the whole period.
	u32 m_dyn_gap_next = 0;

	//	R4 reads the D3D backbuffer synchronously from wherever the caller
	//	stands (input handling, CMainMenu::OnFrame, TakeScreenshot,
	//	ScreenshotAsyncEnd) because a D3D texture can be copied at any time; a
	//	Vulkan swapchain image can only be transferred from inside a command
	//	buffer, and none of those callers are recording one. R5's answer is a
	//	persistent mirror of the last presented frame, refreshed every
	//	CRenderDeviceRenderR5::End() and read synchronously at call time
	//	through a standalone one-shot command buffer - see r5_stubs.cpp's
	//	screenshot header comment (r5_screenshot_mirror_update_pregrade /
	//	r5_screenshot_read_mirror) for the full design.
	//	All four entry points below are implemented in r5_stubs.cpp.
	virtual void Screenshot(ScreenshotMode = SM_NORMAL, LPCSTR = 0);
	virtual void Screenshot(ScreenshotMode, CMemoryWriter&);
	virtual void ScreenshotAsyncBegin();
	virtual void ScreenshotAsyncEnd(CMemoryWriter& memory_writer);

	//	Viewport depth-range modes, R4's fixed-viewport job done through the
	//	dynamic viewport (r5_vp_depth_* is read at every draw). Near compresses
	//	the HUD into the front slice so the weapon cannot clip into world
	//	geometry; far pushes the skybox behind everything.
	virtual void rmNear();
	virtual void rmFar();
	virtual void rmNormal();
	virtual u32 active_phase() { return phase; }
	//	Captures the backbuffer into a named $user$ target. rtPDA is honoured
	//	unconditionally - the 3D PDA screen, whose content CLevel::OnRender
	//	draws onto the backbuffer before the scene and expects to sample back
	//	as "$user$ui". rtSVP is honoured for the reason it is correct to be:
	//	CCameraManager::ApplyDevice overwrites Device.mProject/mFullTransform
	//	on an SVP frame before CRender::Render() builds its scene frustum from
	//	it, so the active frame target at CLevel::OnRender's
	//	RenderToTarget(rtSVP) call genuinely holds the second-camera view on
	//	that frame. Presentation is suppressed for the whole frame before
	//	Begin() ever records it (CRenderDeviceRenderR5::Begin, r5_stubs.cpp),
	//	so the scope view is captured but never displayed - no restore blit
	//	is needed the way an always-presenting frame would need one.
	//	Defined in r5_rendertarget.cpp.
	virtual void RenderToTarget(RRT target);
	//	Captures m_prev_view/m_prev_project/m_prev_full/m_prev_cam_pos and
	//	blits rt_scene into rt_prev_color - see m_prev_view's own comment
	//	above for the timing contract. Called from CRender::Render(), only
	//	when the scene block actually rendered and this is not an SVP frame.
	//	Defined in r5_rendertarget.cpp - the colour blit needs the same
	//	transfer-blit helper RenderToTarget does.
	void CaptureFrameHistory();

protected:
	virtual void ScreenshotImpl(ScreenshotMode, LPCSTR, CMemoryWriter*);

private:
	CRenderTargetR5 m_target;
};

extern CRender RImplementation;
extern R5_ShaderOptions& r5_o; // alias of RImplementation.o
// Sets r5_o.dx11_hdr10 from HWVK.hdr10_active() (the negotiated swapchain, never the raw
// ps_r4_hdr10_on). r5_setup_shader_options calls it; CRender::reset_end calls it again after a
// full reset bracket rebuilt the swapchain and before the new CRenderTarget reads the field.
void r5_refresh_hdr10_option();
