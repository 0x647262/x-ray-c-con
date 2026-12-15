//	r5_rendertarget.cpp - CRenderTarget: every render target the frame uses,
//	and every full-screen pass that is not a disk blender (composite,
//	luminance, light accumulation, AO, rain, bloom, sun shafts, combine_2,
//	post-process). All nine mount R4's own r3 bodies through the shader VFS -
//	r5_corpus_vs for the vertex half, r5_pp_corpus_compile for the pixel half
//	- and so do SMAA and the min/max shadow reduction. Every formula therefore
//	stays owned by the mounted file; this file owns only geometry, constants,
//	resources, samplers and state. The ONLY engine-authored HLSL left here is
//	infrastructure no mounted body covers: the SV_VertexID fullscreen-triangle
//	VS, the dxdebug G-buffer visualiser PS, and three copy/resize blits.
//	Anything added here keeps that split - if R4 loads a body for it, mount
//	the same name; never re-derive the formula in a C-string. Declarations in
//	r5_rendertarget.h.
//
//	Three rules for anything added here:
//
//	1. SCOPE DISCIPLINE. set_RT/set_ZB only STAGE a binding; the scope opens at
//	the first draw. So a clear armed with ClearNextOpen only happens if a draw
//	follows - a pass that draws nothing silently keeps the previous frame's
//	content and leaves the clear flags armed for whatever opens next. When a
//	target must be cleared regardless, call RCache.set_RT_apply() to open the
//	scope with no draw - phase_frame_begin's exposure-pool prime and
//	phase_accumulate do this, as does CRender::render_scene_smap after
//	phase_smap_begin has armed the cascade's clears. 2. Every pass binds ONE
//	colour target and explicitly nulls slots 1..3 via r5_set_single_RT. The
//	attachment count is part of the pipeline key, so a slot left over from the
//	previous phase builds a pipeline that disagrees with the scope - a
//	validation error, not a dim frame. 3. Bind textures and samplers at
//	REFLECTED indices, never guessed registers, and program samplers at the
//	SAMPLER constant's index (the draw path looks them up that way) rather than
//	the texture constant's.
//
//	Every subsystem here latches its init failure and degrades to an identity
//	(absent AO reads 1.0, absent bloom adds 0, absent metering falls back to
//	middlegray). Keep that: a failed pass must cost its own effect, never the
//	frame.

#include "stdafx.h"

//	For dxEnvDescriptorMixerRender: the composite reads the weather blend's two
//	sky cubes straight off the mixer, the same way r4_rendertarget_phase_combine
//	does, so the ambient term carries the sky's own direction and colour.
#include "../xrRender/dxEnvironmentRender.h"
#include "r5.h"
#include "../xrRender/FBasicVisual.h"
#include "r5_rendertarget.h"
//	FVF::TL / FVF::F_TL - the "already transformed" vertex R4 feeds every
//	mounted full-screen stub.vs through (its g_combine, r4_rendertarget.cpp).
//	Not reachable through any other header in this chain; r5_sectors.cpp and
//	r5_stubs.cpp include it explicitly for the same reason.
#include "../xrRender/FVF.h"
#include "../xrRender/ResourceManager.h"
//	The DEV macro, which on this build resolves to r5_resources() rather than
//	the D3D device-render instance. ssfxwater_final_init below needs it to ask
//	the resource manager whether a shader NAME is in the script library, and
//	ResourceManager.h above only declares the class.
#include "../xrRender/dxRenderDeviceRender.h"
//	CLight_R5::gi_generate's raycast against the level's static collision
//	model, same two headers r5_sectors.cpp's detectSector port already needed
//	for the identical g_pGameLevel->ObjectSpace/xrXRC pattern (see that file's
//	own include comment).
#include "../../xrEngine/xrLevel.h"
#include "../../xrCDB/xrCDB.h"
//	XRDX10SAMP_COMPARISONFILTER/COMPARISONFUNC - r5_set_sampler's neighbours
//	don't need them (plain samplers), but composite_init's smp_smap setup
//	does, and nothing else in this translation unit's include chain pulls
//	tss.h in (ResourceManager.h only reaches tss_def.h, which doesn't
//	declare these tokens).
#include "../xrRender/tss.h"
#include "../xrRenderVK/vkShaderCompiler.h"
//	VK_ShaderCache - corpus-PS helper (r5_pp_corpus_compile) caches the
//	compiled r3\<name>.ps the same way every embedded pass in this file already
//	caches through it via CRender::shader_compile; nothing before this port's
//	corpus route pulled it in directly.
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkRenderTarget.h"
#include "../xrRenderVK/vkDraw.h" // DrawStatsVK.draws, phase_occq's skipped-draw check
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkTexture.h"
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderPC_R4/r2_types.h"
//	R4 on this base dropped the TAA previous-frame copy (the upscaler keeps its own
//	history), so r2_types.h no longer names it. R5 still creates the target under
//	the same registry name its Phase 6 history consumers sample.
#ifndef r2_RT_ssfx_prev_frame
#define r2_RT_ssfx_prev_frame "$user$ssfx_prev_frame"
#endif
#include "r5_fluid.h" // r5_fluid_sim_shutdown() - CRenderTarget::Destroy() below
//	r5_build_shader_defines (corpus-PS helper needs the same engine define set
//	every embedded compile in this file already gets) and nothing else - the
//	rest of r5_stubs.h is CRenderDeviceRenderR5, which this file has no
//	business calling.
#include "r5_stubs.h"
#include "r5_corpus_shader.h"
//	R4's light-volume meshes, byte-for-byte: r4_rendertarget_accum_point_geom
//	/_spot_geom/_omnipart_geom feed these same three POD tables into
//	dx10BufferUtils as production geometry, and draw_volume picks between them
//	on L->flags.type. Already compiled into this project (xrRender_R5.vcxproj
//	lists all three.cpp for r5_debug_render's static meshes), so this is a new
//	consumer of existing files, not a new dependency.
#include "../xrRender/du_sphere.h"
#include "../xrRender/du_cone.h"
#include "../xrRender/du_sphere_part.h"
#include "../xrRenderDX10/dx10BufferUtils.h"

//	Each is defined beside the pass it retires, far below; Destroy() is written
//	ahead of all of them, so they are declared here.

//	Console-owned switches and the per-walk census counters the shadow passes
//	publish. Defined by the console and the renderer front end; declared here
//	because this translation unit only ever reads them.
extern int r__vk_light_scissor;
extern int r__vk_point_unshadowed;
extern int r__vk_sunshafts_debug;
extern u32 g_spot_smap_static_considered;
extern u32 g_spot_smap_static_draws;
extern u32 g_spot_smap_static_ssa_rejected;
extern u32 g_spot_smap_dynamic_considered;
extern u32 g_spot_smap_dynamic_draws;
extern bool g_spot_smap_detail_ran;
extern u32 g_point_smap_static_considered;
extern u32 g_point_smap_static_draws;
extern u32 g_point_smap_static_ssa_rejected;
extern bool g_point_smap_detail_ran;
//	4A-3: per-face point-light camera cull (r5.cpp) - the cvar, and the
//	-dxdebug window census this file's six-face loop feeds.
extern int r__vk_point_face_cull;
extern u32 g_point_face_cull_tested;
extern u32 g_point_face_cull_hits;
extern u32 g_point_light_cull_tested;
extern u32 g_point_light_cull_all;
extern u32 g_point_face_failed;
extern u32 g_point_light_cull_exempt;
//	4B-HWOCC-2 occlusion census (r5.cpp, declaration comment there has the
//	definitions): written by phase_occq and by phase_accumulate's two shadowed
//	render sites below. -dxdebug only.
extern u32 g_occq_faces_eligible;
extern u32 g_occq_faces_queried;
extern u32 g_occq_faces_exempt;
extern u32 g_occq_shadowed_rendered;
extern u32 g_occq_would_hide;
extern u32 g_occq_pop_resets;
extern u32 g_occq_gated_faces;
extern u32 g_occq_gated_lights;
//	B2-1's five-branch sector admission census - defined and incremented in
//	CRender::light_visible_from_sectors (r5_sectors.cpp); printed here
//	alongside the admitted/rejected line the sector gate's call site
//	already publishes, and reset each frame in this file's own admission
//	walk (phase_accumulate) so a stale count from a frame this gate never
//	ran cannot leak into the next print.
extern u32 g_sector_admission_trivial;
extern u32 g_sector_admission_seed_unresolved;
extern u32 g_sector_admission_walk_empty;
extern u32 g_sector_admission_visible;
extern u32 g_sector_admission_not_visible;
//	R4's same shared HDR10 console var (r4.cpp: o.dx11_hdr10 = !!ps_r4_hdr10_on).
//	R5 has no per-frame o.dx11_hdr10 mirror to read, so this reads the
//	console var directly, exactly as r5_stubs.cpp's screenshot guard already
//	does for the same reason.
extern int ps_r4_hdr10_on;

static void r5_composite_shutdown();
static void r5_scene_combine_shutdown();
static void r5_exposure_shutdown();
static void r5_spot_shadow_probe_shutdown();
static void r5_spot_map_stats_shutdown();
static void r5_vol_spot_shutdown();
static void r5_vol_lv_shutdown();
static void r5_volsun_shutdown();
static void r5_sunshafts_shutdown();
static void r5_sun_accum_shutdown();
static void r5_ppchain_shutdown();
static void r5_menu_distort_shutdown();
static void r5_ssfxao_shutdown();
static void r5_ssfxil_shutdown();
static void r5_ssfxbloom_shutdown();
static void r5_ssfxvolblur_shutdown();
static void r5_ssfxssr_shutdown();
static void r5_ssfxsss_shutdown();
static void r5_ssfxsssext_shutdown();
static s8 r5_ssfxsssext_slot_of(CLight_R5* light);
static void r5_ssfxwater_shutdown();
static void r5_ssfxfog_shutdown();
static void r5_ssfxmblur_shutdown();
static void r5_ssfxrain_shutdown();
static void r5_ssfxtaa_shutdown();
//	Stage-bypass bisect mask (xrRender_console.cpp) - bits SKIP restored SSFX
//	stages=ssr 2=il 4=blur 8=dof 16=sss_ext 32=gasmask. Used by several gates
//	in this file; declared once here, file scope.
extern int r__vkdebug_ssfx_mask;
extern Fvector4 ps_ssfx_ao_setup1;

//	Every pass in this file binds ONE colour target (or none, for the depth-only
//	shadow passes) and then explicitly nulls slots 1..3. The nulls are not
//	decoration: the PSO key carries the scope's attachment count, so a slot left
//	over from the previous phase would bake a pipeline that disagrees with the
//	scope vkCmdBeginRendering opens - a validation error, not a degraded frame.
//	One helper so the ladder cannot be written four-fifths correctly anywhere.
static void r5_set_single_RT(ID3DRenderTargetView* rt, ID3DDepthStencilView* zb)
{
	RCache.set_RT(rt, 0);
	RCache.set_RT(nullptr, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB(zb);
}

//	Same shape, two colour targets: R4's phase_combine_volumetric MRT
//	(rt_Generic_0 + rt_Generic_1, low+high). rt1 may be
//	null (bloom set unavailable, m_bloom_ok false), and the two callers
//	answer that differently: the volumetric-SUN pass owns an embedded body
//	and compiles a matching R5_NO_BLOOM single-output variant, while the
//	volumetric-SPOT combine draws the mounted r3\combine_volumetric.ps,
//	which is MRT-only - there its `high` output simply has no attachment to
//	land in (see vol_spot_init's section header).
static void r5_set_dual_RT(ID3DRenderTargetView* rt0, ID3DRenderTargetView* rt1, ID3DDepthStencilView* zb)
{
	RCache.set_RT(rt0, 0);
	RCache.set_RT(rt1, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB(zb);
}

//	Synchronization2 image barrier, the same shape vkRenderTarget.cpp uses. The
//	device is created with the feature required, not probed (vkHW.cpp:VK_HW::
//	CreateDevice refuses a device without it), so there is no v1 fallback path.
static void r5_barrier(VkCommandBuffer cmd, const VkImageMemoryBarrier2* b, u32 count)
{
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = count;
	di.pImageMemoryBarriers = b;
	vkCmdPipelineBarrier2(cmd, &di);
}

//	The shader-read<->transfer-src barrier pair the three -dxdebug readback
//	instruments (r5_exposure_readback, r5_spot_map_stats, r5_spot_shadow_probe,
//	below) each build verbatim around their own vkCmdCopyImageToBuffer.
//	to_transfer=TRUE issues the pre-copy barrier (FRAGMENT_SHADER/SHADER_READ
//	-> TRANSFER/TRANSFER_READ, SHADER_READ_ONLY_OPTIMAL ->
//	TRANSFER_SRC_OPTIMAL), FALSE issues the post-copy reverse. aspect is the
//	BARRIER's subresourceRange mask - a combined depth/stencil image must name
//	both aspects here even when the copy only reads depth (VUID-
//	VkImageMemoryBarrier2-image-03320) - so callers pass their own narrower
//	aspect to the copy separately.
static void r5_readback_barrier(VkCommandBuffer cmd, VkImage img, VkImageAspectFlags aspect, BOOL to_transfer)
{
	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	if (to_transfer)
	{
		b.srcStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
		b.srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
		b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	}
	else
	{
		b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
		b.srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
		b.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
		b.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
		b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
		b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
	}
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = img;
	b.subresourceRange = {aspect, 0, 1, 0, 1};
	r5_barrier(cmd, &b, 1);
}

//	R4's single screen-space quad stream: POSITIONT plus colour plus one
//	coordinate pair, over the shared dynamic vertex buffer and the shared quad
//	indices. ONE object, because R4 has one - a second declaration of the same
//	layout would only give two things to keep in step.
static ref_geom g_screen_geom;
//	The sunshafts stream: the same positions with no vertex colour, because
//	that family's mounted vertex body declares none.
static ref_geom g_screen_geom_kd;
static BOOL g_screen_geom_ready = FALSE;
static BOOL g_screen_geom_tried = FALSE;

//	The sunshafts stream's vertex, declared once beside the geometry that
//	carries it so the stride assertion below has something to measure.
struct R5ScreenVertexKD
{
	Fvector4 p;
	Fvector2 uv0;
};

static BOOL r5_screen_geom_ensure()
{
	if (g_screen_geom_tried)
		return g_screen_geom_ready;
	g_screen_geom_tried = TRUE;
	g_screen_geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
	const u32 fvf_kd = D3DFVF_XYZRHW | D3DFVF_TEX1 | D3DFVF_TEXCOORDSIZE2(0);
	g_screen_geom_kd.create(fvf_kd, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_screen_geom || !g_screen_geom_kd)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screen quad: geometry creation failed");
		return FALSE;
	}
	//	A stride disagreement between the declaration and the struct the fill
	//	writes shifts every vertex past the first, which reads as geometry in
	//	the wrong place rather than as an error.
	if (g_screen_geom->vb_stride != sizeof(FVF::TL) ||
	    g_screen_geom_kd->vb_stride != sizeof(R5ScreenVertexKD))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screen quad: declaration stride disagrees with the vertex it is filled from");
		return FALSE;
	}
	g_screen_geom_ready = TRUE;
	return TRUE;
}

//	Screen_res as the mounted stubs consume it: the extent the CALLER authored
//	its quad positions in. The stub maps position to clip space through this
//	value, so the two must agree or the quad lands at the wrong scale.
static void r5_stub_screen_res(float w, float h)
{
	RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
}

//	R4's four corners in R4's order, which the shared quad index buffer's
//	winding assumes. Positions are pixels in the authoring extent; the
//	coordinates are R4's own and are never derived here.
static void r5_screen_quad_draw(float w, float h, const Fvector2& p0, const Fvector2& p1,
                                u32 C, float z = EPS_S)
{
	u32 off = 0;
	const u32 stride = g_screen_geom.stride();
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, stride, off);
	pv->set(0.f, h, z, 1.f, C, p0.x, p1.y); ++pv;
	pv->set(0.f, 0.f, z, 1.f, C, p0.x, p0.y); ++pv;
	pv->set(w, h, z, 1.f, C, p1.x, p1.y); ++pv;
	pv->set(w, 0.f, z, 1.f, C, p1.x, p0.y);
	RCache.Vertex.Unlock(4, stride);
	r5_stub_screen_res(w, h);
	RCache.set_Geometry(g_screen_geom);
	RCache.Render(D3DPT_TRIANGLELIST, off, 0, 4, 0, 2);
}

//	The sunshafts variant. Its mounted body applies its own half-pixel offset,
//	so these corner positions are R4's literal values and stay unshifted here.
static void r5_screen_quad_draw_kd(float w, float h, const Fvector2& p0, const Fvector2& p1)
{
	u32 off = 0;
	const u32 stride = g_screen_geom_kd.stride();
	R5ScreenVertexKD* pv = (R5ScreenVertexKD*)RCache.Vertex.Lock(4, stride, off);
	pv->p.set(EPS, h + EPS, EPS, 1.f); pv->uv0.set(p0.x, p1.y); ++pv;
	pv->p.set(EPS, EPS, EPS, 1.f); pv->uv0.set(p0.x, p0.y); ++pv;
	pv->p.set(w + EPS, h + EPS, EPS, 1.f); pv->uv0.set(p1.x, p1.y); ++pv;
	pv->p.set(w + EPS, EPS, EPS, 1.f); pv->uv0.set(p1.x, p0.y);
	RCache.Vertex.Unlock(4, stride);
	r5_stub_screen_res(w, h);
	RCache.set_Geometry(g_screen_geom_kd);
	RCache.Render(D3DPT_TRIANGLELIST, off, 0, 4, 0, 2);
}

static void r5_screen_geom_destroy()
{
	g_screen_geom.destroy();
	g_screen_geom_kd.destroy();
	g_screen_geom_ready = FALSE;
	g_screen_geom_tried = FALSE;
}

//	The bind sequence every full-screen pass here issues before its draw, in the
//	order the backend wants it: blend/depth state, then the module, then the
//	constant table that module reflected, then the texture list whose slots came
//	out of that same reflection. Passes that need per-draw constants set them
//	after this and before Render, exactly as they did when it was four lines.
static void r5_set_pass(ID3DState* state, VkShaderModule ps, LPCSTR name,
                        R_constant_table* table, STextureList* tex)
{
	RCache.set_States(state);
	RCache.set_PS((ID3DPixelShader*)ps, name);
	RCache.set_Constants(table);
	RCache.set_Textures(tex);
}

//	The scope open for a full-screen pass that binds `dst` ALONE (stage it with
//	r5_set_single_RT first) and overwrites every pixel of it: DiscardNextOpen
//	(VK-08, vkHW.h's safe-use list) when that is provable right now, otherwise
//	the zero clear the pass always took. Either way `who` names the pass for
//	the per-pass table and the validation label - a scope that takes no
//	ClearNextOpen latch would otherwise open unnamed, so the discard arm names
//	it through SetPassName.
//
//	What makes the discard legal is checked here at runtime, not assumed:
//	  - the draw's viewport covers the whole target: the scope extent, or the
//	    reduced-viewport override this pass has in force (`vp_w`/`vp_h` when the
//	    caller is about to arm one, the live RCache override otherwise), which
//	    must equal the target's own extent;
//	  - no scissor is enabled, which would leave the rest of the target out of
//	    the draw;
//	  - `scale_one` is the caller's own ScaleFactor == 1.0f test for the AO/IL/
//	    SSR passes (their coordinate range is pre-divided by the factor).
//	The passes using this draw a vertex-id or full-device quad through a state
//	with blend, depth and stencil off, no depth attachment, the default RGBA
//	write mask, and a pixel body with no discard/clip, and none of them samples
//	the target it writes. Any check failing keeps the clear.
//
//	set_RT_apply opens the scope right here, which consumes the latch; the
//	TakeDiscardNextOpen after it drops a latch the open did not consume (the
//	staged set was already bound and open), so it can never leak onto the next
//	unrelated open.
static void r5_open_overwrite(const ref_rt& dst, LPCSTR who, BOOL scale_one = TRUE,
                              float vp_w = 0.f, float vp_h = 0.f)
{
	if (scale_one && FrameLoopVK.m_frame_valid && !!dst && dst->pRT && !RCache.m_scissor_enabled)
	{
		const VkExtent2D e = RenderTargetsVK.ExtentOf((VkImageView)dst->pRT);
		const Fvector2& ov = RCache.get_ViewportSizeOverride();
		if (!(vp_w > 0.f && vp_h > 0.f) && ov.x > 0.f && ov.y > 0.f)
		{
			vp_w = ov.x;
			vp_h = ov.y;
		}
		const BOOL full = (vp_w > 0.f && vp_h > 0.f)
			? (vp_w == float(e.width) && vp_h == float(e.height))
			: TRUE;
		if (full && e.width && e.height)
		{
			RenderScopeVK.SetPassName(who);
			FrameLoopVK.DiscardNextOpen();
			RCache.set_RT_apply();
			(void)FrameLoopVK.TakeDiscardNextOpen();
			return;
		}
	}
	RenderScopeVK.ClearNextOpen(who, 0.f);
}

//	The c_combine constants every accumulation pass reads, uploaded per pass
//	because they are TABLE-RELATIVE: RCache.set_c(LPCSTR,...) resolves the name
//	against whichever ctable is CURRENTLY BOUND and either silently no-ops or
//	lands in a foreign table when the consuming pass's own set_Constants has
//	not run yet. Call this immediately after the r5_set_pass that binds the
//	accumulation table the caller is about to Render with - never once ahead of
//	a loop that rebinds tables per light. Matches R4's own order:
//	RCache.set_Element binds the table FIRST, then per-light constants follow.
//	c_proj/m_inv_view reconstruct view-and world-space position from the
//	G-buffer. The other three arrived with the mounted lighting closure and are
//	read by the shared BRDF helpers rather than by the pass itself:
//	ssfx_lightsetup_1 - pbr_brdf_character.h's _ls, consumed by Lit_BRDF for
//	the specular intensity and the light-hue preservation weight. An all-zero
//	upload is NOT neutral: _ls reads it as "unset" and falls back to (1, 1), a
//	visibly different response from the shipped (0.35, 0.5). ssfx_florafixes_2
//	- common_brdf.h's SSS scatter strength and sun-tint weight, for the flora
//	arm of compute_lighting. L_sun_color - that same SSS reads the SUN colour
//	even inside a LOCAL light's accumulation pass (common_brdf.h tints the
//	scatter by SRGBToLinear(L_sun_color.rgb)). R4 PARITY: the shared binder
//	(Blender_Recorder_StandartBinding.cpp cl_sun0_color) hands every R2+
//	shader the RAW descriptor colour - the ps_r2_sun_lumscale adaptation
//	lives ONLY in Ldynamic_color (Light_DB's sun_adapted). Uploading the
//	adapted colour here was measured 2.17x too bright (RenderDoc
//	dx_sun_shaft_working vs vk_sun_shaft_bug, 2026-09-05: DX 0.4325, VK
//	0.9379), and SSS's SRGBToLinear turns that into ~5.5x on flora. The
//	m_bSUN gate and the black default stay: they guard the stale-ring case
//	below, not the scale. The .w is 0: no accumulation shader reads it.
static void r5_set_accum_recon_constants(const Fmatrix& inv_view)
{
	RCache.set_c("c_proj", 1.f / Device.mProject._11, 1.f / Device.mProject._22, 0.f, 0.f);
	RCache.set_c("m_inv_view", inv_view);
	extern Fvector4 ps_ssfx_lightsetup_1;
	extern Fvector4 ps_ssfx_florafixes_2;
	RCache.set_c("ssfx_lightsetup_1", ps_ssfx_lightsetup_1);
	RCache.set_c("ssfx_florafixes_2", ps_ssfx_florafixes_2);
	//	Always set, never conditionally skipped: a missing set_c leaves the
	//	PREVIOUS pass's block live in the constant ring, which is the stale-ring
	//	failure class this file's constants comment warns about - a frame with no
	//	CurrentEnv would otherwise tint flora SSS with whatever colour the last
	//	pass happened to leave there. Default is black, filled from the mixer
	//	when it exists.
	Fvector3 sun_c = {0.f, 0.f, 0.f};
	if (RImplementation.m_bSUN && g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
	{
		const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
		sun_c.set(E.sun_color.x, E.sun_color.y, E.sun_color.z);
	}
	RCache.set_c("L_sun_color", sun_c.x, sun_c.y, sun_c.z, 0.f);
}

//	Destroy-and-null, the shape every retire path in this file repeats. The null
//	matters as much as the destroy: a stale handle outlives the device, and the
//	next Create would hand it to a pipeline.
static void r5_destroy_module(VkShaderModule& m)
{
	if (m)
	{
		HWVK.DestroyShaderModule(m);
		m = VK_NULL_HANDLE;
	}
}

//	Release-and-null for the pass states this file builds with vkState::Create
//	(directly or through r5_pp_fixed_function_state/r5_ssfx_ao_il_state). Each
//	is solely owned by its g_* holder - none is ever handed to an SState or
//	copied to a second holder - so the holder's retire path is where it dies;
//	nulling alone leaked the vkState and its s_sampler_registry record on every
//	device recreate. The pipeline cache keys on the state's monotonic uid, so
//	pipelines built from a released state just become unreachable. UniqueVkState
//	does the release (vkState::Release) when the temporary goes out of scope.
static void r5_release_state(vkState*& s)
{
	UniqueVkState owner(s);
	s = nullptr;
}

//	The sampler recipe every full-screen pass here programs, always by
//	REFLECTED index and never by a guessed register: one filter on min and mag,
//	no mip chain (these are 1 render-target fetches, there is nothing to walk),
//	and the same address mode on U and V. Sites that also need W add that one
//	line themselves - it is the exception, and a defaulted ADDRESSW has cost
//	this project a run before, so it stays visible at the call site.
static void r5_set_sampler(SimulatorStates& code, u32 slot, u32 filter,
                           u32 addr = D3DTADDRESS_CLAMP)
{
	code.set_SAMP(slot, D3DSAMP_MINFILTER, filter);
	code.set_SAMP(slot, D3DSAMP_MAGFILTER, filter);
	code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	code.set_SAMP(slot, D3DSAMP_ADDRESSU, addr);
	code.set_SAMP(slot, D3DSAMP_ADDRESSV, addr);
}

//////////////////////////////////////////////////////////////////////////
//	Composite. Embedded source rather than a gamedata shader on purpose: this
//	pass has no r3 counterpart to borrow, and a debug view that needs a file
//	installed is a debug view that silently stops working.



static LPCSTR g_CompositeVS =
	"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
	"VSOut main(uint vid : SV_VertexID)\n"
	"{\n"
	"    VSOut o;\n"
	"    float2 p = float2((vid << 1) & 2, vid & 2);\n"
	"    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
	"    o.uv = float2(p.x, 1.0 - p.y);\n"
	"    return o;\n"
	"}\n";

//	THE ENGINE DIAGNOSTIC BODY. It reports buffer contents and nothing else.
//
//	Every packed quantity is decoded by the MOUNTED include closure, so a
//	modpack that repacks the G-buffer also owns how this pass reads it back.
//	Nothing here reproduces a lighting, fog, shadow or material response: a
//	mode that would need one reports UNAVAILABLE instead of a plausible
//	picture. Compiled only on a visualiser frame; no normal frame reaches it.
static LPCSTR g_SceneDebugPS =
	//	The G-buffer authority: the position/albedo/accumulator samplers, the
	//	point sampler, the decompression parameters, the written-by-geometry
	//	flag and the whole decode all arrive through this one line.
	"#include \"common.h\"\n"
	//	Targets with no corpus alias. The prefix keeps them outside every name
	//	an arbitrary mounted header may already declare.
	"Texture2D dbg_distort;\n"
	"Texture2D dbg_scene_depth;\n"
	"Texture2D dbg_smap_spot;\n"
	"Texture2D dbg_vol_spot;\n"
	"Texture2D dbg_occ;\n"
	"Texture2D dbg_ssfx_ao;\n"
	//	X = selected mode, y = 1 when the screen-space occlusion producers are
	//	the live arm this frame. Engine-owned names: no corpus constant is read
	//	or re-purposed by this pass.
	"cbuffer c_scene_debug\n"
	"{\n"
	"    float4 dbg_params;\n"
	"};\n"
	"struct DbgVSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
	//	Deliberately not a plausible buffer value: a coarse magenta hatch
	//	cannot be mistaken for data, so a retired mode reads as retired even in
	//	a screenshot with no log beside it.
	"float4 dbg_unavailable(float2 pos2d)\n"
	"{\n"
	"    float2 cell = floor(pos2d * (1.0 / 16.0));\n"
	"    float k = (frac((cell.x + cell.y) * 0.5) < 0.25) ? 0.0 : 1.0;\n"
	"    return float4(k, 0.0, k, 1.0);\n"
	"}\n"
	//	The MRT shape pairs with the offscreen scene-plus-high scope; the
	//	single-target shape with the direct-swapchain fallback. The high output
	//	is always zero so a visualiser frame never seeds bloom.
	"#ifdef R5_NO_BLOOM\n"
	"#define DBG_RET(c) return (c)\n"
	"#else\n"
	"struct DbgOut { float4 low : SV_Target0; float4 high : SV_Target1; };\n"
	"#define DBG_RET(c) { DbgOut o_; o_.low = (c); o_.high = float4(0.0, 0.0, 0.0, 0.0); return o_; }\n"
	"#endif\n"
	"#ifdef R5_NO_BLOOM\n"
	"float4 main(DbgVSOut i) : SV_Target\n"
	"#else\n"
	"DbgOut main(DbgVSOut i)\n"
	"#endif\n"
	"{\n"
	"    int mode = int(dbg_params.x + 0.5);\n"
	"    //  One mounted decode call covers every packed quantity reported\n"
	"    //  below - position, normal, hemi, material, albedo.\n"
	"    gbuffer_data gbd = gbuffer_load_data(i.uv, i.pos.xy);\n"
	"    switch (mode)\n"
	"    {\n"
	"    case 1:\n"
	"    {\n"
	"        //  Eye depth on a /100 ramp: near dark, far bright.\n"
	"        float d = saturate(gbd.P.z * 0.01);\n"
	"        DBG_RET(float4(d, d, d, 1.0));\n"
	"    }\n"
	"    case 2:\n"
	"        //  View-space normal, decoded by the mounted unpack.\n"
	"        DBG_RET(float4(gbd.N * 0.5 + 0.5, 1.0));\n"
	"    case 3:\n"
	"        DBG_RET(float4(gbd.C, 1.0));\n"
	"    case 4:\n"
	"    {\n"
	"        //  The corpus' own written-by-geometry flag: the sky leaves the\n"
	"        //  position target at its clear value and never sets it. GREEN\n"
	"        //  geometry, RED sky or unwritten.\n"
	"        float4 P = s_position.Sample(smp_nofilter, i.uv);\n"
	"        DBG_RET(((asuint(P.w) & MUST_BE_SET) == 0) ? float4(1.0, 0.0, 0.0, 1.0)\n"
	"                                                   : float4(0.0, 1.0, 0.0, 1.0));\n"
	"    }\n"
	"    case 5:\n"
	"    {\n"
	"        //  Whichever occlusion producer is live this frame, reported RAW.\n"
	"        //  No no-occlusion fallback: the lit path substitutes 1.0 for an\n"
	"        //  empty target to avoid a black frame, and an instrument that did\n"
	"        //  the same would hide exactly the case worth seeing.\n"
	"        float occ = (dbg_params.y > 0.5) ? dbg_ssfx_ao.Sample(smp_nofilter, i.uv).w\n"
	"                                         : dbg_occ.Sample(smp_nofilter, i.uv).r;\n"
	"        DBG_RET(float4(occ, occ, occ, 1.0));\n"
	"    }\n"
	"    case 9:\n"
	"    {\n"
	"        //  Three packed or derived scalars, all from the mounted decode:\n"
	"        //  R = hemi as stored, with no HUD lift, because that lift is a\n"
	"        //  lighting decision and not a buffer value; G = material word\n"
	"        //  renormalised off its own span; B = nDotV. The dot is rotation\n"
	"        //  invariant, so view space needs no inverse-view matrix to be\n"
	"        //  the same number a world-space consumer would compute.\n"
	"        float3 V = -normalize(gbd.P);\n"
	"        DBG_RET(float4(gbd.hemi, gbd.mtl * 0.75,\n"
	"                       max(1e-5, saturate(abs(dot(normalize(gbd.N), V)))), 1.0));\n"
	"    }\n"
	"    case 10:\n"
	"        DBG_RET(float4(s_accumulator.Sample(smp_nofilter, i.uv).rgb, 1.0));\n"
	"    case 12:\n"
	"    {\n"
	"        //  R/G = magnitude of the offset off the target's own neutral,\n"
	"        //  scaled so a small displacement reads. B stays 0: that channel\n"
	"        //  has no producer here and any colour there would be a claim\n"
	"        //  this pass cannot support.\n"
	"        float4 dd = dbg_distort.Sample(smp_nofilter, i.uv);\n"
	"        DBG_RET(float4(abs(dd.xy - (127.0 / 255.0)) * 10.0, 0.0, 1.0));\n"
	"    }\n"
	"    case 13:\n"
	"    {\n"
	"        //  BLUE = far-clear, else RED with green ramping how near.\n"
	"        float d = dbg_scene_depth.Sample(smp_nofilter, i.uv).r;\n"
	"        if (d >= 1.0)\n"
	"            DBG_RET(float4(0.0, 0.0, 1.0, 1.0));\n"
	"        DBG_RET(float4(1.0, saturate((1.0 - d) * 50.0), 0.0, 1.0));\n"
	"    }\n"
	"    case 14:\n"
	"    {\n"
	"        //  Screen coordinate maps straight onto the spot shadow map. Same\n"
	"        //  colour key as the scene depth mode.\n"
	"        float sd = dbg_smap_spot.Sample(smp_nofilter, i.uv).r;\n"
	"        if (sd >= 1.0)\n"
	"            DBG_RET(float4(0.0, 0.0, 1.0, 1.0));\n"
	"        DBG_RET(float4(1.0, saturate((1.0 - sd) * 50.0), 0.0, 1.0));\n"
	"    }\n"
	"    case 15:\n"
	"    {\n"
	"        //  The volumetric sum before its own tonemap, scaled so a low but\n"
	"        //  present cone is still visible.\n"
	"        float3 vs = dbg_vol_spot.Sample(smp_nofilter, i.uv).rgb;\n"
	"        DBG_RET(float4(saturate(vs * 20.0), 1.0));\n"
	"    }\n"
	"    }\n"
	"    //  The retired modes reported an ambient or BRDF response that only\n"
	"    //  the mounted combine owns, or named a sky-layer target this\n"
	"    //  renderer has no producer for. Neither is derivable from the\n"
	"    //  mounted closure or the live buffers, so they report unavailable\n"
	"    //  rather than something that looks like an answer.\n"
	"    DBG_RET(dbg_unavailable(i.pos.xy));\n"
	"}\n";

//////////////////////////////////////////////////////////////////////////
//	Composite pass state.
//////////////////////////////////////////////////////////////////////////

static R_constant_table g_comp_table;
static vkState* g_scene_debug_state = nullptr;
//	Placement-new and never destroyed: destroying an SVS routes through the
//	resource manager this renderer does not have, and this object has to
//	outlive every pass that binds it. One instance for the process.
alignas(SVS) static char g_comp_vs_storage[sizeof(SVS)];
static SVS* g_comp_vs = nullptr;
static VkShaderModule g_scene_debug_ps = VK_NULL_HANDLE;

//	One list: this pass reads no exposure entry, so there is no pool parity
//	left to alternate between.
static STextureList* g_scene_debug_tex = nullptr;
//	The two environment cubes. Repointed every frame by the weather mixer, which
//	is safe only because the draw path reads the surface per draw instead of
//	caching it at bind time.
static ref_texture g_env0, g_env1;
//	The moving cloud/dust mask: a plain registry asset, so one create() and no
//	per-frame repoint, unlike the cubes above.
static ref_texture g_sunmask;

//	One metering stage. Each carries its own reflection because the stages'
//	resource sets differ, its own state because each mounted body declares its
//	own samplers by name, its own mounted vertex module because that module's
//	reflection must resolve inside THIS stage's table, and two texture lists
//	because a list is rebound only when its POINTER changes.
struct R5_LumPass
{
	VkShaderModule ps = VK_NULL_HANDLE;
	SVS* vs = nullptr;
	vkState* state = nullptr;
	R_constant_table table;
	STextureList* tex[2] = {};
};
static R5_LumPass g_lum_build;
//	The middle reduction. Three stages are required, not two: no affordable tap
//	budget covers the source in two, and an incomplete average is one that
//	changes with what is on screen.
static R5_LumPass g_lum_mid;
static R5_LumPass g_lum_final;

//////////////////////////////////////////////////////////////////////////
//	Compiles one EMBEDDED body - a pass with no mounted counterpart to defer
//	to. Reflection is merged into `table`, so a vertex and pixel stage that
//	share a constant name must be compiled into the same table.
static VkShaderModule r5_comp_compile(LPCSTR src, LPCSTR target, u32 stage,
                                      VK_StageReflection& out, R_constant_table& table,
                                      LPCSTR debug_name,
                                      const xr_vector<std::pair<shared_str, shared_str>>* defines = nullptr)
{
	//	A body that reaches the mounted include closure must see the engine's
	//	own option and quality set; a body with no includes needs none.
	xr_vector<std::pair<shared_str, shared_str>> none;
	const xr_vector<std::pair<shared_str, shared_str>>& use = defines ? *defines : none;
	void* spv = nullptr;
	u32 spvSize = 0;
	xr_string errors;

	const HRESULT hr = ShaderCompilerVK.Compile(debug_name, src, u32(xr_strlen(src)),
	                                            "main", target, use, &spv, &spvSize, &errors);
	if (FAILED(hr) || !spv)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK composite: %s %s compile failed: %s", debug_name, target,
		    errors.empty() ? "?" : errors.c_str());
		return VK_NULL_HANDLE;
	}

	VkShaderModule m = HWVK.CreateShaderModule(spv, spvSize, debug_name);
	//	A refused reflection is a refused module: `out` and `table` describe
	//	nothing, so every caller's VK_NULL_HANDLE check has to be what fires
	//	rather than a pass wired up from empty reflection. parse_vk leaves the
	//	shared table as it found it, so the stages already in it stay usable.
	if (m != VK_NULL_HANDLE && !table.parse_vk(spv, spvSize, stage, &out))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK composite: %s %s reflection refused", debug_name, target);
		HWVK.DestroyShaderModule(m);
		m = VK_NULL_HANDLE;
	}
	xr_free(spv);
	return m;
}

//	The vertex-id triangle every remaining full-screen pass draws. Owned here
//	rather than by whichever phase initialises first, because metering runs
//	BEFORE the composite in the frame and so the composite cannot be what
//	creates it. Idempotent: either caller may be first.
//
//	Its reflection lands in the composite's table because this shader declares
//	no cbuffer and no textures, so there is nothing for another pass's table to
//	miss.
static SVS* r5_fullscreen_vs()
{
	if (g_comp_vs)
		return g_comp_vs;
	VK_StageReflection vs_stage;
	VkShaderModule vs = r5_comp_compile(g_CompositeVS, "vs_5_0", RC_dest_vertex, vs_stage,
	                                    g_comp_table, "r5_fullscreen");
	if (VK_NULL_HANDLE == vs)
		return nullptr;
	g_comp_vs = new(g_comp_vs_storage) SVS();
	g_comp_vs->unmanaged = true;
	g_comp_vs->vs = (ID3DVertexShader*)vs;
	g_comp_vs->signature = std::move(vs_stage.inputs);
	g_comp_vs->set_name("r5_fullscreen");
	return g_comp_vs;
}

//	A 1x1 opaque white stand-in for a resource a mounted body samples
//	UNCONDITIONALLY but which this frame has no real content for - an
//	unresident spot cookie, or an alias an arbitrary override reflects that
//	this renderer has no target for. White is the only safe fill: it makes a
//	multiplicative term exactly 1, where the transparent-black fallback a
//	missing binding would otherwise reach multiplies the term to zero and
//	leaves a hard-edged black patch no bias can lift.
//
//	Lazily created under a $user$ registry name and never explicitly freed,
//	the same lifecycle as this file's other procedural stand-ins.
static const ref_texture& r5_white_texture()
{
	static ref_texture s_white;
	if (!s_white)
	{
		const u32 texel = 0xffffffffu;
		const void* mips[1] = { &texel };
		VkImage img = TexturesVK.Create2D("$user$r5_white", 1, 1,
		                                  VK_FORMAT_R8G8B8A8_UNORM, 1, mips);
		if (VK_NULL_HANDLE != img)
		{
			s_white.create("$user$r5_white");
			s_white->surface_set((ID3DBaseTexture*)img);
		}
		else
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: white stand-in creation failed, unresident cookies darken their beam");
	}
	return s_white;
}

//	A 1x1 transparent-black stand-in, the SUBTRACTIVE/additive counterpart to
//	r5_white_texture() above: for a resource a mounted body reads as a
//	SUBTRAHEND or an ADDEND (a dither term, a masked additive contribution)
//	rather than a multiplicative one, zero - not one - is the content that
//	makes the term a no-op. Byte-identical to VK_TextureRegistry::Init's own
//	"$fallback$" stand-in (vkTexture.cpp: `const u32 black = 0;`), so binding
//	this EXPLICITLY into a pass's own texture list changes no sampled value
//	versus today's implicit per-draw fallback - it only turns a reflected
//	slot the blender left empty (the "declared by the shader but the blender
//	bound no texture there" report) into a genuinely bound, named, logged
//	resource for a slot whose real corpus asset is confirmed absent from
//	this install's VFS rather than merely late-loading.
//
//	Lazily created under a $user$ registry name and never explicitly freed,
//	the same lifecycle as r5_white_texture()'s own stand-in.
static const ref_texture& r5_black_texture()
{
	static ref_texture s_black;
	if (!s_black)
	{
		const u32 texel = 0x00000000u;
		const void* mips[1] = { &texel };
		VkImage img = TexturesVK.Create2D("$user$r5_black", 1, 1,
		                                  VK_FORMAT_R8G8B8A8_UNORM, 1, mips);
		if (VK_NULL_HANDLE != img)
		{
			s_black.create("$user$r5_black");
			s_black->surface_set((ID3DBaseTexture*)img);
		}
		else
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK stand-in: black 1x1 creation failed, an absent-asset slot falls back to the generic per-draw stand-in instead");
	}
	return s_black;
}


//	One pass per R4 shader ELEMENT, never one per light type. R4's unshadowed
//	and normal/fullsize elements are separate mounted files, so each carries
//	its own reflection and MUST own its own constant table; a shared table
//	would resolve one element's names against another's layout.
//	Field contracts: vs - this pass's own compile of the mounted light-volume
//	vertex shader, never a module shared with a sibling pass. The vertex
//	reflection has to resolve inside THIS table, because a constant upload is
//	dispatched by its destination stage, and the volume transform block is read
//	by both stages of the pair. Identical SPIR-V across the elements, so only
//	the first compile is paid. tex[2] - alternated once per draw. Binding a
//	texture list is skipped when the list POINTER is unchanged, so one list
//	mutated in place between consecutive draws would silently keep the first
//	draw's binding. Two consecutive lights, or two faces of one point light,
//	must therefore never present the same pointer. slot_* - the reflected
//	sampler slots a draw rewrites per light or per face: the projected cookie
//	and that draw's own shadow depth. R5_ACCUM_NO_SLOT means the compiled body
//	samples that name on no reachable path and there is nothing to rebind,
//	which is the expected state for shadow depth in an unshadowed element.
enum { R5_ACCUM_NO_SLOT = 0xffffffffu };
struct R5AccumPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	//	Shadow-sampling elements only: one body per s_smap_bucket_sizes rung,
	//	indexed by r5_smap_bucket_index of the map the draw binds. ps stays
	//	VK_NULL_HANDLE on those elements.
	VkShaderModule ps_bucket[4] = {};
	R_constant_table table;
	vkState* state = nullptr;
	STextureList* tex[2] = {nullptr, nullptr};
	u32 cur = 0;
	u32 slot_lmap = R5_ACCUM_NO_SLOT;
	u32 slot_smap = R5_ACCUM_NO_SLOT;
	LPCSTR dbg = nullptr;
};
static R5AccumPass g_accum_pt_unshadowed;
static R5AccumPass g_accum_pt_shadowed;
static R5AccumPass g_accum_sp_unshadowed;
static R5AccumPass g_accum_sp_shadowed;
//	R4's SE_L_NORMAL for spot - a sub-max shadow-map bucket - a genuinely
//	different mounted PS from g_accum_sp_shadowed's SE_L_FULLSIZE
//	("accum_spot_normal_nomsaa" vs "_fullsize_nomsaa", blender_light_spot.cpp).
//	Point has no equivalent slot: R4's own SE_L_NORMAL and SE_L_FULLSIZE
//	compile the IDENTICAL "accum_omni_normal_nomsaa" pass for point
//	(blender_light_point.cpp), so g_accum_pt_shadowed already serves both.
static R5AccumPass g_accum_sp_normal;
//	R4's SE_L_TRANSLUENT for point - "accum_omni_transluent_nomsaa", a real
//	third PS distinct from point's NORMAL/FULLSIZE (blender_light_point.cpp).
//	Spot has no equivalent slot: R4's own SE_L_TRANSLUENT for spot compiles
//	the SAME "accum_spot_fullsize_nomsaa" pass SE_L_FULLSIZE already uses
//	(blender_light_spot.cpp) - g_accum_sp_shadowed already serves both.
static R5AccumPass g_accum_pt_transluent;
//	The reflected/indirect element. Same paired-list shape, so reflection can
//	bind every alias an arbitrary override resolves.
static R5AccumPass g_accum_reflected;
//	R4's stencil volume mask (blender_light_mask.cpp, SE_MASK_POINT and
//	SE_MASK_SPOT): the colour-less, depth-tested pass that marks the receivers
//	a local light actually contains, so the accumulate draw can be gated on
//	that marker instead of on hull coverage alone. Both R4 slots compile the
//	same accum_mask/dumb pass, so one object serves point, spot and every face
//	of a decomposed point light - see r5_accum_mask_init.
static R5AccumPass g_accum_mask;
//	R4's out-of-markers reset (blender_light_occq.cpp element 2, drawn by
//	reset_light_marker): the full-screen quad that zeroes every stencil bit but
//	bit 0 so one frame's marker sequence can restart.
static R5AccumPass g_accum_marker_clear;

//	R4's three light-volume hulls, and the shape each light class must draw:
//	point and reflected a sphere, spot a cone, a shadowed point FACE a sphere
//	part. POSITION-only declaration is what the mounted light-volume vertex
//	shader's single float4 input requires; the missing w arrives as 1.0 from
//	Vulkan's attribute component defaults, matching D3D's behaviour for a
//	FLOAT3 element feeding a float4 input.
enum { R5_LV_SPHERE = 0, R5_LV_CONE = 1, R5_LV_SPHERE_PART = 2, R5_LV_COUNT = 3 };
static ID3DVertexBuffer* g_lv_vb[R5_LV_COUNT] = {nullptr, nullptr, nullptr};
static ID3DIndexBuffer* g_lv_ib[R5_LV_COUNT] = {nullptr, nullptr, nullptr};
static ref_geom g_lv_geom[R5_LV_COUNT];
static BOOL g_lv_ready = FALSE, g_lv_tried = FALSE;
//	Indexed the same way, so a draw site names one constant instead of a pair
//	per shape.
static const u32 g_lv_vcount[R5_LV_COUNT] = {DU_SPHERE_NUMVERTEX, DU_CONE_NUMVERTEX,
                                             DU_SPHERE_PART_NUMVERTEX};
static const u32 g_lv_fcount[R5_LV_COUNT] = {DU_SPHERE_NUMFACES, DU_CONE_NUMFACES,
                                             DU_SPHERE_PART_NUMFACES};

//	Built on the first frame that accumulates and torn down with the
//	accumulation shaders. Initialisation must stay lazy: target creation runs
//	before the shader compiler is guaranteed up, and a failure here has to
//	degrade the pass rather than the device.
static BOOL r5_light_volume_geom_ensure()
{
	if (g_lv_tried)
		return g_lv_ready;
	g_lv_tried = TRUE;

	//	POSITION-only, FLOAT3 - the hull vertices are plain Fvector tables.
	static D3DVERTEXELEMENT9 layout[] = {
		{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
		D3DDECL_END(),
	};
	struct Src { const Fvector* v; u32 vcount; const u16* i; u32 icount; LPCSTR name; };
	const Src src[R5_LV_COUNT] = {
		{du_sphere_vertices, DU_SPHERE_NUMVERTEX, du_sphere_faces, DU_SPHERE_NUMFACES * 3, "sphere"},
		{du_cone_vertices, DU_CONE_NUMVERTEX, du_cone_faces, DU_CONE_NUMFACES * 3, "cone"},
		{du_sphere_part_vertices, DU_SPHERE_PART_NUMVERTEX, du_sphere_part_faces,
		 DU_SPHERE_PART_NUMFACES * 3, "sphere_part"},
	};
	for (u32 k = 0; k < R5_LV_COUNT; ++k)
	{
		if (FAILED(dx10BufferUtils::CreateVertexBuffer(&g_lv_vb[k], src[k].v,
		                                               src[k].vcount * u32(sizeof(Fvector)))) ||
		    FAILED(dx10BufferUtils::CreateIndexBuffer(&g_lv_ib[k], src[k].i,
		                                              src[k].icount * u32(sizeof(u16)))))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: light-volume '%s' buffer creation failed", src[k].name);
			return FALSE;
		}
		g_lv_geom[k].create(layout, g_lv_vb[k], g_lv_ib[k]);
		if (!g_lv_geom[k])
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: light-volume '%s' geometry creation failed", src[k].name);
			return FALSE;
		}
	}
	g_lv_ready = TRUE;
	return TRUE;
}

static void r5_light_volume_geom_destroy()
{
	for (u32 k = 0; k < R5_LV_COUNT; ++k)
	{
		g_lv_geom[k].destroy();
		_RELEASE(g_lv_vb[k]);
		_RELEASE(g_lv_ib[k]);
	}
	g_lv_ready = FALSE;
	g_lv_tried = FALSE;
}

//	The six point-light face axes, in the +X,-X,+Y,-Y,+Z,-Z order every
//	per-face structure in this renderer is indexed by: the per-face shadow
//	targets, their capture transforms and the per-face hulls must all agree on
//	it, because a draw that disagrees lights the wrong wedge. The capture side
//	(r5.cpp) owns its own copy and cannot export it across that boundary; six
//	unit axes in a fixed order are a contract, not a formula, so the
//	accumulation side states its own.
static const Fvector r5_lv_face_axis[6] = {
	{1.f, 0.f, 0.f}, {-1.f, 0.f, 0.f},
	{0.f, 1.f, 0.f}, {0.f, -1.f, 0.f},
	{0.f, 0.f, 1.f}, {0.f, 0.f, -1.f},
};

//	The two texgen matrices a mounted accumulation body projects its own clip
//	position with. The screen form maps the light volume's clip position into
//	the [0,1] space the body divides by w; the jitter twin additionally tiles
//	by screen extent over jitter extent and is read only when the jittered
//	variant is compiled. `wvp` must be world*view*projection for THIS light's
//	volume - any other product mislocates every lit pixel.
static void r5_accum_texgen(const Fmatrix& wvp, Fmatrix& out_screen, Fmatrix& out_jitter)
{
	const Fmatrix adjust = {
		0.5f, 0.0f, 0.0f, 0.0f,
		0.0f, -0.5f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		0.5f, 0.5f, 0.0f, 1.0f
	};
	out_screen.mul(adjust, wvp);
	out_jitter.mul(adjust, wvp);
	//	Scale OVERWRITES into a pure scale matrix, which is why the tile term
	//	is built in its own local rather than accumulated in place.
	Fmatrix tile;
	tile.scale(float(Device.dwWidth) / float(TEX_jitter),
	           float(Device.dwHeight) / float(TEX_jitter), 1.f);
	out_jitter.mulA_44(tile);
}

//	The volume-transform half of a light's per-draw constants: the volume
//	world*view*projection the mounted vertex shader consumes, plus the texgens
//	derived from that same product. A table built by reflection carries no
//	automatic binder, so every one of these MUST be uploaded here by reflected
//	name; call this AFTER the pass bind that makes this pass's table current,
//	or the upload lands in a foreign table.
//
//	`xform` is the volume's WORLD matrix. The full transform is
//	view*projection in X-Ray's apply-B-then-A convention, so multiplying it by
//	`xform` applies the light transform first.
static void r5_accum_set_volume_xform(const Fmatrix& xform)
{
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	Fmatrix wvp;
	wvp.mul(Device.mFullTransform, xform);
	RCache.set_c(N.m_WVP, wvp);
	Fmatrix texgen, texgen_j;
	r5_accum_texgen(wvp, texgen, texgen_j);
	RCache.set_c(N.m_texgen, texgen);
	//	Present only in the jittered variant; an upload by name is a no-op
	//	against a table that does not carry it.
	RCache.set_c(N.m_texgen_J, texgen_j);
}

//	The mounted closure's remaining globals, which for the same missing-binder
//	reason must be uploaded by reflected name:
//	  screen_res / pos_decompression_params - required to rebuild a
//	  VIEW-space position from the G-buffer; a body reading these unset
//	  shades against a collapsed depth reconstruction.
//	  ssfx_shadow_bias - the normal-offset term the shadow tap applies,
//	  packed x, y, 0, 0.
//	"ssfx_jitter" is NOT in that list: r5_corpus_shader_load's
//	r5_attach_standard_binders wires it to the DX/VK standard binder
//	(Blender_Recorder_StandartBinding.cpp's ssfx_jitter class) on this
//	table too, and set_Constants already dispatches it before this call -
//	a manual set_c here would overwrite that real value with a stale one.
static void r5_accum_set_corpus_constants()
{
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	const float w = float(Device.dwWidth), h = float(Device.dwHeight);
	RCache.set_c(N.screen_res, w, h, 1.f / w, 1.f / h);
	//	R4's binder_pos_decompress_params formula (r4.cpp/r5.cpp
	//	cl_pos_decompress_params) verbatim - NOT 1.f/Device.mProject._22.
	//	build_projection_HAT (_matrix.h) sets _22 = +cot(fovY/2), the exact
	//	negation of R4's VertTan = -tan(fovY/2); reciprocating it instead of
	//	copying R4's formula flipped BOTH pos_decompression_params.xy and .zw,
	//	which cancel to leave gbuffer_stage.h's gbd.P.xy exactly negated
	//	(mirrored) for every accumulation draw this feeds - sun mask, and
	//	every point/spot/omni light (call sites throughout this file). A
	//	mirrored P corrupts light-to-surface direction and cone/cookie tests
	//	for every LOCAL light (the sun, direction-only, was unaffected) -
	//	the player's own headlamp among them.
	const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
	const float horz_tan = -vert_tan / Device.fASPECT;
	RCache.set_c(N.pos_decompression_params, horz_tan, vert_tan,
	             (2.f * horz_tan) / w, (2.f * vert_tan) / h);
	//	-dxdebug, 1 Hz: the sign is the whole bug, so the sign is what a
	//	paired run needs back. Read the two lines above for the invariant:
	//	vert_tan is ALWAYS negative, and horz_tan = -vert_tan/aspect is
	//	therefore ALWAYS positive for any positive aspect. The regression
	//	this guards is both components flipping TOGETHER (reciprocating
	//	mProject._22 instead of copying R4's formula, as above), so the
	//	tripwire is vert_tan >= 0, or horz_tan <= 0 - NOT "horz_tan is
	//	positive", which is the correct and expected reading. An earlier
	//	version of this comment and its log line both claimed both must be
	//	negative, which is arithmetically impossible here and would send a
	//	reader to "fix" a correct line.
	static u32 pdp_logged = 0;
	if (RenderDebug::Enabled() && r5_throttled(pdp_logged, 1000))
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK accum recon: pos_decompression_params horz %.4f vert %.4f (expect horz > 0, vert < 0) | fov %.2f aspect %.3f | screen %.0fx%.0f",
		    horz_tan, vert_tan, Device.fFOV, Device.fASPECT, w, h);
	extern Fvector3 ps_ssfx_shadow_bias;
	RCache.set_c(N.ssfx_shadow_bias, ps_ssfx_shadow_bias.x, ps_ssfx_shadow_bias.y, 0.f, 0.f);
}

//	The whole of the geometry decision for one accumulation draw: an indexed
//	triangle list over the named hull's full vertex and face count, through
//	this pass's own volume vertex shader. Must be called LAST, after the
//	caller's per-light constants - it is what consumes them.
//
//	`stencil_ref` is the marker r5_accum_mask_volume left on the receivers this
//	hull actually contains: the draw is admitted only where the stencil still
//	holds it, which is R4's gate for a local light (accum_point's own
//	D3DCMP_EQUAL against dwLightMarkerID). Zero means this helper programs no
//	gate at all: the caller either wants the state block's own stencil program
//	(the test is off there) or has already issued its own set_Stencil, which is
//	what the reflected/GI draw does - R4 gates that one LESSEQUAL against 0x01
//	to admit any surface and reject sky, so it must not be routed through the
//	marker parameter here. R4's spot arm writes the same
//	gate as LESSEQUAL; the two agree because the marker sequence only increases
//	between wraps, and r5_accum_mask_volume's wrap retires every marker in the
//	buffer (r5_accum_marker_clear, bits 1-7) before restarting the sequence, so
//	no stencil value above the one being drawn exists - LESSEQUAL and EQUAL
//	admit the same pixels.
static void r5_accum_draw_volume(const R5AccumPass& pass, u32 shape, u32 stencil_ref = 0)
{
	if (stencil_ref)
		RCache.set_Stencil(TRUE, D3DCMP_EQUAL, stencil_ref, 0xff, 0x00);
	RCache.set_VS(pass.vs);
	RCache.set_Geometry(g_lv_geom[shape]);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 0, g_lv_vcount[shape], 0, g_lv_fcount[shape]);
}

//	The light volume's world transform: an orthonormal basis built from the
//	volume's axis, then the per-shape scale. `dir` is that axis - a spot's own
//	direction, or the FACE axis for one wedge of a point light - and `cone` is
//	read only by the cone shape. A sphere is invariant under the rotation, so
//	its axis argument only has to be non-degenerate.
//
//	`right` is the light's own roll reference, so a cone hull is oriented the
//	same way its shadow projection is. Callers whose hull is roll-invariant - a
//	full sphere, one wedge of a point light's decomposition - pass a zero vector
//	to select the world-up fallback deliberately.
static void r5_light_volume_xform(const Fvector& pos, const Fvector& dir, const Fvector& right,
                                  float range, float cone, u32 shape, Fmatrix& out)
{
	Fvector L_dir = dir;
	if (L_dir.square_magnitude() < EPS_S)
		L_dir.set(0.f, 0.f, 1.f);
	L_dir.normalize();
	const Fvector L_up = r5_light_basis_up(L_dir, right);
	Fvector L_right;
	L_right.crossproduct(L_up, L_dir);
	L_right.normalize();

	Fmatrix mR;
	mR.i = L_right; mR._14 = 0.f;
	mR.j = L_up; mR._24 = 0.f;
	mR.k = L_dir; mR._34 = 0.f;
	mR.c = pos; mR._44 = 1.f;

	Fmatrix mScale;
	switch (shape)
	{
	case R5_LV_CONE:
		//	Radius must span the full cone aperture at `range`.
		mScale.scale(2.f * range * tanf(cone / 2.f), 2.f * range * tanf(cone / 2.f), range);
		break;
	case R5_LV_SPHERE_PART:
		//	The sphere-part hull is authored at half radius, hence 2*range.
		mScale.scale(2.f * range, 2.f * range, 2.f * range);
		break;
	default:
		//	A full sphere spans exactly the light's range.
		mScale.scale(range, range, range);
		break;
	}
	out.mul_43(mR, mScale);
}

//	Shadow-compare texel adjust, applied over a caller-supplied
//	light-clip*inv_view basis. One-texel inset (the size-2 scale, the
//	pos+1 origin) so a PCF tap at the cone edge never samples outside the
//	caster pass's own render; fTexelOffs is the separate half-texel centre.
//	`smapsize` is THIS light's actual shadow target resolution - the
//	texture the compare samples.
static void r5_accum_shadow_xform(const Fmatrix& basis, float smapsize, Fmatrix& out)
{
	const float view_dim = (smapsize - 2.f) / smapsize;
	const float view_s = 1.f / smapsize;
	const float fTexelOffs = 0.5f / smapsize;
	const float view_t = view_dim / 2.f + view_s + fTexelOffs;
	const Fmatrix adjust = {
		view_dim / 2.f, 0.0f, 0.0f, 0.0f,
		0.0f, -view_dim / 2.f, 0.0f, 0.0f,
		0.0f, 0.0f, ps_r2_ls_depth_scale, 0.0f,
		view_t, view_t, ps_r2_ls_depth_bias, 1.0f
	};
	out.mul(adjust, basis);
}

//	Cookie (m_lmap) full-range projection, same basis and depth scale/bias
//	as the compare above but no atlas inset (view_dim=1, no origin term).
//	`smapsize` here is R4's CONFIGURED atlas resolution
//	(RImplementation.o.smapsize), not the caller's shadow target: the
//	cookie addresses a separate fixed asset whose storage never became the
//	per-light shadow target, so its half-texel must size against the value
//	R4 itself uses for this term, not this light's own map.
static void r5_accum_lmap_xform(const Fmatrix& basis, float smapsize, Fmatrix& out)
{
	const float fTexelOffs = 0.5f / smapsize;
	const float view_t = 0.5f + fTexelOffs;
	const Fmatrix adjust = {
		0.5f, 0.0f, 0.0f, 0.0f,
		0.0f, -0.5f, 0.0f, 0.0f,
		0.0f, 0.0f, ps_r2_ls_depth_scale, 0.0f,
		view_t, view_t, ps_r2_ls_depth_bias, 1.0f
	};
	out.mul(adjust, basis);
}

//	The slice volume the mounted vertex body consumes, and its capacity.
//	The normalised slice ordinate is a contract shared with that body:
//	changing the base count alone changes slice spacing and with it the
//	weight every slice carries. Capacity is deliberately larger, so no
//	selected count is ever clamped or renormalised.
enum { R5_VOLUMETRIC_SLICES = 100 };
enum { R5_VOLUMETRIC_SLICE_BUDGET = 120 };
enum { R5_VOLUMETRIC_SLICE_CAPACITY = R5_VOLUMETRIC_SLICE_BUDGET };
static ID3DVertexBuffer* g_vol_slice_vb = nullptr;
static ID3DIndexBuffer* g_vol_slice_ib = nullptr;
static ref_geom g_vol_slice_geom;
static BOOL g_vol_slice_ready = FALSE, g_vol_slice_tried = FALSE;

//	Volumetric cone pass state. One mounted pair, one reflection, one state:
//	vertex and pixel stages share the table because they share names.
static R_constant_table g_vol_spot_table;
static SVS* g_vol_spot_vs = nullptr;
static VkShaderModule g_vol_spot_ps_bucket[4] = {};
static vkState* g_vol_spot_state = nullptr;
//	The projected cookie the cone is modulated by. It is the pass's own fixed
//	texture rather than the per-light one the surface pass takes: the
//	volumetric shader is created with a single cookie argument and every
//	light's cone is shaped by it.
static ref_texture g_vol_spot_lmap;
//	Two lists, alternated per draw. A texture list is rebound only when its
//	POINTER changes, so one list mutated in place between two consecutive draws
//	leaves the second draw on the first draw's binding. Every draw that
//	repoints the shadow image - each sub-volume of a point light - therefore
//	needs a pointer-distinct list.
static STextureList* g_vol_spot_tex[2] = {nullptr, nullptr};
static u32 g_vol_spot_tex_cur = 0;
static u32 g_vol_spot_smap_slot = 0;

//	pfx_volumetric_mode 1 - R4's accum_volumetric_lv pass (the .peak
//	volumetric-light variant): the shadowed light's own hull, drawn once, with
//	an eight-tap march in the pixel body, instead of the slice stack above. One
//	mounted pair (r3\pfx_volumetric_light.vs/.ps, R4's combine element 5), one
//	reflection, one state, the same two-list alternation as the cone pass and
//	for the same reason. The pair ships with the mod that selects this mode, not
//	with the stock tree, so an install without it keeps the slice pass.
static R_constant_table g_vol_lv_table;
static SVS* g_vol_lv_vs = nullptr;
static VkShaderModule g_vol_lv_ps_bucket[4] = {};
static vkState* g_vol_lv_state = nullptr;
static STextureList* g_vol_lv_tex[2] = {nullptr, nullptr};
static u32 g_vol_lv_tex_cur = 0;
static u32 g_vol_lv_smap_slot = 0;

//	The light's registration sphere - the one input the camera-space volume
//	bounds are derived from. These lights carry no spatial-database node, so it
//	is recomputed from the stored light state.
//
//	`dir` is the light's own direction for a cone, and the sub-volume AXIS for
//	one face of a point light. `shape` selects the rule and is the same
//	selector the volume hull is chosen by, so a draw cannot take one sphere
//	rule together with a different hull.
static void r5_light_spatial_sphere(u32 shape, const Fvector& pos, const Fvector& dir,
                                    float range, float cone, Fvector& out_P, float& out_R)
{
	switch (shape)
	{
	case R5_LV_CONE:
		//	Minimal enclosing sphere of the cone; which of the two forms is
		//	minimal flips at a right-angled cone.
		if (cone >= PI_DIV_2)
		{
			out_P.mad(pos, dir, range);
			out_R = range * tanf(cone / 2.f);
		}
		else
		{
			out_R = range / (2.f * _sqr(_cos(cone / 2.f)));
			out_P.mad(pos, dir, out_R);
		}
		break;
	case R5_LV_SPHERE_PART:
		CLight_R5::face_sphere(pos, dir, range, out_P, out_R);
		break;
	default:
		out_P = pos;
		out_R = range;
		break;
	}
}

//	Everything one cone draw needs that only the renderer can know, then the
//	draw itself. Call after the pass is bound.
//
//	`light_vp` is THIS volume's world -> light-clip transform: the spot's own,
//	or the face's for one sub-volume of a point light. `sphere_*` is that
//	volume's registration sphere, `vol_distance` shortens it along the light's
//	reach, `quality` is the slice-count fraction the caller already normalised
//	intensity by, and `slices` is the count actually drawn.
//
//	`L_dir_vs` is THIS volume's own axis in view space - the spot's aim, or the
//	face axis for one sub-volume of a point light - and must agree with the
//	light_vp handed in alongside it. The mounted body reads it as Ldynamic_dir
//	for the cone falloff along each slice; leaving it unuploaded let the slices
//	fall off against whatever direction the previous draw left in the ring.
//
//	Invariant: the shadow compare transform, the cookie projection and the
//	clip planes all derive from the SAME light_vp, and the caller binds the
//	depth image that matches it. The three can never describe different
//	frusta, which is what makes a point light's sub-volumes tile rather than
//	overlap.
static void r5_vol_draw_slices(const Fmatrix& light_vp, const Fmatrix& inv_view, float smapsize,
                               const Fvector& lpos, const Fvector& sphere_P, float sphere_R,
                               float vol_distance, float quality, int slices,
                               const Fvector& L_pos_vs, const Fvector& L_dir_vs, float att_factor,
                               const Fvector& L_clr, float L_spec)
{
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	//	Shadow compare (this light's own target) and cookie (R4's configured
	//	atlas size) are separate transforms, uniformly for both shared-volume
	//	callers below - neither needs an unshadowed alias, since this
	//	function is only ever reached from an already-shadowed arm.
	Fmatrix basis;
	basis.mul(light_vp, inv_view);
	Fmatrix m_shadow;
	r5_accum_shadow_xform(basis, smapsize, m_shadow);
	RCache.set_c(N.m_shadow, m_shadow);
	Fmatrix m_lmap;
	r5_accum_lmap_xform(basis, float(RImplementation.o.smapsize), m_lmap);
	RCache.set_ca(N.m_lmap, 0, m_lmap._11, m_lmap._21, m_lmap._31, m_lmap._41);
	RCache.set_ca(N.m_lmap, 1, m_lmap._12, m_lmap._22, m_lmap._32, m_lmap._42);

	//	Camera-space bounds of the shortened volume. The far z is stretched by
	//	1/quality so a reduced slice count still spans the whole volume: fewer,
	//	thicker slices rather than a truncated cone.
	const float scaled_R = sphere_R * vol_distance;
	Fvector pt = sphere_P;
	pt.sub(lpos);
	pt.mul(vol_distance);
	pt.add(lpos);
	Device.mView.transform_tiny(pt);
	Fbox aabb;
	aabb.setb(pt, Fvector().set(scaled_R, scaled_R, scaled_R));
	RCache.set_c(N.vMinBounds, aabb.x1, aabb.y1, aabb.z1, 0.f);
	RCache.set_c(N.vMaxBounds, aabb.x2, aabb.y2, aabb.z1 + (aabb.z2 - aabb.z1) / quality, 0.f);

	//	This volume's own clip frustum, in clip space and inward-facing, for
	//	the vertex body to emit as clip distances. The far plane is pulled in
	//	by the same factor the bounds were shortened by, so the clipped volume
	//	and the sliced volume stay the same shape.
	Fmatrix frustum_src = light_vp;
	CFrustum clip;
	clip.CreateFromMatrix(frustum_src, FRUSTUM_P_ALL);
	clip.planes[4].d -= (clip.planes[4].d + clip.planes[5].d) * (1.f - vol_distance);
	Fmatrix plane_xform;
	plane_xform.transpose(Device.mInvFullTransform);
	for (int i = 0; i < 6; ++i)
	{
		Fvector4 plane;
		plane_xform.transform(plane, *(Fvector4*)&clip.planes[i].n.x);
		plane.mul(-1.f);
		RCache.set_ca(N.FrustumClipPlane, i, plane);
	}

	RCache.set_c(N.Ldynamic_pos, L_pos_vs.x, L_pos_vs.y, L_pos_vs.z, att_factor);
	//	View-space TRAVEL direction of this volume's axis, matching the space
	//	Ldynamic_pos is already in. The body negates it itself, exactly as the
	//	surface accumulation arm's copy of this constant does.
	RCache.set_c(N.Ldynamic_dir, L_dir_vs.x, L_dir_vs.y, L_dir_vs.z, 0.f);
	RCache.set_c(N.Ldynamic_color, L_clr.x, L_clr.y, L_clr.z, L_spec);
	//	The vertex body builds its slices directly in camera space, so the
	//	projection alone carries them to clip space.
	RCache.set_c(N.m_P, Device.mProject);
	const float sw = float(Device.dwWidth), sh = float(Device.dwHeight);
	RCache.set_c(N.screen_res, sw, sh, 1.f / sw, 1.f / sh);

	RCache.set_VS(g_vol_spot_vs);
	RCache.set_Geometry(g_vol_slice_geom);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 0, u32(slices) * 4, 0, u32(slices) * 2);
}

//	One accum_volumetric_lv draw: R4's constants, in R4's spaces - position and
//	axis in WORLD space, the shadow transform taking a world position (so the
//	light-clip transform goes straight under the texel adjust, with no inv_view
//	in between: the body rebuilds the world position itself through m_inv_V and
//	eye_position). `shape`/`axis`/`right`/`cone` pick the hull the same way the
//	surface pass does - the spot's cone, or one sphere part for a face of a
//	point light, whose cone is the face's own PI/2. Ldynamic_color.w carries the
//	light's LOD fade, which the body reads as an early-out. Call after the pass
//	is bound, and last: it issues the draw.
static void r5_vol_lv_draw(const Fmatrix& light_vp, float smapsize, u32 shape, const Fvector& pos,
                           const Fvector& axis, const Fvector& right, float range, float cone,
                           float att_factor, const Fvector& L_clr, float lod)
{
	R5LightConstNames& N = RImplementation.Target->m_const_names;
	Fmatrix volume;
	r5_light_volume_xform(pos, axis, right, range, cone, shape, volume);
	Fmatrix wvp;
	wvp.mul(Device.mFullTransform, volume);
	RCache.set_c(N.m_WVP, wvp);

	Fmatrix m_shadow;
	r5_accum_shadow_xform(light_vp, smapsize, m_shadow);
	RCache.set_c(N.m_shadow, m_shadow);

	Fvector dir = axis;
	dir.normalize_safe();
	RCache.set_c(N.Ldynamic_pos, pos.x, pos.y, pos.z, att_factor);
	RCache.set_c(N.Ldynamic_dir, dir.x, dir.y, dir.z, -_cos(cone * 0.5f));
	RCache.set_c(N.Ldynamic_color, L_clr.x, L_clr.y, L_clr.z, lod);

	//	The body's globals. A table built by direct reflection carries no
	//	handler for the ones the standard mapping does not own, so each is
	//	uploaded by name; a name the resolved body does not declare is skipped.
	RCache.set_c("m_inv_V", Device.mInvView);
	RCache.set_c("eye_position", Device.vCameraPosition.x, Device.vCameraPosition.y,
	             Device.vCameraPosition.z, 1.f);
	r5_accum_set_corpus_constants();

	RCache.set_VS(g_vol_lv_vs);
	RCache.set_Geometry(g_lv_geom[shape]);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 0, g_lv_vcount[shape], 0, g_lv_fcount[shape]);
}

//	Exposure metering, two passes. The first reduces the composed high image to
//	an 8x8 of luminance, the second collapses that to the single scale the
//	composite samples. Both run over the same vertex-id triangle the composite
//	uses. Meters the IMAGE, which is what R4 does: combine_1.ps writes
//	rt_Generic_1, bloom_build.ps folds it into rt_Bloom_1, and
//	blender_luminance.cpp names r2_RT_bloom1 as the luminance source - so every
//	value R4's exposure weighs is a pixel R4 also displayed. R5 RECONSTRUCTED
//	the frame here instead, re- running the lighting and shadow terms over the
//	G-buffer at 4096 taps, and paid for it twice: the reconstruction is not the
//	image. Anything the composite does that the meter does not reproduce is
//	invisible to the exposure, and every lighting change had to be made in two
//	places or they drifted apart. - the taps read s_position and s_diffuse
//	through THIS pass's sampler, which luminance_init sets LINEAR while
//	composite_init sets the same slot POINT. rt_Position's w is a bit-packed
//	word (sky flag, hemi byte, material index) read back with asuint, and a tap
//	that misses a texel centre - which is nearly all of them at 1/64 spacing on
//	a full-res target - handed asuint a bilinear BLEND of two packed words.
//	Scrambled sky bit, scrambled hemi, scrambled material: noise whose amount
//	and direction depend on what is on screen, i.e. on where the camera looks.
//	That is the view-direction swing, and the reason turning INTO the sun could
//	brighten the frame instead of stopping it down. rt_bloom_src is R4's
//	rt_Generic_1 by construction (phase_composite writes it as MRT 1,
//	phase_bloom reads it as s_image), so metering it is metering the composed
//	image - sky, fog, exposure and all - through one plain colour fetch where
//	linear filtering is meaningful. MIGRATED: all three metering stages now
//	compile the MOUNTED r3\bloom_luminance_1.ps / _2.ps / _3.ps. The embedded
//	LPCSTR bodies that used to live here are gone - they were a re-derivation
//	of the same tap rings expressed as uv+constant, and keeping them beside a
//	mounted authority is exactly the two-sources-of-truth the cutover removes.
//	Both halves of every stage are the install's. The mounted PS entries take
//	p_build (bloom_luminance_1) and p_filter (_2/_3), interpolants no
//	fullscreen VS writes, so each pairs with the mounted VERTEX shader R4's own
//	blender names for it - stub_notransform_build and stub_notransform_filter
//	(blender_luminance.cpp) - fed by R4's v_build/v_filter dynamic quad.
//	See the R4'S BLOOM/LUMINANCE VERTEX STREAMS block below for the stream
//	declarations, the one forced screen_res adaptation R5's viewport rule
//	requires, and why the engine-written ring adapters that briefly stood in
//	for those two stubs were removed even though their arithmetic matched. The
//	corpus bodies read s_image through smp_rtlinear, and _3 additionally reads
//	the previous scale through s_tonemap/smp_nofilter and takes MiddleGray as a
//	free global - luminance_init binds all three by REFLECTED name, so R5's old
//	s_prev/smp_lum names are gone with the literals.

//////////////////////////////////////////////////////////////////////////
//	Dynamic light accumulation - MOUNTED CORPUS. The embedded g_AccumPointPS /
//	g_AccumSpotPS bodies that used to live here are gone. Point and spot
//	surface lighting now compiles the DEPLOYED R4 closure off $game_shaders$,
//	exactly as R4 selects it: vertex r3\accum_volume.vs (all four families, one
//	file) point r3\accum_omni_unshadowed_nomsaa.ps (SE_L_UNSHADOWED)
//	r3\accum_omni_normal_nomsaa.ps (SE_L_NORMAL / SE_L_FULLSIZE) spot
//	r3\accum_spot_unshadowed_nomsaa.ps (SE_L_UNSHADOWED)
//	r3\accum_spot_fullsize_nomsaa.ps (SE_L_FULLSIZE)
//	blender_light_point.cpp and blender_light_spot.cpp are the
//	C.r_Pass calls those names come from; the *_nomsaa.ps files are one-line
//	`#undef MSAA_OPTIMIZATION` + `#include` wrappers over accum_omni_*.ps /
//	accum_spot_*.ps, which are themselves `#define USE_SHADOW`/`USE_LMAP`
//	permutations of accum_base.ps. So every local-light formula - plight_local,
//	compute_lighting, shadow/shadow_pcss, the SSFX_FLORAFIX/SSFX_SSS/
//	SSFX_ENHANCED_SHADERS arms - comes from the install's own accum_base.ps +
//	lmodel.h + shadow.h, never from a copy kept in this file. WHY THE FULL-
//	SCREEN TRIANGLE IS GONE TOO. accum_volume.vs takes `float4 P: POSITION` and
//	emits p_volume (float4 tc TEXCOORD0, and tcJ TEXCOORD1 under USE_SJITTER);
//	accum_base.ps's entry IS p_volume and its first line is `I.tc.xy / I.tc.w`,
//	a PROJECTIVE screen coordinate produced by m_texgen from the light volume's
//	own clip position. There is no interpolant an SV_VertexID triangle could
//	supply for that without re-deriving m_texgen per pixel, i.e. without moving
//	the corpus' own transform back into engine code. R5 therefore draws R4's
//	geometry: the du_sphere / du_cone / du_sphere_part meshes (already compiled
//	into this project for r5_debug_render) under the light's own xform_calc
//	world matrix, which is what r5_light_volume_geom_ensure below builds. The
//	three engine-owned inputs that reach the corpus, all uploaded by reflected
//	NAME (a table built by reflection carries no R4 binder - see
//	phase_combine_final's own note): m_WVP (world*view*projection for this
//	light's volume), m_texgen (u_compute_texgen_screen: the 0.5/-0.5/+0.5
//	texel-adjust matrix times m_WVP) and m_texgen_J (u_compute_texgen_jitter,
//	only read when USE_SJITTER compiles in).

//	VOLUMETRIC LIGHT CONE.
//	Contract: this pass draws the corpus pass pair named "accum_volumetric",
//	vertex and pixel, resolved through the shader VFS. The renderer supplies
//	only what it owes that pair - slice geometry, per-light constants, resource
//	aliases, sampler semantics, render state. No lighting, shadow or
//	attenuation formula is expressed here: whichever bodies the VFS resolves
//	are authoritative, including overrides that read a different set of names.
//	Everything is therefore bound by reflected NAME and skipped when absent,
//	never by register and never on the assumption of a known body.
//	Invariants this pass must hold:
//	The volume is positioned AT THE LIGHT. Slice corners land inside the
//	light's own camera-space bounds, so a light far from the eye still has a
//	cone. A camera-anchored substitute silently loses every light further away
//	than its own radius.
//	The SUM is tonemapped, not each light. This pass writes raw additive HDR
//	into the volumetric accumulator and the combine applies the curve once,
//	because tonemap(a)+tonemap(b) != tonemap(a+b).
//	Scene depth is attached and tested, never written. A body that resolves
//	occlusion through the depth test alone - rather than by reading the
//	position target - must still be occluded by the world.
//	A light contributes exactly once per sample. A point light's sub-volumes
//	are separated by their own light frusta, handed to the vertex body as clip
//	planes; no two of them may light the same sample.
//	The image bound under s_smap is the one the m_shadow transform uploaded
//	beside it was built from. A mismatch is a wrong shadow rather than a
//	missing one.

//	The slice volume the vertex body consumes: one quad per slice over the
//	unit cube, corners (0,0,t) (0,1,t) (1,0,t) (1,1,t) with t stepping 0..1
//	across the slice count, six indices per quad in the order 0,1,2,2,1,3.
//	Declared POSITION/FLOAT3, which is the input the vertex body takes; the
//	unit cube IS the whole stream and the light's own bounds arrive as a
//	constant, so this buffer is built once and never rewritten.
//
//	Invariant: t is a NORMALISED slice ordinate over R5_VOLUMETRIC_SLICES,
//	which is the denominator the light's authored-quality arm normalises
//	intensity by. It is a contract shared with the vertex body: changing it
//	alone changes slice spacing and with it the weight every slice carries.
//
//	Capacity is separate from that denominator and larger, because the
//	distance-faded arm selects its count against its own, higher budget. The
//	buffer is sized to the largest count either arm can select, so no
//	selected count is ever clamped or renormalised - the draw uses the count
//	and the fraction exactly as chosen.

//	Built on first use rather than at device creation: the shader compiler is
//	not guaranteed up that early, and a failure here must degrade this pass
//	alone, never the device.
static BOOL r5_vol_slice_geom_ensure()
{
	if (g_vol_slice_tried)
		return g_vol_slice_ready;
	g_vol_slice_tried = TRUE;

	static D3DVERTEXELEMENT9 layout[] = {
		{0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
		D3DDECL_END(),
	};
	//	T spans 0..1 across R5_VOLUMETRIC_SLICES, and the slices beyond that
	//	continue the same spacing rather than rescaling it: a draw asking for
	//	more than the base count is asking for a longer run of the same
	//	ordinate, which is what its own larger budget means.
	Fvector verts[R5_VOLUMETRIC_SLICE_CAPACITY * 4];
	const float dt = 1.f / float(R5_VOLUMETRIC_SLICES - 1);
	for (u32 i = 0; i < R5_VOLUMETRIC_SLICE_CAPACITY; ++i)
	{
		const float t = float(i) * dt;
		verts[i * 4 + 0].set(0.f, 0.f, t);
		verts[i * 4 + 1].set(0.f, 1.f, t);
		verts[i * 4 + 2].set(1.f, 0.f, t);
		verts[i * 4 + 3].set(1.f, 1.f, t);
	}
	u16 idx[R5_VOLUMETRIC_SLICE_CAPACITY * 6];
	for (u32 i = 0; i < R5_VOLUMETRIC_SLICE_CAPACITY; ++i)
	{
		const u16 base = u16(i * 4);
		idx[i * 6 + 0] = base;
		idx[i * 6 + 1] = u16(base + 1);
		idx[i * 6 + 2] = u16(base + 2);
		idx[i * 6 + 3] = u16(base + 2);
		idx[i * 6 + 4] = u16(base + 1);
		idx[i * 6 + 5] = u16(base + 3);
	}
	if (FAILED(dx10BufferUtils::CreateVertexBuffer(&g_vol_slice_vb, verts, u32(sizeof(verts)))) ||
	    FAILED(dx10BufferUtils::CreateIndexBuffer(&g_vol_slice_ib, idx, u32(sizeof(idx)))))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK vol spot: volumetric slice buffer creation failed");
		return FALSE;
	}
	g_vol_slice_geom.create(layout, g_vol_slice_vb, g_vol_slice_ib);
	if (!g_vol_slice_geom)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK vol spot: volumetric slice geometry creation failed");
		return FALSE;
	}
	g_vol_slice_ready = TRUE;
	return TRUE;
}

static void r5_vol_slice_geom_destroy()
{
	g_vol_slice_geom.destroy();
	_RELEASE(g_vol_slice_vb);
	_RELEASE(g_vol_slice_ib);
	g_vol_slice_ready = FALSE;
	g_vol_slice_tried = FALSE;
}


//	R4's material response table: diffuse in R against dot(L,N), specular in G
//	against dot(H,N), one slice per material index. A pure function of the
//	index and never an authored asset, so it is generated on the CPU under
//	R4's own registry alias and R4's own extents.
//
//	It MUST be a volume. The corpus declares Texture3D s_material, and a flat
//	view bound to that slot is rejected and replaced by the transparent-black
//	stand-in - which zeroes the WHOLE table, diffuse response included, not
//	just the specular term.
static ref_texture g_material_lut;

//	Idempotent. Callers invoke this only when their own mounted table reflects
//	s_material, so a closure that never samples the table never allocates it.
static BOOL r5_material_lut_ensure()
{
	if (g_material_lut)
		return TRUE;

	const u32 w = TEX_material_LdotN, h = TEX_material_LdotH, d = TEX_material_Count;
	xr_vector<u8> data;
	data.resize(size_t(w) * h * d * 2);
	for (u32 slice = 0; slice < d; ++slice)
	{
		for (u32 y = 0; y < h; ++y)
		{
			for (u32 x = 0; x < w; ++x)
			{
				const float ld = float(x) / float(w - 1);
				float ls = (float(y) / float(h - 1) + EPS_S) * powf(ld, 1.f / 32.f);
				float fd = 0.f, fs = 0.f;
				switch (slice)
				{
				case 0: fd = powf(ld, 0.75f); fs = powf(ls, 16.f) * 0.5f; break;
				case 1: fd = powf(ld, 0.90f); fs = powf(ls, 24.f); break;
				case 2: fd = ld; fs = powf(ls * 1.01f, 128.f); break;
				default:
					{
						const float s0 = _abs(1.f - _abs(0.05f * _sin(33.f * ld) + ld - ls));
						const float s1 = _abs(1.f - _abs(0.05f * _cos(33.f * ld * ls) + ld - ls));
						const float s2 = _abs(1.f - _abs(ld - ls));
						fd = ld;
						fs = powf(_max(_max(s0, s1), s2), 24.f) * powf(ld, 1.f / 7.f);
					}
					break;
				}
				s32 _d = clampr(iFloor(fd * 255.5f), 0, 255);
				s32 _s = clampr(iFloor(fs * 255.5f), 0, 255);
				//	The saturated corner texel every slice carries. Deliberate,
				//	not a consequence of the formulae above.
				if (y == h - 1 && x == w - 1)
				{
					_d = 255;
					_s = 255;
				}
				//	Slice-major, and the two bytes written explicitly: R is
				//	diffuse, G is specular, which is the order the corpus
				//	swizzle expects to find them in.
				u8* p = &data[(size_t(slice) * h * w + size_t(y) * w + x) * 2];
				p[0] = u8(_d);
				p[1] = u8(_s);
			}
		}
	}

	VK_TextureRegistry::Desc desc;
	desc.width = w;
	desc.height = h;
	desc.depth = d;
	desc.mips = 1;
	desc.layers = 1;
	desc.format = VK_FORMAT_R8G8_UNORM;
	VkImage img = TexturesVK.Create(r2_material, desc, &data[0], data.size());
	if (VK_NULL_HANDLE == img)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK material: %ux%ux%u LUT creation failed, every lit pass that samples "
		    "s_material reads the black stand-in", w, h, d);
		return FALSE;
	}
	g_material_lut.create(r2_material);
	g_material_lut->surface_set((ID3DBaseTexture*)img);
	//	Surface_set took its own reference; drop the creation one so teardown
	//	actually retires the image.
	TexturesVK.Release(img);
	return TRUE;
}

//	R4's smp_material state: linear min/mag, no mip filter, clamped U and V,
//	WRAPPED W. W addresses the material index, and the flora index sits
//	outside the four slices, so the wrap is what lands it back on slice 0 -
//	a clamped W would pin it to the metal slice instead.
static void r5_prog_smp_material(R_constant_table& table, SimulatorStates& code)
{
	const R_constant* M = table.get("smp_material");
	if (!M)
		return;
	const u32 slot = u32(M->samp.index);
	code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
	code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
	code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
	code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
}

//	The sun shadow pass's own jitter table, distinct from the AO and
//	screen-space families: same generation shape, its own registry name, so
//	one pass regenerating its noise cannot disturb another's.
static ref_texture g_sun_jitter;

//	R4's whole noise table, not just the slot the stock body samples: R4
//	binds jitter0..jitter4 and jitterMipped into every element that asks for
//	jitter, so the renderer must supply all of them or an override reaching
//	for another slot silently reads a stand-in. The bind step takes whatever
//	the reflection actually asks for. The last index is the HBAO
//	direction/distance texture: different format and different fill from the
//	first four.
static ref_texture g_ssao_jitter[TEX_jitter_count];
static ref_texture g_ssao_jitter_mipped;
//	Defined with the rest of the AO family further down; declared here
//	because the passes that demand the noise table precede it.
static BOOL r5_ssao_jitter_ensure();
static BOOL r5_sun_jitter_ensure()
{
	if (g_sun_jitter)
		return TRUE;
	//	R4_rendertarget.cpp verbatim, including the exact color_rgba(sA.x,
	//	sA.y, sB.y, sB.x) byte order: shadow.h's J0.xy/ J0.wz swizzle only
	//	recovers the intended two 2D offset vectors if the R8G8B8A8 view of
	//	this packing matches R4's bit-for-bit.
	const u32 size = 64;
	struct Pair { int x, y; };
	auto generate_jitter = [](u32* dest, u32 elem_count)
	{
		const int cmax = 8;
		svector<Pair, cmax> samples;
		int guarded = 0;
		while (samples.size() < elem_count * 2)
		{
			Pair test;
			test.x = ::Random.randI(0, 256);
			test.y = ::Random.randI(0, 256);
			BOOL valid = TRUE;
			for (u32 t = 0; t < samples.size(); t++)
			{
				int dist = _abs(test.x - samples[t].x) + _abs(test.y - samples[t].y);
				if (dist < 32)
				{
					valid = FALSE;
					break;
				}
			}
			if (valid)
			{
				samples.push_back(test);
				guarded = 0;
			}
			else if (++guarded >= 1024)
			{
				samples.push_back(test);
				guarded = 0;
			}
		}
		for (u32 it = 0; it < elem_count; ++it, ++dest)
			*dest = color_rgba(samples[2 * it].x, samples[2 * it].y,
			                  samples[2 * it + 1].y, samples[2 * it + 1].x);
	};
	xr_vector<u32> data;
	data.resize(size * size);
	for (u32 base = 0; base < size * size; base += 4)
	{
		const u32 count = (size * size - base < 4) ? (size * size - base) : 4;
		generate_jitter(&data[base], count);
	}
	const void* mips[1] = { &data[0] };
	VkImage img = TexturesVK.Create2D("$user$sun_jitter_0", size, size,
	                                  VK_FORMAT_R8G8B8A8_SNORM, 1, mips);
	if (VK_NULL_HANDLE == img)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK composite: sun jitter texture creation failed");
		return FALSE;
	}
	g_sun_jitter.create("$user$sun_jitter_0");
	g_sun_jitter->surface_set((ID3DBaseTexture*)img);
	TexturesVK.Release(img);
	return TRUE;
}

//	R4's moving cloud projection for the sun term, built from the frame's wind
//	direction and velocity. R4 keeps one wind-drift accumulator per
//	accumulation site (accum_direct / accum_direct_cascade) and advances it
//	by 0.005*w_speed*dt every call; the cascade site is called once per
//	cascade, so its clouds drift at the full authored rate, not a fraction
//	of it. This is R5's only such builder: `advance=true` (once per cascade
//	call) advances the accumulator and rebuilds the projection; `advance=false`
//	hands the scene combine whatever the cascade loop already built this
//	frame, unadvanced, since both must sample the same clouds in the same
//	frame.
static const Fmatrix& r5_sun_clouds_xform(bool advance)
{
	static Fmatrix s_xform = Fidentity;
	static float s_shift = 0.f;
	if (!advance)
		return s_xform;
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return s_xform;

	const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
	Fmatrix inv_view;
	inv_view.invert(Device.mView);
	Fmatrix m_xform;
	//	R4 builds this projection from the adapted sun direction, not from the
	//	environment vector - the cloud shadow has to travel along the same sun
	//	the lighting and the cascades use.
	Fvector direction = RImplementation.GetSunDirection();
	const float w_dir = E.wind_direction;
	float w_speed = E.wind_velocity * 0.001f;
	clamp(w_speed, 0.1f, 1.0f);
	Fvector normal;
	normal.setHP(-w_dir, 0.f);
	s_shift -= 0.005f * w_speed * Device.fTimeDelta;
	Fvector position;
	position.set(0.f, 0.f, 0.f);
	m_xform.build_camera_dir(position, direction, normal);
	Fvector localnormal;
	m_xform.transform_dir(localnormal, normal);
	localnormal.normalize();
	s_xform.mul(m_xform, inv_view);
	m_xform.scale(0.002f, 0.002f, 1.f);
	s_xform.mulA_44(m_xform);
	m_xform.translate(localnormal.mul(s_shift));
	s_xform.mulA_44(m_xform);
	return s_xform;
}

//	Preserving through the transition (a capture's destination);
//	`stage_before`/`access_before` are then the producer of whatever the image
//	is CURRENTLY thought to hold, which the transfer stage's read/write still
//	has to order after even though the layout transition itself discards it.
struct r5_blit_side
{
	VkImage image;
	u32 w, h;
	VkImageLayout layout_before, layout_after;
	VkPipelineStageFlags2 stage_before, stage_after;
	VkAccessFlags2 access_before, access_after;
};

//
//	That one shape is factored out into r5_transfer_blit below, still exactly
//	this barrier/blit/barrier sequence, so rtPDA's capture and rtSVP's
//	capture into rt_secondVP are the same blit implementation called with
//	different images - not a second one.
static void r5_transfer_blit(VkCommandBuffer cmd, const r5_blit_side& src, const r5_blit_side& dst)
{
	const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

	VkImageMemoryBarrier2 to_transfer[2]{};
	to_transfer[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
	to_transfer[0].srcStageMask = src.stage_before;
	to_transfer[0].srcAccessMask = src.access_before;
	to_transfer[0].dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	to_transfer[0].dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	to_transfer[0].oldLayout = src.layout_before;
	to_transfer[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	to_transfer[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_transfer[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_transfer[0].image = src.image;
	to_transfer[0].subresourceRange = range;
	to_transfer[1] = to_transfer[0];
	to_transfer[1].srcStageMask = dst.stage_before;
	to_transfer[1].srcAccessMask = dst.access_before;
	to_transfer[1].dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	to_transfer[1].oldLayout = dst.layout_before;
	to_transfer[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	to_transfer[1].image = dst.image;
	r5_barrier(cmd, to_transfer, 2);

	VkImageBlit blit{};
	blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	blit.srcOffsets[1] = {int(src.w), int(src.h), 1};
	blit.dstSubresource = blit.srcSubresource;
	blit.dstOffsets[1] = {int(dst.w), int(dst.h), 1};
	vkCmdBlitImage(cmd,
	               src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	               dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	               1, &blit, VK_FILTER_LINEAR);

	VkImageMemoryBarrier2 after[2]{};
	after[0] = to_transfer[0];
	after[0].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	after[0].srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	after[0].dstStageMask = src.stage_after;
	after[0].dstAccessMask = src.access_after;
	after[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	after[0].newLayout = src.layout_after;
	after[1] = after[0];
	after[1].srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	after[1].dstStageMask = dst.stage_after;
	after[1].dstAccessMask = dst.access_after;
	after[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	after[1].newLayout = dst.layout_after;
	after[1].image = dst.image;
	r5_barrier(cmd, after, 2);
}

//	Full-resolution extent (rt_tempzb is created at m_width/m_height, same as
//	rt_Depth), so this is a same-size, same-format, single-aspect copy - always
//	supported, and it sidesteps the depth-blit filter restriction (VK requires
//	NEAREST for depth formats, and VK_FORMAT_FEATURE_BLIT_SRC/ DST_BIT is not
//	guaranteed for a depth format at all) for zero benefit here.
static void r5_transfer_copy_depth(VkCommandBuffer cmd, const r5_blit_side& src, const r5_blit_side& dst)
{
	const VkImageSubresourceRange range{VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1};

	VkImageMemoryBarrier2 to_transfer[2]{};
	to_transfer[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
	to_transfer[0].srcStageMask = src.stage_before;
	to_transfer[0].srcAccessMask = src.access_before;
	to_transfer[0].dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	to_transfer[0].dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	to_transfer[0].oldLayout = src.layout_before;
	to_transfer[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	to_transfer[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_transfer[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	to_transfer[0].image = src.image;
	to_transfer[0].subresourceRange = range;
	to_transfer[1] = to_transfer[0];
	to_transfer[1].srcStageMask = dst.stage_before;
	to_transfer[1].srcAccessMask = dst.access_before;
	to_transfer[1].dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	to_transfer[1].oldLayout = dst.layout_before;
	to_transfer[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	to_transfer[1].image = dst.image;
	r5_barrier(cmd, to_transfer, 2);

	VkImageCopy region{};
	region.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
	region.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
	region.extent = {src.w, src.h, 1};
	vkCmdCopyImage(cmd,
	               src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	               dst.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
	               1, &region);

	VkImageMemoryBarrier2 after[2]{};
	after[0] = to_transfer[0];
	after[0].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	after[0].srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	after[0].dstStageMask = src.stage_after;
	after[0].dstAccessMask = src.access_after;
	after[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	after[0].newLayout = src.layout_after;
	after[1] = after[0];
	after[1].srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	after[1].dstStageMask = dst.stage_after;
	after[1].dstAccessMask = dst.access_after;
	after[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	after[1].newLayout = dst.layout_after;
	after[1].image = dst.image;
	r5_barrier(cmd, after, 2);
}

//	R4 caches the resolved mode once at options-derive time, so a console
//	change to r3_minmax_sm needs a vid_restart to take effect; recomputing live
//	here means this file's target CREATION gate (Create(), below - the only place
//	the deviation is observable, since it decides whether rt_smap_minmax exists
//	at all) still only re-evaluates at the same vid_restart-only cadence Create()
//	itself runs on, so the observable quirk (mode changes need a restart) is
//	preserved; only the internal recompute mechanism differs.
static u32 r5_minmax_sm_mode()
{
	u32 mode = ps_r3_minmax_sm;
	if (mode != CRender::MMSM_AUTODETECT)
		return mode;
	mode = CRender::MMSM_OFF;
	const u32 vendor = HWVK.physical_device_props.vendorID;
	if (0x1002 == vendor) // AMD
	{
		if (ps_r_sun_quality >= 3)
			mode = CRender::MMSM_AUTO;
		else if (ps_r_sun_shafts >= 2)
			mode = CRender::MMSM_AUTODETECT;
	}
	else if (0x10DE == vendor) // NVIDIA
	{
		if (ps_r_sun_shafts >= 2)
			mode = CRender::MMSM_AUTODETECT;
	}
	return mode;
}

//	Candidates but could not distinguish the SSFX-family ones. size+crc32 of
//	the mounted payload, matched offline against each candidate mod's copy,
//	pins the winner per file with zero inference. DedicatedOnly; ~a dozen small
//	reads at Create() time, never per frame.
static void r5_log_corpus_pin()
{
	//	dxdebug only: diagnostic answering a specific dispute, and the
	//	dedicated sink it logs to is a debug-run artifact anyway. Checked
	//	before the latch so a later dxdebug run after a device reset still
	//	fingerprints once. FS.exist/r_open resolve through the SAME
	//	$game_shaders$ registry the corpus compiles use (r5_pp_corpus_compile),
	//	so the fingerprint is byte-true to what the loader sees.
	if (!RenderDebug::Enabled())
		return;
	static bool logged = false;
	if (logged)
		return;
	logged = true;
	static LPCSTR const contested[] = {
		"combine_1.ps", "accum_base.ps", "lmodel.h", "common_brdf.h",
		"pbr_brdf.h", "depth_of_field.ps", "screenspace_dof.h",
		"effects_rain.ps", "ssfx_taa.ps", "screenspace_fog.h",
		"check_screenspace.h", "night_vision.h",
	};
	for (LPCSTR name : contested)
	{
		string_path rel, full;
		xr_strcpy(rel, "r3\\");
		xr_strcat(rel, name);
		if (!FS.exist(full, "$game_shaders$", rel))
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK corpus pin: r3\\%s ABSENT", name);
			continue;
		}
		IReader* file = FS.r_open(full);
		if (!file)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK corpus pin: r3\\%s unreadable", name);
			continue;
		}
		const u32 crc = crc32(file->pointer(), file->length());
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK corpus pin: r3\\%s %u bytes crc %08x", name, u32(file->length()), crc);
		FS.r_close(file);
	}
}

BOOL CRenderTarget::Create()
{
	//	Before the size early-out below, so the names are valid for any phase
	//	that can run against this target. Released in Destroy().
	m_const_names.init();
	m_width = Device.dwWidth;
	m_height = Device.dwHeight;
	if (0 == m_width || 0 == m_height)
		return FALSE;

	//	One-shot mounted-corpus fingerprint - see r5_log_corpus_pin's own
	//	header comment for the VFS-winner dispute this settles.
	r5_log_corpus_pin();

	rt_Position.create(r2_RT_P, m_width, m_height, D3DFMT_A16B16G16R16F);
	//	R4's mrtmixdepth/"NV50" branch (r4_rendertarget.cpp) - the one every
	//	Vulkan-capable GPU takes, since mixed-depth MRT is baseline here, not
	//	an optional path. HDR10 widens to float; SDR keeps R4's normal 8-bit
	//	target.
	rt_Color.create(r2_RT_albedo, m_width, m_height,
	                 ps_r4_hdr10_on ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8);
	rt_Heat.create(r2_RT_heat, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_MotionVectors.create(r2_RT_ssfx_motion_vectors, m_width, m_height, D3DFMT_A16B16G16R16F);
	rt_Depth.create(r2_RT_depth, m_width, m_height, D3DFMT_D24S8);
	//	3DSS: R4's own literal - no r2_RT_constant exists for it
	//	(r4_rendertarget.cpp uses the string directly too).
	rt_tempzb.create("$user$temp_zb", m_width, m_height, D3DFMT_D24S8);
	//	R4's exact registry aliases/size/format - see rt_ssfx_taa's own header
	//	comment (r5_rendertarget.h) for the full R4 citation. Unconditional,
	//	same reasoning as rt_ssfx_volumetric/rt_ssfx_rain.
	rt_ssfx_taa.create(r2_RT_ssfx_taa, m_width, m_height, D3DFMT_A16B16G16R16F);
	rt_ssfx_accum.create(r2_RT_ssfx_accum, m_width, m_height, D3DFMT_A16B16G16R16F);
	if (!rt_ssfx_taa || !rt_ssfx_accum)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SSFX TAA history/scratch unavailable, phase_ssfx_taa will stay idle");
	//	A8R8G8B8 is enough: the shaders store offset*0.5+0.5, so the range is
	//	0..1 and eight bits per axis is what R4 ships.
	//
	//	ITS OWN registry NAME, not R4's r2_RT_generic1. Both _CreateRT and
	//	_CreateTexture are name-keyed maps that return the EXISTING entry for a
	//	duplicate name (ResourceManager_Resources.cpp _CreateRT/_CreateTexture),
	//	and rt_bloom_src below asked for r2_RT_generic1 too - so the two ref_rt
	//	resolved to ONE CRT and one VkImage. R4 can share that name because it
	//	reuses rt_Generic_1 SEQUENTIALLY: combine_1 writes the high image, bloom
	//	consumes it, and only then is it cleared and redrawn as the distortion
	//	mask (r4_rendertarget_phase_combine.cpp). R5 needs both at once -
	//	render_scene_distort writes the mask BEFORE the composite, which then
	//	writes the high image to the same slot - so sharing made the composite
	//	bind one image as colour attachment 1 and as s_distort in the same draw
	//	(a feedback loop, and the descriptor's SHADER_READ_ONLY layout disagrees
	//	with the attachment transition). Distortion has been reading the bloom
	//	high image ever since. Nothing in the R5 build resolves "$user$generic1"
	//	by name - blender_combine.cpp is not in xrRender_R5.vcxproj and every
	//	consumer here binds through the ref_rt - so the name is free to change.
	rt_Distort.create("$user$distort", m_width, m_height, D3DFMT_A8R8G8B8);

	//	R4's rt_fakescope (r4_rendertarget.cpp: create(r2_RT_scopert, w, h,
	//	A8R8G8B8), "$user$scopeRT"). Nothing in the engine writes it; it
	//	exists so by-name consumers (nightvision/fakescope "s_scope", scripted
	//	scope blenders) resolve a real full-size target instead of a
	//	name-keyed texture that never gets a surface. fakescope_init's
	//	ref_texture create(r2_RT_scopert) shares this entry by name. A
	//	failure is logged and non-fatal: the 1x1 stand-in path still covers it.
	rt_ScopeRT.create(r2_RT_scopert, m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_ScopeRT)
		VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK targets: scope RT (%ux%u) unavailable, s_scope reads the stand-in", m_width, m_height);

	//	Sun shadow map. UNCONDITIONAL, as R4's is: r4_rendertarget.cpp creates
	//	it with no gate at all (HW_smap is always TRUE on DX10+). The old
	//	R5-only console gate had no R4 analogue, and its default of 0 meant
	//	the shipped renderer had no sun shadows at all -
	//	an R5-only switch whose default selected non-R4 behaviour, which the
	//	operating rules forbid. Gate and cvar both deleted.
	//
	//	Sized from o.smapsize, again as R4 does. It was hardcoded 2048 while
	//	the SMAP_size shader define followed o.smapsize, so -smap1536/2560/
	//	3072/4096 moved the define and not the target and every texel offset
	//	the shader computed would have been against the wrong resolution.
	m_smap_size = RImplementation.o.smapsize;
	//	One map per cascade at o.smapsize. R4 reuses a SINGLE map, re-rendering it
	//	per cascade and accumulating the sun between renders
	//	(R_sun.cpp render_sun_cascade -> accum_direct_cascade). R5 cannot follow
	//	that shape: every cascade map is rendered up front (render_scene_smap),
	//	and the sun is then accumulated by ONE sun_accum() call inside
	//	phase_accumulate's accumulator scope (after its colour clear, with a
	//	no-blend mounted element that replaces what it finds), so there is no
	//	per-cascade accumulate to interleave with a single reused map. Each
	//	cascade is its own hull draw reading its own map, and a finer cascade
	//	retires the stencil marker of every pixel it lights, so each pixel is
	//	lit by exactly the finest cascade containing it - which is what R4's
	//	prev-xform exclusion achieves - at the cost of two extra depth targets.
	//	Depth format below is a REQUEST token, not the device format. R4
	//	branches on vendor here (D3DFMT_D32F_LOCKABLE on AMD, D24X8 elsewhere)
	//	because D3D hands the token straight to the API; r5_d3dfmt_to_vk instead
	//	maps D3DFMT_D32F_LOCKABLE to the depth-ONLY VK_FORMAT_D32_SFLOAT (32-bit
	//	float depth, matching R4 on AMD, at 4 B/texel) wherever the device can
	//	attach, sample and linearly filter it, and every shadow map asks for that
	//	token: nothing samples a shadow map's stencil, so the S8 plane the old
	//	D24S8 request bought (8 B/texel) was pure waste. Scene depth keeps
	//	D24S8 (HWVK.depth_stencil_format) because the light-mask stencil needs
	//	it. A vendor branch here would be a no-op. Do not add one.
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
	{
		string256 nm;
		if (0 == c)
			xr_strcpy(nm, sizeof(nm), r2_RT_smap_depth);
		else
			xr_sprintf(nm, sizeof(nm), "%s_%u", r2_RT_smap_depth, c);
		rt_smap[c].create(nm, m_smap_size, m_smap_size, D3DFMT_D32F_LOCKABLE);
		if (!rt_smap[c])
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: shadow cascade %u (%ux%u) failed", c, m_smap_size, m_smap_size);
			if (0 == c)
				m_smap_size = 0;
		}
	}

	//	Quarter-res R32F reduction of the near cascade's raw depth, R4's
	//	rt_smap_depth_minmax (r4_rendertarget.cpp: created "only
	//	if(o.dx10_minmax_sm)", size/4 x size/4, D3DFMT_R32F). Gated the same
	//	way here - r5_minmax_sm_mode() != MMSM_OFF - so a GPU/settings
	//	combination that resolves the mode off never allocates the target at
	//	all, matching R4's own quirk that flipping the mode needs a target
	//	rebuild (vid_restart on R4, this Create() on R5) to take effect.
	if (rt_smap[0] && CRender::MMSM_OFF != r5_minmax_sm_mode())
	{
		const u32 mm_size = _max(m_smap_size / 4, 1u);
		//	R4's own registry name (r2_RT_smap_depth_minmax), not a private
		//	"$user$smap_minmax": anything that resolves the min/max map by
		//	name - mounted shaders, scripted blenders - looks up R4's alias.
		rt_smap_minmax.create(r2_RT_smap_depth_minmax, mm_size, mm_size, D3DFMT_R32F);
		if (!rt_smap_minmax)
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: minmax shadow map (%ux%u) failed, near cascade stays on the fixed 4-tap path", mm_size, mm_size);
	}

	//	The rain shelter map, small and unconditional: wet-surface shelter
	//	needs it even with sun shadows off, and R4's sub-rect economy (share
	//	the sun map, re-render the sun after) has nothing to buy here. R4's
	//	exact cap: `_min(o.smapsize, ps_r3_dyn_wet_surf_sm_res)` - the rain
	//	shelter map never exceeds whatever the sun/spot shadow maps are
	//	configured for, regardless of how high the console cvar (range 64-2048)
	//	is pushed. The previous clampr(...128, 2048) ignored o.smapsize
	//	entirely, so a -smap1024 run could still allocate a 2048 rain map
	//	(over-budget) or a -smap256 run could still get 128 (under it, since
	//	the fixed floor didn't track smapsize down either) - both diverge from
	//	R4's live, smapsize-relative cap.
	m_rain_smap_size = _min(RImplementation.o.smapsize, u32(ps_r3_dyn_wet_surf_sm_res));
	rt_rain_smap.create("$user$rain_smap", m_rain_smap_size, m_rain_smap_size, D3DFMT_D32F_LOCKABLE);
	if (!rt_rain_smap)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: rain shelter map %ux%u failed, shelter disabled",
		    m_rain_smap_size, m_rain_smap_size);
		m_rain_smap_size = 0;
	}

	//	Per-light spot shadow map, unconditional like the rain map above - ONE
	//	physical target reused serially across lights - see the header's
	//	rt_spot_smap comment for that storage decision. rt_spot_smap is an
	//	ALIAS into the bucket cache (rt_spot_smap_bucket[], header comment)
	//	rather than the sole owner of its own allocation, so this bootstraps
	//	the 1024 bucket (s_smap_bucket_sizes[1] above) directly -
	//	ensure_spot_smap_size's own null guard assumes this call already ran.
	//	1024x1024 is a deliberate flat choice: this lights a torch/lamp radius,
	//	not the sun's whole view, and nothing here scales it with o.smapsize
	//	the way the sun cascades do. Bucket names are now size-suffixed
	//	("$user$spot_smap_1024"), not the bare pre-bucket "$user$spot_smap" -
	//	any external tooling keyed on the old literal name should target the
	//	specific bucket size it wants to inspect instead.
	rt_spot_smap_bucket[1].create("$user$spot_smap_1024", 1024, 1024, D3DFMT_D32F_LOCKABLE);
	rt_spot_smap = rt_spot_smap_bucket[1];
	if (!rt_spot_smap)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: spot shadow map creation failed; required shadow-map rendering cannot proceed");

	//	One point light's worth of six
	//	face maps at a time - see the header comment on rt_point_smap for
	//	why six flat targets rather than a cube image, and for how every
	//	shadowing point light reuses this same set
	//	serially. Same 1024x1024 flat shape and depth-format selection as
	//	rt_spot_smap above;
	//	unconditional creation, same bucket-bootstrap reasoning - each
	//	face gets its own four-bucket cache (rt_point_smap_bucket[face][]).
	for (u32 f = 0; f < 6; ++f)
	{
		string64 nm;
		xr_sprintf(nm, "$user$point_smap_%u_1024", f);
		rt_point_smap_bucket[f][1].create(nm, 1024, 1024, D3DFMT_D32F_LOCKABLE);
		rt_point_smap[f] = rt_point_smap_bucket[f][1];
	}
	if (!rt_point_smap[0])
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: point shadow map creation failed; required shadow-map rendering cannot proceed");

	//	Dynamic light accumulation, additive. Same format R4 uses
	//	(r4_rendertarget.cpp): four 16-bit floats, additive blend.
	rt_Accumulator.create(r2_RT_accum, m_width, m_height, D3DFMT_A16B16G16R16F);

	//	Volumetric spot accumulation - R4's rt_Generic_2 (r2_types.h: "Igor:
	//	for volumetric lights"), same registry name so shader resolution
	//	matches R4's, same format as rt_Accumulator for the same reason
	//	(additive, needs headroom past 1.0 before the combine pass tonemaps).
	rt_vol_spot.create(r2_RT_generic2, m_width, m_height, D3DFMT_A16B16G16R16F);

	//	Exposure metering. Formats follow r4_rendertarget.cpp: half float
	//	for the reduction, full float for the scale. R4 clears its pool here;
	//	nothing in this function can (no frame command buffer, and the targets
	//	carry no TRANSFER_DST usage), so the equivalent prime to 127/255 runs at
	//	the first phase_frame_begin - see there. Registry names are R4's, since the
	//	name is the key shader resolution goes through.
	rt_LUM_64.create(r2_RT_luminance_t64, 64, 64, D3DFMT_A16B16G16R16F);
	rt_LUM_8.create(r2_RT_luminance_t8, 8, 8, D3DFMT_A16B16G16R16F);
	for (u32 it = 0; it < 2; ++it)
	{
		string256 name;
		xr_sprintf(name, sizeof(name), "%s_%d", r2_RT_luminance_pool, it);
		rt_LUM_pool[it].create(name, 1, 1, D3DFMT_R32F);
	}
	//	R4 creates this alias beside the pool (r4_rendertarget.cpp t_LUM_dest)
	//	and surface-sets it to the live pool every frame, so its sky VS samples
	//	the adapted scale. R5 had it pinned to a 1x1 white by
	//	dxEnvironmentRender, which was harmless only while the composite also
	//	scaled sky pixels - it no longer does, so the sky had no exposure at all.
	t_LUM_dest.create(r2_RT_luminance_cur);
	//	The AO target, one R16F channel under R4's own registry name. Created
	//	only for the two paths that actually WRITE it: the mounted graphics
	//	ssao family, and HDAO at ultra, which is a real mounted compute kernel
	//	writing it as a storage image. HDAO below ultra writes nothing here -
	//	the scene composite computes that term in place - as does HBAO.
	//	Uncreated, s_occ stays unbound, the stand-in reads 0 and the
	//	composite's guard makes absent AO the identity: the designed degrade
	//	path. (An unwritten-but-bound target would be undefined image memory
	//	instead, which the guard cannot catch.)
	//
	//	This whole block runs again on every Create() - both boot and vid_restart
	//	- so ps_r_ssao's on/off split and the ultra threshold below are
	//	vid_restart-live. The o.ssao_hdao / o.ssao_hbao options are NOT: their
	//	only writer runs once, at boot, which is exact R4 parity rather than an
	//	R5 gap - see the header comment on m_ssao_mode for the full contract
	//	and phase_ssao()'s live-cvar check.
	if (ps_r_ssao == 0)
		m_ssao_mode = 0;
	else if (RImplementation.o.ssao_hdao)
		m_ssao_mode = 2;
	else if (RImplementation.o.ssao_hbao)
		m_ssao_mode = 0;
	//	R4 reaches its classic ssao-calc element through one gate only: the
	//	downsample-only arm wins whenever opt-data is on, and with blur off no
	//	AO pass runs at all. Both configurations must leave this renderer
	//	without an AO target as well - an AO target that exists is an AO target
	//	the composite samples, so producing occlusion here where R4 produces
	//	none is not a cosmetic difference.
	else if (RImplementation.o.ssao_blur_on && !RImplementation.o.ssao_opt_data)
		m_ssao_mode = 1;
	else
		m_ssao_mode = 0;
	//	Ultra latches here, same as m_ssao_mode: rt_ssao's storage-image usage
	//	bit is baked in at creation, so a later console change to ps_r_ssao
	//	cannot retroactively add it without a target rebuild.
	m_ssao_ultra = (m_ssao_mode == 2) && (ps_r_ssao > 3);
	//	Two independent device facts: one makes R16F legal as a storage image
	//	at all, the other makes a storage image with NO declared format legal,
	//	which is what a mounted kernel produces because HLSL declares an
	//	element type and leaves the format to the engine. Missing either caps
	//	AO at high rather than failing it.
	if (m_ssao_ultra && !(HWVK.has_storage_ext_formats && HWVK.has_unformatted_storage_images))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "VK AO: ultra requested but this GPU cannot write R16F as an unformatted "
		    "storage image - capping at high");
		m_ssao_ultra = FALSE;
	}
	//	The mounted AO family rasterises at half the screen on each axis while
	//	reading full-screen G-buffer constants, and this backend takes the
	//	raster extent from the bound attachment rather than from a separate
	//	viewport call, so the target itself carries that halving. HDAO writes
	//	full screen, and only its compute form writes at all - below ultra the
	//	composite computes the term in place, so there is no target to create,
	//	which is also what leaves the composite's occlusion input at its
	//	identity.
	const u32 ao_w = (m_ssao_mode == 1) ? u32(m_width / 2) : m_width;
	const u32 ao_h = (m_ssao_mode == 1) ? u32(m_height / 2) : m_height;
	if (m_ssao_mode == 1 || m_ssao_ultra)
		rt_ssao.create(r2_RT_ssao_temp, ao_w, ao_h, D3DFMT_R16F, 1, m_ssao_ultra);
	else
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK targets: AO idle (%s)",
		    ps_r_ssao == 0                    ? "ssao off"
		    : (m_ssao_mode == 2)              ? "hdao below ultra - composite-owned"
		    : RImplementation.o.ssao_hbao     ? "hbao - composite-owned"
		    : RImplementation.o.ssao_opt_data ? "opt-data on - downsample only, R4 runs no AO pass"
		                                      : "ssao blur off - R4 runs no AO pass");

	//	R4's downsampled-depth target for its opt-data AO family. Own gate, own
	//	extent rule and own format rule, none of them shared with the AO target
	//	above: half the device extent on each axis only when the half-data option
	//	is on, and a wider float on NVIDIA because that is what R4 asks for. A
	//	failure here is not fatal to the frame - the filling pass stays idle and
	//	every reader falls to the unbound-slot stand-in, which is the value R4
	//	produces when the option is off.
	if (RImplementation.o.ssao_opt_data)
	{
		const u32 hd_w = RImplementation.o.ssao_half_data ? u32(m_width / 2) : m_width;
		const u32 hd_h = RImplementation.o.ssao_half_data ? u32(m_height / 2) : m_height;
		rt_half_depth.create(r2_RT_half_depth, hd_w, hd_h,
		                     RImplementation.o.vendor_nvidia ? D3DFMT_R32F : D3DFMT_R16F);
		if (!rt_half_depth)
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK targets: half-depth (%ux%u) failed, the downsample pass stays idle and "
			    "s_half_depth reads the stand-in", hd_w, hd_h);
	}

	//	R4's shared scratch trio and prev-position history, unconditional
	//	exactly as R4 creates them - see rt_ssfx_ao/rt_ssfx_prevPos's own
	//	header comments (r5_rendertarget.h) for why this is not gated on
	//	o.ssfx_ao/o.ssfx_il the way rt_ssfx_bloom1 below IS gated on
	//	o.ssfx_bloom.
	rt_ssfx_temp.create(r2_RT_ssfx_temp, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_temp3.create(r2_RT_ssfx_temp3, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_ao.create(r2_RT_ssfx_ao, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_prevPos.create(r2_RT_ssfx_prevPos, m_width, m_height, D3DFMT_A16B16G16R16F);
	if (!rt_ssfx_temp || !rt_ssfx_temp3 || !rt_ssfx_ao || !rt_ssfx_prevPos)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SSFX AO/IL scratch unavailable, phase_ssfx_ao/phase_ssfx_il will stay idle");
	rt_ssfx_temp2.create(r2_RT_ssfx_temp2, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_il.create(r2_RT_ssfx_il, m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_ssfx_temp2 || !rt_ssfx_il)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SSFX IL scratch unavailable, phase_ssfx_il will stay idle");
	//	R4's build scratch, persistent reflection history and same-frame
	//	composite copy, unconditional exactly as R4 creates rt_ssfx/rt_ssfx_ssr
	//	- see rt_ssfx/rt_ssfx_ssr's own header comments (r5_rendertarget.h).
	//	rt_ssfx_generic_temp has no R4 create-time citation of its own (R4's
	//	rt_Generic_temp is created earlier, alongside rt_Generic_0/1 -
	//	r4_rendertarget.cpp) - same full-res A8R8G8B8 shape, created here since
	//	this is where its first R5 consumer lands.
	rt_ssfx.create(r2_RT_ssfx, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_ssr.create(r2_RT_ssfx_ssr, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_generic_temp.create("$user$generic_temp", m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_ssfx || !rt_ssfx_ssr || !rt_ssfx_generic_temp)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SSFX SSR scratch unavailable, phase_ssfx_ssr will stay idle");
	//	R4's screen-space shadow targets, gated at create time on o.ssfx_sss -
	//	R4's own choice - see rt_ssfx_sss's own header comment
	//	(r5_rendertarget.h) for the contrast against rt_ssfx_ao/rt_ssfx above.
	if (RImplementation.o.ssfx_sss)
	{
		rt_ssfx_sss.create(r2_RT_ssfx_sss, m_width, m_height, D3DFMT_A8R8G8B8);
		rt_ssfx_sss_ext.create(r2_RT_ssfx_sss_ext, m_width, m_height, D3DFMT_A8R8G8B8);
		rt_ssfx_sss_ext2.create(r2_RT_ssfx_sss_ext2, m_width, m_height, D3DFMT_A8R8G8B8);
		rt_ssfx_sss_tmp.create(r2_RT_ssfx_sss_tmp, m_width, m_height, D3DFMT_A8R8G8B8);
		if (!rt_ssfx_sss || !rt_ssfx_sss_ext || !rt_ssfx_sss_ext2 || !rt_ssfx_sss_tmp)
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SSFX SSS scratch unavailable, phase_ssfx_sss will stay idle");
	}
	//	R4's water-SSR reflection save and wave height map, unconditional on
	//	the same source lines as rt_ssfx_water/rt_ssfx_water_waves in
	//	r4_rendertarget.cpp - see rt_ssfx_water's own header comment
	//	(r5_rendertarget.h).
	rt_ssfx_water.create(r2_RT_ssfx_water, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_ssfx_water_waves.create(r2_RT_ssfx_water_waves, 512, 512, D3DFMT_A8R8G8B8);
	if (!rt_ssfx_water || !rt_ssfx_water_waves)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SSFX water scratch unavailable, phase_ssfx_water_blur/waves will stay idle");
	if (RImplementation.o.ssfx_bloom)
	{
		rt_ssfx_bloom1.create(r2_RT_ssfx_bloom1, u32(m_width / 2), u32(m_height / 2), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_emissive.create(r2_RT_ssfx_bloom_emissive, m_width, m_height, D3DFMT_A8R8G8B8);
		rt_ssfx_bloom_lens.create(r2_RT_ssfx_bloom_lens, u32(m_width / 4), u32(m_height / 4), D3DFMT_A8R8G8B8);
		rt_ssfx_bloom_tmp2.create(r2_RT_ssfx_bloom_tmp2, u32(m_width / 2), u32(m_height / 2), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp4.create(r2_RT_ssfx_bloom_tmp4, u32(m_width / 4), u32(m_height / 4), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp8.create(r2_RT_ssfx_bloom_tmp8, u32(m_width / 8), u32(m_height / 8), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp16.create(r2_RT_ssfx_bloom_tmp16, u32(m_width / 16), u32(m_height / 16), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp32.create(r2_RT_ssfx_bloom_tmp32, u32(m_width / 32), u32(m_height / 32), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp64.create(r2_RT_ssfx_bloom_tmp64, u32(m_width / 64), u32(m_height / 64), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp32_2.create(r2_RT_ssfx_bloom_tmp32_2, u32(m_width / 32), u32(m_height / 32), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp16_2.create(r2_RT_ssfx_bloom_tmp16_2, u32(m_width / 16), u32(m_height / 16), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp8_2.create(r2_RT_ssfx_bloom_tmp8_2, u32(m_width / 8), u32(m_height / 8), D3DFMT_A16B16G16R16F);
		rt_ssfx_bloom_tmp4_2.create(r2_RT_ssfx_bloom_tmp4_2, u32(m_width / 4), u32(m_height / 4), D3DFMT_A16B16G16R16F);
		if (!rt_ssfx_bloom1 || !rt_ssfx_bloom_emissive || !rt_ssfx_bloom_lens || !rt_ssfx_bloom_tmp2 ||
		    !rt_ssfx_bloom_tmp4 || !rt_ssfx_bloom_tmp8 || !rt_ssfx_bloom_tmp16 || !rt_ssfx_bloom_tmp32 ||
		    !rt_ssfx_bloom_tmp64 || !rt_ssfx_bloom_tmp32_2 || !rt_ssfx_bloom_tmp16_2 || !rt_ssfx_bloom_tmp8_2 ||
		    !rt_ssfx_bloom_tmp4_2)
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SSFX bloom set unavailable, phase_ssfx_bloom will stay idle");
	}
	//	R4's exact registry aliases/format, unconditional - see
	//	rt_ssfx_volumetric's own header comment (r5_rendertarget.h) for the R4
	//	citation. Size is m_width/m_height divided by o.volsize (the volumetric
	//	extent divisor: r4.cpp's -volumetric1/2/4 switches, derived in
	//	r5_stubs.cpp), default 8 - identical to the flat literal this replaces
	//	when no switch is passed.
	rt_ssfx_volumetric.create(r2_RT_ssfx_volumetric, u32(m_width / RImplementation.o.volsize),
	                          u32(m_height / RImplementation.o.volsize), D3DFMT_A16B16G16R16F);
	rt_ssfx_volumetric_tmp.create(r2_RT_ssfx_volumetric_tmp, u32(m_width / RImplementation.o.volsize),
	                              u32(m_height / RImplementation.o.volsize), D3DFMT_A16B16G16R16F);
	if (!rt_ssfx_volumetric || !rt_ssfx_volumetric_tmp)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SSFX volumetric blur scratch unavailable, phase_ssfx_volumetric_blur will stay idle");

	//	R4's exact registry alias/size/format - see this target's own header
	//	comment (r5_rendertarget.h) for the full R4 citation. Unconditional,
	//	same reasoning as rt_ssfx_volumetric above.
	rt_ssfx_rain.create(r2_RT_ssfx_rain, u32(m_width / 8), u32(m_height / 8), D3DFMT_A8R8G8B8);
	if (!rt_ssfx_rain)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SSFX rain refraction buffer unavailable, phase_ssfx_rain will stay idle");

	//	Rain patch scratch - see the header for why this is not rt_Accumulator.
	rt_rain_patch.create("$user$rain_patch", m_width, m_height, D3DFMT_A16B16G16R16F);

	//	The bloom set, R4's shapes: rt_Generic_0/rt_Generic_1 full-screen
	//	A8R8G8B8 (r4_rendertarget.cpp) and the 256x256 chain pair
	//	(BLOOM_size_X/Y, r2_types.h). All four or none: the composite's MRT
	//	shape, the forward retarget and the final combine key on m_bloom_ok
	//	together, and a half-created set would leave an MRT frame nobody
	//	copies to the swapchain.
	rt_scene.create(r2_RT_generic0, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_bloom_src.create(r2_RT_generic1, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_bloom_1.create(r2_RT_bloom1, BLOOM_size_X, BLOOM_size_Y, D3DFMT_A8R8G8B8);
	rt_bloom_2.create(r2_RT_bloom2, BLOOM_size_X, BLOOM_size_Y, D3DFMT_A8R8G8B8);
	m_bloom_ok = rt_scene && rt_bloom_src && rt_bloom_1 && rt_bloom_2;
	if (!m_bloom_ok)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: bloom set unavailable, composite writes the swapchain directly");
	//	Same size/format as rt_scene, since it is a same-resolution copy of it
	//	- see rt_prev_color's own comment (r5_rendertarget.h) for why the
	//	source is rt_scene and not rt_Color. Registry name is R4's OWN
	//	r2_RT_ssfx_prev_frame ("$user$ssfx_prev_frame", r2_types.h) rather than
	//	an invented one - a corpus shader ported 1 from R4 that samples
	//	"s_previous_frame"/ "s_ssfx_prev_frame" (blender_smaa.cpp's
	//	s_previous_depth is a DIFFERENT R4 target, r2_RT_ssfx_prevPos - not
	//	this one) resolves against this target with zero extra plumbing when
	//	its wave lands. The WRITE trigger differs from R4's (every real scene
	//	frame here, TAA-only there - see the header comment) but the registry
	//	identity does not need to. Created unconditionally, independent of
	//	m_bloom_ok - if bloom setup fails and rt_scene never comes to exist,
	//	CaptureFrameHistory (r5.cpp/ below this file) already refuses to blit
	//	from it (SceneComposited() gate), so an rt_prev_color with no source
	//	just never gets written that session, same "infra with a dormant
	//	producer" shape rt_MotionVectors already has.
	rt_prev_color.create(r2_RT_ssfx_prev_frame, m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_prev_color)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: $user$ssfx_prev_frame unavailable, Phase 6 history consumers will read stale/black previous-frame colour");

	//	Sun shafts: R4's pair, full resolution and A8R8G8B8 exactly as
	//	r4_rendertarget.cpp creates them. Their absence costs shafts alone.
	rt_sunshafts_0.create(r2_RT_sunshafts0, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_sunshafts_1.create(r2_RT_sunshafts1, m_width, m_height, D3DFMT_A8R8G8B8);
	m_sunshafts_ok = rt_scene && rt_Position && rt_sunshafts_0 && rt_sunshafts_1;
	if (!m_sunshafts_ok)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: sunshafts pair unavailable, sun shafts disabled");

	//	SMAA: R4's two scratch targets plus the blend destination, all
	//	full-screen A8R8G8B8 exactly as r4_rendertarget.cpp creates the pair.
	//	Created unconditionally, as R4 does, so r2_smaa can be turned on from
	//	the options UI without a vid_restart; with it off nothing ever binds
	//	them. Needs the bloom set, because phase_combine_final - the pass that
	//	consumes rt_smaa_out - only runs when the composite renders offscreen.
	rt_smaa_edge.create(r2_RT_smaa_edgetex, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_smaa_blend.create(r2_RT_smaa_blendtex, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_smaa_out.create("$user$smaa_out", m_width, m_height, D3DFMT_A8R8G8B8);
	m_smaa_ok = m_bloom_ok && rt_smaa_edge && rt_smaa_blend && rt_smaa_out;
	if (!m_smaa_ok)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: SMAA targets unavailable, antialiasing disabled");

	//	The post-process hand-off buffer. Same shape as rt_scene, because it
	//	holds the same thing - the graded LDR frame - one pass later. Created
	//	unconditionally: which frames use it is an effector's decision, made
	//	per frame in pp_begin, and a target allocated on demand mid-frame is
	//	not something the VK layer supports. Its absence costs the actor
	//	post-process alone; combine_2 keeps the swapchain.
	rt_pp.create("$user$pp", m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_pp)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: post-process buffer unavailable, actor post-process disabled");
	if (!rt_LUM_8 || !rt_LUM_pool[0] || !rt_LUM_pool[1])
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: exposure metering unavailable, falling back to fixed middlegray");

	//	The 3D PDA screen capture. R4's shape exactly (r4_rendertarget.cpp):
	//	full-screen, LDR, and registered under r2_RT_ui so pda_overlay.s can
	//	resolve it by name. Created unconditionally, as R4 does - g_3d_pda is a
	//	runtime flag, not a vid_restart one.
	rt_ui_pda.create(r2_RT_ui, m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_ui_pda)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: $user$ui unavailable, the 3D PDA screen will read black");

	//	The blur octave chain and the pp-bloom source, R4's exact registry
	//	names and sizes. All eight or none: phase_pp_chain's blur/pp_bloom
	//	stages key m_ppchain_ok off every target below, the same all-or-nothing
	//	shape m_bloom_ok already uses for its own set.
	rt_blur_h_2.create(r2_RT_blur_h_2, u32(m_width / 2), u32(m_height / 2), D3DFMT_A8R8G8B8);
	rt_blur_2.create(r2_RT_blur_2, u32(m_width / 2), u32(m_height / 2), D3DFMT_A8R8G8B8);
	rt_blur_h_4.create(r2_RT_blur_h_4, u32(m_width / 4), u32(m_height / 4), D3DFMT_A8R8G8B8);
	rt_blur_4.create(r2_RT_blur_4, u32(m_width / 4), u32(m_height / 4), D3DFMT_A8R8G8B8);
	rt_blur_h_8.create(r2_RT_blur_h_8, u32(m_width / 8), u32(m_height / 8), D3DFMT_A8R8G8B8);
	rt_blur_8.create(r2_RT_blur_8, u32(m_width / 8), u32(m_height / 8), D3DFMT_A8R8G8B8);
	rt_pp_bloom.create(r2_RT_pp_bloom, m_width, m_height, D3DFMT_A8R8G8B8);
	rt_pp_scratch.create("$user$pp_chain", m_width, m_height, D3DFMT_A8R8G8B8);
	m_ppchain_ok = rt_blur_h_2 && rt_blur_2 && rt_blur_h_4 && rt_blur_4 &&
	               rt_blur_h_8 && rt_blur_8 && rt_pp_bloom && rt_pp_scratch;
	if (!m_ppchain_ok)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: blur/pp-bloom chain unavailable, blur-dependent postprocess disabled");

	//	Own latch, not folded into
	//	m_ppchain_ok - rt_dof serves DoF alone, and a DoF-specific failure
	//	must cost DoF alone, not the blur/pp_bloom pair above (same
	//	independent-degrade reasoning as their own separate latches).
	rt_dof.create(r2_RT_dof, m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_dof)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: $user$dof unavailable, depth of field disabled");

	//	Unconditional
	//	like rt_ui_pda - which frames use it is a gameplay decision
	//	(weapon zoom), not a vid_restart one. Primed at the first
	//	phase_frame_begin (see its own header comment and m_secondvp_primed).
	rt_secondVP.create(r2_RT_secondVP, m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_secondVP)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: $user$viewport2 unavailable, the scope lens will read black");

	//	The offscreen final-frame target - see its own header comment
	//	(r5_rendertarget.h). MUST match the actual swapchain extent/format
	//	exactly - a wrong-sized offscreen frame is not a degrade, it is a
	//	silently-scaled scope-camera frame captured at the wrong resolution,
	//	so this never falls back to m_width/m_height the way the screen-sized
	//	G-buffer targets above do. Both Create() call sites (boot and
	//	vid_restart) run after swapchain setup, so a zero extent or an
	//	undefined format here means CreateSwapchain itself failed this
	//	session; rt_frame is left VK_NULL_HANDLE (its member default, and
	//	Destroy()'s own reset) and presentation-suppressed frames degrade to
	//	"skipped" rather than allocating a target at the wrong resolution.
	if (HWVK.swapchain_extent.width && HWVK.swapchain_extent.height &&
	    VK_FORMAT_UNDEFINED != HWVK.swapchain_format)
		rt_frame = RenderTargetsVK.Create("r5_frame_target", HWVK.swapchain_extent.width,
		                                  HWVK.swapchain_extent.height, HWVK.swapchain_format, FALSE, FALSE);
	if (VK_NULL_HANDLE == rt_frame)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: offscreen frame target unavailable, presentation-suppressed frames will be skipped rather than shown");

	//	Unconditional like rt_ui_pda/
	//	rt_secondVP above - which frames use the menu compositor is a
	//	gameplay/UI decision (menu up or not), not a vid_restart one. Own
	//	registry names, not r2_RT_generic0/1 or rt_Distort - see the header
	//	declaration's own comment for why.
	rt_menu_color.create("$user$menu_color", m_width, m_height, D3DFMT_A8R8G8B8);
	rt_menu_mask.create("$user$menu_mask", m_width, m_height, D3DFMT_A8R8G8B8);
	if (!rt_menu_color || !rt_menu_mask)
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: menu compositor targets unavailable, PP UI falls back to the ungraded direct path");

	if (!Valid())
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK targets: G-buffer creation failed at %ux%u", m_width, m_height);
		return FALSE;
	}
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK targets: G-buffer %ux%u", m_width, m_height);
	return TRUE;
}

//	Takes the once-per-frame depth snapshot the type-2 scope-lens shaders
//	sample, so they read a static reference while the live base depth keeps
//	moving under later work. It runs between the scene draws (the dynamic and
//	particle G-buffer passes) and the HUD block, and a layout transition
//	is illegal inside an open vkCmdBeginRendering scope - the same constraint
//	r5_transfer_blit's own header comment documents - so this closes the scope,
//	runs the barrier/copy/barrier sequence via r5_transfer_copy_depth above,
//	then reopens the IDENTICAL G-buffer attachment set with LOAD (not CLEAR) so
//	the HUD draws that immediately follow this call see the untouched G-buffer
//	content, exactly as if this function had never run.
void CRenderTarget::scope3dss_tempzb_update()
{
	if (!Valid() || !rt_Depth || !rt_tempzb)
		return;
	if (!FrameLoopVK.m_frame_valid)
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
		return;

	VkImage src_img = RenderTargetsVK.ImageOf((VkImageView)rt_Depth->pZRT);
	VkImage dst_img = RenderTargetsVK.ImageOf((VkImageView)rt_tempzb->pZRT);
	if (VK_NULL_HANDLE == src_img || VK_NULL_HANDLE == dst_img)
		return;

	RenderScopeVK.End(cmd);

	//	rt_Depth: VK_RenderScope::End(cmd) ONLY calls vkCmdEndRendering plus
	//	perf bookkeeping - it does NOT transition any attachment's layout; only
	//	Set() does that (this class's own header comment, vkRenderTarget.h).
	//	rt_Depth is therefore still DEPTH_STENCIL_ATTACHMENT_OPTIMAL here,
	//	exactly the real state RenderToTarget's own raw-End precedent relies on
	//	for the swapchain (COLOR_ATTACHMENT_OPTIMAL before/after its own End()
	//	call, this file). The RCache.set_ZB/set_RT_apply reopen below runs
	//	through Set(), which performs the shader-read <-> attachment transition
	//	on ITS OWN images - but this barrier is not that path, so it must state
	//	rt_Depth's true current layout itself.
	const r5_blit_side depth_src{src_img, m_width, m_height,
		VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
		VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
		VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
		VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT};

	//	rt_tempzb: rests at SHADER_READ_ONLY_OPTIMAL both before and after - it
	//	is NEVER bound as an attachment through the normal scope machinery,
	//	only copied into (here) and sampled (models_scope_zwrite.s's "s_base"),
	//	so its resting layout never changes and its VK_RenderTargets record
	//	stays truthful without this call updating it. Real prior-frame hazard,
	//	not a discard: last frame's zwrite/ reticle draws sampled it, so the
	//	barrier below waits on that fragment-shader read before the transfer
	//	write, exactly as a persisting, every-frame-resampled target requires.
	const r5_blit_side depth_dst{dst_img, m_width, m_height,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};

	r5_transfer_copy_depth(cmd, depth_src, depth_dst);

	//	Reopen the SAME G-buffer set phase_scene_begin established - LOAD, not
	//	CLEAR, so the content this closed scope was holding (this frame's
	//	Position/Color/Heat/MotionVectors/Depth so far) survives into the HUD
	//	draws that immediately follow this call. invalidate_RT() is LOAD- BEARING
	//	here, not belt-and-braces: the raw RenderScopeVK.End(cmd) above
	//	bypassed RCache, so the staged pRT/pZB bindings are UNCHANGED by the
	//	set_RT/set_ZB calls below and ApplyRTandZB()'s m_bChangedRTorZB early-
	//	out would make set_RT_apply() a no-op - no scope reopens, and every
	//	subsequent G-buffer draw (the HUD weapon, first in line) is silently
	//	skipped as draws_no_scope. That was the "gun models do not render"
	//	smoke regression on any install with r__3Dfakescope persisted on
	//	(sentinel evidence draws no scope, of 20453 skipped). Arming the dirty
	//	flag forces ApplyRTandZB through to VK_RenderScope::Set, whose same-set
	//	no-op requires m_open (vkRenderTarget.cpp Set()) - scope closed, so it
	//	performs the real reopen with LOAD. Same cache-bust idea as
	//	set_RT_present's drop-bindings-first comment (vkR_Backend_Runtime.h).
	RCache.invalidate_RT();
	RCache.set_RT(rt_Position->pRT, 0);
	RCache.set_RT(rt_Color->pRT, 1);
	RCache.set_RT(rt_Heat->pRT, 2);
	RCache.set_RT(rt_MotionVectors->pRT, 3);
	RCache.set_ZB(rt_Depth->pZRT);
	RCache.set_RT_apply();
}


void CRenderTarget::Destroy()
{
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
		rt_smap[c].destroy();
	rt_smap_minmax.destroy();
	rt_rain_smap.destroy();
	rt_spot_smap.destroy();
	for (u32 b = 0; b < 4; ++b)
		rt_spot_smap_bucket[b].destroy();
	for (u32 f = 0; f < 6; ++f)
	{
		rt_point_smap[f].destroy();
		for (u32 b = 0; b < 4; ++b)
			rt_point_smap_bucket[f][b].destroy();
	}
	rt_ssfx_bloom1.destroy();
	rt_ssfx_bloom_emissive.destroy();
	rt_ssfx_bloom_lens.destroy();
	rt_ssfx_bloom_tmp2.destroy();
	rt_ssfx_bloom_tmp4.destroy();
	rt_ssfx_bloom_tmp8.destroy();
	rt_ssfx_bloom_tmp16.destroy();
	rt_ssfx_bloom_tmp32.destroy();
	rt_ssfx_bloom_tmp64.destroy();
	rt_ssfx_bloom_tmp32_2.destroy();
	rt_ssfx_bloom_tmp16_2.destroy();
	rt_ssfx_bloom_tmp8_2.destroy();
	rt_ssfx_bloom_tmp4_2.destroy();
	rt_ssfx_volumetric.destroy();
	rt_ssfx_volumetric_tmp.destroy();
	rt_ssfx_rain.destroy();
	//	rt_Accumulator/rt_vol_spot: name-keyed resource-manager entries created
	//	in Create() - must be torn down here too, or a subsequent Create() after
	//	vid_restart / a resolution change resolves the stale-extent target by
	//	name.
	rt_Accumulator.destroy();
	rt_vol_spot.destroy();
	rt_ui_pda.destroy();
	rt_menu_mask.destroy();
	rt_menu_color.destroy();
	//	Retired through the registry, not ref_rt::destroy() - see rt_frame's
	//	own header comment (r5_rendertarget.h). Runs here, inside
	//	~CRenderTarget()/Destroy(), which reset_begin() (r5.cpp) reaches via
	//	xr_delete(Target) BEFORE the forced RenderTargetsVK.CollectGarbage
	//	(TRUE) call in RecreateSwapchainBracket (r5_stubs.cpp) - the M1
	//	ordering this target's lifecycle depends on. VK_FrameLoop::Destroy()
	//	(vkHW.cpp) never touches this view; it owns only command/sync
	//	objects, never a render target.
	RenderTargetsVK.Destroy(rt_frame);
	rt_frame = VK_NULL_HANDLE;
	rt_secondVP.destroy();
	rt_pp_scratch.destroy();
	rt_dof.destroy();
	rt_pp_bloom.destroy();
	rt_blur_8.destroy();
	rt_blur_h_8.destroy();
	rt_blur_4.destroy();
	rt_blur_h_4.destroy();
	rt_blur_2.destroy();
	rt_blur_h_2.destroy();
	rt_ssao.destroy();
	rt_half_depth.destroy();
	rt_ssfx_temp.destroy();
	rt_ssfx_temp3.destroy();
	rt_ssfx_ao.destroy();
	rt_ssfx_prevPos.destroy();
	rt_ssfx_temp2.destroy();
	rt_ssfx_il.destroy();
	rt_ssfx.destroy();
	rt_ssfx_ssr.destroy();
	rt_ssfx_generic_temp.destroy();
	rt_ssfx_sss.destroy();
	rt_ssfx_sss_ext.destroy();
	rt_ssfx_sss_ext2.destroy();
	rt_ssfx_sss_tmp.destroy();
	rt_ssfx_water.destroy();
	rt_ssfx_water_waves.destroy();
	rt_rain_patch.destroy();
	rt_pp.destroy();
	rt_smaa_out.destroy();
	rt_smaa_blend.destroy();
	rt_smaa_edge.destroy();
	rt_sunshafts_1.destroy();
	rt_sunshafts_0.destroy();
	rt_bloom_2.destroy();
	rt_bloom_1.destroy();
	rt_bloom_src.destroy();
	rt_scene.destroy();
	rt_prev_color.destroy();
	//	Drop the borrowed surface before the pool goes away, or it is released
	//	twice. R4 does the same at teardown (r4_rendertarget.cpp).
	if (t_LUM_dest)
		t_LUM_dest->surface_set(nullptr);
	t_LUM_dest = 0;
	rt_LUM_pool[1].destroy();
	rt_LUM_pool[0].destroy();
	rt_LUM_8.destroy();
	rt_LUM_64.destroy();
	rt_ScopeRT.destroy();
	rt_Distort.destroy();
	rt_Depth.destroy();
	rt_tempzb.destroy();
	rt_MotionVectors.destroy();
	rt_ssfx_taa.destroy();
	rt_ssfx_accum.destroy();
	rt_Heat.destroy();
	rt_Color.destroy();
	rt_Position.destroy();

	//	The composite's two shader modules, for the same reason
	//	r5_triangle_shutdown exists: they are deliberately process-lifetime on
	//	the CPU side, but a surviving VkShaderModule is a validation error at
	//	vkDestroyDevice - the "2 leaked objects" the teardown log reported.
	r5_composite_shutdown();
	//	Same reason, same device-target lifecycle - its 12 kernel modules are
	//	process-lifetime on the CPU side too.
	r5_fluid_sim_shutdown();

	//	Release the docked constant names here, while the string container is
	//	still alive (Destroy() runs from ~CRenderTarget() via xr_delete(Target),
	//	long before Core._destroy() -> Memory._destroy()).
	m_const_names.clear();

	m_composite_ready = FALSE;
	m_composite_failed = FALSE;
	//	The diagnostic pass retires with it: its module and lists are freed by
	//	the same shutdown, so a surviving latch would draw with a null module.
	m_scene_debug_ready = FALSE;
	m_scene_debug_failed = FALSE;
	//	Metering has to retire with the targets its texture lists name, or the
	//	next Create leaves them pointing at freed images.
	m_lum_ready = FALSE;
	m_lum_failed = FALSE;
	m_lum_cur = 0;
	m_lum_adapt = 0.5f;
	//	AO retires the same way: r5_composite_shutdown freed the shader, state
	//	and texture list, so the flags must not survive into the next Create or
	//	phase_ssao would draw with a null module.
	m_ssao_ready = FALSE;
	m_ssao_failed = FALSE;
	m_halfdepth_ready = FALSE;
	m_halfdepth_failed = FALSE;
	m_minmax_ready = FALSE;
	m_minmax_failed = FALSE;
	m_smap_minmax_generated = FALSE;
	m_rain_ready = FALSE;
	m_rain_failed = FALSE;
	//	Accumulation retires the same way; without this reset the flags
	//	survive into the next Create and phase_accumulate draws stale.
	m_accum_ready = FALSE;
	m_accum_failed = FALSE;
	m_spot_smap_ok = FALSE;
	m_point_smap_ok = FALSE;
	//	The sun producer retires with the accumulation it writes into.
	r5_sun_accum_shutdown();
	m_sun_accum_ready = FALSE;
	m_sun_accum_failed = FALSE;
	//	Volumetric spot retires the same way accum does above - see
	//	r5_vol_spot_shutdown for what leaked (both shader modules) without it.
	r5_vol_spot_shutdown();
	m_vol_spot_ready = FALSE;
	m_vol_spot_failed = FALSE;
	r5_vol_lv_shutdown();
	m_vol_lv_ready = FALSE;
	m_vol_lv_failed = FALSE;
	//	The bloom chain and the final combine retire like the rest;
	//	m_bloom_ok is recomputed by the next Create from its targets.
	m_bloom_ok = FALSE;
	m_bloomchain_ready = FALSE;
	m_bloomchain_failed = FALSE;
	m_final_ready = FALSE;
	m_final_failed = FALSE;
	m_final_aa_ready = FALSE;
	m_final_aa_failed = FALSE;
	//	SMAA the same way; m_smaa_ok is recomputed by the next Create from its
	//	targets, and m_smaa_drew must not survive into a frame that has not run
	//	phase_smaa or combine_final would sample a freed rt_smaa_out.
	m_smaa_ok = FALSE;
	m_smaa_ready = FALSE;
	m_smaa_failed = FALSE;
	m_smaa_quality = 0;
	m_smaa_drew = FALSE;
	//	The volumetric shaft pass retires like the rest: its texture lists name
	//	rt_Position, rt_smap[2] and the exposure pool, all three of which the
	//	next Create replaces. Without this the lists survive pointing at freed
	//	images and volumetric_sun_init never re-runs to rebuild them.
	r5_volsun_shutdown();
	m_volsun_ready = FALSE;
	m_volsun_failed = FALSE;
	//	The screen-space sunshafts set, same contract - see r5_sunshafts_shutdown
	//	for what leaked (modules) and what corrupted (appended lists) without it.
	r5_sunshafts_shutdown();
	m_sunshafts_ok = FALSE;
	m_sunshafts_ready = FALSE;
	m_sunshafts_failed = FALSE;
	f_bloom_factor = 0.5f;
	//	SSFX bloom's corpus stage - own targets/latches, retires same as
	//	every other independent stage above.
	r5_ssfxbloom_shutdown();
	m_ssfxbloom_ready = FALSE;
	m_ssfxbloom_failed = FALSE;
	r5_ssfxvolblur_shutdown();
	m_ssfxvolblur_ready = FALSE;
	m_ssfxvolblur_failed = FALSE;
	m_ssfxvolcombine_ready = FALSE;
	m_ssfxvolcombine_failed = FALSE;
	m_ssfxvol_active_frame = u32(-1);
	r5_ssfxssr_shutdown();
	m_ssfxssr_ready = FALSE;
	m_ssfxssr_failed = FALSE;
	r5_ssfxsss_shutdown();
	m_ssfxsss_ready = FALSE;
	m_ssfxsss_failed = FALSE;
	r5_ssfxsssext_shutdown();
	m_ssfxsssext_ready = FALSE;
	m_ssfxsssext_failed = FALSE;
	r5_ssfxwater_shutdown();
	m_ssfxwater_ready = FALSE;
	m_ssfxwater_failed = FALSE;
	s_ssfx_water_ssr.destroy();
	m_ssfxwaterssr_ready = FALSE;
	m_ssfxwaterssr_failed = FALSE;
	//	Both water overrides retire with their latches. This release is
	//	belt-and-braces, not a leak fix: Destroy() has exactly one caller,
	//	~CRenderTarget, and CRender only ever deletes the whole target and
	//	constructs a new one (create/destroy and reset_begin/reset_end,
	//	r5.cpp), so the ref_shader would die with the object anyway. Keep the
	//	pairing regardless - a latch cleared without its reference, or the
	//	reverse, re-arms the resolve against destroyed targets the moment
	//	Destroy() gains a second caller. Null is the state the drains read as
	//	"keep each visual's own element".
	s_ssfx_water.destroy();
	m_ssfxwater_final_tried = FALSE;
	r5_ssfxfog_shutdown();
	m_ssfxfog_ready = FALSE;
	m_ssfxfog_failed = FALSE;
	r5_ssfxmblur_shutdown();
	m_ssfxmblur_ready = FALSE;
	m_ssfxmblur_failed = FALSE;
	r5_ssfxrain_shutdown();
	m_ssfxrain_ready = FALSE;
	m_ssfxrain_failed = FALSE;
	r5_ssfxtaa_shutdown();
	m_ssfxtaa_ready = FALSE;
	m_ssfxtaa_failed = FALSE;
	//	Chain retires the same way accum/bloom/SMAA do above: its texture lists
	//	name rt_scene/rt_blur_*/rt_pp_bloom, all of which the next Create
	//	replaces, and m_pp_chain must not survive into a frame that has not run
	//	phase_pp_chain, or phase_smaa/combine_final would pick a freed
	//	rt_pp_scratch. Independent blur/bloom latches (see ppblur_init's own
	//	comment) both retire here - a failure earlier in the session must not
	//	survive a target rebuild that might fix it.
	r5_ppchain_shutdown();
	m_ppchain_ok = FALSE;
	m_ppblur_ready = FALSE;
	m_ppblur_failed = FALSE;
	m_ppbloom_ready = FALSE;
	m_ppbloom_failed = FALSE;
	m_ppdof_ready = FALSE;
	m_ppdof_failed = FALSE;
	r5_ssfxao_shutdown();
	m_ssfxao_ready = FALSE;
	m_ssfxao_failed = FALSE;
	m_ssfx_copy_ready = FALSE;
	m_ssfx_copy_failed = FALSE;
	r5_ssfxil_shutdown();
	m_ssfxil_ready = FALSE;
	m_ssfxil_failed = FALSE;
	m_ppgasmask_dudv_ready = FALSE;
	m_ppgasmask_dudv_failed = FALSE;
	m_ppgasmask_drops_ready = FALSE;
	m_ppgasmask_drops_failed = FALSE;
	//	Compositor retires the same way: its texture list names
	//	rt_menu_color/rt_menu_mask, which the next Create replaces.
	r5_menu_distort_shutdown();
	m_menu_distort_ready = FALSE;
	m_menu_distort_failed = FALSE;
	m_pp_chain = 0;
	//	Prime latch, same reset reason as m_lum_primed above: vid_restart
	//	deletes and re-Creates the object, so the next phase_frame_begin must
	//	re-arm the clear against the fresh target.
	m_secondvp_primed = FALSE;
}

//	Defined further down; declared here because the passes above call them.
static SVS* r5_corpus_vs(LPCSTR vs_name, LPCSTR debug_name, R_constant_table& table,
                         SVS* reuse);
static VkShaderModule r5_pp_corpus_compile(LPCSTR ps_name, R_constant_table& table, LPCSTR debug_name);
static BOOL r5_pp_fixed_function_state(R_constant_table& table, LPCSTR sampler_req, vkState*& out);

//	The min/max shadow reduction pass: its own pipeline, reflection, resource
//	list and lifecycle, on the same discipline as the occlusion statics above.
static R_constant_table g_minmax_table;
static VkShaderModule g_minmax_ps = VK_NULL_HANDLE;
static vkState* g_minmax_state = nullptr;
static STextureList* g_minmax_tex = nullptr;
//	The mounted two-coordinate vertex stub this element pairs with. It declares
//	a real vertex stream, so the pass needs R4's own quad geometry beside it.
//	Stride is 36 bytes.
static SVS* g_minmax_vs = nullptr;
static ref_geom g_minmax_geom;

//	Four fixed physical shadow-map sizes, and the rung a requested size
//	rounds UP to. Rounding up never coarsens the density the size
//	calculation asked for; it only quantises it, which is what lets a
//	bucket switch be a pointer repoint instead of a reallocation.
static const u32 s_smap_bucket_sizes[4] = {768, 1024, 1280, 1536};

static u32 r5_smap_bucket_index(u32 size)
{
	for (u32 i = 0; i < 3; ++i)
		if (size <= s_smap_bucket_sizes[i])
			return i;
	return 3;
}

//	SMAP_size for the compiles raised inside the scope, read by
//	r5_build_shader_defines (r5_stubs.cpp). 0 keeps the configured o.smapsize.
extern u32 g_r5_smap_size_override;
struct R5SmapSizeScope
{
	u32 prev;
	explicit R5SmapSizeScope(u32 size) : prev(g_r5_smap_size_override) { g_r5_smap_size_override = size; }
	~R5SmapSizeScope() { g_r5_smap_size_override = prev; }
	R5SmapSizeScope(const R5SmapSizeScope&) = delete;
	R5SmapSizeScope& operator=(const R5SmapSizeScope&) = delete;
};

//	Whether the min/max reduction is used THIS frame. Gated on the mode,
//	on shafts being enabled with a non-trivial intensity, and for the
//	autodetect mode on screen area against the vendor's own threshold.
static bool r5_use_minmax_sm_this_frame(u32 mode)
{
	//	Both consumers this reduction exists for are wired: scene_shadow()'s
	//	near-cascade cheap_reject early-out (rt_smap_minmax's own header
	//	comment, r5_rendertarget.h) and phase_volumetric_sun's g_vol_sun_minmax
	//	variant selection (this file, its own comment). R4 drives both off
	//	the SAME per-frame use_minmax_sm_this_frame() decision - one console
	//	option, one frame-wide verdict, every consumer sees it together - so
	//	this stays a single shared gate rather than a per-consumer one; a
	//	feature R5 does not have is never a reason to diverge from what R4
	//	itself couples. `mode` below resolves the SAME MMSM_ON/AUTO/
	//	AUTODETECT option R4's own dx10_minmax_sm-driven decision reads.

	const bool need_shafts = g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv &&
	    (0 != ps_sunshafts_mode) && (g_pGamePersistent->Environment().CurrentEnv->m_fSunShaftsIntensity > 0.0001f);
	switch (mode)
	{
	case CRender::MMSM_ON:
		return true;
	case CRender::MMSM_AUTO:
		return need_shafts;
	case CRender::MMSM_AUTODETECT:
	{
		const u32 vendor = HWVK.physical_device_props.vendorID;
		const u32 threshold = (0x1002 == vendor) ? (1600u * 1200u) : (1280u * 1024u);
		const u32 area = Device.dwWidth * Device.dwHeight;
		return (area >= threshold) && need_shafts;
	}
	default:
		return false;
	}
}


//////////////////////////////////////////////////////////////////////////
//	Pairs the mounted min/max reduction body with the mounted two-coordinate
//	vertex stub and binds the near cascade's raw depth as its only input,
//	lazily on first use.
//
//	The body reduces that depth to one value per quarter-resolution texel: a
//	fitted-plane depth when every gathered quad agrees on one plane, or a
//	negative sentinel otherwise, which the cheap-reject consumer reads
//	directly. It addresses the map through the shadow-map size define, so that
//	define must be emitted for this compile like any other.
BOOL CRenderTarget::minmax_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	The mounted stub, not a synthetic triangle: its passthrough and its
	//	colour swizzle are the corpus's own and must not be reproduced here.
	g_minmax_vs = r5_corpus_vs("stub_notransform_2uv", "r5_smap_minmax_vs", g_minmax_table,
	                           g_minmax_vs);
	if (!g_minmax_vs)
		return FALSE;
	g_minmax_ps = r5_pp_corpus_compile("create_minmax_sm", g_minmax_table, "r5_smap_minmax");
	if (VK_NULL_HANDLE == g_minmax_ps)
		return FALSE;

	//	Point sampling is required, not preferred: the gather arithmetic in the
	//	mounted body assumes raw stored depth, unfiltered.
	if (!r5_pp_fixed_function_state(g_minmax_table, "smp_nofilter", g_minmax_state))
		return FALSE;
	if (!g_minmax_state)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK minmax SM: pipeline state creation failed");
		return FALSE;
	}

	//	The stream the mounted stub's input declares, plus the shared quad index
	//	buffer its indexed draw walks.
	g_minmax_geom.create(FVF::F_TL2uv, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_minmax_geom)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK minmax SM: geometry creation failed");
		return FALSE;
	}

	R_constant* C = g_minmax_table.get("s_smap");
	if (!C)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK minmax SM: 's_smap' missing from reflection");
		return FALSE;
	}
	g_minmax_tex = xr_new<STextureList>();
	g_minmax_tex->push_back(std::make_pair(u32(C->samp.index), rt_smap[0]->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK minmax SM: ready (%ux%u)",
	    m_smap_size / 4, m_smap_size / 4);
	return TRUE;
}

//	Builds this frame's min/max reduction, immediately before the pass that
//	samples it. Two ordering requirements: the near cascade's depth must
//	already be rendered, and the reduction must exist before the shadow lookup
//	reads it. Runs only when the reduction is enabled for this frame.
void CRenderTarget::phase_smap_minmax_build()
{
	m_smap_minmax_generated = FALSE;
	if (!rt_smap_minmax || !rt_smap[0])
		return;
	if (!r5_use_minmax_sm_this_frame(r5_minmax_sm_mode()))
		return;
	if (!m_minmax_ready)
	{
		if (m_minmax_failed)
			return;
		m_minmax_ready = minmax_init();
		if (!m_minmax_ready)
		{
			m_minmax_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK minmax SM: setup failed, near cascade stays on the fixed 4-tap path");
			return;
		}
	}

	//	R4's own vertex fill for this pass, including the first vertex's literal
	//	zero where the others carry the depth epsilon, and the opaque white this
	//	body never reads but the stub still swizzles.
	u32 Offset = 0;
	const float d_Z = EPS_S, d_W = 1.f;
	const u32 C = color_rgba(255, 255, 255, 255);
	Fvector2 t0, t1;
	t1.set(0.f, 0.f);
	FVF::TL2uv* pv = (FVF::TL2uv*)RCache.Vertex.Lock(4, g_minmax_geom.stride(), Offset);
	t0.set(0.f, 1.f);
	pv->set(-1.f, -1.f, 0.f, d_W, C, t0, t1);
	pv++;
	t0.set(0.f, 0.f);
	pv->set(-1.f, 1.f, d_Z, d_W, C, t0, t1);
	pv++;
	t0.set(1.f, 1.f);
	pv->set(1.f, -1.f, d_Z, d_W, C, t0, t1);
	pv++;
	t0.set(1.f, 0.f);
	pv->set(1.f, 1.f, d_Z, d_W, C, t0, t1);
	pv++;
	RCache.Vertex.Unlock(4, g_minmax_geom.stride());

	r5_set_single_RT(rt_smap_minmax->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("smap minmax build", 0.f);

	RCache.set_States(g_minmax_state);
	//	Geometry BEFORE the vertex shader: a mounted stub carries a non-empty
	//	input signature, and the pipeline pairs it against the bound declaration.
	RCache.set_Geometry(g_minmax_geom);
	RCache.set_VS(g_minmax_vs);
	RCache.set_PS((ID3DPixelShader*)g_minmax_ps, "r5_smap_minmax");
	RCache.set_Constants(&g_minmax_table);
	RCache.set_Textures(g_minmax_tex);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	m_smap_minmax_generated = TRUE;
}


//////////////////////////////////////////////////////////////////////////
//	The ENGINE DIAGNOSTIC pass. It owns the buffer visualiser modes and
//	nothing else: no normal frame reaches it, and the mounted scene combine
//	below neither shares its table nor carries a debug branch. Compiled
//	lazily on the first frame a visualiser mode is selected.
//
//	It decodes the G-buffer through the MOUNTED include closure, so the
//	packing authority stays with whatever provider the VFS resolved. It
//	reproduces no lighting, fog, shadow or material response; the modes that
//	would have needed one report unavailable instead.
BOOL CRenderTarget::scene_debug_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	VK_StageReflection ps_stage;
	if (!r5_fullscreen_vs())
		return FALSE;
	//	One source, two shapes: the MRT output pairs with the offscreen
	//	scene-plus-high scope, the single-target shape with the direct-swapchain
	//	fallback. A pipeline whose attachment count disagrees with its scope is
	//	a device-lost validation error, not a degraded frame, so the choice is
	//	made here, from the same latch the scope binds by.
	xr_string src;
	if (!m_bloom_ok)
		src = "#define R5_NO_BLOOM\n";
	src += g_SceneDebugPS;
	//	With the engine define set, not bare: this body reaches the mounted
	//	include closure, and a closure compiled under a different configuration
	//	is a different closure.
	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path variant;
	r5_build_shader_defines(defines, variant);
	g_scene_debug_ps = r5_comp_compile(src.c_str(), "ps_5_0", RC_dest_pixel, ps_stage,
	                                   g_comp_table, "r5_scene_debug", &defines);
	if (VK_NULL_HANDLE == g_scene_debug_ps)
		return FALSE;

	//	No depth attachment in the swapchain scope, so depth test and write both
	//	have to be off. Culling off: a vertex-id triangle has no winding worth
	//	reasoning about.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	//	Every read is a 1 texel fetch of a value being reported verbatim.
	//	Filtering any of them would report a number no texel holds, and the
	//	position target's w is a bit-packed word that must not be interpolated
	//	at all. One sampler, resolved by its reflected index because the draw
	//	path binds samplers by sampler constant.
	const R_constant* point_smp = g_comp_table.get("smp_nofilter");
	if (!point_smp)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK scene debug: 'smp_nofilter' missing from reflection");
		return FALSE;
	}
	r5_set_sampler(code, u32(point_smp->samp.index), D3DTEXF_POINT);
	g_scene_debug_state = vkState::Create(code);
	if (!g_scene_debug_state)
		return FALSE;

	//	By reflected index, never a guessed slot: the compiler assigns registers
	//	in its own order.
	xr_delete(g_scene_debug_tex);
	g_scene_debug_tex = xr_new<STextureList>();
	auto bind_if = [&](LPCSTR name, ref_rt& rt)
	{
		R_constant* C = g_comp_table.get(name);
		if (!C || !rt)
			return;
		g_scene_debug_tex->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
	};
	//	The two hard requirements: every decoded mode reads the G-buffer pair
	//	through the mounted closure, and a visualiser that cannot see them has
	//	nothing to report.
	if (!rt_Position || !rt_Color ||
	    !g_comp_table.get("s_position") || !g_comp_table.get("s_diffuse"))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK scene debug: G-buffer inputs unavailable");
		return FALSE;
	}
	bind_if("s_position", rt_Position);
	bind_if("s_diffuse", rt_Color);
	//	Everything below is per-mode. An absent target leaves the slot on the
	//	descriptor stand-in, which its mode reports as the empty buffer it is.
	bind_if("s_accumulator", rt_Accumulator);
	bind_if("dbg_distort", rt_Distort);
	bind_if("dbg_scene_depth", rt_Depth);
	bind_if("dbg_smap_spot", rt_spot_smap);
	bind_if("dbg_vol_spot", rt_vol_spot);
	bind_if("dbg_occ", rt_ssao);
	bind_if("dbg_ssfx_ao", rt_ssfx_temp);

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK scene debug: ready");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	THE MOUNTED SCENE COMBINE - R4's element 0, the pass that turns the
//	G-buffer plus the accumulated light into the LDR frame and the bloom
//	source. Mounted vertex and pixel bodies over R4's own dynamic quad; every
//	formula belongs to the resolved closure and none is reproduced here.
//
//	Its destination pair is cleared and its sky drawn by the staging phase, and
//	the scene depth-stencil is attached so the stencil test keeps the sky
//	pixels the geometry mask never marked. The accumulated sun must already be
//	in the accumulator when this draws.
struct R5SceneCombinePass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	vkState* state = nullptr;
	R_constant_table table;
	//	One list per exposure-pool parity: only the tonemap entry differs.
	STextureList* tex[2] = {};
	ref_geom geom;
};
static R5SceneCombinePass g_scene_combine;
//	The environment cubes under this pass's own aliases, repointed per frame
//	from the weather mixer. Pass-local so no other consumer's binding moves
//	when this one is repointed.
static ref_texture g_scene_env0;
static ref_texture g_scene_env1;
//	combine_1's sky cube pair (R4 blender_combine registers sky_s0/sky_s1 beside
//	env_s0/env_s1). Same registry names the ssfx_ssr gloss/build binders use.
static ref_texture g_scene_sky0;
static ref_texture g_scene_sky1;

BOOL CRenderTarget::composite_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	if (!rt_scene || !rt_Position || !rt_Color || !rt_Depth)
		return FALSE;

	//	Both stages share ONE table: the vertex body reads the exposure texture
	//	and the screen size the pixel body also reads, and a merged table is
	//	what lets a single texture list carry both stages' bindings.
	g_scene_combine.vs = r5_corpus_vs("combine_1", "r5_scene_combine_vs",
	                                  g_scene_combine.table, g_scene_combine.vs);
	if (!g_scene_combine.vs)
		return FALSE;
	g_scene_combine.ps = r5_pp_corpus_compile("combine_1_nomsaa", g_scene_combine.table,
	                                          "r5_scene_combine");
	if (VK_NULL_HANDLE == g_scene_combine.ps)
		return FALSE;
	//	Both stages have merged, so this is the table the pass publishes. One
	//	check here, not one per stage: the mounted scene combine is the pass the
	//	standard binders matter most to - m_inv_V, screen_res, the fog and eye
	//	set - and an unbound name in it is invisible except as a wrong frame.
	r5_verify_standard_binders(g_scene_combine.table, "combine_1 scene combine");
	g_scene_combine.geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_scene_combine.geom)
		return FALSE;

	//	R4's element-0 state. No depth test or write; the stencil test admits
	//	only pixels the geometry mask marked, which is what leaves the sky the
	//	staging phase drew untouched. The blend converges a fully fogged pixel
	//	onto that sky by the body's own output alpha.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, TRUE);
	code.set_RS(D3DRS_STENCILFUNC, D3DCMP_LESSEQUAL);
	code.set_RS(D3DRS_STENCILREF, 0x01);
	code.set_RS(D3DRS_STENCILMASK, 0xff);
	code.set_RS(D3DRS_STENCILWRITEMASK, 0x00);
	code.set_RS(D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP);
	code.set_RS(D3DRS_STENCILPASS, D3DSTENCILOP_KEEP);
	code.set_RS(D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
	code.set_RS(D3DRS_SRCBLEND, D3DBLEND_INVSRCALPHA);
	code.set_RS(D3DRS_DESTBLEND, D3DBLEND_SRCALPHA);
	//	D3D9's D3DRS_SEPARATEALPHABLENDENABLE defaults FALSE, meaning the
	//	driver blends the ALPHA channel with the SAME SRCBLEND/DESTBLEND
	//	factors as RGB - this pass never toggles that flag, on either
	//	renderer, so R4's alpha channel is blended identically to its RGB.
	//	Vulkan has no such implicit fallback (r5_blend_factor_alpha's own
	//	header comment, vkPipeline.h): srcAlphaBlendFactor/dstAlphaBlendFactor
	//	default to vkState's own ONE/ZERO (vkState.cpp ctor) unless a
	//	SRCBLENDALPHA/DESTBLENDALPHA token is recorded, so leaving them unset
	//	silently diverged this pass's alpha blend from R4's. It is NOT inert:
	//	the mounted combine_2_naa/combine_2_NAA.ps reads rt_bloom_src's alpha
	//	as `bloom.w` and multiplies it into the final bloom contribution
	//	(`blend_soft(img, bloom.xyz*bloom.w)`) - a wrong alpha blend here
	//	changes how strongly fog-blended geometry blooms in the final frame.
	//	Mirroring explicitly, rather than relying on a default, keeps this
	//	correct even if vkState's own ctor default ever changes.
	code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_INVSRCALPHA);
	code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_SRCALPHA);

	//	The corpus sampler semantics for the names R4's element registers, set
	//	directly rather than through the point/no-mip helper, because one of
	//	them wants a mip filter the helper always clears.
	struct SampSpec { LPCSTR name; u32 min_mag; u32 mip; u32 addr; };
	static const SampSpec scene_samplers[] = {
		{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		{"smp_linear", D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
	};
	for (const SampSpec& s : scene_samplers)
	{
		const R_constant* c = g_scene_combine.table.get(s.name);
		if (!c)
			continue;
		const u32 slot = u32(c->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, s.min_mag);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.min_mag);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
	}
	r5_prog_smp_material(g_scene_combine.table, code);
	if (const R_constant* c = g_scene_combine.table.get("smp_jitter"))
		r5_set_sampler(code, u32(c->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	Smp_base is deliberately NOT programmed. R4's element registers no such
	//	sampler, so a closure that samples through it runs on the state block's
	//	default - and forcing the point/clamp recipe the deleted embedded body
	//	used would point-filter environment-cube fetches along a per-pixel
	//	normal and band the ambient.
	g_scene_combine.state = vkState::Create(code);
	if (!g_scene_combine.state)
		return FALSE;

	//	The material table only when this closure declares it - and if it does
	//	declare it, the image is required. A pass that samples the table and
	//	gets the black stand-in instead reads (diffuse 0, specular 0) for the
	//	whole material term with nothing in the log tying the result to the
	//	cause, so the demand fails the pass rather than degrading it silently.
	if (g_scene_combine.table.get("s_material") && !r5_material_lut_ensure())
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK scene combine: material LUT unavailable");
		return FALSE;
	}
	if (!g_scene_env0)
		g_scene_env0.create(r2_T_envs0);
	if (!g_scene_env1)
		g_scene_env1.create(r2_T_envs1);
	if (!g_scene_sky0)
		g_scene_sky0.create(r2_T_sky0);
	if (!g_scene_sky1)
		g_scene_sky1.create(r2_T_sky1);
	r5_sun_jitter_ensure();
	r5_ssao_jitter_ensure();

	//	R4's element-0 registration list, bound BY REFLECTION. A name this
	//	closure does not declare is a VFS variant that does not consume that
	//	resource, never an error; a declared name whose engine source is
	//	missing is a real failure, except where R4 itself has no producer.
	for (u32 parity = 0; parity < 2; ++parity)
	{
		xr_delete(g_scene_combine.tex[parity]);
		g_scene_combine.tex[parity] = xr_new<STextureList>();
		STextureList* list = g_scene_combine.tex[parity];
		auto bind_req = [&](LPCSTR name, const ref_texture& tex) -> BOOL
		{
			R_constant* C = g_scene_combine.table.get(name);
			if (!C)
				return TRUE;
			if (!tex)
			{
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK scene combine: '%s' declared but its source is unavailable", name);
				return FALSE;
			}
			list->push_back(std::make_pair(u32(C->samp.index), tex));
			return TRUE;
		};
		auto bind_opt = [&](LPCSTR name, const ref_texture& tex)
		{
			R_constant* C = g_scene_combine.table.get(name);
			if (!C || !tex)
				return;
			list->push_back(std::make_pair(u32(C->samp.index), tex));
		};
		if (!bind_req("s_position", rt_Position->pTexture) ||
		    !bind_req("s_diffuse", rt_Color->pTexture))
			return FALSE;
		bind_opt("s_accumulator", rt_Accumulator ? rt_Accumulator->pTexture : ref_texture());
		bind_opt("s_depth", rt_Depth->pTexture);
		//	The FINISHED exposure entry, which is the same one the mounted
		//	vertex body reads - it routes to the vertex stage through its own
		//	reflected index inside this one list.
		bind_opt("s_tonemap", rt_LUM_pool[parity] ? rt_LUM_pool[parity]->pTexture : ref_texture());
		//	Occlusion is optional in both directions: below the ultra arm R4
		//	computes it inside this body and creates no target at all, so an
		//	absent target must leave the input unbound and the closure on its
		//	own no-occlusion identity.
		bind_opt("s_occ", rt_ssao ? rt_ssao->pTexture : ref_texture());
		bind_opt("s_half_depth", rt_half_depth ? rt_half_depth->pTexture : ref_texture());
		bind_opt("ssfx_ao", rt_ssfx_temp ? rt_ssfx_temp->pTexture : ref_texture());
		bind_opt("ssfx_il", rt_ssfx_temp2 ? rt_ssfx_temp2->pTexture : ref_texture());
		bind_opt("s_motion_vectors", rt_MotionVectors ? rt_MotionVectors->pTexture : ref_texture());
		bind_opt("s_ssfx_sss", rt_ssfx_sss ? rt_ssfx_sss->pTexture : ref_texture());
		bind_opt("env_s0", g_scene_env0);
		bind_opt("env_s1", g_scene_env1);
		bind_opt("sky_s0", g_scene_sky0);
		bind_opt("sky_s1", g_scene_sky1);
		bind_opt("s_lmap", g_sunmask);
		//	Declared means required, the same rule the rain family's own alias
		//	loop applies: the demand above already created the table for this
		//	closure, so an image missing HERE is a real failure and never a
		//	slot to leave resolving to the black stand-in.
		if (!bind_req("s_material", g_material_lut))
			return FALSE;
		bind_opt("jitter0", g_sun_jitter);
		for (u32 j = 1; j < TEX_jitter_count; ++j)
		{
			string32 nm;
			xr_sprintf(nm, sizeof(nm), "jitter%u", j);
			bind_opt(nm, g_ssao_jitter[j]);
		}
		bind_opt("jitterMipped", g_ssao_jitter_mipped);
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK scene combine: ready (mounted combine_1 pair)");
	return TRUE;
}

//	Retires the mounted combine. The vertex handle is borrowed from the pool
//	its own shutdown drains first, so only the pointer is cleared here.
static void r5_scene_combine_shutdown()
{
	r5_destroy_module(g_scene_combine.ps);
	g_scene_combine.table.clear();
	for (STextureList*& list : g_scene_combine.tex)
		xr_delete(list);
	r5_release_state(g_scene_combine.state);
	g_scene_combine.vs = nullptr;
	g_scene_combine.geom.destroy();
	g_scene_env0 = 0;
	g_scene_env1 = 0;
	g_scene_sky0 = 0;
	g_scene_sky1 = 0;
}


//////////////////////////////////////////////////////////////////////////
//	Forward declarations for the two shared helpers this file's *_init
//	functions call but whose definitions live further down (and are currently
//	among the missing). Declaring them here is what let luminance_init and
//	composite_bloom_init sit above them before, and a redundant declaration
//	stays legal if a restore puts their bodies higher up.
static VkShaderModule r5_pp_corpus_compile(LPCSTR ps_name, R_constant_table& table, LPCSTR debug_name);
static BOOL r5_pp_fixed_function_state(R_constant_table& table, LPCSTR sampler_req, vkState*& out);
static BOOL r5_pp_prog_samplers(R_constant_table& table, SimulatorStates& code, LPCSTR required);

//	SVS storage pool for every MOUNTED vertex module this file compiles.
//	An SVS is normally owned by CResourceManager and destroying one routes
//	through DEV into a manager R5 does not have (the finding r5_corpus_shader.h
//	records), so these are placement-new'd into static storage with
//	SVS::unmanaged set and retired by an explicit destructor call instead.
//	One slot per CONSUMER, and every consumer is a PASS
//	rather than a shader: r5_corpus_shader_load reflects as it compiles and the
//	vertex reflection has to land in THAT pass's constant table, because
//	R_constants::set dispatches on RC_dest_vertex (vkR_constants_cache.h). Two
//	passes sharing one module would leave the second table without its vertex
//	constants. The SPIR-V is identical across a family, so VK_ShaderCache
//	serves every compile after the first.
//	`reuse` keeps the count a CONSUMER count rather than a compile count. Most
//	families are torn down only by r5_composite_shutdown, which drains the
//	whole pool and then nulls its per-pass handles, so they always ask for a
//	fresh slot. A family that re-initialises ON ITS OWN mid-session (SMAA on an
//	r2_smaa change: new quality define, new pixel shader, cleared table its
//	vertex reflection must be re-merged into) hands its existing SVS back and
//	gets the module replaced in place, spending no new slot. Fixed capacity,
//	sized to hold one slot for every R4 pass element this file mounts plus room
//	for the per-pass variants an arbitrary VFS closure can reflect. It is a
//	compile-time ceiling because the storage below is static: exhausting it
//	must refuse a pass cleanly, never reallocate under live handles.
enum { R5_RING_VS_MAX = 96 };
alignas(SVS) static char g_ring_vs_storage[R5_RING_VS_MAX][sizeof(SVS)];
static SVS* g_ring_vs[R5_RING_VS_MAX] = {};
static u32 g_ring_vs_used = 0;

//	Compiles the MOUNTED r3\<vs_name>.vs off $game_shaders$ through the one
//	shared corpus path and wraps it in an SVS so RCache.set_VS can bind it.
//	The vertex twin of r5_pp_corpus_compile.
//
//	`signature` is NOT empty here - a real corpus VS declares real inputs
//	(stub_notransform_build.vs takes v_build's POSITIONT + four TEXCOORDs) -
//	and VK_PipelineManager::Build pairs it with whatever vertex declaration
//	the bound geometry carries. That is why every draw site using one of these
//	must call set_Geometry BEFORE the draw, or the pipeline reports a
//	declaration gap and rasterizes a degenerate mesh.
static SVS* r5_corpus_vs(LPCSTR vs_name, LPCSTR debug_name, R_constant_table& table,
                         SVS* reuse = nullptr)
{
	if (!reuse && g_ring_vs_used >= R5_RING_VS_MAX)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK corpus VS: pool exhausted (%u) requesting '%s'", u32(R5_RING_VS_MAX), vs_name);
		return nullptr;
	}

	//	The normal R5 option/quality define set, exactly as CRender::
	//	shader_compile hands every other shader this engine builds - a
	//	corpus.vs is not exempt, and the define set is part of the cache key.
	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path variant;
	r5_build_shader_defines(defines, variant);

	VkShaderModule module = VK_NULL_HANDLE;
	VK_StageReflection vs_stage;
	if (!r5_corpus_shader_load(vs_name, ".vs", "vs_5_0", RC_dest_vertex, defines, module, table,
	                           vs_stage))
	{
		//	On failure r5_corpus_shader_load leaves `module` null (a module
		//	that reflected badly is destroyed inside the call).
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK corpus VS: %s.vs unavailable for %s", vs_name, debug_name);
		return nullptr;
	}

	//	Re-init: replace the module in place and keep the slot. Only reached
	//	AFTER a successful compile, so a failed re-init above leaves the
	//	caller's working SVS untouched rather than stranding its slot.
	if (reuse)
	{
		if (reuse->vs)
			HWVK.DestroyShaderModule((VkShaderModule)reuse->vs);
		reuse->vs = (ID3DVertexShader*)module;
		reuse->signature = std::move(vs_stage.inputs);
		reuse->set_name(debug_name);
		return reuse;
	}

	SVS* vs = new(g_ring_vs_storage[g_ring_vs_used]) SVS();
	vs->unmanaged = true;
	vs->vs = (ID3DVertexShader*)module;
	vs->signature = std::move(vs_stage.inputs);
	vs->set_name(debug_name);
	g_ring_vs[g_ring_vs_used++] = vs;
	return vs;
}

//	One mounted accumulation ELEMENT: the shared light-volume vertex shader
//	plus that element's own mounted pixel body, both reflected into the pass's
//	SINGLE table. They must share it - the vertex stage's transform block and
//	the pixel stage's material read resolve the same names, and a merged table
//	is what lets one upload reach both stages.
//	smap_buckets: the shadow-sampling form. SMAP_size is the texel grid the
//	body samples the map on, so each element is compiled once per bucket size
//	and a draw takes the variant matching the map it binds - a 768 map read
//	through a 2048 define is addressed on the wrong grid. The variants reflect
//	the same names into the one table; re-merging a name already present is
//	idempotent (vkConstantTable.cpp), so the slots every variant shares hold.
static BOOL r5_accum_pass_compile(R5AccumPass& pass, LPCSTR ps_name, LPCSTR debug_name,
                                  bool smap_buckets = false)
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	pass.dbg = debug_name;
	pass.vs = r5_corpus_vs("accum_volume", debug_name, pass.table, pass.vs);
	if (!pass.vs)
		return FALSE;
	if (!smap_buckets)
	{
		pass.ps = r5_pp_corpus_compile(ps_name, pass.table, debug_name);
		return VK_NULL_HANDLE != pass.ps;
	}
	for (u32 b = 0; b < 4; ++b)
	{
		R5SmapSizeScope smap(s_smap_bucket_sizes[b]);
		pass.ps_bucket[b] = r5_pp_corpus_compile(ps_name, pass.table, debug_name);
		if (VK_NULL_HANDLE == pass.ps_bucket[b])
			return FALSE;
	}
	return TRUE;
}

//	R4's two containment elements, both mounted, both required.
//
//	The mask is blender_light_mask.cpp's SE_MASK_POINT / SE_MASK_SPOT: those two
//	slots compile the IDENTICAL pass - accum_mask.vs over dumb.ps with every
//	colour channel masked off - so ONE pass object serves point, spot and every
//	face of a decomposed point light here. The two R4 slots differ only in the
//	cull and stencil program their draw site sets, and that lives in
//	r5_accum_mask_volume.
//
//	The marker reset is blender_light_occq.cpp's element 2, the one R4's
//	reset_light_marker draws when a frame runs out of marker values.
//
//	Neither is best effort. A missing mask means every local light shades
//	whatever its hull rasterises, and a missing reset means the marker sequence
//	cannot restart inside a frame - both are silent wrong lighting, so this
//	fails accum_init and takes the whole local-light path down with a logged
//	reason instead.
static BOOL r5_accum_mask_init()
{
	g_accum_mask.dbg = "r5_accum_mask";
	g_accum_mask.vs = r5_corpus_vs("accum_mask", g_accum_mask.dbg, g_accum_mask.table,
	                               g_accum_mask.vs);
	if (!g_accum_mask.vs)
		return FALSE;
	g_accum_mask.ps = r5_pp_corpus_compile("dumb", g_accum_mask.table, g_accum_mask.dbg);
	if (VK_NULL_HANDLE == g_accum_mask.ps)
		return FALSE;
	{
		//	Depth TESTED, depth never written: the mask decides containment
		//	from the depth the base pass left, and LESSEQUAL is what R4's
		//	r_Pass(..., ztest TRUE, zwrite FALSE) records for this element.
		//	Colour off is R4's r_ColorWriteEnable(false, false, false, false) -
		//	the pass exists to write stencil and nothing else.
		//	Func, ref, both masks and the ops are programmed per draw: the two
		//	passes over one hull differ in exactly those fields.
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, TRUE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
		code.set_RS(D3DRS_STENCILENABLE, TRUE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_CW);
		code.set_RS(D3DRS_COLORWRITEENABLE, 0);
		g_accum_mask.state = vkState::Create(code);
		if (!g_accum_mask.state)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: state creation failed for %s", g_accum_mask.dbg);
			return FALSE;
		}
	}
	//	Dumb.ps samples nothing, but the bind still wants a list of this pass's
	//	own: an empty one retires the previous pass's slots instead of leaving
	//	them live under this pipeline.
	xr_delete(g_accum_mask.tex[0]);
	g_accum_mask.tex[0] = xr_new<STextureList>();

	//	The reset draws R4's full-screen quad, so it needs the screen stream
	//	every other stub_notransform_t pass in this file uses.
	if (!r5_screen_geom_ensure())
		return FALSE;
	g_accum_marker_clear.dbg = "r5_accum_marker_clear";
	g_accum_marker_clear.vs = r5_corpus_vs("stub_notransform_t", g_accum_marker_clear.dbg,
	                                       g_accum_marker_clear.table, g_accum_marker_clear.vs);
	if (!g_accum_marker_clear.vs)
		return FALSE;
	g_accum_marker_clear.ps = r5_pp_corpus_compile("dumb", g_accum_marker_clear.table,
	                                               g_accum_marker_clear.dbg);
	if (VK_NULL_HANDLE == g_accum_marker_clear.ps)
		return FALSE;
	{
		//	R4's element-2 state (CBlender_light_occq's case 2): no depth test,
		//	no cull, no colour, stencil ALWAYS with ZERO on every outcome. R4
		//	programs TWO write masks there - 0x7E when o.dx10_msaa is set, 0xFE
		//	otherwise - and R5 pins o.dx10_msaa FALSE (r5_setup_shader_options,
		//	r5_stubs.cpp: no multisample attachment and no per-sample pipeline
		//	variants exist here), so the 0xFE arm is the one being reproduced:
		//	every bit but bit 0 goes to zero, geometry keeps its "this is a
		//	surface" bit and every marker in the buffer is retired. An MSAA
		//	implementation has to follow R4 back to 0x7E, which spares bit 7 as
		//	well. Recorded in the state rather than per draw because R4 records
		//	it in the blender.
		//	Deliberately NO D3DRS_STENCILREF. R4's blender emits none, and
		//	set_States only overwrites the backend's reference when the state
		//	records one - that sentinel is how R5 reproduces R4's "leave the
		//	reference inherited". Recording 0x00 here would instead force the
		//	backend to zero for every later pass whose own blender records no
		//	reference, which is a divergence from R4 rather than a safeguard.
		//	Nothing reads the reference on this path anyway: the compare is
		//	ALWAYS, and the mask pass that runs next sets its own.
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, TRUE);
		code.set_RS(D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
		code.set_RS(D3DRS_STENCILMASK, 0x00);
		code.set_RS(D3DRS_STENCILWRITEMASK, 0xFE);
		code.set_RS(D3DRS_STENCILFAIL, D3DSTENCILOP_ZERO);
		code.set_RS(D3DRS_STENCILPASS, D3DSTENCILOP_ZERO);
		code.set_RS(D3DRS_STENCILZFAIL, D3DSTENCILOP_ZERO);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_COLORWRITEENABLE, 0);
		g_accum_marker_clear.state = vkState::Create(code);
		if (!g_accum_marker_clear.state)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: state creation failed for %s", g_accum_marker_clear.dbg);
			return FALSE;
		}
	}
	xr_delete(g_accum_marker_clear.tex[0]);
	g_accum_marker_clear.tex[0] = xr_new<STextureList>();
	return TRUE;
}

//	Drains the whole pool. Called from r5_composite_shutdown, which then
//	nulls every per-pass handle into it - the modules are device objects and
//	must not outlive the device, and the SVS wrappers must not survive into
//	the next Create's reinit. Each slot was placement-new'd with `unmanaged`
//	set, so the explicit destructor returns the module through HWVK and frees
//	the signature vector, constant table and name, without reaching for a
//	resource manager the SVS was never registered with.
static void r5_adapter_vs_shutdown()
{
	for (u32 i = 0; i < g_ring_vs_used; ++i)
	{
		if (g_ring_vs[i])
			g_ring_vs[i]->~SVS();
		g_ring_vs[i] = nullptr;
	}
	g_ring_vs_used = 0;
}

//////////////////////////////////////////////////////////////////////////
//	R4'S BLOOM/LUMINANCE VERTEX STREAMS. The six mounted bloom/luminance pixel
//	shaders take p_build or p_filter, interpolants no fullscreen VS writes. R4
//	supplies them by COMPILING r3\stub_notransform_build.vs /
//	r3\stub_notransform_filter.vs and feeding them a hand-built POSITIONT quad,
//	so that is what happens here: R4's shader over R4's stream. An engine-
//	written adapter VS that merely reproduced the interpolants was rejected for
//	this reason even though its arithmetic was exact. The two streams are R4's
//	own, verbatim: r4_rendertarget_phase_luminance.cpp declares both structs
//	(r4_rendertarget_phase_bloom.cpp repeats them) and r4_rendertarget.cpp
//	builds the two geoms from raw FVF codes over RCache.Vertex.Buffer +
//	RCache.QuadIB. All of it ports unchanged: r5_decl_from_fvf maps
//	D3DFVF_XYZRHW to POSITIONT and D3DFVF_TEXCOORDSIZE2/4 to FLOAT2/FLOAT4
//	(xrRenderVK/ vkResourceManager_Resources.cpp), VK_VertexLayout accepts
//	POSITIONT as a vertex input, and QuadIB exists under USE_VK with the same
//	0,1,2 / 3,2,1 winding - so R4's Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0,
//	2) is the draw here too. POSITIONT DOES NOT MEAN "NO TRANSFORM" ON EITHER
//	BACKEND HERE, and that is why no per-vertex clip position has to be baked.
//	D3D9's fixed-function TL bypass is long gone by DX10: both mounted stubs do
//	the pixel-to-clip map THEMSELVES, in HLSL, and POSITIONT is just the
//	semantic name of a float4 vertex input - I.P.xy += 0.5; HPos.x = (I.P.x *
//	screen_res.z * 2 - 1); HPos.y = -(I.P.y * screen_res.w * 2 - 1); HPos.zw =
//	I.P.zw;. So the vertex buffer carries R4's raw DESTINATION-PIXEL positions,
//	exactly as R4 writes them, and the mounted shader performs the transform.
//	ONE ADAPTATION, FORCED BY R5'S VIEWPORT RULE. That transform reads
//	screen_res, whose R4 binder is the SCREEN. That is only correct for R4
//	because R4's u_setrt does NOT touch the viewport - its rmNormal call is
//	commented out, r4_rendertarget.cpp - so a 64x64 target rasterizes through a
//	still-screen-sized viewport and a quad spanning pixels 0..64 covers exactly
//	its 64 pixels. R5's backend derives the viewport from the BOUND ATTACHMENT
//	(vkDraw.cpp, RenderScopeVK.Extent), so the same quad must be
//	told the DESTINATION extent instead. r5_bloom_stream_res uploads (dst_w,
//	dst_h, 1/dst_w, 1/dst_h), placing the quad at NDC [-1 + 1/dst, 1 + 1/dst] -
//	the identical span, the identical covered pixels and the identical
//	interpolants R4 produces, in the destination's units. The half-pixel in
//	`I.P.xy += 0.5` is R4's own ("Bugs with rasterizer??? Possible float-pixel
//	shift") and it is load-bearing: it makes destination pixel i interpolate
//	the tap ring at uv = i/dst (texel CORNER aligned) rather than (i +
//	0.5)/dst, which is the alignment every `a_k` R4 computes is measured from.
//	It stays in the mounted shader, untouched.
#pragma pack(push, 4)
//	R4_rendertarget_phase_luminance.cpp. Matches v_build and the fvf_build code
//	below.
struct R5_v_build
{
	Fvector4 p;
	Fvector2 uv0;
	Fvector2 uv1;
	Fvector2 uv2;
	Fvector2 uv3;
};

//	R4_rendertarget_phase_luminance.cpp. Matches v_filter and the fvf_filter
//	code below. R4's phase_bloom spells the eight out as uv0..uv7 rather than
//	an array; same bytes, and the array indexes better at the fill sites here.
struct R5_v_filter
{
	Fvector4 p;
	Fvector4 uv[8];
};
#pragma pack(pop)

static ref_geom g_bloom_build_geom;
static ref_geom g_bloom_filter_geom;
static BOOL g_bloom_geom_tried = FALSE, g_bloom_geom_ready = FALSE;

//	R4's two FVF codes verbatim, over the dynamic vertex stream and the shared
//	quad index buffer exactly as R4 creates them. Lazy for the reason the
//	light-volume geometry is lazy: Create runs before the dynamic streams and
//	the shader compiler are guaranteed up, and a failure here must degrade the
//	pass, not the device.
static BOOL r5_bloom_geom_ensure()
{
	if (g_bloom_geom_tried)
		return g_bloom_geom_ready;
	g_bloom_geom_tried = TRUE;

	const u32 fvf_build = D3DFVF_XYZRHW | D3DFVF_TEX4 | D3DFVF_TEXCOORDSIZE2(0) |
		D3DFVF_TEXCOORDSIZE2(1) | D3DFVF_TEXCOORDSIZE2(2) | D3DFVF_TEXCOORDSIZE2(3);
	const u32 fvf_filter = u32(D3DFVF_XYZRHW) | D3DFVF_TEX8 | D3DFVF_TEXCOORDSIZE4(0) |
		D3DFVF_TEXCOORDSIZE4(1) | D3DFVF_TEXCOORDSIZE4(2) | D3DFVF_TEXCOORDSIZE4(3) |
		D3DFVF_TEXCOORDSIZE4(4) | D3DFVF_TEXCOORDSIZE4(5) | D3DFVF_TEXCOORDSIZE4(6) |
		D3DFVF_TEXCOORDSIZE4(7);

	g_bloom_build_geom.create(fvf_build, RCache.Vertex.Buffer(), RCache.QuadIB);
	g_bloom_filter_geom.create(fvf_filter, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_bloom_build_geom || !g_bloom_filter_geom)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK bloom: v_build/v_filter geometry creation failed");
		return FALSE;
	}
	//	The DECLARED stride and what the fill sites write must agree, or every
	//	vertex past the first reads shifted - which surfaces as a flat or
	//	degenerate quad rather than as an error (r5_decl_from_fvf carries the
	//	same warning about its own TEXTUREFORMAT ordering). Cheap to check
	//	once, and it is the only thing standing between an FVF typo and a
	//	silently black bloom chain.
	if (g_bloom_build_geom.stride() != u32(sizeof(R5_v_build)) ||
	    g_bloom_filter_geom.stride() != u32(sizeof(R5_v_filter)))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK bloom: stream stride mismatch (build %u vs %u, filter %u vs %u)",
		    g_bloom_build_geom.stride(), u32(sizeof(R5_v_build)),
		    g_bloom_filter_geom.stride(), u32(sizeof(R5_v_filter)));
		return FALSE;
	}
	g_bloom_geom_ready = TRUE;
	return TRUE;
}

//	The VB and IB are the backend's shared dynamic stream and QuadIB - not
//	ours to release - so this drops only the two SGeometry/declaration
//	references.
static void r5_bloom_geom_destroy()
{
	g_bloom_build_geom.destroy();
	g_bloom_filter_geom.destroy();
	g_bloom_geom_ready = FALSE;
	g_bloom_geom_tried = FALSE;
}

//	The screen_res the two mounted stubs transform through - see this block's
//	header for why it carries the DESTINATION extent and not R4's screen.
//	Uploaded per draw, after the pass's own binds, the same rule every other
//	table-relative upload in this file follows.
//
//	CAVEAT for whoever changes a mounted body here. screen_res is ONE name in
//	the pass table, and R_constants::set writes every stage the reflection
//	marked (vkR_constants_cache.h) - so if a mod's bloom/luminance PIXEL
//	shader starts reading screen_res, it will receive this destination extent
//	rather than the device extent R4's binder would have handed it. None of
//	the six mounted bodies this feeds references screen_res today (checked
//	against bloom_build.ps, bloom_filter.ps, bloom_filter_f.ps and
//	bloom_luminance_1/2/3.ps), so the two meanings cannot collide yet. If one
//	ever does, the fix is a separate vertex-only name, not a different value
//	here: the stubs' transform is only correct against the destination.
static void r5_bloom_stream_res(float dst_w, float dst_h)
{
	RCache.set_c("screen_res", dst_w, dst_h, 1.f / dst_w, 1.f / dst_h);
}

//	R4's vertex ORDER for both streams, which the shared QuadIB's
//	0,1,2 / 3,2,1 winding depends on: LB, LT, RB, RT. `fx` is 1 on the right
//	pair, `fy` is 1 on the bottom pair - and since R4's four corners differ
//	from its `a` ring by exactly +1 per axis, those two flags ARE the whole
//	per-corner rule at both fill sites.
static const float s_quad_fx[4] = {0.f, 0.f, 1.f, 1.f};
static const float s_quad_fy[4] = {1.f, 0.f, 1.f, 0.f};

//	V_build fill, r4_rendertarget_phase_luminance.cpp and
//	r4_rendertarget_phase_bloom.cpp, term for term. `eps` is the corner epsilon
//	those two sites disagree about for no reason (0 in phase_luminance, EPS in
//	phase_bloom) and which R4 also writes into z; carried as a parameter so
//	each call site stays literal.
static void r5_fill_build_quad(float dst_w, float dst_h, float eps, const Fvector2& a0,
                               const Fvector2& a1, const Fvector2& a2, const Fvector2& a3,
                               u32& out_offset)
{
	const Fvector2* a[4] = {&a0, &a1, &a2, &a3};
	const u32 stride = g_bloom_build_geom.stride();
	R5_v_build* pv = (R5_v_build*)RCache.Vertex.Lock(4, stride, out_offset);
	for (u32 c = 0; c < 4; ++c, ++pv)
	{
		pv->p.set(s_quad_fx[c] * dst_w + eps, s_quad_fy[c] * dst_h + eps, eps, 1.f);
		Fvector2* uv[4] = {&pv->uv0, &pv->uv1, &pv->uv2, &pv->uv3};
		for (u32 t = 0; t < 4; ++t)
			uv[t]->set(a[t]->x + s_quad_fx[c], a[t]->y + s_quad_fy[c]);
	}
	RCache.Vertex.Unlock(4, stride);
}

//	V_filter fill, and ONE routine covers both consumers because their per-
//	corner rule is identical once the ring is packed as a float4: a.x + fx, a.y
//	+ fy, a.z + fy, a.w + fx. Verified term for term against BOTH sites -
//	r4_rendertarget_phase_luminance.cpp (whose ring pairs tap t with tap t+8,
//	see r5_lum_filter_ring) and r4_rendertarget_phase_bloom.cpp.
//	`zero_uv0_zw` is R4's bloom-only quirk: its two filter passes write uv0.zw
//	as literal (0,0) at all four corners, while its luminance stages carry real
//	values there and bloom_luminance_2/3 read them back as I.Tex0.wz. Writing
//	the vertex buffer instead of deriving it in a shader is what makes that
//	exact rather than merely unread.
static void r5_fill_filter_quad(float dst_w, float dst_h, float eps, const Fvector4 (&a)[8],
                                bool zero_uv0_zw, u32& out_offset)
{
	const u32 stride = g_bloom_filter_geom.stride();
	R5_v_filter* pv = (R5_v_filter*)RCache.Vertex.Lock(4, stride, out_offset);
	for (u32 c = 0; c < 4; ++c, ++pv)
	{
		const float fx = s_quad_fx[c], fy = s_quad_fy[c];
		pv->p.set(fx * dst_w + eps, fy * dst_h + eps, eps, 1.f);
		for (u32 t = 0; t < 8; ++t)
			pv->uv[t].set(a[t].x + fx, a[t].y + fy, a[t].z + fy, a[t].w + fx);
		if (zero_uv0_zw)
		{
			pv->uv[0].z = 0.f;
			pv->uv[0].w = 0.f;
		}
	}
	RCache.Vertex.Unlock(4, stride);
}

//	R4's luminance filter kernel, shared by stage 2 (src 64) and stage 3 (src
//	8) - the only difference between them is `src`. a[k] = ((k*2+1) % 8,
//	(k/4)*2+1) / src, and the p_filter packing pairs tap t with tap t+8.
static void r5_lum_filter_ring(float src, Fvector4 (&out)[8])
{
	Fvector2 a[16];
	for (int k = 0; k < 16; ++k)
	{
		const float x = float((k * 2 + 1) % 8);
		const float y = float((k / 4) * 2 + 1);
		a[k].set(x, y).div(src);
	}
	for (int t = 0; t < 8; ++t)
		out[t].set(a[t].x, a[t].y, a[t + 8].y, a[t + 8].x);
}

//	The bloom chain's three passes. Each carries its own pixel module, its own
//	mounted vertex module, its own reflection and its own pipeline state,
//	because the three shaders declare different resources and their sampler
//	slots are assigned independently by reflection.
static VkShaderModule g_bloom_build_ps = VK_NULL_HANDLE;
static VkShaderModule g_bloom_filter_ps = VK_NULL_HANDLE;
static VkShaderModule g_bloom_fast_ps = VK_NULL_HANDLE;

//	The mounted vertex module each pass pairs with. One per pass rather than
//	one per distinct shader: the vertex reflection has to land in that pass's
//	own constant table, so a shared module would leave the other tables
//	without their vertex constants.
static SVS* g_bloom_build_vs = nullptr;
static SVS* g_bloom_filter_vs = nullptr;
static SVS* g_bloom_fast_vs = nullptr;

static R_constant_table g_bloom_build_table;
static R_constant_table g_bloom_filter_table;
static R_constant_table g_bloom_fast_table;

static vkState* g_bloom_build_state = nullptr;
static vkState* g_bloom_filter_state = nullptr;
static vkState* g_bloom_fast_state = nullptr;

//	One immutable list per pass SOURCE, never mutated in place: the texture
//	bind compares list pointers and early-outs on equality, so reusing one
//	list object across two draws whose source differs would leave the second
//	draw sampling the first draw's texture. The build reads one fixed image;
//	the two filters ping-pong the chain, so each needs its own pair.
static STextureList* g_bloom_build_tex = nullptr;
static STextureList* g_bloom_filter_tex[2] = {};
static STextureList* g_bloom_fast_tex[2] = {};

//////////////////////////////////////////////////////////////////////////
//	SMAA 1x. Pixel AND vertex shaders are both mounted, so no SMAA formula and
//	no SMAA interpolant layout is expressed in this file.
static VkShaderModule g_smaa_ed_ps = VK_NULL_HANDLE;
static VkShaderModule g_smaa_bc_ps = VK_NULL_HANDLE;
static VkShaderModule g_smaa_nb_ps = VK_NULL_HANDLE;
//	One mounted vertex module per pass rather than one shared: the three
//	interpolant structs differ, and each pass's vertex reflection has to land
//	in that pass's own table. Handles into the shared pool, so a preset rebuild
//	hands them back for reuse and spends no new slot; only the pool drain
//	clears them.
static SVS* g_smaa_ed_vs = nullptr;
static SVS* g_smaa_bc_vs = nullptr;
static SVS* g_smaa_nb_vs = nullptr;
static vkState* g_smaa_ed_state = nullptr;
static vkState* g_smaa_bc_state = nullptr;
static vkState* g_smaa_nb_state = nullptr;
//	One table per pass, carrying BOTH stages' reflection: the screen extent is
//	read by the vertex transform and by the pixel body, and a merged table is
//	what lets one upload feed both.
static R_constant_table g_smaa_ed_table;
static R_constant_table g_smaa_bc_table;
static R_constant_table g_smaa_nb_table;
//	The edge and neighbourhood passes sample whatever the post chain currently
//	holds, so each is TWO immutable lists keyed by the chain parity, never one
//	mutated in place - the texture bind early-outs on list-pointer equality.
//	The blend pass has no such dependency and stays a single list.
static STextureList* g_smaa_ed_tex[2] = {};
static STextureList* g_smaa_bc_tex = nullptr;
static STextureList* g_smaa_nb_tex[2] = {};
//	The precomputed area and search tables the weights are looked up in:
//	install textures under their own names, never baked-in headers.
static ref_texture g_smaa_area;
static ref_texture g_smaa_search;

//	Retires the three PIXEL modules and everything reflected out of them.
//	Separate from the composite teardown because a changed preset is a changed
//	quality define, hence a changed pixel shader, and must rebuild mid-session
//	without disturbing anything else.
//
//	The mounted vertex handles and the quad are deliberately NOT cleared here:
//	they are preset-invariant, and keeping the handles is what lets the rebuild
//	re-reflect into the freshly cleared tables through the same pool slots. The
//	composite teardown clears both at its own call site instead.
static void r5_smaa_shutdown()
{
	for (VkShaderModule* m : {&g_smaa_ed_ps, &g_smaa_bc_ps, &g_smaa_nb_ps})
	{
		r5_destroy_module(*m);
	}
	g_smaa_ed_table.clear();
	g_smaa_bc_table.clear();
	g_smaa_nb_table.clear();
	for (STextureList*& list : g_smaa_ed_tex)
		xr_delete(list);
	xr_delete(g_smaa_bc_tex);
	for (STextureList*& list : g_smaa_nb_tex)
		xr_delete(list);
	r5_release_state(g_smaa_ed_state);
	r5_release_state(g_smaa_bc_state);
	r5_release_state(g_smaa_nb_state);
}


//	Symmetric 15-tap gaussian, emitted as the two float4 halves the filter
//	shader indexes: w0 carries taps 1..4, w1 carries taps 5..7 with the centre
//	in its w. Weights are normalised over the full symmetric sum so the kernel
//	preserves energy, then scaled by the caller's magnitude.
static void r5_CalcGauss_k7(Fvector4& w0, Fvector4& w1, float r, float s_out)
{
	float W[8];
	float mag = 0.f;
	for (int i = -7; i <= 0; ++i)
		W[-i] = expf(-float(i * i) / (2.f * r * r));
	for (int i = 0; i < 8; ++i)
		mag += i ? 2.f * W[i] : W[i];
	for (int i = 0; i < 8; ++i)
		W[i] = s_out * W[i] / mag;
	w0.set(W[1], W[2], W[3], W[4]);
	w1.set(W[5], W[6], W[7], W[0]);
}

//	Two gaussians summed - a wide base plus a narrow detail lobe - which is
//	what gives the bloom a bright core inside a soft halo rather than one
//	uniformly soft blur. Both lobes carry the same magnitude, so the sum is
//	deliberately hotter than either alone.
static void r5_CalcGauss_wave(Fvector4& w0, Fvector4& w1, float r_base, float r_detail,
                              float s_out)
{
	Fvector4 t0, t1;
	r5_CalcGauss_k7(w0, w1, r_base, s_out);
	r5_CalcGauss_k7(t0, t1, r_detail, s_out);
	w0.add(t0);
	w1.add(t1);
}

//////////////////////////////////////////////////////////////////////////
BOOL CRenderTarget::luminance_init()
{
	//	rt_bloom_src is the metered image, so no bloom set means no meter: the
	//	caller latches m_lum_failed, c_tonemap.z stays 0 and the composite runs
	//	its fixed middlegray. Losing the exposure costs adaptation, not the frame.
	if (!rt_LUM_8 || !rt_LUM_64 || !rt_LUM_pool[0] || !rt_LUM_pool[1] || !rt_bloom_1)
		return FALSE;

	//	R4's own two vertex streams, over R4's own dynamic VB + QuadIB.
	if (!r5_bloom_geom_ensure())
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	Three MOUNTED pixel shaders, each paired with the MOUNTED vertex shader
	//	R4's own blender names for it (blender_luminance.cpp):
	//	stub_notransform_build for bloom_luminance_1 (p_build) and
	//	stub_notransform_filter for _2/_3 (p_filter). Both halves of every pass
	//	are now the install's, not this file's.
	//	One compile of the stub PER PASS rather than one shared module, for the
	//	reason r5_corpus_vs's header gives: the vertex reflection (screen_res
	//	here) has to land in THAT pass's constant table because
	//	R_constants::set dispatches on RC_dest_vertex. The SPIR-V is byte-
	//	identical across the three, so VK_ShaderCache serves the second and
	//	third from disk. The handles are passed BY REFERENCE so a re-init
	//	recycles their pool slots.
	//	Per-stage state instead of one shared vkState: the corpus bodies name
	//	their samplers (smp_rtlinear everywhere, plus smp_nofilter for _3's
	//	previous-scale read) and r5_pp_prog_samplers programs each reflected
	//	name at its own reflected slot. The old blanket r5_set_sampler(code, 0,
	//	LINEAR) worked only because the embedded bodies declared exactly one
	//	sampler each.
	struct LumStage { R5_LumPass* pass; LPCSTR vs; LPCSTR ps; LPCSTR dbg; };
	const LumStage stages[3] = {
		{&g_lum_build, "stub_notransform_build", "bloom_luminance_1", "r5_lum_build"},
		{&g_lum_mid, "stub_notransform_filter", "bloom_luminance_2", "r5_lum_mid"},
		{&g_lum_final, "stub_notransform_filter", "bloom_luminance_3", "r5_lum_final"},
	};
	for (const LumStage& s : stages)
	{
		s.pass->vs = r5_corpus_vs(s.vs, s.dbg, s.pass->table, s.pass->vs);
		if (!s.pass->vs)
			return FALSE;
		s.pass->ps = r5_pp_corpus_compile(s.ps, s.pass->table, s.dbg);
		if (VK_NULL_HANDLE == s.pass->ps)
			return FALSE;
	}

	//	One state per pass, all three the same fixed-function recipe R4's
	//	blender_luminance.cpp asks for (no z, no stencil, no cull, no blend)
	//	with every reflected bank sampler programmed to its R4 semantics.
	if (!r5_pp_fixed_function_state(g_lum_build.table, "smp_rtlinear", g_lum_build.state) ||
	    !r5_pp_fixed_function_state(g_lum_mid.table, "smp_rtlinear", g_lum_mid.state) ||
	    !r5_pp_fixed_function_state(g_lum_final.table, "smp_rtlinear", g_lum_final.state))
		return FALSE;

	auto bind = [](R5_LumPass& pass, u32 it, LPCSTR name, ref_rt& rt) -> BOOL
	{
		R_constant* C = pass.table.get(name);
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK exposure: '%s' missing from reflection", name);
			return FALSE;
		}
		//	A pass whose list was never allocated is a wiring bug, not a runtime
		//	condition - and it used to be a null dereference on the level-load
		//	path, which is the worst place to find one. Report and fail the init
		//	instead: losing the meter costs adaptation, not the frame.
		if (!pass.tex[it])
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK exposure: '%s' has no texture list - pass not initialised", name);
			return FALSE;
		}
		pass.tex[it]->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
		return TRUE;
	};
	for (u32 it = 0; it < 2; ++it)
	{
		g_lum_build.tex[it] = xr_new<STextureList>();
		g_lum_mid.tex[it] = xr_new<STextureList>();
		g_lum_final.tex[it] = xr_new<STextureList>();
		//	R4 meters the CHAIN HEAD, not the full-resolution image
		//	(blender_luminance.cpp case 0: s_image = r2_RT_bloom1). The head is
		//	already a complete box downsample of the whole frame, which is what
		//	makes full coverage reachable in three stages. Parity-independent
		//	(only the final pass's pool entries alternate), but the list is
		//	still built per parity so all three passes index alike.
		if (!bind(g_lum_build, it, "s_image", rt_bloom_1))
			return FALSE;
		if (!bind(g_lum_mid, it, "s_image", rt_LUM_64))
			return FALSE;
		//	REFLECTED CORPUS NAMES, not R5's old s_lum/s_prev:
		//	bloom_luminance_3.ps reads the 8x8 through s_image like its two
		//	siblings and last frame's scale through s_tonemap
		//	(blender_luminance.cpp case 2 binds exactly those two). The final
		//	pass smooths against the OTHER pool entry - the one holding last
		//	frame's scale - and writes the one this parity names.
		if (!bind(g_lum_final, it, "s_image", rt_LUM_8) ||
		    !bind(g_lum_final, it, "s_tonemap", rt_LUM_pool[1 - it]))
			return FALSE;
	}

	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	-dxdebug motion-vector sanity probe. "Did the sky producer actually write a
//	velocity?" is otherwise a visual judgement on a two-channel FP16 image;
//	this answers it with a count. One 16x16 grid of single-texel copies out of
//	rt_MotionVectors per census window, taken at the top of phase_scene_begin -
//	the one point in the frame where the sky producer has already run and
//	nothing else has touched the target yet, since the G-buffer pass and rain's
//	forward pass both write it later.
//
//	Three properties are load-bearing:
//	- LAYOUT. VK_RenderScope::End only ends the rendering scope, it transitions
//	  no attachment (scope3dss_tempzb_update's own note), so this target can
//	  still be COLOR_ATTACHMENT_OPTIMAL from the producer's scope.
//	  VK_RenderTargets::Transition is therefore asked for the shader-read
//	  resting layout FIRST: it reads the tracked layout, no-ops when already
//	  there, and leaves the registry's bookkeeping truthful - only then is
//	  r5_readback_barrier's SHADER_READ<->TRANSFER_SRC round trip legal, and it
//	  returns the image to exactly the layout it found.
//	- SYNCHRONISATION. Nothing waits, ever. Completion is the timeline value
//	  this frame's submit will signal (FrameLoopVK.timeline_next + 1, the idiom
//	  VK_HW's retired-buffer collector already uses), and the host reads the
//	  mapped grid only once vkGetSemaphoreCounterValue has passed that value.
//	  An incomplete grid is SKIPPED, never waited on, so this cannot stall or
//	  deadlock the frame. The throttle is a cadence, not a synchronisation
//	  primitive, and is not used as one.
//	- HONEST ABSENCE. The counts print one window later beside the
//	  sky_mv_drawn flag stashed WITH that copy, never a flag re-read at print
//	  time: that flag is the only thing separating "the producer wrote zeros"
//	  from "the producer never ran".
static VkBuffer s_mvp_buf = VK_NULL_HANDLE;
static VmaAllocation s_mvp_alloc = VK_NULL_HANDLE;
static void* s_mvp_map = nullptr;
//	0 means no grid is outstanding. Only one is ever in flight, so the host
//	never reads a buffer the GPU may still be writing.
static u64 s_mvp_pending = 0;
static BOOL s_mvp_sky_drawn = FALSE;
static u32 s_mvp_width = 0;
static u32 s_mvp_height = 0;
static constexpr u32 R5_MV_PROBE_SIDE = 16;
static constexpr u32 R5_MV_PROBE_TEXELS = R5_MV_PROBE_SIDE * R5_MV_PROBE_SIDE;
//	A16B16G16R16F: four halves. Also the buffer offset alignment the copy needs.
static constexpr u32 R5_MV_PROBE_TEXEL_BYTES = 8;

static void r5_mv_probe_shutdown()
{
	if (s_mvp_buf)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, s_mvp_buf, s_mvp_alloc);
		s_mvp_buf = VK_NULL_HANDLE;
		s_mvp_alloc = VK_NULL_HANDLE;
		s_mvp_map = nullptr;
	}
	//	The timeline dies with the device, so an outstanding value from the old
	//	one would never be reached and the probe would latch off for the run.
	s_mvp_pending = 0;
}

static void r5_mv_probe(ref_rt& mv, BOOL sky_drawn)
{
	if (!RenderDebug::Enabled() || !mv)
		return;

	if (s_mvp_pending)
	{
		u64 completed = 0;
		if (VK_SUCCESS != vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed))
		{
			//	Drop the grid rather than wait on a timeline that cannot be
			//	queried; the next window records a fresh one.
			s_mvp_pending = 0;
			return;
		}
		if (completed < s_mvp_pending)
			return;
		if (!s_mvp_map)
		{
			s_mvp_pending = 0;
			return;
		}
		vmaInvalidateAllocation(HWVK.vma_allocator, s_mvp_alloc, 0, VK_WHOLE_SIZE);
		const u16* texel = (const u16*)s_mvp_map;
		u32 velocity_nonzero = 0;
		u32 any_nonzero = 0;
		for (u32 i = 0; i < R5_MV_PROBE_TEXELS; ++i, texel += 4)
		{
			//	A half is zero exactly when its 15 low bits are, which covers
			//	-0 and needs no half-to-float conversion to answer "did
			//	anything write here". xy is the velocity pair; zw is reported
			//	separately because which channels this install's sky body
			//	writes is a property of the mounted shader, not of this port.
			const u32 xy = u32(texel[0] & 0x7FFFu) | u32(texel[1] & 0x7FFFu);
			const u32 zw = u32(texel[2] & 0x7FFFu) | u32(texel[3] & 0x7FFFu);
			if (xy)
				++velocity_nonzero;
			if (xy || zw)
				++any_nonzero;
		}
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK sky mv probe: grid %ux%u over %ux%u | velocity nonzero %u/%u texels | "
		    "any channel nonzero %u/%u texels | sky_mv_drawn %s",
		    R5_MV_PROBE_SIDE, R5_MV_PROBE_SIDE, s_mvp_width, s_mvp_height,
		    velocity_nonzero, R5_MV_PROBE_TEXELS, any_nonzero, R5_MV_PROBE_TEXELS,
		    s_mvp_sky_drawn ? "yes" : "no");
		s_mvp_pending = 0;
	}

	static u32 next_probe = 0;
	if (!r5_throttled(next_probe, 5000))
		return;
	if (!FrameLoopVK.m_frame_valid)
		return;
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
		return;
	const VkImage img = RenderTargetsVK.ImageOf((VkImageView)mv->pRT);
	if (VK_NULL_HANDLE == img)
		return;
	const u32 w = mv->dwWidth;
	const u32 h = mv->dwHeight;
	//	The grid steps by w/SIDE from a half-step origin, so it needs at least
	//	two texels per cell for the origins to stay distinct and in range.
	if (w < R5_MV_PROBE_SIDE * 2 || h < R5_MV_PROBE_SIDE * 2)
		return;
	if (!s_mvp_buf)
	{
		VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bci.size = R5_MV_PROBE_TEXELS * R5_MV_PROBE_TEXEL_BYTES;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo aci{};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info{};
		if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &s_mvp_buf, &s_mvp_alloc, &info))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
			    "VK sky mv probe: readback buffer creation failed, instrument disabled");
			s_mvp_buf = VK_NULL_HANDLE;
			return;
		}
		s_mvp_map = info.pMappedData;
	}

	//	A barrier is illegal inside a rendering scope, and the layout the
	//	registry tracks is the only truthful source for this image's current
	//	one - see this instrument's header comment.
	RenderScopeVK.End(cmd);
	RenderTargetsVK.Transition(cmd, (VkImageView)mv->pRT, FALSE);
	r5_readback_barrier(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, TRUE);

	VkBufferImageCopy regions[R5_MV_PROBE_TEXELS] = {};
	for (u32 gy = 0; gy < R5_MV_PROBE_SIDE; ++gy)
		for (u32 gx = 0; gx < R5_MV_PROBE_SIDE; ++gx)
		{
			const u32 i = gy * R5_MV_PROBE_SIDE + gx;
			VkBufferImageCopy& r = regions[i];
			r.bufferOffset = VkDeviceSize(i) * R5_MV_PROBE_TEXEL_BYTES;
			r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
			r.imageOffset = {int32_t(gx * (w / R5_MV_PROBE_SIDE) + w / (R5_MV_PROBE_SIDE * 2)),
			                 int32_t(gy * (h / R5_MV_PROBE_SIDE) + h / (R5_MV_PROBE_SIDE * 2)), 0};
			r.imageExtent = {1, 1, 1};
		}
	vkCmdCopyImageToBuffer(cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_mvp_buf,
	                       R5_MV_PROBE_TEXELS, regions);

	r5_readback_barrier(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT, FALSE);

	//	Stashed only once the copy is recorded, so the counts printed next
	//	window and the flag beside them describe the same frame.
	s_mvp_pending = FrameLoopVK.timeline_next + 1;
	s_mvp_sky_drawn = sky_drawn;
	s_mvp_width = w;
	s_mvp_height = h;
}

//////////////////////////////////////////////////////////////////////////
void CRenderTarget::phase_scene_begin()
{
	if (!Valid())
		return;

	//	New frame: nobody has cleared rt_Accumulator yet (R4's
	//	dwAccumulatorClearMark reset point - see the member's comment).
	m_accum_cleared_frame = FALSE;

	//	Sampled BEFORE the staged binds below are applied, so the grid sees
	//	exactly what the sky producer left and nothing this pass writes. Whole
	//	instrument is -dxdebug-gated and window-throttled inside.
	r5_mv_probe(rt_MotionVectors, m_sky_mv_drawn);

	//	R4 splits this into two functions: one called once per real frame that
	//	unconditionally clears the position, heat and depth-stencil targets
	//	directly, and the real G-buffer bind with no clear at all. The colour
	//	target is NEVER cleared - R4 relies on full-coverage opaque overdraw to
	//	cover every pixel of it.
	//
	//	The motion-vector slot matches R4 on the frames the sky producer ran,
	//	and deliberately diverges on the frames it did not. R4 gates that
	//	sky-velocity producer on o.ssfx_motionvectors ahead of its G-buffer
	//	pass (CRender::Render, r4_R_render.cpp): the producer binds the target
	//	alone, clears it explicitly, then draws the sky - so the clear R4 does
	//	perform is the producer's OWN, on producer frames only. Neither of R4's
	//	scene functions adds one: phase_scene_prepare clears position, heat and
	//	the depth-stencil only, and phase_scene_begin's four-target rebind
	//	carries no clear at all, so the sky velocity survives into the pass and
	//	a non-producer frame keeps whatever the target already held. The buffer
	//	has real consumers: CBlender_ssfx_taa - which despite the name is
	//	defined in blender_smaa.cpp, and that class/file mismatch is what makes
	//	this claim look false on a grep - binds it as s_mv on its TAA element
	//	and as s_motion_vectors on its prepare and sharpen elements, and R5's
	//	own TAA arm samples it. R5's producer is the same block in
	//	CRender::Render (r5.cpp): it clears its own slot before drawing, just
	//	as R4's does, and reports itself through m_sky_mv_drawn. On a frame it
	//	ran, slot 3 drops out of the mask below and that velocity survives,
	//	which is R4's behaviour. On a frame it did not, slot 3 CLEARS here -
	//	the one deliberate divergence, since R4 leaves the stale content - so a
	//	consumer reads a reliable zero instead of whatever the previous frame
	//	or content creation left in the image.
	//
	//	One scope open, per-slot load ops: position/heat (0,2) always CLEAR,
	//	colour (1) LOAD so it keeps whatever it held, motion vectors (3) per the
	//	producer. Forced open (ClearColorSlotsNextOpen bypasses
	//	VK_RenderScope::Set's same-attachment early-out - see its header
	//	comment) so the clear runs even if nothing draws this frame and the
	//	scope this phase's draws land in is deterministic rather than left to
	//	the first geometry draw.
	RCache.set_RT(rt_Position->pRT, 0);
	RCache.set_RT(rt_Color->pRT, 1);
	RCache.set_RT(rt_Heat->pRT, 2);
	RCache.set_RT(rt_MotionVectors->pRT, 3);
	RCache.set_ZB(rt_Depth->pZRT);
	u32 clear_slots = (1u << 0) | (1u << 2);
	if (!m_sky_mv_drawn)
		clear_slots |= (1u << 3);
	RenderScopeVK.ClearColorSlotsNextOpen("scene begin", clear_slots);
	RenderScopeVK.ClearDepthNextOpen("scene begin");
	RCache.set_RT_apply();
}

//////////////////////////////////////////////////////////////////////////
//	Wallmarks draw into rt_Color with the scene depth still attached, exactly
//	R4's target set (u_setrt(rt_Color, NULL, NULL, ZB) in
//	r4_rendertarget_phase_combine.cpp). The depth test on / write off
//	half is the wallmark elements' own state - the wallmark blenders disable
//	ZWRITEENABLE - so the phase only carries R4's override state: stencil LE
//	0x01, CCW cull and RGB-only colour write. The scope switch itself happens at
//	the first draw, exactly as phase_forward_begin's note describes.
//
//	TRAP: the set_Stencil below does not survive to the draws. Every wallmark
//	element carries its own SState, and set_Element applies it - clobbering the
//	stencil state programmed here, so the draws run ALWAYS/KEEP and are gated by
//	depth alone. That still reproduces R4's picture, but only incidentally:
//	stencil IS live under VK and the G-buffer blenders write 0x01, so 0x01 is
//	exactly where depth passes anyway. Do not rely on the stencil test here
//	being what excludes anything.
//	The level wallmarks drawn here are R5's m_wmarks (collected by the flat
//	walk's static wmark arm and add_Dynamic's dynamic wmark gate, r5.cpp);
//	R4 draws the same visuals out of mapStaticSorted.Wmark then
//	mapDynamicSorted.Wmark via r_dsgraph_render_wmarks - same elements, same
//	per-visual draw, no dsgraph to dispatch through. R4 sorts each of those
//	two pools ascending by distSQ independently and drains statics THEN
//	dynamics (two back-to-back std::sort calls, never merged), so a static
//	wallmark always draws before every dynamic one regardless of relative
//	distance; WmarkEntry::dynamic is the partition key that reproduces that
//	split out of R5's single stash.
void CRenderTarget::phase_wallmarks()
{
	if (!Valid())
		return;

	r5_set_single_RT(rt_Color->pRT, rt_Depth->pZRT);

	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
	RCache.set_CullMode(CULL_CCW);
	RCache.set_ColorWriteEnable(D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);

	//	Level wallmarks, one draw per collected visual - the same shape
	//	render_scene_water uses for its per-visual list. Partitioned into
	//	static/dynamic pointer scratch lists (the same shape
	//	render_scene_forward's s_cam_plain uses) rather than reordering
	//	m_wmarks itself, then each half sorted ascending by distSQ and drawn in
	//	R4's static-first order.
	static xr_vector<const CRender::WmarkEntry*> s_static_wmarks;
	static xr_vector<const CRender::WmarkEntry*> s_dynamic_wmarks;
	s_static_wmarks.clear();
	s_dynamic_wmarks.clear();
	for (const CRender::WmarkEntry& w : RImplementation.m_wmarks)
		(w.dynamic ? s_dynamic_wmarks : s_static_wmarks).push_back(&w);

	const auto by_distSQ_asc = [](const CRender::WmarkEntry* a, const CRender::WmarkEntry* b)
	{ return a->distSQ < b->distSQ; };
	std::sort(s_static_wmarks.begin(), s_static_wmarks.end(), by_distSQ_asc);
	std::sort(s_dynamic_wmarks.begin(), s_dynamic_wmarks.end(), by_distSQ_asc);

	for (const xr_vector<const CRender::WmarkEntry*>* pool : {&s_static_wmarks, &s_dynamic_wmarks})
	{
		for (const CRender::WmarkEntry* w : *pool)
		{
			RCache.set_xform_world(w->xform);
			RCache.set_Element(w->e);
			w->v->Render(1.f);
		}
	}
	RCache.set_xform_world(Fidentity);
}

//////////////////////////////////////////////////////////////////////////
//	Frame-start plumbing, ahead of every phase that reads the exposure pool or
//	the second viewport. Owns no render target of its own.
void CRenderTarget::phase_frame_begin()
{
	if (!Valid())
		return;

	//	New frame: the sky-velocity producer has not run yet, so
	//	phase_scene_begin below must clear the motion-vector slot unless it
	//	does (see the member's own comment, r5_rendertarget.h).
	m_sky_mv_drawn = FALSE;

	//	Prime the pool before anything reads it. R4 clears both entries to
	//	127/255 in its ctor (r4_rendertarget.cpp, TONEMAP block); Create() here
	//	cannot, because it runs outside the frame loop and the only clear the
	//	VK layer offers is an attachment load op needing the frame's command
	//	buffer. (vkCmdClearColorImage on the upload pool is NOT available:
	//	VK_RenderTargets::Create allocates targets with
	//	SAMPLED|COLOR_ATTACHMENT usage and no TRANSFER_DST, so a clear command
	//	on them is invalid.) This is the first phase CRender::Render runs, so
	//	it is the earliest in-frame point there is. It matters for exactly one
	//	consumer: the surface_set below hands the pool entry to sky2.vs, which
	//	multiplies the sky cube by it with NO finite/range guard - unlike
	//	g_LumBuildPS and g_LumFinalPS, which both reseed. Undefined image
	//	memory there is one arbitrarily exposed sky frame at frame 0 and after
	//	every vid_restart. rt_LUM_8 is deliberately not primed: phase_luminance
	//	writes it and reads it back within the same phase, so it is never read
	//	undefined. m_frame_valid is checked because set_RT_apply silently no-
	//	ops without a live frame - latching m_lum_primed on such a frame would
	//	skip the clear for good.
	if (!m_lum_primed && FrameLoopVK.m_frame_valid && rt_LUM_pool[0] && rt_LUM_pool[1])
	{
		m_lum_primed = TRUE;
		for (u32 it = 0; it < 2; ++it)
		{
			r5_set_single_RT(rt_LUM_pool[it]->pRT, nullptr);
			//	R4's clear colour verbatim. Inside g_LumFinalPS's [0.05, 20]
			//	guard, and the middlegray the disabled-tonemap path settles at.
			RenderScopeVK.ClearNextOpen("lum pool prime", 127.0f / 255.0f);
			//	Apply without a draw - the load op is what does the work.
			RCache.set_RT_apply();
		}
	}

	//	rt_secondVP's own header comment - primed here for the same reason and
	//	by the same idiom as rt_LUM_pool immediately above (this is the
	//	earliest in-frame point there is), because a scope-lens element could
	//	in principle sample s_vp2 before the second-viewport wiring's
	//	RenderToTarget(rtSVP) ever writes it (first frame with the weapon
	//	equipped, or before the first scheduled SVP frame at frameDelay's
	//	cadence). Clears to transparent black, this file's universal stand-in
	//	for an as-yet- unwritten target.
	if (!m_secondvp_primed && FrameLoopVK.m_frame_valid && rt_secondVP)
	{
		m_secondvp_primed = TRUE;
		r5_set_single_RT(rt_secondVP->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("secondVP prime", 0.f);
		RCache.set_RT_apply();
	}

	//	Expose the sky the way R4 does: point s_tonemap at the completed
	//	luminance pool before the sky draws, so sky2.vs scales the cube BEFORE
	//	sky2.ps curves it. m_lum_cur flips at the end of phase_composite, so at
	//	the top of the frame the finished scale is the OTHER slot.
	//
	//	Exactly once per frame, and before the sky draws: the sky and the
	//	mounted combine both read this one named texture, so re-pointing it
	//	between them would leave them holding differently exposed skies and the
	//	fog blend would converge geometry onto a destination that no longer
	//	matches the visible sky.
	const u32 lum_done = m_lum_cur ^ 1;
	if (t_LUM_dest && rt_LUM_pool[lum_done] && rt_LUM_pool[lum_done]->pTexture)
		t_LUM_dest->surface_set(rt_LUM_pool[lum_done]->pTexture->surface_get());
}

//////////////////////////////////////////////////////////////////////////
//	The attachment record for the sky and cloud draws: what those draws write
//	into, answerable from a log alone rather than from the absence of a
//	validation warning. Colour attachment count, then which target occupies
//	each of the scope's four colour slots.
//
//	Read back from the OPEN SCOPE, never from the values just requested - a
//	bind the frame loop refused would otherwise be recorded as bound. Slot
//	indices are the scope's own and are never compacted, so slotN is
//	fragment-shader Location N, and `colour` is the highest occupied slot plus
//	one rather than a population count: an interior hole still reads null.
//
//	Targets are named by the registry name shared code knows them by, because
//	a VkImageView handle names nothing a reader can act on. Only the targets
//	this destination can legally be built from are recognised; anything else
//	is reported foreign rather than guessed at.
//
//	Emitted at the scope open because that is where the draws observe it:
//	CEnvironment::RenderSky/RenderClouds and the lens flare they run reach
//	geometry, shaders, textures and the viewport depth range only, and rebind
//	no attachment between the open and the draws.
static void r5_sky_attach_record(const ref_rt& scene, const ref_rt& bloom_src)
{
	static u32 s_sky_attach_next = 0;
	if (!RenderDebug::Enabled() || !FrameLoopVK.m_frame_valid || !r5_throttled(s_sky_attach_next, 5000))
		return;

	const VkImageView active_view = FrameLoopVK.ActiveColorView();
	//	"swapchain" only when this frame genuinely acquired one -
	//	presentation-suppressed frames record into the offscreen final-frame
	//	target instead (FrameLoopVK.m_offscreen_active, vkHW.h), and a
	//	diagnostic that called that view "swapchain" would misreport an
	//	SVP/scope-camera frame as reaching the screen when it never does.
	LPCSTR active_label = FrameLoopVK.m_offscreen_active ? "offscreen" : "swapchain";
	auto slot = [&](u32 i) -> LPCSTR
	{
		const VkImageView v = RenderScopeVK.ColorView(i);
		if (VK_NULL_HANDLE == v)
			return "null";
		if (scene && v == (VkImageView)scene->pRT)
			return scene->cName.c_str();
		if (bloom_src && v == (VkImageView)bloom_src->pRT)
			return bloom_src->cName.c_str();
		if (v == active_view)
			return active_label;
		return "foreign";
	};

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK sky attach: colour=%u | slot0=%s slot1=%s slot2=%s slot3=%s",
	    RenderScopeVK.ColorCount(), slot(0), slot(1), slot(2), slot(3));
}

//////////////////////////////////////////////////////////////////////////
//	The mounted scene combine's destination, staged and cleared before the sky
//	draws into it: R4's dual LDR pair is the sky's own target, and the combine
//	blends over what the sky left by source alpha, so a fully fogged pixel
//	converges onto the sky rather than onto a fog colour. Both attachments are
//	cleared, because a mounted body that declares one output must leave the
//	high image at zero.
//
//	The scene depth-stencil is attached for the combine's stencil mask alone.
//	No depth clear is armed here: the geometry stencil this pass tests against
//	is written during the G-buffer phase and MUST survive to the combine draw.
void CRenderTarget::phase_scene_combine_begin()
{
	if (!Valid())
		return;

	//	No bloom set: the composite writes the presented image directly through
	//	its own else arm, so the sky has to be staged there too. Otherwise the
	//	sky draws into whichever target the preceding AO phase left bound and
	//	the combine blends over a stale intermediate instead of over the sky.
	//
	//	No clear is armed here on purpose: SetFrameTarget takes its clear as a
	//	parameter and does not consume the ClearNextOpen latch, so one armed
	//	here would leak into the next scope. The frame loop already cleared the
	//	swapchain when it began, and this reopen loads over that.
	if (!m_bloom_ok)
	{
		RCache.set_RT_present();
		//	R4's pre-sky backend state, the same pair the bloom path sets
		//	below; the swapchain scope carries no depth-stencil, so the
		//	stencil disable is state hygiene rather than a live test.
		RCache.set_CullMode(CULL_NONE);
		RCache.set_Stencil(FALSE);
		r5_sky_attach_record(rt_scene, rt_bloom_src);
		return;
	}

	RCache.set_RT(rt_scene->pRT, 0);
	RCache.set_RT(rt_bloom_src->pRT, 1);
	RCache.set_RT(nullptr, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB(rt_Depth->pZRT);
	//	Forced open with no draw: the load op is the clear, and a latch armed
	//	but never consumed would leak into whichever scope opens next.
	RenderScopeVK.ClearNextOpen("scene combine begin", 0.f);
	RCache.set_RT_apply();

	//	Both attachments stay bound across the sky and cloud draws. The mounted
	//	sky2.ps declares `low : SV_Target0` AND `high : SV_Target1`, so reducing
	//	the set to slot 0 here discarded the sky's high image - the one R4
	//	captures into rt_Generic_1 and the composite blends over by source
	//	alpha, which is what makes a fully fogged pixel bloom like the sky
	//	behind it. clouds.ps declares a single SV_Target and simply performs no
	//	store into slot 1; the scope's clear stands there, which is R4's result
	//	(u_setrt(rt_Generic_0, rt_Generic_1, rt_Heat, ...) is live across both
	//	of R4's draws too). rt_Heat needs no R5 counterpart in this phase: no
	//	sky or cloud body declares SV_Target2.

	//	R4's pre-sky backend state. The sky and cloud elements re-seed stencil
	//	from their own blocks, so the geometry mask is read-only across them
	//	either way.
	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(FALSE);
	r5_sky_attach_record(rt_scene, rt_bloom_src);
}

//////////////////////////////////////////////////////////////////////////
void CRenderTarget::phase_distort_begin()
{
	if (!Valid())
		return;

	//	rt_Distort with the scene depth still bound: the distortion elements are
	//	world geometry and have to be occluded by whatever stands in front of
	//	them. Safe to keep bound because the clear below is colour-only -
	//	ClearNextOpen no longer touches depth, so the scene depth the
	//	post-composite forward pass tests against survives this phase.
	r5_set_single_RT(rt_Distort->pRT, rt_Depth->pZRT);

	//	R4's clear verbatim (r4_rendertarget_phase_combine.cpp)/255 is the xy
	//	neutral, matching what water and glass write as offset*0.5+0.5, but
	//	BLUE clears to 0.0 - the z channel is the haze weight combine_2 lerps
	//	toward bloom*def_hdr by, and waterd.ps writes it 0 explicitly while
	//	particle_distort.ps carries a real value. A 0.498 blue clear would lerp
	//	the ENTIRE frame halfway to bloom the moment the haze term is applied.
	RenderScopeVK.ClearNextOpen("distort begin", 127.0f / 255.0f, 127.0f / 255.0f, 0.0f, 127.0f / 255.0f);

	//	Forced open, not left for the first distortive draw.
	//	render_scene_distort() (r5.cpp) has its own m_distort-empty early
	//	return that calls this function with NO draw following it -
	//	specifically so mode 12's raw-rt_Distort debug decode never samples
	//	driver-undefined memory on a session with -nodistort - see that call
	//	site's own comment for the R4 rationale (R4 skips this whole clear+bind
	//	when its own bDistort folds to FALSE,
	//	r4_rendertarget_phase_combine.cpp, which is exactly R5's mode-12 gap: a
	//	debug instrument R4 never had). Without RCache.set_RT_apply() here,
	//	that early-return caller's ClearNextOpen arm above sat latched but
	//	never consumed (nothing ever drew to trigger the scope switch) - this
	//	file's own established no-draw-clear idiom
	//	(phase_accumulate/render_scene_smap/this function's own scene-begin
	//	sibling) applied so the neutral actually lands in rt_Distort every time
	//	this function runs, not only on frames something distortive happens to
	//	draw afterward.
	RCache.set_RT_apply();
}

//////////////////////////////////////////////////////////////////////////
void CRenderTarget::phase_smap_begin(u32 cascade)
{
	if (cascade >= R5_SMAP_CASCADES || !rt_smap[cascade])
		return;

	//	Zero colour attachments: the shadow elements write no colour, only depth,
	//	and unbound slots in the set are a validation error unless every shader in
	//	the pipeline also writes no colour. Four explicit nulls is what makes sure
	//	the PSO key carries that count so the pipeline built here matches.
	r5_set_single_RT(nullptr, rt_smap[cascade]->pZRT);
	RenderScopeVK.ClearNextOpen("smap begin", 0.f);
	//	A depth-only pass: the shadow map IS the depth attachment, so it has to
	//	start clear each time this phase opens.
	RenderScopeVK.ClearDepthNextOpen("smap begin");
}

//	The rain twin: same depth-only shape, its own target.
void CRenderTarget::phase_rain_smap_begin()
{
	if (!rt_rain_smap)
		return;
	r5_set_single_RT(nullptr, rt_rain_smap->pZRT);
	RenderScopeVK.ClearNextOpen("rain smap begin", 0.f);
	RenderScopeVK.ClearDepthNextOpen("rain smap begin");
}

//	The spot-light twin: same depth-only shape, called once PER SHADOWED LIGHT
//	(see CRender::render_spot_smap), so the clear-on-open below fires that many
//	times a frame - correct, since the one target is being reused from scratch
//	for a different light's occluders each time. -up: see r5_rendertarget.h's
//	own declaration comment for the full bucket-cache mechanism, root-cause
//	evidence and why a bucket switch below is a pointer repoint (plus, spot
//	only, a texture-table rebind) rather than a destroy()+create() any more.
void CRenderTarget::ensure_spot_smap_size(u32 size)
{
	if (!rt_spot_smap)
		return;
	const u32 bucket = r5_smap_bucket_index(size);
	ref_rt& cached = rt_spot_smap_bucket[bucket];
	if (!cached)
	{
		const u32 bsize = s_smap_bucket_sizes[bucket];
		string64 nm;
		xr_sprintf(nm, "$user$spot_smap_%u", bsize);
		cached.create(nm, bsize, bsize, D3DFMT_D32F_LOCKABLE);
		if (!cached)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK targets: spot shadow map bucket %ux%u failed; retaining current %ux%u map",
				bsize, bsize, rt_spot_smap->dwWidth, rt_spot_smap->dwHeight);
			return;
		}
		//	Census: a genuine GPU allocation, not a repoint - see r5.cpp's
		//	own '* VK smap' report (CRender::Render's phase census block)
		//	for why this must read 0 once every bucket a scene actually
		//	uses has been touched once.
		++g_r5_smap_resizes;
	}
	if (rt_spot_smap._get() == cached._get())
		return;
	rt_spot_smap = cached;
	//	Re-point every table entry accum_init/vol_spot_init snapshotted against
	//	the OLD pTexture object the repoint above just replaced - retired the
	//	per-frame per-light rebind these two tables used to get, so nothing
	//	else in this file refreshes them any more.
	for (u32 i = 0; i < 2; ++i)
	{
		if (g_accum_sp_shadowed.tex[i] && R5_ACCUM_NO_SLOT != g_accum_sp_shadowed.slot_smap)
		{
			for (auto& kv : *g_accum_sp_shadowed.tex[i])
				if (kv.first == g_accum_sp_shadowed.slot_smap)
					kv.second = rt_spot_smap->pTexture;
		}
		//	g_accum_sp_normal holds its own copy of the same s_smap binding
		//	(accum_init) for R4's SE_L_NORMAL case - repointed identically so
		//	a NORMAL-selected light does not sample the retired texture.
		if (g_accum_sp_normal.tex[i] && R5_ACCUM_NO_SLOT != g_accum_sp_normal.slot_smap)
		{
			for (auto& kv : *g_accum_sp_normal.tex[i])
				if (kv.first == g_accum_sp_normal.slot_smap)
					kv.second = rt_spot_smap->pTexture;
		}
		if (g_vol_spot_tex[i])
		{
			for (auto& kv : *g_vol_spot_tex[i])
				if (kv.first == g_vol_spot_smap_slot)
					kv.second = rt_spot_smap->pTexture;
		}
		if (g_vol_lv_tex[i])
		{
			for (auto& kv : *g_vol_lv_tex[i])
				if (kv.first == g_vol_lv_smap_slot)
					kv.second = rt_spot_smap->pTexture;
		}
	}
}

//	Same mechanism, per rt_point_smap[face]'s own rt_point_smap_bucket
//	[face][] cache (one independent set of four buckets PER FACE, since up
//	to six different-sized point-light faces can each want a different
//	bucket within the same frame) - see r5_rendertarget.h's own comment
//	for why no texture-table re-point is needed here.
void CRenderTarget::ensure_point_smap_size(u32 face, u32 size)
{
	if (face >= 6 || !rt_point_smap[face])
		return;
	const u32 bucket = r5_smap_bucket_index(size);
	ref_rt& cached = rt_point_smap_bucket[face][bucket];
	if (!cached)
	{
		const u32 bsize = s_smap_bucket_sizes[bucket];
		string64 nm;
		xr_sprintf(nm, "$user$point_smap_%u_%u", face, bsize);
		cached.create(nm, bsize, bsize, D3DFMT_D32F_LOCKABLE);
		if (!cached)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK targets: point shadow map[%u] bucket %ux%u failed; retaining current %ux%u map",
				face, bsize, bsize, rt_point_smap[face]->dwWidth, rt_point_smap[face]->dwHeight);
			return;
		}
		++g_r5_smap_resizes;
	}
	if (rt_point_smap[face]._get() != cached._get())
		rt_point_smap[face] = cached;
}

void CRenderTarget::phase_spot_smap_begin()
{
	if (!rt_spot_smap)
		return;
	r5_set_single_RT(nullptr, rt_spot_smap->pZRT);
	//	DEPTH clear only. This scope binds NO colour attachment, so an armed
	//	colour clear cannot be consumed here - it stays latched and fires on
	//	the next scope that does have one, which is phase_accumulate reopening
	//	rt_Accumulator the moment render_spot_smap returns. That wiped every
	//	light accumulated so far, once per shadowed light, and it took out
	//	POINT lights too, which never touch this pass at all. Symptom with
	//	Symptom when it leaked: an almost entirely black frame with only
	//	forward-drawn particles left, while unshadowed spots lit correctly.
	RenderScopeVK.ClearDepthNextOpen("spot smap begin");
}

//	Point twin of phase_spot_smap_begin above - same depth-only, clear-every-
//	call shape, same reason (an armed colour clear must not survive into
//	rt_Accumulator's reopen). 'face' is a face index 0..5 into rt_point_smap[]
//	- opens once per face per shadowing point light this frame (rt_point_smap's
//	own comment), not once per face of a single frame-wide owner any more.
void CRenderTarget::phase_point_smap_begin(u32 face)
{
	if (face >= 6 || !rt_point_smap[face])
		return;
	r5_set_single_RT(nullptr, rt_point_smap[face]->pZRT);
	RenderScopeVK.ClearDepthNextOpen("point smap begin");
}

//////////////////////////////////////////////////////////////////////////
//	dxdebug twin of R4's exposure readback
//	(r4_rendertarget_phase_luminance.cpp). The DX side creates a staging
//	texture and stalls the pipe once a second; Vulkan can do better with the
//	same cadence: last frame's 1x1 R32F pool entry is copied into a
//	persistently mapped host buffer, and the PREVIOUS tick's value is printed
//	before the new copy is recorded - one tick of latency, zero stalls, no
//	fences. The copy is recorded outside any rendering scope (barriers are
//	illegal inside one) and round-trips the image SHADER_READ -> TRANSFER_SRC
//	-> SHADER_READ so the scope machinery's layout bookkeeping stays truthful.
//	That one tick of latency is why the companion values are STASHED rather
//	than read fresh at print time: printing this tick's adapt_w next to last
//	tick's scale silently paired two different frames a whole second apart,
//	which is precisely the kind of skew this record exists to rule out. The
//	pending struct carries every field alongside the value it belongs to.
static VkBuffer s_expo_buf = VK_NULL_HANDLE;
static VmaAllocation s_expo_alloc = VK_NULL_HANDLE;
static void* s_expo_map = nullptr;
static BOOL s_expo_primed = FALSE;
//	Timeline value that proves the in-flight copy into s_expo_buf finished
//	(timeline_next + 1 at record time, as r5_mv_probe does).
static u64 s_expo_timeline = 0;
//	FrameLoopVK.timeline_epoch the value above belongs to: RecreateSwapchain
//	makes a new timeline that restarts at 0, so a value from an older epoch
//	would never be reached.
static u64 s_expo_epoch = 0;

struct R5ExposureSample
{
	float adapt_w = 0.f;
	float dt = 0.f;
	float adapt_rate = 0.f;
	float mg = 0.f;
	float lowlum = 0.f;
	float amount = 0.f;
	float fog_near = 0.f;
	float fog_far = 0.f;
	Fvector3 fog_color{};
};
static R5ExposureSample s_expo_pending;

static void r5_exposure_shutdown()
{
	if (s_expo_buf)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, s_expo_buf, s_expo_alloc);
		s_expo_buf = VK_NULL_HANDLE;
		s_expo_alloc = VK_NULL_HANDLE;
		s_expo_map = nullptr;
		s_expo_primed = FALSE;
	}
	//	The timeline dies with the device; an old value would never be reached.
	s_expo_timeline = 0;
	s_expo_epoch = 0;
}

static void r5_exposure_readback(VkImage scale_img, const R5ExposureSample& sample)
{
	if (VK_NULL_HANDLE == scale_img)
		return;
	if (!s_expo_buf)
	{
		VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bci.size = 4;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo aci{};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info{};
		if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &s_expo_buf, &s_expo_alloc, &info))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK exposure: readback buffer creation failed, instrument disabled");
			s_expo_buf = VK_NULL_HANDLE;
			return;
		}
		s_expo_map = info.pMappedData;
	}

	//	Previous tick's value first - this tick's copy lands after submit - and
	//	with the companion values that were stashed WITH it, never with this
	//	tick's. R4's twin reads its scale synchronously and so prints one
	//	frame's numbers; matching that coherence is what makes the two records
	//	comparable rather than merely similar.
	//	A swapchain rebuild replaced the timeline since the copy was recorded,
	//	so its value is not comparable with the new timeline's counter:
	//	abandon that sample and fall through to record a fresh one rather
	//	than waiting on a value that never arrives.
	if (s_expo_primed && s_expo_epoch != FrameLoopVK.timeline_epoch)
	{
		s_expo_primed = FALSE;
		s_expo_timeline = 0;
	}
	if (s_expo_primed && s_expo_map)
	{
		//	The copy was recorded last tick but not necessarily executed: wait
		//	for its timeline value (never block - skip this tick instead, which
		//	also keeps a new copy from overwriting the buffer mid-flight), then
		//	invalidate the host cache before reading the non-coherent mapping.
		u64 completed = 0;
		if (VK_SUCCESS != vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed))
		{
			s_expo_primed = FALSE;
			s_expo_timeline = 0;
			return;
		}
		if (completed < s_expo_timeline)
			return;
		vmaInvalidateAllocation(HWVK.vma_allocator, s_expo_alloc, 0, VK_WHOLE_SIZE);
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK exposure: scale %.4f | adapt_w %.4f dt %.4f adapt_rate %.2f"
		    " | mg %.2f lowlum %.2f amount %.2f"
		    " | fog near %.1f far %.1f color %.3f %.3f %.3f",
		    *(const float*)s_expo_map, s_expo_pending.adapt_w, s_expo_pending.dt,
		    s_expo_pending.adapt_rate, s_expo_pending.mg, s_expo_pending.lowlum,
		    s_expo_pending.amount, s_expo_pending.fog_near, s_expo_pending.fog_far,
		    s_expo_pending.fog_color.x, s_expo_pending.fog_color.y, s_expo_pending.fog_color.z);
	}


	VkCommandBuffer cmd = FrameLoopVK.frames[FrameLoopVK.frame_index].cmd;
	if (VK_NULL_HANDLE == cmd)
		return;
	if (RenderScopeVK.IsOpen())
		RenderScopeVK.End(cmd);

	r5_readback_barrier(cmd, scale_img, VK_IMAGE_ASPECT_COLOR_BIT, TRUE);

	VkBufferImageCopy region{};
	region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.imageExtent = {1, 1, 1};
	vkCmdCopyImageToBuffer(cmd, scale_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_expo_buf, 1, &region);

	r5_readback_barrier(cmd, scale_img, VK_IMAGE_ASPECT_COLOR_BIT, FALSE);

	//	Stashed only once the copy this tick is actually recorded, so the value
	//	the next tick reads out of the buffer and the numbers printed beside it
	//	always come from the same frame.
	s_expo_pending = sample;
	s_expo_primed = TRUE;
	s_expo_timeline = FrameLoopVK.timeline_next + 1;
	s_expo_epoch = FrameLoopVK.timeline_epoch;
}

//	dxdebug diagnostic for the black-shadowed-light bug: static comparison of
//	this file's spot path (g_AccumSpotPS::spot_shadow,
//	CRender::build_spot_xform, render_spot_smap) against the KNOWN-GOOD sun
//	path (build_sun_xform, render_scene_smap) found no structural divergence -
//	same perspective-vs-ortho shape both derived from build_camera_dir +
//	mul(P,V), identical suv = sc.xy*(0.5,-0.5)+0.5 and zref = sc.z-bias math,
//	identical SamplerComparisonState recipe (LINEAR/CLAMP/COMPARISONFUNC
//	LESS_EQUAL, composite_init vs accum_init), identical
//	ClearDepthNextOpen/LOAD scope handling. What static reading cannot settle
//	is whether the depth map actually HOLDS what the accumulate pass's compare
//	expects at runtime. This probes a point 0.3m in front of the light along
//	its own axis - too close to the fixture for any real static occluder to sit
//	between it and the light, so a healthy map/compare pair MUST read LIT
//	there. Twin of r5_exposure_readback just above: same tick-latency buffered
//	copy, same reason (no fence stall, honest layout bookkeeping via
//	RenderScopeVK::End). 2 slots: [0] near-field (0.3m from the light - was the
//	only point probed before), [1] far-field (85% of the light's range).
//	Perspective shadow maps store depth non-linearly, so the flat post-divide
//	bias the compare applies protects near and far unevenly - probing both ends
//	is how we tell a range-dependent bias problem (one slot LIT, the other
//	OCCLUDED) apart from a wholesale UV/axis convention bug (both slots wrong
//	the same way).
static VkBuffer s_spot_probe_buf = VK_NULL_HANDLE;
static VmaAllocation s_spot_probe_alloc = VK_NULL_HANDLE;
static void* s_spot_probe_map = nullptr;
static BOOL s_spot_probe_primed[2] = {FALSE, FALSE};
static float s_spot_probe_zref[2] = {0.f, 0.f};
static float s_spot_probe_suv_x[2] = {0.f, 0.f}, s_spot_probe_suv_y[2] = {0.f, 0.f};
//	Identity of whichever light's copy is CURRENTLY in flight for this slot -
//	saved when the copy is queued below, printed one call later alongside
//	'stored' (see the primed report's comment): the throttle that gates calls
//	to this function is shared across every shadowed light in the scene, so
//	without this the "stored-depth" printed here could silently be describing
//	a different light than the one named in the same line.
static Fvector s_spot_probe_light_pos[2];
static u32 s_spot_probe_light_ordinal[2] = {0, 0};
static u32 s_spot_probe_casters_considered[2] = {0, 0}, s_spot_probe_casters_drawn[2] = {0, 0};

static void r5_spot_shadow_probe_shutdown()
{
	if (s_spot_probe_buf)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, s_spot_probe_buf, s_spot_probe_alloc);
		s_spot_probe_buf = VK_NULL_HANDLE;
		s_spot_probe_alloc = VK_NULL_HANDLE;
		s_spot_probe_map = nullptr;
		s_spot_probe_primed[0] = s_spot_probe_primed[1] = FALSE;
	}
}

//	Smap_px is rt_spot_smap's own size - CRenderTarget::rt_spot_smap.create's
//	512 literal (r5_rendertarget.cpp), passed rather than hardcoded twice. slot
//	= near-field probe (0.3m from the light), 1 = far-field (85% of
//	L->get_range()). Call once per slot per light; each slot keeps its own
//	readback state so the two don't clobber each other's 1-tick-latency copy.
//	light_ordinal/casters_considered/casters_drawn: this light's own place in
//	THIS frame's shadow census (n_smap_rendered so far, and the c/d locals
//	render_spot_smap just filled in for it) - the caller's frame-wide totals
//	(n_smap_considered/n_smap_draws) sum every shadowed light, so pairing those
//	with a single probed light's result was comparing two different lights'
//	data. WHOLE-MAP statistics for the light that just rendered, as opposed to
//	the two fixed texels r5_spot_shadow_probe samples. Two texels cannot
//	distinguish "the map is fine" from "the map is a wall of near depth", and
//	that distinction is the whole question when a light intermittently
//	contributes nothing: a map filled with geometry close to the light shadows
//	everything the light would otherwise reach, which reads on screen as the
//	light vanishing for a frame rather than as a shadow moving. Recorded at the
//	same call site as the probe, so it captures the map of the light that just
//	rendered it - NOT whatever the last shadowed light of the frame left
//	behind, which is all a composite-time read (the mode-14 visualiser) can
//	ever show. One tick of latency and one 1 MB host copy a second, -dxdebug
//	only.
static VkBuffer s_smap_stat_buf = VK_NULL_HANDLE;
static VmaAllocation s_smap_stat_alloc = VK_NULL_HANDLE;
static void* s_smap_stat_map = nullptr;
static BOOL s_smap_stat_primed = FALSE;
static u32 s_smap_stat_px = 0;
static Fvector s_smap_stat_light_pos = {0.f, 0.f, 0.f};
static u32 s_smap_stat_ordinal = 0, s_smap_stat_drawn = 0;

static void r5_spot_map_stats_shutdown()
{
	if (s_smap_stat_buf)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, s_smap_stat_buf, s_smap_stat_alloc);
		s_smap_stat_buf = VK_NULL_HANDLE;
		s_smap_stat_alloc = VK_NULL_HANDLE;
		s_smap_stat_map = nullptr;
		s_smap_stat_primed = FALSE;
	}
}

static void r5_spot_map_stats(CLight_R5* L, VkImage smap_img, VkImageAspectFlags smap_aspect, u32 smap_px,
                              u32 light_ordinal, u32 casters_drawn)
{
	//	Fixed at the largest bucket (s_smap_bucket_sizes[3] == SMAP_adapt_max
	//	== 1536, defined earlier in this file) rather than sized to whichever
	//	smap_px the FIRST call happened to see. The bucket cache
	//	(ensure_spot_smap_size's own comment) means smap_px now legitimately
	//	varies call to call - the old first- call-sizes-forever buffer, guarded
	//	by `s_smap_stat_px != smap_px -> return`, permanently disabled this
	//	instrument the first time a light's bucket differed from whichever
	//	bucket the first-ever call happened to see. The buffer is always big
	//	enough for any bucket now; only the COPY REGION below varies with the
	//	real smap_px, so no per-call size guard is needed at all.
	if (VK_NULL_HANDLE == smap_img || !smap_px || smap_px > s_smap_bucket_sizes[3])
		return;
	if (!s_smap_stat_buf)
	{
		VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bci.size = VkDeviceSize(s_smap_bucket_sizes[3]) * s_smap_bucket_sizes[3] * 4;
		bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo aci{};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info{};
		if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &s_smap_stat_buf, &s_smap_stat_alloc, &info))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK spot map stats: readback buffer creation failed, instrument disabled");
			s_smap_stat_buf = VK_NULL_HANDLE;
			return;
		}
		s_smap_stat_map = info.pMappedData;
	}

	//	Previous tick's copy, described by s_smap_stat_px - ITS OWN size
	//	(set at the tail of this function below), not this call's smap_px:
	//	the light that queued last tick's copy may have used a different
	//	bucket than the light making THIS call.
	if (s_smap_stat_primed && s_smap_stat_map)
	{
		const float* d = (const float*)s_smap_stat_map;
		const u32 n = s_smap_stat_px * s_smap_stat_px;
		u32 empty = 0, near_q = 0;
		float dmin = 1.f, sum = 0.f;
		for (u32 i = 0; i < n; ++i)
		{
			const float v = d[i];
			sum += v;
			if (v >= 1.f)
				++empty;
			else
			{
				if (v < dmin)
					dmin = v;
				//	Below ~0.98 NDC on this frustum is roughly the nearest fifth
				//	of the light's range - a caster that close, over a large
				//	share of the map, is what blacks the light out.
				if (v < 0.98f)
					++near_q;
			}
		}
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK spot map: light @ (%.2f %.2f %.2f) slot #%u, %u casters drawn | empty %.1f%% | "
		    "near(<0.98) %.1f%% | min %.5f | mean %.5f",
		    s_smap_stat_light_pos.x, s_smap_stat_light_pos.y, s_smap_stat_light_pos.z, s_smap_stat_ordinal,
		    s_smap_stat_drawn, 100.f * float(empty) / float(n), 100.f * float(near_q) / float(n), dmin,
		    sum / float(n));
	}

	VkCommandBuffer cmd = FrameLoopVK.frames[FrameLoopVK.frame_index].cmd;
	if (VK_NULL_HANDLE == cmd)
		return;
	if (RenderScopeVK.IsOpen())
		RenderScopeVK.End(cmd);

	//	Barrier subresourceRange must name every aspect the image has
	//	(VUID-VkImageMemoryBarrier2-image-03320): DEPTH|STENCIL when the map
	//	fell back to a combined format, DEPTH alone for D32_SFLOAT - the caller
	//	passes the real one. Only depth is read back below either way.
	r5_readback_barrier(cmd, smap_img, smap_aspect, TRUE);

	VkBufferImageCopy region{};
	region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
	region.imageExtent = {smap_px, smap_px, 1};
	vkCmdCopyImageToBuffer(cmd, smap_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_smap_stat_buf, 1, &region);

	r5_readback_barrier(cmd, smap_img, smap_aspect, FALSE);

	s_smap_stat_px = smap_px;
	s_smap_stat_light_pos = L->get_position();
	s_smap_stat_ordinal = light_ordinal;
	s_smap_stat_drawn = casters_drawn;
	s_smap_stat_primed = TRUE;
}

static void r5_spot_shadow_probe(CLight_R5* L, const Fmatrix& light_vp, VkImage smap_img,
                                  VkImageAspectFlags smap_aspect, u32 smap_px, u32 slot,
                                  u32 light_ordinal, u32 casters_considered, u32 casters_drawn)
{
	if (VK_NULL_HANDLE == smap_img || !smap_px || slot > 1)
		return;
	if (!s_spot_probe_buf)
	{
		VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
		bci.size = 8; // 2 slots * 4 bytes (R32F texel)
		bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
		bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
		VmaAllocationCreateInfo aci{};
		aci.usage = VMA_MEMORY_USAGE_AUTO;
		aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
		VmaAllocationInfo info{};
		if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &s_spot_probe_buf, &s_spot_probe_alloc, &info))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK spot shadow probe: readback buffer creation failed, instrument disabled");
			s_spot_probe_buf = VK_NULL_HANDLE;
			return;
		}
		s_spot_probe_map = info.pMappedData;
	}

	//	Previous tick's copy first, against THIS tick's freshly computed
	//	suv/zref - the probe point is fixed relative to the light (0.3m along
	//	its axis), so one frame of drift is sub-millimetre unless the light
	//	itself is moving fast.
	if (s_spot_probe_primed[slot] && s_spot_probe_map)
	{
		const float stored = ((const float*)s_spot_probe_map)[slot];
		//	Identity/counts here are the light that QUEUED this copy last
		//	call (saved below when primed was set), not necessarily the L
		//	passed in THIS call - the GPU copy has a tick of latency, so
		//	'stored' is always reporting on the previous invocation's light.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK spot shadow probe[%s]: light @ (%.2f %.2f %.2f), render order #%u this frame, "
		    "casters considered=%u drawn=%u: suv %.4f %.4f zref %.5f stored-depth %.5f -> %s",
		    slot ? "far" : "near", s_spot_probe_light_pos[slot].x, s_spot_probe_light_pos[slot].y,
		    s_spot_probe_light_pos[slot].z, s_spot_probe_light_ordinal[slot],
		    s_spot_probe_casters_considered[slot], s_spot_probe_casters_drawn[slot], s_spot_probe_suv_x[slot],
		    s_spot_probe_suv_y[slot], s_spot_probe_zref[slot], stored,
		    (s_spot_probe_zref[slot] <= stored) ? "LIT (compare passes)" : "OCCLUDED (compare fails)");
	}

	//	CPU twin of spot_shadow()'s own math (g_AccumSpotPS, this file):
	//	Fmatrix::transform(Fvector4&, const Fvector4&) is the row-vector dest =
	//	v*M form CFrustum::CreateFromMatrix already relies on to match what
	//	these same xform matrices produce on the GPU - not re-derived by hand
	//	here for exactly that reason. zref below mirrors R5_SPOT_SHADOW_FN's
	//	zref exactly (ps_r2_ls_depth_scale/_bias, R4's own cvars) - this is the
	//	RAW hard-compare margin at the probed texel, the same number the
	//	shader's single SampleCmpLevelZero tap would test; it does NOT simulate
	//	R4's blocker-search early-out, which can still report the shader's
	//	actual per-pixel result as LIT even when this raw margin alone reads
	//	OCCLUDED.
	const float dist = slot ? _max(L->get_range(), 1.f) * 0.85f : 0.3f;
	Fvector wp;
	wp.mad(L->get_position(), L->get_direction(), dist);
	Fvector4 wp4, clip;
	wp4.set(wp.x, wp.y, wp.z, 1.f);
	light_vp.transform(clip, wp4);
	if (clip.w <= 0.f)
	{
		s_spot_probe_primed[slot] = FALSE;
		return;
	}
	const float scz = clip.z / clip.w;
	s_spot_probe_suv_x[slot] = (clip.x / clip.w) * 0.5f + 0.5f;
	s_spot_probe_suv_y[slot] = (clip.y / clip.w) * -0.5f + 0.5f;
	s_spot_probe_zref[slot] = scz * ps_r2_ls_depth_scale + ps_r2_ls_depth_bias;

	if (s_spot_probe_suv_x[slot] < 0.f || s_spot_probe_suv_x[slot] > 1.f ||
	    s_spot_probe_suv_y[slot] < 0.f || s_spot_probe_suv_y[slot] > 1.f || scz < 0.f || scz > 1.f)
	{
		//	Same fall-through spot_shadow() itself takes - report it rather than
		//	sampling garbage, since it means the probe point (and by
		//	construction, everything near the light) isn't even landing in the
		//	map's own frustum: a build_spot_xform/render_spot_smap mismatch,
		//	not a compare-direction problem.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK spot shadow probe[%s]: light @ (%.2f %.2f %.2f), render order #%u this frame, "
		    "probe point outside light frustum (suv %.4f %.4f sc.z %.4f) - shadow map framing itself is "
		    "suspect, not just the compare",
		    slot ? "far" : "near", L->get_position().x, L->get_position().y, L->get_position().z, light_ordinal,
		    s_spot_probe_suv_x[slot], s_spot_probe_suv_y[slot], scz);
		s_spot_probe_primed[slot] = FALSE;
		return;
	}

	VkCommandBuffer cmd = FrameLoopVK.frames[FrameLoopVK.frame_index].cmd;
	if (VK_NULL_HANDLE == cmd)
	{
		s_spot_probe_primed[slot] = FALSE;
		return;
	}
	if (RenderScopeVK.IsOpen())
		RenderScopeVK.End(cmd);

	//	Barrier subresourceRange must name every aspect the image has
	//	(VUID-VkImageMemoryBarrier2-image-03320) - see r5_spot_map_stats. Only
	//	depth is read back below either way.
	r5_readback_barrier(cmd, smap_img, smap_aspect, TRUE);

	VkBufferImageCopy region{};
	region.bufferOffset = slot * 4;
	region.imageSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
	const u32 px = clampr(u32(s_spot_probe_suv_x[slot] * float(smap_px)), 0u, smap_px - 1);
	const u32 py = clampr(u32(s_spot_probe_suv_y[slot] * float(smap_px)), 0u, smap_px - 1);
	region.imageOffset = {int32_t(px), int32_t(py), 0};
	region.imageExtent = {1, 1, 1};
	vkCmdCopyImageToBuffer(cmd, smap_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s_spot_probe_buf, 1, &region);

	r5_readback_barrier(cmd, smap_img, smap_aspect, FALSE);

	//	Save who this copy belongs to - read back and printed one call from
	//	now, alongside 'stored' (see the primed report above).
	s_spot_probe_light_pos[slot] = L->get_position();
	s_spot_probe_light_ordinal[slot] = light_ordinal;
	s_spot_probe_casters_considered[slot] = casters_considered;
	s_spot_probe_casters_drawn[slot] = casters_drawn;
	s_spot_probe_primed[slot] = TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	The r2_sun_near remainder. R4 anchors -
//	r4_rendertarget_accum_direct.cpp (d_Z, accum_direct's own near-cascade quad
//	depth-clip - that function is R4's now-dead single-map predecessor of
//	accum_direct_cascade(); a search across xrRenderPC_R2/R3/R4/R_sun.cpp confirms
//	zero live callers of accum_direct(SE_...) on any generation) and its exact
//	duplicate inside accum_direct_cascade() - the function R_sun.cpp ACTUALLY
//	dispatches, once per cascade, every frame the sun renders. The zMin/zMax
//	pair (accum_direct_cascade keeps its own copy) is built the same way per
//	phase: SE_SUN_NEAR (cascade 0) gets zMin=0/zMax=ps_r2_sun_near;
//	SE_SUN_MIDDLE/SE_SUN_FAR (cascades 1/2) both get
//	zMin=ps_r2_sun_near/zMax=OLES_SUN_LIMIT_27_01_07 (R_sun.cpp's own "actually
//	sun_far" alias) - each transformed through Device.mFullTransform into
//	clip-space Z exactly like d_Z. TRACED TO ZERO OBSERVABLE EFFECT in the live
//	copy: d_Z is written and never read again - the cuboid vertex fill
//	uses `corners[]` transformed by the cascade's own inverse xform, not d_Z
//	(only the DEAD accum_direct's own quad fill reads it). zMin/zMax feed
//	exactly one consumer each: a commented-out NV depth-bounds-test pair,
//	"TODO: DX10: Check if DX10 has analog for NV DBT" - never uncommented on
//	R2, R3, or R4, verified by grep across all three. So on every renderer
//	generation this port targets parity against, ps_r2_sun_near's read HERE
//	changes nothing about the rendered frame; the cvar's one real, observable
//	effect is the cascade SPLIT via ps_ssfx_shadow_cascades elsewhere
//	(R_sun.cpp init_cacades), unrelated to this arithmetic. Ported as a
//	genuine, discarded computation - not a no-op stub, not a skipped cite - so
//	the numbers a future consumer (an eventual R5 depth-bounds-test path, or
//	anyone re-auditing this exact finding) would read are the SAME ones R4
//	computes. This is R4 PARITY, not a missed feature: "replicate R4's exact
//	observable behaviour including quirks" (this port's own priority) means
//	matching the quirk that the value is computed and unused, not inventing a
//	shading effect R4 does not have. Called once per frame
//	(r5_set_scene_shadow_constants, this frame's sun-shadow constant block)
//	rather than once per cascade: R4's three per-frame calls only ever produce
//	two distinct value pairs (near, and middle==far) - the loop below
//	reproduces both without repeating identical arithmetic three times for a
//	result nothing reads either way.
static void r5_sun_near_zminmax_parity()
{
	extern float OLES_SUN_LIMIT_27_01_07; // R_sun.cpp - "actually sun_far"

	Fvector center_pt;
	//	R4_rendertarget_accum_direct.cpp (accum_direct_cascade's own copy of
	//	//'s identical read).
	center_pt.mad(Device.vCameraPosition, Device.vCameraDirection, ps_r2_sun_near);
	Device.mFullTransform.transform(center_pt);
	const float d_Z = center_pt.z;
	(void)d_Z; // R4's own dead value once cascades replaced the single-map quad - see comment above

	for (u32 cascade = 0; cascade < R5_SMAP_CASCADES; ++cascade)
	{
		float zMin, zMax;
		if (0 == cascade) // SE_SUN_NEAR
		{
			zMin = 0.f;
			zMax = ps_r2_sun_near;
		}
		else // SE_SUN_MIDDLE (cascade 1) / SE_SUN_FAR (cascade 2) - identical range on R4
		{
			zMin = ps_r2_sun_near;
			zMax = OLES_SUN_LIMIT_27_01_07;
		}
		center_pt.mad(Device.vCameraPosition, Device.vCameraDirection, zMin);
		Device.mFullTransform.transform(center_pt);
		zMin = center_pt.z;
		center_pt.mad(Device.vCameraPosition, Device.vCameraDirection, zMax);
		Device.mFullTransform.transform(center_pt);
		zMax = center_pt.z;
		(void)zMin; // R4's own dead value - see this function's own header comment
		(void)zMax;
	}
}

//	The shadow and lighting constants derived from the CAMERA and the SUN
//	rather than from the weather, uploaded for whichever consumer declares
//	them. the SUN rather than from the weather. One caller now
//	(phase_composite): the exposure meter needed the identical block while it
//	reconstructed the frame, and it meters the composite's output instead
//	since.
//	Call it AFTER the caller's own set_Constants: RCache.set_c(LPCSTR,...)
//	resolves the name against the CURRENTLY BOUND table (R_Backend.h) and
//	silently writes nothing - or writes the wrong pass's block - when no table
//	or the previous pass's table is bound.
//	Smap_size and the cascade targets are passed rather than reached for
//	through RImplementation.Target because both call sites are CRenderTarget
//	members holding them already, and a free function keeps the block out of
//	the header.
static void r5_set_scene_shadow_constants(u32 smap_size, ref_rt* smap, BOOL minmax_generated)
{
	//	Part B: R4 dispatches accum_direct_cascade (and its d_Z/zMin/zMax
	//	reads) once per cascade every frame the sun render loop runs,
	//	independent of whether any cascade actually drew - this file's own
	//	sun-shadow constant block is the R5 equivalent call site.
	r5_sun_near_zminmax_parity();
	//	Unconditional: fog rebuilds the view ray from this to get the radial
	//	distance, so it is no longer only the shadow path that needs it.
	RCache.set_c("c_proj", 1.f / Device.mProject._11, 1.f / Device.mProject._22, 0.f, 0.f);
	//	Unconditional: the ambient rotates the G-buffer normal into world space to
	//	sample the sky cubes, so this is needed on every path, not just shadows.
	Fmatrix inv_view;
	inv_view.invert(Device.mView);
	RCache.set_c("m_inv_view", inv_view);
	//	Always send a matrix for every cascade even when it drew nothing.
	//	The shader walks all three unconditionally; skipping a matrix
	//	leaves the previous frame's value live in the buffer, which can
	//	land the pixel in [0,1] UV and select the cascade anyway - then
	//	sample the ClearNextOpen(0.f) depth and produce fully-black shadow,
	//	never falling through. An all-zero matrix produces sp.w == 0, which
	//	fails the sp.w > 0 gate. The mask still controls bias + s_smap.
	Fmatrix zero;
	ZeroMemory(&zero, sizeof(zero));
	const u32 smask = RImplementation.m_smap_active_mask;
	//	m_shadow/1/2 read m_sun_compare_xform, NOT m_sun_xform -
	//	the receiver-side depth remap + tsm-bias (build_sun_xform, r5.cpp) live
	//	only on the compare copy, exactly where R4 keeps them (accum_direct's
	//	own m_shadow, never the raw combine render_scene_smap rasterizes
	//	rt_smap with).
	RCache.set_c("m_shadow",
	    (smap[0] && (smask & (1 << 0)))
	        ? RImplementation.m_sun_compare_xform[0] : zero);
	RCache.set_c("m_shadow1",
	    (smap[1] && (smask & (1 << 1)))
	        ? RImplementation.m_sun_compare_xform[1] : zero);
	RCache.set_c("m_shadow2",
	    (smap[2] && (smask & (1 << 2)))
	        ? RImplementation.m_sun_compare_xform[2] : zero);
	//	R4's far-cascade edge fade reads view_shadow_proj, built by
	//	transform_dir-ing the VIEW-space forward (0,0,1) through the SAME
	//	m_shadow the pixel shader samples with - and R4's m_shadow has its UV
	//	bake (m_TexelAdjust's 0.5/-0.5 diagonal) folded in, so transform_dir
	//	(translation-stripped) still carries that scale. R5's m_shadow2 has NO
	//	such bake - scene_shadow's own suv = sc.xy * float2(0.5, -0.5) + 0.5
	//	does it in the shader - so the same 0.5/-0.5 is applied here
	//	explicitly, on the WORLD-space forward (R5's wp is world-space, not
	//	R4's view-space; m_shadow2 maps world -> light-clip, unlike R4's view
	//	-> light-clip), to land in the linear space scene_shadow's tc_f (built
	//	from suv) lives in. Reads m_sun_compare_xform too for consistency with
	//	the m_shadow2 bound above, though its Z-only remap cannot change the
	//	X/Y this extracts ('s depth_remap scales the Z COLUMN alone).
	float fade_x = 0.f, fade_y = 0.f;
	if (smap[2] && (smask & (1 << 2)))
	{
		Fvector3 view_dir_shadow;
		RImplementation.m_sun_compare_xform[2].transform_dir(view_dir_shadow, Device.vCameraDirection);
		const float vx = view_dir_shadow.x * 0.5f;
		const float vy = view_dir_shadow.y * -0.5f;
		const float len = _sqrt(vx * vx + vy * vy);
		if (len > EPS_S)
		{
			fade_x = vx / len;
			fade_y = vy / len;
		}
	}
	RCache.set_c("c_shadow_fade", fade_x, fade_y, 0.f, 0.f);
	//	Set unconditionally, ahead of the smask early-return just below - this
	//	file's own stale-ring discipline (see the comment on L_sun_color's
	//	disabled path in phase_composite): a skipped set_c leaves the PREVIOUS
	//	pass's value live in the ring, not a neutral 0. minmax_generated is
	//	FALSE whenever rt_smap_minmax does not exist or this frame's mode
	//	resolved off, so scene_shadow()'s cheap_reject gate reads 0.0 and takes
	//	the original 4-tap path in both of those cases.
	RCache.set_c("c_minmax", minmax_generated ? 1.f : 0.f, 0.f, 0.f, 0.f);
	if (!smask)
	{
		RCache.set_c("c_shadow", 0.f, 0.f, 0.f, 0.f);
		return;
	}
	//	.z is the sun shadow jitter radius: R4's own `scale` constant from
	//	r3/shadow.h's sun shadow test, 0.7/SMAP_size - NOT shadow_hw's
	//	unrelated 0.6 KERNEL (a different R4 function, which this renderer
	//	never used). Passed as a constant because the embedded composite never
	//	sees the game's SMAP_size define.
	//	.w is shadow.h's SMAP_size/4.0 jitter-texture tiling factor, same
	//	reason - see the shadow lookup's own jitter coordinate.
	const float smap_texel = smap_size ? (0.7f / float(smap_size)) : 0.f;
	const float smap_jitter_tile = smap_size ? (float(smap_size) / 4.f) : 0.f;
	RCache.set_c("c_shadow", 1.f, 0.0015f, smap_texel, smap_jitter_tile);
	//	Per-cascade depth bias, re-derived from R4's rather than anchored on a
	//	guess. The previous anchor (k = 0.0015 * far2 / radius2, giving
	//	0.000333/0.000600/0.001500) was roughly TWICE R4's, which is what
	//	detached contact shadows from their casters - peter-panning under trees
	//	and fence posts, worst in the near cascade.
	//	R4 (R_sun.cpp init_cacades): cascade.bias = size * -2.5e-6, with size =
	//	ps_ssfx_shadow_cascades (20/40/160 by default) - and THAT value is what
	//	accum_direct_cascade receives directly, already in the cascade's own
	//	normalised ortho-depth units (R4 never divides it by anything else).
	//	`sf[c]` (m_smap_far) now IS R4's own `dist + size` exactly, dist being
	//	the light's fixed 500 m pull-back (GetSunPosition) - before D2, R5
	//	shared one pull-back across all three cascades (far = 180/200/320 m at
	//	defaults) instead of R4's per-cascade `dist + size` (520/540/660 m), so
	//	this expression's `(500+size)/sf[c]` term was a real ~2.9x/2.7x/2.1x
	//	correction factor, not an identity. It now cancels to ~1 (dist is
	//	within float precision of the literal 500 below), so `bias(c)`
	//	converges on R4's own `size * 2.5e-6` bit-for-bit - kept as this
	//	expression rather than collapsed to that literal so moving
	//	-ssfx_shadow_cascades or GetSunPosition's pull-back constant still
	//	moves both renderers together, exactly like before D2.
	const float* sf = RImplementation.m_smap_far;
	const float* sr = RImplementation.m_smap_radius;
	auto bias = [&](u32 c) -> float
	{
		const float size = 2.f * sr[c];               // R4's `size`, R5 stores the radius
		return size * 2.5e-6f * (500.f + size) / _max(sf[c], 1.f);
	};
	//	.w is shadow.h's k = 0.5/SMAP_size half-texel offset the jitter taps add
	//	on top of the base coordinate - see the shadow lookup's own tap offsets.
	const float smap_half_texel = smap_size ? (0.5f / float(smap_size)) : 0.f;
	RCache.set_c("c_shadow_bias", bias(0), bias(1), bias(2), smap_half_texel);
}

void CRenderTarget::phase_luminance()
{
	//	R__vkdebug_gbuffer gates this the way it gates phase_bloom: with the
	//	visualiser on, the composite writes raw buffer values into the high
	//	target, and metering those would walk the exposure somewhere arbitrary
	//	and hand it back on the frame the visualiser is switched off.
	if (m_lum_failed || !Valid() || r__vkdebug_gbuffer)
		return;
	if (!m_lum_ready)
	{
		m_lum_ready = luminance_init();
		if (!m_lum_ready)
		{
			m_lum_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK exposure: metering setup failed, using fixed middlegray");
			return;
		}
	}

	//	R4's weight, verbatim from r4_rendertarget_phase_luminance.cpp. A blend
	//	WEIGHT, not an adapted luminance: it carries the frame time, so the
	//	curve is frame-rate independent but the value itself tracks dt. The
	//	record below therefore names it adapt_w and prints dt and the rate cvar
	//	beside it - see R4's twin for the full argument.
	m_lum_adapt = 0.9f * m_lum_adapt + 0.1f * Device.fTimeDelta * ps_r2_tonemap_adaptation;

	//	And R4's amount lerp: with tonemapping off this becomes (1, 0, 1), which
	//	makes the shader's scale exactly 1 and the whole feature a no-op.
	const float amount = ps_r2_ls_flags.test(R2FLAG_TONEMAP) ? ps_r2_tonemap_amount : 0.f;
	Fvector3 none, full, result;
	none.set(1.f, 0.f, 1.f);
	full.set(ps_r2_tonemap_middlegray, 1.f, ps_r2_tonemap_low_lum);
	result.lerp(none, full, amount);

	//	Gated and throttled exactly like the DX block; reads the entry the sky
	//	and the composite were exposed by this frame. The parity flips at the
	//	end of THIS function now, so [m_lum_cur ^ 1] is the completed one here.
	if (RenderDebug::Enabled() && rt_LUM_pool[m_lum_cur ^ 1])
	{
		static u32 next_log = 0;
		if (r5_throttled(next_log, 1000))
		{
			//	Captured here and printed one tick later next to the scale it
			//	belongs to, never re-read at print time - see r5_exposure_readback.
			const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
			R5ExposureSample sample;
			sample.adapt_w = m_lum_adapt;
			sample.dt = Device.fTimeDelta;
			sample.adapt_rate = ps_r2_tonemap_adaptation;
			sample.mg = result.x;
			sample.lowlum = result.z;
			sample.amount = amount;
			sample.fog_near = E.fog_near;
			sample.fog_far = E.fog_far;
			sample.fog_color = E.fog_color;
			r5_exposure_readback(
			    (VkImage)rt_LUM_pool[m_lum_cur ^ 1]->pTexture->surface_get_raw(), sample);
		}
	}

	if (!g_lum_build.vs || !g_lum_mid.vs || !g_lum_final.vs || !g_bloom_geom_ready)
		return;

	//	R4 uses eps = 0 here, not EPS - phase_luminance.cpp sets `float eps =
	//	0;` with the EPS_S version commented out right above it.
	const float eps = 0.f;
	u32 Offset = 0;

	//	Stage 1, R4 case 0: the 256x256 chain head down to 64x64. Mounted
	//	bloom_luminance_1.ps over mounted stub_notransform_build.vs over R4's
	//	v_build quad. Runs AFTER phase_composite (r5.cpp, immediately ahead of
	//	phase_bloom), which is where R4 runs it too -
	//	r4_rendertarget_phase_bloom.cpp calls phase_luminance right after
	//	building the chain head off the same image.
	//	The ring is r4_rendertarget_phase_luminance.cpp verbatim. Note R4's own
	//	comments on those two names: `one` is TWO source texels and `half` is
	//	ONE, so the four taps sit at (1,1), (3,1), (1,3), (3,3) source texels
	//	from the footprint corner - each one bilinear fetch straddling a 2x2
	//	quadrant of the 4x4 footprint, which is what makes the three-stage
	//	chain cover every source texel exactly once.
	//	set_Geometry BEFORE set_VS: a mounted VS has a non-empty input
	//	signature, and VK_PipelineManager::Build pairs it with whatever
	//	declaration the bound geometry carries - see r5_corpus_vs's header.
	{
		const float sw = float(BLOOM_size_X), sh = float(BLOOM_size_Y);
		const Fvector2 one = {2.f / sw, 2.f / sh};
		const Fvector2 half = {1.f / sw, 1.f / sh};
		const Fvector2 a0 = {half.x, half.y};
		const Fvector2 a1 = {half.x + one.x, half.y};
		const Fvector2 a2 = {half.x, half.y + one.y};
		const Fvector2 a3 = {half.x + one.x, half.y + one.y};
		//	R4's quad size is its `ts`, the DESTINATION extent (64).
		r5_fill_build_quad(64.f, 64.f, eps, a0, a1, a2, a3, Offset);

		r5_set_single_RT(rt_LUM_64->pRT, nullptr);
		RCache.set_States(g_lum_build.state);
		RCache.set_Geometry(g_bloom_build_geom);
		RCache.set_VS(g_lum_build.vs);
		RCache.set_PS((ID3DPixelShader*)g_lum_build.ps, "r5_lum_build");
		RCache.set_Constants(&g_lum_build.table);
		RCache.set_Textures(g_lum_build.tex[m_lum_cur]);
		r5_bloom_stream_res(64.f, 64.f);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}

	//	Stage 2, R4 case 1: 64x64 down to 8x8. Mounted bloom_luminance_2.ps
	//	over mounted stub_notransform_filter.vs over R4's v_filter quad, kernel
	//	source 64.
	{
		Fvector4 ring[8];
		r5_lum_filter_ring(64.f, ring);
		r5_fill_filter_quad(8.f, 8.f, eps, ring, false, Offset);

		r5_set_single_RT(rt_LUM_8->pRT, nullptr);
		RCache.set_States(g_lum_mid.state);
		RCache.set_Geometry(g_bloom_filter_geom);
		RCache.set_VS(g_lum_mid.vs);
		RCache.set_PS((ID3DPixelShader*)g_lum_mid.ps, "r5_lum_mid");
		RCache.set_Constants(&g_lum_mid.table);
		RCache.set_Textures(g_lum_mid.tex[m_lum_cur]);
		r5_bloom_stream_res(8.f, 8.f);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}

	//	Stage 3, R4 case 2: the 8x8 down to the single scale, smoothed against
	//	last frame. Kernel source 8, quad size 1 - R4's own one-pixel quad,
	//	reproduced as a one-pixel quad rather than reasoned about. MiddleGray
	//	keeps R4's packing (middlegray, enable, low_lum, adapt) and its quirks
	//	now live in the MOUNTED body rather than in a comment here: the divisor
	//	is unfloored and the trailing clamp's result is discarded
	//	(bloom_luminance_3.ps - `clamp(rvalue,...)` with no assignment), so the
	//	value ships unclamped exactly as DX has for twenty years.
	{
		Fvector4 ring[8];
		r5_lum_filter_ring(8.f, ring);
		r5_fill_filter_quad(1.f, 1.f, eps, ring, false, Offset);

		r5_set_single_RT(rt_LUM_pool[m_lum_cur]->pRT, nullptr);
		RCache.set_States(g_lum_final.state);
		RCache.set_Geometry(g_bloom_filter_geom);
		RCache.set_VS(g_lum_final.vs);
		RCache.set_PS((ID3DPixelShader*)g_lum_final.ps, "r5_lum_final");
		RCache.set_Constants(&g_lum_final.table);
		RCache.set_Textures(g_lum_final.tex[m_lum_cur]);
		r5_bloom_stream_res(1.f, 1.f);
		RCache.set_c("MiddleGray", result.x, result.y, result.z, m_lum_adapt);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}

	//	The pool ping-pong flips HERE, not at the end of phase_composite where it
	//	used to: this pass is now the last consumer of the parity, and it must
	//	write the entry the NEXT frame's phase_frame_begin and phase_composite will
	//	read (both take [m_lum_cur ^ 1]). Flipping in the composite - which now
	//	runs before this - would have left every frame reading a scale two frames
	//	old and half the writes never read at all.
	m_lum_cur ^= 1;
}

//////////////////////////////////////////////////////////////////////////

//////////////////////////////////////////////////////////////////////////
//	Stands up the mounted R4 accumulation pipelines, including reflected/GI.
//	Called lazily on the first frame that asks for accumulation; idempotent.
BOOL CRenderTarget::accum_init()
{
	if (m_accum_ready)
		return TRUE;

	if (!rt_Accumulator)
		return FALSE;

	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	The mounted light-volume vertex shader draws real hulls, so without
	//	these buffers there is nothing to draw at all: a hard requirement, not
	//	a degrade.
	if (!r5_light_volume_geom_ensure())
		return FALSE;

	//	The four elements R4 selects between, and the mounted logical name each
	//	one resolves to. R4 keys the choice on light type and whether that
	//	light is shadowing this frame; the draw sites below must reproduce that
	//	choice exactly, because these are four independent compiles and no two
	//	of them agree on a slot layout.
	//
	//	Every shadowing spot here is R4's FULLSIZE case by construction: R4
	//	takes it whenever a light's shadow tile IS the whole map, and this
	//	renderer gives each light a full dedicated target used serially rather
	//	than a tile in an atlas. The sub-rect lightmap transform that the
	//	NORMAL element exists to apply therefore has nothing to correct, and
	//	the fullsize element's cookie projection is already the right matrix.
	//
	//	The translucent element is deliberately not compiled: R4 selects it on
	//	a per-light flag produced by its forward-shadow capture, and this
	//	renderer's light type carries no such distinction.
	if (!r5_accum_pass_compile(g_accum_pt_unshadowed, "accum_omni_unshadowed_nomsaa",
	                           "r5_accum_point_unshadowed"))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_pt_shadowed, "accum_omni_normal_nomsaa",
	                           "r5_accum_point_shadowed", true))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_pt_transluent, "accum_omni_transluent_nomsaa",
	                           "r5_accum_point_transluent", true))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_sp_unshadowed, "accum_spot_unshadowed_nomsaa",
	                           "r5_accum_spot_unshadowed"))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_sp_shadowed, "accum_spot_fullsize_nomsaa",
	                           "r5_accum_spot_shadowed", true))
		return FALSE;
	if (!r5_accum_pass_compile(g_accum_sp_normal, "accum_spot_normal_nomsaa",
	                           "r5_accum_spot_normal", true))
		return FALSE;

		// Compile the mounted reflected element as an independent VS/PS reflection pair.
	if (!r5_accum_pass_compile(g_accum_reflected, "accum_indirect_nomsaa", "r5_accum_reflected"))
		return FALSE;

	//	R4's stencil volume mask and its marker reset, the two elements that
	//	confine every local light below. Required: without them a light shades
	//	whatever its hull rasterises.
	if (!r5_accum_mask_init())
		return FALSE;

	//	One recipe, but a SEPARATE state object per pass: sampler slots come out
	//	of each element's own reflection and two elements do not agree on them.
	//
	//	Back-face culling is required, not cosmetic. Rasterising the BACK faces
	//	of a light hull keeps the draw alive when the camera sits inside the
	//	volume and the front faces would be clipped away by the near plane;
	//	culling nothing would rasterise both hull sheets and shade every
	//	covered pixel twice.
	//
	//	Depth TEST off and depth never written, exactly R4's accumulation
	//	elements (blender_light_point / blender_light_spot record ztest FALSE,
	//	zwrite FALSE). What confines the light is not the hull's rasterisation
	//	but the STENCIL marker r5_accum_mask_volume wrote over the receivers
	//	lying between the hull's two surfaces; the draw site programs the EQUAL
	//	test against that marker AFTER this state is bound, which is why the
	//	recorded state leaves the stencil test off - a draw that never gates
	//	falls back to hull coverage rather than to an uninitialised stencil
	//	program.
	//
	//	Additive on RGB *and* alpha. The mounted bodies return alpha 0, so
	//	summing alpha adds zeros; it is set explicitly because this API's
	//	default is ONE/ZERO, which would make the accumulator's alpha mean
	//	"last light drawn" instead of a sum. `dest` exists for the one element
	//	whose destination factor depends on the accumulator's own format.
	//
	//	Each sampler is programmed only when THIS element's reflection carries
	//	it: a declaration no reachable path samples is dropped by the compiler,
	//	so a comparison sampler is legitimately absent from an unshadowed
	//	element and a cookie sampler from a point one.
	auto build_state = [](R5AccumPass& pass, D3DBLEND dest = D3DBLEND_ONE) -> BOOL
	{
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_CW);
		code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
		code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
		code.set_RS(D3DRS_DESTBLEND, dest);
		code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
		code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);

		struct SampSpec { LPCSTR name; u32 filter; u32 mip; u32 addr; };
		static const SampSpec bank[] = {
			{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_linear", D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
			{"smp_base", D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
			//	R4's recorded semantics for this name: point min/mag and NO
			//	mip filter, wrapped because the table tiles across the screen.
			//	The noise is a sample table, not an image - filtering it
			//	blends unrelated offset pairs into one tap.
			{"smp_jitter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_WRAP},
		};
		for (const SampSpec& s : bank)
		{
			const R_constant* c = pass.table.get(s.name);
			if (!c)
				continue;
			const u32 slot = u32(c->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, s.filter);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.filter);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
			code.set_SAMP(slot, D3DSAMP_ADDRESSW, s.addr);
		}
		//	Smp_material is deliberately NOT in the bank above: that loop
		//	programs all three address modes from one field, and this sampler's
		//	W must wrap while its U and V clamp.
		r5_prog_smp_material(pass.table, code);
		//	Shadow.h's SamplerComparisonState - the same four-call recipe
		//	composite_init programs for the sun cascades.
		if (const R_constant* c = pass.table.get("smp_smap"))
		{
			const u32 slot = u32(c->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
		}
		pass.state = vkState::Create(code);
		if (!pass.state)
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: state creation failed for %s", pass.dbg);
		return nullptr != pass.state;
	};

	//	The G-buffer pair every element samples through gbuffer_load_data,
	//	plus the per-element optional slots. bind_req fails the init when a
	//	name the element provably samples is missing - that means the compiled
	//	body is not the one this code was written against. bind_opt records
	//	the slot only when present.
	auto bind_req = [](R5AccumPass& pass, LPCSTR name, ref_rt& rt) -> BOOL
	{
		R_constant* C = pass.table.get(name);
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: '%s' missing from %s reflection", name, pass.dbg);
			return FALSE;
		}
		for (STextureList* list : pass.tex)
			list->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
		return TRUE;
	};
	auto bind_opt = [](R5AccumPass& pass, LPCSTR name, const ref_texture& tex, u32& out_slot)
	{
		R_constant* C = pass.table.get(name);
		if (!C)
			return;
		out_slot = u32(C->samp.index);
		for (STextureList* list : pass.tex)
			list->push_back(std::make_pair(out_slot, tex));
	};

	//	rt_ssfx_sss_tmp only exists when o.ssfx_sss; the placeholder's content
	//	is irrelevant because sss_id stays -1 for every light whenever the
	//	producer never ran, and Vulkan only requires SOME valid binding for a
	//	statically-referenced slot.
	const ref_texture& sss_tex = rt_ssfx_sss_tmp ? rt_ssfx_sss_tmp->pTexture : rt_Position->pTexture;
	u32 sink = R5_ACCUM_NO_SLOT;
	//	The material LUT is a volume created on reflection demand: a closure
	//	whose lighting model does not sample the table declares no slot and
	//	must not pay for it. Asked once, ahead of the per-element binds, so
	//	every element that does declare it gets the same image. NOT a gate:
	//	the helper logs its own failure and every bind below is guarded on
	//	g_material_lut, so a LUT that cannot be created costs the material
	//	response - the slot falls to the black stand-in - and never costs
	//	every local light in the level. Same decision sun_accum_init makes
	//	for the same resource.
	if (g_accum_pt_unshadowed.table.get("s_material") ||
	    g_accum_pt_shadowed.table.get("s_material") ||
	    g_accum_pt_transluent.table.get("s_material") ||
	    g_accum_sp_unshadowed.table.get("s_material") ||
	    g_accum_sp_shadowed.table.get("s_material") ||
	    g_accum_sp_normal.table.get("s_material") ||
	    g_accum_reflected.table.get("s_material"))
		r5_material_lut_ensure();
	//	R4's noise table, which jitter(C) binds into every shadowed point and
	//	spot element. Built before the binds below so a closure declaring a
	//	jitter slot has real content for it; a failure costs jitter quality,
	//	not the light, so the result is not a gate.
	r5_ssao_jitter_ensure();
	for (R5AccumPass* p : {&g_accum_pt_unshadowed, &g_accum_pt_shadowed, &g_accum_pt_transluent,
	                       &g_accum_sp_unshadowed, &g_accum_sp_shadowed, &g_accum_sp_normal})
	{
		R5AccumPass& pass = *p;
		pass.tex[0] = xr_new<STextureList>();
		pass.tex[1] = xr_new<STextureList>();
		//	Safe to read rt_Color here: phase_accumulate renders into
		//	rt_Accumulator, so the G-buffer is a plain shader resource for the
		//	whole pass.
		if (!bind_req(pass, "s_position", rt_Position) || !bind_req(pass, "s_diffuse", rt_Color))
			return FALSE;
		if (!build_state(pass))
			return FALSE;
		//	s_lmap - the projected spot cookie (USE_LMAP). Placeholder now,
		//	repointed per light by phase_accumulate. Absent from the point
		//	elements, which carry no USE_LMAP.
		bind_opt(pass, "s_lmap", rt_Position->pTexture, pass.slot_lmap);
		//	s_ssfx_sss - SSFX_SSS's per-light mask atlas, R4's own
		//	r2_RT_ssfx_sss_tmp under the same name (blender_light_point.cpp /
		//	blender_light_spot.cpp).
		bind_opt(pass, "s_ssfx_sss", sss_tex, sink);
		//	s_material - R4 registers its material LUT on every accumulation
		//	element. Bound only when this element's own closure reflects the
		//	name; the LUT itself was created on that same demand above.
		if (g_material_lut)
			bind_opt(pass, "s_material", g_material_lut, sink);
		//	The whole numbered table plus the mipped slot, exactly R4's
		//	jitter(C) registration list. Which of them a body samples depends
		//	on the include closure the VFS resolved, so each is bound only
		//	when this element reflects it - and only when the table itself
		//	exists, because an empty reference would bind the black stand-in
		//	under a name the shader believes carries real offsets.
		for (u32 j = 0; j < TEX_jitter_count; ++j)
		{
			if (!g_ssao_jitter[j])
				continue;
			string32 jname;
			xr_sprintf(jname, sizeof(jname), "jitter%u", j);
			bind_opt(pass, jname, g_ssao_jitter[j], sink);
		}
		if (g_ssao_jitter_mipped)
			bind_opt(pass, "jitterMipped", g_ssao_jitter_mipped, sink);
	}

	//	s_smap - shadow.h's depth map, one target per light on R5 (no atlas).
	//	Spot reads rt_spot_smap; a point light's per-face draw reads
	//	rt_point_smap[face], so face 0 goes in as the placeholder and
	//	phase_accumulate repoints it per face. Absent from the unshadowed
	//	elements by construction, so only the shadowed pair is queried, and a
	//	miss there degrades that light type to unshadowed rather than failing
	//	the frame.
	if (rt_spot_smap)
	{
		bind_opt(g_accum_sp_shadowed, "s_smap", rt_spot_smap->pTexture,
		         g_accum_sp_shadowed.slot_smap);
		bind_opt(g_accum_sp_normal, "s_smap", rt_spot_smap->pTexture,
		         g_accum_sp_normal.slot_smap);
		m_spot_smap_ok = (R5_ACCUM_NO_SLOT != g_accum_sp_shadowed.slot_smap) &&
		                 (R5_ACCUM_NO_SLOT != g_accum_sp_normal.slot_smap);
		if (!m_spot_smap_ok)
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: 's_smap' missing from the shadowed spot reflection, spot lights stay unshadowed");
	}
	else
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK accum: spot shadow target unavailable, spot lights stay unshadowed");

	if (rt_point_smap[0])
	{
		bind_opt(g_accum_pt_shadowed, "s_smap", rt_point_smap[0]->pTexture,
		         g_accum_pt_shadowed.slot_smap);
		bind_opt(g_accum_pt_transluent, "s_smap", rt_point_smap[0]->pTexture,
		         g_accum_pt_transluent.slot_smap);
		m_point_smap_ok = (R5_ACCUM_NO_SLOT != g_accum_pt_shadowed.slot_smap) &&
		                  (R5_ACCUM_NO_SLOT != g_accum_pt_transluent.slot_smap);
		if (!m_point_smap_ok)
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK accum: 's_smap' missing from the shadowed point reflection, point lights stay unshadowed");
	}
	else
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK accum: point shadow target unavailable, point lights stay unshadowed");

	//	Bind every reflected R4 alias; placeholders keep unavailable aliases
	//	valid without selecting or emulating a shader body.
	g_accum_reflected.tex[0] = xr_new<STextureList>();
	g_accum_reflected.tex[1] = xr_new<STextureList>();
	if (!bind_req(g_accum_reflected, "s_position", rt_Position) ||
	    !bind_req(g_accum_reflected, "s_diffuse", rt_Color) ||
	    !build_state(g_accum_reflected, RImplementation.o.fp16_blend ? D3DBLEND_ONE : D3DBLEND_ZERO))
		return FALSE;
	u32 refl_unused_slot = R5_ACCUM_NO_SLOT;
	if (g_material_lut)
		bind_opt(g_accum_reflected, "s_material", g_material_lut, refl_unused_slot);
	bind_opt(g_accum_reflected, "s_accumulator", r5_white_texture(), refl_unused_slot);

	m_accum_ready = TRUE;
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK accum: ready, mounted point+spot over R4 light volumes%s%s",
	    m_spot_smap_ok ? ", spot shadows" : "", m_point_smap_ok ? ", point shadows" : "");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	MOUNTED DIRECT SUN ACCUMULATION.
//
//	R4's cascade sun as R4 runs it: one mounted vertex body over a per-cascade
//	frustum hull, one mounted pixel body per cascade class, and a stencil mask
//	that admits the geometry pixels the sun may light.
//
//	The cascade partition is STENCIL, not shader. The mask writes a marker on
//	admitted pixels; each cascade tests for that marker and the finer cascades
//	retire it on pass, so no pixel is lit twice and every pixel is lit by the
//	finest cascade covering it. Cascade order is therefore load bearing. The
//	mounted element carries NO blend: the sun REPLACES the accumulator, which
//	is why it must be the frame's first writer into it.
struct R5SunPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	vkState* state = nullptr;
	R_constant_table table;
	//	One list per cascade this pass serves: a texture list is rebound only
	//	when its POINTER changes, so two cascades drawn back to back through
	//	one module must present pointer-distinct lists, or the second keeps the
	//	first cascade's shadow image.
	STextureList* tex[R5_SMAP_CASCADES] = {};
	LPCSTR dbg = nullptr;
};
//	Serves the two finest cascades - R4 shares one element between them.
static R5SunPass g_sun_near;
//	Finest cascade only, and optional: an install whose corpus has no min/max
//	body takes the plain one every frame, a coarser shadow test rather than a
//	missing one.
static R5SunPass g_sun_near_minmax;
//	The coarsest cascade: its own body, and the only one sampling its shadow
//	map through a white border so everything outside that map reads lit.
static R5SunPass g_sun_far;
//	The stencil mask. Without it every cascade's test rejects every pixel and
//	the sun contributes nothing.
static R5SunPass g_sun_mask;

//	The cascade hull: POSITION-only float4, the mounted vertex entry's own
//	signature. Vertices are per-cascade through the shared dynamic stream; the
//	index content is invariant, so it lives in an IMMUTABLE buffer, because the
//	dynamic index stream hands back slice-relative offsets that cannot be
//	addressed from index zero.
static ref_geom g_sun_hull_geom;
static ID3DIndexBuffer* g_sun_hull_ib = nullptr;
//	The mask quad, over the shared dynamic stream and the shared quad indices.
static ref_geom g_sun_mask_geom;

//	R4's first light marker. The sun is the frame's first light, so this is the
//	value the mask writes and every cascade tests against.
enum { R5_SUN_MARKER = 5 };

//	R4's frustum-box corners and face table. The last four triangles are
//	degenerate by construction and rasterise nothing; they are kept so the
//	drawn primitive count matches.
static const Fvector3 g_sun_hull_corners[8] = {
	{-1.f, -1.f, 0.7f}, {-1.f, -1.f, 1.f}, {-1.f, 1.f, 1.f}, {-1.f, 1.f, 0.7f},
	{1.f, 1.f, 1.f}, {1.f, 1.f, 0.7f}, {1.f, -1.f, 1.f}, {1.f, -1.f, 0.7f},
};
static const u16 g_sun_hull_faces[16][3] = {
	{3, 2, 1}, {3, 1, 0}, {7, 6, 5}, {5, 6, 4},
	{3, 5, 2}, {4, 2, 5}, {1, 6, 7}, {7, 0, 1},
	{5, 3, 0}, {7, 5, 0}, {1, 4, 6}, {2, 4, 1},
	{0, 0, 0}, {0, 0, 0}, {0, 0, 0}, {0, 0, 0},
};

//	R4's cascade extent, read live from the shared cvar so a retuned cascade
//	size reaches the bias below on the next frame.
static float r5_sun_cascade_size(u32 cascade)
{
	return (0 == cascade) ? ps_ssfx_shadow_cascades.x
	     : (1 == cascade) ? ps_ssfx_shadow_cascades.y
	                      : ps_ssfx_shadow_cascades.z;
}

//	The matrix a mounted sun body samples its cascade with: view space, through
//	world, into that cascade's shadow UV and compare depth. The UV half-scale
//	and half-offset belong to THIS matrix because the mounted lookup divides by
//	w and samples directly - so the partial compare transform the scene shadow
//	term uses is not interchangeable here, and would apply the depth scale and
//	bias a second time.
//
//	The coarsest cascade's receiver nudge is prepended, so it moves the compare
//	point before the projection runs rather than moving the projection.
static void r5_sun_shadow_xform(u32 cascade, const Fmatrix& inv_view,
                                const Fvector& sun_dir_view, Fmatrix& out)
{
	const float range = (0 == cascade) ? ps_r2_sun_depth_near_scale
	                                   : ps_r2_sun_depth_far_scale;
	const float bias = r5_sun_cascade_size(cascade) * -0.0000025f;
	const Fmatrix adjust = {
		0.5f, 0.f, 0.f, 0.f,
		0.f, -0.5f, 0.f, 0.f,
		0.f, 0.f, range, 0.f,
		0.5f, 0.5f, bias, 1.f
	};
	Fmatrix project;
	project.mul(adjust, RImplementation.m_sun_xform[cascade]);
	out.mul(project, inv_view);
	if (R5_SMAP_CASCADES - 1 == cascade)
	{
		Fvector offset;
		offset.mul(sun_dir_view, ps_r2_sun_tsm_bias);
		Fmatrix translate;
		translate.translate(offset);
		out.mulB_44(translate);
	}
}

//	Stands up one mounted sun variant. `required` is FALSE for the min/max
//	twin. `border_smap` selects the coarsest cascade's lit-outside-the-map
//	border rule; every finer cascade clamps, because a finer cascade's edge is
//	covered by the next one out.
static BOOL r5_sun_variant(R5SunPass& pass, LPCSTR ps_name, LPCSTR dbg,
                           BOOL border_smap, BOOL required)
{
	pass.dbg = dbg;
	pass.vs = r5_corpus_vs("accum_sun", dbg, pass.table, pass.vs);
	if (!pass.vs)
		return !required;
	pass.ps = r5_pp_corpus_compile(ps_name, pass.table, dbg);
	if (VK_NULL_HANDLE == pass.ps)
		return !required;

	//	Depth tested with no write, stencil driving the cascade partition, and
	//	NO blending. Cull, depth function and every stencil field are
	//	overridden per draw, so only the enables and the blend decision are
	//	recorded here.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, TRUE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, TRUE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_CCW);
	if (!r5_pp_prog_samplers(pass.table, code, "smp_nofilter"))
		return !required;
	r5_prog_smp_material(pass.table, code);
	if (const R_constant* c = pass.table.get("smp_jitter"))
		r5_set_sampler(code, u32(c->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	The depth comparison sampler is required: a sun body with no compare
	//	has nothing to test its shadow map against.
	const R_constant* smp_smap = pass.table.get("smp_smap");
	if (!smp_smap)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK sun accum: 'smp_smap' missing from %s reflection", dbg);
		return !required;
	}
	{
		const u32 slot = u32(smp_smap->samp.index);
		const u32 addr = border_smap ? D3DTADDRESS_BORDER : D3DTADDRESS_CLAMP;
		code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSW, addr);
		if (border_smap)
			code.set_SAMP(slot, D3DSAMP_BORDERCOLOR, 0xFFFFFFFFu);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
	}
	pass.state = vkState::Create(code);
	return nullptr != pass.state;
}

//	This pass's per-cascade resource lists. `first`/`count` name the cascades
//	this pass serves; each gets its own list so a rebind cannot be elided
//	between two cascades drawn through one module.
static BOOL r5_sun_bind(R5SunPass& pass, u32 first, u32 count, ref_rt* smap,
                        ref_rt& smap_minmax, ref_rt& position, ref_rt& albedo,
                        ref_rt& sss)
{
	auto req = [&pass](STextureList* list, LPCSTR name, const ref_texture& tex) -> BOOL
	{
		R_constant* C = pass.table.get(name);
		if (!C)
			return TRUE;
		if (!tex)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK sun accum: '%s' declared by %s but its source is unavailable", name, pass.dbg);
			return FALSE;
		}
		list->push_back(std::make_pair(u32(C->samp.index), tex));
		return TRUE;
	};
	auto opt = [&pass](STextureList* list, LPCSTR name, const ref_texture& tex)
	{
		R_constant* C = pass.table.get(name);
		if (!C || !tex)
			return;
		list->push_back(std::make_pair(u32(C->samp.index), tex));
	};
	for (u32 c = first; c < first + count; ++c)
	{
		xr_delete(pass.tex[c]);
		pass.tex[c] = xr_new<STextureList>();
		STextureList* list = pass.tex[c];
		//	Safe to read the G-buffer here: this pass renders into the
		//	accumulator, so those targets are plain shader resources.
		if (!req(list, "s_position", position->pTexture) ||
		    !req(list, "s_diffuse", albedo->pTexture) ||
		    !req(list, "s_smap", smap[c] ? smap[c]->pTexture : ref_texture()))
			return FALSE;
		//	Declared by some closures and not others. The material table is
		//	created on reflection demand only.
		if (pass.table.get("s_material") && r5_material_lut_ensure())
			opt(list, "s_material", g_material_lut);
		opt(list, "s_lmap", g_sunmask);
		if (sss)
			opt(list, "s_ssfx_sss", sss->pTexture);
		if (smap_minmax)
			opt(list, "s_smap_minmax", smap_minmax->pTexture);
		//	Slot 0 is the sun's own noise table; the rest are the shared set.
		opt(list, "jitter0", g_sun_jitter);
		for (u32 j = 1; j < TEX_jitter_count; ++j)
		{
			string32 nm;
			xr_sprintf(nm, sizeof(nm), "jitter%u", j);
			opt(list, nm, g_ssao_jitter[j]);
		}
		opt(list, "jitterMipped", g_ssao_jitter_mipped);
		//	The target this pass WRITES. A closure that samples it would be
		//	reading its own colour attachment, so the reflected slot gets a
		//	neutral stand-in and the frame keeps drawing.
		if (pass.table.get("s_accumulator"))
			opt(list, "s_accumulator", r5_white_texture());
	}
	return TRUE;
}

BOOL CRenderTarget::sun_accum_init()
{
	if (m_sun_accum_ready)
		return TRUE;
	if (!rt_Accumulator || !rt_Depth || !rt_smap[R5_SMAP_CASCADES - 1] ||
	    !rt_Position || !rt_Color)
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	r5_sun_jitter_ensure();
	r5_ssao_jitter_ensure();
	if (!g_sunmask)
		g_sunmask.create(r2_sunmask);

	if (!g_sun_hull_geom)
	{
		static D3DVERTEXELEMENT9 layout[] = {
			{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
			D3DDECL_END(),
		};
		if (FAILED(dx10BufferUtils::CreateIndexBuffer(&g_sun_hull_ib, &g_sun_hull_faces,
		                                              u32(sizeof(g_sun_hull_faces)))))
			return FALSE;
		g_sun_hull_geom.create(layout, RCache.Vertex.Buffer(), g_sun_hull_ib);
		if (!g_sun_hull_geom)
			return FALSE;
	}
	if (!g_sun_mask_geom)
	{
		g_sun_mask_geom.create(FVF::F_TL, RCache.Vertex.Buffer(), RCache.QuadIB);
		if (!g_sun_mask_geom)
			return FALSE;
	}

	if (!r5_sun_variant(g_sun_near, "accum_sun_near_nomsaa_nominmax",
	                    "r5_accum_sun_near", FALSE, TRUE) ||
	    !r5_sun_variant(g_sun_far, "accum_sun_far_nomsaa",
	                    "r5_accum_sun_far", TRUE, TRUE))
		return FALSE;
	//	Best effort, and silent when the corpus has no such body.
	r5_sun_variant(g_sun_near_minmax, "accum_sun_near_nomsaa_minmax",
	               "r5_accum_sun_near_minmax", FALSE, FALSE);

	//	The mask element: its own mounted pair, no depth test, colour writes
	//	off, stencil write only.
	g_sun_mask.dbg = "r5_accum_sun_mask";
	g_sun_mask.vs = r5_corpus_vs("stub_notransform_t", g_sun_mask.dbg,
	                             g_sun_mask.table, g_sun_mask.vs);
	if (!g_sun_mask.vs)
		return FALSE;
	g_sun_mask.ps = r5_pp_corpus_compile("accum_sun_mask_nomsaa", g_sun_mask.table,
	                                     g_sun_mask.dbg);
	if (VK_NULL_HANDLE == g_sun_mask.ps)
		return FALSE;
	{
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, TRUE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		//	Stencil only: the mask decides which pixels the cascades may light
		//	and contributes no colour of its own.
		code.set_RS(D3DRS_COLORWRITEENABLE, 0);
		if (!r5_pp_prog_samplers(g_sun_mask.table, code, "smp_nofilter"))
			return FALSE;
		g_sun_mask.state = vkState::Create(code);
		if (!g_sun_mask.state)
			return FALSE;
	}
	xr_delete(g_sun_mask.tex[0]);
	g_sun_mask.tex[0] = xr_new<STextureList>();
	{
		auto mask_bind = [](LPCSTR name, const ref_texture& tex) -> BOOL
		{
			R_constant* C = g_sun_mask.table.get(name);
			if (!C)
				return TRUE;
			if (!tex)
			{
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK sun accum: mask declares '%s' but its source is unavailable", name);
				return FALSE;
			}
			g_sun_mask.tex[0]->push_back(std::make_pair(u32(C->samp.index), tex));
			return TRUE;
		};
		if (!mask_bind("s_position", rt_Position->pTexture) ||
		    !mask_bind("s_diffuse", rt_Color->pTexture))
			return FALSE;
	}

	//	The two finest cascades share one module, so one list each.
	if (!r5_sun_bind(g_sun_near, 0, 2, rt_smap, rt_smap_minmax,
	                 rt_Position, rt_Color, rt_ssfx_sss) ||
	    !r5_sun_bind(g_sun_far, R5_SMAP_CASCADES - 1, 1, rt_smap, rt_smap_minmax,
	                 rt_Position, rt_Color, rt_ssfx_sss))
		return FALSE;
	if (VK_NULL_HANDLE != g_sun_near_minmax.ps &&
	    !r5_sun_bind(g_sun_near_minmax, 0, 1, rt_smap, rt_smap_minmax,
	                 rt_Position, rt_Color, rt_ssfx_sss))
		return FALSE;

	m_sun_accum_ready = TRUE;
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK sun accum: ready (minmax variant %s)",
	    (VK_NULL_HANDLE != g_sun_near_minmax.ps) ? "present" : "absent");
	return TRUE;
}

//	R4's stencil mask for the sun: marks the geometry pixels the mounted body
//	does not clip, so each cascade's test admits only marked pixels and the
//	partition below can retire them one cascade at a time. Once per frame,
//	before the finest cascade.
void CRenderTarget::sun_accum_mask(const Fvector& sun_dir_view, const Fvector& sun_color)
{
	const float w = float(Device.dwWidth), h = float(Device.dwHeight);
	const u32 C = color_rgba(255, 255, 255, 255);
	const float p0x = 0.5f / w, p0y = 0.5f / h;
	const float p1x = (w + 0.5f) / w, p1y = (h + 0.5f) / h;

	//	R4's quad in SCREEN PIXELS: the mounted stub maps them to clip space
	//	itself through screen_res.
	u32 offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_sun_mask_geom.stride(), offset);
	pv->set(EPS, h + EPS, EPS_S, 1.f, C, p0x, p1y); pv++;
	pv->set(EPS, EPS, EPS_S, 1.f, C, p0x, p0y); pv++;
	pv->set(w + EPS, h + EPS, EPS_S, 1.f, C, p1x, p1y); pv++;
	pv->set(w + EPS, EPS, EPS_S, 1.f, C, p1x, p0y); pv++;
	RCache.Vertex.Unlock(4, g_sun_mask_geom.stride());

	r5_set_pass(g_sun_mask.state, g_sun_mask.ps, g_sun_mask.dbg,
	            &g_sun_mask.table, g_sun_mask.tex[0]);
	RCache.set_c(m_const_names.screen_res, w, h, 1.f / w, 1.f / h);
	//	The mask's own light term: the sun direction scaled by the negative
	//	root of its perceived intensity, so the body's own clip threshold
	//	rejects back-facing and unlit pixels together.
	const float intensity = 0.3f * sun_color.x + 0.48f * sun_color.y + 0.22f * sun_color.z;
	Fvector dir = sun_dir_view;
	dir.normalize_safe();
	dir.mul(-_sqrt(_max(intensity, 0.f) + EPS));
	RCache.set_c(m_const_names.Ldynamic_dir, dir.x, dir.y, dir.z, 0.f);

	RCache.set_CullMode(CULL_NONE);
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, R5_SUN_MARKER, 0x01, 0xff,
	                   D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE, D3DSTENCILOP_KEEP);
	RCache.set_Geometry(g_sun_mask_geom);
	RCache.set_VS(g_sun_mask.vs);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
}

//	One cascade of the mounted sun. The hull is that cascade's own clip-space
//	frustum box, except on the coarsest cascade, which draws the PREVIOUS
//	cascade's box and shades what lies beyond it - that is how the coarsest
//	cascade reaches everything the finer ones do not cover.
void CRenderTarget::sun_accum_cascade(u32 cascade, const Fmatrix& inv_view,
                                      const Fvector& sun_dir_view, const Fvector& sun_color,
                                      const Fmatrix& clouds_xform)
{
	const BOOL coarsest = (R5_SMAP_CASCADES - 1 == cascade);
	R5SunPass& pass = (0 == cascade && m_smap_minmax_generated &&
	                   VK_NULL_HANDLE != g_sun_near_minmax.ps)
	                      ? g_sun_near_minmax
	                      : (coarsest ? g_sun_far : g_sun_near);
	if (VK_NULL_HANDLE == pass.ps || !pass.tex[cascade])
		return;

	//	The hull in world space: the box of the cascade whose footprint bounds
	//	this draw, pulled back through that cascade's own transform.
	const u32 hull_from = coarsest ? (cascade - 1) : cascade;
	Fmatrix hull_inv;
	hull_inv.invert(RImplementation.m_sun_xform[hull_from]);
	u32 offset = 0;
	Fvector4* pv = (Fvector4*)RCache.Vertex.Lock(8, g_sun_hull_geom.stride(), offset);
	for (const Fvector3& corner : g_sun_hull_corners)
	{
		Fvector wp;
		hull_inv.transform(wp, Fvector().set(corner.x, corner.y, corner.z));
		pv->set(wp.x, wp.y, wp.z, 1.f);
		pv++;
	}
	RCache.Vertex.Unlock(8, g_sun_hull_geom.stride());

	r5_set_pass(pass.state, pass.ps, pass.dbg, &pass.table, pass.tex[cascade]);
	r5_accum_set_corpus_constants();
	r5_set_accum_recon_constants(inv_view);

	//	The hull is already in world space, so the frame's own transform
	//	carries it to clip space - and the screen texgen has to come off that
	//	same product, or the body samples the G-buffer somewhere other than the
	//	pixel it is shading.
	RCache.set_c(m_const_names.m_WVP, Device.mFullTransform);
	Fmatrix texgen, texgen_j;
	r5_accum_texgen(Device.mFullTransform, texgen, texgen_j);
	RCache.set_c(m_const_names.m_texgen, texgen);
	RCache.set_c(m_const_names.m_texgen_J, texgen_j);

	//	The sun as a light: the VIEW-space direction the light TRAVELS, which is
	//	what the mounted light model takes, and the perceived intensity in the
	//	alpha channel that the closure derives its roughness terms from.
	RCache.set_c(m_const_names.Ldynamic_dir, sun_dir_view.x, sun_dir_view.y, sun_dir_view.z, 0.f);
	RCache.set_c(m_const_names.Ldynamic_color, sun_color.x, sun_color.y, sun_color.z,
	             u_diffuse2s(sun_color.x, sun_color.y, sun_color.z));
	Fmatrix m_shadow;
	r5_sun_shadow_xform(cascade, inv_view, sun_dir_view, m_shadow);
	RCache.set_c(m_const_names.m_shadow, m_shadow);
	RCache.set_c("m_sunmask", clouds_xform);
	if (coarsest)
	{
		//	The in-map direction the coarsest cascade fades towards, so its
		//	edge fade only softens the boundary it actually owns.
		Fvector view_dir;
		view_dir.set(0.f, 0.f, 1.f);
		m_shadow.transform_dir(view_dir);
		Fvector4 proj;
		proj.set(view_dir.x, view_dir.y, 0.f, 0.f);
		proj.normalize();
		RCache.set_c("view_shadow_proj", proj);
	}

	//	The finer cascades depth-clip so their hull shades only what lies
	//	inside their slab; the coarsest is bounded by stencil alone unless
	//	depth culling is on, where it shades only what lies beyond the previous
	//	cascade's box.
	if (!coarsest)
		RCache.set_ZFunc(D3DCMP_GREATEREQUAL);
	else if (!ps_r2_ls_flags_ext.is(R2FLAGEXT_SUN_ZCULLING))
		RCache.set_ZFunc(D3DCMP_ALWAYS);
	else
		RCache.set_ZFunc(D3DCMP_LESS);

	//	A finer cascade retires the marker of every pixel it lights; the
	//	coarsest one runs last and writes nothing.
	const u32 write_mask = coarsest ? 0x00u : 0xFEu;
	const u32 on_pass = coarsest ? D3DSTENCILOP_KEEP : D3DSTENCILOP_ZERO;
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, R5_SUN_MARKER, 0xff, write_mask,
	                   D3DSTENCILOP_KEEP, on_pass, D3DSTENCILOP_KEEP);
	RCache.set_CullMode(CULL_CCW);
	RCache.set_ColorWriteEnable();
	RCache.set_Geometry(g_sun_hull_geom);
	RCache.set_VS(pass.vs);
	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 8, 0, 16);
}

//	The whole sun contribution, inside the accumulator scope its caller opened
//	and cleared. Runs before any local light, because the mounted element
//	carries no blend and REPLACES what it finds.
void CRenderTarget::sun_accum()
{
	if (!RImplementation.m_bSUN || !rt_Accumulator || !rt_Depth)
		return;
	if (!m_sun_accum_ready)
	{
		if (m_sun_accum_failed)
			return;
		m_sun_accum_ready = sun_accum_init();
		if (!m_sun_accum_ready)
		{
			m_sun_accum_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK sun accum: setup failed, direct sun lighting disabled");
			return;
		}
	}
	//	The filtered arm this renderer has no target for: reported once, so a
	//	frame never silently claims the unfiltered picture is that arm's.
	if (RImplementation.o.sunfilter)
	{
		static bool reported = false;
		if (!reported)
		{
			reported = true;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK sun accum: filtered sun arm unavailable, running the unfiltered elements");
		}
	}
	if (!g_pGamePersistent || !g_pGamePersistent->Environment().CurrentEnv)
		return;

	const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
	Fvector sun_dir_view;
	//	The ADAPTED direction: the same vector build_sun_xform produced this
	//	frame's cascades from. A static sun biases the environment direction
	//	toward straight down before the shadow maps are rendered, so evaluating
	//	the lighting term against the raw direction would test every receiver
	//	against a shadow map built for a different sun.
	Device.mView.transform_dir(sun_dir_view, RImplementation.GetSunDirection());
	sun_dir_view.normalize_safe();
	Fvector sun_color;
	sun_color.set(E.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
	              E.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
	              E.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z);
	Fmatrix inv_view;
	inv_view.invert(Device.mView);

	sun_accum_mask(sun_dir_view, sun_color);
	for (u32 c = 0; c < R5_SMAP_CASCADES; ++c)
		sun_accum_cascade(c, inv_view, sun_dir_view, sun_color, r5_sun_clouds_xform(true));
}

//	Retires all four mounted sun elements plus the hull and mask geometry.
//	Vertex handles are borrowed from the pool its own shutdown drains first, so
//	only the dangling pointers are cleared here.
static void r5_sun_accum_shutdown()
{
	for (R5SunPass* p : {&g_sun_near, &g_sun_near_minmax, &g_sun_far, &g_sun_mask})
	{
		R5SunPass& pass = *p;
		r5_destroy_module(pass.ps);
		pass.table.clear();
		for (STextureList*& list : pass.tex)
			xr_delete(list);
		r5_release_state(pass.state);
		pass.vs = nullptr;
	}
	g_sun_hull_geom.destroy();
	_RELEASE(g_sun_hull_ib);
	g_sun_mask_geom.destroy();
}





//////////////////////////////////////////////////////////////////////////
//	Reflected GI is generated lazily for admitted point and spot lights.
//	Each qualifying bounce sample is rendered through the mounted reflected volume pass.
void CLight_R5::gi_generate(u32 slot) const
{
	VERIFY(slot < INDIRECT_SLOTS);
	xr_vector<Indirect>& out = m_indirect[slot];
	out.clear();
	//	xrRender_console.cpp's own registration - r2_gi/r2_gi_photons/
	//	r2_gi_clip/r2_gi_refl are ALREADY live console commands (CMD3/CMD4
	//	calls, xrRender_console.cpp), just never consumed by any R5 code
	//	before this port - ps_r2_ls_flags.test(R2FLAG_GI)/ps_r2_GI_photons/
	//	ps_r2_GI_clip/ps_r2_GI_refl below are that same control surface,
	//	made live, not new cvars.
	const int photons = ps_r2_ls_flags.test(R2FLAG_GI) ? ps_r2_GI_photons : 0;
	if (photons <= 0 || !g_pGameLevel)
		return;

	//	Thread_local, same idiom as r5_sectors.cpp's sector_detect_xrc for the
	//	identical reason (a reusable per-call-site CDB query scratch object,
	//	not shared renderer state).
	thread_local xrXRC gi_xrc;
	gi_xrc.ray_options(CDB::OPT_CULL | CDB::OPT_ONLYNEAREST);

	CRandom random;
	random.seed(0x12071980);

	CDB::MODEL* model = g_pGameLevel->ObjectSpace.GetStaticModel();
	CDB::TRI* tris = g_pGameLevel->ObjectSpace.GetStaticTris();
	Fvector* verts = g_pGameLevel->ObjectSpace.GetStaticVerts();

	//	R4's three arms, all three of them, selected by which set this is.
	//	A face slot is R4's OMNIPART arm verbatim: that face's axis as the cone
	//	axis and the PI_DIV_2 an omnipart child carries. Its cone term is
	//	numerically inert - float PI_DIV_2 lands just above pi/2, so tanf is
	//	-2.29e7 and randF(tanf) swamps the unit axis, leaving a uniform
	//	full-sphere direction - so the six sets come out equal to within
	//	0.02 deg. Reproduced arm-for-arm anyway: it consumes a third randF per
	//	sample and negates the sample, which the POINT arm does not, so
	//	substituting the POINT arm here would give a genuinely different photon
	//	set, not a re-derived one.
	for (int it = 0; it < photons * 8; ++it)
	{
		Fvector dir;
		if (INDIRECT_WHOLE != slot)
			dir.random_dir(r5_lv_face_axis[slot], PI_DIV_2, random);
		else if (SPOT == m_type)
			dir.random_dir(stored_direction, stored_cone, random);
		else
			dir.random_dir(random);
		dir.normalize();

		gi_xrc.ray_query(model, stored_position, dir, stored_range);
		if (!gi_xrc.r_count())
			continue;

		CDB::RESULT* R = gi_xrc.r_begin();
		CDB::TRI& T = tris[R->id];
		Fvector Tv[3] = {verts[T.verts[0]], verts[T.verts[1]], verts[T.verts[2]]};
		Fvector TN;
		TN.mknormal(Tv[0], Tv[1], Tv[2]);
		Fvector neg_dir;
		neg_dir.invert(dir);
		const float dot = TN.dotproduct(neg_dir);

		Indirect LI;
		LI.P.mad(stored_position, dir, R->range);
		LI.D.reflect(dir, TN);
		LI.E = dot * (1.f - R->range / stored_range);
		if (LI.E < ps_r2_GI_clip)
			continue;

		out.push_back(LI);
	}

	std::sort(out.begin(), out.end(),
	          [](const Indirect& a, const Indirect& b) { return a.E > b.E; });
	if (int(out.size()) > photons)
		out.erase(out.begin() + photons, out.end());

	if (!out.empty())
	{
		float total_E = 0.f;
		for (const Indirect& li : out)
			total_E += li.E;
		const float scale_E = ps_r2_GI_refl / total_E;
		for (Indirect& li : out)
			li.E *= scale_E;
	}
}

const xr_vector<CLight_R5::Indirect>& CLight_R5::gi_resolve_indirect(u32 slot) const
{
	VERIFY(slot < INDIRECT_SLOTS);
	const int photons = ps_r2_ls_flags.test(R2FLAG_GI) ? ps_r2_GI_photons : 0;
	//	A live r2_gi_photons edit invalidates every slot at once, the way R4's
	//	own regeneration is per-light rather than per-set.
	if (m_indirect_photon_budget != photons)
	{
		m_indirect_photon_budget = photons;
		m_indirect_built = 0;
	}
	const u32 bit = 1u << slot;
	if (0 == (m_indirect_built & bit))
	{
		gi_generate(slot);
		m_indirect_built |= bit;
	}
	return m_indirect[slot];
}

//	CRenderTarget::accum_reflected(light*)
//	(r4_rendertarget_accum_reflected.cpp), the draw for ONE already-generated
//	sample. posWS/dirWS/ color/range are LIGEN's own fields at the point R4
//	calls Target-> accum_reflected(&LIGEN) - this file's own r5_render_indirect
//	below computes them the identical way render_indirect does, one call site
//	up. Defined later in this file (the point/spot accumulate loop's own
//	helper); forward-declared here because r5_accum_reflected reuses it.
static BOOL r5_light_scissor(const Fvector& cVS, float radius, u32 W, u32 H, Irect& out);
static void r5_accum_reflected(const Fmatrix& inv_view, u32 width, u32 height, const Fvector& posWS,
                                const Fvector& dirWS, const Fvector& color, float range, u32& n_gi_reflected)
{
	if (VK_NULL_HANDLE == g_accum_reflected.ps)
		return;

	Fvector posVS, dirVS;
	Device.mView.transform_tiny(posVS, posWS);
	Device.mView.transform_dir(dirVS, dirWS);
	dirVS.normalize();
	if (posVS.z + range < 0.f)
		return;

	Irect rect{};
	const BOOL have_rect = r__vk_light_scissor && r5_light_scissor(posVS, range, width, height, rect);
	if (have_rect)
	{
		if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1)
			return;
		RCache.set_Scissor(&rect, "r5_light_scissor(reflected)");
	}
	else
		RCache.set_Scissor(nullptr, "r5_light_scissor(reflected,none)");

	// Near-plane intersection selects the R4 volume face winding.
	Fvector4 plane;
	plane.set(-(Device.mFullTransform._14 + Device.mFullTransform._13),
	          -(Device.mFullTransform._24 + Device.mFullTransform._23),
	          -(Device.mFullTransform._34 + Device.mFullTransform._33),
	          -(Device.mFullTransform._44 + Device.mFullTransform._43));
	plane.mul(-1.f / _sqrt(_sqr(plane.x) + _sqr(plane.y) + _sqr(plane.z)));
	const BOOL near_intersect =
	    (plane.x * posWS.x + plane.y * posWS.y + plane.z * posWS.z + plane.w - range) <= 0.f;

	R5LightConstNames& N = RImplementation.Target->m_const_names;
	r5_set_pass(g_accum_reflected.state, g_accum_reflected.ps, g_accum_reflected.dbg,
	            &g_accum_reflected.table, g_accum_reflected.tex[0]);
	r5_set_accum_recon_constants(inv_view);
	r5_accum_set_corpus_constants();
	RCache.set_c(N.Ldynamic_pos, posVS.x, posVS.y, posVS.z, 1.f / (range * range));
	RCache.set_c(N.Ldynamic_color, color.x, color.y, color.z, u_diffuse2s(color.x, color.y, color.z));
	RCache.set_c(N.direction, dirVS.x, dirVS.y, dirVS.z, 0.f);

	//	A full sphere is invariant under the basis rotation, so no roll
	//	reference is passed and the fallback branch is taken on purpose.
	const Fvector axis = {0.f, 0.f, 1.f};
	const Fvector no_roll = {0.f, 0.f, 0.f};
	Fmatrix volume;
	r5_light_volume_xform(posWS, axis, no_roll, range, 0.f, R5_LV_SPHERE, volume);
	r5_accum_set_volume_xform(volume);
	RCache.set_CullMode(near_intersect ? CULL_CW : CULL_CCW);
	//	R4's gate for this pass, and the reason it is not the containment
	//	helper's: admit every pixel the base pass marked as a surface (bit 0
	//	set, so stencil >= 1) and reject sky, which stays 0. The comparison
	//	must be LESSEQUAL against 0x01, not EQUAL against a marker - a receiver
	//	may already hold an earlier light's marker and still owes this indirect
	//	sample its term. Write mask 0x00: the pass reads the stencil and never
	//	writes it, and there is no marker increment here. Left programmed on
	//	exit because R4 leaves it too; the next pass's set_States reseeds the
	//	whole stencil program from its own state block.
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
	r5_accum_draw_volume(g_accum_reflected, R5_LV_SPHERE);
	++n_gi_reflected;
}

//	CRender::render_indirect(light*), the per-sample consumer. R4 calls it once
//	per light it ACCUMULATES, and a shadowed point light accumulates as six
//	OMNIPART children, so it runs once per admitted face with that face's own
//	set - see the caller.
static void r5_render_indirect(CLight_R5* L, u32 slot, const Fmatrix& inv_view, u32 width,
                                u32 height, u32& n_gi_reflected)
{
	if (!ps_r2_ls_flags.test(R2FLAG_GI))
		return;

	const xr_vector<CLight_R5::Indirect>& samples = L->gi_resolve_indirect(slot);
	if (samples.empty())
		return;

	const Fcolor& Lclr = L->get_color();
	const float LE = Lclr.intensity();
	for (const CLight_R5::Indirect& LI : samples)
	{
		const float LIE = LE * LI.E;
		if (LIE < ps_r2_GI_clip)
			continue;

		Fvector T;
		T.set(Lclr.r, Lclr.g, Lclr.b).mul(LI.E);

		//	R4's own linear-falloff-derived pseudo-range (lights_render.cpp's own
		//	comment: "approximate energy by linear falloff
		//	Emax/(1+x) = Emin"): Emax/(1+x) = Emin => x = (Emax-Emin)/Emin.
		const float Emax = LIE;
		const float Emin = 1.f / 255.f;
		const float x = (Emax - Emin) / Emin;
		if (x < 0.1f)
			continue;

		r5_accum_reflected(inv_view, width, height, LI.P, LI.D, T, x, n_gi_reflected);
	}
}

//////////////////////////////////////////////////////////////////////////
//	Tonemap-and-add: R4's phase_combine_volumetric, drawing the MOUNTED
//	r3\combine_volumetric.ps - the second half of the two-stage pipeline the
//	volumetric cone pass documents above. It reads the raw HDR sum every
//	volumetric spot light wrote into rt_vol_spot this frame (phase_accumulate's
//	per-light loop), applies common_functions.h's tonemap ONCE against the sum
//	(not once per light - see that pass's contract for why that matters), and
//	the ONE/ONE blend combine_volumetric.s asks for adds the result into
//	rt_scene (R4's rt_Generic_0, SV_Target0/`low`) and rt_bloom_src
//	(rt_Generic_1, SV_Target1/`high`). The mounted body is MRT-ONLY: its `_out`
//	declares both targets unconditionally and the corpus has no define that
//	collapses it, so the deleted embedded twin's R5_NO_BLOOM single-target
//	shape has no mounted equivalent and is gone with it. The !m_bloom_ok arm
//	therefore binds one attachment and the body's SV_Target1 lands nowhere -
//	discarded, exactly as D3D discards R4's own second output when fewer RTVs
//	are bound. That arm is only reachable when the bloom TARGET SET failed to
//	allocate (Create's m_bloom_ok), a frame already degraded to the direct-
//	swapchain composite. BOTH HALVES ARE MOUNTED. r3\combine_volumetric.s pairs
//	combine_1.vs with combine_volumetric.ps, and this pass compiles exactly
//	that pair through r5_corpus_vs / r5_pp_corpus_compile into one table.
//	Nothing engine-owned computes an interpolant here: the earlier synthetic
//	vertex-id adapter (g_CombineVolVS, with its register(t100) tonemap pin) is
//	deleted, and with it the last place this pass diverged from R4. THE TONEMAP
//	SCALE IS A VERTEX-STAGE TEXTURE READ, R4's own. combine_1.vs does
//	s_tonemap.Load(int3(0,0,0)).x and hands it to the pixel stage as tc0.w,
//	which combine_volumetric.ps reads. s_tonemap therefore binds at its NATIVE
//	reflected local t0 - no register pin - which is only correct because the
//	per-stage resource windows separate it from the pixel stage's own t0
//	(s_vollight): binding = base(class) + 128 * stage_ordinal + local, so this
//	VS t0 is 640 and that PS t0 is 512. Before those windows both reflected to
//	Vulkan binding 0, the layout deduped them into one, and the two push-
//	descriptor writes fought with last-one-wins (GetLayoutEntry's own comment,
//	vkPipeline.cpp) - i.e. either the cones read the exposure texel as their
//	HDR sum or the exposure read the HDR image. That is what the earlier
//	register(t100) pin was dodging, and it is why this pass could not use the
//	mounted.vs until the windows landed. The deleted embedded twin's c_vol_ctl
//	(x = "metering live", y = a middlegray fallback scale) is gone with it. R4
//	has no such fallback: $user$tonemap IS rt_LUM_pool, and an unmetered frame
//	reads the 127/255 value phase_frame_begin primes it with.
static VkShaderModule g_vol_spot_combine_ps = VK_NULL_HANDLE;
//	The MOUNTED r3\combine_1.vs, one handle into the r5_corpus_vs/
//	r5_adapter_vs pool (that pool's rule: the vertex reflection has to land
//	in THIS pass's table, so no module is shared with another pass).
static SVS* g_vol_spot_combine_vs = nullptr;
static vkState* g_vol_spot_combine_state = nullptr;
static R_constant_table g_vol_spot_combine_table;
//	Two lists, one per exposure-pool parity, the same shape the composite uses:
//	only s_tonemap differs between them, and here it is a VERTEX-stage
//	texture (its reflected index carries R5_RST_VERTEX, which is what
//	set_Textures routes on).
static STextureList* g_vol_spot_combine_tex[2] = {nullptr, nullptr};
//	The mounted combine_volumetric.ps's own optional reads - s_position for
//	its sky-discard depth tap and noise_tex for its dither - neither of
//	which the vertex/pixel pair above declares as required. Loaded/bound
//	bind-if-present, this file's established idiom (see g_final_noise_1's
//	own corpus_tex loop): an absent slot leaves the read on R5's 1x1
//	transparent-black stand-in and costs only that term, never the pass.
static ref_texture g_vol_spot_combine_noise;

//	The tonemap-and-add pass over the volumetric accumulator owns its own
//	readiness, deliberately not either producer's: the accumulator is shared
//	by the light cones and the sun march, and whichever of them is available
//	on a given install must be composited. Tying this to one producer's latch
//	silently discards the other's output.
static BOOL g_vol_combine_ready = FALSE;
static BOOL g_vol_combine_failed = FALSE;

//	Sets up the volumetric spot cone pass - see the volumetric cone contract above for
//	why it exists and what it does. Called lazily from phase_accumulate,
//	AFTER accum_init has already succeeded (the call site only reaches this
//	once m_accum_ready is TRUE), so rt_Accumulator/rt_Position/rt_spot_smap
//	are already known good; this only has its own shader/state/target to
//	stand up. Unlike accum_init, a failure here is NOT fatal to the frame -
//	surface lighting keeps working, only the cones are missing - so the
//	call site treats FALSE as "leave volumetric off", not as a reason to
//	abandon accumulation.
//	Retires the cone accumulate pass AND the shared combine pass - their
//	modules, state, texture lists and slice geometry - plus the combine's
//	latches. Every device object here must go before the device does.
static void r5_vol_spot_shutdown()
{
	for (VkShaderModule& m : g_vol_spot_ps_bucket)
		r5_destroy_module(m);
	g_vol_spot_table.clear();
	xr_delete(g_vol_spot_tex[0]);
	xr_delete(g_vol_spot_tex[1]);
	r5_release_state(g_vol_spot_state);
	//	Handle into the shared vertex-module pool, which its own shutdown
	//	drains first; only the dangling pointer is left to clear here.
	g_vol_spot_vs = nullptr;
	r5_vol_slice_geom_destroy();

	r5_destroy_module(g_vol_spot_combine_ps);
	g_vol_spot_combine_table.clear();
	for (STextureList*& list : g_vol_spot_combine_tex)
		xr_delete(list);
	g_vol_spot_combine_noise = 0;
	r5_release_state(g_vol_spot_combine_state);
	//	Handle into the pool r5_adapter_vs_shutdown drains - Destroy calls
	//	r5_composite_shutdown BEFORE this, so the SVS is already
	//	gone and only the dangling pointer is left to clear.
	g_vol_spot_combine_vs = nullptr;
	//	Latches, not resources: cleared here so a device rebuild stands the
	//	combine back up instead of inheriting the old device's verdict.
	g_vol_combine_ready = FALSE;
	g_vol_combine_failed = FALSE;
}

//	Retires the accum_volumetric_lv pass: modules, state, lists, table. Also the
//	failure path of vol_lv_init, so a half-built pass never lingers.
static void r5_vol_lv_shutdown()
{
	for (VkShaderModule& m : g_vol_lv_ps_bucket)
		r5_destroy_module(m);
	g_vol_lv_table.clear();
	xr_delete(g_vol_lv_tex[0]);
	xr_delete(g_vol_lv_tex[1]);
	r5_release_state(g_vol_lv_state);
	//	Handle into the shared vertex-module pool - see r5_vol_spot_shutdown.
	g_vol_lv_vs = nullptr;
	g_vol_lv_tex_cur = 0;
	g_vol_lv_smap_slot = 0;
}

//	`position` is passed in rather than read off rt_Position directly: this is a
//	file-static helper, not a CRenderTarget member, so the owning target has to
//	arrive as an argument like `scene`/`vol`/`lum` already do.
static BOOL r5_vol_combine_init(ref_rt& scene, ref_rt& vol, ref_rt (&lum)[2], ref_rt& position)
{
	if (g_vol_combine_ready)
		return TRUE;
	//	A hard failure latches so the compile is not retried every frame; a
	//	merely absent target does not, because Create may yet supply it.
	if (g_vol_combine_failed)
		return FALSE;
	if (!scene || !vol)
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	auto build = [&scene, &vol, &lum, &position]() -> BOOL
	{
		//	The MOUNTED pair combine_volumetric.s names, both reflected into one
		//	table - the vertex stage's s_tonemap and the pixel stage's s_vollight
		//	have to share it, and parse_vk merges the two stages' views of a name.
		//	`reuse` handed back so a re-init recycles this pass's pool slot rather
		//	than spending a second one (r5_corpus_vs's own header).
		g_vol_spot_combine_vs = r5_corpus_vs("combine_1", "r5_combine_vol_spot_vs",
		                                     g_vol_spot_combine_table, g_vol_spot_combine_vs);
		if (!g_vol_spot_combine_vs)
			return FALSE;
		g_vol_spot_combine_ps = r5_pp_corpus_compile("combine_volumetric", g_vol_spot_combine_table,
		                                             "r5_combine_vol_spot");
		if (VK_NULL_HANDLE == g_vol_spot_combine_ps)
			return FALSE;
		//	The shared screen-space quad, ensured here rather than in Create
		//	for the same reason g_final_geom is: it is only meaningful once the
		//	mounted VS that consumes it compiled.
		if (!r5_screen_geom_ensure())
			return FALSE;
		SimulatorStates combine_code;
		combine_code.set_RS(D3DRS_ZENABLE, FALSE);
		combine_code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		combine_code.set_RS(D3DRS_STENCILENABLE, FALSE);
		combine_code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		combine_code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
		//	Combine_volumetric.s again: `blend (true,blend.one,blend.one)`.
		combine_code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
		combine_code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
		combine_code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_ZERO);
		combine_code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
		//	Combine_volumetric.s's `dx10sampler("smp_nofilter")`, bind-if-
		//	present rather than required: the STOCK mounted body addresses
		//	s_vollight through.Load(int3(...)) alone, so DXC reflects no
		//	sampler out of it at all and r5_pp_prog_samplers' "no bank sampler
		//	is a hard error" rule does not apply. A corpus body that DOES
		//	sample gets the CLAMP/POINT recipe common_samplers.h names for that
		//	slot.
		if (const R_constant* smp = g_vol_spot_combine_table.get("smp_nofilter"))
			r5_set_sampler(combine_code, u32(smp->samp.index), D3DTEXF_POINT);
		g_vol_spot_combine_state = vkState::Create(combine_code);
		if (!g_vol_spot_combine_state)
			return FALSE;
		//	Two lists, one per exposure-pool parity - volumetric_sun_init's own
		//	shape, restated a second time in this file for the same reason.
		for (u32 parity = 0; parity < 2; ++parity)
		{
			auto cbind = [&parity](LPCSTR name, ref_rt& rt) -> BOOL
			{
				R_constant* C = g_vol_spot_combine_table.get(name);
				if (!C)
				{
					VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK vol combine: '%s' missing from reflection", name);
					return FALSE;
				}
				if (!g_vol_spot_combine_tex[parity])
					g_vol_spot_combine_tex[parity] = xr_new<STextureList>();
				g_vol_spot_combine_tex[parity]->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
				return TRUE;
			};
			//	s_vollight, not the deleted twin's s_vol_spot: that is the name
			//	combine_volumetric.ps declares and combine_volumetric.s points at
			//	$user$generic2, which IS the accumulator (r2_RT_generic2).
			if (!cbind("s_vollight", vol))
				return FALSE;
			//	VERTEX-stage bind at combine_1.vs's own native local t0 - the
			//	reflected index carries R5_RST_VERTEX, which is what routes it to
			//	textures_vs[] and what keeps it clear of s_vollight's pixel-stage
			//	t0 under the per-stage binding windows. The one source of the
			//	tonemap scale, and still bind-if-present: a missing pool leaves
			//	the slot on the engine's stand-in and costs the exposure, not the
			//	frame.
			if (lum[parity] && !cbind("s_tonemap", lum[parity]))
				return FALSE;
			//	s_position, bind-if-present: combine_volumetric.ps's own
			//	optional `s_position.Sample(...).z` sky-discard read. Missing
			//	it left the slot on the transparent-black stand-in, whose z
			//	always reads 0 - `_depth < 0.001` then evaluates true for
			//	EVERY pixel and the discard multiplier is always 1.0, so a
			//	sky pixel that should drop out of the volumetric contribution
			//	never does. Fixing the depth read does not change the
			//	SURFACE colour any G-buffer visual carries into the combine -
			//	only the volumetric-fog additive term - so this is orthogonal
			//	to the tree G-buffer question, not a candidate fix for it.
			auto bind_if = [&parity](LPCSTR name, ref_rt& rt)
			{
				R_constant* C = g_vol_spot_combine_table.get(name);
				if (!C || !rt)
					return;
				if (!g_vol_spot_combine_tex[parity])
					g_vol_spot_combine_tex[parity] = xr_new<STextureList>();
				g_vol_spot_combine_tex[parity]->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
			};
			bind_if("s_position", position);
			//	noise_tex, the SAME corpus asset the final combine loads under
			//	s_noise_1 (g_final_noise_1's own comment) - dithers the
			//	tonemapped result. Loaded once, cached, and bound only if the
			//	compiled body actually declares the name; the file check below
			//	decides WHICH texture lands there, never WHETHER the slot gets
			//	bound - a reflected slot is always genuinely bound now, so it
			//	never reaches vkDraw.cpp's "declared by the shader but the
			//	blender bound no texture there" report. Confirmed absent from
			//	this install's merged VFS (no gamedata\textures\shaders\noise\
			//	noise_tex.dds in any mounted mod, checked against the same
			//	vfs listing xray_monolith's own tooling produces) - not a
			//	late-load race, so the real asset is not expected to appear on
			//	a later call. R4 has the identical gap: r3\combine_volumetric.ps
			//	is the SAME shared file for both renderers, and DX11 resolves
			//	a missing corpus texture to its own null-SRV stand-in exactly
			//	as R5's generic fallback did before this bind - the black
			//	stand-in below reproduces that content explicitly rather than
			//	changing it.
			if (const R_constant* C = g_vol_spot_combine_table.get("noise_tex"))
			{
				string_path fn;
				const bool real_asset = !!g_vol_spot_combine_noise ||
				                        FS.exist(fn, "$game_textures$", "shaders\\noise\\noise_tex", ".dds");
				if (real_asset && !g_vol_spot_combine_noise)
					g_vol_spot_combine_noise.create("shaders\\noise\\noise_tex");
				if (!g_vol_spot_combine_tex[parity])
					g_vol_spot_combine_tex[parity] = xr_new<STextureList>();
				const ref_texture& bound = real_asset ? g_vol_spot_combine_noise : r5_black_texture();
				g_vol_spot_combine_tex[parity]->push_back(std::make_pair(u32(C->samp.index), bound));
				if (RenderDebug::Enabled() && 0 == parity)
				{
					static bool s_noise_tex_logged = false;
					if (!s_noise_tex_logged)
					{
						s_noise_tex_logged = true;
						VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
						    "VK vol combine: noise_tex %s",
						    real_asset ? "bound to shaders\\noise\\noise_tex"
						               : "shaders\\noise\\noise_tex.dds not found in $game_textures$ (R4 has the "
						                 "same gap on this install) - bound to the explicit 1x1 black stand-in, "
						                 "dither term reads as 0 same as the generic per-draw fallback would give");
					}
				}
			}
		}
		return TRUE;
	};
	if (!build())
	{
		g_vol_combine_failed = TRUE;
		return FALSE;
	}

	g_vol_combine_ready = TRUE;
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol combine: ready");
	return TRUE;
}

BOOL CRenderTarget::vol_spot_init()
{
	if (m_vol_spot_ready)
		return TRUE;

	if (!rt_vol_spot || !rt_spot_smap)
		return FALSE;

	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	The mounted pair, both reflected into one table: the vertex stage's
	//	volume bounds and clip planes and the pixel stage's light constants
	//	are addressed by the same names from one call site. `reuse` hands the
	//	pool slot back so a re-init recycles it instead of spending another.
	g_vol_spot_vs = r5_corpus_vs("accum_volumetric", "r5_vol_spot_vs", g_vol_spot_table,
	                             g_vol_spot_vs);
	if (!g_vol_spot_vs)
		return FALSE;
	for (u32 b = 0; b < 4; ++b)
	{
		R5SmapSizeScope smap(s_smap_bucket_sizes[b]);
		g_vol_spot_ps_bucket[b] = r5_pp_corpus_compile("accum_volumetric", g_vol_spot_table, "r5_vol_spot");
		if (VK_NULL_HANDLE == g_vol_spot_ps_bucket[b])
			return FALSE;
	}
	if (!r5_vol_slice_geom_ensure())
		return FALSE;

	//	Depth TESTED but not written, additive, unculled: the slices are
	//	camera-facing quads drawn in arbitrary order, and a body that resolves
	//	occlusion by depth test alone depends on the test being live.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, TRUE);
	code.set_RS(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
	code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
	code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
	//	Colour only - the accumulator's alpha belongs to whoever else writes
	//	it, and this pass has nothing to say there.
	code.set_RS(D3DRS_COLORWRITEENABLE,
	            D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	//	Bank samplers by name, each at its own reflected slot. Which of them a
	//	body actually declares is the body's business: an override may reach
	//	the position target through a point sampler, the cookie through a
	//	tiling one, or neither.
	if (!r5_pp_prog_samplers(g_vol_spot_table, code, nullptr))
		return FALSE;
	if (const R_constant* J = g_vol_spot_table.get("smp_jitter"))
		r5_set_sampler(code, u32(J->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	The shadow comparison sampler. Required: a volumetric body that
	//	declares no depth compare at all has no shadow term, and this pass is
	//	only ever reached for lights that cast one.
	const R_constant* smp_smap = g_vol_spot_table.get("smp_smap");
	if (!smp_smap)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK vol spot: 'smp_smap' missing from reflection");
		return FALSE;
	}
	{
		const u32 slot = u32(smp_smap->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
	}
	g_vol_spot_state = vkState::Create(code);
	if (!g_vol_spot_state)
		return FALSE;

	g_vol_spot_tex[0] = xr_new<STextureList>();
	g_vol_spot_tex[1] = xr_new<STextureList>();
	//	Bound only when the resolved body declares the name. A volumetric body
	//	that resolves occlusion purely through the depth test never samples
	//	the position target, and one without a cookie term never samples
	//	s_lmap; neither absence is an error.
	auto bind_opt = [](LPCSTR name, const ref_texture& tex)
	{
		R_constant* C = g_vol_spot_table.get(name);
		if (!C)
			return;
		for (STextureList* list : g_vol_spot_tex)
			list->push_back(std::make_pair(u32(C->samp.index), tex));
	};
	bind_opt("s_position", rt_Position->pTexture);
	//	The pass's fixed cookie, resolved through the ordinary texture
	//	registry so an override of that asset is honoured.
	if (!g_vol_spot_lmap)
		g_vol_spot_lmap.create("lights\\lights_spot01");
	bind_opt("s_lmap", g_vol_spot_lmap);
	//	Required: the shadow image the per-draw m_shadow matrix is built
	//	against. Its slot is remembered because the draw site repoints it -
	//	spot map, or the map of the sub-volume being drawn.
	{
		R_constant* C = g_vol_spot_table.get("s_smap");
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK vol spot: 's_smap' missing from reflection");
			return FALSE;
		}
		g_vol_spot_smap_slot = u32(C->samp.index);
		g_vol_spot_tex[0]->push_back(std::make_pair(g_vol_spot_smap_slot, rt_spot_smap->pTexture));
		g_vol_spot_tex[1]->push_back(std::make_pair(g_vol_spot_smap_slot, rt_spot_smap->pTexture));
	}

	//	The cone needs the combine too, so a cone-ready install still stands
	//	the combine up at the same moment it always did.
	if (!r5_vol_combine_init(rt_scene, rt_vol_spot, rt_LUM_pool, rt_Position))
		return FALSE;

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol spot: ready");
	return TRUE;
}

//	Sets up the accum_volumetric_lv pass - see g_vol_lv_table's comment. Called
//	lazily from phase_accumulate the first frame pfx_volumetric_mode is 1, after
//	vol_spot_init (it accumulates into the same target and is combined by the
//	same phase_volumetric_spot), and latched on failure like every best-effort
//	pass here: a FALSE return leaves the slice pass in charge.
//
//	R4 binds only s_position, s_smap and three samplers for this element and
//	renders with no depth test, no stencil, additive ONE/ONE, CULL_CW - the
//	hull's back faces, so the march ends at the far side of the volume when the
//	scene is deeper than it.
BOOL CRenderTarget::vol_lv_init()
{
	if (m_vol_lv_ready)
		return TRUE;
	if (!m_vol_spot_ready || !rt_vol_spot || !rt_spot_smap || !rt_Position)
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	auto build = [this]() -> BOOL
	{
		g_vol_lv_vs = r5_corpus_vs("pfx_volumetric_light", "r5_vol_lv_vs", g_vol_lv_table, g_vol_lv_vs);
		if (!g_vol_lv_vs)
			return FALSE;
		for (u32 b = 0; b < 4; ++b)
		{
			R5SmapSizeScope smap(s_smap_bucket_sizes[b]);
			g_vol_lv_ps_bucket[b] = r5_pp_corpus_compile("pfx_volumetric_light", g_vol_lv_table, "r5_vol_lv");
			if (VK_NULL_HANDLE == g_vol_lv_ps_bucket[b])
				return FALSE;
		}

		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_CW);
		code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
		code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
		code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
		code.set_RS(D3DRS_COLORWRITEENABLE,
		            D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
		if (!r5_pp_prog_samplers(g_vol_lv_table, code, nullptr))
			return FALSE;
		//	R4's smp_smap: the depth comparison the eight taps rely on.
		const R_constant* smp_smap = g_vol_lv_table.get("smp_smap");
		if (!smp_smap)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK vol lv: 'smp_smap' missing from reflection");
			return FALSE;
		}
		{
			const u32 slot = u32(smp_smap->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
		}
		g_vol_lv_state = vkState::Create(code);
		if (!g_vol_lv_state)
			return FALSE;

		g_vol_lv_tex[0] = xr_new<STextureList>();
		g_vol_lv_tex[1] = xr_new<STextureList>();
		if (R_constant* C = g_vol_lv_table.get("s_position"))
			for (STextureList* list : g_vol_lv_tex)
				list->push_back(std::make_pair(u32(C->samp.index), rt_Position->pTexture));
		R_constant* C = g_vol_lv_table.get("s_smap");
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK vol lv: 's_smap' missing from reflection");
			return FALSE;
		}
		g_vol_lv_smap_slot = u32(C->samp.index);
		g_vol_lv_tex[0]->push_back(std::make_pair(g_vol_lv_smap_slot, rt_spot_smap->pTexture));
		g_vol_lv_tex[1]->push_back(std::make_pair(g_vol_lv_smap_slot, rt_spot_smap->pTexture));
		return TRUE;
	};
	if (!build())
	{
		r5_vol_lv_shutdown();
		return FALSE;
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol lv: ready");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	Sets up the ambient-occlusion shader, state and textures: compile the
//	mounted bodies, build the persistent STextureList, create the vkState.
//	Called lazily from phase_ssao on the first frame that asks for it;
//	idempotent. The jitter noise is generated procedurally here, the way R4
//	builds its own jitter textures at device creation.

//	Console strength knob for ambient occlusion. Declared here because the
//	only consumer is the AO pass, and it reaches the shader by name: a body
//	that does not declare it simply never sees it.
extern float ps_r__ssao_strength;

static R_constant_table g_ssao_table;
static VkShaderModule g_ssao_ps = VK_NULL_HANDLE;
static vkState* g_ssao_state = nullptr;
//	One list per exposure-pool parity. The mounted vertex stage reads
//	s_tonemap itself, so the pass's resource set genuinely differs between
//	the two pool entries, and set_Textures rebinds on list POINTER identity -
//	mutating one list in place would leave the second parity sampling the
//	first's exposure. The HDAO arm declares no s_tonemap and fills [0] only.
static STextureList* g_ssao_tex[2] = {nullptr, nullptr};
//	The mounted vertex shader for this pass, owning its own pool slot: the
//	vertex reflection MUST land in this pass's table, so no module is shared
//	with another pass even when both compile the same corpus file.
static SVS* g_ssao_vs = nullptr;
static BOOL g_ssao_jitter_ready = FALSE;
//	HDAO-ultra's compute variant. A compute pipeline and a compute-stage
//	reflection cannot share a module, table or resource list with the pixel
//	statics above, so it owns its own of each.
static VkShaderModule g_ssao_cs = VK_NULL_HANDLE;
static STextureList* g_ssao_cs_tex = nullptr;
static R_constant_table g_ssao_cs_table;

//	R4's depth-downsample element: one mounted vertex body and one mounted
//	pixel body reflected into a single table, with its own state and its own
//	pool slot. Nothing here is shared with the AO statics above - a different
//	element means a different reflection, and a shared table would give one
//	pass the other's register assignment.
static R_constant_table g_halfdepth_table;
static VkShaderModule g_halfdepth_ps = VK_NULL_HANDLE;
static SVS* g_halfdepth_vs = nullptr;
static vkState* g_halfdepth_state = nullptr;
//	One list per exposure-pool parity, the same reason the AO pass keeps two:
//	the mounted vertex stage reads the exposure texture itself, so the two
//	pool entries are genuinely different resource sets.
static STextureList* g_halfdepth_tex[2] = {nullptr, nullptr};



//	Builds R4's noise table under R4's own registry aliases, so a mounted body
//	that asks for any jitter slot gets R4's content rather than a stand-in.
//	Contract per slot: jitter 0.. TEX_jitter_count-2 - TEX_jitter square,
//	R8G8B8A8_SNORM. One rejection-sampled set per TEXEL supplies one channel-
//	pair quad to EVERY one of these textures at that texel, which is what makes
//	the slots decorrelated instead of shifted copies of each other. jitter
//	TEX_jitter_count-1 - TEX_jitter square, R32G32B32A32_SFLOAT, (cos a, sin a,
//	dist, 0) with the angle quantised into the current quality's direction
//	count. This is the HBAO ray jitter. jitterMipped - mip 0 identical to
//	jitter 0, every further mip a POINT decimation of it. Point, not box: the
//	consumer wants raw sample pairs at a coarser stride, and averaging them
//	would destroy the separation the rejection sampler just paid for.
//	Idempotent, and a failure leaves the set unusable rather than partially
//	registered.
static BOOL r5_ssao_jitter_ensure()
{
	if (g_ssao_jitter_ready)
		return TRUE;

	const u32 size = TEX_jitter;
	const u32 texels = size * size;
	const u32 packed_count = TEX_jitter_count - 1;

	//	Rejection-sampled pairs, mutually separated in L1. The sample set is
	//	per-call and small: a set spanning the whole texture cannot satisfy
	//	the separation bound at this density, so its rejection loop would
	//	never terminate. The attempt cap keeps a pathological RNG from
	//	spinning - an unseparated sample costs noise quality, never the frame.
	auto generate_jitter = [](u32* dest, u32 elem_count)
	{
		const int cmax = 8;
		svector<Ivector2, cmax> samples;
		u32 guarded = 0;
		while (samples.size() < elem_count * 2)
		{
			Ivector2 test;
			test.set(::Random.randI(0, 256), ::Random.randI(0, 256));
			BOOL valid = TRUE;
			for (u32 t = 0; t < samples.size(); t++)
			{
				const int dist = _abs(test.x - samples[t].x) + _abs(test.y - samples[t].y);
				if (dist < 32)
				{
					valid = FALSE;
					break;
				}
			}
			if (valid || ++guarded >= 1024)
			{
				if (!valid)
				{
					static bool logged = false;
					if (!logged)
					{
						logged = true;
						VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
						    "VK AO: jitter rejection sampler hit its attempt cap; accepted an unseparated sample");
					}
				}
				samples.push_back(test);
				guarded = 0;
			}
		}
		for (u32 it = 0; it < elem_count; it++, dest++)
			*dest = color_rgba(samples[2 * it].x, samples[2 * it].y,
			                   samples[2 * it + 1].y, samples[2 * it + 1].x);
	};

	//	Heaped: TEX_jitter_count-1 full textures will not sit on the stack.
	xr_vector<u32> packed;
	packed.resize(size_t(packed_count) * texels);
	for (u32 texel = 0; texel < texels; ++texel)
	{
		u32 quad[TEX_jitter_count - 1];
		generate_jitter(quad, packed_count);
		for (u32 it = 0; it < packed_count; ++it)
			packed[size_t(it) * texels + texel] = quad[it];
	}

	auto publish = [](ref_texture& out, LPCSTR name, u32 w, u32 h, VkFormat fmt,
	                  u32 mip_count, const void* const* mips) -> BOOL
	{
		VkImage img = TexturesVK.Create2D(name, w, h, fmt, mip_count, mips);
		if (VK_NULL_HANDLE == img)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: '%s' creation failed", name);
			return FALSE;
		}
		out.create(name);
		out->surface_set((ID3DBaseTexture*)img);
		TexturesVK.Release(img);
		return TRUE;
	};

	for (u32 it = 0; it < packed_count; ++it)
	{
		string_path name;
		xr_sprintf(name, sizeof(name), "%s%d", r2_jitter, it);
		const void* mips[1] = {&packed[size_t(it) * texels]};
		if (!publish(g_ssao_jitter[it], name, size, size, VK_FORMAT_R8G8B8A8_SNORM, 1, mips))
			return FALSE;
	}

	//	Direction count per quality level, which is what quantises the angle.
	//	Anything past the highest tabulated level keeps that level's count.
	{
		float num_dir = 1.f;
		switch (ps_r_ssao)
		{
		case 1: num_dir = 4.f; break;
		case 2: num_dir = 6.f; break;
		default: num_dir = 8.f; break;
		}
		xr_vector<Fvector4> hbao;
		hbao.resize(texels);
		for (u32 texel = 0; texel < texels; ++texel)
		{
			const float angle = 2.f * PI * ::Random.randF(0.f, 1.f) / num_dir;
			hbao[texel].set(_cos(angle), _sin(angle), ::Random.randF(0.f, 1.f), 0.f);
		}
		string_path name;
		xr_sprintf(name, sizeof(name), "%s%d", r2_jitter, packed_count);
		const void* mips[1] = {&hbao[0]};
		if (!publish(g_ssao_jitter[packed_count], name, size, size,
		             VK_FORMAT_R32G32B32A32_SFLOAT, 1, mips))
			return FALSE;
	}

	//	Full mip chain over slot 0's content, decimated by point selection.
	{
		u32 mip_count = 1;
		for (u32 d = size; d > 1; d >>= 1)
			++mip_count;
		xr_vector<u32> chain;
		xr_vector<const void*> mips;
		size_t total = 0;
		for (u32 m = 0, d = size; m < mip_count; ++m, d = (d > 1 ? d >> 1 : 1))
			total += size_t(d) * d;
		chain.resize(total);
		mips.resize(mip_count);
		size_t at = 0;
		for (u32 m = 0, d = size; m < mip_count; ++m, d = (d > 1 ? d >> 1 : 1))
		{
			mips[m] = &chain[at];
			const u32 step = size / d;
			for (u32 y = 0; y < d; ++y)
				for (u32 x = 0; x < d; ++x)
					chain[at + size_t(y) * d + x] = packed[size_t(y * step) * size + x * step];
			at += size_t(d) * d;
		}
		if (!publish(g_ssao_jitter_mipped, r2_jitter_mipped, size, size,
		             VK_FORMAT_R8G8B8A8_SNORM, mip_count, &mips[0]))
			return FALSE;
	}

	g_ssao_jitter_ready = TRUE;
	return TRUE;
}

//	Compiles one stage of the mounted ssao pass with the engine's own option/
//	quality define set.
//
//	The one deliberate deviation: the stock corpus implements this pass's
//	quality define only up to its highest pixel-path level, while the console
//	can select a level beyond that for the compute AO family. A body that does
//	not implement the requested level fails to compile, so the requested level
//	is tried first - an override that DOES implement it must win - and only a
//	failure retries at the highest level the caller names as implementable.
//	Nothing else about the define set is touched.
static BOOL r5_ssao_corpus_stage(LPCSTR name, LPCSTR ext, LPCSTR target, u32 stage,
                                 R_constant_table& table, VkShaderModule& out_module,
                                 VK_StageReflection& out_stage, u32 quality_cap)
{
	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path variant;
	r5_build_shader_defines(defines, variant);

	//	A failed r5_corpus_shader_load leaves out_module null (it destroys a
	//	module that reflected badly itself), so the retry needs no cleanup.
	if (r5_corpus_shader_load(name, ext, target, stage, defines, out_module, table, out_stage))
		return TRUE;

	shared_str capped;
	{
		string32 tmp;
		xr_sprintf(tmp, sizeof(tmp), "%d", quality_cap);
		capped = tmp;
	}
	BOOL lowered = FALSE;
	for (auto& def : defines)
		if (0 == xr_strcmp(def.first.c_str(), "SSAO_QUALITY") &&
		    0 != xr_strcmp(def.second.c_str(), capped.c_str()))
		{
			def.second = capped;
			lowered = TRUE;
		}
	if (!lowered)
		return FALSE;

	VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
	    "VK AO: %s%s does not implement SSAO_QUALITY %u - retrying at %u",
	    name, ext, clampr(ps_r_ssao, 0u, 9u), quality_cap);
	return r5_corpus_shader_load(name, ext, target, stage, defines, out_module, table, out_stage) ? TRUE : FALSE;
}

BOOL CRenderTarget::ssao_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;


	VK_StageReflection ps_stage;
	//	Mode 2: HDAO. Ultra is the only HDAO pass this renderer runs, because it
	//	is the only one the corpus exposes as an entry point. Below it the AO
	//	term is computed inside the scene composite from the same define set, so
	//	there is nothing to build here and nothing to fail.
	if (m_ssao_mode == 2)
	{
		if (!m_ssao_ultra)
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK AO: hdao below ultra needs no pass - the composite owns the term");
			return TRUE;
		}

		//	The PLAIN define set, deliberately not the quality-capping helper:
		//	this kernel exists only at the above-3 level, and lowering the
		//	quality define would silently compile the write-1.0 arm instead.
		xr_vector<std::pair<shared_str, shared_str>> defines;
		string_path variant;
		r5_build_shader_defines(defines, variant);

		VK_StageReflection cs_stage;
		if (!r5_corpus_shader_load("ssao_hdao", ".cs", "cs_5_0", RC_dest_compute, defines,
		                           g_ssao_cs, g_ssao_cs_table, cs_stage))
		{
			//	There is no raster arm under this mode: the mode-1 vertex and
			//	pixel bodies are compiled by the block below, which mode 2
			//	never reaches. Losing the kernel therefore costs the whole AO
			//	pass, and saying otherwise would send phase_ssao into a draw
			//	with no vertex module.
			r5_destroy_module(g_ssao_cs);
			g_ssao_cs_table.clear();
			m_ssao_ultra = FALSE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: mounted hdao compute unavailable - no AO pass this session");
			return FALSE;
		}

		//	Both the sampled G-buffer and the storage output are named by
		//	reflection, never by a guessed register. The two indices differ
		//	because a resource index carries its class; asserting it keeps a
		//	regression there from degrading silently into one overwritten slot.
		R_constant* Cpos = g_ssao_cs_table.get("s_position");
		R_constant* Cout = g_ssao_cs_table.get("g_ResultTexture");
		if (!Cpos || !Cout)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: hdao-ultra reflection missing '%s' - no AO pass this session",
			    !Cpos ? "s_position" : "g_ResultTexture");
			r5_destroy_module(g_ssao_cs);
			g_ssao_cs_table.clear();
			m_ssao_ultra = FALSE;
			return FALSE;
		}
		VERIFY(Cpos->samp.index != Cout->samp.index);

		g_ssao_cs_tex = xr_new<STextureList>();
		g_ssao_cs_tex->push_back(std::make_pair(u32(Cpos->samp.index), rt_Position->pTexture));
		g_ssao_cs_tex->push_back(std::make_pair(u32(Cout->samp.index), rt_ssao->pTexture));

		//	A mounted kernel gathers through the corpus point sampler, so the
		//	dispatch needs a state carrying it.
		SimulatorStates code;
		if (!r5_pp_prog_samplers(g_ssao_cs_table, code, "smp_nofilter"))
		{
			xr_delete(g_ssao_cs_tex);
			r5_destroy_module(g_ssao_cs);
			g_ssao_cs_table.clear();
			m_ssao_ultra = FALSE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: hdao-ultra sampler not reflected - no AO pass this session");
			return FALSE;
		}
		g_ssao_state = vkState::Create(code);

		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK AO: hdao ready (quality ultra, mounted compute)");
		return TRUE;
	}

	//	Mode 1: R4's ssao-calc element, mounted. R4 pairs the ssao-calc pixel
	//	body with the combine vertex body and feeds it R4's own quad stream, so
	//	both stages are compiled from the VFS here. Both reflect into ONE
	//	table: the vertex stage samples the exposure texture itself, and a
	//	merged table is what lets a single texture list carry both stages'
	//	bindings.
	if (!r5_ssao_jitter_ensure())
		return FALSE;

	//	Handle passed back as `reuse` so a re-init recycles this pass's pool
	//	slot instead of spending another.
	g_ssao_vs = r5_corpus_vs("combine_1", "r5_ssao_vs", g_ssao_table, g_ssao_vs);
	if (!g_ssao_vs)
		return FALSE;

	if (!r5_ssao_corpus_stage("ssao_calc_nomsaa", ".ps", "ps_5_0", RC_dest_pixel, g_ssao_table,
	                          g_ssao_ps, ps_stage, 3))
		return FALSE;

	//	The shared screen-space quad stream. Named here rather than with the
	//	render targets because it names the dynamic vertex buffer, which is not
	//	guaranteed up that early.
	if (!r5_screen_geom_ensure())
		return FALSE;

	//	R4's element state for this pass: depth test and depth write off, no
	//	blend, no culling. R4's element also carries a stencil test, but R4's
	//	own ssao phase binds NO depth-stencil attachment, so that test can
	//	never apply. This pass binds none either, and says so explicitly
	//	rather than leaving a stencil recipe nothing can honour.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	//	Every shared-bank sampler the compiled body actually reflected, each at
	//	the filter/address semantics its NAME carries in the corpus. Which of
	//	them a body samples depends on the include closure the VFS resolved, so
	//	none is required individually - but a body that reflected no sampler at
	//	all would draw through pipeline defaults, and that is a hard failure.
	//	smp_jitter is the one name that MUST wrap: its texture tiles across the
	//	screen instead of covering it once.
	{
		struct SampSpec { LPCSTR name; u32 min_mag; u32 mip; u32 addr; };
		static const SampSpec bank[] = {
			{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_point", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_jitter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_WRAP},
			{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_linear", D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
			{"smp_base", D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
		};
		u32 programmed = 0;
		for (const SampSpec& s : bank)
		{
			const R_constant* C = g_ssao_table.get(s.name);
			if (!C)
				continue;
			const u32 slot = u32(C->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, s.min_mag);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.min_mag);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
			++programmed;
		}
		//	Smp_material carries a wrapped W and is programmed by its own
		//	helper: this loop sets U and V only, so leaving the name in the
		//	bank above would silently drop the wrap R4's recorder sets.
		r5_prog_smp_material(g_ssao_table, code);
		if (!programmed)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: mounted ssao body reflected no known sampler");
			return FALSE;
		}
	}
	g_ssao_state = vkState::Create(code);
	if (!g_ssao_state)
		return FALSE;

	//	R4's resource map for this element, bound at reflected indices and only
	//	for names the compiled body kept. Every slot other than the G-buffer is
	//	bind-if-present on purpose: which of them a body reads depends on the
	//	include closure the VFS resolved, and a name this renderer cannot
	//	satisfy must cost that slot, never the pass.
	for (STextureList*& list : g_ssao_tex)
	{
		xr_delete(list);
		list = xr_new<STextureList>();
	}
	auto bind_both = [](LPCSTR name, const ref_texture& tex) -> BOOL
	{
		const R_constant* C = g_ssao_table.get(name);
		if (!C || !tex)
			return FALSE;
		for (STextureList* list : g_ssao_tex)
			list->push_back(std::make_pair(u32(C->samp.index), tex));
		return TRUE;
	};
	if (!rt_Position || !bind_both("s_position", rt_Position->pTexture))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK AO: 's_position' missing from the mounted ssao reflection");
		return FALSE;
	}
	if (rt_Color)
		bind_both("s_diffuse", rt_Color->pTexture);
	if (rt_Accumulator)
		bind_both("s_accumulator", rt_Accumulator->pTexture);
	for (u32 it = 0; it < TEX_jitter_count; ++it)
	{
		string32 jname;
		xr_sprintf(jname, sizeof(jname), "jitter%d", it);
		bind_both(jname, g_ssao_jitter[it]);
	}
	bind_both("jitterMipped", g_ssao_jitter_mipped);
	//	The downsampled depth the sibling pass in this same slot fills. Bound
	//	when the option that creates it is on; when it is off the target does not
	//	exist and a body compiled to read the name lands on the unbound-slot
	//	stand-in, which is what R4 produces in that configuration - said once
	//	rather than left to look like a missing feature.
	if (rt_half_depth)
		bind_both("s_half_depth", rt_half_depth->pTexture);
	else if (g_ssao_table.get("s_half_depth"))
		VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "VK AO: mounted ssao body reads s_half_depth but the opt-data option is "
		    "off - reads the stand-in, R4's own behaviour in this configuration");
	//	Exposure: the only slot that differs between the two lists, and a
	//	vertex-stage read. Missing metering leaves it on the pool's primed
	//	value rather than failing the pass.
	for (u32 parity = 0; parity < 2; ++parity)
	{
		const R_constant* C = g_ssao_table.get("s_tonemap");
		if (C && rt_LUM_pool[parity])
			g_ssao_tex[parity]->push_back(
			    std::make_pair(u32(C->samp.index), rt_LUM_pool[parity]->pTexture));
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK AO: ssao ready (mounted, quality %u)", ps_r_ssao);
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	R4'S LOCAL-LIGHT VOLUME CONTAINMENT.
//
//	R4 does not let a light hull's rasterisation decide which receivers a local
//	light may shade. It MARKS the contained ones in the stencil first
//	(r4_rendertarget_accum_point.cpp / _accum_spot.cpp - "similar to Carmack's
//	reverse, but assumes convex, non intersecting objects"), then admits the
//	accumulate draw only where that mark survived. Without it a receiver the
//	hull merely covers on screen - the wall behind the volume, the floor in
//	front of it, the sky - takes accumulator writes R4 rejects.
//
//	One marker value per accumulated VOLUME - a spot's cone, an unshadowed
//	point's sphere, or one OMNIPART face of a shadowed point, which is R4's own
//	unit of accumulation - and that is why no stencil clear is needed between
//	them: the second mask pass puts every pixel it does not own back
//	to 0x01. The marker is always ODD because bit 0 is the G-buffer's "this
//	pixel is a surface" bit and the first mask pass compares through mask 0x01
//	alone - so sky, which never carries bit 0, can never be marked whatever the
//	depth buffer says there.
//	R4 seeds dwLightMarkerID at 5 (CRenderTarget::reset_light_marker,
//	r4_rendertarget.cpp), steps it by 2 per increment_light_marker and wraps
//	back to the seed past 255, or past 127 under dx10_msaa. The SUN spends two
//	of those steps - one in CRender::Render between render_sun_cascades and
//	accum_direct_blend, one at the tail of accum_direct_blend itself - but BOTH
//	are gated: CRender::Render runs that whole block under its local bSUN
//	(R2FLAG_SUN, a sun colour above EPS, not r4_dev, and o.sunstatic forcing it
//	FALSE), and accum_direct_blend has no other caller. So R4's first local
//	marker is 9 on a sun frame and 5 when the sun is gated off. R5's
//	R5_LIGHT_MARKER_FIRST is 7 unconditionally - it does not vary its base with
//	the sun - so it equals NEITHER R4 case, and that is fine. What has to hold
//	is the ordering, not the number: every value the sequence issues sits above
//	R5_SUN_MARKER, so no local volume can ever match the sun's own. Markers do
//	NOT only increase within a frame - r5_accum_mask_volume wraps the sequence
//	back to R5_LIGHT_MARKER_FIRST once the range is spent - and what keeps a
//	restarted value from matching a live one is r5_accum_marker_clear, which
//	retires every marker in the buffer before each wrap. Odd values, +2
//	per accumulated volume, one step consumed per volume (R4 increments in
//	accum_point/accum_spot too). Nothing may key off an absolute marker value.
//	The sequence itself lives on the render target
//	(CRenderTarget::m_light_marker), not here: it is per-frame mutable state of
//	one target, and every helper below takes it by reference.
enum { R5_LIGHT_MARKER_STEP = 2, R5_LIGHT_MARKER_MAX = 255,
       R5_LIGHT_MARKER_FIRST = R5_SUN_MARKER + R5_LIGHT_MARKER_STEP };

//	R4's reset_light_marker(true), and its element: blender_light_occq's
//	element 2 over a full-screen quad, zeroing every stencil bit but bit 0.
//	Reached only when one frame's lights have consumed the whole marker range;
//	every marker still in the buffer is retired so the sequence can restart
//	without a stale value matching a later light's gate.
//
//	`light_rect` is the caller's own per-light scissor, or null when it runs
//	unscissored. It has to come OFF for this draw and back on after: the whole
//	point is to retire markers across the WHOLE target, and every marker
//	outside the current light's rect is exactly the one a clipped clear would
//	leave behind. R4 needs no such dance - its per-light scissor path is dead
//	code, so its own clear is always full-screen.
static void r5_accum_marker_clear(Irect* light_rect)
{
	RCache.set_Scissor(nullptr, "r5_accum_marker_clear");
	r5_set_pass(g_accum_marker_clear.state, g_accum_marker_clear.ps, g_accum_marker_clear.dbg,
	            &g_accum_marker_clear.table, g_accum_marker_clear.tex[0]);
	RCache.set_VS(g_accum_marker_clear.vs);
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(255, 255, 255, 255));
	RCache.set_Scissor(light_rect, "r5_accum_marker_clear(restore)");
}

//	Once per frame, where R4's phase_accumulator resets it.
static void r5_accum_marker_reset(u32& marker_seq)
{
	marker_seq = R5_LIGHT_MARKER_FIRST;
}

//	R4's two-pass stencil mask for ONE light volume, and the marker value the
//	caller must then gate its accumulate draw with.
//
//	Both passes draw the SAME hull with colour off and the depth test on:
//	  back faces  - the hull's FAR surface. Where it fails the depth test the
//	                receiver lies in front of it, so the receiver is not behind
//	                the volume: zfail REPLACE writes this light's marker, and
//	                compare mask 0x01 admits only surfaces.
//	  front faces - the hull's NEAR surface. Where it fails the depth test the
//	                receiver lies in front of the volume too: zfail REPLACE
//	                puts 0x01 back.
//	What is left holding the marker is exactly the receivers BETWEEN the two
//	hull surfaces - the ones actually inside the volume along the view ray.
//
//	One marker per accumulated volume, which is R4's own lifecycle: a shadowed
//	point light is six OMNIPART children in R4's light package
//	(xrRender/lights_render.cpp), each accumulated by its own accum_spot call,
//	and every accum_point / accum_spot ends in increment_light_marker.
//	`light_rect` is only forwarded to the marker reset below - see its own
//	comment for why that one draw must escape the caller's scissor.
static u32 r5_accum_mask_volume(u32& marker_seq, Irect* light_rect,
                                const Fmatrix& volume_xform, u32 shape)
{
	if (marker_seq > R5_LIGHT_MARKER_MAX)
	{
		r5_accum_marker_clear(light_rect);
		r5_accum_marker_reset(marker_seq);
	}
	const u32 marker = marker_seq;
	marker_seq += R5_LIGHT_MARKER_STEP;

	r5_set_pass(g_accum_mask.state, g_accum_mask.ps, g_accum_mask.dbg,
	            &g_accum_mask.table, g_accum_mask.tex[0]);
	//	accum_mask.vs transforms the hull and reads nothing else. The upload
	//	has to follow the bind above: set_c resolves the name against whichever
	//	table is currently bound (see r5_set_accum_recon_constants' own note).
	Fmatrix wvp;
	wvp.mul(Device.mFullTransform, volume_xform);
	RCache.set_c(RImplementation.Target->m_const_names.m_WVP, wvp);

	RCache.set_CullMode(CULL_CW); // back faces
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, marker, 0x01, 0xff, D3DSTENCILOP_KEEP,
	                   D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE);
	r5_accum_draw_volume(g_accum_mask, shape);

	RCache.set_CullMode(CULL_CCW); // front faces
	RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0xff, D3DSTENCILOP_KEEP,
	                   D3DSTENCILOP_KEEP, D3DSTENCILOP_REPLACE);
	r5_accum_draw_volume(g_accum_mask, shape);
	//	Cull and the stencil program are left where the second pass put them;
	//	the accumulate draw's own set_States reseeds both from its state block
	//	before r5_accum_draw_volume programs the gate.
	return marker;
}

//////////////////////////////////////////////////////////////////////////
//	Accumulates every active dynamic light into rt_Accumulator, one full-screen
//	draw per light. Runs after the G-buffer base pass and before the composite,
//	so the composite's own lighting sees the summed result.
//	Every shadowing spot renders fresh depth into rt_spot_smap and accumulates
//	shadowed - no cap, no ranking, R4 parity. Project a view-space sphere onto
//	the framebuffer and return its pixel rect. FALSE means the sphere cannot be
//	bounded - the eye sits inside it, or it crosses the near plane, where one
//	tangent falls behind the eye and the perspective divide stops producing a
//	bound - and the caller must draw the light fullscreen.
//	This is the Vulkan answer to R4's stencil light volumes (the Carmack's-
//	reverse mask pair accum_point wraps around a sphere mesh). The accumulation
//	shader already rejects out-of-range fragments per pixel, so the only job
//	here is to stop rasterising the ones it was going to reject anyway; the
//	rect must never be SMALLER than the lit region - too large merely costs
//	time, too small clips light off the side of the pool.
static BOOL r5_light_scissor(const Fvector& cVS, float radius, u32 W, u32 H, Irect& out)
{
	if (cVS.square_magnitude() <= radius * radius)
		return FALSE; // the eye is inside the sphere: every pixel is a candidate
	if (cVS.z - radius <= VIEWPORT_NEAR)
		return FALSE; // the silhouette crosses the near plane

	//	One axis at a time. The silhouette's extremes are where the two lines
	//	through the eye tangent to the sphere touch it: the eye->centre vector
	//	rotated by +-asin(r/d) and scaled to the tangent length t. Both tangent
	//	points lie ON the sphere, whose nearest z cleared the near plane above,
	//	so neither divisor can vanish.
	//	Returns FALSE when this axis has no finite bound - see below.
	auto axis = [radius](float c, float z, float scale, float& lo, float& hi)
	{
		const float t = _sqrt(c * c + z * z - radius * radius);
		//	The divisors are the tangent lines' z components, and the comment
		//	above USED TO claim neither can vanish because the nearest z
		//	cleared the near plane. That is false. As the light moves off to
		//	the side |c| grows against z, and one divisor passes through zero
		//	and changes sign - geometrically, that tangent has become parallel
		//	to the view axis and its silhouette edge runs to infinity in
		//	projection. Past the sign flip the interval is not merely swapped
		//	(min/max would have covered that) but wrong, so it clamped to an
		//	empty rect and the caller dropped the light ENTIRELY. Symptom: a
		//	campfire that switched off when the player turned far enough that
		//	it sat near the edge of view, and back on when they turned back.
		const float dena = z * t + c * radius;
		const float denb = z * t - c * radius;
		if (dena <= EPS_S || denb <= EPS_S)
			return false;
		const float a = (c * t - z * radius) / dena;
		const float b = (c * t + z * radius) / denb;
		lo = _min(a, b) * scale;
		hi = _max(a, b) * scale;
		return true;
	};

	float x0, x1, y0, y1;
	//	An unbounded axis means "no useful bound", NOT "no pixels": the light
	//	still lights whatever is on screen. Fall back to no scissor, which is
	//	the same conservative answer the two early-outs above give.
	if (!axis(cVS.x, cVS.z, Device.mProject._11, x0, x1))
		return FALSE;
	if (!axis(cVS.y, cVS.z, Device.mProject._22, y0, y1))
		return FALSE;

	//	NDC to framebuffer pixels. The scissor rect is always framebuffer space
	//	with y counted down from the top edge - the negative-height viewport
	//	flips the rasteriser, not this - so the rect's TOP comes from the
	//	LARGER ndc y. Outward rounding keeps the bound conservative.
	const int px0 = iFloor((x0 * 0.5f + 0.5f) * float(W));
	const int px1 = iCeil((x1 * 0.5f + 0.5f) * float(W));
	const int py0 = iFloor((0.5f - y1 * 0.5f) * float(H));
	const int py1 = iCeil((0.5f - y0 * 0.5f) * float(H));

	//	Every side gets BOTH bounds, not just the one the "obvious" clamp
	//	needs. The two lines used to read _max(pxN,0)/_min(pxN,int(W)) - one
	//	bound per side - on the assumption a tangent's pixel coordinate could
	//	only run off the screen on ITS OWN side (left edge goes negative, right
	//	edge overshoots W). axis()'s own comment records the case that assumption
	//	misses: near the sign flip in dena/denb the tangent is numerically
	//	unstable, not merely off-screen, and a/b can spike to an arbitrary
	//	magnitude on EITHER side before the EPS_S guard trips. An unclamped x1
	//	(or y1) then reaches RCache.set_Scissor still holding that spike,
	//	survives the device-pixel rescale in vkDraw.cpp, and lands at
	//	vkCmdSetScissor as an offset thousands of pixels outside the render
	//	target - negative when the rescale multiply overflows s32, VUID-
	//	vkCmdSetScissor-x-00595 either way. Clamping every side to the full
	//	[0,W]/[0,H] range is the same conservative answer the two early-outs
	//	above already give for the eye-inside-sphere and crosses-near-plane
	//	cases: a rect that saturates to the whole target is never SMALLER than
	//	the lit region, just wider than it needs to be.
	out.x1 = _max(_min(px0, int(W)), 0);
	out.x2 = _max(_min(px1, int(W)), 0);
	out.y1 = _max(_min(py0, int(H)), 0);
	out.y2 = _max(_min(py1, int(H)), 0);
	return TRUE;
}

//	4B-HWOCC-2: R4's light::vis_prepare() occlusion test, ported to async Vulkan
//	occlusion queries. Modes 1 and 2 issue queries and keep state identically; it
//	changes nothing that is rendered itself - the mode-1 GATE lives in
//	phase_accumulate / smap_static_prefetch (CRender::light_occq_visible), which
//	read this function's verdicts. It never consults the gate: a face the gate
//	skips is still queried every frame (a hidden face re-arms to frame + 1), which
//	is the only way it can become visible again.
//
//	WHERE: CRender::Render calls this right after render_scene_particles_gbuffer()
//	(the last opaque scene draw), before scope3dss_tempzb_update() and the HUD, so
//	the depth the hulls test against holds the whole world and the weapon never
//	occludes a light. It lives in this file because g_accum_mask, g_lv_geom,
//	r5_light_volume_xform and r5_accum_set_volume_xform are file-statics.
//
//	WHAT: for every face phase_accumulate would render a SHADOWED map for, draw
//	the face's bounding hull with the accum_mask.vs + dumb.ps pass (colour write 0,
//	Z test on, Z write off, LESSEQUAL - its own state block, so no
//	set_ColorWriteEnable override is raised) between a Begin/End occlusion query.
//	Results are harvested two frames later by CRender::occq_apply_harvest.
//
//	ELIGIBILITY mirrors phase_accumulate so a face that would not be rendered is
//	never queried (a would-hide count then means 'would hide AFTER the other
//	culls'). Same rejects, same order, same inputs:
//	  active; POINT or SPOT; shadowed exactly as the point/spot branches decide
//	  it (m_*_smap_ok && is_shadowing() [&& !r__vk_point_unshadowed for point]) -
//	  is_shadowing() already contains the LOD admission gate (is_shadowing is
//	  LOD > min, the drop is LOD <= min, disjoint), so the LOD reject needs no
//	  second test; light_visible_from_sectors; fog distance from the registration
//	  sphere (fail closed without an environment); behind-camera z; the
//	  off-screen scissor rect; and for point faces the 4A-3 point_face_camera_culled
//	  under the same r__vk_point_face_cull / non-volumetric / non-HUD conditions.
//	Exempt (always visible, never queried): HUD-mode lights (their position is in
//	HUD space until the accumulate bracket's hud_to_world_apply, so they are
//	skipped before ANY position-dependent test), lights whose owner cleared
//	get_occq_mode() (R4's flags.bOccq), the player torch, and volumetric lights
//	(their cone pass samples the face maps, so a gate must never hide them). NOTE
//	set_volumetric forces EVERY light volumetric when ps_ssfx_volumetric.x > 0
//	(r5.h), which then leaves nothing eligible; g_occq_faces_exempt reports it.
//
//	SCHEDULE and STATE: R4's, per face. A face tests when Device.dwFrame >=
//	frame2test. The camera-inside rule is light_vis.cpp:59 verbatim (distance to the
//	registration sphere <= R*1.01 + safe_area + R*0.1, safe_area as light_vis.cpp:
//	38-46): such a face is visible, not queried, re-checked in 1..3 frames. The
//	sphere is the face sphere for point faces and the cone's enclosing sphere for
//	spots (r5_light_spatial_sphere, the registration spheres R4 reads). Spot +
//	shadow + volumetric would draw stencil-off in R4; volumetric is exempt here so
//	that case never reaches a draw. Stencil is otherwise R4's LESSEQUAL 0x01 0xff
//	0x00, cull CCW (camera outside the volume by construction).
//	A face is re-armed at issue time so the 2-frame latency does not re-query it:
//	visible faces wait 3 frames (the harvest overwrites it with R4's 10..20), a
//	face with a hidden streak is re-tested every frame.
//
//	STALENESS (review correction 9): a not-visible face with no result for more than
//	R5_OCCQ_STALE_FRAMES frames is reset to visible and may test at once - its hull
//	was off-screen or culled and never re-queried, so the old verdict is not
//	trustworthy. Done for every shadowed active face before any cull can skip it.
//
//	FAIL OPEN: no pool / no frame / slot full (R5_OCCQ_NONE) = no query. A hull
//	draw PrepareDrawVK refused (DrawStatsVK.draws did not move) reads 0 samples
//	for a draw that never happened, so its query is cancelled (HWVK.OccqCancel)
//	and harvests as Invalid, which leaves the face's state untouched.
//
//	BINDING: the four G-buffer colour targets plus rt_Depth are re-applied before
//	the first hull draw (VK_RenderScope::Set early-outs on an identical set, so it
//	is free while the scope is open; vk_submit_dispatch from the fluid sim can have
//	closed it and invalidated RCache's RT cache, which this then reopens with LOAD).
//	Bound lazily - frames with nothing to query touch no render state at all.
void CRenderTarget::phase_occq()
{
	//	SVP/scope frames never issue or flip state (the caller already skips them;
	//	re-stated so the function is safe on its own). m_accum_ready: accum_init -
	//	which builds g_accum_mask and the hull buffers - runs lazily inside
	//	phase_accumulate, AFTER this, so until it has run every light stays visible.
	if (!r__vk_light_occq || !Valid() || !m_accum_ready || RImplementation.m_svp_frame)
		return;
	if (!HWVK.OccqAvailable() || !FrameLoopVK.m_frame_valid)
		return;
	const VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd || !rt_Depth || !rt_Position || !rt_Color || !rt_Heat || !rt_MotionVectors)
		return;

	const u32 frame = Device.dwFrame;
	const CEnvDescriptorMixer* fog_env =
	    (g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
	    ? g_pGamePersistent->Environment().CurrentEnv : nullptr;

	//	light_vis.cpp:38-46 verbatim.
	float safe_area = VIEWPORT_NEAR;
	{
		const float a0 = deg2rad(Device.fFOV * Device.fASPECT * 0.5f);
		const float a1 = deg2rad(Device.fFOV * 0.5f);
		const float x0 = VIEWPORT_NEAR / _cos(a0);
		const float x1 = VIEWPORT_NEAR / _cos(a1);
		const float c = _sqrt(x0 * x0 + x1 * x1);
		safe_area = _max(_max(VIEWPORT_NEAR, _max(x0, x1)), c);
	}

	//	4A-3 camera frustum, built exactly as phase_accumulate builds it.
	CFrustum point_cull_cam;
	const bool point_cull_apply = 0 != r__vk_point_face_cull;
	if (point_cull_apply)
		point_cull_cam.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB | FRUSTUM_P_FAR);

	bool bound = false;
	bool scope_ok = true;
	const Fvector no_roll = {0.f, 0.f, 0.f};

	for (CLight_R5* L : RImplementation.v_all_lights)
	{
		if (!L->get_active())
			continue;
		const IRender_Light::LT type = L->get_type();
		if (type != IRender_Light::POINT && type != IRender_Light::SPOT)
			continue;
		//	HUD lights: position still in HUD space here (see above). R4 also keeps
		//	them visible unconditionally. No counter: nothing of theirs is tested.
		if (L->get_hud_mode() || !L->get_occq_mode())
			continue;

		const bool is_spot = IRender_Light::SPOT == type;
		//	The exact shadowed condition of phase_accumulate's two branches.
		const bool shadowed = is_spot ? (m_spot_smap_ok && L->is_shadowing())
		                              : (m_point_smap_ok && L->is_shadowing() && !r__vk_point_unshadowed);
		if (!shadowed)
			continue; // R4 R2FLAG_EXP_DONT_TEST_UNSHADOWED: unshadowed lights are never tested
		const u32 nfaces = is_spot ? 1u : 6u;

		//	Staleness reset, before any cull below can make this light skip testing.
		for (u32 f = 0; f < nfaces; ++f)
		{
			CLight_R5::OccqFace& st = L->occq_face(f);
			if (!st.visible && frame - st.last_result_frame > R5_OCCQ_STALE_FRAMES)
			{
				st.visible = true;
				st.inv_streak = 0;
				st.frame2test = frame;
				st.last_result_frame = frame;
				if (RenderDebug::Enabled())
					++g_occq_pop_resets;
			}
		}

		//	phase_accumulate's cheap rejects, same order. LOD is implied by
		//	is_shadowing() above.
		if (!RImplementation.light_visible_from_sectors(L))
			continue;
		if (!fog_env)
			continue; // phase_accumulate fails closed without an environment
		{
			Fvector fog_sphere_P;
			float fog_sphere_R;
			L->registration_sphere(fog_sphere_P, fog_sphere_R);
			if (Device.vCameraPosition.distance_to_sqr(fog_sphere_P) > _sqr(fog_env->fog_distance))
				continue;
		}
		Fvector posVS;
		Device.mView.transform_tiny(posVS, L->get_position());
		const float effectiveRange = L->get_range() * 0.95f;
		if (posVS.z + effectiveRange < 0.f)
			continue;
		if (r__vk_light_scissor)
		{
			Irect rect{};
			if (r5_light_scissor(posVS, effectiveRange, m_width, m_height, rect) &&
			    (rect.x2 <= rect.x1 || rect.y2 <= rect.y1))
				continue; // phase_accumulate's n_offscreen
		}

		//	Exempt: always visible, never queried.
		if (L->get_volumetric() || L->get_is_playerlight())
		{
			if (RenderDebug::Enabled())
				g_occq_faces_exempt += nfaces;
			continue;
		}

		const Fvector& posWS = L->get_position();
		for (u32 f = 0; f < nfaces && scope_ok; ++f)
		{
			//	4A-3: a face phase_accumulate camera-culls is never rendered. The light
			//	is non-volumetric and non-HUD here, i.e. cull-eligible.
			if (!is_spot && point_cull_apply && RImplementation.point_face_camera_culled(L, f, point_cull_cam))
				continue;
			if (RenderDebug::Enabled())
				++g_occq_faces_eligible;

			CLight_R5::OccqFace& st = L->occq_face(f);
			if (frame < st.frame2test)
				continue; // a test is scheduled for later: keep the old verdict

			Fvector sphere_P;
			float sphere_R;
			if (is_spot)
				r5_light_spatial_sphere(R5_LV_CONE, posWS, L->get_direction(), L->get_range(), L->get_cone(),
				                        sphere_P, sphere_R);
			else
				r5_light_spatial_sphere(R5_LV_SPHERE_PART, posWS, r5_lv_face_axis[f], L->get_range(), PI_DIV_2,
				                        sphere_P, sphere_R);
			//	light_vis.cpp:59.
			if (Device.vCameraPosition.distance_to(sphere_P) <= sphere_R * 1.01f + safe_area + sphere_R * 0.1f)
			{
				st.visible = true;
				st.inv_streak = 0;
				st.last_result_frame = frame;
				st.frame2test = frame + ::Random.randI(1, 3); // R4 delay_small_min/max
				continue;
			}

			if (!bound)
			{
				bound = true;
				//	The scope normally still holds the G-buffer set and this is a no-op
				//	re-bind. If a dispatch closed it, RCache's RT cache was
				//	invalidated by the dispatch; the explicit invalidate here makes
				//	the reopen unconditional even if that ever stops being true.
				if (!RenderScopeVK.IsOpen())
					RCache.invalidate_RT();
				RCache.set_RT(rt_Position->pRT, 0);
				RCache.set_RT(rt_Color->pRT, 1);
				RCache.set_RT(rt_Heat->pRT, 2);
				RCache.set_RT(rt_MotionVectors->pRT, 3);
				RCache.set_ZB(rt_Depth->pZRT);
				RCache.set_RT_apply();
				RCache.set_Scissor(nullptr, "r5_occq");
				scope_ok = RenderScopeVK.IsOpen() ? true : false;
				if (!scope_ok)
					break; // a hull drawn outside a scope would be dropped and read as hidden
			}

			Fmatrix volume;
			u32 shape;
			if (is_spot)
			{
				shape = R5_LV_CONE;
				r5_light_volume_xform(posWS, L->get_direction(), L->get_right(), L->get_range(), L->get_cone(),
				                      R5_LV_CONE, volume);
			}
			else
			{
				shape = R5_LV_SPHERE_PART;
				r5_light_volume_xform(posWS, r5_lv_face_axis[f], no_roll, L->get_range(), PI_DIV_2,
				                      R5_LV_SPHERE_PART, volume);
			}

			const u32 idx = HWVK.OccqBegin(cmd);
			if (R5_OCCQ_NONE == idx)
				continue; // slot full / no frame: no information, fail open
			r5_set_pass(g_accum_mask.state, g_accum_mask.ps, g_accum_mask.dbg, &g_accum_mask.table,
			            g_accum_mask.tex[0]);
			Fmatrix wvp;
			wvp.mul(Device.mFullTransform, volume);
			RCache.set_c(m_const_names.m_WVP, wvp);
			RCache.set_CullMode(CULL_CCW);
			RCache.set_Stencil(TRUE, D3DCMP_LESSEQUAL, 0x01, 0xff, 0x00);
			const u32 draws0 = DrawStatsVK.draws;
			r5_accum_draw_volume(g_accum_mask, shape);
			HWVK.OccqEnd(cmd, idx);
			if (DrawStatsVK.draws == draws0)
				HWVK.OccqCancel(idx); // PrepareDrawVK refused the draw: 0 samples would be a lie
			RImplementation.occq_record(idx, L, f);
			if (RenderDebug::Enabled())
				++g_occq_faces_queried;
			//	Re-arm now so the harvest latency does not re-query this face meanwhile.
			st.frame2test = (st.visible && 0 == st.inv_streak) ? frame + 3 : frame + 1;
		}
	}
}

//	Census: proves the six per-face transforms CRender::build_point_xform
//	produces are real and non-degenerate, without rendering anything - there is
//	nothing to render into rt_point_smap yet, no caster walk runs until. A
//	degenerate face (near >= far, or a zero-length axis slipping past the
//	near/far clamps already in build_point_xform) collapses CreateFromMatrix's
//	frustum to fewer than the full 6 planes; CFrustum::p_count is the same
//	field render_spot_smap's own caller trusts implicitly every frame. -dxdebug
//	only, 1/s throttle - the same discipline every other probe in this file
//	uses (r5_spot_shadow_probe's own comment).
static void r5_point_xform_census(CLight_R5* L)
{
	static u32 next_log = 0;
	if (!r5_throttled(next_log, 1000))
		return;
	u32 valid_faces = 0;
	for (u32 f = 0; f < 6; ++f)
	{
		Fmatrix xform;
		CFrustum F;
		Fvector center;
		float radius = 0.f;
		RImplementation.build_point_xform(L, f, xform, F, center, radius);
		if (F.p_count >= 6 && radius > 0.f)
			++valid_faces;
	}
	VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK point smap: range=%.1f faces=%u/6 valid, target=%s",
	    L->get_range(), valid_faces, RImplementation.Target->rt_point_smap[0] ? "ready" : "missing");
}

void CRenderTarget::phase_accumulate()
{
	if (!Valid() || !rt_Accumulator)
		return;

	//	Bind the accumulator as the sole colour target WITH the scene
	//	depth-stencil (rt_Depth). Not every draw in this phase is
	//	stencil-gated: the sun cascades, the local-light containment mask and
	//	the reflected/GI draw all call set_Stencil, while the local volumetric
	//	cones draw with STENCILENABLE FALSE (vol_spot_init's state) and rely on
	//	the depth TEST alone. Both halves read the same attachment, and a scope
	//	is its attachment set, so rt_Depth must be attached at every draw in
	//	this scope or one group loses its gate and the other its occlusion. It
	//	is not attached once and left alone: every site in phase_accumulate
	//	that redirects the colour target
	//	elsewhere (the spot and point shadow walks, the
	//	spot shadow probe, the volumetric cones) re-binds rt_Accumulator WITH
	//	rt_Depth afterwards. A colour-only restore at any of those sites
	//	silently turns off every stencil and depth test in the rest of the
	//	phase. The accumulate bodies never SAMPLE depth; they unpack view
	//	position from rt_Position via s_position.
	//
	//	Ahead of the readiness gate below, and opened immediately rather than
	//	left for the first light draw to open. The clear is a load op, so it
	//	only happens when the scope actually opens - and the scope only opened
	//	when a light survived the culls. A frame with no dynamic lights, or one
	//	that returns early because accumulation is disabled, then kept the
	//	PREVIOUS frame's lighting in rt_Accumulator, and scene_lit in
	//	phase_composite samples s_accumulator unconditionally (composite_init
	//	binds it whenever rt_Accumulator exists) - stale light painted onto
	//	unlit surfaces. R4 has no such coupling: CRenderTarget::phase_accumulator
	//	clears rt_Accumulator once per frame under its dwAccumulatorClearMark
	//	gate, from a call site that runs regardless of light count
	//	(r4_R_render.cpp, DEFER_SELF_ILLUM). This is that contract: on every
	//	frame the composite samples the accumulator, its content starts at zero.
	//	The scene depth-stencil is attached for the whole phase. The sun's
	//	cascade partition is a stencil test against the markers the G-buffer
	//	pass and the sun mask wrote, and its finer cascades depth-clip against
	//	the scene depth; a depth-less scope silently forces both tests off.
	//	The local lights need it for the same two reasons: their containment
	//	mask tests this depth and writes their marker into this stencil.
	//	Only the colour clear is armed, so depth and stencil LOAD - the markers
	//	the base pass and the sun left are exactly what the mask compares
	//	against.
	//	Same unconditional-clear contract as rt_Accumulator below, and for the
	//	identical reason: phase_volumetric_spot samples rt_vol_spot every
	//	frame it runs, regardless of whether any light actually drew a cone
	//	this frame, so a frame with zero volumetric lights must still read a
	//	zeroed buffer rather than the previous frame's cones. Opened ahead of
	//	the accumulate scope below, so the phase does not open rt_Accumulator,
	//	bounce to this target and reopen rt_Accumulator with the depth set.
	if (rt_vol_spot)
	{
		r5_set_single_RT(rt_vol_spot->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("vol spot", 0.f);
		RCache.set_RT_apply();
	}

	r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
	RenderScopeVK.ClearNextOpen("accumulate", 0.f);
	RCache.set_RT_apply();
	m_accum_cleared_frame = TRUE; // R4's dwAccumulatorClearMark: this frame's clear is armed
	//	R4's phase_accumulator does this in the same place, for the same
	//	reason: the stencil was cleared with the depth buffer at frame start,
	//	so the per-light marker sequence restarts from its first value here.
	r5_accum_marker_reset(m_light_marker);

	if (!m_accum_ready)
	{
		//	Latched like SSAO and metering: a failed init must not retry -
		//	each retry recreated both accumulation shaders, once per frame.
		//	The scope above is already open and cleared by the time either of
		//	these returns, which is the whole point of doing it first.
		if (m_accum_failed)
			return;
		m_accum_ready = accum_init();
		if (!m_accum_ready)
		{
			m_accum_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK accum: setup failed, dynamic lights disabled");
			return;
		}
	}

	//	Volumetric cones are best-effort, not fatal: unlike m_accum_failed
	//	above, a setup failure here does not return - surface lighting keeps
	//	working, only the cones are missing. See vol_spot_init's own comment.
	if (!m_vol_spot_ready && !m_vol_spot_failed)
	{
		m_vol_spot_ready = vol_spot_init();
		if (!m_vol_spot_ready)
		{
			m_vol_spot_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK vol spot: setup failed, volumetric cones disabled");
		}
	}
	//	pfx_volumetric_mode can change live, so this is asked for every frame and
	//	built the first time it is 1. Best-effort like the cones above: the mode
	//	is a cvar the .peak volumetrics mod sets, and its pixel pair ships with
	//	that mod, so a missing pair is a reported fallback to the slice pass, not
	//	an error.
	if (1 == ps_pfx_volumetric_mode && m_vol_spot_ready && !m_vol_lv_ready && !m_vol_lv_failed)
	{
		m_vol_lv_ready = vol_lv_init();
		if (!m_vol_lv_ready)
		{
			m_vol_lv_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "pfx_volumetric_mode 1 requested - r3\\pfx_volumetric_light is unavailable or failed to "
			    "build (the .peak volumetrics mod provides it), lights keep accumulating through the "
			    "standard volumetric path");
		}
	}

	//	FIRST writer into the freshly cleared accumulator. The mounted sun
	//	element carries no blend and replaces what it finds, so every local
	//	light below has to come after it.
	sun_accum();

	//	Device.mView/mProject read here are the SAME bytes R4 reads at its own
	//	accum entry (r4_rendertarget_accum_spot.cpp; accum_point.cpp;
	//	accum_reflected.cpp, all `RCache.set_xform_view(Device.mView)` etc.) -
	//	both renderers read them after CCameraManager::ApplyDevice and
	//	device.cpp's once-per-frame Matrices block have already run, and
	//	nothing writes Device.mView again before or during CRender::Render().
	//	No camera-frame split between scene and lights exists here; verified
	//	against r4_R_render.cpp and r4_rendertarget_phase_scene.cpp (R4's scene
	//	pass never rebinds view/project itself, relying on RCache's own
	//	SetCacheXform cache from device.cpp instead - byte-identical to the
	//	value read here either way). Per-light view-space transforms below
	//	(posVS/dirVS) use the same Device.mView directly (r5.cpp's D1 notes
	//	have the full chain); the spot/point cookie and shadow projection
	//	(build_spot_xform, r5.cpp) is built from the LIGHT's own live
	//	position/direction, never from Device.mView, matching R4's own always-
	//	current unshadowed arm (see this file's comment below).
	//	c_proj/m_inv_view are TABLE-RELATIVE constants:
	//	RCache.set_c(LPCSTR,...) resolves the name against whichever ctable is
	//	CURRENTLY BOUND and either no-ops or writes into a foreign table
	//	otherwise. Nothing has bound an accumulation table yet at this point in
	//	the function - only set_VS above has run - so an upload HERE would
	//	stage into whatever table the PREVIOUS frame's last r5_set_pass left
	//	bound, never this frame's own R5AccumPass table or g_vol_spot_table.
	//	Retired: r5_set_accum_recon_constants uploads both from the local
	//	computed below, right after each of this loop's own r5_set_pass calls,
	//	matching R4's own order - RCache.set_Element binds the table FIRST,
	//	per-light constants follow. Device.mView does not change across this
	//	loop (see the D1 note above), so one inverse here is correct for every
	//	light.
	Fmatrix inv_view;
	inv_view.invert(Device.mView);

	//	N_behind is the coarse z-reject that predates the scissor bound;
	//	n_offscreen is the bound's OWN empty-rect skip. Reporting the two as a
	//	single number made a missing-light report unattributable - the whole
	//	point of the census is to say which mechanism dropped a light. looked
	//	for a fourth reject here - R4's per-light occlusion-query visibility
	//	test (light::vis_prepare()/vis_update(), xrRender/light_vis.cpp) - and
	//	did not add one. That test owns a raw D3D `ID3DQuery*` with no Vulkan
	//	port anywhere in this tree, is skipped by R4 itself for every
	//	unshadowed light by default (R2FLAG_EXP_DONT_TEST_UNSHADOWED,
	//	xrRender_console.cpp), and where it does run is provably redundant with
	//	the per-pixel att<=0 reject g_AccumPointPS/g_AccumSpotPS already carry
	//	below - see CLight_R5::m_hom's comment (r5.h) for the full chain and
	//	why the actual bleed-through-walls fix (R4's sector-limited shadow-map
	//	content gather, light::export_ -> lights_render.cpp) is a later stage,
	//	not this. No counter added: there is no reject to count.
	u32 n_point = 0, n_spot = 0, n_shadowing = 0, n_behind = 0, n_bounded = 0, n_offscreen = 0;
	//	4A-3: camera frustum the six-face loop below tests each point-light face's
	//	wedge box against (CRender::point_face_camera_culled). Built HERE, from the
	//	current frame's Device.mFullTransform - the matrix r5_accum_set_volume_xform
	//	projects every wedge hull with - not from the once-per-frame ViewBase, with
	//	LRTB + far and NO near plane so a light straddling or behind the camera never
	//	pops. point_cull_apply = the cvar; point_cull_probe additionally runs the test
	//	under -dxdebug with the cvar off, purely so the census can report the would-
	//	cull rate. With both false (cvar 0, no -dxdebug) nothing here executes.
	CFrustum point_cull_cam;
	const bool point_cull_apply = 0 != r__vk_point_face_cull;
	const bool point_cull_probe = point_cull_apply || RenderDebug::Enabled();
	if (point_cull_probe)
		point_cull_cam.CreateFromMatrix(Device.mFullTransform, FRUSTUM_P_LRTB | FRUSTUM_P_FAR);
	//	RETIRED the ranking pre-pass that used to live here: a fixed-size
	//	smap_slots[] pick-top-N insertion sort (volumetric first, then longest-
	//	waited/nearest), feeding an smap_slot_granted(L) gate the render loop
	//	below tested before spending a depth walk on any shadowing spot, plus a
	//	spot_track_assign(L) lambda that handed out/evicted persistent
	//	m_spot_smap_track slots for the losers' stale-reuse fallback. None of
	//	it is needed any more: every shadowing spot below gets its own fresh
	//	render this frame, so there is nothing left to rank, grant, or evict.
	//	See r5.h's retirement note (on the deleted
	//	R5_SPOT_SMAP_MAX_LIGHTS/_TRACK_LIGHTS/_ROTATION defines) for the two
	//	shipped bugs this pre-pass used to guard against and why both are moot
	//	now.

	//	RETIRED the point-owner pre-pass that used to live here: a nearest-wins
	//	single-owner pick (point_smap_owner) over every shadowing POINT light,
	//	gating rt_point_smap[6]'s one physical six-face set to whichever point
	//	light was closest to the camera this frame - the same reasoning spot's
	//	now-deleted ranking pre-pass used (r5.h's retirement note), just with
	//	one winner instead of a top-N pool. Not needed any more: every
	//	shadowing point light below gets its own turn at rt_point_smap[6] (see
	//	point_shadow_active at its use site), the same reused-serially-per-
	//	light storage decision made for spot's rt_spot_smap, so there
	//	is no ownership left to pick. The pre-pass's own behind-
	//	camera/offscreen pre-culls are gone with it for the identical reason
	//	spot's were: a light that would strand a SHARED slot by getting culled
	//	after winning it no longer matters once every light's render-and-
	//	consume happens inside its own loop iteration - the main loop's
	//	existing n_behind/n_offscreen culls (above) already gate every point
	//	light before it ever reaches point_shadow_active, exactly mirroring
	//	spot's own structure.

	//	See the tracking inside the loop for why these exist.
	float dbg_widest_range = 0.f, dbg_widest_cone = 0.f;
	float dbg_nearest_dist = 1e9f, dbg_nearest_range = 0.f, dbg_nearest_cone = 0.f;
	BOOL dbg_widest_spot = FALSE, dbg_nearest_spot = FALSE;
	//	Per-light spot shadow census: how many shadowing spots actually got a
	//	fresh depth pass this frame. retired the cap (r5.h's retirement note) -
	//	every spot light that reaches this point in the loop (i.e. survived the
	//	n_behind/n_offscreen culls above) renders, so n_smap_rendered is simply
	//	the spot-only share of n_shadowing; there is no remaining per-light
	//	drop or stale-reuse condition to count (n_smap_reused/n_smap_dropped
	//	are gone with the ranking that produced them - the only way a shadowing
	//	spot skips a render now is !m_spot_smap_ok, a whole-subsystem init
	//	failure already reported separately at startup, not a per-light outcome
	//	worth a counter).
	u32 n_smap_rendered = 0, n_smap_considered = 0, n_smap_draws = 0;
	//	Admission: how many shadow-requesting lights (spot lights whole, point
	//	lights per-face) were dropped outright on a confirmed zero-caster
	//	capture - see render_spot_smap/render_point_smap's own admission
	//	comment (r5.cpp) for the full R4 re-derivation this counts against.
	//	No "degraded to unshadowed" counterpart exists any more: a required
	//	local map's own production never self-truncates, and a genuine
	//	allocation failure during one is a Debug.do_exit, not a silent
	//	admission outcome.
	u32 n_dropped_zero_caster = 0;
	//	Parity residual: how many lights the full admission drop below
	//	(r__dsgraph_render.cpp's gate, ported) removed from the frame entirely
	//	- see that call site's own comment for why this is a DIFFERENT count
	//	from n_shadowing.
	u32 n_lod_dropped = 0;
	//	Per-light census, -dxdebug only, throttled to one burst every 5 s -
	//	names WHICH lights rendered this frame, since the aggregate count
	//	alone cannot single out the torch from a wall lamp. Pointer is the
	//	identity key; position tells a stationary lamp from the moving
	//	headlamp across bursts.
	static u32 rank_census_logged = 0;
	const bool rank_census = RenderDebug::Enabled() && r5_throttled(rank_census_logged, 5000);
	//	One row per spot light rendered this frame, up to
	//	R5_SPOT_SMAP_CENSUS_ROWS - the per-light CPU/ring/caster breakdown the
	//	original three-light-loss investigation needed. Fixed at the same 8
	//	VK_SpotSmapSlotName's own table caps at (vkRenderTarget.cpp) - a
	//	diagnostic table bound, NOT a rendering cap: a 9th-and-later shadowing
	//	spot in one frame still renders and accumulates fully, it just has no
	//	dedicated named GPU row or CPU/ ring breakdown row in this on-demand
	//	instrumentation. Row index is the same 0-based render-order ordinal
	//	VK_SpotSmapSlotName keys the GPU row by, captured below as census_slot
	//	= n_smap_rendered BEFORE that counter's own increment.
	static constexpr u32 R5_SPOT_SMAP_CENSUS_ROWS = 8;
	struct R5_SpotSmapSlotCensus
	{
		u64 cpu_ticks = 0;
		u64 ring_bytes = 0;
		u32 static_considered = 0, static_draws = 0, static_ssa_rejected = 0;
		u32 dynamic_considered = 0, dynamic_draws = 0;
		BOOL detail_ran = FALSE;
	};
	R5_SpotSmapSlotCensus spot_smap_census[R5_SPOT_SMAP_CENSUS_ROWS] = {};
	//	How many spot lights actually drew a volumetric cone this frame -
	//	needs 'shadowed' (the same prerequisite as the shadow
	//	census above) and CLight_R5::get_volumetric.
	u32 n_vol_spot = 0;
	//	Real subset of n_vol_spot: incremented ONLY inside the shadowed-cone
	//	draw branch below (is_spot && shadowed), never in the gate-passed-
	//	but-neither-branch-fired fallthrough n_vol_spot also counts - see
	//	that branch's own increment site for why this is a true subset,
	//	safe to subtract from n_vol_spot for a real degraded count.
	u32 n_vol_spot_shadowed_draws = 0;
	//	Breakdown of the volumetric-cone gate below (L->is_shadowing() &&
	//	m_vol_spot_ready && L->get_volumetric() &&
	//	ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS)) - n_vol_spot alone says
	//	how many cones drew, not which term dropped the rest.
	u32 n_vol_considered = 0, n_vol_shadowed = 0, n_vol_capable = 0;
	//	Point-volumetric-shadow parity: same shape as the spot counters above,
	//	minus a pre-draw 'shadowed' GATE term (neither light type's cone DRAW
	//	gate reads 'shadowed' - see the gate's own comment at the call site for
	//	why spot dropped it too) but WITH a post-draw shadowed-SAMPLE term
	//	point now genuinely has: n_vol_point_shadowed counts cones whose per-
	//	face point shadow maps (/rt_point_smap[6]) actually drove the march's
	//	spot_shadow() term, as opposed to the degraded unshadowed fallback.
	u32 n_vol_point = 0, n_vol_point_considered = 0, n_vol_point_capable = 0, n_vol_point_shadowed = 0;
	//	Colour-clear consumptions so far this frame. The accumulator and
	//	volumetric clears above have already been consumed; the light loop
	//	must add ZERO. Any additional clear means a clear armed elsewhere was
	//	consumed by a scope reopened inside the loop, discarding every light
	//	accumulated up to that point. That is invisible from the light counters,
	//	which report draws issued rather than draws retained.
	const u32 clears_before_loop = RenderScopeVK.ColorClearOpens();
	//	Light draws that landed somewhere other than rt_Accumulator - see the
	//	check at the surface Render() call.
	u32 n_wrong_rt = 0;
	//	Reflected/GI samples actually drawn this frame - R4's own census line
	//	has no direct counterpart (its overlay never broke reflected out
	//	separately either), so this is a new counter for a new capability,
	//	printed below as its own line per the acceptance contract.
	u32 n_gi_reflected = 0;
	//	R4's fog-distance reject (Light_DB.cpp add_light) - a light beyond
	//	the environment's fog distance never reaches export_() on R4 and so
	//	never accumulates. Counted here, not folded into n_lod_dropped: a
	//	different R4 gate, a different rejection reason.
	u32 n_fog_rejected = 0;
	//	B2-2: null env alone, separate from n_fog_rejected - exposes the
	//	null-env path for a future fail-open/fail-closed decision without
	//	changing today's fail-closed policy (every light is still rejected
	//	below when fog_env is null).
	u32 n_fog_env_null = 0;
	//	Squared, same units as the compare below, and -1 when the gate saw no
	//	candidate at all so the census can print n/a instead of a false 0 m.
	float f_fog_farthest_sq = -1.f;
	//	How many lights actually REACHED the fog compare, so a zero drop can
	//	be read against a real denominator rather than an assumed one.
	u32 n_fog_candidates = 0;
	//	R4 reads CurrentEnv unguarded in that same gate and would crash
	//	without one; R5 fails CLOSED instead, same shape as
	//	UpdateStaticLightFeed's identical guard (r5.cpp) - no environment
	//	means this gate rejects every light it sees this frame, never admits
	//	every distance.
	const CEnvDescriptorMixer* fog_env =
	    (g_pGamePersistent && g_pGamePersistent->Environment().CurrentEnv)
	    ? g_pGamePersistent->Environment().CurrentEnv : nullptr;
	//	R4's OTHER admission-line term (this block's own comment above the
	//	get_LOD() gate) - counted separately from n_lod_dropped, the same
	//	reason n_fog_rejected stays separate from both: a different R4
	//	rejection reason, not the same gate.
	u32 n_sector_rejected = 0;
	//	Population that reached and PASSED the sector gate, so a zero
	//	rejection count can be read against a real denominator rather than
	//	an assumed one - same discipline as n_fog_candidates above.
	u32 n_sector_admitted = 0;
	//	B2-1's five-branch census (r5_sectors.cpp) is frame-scoped like the
	//	counters above, but lives in a different translation unit - reset
	//	here explicitly rather than relying on a local declaration.
	g_sector_admission_trivial = 0;
	g_sector_admission_seed_unresolved = 0;
	g_sector_admission_walk_empty = 0;
	g_sector_admission_visible = 0;
	g_sector_admission_not_visible = 0;

	for (CLight_R5* L : RImplementation.v_all_lights)
	{
		if (!L->get_active())
			continue;

		const IRender_Light::LT type = L->get_type();
		if (type != IRender_Light::POINT && type != IRender_Light::SPOT)
			continue;

		//	Parity residual (r5.h's is_shadowing() comment): R4's admission
		//	gate (r__dsgraph_render.cpp, `L->get_LOD() > ps_r2_shadow_lod_min
		//	&& L->has_light_visible_from_sectors(*this)`) drops a rejected
		//	light from RImplementation.Lights ENTIRELY, before it is ever
		//	classified shadowed/unshadowed - it casts no shadow AND contributes
		//	no unshadowed light either. This block is only the get_LOD() half
		//	of that AND; the has_light_visible_from_sectors half is the
		//	separate CRender::light_visible_from_sectors gate immediately
		//	below (r5_sectors.cpp), counted on its own rather than folded in
		//	here.
		//	get_LOD() short-circuits to 1.f for a non-shadow-casting light
		//	(r5.h), and ps_r2_shadow_lod_min's range is [0,1] with a 0.02
		//	default - so with any ordinary cvar value this test can only ever
		//	reject a light with its own shadow flag set, exactly mirroring R4
		//	(light::get_LOD(), light.cpp, has the identical `if
		//	(!flags.bShadow) return 1` short- circuit). get_shadow() (r5.h),
		//	not is_shadowing(), is the term to read here: is_shadowing() also
		//	folds g_r5_noshadows, but R4's own -noshadows/-r4_dev suppression
		//	clears flags.bShadow at LOAD time, which makes get_LOD() return 1
		//	unconditionally for every light and so makes THIS gate a no-op
		//	under -noshadows too - folding g_r5_noshadows into the term below
		//	as well keeps that no-op behaviour instead of starting to drop
		//	lights -noshadows never would on R4.
		if (L->get_shadow() && !g_r5_noshadows && L->get_LOD() <= ps_r2_shadow_lod_min)
		{
			++n_lod_dropped;
			continue;
		}

		//	R4's has_light_visible_from_sectors half of the same admission
		//	line the get_LOD() gate above ports - ported as
		//	CRender::light_visible_from_sectors (r5_sectors.cpp); see that
		//	definition for the fail-open rules and the exact R4 citation.
		if (!RImplementation.light_visible_from_sectors(L))
		{
			++n_sector_rejected;
			continue;
		}
		++n_sector_admitted;

		//	R4's fog-distance reject (Light_DB.cpp add_light), metered from
		//	this light's own registration-sphere centre exactly as that gate
		//	is - a cone's enclosing sphere can sit a whole radius down the
		//	beam from the light, so metering from raw position rejects a
		//	spot dozens of metres too early or too late.
		if (!fog_env)
		{
			++n_fog_rejected;
			++n_fog_env_null;
			continue;
		}
		{
			Fvector fog_sphere_P;
			float fog_sphere_R;
			L->registration_sphere(fog_sphere_P, fog_sphere_R);
			const float fog_dist_sq = Device.vCameraPosition.distance_to_sqr(fog_sphere_P);
			++n_fog_candidates;
			//	Farthest candidate the gate actually SAW, admitted or not, so
			//	a zero rejection count can be told apart from a gate that
			//	never fires: a run whose farthest light sits well inside
			//	fog_distance proves nothing about the comparison itself.
			if (fog_dist_sq > f_fog_farthest_sq)
				f_fog_farthest_sq = fog_dist_sq;
			if (fog_dist_sq > _sqr(fog_env->fog_distance))
			{
				++n_fog_rejected;
				continue;
			}
		}

		//	Transform position and direction into view space, exactly
		//	as R4 does in accum_point (r4_rendertarget_accum_point.cpp)
		//	and accum_spot. The shader works in view-space coordinates.
		Fvector posVS, dirVS;
		Device.mView.transform_tiny(posVS, L->get_position());
		const float effectiveRange = L->get_range() * 0.95f;
		const float invRangeSq = 1.f / (effectiveRange * effectiveRange);

		//	Widest and nearest light of the frame, for the census below. A
		//	light that floods the whole screen does it by having an enormous
		//	range (att = saturate(1 - distSq*invRangeSq) never falls off) or,
		//	for a spot, a cone wide enough that cone_falloff saturates - and
		//	neither is visible from the counters, which only say a light was
		//	DRAWN. Tracked here because this is the one place both values are
		//	in hand before any reject runs.
		if (effectiveRange > dbg_widest_range)
		{
			dbg_widest_range = effectiveRange;
			dbg_widest_spot = (type == IRender_Light::SPOT);
			dbg_widest_cone = L->get_cone();
		}
		//	The torch rides the camera, so 'nearest' finds it without needing
		//	any way to identify it.
		const float dbg_d = posVS.magnitude();
		if (dbg_d < dbg_nearest_dist)
		{
			dbg_nearest_dist = dbg_d;
			dbg_nearest_range = effectiveRange;
			dbg_nearest_spot = (type == IRender_Light::SPOT);
			dbg_nearest_cone = L->get_cone();
		}

		//	Point check: is the light sphere visible at all? If the
		//	sphere centre is behind the camera and farther than its
		//	radius, no pixel will be lit. This is a coarse reject: the
		//	shader still does per-pixel range checks on every fragment.
		//	R4 has a dsgraph Bounds check (r4.h) that R5 lacks;
		//	this one-line gate catches most offscreen lights at low
		//	cost.
		if (posVS.z + effectiveRange < 0.f)
		{
			++n_behind;
			continue;
		}

		//	Bound the draw to the light's screen rect. R4 gets this from a
		//	stencil volume; under Vulkan one dynamic-state call buys the same
		//	saving, because the scissor is already dynamic on every pipeline.
		//	An empty rect means the sphere projected to nothing on screen - the
		//	fine half of the coarse z-reject above.
		//	Root cause: `rect` used to be read back downstream (the smap-walk
		//	and vol-spot RT restores below) by re-testing its OWN fields
		//	(`rect.x2 > rect.x1 && rect.y2 > rect.y1`) as a proxy for "did
		//	r5_light_scissor populate this". That proxy is wrong whenever
		//	r5_light_scissor took an early-return branch (eye inside the
		//	sphere, silhouette crossing the near plane, an unbounded axis) or
		//	r__vk_light_scissor was off: `rect` was never written, so the
		//	downstream reads were reading uninitialised stack memory - the SAME
		//	memory the surrounding float locals (posVS, dirVS, light_vp) had
		//	just occupied, so it decoded back as plausible small floats instead
		//	of visibly-wrong garbage. Whether the leftover bit pattern happened
		//	to satisfy the x2>x1/y2>y1 test decided whether that light's next
		//	draw got vkCmdSetScissor'd with float bits reinterpreted as a
		//	device-pixel rect. get_is_playerlight() (the headlamp) is usually
		//	the light closest to the eye, so it is the most likely to take the
		//	eye- inside-sphere early-out - which is why this leaned state-
		//	dependent rather than a steady per-frame count. Zero-init plus an
		//	explicit `have_rect` flag replaces the proxy with the real answer,
		//	so every downstream use is authoritative rather than inferred from
		//	bytes that may never have been written.
		Irect rect{};
		const BOOL have_rect =
		    r__vk_light_scissor && r5_light_scissor(posVS, effectiveRange, m_width, m_height, rect);
		if (have_rect)
		{
			if (rect.x2 <= rect.x1 || rect.y2 <= rect.y1)
			{
				++n_offscreen;
				continue;
			}
			RCache.set_Scissor(&rect, "r5_light_scissor");
			++n_bounded;
		}
		else
			RCache.set_Scissor(nullptr, "r5_light_scissor(none)");

		//	Count shadowing lights: they still accumulate unshadowed
		//	below, but the log reports the gap.
		if (L->is_shadowing())
			++n_shadowing;

		const BOOL is_spot = (type == IRender_Light::SPOT);
		//	Hoisted out of the is_spot block below so they still exist after it
		//	closes: the volumetric draw (after the common Render() call at the
		//	bottom of the loop) needs shadowed/light_vp/cos_half/ cone_inv for
		//	exactly the light the surface pass just used them for, not re-
		//	derived.
		BOOL shadowed = FALSE;
		//	Which of the three sites that write `shadowed` produced this
		//	frame's value, for the flip record far below. A string literal set
		//	where the decision is made, never re-derived at the record: when
		//	every gate input is identical across a flip, the site is the only
		//	thing left that can explain it. Ungated - one pointer store per
		//	light, and gating it on RenderDebug::Enabled() would make the first record
		//	after a console toggle report a stale site.
		LPCSTR shadowed_site = "gate_not_entered";
		//	R4 bForward_Shadows for this spot (render_spot_smap's own
		//	out_transluent comment, r5.h) - selects SE_L_TRANSLUENT at the
		//	accumulate pass pick below.
		BOOL spot_transluent = FALSE;
		//	Identity, not uninitialized: the unshadowed-no-cookie path never
		//	OVERWRITES this but still uploads it, and the shader gates every
		//	read on its own shadow/cookie enables, so the VALUE is never
		//	consumed on that path. Uploading uninitialized stack bytes would
		//	be UB and would put garbage floats in the constant ring.
		Fmatrix light_vp = Fidentity;
		float cos_half = 1.f, cone_inv = 0.f;
		//	Commit 2: the point branch below issues its OWN per-face draw for
		//	every rendered face, and its own per-draw rt_Accumulator landing
		//	check with them. This flag tells the single shared check below the
		//	if/else to skip itself when that loop already ran one per face.
		BOOL point_faces_checked = FALSE;
		//	Point-volumetric-shadow parity: hoisted out of the point branch
		//	below for the same reason shadowed/light_vp/cos_half/cone_inv
		//	above are - the shared volumetric draw after the branch needs
		//	this SAME light's own per-face point shadow state (which faces
		//	actually rendered this frame, and their build_point_xform
		//	matrices) to shadow its cone, not a freshly-zeroed default.
		BOOL point_shadow_active = FALSE;
		Fmatrix face_xform[6];
		BOOL face_rendered[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
		//	Admission: per-face analogue of the spot admission below - R4
		//	admits each OMNIPART sub-light (this face's own equivalent)
		//	independently, see render_point_smap's own comment (r5.cpp) for the
		//	full citation. face_admitted FALSE drops this face's draw entirely
		//	(confirmed zero caster, non-volumetric - its wedge goes dark this
		//	frame, matching R4). No degraded/truncated counterpart exists any
		//	more: this face's own map never self-truncates, and a genuine
		//	allocation failure during its production is a Debug.do_exit
		//	(render_point_smap's own comment), not a state this loop observes.
		BOOL face_admitted[6] = {TRUE, TRUE, TRUE, TRUE, TRUE, TRUE};
		//	R4 bForward_Shadows for this face (render_point_smap's own
		//	out_transluent comment, r5.h) - selects SE_L_TRANSLUENT at the
		//	per-face accumulate draw below instead of SE_L_NORMAL/FULLSIZE.
		BOOL face_transluent[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
		//	Set by the accumulate loop below for each face that actually ISSUED
		//	its wedge draw. R4 fires render_indirect once per child it
		//	accumulates and never for a child it dropped, so this - not
		//	face_rendered, which only says the capture ran - is the per-face GI
		//	draw list.
		BOOL face_accumulated[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
		bool point_any_face = false;
		//	4A-3: faces the camera cull skipped this light (never submitted to
		//	render_point_smap, so face_rendered stays FALSE for them) and the
		//	whole-light verdict. Kept apart from failed faces - a face whose
		//	render_point_smap call returned rendered == FALSE - because the two
		//	mean opposite things for the degrade guard below.
		BOOL face_cam_culled[6] = {FALSE, FALSE, FALSE, FALSE, FALSE, FALSE};
		BOOL point_light_all_culled = FALSE;
		if (is_spot)
		{
			Device.mView.transform_dir(dirVS, L->get_direction());
			dirVS.normalize_safe();
			const float half_cone = L->get_cone() * 0.5f;
			cos_half = cosf(half_cone);
			//	Fixed smoothstep band outside the cone. R4 uses a
			//	spot texture; this approximates it.
			const float cos_falloff = cosf(half_cone * 1.05f);
			cone_inv = 1.f / (cos_half - cos_falloff + 1e-6f);

			//	Depth pass FIRST, before this light's own state/constants are
			//	set below: render_spot_smap draws level statics through a
			//	completely different pipeline and RT scope, so anything set
			//	here ahead of it would just be overwritten before this light's
			//	own RCache.Render ever sees it. RETIRED the ranking gate that
			//	used to sit here (smap_slot_granted(L), fed by the pre-pass
			//	above). History it guarded against, preserved: the ranking pool
			//	used to fill FIRST-COME in v_all_lights order, so the one light
			//	that actually needed a slot - the torch, the only light in the
			//	scene with get_volumetric() - could lose it to arbitrary
			//	neighbours, and because a volumetric cone required 'shadowed',
			//	the headlamp's beam appeared and vanished depending on what
			//	else was in view (the census caught it as "1 get_volumetric | 0
			//	cones drawn"). Moot now: every shadowing spot below renders, so
			//	there is no pool to lose a place in.
			if (L->is_shadowing() && !rt_spot_smap)
				Debug.do_exit("VK: required spot shadow map is unavailable.");
			//	4B-HWOCC-3 gate (r__vk_light_occq 1): a shadowed spot whose stored
			//	occlusion verdict is not visible renders neither its shadow map nor
			//	its accumulation - the same `continue` the zero-caster admission
			//	below takes, one step earlier so no caster walk is spent. Reached
			//	only for non-volumetric lights (light_occq_visible exempts
			//	volumetric, HUD and torch lights), so the volumetric cone that
			//	follows this branch can never be skipped by it; the zero-caster
			//	rule below is untouched. phase_occq still queries this spot next
			//	frame, which is how it un-hides.
			if (m_spot_smap_ok && L->is_shadowing() && !RImplementation.light_occq_visible(L, 0))
			{
				if (RenderDebug::Enabled())
				{
					++g_occq_gated_faces;
					++g_occq_gated_lights;
				}
				continue;
			}
			if (m_spot_smap_ok && L->is_shadowing())
			{
				R5_PHASE(R5P_smap_spot);
				//	No scissor during the shadow walk - it is a light-space
				//	depth pass over the WHOLE spot-smap target, not a
				//	screen-space one, and the rect above still describes
				//	THIS light's screen bound for the accumulate draw below.
				RCache.set_Scissor(nullptr, "r5_light_scissor(smap walk)");
				u32 c = 0, d = 0;
				BOOL any_casters = FALSE, transluent = FALSE;
				//	This light's own render-order ordinal, 0-based, captured
				//	BEFORE n_smap_rendered's own increment below - the row
				//	every per-light number in this block is keyed by, including
				//	the GPU row SetPassName arms just below. All of it
				//	-dxdebug-gated per the instrumentation's own scope: a
				//	release frame pays none of it, not even the QPC/ring reads.
				//	no more separate physical-slot index - rt_spot_smap is a
				//	single target now, so census_slot (render order) is the
				//	only index this block needs.
				const u32 census_slot = n_smap_rendered;
				u64 census_t0 = 0, census_ring0 = 0;
				if (RenderDebug::Enabled())
				{
					census_t0 = CPU::QPC();
					census_ring0 = u64(ConstantRingVK.cursor);
					if (census_slot < R5_SPOT_SMAP_CENSUS_ROWS)
						RenderScopeVK.SetPassName(VK_SpotSmapSlotName(census_slot));
				}
				RImplementation.render_spot_smap(L, light_vp, c, d, any_casters, transluent);
				spot_transluent = transluent;
				n_smap_considered += c;
				n_smap_draws += d;
				shadowed = TRUE;
				shadowed_site = "smap_rendered";
				++n_smap_rendered;
				//	4B-HWOCC-2 census, from the RAW stored verdict (light_occq_state_visible,
				//	so it works in mode 2 and ignores exemptions): R counts every shadowed
				//	face rendered here, W those whose verdict says not visible. See
				//	g_occq_* (r5.cpp).
				if (RenderDebug::Enabled() && r__vk_light_occq)
				{
					++g_occq_shadowed_rendered;
					if (!RImplementation.light_occq_state_visible(L, 0))
						++g_occq_would_hide;
				}
				if (rank_census)
					VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK spot rank: L=%p pos=(%.1f,%.1f,%.1f) vol=%d RENDERED (uncapped)",
					    L, VPUSH(L->get_position()), L->get_volumetric() ? 1 : 0);

				//	Render_spot_smap's own scope replaced this one - reopen it
				//	exactly as the top of this function did, LOADING rather
				//	than clearing (phase_scene_begin's contract: every later
				//	switch inside a phase loads), so every light accumulated
				//	earlier in this loop survives.
				//	The scene depth-stencil comes back with it: the mask passes
				//	that confine this light read that depth and write their
				//	marker into that stencil.
				r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
				RCache.set_RT_apply();
				if (have_rect)
					RCache.set_Scissor(&rect, "r5_light_scissor(smap restore)");
				//	And the VERTEX shader, which the caster walk replaced with a
				//	static-geometry one through RCache.set_Element. This function
				//	binds g_comp_vs ONCE before the light loop and r5_set_pass
				//	sets only the pixel shader, so without this restore every
				//	light after the first shadowed one ran its full-screen
				//	triangle through a VS expecting real vertex input and
				//	rasterised nothing. Such a light still counts as drawn
				//	everywhere it is measured - correct target, correct blend, no
				//	clear, no validation error - which is why the census read
				//	healthy while rt_Accumulator went dark, and why the survivors
				//	were exactly the lights enumerated ahead of the first
				//	shadowed spot.

				//	dxdebug only, throttled to ~1/s: see r5_spot_shadow_probe's
				//	own comment (above r5_set_scene_shadow_constants) for what
				//	this settles. rt_spot_smap is back in
				//	SHADER_READ_ONLY_OPTIMAL at this point - the reopen above
				//	just closed the depth-write scope that held it.
				if (RenderDebug::Enabled())
				{
					static u32 next_probe = 0;
					if (r5_throttled(next_probe, 1000))
					{
						VkImage smap_img = (VkImage)rt_spot_smap->pTexture->surface_get_raw();
						const VkImageAspectFlags smap_aspect =
							RenderTargetsVK.AspectOf((VkImageView)rt_spot_smap->pZRT);
						//	N_smap_rendered/c/d: THIS light's own ordinal and
						//	caster counts, not the frame-wide
						//	n_smap_considered/n_smap_draws - see
						//	r5_spot_shadow_probe's comment for why that
						//	distinction matters here. Cycle which slot gets
						//	measured. The throttle fires once a second and the
						//	FIRST shadowed light reaches it every time, so a
						//	single static target meant only slot #1 was ever
						//	sampled - and slot #1 is the head-mounted torch,
						//	the light least likely to be embedded in geometry.
						//	Lights 2 and 3 were invisible to this instrument
						//	while being the only candidates a composite-time
						//	map view ever showed as near-filled. One buffer, so
						//	one light per tick, rotating.
						static u32 stat_turn = 0;
						//	rt_spot_smap's real bound size, not a flat 1024 -
						//	the bucket cache (ensure_spot_smap_size's own
						//	comment) means the bound target can now
						//	legitimately be 768/1024/1280/1536, and a flat 1024
						//	readback against a 768 image is exactly the
						//	vkCmdCopyImageToBuffer OOB the validation layer
						//	caught (imageOffset.x 0 + extent.width 1024 >
						//	subresource width 768, VUID-vkCmdCopyImageToBuffer-
						//	imageSubresource -07971).
						const u32 smap_px = rt_spot_smap->dwWidth;
						if (n_smap_rendered == (stat_turn % R5_SPOT_SMAP_CENSUS_ROWS) + 1)
						{
							r5_spot_map_stats(L, smap_img, smap_aspect, smap_px, n_smap_rendered, d);
							++stat_turn;
						}
						r5_spot_shadow_probe(L, light_vp, smap_img, smap_aspect, smap_px, 0, n_smap_rendered, c, d); // near
						r5_spot_shadow_probe(L, light_vp, smap_img, smap_aspect, smap_px, 1, n_smap_rendered, c, d); // far
					}

					//	The probes record their readback OUTSIDE any rendering scope -
					//	barriers are illegal inside one - and leave it CLOSED. Nothing
					//	between here and this light's accumulation draw changes a render
					//	target, so without this re-open that draw reaches the backend with
					//	no scope and is silently skipped (vkDraw.cpp reports it once as
					//	"draw reached the backend with no rendering scope open"), and the
					//	light contributes nothing for that frame.
					//	That is an INSTRUMENT-induced flicker: once per probe interval, on
					//	whichever light the probe sampled, visible only under -dxdebug. It
					//	cost a long hunt precisely because the diagnostic was the defect,
					//	so every measurement taken to find it also caused it.
					//	invalidate_RT first: the targets here are the SAME ones already
					//	staged, so set_RT raises no change flag and set_RT_apply returns
					//	without re-opening anything. Re-staging alone was a no-op, which
					//	is why the first attempt at this fix changed nothing.
					RCache.invalidate_RT();
					r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
					RCache.set_RT_apply();
					if (have_rect)
						RCache.set_Scissor(&rect, "r5_light_scissor(probe restore)");
				}

				//	This slot's row, filled AFTER the dxdebug probe block above
				//	so the CPU/ring window matches R5P_smap_spot's own full
				//	extent, not just render_spot_smap's call.
				//	static/dynamic/detail read from r5.cpp's own externs
				//	(declared near this file's top) - they are reset and
				//	refilled by render_spot_smap every call, so this is THIS
				//	light's breakdown, not a running total.
				if (RenderDebug::Enabled() && census_slot < R5_SPOT_SMAP_CENSUS_ROWS)
				{
					R5_SpotSmapSlotCensus& census = spot_smap_census[census_slot];
					census.cpu_ticks = CPU::QPC() - census_t0;
					census.ring_bytes = u64(ConstantRingVK.cursor) - census_ring0;
					census.static_considered = g_spot_smap_static_considered;
					census.static_draws = g_spot_smap_static_draws;
					census.static_ssa_rejected = g_spot_smap_static_ssa_rejected;
					census.dynamic_considered = g_spot_smap_dynamic_considered;
					census.dynamic_draws = g_spot_smap_dynamic_draws;
					census.detail_ran = g_spot_smap_detail_ran ? TRUE : FALSE;
				}

				//	Admission, re-derived from xrRender/lights_render.cpp - see
				//	render_spot_smap's own comment, r5.cpp, for the full R4
				//	citation. R4's own admission rule: a shadowed light whose
				//	capture (static OR dynamic, grass/detail excluded - R4
				//	decides admission BEFORE its grass draw) came back
				//	genuinely empty is never pushed into L_spot_s and therefore
				//	never reaches accum_spot() at all that frame: dropped, not
				//	accumulated unshadowed. The volumetric exception is R4's
				//	else-if - a volumetric light still joins L_spot_s (and
				//	therefore still marches its cone) even with zero casters,
				//	so it is excluded here and falls through to the normal
				//	shadowed path with its now-empty (cleared-to-far) map.
				//	There is no third, truncated-capture case any more:
				//	render_spot_smap's own map never self-truncates, so
				//	`shadowed` set TRUE above already reflects a genuinely
				//	complete capture by the time this gate runs.
				if (!any_casters && !L->get_volumetric())
				{
					++n_dropped_zero_caster;
					continue;
				}

				//	Paired torch evidence lane - user-requested, R4 side is
				//	the matching DxLog in xrRenderPC_R4/lights_render.cpp's
				//	own spot walk. get_is_playerlight() is TRUE for exactly
				//	the actor's own torch/flashlight (Torch.cpp/Flashlight.cpp
				//	call set_is_playerlight(true) on load), so this never
				//	fires for an NPC's light. Placed AFTER the admission gate
				//	above so `shadowed` already carries this frame's FINAL
				//	value, not a pre-gate one - a fully-dropped empty-caster
				//	walk's `continue` (this line never reached that frame) is
				//	a real R4-admission outcome, not a stale snapshot. Shared
				//	base fields, matching R4's DxLog order:
				//	active/type/shadowed/range/cone/virtual_size/cookie/pos/
				//	dir/right/smap_size/static+dynamic+detail counts. R5-only
				//	tail: first_candidate
				//	is 'n/a' - neither render_smap_static nor r5_render_smap_
				//	dynamic currently reports which caster it visited first,
				//	and this line does not invent one; probe is 'n/a' for
				//	the same reason - r5_spot_shadow_probe's readback lives
				//	in its own file-local statics on its own throttle cadence
				//	and is not cross-referenced here rather than guessed at.
				//
				//	Per-light episode, keyed on the light. The wall-clock
				//	throttle this replaces was ONE counter shared by every
				//	player light, so a torch and a flashlight admitted in the
				//	same second yielded a single record and the second light's
				//	admission outcome was never written down. The tuple below
				//	is the DISCRETE half of the record - the fields whose
				//	change is the event worth a line; range/cone/pos/dir/right
				//	move every frame and are payload, sampled at the frame the
				//	transition is recorded.
				if (RenderDebug::Enabled() && L->get_is_playerlight())
				{
					struct R5TorchEpisode
					{
						u32 last_seen = 0;
						LPCSTR cookie = nullptr;
						u32 smap_size = 0;
						bool valid = false; // false == nothing recorded yet
						bool shadowed = false;
						bool detail = false;
						bool ignore_object = false;
					};
					//	Render-thread only. Swept of lights absent for
					//	R5_TORCH_EPISODE_STALE frames when a new one is
					//	inserted, so a level change cannot leave rows behind.
					static const u32 R5_TORCH_EPISODE_STALE = 600;
					static xr_map<const CLight_R5*, R5TorchEpisode> s_torch_episodes;
					const ref_texture& cookie = L->get_texture();
					//	shared_str dedups by content, so this pointer names
					//	WHICH cookie asset the light carries.
					LPCSTR cookie_name = cookie ? cookie->cName.c_str() : "none";
					const u32 smap_size = rt_spot_smap ? rt_spot_smap->dwWidth : 0;
					const bool detail = g_spot_smap_detail_ran ? true : false;
					const bool ignore_object = L->get_ignore_object() ? true : false;
					auto found = s_torch_episodes.find(L);
					if (found == s_torch_episodes.end())
					{
						for (auto it = s_torch_episodes.begin(); it != s_torch_episodes.end();)
						{
							if (it->second.last_seen + R5_TORCH_EPISODE_STALE < Device.dwFrame)
								it = s_torch_episodes.erase(it);
							else
								++it;
						}
						found = s_torch_episodes.insert(std::make_pair((const CLight_R5*)L, R5TorchEpisode())).first;
					}
					R5TorchEpisode& ep = found->second;
					ep.last_seen = Device.dwFrame;
					if (!ep.valid || ep.cookie != cookie_name || ep.smap_size != smap_size ||
					    ep.shadowed != (shadowed ? true : false) ||
					    ep.detail != detail || ep.ignore_object != ignore_object)
					{
						ep.valid = true;
						ep.cookie = cookie_name;
						ep.smap_size = smap_size;
						ep.shadowed = shadowed ? true : false;
						ep.detail = detail;
						ep.ignore_object = ignore_object;
						const Fvector& pos = L->get_position();
						const Fvector& dir = L->get_direction();
						const Fvector& right = L->get_right();
						VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK torch: active=1 type=spot shadowed=%d range=%.2f cone=%.1f virtual_size=%.3f "
						    "cookie='%s' pos=(%.2f %.2f %.2f) dir=(%.3f %.3f %.3f) right=(%.3f %.3f %.3f) "
						    "smap_size=%u static=%u/%u dyn=%u/%u detail=%d | "
						    "r5_only: light=%p frame=%u first_candidate=n/a ignore_object=%s probe=n/a",
						    shadowed ? 1 : 0, L->get_range(), rad2deg(L->get_cone()), L->get_virtual_size(),
						    cookie_name,
						    pos.x, pos.y, pos.z, dir.x, dir.y, dir.z, right.x, right.y, right.z,
						    smap_size,
						    g_spot_smap_static_considered, g_spot_smap_static_draws,
						    g_spot_smap_dynamic_considered, g_spot_smap_dynamic_draws,
						    detail ? 1 : 0,
						    (const void*)L, Device.dwFrame,
						    ignore_object ? "set" : "null");
					}
				}
			}

			//	Pick and mutate this light's texture-list slot BEFORE binding
			//	it. r5_set_pass -> RCache.set_Textures pointer-compares against
			//	the LAST bound list (R_Backend_Runtime.cpp) and skips the
			//	rebind if it is the SAME pointer as last time; mutating a
			//	single shared list's s_lmap entry AFTER that call (as this
			//	first did) leaves consecutive shadowed/textured spots all
			//	showing the FIRST one's texture, since the second light's
			//	set_Textures call is a no-op against its own prior pointer. Two
			//	lists, alternated per light, keep every consecutive pair
			//	pointer-distinct so the rebind actually happens - see the
			//	R5AccumPass::tex declaration above for the full reasoning and
			//	why this is a smaller fallback than a per-texture-name map.
			//	default cookie R4's s_accum_spot - the shader every spot with
			//	no CUSTOM texture draws through (light::set_texture(""),
			//	light.cpp, destroys L->s_spot back to nullptr, so accum_spot's
			//	own shader-select, r4_rendertarget_accum_spot.cpp, falls to
			//	s_accum_spot/s_accum_point) - is itself compiled WITH a texture
			//	parameter: r4_rendertarget.cpp
			//	`s_accum_spot.create(b_accum_spot, "r2\\accum_spot_s",
			//	"lights\\lights_spot01")`. R4 therefore samples a projected
			//	cookie for EVERY spot, custom-textured or not - "no texture
			//	set" was never R5's analytic-smoothstep case on R4, only a
			//	genuine resource failure is. A plain function-local static
			//	created on first use: every spot shares the ONE default,
			//	unlike the per-light m_texture CLight_R5 owns.
			static ref_texture s_default_spot_cookie;
			static bool s_default_spot_cookie_dirty = true;
			if (s_default_spot_cookie_dirty)
			{
				s_default_spot_cookie.create("lights\\lights_spot01");
				s_default_spot_cookie_dirty = false;
			}
			//	Cookie source: this light's own cookie when it has one, else
			//	the default cookie above for a light that never configured
			//	any. R4's bind path waits for the load
			//	(SH_Texture.h wait_for_loading), and
			//	blocking mid-accumulate is not acceptable here. R4 never
			//	substitutes one light's cookie for another's, so neither does
			//	this: a custom cookie that is not yet resident falls to white,
			//	the multiplicative identity for the mounted USE_LMAP fetch,
			//	which leaves the beam shaped by the du_cone volume alone. Eager
			//	creation in CLight_R5::set_texture is what keeps that frame
			//	from arising; this is the floor, not a second cookie.
			//	Binding the unresident ref itself is what must never happen:
			//	it reaches the 1x1 transparent-black fallback SRV (vkDraw.cpp
			//	descriptor path), which multiplies the whole [0,1] cookie
			//	window to zero - a straight-edged dark quad no shadow bias can
			//	lift, sitting inside the omni-lit pool.
			const bool has_custom_texture = L->get_texture();
			const ref_texture& lmap_source = has_custom_texture ? L->get_texture() : s_default_spot_cookie;
			const bool lmap_bound = lmap_source && lmap_source->surface_get_for_bind();
			//	Cookie-parity fix: R4 samples the projected cookie for EVERY
			//	spot with a texture, shadowed AND unshadowed - the deployed
			//	accum_spot_unshadowed.ps is simply '#define USE_LMAP' +
			//	accum_base.ps (no USE_SHADOW), and R4's own CPU side aliases
			//	m_Shadow=m_Lmap for its unshadowed arm
			//	(r4_rendertarget_accum_spot.cpp) so that shared 'm_shadow'
			//	register still carries a valid, CURRENT-transform lightmap
			//	projection every frame (r4_rendertarget_accum_spot.cpp rebuilds
			//	both matrices from the light's live transform every draw, never
			//	a stale one). has_custom_texture/lmap_source above no longer
			//	requires 'shadowed', so a light that reaches here still FALSE
			//	(never shadowing this frame, or shadowing but dropped with no
			//	track history - the else-if block above) has no valid light_vp
			//	from either render_spot_smap's out-param or the reuse branch:
			//	build one fresh from the light's CURRENT transform, matching
			//	R4's own always-current unshadowed arm, so the cookie UV below
			//	is never garbage. Gated on lmap_bound (not just
			//	has_custom_texture) so an untextured-and-defaultless or
			//	unresident-texture spot never pays for a transform it will not
			//	use.
			if (lmap_bound && !shadowed)
			{
				CFrustum unused_frustum;
				RImplementation.build_spot_xform(L, light_vp, unused_frustum);
			}
			//	The mounted element R4 would select for this light -
			//	SE_L_TRANSLUENT first (spot's own R4 shader is IDENTICAL to
			//	SE_L_FULLSIZE's - see g_accum_sp_shadowed's own declaration
			//	comment), then FULLSIZE vs NORMAL on this light's OWN resolved
			//	bucket (r5_compute_smap_size/ensure_spot_smap_size, already
			//	ran inside render_spot_smap above) against R5_SMAP_ADAPT_MAX -
			//	R5's per-light-ceiling analogue of R4's shared-atlas
			//	`L->X.S.size == o.smapsize` fullsize test (see
			//	R5_SMAP_ADAPT_MAX's own comment, r5.h, for why R5 compares a
			//	different quantity to the same ceiling).
			const bool spot_fullsize = shadowed && rt_spot_smap &&
			    rt_spot_smap->dwWidth >= R5_SMAP_ADAPT_MAX;
			R5AccumPass& pass = !shadowed                          ? g_accum_sp_unshadowed
			                    : (spot_transluent || spot_fullsize) ? g_accum_sp_shadowed
			                                                        : g_accum_sp_normal;
			STextureList* sp_tex = pass.tex[pass.cur];
			pass.cur ^= 1;
			//	s_lmap - the projected cookie, read unconditionally by both
			//	mounted spot elements (USE_LMAP). See r5_white_texture for why
			//	an unresident cookie lands on white rather than on the old
			//	rt_Position placeholder.
			if (R5_ACCUM_NO_SLOT != pass.slot_lmap)
			{
				for (auto& kv : *sp_tex)
				{
					if (kv.first != pass.slot_lmap)
						continue;
					kv.second = lmap_bound ? lmap_source : r5_white_texture();
					break;
				}
			}
			//	Per-light cookie episode record. Its predecessor was a single
			//	globally-throttled warning, so two lights whose cookie state
			//	changed inside one 5-second window collapsed into one line and
			//	whichever changed second was invisible. Keyed on the light and
			//	emitted only when THAT light's episode tuple changes, so a
			//	steady beam costs one line per transition and no light can be
			//	shadowed out by a neighbour's record.
			//
			//	bound: which surface actually reached s_lmap on this draw -
			//	'surface' for lmap_source, 'white_standin' for
			//	r5_white_texture(). cookie names the asset lmap_source
			//	resolved to, which is the DEFAULT cookie whenever this
			//	light's own is not resident - so cookie and requested=custom
			//	can legitimately disagree.
			//	surface_source: the PROVENANCE of those bytes as recorded by
			//	the LOADER itself - the resolver in vkSH_Texture.cpp stores its
			//	outcome on the created image through
			//	VK_TextureRegistry::SetSourceProvenance - never re-derived
			//	here, because the renderer's white-stand-in decision above is
			//	a different claim from the loader's file substitution.
			//	'requested_asset': the bytes came from the cookie name this
			//	light asked for. 'loader_standin': the loader read a file of
			//	its own choosing instead - the editor's red-text
			//	not-existing texture, or a neutral dummy bump.
			//	'unknown': there is nothing to ask. On a white_standin frame
			//	that is STRUCTURAL - no surface is bound, so no image carries
			//	a provenance record - not a plumbing gap; it also covers a
			//	bound surface no file resolution ever produced.
			//	first_standin_bind / first_requested_asset_bind: Device.dwFrame
			//	of this light's FIRST observation of each of the two bind kinds,
			//	'n/a' until it happens. Frame stamps that date a transition, not
			//	counters - exactly one of the two advances on any draw that
			//	reaches here.
			//	pass: the element selected for this light above, which is what
			//	decides whether s_lmap is sampled with a shadow term at all.
			if (RenderDebug::Enabled())
			{
				struct R5CookieEpisode
				{
					u32 last_seen = 0;
					u32 first_standin = 0;
					u32 first_asset = 0;
					LPCSTR pass = nullptr;      // nullptr == nothing recorded yet
					LPCSTR requested = nullptr; // shared_str body of the requested cookie name
					bool standin = false;
					//	Last observed value of the accumulate site's own
					//	`shadowed`, of every input it is derived from, and of
					//	the site that produced it - the PREVIOUS half of the
					//	flip record's previous->current pairs. Lifetime is
					//	this map's own R5_COOKIE_EPISODE_STALE sweep below:
					//	a dead light's row is erased with the rest of its
					//	episode, so there is no separate per-light state to
					//	manage. shadowed_valid false == nothing observed yet;
					//	a first sighting is not a flip.
					bool shadowed = false;
					bool shadowed_valid = false;
					LPCSTR shadowed_site = nullptr; // nullptr == nothing recorded yet
					bool gate_shadow = false;
					bool gate_noshadows = false;
					bool gate_smap_ok = false;
					float gate_lod = 0.f;
					float gate_lod_min = 0.f;
				};
				//	Render-thread only, like every other census in this file.
				//	Entries are dropped once a light has been absent for
				//	R5_COOKIE_EPISODE_STALE frames, so a level change cannot
				//	leave this holding one row per light of every level ever
				//	loaded; the sweep runs only when a new light is inserted.
				static const u32 R5_COOKIE_EPISODE_STALE = 600;
				static xr_map<const CLight_R5*, R5CookieEpisode> s_cookie_episodes;
				const bool standin = !lmap_bound;
				//	shared_str dedups by content, so this pointer identifies
				//	WHICH asset the light asked for - a light swapped from one
				//	custom cookie to another is a transition, not a steady
				//	state, and comparing a custom/default flag would miss it.
				LPCSTR requested = lmap_source ? lmap_source->cName.c_str() : "none";
				auto found = s_cookie_episodes.find(L);
				if (found == s_cookie_episodes.end())
				{
					for (auto it = s_cookie_episodes.begin(); it != s_cookie_episodes.end();)
					{
						if (it->second.last_seen + R5_COOKIE_EPISODE_STALE < Device.dwFrame)
							it = s_cookie_episodes.erase(it);
						else
							++it;
					}
					found = s_cookie_episodes.insert(std::make_pair((const CLight_R5*)L, R5CookieEpisode())).first;
				}
				R5CookieEpisode& ep = found->second;
				ep.last_seen = Device.dwFrame;
				if (standin)
				{
					if (!ep.first_standin)
						ep.first_standin = Device.dwFrame;
				}
				else if (!ep.first_asset)
					ep.first_asset = Device.dwFrame;
				if (!ep.pass || ep.pass != pass.dbg || ep.standin != standin ||
				    ep.requested != requested)
				{
					ep.pass = pass.dbg;
					ep.standin = standin;
					ep.requested = requested;
					string32 first_standin_txt, first_asset_txt;
					if (ep.first_standin)
						xr_sprintf(first_standin_txt, sizeof(first_standin_txt), "%u", ep.first_standin);
					else
						xr_strcpy(first_standin_txt, "n/a");
					if (ep.first_asset)
						xr_sprintf(first_asset_txt, sizeof(first_asset_txt), "%u", ep.first_asset);
					else
						xr_strcpy(first_asset_txt, "n/a");
					//	Resolved only on an emitted line, off the surface
					//	lmap_bound above already proved, so a steady beam
					//	pays nothing. The registry answers Unknown for a
					//	handle it holds no live record for, so a lookup miss
					//	cannot read as a positive provenance claim.
					LPCSTR surface_source = "unknown";
					if (lmap_bound)
					{
						switch (TexturesVK.SourceProvenance((VkImage)lmap_source->surface_get_raw()))
						{
						case VK_TextureRegistry::ESourceProvenance::RequestedAsset:
							surface_source = "requested_asset";
							break;
						case VK_TextureRegistry::ESourceProvenance::LoaderStandIn:
							surface_source = "loader_standin";
							break;
						default:
							break;
						}
					}
					VkLog(ELogCategory::Resource,
					    standin ? ELogSeverity::Warning : ELogSeverity::Info,
					    EVkLogVisibility::DedicatedOnly,
					    "VK spot cookie: light=%p frame=%u bound=%s surface_source=%s "
					    "cookie='%s' requested=%s pass=%s first_standin_bind=%s "
					    "first_requested_asset_bind=%s",
					    (const void*)L, Device.dwFrame,
					    standin ? "white_standin" : "surface",
					    surface_source,
					    requested,
					    has_custom_texture ? "custom" : "default",
					    pass.dbg ? pass.dbg : "n/a",
					    first_standin_txt, first_asset_txt);
				}
				//	A cookie stand-in frame and a change of accumulate
				//	element are two independent causes of a one-frame
				//	artefact, and the record above reports only the first, so
				//	the two are indistinguishable in a log without this line.
				//	It names the CHANGED input, not just the flipped outcome:
				//	every term `shadowed` is derived from is printed as
				//	previous->current. CLight_R5::is_shadowing() (r5.h) is
				//	m_shadow && !g_r5_noshadows && get_LOD() >
				//	ps_r2_shadow_lod_min, which this site ANDs with
				//	m_spot_smap_ok and drops the light entirely on a genuinely
				//	empty non-volumetric capture - so `shadowed` here is the
				//	FINAL value this draw used, never is_shadowing() alone.
				//	site is the load-bearing field when the inputs do not
				//	move: several of them are configuration-time constants,
				//	so a flip with an unchanged input set is a change of
				//	CODE PATH, and only the site names it.
				//	pos identifies WHICH lamp a row belongs to. One value,
				//	not a pair - get_position() returns stored_position
				//	itself, so a previous/current pos would print the same
				//	vector twice.
				//	On change only, and only for a light that reached this
				//	site - one the caster-admission gate above dropped is
				//	absent from the log that frame rather than reported as
				//	flipped.
				const bool spot_shadowed = !!shadowed;
				const bool gate_shadow = !!L->get_shadow();
				const bool gate_noshadows = !!g_r5_noshadows;
				const bool gate_smap_ok = !!m_spot_smap_ok;
				const float gate_lod = L->get_LOD();
				if (ep.shadowed_valid && ep.shadowed != spot_shadowed)
					VkLog(ELogCategory::Stats, ELogSeverity::Info,
					    EVkLogVisibility::DedicatedOnly,
					    "VK spot shadowed flip: light=%p frame=%u shadowed=%d->%d site=%s->%s "
					    "m_shadow=%d->%d noshadows=%d->%d lod=%.4f->%.4f "
					    "lod_min=%.4f->%.4f spot_smap_ok=%d->%d pos=(%.2f,%.2f,%.2f)",
					    (const void*)L, Device.dwFrame,
					    ep.shadowed ? 1 : 0, spot_shadowed ? 1 : 0,
					    ep.shadowed_site ? ep.shadowed_site : "n/a", shadowed_site,
					    ep.gate_shadow ? 1 : 0, gate_shadow ? 1 : 0,
					    ep.gate_noshadows ? 1 : 0, gate_noshadows ? 1 : 0,
					    ep.gate_lod, gate_lod,
					    ep.gate_lod_min, ps_r2_shadow_lod_min,
					    ep.gate_smap_ok ? 1 : 0, gate_smap_ok ? 1 : 0,
					    L->get_position().x, L->get_position().y, L->get_position().z);
				ep.shadowed = spot_shadowed;
				ep.shadowed_site = shadowed_site;
				ep.gate_shadow = gate_shadow;
				ep.gate_noshadows = gate_noshadows;
				ep.gate_smap_ok = gate_smap_ok;
				ep.gate_lod = gate_lod;
				ep.gate_lod_min = ps_r2_shadow_lod_min;
				ep.shadowed_valid = true;
			}
			//	No per-light s_smap rebind - rt_spot_smap is a single fixed
			//	target, bound once at accum_init.
			//	R4's own world/view/project triple for this light's cone, then
			//	draw_volume's SPOT arm. The light's roll goes in so the hull and
			//	the shadow projection above share one basis - a cone lit through
			//	a rolled cookie must be rolled the same way.
			//	Built ahead of the element bind so R4's stencil volume mask can
			//	draw this same cone first through its own pass and table; the
			//	accumulate draw below is admitted only where that mask left
			//	this light's marker.
			Fmatrix volume;
			r5_light_volume_xform(L->get_position(), L->get_direction(), L->get_right(),
			                      L->get_range(), L->get_cone(), R5_LV_CONE, volume);
			const u32 marker = r5_accum_mask_volume(m_light_marker,
			                                        have_rect ? &rect : nullptr,
			                                        volume, R5_LV_CONE);
			//	The bucket body for the map this light samples. rt_spot_smap is the
			//	bucket ensure_spot_smap_size repointed, so its width names the
			//	bucket exactly.
			VkShaderModule sp_ps = shadowed ? pass.ps_bucket[r5_smap_bucket_index(rt_spot_smap->dwWidth)]
			                                : pass.ps;
			r5_set_pass(pass.state, sp_ps, pass.dbg, &pass.table, sp_tex);
			r5_set_accum_recon_constants(inv_view);
			r5_accum_set_corpus_constants();
			RCache.set_c(m_const_names.Ldynamic_pos, posVS.x, posVS.y, posVS.z, invRangeSq);
			const Fcolor& clr = L->get_color();
			//	Parity residual: R4's distance-fade colour multiply
			//	(r4_rendertarget_accum_spot.cpp's `L_clr.mul(L->get_LOD())`),
			//	applied before the specular drive is derived from it, exactly
			//	as R4 computes L_spec from the ALREADY-faded L_clr one line
			//	later.
			const float lod = L->get_LOD();
			const float fr = clr.r * lod, fg = clr.g * lod, fb = clr.b * lod;
			//	R4's Ldynamic_color.w, u_diffuse2s of this light's colour -
			//	still load-bearing in the mounted closure: every calc_rough
			//	variant builds its exponent as
			//	roughpow = 0.5 / max(0.001, 1 - Ldynamic_color.w).
			RCache.set_c(m_const_names.Ldynamic_color, fr, fg, fb, u_diffuse2s(fr, fg, fb));
			//	Ldynamic_dir/Ldynamic_cone are NOT uploaded any more: the
			//	deleted embedded body computed an analytic smoothstep cone from
			//	them, and accum_base.ps has no cone term at all. A spot's cone
			//	is the du_cone volume the rasterizer bounds this draw to, times
			//	the projected cookie - which is how R4 shapes one.
			//	Local-light SSFX SSS consumer - R4's light::sss_id
			//	(blender_light_spot.cpp binds the atlas this slot selects
			//	into). -1 when the producer never assigned this light one.
			RCache.set_c(m_const_names.sss_id, int(r5_ssfxsssext_slot_of(L)));
			//	m_shadow (this target's inset compare) and m_lmap (R4's
			//	configured atlas size, full range, no inset) are separate
			//	reflected entries; a mounted body under USE_LMAPXFORM reads
			//	both. Unshadowed element: R4 aliases m_Shadow=m_Lmap since
			//	that light's atlas slot was never populated for a real
			//	compare - the full-range cookie matrix stands in for both
			//	names. Shadowed element keeps the real inset compare.
			{
				const float spot_smapsize = rt_spot_smap ? float(rt_spot_smap->dwWidth) : 1024.f;
				Fmatrix basis;
				basis.mul(light_vp, inv_view);
				Fmatrix m_shadow;
				r5_accum_shadow_xform(basis, spot_smapsize, m_shadow);
				Fmatrix m_lmap;
				r5_accum_lmap_xform(basis, float(RImplementation.o.smapsize), m_lmap);
				RCache.set_c(m_const_names.m_shadow, shadowed ? m_shadow : m_lmap);
				RCache.set_ca(m_const_names.m_lmap, 0, m_lmap._11, m_lmap._21, m_lmap._31, m_lmap._41);
				RCache.set_ca(m_const_names.m_lmap, 1, m_lmap._12, m_lmap._22, m_lmap._32, m_lmap._42);
			}
			r5_accum_set_volume_xform(volume);
			r5_accum_draw_volume(pass, R5_LV_CONE, marker);
			++n_spot;
		}
		else
		{
			//	Every shadowing POINT light gets its own caster walk now - no
			//	single-owner pick (r5.h's spot retirement note; the point-owner
			//	pre-pass above carried the same removal). Depth pass FIRST,
			//	same ordering reason the SPOT branch's own comment gives -
			//	render_point_smap draws statics/dynamics through a completely
			//	different pipeline and RT scope, so anything set below it would
			//	just be overwritten before this light's own RCache.Render()
			//	ever sees it. point_shadow_active mirrors the exact condition
			//	the walk below runs under - used again below to pick six per-
			//	face accumulate draws instead of the usual one.
			//	r__vk_point_unshadowed: A/B probe - force the single-sphere
			//	unshadowed arm below, skipping the six-face walk and its
			//	per-face cube-map draws, so a seam that survives is NOT the
			//	shadow sampling.
			if (L->is_shadowing() && !r__vk_point_unshadowed && !rt_point_smap[0])
				Debug.do_exit("VK: required point shadow map is unavailable.");
			point_shadow_active = (m_point_smap_ok && L->is_shadowing() && !r__vk_point_unshadowed);
			u32 point_faces_considered = 0, point_faces_drawn = 0, point_faces_culled = 0;
			//	Static-only subtotal - see the two extern globals' own comment
			//	above for why this is not the same number as
			//	point_faces_considered/point_faces_drawn (those fold the
			//	dynamic walk's delta in too).
			u32 point_faces_static_considered = 0, point_faces_static_draws = 0;
			//	Per-face SSA-discard reject subtotal, summed the same way as
			//	static_considered/_draws above.
			u32 point_faces_static_ssa_rejected = 0;
			//	Census - how many of this light's six faces landed in each of
			//	the four fixed bucket sizes
			//	(s_smap_bucket_sizes/r5_smap_bucket_index above in this file),
			//	read from the ACTUAL bound target's dwWidth right after each
			//	face's ensure_point_smap_size call so a hysteresis-held-over
			//	size reads as its real physical bucket, not a recomputed guess.
			u32 point_bucket_hist[4] = {0, 0, 0, 0};
			//	Per-frame count of faces that actually issued a grass/detail
			//	draw this light, summed from g_point_smap_detail_ran in the
			//	per-face loop below.
			u32 point_faces_detail_drawn = 0;
			if (point_shadow_active)
			{
				R5_PHASE(R5P_smap_point);
				//	No scissor during the shadow walk, same reason the SPOT
				//	branch's own comment gives - this is a light-space depth
				//	pass over the whole target, not a screen-space one.
				RCache.set_Scissor(nullptr, "r5_light_scissor(point smap walk)");
				//	4A-3: volumetric and HUD lights are never camera-culled (their
				//	cone/slice pass samples the face maps and the HUD light's
				//	position is only valid inside its bracket); the rest are
				//	eligible. point_cull_probe is checked first so the virtual
				//	get_hud_mode() call never runs on the shipping path.
				const bool cull_eligible = point_cull_probe && !L->get_volumetric() && !L->get_hud_mode();
				if (RenderDebug::Enabled())
				{
					if (cull_eligible)
						++g_point_light_cull_tested;
					else if (point_cull_probe)
						++g_point_light_cull_exempt;
				}
				u32 point_faces_cam_culled = 0, point_faces_failed = 0;
				//	4B-HWOCC-3: faces the occlusion gate skipped this light. Kept apart
				//	from point_faces_cam_culled so the 4A-3 census keeps its meaning;
				//	the all-skipped verdict below sums both.
				u32 point_faces_gated = 0;
				for (u32 f = 0; f < 6; ++f)
				{
					u32 c = 0, d = 0;
					BOOL any_casters = FALSE, transluent = FALSE;
					if (cull_eligible)
					{
						const bool would_cull = RImplementation.point_face_camera_culled(L, f, point_cull_cam);
						if (RenderDebug::Enabled())
						{
							++g_point_face_cull_tested;
							if (would_cull)
								++g_point_face_cull_hits;
						}
						if (would_cull && point_cull_apply)
						{
							//	Not submitted at all: no target bound, no scope opened,
							//	no caster walk. face_rendered[f] stays FALSE, so the
							//	accumulate and volumetric loops below skip this face
							//	exactly as they skip any unrendered one, and the
							//	per-light census below counts it in point_faces_culled.
							face_cam_culled[f] = TRUE;
							++point_faces_cam_culled;
							++point_faces_culled;
							continue;
						}
					}
					//	4B-HWOCC-3 gate (r__vk_light_occq 1): a face whose stored
					//	occlusion verdict is not visible is treated EXACTLY like the
					//	camera-culled face above - same flags and counters, so the
					//	accumulate loop, the GI per-face list, the volumetric loop and
					//	the all-skipped verdict below all see an unrendered, unfailed
					//	face (never `failed`, which would route an all-hidden light to
					//	the unshadowed degrade draw). Checked AFTER the 4A-3 cull so a
					//	camera-culled face is not also counted as gated. Volumetric and
					//	HUD lights never reach here as hidden (light_occq_visible
					//	exempts them), matching cull_eligible. phase_occq keeps
					//	querying this face, which is how it un-hides.
					if (!RImplementation.light_occq_visible(L, f))
					{
						face_cam_culled[f] = TRUE;
						++point_faces_gated;
						++point_faces_culled;
						if (RenderDebug::Enabled())
							++g_occq_gated_faces;
						continue;
					}
					RImplementation.render_point_smap(L, f, face_xform[f], c, d, face_rendered[f], any_casters,
					                                   transluent);
					face_transluent[f] = transluent;
					//	4B-HWOCC-2 census, from the raw stored verdict: one rendered
					//	shadowed face (R) and, if it is not-visible, a would-hide (W). See
					//	g_occq_* (r5.cpp). In mode 1 gated faces never reach here, so R/W
					//	then count only faces the gate let through (exempt lights).
					if (RenderDebug::Enabled() && r__vk_light_occq && face_rendered[f])
					{
						++g_occq_shadowed_rendered;
						if (!RImplementation.light_occq_state_visible(L, f))
							++g_occq_would_hide;
					}
					//	Face_rendered is the Tier-1-cull signal alone, NOT
					//	considered/draws - a camera-visible face with zero
					//	casters must still accumulate (its depth cleared to
					//	far-plane IS "nothing occludes"), so the accumulate
					//	loop below keys off face_rendered, and only the
					//	census/log below uses considered==0 as "culled".
					if (!face_rendered[f])
					{
						++point_faces_culled;
						++point_faces_failed;
						if (RenderDebug::Enabled())
							++g_point_face_failed;
					}
					point_faces_considered += c;
					point_faces_drawn += d;
					point_faces_static_considered += g_point_smap_static_considered;
					point_faces_static_draws += g_point_smap_static_draws;
					point_faces_static_ssa_rejected += g_point_smap_static_ssa_rejected;
					//	Bucket histogram - only when this face's
					//	render_point_smap call actually ran (face_rendered[f]),
					//	the same guard the static/dynamic subtotals above rely
					//	on implicitly (an early-out call leaves
					//	ensure_point_smap_size uncalled, so
					//	rt_point_smap[f]->dwWidth would read last frame's
					//	bucket, not this one's).
					if (face_rendered[f] && rt_point_smap[f])
						++point_bucket_hist[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)];
					//	This face's own detail-draw signal, captured right
					//	after render_point_smap before the next face's call
					//	overwrites the global.
					if (g_point_smap_detail_ran)
						++point_faces_detail_drawn;

					//	Admission: see face_admitted's own declaration comment
					//	above. No truncated/degraded case any more - this
					//	face's own map never self-truncates.
					if (!any_casters && !L->get_volumetric())
					{
						face_admitted[f] = FALSE;
						++n_dropped_zero_caster;
					}
				}

				//	Render_point_smap's own scope(s) replaced this one -
				//	reopened ONCE for all six faces, not once per face: nothing
				//	draws into rt_Accumulator between faces, so there is
				//	nothing for an intermediate reopen to protect. Same load-
				//	not-clear/VS-restore/scissor-restore trio the SPOT branch's
				//	own reopen documents in full above, the scene depth-stencil
				//	included: every face's mask pass tests that depth and writes
				//	its marker into that stencil.
				r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
				RCache.set_RT_apply();
				if (have_rect)
					RCache.set_Scissor(&rect, "r5_light_scissor(point smap restore)");

				//	4A-3: every one of the six faces was camera-culled and none
				//	failed, so no face has anything to accumulate. This is NOT the
				//	degrade case below (zero rendered faces because of a budget
				//	drop or missing target): there the light is on screen and owes
				//	an unshadowed draw; here the whole sphere is out of view and
				//	owes nothing. With six faces each either culled, rendered or
				//	failed, "none rendered, none failed" can only mean all six
				//	culled, so point_faces_cam_culled == 6 is a consistency check
				//	on that arithmetic, not a second condition.
				//	4B-HWOCC-3: faces the occlusion gate skipped count as culled here.
				//	A light with at least one gated face is attributed to the gate's
				//	census, not to 4A-3's `lights fully culled`.
				if (point_faces_cam_culled + point_faces_gated == 6 && point_faces_failed == 0)
				{
					point_light_all_culled = TRUE;
					if (RenderDebug::Enabled())
					{
						if (point_faces_gated)
							++g_occq_gated_lights;
						else
							++g_point_light_cull_all;
					}
				}

				if (RenderDebug::Enabled())
				{
					static u32 next_face_probe = 0;
					if (r5_throttled(next_face_probe, 1000))
					//	Static/dynamic split mirrors the per-slot spot census
					//	line's own "static %u/%u | dynamic %u/%u" format below
					//	(VK smap slot) - dynamic here is the delta left after
					//	the static subtotal, same shape as
					//	g_spot_smap_dynamic_considered's own derivation. rtk-
					//	point-cost: census - "ssa-rej" (per-face SSA- discard
					//	reject subtotal, see g_point_smap_static_ssa_rejected's
					//	own comment) and "buckets" (how many of this light's
					//	six faces landed in each of the four fixed physical
					//	sizes, s_smap_bucket_sizes above) added so the operator
					//	can read exactly which term moved after the fix commit,
					//	without guessing from smapP alone.
						VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK point smap: %u/6 faces camera-culled | static %u/%u (ssa-rej %u) | dynamic %u/%u | "
						    "total %u/%u | detail %u/6 | buckets 768:%u 1024:%u 1280:%u 1536:%u",
						    point_faces_culled, point_faces_static_considered, point_faces_static_draws,
						    point_faces_static_ssa_rejected, point_faces_considered - point_faces_static_considered,
						    point_faces_drawn - point_faces_static_draws, point_faces_considered,
						    point_faces_drawn, point_faces_detail_drawn, point_bucket_hist[0], point_bucket_hist[1],
						    point_bucket_hist[2], point_bucket_hist[3]);
				}
			}

			const Fcolor& clr = L->get_color();
			const Fvector& posWS = L->get_position();
			//	R4's distance-fade colour multiply for the SINGLE-draw arm
			//	below only (r4_rendertarget_accum_point.cpp's accum_point never
			//	calls get_LOD, and light::get_LOD short-circuits to 1 for a
			//	!bShadow light, so this is an exact no-op multiply for a
			//	genuinely unshadowed point light and a whole-light fade for the
			//	degrade path, which R4 has no analogue for). The six-face arm
			//	does NOT use this: R4 fades each OMNIPART child by ITS OWN
			//	sphere, so that loop derives its own value per face.
			const float lod = L->get_LOD();
			const float fr = clr.r * lod, fg = clr.g * lod, fb = clr.b * lod;
			//	Degrade-to-unshadowed guard (own contract, extended to the six-
			//	face path after the whole-light dropout finding): if the light
			//	is nominally shadowed but ZERO faces actually rendered this
			//	frame (budget drop, missing target - the retired camera cull
			//	was the original all-six case), fall through to the single
			//	unshadowed draw below instead of contributing nothing. R4's
			//	fail-open occlusion machinery never drops a visible light's
			//	whole contribution; neither may R5.
			point_any_face = false;
			for (u32 f = 0; f < 6; ++f)
				point_any_face |= !!face_rendered[f];
			if (point_shadow_active && point_any_face)
			{
				//	Commit 2, re-derived onto the mounted closure: R4 does not
				//	shade a shadowed point light as one sphere with a per-pixel
				//	face select. lights_render.cpp splits it into six OMNIPART
				//	sub-lights (its vis-update loop walks
				//	L->m_parent->omnipart[0..5] and pushes each into
				//	LP.v_shadowed on its own), and accum_spot draws each as
				//	du_sphere_part - r4_rendertarget_draw_volume.cpp's OMNIPART
				//	arm - with s_accum_point selected instead of s_accum_spot.
				//	So the wedge partition is GEOMETRY: the rasteriser never
				//	hands a pixel to a face whose hull does not cover it. No
				//	per-face mask or per-face shadow constant is uploaded here
				//	because the mounted body needs none - it reads a SINGLE
				//	shadow transform and samples a SINGLE shadow map, once per
				//	draw, exactly like the spot arm above. Six draws still sum
				//	to one sphere's worth of light, because the six hulls are
				//	disjoint by construction. A blend-order hazard would need
				//	two DIFFERENT lights under a non-commutative op; disjoint
				//	coverage of one light has none.
				for (u32 f = 0; f < 6; ++f)
				{
					//	rt_point_smap[f] is non-null whenever face_rendered[f]
					//	is set (render_point_smap is what sets it, after its
					//	own ensure_point_smap_size), but this loop both
					//	dereferences the target and reads its bound size, so
					//	the guard is stated rather than assumed - the same
					//	null-tolerance the bucket histogram above already has.
					if (!face_rendered[f] || !face_admitted[f] || !rt_point_smap[f])
						continue;
					//	Every admitted face here is a genuinely complete capture -
					//	render_point_smap's own map production never self-
					//	truncates any more (its own end-of-function comment), so
					//	there is no partial-map/degraded case to route through an
					//	unshadowed element for.
					//	R4 SE_L_TRANSLUENT (blender_light_point.cpp): a real,
					//	distinct mounted PS for point - see face_transluent's
					//	own declaration comment above for the R4 derivation.
					//	NORMAL/FULLSIZE stay folded into g_accum_pt_shadowed:
					//	R4 compiles the IDENTICAL "accum_omni_normal_nomsaa"
					//	pass for both (same file), so there is no separate
					//	slot to pick between here.
					R5AccumPass& pass = face_transluent[f] ? g_accum_pt_transluent : g_accum_pt_shadowed;
					//	Same pointer-equality rebind trap hit for spot's cookie
					//	(CBackend::set_Textures early-outs on T == _T) -
					//	alternate lists so each of these consecutive draws
					//	actually rebinds s_smap to ITS OWN face instead of
					//	silently reusing face 0's texture.
					STextureList* pt_tex = pass.tex[pass.cur];
					pass.cur ^= 1;
					//	NO_SLOT on the unshadowed element picked just above -
					//	accum_omni_unshadowed_nomsaa never samples s_smap, so
					//	there is no entry to repoint and nothing to do.
					if (R5_ACCUM_NO_SLOT != pass.slot_smap)
					{
						for (auto& kv : *pt_tex)
						{
							if (kv.first != pass.slot_smap)
								continue;
							kv.second = rt_point_smap[f]->pTexture;
							break;
						}
					}
					//	This face's own light volume: light::xform_calc's
					//	OMNIPART arm, oriented on the face axis R4's
					//	omnipart[f]-> set_rotation feeds it. PI_DIV_2 is that
					//	same line's set_cone - unread for a sphere-part hull,
					//	passed so the call site states R4's value rather than a
					//	placeholder. The parent light's roll is deliberately NOT
					//	passed: this hull is a sphere wedge about a FIXED face
					//	axis, and rolling it would twist the face away from the
					//	shadow map built for that same axis.
					//	Built ahead of the element bind so R4's stencil volume
					//	mask can draw this same wedge first through its own pass
					//	and table. One marker per FACE, which is R4's own
					//	lifecycle: a shadowed point light is six OMNIPART
					//	children in R4's light package, each accumulated by its
					//	own accum_spot call, and each of those ends in
					//	increment_light_marker.
					Fmatrix volume;
					{
						const Fvector no_roll = {0.f, 0.f, 0.f};
						r5_light_volume_xform(posWS, r5_lv_face_axis[f], no_roll,
						                      L->get_range(), PI_DIV_2, R5_LV_SPHERE_PART, volume);
					}
					const u32 marker = r5_accum_mask_volume(m_light_marker,
					                                        have_rect ? &rect : nullptr,
					                                        volume, R5_LV_SPHERE_PART);
					r5_set_pass(pass.state, pass.ps_bucket[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)],
					            pass.dbg, &pass.table, pt_tex);
					r5_set_accum_recon_constants(inv_view);
					r5_accum_set_corpus_constants();
					RCache.set_c(m_const_names.Ldynamic_pos, posVS.x, posVS.y, posVS.z, invRangeSq);
					//	This face's own distance fade. R4 evaluates get_LOD on
					//	the OMNIPART CHILD that draws this wedge, and a child's
					//	registration sphere is face_sphere - radius
					//	range*M_SQRT1_2, centred that far along the face axis -
					//	not the parent's position/range sphere. A child always
					//	carries set_shadow(true), so get_LOD's !bShadow
					//	short-circuit never applies to a face.
					Fvector face_sphere_P;
					float face_sphere_R;
					r5_light_spatial_sphere(R5_LV_SPHERE_PART, posWS, r5_lv_face_axis[f],
					                        L->get_range(), PI_DIV_2, face_sphere_P, face_sphere_R);
					const float face_lod = CLight_R5::lod_from_sphere(face_sphere_P, face_sphere_R);
					const float ffr = clr.r * face_lod, ffg = clr.g * face_lod,
					            ffb = clr.b * face_lod;
					//	R4's Ldynamic_color.w, u_diffuse2s of the ALREADY-faded
					//	colour - R4 derives L_spec from the faded L_clr the same
					//	way, one line after its own multiply. Still the roughpow
					//	drive every calc_rough variant reads, not an alpha
					//	specular output; see the single-draw arm below for the
					//	full note.
					RCache.set_c(m_const_names.Ldynamic_color, ffr, ffg, ffb, u_diffuse2s(ffr, ffg, ffb));
					//	Local-light SSFX SSS consumer - see the spot arm's
					//	own comment (phase_accumulate, above) for the full
					//	citation. Reuploaded every face like Ldynamic_pos/
					//	_color above: the slot does not change per face, but
					//	re-deriving it keeps this loop's upload shape uniform.
					RCache.set_c(m_const_names.sss_id, int(r5_ssfxsssext_slot_of(L)));
					//	Shadow.h's m_shadow for THIS face - the same view ->
					//	world -> light-view -> light-projection -> texel-adjust
					//	chain the spot arm builds, over this face's own
					//	build_point_xform product. R4 bakes fRange/fBias into
					//	that matrix for OMNIPARTs too, through the very same
					//	accum_spot() code path, so the depth bias and scale
					//	live inside r5_accum_shadow_xform rather than at this
					//	call site. Uploaded unconditionally - set_c by name is
					//	a no- op against the unshadowed element's table, which
					//	does not carry it.
					{
						Fmatrix basis;
						basis.mul(face_xform[f], inv_view);
						Fmatrix m_shadow;
						r5_accum_shadow_xform(basis, float(rt_point_smap[f]->dwWidth), m_shadow);
						RCache.set_c(m_const_names.m_shadow, m_shadow);
					}
					r5_accum_set_volume_xform(volume);
					r5_accum_draw_volume(pass, R5_LV_SPHERE_PART, marker);
					face_accumulated[f] = TRUE;
					if (RenderDebug::Enabled() && rt_Accumulator && RenderScopeVK.ColorView(0) != rt_Accumulator->pRT)
						++n_wrong_rt;
				}
				point_faces_checked = TRUE;
			}
			else if (point_light_all_culled)
			{
				//	4A-3: nothing to draw - see the verdict above. Specifically NOT
				//	the unshadowed single-sphere draw below, which would light
				//	through walls the (skipped) shadow maps exist to block. No
				//	draw was issued, so the landing check after this branch has
				//	nothing to verify.
				point_faces_checked = TRUE;
			}
			else
			{
				//	R4's accum_point (r4_rendertarget_accum_point.cpp): ONE
				//	du_sphere draw through SE_L_UNSHADOWED. Reached because
				//	this light never shadows (the common case), because there
				//	is no point-shadow target at all, or because every face was
				//	culled or dropped this frame - the degrade guard above.
				R5AccumPass& pass = g_accum_pt_unshadowed;
				//	One list, not the alternating pair the other three arms
				//	take: nothing mutates this element's bindings per light -
				//	no cookie, no shadow map, only the fixed G-buffer pair and
				//	the SSS atlas - so two consecutive unshadowed point lights
				//	genuinely want the same descriptor set. The mask pass drawn
				//	between two lights binds its own list, so set_Textures'
				//	pointer early-out no longer fires here - the single list is
				//	still the correct answer, it just costs one rebind per light
				//	instead of none, and it is never the trap it is for spot's
				//	cookie and point's per-face map.
				//	R4's own world/view/project triple for this light's sphere
				//	(light::xform_calc's POINT arm, light.cpp - the plain range
				//	scale), then draw_volume's POINT arm. Both the axis and the
				//	roll are immaterial for a full sphere: r5_light_volume_xform
				//	only ROTATES the hull, and a sphere is invariant under that.
				//	Both are passed explicitly rather than leaning on that
				//	function's own degenerate-input fallbacks.
				//	Built here, ahead of the element bind, because R4's stencil
				//	volume mask draws this same hull FIRST through its own pass
				//	and its own constant table; the accumulate draw below is
				//	then admitted only where that mask left this light's marker.
				Fmatrix volume;
				{
					const Fvector axis = {0.f, 0.f, 1.f};
					const Fvector no_roll = {0.f, 0.f, 0.f};
					r5_light_volume_xform(posWS, axis, no_roll, L->get_range(), 0.f,
					                      R5_LV_SPHERE, volume);
				}
				const u32 marker = r5_accum_mask_volume(m_light_marker,
				                                        have_rect ? &rect : nullptr,
				                                        volume, R5_LV_SPHERE);
				r5_set_pass(pass.state, pass.ps, pass.dbg, &pass.table, pass.tex[0]);
				r5_set_accum_recon_constants(inv_view);
				r5_accum_set_corpus_constants();
				RCache.set_c(m_const_names.Ldynamic_pos, posVS.x, posVS.y, posVS.z, invRangeSq);
				//	R4's Ldynamic_color.w, u_diffuse2s of this light's colour. It no
				//	longer drives an alpha specular output - that channel is gone -
				//	but it is still load-bearing: every calc_rough variant in the
				//	winning corpus builds its exponent as
				//	roughpow = 0.5 / max(0.001, 1 - Ldynamic_color.w).
				RCache.set_c(m_const_names.Ldynamic_color, fr, fg, fb, u_diffuse2s(fr, fg, fb));
				//	Local-light SSFX SSS consumer - see the spot arm's own
				//	comment (phase_accumulate, above) for the full citation.
				RCache.set_c(m_const_names.sss_id, int(r5_ssfxsssext_slot_of(L)));
				r5_accum_set_volume_xform(volume);
				r5_accum_draw_volume(pass, R5_LV_SPHERE, marker);
			}
			++n_point;
			//	Still proves the six per-face transforms build correctly for
			//	every shadowing point light, not just the one that won this
			//	frame's single rt_point_smap[] slot - see
			//	r5_point_xform_census's own comment. Read-only CPU math,
			//	harmless alongside the real walk above.
			if (RenderDebug::Enabled() && L->is_shadowing())
				r5_point_xform_census(L);
		}

		//	Every arm above draws its OWN light volume now - spot's du_cone,
		//	point's du_sphere, or one du_sphere_part per admitted face - so the
		//	single shared fullscreen triangle that used to close this if/else
		//	is gone with the embedded bodies it fed.
		//
		//	Its landing check stays. Did that draw actually land in
		//	rt_Accumulator? The counters above say a draw was ISSUED; they
		//	cannot say where it went. If the scope opened on some other target
		//	- anything a shadow sub-pass left staged - the light is fully
		//	accounted for in the census and contributes nothing to the image,
		//	which is precisely the state the mode-10 captures show and no other
		//	counter can distinguish. The six-face loop above runs its own copy
		//	per draw, hence the flag.
		if (!point_faces_checked && RenderDebug::Enabled() && rt_Accumulator &&
		    RenderScopeVK.ColorView(0) != rt_Accumulator->pRT)
			++n_wrong_rt;



		//	R4's render_indirect(L) call. R4 fires it right after the accumulate
		//	draw for every light it accumulates - lights_render.cpp's
		//	shadowed-spot, unshadowed-point and unshadowed-spot arms - and its
		//	shadowed queue holds the six OMNIPART children of a shadowed point
		//	light, not the parent, so such a light gets one call per ADMITTED
		//	child, each reading that child's own photon set. Every other light
		//	gets exactly one call with its own set. Deliberately after the whole
		//	branch rather than interleaved into the face loop: the reflected draw
		//	sets its own scissor rect per sample, which would clobber this
		//	light's rect for the faces still to be drawn. The draws are additive
		//	into rt_Accumulator and nothing reads it here, so order between them
		//	carries no meaning. Gated inside r5_render_indirect on R2FLAG_GI, so
		//	this costs nothing when GI is off (the shipped default).
		//	A camera-culled face keeps its indirect call: GI photons are looked up
		//	per face slot and need no shadow map, and the face would have been
		//	accumulated (and so called) before the cull existed.
		bool point_gi_per_face = false;
		for (u32 f = 0; f < 6; ++f)
			point_gi_per_face |= (!!face_accumulated[f] || !!face_cam_culled[f]);
		if (point_gi_per_face)
		{
			for (u32 f = 0; f < 6; ++f)
				if (face_accumulated[f] || face_cam_culled[f])
					r5_render_indirect(L, f, inv_view, m_width, m_height, n_gi_reflected);
		}
		else
			r5_render_indirect(L, CLight_R5::INDIRECT_WHOLE, inv_view, m_width, m_height,
			                   n_gi_reflected);


		//	Volumetric cone, for both light types. The light's own opt-in is
		//	the only per-light gate: a shadow map is NOT a prerequisite for
		//	either type, because the shadow term is a multiplier inside the
		//	pass and never a condition on whether the volume draws.
		//
		//	The draw MUST happen here rather than in the combine phase.
		//	rt_spot_smap still holds THIS light's map at this point in the
		//	loop; the next iteration's render_spot_smap overwrites it.
		if (is_spot)
		{
			++n_vol_considered;
			if (shadowed)
				++n_vol_shadowed;
			if (L->get_volumetric())
				++n_vol_capable;
		}
		else
		{
			++n_vol_point_considered;
			if (L->get_volumetric())
				++n_vol_point_capable;
		}
		//	Admission, re-derived from R4 rather than assumed: R4 reaches its
		//	volumetric cone from exactly one place, the shadowed-spot block, so
		//	a light it never flagged shadowing gets no cone at all no matter
		//	how its volumetric flag is set. is_shadowing() is that term - a
		//	stable per-light configuration flag, NOT this frame's shadow
		//	outcome.
		//
		//	The distinction matters and was got wrong once: gating on this
		//	frame's outcome couples the cone to whether the light won a shadow
		//	map, so a light that loses one mid-frame loses its entire shaft and
		//	gets it back when the camera turns away - a hard on/off with view
		//	angle that reads as a cull and is not one. A light that IS
		//	configured shadowing but captured nothing this frame must still
		//	draw its cone, unshadowed: the shadow term inside the pass already
		//	returns fully lit when no map was bound, which is what R4 does for
		//	its own zero-caster volumetric exception.
		if (L->is_shadowing() && m_vol_spot_ready && L->get_volumetric() &&
		    ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS))
		{
			R5_PHASE(R5P_vol_spot); // doubles as the point-cone timer - see r5.h's R5P_vol_spot comment
			//	R4's legacy distance fade (accum_spot, both SSFX arms), live
			//	whenever ps_ssfx_volumetric.x is positive. R4's input is
			//	L->vis.distance, which light::vis_update sets to
			//	Device.vCameraPosition.distance_to(spatial.sphere.P) - the
			//	camera's distance to the light's REGISTRATION-SPHERE CENTRE,
			//	not to its position. For a cone that centre sits up to a whole
			//	enclosing-sphere radius down the beam, so metering from the
			//	position fades a spot by tens of metres of the wrong distance.
			//	These lights carry no spatial node; CLight_R5::registration_sphere
			//	(r5.h) rebuilds the same sphere light::spatial_move would have
			//	registered. The falloff itself carries no is_spot term - that
			//	half serves both types unchanged.
			float intensity = L->get_volumetric_intensity();
			BOOL volumetric = TRUE;
			if (ps_ssfx_volumetric.x > 0.f)
			{
				Fvector vis_sphere_P;
				float vis_sphere_R;
				L->registration_sphere(vis_sphere_P, vis_sphere_R);
				const float dist = Device.vCameraPosition.distance_to(vis_sphere_P);
				const float falloff = ps_ssfx_volumetric.y -
				    std::min(std::max((dist - 20.f) * 0.01f, 0.f), 1.f) * ps_ssfx_volumetric.y;
				intensity = falloff;
				volumetric = falloff > 0.f;
			}
			if (volumetric)
			{
				//	The volumetric accumulator, with the scene depth attached
				//	so a body that relies on the depth test is occluded.
				r5_set_single_RT(rt_vol_spot->pRT, rt_Depth->pZRT);
				RCache.set_RT_apply();

				//	pfx_volumetric_mode 1: R4's accum_volumetric_lv in place of the
				//	slice stack, for exactly the lights the slice pass would have
				//	drawn a shadowed volume for (a spot with its map, or the point
				//	faces that rendered one). The light's colour composes as R4's
				//	lv body composes it - colour * intensity * distance * LOD * 0.33,
				//	the 0.33 being its own comparability scale against the SSFX
				//	volumetric, with no slice-quality or dim term - and the LOD fade
				//	rides in Ldynamic_color.w, where the body reads it. A face's
				//	LOD is its own sphere's, as the slice pass takes it.
				if (1 == ps_pfx_volumetric_mode && m_vol_lv_ready &&
				    ((is_spot && shadowed) || (!is_spot && point_shadow_active && point_any_face)))
				{
					const Fcolor& lvc = L->get_color();
					const float lv_range = L->get_range();
					const float lv_dist = L->get_volumetric_distance();
					const float lv_att_R = lv_dist * lv_range * .95f;
					const float lv_att = (lv_att_R > EPS_S) ? 1.f / (lv_att_R * lv_att_R) : 0.f;
					const Fvector& lv_pos = L->get_position();
					Fvector lv_base;
					lv_base.set(lvc.r, lvc.g, lvc.b);
					lv_base.mul(intensity * lv_dist * 0.33f);
					u32 lv_draws = 0;
					if (is_spot)
					{
						STextureList* lv_tex = g_vol_lv_tex[g_vol_lv_tex_cur];
						g_vol_lv_tex_cur ^= 1;
						r5_set_pass(g_vol_lv_state,
						            g_vol_lv_ps_bucket[r5_smap_bucket_index(rt_spot_smap->dwWidth)],
						            "r5_vol_lv", &g_vol_lv_table, lv_tex);
						const float lv_lod = L->get_LOD();
						Fvector lv_clr = lv_base;
						lv_clr.mul(lv_lod);
						r5_vol_lv_draw(light_vp, float(rt_spot_smap->dwWidth), R5_LV_CONE, lv_pos,
						               L->get_direction(), L->get_right(), lv_range, L->get_cone(),
						               lv_att, lv_clr, lv_lod);
						++lv_draws;
					}
					else
					{
						const Fvector lv_no_roll = {0.f, 0.f, 0.f};
						for (u32 f = 0; f < 6; ++f)
						{
							if (!face_rendered[f] || !rt_point_smap[f])
								continue;
							//	Each face samples its OWN depth image, so each draw takes a
							//	pointer-distinct list - see g_vol_spot_tex.
							g_vol_lv_tex_cur ^= 1;
							STextureList* lv_tex = g_vol_lv_tex[g_vol_lv_tex_cur];
							for (auto& kv : *lv_tex)
							{
								if (kv.first != g_vol_lv_smap_slot)
									continue;
								kv.second = rt_point_smap[f]->pTexture;
								break;
							}
							r5_set_pass(g_vol_lv_state,
							            g_vol_lv_ps_bucket[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)],
							            "r5_vol_lv", &g_vol_lv_table, lv_tex);
							Fvector lv_sphere_P;
							float lv_sphere_R;
							r5_light_spatial_sphere(R5_LV_SPHERE_PART, lv_pos, r5_lv_face_axis[f], lv_range,
							                        PI_DIV_2, lv_sphere_P, lv_sphere_R);
							const float lv_lod = CLight_R5::lod_from_sphere(lv_sphere_P, lv_sphere_R);
							Fvector lv_clr = lv_base;
							lv_clr.mul(lv_lod);
							r5_vol_lv_draw(face_xform[f], float(rt_point_smap[f]->dwWidth), R5_LV_SPHERE_PART,
							               lv_pos, r5_lv_face_axis[f], lv_no_roll, lv_range, PI_DIV_2,
							               lv_att, lv_clr, lv_lod);
							++lv_draws;
						}
						//	Both lists go back to the spot map: the next light through
						//	this pass alternates onto one of them and must not inherit a
						//	face's image.
						for (u32 list_i = 0; list_i < 2; ++list_i)
							for (auto& kv : *g_vol_lv_tex[list_i])
								if (kv.first == g_vol_lv_smap_slot)
								{
									kv.second = rt_spot_smap->pTexture;
									break;
								}
					}
					//	The same restore and counting the slice path ends with: the
					//	accumulator and depth come back for the next light, the light's
					//	scissor is re-applied, and the SSFX combine's "a local cone drew
					//	this frame" latch reads these counters.
					r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
					RCache.set_RT_apply();
					if (have_rect)
						RCache.set_Scissor(&rect, "r5_light_scissor(vol restore)");
					if (lv_draws > 0)
					{
						if (is_spot)
						{
							++n_vol_spot;
							++n_vol_spot_shadowed_draws;
						}
						else
						{
							++n_vol_point;
							++n_vol_point_shadowed;
						}
					}
					continue;
				}

				//	Colour, quality and slice count, composed in the order the
				//	light's own volumetric settings apply. Two arms - the
				//	distance-faded one and the light's authored quality - each
				//	with its own slice budget and its own normalising
				//	denominator, so slice count trades resolution for cost
				//	without changing how bright the volume reads.
				const Fcolor& vclr = L->get_color();
				const float vol_distance = L->get_volumetric_distance();
				//	The light's distance fade for the SINGLE-volume arms below
				//	(shadowed spot, and the point fallback that draws one whole
				//	volume). A shadowed point light's sub-volumes do NOT use
				//	this: R4 runs accum_volumetric once per OMNIPART child, so
				//	each wedge fades by its own face sphere - see the per-face
				//	loop's own derivation.
				const float vol_lod = L->get_LOD();
				Fvector L_clr;
				L_clr.set(vclr.r, vclr.g, vclr.b);
				L_clr.mul(vol_distance);

				int slices = 0;
				float quality = 0.f;
				if (ps_ssfx_volumetric.x <= 0.f)
				{
					quality = L->get_volumetric_quality();
					slices = int(float(R5_VOLUMETRIC_SLICES) * quality);
					slices = _max(10, slices);
					quality = float(slices) / float(R5_VOLUMETRIC_SLICES);
					L_clr.mul(L->get_volumetric_intensity());
					L_clr.mul(1.f / quality);
				}
				else
				{
					//	The dim applies to a light whose volume is tiled by
					//	sub-volumes, and to the player's own lamp, which is
					//	modelled far brighter than its in-cone contribution
					//	should read at eye distance.
					const float dim = (!is_spot || L->get_is_playerlight()) ? 0.2f : 1.f;
					quality = ps_ssfx_volumetric.z;
					slices = int(24.f * quality);
					L_clr.mul(intensity * dim);
					L_clr.mul(1.f / quality);
					quality = float(slices) / float(R5_VOLUMETRIC_SLICE_BUDGET);
				}
				//	Composed WITHOUT the fade so the per-face loop can apply
				//	its own; the single-volume arms take the whole-light value
				//	immediately below.
				const Fvector L_clr_base = L_clr;
				L_clr.mul(vol_lod);
				const float L_spec = u_diffuse2s(L_clr);
				//	Buffer bound only. The slice geometry is sized to the
				//	largest count either arm above can select, so this never
				//	fires for any in-range setting; it exists so an
				//	out-of-range console value cannot index past the buffer.
				//	The count and the fraction the colour was normalised by are
				//	left exactly as selected.
				slices = _min(slices, int(R5_VOLUMETRIC_SLICE_CAPACITY));
				if (slices <= 0)
					continue;

				//	Attenuation reach: the light's own range, shortened by its
				//	volumetric distance and by the same margin the surface pass
				//	applies.
				const float att_R = vol_distance * L->get_range() * .95f;
				const float att_factor = (att_R > EPS_S) ? 1.f / (att_R * att_R) : 0.f;
				const Fvector& posWS = L->get_position();

				//	n_vol_point/n_vol_point_shadowed must only count a light
				//	that actually issued at least one real r5_vol_draw_slices
				//	call this iteration - point_shadow_active/point_any_face
				//	only say a face's capture ran, not that this face's own
				//	sub-volume draw below actually fired.
				u32 point_face_draws = 0;
				//	Symmetric point: n_vol_spot must only count a light whose
				//	cone ACTUALLY drew - the is_spot branch below can be
				//	entered with shadowed==FALSE (never shadow-configured, or
				//	dropped on a genuinely empty capture) and drop straight
				//	through to the common tail with no r5_vol_draw_slices call
				//	at all.
				bool spot_face_drawn = false;
				if (!is_spot && point_shadow_active && point_any_face)
				{
					for (u32 f = 0; f < 6; ++f)
					{
						if (!face_rendered[f] || !rt_point_smap[f])
							continue;
						//	Each sub-volume samples its OWN depth image, so
						//	each draw needs a pointer-distinct list.
						g_vol_spot_tex_cur ^= 1;
						STextureList* vol_pt_tex = g_vol_spot_tex[g_vol_spot_tex_cur];
						for (auto& kv : *vol_pt_tex)
						{
							if (kv.first != g_vol_spot_smap_slot)
								continue;
							kv.second = rt_point_smap[f]->pTexture;
							break;
						}
						r5_set_pass(g_vol_spot_state,
						            g_vol_spot_ps_bucket[r5_smap_bucket_index(rt_point_smap[f]->dwWidth)],
						            "r5_vol_spot", &g_vol_spot_table, vol_pt_tex);
						Fvector sphere_P;
						float sphere_R;
						r5_light_spatial_sphere(R5_LV_SPHERE_PART, posWS, r5_lv_face_axis[f],
						                        L->get_range(), PI_DIV_2, sphere_P, sphere_R);
						//	This sub-volume's own fade. R4 evaluates get_LOD on
						//	the OMNIPART child that draws this wedge, and that
						//	child's registration sphere is the face sphere
						//	already derived just above for the slice march, so
						//	one sphere drives both. Ldynamic_color.w stays
						//	u_diffuse2s of the ALREADY-faded colour, the
						//	roughpow drive the mounted closure reads - see the
						//	surface arm's own note.
						const float face_vol_lod =
						    CLight_R5::lod_from_sphere(sphere_P, sphere_R);
						Fvector face_L_clr = L_clr_base;
						face_L_clr.mul(face_vol_lod);
						const float face_L_spec = u_diffuse2s(face_L_clr);
						//	This wedge's OWN axis, in the same view space
						//	posVS is in and matching the face_xform[f] handed
						//	in beside it - not the parent light's aim, which
						//	would fall the whole decomposition off against one
						//	face's direction.
						Fvector face_dir_vs;
						Device.mView.transform_dir(face_dir_vs, r5_lv_face_axis[f]);
						face_dir_vs.normalize_safe();
						r5_vol_draw_slices(face_xform[f], inv_view,
						                   float(rt_point_smap[f]->dwWidth), posWS, sphere_P,
						                   sphere_R, vol_distance, quality, slices, posVS,
						                   face_dir_vs, att_factor, face_L_clr, face_L_spec);
						++point_face_draws;
					}
					//	Both lists go back to the spot map immediately: the
					//	next light through this pass alternates onto one of them
					//	and must not inherit a sub-volume's image.
					for (u32 list_i = 0; list_i < 2; ++list_i)
						for (auto& kv : *g_vol_spot_tex[list_i])
							if (kv.first == g_vol_spot_smap_slot)
							{
								kv.second = rt_spot_smap->pTexture;
								break;
							}
					if (point_face_draws > 0)
						++n_vol_point_shadowed;
				}
				else if (is_spot && shadowed)
				{
					STextureList* vol_sp_tex = g_vol_spot_tex[g_vol_spot_tex_cur];
					g_vol_spot_tex_cur ^= 1;
					r5_set_pass(g_vol_spot_state,
					            g_vol_spot_ps_bucket[r5_smap_bucket_index(rt_spot_smap->dwWidth)],
					            "r5_vol_spot", &g_vol_spot_table, vol_sp_tex);
					Fvector sphere_P;
					float sphere_R;
					r5_light_spatial_sphere(R5_LV_CONE, posWS, L->get_direction(),
					                        L->get_range(), L->get_cone(), sphere_P, sphere_R);
					//	The spot's own aim in view space, the space posVS is in.
					Fvector spot_dir_vs;
					Device.mView.transform_dir(spot_dir_vs, L->get_direction());
					spot_dir_vs.normalize_safe();
					r5_vol_draw_slices(light_vp, inv_view,
					                   rt_spot_smap ? float(rt_spot_smap->dwWidth) : 1024.f,
					                   posWS, sphere_P, sphere_R, vol_distance, quality, slices,
					                   posVS, spot_dir_vs, att_factor, L_clr, L_spec);
					++n_vol_spot_shadowed_draws;
					spot_face_drawn = true;
				}


				//	Back to the accumulator for the rest of the light loop -
				//	loads rather than clears, exactly the render_spot_smap
				//	return above, and for the same reason: earlier lights'
				//	contributions must survive. The scene depth-stencil comes
				//	back with it, unconditionally: the mask passes that confine
				//	the next light test depth and write the stencil marker, and
				//	a colour-only rebind here silently disables both.
				r5_set_single_RT(rt_Accumulator->pRT, rt_Depth->pZRT);
				RCache.set_RT_apply();
				if (have_rect)
					RCache.set_Scissor(&rect, "r5_light_scissor(vol restore)");
				if (is_spot && spot_face_drawn)
					++n_vol_spot;
				else if (!is_spot && point_face_draws > 0)
					++n_vol_point;
			}
		}
	}

	//	Leave scissoring off behind us. The emissive pass re-attaches depth and
	//	draws into this same scope, and the UI path sets its own rect - a stale
	//	light rect here would clip whichever ran next.
	RCache.set_Scissor(nullptr, "r5_light_scissor(loop end)");
	//	R4's SSFX combine runs only when at least one local volumetric light
	//	actually produced a cone this frame; sun-only frames skip it.
	m_ssfxvol_active_frame = (n_vol_spot || n_vol_point) ? Device.dwFrame : u32(-1);

	//	Periodic log, wall-clock throttled so it prints at most once
	//	per second and reflects in-game values rather than the menu.
	//	Format mirrors R4's line (r4_R_render.cpp) for A/B diffs.
	static u32 accum_logged = 0;
	if (RenderDebug::Enabled() && r5_throttled(accum_logged, 1000))
	{
		//	The two lights that can flood the screen, with the values that
		//	decide whether they do. A light lights everything when its range is
		//	large enough that saturate(1 - distSq*invRangeSq) never falls off,
		//	or - spots only - when its cone is wide enough that cone_falloff
		//	saturates; a POINT light has no cone test at all, so range is the
		//	whole story for it. The counters cannot show this: they say a light
		//	was drawn, not how far it reached. What the renderer was HANDED
		//	versus what it kept. The counters below only see lights that
		//	already cleared the get_active() and POINT/SPOT filters, so a short
		//	list and an over-eager filter are indistinguishable from them - and
		//	R4's own overlay reports 44 lights rendered where this one reports
		//	20, which is either half the lights never reaching R5 or R5
		//	discarding them. This line decides which, and it is the only number
		//	that can.
		{
			u32 held = 0, inactive = 0, othertype = 0;
			for (CLight_R5* L : RImplementation.v_all_lights)
			{
				if (!L)
					continue;
				++held;
				if (!L->get_active())
					++inactive;
				else if (IRender_Light::POINT != L->get_type() && IRender_Light::SPOT != L->get_type())
					++othertype;
			}
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light list: %u held | %u inactive | %u neither point nor spot | %u reached the loop",
			    held, inactive, othertype, held - inactive - othertype);
		}

		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light extents: widest %s range %.1fm cone %.0fdeg | nearest %s dist %.2fm range %.1fm cone %.0fdeg",
		    dbg_widest_spot ? "spot" : "point", dbg_widest_range,
		    rad2deg(dbg_widest_cone),
		    dbg_nearest_spot ? "spot" : "point", dbg_nearest_dist,
		    dbg_nearest_range, rad2deg(dbg_nearest_cone));

		//	"total" mirrors the field added to R4's census so the two lines
		//	close the same accounting and abdiff.py can pair them directly.
		//	"casters" (was "statics"): (r5.cpp's r5_render_spot_smap_dynamic)
		//	folds the dynamic caster walk into these SAME
		//	n_smap_considered/n_smap_draws totals, so the old "statics" label
		//	had gone stale - it now reads static+dynamic combined, and
		//	"statics" told a reader checking acceptance (a moving NPC and a
		//	static box both casting into the same spot light) that dynamics
		//	were not being counted at all, which is no longer true. "casters"
		//	matches the term this file already uses for the identical
		//	static+dynamic sum (casters_considered/casters_drawn,
		//	r5_spot_shadow_probe's callers). A true statics/dynamics SPLIT
		//	still needs a third counter pair threaded through
		//	render_spot_smap's own signature (r5.h, not owned by this line's
		//	task either) to reach frame-wide totals here cleanly - but below
		//	gets the split PER SLOT via r5.cpp's own externs instead, without
		//	that signature change, so "casters" on the line below stays the
		//	combined total this comment describes while the per-slot table has
		//	the breakdown.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK lights: %u point, %u spot | %u shadowing | %u behind | %u offscreen | %u bounded | %u total | accum %s | smap %u shadowed (uncapped), %u casters, %u draws | vol %u spot + %u point",
		    n_point, n_spot, n_shadowing, n_behind, n_offscreen, n_bounded,
		    n_point + n_spot + n_behind + n_offscreen,
		    (!(m_accum_ready && g_accum_pt_unshadowed.ps != VK_NULL_HANDLE))
		        ? "OFF" : (r__vk_light_scissor ? "scissored" : "unscissored"),
		    n_smap_rendered, n_smap_considered, n_smap_draws,
		    n_vol_spot, n_vol_point);

		//	Admission: dropped-zero-caster counts whole spot lights AND
		//	individual point-light faces whose capture confirmed no
		//	static/dynamic caster and were not volumetric - excluded from
		//	accumulation entirely this frame, matching R4's lights_render.cpp.
		//	No degraded-truncated counterpart any more: a required local map
		//	never self-truncates on its own ring budget.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light admission: %u dropped-zero-caster",
		    n_dropped_zero_caster);

		//	Parity residual: how many lights the
		//	full admission drop (this loop's own call-site comment) removed
		//	before they ever reached a shadow/unshadowed classification -
		//	a DIFFERENT count from n_shadowing (which only tallies lights
		//	that survived to accumulate).
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light LOD admission: %u dropped (get_LOD() <= r2_shadow_lod_min)",
		    n_lod_dropped);

		//	Same admission walk, the fog-distance gate's own rejection count
		//	(n_fog_rejected's own declaration comment) - a separate R4 reason
		//	from the LOD drop just above. The cutoff and the farthest
		//	candidate the gate SAW are printed beside it because the count
		//	alone cannot distinguish a working gate with nothing to reject
		//	from a gate that never compares: only a farthest candidate
		//	BEYOND the cutoff makes a zero meaningful. Both n/a when no
		//	environment or no candidate existed, never a false 0 m.
		string32 fog_far_txt, fog_cut_txt;
		if (f_fog_farthest_sq < 0.f)
			xr_strcpy(fog_far_txt, "n/a");
		else
			xr_sprintf(fog_far_txt, sizeof(fog_far_txt), "%.1fm", _sqrt(f_fog_farthest_sq));
		if (fog_env)
			xr_sprintf(fog_cut_txt, sizeof(fog_cut_txt), "%.1fm", fog_env->fog_distance);
		else
			xr_strcpy(fog_cut_txt, "n/a (no env)");
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light fog admission: %u dropped of %u candidates (%u null-env) | fog_distance %s | farthest candidate %s",
		    n_fog_rejected, n_fog_candidates, n_fog_env_null, fog_cut_txt, fog_far_txt);

		//	Same admission walk, the sector-visibility gate's own count
		//	(n_sector_rejected's own declaration comment) - R4's OTHER AND
		//	term on the LOD gate's own admission line, not the fog gate
		//	above. admitted+rejected should sum to the population that
		//	reached this point (n_lod_dropped's own denominator minus
		//	n_lod_dropped), the same n_fog_candidates-style cross-check the
		//	fog line above supports.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light sector admission: %u admitted, %u rejected (owner sector unreached this frame)",
		    n_sector_admitted, n_sector_rejected);

		//	B2-1's five-branch census (r5_sectors.cpp's own declaration
		//	comment). The sum must equal every call this gate received this
		//	frame - n_sector_admitted+n_sector_rejected, the same population
		//	the line above counts - so a zero in any one branch is decidable
		//	rather than assumed; "recon" prints OK only when the two sides
		//	agree, never silently.
		const u32 sector_branch_sum = g_sector_admission_trivial + g_sector_admission_seed_unresolved +
		    g_sector_admission_walk_empty + g_sector_admission_visible + g_sector_admission_not_visible;
		const u32 sector_calls_total = n_sector_admitted + n_sector_rejected;
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK light sector census: %u trivial, %u seed-unresolved, %u walk-empty, %u visible, %u not-visible | recon %s (%u vs %u)",
		    g_sector_admission_trivial, g_sector_admission_seed_unresolved, g_sector_admission_walk_empty,
		    g_sector_admission_visible, g_sector_admission_not_visible,
		    (sector_branch_sum == sector_calls_total) ? "OK" : "MISMATCH", sector_branch_sum, sector_calls_total);

		//	Reflected/GI bounce-light draws this frame. Zero whenever r2_gi is
		//	off (the shipped default) - that is the correct off-state, not a
		//	missing feature; the suffix names which of the two it is.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK GI: %u reflected lights accumulated%s", n_gi_reflected,
		    ps_r2_ls_flags.test(R2FLAG_GI) ? "" : " (r2_gi off)");

		//	One row per spot light rendered this frame, up to
		//	R5_SPOT_SMAP_CENSUS_ROWS - the per-light CPU/ring/caster breakdown
		//	the original three-light-loss investigation needed. GPU for the
		//	SAME rows prints separately below, in r5_report_sentinels(TRUE)'s
		//	PassCost table, under the "spot smap begin N" rows
		//	VK_SpotSmapSlotName (vkRenderTarget.cpp) gives each row its own row
		//	for - see that function's header comment in vkRenderTarget.h for
		//	why GPU needed a different mechanism than CPU/ring did (the gpu1st
		//	per-frame-first-open-only limit). This loop is the periodic
		//	RenderDebug::Enabled() heartbeat, NOT r5_sentinels/ shutdown's on-demand full
		//	census - the measured policy records that gap rather than papering
		//	over it. "won" renamed nothing here - every row IS a light that
		//	rendered, the cap this table used to report against is gone.
		for (u32 i = 0; i < n_smap_rendered && i < R5_SPOT_SMAP_CENSUS_ROWS; ++i)
		{
			const R5_SpotSmapSlotCensus& e = spot_smap_census[i];
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK smap slot %u: rendered | cpu %.3fms | ring %u B | static %u/%u (ssa-rej %u) | dynamic %u/%u | "
			    "detail %s",
			    i, double(e.cpu_ticks) * 1000.0 / double(CPU::qpc_freq), (u32)e.ring_bytes,
			    e.static_considered, e.static_draws, e.static_ssa_rejected, e.dynamic_considered, e.dynamic_draws,
			    e.detail_ran ? "yes" : "no");
		}

		//	See clears_before_loop. Zero is correct; any non-zero value is a
		//	wipe inside the loop, and "last=accum" names rt_Accumulator as the
		//	target that received it.
		const u32 clears_in_loop = RenderScopeVK.ColorClearOpens() - clears_before_loop;
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK accum clears: %u in loop (0 expected) | last=%s | %u draws off-target",
		    clears_in_loop,
		    (rt_Accumulator && RenderScopeVK.LastColorClearView() == rt_Accumulator->pRT)
		        ? "accum" : "other",
		    n_wrong_rt);

		//	Per-term breakdown of the volumetric-cone gate (L->is_shadowing() &&
		//	m_vol_spot_ready && L->get_volumetric() &&
		//	ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS), see the gate's own
		//	comment at the call site for the R4 re-derivation) - "VK lights:"
		//	above already gives n_vol_spot (cones drawn) but not which of the
		//	other terms is the reason the rest did not. n_vol_shadowed here is
		//	a DIFFERENT count from the gate's is_shadowing() term: it is how many
		//	considered lights had this FRAME's 'shadowed' (the walk actually
		//	admitted/retained) true, a strict subset of is_shadowing()==true.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol: %u spot | %u shadowed | %u get_volumetric | ready=%s | R2FLAG_VOLUMETRIC_LIGHTS=%s | %u cones drawn",
		    n_vol_considered, n_vol_shadowed, n_vol_capable,
		    m_vol_spot_ready ? "yes" : "no",
		    ps_r2_ls_flags.test(R2FLAG_VOLUMETRIC_LIGHTS) ? "set" : "CLEAR",
		    n_vol_spot);
		//	Point-volumetric-shadow parity: POINT's own breakdown, same shape
		//	as the spot line above minus the 'shadowed' GATE term (still not
		//	part of either light type's draw gate - see the STAGE 3 DECISION
		//	comment on the gate itself) - but WITH a shadowed SAMPLE term now,
		//	split out post-draw instead: n_vol_point_shadowed counts cones that
		//	actually issued their per-face point-shadow draws
		//	(point_shadow_active && at least one face rendered this frame).
		//	No degraded-skipped count exists any more: a face's own map never
		//	self-truncates, so there is no partial-map case to skip.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol point: %u considered | %u get_volumetric | %u cones drawn (%u shadowed)",
		    n_vol_point_considered, n_vol_point_capable, n_vol_point, n_vol_point_shadowed);

		//	Paired local point/spot volumetric evidence lane - user-
		//	requested, R4 side is the matching DxLog in xrRenderPC_R4/
		//	r4_rendertarget_accum_spot.cpp's accum_volumetric/
		//	accum_volumetric_lv. Shared field order: spot then point, each
		//	considered/admitted/drawn/shadowed/degraded. considered = reached
		//	the volumetric gate at all; admitted = get_volumetric() TRUE
		//	(the light's own opt-in); drawn = shadowed, verified: the ONLY
		//	two r5_vol_draw_slices call sites in this file (point's per-face
		//	loop, spot's own branch) both live inside their type's own
		//	`shadowed`-gated branch - there is no third, unshadowed-fallback
		//	draw call anywhere in this function, so n_vol_spot/n_vol_point
		//	(the pre-existing "cones drawn" counters two lines up) count a
		//	gate-passed-but-neither-branch-fired NO-OP too, not a real draw,
		//	and are NOT reused here for that reason. Both degraded fields
		//	stay n/a: neither type has an unshadowed-fallback draw call to
		//	source a count from (R4's own accum_volumetric_lv comment
		//	carries the matching n/a), and point's own per-face caster walk
		//	no longer self-truncates, so there is no partial-map case left
		//	to skip.
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol local: spot considered=%u admitted=%u drawn=%u shadowed=%u degraded=n/a | "
		    "point considered=%u admitted=%u drawn=%u shadowed=%u degraded=n/a",
		    n_vol_considered, n_vol_capable, n_vol_spot_shadowed_draws, n_vol_spot_shadowed_draws,
		    n_vol_point_considered, n_vol_point_capable, n_vol_point_shadowed, n_vol_point_shadowed);
	}
}
//////////////////////////////////////////////////////////////////////////
//	R4's depth-downsample element, mounted whole: its own vertex body and its
//	own pixel body, both reflected into one table. The vertex stage is compiled
//	FIRST because the state block and the texture lists below are built from
//	that same table, and a table missing the vertex stage's names would program
//	the wrong slots.
BOOL CRenderTarget::halfdepth_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	if (!r5_screen_geom_ensure())
		return FALSE;

	g_halfdepth_vs = r5_corpus_vs("combine_1", "r5_half_depth_vs", g_halfdepth_table, g_halfdepth_vs);
	if (!g_halfdepth_vs)
		return FALSE;
	//	The plain corpus compile, not the AO helper: that helper's quality-define
	//	retry exists for the AO body, and this one reads no quality define.
	g_halfdepth_ps = r5_pp_corpus_compile("depth_downs", g_halfdepth_table, "r5_half_depth");
	if (VK_NULL_HANDLE == g_halfdepth_ps)
		return FALSE;

	//	R4's element state: no depth test, no depth write, no stencil, no blend,
	//	no culling. It binds no depth-stencil attachment either, so the stencil
	//	recipe is stated as off rather than left to a default.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	//	The three sampler names R4 registers on THIS element, no more: a bank
	//	wider than the element would program slots the body never reflected.
	//	No jitter sampler - this element requests none.
	{
		struct SampSpec { LPCSTR name; u32 min_mag; u32 mip; u32 addr; };
		static const SampSpec bank[] = {
			{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
			{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		};
		u32 programmed = 0;
		for (const SampSpec& s : bank)
		{
			const R_constant* C = g_halfdepth_table.get(s.name);
			if (!C)
				continue;
			const u32 slot = u32(C->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, s.min_mag);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.min_mag);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
			++programmed;
		}
		//	Smp_material wraps its W and is programmed by its own helper, which
		//	is why it is not in the bank above: that loop sets U and V only.
		r5_prog_smp_material(g_halfdepth_table, code);
		if (!programmed)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK half-depth: mounted depth_downs body reflected no known sampler");
			return FALSE;
		}
	}
	g_halfdepth_state = vkState::Create(code);
	if (!g_halfdepth_state)
		return FALSE;

	//	Two lists, one per exposure parity. This pass is the PRODUCER of the
	//	downsampled depth, so it binds no such name itself - R4's element does
	//	not either.
	for (STextureList*& list : g_halfdepth_tex)
	{
		xr_delete(list);
		list = xr_new<STextureList>();
	}
	auto bind_both = [](LPCSTR name, const ref_texture& tex) -> BOOL
	{
		const R_constant* C = g_halfdepth_table.get(name);
		if (!C || !tex)
			return FALSE;
		for (STextureList* list : g_halfdepth_tex)
			list->push_back(std::make_pair(u32(C->samp.index), tex));
		return TRUE;
	};
	if (!rt_Position || !bind_both("s_position", rt_Position->pTexture))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK half-depth: 's_position' missing from the mounted depth_downs reflection");
		return FALSE;
	}
	//	Exposure, the one slot that differs between the two lists, and a
	//	vertex-stage read. Absent metering leaves it on the pool's primed value
	//	rather than failing the pass.
	for (u32 parity = 0; parity < 2; ++parity)
	{
		const R_constant* C = g_halfdepth_table.get("s_tonemap");
		if (!C || !rt_LUM_pool[parity])
			continue;
		g_halfdepth_tex[parity]->push_back(
		    std::make_pair(u32(C->samp.index), rt_LUM_pool[parity]->pTexture));
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK half-depth: ready (%ux%u)", rt_half_depth->dwWidth, rt_half_depth->dwHeight);
	return TRUE;
}

//	Fills the downsampled depth from the G-buffer. Runs at the head of the AO
//	slot so both readers - the AO body in this same slot and the scene combine
//	later in the frame - see this frame's own values. The target's own extent is
//	the raster extent in this backend, so there is no viewport call: R4 shrinks
//	its viewport to match a target it created at full size, and this renderer
//	creates the target at the size it means to write.
void CRenderTarget::phase_downsamp()
{
	if (!Valid() || !rt_half_depth)
		return;
	if (!m_halfdepth_ready)
	{
		if (m_halfdepth_failed)
			return;
		m_halfdepth_ready = halfdepth_init();
		if (!m_halfdepth_ready)
		{
			m_halfdepth_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK half-depth: setup failed, s_half_depth stays on the stand-in");
			return;
		}
	}

	r5_set_single_RT(rt_half_depth->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("half depth begin", 0.f);

	const float hd_w = float(rt_half_depth->dwWidth);
	const float hd_h = float(rt_half_depth->dwHeight);
	const float sw = float(Device.dwWidth);
	const float sh = float(Device.dwHeight);

	RCache.set_States(g_halfdepth_state);
	RCache.set_VS(g_halfdepth_vs);
	RCache.set_PS((ID3DPixelShader*)g_halfdepth_ps, "r5_half_depth");
	RCache.set_Constants(&g_halfdepth_table);
	RCache.set_Textures(g_halfdepth_tex[m_lum_cur ^ 1]);

	//	A table built by direct reflection carries no binders, so this pass
	//	uploads every global the mounted closure reads. screen_res stays FULL
	//	screen even when the target is half of it: the body's tap offsets are
	//	G-buffer texel steps, not steps in this target.
	RCache.set_c("m_v2w", Device.mInvView);
	RCache.set_c("m_inv_V", Device.mInvView);
	RCache.set_c("screen_res", sw, sh, 1.f / sw, 1.f / sh);
	//	R4's binder_pos_decompress_params formula, NOT 1.f/mProject._22 - see
	//	phase_ssao's own note just below in this file for why those two are
	//	exact sign negations of each other.
	const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
	const float horz_tan = -vert_tan / Device.fASPECT;
	RCache.set_c("pos_decompression_params", horz_tan, vert_tan,
	             (2.f * horz_tan) / sw, (2.f * vert_tan) / sh);
	//	"ssfx_jitter" needs no manual upload here - see
	//	r5_accum_set_corpus_constants' own note: r5_attach_standard_binders
	//	wires the DX/VK standard binder onto this table too, and
	//	set_Constants above already dispatched it before this draw.

	//	R4's quad for this element: the position's xy is ALREADY clip space and
	//	its zw carries the G-buffer coordinate, which is what the mounted vertex
	//	body forwards; the coordinate pair carries the noise tile, scaled by THIS
	//	target's extent over the noise texture's size. Corner order is the one
	//	the shared quad index buffer assumes. Colour is declared and unread.
	const float scale_X = hd_w / float(TEX_jitter);
	const float scale_Y = hd_h / float(TEX_jitter);
	u32 Offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_screen_geom.stride(), Offset);
	pv->set(-1.f, 1.f, 0.f, 1.f, 0u, 0.f, scale_Y); pv++;
	pv->set(-1.f, -1.f, 0.f, 0.f, 0u, 0.f, 0.f); pv++;
	pv->set(1.f, 1.f, 1.f, 1.f, 0u, scale_X, scale_Y); pv++;
	pv->set(1.f, -1.f, 1.f, 0.f, 0u, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, g_screen_geom.stride());

	//	Geometry before the draw: the mounted vertex body has a real input
	//	signature and the pipeline is built against the bound declaration.
	RCache.set_Geometry(g_screen_geom);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}



//	rt_ssao's identity: fully unoccluded. The composite samples this target as
//	s_occ for the whole session once it exists, and an existing-but-unwritten
//	target is undefined image memory that the composite's unbound-slot guard
//	cannot answer for - so a frame that will not draw AO still owes the target
//	its 1.0. Forced open with no draw, because a clear armed and never consumed
//	leaks into whichever scope opens next.
static void r5_ssao_clear_identity(ref_rt& rt_ssao)
{
	if (!rt_ssao)
		return;
	r5_set_single_RT(rt_ssao->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssao identity", 1.0f);
	RCache.set_RT_apply();
}

//////////////////////////////////////////////////////////////////////////
//	Ambient occlusion into rt_ssao. Runs after the base pass, which is what
//	makes the G-buffer complete, and before the composite, which consumes
//	the result; the exposure meter reads the composed image and so needs no
//	ordering of its own against this.
//
//	Layout is the scope machinery's job, not this function's: opening this
//	scope moves the G-buffer out to shader-read and rt_ssao to colour
//	attachment, and the next scope change moves rt_ssao back. The compute
//	family bypasses that entirely and writes rt_ssao as a storage image.
//
//	Cleared to 1.0 - no occlusion - so a frame in which this does not draw
//	still reads identity, and the composite's own guard turns an unbound
//	slot into 1.0 as well. Losing AO must cost AO, never the frame.
void CRenderTarget::phase_ssao()
{
	//	The console can express an AO configuration this device cannot adopt
	//	until it restarts, and silently dropping that request is worse than
	//	refusing it loudly. Read the console flags live rather than the
	//	cached shader options, because those are frozen at engine start and
	//	so can never disagree with themselves. Ahead of the rt_ssao early-out
	//	below, so an off-to-on request - where no target exists at all - is
	//	still caught.
	{
		const BOOL live_on = (ps_r_ssao != 0);
		const BOOL live_hdao = live_on && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HDAO);
		const BOOL live_hbao = live_on && !live_hdao && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HBAO);
		//	R4's own derivation of the two gates that decide whether the
		//	classic pass runs at all, read LIVE here so a console change to
		//	either one is reported rather than silently deferred.
		const BOOL live_blur = live_on && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_BLUR);
		const BOOL live_opt = live_on && !live_hdao &&
		                      ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_OPT_DATA);
		const u32 live_mode = !live_on ? 0
		                    : live_hdao ? 2
		                    : (live_hbao || live_opt || !live_blur) ? 0 : 1;
		const BOOL live_ultra = (live_mode == 2) && (ps_r_ssao > 3);
		if ((live_mode != m_ssao_mode || live_ultra != m_ssao_ultra) &&
		    r5_report_once("VK AO: console setting differs from the active target", 5))
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "VK AO: console AO setting no longer matches the active target - "
			    "off/on and quality/ultra apply at the next display restart; "
			    "switching between the SSAO and HDAO families needs a full engine "
			    "restart");
	}

	if (!Valid() || !rt_ssao)
		return;

	if (!m_ssao_ready)
	{
		//	Latched both ways: a persistent failure must not recompile and
		//	reprint every frame, and a target rebuild must retry cleanly.
		//	Either way the target still owes the composite its identity - the
		//	clear below the drawing path is never reached from here.
		if (m_ssao_failed)
		{
			r5_ssao_clear_identity(rt_ssao);
			return;
		}
		m_ssao_ready = ssao_init();
		if (!m_ssao_ready)
		{
			m_ssao_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK AO: setup failed, ambient occlusion disabled");
			r5_ssao_clear_identity(rt_ssao);
			return;
		}
	}

	if (m_ssao_ultra)
	{
		//	Storage-image write, not a colour attachment, so none of the
		//	attachment/clear machinery below applies. The dispatch call closes
		//	whatever rendering scope was open and owns the layout transitions
		//	itself; no scope or barrier code belongs here.
		RCache.set_CS((ID3D11ComputeShader*)g_ssao_cs, "r5_hdao_ultra");
		RCache.set_States(g_ssao_state);
		RCache.set_Constants(&g_ssao_cs_table);
		RCache.set_Textures(g_ssao_cs_tex);
		RCache.set_c("screen_res", float(Device.dwWidth), float(Device.dwHeight),
		             1.f / float(Device.dwWidth), 1.f / float(Device.dwHeight));
		//	One group per output tile, ceil-divided so the edge tiles are
		//	covered; the kernel bounds-checks its own writes.
		const u32 gx = (Device.dwWidth + 31) / 32;
		const u32 gy = (Device.dwHeight + 31) / 32;
		RCache.Compute(gx, gy, 1);
		return;
	}

	r5_set_single_RT(rt_ssao->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssao begin", 1.0f);

	//	The raster extent is the bound target's, which is not always the
	//	screen: the mounted ssao family rasterises at half the screen on each
	//	axis. The G-buffer constants below stay full-screen regardless,
	//	because that is the space the G-buffer is in.
	const float ao_w = float(rt_ssao->dwWidth);
	const float ao_h = float(rt_ssao->dwHeight);
	const float sw = float(Device.dwWidth);
	const float sh = float(Device.dwHeight);

	RCache.set_States(g_ssao_state);

	//	Mounted family: R4's own vertex body over R4's own quad stream.
	RCache.set_VS(g_ssao_vs);
	RCache.set_PS((ID3DPixelShader*)g_ssao_ps, "r5_ssao");
	RCache.set_Constants(&g_ssao_table);
	//	The finished exposure entry, not the one this frame's meter is still
	//	writing - the vertex stage samples it.
	RCache.set_Textures(g_ssao_tex[m_lum_cur ^ 1]);

	//	R4's field-of-view compensation on both kernel scalars: the tangent
	//	ratio against a fixed reference angle keeps the sampling radius the
	//	same angular size at any zoom level.
	const float ref_tan = tan(deg2rad(67.5f));
	const float fov_tan = tan(deg2rad(Device.fFOV));
	RCache.set_c("ssao_noise_tile_factor", 2.0f * ref_tan / fov_tan);
	RCache.set_c("ssao_kernel_size", 150.0f * ref_tan / fov_tan);
	//	Uploaded because R4 uploads them from its own AO phase. Neither is
	//	declared by the stock body; both stay, because a body reached through
	//	the VFS may declare either and an upload by name costs nothing when
	//	the name is absent.
	RCache.set_c("m_v2w", Device.mInvView);
	RCache.set_c("resolution", ao_w, ao_h, 1.f / ao_w, 1.f / ao_h);
	//	Console strength knob, same bind-by-name contract.
	RCache.set_c("ssao_strength", ps_r__ssao_strength);
	//	The engine-bound globals any mounted G-buffer consumer needs. R4
	//	supplies them through its blender's standard binders; a table built by
	//	direct reflection carries no binders at all, so this pass uploads them
	//	itself. All three describe the SCREEN, not this pass's smaller raster
	//	extent, because the mounted body scales its own screen-space position
	//	into G-buffer space and needs the G-buffer's units here.
	RCache.set_c("m_inv_V", Device.mInvView);
	RCache.set_c("screen_res", sw, sh, 1.f / sw, 1.f / sh);
	//	R4's binder_pos_decompress_params formula (r4.cpp/r5.cpp
	//	cl_pos_decompress_params) verbatim, NOT 1.f/mProject._22: those are
	//	exact negations of each other (build_projection_HAT, _matrix.h, sets
	//	_22 = +cot(fovY/2)), so the old formula mirrored gbd.P.xy for every
	//	AO-reconstructed pixel this pass feeds into s_occ, which combine_1.ps
	//	samples for its ambient occlusion term.
	const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
	const float horz_tan = -vert_tan / Device.fASPECT;
	RCache.set_c("pos_decompression_params", horz_tan, vert_tan,
	             (2.f * horz_tan) / sw, (2.f * vert_tan) / sh);
	//	"ssfx_jitter" needs no manual upload here - see
	//	r5_accum_set_corpus_constants' own note: r5_attach_standard_binders
	//	wires the DX/VK standard binder onto this table too, and
	//	set_Constants above already dispatched it before this draw.

	//	R4's quad: clip-space corners in.xy, the G-buffer texcoord in.zw, and
	//	the jitter texcoord tiled by the raster extent over the noise texture's
	//	own size. Corner order is LB, LT, RB, RT, which is the winding the
	//	shared quad index buffer assumes. The mounted vertex body passes .xy
	//	straight to clip space apart from flipping y, so these are normalised
	//	device coordinates and not pixels.
	const float scale_X = ao_w / float(TEX_jitter);
	const float scale_Y = ao_h / float(TEX_jitter);
	u32 Offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_screen_geom.stride(), Offset);
	pv->set(-1.f, 1.f, 0.f, 1.f, 0, 0.f, scale_Y); pv++;
	pv->set(-1.f, -1.f, 0.f, 0.f, 0, 0.f, 0.f); pv++;
	pv->set(1.f, 1.f, 1.f, 1.f, 0, scale_X, scale_Y); pv++;
	pv->set(1.f, -1.f, 1.f, 0.f, 0, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, g_screen_geom.stride());

	//	Geometry before the draw: the mounted vertex body has a real input
	//	signature and the pipeline is built against the bound declaration.
	RCache.set_Geometry(g_screen_geom);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

void CRenderTarget::phase_composite()
{
	if (!Valid())
		return;

	//	Ends the scene scope, which is what moves the G-buffer targets to
	//	shader-read. With the bloom set alive the composite writes its dual
	//	output offscreen - the LDR frame and the pre-curve high image - and
	//	phase_combine_final owns the swapchain. Without it, the composite
	//	reopens on the swapchain image directly, the pre-bloom frame shape.
	//
	//	Reopened on LOAD over the pair the combine staging already cleared: the
	//	sky this pass blends against is sitting in slot 0, and the scene
	//	depth-stencil is attached because the pass tests the geometry stencil
	//	written during the G-buffer phase. Nothing is cleared here and no depth
	//	clear is armed - either would discard exactly what the pass reads.
	if (m_bloom_ok)
	{
		RCache.set_RT(rt_scene->pRT, 0);
		RCache.set_RT(rt_bloom_src->pRT, 1);
		RCache.set_RT(nullptr, 2);
		RCache.set_RT(nullptr, 3);
		RCache.set_ZB(rt_Depth->pZRT);
	}
	else
		RCache.set_RT_present();

	//	TWO ARMS, and only one of them is a mounted pass. A visualiser frame
	//	goes to the engine diagnostic pass, which owns every mode; every normal
	//	frame goes to the mounted combine, which carries no debug branch.
	const BOOL scene_dbg = r__vkdebug_gbuffer ? TRUE : FALSE;
	if (scene_dbg)
	{
		if (m_scene_debug_failed)
			return;
		if (!m_scene_debug_ready)
		{
			m_scene_debug_ready = scene_debug_init();
			if (!m_scene_debug_ready)
			{
				m_scene_debug_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK scene debug: setup failed, visualiser unavailable");
				return;
			}
		}
		//	INVESTIGATED (CombineAmbientProbe): whether modes 6-8 can honestly
		//	stop being unavailable now that every tree G-buffer INPUT has
		//	measured sound. Verdict: still no, and for a sharper reason than
		//	"it would require reproducing the mounted lighting response" -
		//	hdiffuse (the hemi/ambient term these modes would show) IS a real,
		//	locally-computed value, but it lives ENTIRELY inside the MOUNTED
		//	r3\combine_1.ps's own main(), produced by calling r3\hmodel.h's
		//	hmodel() (hmodel.h:20-171) and consumed two lines later
		//	(combine_1.ps:208) - never written to a G-buffer target, a spare
		//	constant, or any other channel this embedded diagnostic PS (which
		//	runs as a SEPARATE draw and never calls hmodel() at all) can read.
		//	Two ways exist to expose it and both are out of reach here:
		//	(1) reimplement hmodel()/Amb_BRDF() inline in this embedded PS -
		//	explicitly forbidden (a mode "that would need one reports
		//	UNAVAILABLE instead of a plausible picture", this file's own
		//	rule two lines below); (2) add an early-return debug arm INSIDE
		//	combine_1.ps itself, gated on a NEW compile-only define so it is
		//	provably absent from R4's compile and from R5's own shipping
		//	compile of the same file (only a lazily-built, r__vkdebug_gbuffer-
		//	gated THIRD pipeline variant would ever pass that define) - this
		//	is architecturally sound (it would reuse the SAME _out{low,high}
		//	MRT shape the file already declares, so no render-target/pipeline-
		//	attachment change is needed even for the debug pipeline object)
		//	but requires editing combine_1.ps, and this port's own brief
		//	scopes this file's edits to r5_rendertarget.cpp/.h and holds the
		//	mounted combine/hmodel shaders READ-ONLY. Not applied. A future
		//	pass authorised to touch that file has the concrete patch point
		//	already found: insert the debug return right after combine_1.ps:206
		//	(`hdiffuse.rgb = max(0.0f, hdiffuse.rgb);`) and before line 208's
		//	`color = L.rgb + hdiffuse.rgb`, returning `float4(hdiffuse, 1.0)`
		//	raw (unclamped - ambient legitimately exceeds 1.0, combine_1.ps's
		//	own comment at line 205) instead of tonemapping it.
		//	The visualiser must not answer a question it cannot answer. The retired
		//	modes needed the lighting response reproduced in engine source, or
		//	named a sky-layer target this renderer has no producer for; the pass
		//	draws its unavailable pattern and says why, once per selection.
		static int s_dbg_unavailable_logged = 0;
		const int dbg_mode = r__vkdebug_gbuffer;
		if ((6 == dbg_mode || 7 == dbg_mode || 8 == dbg_mode || 11 == dbg_mode) &&
		    s_dbg_unavailable_logged != dbg_mode)
		{
			s_dbg_unavailable_logged = dbg_mode;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "VK scene debug: mode %d unavailable - %s", dbg_mode,
			    (11 == dbg_mode) ? "no sky-layer target exists in this renderer"
			                     : "it would require reproducing the mounted lighting response");
		}
	}
	else
	{
		if (m_composite_failed)
			return;
		if (!m_composite_ready)
		{
			m_composite_ready = composite_init();
			if (!m_composite_ready)
			{
				m_composite_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK scene combine: setup failed, scene will not reach the screen");
				return;
			}
		}
	}

	//	R4's own dynamic quad for this element: clip-space corners with the
	//	noise tiling factor on the second coordinate set.
	const float comb_scale_X = float(Device.dwWidth) / float(TEX_jitter);
	const float comb_scale_Y = float(Device.dwHeight) / float(TEX_jitter);
	u32 comb_offset = 0;
	if (!scene_dbg)
	{
		FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_scene_combine.geom.stride(), comb_offset);
		pv->set(-1.f, 1.f, 0.f, 1.f, 0u, 0.f, comb_scale_Y); pv++;
		pv->set(-1.f, -1.f, 0.f, 0.f, 0u, 0.f, 0.f); pv++;
		pv->set(1.f, 1.f, 1.f, 1.f, 0u, comb_scale_X, comb_scale_Y); pv++;
		pv->set(1.f, -1.f, 1.f, 0.f, 0u, comb_scale_X, 0.f); pv++;
		RCache.Vertex.Unlock(4, g_scene_combine.geom.stride());
	}

	if (scene_dbg)
	{
		RCache.set_States(g_scene_debug_state);
		RCache.set_VS(g_comp_vs);
		RCache.set_PS((ID3DPixelShader*)g_scene_debug_ps, "r5_scene_debug");
		RCache.set_Constants(&g_comp_table);
	}
	else
	{
		//	Geometry before the vertex body: the mounted entry declares a real
		//	input signature and the pipeline is built against the bound
		//	declaration.
		RCache.set_States(g_scene_combine.state);
		RCache.set_Geometry(g_scene_combine.geom);
		RCache.set_VS(g_scene_combine.vs);
		RCache.set_PS((ID3DPixelShader*)g_scene_combine.ps, "r5_scene_combine");
		RCache.set_Constants(&g_scene_combine.table);
	}


	//	The lighting terms, set by name AFTER set_Constants so they override
	//	whatever the generic standard binders resolved: the values below are
	//	this pass's own, and the debug arm's embedded table carries no binders
	//	at all. Every name here is a declaration in the resolved combine
	//	closure; a missed one leaves the previous pass's value live in the ring.
	const CEnvDescriptorMixer& E = *g_pGamePersistent->Environment().CurrentEnv;
	//	Sun_dir is the direction the light travels, and the G-buffer normal is
	//	view-space, so negate into "towards the sun" and rotate into view.
	Fvector sun_v;
	Device.mView.transform_dir(sun_v, RImplementation.GetSunDirection());
	sun_v.invert();
	sun_v.normalize_safe();
	RCache.set_c("L_sun_dir_v", sun_v.x, sun_v.y, sun_v.z, 0.f);
	//	.w USED to carry R4's L_spec for the sun (u_diffuse2s of the colour)
	//	for the combine's separate sun-specular term. That term is gone: the
	//	winning corpus shades the sun through compute_lighting/Lit_BRDF, which
	//	produces one finished radiance with the specular lobe already summed
	//	in, so nothing reads L_sun_color.w now and it is uploaded as 0 rather
	//	than left looking live. The roughpow input that DOES still need
	//	u_diffuse2s of the adapted sun colour rides in rain_params.z, ungated -
	//	see its own DEVIATION note below. R4 PARITY: the combine's L_sun_color
	//	comes from the shared binder (Blender_Recorder_StandartBinding.cpp
	//	cl_sun0_color), which on R2+ uploads the RAW descriptor colour; the
	//	r2_sun_lumscale adaptation belongs to the ADAPTED LIGHT (Light_DB.cpp)
	//	and reaches shaders only as Ldynamic_color. An earlier revision scaled
	//	this constant too, reasoning from the adapted light; RenderDoc
	//	(dx_sun_shaft_working vs vk_sun_shaft_bug, 2026-09-05) measured the
	//	combine's L_sun_color at DX 0.4325 vs VK 0.9379 - 2.17x, the lumscale.
	//	Raw here, matching the binder. The m_bSUN zero stays (R4's binder is
	//	ungated, a residual divergence only when the sun is off): zeroing the
	//	colour zeroes the whole sun term (direction alone contributes nothing
	//	at zero colour), so L_sun_dir_v above is left set. Still calling set_c
	//	on the disabled path matters: r5_set_scene_shadow_constants's own
	//	comment records that skipping set_c leaves the previous pass's block
	//	live in the ring, a stale-ring bug, not a neutral one.
	const float sun_x = RImplementation.m_bSUN ? E.sun_color.x : 0.f;
	const float sun_y = RImplementation.m_bSUN ? E.sun_color.y : 0.f;
	const float sun_z = RImplementation.m_bSUN ? E.sun_color.z : 0.f;
	RCache.set_c("L_sun_color", sun_x, sun_y, sun_z, 0.f);
	//	The moving cloud projection the sun term is modulated by. Shared with
	//	the sun accumulation, which needs the same matrix in the same frame.
	RCache.set_c("m_sunmask", r5_sun_clouds_xform(false));
	RCache.set_c("L_hemi_color", E.hemi_color.x, E.hemi_color.y, E.hemi_color.z, 0.f);
	//	R4's ambclr, verbatim this time: ambient is DOUBLED and floored at
	//	0.001 before the (lumscale_amb + nv lum_factor) multiplier
	//	(r4_rendertarget_phase_combine.cpp). The undoubled value ran ambient
	//	at HALF R4's - the same halving class as the sun lumscale gap, and
	//	the remaining chunk of the VK-darker-than-DX delta.
	const float amb_k = ps_r2_sun_lumscale_amb + g_pGamePersistent->nv_shader_data.lum_factor;
	RCache.set_c("L_ambient",
	             _max(E.ambient.x * 2.f, 0.001f) * amb_k,
	             _max(E.ambient.y * 2.f, 0.001f) * amb_k,
	             _max(E.ambient.z * 2.f, 0.001f) * amb_k, 0.f);

	//	The sun AS A LIGHT, which is a different constant pair from the
	//	L_sun_color/L_sun_dir_v terms above: the resolved combine closure feeds
	//	Ldynamic_dir straight into plight_infinity, which negates it itself, so
	//	this is the direction the light TRAVELS - rotated into view space and
	//	normalized, never inverted. Inverting here lights the scene from below.
	//	Ldynamic_color carries the adapted sun colour with its u_diffuse2s
	//	specular in w, and is deliberately NOT gated on m_bSUN: w drives the
	//	BRDF's roughness exponent, which must hold its value on a sunless frame.
	const Fcolor sun_clr = RImplementation.GetSunColor();
	Fvector sun_dir_v;
	Device.mView.transform_dir(sun_dir_v, RImplementation.GetSunDirection());
	sun_dir_v.normalize();
	RCache.set_c("Ldynamic_dir", sun_dir_v.x, sun_dir_v.y, sun_dir_v.z, 0.f);
	RCache.set_c("Ldynamic_color", sun_clr.r, sun_clr.g, sun_clr.b,
	             u_diffuse2s(sun_clr.r, sun_clr.g, sun_clr.b));

	RCache.set_c("fog_color", E.fog_color.x, E.fog_color.y, E.fog_color.z, 0.f);
	//	R4's rain_params constant, set by name like the other lighting terms:
	//	(x = rain density, y = accumulated wetness). The shared binder does
	//	reach the mounted table now, but this upload still overrides it because
	//	x and z below are NOT what that binder computes; a missing set here is
	//	exactly the stale-ring failure class this file's constants comment
	//	warns about. x carries
	//	ps_ssfx_gloss_method's selection, not always raw density, and y carries
	//	wetness_factor. NEITHER has a shader consumer any more: the winning
	//	lmodel.h and hmodel.h never call calc_rain or terrain_apply_rain, so
	//	wetness reaches neither the direct nor the ambient response. They stay
	//	set as R4 declares them because .z shares the register and a partially
	//	uploaded float4 is the stale-ring bug this comment already warns about.
	//	z is NEW, and it is the second (and last) C++ deviation the ambient
	//	hmodel port needs. DEVIATION, called out on purpose: ES pbr_brdf.h's
	//	calc_rough builds its exponent as roughpow = 0.5 / max(0.001, 1 -
	//	Ldynamic_color.w) and in r3's combine_1.ps that channel is u_diffuse2s
	//	of the ADAPTED sun colour, uploaded with NO sun-presence test at all
	//	(r4_rendertarget_phase_combine.cpp: L_clr from Lights.sun_adapted,
	//	L_spec = u_diffuse2s(L_clr), straight into sunclr.w). L_sun_color.w
	//	cannot serve as that input: above deliberately zeroes it when !m_bSUN,
	//	because the SAME channel drives this shader's sun specular and must die
	//	with the sun. Reusing it made roughpow collapse to 0.5 on every sunless
	//	frame while DX11 held its value - and under the live SSFX gloss method
	//	u_diffuse2s does not read the colour at all (r2_types.h is a pure
	//	ps_ssfx_gloss_minmax / ps_ssfx_gloss_factor expression), so DX11's
	//	roughpow is identical day and night. Sunless frames came out measurably
	//	rougher than DX11. So .z carries the UNGATED scalar: the same adapted-
	//	colour chain sun_x/sun_y/sun_z use above (E.sun_color *
	//	ps_r2_sun_lumscale * ps_r2_sun_lumscale_color, Light_DB's adaptation),
	//	minus the m_bSUN ternary, fed through the very same u_diffuse2s R4
	//	calls. Not a surrogate and not a guess - the source expression,
	//	ungated. It is a separate channel rather than an edit to L_sun_color.w
	//	precisely so the sun terms keep their gate untouched. w remains free.
	const float rain_params_x = (ps_ssfx_gloss_method == 0)
	                                 ? E.rain_density
	                                 : g_pGamePersistent->Environment().wetness_factor;
	const float gloss_ungated = u_diffuse2s(
	    E.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
	    E.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
	    E.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z);
	RCache.set_c("rain_params", rain_params_x,
	             g_pGamePersistent->Environment().wetness_factor, gloss_ungated, 0.f);

	//	Same shape cl_fog_params records: (-n*r, n, f, r) with r = 1/(f-n), so
	//	the shader's saturate(depth*r - n*r) matches what the r3 shaders see.
	const float n = E.fog_near, f = E.fog_far;
	const float r = (f > n) ? 1.f / (f - n) : 0.f;
	RCache.set_c("fog_params", -n * r, n, f, r);

	//	These names are declarations in the resolved combine closure; their
	//	sources are console globals registered by xrRender_console.cpp. The
	//	standard binders supply them on the mounted arm, and this block still
	//	sets them so the debug arm's embedded table - which has no binders at
	//	all - sees the same values.
	extern Fvector4 ps_ssfx_il_setup1;
	extern float ps_ssfx_hud_hemi;
	RCache.set_c("ssfx_il_setup", ps_ssfx_il);
	RCache.set_c("ssfx_il_setup2", ps_ssfx_il_setup1);
	RCache.set_c("ssfx_hud_hemi", ps_ssfx_hud_hemi, 0.f, 0.f, 0.f);
	RCache.set_c("ssfx_fog", ps_ssfx_fog);
	//	The two SSFX vectors the winning BRDF itself reads, rather than the
	//	combine around it: ssfx_lightsetup_1 is pbr_brdf_character.h's _ls
	//	(specular intensity / light-hue preservation, consumed by Lit_BRDF) and
	//	ssfx_florafixes_2 is common_brdf.h's SSS (scatter strength / sun-tint
	//	weight). Both are ordinary console globals with R4 standard binders
	//	that this blenderless pass never receives, so they are set by name here
	//	- and by r5_set_accum_recon_constants for the accumulation passes,
	//	which run the very same helpers. Not optional: _ls treats an all-zero
	//	ssfx_lightsetup_1 as "unset" and falls back to (1, 1), which is a
	//	VISIBLY different specular response from the shipped (0.35, 0.5) -
	//	leaving these unuploaded would silently pick the fallback instead of
	//	the corpus value.
	extern Fvector4 ps_ssfx_lightsetup_1;
	extern Fvector4 ps_ssfx_florafixes_2;
	RCache.set_c("ssfx_lightsetup_1", ps_ssfx_lightsetup_1);
	RCache.set_c("ssfx_florafixes_2", ps_ssfx_florafixes_2);
	//	One spare-channel runtime twin for the pinned combine arms. Both same-frame
	//	producer completions, their final targets, the HudMask target, and the
	//	live fog constant are required; otherwise the shader selects its exact
	//	legacy s_occ/radial-fog arm and never samples an absent descriptor.
	const bool winner_arms_active = !Device.m_SecondViewport.IsSVPFrame() &&
	                                RImplementation.o.ssfx_ao && ps_ssfx_ao.y > 0.f &&
	                                m_ssfxao_ready && rt_ssfx_temp &&
	                                RImplementation.o.ssfx_il && ps_ssfx_il.x > 0.f && ps_ssfx_il.y > 0.f &&
	                                m_ssfxil_ready && rt_ssfx_temp2 &&
	                                rt_MotionVectors && ps_ssfx_fog.x > 0.f;

	//	The number three fixes were built on without ever being checked: if
	//	fog_far is far beyond the objects that turn white, they are only
	//	half-fogged and the fault is `lit` being too bright, not the fog
	//	blend target. The white tower and trees sit at 550-600 m, so this
	//	prints the band and what fog does to it.
	//	Periodic, not one-shot: fog and sky colour track the weather, so a
	//	value printed at startup says nothing about the frame in a
	//	screenshot taken minutes later.
	static u32 fog_logged = 0;
	if (RenderDebug::Enabled() && r5_throttled(fog_logged, 1000))
	{
		//	Wall clock, not frames: at the framerate validation leaves, 600 frames
		//	is a minute and a half, and the only value that ever reached the log
		//	was the menu's - which then got compared against DX11's in-game one.
		auto fog_at = [&](float z) { return (z * r - n * r < 0.f) ? 0.f : ((z * r - n * r > 1.f) ? 1.f : z * r - n * r); };
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK fog: near %.1f far %.1f density %.3f | f(300m) %.2f f(575m) %.2f f(900m) %.2f",
		    n, f, E.fog_density, fog_at(300.f), fog_at(575.f), fog_at(900.f));
		//	Same fields the R4 -dxdebug line carries, so one grep compares the two
		//	renderers instead of comparing a number against a memory of one.
		//	'cubes-prerepoint' on purpose: this runs before the g_env0/g_env1
		//	repoint further down, so it reads whatever LAST frame's
		//	repoint left behind, not this frame's. Not the authoritative
		//	signal - that is the 'VK composite: env=... mixer_env=...' line
		//	below the repoint, which also splits mixer-source from
		//	renderer-repoint state; this one exists only to correlate
		//	against the ambient colour actually pushed this same tick.
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ambient: env_color %.3f %.3f %.3f w %.3f | cubes-prerepoint %s %s | lumscale_hemi %.2f",
		    (E.hemi_color.x * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
		    (E.hemi_color.y * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
		    (E.hemi_color.z * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi, E.weight,
		    (g_env0 && g_env0->surface_get_raw()) ? "bound" : "MISSING",
		    (g_env1 && g_env1->surface_get_raw()) ? "bound" : "MISSING",
		    ps_r2_sun_lumscale_hemi);
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK fog: fog_color %.3f %.3f %.3f, sun %.3f %.3f %.3f, hemi %.3f %.3f %.3f, exposure %.2f",
		    E.fog_color.x, E.fog_color.y, E.fog_color.z,
		    E.sun_color.x, E.sun_color.y, E.sun_color.z,
		    E.hemi_color.x, E.hemi_color.y, E.hemi_color.z, ps_r2_tonemap_middlegray);
		//	The two ambient inputs the assignment's own brief names and the
		//	existing lines above do not yet cover: L_ambient AFTER amb_k (the
		//	value the shader actually reads, not E.ambient's raw form - the
		//	'VK water-env:' line below prints the raw one for the R4-record
		//	parity, this prints the resolved one), and Ldynamic_color/dir as
		//	THIS pass uploads them. Ldynamic_color's stand-in test is
		//	"all-zero": GetSunColor() (r5.cpp) returns Fcolor(0,0,0,0) when
		//	Environment().CurrentEnv is null or the environment records no
		//	sun colour, the same zero a genuinely absent/occluded sun would
		//	also legitimately produce, so a zero here is reported as
		//	'zero (no sun or environment gap - ambiguous)' rather than a false
		//	positive/negative either way. NOT the tree fault's own consumer:
		//	combine_1.ps's only use of Ldynamic_color/Ldynamic_dir is inside
		//	`#ifdef USE_R2_STATIC_SUN`, which the shader-permutation telemetry
		//	upstream of this file already proved is NOT defined in the
		//	resolved combine variant - so THIS upload is dead for the pixel
		//	that actually reaches the screen; accum_sun.ps's own separate
		//	Ldynamic_color/dir upload (r5_set_scene_shadow_constants and the
		//	sun-accumulation call sites, not here) is what actually lights the
		//	sun term. Printed anyway because the brief asks for it by name and
		//	a reader comparing this line against R4's identical dead upload
		//	(r4_rendertarget_phase_combine.cpp's own sunclr/sundir, same
		//	shader, same dead branch) should see the same zero-or-not verdict
		//	on both sides.
		const bool ldyn_stand_in = sun_clr.r <= 0.f && sun_clr.g <= 0.f && sun_clr.b <= 0.f;
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK ambient2: L_ambient(resolved) %.3f %.3f %.3f amb_k %.3f | Ldynamic_color %.3f %.3f %.3f w %.3f (%s) | "
		    "Ldynamic_dir %.3f %.3f %.3f | combine_1.ps consumer: dead (USE_R2_STATIC_SUN not defined)",
		    _max(E.ambient.x * 2.f, 0.001f) * amb_k, _max(E.ambient.y * 2.f, 0.001f) * amb_k,
		    _max(E.ambient.z * 2.f, 0.001f) * amb_k, amb_k,
		    sun_clr.r, sun_clr.g, sun_clr.b, u_diffuse2s(sun_clr.r, sun_clr.g, sun_clr.b),
		    ldyn_stand_in ? "zero (no sun or environment gap - ambiguous)" : "real",
		    sun_dir_v.x, sun_dir_v.y, sun_dir_v.z);
	}

	//	R4 pair: CRender::render_forward's "R4 water-env:" record
	//	(r4_R_render.cpp) - same fields, same order, same units, same 1 Hz
	//	cadence, so one grep lines the two renderers up. Deliberately the RAW
	//	mixer values, pre-lumscale, exactly as R4 prints them: the record
	//	compares the weather each renderer was handed, not each renderer's own
	//	scaling chain - the scaled forms are the set_c calls around it. `n`/`f`
	//	are this pass's own fog_near/fog_far, R4's mixer->fog_near/fog_far.
	//	`fog_plane n/a` is literal in both: neither renderer has one to report.
	//	Unconditional once per second rather than change-filtered: a suppressed
	//	R5 line beside a printed R4 one reads as "the pass did not run", which
	//	is the one thing this record exists to rule out.
	static u32 water_env_logged = 0;
	if (RenderDebug::Enabled() && r5_throttled(water_env_logged, 1000))
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK water-env: wi %.4f | L_amb (%.3f %.3f %.3f) | L_sun (%.3f %.3f %.3f) | sundir (%.3f %.3f %.3f) | fog_c (%.3f %.3f %.3f) | fog_p (%.3f %.3f %.3f %.3f) | L_hemi (%.3f %.3f %.3f) | fog_plane n/a",
		    E.m_fWaterIntensity,
		    E.ambient.x, E.ambient.y, E.ambient.z,
		    E.sun_color.x, E.sun_color.y, E.sun_color.z,
		    E.sun_dir.x, E.sun_dir.y, E.sun_dir.z,
		    E.fog_color.x, E.fog_color.y, E.fog_color.z,
		    n, f, E.fog_density, 0.f,
		    E.hemi_color.x, E.hemi_color.y, E.hemi_color.z);


	//	The cube tint, verbatim from r4_rendertarget_phase_combine.cpp:
	//	hemi_color doubled, then doubled again by the hemi lumscale, with the
	//	weather blend weight in w. The shader squares the product, which is
	//	why these factors look large on their own.
	RCache.set_c("env_color",
	    (E.hemi_color.x * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
	    (E.hemi_color.y * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
	    (E.hemi_color.z * 2.f + EPS) * 2.f * ps_r2_sun_lumscale_hemi,
	    E.weight);
	//	Distortion strength in UV, zero when nothing distortive drew. 0.05 is
	//	the shipped value from r3/common_defines.h:def_distort, not tuned
	//	here; 0.03 was a 40% under-refraction on every distort element.
	//	Read only by the composite's R5_NO_BLOOM arm now - the normal path
	//	applies distortion in the mounted final element, which compiles the
	//	distortion define in. Kept because that arm is the whole fallback
	//	when the bloom set fails.
	RCache.set_c("c_distort", RImplementation.m_distort_active ? 0.05f : 0.f, 0.f, 0.f, 0.f);

	//	The diagnostic's own selector and the engine-owned globals any mounted
	//	G-buffer consumer needs. This pass has no blender, so no standard binder
	//	ever fires for it, and the resolved decode reads all three: an unset name
	//	leaves the previous pass's block live in the ring rather than reading
	//	zero. Uploaded by name and unconditionally - a name the resolved closure
	//	does not declare costs nothing, and which names it declares is the
	//	closure's decision, not this call site's.
	if (scene_dbg)
	{
		//	X is the mode; y tells the occlusion mode which producer is live,
		//	the same condition the mounted combine's own arm selection uses.
		RCache.set_c("dbg_params", float(r__vkdebug_gbuffer),
		             winner_arms_active ? 1.f : 0.f, 0.f, 0.f);
		const float dbg_sw = float(Device.dwWidth), dbg_sh = float(Device.dwHeight);
		RCache.set_c("screen_res", dbg_sw, dbg_sh, 1.f / dbg_sw, 1.f / dbg_sh);
		//	R4's binder_pos_decompress_params formula (r4.cpp/r5.cpp
		//	cl_pos_decompress_params), NOT 1.f/mProject._22: build_projection_HAT
		//	(_matrix.h) sets _22 = +cot(fovY/2), the exact negation of R4's
		//	VertTan = -tan(fovY/2). The two manual copies earlier in this file
		//	(phase_downsamp, phase_ssao) and r5_accum_set_corpus_constants
		//	carried the wrong (positive) sign, mirroring gbd.P.xy for every
		//	AO/accumulation read;
		//	this debug-arm copy is fixed to match for consistency, though it
		//	feeds only the visualiser, not the mounted combine.
		const float dbg_vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
		const float dbg_horz_tan = -dbg_vert_tan / Device.fASPECT;
		RCache.set_c("pos_decompression_params", dbg_horz_tan, dbg_vert_tan,
		             (2.f * dbg_horz_tan) / dbg_sw, (2.f * dbg_vert_tan) / dbg_sh);
		//	This renderer never jitters the render projection, so the offset is
		//	zero and only the trailing control channels carry a value.
		RCache.set_c("ssfx_jitter", 0.f, 0.f, ps_ssfx_taa.x, ps_ssfx_taa.w);
	}

	r5_set_scene_shadow_constants(m_smap_size, rt_smap, m_smap_minmax_generated);
	//	The cube aliases own no surface of their own. The weather mixer holds
	//	the blended sky cubes and swaps them as the weather moves, so the
	//	surfaces have to be re-pointed every frame; R4 does exactly this with
	//	t_envmap_0/1 in its combine. Left unset, both slots resolve to the 1x1
	//	black fallback, every ambient sample reads zero, and all lit geometry
	//	turns black while the sky still looks correct because it is a separate
	//	layer. That is a whole-frame failure that presents as a lighting bug,
	//	so the binding is done here rather than once at init: a surface
	//	captured at init goes stale on the next blend. Split into mixer-source
	//	vs renderer-repoint state on purpose: ONLY the 'VK ambient... cubes-
	//	prerepoint' line far above still reads g_env0/g_env1 before
	//	this repoint runs (labelled as such, and non-authoritative). The
	//	envcube self-check block just below (env_s0/env_s1 and water
	//	env_s0/env_s1 rows) was relocated here, AFTER this repoint,
	//	specifically so its img/view/DIFFERS-vs-same fields reflect THIS
	//	frame's g_env0/g_env1, not last frame's - closing the diagnostic-vs-
	//	binding ambiguity a pre-repoint read would leave open. dbg_mixer_e0/e1
	//	(and their AND, dbg_env_bound) are the mixer's OWN sky_r_textures_env
	//	surfaces, read fresh this frame BEFORE surface_set - i.e. the same
	//	quantity the composite log below labels 'mixer_env'. The actual post-
	//	repoint g_env0/ g_env1 state is read inline at that same log call
	//	(AFTER surface_set has run), labelled 'env'; nothing here caches it,
	//	the print reads the live aliases directly. Together they are the
	//	authoritative discriminator: mixer bound with g_env MISSING pins the
	//	renderer-side repoint (surface_set two lines below) as broken; mixer
	//	MISSING pins the weather mixer (CEnvDescriptor::sky_texture_env /
	//	dxEnvDescriptorMixerRender::lerp, dxEnvironmentRender.cpp) as never
	//	having had a real cube to hand over this run.
	bool dbg_env_bound = false;
	bool dbg_mixer_e0 = false, dbg_mixer_e1 = false;
	if (E.m_pDescriptorMixer)
	{
		dxEnvDescriptorMixerRender& mixer =
		    *(dxEnvDescriptorMixerRender*)(&*E.m_pDescriptorMixer);
		//	Owned here now: the aliases outlived their old creator, and the
		//	reflection pass that reads them takes whatever this repoint leaves.
		if (!g_env0)
			g_env0.create(r2_T_envs0);
		if (!g_env1)
			g_env1.create(r2_T_envs1);
		ID3DBaseTexture* e0 = mixer.sky_r_textures_env[0].second->surface_get();
		ID3DBaseTexture* e1 = mixer.sky_r_textures_env[1].second->surface_get();
		dbg_mixer_e0 = (e0 != nullptr);
		dbg_mixer_e1 = (e1 != nullptr);
		dbg_env_bound = dbg_mixer_e0 && dbg_mixer_e1;
		g_env0->surface_set(e0);
		g_env1->surface_set(e1);
		//	Surface_get AddRefs on R5 exactly as it does on D3D, deliberately,
		//	so the caller still owes a release. It is spelled through the
		//	registry rather than _RELEASE because a Vulkan image is an opaque
		//	handle with no Release method. Omitting it leaks two image
		//	references per composited frame, so the sky cubes never reach zero
		//	on unload.
		TexturesVK.Release(e0);
		TexturesVK.Release(e1);
	}
	//	The env-cube state both consumer paths actually bind, dumped together
	//	so a defect report pins the blame in one place. The composite samples
	//	env_s0/env_s1 along the world normal (upper hemisphere only); water.ps
	//	samples the same cubes along the reflection vector, which at grazing
	//	incidence lands in the cube's lower hemisphere. The sampler and the
	//	view are what this renderer controls; the cube content is the
	//	loader's. Wall-clock throttled like the lines above. Deliberately
	//	placed AFTER the g_env0/g_env1 repoint just above (was before it
	//	until this comment), so 'img'/'view' below are THIS frame's state,
	//	not last frame's; the identity check against the mixer's own
	//	textures is the self-check, DIFFERS means the slot is not reading
	//	the weather cube at all, and that reading is now current-frame.
	static u32 envcube_logged = 0;
	if (RenderDebug::Enabled() && r5_throttled(envcube_logged, 1000))
	{
		auto addr_name = [](u32 mode) -> LPCSTR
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
		};
		//	Each row resolves its own sampler slot from its own constants. The
		//	slot that filters a texture is the SAMPLER constant's reflected
		//	index - the draw path looks samplers up by sampler constant
		//	(vkDraw.cpp find_sampler), never by texture constant - so the state
		//	printed is the one the draw path actually binds. The texture
		//	constant's index rides along as provenance, and a row whose
		//	constant is missing prints slot-unknown rather than a number that
		//	belongs to a different constant.
		auto dump_slot = [&](LPCSTR row, const ref_texture& tex, const ref_texture& mixer_tex,
		                     const vkState* st, R_constant_table* ct,
		                     LPCSTR sampler_name, LPCSTR tex_name)
		{
			CTexture* t = tex._get();
			CTexture* m = mixer_tex._get();
			const VkImage img = t ? (VkImage)t->surface_get_raw() : VK_NULL_HANDLE;
			const VkImage mimg = m ? (VkImage)m->surface_get_raw() : VK_NULL_HANDLE;
			u32 w = 0, h = 0, mips = 0;
			const BOOL known = TexturesVK.DescOf(img, w, h, mips);
			u32 sampler_slot = u32(-1);
			u32 tex_slot = u32(-1);
			if (ct)
			{
				if (const R_constant* S = ct->get(sampler_name))
					sampler_slot = u32(S->samp.index);
				if (const R_constant* T = ct->get(tex_name))
					tex_slot = u32(T->samp.index);
			}
			VK_SamplerDesc sd;
			char sdesc[128];
			if (u32(-1) == sampler_slot)
				xr_strcpy(sdesc, "slot-unknown");
			else if (!st)
				xr_strcpy(sdesc, "no-state");
			else if (sampler_slot >= R5_MAX_SAMPLER_SLOTS ||
			         !SamplerCacheVK.Find(st->samplers[R5_SS_PIXEL][sampler_slot], sd))
				xr_strcpy(sdesc, "no-sampler");
			else
				xr_sprintf(sdesc, sizeof(sdesc), "filter 0x%02X aniso %u lod %g..%g addr %s/%s/%s",
				           sd.filter, sd.maxAnisotropy, sd.minLod, sd.maxLod,
				           addr_name(sd.addressU), addr_name(sd.addressV), addr_name(sd.addressW));
			char ts[16], ss[16];
			if (u32(-1) == tex_slot)
				xr_strcpy(ts, "?");
			else
				xr_sprintf(ts, sizeof(ts), "%u", tex_slot);
			if (u32(-1) == sampler_slot)
				xr_strcpy(ss, "?");
			else
				xr_sprintf(ss, sizeof(ss), "%u", sampler_slot);
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK envcube: %s '%s' img %p %ux%u mips %u %s view %p | mixer %p %s | "
			    "tex '%s' t%s smp '%s' t%s %s",
			    row, t ? t->cName.c_str() : "?", (void*)img, w, h, mips,
			    known ? "reg" : "unknown", (void*)TexturesVK.View(img),
			    (void*)mimg, (img == mimg) ? "same" : "DIFFERS",
			    tex_name, ts, sampler_name, ss, sdesc);
		};
		//	What the pass actually bound at a constant's slot, so a row can
		//	compare the bound cube against the mixer's own texture.
		auto bound_tex = [](const SPass* P, u32 slot) -> ref_texture
		{
			if (P && P->T._get())
				for (const auto& pr : *P->T)
					if (pr.first == slot)
						return pr.second;
			return ref_texture();
		};
		//	The composite samples its G-buffer through smp_base and its cubes
		//	through smp_env; the state at the SAMPLER constant's slot is what
		//	filters env_s0/env_s1 at draw time.
		//	The water pass samples its cubes through the SAME env_s0/env_s1
		//	texture objects the composite does (screenspace_common.h's
		//	calc_envmap, water.ps's only env read) with its own smp_base
		//	sampler - there is no separate "s_env0"/"s_env1" declaration
		//	anywhere in the shader corpus; a lookup under that name always
		//	misses the constant table and reads back a null texture, which
		//	is a diagnostic bug, not a binding one (see the DIFFERS rows
		//	this used to print unconditionally). The first live surface's
		//	element carries both. m_water is still populated at this point
		//	in the frame - the walk clears it next frame - and when it is
		//	empty water_ct stays null, which dump_slot's own `if (ct)`
		//	guard reports as 'slot-unknown' (both tex and sampler slot
		//	stay u32(-1)), not a distinct 'no-state' string - 'no-state'
		//	is dump_slot's OWN separate case for a resolved sampler slot
		//	with no vkState to look it up in. The census line just below
		//	makes which of the two actually happened explicit.
		const SPass* water_pass = nullptr;
		R_constant_table* water_ct = nullptr;
		const vkState* water_state = nullptr;
		if (!RImplementation.m_water.empty())
		{
			const ShaderElement* e = RImplementation.m_water[0].e;
			if (e && !e->passes.empty())
			{
				water_pass = e->passes[0]._get();
				water_ct = water_pass->constants._get();
				//	SPass::state is the shared SState wrapper; the vkState
				//	inside is what the draw path keys the sampler slots on.
				const SState* ss = water_pass->state._get();
				if (ss)
					water_state = (const vkState*)ss->state;
			}
		}
		//	Direct census of the water gate itself: the two rows below can only
		//	ever resolve a slot when water_ct is non-null, and that depends on
		//	m_water being non-empty in the first place. m_water is filled
		//	exclusively by r5.cpp's static walk, gated on `E->flags.isWater &&
		//	o.ssfx_water`, and o.ssfx_water is an install-time detection of
		//	whether the WINNING shader corpus even ships r3/ssfx_water.ps - not
		//	a runtime toggle. With that module absent (or simply no water in
		//	view this throttled tick) water draws through the ordinary forward
		//	list instead and m_water stays empty, which is indistinguishable
		//	from a real lookup failure in the two rows below without this line:
		//	they would both print '?' / slot-unknown either way. Printed once
		//	here rather than guessed from the rows' symptoms.
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK envcube: water gate m_water=%u pass=%s ct=%s state=%s",
		    u32(RImplementation.m_water.size()), water_pass ? "yes" : "no",
		    water_ct ? "yes" : "no", water_state ? "yes" : "no");
		if (E.m_pDescriptorMixer)
		{
			dxEnvDescriptorMixerRender& mixer =
			    *(dxEnvDescriptorMixerRender*)(&*E.m_pDescriptorMixer);
			//	The pass that actually samples the cubes is the mounted combine,
			//	through its own sampler and its own aliases - the diagnostic table
			//	declares neither, so reading it here would print unknown forever.
			dump_slot("env_s0", g_scene_env0, mixer.sky_r_textures_env[0].second,
			          g_scene_combine.state, &g_scene_combine.table, "smp_base", "env_s0");
			dump_slot("env_s1", g_scene_env1, mixer.sky_r_textures_env[1].second,
			          g_scene_combine.state, &g_scene_combine.table, "smp_base", "env_s1");
			//	The water rows check the cubes the water pass actually bound,
			//	not $user$sky0. On THIS install the mounted water shader is
			//	ssfx_water.ps, whose reflection carries NO env_s0/env_s1 at
			//	all (it reflects via s_water_ssr/s_water_ssr_noblur) - the
			//	rows would read a null lookup forever, a designed absence,
			//	not a binding failure (run 063329's all-'?' spam). Rows are
			//	emitted ONLY when the water table actually reflects env_s0
			//	(legacy water.ps corpora); otherwise a one-time note replaces
			//	the per-tick noise.
			const R_constant* wc0 = water_ct ? water_ct->get("env_s0") : nullptr;
			const R_constant* wc1 = water_ct ? water_ct->get("env_s1") : nullptr;
			if (wc0 || wc1)
			{
				ref_texture we0, we1;
				if (wc0) we0 = bound_tex(water_pass, u32(wc0->samp.index));
				if (wc1) we1 = bound_tex(water_pass, u32(wc1->samp.index));
				dump_slot("water env_s0", we0, mixer.sky_r_textures_env[0].second,
				          water_state, water_ct, "smp_base", "env_s0");
				dump_slot("water env_s1", we1, mixer.sky_r_textures_env[1].second,
				          water_state, water_ct, "smp_base", "env_s1");
			}
			else if (water_ct)
			{
				static bool s_water_env_na_logged = false;
				if (!s_water_env_na_logged)
				{
					s_water_env_na_logged = true;
					VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
					    "VK envcube: water env rows n/a - mounted water shader reflects no env_s0/env_s1 (SSFX water uses SSR reflections)");
				}
			}
		}
	}

	//	[m_lum_cur ^ 1], NOT [m_lum_cur]: the slot phase_frame_begin pointed
	//	t_LUM_dest at, so the sky and the geometry are exposed by the SAME
	//	scale. Reading the other entry left the sky one adaptation step behind
	//	the geometry it fogs into, and the fog blend then converged geometry
	//	onto a differently-exposed destination: a horizon seam that breathes
	//	with the adaptation and disappears whenever the exposure is settled.
	//	phase_luminance writes [m_lum_cur] LATER this frame - it runs after
	//	this pass now, because it meters this pass's own output - and flips the
	//	parity as its last act, so next frame both readers land on what it just
	//	wrote. R4's arrangement exactly: sky2.vs and combine_1 read one scale,
	//	and the luminance chain that produces the next one runs downstream of
	//	both. -dxdebug only, throttled to ~1/s. Separates the several
	//	independent ways this pass can emit a black lit frame while forward-
	//	drawn layers survive, which is one symptom with several causes and no
	//	way to tell them apart from a screenshot: env=0 both cube ALIASES
	//	(g_env0/g_env1, what the composite and water shaders actually sample)
	//	fell back to the 1x1 black texture AFTER this frame's repoint, so every
	//	ambient sample reads zero. mixer_env=0 the weather mixer itself had no
	//	real cube to hand over this frame (content/load-order, not this
	//	renderer). mixer_env=1 with env=0 pins the repoint (surface_set just
	//	above) itself as the failure. lum=0 the metered scale is dead and the
	//	shader is on the fallback exposure - adaptation lost, not blackness by
	//	itself smask=0 no sun cascade drew, so scene_shadow shadows everything
	//	Logged together because one dark frame is consistent with any of them
	//	and each has a different fix - the distinction a screenshot cannot
	//	make.
	if (RenderDebug::Enabled())
	{
		static u32 next_composite_probe = 0;
		if (r5_throttled(next_composite_probe, 1000))
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK composite: env=%d (g_env0=%s g_env1=%s) mixer_env=%d (e0=%s e1=%s) | lum=%d | mid=%.3f | smask=0x%x | gbuf=%d",
			    ((g_env0 && g_env0->surface_get_raw()) && (g_env1 && g_env1->surface_get_raw())) ? 1 : 0,
			    (g_env0 && g_env0->surface_get_raw()) ? "bound" : "MISSING",
			    (g_env1 && g_env1->surface_get_raw()) ? "bound" : "MISSING",
			    dbg_env_bound ? 1 : 0,
			    dbg_mixer_e0 ? "bound" : "MISSING", dbg_mixer_e1 ? "bound" : "MISSING",
			    m_lum_ready ? 1 : 0, ps_r2_tonemap_middlegray,
			    RImplementation.m_smap_active_mask, r__vkdebug_gbuffer);
	}

	//	The exposure entry the mounted arm reads; the diagnostic has its own
	//	single list and no parity to pick.
	if (scene_dbg)
	{
		RCache.set_Textures(g_scene_debug_tex);
		//	The diagnostic body draws the vertex-id fullscreen triangle it was
		//	written for; it declares no vertex input.
		RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
	}
	else
	{
		RCache.set_Textures(g_scene_combine.tex[m_lum_cur ^ 1]);
		//	R4's own indexed call over the quad locked above.
		RCache.Render(D3DPT_TRIANGLELIST, comb_offset, 0, 4, 0, 2);
	}
}

//////////////////////////////////////////////////////////////////////////
//	The forward pass draws AFTER the composite, into the image the composite
//	just tonemapped: rt_scene while the bloom set is alive, the swapchain
//	otherwise. That is the binding R4's forward block makes with rt_Generic_0 in
//	r4_rendertarget_phase_combine.cpp. rt_Depth stays attached so the scene
//	still occludes the blended geometry: the base pass wrote it, nothing has
//	cleared or rewritten it since, and the scope switch here re-attaches it
//	with a LOAD op, so the depth survives into the forward draw.
//	The scope change happens at the first forward draw, not here: set_RT and
//	set_ZB only stage the bindings, and RenderScopeVK::Set is what ends the
//	swapchain scope, moves rt_Depth back to an attachment and reopens on the
//	swapchain with the depth attached.
void CRenderTarget::phase_forward_begin(BOOL with_heat)
{
	if (!Valid())
		return;
	//	The LDR image the composite just wrote: rt_scene when the bloom set
	//	is alive (R4 binds rt_Generic_0 here and its bloom source never sees
	//	render_forward), THIS frame's active target otherwise -
	//	FrameLoopVK.ActiveColorView() rather than a raw
	//	HWVK.swapchain_views[image_index] read, so a presentation-suppressed
	//	frame (m_bloom_ok false, e.g. the SVP/PDA scope-camera path) forwards
	//	into the offscreen final-frame target it actually opened its scope on,
	//	not into a swapchain image this frame never acquired.
	ID3DRenderTargetView* const rt0 = m_bloom_ok
	                     ? rt_scene->pRT
	                     : (ID3DRenderTargetView*)FrameLoopVK.ActiveColorView();
	//	Slot 2, not r5_set_single_RT: R4's own forward/rain bind is
	//	u_setrt(rt_Generic_0, 0, rt_ssfx_motion_vectors, HW.pBaseZB) - a
	//	3-attachment forward set with slot 1 unused, not the 4-attachment
	//	G-buffer layout phase_scene_begin uses (rt_MotionVectors at slot 3
	//	there). The rain draw's pixel shader (effects_rain.ps) writes
	//	velocity/mask into SV_Target2 (N0.w); this is that destination. LOAD,
	//	not CLEAR - no ClearNextOpen call here, matching r5_set_single_RT's own
	//	default - so phase_scene_begin's already-written motion vectors survive
	//	into this scope instead of being discarded. The backend keeps this
	//	honest: VK_RenderScope::Set preserves slot indices (a former compaction
	//	bug placed this at physical index 1 and silently dropped the SV_Target2
	//	write). With with_heat FALSE (the water draw) the null slot-1 hole is
	//	core-legal WITHOUT
	//	VK_EXT_dynamic_rendering_unused_attachments only because NULL-ness and
	//	pipeline formats stay exactly paired: the hole keeps
	//	VK_FORMAT_UNDEFINED in the scope's format array, the PSO key carries
	//	all four per-index formats, and vkPipeline zeroes the hole's blend
	//	write mask (see VK_RenderScope::Set's own comment for the VUID-family
	//	rationale).
	//	Slot 1: rt_Heat for the forward set (R4 u_setrt(rt_Generic_0, rt_Heat,
	//	rt_ssfx_motion_vectors, HW.pBaseZB)), LOAD like the others so the
	//	G-buffer's heat mask survives; a hot emitter's SV_Target1 lands in it.
	RCache.set_RT(rt0, 0);
	RCache.set_RT(with_heat ? rt_Heat->pRT : nullptr, 1);
	RCache.set_RT(rt_MotionVectors->pRT, 2);
	RCache.set_RT(nullptr, 3);
	RCache.set_ZB(rt_Depth->pZRT);

	static bool motion_attachment_logged = false;
	if (!motion_attachment_logged)
	{
		motion_attachment_logged = true;
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK forward: motion-vectors bound as colour attachment 2 (LOAD, slot indices preserved)");
	}
}

//////////////////////////////////////////////////////////////////////////
//	The bloom chain init: three MOUNTED pixel shaders, their engine-owned
//	ring adapters, states and lists. Fails as a unit - a half-ready chain
//	would blur one axis only - and the failure costs bloom alone:
//	phase_combine_final's no-bloom list keeps the frame.
//
//	MIGRATED then CORRECTED: r3\bloom_build.ps, r3\bloom_filter.ps and
//	r3\bloom_filter_f.ps replaced the three embedded LPCSTR bodies, and both
//	VERTEX halves are now mounted too - blender_bloom_build.cpp names
//	stub_notransform_build for cases 0/3/4 (build and the two fast filters)
//	and stub_notransform_filter for cases 1/2 (the separable gauss), fed by
//	R4's own v_build/v_filter dynamic quads. The engine-written ring adapters
//	that briefly stood in for those stubs are gone; see the R4'S
//	BLOOM/LUMINANCE VERTEX STREAMS header for why the substitution was not
//	acceptable even though its arithmetic matched.
BOOL CRenderTarget::composite_bloom_init()
{
	if (!r5_bloom_geom_ensure())
		return FALSE;
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	One compile of each stub PER PASS, handles passed by reference so a
	//	re-init recycles pool slots - r5_corpus_vs's header has the reason
	//	(the vertex reflection, screen_res here, must land in THIS pass's
	//	table because R_constants::set dispatches on RC_dest_vertex).
	struct BloomStage { SVS** vs; VkShaderModule* ps; R_constant_table* table;
	                    LPCSTR vs_name; LPCSTR ps_name; LPCSTR dbg; };
	const BloomStage stages[3] = {
		{&g_bloom_build_vs, &g_bloom_build_ps, &g_bloom_build_table,
		 "stub_notransform_build", "bloom_build", "r5_bloom_build"},
		{&g_bloom_filter_vs, &g_bloom_filter_ps, &g_bloom_filter_table,
		 "stub_notransform_filter", "bloom_filter", "r5_bloom_filter"},
		{&g_bloom_fast_vs, &g_bloom_fast_ps, &g_bloom_fast_table,
		 "stub_notransform_build", "bloom_filter_f", "r5_bloom_fast"},
	};
	for (const BloomStage& s : stages)
	{
		*s.vs = r5_corpus_vs(s.vs_name, s.dbg, *s.table, *s.vs);
		if (!*s.vs)
			return FALSE;
		*s.ps = r5_pp_corpus_compile(s.ps_name, *s.table, s.dbg);
		if (VK_NULL_HANDLE == *s.ps)
			return FALSE;
	}

	//	BUILD DOES NOT BLEND. blender_bloom_build.cpp case 0 reads r_Pass(...
	//	FALSE /*fog*/, FALSE /*ztest*/, FALSE /*zwrite*/, FALSE /*ABlend*/,
	//	D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA): the sixth positional is the
	//	blend enable and it is FALSE, which leaves those two factors as inert
	//	legacy. R5 had it TRUE, so the chain head accumulated over its own
	//	previous contents and bloom read hotter and laggier than DX11's.
	//	f_bloom_factor still rides b_params.w exactly as R4 sends it. All three
	//	are therefore the plain no-blend fixed-function recipe, and
	//	r5_pp_prog_samplers programs each reflected bank sampler at its own
	//	reflected slot with R4's semantics (smp_rtlinear = LINEAR/CLAMP) - the
	//	local make_state lambda this replaced hardcoded that one name.
	if (!r5_pp_fixed_function_state(g_bloom_build_table, "smp_rtlinear", g_bloom_build_state) ||
	    !r5_pp_fixed_function_state(g_bloom_filter_table, "smp_rtlinear", g_bloom_filter_state) ||
	    !r5_pp_fixed_function_state(g_bloom_fast_table, "smp_rtlinear", g_bloom_fast_state))
		return FALSE;
	if (!g_bloom_build_state || !g_bloom_filter_state || !g_bloom_fast_state)
		return FALSE;

	auto bind_rt = [](R_constant_table& table, STextureList*& list, LPCSTR name, ref_rt& rt) -> BOOL
	{
		R_constant* C = table.get(name);
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK bloom: '%s' missing from reflection", name);
			return FALSE;
		}
		if (!list)
			list = xr_new<STextureList>();
		list->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
		return TRUE;
	};
	//	Build reads the high image; the filters ping-pong the chain. The fast
	//	pair keeps R4's historical name for the chain read (s_image).
	if (!bind_rt(g_bloom_build_table, g_bloom_build_tex, "s_image", rt_bloom_src))
		return FALSE;
	if (!bind_rt(g_bloom_filter_table, g_bloom_filter_tex[0], "s_bloom", rt_bloom_1) ||
	    !bind_rt(g_bloom_filter_table, g_bloom_filter_tex[1], "s_bloom", rt_bloom_2))
		return FALSE;
	if (!bind_rt(g_bloom_fast_table, g_bloom_fast_tex[0], "s_image", rt_bloom_1) ||
	    !bind_rt(g_bloom_fast_table, g_bloom_fast_tex[1], "s_image", rt_bloom_2))
		return FALSE;

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK bloom: chain ready");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	Sun shafts - R4's screen-space chain (rendertarget_phase_sunshafts.cpp plus
//	ogse_sunshafts_{mask,blur,final}.ps). Five fullscreen passes: a sky mask,
//	three radial blurs that ping-pong the pair, and one blend into the LDR
//	scene. The mask and the three blurs source their formula from the MOUNTED
//	corpus now (r3\ogse_sunshafts_mask.ps, r3\ogse_sunshafts_blur.ps), compiled
//	through the shared pp_stage_init/r5_pp_corpus_compile route every other
//	post-process stage in this file already uses. Both are fullscreen by
//	construction: their PS entry takes v2p_ssss, which is R5's own fullscreen
//	VSOut with the members in the other order - the same layout identity
//	pp_stage_init's header already relies on for p_screen. Neither reads a
//	G-buffer channel whose R5 packing differs from R4's (the mask reads
//	rt_Position.z only, and sky there keeps its cleared z = 0, which is exactly
//	the input is_not_sky's `step(SKY_EPS, depth)` expects), and neither samples
//	the target it writes. Consequences of sourcing them, both intended: - the
//	blur's iteration count is back on the SUN_SHAFTS_QUALITY compile define
//	(25/35/45/55) instead of an R5 constant, so retuning r2_sun_shafts re-keys
//	the shader cache rather than being free. That is how every other corpus
//	quality option in this engine behaves. - SS_LENGTH, FARPLANE, SKY_EPS and
//	the is_not_sky/normalize_depth helpers now come from whichever
//	anomaly_shaders.h / common_defines.h / common_functions.h the mod stack
//	resolves, not from constants frozen here. The final blend sources its
//	formula from the mounted corpus too, on the same pp_stage_init route. That
//	body SAMPLES the LDR while producing the composed result, so the draw
//	cannot target the LDR itself. R4 has the identical problem and solves it
//	with a TOPOLOGY, not an algebra: it renders the element into a scratch
//	target and copies that back over the LDR. R5 reproduces exactly that shape,
//	borrowing rt_ssfx_generic_temp as the scratch - the same full-res A8R8G8B8
//	pairing R4 has between its own two generics - and the shared copy stage as
//	the copy, which is the substitution the fog-scattering and motion-blur
//	passes already make for R4's own scratch borrows. Nothing reads that
//	scratch between the SSR pass and fog scattering, which is the window this
//	pass occupies. An ONE/INVSRCCOLOR blend can reproduce the same arithmetic,
//	but it is not the same pass: the mounted body owns the formula, and a
//	renderer-side blend that happens to agree today silently diverges the
//	moment an override changes it.

static VkShaderModule g_ss_mask_ps = VK_NULL_HANDLE;
static SVS* g_ss_mask_vs = nullptr;
static VkShaderModule g_ss_blur_ps = VK_NULL_HANDLE;
static SVS* g_ss_blur_vs = nullptr;
static VkShaderModule g_ss_final_ps = VK_NULL_HANDLE;
static SVS* g_ss_final_vs = nullptr;
static vkState* g_ss_mask_state = nullptr;
static vkState* g_ss_blur_state = nullptr;
static vkState* g_ss_final_state = nullptr;
static R_constant_table g_ss_mask_table;
static R_constant_table g_ss_blur_table;
static R_constant_table g_ss_final_table;
static STextureList* g_ss_mask_tex = nullptr;
static STextureList* g_ss_blur_tex[2] = {nullptr, nullptr};
static STextureList* g_ss_final_tex = nullptr;

//	The copy half of R4's scratch-then-copy topology. Own source lists rather
//	than the shared copy stage's own: CBackend::set_Textures early-outs on
//	list POINTER equality, so a list object shared with another pass whose
//	source differs would silently leave one of the two draws sampling the
//	other's texture.
static STextureList* g_ss_copy_from_scratch = nullptr;
static STextureList* g_ss_copy_from_shafts = nullptr;

//	Defined beside the shared copy stage further down this translation unit;
//	declared here because the sunshafts section precedes it. r5_ssfx_copy_list
//	returns nullptr unless that stage has been stood up.
static STextureList* r5_ssfx_copy_list(const ref_texture& src);
static void r5_ssfx_copy_blit(STextureList* src);
static BOOL r5_ssfx_copy_direct(const ref_rt& src, const ref_rt& dst);

BOOL CRenderTarget::sunshafts_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	Corpus formulas, off $game_shaders$ - pp_stage_init pairs each pixel body
	//	with R4's own vertex body for this family and carries the standard R5
	//	define set (SUN_SHAFTS_QUALITY included) into both the compile and the
	//	cache key. No embedded fallback: a corpus file this install does not have
	//	fails the pass, exactly as it does for every other stage on this route.
	if (!pp_stage_init("ssss_notransform", "ogse_sunshafts_mask", "r5_sunshafts_mask", g_ss_mask_table, g_ss_mask_ps, g_ss_mask_vs))
		return FALSE;
	if (!pp_stage_init("ssss_notransform", "ogse_sunshafts_blur", "r5_sunshafts_blur", g_ss_blur_table, g_ss_blur_ps, g_ss_blur_vs))
		return FALSE;

	if (!pp_stage_init("ssss_notransform", "ogse_sunshafts_final", "r5_sunshafts_final", g_ss_final_table, g_ss_final_ps, g_ss_final_vs))
		return FALSE;
	//	The mounted body samples exclusively through smp_rtlinear, and R4's
	//	element 4 carries no blend - an opaque draw into the scratch.
	if (!r5_pp_fixed_function_state(g_ss_final_table, "smp_rtlinear", g_ss_final_state))
		return FALSE;

	//	The copy half needs the shared copy stage up. It is lazy and owned by
	//	the SSFX section, so stand it up here rather than assume an SSFX pass
	//	ran first - sun shafts do not depend on any SSFX option.
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (!m_ssfx_copy_ready || !rt_ssfx_generic_temp)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK sunshafts: shared copy stage or scratch unavailable, final blend cannot land");
		return FALSE;
	}

	auto make_state = [](R_constant_table& table, LPCSTR sampler, u32 filter) -> vkState*
	{
		const R_constant* smp = table.get(sampler);
		if (!smp)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK sunshafts: '%s' missing from reflection", sampler);
			return nullptr;
		}
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		const u32 slot = u32(smp->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, filter);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, filter);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		//	All three address modes, always - a defaulted ADDRESSW has cost
		//	this project a run before.
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
		return vkState::Create(code);
	};
	//	The mask's three neighbour taps are depth samples: point, never linear.
	g_ss_mask_state = make_state(g_ss_mask_table, "smp_nofilter", D3DTEXF_POINT);
	g_ss_blur_state = make_state(g_ss_blur_table, "smp_rtlinear", D3DTEXF_LINEAR);
	if (!g_ss_mask_state || !g_ss_blur_state)
		return FALSE;

	auto bind_rt = [](R_constant_table& table, STextureList*& list, LPCSTR name, ref_rt& rt) -> BOOL
	{
		R_constant* C = table.get(name);
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK sunshafts: '%s' missing from reflection", name);
			return FALSE;
		}
		if (!list)
			list = xr_new<STextureList>();
		list->push_back(std::make_pair(u32(C->samp.index), rt->pTexture));
		return TRUE;
	};
	if (!bind_rt(g_ss_mask_table, g_ss_mask_tex, "s_position", rt_Position))
		return FALSE;
	if (!bind_rt(g_ss_blur_table, g_ss_blur_tex[0], "s_sun_shafts", rt_sunshafts_0) ||
	    !bind_rt(g_ss_blur_table, g_ss_blur_tex[1], "s_sun_shafts", rt_sunshafts_1))
		return FALSE;
	//	R4's element 4 binds s_sun_shafts to the shaft buffer and s_image to
	//	the LDR. The corpus body reads both; the position target and the jitter
	//	R4 also binds there are dead in it and never reach reflection.
	if (!bind_rt(g_ss_final_table, g_ss_final_tex, "s_sun_shafts", rt_sunshafts_1) ||
	    !bind_rt(g_ss_final_table, g_ss_final_tex, "s_image", rt_scene))
		return FALSE;

	xr_delete(g_ss_copy_from_scratch);
	xr_delete(g_ss_copy_from_shafts);
	g_ss_copy_from_scratch = r5_ssfx_copy_list(rt_ssfx_generic_temp->pTexture);
	//	Visualiser source: the blur chain's own output, unsmoothed and
	//	unscaled, replacing the LDR rather than composing with it.
	g_ss_copy_from_shafts = r5_ssfx_copy_list(rt_sunshafts_1->pTexture);
	if (!g_ss_copy_from_scratch || !g_ss_copy_from_shafts)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK sunshafts: copy-back source lists unavailable");
		return FALSE;
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sunshafts: screen-space chain ready");
	return TRUE;
}

void CRenderTarget::phase_sunshafts()
{
	if (!Valid() || !m_sunshafts_ok || r__vkdebug_gbuffer)
		return;
	//	R4 gates on both the mode and the weather (its combine calls the phase
	//	only for SCREEN_SPACE/COMBINE, and the phase itself early-outs on
	//	intensity). Dropping either turns five fullscreen passes into an
	//	invisible no-op, so both are kept.
	CEnvDescriptor& env = *g_pGamePersistent->Environment().CurrentEnv;
	//	Gate report, wall-clock throttled and printed BEFORE the gates so a
	//	null result is self-diagnosing. "No shafts" beside "intensity 0.0000"
	//	is the weather; "no shafts" beside a live intensity and a ready chain
	//	is a real defect. Without this the two are indistinguishable and cost
	//	a whole build-and-test cycle to tell apart.
	static u32 ss_logged = 0;
	if (RenderDebug::Enabled() && r5_throttled(ss_logged, 1000))
	{
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK sunshafts: mode %u (needs 2 or 3), intensity %.4f (needs > 0.001), chain %s",
		    ps_sunshafts_mode, env.m_fSunShaftsIntensity,
		    m_sunshafts_ready ? "ready" : (m_sunshafts_failed ? "FAILED" : "not compiled yet"));
	}

	//	ps_sunshafts_mode is u32 and the R2SS_enumerators are int - cast so the
	//	comparison is not signed/unsigned.
	if (u32(R2SS_SCREEN_SPACE) != ps_sunshafts_mode && u32(R2SS_COMBINE_SUNSHAFTS) != ps_sunshafts_mode)
		return;
	if (env.m_fSunShaftsIntensity <= 0.001f)
		return;

	if (!m_sunshafts_ready)
	{
		if (m_sunshafts_failed)
			return;
		m_sunshafts_ready = sunshafts_init();
		if (!m_sunshafts_ready)
		{
			m_sunshafts_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK sunshafts: setup failed, sun shafts disabled");
			return;
		}
	}

	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	//	R4's params verbatim: x exposure, y length, z the per-pass blur weight,
	//	w radius.
	Fvector4 params;
	params.set(env.m_fSunShaftsIntensity < 1.f ? env.m_fSunShaftsIntensity * 2.f : 1.f,
	           ps_r2_ss_sunshafts_length, 0.f, ps_r2_ss_sunshafts_radius);
	//	Quality now rides on the SUN_SHAFTS_QUALITY compile define for all
	//	three stages, the way every other corpus quality option in this engine
	//	behaves: retuning the console token re-keys the shader cache instead of
	//	being free.

	auto set_common = [&](BOOL with_eye_dir)
	{
		RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
		//	The RAW travel direction, exactly what R4's binder_sun0_dir_w hands
		//	the shipped shader - the shafts' arithmetic depends on its sign.
		RCache.set_c("L_sun_dir_w", env.sun_dir.x, env.sun_dir.y, env.sun_dir.z, 0.f);
		RCache.set_c("eye_position", Device.vCameraPosition.x, Device.vCameraPosition.y,
		             Device.vCameraPosition.z, 1.f);
		if (with_eye_dir)
			RCache.set_c("eye_direction", Device.vCameraDirection.x, Device.vCameraDirection.y,
			             Device.vCameraDirection.z, 0.f);
		RCache.set_c("m_VP", Device.mFullTransform);
	};
	auto begin_pass = [&](ref_rt& dst, SVS* vs)
	{
		r5_set_single_RT(dst->pRT, nullptr);
		RCache.set_VS(vs);
	};

	//	1: the sky mask. R4 sets no c_sunshafts here and the shader reads none.
	begin_pass(rt_sunshafts_0, g_ss_mask_vs);
	r5_set_pass(g_ss_mask_state, g_ss_mask_ps, "r5_sunshafts_mask",
	            &g_ss_mask_table, g_ss_mask_tex);
	//	R4's sunshafts quad: device pixels, its own half-texel coordinates, and
	//	no vertex colour - the mounted body applies the position offset itself.
	r5_screen_quad_draw_kd(w, h, Fvector2().set(0.5f / w, 0.5f / h),
	                       Fvector2().set((w + 0.5f) / w, (h + 0.5f) / h));

	//	2-4: three radial blurs ping-ponging the pair, R4's weights in order.
	//	Pass 0 reads _0 writes _1, pass 1 reads _1 writes _0, pass 2 reads _0
	//	writes _1 - so the final pass below reads _1.
	static const float weights[3] = {1.0f, 0.7f, 0.3f};
	for (u32 pass = 0; pass < 3; ++pass)
	{
		begin_pass((pass & 1) ? rt_sunshafts_0 : rt_sunshafts_1, g_ss_blur_vs);
		r5_set_pass(g_ss_blur_state, g_ss_blur_ps, "r5_sunshafts_blur",
		            &g_ss_blur_table, g_ss_blur_tex[pass & 1]);
		params.z = weights[pass];
		RCache.set_c("c_sunshafts", params);
		set_common(TRUE);
		//	R4's sunshafts quad: device pixels, its own half-texel coordinates, and
		//	no vertex colour - the mounted body applies the position offset itself.
		r5_screen_quad_draw_kd(w, h, Fvector2().set(0.5f / w, 0.5f / h),
		                       Fvector2().set((w + 0.5f) / w, (h + 0.5f) / h));
	}

	//	5: R4's element 4 - an OPAQUE draw into the scratch. The corpus body
	//	samples s_image, so the LDR is an input here and cannot be the target.
	r5_set_single_RT(rt_ssfx_generic_temp->pRT, nullptr);
	RCache.set_VS(g_ss_final_vs);
	r5_set_pass(g_ss_final_state, g_ss_final_ps, "r5_sunshafts_final",
	            &g_ss_final_table, g_ss_final_tex);
	params.z = 0.f;
	RCache.set_c("c_sunshafts", params);
	set_common(FALSE);
	//	Raw env sun colour, no lumscale: the engine applies the lumscale chain
	//	on R1 only and hands every later renderer the descriptor's sun colour
	//	as authored.
	RCache.set_c("L_sun_color", env.sun_color.x, env.sun_color.y, env.sun_color.z, 0.f);
	RCache.set_c("sun_shafts_intensity", env.m_fSunShaftsIntensity, env.m_fSunShaftsIntensity,
	             env.m_fSunShaftsIntensity, 0.f);
	//	R4's sunshafts quad: device pixels, its own half-texel coordinates, and
	//	no vertex colour - the mounted body applies the position offset itself.
	r5_screen_quad_draw_kd(w, h, Fvector2().set(0.5f / w, 0.5f / h),
	                       Fvector2().set((w + 0.5f) / w, (h + 0.5f) / h));

	//	6: R4's copy back into the LDR. The visualiser substitutes the raw
	//	shaft buffer for the composed scratch here, which is why it needs no
	//	state of its own: a blown-out frame cannot tell a mask that is 1
	//	everywhere from a radial fade that never attenuates, and this can.
	if (!r5_ssfx_copy_direct(r__vk_sunshafts_debug ? rt_sunshafts_1 : rt_ssfx_generic_temp, rt_scene))
	{
		r5_set_single_RT(rt_scene->pRT, nullptr);
		r5_open_overwrite(rt_scene, "sunshafts copy back");
		r5_ssfx_copy_blit(r__vk_sunshafts_debug ? g_ss_copy_from_shafts : g_ss_copy_from_scratch);
	}
}

//	VOLUMETRIC SUN SHAFTS.
//	Contract: this pass draws the corpus pass pair R4 selects for volumetric
//	sun shafts - the mounted sun vertex body with the volumetric-sun pixel body
//	or its min/max twin - resolved through the shader VFS. The renderer
//	supplies the screen quad, the constants, the resource aliases, the sampler
//	semantics and the state; the resolved bodies own every formula, including
//	the ray count, the jitter, the saturation remap and the fog fade. Nothing
//	here reproduces any of them.
//	Invariants this pass must hold:
//	The quad reaches the rasteriser as CLIP-SPACE geometry. Its corners are
//	written at +-1 and its z carries a clip-space depth, so the transform the
//	vertex body applies must be identity. The same body derives the pass's
//	screen texgen from that same product, so both halves stay consistent only
//	if the identity is uploaded to both.
//	The march samples the COARSEST sun cascade. The ray runs the full view
//	distance; a near cascade would leave most of it off the map.
//	The shadow transform maps VIEW space, because that is the space the corpus
//	hands its own body after reconstructing position from the G-buffer.
//	Output is raw additive radiance into the volumetric accumulator, not a
//	tonemapped colour. The volumetric combine applies the curve once, over the
//	sum of every volumetric producer in the frame, so this pass MUST run before
//	that combine.
//	Variant selection is per frame, never per install: the min/max body is used
//	exactly on the frames that reduction was actually built, and the plain body
//	on every other frame. An install where the min/max body does not resolve
//	keeps the plain one for every frame.

//	One variant. Vertex and pixel stages share a table because they share
//	names; each variant compiles its own vertex module so that its vertex
//	reflection lands in its own table.
struct R5VolSunPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	vkState* state = nullptr;
	R_constant_table table;
	STextureList* tex = nullptr;
};
static R5VolSunPass g_vol_sun;
//	Optional. When it fails to compile the pass runs the plain variant on
//	every frame, which is a coarser shadow test, never a missing one.
static R5VolSunPass g_vol_sun_minmax;
//	The screen quad, over the shared dynamic vertex stream and the shared
//	quad index buffer. Declared POSITION rather than a transformed-position
//	usage: that is the input the corpus vertex body takes, and the layout
//	builder matches declarations to shader inputs by semantic name.
static ref_geom g_vol_sun_geom;
//	The mounted ssfx_volumetric_combine stage. Owned by the SSFX volumetric
//	blur section below (ssfxvolcombine_init / r5_ssfxvolblur_shutdown);
//	declared here because phase_volumetric_spot, earlier in this file, is
//	its consumer.
static VkShaderModule g_ssfxvolcombine_ps = VK_NULL_HANDLE;
static SVS* g_ssfxvolcombine_vs = nullptr;
static vkState* g_ssfxvolcombine_state = nullptr;
static R_constant_table g_ssfxvolcombine_table;
static STextureList* g_ssfxvolcombine_tex = nullptr;

//	Every device object this pass owns has to go before the device does. The
//	vertex handles are pool entries that the pool's own shutdown drains, so
//	only the dangling pointers are cleared here. The geometry wraps the
//	shared dynamic stream and index buffer, which the device teardown frees,
//	so the reference must not outlive it either.
static void r5_volsun_shutdown()
{
	for (R5VolSunPass* pass : {&g_vol_sun, &g_vol_sun_minmax})
	{
		r5_destroy_module(pass->ps);
		pass->table.clear();
		xr_delete(pass->tex);
		r5_release_state(pass->state);
		pass->vs = nullptr;
	}
	g_vol_sun_geom.destroy();
}


//	Mandatory, not tidiness: without it three VkShaderModules leak per
//	vid_restart, and because the texture lists would survive while
//	m_sunshafts_ready resets with the new CRenderTarget, sunshafts_init's
//	bind_rt APPENDS to them - one stale duplicate descriptor pair per restart,
//	each naming a destroyed target that resolves to the stand-in.
static void r5_sunshafts_shutdown()
{
	r5_destroy_module(g_ss_mask_ps);
	g_ss_mask_vs = nullptr;
	r5_destroy_module(g_ss_blur_ps);
	g_ss_blur_vs = nullptr;
	r5_destroy_module(g_ss_final_ps);
	g_ss_final_vs = nullptr;
	g_ss_mask_table.clear();
	g_ss_blur_table.clear();
	g_ss_final_table.clear();
	xr_delete(g_ss_mask_tex);
	for (STextureList*& list : g_ss_blur_tex)
		xr_delete(list);
	xr_delete(g_ss_final_tex);
	r5_release_state(g_ss_mask_state);
	r5_release_state(g_ss_blur_state);
	r5_release_state(g_ss_final_state);
	xr_delete(g_ss_copy_from_scratch);
	xr_delete(g_ss_copy_from_shafts);
}

//	Stands up one variant. `required` is FALSE for the min/max twin: an
//	install whose corpus has no such body is not a broken install, it is one
//	that always takes the plain path.
static BOOL r5_vol_sun_variant(R5VolSunPass& pass, LPCSTR ps_name, LPCSTR dbg,
                               ref_rt& smap_far, ref_rt& smap_minmax, ref_rt& position,
                               const ref_texture& jitter, BOOL required)
{
	pass.vs = r5_corpus_vs("accum_sun", dbg, pass.table, pass.vs);
	if (!pass.vs)
		return !required;
	pass.ps = r5_pp_corpus_compile(ps_name, pass.table, dbg);
	if (VK_NULL_HANDLE == pass.ps)
		return !required;

	//	No depth attachment and no depth test: the march resolves its own
	//	occlusion from the position target. Additive, because this pass is one
	//	contributor to a sum. Back-face culled, as R4 asks for this draw.
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_CCW);
	code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
	code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ONE);
	code.set_RS(D3DRS_DESTBLEND, D3DBLEND_ONE);
	//	Bank samplers at their own reflected slots; which of them the resolved
	//	body declares is the body's business.
	if (!r5_pp_prog_samplers(pass.table, code, nullptr))
		return !required;
	if (const R_constant* J = pass.table.get("smp_jitter"))
		r5_set_sampler(code, u32(J->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	//	The shadow comparison sampler. Required for every variant: a shafts
	//	body with no depth compare has nothing to march against.
	const R_constant* smp_smap = pass.table.get("smp_smap");
	if (!smp_smap)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK volumetric shafts: 'smp_smap' missing from %s reflection", dbg);
		return !required;
	}
	{
		const u32 slot = u32(smp_smap->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
		code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
	}
	pass.state = vkState::Create(code);
	if (!pass.state)
		return !required;

	xr_delete(pass.tex);
	pass.tex = xr_new<STextureList>();
	auto bind_opt = [&pass](LPCSTR name, const ref_texture& tex)
	{
		R_constant* C = pass.table.get(name);
		if (!C || !tex)
			return;
		pass.tex->push_back(std::make_pair(u32(C->samp.index), tex));
	};
	//	The shadow image is the one input this pass cannot do without.
	R_constant* C_smap = pass.table.get("s_smap");
	if (!C_smap || !smap_far)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK volumetric shafts: 's_smap' unavailable for %s", dbg);
		return !required;
	}
	pass.tex->push_back(std::make_pair(u32(C_smap->samp.index), smap_far->pTexture));
	//	The rest are declared by some bodies and not others.
	if (position)
		bind_opt("s_position", position->pTexture);
	if (smap_minmax)
		bind_opt("s_smap_minmax", smap_minmax->pTexture);
	bind_opt("jitter0", jitter);
	return TRUE;
}

BOOL CRenderTarget::volumetric_sun_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	if (!rt_smap[2] || !rt_vol_spot)
		return FALSE;

	//	The quad this pass draws. Position is four floats because the corpus
	//	vertex entry takes a float4; the two texture coordinate sets and the
	//	colour are declared because the shared vertex struct carries them, and
	//	a body that ignores one simply never reflects it.
	if (!g_vol_sun_geom)
	{
		static D3DVERTEXELEMENT9 layout[] = {
			{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
			{0, 16, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0},
			{0, 20, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
			{0, 28, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1},
			D3DDECL_END(),
		};
		g_vol_sun_geom.create(layout, RCache.Vertex.Buffer(), RCache.QuadIB);
		if (!g_vol_sun_geom)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK volumetric shafts: quad geometry creation failed");
			return FALSE;
		}
	}

	r5_sun_jitter_ensure();
	if (!r5_vol_sun_variant(g_vol_sun, "accum_volumetric_sun_nomsaa", "r5_volumetric_sun",
	                        rt_smap[2], rt_smap_minmax, rt_Position, g_sun_jitter, TRUE))
		return FALSE;
	//	Best effort, and silent when absent - but never attempted at all when
	//	the mode resolves OFF for this session: rt_smap_minmax itself is
	//	never created in that case (its own Create()-time gate, this file),
	//	so a compiled-but-unusable minmax body would only be dead weight.
	//	MMSM_OFF is a session-level verdict here, same one rt_smap_minmax's
	//	own Create() gate reads - NOT the per-frame r5_use_minmax_sm_this_
	//	frame() decision below, which still runs every frame regardless.
	if (CRender::MMSM_OFF != r5_minmax_sm_mode())
		r5_vol_sun_variant(g_vol_sun_minmax, "accum_volumetric_sun_nomsaa_minmax",
		                   "r5_volumetric_sun_minmax", rt_smap[2], rt_smap_minmax, rt_Position,
		                   g_sun_jitter, FALSE);

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK volumetric shafts: ready (minmax variant %s)",
	    (VK_NULL_HANDLE != g_vol_sun_minmax.ps) ? "present" : "absent");
	return TRUE;
}

//	R4's own gate: the mode has to be one of the two that select a marched
//	shaft, the quality knob has to be non-zero, the far cascade has to exist
//	and the sun has to be enabled. Zero intensity integrates to black over
//	every sample, so it is skipped for cost alone.
void CRenderTarget::phase_volumetric_sun()
{
	if (!Valid() || !rt_vol_spot || !rt_Position || r__vkdebug_gbuffer)
		return;
	if (u32(R2SS_VOLUMETRIC) != ps_sunshafts_mode && u32(R2SS_COMBINE_SUNSHAFTS) != ps_sunshafts_mode)
		return;
	if (0 == ps_r_sun_shafts)
		return;
	extern int r__vkdebug_smap;
	if (!rt_smap[2] || !RImplementation.m_bSUN || !r__vkdebug_smap)
		return;
	const auto& env = *g_pGamePersistent->Environment().CurrentEnv;
	if (env.m_fSunShaftsIntensity <= 0.001f)
		return;

	if (!m_volsun_ready)
	{
		if (m_volsun_failed)
			return;
		m_volsun_ready = volumetric_sun_init();
		if (!m_volsun_ready)
		{
			m_volsun_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK volumetric shafts: setup failed, volumetric mode disabled");
			return;
		}
	}

	//	Variant selection: the min/max body only has something to read on a
	//	frame whose reduction was actually built.
	R5VolSunPass& pass = (m_smap_minmax_generated && VK_NULL_HANDLE != g_vol_sun_minmax.ps)
	                         ? g_vol_sun_minmax
	                         : g_vol_sun;
	const bool mounted_combine =
	    m_ssfxvolcombine_ready && m_ssfxvol_active_frame == Device.dwFrame;
	//	One selection, used by both the bind here and the evidence lane's
	//	target_rt field further down, so the log cannot name a target this
	//	frame never bound. The mounted combine arm produces the sun term into
	//	the dedicated scratch - phase_ssfx_volumetric_blur cleared it before
	//	this producer - and leaves the loaded accumulator for its own later
	//	sum; sun-only and body-absent frames march into that accumulator
	//	directly.
	ref_rt& sun_target = mounted_combine ? rt_ssfx_accum : rt_vol_spot;
	r5_set_single_RT(sun_target->pRT, nullptr);
	RCache.set_RT_apply();

	//	The quad, in clip space. The jitter tiling factor rides the second
	//	texture coordinate set, which is where the shared vertex struct puts
	//	it and where a body that tiles noise across the screen looks for it.
	u32 offset = 0;
	const u32 C = color_rgba(255, 255, 255, 255);
	const float scale_X = float(Device.dwWidth) / float(TEX_jitter);
	const float d_Z = EPS_S, d_W = 1.f;
	FVF::TL2uv* pv = (FVF::TL2uv*)RCache.Vertex.Lock(4, g_vol_sun_geom->vb_stride, offset);
	pv->set(-1.f, -1.f, d_Z, d_W, C, 0.f, 1.f, 0.f, scale_X); pv++;
	pv->set(-1.f, 1.f, d_Z, d_W, C, 0.f, 0.f, 0.f, 0.f); pv++;
	pv->set(1.f, -1.f, d_Z, d_W, C, 1.f, 1.f, scale_X, scale_X); pv++;
	pv->set(1.f, 1.f, d_Z, d_W, C, 1.f, 0.f, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, g_vol_sun_geom->vb_stride);

	RCache.set_States(pass.state);
	RCache.set_VS(pass.vs);
	RCache.set_PS((ID3DPixelShader*)pass.ps, "r5_volumetric_sun");
	RCache.set_Constants(&pass.table);
	RCache.set_Textures(pass.tex);
	RCache.set_Geometry(g_vol_sun_geom);

	//	Identity transform and the screen texgen derived from it. The quad is
	//	already in clip space, so anything else would rasterise it as a patch
	//	of world geometry, and the texgen has to come off the same product or
	//	the body would sample the G-buffer somewhere other than the pixel it
	//	is shading.
	RCache.set_c("m_WVP", Fidentity);
	const Fmatrix texgen = {
		0.5f, 0.0f, 0.0f, 0.0f,
		0.0f, -0.5f, 0.0f, 0.0f,
		0.0f, 0.0f, 1.0f, 0.0f,
		0.5f, 0.5f, 0.0f, 1.0f
	};
	RCache.set_c("m_texgen", texgen);

	//	VIEW space to the FAR CASCADE's shadow UV + compare depth: the SAME
	//	matrix the far hull samples rt_smap[2] with. R4 passes accum_direct's
	//	mShadow straight into accum_direct_volumetric (r4_rendertarget_accum_
	//	direct.cpp:1280) - one matrix for both consumers of one map. This
	//	pass previously built m_sun_compare_xform[2] * inv_view, the PARTIAL
	//	compare transform r5_sun_shadow_xform's own comment says is not
	//	interchangeable: it lacks the clip->UV half-scale/half-offset, so the
	//	march sampled the cascade at 2x stretched, vertically mirrored UVs
	//	(RenderDoc vk_sun_shaft_bug eid 15627 vs hull eid 11006: same map,
	//	max element diff 0.498 - the 0.5 offset - and the v column at 2x with
	//	its sign flipped). Occluders landed on the wrong view-ray depths and
	//	the shafts detached from the sun.
	Fmatrix inv_view, m_shadow;
	inv_view.invert(Device.mView);
	Fvector sun_dir_view_for_xform;
	Device.mView.transform_dir(sun_dir_view_for_xform, RImplementation.GetSunDirection());
	sun_dir_view_for_xform.normalize_safe();
	r5_sun_shadow_xform(R5_SMAP_CASCADES - 1, inv_view, sun_dir_view_for_xform, m_shadow);
	RCache.set_c("m_shadow", m_shadow);

	//	The sun as a light: view-space travel direction, and the same adapted
	//	colour the rest of the frame's sun terms use.
	Fvector sun_v;
	Device.mView.transform_dir(sun_v, RImplementation.GetSunDirection());
	sun_v.normalize_safe();
	RCache.set_c("Ldynamic_dir", sun_v.x, sun_v.y, sun_v.z, 0.f);
	//	Held in a local because the paired DxLog reports the value that is
	//	UPLOADED. R4's side prints Lights.sun_adapted's colour, which is this
	//	same lumscale chain already applied (Light_DB.cpp); printing the raw
	//	descriptor colour here made a correct upload read 2.2x dark against
	//	R4 on this install and cost one review pass chasing it.
	const Fvector sun_c_adapted = {
	    env.sun_color.x * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.x,
	    env.sun_color.y * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.y,
	    env.sun_color.z * ps_r2_sun_lumscale * ps_r2_sun_lumscale_color.z};
	RCache.set_c("Ldynamic_color", sun_c_adapted.x, sun_c_adapted.y, sun_c_adapted.z, 0.f);
	RCache.set_c("sun_shafts_intensity", env.m_fSunShaftsIntensity, env.m_fSunShaftsIntensity,
	             env.m_fSunShaftsIntensity, 0.f);

	//	The span the marched cascade covers, from the eye to the sun's own far
	//	limit. Declared by some bodies and read by others.
	{
		extern float OLES_SUN_LIMIT_27_01_07;
		RCache.set_c("volume_range", 0.f, OLES_SUN_LIMIT_27_01_07, 0.f, 0.f);
	}

	//	Distance fog, in the packing the shared binder uses, so the body's own
	//	fade reaches the same answer the rest of the frame does.
	{
		const float n = env.fog_near, f = env.fog_far;
		const float r = (f > n) ? 1.f / (f - n) : 0.f;
		RCache.set_c("fog_params", -n * r, n, f, r);
	}

	//	Screen size, position decompression and the jitter offset the
	//	G-buffer reconstruction needs.
	r5_accum_set_corpus_constants();

	//	Paired volumetric-sun evidence lane - user-requested, R4 side is the
	//	matching DxLog in xrRenderPC_R4/r4_rendertarget_accum_direct.cpp's
	//	accum_direct_volumetric. Shared prefix/field order: fog + SSFX
	//	scattering gate, then sun active/variant/slices/target/src/intensity/
	//	dir/color. slices=n/a on BOTH sides: this is a full-screen raymarched
	//	quad (2 tris, `RCache.Render` just below), not R4's sliced-geometry
	//	local-light path (r4_rendertarget_accum_spot_geom.cpp's
	//	VOLUMETRIC_SLICES) - R4's own accum_direct_volumetric draws the same
	//	shape, no slice count to report on either renderer for the sun arm.
	//	The r5_only tail is deliberately unpaired. R4's sun target is
	//	invariant - its own phase binds rt_Generic_2 in both branches - while
	//	R5 alternates between two full-resolution targets whose reported dims
	//	are therefore identical, so the name is the only field that can
	//	discriminate them. It sits after every shared field, leaving the
	//	paired prefix diffable line-for-line.
	if (RenderDebug::Enabled())
	{
		static u32 s_volsun_next = 0;
		if (r5_throttled(s_volsun_next, 1000))
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol sun: fog_near=%.1f fog_far=%.1f fog_density=%.3f ssfx_fog=%s ssfx_fog_height=%.1f "
			    "scattering=%.3f height_fog_gate=n/a | active=1 variant=%s slices=n/a target=%ux%u src=%ux%u "
			    "intensity=%.3f sundir=(%.3f %.3f %.3f) suncolor=(%.3f %.3f %.3f) | "
			    "r5_only: target_rt=%s",
			    env.fog_near, env.fog_far, env.fog_density, RImplementation.o.ssfx_fog ? "on" : "off",
			    ps_ssfx_fog.x, ps_ssfx_fog_scattering,
			    (&pass == &g_vol_sun_minmax) ? "minmax" : "normal",
			    sun_target ? sun_target->dwWidth : 0, sun_target ? sun_target->dwHeight : 0,
			    rt_smap[2] ? rt_smap[2]->dwWidth : 0, rt_smap[2] ? rt_smap[2]->dwHeight : 0,
			    env.m_fSunShaftsIntensity, sun_v.x, sun_v.y, sun_v.z,
			    env.sun_color.x, env.sun_color.y, env.sun_color.z,
			    (&sun_target == &rt_ssfx_accum) ? "rt_ssfx_accum" : "rt_vol_spot");
	}

	RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
}


//	Tonemaps the completed volumetric sum once and adds it to the scene. The
//	mounted SSFX path first sums the sun scratch and blurred local term into
//	rt_vol_spot; the legacy path has both producers write that target directly.
//	The curve is not linear, so the SUM has to be tonemapped, not each
//	producer's share.
void CRenderTarget::phase_volumetric_spot()
{
	if (!Valid() || r__vkdebug_gbuffer)
		return;

	//	The fluid raycast draw call site - the one place this file issues it.
	//	Unconditional ahead of the accumulator gate below: that names a
	//	DIFFERENT feature, and gating fluid on it would silence every fog
	//	volume on any install or frame where volumetric lighting happens to be
	//	unavailable. r5_fluid_draw() carries its own o.volumetricfog / volume-
	//	count / sim-ready gates and checks rt_scene itself.
	r5_fluid_draw();
	const bool mounted_combine =
	    m_ssfxvolcombine_ready && m_ssfxvol_active_frame == Device.dwFrame;
	if (mounted_combine)
	{
		r5_set_single_RT(rt_vol_spot->pRT, nullptr);
		RCache.set_RT_apply();
		RCache.set_VS(g_ssfxvolcombine_vs);
		r5_set_pass(g_ssfxvolcombine_state, g_ssfxvolcombine_ps,
		            "r5_ssfx_volumetric_combine", &g_ssfxvolcombine_table,
		            g_ssfxvolcombine_tex);
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
		                    color_rgba(0, 0, 0, 255));
	}

	//	Nothing wrote the accumulator this frame, so there is nothing to add.
	if (!m_vol_spot_ready && !m_volsun_ready)
		return;
	if (!r5_vol_combine_init(rt_scene, rt_vol_spot, rt_LUM_pool, rt_Position))
		return;

	if (VK_NULL_HANDLE == g_vol_spot_combine_ps || !g_vol_spot_combine_vs ||
	    !g_screen_geom)
		return;

	//	MRT low+high, R4's own unconditional pairing. The mounted body always
	//	writes both, so the !m_bloom_ok arm loses `high` to a missing
	//	attachment rather than to a second compiled shape.
	if (m_bloom_ok)
		r5_set_dual_RT(rt_scene->pRT, rt_bloom_src->pRT, nullptr);
	else
		r5_set_single_RT(rt_scene->pRT, nullptr);
	//	The MOUNTED r3\combine_1.vs, not g_comp_vs: it consumes a real
	//	POSITIONT/TEXCOORD0 vertex stream and reads s_tonemap itself.
	RCache.set_VS(g_vol_spot_combine_vs);
	RCache.set_States(g_vol_spot_combine_state);
	RCache.set_PS((ID3DPixelShader*)g_vol_spot_combine_ps, "r5_combine_vol_spot");
	RCache.set_Constants(&g_vol_spot_combine_table);
	//	[m_lum_cur ^ 1], the SAME entry phase_composite reads. The flip no
	//	longer happens in phase_composite - phase_luminance owns it now (see
	//	its closing comment), and phase_luminance is nested inside phase_bloom,
	//	which runs AFTER this pass. So at this point m_lum_cur still names the
	//	entry phase_luminance is about to overwrite later in this same frame:
	//	a scale two frames old, racing its own write.
	//	That exposed the shaft with a different scale than the frame it is
	//	added to, and because only the shaft takes this second lookup, the
	//	shaft alone flickered while the scene it sits in stayed steady - the
	//	-dxdebug mode-15 view of the raw target is rock solid, and the flicker
	//	appears only once this pass runs.
	//	The list carries BOTH stages' textures: s_vollight (pixel t0) and
	//	s_tonemap (vertex t0).
	RCache.set_Textures(g_vol_spot_combine_tex[m_lum_cur ^ 1]);
	//	The mounted PIXEL body's only constant: it Loads s_vollight at
	//	int3(tc0.xy * screen_res.xy, 0). Same (w, h, 1/w, 1/h) convention every
	//	other pass in this file uploads, and rt_vol_spot is created at exactly
	//	m_width/m_height == Device's. combine_1.vs reads no constant at all -
	//	its transform is pure P.
	RCache.set_c("screen_res", float(Device.dwWidth), float(Device.dwHeight),
	             1.f / float(Device.dwWidth), 1.f / float(Device.dwHeight));

	//	R4's own four vertices, r4_rendertarget_phase_combine.cpp verbatim -
	//	FVF::TL::set(x, y, z, w, color, u, v), so P.xy is ALREADY clip space
	//	(combine_1.vs only flips y) and P.zw carries tc0, which is why the
	//	numbers repeat in the uv slot: combine_1.vs writes tc0 = P.zw and tcJ =
	//	uv, and this pass's PS declares only tc0. Colour is 0 and read by
	//	nothing - combine_volumetric.ps's `_input` declares no COLOR - but the
	//	element stays in the declaration exactly as it does on R4.
	u32 Offset = 0;
	FVF::TL* pv = (FVF::TL*)RCache.Vertex.Lock(4, g_screen_geom.stride(), Offset);
	pv->set(-1.f, 1.f, 0.f, 1.f, 0u, 0.f, 1.f); pv++;
	pv->set(-1.f, -1.f, 0.f, 0.f, 0u, 0.f, 0.f); pv++;
	pv->set(1.f, 1.f, 1.f, 1.f, 0u, 1.f, 1.f); pv++;
	pv->set(1.f, -1.f, 1.f, 0.f, 0u, 1.f, 0.f); pv++;
	RCache.Vertex.Unlock(4, g_screen_geom.stride());

	//	R4 wraps this draw in set_ColorWriteEnable(RED|GREEN|BLUE) (restored)
	//	so the destination alpha survives a body that writes alpha 0 to both
	//	targets. The state this pass creates expresses the same thing in the
	//	blend instead - SRCBLENDALPHA ZERO / DESTBLENDALPHA ONE, i.e. dest*1 +
	//	src*0 - which is why no mask is set here.
	RCache.set_Geometry(g_screen_geom);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);

	//	combine_ran answers the one question the target's image cannot: whether
	//	the mounted SSFX combine draw actually issued, or the frame simply had
	//	nothing to combine. Both halves of the ratio are counted HERE, at the
	//	report, so numerator and denominator cover the same population - the
	//	frames that reached this census, i.e. got past the accumulator-empty
	//	and combine-state early returns above - and the window is reset on
	//	emit, so the pair is per-window, not whole-run.
	static u32 s_volspot_mrt_next = 0;
	static u32 s_combine_frames = 0;
	static u32 s_combine_ran = 0;
	if (RenderDebug::Enabled())
	{
		++s_combine_frames;
		if (mounted_combine)
			++s_combine_ran;
		if (r5_throttled(s_volspot_mrt_next, 5000))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK vol-spot combine: MRT high %s (m_bloom_ok %s) | combine_ran %u/%u frames reaching this census",
			    m_bloom_ok ? "active -> rt_bloom_src" : "SKIPPED",
			    m_bloom_ok ? "yes" : "no", s_combine_ran, s_combine_frames);
			s_combine_frames = 0;
			s_combine_ran = 0;
		}
	}
}

//	The mounted body's own constants, none of which reach an R5 corpus
//	reflection on their own: R4 feeds shader_param_7/8 and ssfx_lut through
//	R_constant_setup binders registered on the BLENDER path, and
//	CBlender_Compile::r_Constant is the only writer of R_constant::handler - a
//	table filled by r5_comp_compile/ r5_pp_corpus_compile carries no handlers
//	at all, so phase_combine_final uploads these by name itself, reading the
//	exact globals those binders read. Same local-extern shape ps_ssfx_bloom_1
//	above already uses: these are plain globals in xrRender_console.cpp, not
//	ECORE_API.
extern Fvector4 ps_dev_param_7;
extern Fvector4 ps_dev_param_8;
extern Fvector4 ps_ssfx_lut;

//	The mounted final-combine element: its vertex and pixel bodies share ONE
//	table, because both stages read the screen extent and a merged reflection is
//	what lets a single upload reach both.
static VkShaderModule g_final_ps = VK_NULL_HANDLE;
static SVS* g_final_vs = nullptr;
static R_constant_table g_final_table;
static vkState* g_final_state = nullptr;
//	R4's own combine quad. MUST be bound before the mounted draw: that vertex
//	body declares a real input, so an unset declaration is a pipeline-build gap.
//	Bound on the mounted arm ONLY - the legacy and visualiser arms draw the
//	vertex-id triangle and must not bind it.
static ref_geom g_final_geom;
//	The G-buffer visualiser arm: its own module, table and state so the mounted
//	body never needs a debug branch inside it.
static VkShaderModule g_final_copy_ps = VK_NULL_HANDLE;
static R_constant_table g_final_copy_table;
static vkState* g_final_copy_state = nullptr;
//	The edge-AA arm is TWO mounted elements, plain and distorted, matching R4's
//	own pair. Each owns its vertex handle, module, reflection, state and lists:
//	the two bodies differ by a compile define, so their reflected locations may
//	differ and a shared table would bind one element's slots to the other's.
enum R5FinalAAElement : u32
{
	FinalAAPlain,
	FinalAADistort,
	FinalAAElementCount,
};

struct R5FinalAAPass
{
	SVS* vs = nullptr;
	VkShaderModule ps = VK_NULL_HANDLE;
	R_constant_table table;
	vkState* state = nullptr;
	STextureList* tex[2][2] = {};
	STextureList* tex_nb[2][2] = {};
};
static R5FinalAAPass g_final_aa[FinalAAElementCount];
//	Indexed [post-chain parity][edge-AA on]. Never one list mutated in place -
//	a texture list is rebound only when its pointer changes. The _nb variants
//	drop the bloom source alone.
static STextureList* g_final_tex[2][2] = {};
static STextureList* g_final_tex_nb[2][2] = {};
//	The visualiser arm's lists, out of its own reflection: the image alone, and
//	no bloom twin because that arm samples none.
static STextureList* g_final_copy_tex[2][2] = {};
//	Textures the combine element registers by file name. The grade lookup is a
//	live consumer here; the other two exist so an override that reflects them
//	still resolves to real content.
static ref_texture g_final_lut_atlas;
static ref_texture g_final_lens_dirt;
static ref_texture g_final_noise_1;


//	The final combine init. Load-bearing in a way the chain is not: once the
//	composite renders offscreen, this pass is the only road to the swapchain.
//
//	TWO pipelines, not one shader with a debug branch: the mounted
//	r3\stub_notransform_aa_AA.vs + r3\combine_2_naa_d.ps pair over R4's own
//	dynamic quad for every real frame, and g_FinalCopyPS + g_comp_vs for the
//	G-buffer visualiser. Both are built here so a visualiser toggle
//	mid-session costs no compile. See g_FinalCopyPS's own header for why the
//	debug arm is a separate pass.
BOOL CRenderTarget::final_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	//	The visualiser arm's VS. The mounted arm drives g_final_vs instead.
	if (!r5_fullscreen_vs())
		return FALSE;

	//	BOTH mounted halves of R4's combine_2_NAA_D element, reflected into
	//	ONE table: stub_notransform_aa_AA.vs reads screen_res out of the corpus
	//	static_globals block and combine_2_naa_d.ps reads the same name, and
	//	parse_vk merges the two stages' views of one name into a single
	//	R_constant with a per-stage offset each - so they MUST share a table
	//	(r5_accum_pass_compile's own reason for the same pairing). Both
	//	helpers log their corpus-side failure reason themselves.
	//
	//	The distorted final element's pixel body is a stock file rather than a mod
	//	override, and carries nothing but a distortion define and an include of the
	//	undistorted body - so the FORMULAS still come from whichever override of
	//	that body the compiler's own include handler resolves. Its vertex body is
	//	stock and unoverridden too. R4 compiles this exact pair, which is the
	//	in-repo proof both names resolve.
	g_final_vs = r5_corpus_vs("stub_notransform_aa_AA", "r5_combine_final_vs", g_final_table,
	                          g_final_vs);
	if (!g_final_vs)
		return FALSE;
	g_final_ps = r5_pp_corpus_compile("combine_2_naa_d", g_final_table, "r5_combine_final");
	if (VK_NULL_HANDLE == g_final_ps)
		return FALSE;

	//	R4's g_aa_AA, fvf and streams verbatim: XYZRHW + seven texcoord sets,
	//	2D for 0-4 and 4D for 5-6, over the shared dynamic vertex stream and
	//	RCache.QuadIB. r5_decl_from_fvf turns that into exactly v_aa_AA's input
	//	signature, so the declaration this pipeline is built against is the
	//	corpus struct itself - see the g_final_geom declaration comment.
	//	Created here rather than in Create because it is only meaningful once
	//	the mounted VS that consumes it compiled.
	const u32 fvf_aa_AA = D3DFVF_XYZRHW | D3DFVF_TEX7 | D3DFVF_TEXCOORDSIZE2(0) |
		D3DFVF_TEXCOORDSIZE2(1) | D3DFVF_TEXCOORDSIZE2(2) | D3DFVF_TEXCOORDSIZE2(3) |
		D3DFVF_TEXCOORDSIZE2(4) | D3DFVF_TEXCOORDSIZE4(5) | D3DFVF_TEXCOORDSIZE4(6);
	g_final_geom.create(fvf_aa_AA, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_final_geom)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK combine_2: v_aa_AA geometry creation failed");
		return FALSE;
	}

	//	Every sampler common_samplers.h declares that reflects, each with its
	//	R4 semantics: the mounted body reaches s_distort/s_position through
	//	smp_nofilter (point/clamp), s_image and s_bloom through smp_rtlinear
	//	(linear/clamp), and s_lut_atlas plus screenspace_debanding.h's own
	//	taps through smp_linear (linear/wrap). smp_nofilter is the `required`
	//	name because gbuffer_load_data's non-MSAA arm samples exclusively
	//	through it - see r5_pp_prog_samplers for why that stays advisory.
	if (!r5_pp_fixed_function_state(g_final_table, "smp_nofilter", g_final_state))
		return FALSE;

	VK_StageReflection copy_stage;
//	The G-buffer visualiser arm and ONLY that arm - never a fallback for the
//	mounted body. It puts buffer values on screen with no tonemap, grade,
//	bloom, displacement, motion blur or dither, and pairs with the vertex-id
//	triangle rather than with the mounted vertex shader and its quad.
static LPCSTR g_FinalCopyPS =
	"Texture2D s_image;\n"
	"sampler smp_rtlinear;\n"
	"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
	"float4 main(VSOut i) : SV_Target\n"
	"{\n"
	"    return float4(s_image.Sample(smp_rtlinear, i.uv).rgb, 1.0);\n"
	"}\n";

	g_final_copy_ps = r5_comp_compile(g_FinalCopyPS, "ps_5_0", RC_dest_pixel, copy_stage,
	                                  g_final_copy_table, "r5_combine_final_copy");
	if (VK_NULL_HANDLE == g_final_copy_ps)
		return FALSE;
	if (!r5_pp_fixed_function_state(g_final_copy_table, "smp_rtlinear", g_final_copy_state))
		return FALSE;

	//	HARD-FAIL SET. Four names the mounted body provably samples on every
	//	path, so an absent one means the compiled shader is not the one this
	//	code was written against: s_image - loaded at the frame centre s_bloom
	//	- sampled through the linear sampler s_distort - the distortion read,
	//	compiled in by the distorted variant s_position - the G-buffer decode
	//	s_ssfx_bloom is NOT in this set, and that is the corpus speaking rather
	//	than a relaxation: the winning bloom-define header may leave its define
	//	commented out, so the mounted body never declares the resource and
	//	takes the core-bloom branch instead. When a profile turns SSFX_BLOOM on
	//	(stock G.A.M.M.A) the body declares s_ssfx_bloom INSTEAD of s_bloom, so
	//	s_bloom is then optional and the SSFX pyramid bound below is the source.
	R_constant* c_img = g_final_table.get("s_image");
	R_constant* c_blm = g_final_table.get("s_bloom");
	R_constant* c_dst = g_final_table.get("s_distort");
	R_constant* c_pos = g_final_table.get("s_position");
	R_constant* c_copy_img = g_final_copy_table.get("s_image");
	const bool blm_optional = g_final_table.get("s_ssfx_bloom") != nullptr;
	if (!c_img || (!c_blm && !blm_optional) || !c_dst || !c_pos || !c_copy_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK combine_2: texture missing from reflection (image %d bloom %d distort %d position %d copy %d)",
		    !!c_img, !!c_blm, !!c_dst, !!c_pos, !!c_copy_img);
		return FALSE;
	}

	//	OPTIONAL SET, bound iff the compiled body reflects the name AND R5
	//	owns the target. This is blender_combine.cpp's case-2/4 registration
	//	list minus what R5 has no producer for, and it is reflection-driven
	//	for exactly R4's own reason (r_dx10Texture's `if (!C) return;`,
	//	Blender_Recorder_R3.cpp): a declared name the body never samples is
	//	absent from the constant table and never reaches a slot. On THIS
	//	corpus every entry here is expected to be absent -
	//	 - s_diffuse: gbuffer_load_data samples it, but the mounted body reads
	//	   only gbd.P, so DXC eliminates the albedo tap;
	//	 - s_bloom_new: no r3 body in this install references it at all;
	//	 - s_ssfx_bloom: SSFX_BLOOM is commented out (see above);
	//	 - s_blur_2/4/8 and s_motion_vectors: night_vision.h declares taps on
	//	   them, but combine_2_naa.ps calls only compute_lens_mask /
	//	   aspect_ratio_correction(), so nvg_process/luma_sharpen/glitchEffect/
	//	   bokeh_pass are all unreachable.
	//	Registering them anyway costs one table lookup each at init and binds
	//	the moment a corpus variant does read one. An unbound reflected slot
	//	would read R5's 1x1 transparent-black stand-in, this file's
	//	established idiom for a missing optional input.
	struct FinalOptTex { LPCSTR name; ref_rt* rt; };
	const FinalOptTex opt[] = {
		{"s_diffuse", &rt_Color},
		{"s_bloom_new", &rt_pp_bloom},
		{"s_ssfx_bloom", &rt_ssfx_bloom1},
		{"s_ssfx_sss", &rt_ssfx_sss},
		{"s_blur_2", &rt_blur_2},
		{"s_blur_4", &rt_blur_4},
		{"s_blur_8", &rt_blur_8},
		{"s_motion_vectors", &rt_MotionVectors},
	};

	//	Corpus textures, R4's exact registry paths. Filesystem FIRST,
	//	then .create: CResourceManager::_CreateTexture always allocates and
	//	registers a CTexture before Preload/Load run, so a ref_texture handle
	//	is truthy even for a name with no backing file - the same finding
	//	ppgasmask_dudv_init's own comment records. A missing lut_atlas.dds
	//	leaves that slot on the stand-in, and ssfx_lut.x (ps_ssfx_lut, default
	//	all-zero) makes ssfx_lut_pp's closing lerp the identity, so the LUT
	//	degrades as the LUT and never as the frame.
	struct FinalCorpusTex { LPCSTR name; LPCSTR path; ref_texture* tex; };
	const FinalCorpusTex corpus_tex[] = {
		{"s_lut_atlas", "shaders\\lut_atlas", &g_final_lut_atlas},
		{"s_lens_dirt", "shaders\\lens_dirt", &g_final_lens_dirt},
		{"s_noise_1", "shaders\\noise\\noise_tex", &g_final_noise_1},
	};

	//	[chain][smaa]: smaa=1 is the SMAA variant - identical but for s_image,
	//	which reads rt_smaa_out instead of the chain source (section (ii); see
	//	g_final_tex's own declaration comment for why smaa=1 is still built
	//	twice, once per chain value, rather than shared). Built even when the
	//	SMAA/ chain targets are absent; phase_smaa/phase_pp_chain decide which
	//	entry the frame uses, and neither ever reports work it did not do.
	for (u32 chain = 0; chain < 2; ++chain)
	{
		ref_rt& chain_img = (1 == chain && rt_pp_scratch) ? rt_pp_scratch : rt_scene;
		for (u32 aa = 0; aa < 2; ++aa)
		{
			ref_rt& img = (aa && rt_smaa_out) ? rt_smaa_out : chain_img;
			g_final_tex[chain][aa] = xr_new<STextureList>();
			g_final_tex_nb[chain][aa] = xr_new<STextureList>();
			g_final_copy_tex[chain][aa] = xr_new<STextureList>();
			//	The chainless list drops s_bloom and nothing else: rt_bloom_1
			//	is undefined image memory until composite_bloom_init has run,
			//	and blend_soft(img, 0) - an sRGB inverse-tonemap add in the
			//	mounted closure - is the identity for a zero
			//	addend, so bloom fails as bloom, never as the frame. Every
			//	other input is orthogonal to whether the chain came up.
			STextureList* both[2] = {g_final_tex[chain][aa], g_final_tex_nb[chain][aa]};
			for (STextureList* list : both)
			{
				list->push_back(std::make_pair(u32(c_img->samp.index), img->pTexture));
				list->push_back(std::make_pair(u32(c_dst->samp.index), rt_Distort->pTexture));
				list->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
				for (const FinalOptTex& o : opt)
				{
					R_constant* c = g_final_table.get(o.name);
					if (c && *o.rt)
						list->push_back(std::make_pair(u32(c->samp.index), (*o.rt)->pTexture));
				}
				for (const FinalCorpusTex& t : corpus_tex)
				{
					R_constant* c = g_final_table.get(t.name);
					if (!c)
						continue;
					string_path fn;
					if (!*t.tex && !FS.exist(fn, "$game_textures$", t.path, ".dds"))
						continue;
					if (!*t.tex)
						t.tex->create(t.path);
					list->push_back(std::make_pair(u32(c->samp.index), *t.tex));
				}
			}
			if (c_blm)
				g_final_tex[chain][aa]->push_back(
					std::make_pair(u32(c_blm->samp.index), rt_bloom_1->pTexture));
			g_final_copy_tex[chain][aa]->push_back(
				std::make_pair(u32(c_copy_img->samp.index), img->pTexture));
		}
	}

	//	One line per reflected optional, so a corpus swap that switches one on
	//	is visible in the log rather than only in the picture.
	if (RenderDebug::Enabled())
	{
		for (const FinalOptTex& o : opt)
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK combine_2: %-18s %s", o.name,
			    !g_final_table.get(o.name) ? "not reflected (no consumer in this body)"
			    : *o.rt                    ? "bound"
			                               : "reflected but no R5 target - reads the stand-in");
		for (const FinalCorpusTex& t : corpus_tex)
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK combine_2: %-18s %s", t.name,
			    !g_final_table.get(t.name) ? "not reflected (no consumer in this body)"
			    : *t.tex                   ? "bound"
			                               : "reflected but $game_textures$ has no file - reads the stand-in");
	}
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK combine_2: ready (mounted r3\\combine_2_naa_d.ps)");
	return TRUE;
}

//	The edge-AA family: R4's own pair of mounted elements, plain and
//	distorted, both over the same mounted vertex body. Lazily invoked from
//	phase_combine_final() only when the AA flag is actually set, and latched
//	independently - a compile failure degrades to the always-available
//	non-AA pipeline rather than taking down the swapchain combine.
BOOL CRenderTarget::final_aa_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	R4's two elements differ only by the distortion define, which the
	//	second body supplies itself before including the first.
	static LPCSTR const aa_ps_name[FinalAAElementCount] = {
		"combine_2_aa",
		"combine_2_aa_d",
	};
	for (u32 element = FinalAAPlain; element < FinalAAElementCount; ++element)
	{
		R5FinalAAPass& pass = g_final_aa[element];
		//	Both stages share THIS element's table: the mounted vertex body
		//	and the pixel closure both consume screen_res, and a merged table
		//	is what lets one texture list carry both stages' bindings.
		//	Handle passed back as `reuse` so a re-init recycles this element's
		//	pool slot instead of spending another.
		pass.vs = r5_corpus_vs("stub_notransform_aa_AA", "r5_combine_final_aa_vs",
		                       pass.table, pass.vs);
		if (!pass.vs)
			return FALSE;
		pass.ps = r5_pp_corpus_compile(aa_ps_name[element], pass.table,
		                               "r5_combine_final_aa");
		if (VK_NULL_HANDLE == pass.ps)
			return FALSE;
		if (!r5_pp_fixed_function_state(pass.table, "smp_nofilter", pass.state))
			return FALSE;

		//	The three inputs the AA bodies genuinely sample. Distortion is
		//	required of the distorted element only; on the plain one it is
		//	bound if reflected, which is R4's registration parity.
		R_constant* c_img = pass.table.get("s_image");
		R_constant* c_blm = pass.table.get("s_bloom");
		R_constant* c_pos = pass.table.get("s_position");
		//	s_bloom is optional once this closure reflects s_ssfx_bloom instead
		//	(same rule as final_init above).
		const bool blm_optional = pass.table.get("s_ssfx_bloom") != nullptr;
		if (!c_img || (!c_blm && !blm_optional) || !c_pos)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK combine_2 aa: '%s' missing from the %s reflection",
			    !c_img ? "s_image" : ((!c_blm && !blm_optional) ? "s_bloom" : "s_position"),
			    aa_ps_name[element]);
			return FALSE;
		}
		R_constant* c_dst = pass.table.get("s_distort");
		if (!c_dst && FinalAADistort == element)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK combine_2 aa: 's_distort' missing from the distorted element's reflection");
			return FALSE;
		}

		//	Everything else R4's element registers: bound when this closure
		//	reflects it AND this renderer owns the source, never required. An
		//	include closure that turns a dead resource live gets its binding
		//	without any renderer change.
		struct AAOptTex { LPCSTR name; ref_rt* rt; };
		const AAOptTex opt[] = {
			{"s_diffuse", &rt_Color},
			{"s_bloom_new", &rt_pp_bloom},
			{"s_ssfx_bloom", &rt_ssfx_bloom1},
			{"s_ssfx_sss", &rt_ssfx_sss},
			{"s_blur_2", &rt_blur_2},
			{"s_blur_4", &rt_blur_4},
			{"s_blur_8", &rt_blur_8},
			{"s_motion_vectors", &rt_MotionVectors},
		};
		struct AACorpusTex { LPCSTR name; ref_texture* tex; };
		const AACorpusTex corpus_tex[] = {
			{"s_lut_atlas", &g_final_lut_atlas},
			{"s_lens_dirt", &g_final_lens_dirt},
			{"s_noise_1", &g_final_noise_1},
		};
		for (u32 chain = 0; chain < 2; ++chain)
		{
			ref_rt& chain_img = (1 == chain && rt_pp_scratch) ? rt_pp_scratch : rt_scene;
			for (u32 aa = 0; aa < 2; ++aa)
			{
				ref_rt& img = (aa && rt_smaa_out) ? rt_smaa_out : chain_img;
				//	Two lists per slot, differing ONLY in the bloom source:
				//	set_Textures rebinds on list POINTER change, so the
				//	with-bloom and no-bloom shapes must be separate objects
				//	rather than one list mutated per frame.
				auto build = [&](STextureList*& list, BOOL with_bloom)
				{
					list = xr_new<STextureList>();
					list->push_back(std::make_pair(u32(c_img->samp.index), img->pTexture));
					if (with_bloom && c_blm)
						list->push_back(std::make_pair(u32(c_blm->samp.index), rt_bloom_1->pTexture));
					list->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
					if (c_dst && rt_Distort)
						list->push_back(std::make_pair(u32(c_dst->samp.index), rt_Distort->pTexture));
					for (const AAOptTex& o : opt)
					{
						R_constant* c = pass.table.get(o.name);
						if (c && *o.rt)
							list->push_back(std::make_pair(u32(c->samp.index), (*o.rt)->pTexture));
					}
					for (const AACorpusTex& t : corpus_tex)
					{
						R_constant* c = pass.table.get(t.name);
						if (!c)
							continue;
						if (*t.tex)
							list->push_back(std::make_pair(u32(c->samp.index), *t.tex));
					}
				};
				build(pass.tex[chain][aa], TRUE);
				build(pass.tex_nb[chain][aa], FALSE);
			}
		}
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK combine_2 aa: ready (mounted plain + distorted elements)");
	return TRUE;
}


//	R4's phase_bloom, pass for pass. Skipped in the visualiser so a debug
//	frame neither blooms nor leaves residue in the chain the next real frame
//	would blend against.
void CRenderTarget::phase_bloom()
{
	if (!Valid() || !m_bloom_ok || r__vkdebug_gbuffer)
		return;
	if (!m_bloomchain_ready)
	{
		if (m_bloomchain_failed)
			return;
		m_bloomchain_ready = composite_bloom_init();
		if (!m_bloomchain_ready)
		{
			m_bloomchain_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK bloom: setup failed, bloom disabled");
			return;
		}
	}

	//	R4's temporal weight, updated exactly as r4_rendertarget_phase_bloom.cpp
	//	does before the build (the shader consumes it through the blend factor
	//	the alpha carries, not through b_params.w - also exactly R4).
	f_bloom_factor = .9f * f_bloom_factor + .1f * ps_r2_ls_bloom_speed * Device.fTimeDelta;
	const float s = ps_r2_ls_bloom_threshold;

	if (!g_bloom_build_vs || !g_bloom_filter_vs || !g_bloom_fast_vs || !g_bloom_geom_ready)
		return;

	//	R4 uses EPS here, not 0 - r4_rendertarget_phase_bloom.cpp writes
	//	`pv->p.set(EPS, float(th + EPS), EPS, 1.f)`. phase_luminance uses 0.
	//	Both are carried literally rather than normalised.
	u32 Offset = 0;

	//	Build: the high image bright-passed into the chain head, mounted
	//	bloom_build.ps over mounted stub_notransform_build.vs over R4's v_build
	//	quad. Ring is r4_rendertarget_phase_bloom.cpp verbatim - a 2x2 ring
	//	whose radius is one SOURCE texel scaled per axis by the half-
	//	resolution-to-bloom-target ratio, centred half a source texel in. Note
	//	the ring is in SOURCE (screen) units while the quad is in DESTINATION
	//	(bloom target) pixels; that asymmetry is R4's, and it is why
	//	r5_bloom_stream_res takes the destination extent while the ring divides
	//	by the device extent.
	{
		const float dw = float(Device.dwWidth), dh = float(Device.dwHeight);
		const float tw = float(BLOOM_size_X), th = float(BLOOM_size_Y);
		const Fvector2 one = {(1.f / dw) * ((dw * 0.5f) / tw), (1.f / dh) * ((dh * 0.5f) / th)};
		const Fvector2 half = {0.5f / dw, 0.5f / dh};
		const Fvector2 a0 = {half.x, half.y};
		const Fvector2 a1 = {half.x + one.x, half.y};
		const Fvector2 a2 = {half.x, half.y + one.y};
		const Fvector2 a3 = {half.x + one.x, half.y + one.y};
		r5_fill_build_quad(tw, th, EPS, a0, a1, a2, a3, Offset);

		r5_set_single_RT(rt_bloom_1->pRT, nullptr);
		RCache.set_States(g_bloom_build_state);
		RCache.set_Geometry(g_bloom_build_geom);
		RCache.set_VS(g_bloom_build_vs);
		RCache.set_PS((ID3DPixelShader*)g_bloom_build_ps, "r5_bloom_build");
		RCache.set_Constants(&g_bloom_build_table);
		RCache.set_Textures(g_bloom_build_tex);
		RCache.set_c("b_params", s, s, s, f_bloom_factor);
		r5_bloom_stream_res(tw, th);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}

	//	R4's slot exactly (r4_rendertarget_phase_bloom.cpp, "// Capture
	//	luminance values" - immediately after the build draw, ahead of the
	//	filters). It must be HERE rather than merely "after phase_bloom": the
	//	meter reads rt_bloom_1, and the filter passes below overwrite that
	//	target with the blurred chain. Metering the blur would meter a
	//	low-passed frame - close on the average, wrong on exactly the small
	//	bright highlights adaptation exists to react to.
	//
	//	Its own census slot (r5.h:R5P_lum), not folded into bloom's: this is
	//	three more full pipeline setups plus a 256x256 -> 64 -> 8 -> 1 reduction
	//	chain that runs every frame whatever the scene holds, which is exactly
	//	the shape of cost the census exists to name. R5_PHASE nests, so bloom's
	//	own slot has this subtracted out of it.
	{
		R5_PHASE(R5P_lum);
		phase_luminance();
	}

	//	R4's SSFX early return, verbatim: `phase_luminance(); if (o.ssfx_bloom)
	//	return;` - the legacy FASTBLOOM/slow-gauss filters below never run when
	//	SSFX bloom owns the effect. R5's final combine still samples rt_bloom_1
	//	(g_final_tex/g_final_tex_nb above), so leaving this out was not wasted
	//	work alone: the legacy filter's blurred result overwrote rt_bloom_1
	//	AFTER ssfxbloom's own build/combine chain had already produced its own
	//	pyramid, so the final composite picked up the legacy filter's output
	//	instead of (or blended against) SSFX's.
	if (RImplementation.o.ssfx_bloom)
		return;

	const float bw = float(BLOOM_size_X), bh = float(BLOOM_size_Y);

	if (ps_r2_ls_flags.test(R2FLAG_FASTBLOOM))
	{
		//	FAST FILTER, mounted bloom_filter_f.ps over mounted
		//	stub_notransform_build.vs: a four-corner box at +-kernel_b texels
		//	around the half-texel centre. Ring is
		//	r4_rendertarget_phase_bloom.cpp verbatim - note R4 scales the
		//	VERTICAL radius by 1/_h, i.e. by the bloom target's own aspect, NOT
		//	by the screen's (the embedded body this replaced multiplied by
		//	Device aspect, which is a different kernel on any non-square
		//	target).
		//	R4 fills the quad ONCE and draws it twice - the ring does not
		//	depend on the pass - so the fill sits outside the loop here too and
		//	both draws share one Offset.
		const float ddw = (1.f / bw) * ps_r2_ls_bloom_kernel_b;
		const float ddh = (1.f / bh) * ps_r2_ls_bloom_kernel_b;
		const Fvector2 p0 = {0.5f / bw, 0.5f / bh};
		const Fvector2 a0 = {p0.x - ddw, p0.y - ddh};
		const Fvector2 a1 = {p0.x + ddw, p0.y + ddh};
		const Fvector2 a2 = {p0.x + ddw, p0.y - ddh};
		const Fvector2 a3 = {p0.x - ddw, p0.y + ddh};
		r5_fill_build_quad(bw, bh, EPS, a0, a1, a2, a3, Offset);

		for (u32 pass = 0; pass < 2; ++pass)
		{
			r5_set_single_RT((pass ? rt_bloom_1 : rt_bloom_2)->pRT, nullptr);
			RCache.set_States(g_bloom_fast_state);
			RCache.set_Geometry(g_bloom_build_geom);
			RCache.set_VS(g_bloom_fast_vs);
			RCache.set_PS((ID3DPixelShader*)g_bloom_fast_ps, "r5_bloom_fast");
			RCache.set_Constants(&g_bloom_fast_table);
			RCache.set_Textures(g_bloom_fast_tex[pass]);
			r5_bloom_stream_res(bw, bh);
			RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
		}
		return;
	}

	//	SLOW FILTER, mounted bloom_filter.ps: the separable gauss, X into
	//	bloom_2 then Y back into bloom_1, weights from CalcGauss_wave on the
	//	console kernel exactly as R4. Two things the embedded twin got to hide
	//	and this does not: the weights are ONE ARRAY, `float4 weight[2]`, not
	//	two scalars named weight0/weight1. set_ca is R4's own upload for it. -
	//	there is no f_dir. The axis IS the ring: the horizontal pass walks its
	//	taps along .x and the vertical along .y, which is why the two rings below
	//	are separate expressions rather than one plus a direction constant.
	//	R4's vertical kernel additionally narrows by dwHeight/dwWidth. Both
	//	rings are r4_rendertarget_phase_bloom.cpp's horizontal and
	//	vertical rings verbatim: centre plus taps at -1, -3, -5,... -13 texels, a
	//	one-sided sparse kernel whose centre sits half a texel in. The .zw
	//	halves carry R4's mirrored +i taps, which bloom_filter.ps does not read
	//	(it samples .xy only) - kept because the ring is R4's data, not this
	//	file's derivation of it. uv0.zw is R4's literal (0,0) here, which the
	//	vertex-buffer fill can now honour exactly (r5_fill_filter_quad's
	//	`zero_uv0_zw`) instead of arguing it is unread.
	const Fvector2 two = {2.f / bw, 2.f / bh};
	const Fvector2 one = {1.f / bw, 1.f / bh};
	const Fvector2 half = {0.5f / bw, 0.5f / bh};
	for (u32 pass = 0; pass < 2; ++pass)
	{
		Fvector4 w0, w1;
		//	Horizontal takes the console kernel; vertical narrows it by the
		//	screen aspect, R4's own asymmetry.
		const float kernel = pass
			? ps_r2_ls_bloom_kernel_g * float(Device.dwHeight) / float(Device.dwWidth)
			: ps_r2_ls_bloom_kernel_g;
		r5_CalcGauss_wave(w0, w1, kernel, kernel / 3.f, ps_r2_ls_bloom_kernel_scale);

		Fvector4 ring[8];
		ring[0].set(half.x, half.y, half.y, half.x);
		if (pass)
		{
			ring[1].set(half.x, ring[0].y - one.y - half.y, half.y + one.y + ring[0].z, half.x);
			for (u32 k = 2; k < 8; ++k)
				ring[k].set(half.x, ring[k - 1].y - two.y, two.y + ring[k - 1].z, half.x);
		}
		else
		{
			ring[1].set(ring[0].x - one.x - half.x, half.y, half.y, ring[0].w + one.x + half.x);
			for (u32 k = 2; k < 8; ++k)
				ring[k].set(ring[k - 1].x - two.x, half.y, half.y, ring[k - 1].w + two.x);
		}
		r5_fill_filter_quad(bw, bh, EPS, ring, true, Offset);

		r5_set_single_RT((pass ? rt_bloom_1 : rt_bloom_2)->pRT, nullptr);
		RCache.set_States(g_bloom_filter_state);
		RCache.set_Geometry(g_bloom_filter_geom);
		RCache.set_VS(g_bloom_filter_vs);
		RCache.set_PS((ID3DPixelShader*)g_bloom_filter_ps, "r5_bloom_filter");
		RCache.set_Constants(&g_bloom_filter_table);
		RCache.set_Textures(g_bloom_filter_tex[pass]);
		r5_bloom_stream_res(bw, bh);
		RCache.set_ca("weight", 0, w0);
		RCache.set_ca("weight", 1, w1);
		RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
	}
}

//////////////////////////////////////////////////////////////////////////
//	The corpus-PS compile helper. Every other pass in this file compiles an
//	embedded LPCSTR literal (r5_comp_compile above); this one reads a DEPLOYED
//	r3\<ps_name>.ps off $game_shaders$ instead, because the remaining corpus
//	stages ARE the mod-authoring surface (blur, pp-bloom, DoF, gasmask,
//	nightvision, heatvision, fakescope) - embedding the stock body would ship
//	an identity where the install has content, and embedding a GAMMA body is
//	not something this repo can read. CResourceManager::_CreatePS is the
//	R4-parity name for this on paper but is NOT usable here: it fills an
//	SVS/SPS and destroying one routes through DEV (dxRenderDeviceRender.h) into
//	a CResourceManager R5 does not own yet - the identical finding already
//	recorded at r5_stubs.cpp's r5_pso_load (the -dxdebug pipeline self-test
//	helper, which has this exact shape but is `static` and file-local, so it
//	cannot be called across the translation unit boundary). This duplicates
//	that shape instead: read straight off $game_shaders$, compile/cache through
//	the same ShaderCompilerVK/ VK_ShaderCache pair every embedded pass in this
//	file already uses, reflect into the caller's own table, and pull in the
//	normal R5 shader configuration (r5_build_shader_defines) exactly as
//	CRender:: shader_compile does for every OTHER shader this engine compiles -
//	a corpus .ps is not exempt from the option/quality define set.
static VkShaderModule r5_pp_corpus_compile(LPCSTR ps_name, R_constant_table& table, LPCSTR debug_name)
{
	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path variant;
	r5_build_shader_defines(defines, variant);

	VkShaderModule module = VK_NULL_HANDLE;
	VK_StageReflection stage;
	if (!r5_corpus_shader_load(ps_name, ".ps", "ps_5_0", RC_dest_pixel, defines, module, table, stage))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK corpus pass: %s.ps unavailable for %s", ps_name, debug_name);
		return VK_NULL_HANDLE;
	}
	return module;
}

//	One mounted PASS: R4's own vertex body and R4's own pixel body, both
//	reflected into THIS pass's single table. The vertex reflection has to land
//	in this table because a constant upload is dispatched by its destination
//	stage, so the vertex handle is per pass and never shared between passes.
//	The handle goes in and comes back out, so a re-init recycles its pool slot
//	rather than spending another.
//
//	Order is load bearing: the vertex stage must be reflected into the table
//	before the caller builds its state from that same table.
BOOL CRenderTarget::pp_stage_init(LPCSTR vs_name, LPCSTR ps_name, LPCSTR debug_name,
                                  R_constant_table& table, VkShaderModule& out_ps,
                                  SVS*& out_vs)
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	if (!r5_screen_geom_ensure())
		return FALSE;
	out_vs = r5_corpus_vs(vs_name, debug_name, table, out_vs);
	if (!out_vs)
		return FALSE;
	out_ps = r5_pp_corpus_compile(ps_name, table, debug_name);
	return VK_NULL_HANDLE != out_ps;
}

//	R4's phase_pp_bloom constants, shared code already compiled into R5.
extern Fvector4 ps_pp_bloom_thresh;
extern Fvector4 ps_pp_bloom_weight;

static VkShaderModule g_ppblur_ps = VK_NULL_HANDLE;
static SVS* g_ppblur_vs = nullptr;
static VkShaderModule g_ppbloom_ps = VK_NULL_HANDLE;
static SVS* g_ppbloom_vs = nullptr;
static vkState* g_ppblur_state = nullptr;
static vkState* g_ppbloom_state = nullptr;
static R_constant_table g_ppblur_table;
static R_constant_table g_ppbloom_table;
//	Four immutable lists - one per blur draw's SOURCE, never mutated in place:
//	CBackend::set_Textures early-outs on pointer equality
//	(R_Backend_Runtime.cpp, `if (T == _T) return`), so reusing one list object
//	across draws whose source differs would leave the SECOND draw sampling the
//	FIRST draw's texture. The three "Horizontal" draws share g_ppblur_tex_src
//	(all three read the same rt_scene - see phase_pp_chain's own comment); each
//	"Vertical" draw gets its own, since each reads a DIFFERENT octave's
//	horizontal scratch.
static STextureList* g_ppblur_tex_src = nullptr;
static STextureList* g_ppblur_tex_h2 = nullptr;
static STextureList* g_ppblur_tex_h4 = nullptr;
static STextureList* g_ppblur_tex_h8 = nullptr;
static STextureList* g_ppbloom_tex = nullptr;

//	DoF's two elements (blender_dof.cpp case 0/1), independent
//	shader/state/table pairs - E[0] depth_of_field writes rt_dof, E[1]
//	post_processing reads it back into the chain.
static VkShaderModule g_ppdof_ps = VK_NULL_HANDLE;
static SVS* g_ppdof_vs = nullptr;
static VkShaderModule g_ppdofcopy_ps = VK_NULL_HANDLE;
static SVS* g_ppdofcopy_vs = nullptr;
static vkState* g_ppdof_state = nullptr;
static vkState* g_ppdofcopy_state = nullptr;
static R_constant_table g_ppdof_table;
static R_constant_table g_ppdofcopy_table;
//	E[0]'s s_image source varies with pp_chain_src() (index 0 = rt_scene, 1 =
//	rt_pp_scratch) - two lists, indexed by m_pp_chain, never one mutated in
//	place, same trap as g_final_tex[2]/g_ppblur_tex_* above. E[1]'s
//	samplero_pepero is always rt_dof, one fixed list suffices.
static STextureList* g_ppdof_tex[2] = {nullptr, nullptr};
static STextureList* g_ppdofcopy_tex = nullptr;

//	LUT stage globals - see lut_init's own header comment (r5_rendertarget.h)
//	for the "unnumbered, not " note and the full R4 citation. Chain-indexed
//	like DoF/gasmask above (0=rt_scene, 1=rt_pp_scratch), same set_Textures
//	pointer-equality reason.
static VkShaderModule g_lut_ps = VK_NULL_HANDLE;
static SVS* g_lut_vs = nullptr;
static vkState* g_lut_state = nullptr;
static R_constant_table g_lut_table;
static STextureList* g_lut_tex[2] = {nullptr, nullptr};
//	The LUT stage sits between /DoF and /gasmask in R4's actual order, NOT ""
//	(already used that code for heat vision below). See lut_init's own header
//	comment (r5_rendertarget.h) for the full R4 citation and why this stage is
//	functionally identity on the deployed corpus.
BOOL CRenderTarget::lut_init()
{
	if (!pp_stage_init("stub_screen_space", "pp_lut", "r5_pp_lut", g_lut_table, g_lut_ps, g_lut_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_lut_table, "smp_nofilter", g_lut_state))
		return FALSE;

	R_constant* c_img = g_lut_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from lut reflection");
		return FALSE;
	}
	xr_delete(g_lut_tex[0]);
	xr_delete(g_lut_tex[1]);
	g_lut_tex[0] = xr_new<STextureList>();
	g_lut_tex[1] = xr_new<STextureList>();
	g_lut_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
	g_lut_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: lut ready");
	return TRUE;
}

//	The gasmask dudv stage, R4's blender_gasmask_dudv.cpp verbatim. Owns no
//	dedicated render target - reads pp_chain_src() and writes pp_chain_dst()
//	directly (R5's ping-pong standing in for R4's u_setrt/CopyResource pair,
//	"(ii)"), the same shape as DoF's E[1]. Droplets (blender_gasmask_drops.cpp)
//	is a separate stage, independently gated but nested inside the SAME
//	mask_control.x gate at the draw site, matching R4's own nesting
//	(r4_rendertarget_phase_combine.cpp: droplets without a mask is not a
//	reachable state).
static VkShaderModule g_ppgasmask_dudv_ps = VK_NULL_HANDLE;
static SVS* g_ppgasmask_dudv_vs = nullptr;
static VkShaderModule g_ppgasmask_drops_ps = VK_NULL_HANDLE;
static SVS* g_ppgasmask_drops_vs = nullptr;
static vkState* g_ppgasmask_dudv_state = nullptr;
static vkState* g_ppgasmask_drops_state = nullptr;
static R_constant_table g_ppgasmask_dudv_table;
static R_constant_table g_ppgasmask_drops_table;
//	Indexed by m_pp_chain (0=rt_scene, 1=rt_pp_scratch) for the same
//	set_Textures pointer-equality reason as g_ppdof_tex above.
static STextureList* g_ppgasmask_dudv_tex[2] = {nullptr, nullptr};
static STextureList* g_ppgasmask_drops_tex[2] = {nullptr, nullptr};
//	Content textures, R4's exact registry paths - loaded once, guarded, and
//	NEVER torn down by r5_ppchain_shutdown/Destroy: the same permanent-asset
//	idiom g_smaa_area/g_sunmask already use, since unlike the render targets
//	above these do not depend on m_width/ m_height and a vid_restart gains
//	nothing by reloading them.
static ref_texture g_mask_nm[10];
static ref_texture g_mask_droplets;
static ref_texture g_mask_noise;

//	Night vision / heat vision / fake scope globals -
//	see their init functions' own header comments (r5_rendertarget.h) for the
//	full R4 citations. Chain-indexed like DoF/gasmask/LUT above (0=rt_scene,
//	1=rt_pp_scratch).
static VkShaderModule g_nightvision_ps[3] = {VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
static SVS* g_nightvision_vs[3] = {};
static vkState* g_nightvision_state[3] = {nullptr, nullptr, nullptr};
static R_constant_table g_nightvision_table[3];
static STextureList* g_nightvision_tex[3][2] = {};
static VkShaderModule g_heatvision_ps = VK_NULL_HANDLE;
static SVS* g_heatvision_vs = nullptr;
static vkState* g_heatvision_state = nullptr;
static R_constant_table g_heatvision_table;
static STextureList* g_heatvision_tex[2] = {nullptr, nullptr};
static VkShaderModule g_fakescope_ps = VK_NULL_HANDLE;
static SVS* g_fakescope_vs = nullptr;
static vkState* g_fakescope_state = nullptr;
static R_constant_table g_fakescope_table;
static STextureList* g_fakescope_tex[2] = {nullptr, nullptr};
//	BLOCK finding 2: s_scope's registry alias. $user$ name, not a file asset -
//	same lazy-create/never-explicitly-freed lifecycle as
//	g_env0/g_env1/g_sunmask above (combine's own comment), because
//	r2_RT_scopert has no R5 writer either. Create() allocates rt_ScopeRT under
//	that name (R4's rt_fakescope), so the handle resolves to a real target
//	holding whatever its initial transition left, as R4's own
//	undefined-until-written one does; the 1x1 stand-in only covers a failed
//	allocation.
static ref_texture g_fakescope_scope;


//	The menu compositor. Single fixed list, not chain-indexed like the pp-chain
//	stages above - rt_menu_color/ rt_menu_mask are dedicated targets whose
//	pointer never changes frame to frame (unlike rt_scene/rt_pp_scratch's ping-
//	pong), so one STextureList built once at init is not the set_Textures
//	pointer-equality trap - only a list that changes WHICH texture it names
//	between draws needs the two-list alternation.
static VkShaderModule g_menu_distort_ps = VK_NULL_HANDLE;
static SVS* g_menu_distort_vs = nullptr;
static vkState* g_menu_distort_state = nullptr;
static R_constant_table g_menu_distort_table;
static STextureList* g_menu_distort_tex = nullptr;

static void r5_menu_distort_shutdown()
{
	r5_destroy_module(g_menu_distort_ps);
	g_menu_distort_vs = nullptr;
	g_menu_distort_table.clear();
	xr_delete(g_menu_distort_tex);
	r5_release_state(g_menu_distort_state);
}


static void r5_ppchain_shutdown()
{
	r5_destroy_module(g_ppblur_ps);
	g_ppblur_vs = nullptr;
	r5_destroy_module(g_ppbloom_ps);
	g_ppbloom_vs = nullptr;
	r5_destroy_module(g_ppdof_ps);
	g_ppdof_vs = nullptr;
	r5_destroy_module(g_ppdofcopy_ps);
	g_ppdofcopy_vs = nullptr;
	r5_destroy_module(g_ppgasmask_dudv_ps);
	g_ppgasmask_dudv_vs = nullptr;
	r5_destroy_module(g_ppgasmask_drops_ps);
	g_ppgasmask_drops_vs = nullptr;
	r5_destroy_module(g_lut_ps);
	g_lut_vs = nullptr;
	r5_destroy_module(g_heatvision_ps);
	g_heatvision_vs = nullptr;
	r5_destroy_module(g_fakescope_ps);
	g_fakescope_vs = nullptr;
	g_ppblur_table.clear();
	g_ppbloom_table.clear();
	g_ppdof_table.clear();
	g_ppdofcopy_table.clear();
	g_ppgasmask_dudv_table.clear();
	g_ppgasmask_drops_table.clear();
	for (u32 i = 0; i < 3; ++i)
	{
		r5_destroy_module(g_nightvision_ps[i]);
		g_nightvision_vs[i] = nullptr;
	}
	g_heatvision_table.clear();
	g_fakescope_table.clear();
	xr_delete(g_ppblur_tex_src);
	xr_delete(g_ppblur_tex_h2);
	xr_delete(g_ppblur_tex_h4);
	xr_delete(g_ppblur_tex_h8);
	xr_delete(g_ppbloom_tex);
	xr_delete(g_ppdof_tex[0]);
	xr_delete(g_ppdof_tex[1]);
	xr_delete(g_ppdofcopy_tex);
	xr_delete(g_ppgasmask_dudv_tex[0]);
	xr_delete(g_ppgasmask_dudv_tex[1]);
	xr_delete(g_ppgasmask_drops_tex[0]);
	xr_delete(g_ppgasmask_drops_tex[1]);
	xr_delete(g_lut_tex[0]);
	xr_delete(g_lut_tex[1]);
	for (u32 i = 0; i < 3; ++i)
	{
		xr_delete(g_nightvision_tex[i][0]);
		xr_delete(g_nightvision_tex[i][1]);
	}
	xr_delete(g_heatvision_tex[0]);
	xr_delete(g_heatvision_tex[1]);
	xr_delete(g_fakescope_tex[0]);
	xr_delete(g_fakescope_tex[1]);
	r5_release_state(g_ppblur_state);
	r5_release_state(g_ppbloom_state);
	r5_release_state(g_ppdof_state);
	r5_release_state(g_ppdofcopy_state);
	r5_release_state(g_ppgasmask_dudv_state);
	r5_release_state(g_ppgasmask_drops_state);
	r5_release_state(g_lut_state);
	for (u32 i = 0; i < 3; ++i)
		r5_release_state(g_nightvision_state[i]);
	r5_release_state(g_heatvision_state);
	r5_release_state(g_fakescope_state);
}

//	Programs every sampler common_samplers.h declares that a corpus stage in
//	this file is known to need, each by its reflected slot and only when the
//	compiled module's reflection actually carries it (an unused declaration
//	never reflects out of a given .ps). States are common_samplers.h's own
//	inline comments - R4's real semantics, NOT this file's unrelated reuse of
//	the smp_base NAME for a point-filtered G-buffer read in its own EMBEDDED
//	shaders (the R5_SCENE_COMMON/SSAO comment) - that is a different, R5-only
//	convention that does not apply to a corpus-compiled body: smp_nofilter:
//	CLAMP, POINT/NONE/POINT smp_rtlinear: CLAMP, LINEAR/NONE/LINEAR smp_linear:
//	WRAP, LINEAR/LINEAR/LINEAR (gasmask_drops needs this one -
//	blender_gasmask_drops.cpp) smp_base: WRAP, ANISOTROPIC/LINEAR/ANISOTROPIC
//	'required' names a sampler that MUST reflect or the stage fails to init
//	(both of THIS task's deployed .ps files sample exclusively through
//	smp_nofilter - verified against.../r3/pp_blur.ps and pp_bloom.ps, amending
//	the contract "smp_rtlinear-equivalent" text); every other name is bound
//	only if present. Sets every SAMP state directly rather than through
//	r5_set_sampler: that helper hardcodes MIPFILTER=NONE, which
//	smp_linear/smp_base's R4 semantics both contradict (MIPFILTER=LINEAR).
static BOOL r5_pp_prog_samplers(R_constant_table& table, SimulatorStates& code, LPCSTR required)
{
	struct SampSpec { LPCSTR name; u32 min_mag; u32 mip; u32 addr; };
	static const SampSpec samplers[] = {
		{"smp_nofilter", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		{"smp_rtlinear", D3DTEXF_LINEAR, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
		{"smp_linear", D3DTEXF_LINEAR, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
		{"smp_base", D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTADDRESS_WRAP},
		//	The first corpus shader in this file to actually SAMPLE through a
		//	locally-declared "smp_point" (ssfx_taa.ps/ssfx_taa_sharp.ps -
		//	motion blur's own smp_point declaration, by contrast, is dead in
		//	that shader's body and was deliberately left unbound). Same
		//	point/no-mip/clamp semantics as smp_nofilter - X-Ray's own naming
		//	convention for this exact filter combination, just a different
		//	declared name in this corpus family.
		{"smp_point", D3DTEXF_POINT, D3DTEXF_NONE, D3DTADDRESS_CLAMP},
	};
	BOOL found_required = FALSE, found_any = FALSE;
	for (const auto& s : samplers)
	{
		const R_constant* c = table.get(s.name);
		if (!c)
			continue;
		const u32 slot = u32(c->samp.index);
		code.set_SAMP(slot, D3DSAMP_MINFILTER, s.min_mag);
		code.set_SAMP(slot, D3DSAMP_MAGFILTER, s.min_mag);
		code.set_SAMP(slot, D3DSAMP_MIPFILTER, s.mip);
		code.set_SAMP(slot, D3DSAMP_ADDRESSU, s.addr);
		code.set_SAMP(slot, D3DSAMP_ADDRESSV, s.addr);
		found_any = TRUE;
		if (required && 0 == xr_strcmp(s.name, required))
			found_required = TRUE;
	}
	//	`required` is the caller's EXPECTED sampler, not a hard contract:
	//	corpus versions legitimately swap which bank sampler a body uses
	//	(deployed ssfx_rain.ps samples smp_rtlinear where R4's blender
	//	declares smp_nofilter - that shader's own init comment; this
	//	install's IL/SSR/blur/gasmask/sss_ext bodies do the same). DXC
	//	reflection only keeps SAMPLED names, so requiring one exact name
	//	hard-failed five whole features over a filtering-neutral corpus
	//	difference. Every reflected bank sampler above is programmed with
	//	its correct per-name state regardless; the only genuine failure is
	//	a body reflecting NO bank sampler at all (it would draw through
	//	whatever the pipeline defaults to - that stays a hard error).
	if (required && !found_required && found_any)
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK pp_chain: '%s' not reflected (corpus samples through another bank sampler) - continuing", required);
	if (!found_any)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: no known sampler ('%s' expected) in reflection", required ? required : "none");
		return FALSE;
	}
	return TRUE;
}

//	Collapses the fixed-function tail every pp-chain stage repeats right after
//	pp_stage_init()'s shader-compile and reflection step: depth test and write,
//	stencil and blend all off, culling none, then the sampler programming and
//	the state create.
//
//	Output-parameter shape rather than a return value, so every call site's
//	failure behaviour is exactly what it was inlined: a sampler-bind failure
//	returns FALSE WITHOUT touching `out`, leaving the caller's global at
//	whatever it held, and only a successful bind reaches the state create -
//	whose result is assigned unconditionally, including a null one.
static BOOL r5_pp_fixed_function_state(R_constant_table& table, LPCSTR sampler_req, vkState*& out)
{
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	if (!r5_pp_prog_samplers(table, code, sampler_req))
		return FALSE;
	out = vkState::Create(code);
	return TRUE;
}

//	Independent of ppbloom_init below - requires each corpus stage to degrade
//	on its own rather than one compile failure taking down the sibling that
//	does not actually depend on it on THIS install (the vanilla pp_bloom.ps
//	stub never samples s_blur_ 2/4/8 - see phase_pp_chain's own note). A real
//	GAMMA pp_bloom.ps that DOES sample the blur octaves degrades gracefully too
//	if blur alone failed: the unbound optional s_blur_2/4/8 slots read the 1x1
//	transparent-black stand-in, this file's established idiom for a missing
//	optional input (rt_Distort/s_occ and siblings) - bloom fails as bloom,
//	never as the frame.
BOOL CRenderTarget::ppblur_init()
{
	if (!pp_stage_init("stub_screen_space", "pp_blur", "r5_pp_blur", g_ppblur_table, g_ppblur_ps, g_ppblur_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_ppblur_table, "smp_nofilter", g_ppblur_state))
		return FALSE;

	R_constant* c_img_blur = g_ppblur_table.get("s_image");
	if (!c_img_blur)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from pp_blur reflection");
		return FALSE;
	}
	const u32 slot_blur_img = u32(c_img_blur->samp.index);
	g_ppblur_tex_src = xr_new<STextureList>();
	g_ppblur_tex_src->push_back(std::make_pair(slot_blur_img, rt_scene->pTexture));
	g_ppblur_tex_h2 = xr_new<STextureList>();
	g_ppblur_tex_h2->push_back(std::make_pair(slot_blur_img, rt_blur_h_2->pTexture));
	g_ppblur_tex_h4 = xr_new<STextureList>();
	g_ppblur_tex_h4->push_back(std::make_pair(slot_blur_img, rt_blur_h_4->pTexture));
	g_ppblur_tex_h8 = xr_new<STextureList>();
	g_ppblur_tex_h8->push_back(std::make_pair(slot_blur_img, rt_blur_h_8->pTexture));

	//	s_position, bind-if-reflected: the mounted pp_blur.ps's NVG-branch
	//	half-res DOF passes read `s_position.Load(...).z` (both the centre tap
	//	and every ring sample) to weight the blur by scene depth so it does
	//	not blur across a depth discontinuity - divided by farthest_depth and
	//	compared with a 0.04 threshold. Left unbound, the 1x1 transparent-
	//	black stand-in's .z reads 0 for every tap, collapsing every one of
	//	those comparisons to the same constant and degrading the NVG DOF
	//	blur to a plain non-depth-aware blur - narrow (NVG-only) but real, so
	//	this is a genuine bind, not a cosmetic one. Bound to all four lists:
	//	the shader's NVG branch is reached regardless of which blur_params.z
	//	tier is running, the same reach s_image already has across all four.
	R_constant* c_pos_blur = g_ppblur_table.get("s_position");
	if (c_pos_blur && rt_Position)
	{
		const u32 slot_pos_blur = u32(c_pos_blur->samp.index);
		g_ppblur_tex_src->push_back(std::make_pair(slot_pos_blur, rt_Position->pTexture));
		g_ppblur_tex_h2->push_back(std::make_pair(slot_pos_blur, rt_Position->pTexture));
		g_ppblur_tex_h4->push_back(std::make_pair(slot_pos_blur, rt_Position->pTexture));
		g_ppblur_tex_h8->push_back(std::make_pair(slot_pos_blur, rt_Position->pTexture));
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: blur ready");
	return TRUE;
}

//	Independent of ppblur_init above - see that function's own comment.
BOOL CRenderTarget::ppbloom_init()
{
	if (!pp_stage_init("stub_screen_space", "pp_bloom", "r5_pp_bloom", g_ppbloom_table, g_ppbloom_ps, g_ppbloom_vs))
		return FALSE;

	//	Every name this helper knows is bound if present - smp_nofilter is
	//	the only one THIS install's stub reflects, but a real GAMMA body
	//	declaring smp_rtlinear/smp_linear/smp_base too (all four are
	//	global declarations, common_samplers.h) gets each one's correct R4
	//	state rather than drawing with whatever the pipeline defaults to.
	if (!r5_pp_fixed_function_state(g_ppbloom_table, "smp_nofilter", g_ppbloom_state))
		return FALSE;

	R_constant* c_img_bloom = g_ppbloom_table.get("s_image");
	if (!c_img_bloom)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from pp_bloom reflection");
		return FALSE;
	}
	g_ppbloom_tex = xr_new<STextureList>();
	g_ppbloom_tex->push_back(std::make_pair(u32(c_img_bloom->samp.index), rt_scene->pTexture));
	//	R4's blender binds these unconditionally, but the compiled module only
	//	carries what its body actually samples - absent on this install's
	//	identity stub, present the moment a real body reads them. blur may have
	//	failed independently (this function's own header comment); an absent
	//	rt_blur_2/4/8 read is impossible here since m_ppchain_ok (Create's all-
	//	or-nothing target latch) already gates both stages on every target
	//	existing, blur's compiled state notwithstanding.
	if (R_constant* c = g_ppbloom_table.get("s_blur_2"))
		g_ppbloom_tex->push_back(std::make_pair(u32(c->samp.index), rt_blur_2->pTexture));
	if (R_constant* c = g_ppbloom_table.get("s_blur_4"))
		g_ppbloom_tex->push_back(std::make_pair(u32(c->samp.index), rt_blur_4->pTexture));
	if (R_constant* c = g_ppbloom_table.get("s_blur_8"))
		g_ppbloom_tex->push_back(std::make_pair(u32(c->samp.index), rt_blur_8->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: pp_bloom ready%s",
	    g_ppbloom_table.get("s_blur_2") ? "" : " (identity stub on this install)");
	return TRUE;
}

//	DoF's two elements, R4's blender_dof.cpp verbatim - E[0] "depth_of_field"
//	(s_position=r2_RT_P, s_image= r2_RT_generic0, s_blur_2=r2_RT_blur_2, writes
//	r2_RT_dof), E[1] "post_processing" (samplero_pepero=r2_RT_dof, writes back
//	into the scene image). Both corpus files are REAL in this deployed install
//	(verified against.../r3/depth_of_field.ps and.../r3/post_processing.ps, not
//	assumed from the contract "confirm before depending on it" caveat -
//	post_processing.ps exists here, so R4's two-element shape is used rather
//	than the single-stage fallback names for its absence). Independent of
//	ppblur_init/ppbloom_init above for the same reason they are independent of
//	each other; E[0]'s own draw additionally requires m_ppblur_ready (see this
//	function's header declaration).
BOOL CRenderTarget::ppdof_init()
{
	if (!pp_stage_init("stub_screen_space", "depth_of_field", "r5_depth_of_field", g_ppdof_table, g_ppdof_ps, g_ppdof_vs))
		return FALSE;

	//	Depth_of_field.ps samples exclusively through smp_nofilter (verified
	//	against the deployed .ps, same as pp_blur/pp_bloom).
	if (!r5_pp_fixed_function_state(g_ppdof_table, "smp_nofilter", g_ppdof_state))
		return FALSE;

	R_constant* c_img = g_ppdof_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from depth_of_field reflection");
		return FALSE;
	}
	xr_delete(g_ppdof_tex[0]);
	xr_delete(g_ppdof_tex[1]);
	g_ppdof_tex[0] = xr_new<STextureList>();
	g_ppdof_tex[1] = xr_new<STextureList>();
	//	E[0]'s source is pp_chain_src() - index 0 reads rt_scene, index 1 reads
	//	rt_pp_scratch. Two lists, never one mutated in place (the set_Textures
	//	pointer-equality trap, R_Backend_Runtime.cpp).
	g_ppdof_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
	g_ppdof_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));
	//	s_position and s_blur_2 do not vary with the chain index, so both
	//	lists carry the same fixed binding for each.
	if (R_constant* c = g_ppdof_table.get("s_position"))
	{
		g_ppdof_tex[0]->push_back(std::make_pair(u32(c->samp.index), rt_Position->pTexture));
		g_ppdof_tex[1]->push_back(std::make_pair(u32(c->samp.index), rt_Position->pTexture));
	}
	//	Blur may have failed independently (m_ppblur_ready, checked at the call
	//	site, not here) - an absent rt_blur_2 read is impossible regardless,
	//	since m_ppchain_ok already gates every target existing.
	if (R_constant* c = g_ppdof_table.get("s_blur_2"))
	{
		g_ppdof_tex[0]->push_back(std::make_pair(u32(c->samp.index), rt_blur_2->pTexture));
		g_ppdof_tex[1]->push_back(std::make_pair(u32(c->samp.index), rt_blur_2->pTexture));
	}

	if (!pp_stage_init("stub_screen_space", "post_processing", "r5_post_processing", g_ppdofcopy_table, g_ppdofcopy_ps, g_ppdofcopy_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_ppdofcopy_table, "smp_nofilter", g_ppdofcopy_state))
		return FALSE;

	R_constant* c_pepero = g_ppdofcopy_table.get("samplero_pepero");
	if (!c_pepero)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 'samplero_pepero' missing from post_processing reflection");
		return FALSE;
	}
	xr_delete(g_ppdofcopy_tex);
	g_ppdofcopy_tex = xr_new<STextureList>();
	//	Always rt_dof - E[1] never reads the chain, only E[0]'s own output.
	g_ppdofcopy_tex->push_back(std::make_pair(u32(c_pepero->samp.index), rt_dof->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: dof ready");
	return TRUE;
}

//	R4's blender_gasmask_dudv.cpp verbatim - s_image=r2_RT_generic0,
//	s_mask_droplets="shaders\gasmasks\ mask_droplets",
//	s_mask_nm_1..10="shaders\gasmasks\mask_nm_1..10". gasmask_dudv.ps selects
//	among the ten normal maps by mask_control.x (1..10, verified against the
//	deployed .ps body - NOT mask_control.y as the contract shorthand states; the
//	constant is passed through verbatim regardless, so the shader's own branch
//	is authoritative and R5 does not need to reproduce the selection logic CPU-
//	side) and gates its glass-reflection arm on mask_control.z == 1
//	(visor_reflection, SampleLevel through smp_rtlinear - reflected and
//	programmed whenever present, same as smp_nofilter's ten Sample() taps).
BOOL CRenderTarget::ppgasmask_dudv_init()
{
	if (!pp_stage_init("stub_screen_space", "gasmask_dudv", "r5_gasmask_dudv", g_ppgasmask_dudv_table, g_ppgasmask_dudv_ps, g_ppgasmask_dudv_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_ppgasmask_dudv_table, "smp_nofilter", g_ppgasmask_dudv_state))
		return FALSE;

	R_constant* c_img = g_ppgasmask_dudv_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from gasmask_dudv reflection");
		return FALSE;
	}
	xr_delete(g_ppgasmask_dudv_tex[0]);
	xr_delete(g_ppgasmask_dudv_tex[1]);
	g_ppgasmask_dudv_tex[0] = xr_new<STextureList>();
	g_ppgasmask_dudv_tex[1] = xr_new<STextureList>();
	g_ppgasmask_dudv_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
	g_ppgasmask_dudv_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	//	Ten normal maps, R4's exact registry paths. `CResourceManager::
	//	_CreateTexture` always allocates and registers a CTexture before
	//	Preload/Load run, so a `ref_texture` handle is truthy even for a name
	//	with no backing file - checking `!g_mask_nm[i]` after `.create()` can
	//	never detect a missing asset. Check the filesystem FIRST, the same
	//	shape r5_pp_corpus_compile uses for a missing corpus .ps: a name with no
	//	file under $game_textures$ never calls .create() and never gets a
	//	binding, so that reflected slot falls to R5's own 1x1 transparent-
	//	black stand-in (the same fallback rt_secondVP's absence leaves the
	//	scope lens reading) - degrades that texture, not the stage. Present
	//	files are loaded once (guarded) and never reloaded on a later Create().
	static LPCSTR nm_path[10] = {
		"shaders\\gasmasks\\mask_nm_1", "shaders\\gasmasks\\mask_nm_2",
		"shaders\\gasmasks\\mask_nm_3", "shaders\\gasmasks\\mask_nm_4",
		"shaders\\gasmasks\\mask_nm_5", "shaders\\gasmasks\\mask_nm_6",
		"shaders\\gasmasks\\mask_nm_7", "shaders\\gasmasks\\mask_nm_8",
		"shaders\\gasmasks\\mask_nm_9", "shaders\\gasmasks\\mask_nm_10"};
	u32 nm_missing = 0;
	for (u32 i = 0; i < 10; ++i)
	{
		string32 nm_name;
		xr_sprintf(nm_name, "s_mask_nm_%u", i + 1);
		R_constant* c = g_ppgasmask_dudv_table.get(nm_name);
		if (!c)
			continue;
		string_path fn;
		if (!FS.exist(fn, "$game_textures$", nm_path[i], ".dds"))
		{
			++nm_missing;
			continue;
		}
		if (!g_mask_nm[i])
			g_mask_nm[i].create(nm_path[i]);
		g_ppgasmask_dudv_tex[0]->push_back(std::make_pair(u32(c->samp.index), g_mask_nm[i]));
		g_ppgasmask_dudv_tex[1]->push_back(std::make_pair(u32(c->samp.index), g_mask_nm[i]));
	}
	if (nm_missing)
		VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask dudv - %u/10 normal maps not found under "
		    "$game_textures$\\shaders\\gasmasks, those slots read the stand-in",
		    nm_missing);

	{
		string_path fn;
		R_constant* c = g_ppgasmask_dudv_table.get("s_mask_droplets");
		if (c && FS.exist(fn, "$game_textures$", "shaders\\gasmasks\\mask_droplets", ".dds"))
		{
			if (!g_mask_droplets)
				g_mask_droplets.create("shaders\\gasmasks\\mask_droplets");
			g_ppgasmask_dudv_tex[0]->push_back(std::make_pair(u32(c->samp.index), g_mask_droplets));
			g_ppgasmask_dudv_tex[1]->push_back(std::make_pair(u32(c->samp.index), g_mask_droplets));
		}
		else if (c)
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask dudv - mask_droplets not found under "
			    "$game_textures$\\shaders\\gasmasks, that slot reads the stand-in");
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: gasmask dudv ready");
	return TRUE;
}

//	R4's blender_gasmask_drops.cpp verbatim - s_image=r2_RT_generic0,
//	s_noise="shaders\gasmasks\ mask_noise" (precomputed noise, per the
//	blender's own comment). gasmask_drops.ps (191 lines, REAL in the deployed
//	install) is entirely stateless: its droplet field is a pure function of
//	drops_control, mask_control and the engine's own `timers` global
//	(drops_control.z*(timers.x + rainAmount*2.0) drives every layer, no texture
//	or buffer carries frame-to-frame accumulation) - so "reset without stale
//	state" holds by construction: the instant the gate closes, the draw simply
//	stops, and there is no accumulator left behind to clear. `timers` has no R5
//	auto-binder (Blender_Recorder_StandartBinding.cpp's r_Constant registry is
//	a D3D-era mechanism VK_ConstantTable::Parse does not consult) - the draw
//	call site sets it explicitly, R4's cl_times::setup packing verbatim: (t,
//	t*10, t/10, sin(t)).
BOOL CRenderTarget::ppgasmask_drops_init()
{
	if (!pp_stage_init("stub_screen_space", "gasmask_drops", "r5_gasmask_drops", g_ppgasmask_drops_table, g_ppgasmask_drops_ps, g_ppgasmask_drops_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_ppgasmask_drops_table, "smp_nofilter", g_ppgasmask_drops_state))
		return FALSE;

	R_constant* c_img = g_ppgasmask_drops_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from gasmask_drops reflection");
		return FALSE;
	}
	xr_delete(g_ppgasmask_drops_tex[0]);
	xr_delete(g_ppgasmask_drops_tex[1]);
	g_ppgasmask_drops_tex[0] = xr_new<STextureList>();
	g_ppgasmask_drops_tex[1] = xr_new<STextureList>();
	g_ppgasmask_drops_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
	g_ppgasmask_drops_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	//	Same FS.exist-before-.create() discipline as the ten normal maps above (a
	//	CTexture handle is truthy even for a missing asset) - a missing noise
	//	texture degrades that slot to the stand-in and logs once rather than
	//	failing the stage.
	if (R_constant* c = g_ppgasmask_drops_table.get("s_noise"))
	{
		string_path fn;
		if (FS.exist(fn, "$game_textures$", "shaders\\gasmasks\\mask_noise", ".dds"))
		{
			if (!g_mask_noise)
				g_mask_noise.create("shaders\\gasmasks\\mask_noise");
			g_ppgasmask_drops_tex[0]->push_back(std::make_pair(u32(c->samp.index), g_mask_noise));
			g_ppgasmask_drops_tex[1]->push_back(std::make_pair(u32(c->samp.index), g_mask_noise));
		}
		else
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask drops - mask_noise not found under "
			    "$game_textures$\\shaders\\gasmasks, that slot reads the stand-in");
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: gasmask drops ready");
	return TRUE;
}

//	See this method's own header comment (r5_rendertarget.h) for the full R4
//	citation. Fails as a UNIT: any of the three gens missing/failing to compile
//	fails the whole stage, matching SMAA's own three-shader-group shape - there
//	is no sane single-gen degrade when r__nightvision could select any of the
//	three at draw time.
BOOL CRenderTarget::nightvision_init()
{
	static const LPCSTR gens[3] = {"nightvision_gen_1", "nightvision_gen_2", "nightvision_gen_3"};
	static const LPCSTR dbg[3] = {"r5_nightvision_gen_1", "r5_nightvision_gen_2", "r5_nightvision_gen_3"};
	for (u32 g = 0; g < 3; ++g)
	{
		if (!pp_stage_init("stub_screen_space", gens[g], dbg[g], g_nightvision_table[g],
		                   g_nightvision_ps[g], g_nightvision_vs[g]))
			return FALSE;
		if (!r5_pp_fixed_function_state(g_nightvision_table[g], "smp_nofilter", g_nightvision_state[g]))
			return FALSE;

		R_constant* c_img = g_nightvision_table[g].get("s_image");
		if (!c_img)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from %s reflection", gens[g]);
			return FALSE;
		}
		xr_delete(g_nightvision_tex[g][0]);
		xr_delete(g_nightvision_tex[g][1]);
		g_nightvision_tex[g][0] = xr_new<STextureList>();
		g_nightvision_tex[g][1] = xr_new<STextureList>();
		g_nightvision_tex[g][0]->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
		g_nightvision_tex[g][1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

		//	R4's remaining registration:
		//	s_position/s_bloom_new/s_blur_2/4/8/s_heat. Dead on the vanilla gen
		//	shaders (identity body only ever samples s_image - see this
		//	method's own header comment) - bound anyway, reflection-gated, so a
		//	GAMMA gen shader that DOES use them picks them up with no further
		//	R5 work, exactly R4's own registration set.
		auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
		{
			if (const R_constant* c = table.get(name))
				list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
		};
		for (u32 c = 0; c < 2; ++c)
		{
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_position", rt_Position);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_bloom_new", rt_pp_bloom);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_blur_2", rt_blur_2);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_blur_4", rt_blur_4);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_blur_8", rt_blur_8);
			bind_if(g_nightvision_tex[g][c], g_nightvision_table[g], "s_heat", rt_Heat);
		}
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: nightvision ready (3 generations)");
	return TRUE;
}

//	See this method's own header comment (r5_rendertarget.h) for the full R4
//	citation, including why a clean fail- to-compile here on this install IS
//	"the same inert result as R4" rather than a gap.
BOOL CRenderTarget::heatvision_init()
{
	if (!pp_stage_init("stub_screen_space", "heatvision", "r5_heatvision", g_heatvision_table, g_heatvision_ps, g_heatvision_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_heatvision_table, "smp_nofilter", g_heatvision_state))
		return FALSE;

	R_constant* c_img = g_heatvision_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from heatvision reflection");
		return FALSE;
	}
	xr_delete(g_heatvision_tex[0]);
	xr_delete(g_heatvision_tex[1]);
	g_heatvision_tex[0] = xr_new<STextureList>();
	g_heatvision_tex[1] = xr_new<STextureList>();
	g_heatvision_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
	g_heatvision_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	//	R4's remaining registration, reflection-gated same as nightvision's own
	//	bind_if above.
	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};
	for (u32 c = 0; c < 2; ++c)
	{
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_position", rt_Position);
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_bloom_new", rt_pp_bloom);
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_blur_2", rt_blur_2);
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_blur_4", rt_blur_4);
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_blur_8", rt_blur_8);
		bind_if(g_heatvision_tex[c], g_heatvision_table, "s_heat", rt_Heat);
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: heatvision ready");
	return TRUE;
}

//	See this method's own header comment (r5_rendertarget.h) for the full R4
//	citation and the same corpus-absence reasoning as heat vision above.
BOOL CRenderTarget::fakescope_init()
{
	if (!pp_stage_init("stub_screen_space", "fakescope", "r5_fakescope", g_fakescope_table, g_fakescope_ps, g_fakescope_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_fakescope_table, "smp_nofilter", g_fakescope_state))
		return FALSE;

	R_constant* c_img = g_fakescope_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: 's_image' missing from fakescope reflection");
		return FALSE;
	}
	xr_delete(g_fakescope_tex[0]);
	xr_delete(g_fakescope_tex[1]);
	g_fakescope_tex[0] = xr_new<STextureList>();
	g_fakescope_tex[1] = xr_new<STextureList>();
	g_fakescope_tex[0]->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
	g_fakescope_tex[1]->push_back(std::make_pair(u32(c_img->samp.index), rt_pp_scratch->pTexture));

	//	R4's remaining registration: s_scope bound to r2_RT_scopert BY REGISTRY
	//	NAME, the same $user$ alias R4 itself resolves - not a hardcoded
	//	handle. BLOCK finding 2 supersedes the earlier disposition's "outcome
	//	A": that doc only argued against ALLOCATING a dedicated rt_fakescope
	//	target (still correctly not done below), not against binding the slot -
	//	the compiled fakescope.ps declares s_scope, so leaving it out of
	//	reflection is the actual identity-pass bug.
	if (!g_fakescope_scope)
		g_fakescope_scope.create(r2_RT_scopert);
	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};
	//	Same reflection-gated shape as bind_if, for a plain ref_texture
	//	instead of a chain-indexed ref_rt, the same reflection-gated shape the
	//	diagnostic pass's own bind uses.
	auto bind_tex_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_texture& tex)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), tex));
	};
	for (u32 c = 0; c < 2; ++c)
	{
		bind_if(g_fakescope_tex[c], g_fakescope_table, "s_position", rt_Position);
		bind_if(g_fakescope_tex[c], g_fakescope_table, "s_bloom_new", rt_pp_bloom);
		bind_if(g_fakescope_tex[c], g_fakescope_table, "s_blur_2", rt_blur_2);
		bind_if(g_fakescope_tex[c], g_fakescope_table, "s_blur_4", rt_blur_4);
		bind_if(g_fakescope_tex[c], g_fakescope_table, "s_blur_8", rt_blur_8);
		bind_tex_if(g_fakescope_tex[c], g_fakescope_table, "s_scope", g_fakescope_scope);
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp_chain: fakescope ready");
	return TRUE;
}

//	The menu compositor's corpus stage. R4's s_menu blender
//	(r4_rendertarget.cpp:.create("distort")), distort.ps/.s verified against
//	the deployed r3 corpus - a 6-line PS, `Texture2D s_distort;` declared
//	locally, `s_base` reflecting in from common_samplers.h (common.h's own
//	include, distort.ps), both sampled through smp_rtlinear explicitly (not the
//	smp_base its declaration comments, distort.ps samples it with its own named
//	sampler), offset = (distort.xy-.5h)*def_distort - def_distort is a compile-
//	time #define (common_defines.h), no CPU-side constant to wire. v2p carries
//	only TEXCOORD0 (no SV_Position input - the PS never reads position), which
//	is what pp_stage_init's g_comp_vs pairing already requires: an unread VS
//	output is never a link failure, only an unread one would be.
BOOL CRenderTarget::menu_distort_init()
{
	if (!pp_stage_init("stub_notransform_t", "distort", "r5_menu_distort", g_menu_distort_table, g_menu_distort_ps, g_menu_distort_vs))
		return FALSE;

	if (!r5_pp_fixed_function_state(g_menu_distort_table, "smp_rtlinear", g_menu_distort_state))
		return FALSE;

	R_constant* c_base = g_menu_distort_table.get("s_base");
	R_constant* c_dst = g_menu_distort_table.get("s_distort");
	if (!c_base || !c_dst)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK menu: 's_base'/'s_distort' missing from distort reflection");
		return FALSE;
	}
	xr_delete(g_menu_distort_tex);
	g_menu_distort_tex = xr_new<STextureList>();
	//	Fixed pair, not chain-indexed - see the static declarations' own
	//	comment for why this is not the set_Textures pointer-equality trap.
	g_menu_distort_tex->push_back(std::make_pair(u32(c_base->samp.index), rt_menu_color->pTexture));
	g_menu_distort_tex->push_back(std::make_pair(u32(c_dst->samp.index), rt_menu_mask->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK menu: distort compositor ready");
	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	R4's screen-space ambient occlusion arm. The AO option is the gate this
//	port shares with R4's own probe.
//
//	Two shaders only: the build pass, and one blur pass reused four times with
//	different source and setup pairs. The two blur source lists are the
//	two-list alternation every other ping-pong stage here uses, so the texture
//	bind's pointer-equality skip never swallows a real source change.
//
//	R4's reduced-viewport build IS reproduced: the scale factor shrinks both
//	the rasterized viewport and the quad's coordinate range, and the mounted
//	vertex body multiplies the range back out. Both halves are required -
//	shrinking one alone changes what the shader reads. R4 resets the range
//	before the first blur and this does too.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxao_build_ps = VK_NULL_HANDLE;
static SVS* g_ssfxao_build_vs = nullptr;
static VkShaderModule g_ssfxao_blur_ps = VK_NULL_HANDLE;
static SVS* g_ssfxao_blur_vs = nullptr;
static vkState* g_ssfxao_build_state = nullptr;
static vkState* g_ssfxao_blur_state = nullptr;
static R_constant_table g_ssfxao_build_table;
static R_constant_table g_ssfxao_blur_table;
static STextureList* g_ssfxao_build_tex = nullptr;
static STextureList* g_ssfxao_blur_tex_from_temp = nullptr;
static STextureList* g_ssfxao_blur_tex_from_temp3 = nullptr;

//	Shared trivial copy stage - backs rt_ssfx_ao's history save (inside
//	phase_ssfx_ao) and rt_ssfx_prevPos's once-per-frame refresh
//	(ssfx_prevpos_update, called from the r5.cpp call site). R4's two
//	CopyResource calls (r4_rendertarget_phase_ssao.cpp and
//	r4_rendertarget_phase_combine.cpp) are a same-layout GPU resource copy DX11
//	exposes directly; this file's render-graph has no equivalent entry point
//	outside the transfer-blit machinery r5_transfer_blit owns
//	(swapchain/rtPDA/rtSVP captures, a different, heavier, barrier-explicit
//	shape) - a one-line passthrough draw reads the source through the SAME
//	texture-sample path every other pass in this file already uses and reaches
//	the identical end state (the destination holds the source's pixels) with
//	zero new Vulkan surface.
static VkShaderModule g_ssfx_copy_ps = VK_NULL_HANDLE;
static vkState* g_ssfx_copy_state = nullptr;
static R_constant_table g_ssfx_copy_table;
static STextureList* g_ssfx_copy_tex_from_temp = nullptr;
static STextureList* g_ssfx_copy_tex_from_position = nullptr;
//	IL's own history-save source (rt_ssfx_temp2, not AO's rt_ssfx_temp) -
//	added by phase_ssfx_il's landing, same shared copy stage.
static STextureList* g_ssfx_copy_tex_from_temp2 = nullptr;
//	SSR's own history-save source (rt_ssfx, not AO's rt_ssfx_temp or IL's
//	rt_ssfx_temp2) - added by phase_ssfx_ssr's landing, same shared copy
//	stage.
static STextureList* g_ssfx_copy_tex_from_ssfx = nullptr;
//	R4's rt_Generic_temp<-rt_Generic_0 copy - the composited scene, source for
//	phase_ssfx_ssr's own "s_rimage" read via ssfx_generic_temp_update().
static STextureList* g_ssfx_copy_tex_from_scene = nullptr;
//	Fog scattering's own dest_rt ping-pong copy-back source
//	(rt_ssfx_generic_temp) - see that target's own header comment.
static STextureList* g_ssfx_copy_tex_from_generic_temp = nullptr;
//	Local-light SSFX SSS ext arm's own history-save source (rt_ssfx_sss_tmp,
//	the ext producer's shared build scratch) - added by phase_ssfx_sss_ext's
//	landing, same shared copy stage. Used twice per frame (slot 0 ->
//	rt_ssfx_sss_ext, slot 1 -> rt_ssfx_sss_ext2) with only the destination
//	target differing between the two draws.
static STextureList* g_ssfx_copy_tex_from_ssfx_sss_tmp = nullptr;
static LPCSTR g_SsfxCopyPS =
	"Texture2D s_image;\n"
	"sampler smp_nofilter;\n"
	"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
	"float4 main(VSOut i) : SV_Target\n"
	"{\n"
	"    return s_image.Sample(smp_nofilter, i.uv);\n"
	"}\n";

//	R4's $user$jitter_0 (r4_rendertarget.cpp generate_jitter), regenerated
//	under R5's own name rather than reused from phase_ssao's g_ssao_jitter:
//	that texture only exists once ssao_init has actually run (ps_r_ssao
//	could be 0 while o.ssfx_ao is still live - the two probes are
//	independent), and it is `static` to the SSAO section above, not
//	exposed for cross-section reuse. Same generation recipe as this
//	file's own ssao_init (verified working), own texture/registry name.
static ref_texture g_ssfx_jitter;

static void r5_ssfxao_shutdown()
{
	r5_destroy_module(g_ssfxao_build_ps);
	g_ssfxao_build_vs = nullptr;
	r5_destroy_module(g_ssfxao_blur_ps);
	g_ssfxao_blur_vs = nullptr;
	g_ssfxao_build_table.clear();
	g_ssfxao_blur_table.clear();
	xr_delete(g_ssfxao_build_tex);
	xr_delete(g_ssfxao_blur_tex_from_temp);
	xr_delete(g_ssfxao_blur_tex_from_temp3);
	r5_release_state(g_ssfxao_build_state);
	r5_release_state(g_ssfxao_blur_state);

	r5_destroy_module(g_ssfx_copy_ps);
	g_ssfx_copy_table.clear();
	xr_delete(g_ssfx_copy_tex_from_temp);
	xr_delete(g_ssfx_copy_tex_from_position);
	xr_delete(g_ssfx_copy_tex_from_temp2);
	xr_delete(g_ssfx_copy_tex_from_ssfx);
	xr_delete(g_ssfx_copy_tex_from_scene);
	xr_delete(g_ssfx_copy_tex_from_generic_temp);
	xr_delete(g_ssfx_copy_tex_from_ssfx_sss_tmp);
	r5_release_state(g_ssfx_copy_state);
	g_ssfx_jitter = 0;
}

//	Fixed-function tail + sampler bank shared by every SSFX AO/IL corpus draw:
//	common bank (r5_pp_prog_samplers: smp_nofilter/
//	smp_rtlinear/smp_linear/smp_base) plus smp_jitter (POINT/WRAP), R4's
//	r_dx10Sampler("smp_jitter") entry on ssfx_ao.ps/ssfx_ao_blur.ps -
//	phase_ssao's own prog_sampler lambda (this file's ssao_init) uses the
//	identical POINT/WRAP pair for the same tiling-noise reason.
static BOOL r5_ssfx_ao_il_state(R_constant_table& table, LPCSTR required, vkState*& out)
{
	SimulatorStates code;
	code.set_RS(D3DRS_ZENABLE, FALSE);
	code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
	code.set_RS(D3DRS_STENCILENABLE, FALSE);
	code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
	code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	if (!r5_pp_prog_samplers(table, code, required))
		return FALSE;
	if (const R_constant* J = table.get("smp_jitter"))
		r5_set_sampler(code, u32(J->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
	out = vkState::Create(code);
	return TRUE;
}

static BOOL r5_ssfx_jitter_ensure()
{
	if (g_ssfx_jitter)
		return TRUE;
	const u32 size = 64;
	struct Pair { int x, y; };
	auto generate_jitter = [](u32* dest, u32 elem_count)
	{
		const int cmax = 8;
		svector<Pair, cmax> samples;
		int guarded = 0;
		while (samples.size() < elem_count * 2)
		{
			Pair test;
			test.x = ::Random.randI(0, 256);
			test.y = ::Random.randI(0, 256);
			BOOL valid = TRUE;
			for (u32 t = 0; t < samples.size(); t++)
			{
				int dist = _abs(test.x - samples[t].x) + _abs(test.y - samples[t].y);
				if (dist < 32)
				{
					valid = FALSE;
					break;
				}
			}
			if (valid)
			{
				samples.push_back(test);
				guarded = 0;
			}
			else if (++guarded >= 1024)
			{
				samples.push_back(test);
				guarded = 0;
			}
		}
		for (u32 it = 0; it < elem_count; ++it, ++dest)
			*dest = color_rgba(samples[2 * it].x, samples[2 * it].y,
			                  samples[2 * it + 1].y, samples[2 * it + 1].x);
	};
	xr_vector<u32> data;
	data.resize(size * size);
	for (u32 base = 0; base < size * size; base += 4)
	{
		const u32 count = (size * size - base < 4) ? (size * size - base) : 4;
		generate_jitter(&data[base], count);
	}
	const void* mips[1] = { &data[0] };
	VkImage img = TexturesVK.Create2D("$user$ssfx_jitter_0", size, size,
	                                  VK_FORMAT_R8G8B8A8_UNORM, 1, mips);
	if (VK_NULL_HANDLE == img)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_ao: jitter texture creation failed");
		return FALSE;
	}
	g_ssfx_jitter.create("$user$ssfx_jitter_0");
	g_ssfx_jitter->surface_set((ID3DBaseTexture*)img);
	TexturesVK.Release(img);
	return TRUE;
}

BOOL CRenderTarget::ssfx_copy_init()
{
	if (!r5_fullscreen_vs())
		return FALSE;
	VK_StageReflection ps_stage;
	g_ssfx_copy_ps = r5_comp_compile(g_SsfxCopyPS, "ps_5_0", RC_dest_pixel, ps_stage,
	                                 g_ssfx_copy_table, "r5_ssfx_copy");
	if (VK_NULL_HANDLE == g_ssfx_copy_ps)
		return FALSE;

	if (!r5_pp_fixed_function_state(g_ssfx_copy_table, "smp_nofilter", g_ssfx_copy_state))
		return FALSE;

	R_constant* c_img = g_ssfx_copy_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx: 's_image' missing from ssfx copy reflection");
		return FALSE;
	}
	xr_delete(g_ssfx_copy_tex_from_temp);
	xr_delete(g_ssfx_copy_tex_from_position);
	xr_delete(g_ssfx_copy_tex_from_temp2);
	xr_delete(g_ssfx_copy_tex_from_ssfx);
	xr_delete(g_ssfx_copy_tex_from_scene);
	xr_delete(g_ssfx_copy_tex_from_generic_temp);
	xr_delete(g_ssfx_copy_tex_from_ssfx_sss_tmp);
	g_ssfx_copy_tex_from_temp = xr_new<STextureList>();
	g_ssfx_copy_tex_from_temp->push_back(std::make_pair(u32(c_img->samp.index), rt_ssfx_temp->pTexture));
	g_ssfx_copy_tex_from_position = xr_new<STextureList>();
	g_ssfx_copy_tex_from_position->push_back(std::make_pair(u32(c_img->samp.index), rt_Position->pTexture));
	if (rt_ssfx_temp2)
	{
		g_ssfx_copy_tex_from_temp2 = xr_new<STextureList>();
		g_ssfx_copy_tex_from_temp2->push_back(std::make_pair(u32(c_img->samp.index), rt_ssfx_temp2->pTexture));
	}
	if (rt_ssfx)
	{
		g_ssfx_copy_tex_from_ssfx = xr_new<STextureList>();
		g_ssfx_copy_tex_from_ssfx->push_back(std::make_pair(u32(c_img->samp.index), rt_ssfx->pTexture));
	}
	if (rt_scene)
	{
		g_ssfx_copy_tex_from_scene = xr_new<STextureList>();
		g_ssfx_copy_tex_from_scene->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
	}
	if (rt_ssfx_generic_temp)
	{
		g_ssfx_copy_tex_from_generic_temp = xr_new<STextureList>();
		g_ssfx_copy_tex_from_generic_temp->push_back(std::make_pair(u32(c_img->samp.index),
		                                                            rt_ssfx_generic_temp->pTexture));
	}
	if (rt_ssfx_sss_tmp)
	{
		g_ssfx_copy_tex_from_ssfx_sss_tmp = xr_new<STextureList>();
		g_ssfx_copy_tex_from_ssfx_sss_tmp->push_back(std::make_pair(u32(c_img->samp.index),
		                                                            rt_ssfx_sss_tmp->pTexture));
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx: copy stage ready");
	return TRUE;
}

//	The two halves of R4's CopyResource, for sections that precede the shared
//	copy stage in this translation unit. A caller owns the destination target
//	and the render scope; this owns the pass, the reflection and the draw.
static STextureList* r5_ssfx_copy_list(const ref_texture& src)
{
	const R_constant* C = g_ssfx_copy_table.get("s_image");
	if (!C || !src)
		return nullptr;
	STextureList* list = xr_new<STextureList>();
	list->push_back(std::make_pair(u32(C->samp.index), src));
	return list;
}

static void r5_ssfx_copy_blit(STextureList* src)
{
	//	This stage is the engine's own copy: it owns its vertex binding rather
	//	than inheriting whatever the caller last bound, so a mounted pass ahead
	//	of it cannot leave its own vertex body in force over this draw.
	RCache.set_VS(g_comp_vs);
	r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table, src);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
}

//	Direct vkCmdCopyImage form of the same 1:1 copy, for the two per-frame
//	history refreshes whose source and destination are plain same-format,
//	same-extent single-sample colour targets (rt_Position -> rt_ssfx_prevPos,
//	rt_scene -> rt_ssfx_generic_temp). g_SsfxCopyPS is a raw point sample at
//	1:1 uv, so the transfer produces the identical pixels without a render
//	scope, a pipeline or a descriptor update. Returns FALSE with nothing
//	recorded when VK_RenderTargets::CopyColor declines (unknown view,
//	format/extent mismatch, MSAA, depth, volume), and the caller then runs
//	the draw path above. The raw End + invalidate_RT pair is mandatory:
//	the End bypasses RCache, so without the dirty flag the next set_RT_apply
//	early-outs on its unchanged staged bindings, never reopens a scope, and
//	every following draw is silently dropped as draws_no_scope (see
//	scope3dss_tempzb_update's own note). CopyColor leaves both targets in
//	SHADER_READ_ONLY_OPTIMAL with their records updated, which is the layout
//	the draw path's next scope switch would have returned them to.
static BOOL r5_ssfx_copy_direct(const ref_rt& src, const ref_rt& dst)
{
	if (!src || !dst || !src->pRT || !dst->pRT || !FrameLoopVK.m_frame_valid)
		return FALSE;
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
		return FALSE;
	RenderScopeVK.End(cmd);
	RCache.invalidate_RT();
	return RenderTargetsVK.CopyColor(cmd, (VkImageView)src->pRT, (VkImageView)dst->pRT);
}

//	R4's ssfx_PrevPos_Requiered copy - called once per frame from the r5.cpp
//	call site, after every SSFX consumer that reads last frame's
//	rt_ssfx_prevPos this frame has had its turn.
void CRenderTarget::ssfx_prevpos_update()
{
	if (!rt_ssfx_prevPos)
		return;
	if (r5_ssfx_copy_direct(rt_Position, rt_ssfx_prevPos))
		return;
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
		{
			m_ssfx_copy_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx: copy stage setup failed, rt_ssfx_prevPos will not refresh");
		}
	}
	if (!m_ssfx_copy_ready)
		return;
	r5_set_single_RT(rt_ssfx_prevPos->pRT, nullptr);
	r5_open_overwrite(rt_ssfx_prevPos, "ssfx prevpos update");
	RCache.set_VS(g_comp_vs);
	r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
	            g_ssfx_copy_tex_from_position);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
}

// Generic post-chain trace retained for open SSR/TAA/resource-order parity:
// four passes can write rt_ssfx_generic_temp. By TAA sharpen, the writer
// must be taa_resolve in the current frame; the throttled traces below tie
// that writer to the physical pp-chain source consumed by final combine.
static LPCSTR g_generic_temp_last_writer = "none";
static u32 g_generic_temp_last_writer_frame = 0xFFFFFFFFu;

//	R4's CopyResource(rt_Generic_temp<-rt_Generic_0) - called from the r5.cpp
//	call site right after phase_composite (unconditionally, before
//	phase_ssfx_ssr reads the result as "s_rimage"), and again after the
//	water+rain draws when o.ssfx_glass, as R4 does.
void CRenderTarget::ssfx_generic_temp_update()
{
	if (!rt_ssfx_generic_temp)
		return;
	if (!r5_ssfx_copy_direct(rt_scene, rt_ssfx_generic_temp))
	{
		if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
		{
			m_ssfx_copy_ready = ssfx_copy_init();
			if (!m_ssfx_copy_ready)
			{
				m_ssfx_copy_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx: copy stage setup failed, rt_ssfx_generic_temp will not refresh");
			}
		}
		if (!m_ssfx_copy_ready || !g_ssfx_copy_tex_from_scene)
			return;
		r5_set_single_RT(rt_ssfx_generic_temp->pRT, nullptr);
		r5_open_overwrite(rt_ssfx_generic_temp, "ssfx generic_temp update");
		RCache.set_VS(g_comp_vs);
		r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
		            g_ssfx_copy_tex_from_scene);
		RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
	}
	//	VK chain trace instrument (post-chain smear investigation): stamp
	//	rt_ssfx_generic_temp's last writer - see the
	//	g_generic_temp_last_writer* declaration (this file, just above
	//	ssfx_generic_temp_update()) for the full citation of all four writers and
	//	what this discriminates.
	g_generic_temp_last_writer = "generic_temp_update";
	g_generic_temp_last_writer_frame = Device.dwFrame;
}

//////////////////////////////////////////////////////////////////////////
//	3DSS (3D Shader Scopes) reticle phase - R4's phase_3DSSReticle, called from
//	the r5.cpp call site between phase_ssfx_motion_blur and phase_pp_chain,
//	R4's own slot. R4's body, ported step for step. CopyResource(rt_Generic_2,
//	rt_Position) - Position into the "$user$generic2" alias. 2.
//	CopyResource(rt_Generic_temp, rt_Generic_0) - the composited scene into
//	"$user$generic_temp". 3. u_setrt(rt_Generic_0, rt_Position, 0, HW.pBaseZB)
//	- Generic0 + Position + base depth. 4. CullMode CCW, Stencil off,
//	ColorWriteEnable (all four channels). 5. render_Reticle() - the strict-sorted
//	drain. R5's rt_vol_spot IS R4's "$user$generic2" (r2_RT_generic2,
//	r5_rendertarget.cpp / r2_types.h) - the SAME registry alias, not a
//	coincidence: R4 reuses Generic2 serially too (its own volumetric
//	accumulator, phase_vol_accumulator, writes it earlier in the frame; this
//	reticle phase overwrites it from Position). R5's per-light volumetric spot
//	accumulation (phase_accumulate's spot branch) is this frame's FIRST writer
//	of rt_vol_spot, and phase_volumetric_spot's combine draw (long before this
//	phase's slot - R5P_vol_spot precedes R5P_3dss_reticle in eR5Phase's
//	declared order) is its LAST reader this frame, so step 1 below cannot
//	clobber a still-pending volumetric read. rt_scene is R5's rt_Generic_0
//	(SceneComposited()'s own family, this file's header comment); rt_Depth is
//	R5's base ZB (phase_forward_begin's own established alias, this file).
void CRenderTarget::phase_3DSSReticle()
{
	if (!Valid() || !rt_vol_spot || !rt_Position || !rt_scene || !rt_Depth)
		return;
	//	Steps 1-4 only prepare step 5's reticle drain. R4 does that setup
	//	unconditionally, but its empty render_Reticle() has no observable
	//	output. Here the same empty case would still issue fullscreen copies
	//	and stage RT/state for no consumer. The queue is populated by
	//	g_hud->Render_Last() before r5.cpp calls this phase; therefore an empty
	//	queue proves this frame has no reticle to draw. Skip only that no-op
	//	case; a queued reticle retains the exact five steps and order.
	if (RImplementation.m_scope_reticle.empty())
		return;

	//	Step 1: Position -> rt_vol_spot ("$user$generic2"). Same shared
	//	fullscreen-copy infrastructure ssfx_prevpos_update() already established
	//	(g_ssfx_copy_state/g_ssfx_copy_ps/g_ssfx_copy_table,
	//	g_ssfx_copy_tex_from_position - that function's own Position source
	//	list) - only the destination target differs.
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_position)
	{
		if (!r5_ssfx_copy_direct(rt_Position, rt_vol_spot))
		{
			r5_set_single_RT(rt_vol_spot->pRT, nullptr);
			r5_open_overwrite(rt_vol_spot, "3dss generic2 update");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
			            g_ssfx_copy_tex_from_position);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
	}
	else if (RenderDebug::Enabled())
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly,
		    "VK 3dss: Position->generic2 copy unavailable, reticle will sample stale position data");
	}

	//	Step 2: the composited scene -> rt_ssfx_generic_temp
	//	("$user$generic_temp"). Reuses ssfx_generic_temp_update() verbatim - a
	//	SECOND, LATER refresh than its own post-composite call site: fog
	//	scattering and motion blur have both written into rt_scene since then,
	//	and R4's own reticle phase re-copies for the identical reason
	//	(rt_Generic_0 has moved on since the composite-time copy too).
	ssfx_generic_temp_update();

	//	Step 3: Generic0 + Position + base depth.
	r5_set_dual_RT(rt_scene->pRT, rt_Position->pRT, rt_Depth->pZRT);

	//	Step 4: R4's exact override state.
	RCache.set_CullMode(CULL_CCW);
	RCache.set_Stencil(FALSE);
	RCache.set_ColorWriteEnable();

	//	Step 5: strict back-to-front drain under HUD projection.
	RImplementation.render_ScopeSorted();
}

BOOL CRenderTarget::ssfxao_init()
{
	if (!rt_ssfx_temp || !rt_ssfx_temp3 || !rt_ssfx_ao)
		return FALSE;
	if (!r5_ssfx_jitter_ensure())
		return FALSE;

	//	Build - r3\ssfx_ao.ps (CBlender_ssfx_ao E[0], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_ao", "r5_ssfx_ao", g_ssfxao_build_table, g_ssfxao_build_ps, g_ssfxao_build_vs))
		return FALSE;
	if (!r5_ssfx_ao_il_state(g_ssfxao_build_table, "smp_nofilter", g_ssfxao_build_state))
		return FALSE;

	//	Blur - r3\ssfx_ao_blur.ps, ONE shader, reused four times (E[1]/E[2]
	//	both compile "ssfx_ao_blur" - blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_ao_blur", "r5_ssfx_ao_blur", g_ssfxao_blur_table, g_ssfxao_blur_ps, g_ssfxao_blur_vs))
		return FALSE;
	if (!r5_ssfx_ao_il_state(g_ssfxao_blur_table, "smp_nofilter", g_ssfxao_blur_state))
		return FALSE;

	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};

	R_constant* c_pos = g_ssfxao_build_table.get("s_position");
	if (!c_pos)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_ao: 's_position' missing from ssfx_ao reflection");
		return FALSE;
	}
	xr_delete(g_ssfxao_build_tex);
	g_ssfxao_build_tex = xr_new<STextureList>();
	g_ssfxao_build_tex->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxao_build_tex, g_ssfxao_build_table, "s_motion_vectors", rt_MotionVectors);
	bind_if(g_ssfxao_build_tex, g_ssfxao_build_table, "ssfx_ao", rt_ssfx_ao);
	bind_if(g_ssfxao_build_tex, g_ssfxao_build_table, "s_prev_pos", rt_ssfx_prevPos);
	if (const R_constant* J = g_ssfxao_build_table.get("jitter0"))
		g_ssfxao_build_tex->push_back(std::make_pair(u32(J->samp.index), g_ssfx_jitter));

	R_constant* c_pos_b = g_ssfxao_blur_table.get("s_position");
	R_constant* c_img_b = g_ssfxao_blur_table.get("ao_image");
	if (!c_pos_b || !c_img_b)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_ao: 's_position'/'ao_image' missing from ssfx_ao_blur reflection");
		return FALSE;
	}
	xr_delete(g_ssfxao_blur_tex_from_temp);
	xr_delete(g_ssfxao_blur_tex_from_temp3);
	g_ssfxao_blur_tex_from_temp = xr_new<STextureList>();
	g_ssfxao_blur_tex_from_temp->push_back(std::make_pair(u32(c_img_b->samp.index), rt_ssfx_temp->pTexture));
	g_ssfxao_blur_tex_from_temp->push_back(std::make_pair(u32(c_pos_b->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxao_blur_tex_from_temp, g_ssfxao_blur_table, "s_motion_vectors", rt_MotionVectors);
	g_ssfxao_blur_tex_from_temp3 = xr_new<STextureList>();
	g_ssfxao_blur_tex_from_temp3->push_back(std::make_pair(u32(c_img_b->samp.index), rt_ssfx_temp3->pTexture));
	g_ssfxao_blur_tex_from_temp3->push_back(std::make_pair(u32(c_pos_b->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxao_blur_tex_from_temp3, g_ssfxao_blur_table, "s_motion_vectors", rt_MotionVectors);

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_ao: ready");
	return TRUE;
}

//	Clear-only scope(s) over the AO/IL result targets no arm wrote this frame.
//	ClearNextOpen's four-float form carries R4's alpha of 1 (the one-float form
//	would clear alpha to 0); set_RT_apply opens the scope immediately, so the
//	latch is consumed here and cannot leak onto the next phase's open. The
//	render scope owns every layout transition, so no explicit barrier is needed.
void CRenderTarget::ssfx_aoil_seed_black(BOOL temp, BOOL temp2)
{
	if (!Valid() || !rt_ssfx_temp || !rt_ssfx_temp2)
		return;
	if (temp && temp2)
	{
		r5_set_dual_RT(rt_ssfx_temp->pRT, rt_ssfx_temp2->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx aoil seed", 0.f, 0.f, 0.f, 1.f);
		RCache.set_RT_apply();
	}
	else if (temp || temp2)
	{
		r5_set_single_RT((temp ? rt_ssfx_temp : rt_ssfx_temp2)->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx aoil seed", 0.f, 0.f, 0.f, 1.f);
		RCache.set_RT_apply();
	}
}

//	R4's phase_ssfx_ao, called from the r5.cpp call site under R4's exact gate
//	(r4_rendertarget_phase_combine.cpp: `if (o.ssfx_ao && ps_ssfx_ao.y > 0)`).
//	Returns TRUE iff it drew, so the caller knows to refresh rt_ssfx_prevPos
//	this frame.
BOOL CRenderTarget::phase_ssfx_ao()
{
	if (!m_ssfxao_ready && !m_ssfxao_failed)
	{
		m_ssfxao_ready = ssfxao_init();
		if (!m_ssfxao_ready)
		{
			m_ssfxao_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_ao: setup failed, SSFX AO disabled");
		}
	}
	if (!m_ssfxao_ready)
		return FALSE;

	RCache.set_VS(g_ssfxao_build_vs);

	//	R4's reduced-viewport build: the scale factor clamps to [1,8] and shrinks
	//	BOTH the rasterized viewport and the quad's coordinate range, so the pass
	//	writes only that fraction of the target while the mounted body still
	//	samples the full source - it multiplies the pre-divided coordinates back
	//	out by ao_setup.x. Viewport and coordinates must move together: shrinking
	//	one alone changes what the shader reads.
	const float ScaleFactor = std::min(std::max(ps_ssfx_ao.x, 1.0f), 8.0f);
	const float scale_X = float(Device.dwWidth) / ScaleFactor;
	const float scale_Y = float(Device.dwHeight) / ScaleFactor;
	r5_set_single_RT(rt_ssfx_temp->pRT, nullptr);
	//	Overwrites the whole target only at ScaleFactor == 1: above that the
	//	reduced viewport rasterizes a corner and the rest must stay cleared.
	r5_open_overwrite(rt_ssfx_temp, "ssfx_ao build", ScaleFactor == 1.0f, scale_X, scale_Y);
	r5_set_pass(g_ssfxao_build_state, g_ssfxao_build_ps, "r5_ssfx_ao", &g_ssfxao_build_table,
	            g_ssfxao_build_tex);
	RCache.set_ViewportSizeOverride(scale_X, scale_Y);
	RCache.set_c("ao_setup", ps_ssfx_ao.x, ps_ssfx_ao.y, ps_ssfx_ao.z, ps_ssfx_ao.w);
	// R4's standard constant binder supplies this to the corpus shader; R5's
	// direct SPIR-V compile path has no binder, so upload it explicitly.
	if (g_ssfxao_build_table.get("ssfx_ao_setup2"))
		RCache.set_c("ssfx_ao_setup2", ps_ssfx_ao_setup1.x, ps_ssfx_ao_setup1.y,
		             ps_ssfx_ao_setup1.z, ps_ssfx_ao_setup1.w);
	RCache.set_c("m_current", Device.mProject);
	{
		//	R4's Matrix_previous.mul(m_saved_viewproj, Device.mInvView)
		//	(r4_rendertarget_phase_ssao.cpp reads Matrix_previous/
		//	Matrix_current, captured once per frame at r4_R_render.cpp) -
		//	RImplementation.m_prev_full is the CaptureFrameHistory equivalent
		//	(/2, r5.h/ r5_rendertarget.cpp), the SAME recipe mblur port
		//	(g_FinalPS consumer, phase_combine_final) already uses.
		Fmatrix m_previous_ao;
		m_previous_ao.mul(RImplementation.m_prev_full, Device.mInvView);
		RCache.set_c("m_previous", m_previous_ao);
	}
	//	R4's build quad: full device positions with the coordinate range
	//	PRE-DIVIDED by the scale factor, which the mounted body multiplies back
	//	out. The shrunk viewport rasterizes only the reduced sub-rect.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f),
	                    Fvector2().set(1.f / ScaleFactor, 1.f / ScaleFactor), color_rgba(0, 0, 0, 255));
	//	R4's own reset back to full viewport before the blur passes.
	RCache.reset_ViewportSizeOverride();

	//	Save this frame's raw (pre-blur) AO into the history buffer for next
	//	frame's temporal blend - R4's CopyResource(rt_ssfx_ao<- rt_ssfx_temp).
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (m_ssfx_copy_ready)
	{
		if (!r5_ssfx_copy_direct(rt_ssfx_temp, rt_ssfx_ao))
		{
			r5_set_single_RT(rt_ssfx_ao->pRT, nullptr);
			r5_open_overwrite(rt_ssfx_ao, "ssfx_ao history save");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
			            g_ssfx_copy_tex_from_temp);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
	}

	//	Four blur passes, R4's exact target/constant sequence: temp -> temp3 ->
	//	temp -> temp3 -> temp, ending on rt_ssfx_temp - the buffer a later
	//	commit's final combine reads as "ssfx_ao" (blender_combine.cpp:
	//	`r_dx10Texture("ssfx_ao", r2_RT_ssfx_temp)`), NOT rt_ssfx_ao (the
	//	history copy above). All four run at the FULL viewport (R4 resets to
	//	w,h before blur phase 1 too - r4_rendertarget_phase_ssao.cpp);
	//	ssfx_ao_blur.ps's own blur_setup.x is a DIFFERENT job from the build
	//	pass's ao_setup.x - it divides tc to re-locate the build's reduced-size
	//	result inside the now-full-size target (ssfx_ao_blur.ps `tc = I.tc0 /
	//	blur_setup.x`), so it must carry the SAME ScaleFactor the build pass
	//	rasterized at, on phase 1 ONLY - matching R4's own literal values
	//	(ps_ssfx_ao.x on phase 1, r4_rendertarget_phase_ssao.cpp; a literal `1`
	//	on phases 2-4, //, once the phase-1 output already occupies the whole
	//	texture). blur_setup.zw carries scale_X/scale_Y - the REDUCED
	//	dimensions - on EVERY phase, R4's own literal value there too (same
	//	four lines): the blur kernel's step size is sized to the content's
	//	actual (reduced) resolution throughout, not the full texture's.
	auto blur_pass = [&](ref_rt& dst, STextureList* tex, float blur_x, float y)
	{
		r5_set_single_RT(dst->pRT, nullptr);
		//	Full viewport on all four phases (the build's override was reset above).
		r5_open_overwrite(dst, "ssfx_ao blur");
		RCache.set_VS(g_ssfxao_blur_vs);
		r5_set_pass(g_ssfxao_blur_state, g_ssfxao_blur_ps, "r5_ssfx_ao_blur", &g_ssfxao_blur_table, tex);
		RCache.set_c("blur_setup", blur_x, y, scale_X, scale_Y);
		RCache.set_c("ao_setup", ps_ssfx_ao.x, ps_ssfx_ao.y, ps_ssfx_ao.z, ps_ssfx_ao.w);
		//	R4 resets the coordinate range to the full [0,1] before blur 1, so the
		//	blur family's quad carries R4's unscaled coordinates.
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
	};
	blur_pass(rt_ssfx_temp3, g_ssfxao_blur_tex_from_temp, ScaleFactor, 0.25f);
	blur_pass(rt_ssfx_temp, g_ssfxao_blur_tex_from_temp3, 1.f, 0.5f);
	blur_pass(rt_ssfx_temp3, g_ssfxao_blur_tex_from_temp, 1.f, 0.75f);
	blur_pass(rt_ssfx_temp, g_ssfxao_blur_tex_from_temp3, 1.f, 1.f);

	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	R4's screen-space indirect-light arm. Same shape as the AO section above -
//	two shaders, two-list blur alternation - and the same reduced-viewport
//	scale, which see. This arm's own scale ships FAR from the no-op value the
//	AO arm's does, so it is live at the shipped default here rather than merely
//	reachable by console tuning.
//
//	NOT bound: the body's own distance/HUD/flora setup vector, despite the
//	deployed body declaring and reading it. R4's own phase never sets a
//	constant of that name and nothing in the R4 tree wires it, so R4 parity
//	means reproducing that rather than independently fixing it: it is
//	explicitly zeroed below when reflected, so the body's distance gate reads
//	a DEFINED zero instead of whatever a uniform buffer's unspecified memory
//	held.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxil_build_ps = VK_NULL_HANDLE;
static SVS* g_ssfxil_build_vs = nullptr;
static VkShaderModule g_ssfxil_blur_ps = VK_NULL_HANDLE;
static SVS* g_ssfxil_blur_vs = nullptr;
static vkState* g_ssfxil_build_state = nullptr;
static vkState* g_ssfxil_blur_state = nullptr;
static R_constant_table g_ssfxil_build_table;
static R_constant_table g_ssfxil_blur_table;
static STextureList* g_ssfxil_build_tex = nullptr;
static STextureList* g_ssfxil_blur_tex_from_temp2 = nullptr;
static STextureList* g_ssfxil_blur_tex_from_temp3 = nullptr;

static void r5_ssfxil_shutdown()
{
	r5_destroy_module(g_ssfxil_build_ps);
	g_ssfxil_build_vs = nullptr;
	r5_destroy_module(g_ssfxil_blur_ps);
	g_ssfxil_blur_vs = nullptr;
	g_ssfxil_build_table.clear();
	g_ssfxil_blur_table.clear();
	xr_delete(g_ssfxil_build_tex);
	xr_delete(g_ssfxil_blur_tex_from_temp2);
	xr_delete(g_ssfxil_blur_tex_from_temp3);
	r5_release_state(g_ssfxil_build_state);
	r5_release_state(g_ssfxil_blur_state);
}

BOOL CRenderTarget::ssfxil_init()
{
	if (!rt_ssfx_temp2 || !rt_ssfx_temp3 || !rt_ssfx_il)
		return FALSE;
	if (!r5_ssfx_jitter_ensure())
		return FALSE;

	//	Build - r3\ssfx_il.ps (CBlender_ssfx_ao E[3], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_il", "r5_ssfx_il", g_ssfxil_build_table, g_ssfxil_build_ps, g_ssfxil_build_vs))
		return FALSE;
	if (!r5_ssfx_ao_il_state(g_ssfxil_build_table, "smp_nofilter", g_ssfxil_build_state))
		return FALSE;

	//	Blur - r3\ssfx_il_blur.ps, ONE shader, reused four times (E[4]/E[5]
	//	both compile "ssfx_il_blur" - blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_il_blur", "r5_ssfx_il_blur", g_ssfxil_blur_table, g_ssfxil_blur_ps, g_ssfxil_blur_vs))
		return FALSE;
	if (!r5_ssfx_ao_il_state(g_ssfxil_blur_table, "smp_nofilter", g_ssfxil_blur_state))
		return FALSE;

	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};

	R_constant* c_pos = g_ssfxil_build_table.get("s_position");
	if (!c_pos)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_il: 's_position' missing from ssfx_il reflection");
		return FALSE;
	}
	xr_delete(g_ssfxil_build_tex);
	g_ssfxil_build_tex = xr_new<STextureList>();
	g_ssfxil_build_tex->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxil_build_tex, g_ssfxil_build_table, "s_accumulator", rt_Accumulator);
	bind_if(g_ssfxil_build_tex, g_ssfxil_build_table, "s_motion_vectors", rt_MotionVectors);
	bind_if(g_ssfxil_build_tex, g_ssfxil_build_table, "ssfx_ao", rt_ssfx_il);
	bind_if(g_ssfxil_build_tex, g_ssfxil_build_table, "s_prev_pos", rt_ssfx_prevPos);
	if (const R_constant* J = g_ssfxil_build_table.get("jitter0"))
		g_ssfxil_build_tex->push_back(std::make_pair(u32(J->samp.index), g_ssfx_jitter));

	R_constant* c_img_b = g_ssfxil_blur_table.get("ao_image");
	if (!c_img_b)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_il: 'ao_image' missing from ssfx_il_blur reflection");
		return FALSE;
	}
	xr_delete(g_ssfxil_blur_tex_from_temp2);
	xr_delete(g_ssfxil_blur_tex_from_temp3);
	g_ssfxil_blur_tex_from_temp2 = xr_new<STextureList>();
	g_ssfxil_blur_tex_from_temp2->push_back(std::make_pair(u32(c_img_b->samp.index), rt_ssfx_temp2->pTexture));
	bind_if(g_ssfxil_blur_tex_from_temp2, g_ssfxil_blur_table, "s_motion_vectors", rt_MotionVectors);
	g_ssfxil_blur_tex_from_temp3 = xr_new<STextureList>();
	g_ssfxil_blur_tex_from_temp3->push_back(std::make_pair(u32(c_img_b->samp.index), rt_ssfx_temp3->pTexture));
	bind_if(g_ssfxil_blur_tex_from_temp3, g_ssfxil_blur_table, "s_motion_vectors", rt_MotionVectors);

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_il: ready");
	return TRUE;
}

//	R4's phase_ssfx_il, called from the r5.cpp call site under R4's exact gate
//	(r4_rendertarget_phase_combine.cpp: `if (o.ssfx_il && ps_ssfx_il.y > 0)`).
//	Returns TRUE iff it drew.
BOOL CRenderTarget::phase_ssfx_il()
{
	if (!m_ssfxil_ready && !m_ssfxil_failed)
	{
		m_ssfxil_ready = ssfxil_init();
		if (!m_ssfxil_ready)
		{
			m_ssfxil_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_il: setup failed, SSFX IL disabled");
		}
	}
	if (!m_ssfxil_ready)
		return FALSE;

	RCache.set_VS(g_ssfxil_build_vs);

	//	Same reduced-viewport build as the AO arm above: the scale factor shrinks
	//	both the rasterized viewport and the quad's coordinate range, and the
	//	mounted body multiplies the range back out. ssfx_il_setup2 zeroed if
	//	reflected - see this section's own header comment for that half.
	const float ScaleFactor = std::min(std::max(ps_ssfx_il.x, 1.0f), 8.0f);
	const float scale_X = float(Device.dwWidth) / ScaleFactor;
	const float scale_Y = float(Device.dwHeight) / ScaleFactor;
	r5_set_single_RT(rt_ssfx_temp2->pRT, nullptr);
	//	ScaleFactor == 1 only, as for AO's build above.
	r5_open_overwrite(rt_ssfx_temp2, "ssfx_il build", ScaleFactor == 1.0f, scale_X, scale_Y);
	r5_set_pass(g_ssfxil_build_state, g_ssfxil_build_ps, "r5_ssfx_il", &g_ssfxil_build_table,
	            g_ssfxil_build_tex);
	RCache.set_ViewportSizeOverride(scale_X, scale_Y);
	RCache.set_c("ao_setup", ps_ssfx_il.x, ps_ssfx_il.y, ps_ssfx_il.z, ps_ssfx_il.w);
	if (g_ssfxil_build_table.get("ssfx_il_setup2"))
		RCache.set_c("ssfx_il_setup2", 0.f, 0.f, 0.f, 0.f);
	RCache.set_c("m_current", Device.mProject);
	{
		Fmatrix m_previous_il;
		m_previous_il.mul(RImplementation.m_prev_full, Device.mInvView);
		RCache.set_c("m_previous", m_previous_il);
	}
	//	R4's build quad: full device positions, coordinate range pre-divided by
	//	the scale factor, which the mounted body multiplies back out.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f),
	                    Fvector2().set(1.f / ScaleFactor, 1.f / ScaleFactor), color_rgba(0, 0, 0, 255));

	//	Save this frame's raw (pre-blur) IL into the history buffer - R4's
	//	CopyResource(rt_ssfx_il<-rt_ssfx_temp2).
	//	R4 does this as a resource copy, which no viewport can clip. R5's stand-in
	//	is a real draw, so the reduced viewport must not be in force for it or the
	//	history buffer receives only the sub-rect. Restored immediately after,
	//	because the blurs below still need it.
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_temp2)
	{
		RCache.reset_ViewportSizeOverride();
		if (!r5_ssfx_copy_direct(rt_ssfx_temp2, rt_ssfx_il))
		{
			r5_set_single_RT(rt_ssfx_il->pRT, nullptr);
			r5_open_overwrite(rt_ssfx_il, "ssfx_il history save");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
			            g_ssfx_copy_tex_from_temp2);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
		RCache.set_ViewportSizeOverride(scale_X, scale_Y);
	}

	//	Four blur passes over the pair, ending on rt_ssfx_temp2 - the buffer the
	//	final combine reads as this arm's result, NOT the history copy above.
	//	Unlike the AO arm, R4 holds the REDUCED viewport across all four and
	//	resets only at the end, so the coordinate range stays pre-divided and the
	//	re-locate divisor is a literal 1 throughout. blur_setup.zw carries the
	//	reduced extent on every phase: the kernel step is sized to the content's
	//	actual resolution, not the full texture's.
	auto blur_pass = [&](ref_rt& dst, STextureList* tex, float y)
	{
		r5_set_single_RT(dst->pRT, nullptr);
		//	The build's reduced viewport is still in force here (and read live by
		//	the helper), so only ScaleFactor == 1 is a whole-target write.
		r5_open_overwrite(dst, "ssfx_il blur", ScaleFactor == 1.0f);
		RCache.set_VS(g_ssfxil_blur_vs);
		r5_set_pass(g_ssfxil_blur_state, g_ssfxil_blur_ps, "r5_ssfx_il_blur", &g_ssfxil_blur_table, tex);
		//	R4's own literal: the re-locate divisor is 1 on every phase, because
		//	the quad above already carries the reduced range.
		RCache.set_c("blur_setup", 1.f, y, scale_X, scale_Y);
		RCache.set_c("ao_setup", ps_ssfx_il.x, ps_ssfx_il.y, ps_ssfx_il.z, ps_ssfx_il.w);
		//	R4 never resets the coordinate range between build and blur here, so
		//	all four carry the same pre-divided range the build used.
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f),
		                    Fvector2().set(1.f / ScaleFactor, 1.f / ScaleFactor), color_rgba(0, 0, 0, 255));
	};
	blur_pass(rt_ssfx_temp3, g_ssfxil_blur_tex_from_temp2, 0.25f);
	blur_pass(rt_ssfx_temp2, g_ssfxil_blur_tex_from_temp3, 0.5f);
	blur_pass(rt_ssfx_temp3, g_ssfxil_blur_tex_from_temp2, 0.75f);
	blur_pass(rt_ssfx_temp2, g_ssfxil_blur_tex_from_temp3, 1.f);

	//	R4 resets only here, after the last blur: the reduced viewport is held
	//	across all four.
	RCache.reset_ViewportSizeOverride();

	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	R4's bloom arm. The exclusive counterpart of phase_pp_chain's pp_bloom
//	arm - see that block's own gate for the pairing this section's call site
//	completes.
//
//	Five shaders, not four: the build blender compiles TWO pass names into its
//	two elements - a build shader and a combine shader, not one reused. The
//	upsample name is shared by two different blender objects, so it is
//	compiled once here and drives seven texture lists.
//
//	Every target below is created at its OWN mip resolution, not full screen.
//	R4's per-draw viewport calls here are matching the viewport to each
//	target's actual size, not shrinking a full-size target's raster extent
//	into a corner the way the AO and IL build passes do. Binding a smaller
//	target already gives the correct viewport with no extra plumbing.
//
//	The emissive source has a producer: the emissive scene pass redraws its
//	collected list into that target earlier in the frame, gated on the same
//	option. The final result is OFFERED to the final combine under R4's own
//	registered name, but whether anything reads it is the CORPUS's decision:
//	the mounted body picks between the SSFX and core bloom inputs on a define
//	this install leaves unset, so the bind is reflection-optional and lands the
//	moment a mod flips it. pp_bloom's own output is a parity-correct dead
//	output rather than a consumer gap - R4 still schedules that pass in its
//	non-SSFX arm, and its registrations are dropped when no active body reads
//	them.
//////////////////////////////////////////////////////////////////////////

//	Not ECORE_API in xrRender_console.h (unlike ps_ssfx_bloom_2) - same
//	local-extern shape Blender_Recorder_StandartBinding.cpp already uses
//	for this exact variable.
extern Fvector4 ps_ssfx_bloom_1;

static VkShaderModule g_ssfxbloom_build_ps = VK_NULL_HANDLE;
static SVS* g_ssfxbloom_build_vs = nullptr;
static VkShaderModule g_ssfxbloom_combine_ps = VK_NULL_HANDLE;
static SVS* g_ssfxbloom_combine_vs = nullptr;
static VkShaderModule g_ssfxbloom_flares_ps = VK_NULL_HANDLE;
static SVS* g_ssfxbloom_flares_vs = nullptr;
static VkShaderModule g_ssfxbloom_downsample_ps = VK_NULL_HANDLE;
static SVS* g_ssfxbloom_downsample_vs = nullptr;
static VkShaderModule g_ssfxbloom_upsample_ps = VK_NULL_HANDLE;
static SVS* g_ssfxbloom_upsample_vs = nullptr;
static vkState* g_ssfxbloom_build_state = nullptr;
static vkState* g_ssfxbloom_combine_state = nullptr;
static vkState* g_ssfxbloom_flares_state = nullptr;
static vkState* g_ssfxbloom_downsample_state = nullptr;
static vkState* g_ssfxbloom_upsample_state = nullptr;
static R_constant_table g_ssfxbloom_build_table;
static R_constant_table g_ssfxbloom_combine_table;
static R_constant_table g_ssfxbloom_flares_table;
static R_constant_table g_ssfxbloom_downsample_table;
static R_constant_table g_ssfxbloom_upsample_table;
static STextureList* g_ssfxbloom_build_tex = nullptr;
static STextureList* g_ssfxbloom_combine_tex = nullptr;
static STextureList* g_ssfxbloom_flares_tex = nullptr;
//	R4's rt_Down[6]/case0-5 - blender_bloom_build.cpp.
static STextureList* g_ssfxbloom_downsample_tex[6] = {};
//	R4's rt_Up[5]/case0-4 - blender_bloom_build.cpp.
static STextureList* g_ssfxbloom_upsample_tex[5] = {};
//	R4's rt_LensBlur[2]/CBlender_ssfx_bloom_lens E[1]/E[2] -
//	blender_bloom_build.cpp.
static STextureList* g_ssfxbloom_lensblur_tex[2] = {};

//	Shared static file assets both ssfx_bloom_combine.ps ("s_starburst"/
//	"s_lenscolors"/"s_ssfx_lensdirt") and ssfx_bloom_flares.ps ("s_lenscolors")
//	sample - R4's own "fx\lens_colors" bind is the SAME path in both blenders,
//	so one shared load, not two independent ones.
static const struct { LPCSTR cname; LPCSTR path; } g_ssfxbloom_assets[3] = {
	{"s_starburst", "fx\\starburst"}, {"s_lenscolors", "fx\\lens_colors"},
	{"s_ssfx_lensdirt", "fx\\lens_dirt"},
};
static ref_texture g_ssfxbloom_asset_tex[3];

//	FS.exist-before-.create() discipline, same reason as gasmask normal maps
//	(ppgasmask_dudv_init's own comment) - a CTexture handle is truthy even for
//	a missing asset, so the filesystem check has to come first. Binds every
//	name from g_ssfxbloom_assets that `table` reflects; a name the shader does
//	not declare (flares has no "s_starburst"/"s_ssfx_lensdirt") is simply
//	skipped, not an error.
static u32 r5_ssfxbloom_bind_assets(STextureList* list, R_constant_table& table)
{
	u32 missing = 0;
	for (u32 i = 0; i < 3; ++i)
	{
		R_constant* c = table.get(g_ssfxbloom_assets[i].cname);
		if (!c)
			continue;
		string_path fn;
		if (!FS.exist(fn, "$game_textures$", g_ssfxbloom_assets[i].path, ".dds"))
		{
			++missing;
			continue;
		}
		if (!g_ssfxbloom_asset_tex[i])
			g_ssfxbloom_asset_tex[i].create(g_ssfxbloom_assets[i].path);
		list->push_back(std::make_pair(u32(c->samp.index), g_ssfxbloom_asset_tex[i]));
	}
	return missing;
}

static void r5_ssfxbloom_shutdown()
{
	r5_destroy_module(g_ssfxbloom_build_ps);
	g_ssfxbloom_build_vs = nullptr;
	r5_destroy_module(g_ssfxbloom_combine_ps);
	g_ssfxbloom_combine_vs = nullptr;
	r5_destroy_module(g_ssfxbloom_flares_ps);
	g_ssfxbloom_flares_vs = nullptr;
	r5_destroy_module(g_ssfxbloom_downsample_ps);
	g_ssfxbloom_downsample_vs = nullptr;
	r5_destroy_module(g_ssfxbloom_upsample_ps);
	g_ssfxbloom_upsample_vs = nullptr;
	g_ssfxbloom_build_table.clear();
	g_ssfxbloom_combine_table.clear();
	g_ssfxbloom_flares_table.clear();
	g_ssfxbloom_downsample_table.clear();
	g_ssfxbloom_upsample_table.clear();
	xr_delete(g_ssfxbloom_build_tex);
	xr_delete(g_ssfxbloom_combine_tex);
	xr_delete(g_ssfxbloom_flares_tex);
	for (STextureList*& t : g_ssfxbloom_downsample_tex)
		xr_delete(t);
	for (STextureList*& t : g_ssfxbloom_upsample_tex)
		xr_delete(t);
	for (STextureList*& t : g_ssfxbloom_lensblur_tex)
		xr_delete(t);
	r5_release_state(g_ssfxbloom_build_state);
	r5_release_state(g_ssfxbloom_combine_state);
	r5_release_state(g_ssfxbloom_flares_state);
	r5_release_state(g_ssfxbloom_downsample_state);
	r5_release_state(g_ssfxbloom_upsample_state);
}

BOOL CRenderTarget::ssfxbloom_init()
{
	if (!rt_ssfx_bloom1 || !rt_ssfx_bloom_emissive || !rt_ssfx_bloom_lens || !rt_ssfx_bloom_tmp2 ||
	    !rt_ssfx_bloom_tmp4 || !rt_ssfx_bloom_tmp8 || !rt_ssfx_bloom_tmp16 || !rt_ssfx_bloom_tmp32 ||
	    !rt_ssfx_bloom_tmp64 || !rt_ssfx_bloom_tmp32_2 || !rt_ssfx_bloom_tmp16_2 || !rt_ssfx_bloom_tmp8_2 ||
	    !rt_ssfx_bloom_tmp4_2)
		return FALSE;

	if (!pp_stage_init("stub_screen_space", "ssfx_bloom", "r5_ssfx_bloom", g_ssfxbloom_build_table, g_ssfxbloom_build_ps, g_ssfxbloom_build_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxbloom_build_table, "smp_linear", g_ssfxbloom_build_state))
		return FALSE;
	if (!pp_stage_init("stub_screen_space", "ssfx_bloom_combine", "r5_ssfx_bloom_combine", g_ssfxbloom_combine_table, g_ssfxbloom_combine_ps, g_ssfxbloom_combine_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxbloom_combine_table, "smp_rtlinear", g_ssfxbloom_combine_state))
		return FALSE;
	if (!pp_stage_init("stub_screen_space", "ssfx_bloom_flares", "r5_ssfx_bloom_flares", g_ssfxbloom_flares_table, g_ssfxbloom_flares_ps, g_ssfxbloom_flares_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxbloom_flares_table, "smp_rtlinear", g_ssfxbloom_flares_state))
		return FALSE;
	if (!pp_stage_init("stub_screen_space", "ssfx_bloom_downsample", "r5_ssfx_bloom_downsample", g_ssfxbloom_downsample_table, g_ssfxbloom_downsample_ps, g_ssfxbloom_downsample_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxbloom_downsample_table, "smp_rtlinear", g_ssfxbloom_downsample_state))
		return FALSE;
	if (!pp_stage_init("stub_screen_space", "ssfx_bloom_upsample", "r5_ssfx_bloom_upsample", g_ssfxbloom_upsample_table, g_ssfxbloom_upsample_ps, g_ssfxbloom_upsample_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxbloom_upsample_table, "smp_rtlinear", g_ssfxbloom_upsample_state))
		return FALSE;

	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};

	//	Build: CBlender_ssfx_bloom_build E[0].
	xr_delete(g_ssfxbloom_build_tex);
	g_ssfxbloom_build_tex = xr_new<STextureList>();
	bind_if(g_ssfxbloom_build_tex, g_ssfxbloom_build_table, "s_position", rt_Position);
	bind_if(g_ssfxbloom_build_tex, g_ssfxbloom_build_table, "s_scene", rt_blur_2);
	bind_if(g_ssfxbloom_build_tex, g_ssfxbloom_build_table, "s_emissive", rt_ssfx_bloom_emissive);
	bind_if(g_ssfxbloom_build_tex, g_ssfxbloom_build_table, "s_hud_mask", rt_MotionVectors);

	//	Combine: E[1]. R4's shader contract names the completed pyramid
	//	s_bloom, not s_ssfx_bloom - bind_if silently skips a name the
	//	reflection does not have, so the old "s_ssfx_bloom" bind never matched
	//	anything and the final combine ran with no bloom contribution at all.
	//	s_starburst/s_lenscolors/s_ssfx_lensdirt are R4 static fx\ assets -
	//	bound via r5_ssfxbloom_bind_assets, FS.exist-checked, degrading only
	//	that slot on absence (see its own header comment). s_emissive is
	//	registered here too, matching R4's own C.r_dx10Texture("s_emissive",
	//	r2_RT_ssfx_bloom_emissive) on E[1] - but re-derived against the
	//	deployed ssfx_bloom_combine.ps body (GAMMA corpus), the compiled shader
	//	never declares or samples s_emissive: the emissive contribution reaches
	//	this pass already baked into s_ssfx_bloom/s_bloom's alpha channel (the
	//	build pass's own "bloom.a is only Emissive" comment), so R4's
	//	registration on E[1] is itself a dead resource the DX10 reflection
	//	drops silently (r_dx10Texture: `if (!C) return;`). bind_if is the same
	//	soft-fail shape - reproducing the call costs nothing and never actually
	//	binds, exactly like R4.
	xr_delete(g_ssfxbloom_combine_tex);
	g_ssfxbloom_combine_tex = xr_new<STextureList>();
	bind_if(g_ssfxbloom_combine_tex, g_ssfxbloom_combine_table, "s_bloom", rt_ssfx_bloom_tmp2);
	bind_if(g_ssfxbloom_combine_tex, g_ssfxbloom_combine_table, "s_bloom_lens", rt_ssfx_bloom_lens);
	bind_if(g_ssfxbloom_combine_tex, g_ssfxbloom_combine_table, "s_emissive", rt_ssfx_bloom_emissive);
	{
		const u32 missing = r5_ssfxbloom_bind_assets(g_ssfxbloom_combine_tex, g_ssfxbloom_combine_table);
		if (missing)
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK ssfx_bloom: %u/3 lens assets (starburst/lens_colors/lens_dirt) not found under "
			    "$game_textures$\\fx, those slots read the stand-in",
			    missing);
	}

	//	Flares: CBlender_ssfx_bloom_lens E[0]. s_lenscolors is the SAME
	//	"fx\lens_colors" asset combine above loads - r5_ssfxbloom_bind_assets
	//	shares g_ssfxbloom_asset_tex.
	xr_delete(g_ssfxbloom_flares_tex);
	g_ssfxbloom_flares_tex = xr_new<STextureList>();
	bind_if(g_ssfxbloom_flares_tex, g_ssfxbloom_flares_table, "s_emissive", rt_ssfx_bloom_emissive);
	r5_ssfxbloom_bind_assets(g_ssfxbloom_flares_tex, g_ssfxbloom_flares_table);

	//	Downsample, R4's six sources: bloom1, tmp2, tmp4, tmp8, tmp16, tmp32.
	ref_rt* down_src[6] = {&rt_ssfx_bloom1, &rt_ssfx_bloom_tmp2, &rt_ssfx_bloom_tmp4,
	                       &rt_ssfx_bloom_tmp8, &rt_ssfx_bloom_tmp16, &rt_ssfx_bloom_tmp32};
	for (u32 i = 0; i < 6; ++i)
	{
		xr_delete(g_ssfxbloom_downsample_tex[i]);
		g_ssfxbloom_downsample_tex[i] = xr_new<STextureList>();
		bind_if(g_ssfxbloom_downsample_tex[i], g_ssfxbloom_downsample_table, "s_bloom", *down_src[i]);
	}

	//	Upsample, R4's five (s_downsample, s_bloom) pairs.
	ref_rt* up_ds[5] = {&rt_ssfx_bloom_tmp64, &rt_ssfx_bloom_tmp32, &rt_ssfx_bloom_tmp16,
	                    &rt_ssfx_bloom_tmp8, &rt_ssfx_bloom_tmp4};
	ref_rt* up_bl[5] = {&rt_ssfx_bloom_tmp64, &rt_ssfx_bloom_tmp32_2, &rt_ssfx_bloom_tmp16_2,
	                    &rt_ssfx_bloom_tmp8_2, &rt_ssfx_bloom_tmp4_2};
	for (u32 i = 0; i < 5; ++i)
	{
		xr_delete(g_ssfxbloom_upsample_tex[i]);
		g_ssfxbloom_upsample_tex[i] = xr_new<STextureList>();
		bind_if(g_ssfxbloom_upsample_tex[i], g_ssfxbloom_upsample_table, "s_downsample", *up_ds[i]);
		bind_if(g_ssfxbloom_upsample_tex[i], g_ssfxbloom_upsample_table, "s_bloom", *up_bl[i]);
	}

	//	Lens blur, R4's two (s_downsample==s_bloom) self-blur phases: tmp4 then
	//	tmp4_2, both self-referential.
	ref_rt* lens_src[2] = {&rt_ssfx_bloom_tmp4, &rt_ssfx_bloom_tmp4_2};
	for (u32 i = 0; i < 2; ++i)
	{
		xr_delete(g_ssfxbloom_lensblur_tex[i]);
		g_ssfxbloom_lensblur_tex[i] = xr_new<STextureList>();
		bind_if(g_ssfxbloom_lensblur_tex[i], g_ssfxbloom_upsample_table, "s_downsample", *lens_src[i]);
		bind_if(g_ssfxbloom_lensblur_tex[i], g_ssfxbloom_upsample_table, "s_bloom", *lens_src[i]);
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_bloom: ready");
	return TRUE;
}

//	R4's phase_ssfx_bloom, called from phase_pp_chain's own call site (r5.h's
//	declaration). Every draw below targets a correctly-sized ref_rt - see this
//	section's own header comment for why that alone reproduces R4's per-draw
//	set_viewport_size calls with no extra plumbing.
void CRenderTarget::phase_ssfx_bloom()
{
	if (!m_ssfxbloom_ready && !m_ssfxbloom_failed)
	{
		m_ssfxbloom_ready = ssfxbloom_init();
		if (!m_ssfxbloom_ready)
		{
			m_ssfxbloom_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_bloom: setup failed, SSFX bloom disabled");
		}
	}
	if (!m_ssfxbloom_ready)
		return;

	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	RCache.set_VS(g_ssfxbloom_build_vs);

	//	Emissive source now HAS a producer: CRender::render_scene_emissive
	//	(r5.cpp) redraws its collected list into rt_ssfx_bloom_emissive earlier
	//	this same frame (R5P_emissive phase), gated on o.ssfx_bloom - the same
	//	gate this function's own call site already sits behind
	//	(phase_pp_chain's `if (o.ssfx_bloom) phase_ssfx_bloom();`). No re-clear
	//	here: that producer already wrote this frame's content, and clearing it
	//	now would wipe it out immediately before the BUILD pass below samples
	//	it as s_emissive. The target is read-only from this point on in this
	//	function.

	//	BUILD - CBlender_ssfx_bloom_build E[0].
	r5_set_single_RT(rt_ssfx_bloom1->pRT, nullptr);
	r5_open_overwrite(rt_ssfx_bloom1, "ssfx_bloom build");
	r5_set_pass(g_ssfxbloom_build_state, g_ssfxbloom_build_ps, "r5_ssfx_bloom", &g_ssfxbloom_build_table,
	            g_ssfxbloom_build_tex);
	if (g_ssfxbloom_build_table.get("ssfx_bloom_1"))
		RCache.set_c("ssfx_bloom_1", ps_ssfx_bloom_1.x, ps_ssfx_bloom_1.y, ps_ssfx_bloom_1.z, ps_ssfx_bloom_1.w);
	r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(0, 0, 0, 0));

	//	LENS - CBlender_ssfx_bloom_lens, gated on ps_r2_mask_control.x > 0
	//	verbatim. E[0] "Lens Build" writes rt_ssfx_bloom_tmp4 (u_setrt at
	//	r4_rendertarget_phase_bloom.cpp, BEFORE the E[0] draw - NOT
	//	rt_ssfx_bloom_lens, which only the two-phase blur below ever targets),
	//	then the two-phase self-blur reads that and writes tmp4_2 then
	//	rt_ssfx_bloom_lens, the combine pass's "s_bloom_lens" input.
	//	rt_ssfx_bloom_lens is left holding its LAST-drawn content when this
	//	gate is closed, R4's own behaviour (no clear on the closed path
	//	either).
	if (ps_r2_mask_control.x > 0.f)
	{
		RCache.set_VS(g_ssfxbloom_flares_vs);
		r5_set_single_RT(rt_ssfx_bloom_tmp4->pRT, nullptr);
		r5_open_overwrite(rt_ssfx_bloom_tmp4, "ssfx_bloom flares");
		r5_set_pass(g_ssfxbloom_flares_state, g_ssfxbloom_flares_ps, "r5_ssfx_bloom_flares",
		            &g_ssfxbloom_flares_table, g_ssfxbloom_flares_tex);
		r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
		                    color_rgba(0, 0, 0, 0));

		ref_rt* lens_dst[2] = {&rt_ssfx_bloom_tmp4_2, &rt_ssfx_bloom_lens};
		RCache.set_VS(g_ssfxbloom_upsample_vs);
		for (u32 lensblur = 0; lensblur < 2; ++lensblur)
		{
			r5_set_single_RT((*lens_dst[lensblur])->pRT, nullptr);
			r5_open_overwrite(*lens_dst[lensblur], "ssfx_bloom lens blur");
			r5_set_pass(g_ssfxbloom_upsample_state, g_ssfxbloom_upsample_ps, "r5_ssfx_bloom_upsample",
			            &g_ssfxbloom_upsample_table, g_ssfxbloom_lensblur_tex[lensblur]);
			RCache.set_c("blur_setup", w / 4.f, h / 4.f, 0.f, 2.f + 3.f * float(lensblur));
			r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
			                    color_rgba(0, 0, 0, 0));
		}
	}

	//	DOWNSAMPLE - CBlender_ssfx_bloom_downsample E[0-5].
	ref_rt* down_dst[6] = {&rt_ssfx_bloom_tmp2, &rt_ssfx_bloom_tmp4, &rt_ssfx_bloom_tmp8,
	                       &rt_ssfx_bloom_tmp16, &rt_ssfx_bloom_tmp32, &rt_ssfx_bloom_tmp64};
	RCache.set_VS(g_ssfxbloom_downsample_vs);
	for (u32 i = 0; i < 6; ++i)
	{
		const float scale = float(1u << (i + 1));
		r5_set_single_RT((*down_dst[i])->pRT, nullptr);
		r5_open_overwrite(*down_dst[i], "ssfx_bloom downsample");
		r5_set_pass(g_ssfxbloom_downsample_state, g_ssfxbloom_downsample_ps, "r5_ssfx_bloom_downsample",
		            &g_ssfxbloom_downsample_table, g_ssfxbloom_downsample_tex[i]);
		RCache.set_c("blur_setup", w / scale, h / scale, 0.f, ps_ssfx_bloom_2.x);
		r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
		                    color_rgba(0, 0, 0, 0));
	}

	//	UPSAMPLE - CBlender_ssfx_bloom_upsample E[0-4]. Ends on
	//	rt_ssfx_bloom_tmp2, overwriting the downsample cascade's OWN tmp2
	//	(already consumed as this loop's source, never re-read) - R4's exact
	//	reuse (rt_Up[4] = &rt_ssfx_bloom_tmp2).
	ref_rt* up_dst[5] = {&rt_ssfx_bloom_tmp32_2, &rt_ssfx_bloom_tmp16_2, &rt_ssfx_bloom_tmp8_2,
	                     &rt_ssfx_bloom_tmp4_2, &rt_ssfx_bloom_tmp2};
	RCache.set_VS(g_ssfxbloom_upsample_vs);
	for (u32 i = 0; i < 5; ++i)
	{
		const float scale = float(1u << (5 - i));
		r5_set_single_RT((*up_dst[i])->pRT, nullptr);
		r5_open_overwrite(*up_dst[i], "ssfx_bloom upsample");
		r5_set_pass(g_ssfxbloom_upsample_state, g_ssfxbloom_upsample_ps, "r5_ssfx_bloom_upsample",
		            &g_ssfxbloom_upsample_table, g_ssfxbloom_upsample_tex[i]);
		RCache.set_c("blur_setup", w / scale, h / scale, 0.f, ps_ssfx_bloom_2.x);
		r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
		                    color_rgba(0, 0, 0, 0));
	}

	//	COMBINE - CBlender_ssfx_bloom_build E[1]. Overwrites rt_ssfx_bloom1 -
	//	its build-pass content already fully consumed by the downsample cascade
	//	above (iteration 0's source), never re-read past that point.
	RCache.set_VS(g_ssfxbloom_combine_vs);
	r5_set_single_RT(rt_ssfx_bloom1->pRT, nullptr);
	r5_open_overwrite(rt_ssfx_bloom1, "ssfx_bloom combine");
	r5_set_pass(g_ssfxbloom_combine_state, g_ssfxbloom_combine_ps, "r5_ssfx_bloom_combine",
	            &g_ssfxbloom_combine_table, g_ssfxbloom_combine_tex);
	if (g_ssfxbloom_combine_table.get("ssfx_bloom_1"))
		RCache.set_c("ssfx_bloom_1", ps_ssfx_bloom_1.x, ps_ssfx_bloom_1.y, ps_ssfx_bloom_1.z, ps_ssfx_bloom_1.w);
	if (g_ssfxbloom_combine_table.get("ssfx_bloom_2"))
		RCache.set_c("ssfx_bloom_2", ps_ssfx_bloom_2.x, ps_ssfx_bloom_2.y, ps_ssfx_bloom_2.z, ps_ssfx_bloom_2.w);
	RCache.set_c("mask_control", ps_r2_mask_control.x, ps_r2_mask_control.y, ps_r2_mask_control.z,
	             ps_r2_mask_control.w);
	r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(0, 0, 0, 0));

	//	The pyramid rt_ssfx_bloom1 now holds this frame's own content.
	//	phase_combine_final's bloom-source record reads this stamp to tell a
	//	live SSFX pick apart from one that selects a pyramid this frame never
	//	wrote (SVP clear, pre-first-run).
	m_ssfxbloom_frame = Device.dwFrame;
}

//////////////////////////////////////////////////////////////////////////
//	R4's SSFX chain keeps the sun term in rt_Generic_2 and the local-light
//	term in rt_ssfx_volumetric until its mounted combine element runs.
//	R5's local cones are first accumulated at full resolution in rt_vol_spot,
//	then bridged to rt_ssfx_volumetric at o.volsize resolution (1/8 by
//	default) for the four blur passes. When the mounted combine body is
//	available, the blurred local term stays reduced and the sun is rendered
//	to rt_ssfx_accum; phase_volumetric_spot combines those completed inputs
//	back into rt_vol_spot. If the body is unavailable, the resize shader
//	continues to provide R5's legacy local-only upsample path.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxvolblur_ps = VK_NULL_HANDLE;
static SVS* g_ssfxvolblur_vs = nullptr;
static vkState* g_ssfxvolblur_state = nullptr;
static R_constant_table g_ssfxvolblur_table;
static STextureList* g_ssfxvolblur_tex_from_vol = nullptr;
static STextureList* g_ssfxvolblur_tex_from_tmp = nullptr;

//	Filtered downsample/upsample bridge - see this section's own header
//	comment for why it exists. smp_rtlinear, unlike g_SsfxCopyPS's
//	smp_nofilter (AO/IL's exact same-resolution history copy, where point
//	vs. linear makes no difference at a whole-texel offset).
static LPCSTR g_SsfxResizePS =
	"Texture2D s_image;\n"
	"sampler smp_rtlinear;\n"
	"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
	"float4 main(VSOut i) : SV_Target\n"
	"{\n"
	"    return s_image.Sample(smp_rtlinear, i.uv);\n"
	"}\n";
static VkShaderModule g_ssfxresize_ps = VK_NULL_HANDLE;
static vkState* g_ssfxresize_state = nullptr;
static R_constant_table g_ssfxresize_table;
static STextureList* g_ssfxresize_tex_from_volspot = nullptr;
static STextureList* g_ssfxresize_tex_from_volumetric = nullptr;

static void r5_ssfxvolblur_shutdown()
{
	r5_destroy_module(g_ssfxvolblur_ps);
	g_ssfxvolblur_vs = nullptr;
	g_ssfxvolblur_table.clear();
	xr_delete(g_ssfxvolblur_tex_from_vol);
	xr_delete(g_ssfxvolblur_tex_from_tmp);
	r5_release_state(g_ssfxvolblur_state);
	r5_destroy_module(g_ssfxresize_ps);
	g_ssfxresize_table.clear();
	xr_delete(g_ssfxresize_tex_from_volspot);
	xr_delete(g_ssfxresize_tex_from_volumetric);
	r5_release_state(g_ssfxresize_state);
	r5_destroy_module(g_ssfxvolcombine_ps);
	g_ssfxvolcombine_vs = nullptr;
	g_ssfxvolcombine_table.clear();
	xr_delete(g_ssfxvolcombine_tex);
	r5_release_state(g_ssfxvolcombine_state);
}

//	Every failure here is MainAndDedicated: a silent latch drops the frame to
//	the legacy local-only upsample path, which is unclamped and visibly
//	different, and a later paired R4/R5 volumetric comparison would blame the
//	march or the blur maths instead. Each return says which one fired, and the
//	ready line is what a "combine mounted" claim stands on.
BOOL CRenderTarget::ssfxvolcombine_init()
{
	if (!rt_ssfx_accum || !rt_ssfx_volumetric)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_volcombine: scratch targets unavailable (accum=%s local=%s), mounted combine disabled", rt_ssfx_accum ? "ok" : "null", rt_ssfx_volumetric ? "ok" : "null");
		return FALSE;
	}
	if (!pp_stage_init("stub_screen_space", "ssfx_volumetric_combine",
	                   "r5_ssfx_volumetric_combine", g_ssfxvolcombine_table,
	                   g_ssfxvolcombine_ps, g_ssfxvolcombine_vs))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_volcombine: ssfx_volumetric_combine body unavailable, mounted combine disabled");
		return FALSE;
	}
	if (!r5_pp_fixed_function_state(g_ssfxvolcombine_table, "smp_rtlinear",
	                                 g_ssfxvolcombine_state))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_volcombine: fixed-function state creation failed, mounted combine disabled");
		return FALSE;
	}
	R_constant* c_buffer = g_ssfxvolcombine_table.get("vol_buffer");
	R_constant* c_point = g_ssfxvolcombine_table.get("vol_point");
	if (!c_buffer || !c_point)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_volcombine: 'vol_buffer'/'vol_point' missing from ssfx_volumetric_combine reflection, mounted combine disabled");
		return FALSE;
	}
	xr_delete(g_ssfxvolcombine_tex);
	g_ssfxvolcombine_tex = xr_new<STextureList>();
	g_ssfxvolcombine_tex->push_back(
	    std::make_pair(u32(c_buffer->samp.index), rt_ssfx_accum->pTexture));
	g_ssfxvolcombine_tex->push_back(
	    std::make_pair(u32(c_point->samp.index), rt_ssfx_volumetric->pTexture));
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_volcombine: ready");
	return TRUE;
}

BOOL CRenderTarget::ssfxvolblur_init()
{
	if (!rt_ssfx_volumetric || !rt_ssfx_volumetric_tmp || !rt_vol_spot)
		return FALSE;

	if (!pp_stage_init("stub_screen_space", "ssfx_volumetric_blur", "r5_ssfx_volumetric_blur", g_ssfxvolblur_table, g_ssfxvolblur_ps, g_ssfxvolblur_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxvolblur_table, "smp_rtlinear", g_ssfxvolblur_state))
		return FALSE;
	R_constant* c_vol = g_ssfxvolblur_table.get("vol_buffer");
	if (!c_vol)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_volblur: 'vol_buffer' missing from ssfx_volumetric_blur reflection");
		return FALSE;
	}
	xr_delete(g_ssfxvolblur_tex_from_vol);
	xr_delete(g_ssfxvolblur_tex_from_tmp);
	g_ssfxvolblur_tex_from_vol = xr_new<STextureList>();
	g_ssfxvolblur_tex_from_vol->push_back(std::make_pair(u32(c_vol->samp.index), rt_ssfx_volumetric->pTexture));
	g_ssfxvolblur_tex_from_tmp = xr_new<STextureList>();
	g_ssfxvolblur_tex_from_tmp->push_back(
	    std::make_pair(u32(c_vol->samp.index), rt_ssfx_volumetric_tmp->pTexture));

	if (!r5_fullscreen_vs())
		return FALSE;
	VK_StageReflection resize_stage;
	g_ssfxresize_ps = r5_comp_compile(g_SsfxResizePS, "ps_5_0", RC_dest_pixel, resize_stage,
	                                  g_ssfxresize_table, "r5_ssfx_resize");
	if (VK_NULL_HANDLE == g_ssfxresize_ps)
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxresize_table, "smp_rtlinear", g_ssfxresize_state))
		return FALSE;
	R_constant* c_img = g_ssfxresize_table.get("s_image");
	if (!c_img)
		return FALSE;
	xr_delete(g_ssfxresize_tex_from_volspot);
	xr_delete(g_ssfxresize_tex_from_volumetric);
	g_ssfxresize_tex_from_volspot = xr_new<STextureList>();
	g_ssfxresize_tex_from_volspot->push_back(std::make_pair(u32(c_img->samp.index), rt_vol_spot->pTexture));
	g_ssfxresize_tex_from_volumetric = xr_new<STextureList>();
	g_ssfxresize_tex_from_volumetric->push_back(
	    std::make_pair(u32(c_img->samp.index), rt_ssfx_volumetric->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_volblur: ready");
	return TRUE;
}

//	R4's phase_ssfx_volumetric_blur. Called from the r5.cpp frame function
//	right after phase_accumulate, R4's own call-site position.
void CRenderTarget::phase_ssfx_volumetric_blur()
{
	if (!m_ssfxvolblur_ready && !m_ssfxvolblur_failed)
	{
		m_ssfxvolblur_ready = ssfxvolblur_init();
		if (!m_ssfxvolblur_ready)
		{
			m_ssfxvolblur_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_volblur: setup failed, SSFX volumetric blur disabled");
		}
	}
	if (!m_ssfxvolblur_ready)
		return;
	const bool active_local = m_ssfxvol_active_frame == Device.dwFrame;
	if (!active_local)
	{
		r5_set_single_RT(rt_ssfx_volumetric->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx_volblur no local", 0.f);
		RCache.set_RT_apply();
		return;
	}
	if (!m_ssfxvolcombine_ready && !m_ssfxvolcombine_failed)
	{
		m_ssfxvolcombine_ready = ssfxvolcombine_init();
		if (!m_ssfxvolcombine_ready)
			m_ssfxvolcombine_failed = TRUE;
	}
	const bool mounted_combine = m_ssfxvolcombine_ready;

	RCache.set_VS(g_comp_vs);

	//	Downsample bridge (this port's own addition - see this section's
	//	header comment): rt_vol_spot (full res) -> rt_ssfx_volumetric
	//	(1/8 res).
	r5_set_single_RT(rt_ssfx_volumetric->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_volblur downsample", 0.f);
	r5_set_pass(g_ssfxresize_state, g_ssfxresize_ps, "r5_ssfx_resize", &g_ssfxresize_table,
	            g_ssfxresize_tex_from_volspot);
	RCache.Render(D3DPT_TRIANGLELIST, 0, 1);

	//	Four-tap blur, R4's exact element/pixelsize/pixelscale sequence:
	//	tmp<-vol, vol<-tmp, tmp<-vol, vol<-tmp, ending on rt_ssfx_volumetric.
	//	blur_setup.xy are the target's OWN dims - rt_ssfx_volumetric/_tmp are
	//	now created at m_width/m_height / o.volsize (this pass's own Create
	//	call site), so re-deriving from Device.dwWidth/Height by the SAME
	//	divisor keeps this upload in lockstep with whichever of R4's
	//	-volumetric1/2/4 switches was passed, default 8.
	const float vw = float(Device.dwWidth) / float(RImplementation.o.volsize);
	const float vh = float(Device.dwHeight) / float(RImplementation.o.volsize);
	const int pixelsize[4] = {0, 1, 1, 2};
	const float pixelscale[4] = {2.f, 0.5f, 2.f, 0.5f};
	for (u32 b = 0; b < 4; ++b)
	{
		ref_rt& dst = (b % 2) ? rt_ssfx_volumetric : rt_ssfx_volumetric_tmp;
		STextureList* src = (b % 2) ? g_ssfxvolblur_tex_from_tmp : g_ssfxvolblur_tex_from_vol;
		r5_set_single_RT(dst->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx_volblur blur", 0.f);
		RCache.set_VS(g_ssfxvolblur_vs);
		r5_set_pass(g_ssfxvolblur_state, g_ssfxvolblur_ps, "r5_ssfx_volumetric_blur", &g_ssfxvolblur_table, src);
		RCache.set_c("blur_setup", vw, vh, float(pixelsize[b]), pixelscale[b]);
		//	R4's own screen quad in device pixels: the mounted vertex body maps
		//	them to clip space through the extent uploaded with them.
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
	}

	if (mounted_combine)
	{
		//	Keep both completed terms separate until the mounted formula sums
		//	them. The clear is required because rt_ssfx_accum is shared with
		//	SSFX TAA and the spot target still contains the unblurred cones.
		r5_set_single_RT(rt_ssfx_accum->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx_volblur sun term", 0.f);
		RCache.set_RT_apply();
		r5_set_single_RT(rt_vol_spot->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx_volblur combine dst", 0.f);
		RCache.set_RT_apply();
	}
	else
	{
		//	Vanilla/partial installs without the mounted combine body retain
		//	R5's legacy local-only upsample path.
		r5_set_single_RT(rt_vol_spot->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx_volblur upsample", 0.f);
		RCache.set_VS(g_comp_vs);
		r5_set_pass(g_ssfxresize_state, g_ssfxresize_ps, "r5_ssfx_resize", &g_ssfxresize_table,
		            g_ssfxresize_tex_from_volumetric);
		RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
	}
}

//////////////////////////////////////////////////////////////////////////
//	R4's screen-space reflection arm. Gated on the SSR option at the r5.cpp
//	call site exactly as R4 gates it.
//
//	One element the blender declares is never referenced by the phase and so
//	is not compiled - the same dead-element shape the AO and IL sections
//	already established.
//
//	REDUCED-RESOLUTION ARM: R4 rasterizes the build and both blurs at 1/scale
//	when this arm's console var exceeds 1, restoring full resolution only for
//	combine. Both halves of that mechanism are reproduced, and both are
//	required: the shrunk viewport decides which pixels rasterize, and the
//	quad's pre-divided coordinate range decides what those pixels sample. The
//	blur body is why the second half cannot be skipped - it samples the
//	build's output with a raw coordinate and carries no compensating scale
//	constant, unlike the AO and IL blur bodies. Shrinking the viewport alone
//	would leave blur reading a full range across a target whose top-left
//	corner alone holds data.
//
//	Two of the gloss body's uniforms are not set by R4's own phase - they are
//	R4 standard-binding globals, auto-populated for any blender declaring a
//	same-named uniform, a mechanism this port's hand-built table lookups do
//	not go through. Bound explicitly below from the same cvars.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxssr_build_ps = VK_NULL_HANDLE;
static SVS* g_ssfxssr_build_vs = nullptr;
static VkShaderModule g_ssfxssr_blur_ps = VK_NULL_HANDLE;
static SVS* g_ssfxssr_blur_vs = nullptr;
static VkShaderModule g_ssfxssr_combine_ps = VK_NULL_HANDLE;
static SVS* g_ssfxssr_combine_vs = nullptr;
static VkShaderModule g_ssfxssr_gloss_ps = VK_NULL_HANDLE;
static SVS* g_ssfxssr_gloss_vs = nullptr;
static vkState* g_ssfxssr_build_state = nullptr;
static vkState* g_ssfxssr_blur_state = nullptr;
static vkState* g_ssfxssr_combine_state = nullptr;
static vkState* g_ssfxssr_gloss_state = nullptr;
static R_constant_table g_ssfxssr_build_table;
static R_constant_table g_ssfxssr_blur_table;
static R_constant_table g_ssfxssr_combine_table;
static R_constant_table g_ssfxssr_gloss_table;
static STextureList* g_ssfxssr_build_tex = nullptr;
static STextureList* g_ssfxssr_blur_tex_from_ssfx = nullptr;
static STextureList* g_ssfxssr_blur_tex_from_temp = nullptr;
static STextureList* g_ssfxssr_combine_tex = nullptr;
static STextureList* g_ssfxssr_gloss_tex = nullptr;
//	Gloss.ps's env/sky cubemap pairs. env_s0/env_s1 reuse the composite's own
//	g_env0/g_env1 (already refreshed per-frame by dxEnvironmentRender.cpp's
//	OnFrame, shared xrRender); sky_s0/sky_s1 are this section's own handles
//	onto r2_T_sky0/r2_T_sky1 - the SAME registry names dx EnvironmentRender.cpp
//	ALREADY refreshes every frame into ($user$sky0/$user$sky1), its own comment
//	there noting "Water samples these through $user$sky0/1" - this port is that
//	anticipated consumer.
static ref_texture g_ssfxssr_sky0, g_ssfxssr_sky1;
static ref_texture g_ssfxssr_blue_noise;

static void r5_ssfxssr_shutdown()
{
	r5_destroy_module(g_ssfxssr_build_ps);
	g_ssfxssr_build_vs = nullptr;
	r5_destroy_module(g_ssfxssr_blur_ps);
	g_ssfxssr_blur_vs = nullptr;
	r5_destroy_module(g_ssfxssr_combine_ps);
	g_ssfxssr_combine_vs = nullptr;
	r5_destroy_module(g_ssfxssr_gloss_ps);
	g_ssfxssr_gloss_vs = nullptr;
	g_ssfxssr_build_table.clear();
	g_ssfxssr_blur_table.clear();
	g_ssfxssr_combine_table.clear();
	g_ssfxssr_gloss_table.clear();
	xr_delete(g_ssfxssr_build_tex);
	xr_delete(g_ssfxssr_blur_tex_from_ssfx);
	xr_delete(g_ssfxssr_blur_tex_from_temp);
	xr_delete(g_ssfxssr_combine_tex);
	xr_delete(g_ssfxssr_gloss_tex);
	r5_release_state(g_ssfxssr_build_state);
	r5_release_state(g_ssfxssr_blur_state);
	r5_release_state(g_ssfxssr_combine_state);
	r5_release_state(g_ssfxssr_gloss_state);
}

BOOL CRenderTarget::ssfxssr_init()
{
	if (!rt_ssfx || !rt_ssfx_ssr || !rt_ssfx_generic_temp || !rt_ssfx_temp || !rt_ssfx_temp2 || !rt_ssfx_temp3)
		return FALSE;

	//	Build - r3\ssfx_ssr.ps (E[0], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_ssr", "r5_ssfx_ssr", g_ssfxssr_build_table, g_ssfxssr_build_ps, g_ssfxssr_build_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxssr_build_table, "smp_nofilter", g_ssfxssr_build_state))
		return FALSE;

	//	Blur - r3\ssfx_ssr_blur.ps, ONE shader, reused twice (E[1]/E[2],
	//	blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_ssr_blur", "r5_ssfx_ssr_blur", g_ssfxssr_blur_table, g_ssfxssr_blur_ps, g_ssfxssr_blur_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxssr_blur_table, "smp_nofilter", g_ssfxssr_blur_state))
		return FALSE;

	//	Combine - r3\ssfx_ssr_combine.ps (E[3], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_ssr_combine", "r5_ssfx_ssr_combine", g_ssfxssr_combine_table, g_ssfxssr_combine_ps, g_ssfxssr_combine_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxssr_combine_table, "smp_linear", g_ssfxssr_combine_state))
		return FALSE;

	//	Gloss - r3\ssfx_ssr_gloss.ps (E[5], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_ssr_gloss", "r5_ssfx_ssr_gloss", g_ssfxssr_gloss_table, g_ssfxssr_gloss_ps, g_ssfxssr_gloss_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxssr_gloss_table, "smp_nofilter", g_ssfxssr_gloss_state))
		return FALSE;

	if (!g_env0)
		g_env0.create(r2_T_envs0);
	if (!g_env1)
		g_env1.create(r2_T_envs1);
	if (!g_ssfxssr_sky0)
		g_ssfxssr_sky0.create(r2_T_sky0);
	if (!g_ssfxssr_sky1)
		g_ssfxssr_sky1.create(r2_T_sky1);
	if (!g_ssfxssr_blue_noise)
		g_ssfxssr_blue_noise.create("fx\\blue_noise");

	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};
	auto bind_if_tex = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_texture& tex)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), tex));
	};

	R_constant* c_pos = g_ssfxssr_build_table.get("s_position");
	if (!c_pos)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_ssr: 's_position' missing from ssfx_ssr reflection");
		return FALSE;
	}
	xr_delete(g_ssfxssr_build_tex);
	g_ssfxssr_build_tex = xr_new<STextureList>();
	g_ssfxssr_build_tex->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxssr_build_tex, g_ssfxssr_build_table, "ssr_image", rt_ssfx_ssr);
	bind_if(g_ssfxssr_build_tex, g_ssfxssr_build_table, "s_rimage", rt_ssfx_generic_temp);
	bind_if(g_ssfxssr_build_tex, g_ssfxssr_build_table, "s_motion_vectors", rt_MotionVectors);
	bind_if(g_ssfxssr_build_tex, g_ssfxssr_build_table, "s_prev_pos", rt_ssfx_prevPos);
	bind_if(g_ssfxssr_build_tex, g_ssfxssr_build_table, "s_gloss_data", rt_ssfx_temp3);
	if (g_ssfxssr_blue_noise)
		bind_if_tex(g_ssfxssr_build_tex, g_ssfxssr_build_table, "blue_noise", g_ssfxssr_blue_noise);
	//	The sky cubes the BUILD pass declares. These were bound on the gloss
	//	table below (:13810-13813) but omitted here, so `r5_ssfx_ssr` reached
	//	its draw with sky_s0/t36 and sky_s1/t37 declared and nothing bound -
	//	the draw-time diagnostic (vkDraw.cpp:2342-2374) reported both as
	//	reading the cube stand-in, which is a flat substitute for the sky the
	//	reflection is supposed to fall back to when the ray leaves the screen.
	//	Same guarded shape as every bind above: `bind_if_tex` no-ops when the
	//	reflected table does not carry the name, so this is inert for any
	//	mounted corpus whose build body does not declare them.
	if (g_ssfxssr_sky0)
		bind_if_tex(g_ssfxssr_build_tex, g_ssfxssr_build_table, "sky_s0", g_ssfxssr_sky0);
	if (g_ssfxssr_sky1)
		bind_if_tex(g_ssfxssr_build_tex, g_ssfxssr_build_table, "sky_s1", g_ssfxssr_sky1);

	//	R3\ssfx_ssr_blur.ps samples 's_diffuse' unconditionally in main()
	//	(Sample under !USE_MSAA, Load under USE_MSAA - either compiled
	//	permutation references it), same as 'ssr_image' - both hard-required,
	//	matching R4 blender_blur.cpp (s_diffuse->r2_RT_albedo bound
	//	unconditionally for both blur passes).
	R_constant* c_img = g_ssfxssr_blur_table.get("ssr_image");
	R_constant* c_diff_blur = g_ssfxssr_blur_table.get("s_diffuse");
	if (!c_img || !c_diff_blur)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_ssr: 'ssr_image'/'s_diffuse' missing from ssfx_ssr_blur reflection");
		return FALSE;
	}
	xr_delete(g_ssfxssr_blur_tex_from_ssfx);
	xr_delete(g_ssfxssr_blur_tex_from_temp);
	g_ssfxssr_blur_tex_from_ssfx = xr_new<STextureList>();
	g_ssfxssr_blur_tex_from_ssfx->push_back(std::make_pair(u32(c_img->samp.index), rt_ssfx->pTexture));
	g_ssfxssr_blur_tex_from_ssfx->push_back(std::make_pair(u32(c_diff_blur->samp.index), rt_Color->pTexture));
	g_ssfxssr_blur_tex_from_temp = xr_new<STextureList>();
	g_ssfxssr_blur_tex_from_temp->push_back(std::make_pair(u32(c_img->samp.index), rt_ssfx_temp->pTexture));
	g_ssfxssr_blur_tex_from_temp->push_back(std::make_pair(u32(c_diff_blur->samp.index), rt_Color->pTexture));

	//	R3\ssfx_ssr_combine.ps (deployed corpus) declares
	//	'ssr_image'/'s_gloss_data' itself and samples both unconditionally in
	//	main(); it also calls SSFX_get_image() unconditionally, which samples
	//	the include-mediated 's_rimage' global (Sample under !USE_MSAA, Load
	//	under USE_MSAA - either compiled permutation references it) - all three
	//	are hard-required, matching R4 blender_blur.cpp
	//	(s_rimage->"$user$generic_temp", ssr_image->r2_RT_ssfx_temp2,
	//	s_gloss_data-> r2_RT_ssfx_temp3, all bound unconditionally).
	//	's_position' reaches the shader only via the shared
	//	screenspace_common.h SSFX_get_position/get_depth/get_scene helpers,
	//	none of which the combine body calls - so DXC strips the unused
	//	's_position' global from reflection; bind it only if present (matches
	//	R4's unconditional s_position->r2_RT_P for corpus variants that do use
	//	it).
	R_constant* c_img_c = g_ssfxssr_combine_table.get("ssr_image");
	R_constant* c_gloss_c = g_ssfxssr_combine_table.get("s_gloss_data");
	R_constant* c_rimage_c = g_ssfxssr_combine_table.get("s_rimage");
	if (!c_img_c || !c_gloss_c || !c_rimage_c)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_ssr: 'ssr_image'/'s_gloss_data'/'s_rimage' missing from ssfx_ssr_combine reflection");
		return FALSE;
	}
	xr_delete(g_ssfxssr_combine_tex);
	g_ssfxssr_combine_tex = xr_new<STextureList>();
	g_ssfxssr_combine_tex->push_back(std::make_pair(u32(c_img_c->samp.index), rt_ssfx_temp2->pTexture));
	g_ssfxssr_combine_tex->push_back(std::make_pair(u32(c_gloss_c->samp.index), rt_ssfx_temp3->pTexture));
	g_ssfxssr_combine_tex->push_back(std::make_pair(u32(c_rimage_c->samp.index), rt_ssfx_generic_temp->pTexture));
	bind_if(g_ssfxssr_combine_tex, g_ssfxssr_combine_table, "s_position", rt_Position);

	xr_delete(g_ssfxssr_gloss_tex);
	g_ssfxssr_gloss_tex = xr_new<STextureList>();
	bind_if(g_ssfxssr_gloss_tex, g_ssfxssr_gloss_table, "s_position", rt_Position);
	bind_if(g_ssfxssr_gloss_tex, g_ssfxssr_gloss_table, "s_diffuse", rt_Color);
	bind_if(g_ssfxssr_gloss_tex, g_ssfxssr_gloss_table, "s_motion_vectors", rt_MotionVectors);
	if (g_env0)
		bind_if_tex(g_ssfxssr_gloss_tex, g_ssfxssr_gloss_table, "env_s0", g_env0);
	if (g_env1)
		bind_if_tex(g_ssfxssr_gloss_tex, g_ssfxssr_gloss_table, "env_s1", g_env1);
	if (g_ssfxssr_sky0)
		bind_if_tex(g_ssfxssr_gloss_tex, g_ssfxssr_gloss_table, "sky_s0", g_ssfxssr_sky0);
	if (g_ssfxssr_sky1)
		bind_if_tex(g_ssfxssr_gloss_tex, g_ssfxssr_gloss_table, "sky_s1", g_ssfxssr_sky1);

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_ssr: ready");
	return TRUE;
}

void CRenderTarget::phase_ssfx_ssr()
{
	if (!m_ssfxssr_ready && !m_ssfxssr_failed)
	{
		m_ssfxssr_ready = ssfxssr_init();
		if (!m_ssfxssr_ready)
		{
			m_ssfxssr_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_ssr: setup failed, SSFX SSR disabled");
		}
	}
	if (!m_ssfxssr_ready)
		return;

	//	R4's scale for this arm, clamped as R4 clamps it. Armed unconditionally:
	//	at the shipped default of 1 the override is the device extent and changes
	//	nothing, which is why no branch guards it.
	const float ScaleFactor = std::min(std::max(ps_ssfx_ssr.x, 1.0f), 2.0f);
	const float scale_X = float(Device.dwWidth) / ScaleFactor;
	const float scale_Y = float(Device.dwHeight) / ScaleFactor;

	RCache.set_VS(g_ssfxssr_gloss_vs);

	//	GLOSS - R4's FIRST step, fed to the build and combine passes below as
	//	"s_gloss_data".
	r5_set_single_RT(rt_ssfx_temp3->pRT, nullptr);
	r5_open_overwrite(rt_ssfx_temp3, "ssfx_ssr gloss");
	r5_set_pass(g_ssfxssr_gloss_state, g_ssfxssr_gloss_ps, "r5_ssfx_ssr_gloss", &g_ssfxssr_gloss_table,
	            g_ssfxssr_gloss_tex);
	RCache.set_c("ssfx_ssr_2", ps_ssfx_ssr_2);
	RCache.set_c("ssfx_is_underground", float(ps_ssfx_is_underground), 0.f, 0.f, 0.f);
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));

	//	Build. R4 rasterizes this and both blurs at 1/scale when the console var
	//	exceeds 1, restoring full resolution only for combine.
	RCache.set_VS(g_ssfxssr_build_vs);
	r5_set_single_RT(rt_ssfx->pRT, nullptr);
	//	ScaleFactor == 1 only, as for AO's build.
	r5_open_overwrite(rt_ssfx, "ssfx_ssr build", ScaleFactor == 1.0f, scale_X, scale_Y);
	r5_set_pass(g_ssfxssr_build_state, g_ssfxssr_build_ps, "r5_ssfx_ssr", &g_ssfxssr_build_table,
	            g_ssfxssr_build_tex);
	RCache.set_ViewportSizeOverride(scale_X, scale_Y);
	RCache.set_c("ssr_setup", 1.f, ps_ssfx_ssr.y, ps_ssfx_ssr.z, ps_ssfx_ssr.w);
	RCache.set_c("m_current", Device.mProject);
	{
		//	R4's Matrix_previous.mul(m_saved_viewproj, Device.mInvView) -
		//	the mblur recipe, same as phase_ssfx_ao's own "m_previous"
		//	(this file, AO section).
		Fmatrix m_previous_ssr;
		m_previous_ssr.mul(RImplementation.m_prev_full, Device.mInvView);
		RCache.set_c("m_previous", m_previous_ssr);
	}
	RCache.set_c("cam_pos", ::Random.randF(-1.f, 1.f), ::Random.randF(-1.f, 1.f), 0.f, 0.f);
	//	R4's build quad: full device positions, coordinate range pre-divided by
	//	the scale factor the shrunk viewport rasterizes at.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f / ScaleFactor, 1.f / ScaleFactor), color_rgba(0, 0, 0, 255));

	//	Save this frame's raw SSR into the persistent reflection history for
	//	next frame's temporal blend - R4's CopyResource(rt_ssfx_ssr<- rt_ssfx).
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	//	R4 does this as a resource copy, which no viewport clips. R5's stand-in is
	//	a real draw, so the reduced viewport must be lifted for it and restored
	//	immediately: the blurs below still need it.
	if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_ssfx)
	{
		RCache.reset_ViewportSizeOverride();
		if (!r5_ssfx_copy_direct(rt_ssfx, rt_ssfx_ssr))
		{
			r5_set_single_RT(rt_ssfx_ssr->pRT, nullptr);
			r5_open_overwrite(rt_ssfx_ssr, "ssfx_ssr history save");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
			            g_ssfx_copy_tex_from_ssfx);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
		RCache.set_ViewportSizeOverride(scale_X, scale_Y);
	}

	//	Blur phase 1/2: rt_ssfx -> rt_ssfx_temp -> rt_ssfx_temp2. Both hold the
	//	build's reduced viewport and carry its pre-divided coordinate range: this
	//	body samples the build's output with a RAW coordinate and no compensating
	//	scale, so the range has to arrive from the vertex data, exactly as R4
	//	supplies it. blur_params.zw is the unscaled buffer size on both phases.
	RCache.set_VS(g_ssfxssr_blur_vs);
	r5_set_single_RT(rt_ssfx_temp->pRT, nullptr);
	//	Both blurs hold the build's reduced viewport: whole-target only at scale 1.
	r5_open_overwrite(rt_ssfx_temp, "ssfx_ssr blur 1", ScaleFactor == 1.0f);
	r5_set_pass(g_ssfxssr_blur_state, g_ssfxssr_blur_ps, "r5_ssfx_ssr_blur", &g_ssfxssr_blur_table,
	            g_ssfxssr_blur_tex_from_ssfx);
	RCache.set_c("blur_params", 1.f, 0.f, float(Device.dwWidth), float(Device.dwHeight));
	RCache.set_c("ssr_setup", 1.f, ps_ssfx_ssr.y, ps_ssfx_ssr.z, ps_ssfx_ssr.w);
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f / ScaleFactor, 1.f / ScaleFactor), color_rgba(0, 0, 0, 255));

	r5_set_single_RT(rt_ssfx_temp2->pRT, nullptr);
	r5_open_overwrite(rt_ssfx_temp2, "ssfx_ssr blur 2", ScaleFactor == 1.0f);
	r5_set_pass(g_ssfxssr_blur_state, g_ssfxssr_blur_ps, "r5_ssfx_ssr_blur", &g_ssfxssr_blur_table,
	            g_ssfxssr_blur_tex_from_temp);
	RCache.set_c("blur_params", 0.f, 1.f, float(Device.dwWidth), float(Device.dwHeight));
	RCache.set_c("ssr_setup", 1.f, ps_ssfx_ssr.y, ps_ssfx_ssr.z, ps_ssfx_ssr.w);
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f / ScaleFactor, 1.f / ScaleFactor), color_rgba(0, 0, 0, 255));

	//	Combine (E[3], rendertarget_phase_blur.cpp) - writes rt_scene (R4's
	//	rt_Generic_0) directly, the SAME target the forward pass immediately
	//	after this call binds next. R4 restores the full viewport before
	//	combine, which writes the full frame.
	RCache.reset_ViewportSizeOverride();
	RCache.set_VS(g_ssfxssr_combine_vs);
	r5_set_single_RT(rt_scene->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_ssr combine", 0.f);
	r5_set_pass(g_ssfxssr_combine_state, g_ssfxssr_combine_ps, "r5_ssfx_ssr_combine", &g_ssfxssr_combine_table,
	            g_ssfxssr_combine_tex);
	RCache.set_c("ssr_setup", 1.f, ps_ssfx_ssr.y, ps_ssfx_ssr.z, ps_ssfx_ssr.w);
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
}

//////////////////////////////////////////////////////////////////////////
//	R4's screen-space directional-shadow arm. Gated on the SSS option and its
//	own quality value at the r5.cpp call site, R4's own condition. R4's OTHER
//	SSS arm, the local-light producer, lands in its own section immediately
//	after this one's functions - see that section's header and
//	phase_ssfx_sss_ext's own declaration for the seam.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxsss_build_ps = VK_NULL_HANDLE;
static SVS* g_ssfxsss_build_vs = nullptr;
static VkShaderModule g_ssfxsss_blur_ps = VK_NULL_HANDLE;
static SVS* g_ssfxsss_blur_vs = nullptr;
static vkState* g_ssfxsss_build_state = nullptr;
static vkState* g_ssfxsss_blur_state = nullptr;
static R_constant_table g_ssfxsss_build_table;
static R_constant_table g_ssfxsss_blur_table;
static STextureList* g_ssfxsss_build_tex = nullptr;
static STextureList* g_ssfxsss_blur_tex_from_ssfx = nullptr;
static STextureList* g_ssfxsss_blur_tex_from_temp = nullptr;

static void r5_ssfxsss_shutdown()
{
	r5_destroy_module(g_ssfxsss_build_ps);
	g_ssfxsss_build_vs = nullptr;
	r5_destroy_module(g_ssfxsss_blur_ps);
	g_ssfxsss_blur_vs = nullptr;
	g_ssfxsss_build_table.clear();
	g_ssfxsss_blur_table.clear();
	xr_delete(g_ssfxsss_build_tex);
	xr_delete(g_ssfxsss_blur_tex_from_ssfx);
	xr_delete(g_ssfxsss_blur_tex_from_temp);
	r5_release_state(g_ssfxsss_build_state);
	r5_release_state(g_ssfxsss_blur_state);
}

BOOL CRenderTarget::ssfxsss_init()
{
	if (!rt_ssfx_sss || !rt_ssfx || !rt_ssfx_temp || !rt_ssfx_temp2)
		return FALSE;
	if (!r5_ssfx_jitter_ensure())
		return FALSE;

	//	Build - r3\ssfx_sss.ps (E[0], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_sss", "r5_ssfx_sss", g_ssfxsss_build_table, g_ssfxsss_build_ps, g_ssfxsss_build_vs))
		return FALSE;
	if (!r5_ssfx_ao_il_state(g_ssfxsss_build_table, "smp_nofilter", g_ssfxsss_build_state))
		return FALSE;

	//	Blur - r3\ssfx_sss_blur.ps, ONE shader, reused twice (E[1]/E[2],
	//	blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_sss_blur", "r5_ssfx_sss_blur", g_ssfxsss_blur_table, g_ssfxsss_blur_ps, g_ssfxsss_blur_vs))
		return FALSE;
	if (!r5_ssfx_ao_il_state(g_ssfxsss_blur_table, "smp_nofilter", g_ssfxsss_blur_state))
		return FALSE;

	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};

	R_constant* c_pos = g_ssfxsss_build_table.get("s_position");
	if (!c_pos)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_sss: 's_position' missing from ssfx_sss reflection");
		return FALSE;
	}
	xr_delete(g_ssfxsss_build_tex);
	g_ssfxsss_build_tex = xr_new<STextureList>();
	g_ssfxsss_build_tex->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxsss_build_tex, g_ssfxsss_build_table, "s_motion_vectors", rt_MotionVectors);
	bind_if(g_ssfxsss_build_tex, g_ssfxsss_build_table, "sss_image", rt_ssfx_sss);
	bind_if(g_ssfxsss_build_tex, g_ssfxsss_build_table, "s_prev_pos", rt_ssfx_prevPos);
	if (const R_constant* J = g_ssfxsss_build_table.get("jitter0"))
		g_ssfxsss_build_tex->push_back(std::make_pair(u32(J->samp.index), g_ssfx_jitter));

	R_constant* c_img = g_ssfxsss_blur_table.get("sss_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_sss: 'sss_image' missing from ssfx_sss_blur reflection");
		return FALSE;
	}
	xr_delete(g_ssfxsss_blur_tex_from_ssfx);
	xr_delete(g_ssfxsss_blur_tex_from_temp);
	g_ssfxsss_blur_tex_from_ssfx = xr_new<STextureList>();
	g_ssfxsss_blur_tex_from_ssfx->push_back(std::make_pair(u32(c_img->samp.index), rt_ssfx->pTexture));
	g_ssfxsss_blur_tex_from_temp = xr_new<STextureList>();
	g_ssfxsss_blur_tex_from_temp->push_back(std::make_pair(u32(c_img->samp.index), rt_ssfx_temp->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_sss: ready");
	return TRUE;
}

BOOL CRenderTarget::phase_ssfx_sss()
{
	if (!m_ssfxsss_ready && !m_ssfxsss_failed)
	{
		m_ssfxsss_ready = ssfxsss_init();
		if (!m_ssfxsss_ready)
		{
			m_ssfxsss_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_sss: setup failed, SSFX SSS disabled");
		}
	}
	if (!m_ssfxsss_ready)
		return FALSE;

	RCache.set_VS(g_ssfxsss_build_vs);

	//	Build (E[0], rendertarget_phase_blur.cpp).
	r5_set_single_RT(rt_ssfx->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_sss build", 0.f);
	r5_set_pass(g_ssfxsss_build_state, g_ssfxsss_build_ps, "r5_ssfx_sss", &g_ssfxsss_build_table,
	            g_ssfxsss_build_tex);
	RCache.set_c("m_current", Device.mProject);
	{
		//	Same mblur/AO/SSR recipe - see phase_ssfx_ao's own "m_previous"
		//	comment.
		Fmatrix m_previous_sss;
		m_previous_sss.mul(RImplementation.m_prev_full, Device.mInvView);
		RCache.set_c("m_previous", m_previous_sss);
	}
	RCache.set_c("ssfx_sss", ps_ssfx_sss);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	//	Blur phase 1/2 (E[1]/E[2], rendertarget_phase_blur.cpp): rt_ssfx ->
	//	rt_ssfx_temp -> rt_ssfx_temp2, R4's exact blur_setup sequence
	//	(blur_setup=(0,1,0,0) then (1,0,2,0) - the third component selects
	//	which base_image channel the shader blurs).
	r5_set_single_RT(rt_ssfx_temp->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_sss blur 1", 0.f);
	RCache.set_VS(g_ssfxsss_blur_vs);
	r5_set_pass(g_ssfxsss_blur_state, g_ssfxsss_blur_ps, "r5_ssfx_sss_blur", &g_ssfxsss_blur_table,
	            g_ssfxsss_blur_tex_from_ssfx);
	RCache.set_c("blur_setup", 0.f, 1.f, 0.f, 0.f);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	r5_set_single_RT(rt_ssfx_temp2->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_sss blur 2", 0.f);
	RCache.set_VS(g_ssfxsss_blur_vs);
	r5_set_pass(g_ssfxsss_blur_state, g_ssfxsss_blur_ps, "r5_ssfx_sss_blur", &g_ssfxsss_blur_table,
	            g_ssfxsss_blur_tex_from_temp);
	RCache.set_c("blur_setup", 1.f, 0.f, 2.f, 0.f);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	//	Save this frame's blurred SSS into the persistent history for next
	//	frame's temporal blend - R4's CopyResource(rt_ssfx_sss<-rt_ssfx_temp2).
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_temp2)
	{
		if (!r5_ssfx_copy_direct(rt_ssfx_temp2, rt_ssfx_sss))
		{
			r5_set_single_RT(rt_ssfx_sss->pRT, nullptr);
			r5_open_overwrite(rt_ssfx_sss, "ssfx_sss history save");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
			            g_ssfx_copy_tex_from_temp2);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
	}

	return TRUE;
}

//	R4's "else clear buffer" branch - see this method's own header declaration.
void CRenderTarget::ssfx_sss_clear()
{
	if (!rt_ssfx_sss)
		return;
	r5_set_single_RT(rt_ssfx_sss->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_sss clear", 1.f, 1.f, 1.f, 1.f);
	RCache.set_RT_apply();
}

//////////////////////////////////////////////////////////////////////////
//	The local-light SSFX shadow producer. Gated on the SSS option and its own
//	quality value at the r5.cpp call site, R4's own condition.
//
//	R4 tracks its eight per-light slot occupants on the shared light class and
//	dedups a shadowed point light's six faces back to one slot. This renderer
//	has neither seam - its light class already represents a point light's six
//	faces as one instance - so the occupant table here is a static side table
//	keyed by light pointer. It is re-validated against the live light list's
//	CURRENT membership on every call, by pointer VALUE and never by
//	dereference, so a light destroyed since it was assigned a slot is dropped
//	without touching freed memory. R4's two cached distance fields collapse to
//	one fresh camera distance computed per call: there is nowhere to cache
//	them here, and a fresh read is never stale where a cached one could be.
//	R4's sort comparator is not a strict weak ordering, which is undefined
//	behaviour to sort with, so the sort below ports its INTENT - priority
//	first, distance as the tiebreaker - with a valid comparator instead.
//
//	Writes the buffer the local-light accumulation bodies sample. The consumer
//	side is wired: accum_init binds this target to their reflections and
//	phase_accumulate uploads each light's slot by name.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxsssext_build_ps = VK_NULL_HANDLE;
static SVS* g_ssfxsssext_build_vs = nullptr;
static VkShaderModule g_ssfxsssext_combine_ps = VK_NULL_HANDLE;
static SVS* g_ssfxsssext_combine_vs = nullptr;
static vkState* g_ssfxsssext_build_state = nullptr;
static vkState* g_ssfxsssext_combine_state = nullptr;
static R_constant_table g_ssfxsssext_build_table;
static R_constant_table g_ssfxsssext_combine_table;
static STextureList* g_ssfxsssext_build_tex_ext = nullptr;
static STextureList* g_ssfxsssext_build_tex_ext2 = nullptr;
static STextureList* g_ssfxsssext_combine_tex = nullptr;

//	Eight-slot occupant table - see this section's own header comment for
//	why this lives here rather than on CLight_R5. Latency mirrors R4's
//	sss_remove_latency (>5 frames past disqualification before the slot
//	is actually freed, the "eliminate flicker" grace period); frame
//	mirrors R4's sss_currentframe (re-evaluate slot admission only every
//	other frame).
static CLight_R5* g_ssfxsssext_slot[8] = {};
static u8 g_ssfxsssext_latency[8] = {};
static u32 g_ssfxsssext_frame = 0;

struct SSSExtCandidate
{
	CLight_R5* light;
	float distance;
	s8 priority;
};

//	See this section's own header comment for why this is not R4's
//	SortLights verbatim.
static bool r5_ssfxsssext_sort(const SSSExtCandidate& a, const SSSExtCandidate& b)
{
	if (a.priority != b.priority)
		return a.priority < b.priority;
	return a.distance < b.distance;
}

static void r5_ssfxsssext_shutdown()
{
	r5_destroy_module(g_ssfxsssext_build_ps);
	g_ssfxsssext_build_vs = nullptr;
	r5_destroy_module(g_ssfxsssext_combine_ps);
	g_ssfxsssext_combine_vs = nullptr;
	g_ssfxsssext_build_table.clear();
	g_ssfxsssext_combine_table.clear();
	xr_delete(g_ssfxsssext_build_tex_ext);
	xr_delete(g_ssfxsssext_build_tex_ext2);
	xr_delete(g_ssfxsssext_combine_tex);
	r5_release_state(g_ssfxsssext_build_state);
	r5_release_state(g_ssfxsssext_combine_state);
	for (int slot = 0; slot < 8; slot++)
	{
		g_ssfxsssext_slot[slot] = nullptr;
		g_ssfxsssext_latency[slot] = 0;
	}
	g_ssfxsssext_frame = 0;
}

BOOL CRenderTarget::ssfxsssext_init()
{
	if (!rt_ssfx_sss_ext || !rt_ssfx_sss_ext2 || !rt_ssfx_sss_tmp)
		return FALSE;
	if (!r5_ssfx_jitter_ensure())
		return FALSE;

	//	Missing-asset preflight: local-light SSS is optional GAMMA content,
	//	absent on a vanilla/stock install far more often than it is actually
	//	broken. Checked directly (same probe shape as r5_stubs.cpp's own
	//	o.ssfx_sss install check) so an absent corpus returns FALSE silently
	//	here - phase_ssfx_sss_ext's own catch is then the ONLY log an absent
	//	install produces (one-time DedicatedOnly, this pass's contract), rather
	//	than also falling through into r5_pp_corpus_compile's generic "%s.ps
	//	not in this install" MainAndDedicated path every OTHER corpus stage in
	//	this file uses (appropriate there because those stages have no install-
	//	optional distinction to make; this one does, and pp_stage_init still
	//	runs and still logs MainAndDedicated below for a genuine
	//	compile/reflection failure on a corpus that DOES exist - that case is a
	//	real bug, not an absence, and stays loud).
	string_path ssfxsssext_fn;
	if (!FS.exist(ssfxsssext_fn, "$game_shaders$", "r3\\ssfx_sss_ext", ".ps") ||
	    !FS.exist(ssfxsssext_fn, "$game_shaders$", "r3\\ssfx_sss_ext_combine", ".ps"))
		return FALSE;
	//	Build - r3\ssfx_sss_ext.ps (E[0]/E[1], blender_blur.cpp - same pass
	//	name/shader for both elements, only the "sss_image" texture and the
	//	"id_offset" constant differ between them).
	if (!pp_stage_init("stub_screen_space", "ssfx_sss_ext", "r5_ssfx_sss_ext", g_ssfxsssext_build_table, g_ssfxsssext_build_ps, g_ssfxsssext_build_vs))
		return FALSE;
	if (!r5_ssfx_ao_il_state(g_ssfxsssext_build_table, "smp_nofilter", g_ssfxsssext_build_state))
		return FALSE;

	//	Combine - r3\ssfx_sss_ext_combine.ps (E[2], blender_blur.cpp). No
	//	smp_jitter on this element (R4 declares only smp_nofilter/smp_linear
	//	here) - plain fixed-function state, not the AO/IL/SSS jitter variant
	//	the build stage above needs.
	if (!pp_stage_init("stub_screen_space", "ssfx_sss_ext_combine", "r5_ssfx_sss_ext_combine", g_ssfxsssext_combine_table, g_ssfxsssext_combine_ps, g_ssfxsssext_combine_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxsssext_combine_table, "smp_nofilter", g_ssfxsssext_combine_state))
		return FALSE;

	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};

	R_constant* c_pos = g_ssfxsssext_build_table.get("s_position");
	if (!c_pos)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_sss_ext: 's_position' missing from ssfx_sss_ext reflection");
		return FALSE;
	}
	//	The per-light payload this producer exists to deliver - a build shader
	//	missing either would still draw (and still copy out a history frame),
	//	just with every light's contribution silently dropped. Required, not
	//	bind_if: that is "runs but wrong", not the logged no-op this port's
	//	guard is for.
	if (!g_ssfxsssext_build_table.get("lights_data") || !g_ssfxsssext_build_table.get("id_offset"))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_sss_ext: 'lights_data'/'id_offset' missing from ssfx_sss_ext reflection");
		return FALSE;
	}
	xr_delete(g_ssfxsssext_build_tex_ext);
	xr_delete(g_ssfxsssext_build_tex_ext2);
	g_ssfxsssext_build_tex_ext = xr_new<STextureList>();
	g_ssfxsssext_build_tex_ext->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxsssext_build_tex_ext, g_ssfxsssext_build_table, "s_motion_vectors", rt_MotionVectors);
	bind_if(g_ssfxsssext_build_tex_ext, g_ssfxsssext_build_table, "sss_image", rt_ssfx_sss_ext);
	bind_if(g_ssfxsssext_build_tex_ext, g_ssfxsssext_build_table, "s_prev_pos", rt_ssfx_prevPos);
	if (const R_constant* J = g_ssfxsssext_build_table.get("jitter0"))
		g_ssfxsssext_build_tex_ext->push_back(std::make_pair(u32(J->samp.index), g_ssfx_jitter));

	g_ssfxsssext_build_tex_ext2 = xr_new<STextureList>();
	g_ssfxsssext_build_tex_ext2->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxsssext_build_tex_ext2, g_ssfxsssext_build_table, "s_motion_vectors", rt_MotionVectors);
	bind_if(g_ssfxsssext_build_tex_ext2, g_ssfxsssext_build_table, "sss_image", rt_ssfx_sss_ext2);
	bind_if(g_ssfxsssext_build_tex_ext2, g_ssfxsssext_build_table, "s_prev_pos", rt_ssfx_prevPos);
	if (const R_constant* J = g_ssfxsssext_build_table.get("jitter0"))
		g_ssfxsssext_build_tex_ext2->push_back(std::make_pair(u32(J->samp.index), g_ssfx_jitter));

	//	Both halves of the combine are required - a combine element missing
	//	either input would still draw with the other silently treated as absent
	//	(this file's usual "unbound optional slot reads transparent black"
	//	idiom), producing a wrong-looking mask instead of the clean logged no-
	//	op this port's guard asks for.
	R_constant* c_img1 = g_ssfxsssext_combine_table.get("sss_image_1");
	R_constant* c_img2 = g_ssfxsssext_combine_table.get("sss_image_2");
	if (!c_img1 || !c_img2)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_sss_ext: 'sss_image_1'/'sss_image_2' missing from ssfx_sss_ext_combine reflection");
		return FALSE;
	}
	xr_delete(g_ssfxsssext_combine_tex);
	g_ssfxsssext_combine_tex = xr_new<STextureList>();
	g_ssfxsssext_combine_tex->push_back(std::make_pair(u32(c_img1->samp.index), rt_ssfx_sss_ext->pTexture));
	g_ssfxsssext_combine_tex->push_back(std::make_pair(u32(c_img2->samp.index), rt_ssfx_sss_ext2->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_sss_ext: ready");
	return TRUE;
}

BOOL CRenderTarget::phase_ssfx_sss_ext()
{
	if (!m_ssfxsssext_ready && !m_ssfxsssext_failed)
	{
		m_ssfxsssext_ready = ssfxsssext_init();
		if (!m_ssfxsssext_ready)
		{
			m_ssfxsssext_failed = TRUE;
			//	Missing-asset guard (this pass's contract): degrade to a logged
			//	no-op, never a crash - rt_ssfx_sss_tmp simply keeps whatever it
			//	last held (or its create-time zero seed) and the caller's
			//	return value tells the r5.cpp call site not to expect a fresh
			//	mask this frame.
			VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_sss_ext: setup failed, local-light SSS stays idle");
		}
	}
	if (!m_ssfxsssext_ready)
		return FALSE;

	//	Slot admission/eviction - R4's LightSlot[8] reconciliation loop,
	//	adapted per this section's own header comment. Re-evaluated every other
	//	frame, R4's own sss_currentframe throttle.
	static xr_vector<SSSExtCandidate> candidates;
	//	C2-1 census: considered/candidates/admitted are populated here,
	//	refreshed only on a check_membership walk (this throttle's own
	//	comment) so the printed numbers reflect the last real evaluation
	//	rather than a reset every idle frame. "considered" and "candidates"
	//	are DELIBERATELY different populations, same as the fog census
	//	(phase_accumulate) keeps n_fog_candidates separate from its dropped
	//	count: considered is every light that reached the distance compare
	//	(before the 800 m^2 cutoff below) - a denominator proving the gate
	//	fired at all - candidates is the post-cutoff survivor list this
	//	walk sorts and admits from. "admitted" counts only a NEWLY assigned
	//	free slot this walk, not every light already resident from a prior
	//	walk. Occupied count and farthest occupied/admitted-slot distance
	//	are computed fresh below, AFTER the reconciliation loop, by
	//	scanning every final non-null g_ssfxsssext_slot[] entry - grace-
	//	window-retained lights count too, not only this walk's newly-
	//	admitted subset - never against this gather loop's pre-cutoff
	//	population, which can include lights nowhere near a slot and would
	//	mislabel a farthest REJECT as a farthest occupied/admitted one.
	static u32 g_ssfxsssext_considered = 0;
	static u32 g_ssfxsssext_candidates_seen = 0;
	static u32 g_ssfxsssext_admitted = 0;
	bool check_membership = false;
	if (Device.dwFrame > g_ssfxsssext_frame)
	{
		check_membership = true;
		g_ssfxsssext_frame = Device.dwFrame + 2;

		candidates.clear();
		g_ssfxsssext_considered = 0;
		for (CLight_R5* L : RImplementation.v_all_lights)
		{
			if (!L || !L->get_active() || !L->is_shadowing())
				continue;
			const IRender_Light::LT type = L->get_type();
			if (type != IRender_Light::POINT && type != IRender_Light::SPOT)
				continue;
			if (L->get_range() <= 1.5f)
				continue;
			//	R4's light::distance is SQUARED, metered from the light's
			//	registration-sphere centre (light::get_LOD()), and that is
			//	what both the 800 admission test and SortLights' distance
			//	compare read - not the linear raw-position distance R4 keeps
			//	separately as distance_lpos for the range-relative priority
			//	test just below.
			Fvector sss_sphere_P;
			float sss_sphere_R;
			L->registration_sphere(sss_sphere_P, sss_sphere_R);
			++g_ssfxsssext_considered;
			const float dist_sq = Device.vCameraPosition.distance_to_sqr(sss_sphere_P);
			if (dist_sq >= 800.f)
				continue;
			const float dist = Device.vCameraPosition.distance_to(L->get_position());
			SSSExtCandidate c;
			c.light = L;
			c.distance = dist_sq;
			c.priority = (dist <= L->get_range()) ? 0 : 1;
			candidates.push_back(c);
		}
		std::sort(candidates.begin(), candidates.end(), r5_ssfxsssext_sort);
		g_ssfxsssext_candidates_seen = u32(candidates.size());
		g_ssfxsssext_admitted = 0;

		for (const SSSExtCandidate& c : candidates)
		{
			bool add = true;
			int free_slot = -1;
			for (int slot = 0; slot < 8; slot++)
			{
				if (g_ssfxsssext_slot[slot])
				{
					if (g_ssfxsssext_slot[slot] == c.light)
					{
						add = false;
						break;
					}
				}
				else if (free_slot < 0)
					free_slot = slot;
			}
			if (add && free_slot >= 0)
			{
				g_ssfxsssext_slot[free_slot] = c.light;
				g_ssfxsssext_latency[free_slot] = 0;
				++g_ssfxsssext_admitted;
			}
		}
	}

	Fvector4 lights_arr[8];
	for (int slot = 0; slot < 8; slot++)
		lights_arr[slot].set(0.f, 0.f, 0.f, 0.f);

	for (int slot = 0; slot < 8; slot++)
	{
		CLight_R5* L = g_ssfxsssext_slot[slot];
		if (!L)
			continue;

		//	Liveness check BEFORE any dereference - a light destroyed
		//	since it was assigned this slot is dropped by pointer-value
		//	comparison alone, never read. O(lights) per occupied slot,
		//	at most 8 slots: bounded, negligible next to the frame's own
		//	light-gather walk above.
		bool live = false;
		for (CLight_R5* candidate_live : RImplementation.v_all_lights)
		{
			if (candidate_live == L)
			{
				live = true;
				break;
			}
		}
		if (!live)
		{
			g_ssfxsssext_slot[slot] = nullptr;
			g_ssfxsssext_latency[slot] = 0;
			continue;
		}

		bool remove;
		if (check_membership)
		{
			remove = true;
			for (const SSSExtCandidate& c : candidates)
			{
				if (c.light == L)
				{
					remove = false;
					break;
				}
			}
		}
		else
			remove = false;

		const float dist = Device.vCameraPosition.distance_to(L->get_position());
		if (dist > L->get_range() * 2.0f)
			remove = true;

		if (!L->get_active() || remove)
		{
			g_ssfxsssext_latency[slot]++;
			if (!L->get_active() || g_ssfxsssext_latency[slot] > 5)
			{
				g_ssfxsssext_slot[slot] = nullptr;
				g_ssfxsssext_latency[slot] = 0;
			}
			//	Lights_arr[slot] stays zeroed - R4's own behaviour while a slot
			//	is inside its removal grace window (own header comment,
			//	"eliminate flicker").
		}
		else
		{
			g_ssfxsssext_latency[slot] = 0;
			Fvector l_pos;
			Device.mView.transform_tiny(l_pos, L->get_position());
			//	R4's MaxAtte reads LightSlot[slot]->distance - the same
			//	squared, sphere-metered quantity the admission test above
			//	uses (refreshed there by get_LOD() elsewhere in R4's frame;
			//	R5 has no such member, so recompute it directly). It is a
			//	different quantity from the linear raw-position `dist`
			//	above (R4's distance_lpos), which only the range-relative
			//	Atte term below reads.
			Fvector sss_slot_sphere_P;
			float sss_slot_sphere_R;
			L->registration_sphere(sss_slot_sphere_P, sss_slot_sphere_R);
			const float dist_sq = Device.vCameraPosition.distance_to_sqr(sss_slot_sphere_P);
			const float max_atte = 1.f - clampr((dist_sq - 780.f) / -100.f, 0.f, 1.f);
			const float atte = 1.f - clampr((dist - L->get_range() * 1.9f) / -(L->get_range() / 2.0f), 0.f, 1.f);
			lights_arr[slot].set(l_pos.x, l_pos.y, l_pos.z, std::max(max_atte, atte));
		}
	}

	//	C2-1 census (this function's own declaration comment for
	//	considered/candidates/admitted): occupied and farthest are BOTH
	//	computed here, fresh, directly against the final g_ssfxsssext_slot[]
	//	state AFTER the reconciliation loop above - not against the gather
	//	loop's pre-cutoff population - so "farthest" answers "how far out
	//	is this walk's admission radius actually placing an occupied SSS-
	//	ext slot", the number the ~28x radius-change census exists to
	//	prove, never a farthest REJECT mislabelled as a farthest ADMISSION.
	//	Same registration-sphere metric the admission gate itself compares
	//	against (this function's own citation above), converted to metres.
	if (check_membership)
	{
		u32 occupied = 0;
		float farthest_occupied_sq = -1.f;
		for (int slot = 0; slot < 8; slot++)
		{
			CLight_R5* L = g_ssfxsssext_slot[slot];
			if (!L)
				continue;
			++occupied;
			Fvector occ_sphere_P;
			float occ_sphere_R;
			L->registration_sphere(occ_sphere_P, occ_sphere_R);
			const float occ_dist_sq = Device.vCameraPosition.distance_to_sqr(occ_sphere_P);
			if (occ_dist_sq > farthest_occupied_sq)
				farthest_occupied_sq = occ_dist_sq;
		}
		string32 farthest_txt;
		if (farthest_occupied_sq < 0.f)
			xr_strcpy(farthest_txt, "n/a");
		else
			xr_sprintf(farthest_txt, sizeof(farthest_txt), "%.1fm", _sqrt(farthest_occupied_sq));
		VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_sss_ext admission: %u considered, %u within 28.3m (candidates), %u newly admitted | %u/8 occupied | farthest occupied %s",
		    g_ssfxsssext_considered, g_ssfxsssext_candidates_seen, g_ssfxsssext_admitted,
		    occupied, farthest_txt);
	}

	RCache.set_VS(g_ssfxsssext_build_vs);

	//	Build slot 0 (E[0], rendertarget_phase_blur.cpp): writes
	//	rt_ssfx_sss_tmp, reading last frame's rt_ssfx_sss_ext for temporal
	//	continuity (same mblur/AO/SSR/SSS "m_previous" recipe as
	//	phase_ssfx_sss above).
	r5_set_single_RT(rt_ssfx_sss_tmp->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_sss_ext build 0", 0.f);
	r5_set_pass(g_ssfxsssext_build_state, g_ssfxsssext_build_ps, "r5_ssfx_sss_ext", &g_ssfxsssext_build_table,
	            g_ssfxsssext_build_tex_ext);
	RCache.set_c("m_current", Device.mProject);
	{
		Fmatrix m_previous_sssext;
		m_previous_sssext.mul(RImplementation.m_prev_full, Device.mInvView);
		RCache.set_c("m_previous", m_previous_sssext);
	}
	RCache.set_c("ssfx_sss", ps_ssfx_sss);
	RCache.set_c("id_offset", 0);
	for (int slot = 0; slot < 8; slot++)
		RCache.set_ca("lights_data", slot, lights_arr[slot]);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	//	Save slot 0 into its persistent history - R4's
	//	CopyResource(rt_ssfx_sss_ext<-rt_ssfx_sss_tmp).
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_ssfx_sss_tmp)
	{
		if (!r5_ssfx_copy_direct(rt_ssfx_sss_tmp, rt_ssfx_sss_ext))
		{
			r5_set_single_RT(rt_ssfx_sss_ext->pRT, nullptr);
			r5_open_overwrite(rt_ssfx_sss_ext, "ssfx_sss_ext history save 0");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
			            g_ssfx_copy_tex_from_ssfx_sss_tmp);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
	}

	//	Build slot 1 (E[1], rendertarget_phase_blur.cpp): same shader,
	//	id_offset=1, reading/writing the ext2 pair instead.
	r5_set_single_RT(rt_ssfx_sss_tmp->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_sss_ext build 1", 0.f);
	RCache.set_VS(g_ssfxsssext_build_vs);
	r5_set_pass(g_ssfxsssext_build_state, g_ssfxsssext_build_ps, "r5_ssfx_sss_ext", &g_ssfxsssext_build_table,
	            g_ssfxsssext_build_tex_ext2);
	RCache.set_c("m_current", Device.mProject);
	{
		Fmatrix m_previous_sssext;
		m_previous_sssext.mul(RImplementation.m_prev_full, Device.mInvView);
		RCache.set_c("m_previous", m_previous_sssext);
	}
	RCache.set_c("ssfx_sss", ps_ssfx_sss);
	RCache.set_c("id_offset", 1);
	for (int slot = 0; slot < 8; slot++)
		RCache.set_ca("lights_data", slot, lights_arr[slot]);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_ssfx_sss_tmp)
	{
		if (!r5_ssfx_copy_direct(rt_ssfx_sss_tmp, rt_ssfx_sss_ext2))
		{
			r5_set_single_RT(rt_ssfx_sss_ext2->pRT, nullptr);
			r5_open_overwrite(rt_ssfx_sss_ext2, "ssfx_sss_ext history save 1");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
			            g_ssfx_copy_tex_from_ssfx_sss_tmp);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
	}

	//	Combine (E[2], rendertarget_phase_blur.cpp): reads the two just-saved
	//	histories, writes the final per-light mask back into rt_ssfx_sss_tmp -
	//	no constants, R4's own draw has none either.
	r5_set_single_RT(rt_ssfx_sss_tmp->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_sss_ext combine", 0.f);
	RCache.set_VS(g_ssfxsssext_combine_vs);
	r5_set_pass(g_ssfxsssext_combine_state, g_ssfxsssext_combine_ps, "r5_ssfx_sss_ext_combine",
	            &g_ssfxsssext_combine_table, g_ssfxsssext_combine_tex);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	return TRUE;
}

//	R4's "else clear buffer" branch - see this method's own header declaration.
void CRenderTarget::ssfx_sss_ext_clear()
{
	if (!rt_ssfx_sss_tmp)
		return;
	r5_set_single_RT(rt_ssfx_sss_tmp->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_sss_ext clear", 1.f, 1.f, 1.f, 1.f);
	RCache.set_RT_apply();
}

//////////////////////////////////////////////////////////////////////////
//	Local-light SSFX SSS consumer-side lookup: which of the eight-slot occupant
//	table's entries (g_ssfxsssext_slot, this section's own header comment) THIS
//	light currently holds, if any. phase_accumulate's own per-light constant
//	upload (this file's accum draw call sites) uses this to feed
//	g_AccumPointPS/g_AccumSpotPS's "sss_id" - R4's own light::sss_id field,
//	read verbatim by blender_light_point.cpp/ blender_light_spot.cpp's shader
//	body. A linear 8-slot scan, never a dereference of `light` (pointer-value
//	compare only, same "re-validated every call" discipline this section's own
//	header comment already documents for the table itself). Gated on the SAME
//	o.ssfx_sss/ps_ssfx_sss_quality.w>0 condition the r5.cpp call site gates
//	phase_ssfx_sss_ext on (that section's own header comment, r4_R_render.cpp):
//	whenever that condition is false, the producer never runs, so its own
//	dangling-pointer re-validation (the "re-validated every call" pass just
//	cited) never runs either - a light destroyed while the feature sits
//	disabled would otherwise leave a stale, potentially-reused-address pointer
//	sitting in g_ssfxsssext_slot[] indefinitely. Failing closed here (rather
//	than trusting a table nothing is currently maintaining) costs nothing while
//	the feature is live - phase_ssfx_sss_ext already repopulates every slot
//	from a fresh v_all_lights scan every other frame - and removes the only
//	path a freshly-allocated CLight_R5 at a reused address could inherit a
//	stranger's old slot.
//////////////////////////////////////////////////////////////////////////
static s8 r5_ssfxsssext_slot_of(CLight_R5* light)
{
	//	R__vkdebug_ssfx_mask bit 16 zeroes the CONSUMER, not just the producer
	//	skip in r5.cpp: a bare producer skip would leave accum multiplying by
	//	stale prior-frame masks from the slot table.
	if (!light || !RImplementation.o.ssfx_sss || ps_ssfx_sss_quality.w <= 0.f || (r__vkdebug_ssfx_mask & 16))
		return -1;
	for (int slot = 0; slot < 8; slot++)
		if (g_ssfxsssext_slot[slot] == light)
			return s8(slot);
	return -1;
}

//////////////////////////////////////////////////////////////////////////
//	R4's water arm - the blur and waves passes, plus the reflection-BUILD
//	half that phase_ssfx_water_ssr owns below. Both gated on the water option
//	at the r5.cpp call site, R4's own condition. See
//	phase_ssfx_water_ssr's own header declaration for the seam.
//////////////////////////////////////////////////////////////////////////

//	See phase_ssfx_water_ssr's own header declaration (r5_rendertarget.h)
//	for the full citation. Probes for r3\ssfx_water_ssr.ps independently
//	of the o.ssfx_water flag's own r3\ssfx_water.ps probe (r5_stubs.cpp)
//	- a different shader name/file - so a corpus shipping the post-
//	process trio without ssfx_water_ssr still degrades
//	cleanly (m_ssfxwaterssr_ready stays FALSE, phase_ssfx_water_ssr's
//	clear-only fallback below).
//
//	Two probes, not one, because they answer about DIFFERENT artefacts. The
//	file probe answers whether this install ships the r3\ssfx_water_ssr.ps
//	PIXEL body; the script-library probe answers whether the .s that registers
//	the shader NAME "ssfx_water_ssr" loaded. Neither implies the other, and
//	the create() below needs the .s.
//	An unknown shader name is not fatal on this backend any more:
//	CResourceManager::Create (ResourceManager.cpp) substitutes stub_default
//	under USE_VK as under USE_DX10/USE_DX11, so create() on a name the script
//	library does not carry would silently hand back the stub. That is the
//	failure the probes below exist to refuse - a wrong shader drawing without
//	any log is worse than a skipped pass.
BOOL CRenderTarget::ssfxwaterssr_init()
{
	//	Every FALSE return leaves s_ssfx_water_ssr null: that is the state
	//	phase_ssfx_water_ssr and Destroy() both read as "no override".
	if (!rt_ssfx_temp || !rt_ssfx_temp2)
	{
		s_ssfx_water_ssr.destroy();
		return FALSE;
	}

	string_path fn;
	if (!FS.exist(fn, "$game_shaders$", "r3\\ssfx_water_ssr", ".ps"))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water_ssr: r3\\ssfx_water_ssr.ps not in this install, water SSR build stays black-seeded");
		s_ssfx_water_ssr.destroy();
		return FALSE;
	}

	if (!DEV->_lua_HasShader("ssfx_water_ssr"))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water_ssr: r3\\ssfx_water_ssr.ps present but 'ssfx_water_ssr' is not in the shader script library (script failed to load), water SSR build stays black-seeded");
		s_ssfx_water_ssr.destroy();
		return FALSE;
	}

	//	r4_rendertarget.cpp: CRenderTarget::CRenderTarget creates this shader
	//	by name too, and the mesh-material
	//	shader/pipeline system (the SAME one every level water/glass/model
	//	shader already resolves through, and the one
	//	WaterEntry::e/render_scene_water already use) does the rest - no manual
	//	VS/PS/reflection wiring, unlike this file's raw post-process
	//	pp_stage_init() stages elsewhere.
	s_ssfx_water_ssr.create("ssfx_water_ssr");
	if (!s_ssfx_water_ssr._get() || !s_ssfx_water_ssr->E[0]._get() || s_ssfx_water_ssr->E[0]->passes.empty())
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water_ssr: 'ssfx_water_ssr' shader resolved no usable element");
		s_ssfx_water_ssr.destroy();
		return FALSE;
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_water_ssr: ready");
	return TRUE;
}

//	See s_ssfx_water's own header declaration (r5_rendertarget.h) for R4's
//	citation and for why this cannot run from the constructor the way
//	r4_rendertarget.cpp creates it. Probes the shader SCRIPT, not the pixel
//	shader: o.ssfx_water already answers for r3\ssfx_water.ps at the call site,
//	and it is the .s that decides whether the name "ssfx_water" resolves at
//	all.
//
//	A miss here must not reach create(): the resource manager substitutes
//	stub_default for an unknown name under USE_VK as it does under
//	USE_DX10/USE_DX11, so an unprobed miss would silently draw water with
//	the stub instead of failing loudly.
//
//	Hence two probes, not one. The file probe answers "is this install
//	shipping the script"; the library probe answers "did it LOAD". A .s that
//	exists but fails to parse is skipped during LS_Load with a Log line and no
//	shader registered, so the file probe passes and create() would substitute
//	stub_default on the first water frame. Both misses leave s_ssfx_water null,
//	which is the state render_scene_water reads as "keep each visual's own
//	element".
BOOL CRenderTarget::ssfxwater_final_init()
{
	string_path fn;
	if (!FS.exist(fn, "$game_shaders$", "r3\\ssfx_water", ".s"))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water: r3\\ssfx_water.s not in this install, final water keeps each visual's own element");
		s_ssfx_water.destroy();
		return FALSE;
	}

	if (!DEV->_lua_HasShader("ssfx_water"))
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water: r3\\ssfx_water.s present but 'ssfx_water' is not in the shader script library (script failed to load), final water keeps each visual's own element");
		s_ssfx_water.destroy();
		return FALSE;
	}

	//	R4's own line (r4_rendertarget.cpp, `s_ssfx_water.create("ssfx_water")`)
	//	- the same mesh-material shader system that resolves every per-visual
	//	water element, and the same one s_ssfx_water_ssr above goes through. No
	//	textures argument, exactly as R4 passes none: the script declares its
	//	whole texture/sampler/state set itself.
	s_ssfx_water.create("ssfx_water");
	if (!s_ssfx_water._get() || !s_ssfx_water->E[0]._get() || s_ssfx_water->E[0]->passes.empty())
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water: 'ssfx_water' shader resolved no usable element, final water keeps each visual's own element");
		s_ssfx_water.destroy();
		return FALSE;
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_water: ready");
	return TRUE;
}

//	See this method's own header declaration (r5_rendertarget.h) for the full
//	R4 citation and the world/object/material/camera-constant derivation. Owns
//	R4's shared clear + "Save Frame" copy - phase_ssfx_water_blur no longer
//	repeats either (see that function's own header comment for what moved
//	here).
BOOL CRenderTarget::phase_ssfx_water_ssr()
{
	if (!m_ssfxwaterssr_ready && !m_ssfxwaterssr_failed)
	{
		m_ssfxwaterssr_ready = ssfxwaterssr_init();
		if (!m_ssfxwaterssr_ready)
			m_ssfxwaterssr_failed = TRUE;
	}

	//	R4's own clear, always run under this function's own o.ssfx_water gate
	//	(the r5.cpp call site) regardless of whether the SSR material shader
	//	itself resolved - matches R4's own unconditional clear-before-build,
	//	and keeps rt_ssfx_temp/temp2 at the deterministic black seed the PRIOR
	//	earlier version of this port always produced when the build cannot
	//	run.
	r5_set_single_RT(rt_ssfx_temp->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_water_ssr seed temp", 0.f, 0.f, 0.f, 1.f);
	RCache.set_RT_apply();
	r5_set_single_RT(rt_ssfx_temp2->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_water_ssr seed temp2", 0.f, 0.f, 0.f, 1.f);
	RCache.set_RT_apply();

	if (m_ssfxwaterssr_ready && !RImplementation.m_water.empty())
	{
		//	R4's std::sort(mapWater), ascending by distSQ - mapWater's own
		//	sortKey. WmarkEntry's own by_distSQ_asc lambda (this file, wallmark
		//	section) is the same idiom.
		auto by_distSQ_asc = [](const CRender::WaterEntry& a, const CRender::WaterEntry& b)
		{ return a.distSQ < b.distSQ; };
		std::sort(RImplementation.m_water.begin(), RImplementation.m_water.end(), by_distSQ_asc);

		//	R4's u_setrt(rt_ssfx_temp) + set_viewport_size(w/ps_ssfx_water. x,
		//	h/ps_ssfx_water.x) - rebinding without a fresh ClearNextOpen
		//	preserves the seed just written above (LOAD, not CLEAR -
		//	vkRenderTarget.h's own one-shot-arm contract), and
		//	set_ViewportSizeOverride is this file's own shrunk-viewport-into-a-
		//	corner mechanism (phase_ssfx_ao/_il's own build passes, this file,
		//	use the identical call for the same R4 optimisation on a full-size
		//	shared scratch target).
		r5_set_single_RT(rt_ssfx_temp->pRT, nullptr);
		RCache.set_ViewportSizeOverride(float(Device.dwWidth) / ps_ssfx_water.x, float(Device.dwHeight) / ps_ssfx_water.x);

		//	R4's RCache.set_xform_world(Fidentity) before the drain - every
		//	node below also carries an identity world (WaterEntry has no per-
		//	node matrix; see this function's own header declaration for why
		//	that matches R4's own static-water push, not a gap).
		RCache.set_xform_world(Fidentity);
		for (CRender::WaterEntry& N : RImplementation.m_water)
		{
			if (!N.v)
				continue;
			RCache.set_Shader(s_ssfx_water_ssr);
			RImplementation.apply_object(nullptr);
			RImplementation.apply_lmaterial();
			RCache.set_c("cam_pos", RImplementation.m_prev_cam_pos.x, RImplementation.m_prev_cam_pos.y,
			             RImplementation.m_prev_cam_pos.z, 0.f);
			RCache.set_c("m_current", Device.mProject);
			{
				Fmatrix m_previous_wssr;
				m_previous_wssr.mul(RImplementation.m_prev_full, Device.mInvView);
				RCache.set_c("m_previous", m_previous_wssr);
			}
			N.v->Render(1.f);
		}
		RCache.reset_ViewportSizeOverride();
	}

	//	"Save Frame" - copies whatever the build above left in rt_ssfx_temp (a
	//	real reflection when it ran, the black seed otherwise) into
	//	rt_ssfx_water, R4's own persistent slot for the (out-of-scope) FINAL
	//	water material's later read.
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_temp)
	{
		if (!r5_ssfx_copy_direct(rt_ssfx_temp, rt_ssfx_water))
		{
			r5_set_single_RT(rt_ssfx_water->pRT, nullptr);
			r5_open_overwrite(rt_ssfx_water, "ssfx_water_ssr save frame");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table, g_ssfx_copy_tex_from_temp);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
	}

	return m_ssfxwaterssr_ready;
}


static VkShaderModule g_ssfxwater_blur_ps = VK_NULL_HANDLE;
static SVS* g_ssfxwater_blur_vs = nullptr;
static VkShaderModule g_ssfxwater_noblur_ps = VK_NULL_HANDLE;
static SVS* g_ssfxwater_noblur_vs = nullptr;
static VkShaderModule g_ssfxwater_waves_ps = VK_NULL_HANDLE;
static SVS* g_ssfxwater_waves_vs = nullptr;
static vkState* g_ssfxwater_blur_state = nullptr;
static vkState* g_ssfxwater_noblur_state = nullptr;
static vkState* g_ssfxwater_waves_state = nullptr;
static R_constant_table g_ssfxwater_blur_table;
static R_constant_table g_ssfxwater_noblur_table;
static R_constant_table g_ssfxwater_waves_table;
static STextureList* g_ssfxwater_blur_tex_from_temp = nullptr;
static STextureList* g_ssfxwater_blur_tex_from_temp2 = nullptr;
static STextureList* g_ssfxwater_noblur_tex = nullptr;
static STextureList* g_ssfxwater_waves_tex = nullptr;
//	R4's "fx\\water_height" - a plain registry asset, not a $user$ render
//	target.
static ref_texture g_ssfxwater_height;

static void r5_ssfxwater_shutdown()
{
	r5_destroy_module(g_ssfxwater_blur_ps);
	g_ssfxwater_blur_vs = nullptr;
	r5_destroy_module(g_ssfxwater_noblur_ps);
	g_ssfxwater_noblur_vs = nullptr;
	r5_destroy_module(g_ssfxwater_waves_ps);
	g_ssfxwater_waves_vs = nullptr;
	g_ssfxwater_blur_table.clear();
	g_ssfxwater_noblur_table.clear();
	g_ssfxwater_waves_table.clear();
	xr_delete(g_ssfxwater_blur_tex_from_temp);
	xr_delete(g_ssfxwater_blur_tex_from_temp2);
	xr_delete(g_ssfxwater_noblur_tex);
	xr_delete(g_ssfxwater_waves_tex);
	r5_release_state(g_ssfxwater_blur_state);
	r5_release_state(g_ssfxwater_noblur_state);
	r5_release_state(g_ssfxwater_waves_state);
}

BOOL CRenderTarget::ssfxwater_init()
{
	if (!rt_ssfx_water || !rt_ssfx_water_waves || !rt_ssfx_temp || !rt_ssfx_temp2)
		return FALSE;

	//	Blur - r3\ssfx_water_blur.ps, ONE shader, reused twice (E[0]/E[1],
	//	blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_water_blur", "r5_ssfx_water_blur", g_ssfxwater_blur_table, g_ssfxwater_blur_ps, g_ssfxwater_blur_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxwater_blur_table, "smp_linear", g_ssfxwater_blur_state))
		return FALSE;

	//	No blur - r3\ssfx_water_noblur.ps (E[2], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_water_noblur", "r5_ssfx_water_noblur", g_ssfxwater_noblur_table, g_ssfxwater_noblur_ps, g_ssfxwater_noblur_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxwater_noblur_table, "smp_linear", g_ssfxwater_noblur_state))
		return FALSE;

	//	Waves - r3\ssfx_water_waves.ps (E[5], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_water_waves", "r5_ssfx_water_waves", g_ssfxwater_waves_table, g_ssfxwater_waves_ps, g_ssfxwater_waves_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxwater_waves_table, "smp_linear", g_ssfxwater_waves_state))
		return FALSE;

	if (!g_ssfxwater_height)
		g_ssfxwater_height.create("fx\\water_height");

	R_constant* c_blur = g_ssfxwater_blur_table.get("water_buffer");
	if (!c_blur)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water: 'water_buffer' missing from ssfx_water_blur reflection");
		return FALSE;
	}
	xr_delete(g_ssfxwater_blur_tex_from_temp);
	xr_delete(g_ssfxwater_blur_tex_from_temp2);
	g_ssfxwater_blur_tex_from_temp = xr_new<STextureList>();
	g_ssfxwater_blur_tex_from_temp->push_back(std::make_pair(u32(c_blur->samp.index), rt_ssfx_temp->pTexture));
	g_ssfxwater_blur_tex_from_temp2 = xr_new<STextureList>();
	g_ssfxwater_blur_tex_from_temp2->push_back(std::make_pair(u32(c_blur->samp.index), rt_ssfx_temp2->pTexture));

	R_constant* c_noblur = g_ssfxwater_noblur_table.get("water_buffer");
	if (!c_noblur)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water: 'water_buffer' missing from ssfx_water_noblur reflection");
		return FALSE;
	}
	xr_delete(g_ssfxwater_noblur_tex);
	g_ssfxwater_noblur_tex = xr_new<STextureList>();
	g_ssfxwater_noblur_tex->push_back(std::make_pair(u32(c_noblur->samp.index), rt_ssfx_temp2->pTexture));

	if (g_ssfxwater_height)
	{
		R_constant* c_waves = g_ssfxwater_waves_table.get("water_waves");
		if (!c_waves)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water: 'water_waves' missing from ssfx_water_waves reflection");
			return FALSE;
		}
		xr_delete(g_ssfxwater_waves_tex);
		g_ssfxwater_waves_tex = xr_new<STextureList>();
		g_ssfxwater_waves_tex->push_back(std::make_pair(u32(c_waves->samp.index), g_ssfxwater_height));
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_water: ready");
	return TRUE;
}

//	Post-process half of the water arm - see phase_ssfx_water_ssr's own
//	header declaration (r5_rendertarget.h) for the build half and the
//	shared clear/"Save Frame" ownership split (both now live there, run
//	once ahead of blur/waves exactly as R4's own combine.cpp block runs
//	them ahead of its phase_ssfx_water_blur call). Reads whatever
//	phase_ssfx_water_ssr left in rt_ssfx_temp - a real reflection when
//	its corpus resolved, the R4-matching black seed when it did not -
//	unchanged from this function's own prior math. Returns TRUE iff it
//	ran (matching this file's own lazy-ready convention, though R4's own
//	void return has no caller that needs it - kept BOOL only for
//	consistency with this file's other lazily-compiled phases).
BOOL CRenderTarget::phase_ssfx_water_blur()
{
	if (!m_ssfxwater_ready && !m_ssfxwater_failed)
	{
		m_ssfxwater_ready = ssfxwater_init();
		if (!m_ssfxwater_ready)
		{
			m_ssfxwater_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water: setup failed, SSFX water blur disabled");
		}
	}
	if (!m_ssfxwater_ready)
		return FALSE;

	//	R4's halved viewport, held around BOTH branches below: the pass writes
	//	only a quarter of the target and the quad's coordinate range is halved to
	//	match, so the mounted body reads the same texels R4's does. The two move
	//	together - halving either one alone changes the sampled region.
	const float half_w = float(Device.dwWidth) / 2.f;
	const float half_h = float(Device.dwHeight) / 2.f;
	RCache.set_ViewportSizeOverride(half_w, half_h);
	if (ps_ssfx_water.y > 0.f)
	{
		RCache.set_VS(g_ssfxwater_blur_vs);
		r5_set_single_RT(rt_ssfx_temp2->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx_water blur 1", 0.f);
		r5_set_pass(g_ssfxwater_blur_state, g_ssfxwater_blur_ps, "r5_ssfx_water_blur", &g_ssfxwater_blur_table,
		            g_ssfxwater_blur_tex_from_temp);
		RCache.set_c("blur_setup", 1.f, 0.f, 0.f, 2.f / ps_ssfx_water.x);
		RCache.set_c("ssfx_water", ps_ssfx_water);
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(0.5f, 0.5f), color_rgba(0, 0, 0, 255));

		r5_set_single_RT(rt_ssfx_temp->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx_water blur 2", 0.f);
		r5_set_pass(g_ssfxwater_blur_state, g_ssfxwater_blur_ps, "r5_ssfx_water_blur", &g_ssfxwater_blur_table,
		            g_ssfxwater_blur_tex_from_temp2);
		RCache.set_c("blur_setup", 0.f, 1.f, 0.f, 1.f);
		RCache.set_c("ssfx_water", ps_ssfx_water);
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(0.5f, 0.5f), color_rgba(0, 0, 0, 255));
	}
	else
	{
		if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
		{
			m_ssfx_copy_ready = ssfx_copy_init();
			if (!m_ssfx_copy_ready)
				m_ssfx_copy_failed = TRUE;
		}
		//	R4 copies the resource here, which no viewport clips. R5 draws it, so
		//	the halved viewport is lifted for this blit and restored after.
		if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_temp)
		{
			RCache.reset_ViewportSizeOverride();
			if (!r5_ssfx_copy_direct(rt_ssfx_temp, rt_ssfx_temp2))
			{
				r5_set_single_RT(rt_ssfx_temp2->pRT, nullptr);
				r5_open_overwrite(rt_ssfx_temp2, "ssfx_water copy temp2<-temp");
				RCache.set_VS(g_comp_vs);
				r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
				            g_ssfx_copy_tex_from_temp);
				RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
			}
			RCache.set_ViewportSizeOverride(half_w, half_h);
		}

		RCache.set_VS(g_ssfxwater_noblur_vs);
		r5_set_single_RT(rt_ssfx_temp->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("ssfx_water noblur", 0.f);
		r5_set_pass(g_ssfxwater_noblur_state, g_ssfxwater_noblur_ps, "r5_ssfx_water_noblur",
		            &g_ssfxwater_noblur_table, g_ssfxwater_noblur_tex);
		RCache.set_c("blur_setup", 0.f, 0.f, 0.f, 2.f / ps_ssfx_water.x);
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(0.5f, 0.5f), color_rgba(0, 0, 0, 255));
	}

	//	R4 holds the halved viewport across whichever branch ran and restores it
	//	here.
	RCache.reset_ViewportSizeOverride();

	return TRUE;
}

//	Fully self-contained - see this method's own header declaration.
void CRenderTarget::phase_ssfx_water_waves()
{
	if (!m_ssfxwater_ready && !m_ssfxwater_failed)
	{
		m_ssfxwater_ready = ssfxwater_init();
		if (!m_ssfxwater_ready)
		{
			m_ssfxwater_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_water: setup failed, SSFX water waves disabled");
		}
	}
	if (!m_ssfxwater_ready || !g_ssfxwater_waves_tex)
		return;

	//	R4's own 512x512 viewport matches rt_ssfx_water_waves's own create-time
	//	size exactly - r5_set_single_RT gives the correct viewport with no
	//	extra plumbing, this file's established policy (bloom section's own
	//	header comment).
	RCache.set_VS(g_ssfxwater_waves_vs);
	r5_set_single_RT(rt_ssfx_water_waves->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_water waves", 0.f);
	r5_set_pass(g_ssfxwater_waves_state, g_ssfxwater_waves_ps, "r5_ssfx_water_waves", &g_ssfxwater_waves_table,
	            g_ssfxwater_waves_tex);
	RCache.set_c("wind_setup", g_pGamePersistent->Environment().wind_anim.w,
	             g_pGamePersistent->Environment().CurrentEnv->wind_velocity, 0.f, 0.f);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
}

//////////////////////////////////////////////////////////////////////////
//	R4's fog-scattering arm. Gated on the fog option and its own scattering
//	value at the r5.cpp call site, R4's own condition and position. Fully
//	self-contained - see phase_ssfx_fog_scattering's own header declaration.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxfog_main_ps = VK_NULL_HANDLE;
static SVS* g_ssfxfog_main_vs = nullptr;
static VkShaderModule g_ssfxfog_blur_ps = VK_NULL_HANDLE;
static SVS* g_ssfxfog_blur_vs = nullptr;
static vkState* g_ssfxfog_main_state = nullptr;
static vkState* g_ssfxfog_blur_state = nullptr;
static R_constant_table g_ssfxfog_main_table;
static R_constant_table g_ssfxfog_blur_table;
static STextureList* g_ssfxfog_main_tex = nullptr;
static STextureList* g_ssfxfog_blur_tex_from_scene = nullptr;
static STextureList* g_ssfxfog_blur_tex_from_blur4 = nullptr;

static void r5_ssfxfog_shutdown()
{
	r5_destroy_module(g_ssfxfog_main_ps);
	g_ssfxfog_main_vs = nullptr;
	r5_destroy_module(g_ssfxfog_blur_ps);
	g_ssfxfog_blur_vs = nullptr;
	g_ssfxfog_main_table.clear();
	g_ssfxfog_blur_table.clear();
	xr_delete(g_ssfxfog_main_tex);
	xr_delete(g_ssfxfog_blur_tex_from_scene);
	xr_delete(g_ssfxfog_blur_tex_from_blur4);
	r5_release_state(g_ssfxfog_main_state);
	r5_release_state(g_ssfxfog_blur_state);
}

BOOL CRenderTarget::ssfxfog_init()
{
	if (!rt_blur_2 || !rt_blur_4 || !rt_ssfx_generic_temp)
		return FALSE;

	//	Main - r3\ssfx_fog_scattering.ps (E[0], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_fog_scattering", "r5_ssfx_fog", g_ssfxfog_main_table, g_ssfxfog_main_ps, g_ssfxfog_main_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxfog_main_table, "smp_nofilter", g_ssfxfog_main_state))
		return FALSE;

	//	Blur - r3\ssfx_fog_scattering_blur.ps, ONE shader, reused twice
	//	(E[2]/E[3], blender_blur.cpp).
	if (!pp_stage_init("stub_screen_space", "ssfx_fog_scattering_blur", "r5_ssfx_fog_blur", g_ssfxfog_blur_table, g_ssfxfog_blur_ps, g_ssfxfog_blur_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxfog_blur_table, "smp_rtlinear", g_ssfxfog_blur_state))
		return FALSE;

	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};

	R_constant* c_pos = g_ssfxfog_main_table.get("s_position");
	if (!c_pos)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_fog: 's_position' missing from ssfx_fog_scattering reflection");
		return FALSE;
	}
	xr_delete(g_ssfxfog_main_tex);
	g_ssfxfog_main_tex = xr_new<STextureList>();
	g_ssfxfog_main_tex->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxfog_main_tex, g_ssfxfog_main_table, "s_image", rt_scene);
	bind_if(g_ssfxfog_main_tex, g_ssfxfog_main_table, "s_blur_2", rt_blur_2);

	R_constant* c_img = g_ssfxfog_blur_table.get("s_image");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_fog: 's_image' missing from ssfx_fog_scattering_blur reflection");
		return FALSE;
	}
	xr_delete(g_ssfxfog_blur_tex_from_scene);
	xr_delete(g_ssfxfog_blur_tex_from_blur4);
	g_ssfxfog_blur_tex_from_scene = xr_new<STextureList>();
	g_ssfxfog_blur_tex_from_scene->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
	g_ssfxfog_blur_tex_from_blur4 = xr_new<STextureList>();
	g_ssfxfog_blur_tex_from_blur4->push_back(std::make_pair(u32(c_img->samp.index), rt_blur_4->pTexture));

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_fog: ready");
	return TRUE;
}

BOOL CRenderTarget::phase_ssfx_fog_scattering()
{
	if (!m_ssfxfog_ready && !m_ssfxfog_failed)
	{
		m_ssfxfog_ready = ssfxfog_init();
		if (!m_ssfxfog_ready)
		{
			m_ssfxfog_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_fog: setup failed, SSFX fog scattering disabled");
		}
	}
	if (!m_ssfxfog_ready)
		return FALSE;

	RCache.set_VS(g_ssfxfog_blur_vs);

	//	Blur pyramid (E[2]/E[3], rendertarget_phase_blur.cpp): rt_scene ->
	//	rt_blur_4 (1/4 res) -> rt_blur_2 (1/2 res). Both targets are already
	//	correctly-sized (own r5_rendertarget.cpp create call) -
	//	r5_set_single_RT gives the right viewport with no extra plumbing, this
	//	file's established policy.
	r5_set_single_RT(rt_blur_4->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_fog blur 4", 0.f);
	r5_set_pass(g_ssfxfog_blur_state, g_ssfxfog_blur_ps, "r5_ssfx_fog_blur", &g_ssfxfog_blur_table,
	            g_ssfxfog_blur_tex_from_scene);
	RCache.set_c("blur_setup", float(rt_blur_4->dwWidth), float(rt_blur_4->dwHeight), 0.f, 0.f);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	r5_set_single_RT(rt_blur_2->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_fog blur 2", 0.f);
	r5_set_pass(g_ssfxfog_blur_state, g_ssfxfog_blur_ps, "r5_ssfx_fog_blur", &g_ssfxfog_blur_table,
	            g_ssfxfog_blur_tex_from_blur4);
	RCache.set_c("blur_setup", float(rt_blur_2->dwWidth), float(rt_blur_2->dwHeight), 0.f, 0.f);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	//	Main (E[0], rendertarget_phase_blur.cpp) - writes rt_ssfx_generic_temp
	//	(R5's dest_rt substitute, SSR's own scratch, long free by this point in
	//	the frame - see that target's own header comment), then copies back
	//	into rt_scene (R4's CopyResource(rt_Generic_0<-dest_rt)).
	r5_set_single_RT(rt_ssfx_generic_temp->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_fog main", 0.f);
	RCache.set_VS(g_ssfxfog_main_vs);
	r5_set_pass(g_ssfxfog_main_state, g_ssfxfog_main_ps, "r5_ssfx_fog", &g_ssfxfog_main_table, g_ssfxfog_main_tex);
	RCache.set_c("ssfx_scattering_setup", ps_ssfx_fog_scattering, 0.f, 0.f, 0.f);
	//	"ssfx_fog" (screenspace_fog.h's own SSFX_CALC_FOG, height/density/ sun-
	//	color) is R4's standard-binding global
	//	(Blender_Recorder_StandartBinding.cpp, `r_Constant("ssfx_fog",
	//	&ssfx_fog)`), not set by phase_ssfx_fog_scattering itself - bound
	//	explicitly here instead, same value (ps_ssfx_fog), same reasoning as
	//	SSR's ssfx_ssr_2/ssfx_is_underground.
	RCache.set_c("ssfx_fog", ps_ssfx_fog);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));
	//	VK chain trace instrument: see g_generic_temp_last_writer*'s own
	//	declaration comment. Fog scattering's own E[0] write, above.
	g_generic_temp_last_writer = "fog_main";
	g_generic_temp_last_writer_frame = Device.dwFrame;

	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_generic_temp)
	{
		if (!r5_ssfx_copy_direct(rt_ssfx_generic_temp, rt_scene))
		{
			r5_set_single_RT(rt_scene->pRT, nullptr);
			r5_open_overwrite(rt_scene, "ssfx_fog copy back");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
			            g_ssfx_copy_tex_from_generic_temp);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
	}

	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	R4's SSFX motion blur arm. One pixel body, two elements; R4's own call
//	site always selects the first and the second is dead in R4 itself. Gated
//	on the motion-blur option and its own intensity at the r5.cpp call site,
//	in R4's own position - after fog scattering, before the blur-pyramid
//	rebuild.
//
//	No exclusivity exists between this pass and the legacy motion blur
//	compiled into the final combine, on either renderer: the legacy arm is a
//	compile-time define gated solely by its own flag and is checked nowhere
//	near this option. This pass runs early and writes its result back into the
//	scene target; the legacy one runs inside the final combine and reads
//	whatever that target holds by then, so with both enabled they compound.
//	Both default their intensity to a no-op value, so a fresh install runs
//	neither. Reproducing R4's real position and gate is the contract here -
//	inventing an arbitration R4 does not have would be the parity bug.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxmblur_ps = VK_NULL_HANDLE;
static SVS* g_ssfxmblur_vs = nullptr;
static vkState* g_ssfxmblur_state = nullptr;
static R_constant_table g_ssfxmblur_table;
static STextureList* g_ssfxmblur_tex = nullptr;

static void r5_ssfxmblur_shutdown()
{
	r5_destroy_module(g_ssfxmblur_ps);
	g_ssfxmblur_vs = nullptr;
	g_ssfxmblur_table.clear();
	xr_delete(g_ssfxmblur_tex);
	r5_release_state(g_ssfxmblur_state);
}

BOOL CRenderTarget::ssfxmblur_init()
{
	if (!rt_ssfx_generic_temp)
		return FALSE;

	//	R4's E[0] - the only element R4's own call site ever selects.
	if (!pp_stage_init("stub_screen_space", "ssfx_motion_blur", "r5_ssfx_mblur", g_ssfxmblur_table, g_ssfxmblur_ps, g_ssfxmblur_vs))
		return FALSE;
	//	Shader body samples s_position/s_image/ssfx_motion_vectors with
	//	smp_nofilter exclusively. The shader also declares an unreferenced
	//	local `sampler smp_point` that R4's own blender never binds either
	//	(blender_blur.cpp declares only smp_nofilter/smp_linear) - left unbound
	//	here too, matching R4, since nothing in the shader body ever samples
	//	through it.
	if (!r5_pp_fixed_function_state(g_ssfxmblur_table, "smp_nofilter", g_ssfxmblur_state))
		return FALSE;

	R_constant* c_pos = g_ssfxmblur_table.get("s_position");
	if (!c_pos)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_mblur: 's_position' missing from ssfx_motion_blur reflection");
		return FALSE;
	}
	xr_delete(g_ssfxmblur_tex);
	g_ssfxmblur_tex = xr_new<STextureList>();
	g_ssfxmblur_tex->push_back(std::make_pair(u32(c_pos->samp.index), rt_Position->pTexture));
	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};
	//	R4's r2_RT_generic0 - R5's rt_scene, this file's established
	//	substitute (fog scattering's own section, same reasoning).
	bind_if(g_ssfxmblur_tex, g_ssfxmblur_table, "s_image", rt_scene);
	//	R4's r2_RT_ssfx_motion_vectors - R5's rt_MotionVectors, already landed
	//	(/2 history infra).
	bind_if(g_ssfxmblur_tex, g_ssfxmblur_table, "ssfx_motion_vectors", rt_MotionVectors);

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_mblur: ready");
	return TRUE;
}

BOOL CRenderTarget::phase_ssfx_motion_blur()
{
	if (!m_ssfxmblur_ready && !m_ssfxmblur_failed)
	{
		m_ssfxmblur_ready = ssfxmblur_init();
		if (!m_ssfxmblur_ready)
		{
			m_ssfxmblur_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_mblur: setup failed, SSFX motion blur disabled");
		}
	}
	if (!m_ssfxmblur_ready)
		return FALSE;

	//	The frame-start criterion ("first frame contains no garbage")
	//	- R4 has NO such guard here: Matrix_previous/Matrix_current are static
	//	locals that hold whatever they default-construct to on the very first
	//	frame after a level load (see g_FinalPS's own mblur() port's header
	//	comment, this file, for the full R4 citation). R5's CaptureFrameHistory
	//	contract exists precisely so every temporal consumer can gate on it
	//	instead - g_FinalPS's own mblur_on does (below in this file); this pass
	//	does too, for the identical reason.
	if (!RImplementation.m_history_valid)
		return FALSE;

	RCache.set_VS(g_ssfxmblur_vs);

	r5_set_single_RT(rt_ssfx_generic_temp->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_mblur", 0.f);
	r5_set_pass(g_ssfxmblur_state, g_ssfxmblur_ps, "r5_ssfx_mblur", &g_ssfxmblur_table, g_ssfxmblur_tex);

	//	R4's Matrix_current/Matrix_previous - THIS frame's projection alone,
	//	and last frame's full transform composed with THIS frame's inverse
	//	view. Identical derivation to g_FinalPS's own mblur() port, this file.
	Fmatrix m_previous_mblur;
	m_previous_mblur.mul(RImplementation.m_prev_full, Device.mInvView);
	RCache.set_c("m_current", Device.mProject);
	RCache.set_c("m_previous", m_previous_mblur);

	//	"ssfx_timedelta"/"ssfx_motionblur" are R4 standard-binding globals, not
	//	set by phase_ssfx_motion_blur itself in R4 - bound explicitly here
	//	instead, same values, same pattern fog scattering's own "ssfx_fog" bind
	//	already established.
	RCache.set_c("ssfx_timedelta", Device.fTimeDelta, 0.f, 0.f, 0.f);
	RCache.set_c("ssfx_motionblur", ps_ssfx_motionblur);

	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));
	//	VK chain trace instrument: see g_generic_temp_last_writer*'s own
	//	declaration comment. Motion blur's own single draw, above.
	g_generic_temp_last_writer = "mblur";
	g_generic_temp_last_writer_frame = Device.dwFrame;

	//	R4's HW.pContext->CopyResource(rt_Generic_0<-dest_rt) (rendertar-
	//	get_phase_blur.cpp) - the shared "ssfx copy back" utility fog
	//	scattering's own section established, reused verbatim: its
	//	rt_ssfx_generic_temp source list already exists.
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	//	Ssfx mblur false-success: the shader pass above already wrote its
	//	blurred result into rt_ssfx_generic_temp, but that result never reaches
	//	anything downstream reads until THIS copy lands it in rt_scene - a
	//	failed copy-back is not "motion blur applied, minor cost", it is
	//	"motion blur computed and then thrown away, the frame is byte-identical
	//	to blur being off". Returning TRUE here regardless (as this function
	//	used to) told the caller the pass succeeded on a frame where it
	//	produced zero observable effect - propagate the real outcome instead,
	//	with a throttled census note so a persistent copy-back failure is
	//	diagnosable rather than silently invisible.
	if (m_ssfx_copy_ready && g_ssfx_copy_tex_from_generic_temp)
	{
		if (!r5_ssfx_copy_direct(rt_ssfx_generic_temp, rt_scene))
		{
			r5_set_single_RT(rt_scene->pRT, nullptr);
			r5_open_overwrite(rt_scene, "ssfx_mblur copy back");
			RCache.set_VS(g_comp_vs);
			r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
			            g_ssfx_copy_tex_from_generic_temp);
			RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
		}
		return TRUE;
	}

	static u32 s_mblur_copyfail_next = 0;
	if (r5_throttled(s_mblur_copyfail_next, 5000))
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_mblur: copy-back unavailable (%s), this frame's blur never reached "
		    "rt_scene - skipping cleanly",
		    m_ssfx_copy_failed ? "ssfx_copy setup failed" : "no texture list");
	return FALSE;
}

//////////////////////////////////////////////////////////////////////////
//	R4's SSFX rain arm. Gated on the SSFX rain option ALONE - R4's own gate
//	has no intensity or vector check, unlike fog and motion blur above - at
//	the r5.cpp call site, in R4's own position.
//
//	This does NOT compete with the vanilla wet-surface rain path and is not
//	arbitrated against it. That path runs unconditionally and wets every
//	surface's shading; this one is a wholly separate additive precompute, a
//	small reduced-resolution refraction buffer that only the rain-splash
//	particle materials sample when drawing splash decals over the world. R4
//	runs both simultaneously and independently, and so does this.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxrain_ps = VK_NULL_HANDLE;
static SVS* g_ssfxrain_vs = nullptr;
static vkState* g_ssfxrain_state = nullptr;
static R_constant_table g_ssfxrain_table;
static STextureList* g_ssfxrain_tex = nullptr;

static void r5_ssfxrain_shutdown()
{
	r5_destroy_module(g_ssfxrain_ps);
	g_ssfxrain_vs = nullptr;
	g_ssfxrain_table.clear();
	xr_delete(g_ssfxrain_tex);
	r5_release_state(g_ssfxrain_state);
}

BOOL CRenderTarget::ssfxrain_init()
{
	if (!rt_ssfx_rain)
		return FALSE;

	//	R4's E[0] - R5's non-MSAA shape.
	if (!pp_stage_init("stub_screen_space", "ssfx_rain", "r5_ssfx_rain", g_ssfxrain_table, g_ssfxrain_ps, g_ssfxrain_vs))
		return FALSE;
	//	Deployed corpus shader body samples exclusively through smp_rtlinear -
	//	smp_nofilter is declared by R4's blender but unreferenced by this
	//	shader version.
	if (!r5_pp_fixed_function_state(g_ssfxrain_table, "smp_rtlinear", g_ssfxrain_state))
		return FALSE;

	//	Ssfx_color_buffer is the one input the shader body definitely samples -
	//	the required check anchor.
	R_constant* c_img = g_ssfxrain_table.get("ssfx_color_buffer");
	if (!c_img)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_rain: 'ssfx_color_buffer' missing from ssfx_rain reflection");
		return FALSE;
	}
	xr_delete(g_ssfxrain_tex);
	g_ssfxrain_tex = xr_new<STextureList>();
	//	R4's r2_RT_generic0 - R5's rt_scene, this file's established
	//	substitute (fog/motion-blur's own sections, same reasoning).
	g_ssfxrain_tex->push_back(std::make_pair(u32(c_img->samp.index), rt_scene->pTexture));
	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};
	//	s_position: declared by R4's blender for every element but not
	//	sampled directly in THIS shader version's visible body (only
	//	through screenspace_common.h's own included helpers, if at all) -
	//	optional, matching this file's bind_if idiom rather than a hard
	//	requirement.
	bind_if(g_ssfxrain_tex, g_ssfxrain_table, "s_position", rt_Position);
	//	R4's r2_RT_ssfx_volumetric - R5's rt_ssfx_volumetric, already populated
	//	earlier this SAME frame by phase_ssfx_volumetric_blur's own r5.cpp call
	//	site (R4's own ordering: r4_R_render.cpp runs volumetric blur well
	//	before phase_combine's rain slot).
	bind_if(g_ssfxrain_tex, g_ssfxrain_table, "volumetric_buffer", rt_ssfx_volumetric);
	//	R4's r2_RT_ssfx_bloom1 - only exists when o.ssfx_bloom created it
	//	(this file's target-creation section); declared by R4's blender
	//	but unreferenced by the deployed ssfx_rain.ps body either way, so
	//	bind_if's own missing-reflection skip already covers the common
	//	case - this guard only avoids dereferencing an uncreated ref_rt
	//	on an install that has SSFX rain but not SSFX bloom.
	if (rt_ssfx_bloom1)
		bind_if(g_ssfxrain_tex, g_ssfxrain_table, "bloom_buffer", rt_ssfx_bloom1);

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_rain: ready");
	return TRUE;
}

BOOL CRenderTarget::phase_ssfx_rain()
{
	if (!m_ssfxrain_ready && !m_ssfxrain_failed)
	{
		m_ssfxrain_ready = ssfxrain_init();
		if (!m_ssfxrain_ready)
		{
			m_ssfxrain_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_rain: setup failed, SSFX rain refraction buffer disabled");
		}
	}
	if (!m_ssfxrain_ready)
		return FALSE;

	RCache.set_VS(g_ssfxrain_vs);

	//	R4's set_viewport_size(w/8, h/8) + u_setrt(rt_ssfx_rain) -
	//	r5_set_single_RT derives the same 1/8 viewport automatically from
	//	rt_ssfx_rain's own create-time dims, this file's established policy
	//	(bloom/fog sections' own header comments). R4 restores the full-res
	//	viewport itself right after this draw - not needed here, since R5's
	//	very next draw (phase_forward_begin, this pass's own r5.cpp call site)
	//	binds its own target and viewport unconditionally.
	r5_set_single_RT(rt_ssfx_rain->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_rain", 0.f);
	r5_set_pass(g_ssfxrain_state, g_ssfxrain_ps, "r5_ssfx_rain", &g_ssfxrain_table, g_ssfxrain_tex);
	//	R4's own screen quad in device pixels: the mounted vertex body maps
	//	them to clip space through the extent uploaded with them.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));

	return TRUE;
}

//////////////////////////////////////////////////////////////////////////
//	R4's SSFX TAA arm. Gated on the TAA option and its own quality value at
//	the r5.cpp call site, R4's own condition and position - after SMAA, before
//	the final combine pass. See phase_ssfx_taa's own header declaration for
//	the history-reuse rationale and the motion-vector input disposition.
//////////////////////////////////////////////////////////////////////////

static VkShaderModule g_ssfxtaa_prep_ps = VK_NULL_HANDLE;
static SVS* g_ssfxtaa_prep_vs = nullptr;
static VkShaderModule g_ssfxtaa_resolve_ps = VK_NULL_HANDLE;
static SVS* g_ssfxtaa_resolve_vs = nullptr;
static VkShaderModule g_ssfxtaa_sharp_ps = VK_NULL_HANDLE;
static SVS* g_ssfxtaa_sharp_vs = nullptr;
static vkState* g_ssfxtaa_prep_state = nullptr;
static vkState* g_ssfxtaa_resolve_state = nullptr;
static vkState* g_ssfxtaa_sharp_state = nullptr;
static R_constant_table g_ssfxtaa_prep_table;
static R_constant_table g_ssfxtaa_resolve_table;
static R_constant_table g_ssfxtaa_sharp_table;
static STextureList* g_ssfxtaa_prep_tex = nullptr;
//	Trap 1 (CBackend::set_Textures early-outs on pointer equality): three
//	DISTINCT lists, one per possible FinalCompositeSource() identity, never one
//	mutated in place - same shape as g_final_tex[m_pp_chain][aa].
static STextureList* g_ssfxtaa_resolve_tex_scene = nullptr;
static STextureList* g_ssfxtaa_resolve_tex_smaa = nullptr;
static STextureList* g_ssfxtaa_resolve_tex_ppscratch = nullptr;
static STextureList* g_ssfxtaa_sharp_tex = nullptr;
static STextureList* g_ssfxtaa_copy_from_accum = nullptr;
//	Source list for the mid-pass copy that refreshes
//	rt_prev_color from the PRE-sharpen resolve, between E[1] and E[2] -
//	see phase_ssfx_taa's own comment at that copy for the full citation.
static STextureList* g_ssfxtaa_copy_from_resolve = nullptr;

static void r5_ssfxtaa_shutdown()
{
	r5_destroy_module(g_ssfxtaa_prep_ps);
	g_ssfxtaa_prep_vs = nullptr;
	r5_destroy_module(g_ssfxtaa_resolve_ps);
	g_ssfxtaa_resolve_vs = nullptr;
	r5_destroy_module(g_ssfxtaa_sharp_ps);
	g_ssfxtaa_sharp_vs = nullptr;
	g_ssfxtaa_prep_table.clear();
	g_ssfxtaa_resolve_table.clear();
	g_ssfxtaa_sharp_table.clear();
	xr_delete(g_ssfxtaa_prep_tex);
	xr_delete(g_ssfxtaa_resolve_tex_scene);
	xr_delete(g_ssfxtaa_resolve_tex_smaa);
	xr_delete(g_ssfxtaa_resolve_tex_ppscratch);
	xr_delete(g_ssfxtaa_sharp_tex);
	xr_delete(g_ssfxtaa_copy_from_accum);
	xr_delete(g_ssfxtaa_copy_from_resolve);
	r5_release_state(g_ssfxtaa_prep_state);
	r5_release_state(g_ssfxtaa_resolve_state);
	r5_release_state(g_ssfxtaa_sharp_state);
}

BOOL CRenderTarget::ssfxtaa_init()
{
	if (!rt_ssfx_taa || !rt_ssfx_accum || !rt_ssfx_generic_temp || !rt_prev_color)
		return FALSE;

	auto bind_if = [](STextureList* list, R_constant_table& table, LPCSTR name, ref_rt& rt)
	{
		if (const R_constant* c = table.get(name))
			list->push_back(std::make_pair(u32(c->samp.index), rt->pTexture));
	};

	//	E[0] "ssfx_taa_prepare": reads last frame's rt_ssfx_taa + this frame's
	//	rt_Position/rt_MotionVectors, writes a refined MV+depth+smoothed-
	//	magnitude buffer.
	if (!pp_stage_init("stub_screen_space", "ssfx_taa_prepare", "r5_ssfx_taa_prep", g_ssfxtaa_prep_table, g_ssfxtaa_prep_ps, g_ssfxtaa_prep_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxtaa_prep_table, "smp_linear", g_ssfxtaa_prep_state))
		return FALSE;
	R_constant* c_prep_pos = g_ssfxtaa_prep_table.get("s_position");
	if (!c_prep_pos)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_taa: 's_position' missing from ssfx_taa_prepare reflection");
		return FALSE;
	}
	xr_delete(g_ssfxtaa_prep_tex);
	g_ssfxtaa_prep_tex = xr_new<STextureList>();
	g_ssfxtaa_prep_tex->push_back(std::make_pair(u32(c_prep_pos->samp.index), rt_Position->pTexture));
	bind_if(g_ssfxtaa_prep_tex, g_ssfxtaa_prep_table, "s_ssfx_taa", rt_ssfx_taa);
	bind_if(g_ssfxtaa_prep_tex, g_ssfxtaa_prep_table, "s_motion_vectors", rt_MotionVectors);

	//	E[1] "ssfx_taa": the resolve. smp_point is REQUIRED here (unlike motion
	//	blur's own dead declaration) - ssfx_taa.ps samples through it
	//	throughout (find_closest_fragment_ 3x3's Gather calls, s_current's
	//	unjittered sample, s_mv's mask read) - see r5_pp_prog_samplers' own
	//	header comment, this file, for the shared sampler-table extension this
	//	required.
	if (!pp_stage_init("stub_screen_space", "ssfx_taa", "r5_ssfx_taa_resolve", g_ssfxtaa_resolve_table, g_ssfxtaa_resolve_ps, g_ssfxtaa_resolve_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxtaa_resolve_table, "smp_point", g_ssfxtaa_resolve_state))
		return FALSE;
	R_constant* c_cur = g_ssfxtaa_resolve_table.get("s_current");
	if (!c_cur)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_taa: 's_current' missing from ssfx_taa reflection");
		return FALSE;
	}
	xr_delete(g_ssfxtaa_resolve_tex_scene);
	xr_delete(g_ssfxtaa_resolve_tex_smaa);
	xr_delete(g_ssfxtaa_resolve_tex_ppscratch);
	g_ssfxtaa_resolve_tex_scene = xr_new<STextureList>();
	g_ssfxtaa_resolve_tex_smaa = xr_new<STextureList>();
	g_ssfxtaa_resolve_tex_ppscratch = xr_new<STextureList>();
	g_ssfxtaa_resolve_tex_scene->push_back(std::make_pair(u32(c_cur->samp.index), rt_scene->pTexture));
	g_ssfxtaa_resolve_tex_smaa->push_back(std::make_pair(u32(c_cur->samp.index), rt_smaa_out->pTexture));
	g_ssfxtaa_resolve_tex_ppscratch->push_back(std::make_pair(u32(c_cur->samp.index), rt_pp_scratch->pTexture));
	//	R4's r2_RT_ssfx_prev_frame - R5 reuses the same registry-named
	//	buffer, rt_prev_color, for E[1]'s "s_previous" read here. Correct
	//	only because phase_ssfx_taa now ALSO writes rt_prev_color itself,
	//	between E[1] and E[2] (see that copy's own
	//	comment) - without that write this read would see whatever
	//	CaptureFrameHistory (r5.cpp) last blitted in, which by the time it
	//	runs already holds THIS frame's SHARPENED output.
	for (STextureList* list : {g_ssfxtaa_resolve_tex_scene, g_ssfxtaa_resolve_tex_smaa, g_ssfxtaa_resolve_tex_ppscratch})
	{
		bind_if(list, g_ssfxtaa_resolve_table, "s_previous", rt_prev_color);
		bind_if(list, g_ssfxtaa_resolve_table, "s_motion_vectors", rt_ssfx_taa);
		bind_if(list, g_ssfxtaa_resolve_table, "s_mv", rt_MotionVectors);
		bind_if(list, g_ssfxtaa_resolve_table, "s_depth", rt_Position);
		bind_if(list, g_ssfxtaa_resolve_table, "s_previous_depth", rt_ssfx_prevPos);
		//	3D-scope mask - declared by R4's blender, unreferenced in the
		//	deployed ssfx_taa.ps body (verified above); optional either way.
		bind_if(list, g_ssfxtaa_resolve_table, "s_ssfx_temp", rt_ssfx_temp);
	}

	//	E[2] "ssfx_taa_sharp": reads E[1]'s own output back (R4's
	//	rt_ssfx_prev_frame post-copy - R5's rt_ssfx_generic_temp, E[1]'s actual
	//	draw destination below).
	if (!pp_stage_init("stub_screen_space", "ssfx_taa_sharp", "r5_ssfx_taa_sharp", g_ssfxtaa_sharp_table, g_ssfxtaa_sharp_ps, g_ssfxtaa_sharp_vs))
		return FALSE;
	if (!r5_pp_fixed_function_state(g_ssfxtaa_sharp_table, "smp_point", g_ssfxtaa_sharp_state))
		return FALSE;
	R_constant* c_sharp_cur = g_ssfxtaa_sharp_table.get("s_current");
	if (!c_sharp_cur)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_taa: 's_current' missing from ssfx_taa_sharp reflection");
		return FALSE;
	}
	xr_delete(g_ssfxtaa_sharp_tex);
	g_ssfxtaa_sharp_tex = xr_new<STextureList>();
	g_ssfxtaa_sharp_tex->push_back(std::make_pair(u32(c_sharp_cur->samp.index), rt_ssfx_generic_temp->pTexture));
	//	"Debug" per R4's own blender comment - dead in the deployed
	//	ssfx_taa_sharp.ps body; bound if present regardless.
	bind_if(g_ssfxtaa_sharp_tex, g_ssfxtaa_sharp_table, "s_motion_vectors", rt_MotionVectors);

	//	E[0]'s tail copy (R4's CopyResource(rt_ssfx_taa, rt_ssfx_accum),
	//	rendertarget_phase_smaa.cpp) - the shared generic "ssfx copy"
	//	shader/state/table (this file's SSFX AO section), a NEW source list
	//	bound to rt_ssfx_accum specifically.
	if (!m_ssfx_copy_ready && !m_ssfx_copy_failed)
	{
		m_ssfx_copy_ready = ssfx_copy_init();
		if (!m_ssfx_copy_ready)
			m_ssfx_copy_failed = TRUE;
	}
	if (m_ssfx_copy_ready)
	{
		R_constant* c_copy_img = g_ssfx_copy_table.get("s_image");
		if (c_copy_img)
		{
			xr_delete(g_ssfxtaa_copy_from_accum);
			g_ssfxtaa_copy_from_accum = xr_new<STextureList>();
			g_ssfxtaa_copy_from_accum->push_back(
			    std::make_pair(u32(c_copy_img->samp.index), rt_ssfx_accum->pTexture));

			xr_delete(g_ssfxtaa_copy_from_resolve);
			g_ssfxtaa_copy_from_resolve = xr_new<STextureList>();
			g_ssfxtaa_copy_from_resolve->push_back(
			    std::make_pair(u32(c_copy_img->samp.index), rt_ssfx_generic_temp->pTexture));
		}
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK ssfx_taa: ready");
	return TRUE;
}

BOOL CRenderTarget::phase_ssfx_taa()
{
	if (!m_ssfxtaa_ready && !m_ssfxtaa_failed)
	{
		m_ssfxtaa_ready = ssfxtaa_init();
		if (!m_ssfxtaa_ready)
		{
			m_ssfxtaa_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK ssfx_taa: setup failed, SSFX TAA disabled");
		}
	}
	if (!m_ssfxtaa_ready || !g_ssfxtaa_copy_from_accum || !g_ssfxtaa_copy_from_resolve)
		return FALSE;

	//	Frame-start contract ("first frame contains no garbage", "reset...
	//	clear[s] history correctly") - same gate every other temporal consumer
	//	in this file uses. Skipping the whole pass leaves
	//	FinalCompositeSource() exactly as phase_smaa/phase_pp_chain left it -
	//	no TAA applied that frame, not a blend against invalid
	//	rt_prev_color/rt_ssfx_taa.
	if (!RImplementation.m_history_valid)
		return FALSE;

	RCache.set_VS(g_ssfxtaa_prep_vs);

	//	E[0]: prepare -> rt_ssfx_accum, then copy into rt_ssfx_taa (R4's
	//	own two-step shape - a direct write would read-and-write the same
	//	resource in one draw, since s_ssfx_taa reads LAST frame's value).
	r5_set_single_RT(rt_ssfx_accum->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_taa prepare", 0.f);
	r5_set_pass(g_ssfxtaa_prep_state, g_ssfxtaa_prep_ps, "r5_ssfx_taa_prep", &g_ssfxtaa_prep_table,
	            g_ssfxtaa_prep_tex);
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	if (!r5_ssfx_copy_direct(rt_ssfx_accum, rt_ssfx_taa))
	{
		RCache.set_VS(g_comp_vs);
		r5_set_single_RT(rt_ssfx_taa->pRT, nullptr);
		r5_open_overwrite(rt_ssfx_taa, "ssfx_taa prep copy");
		r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table, g_ssfxtaa_copy_from_accum);
		RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
	}

	//	E[1]: resolve. taa_src is the SAME "which buffer is current"
	//	pointer phase_combine_final's own g_final_tex selection uses -
	//	captured once, reused below as E[2]'s destination too, since
	//	nothing between here and there flips m_smaa_drew/m_pp_chain.
	ref_rt& taa_src = FinalCompositeSource();
	STextureList* resolve_tex = m_smaa_drew ? g_ssfxtaa_resolve_tex_smaa
	                                        : (m_pp_chain ? g_ssfxtaa_resolve_tex_ppscratch
	                                                      : g_ssfxtaa_resolve_tex_scene);
	RCache.set_VS(g_ssfxtaa_resolve_vs);
	r5_set_single_RT(rt_ssfx_generic_temp->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_taa resolve", 0.f);
	r5_set_pass(g_ssfxtaa_resolve_state, g_ssfxtaa_resolve_ps, "r5_ssfx_taa_resolve", &g_ssfxtaa_resolve_table,
	            resolve_tex);
	//	"ssfx_jitter" needs no manual upload here: r5_corpus_shader_load's
	//	r5_attach_standard_binders wires this name to the DX/VK standard
	//	binder (Blender_Recorder_StandartBinding.cpp's ssfx_jitter class,
	//	R4's own verbatim formula) on g_ssfxtaa_resolve_table too, and
	//	set_Constants above already dispatched it for this draw - a manual
	//	set_c here would overwrite that real value with a stale duplicate.
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	g_generic_temp_last_writer = "taa_resolve";
	g_generic_temp_last_writer_frame = Device.dwFrame;

	//	VK chain trace instrument: chain_name covers BOTH resolve_tex
	//	(s_current, above) and taa_src (E[2]'s destination, below) - the
	//	two are selected by the identical m_smaa_drew/m_pp_chain predicate,
	//	so a genuine divergence between them would only show up as a
	//	handle mismatch against the pp_chain-end/final-combine trace lines
	//	below, never in this label. Expected signature this build: chain
	//	tracks "scene" on smear frames, "ppscratch" on clean ones (per the
	//	parity recount), last_writer always taa_resolve@this frame.
	static u32 s_chaintrace_taa_next = 0;
	if (r5_throttled(s_chaintrace_taa_next, 1000))
	{
		LPCSTR chain_name = m_smaa_drew ? "smaa" : (m_pp_chain ? "ppscratch" : "scene");
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK chain trace: taa resolve chain=%s taa_src=%p generic_temp=%p last_writer=%s@%u frame=%u",
		    chain_name, (void*)(VkImage)taa_src->pTexture->surface_get_raw(),
		    (void*)(VkImage)rt_ssfx_generic_temp->pTexture->surface_get_raw(),
		    g_generic_temp_last_writer, g_generic_temp_last_writer_frame, Device.dwFrame);
	}

	//	R4's accumulate copy, same position:
	//	`HW.pContext->CopyResource(rt_ssfx_prev_frame, dest_rt)` runs BEFORE
	//	the sharpen pass below, so next frame's E[1] resolve blends against the
	//	UN-sharpened result. R5 reuses rt_prev_color for both that role (E[1]'s
	//	"s_previous" read above) and the general previous-composited-frame
	//	contract other consumers (motion blur, SSR) read; CaptureFrameHistory
	//	(r5.cpp) is the ONLY other writer, and it runs once at end-of-frame -
	//	by then FinalCompositeSource() already holds THIS frame's SHARPENED
	//	output (E[2] below writes in place). Without this copy, every frame's
	//	resolve blended against an already-sharpened history and re-sharpened
	//	the blend, compounding ringing/over-contrast frame over frame - refresh
	//	it here, from the pre-sharpen resolve, and tell CaptureFrameHistory not
	//	to stomp it again this frame.
	if (!r5_ssfx_copy_direct(rt_ssfx_generic_temp, rt_prev_color))
	{
		RCache.set_VS(g_comp_vs);
		r5_set_single_RT(rt_prev_color->pRT, nullptr);
		r5_open_overwrite(rt_prev_color, "ssfx_taa resolve->history copy");
		r5_set_pass(g_ssfx_copy_state, g_ssfx_copy_ps, "r5_ssfx_copy", &g_ssfx_copy_table,
		            g_ssfxtaa_copy_from_resolve);
		RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
	}
	RImplementation.m_taa_history_fresh = TRUE;

	//	E[2]: sharpen, straight into whatever taa_src still references -
	//	phase_combine_final and next frame's CaptureFrameHistory both
	//	read that same buffer afterward, so neither needs to know TAA ran.
	RCache.set_VS(g_ssfxtaa_sharp_vs);
	r5_set_single_RT(taa_src->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("ssfx_taa sharpen", 0.f);
	r5_set_pass(g_ssfxtaa_sharp_state, g_ssfxtaa_sharp_ps, "r5_ssfx_taa_sharp", &g_ssfxtaa_sharp_table,
	            g_ssfxtaa_sharp_tex);
	RCache.set_c("taa_setup", ps_ssfx_taa);
	r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
	                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));

	return TRUE;
}









//	Step 1 of R4's render_menu() - bind rt_menu_color. Target-only check,
//	deliberately NOT gated on the compositor shader here: a missing SHADER must
//	not cost the menu draw itself (menu_distort_composite's own degrade covers
//	that), only a missing TARGET does - see this method's header declaration
//	for the two-tier contract. No clear: R4's own step 1 does not clear
//	rt_Generic_0 either - OnRenderPPUI_main's dialog draws are expected to
//	cover what the compositor reads, and LOAD preserves whatever this target
//	held the last time this path ran, exactly as an uncleared rt_Generic_0
//	would on R4.
BOOL CRenderTarget::menu_color_begin()
{
	if (!rt_menu_color || !rt_menu_mask)
		return FALSE;
	r5_set_single_RT(rt_menu_color->pRT, nullptr);
	return TRUE;
}

//	Step 2: bind rt_menu_mask and clear it to R4's exact 127/127/0/127 neutral
//	(r4_R_render.cpp's render_menu, step 2's ClearRenderTargetView call) - the
//	same value phase_distort_begin's rt_Distort clear carries for the identical
//	reason: distort.ps decodes distort.xy-.5h as the no-offset value, and
//	127/255 is the shader's own quantised approximation of .5, not an R5
//	rounding choice. Only reachable after menu_color_begin returned TRUE - both
//	targets are validated together there.
void CRenderTarget::menu_mask_begin()
{
	r5_set_single_RT(rt_menu_mask->pRT, nullptr);
	RenderScopeVK.ClearNextOpen("menu mask begin", 127.0f / 255.0f, 127.0f / 255.0f, 0.0f, 127.0f / 255.0f);
	//	OnRenderPPUI_PP draws m_pp_draw_wnds, which is legitimately empty
	//	(no pp-graded window registered) - a pass that draws nothing leaves
	//	the armed clear unopened (rule 1, this file's header comment) and
	//	the compositor would then sample whatever rt_menu_mask held two
	//	frames ago instead of R4's neutral. The mask, unlike rt_menu_color,
	//	must be reliably neutral every frame the compositor runs - a stale
	//	non-neutral texel is a wrong distortion OFFSET, not just stale menu
	//	art - so apply unconditionally, the same shape phase_frame_begin's
	//	exposure-pool prime and phase_accumulate already use for exactly
	//	this "must clear regardless" case.
	RCache.set_RT_apply();
}

//	Step 3: R4's s_menu draw, to the swapchain. Lazy-inits the compositor
//	on first use, same shape as every other corpus stage's ready/failed
//	pair in this file. On shader-compile failure - the corpus distort.ps
//	missing or failing to compile on this install - the menu content
//	already drew into rt_menu_color at step 1, so the reviewer-driven
//	degrade is a raw copy of it onto the swapchain rather than losing the
//	menu entirely: a missing SHADER costs the warp, never the menu.
void CRenderTarget::menu_distort_composite()
{
	if (!m_menu_distort_ready && !m_menu_distort_failed)
	{
		m_menu_distort_ready = menu_distort_init();
		m_menu_distort_failed = !m_menu_distort_ready;
	}

	if (m_menu_distort_ready)
	{
		RCache.set_RT_present();
		RCache.set_States(g_menu_distort_state);
		RCache.set_VS(g_menu_distort_vs);
		RCache.set_PS((ID3DPixelShader*)g_menu_distort_ps, "r5_menu_distort");
		RCache.set_Constants(&g_menu_distort_table);
		RCache.set_Textures(g_menu_distort_tex);
		//	R4's own screen quad in device pixels: the mounted vertex body maps
		//	them to clip space through the extent uploaded with them.
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(255, 255, 255, 255));
		return;
	}

	//	Degrade: raw copy of rt_menu_color onto this frame's active target,
	//	R4's own rtPDA/rtSVP blit shape (r5_transfer_blit, factored out for
	//	exactly this kind of reuse - see its own header comment).
	//	FrameLoopVK.ActiveColorView()/ActiveColorImage() rather than a raw
	//	HWVK.swapchain_views/images[image_index] read, matching every other
	//	migrated frame-target consumer in this file - the menu compositor
	//	only ever runs with no level loaded, never on a presentation-
	//	suppressed frame, but the active-target accessors resolve correctly
	//	in both modes through the same binding method for registered offscreen
	//	views and WSI views. The active target is always
	//	COLOR_ATTACHMENT_OPTIMAL here regardless of which PPUI path got us
	//	to this call: VK_FrameLoop::BeginFrame opens its scope (and the
	//	UNDEFINED->COLOR_ATTACHMENT_OPTIMAL transition, or LOAD on a
	//	registered offscreen view) before CRender::Render ever runs, so "no
	//	level loaded" changes what drew into it since, never its tracked
	//	layout. rt_menu_color's source barrier is the same "real layout,
	//	real last access" contract: although the source rests in a readable
	//	layout, that layout is
	//	VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL (menu_mask_begin's scope
	//	switch away from it already transitioned it there, matching every
	//	other ref_rt's resting-layout contract - vkRenderTarget.cpp's
	//	Transition), but nothing has actually SAMPLED it yet, so the access
	//	that barrier must make visible is still the COLOR_ATTACHMENT_WRITE
	//	step 1's draw performed - declaring SHADER_SAMPLED_READ as the
	//	source would describe a read that never happened and leave the
	//	real write unsynchronized against this transfer read.
	if (!FrameLoopVK.m_frame_valid || !rt_menu_color || !rt_menu_color->pRT)
		return;
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	//	The frame target opens lazily (VK_FrameLoop::BeginFrame): if nothing has
	//	drawn into it yet its image is still UNDEFINED, and the transfer below
	//	declares COLOR_ATTACHMENT_OPTIMAL. Open (clear) and close it first.
	if (FrameLoopVK.OpenPendingFrameScope())
		RenderScopeVK.End(cmd);
	const VkImageView active_view = FrameLoopVK.ActiveColorView();
	VkImage active_img = FrameLoopVK.ActiveColorImage();
	VkImage mc_img = RenderTargetsVK.ImageOf((VkImageView)rt_menu_color->pRT);
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == active_img || VK_NULL_HANDLE == mc_img)
		return;
	const VkExtent2D active_extent = RenderTargetsVK.ExtentOf(active_view);

	RenderScopeVK.End(cmd);
	const r5_blit_side active_side{active_img, active_extent.width, active_extent.height,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
	r5_transfer_blit(cmd,
		{mc_img, rt_menu_color->dwWidth, rt_menu_color->dwHeight,
		 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		 VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		 VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT},
		active_side);
	RenderScopeVK.SetFrameTarget(cmd, active_view, active_extent, 0.f, 0.f, 0.f, FALSE);

	static u32 s_degrade_next = 0;
	if (RenderDebug::Enabled() && r5_throttled(s_degrade_next, 5000))
		VkLog(ELogCategory::Debug, ELogSeverity::Warning, EVkLogVisibility::DedicatedOnly, "VK menu: distort compositor unavailable, showing rt_menu_color unwarped");
}

//	Blur octave chain + pp-bloom source. R4's slot: after phase_bloom(), before
//	phase_smaa() - the call site and the R5P_ppchain census slot (r5.cpp/r5.h)
//	landed earlier; see this function's own header declaration for the call-
//	site line.
void CRenderTarget::phase_pp_chain()
{
	//	Reset first and unconditionally - every early return below has to leave
	//	phase_smaa/phase_combine_final reading rt_scene (see the header comment
	//	on m_pp_chain for the shape this avoids).
	m_pp_chain = 0;
	if (!Valid() || !m_ppchain_ok || r__vkdebug_gbuffer)
		return;

	//	SVP gate is PER-STAGE, not whole-function - re-derived against
	//	r4_rendertarget_phase_combine.cpp: R4 gates ONLY phase_blur on
	//	!IsSVPFrame(); pp_bloom/DoF/LUT/gasmask below all run on an SVP frame
	//	exactly as they do on an ordinary one - none of those blocks test
	//	IsSVPFrame(). The one OTHER SVP-aware branch in R4's whole sequence is
	//	the SSFX bloom arm, which has its own R4-documented clear-instead-of-
	//	draw shape - see that arm's own comment below. The no-flash design
	//	named the blur+pp_bloom PAIR as the minimum equivalent back when this
	//	function still early-returned wholesale on SVP; that undershot R4
	//	(which keeps running DoF/LUT/gasmask on SVP frames too).
	//	An SVP frame's swapchain content is still never shown - Begin()'s own
	//	suppression latch (r5_stubs.cpp) diverts the entire frame onto the
	//	offscreen final-frame target before this function ever runs, so there
	//	is no swapchain acquire for these draws to reach in the first place -
	//	but R4 still spends the non-blur stages on it, so R5 does too - this
	//	is a parity narrowing, not a performance argument either way.
	const BOOL svp = Device.m_SecondViewport.IsSVPFrame();

	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);

	//	Blur, R4's element order verbatim: h -> rt_blur_h_2, v -> rt_blur_2, h
	//	-> rt_blur_h_4, v -> rt_blur_4, h -> rt_blur_h_8, v -> rt_blur_8.
	//	blur_params = (dirX, dirY, target_w, target_h) - the TARGET's
	//	dimensions, not the screen's; pp_blur.ps steps by 1/blur_params.z or .w,
	//	so passing screen dims would give a quarter-strength blur at 1/4 res.
	//	Every "Horizontal" element reads the SAME source, r2_RT_generic0 - NOT
	//	a cascade off the previous octave's vertical output (blender_blur.cpp
	//	cases 0/2/4 all bind r2_RT_generic0, verified against the deployed
	//	blender source, not assumed from the contract shorthand). The blur
	//	chain does NOT participate in the ping-pong (plan section (ii): "do not
	//	flip the index for it") - nothing downstream reads its output as the
	//	scene image, so its source is always rt_scene by construction: the
	//	reset at the top of this function runs first, and nothing before blur
	//	in R4's fixed order ever flips m_pp_chain. Independent latch (see
	//	ppblur_init's own comment): a blur compile failure costs blur alone,
	//	not pp_bloom below. !svp: R4's OWN gate on this stage alone - see this
	//	function's own header comment above.
	if (!svp)
	{
		if (!m_ppblur_ready && !m_ppblur_failed)
		{
			m_ppblur_ready = ppblur_init();
			if (!m_ppblur_ready)
			{
				m_ppblur_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: blur setup failed, blur disabled");
			}
		}
		//	R__vkdebug_ssfx_mask bit 4: skip the blur pyramid draws. rt_blur_*
		//	then holds stale frames, so the SAME bit must silence every
		//	consumer - the DoF gate below also tests bit 4 for exactly that
		//	reason (bit 4 implies bit 8). m_ppblur_ready stays true: this is a
		//	draw bypass, never a latch change.
		if (m_ppblur_ready && !(r__vkdebug_ssfx_mask & 4))
		{
			auto blur_pass = [&](ref_rt& dst, STextureList* tex, float w_dst, float h_dst, BOOL horizontal)
			{
				r5_set_single_RT(dst->pRT, nullptr);
				//	Sampled before any consumer knows whether it was written
				//	this frame (own contract, "first-frame paths are clean") -
				//	a CLEAR load op costs less than the LOAD it replaces and
				//	retires the question, same reasoning as phase_smaa's own
				//	begin_pass lambda.
				RenderScopeVK.ClearNextOpen("pp_chain blur", 0.f);
				RCache.set_VS(g_ppblur_vs);
				r5_set_pass(g_ppblur_state, g_ppblur_ps, "r5_pp_blur", &g_ppblur_table, tex);
				RCache.set_c("blur_params", horizontal ? 1.f : 0.f, horizontal ? 0.f : 1.f, w_dst, h_dst);
				//	R4's own quad in the DESTINATION extent this octave writes: the
				//	mounted body maps it through the same extent, uploaded with it.
				r5_screen_quad_draw(w_dst, h_dst,
				                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			};
			blur_pass(rt_blur_h_2, g_ppblur_tex_src, w * 0.5f, h * 0.5f, TRUE);
			blur_pass(rt_blur_2, g_ppblur_tex_h2, w * 0.5f, h * 0.5f, FALSE);
			blur_pass(rt_blur_h_4, g_ppblur_tex_src, w * 0.25f, h * 0.25f, TRUE);
			blur_pass(rt_blur_4, g_ppblur_tex_h4, w * 0.25f, h * 0.25f, FALSE);
			blur_pass(rt_blur_h_8, g_ppblur_tex_src, w * 0.125f, h * 0.125f, TRUE);
			blur_pass(rt_blur_8, g_ppblur_tex_h8, w * 0.125f, h * 0.125f, FALSE);
		}
	}

	//	Pp-bloom, R4's non-SSFX `else` branch verbatim
	//	(r4_rendertarget_phase_combine.cpp: `if (o.ssfx_bloom)
	//	phase_ssfx_bloom(); else phase_pp_bloom();`) - phase_ssfx_bloom is the
	//	later and must not appear here, and this arm must not run in its place:
	//	an install with the SSFX bloom shader present takes R4's OTHER branch
	//	and never writes rt_pp_bloom at all, so drawing here regardless would
	//	leave a target populated that R4 leaves untouched on that install.
	//	o.ssfx_bloom is probed once at boot - FALSE on stock 1.5.3, so this arm
	//	runs on THIS install. Independent latch, same reasoning as blur's
	//	above: a pp_bloom compile failure (or blur's, above) never gates the
	//	other.
	if (!RImplementation.o.ssfx_bloom)
	{
		if (!m_ppbloom_ready && !m_ppbloom_failed)
		{
			m_ppbloom_ready = ppbloom_init();
			if (!m_ppbloom_ready)
			{
				m_ppbloom_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: pp_bloom setup failed, pp_bloom disabled");
			}
		}
		if (m_ppbloom_ready)
		{
			//	Vanilla note: pp_bloom.ps is a 7-line identity stub on
			//	stock 1.5.3 (.../r3/pp_bloom.ps), so this draw is correct-
			//	by-construction identity here and only becomes visible
			//	bloom once a mod supplies a real body - the arm still
			//	exists and still runs R4's schedule either way, which is
			//	the point.
			r5_set_single_RT(rt_pp_bloom->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain bloom", 0.f);
			RCache.set_VS(g_ppbloom_vs);
			r5_set_pass(g_ppbloom_state, g_ppbloom_ps, "r5_pp_bloom", &g_ppbloom_table, g_ppbloom_tex);
			RCache.set_c("pp_bloom_thresh", ps_pp_bloom_thresh.x, ps_pp_bloom_thresh.y,
			             ps_pp_bloom_thresh.z, ps_pp_bloom_thresh.w);
			RCache.set_c("pp_bloom_weight", ps_pp_bloom_weight.x, ps_pp_bloom_weight.y,
			             ps_pp_bloom_weight.z, ps_pp_bloom_weight.w);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
		}
	}
	else
	{
		//	SVP-narrowed: R4's OTHER branch verbatim: `if (o.ssfx_bloom) { if
		//	(!SVP) phase_ssfx_bloom(); else ClearRenderTargetView(rt_ssfx_bloom1,
		//	{0,0,0,0}); }`. This function no longer returns wholesale on SVP
		//	(see the header comment above) - an SVP frame now reaches here and
		//	takes R4's own SVP sub-arm: clear rt_ssfx_bloom1 to the neutral
		//	colour instead of running the build, so every downstream reader of
		//	rt_ssfx_bloom1 (SMAA/ combine_final on a later ordinary frame that
		//	happens to sample stale content) sees a defined-empty pyramid
		//	rather than last frame's, matching R4's own reasoning for clearing
		//	here at all.
		if (!svp)
		{
			phase_ssfx_bloom();
		}
		else if (rt_ssfx_bloom1)
		{
			r5_set_single_RT(rt_ssfx_bloom1->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain ssfx_bloom SVP clear", 0.f);
			RCache.set_RT_apply();
		}
	}

	//	R4's exact gate, ps_r2_ls_flags.test(R2FLAG_DOF). R2FLAG_DOF ships
	//	CLEARED - so r2_dof_enable 0 is the shipped default and this whole
	//	block below never runs: no shader compiles, rt_dof is never bound,
	//	m_pp_chain never flips, and the frame is byte-identical to a build
	//	before this landed. rt_dof's own creation latch and m_ppblur_ready
	//	(DoF's body samples s_blur_2 unconditionally - see ppdof_init's own
	//	header comment) both gate the draw, not just init. r__vkdebug_ssfx_mask
	//	bits 8|4: bit 8 skips DoF's own E-pair (self-contained - the chain
	//	never flips through rt_dof, downstream reads the untouched source); bit
	//	4 (blur skipped) implies it, because DoF's body samples the now-stale
	//	s_blur_2.
	if (ps_r2_ls_flags.test(R2FLAG_DOF) && rt_dof && m_ppblur_ready && !(r__vkdebug_ssfx_mask & (8 | 4)))
	{
		if (!m_ppdof_ready && !m_ppdof_failed)
		{
			m_ppdof_ready = ppdof_init();
			if (!m_ppdof_ready)
			{
				m_ppdof_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: dof setup failed, depth of field disabled");
			}
		}
		if (m_ppdof_ready)
		{
			//	E[0] depth_of_field (blender_dof.cpp case 0): reads
			//	pp_chain_src() (still always rt_scene here - DoF is the FIRST
			//	stage in R4's fixed order that ever flips the chain, so
			//	m_pp_chain is still 0 at this point every frame), writes
			//	rt_dof. Constants R4's exact packing: dof_params = (near,
			//	focus, far, sky), dof_kernel = (0.5/W*k, 0.5/H*k, k, 0).
			Fvector3 dof;
			g_pGamePersistent->GetCurrentDof(dof);
			const float kx = (0.5f / w) * ps_r2_dof_kernel_size;
			const float ky = (0.5f / h) * ps_r2_dof_kernel_size;

			r5_set_single_RT(rt_dof->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain dof", 0.f);
			RCache.set_VS(g_ppdof_vs);
			r5_set_pass(g_ppdof_state, g_ppdof_ps, "r5_depth_of_field", &g_ppdof_table,
			            g_ppdof_tex[m_pp_chain]);
			RCache.set_c("dof_params", dof.x, dof.y, dof.z, ps_r2_dof_sky);
			RCache.set_c("dof_kernel", kx, ky, ps_r2_dof_kernel_size, 0.f);
			//	The deployed body declares no dof_params/dof_kernel, so the two
			//	uploads above are harmless no-ops against its reflection. What it
			//	does declare is a near/focus threshold pair and a strength, and its
			//	enable gate is depth-based rather than weapon-state-based. Leaving
			//	those thresholds unset degenerates the depth smoothstep for every
			//	on-screen depth, so the blur weight becomes whatever garbage the slot
			//	held and the WHOLE frame blurs instead of the near field. This
			//	renderer has no reflection-driven auto-binder, so every
			//	corpus-declared constant must be uploaded here by name.
			extern Fvector4 ps_ssfx_wpn_dof_1;
			extern float ps_ssfx_wpn_dof_2;
			RCache.set_c("ssfx_wpn_dof_1", ps_ssfx_wpn_dof_1.x, ps_ssfx_wpn_dof_1.y, ps_ssfx_wpn_dof_1.z,
			             ps_ssfx_wpn_dof_1.w);
			//	Mounted E0 declares this as scalar (RC_1x1). The old four-float
			//	overload reaches VK_ConstantBufferShadow::set(Fvector4), which
			//	rejects RC_1x1 and returns: CPU telemetry changed, GPU value did
			//	not. R4's typed binder uses the scalar setter; match it exactly.
			RCache.set_c(g_ppdof_table.get("ssfx_wpn_dof_2"), ps_ssfx_wpn_dof_2);
			//	R4 binder parity: the mounted screenspace_dof.h reads
			//	screen_res for CA and aspect-correct blur taps. added this
			//	upload; runs 151342/152850 proved the ADS full-screen blur
			//	persisted, so it was a real missing binder but NOT this
			//	defect's root cause. Keep it: removing it would restore
			//	undefined tap math. set_c is null-safe if a future corpus stops
			//	declaring the constant.
			RCache.set_c("screen_res", float(Device.dwWidth), float(Device.dwHeight),
			             1.f / float(Device.dwWidth), 1.f / float(Device.dwHeight));
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));

			//	E[1] post_processing (blender_dof.cpp case 1):
			//	samplero_pepero=rt_dof, writes into the chain's DESTINATION and
			//	flips - R5's ping-pong standing in for R4's u_setrt/
			//	CopyResource pair, "(ii)". Downstream stages
			//	(gasmask/nightvision/ smaa/combine_final) read pp_chain_src() and
			//	see DoF's output from here on.
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain dof copy", 0.f);
			RCache.set_VS(g_ppdofcopy_vs);
			r5_set_pass(g_ppdofcopy_state, g_ppdofcopy_ps, "r5_post_processing",
			            &g_ppdofcopy_table, g_ppdofcopy_tex);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}
	}

	//	New diagnostic (this defect's own fix): blur/DoF's per-frame ENABLE
	//	state had no log trail before this - the "ready"/"failed" logs above
	//	fire once, at first shader compile, and say nothing about whether a
	//	given frame actually draws. That silence is exactly why the
	//	ssfx_wpn_dof_1/2 gap above went unnoticed all session: nothing in
	//	the log correlated "blur turned on" with "player just drew a 3DSS
	//	weapon". Edge-triggered against last frame's state (not polled every
	//	frame) and DedicatedOnly - this is per-frame-adjacent render state,
	//	not something the main log needs.
	{
		const BOOL blur_active_now = !svp && m_ppblur_ready;
		const BOOL dof_active_now = ps_r2_ls_flags.test(R2FLAG_DOF) && rt_dof && m_ppblur_ready && m_ppdof_ready;
		static BOOL s_blur_active_last = FALSE;
		static BOOL s_dof_active_last = FALSE;
		if (blur_active_now != s_blur_active_last || dof_active_now != s_dof_active_last)
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK pp_chain: blur %s -> %s | dof %s -> %s", s_blur_active_last ? "on" : "off",
			    blur_active_now ? "on" : "off", s_dof_active_last ? "on" : "off", dof_active_now ? "on" : "off");
			s_blur_active_last = blur_active_now;
			s_dof_active_last = dof_active_now;
		}
		//	Value telemetry for the full-frame-blur regression: the mounted DoF
		//	pair (BetterBeefs depth_of_field.ps + C190 screenspace_dof.h, per
		//	the corpus pin) has THREE blur arms all driven by
		//	ssfx_wpn_dof_1/_2, script-set per weapon/UI state
		//	(ssfx_weapons_dof.script). Which arm fires, and with what values,
		//	cannot be inferred from screenshots - log the values on CHANGE
		//	(edge-triggered, the script writes them via console at state
		//	transitions) while dof is active.
		if (dof_active_now)
		{
			extern Fvector4 ps_ssfx_wpn_dof_1;
			extern float ps_ssfx_wpn_dof_2;
			static Fvector4 s_dof1_last = {-1.f, -1.f, -1.f, -1.f};
			static float s_dof2_last = -1.f;
			if (!s_dof1_last.similar(ps_ssfx_wpn_dof_1) || _abs(s_dof2_last - ps_ssfx_wpn_dof_2) > EPS)
			{
				s_dof1_last = ps_ssfx_wpn_dof_1;
				s_dof2_last = ps_ssfx_wpn_dof_2;
				VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK pp_chain: wpn_dof_1 (%.3f %.3f %.3f %.3f) wpn_dof_2 %.3f",
				    ps_ssfx_wpn_dof_1.x, ps_ssfx_wpn_dof_1.y, ps_ssfx_wpn_dof_1.z, ps_ssfx_wpn_dof_1.w,
				    ps_ssfx_wpn_dof_2);
			}
		}
	}

	//	The LUT stage: R4's phase_lut - UNCONDITIONAL
	//	(r4_rendertarget_phase_combine.cpp: `phase_lut();`, no gate), R4's
	//	position verbatim - after DoF, before gasmask. See lut_init's own
	//	header comment for why this reads as identity on this corpus.
	//	Independent latch, same reasoning as every other stage above: a LUT
	//	compile failure costs LUT alone.
	if (!m_lut_ready && !m_lut_failed)
	{
		m_lut_ready = lut_init();
		if (!m_lut_ready)
		{
			m_lut_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: lut setup failed, LUT stage disabled");
		}
	}
	if (m_lut_ready)
	{
		r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
		RenderScopeVK.ClearNextOpen("pp_chain lut", 0.f);
		RCache.set_VS(g_lut_vs);
		r5_set_pass(g_lut_state, g_lut_ps, "r5_pp_lut", &g_lut_table, g_lut_tex[m_pp_chain]);
		//	R4's own screen quad in device pixels: the mounted vertex body maps
		//	them to clip space through the extent uploaded with them.
		r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
		                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
		pp_chain_flip();
	}

	//	Mask displacement, R4's exact gate ps_r2_mask_control.x > 0.
	//	ps_r2_mask_control ships all-zero - the feature is off until gameplay
	//	writes it (equipping a gas mask) - so this block never runs by default:
	//	no shader compiles, m_pp_chain never flips, byte-identical to a build
	//	before this landed, same disabled-path shape as DoF above. Droplets is
	//	nested inside this SAME gate, per R4's own nesting
	//	(r4_rendertarget_phase_combine.cpp: droplets without a mask is not a
	//	reachable state) - its own gate, ps_r2_drops_control.x > 0, is checked
	//	after dudv draws. r__vkdebug_ssfx_mask bit 32: skip the whole
	//	dudv+drops block - it is self-contained (reads chain src, writes dst,
	//	flips), so skipping is byte-identical to the shipped mask_control==0
	//	path.
	if (ps_r2_mask_control.x > 0.f && !(r__vkdebug_ssfx_mask & 32))
	{
		if (!m_ppgasmask_dudv_ready && !m_ppgasmask_dudv_failed)
		{
			m_ppgasmask_dudv_ready = ppgasmask_dudv_init();
			if (!m_ppgasmask_dudv_ready)
			{
				m_ppgasmask_dudv_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask dudv setup failed, mask displacement disabled");
			}
		}
		if (m_ppgasmask_dudv_ready)
		{
			//	Blender_gasmask_dudv.cpp's single element: reads
			//	pp_chain_src(), writes pp_chain_dst(), flips - R5's ping-pong
			//	for R4's u_setrt/CopyResource pair.
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain gasmask dudv", 0.f);
			RCache.set_VS(g_ppgasmask_dudv_vs);
			r5_set_pass(g_ppgasmask_dudv_state, g_ppgasmask_dudv_ps, "r5_gasmask_dudv",
			            &g_ppgasmask_dudv_table, g_ppgasmask_dudv_tex[m_pp_chain]);
			RCache.set_c("mask_control", ps_r2_mask_control.x, ps_r2_mask_control.y,
			             ps_r2_mask_control.z, ps_r2_mask_control.w);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}

		//	Droplets, R4's exact nested gate ps_r2_drops_control.x > 0 -
		//	unreachable unless the mask gate above already passed.
		//	ps_r2_drops_control ships {0, 1.15, 0}, so .x is 0 (off) by default
		//	even with a mask armed. Stateless (ppgasmask_drops_init's own
		//	header comment): "reset without stale state" holds by construction,
		//	there is no accumulator to clear.
		if (ps_r2_drops_control.x > 0.f)
		{
			if (!m_ppgasmask_drops_ready && !m_ppgasmask_drops_failed)
			{
				m_ppgasmask_drops_ready = ppgasmask_drops_init();
				if (!m_ppgasmask_drops_ready)
				{
					m_ppgasmask_drops_failed = TRUE;
					VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: gasmask drops setup failed, droplets disabled");
				}
			}
			if (m_ppgasmask_drops_ready)
			{
				//	Blender_gasmask_drops.cpp's single element: reads
				//	pp_chain_src(), writes pp_chain_dst(), flips - same ping-
				//	pong shape as dudv above.
				const float t = Device.fTimeGlobal;

				r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
				RenderScopeVK.ClearNextOpen("pp_chain gasmask drops", 0.f);
				RCache.set_VS(g_ppgasmask_drops_vs);
				r5_set_pass(g_ppgasmask_drops_state, g_ppgasmask_drops_ps, "r5_gasmask_drops",
				            &g_ppgasmask_drops_table, g_ppgasmask_drops_tex[m_pp_chain]);
				RCache.set_c("drops_control", ps_r2_drops_control.x, ps_r2_drops_control.y,
				             ps_r2_drops_control.z, 0.f);
				RCache.set_c("mask_control", ps_r2_mask_control.x, ps_r2_mask_control.y,
				             ps_r2_mask_control.z, ps_r2_mask_control.w);
				//	R4's cl_times::setup verbatim - no R5 auto-binder for
				//	'timers' (ppgasmask_drops_init's own header comment).
				RCache.set_c("timers", t, t * 10.f, t / 10.f, _sin(t));
				//	R4's own screen quad in device pixels: the mounted vertex body maps
				//	them to clip space through the extent uploaded with them.
				r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
				                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
				pp_chain_flip();
			}
		}
	}

	//	Night vision. R4's exact gate ps_r2_nightvision > 0, R4's position
	//	verbatim - after gasmask, before heat vision. See nightvision_init's
	//	own header comment for the unit-latch reasoning and the element-
	//	selection-by-value citation.
	if (ps_r2_nightvision > 0)
	{
		if (!m_nightvision_ready && !m_nightvision_failed)
		{
			m_nightvision_ready = nightvision_init();
			if (!m_nightvision_ready)
			{
				m_nightvision_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: nightvision setup failed, night vision disabled");
			}
		}
		if (m_nightvision_ready)
		{
			const u32 gen = u32(clampr(ps_r2_nightvision, 1, 3)) - 1;
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain nightvision", 0.f);
			RCache.set_VS(g_nightvision_vs[gen]);
			r5_set_pass(g_nightvision_state[gen], g_nightvision_ps[gen], "r5_nightvision",
			            &g_nightvision_table[gen], g_nightvision_tex[gen][m_pp_chain]);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}
	}

	//	Heat vision. R4's exact gate ps_r2_heatvision > 0, R4's position
	//	verbatim - after night vision, before fake scope. See heatvision_init's
	//	own header comment for why a clean fail-to-compile here is "the same
	//	inert result as R4" on this corpus.
	if (ps_r2_heatvision > 0)
	{
		if (!m_heatvision_ready && !m_heatvision_failed)
		{
			m_heatvision_ready = heatvision_init();
			if (!m_heatvision_ready)
			{
				m_heatvision_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: heatvision setup failed (heatvision.ps not in this "
				    "install), heat vision disabled");
			}
		}
		if (m_heatvision_ready)
		{
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain heatvision", 0.f);
			RCache.set_VS(g_heatvision_vs);
			r5_set_pass(g_heatvision_state, g_heatvision_ps, "r5_heatvision", &g_heatvision_table,
			            g_heatvision_tex[m_pp_chain]);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}
	}

	//	Fake scope. R4's exact gate scope_fake_enabled, R4's position verbatim
	//	- after heat vision, before SMAA. See fakescope_init's own header
	//	comment for the same corpus-absence reasoning as heat vision above.
	if (scope_fake_enabled)
	{
		if (!m_fakescope_ready && !m_fakescope_failed)
		{
			m_fakescope_ready = fakescope_init();
			if (!m_fakescope_ready)
			{
				m_fakescope_failed = TRUE;
				VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp_chain: fakescope setup failed (fakescope.ps not in this "
				    "install), fake scope disabled");
			}
		}
		if (m_fakescope_ready)
		{
			r5_set_single_RT(pp_chain_dst()->pRT, nullptr);
			RenderScopeVK.ClearNextOpen("pp_chain fakescope", 0.f);
			RCache.set_VS(g_fakescope_vs);
			r5_set_pass(g_fakescope_state, g_fakescope_ps, "r5_fakescope", &g_fakescope_table,
			            g_fakescope_tex[m_pp_chain]);
			//	BLOCK finding 2: the corpus reflection has no R4-style auto-
			//	binder (R_constant.handler stays null -
			//	Blender_Recorder_StandartBinding.cpp's r_Constant registry has
			//	no R5 port), so every constant fakescope.ps declares must be
			//	uploaded here by name, set_c-by-name idiom every other corpus
			//	stage above already uses. Read PER FRAME from the SAME
			//	cvar/engine state R4's own binders read - these globals are
			//	game-owned, never cached here across frames.
			extern float scope_scrollpower, scope_innerblur, scope_outerblur, scope_brightness;
			//	Binder_fakescope_params, Blender_Recorder_StandartBinding.cpp
			RCache.set_c("fakescope_params1", scope_scrollpower, scope_innerblur, scope_outerblur,
			             scope_brightness);
			extern float scope_ca, scope_fog_attack, scope_fog_mattack, scope_fog_travel;
			//	Binder_fakescope_ca, Blender_Recorder_StandartBinding.cpp
			RCache.set_c("fakescope_params2", scope_ca, scope_fog_attack, scope_fog_mattack,
			             scope_fog_travel);
			extern float scope_radius, scope_fog_radius, scope_fog_sharp;
			//	Binder_fakescope_params3, Blender_Recorder_StandartBinding.cpp
			//	- w is a literal 0.f in R4 too (scope_drift_amount, commented
			//	out there since), not this port's gap to fill.
			RCache.set_c("fakescope_params3", scope_radius, scope_fog_radius, scope_fog_sharp, 0.f);
			//	Binder_hud_params, Blender_Recorder_StandartBinding.cpp - same
			//	ShadersExternalData field R5 already reads verbatim at r5.cpp.
			RCache.set_c("m_hud_params", g_pGamePersistent->m_pGShaderConstants->hud_params);
			//	Eye_position_lerp/eye_direction_lerp: R4's per-frame
			//	exponential smoothing towards the live camera (cl_eye_PL/
			//	cl_eye_DL, Blender_Recorder_StandartBinding.cpp) - each binder
			//	instance owns ONE persistent Fvector and re-lerps it every
			//	setup() call, so the smoothing rate is genuinely per-FRAME, not
			//	per-second (R4's own quirk, kept verbatim). Function-local
			//	statics stand in for the binders' own persistent members.
			extern float scope_fog_interp;
			static Fvector s_fakescope_eye_pos_lerp, s_fakescope_eye_dir_lerp;
			s_fakescope_eye_pos_lerp.lerp(s_fakescope_eye_pos_lerp, Device.vCameraPosition,
			                              scope_fog_interp);
			s_fakescope_eye_dir_lerp.lerp(s_fakescope_eye_dir_lerp, Device.vCameraDirection,
			                              scope_fog_interp);
			RCache.set_c("eye_position_lerp", s_fakescope_eye_pos_lerp.x, s_fakescope_eye_pos_lerp.y,
			             s_fakescope_eye_pos_lerp.z, 1.f);
			RCache.set_c("eye_direction_lerp", s_fakescope_eye_dir_lerp.x, s_fakescope_eye_dir_lerp.y,
			             s_fakescope_eye_dir_lerp.z, 0.f);
			//	screen_res and m_VP were the two fakescope.ps constants this
			//	draw left unset (gamedata/shaders/r3/fakescope.ps -
			//	night_vision.h's aspect_ratio_correction() and the
			//	eye_velocity mul(m_VP, ...) pair) - garbage/stale values in
			//	whatever pass last wrote those
			//	slots, read back here every frame phase_pp_chain runs (menu
			//	frames included, since R5 always runs phase_pp_chain), which is
			//	what both the vanilla weapon-end garbage and the GAMMA blue
			//	menu symptom trace back to. R4's exact per-frame values
			//	(Blender_Recorder_StandartBinding.cpp): binder_screen_res
			//	(registered) uploads (dwWidth, dwHeight, 1/dwWidth,
			//	1/dwHeight); binder_vp (BIND_DECLARE(vp), registered) uploads
			//	xforms.m_vp = mul(m_p, m_v), the SAME value as
			//	Device.mFullTransform (xrEngine/device.cpp: mul(mProject,
			//	mView), and CHudInitializer.cpp keeps mFullTransform synced to
			//	whichever view/proj pair is active) - this file's own
			//	established "set_c(\"m_VP\", Device.mFullTransform)" idiom
			//	already used by sunshafts_render's set_common lambda above,
			//	reused verbatim here rather than re-deriving.
			RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
			RCache.set_c("m_VP", Device.mFullTransform);
			//	R4's own screen quad in device pixels: the mounted vertex body maps
			//	them to clip space through the extent uploaded with them.
			r5_screen_quad_draw(float(Device.dwWidth), float(Device.dwHeight),
			                    Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f), color_rgba(0, 0, 0, 255));
			pp_chain_flip();
		}
	}

	//	Blur and pp_bloom write only their own targets and never call
	//	pp_chain_flip (see the blur comment above). DoF, LUT, gasmask
	//	dudv/drops, night vision, heat vision and fake scope above are the
	//	stages that can move m_pp_chain, each only when its own gate is
	//	live (LUT's gate is "always" - R4 gates it on nothing). This is
	//	every stage phase_pp_chain runs; SMAA and combine_final are
	//	separate functions with their own call sites.

	//	VK chain trace instrument: m_pp_chain's FINAL value for this
	//	frame - the single fact every downstream [m_pp_chain]-indexed list
	//	selection keys off - plus both physical ping-pong images, so a log
	//	diff shows whether this frame landed on rt_scene or rt_pp_scratch
	//	without re-deriving it from the flip count by hand. Expected: with
	//	DoF active m_pp_chain==0 (scene) on smear frames; without DoF,
	//	m_pp_chain==1 (pp_scratch), never smears (parity recount).
	static u32 s_chaintrace_ppchain_next = 0;
	if (r5_throttled(s_chaintrace_ppchain_next, 1000))
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK chain trace: pp_chain end m_pp_chain=%u scene=%p pp_scratch=%p",
		    m_pp_chain,
		    (void*)(rt_scene ? (VkImage)rt_scene->pTexture->surface_get_raw() : VK_NULL_HANDLE),
		    (void*)(rt_pp_scratch ? (VkImage)rt_pp_scratch->pTexture->surface_get_raw() : VK_NULL_HANDLE));
}

//////////////////////////////////////////////////////////////////////////
//	SMAA setup: the three MOUNTED r3 pass pairs - each its own vertex body and
//	pixel body reflected into one table - their states and their lists. Fails as
//	a unit - a half-built chain would blend against an unwritten weight map -
//	and the failure costs antialiasing alone: phase_smaa reports no draw and
//	phase_combine_final keeps reading rt_scene, which is the r2_smaa-off frame.
BOOL CRenderTarget::smaa_init()
{
	//	The preset the mounted bodies are being compiled AT, latched so
	//	phase_smaa can spot an r2_smaa change and rebuild. It is not applied
	//	here: SMAA_QUALITY is part of the ordinary engine define set
	//	r5_build_shader_defines emits from ps_smaa_quality and
	//	r5_pp_corpus_compile passes through, and pp_smaa_*.ps map it onto
	//	smaa.h's SMAA_PRESET_* themselves. 0 never reaches this function -
	//	phase_smaa gates on it - and any other value falls to LOW inside the
	//	shipped `#if !defined(SMAA_QUALITY)` chain.
	m_smaa_quality = ps_smaa_quality;

	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	The shared screen-space quad, built once. Before the shaders, because a
	//	mounted.vs that reflects a POSITIONT input is unbindable without it.
	if (!r5_screen_geom_ensure())
		return FALSE;

	//	One mounted.vs + one mounted.ps per pass, both reflected into that
	//	pass's single table (screen_res is read by both stages - see the block
	//	comment on the shared screen quad's own section). The VS handles go in
	//	and come back out so a preset rebuild recycles its three pool slots.
	auto pass_init = [](LPCSTR name, LPCSTR debug_name, R_constant_table& table,
	                    SVS*& out_vs, VkShaderModule& out_ps) -> BOOL
	{
		SVS* vs = r5_corpus_vs(name, debug_name, table, out_vs);
		if (!vs)
			return FALSE;
		out_vs = vs;
		out_ps = r5_pp_corpus_compile(name, table, debug_name);
		return VK_NULL_HANDLE != out_ps;
	};
	if (!pass_init("pp_smaa_ed", "r5_smaa_ed", g_smaa_ed_table, g_smaa_ed_vs, g_smaa_ed_ps) ||
	    !pass_init("pp_smaa_bc", "r5_smaa_bc", g_smaa_bc_table, g_smaa_bc_vs, g_smaa_bc_ps) ||
	    !pass_init("pp_smaa_nb", "r5_smaa_nb", g_smaa_nb_table, g_smaa_nb_vs, g_smaa_nb_ps))
		return FALSE;

	//	One state recipe per pass, and NOT r5_pp_fixed_function_state, which
	//	every other corpus stage in this file uses: that helper programs
	//	common_samplers.h's smp_* bank and hard-fails when none of them
	//	reflects. These three bodies sample exclusively through the
	//	LinearSampler/PointSampler that smaa.h declares for itself, so no
	//	smp_* name survives their reflection and the bank helper would reject
	//	them. Everything else in the recipe is that helper's, state for state.
	//
	//	DXC keeps only the sampler a given pass actually uses - edge detection
	//	samples through SMAASamplePoint alone, the other two through
	//	SMAASample/SMAASampleLevelZero alone - so each table carries exactly
	//	one of the names and both are programmed when present.
	//	The filters are the ones smaa.h's own (ignored) state blocks ask for.
	//	They are NOT R4's: r_dx10Sampler resolves by name against the
	//	reflection (Blender_Recorder_R3.cpp), and blender_smaa.cpp names
	//	smp_nofilter/smp_rtlinear, which these shaders do not declare - so on
	//	DX11 both slots keep whatever D3D last left there. Bilinear on
	//	areaTex/searchTex is load-bearing (SMAAArea and SMAASearchLength both
	//	index between texels), so guessing is not an option here.
	auto make_state = [](R_constant_table& table) -> vkState*
	{
		const R_constant* lin = table.get("LinearSampler");
		const R_constant* pnt = table.get("PointSampler");
		if (!lin && !pnt)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK SMAA: neither LinearSampler nor PointSampler in reflection");
			return nullptr;
		}
		SimulatorStates code;
		code.set_RS(D3DRS_ZENABLE, FALSE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		//	R4 stencils these passes (write 1 on edges, test EQUAL in the
		//	weight pass) purely to skip non-edge pixels. R5 has no stencil
		//	attachment in the post chain and both passes write every pixel
		//	anyway - the weight shader returns zero where no edge was found -
		//	so dropping it changes the picture not at all.
		//	ponytail: full-screen weight pass instead of R4's stencil-masked
		//	one. Attach a stencil aspect to the SMAA scope if the pass ever
		//	shows up in a frame capture as a real cost.
		code.set_RS(D3DRS_STENCILENABLE, FALSE);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		if (lin)
		{
			const u32 slot = u32(lin->samp.index);
			r5_set_sampler(code, slot, D3DTEXF_LINEAR);
		}
		if (pnt)
		{
			const u32 slot = u32(pnt->samp.index);
			r5_set_sampler(code, slot, D3DTEXF_POINT);
		}
		return vkState::Create(code);
	};
	g_smaa_ed_state = make_state(g_smaa_ed_table);
	g_smaa_bc_state = make_state(g_smaa_bc_table);
	g_smaa_nb_state = make_state(g_smaa_nb_table);
	if (!g_smaa_ed_state || !g_smaa_bc_state || !g_smaa_nb_state)
		return FALSE;

	//	The two lookup tables, by the names R4's blender uses
	//	(blender_smaa.cpp). They ship as install textures, not as a
	//	baked AreaTex.h/SearchTex.h, so the ordinary registry resolves them.
	if (!g_smaa_area)
		g_smaa_area.create("shaders\\smaa\\area_tex_dx11");
	if (!g_smaa_search)
		g_smaa_search.create("shaders\\smaa\\search_tex");

	auto bind = [](R_constant_table& table, STextureList*& list, LPCSTR name, CTexture* tex) -> BOOL
	{
		R_constant* C = table.get(name);
		if (!C)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK SMAA: '%s' missing from reflection", name);
			return FALSE;
		}
		if (!list)
			list = xr_new<STextureList>();
		list->push_back(std::make_pair(u32(C->samp.index), ref_texture(tex)));
		return TRUE;
	};
	//	(section (ii)): two immutable s_image sources, chain index 0/1 - see
	//	g_smaa_ed_tex's own declaration comment for why not one list mutated in
	//	place. rt_pp_scratch may not exist (m_ppchain_ok false); degrade slot 1
	//	to rt_scene too, matching final_init's identical guard below -
	//	m_pp_chain can only become 1 when m_ppchain_ok is true
	//	(phase_pp_chain's own gate), so this is defensive, not reachable.
	CTexture* chain_src[2] = {
		rt_scene->pTexture._get(),
		rt_pp_scratch ? rt_pp_scratch->pTexture._get() : rt_scene->pTexture._get(),
	};
	for (u32 c = 0; c < 2; ++c)
		if (!bind(g_smaa_ed_table, g_smaa_ed_tex[c], "s_image", chain_src[c]))
			return FALSE;
	if (!bind(g_smaa_bc_table, g_smaa_bc_tex, "s_edgetex", rt_smaa_edge->pTexture._get()) ||
	    !bind(g_smaa_bc_table, g_smaa_bc_tex, "s_areatex", g_smaa_area._get()) ||
	    !bind(g_smaa_bc_table, g_smaa_bc_tex, "s_searchtex", g_smaa_search._get()))
		return FALSE;
	for (u32 c = 0; c < 2; ++c)
		if (!bind(g_smaa_nb_table, g_smaa_nb_tex[c], "s_image", chain_src[c]) ||
		    !bind(g_smaa_nb_table, g_smaa_nb_tex[c], "s_blendtex", rt_smaa_blend->pTexture._get()))
			return FALSE;

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK SMAA: ready, preset %u", m_smaa_quality);
	return TRUE;
}

//	R4's phase_smaa (rendertarget_phase_smaa.cpp), pass for pass, in R4's slot:
//	after bloom has read the high image, before combine_2 grades the LDR. R4
//	runs these three on rt_Generic_0 and copies the result back over it; R5
//	writes rt_smaa_out and re-points phase_combine_final's s_image, which is
//	the same thing minus a full-screen CopyResource.
//
//	Everything here is at the ENGINE resolution (rt_scene's), never the
//	swapchain's: under borderless render-scale phase_combine_final is still the
//	only pass that stretches, so SMAA sees the image at the resolution the
//	aliasing is actually in and the upscale semantics are untouched.
void CRenderTarget::phase_smaa()
{
	//	Cleared first and unconditionally: every early return below has to
	//	leave combine_final on rt_scene.
	m_smaa_drew = FALSE;
	//	R4's gate, verbatim: `if (ps_smaa_quality)`. Off means off - no pass
	//	runs, no target is bound, nothing is cleared.
	//	m_bloom_ok is re-tested rather than trusted from Create: a failed
	//	final_init demotes it mid-session and sends the composite back to the
	//	swapchain, and rt_smaa_out has no consumer on that path.
	if (!Valid() || !m_bloom_ok || !m_smaa_ok || 0 == ps_smaa_quality)
		return;
	//	The visualiser must reach the screen as buffer values; antialiasing an
	//	instrument misreports which texel a value came from. Same reasoning as
	//	phase_bloom's debug skip.
	if (r__vkdebug_gbuffer)
		return;

	//	A changed r2_smaa preset is a changed SMAA_QUALITY define, which changes
	//	thresholds and loop bounds inside smaa.h, so the mounted pixel shaders
	//	have to be recompiled. Clearing the failed latch with them lets a preset
	//	that failed to compile be escaped by picking another. The adapter VS are
	//	preset-invariant but are recompiled anyway - r5_smaa_shutdown clears
	//	their tables, and their reflection has to be back in them - which is
	//	free after the first time (VK_ShaderCache) and slot-neutral (see
	//	r5_adapter_vs's `reuse`).
	if (m_smaa_ready && m_smaa_quality != ps_smaa_quality)
	{
		r5_smaa_shutdown();
		m_smaa_ready = FALSE;
		m_smaa_failed = FALSE;
	}
	if (!m_smaa_ready)
	{
		if (m_smaa_failed)
			return;
		m_smaa_ready = smaa_init();
		if (!m_smaa_ready)
		{
			m_smaa_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK SMAA: setup failed, antialiasing disabled");
			return;
		}
	}

	const float w = float(Device.dwWidth);
	const float h = float(Device.dwHeight);
	//	Each pass drives its OWN mounted r3.vs, not the engine's fullscreen
	//	triangle: the three p_smaa interpolant layouts differ from one another
	//	and none is that VS's p_screen shape. The shared screen quad supplies
	//	the FVF::TL vertices they consume.
	auto begin_pass = [&](ref_rt& dest, BOOL clear, SVS* vs)
	{
		r5_set_single_RT(dest->pRT, nullptr);
		if (clear)
			RenderScopeVK.ClearNextOpen("smaa begin", 0.f);
		RCache.set_VS(vs);
	};

	//	1: colour edge detection. R4 clears this target before drawing; both
	//	clears are kept even though every pixel is written, because a CLEAR
	//	load op costs less than the LOAD it replaces and it retires the
	//	question of what an untouched first frame holds. s_image reads whatever
	//	chain currently holds (section (ii)) - g_smaa_ed_tex[m_pp_chain], NOT a
	//	hardcoded rt_scene: m_pp_chain is 0 on every frame until a stage inside
	//	phase_pp_chain() calls pp_chain_flip(), so this is a no-op selection today
	//	and the required wiring for later.
	begin_pass(rt_smaa_edge, TRUE, g_smaa_ed_vs);
	r5_set_pass(g_smaa_ed_state, g_smaa_ed_ps, "r5_smaa_ed",
	            &g_smaa_ed_table, g_smaa_ed_tex[m_pp_chain]);
	RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
	r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(0, 0, 0, 255));

	//	2: blending weight calculation, against the area and search tables.
	begin_pass(rt_smaa_blend, TRUE, g_smaa_bc_vs);
	r5_set_pass(g_smaa_bc_state, g_smaa_bc_ps, "r5_smaa_bc",
	            &g_smaa_bc_table, g_smaa_bc_tex);
	RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
	r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(0, 0, 0, 255));

	//	3: neighbourhood blending. Writes every pixel, so no clear. Same
	//	chain-indexed s_image as the edge pass above - both read the
	//	pre-antialiasing image, not just the edge/weight intermediates.
	begin_pass(rt_smaa_out, FALSE, g_smaa_nb_vs);
	r5_set_pass(g_smaa_nb_state, g_smaa_nb_ps, "r5_smaa_nb",
	            &g_smaa_nb_table, g_smaa_nb_tex[m_pp_chain]);
	RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
	r5_screen_quad_draw(w, h, Fvector2().set(0.f, 0.f), Fvector2().set(1.f, 1.f),
	                    color_rgba(0, 0, 0, 255));

	m_smaa_drew = TRUE;
}

//	R4's combine_2: scene + bloom onto the swapchain, with Anomaly's optional
//	Uncharted2 curve and img_corrections. Owns the swapchain scope the UI
//	inherits, which is why its failure demotes the whole bloom path back to
//	the direct-swapchain composite rather than latching quietly.
void CRenderTarget::phase_combine_final()
{
	if (!Valid() || !m_bloom_ok)
		return;
	if (!m_final_ready)
	{
		if (m_final_failed)
			return;
		m_final_ready = final_init();
		if (!m_final_ready)
		{
			m_final_failed = TRUE;
			//	Demote: next frame the composite recompiles single-target and
			//	owns the swapchain again. The SCENE is lost to black for this
			//	one frame - the same cost composite_init's own failure carries -
			//	but the swapchain scope is reopened so everything after this
			//	call (flares, HUD 3D-UI, the game UI, the console) still lands
			//	on screen instead of recording into whatever offscreen scope
			//	bloom or SMAA left open.
			m_bloom_ok = FALSE;
			m_composite_ready = FALSE;
			RCache.set_RT_present();
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK combine_2: setup failed, composite returns to the swapchain");
			return;
		}
	}

	//	R4 re-tests the AA flag every frame and picks between two
	//	ALREADY-compiled elements - mirrored here as a lazily stood-up,
	//	independently latched pair. A compile failure degrades to the non-AA
	//	pipeline, logged once, rather than failing the whole combine the way
	//	final_init()'s own failure does above: the AA flag is a user-toggleable
	//	cvar, not a boot-time capability, so a setup failure must not cost
	//	the swapchain.
	const bool r2_aa_requested = ps_r2_ls_flags.test(R2FLAG_AA);
	if (r2_aa_requested && !m_final_aa_ready && !m_final_aa_failed)
	{
		m_final_aa_ready = final_aa_init();
		if (!m_final_aa_ready)
		{
			m_final_aa_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated, "VK combine_2 aa: setup failed, r2_aa falls back to the non-AA combine");
		}
	}
	const bool use_aa = r2_aa_requested && m_final_aa_ready;

	const BOOL dbg = r__vkdebug_gbuffer ? TRUE : FALSE;
	//	PP hand-off, R4's PP_Complex fork: with an effector live this pass
	//	writes an offscreen LDR image instead of the swapchain, and phase_pp
	//	carries it the rest of the way. pp_begin answers FALSE unless it can
	//	guarantee that hand-off, so this is the ordinary swapchain path on
	//	every frame that has no effector.
	if (pp_begin())
	{
		r5_set_single_RT(rt_pp->pRT, nullptr);
	}
	else
		RCache.set_RT_present();
	//	The chainless list doubles as the visualiser's: either way s_bloom must
	//	not be read (not ready = undefined memory, visualiser = residue).
	//	m_smaa_drew picks the s_image source - rt_smaa_out on frames phase_smaa
	//	actually ran; otherwise m_pp_chain picks between rt_scene and
	//	rt_pp_scratch (section (ii)) - byte for byte the pre-SMAA binding
	//	today, since m_pp_chain is still 0 every frame until a stage flips it.
	const u32 aa = m_smaa_drew ? 1 : 0;
	//	VK chain trace instrument: the actual [chain][aa] indices this
	//	frame's final combine selects, plus the raw handle of the s_image
	//	it lands on - cross-reference against the pp_chain-end and taa-
	//	resolve trace lines (same 1 Hz window) to confirm the smear
	//	frame's sampled image is genuinely rt_scene, not a selection bug.
	static u32 s_chaintrace_final_next = 0;
	if (r5_throttled(s_chaintrace_final_next, 1000))
	{
		ref_rt& img_for_log = (aa && rt_smaa_out) ? rt_smaa_out : (m_pp_chain ? rt_pp_scratch : rt_scene);
		VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK chain trace: final combine chain=%u aa=%u s_image=%p",
		    m_pp_chain, aa,
		    (void*)(img_for_log ? (VkImage)img_for_log->pTexture->surface_get_raw() : VK_NULL_HANDLE));
	}
	//	Mblur's runtime half, hoisted above the branch because every mounted
	//	arm carries mblur.h's globals. See the upload block below for the full
	//	gate.
	const bool mblur_on =
		ps_r2_anomaly_flags.test(R2_AN_FLAG_MBLUR) && RImplementation.m_history_valid;
	//	Base-vertex index of the mounted quad inside the shared dynamic
	//	stream, handed back by RCache.Vertex.Lock and consumed by the Render at
	//	the tail of this function. Stays zero on the visualiser arm, which
	//	draws the vertex-id fullscreen triangle and never touches the stream.
	u32 quad_offset = 0;
	//	The visualiser takes precedence: it is a pure copy with no AA, no
	//	grading and no bloom, and it is the ONLY arm that draws the fullscreen
	//	triangle. Both mounted arms below share R4's dynamic quad and the same
	//	closure uploads; they differ only in which element they bind.
	if (dbg)
	{
		//	Buffer values to the screen, nothing applied.
		RCache.set_States(g_final_copy_state);
		RCache.set_VS(g_comp_vs);
		RCache.set_PS((ID3DPixelShader*)g_final_copy_ps, "r5_combine_final_copy");
		RCache.set_Constants(&g_final_copy_table);
		RCache.set_Textures(g_final_copy_tex[m_pp_chain][aa]);
	}
	else
	{
		//	R4's OWN dynamic quad, r4_rendertarget_phase_combine.cpp verbatim:
		//	four transformed-position vertices spanning pixel [EPS, w+EPS] x
		//	[EPS, h+EPS], uv0 running p0 to p1, and the six star taps at a
		//	constant per-axis texel delta off uv0. Nothing here pre-transforms
		//	or pre-offsets anything - the mounted stub_notransform_aa_AA.vs
		//	does its own `I.P.xy += 0.5` and screen_res.zw NDC map, exactly as
		//	it does under R4.
		//	Streamed per frame rather than built once because R4 streams it per
		//	frame and because p0/p1/ddw/ddh are all functions of the current
		//	back-buffer extent; a cached buffer would need its own resize
		//	invalidation for no gain at four vertices.
		struct v_aa
		{
			Fvector4 p;
			Fvector2 uv0;
			Fvector2 uv1;
			Fvector2 uv2;
			Fvector2 uv3;
			Fvector2 uv4;
			Fvector4 uv5;
			Fvector4 uv6;
		};
		//	R4's own assertion: the struct above and the FVF final_init
		//	declared must agree, or every vertex past the first reads shifted.
		VERIFY(sizeof(v_aa) == g_final_geom->vb_stride);
		const float qw = float(Device.dwWidth), qh = float(Device.dwHeight);
		const float ddw = 1.f / qw, ddh = 1.f / qh;
		Fvector2 q0, q1;
		q0.set(.5f / qw, .5f / qh);
		q1.set((qw + .5f) / qw, (qh + .5f) / qh);
		v_aa* pv = (v_aa*)RCache.Vertex.Lock(4, g_final_geom->vb_stride, quad_offset);
		//	One writer for all four corners: R4 spells the identical
		//	uv1..uv6 arithmetic out four times, and every line of it is the
		//	same function of that corner's own (u, v).
		auto corner = [&](float px, float py, float u, float v)
		{
			pv->p.set(px, py, EPS, 1.f);
			pv->uv0.set(u, v);
			pv->uv1.set(u - ddw, v - ddh);
			pv->uv2.set(u + ddw, v + ddh);
			pv->uv3.set(u + ddw, v - ddh);
			pv->uv4.set(u - ddw, v + ddh);
			pv->uv5.set(u - ddw, v, v, u + ddw);
			pv->uv6.set(u, v - ddh, v + ddh, u);
			++pv;
		};
		corner(EPS, qh + EPS, q0.x, q1.y);
		corner(EPS, EPS, q0.x, q0.y);
		corner(qw + EPS, qh + EPS, q1.x, q1.y);
		corner(qw + EPS, EPS, q1.x, q0.y);
		RCache.Vertex.Unlock(4, g_final_geom->vb_stride);

		//	R4 picks between two already-compiled elements every frame. The
		//	distorted one is chosen only when distortion work actually exists
		//	this frame, not merely because the target does.
		const u32 aa_element = RImplementation.m_distort_active ? FinalAADistort : FinalAAPlain;
		R5FinalAAPass& aa_pass = g_final_aa[aa_element];
		if (use_aa)
		{
			RCache.set_States(aa_pass.state);
			RCache.set_VS(aa_pass.vs);
			RCache.set_PS((ID3DPixelShader*)aa_pass.ps, "r5_combine_final_aa");
			RCache.set_Constants(&aa_pass.table);
			RCache.set_Textures(m_bloomchain_ready ? aa_pass.tex[m_pp_chain][aa]
			                                       : aa_pass.tex_nb[m_pp_chain][aa]);
		}
		else
		{
			RCache.set_States(g_final_state);
			//	The mounted VS declares a real vertex input, so this arm MUST
			//	bind geometry - an unset declaration is a pipeline-build gap, not
			//	an implicit fullscreen triangle.
			RCache.set_VS(g_final_vs);
			RCache.set_PS((ID3DPixelShader*)g_final_ps, "r5_combine_final");
			RCache.set_Constants(&g_final_table);
			RCache.set_Textures(m_bloomchain_ready ? g_final_tex[m_pp_chain][aa]
			                                       : g_final_tex_nb[m_pp_chain][aa]);
		}
		RCache.set_Geometry(g_final_geom);
		//	EVERY constant the mounted closure reads, by its corpus name. None
		//	of these arrive on their own: R_constant::handler is written only
		//	by CBlender_Compile::r_Constant, so a table built by
		//	r5_comp_compile/r5_pp_corpus_compile has no auto-binders at all and
		//	every value has to be pushed here. screen_res feeds BOTH mounted
		//	stages off one name: the .vs reads it out of common.h's
		//	static_globals for its own `I.P.xy * screen_res.zw` NDC map, and
		//	the .ps reads the same name. parse_vk merges them into one
		//	R_constant carrying a per-stage offset each, so a single set_c
		//	feeds both stages - this file's established cross-stage idiom.
		//	Pixel-side consumers: s_image's Load(int3(center * screen_res.xy,
		//	0)), apply_smart_clarity's pixel step, screenspace_common.h's
		//	ssfx_pixel_size and night_vision.h's aspect_ratio_correction().
		const float w = float(Device.dwWidth), h = float(Device.dwHeight);
		RCache.set_c("screen_res", w, h, 1.f / w, 1.f / h);
		//	Gbuffer_stage.h's gbuffer_load_data view-space reconstruction. R4's
		//	binder_pos_decompress_params verbatim (r5.cpp carries the same
		//	class, registered on the blender path this table is not on).
		const float vert_tan = -1.f * tanf(deg2rad(Device.fFOV / 2.f));
		const float horz_tan = -vert_tan / Device.fASPECT;
		RCache.set_c("pos_decompression_params", horz_tan, vert_tan,
		             (2.f * horz_tan) / w, (2.f * vert_tan) / h);
		//	"ssfx_jitter" needs no manual upload here, unlike the globals
		//	above: r5_corpus_shader_load's r5_attach_standard_binders wires
		//	this name to the DX/VK standard binder (Blender_Recorder_
		//	StandartBinding.cpp's ssfx_jitter class) on this exact table, and
		//	set_Constants already dispatched it before this call - a manual
		//	set_c here would overwrite that real value with a stale one.
		//	Common_functions.h's noise, reached through
		//	screenspace_debanding.h's own per-pixel direction hash. Same
		//	packing cl_times uses and the same call this file already makes for
		//	gasmask_drops.
		const float t = Device.fTimeGlobal;
		RCache.set_c("timers", t, t * 10.f, t / 10.f, _sin(t));
		//	Img_corrections.h. R4's own auto-binder values, which R5 already
		//	sourced from these same cvars.
		RCache.set_c("pp_img_corrections", ps_r2_img_exposure, ps_r2_img_gamma,
		             ps_r2_img_saturation, 1.f);
		RCache.set_c("pp_img_cg", ps_r2_img_cg.x, ps_r2_img_cg.y, ps_r2_img_cg.z, 1.f);
		//	Screenspace_lut.h's strength/group selector, all-zero by default
		//	which makes ssfx_lut_pp's closing lerp the identity - so a missing
		//	lut_atlas.dds costs nothing.
		RCache.set_c("ssfx_lut", ps_ssfx_lut);
		//	Night_vision.h's MCM-driven packing, read by compute_lens_mask
		//	(tube count, tube radius, flip-down scale) - the ONE thing
		//	combine_2_naa.ps uses that header for: bloom is suppressed inside
		//	the NVG tubes. Both all-zero by default, which resolves to no tube
		//	shape and therefore the plain blend_soft path.
		RCache.set_c("shader_param_7", ps_dev_param_7);
		RCache.set_c("shader_param_8", ps_dev_param_8);

		//	R4's own edge-AA globals, uploaded against the SELECTED element's
		//	table only - the non-AA closure declares none of them.
		if (use_aa)
		{
			RCache.set_c("e_barrier", ps_r2_aa_barier.x, ps_r2_aa_barier.y, ps_r2_aa_barier.z, 0.f);
			RCache.set_c("e_weights", ps_r2_aa_weight.x, ps_r2_aa_weight.y, ps_r2_aa_weight.z, 0.f);
			RCache.set_c("e_kernel", ps_r2_aa_kernel, ps_r2_aa_kernel, ps_r2_aa_kernel, 0.f);
		}
	}
	//	Mblur.h's three globals, shared by the AA and mounted arms (the copy
	//	arm reflects none of them, and set_c by name is a no-op for a name the
	//	bound table does not carry). The COMPILE-time half of the gate is R4's
	//	own: r5_build_shader_defines emits USE_MBLUR from R2_AN_FLAG_MBLUR, so
	//	with the flag off at init mblur.h compiles its `#ifndef USE_MBLUR`
	//	identity stub and these three names do not reflect at all. Toggling the
	//	flag mid-session therefore needs the same restart R4's own compile-time
	//	variant needs. The RUN-time half is m_history_valid, which R4 has no
	//	equivalent of: its static-local Matrix_previous/m_saved_viewproj carry
	//	whatever they default-construct to on the first frame after a level
	//	load. R5 has CaptureFrameHistory's own contract, so this consumer uses
	//	it - and because the mounted body has no runtime branch to skip mblur
	//	with, the OFF state is expressed as m_previous == m_current (an exactly
	//	zero texture-coordinate delta) PLUS a zero m_blur. m_previous is not
	//	left holding an unvalidated m_prev_full with only m_blur zeroed: a NaN
	//	in that matrix would survive the multiply, and NaN * 0 is NaN.
	Fmatrix mblur_prev = Device.mProject;
	if (mblur_on)
	{
		//	R4's Matrix_previous.mul(m_saved_viewproj, Device.mInvView) -
		//	m_saved_viewproj there is a static local holding LAST frame's
		//	Device.mFullTransform, which is exactly what CaptureFrameHistory
		//	latches into m_prev_full (r5.h/this file) one frame lagged.
		//	Device.mInvView is THIS frame's, live, shared xrEngine state - R4
		//	reads it live too.
		mblur_prev.mul(RImplementation.m_prev_full, Device.mInvView);
	}
	RCache.set_c("m_current", Device.mProject);
	RCache.set_c("m_previous", mblur_prev);
	//	R4_rendertarget_phase_combine.cpp verbatim: scale halves ps_r2_mblur to
	//	convert an NDC-space (span 2) delta into a UV-space (span 1) one, then
	//	divides by MBLUR_SAMPLES so the shader's per-step loop walks evenly
	//	spaced UV offsets from 0 to the full velocity. Y is negated for the
	//	NDC-up/UV-down flip.
	const float mblur_scale = mblur_on ? ps_r2_mblur / 2.f : 0.f;
	RCache.set_c("m_blur", mblur_scale / 12.f, -mblur_scale / 12.f, 0.f, 0.f);

	//	R4's "lvutner" upload, straight after m_blur in the same block: the
	//	combine_2 closures read mask_control (mask-displacement/glass-reflection
	//	arms), and with no upload here the name keeps whatever an earlier pass
	//	left in the constant ring. set_c by name is a no-op for a closure that
	//	does not declare it.
	RCache.set_c("mask_control", ps_r2_mask_control.x, ps_r2_mask_control.y, ps_r2_mask_control.z,
	             ps_r2_mask_control.w);

	//	Tonemap (tnmp_*) globals, R4_rendertarget_phase_combine.cpp verbatim.
	//	ps_r2_tnmp_onoff defaults to 0, and set_c by name is a no-op for a name
	//	the bound table does not carry, so default visuals are unchanged.
	RCache.set_c("tnmp_a", ps_r2_tnmp_a);
	RCache.set_c("tnmp_b", ps_r2_tnmp_b);
	RCache.set_c("tnmp_c", ps_r2_tnmp_c);
	RCache.set_c("tnmp_d", ps_r2_tnmp_d);
	RCache.set_c("tnmp_e", ps_r2_tnmp_e);
	RCache.set_c("tnmp_f", ps_r2_tnmp_f);
	RCache.set_c("tnmp_w", ps_r2_tnmp_w);
	RCache.set_c("tnmp_exposure", ps_r2_tnmp_exposure);
	RCache.set_c("tnmp_gamma", ps_r2_tnmp_gamma);
	RCache.set_c("tnmp_onoff", ps_r2_tnmp_onoff);

	//	The bloom-source capture gate. Emitted HERE, at the frame's own source
	//	pick, because every earlier site can only prove the SSFX shader file
	//	exists (r5_stubs.cpp's FS.exist probe) or that its targets allocated
	//	(ssfxbloom_init) - neither says which pyramid the composite actually
	//	samples.
	//	owner is what THIS draw reads. The mounted body's source pick is
	//	COMPILE-time, so ssfx_selected reads the reflection rather than the
	//	producer's readiness latch. The edge-AA bodies carry no such pick and
	//	always read core bloom. produced is the pyramid's own write stamp, not
	//	the session latch.
	//	Field names/order paired with R4's "R4 bloom source:" record
	//	(r4_rendertarget_phase_combine.cpp). Named "bloom source", NOT "bloom":
	//	"VK bloom:" already belongs to the legacy core chain's own setup lines
	//	in this file (bloom_init's reflection failures and "chain ready",
	//	phase_bloom's "setup failed") - a different record family answering a
	//	different question, and one grep must not return both shapes.
	//	On-change only, rate-limited to 1 Hz: a steady frame says nothing, a
	//	flapping one cannot outrun the throttle, and no change is ever lost -
	//	the cached word advances only on an emit.
	if (RenderDebug::Enabled())
	{
		//	Reason codes rather than string compares: the change detector below
		//	needs an exact identity for the decision, and a code is that
		//	identity. The table is the operator-facing wording, nothing else
		//	reads it.
		enum
		{
			reason_clean = 0,
			reason_visualiser,
			reason_svp_cleared,
			reason_producer_idle,
			reason_shader_absent,
			reason_aa_arm,
			reason_setup_failed,
			reason_pre_first_run,
			reason_chain_unavailable,
			reason_define_off,
		};
		static LPCSTR const reason_text[] = {
			"",
			"gbuffer visualiser - bloom bypassed",
			"svp frame cleared the pyramid",
			"producer idle this frame",
			"SSFX bloom option off - core producer owns bloom",
			"edge-AA reads core bloom",
			"ssfx producer setup failed",
			"ssfx producer pre-first-run",
			"bloom chain unavailable - composite blends nothing",
			"mounted shader does not reflect SSFX bloom - core producer owns bloom",
		};

		//	Two independent facts, deliberately not conflated. REFLECTION
		//	decides whether the SSFX pyramid is this draw's source at all: a
		//	ready pyramid the compiled body cannot see is not the source. The
		//	LIST PREDICATE decides whether core bloom rides the bound list,
		//	because s_bloom is carried only by the with-bloom variant.
		const bool core_bound = m_bloomchain_ready;
		const bool ssfx_bound = rt_ssfx_bloom1 &&
			(use_aa ? (g_final_aa[RImplementation.m_distort_active ? FinalAADistort : FinalAAPlain]
			               .table.get("s_ssfx_bloom") != nullptr)
			        : (g_final_table.get("s_ssfx_bloom") != nullptr));
		//	Reflection, NOT m_ssfxbloom_ready - see this block's own header.
		const bool ssfx_selected = !dbg && !use_aa && ssfx_bound;
		const bool produced = m_ssfxbloom_frame == Device.dwFrame;

		LPCSTR owner = "none";
		u32 reason = reason_clean;
		if (dbg)
			reason = reason_visualiser;
		else if (ssfx_selected)
		{
			owner = "ssfx";
			if (!produced)
				reason = RImplementation.m_svp_frame ? reason_svp_cleared : reason_producer_idle;
		}
		else if (!core_bound)
			reason = reason_chain_unavailable;
		else
		{
			owner = "core";
			reason = !RImplementation.o.ssfx_bloom ? reason_shader_absent
			       : use_aa                        ? reason_aa_arm
			       : !ssfx_bound                   ? reason_define_off
			       : m_ssfxbloom_failed            ? reason_setup_failed
			                                       : reason_pre_first_run;
		}

		const u32 state = (reason << 5) | (use_aa ? 1u : 0u) | (m_ssfxbloom_ready ? 2u : 0u) |
			(ssfx_bound ? 4u : 0u) | (produced ? 8u : 0u) | (core_bound ? 16u : 0u);
		static u32 s_bloom_state = 0xFFFFFFFFu;
		static u32 s_bloom_next = 0;
		if (state != s_bloom_state && r5_throttled(s_bloom_next, 1000))
		{
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK bloom source: owner=%s%s%s", owner,
			    reason_text[reason][0] ? " - " : "", reason_text[reason]);
			s_bloom_state = state;
		}
	}
	//	Gamma/brightness/contrast grading no longer applies here -
	//	r5_output_grade_apply() grades the swapchain AFTER UI, once per frame.
	//	TWO DRAW CONVENTIONS, one per geometry. Both mounted arms issue R4's
	//	own indexed call: base vertex quad_offset, min-index 0, four vertices,
	//	start-index 0, two triangles out of RCache.QuadIB. The visualiser keeps
	//	the vertex-id fullscreen triangle - no vertex buffer, no index buffer,
	//	one primitive.
	if (dbg)
		RCache.Render(D3DPT_TRIANGLELIST, 0, 1);
	else
		RCache.Render(D3DPT_TRIANGLELIST, quad_offset, 0, 4, 0, 2);
}

//////////////////////////////////////////////////////////////////////////
//	The actor/camera post-process. R4's r4_rendertarget_phase_PP.cpp ported as
//	it stands: the two mounted elements, the mounted
//	r3\stub_notransform_postpr.vs both use, and R4's own TL_2c3uv quad through
//	the shared dynamic vertex stream. Nothing about the geometry or the
//	interpolants is reconstructed engine-side any more.

//	R4's u_need_PP (r4_rendertarget_phase_PP.cpp), verbatim thresholds,
//	INCLUDING u_need_CM now that has wired the colour-map arm back through
//	(r5.h's R5_PPParams/CRenderTargetR5) - a .ppe that sets only colour maps
//	must still arm the pass. R4's commented-out _menu_pp is left commented-out
//	there too - the menu is handled by CCameraManager:: ApplyDevice, which
//	calls ResetPP instead of the setters whenever the main menu is up, so by
//	the time the values reach here the menu case is already the identity. R4's
//	postprocess vertex stream, matching what the mounted postprocess vertex
//	stub declares: a transformed position, two packed colours and three texture
//	coordinate pairs. Declared locally because the shared vertex structures
//	carry no specular-bearing transformed-literal variant. Stride is 48 bytes
//	and must stay that way - a mismatch shows up as shifted geometry rather
//	than as an error.
struct R5_TL_2c3uv
{
	Fvector4 p;
	u32 color0;
	u32 color1;
	Fvector2 uv[3];
	IC void set(float x, float y, u32 c0, u32 c1, float u0, float v0, float u1, float v1,
	            float u2, float v2)
	{
		p.set(x, y, EPS_S, 1.f);
		color0 = c0;
		color1 = c1;
		uv[0].set(u0, v0);
		uv[1].set(u1, v1);
		uv[2].set(u2, v2);
	}
};

//	The actor post-process, as two ELEMENTS rather than one shader with a
//	branch: the colour-mapped body is not a superset of the plain one - it maps
//	colour before the grain tail and feeds its gradient lookup from the
//	pre-grain image - so the two cannot share a pipeline.
//
//	Both pair with the mounted post-process vertex stub, one instance each
//	because a vertex reflection must resolve inside its own element's table.
//	That stub declares a real vertex stream, so both elements draw R4's own
//	geometry; one reference suffices since declaration and stride match.
//
//	The colour-mapped element is OPTIONAL: an install without that body keeps
//	the plain arm and simply never colour-maps. A null module IS the "no colour
//	map" state and the draw gates on it. Everything else here fails as a unit.
static VkShaderModule g_pp_ps = VK_NULL_HANDLE;
static vkState* g_pp_state = nullptr;
static R_constant_table g_pp_table;
static SVS* g_pp_vs = nullptr;
static STextureList* g_pp_tex = nullptr;
static ref_geom g_pp_geom;
static VkShaderModule g_ppcm_ps = VK_NULL_HANDLE;
static vkState* g_ppcm_state = nullptr;
static R_constant_table g_ppcm_table;
static SVS* g_ppcm_vs = nullptr;
//	Two ALTERNATING colour-map lists, never one mutated in place: a texture
//	list is rebound only when its POINTER changes, so an effector repointing
//	the gradients while the colour map stays armed would keep the previous
//	frame's gradients if only content changed. The plain list is exempt - its
//	content never changes after init.
static STextureList* g_ppcm_tex[2] = {nullptr, nullptr};
static u32 g_ppcm_cur = 0;
static u32 g_ppcm_grad0_slot = 0, g_ppcm_grad1_slot = 0;
static ref_texture g_pp_noise;
//	Grain frame state: the noise tile re-shifts at its own configured rate, not
//	once per frame.
static float g_pp_noise_time = 0.f;
static u32 g_pp_noise_shift_w = 0;
static u32 g_pp_noise_shift_h = 0;


static bool r5_pp_needed()
{
	if (r5_pp.blur > 0.001f || r5_pp.gray > 0.001f || r5_pp.noise > 0.001f)
		return true;
	if (r5_pp.duality_h > 0.001f || r5_pp.duality_v > 0.001f)
		return true;
	//	Color_base away from neutral grey. R4 compares each channel against
	//	0x7f with a tolerance of 2, which is what keeps pp_identity's 0x80 from
	//	counting as a live effector.
	if (_abs(int(color_get_R(r5_pp.color_base)) - 0x7f) > 2 ||
	    _abs(int(color_get_G(r5_pp.color_base)) - 0x7f) > 2 ||
	    _abs(int(color_get_B(r5_pp.color_base)) - 0x7f) > 2)
		return true;
	//	Color_add, R4's absolute 8-bit test on the float triple.
	if (_abs(int(r5_pp.color_add.x * 255)) > 2 || _abs(int(r5_pp.color_add.y * 255)) > 2 ||
	    _abs(int(r5_pp.color_add.z * 255)) > 2)
		return true;
	//	U_need_CM, verbatim threshold: influence alone arms the pass even when
	//	nothing else moved.
	if (r5_pp.cm_influence > 0.001f)
		return true;
	return false;
}

BOOL CRenderTarget::pp_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;

	//	Postprocess.ps - R4's E[0], the plain element - paired with the MOUNTED
	//	r3\stub_notransform_postpr.vs, which is the .vs postprocess.s names.
	//	Hard requirement.
	g_pp_vs = r5_corpus_vs("stub_notransform_postpr", "r5_pp_vs", g_pp_table, g_pp_vs);
	if (!g_pp_vs)
		return FALSE;
	g_pp_ps = r5_pp_corpus_compile("postprocess", g_pp_table, "r5_pp");
	if (VK_NULL_HANDLE == g_pp_ps)
		return FALSE;
	//	Smp_rtlinear: clamped bilinear on the LDR image. Bilinear is what makes
	//	set_blur a blur at all - the blur term in R4's r0/r1 pair lands the
	//	read between texels, so the filter averages the 2x2 (postprocess.s asks
	//	for clamp + f_linear on s_base0/s_base1). It also absorbs the render-
	//	scale upscale that combine_2 would otherwise have done into the
	//	swapchain. smp_linear WRAPS and keeps its mips: the noise tc spans
	//	screen_w/tile_w tiles, so clamping it would smear one row of
	//	fx\fx_noise2 across the whole frame, and that texture (unlike this
	//	file's ~30 render-target fetches) really does carry a mip chain - R4's
	//	common_samplers.h declares it MIN/MAG/MIP all LINEAR.
	//	r5_pp_prog_samplers programs exactly those two recipes by name, which
	//	is what the bespoke sampler block this replaces asked for by hand.
	if (!r5_pp_fixed_function_state(g_pp_table, "smp_rtlinear", g_pp_state))
		return FALSE;

	//	Postprocess.s's texture, through the ordinary registry.
	if (!g_pp_noise)
		g_pp_noise.create("fx\\fx_noise2");
	if (!g_pp_noise)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp: fx\\fx_noise2 missing");
		return FALSE;
	}

	//	Both elements read the same three inputs, at their OWN reflected slots.
	//	s_base0 and s_base1 both resolve to rt_pp: postprocess.s points both at
	//	$user$albedo, so the mounted body's two reads are two reads of one
	//	target (the duality offset between them is in the tc, not the source).
	//	s_base1 is bind-if-present for the same reason every other optional
	//	slot in this file is - DXC reflection only keeps names a body actually
	//	samples.
	auto bind_base = [this](R_constant_table& table, STextureList* list) -> BOOL
	{
		R_constant* c_b0 = table.get("s_base0");
		R_constant* c_b1 = table.get("s_base1");
		R_constant* c_nse = table.get("s_noise");
		if (!c_b0 || !c_nse)
		{
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp: 's_base0'/'s_noise' missing from reflection");
			return FALSE;
		}
		list->push_back(std::make_pair(u32(c_b0->samp.index), rt_pp->pTexture));
		if (c_b1)
			list->push_back(std::make_pair(u32(c_b1->samp.index), rt_pp->pTexture));
		list->push_back(std::make_pair(u32(c_nse->samp.index), g_pp_noise));
		return TRUE;
	};

	g_pp_tex = xr_new<STextureList>();
	if (!bind_base(g_pp_table, g_pp_tex))
		return FALSE;

	//	R4's g_postprocess, verbatim: the exact FVF code, the shared dynamic
	//	vertex stream and the shared quad index buffer. D3DFVF_SPECULAR is what
	//	carries v_postpr's second D3DCOLOR (Gray), and r5_decl_from_fvf handles
	//	it - so no hand-written element array. Shared by both elements: same
	//	stub, same declaration, same stride.
	g_pp_geom.create(D3DFVF_XYZRHW | D3DFVF_DIFFUSE | D3DFVF_SPECULAR | D3DFVF_TEX3,
	                 RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_pp_geom)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp: geometry creation failed");
		return FALSE;
	}

	//	Postprocess_cm.ps - R4's E[4]. Its own table/state and its own instance
	//	of the same mounted stub, because a different body reflects different
	//	slots and the vertex stage's reflection has to land in that element's
	//	own table; optional, per the globals' own header.
	g_ppcm_vs = r5_corpus_vs("stub_notransform_postpr", "r5_pp_cm_vs", g_ppcm_table, g_ppcm_vs);
	bool cm_ok = nullptr != g_ppcm_vs;
	if (cm_ok)
	{
		g_ppcm_ps = r5_pp_corpus_compile("postprocess_cm", g_ppcm_table, "r5_pp_cm");
		cm_ok = VK_NULL_HANDLE != g_ppcm_ps;
	}
	cm_ok = cm_ok && !!r5_pp_fixed_function_state(g_ppcm_table, "smp_rtlinear", g_ppcm_state);
	if (cm_ok)
	{
		R_constant* c_g0 = g_ppcm_table.get("s_grad0");
		R_constant* c_g1 = g_ppcm_table.get("s_grad1");
		cm_ok = c_g0 && c_g1;
		if (cm_ok)
		{
			//	Two lists, never one mutated in place - see the globals' own
			//	comment. Seeded from whatever cm_tex0/cm_tex1 currently resolve
			//	to (possibly null, which reads as the 1x1 transparent-black
			//	stand-in); phase_pp refreshes both entries every frame the CM
			//	arm is live.
			g_ppcm_grad0_slot = u32(c_g0->samp.index);
			g_ppcm_grad1_slot = u32(c_g1->samp.index);
			for (STextureList*& list : g_ppcm_tex)
			{
				list = xr_new<STextureList>();
				cm_ok = bind_base(g_ppcm_table, list) && cm_ok;
				list->push_back(std::make_pair(g_ppcm_grad0_slot, r5_pp.get_cm_tex0()));
				list->push_back(std::make_pair(g_ppcm_grad1_slot, r5_pp.get_cm_tex1()));
			}
		}
	}
	if (!cm_ok)
	{
		//	Retired rather than half-live: phase_pp gates the CM arm on
		//	g_ppcm_ps, so a null module IS the "no colour map" state.
		r5_destroy_module(g_ppcm_ps);
		for (STextureList*& list : g_ppcm_tex)
			xr_delete(list);
		g_ppcm_table.clear();
		r5_release_state(g_ppcm_state);
		g_ppcm_vs = nullptr;
		VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK pp: colour-map element unavailable - postprocess runs without it");
	}

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK pp: ready");
	return TRUE;
}

BOOL CRenderTarget::pp_begin()
{
	m_pp_active = FALSE;
	//	Suppressed under the visualiser for the reason every other grading pass
	//	is: an instrument frame must reach the screen as buffer values.
	if (!rt_pp || r__vkdebug_gbuffer || !r5_pp_needed())
		return FALSE;
	if (!m_pp_ready)
	{
		if (m_pp_failed)
			return FALSE;
		m_pp_ready = pp_init();
		if (!m_pp_ready)
		{
			m_pp_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK pp: setup failed, actor post-process disabled");
			return FALSE;
		}
	}
	m_pp_active = TRUE;
	return TRUE;
}

void CRenderTarget::phase_pp()
{
	if (!m_pp_active)
		return;
	m_pp_active = FALSE;

	//	R4's u_calc_tc_duality_ss, verbatim, down to the r0/r1 and l0/l1
	//	endpoint pairs the vertex fill below writes to the quad's four corners
	//	exactly as R4 does.
	//	R4's `if (dwHeight != Device.dwHeight) param_blur = 1.f` is here too:
	//	off-native render scale forces the full one-texel blur, which is what
	//	turns this pass into the upscale filter at the same time.
	const float rt_w = float(m_width);
	const float rt_h = float(m_height);
	const float blur = (m_height != Device.dwHeight) ? 1.f : r5_pp.blur;
	const float dual_u = r5_pp.duality_h * 0.5f;
	const float dual_v = r5_pp.duality_v * 0.5f;
	const Fvector2 shift = {0.5f / rt_w * blur, 0.5f / rt_h * blur};
	const Fvector2 p0 = {0.5f / rt_w + shift.x, 0.5f / rt_h + shift.y};
	const Fvector2 p1 = {(rt_w + 0.5f) / rt_w + shift.x, (rt_h + 0.5f) / rt_h + shift.y};
	const Fvector2 r0 = p0;
	const Fvector2 r1 = {p1.x - dual_u, p1.y - dual_v};
	const Fvector2 l0 = {p0.x + dual_u, p0.y + dual_v};
	const Fvector2 l1 = p1;

	//	R4's u_calc_tc_noise, state and all. The tile is re-shifted at
	//	param_noise_fps rather than per frame, which is what gives the grain its
	//	characteristic low frame rate instead of a shimmer.
	u32 tw = 1, th = 1;
	if (g_pp_noise)
	{
		const u32 nw = g_pp_noise->get_Width();
		const u32 nh = g_pp_noise->get_Height();
		if (nw && nh)
		{
			tw = u32(iCeil(float(nw) * r5_pp.noise_scale + EPS_S));
			th = u32(iCeil(float(nh) * r5_pp.noise_scale + EPS_S));
		}
	}
	if (!tw) tw = 1;
	if (!th) th = 1;
	g_pp_noise_time -= Device.fTimeDelta;
	if (g_pp_noise_time < 0.f)
	{
		g_pp_noise_shift_w = u32(::Random.randI(s32(tw)));
		g_pp_noise_shift_h = u32(::Random.randI(s32(th)));
		const float fps_time = 1.f / r5_pp.noise_fps;
		while (g_pp_noise_time < 0.f)
			g_pp_noise_time += fps_time;
	}
	const float n_u = (float(g_pp_noise_shift_w) + 0.5f) / float(tw);
	const float n_v = (float(g_pp_noise_shift_h) + 0.5f) / float(th);
	//	Integer division, R4's: cnt is whole tiles across the screen.
	const float n_span_u = float(Device.dwWidth / tw) + 1.f;
	const float n_span_v = float(Device.dwHeight / th) + 1.f;

	//	R4's own draw order: the presented target and the fixed-function state
	//	first, then the vertex stream, then the declaration-bearing binds.

	//	Pick R4's E[4] element only when armed (its u_need_CM threshold,
	//	matching r5_pp_needed's own gate) and refresh its two grad entries from
	//	whatever cm_tex0/cm_tex1 currently resolve to - ping-ponging the
	//	pointer is what forces CBackend::set_Textures to see a real change; see
	//	g_ppcm_tex's own comment for why content alone is not enough. A null
	//	g_ppcm_ps means the element never compiled, so the plain arm runs and
	//	the colour map is simply absent.
	const bool cm_armed = r5_pp.cm_influence > 0.001f && VK_NULL_HANDLE != g_ppcm_ps;
	STextureList* pp_tex = g_pp_tex;
	if (cm_armed)
	{
		STextureList* list = g_ppcm_tex[g_ppcm_cur];
		g_ppcm_cur ^= 1;
		for (auto& kv : *list)
		{
			if (kv.first == g_ppcm_grad0_slot)
				kv.second = r5_pp.get_cm_tex0();
			else if (kv.first == g_ppcm_grad1_slot)
				kv.second = r5_pp.get_cm_tex1();
		}
		pp_tex = list;
	}
	RCache.set_RT_present();
	RCache.set_States(cm_armed ? g_ppcm_state : g_pp_state);
	//	R4's TL_2c3uv fill, verbatim. The quad is in PIXEL space of the
	//	PRESENTED target and the mounted stub maps it through screen_res - the
	//	+0.5 bias and the y flip are the stub's own, not reproduced here.
	//	gblend/nblend are R4's 8-bit alpha packing, and subst_alpha puts them
	//	in the two D3DCOLORs the stub swizzles.bgra on the way in.
	const int gblend = clampr(iFloor((1.f - r5_pp.gray) * 255.f), 0, 255);
	const int nblend = clampr(iFloor((1.f - r5_pp.noise) * 255.f), 0, 255);
	const u32 p_color = subst_alpha(r5_pp.color_base, u32(nblend));
	const u32 p_gray = subst_alpha(r5_pp.color_gray, u32(gblend));
	const float _w = float(Device.dwWidth);
	const float _h = float(Device.dwHeight);
	const float du = ps_r1_pps_u, dv = ps_r1_pps_v;
	//	R4's n0/n1 (u_calc_tc_noise): n1 = n0 + (whole tiles across + 1).
	const float n1_u = n_u + n_span_u;
	const float n1_v = n_v + n_span_v;

	u32 Offset = 0;
	R5_TL_2c3uv* pv = (R5_TL_2c3uv*)RCache.Vertex.Lock(4, g_pp_geom.stride(), Offset);
	pv->set(du + 0.f, dv + _h, p_color, p_gray, r0.x, r1.y, l0.x, l1.y, n_u, n1_v);
	pv++;
	pv->set(du + 0.f, dv + 0.f, p_color, p_gray, r0.x, r0.y, l0.x, l0.y, n_u, n_v);
	pv++;
	pv->set(du + _w, dv + _h, p_color, p_gray, r1.x, r1.y, l1.x, l1.y, n1_u, n1_v);
	pv++;
	pv->set(du + _w, dv + 0.f, p_color, p_gray, r1.x, r0.y, l1.x, l0.y, n1_u, n_v);
	pv++;
	RCache.Vertex.Unlock(4, g_pp_geom.stride());

	//	Set_Geometry BEFORE set_VS, for the reason r5_corpus_vs's header gives:
	//	a mounted VS has a NON-empty input signature and the pipeline pairs it
	//	against the bound declaration.
	RCache.set_Geometry(g_pp_geom);
	RCache.set_VS(cm_armed ? g_ppcm_vs : g_pp_vs);
	RCache.set_PS((ID3DPixelShader*)(cm_armed ? g_ppcm_ps : g_pp_ps), cm_armed ? "r5_pp_cm" : "r5_pp");
	RCache.set_Constants(cm_armed ? &g_ppcm_table : &g_pp_table);
	RCache.set_Textures(pp_tex);
	//	The mounted stub reads screen_res.zw to reach clip space. R4 feeds it
	//	from Device.dwWidth/dwHeight (cl_screen_res,
	//	Blender_Recorder_StandartBinding.cpp), which is also the extent this
	//	pass's target has - phase_pp draws into the presented RT.
	RCache.set_c("screen_res", _w, _h, 1.f / _w, 1.f / _h);
	//	R4 uploads both unconditionally; c_colormap simply does not exist in
	//	the plain element's table, where set_c is a no-op.
	RCache.set_c("c_brightness", r5_pp.color_add.x, r5_pp.color_add.y, r5_pp.color_add.z, 0.f);
	RCache.set_c("c_colormap", r5_pp.cm_influence, r5_pp.cm_interpolate, 0.f, 0.f);
	RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

//////////////////////////////////////////////////////////////////////////
//	The DEFER_RAIN set. Compile the three passes, program their states, and
//	resolve the flowing-water map. Fails as a unit; failure costs wetness
//	alone (the latch pattern every other pass uses).

//	Rain pass state: one mounted pixel module, one mounted vertex module, one
//	reflection, one state and one resource list per element. Separate tables
//	are required, not tidy - see rain_init() for why one shared vertex handle
//	would starve two of the three.
static VkShaderModule g_rain_patch_ps = VK_NULL_HANDLE;
static VkShaderModule g_rain_applyn_ps = VK_NULL_HANDLE;
static VkShaderModule g_rain_applyg_ps = VK_NULL_HANDLE;
static SVS* g_rain_patch_vs = nullptr;
static SVS* g_rain_applyn_vs = nullptr;
static SVS* g_rain_applyg_vs = nullptr;
static vkState* g_rain_patch_state = nullptr;
static vkState* g_rain_applyn_state = nullptr;
static vkState* g_rain_applyg_state = nullptr;
static R_constant_table g_rain_patch_table;
static R_constant_table g_rain_applyn_table;
static R_constant_table g_rain_applyg_table;
static STextureList* g_rain_patch_tex = nullptr;
static STextureList* g_rain_applyn_tex = nullptr;
static STextureList* g_rain_applyg_tex = nullptr;
//	R4's own quad stream for this family, shared by the three elements.
static ref_geom g_rain_geom;
//	Registry assets under their own logical names, created once and never
//	repointed. Their presence steers nothing.
static ref_texture g_waterfall;
static ref_texture g_watervol;


//	Retires everything the composite family and the post chain own: shader
//	modules, reflected tables, texture lists, geometry references and registry
//	textures. Every module here is a device object and must not outlive the
//	device; every list names a target the next create replaces.
//
//	ORDER REQUIREMENT: the shared vertex-module pool is drained first. After
//	that drain each pass's own vertex handle is a dangling pointer and may only
//	be cleared, never released a second time.
static void r5_composite_shutdown()
{
	//	The mounted scene combine retires with the composite family it
	//	replaced; its vertex handle is only nulled, the pool owns the module.
	r5_scene_combine_shutdown();

	if (g_comp_vs)
		g_comp_vs->~SVS();	//	unmanaged: module back through HWVK, members freed
	g_comp_vs = nullptr;
	r5_destroy_module(g_scene_debug_ps);
	xr_delete(g_scene_debug_tex);
	r5_release_state(g_scene_debug_state);
	g_env0 = 0;
	g_env1 = 0;
	g_sunmask = 0;
	g_sun_jitter = 0;
	g_material_lut = 0;

	//	Drains the shared vertex-module pool. Must precede every per-pass handle
	//	clear below.
	r5_adapter_vs_shutdown();
	//	The shared screen-space, metering and bloom vertex streams. Only the
	//	geometry references are dropped: the vertex and index buffers are the
	//	backend's shared dynamic stream and quad index buffer, not this file's to
	//	release. The screen quad is shared by every mounted full-screen pass, so
	//	it retires here and never in a single family's own shutdown.
	r5_screen_geom_destroy();
	r5_bloom_geom_destroy();

	//	Metering. The pixel module is this arm's to destroy; the vertex handle
	//	points into the pool already drained, and the state is released here
	//	(vkState is heap-allocated by vkState::Create, not placement-new'd).
	for (R5_LumPass* pass : {&g_lum_build, &g_lum_mid, &g_lum_final})
	{
		r5_destroy_module(pass->ps);
		pass->vs = nullptr;
		r5_release_state(pass->state);
		pass->table.clear();
		for (STextureList*& list : pass->tex)
			xr_delete(list);
	}

	//	The mounted accumulation elements, the stencil volume mask that confines
	//	them, and the light-volume hulls they all draw.
	for (R5AccumPass* pass : {&g_accum_pt_unshadowed, &g_accum_pt_shadowed, &g_accum_pt_transluent,
	                          &g_accum_sp_unshadowed, &g_accum_sp_shadowed, &g_accum_sp_normal,
	                          &g_accum_reflected, &g_accum_mask, &g_accum_marker_clear})
	{
		r5_destroy_module(pass->ps);
		for (VkShaderModule& m : pass->ps_bucket)
			r5_destroy_module(m);
		pass->vs = nullptr;
		r5_release_state(pass->state);
		pass->table.clear();
		for (STextureList*& list : pass->tex)
			xr_delete(list);
		pass->cur = 0;
		pass->slot_lmap = R5_ACCUM_NO_SLOT;
		pass->slot_smap = R5_ACCUM_NO_SLOT;
	}
	r5_light_volume_geom_destroy();

	//	The depth-downsample element retires with the AO family it serves. The
	//	vertex handle points into the pool already drained above, so only the
	//	dangling pointer is cleared here; a surviving pixel module would be a
	//	validation error at device teardown.
	r5_destroy_module(g_halfdepth_ps);
	g_halfdepth_table.clear();
	for (STextureList*& list : g_halfdepth_tex)
		xr_delete(list);
	r5_release_state(g_halfdepth_state);
	g_halfdepth_vs = nullptr;

	r5_destroy_module(g_ssao_ps);
	g_ssao_table.clear();
	for (STextureList*& list : g_ssao_tex)
		xr_delete(list);
	r5_release_state(g_ssao_state);
	g_ssao_vs = nullptr;
	for (ref_texture& t : g_ssao_jitter)
		t = 0;
	g_ssao_jitter_mipped = 0;
	g_ssao_jitter_ready = FALSE;
	r5_destroy_module(g_ssao_cs);
	g_ssao_cs_table.clear();
	xr_delete(g_ssao_cs_tex);

	r5_destroy_module(g_minmax_ps);
	g_minmax_table.clear();
	xr_delete(g_minmax_tex);
	r5_release_state(g_minmax_state);
	g_minmax_vs = nullptr;
	g_minmax_geom.destroy();

	for (VkShaderModule* m : {&g_bloom_build_ps, &g_bloom_filter_ps, &g_bloom_fast_ps})
		r5_destroy_module(*m);
	g_bloom_build_table.clear();
	g_bloom_filter_table.clear();
	g_bloom_fast_table.clear();
	xr_delete(g_bloom_build_tex);
	for (STextureList*& list : g_bloom_filter_tex)
		xr_delete(list);
	for (STextureList*& list : g_bloom_fast_tex)
		xr_delete(list);
	r5_release_state(g_bloom_build_state);
	r5_release_state(g_bloom_filter_state);
	r5_release_state(g_bloom_fast_state);
	g_bloom_build_vs = nullptr;
	g_bloom_filter_vs = nullptr;
	g_bloom_fast_vs = nullptr;

	for (VkShaderModule* m : {&g_final_ps, &g_final_copy_ps})
		r5_destroy_module(*m);
	g_final_table.clear();
	g_final_copy_table.clear();
	for (STextureList*(&row)[2] : g_final_tex)
		for (STextureList*& list : row)
			xr_delete(list);
	for (STextureList*(&row)[2] : g_final_tex_nb)
		for (STextureList*& list : row)
			xr_delete(list);
	for (STextureList*(&row)[2] : g_final_copy_tex)
		for (STextureList*& list : row)
			xr_delete(list);
	//	Both edge-AA elements. The vertex handles are borrowed from the pool
	//	its own shutdown drains first, so only the dangling pointers are left
	//	to clear here - the same contract the non-AA vertex handle has.
	for (R5FinalAAPass& pass : g_final_aa)
	{
		r5_destroy_module(pass.ps);
		pass.table.clear();
		for (STextureList*(&row)[2] : pass.tex)
			for (STextureList*& list : row)
				xr_delete(list);
		for (STextureList*(&row)[2] : pass.tex_nb)
			for (STextureList*& list : row)
				xr_delete(list);
		r5_release_state(pass.state);
		pass.vs = nullptr;
	}
	r5_release_state(g_final_state);
	r5_release_state(g_final_copy_state);
	g_final_vs = nullptr;
	g_final_geom = 0;
	g_final_lut_atlas = 0;
	g_final_lens_dirt = 0;
	g_final_noise_1 = 0;

	//	The edge-antialias set retires with the rest of the post chain. Its own
	//	shutdown deliberately leaves the vertex handles and the quad alone, so
	//	they are cleared here: the pool drain above already reclaimed the slots
	//	and they must not be handed back as reusable.
	r5_smaa_shutdown();
	g_smaa_area = 0;
	g_smaa_search = 0;
	g_smaa_ed_vs = nullptr;
	g_smaa_bc_vs = nullptr;
	g_smaa_nb_vs = nullptr;

	r5_destroy_module(g_pp_ps);
	r5_destroy_module(g_ppcm_ps);
	g_pp_table.clear();
	g_ppcm_table.clear();
	xr_delete(g_pp_tex);
	for (STextureList*& list : g_ppcm_tex)
		xr_delete(list);
	r5_release_state(g_pp_state);
	r5_release_state(g_ppcm_state);
	g_pp_vs = nullptr;
	g_ppcm_vs = nullptr;
	g_pp_geom.destroy();
	g_pp_noise = 0;

	for (VkShaderModule* m : {&g_rain_patch_ps, &g_rain_applyn_ps, &g_rain_applyg_ps})
		r5_destroy_module(*m);
	g_rain_patch_table.clear();
	g_rain_applyn_table.clear();
	g_rain_applyg_table.clear();
	xr_delete(g_rain_patch_tex);
	xr_delete(g_rain_applyn_tex);
	xr_delete(g_rain_applyg_tex);
	r5_release_state(g_rain_patch_state);
	r5_release_state(g_rain_applyn_state);
	r5_release_state(g_rain_applyg_state);
	g_waterfall = 0;
	g_watervol = 0;
	g_rain_patch_vs = nullptr;
	g_rain_applyn_vs = nullptr;
	g_rain_applyg_vs = nullptr;
	g_rain_geom.destroy();

	//	Readback buffers are device objects too.
	r5_exposure_shutdown();
	r5_spot_shadow_probe_shutdown();
	r5_spot_map_stats_shutdown();
	r5_mv_probe_shutdown();
}


BOOL CRenderTarget::rain_init()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
		return FALSE;
	//	The noise table the mounted bodies may sample; built before the binds
	//	below so an element declaring a jitter slot has real content for it.
	if (!r5_ssao_jitter_ensure())
		return FALSE;

	//	The sunmask provider is created HERE rather than relied on from another
	//	pass's init, so a first rainy frame arriving before that pass ran does
	//	not latch rain off for the session over a provider that was merely not
	//	yet made.
	if (!g_sunmask)
		g_sunmask.create(r2_sunmask);

	//	One mounted vertex module PER element even though all three compile the
	//	same logical stub: the compile merges that stub's vertex constants into
	//	the consumer's own table, so sharing one handle would leave two of the
	//	three tables without them. An override that adds a vertex constant has
	//	to reach its own element.
	g_rain_patch_vs = r5_corpus_vs("stub_notransform_2uv", "r5_rain_patch_vs",
	                               g_rain_patch_table, g_rain_patch_vs);
	g_rain_applyn_vs = r5_corpus_vs("stub_notransform_2uv", "r5_rain_apply_n_vs",
	                                g_rain_applyn_table, g_rain_applyn_vs);
	g_rain_applyg_vs = r5_corpus_vs("stub_notransform_2uv", "r5_rain_apply_g_vs",
	                                g_rain_applyg_table, g_rain_applyg_vs);
	if (!g_rain_patch_vs || !g_rain_applyn_vs || !g_rain_applyg_vs)
		return FALSE;
	//	SMAP_size is the rain shelter map's own grid (s_smap). With no shelter
	//	map (m_rain_smap_size 0) the scope is a no-op and the configured size
	//	stands, which nothing samples.
	{
		R5SmapSizeScope smap(m_rain_smap_size);
		g_rain_patch_ps = r5_pp_corpus_compile("rain_patch_normal_nomsaa", g_rain_patch_table,
		                                       "r5_rain_patch");
		g_rain_applyn_ps = r5_pp_corpus_compile("rain_apply_normal_nomsaa", g_rain_applyn_table,
		                                        "r5_rain_apply_n");
		g_rain_applyg_ps = r5_pp_corpus_compile("rain_apply_gloss_nomsaa", g_rain_applyg_table,
		                                        "r5_rain_apply_g");
	}
	if (VK_NULL_HANDLE == g_rain_patch_ps || VK_NULL_HANDLE == g_rain_applyn_ps ||
	    VK_NULL_HANDLE == g_rain_applyg_ps)
		return FALSE;

	//	The material LUT, created only if one of the three elements actually
	//	reflects it. Demanded here rather than before the compiles above,
	//	because the reflection that answers the question is what those compiles
	//	produce. A closure that never samples the table costs nothing.
	if (g_rain_patch_table.get("s_material") || g_rain_applyn_table.get("s_material") ||
	    g_rain_applyg_table.get("s_material"))
	{
		if (!r5_material_lut_ensure())
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK rain: material LUT unavailable");
			return FALSE;
		}
	}

	//	R4's own stream for this family, shared by all three elements: the
	//	declaration and stride are identical, so one reference serves.
	g_rain_geom.create(FVF::F_TL2uv, RCache.Vertex.Buffer(), RCache.QuadIB);
	if (!g_rain_geom)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK rain: quad geometry creation failed");
		return FALSE;
	}

	//	Registry assets under their own logical names, resolved by the VFS like
	//	any other asset. Created unconditionally and never inspected: whether a
	//	body samples either one is the body's business, and their presence must
	//	not steer any renderer decision.
	if (!g_waterfall)
		g_waterfall.create("water\\water_flowing_nmap");
	if (!g_watervol)
		g_watervol.create("water\\water_SBumpVolume");

	//	Depth, stencil and cull are identical for all three elements: depth
	//	TESTED with an inverted compare and NOT written, stencil comparing bit
	//	0 against 1 and writing nothing, no culling. That state is what selects
	//	live G-buffer pixels, so no body needs a coverage test of its own.
	auto base_state = [](SimulatorStates& code)
	{
		code.set_RS(D3DRS_ZENABLE, TRUE);
		code.set_RS(D3DRS_ZWRITEENABLE, FALSE);
		code.set_RS(D3DRS_ZFUNC, D3DCMP_GREATER);
		code.set_RS(D3DRS_CULLMODE, D3DCULL_NONE);
		code.set_RS(D3DRS_ALPHATESTENABLE, FALSE);
		code.set_RS(D3DRS_STENCILENABLE, TRUE);
		code.set_RS(D3DRS_STENCILFUNC, D3DCMP_EQUAL);
		code.set_RS(D3DRS_STENCILREF, 0x01);
		code.set_RS(D3DRS_STENCILMASK, 0x01);
		code.set_RS(D3DRS_STENCILWRITEMASK, 0x00);
	};
	//	Every reflected standard sampler, each at its own reflected slot. Which
	//	ones an element declares is that element's business; the shadow
	//	comparison sampler additionally needs its compare mode, which the
	//	generic bank cannot express.
	auto prog_samplers = [](R_constant_table& table, SimulatorStates& code) -> BOOL
	{
		if (!r5_pp_prog_samplers(table, code, nullptr))
			return FALSE;
		//	The generic bank carries no material recipe, and this sampler's W
		//	must wrap where its U and V clamp, so it is programmed by the
		//	shared helper rather than by the bank.
		r5_prog_smp_material(table, code);
		//	The generic recipe already supplies this sampler's filtering and
		//	its U and V wrap. The third coordinate addresses animated volume
		//	time, so it must wrap rather than clamp or the animation freezes
		//	at the end of the volume.
		if (const R_constant* B = table.get("smp_base"))
			code.set_SAMP(u32(B->samp.index), D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
		if (const R_constant* J = table.get("smp_jitter"))
			r5_set_sampler(code, u32(J->samp.index), D3DTEXF_POINT, D3DTADDRESS_WRAP);
		if (const R_constant* S = table.get("smp_smap"))
		{
			const u32 slot = u32(S->samp.index);
			code.set_SAMP(slot, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
			code.set_SAMP(slot, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			code.set_SAMP(slot, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFILTER, TRUE);
			code.set_SAMP(slot, XRDX10SAMP_COMPARISONFUNC, D3D_COMPARISON_LESS_EQUAL);
		}
		return TRUE;
	};

	//	The patch element writes the scratch with no blending.
	{
		SimulatorStates code;
		base_state(code);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		if (!prog_samplers(g_rain_patch_table, code))
			return FALSE;
		g_rain_patch_state = vkState::Create(code);
	}
	//	The normal element writes RED and GREEN only - the two channels the
	//	position target carries a normal in - and does not blend.
	{
		SimulatorStates code;
		base_state(code);
		code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
		code.set_RS(D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN);
		if (!prog_samplers(g_rain_applyn_table, code))
			return FALSE;
		g_rain_applyn_state = vkState::Create(code);
	}
	//	The gloss element multiplies the destination by its own output on RGB
	//	and leaves alpha summed, writing every channel. The factors are the
	//	contract; no renderer-side clamp or formula belongs here.
	{
		SimulatorStates code;
		base_state(code);
		code.set_RS(D3DRS_ALPHABLENDENABLE, TRUE);
		code.set_RS(D3DRS_SRCBLEND, D3DBLEND_ZERO);
		code.set_RS(D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
		code.set_RS(D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
		code.set_RS(D3DRS_DESTBLENDALPHA, D3DBLEND_ONE);
		if (!prog_samplers(g_rain_applyg_table, code))
			return FALSE;
		g_rain_applyg_state = vkState::Create(code);
	}
	if (!g_rain_patch_state || !g_rain_applyn_state || !g_rain_applyg_state)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK rain: pipeline state creation failed");
		return FALSE;
	}

	//	Resource aliases, bound BY REFLECTION: an element gets a binding for a
	//	name only if it declares one. That is what lets an arbitrary override
	//	read a different subset without any renderer knowledge of which body
	//	resolved. A name absent from a table is skipped, never defaulted.
	struct Alias { LPCSTR name; CTexture* tex; };
	const Alias aliases[] = {
		{"s_position", rt_Position ? rt_Position->pTexture._get() : nullptr},
		{"s_diffuse", rt_Color ? rt_Color->pTexture._get() : nullptr},
		{"s_accumulator", rt_rain_patch ? rt_rain_patch->pTexture._get() : nullptr},
		{"s_patched_normal", rt_rain_patch ? rt_rain_patch->pTexture._get() : nullptr},
		{"s_material", g_material_lut._get()},
		{"s_lmap", g_sunmask._get()},
		{"s_smap", rt_rain_smap ? rt_rain_smap->pTexture._get() : nullptr},
		{"s_water", g_watervol._get()},
		{"s_waterFall", g_waterfall._get()},
		{"s_hud_mask", rt_MotionVectors ? rt_MotionVectors->pTexture._get() : nullptr},
		{"jitterMipped", g_ssao_jitter_mipped._get()},
	};
	//	`skip_alias` names one alias this element must NOT receive even though
	//	it declares it. Exactly one element needs it: apply-normal WRITES
	//	rt_Position while its own closure declares s_position against the same
	//	image. R4 is in that state too - dx10RainBlender's case 2 declares
	//	s_position and draw_rain binds rt_Position as the render target for
	//	that draw - and D3D resolves the read/write conflict by unbinding the
	//	view, so R4's apply-normal body reads zero there. Reproducing that by
	//	leaving the slot unbound lands the same zero through the descriptor
	//	fallback, and avoids sampling an image that is simultaneously a colour
	//	attachment, which is undefined here without an explicit feedback-loop
	//	layout. The other two elements read a real position: patch-normal
	//	writes rt_rain_patch and apply-gloss writes rt_Color, so neither
	//	conflicts.
	auto bind_table = [&aliases](R_constant_table& table, STextureList*& list,
	                             LPCSTR skip_alias = nullptr) -> BOOL
	{
		xr_delete(list);
		list = xr_new<STextureList>();
		for (const Alias& a : aliases)
		{
			const R_constant* C = table.get(a.name);
			if (!C)
				continue;
			if (skip_alias && 0 == xr_strcmp(a.name, skip_alias))
				continue;
			if (!a.tex)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK rain: '%s' is declared but its source is unavailable", a.name);
				return FALSE;
			}
			list->push_back(std::make_pair(u32(C->samp.index), ref_texture(a.tex)));
		}
		//	The numbered noise slots, same rule: only what is declared.
		for (u32 j = 0; j < TEX_jitter_count; ++j)
		{
			string32 jname;
			xr_sprintf(jname, sizeof(jname), "jitter%d", j);
			const R_constant* C = table.get(jname);
			if (!C || !g_ssao_jitter[j])
				continue;
			list->push_back(std::make_pair(u32(C->samp.index), g_ssao_jitter[j]));
		}
		return TRUE;
	};
	if (!bind_table(g_rain_patch_table, g_rain_patch_tex) ||
	    !bind_table(g_rain_applyn_table, g_rain_applyn_tex, "s_position") ||
	    !bind_table(g_rain_applyg_table, g_rain_applyg_tex))
		return FALSE;

	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK rain: mounted wet-surface set ready");
	return TRUE;
}


//	R4's deferred wet-surface block, gated the same way and run at the same
//	point in the frame: after the scene phase's last G-buffer writer and
//	before sky, distort and accumulate, so occlusion and lighting consume the
//	wet normals and gloss.
//
//	Three mounted elements in an immutable order - patch into the scratch,
//	apply the normal, apply the gloss - each an indexed quad with scene depth
//	attached. Coverage is the depth and stencil state, not a shader test: an
//	inverted depth compare plus stencil bit 0 selects exactly the G-buffer
//	pixels R4 selects.
void CRenderTarget::phase_rain()
{
	if (!Valid() || !rt_rain_patch || !rt_Depth)
		return;
	if (r__vkdebug_rainpasses < 1)
		return;
	if (!ps_r2_ls_flags.test(R3FLAG_DYN_WET_SURF))
		return;
	//	R4's own selector: rain density when the gloss method is the base one,
	//	otherwise the accumulated wetness. Drives the gate and the density
	//	constant the mounted bodies read.
	const float density = (ps_ssfx_gloss_method == 0)
	                           ? g_pGamePersistent->Environment().CurrentEnv->rain_density
	                           : g_pGamePersistent->Environment().wetness_factor;
	if (density < EPS_L)
		return;
	if (!m_rain_ready)
	{
		if (m_rain_failed)
			return;
		m_rain_ready = rain_init();
		if (!m_rain_ready)
		{
			m_rain_failed = TRUE;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK rain: setup failed, wet surfaces disabled");
			return;
		}
	}

	//	R4's own per-frame constants for this family. The light direction and
	//	the two world axes arrive in VIEW space; the shadow transform is
	//	texture-space and is applied to a view-space position, which is why the
	//	inverse view is folded into it here rather than in a body.
	//	The rain direction MUST be the axis the rain depth target was
	//	rendered along, or the shadow transform below and the direction the
	//	body shades with describe different lights. That target is a
	//	straight-down ortho over the wet range, so the direction is straight
	//	down; this renderer has no separate authored rain vector to read.
	Fvector L_dir, W_dirX, W_dirZ;
	Device.mView.transform_dir(L_dir, Fvector().set(0.f, -1.f, 0.f));
	L_dir.normalize_safe();
	Device.mView.transform_dir(W_dirX, Fvector().set(1.f, 0.f, 0.f));
	W_dirX.normalize_safe();
	Device.mView.transform_dir(W_dirZ, Fvector().set(0.f, 0.f, 1.f));
	W_dirZ.normalize_safe();

	const float smapsize = float(m_rain_smap_size ? m_rain_smap_size : 1);
	const float texel_offset = .5f / smapsize;
	const Fmatrix texel_adjust = {
		.5f, 0.f, 0.f, 0.f,
		0.f, -.5f, 0.f, 0.f,
		0.f, 0.f, 1.f, 0.f,
		.5f + texel_offset, .5f + texel_offset, -.0001f, 1.f
	};
	Fmatrix m_shadow;
	m_shadow.mul(texel_adjust, RImplementation.m_rain_xform);
	//	R4 order: (adjust*rain)*InvView, not InvView*(adjust*rain) - mulB_44
	//	post-multiplies the CURRENT m_shadow (adjust*rain) by InvView, where
	//	mulA_44 would have pre-multiplied it instead.
	m_shadow.mulB_44(Device.mInvView);

	//	R4's quad, verbatim: clip-space corners, the depth of a point the rain
	//	range out along the view axis so the inverted depth compare keeps the
	//	near field, and the noise tiling factor on the second coordinate set.
	const float rain_far = (ps_ssfx_gloss_method == 0) ? ps_r3_dyn_wet_surf_far : 250.f;
	Fvector center_pt;
	center_pt.mad(Device.vCameraPosition, Device.vCameraDirection, rain_far);
	Device.mFullTransform.transform(center_pt);
	const float d_Z = center_pt.z;
	const float d_W = 1.f;
	const u32 C = color_rgba(255, 255, 255, 255);
	const float scale_X = float(Device.dwWidth) / float(TEX_jitter);

	u32 offset = 0;
	FVF::TL2uv* pv = (FVF::TL2uv*)RCache.Vertex.Lock(4, g_rain_geom.stride(), offset);
	pv->set(-1.f, -1.f, d_Z, d_W, C, 0.f, 1.f, 0.f, scale_X); pv++;
	pv->set(-1.f, 1.f, d_Z, d_W, C, 0.f, 0.f, 0.f, 0.f); pv++;
	pv->set(1.f, -1.f, d_Z, d_W, C, 1.f, 1.f, scale_X, scale_X); pv++;
	pv->set(1.f, 1.f, d_Z, d_W, C, 1.f, 0.f, scale_X, 0.f); pv++;
	RCache.Vertex.Unlock(4, g_rain_geom.stride());

	//	Uploaded per element, because each element owns its own table and an
	//	upload only reaches the table that is currently bound. A name a body
	//	does not declare is a no-op, which is the whole point of binding by
	//	name: an override decides what it reads.
	auto common_constants = [&]()
	{
		RCache.set_c("Ldynamic_dir", L_dir.x, L_dir.y, L_dir.z, 0.f);
		RCache.set_c("WorldX", W_dirX.x, W_dirX.y, W_dirX.z, 0.f);
		RCache.set_c("WorldZ", W_dirZ.x, W_dirZ.y, W_dirZ.z, 0.f);
		RCache.set_c("m_shadow", m_shadow);
		RCache.set_c("m_sunmask", Device.mInvView);
		RCache.set_c("RainDensity", density, 0.f, 0.f, 0.f);
		RCache.set_c("RainFallof", ps_r3_dyn_wet_surf_near, ps_r3_dyn_wet_surf_far, 0.f, 0.f);
	};

	//	Geometry before the vertex shader: a mounted stub carries a real input
	//	signature and the pipeline is built against the bound declaration.
	auto draw_element = [&](ref_rt& target, vkState* state, SVS* vs, VkShaderModule ps,
	                        LPCSTR dbg, R_constant_table& table, STextureList* tex)
	{
		r5_set_single_RT(target->pRT, rt_Depth->pZRT);
		RCache.set_States(state);
		RCache.set_Geometry(g_rain_geom);
		RCache.set_VS(vs);
		RCache.set_PS((ID3DPixelShader*)ps, dbg);
		RCache.set_Constants(&table);
		RCache.set_Textures(tex);
		common_constants();
		RCache.Render(D3DPT_TRIANGLELIST, offset, 0, 4, 0, 2);
	};

	draw_element(rt_rain_patch, g_rain_patch_state, g_rain_patch_vs, g_rain_patch_ps,
	             "r5_rain_patch", g_rain_patch_table, g_rain_patch_tex);
	if (r__vkdebug_rainpasses < 2)
		return;
	draw_element(rt_Position, g_rain_applyn_state, g_rain_applyn_vs, g_rain_applyn_ps,
	             "r5_rain_apply_n", g_rain_applyn_table, g_rain_applyn_tex);
	if (r__vkdebug_rainpasses < 3)
		return;
	draw_element(rt_Color, g_rain_applyg_state, g_rain_applyg_vs, g_rain_applyg_ps,
	             "r5_rain_apply_g", g_rain_applyg_table, g_rain_applyg_tex);
}

//////////////////////////////////////////////////////////////////////////
//	CRender's three frame-boundary transfers. They live in this file, not in
//	r5.cpp, because all three are r5_transfer_blit calls against targets this
//	file creates and owns; r5.h declares them and states each one's cadence
//	contract, which stays at the call site (CRender::Render, CLevel::OnRender)
//	and never moves into these bodies.

//	The resting description of any target this registry created: fresh targets
//	are put in the shader-read layout at creation, the scope switcher's
//	transition-out lands there, and r5_transfer_blit's own tail restores it.
//	Every one of those barriers ends on FRAGMENT_SHADER/SHADER_SAMPLED_READ, so
//	stating that pair as the "before" side forms a dependency chain with
//	whichever of them touched the image last - an earlier attachment write,
//	sample or transfer is ordered against this one through that chain, without
//	each caller having to know which. Naming the same layout on the way out is
//	what keeps the VK_RenderTargets record truthful without these calls
//	updating it, the identical contract scope3dss_tempzb_update's destination
//	side relies on.
static r5_blit_side r5_rest_side(VkImage image, u32 w, u32 h)
{
	return {image, w, h,
		VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
		VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_ACCESS_2_SHADER_SAMPLED_READ_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
}

//	The active frame target between VK_FrameLoop::BeginFrame's scope open and
//	End()'s close - the acquired swapchain image in presentation mode, or the
//	offscreen final-frame target on a presentation-suppressed (SVP) frame
//	(CRenderDeviceRenderR5::Begin's latch, r5_stubs.cpp). COLOR_ATTACHMENT_
//	OPTIMAL in both cases, last written by a draw: SetFrameTarget's own
//	Transition() call (vkRenderTarget.cpp) is what puts the offscreen target
//	there on entry, and neither mode ever leaves it any other way while the
//	frame is recording. MUST be handed back in that layout: the UI/console
//	draws that inherit the reopened scope, r5_output_grade_apply() (skips
//	itself entirely on an offscreen frame) and the present barrier
//	(presentation mode only) all assume it. Same side description
//	menu_distort_composite's degrade path uses.
static r5_blit_side r5_active_frame_side()
{
	const VkImageView view = FrameLoopVK.ActiveColorView();
	const VkExtent2D extent = RenderTargetsVK.ExtentOf(view);
	return {FrameLoopVK.ActiveColorImage(),
		extent.width, extent.height,
		VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
		VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT};
}

//	A transfer is illegal inside an open rendering scope, and every caller
//	below returns the active frame scope to draws that inherit it (the
//	PDA/SVP captures to the rest of CLevel::OnRender, the end-of-frame
//	capture to the console/stats/dialog path). Reopens with LOAD, never
//	CLEAR: everything already drawn this frame has to survive. The raw
//	End+SetFrameTarget pair bypasses RCache, so its staged bindings still
//	name the active target and stay consistent; the scope generation bump
//	is what makes the draw path re-record.
static void r5_reopen_frame_scope(VkCommandBuffer cmd)
{
	const VkImageView view = FrameLoopVK.ActiveColorView();
	RenderScopeVK.SetFrameTarget(cmd, view, RenderTargetsVK.ExtentOf(view), 0.f, 0.f, 0.f, FALSE);
}

void CRender::RenderToTarget(RRT target)
{
	//	R4's selection (r4_R_render.cpp), verbatim including the fatal - an
	//	unknown RRT is a caller bug on either renderer, never a degrade. Checked
	//	before the device-state guards below so a minimized frame cannot hide it.
	if (rtPDA != target && rtSVP != target)
		Debug.fatal(DEBUG_INFO, "None or wrong Target specified: %i", target);

	if (!FrameLoopVK.m_frame_valid || !Target)
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	//	Lazy frame open: a frame that has drawn nothing to the frame target yet
	//	(e.g. no bloom set) still has it UNDEFINED; open and close it so the
	//	blit's COLOR_ATTACHMENT_OPTIMAL source layout is true.
	if (FrameLoopVK.OpenPendingFrameScope())
		RenderScopeVK.End(cmd);
	const VkImage active = FrameLoopVK.ActiveColorImage();
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == active)
		return;

	//	R4 copies the whole backbuffer into the selected $user$ target; the two
	//	targets differ in name and consumer only, so one blit serves both.
	//	rtSVP no longer needs a second, reversed restore blit: an SVP frame's
	//	presentation is suppressed at Begin() (CRenderDeviceRenderR5::Begin,
	//	r5_stubs.cpp) and recorded into the offscreen final-frame target
	//	instead of an acquired swapchain image, so the scope camera's view
	//	never reaches anything a player could see - there is nothing left to
	//	restore afterward.
	ref_rt& RT = (rtPDA == target) ? Target->rt_ui_pda : Target->rt_secondVP;
	const VkImage capture_dst = (RT && RT->pRT)
		? RenderTargetsVK.ImageOf((VkImageView)RT->pRT) : VK_NULL_HANDLE;
	if (VK_NULL_HANDLE == capture_dst)
		return;

	RenderScopeVK.End(cmd);
	r5_transfer_blit(cmd, r5_active_frame_side(), r5_rest_side(capture_dst, RT->dwWidth, RT->dwHeight));
	r5_reopen_frame_scope(cmd);
}

void CRender::CaptureFrameHistory()
{
	//	Cleared first, restored only after both halves are recorded, so a
	//	consumer can never observe this frame's matrices paired with an older
	//	frame's colour - the pair is what makes a reprojection meaningful.
	m_history_valid = false;

	if (!Target || !Target->rt_prev_color || !Target->rt_prev_color->pRT)
		return;
	//	Without a real composite this frame there is no frame to remember, and
	//	FinalCompositeSource() would hand back a target holding an intermediate
	//	or nothing at all. rt_prev_color then keeps whatever it last held rather
	//	than carrying garbage forward.
	if (!Target->SceneComposited())
		return;

	//	phase_ssfx_taa already refreshed rt_prev_color this frame from the
	//	PRE-sharpen resolve, which is R4's own position for that copy; blitting
	//	the composite source now would replace next frame's resolve input with
	//	the SHARPENED image. The matrices below belong to this frame either way.
	if (!m_taa_history_fresh)
	{
		if (!FrameLoopVK.m_frame_valid)
			return;

		//	Whatever phase_combine_final actually read this frame - SMAA output,
		//	else the live end of the pp chain - not a fixed rt_scene.
		ref_rt& src = Target->FinalCompositeSource();
		VkCommandBuffer cmd = FrameLoopVK.current().cmd;
		const VkImage src_img = (src && src->pRT)
			? RenderTargetsVK.ImageOf((VkImageView)src->pRT) : VK_NULL_HANDLE;
		const VkImage dst_img = RenderTargetsVK.ImageOf((VkImageView)Target->rt_prev_color->pRT);
		if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == src_img || VK_NULL_HANDLE == dst_img)
			return;

		RenderScopeVK.End(cmd);
		r5_transfer_blit(cmd, r5_rest_side(src_img, src->dwWidth, src->dwHeight),
			r5_rest_side(dst_img, Target->rt_prev_color->dwWidth, Target->rt_prev_color->dwHeight));
		r5_reopen_frame_scope(cmd);
	}

	//	This frame's raw values, one frame lagged by the time anything reads
	//	them. Composing R4's Matrix_previous needs the consumer's own current
	//	inverse view, so that step stays with the consumer.
	m_prev_view = Device.mView;
	m_prev_project = Device.mProject;
	m_prev_full = Device.mFullTransform;
	m_prev_cam_pos = Device.vCameraPosition;
	m_history_valid = true;
}
