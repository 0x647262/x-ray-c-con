#pragma once
//	Dev-only FSR native AA: FidelityFX Super Resolution (SDK 2.4) used at a 1.0x render scale in
//	place of the SSFX TAA resolve. All functions are render-thread only. Nothing here runs, and the
//	FidelityFX DLL is not even loaded, until r5_fsr_ensure_ready() is first called.
//
//	The SDK is loaded dynamically: amd_fidelityfx_loader_vk.dll next to the exe, with ffxCreateContext /
//	ffxDestroyContext / ffxConfigure / ffxQuery / ffxDispatch resolved through GetProcAddress. Only the
//	SDK headers are vendored (src/3rd party/FidelityFX-SDK-v2.4); there is no import library and no
//	vendored binary. The loader DLL in turn loads amd_fidelityfx_upscaler_vk.dll from the same directory.
//
//	Engine-side facts this module was written against (each re-derived from code, not from the plan):
//	  - Depth is the engine's standard (non-reversed, non-infinite) depth: 0 near .. 1 far, cleared to
//	    1.0 (RenderTargetsVK m_clear_depth_value), so FFX_UPSCALE_ENABLE_DEPTH_INVERTED is NOT set.
//	    rt_Depth / rt_tempzb are D3DFMT_D24S8, which vkSH_RT.cpp maps to D32_SFLOAT_S8_UINT.
//	  - rt_ssfx_motion_vectors (A16B16G16R16F, written by the SSFX G-buffer shaders through
//	    ssfx_mv_calc, screenspace_mvectors.h) holds (cur - prev) in UV units with y pointing down:
//	    ((cur.xy/cur.w) - (prev.xy/prev.w)) * float2(0.5, -0.5). Both transforms are taken BEFORE
//	    ssfx_taa_jitter is applied to hpos, so the vectors are UNJITTERED and
//	    FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION is NOT set. FSR wants prev - cur in
//	    pixels, hence the caller passes motion_scale = (-width, -height), exactly what R4's
//	    FSR3Wrapper does.
//	  - The colour at the TAA stage is the LDR/extended-gamma rt_scene (A8R8G8B8, or A16B16G16R16F when
//	    o.dx11_hdr10 widens it), i.e. perceptual, not linear HDR. The context is therefore created
//	    with FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE and each dispatch carries
//	    FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB. With o.dx11_hdr10 the FP16 scene is unclamped, so
//	    FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE is added; a change of o.dx11_hdr10 recreates the context.
//	  - FFX_UPSCALE_ENABLE_AUTO_EXPOSURE is on; no exposure, reactive or transparency/composition
//	    resource is supplied.
//	  - Sharpening is FSR's own RCAS pass (dispatch enableSharpening/sharpness), not R4's
//	    phase_ssfx_dlss_sharp.
#include "../xrRenderVK/vkHW.h" // pulls <vulkan/vulkan.h> with the platform defines already fixed

struct R5FsrFrame
{
	VkCommandBuffer cmd;                       //	open frame command buffer, outside any render scope
	VkImage color;  VkFormat color_fmt;        //	jittered scene colour, state: SHADER_READ_ONLY_OPTIMAL
	VkImage depth;  VkFormat depth_fmt;        //	scene depth (standard 0..1, see above), SHADER_READ_ONLY_OPTIMAL
	VkImage motion; VkFormat motion_fmt;       //	motion vectors, SHADER_READ_ONLY_OPTIMAL
	VkImage output; VkFormat output_fmt;       //	storage-capable target, state: GENERAL (transitioned by the caller before the call)
	unsigned width, height;                    //	render == output size (1.0x)
	float jitter_x, jitter_y;                  //	sub-pixel jitter in pixels, same convention the engine's TAA jitter used this frame
	float motion_scale_x, motion_scale_y;      //	multiplier turning stored motion into pixels
	float frame_time_ms;
	float near_z, far_z, fov_y;                //	radians
	float sharpness;                           //	0..1, 0 disables RCAS
	bool  reset;                               //	camera cut / history invalid
};

//	Image states: what the caller must provide and what it can assume afterwards.
//
//	BEFORE r5_fsr_dispatch, every resource is registered with FFX in the state named here, and FFX
//	trusts that claim: it emits a layout transition only when the state it needs differs, so a wrong
//	layout is not repaired, it is propagated.
//	  color, depth, motion : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL (FFX state COMPUTE_READ).
//	                         The upscaler reads them from COMPUTE shaders, so the barrier that moves
//	                         them out of COLOR/DEPTH_ATTACHMENT_OPTIMAL must make the attachment writes
//	                         visible to dstStage COMPUTE_SHADER_BIT / dstAccess SHADER_READ_BIT (a
//	                         FRAGMENT_SHADER-only dst stage is not enough). depth is registered with the
//	                         SDK's own description (DEPTHTARGET|STENCILTARGET for D32_SFLOAT_S8_UINT);
//	                         the backend derives the image format and the depth-only aspect from it.
//	                         Depth must be a floating-point format (D32_SFLOAT[_S8_UINT] or D16_UNORM);
//	                         anything else is refused.
//	  output               : VK_IMAGE_LAYOUT_GENERAL (FFX state UNORDERED_ACCESS), created with
//	                         VK_IMAGE_USAGE_STORAGE_BIT. FFX writes it from a compute shader.
//	  cmd                  : recording, outside vkCmdBeginRendering/EndRendering. FFX records only
//	                         compute work, copies and pipeline barriers; it does not submit.
//
//	AFTER r5_fsr_dispatch (true or false):
//	  color, depth, motion : still SHADER_READ_ONLY_OPTIMAL (FFX only ever reads them in that state).
//	  output               : GENERAL, with the compute writes followed by a UAV barrier. The caller's
//	                         own barrier to its consumer should use srcStage COMPUTE_SHADER_BIT (or
//	                         ALL_COMMANDS), srcAccess SHADER_WRITE_BIT, and oldLayout GENERAL; never
//	                         UNDEFINED, the contents are the result.
//	  state not tracked by FFX but clobbered on cmd: the bound compute pipeline, descriptor sets and
//	  push constants are left as FFX set them. The caller must re-sync its RenderTargetsVK tracked
//	  layouts for the four images and invalidate vkDraw's cached pipeline / descriptor / viewport state
//	  before the next draw on this command buffer.
//	  A false return may leave a PARTIALLY recorded dispatch on cmd (FFX validates inputs before
//	  recording, so in practice nothing, but this is not guaranteed); callers that fall back to TAA
//	  must still treat the four images as being in the states above.

//	DLL loadable (loader + upscaler provider, resolved once and latched) AND a context exists, or could
//	be created, for the current backbuffer size (Device.dwWidth x Device.dwHeight, the size CRenderTarget
//	allocates its targets at) and colour encoding (o.dx11_hdr10). It loads the DLL and creates contexts,
//	so it is not a pure query: creating the context here means the one-line failure reason is logged before
//	the caller touches any target. Logs the provider/version once per context. False is latched per failure
//	reason (missing DLL for the process, creation failure per size/encoding, the failure latch below), so
//	polling this every frame is cheap. After a failed r5_fsr_dispatch, false here means the feature has given
//	up (until r5_fsr_shutdown()); the caller mirrors that and stops jittering the scene.
bool r5_fsr_ensure_ready();

//	Creates/recreates the context lazily on a size or encoding change (device-idle wait first), then records
//	the upscale into f.cmd. False = the caller must run the TAA path this frame. Three consecutive failed
//	frames (rejected input or a failing dispatch) disable the feature until r5_fsr_shutdown() is called;
//	this is the feature's only failure latch.
bool r5_fsr_dispatch(const R5FsrFrame& f);

//	Destroys the context and unloads the DLL; clears every latch. Safe to call repeatedly and when
//	nothing was ever loaded. When a context exists it first drains pending uploads and waits the device
//	idle itself (a no-op wait if the caller already did), so it is valid mid-frame, e.g. when the flag is
//	turned off at runtime. Call it from device destroy / vid_restart while HWVK.device is still alive.
void r5_fsr_shutdown();
