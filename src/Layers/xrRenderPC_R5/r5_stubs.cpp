// r5_stubs.cpp - everything the engine calls that is not CRender itself:
// CRenderDeviceRenderR5 (device create/reset, frame begin+end), the shader
// option probes and define set, the video-mode token list, the render-layer
// globals shared xrRender would otherwise define, and the interface stubs
// (UIRender, DebugRender, DU, dxRenderFactory) for parts R5 has no
// implementation for yet. Declarations in r5_stubs.h; the renderer is r5.cpp.
//
// Two things to preserve when editing:
//
// 1. r5_setup_shader_options must stay re-runnable, and IS re-run from
//    CRender::create. The first call happens before the game's archives are
//    mounted, so every FS.exist() probe there answers FALSE and the whole SSFX
//    family reports unavailable. It resets its struct first for that reason.
// 2. sh_name, the per-variant id r5_build_shader_defines produces, is a shader
//    CACHE KEY input. Two configurations compiling the same source into
//    different shaders are told apart by it alone - drop a character and every
//    variant collapses onto one cached .spv.

#include "stdafx.h"
#include "r5_stubs.h"

#include "../../Include/xrRender/UISequenceVideoItem.h"
#include "../../Include/xrRender/UIShader.h"
#include "../../Include/xrRender/StatGraphRender.h"
#include "../../Include/xrRender/ConsoleRender.h"
#include "../../Include/xrRender/RenderDeviceRender.h"
#include "../../Include/xrRender/ApplicationRender.h"
#include "../../Include/xrRender/WallMarkArray.h"
#include "../xrRender/dxWallMarkArray.h"
#include "../../Include/xrRender/StatsRender.h"
#include "../../Include/xrRender/LensFlareRender.h"
#include "../../Include/xrRender/ThunderboltRender.h"
#include "../../Include/xrRender/ThunderboltDescRender.h"
#include "../../Include/xrRender/RainRender.h"
#include "../../Include/xrRender/ImGuiRender.h"
#include "../../Include/xrRender/EnvironmentRender.h"
#include "../../Include/xrRender/FontRender.h"
#include "../../Include/xrRender/particles_systems_library_interface.hpp"
#include "../../xrEngine/XR_IOConsole.h"
#include "../xrRenderVK/vkShaderCompiler.h"
#include "r5_create_shader.h"
#include "r5_corpus_shader.h"
#include "r5_rendertarget.h"
#include "r5_hdr10_screenshot.h" // r5_hdr10_encode_png16 / r5_hdr10_to_sdr_bgra - HDR10 screenshots
#include "r5_clamp.h" // r5_clamp_finite - NaN-safe quality/scale clamps
#include "r5_bus_buffers.h"
#include "r5_bus_readback.h"
#include "r5_bus_textures.h"
#include "r5_bus_targets.h"
#include "r5_bus_mask.h"
#include "r5_bus_passes.h"
#include "../xrRenderVK/vkShaderCache.h"
#include "../xrRenderVK/vkLog.h"
#include "../xrRenderVK/vkConstantTable.h"
#include "../xrRenderVK/vkVertexLayout.h"
#include "../xrRenderVK/vkConstantRing.h"
#include "../xrRenderVK/vkIndirectRing.h"
#include "../xrRenderVK/vkSamplerCache.h"
#include "../xrRenderVK/vkState.h"
#include "../xrRenderVK/vkPipeline.h"
#include "../xrRenderVK/vkTexture.h"
#include "../xrRenderVK/vkSH_Texture.h" // r5_texture_tasks_resume/_stop_and_wait
#include "../xrRenderVK/vkResidency.h" // r5_vk_residency_resume/_stop_and_wait/_tick
#include "../xrRenderVK/vkRenderTarget.h"
#include "../xrRenderVK/vkDraw.h"
#include "../xrRender/FVF.h"
// DEV: the one CResourceManager accessor the shared layer reaches through, so
// the standard-binder attach below consults the SAME per-renderer setup list
// CBlender_Compile::SetMapping walks.
#include "../xrRender/dxRenderDeviceRender.h"
#include "r5_debug_render.h"
#include "r5_output_grade.h"

// The real UI-family implementations, shared with R4. Everything they touch -
// dynamic streams, shader creation, textures, RCache draws - is live on R5, so
// the factory hands these out instead of stubs.
#include "../xrRender/dxUIRender.h"
#include "../xrRender/dxUIShader.h"
#include "../xrRender/dxFontRender.h"
#include "../xrRender/dxConsoleRender.h"
#include "../xrRender/dxStatsRender.h"
#include "../xrRender/dxStatGraphRender.h"
#include "../xrRender/dxApplicationRender.h"
#include "../xrRender/dxUISequenceVideoItem.h"
#include "../xrRender/dxEnvironmentRender.h"
#include "../xrRender/dxLensFlareRender.h"
#include "../xrRender/dxThunderboltRender.h"
#include "../xrRender/dxThunderboltDescRender.h"
#include "../xrRender/dxRainRender.h"
#include "../xrRender/xrRender_console.h"
//	CDetailManager is a complete type here because the frame heartbeat reports
//	its live batch size and visible slot count.
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/xr_ioc_cmd.h"
#include "imgui.h"

bool r5_throttled(u32& next, u32 period_ms)
{
	if (Device.dwTimeGlobal < next)
		return false;
	next = Device.dwTimeGlobal + period_ms;
	return true;
}

//////////////////////////////////////////////////////////////////////////
// render-layer globals referenced by xrEngine/xrGame, normally defined in
// shared xrRender (xrRender_console.cpp, WallmarksEngine.cpp, ...). Defaults
// mirror the originals. Replaced when shared xrRender compiles under USE_VK.

// engine-owned (xr_ioc_cmd.cpp), set from the renderer_r* token name
extern ENGINE_API BOOL r2_sun_static;


//////////////////////////////////////////////////////////////////////////
// The full render console, shared with R4 through xrRender_console.cpp. It
// must register the one pointer the engine dereferences at startup:
// CGamePersistent reads GetFVectorPtr("r2_dof").

void r5_initconsole()
{
	xrRender_initconsole();
}

//////////////////////////////////////////////////////////////////////////
// video mode token (normally filled by the DX HW layer)

void r5_fill_vid_mode_list()
{
	if (vid_mode_token)
		return;

	xr_vector<std::pair<u32, u32>> modes;
	DEVMODEA dm;
	ZeroMemory(&dm, sizeof(dm));
	dm.dmSize = sizeof(dm);
	for (int i = 0; EnumDisplaySettingsA(nullptr, i, &dm); ++i)
	{
		if (dm.dmPelsWidth < 800)
			continue;
		std::pair<u32, u32> m(dm.dmPelsWidth, dm.dmPelsHeight);
		if (std::find(modes.begin(), modes.end(), m) == modes.end())
			modes.push_back(m);
	}
	std::sort(modes.begin(), modes.end());
	if (modes.empty())
		modes.push_back(std::make_pair(1920u, 1080u));

	vid_mode_token = xr_alloc<xr_token>(u32(modes.size()) + 1);
	for (u32 i = 0; i < modes.size(); ++i)
	{
		string64 buf;
		xr_sprintf(buf, sizeof(buf), "%dx%d", modes[i].first, modes[i].second);
		vid_mode_token[i].id = int(i);
		vid_mode_token[i].name = xr_strdup(buf);
	}
	vid_mode_token[modes.size()].id = -1;
	vid_mode_token[modes.size()].name = nullptr;
}

void r5_free_vid_mode_list()
{
	if (!vid_mode_token)
		return;
	for (int i = 0; vid_mode_token[i].name; ++i)
		xr_free(vid_mode_token[i].name);
	xr_free(vid_mode_token);
	vid_mode_token = nullptr;
}

//////////////////////////////////////////////////////////////////////////
// Shader options and the #define engine. Port of R4's own `o` struct setup
// plus its shader_compile define block.
//
// sh_name is R4's per-variant id: one character per option, in a fixed order.
// It is what makes two configurations of the same source different shaders, so
// it is also the cache key input (see VK_ShaderCache::ComputeKey). Drop it and
// every variant of a source collapses onto one cached .spv.

enum
{
	R5_MSAA_ATEST_NONE = 0x0,
	R5_MSAA_ATEST_DX10_0_ATOC = 0x1,
	R5_MSAA_ATEST_DX10_1_NATIVE = 0x2,
	R5_MSAA_ATEST_DX10_1_ATOC = 0x3,
};

//	Definition of the extern declared in r5.h. Command-line derived, so this
//	default (false, matching neither flag ever set) is exactly R4's own
//	default - nothing reads it before r5_setup_shader_options() below runs
//	once at boot.
bool g_r5_noshadows = false;
bool r5_texture_ram_first_enabled()
{
	return !r5_o.no_ram_textures;
}


//	Derives o.dx11_hdr10 from the live swapchain and reports a change. Called by
//	r5_setup_shader_options and by CRender::reset_end (after the swapchain of a
//	full reset bracket exists, before the new CRenderTarget reads the field).
//	Logs when the (requested, active) pair changes, so a request the display
//	could not honour is visible once per state instead of silent.
void r5_refresh_hdr10_option()
{
	const u32 active = HWVK.hdr10_active() ? 1u : 0u;
	r5_o.dx11_hdr10 = active;

	static int s_last_state = -1;
	const int state = (ps_r4_hdr10_on ? 2 : 0) | int(active);
	if (state == s_last_state)
		return;
	s_last_state = state;
	if (active)
		VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		    "VK: HDR10 output active - o.dx11_hdr10 = 1 (swapchain format %d, color space %d): FP16 scene chain, "
		    "PQ output shaders, 16-bit PNG screenshots",
		    int(HWVK.swapchain_format), int(HWVK.swapchain_color_space));
	else if (ps_r4_hdr10_on)
		VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "r4_hdr10_on requested but the swapchain did not negotiate HDR10 (needs an HDR display with Windows "
		    "HDR enabled) - o.dx11_hdr10 = 0, rendering stays SDR");
}

void r5_setup_shader_options()
{
	R5_ShaderOptions& o = r5_o;
	o = R5_ShaderOptions();
	o.no_ram_textures = ps_r__common_flags.test(RFLAG_NO_RAM_TEXTURES) ||
		Core.ParamsData.test(ECoreParams::noramtex);

	// SMAP / DST, as R4 derives them: the DX10+ path hardcodes all of these,
	// there is nothing to query. Same on Vulkan.
	o.HW_smap = TRUE;
	o.HW_smap_PCF = TRUE;
	o.HW_smap_FETCH4 = FALSE;
	o.fp16_filter = TRUE;
	o.fp16_blend = TRUE;

	o.smapsize = 2048; // R4's default
	if (Core.ParamsData.test(ECoreParams::smap1536)) o.smapsize = 1536;
	if (Core.ParamsData.test(ECoreParams::smap2048)) o.smapsize = 2048;
	if (Core.ParamsData.test(ECoreParams::smap2560)) o.smapsize = 2560;
	if (Core.ParamsData.test(ECoreParams::smap3072)) o.smapsize = 3072;
	if (Core.ParamsData.test(ECoreParams::smap4096)) o.smapsize = 4096;

	// R4's -volumetric1/-volumetric2/-volumetric4 launch switches, verbatim -
	// same tokens, same last-one-wins order: 4 is checked last so it wins over
	// 1/2 when more than one switch is passed, matching R4's own fall-through
	// if-chain. Consumed by rt_ssfx_volumetric/_tmp's create-time size and
	// phase_ssfx_volumetric_blur's blur_setup dims.
	o.volsize = 8;
	if (Core.ParamsData.test(ECoreParams::volumetric1)) o.volsize = 1;
	if (Core.ParamsData.test(ECoreParams::volumetric2)) o.volsize = 2;
	if (Core.ParamsData.test(ECoreParams::volumetric4)) o.volsize = 4;

	o.sunfilter = Core.ParamsData.test(ECoreParams::sunfilter);
	o.sjitter = Core.ParamsData.test(ECoreParams::sjitter);
	o.Tshadows = Core.ParamsData.test(ECoreParams::tsh);
	o.forceskinw = Core.ParamsData.test(ECoreParams::skinw);
	o.distortion_enabled = !Core.ParamsData.test(ECoreParams::nodistort); // R4 parity

	// R4's o.noshadows, verbatim: -noshadows OR -r4_dev suppresses
	// local/static shadow-casting. CLight_R5::is_shadowing() is the consumer.
	g_r5_noshadows = Core.ParamsData.test(ECoreParams::noshadows) ||
	                 Core.ParamsData.test(ECoreParams::r4_dev);

	// Both of these are derived from the renderer_r* token name at console
	// time: CreateRendererList pushes renderer_r5 and CCC_r2 counts it as
	// R4-class, so the engine globals resolve the R4 way (sun_static FALSE,
	// advanced_pp TRUE) whenever a renderer_* line executes. The pins below
	// equal that resolution and stay pinned rather than reading the globals,
	// so the values hold even on a boot where no renderer token ever runs.
	//
	// The two pins below are a PARITY ASSERTION, and until now nothing
	// checked it. R4 does not pin: r4.cpp:367-368 reads these same two
	// globals directly, so if a boot leaves either global at a value the pin
	// disagrees with, R4 and R5 compile DIFFERENT SHADER PERMUTATIONS from
	// the same scene. o.sunstatic feeds USE_R2_STATIC_SUN (see the define
	// engine below), which decides whether the mounted common.h resolves
	// `xmaterial` to the constant 1/4 or to L_material.w, and correspondingly
	// whether the combine reads the G-buffer's P.w as sun-occlusion or as the
	// material word. A silent disagreement there is invisible in every log we
	// currently emit and would mis-light exactly the geometry that has no
	// baked lightmap to fall back on.
	//
	// So report the globals next to the pins, once, at init, gated behind
	// -dxdebug like every other renderer diagnostic and routed to the
	// dedicated VK log rather than the main log. A run where pinned and
	// global agree prints "match" and is self-evidently fine.
	if (RenderDebug::Enabled())
	{
		extern ENGINE_API BOOL r2_advanced_pp;
		const BOOL pinned_sun = FALSE, pinned_pp = TRUE;
		const bool sun_ok = (!!r2_sun_static == !!pinned_sun);
		const bool pp_ok = (!!r2_advanced_pp == !!pinned_pp);
		VkLog(ELogCategory::Control, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "%s VK permutation: sunstatic pinned %d vs engine global %d (%s) | "
		    "advancedpp pinned %d vs engine global %d (%s) | USE_R2_STATIC_SUN %s, "
		    "so xmaterial resolves to %s",
		    (sun_ok && pp_ok) ? "*" : "!",
		    int(!!pinned_sun), int(!!r2_sun_static), sun_ok ? "match" : "MISMATCH - R4 would differ",
		    int(!!pinned_pp), int(!!r2_advanced_pp), pp_ok ? "match" : "MISMATCH - R4 would differ",
		    pinned_sun ? "defined" : "NOT defined",
		    pinned_sun ? "the constant 1/4" : "L_material.w");
	}
	o.sunstatic = FALSE;
	o.advancedpp = TRUE;

	// R4's o.volumetricfog gate, verbatim - same flag test, and
	// R3FLAG_VOLUMETRIC_SMOKE defaults ON. Consumed by r5_fluid_load(), not by
	// the define engine below.
	o.volumetricfog = ps_r2_ls_flags.test(R3FLAG_VOLUMETRIC_SMOKE);

	// caps, as R4 derives them. The DX10+ path pins both to TRUE; every
	// Vulkan 1.3 device satisfies them too.
	o.use_branching = TRUE;
	o.use_vtf = TRUE;
	// R4 asserts FL >= 11_0, so SM_5 is unconditional. SM_4_1 follows the
	// registered, user.ltx-persisted "r3_use_dx10_1" mask (R3FLAG_USE_DX10_1,
	// default clear) exactly as r4.cpp derives it; R4's extra
	// FeatureLevel >= 10_1 term is always true here. No engine-side code reads
	// o.dx10_sm4_1; the define selects shader arms only. In the stock r3 tree
	// those are gather.ps (sm_gather / sm_minmax_gather: a real Texture2D.Gather
	// instead of the four-SampleLevel emulation, reached from create_minmax_sm.ps
	// and shadow.h's cheap_reject) and ssao_hdao.ps's gather-coordinate snap.
	// Every Gather there has literal offsets or none, and SMAA already takes its
	// 4_1 arm under SM_5. R5 enables shaderImageGatherExtended when the device
	// has it (vkHW.cpp), so a non-literal offset would still compile.
	// It is NOT pinned TRUE: that would diverge from R4's default (a cleared
	// flag) and retarget every cached permutation name. The DX10.1 MSAA side of
	// the same flag (dx10_msaa_hybrid) stays off with MSAA off, below.
	o.sm_5 = TRUE;
	o.dx10_sm4_1 = ps_r2_ls_flags.test((u32)R3FLAG_USE_DX10_1) ? TRUE : FALSE;

	const u32 vendor = HWVK.physical_device_props.vendorID;
	o.vendor_amd = (vendor == 0x1002);
	o.vendor_nvidia = (vendor == 0x10DE);

	// SSAO, as R4 derives it
	o.ssao_blur_on = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_BLUR) && (ps_r_ssao != 0);
	o.ssao_opt_data = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_OPT_DATA) && (ps_r_ssao != 0);
	o.ssao_half_data = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HALF_DATA) && o.ssao_opt_data && (ps_r_ssao != 0);
	o.ssao_hdao = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HDAO) && (ps_r_ssao != 0);
	//	HDAO and the downsampled-depth family are mutually exclusive: the HDAO
	//	body carries its own depth handling, so leaving the gate open would
	//	allocate and fill a target nothing reads.
	if (o.ssao_hdao)
		o.ssao_opt_data = FALSE;
	//	HBAO, as r4.cpp derives it. The AO is computed in place by the mounted
	//	scene combine (combine_1.ps -> ssao_hbao.ps's calc_hbao, selected by
	//	USE_HBAO), reading the downsampled depth through s_half_depth and the
	//	jitter4 ray table; there is no AO target and no separate AO pass, so
	//	m_ssao_mode stays 0 and rt_ssao is never created (r5_rendertarget.cpp).
	//	R4's side effect is kept verbatim: HBAO forces opt-data on, which is what
	//	makes rt_half_depth exist and phase_downsamp fill it. "hbao_vectorized"
	//	is R4's AMD-only per-direction path.
	o.ssao_hbao = !o.ssao_hdao && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HBAO) && (ps_r_ssao != 0);
	o.hbao_vectorized = FALSE;
	if (o.ssao_hbao)
	{
		if (o.vendor_amd)
			o.hbao_vectorized = TRUE;
		o.ssao_opt_data = TRUE;
	}

	// OPEN parity gap: R4 derives o.dx10_msaa live from the ps_r3_msaa console
	// var (dx10_msaa = ps_r3_msaa && !hdr10, samples = 1<<ps_r3_msaa, plus the
	// ps_r3_msaa_atest ATOC/native alpha-test modes). R5 pins every one of
	// those derivations OFF/1/NONE unconditionally: the render-target layer and
	// vkDraw pipeline creation have no multisample attachment and no
	// per-sample-count pipeline variants, so MSAA is missing, not intentionally
	// out of scope.
	o.dx10_msaa = FALSE;
	o.dx10_msaa_samples = 1;
	o.dx10_msaa_opt = FALSE;
	o.dx10_msaa_alphatest = R5_MSAA_ATEST_NONE;

	//	R4 derives this from the shared console var (o.dx11_hdr10 =
	//	!!ps_r4_hdr10_on). R5 derives it from the swapchain instead: it is set
	//	ONLY when VK_HW::CreateSwapchain actually negotiated
	//	A2B10G10R10_UNORM_PACK32 + HDR10_ST2084_EXT (HWVK.hdr10_active()), never
	//	from the raw cvar, so a request the display cannot honour leaves every
	//	target, pass and output path exactly as it is with the cvar off. The
	//	swapchain exists before this runs (boot: CreateDevice precedes both
	//	calls); a vid_restart / resize / surface loss rebuilds it and re-derives
	//	the field in CRender::reset_end, before the new CRenderTarget is made.
	r5_refresh_hdr10_option();

	//	r3_msaa is a live, settable console var on this build (xrRender_console.cpp
	//	registers it unconditionally) and persists by name in user.ltx, so a user
	//	can be running with it set and get silence. Unlike the HBAO case above
	//	this must NOT normalize it away: it is the same shared var R4 reads, so
	//	clearing it here would rewrite the config the DX renderer boots from.
	//	Report instead.
	//	Once per launch, not once per call: this function is deliberately
	//	re-runnable and IS re-run from CRender::create, and the guard is the only
	//	thing that keeps the count at one. Boot-path only, single-threaded, so a
	//	plain function-local static is the right guard here.
	static bool s_unsupported_reported = false;
	if (!s_unsupported_reported)
	{
		s_unsupported_reported = true;
		if (ps_r3_msaa)
			VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "r3_msaa is %u (%ux, alphatest mode %u) - MSAA is unsupported on R5: no multisample "
			    "attachment and no per-sample pipeline variants exist, so rendering stays at 1 sample. "
			    "Use r2_smaa for antialiasing instead",
			    ps_r3_msaa, 1u << ps_r3_msaa, ps_r3_msaa_atest);
	}

	// min/max shadow map: derived from the cvar exactly like R4. The sun-shadow
	// cheap-reject consumer in r5_rendertarget.cpp reads the same cvar through
	// its own r5_minmax_sm_mode(), which this assignment must stay in lockstep
	// with - same cvar, same vendor split. This field's own remaining effect
	// here is the USE_MINMAX_SM shader define plus its sh_name cache-key digit
	// below: with it derived, deployed corpus shaders compile the same minmax
	// arms they compile on R4.
	// OPEN caveat: a corpus shader taking a USE_MINMAX_SM arm outside the
	// composite pass finds s_smap_minmax unbound there and reads the
	// transparent-black stand-in - the same reflection-gated degrade every
	// other optional slot takes.
	o.dx10_minmax_sm = ps_r3_minmax_sm;
	if (o.dx10_minmax_sm == CRender::MMSM_AUTODETECT)
	{
		o.dx10_minmax_sm = CRender::MMSM_OFF;
		const u32 vendor = HWVK.physical_device_props.vendorID;
		if (0x1002 == vendor) // AMD
		{
			if (ps_r_sun_quality >= 3)
				o.dx10_minmax_sm = CRender::MMSM_AUTO;
			else if (ps_r_sun_shafts >= 2)
				o.dx10_minmax_sm = CRender::MMSM_AUTODETECT;
		}
		else if (0x10DE == vendor) // NVIDIA
		{
			if (ps_r_sun_shafts >= 2)
				o.dx10_minmax_sm = CRender::MMSM_AUTODETECT;
		}
		//	R4 also sets o.dx10_minmax_sm_screenarea_threshold here; R5's
		//	frame gate (r5_use_minmax_sm_this_frame, r5_rendertarget.cpp)
		//	resolves the same per-vendor threshold locally instead.
	}

	//	R4's o.dx11_enable_tessellation pattern verbatim (feature level >= 11_0
	//	&& ps_r2_ls_flags_ext.test(R2FLAGEXT_ENABLE_TESSELLATION)) - VK has no
	//	feature-level ladder, so the capability check substitutes
	//	HWVK.has_tessellation, probed via vkGetPhysicalDeviceFeatures at device
	//	create and enabled in VkPhysicalDeviceFeatures2 only when the physical
	//	device actually reports tessellationShader.
	//	R2FLAGEXT_ENABLE_TESSELLATION defaults ON, same as R4, so this is live
	//	out of the box on capable hardware, not opt-in - and it is what keeps
	//	uber_deffer's USE_VK tessellation arm reachable rather than dead.
	o.dx11_enable_tessellation = HWVK.has_tessellation
	    && ps_r2_ls_flags_ext.test(R2FLAGEXT_ENABLE_TESSELLATION);

	// SSFX feature probes: file existence, exactly as R4 probes. These gate
	// engine-side passes; none of them is emitted as a preprocessor define.
	string_path fn;
	o.ssfx_core = FS.exist(fn, "$game_shaders$", "r3\\screenspace_common", ".h") ? 1 : 0;
	o.ssfx_rain = FS.exist(fn, "$game_shaders$", "r3\\effects_rain_splash", ".ps") ? 1 : 0;
	o.ssfx_blood = FS.exist(fn, "$game_shaders$", "r3\\effects_wallmark_blood", ".ps") ? 1 : 0;
	o.ssfx_branches = FS.exist(fn, "$game_shaders$", "r3\\deffer_tree_branch_aref_bump-hq", ".ps") ? 1 : 0;
	o.ssfx_hud_raindrops = FS.exist(fn, "$game_shaders$", "r3\\deffer_base_hud_bump", ".ps") ? 1 : 0;
	o.ssfx_ssr = FS.exist(fn, "$game_shaders$", "r3\\ssfx_ssr", ".ps") ? 1 : 0;
	o.ssfx_terrain = FS.exist(fn, "$game_shaders$", "r3\\deffer_terrain_high_flat_d", ".ps") ? 1 : 0;
	o.ssfx_volumetric = FS.exist(fn, "$game_shaders$", "r3\\ssfx_volumetric_blur", ".ps") ? 1 : 0;
	o.ssfx_water = FS.exist(fn, "$game_shaders$", "r3\\ssfx_water", ".ps") ? 1 : 0;
	//	The Winter pack's ice water (r4.cpp: same probe). Absent from stock SSS and
	//	from every pack in the deployed GAMMA set; 0 changes nothing.
	o.ssfx_ice = FS.exist(fn, "$game_shaders$", "r3\\ssfx_ice", ".ps") ? 1 : 0;
	o.ssfx_ao = FS.exist(fn, "$game_shaders$", "r3\\ssfx_ao", ".ps") ? 1 : 0;
	o.ssfx_il = FS.exist(fn, "$game_shaders$", "r3\\ssfx_il", ".ps") ? 1 : 0;
	o.ssfx_sss = FS.exist(fn, "$game_shaders$", "r3\\ssfx_sss", ".ps") ? 1 : 0;
	o.ssfx_bloom = FS.exist(fn, "$game_shaders$", "r3\\ssfx_bloom", ".ps") ? 1 : 0;
	o.ssfx_taa = FS.exist(fn, "$game_shaders$", "r3\\ssfx_taa", ".ps") ? 1 : 0;
	o.ssfx_fog = FS.exist(fn, "$game_shaders$", "r3\\ssfx_fog_scattering", ".ps") ? 1 : 0;
	o.ssfx_motionblur = FS.exist(fn, "$game_shaders$", "r3\\ssfx_motion_blur", ".ps") ? 1 : 0;
	o.ssfx_motionvectors = FS.exist(fn, "$game_shaders$", "r3\\screenspace_mvectors", ".h") ? 1 : 0;
	o.ssfx_glass = FS.exist(fn, "$game_shaders$", "r3\\ssfx_glass", ".ps") ? 1 : 0;

	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: shader options: smap %u, msaa %u, ssao %u (hbao %u hdao %u), minmax_sm %u, tess %u, vendor %04X, "
	    "dx11_hdr10 = %u",
	    o.smapsize, o.dx10_msaa ? o.dx10_msaa_samples : 0, ps_r_ssao,
	    o.ssao_hbao, o.ssao_hdao, o.dx10_minmax_sm, o.dx11_enable_tessellation, vendor, o.dx11_hdr10);
	//	`branches` and `blood` were probed at :402-403 but omitted from this
	//	census, so their resolved values were unobservable on R5 while R4 prints
	//	its own at r4.cpp:526 ("SSS BRANCHES SHADER INSTALLED %i", which the
	//	current DX capture shows as 1). `branches` is NOT cosmetic: it is the
	//	capability gate in the SHARED Blender_tree.cpp:230
	//	(`oBlend.value && RImplementation.o.ssfx_branches`) that swaps a tree's
	//	shader to the `tree_branch` variant. That variant's pixel shader writes
	//	the flora G-buffer sentinel as a hardcoded constant, where the plain
	//	variant writes `ms = xmaterial` - a renderer-supplied value that can
	//	miss hmodel.h's flora window and land a tree in the character or HUD
	//	branch instead. A silent 1-vs-0 disagreement here between R4 and R5
	//	would therefore change tree shading without changing any shader file,
	//	and nothing in either log could currently show it.
	VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: SSFX core %u rain %u ssr %u water %u ice %u ao %u il %u sss %u bloom %u taa %u fog %u glass %u mvec %u "
	    "branches %u blood %u",
	    o.ssfx_core, o.ssfx_rain, o.ssfx_ssr, o.ssfx_water, o.ssfx_ice, o.ssfx_ao, o.ssfx_il,
	    o.ssfx_sss, o.ssfx_bloom, o.ssfx_taa, o.ssfx_fog, o.ssfx_glass, o.ssfx_motionvectors,
	    o.ssfx_branches, o.ssfx_blood);
	//	VendorPolicy capture gate, R5's half. The line above dumps the resolved
	//	values; this one says WHY the vendor-driven ones resolved that way, so
	//	a capture on an Intel part is distinguishable from an AMD part whose
	//	console settings sat below the threshold. Effective decisions only - no
	//	raw VkPhysicalDeviceFeatures dump; the device identity already rides on
	//	the "VK context:" record (vkLog.cpp).
	//
	//	Named "vendor", NOT "caps": "caps" is already the device/swapchain lane
	//	on BOTH sides - "VK caps:" in VK_HW::CreateSwapchain (xrRenderVK/
	//	vkHW.cpp) and "R4 caps:"/"R3 caps:" in CHW::CreateDevice (xrRenderDX10/
	//	dx10HW.cpp), reporting vram, hdr, vsync, tearing and swapchain format.
	//	Those answer a different question. This record is strictly the
	//	vendor-id-driven SHADER-OPTION policy.
	//
	//	The first four fields are the paired set: same names, same order as
	//	R4's own "R4 vendor:" line behind -dxdebug. The depth field after
	//	them is renderer-specific and named so: R4 picks a SHADOW-MAP format
	//	per vendor (D32F on AMD), R5 picks ONE device-verified depth-stencil
	//	format for the whole renderer precisely so it does not behave
	//	differently per vendor - see HWVK.depth_stencil_format's own comment.
	{
		//	Resolved value first, unconditionally: r3_minmax_sm set to anything
		//	other than AUTODETECT is copied straight into o.dx10_minmax_sm above
		//	and the vendor block never runs, so deriving the NAME inside a
		//	vendor branch would report "off" for a forced ON. Same ladder, same
		//	wording, same order as R4's.
		LPCSTR minmax_name = (CRender::MMSM_AUTO == o.dx10_minmax_sm)         ? "auto"
		                     : (CRender::MMSM_AUTODETECT == o.dx10_minmax_sm) ? "autodetect"
		                     : (CRender::MMSM_ON == o.dx10_minmax_sm)         ? "on"
		                                                                      : "off";
		LPCSTR minmax_why;
		if (CRender::MMSM_AUTODETECT != ps_r3_minmax_sm)
			minmax_why = "forced by r3_minmax_sm, no vendor arm consulted";
		else if (!o.vendor_amd && !o.vendor_nvidia)
			minmax_why = "no vendor arm - neither AMD nor NVIDIA";
		else if (CRender::MMSM_AUTO == o.dx10_minmax_sm)
			minmax_why = "amd, r2_sun_quality>=3";
		else if (CRender::MMSM_AUTODETECT == o.dx10_minmax_sm)
			minmax_why = "r2_sunshafts_quality>=2, screen-area gated per frame";
		else
			minmax_why = "vendor arm present but console settings below threshold";

		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK vendor: vendor=%04X class=%s | minmax_sm=%s (%s) | hbao_vectorized=%d (%s)"
		    " | vendor_define=%s | vk_depth_stencil=%s (%s)",
		    vendor,
		    o.vendor_amd ? "amd" : o.vendor_nvidia ? "nvidia" : (0x8086 == vendor) ? "intel" : "other",
		    minmax_name, minmax_why,
		    o.hbao_vectorized ? 1 : 0,
		    o.ssao_hbao ? "hbao on" : "hbao not requested",
		    o.vendor_amd ? "INT_RENDER_AMD" : o.vendor_nvidia ? "INT_RENDER_NVIDIA" : "none",
		    (VK_FORMAT_D32_SFLOAT_S8_UINT == HWVK.depth_stencil_format) ? "D32_SFLOAT_S8_UINT"
		                                                               : "D24_UNORM_S8_UINT",
		    (VK_FORMAT_D32_SFLOAT_S8_UINT == HWVK.depth_stencil_format)
		        ? "one format for every vendor - d24s8 is not an attachment on amd/intel"
		        : "d32_sfloat_s8_uint refused by this device");
	}
}

u32 g_r5_smap_size_override = 0;

#if defined(USE_VK)
extern int r__vk_skin_bone_ubo; // xrRender_console.cpp: 5A-2 startup latch
#endif	//	USE_VK

void r5_build_shader_defines(xr_vector<std::pair<shared_str, shared_str>>& defines, string_path& sh_name)
{
	const R5_ShaderOptions& o = r5_o;

	sh_name[0] = 0;
	u32 len = 0;
	auto put = [&](char c) { sh_name[len++] = c; };
	auto puts_ = [&](LPCSTR s) { while (*s) sh_name[len++] = *s++; };

	string32 tmp;
	auto add = [&](LPCSTR name, LPCSTR value)
	{
		defines.push_back(std::make_pair(shared_str(name), shared_str(value)));
	};

	// --- SMAP_size. The define is plain "%d": "%04d" emits 0768 (invalid octal
	// to DXC) and 0256/0512 (valid octal, silently a different size). The
	// sh_name digits keep their 4-digit shape, as they always have.
	const u32 smap_size = g_r5_smap_size_override ? g_r5_smap_size_override : o.smapsize;
	xr_sprintf(tmp, sizeof(tmp), "%d", smap_size);
	add("SMAP_size", tmp);
	xr_sprintf(tmp, sizeof(tmp), "%04d", smap_size);
	puts_(tmp);

	// --- one flag, one sh_name digit, R4's shape
	auto flag = [&](BOOL on, LPCSTR name)
	{
		if (on)
			add(name, "1");
		put('0' + char(on ? 1 : 0));
	};
	flag(o.fp16_filter, "FP16_FILTER");
	flag(o.fp16_blend, "FP16_BLEND");
	flag(o.HW_smap, "USE_HWSMAP");
	flag(o.HW_smap_PCF, "USE_HWSMAP_PCF");
	flag(o.HW_smap_FETCH4, "USE_FETCH4");
	flag(o.sjitter, "USE_SJITTER");
	flag(o.use_branching, "USE_BRANCHING");
	flag(o.use_vtf, "USE_VTF");
	flag(o.Tshadows, "USE_TSHADOWS");
	flag(ps_r2_anomaly_flags.test(R2_AN_FLAG_MBLUR), "USE_MBLUR");
	flag(o.sunfilter, "USE_SUNFILTER");
	flag(o.sunstatic, "USE_R2_STATIC_SUN");
	flag(o.forceskinw, "SKIN_COLOR");
	flag(o.ssao_blur_on, "USE_SSAO_BLUR");
#if defined(USE_VK)
	// 5A-2: no sh_name digit, like the vendor defines. The define is hashed into
	// every cache key, so the two skin layouts never share a compiled module.
	if (r__vk_skin_bone_ubo)
		add("R5_SKIN_BONE_UBO", "1");
#endif	//	USE_VK

	// --- AO family: 3 sh_name digits either way, R4's shape
	if (o.ssao_hdao)
	{
		add("HDAO", "1");
		put('1'); put('0'); put('0');
	}
	else
	{
		put('0');
		put('0' + char(o.ssao_hbao ? 1 : 0));
		put('0' + char(o.ssao_half_data ? 1 : 0));
		if (o.ssao_hbao)
		{
			add("SSAO_OPT_DATA", o.ssao_half_data ? "2" : "1");
			if (o.hbao_vectorized)
				add("VECTORIZED_CODE", "1");
			add("USE_HBAO", "1");
			//	ssao_hbao.ps declares its ray table as the legacy lower-case
			//	`uniform texture2D jitter4;`, which FXC accepts and DXC rejects
			//	("unknown type name 'texture2D'"). A macro rather than a shim
			//	rule: it exists only in this permutation, so no other shader's
			//	cache key changes, and nothing else in the tree spells the type
			//	that way. Checked offline with r5_shader_validator over the
			//	stock r3 tree and the GAMMA VFS winners (combine_1 and its
			//	_nomsaa wrapper compile with it, fail without).
			add("texture2D", "Texture2D");
		}
	}

	// --- ISAMPLE, R4's slot
	if (o.dx10_msaa)
		add("ISAMPLE", "0");
	put('0');

	// --- skinning, R4's block
	const int m_skinning = Engine.External.GetSkinningMode();
	if (m_skinning < 0)
	{
		add("SKIN_NONE", "1");
		put('1');
	}
	else
		put('0');
	for (int s = 0; s <= 4; ++s)
	{
		if (s == m_skinning)
		{
			xr_sprintf(tmp, sizeof(tmp), "SKIN_%d", s);
			add(tmp, "1");
		}
		put('0' + char(s == m_skinning ? 1 : 0));
	}

	// --- advanced post-process gated options, R4's block
	auto adv_flag = [&](BOOL on, LPCSTR name)
	{
		const BOOL v = o.advancedpp && on;
		if (v)
			add(name, "1");
		put('0' + char(v ? 1 : 0));
	};
	adv_flag(ps_r2_ls_flags.test(R2FLAG_SOFT_WATER), "USE_SOFT_WATER");
	adv_flag(ps_r2_ls_flags.test(R2FLAG_SOFT_PARTICLES), "USE_SOFT_PARTICLES");
	adv_flag(ps_r2_ls_flags.test(R2FLAG_DOF), "USE_DOF");

	auto adv_value = [&](BOOL on, LPCSTR name, u32 value)
	{
		if (o.advancedpp && on)
		{
			xr_sprintf(tmp, sizeof(tmp), "%d", value);
			add(name, tmp);
			put('0' + char(value));
		}
		else
			put('0');
	};
	adv_value(ps_sunshafts_mode != 0, "SUN_SHAFTS_QUALITY", ps_r_sun_shafts);
	//	F7: local clamp only, at this define/cache-key emission site - R4
	//	instead mutates the global ps_r_ssao cvar itself (r4_rendertarget.cpp
	//	:354-355), gated on the live ps_r_ssao_mode cvar (the source of the
	//	mode==2/hdao special path elsewhere, e.g. r5_rendertarget.cpp's
	//	m_ssao_mode/m_ssao_ultra latch). Porting that global mutation would
	//	change what every OTHER ps_r_ssao reader sees this frame - accepted
	//	divergence, so only the value fed to this one define/cache-key is
	//	clamped. adv_value's "on" gate stays the raw, unclamped value,
	//	matching R4's own `if (... && ps_r_ssao)` gate.
	//	HBAO is clamped too, independent of the mode token: ssao_hbao.ps defines
	//	its direction/step counts only for SSAO_QUALITY 1..3 and does not compile
	//	at 4, which the r2_ssao_hbao flag plus st_opt_ultra can still reach with
	//	the mode token left on hdao.
	const u32 ssao_quality_local =
	    (2 != ps_r_ssao_mode || o.ssao_hbao) ? _min(ps_r_ssao, 3) : ps_r_ssao;
	adv_value(ps_r_ssao != 0, "SSAO_QUALITY", ssao_quality_local);
	adv_value(ps_r_sun_quality != 0, "SUN_QUALITY", ps_r_sun_quality);
	adv_flag(ps_r2_ls_flags.test(R2FLAG_STEEP_PARALLAX), "ALLOW_STEEPPARALLAX");

	// --- lvutner block, R4's shape
	{
		const BOOL refl = ps_r2_anomaly_flags.test(R2_AN_FLAG_WATER_REFLECTIONS);
		if (refl)
			add("USE_REFLECTIONS", "1");
		put('0' + char(refl ? 1 : 0));
	}
	if (ps_smaa_quality)
	{
		xr_sprintf(tmp, sizeof(tmp), "%d", ps_smaa_quality);
		add("SMAA_QUALITY", tmp);
		put('0' + char(ps_smaa_quality));
	}
	else
		put('0');

	// vendor defines carry no sh_name digit in R4 either: the GPU cannot change
	// between two compiles in one process
	if (o.vendor_amd)
		add("INT_RENDER_AMD", "1");
	if (o.vendor_nvidia)
		add("INT_RENDER_NVIDIA", "1");

	// --- shader model, R4's digits
	flag(o.dx10_sm4_1, "SM_4_1");
	flag(o.sm_5, "SM_5");
	if (o.dx10_minmax_sm)
		add("USE_MINMAX_SM", "1");
	put('0' + char(o.dx10_minmax_sm != 0 ? 1 : 0));

	// --- SSFX quality values, all console-driven, R4's block
	auto ssfx_opt = [&](bool enabled, LPCSTR name, u32 value)
	{
		if (enabled)
		{
			xr_sprintf(tmp, sizeof(tmp), "%d", value);
			add(name, tmp);
			puts_(tmp);
		}
		else
			put('0');
	};
	auto ssfx_val = [&](LPCSTR name, u32 value)
	{
		xr_sprintf(tmp, sizeof(tmp), "%d", value);
		add(name, tmp);
		puts_(tmp);
	};
	ssfx_opt(ps_ssfx_rain_1.w > 0, "SSFX_RAIN_QUALITY", u8(ps_ssfx_rain_1.w));
	ssfx_opt(ps_ssfx_grass_interactive.y > 0, "SSFX_INT_GRASS", u8(ps_ssfx_grass_interactive.y));
	ssfx_val("SSFX_SSR_QUALITY", u8(std::min(std::max(ps_ssfx_ssr_quality, 0), 5)));
	ssfx_val("SSFX_WATER_QUALITY", u8(r5_clamp_finite(ps_ssfx_water_quality.x, 0.0f, 4.0f)));
	ssfx_val("SSFX_WATER_PARALLAX", u8(r5_clamp_finite(ps_ssfx_water_quality.y, 0.0f, 3.0f)));
	ssfx_val("SSFX_IL_QUALITY", u8(std::min(std::max(ps_ssfx_il_quality, 0), 64)));
	ssfx_val("SSFX_AO_QUALITY", u8(std::min(std::max(ps_ssfx_ao_quality, 2), 8)));
	ssfx_val("SSFX_POM_REFINE", u8(std::min(std::max(ps_ssfx_pom_refine, 0), 1)));
	ssfx_val("SSFX_TERRA_POM_REFINE", u8(std::min(std::max(ps_ssfx_terrain_pom_refine, 0), 1)));
	ssfx_val("SSFX_SSS_DIR_QUALITY", u8(std::min(std::max((int)ps_ssfx_sss_quality.x, 1), 24)));
	ssfx_val("SSFX_SSS_OMNI_QUALITY", u8(std::min(std::max((int)ps_ssfx_sss_quality.y, 1), 12)));
	add("SSFX_MODEXE", "1");
	put('1');

	// --- MSAA tail: must stay last, R4 relies on the digit order
	if (o.dx10_msaa)
	{
		add("USE_MSAA", "1");
		put('1');
		xr_sprintf(tmp, sizeof(tmp), "%d", o.dx10_msaa_samples);
		add("MSAA_SAMPLES", tmp);
		put('0' + char(o.dx10_msaa_samples));
		if (o.dx10_msaa_opt)
			add("MSAA_OPTIMIZATION", "1");
		put('0' + char(o.dx10_msaa_opt ? 1 : 0));
		switch (o.dx10_msaa_alphatest)
		{
		case R5_MSAA_ATEST_DX10_0_ATOC:
			add("MSAA_ALPHATEST_DX10_0_ATOC", "1");
			put('1'); put('0'); put('0');
			break;
		case R5_MSAA_ATEST_DX10_1_ATOC:
			add("MSAA_ALPHATEST_DX10_1_ATOC", "1");
			put('0'); put('1'); put('0');
			break;
		case R5_MSAA_ATEST_DX10_1_NATIVE:
			add("MSAA_ALPHATEST_DX10_1", "1");
			put('0'); put('0'); put('1');
			break;
		default:
			put('0'); put('0'); put('0');
		}
	}
	else
	{
		for (int i = 0; i < 6; ++i)
			put('0');
	}

	// The bus version gates shader-side declarations (`#if SHADER_BUS >= 8`), so
	// it is part of the variant identity exactly as in R4.
	xr_sprintf(tmp, sizeof(tmp), "%d", ShaderBus::version());
	add("SHADER_BUS", tmp);
	puts_(tmp);

	sh_name[len] = 0;
}

//////////////////////////////////////////////////////////////////////////
// -vkselftest: walk a fixed sample of the live shader corpus through the
// whole path (shim -> DXC -> cache -> spirv-reflect -> vertex layout) right
// after device create, and log pass/fail per shader plus a summary.
//
// Everything downstream of the compiler is otherwise unexercised until the
// pipeline layer exists, which is how the define set, the reflection mapping
// and the vertex matcher all shipped untested. This runs on every boot with
// the switch on, so a regression shows up as a log line instead of a CTD three
// phases later.

struct R5_SelfTestShader
{
	LPCSTR name;      // relative to r3\, no extension
	LPCSTR ext;
	LPCSTR target;
	u32 stage;        // RC_dest_*
	LPCSTR why;       // what this entry is here to prove
};

static const R5_SelfTestShader g_SelfTestShaders[] =
{
	{"deffer_base_bump", ".vs", "vs_5_0", RC_dest_vertex, "G-buffer VS, vertex layout"},
	{"deffer_base_bump", ".ps", "ps_5_0", RC_dest_pixel, "G-buffer PS, $Globals + textures"},
	// under SKIN_NONE this VS also declares POSITIONT, which the static decl
	// below does not supply - a layout MISMATCH here is expected, not a defect
	{"deffer_model_bump", ".vs", "vs_5_0", RC_dest_vertex, "skinned VS"},
	{"accum_sun", ".ps", "ps_5_0", RC_dest_pixel, "shadow.h, shim rule 1"},
	{"accum_volumetric", ".ps", "ps_5_0", RC_dest_pixel, "volumetrics"},
	{"combine_1", ".ps", "ps_5_0", RC_dest_pixel, "combine"},
	{"combine_volumetric", ".ps", "ps_5_0", RC_dest_pixel, "named cbuffer, not $Globals"},
	{"ssfx_ssr", ".ps", "ps_5_0", RC_dest_pixel, "shim rule 2"},
	{"ssfx_water", ".ps", "ps_5_0", RC_dest_pixel, "shim rule 2"},
	{"ssfx_ao", ".ps", "ps_5_0", RC_dest_pixel, "SSFX_AO_QUALITY define"},
	{"models_lfo_light_dot_weapons", ".ps", "ps_5_0", RC_dest_pixel, "shim rule 4"},
	{"dx11\\tess", ".hs", "hs_5_0", RC_dest_hull, "shim rule 3"},
	{"dx11\\tess", ".ds", "ds_5_0", RC_dest_domain, "tessellation domain"},
};

// representative declaration: static/model geometry (FSkinned.cpp)
static D3DVERTEXELEMENT9 g_SelfTestDecl[] =
{
	{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
	{0, 16, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL, 0},
	{0, 20, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TANGENT, 0},
	{0, 24, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_BINORMAL, 0},
	//	SHORT2, not FLOAT2: r3 static vertices carry compressed integer UVs and
	//	the VS declares int2. Base types must match, so a float element here
	//	builds an invalid pipeline.
	{0, 28, D3DDECLTYPE_SHORT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
	D3DDECL_END()
};

static D3DVERTEXELEMENT9 g_SelfTestDeclModel01W[] =
{
	{0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0},
	{0, 16, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL, 0},
	{0, 20, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TANGENT, 0},
	{0, 24, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_BINORMAL, 0},
	{0, 28, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0},
	D3DDECL_END()
};

static const D3DVERTEXELEMENT9* r5_selftest_model_decl(LPCSTR name)
{
	if (0 != xr_strcmp(name, "deffer_model_bump"))
		return g_SelfTestDecl;
	return g_SelfTestDeclModel01W;
}

void r5_shader_selftest()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK selftest: DXC unavailable, aborted");
		return;
	}

	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path sh_name;
	const int previous_skinning = Engine.External.GetSkinningMode();
	Engine.External.SetSkinningMode(0);
	r5_build_shader_defines(defines, sh_name);
	Engine.External.SetSkinningMode(previous_skinning);
	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK selftest: %u defines, variant id '%s'", u32(defines.size()), sh_name);

	u32 total = 0, skipped = 0, compiled = 0, modules = 0, reflected = 0;
	u32 laid_out = 0, failed = 0, assert_fail = 0;

	for (const R5_SelfTestShader& s : g_SelfTestShaders)
	{
		++total;
		string_path rel, full;
		xr_strcpy(rel, "r3\\");
		xr_strcat(rel, s.name);
		if (!FS.exist(full, "$game_shaders$", rel, s.ext))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "  - SKIP %s%s (not in this install)", s.name, s.ext);
			++skipped;
			continue;
		}

		IReader* file = FS.r_open(full);
		if (!file)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "  - SKIP %s%s (open failed)", s.name, s.ext);
			++skipped;
			continue;
		}

		xr_string prepared, prepErrors;
		const HRESULT hr_prep = ShaderCompilerVK.Prepare(s.name, (LPCSTR)file->pointer(), file->length(),
		                                                 "main", s.target, defines, prepared, &prepErrors);
		if (FAILED(hr_prep))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "  - FAIL %s%s [%s]: %s", s.name, s.ext, s.why,
			    prepErrors.empty() ? "compile failed" : prepErrors.c_str());
			FS.r_close(file);
			++failed;
			continue;
		}

		void* spv = nullptr;
		u32 spvSize = 0;
		xr_string errors;
		xr_string cacheKey;
		VK_ShaderCache::ComputeKey(prepared.c_str(), (UINT)prepared.size(),
		                           "main", s.target, defines, cacheKey);

		spv = VK_ShaderCache::Load(cacheKey.c_str(), spvSize);
		if (!spv)
		{
			HRESULT hr = ShaderCompilerVK.CompilePrepared(s.name, prepared.c_str(), (UINT)prepared.size(),
			                                              "main", s.target, &spv, &spvSize, &errors);
			if (FAILED(hr) || !spv)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "  - FAIL %s%s [%s]: %s", s.name, s.ext, s.why,
				    errors.empty() ? "compile failed" : errors.c_str());
				FS.r_close(file);
				++failed;
				continue;
			}
			VK_ShaderCache::Store(cacheKey.c_str(), spv, spvSize);
		}
		FS.r_close(file);
		++compiled;

		// The object half of the shader path. create_shader_vk cannot be called
		// here: it fills an SVS/SPS, whose destructor routes through DEV
		// (dxRenderDeviceRender.h) into the resource manager's shader maps,
		// and this module has no map entry. Everything create_shader_vk does
		// to the SPIR-V is exercised directly instead - module creation and
		// parse_vk - so a break in either still shows up here.
		VkShaderModule module = HWVK.CreateShaderModule(spv, spvSize, s.name);
		if (VK_NULL_HANDLE == module)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "  - FAIL %s%s [%s]: vkCreateShaderModule returned null", s.name, s.ext, s.why);
			xr_free(spv);
			++failed;
			continue;
		}
		++modules;

		R_constant_table table;
		VK_StageReflection stage;
		if (!table.parse_vk(spv, spvSize, s.stage, &stage))
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "  - FAIL %s%s [%s]: reflection failed", s.name, s.ext, s.why);
			HWVK.DestroyShaderModule(module);
			xr_free(spv);
			++failed;
			continue;
		}
		++reflected;

		if (table.empty())
		{
			// Every shader in this table reads at least one constant or binds at
			// least one resource; an empty table means the reflection walked the
			// module and found nothing it recognised.
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "  ! %s%s [%s]: constant table is empty", s.name, s.ext, s.why);
			++assert_fail;
		}

		// Assertion 1: everything lands in set 0. The whole descriptor design
		// rests on this - DXC derives the set from the HLSL register space, and
		// X-Ray declares no space but the default.
		for (const VK_ResourceBinding& r : stage.resources)
			if (0 != r.set)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "  ! %s%s: resource '%s' reflected into set %u, expected 0",
				    s.name, s.ext, r.name.c_str(), r.set);
				++assert_fail;
			}

		// Assertion 2: the register-class shifts really do keep b/t/s/u apart.
		// Without them an annotated t0 and a b0 both land on binding 0 and one
		// silently overwrites the other at descriptor-push time.
		for (u32 i = 0; i < stage.resources.size(); ++i)
		{
			for (u32 j = i + 1; j < stage.resources.size(); ++j)
				if (stage.resources[i].binding == stage.resources[j].binding)
				{
					VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
					    "  ! %s%s: '%s' and '%s' share binding %u",
					    s.name, s.ext, stage.resources[i].name.c_str(),
					    stage.resources[j].name.c_str(), stage.resources[i].binding);
					++assert_fail;
				}
			for (const VK_ConstantBlock& b : stage.blocks)
				if (b.binding == stage.resources[i].binding)
				{
					VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
					    "  ! %s%s: block '%s' and resource '%s' share binding %u",
					    s.name, s.ext, b.name.c_str(), stage.resources[i].name.c_str(), b.binding);
					++assert_fail;
				}
		}

		bool layout_ok = true;
		if (s.stage == RC_dest_vertex)
		{
			SpvReflectShaderModule mod;
			if (SPV_REFLECT_RESULT_SUCCESS == spvReflectCreateShaderModule(spvSize, spv, &mod))
			{
				// Assertion 5: the input list parse_vk handed back describes the
				// same VS as the live module does. It has to, because by the time
				// a pipeline is built the module is gone and stage.inputs (copied
				// onto SVS::signature) is all that is left.
				xr_vector<VK_VertexInput> live;
				VK_VertexLayout::CollectInputs(mod, live);
				if (live.size() != stage.inputs.size())
				{
					VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
					    "  ! %s%s: %u inputs survived parse, live module has %u",
					    s.name, s.ext, u32(stage.inputs.size()), u32(live.size()));
					++assert_fail;
				}
				else
				{
					for (u32 i = 0; i < live.size(); ++i)
						if (live[i].location != stage.inputs[i].location ||
						    0 != xr_strcmp(live[i].semantic.c_str(), stage.inputs[i].semantic.c_str()))
						{
							VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
							    "  ! %s%s: input %u is '%s'@%u live but '%s'@%u after parse",
							    s.name, s.ext, i, live[i].semantic.c_str(), live[i].location,
							    stage.inputs[i].semantic.c_str(), stage.inputs[i].location);
							++assert_fail;
						}
				}

				xr_vector<VkVertexInputBindingDescription> bindings;
				xr_vector<VkVertexInputAttributeDescription> attribs;
				layout_ok = !!VK_VertexLayout::Build(stage.inputs, r5_selftest_model_decl(s.name), bindings, attribs);
				spvReflectDestroyShaderModule(&mod);
				if (layout_ok)
					++laid_out;
				else
					++assert_fail;
			}
			else
				layout_ok = false;
		}

		VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "  - %s %s%s [%s]: %u bytes, %u constants, %u resources, $Globals %u B%s",
		    layout_ok ? "PASS" : "FAIL", s.name, s.ext, s.why, spvSize,
		    u32(stage.members.size()), u32(stage.resources.size()), stage.cbuffer_size,
		    (s.stage == RC_dest_vertex) ? (layout_ok ? ", layout ok" : ", layout MISMATCH") : "");

		// Offsets for the parity diff against R4's table for the same shader.
		// That comparison cannot run in-process - it needs a DX11 build of the
		// same shader - so print what an R4 log can be diffed against.
		for (const VK_ConstantMember& m : stage.members)
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "      $c %s%s %-32s off %4u size %3u cls %u blk %u",
			    s.name, s.ext, m.name.c_str(), m.offset, m.size, m.cls_type, m.block);
		for (const VK_ResourceBinding& r : stage.resources)
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "      $r %s%s %-32s set %u bind %3u idx %5u type %u",
			    s.name, s.ext, r.name.c_str(), r.set, r.binding, r.index, r.type);

		HWVK.DestroyShaderModule(module);
		xr_free(spv);
	}

	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK selftest: %u total, %u compiled, %u modules, %u reflected, %u vs layouts, %u skipped, %u FAILED, %u assertions violated - %s",
	    total, compiled, modules, reflected, laid_out, skipped, failed, assert_fail,
	    (0 == failed && 0 == assert_fail) ? "GATE 3.0 PASS" : "GATE 3.0 FAIL");
}

//////////////////////////////////////////////////////////////////////////
// -vkselftest: regression cases for the phase-1 reflection and SPIR-V cache
// fixes (GATE 3.3). Each case compiles a few lines of inline HLSL through
// ShaderCompilerVK.Compile and reflects it with parse_vk, exactly as a pass
// would, so nothing here touches the VFS, the shader corpus or the real
// shaders_cache. A violated check only logs; it never aborts device create.

struct R5_ReflectCheck
{
	u32 checks = 0;
	u32 violated = 0;

	void expect(bool ok, LPCSTR what)
	{
		++checks;
		if (ok)
			return;
		++violated;
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! VK reflect selftest: %s", what);
	}

	void expect_eq(u32 got, u32 want, LPCSTR what)
	{
		++checks;
		if (got == want)
			return;
		++violated;
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! VK reflect selftest: %s: got %u, want %u", what, got, want);
	}

	// One PASS/FAIL line per case, DedicatedOnly like the shader selftest's
	// per-shader lines; the violations themselves are already logged above.
	void case_line(u32 violated_before, LPCSTR id) const
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "  - %s %s", violated == violated_before ? "PASS" : "FAIL", id);
	}
};

// Compile `source` for `target` and merge its reflection into `table`, the way
// a pass merges its stages. FALSE after recording the failure on `t`.
static bool r5_selftest_reflect_inline(R5_ReflectCheck& t, LPCSTR name, LPCSTR source, LPCSTR target,
                                       u32 stage, R_constant_table& table, VK_StageReflection& out)
{
	const xr_vector<std::pair<shared_str, shared_str>> no_defines;
	void* spv = nullptr;
	u32 spv_size = 0;
	xr_string errors;
	string512 msg;

	const HRESULT hr = ShaderCompilerVK.Compile(name, source, (UINT)strlen(source), "main", target,
	                                            no_defines, &spv, &spv_size, &errors);
	if (FAILED(hr) || !spv)
	{
		//	Precision-bounded: DXC diagnostics are unbounded and a truncating
		//	vsprintf_s into msg trips the CRT invalid-parameter handler.
		xr_sprintf(msg, sizeof(msg), "%s did not compile: %.380s", name, errors.empty() ? "no diagnostic" : errors.c_str());
		t.expect(false, msg);
		return false;
	}

	const BOOL parsed = table.parse_vk(spv, spv_size, stage, &out);
	xr_free(spv);
	if (!parsed)
	{
		xr_sprintf(msg, sizeof(msg), "%s was refused by reflection", name);
		t.expect(false, msg);
		return false;
	}
	return true;
}

static R_constant* r5_selftest_find_constant(R_constant_table& table, LPCSTR name, u32& count)
{
	R_constant* found = nullptr;
	count = 0;
	for (const ref_constant& c : table.table)
		if (0 == xr_strcmp(c->name.c_str(), name))
		{
			if (!found)
				found = &*c;
			++count;
		}
	return found;
}

static u32 r5_selftest_duplicate_names(R_constant_table& table)
{
	u32 duplicates = 0;
	for (u32 i = 0; i < table.table.size(); ++i)
		for (u32 j = i + 1; j < table.table.size(); ++j)
			if (0 == xr_strcmp(table.table[i]->name.c_str(), table.table[j]->name.c_str()))
				++duplicates;
	return duplicates;
}

static const VK_ResourceBinding* r5_selftest_find_resource(const VK_StageReflection& stage, LPCSTR name)
{
	for (const VK_ResourceBinding& r : stage.resources)
		if (0 == xr_strcmp(r.name.c_str(), name))
			return &r;
	return nullptr;
}

// 1D-3a (and 1D-3f for a single target): a VS and a PS that share constant
// names land on ONE R_constant per name in the merged table. The members are
// declared in different orders in the two stages so the PS pass looks names up
// in a table that already holds a sorted VS half and this call's unsorted
// appends - the situation the old lower_bound lookup got wrong.
static void r5_selftest_shared_constants(R5_ReflectCheck& t)
{
	const u32 before = t.violated;
	static const char vs_src[] =
	    "uniform float4 r5t_vs_only_z;\n"
	    "uniform float4 r5t_shared;\n"
	    "uniform float4x4 r5t_shared_m;\n"
	    "uniform float4 r5t_a_first;\n"
	    "float4 main(float4 p : POSITION) : SV_Position\n"
	    "{ return p * r5t_vs_only_z + r5t_shared + r5t_a_first + mul(p, r5t_shared_m); }\n";
	static const char ps_src[] =
	    "uniform float4 r5t_shared;\n"
	    "uniform float4x4 r5t_shared_m;\n"
	    "uniform float4 r5t_ps_only_m;\n"
	    "uniform float4 r5t_a_first;\n"
	    "float4 main(float4 p : SV_Position) : SV_Target\n"
	    "{ return p * r5t_ps_only_m + r5t_shared + r5t_a_first + mul(p, r5t_shared_m); }\n";

	R_constant_table table;
	VK_StageReflection vs, ps;
	if (r5_selftest_reflect_inline(t, "r5t_shared_vs", vs_src, "vs_5_0", RC_dest_vertex, table, vs) &&
	    r5_selftest_reflect_inline(t, "r5t_shared_ps", ps_src, "ps_5_0", RC_dest_pixel, table, ps))
	{
		t.expect_eq(r5_selftest_duplicate_names(table), 0, "1D-3a: duplicate constant names in the merged table");
		// 3 names in both stages + 1 VS-only + 1 PS-only
		t.expect_eq(u32(table.table.size()), 5, "1D-3a: merged table constant count");

		u32 n = 0;
		R_constant* shared = r5_selftest_find_constant(table, "r5t_shared", n);
		t.expect_eq(n, 1, "1D-3a: r5t_shared records");
		const u32 both = RC_dest_vertex | RC_dest_pixel;
		t.expect(shared && (shared->destination & both) == both, "1D-3a: r5t_shared carries both stage bits");
		// both stages' views of the one record survive: $Globals offsets differ
		// per stage (VS 16, PS 0)
		t.expect(shared && shared->vs.index == 16 && shared->ps.index == 0,
		         "1D-3a: r5t_shared keeps both stages' offsets on one record");

		R_constant* ps_only = r5_selftest_find_constant(table, "r5t_ps_only_m", n);
		t.expect(ps_only && 0 == (ps_only->destination & RC_dest_vertex), "1D-3a: PS-only constant is not marked for the VS");

		t.expect_eq(u32(vs.members.size()), 4, "1D-3a: VS members");
		t.expect_eq(u32(ps.members.size()), 4, "1D-3a: PS members");

		// 1D-3f, the plain case: one SV_Target is one attachment
		t.expect_eq(ps.output_count, 1, "1D-3f: single SV_Target output_count");
	}
	t.case_line(before, "1D-3a shared constants, 1D-3f single target");
}

// 1D-3b: one resource name declared by both stages with different registers.
// R4 asserts; R5 keeps the first stage's slot (PS parses first here) and
// reports the conflict. The report is an Error log and a hard failure on
// purpose, so the counters are put back afterwards: this case provokes it, it
// is not a real shader defect.
static void r5_selftest_shared_resource(R5_ReflectCheck& t)
{
	const u32 before = t.violated;
	static const char ps_src[] =
	    "Texture2D r5t_shared_tex : register(t1);\n"
	    "float4 main(float4 p : SV_Position) : SV_Target\n"
	    "{ return p + r5t_shared_tex.Load(int3(0, 0, 0)); }\n";
	static const char vs_src[] =
	    "Texture2D r5t_shared_tex : register(t2);\n"
	    "float4 main(float4 p : POSITION) : SV_Position\n"
	    "{ return p + r5t_shared_tex.Load(int3(0, 0, 0)); }\n";

	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "  - 1D-3b provokes one 'declared by two stages' reflection error; it is expected");
	const u32 hard_before = HWVK.hard_failures;
	const LPCSTR hard_first_before = HWVK.hard_failure_first;

	R_constant_table table;
	VK_StageReflection ps, vs;
	if (r5_selftest_reflect_inline(t, "r5t_shared_tex_ps", ps_src, "ps_5_0", RC_dest_pixel, table, ps) &&
	    r5_selftest_reflect_inline(t, "r5t_shared_tex_vs", vs_src, "vs_5_0", RC_dest_vertex, table, vs))
	{
		t.expect_eq(HWVK.hard_failures - hard_before, 1, "1D-3b: conflict reported as one hard failure");

		u32 n = 0;
		R_constant* c = r5_selftest_find_constant(table, "r5t_shared_tex", n);
		t.expect_eq(n, 1, "1D-3b: r5t_shared_tex records");
		t.expect_eq(c ? c->samp.index : u32(-1), r5_vk_resource_index(R5_VK_RESOURCE_TEXTURE, R5_VK_STAGE_PIXEL, 1),
		            "1D-3b: first stage (PS t1) keeps the slot");
		t.expect(c && c->samp.cls == RC_dx10texture, "1D-3b: slot class stays texture");

		// the VS's own reflection is untouched by the conflict
		const VK_ResourceBinding* vs_res = r5_selftest_find_resource(vs, "r5t_shared_tex");
		t.expect_eq(vs_res ? vs_res->index : u32(-1), r5_vk_resource_index(R5_VK_RESOURCE_TEXTURE, R5_VK_STAGE_VERTEX, 2),
		            "1D-3b: VS stage reflection keeps its own index");
	}
	HWVK.hard_failures = hard_before;
	HWVK.hard_failure_first = hard_first_before;
	t.case_line(before, "1D-3b shared resource name keeps the first stage's binding");
}

// 1D-3c: a cbuffer `bool`. DXC lowers it to a uint in the uniform block, so no
// OpTypeBool member ever reaches reflection from HLSL and it maps to RC_int.
// RC_bool is therefore NOT reachable here: MapSpvType's OpTypeBool branch is
// private and has no HLSL-constructible input, so this case pins the behaviour
// that IS observable (bool -> RC_int, int -> RC_int, float -> RC_float) and
// leaves the OpTypeBool -> RC_bool mapping to the code review of dc481c15.
static void r5_selftest_bool_member(R5_ReflectCheck& t)
{
	const u32 before = t.violated;
	static const char ps_src[] =
	    "uniform bool r5t_flag;\n"
	    "uniform int r5t_int;\n"
	    "uniform float r5t_flt;\n"
	    "float4 main(float4 p : SV_Position) : SV_Target\n"
	    "{ return (r5t_flag ? p : p * float(r5t_int)) * r5t_flt; }\n";

	R_constant_table table;
	VK_StageReflection ps;
	if (r5_selftest_reflect_inline(t, "r5t_bool_ps", ps_src, "ps_5_0", RC_dest_pixel, table, ps))
	{
		u32 n = 0;
		R_constant* flag = r5_selftest_find_constant(table, "r5t_flag", n);
		R_constant* i = r5_selftest_find_constant(table, "r5t_int", n);
		R_constant* f = r5_selftest_find_constant(table, "r5t_flt", n);
		t.expect_eq(flag ? flag->type : u32(-1), RC_int, "1D-3c: cbuffer bool reflects as RC_int (DXC lowers it to uint)");
		t.expect_eq(i ? i->type : u32(-1), RC_int, "1D-3c: cbuffer int reflects as RC_int");
		t.expect_eq(f ? f->type : u32(-1), RC_float, "1D-3c: cbuffer float reflects as RC_float");
	}
	t.case_line(before, "1D-3c bool/int/float member types (bool is RC_int via DXC)");
}

// 1D-3d: StructuredBuffer is an SRV (t window, texture class), RWStructuredBuffer
// a UAV (u window, UAV class), Buffer<float4> a texel-buffer SRV; all three
// carry their descriptor type and the buffer flag on vk_dim.
static void r5_selftest_buffer_resources(R5_ReflectCheck& t)
{
	const u32 before = t.violated;
	static const char ps_src[] =
	    "StructuredBuffer<float4> r5t_sb : register(t3);\n"
	    "RWStructuredBuffer<float4> r5t_rwsb : register(u1);\n"
	    "Buffer<float4> r5t_texel : register(t4);\n"
	    "float4 main(float4 p : SV_Position) : SV_Target\n"
	    "{ r5t_rwsb[0] = p; return r5t_sb[0] + r5t_texel[1]; }\n";

	struct Want
	{
		LPCSTR name;
		u16 type;
		R5_VK_ResourceClass cls;
		u32 slot;
		SpvReflectDescriptorType desc;
	};
	static const Want wants[] =
	{
		{"r5t_sb", RC_dx10texture, R5_VK_RESOURCE_TEXTURE, 3, SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER},
		{"r5t_texel", RC_dx10texture, R5_VK_RESOURCE_TEXTURE, 4, SPV_REFLECT_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER},
		{"r5t_rwsb", RC_dx11UAV, R5_VK_RESOURCE_UAV, 1, SPV_REFLECT_DESCRIPTOR_TYPE_STORAGE_BUFFER},
	};

	R_constant_table table;
	VK_StageReflection ps;
	if (r5_selftest_reflect_inline(t, "r5t_buffers_ps", ps_src, "ps_5_0", RC_dest_pixel, table, ps))
	{
		for (const Want& w : wants)
		{
			string256 msg;
			const VK_ResourceBinding* r = r5_selftest_find_resource(ps, w.name);
			xr_sprintf(msg, sizeof(msg), "1D-3d: %s is reflected", w.name);
			t.expect(r != nullptr, msg);
			if (!r)
				continue;

			xr_sprintf(msg, sizeof(msg), "1D-3d: %s RC class", w.name);
			t.expect_eq(r->type, w.type, msg);
			xr_sprintf(msg, sizeof(msg), "1D-3d: %s descriptor type", w.name);
			t.expect_eq(r->desc_type, u32(w.desc), msg);
			xr_sprintf(msg, sizeof(msg), "1D-3d: %s engine index (class window + slot)", w.name);
			t.expect_eq(r->index, r5_vk_resource_index(w.cls, R5_VK_STAGE_PIXEL, w.slot), msg);
			xr_sprintf(msg, sizeof(msg), "1D-3d: %s binding", w.name);
			t.expect_eq(r->binding, r5_vk_resource_binding_base(w.cls, R5_VK_STAGE_PIXEL) + w.slot, msg);
			xr_sprintf(msg, sizeof(msg), "1D-3d: %s vk_dim marks a buffer of that descriptor type", w.name);
			t.expect(r5_vk_dim_is_buffer(r->dim) && r5_vk_dim_buffer_descriptor_type(r->dim) == u32(w.desc), msg);
		}
	}
	t.case_line(before, "1D-3d StructuredBuffer / RWStructuredBuffer / Buffer<T>");
}

// 1D-3e: explicit Dim mapping. R_constant::VK_DIM_* only names 2D/cube/3D, so
// 1D and 1D-array stand in as 2D, 2D-array is 2D, cube-array is cube, and the
// exact shape stays on image_dim/image_arrayed. Two of these (1D, cube-array)
// emit the substitution warning, which is expected.
static void r5_selftest_image_dims(R5_ReflectCheck& t)
{
	const u32 before = t.violated;
	static const char ps_src[] =
	    "Texture1D<float4> r5t_t1d : register(t0);\n"
	    "Texture2D<float4> r5t_t2d : register(t1);\n"
	    "Texture2DArray<float4> r5t_t2da : register(t2);\n"
	    "TextureCube<float4> r5t_tcube : register(t3);\n"
	    "TextureCubeArray<float4> r5t_tcubea : register(t4);\n"
	    "Texture3D<float4> r5t_t3d : register(t5);\n"
	    "SamplerState r5t_smp : register(s0);\n"
	    "float4 main(float4 p : SV_Position) : SV_Target\n"
	    "{ return r5t_t1d.SampleLevel(r5t_smp, p.x, 0) + r5t_t2d.SampleLevel(r5t_smp, p.xy, 0)\n"
	    "       + r5t_t2da.SampleLevel(r5t_smp, p.xyz, 0) + r5t_tcube.SampleLevel(r5t_smp, p.xyz, 0)\n"
	    "       + r5t_tcubea.SampleLevel(r5t_smp, p, 0) + r5t_t3d.SampleLevel(r5t_smp, p.xyz, 0); }\n";

	struct Want
	{
		LPCSTR name;
		u32 image_dim;
		u32 arrayed;
		u16 view;
	};
	static const Want wants[] =
	{
		{"r5t_t1d", SpvDim1D, 0, R_constant::VK_DIM_2D},
		{"r5t_t2d", SpvDim2D, 0, R_constant::VK_DIM_2D},
		{"r5t_t2da", SpvDim2D, 1, R_constant::VK_DIM_2D},
		{"r5t_tcube", SpvDimCube, 0, R_constant::VK_DIM_CUBE},
		{"r5t_tcubea", SpvDimCube, 1, R_constant::VK_DIM_CUBE},
		{"r5t_t3d", SpvDim3D, 0, R_constant::VK_DIM_3D},
	};

	R_constant_table table;
	VK_StageReflection ps;
	if (r5_selftest_reflect_inline(t, "r5t_dims_ps", ps_src, "ps_5_0", RC_dest_pixel, table, ps))
	{
		for (const Want& w : wants)
		{
			string256 msg;
			const VK_ResourceBinding* r = r5_selftest_find_resource(ps, w.name);
			xr_sprintf(msg, sizeof(msg), "1D-3e: %s is reflected", w.name);
			t.expect(r != nullptr, msg);
			if (!r)
				continue;

			xr_sprintf(msg, sizeof(msg), "1D-3e: %s view type", w.name);
			t.expect_eq(r->dim, w.view, msg);
			xr_sprintf(msg, sizeof(msg), "1D-3e: %s exact image dim", w.name);
			t.expect_eq(r->image_dim, w.image_dim, msg);
			xr_sprintf(msg, sizeof(msg), "1D-3e: %s arrayed bit", w.name);
			t.expect_eq(r->image_arrayed, w.arrayed, msg);
		}
	}
	t.case_line(before, "1D-3e image Dim mapping (1D/2D-array->2D, cube-array->cube)");
}

// 1D-3g: what the shader bus reads from reflection. A `uint` member is RC_uint
// only under the `bus_` prefix (any other uint stays RC_int), and every member
// carries its declared byte size (an array or matrix spans all its rows).
// A `bus_` Buffer<uint4> reports dimension BUFFER with a UINT return type.
// The expected values are the D3D numbering (d3dcommon.h) R_constant carries on
// every backend: BUFFER = 1, return type UINT = 4.
static void r5_selftest_bus_reflection(R5_ReflectCheck& t)
{
	const u32 before = t.violated;
	static const char ps_src[] =
	    "uniform uint4 bus_u;\n"
	    "uniform uint r5t_plain_u;\n"
	    "uniform float4 bus_v;\n"
	    "uniform float4 bus_arr[8];\n"
	    "uniform float4x4 bus_m;\n"
	    "Buffer<uint4> bus_buf : register(t2);\n"
	    "float4 main(float4 p : SV_Position) : SV_Target\n"
	    "{ return float4(bus_u) * float(r5t_plain_u) + bus_v + bus_arr[(uint)p.x & 7u] + mul(bus_m, p) + float4(bus_buf[0]); }\n";

	R_constant_table table;
	VK_StageReflection ps;
	if (r5_selftest_reflect_inline(t, "r5t_bus_ps", ps_src, "ps_5_0", RC_dest_pixel, table, ps))
	{
		u32 n = 0;
		R_constant* bus_u = r5_selftest_find_constant(table, "bus_u", n);
		R_constant* plain_u = r5_selftest_find_constant(table, "r5t_plain_u", n);
		R_constant* bus_v = r5_selftest_find_constant(table, "bus_v", n);
		R_constant* bus_arr = r5_selftest_find_constant(table, "bus_arr", n);
		R_constant* bus_m = r5_selftest_find_constant(table, "bus_m", n);
		R_constant* bus_buf = r5_selftest_find_constant(table, "bus_buf", n);
		t.expect_eq(bus_u ? bus_u->type : u32(-1), RC_uint, "1D-3g: uint4 bus_u reflects as RC_uint");
		t.expect_eq(plain_u ? plain_u->type : u32(-1), RC_int, "1D-3g: a non-bus uint stays RC_int");
		t.expect_eq(bus_v ? bus_v->ps.size : 0, 16, "1D-3g: float4 bus_v declared size");
		t.expect_eq(bus_arr ? bus_arr->ps.size : 0, 128, "1D-3g: float4 bus_arr[8] declared size spans every row");
		t.expect_eq(bus_m ? bus_m->ps.size : 0, 64, "1D-3g: float4x4 bus_m declared size");
		t.expect_eq(bus_buf ? bus_buf->dimension : u32(-1), 1, "1D-3g: Buffer<uint4> dimension is BUFFER");
		t.expect_eq(bus_buf ? bus_buf->return_type : u32(-1), 4, "1D-3g: Buffer<uint4> return type is UINT");
	}
	t.case_line(before, "1D-3g shader bus lanes: RC_uint, declared sizes, buffer dimension");
}

// 1D-3f: output_count is highest SV_Target slot + 1, not the number written.
static void r5_selftest_output_count(R5_ReflectCheck& t)
{
	const u32 before = t.violated;
	static const char ps_src[] =
	    "struct PSOut { float4 c0 : SV_Target0; float4 c3 : SV_Target3; };\n"
	    "PSOut main(float4 p : SV_Position)\n"
	    "{ PSOut o; o.c0 = p; o.c3 = p * 2.0; return o; }\n";

	R_constant_table table;
	VK_StageReflection ps;
	if (r5_selftest_reflect_inline(t, "r5t_targets_ps", ps_src, "ps_5_0", RC_dest_pixel, table, ps))
		t.expect_eq(ps.output_count, 4, "1D-3f: SV_Target0 + SV_Target3 output_count");
	t.case_line(before, "1D-3f SV_Target0 + SV_Target3 needs four attachments");
}

static bool r5_selftest_read_file(LPCSTR path, xr_vector<u8>& out)
{
	out.clear();
	FILE* f = fopen(path, "rb");
	if (!f)
		return false;
	fseek(f, 0, SEEK_END);
	const long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	bool ok = false;
	if (size > 0)
	{
		out.resize(size_t(size));
		ok = 1 == fread(out.data(), out.size(), 1, f);
	}
	fclose(f);
	return ok;
}

// 1D-5: the SPIR-V cache serves only what it wrote. Runs on temp files through
// LoadPath/StorePath (the same code Load/Store run) so the real shaders_cache is
// never touched. A cache file is a 16-byte header {magic, format, size, hash},
// four u32, then the SPIR-V; the corruptions below address those fields by
// offset, so a layout change fails here loudly and wants this case revisited.
static void r5_selftest_spv_cache(R5_ReflectCheck& t)
{
	const u32 before = t.violated;
	static const char ps_src[] = "float4 main(float4 p : SV_Position) : SV_Target { return p; }\n";
	const xr_vector<std::pair<shared_str, shared_str>> no_defines;
	void* spv = nullptr;
	u32 spv_size = 0;
	xr_string errors;
	const HRESULT hr = ShaderCompilerVK.Compile("r5t_cache_ps", ps_src, (UINT)(sizeof(ps_src) - 1), "main", "ps_5_0",
	                                            no_defines, &spv, &spv_size, &errors);
	if (FAILED(hr) || !spv)
	{
		t.expect(false, "1D-5: the cache payload shader did not compile");
		t.case_line(before, "1D-5 SPIR-V cache integrity");
		return;
	}

	string_path tmp, dir, path;
	::GetTempPathA(sizeof(tmp), tmp);
	xr_sprintf(dir, sizeof(dir), "%sr5_spv_selftest_%lu", tmp, (unsigned long)::GetCurrentProcessId());
	xr_vector<xr_string> staged;
	u32 out_size = 0;

	// a freshly written file round-trips byte for byte
	xr_sprintf(path, sizeof(path), "%s\\roundtrip.spv", dir);
	staged.push_back(path);
	VK_ShaderCache::StorePath(path, "r5t_roundtrip", spv, spv_size);
	void* back = VK_ShaderCache::LoadPath(path, "r5t_roundtrip", out_size);
	t.expect(back != nullptr, "1D-5: a freshly stored file loads");
	if (back)
	{
		t.expect_eq(out_size, spv_size, "1D-5: round-trip size");
		t.expect(0 == memcmp(back, spv, spv_size), "1D-5: round-trip bytes");
		xr_free(back);
	}

	xr_vector<u8> file;
	if (r5_selftest_read_file(path, file) && file.size() == spv_size + 16)
	{
		// each variant is staged as its own file and must be a miss
		auto expect_miss = [&](LPCSTR name, const u8* data, u32 size, LPCSTR what)
		{
			string_path p;
			xr_sprintf(p, sizeof(p), "%s\\%s.spv", dir, name);
			staged.push_back(p);
			if (!VK_ShaderCache::WriteFileAtomic(p, data, size, nullptr, 0))
			{
				t.expect(false, "1D-5: could not stage a cache variant in the temp directory");
				return;
			}
			u32 sz = 0;
			void* hit = VK_ShaderCache::LoadPath(p, name, sz);
			t.expect(hit == nullptr, what);
			if (hit)
				xr_free(hit);
		};

		expect_miss("truncated12", file.data(), 12, "1D-5: a truncated 12-byte file is a cache miss");
		expect_miss("cut_tail", file.data(), u32(file.size()) - 4, "1D-5: a file missing its last word is a cache miss");
		expect_miss("raw_spirv", (const u8*)spv, spv_size, "1D-5: a headerless raw SPIR-V file is a cache miss");

		xr_vector<u8> bad = file;
		bad[12] ^= 0xFF; // hash field
		expect_miss("bad_hash", bad.data(), u32(bad.size()), "1D-5: a corrupted hash is a cache miss");
		bad = file;
		bad[4] ^= 0xFF; // format epoch
		expect_miss("bad_format", bad.data(), u32(bad.size()), "1D-5: a wrong format epoch is a cache miss");
		bad = file;
		bad[bad.size() - 1] ^= 0xFF; // payload
		expect_miss("bad_payload", bad.data(), u32(bad.size()), "1D-5: a corrupted payload is a cache miss");
	}
	else
		t.expect(false, "1D-5: the stored file is not header + payload (16-byte header assumed)");

	for (const xr_string& s : staged)
		::DeleteFileA(s.c_str());
	::RemoveDirectoryA(dir);
	xr_free(spv);
	t.case_line(before, "1D-5 SPIR-V cache: truncated/corrupt files miss, a stored file round-trips");
}

static void r5_reflection_selftest()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK reflect selftest: DXC unavailable, aborted");
		return;
	}

	R5_ReflectCheck t;
	r5_selftest_shared_constants(t);
	r5_selftest_shared_resource(t);
	r5_selftest_bool_member(t);
	r5_selftest_buffer_resources(t);
	r5_selftest_image_dims(t);
	r5_selftest_bus_reflection(t);
	r5_selftest_output_count(t);
	r5_selftest_spv_cache(t);

	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK reflect selftest: %u checks, %u violated - %s",
	    t.checks, t.violated, 0 == t.violated ? "GATE 3.3 PASS" : "GATE 3.3 FAIL");
}

//////////////////////////////////////////////////////////////////////////
// Standard constant binders for a REFLECTED table. Contract in
// r5_corpus_shader.h.
//
// A table R5 builds from SPIR-V has never been through a blender pass, so every
// R_constant in it carries handler == nullptr and CBackend::set_Constants has
// nothing to call: the shader then reads whatever the previous draw left in the
// ring. Routing through CBlender_Compile::ApplyStandardMapping reuses the one
// name->handler registry the engine has - the static list plus DEV's
// per-renderer setup list - instead of R5 growing a second one.

// TRUE when the per-renderer setup list carries `name`. Only the -dxdebug
// invariant below needs this: the list is registered by CRender::create, which
// runs after device Create(), so a table reflected by the Create()-time
// selftests legitimately has no binder for anything on it yet.
static bool r5_binder_registered(LPCSTR name)
{
	if (!DEV)
		return false;
	for (const auto& cs : DEV->v_constant_setup)
		if (0 == xr_strcmp(cs.first.c_str(), name))
			return true;
	return false;
}

// -dxdebug invariant, declared in r5_corpus_shader.h: a reflected name the
// standard mapping owns must carry a handler by the time its table is complete.
// A null handler there is a silent defect on screen - stale camera-space
// matrices from m_inv_V, a wrong NDC map from screen_res, a collapsed
// view-space reconstruction from pos_decompression_params - so it is named at
// load time instead.
//
// m_inv_V and screen_res are in the static registry, so a reflected one is
// always required. pos_decompression_params comes from the per-renderer list and
// is only required once that list carries it.
//
// Deliberately NOT run from r5_attach_standard_binders: attaching happens once
// per STAGE, and a table whose stages are still arriving would report the same
// name again on every merge. The caller that knows a table is complete runs this
// exactly once.
u32 r5_verify_standard_binders(R_constant_table& table, LPCSTR who)
{
	//	-vkselftest runs the pipeline selftest, which folds this result into its
	//	own verdict: it must not silently pass because -dxdebug is absent.
	if (!RenderDebug::Enabled() && !Core.ParamsData.test(ECoreParams::vkselftest))
		return 0;

	static const LPCSTR always_registered[] = {"m_inv_V", "screen_res"};
	u32 violations = 0;

	for (LPCSTR name : always_registered)
	{
		const R_constant* C = table.get(name);
		if (!C || C->handler)
			continue;
		++violations;
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! %s: reflected %s has no binder - it will read the previous draw's value", who, name);
	}

	const LPCSTR pos_decompress = "pos_decompression_params";
	const R_constant* C = table.get(pos_decompress);
	if (C && !C->handler)
	{
		if (r5_binder_registered(pos_decompress))
		{
			++violations;
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "  ! %s: reflected %s has no binder - view-space position reconstruction will collapse",
			    who, pos_decompress);
		}
		else
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "  ~ %s: %s reflected before its binder is registered", who, pos_decompress);
	}

	return violations;
}

void r5_attach_standard_binders(R_constant_table& table)
{
	CBlender_Compile::ApplyStandardMapping(table);
}

//////////////////////////////////////////////////////////////////////////
// The one compile path for a DEPLOYED corpus shader - r3\<name><ext> off
// $game_shaders$, i.e. whatever body the VFS/overlay order resolves to -
// handing back the module plus its reflection, merged into `table`.
// Declared in r5_corpus_shader.h; contract documented there.
//
// Deliberately not routed through create_shader_vk: that fills an SVS/SPS
// owned by a CResourceManager shader map, and the callers here (the -dxdebug
// self-test, the corpus passes) hold caller-owned VkShaderModules instead.
// On every failure return `out_module` is VK_NULL_HANDLE: a module this call
// created but could not reflect is destroyed here, never handed back.
bool r5_corpus_shader_load(LPCSTR name, LPCSTR ext, LPCSTR target, u32 stage,
                           const xr_vector<std::pair<shared_str, shared_str>>& defines,
                           VkShaderModule& out_module, R_constant_table& table,
                           VK_StageReflection& out_stage)
{
	out_module = VK_NULL_HANDLE;
	string_path rel, full;
	xr_strcpy(rel, "r3\\");
	xr_strcat(rel, name);
	if (!FS.exist(full, "$game_shaders$", rel, ext))
	{
		//	Direct corpus loads fail closed. R4's ResourceManager fallback
		//	remains separate: its stub_default replacement is only safe for
		//	the resource-manager's expected interface, while this loader's
		//	reflection feeds a caller-owned vertex layout and pipeline. A
		//	generic stub can have incompatible varyings, so substituting it
		//	would turn a missing source into a malformed/partial pipeline.
		VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "  - %s%s not in this install (direct corpus load refused)", name, ext);
		return false;
	}

	IReader* file = FS.r_open(full);
	if (!file)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  - FAIL %s%s: source could not be opened (direct corpus load refused)", name, ext);
		return false;
	}

	void* spv = nullptr;
	u32 spvSize = 0;
	xr_string prepared, prepErrors;
	const HRESULT hr_prep = ShaderCompilerVK.Prepare(name, (LPCSTR)file->pointer(), file->length(),
	                                                 "main", target, defines, prepared, &prepErrors);
	if (FAILED(hr_prep))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  - FAIL %s%s: %s", name, ext, prepErrors.empty() ? "compile failed" : prepErrors.c_str());
		FS.r_close(file);
		return false;
	}

	xr_string errors, cacheKey;
	VK_ShaderCache::ComputeKey(prepared.c_str(), (UINT)prepared.size(),
	                           "main", target, defines, cacheKey);
	spv = VK_ShaderCache::Load(cacheKey.c_str(), spvSize);
	if (!spv)
	{
		const HRESULT hr = ShaderCompilerVK.CompilePrepared(name, prepared.c_str(), (UINT)prepared.size(),
		                                                    "main", target, &spv, &spvSize, &errors);
		if (FAILED(hr) || !spv)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "  - FAIL %s%s: %s", name, ext, errors.empty() ? "compile failed" : errors.c_str());
			FS.r_close(file);
			return false;
		}
		VK_ShaderCache::Store(cacheKey.c_str(), spv, spvSize);
	}
	FS.r_close(file);

	out_module = HWVK.CreateShaderModule(spv, spvSize, name);
	const bool ok = (VK_NULL_HANDLE != out_module) && !!table.parse_vk(spv, spvSize, stage, &out_stage);
	if (!ok && VK_NULL_HANDLE != out_module)
	{
		HWVK.DestroyShaderModule(out_module);
		out_module = VK_NULL_HANDLE;
	}
	if (ok)
	{
		//	Every name this stage just merged in - and every name an earlier
		//	stage merged into the same table - gets the handler R4 attaches
		//	before publishing a constant table. Re-run per stage rather than
		//	once per pass because a merge only reaches names already present:
		//	re-applying is idempotent, so the names an earlier stage bound keep
		//	the handler they already have.
		r5_attach_standard_binders(table);
	}
	else
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  - FAIL %s%s: module or reflection", name, ext);
	}

	xr_free(spv);
	return ok;
}

//////////////////////////////////////////////////////////////////////////
// -vkselftest: build a real VkPipeline out of live shaders and check that the
// cache is deterministic.
//
// The shader self-test above stops at reflection. This one carries the same
// modules the rest of the way - vertex layout, descriptor set layout, state
// conversion, vkCreateGraphicsPipelines - so the whole PSO path runs before
// anything in the render layer depends on it. It is the only exercise of the
// state converters until draws start reaching the backend.

void r5_pipeline_selftest()
{
	if (!ShaderCompilerVK.IsLoaded() && !ShaderCompilerVK.Initialize())
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK psotest: DXC unavailable, aborted");
		return;
	}

	xr_vector<std::pair<shared_str, shared_str>> defines;
	string_path sh_name;
	r5_build_shader_defines(defines, sh_name);

	u32 assert_fail = 0;

	// One table for both stages, which is what a pass holds: the constant and
	// resource names of every stage merged, and the only thing the descriptor
	// set layout is built from.
	R_constant_table table;
	VK_StageReflection vs_stage, ps_stage;
	VkShaderModule vs = VK_NULL_HANDLE, ps = VK_NULL_HANDLE;

	if (!r5_corpus_shader_load("deffer_base_bump", ".vs", "vs_5_0", RC_dest_vertex, defines, vs, table, vs_stage) ||
		!r5_corpus_shader_load("deffer_base_bump", ".ps", "ps_5_0", RC_dest_pixel, defines, ps, table, ps_stage))
	{
		//	r5_corpus_shader_load disposes of its own failed module, but the
		//	VS may have loaded before the PS failed, so a held handle is
		//	released here.
		if (VK_NULL_HANDLE != vs)
			HWVK.DestroyShaderModule(vs);
		if (VK_NULL_HANDLE != ps)
			HWVK.DestroyShaderModule(ps);
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK psotest: GATE 3.2 FAIL (shaders unavailable)");
		return;
	}

	//	Both stages are merged now, so the pass's table is in the state a real
	//	pass publishes it in. Folding the standard-binder invariant into GATE
	//	3.2 is what makes a regression in the mapping a failed self-test rather
	//	than a stale value on screen.
	assert_fail += r5_verify_standard_binders(table, "deffer_base_bump");

	// A state block the way a blender records one: G-buffer geometry, depth
	// test and write on, no blending, back faces culled.
	SimulatorStates state_code;
	state_code.set_RS(D3DRS_ZENABLE, TRUE);
	state_code.set_RS(D3DRS_ZWRITEENABLE, TRUE);
	state_code.set_RS(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
	state_code.set_RS(D3DRS_CULLMODE, D3DCULL_CCW);
	state_code.set_RS(D3DRS_ALPHABLENDENABLE, FALSE);
	state_code.set_RS(D3DRS_STENCILENABLE, FALSE);
	state_code.set_SAMP(0, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
	state_code.set_SAMP(0, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
	state_code.set_SAMP(0, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
	state_code.set_SAMP(0, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP);
	state_code.set_SAMP(0, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);

	vkState* state = vkState::Create(state_code);

	// Assertion 1: the tokens survived the walk. z_func and cull_mode default
	// to different values, so both prove the switch reached them.
	if (state->z_func != D3DCMP_LESSEQUAL || state->cull_mode != D3DCULL_CCW ||
		state->blend_enable != FALSE)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! state code did not convert: z_func %u cull %u blend %u",
		    state->z_func, state->cull_mode, state->blend_enable);
		++assert_fail;
	}

	// Assertion 2: the sampler tokens resolved to a real VkSampler. Three
	// linear filters plus wrap addressing is the commonest sampler in the
	// corpus; if this one comes back null the whole texture path is dead.
	if (VK_NULL_HANDLE == state->samplers[R5_SS_PIXEL][0])
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! sampler slot 0 did not resolve");
		++assert_fail;
	}

	VK_PipelineBuildInfo info;
	info.vs_inputs = &vs_stage.inputs;
	info.d3d_elements = g_SelfTestDecl;
	info.ctable = &table;
	info.stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	info.state = state;   // Build refuses a key whose state_uid has no matching state

	// Formats stand in for the G-buffer the render-target layer will own.
	VK_PipelineKey key;
	key.vs = vs;
	key.ps = ps;
	key.SetState(state);
	key.decl_uid = r5_next_object_uid();   // identity only: the fake decl is no SDeclaration
	key.colorwrite_mask = state->write_mask[0];
	key.fill_mode = state->fill_mode;
	key.topology_class = R5_TOPO_TRIANGLE;
	key.color_count = 3;
	key.color[0] = VK_FORMAT_R8G8B8A8_UNORM;
	key.color[1] = VK_FORMAT_R16G16B16A16_SFLOAT;
	key.color[2] = VK_FORMAT_R8G8B8A8_UNORM;
	key.depth = VK_FORMAT_D32_SFLOAT_S8_UINT;
	key.samples = VK_SAMPLE_COUNT_1_BIT;

	const u32 builds_before = PipelineManagerVK.builds;
	const u32 hits_before = PipelineManagerVK.hits;

	VK_PipelineManager::Entry first = PipelineManagerVK.GetGraphics(key, info);
	if (VK_NULL_HANDLE == first.pipeline || VK_NULL_HANDLE == first.layout)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! pipeline build failed");
		++assert_fail;
	}

	// Assertion 3: the same key hits. A key with padding left uninitialised
	// misses here every time, which is the failure this catches.
	VK_PipelineManager::Entry second = PipelineManagerVK.GetGraphics(key, info);
	if (second.pipeline != first.pipeline)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! identical key produced a second pipeline");
		++assert_fail;
	}

	// Assertion 4: a key that differs in one field misses. Colour write mask
	// is the field to vary: it is not dynamic state in core Vulkan 1.3, so it
	// has to be part of the identity or two draws with different masks would
	// share a pipeline and one of them would write the wrong channels.
	VK_PipelineKey key2 = key;
	key2.colorwrite_mask = D3DCOLORWRITEENABLE_RED;
	VK_PipelineManager::Entry third = PipelineManagerVK.GetGraphics(key2, info);
	if (third.pipeline == first.pipeline || VK_NULL_HANDLE == third.pipeline)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! colour write mask is not part of the pipeline identity");
		++assert_fail;
	}

	// Assertion 5: both variants share one layout. The layout is keyed on the
	// constant table, so a pass that builds several pipelines must not build
	// several descriptor set layouts - push-descriptor compatibility depends on
	// them being the same object.
	if (third.layout != first.layout)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! two pipelines from one constant table have different layouts");
		++assert_fail;
	}

	const u32 built = PipelineManagerVK.builds - builds_before;
	const u32 hit = PipelineManagerVK.hits - hits_before;

	if (2 != built || 1 != hit)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "  ! expected 2 builds and 1 hit");
		++assert_fail;
	}

	// Drop the cache first: it keys pipelines on the state pointer and the
	// module handles, so both must outlive every entry that names them. The
	// state does not belong to a CResourceManager here, so it is released by
	// hand once nothing can match it.
	PipelineManagerVK.Invalidate();
	state->Release();
	HWVK.DestroyShaderModule(vs);
	HWVK.DestroyShaderModule(ps);

	VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK psotest: %u built, %u hits, %u failures, %u VS inputs, %u constants, %u resources - %s",
	    built, hit, u32(PipelineManagerVK.failures),
	    u32(vs_stage.inputs.size()), u32(table.table.size()), u32(vs_stage.resources.size()),
	    (0 == assert_fail) ? "GATE 3.2 PASS" : "GATE 3.2 FAIL");
}

//////////////////////////////////////////////////////////////////////////
// window properties: ports dx10HW::updateWindowProps (dx10HW.cpp)
// into the R5 device render so the game window is positioned, styled, and
// shown. Without this the HWND sits hidden, the swapchain surface has no
// pixels, and the engine either loops in Sleep(1) (b_is_Active==FALSE) or
// retries OUT_OF_DATE recreates forever.

extern u32 g_screenmode;
extern void GetMonitorResolution(u32& horizontal, u32& vertical);
extern void GetMonitorPosition(int& x, int& y);

//	TRUE when fullscreen switched the display mode away from the desktop's;
//	the switch must be undone when leaving fullscreen and at device teardown
//	or the desktop stays at the game resolution.
static bool g_display_mode_changed = false;

static void r5_restore_display_mode()
{
	if (!g_display_mode_changed)
		return;
	g_display_mode_changed = false;
	ChangeDisplaySettings(nullptr, 0);
}

static void UpdateWindowProperties(HWND hWnd)
{
	//	Fullscreen is a real display-mode switch, matching what DXGI's exclusive
	//	fullscreen does for R4; without it "fullscreen 800x600" is only a
	//	native-res borderless. GetMonitorResolution reads live monitor info, so
	//	the sizing below picks the new mode up unmodified.
	//	ponytail: primary display only - ChangeDisplaySettingsEx with the
	//	startup monitor's device name if multi-monitor fullscreen matters.
	if (g_screenmode == 2 && psCurrentVidMode[0] && psCurrentVidMode[1])
	{
		DEVMODEA dm{};
		dm.dmSize = sizeof(dm);
		dm.dmPelsWidth = psCurrentVidMode[0];
		dm.dmPelsHeight = psCurrentVidMode[1];
		dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;

		//	Same policy as dx10HW::selectRefresh (dx10HW.cpp): rs_refresh_60hz
		//	or -60hz pins 60 Hz; otherwise the highest enumerated rate above
		//	60 Hz for this resolution wins. R4 feeds the chosen rate into
		//	DXGI's ResizeTarget; R5 has no DXGI mode-desc, so it rides the
		//	same ChangeDisplaySettingsA call that already picks the
		//	resolution, via dmDisplayFrequency.
		u32 requested_hz = 60;
		if (!psDeviceFlags.is(rsRefresh60hz) && !Core.ParamsData.test(ECoreParams::_60hz))
		{
			DEVMODEA probe{};
			probe.dmSize = sizeof(probe);
			for (int i = 0; EnumDisplaySettingsA(nullptr, i, &probe); ++i)
			{
				if (probe.dmPelsWidth == psCurrentVidMode[0] && probe.dmPelsHeight == psCurrentVidMode[1] &&
				    probe.dmDisplayFrequency > requested_hz)
					requested_hz = probe.dmDisplayFrequency;
			}
		}
		dm.dmDisplayFrequency = requested_hz;
		dm.dmFields |= DM_DISPLAYFREQUENCY;

		LONG mode_result = ChangeDisplaySettingsA(&dm, CDS_FULLSCREEN);
		//	DR-1: a driver can reject the exact resolution+frequency pair
		//	while accepting the resolution alone (DISP_CHANGE_BADMODE) -
		//	retry once without the frequency field rather than leaving the
		//	whole fullscreen switch rejected over an Hz this mode does not
		//	support at this resolution. Only on BADMODE: any other rejection
		//	(e.g. the resolution itself) would fail the retry identically.
		bool retried_without_frequency = false;
		if (DISP_CHANGE_BADMODE == mode_result)
		{
			DEVMODEA dm_retry = dm;
			dm_retry.dmFields &= ~DM_DISPLAYFREQUENCY;
			dm_retry.dmDisplayFrequency = 0;
			mode_result = ChangeDisplaySettingsA(&dm_retry, CDS_FULLSCREEN);
			retried_without_frequency = true;
		}
		const BOOL mode_ok = (DISP_CHANGE_SUCCESSFUL == mode_result);
		if (mode_ok)
			g_display_mode_changed = true;

		//	Requested-vs-actual record for both outcomes: on success this is
		//	the confirmation the operator compares against the monitor's real
		//	mode; on rejection the desktop's unchanged mode still answers "what
		//	is it running at now". n/a, not a false 0, when the query itself
		//	fails.
		DEVMODEA actual{};
		actual.dmSize = sizeof(actual);
		const BOOL got_actual = EnumDisplaySettingsA(nullptr, ENUM_CURRENT_SETTINGS, &actual);
		string64 actual_hz;
		if (got_actual && actual.dmDisplayFrequency > 1)
			xr_sprintf(actual_hz, sizeof(actual_hz), "%u Hz", u32(actual.dmDisplayFrequency));
		else
			xr_sprintf(actual_hz, sizeof(actual_hz), "n/a");
		string64 actual_res;
		if (got_actual && actual.dmPelsWidth && actual.dmPelsHeight)
			xr_sprintf(actual_res, sizeof(actual_res), "%ux%u", u32(actual.dmPelsWidth), u32(actual.dmPelsHeight));
		else
			xr_sprintf(actual_res, sizeof(actual_res), "n/a");

		if (mode_ok)
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK: fullscreen requested %ux%u@%uHz%s, resulting %s@%s",
			    psCurrentVidMode[0], psCurrentVidMode[1], requested_hz,
			    retried_without_frequency ? " (retried without a fixed rate)" : "", actual_res, actual_hz);
		else
			VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "VK: fullscreen display mode %ux%u@%uHz rejected (%ld)%s, staying at desktop resolution %s@%s",
			    psCurrentVidMode[0], psCurrentVidMode[1], requested_hz, mode_result,
			    retried_without_frequency ? " even after retrying without a fixed rate" : "", actual_res, actual_hz);
	}
	else
		r5_restore_display_mode();

	u32 dwWindowStyle = 0;
	if (g_screenmode == 1) // borderless
		dwWindowStyle = WS_POPUP;
	else if (g_screenmode == 0) // windowed
	{
		dwWindowStyle = WS_BORDER | WS_OVERLAPPEDWINDOW;
		if (!Core.ParamsData.test(ECoreParams::no_dialog_header))
			dwWindowStyle |= WS_DLGFRAME | WS_SYSMENU | WS_MINIMIZEBOX;
	}
	else // fullscreen
		dwWindowStyle = WS_POPUP | WS_VISIBLE;

	SetWindowLongPtr(hWnd, GWL_STYLE, dwWindowStyle);

	u32 monW, monH;
	GetMonitorResolution(monW, monH);
	int monX, monY;
	GetMonitorPosition(monX, monY);

	if (psCurrentVidMode[0] == 0 || psCurrentVidMode[1] == 0)
		GetMonitorResolution(psCurrentVidMode[0], psCurrentVidMode[1]);

	LONG res_w = (g_screenmode == 0) ? psCurrentVidMode[0] : monW;
	LONG res_h = (g_screenmode == 0) ? psCurrentVidMode[1] : monH;

	RECT rc;
	SetRect(&rc, (monW - res_w) / 2, (monH - res_h) / 2,
	        (monW + res_w) / 2, (monH + res_h) / 2);

	//	Windowed only: grow the rect so the CLIENT area equals the requested
	//	mode. R4/DX10 skips this and gets away with it because DXGI stretches
	//	its exact-size backbuffer into the smaller client; the VK swapchain is
	//	pinned to the client (caps.currentExtent), so without the adjust a
	//	requested 800x600 renders at 784x561 - borders and title bar eaten out
	//	of the image. The outer window ends up slightly larger than DX11's; the
	//	rendered pixels are the mode exactly.
	if (g_screenmode == 0)
		AdjustWindowRectEx(&rc, dwWindowStyle, FALSE, 0);

	SetWindowPos(hWnd, HWND_NOTOPMOST,
	             monX + rc.left, monY + rc.top,
	             rc.right - rc.left, rc.bottom - rc.top,
	             SWP_SHOWWINDOW | SWP_NOCOPYBITS | SWP_DRAWFRAME);

	ShowWindow(hWnd, SW_SHOW);
	SetForegroundWindow(hWnd);
	ShowCursor(FALSE);

	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK: window positioned, rect=(%d,%d %dx%d) mode=%d",
	    monX + rc.left, monY + rc.top,
	    rc.right - rc.left, rc.bottom - rc.top,
	    g_screenmode);
}

//	BORDERLESS RENDER-SCALE. The swapchain extent is pinned to the window client
//	area (VK_HW::CreateSwapchain takes caps.currentExtent, and Win32 reports
//	min == max == current), and a borderless window is always monitor-sized - so
//	a sub-native vid_mode CANNOT shrink the swapchain the way DXGI shrinks R4's
//	backbuffer. Parity comes from the other end instead: the ENGINE stays at the
//	vid_mode, and the stretch falls out of paths that already exist.
//	  - every render target sizes off Device.dwWidth (CRenderTarget::Create),
//	  - the UI lays out off Device.dwWidth (ui_core::OnDeviceReset) and maps its
//	    pixel-space TL vertices to NDC through screen_res, which is also
//	    Device.dwWidth (the cl_screen_res binder in
//	    Blender_Recorder_StandartBinding.cpp feeding stub_notransform_t.vs),
//	  - the viewport comes from the ATTACHMENT, not from Device
//	    (vkDraw.cpp's CBackend::Render), so the swapchain scope is
//	    monitor-sized.
//	A vid_mode-space image therefore covers the whole monitor: exactly DXGI's
//	stretch, for the scene (phase_combine_final's fullscreen triangle samples a
//	vid_mode rt_scene) and for the UI drawn on top of it alike. The one place
//	that must know the difference is the scissor, which is authored in Device
//	pixels - see the note in vkDraw.cpp's CBackend::Render.
//
//	Only STRICTLY SMALLER qualifies: equal is the native case, and larger would
//	be render-then-downscale, which DXGI does not do either.
static bool r5_render_scale(u32 w, u32 h)
{
	const VkExtent2D& ext = HWVK.swapchain_extent;
	return 1 == g_screenmode && w && h && ext.width && ext.height &&
		w <= ext.width && h <= ext.height && (w < ext.width || h < ext.height);
}

//////////////////////////////////////////////////////////////////////////
//	Screenshots.
//
//	R4's mechanism: every mode takes ONE surface - HW.pBaseRT's resource, the
//	swapchain's buffer 0 - synchronously, at whatever moment the caller
//	invokes Screenshot()/TakeScreenshot()/ScreenshotAsyncEnd(): input dispatch
//	(F12), CMainMenu::OnFrame (gamesave thumbnail), a console command, or the
//	MP screenshot manager. D3D allows that because a backbuffer surface can be
//	locked/copied from anywhere. A Vulkan swapchain image cannot: it may only
//	be transferred from inside a command buffer, and none of those call sites
//	is inside one.
//
//	R5 keeps a device-local mirror of the latest submitted pre-grade frame
//	(s_mirror_pregrade below), refreshed by
//	r5_screenshot_mirror_update_pregrade() in CRenderDeviceRenderR5::End() -
//	but only on frames something wants it (r5_screenshot_mirror_wanted():
//	an armed async latch, a queued screenshot, or the main menu's save-game
//	thumbnail settle window), so steady-state gameplay records no copy at
//	all. Every public entry point below
//	(ScreenshotImpl, TakeScreenshot, ScreenshotAsyncEnd) reads that mirror
//	SYNCHRONOUSLY, at call time, through a standalone one-shot command buffer
//	(HWVK.upload_pool + the upload timeline semaphore, the same command-buffer
//	API the load-time uploads use) - no parking, no frame-count bookkeeping, no dependence
//	on which point in the frame the caller runs at.
//
//	Reading the mirror rather than parking a capture to the current frame's
//	End() is what keeps a screenshot on the frame the player is looking at.
//	CMainMenu::OnFrame requests a gamesave thumbnail, re-adds g_pGameLevel to
//	seqRender for exactly one settle frame, then on the NEXT OnFrame both
//	calls Screenshot() AND removes the level again - all inside the same call,
//	before this frame's own render runs. A capture parked to that frame's
//	End() would therefore catch the level-less menu; R4 has no such hazard
//	because its synchronous pBaseRT read happens before the removal has had a
//	frame to take effect. The mirror always holds the LAST PRESENTED frame -
//	the one still on screen the instant Screenshot() runs - independent of
//	whatever the caller does to the scene graph in the same breath. While a
//	screenshot wants the mirror, the GPU cost is one device-local
//	vkCmdCopyImage per frame, with no host readback and no map; host-visible
//	staging is allocated only when an actual screenshot is requested.
//
//	A synchronous entry point called while the mirror is NOT current (no
//	frame was being mirrored - the F12 case, where nothing can know a frame
//	ahead) queues the request instead: the next End() records the copy,
//	and once that frame is submitted the queued request runs against it
//	(r5_screenshot_service_pending). The captured frame is the one being
//	presented when the key was handled or the next one, never an older one.
//	The save-game thumbnail does not take that path: its settle window is
//	visible to the renderer through the main menu's flag, so the mirror is
//	already current when CMainMenu::OnFrame finally calls Screenshot().
//
//	THE WRITERS. D3DX11SaveTextureToMemory has no Vulkan counterpart, and
//	there is no renderer-independent image writer in the engine either.
//	JPEG goes through CxImage (xrEngine already links it for xrGame's MP
//	screenshots); PNG has no encoder anywhere in this tree - CxImage ships
//	with CXIMAGE_SUPPORT_PNG 0 in ximacfg.h (no libpng/zlib vendored), and
//	R4's own PNG path is D3DX11SaveTextureToMemory's black box, not a
//	portable encoder either. A PNG request must produce a real PNG rather
//	than a differently-named file, so r5_write_png below is a dependency-free
//	encoder: 24-bit RGB, DEFLATE "stored" (uncompressed) blocks per RFC 1951
//	wrapped in a minimal zlib stream per RFC 1950, framed as PNG chunks per
//	RFC 2083 with hand-rolled CRC-32/Adler-32. Every byte is spec-legal; any
//	PNG decoder opens the result. It is larger than a real DEFLATE encoder
//	would produce - screenshots are a rare, latency-insensitive path, so that
//	trade beats vendoring a new compression dependency. TGA (xrRender's own
//	TGAdesc) remains the fallback for the non-jpg/non-png token value.
//////////////////////////////////////////////////////////////////////////

#include "../xrRender/tga.h"
#include "../../xrEngine/xrImage_Resampler.h"
#include "ximage.h"
//	ximadef.h defines min/max as macros, which then swallow every std::min and
//	std::max in the rest of this translation unit. The header is only needed for
//	the encoder call below, so retract them immediately.
#undef min
#undef max

extern u32 ps_r_screenshot_token;

//	R4's GAMESAVE_SIZE (r__screenshot.cpp). The load list scales it itself, so
//	the number only has to match what R4 wrote.
static constexpr u32 R5_GAMESAVE_SIZE = 128;
//	R4's SM_FOR_SEND_WIDTH/HEIGHT (r__screenshot.cpp) - the MP screenshot
//	manager's own RESULT_WIDTH expectation, matched here so a build old
//	enough to still exercise this dead-in-Anomaly path decodes what it gets.
static constexpr u32 R5_MPSEND_WIDTH = 640;
static constexpr u32 R5_MPSEND_HEIGHT = 480;

namespace
{
//	The latest successfully submitted pre-grade frame. See the header
//	comment above for why every screenshot path reads a mirror at all.
//
//	Which instance each reader takes is fixed: the three call sites of
//	r5_screenshot_read_mirror use s_mirror_pregrade, or the async latch
//	frozen out of it. s_mirror_pregrade is refreshed by
//	r5_screenshot_mirror_update_pregrade(), which runs before
//	r5_output_grade_apply() in the same End(), so every reader receives
//	content captured ahead of the grade pass. Nothing captures the
//	swapchain after the grade.
struct R5_ScreenshotMirror
{
	VkImage image = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	VkExtent2D extent{};
	VkFormat format = VK_FORMAT_UNDEFINED;
	bool valid = false; // false until a mirror-writing submit succeeds
	u64 sync_value = 0;         // FrameLoopVK.timeline value the mirror-writing submit signals
	u64 sync_epoch = 0;
	// Committed engine frame id, published only after successful submission.
	// The statistics collector's frame ordinal is a separate counter.
	u32 source_frame = 0;
	bool copy_recorded = false;
	//	Only commit promotes this frame number into the public mirror state.
	u32 pending_source_frame = 0;
};
R5_ScreenshotMirror s_mirror_pregrade;  // pre-grade: the instance every screenshot reader below takes
//	Async latch, matching R4's t_ss_async semantics: DoAsyncScreenshot()
//	copies pBaseRT into a dedicated texture on the VERY NEXT frame after
//	ScreenshotAsyncBegin(), frozen there regardless of how many frames later
//	ScreenshotAsyncEnd() actually reads it back. Reading s_mirror_pregrade
//	directly at End()-call time would instead let the captured content drift
//	arbitrarily far from Begin() whenever the MP caller does not invoke End()
//	promptly. r5_screenshot_mirror_latch_async() (below, called from End()
//	right after the pre-grade update) is what freezes this on the first
//	eligible frame.
R5_ScreenshotMirror s_mirror_async_latch;

//	Set/cleared only for the VERIFY re-entrancy contract R4's own
//	ScreenshotAsyncBegin/End pair enforces; ScreenshotAsyncEnd itself always
//	reads s_mirror_async_latch, not a resource this flag gates. See
//	CRender::ScreenshotAsyncBegin below for why R5 needs no frame-count
//	scheduling of its own beyond the one-shot latch pending flag.
bool s_async_pending = false;
//	Armed by ScreenshotAsyncBegin(), consumed by the first
//	r5_screenshot_mirror_latch_async() that runs afterward (End(), every
//	frame) - see s_mirror_async_latch's own comment above.
bool s_async_latch_pending = false;

//	TRUE when s_mirror_pregrade holds the most recently SUBMITTED frame: set
//	by r5_screenshot_mirror_commit() when that frame's End() recorded the
//	pre-grade copy, cleared when a frame was submitted without one. A frame
//	that never reached the GPU (minimized) leaves it untouched, because the
//	last presented frame is still the one on screen.
bool s_mirror_current = false;

//	A synchronous screenshot request that arrived while the mirror was not
//	current; replayed by r5_screenshot_service_pending() once an End() has
//	submitted a frame carrying the copy. Strings are copied: the caller's
//	buffers are gone by then.
struct R5_PendingShot
{
	bool take = false;              // TakeScreenshot(path, dimensions, encoding) rather than Screenshot(mode, name)
	bool has_name = false;
	IRender_interface::ScreenshotMode mode = IRender_interface::SM_NORMAL;
	string_path name{};
	Fvector2 dimensions{};
	IRender_interface::DxEncoding encoding = IRender_interface::eDXE_A8R8G8B8;
	u32 frames_waited = 0;
};
xr_vector<R5_PendingShot> s_pending_shots;

//	A mirror image replaced mid-frame (resize) may still be read by an
//	already-submitted copy, so it waits on the frame timeline instead of being
//	destroyed under it - same retire idiom as VK_RenderTargets::Destroy().
struct R5_RetiredMirror
{
	VkImage image = VK_NULL_HANDLE;
	VmaAllocation alloc = VK_NULL_HANDLE;
	u64 timeline_value = 0;
	u64 epoch = 0;
};
xr_vector<R5_RetiredMirror> s_retired_mirrors;

#pragma pack(push, 1)
//	Only the fields a writer sets; the loader's copy of this lives in
//	vkTexture.cpp and is file-local there.
struct R5_DDS_Header
{
	u32 magic, size, flags, height, width, pitch, depth, mips;
	u32 reserved1[11];
	u32 pf_size, pf_flags, pf_fourCC, pf_bits, pf_r, pf_g, pf_b, pf_a;
	u32 caps, caps2, caps3, caps4, reserved2;
};
#pragma pack(pop)

//	Shared by the gamesave thumbnail, the MP DDS and TakeScreenshot: an
//	uncompressed 32-bit A8R8G8B8 DDS header, R4's own GAMESAVE_SIZE layout
//	generalised to an arbitrary width/height.
void r5_dds_header_a8r8g8b8(R5_DDS_Header& hdr, u32 w, u32 h)
{
	hdr = {};
	hdr.magic = 0x20534444;             // 'DDS '
	hdr.size = 124;
	hdr.flags = 0x1 | 0x2 | 0x4 | 0x8 | 0x1000;  // CAPS|HEIGHT|WIDTH|PITCH|PIXELFORMAT
	hdr.height = h;
	hdr.width = w;
	hdr.pitch = w * 4;
	hdr.pf_size = 32;
	hdr.pf_flags = 0x40 | 0x1;          // DDPF_RGB | DDPF_ALPHAPIXELS
	hdr.pf_bits = 32;
	hdr.pf_r = 0x00FF0000;              // A8R8G8B8: BGRA in memory
	hdr.pf_g = 0x0000FF00;
	hdr.pf_b = 0x000000FF;
	hdr.pf_a = 0xFF000000;
	hdr.caps = 0x1000;                  // DDSCAPS_TEXTURE
}

//	Legacy-fourCC block-compressed DDS header (BC1/BC5) - vkTexture.cpp's
//	own DDS loader (r5_dxgi_to_vk/the ddspf.fourCC switch) already maps
//	'DXT1' -> VK_FORMAT_BC1_RGBA_UNORM_BLOCK and 'ATI2' -> BC5_UNORM_BLOCK,
//	so a file this writes round-trips through this engine's own reader.
void r5_dds_header_compressed(R5_DDS_Header& hdr, u32 w, u32 h, u32 fourCC, u32 block_bytes)
{
	hdr = {};
	hdr.magic = 0x20534444;             // 'DDS '
	hdr.size = 124;
	hdr.flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000;  // CAPS|HEIGHT|WIDTH|PIXELFORMAT|LINEARSIZE
	hdr.height = h;
	hdr.width = w;
	const u32 blocks_w = (w + 3) / 4, blocks_h = (h + 3) / 4;
	hdr.pitch = blocks_w * blocks_h * block_bytes;  // "pitch" field doubles as linear size here
	hdr.pf_size = 32;
	hdr.pf_flags = 0x4;                 // DDPF_FOURCC
	hdr.pf_fourCC = fourCC;
	hdr.caps = 0x1000;                  // DDSCAPS_TEXTURE
}

constexpr u32 r5_fourcc(char a, char b, char c, char d)
{
	return u32(u8(a)) | (u32(u8(b)) << 8) | (u32(u8(c)) << 16) | (u32(u8(d)) << 24);
}

IC u16 r5_bc1_pack565(u8 r, u8 g, u8 b)
{
	return u16(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

IC void r5_bc1_unpack565(u16 c, u8& r, u8& g, u8& b)
{
	r = u8(((c >> 11) & 0x1F) * 255 / 31);
	g = u8(((c >> 5) & 0x3F) * 255 / 63);
	b = u8((c & 0x1F) * 255 / 31);
}

//	Minimal "range fit" BC1 (DXT1) block encoder: per-channel min/max as the
//	two endpoints, nearest-of-4 index per texel. Not the highest-quality BC1
//	possible (no cluster fit / PCA axis search), but a real, spec-legal block
//	compressor, which is the floor the MP wire path demands: R4 hard-codes
//	BC1 there with no fallback. Every BC1 codebase since S3TC ships some
//	variant of this as its fast path, and screenshot encoding is a rare,
//	latency-insensitive call, so quality-per-cycle is not a concern here.
//	`bgra`/`stride`: pointer to the block's top-left texel and the source
//	row pitch in bytes (4-byte BGRA texels).
void r5_bc1_encode_block(const u8* bgra, u32 stride, u8 out[8])
{
	u8 minR = 255, minG = 255, minB = 255, maxR = 0, maxG = 0, maxB = 0;
	for (u32 y = 0; y < 4; ++y)
	{
		const u8* row = bgra + size_t(y) * stride;
		for (u32 x = 0; x < 4; ++x)
		{
			const u8 b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
			minR = std::min(minR, r); maxR = std::max(maxR, r);
			minG = std::min(minG, g); maxG = std::max(maxG, g);
			minB = std::min(minB, b); maxB = std::max(maxB, b);
		}
	}

	u16 c0 = r5_bc1_pack565(maxR, maxG, maxB);
	u16 c1 = r5_bc1_pack565(minR, minG, minB);
	//	Opaque 4-colour mode needs c0 > c1 strictly (the decoder reads
	//	c0<=c1 as the 3-colour+transparent-black mode instead); a flat
	//	block packs c0==c1 - nudge c1 down by one 565 step so it stays
	//	opaque. c0>=c1 always holds otherwise: max/min are independent
	//	per-channel, so every 565 field of c0 is >= the matching field of
	//	c1, and that field-wise ordering carries through the packed value.
	if (c0 <= c1)
	{
		if (c1 > 0) --c1; else ++c0;
	}

	u8 pr[4], pg[4], pb[4];
	r5_bc1_unpack565(c0, pr[0], pg[0], pb[0]);
	r5_bc1_unpack565(c1, pr[1], pg[1], pb[1]);
	pr[2] = u8((2 * u32(pr[0]) + u32(pr[1])) / 3);
	pg[2] = u8((2 * u32(pg[0]) + u32(pg[1])) / 3);
	pb[2] = u8((2 * u32(pb[0]) + u32(pb[1])) / 3);
	pr[3] = u8((u32(pr[0]) + 2 * u32(pr[1])) / 3);
	pg[3] = u8((u32(pg[0]) + 2 * u32(pg[1])) / 3);
	pb[3] = u8((u32(pb[0]) + 2 * u32(pb[1])) / 3);

	u32 indices = 0;
	for (u32 y = 0; y < 4; ++y)
	{
		const u8* row = bgra + size_t(y) * stride;
		for (u32 x = 0; x < 4; ++x)
		{
			const int b = row[x * 4 + 0], g = row[x * 4 + 1], r = row[x * 4 + 2];
			u32 best = 0, bestDist = 0xFFFFFFFFu;
			for (u32 i = 0; i < 4; ++i)
			{
				const int dr = r - pr[i], dg = g - pg[i], db = b - pb[i];
				const u32 dist = u32(dr * dr + dg * dg + db * db);
				if (dist < bestDist) { bestDist = dist; best = i; }
			}
			indices |= best << (2 * (y * 4 + x));
		}
	}

	out[0] = u8(c0 & 0xFF); out[1] = u8(c0 >> 8);
	out[2] = u8(c1 & 0xFF); out[3] = u8(c1 >> 8);
	out[4] = u8(indices & 0xFF); out[5] = u8((indices >> 8) & 0xFF);
	out[6] = u8((indices >> 16) & 0xFF); out[7] = u8((indices >> 24) & 0xFF);
}

//	BC4 (single 8-bit channel, 8-value gradient mode) block encoder -
//	BC5's own building block. `comp_offset`: which byte of each 4-byte BGRA
//	texel to read (0=B, 1=G, 2=R).
void r5_bc4_encode_block(const u8* bgra, u32 stride, u32 comp_offset, u8 out[8])
{
	u8 lo = 255, hi = 0;
	for (u32 y = 0; y < 4; ++y)
	{
		const u8* row = bgra + size_t(y) * stride;
		for (u32 x = 0; x < 4; ++x)
		{
			const u8 v = row[x * 4 + comp_offset];
			lo = std::min(lo, v);
			hi = std::max(hi, v);
		}
	}
	//	8-value mode only (hi>lo); a perfectly flat block (hi==lo) nudges hi
	//	up by one so the mode stays 8-value instead of flipping to BC4's
	//	other (6-value + 0/255) interpolation mode.
	if (hi == lo)
	{
		if (hi < 255) ++hi; else --lo;
	}

	u8 pal[8];
	pal[0] = hi;
	pal[1] = lo;
	for (u32 i = 0; i < 6; ++i)
		pal[2 + i] = u8(((6 - i) * u32(hi) + (1 + i) * u32(lo)) / 7);

	u64 indices = 0;
	for (u32 y = 0; y < 4; ++y)
	{
		const u8* row = bgra + size_t(y) * stride;
		for (u32 x = 0; x < 4; ++x)
		{
			const u8 v = row[x * 4 + comp_offset];
			u32 best = 0, bestDist = 0xFFFFFFFFu;
			for (u32 i = 0; i < 8; ++i)
			{
				const int d = int(v) - int(pal[i]);
				const u32 dist = u32(d * d);
				if (dist < bestDist) { bestDist = dist; best = i; }
			}
			indices |= u64(best) << (3 * (y * 4 + x));
		}
	}

	out[0] = hi;
	out[1] = lo;
	for (u32 i = 0; i < 6; ++i)
		out[2 + i] = u8((indices >> (8 * i)) & 0xFF);
}

//	BC5 (ATI2): two independent BC4 blocks, R channel then G channel - R4's
//	own DXGI_FORMAT_BC5_UNORM destination for `eDXE_DXT5`. The enum's "DXT5"
//	name is a red herring: the DXGI format is BC5, a 2-channel format, so B
//	and A are genuinely dropped - that is R4's real conversion output for
//	this token, not a shortcut taken here.
void r5_bc5_encode_block(const u8* bgra, u32 stride, u8 out[16])
{
	r5_bc4_encode_block(bgra, stride, 2, out);      // R
	r5_bc4_encode_block(bgra, stride, 1, out + 8);  // G
}

//	Encodes a whole BGRA8 image to BC1 or BC5, block-aligned as every BC
//	format requires - a source row/column past the image edge repeats the
//	last valid row/column (the same "clamp" edge behaviour any hardware BC
//	encoder uses for a non-multiple-of-4 source).
void r5_bc_encode_image(xr_vector<u8>& out, const u32* bgra, u32 w, u32 h, bool bc5)
{
	const u32 blocks_w = (w + 3) / 4, blocks_h = (h + 3) / 4;
	const u32 block_bytes = bc5 ? 16u : 8u;
	out.resize(size_t(blocks_w) * blocks_h * block_bytes);

	u32 tile[16]; // one clamped 4x4 BGRA tile, tightly packed (stride 16 bytes)
	u8* out_ptr = out.data();
	for (u32 by = 0; by < blocks_h; ++by)
	{
		for (u32 bx = 0; bx < blocks_w; ++bx)
		{
			for (u32 y = 0; y < 4; ++y)
			{
				const u32 sy = std::min(by * 4 + y, h - 1);
				for (u32 x = 0; x < 4; ++x)
				{
					const u32 sx = std::min(bx * 4 + x, w - 1);
					tile[y * 4 + x] = bgra[size_t(sy) * w + sx];
				}
			}
			if (bc5)
				r5_bc5_encode_block((const u8*)tile, 16, out_ptr);
			else
				r5_bc1_encode_block((const u8*)tile, 16, out_ptr);
			out_ptr += block_bytes;
		}
	}
}

//	`retire`: the image may still be referenced by submitted GPU work (a
//	resize while the previous frame's copy is in flight), so it is parked on
//	the frame timeline instead of destroyed. Teardown passes FALSE - the
//	caller owns the device-idle guarantee there, as before.
void r5_screenshot_mirror_free_one(R5_ScreenshotMirror& m, bool retire = false)
{
	if (m.image)
	{
		if (retire)
		{
			//	timeline_next + 1: the value the CURRENTLY-open frame's own submit
			//	signals (timeline_next alone still names the previous frame).
			R5_RetiredMirror r;
			r.image = m.image;
			r.alloc = m.alloc;
			r.timeline_value = FrameLoopVK.timeline_next + 1;
			r.epoch = FrameLoopVK.timeline_epoch;
			s_retired_mirrors.push_back(r);
		}
		else
			vmaDestroyImage(HWVK.vma_allocator, m.image, m.alloc);
	}
	m.image = VK_NULL_HANDLE;
	m.alloc = VK_NULL_HANDLE;
	m.extent = {};
	m.format = VK_FORMAT_UNDEFINED;
	m.valid = false;
	m.source_frame = 0;
	m.sync_value = 0;
	m.sync_epoch = 0;
	m.copy_recorded = false;
	m.pending_source_frame = 0;
}

//	Frees retired mirror images whose retiring frame the timeline has passed.
//	`force`: the caller has already idled the device (teardown, reset drain).
//	An entry from an older timeline epoch is safe too: the timeline is only
//	replaced inside the reset bracket, after its vkDeviceWaitIdle.
void r5_screenshot_mirror_collect_retired(bool force)
{
	if (s_retired_mirrors.empty())
		return;
	u64 completed = 0;
	if (!force && FrameLoopVK.timeline)
		vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &completed);
	for (size_t i = 0; i < s_retired_mirrors.size();)
	{
		const R5_RetiredMirror& r = s_retired_mirrors[i];
		if (force || r.epoch != FrameLoopVK.timeline_epoch || r.timeline_value <= completed)
		{
			vmaDestroyImage(HWVK.vma_allocator, r.image, r.alloc);
			s_retired_mirrors[i] = s_retired_mirrors.back();
			s_retired_mirrors.pop_back();
		}
		else
			++i;
	}
}

//	Destroys both mirror images now. Callers have idled the device: the clean
//	swapchain-reset bracket, or teardown. The pending screenshot requests stay
//	queued; the next frame re-mirrors and serves them.
void r5_screenshot_mirror_release()
{
	r5_screenshot_mirror_free_one(s_mirror_pregrade);
	r5_screenshot_mirror_free_one(s_mirror_async_latch);
	r5_screenshot_mirror_collect_retired(true);
	s_mirror_current = false;
}

//	Device teardown: releases the mirrors and drops the screenshot requests
//	that can no longer be served.
void r5_screenshot_mirror_free()
{
	r5_screenshot_mirror_release();
	s_pending_shots.clear();
}

//	Lazily (re)creates one mirror at the current swapchain extent/format.
//	Recreate-on-mismatch naturally absorbs a vid_restart/resize: the next
//	End() sees the extent changed and rebuilds.
bool r5_screenshot_mirror_ensure_one(R5_ScreenshotMirror& m, VkExtent2D ext, VkFormat fmt)
{
	if (!ext.width || !ext.height)
		return false;
	if (m.image && m.extent.width == ext.width && m.extent.height == ext.height && m.format == fmt)
		return true;

	r5_screenshot_mirror_free_one(m, true);

	VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
	ici.imageType = VK_IMAGE_TYPE_2D;
	ici.format = fmt;
	ici.extent = {ext.width, ext.height, 1};
	ici.mipLevels = 1;
	ici.arrayLayers = 1;
	ici.samples = VK_SAMPLE_COUNT_1_BIT;
	ici.tiling = VK_IMAGE_TILING_OPTIMAL;
	ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
	ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	//	Screen-sized and long-lived, the same call vkRenderTarget.cpp makes
	//	for every render target.
	aci.flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
	//	Same VK_EXT_memory_priority tier as the main render targets; the
	//	default 0.0 would make this the first allocation the driver demotes.
	aci.priority = 1.0f;

	if (VK_SUCCESS != vmaCreateImage(HWVK.vma_allocator, &ici, &aci, &m.image, &m.alloc, nullptr))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: %ux%u mirror image refused", ext.width, ext.height);
		return false;
	}
	m.extent = ext;
	m.format = fmt;
	return true;
}

//	Copies `src` (the swapchain image, at whatever point in the command
//	stream the caller records this) into mirror `m`. Same scope/barrier shape
//	as CRender::RenderToTarget: close the scope (RenderScopeVK.End() is
//	idempotent - both EndFrame() and r5_output_grade_apply() close it again
//	regardless), move the swapchain image to TRANSFER_SRC, copy, then put it
//	back in COLOR_ATTACHMENT_OPTIMAL - the layout every subsequent stage in
//	End() (grade, then the present barrier) expects to find.
void r5_screenshot_mirror_update_one(R5_ScreenshotMirror& m, VkImage src)
{
	if (!r5_screenshot_mirror_ensure_one(m, HWVK.swapchain_extent, HWVK.swapchain_format))
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd || VK_NULL_HANDLE == src)
		return;

	//	The frame's clear is deferred until the first scope open on the frame
	//	view: if nothing has drawn yet, open it now (taking the clear) so the
	//	image holds defined contents before it is copied. No-op otherwise.
	FrameLoopVK.OpenPendingFrameScope();
	RenderScopeVK.End(cmd);

	VkImageMemoryBarrier2 b[2] = {};
	b[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
	b[0].srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	b[0].srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
	b[0].dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[0].dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	b[0].oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
	b[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b[0].image = src;
	b[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

	b[1] = b[0];
	b[1].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[1].srcAccessMask = 0;
	b[1].dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	b[1].oldLayout = m.valid ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
	//	First write lands on a freshly created UNDEFINED image; every later
	//	frame finds it in TRANSFER_SRC_OPTIMAL, left there by this same
	//	function's tail below.
	b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b[1].image = m.image;

	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 2;
	di.pImageMemoryBarriers = b;
	vkCmdPipelineBarrier2(cmd, &di);

	VkImageCopy region{};
	region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.extent = {HWVK.swapchain_extent.width, HWVK.swapchain_extent.height, 1};
	vkCmdCopyImage(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	               m.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

	b[0].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[0].srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	b[0].dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
	b[0].dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
	b[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	b[0].newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

	b[1].srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[1].srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	b[1].dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b[1].dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	b[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	vkCmdPipelineBarrier2(cmd, &di);
	m.pending_source_frame = Device.dwFrame;
	m.copy_recorded = true;

	//	The copy above is only recorded here; commit publishes its frame
	//	metadata after EndFrame() confirms the submission.
}

//	TRUE when this frame's pre-grade copy has a reader: an armed async latch
//	(it copies out of the mirror in the same End()), a queued synchronous
//	request awaiting a mirror, or the main menu's save-game thumbnail settle
//	window. The last one is the flag CMainMenu::Screenshot() sets before it
//	re-adds the level for a settle frame and CMainMenu::OnFrame clears in the
//	same call that finally invokes Screenshot(); the renderer sees it as
//	"menu active but not skipping scene rendering" through IMainMenu, so the
//	frames that settle the thumbnail are mirrored and the mirror is current
//	when the synchronous call arrives.
bool r5_screenshot_mirror_wanted()
{
	if (s_async_latch_pending || !s_pending_shots.empty())
		return true;
	IMainMenu* menu = g_pGamePersistent ? g_pGamePersistent->m_pMainMenu : nullptr;
	return menu && menu->IsActive() && !menu->CanSkipSceneRendering();
}

//	TRUE when a synchronous reader can take s_mirror_pregrade right now and
//	get the frame that is on screen.
bool r5_screenshot_mirror_is_current()
{
	return s_mirror_current && s_mirror_pregrade.valid &&
		s_mirror_pregrade.sync_epoch == FrameLoopVK.timeline_epoch;
}

//	Pre-grade capture: called from End() BEFORE r5_output_grade_apply(), so
//	the copy this records is of THIS frame's active target as of that point -
//	see the mirror struct's own header comment for which instance each
//	screenshot path reads. ActiveColorImage() rather than a raw
//	HWVK.swapchain_images[image_index] read: on a presentation-suppressed
//	frame image_index was never advanced (BeginFrame skipped acquire
//	entirely), so that raw index would still name whatever swapchain image
//	the LAST presenting frame acquired - stale content, not this frame's -
//	while ActiveColorImage() resolves through the offscreen registry instead
//	and captures what this frame actually drew.
void r5_screenshot_mirror_update_pregrade()
{
	if (!FrameLoopVK.m_frame_valid)
		return;   // no frame this tick (minimized); mirror stays at its last valid content
	// Presentation suppressed (SVP / camera-latched): this frame's target is the
	// scope view, which must never become the screenshot source.
	if (FrameLoopVK.m_offscreen_active)
		return;
	if (!r5_screenshot_mirror_wanted())
		return;   // nobody will read this frame; skip the full-screen copy
	r5_screenshot_mirror_update_one(s_mirror_pregrade, FrameLoopVK.ActiveColorImage());
}

//	Freezes s_mirror_pregrade's CURRENT content into s_mirror_async_latch
//	the instant ScreenshotAsyncBegin() armed s_async_latch_pending -
//	R4's own t_ss_async semantics (see s_mirror_async_latch's own comment).
//	Must run AFTER r5_screenshot_mirror_update_pregrade() above in the same
//	End(): both source (s_mirror_pregrade) and destination sides record
//	their own TRANSFER_SRC_OPTIMAL <-> TRANSFER_DST_OPTIMAL dance, so the
//	pregrade mirror has to already be sitting in TRANSFER_SRC_OPTIMAL
//	(update_one's own tail layout) before this copies out of it.
void r5_screenshot_mirror_latch_async()
{
	if (!FrameLoopVK.m_frame_valid)
		return;   // no frame this tick (minimized, or BeginFrame failed) - frames[i].cmd is not in the recording state
	if (FrameLoopVK.m_offscreen_active)
		return;   // suppressed frame: the pregrade mirror was not refreshed, nothing to latch
	if (!s_async_latch_pending || !s_mirror_pregrade.copy_recorded)
		return;
	if (!r5_screenshot_mirror_ensure_one(s_mirror_async_latch, s_mirror_pregrade.extent, s_mirror_pregrade.format))
		return;

	VkCommandBuffer cmd = FrameLoopVK.current().cmd;
	if (VK_NULL_HANDLE == cmd)
		return;

	VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
	b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.srcAccessMask = 0;
	b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	//	First write lands on a freshly created UNDEFINED image; every later
	//	latch finds it in TRANSFER_SRC_OPTIMAL, left there by this same
	//	function's tail below - same convention as r5_screenshot_mirror_
	//	update_one's own b[1].
	b.oldLayout = s_mirror_async_latch.valid ? VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED;
	b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	b.image = s_mirror_async_latch.image;
	b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = 1;
	di.pImageMemoryBarriers = &b;
	vkCmdPipelineBarrier2(cmd, &di);

	VkImageCopy region{};
	region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
	region.extent = {s_mirror_pregrade.extent.width, s_mirror_pregrade.extent.height, 1};
	vkCmdCopyImage(cmd, s_mirror_pregrade.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
	               s_mirror_async_latch.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

	b.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
	b.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
	b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
	b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
	b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
	vkCmdPipelineBarrier2(cmd, &di);

	//	The stamp travels with the BYTES, so it is copied from the source
	//	mirror and never re-read from Device.dwFrame here: the pre-grade
	//	update that runs ahead of this one in the same End() can bail out
	//	(extent refusal, no recording command buffer) and leave its previous
	//	frame's content in place, and what this latch then freezes is that
	//	older frame. Stamping the current frame would name an image the latch
	//	does not hold.
	s_mirror_async_latch.pending_source_frame = s_mirror_pregrade.pending_source_frame;
	s_mirror_async_latch.copy_recorded = true;
}

//	Called from End(), AFTER FrameLoopVK.EndFrame() has actually submitted
//	the command buffer into which the pre-grade update and the async latch
//	recorded their copies. FrameLoopVK.timeline_next only reflects that
//	submit's signal value once EndFrame() has run, so this cannot be folded
//	into either of those functions.
//	Without this, sync_value stays 0 forever and r5_screenshot_read_mirror's
//	wait below is satisfied immediately by whatever the timeline already
//	reached - i.e. no wait at all, and a readback can race the mirror-
//	writing copy while it is still in flight.
void r5_screenshot_mirror_commit(BOOL submitted)
{
	const bool async_copy_submitted = submitted && s_mirror_async_latch.copy_recorded;
	if (submitted)
		s_mirror_current = s_mirror_pregrade.copy_recorded;

	if (submitted && s_mirror_pregrade.copy_recorded)
	{
		s_mirror_pregrade.source_frame = s_mirror_pregrade.pending_source_frame;
		s_mirror_pregrade.sync_value = FrameLoopVK.timeline_next;
		s_mirror_pregrade.sync_epoch = FrameLoopVK.timeline_epoch;
		s_mirror_pregrade.valid = true;
	}
	s_mirror_pregrade.copy_recorded = false;
	s_mirror_pregrade.pending_source_frame = 0;

	if (submitted && s_mirror_async_latch.copy_recorded)
	{
		s_mirror_async_latch.source_frame = s_mirror_async_latch.pending_source_frame;
		s_mirror_async_latch.sync_value = FrameLoopVK.timeline_next;
		s_mirror_async_latch.sync_epoch = FrameLoopVK.timeline_epoch;
		s_mirror_async_latch.valid = true;
	}
	s_mirror_async_latch.copy_recorded = false;
	s_mirror_async_latch.pending_source_frame = 0;

	if (async_copy_submitted)
		s_async_latch_pending = false;
}

//	Replays the synchronous requests queued while the mirror was not current.
//	Called from End() right after the commit above: if that frame carried the
//	pre-grade copy the mirror is current and every request runs against it
//	through the ordinary entry points. A request that sees no copy land within
//	a few submitted frames (extent refusal, no command buffer) is dropped
//	rather than keeping the copy armed forever.
void r5_screenshot_service_pending(BOOL submitted)
{
	if (s_pending_shots.empty())
		return;
	if (!r5_screenshot_mirror_is_current())
	{
		if (!submitted)
			return;
		constexpr u32 k_max_frames_waited = 8;
		for (size_t i = 0; i < s_pending_shots.size();)
		{
			if (++s_pending_shots[i].frames_waited > k_max_frames_waited)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: no mirror copy landed within %u frames, request dropped", k_max_frames_waited);
				s_pending_shots.erase(s_pending_shots.begin() + i);
			}
			else
				++i;
		}
		return;
	}
	xr_vector<R5_PendingShot> shots;
	shots.swap(s_pending_shots);
	for (const R5_PendingShot& s : shots)
	{
		if (s.take)
			RImplementation.TakeScreenshot(s.name, s.dimensions, s.encoding);
		else
			RImplementation.Screenshot(s.mode, s.has_name ? s.name : nullptr);
	}
}

//	Synchronous, on-demand readback of the mirror into a normalised BGRA
//	buffer - the one operation every public entry point below shares. Uses
//	the same one-shot command buffer idiom as vkTexture.cpp's load-time
//	uploads (HWVK.upload_pool/upload_timeline batch; queue_guard is taken only
//	inside the batch submit), fully decoupled from the frame loop's own submission:
//	the mirror image is never touched by anything else, so this can run at
//	any point in the frame, matching R4's synchronous call-time semantics.
//
//	`hdr10` reports what `out` holds. FALSE: the normalised B,G,R,A bytes described below.
//	TRUE: the mirror is the HDR10 swapchain (A2B10G10R10_UNORM_PACK32 carrying ST.2084 codes), and
//	`out` is its raw packed u32 pixels, untouched (R bits 0..9, G 10..19, B 20..29, A 30..31) -
//	the input r5_hdr10_encode_png16 / r5_hdr10_to_sdr_bgra take.
bool r5_screenshot_read_mirror(R5_ScreenshotMirror& m, xr_vector<u8>& out, u32& w, u32& h, u32& src_frame,
    bool& hdr10)
{
	hdr10 = false;
	if (!m.valid || VK_NULL_HANDLE == m.image)
		return false;
	if (!FrameLoopVK.m_ready || m.sync_epoch != FrameLoopVK.timeline_epoch)
		return false;
	//	Taken here, beside the `valid` gate, rather than left for the caller
	//	to read off the mirror after the fact: what every caller reports has
	//	to be the frame of the bytes THIS call returns.
	src_frame = m.source_frame;

	//	Wait out the submit that last wrote the mirror. A signalled semaphore
	//	establishes the device-to-host (and device-to-device) visibility this
	//	needs; R4's D3DX screenshot calls are synchronous too.
	if (FrameLoopVK.timeline)
	{
		VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
		wi.semaphoreCount = 1;
		wi.pSemaphores = &FrameLoopVK.timeline;
		wi.pValues = &m.sync_value;
		VkResult wait_res;
		do
		{
			wait_res = vkWaitSemaphores(HWVK.device, &wi, UINT64_MAX);
		} while (VK_TIMEOUT == wait_res);
		if (VK_SUCCESS != wait_res)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				"VK screenshot: mirror wait failed (%d), readback skipped", int(wait_res));
			return false;
		}
	}

	//	Every downstream consumer (BGRA normalize, PNG/JPG/TGA/DDS encode, MP
	//	wire format) assumes 4 bytes/pixel; the mirror inherits the swapchain
	//	format, which r5_select_swapchain_format pins to a known 4-byte pair on
	//	every branch EXCEPT the risky formats[0] last resort: the SDR 8888 pairs,
	//	or A2B10G10R10_UNORM_PACK32 when HDR10 was negotiated (also 4 bytes per
	//	pixel). A wide format from that last resort would overrun a w*h*4 staging
	//	buffer in the copy below. Refuse loudly instead; the pixels would be
	//	wrong-encoded anyway.
	const bool is_hdr10_fmt = VK_FORMAT_A2B10G10R10_UNORM_PACK32 == m.format;
	if (VK_FORMAT_B8G8R8A8_UNORM != m.format && VK_FORMAT_R8G8B8A8_UNORM != m.format &&
	    VK_FORMAT_B8G8R8A8_SRGB != m.format && VK_FORMAT_R8G8B8A8_SRGB != m.format && !is_hdr10_fmt)
	{
		static bool s_warned = false;
		if (!s_warned)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: mirror format %d is neither an 8888 pair nor A2B10G10R10, screenshots disabled",
			    int(m.format));
			s_warned = true;
		}
		return false;
	}

	w = m.extent.width;
	h = m.extent.height;
	const VkDeviceSize bytes = VkDeviceSize(w) * h * 4;

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = bytes;
	bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
	VkBuffer staging = VK_NULL_HANDLE;
	VmaAllocation staging_alloc = VK_NULL_HANDLE;
	VmaAllocationInfo ai{};
	if (VK_SUCCESS != vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &staging, &staging_alloc, &ai))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: %u B readback staging refused", u32(bytes));
		return false;
	}

	//	Allocate, record and submit are one span on the shared upload batch
	//	(the batch guard serializes recording; queue_guard is taken only inside
	//	SubmitUploadCmd's batch submit). The host wait for the readback runs
	//	after the span, on the upload timeline, so a screenshot never stalls
	//	the render thread's own submit/present behind a GPU wait. The command
	//	buffer is sync-submitted (not the async variant); it belongs to the
	//	batch, so FreeUploadCmd is a no-op kept for the API.
	VkCommandBuffer cmd = VK_NULL_HANDLE;
	u64 wait_value = 0;
	BOOL ok = FALSE;
	if (HWVK.AllocateUploadCmd(cmd))
	{
		VkBufferImageCopy region{};
		region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
		region.imageExtent = {w, h, 1};
		//	m.image sits in TRANSFER_SRC_OPTIMAL between frames (see
		//	r5_screenshot_mirror_update_one) - no barrier needed to read it.
		vkCmdCopyImageToBuffer(cmd, m.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, staging, 1, &region);

		ok = HWVK.SubmitUploadCmd(cmd, wait_value);
		if (!ok)
		{
			//	Never reached the GPU (end/submit refused): free it now.
			HWVK.FreeUploadCmd(cmd);
			cmd = VK_NULL_HANDLE;
		}
	}

	//	No lock held. FALSE leaves the copy's completion unproven (device
	//	lost); the staging buffer and command buffer are still released below,
	//	as the upload API's contract allows.
	if (ok)
		ok = HWVK.WaitUploadCmd(wait_value);
	if (VK_NULL_HANDLE != cmd)
		HWVK.FreeUploadCmd(cmd);

	if (!ok)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: readback submit failed");
		vmaDestroyBuffer(HWVK.vma_allocator, staging, staging_alloc);
		return false;
	}

	vmaInvalidateAllocation(HWVK.vma_allocator, staging_alloc, 0, VK_WHOLE_SIZE);
	out.resize(size_t(bytes));
	memcpy(out.data(), ai.pMappedData, size_t(bytes));
	vmaDestroyBuffer(HWVK.vma_allocator, staging, staging_alloc);

	//	HDR10: hand the packed 10-bit pixels over as read. No byte swap applies -
	//	the A2B10G10R10 layout is what the HDR10 encoders consume.
	if (is_hdr10_fmt)
	{
		hdr10 = true;
		return true;
	}

	//	Everything downstream wants Windows byte order (B,G,R,A): TGA 24-bit
	//	reads p[0..2] as BGR, CxImage's/PNG's 24bpp storage want the same
	//	triple order (PNG's own writer below un-swaps to R,G,B), and the DDS
	//	writers use A8R8G8B8 masks. VK_FORMAT_B8G8R8A8_UNORM and
	//	VK_FORMAT_B8G8R8A8_SRGB are BOTH already byte-order B,G,R,A - SRGB
	//	only changes the colour-space interpretation, not the channel
	//	order - so neither needs a swap; only the two R8G8B8A8_* formats
	//	(RGBA byte order) do. This is R4's own "swap r and b" step, which
	//	its DXGI_FORMAT_R8G8B8A8 backbuffer always needs.
	if (VK_FORMAT_R8G8B8A8_UNORM == m.format || VK_FORMAT_R8G8B8A8_SRGB == m.format)
	{
		u32* px = (u32*)out.data();
		const size_t count = size_t(w) * h;
		for (size_t i = 0; i < count; ++i)
		{
			const u32 p = px[i];
			px[i] = (p & 0xFF00FF00u) | ((p & 0x00FF0000u) >> 16) | ((p & 0x000000FFu) << 16);
		}
	}
	return true;
}

//	JPEG through CxImage, which is the encoder xrGame's screenshot_manager
//	already uses. Only JPG is compiled in on this tree (ximacfg.h has PNG, BMP
//	and TGA at 0).
BOOL r5_write_jpg(IWriter& fs, const u8* bgra, u32 w, u32 h)
{
	//	CxImage's 24bpp storage is a Windows DIB triple - B,G,R - which is
	//	already the byte order of the readback; bFlipImage because a DIB is
	//	bottom-up and the copy is top-down.
	xr_vector<u8> bgr(size_t(w) * h * 3);
	for (size_t i = 0, n = size_t(w) * h; i < n; ++i)
	{
		bgr[i * 3 + 0] = bgra[i * 4 + 0];
		bgr[i * 3 + 1] = bgra[i * 4 + 1];
		bgr[i * 3 + 2] = bgra[i * 4 + 2];
	}

	CxImage img;
	if (!img.CreateFromArray(bgr.data(), w, h, 24, w * 3, true))
		return FALSE;
	img.SetJpegQuality(90);

	BYTE* encoded = nullptr;
	long encoded_size = 0;
	if (!img.Encode(encoded, encoded_size, CXIMAGE_FORMAT_JPG) || !encoded)
		return FALSE;
	fs.w(encoded, u32(encoded_size));
	img.FreeMemory(encoded);
	return TRUE;
}

//	Minimal, dependency-free PNG encoder - see the file header comment above
//	for why this exists instead of a CxImage/libpng path.
u32 r5_png_crc32(const u8* data, size_t len, u32 crc = 0xFFFFFFFFu)
{
	for (size_t i = 0; i < len; ++i)
	{
		crc ^= data[i];
		for (int b = 0; b < 8; ++b)
			crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
	}
	return crc;
}

u32 r5_png_adler32(const u8* data, size_t len)
{
	u32 a = 1, b = 0;
	for (size_t i = 0; i < len; ++i)
	{
		a = (a + data[i]) % 65521u;
		b = (b + a) % 65521u;
	}
	return (b << 16) | a;
}

void r5_png_put_u32be(xr_vector<u8>& out, u32 v)
{
	out.push_back(u8(v >> 24));
	out.push_back(u8(v >> 16));
	out.push_back(u8(v >> 8));
	out.push_back(u8(v));
}

void r5_png_chunk(xr_vector<u8>& out, const char type[4], const u8* data, u32 len)
{
	r5_png_put_u32be(out, len);
	const size_t crc_start = out.size();
	out.insert(out.end(), type, type + 4);
	if (len)
		out.insert(out.end(), data, data + len);
	const u32 crc = r5_png_crc32(out.data() + crc_start, out.size() - crc_start) ^ 0xFFFFFFFFu;
	r5_png_put_u32be(out, crc);
}

//	`bgra`: the mirror readback's normalised order (B,G,R,A per pixel). PNG
//	wants R,G,B; alpha is dropped, matching every other SM_NORMAL encoding
//	(JPG/TGA both write 24-bit RGB, never the backbuffer's leftover blend
//	alpha).
BOOL r5_write_png(IWriter& fs, const u8* bgra, u32 w, u32 h)
{
	xr_vector<u8> out;
	out.reserve(size_t(w) * h * 3 + 4096);
	static const u8 sig[8] = {137, 80, 78, 71, 13, 10, 26, 10};
	out.insert(out.end(), sig, sig + 8);

	u8 ihdr[13];
	ihdr[0] = u8(w >> 24); ihdr[1] = u8(w >> 16); ihdr[2] = u8(w >> 8); ihdr[3] = u8(w);
	ihdr[4] = u8(h >> 24); ihdr[5] = u8(h >> 16); ihdr[6] = u8(h >> 8); ihdr[7] = u8(h);
	ihdr[8] = 8;     // bit depth
	ihdr[9] = 2;     // color type: RGB
	ihdr[10] = 0;    // compression: deflate
	ihdr[11] = 0;    // filter: adaptive (per-scanline byte below is 0/None)
	ihdr[12] = 0;    // interlace: none
	r5_png_chunk(out, "IHDR", ihdr, sizeof(ihdr));

	//	Filtered, uncompressed pixel stream: one leading filter-type byte
	//	(0 = None) per scanline, then w*3 RGB bytes.
	xr_vector<u8> raw(size_t(h) * (1 + size_t(w) * 3));
	u8* dst = raw.data();
	for (u32 y = 0; y < h; ++y)
	{
		*dst++ = 0;   // filter: None
		const u8* row = bgra + size_t(y) * w * 4;
		for (u32 x = 0; x < w; ++x)
		{
			dst[0] = row[x * 4 + 2];   // R
			dst[1] = row[x * 4 + 1];   // G
			dst[2] = row[x * 4 + 0];   // B
			dst += 3;
		}
	}

	//	zlib stream: 2-byte header, one or more stored (uncompressed) DEFLATE
	//	blocks (BTYPE 00, max 65535 B each per RFC1951), Adler-32 trailer.
	xr_vector<u8> zlib_stream;
	zlib_stream.reserve(raw.size() + raw.size() / 65535 * 5 + 16);
	zlib_stream.push_back(0x78);
	zlib_stream.push_back(0x01);   // CMF/FLG: 32K window, no preset dict, fastest
	size_t off = 0;
	do
	{
		const size_t remain = raw.size() - off;
		const u16 block = u16(remain > 65535 ? 65535 : remain);
		const bool final_block = (off + block >= raw.size());
		const u16 nlen = u16(~block);
		zlib_stream.push_back(final_block ? 1 : 0);
		zlib_stream.push_back(u8(block));
		zlib_stream.push_back(u8(block >> 8));
		zlib_stream.push_back(u8(nlen));
		zlib_stream.push_back(u8(nlen >> 8));
		zlib_stream.insert(zlib_stream.end(), raw.data() + off, raw.data() + off + block);
		off += block;
	} while (off < raw.size());
	const u32 adler = r5_png_adler32(raw.data(), raw.size());
	r5_png_put_u32be(zlib_stream, adler);

	//	One IDAT chunk for the whole zlib stream - screenshots never get
	//	remotely close to the 2^31-1 B chunk-length limit, and R4's own D3DX
	//	PNG writer is one opaque call with no chunk splitting either.
	r5_png_chunk(out, "IDAT", zlib_stream.data(), u32(zlib_stream.size()));
	r5_png_chunk(out, "IEND", nullptr, 0);

	fs.w(out.data(), u32(out.size()));
	return TRUE;
}

//	HDR10 F12 screenshot, R4's HDR10SavePNG: the raw PQ codes as a 16-bit RGB PNG tagged with a
//	cICP chunk (BT.2020 / PQ / RGB / full range), written under $screenshots$. R4's name rule is
//	reproduced exactly: always ".png", whatever ps_r_screenshot_token says, because the file is
//	only meaningful as that PNG (a JPG or TGA of PQ codes would be wrong-looking, not just wide).
//	`a2b10g10r10` is the mirror readback with hdr10 TRUE.
BOOL r5_write_hdr10_png(const u32* a2b10g10r10, u32 w, u32 h, u32 src_frame)
{
	xr_vector<u8> png;
	if (!r5_hdr10_encode_png16(a2b10g10r10, w, h, png))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: HDR10 PNG encode failed (%ux%u)", w, h);
		return FALSE;
	}
	string64 t_stemp;
	string_path buf;
	xr_sprintf(buf, sizeof(buf), "ss_%s_%s_(%s).png", Core.UserName, timestamp(t_stemp),
	           g_pGameLevel ? g_pGameLevel->name().c_str() : "mainmenu");
	IWriter* fs = FS.w_open("$screenshots$", buf);
	if (!fs)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: cannot open $screenshots$\\%s", buf);
		return FALSE;
	}
	fs->w(png.data(), u32(png.size()));
	FS.w_close(fs);
	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK screenshot: %s (%ux%u, HDR10 16-bit PQ), source frame %u", buf, w, h, src_frame);
	return TRUE;
}

//	HDR10 -> SDR for every output that is an 8-bit image: in place, packed A2B10G10R10 in, BGRA
//	(0xAARRGGBB, the order the A8R8G8B8 DDS / TGA / MP writers expect) out, at full size. The
//	later resize is the SDR path's own imf_Process. SDR white / peak come from the same shared
//	cvars R4's HDR10ToSDR reads (ps_r4_hdr10_ui_nits, ps_r4_hdr10_whitepoint_nits). R4 averages a
//	4x4 grid of taps while it downsizes; this converts first and lets imf_Process (lanczos3) do the
//	filtering, the same resampler the SDR thumbnail uses.
void r5_hdr10_mirror_to_sdr(xr_vector<u8>& pixels, u32 w, u32 h)
{
	u32* px = (u32*)pixels.data();
	r5_hdr10_to_sdr_bgra(px, w, h, px, ps_r4_hdr10_ui_nits, ps_r4_hdr10_whitepoint_nits);
}
} // namespace

void CRender::ScreenshotImpl(ScreenshotMode mode, LPCSTR name, CMemoryWriter* memory_writer)
{
	if (!r5_screenshot_mirror_is_current())
	{
		//	Not mirroring this frame: queue the request, End() records the copy.
		//	A caller-owned writer cannot outlive this call, so that form cannot
		//	be queued.
		if (memory_writer)
		{
			VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: no current frame for a memory screenshot (mode %d)", int(mode));
			return;
		}
		R5_PendingShot shot;
		shot.mode = mode;
		shot.has_name = name != nullptr;
		if (name)
			xr_strcpy(shot.name, sizeof(shot.name), name);
		s_pending_shots.push_back(shot);
		return;
	}

	xr_vector<u8> bgra;
	u32 w = 0, h = 0, src_frame = 0;
	bool hdr10 = false;
	if (!r5_screenshot_read_mirror(s_mirror_pregrade, bgra, w, h, src_frame, hdr10))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: no frame captured yet (mode %d)", int(mode));
		return;
	}
	if (hdr10)
	{
		//	R4's split (r__screenshot.cpp, HDR10 back buffer): F12 keeps the raw PQ codes as a
		//	16-bit PNG; every other mode wants an 8-bit image and gets the SDR conversion. R4
		//	writes nothing for level-map/cubemap/MP modes under HDR10; here they take the same
		//	SDR conversion, which costs nothing and leaves them working.
		if (IRender_interface::SM_NORMAL == mode)
		{
			r5_write_hdr10_png((const u32*)bgra.data(), w, h, src_frame);
			return;
		}
		r5_hdr10_mirror_to_sdr(bgra, w, h);
	}
	u8* px8 = bgra.data();
	u32* px = (u32*)px8;

	switch (mode)
	{
	case IRender_interface::SM_NORMAL:
		{
			//	R4's name, verbatim. The extension tracks the token the same
			//	way, with a real PNG encoder for token 1 (see the file header
			//	comment).
			const u32 token = ps_r_screenshot_token;
			LPCSTR ext = (0 == token) ? "jpg" : (1 == token) ? "png" : "tga";

			string64 t_stemp;
			string_path buf;
			xr_sprintf(buf, sizeof(buf), "ss_%s_%s_(%s).%s", Core.UserName, timestamp(t_stemp),
			           g_pGameLevel ? g_pGameLevel->name().c_str() : "mainmenu", ext);

			IWriter* fs = FS.w_open("$screenshots$", buf);
			if (!fs)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: cannot open $screenshots$\\%s", buf);
				break;
			}
			BOOL ok = FALSE;
			if (0 == token)
			{
				ok = r5_write_jpg(*fs, px8, w, h);
				if (!ok)
					VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
					    "VK screenshot: JPEG encode failed, writing TGA bytes into '%s'", buf);
			}
			else if (1 == token)
			{
				ok = r5_write_png(*fs, px8, w, h);
				if (!ok)
					VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
					    "VK screenshot: PNG encode failed, writing TGA bytes into '%s'", buf);
			}
			if (!ok)
			{
				TGAdesc p;
				p.format = IMG_24B;
				p.scanlenght = w * 4;
				p.width = w;
				p.height = h;
				p.data = px;
				p.maketga(*fs);
			}
			FS.w_close(fs);
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: %s (%ux%u), source frame %u", buf, w, h, src_frame);
		}
		break;

	case IRender_interface::SM_FOR_GAMESAVE:
		{
			//	R4 hands D3DX a 128x128 BC1 destination and lets it resize; the
			//	same downscale here is imf_Process, which is what R4 uses for the
			//	level-map mode. The result goes out uncompressed - the load list
			//	reads it either way.
			xr_vector<u32> thumb(R5_GAMESAVE_SIZE * R5_GAMESAVE_SIZE);
			imf_Process(thumb.data(), R5_GAMESAVE_SIZE, R5_GAMESAVE_SIZE, px, w, h, imf_lanczos3);
			//	The alpha of a presented swapchain image is whatever the last
			//	blend left; a thumbnail sampled with it would key out. Opaque.
			for (u32& p : thumb)
				p |= 0xFF000000u;

			R5_DDS_Header hdr;
			r5_dds_header_a8r8g8b8(hdr, R5_GAMESAVE_SIZE, R5_GAMESAVE_SIZE);

			//	Absolute path from the caller (autosave_manager.cpp already ran
			//	FS.update_path), so w_open takes it unqualified - as R4 does.
			IWriter* fs = FS.w_open(name);
			if (!fs)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: cannot open '%s' for the save thumbnail", name);
				break;
			}
			fs->w(&hdr, sizeof(hdr));
			fs->w(thumb.data(), u32(thumb.size() * 4));
			FS.w_close(fs);
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: save thumbnail '%s', source frame %u", name, src_frame);
		}
		break;

	case IRender_interface::SM_FOR_LEVELMAP:
	case IRender_interface::SM_FOR_CUBEMAP:
		{
			//	R4's shape exactly: a SQUARE height x height lanczos resample of
			//	the whole frame, written as a 24-bit TGA under "$screenshots$".
			string_path buf;
			strconcat(sizeof(buf), buf, name, ".tga");
			IWriter* fs = FS.w_open("$screenshots$", buf);
			if (!fs)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: cannot open $screenshots$\\%s", buf);
				break;
			}
			xr_vector<u32> square(size_t(h) * h);
			imf_Process(square.data(), h, h, px, w, h, imf_lanczos3);

			TGAdesc p;
			p.format = IMG_24B;
			p.scanlenght = h * 4;
			p.width = h;
			p.height = h;
			p.data = square.data();
			p.maketga(*fs);
			FS.w_close(fs);
			//	The only mirrored-screenshot path that used to write its image
			//	without naming it in the log; DedicatedOnly, as a new record,
			//	while the records above stay where R4-comparable readers expect.
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK screenshot: %s (%ux%u), source frame %u", buf, h, h, src_frame);
		}
		break;

	case IRender_interface::SM_FOR_MPSENDING:
		{
			//	MP-only path (xrGame's screenshot_manager, never exercised by
			//	Anomaly single-player); the caller picks file or memory
			//	destination the same way R4's one case-block does. R4
			//	block-compresses to BC1; this path writes the same uncompressed
			//	A8R8G8B8 DDS shape the gamesave thumbnail uses, just at R4's
			//	SM_FOR_SEND dimensions.
			xr_vector<u32> thumb(size_t(R5_MPSEND_WIDTH) * R5_MPSEND_HEIGHT);
			imf_Process(thumb.data(), R5_MPSEND_WIDTH, R5_MPSEND_HEIGHT, px, w, h, imf_lanczos3);
			for (u32& p : thumb)
				p |= 0xFF000000u;

			R5_DDS_Header hdr;
			r5_dds_header_a8r8g8b8(hdr, R5_MPSEND_WIDTH, R5_MPSEND_HEIGHT);

			if (memory_writer)
			{
				memory_writer->w(&hdr, sizeof(hdr));
				memory_writer->w(thumb.data(), u32(thumb.size() * 4));
				VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: MP screenshot -> memory (%ux%u), source frame %u",
				    R5_MPSEND_WIDTH, R5_MPSEND_HEIGHT, src_frame);
				break;
			}
			if (!name)
				break;
			IWriter* fs = FS.w_open(name);
			if (!fs)
			{
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK screenshot: cannot open '%s' for the MP screenshot", name);
				break;
			}
			fs->w(&hdr, sizeof(hdr));
			fs->w(thumb.data(), u32(thumb.size() * 4));
			FS.w_close(fs);
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			    "VK screenshot: MP screenshot '%s', source frame %u", name, src_frame);
		}
		break;

	default:
		break;
	}
}

void CRender::Screenshot(ScreenshotMode mode, LPCSTR name)
{
	ScreenshotImpl(mode, name, nullptr);
}

void CRender::Screenshot(ScreenshotMode mode, CMemoryWriter& memory_writer)
{
	ScreenshotImpl(mode, nullptr, &memory_writer);
}

//	Lua level.take_screenshot -> CRender::TakeScreenshot. R4's own body (the
//	USE_DX10/DX11 arm) resizes the current frame to the caller's requested
//	dimensions and saves a DDS to $game_textures$.
//
//	Encoding contract, re-derived exactly: R4 clamps `encoding` into
//	[eDXE_A8R8G8B8, eDXE_DXT5] BEFORE the switch, and eDXE_BC7 (=3) is
//	OUTSIDE that range (eDXE_DXT5=2), so a BC7 request silently downgrades to
//	eDXE_DXT5/BC5 before the switch ever runs; the switch's own
//	`case eDXE_BC7:` block is dead code in every real R4 build. Matched
//	verbatim below, not "fixed": R4's actual mechanism is the contract,
//	bug-for-bug. R4's own DXGI_FORMAT_BC5_UNORM destination for eDXE_DXT5
//	means R and G only - B/A are genuinely dropped (see r5_bc5_encode_block's
//	own comment).
void CRender::TakeScreenshot(LPCSTR path, Fvector2 dimensions, DxEncoding encoding)
{
	if (!r5_screenshot_mirror_is_current())
	{
		//	Not mirroring this frame: queue the request, End() records the copy.
		R5_PendingShot shot;
		shot.take = true;
		shot.has_name = true;
		xr_strcpy(shot.name, sizeof(shot.name), path);
		shot.dimensions = dimensions;
		shot.encoding = encoding;
		s_pending_shots.push_back(shot);
		return;
	}

	xr_vector<u8> bgra;
	u32 sw = 0, sh = 0, src_frame = 0;
	bool hdr10 = false;
	if (!r5_screenshot_read_mirror(s_mirror_pregrade, bgra, sw, sh, src_frame, hdr10))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: TakeScreenshot('%s') - no frame captured yet", path);
		return;
	}
	//	R4 (DX11): HDR10ToSDR(src, 0) - the whole frame to an 8-bit image, then the ordinary
	//	resize/encode below.
	if (hdr10)
		r5_hdr10_mirror_to_sdr(bgra, sw, sh);

	string_path fname;
	if (0 == strext(path))
		strconcat(sizeof(fname), fname, path, ".dds");
	else
		xr_strcpy(fname, sizeof(fname), path);
	FS.update_path(fname, "$game_textures$", fname);

	int width = int(dimensions.x), height = int(dimensions.y);
	clamp(width, 0, int(sw));
	clamp(height, 0, int(sh));
	if (width <= 0 || height <= 0)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: TakeScreenshot('%s') - degenerate %dx%d request", path, width, height);
		return;
	}

	DxEncoding clamped = encoding;
	if (clamped < eDXE_A8R8G8B8) clamped = eDXE_A8R8G8B8;
	if (clamped > eDXE_DXT5) clamped = eDXE_DXT5;  // R4's own clamp - BC7 unreachable, see header comment

	xr_vector<u32> resized(size_t(width) * height);
	imf_Process(resized.data(), u32(width), u32(height), (u32*)bgra.data(), sw, sh, imf_lanczos3);
	for (u32& p : resized)
		p |= 0xFF000000u;

	R5_DDS_Header hdr;
	IWriter* fs = FS.w_open(fname);
	if (!fs)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: cannot open '%s' for TakeScreenshot", fname);
		return;
	}

	if (eDXE_A8R8G8B8 == clamped)
	{
		r5_dds_header_a8r8g8b8(hdr, u32(width), u32(height));
		fs->w(&hdr, sizeof(hdr));
		fs->w(resized.data(), u32(resized.size() * 4));
	}
	else
	{
		const bool bc5 = (eDXE_DXT5 == clamped);
		r5_dds_header_compressed(hdr, u32(width), u32(height), bc5 ? r5_fourcc('A', 'T', 'I', '2')
		                                                            : r5_fourcc('D', 'X', 'T', '1'),
		                         bc5 ? 16u : 8u);
		xr_vector<u8> compressed;
		r5_bc_encode_image(compressed, resized.data(), u32(width), u32(height), bc5);
		fs->w(&hdr, sizeof(hdr));
		fs->w(compressed.data(), u32(compressed.size()));
	}
	FS.w_close(fs);
	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK screenshot: TakeScreenshot '%s' (%dx%d, encoding %d), source frame %u", fname, width,
	    height, int(clamped), src_frame);
}

//	MP async screenshot pair (xrGame's screenshot_manager). R4 flips
//	m_bMakeAsyncSS and lets the NEXT frame's DoAsyncScreenshot() copy the
//	backbuffer into a dedicated t_ss_async texture, frozen there until
//	ScreenshotAsyncEnd reads it back. Begin() here arms s_async_latch_pending
//	instead of reading the live pre-grade mirror directly:
//	r5_screenshot_mirror_latch_async() (called from End(), every frame)
//	freezes s_mirror_pregrade's content into s_mirror_async_latch on the
//	FIRST eligible frame after this call, which is what matches R4's
//	one-frame-later semantics regardless of how many frames later
//	ScreenshotAsyncEnd() actually reads it back. Reading the live mirror at
//	End()-call time instead would let the captured content drift arbitrarily
//	far from Begin().
void CRender::ScreenshotAsyncBegin()
{
	VERIFY(!s_async_pending);
	s_async_pending = true;
	s_async_latch_pending = true;
}

void CRender::ScreenshotAsyncEnd(CMemoryWriter& memory_writer)
{
	VERIFY(s_async_pending);

	xr_vector<u8> bgra;
	u32 w = 0, h = 0, src_frame = 0;
	bool hdr10 = false;
	if (s_async_latch_pending)
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: ScreenshotAsyncEnd - no frame latched yet");
		return;
	}
	s_async_pending = false;
	if (!r5_screenshot_read_mirror(s_mirror_async_latch, bgra, w, h, src_frame, hdr10))
	{
		VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK screenshot: ScreenshotAsyncEnd - no frame latched yet");
		return;
	}
	//	The wire format is 8-bit pixels the MP caller decodes itself, so an HDR10 frame goes
	//	out as its SDR conversion (R4 leaves ScreenshotAsyncEnd unguarded and ships whatever
	//	10-bit pixels the copy holds).
	if (hdr10)
		r5_hdr10_mirror_to_sdr(bgra, w, h);
	//	R4's wire format exactly (r__screenshot.cpp): width, height, then raw
	//	32-bit pixels with alpha killed - no container format, the MP caller
	//	decodes the header itself.
	u32* px = (u32*)bgra.data();
	for (size_t i = 0, n = size_t(w) * h; i < n; ++i)
		px[i] |= 0xFF000000u;
	memory_writer.w(&w, sizeof(w));
	memory_writer.w(&h, sizeof(h));
	memory_writer.w(bgra.data(), w * h * 4);
	//	The latched frame is the whole point of this pair: without it a wire
	//	screenshot cannot be told apart from the one the caller expected, and
	//	the latch can legitimately hold a frame older than the Begin() call.
	VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK screenshot: ScreenshotAsyncEnd -> memory (%ux%u), source frame %u", w, h, src_frame);
}

//////////////////////////////////////////////////////////////////////////
// device render: the one real implementation. Drives vkHW + VK_FrameLoop,
// so an engine-driven frame is a validated clear until the pipeline exists.

// The one CResourceManager R5 owns. A global rather than a member because the
// shared layer reaches it through the DEV macro (dxRenderDeviceRender.h), not
// through the device-render object.
static CResourceManager* g_ResourcesR5 = nullptr;
CResourceManager* r5_resources() { return g_ResourcesR5; }

//	CGammaControl state, defined in r5_rendertarget.cpp next to the g_FinalPS
//	tail that reads it every frame - the same bare cross-TU extern idiom this
//	file already uses for g_screenmode/ps_r_screenshot_token/r2_sun_static
//	above, no header needed for a file-pair this small.
extern float g_r5_display_gamma;
extern float g_r5_display_brightness;
extern float g_r5_display_contrast;
extern Fvector g_r5_display_balance;

//////////////////////////////////////////////////////////////////////////
// Frame-bracket census: partitions the CPU time R5's own Begin()/End()
// (this file) spend OUTSIDE CRender::Render() every frame - the sibling
// instrument to r5.cpp's 'VK cost:' phase census, which already accounts
// for 100% of the time INSIDE Render(). Same accumulate-then-emit shape:
// static QPC tick sums, drained and zeroed on the same 1-second
// wall-clock throttle 'VK cost:' uses. `-dxdebug` gates the PRINT only -
// accumulation runs unconditionally, same as 'VK cost:', so turning
// `-dxdebug` on mid-session sees a populated window immediately.
//
// FRAMING: begin_total/end_total/seqrender_span are R5-attributable -
// they really are CPU time spent inside this file's own Begin()/End()
// bodies (seqrender_span additionally covers the seqRender.Process()/
// CRender::Render() call device.cpp makes between them). engine_gap is
// NOT renderer cost - it is the CPU time between THIS frame's End()
// returning and the NEXT frame's Begin() being entered, i.e. whatever the
// engine tick does outside the render bracket: simulation, AI, the
// scheduler, script/alife work, UI, OS process scheduling. A large
// engine_gap is a real per-frame cost worth explaining, just not one this
// file's own code produced - see the report's own log comment for the
// scheduler-feedback caveat (a budgeted scheduler running hot can be a
// SYMPTOM of a slow frame, not only a cause).
//
// seqrender_span is the other outside-Render() interval visible from this
// file without touching device.cpp: the span between THIS frame's Begin()
// returning and THIS frame's End() being entered. By device.cpp's fixed
// call order (Begin() -> seqRender.Process(rp_Render) -> optional
// Statistic->Show() -> End()) that span IS seqRender.Process() (which
// contains the whole of CRender::Render()) plus the optional stats draw -
// the closest proxy this file can read for r5.cpp's own 'VK cost:' Render
// figure, since that figure is a function-local accumulator in r5.cpp
// with no extern in r5.h and this file may not edit either. Disjoint from
// engine_gap, never folded into it.
enum ERFBeginPhase
{
	RFB_BeginFrame = 0,	// FrameLoopVK.BeginFrame - wait + acquire
	RFB_Recreate,		// swapchain-out-of-date retry: SelectResolution + RecreateSwapchainBracket + the retry BeginFrame
	RFB_Ring,		// ConstantRingVK.OnFrameBegin
	RFB_RCacheBegin,	// RCache.OnFrameBegin
	RFB_TexGC,		// TexturesVK.CollectGarbage
	RFB_RtGC,		// RenderTargetsVK.CollectGarbage
	RFB_StaticBuf,		// HWVK.CollectStaticBuffers
	RFB_Residency,		// r5_vk_residency_tick
	RFB_COUNT
};

enum ERFEndPhase
{
	RFE_RCacheEnd = 0,	// RCache.OnFrameEnd
	RFE_Mirror,		// screenshot mirror pregrade update + async latch
	RFE_Grade,		// r5_output_grade_apply
	RFE_EndFrame,		// FrameLoopVK.EndFrame - submit + present
	RFE_COUNT
};

static u64 s_rfb_ticks[RFB_COUNT] = {};
static u64 s_rfe_ticks[RFE_COUNT] = {};
static u64 s_rf_seqrender_ticks = 0;	// Begin()-return -> End()-entry, same frame
static u64 s_rf_engine_gap_ticks = 0;	// End()-return[N] -> Begin()-entry[N+1]
static u64 s_rf_period_ticks = 0;	// Begin()-entry[N] -> Begin()-entry[N+1]; this file's own period, cross-check only against vkDraw.cpp's inter-submit figure, never read from it
static u32 s_rfb_frames = 0;		// frames where Begin() reached its tail (happy path) - denominator for RFB_* and seqrender_span
static u32 s_rfe_frames = 0;		// frames where End() ran - always, End() has no early return - denominator for RFE_*
static u32 s_rf_engine_frames = 0;	// denominator for engine_gap - count of Begin()-entries that consumed a fresh End()-exit
static u32 s_rf_period_frames = 0;	// denominator for period - count of Begin()-entries with a prior Begin()-entry to diff against
static u32 s_rf_engine_skips = 0;	// Begin()-entry calls with no FRESH End()-exit to pair against: the first frame, OR two Begin()s ran with no intervening End() (broken pairing, e.g. device lost) - either way, skipped rather than charged a stale multi-frame delta
static u32 s_rf_seqrender_skips = 0;	// End()-entry calls where THIS frame's Begin() never reached its tail (minimized/unrecoverable swapchain)
static u64 s_rf_last_end_exit = 0;
static bool s_rf_end_exit_fresh = false;	// true from the instant End() sets it until the next Begin()-entry consumes it - a second consecutive Begin()-entry (no intervening End()) finds this false, not a stale timestamp
static u64 s_rf_last_begin_entry = 0;
static bool s_rf_have_last_begin_entry = false;	// period only needs a PRIOR Begin()-entry to exist, independent of End()'s pairing - decoupled from s_rf_end_exit_fresh on purpose
static u64 s_rf_begin_exit_tick = 0;
static bool s_rf_begin_ok_this_frame = false;

//	Frame-bracket clock reads feed only r5_frame_bracket_report (printed under
//	-dxdebug), so they cost nothing without it: callers hoist
//	RenderDebug::Enabled() once per Begin()/End() and the timestamps read 0
//	otherwise, which leaves every accumulated delta at 0.
static ICF u64 r5_diag_qpc(bool on)
{
	return on ? CPU::QPC() : 0;
}
static u32 s_rf_next_report = 0;

//	Prints and drains the census window. Same cadence as r5.cpp's 'VK
//	cost:' (1000 ms), so the two lines can be read side by side.
static void r5_frame_bracket_report()
{
	if (!s_rfe_frames)
		return;

	const double k_end = 1000.0 / (double(CPU::qpc_freq) * double(s_rfe_frames));
	//	Begin()'s own phases and seqrender_span only ever accumulate on
	//	frames where Begin() reached its tail (s_rfb_frames) - a
	//	minimized/unrecoverable-swapchain frame contributes to
	//	s_rfe_frames (End() still runs) but not to s_rfb_frames, so the
	//	two denominators are deliberately different, not a bug.
	const double k_begin = s_rfb_frames ? 1000.0 / (double(CPU::qpc_freq) * double(s_rfb_frames)) : 0.0;
	const double k_engine = s_rf_engine_frames ? 1000.0 / (double(CPU::qpc_freq) * double(s_rf_engine_frames)) : 0.0;
	const double k_period = s_rf_period_frames ? 1000.0 / (double(CPU::qpc_freq) * double(s_rf_period_frames)) : 0.0;

	const float beginframe = float(double(s_rfb_ticks[RFB_BeginFrame]) * k_begin);
	const float recreate = float(double(s_rfb_ticks[RFB_Recreate]) * k_begin);
	const float ring = float(double(s_rfb_ticks[RFB_Ring]) * k_begin);
	const float rcache_b = float(double(s_rfb_ticks[RFB_RCacheBegin]) * k_begin);
	const float texgc = float(double(s_rfb_ticks[RFB_TexGC]) * k_begin);
	const float rtgc = float(double(s_rfb_ticks[RFB_RtGC]) * k_begin);
	const float staticbuf = float(double(s_rfb_ticks[RFB_StaticBuf]) * k_begin);
	const float residency = float(double(s_rfb_ticks[RFB_Residency]) * k_begin);
	const float begin_total = beginframe + recreate + ring + rcache_b + texgc + rtgc + staticbuf + residency;

	const float rcache_e = float(double(s_rfe_ticks[RFE_RCacheEnd]) * k_end);
	const float mirror = float(double(s_rfe_ticks[RFE_Mirror]) * k_end);
	const float grade = float(double(s_rfe_ticks[RFE_Grade]) * k_end);
	const float endframe = float(double(s_rfe_ticks[RFE_EndFrame]) * k_end);
	const float end_total = rcache_e + mirror + grade + endframe;

	const float seqrender = float(double(s_rf_seqrender_ticks) * k_begin);
	const float engine_gap = float(double(s_rf_engine_gap_ticks) * k_engine);
	const float period = float(double(s_rf_period_ticks) * k_period);

	//	Self-check, same completeness proof 'VK cost:' runs against
	//	Render(): sum is every interval this instrument accounts for
	//	(begin_total + seqrender_span + end_total + engine_gap), which by
	//	construction covers the WHOLE Begin-entry-to-Begin-entry period
	//	this file measures; unattr is what is left - expected to be a
	//	small fraction of a ms (the untimed control-flow inside Begin()/
	//	End() themselves: the early-return branches, function-call
	//	overhead of the two virtuals). A LARGE unattr means the period
	//	and gap markers are not actually adjacent - re-check placement,
	//	not the numbers.
	const float sum = begin_total + seqrender + end_total + engine_gap;
	const float unattr = period - sum;

	VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK frame bracket: begin_total %.2f (beginframe %.2f, recreate %.2f, ring %.2f, rcache %.2f, "
	    "texgc %.2f, rtgc %.2f, staticbuf %.2f, residency %.2f) | end_total %.2f (rcache %.2f, "
	    "mirror %.2f, grade %.2f, endframe %.2f) | seqrender %.2f (Begin-return to "
	    "End-entry: seqRender.Process/CRender::Render + optional Statistic::Show - proxy for 'VK "
	    "cost:' Render, not read from it) | engine_gap %.2f (End-return to next Begin-entry: sim/AI/"
	    "scheduler/UI/OS time between render brackets, not this file's own cost - %u pairing skips) | "
	    "period %.2f (own Begin-to-Begin measurement, cross-check only vs vkDraw.cpp's inter-submit "
	    "figure) sum %.2f unattr %+.3f | %u end frames (%u begin-ok, %u seqrender skips, %u engine-gap "
	    "samples)",
	    begin_total, beginframe, recreate, ring, rcache_b, texgc, rtgc, staticbuf, residency,
	    end_total, rcache_e, mirror, grade, endframe,
	    seqrender,
	    engine_gap, s_rf_engine_skips,
	    period, sum, unattr,
	    s_rfe_frames, s_rfb_frames, s_rf_seqrender_skips, s_rf_engine_frames);

	ZeroMemory(s_rfb_ticks, sizeof(s_rfb_ticks));
	ZeroMemory(s_rfe_ticks, sizeof(s_rfe_ticks));
	s_rf_seqrender_ticks = 0;
	s_rf_engine_gap_ticks = 0;
	s_rf_period_ticks = 0;
	s_rfb_frames = 0;
	s_rfe_frames = 0;
	s_rf_engine_frames = 0;
	s_rf_period_frames = 0;
	s_rf_engine_skips = 0;
	s_rf_seqrender_skips = 0;
}
//////////////////////////////////////////////////////////////////////////


// Reset phases: entry/drained/initial_idle/retired/recreated/resumed.
// Each boundary emits one correlated record to the available log sinks.
enum class ER5ResetPhase
{
	Entry,
	InitialIdle,
	Drained,
	Retired,
	Recreated,
	Resumed,
};

// RecreateSwapchain() has not run yet for Entry/InitialIdle/Drained/Retired -
// Pending there, never a guessed Success, so a reader can never mistake "not
// attempted yet" for "attempted and passed".
enum class ER5ResetOutcome { Pending, Success, Failure };

static LPCSTR r5_reset_phase_name(ER5ResetPhase phase)
{
	switch (phase)
	{
	case ER5ResetPhase::Entry:       return "entry";
	case ER5ResetPhase::InitialIdle: return "initial_idle";
	case ER5ResetPhase::Drained:     return "drained";
	case ER5ResetPhase::Retired:     return "retired";
	case ER5ResetPhase::Recreated:   return "recreated";
	case ER5ResetPhase::Resumed:     return "resumed";
	default:                         return "?";
	}
}

static LPCSTR r5_reset_outcome_name(ER5ResetOutcome outcome)
{
	switch (outcome)
	{
	case ER5ResetOutcome::Pending: return "pending";
	case ER5ResetOutcome::Success: return "success";
	case ER5ResetOutcome::Failure: return "failure";
	default:                       return "?";
	}
}

// Formats a value that is only meaningful when `valid` holds as "n/a"
// rather than a false 0/VK_SUCCESS - matching this file's existing
// client_extent/swapchain_extent n/a convention (Reset(), below).
static void r5_reset_format_vkresult(char* out, size_t cap, bool valid, VkResult r)
{
	if (valid)
		xr_sprintf(out, cap, "%d", int(r));
	else
		xr_sprintf(out, cap, "n/a");
}

static void r5_reset_format_u64(char* out, size_t cap, bool valid, u64 v)
{
	if (valid)
		xr_sprintf(out, cap, "%llu", (unsigned long long)v);
	else
		xr_sprintf(out, cap, "n/a");
}

static void r5_reset_format_u32(char* out, size_t cap, bool valid, u32 v)
{
	if (valid)
		xr_sprintf(out, cap, "%u", v);
	else
		xr_sprintf(out, cap, "n/a");
}

// One sequential pass over every owner this episode reports on. Each
// Snapshot*/telemetry call below takes and releases its OWN owner lock
// (VK_RenderTargets::SnapshotMemory, VK_TextureRegistry::SnapshotMemory,
// VK_HW::SnapshotResetMemory, r5_vk_residency_telemetry) - no two owner
// locks are ever held at once, and this is not one atomic cross-owner
// instant: a worker thread can still mutate live/retired/residency state
// between two of these reads, entry through resumed alike.
// rt.retire_min/retire_max are Retired::timeline_value KEYS (the timeline
// value a retiree becomes safe to free at), never byte sizes. tex byte
// fields are RecordBytes() estimates and tex.candidate_* is a SUBSET of
// tex.live_*, never additive on top of it. hw.staging_* covers only
// NoteStagingAlloc/NoteStagingFree-tracked transient buffers - persistent
// video staging stays untracked here; this record does not add coverage
// for that gap.
struct R5_ResetEpisodeSample
{
	VK_RenderTargets::MemorySnapshot rt;
	VK_TextureRegistry::MemorySnapshot tex;
	VK_HW::ResetMemorySnapshot hw;
	VK_ResidencyTelemetry residency;
	u32 ram_payload_count = 0;
	u64 ram_payload_bytes = 0;
	VkSemaphore timeline_handle = VK_NULL_HANDLE;
	u64 timeline_next = 0;
	u64 timeline_completed = 0;
	// Placeholder until timeline_query_ran is true - not a real driver
	// result, and never formatted unless that flag confirms the query ran.
	VkResult timeline_query_result = VkResult(0x7FFFFFFF);
	bool timeline_query_ran = false;
};

static R5_ResetEpisodeSample r5_reset_episode_sample()
{
	R5_ResetEpisodeSample s;
	s.rt = RenderTargetsVK.SnapshotMemory();
	s.tex = TexturesVK.SnapshotMemory();
	s.hw = HWVK.SnapshotResetMemory();
	r5_ram_payload_snapshot(s.ram_payload_count, s.ram_payload_bytes);
	r5_vk_residency_telemetry(s.residency);

	// FrameLoop identity, not VK_HW's own: RecreateSwapchain() (below)
	// destroys and recreates VK_FrameLoop (and its timeline semaphore)
	// around a successful swapchain rebuild, so this handle can legitimately
	// change between the retired and recreated phases of the SAME episode -
	// that is the "changed timeline domain" this field exists to show, not
	// a stale read.
	s.timeline_handle = FrameLoopVK.timeline;
	s.timeline_next = FrameLoopVK.timeline_next;
	if (HWVK.device && FrameLoopVK.timeline)
	{
		s.timeline_query_ran = true;
		s.timeline_query_result =
		    vkGetSemaphoreCounterValue(HWVK.device, FrameLoopVK.timeline, &s.timeline_completed);
	}
	return s;
}

// Single emit site for all six phases - see CRenderDeviceRenderR5::
// RecreateSwapchainBracket (below) for the call sites and the phase-boundary
// contract each one honours. elapsed_ms is since Entry; phase_ms is the
// boundary-to-boundary interval since the PREVIOUS phase of this same
// episode - it INCLUDES that previous emit's own sample/format/log cost,
// not code time alone. sample_ms is the extra cost of
// r5_reset_episode_sample() just below THIS emit, reported separately so
// the two are never conflated.
static void r5_reset_episode_emit(ER5ResetPhase phase, u32 ordinal, u64 entry_tick, u64& io_last_phase_tick,
    ER5ResetOutcome recreate_outcome, bool did_wait_idle, VkResult wait_idle_result,
    u32 requested_w, u32 requested_h)
{
	const u64 phase_tick = CPU::QPC();
	const double to_ms = CPU::qpc_freq ? 1000.0 / double(CPU::qpc_freq) : 0.0;
	const double elapsed_ms = double(phase_tick - entry_tick) * to_ms;
	const double phase_ms = double(phase_tick - io_last_phase_tick) * to_ms;
	io_last_phase_tick = phase_tick;

	const u64 sample_t0 = CPU::QPC();
	const R5_ResetEpisodeSample s = r5_reset_episode_sample();
	const double sample_ms = double(CPU::QPC() - sample_t0) * to_ms;

	string16 wait_idle_str;
	r5_reset_format_vkresult(wait_idle_str, sizeof(wait_idle_str), did_wait_idle, wait_idle_result);
	string32 timeline_completed_str;
	r5_reset_format_u64(timeline_completed_str, sizeof(timeline_completed_str),
	    s.timeline_query_ran && VK_SUCCESS == s.timeline_query_result, s.timeline_completed);
	string16 timeline_query_result_str;
	r5_reset_format_vkresult(timeline_query_result_str, sizeof(timeline_query_result_str),
	    s.timeline_query_ran, s.timeline_query_result);
	string32 retire_min_str, retire_max_str;
	r5_reset_format_u64(retire_min_str, sizeof(retire_min_str), s.rt.retired_count != 0, s.rt.retire_min);
	r5_reset_format_u64(retire_max_str, sizeof(retire_max_str), s.rt.retired_count != 0, s.rt.retire_max);

	// vma_valid FALSE means no allocator/device/device-local heap was
	// available for this snapshot - the vma_* fields below are unmeasured
	// zero defaults then, never a real reading, so they print n/a rather
	// than a false 0. vmaGetHeapBudgets is one call but its block/
	// allocation/usage/budget counters are independently-updated VMA
	// internals, not one atomic tuple either - sample=sequential_nonatomic
	// below applies inside this single owner's snapshot too, not only
	// across RT/tex/HW/residency.
	string16 vma_heap_str, vma_block_count_str, vma_alloc_count_str;
	string32 vma_block_bytes_str, vma_alloc_bytes_str, vma_slack_bytes_str, vma_usage_str, vma_budget_str;
	r5_reset_format_u32(vma_heap_str, sizeof(vma_heap_str), !!s.hw.vma_valid, s.hw.vma_heap);
	r5_reset_format_u32(vma_block_count_str, sizeof(vma_block_count_str), !!s.hw.vma_valid, s.hw.vma_block_count);
	r5_reset_format_u32(vma_alloc_count_str, sizeof(vma_alloc_count_str), !!s.hw.vma_valid, s.hw.vma_allocation_count);
	r5_reset_format_u64(vma_block_bytes_str, sizeof(vma_block_bytes_str), !!s.hw.vma_valid, s.hw.vma_block_bytes);
	r5_reset_format_u64(vma_alloc_bytes_str, sizeof(vma_alloc_bytes_str), !!s.hw.vma_valid, s.hw.vma_allocation_bytes);
	r5_reset_format_u64(vma_slack_bytes_str, sizeof(vma_slack_bytes_str), !!s.hw.vma_valid, s.hw.vma_slack_bytes);
	r5_reset_format_u64(vma_usage_str, sizeof(vma_usage_str), !!s.hw.vma_valid, s.hw.vma_usage);
	r5_reset_format_u64(vma_budget_str, sizeof(vma_budget_str), !!s.hw.vma_valid, s.hw.vma_budget);

	VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
	    "VK reset memory: ord=%u phase=%s outcome=%s | elapsed_ms=%.3f phase_ms=%.3f sample_ms=%.3f "
	    "(sample=sequential_nonatomic memory_totals=nonadditive) | "
	    "req %ux%u engine %ux%u swapchain %ux%u images=%u | "
	    "wait_idle_vkresult=%s | "
	    "timeline handle=%p valid=%s next=%llu completed=%s query_vkresult=%s | "
	    "rt live=%u/%lluB retired=%u/%lluB retire_ts_min=%s retire_ts_max=%s (timeline keys, not bytes) | "
	    "tex live=%u/%lluB retired=%u/%lluB candidate=%u/%lluB (candidate subset of live, RecordBytes estimate) | "
	    "vma valid=%s heap=%s blocks=%s/%sB allocs=%s/%sB slack=%sB usage=%sB budget=%sB | "
	    "hw_static live=%u/%lluB retired=%u/%lluB | "
		"staging(tracked only, persistent video staging excluded) cur=%lluB peak=%lluB | "
		"ram_ready cpu=%u/%lluB (awaiting upload, not GPU/upload staging) | "
		"residency workers=%u/%lluB completions=%u/%lluB pending_textures=%u",
	    ordinal, r5_reset_phase_name(phase), r5_reset_outcome_name(recreate_outcome),
	    elapsed_ms, phase_ms, sample_ms,
	    requested_w, requested_h, Device.dwWidth, Device.dwHeight,
	    HWVK.swapchain_extent.width, HWVK.swapchain_extent.height, u32(HWVK.swapchain_images.size()),
	    wait_idle_str,
	    (void*)s.timeline_handle, (VK_NULL_HANDLE != s.timeline_handle) ? "yes" : "no",
	    (unsigned long long)s.timeline_next, timeline_completed_str, timeline_query_result_str,
	    s.rt.live_count, (unsigned long long)s.rt.live_bytes, s.rt.retired_count,
	    (unsigned long long)s.rt.retired_bytes, retire_min_str, retire_max_str,
	    s.tex.live_count, (unsigned long long)s.tex.live_bytes, s.tex.retired_count,
	    (unsigned long long)s.tex.retired_bytes, s.tex.candidate_count, (unsigned long long)s.tex.candidate_bytes,
	    s.hw.vma_valid ? "yes" : "no", vma_heap_str, vma_block_count_str,
	    vma_block_bytes_str, vma_alloc_count_str,
	    vma_alloc_bytes_str, vma_slack_bytes_str,
	    vma_usage_str, vma_budget_str,
	    s.hw.static_live_count, (unsigned long long)s.hw.static_live_bytes, s.hw.static_retired_count,
	    (unsigned long long)s.hw.static_retired_bytes,
	    (unsigned long long)s.hw.staging_current_bytes, (unsigned long long)s.hw.staging_peak_bytes,
		s.ram_payload_count, (unsigned long long)s.ram_payload_bytes,
	    s.residency.worker_count, (unsigned long long)s.residency.worker_bytes,
	    s.residency.completion_count, (unsigned long long)s.residency.completion_bytes,
	    s.residency.pending_worker_textures);
}

//	Device_CalcUpscaling() (device.h) takes its NONE path on R5 and does not
//	fill the sizes the shared binders and jitter code read
//	(Real_Width/Height in Blender_Recorder_StandartBinding.cpp, Target_* in
//	ui_base.cpp). R5 has no engine-side upscaler: the render size is the
//	engine size, so Real == Target == the size the device was just given.
static void r5_publish_device_size(u32 w, u32 h)
{
	Device.Target_Width = Device.Real_Width = w;
	Device.Target_Height = Device.Real_Height = h;
	Device.Current_RenderScale = 1.0f;
}

// r5_loader.cpp: forgets the per-model pipeline warm memo (see its definition).
void r5_model_warm_reset_seen();

class CRenderDeviceRenderR5 : public IRenderDeviceRender
{
	HWND m_hwnd = nullptr;

	// Begin()'s retry gate for a failed RecreateSwapchainBracket on a surface
	// that has pixels: without it a refused or failed recreate repeats the whole
	// idle-wait / pipeline-purge / target-rebuild cycle every frame. First retry
	// after 250 ms, doubling to 2 s; cleared by any successful recreate.
	// m_recreate_had_pixels tells Begin() whether the last bracket call got past
	// the minimized check (a minimized window is never gated).
	bool m_recreate_had_pixels = false;
	u32 m_recreate_backoff_ms = 0;
	u64 m_recreate_retry_at = 0;
	void RecreateGateClear()
	{
		m_recreate_backoff_ms = 0;
		m_recreate_retry_at = 0;
	}
	void RecreateGateArm()
	{
		m_recreate_backoff_ms = m_recreate_backoff_ms ? (m_recreate_backoff_ms * 2 > 2000 ? 2000 : m_recreate_backoff_ms * 2) : 250;
		m_recreate_retry_at = CPU::QPC() + u64(m_recreate_backoff_ms) * CPU::qpc_freq / 1000;
	}

	// FALSE = surface has no pixels right now (minimized) or the recreate
	// failed. Either way there is no frame loop and Begin/End must no-op:
	// building one on a dead swapchain acquires on VK_NULL_HANDLE.
	BOOL RecreateSwapchain(u32 w, u32 h)
	{
		FrameLoopVK.Destroy();
		//	WSI: VK_ERROR_SURFACE_LOST_KHR (vkHW.cpp EndFrame) sets this
		//	alongside m_recreate_pending - CreateSwapchain below rebuilds
		//	against the existing `surface` handle only, so a genuinely lost
		//	surface needs this extra step first or the rebuild just re-fails
		//	identically. Ordinary resize/minimize/OUT_OF_DATE recreates never
		//	set this flag, so they are byte-identical to before. Stays set
		//	across ANY failure below - the same contract m_recreate_pending
		//	itself already uses - so a failed RecreateSurface/CreateSwapchain/
		//	Create still retries the surface rebuild next attempt instead of
		//	silently reverting to rebuilding against a dead surface handle.
		if (HWVK.surface_recreate_pending && !HWVK.RecreateSurface(m_hwnd))
			return FALSE;
		if (!HWVK.CreateSwapchain(w, h))
			return FALSE;
		if (!FrameLoopVK.Create())
			return FALSE;
		HWVK.surface_recreate_pending = FALSE;
		return TRUE;
	}

	// One bracket for a Reset() resolution change and a mid-frame swapchain
	// out-of-date recovery alike: the swapchain and every screen-sized
	// target it drives resize together, or a live drag-resize - which only
	// ever reaches Begin()'s recovery, never Reset() - leaves the G-buffer
	// at the old extent while the swapchain is already at the new one.
	//
	// Minimized (or not yet shown) is checked FIRST, with nothing beyond a
	// Win32 query run: the surface then reports a zero extent no
	// vkCreateSwapchainKHR call turns into pixels, so a long minimization
	// costs one cheap preflight per retry instead of a full admission-stop/
	// reset_begin/reset_end cycle with nothing to show for it every frame.
	//
	// Past the preflight the bracket always runs stop->...->resume to
	// completion, success or failure alike: reset_begin/reset_end and the
	// admission stop/resume are a matched pair, so a recreate that fails
	// for some other reason still leaves Target intact (rebuilt at its
	// prior extent, never left null) and admission open, never a suspend
	// with no matching resume.
	//
	// allow_swapchain_only (Begin()'s retry, from VK_FrameLoop::
	// m_recreate_swapchain_only: a live rs_v_sync toggle or VK_SUBOPTIMAL_KHR,
	// nothing else) first tries replacing ONLY the swapchain, its views and
	// the frame loop's per-image sync objects, skipping the render-target
	// teardown/rebuild, the PipelineManagerVK invalidation and the timeline
	// rebuild. That is sound only while everything those steps protect is
	// unchanged, so it is accepted only if the new swapchain came out with the
	// same extent, image format, colour space and image count (usage is a
	// CreateSwapchain constant) and the window mode did not change; any other
	// outcome continues into the full bracket below, unchanged. Reset() never
	// asks for it.
	BOOL RecreateSwapchainBracket(u32& w, u32& h, bool allow_swapchain_only = false)
	{
		m_recreate_had_pixels = false;
		if (IsIconic(m_hwnd))
			return FALSE;
		RECT rc;
		if (!GetClientRect(m_hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top)
			return FALSE;
		m_recreate_had_pixels = true;

		// A surface that cannot back the swapchain would make CreateSwapchain
		// refuse only after the teardown below has destroyed the live chain,
		// Target and frame loop. Decline up front with nothing touched; the
		// caller's retry gate keeps this from running every frame.
		static bool s_unsupported_logged = false;
		if (!HWVK.SwapchainRequestSupported(!s_unsupported_logged))
		{
			s_unsupported_logged = true;
			return FALSE;
		}
		s_unsupported_logged = false;

		// One reset episode per call that reaches here - the two early
		// returns above are the "not a started reset" preflight and stay
		// silent, unchanged. r5_reset_episode_emit runs exactly six times
		// below, success or failure alike, all on episode_ordinal/
		// episode_entry_tick/episode_last_phase_tick declared here.
		static u32 s_reset_episode_ordinal = 0;
		const u32 episode_ordinal = s_reset_episode_ordinal++;
		const u32 requested_w = w, requested_h = h;
		const u64 episode_entry_tick = CPU::QPC();
		u64 episode_last_phase_tick = episode_entry_tick;
		r5_reset_episode_emit(ER5ResetPhase::Entry, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    ER5ResetOutcome::Pending, false, VkResult(0x7FFFFFFF), requested_w, requested_h);

		//	No GPU idle gap may pair a frame across a swapchain/RT bracket rebuild.
		HWVK.GpuIdleInvalidate();

		// Workers can submit while draining; wait for device idle only afterward.
		bool did_wait_idle = false;
		VkResult wait_idle_result = VkResult(0x7FFFFFFF);

		r5_texture_tasks_stop_and_wait();
		r5_vk_residency_stop_and_wait();
		r5_reset_episode_emit(ER5ResetPhase::Drained, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    ER5ResetOutcome::Pending, did_wait_idle, wait_idle_result, requested_w, requested_h);

		// Teardown-shaped, so the OnDeviceDestroy idle-wait rule applies:
		// the destroy below tears down every frame-in-flight slot's command
		// buffer and sync objects, not just the one slot Begin()'s own
		// BeginFrame call just waited out.
		if (HWVK.device)
		{
			// Workers are stopped (above), so no new upload batch can open:
			// submit and complete any open one before the idle wait, or it
			// could be submitted later against what the teardown destroys.
			HWVK.DrainUploads();
			wait_idle_result = vkDeviceWaitIdle(HWVK.device);
			did_wait_idle = true;
		}
		r5_reset_episode_emit(ER5ResetPhase::InitialIdle, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    ER5ResetOutcome::Pending, did_wait_idle, wait_idle_result, requested_w, requested_h);

		// Swapchain-only fast path (see this function's header comment). Only
		// the swapchain handles change: RT/ZB/texture contents, every
		// vkState*-keyed pipeline (attachment format unchanged), static
		// buffers and the timeline (hence timeline_epoch and every
		// timeline-gated retire) are untouched, so none of the Collect*/
		// PipelineManagerVK/reset_begin steps below apply. RCache and the
		// render scope still hold the OLD swapchain views by identity, so both
		// are cleared exactly as the full path does. Device idle + stopped
		// workers (above) satisfy CreateSwapchain's immediate retire of the
		// old swapchain and views.
		if (allow_swapchain_only && did_wait_idle && VK_SUCCESS == wait_idle_result)
		{
			RCache.Invalidate();
			RenderScopeVK.Invalidate();
			if (HWVK.RebuildSwapchainSameShape(w, h) && FrameLoopVK.RebuildSwapchainSync())
			{
				VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				    "VK: swapchain rebuilt in place (%ux%u, %u images, format %d), render targets and pipelines kept, "
				    "%.3f ms",
				    HWVK.swapchain_extent.width, HWVK.swapchain_extent.height, u32(HWVK.swapchain_images.size()),
				    int(HWVK.swapchain_format),
				    CPU::qpc_freq ? double(CPU::QPC() - episode_entry_tick) * 1000.0 / double(CPU::qpc_freq) : 0.0);
				r5_reset_episode_emit(ER5ResetPhase::Retired, episode_ordinal, episode_entry_tick,
				    episode_last_phase_tick, ER5ResetOutcome::Pending, did_wait_idle, wait_idle_result,
				    requested_w, requested_h);
				r5_reset_episode_emit(ER5ResetPhase::Recreated, episode_ordinal, episode_entry_tick,
				    episode_last_phase_tick, ER5ResetOutcome::Success, did_wait_idle, wait_idle_result,
				    requested_w, requested_h);
				r5_texture_tasks_resume();
				r5_vk_residency_resume();
				r5_reset_episode_emit(ER5ResetPhase::Resumed, episode_ordinal, episode_entry_tick,
				    episode_last_phase_tick, ER5ResetOutcome::Success, did_wait_idle, wait_idle_result,
				    requested_w, requested_h);
				RecreateGateClear();
				return TRUE;
			}
			VkLog(ELogCategory::Presentation, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			    "VK: in-place swapchain rebuild not applicable (shape/window mode changed or create failed), "
			    "running the full reset bracket");
		}

		//	Shader bus texture aliases hold surfaces that are about to be
		//	destroyed or replaced (render targets are not refcounted, so an alias
		//	would keep a dead handle); the next Begin() re-applies the new ones.
		//	The bus passes and targets are dropped too and rebuilt, cleared, at the next
		//	Begin(): the target CRTs are registered with the resource manager, whose
		//	reset_begin/reset_end below would otherwise recreate them with undefined contents.
		r5_bus_readback_release();
		r5_bus_buffers_release();
		r5_bus_textures_release();
		r5_bus_passes_release();
		r5_bus_targets_release();
		r5_bus_mask_release();

		// Both caches are about to go stale the moment reset_begin below
		// deletes Target: RCache's raw RT/ZB/texture identity table, and
		// the VK render scope's belief that it is open on a command buffer
		// and attachment views the recreate below also destroys. Clear both
		// before either destroy runs, not after. Invalidate() directly, not
		// OnFrameBegin()/OnFrameEnd() - this mid-Begin() recovery is not a
		// frame boundary, and routing through either would double-count
		// this frame's begin/end pair.
		RCache.Invalidate();
		RenderScopeVK.Invalidate();
		// PipelineManagerVK keys pipelines on the vkState/SDeclaration uids
		// (vkPipeline.h: monotonic, never reused), so a stale entry can no
		// longer match a recycled address. reset_begin below releases the
		// states CResourceManager registered in v_states (SState::state) and
		// deletes Target, whose teardown releases every vkState the render
		// target and the other R5 passes created through vkState::Create
		// (r5_release_state). The cache is dropped first so the pipelines
		// built for those states are destroyed now instead of lingering
		// unreachable.
		PipelineManagerVK.Invalidate();

		if (g_ResourcesR5)
			g_ResourcesR5->reset_begin();

		// Release old-epoch allocations before replacing their timeline.
		// A failed idle wait does not authorize forced destruction.
		if (did_wait_idle && VK_SUCCESS == wait_idle_result)
		{
			HWVK.CollectStaticBuffers(TRUE);
			TexturesVK.CollectGarbage(TRUE);
			RenderTargetsVK.CollectGarbage(TRUE);
			//	Samplers superseded by a console bias/aniso sweep carry the
			//	old timeline's values; the device is idle, so destroy them now
			//	rather than strand them behind a timeline that restarts.
			SamplerCacheVK.CollectGarbage(TRUE);
			r5_screenshot_mirror_release();
			r5_model_warm_reset_seen();
		}
		r5_reset_episode_emit(ER5ResetPhase::Retired, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    ER5ResetOutcome::Pending, did_wait_idle, wait_idle_result, requested_w, requested_h);

		const BOOL recreated = RecreateSwapchain(w, h);
		if (recreated)
		{
			// The surface may have clamped the request; match what the
			// swapchain actually is, as R4 re-reads m_ChainDesc - EXCEPT
			// under borderless render-scale, where the engine deliberately
			// stays below the swapchain (r5_render_scale's own header
			// comment above).
			const bool scaled = r5_render_scale(w, h);
			if (!scaled && HWVK.swapchain_extent.width && HWVK.swapchain_extent.height)
			{
				w = HWVK.swapchain_extent.width;
				h = HWVK.swapchain_extent.height;
			}
			// CRenderTarget::Create() (r5_rendertarget.cpp) reads
			// Device.dwWidth/dwHeight directly, not a parameter, and
			// CameraManager/XR_IOConsole read Device.fWidth_2/fHeight_2 the
			// same way - Reset()'s own by-reference params already alias
			// all four Device fields, Begin()'s retry locals do not, so
			// write all four explicitly instead of relying on that
			// aliasing.
			Device.dwWidth = w;
			Device.dwHeight = h;
			Device.fWidth_2 = float(w / 2);
			Device.fHeight_2 = float(h / 2);
			r5_publish_device_size(w, h);
		}
		// else: the preflight above already ruled out minimized, so this is
		// some other transient failure - leave w/h/Device.dwWidth/dwHeight
		// exactly as they were rather than resizing dependents against a
		// swapchain extent that never actually updated.
		r5_reset_episode_emit(ER5ResetPhase::Recreated, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    recreated ? ER5ResetOutcome::Success : ER5ResetOutcome::Failure, did_wait_idle, wait_idle_result,
		    requested_w, requested_h);

		if (g_ResourcesR5)
			g_ResourcesR5->reset_end();

		r5_texture_tasks_resume();
		r5_vk_residency_resume();
		r5_reset_episode_emit(ER5ResetPhase::Resumed, episode_ordinal, episode_entry_tick, episode_last_phase_tick,
		    recreated ? ER5ResetOutcome::Success : ER5ResetOutcome::Failure, did_wait_idle, wait_idle_result,
		    requested_w, requested_h);

		if (recreated)
			RecreateGateClear();
		return recreated;
	}

public:
	virtual void Copy(IRenderDeviceRender&) {}
	//	Store into the state r5_output_grade_apply() reads every frame through
	//	its own extern declaration. updateGamma() needs no body on R5: there is
	//	no hardware ramp to defer an upload to.
	virtual void setGamma(float f) { g_r5_display_gamma = f; }
	virtual void setBrightness(float f) { g_r5_display_brightness = f; }
	virtual void setContrast(float f) { g_r5_display_contrast = f; }
	virtual void updateGamma() {}

	virtual void OnDeviceDestroy(BOOL bKeepTextures)
	{
		// Teardown path, so the one legal device-idle wait applies: the last
		// frame's command buffer still references the dynamic streams and every
		// resource the manager is about to destroy. D3D gets this for free from
		// COM refcounts; Vulkan destruction is immediate.
		if (HWVK.device)
		{
			// An open upload batch may name resources destroyed below: submit
			// and complete it before the idle wait.
			HWVK.DrainUploads();
			vkDeviceWaitIdle(HWVK.device);
		}

		// Every raw RT/ZB/texture identity RCache is caching is about to go
		// stale below; clear it before anything it points to is destroyed.
		// Invalidate() directly, not the g_dedicated_server-gated
		// OnFrameEnd(): full device teardown must invalidate unconditionally.
		RCache.Invalidate();

		//	Shader bus texture aliases and their lane-texture references, before
		//	the resource manager they are registered in goes away.
		r5_bus_readback_destroy();
		r5_bus_buffers_destroy();
		r5_bus_textures_destroy();
		r5_bus_passes_release();
		r5_bus_targets_release();
		r5_bus_mask_release();

		//	Releases the scratch render target and compiled shader/pipeline
		//	state r5_output_grade_apply() (called from End() below) lazily
		//	creates - while HWVK.device is still valid, matching every other
		//	explicit-teardown call in this function.
		r5_output_grade_shutdown();
		//	The debug renderer retires its VS/PS modules, state and geometry
		//	while HWVK.device is still valid, same contract as the line above;
		//	without it those modules leak on vid_restart.
		g_r5DebugRender.OnDeviceDestroy();

		//	The persistent pre-grade frame mirrors
		//	(r5_screenshot_mirror_update_pregrade and the async latch it
		//	feeds, both driven from End() below, plus any mirror a resize
		//	retired) - device-local VkImages,
		//	freed the same as every other explicit-teardown call here,
		//	while HWVK.device is still valid.
		r5_screenshot_mirror_free();
		r5_model_warm_reset_seen();

		if (g_ResourcesR5)
			g_ResourcesR5->OnDeviceDestroy(bKeepTextures);
		RCache.OnDeviceDestroy();
	}
	virtual void ValidateHW() {}

	virtual void DestroyHW()
	{
		//	A retry backoff armed for the swapchain about to die must not gate the
		//	next device's first recreate.
		RecreateGateClear();
		//	Full device shutdown. CResourceManager::~CResourceManager does NOT
		//	walk-delete every CTexture; texture death is refcount-driven
		//	(last ref_texture release -> CTexture::~CTexture -> Unload +
		//	_DeleteTexture). But owners can release their last references during
		//	the teardown below, and TexturesVK/HWVK follow immediately. Close
		//	admission and drain textures_load_tasks FIRST, so no queued/running
		//	worker can retain or publish through that release window, nor read the
		//	registries after teardown. See vkSH_Texture.h; no lock held here.
		r5_texture_tasks_stop_and_wait();
		//	Same close-admission-and-drain contract, own task pool
		//	(vkResidency.h) - a queued/running residency worker must not retain
		//	a texture or publish a candidate through this teardown.
		r5_vk_residency_stop_and_wait();

		r5_texture_prefetch_release_all();

		//	Failure sentinels + validation counters, printed unconditionally (not
		//	gated on -dxdebug like the heartbeat) and with the full VUID census +
		//	per-pass cost table this time, since this is the one point in the
		//	run's life a reader gets the whole picture. Must run before any
		//	Destroy()/DestroyAll() below: those free Vulkan handles, not the C++
		//	counters this prints, but the counters read better before teardown
		//	starts than interleaved with it.
		r5_report_sentinels(TRUE);

		FrameLoopVK.Destroy();

		// Shader objects pinned by refs that outlive the device (the static
		// UI shader cache in dxUIShader.cpp dies at xrGame detach, after this)
		// would leak their modules into vkDestroyDevice. Free the modules now;
		// the late destructors skip the null handles left behind.
		if (g_ResourcesR5)
			g_ResourcesR5->_ReleaseHWShaders();

		xr_delete(g_ResourcesR5);
		PipelineManagerVK.Destroy();
		RenderTargetsVK.DestroyAll();
		TexturesVK.Destroy();
		ConstantRingVK.Destroy();
		IndirectRingVK.Destroy();
		SamplerCacheVK.Destroy();
		ShaderCompilerVK.Destroy();
		//	4B-HWOCC-2: the pending-query table names lights and a timeline epoch
		//	of the device about to go; none of it may outlive the query pool.
		RImplementation.occq_clear_pending();
		HWVK.DestroyDevice();
		r5_free_vid_mode_list();
		//	Leave the desktop at its own resolution if fullscreen changed it.
		r5_restore_display_mode();
	}

	virtual void Reset(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2)
	{
		m_hwnd = hWnd;
		//	One-shot event, so no throttle. Every field a resolution-change
		//	report needs: what was asked, what the window became, what the
		//	surface allowed, what the engine ends up believing.
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK reset: entry, engine %ux%u, vid_mode %ux%u, screenmode %d",
		    dwWidth, dwHeight, psCurrentVidMode[0], psCurrentVidMode[1], g_screenmode);
		// Computed into locals, not the by-reference dwWidth/dwHeight
		// directly: those alias Device.dwWidth/dwHeight, and the bracket
		// below may refuse (minimized) without touching Target - writing
		// the selected size into Device before knowing that would leave
		// Device's dimensions (and everything that reads them - UI layout,
		// viewport) disagreeing with a Target that was deliberately left at
		// its old size.
		u32 new_w = dwWidth, new_h = dwHeight;
		SelectResolution(hWnd, new_w, new_h);
		//	Copied before the bracket below mutates new_w/new_h in place on a
		//	successful recreate - this is what DR-3's "requested" field means:
		//	the resize target SelectResolution actually computed, valid
		//	whether or not vid_mode is set (windowed resize can come from the
		//	live client rect fallback with vid_mode still 0x0).
		const u32 requested_w = new_w, requested_h = new_h;
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK reset: selected %ux%u", new_w, new_h);
		//	Window FIRST, swapchain second - the reverse loses the resolution
		//	change: Vulkan surface caps pin currentExtent to the window client
		//	area, so a swapchain recreated before the window resize comes out at
		//	the OLD size, the extent re-read below then faithfully writes that
		//	old size back into dwWidth/dwHeight, and the targets follow. The
		//	symptom of getting this wrong is that vid_restart does not stick.
		//	DX11 needs no such care because DXGI's ResizeTarget drives the window
		//	from the swapchain rather than the other way round. Independent of
		//	dwWidth/dwHeight either way - reads psCurrentVidMode/g_screenmode.
		UpdateWindowProperties(m_hwnd);

		//	DR-3: the true realized client rect, read right after the window
		//	was actually resized/repositioned above - not SelectResolution's
		//	pre-resize target (new_w/new_h) - so a client size Windows quietly
		//	refused to grant shows up here instead of being masked by echoing
		//	the request back. n/a, not a false 0x0, if the handle is already
		//	invalid.
		RECT client_rc{};
		string64 client_extent;
		if (GetClientRect(hWnd, &client_rc))
			xr_sprintf(client_extent, sizeof(client_extent), "%dx%d",
			    int(client_rc.right - client_rc.left), int(client_rc.bottom - client_rc.top));
		else
			xr_sprintf(client_extent, sizeof(client_extent), "n/a");

		// dwWidth/dwHeight/fWidth_2/fHeight_2 alias Device's own fields, and
		// the bracket writes all four directly on success; on a refused/
		// failed recreate it leaves them untouched, so Target and Device's
		// dimensions stay in agreement either way with nothing left to
		// reconcile here.
		RecreateSwapchainBracket(new_w, new_h);

		string64 swapchain_extent;
		if (HWVK.swapchain_extent.width && HWVK.swapchain_extent.height)
			xr_sprintf(swapchain_extent, sizeof(swapchain_extent), "%ux%u",
			    HWVK.swapchain_extent.width, HWVK.swapchain_extent.height);
		else
			xr_sprintf(swapchain_extent, sizeof(swapchain_extent), "n/a");

		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK reset: done, requested %ux%u, engine %ux%u, client %s, swapchain %s%s",
		    requested_w, requested_h, dwWidth, dwHeight, client_extent, swapchain_extent,
		    r5_render_scale(dwWidth, dwHeight) ? " - render-scale ACTIVE (upscaled to fill)" : "");
	}

	virtual void SetupStates() {}

	virtual void OnDeviceCreate(LPCSTR shName)
	{
		// The R4 sequence (dxRenderDeviceRender.cpp) minus gamma (no
		// gamma ramp yet) and the editor wire/selection shaders (they would be
		// the first ref_shader::create calls - deferred until the UI path
		// needs shaders and can prove them).
		RCache.OnDeviceCreate();
		g_ResourcesR5->OnDeviceCreate(shName);
		::Render->create();
		Device.Statistic->OnDeviceCreate();
		//	Shader bus: script render targets, pixel and compute passes and buffer lanes run on R5
		//	(r5_bus_targets.h, r5_bus_passes.h, r5_bus_buffers.h) and so do readbacks
		//	(r5_bus_readback.h), and masks (r5_bus_mask.h): the object masks draw into R32_SFLOAT
		//	targets through a blend factor, so a device that cannot blend into that format keeps
		//	enable_mask uncalled and scripts that ask (masks()) are told no. R5 has no MSAA, which the
		//	mask targets need off.
		ShaderBus::set_enable_targets(true);
		if (RenderTargetsVK.SupportsColorBlend(VK_FORMAT_R32_SFLOAT))
		{
			ShaderBus::enable_mask();
			ShaderBus::set_mask_msaa(false);
		}
		if (r5_bus_buffers_supported())
			ShaderBus::enable_buffers();
		//	enable_gpu_lanes is what advertises readbacks (set_readback) and lets a script register a
		//	compute pass. A pass that writes a buffer lane is refused per pass when the device has no
		//	storage texel buffers with atomics (r5_bus_buffers_gpu_supported, r5_bus_passes.cpp).
		ShaderBus::enable_gpu_lanes();
		ShaderBus::set_pass_slots(_min(CBackend::mtMaxPixelShaderTextures, CBackend::mtMaxComputeShaderTextures));
	}

	static void SelectResolution(HWND hWnd, u32& dwWidth, u32& dwHeight)
	{
		// mirrors dx10HW::selectResolution: windowed = client rect, else vid_mode
		if (psCurrentVidMode[0] && psCurrentVidMode[1])
		{
			dwWidth = psCurrentVidMode[0];
			dwHeight = psCurrentVidMode[1];
		}
		RECT rc;
		if ((!dwWidth || !dwHeight) && GetClientRect(hWnd, &rc))
		{
			dwWidth = u32(rc.right);
			dwHeight = u32(rc.bottom);
		}
		if (!dwWidth || !dwHeight)
		{
			dwWidth = 1280;
			dwHeight = 720;
		}
	}

	virtual void Create(HWND hWnd, u32& dwWidth, u32& dwHeight, float& fWidth_2, float& fHeight_2, bool)
	{
		m_hwnd = hWnd;
		//	New device and swapchain: start with no recreate backoff.
		RecreateGateClear();
		r5_fill_vid_mode_list();
		SelectResolution(hWnd, dwWidth, dwHeight);
		//	Window BEFORE the device, for the same reason Reset resizes the
		//	window before recreating the swapchain: the surface pins its extent
		//	to the window client area, so a swapchain created against the
		//	pre-styled boot window ignores everything SelectResolution chose.
		UpdateWindowProperties(m_hwnd);

		//	Validation is its OWN flag (-dxvalidate), not -dxdebug: tying them
		//	together means any run carrying diagnostics also carries the
		//	validation layers, which distort frame timings by roughly 10x.
		const BOOL validation = RenderDebug::ValidationEnabled();
		R_ASSERT(HWVK.CreateInstance(validation));
		//	Said loudly and unconditionally, because a timing read off a
		//	validation run is worthless and the log is the only way to know.
		if (validation)
			VkLog(ELogCategory::Validation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "VK: validation layers ACTIVE (-dxvalidate) - FRAME TIMINGS ARE NOT "
			    "REPRESENTATIVE, expect roughly 10x. Do not quote perf from this run.");
		else
			VkLog(ELogCategory::Validation, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK: validation layers off - timings are representative");
		R_ASSERT2(HWVK.CreateDevice(hWnd, dwWidth, dwHeight), "Vulkan device creation failed");
		R_ASSERT(FrameLoopVK.Create());
		//	16 MB per frame in flight. A single $Globals block is ~7.6 KB and a
		//	frame issues thousands of draws, so a slice sized for the menu runs
		//	dry mid-frame on a real level, and everything after the ring is
		//	exhausted silently loses its constants - including the UI, which draws
		//	last.
		R_ASSERT(ConstantRingVK.Create(16 * 1024 * 1024));
		//	5B: optional (null when multiDrawIndirect is absent or the
		//	allocation fails; Alloc() then returns nullptr and callers fall back
		//	to direct draws), so no R_ASSERT.
		IndirectRingVK.Create();
		R_ASSERT(TexturesVK.Init());

		// Same point in the sequence where dxRenderDeviceRender::Create does
		// it (dxRenderDeviceRender.cpp). OnDeviceCreate below loads
		// shaders.xr into it once the engine flips b_is_Ready.
		g_ResourcesR5 = xr_new<CResourceManager>();
		//	Fresh device (first boot, or after DestroyHW's stop_and_wait on a
		//	full vid_restart cycle) - admission defaults open on process
		//	start, but DestroyHW leaves it closed, so a device recreated
		//	after a full teardown needs this to admit its first texture load
		//	at all. See vkSH_Texture.h.
		r5_texture_tasks_resume();
		r5_vk_residency_resume(); // same bracket, own task pool - defaults open, explicit for symmetry

		//	The extent the swapchain actually got, exactly as Reset re-reads it.
		//	In borderless the window is monitor-sized, so a sub-native vid_mode
		//	would otherwise leave Device/targets/UI below the swapchain and the
		//	menu would draw magnified and cropped. That case is the render-scale
		//	feature (r5_render_scale above): the engine is ALLOWED to stay below
		//	the swapchain in borderless, and the frame is upscaled to fill it.
		//	The re-read owns every other case - windowed, fullscreen, and a
		//	vid_mode the surface clamped.
		const bool scaled = r5_render_scale(dwWidth, dwHeight);
		if (!scaled && HWVK.swapchain_extent.width && HWVK.swapchain_extent.height)
		{
			dwWidth = HWVK.swapchain_extent.width;
			dwHeight = HWVK.swapchain_extent.height;
		}
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK create: engine %ux%u, swapchain %ux%u%s",
		    dwWidth, dwHeight, HWVK.swapchain_extent.width, HWVK.swapchain_extent.height,
		    scaled ? " - render-scale ACTIVE (upscaled to fill)" : "");
		fWidth_2 = float(dwWidth / 2);
		fHeight_2 = float(dwHeight / 2);
		r5_publish_device_size(dwWidth, dwHeight);

		// needs the physical device (vendor id) and the mounted VFS
		r5_setup_shader_options();
		//	The three boot selftests are heavy (DXC, %TEMP% cache files, a real
		//	pipeline build): their own opt-in flag, not a side effect of -dxdebug.
		if (Core.ParamsData.test(ECoreParams::vkselftest))
		{
			r5_shader_selftest();
			r5_reflection_selftest();
			r5_pipeline_selftest();
		}
	}

	virtual void SetupGPU(BOOL, BOOL, BOOL) {}
	virtual void overdrawBegin() {}
	virtual void overdrawEnd() {}

	virtual void DeferredLoad(BOOL E) { g_ResourcesR5->DeferredLoad(E); }
	virtual void ResourcesDeferredUpload()
	{
		g_ResourcesR5->DeferredUpload();
		// Closes the prefetch stage CRender::models_Prefetch opened
		// (IGame_Persistent::Prefetch ends with this call); a no-op for the
		// level's own pass. See vkSH_Texture.h.
		r5_texture_prefetch_stage(false);
	}
	virtual void ResourcesDeferredUnload() { g_ResourcesR5->DeferredUnload(); }
	virtual void ResourcesGetMemoryUsage(u32& m_base, u32& c_base, u32& m_lmaps, u32& c_lmaps)
	{
		m_base = c_base = m_lmaps = c_lmaps = 0;
		if (g_ResourcesR5)
			g_ResourcesR5->_GetMemoryUsage(m_base, c_base, m_lmaps, c_lmaps);
	}
	virtual void ResourcesDestroyNecessaryTextures() { g_ResourcesR5->DestroyNecessaryTextures(); }
	virtual void ResourcesStoreNecessaryTextures() { g_ResourcesR5->StoreNecessaryTextures(); }
	virtual void ResourcesDumpMemoryUsage() { g_ResourcesR5->_DumpMemoryUsage(); }
	virtual void ResourcesPrefetchCreateTexture(LPCSTR name)
	{
		CTexture* texture = g_ResourcesR5->_CreateTexture(name);
		if (!texture)
			return;
		r5_texture_prefetch_pin(texture);
		// Initial folder/config prefetch runs with DeferredLoad(TRUE) and is
		// loaded by the later bulk DeferredUpload pass. Outside that bracket,
		// match R4's synchronous prefetch load; the pin owns the texture.
		if (Device.b_is_Ready && !g_ResourcesR5->bDeferredLoad)
			texture->Load();
	}

	//	CTheoraSurface asks this to decide whether to convert YUV to RGB on the
	//	CPU (xrTheora_Surface.cpp). Answering false makes it convert while
	//	UpdateShaderName still routes .ogm to hud\movie whose PS is yuv2rgb -
	//	two conversions, which saturates green and leaves the real image as a
	//	faint ghost. The D3D path answers true for anything SM2.0+; R5 compiles
	//	the same shader, so it is true here by construction.
	virtual bool HWSupportsShaderYUV2RGB() { return true; }
	virtual DeviceState GetDeviceState() { return dsOK; }
	virtual BOOL GetForceGPU_REF() { return FALSE; }
	virtual u32 GetCacheStatPolys() { return RCache.stat.polys; }

	//	Clear colour lives here rather than at End() because it is the load op of
	//	the rendering scope BeginFrame opens, not a command issued later.
	//
	//	Black, matching the clear the D3D path issues at the top of
	//	load_draw_internal (dxApplicationRender.cpp). It must stay black: the
	//	transparent part of the loading-screen progress bar blends against it, so
	//	any tint shows through. The draw counters, not the clear colour, answer
	//	the "did anything submit" question.
	static constexpr float clear_r = 0.f, clear_g = 0.f, clear_b = 0.f;

	bool IsFrameReady() const override { return FrameLoopVK.m_frame_valid; }

	virtual void Begin()
	{
		const bool dbg = RenderDebug::Enabled();
		FrameLoopVK.m_frame_valid = FALSE;
		//	Marks Begin()-entry. engine_gap only accumulates if End() left a
		//	FRESH exit timestamp behind (consumed immediately below) - two
		//	Begin()-entries with no intervening End() (broken pairing, e.g.
		//	device lost) find it already consumed and skip instead of
		//	charging a stale multi-frame delta. period is independent: it
		//	only needs a PRIOR Begin()-entry, regardless of End()'s pairing.
		const u64 t_begin_entry = r5_diag_qpc(dbg);
		if (s_rf_end_exit_fresh)
		{
			s_rf_engine_gap_ticks += t_begin_entry - s_rf_last_end_exit;
			if (RenderDebug::Enabled())
				FrameDistVK.engine_gap.Record(t_begin_entry - s_rf_last_end_exit);
			++s_rf_engine_frames;
			s_rf_end_exit_fresh = false;	// consumed - a second Begin() before the next End() will not find this true
		}
		else
			++s_rf_engine_skips;	// first frame this session, or broken pairing
		if (s_rf_have_last_begin_entry)
		{
			s_rf_period_ticks += t_begin_entry - s_rf_last_begin_entry;
			if (RenderDebug::Enabled())
				FrameDistVK.period.Record(t_begin_entry - s_rf_last_begin_entry);
			++s_rf_period_frames;
		}
		s_rf_last_begin_entry = t_begin_entry;
		s_rf_have_last_begin_entry = true;
		//	Not yet true this frame - only set at the tail below, which an
		//	early return (minimized/unrecoverable swapchain) never reaches.
		//	Must be cleared here, not left at last frame's value: End()
		//	must never charge THIS frame's seqrender_span against a stale
		//	begin_exit several skipped frames back.
		s_rf_begin_ok_this_frame = false;

		//	Presentation-suppression latch: R4's own guard ahead of Present()
		//	(dxRenderDeviceRender.cpp: "if (!IsSVPFrame() && !isCamReady)
		//	Present(...)"), inverted and moved up front - before BeginFrame
		//	chooses acquire-vs-offscreen - rather than at End()/Present() time:
		//	R5's frame loop has to know up front whether THIS frame targets
		//	the swapchain or the offscreen final-frame target, since that
		//	decision shapes the whole frame (BeginFrame either acquires or
		//	does not). Frame update/camera callbacks (CCameraManager::
		//	ApplyDevice) already ran before Begin(), so isCamReady already
		//	reflects this frame's IsSVPFrame() by the time this reads it;
		//	kept as a separate operand anyway to match R4's own guard exactly
		//	rather than assume that ordering can never change.
		const BOOL suppress_present = Device.m_SecondViewport.IsSVPFrame() || Device.m_SecondViewport.isCamReady;
		VkImageView offscreen_target = VK_NULL_HANDLE;
		if (suppress_present)
		{
			offscreen_target = RImplementation.Target ? RImplementation.Target->rt_frame : VK_NULL_HANDLE;
			if (VK_NULL_HANDLE == offscreen_target)
			{
				//	Suppression is mandatory here - presenting would show the
				//	scope/second-viewport camera frame the whole mechanism
				//	exists to hide. With no offscreen target to record into,
				//	the only safe choice is to skip this frame entirely -
				//	same as a minimized window - rather than fall back to
				//	acquiring/presenting the real swapchain.
				static u32 s_offscreen_missing_next = 0;
				if (r5_throttled(s_offscreen_missing_next, 5000))
					VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
					    "VK SVP: offscreen frame target unavailable, frame skipped rather than presenting the suppressed view");
				return;
			}
		}

		u64 t0 = r5_diag_qpc(dbg);
		bool began = FrameLoopVK.BeginFrame(clear_r, clear_g, clear_b, offscreen_target);
		s_rfb_ticks[RFB_BeginFrame] += r5_diag_qpc(dbg) - t0;
		if (!began)
		{
			// swapchain out of date (resize/minimize): run the same
			// recreate-and-resize bracket Reset() uses, so a live drag-resize
			// - which only ever reaches here, never Reset() - resizes the
			// G-buffer along with the swapchain instead of leaving it at the
			// old extent. Minimized or otherwise unrecreatable: the bracket
			// refuses and this frame is simply skipped - End() sees
			// m_frame_valid clear and does nothing.
			const u64 t1 = r5_diag_qpc(dbg);
			u32 w = 0, h = 0;
			SelectResolution(m_hwnd, w, h);
			//	Backed off after a failed recreate on a surface with pixels: skip
			//	the frame without touching anything. A minimized window falls
			//	through to the bracket's own cheap refusal, as before.
			if (m_recreate_retry_at && CPU::QPC() < m_recreate_retry_at && !IsIconic(m_hwnd))
			{
				s_rfb_ticks[RFB_Recreate] += r5_diag_qpc(dbg) - t1;
				return;
			}
			if (!RecreateSwapchainBracket(w, h, !!FrameLoopVK.m_recreate_swapchain_only))
			{
				if (m_recreate_had_pixels)
					RecreateGateArm();
				else
					RecreateGateClear();
				s_rfb_ticks[RFB_Recreate] += r5_diag_qpc(dbg) - t1;
				return;
			}
			//	RecreateSwapchainBracket deletes and reconstructs Target
			//	(g_ResourcesR5->reset_begin()/reset_end(), r5.cpp) - any view
			//	captured off the OLD Target, offscreen_target above included,
			//	is now a dangling handle into a retired VK_RenderTargets
			//	record. Re-fetch and re-validate against the NEW Target
			//	before the retry, exactly as the first attempt did.
			if (suppress_present)
			{
				offscreen_target = RImplementation.Target ? RImplementation.Target->rt_frame : VK_NULL_HANDLE;
				if (VK_NULL_HANDLE == offscreen_target)
				{
					static u32 s_offscreen_missing_retry_next = 0;
					if (r5_throttled(s_offscreen_missing_retry_next, 5000))
						VkLog(ELogCategory::Resource, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
						    "VK SVP: offscreen frame target unavailable after swapchain recreate, frame skipped");
					s_rfb_ticks[RFB_Recreate] += r5_diag_qpc(dbg) - t1;
					return;
				}
			}
			began = FrameLoopVK.BeginFrame(clear_r, clear_g, clear_b, offscreen_target);
			s_rfb_ticks[RFB_Recreate] += r5_diag_qpc(dbg) - t1;
			if (!began)
				return;
		}

		//	4B-HWOCC-2: apply the occlusion-query results of this frame slot's
		//	previous use (HWVK.OccqCollectSlot read them inside BeginFrame, right
		//	after the slot's timeline wait) to the lights' state, once. It lives
		//	here, not in vkHW.cpp, because applying needs CLight_R5. Reached only
		//	after BeginFrame returned TRUE, so a retried Begin never applies
		//	twice; with r__vk_light_occq 0 and nothing ever issued the whole call
		//	is one array read. Same (main) thread as CRender::Render and
		//	phase_occq: CRenderDevice::on_idle runs Begin -> seqRender -> End.
		RImplementation.occq_apply_harvest();

		// Hands this frame its own constant-ring slice. Has to come after
		// BeginFrame, not before: BeginFrame is what waits out this frame
		// slot's previous submit, and rewinding the cursor any earlier would
		// let this frame overwrite constants the GPU is still reading.
		t0 = r5_diag_qpc(dbg);
		ConstantRingVK.OnFrameBegin(FrameLoopVK.frame_index);
		IndirectRingVK.OnFrameBegin(FrameLoopVK.frame_index);
		s_rfb_ticks[RFB_Ring] += r5_diag_qpc(dbg) - t0;

		// R4 parity: dxRenderDeviceRender::Begin's RCache.OnFrameBegin() -
		// invalidates every raw RT/ZB/texture binding identity, zeroes
		// stat.r (the WHOLE struct - the overlay's dips/verts would
		// otherwise accumulate across every frame and wrap negative), and
		// under USE_VK grows/flushes the dynamic geometry rings the same way
		// the manual Vertex/Index.vk_frame_begin() calls this replaces used
		// to here directly. Same "after BeginFrame" requirement, same
		// reason.
		t0 = r5_diag_qpc(dbg);
		RCache.OnFrameBegin();
		s_rfb_ticks[RFB_RCacheBegin] += r5_diag_qpc(dbg) - t0;

		// Frees images and geometry buffers whose retire frame the timeline has
		// passed; cheap no-ops when nothing retired. RenderTargetsVK's own retired
		// list drains the same way, same reason: a target released mid-frame
		// (the shadow buckets ensure_spot_smap_size/ensure_point_smap_size now
		// repoint rather than destroy()+create()) must not be freed while the
		// still-recording frame command buffer already references it.
		t0 = r5_diag_qpc(dbg);
		TexturesVK.CollectGarbage();
		s_rfb_ticks[RFB_TexGC] += r5_diag_qpc(dbg) - t0;

		t0 = r5_diag_qpc(dbg);
		RenderTargetsVK.CollectGarbage();
		s_rfb_ticks[RFB_RtGC] += r5_diag_qpc(dbg) - t0;

		t0 = r5_diag_qpc(dbg);
		HWVK.CollectStaticBuffers();
		s_rfb_ticks[RFB_StaticBuf] += r5_diag_qpc(dbg) - t0;

		//	Publish/discard whatever vk_residency (manual mip demotion/promotion)
		//	candidates finished building since the last tick - MUST run before any
		//	texture descriptor assembly this frame (vkDraw.cpp's PrepareDrawVK/
		//	vk_submit_dispatch), the same ordering requirement CollectGarbage
		//	above has for retired images. An empty queue is one guarded size
		//	check.
		t0 = r5_diag_qpc(dbg);
		r5_vk_residency_tick();
		s_rfb_ticks[RFB_Residency] += r5_diag_qpc(dbg) - t0;

		//	Shader bus texture lanes: re-point each `$user$bus_<id>` alias at its
		//	lane texture's current surface before any draw samples it. After the
		//	residency tick (a published candidate may have replaced a surface) and
		//	after any reset bracket above (render targets may be new). Targets go
		//	first: a texture lane that points at a target created or resized this
		//	tick must see the new surface, not last frame's. Buffer lanes go before
		//	both (r5_bus_buffers.h: their fills and uploads are transfers recorded
		//	with no rendering scope open).
		r5_bus_readback_poll();
		r5_bus_buffers_update();
		r5_bus_targets_update();
		r5_bus_mask_update();
		r5_bus_passes_update();
		//	A pass compiled just now may sample mask targets that do not exist yet
		r5_bus_mask_refresh();
		//	Last of the bus updates: an alias of `$user$bus_engine_*` (a mask target or the scene
		//	scratch) is re-pointed only once the target it names has been created above, so it does
		//	not show last frame's surface (or none) for the frame the target first appears.
		r5_bus_textures_update();

		//	Marks Begin()'s tail - only reached on the path that actually
		//	completes Begin(). End()'s seqrender_span is measured against
		//	this timestamp.
		s_rf_begin_exit_tick = r5_diag_qpc(dbg);
		s_rf_begin_ok_this_frame = true;
		++s_rfb_frames;
	}

	virtual void Clear() {}

	virtual void End()
	{
		const bool dbg = RenderDebug::Enabled();
		//	Marks End()-entry: closes out THIS frame's seqrender_span
		//	(Begin-return to End-entry: seqRender.Process/CRender::Render +
		//	optional Statistic::Show) against Begin()'s own tail timestamp,
		//	IF Begin() reached it this frame - never against a stale one
		//	left over from a skipped frame.
		const u64 t_end_entry = r5_diag_qpc(dbg);
		if (s_rf_begin_ok_this_frame)
			s_rf_seqrender_ticks += t_end_entry - s_rf_begin_exit_tick;
		else
			++s_rf_seqrender_skips;

		// R4 parity: dxRenderDeviceRender::End's RCache.OnFrameEnd() - under
		// USE_VK this just invalidates the same raw binding identity table
		// OnFrameBegin() clears, so a shader/texture/RT pointer this frame
		// bound is never mistaken for still-bound next frame. Guarded on
		// m_frame_valid so it pairs with Begin()'s own OnFrameBegin() call,
		// which never ran this tick either when the frame was skipped
		// (minimized/out-of-date). Position otherwise mirrors R4: first
		// thing in End(), before any screenshot/grade/present work below.
		u64 t0 = r5_diag_qpc(dbg);
		if (FrameLoopVK.m_frame_valid)
			RCache.OnFrameEnd();
		s_rfe_ticks[RFE_RCacheEnd] += r5_diag_qpc(dbg) - t0;
		//	Vanilla caveat: stock 1.5.3 ships no scope_lense_fov, so
		//	CWeapon::UpdateSecondVP never calls SetSVPActive(true) and
		//	Device.m_SecondViewport.isActive never goes true - so
		//	RImplementation.m_svp_frame (latched once per frame at
		//	CRender::Render()'s frustum-build site) is never true either, and this
		//	fires zero times on a vanilla session. That absence, not a boot-time
		//	snapshot of isActive (which would only prove the state at frame 0, not
		//	for the session), is the inertness evidence. NOTE: an observed SVP
		//	frame proves only that IsSVPFrame() read true here - UpdateSecondVP()
		//	retains the PRIOR active state whenever its
		//	current-weapon/ownership/active-item guard fails, so this does not by
		//	itself prove the CURRENT weapon armed scope_lense_fov, only that some
		// weapon did at some point this session. Presentation suppression is
		// latched at Begin; this observation is diagnostic, not an EndFrame gate.
		if (RenderDebug::Enabled() && RImplementation.m_svp_frame && r5_report_once("VK SVP: frame observed"))
			VkLog(ELogCategory::Debug, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK SVP: an SVP frame reached End() this session (frameDelay %u) - "
			    "Begin()'s suppression latch should have diverted it to the offscreen "
			    "final-frame target and RenderToTarget(rtSVP) should have captured it "
			    "from there; its absence for a whole session is this config's "
			    "inertness proof.",
			    u32(Device.m_SecondViewport.GetSVPFrameDelay()));

		//	Pre-grade screenshot capture: recorded BEFORE
		//	r5_output_grade_apply() below, so what the mirror holds is the
		//	swapchain as of this point. This is the instance every
		//	screenshot path (ScreenshotImpl, TakeScreenshot,
		//	ScreenshotAsyncEnd) reads, the async one through the latch the
		//	call below freezes out of it in the same command buffer. Only
		//	recorded when r5_screenshot_mirror_wanted() says someone reads it.
		t0 = r5_diag_qpc(dbg);
		r5_screenshot_mirror_update_pregrade();
		r5_screenshot_mirror_latch_async();
		s_rfe_ticks[RFE_Mirror] += r5_diag_qpc(dbg) - t0;

		//	Shader bus readbacks of the back buffer, and of the script targets, their history and the
		//	buffer lanes at the frame's end (r5_bus_readback.h): the copies are recorded here, ahead of
		//	the grade, and stamped by r5_bus_readback_commit once the submit below has happened.
		r5_bus_readback_capture(ShaderBus::readback_backbuffer, nullptr);

		//	The post-UI gamma/brightness/contrast grading pass
		//	(r5_output_grade.cpp). Same frame position as the SVP diagnostic just
		//	above, called unconditionally in both modes: by this point Level.cpp's
		//	HUD().RenderUI() and device.cpp's console/stats/dialog draws have all
		//	already landed on this frame's active target, so this is the only
		//	point in the frame where the pass can cover the UI as well as the
		//	scene - r5_output_grade_apply() itself skips the presentation-only
		//	grade on a suppressed (offscreen) frame, see its own header comment.
		t0 = r5_diag_qpc(dbg);
		r5_output_grade_apply();
		s_rfe_ticks[RFE_Grade] += r5_diag_qpc(dbg) - t0;

		//	vk_stats snapshot point and cadence: retained so
		//	r5_vk_stats_end_frame below - the LAST call in End() - can see
		//	whether this frame actually reached the GPU.
		t0 = r5_diag_qpc(dbg);
		//	EndFrame clears m_offscreen_active; latch it first. A suppressed (SVP)
		//	frame submits but never refreshes the screenshot mirror, so it must
		//	neither invalidate the last presented mirror nor count against the
		//	pending-shot timeout. The bus readback needs no such mask: its capture
		//	already skips offscreen frames, so there is nothing for its commit to stamp.
		const BOOL was_offscreen = FrameLoopVK.m_offscreen_active;
		const BOOL submitted = FrameLoopVK.EndFrame();
		s_rfe_ticks[RFE_EndFrame] += r5_diag_qpc(dbg) - t0;
		const BOOL mirror_submitted = submitted && !was_offscreen;
		r5_screenshot_mirror_commit(mirror_submitted);
		r5_bus_readback_commit(submitted);
		r5_screenshot_mirror_collect_retired(false);
		r5_screenshot_service_pending(mirror_submitted);

		// Heartbeat: a pulse of what actually reached the GPU, so "nothing on
		// screen" can be told apart from "nothing submitted" without a debugger
		// attached.
		//
		// Throttled on the wall clock, NOT on a frame count. A frame-count pulse
		// stretches with the framerate: 600 frames is ten seconds at 60 fps but
		// well over a minute once validation is on, so the only pulse that
		// reaches the log is the menu's, which then reads as if it were in-game.
		static u32 frames = 0;
		static u32 prev_frames = 0;
		static u32 prev_draws = 0, prev_skipped = 0;
		static u32 next_pulse = 0;
		++frames;
		if (RenderDebug::Enabled() && r5_throttled(next_pulse, 10000))
		{
			const u32 span = frames - prev_frames;
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK frame %u: %u draws, %u skipped (last %u frames), %u pipelines, %u hits, ring %uK peak",
			    frames, DrawStatsVK.draws - prev_draws, DrawStatsVK.draws_skipped - prev_skipped, span,
			    u32(PipelineManagerVK.builds), u32(PipelineManagerVK.hits), u32(ConstantRingVK.cursor / 1024));
		r5_report_dump();
			VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK frame %u: UI flushes %u (%u empty, %u with no open scope) - a non-zero "
			    "no-scope count is the in-game UI drawing where nothing can land",
			    frames, DrawStatsVK.ui_flushes, DrawStatsVK.ui_empty_flushes,
			    DrawStatsVK.ui_flushes_no_scope);
			//	The CPU/GPU split. gpu_wait is time blocked in BeginFrame on the
			//	frame slot's previous submit; if it is most of the frame budget
			//	the CPU is already done and the cost is the GPU or the driver
			//	paging VRAM, and shaving draw calls will change nothing.
			if (FrameLoopVK.gpu_wait_frames)
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK frame %u: blocked on GPU %.1f ms/frame over %u frames "
				    "(the rest of the frame is CPU)",
				    frames, FrameLoopVK.gpu_wait_ms / float(FrameLoopVK.gpu_wait_frames),
				    FrameLoopVK.gpu_wait_frames);
			FrameLoopVK.gpu_wait_ms = 0.f;
			FrameLoopVK.gpu_wait_frames = 0;

			//	Per-frame detail stats, zeroed in Begin() above. The "reset" field
			//	exists to prove to a log reader that the reset path really ran,
			//	rather than leaving it to be inferred from whether the numbers look
			//	plausible.
			//
			//	The last field is the DECOMPRESSION queue, not a visible count.
			//	cache_task holds slots not yet unpacked, so it reads zero whenever
			//	the cache is warm - which is almost always. Labelling it "slots
			//	visible" would be self-contradictory next to a non-zero dip count
			//	and would mislead anyone comparing detail cost against the D3D
			//	path.
			{
				const bool have = RImplementation.has_details();
				VkLog(ELogCategory::Stats, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
				    "VK details: %u dips, %u verts | batch %u | %u slots awaiting unpack | reset yes",
				    RCache.stat.r.s_details.dips,
				    RCache.stat.r.s_details.verts,
				    have ? RImplementation.Details->hw_BatchSize : 0u,
				    have ? u32(RImplementation.Details->cache_task.size()) : 0u);
			}
			//	Failure sentinels + the validation-classification line they call
			//	through to. Full VUID census and per-pass cost table stay off the
			//	heartbeat (full_census = FALSE) - they print once unconditionally at
			//	shutdown instead, in DestroyHW below.
			r5_report_sentinels(FALSE);
			prev_frames = frames;
			prev_draws = DrawStatsVK.draws;
			prev_skipped = DrawStatsVK.draws_skipped;
		}

		//	vk_stats snapshot point and cadence: the LAST call
		//	in End(), after every screenshot/mirror/grade-capture commit above
		//	- unconditional, never gated on RenderDebug::Enabled() or `vk_stats on`.
		r5_vk_stats_end_frame(submitted);

		//	Marks End()-exit - the one timestamp the engine_gap measurement
		//	is defined against. Unconditional and unguarded: End() has no
		//	early return, so this always runs, every frame, keeping the
		//	next Begin()-entry's engine_gap pairing fresh.
		s_rf_last_end_exit = r5_diag_qpc(dbg);
		s_rf_end_exit_fresh = true;
		++s_rfe_frames;
		//	Per-frame distributions (vkDraw.h VK_FrameDistStats). Every frame,
		//	unlike the window means above: the whole bracket, this frame's
		//	Begin()-entry to this End()-exit (Begin() always stamps its entry,
		//	so s_rf_last_begin_entry is this frame's). engine_gap and period
		//	are recorded at the next Begin()-entry, where they are computed.
		if (RenderDebug::Enabled() && s_rf_have_last_begin_entry)
			FrameDistVK.seqrender.Record(s_rf_last_end_exit - s_rf_last_begin_entry);
		if (RenderDebug::Enabled() && r5_throttled(s_rf_next_report, 1000))
			r5_frame_bracket_report();
	}

	virtual void ClearTarget() {}
	//	Not stubs: CHudInitializer swaps Device.mView/mProject to the HUD pair
	//	and then routes them here (CHudInitializer.cpp). Left empty, the render
	//	cache keeps the world projection, and HUD geometry - which sits
	//	centimetres from the camera - falls outside the near plane and is clipped
	//	away entirely, so the weapon in hand draws nothing. Bodies match
	//	dxRenderDeviceRender.cpp.
	virtual void SetCacheXform(Fmatrix& mView, Fmatrix& mProject)
	{
		RCache.set_xform_view(mView);
		RCache.set_xform_project(mProject);
	}

	virtual void SetCacheXform_prev(Fmatrix& mView, Fmatrix& mProject)
	{
		RCache.set_xform_view_prev(mView);
		RCache.set_xform_project_prev(mProject);
	}
	//	Mirrors dxRenderDeviceRender::OnAssetsChanged verbatim - a metadata-only
	//	reload of the resource manager's texture *descriptions* (materials, not
	//	pixels). The VK image registry is untouched: no teardown, no payload
	//	reload, and the live VK handles stay valid across the rescan.
	virtual void OnAssetsChanged()
	{
		if (g_ResourcesR5)
		{
			g_ResourcesR5->m_textures_description.UnLoad();
			g_ResourcesR5->m_textures_description.Load();
		}
	}

	//	The base IRenderDeviceRender returns false from this without a word, so on
	//	R5 a "vid_monitor" pick only produced the engine's generic "live switch
	//	unavailable" line (xr_ioc_cmd.cpp) - indistinguishable from a transient
	//	refusal such as a minimised window. Override to say which of the two it
	//	is. Still returns false: CRenderDevice::ChangeOutputMonitor treats false
	//	as "nothing was changed" and unwinds its own ImGui/cursor/ReShade
	//	bracket, which is exactly right while no output swap happens, and the
	//	engine's -vid_monitor / vid_monitor-at-startup path still honours the
	//	pick on the next launch.
	//	Reporting per call, not once: the only way here is an operator typing the
	//	command or moving the UI slider, so the rate is the user's.
	virtual bool SwitchOutputMonitor(HMONITOR /*hTargetMon*/, HWND /*hWnd*/, u32 g_screenmode_,
	                                 u32& vidModeW, u32& vidModeH)
	{
		VkLog(ELogCategory::Presentation, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "vid_monitor: live monitor switching is unsupported on R5 - the pick is saved and "
		    "applies on the next launch. Current mode %ux%u, screenmode %u kept",
		    vidModeW, vidModeH, g_screenmode_);
		return false;
	}
};

//////////////////////////////////////////////////////////////////////////
// Factory products R5 implements itself. Every other row of the table below
// hands out the shared dx* implementation unchanged.

// No R5 application/stats render: dxRenderFactory::CreateApplicationRender /
// CreateStatsRender (dxRenderFactory.cpp, shared) always build
// dxApplicationRender / dxStatsRender, and both compile and work under USE_VK
// (dxApplicationRender.cpp's load_draw_internal has a USE_VK arm for the
// RT/clear it need not do itself; dxStatsRender.cpp's OutData1..4 are
// USE_VK-clean apart from one #if-guarded portal-debug block).

// CImGuiRenderR5: no official imgui_impl_vulkan exists in this tree (backends/
// only has dx9/dx10/dx11 - see the R4 counterpart, dxImGuiRender.cpp, which
// rides imgui_impl_dx11 directly). R4's mechanism doesn't port, so this reuses
// the mechanism dxUIRender.cpp already proves out on R5 instead: RCache's
// dynamic streams (R_DStreams.cpp) for geometry, a "hud\\default"-shaped
// ref_shader for the textured-quad pass, and RCache.set_Scissor for clipping -
// the same three calls dxUIRender::FlushPrimitive/SetScissor make for every
// other piece of 2D UI already on screen.
class CImGuiRenderR5 : public IImGuiRender
{
	// $user$-prefixed name: CTexture::Load skips the disk-load path for it,
	// which is what makes a CPU-built runtime texture legal here. ref_shader
	// keeps a second CTexture reference through the same registry entry once
	// hud\default resolves it by name, so surface_set here is what both see.
	ref_texture m_font_tex;
	ref_shader m_shader;
	ref_geom m_geom;

	// Atlas-generation stamp for EnsureFontResources() below. AddFont()/
	// ClearFonts() flip ImFontAtlas::TexReady false and, on the next
	// GetTexDataAsRGBA32(), reallocate TexPixelsRGBA32 at the new extent - the
	// pixel pointer plus width/height is therefore the atlas' own generation
	// counter, no separate one needed. TexID is compared too so a caller that
	// clears it (SetTexID(0), the convention
	// ImGui_ImplDX11_DestroyFontsTexture uses) also forces a rebuild here
	// instead of silently keeping the old atlas.
	int m_atlas_w = 0;
	int m_atlas_h = 0;
	const void* m_atlas_pixels = nullptr;

	// Caller textures for ImGui::Image(). The contract is set at
	// EnsureFontResources() below - io.Fonts->SetTexID((ImTextureID)
	// (intptr_t)&*m_font_tex) - so every ImTextureID in this backend,
	// including the font atlas' own, is a CTexture* cast through intptr_t.
	// A caller building an ImTextureID must therefore hand ImGui::Image()
	// the address of an already-loaded CTexture (a ref_texture's operator&,
	// e.g. `(ImTextureID)(intptr_t)&*some_ref_texture`) - the same registry
	// every other 2D UI texture resolves through, reached the same way
	// m_shader below reaches the font atlas: by name, via ref_shader::create.
	// Resolving by name rather than wrapping the VkImage directly keeps this
	// on the exact path every other shader element in this file uses, and lets
	// the resource manager's own refcount keep the texture alive for as long
	// as this cache remembers it.
	// Keyed by texture NAME, not CTexture* identity: a raw-pointer key would
	// return a stale shader if an unrelated CTexture were later allocated at a
	// freed texture's address, and would pin every entry forever with no way
	// to reason about it. The name is the resource manager's own stable
	// identity; ref_shader's refcount keeps the resolved texture alive while
	// cached.
	xr_unordered_map<shared_str, ref_shader> m_image_shaders;

	// Resolves an ImDrawCmd::TextureId to the ref_shader that binds it,
	// creating and caching one on first use. `tex` is trusted the same way
	// the font atlas' own CTexture* is - ImTextureID is a raw pointer
	// contract, not a validated handle, matching every stock imgui_impl_*
	// backend's TextureId dispatch.
	ref_shader& ResolveImageShader(CTexture* tex)
	{
		auto it = m_image_shaders.find(tex->cName);
		if (it != m_image_shaders.end())
			return it->second;
		ref_shader s;
		s.create("hud\\default", tex->cName.c_str());
		return m_image_shaders.emplace(tex->cName, s).first->second;
	}

	void EnsureFontResources()
	{
		ImGuiIO& io = ImGui::GetIO();
		unsigned char* pixels = nullptr;
		int w = 0, h = 0;
		io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);

		// Cheap in the common case: once TexReady is true,
		// GetTexDataAsRGBA32() above just returns the same cached
		// TexPixelsRGBA32 pointer every time (imgui_draw.cpp), so this whole
		// function costs one pointer/int/ID compare per frame until the
		// atlas actually changes - m_font_tex/m_atlas_* stay put and control
		// falls straight through to Render()'s caller.
		if (m_shader && m_font_tex && pixels == m_atlas_pixels && w == m_atlas_w && h == m_atlas_h &&
		    io.Fonts->TexID == (ImTextureID)(intptr_t)&*m_font_tex)
			return;

		const void* mips[1] = { pixels };
		VkImage img = TexturesVK.Create2D("$user$imgui_font", u32(w), u32(h), VK_FORMAT_R8G8B8A8_UNORM, 1, mips);
		if (VK_NULL_HANDLE == img)
		{
			static u32 s_next_report = 0;
			if (RenderDebug::Enabled() && r5_throttled(s_next_report, 1000))
				VkLog(ELogCategory::Resource, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
				    "VK ImGui: font atlas texture creation failed, ImGui will not draw");
			return;
		}

		const bool first_build = !m_font_tex;
		if (first_build)
			m_font_tex.create("$user$imgui_font");

		// Create2D() above hands back img holding its own creation ref
		// (refs=1, vkTexture.h's Record default) - the same convention every
		// other Create2D call site in this codebase follows (r5_fluid.cpp's
		// fluid_ensure_jitter, r5_rendertarget.cpp's material-atlas/jitter
		// rebuilds). surface_set() (vkSH_Texture.cpp) AddRefs img to 2 for the
		// CTexture that is about to own it, then Releases the previous pSurface
		// (the atlas' outgoing VkImage, or VK_NULL_HANDLE on first_build, which
		// Release() no-ops on) down by one. The explicit Release(img) right
		// after this drops img back to the single ref its new CTexture owner
		// holds, matching those other sites and letting the outgoing image's own
		// matching Release above actually reach 0 instead of leaking upward
		// every rebuild.
		//
		// A reference reaching 0 is what VK_TextureRegistry::Release() moves to
		// the retire list against the current submission timeline instead of
		// freeing immediately; CollectGarbage() - called once per frame from the
		// device render's Begin() above, right after vk_frame_begin - only frees
		// it once that timeline value has actually completed. That is this
		// codebase's deferred-destroy idiom for exactly this problem: a frame
		// still in flight against the previous atlas keeps sampling a live image
		// instead of one freed out from under it. Same create-new/release-old
		// shape as ImGui_ImplDX11_CreateFontsTexture/DestroyFontsTexture, minus
		// DX11's need for the app to call Invalidate/CreateDeviceObjects itself
		// - the pixel/extent/TexID check above notices the rebuild instead.
		m_font_tex->surface_set((ID3DBaseTexture*)img);
		TexturesVK.Release(img);
		io.Fonts->SetTexID((ImTextureID)(intptr_t)&*m_font_tex);
		m_atlas_pixels = pixels;
		m_atlas_w = w;
		m_atlas_h = h;

		// hud\default: the same textured-quad-plus-vertex-color shader every
		// other 2D UI element binds by name (HitMarker.cpp, UIDosimeter.cpp,
		// ...); already compiled and blended for alpha UI on R5, so nothing
		// ImGui-specific needs adding to gamedata/shaders. Only needed once:
		// ref_shader::create() resolves "$user$imgui_font" BY NAME through
		// the same resource-manager entry surface_set() above just updated
		// in place (see the class comment on m_image_shaders), so the
		// existing shader/geom pair sees the new VkImage on every later
		// rebuild with no further action here.
		if (first_build)
		{
			m_shader.create("hud\\default", "$user$imgui_font");
			m_geom.create(FVF::F_TL, RCache.Vertex.Buffer(), 0);
		}

		static u32 s_next_census = 0;
		if (RenderDebug::Enabled() && r5_throttled(s_next_census, 1000))
			VkLog(ELogCategory::Resource, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
			    "VK ImGui: font atlas %s (%dx%d)", first_build ? "created" : "rebuilt", w, h);
	}

public:
	virtual void Copy(IImGuiRender&) {}

	// Runs before ImGui::NewFrame()/widget code this frame (imgui_base.cpp's
	// ide::OnFrame calls m_render->Frame() first), so a mid-session AddFont*
	// call rebuilds the atlas' CPU pixels here in time for this frame's
	// widgets to see correct glyph metrics. This only forces the CPU-side
	// rebuild (GetTexDataAsRGBA32 -> ImFontAtlas::Build() when !TexReady,
	// imgui_draw.cpp); EnsureFontResources() below - called every frame from
	// Render(), after ImGui::Render() has produced draw data - is what
	// notices the resulting pixel/extent/TexID change and does the actual
	// GPU texture recreate + rebind.
	virtual void Frame()
	{
		ImGuiIO& io = ImGui::GetIO();
		if (!io.Fonts->IsBuilt())
		{
			unsigned char* pixels = nullptr;
			int w = 0, h = 0;
			io.Fonts->GetTexDataAsRGBA32(&pixels, &w, &h);
		}
	}

	// Every stock ImGui widget - including filled rects, which sample the
	// atlas' baked-in white texel - draws through the font atlas.
	// ImGui::Image() with a caller-supplied texture switches shaders for
	// just that ImDrawCmd via ResolveImageShader() above, then Render()
	// switches back for the next command whose TextureId reverts to the
	// font atlas - see ResolveImageShader's own comment for the
	// ImTextureID == CTexture* contract this depends on.
	virtual void Render(ImDrawData* data)
	{
		if (!data || !data->Valid || 0 == data->CmdListsCount)
			return;

		EnsureFontResources();
		if (!m_shader || !m_geom)
			return;

		RCache.set_Shader(m_shader);
		const ImTextureID font_id = (ImTextureID)(intptr_t)&*m_font_tex;
		ImTextureID bound_id = font_id;

		const ImVec2 clip_off = data->DisplayPos;

		for (int n = 0; n < data->CmdListsCount; ++n)
		{
			const ImDrawList* cmd_list = data->CmdLists[n];
			const u32 vtx_count = u32(cmd_list->VtxBuffer.Size);
			const u32 idx_count = u32(cmd_list->IdxBuffer.Size);
			if (0 == vtx_count || 0 == idx_count)
				continue;

			u32 vOffset = 0;
			FVF::TL* verts = (FVF::TL*)RCache.Vertex.Lock(vtx_count, m_geom.stride(), vOffset);
			const ImDrawVert* src = cmd_list->VtxBuffer.Data;
			for (u32 i = 0; i < vtx_count; ++i)
			{
				// ImGui packs col R,G,B,A byte order (an ABGR u32 on a
				// little-endian host); FVF::TL::color is D3DCOLOR (ARGB) -
				// swap R/B, same conversion every stock imgui_impl_dx9/dx11
				// backend applies (imgui_impl_dx9.cpp: IMGUI_COL_TO_DX9_ARGB).
				const u32 c = src[i].col;
				const u32 argb = (c & 0xFF00FF00) | ((c & 0xFF0000) >> 16) | ((c & 0xFF) << 16);
				verts[i].set(src[i].pos.x, src[i].pos.y, argb, src[i].uv.x, src[i].uv.y);
			}
			RCache.Vertex.Unlock(vtx_count, m_geom.stride());

			u32 iOffset = 0;
			u16* idx = RCache.Index.Lock(idx_count, iOffset);
			CopyMemory(idx, cmd_list->IdxBuffer.Data, idx_count * sizeof(ImDrawIdx));
			RCache.Index.Unlock(idx_count);

			RCache.set_Geometry(m_geom);

			for (int c = 0; c < cmd_list->CmdBuffer.Size; ++c)
			{
				const ImDrawCmd& cmd = cmd_list->CmdBuffer[c];
				if (cmd.UserCallback)
				{
					if (cmd.UserCallback == ImDrawCallback_ResetRenderState)
					{
						RCache.set_Shader(m_shader);
						bound_id = font_id;
					}
					else
						cmd.UserCallback(cmd_list, &cmd);
					continue;
				}
				// Bind the caller's texture for this one command if it differs
				// from whatever is currently bound, then fall through to the
				// same scissor/draw path every command uses - the font atlas is
				// just the common case where TextureId never changes across a
				// whole cmd_list.
				if (cmd.TextureId && cmd.TextureId != bound_id)
				{
					RCache.set_Shader(ResolveImageShader((CTexture*)(intptr_t)cmd.TextureId));
					bound_id = cmd.TextureId;
				}
				// ClipRect arrives in the same DisplayPos-relative pixel
				// space set_Scissor's device-pixel contract expects (see
				// vkDraw.cpp's scissor comment) once DisplayPos is
				// subtracted - single-viewport ImGui here always has
				// DisplayPos == (0,0), but the subtraction is free and keeps
				// this correct if that ever changes.
				//
				// Clamp to the display BEFORE floor/ceil, same as every stock
				// imgui_impl_* backend's clip_min/clip_max clamp: a window
				// dragged partially off the top/left edge, or a tooltip
				// opened near a screen corner, hands back a ClipRect with a
				// negative min. R5's other two scissor producers both clamp
				// before reaching set_Scissor (ui_core::PushScissor's
				// intersection against the UI_BASE rect; r5_light_scissor's
				// explicit [0,W]/[0,H] clamp), so this call needs its own.
				const float clip_x1 = _max(cmd.ClipRect.x - clip_off.x, 0.0f);
				const float clip_y1 = _max(cmd.ClipRect.y - clip_off.y, 0.0f);
				const float clip_x2 = _min(cmd.ClipRect.z - clip_off.x, data->DisplaySize.x);
				const float clip_y2 = _min(cmd.ClipRect.w - clip_off.y, data->DisplaySize.y);
				if (clip_x2 <= clip_x1 || clip_y2 <= clip_y1)
					continue;
				Irect scissor;
				scissor.set(iFloor(clip_x1), iFloor(clip_y1), iCeil(clip_x2), iCeil(clip_y2));
				if (scissor.x2 <= scissor.x1 || scissor.y2 <= scissor.y1)
					continue;

				RCache.set_Scissor(&scissor, "imgui");
				RCache.Render(D3DPT_TRIANGLELIST, vOffset, 0, vtx_count, iOffset + cmd.IdxOffset,
				              cmd.ElemCount / 3);
			}
		}

		RCache.set_Scissor(nullptr, "imgui(end)");
	}

	virtual void OnDeviceCreate(ImGuiContext* context) { ImGui::SetCurrentContext(context); }
	// m_font_tex/m_shader/m_geom teardown rides their ref_* destructors
	// (CImGuiRenderR5 dtor via R5_FACTORY_IMPL's xr_delete): CTexture::Unload
	// releases the VkImage through the texture registry regardless of which
	// owner triggers it.
	virtual void OnDeviceDestroy() {}

	// No-ops verified, not assumed: R5's Reset(HWND, ...) (this file, the
	// CRenderDeviceRender::Reset override above) recreates the swapchain and
	// every screen-sized render target (RecreateSwapchain,
	// g_ResourcesR5->reset_begin/reset_end) but never touches TexturesVK,
	// PipelineManagerVK or HWVK.device itself - those only get torn down by
	// DestroyHW(), the full-shutdown path, which runs through
	// OnDeviceDestroy() above (dtor-driven) first. So the font atlas'
	// VkImage, its "hud\default" shader/pipeline and m_geom all survive a
	// device reset unchanged; the same per-frame check in
	// EnsureFontResources() that already handles a live AddFont()/
	// ClearFonts() rebuild would also catch a reset-triggered one if a
	// future change ever made one necessary. Contrast dxImGuiRender.cpp's
	// DX11 backend, which does call
	// InvalidateDeviceObjects()/CreateDeviceObjects() here - DX11's swapchain
	// resize is where that backend's device objects can actually go away;
	// R5/Vulkan's doesn't.
	virtual void OnDeviceResetBegin() {}
	virtual void OnDeviceResetEnd() {}
};

//////////////////////////////////////////////////////////////////////////
// dxRenderFactory: R5's definitions of the concrete factory the engine calls

dxRenderFactory RenderFactoryImpl;

#define R5_FACTORY_IMPL(Class, R5Class)                                    \
	I##Class* dxRenderFactory::Create##Class() { return xr_new<R5Class>(); } \
	void dxRenderFactory::Destroy##Class(I##Class* pObject)                  \
	{                                                                        \
		R5Class* p = static_cast<R5Class*>(pObject);                        \
		xr_delete(p);                                                        \
	}

R5_FACTORY_IMPL(UISequenceVideoItem, dxUISequenceVideoItem)
R5_FACTORY_IMPL(UIShader, dxUIShader)
R5_FACTORY_IMPL(StatGraphRender, dxStatGraphRender)
R5_FACTORY_IMPL(ConsoleRender, dxConsoleRender)
R5_FACTORY_IMPL(RenderDeviceRender, CRenderDeviceRenderR5)
R5_FACTORY_IMPL(ApplicationRender, dxApplicationRender)
R5_FACTORY_IMPL(WallMarkArray, dxWallMarkArray)
R5_FACTORY_IMPL(StatsRender, dxStatsRender)
R5_FACTORY_IMPL(FlareRender, dxFlareRender)
R5_FACTORY_IMPL(ThunderboltRender, dxThunderboltRender)
R5_FACTORY_IMPL(ThunderboltDescRender, dxThunderboltDescRender)
R5_FACTORY_IMPL(RainRender, dxRainRender)
R5_FACTORY_IMPL(LensFlareRender, dxLensFlareRender)
R5_FACTORY_IMPL(ImGuiRender, CImGuiRenderR5)
R5_FACTORY_IMPL(EnvironmentRender, dxEnvironmentRender)
R5_FACTORY_IMPL(EnvDescriptorMixerRender, dxEnvDescriptorMixerRender)
R5_FACTORY_IMPL(EnvDescriptorRender, dxEnvDescriptorRender)
R5_FACTORY_IMPL(FontRender, dxFontRender)

//////////////////////////////////////////////////////////////////////////
// globals wired by DllMainXrRenderR5

IRender_interface& RImplementationR5 = RImplementation;
// the shared implementation's own global (dxUIRender.cpp)
IUIRender& UIRenderImplR5 = UIRenderImpl;
IDebugRender& DebugRenderImplR5 = g_r5DebugRender;
CDUInterface& DUImplR5 = g_r5DUInterface;
