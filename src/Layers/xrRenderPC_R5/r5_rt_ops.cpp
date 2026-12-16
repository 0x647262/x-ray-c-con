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
