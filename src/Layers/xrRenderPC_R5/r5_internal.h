// r5_internal.h : declarations the CRender translation units share (r5.cpp,
// r5_smap.cpp, r5_scene.cpp). Private to xrRenderPC_R5. Include after stdafx.h
// and r5.h.

#pragma once

#include "r5.h"
#include "r5_vk_demand.h"
#include "../xrRender/FVisual.h"
#include "../xrRender/flod.h"

//	Defined with Calculate() further down (recomputed per frame); the walker
//	below reads them.
extern float r_ssaDISCARD;

//	LOD impostor thresholds, also recomputed per frame in Calculate(). A is the
//	far bound (below it the billboard stands in for the object), B the near one
//	(above it the children draw at full detail); A > B, so between them R4
//	draws both and so does this walk.
extern float r_ssaLOD_A, r_ssaLOD_B;

//	Fade-band shape, registered by the shared console (xrRender_console.cpp).
extern float ps_r__ssaDISCARD_fade_k;
extern float ps_r__ssaDISCARD_exp;

//	Owned by vkDraw.cpp, applied to the dynamic viewport at every draw.
extern float r5_vp_depth_min, r5_vp_depth_max;

//	Calculate() derives it per frame; r5.cpp's element selector, the parallax binder
//	and render_scene_static's census read it.
extern float r_dtex_range;

//	R4's screen-area-to-progressive-LOD curve, verbatim. `R` is unused in R4's
//	own body too (its signature keeps it for the call-site shape,
//	`calcLOD(item.ssa, V->vis.sphere.R)`) - kept here for the same call-site
//	parity.
static inline float calcLOD(float ssa, float R)
{
	return _sqrt(clampr((ssa - r_ssaGLOD_end) / (r_ssaGLOD_start - r_ssaGLOD_end), 0.f, 1.f));
}

//	StaticLodDivergence investigation (VK-vs-DX rs_stats STATIC verts/dip):
//	cheap population-census bucket for an admitted static draw's ssa, no
//	transcendental call (log2f et al) so it is safe in the per-draw hot loops
//	below - a fixed-iteration (<=7) loop of multiplies and compares instead.
//	Bucket 0 sits right at the discard edge; each higher bucket doubles the
//	screen-space area of the one below it, so bucket 7 is >=128x the discard
//	threshold (a big, close object). Shared by render_scene_static's G-buffer
//	walk and render_scene_smap's sun-cascade static-caster loop - the two
//	independently-reimplemented static-admission paths that both feed
//	RCache.stat.r.s_static - so their two census lines use identical edges and
//	stay directly comparable to each other and, run to run, to themselves.
static inline u32 r5_ssa_bucket(float ssa, float ssaDiscard)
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

namespace
{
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

//	The probe state lives in r5.cpp; the accessors reach it from the shadow and scene walks.
R5MdiProbe& r5_mdi_probe();
bool r5_mdi_key_frame();
bool r5_mdi_table_has_lod(R_constant_table* t);
bool r5_mdi_pass_has_lod(SPass* p);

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
			r5_mdi_probe().scratch.clear();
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
		r5_mdi_probe().scratch.push_back(h);
	}
	void finish()
	{
		if (!key)
			return;
		xr_vector<u64>& v = r5_mdi_probe().scratch;
		std::sort(v.begin(), v.end());
		S.sorted += u32(std::unique(v.begin(), v.end()) - v.begin());
		v.clear();
	}
	~R5MdiRun() { finish(); }
};

//	Reports drained by CRender::Render's census block.
void r5_sun_probe_flush(double k, u32 census_frames);
void r5_mdi_probe_flush(u32 census_frames);
void r5_mdi_stats_flush(u32 census_frames);

//	Flora census, one call per caster-list walk; aggregated with the HOM census beside render_scene_static.
void r5_flora_smap_census_add(u32 considered, u32 admitted, u32 rej_type_filter, u32 rej_frustum, u32 rej_ssa,
                              u32 rej_no_element, u32 rej_starved);

//	Shadow-map window counters written by r5_smap.cpp and drained by CRender::Render's census block.
extern u64 g_draw_split_bind_ticks;
extern u64 g_draw_split_cull_ticks;
extern u32 g_draw_split_draws;
extern u64 g_draw_split_lmat_ticks;
extern u64 g_draw_split_lod_ticks;
extern u64 g_draw_split_ring_bytes;
extern u32 g_draw_split_runs;
extern u64 g_draw_split_submit_ticks;
extern u32 g_occq_faces_eligible;
extern u32 g_occq_faces_exempt;
extern u32 g_occq_faces_queried;
extern u32 g_occq_gated_faces;
extern u32 g_occq_gated_lights;
extern u32 g_occq_pop_resets;
extern u32 g_occq_res_hidden;
extern u32 g_occq_res_invalid;
extern u32 g_occq_res_stale;
extern u32 g_occq_res_visible;
extern u32 g_occq_shadowed_rendered;
extern u32 g_occq_would_hide;
extern u32 g_point_face_cull_hits;
extern u32 g_point_face_cull_tested;
extern u32 g_point_face_failed;
extern u32 g_point_light_cull_all;
extern u32 g_point_light_cull_exempt;
extern u32 g_point_light_cull_tested;
extern u64 g_smap_face_detail_ticks;
extern u64 g_smap_face_dynamic_ticks;
extern u64 g_smap_face_dynd_ticks;
extern u64 g_smap_face_dynq_ticks;
extern u32 g_smap_face_passes;
extern u64 g_smap_face_scope_ticks;
extern u64 g_smap_face_size_ticks;
extern u64 g_smap_face_static_ticks;
extern u32 g_smap_frz_detail_faces;
extern u32 g_smap_frz_point_dyn0;
extern u32 g_smap_frz_point_dynN;
extern u32 g_smap_frz_point_frozen;
extern u32 g_smap_frz_point_total;
extern u32 g_smap_frz_size_changes;
extern u32 g_smap_frz_spot_dyn0;
extern u32 g_smap_frz_spot_dynN;
extern u32 g_smap_frz_spot_frozen;
extern u32 g_smap_frz_spot_total;
extern u32 g_smap_frz_static_draws;
extern u32 g_smap_frz_vtype[5];
extern u32 g_smap_replay_draws;
extern u32 g_smap_replay_elem_switches;
extern u64 g_smap_replay_render_ticks;
extern u64 g_smap_replay_setelem_ticks;
extern u32 g_smap_split_budget_breaks[SMAP_SPLIT_COUNT];
extern u64 g_smap_split_cull_ticks[SMAP_SPLIT_COUNT];
extern u64 g_smap_split_draw_ticks[SMAP_SPLIT_COUNT];
extern u32 g_smap_split_drawn[SMAP_SPLIT_COUNT];
extern u64 g_smap_split_gather_ticks[SMAP_SPLIT_COUNT];
extern u32 g_smap_split_gathered[SMAP_SPLIT_COUNT];
extern u64 g_smap_split_resolve_ticks[SMAP_SPLIT_COUNT];
extern u32 g_smap_split_sectors_reached[SMAP_SPLIT_COUNT];
extern u64 g_smap_split_setup_ticks[SMAP_SPLIT_COUNT];
extern u64 g_sun_split_cullcpu_ticks;
extern u64 g_sun_split_draw_ticks;
extern u32 g_sun_split_drawn;
extern u64 g_sun_split_gather_ticks;
extern u64 g_sun_split_loop_ticks;
extern u32 g_sun_split_rejected_frustum;
extern u32 g_sun_split_rejected_no_sector;
extern u32 g_sun_split_rejected_type;
extern u32 g_sun_split_rejected_unreached;
extern u64 g_sun_split_resolve_ticks;
extern u32 g_sun_split_resolved;
extern u32 g_sun_split_sectors_reached;
extern u64 g_sun_split_setup_ticks;
extern u32 g_sun_split_tested;
extern u32 s_smap_forward_multipass[SMAP_SPLIT_COUNT];
extern u32 s_smap_strict_multipass[SMAP_SPLIT_COUNT];
extern u64 s_spot_detail_ticks;
extern u64 s_spot_dyn_ticks;
extern u32 s_spot_lights;
extern u64 s_spot_prep_ticks;
extern u64 s_spot_static_ticks;
extern u64 s_spot_total_ticks;
extern u32 s_spot_zero_draw;
extern u32 s_static_cache_fresh[2];
extern u32 s_static_cache_frozen[2];
extern u32 s_static_cache_reset[2];
extern u32 s_sun_details_drawn;
extern u64 s_sun_details_ticks;
extern u32 s_sun_dyn_calls;
extern u32 s_sun_dyn_casters;
extern u32 s_sun_dyn_mult[R5_SMAP_CASCADES + 1];
extern u64 s_sun_dyn_query_ticks;
extern u64 s_sun_dyn_render_ticks;
extern u32 s_sun_forward_multipass;
extern u32 s_sun_strict_multipass;
extern u64 s_sun_tsh_drain_ticks;
extern u32 s_sun_tsh_entries;
