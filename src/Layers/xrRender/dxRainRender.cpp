#include "stdafx.h"
#include "dxRainRender.h"
#include "IRenderDetailModel.h"

#include "../../xrEngine/Rain.h"

#if RENDER == R_R4 || defined(USE_VK)
#include "RenderDebug.h"
#endif

namespace
{
//	RenderDebug.cpp is linked into R4 and R5 only; R1-R3 read the same
//	-dxdebug flag directly.
inline bool rain_debug_enabled()
{
#if RENDER == R_R4 || defined(USE_VK)
	return RenderDebug::Enabled();
#else
	return Core.ParamsData.test(ECoreParams::dxdebug);
#endif
}
} // namespace

//	---------------------------------------------------------------------
//	Paired R4/R5 rain diagnostics, gated by -dxdebug (RenderDebug::Enabled).
//	The streak geometry further down is shared verbatim;
//	what is NOT shared is where the streaks land and what the frame does with
//	that image afterwards, and that boundary is this section's whole subject.
//	Every record here carries the same fields in the same order and units on
//	both renderers, so one grep puts an R4 log next to an R5 log line for line.
#if RENDER == R_R4 || defined(USE_VK)

#if defined(USE_VK)
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkSamplerCache.h"
#include "../xrRenderVK/vkDraw.h"
#include "../xrRenderPC_R5/r5_rendertarget.h"
#define RAIN_TOPIC "VK "
#else
#include "../xrRenderDX10/dx10StateUtils.h"
#define RAIN_TOPIC "R4 "
#endif

namespace
{
//	Which of this renderer's colour targets a bound render-target view is.
//	A name, never the handle: handles are per-run addresses and mean nothing
//	when two logs are read side by side.
LPCSTR rain_rt_name(ID3DRenderTargetView* rt)
{
	CRenderTarget& T = *RImplementation.Target;
#if RENDER == R_R4
	if (!rt) return "none";
	if (T.rt_Generic_0 && rt == T.rt_Generic_0->pRT) return "rt_Generic_0";
	if (T.rt_Generic_1 && rt == T.rt_Generic_1->pRT) return "rt_Generic_1";
	if (T.rt_Generic && rt == T.rt_Generic->pRT) return "rt_Generic";
	if (T.rt_Color && rt == T.rt_Color->pRT) return "rt_Color";
	if (T.rt_Position && rt == T.rt_Position->pRT) return "rt_Position";
	if (T.rt_ssfx_taa_pv_frame && rt == T.rt_ssfx_taa_pv_frame->pRT) return "rt_ssfx_taa_pv_frame";
	if (rt == HW.pBaseRT) return "swapchain";
#else
	//	R5 drops every colour view before it opens the swapchain scope
	//	(CBackend::set_RT_present, xrRenderVK/vkR_Backend_Runtime.h), so "no
	//	view bound" IS the swapchain on this renderer, not a missing target.
	if (!rt) return "swapchain";
	if (T.rt_scene && rt == T.rt_scene->pRT) return "rt_scene";
	if (T.rt_pp_scratch && rt == T.rt_pp_scratch->pRT) return "rt_pp_scratch";
	if (T.rt_smaa_out && rt == T.rt_smaa_out->pRT) return "rt_smaa_out";
	if (T.rt_Color && rt == T.rt_Color->pRT) return "rt_Color";
	if (T.rt_Position && rt == T.rt_Position->pRT) return "rt_Position";
	if (T.rt_prev_color && rt == T.rt_prev_color->pRT) return "rt_prev_color";
#endif
	return "other";
}

//	The render-target view SSFX TAA will read as its "current image" this frame.
//	R4's is fixed by the blender (blender_smaa.cpp E[1] binds s_current to
//	r2_RT_generic0); R5 picks it at run time through the same indirection
//	CRenderTarget::phase_combine_final uses.
ID3DRenderTargetView* rain_taa_current_rt()
{
	CRenderTarget& T = *RImplementation.Target;
#if RENDER == R_R4
	return T.rt_Generic_0 ? T.rt_Generic_0->pRT : nullptr;
#else
	ref_rt& src = T.FinalCompositeSource();
	return src ? src->pRT : nullptr;
#endif
}

//	The motion-vector attachment the falling streaks can write into: R4's
//	rt_ssfx_motion_vectors, R5's rt_MotionVectors. Same role, different local
//	spelling; the record reports availability and format, never the pointer.
CRT* rain_motion_vector_rt()
{
	CRenderTarget& T = *RImplementation.Target;
#if RENDER == R_R4
	return T.rt_ssfx_motion_vectors ? &*T.rt_ssfx_motion_vectors : nullptr;
#else
	return T.rt_MotionVectors ? &*T.rt_MotionVectors : nullptr;
#endif
}

//	D3D11 sampler/blend token spellings. Both renderers speak these numbers:
//	VK_SamplerDesc mirrors D3D11_SAMPLER_DESC's encodings verbatim
//	(xrRenderVK/vkSamplerCache.h) and vkState keeps the blender's own
//	D3DBLEND/D3DBLENDOP tokens, which share their numbering with D3D11_BLEND
//	and D3D11_BLEND_OP over the whole range the blenders use. One decoder for
//	both sides is therefore the accurate choice, not a convenience.
LPCSTR rain_filter_tap(u32 filter, u32 bit)
{
	//	D3D11_FILTER packs min (0x10), mag (0x04) and mip (0x01) as one bit each.
	return (filter & bit) ? "linear" : "point";
}

LPCSTR rain_address_name(u32 mode)
{
	switch (mode)
	{
	case 1: return "wrap";
	case 2: return "mirror";
	case 3: return "clamp";
	case 4: return "border";
	case 5: return "mirror_once";
	default: return "?";
	}
}

LPCSTR rain_blend_name(u32 factor)
{
	switch (factor)
	{
	case 1: return "ZERO";
	case 2: return "ONE";
	case 3: return "SRCCOLOR";
	case 4: return "INVSRCCOLOR";
	case 5: return "SRCALPHA";
	case 6: return "INVSRCALPHA";
	case 7: return "DESTALPHA";
	case 8: return "INVDESTALPHA";
	case 9: return "DESTCOLOR";
	case 10: return "INVDESTCOLOR";
	case 11: return "SRCALPHASAT";
	default: return "?";
	}
}

LPCSTR rain_blend_op_name(u32 op)
{
	switch (op)
	{
	case 1: return "ADD";
	case 2: return "SUB";
	case 3: return "REVSUB";
	case 4: return "MIN";
	case 5: return "MAX";
	default: return "?";
	}
}

//	D3DCOLORWRITEENABLE / D3D11_COLOR_WRITE_ENABLE bits as the four letters
//	they stand for, '-' for a channel the pipeline discards.
void rain_write_mask_text(u32 mask, string16 out)
{
	out[0] = (mask & 1) ? 'R' : '-';
	out[1] = (mask & 2) ? 'G' : '-';
	out[2] = (mask & 4) ? 'B' : '-';
	out[3] = (mask & 8) ? 'A' : '-';
	out[4] = 0;
}

//	`ssfx_rain_setup` has exactly two writers, both in this file. Their timing
//	relative to the draw they configure differs and is deliberate, matching
//	R4's shipped ordering byte-for-byte: ps_ssfx_rain_2 is pushed AFTER the
//	falling-streak quads' Render() call (so that draw samples whatever the
//	previous write left resident, not this frame's value - a known R4 quirk,
//	not a bug, and not to be "fixed" here), while ps_ssfx_rain_3 is pushed
//	BEFORE the splash pass's draw. One write per logical draw family, each at
//	its historical position. The record reports configured and bound as two
//	separate fields so neither can be read as the other. `bound` is this
//	renderer's own last CPU-side write; whether the backend still has that
//	value resident at draw time is exactly the divergence the field exists to
//	expose, and is not asserted here.
struct SRainSetupBinding
{
	Fvector4 value{};
	LPCSTR source = "unwritten";
	u32 frame = 0;
};
SRainSetupBinding g_rain_setup;

void rain_setup_write(shared_str& name, const Fvector4& v, LPCSTR source)
{
	RCache.set_c(name, v);
	g_rain_setup.value = v;
	g_rain_setup.source = source;
	g_rain_setup.frame = Device.dwFrame;
}

//	Both renderers call Environment().RenderLast() more than once per frame
//	(R4: CRenderTarget::phase_combine and CRender::render_forward; R5: the two
//	matching calls in CRender::Render), and the point of the route record is
//	that those slots bind DIFFERENT targets. One shared deadline would always
//	report whichever slot ran first and silently hide the rest, so each slot
//	throttles on its own deadline and prints its own index. Bounded either way:
//	at most one line per slot per second.
enum { RAIN_ROUTE_SLOTS = 4 };

u32 rain_route_slot()
{
	static u32 s_frame = u32(-1);
	static u32 s_slot = 0;
	if (Device.dwFrame != s_frame)
	{
		s_frame = Device.dwFrame;
		s_slot = 0;
	}
	else if (s_slot + 1 < RAIN_ROUTE_SLOTS)
	{
		++s_slot;
	}
	return s_slot;
}

bool rain_throttled(u32& next)
{
	return RenderDebug::Throttled(next, 1000);
}

//	The pipeline half of the route: what the falling-streak pass samples and
//	what it is allowed to write. Recomputed at most once a second and emitted
//	only when the text changes, so a stable session prints this once.
void rain_report_pass_state(Shader* shader)
{
	if (!shader || !shader->E[0] || shader->E[0]->passes.empty() || !shader->E[0]->passes[0])
		return;
	SPass& P = *shader->E[0]->passes[0];
	if (!P.constants || !P.state)
		return;

	//	s_base's LOGICAL identity - the resource name the pass resolved, not a
	//	view pointer. "unbound" means the slot exists in the reflection but no
	//	texture reached it, which is itself the answer to "why is the streak
	//	solid".
	LPCSTR base_name = "no-such-constant";
	R_constant* c_base = P.constants->get("s_base");
	if (c_base)
	{
		base_name = "unbound";
		if (P.T)
			for (const auto& slot : *P.T)
				if (slot.first == u32(c_base->samp.index) && slot.second)
				{
					base_name = slot.second->cName.c_str();
					break;
				}
	}

	//	The sampler the streak pass actually resolves for smp_rtlinear, read
	//	back out of the blender's recorded state the same way the renderer's
	//	own state object builds it - not the shader's declared default.
	LPCSTR smp_min = "n/a", smp_mag = "n/a", smp_mip = "n/a";
	LPCSTR smp_u = "n/a", smp_v = "n/a", smp_w = "n/a";
	R_constant* c_smp = P.constants->get("smp_rtlinear");
#if RENDER == R_R4
	if (c_smp && u32(c_smp->samp.index) < D3D_COMMONSHADER_SAMPLER_SLOT_COUNT)
	{
		D3D_SAMPLER_DESC samplers[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
		bool used[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
		for (int i = 0; i < D3D_COMMONSHADER_SAMPLER_SLOT_COUNT; ++i)
		{
			used[i] = false;
			dx10StateUtils::ResetDescription(samplers[i]);
		}
		P.state->state_code.UpdateDesc(samplers, used, CTexture::rstPixel);
		const D3D_SAMPLER_DESC& S = samplers[c_smp->samp.index];
		smp_min = rain_filter_tap(u32(S.Filter), 0x10);
		smp_mag = rain_filter_tap(u32(S.Filter), 0x04);
		smp_mip = rain_filter_tap(u32(S.Filter), 0x01);
		smp_u = rain_address_name(u32(S.AddressU));
		smp_v = rain_address_name(u32(S.AddressV));
		smp_w = rain_address_name(u32(S.AddressW));
	}
#else
	if (c_smp && u32(c_smp->samp.index) < R5_MAX_SAMPLER_SLOTS)
	{
		VK_SamplerDesc samplers[R5_MAX_SAMPLER_SLOTS];
		bool used[R5_MAX_SAMPLER_SLOTS];
		for (int i = 0; i < R5_MAX_SAMPLER_SLOTS; ++i)
			used[i] = false;
		P.state->state_code.UpdateDesc(samplers, used, CTexture::rstPixel);
		const VK_SamplerDesc& S = samplers[c_smp->samp.index];
		smp_min = rain_filter_tap(S.filter, 0x10);
		smp_mag = rain_filter_tap(S.filter, 0x04);
		smp_mip = rain_filter_tap(S.filter, 0x01);
		smp_u = rain_address_name(S.addressU);
		smp_v = rain_address_name(S.addressV);
		smp_w = rain_address_name(S.addressW);
	}
#endif

	//	Attachment 2 is the motion-vector slot in both forward sets (R4:
	//	u_setrt(rt_Generic_0, rt_Heat, rt_ssfx_motion_vectors, ...)), so its
	//	write mask decides whether a rain streak leaves a velocity behind for
	//	TAA to smear along. The blend factors are pass-wide on both renderers -
	//	SimulatorStates writes one token set to every attachment and varies
	//	only the masks.
	string16 mask_text;
	LPCSTR blend_on = "?";
	LPCSTR src_rgb = "?", dst_rgb = "?", op_rgb = "?";
	LPCSTR src_a = "?", dst_a = "?", op_a = "?";
#if RENDER == R_R4
	D3D_BLEND_DESC blend;
	dx10StateUtils::ResetDescription(blend);
	P.state->state_code.UpdateDesc(blend);
	const auto& RT2 = blend.RenderTarget[2];
	rain_write_mask_text(u32(RT2.RenderTargetWriteMask), mask_text);
	blend_on = RT2.BlendEnable ? "on" : "off";
	src_rgb = rain_blend_name(u32(RT2.SrcBlend));
	dst_rgb = rain_blend_name(u32(RT2.DestBlend));
	op_rgb = rain_blend_op_name(u32(RT2.BlendOp));
	src_a = rain_blend_name(u32(RT2.SrcBlendAlpha));
	dst_a = rain_blend_name(u32(RT2.DestBlendAlpha));
	op_a = rain_blend_op_name(u32(RT2.BlendOpAlpha));
	LPCSTR independent = blend.IndependentBlendEnable ? "yes" : "no";
#else
	if (!P.state->state)
		return;
	const vkState& S = *P.state->state;
	rain_write_mask_text(S.write_mask[2], mask_text);
	blend_on = S.blend_enable ? "on" : "off";
	src_rgb = rain_blend_name(S.blend_src);
	dst_rgb = rain_blend_name(S.blend_dst);
	op_rgb = rain_blend_op_name(S.blend_op);
	src_a = rain_blend_name(S.blend_src_a);
	dst_a = rain_blend_name(S.blend_dst_a);
	op_a = rain_blend_op_name(S.blend_op_a);
#endif

	string1024 body;
	xr_sprintf(body, sizeof(body),
	    RAIN_TOPIC "rain pass: s_base \"%s\" | smp_rtlinear min %s mag %s mip %s addr %s/%s/%s"
	    " | rt2 mask %s blend %s src_rgb %s dst_rgb %s op_rgb %s src_a %s dst_a %s op_a %s"
#if RENDER == R_R4
	    " | dx independent_blend %s"
#endif
	    ,
	    base_name, smp_min, smp_mag, smp_mip, smp_u, smp_v, smp_w,
	    mask_text, blend_on, src_rgb, dst_rgb, op_rgb, src_a, dst_a, op_a
#if RENDER == R_R4
	    , independent
#endif
	);

	//	On change only. The pass is rebuilt on a shader reload or a resolution
	//	change and can genuinely differ afterwards; an unchanged session says
	//	this once and never again.
	static string1024 s_last = "";
	if (0 == xr_strcmp(s_last, body))
		return;
	xr_strcpy(s_last, sizeof(s_last), body);
	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly, "%s", body);
}

#if defined(USE_VK)
//	---------------------------------------------------------------------
//	Shadow-vs-upload probe for the falling-streak draw. R5 only: it is the only
//	renderer here whose constants take a second hop after the CPU write.
//
//	`ssfx_rain_setup` reaches the streak shader through three stages - the
//	console cvar the CPU wrote (ps_ssfx_rain_2 for this draw), the per-stage CPU
//	shadow set_c wrote it into, and the dynamic-ring slice CBackend::Render
//	copied that shadow into and pointed this draw's descriptor at. A wrong
//	streak alpha or brightness looks identical whichever stage lost the value,
//	and nothing else in the log separates them. Three readings of the SAME
//	float4, taken around the SAME draw, do:
//		cfg    != shadow  ->  the constant cache's write path - offset, class,
//		                      block decode, or a later writer to those bytes.
//		shadow != upload  ->  the upload/ring boundary - wrong slice, wrong
//		                      buffer, short copy, slice reused under the draw.
//		all three equal   ->  neither; the search moves past the constant.
//
//	`pre` is sampled with the draw's constants set and nothing submitted yet -
//	the shadow exactly as this draw is about to publish it. `post` is sampled
//	the instant Render returns, when RingOffset/RingBuffer/RingSize name the
//	slice this draw's descriptor bound: vkDraw.cpp fills its dc.buffers entry
//	from those same three and then MarkDrawn()s the shadow, and no other draw
//	runs between the two samples.
//
//	Identity is DrawStatsVK.draws, which is monotonic for the run and advances
//	only alongside a successful submission. Its before/after delta is what
//	proves the record belongs to THIS draw rather than to whichever earlier draw
//	last left an offset cached in this shadow, and a delta other than one is
//	reported rather than hidden - a streak draw dropped by PrepareDrawVK is
//	itself the finding.
R_constant* g_rain_cprobe_c = nullptr;
VK_ConstantProbe g_rain_cprobe_pre;
VK_ConstantProbe g_rain_cprobe_post;
u32 g_rain_cprobe_next = 0;

//	Exact equality over the lanes the reflected class actually covers. Byte
//	compare, not epsilon: the question is whether the same bytes arrived, and a
//	tolerance would hide precisely the single-bit corruption this record exists
//	to catch. Lanes past `lanes` are the block's NEXT member and must not count.
LPCSTR rain_lanes_verdict(const Fvector4& a, const Fvector4& b, u32 lanes)
{
	return (0 == memcmp(&a.x, &b.x, lanes * sizeof(float))) ? "same" : "DIFFER";
}

void rain_report_constants(u32 draws_before, const Fvector4& configured)
{
	const VK_ConstantProbe& pre = g_rain_cprobe_pre;
	const VK_ConstantProbe& post = g_rain_cprobe_post;
	const u32 draws_after = DrawStatsVK.draws;
	LPCSTR submitted = (draws_after == draws_before + 1) ? "yes" : "no";

	//	No block/offset to read means there is nothing to compare. Say which of
	//	the two reasons it was, rather than printing zeroes that read like a
	//	constant whose value is zero.
	if (!pre.found)
	{
		RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    RAIN_TOPIC "rain constants: frame %u draw #%u submitted %s | \"ssfx_rain_setup\" %s"
		    " - nothing to compare (destination %08x)",
		    Device.dwFrame, draws_after, submitted,
		    g_rain_cprobe_c ? "carries no pixel-stage block/offset" : "absent from the bound reflection",
		    g_rain_cprobe_c ? g_rain_cprobe_c->destination : 0u);
		return;
	}

	const u32 lanes = pre.bytes / u32(sizeof(float));
	RendererLog(ELogCategory::Debug, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    RAIN_TOPIC "rain constants: frame %u draw #%u submitted %s | \"%s\" ps block %u off %u bytes %u"
	    " | cfg (%.6f %.6f %.6f %.6f)"
	    " | shadow cap %u active %u changed %s direct %s (%.6f %.6f %.6f %.6f)"
	    " | upload %s off %u size %u frame %u (%.6f %.6f %.6f %.6f)"
	    " | reupload %s | cfg vs shadow %s | shadow vs upload %s | shadow across draw %s",
	    Device.dwFrame, draws_after, submitted,
	    g_rain_cprobe_c->name.c_str(), pre.block, pre.offset, pre.bytes,
	    configured.x, configured.y, configured.z, configured.w,
	    pre.shadow_capacity, pre.shadow_active,
	    pre.shadow_changed ? "yes" : "no", pre.shadow_ring_direct ? "yes" : "no",
	    pre.shadow_value.x, pre.shadow_value.y, pre.shadow_value.z, pre.shadow_value.w,
	    post.where, post.ring_offset, post.ring_size, post.ring_frame,
	    post.ring_value.x, post.ring_value.y, post.ring_value.z, post.ring_value.w,
	    //	Whether this draw took a fresh slice or bound the one an earlier
	    //	draw this frame already wrote - the two have different suspects.
	    (post.ring_offset != pre.ring_offset || post.ring_frame != pre.ring_frame) ? "yes" : "no",
	    rain_lanes_verdict(configured, pre.shadow_value, lanes),
	    post.ring_read ? rain_lanes_verdict(pre.shadow_value, post.ring_value, lanes) : "unread",
	    //	The draw path is allowed to pull a ring-direct block back into the
	    //	shadow (SyncFromRing), so "shadow across draw" says whether the
	    //	pre-draw reading above is still the shadow's content afterwards.
	    post.found ? rain_lanes_verdict(pre.shadow_value, post.shadow_value, lanes) : "unread");
}
#endif // defined(USE_VK)
} // namespace

#endif // RENDER == R_R4 || defined(USE_VK)

//	Warning: duplicated in rain.cpp
static const int max_desired_items = 2500;
static const float source_radius = 15;//12.5f;
static const float source_offset = 20.f; // 40
static const float max_distance = source_offset * 1.5f; //1.25f;
static const float sink_offset = -(max_distance - source_offset);
static const float drop_length = 5.f;
static const float drop_width = 0.30f;
static const float drop_angle = 3.0f;
static const float drop_max_angle = deg2rad(35.f); //10
static const float drop_max_wind_vel = 20.0f;
static const float drop_speed_min = 40.f;
static const float drop_speed_max = 80.f;

const int max_particles = 1000;
const int particles_cache = 400;
const float particles_time = .3f;

xr_atomic_u32 current_items;
extern float r_rain_exp;
extern float r_rain_k;
dxRainRender::dxRainRender()
{
	current_items = 0;

	IReader* F = FS.r_open("$game_meshes$", "dm\\rain.dm");
	VERIFY3(F, "Can't open file.", "dm\\rain.dm");

	DM_Drop = ::RImplementation.model_CreateDM(F);

	//
	SH_Rain.create("effects\\rain", "fx\\fx_rain");
	hGeom_Rain.create(FVF::F_LIT, RCache.Vertex.Buffer(), RCache.QuadIB);
	hGeom_Drops.create(D3DFVF_XYZ | D3DFVF_DIFFUSE | D3DFVF_TEX1, RCache.Vertex.Buffer(), RCache.Index.Buffer());

	//	Capability-gated splash shader: o.ssfx_rain probes FS.exist(r3\
	//	effects_rain_splash.ps) identically for R4 and R5 (r4.cpp:478/
	//	r5_stubs.cpp:287), and ref_shader::create is the shared cross-
	//	renderer shader-load API - nothing DX11-only here. DX11-only was an
	//	ifdef omission.
#if defined(USE_DX11) || defined(USE_VK)
	if (RImplementation.o.ssfx_rain)
		SH_Splash.create("effects\\rain_splash", "fx\\fx_rain");
#endif

	FS.r_close(F);
}

dxRainRender::~dxRainRender()
{
	::RImplementation.model_Delete(DM_Drop);
}

void dxRainRender::Copy(IRainRender& _in)
{
	*this = *(dxRainRender*)&_in;
}

#include "../../xrEngine/iGame_persistent.h"

void dxRainRender::Render(CEffect_Rain& owner)
{
	float factor = g_pGamePersistent->Environment().CurrentEnv->rain_density;
	if (factor < EPS_L) return;
    factor = _powf(factor, r_rain_exp);

	float _drop_len = drop_length;
	float _drop_width = drop_width;
	float _drop_speed = 1.0f;
	ref_shader& _splash_SH = DM_Drop->shader;
	static shared_str s_shader_setup = "ssfx_rain_setup";

	int rain_max_particles = max_desired_items;
	float rain_radius = source_radius;

	//	SSS Rain shader is available - same o.ssfx_rain flag/by-name globals
	//	as the SH_Splash gate above; DX11-only was an ifdef omission, not an
	//	R4 mechanism VK cannot reach (ps_ssfx_rain_1/ps_ssfx_rain_drops_setup
	//	are plain shared Fvector4 cvars, xrRender_console.cpp).
#if defined(USE_DX11) || defined(USE_VK)
	if (RImplementation.o.ssfx_rain)
	{
		_drop_len = ps_ssfx_rain_1.x;
		_drop_width = ps_ssfx_rain_1.y;
		_drop_speed = ps_ssfx_rain_1.z;
		_splash_SH = SH_Splash;
		rain_max_particles = ps_ssfx_rain_drops_setup.x;
		rain_radius = ps_ssfx_rain_drops_setup.y;
	}
#endif

	u32 desired_items = iFloor(0.01f * (1.f + factor * r_rain_k) * float(rain_max_particles));
	u32 render_items = _min(desired_items, (u32)owner.items.size());
	if (!render_items)
		return;

	// Get to the desired items
	u32 local_current = current_items.load(std::memory_order_relaxed);
	if (local_current < desired_items)
	{
		u32 delta = desired_items - local_current;
		current_items.fetch_add(delta, std::memory_order_relaxed);
	}	

	// visual
	float factor_visual = factor / 2.f + .5f;
	Fvector3 f_rain_color = g_pGamePersistent->Environment().CurrentEnv->rain_color;
	u32 u_rain_color = color_rgba_f(f_rain_color.x, f_rain_color.y, f_rain_color.z, factor_visual);

	// perform update
	u32 vOffset;
	FVF::LIT* verts = (FVF::LIT *)RCache.Vertex.Lock(render_items * 4, hGeom_Rain->vb_stride, vOffset);
	FVF::LIT* start = verts;
	const Fvector& vEye = Device.vCameraPosition;
	u32 rendered_items = 0;

	//	Rain projection probe, gated by whichever debug switch this renderer
	//	owns (-dxdebug on every renderer). The falling-rain streak looks
	//	thin and diagonal from one heading and broad and vertical from another,
	//	and the two candidate homes for that are on opposite sides of the
	//	CPU/GPU line: the billboard basis built below (lineTop = camDir x lineD,
	//	deliberately NOT normalized, so |lineTop| = sin(angle between them) and
	//	the quad genuinely narrows as the drop direction turns toward the view
	//	axis) is shared verbatim by R4 and R5, while the transform that turns it
	//	into pixels is not. So: project one representative drawn streak on the
	//	CPU, with the identity world the draw below sets (m_wvp == Device.
	//	mFullTransform then), and log its screen footprint. Identical numbers
	//	from both renderers put the fault in the GPU transform; numbers that
	//	already differ CPU-side put it in this shared geometry.
	//
	//	CPU-side only, and by itself it cannot see past the draw - that is what
	//	the "rain route" and "rain pass" records after the draw are for.
	//
	//	One line a second, one streak, no allocation and no readback. With the
	//	flag off the loop pays a single bool test per drop.
	static u32 s_proj_next = 0;
	const bool renderer_debug = rain_debug_enabled();
	const bool proj_probe = renderer_debug && Device.dwTimeGlobal >= s_proj_next;
	bool proj_have = false;
	Fvector proj_camDir{}, proj_lineD{};
	float proj_topMag = 0.f, proj_px_w_top = 0.f, proj_px_w_bottom = 0.f, proj_px_len = 0.f;
	const Fmatrix& proj_xf = Device.mFullTransform;
	const float proj_vw = float(Device.dwWidth), proj_vh = float(Device.dwHeight);
	//	Clip -> NDC -> pixels, with the w guard the engine's own
	//	Fmatrix::transform(Fvector4,Fvector3) helper does not have: a corner at
	//	or behind the eye plane disqualifies the streak instead of producing a
	//	number.
	auto proj_px = [&](const Fvector& p, Fvector2& out) -> bool
	{
		Fvector4 hp;
		hp.set(p.x, p.y, p.z, 1.f);
		Fvector4 c;
		proj_xf.transform(c, hp);
		if (c.w < 1e-4f) return false;
		const float inv = 1.f / c.w;
		out.set((c.x * inv * .5f + .5f) * proj_vw, (.5f - c.y * inv * .5f) * proj_vh);
		return _valid(out.x) && _valid(out.y);
	};
	for (CEffect_Rain::Item& one : owner.items)
	{
		// Build line
		Fvector& pos_head = one.P;
		Fvector pos_trail;
		pos_trail.mad(pos_head, one.D, -_drop_len * factor_visual);

		// Culling
		Fvector sC, lineD;
		float sR;
		sC.sub(pos_head, pos_trail);
		lineD.normalize(sC);
		sC.mul(.5f);
		sR = sC.magnitude();
		sC.add(pos_trail);
		if (!::Render->ViewBase.testSphere_dirty(sC, sR)) continue;

		static Fvector2 UV[2][4] = {
			{{0, 1}, {0, 0}, {1, 1}, {1, 0}},
			{{1, 0}, {1, 1}, {0, 0}, {0, 1}}
		};

		// Everything OK - build vertices
		Fvector P, lineTop, camDir;
		camDir.sub(sC, vEye);
		camDir.normalize();
		lineTop.crossproduct(camDir, lineD);
		float w = _drop_width;
		u32 s = one.uv_set;
		P.mad(pos_trail, lineTop, -w);
		verts->set(P, u_rain_color, UV[s][0].x, UV[s][0].y);
		verts++;
		P.mad(pos_trail, lineTop, w);
		verts->set(P, u_rain_color, UV[s][1].x, UV[s][1].y);
		verts++;
		P.mad(pos_head, lineTop, -w);
		verts->set(P, u_rain_color, UV[s][2].x, UV[s][2].y);
		verts++;
		P.mad(pos_head, lineTop, w);
		verts->set(P, u_rain_color, UV[s][3].x, UV[s][3].y);
		verts++;

		//	Same four corners just written, recomputed with the same operands
		//	and the same ops - the vertex buffer is write-combined memory and
		//	must not be read back. Nothing here touches `verts` or any state.
		if (proj_probe && !proj_have)
		{
			Fvector c_t0, c_t1, c_h0, c_h1;
			c_t0.mad(pos_trail, lineTop, -w);
			c_t1.mad(pos_trail, lineTop, w);
			c_h0.mad(pos_head, lineTop, -w);
			c_h1.mad(pos_head, lineTop, w);
			Fvector2 p_t0, p_t1, p_h0, p_h1;
			if (proj_px(c_t0, p_t0) && proj_px(c_t1, p_t1) && proj_px(c_h0, p_h0) && proj_px(c_h1, p_h1))
			{
				Fvector2 mid_t, mid_h;
				mid_t.set(.5f * (p_t0.x + p_t1.x), .5f * (p_t0.y + p_t1.y));
				mid_h.set(.5f * (p_h0.x + p_h1.x), .5f * (p_h0.y + p_h1.y));
				//	Representative means on screen: a streak whose centre is
				//	off the viewport says nothing about what the user sees.
				const float cx = .5f * (mid_t.x + mid_h.x), cy = .5f * (mid_t.y + mid_h.y);
				if (cx >= 0.f && cx <= proj_vw && cy >= 0.f && cy <= proj_vh)
				{
					proj_camDir = camDir;
					proj_lineD = lineD;
					proj_topMag = lineTop.magnitude();
					proj_px_w_bottom = p_t0.distance_to(p_t1);
					proj_px_w_top = p_h0.distance_to(p_h1);
					proj_px_len = mid_t.distance_to(mid_h);
					proj_have = true;
				}
			}
		}

		if (++rendered_items >= render_items)
			break;
	}
	u32 vCount = (u32)(verts - start);
	RCache.Vertex.Unlock(vCount, hGeom_Rain->vb_stride);

	// Render if needed
	if (vCount)
	{
		//HW.pDevice->SetRenderState	(D3DRS_CULLMODE,D3DCULL_NONE);
		RCache.set_CullMode(CULL_NONE);
		RCache.set_xform_world(Fidentity);
		RCache.set_Shader(SH_Rain);
		RCache.set_Geometry(hGeom_Rain);

#if defined(USE_VK)
		//	Bracket the streak draw with the shadow-vs-upload probe: at most one
		//	record a second, everything about it - both halves, the comparison
		//	and the wording - in rain_report_constants above. A normal launch
		//	pays one RenderDebug::Enabled test here and nothing else.
		const bool cprobe = RenderDebug::Enabled() && rain_throttled(g_rain_cprobe_next);
		u32 cprobe_draws = 0;
		if (cprobe)
		{
			//	The bound reflection's own R_constant - the very one the set_c
			//	above wrote through - so the probe and the write cannot end up
			//	describing different storage.
			g_rain_cprobe_c = RCache.get_c(s_shader_setup);
			vk_probe_constant(g_rain_cprobe_c, R_constants::BT_PixelBuffer, g_rain_cprobe_pre);
			cprobe_draws = DrawStatsVK.draws;
		}
#endif

		RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, vCount, 0, vCount / 2);

#if defined(USE_VK)
		//	First statement after the draw: RingOffset/RingBuffer/RingSize still
		//	name the slice this draw's descriptor bound, and nothing has had the
		//	chance to re-upload the block over it.
		if (cprobe)
		{
			vk_probe_constant(g_rain_cprobe_c, R_constants::BT_PixelBuffer, g_rain_cprobe_post);
			rain_report_constants(cprobe_draws, ps_ssfx_rain_2);
		}
#endif

#if RENDER == R_R4 || defined(USE_VK)
		//	The route record: everything the CPU projection probe above cannot
		//	see, sampled with the streak draw's own bindings still in place.
		//	This is the boundary where the two renderers stop agreeing - the
		//	quad geometry is shared, the target it lands on and whether that
		//	image reaches SSFX TAA is not.
		if (renderer_debug)
		{
			const u32 slot = rain_route_slot();
			static u32 s_route_next[RAIN_ROUTE_SLOTS] = {};
			if (rain_throttled(s_route_next[slot]))
			{
				CRenderTarget& T = *RImplementation.Target;
				ID3DRenderTargetView* bound = RCache.get_RT();
				ID3DRenderTargetView* taa_cur = rain_taa_current_rt();
				CRT* mv = rain_motion_vector_rt();
				RendererLog(ELogCategory::Debug, ELogSeverity::Info,
				    ERendererLogVisibility::DedicatedOnly,
				    RAIN_TOPIC "rain route: slot %u | target %s | mv %s fmt %u"
				    " | into taa %s | taa ready %s failed %s gate %s"
				    " | taa cur %s | taa hist %s"
				    " | rain_setup cfg (%.3f %.3f %.3f %.3f) bound (%.3f %.3f %.3f %.3f) src %s age %u"
#if defined(USE_VK)
				    " | vk history_valid %s"
#endif
				    ,
				    slot,
				    rain_rt_name(bound),
				    mv ? "present" : "absent", mv ? u32(mv->fmt) : 0u,
				    (bound && bound == taa_cur) ? "yes" : "no",
				    T.SsfxTaaReady() ? "yes" : "no",
				    T.SsfxTaaFailed() ? "yes" : "no",
				    (RImplementation.o.ssfx_taa && ps_ssfx_taa.x > 0.f) ? "on" : "off",
				    rain_rt_name(taa_cur),
#if RENDER == R_R4
				    "rt_ssfx_taa_pv_frame",
#else
				    "rt_prev_color",
#endif
				    ps_ssfx_rain_2.x, ps_ssfx_rain_2.y, ps_ssfx_rain_2.z, ps_ssfx_rain_2.w,
				    g_rain_setup.value.x, g_rain_setup.value.y, g_rain_setup.value.z,
				    g_rain_setup.value.w, g_rain_setup.source,
				    Device.dwFrame - g_rain_setup.frame
#if defined(USE_VK)
				    , RImplementation.m_history_valid ? "yes" : "no"
#endif
				);
				rain_report_pass_state(&*SH_Rain);
			}
		}
#endif

		//HW.pDevice->SetRenderState	(D3DRS_CULLMODE,D3DCULL_CCW);
		RCache.set_CullMode(CULL_CCW);
		// Alpha, Brigthness, Refraction, Reflection
#if RENDER == R_R4 || defined(USE_VK)
		rain_setup_write(s_shader_setup, ps_ssfx_rain_2, "rain_2");
#else
		RCache.set_c(s_shader_setup, ps_ssfx_rain_2);
#endif
	}

	//	Only after the draw, and only when a streak was actually captured: a
	//	frame with rain entirely off-screen retries next frame rather than
	//	burning the once-a-second slot on nothing. Identical field order and
	//	wording on both renderers - one grep over an R4 log and an R5 log
	//	compares them line for line.
	if (proj_have)
	{
		s_proj_next = Device.dwTimeGlobal + 1000;
		//	camFwd is the camera heading the user actually changes (the "side
		//	view vs forward view" the report exists to correlate); camDir is
		//	this streak's own eye->centre vector, the billboard's real input.
		xrLogger::EnqueueRenderer(ELogCategory::Debug, ELogSeverity::Info,
		    ERendererLogVisibility::DedicatedOnly,
		    FormatString(
#if RENDER == R_R4 || defined(USE_VK)
		    RAIN_TOPIC
#endif
		    "rain projection: camFwd (%.4f %.4f %.4f) camDir (%.4f %.4f %.4f) lineD (%.4f %.4f %.4f) |lineTop| %.4f | in width %.4f length %.4f | px width top %.3f bottom %.3f | px length %.3f | viewport %ux%u",
		    Device.vCameraDirection.x, Device.vCameraDirection.y, Device.vCameraDirection.z,
		    proj_camDir.x, proj_camDir.y, proj_camDir.z,
		    proj_lineD.x, proj_lineD.y, proj_lineD.z,
		    proj_topMag, _drop_width, _drop_len * factor_visual,
		    proj_px_w_top, proj_px_w_bottom, proj_px_len,
		    Device.dwWidth, Device.dwHeight).c_str());
	}

	// Particles
	CEffect_Rain::Particle* P = owner.particle_active;
	if (0 == P) return;

	{
		float dt = Device.fTimeDelta;
		_IndexStream& _IS = RCache.Index;
		RCache.set_Shader(_splash_SH);
		// Alpha, Refraction
#if RENDER == R_R4 || defined(USE_VK)
		rain_setup_write(s_shader_setup, ps_ssfx_rain_3, "rain_3");
#else
		RCache.set_c(s_shader_setup, ps_ssfx_rain_3);
#endif

		Fmatrix mXform, mScale;
		int pcount = 0;
		u32 v_offset, i_offset;
		u32 vCount_Lock = particles_cache * DM_Drop->number_vertices;
		u32 iCount_Lock = particles_cache * DM_Drop->number_indices;
		IRender_DetailModel::fvfVertexOut* v_ptr = (IRender_DetailModel::fvfVertexOut*)RCache.Vertex.Lock(vCount_Lock,
		                                                                                                  hGeom_Drops->
		                                                                                                  vb_stride,
		                                                                                                  v_offset);
		u16* i_ptr = _IS.Lock(iCount_Lock, i_offset);
		while (P)
		{
			CEffect_Rain::Particle* next = P->next;

			// Update
			// P can be zero sometimes and it crashes
			P->time -= dt;
			if (P->time < 0)
			{
				owner.p_free(P);
				P = next;
				continue;
			}

			// Render
			if (::Render->ViewBase.testSphere_dirty(P->bounds.P, P->bounds.R))
			{
				// Build matrix
				float scale = P->time / particles_time;
				mScale.scale(scale, scale, scale);
				mXform.mul_43(P->mXForm, mScale);

				// XForm verts
				DM_Drop->transfer(mXform, v_ptr, u_rain_color, i_ptr, pcount * DM_Drop->number_vertices);
				v_ptr += DM_Drop->number_vertices;
				i_ptr += DM_Drop->number_indices;
				pcount ++;

				if (pcount >= particles_cache)
				{
					// flush
					u32 dwNumPrimitives = iCount_Lock / 3;
					RCache.Vertex.Unlock(vCount_Lock, hGeom_Drops->vb_stride);
					_IS.Unlock(iCount_Lock);
					RCache.set_Geometry(hGeom_Drops);
					RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, vCount_Lock, i_offset, dwNumPrimitives);

					v_ptr = (IRender_DetailModel::fvfVertexOut*)RCache.Vertex.Lock(vCount_Lock, hGeom_Drops->vb_stride,
					                                                               v_offset);
					i_ptr = _IS.Lock(iCount_Lock, i_offset);

					pcount = 0;
				}
			}

			P = next;
		}

		// Flush if needed
		vCount_Lock = pcount * DM_Drop->number_vertices;
		iCount_Lock = pcount * DM_Drop->number_indices;
		u32 dwNumPrimitives = iCount_Lock / 3;
		RCache.Vertex.Unlock(vCount_Lock, hGeom_Drops->vb_stride);
		_IS.Unlock(iCount_Lock);
		if (pcount)
		{
			RCache.set_Geometry(hGeom_Drops);
			RCache.Render(D3DPT_TRIANGLELIST, v_offset, 0, vCount_Lock, i_offset, dwNumPrimitives);
		}
	}
}

const Fsphere& dxRainRender::GetDropBounds() const
{
	return DM_Drop->bv_sphere;
}
