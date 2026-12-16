// Shader bus object masks on R5. Contract and overview in r5_bus_mask.h.
//
// Targets are CRTs named `$user$bus_engine_*`, the names gamedata/shaders/r3/bus_mask.h samples
// as `bus_engine_mask` and its siblings; they live outside the engine's own target set, owned
// here, created lazily while a bit is live and dropped when none is.
//
// Descriptor layout: R5 builds a draw's descriptor layout from the constant table bound with it
// (RCache.set_Constants), so swapping only the pixel shader over a pass would leave the layout
// of the pass's own pixel shader behind. Each mask draw binds a table merged from the pass's
// vertex-side shaders and the mask pixel shader instead, with the pass's per-draw constant
// handlers carried over by name, so the layout is exactly the one of (the pass's VS, the mask PS).
//
// Blending: the mask pixel shader writes 1.0 and the derived state blends it with the constant
// factor `tag * 2^-24`, which R32F holds exactly for tags below 2^24 (r5_set_blend_constants).

#include "stdafx.h"
#include <map>
#include <tuple>
#include "r5_bus_mask.h"
#include "r5_rt_ops.h"
#include "r5_rendertarget.h"
#include "../xrRender/ResourceManager.h"
#include "../xrRender/SH_RT.h"
#include "../xrRender/FBasicVisual.h"
#include "../xrRender/RenderDebug.h"
#include "../xrRender/dxRenderDeviceRender.h" // DEV
#include "../xrRenderVK/vkRenderTarget.h"     // RenderTargetsVK, FrameLoopVK
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkLog.h"
#include "../../xrEngine/IRenderable.h"
#include "../../xrEngine/shader_bus.h"

// Declared by vkDraw.h (S2.5a): the blend factor the next draws use, and back to zero.
void r5_set_blend_constants(const float rgba[4]);
void r5_blend_constants_reset();

int r__vk_bus_mask_dev = 0;
bool g_r5_bus_mask_on = false;
bool g_r5_bus_hud = false;
u32 g_r5_bus_live = 0;
u32 g_r5_bus_layer = 0;
u32 g_r5_bus_forward = 0;

namespace
{
constexpr float k_tag_scale = 1.f / 16777216.f;

// The R32F targets, in the order of their bits in mask_state::exist.
enum target_slot : u32
{
	t_mask,
	t_ids,
	t_layer,
	t_cover,
	t_cover_ids,
	t_cover_layer,
	t_particle,
	t_count
};

const char* const k_target_names[t_count] = {
	"$user$bus_engine_mask",
	"$user$bus_engine_object_id",
	"$user$bus_engine_mask_layer",
	"$user$bus_engine_cover_mask",
	"$user$bus_engine_cover_object_id",
	"$user$bus_engine_cover_layer",
	"$user$bus_engine_particle_mask",
};

// The mask pixel shader a pass draws with: the plain one, or for a mesh whose base alpha shapes its
// silhouette the cutout (clips at the pass's alpha reference) or blend (drops fully transparent
// texels) variant, which sample the pass's base texture.
enum mask_kind : u32
{
	mk_plain,
	mk_cutout,
	mk_blend,
	mk_count
};

const char* const k_mask_ps_names[mk_count] = {"bus_mask", "bus_mask_cutout", "bus_mask_blend"};

// The depth state of a mask draw. Opaque draws test EQUAL against the depth their colour draw
// wrote; forward meshes keep the pass's own depth test over the scene depth; neither writes depth.
enum depth_mode : u32
{
	dm_equal,
	dm_own
};

// The merged constant table of one (pass vertex-side shaders, mask pixel shader) pair. The
// shaders are held so the pointers it is keyed on cannot be reused while the entry lives.
struct merged_entry
{
	ref_vs vs;
	ref_gs gs;
	ref_hs hs;
	ref_ds ds;
	ref_ps ps;
	ref_ctable table;
};
typedef std::tuple<const void*, const void*, const void*, const void*, const void*> merged_key;

// The pass's texture list with the mask pixel shader's textures at the slots it declares them:
// each is the texture the pass's own pixel shader binds under the same name (slot for slot when
// the pass has no such name). Held with its sources for the same reason as merged_entry.
struct textures_entry
{
	ref_texture_list pass_list;
	ref_ps pass_ps;
	ref_ps mask_ps;
	ref_texture_list list;
};
typedef std::tuple<const void*, const void*, const void*> textures_key;

// The derived state: (pass state uid, depth mode, mask kind, the pass's pixel shader when the mask
// samples through it, else null). The pixel shader decides which of the pass's sampler slots the
// mask pixel shader's samplers read.
typedef std::tuple<u64, u32, u32, const void*> derived_key;

// Which walk of the records runs: the tag, the game object's id, or the layer bits.
enum walk_kind : u32
{
	walk_tag,
	walk_id,
	walk_layer
};

// How a list's records draw: an opaque record redraws every pass of its element with the plain mask
// pixel shader and depth EQUAL; a forward record redraws the first pass, with the variant its alpha
// asks for and the pass's own depth test.
enum list_style : u32
{
	style_opaque,
	style_opaque_first_pass,
	style_forward
};

struct mask_state
{
	ref_rt rt[t_count];
	ref_rt hidden_depth;
	ref_ps ps[mk_count];

	u32 width = 0;
	u32 height = 0;
	// one bit per existing colour target
	u32 exist = 0;
	// the targets cleared this frame; a target clears on its first use and loads afterwards
	u32 cleared = 0;
	// what the last update latched
	u32 live = 0;
	u32 layer = 0;
	u32 hidden = 0;
	u32 forward = 0;
	// the HUD lane is declared (or forced) and the mask target exists
	bool hud = false;
	bool active = false;
	u32 epoch = u32(-1);
	// the engine lanes, registered by the first update
	u32 lane_hud = 0;
	u32 lane_ids = 0;
	// -1 unknown, 0 the device cannot blend into R32_SFLOAT, 1 it can
	int blend_ok = -1;
	bool clear_failed_logged = false;
	u32 log_signature = 0;

	xr_map<derived_key, UniqueVkState> derived;
	xr_map<merged_key, merged_entry> merged;
	xr_map<textures_key, textures_entry> textures;
	xr_vector<R5BusMaskDraw> world;
	xr_vector<R5BusMaskDraw> hud_list;
	xr_vector<R5BusMaskDraw> forward;
	xr_vector<R5BusMaskDraw> forward_hud;
	xr_vector<R5BusMaskDraw> cam_list;

	// -vkdebug counters, printed and reset about every 10 s
	u32 stat_world = 0;
	u32 stat_hud = 0;
	u32 stat_forward = 0;
	u32 stat_cam = 0;
	u32 stat_ids = 0;
	u32 stat_layer = 0;
	u32 stat_derived_new = 0;
	u32 stat_next_log = 0;
};
mask_state g;

// The state a mask draw uses over a pass's own: depth test EQUAL (or the pass's own) with no depth
// write, no stencil, no alpha to coverage, and the blend factor as source over a zero destination.
// Everything else, including the samplers, is the pass's.
vkState* derive_state(const vkState* src, depth_mode mode)
{
	SimulatorStates code;
	vkState* d = vkState::Create(code);
	d->fill_mode = src->fill_mode;
	d->cull_mode = src->cull_mode;
	d->scissor = src->scissor;

	d->z_enable = src->z_enable;
	d->z_write = FALSE;
	d->z_func = mode == dm_equal ? D3DCMP_EQUAL : src->z_func;
	d->stencil_enable = FALSE;
	d->stencil_mask = src->stencil_mask;
	d->stencil_writemask = src->stencil_writemask;
	d->stencil_fail = src->stencil_fail;
	d->stencil_zfail = src->stencil_zfail;
	d->stencil_pass = src->stencil_pass;
	d->stencil_func = src->stencil_func;
	d->stencil_ccw_fail = src->stencil_ccw_fail;
	d->stencil_ccw_zfail = src->stencil_ccw_zfail;
	d->stencil_ccw_pass = src->stencil_ccw_pass;
	d->stencil_ccw_func = src->stencil_ccw_func;
	d->stencil_ref = src->stencil_ref;
	d->alpha_ref = src->alpha_ref;

	d->a2c = FALSE;
	d->blend_enable = TRUE;
	d->blend_src = D3DBLEND_BLENDFACTOR;
	d->blend_dst = D3DBLEND_ZERO;
	d->blend_op = D3DBLENDOP_ADD;
	d->blend_src_a = D3DBLEND_ONE;
	d->blend_dst_a = D3DBLEND_ZERO;
	d->blend_op_a = D3DBLENDOP_ADD;
	for (u32 i = 0; i < 4; ++i)
		d->write_mask[i] = D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE |
			D3DCOLORWRITEENABLE_ALPHA;
	return d;
}

// The derived state of a pass for a mask pixel shader. Its samplers follow the pass state's on every
// lookup: a console change of the filtering re-resolves the pass state's handles but knows nothing
// of this one, which no blender code created. The mask pixel shader's samplers read the slot the
// pass's own pixel shader declares the same name at (R4 copies the base sampler to slot 0).
vkState* derived_state(const SPass& P, mask_kind kind, depth_mode mode)
{
	const vkState* src = P.state->state;
	const void* via = kind == mk_plain ? nullptr : P.ps._get();
	const derived_key key(src->uid, mode, kind, via);
	auto it = g.derived.find(key);
	if (it == g.derived.end())
	{
		it = g.derived.emplace(key, UniqueVkState(derive_state(src, mode))).first;
		++g.stat_derived_new;
	}
	vkState* d = it->second.get();
	CopyMemory(d->samplers, src->samplers, sizeof(d->samplers));
	if (kind != mk_plain)
		for (const ref_constant& m : g.ps[kind]->constants.table)
		{
			if (m->type != RC_sampler)
				continue;
			const R_constant* own = P.ps->constants.get(m->name);
			if (own && own->type == RC_sampler && m->samp.index < R5_MAX_SAMPLER_SLOTS &&
			    own->samp.index < R5_MAX_SAMPLER_SLOTS)
				d->samplers[R5_SS_PIXEL][m->samp.index] = src->samplers[R5_SS_PIXEL][own->samp.index];
		}
	return d;
}

// The constant table for drawing a pass with a mask pixel shader.
R_constant_table* merged_table(const SPass& P, ref_ps& mask)
{
	const merged_key key(P.vs._get(), P.gs._get(), P.hs._get(), P.ds._get(), mask._get());
	auto it = g.merged.find(key);
	if (it != g.merged.end())
		return it->second.table._get();

	R_constant_table t;
	t.merge(&P.vs->constants);
	t.merge(&mask->constants);
	if (P.gs)
		t.merge(&P.gs->constants);
	if (P.hs)
		t.merge(&P.hs->constants);
	if (P.ds)
		t.merge(&P.ds->constants);
	// merge copies a constant's slots but not its handler, which the blender recorder assigns
	// after the merge; the pass's table has the handlers its own draw ran
	if (P.constants)
		for (ref_constant& c : t.table)
			if (R_constant* own = P.constants->get(c->name))
				c->handler = own->handler;

	merged_entry e;
	e.vs = P.vs;
	e.gs = P.gs;
	e.hs = P.hs;
	e.ds = P.ds;
	e.ps = mask;
	e.table = DEV->_CreateConstantTable(t);
	return g.merged.emplace(key, std::move(e)).first->second.table._get();
}

// The texture list for drawing a pass with a mask pixel shader that samples textures: the pass's
// own list with the mask's textures put at the slots the mask declares them, taken from the slot the
// pass's pixel shader declares the same name at (slot for slot when it has no such name). R4 binds
// the pass's base texture at slot 0.
STextureList* mask_textures(SPass& P, ref_ps& mask)
{
	const textures_key key(P.T._get(), P.ps._get(), mask._get());
	auto it = g.textures.find(key);
	if (it != g.textures.end())
		return it->second.list._get();

	STextureList list;
	// the slots of the stages past the pixel stage stay the pass's
	if (P.T)
		for (const auto& slot : *P.T)
			if (slot.first >= CTexture::rstVertex)
				list.push_back(slot);
	for (const ref_constant& m : mask->constants.table)
	{
		if (m->type != RC_dx10texture)
			continue;
		const R_constant* own = P.ps->constants.get(m->name);
		const u32 from = own && own->type == RC_dx10texture ? u32(own->samp.index) : u32(m->samp.index);
		if (P.T)
			for (const auto& slot : *P.T)
				if (slot.first == from)
				{
					list.push_back(std::make_pair(u32(m->samp.index), slot.second));
					break;
				}
	}

	textures_entry e;
	e.pass_list = P.T;
	e.pass_ps = P.ps;
	e.mask_ps = mask;
	e.list = DEV->_CreateTextureList(list);
	return g.textures.emplace(key, std::move(e)).first->second.list._get();
}

// Drops the derived states and merged tables. The backend may still have a merged table bound and
// reads the table it replaces when the next draw switches, so it is let go of first.
void drop_draw_resources()
{
	if (!g.merged.empty())
		RCache.set_Constants(static_cast<R_constant_table*>(nullptr));
	g.derived.clear();
	g.merged.clear();
	g.textures.clear();
}

// Records the colour clear of the targets in `bits` (transfers, so no rendering scope may be open;
// this closes it). False with nothing recorded when no frame is being recorded.
bool clear_targets(u32 bits)
{
	if (!r5_rt_close_scope())
		return false;
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	static const float zero[4] = {0.f, 0.f, 0.f, 0.f};
	for (u32 i = 0; i < t_count; ++i)
	{
		if (!(bits & (1u << i)) || !g.rt[i] || !g.rt[i]->pRT)
			continue;
		if (!RenderTargetsVK.ClearColor(cmd, (VkImageView)g.rt[i]->pRT, zero) && !g.clear_failed_logged)
		{
			g.clear_failed_logged = true;
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK bus mask: target '%s' could not be cleared, it holds undefined contents until its first draw",
			    k_target_names[i]);
		}
	}
	g.cleared |= bits;
	return true;
}

// A target the rules ask for or not. A resized one is recreated; one the device cannot create
// is dropped and reported. Returns the target's bit when it was created now.
u32 want_target(u32 slot, bool need)
{
	ref_rt& rt = g.rt[slot];
	if (!need)
	{
		rt.destroy();
		return 0;
	}
	if (rt && (rt->dwWidth != g.width || rt->dwHeight != g.height))
		rt.destroy();
	if (rt)
		return 0;
	rt.create(k_target_names[slot], g.width, g.height, D3DFMT_R32F);
	if (!rt || !rt->pRT)
	{
		RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
		    "VK bus mask: target '%s' could not be created (%ux%u)", k_target_names[slot], g.width, g.height);
		rt.destroy();
		return 0;
	}
	return 1u << slot;
}

// What a tagged draw writes in a walk given the tag it carries, 0 draws nothing.
u32 walk_value(IRenderable* object, u32 tag, walk_kind walk, u32 layer)
{
	if (walk == walk_id)
	{
		if (!tag)
			return 0;
		const u16 id = object ? object->renderable_ObjectID() : u16(-1);
		return id == u16(-1) ? 0 : u32(id) + 1;
	}
	if (walk == walk_layer)
		return tag & layer;
	return tag;
}

// A pass a forward mesh draws with: whether its base alpha shapes the silhouette, as R4's
// bus_mask_apply_mesh tests it.
mask_kind mesh_kind(const SPass& P)
{
	const bool base = P.vs->bus_uv_first && P.ps->bus_base;
	const bool cutout = base && P.bus_aref;
	const bool blend = base && !cutout && P.state->bus_alpha_blend;
	return cutout ? mk_cutout : blend ? mk_blend : mk_plain;
}

// What a record writes in a walk of a list of this style. A forward mesh keeps the bits that reach
// forward meshes, and an additive glow writes nothing.
u32 record_value(const R5BusMaskDraw& d, list_style style, walk_kind walk, u32 layer)
{
	if (style != style_forward)
		return walk_value(d.obj, d.tag, walk, layer);
	const u32 tag = d.tag & g_r5_bus_forward;
	if (!tag || d.e->passes.empty())
		return 0;
	const SPass* P = d.e->passes[0]._get();
	if (!P || !P->state || P->state->bus_additive)
		return 0;
	return walk_value(d.obj, tag, walk, layer);
}

// Binds a pass for a mask draw: its vertex-side shaders and textures, the mask pixel shader, the
// merged constant table and the derived state. R_Backend_Runtime.h's set_Element in the same
// order, minus the pass's own pixel shader, state and table. False when the pass cannot draw.
bool bind_pass(SPass& P, mask_kind kind, depth_mode mode)
{
	ref_ps& mask = g.ps[kind];
	if (!mask || mask->vk_compile_failed || !P.vs || !P.ps || !P.state || !P.state->state ||
	    P.ps->vk_compile_failed)
		return false;
	R_constant_table* table = merged_table(P, mask);
	if (!table)
		return false;
	STextureList* textures = kind == mk_plain ? P.T._get() : mask_textures(P, mask);
	RCache.set_States(derived_state(P, kind, mode));
	RCache.set_PS(mask);
	RCache.set_VS(P.vs);
	RCache.set_GS(P.gs);
	RCache.set_HS(P.hs);
	RCache.set_DS(P.ds);
	RCache.set_CS(P.cs);
	RCache.set_Constants(table);
	RCache.set_Textures(textures);
	return true;
}

// One walk over the records into one target. The scene depth is the test depth unless the walk
// has none.
void run_walk(const xr_vector<R5BusMaskDraw>& list, list_style style, walk_kind walk, CRT* target, bool use_depth,
              u32 layer, u32& draws)
{
	CRenderTarget* T = RImplementation.Target;
	RCache.set_RT(target->pRT, 0);
	for (u32 i = 1; i < 4; ++i)
		RCache.set_RT(nullptr, i);
	RCache.set_ZB(use_depth ? T->rt_Depth->pZRT : nullptr);
	// a particle drawn into a mask keeps its smoothing as the colour draw left it
	RCache.bus_object.redraw = true;

	u32 last = 0;
	for (const R5BusMaskDraw& d : list)
	{
		const u32 value = record_value(d, style, walk, layer);
		if (!value)
			continue;
		if (value != last)
		{
			const float f = float(value) * k_tag_scale;
			const float rgba[4] = {f, f, f, f};
			r5_set_blend_constants(rgba);
			last = value;
		}
		// an opaque record redraws every pass, a cam-attached or forward one its first
		const u32 passes = style == style_opaque ? u32(d.e->passes.size()) : 1u;
		for (u32 pass = 0; pass < passes && pass < d.e->passes.size(); ++pass)
		{
			SPass* P = d.e->passes[pass]._get();
			if (!P || !P->vs || !P->ps || !P->state)
				continue;
			// world before element, as at the colour draw
			RCache.set_xform_world(d.xform);
			const mask_kind kind = style == style_forward ? mesh_kind(*P) : mk_plain;
			if (!bind_pass(*P, kind, style == style_forward ? dm_own : dm_equal))
				continue;
			RCache.bus_object.apply(d.obj);
			RImplementation.set_LOD(d.lod);
			d.v->Render(d.lod);
			++draws;
		}
	}
}

// Whether a replay can draw at all: a frame is recording and the scene depth exists.
bool replay_possible()
{
	CRenderTarget* T = RImplementation.Target;
	return FrameLoopVK.m_frame_valid && T && T->rt_Depth && T->rt_Depth->pZRT;
}

// What a replay leaves behind: the redraw flag and the blend factor.
void replay_end()
{
	RCache.bus_object.redraw = false;
	r5_blend_constants_reset();
}

// Redraws an opaque record list into the mask targets and drops it. The world records also draw the
// id walk and the layer walk, the HUD and cam-attached records the tag walk alone.
void replay_opaque(xr_vector<R5BusMaskDraw>& list, list_style style, bool world_walks, u32& draws)
{
	if (!replay_possible() || !g.rt[t_mask] || !g.rt[t_mask]->pRT || !g.ps[mk_plain])
	{
		list.clear();
		return;
	}

	R5StagedTargets staged("shader bus mask", "shader bus mask restore");
	staged.mark_touched();
	// the first use of a frame clears every live target, so a later site loads what an earlier drew
	if (g.exist & ~g.cleared)
		clear_targets(g.exist & ~g.cleared);

	run_walk(list, style, walk_tag, g.rt[t_mask]._get(), true, 0, draws);
	if (world_walks && g.rt[t_ids])
		run_walk(list, style, walk_id, g.rt[t_ids]._get(), true, 0, g.stat_ids);
	// the layer bits draw with no depth test, so walls hide nothing
	if (world_walks && g_r5_bus_layer && g.rt[t_layer])
		run_walk(list, style, walk_layer, g.rt[t_layer]._get(), false, g_r5_bus_layer, g.stat_layer);

	replay_end();
	list.clear();
}

// Redraws a forward mesh list into the coverage targets and drops it: the tag walk, then the id walk
// and the layer walk when those targets exist.
void replay_forward(xr_vector<R5BusMaskDraw>& list)
{
	bool meshes = false;
	for (const R5BusMaskDraw& d : list)
		meshes = meshes || record_value(d, style_forward, walk_tag, 0) != 0;
	if (!meshes || !replay_possible() || !g.rt[t_cover] || !g.rt[t_cover]->pRT || !g.ps[mk_plain])
	{
		list.clear();
		return;
	}

	R5StagedTargets staged("shader bus mask", "shader bus mask restore");
	staged.mark_touched();
	if (g.exist & ~g.cleared)
		clear_targets(g.exist & ~g.cleared);

	run_walk(list, style_forward, walk_tag, g.rt[t_cover]._get(), true, 0, g.stat_forward);
	if (g.rt[t_cover_ids])
		run_walk(list, style_forward, walk_id, g.rt[t_cover_ids]._get(), true, 0, g.stat_forward);
	if (g_r5_bus_layer && g.rt[t_cover_layer])
		run_walk(list, style_forward, walk_layer, g.rt[t_cover_layer]._get(), false, g_r5_bus_layer,
		         g.stat_forward);

	replay_end();
	list.clear();
}

// Drops everything the mask owns; `lanes_off` also tells the shader bus no target holds this
// frame's masks any more.
void teardown(bool lanes_off)
{
	if (lanes_off)
	{
		if (ShaderBus::declared(g.lane_hud))
			ShaderBus::set(g.lane_hud, 0.f, 0.f, 0.f, 0.f);
		if (ShaderBus::declared(g.lane_ids))
			ShaderBus::set(g.lane_ids, 0.f, 0.f, 0.f, 0.f);
		if (const u32 lane_particles = ShaderBus::particle_lane())
			ShaderBus::set(lane_particles, 0.f, 0.f, 0.f, 0.f);
	}
	for (ref_rt& rt : g.rt)
		rt.destroy();
	g.hidden_depth.destroy();
	drop_draw_resources();
	for (ref_ps& ps : g.ps)
		ps = ref_ps();
	g.world.clear();
	g.hud_list.clear();
	g.forward.clear();
	g.forward_hud.clear();
	g.cam_list.clear();
	g.exist = 0;
	g.cleared = 0;
	g.live = g.layer = g.hidden = g.forward = 0;
	g.hud = false;
	g.width = g.height = 0;
	g.epoch = u32(-1);
	g.log_signature = 0;
	g.active = false;
	g_r5_bus_mask_on = false;
	g_r5_bus_hud = false;
	g_r5_bus_live = 0;
	g_r5_bus_layer = 0;
	g_r5_bus_forward = 0;
}
} // namespace

void r5_bus_mask_release()
{
	teardown(false);
}

void r5_bus_mask_update()
{
	if (!r__vk_bus_mask_dev)
	{
		if (g.active)
			teardown(true);
		return;
	}

	if (!g.lane_hud)
	{
		g.lane_hud = ShaderBus::register_engine(
		    "engine_hud_mask", "x is 1 while the mask target holds this frame's HUD bits, else 0");
		g.lane_ids = ShaderBus::register_engine(
		    "engine_mask_ids", "x is 1 while the id target holds this frame's object ids, else 0");
	}

	g.active = true;
	g.cleared = 0;

	// derived states and merged tables hold shaders; a new level drops them with the shaders
	const u32 epoch = ShaderBus::level_epoch();
	if (epoch != g.epoch)
	{
		drop_draw_resources();
		g.epoch = epoch;
	}

	const bool force = r__vk_bus_mask_dev >= 2;
	const bool hud = force || ShaderBus::declared(g.lane_hud);
	// an engine target exists only while a compiled pass samples its texture
	const bool ids = ShaderBus::samples_object_ids();
	const bool particles = ShaderBus::samples_particles();
	const u32 cover = ShaderBus::samples_cover();
	u32 layer = 0, hidden = 0, forward = 0;
	const u32 world = force ? (1u << ShaderBus::mask_first_bit) : ShaderBus::mask_live_bits(&layer, &hidden, &forward);

	// the device must blend into R32_SFLOAT, the mask writes through a blend factor
	bool held = hud || world != 0;
	if (held && g.blend_ok < 0)
	{
		g.blend_ok = RenderTargetsVK.SupportsColorBlend(VK_FORMAT_R32_SFLOAT) ? 1 : 0;
		if (!g.blend_ok)
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK bus mask: refused, the device cannot blend into R32_SFLOAT targets");
	}
	held = held && g.blend_ok > 0;

	// the extent is the scene depth's, which render scale moves away from Device.dwWidth
	CRenderTarget* T = RImplementation.Target;
	const bool ready = held && T && T->Valid() && T->rt_Depth && T->rt_Depth->pZRT;
	g.width = ready ? T->rt_Depth->dwWidth : 0;
	g.height = ready ? T->rt_Depth->dwHeight : 0;

	if (ready && !g.ps[mk_plain])
		g.ps[mk_plain] = DEV->_CreatePS(k_mask_ps_names[mk_plain]);

	// the id target follows the mask target while a bit is live and a shader reads the ids; the layer
	// target while a bit is on the layer; the coverage targets while a forward or hidden bit is live
	// and a pass samples them; the particle target while a pass samples the particle tags
	const bool need_mask = ready && g.ps[mk_plain];
	const bool need_ids = need_mask && ids && world;
	const bool need_layer = need_mask && layer;
	const bool need_cover = need_mask && cover && (hidden | forward);
	const bool need_cover_ids = need_cover && (cover & ShaderBus::cover_ids);
	const bool need_cover_layer = need_cover && (cover & ShaderBus::cover_layer) && (layer & (hidden | forward));
	const bool need_particle = need_mask && particles && world;
	const bool need_hidden = need_cover && hidden;

	// the variants that mask by base alpha are for forward and hidden meshes, which the coverage
	// targets hold
	if (need_cover)
		for (u32 k = mk_cutout; k < mk_count; ++k)
			if (!g.ps[k])
				g.ps[k] = DEV->_CreatePS(k_mask_ps_names[k]);

	u32 created = 0;
	created |= want_target(t_mask, need_mask);
	created |= want_target(t_ids, need_ids);
	created |= want_target(t_layer, need_layer);
	created |= want_target(t_cover, need_cover);
	created |= want_target(t_cover_ids, need_cover_ids);
	created |= want_target(t_cover_layer, need_cover_layer);
	created |= want_target(t_particle, need_particle);

	if (!need_hidden)
		g.hidden_depth.destroy();
	else if (g.hidden_depth && (g.hidden_depth->dwWidth != g.width || g.hidden_depth->dwHeight != g.height))
		g.hidden_depth.destroy();
	if (need_hidden && !g.hidden_depth)
		g.hidden_depth.create("$user$bus_hidden_depth", g.width, g.height, D3DFMT_D24S8);

	g.exist = 0;
	for (u32 i = 0; i < t_count; ++i)
		if (g.rt[i])
			g.exist |= 1u << i;

	// a new target holds nothing defined; clear it now so a pass that reads it before the first
	// draw of the frame sees no mask
	if (created)
		clear_targets(created);

	// the latch the per-Render hooks read, R4's per-frame latch of the live bits
	g.live = world;
	g.layer = g.rt[t_layer] ? layer : 0;
	g.hidden = g.rt[t_cover] ? hidden : 0;
	g.forward = g.rt[t_cover] ? forward : 0;
	if (!g.rt[t_mask])
		g.live = 0;
	g.hud = hud && g.rt[t_mask];

	if (hud)
		ShaderBus::set(g.lane_hud, g.rt[t_mask] ? 1.f : 0.f, 0.f, 0.f, 0.f);
	if (ShaderBus::declared(g.lane_ids))
		ShaderBus::set(g.lane_ids, g.rt[t_ids] ? 1.f : 0.f, 0.f, 0.f, 0.f);
	if (const u32 lane_particles = ShaderBus::particle_lane())
		ShaderBus::set(lane_particles, g.rt[t_particle] ? 1.f : 0.f, 0.f, 0.f, 0.f);

	if (RenderDebug::Enabled())
	{
		const u32 signature = g.exist | (g.hidden_depth ? 0x100u : 0u) | (g.width << 9);
		if (signature != g.log_signature)
		{
			g.log_signature = signature;
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK bus mask: targets mask=%ux%u ids=%d layer=%d cover=%d particle=%d hidden=%d", g.width, g.height,
			    g.rt[t_ids] ? 1 : 0, g.rt[t_layer] ? 1 : 0, g.rt[t_cover] ? 1 : 0, g.rt[t_particle] ? 1 : 0,
			    g.hidden_depth ? 1 : 0);
		}
		if (Device.dwTimeGlobal >= g.stat_next_log)
		{
			g.stat_next_log = Device.dwTimeGlobal + 10000;
			if (g.exist)
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK bus mask: world %u draws, hud %u, cam %u, forward %u, ids %u, layer %u (pso new %u)",
				    g.stat_world, g.stat_hud, g.stat_cam, g.stat_forward, g.stat_ids, g.stat_layer,
				    g.stat_derived_new);
			g.stat_world = g.stat_hud = g.stat_cam = g.stat_forward = g.stat_ids = g.stat_layer =
			    g.stat_derived_new = 0;
		}
	}
}

void r5_bus_mask_frame(bool svp_frame)
{
	if (!g.active)
		return;
	g.world.clear();
	g.hud_list.clear();
	g.forward.clear();
	g.forward_hud.clear();
	g.cam_list.clear();
	g_r5_bus_live = g.live;
	g_r5_bus_hud = g.hud && !svp_frame;
	g_r5_bus_mask_on = g.live != 0 && !svp_frame;
	g_r5_bus_layer = g_r5_bus_mask_on ? g.layer : 0;
	g_r5_bus_forward = g_r5_bus_mask_on ? g.forward : 0;
}

u32 r5_bus_mask_tag(const IRenderable* object)
{
	if (r__vk_bus_mask_dev >= 2)
		return 1u << ShaderBus::mask_first_bit;
	return object->renderable.bus_mask & g_r5_bus_live;
}

bool r5_bus_mask_layer_bypass_slow(const IRenderable* object)
{
	return (object->renderable.bus_mask & g_r5_bus_layer) || ShaderBus::layer_root(object);
}

void r5_bus_mask_capture(R5BusMaskList list, dxRender_Visual* v, ShaderElement* e, const Fmatrix& xform,
                         IRenderable* obj, float lod, float fov, u32 tag)
{
	R5BusMaskDraw d;
	d.v = v;
	d.e = e;
	d.obj = obj;
	d.xform = xform;
	d.lod = lod;
	d.fov = fov;
	d.tag = tag;
	xr_vector<R5BusMaskDraw>* lists[] = {&g.world, &g.hud_list, &g.forward, &g.forward_hud, &g.cam_list};
	lists[list]->push_back(d);
}

void r5_bus_mask_replay_world()
{
	if (!g.world.empty())
		replay_opaque(g.world, style_opaque, true, g.stat_world);
}

void r5_bus_mask_replay_hud()
{
	if (!g.hud_list.empty())
		replay_opaque(g.hud_list, style_opaque, false, g.stat_hud);
}

void r5_bus_mask_replay_cam()
{
	if (!g.cam_list.empty())
		replay_opaque(g.cam_list, style_opaque_first_pass, false, g.stat_cam);
}

void r5_bus_mask_replay_forward()
{
	if (!g.forward.empty())
		replay_forward(g.forward);
}

void r5_bus_mask_replay_forward_hud()
{
	if (!g.forward_hud.empty())
		replay_forward(g.forward_hud);
}

void r5_bus_mask_flush()
{
	if (!g.active || !(g.exist & ~g.cleared) || !FrameLoopVK.m_frame_valid)
		return;
	R5StagedTargets staged("shader bus mask", "shader bus mask restore");
	staged.mark_touched();
	clear_targets(g.exist & ~g.cleared);
}
