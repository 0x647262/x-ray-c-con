// r5_smap.cpp : CRender shadow maps for the Vulkan renderer: the sun cascades
// (build_sun_xform, render_scene_smap, render_smap_dynamic), the rain map and the
// local-light maps (spot and point xforms and sizes, occlusion-query gating, the
// static caster gather and replay, the dynamic casters), plus the -dxdebug probes
// and window counters of those passes. Declarations and the member lists live in
// r5.h; what these files share is in r5_internal.h.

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
void r5_sun_probe_flush(double k, u32 census_frames)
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
	bool on; // queue() groups draws (mode != 0)
	bool scope_ok; // the open scope has no colour attachment
	const u32 site;
	u64* const ticks; // -dxdebug: the draw-time bucket the end-of-pass flush is added to
	xr_vector<VkDrawArgs>& args;
	SPass* gp;
	const SGeometry* gg;

	R5MdiReplay(u32 site_, u64* flush_ticks)
	    : site(site_), ticks(flush_ticks), args(s_mdi_args), gp(nullptr), gg(nullptr)
	{
		const R5MdiFrame& F = r5_mdi_frame();
		on = F.mode != 0;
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

//	5B: 'VK mdi:' once per window that queued a draw, then reset; the vk
//	layer's half comes from vk_mdi_window_take (which also zeroes it, so it is
//	taken every window). Figures are per census frame except the ring peak.
void r5_mdi_stats_flush(u32 census_frames)
{
	R5MdiStats& S = s_mdi_stats;
	VkMdiWindow w;
	vk_mdi_window_take(w);
	if (census_frames && w.groups)
	{
		const double f = 1.0 / double(census_frames);
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK mdi: groups=%.0f logical=%.0f indirect=%.0f/%.0f direct=%.0f ring_full=%.0f nofeature=%.0f ring_peak=%u | "
		    "inelig[tree=%.0f type=%.0f lod=%.0f state=%.0f nogeom=%.0f] | sun[g=%.0f d=%.0f] local[g=%.0f d=%.0f] | "
		    "(per census frame; indirect = calls/cmds)",
		    double(w.groups) * f, double(S.draws[0] + S.draws[1]) * f, double(w.indirect_calls) * f,
		    double(w.indirect_cmds) * f, double(w.direct_cmds) * f, double(w.ring_full_groups) * f,
		    double(w.nofeature_groups) * f, w.ring_peak_cmds, double(S.inelig[R5MDI_TREE]) * f,
		    double(S.inelig[R5MDI_TYPE]) * f, double(S.inelig[R5MDI_LOD]) * f, double(S.inelig[R5MDI_STATE]) * f,
		    double(S.inelig[R5MDI_NOGEOM]) * f, double(S.groups[0]) * f, double(S.draws[0]) * f,
		    double(S.groups[1]) * f, double(S.draws[1]) * f);
	}
	S = R5MdiStats{};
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
//	for what this answers and render_scene_static's draw loop for where each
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
u32 s_smap_strict_multipass[SMAP_SPLIT_COUNT] = {};
u32 s_smap_forward_multipass[SMAP_SPLIT_COUNT] = {};
//	Same pair for the sun cascades, dedicated rather than indexed for the
//	reason g_sun_split_* below is: the cascade walk has no ESmapSplitKind.
//	Summed over all cascades of the frame.
u32 s_sun_strict_multipass = 0;
u32 s_sun_forward_multipass = 0;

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
u64 s_sun_dyn_query_ticks = 0;
u64 s_sun_dyn_render_ticks = 0;
u64 s_sun_tsh_drain_ticks = 0;
u64 s_sun_details_ticks = 0;
u32 s_sun_dyn_casters = 0;
u32 s_sun_dyn_calls = 0;
u32 s_sun_tsh_entries = 0;
u32 s_sun_details_drawn = 0;
u32 s_sun_dyn_mult[R5_SMAP_CASCADES + 1] = {};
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
u64 s_spot_prep_ticks = 0;
u64 s_spot_static_ticks = 0;
u64 s_spot_dyn_ticks = 0;
u64 s_spot_detail_ticks = 0;
u64 s_spot_total_ticks = 0;
u32 s_spot_lights = 0;
u32 s_spot_zero_draw = 0;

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
	return m_walk_level == (void*)g_pGameLevel && m_walk_child_begin.size() == Visuals.size() + 1 &&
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

	const u32 castable_total = u32(m_sun_castable.size());
	//	5B: read once so the entries' geom and the comparator agree.
	const bool mdi = 0 != r__vk_shadow_mdi;

	//	Hierarchical walk: reached sector roots, per-node frustum with mask
	//	propagation, no HOM. Ascending order so the admission loop below visits
	//	candidates in a stable order. The per-level tables are rebuilt before the
	//	cull starts, so they are unready only for a level with no visuals.
	if (walk_tables_ready())
	{
		W.scratch.begin(Visuals.size());
		R5StaticWalk walk{Visuals, m_walk_child_begin, m_walk_children, W.scratch, W.cand, true, nullptr,
		                  Device.vCameraPosition};
		walk.run(W.frustums, m_walk_sector_root);
		std::sort(W.cand.begin(), W.cand.end());

		//	The hierarchical walk prunes whole subtrees, so there is no
		//	per-reason reject split: `considered` is every castable and
		//	everything the walk did not admit reads as frustum-culled.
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
	//	3A-4: the cascade culls may have been running since render_scene_static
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
	//	tail): separate from render_scene_static's own flora_* counters - this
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
	//	serially, before any cull runs), either at render_scene_static's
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
		//	render_scene_static, joined at the top of this function) or it runs
		//	inline right here (r__vk_mt_smap_cull 0) - the same function, so the
		//	two modes produce identical caster lists.
		R5CascadeWork& W = m_sun_work[c];
		if (!m_sun_cull_collected)
		{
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
		R5MdiRun probe_mdi(r5_mdi_probe().site[1], true);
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
				D.V->Render(D.LOD);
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
		//	Same StaticLodDivergence census as render_scene_static's 'VK static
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
//	rather than from an A/B: forcing point_shadow_active FALSE cannot separate
//	sampling from hull topology, because that also swaps this light's six
//	R5_LV_SPHERE_PART wedge draws for one R5_LV_SPHERE.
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
u32 s_static_cache_fresh[2] = {};
u32 s_static_cache_frozen[2] = {};
u32 s_static_cache_reset[2] = {};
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
//	render_scene_static's rebuild): either way the caller falls back to the flat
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
	//	ahead of render_scene_static) at every return below - this function has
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
	R5MdiRun probe_mdi(r5_mdi_probe().site[3], true, probe_rain);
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
		//	render_scene_static's own static walk already applies (r5.cpp) - a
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
	R5MdiRun probe_mdi(r5_mdi_probe().site[2], true);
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
				D.V->Render(D.LOD);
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
				D.V->Render(D.LOD);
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
