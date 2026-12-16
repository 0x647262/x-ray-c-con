// Contract in r5_rt_ops.h. Moved verbatim from r5_bus_targets.cpp.

#include "stdafx.h"
#include "r5_rt_ops.h"
#include "../xrRender/SH_RT.h"
#include "../xrRenderVK/vkRenderTarget.h" // RenderTargetsVK, RenderScopeVK, FrameLoopVK

BOOL r5_rt_close_scope()
{
	if (!FrameLoopVK.m_frame_valid)
		return FALSE;
	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
		return FALSE;
	RenderScopeVK.End(cmd);
	RCache.invalidate_RT();
	return TRUE;
}

void r5_rt_mips(CRT* rt)
{
	if (!rt || !rt->pRT || RenderTargetsVK.MipsOf((VkImageView)rt->pRT) <= 1)
		return;
	if (!r5_rt_close_scope())
		return;
	RenderTargetsVK.GenerateMips(FrameLoopVK.current().cmd, (VkImageView)rt->pRT);
}

// Moved verbatim from r5_bus_passes.cpp's r5_bus_phase (the W23 restore of 2d67a869b).
R5StagedTargets::R5StagedTargets(LPCSTR who_clear, LPCSTR who_restore)
    : m_who_restore(who_restore)
{
	// a scissor a phase left on would cut every pass to a corner of its target; put it back after
	m_scissor_on = RCache.m_scissor_enabled;
	m_scissor = RCache.m_scissor;
	if (m_scissor_on)
		RCache.set_Scissor(nullptr, who_clear);

	// what the phases around this one staged, put back at the end
	for (u32 i = 0; i < 4; ++i)
		m_rt[i] = RCache.get_RT(i);
	m_zb = RCache.get_ZB();
	m_staged = m_zb != nullptr;
	for (u32 i = 0; i < 4; ++i)
		m_staged = m_staged || m_rt[i] != nullptr;
	m_viewport_override = RCache.get_ViewportSizeOverride();
	RCache.reset_ViewportSizeOverride();
}

R5StagedTargets::~R5StagedTargets()
{
	for (u32 i = 0; i < 4; ++i)
		RCache.set_RT(m_rt[i], i);
	RCache.set_ZB(m_zb);
	if (m_touched)
	{
		if (m_staged || FrameLoopVK.FrameOpenPending())
			RCache.set_RT_apply();
		else
			RCache.set_RT_present();
	}
	if (m_viewport_override.x > 0.f && m_viewport_override.y > 0.f)
		RCache.set_ViewportSizeOverride(m_viewport_override.x, m_viewport_override.y);
	if (m_scissor_on)
		RCache.set_Scissor(&m_scissor, m_who_restore);
}
