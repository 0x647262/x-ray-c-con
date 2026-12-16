// SSS24 / 3DSS scope inputs on R5. Contract in r5_ssfx_scope.h.
//
// The 3DSS reticle shaders (models_scope_reticle*.s, SSS24) sample three targets R4 produces:
//  - `$user$scene_final`  (s_prev_frame): the scene as it was before the lens is drawn;
//  - `$user$upscaled_pos` (s_position):   the position buffer (thermal contours, depth);
//  - `$user$upscaled_heat` (s_heat):      the heat mask (thermal image).
// R5 has none of them, so the shader samples a 2D stand-in and the lens is black. Here each is a
// plain copy of rt_scene / rt_Position / rt_Heat taken while a reticle is queued. They are
// copies, never aliases: the reticle draw attaches rt_scene and rt_Position as colour targets,
// and sampling an attached image is a feedback loop.
//
// Rules this module keeps (see the wave notes):
//  - Nothing is recorded in create()/destroy(): they run at device/target create, outside
//    BeginFrame, where a transfer has no command buffer. The one-time clear is prime(), called
//    from CRenderTarget::phase_frame_begin(), so no target is ever sampled in UNDEFINED layout.
//  - Every function is a no-op when the 3DSS scope shaders of this install do not read the
//    targets (SSS23 installs share o.ssfx_core), so stock installs create nothing.
//  - Transfers need no open rendering scope: r5_rt_close_scope() first, and the caller re-stages
//    its render targets afterwards (it invalidates the staged binding).

#include "stdafx.h"
#include "r5_ssfx_scope.h"
#include "r5_rt_ops.h"
#include "r5_rendertarget.h"
#include "../xrRender/SH_RT.h"
#include "../xrRenderVK/vkRenderTarget.h" // RenderTargetsVK, FrameLoopVK
#include "../xrRenderVK/vkLog.h"

namespace
{
enum scope_target_id : u32
{
	TGT_SCENE_FINAL = 0,
	TGT_POS,
	TGT_HEAT,
	TGT_COUNT,
};

ref_rt g_rt[TGT_COUNT];
// the view each target was last zero-filled as, so a recreated image (new view) is primed again
VkImageView g_primed[TGT_COUNT] = {};
// copy refusals already logged, a bit per source target
u32 g_copy_warned = 0;
bool g_logged_first_prepare = false;

LPCSTR const g_names[TGT_COUNT] = {r2_RT_sceneFinal, r2_RT_upscaled_pos, r2_RT_upscaled_heat};

// True when the shader source of this install mentions the needle. A missing file is false.
bool shader_mentions(LPCSTR name, LPCSTR ext, LPCSTR needle)
{
	string_path fn;
	if (!FS.exist(fn, "$game_shaders$", name, ext))
		return false;
	IReader* file = FS.r_open(fn);
	if (!file)
		return false;
	const char* text = (const char*)file->pointer();
	const char* end = text + file->length();
	const size_t n = xr_strlen(needle);
	const bool hit = std::search(text, end, needle, needle + n) != end;
	FS.r_close(file);
	return hit;
}

// The SSS24 scope shaders bind `$user$scene_final`; SSS23 and older installs share o.ssfx_core
// but bind `$user$generic_temp`, so the file content (not only its presence) is the probe.
bool scope_shaders_installed()
{
	if (!RImplementation.o.ssfx_core)
		return false;
	return shader_mentions("r3\\models_scope_reticle", ".s", r2_RT_sceneFinal) ||
	       shader_mentions("r3\\models_scope_reticle_precise", ".s", r2_RT_sceneFinal);
}

void copy_target(VkCommandBuffer cmd, scope_target_id id, const ref_rt& src)
{
	CRT* const dst = g_rt[id]._get();
	if (src && src->pRT && dst && dst->pRT &&
	    RenderTargetsVK.CopyColor(cmd, (VkImageView)src->pRT, (VkImageView)dst->pRT))
		return;
	// the target keeps its previous contents (zero before the first copy), a defined image
	if (g_copy_warned & (1u << id))
		return;
	g_copy_warned |= 1u << id;
	RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
	    "VK ssfx scope: copy into '%s' declined (src fmt %d, dst fmt %d, undefined source or mismatch), "
	    "the lens keeps stale contents; logged once",
	    g_names[id], src ? int(src->fmt) : -1, dst ? int(dst->fmt) : -1);
}
} // namespace

bool r5_ssfx_scope_create(u32 w, u32 h, D3DFORMAT scene_fmt)
{
	r5_ssfx_scope_destroy();

	if (!scope_shaders_installed())
		return false;

	g_rt[TGT_SCENE_FINAL].create(r2_RT_sceneFinal, w, h, scene_fmt);
	g_rt[TGT_POS].create(r2_RT_upscaled_pos, w, h, D3DFMT_A16B16G16R16F);
	g_rt[TGT_HEAT].create(r2_RT_upscaled_heat, w, h, D3DFMT_A8R8G8B8);

	for (u32 i = 0; i < TGT_COUNT; ++i)
		if (!g_rt[i] || !g_rt[i]->pRT)
		{
			RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
			    "VK ssfx scope: target '%s' %ux%u could not be created, the module stays off", g_names[i], w, h);
			r5_ssfx_scope_destroy();
			return false;
		}

	RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
	    "VK ssfx scope: 3DSS scope inputs created %ux%u (scene_final fmt %d, upscaled_pos, upscaled_heat)", w, h,
	    int(scene_fmt));
	return true;
}

void r5_ssfx_scope_destroy()
{
	for (u32 i = 0; i < TGT_COUNT; ++i)
	{
		g_rt[i].destroy();
		g_primed[i] = VK_NULL_HANDLE;
	}
	g_copy_warned = 0;
	g_logged_first_prepare = false;
}

void r5_ssfx_scope_prime()
{
	if (!g_rt[TGT_SCENE_FINAL] || !FrameLoopVK.m_frame_valid)
		return;

	bool need = false;
	for (u32 i = 0; i < TGT_COUNT; ++i)
		need = need || (g_rt[i]->pRT && g_primed[i] != (VkImageView)g_rt[i]->pRT);
	if (!need || !r5_rt_close_scope())
		return;

	const float zero[4] = {0.f, 0.f, 0.f, 0.f};
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	for (u32 i = 0; i < TGT_COUNT; ++i)
	{
		const VkImageView view = (VkImageView)g_rt[i]->pRT;
		if (!view || g_primed[i] == view)
			continue;
		if (RenderTargetsVK.ClearColor(cmd, view, zero))
			g_primed[i] = view;
		else
			RendererLog(ELogCategory::Resource, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			    "VK ssfx scope: '%s' could not be cleared, it holds undefined contents until its first copy",
			    g_names[i]);
	}
	RCache.invalidate_RT();
}

void r5_ssfx_scope_prepare()
{
	if (!g_rt[TGT_SCENE_FINAL] || !FrameLoopVK.m_frame_valid)
		return;
	CRenderTarget* const T = RImplementation.Target;
	if (!T || !T->Valid() || !T->rt_scene || !T->rt_Position || !T->rt_Heat || !r5_rt_close_scope())
		return;

	if (!g_logged_first_prepare)
	{
		g_logged_first_prepare = true;
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    "VK ssfx scope: first reticle frame, scene_final/upscaled_pos/upscaled_heat are per-frame copies");
	}

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	copy_target(cmd, TGT_SCENE_FINAL, T->rt_scene);
	copy_target(cmd, TGT_POS, T->rt_Position);
	copy_target(cmd, TGT_HEAT, T->rt_Heat);
	RCache.invalidate_RT();
}
