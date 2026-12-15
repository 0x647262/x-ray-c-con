#include "stdafx.h"
#include "r4.h"
#include "../xrRender/fbasicvisual.h"
#include "../../xrEngine/xr_object.h"
#include "../../xrEngine/CustomHUD.h"
#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/environment.h"
#include "../xrRender/SkeletonCustom.h"
#include "../xrRender/LightTrack.h"
#include "../xrRender/dxRenderDeviceRender.h"
#include "../xrRender/dxWallMarkArray.h"
#include "../xrRender/dxUIShader.h"
#include "../xrRender/RenderDebug.h"

#include "../xrRenderDX10/3DFluid/dx103DFluidManager.h"
#include "../xrRenderDX10/dx10GpuTimeline.h"
#include "../xrRender/ShaderResourceTraits.h"

#include "../../xrCore/profiler.h"
#include "../../xrCore/ShaderSourceCRC.h"

#include "D3DX10Core.h"

#include "NGXWrapper.h"
#include "FSR3Wrapper.h"
#include "sl.h"
#include "sl_reflex.h"

CRender RImplementation;

//////////////////////////////////////////////////////////////////////////
class CGlow : public IRender_Glow
{
public:
	bool bActive;
public:
	CGlow() : bActive(false)
	{
	}

	virtual void set_active(bool b) { bActive = b; }
	virtual bool get_active() { return bActive; }

	virtual void set_position(const Fvector& P, const float eps = EPS_L)
	{
	}

	virtual void set_direction(const Fvector& D)
	{
	}

	virtual void set_radius(float R)
	{
	}

	virtual void set_texture(LPCSTR name)
	{
	}

	virtual void set_color(const Fcolor& C)
	{
	}

	virtual void set_color(float r, float g, float b)
	{
	}
};

float Halton_Seq(int index, int base)
{
    float f = 1, r = 0;
    while (index > 0) {
        f = f / base;
        r = r + f * (index % base);
        index = index / base;
    }
    return r;
}


bool CRender::is_sun()
{
	if (o.sunstatic) return FALSE;
	Fcolor sun_color = ((light*)Lights.sun_adapted._get())->color;
	return (ps_r2_ls_flags.test(R2FLAG_SUN) && (u_diffuse2s(sun_color.r, sun_color.g, sun_color.b) > EPS));
}

float r_dtex_range = 50.f;
//////////////////////////////////////////////////////////////////////////
ShaderElement* CRender::rimp_select_sh_dynamic(dxRender_Visual* pVisual, float cdist_sq)
{
	int id = SE_R2_SHADOW;
	if (CRender::PHASE_NORMAL == RImplementation.phase)
	{
		id = ((_sqrt(cdist_sq) - pVisual->vis.sphere.R) < r_dtex_range) ? SE_R2_NORMAL_HQ : SE_R2_NORMAL_LQ;
	}
	return pVisual->shader->E[id]._get();
}

//////////////////////////////////////////////////////////////////////////
ShaderElement* CRender::rimp_select_sh_static(dxRender_Visual* pVisual, float cdist_sq)
{
	int id = SE_R2_SHADOW;
	if (CRender::PHASE_NORMAL == RImplementation.phase)
	{
		if (pVisual->shader->E[0]->flags.isLandscape)
		{
			float sec_dist = _sqrt(cdist_sq) - pVisual->vis.sphere.R;
			id = (sec_dist < ps_ssfx_terrain_quality.x * 10) ? SE_R2_NORMAL_HQ : SE_R2_NORMAL_LQ;
			
			// Very low shader variation
			if (sec_dist > 240)
				id = 3;
		}
		else
		{
			id = ((_sqrt(cdist_sq) - pVisual->vis.sphere.R) < r_dtex_range) ? SE_R2_NORMAL_HQ : SE_R2_NORMAL_LQ;
		}
	}
	return pVisual->shader->E[id]._get();
}

static class cl_parallax : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		float h = ps_r2_df_parallax_h;
		RCache.set_c(C, h, -h / 2.f, 1.f / r_dtex_range, 1.f / r_dtex_range);
	}
} binder_parallax;

static class cl_LOD : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.LOD.set_LOD(C);
	}
} binder_LOD;

static class cl_pos_decompress_params : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		float VertTan = -1.0f * tanf(deg2rad(Device.fFOV / 2.0f));
		float HorzTan = - VertTan / Device.fASPECT;

		RCache.set_c(C, HorzTan, VertTan, (2.0f * HorzTan) / (float)Device.dwWidth,
		             (2.0f * VertTan) / (float)Device.dwHeight);
	}
} binder_pos_decompress_params;

static class cl_pos_decompress_params2 : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		RCache.set_c(C, (float)Device.dwWidth, (float)Device.dwHeight, 1.0f / (float)Device.dwWidth,
		             1.0f / (float)Device.dwHeight);
	}
} binder_pos_decompress_params2;

static class cl_water_intensity : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue = E.m_fWaterIntensity;
		RCache.set_c(C, fValue, fValue, fValue, 0);
	}
} binder_water_intensity;

#ifdef TREE_WIND_EFFECT
static class cl_tree_amplitude_intensity : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue = E.m_fTreeAmplitudeIntensity;
		RCache.set_c(C, fValue, fValue, fValue, 0);
	}
} binder_tree_amplitude_intensity;
#endif

static class cl_sun_shafts_intensity : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue = E.m_fSunShaftsIntensity;
		RCache.set_c(C, fValue, fValue, fValue, 0);
	}
} binder_sun_shafts_intensity;

static class cl_alpha_ref : public R_constant_setup
{
	virtual void setup(R_constant* C)
	{
		StateManager.BindAlphaRef(C);
	}
} binder_alpha_ref;

static class cl_meatchunks_stuff : public R_constant_setup
{
    virtual void setup(R_constant* C)
    {
        CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
        float fValue1 = E.m_fHemiVibrance;
		float fValue2 = E.m_fHemiContrast;
		float fValue3 = E.m_fWetSurfaces;

        RCache.set_c(C, fValue1, fValue2, fValue3, 0);
    }
} binder_meatchunks_stuff;


extern ENGINE_API BOOL r2_sun_static;
extern ENGINE_API BOOL r2_advanced_pp; //	advanced post process and effects
//////////////////////////////////////////////////////////////////////////
// Just two static storage
void CRender::create()
{
	Device.seqFrame.Add(this,REG_PRIORITY_HIGH + 0x12345678);

	Engine.External.SetSkinningMode();
	m_MSAASample = -1;
    o.volsize = 8;
	if (Core.ParamsData.test(ECoreParams::volumetric1)) o.volsize = 1;
    if (Core.ParamsData.test(ECoreParams::volumetric2)) o.volsize = 2;
    if (Core.ParamsData.test(ECoreParams::volumetric4)) o.volsize = 4;

	// hardware
	o.smapsize = 2048;
	o.mrt = (HW.Caps.raster.dwMRT_count >= 3);
	o.mrtmixdepth = (HW.Caps.raster.b_MRT_mixdepth);

	// Check for NULL render target support
	//	DX10 disabled
	//D3DFORMAT	nullrt	= (D3DFORMAT)MAKEFOURCC('N','U','L','L');
	//o.nullrt			= HW.support	(nullrt,			D3DRTYPE_SURFACE, D3DUSAGE_RENDERTARGET);
	o.nullrt = false;
	/*
	if (o.nullrt)		{
	Msg				("* NULLRT supported and used");
	};
	*/
	if (o.nullrt)
	{
		Msg("* NULLRT supported");

		//.	    _tzset			();
		//.		??? _strdate	( date, 128 );	???
		//.		??? if (date < 22-march-07)		
		if (0)
		{
			u32 device_id = HW.Caps.id_device;
			bool disable_nullrt = false;
			switch (device_id)
			{
			case 0x190:
			case 0x191:
			case 0x192:
			case 0x193:
			case 0x194:
			case 0x197:
			case 0x19D:
			case 0x19E:
				{
					disable_nullrt = true; //G80
					break;
				}
			case 0x400:
			case 0x401:
			case 0x402:
			case 0x403:
			case 0x404:
			case 0x405:
			case 0x40E:
			case 0x40F:
				{
					disable_nullrt = true; //G84
					break;
				}
			case 0x420:
			case 0x421:
			case 0x422:
			case 0x423:
			case 0x424:
			case 0x42D:
			case 0x42E:
			case 0x42F:
				{
					disable_nullrt = true; // G86
					break;
				}
			}
			if (disable_nullrt) o.nullrt = false;
		};
		if (o.nullrt) Msg("* ...and used");
	};


	// SMAP / DST
	o.HW_smap_FETCH4 = FALSE;
	//	DX10 disabled
	//o.HW_smap			= HW.support	(D3DFMT_D24X8,			D3DRTYPE_TEXTURE,D3DUSAGE_DEPTHSTENCIL);
	o.HW_smap = true;
	o.HW_smap_PCF = o.HW_smap;
	if (o.HW_smap)
	{
		//	For ATI it's much faster on DX10 to use D32F format
		if (HW.Caps.id_vendor == 0x1002)
			o.HW_smap_FORMAT = D3DFMT_D32F_LOCKABLE;
		else
			o.HW_smap_FORMAT = D3DFMT_D24X8;
		Msg("* HWDST/PCF supported and used");
	}

	//	DX10 disabled
	//o.fp16_filter		= HW.support	(D3DFMT_A16B16G16R16F,	D3DRTYPE_TEXTURE,D3DUSAGE_QUERY_FILTER);
	//o.fp16_blend		= HW.support	(D3DFMT_A16B16G16R16F,	D3DRTYPE_TEXTURE,D3DUSAGE_QUERY_POSTPIXELSHADER_BLENDING);
	o.fp16_filter = true;
	o.fp16_blend = true;

	// search for ATI formats
	if (!o.HW_smap && !Core.ParamsData.test(ECoreParams::nodf24))
	{
		o.HW_smap = HW.support((D3DFORMAT)(MAKEFOURCC('D', 'F', '2', '4')), D3DRTYPE_TEXTURE, D3DUSAGE_DEPTHSTENCIL);
		if (o.HW_smap)
		{
			o.HW_smap_FORMAT = MAKEFOURCC('D', 'F', '2', '4');
			o.HW_smap_PCF = FALSE;
			o.HW_smap_FETCH4 = TRUE;
		}
		Msg("* DF24/F4 supported and used [%X]", o.HW_smap_FORMAT);
	}

	// emulate ATI-R4xx series
	if (Core.ParamsData.test(ECoreParams::r4xx))
	{
		o.mrtmixdepth = FALSE;
		o.HW_smap = FALSE;
		o.HW_smap_PCF = FALSE;
		o.fp16_filter = FALSE;
		o.fp16_blend = FALSE;
	}

	VERIFY2(o.mrt && (HW.Caps.raster.dwInstructions>=256), "Hardware doesn't meet minimum feature-level");
	if (o.mrtmixdepth) o.albedo_wo = FALSE;
	else if (o.fp16_blend) o.albedo_wo = FALSE;
	else o.albedo_wo = TRUE;

	// nvstencil on NV40 and up
	o.nvstencil = FALSE;
	if (Core.ParamsData.test(ECoreParams::nonvs))
		o.nvstencil = FALSE;

	// nv-dbt
	//	DX10 disabled
	//o.nvdbt				= HW.support	((D3DFORMAT)MAKEFOURCC('N','V','D','B'), D3DRTYPE_SURFACE, 0);
	o.nvdbt = false;
	if (o.nvdbt) Msg("* NV-DBT supported and used");

	o.no_ram_textures = Core.ParamsData.test(ECoreParams::noramtex) ? TRUE : ps_r__common_flags.test(RFLAG_NO_RAM_TEXTURES);
	if (o.no_ram_textures)
		Msg("* Managed textures disabled");
	else
		Msg("* Managed textures enabled");

	// options (smap-pool-size)
	if (Core.ParamsData.test(ECoreParams::smap1536)) o.smapsize = 1536;
	if (Core.ParamsData.test(ECoreParams::smap2048)) o.smapsize = 2048;
	if (Core.ParamsData.test(ECoreParams::smap2560)) o.smapsize = 2560;
	if (Core.ParamsData.test(ECoreParams::smap3072)) o.smapsize = 3072;
	if (Core.ParamsData.test(ECoreParams::smap4096)) o.smapsize = 4096;

	// gloss
	char* g = strstr(Core.Params, "-gloss ");
	o.forcegloss = Core.ParamsData.test(ECoreParams::gloss);
	if (g)
	{
		o.forcegloss_v = float(atoi(g + xr_strlen("-gloss "))) / 255.f;
	}

	// options
	o.bug = Core.ParamsData.test(ECoreParams::bug);
	o.sunfilter = Core.ParamsData.test(ECoreParams::sunfilter);
	o.sunstatic = r2_sun_static;
	o.advancedpp = r2_advanced_pp;

	//	-dxdebug-gated MIRROR of R5's `VK permutation:` line (r5_stubs.cpp).
	//	Purpose: R5 pins these two rather than reading the globals, and its own
	//	probe reports `sunstatic pinned 0 vs engine global 0 (match)`. That
	//	proves R5's view, NOT R4's - and they are separate processes, so the
	//	only way to know the two renderers agree is to print R4's side too.
	//	It matters because `o.sunstatic` selects USE_R2_STATIC_SUN, which in
	//	the mounted common.h decides whether `xmaterial` is the constant 1/4 or
	//	L_material.w, and in the mounted deffer_tree_branch_aref_flat.ps
	//	additionally decides whether `ms` is overwritten by the baked static
	//	sun (`ms = I.tcdh.w`). Those are DIFFERENT G-buffer channel contracts,
	//	so a silent disagreement here changes what distant trees write and how
	//	the combine interprets it. Source (xr_ioc_cmd.cpp:709, 756-757) says
	//	both should resolve FALSE for renderer_r4/renderer_r5; this records
	//	that rather than assuming it.
	//
	//	Reads only pre-existing values, emits nothing on a default launch, and
	//	changes no state - permitted diagnostic under the R4-frozen contract.
	if (Core.ParamsData.test(ECoreParams::dxdebug))
		DxLog(ELogCategory::Control, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "R4 permutation: sunstatic %d, advancedpp %d (both read live from the engine globals) | "
		    "USE_R2_STATIC_SUN %s, so xmaterial resolves to %s",
		    int(!!o.sunstatic), int(!!o.advancedpp),
		    o.sunstatic ? "defined" : "NOT defined",
		    o.sunstatic ? "the constant 1/4" : "L_material.w");
	o.volumetricfog = ps_r2_ls_flags.test(R3FLAG_VOLUMETRIC_SMOKE);
	o.sjitter = Core.ParamsData.test(ECoreParams::sjitter);
	o.depth16 = Core.ParamsData.test(ECoreParams::depth16);
	o.noshadows = Core.ParamsData.test(ECoreParams::noshadows) || Core.ParamsData.test(ECoreParams::r4_dev);
	o.Tshadows = Core.ParamsData.test(ECoreParams::tsh);
	o.distortion_enabled = !Core.ParamsData.test(ECoreParams::nodistort);
	o.distortion = o.distortion_enabled;
	o.disasm = Core.ParamsData.test(ECoreParams::disasm);
	o.forceskinw = Core.ParamsData.test(ECoreParams::skinw);

	o.ssao_blur_on = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_BLUR) && (ps_r_ssao != 0);
	o.ssao_opt_data = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_OPT_DATA) && (ps_r_ssao != 0);
	o.ssao_half_data = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HALF_DATA) && o.ssao_opt_data && (ps_r_ssao != 0);
	o.ssao_hdao = ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HDAO) && (ps_r_ssao != 0);
	o.ssao_hbao = !o.ssao_hdao && ps_r2_ls_flags_ext.test(R2FLAGEXT_SSAO_HBAO) && (ps_r_ssao != 0);

	//	TODO: fix hbao shader to allow to perform per-subsample effect!
	o.hbao_vectorized = false;
	if (o.ssao_hbao)
	{
		if (HW.Caps.id_vendor == 0x1002)
			o.hbao_vectorized = true;
		o.ssao_opt_data = true;
	}

	if (o.ssao_hdao)
		o.ssao_opt_data = false;

	o.dx10_sm4_1 = ps_r2_ls_flags.test((u32)R3FLAG_USE_DX10_1);
	o.dx10_sm4_1 = o.dx10_sm4_1 && (HW.FeatureLevel >= D3D_FEATURE_LEVEL_10_1);

	// HDR10
	o.dx11_hdr10 = !!ps_r4_hdr10_on;

	//	MSAA option dependencies
	o.dx10_msaa = ps_r3_msaa && !o.dx11_hdr10;
	o.dx10_msaa_samples = o.dx11_hdr10 ? 1 : (1 << ps_r3_msaa);

	o.dx10_msaa_opt = ps_r2_ls_flags.test(R3FLAG_MSAA_OPT);
	o.dx10_msaa_opt = o.dx10_msaa_opt && o.dx10_msaa && (HW.FeatureLevel >= D3D_FEATURE_LEVEL_10_1)
		|| o.dx10_msaa && (HW.FeatureLevel >= D3D_FEATURE_LEVEL_11_0);

	//o.dx10_msaa_hybrid	= ps_r2_ls_flags.test(R3FLAG_MSAA_HYBRID);
	o.dx10_msaa_hybrid = ps_r2_ls_flags.test((u32)R3FLAG_USE_DX10_1);
	o.dx10_msaa_hybrid &= !o.dx10_msaa_opt && o.dx10_msaa && (HW.FeatureLevel >= D3D_FEATURE_LEVEL_10_1);

	//	Allow alpha test MSAA for DX10.0

	//o.dx10_msaa_alphatest= ps_r2_ls_flags.test((u32)R3FLAG_MSAA_ALPHATEST);
	//o.dx10_msaa_alphatest= o.dx10_msaa_alphatest && o.dx10_msaa;

	//o.dx10_msaa_alphatest_atoc= (o.dx10_msaa_alphatest && !o.dx10_msaa_opt && !o.dx10_msaa_hybrid);

	o.dx10_msaa_alphatest = 0;
	if (o.dx10_msaa)
	{
		if (o.dx10_msaa_opt || o.dx10_msaa_hybrid)
		{
			if (ps_r3_msaa_atest == 1)
				o.dx10_msaa_alphatest = MSAA_ATEST_DX10_1_ATOC;
			else if (ps_r3_msaa_atest == 2)
				o.dx10_msaa_alphatest = MSAA_ATEST_DX10_1_NATIVE;
		}
		else
		{
			if (ps_r3_msaa_atest)
				o.dx10_msaa_alphatest = MSAA_ATEST_DX10_0_ATOC;
		}
	}


	o.dx10_minmax_sm = ps_r3_minmax_sm;
	o.dx10_minmax_sm_screenarea_threshold = 1600 * 1200;

	o.dx11_enable_tessellation = HW.FeatureLevel >= D3D_FEATURE_LEVEL_11_0 && ps_r2_ls_flags_ext.test(
		R2FLAGEXT_ENABLE_TESSELLATION);

	if (o.dx10_minmax_sm == MMSM_AUTODETECT)
	{
		o.dx10_minmax_sm = MMSM_OFF;

		//	AMD device
		if (HW.Caps.id_vendor == 0x1002)
		{
			if (ps_r_sun_quality >= 3)
				o.dx10_minmax_sm = MMSM_AUTO;
			else if (ps_r_sun_shafts >= 2)
			{
				o.dx10_minmax_sm = MMSM_AUTODETECT;
				//	Check resolution in runtime in use_minmax_sm_this_frame
				o.dx10_minmax_sm_screenarea_threshold = 1600 * 1200;
			}
		}

		//	NVidia boards
		if (HW.Caps.id_vendor == 0x10DE)
		{
			if ((ps_r_sun_shafts >= 2))
			{
				o.dx10_minmax_sm = MMSM_AUTODETECT;
				//	Check resolution in runtime in use_minmax_sm_this_frame
				o.dx10_minmax_sm_screenarea_threshold = 1280 * 1024;
			}
		}
	}

	// Check if SSS shaders exist
	string_path fn;
	o.ssfx_core = FS.exist(fn, "$game_shaders$", "r3\\screenspace_common", ".h") ? 1 : 0;

    if (o.ssfx_core)
    {
        o.ssfx_rain = FS.exist(fn, "$game_shaders$", "r3\\effects_rain_splash", ".ps") ? 1 : 0;
        o.ssfx_blood = FS.exist(fn, "$game_shaders$", "r3\\effects_wallmark_blood", ".ps") ? 1 : 0;
        o.ssfx_branches = FS.exist(fn, "$game_shaders$", "r3\\deffer_tree_branch_aref_bump-hq", ".ps") ? 1 : 0;
        o.ssfx_hud_raindrops = FS.exist(fn, "$game_shaders$", "r3\\deffer_base_hud_bump", ".ps") ? 1 : 0;
        o.ssfx_ssr = FS.exist(fn, "$game_shaders$", "r3\\ssfx_ssr", ".ps") ? 1 : 0;
        o.ssfx_terrain = FS.exist(fn, "$game_shaders$", "r3\\deffer_terrain_high_flat_d", ".ps") ? 1 : 0;
        o.ssfx_volumetric = FS.exist(fn, "$game_shaders$", "r3\\ssfx_volumetric_blur", ".ps") ? 1 : 0;
        o.ssfx_water = FS.exist(fn, "$game_shaders$", "r3\\ssfx_water", ".ps") ? 1 : 0;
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
    }

	//	Routed to the dedicated *-r4-*.log and gated, per the operator's
	//	standing rule that renderer diagnostics must not reach the main log.
	//	These twenty lines were unconditional `Msg` before, so they printed on
	//	every DX launch whether or not anyone was capturing.
	//
	//	They are KEPT rather than deleted because this block is the only place
	//	R4's SSFX capability set is observable, and one of its fields is
	//	load-bearing for a live investigation: `ssfx_branches` is the gate in
	//	the shared Blender_tree.cpp (`oBlend.value && RImplementation.o
	//	.ssfx_branches`) that swaps a tree to the `tree_branch` variant, whose
	//	pixel shader hardcodes the flora G-buffer sentinel where the plain
	//	variant writes `ms = xmaterial`. R5 prints its own half of this census
	//	from r5_stubs.cpp, so the two are diffable.
	//
	//	Message text is unchanged line-for-line so any existing grep still
	//	matches; only the sink and the gate changed. Logging-only - no render
	//	state, resource, constant or draw-call semantics are touched, which is
	//	what the R4-frozen contract permits.
	if (Core.ParamsData.test(ECoreParams::dxdebug))
	{
		const ERendererLogVisibility vis = ERendererLogVisibility::DedicatedOnly;
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "Supports SSS UPDATE 24 - MT [ Release ]");
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS CORE INSTALLED %i", o.ssfx_core);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS HUD SHADER INSTALLED %i", o.ssfx_hud_raindrops);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS MOTION VECTORS SHADER INSTALLED %i", o.ssfx_motionvectors);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS RAIN SHADER INSTALLED %i", o.ssfx_rain);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS BLOOD SHADER INSTALLED %i", o.ssfx_blood);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS BRANCHES SHADER INSTALLED %i", o.ssfx_branches);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS SSR SHADER INSTALLED %i", o.ssfx_ssr);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS TERRAIN SHADER INSTALLED %i", o.ssfx_terrain);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS VOLUMETRIC SHADER INSTALLED %i", o.ssfx_volumetric);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS WATER SHADER INSTALLED %i", o.ssfx_water);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS ICE SHADER INSTALLED %i", o.ssfx_ice);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS AO SHADER INSTALLED %i", o.ssfx_ao);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS IL SHADER INSTALLED %i", o.ssfx_il);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS SSS SHADER INSTALLED %i", o.ssfx_sss);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS BLOOM SHADER INSTALLED %i", o.ssfx_bloom);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS FOG SHADER INSTALLED %i", o.ssfx_fog);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS GLASS SHADER INSTALLED %i", o.ssfx_glass);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS MOTION BLUR SHADER INSTALLED %i", o.ssfx_motionblur);
		DxLog(ELogCategory::Device, ELogSeverity::Info, vis, "SSS TAA SHADER INSTALLED %i", o.ssfx_taa);
	}

	//	VendorPolicy capture gate, R4's half. The vendor-driven shader options
	//	above all resolve silently: an Intel part, an AMD part whose console
	//	settings sit below the threshold, and an explicit r3_minmax_sm override
	//	all leave o.dx10_minmax_sm at OFF, and nothing in the log says which.
	//	Effective decisions plus their reason only - no raw caps dump.
	//	Once per process: create() runs once.
	//
	//	Named "vendor", NOT "caps": "caps" is already the device/swapchain lane
	//	on both sides - "R4 caps:" in CHW::CreateDevice (xrRenderDX10/dx10HW.cpp)
	//	and "VK caps:" in VK_HW::CreateSwapchain (xrRenderVK/vkHW.cpp), reporting
	//	vram, hdr, vsync, tearing and swapchain format. Those answer a different
	//	question, and the adapter identity this record would otherwise have to
	//	repeat already rides on "R4 context:" in that same dx10HW.cpp block.
	//
	//	The first four fields are the paired set: same names, same order as
	//	R5's "VK vendor:" line (r5_stubs.cpp) behind -vkdebug. The depth field
	//	after them is renderer-specific and named so: this is the SHADOW-MAP
	//	format, picked per vendor here, where R5 pins one device-verified
	//	depth-stencil format for the whole renderer instead.
	if (Core.ParamsData.test(ECoreParams::dxdebug))
	{
		const bool vendor_amd = (HW.Caps.id_vendor == 0x1002);
		const bool vendor_nvidia = (HW.Caps.id_vendor == 0x10DE);

		LPCSTR minmax_name = (MMSM_AUTO == o.dx10_minmax_sm)         ? "auto"
		                     : (MMSM_AUTODETECT == o.dx10_minmax_sm) ? "autodetect"
		                     : (MMSM_ON == o.dx10_minmax_sm)         ? "on"
		                                                             : "off";
		LPCSTR minmax_why;
		if (MMSM_AUTODETECT != ps_r3_minmax_sm)
			minmax_why = "forced by r3_minmax_sm, no vendor arm consulted";
		else if (!vendor_amd && !vendor_nvidia)
			minmax_why = "no vendor arm - neither AMD nor NVIDIA";
		else if (MMSM_AUTO == o.dx10_minmax_sm)
			minmax_why = "amd, r2_sun_quality>=3";
		else if (MMSM_AUTODETECT == o.dx10_minmax_sm)
			minmax_why = "r2_sunshafts_quality>=2, screen-area gated per frame";
		else
			minmax_why = "vendor arm present but console settings below threshold";

		DxLog(ELogCategory::Control, ELogSeverity::Info,
		    ERendererLogVisibility::DedicatedOnly,
		    "R4 vendor: vendor=%04X class=%s | minmax_sm=%s (%s) | hbao_vectorized=%d (%s)"
		    " | vendor_define=%s | r4_smap_fmt=%s (%s)",
		    u32(HW.Caps.id_vendor),
		    vendor_amd          ? "amd"
		    : vendor_nvidia     ? "nvidia"
		    : (0x8086 == HW.Caps.id_vendor) ? "intel"
		                                    : "other",
		    minmax_name, minmax_why,
		    o.hbao_vectorized ? 1 : 0,
		    !o.ssao_hbao          ? "hbao not requested"
		    : o.hbao_vectorized   ? "amd, per-subsample hbao path"
		                          : "hbao on, scalar path on this vendor",
		    vendor_amd ? "INT_RENDER_AMD" : vendor_nvidia ? "INT_RENDER_NVIDIA" : "none",
		    (D3DFMT_D32F_LOCKABLE == o.HW_smap_FORMAT) ? "D32F" : "D24X8",
		    (D3DFMT_D32F_LOCKABLE == o.HW_smap_FORMAT)
		        ? "amd, d32f sampling is faster on dx10+"
		        : "d24x8 - the dx11 default on this vendor");
	}

    for (int iter = 0; iter < 72; iter++)
    {
        Device.HaltonJittering[iter].x = (Halton_Seq(iter + 1, 2) - 0.5f);
        Device.HaltonJittering[iter].y = (Halton_Seq(iter + 1, 3) - 0.5f);
    }
    
    if (o.ssfx_core && o.dx10_msaa == 0)
    {
        g_SLWrapper.SL_Init();

        // Init Streamline features
        if (g_SLWrapper.SL_Available())
        {
            g_SLWrapper.SL_DLSS_Init();
            g_SLWrapper.SL_Reflex_Init();
        }

        // Init FSR
        g_FSR3Wrapper.InitFSR3();
    }
    else
    {
        if (o.dx10_msaa)
            Msg("! UPSCALING ERROR : Initialization failed. MSAA is enabled.");

        // Disable any upscaler & restore resolution
        ps_ssfx_upscaler = 0;

        Device.Real_Width = Device.Target_Width;
        Device.Real_Height = Device.Target_Height;
    }

	// constants
	CResourceManager* RM = dxRenderDeviceRender::Instance().Resources;
	RM->RegisterConstantSetup("parallax", &binder_parallax);
	RM->RegisterConstantSetup("water_intensity", &binder_water_intensity);
	RM->RegisterConstantSetup("sun_shafts_intensity", &binder_sun_shafts_intensity);
	RM->RegisterConstantSetup("m_AlphaRef", &binder_alpha_ref);
	RM->RegisterConstantSetup("pos_decompression_params", &binder_pos_decompress_params);
	RM->RegisterConstantSetup("pos_decompression_params2", &binder_pos_decompress_params2);
	RM->RegisterConstantSetup("triLOD", &binder_LOD);
	RM->RegisterConstantSetup("hmodel_stuff", &binder_meatchunks_stuff);

	c_lmaterial = "L_material";
	c_sbase = "s_base";

	m_bMakeAsyncSS = false;

	Target = xr_new<CRenderTarget>(); // Main target

	Models = xr_new<CModelPool>();
	PSLibrary.OnCreate();
	HWOCC.occq_create(occq_size);

	rmNormal();

	GMBase.initialize();
	FluidManager.Initialize(70, 70, 70);
	//	FluidManager.Initialize( 100, 100, 100 );
	FluidManager.SetScreenSize(Device.dwWidth, Device.dwHeight);

	Device.ModelDefferClear = xr_make_delegate(Models, &CModelPool::DeleteQueuedDeffer);
}

void CRender::destroy()
{
	m_bMakeAsyncSS = false;
	FluidManager.Destroy();
	GMBase.destroy();

	HWOCC.occq_destroy();
	xr_delete(Models);
	xr_delete(Target);
	gpu_timeline::destroy();
	PSLibrary.OnDestroy();
	Device.seqFrame.Remove(this);
	Device.ModelDefferClear = nullptr;
}

void CRender::reset_begin()
{
    //AVO: let's reload details while changed details options on vid_restart
    if (b_loaded && ((dm_current_size != dm_size) || (ps_r__Detail_density != ps_current_detail_density) || (
        ps_r__Detail_height != ps_current_detail_height)))
    {
        Details->Unload();
        xr_delete(Details);
    }
    //-AVO

    // Destroy Water & Terrain Shader ( vid_restart ) ( Only if level_Load is done )
    if (b_loaded)
    {
        if (RImplementation.o.ssfx_water)
            Target->s_ssfx_water.destroy();
        if (RImplementation.o.ssfx_terrain)
            Target->s_ssfx_terrain.destroy();
    }

	xr_delete(Target);
	HWOCC.occq_destroy();
}

void CRender::reset_end()
{
	HWOCC.occq_create(occq_size);

	Target = xr_new<CRenderTarget>();

	//AVO: let's reload details while changed details options on vid_restart
	if (b_loaded && ((dm_current_size != dm_size) || (ps_r__Detail_density != ps_current_detail_density) || (
		ps_r__Detail_height != ps_current_detail_height)))
	{
		Details = xr_new<CDetailManager>();
		Details->Load();
	}
	//-AVO

    // Re-Create Water & Terrain Shader ( vid_restart ) ( Only if level_Load is done )
    if (b_loaded)
    {
        if (RImplementation.o.ssfx_water)
            Target->s_ssfx_water.create("ssfx_water");
        if (RImplementation.o.ssfx_terrain)
            Target->s_ssfx_terrain.create(Target->b_ssfx_terrain, "ssfx_terrain_build");
    }

	FluidManager.SetScreenSize(Device.dwWidth, Device.dwHeight);

	// Set this flag true to skip the first render frame,
	// that some data is not ready in the first frame (for example device camera position)
	m_bFirstFrameAfterReset = true;
}

void CRender::OnFrame()
{
	PROF_EVENT("CRender::OnFrame()", PROF_CAT(Rendering));
	
	Models->DeleteQueue();

	if (details_reload_pending)
	{
		details_reload_pending = false;
		if (b_loaded)
			details_reload(Details);
	}

	//Lights Delete queue
	for (light* L : v_all_lights_dque)
		xr_delete(L);
	v_all_lights_dque.clear();

	// Cross-renderer visual accounting behind -dxdebug. Wall-clock throttled,
	// same four fields and field order as R5's copy (r5.cpp).
	//
	// The pair stops at "queued" on purpose. R5 continues with a static
	// buffer-pool census (HWVK.StaticBufferStats) that has no DirectX
	// counterpart at all - D3D11 visual buffers are refcounted per visual and
	// never pooled - and this line used to fill that slot with the literal
	// text "buffers n/a live, n/a retired | drain on". Placeholders under a
	// shared label read as measurements; R5 now names those fields as its own
	// instead, and R4 simply does not carry them.
	if (Core.ParamsData.test(ECoreParams::dxdebug))
	{
		static u32 logged = 0;
		if (logged + 1000 < Device.dwTimeGlobal)
		{
			logged = Device.dwTimeGlobal;
			u32 base, registered, pooled, queued;
			Models->visual_counts(base, registered, pooled, queued);
			DxLog(ELogCategory::Stats, ELogSeverity::Info,
			    ERendererLogVisibility::DedicatedOnly,
			    "R4 visuals: %u base, %u reg, %u pool, %u queued", base, registered, pooled, queued);
		}
	}

	if (Details)
		g_pGamePersistent->GrassBendersUpdateAnimations();

    g_pGamePersistent->ssfx_rain = RImplementation.o.ssfx_rain;
}

// Particles
void CRender::ExportParticles()
{
	Msg("Export particles with R4");
	PSLibrary.Reload();
	PSLibrary.Save2();
}

void CRender::ImportParticles()
{
	Msg("Import particles with R4");
	PSLibrary.OnDestroy();
	PSLibrary.Load2();
	PSLibrary.Save();
	PSLibrary.Reload();
}


// Implementation
IRender_ObjectSpecific* CRender::ros_create(IRenderable* parent) { return xr_new<CROS_impl>(); }
void CRender::ros_destroy(IRender_ObjectSpecific* & p) { xr_delete(p); }
IRenderVisual* CRender::model_Create(LPCSTR name, IReader* data) { return Models->Create(name, data); }
IRenderVisual* CRender::model_CreateChild(LPCSTR name, IReader* data) { return Models->CreateChild(name, data); }
IRenderVisual* CRender::model_Duplicate(IRenderVisual* V) { return Models->Instance_Duplicate((dxRender_Visual*)V); }

void CRender::model_Delete(IRenderVisual*& V, BOOL bDiscard)
{
	dxRender_Visual* pVisual = (dxRender_Visual*)V;
    if (Models)
	    Models->Delete(pVisual, bDiscard);
	V = 0;
}

void CRender::model_Delete_Deffered(IRenderVisual*& V)
{
	dxRender_Visual* pVisual = (dxRender_Visual*)V;
	Models->DeleteDeffered(pVisual);
	V = 0;
}

IRender_DetailModel* CRender::model_CreateDM(IReader* F)
{
	CDetail* D = xr_new<CDetail>();
	D->Load(F);
	return D;
}

void CRender::model_Delete(IRender_DetailModel* & F)
{
	if (F)
	{
		CDetail* D = (CDetail*)F;
		D->Unload();
		xr_delete(D);
		F = NULL;
	}
}

IRenderVisual* CRender::model_CreatePE(LPCSTR name)
{
	PS::CPEDef* SE = PSLibrary.FindPED(name);
	R_ASSERT3(SE, "Particle effect doesn't exist", name);
	return Models->CreatePE(SE);
}

IRenderVisual* CRender::model_CreateParticles(LPCSTR name)
{
	PS::CPEDef* SE = PSLibrary.FindPED(name);
	if (SE) return Models->CreatePE(SE);
	else
	{
		PS::CPGDef* SG = PSLibrary.FindPGD(name);
		R_ASSERT3(SG, "Particle effect or group doesn't exist", name);
		return Models->CreatePG(SG);
	}
}

void CRender::models_Prefetch() { Models->Prefetch(); }
void CRender::models_PrefetchOne(LPCSTR name, bool assert) { Models->Prefetch_One(name, assert); }
void CRender::models_Clear(BOOL b_complete) { Models->ClearPool(b_complete); }
bool CRender::models_Exists(LPCSTR name, bool no_prefetch) { return Models->Exists(name, no_prefetch); }

ref_shader CRender::getShader(int id)
{
	VERIFY(id<int(Shaders.size()));
	return Shaders[id];
}

IRender_Portal* CRender::getPortal(int id)
{
	VERIFY(id<int(Portals.size()));
	return Portals[id];
}

IRender_Sector* CRender::getSector(int id)
{
	if (id >= 0 && id < int(Sectors.size()))
		return Sectors[id];

	return NULL;
}

IRender_Sector* CRender::getSectorActive() { return pLastSector; }

IRenderVisual* CRender::getVisual(int id)
{
	VERIFY(id<int(Visuals.size()));
	return Visuals[id];
}

D3DVERTEXELEMENT9* CRender::getVB_Format(int id, BOOL _alt)
{
	if (_alt)
	{
		VERIFY(id<int(xDC.size()));
		return xDC[id].begin();
	}
	else
	{
		VERIFY(id<int(nDC.size()));
		return nDC[id].begin();
	}
}

ID3DVertexBuffer* CRender::getVB(int id, BOOL _alt)
{
	if (_alt)
	{
		VERIFY(id<int(xVB.size()));
		return xVB[id];
	}
	else
	{
		VERIFY(id<int(nVB.size()));
		return nVB[id];
	}
}

ID3DIndexBuffer* CRender::getIB(int id, BOOL _alt)
{
	if (_alt)
	{
		VERIFY(id<int(xIB.size()));
		return xIB[id];
	}
	else
	{
		VERIFY(id<int(nIB.size()));
		return nIB[id];
	}
}

FSlideWindowItem* CRender::getSWI(int id)
{
	VERIFY(id<int(SWIs.size()));
	return &SWIs[id];
}

IRender_Target* CRender::getTarget() { return Target; }

IRender_Light* CRender::light_create() { return Lights.Create(); }
IRender_Glow* CRender::glow_create() { return xr_new<CGlow>(); }

void CRender::flush() { RImplementation.GMBase.r_dsgraph_render_graph(0); }

BOOL CRender::occ_visible(vis_data& P) { return HOM.visible(P); }
BOOL CRender::occ_visible(sPoly& P) { return HOM.visible(P); }
BOOL CRender::occ_visible(Fbox& P) { return HOM.visible(P); }
//	-dxdebug R4 frame-time lane (skill://xray-measurement-discipline,
//	skill://xray-cpp-style telemetry conventions): pairs field-for-field
//	with R5's own "VK stats [frames A-B, N / M ms]: X ms/frame, ..."
//	record (vkDraw.cpp VkStatsFormat, fed by r5_vk_stats_end_frame) so the
//	two dedicated logs diff line-for-line. R4 previously emitted no
//	frame-time telemetry at all - the on-screen panel was the only signal
//	and it is never written to the log.
namespace
{
	//	Window bookkeeping mirrors VK_StatsWindow (vkDraw.cpp) exactly:
	//	first/last frame ordinal, frame count, and elapsed wall time read
	//	from the SAME clock VK's own window closes against
	//	(Device.dwTimeContinual - r5_vk_stats_end_frame reads it as
	//	`now_ms`), so both windows close on the same ~1s cadence against
	//	the same time source and "ms/frame" is the identical
	//	elapsed/frames ratio on both sides, not two different statistics
	//	sharing a label.
	//
	//	window_start_ts additionally pins Device.fTimeGlobal at window
	//	open, used only to slice the engine's OWN pre-existing raw
	//	frame-time ring (g_stats_lows_ts/g_stats_lows_ms, device.cpp) to
	//	this same window for the percentile tail below - no new per-frame
	//	timer is added here, this only reads what device.cpp already
	//	writes every frame regardless of -dxdebug. fTimeGlobal and
	//	dwTimeContinual are normally the same wall clock, but diverge
	//	under rsConstantFPS or a paused engine tick, where fTimeGlobal
	//	stops advancing in real time - the paired line and the tail line
	//	can then cover very slightly different spans; ordinary gameplay
	//	does not hit this.
	//
	//	Render-thread-only: dxRenderDeviceRender::End() is the sole
	//	caller, once per frame, matching r5_vk_stats_end_frame's own
	//	single-caller contract - no lock needed, same reason VK's window
	//	accumulation phase does not need one.
	struct SR4StatsWindow
	{
		u32 first_frame = 0, last_frame = 0, frames = 0;
		u32 window_start_ms = 0;
		float window_start_ts = 0.f;
	};
	SR4StatsWindow s_r4_stats_window;
	bool s_r4_stats_have_window = false;

	//	Nearest-rank percentile over an ascending-sorted ms buffer - the
	//	same formula device.cpp's stats_lows_compute uses for its own
	//	p50/p95/p99/p100, kept identical rather than reinvented so a
	//	percentile means the same thing everywhere in this engine.
	float r4_stats_percentile(const xr_vector<float>& sorted, u32 p)
	{
		const u32 n = u32(sorted.size());
		const u32 rank = _max(1u, (p * n + 99u) / 100u);
		return sorted[_min(rank - 1u, n - 1u)];
	}
}

//	Called once per frame from dxRenderDeviceRender::End(), gated at that
//	call site on Core.ParamsData.test(ECoreParams::dxdebug) - the flag is
//	never cached here, matching xray-cpp-style's runtime-gating rule: the
//	console can flip it any frame and the next call must see the change.
void r4_dxdebug_frame_stats()
{
	const u32 frame_id = Device.dwFrame;
	const u32 now_ms = Device.dwTimeContinual;

	if (!s_r4_stats_have_window)
	{
		//	First observed frame only primes the window, same as
		//	VkStatsPrimeWindow: primes with frame_id + 1 so first_frame
		//	names the ordinal of the first frame that WILL be counted,
		//	not this uncounted priming frame - otherwise the published
		//	[first_frame, last_frame] range spans one more frame ID than
		//	`frames` actually counts.
		s_r4_stats_window = SR4StatsWindow{};
		s_r4_stats_window.first_frame = frame_id + 1;
		s_r4_stats_window.last_frame = frame_id + 1;
		s_r4_stats_window.window_start_ms = now_ms;
		s_r4_stats_window.window_start_ts = Device.fTimeGlobal;
		s_r4_stats_have_window = true;
		return;
	}

	s_r4_stats_window.last_frame = frame_id;
	++s_r4_stats_window.frames;

	if (now_ms - s_r4_stats_window.window_start_ms < 1000) // unsigned, wraparound-safe
		return;

	const SR4StatsWindow w = s_r4_stats_window;
	const u32 elapsed_ms = now_ms - w.window_start_ms;
	//	Mean frame time computed exactly as VK computes its own: window
	//	wall-clock span over frame count - never an FPS average
	//	(xray-measurement-discipline's "frame time, never FPS" rule), and
	//	never an average of raw per-frame samples either, so this line and
	//	R5's "VK stats" line share the identical arithmetic, not just the
	//	identical label.
	const double ms_per_frame = w.frames ? double(elapsed_ms) / double(w.frames) : 0.0;

	DxLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "R4 stats [frames %u-%u, %u / %u ms]: %.2f ms/frame, gpu work n/a (no D3D11 timestamp-query "
	    "instrumentation), n/a submitted, n/a failed (D3D11's immediate-context Present() has no separate "
	    "queue-submit step to report the way vkQueueSubmit2 does, so it cannot be counted under this field "
	    "without overstating what DX can detect)",
	    w.first_frame, w.last_frame, w.frames, elapsed_ms, ms_per_frame);

	//	DX-specific tail, no VK counterpart: VK's own "VK stats" line has
	//	no whole-frame percentile field at all (its only p50/p95 fields
	//	cover the wait/acquire/submit/present EDGES, a different
	//	population). Built from the SAME window as the paired line above -
	//	g_stats_lows_ts/g_stats_lows_ms (device.cpp) are the engine's
	//	existing raw, pre-smoothing per-frame ring, sliced to this
	//	window's [window_start_ts, now) span, summed and averaged as TIMES
	//	per xray-measurement-discipline, never converted through an FPS
	//	average. No new timer: this only reads what device.cpp already
	//	writes every frame unconditionally.
	static xr_vector<float> s_window_samples; // reused, allocation-free after the first window
	s_window_samples.clear();
	for (u32 i = 0; i < g_stats_lows_count; ++i)
		if (g_stats_lows_ts[i] >= w.window_start_ts)
			s_window_samples.push_back(g_stats_lows_ms[i]);

	if (s_window_samples.empty())
		DxLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "R4 frame time (DX-specific tail, no VK counterpart, same window as R4 stats above): "
		    "n/a (no raw samples this window)");
	else
	{
		std::sort(s_window_samples.begin(), s_window_samples.end());
		const u32 n = u32(s_window_samples.size());
		double sum = 0.0;
		for (float v : s_window_samples)
			sum += v;
		const float mean_ms = float(sum / double(n));

		DxLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "R4 frame time (DX-specific tail, no VK counterpart, same window as R4 stats above, %u raw "
		    "samples): mean %.2f ms/frame, p50 %.2f, p95 %.2f, p99 %.2f, p100(worst) %.2f, min %.2f",
		    n, mean_ms, r4_stats_percentile(s_window_samples, 50), r4_stats_percentile(s_window_samples, 95),
		    r4_stats_percentile(s_window_samples, 99), r4_stats_percentile(s_window_samples, 100),
		    s_window_samples.front());
	}

	//	Component breakdown: emits R4's OWN pre-existing panel timers
	//	(Device.Statistic, Stats.h/Stats.cpp) rather than building new
	//	per-phase instrumentation. CStatTimer::FrameEnd (FTimer.cpp) is a
	//	0.99/0.01 IIR over roughly 100 frames, per
	//	xray-measurement-discipline's "rs_stats panel is not a measurement
	//	device" rule - labelled EMA-smoothed rather than presented as a
	//	per-window delta like VK's "VK smap"/"VK submit split" lanes,
	//	which this is NOT paired with.
	DxLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
	    "R4 phase (panel timers, EMA-smoothed ~100-frame time constant, DX-specific tail, no VK per-window "
	    "counterpart): RENDER %.2f ms | R_CALC %.2f ms | DT_VIS %.2f ms DT_RENDER %.2f ms DT_CACHE %.2f ms "
	    "(%u elements) | LIGHTS %.2f ms | SHADOW build %.2f ms render %.2f ms",
	    Device.Statistic->RenderTOTAL.result, Device.Statistic->RenderCALC.result,
	    Device.Statistic->RenderDUMP_DT_VIS.result, Device.Statistic->RenderDUMP_DT_Render.result,
	    Device.Statistic->RenderDUMP_DT_Cache.result, Device.Statistic->RenderDUMP_DT_Count,
	    Device.Statistic->RenderDUMP_Lights.result,
	    Device.Statistic->RenderDUMP_Scalc.result, Device.Statistic->RenderDUMP_Srender.result);

	//	Reset for the next window - frame_id + 1 mirrors VkStatsPrimeWindow's
	//	own "next frame starts the new window" semantics.
	s_r4_stats_window = SR4StatsWindow{};
	s_r4_stats_window.first_frame = frame_id + 1;
	s_r4_stats_window.last_frame = frame_id + 1;
	s_r4_stats_window.window_start_ms = now_ms;
	s_r4_stats_window.window_start_ts = Device.fTimeGlobal;
}



// demonized: add user defined rotation to wallmark
void CRender::add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* verts, float ttl, bool ignore_opt, bool random_rotation)
{
	add_StaticWallmark(S, P, s, T, verts, ttl, ignore_opt, random_rotation ? ::Random.randF(-20.f, 20.f) : 0.f);
}

void CRender::add_StaticWallmark(ref_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* verts, float ttl, bool ignore_opt, float rotation)
{
	if (T->suppress_wm) return;
	VERIFY2(_valid(P) && _valid(s) && T && verts && (s > EPS_L), "Invalid static wallmark params");
	Wallmarks->AddStaticWallmark(T, verts, P, &*S, s, ttl, ignore_opt, rotation);
}

void CRender::add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V, float ttl, bool ignore_opt, bool random_rotation)
{
	add_StaticWallmark(pArray, P, s, T, V, ttl, ignore_opt, random_rotation ? ::Random.randF(-20.f, 20.f) : 0.f);
}

void CRender::add_StaticWallmark(IWallMarkArray* pArray, const Fvector& P, float s, CDB::TRI* T, Fvector* V, float ttl, bool ignore_opt, float rotation)
{
	dxWallMarkArray* pWMA = (dxWallMarkArray*)pArray;
	ref_shader* pShader = pWMA->dxGenerateWallmark();
	if (pShader) add_StaticWallmark(*pShader, P, s, T, V, ttl, ignore_opt, rotation);
}

void CRender::add_StaticWallmark(const wm_shader& S, const Fvector& P, float s, CDB::TRI* T, Fvector* V)
{
	dxUIShader* pShader = (dxUIShader*)&*S;
	add_StaticWallmark(pShader->hShader, P, s, T, V, 0.0f, false, true);
}

void CRender::clear_static_wallmarks()
{
	Wallmarks->clear();
}

void CRender::add_SkeletonWallmark(intrusive_ptr<CSkeletonWallmark> wm)
{
	Wallmarks->AddSkeletonWallmark(std::move(wm));
}

void CRender::add_SkeletonWallmark(const Fmatrix* xf, CKinematics* obj, ref_shader& sh, const Fvector& start,
                                   const Fvector& dir, float size, float ttl, bool ignore_opt)
{
	Wallmarks->AddSkeletonWallmark(xf, obj, sh, start, dir, size, ttl, ignore_opt);
}

void CRender::add_SkeletonWallmark(const Fmatrix* xf, IKinematics* obj, IWallMarkArray* pArray, const Fvector& start,
                                   const Fvector& dir, float size, float ttl, bool ignore_opt)
{
	dxWallMarkArray* pWMA = (dxWallMarkArray *)pArray;
	ref_shader* pShader = pWMA->dxGenerateWallmark();
	if (pShader) add_SkeletonWallmark(xf, (CKinematics*)obj, *pShader, start, dir, size, ttl, ignore_opt);
}

void CRender::remove_SkeletonWallmarksFromObject(IKinematics* obj)
{
    Wallmarks->RemoveSkeletonWallmarksFromObject(static_cast<CKinematics*>(obj));
}

void CRender::update_Wallmarks()
{
    Wallmarks->UpdateWallmarks();
}

void CRender::add_Occluder(Fbox2& bb_screenspace)
{
	HOM.occlude(bb_screenspace);
}

void CRender::rmNear()
{
	IRender_Target* T = getTarget();
	D3D_VIEWPORT VP = {0, 0, (float)T->get_width(), (float)T->get_height(), 0, 0.02f};

	HW.pContext->RSSetViewports(1, &VP);
	//CHK_DX				(HW.pDevice->SetViewport(&VP));
}

void CRender::rmFar()
{
	IRender_Target* T = getTarget();
	D3D_VIEWPORT VP = {0, 0, (float)T->get_width(), (float)T->get_height(), 0.99999f, 1.f};

	HW.pContext->RSSetViewports(1, &VP);
	//CHK_DX				(HW.pDevice->SetViewport(&VP));
}

void CRender::rmNormal()
{
	IRender_Target* T = getTarget();
	D3D_VIEWPORT VP = {0, 0, (float)T->get_width(), (float)T->get_height(), 0, 1.f};

	HW.pContext->RSSetViewports(1, &VP);
	//CHK_DX				(HW.pDevice->SetViewport(&VP));
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
CRender::CRender()
	: m_bFirstFrameAfterReset(false)
{
	init_cacades();
}

CRender::~CRender()
{
	for (auto& it : SWIs) {
		xr_free(it.sw);
		it.sw = nullptr;
		it.count = 0;
	}
	SWIs.clear();
}

#include "../../xrEngine/GameFont.h"

#if XRCORE_PROFILER == PROFILER_OPTICK
// Render counters at the last profiler tag, copied again after the stats screen zeroes them
CRender::_stats g_prof_stats_tagged = {};
#endif

void CRender::Statistics(CGameFont* _F)
{
	CGameFont& F = *_F;
	F.OutNext(" **** LT:%2d,LV:%2d **** ", stats.l_total, stats.l_visible);
	stats.l_visible = 0;
	F.OutNext("    S(%2d)   | (%2d)NS   ", stats.l_shadowed, stats.l_unshadowed);
	F.OutNext("LP sh(in:%u,vis:%u,r:%u) pk(%u/%u)", stats.ls_shadowed_in, stats.ls_shadowed_after_vis,
	          stats.ls_shadowed_rendered, stats.ls_shadowed_peak_in, stats.ls_shadowed_peak_after_vis);
	F.OutNext("LP uns p(in:%u,r:%u) s(in:%u,r:%u)", stats.ls_unshadowed_point_in, stats.ls_unshadowed_point_rendered,
	          stats.ls_unshadowed_spot_in, stats.ls_unshadowed_spot_rendered);
	F.OutNext("LP sh skip: pend[%u] inv[%u]", stats.ls_shadowed_pending_skipped, stats.ls_shadowed_invisible_skipped);
	stats.ls_shadowed_in = 0;
	stats.ls_shadowed_after_vis = 0;
	stats.ls_shadowed_rendered = 0;
	stats.ls_shadowed_pending_skipped = 0;
	stats.ls_shadowed_invisible_skipped = 0;
	stats.ls_shadowed_peak_in = 0;
	stats.ls_shadowed_peak_after_vis = 0;
	stats.ls_unshadowed_point_in = 0;
	stats.ls_unshadowed_spot_in = 0;
	stats.ls_unshadowed_point_rendered = 0;
	stats.ls_unshadowed_spot_rendered = 0;
	F.OutNext("smap use[%2d], merge[%2d], finalclip[%2d]", stats.s_used, stats.s_merged - stats.s_used,
	          stats.s_finalclip);
	stats.s_used = 0;
	stats.s_merged = 0;
	stats.s_finalclip = 0;
	F.OutSkip();
	F.OutNext(" **** Occ-Q(%03.1f) **** ", 100.f * f32(stats.o_culled) / f32(stats.o_queries ? stats.o_queries : 1));
	F.OutNext(" total  : %2d", stats.o_queries);
	stats.o_queries = 0;
	F.OutNext(" culled : %2d", stats.o_culled);
	stats.o_culled = 0;
	F.OutSkip();
	u32 ict = stats.ic_total + stats.ic_culled;
	F.OutNext(" **** iCULL(%03.1f) **** ", 100.f * f32(stats.ic_culled) / f32(ict ? ict : 1));
	F.OutNext(" visible: %2d", stats.ic_total);
	stats.ic_total = 0;
	F.OutNext(" culled : %2d", stats.ic_culled);
	stats.ic_culled = 0;
#ifdef DEBUG
	HOM.stats	();
#endif
#if XRCORE_PROFILER == PROFILER_OPTICK
	g_prof_stats_tagged = stats;
#endif
}

/////////
#pragma comment(lib,"d3dx9.lib")
/*
extern "C"
{
LPCSTR WINAPI	D3DXGetPixelShaderProfile	(LPDIRECT3DDEVICE9  pDevice);
LPCSTR WINAPI	D3DXGetVertexShaderProfile	(LPDIRECT3DDEVICE9	pDevice);
};
*/

void CRender::addShaderOption(const char* name, const char* value)
{
	D3D_SHADER_MACRO macro = {name, value};
	m_ShaderOptions.push_back(macro);
}


template <typename T>
static HRESULT create_shader(
	LPCSTR const pTarget,
	DWORD const* buffer,
	u32 const buffer_size,
	LPCSTR const file_name,
	T*& result,
	bool const disasm
)
{
	result->sh = ShaderTypeTraits<T>::CreateHWShader(buffer, buffer_size);

	ID3DShaderReflection* pReflection = 0;

	HRESULT const _hr = D3DReflect(buffer, buffer_size, IID_PPV_ARGS(&pReflection));
	if (SUCCEEDED(_hr) && pReflection)
	{
		// Parse constant table data
		result->constants.parse(pReflection, ShaderTypeTraits<T>::GetShaderDest());

		_RELEASE(pReflection);
	}
	else
	{
		Msg("! D3DReflectShader %s hr == 0x%08x", file_name, _hr);
	}

	return _hr;
}

static HRESULT create_shader(
	LPCSTR const pTarget,
	DWORD const* buffer,
	u32 const buffer_size,
	LPCSTR const file_name,
	void*& result,
	bool const disasm
)
{
	HRESULT _result = E_FAIL;
	if (pTarget[0] == 'p')
	{
		SPS* sps_result = (SPS*)result;
#ifdef USE_DX11
		_result = HW.pDevice->CreatePixelShader(buffer, buffer_size, 0, &sps_result->ps);
#else // #ifdef USE_DX11
		_result			= HW.pDevice->CreatePixelShader(buffer, buffer_size, &sps_result->ps);
#endif // #ifdef USE_DX11
		if (!SUCCEEDED(_result))
		{
			Log("! PS: ", file_name);
			Msg("! CreatePixelShader hr == 0x%08x", _result);
			return E_FAIL;
		}

		ID3DShaderReflection* pReflection = 0;

#ifdef USE_DX11
        _result = D3DReflect(buffer, buffer_size, IID_PPV_ARGS(&pReflection));
#else
		_result			= D3D10ReflectShader( buffer, buffer_size, &pReflection);
#endif

		//	Parse constant, texture, sampler binding
		//	Store input signature blob
		if (SUCCEEDED(_result) && pReflection)
		{
			//	Let constant table parse it's data
			sps_result->constants.parse(pReflection, RC_dest_pixel);
			// a freshly parsed table is in string order while get() searches by pointer, so scan it
			const R_constant* b = nullptr;
			const R_constant* s = nullptr;
			for (const ref_constant& c : sps_result->constants.table)
				if (!xr_strcmp(c->name, "s_base"))
					b = c._get();
				else if (!xr_strcmp(c->name, "smp_base"))
					s = c._get();
			sps_result->bus_base = b && s && b->type == RC_dx10texture && s->type == RC_sampler;
			if (sps_result->bus_base)
			{
				sps_result->bus_base_t = u8(b->samp.index);
				sps_result->bus_base_s = u8(s->samp.index);
			}

			_RELEASE(pReflection);
		}
		else
		{
			Log("! PS: ", file_name);
			Msg("! D3DReflectShader hr == 0x%08x", _result);
		}
	}
	else if (pTarget[0] == 'v')
	{
		SVS* svs_result = (SVS*)result;
#ifdef USE_DX11
		_result = HW.pDevice->CreateVertexShader(buffer, buffer_size, 0, &svs_result->vs);
#else // #ifdef USE_DX11
		_result			= HW.pDevice->CreateVertexShader(buffer, buffer_size, &svs_result->vs);
#endif // #ifdef USE_DX11

		if (!SUCCEEDED(_result))
		{
			Log("! VS: ", file_name);
			Msg("! CreatePixelShader hr == 0x%08x", _result);
			return E_FAIL;
		}

		ID3DShaderReflection* pReflection = 0;
#ifdef USE_DX11
        _result = D3DReflect(buffer, buffer_size, IID_PPV_ARGS(&pReflection));
#else
		_result			= D3D10ReflectShader( buffer, buffer_size, &pReflection);
#endif

		//	Parse constant, texture, sampler binding
		//	Store input signature blob
		if (SUCCEEDED(_result) && pReflection)
		{
			//	TODO: DX10: share the same input signatures

			//	Store input signature (need only for VS)
			//CHK_DX( D3DxxGetInputSignatureBlob(pShaderBuf->GetBufferPointer(), pShaderBuf->GetBufferSize(), &_vs->signature) );
			ID3DBlob* pSignatureBlob;
			CHK_DX(D3DGetInputSignatureBlob(buffer, buffer_size, &pSignatureBlob));
			VERIFY(pSignatureBlob);

			svs_result->signature = dxRenderDeviceRender::Instance().Resources->_CreateInputSignature(pSignatureBlob);

			_RELEASE(pSignatureBlob);

			//	Let constant table parse it's data
			svs_result->constants.parse(pReflection, RC_dest_vertex);
			D3D11_SIGNATURE_PARAMETER_DESC d;
			svs_result->bus_uv_first = SUCCEEDED(pReflection->GetOutputParameterDesc(0, &d)) &&
				0 == xr_strcmp(d.SemanticName, "TEXCOORD") && d.SemanticIndex == 0 && d.Register == 0 &&
				(d.Mask & 3) == 3 && !(d.ReadWriteMask & 3);

			_RELEASE(pReflection);
		}
		else
		{
			Log("! VS: ", file_name);
			Msg("! D3DXFindShaderComment hr == 0x%08x", _result);
		}
	}
	else if (pTarget[0] == 'g')
	{
		SGS* sgs_result = (SGS*)result;
#ifdef USE_DX11
		_result = HW.pDevice->CreateGeometryShader(buffer, buffer_size, 0, &sgs_result->gs);
#else // #ifdef USE_DX11
		_result			= HW.pDevice->CreateGeometryShader(buffer, buffer_size, &sgs_result->gs);
#endif // #ifdef USE_DX11
		if (!SUCCEEDED(_result))
		{
			Log("! GS: ", file_name);
			Msg("! CreateGeometryShaderhr == 0x%08x", _result);
			return E_FAIL;
		}

		ID3DShaderReflection* pReflection = 0;

#ifdef USE_DX11
        _result = D3DReflect(buffer, buffer_size, IID_PPV_ARGS(&pReflection));
#else
		_result			= D3D10ReflectShader( buffer, buffer_size, &pReflection);
#endif

		//	Parse constant, texture, sampler binding
		//	Store input signature blob
		if (SUCCEEDED(_result) && pReflection)
		{
			//	Let constant table parse it's data
			sgs_result->constants.parse(pReflection, RC_dest_geometry);

			_RELEASE(pReflection);
		}
		else
		{
			Log("! PS: ", file_name);
			Msg("! D3DReflectShader hr == 0x%08x", _result);
		}
	}
		//	else if (pTarget[0] == 'c') {
		//		SCS* scs_result = (SCS*)result;
		//#ifdef USE_DX11
		//		_result			= HW.pDevice->CreateComputeShader(buffer, buffer_size, 0, &scs_result->sh);
		//#else // #ifdef USE_DX11
		//		_result			= HW.pDevice->CreateComputeShader(buffer, buffer_size, &scs_result->sh);
		//#endif // #ifdef USE_DX11
		//		if ( !SUCCEEDED(_result) ) {
		//			Log			("! CS: ", file_name);
		//			Msg			("! CreateComputeShaderhr == 0x%08x", _result);
		//			return		E_FAIL;
		//		}
		//
		//		ID3DShaderReflection *pReflection = 0;
		//
		//#ifdef USE_DX11
		//		_result			= D3DReflect( buffer, buffer_size, IID_ID3DShaderReflection, (void**)&pReflection);
		//#else
		//		_result			= D3D10ReflectShader( buffer, buffer_size, &pReflection);
		//#endif
		//
		//		//	Parse constant, texture, sampler binding
		//		//	Store input signature blob
		//		if (SUCCEEDED(_result) && pReflection)
		//		{
		//			//	Let constant table parse it's data
		//			scs_result->constants.parse(pReflection,RC_dest_pixel);
		//
		//			_RELEASE(pReflection);
		//		}
		//		else
		//		{
		//			Log	("! PS: ", file_name);
		//			Msg	("! D3DReflectShader hr == 0x%08x", _result);
		//		}
		//	}
	else if (pTarget[0] == 'c')
	{
		_result = create_shader(pTarget, buffer, buffer_size, file_name, (SCS*&)result, disasm);
	}
	else if (pTarget[0] == 'h')
	{
		_result = create_shader(pTarget, buffer, buffer_size, file_name, (SHS*&)result, disasm);
	}
	else if (pTarget[0] == 'd')
	{
		_result = create_shader(pTarget, buffer, buffer_size, file_name, (SDS*&)result, disasm);
	}
	else
	{
		NODEFAULT;
	}

	if (disasm)
	{
		ID3DBlob* disasm = 0;
		D3DDisassemble(buffer, buffer_size, FALSE, 0, &disasm);
		//D3DXDisassembleShader		(LPDWORD(code->GetBufferPointer()), FALSE, 0, &disasm );
		string_path dname;
		strconcat(sizeof(dname), dname, "disasm\\", file_name,
		          ('v' == pTarget[0]) ? ".vs" : ('p' == pTarget[0]) ? ".ps" : ".gs");
		IWriter* W = FS.w_open("$logs$", dname);
		W->w(disasm->GetBufferPointer(), (u32)disasm->GetBufferSize());
		FS.w_close(W);
		_RELEASE(disasm);
	}

	return _result;
}

//--------------------------------------------------------------------------------------------------------------
class includer : public ID3DInclude
{
public:
	HRESULT __stdcall Open(D3D10_INCLUDE_TYPE IncludeType, LPCSTR pFileName, LPCVOID pParentData, LPCVOID* ppData,
	                       UINT* pBytes)
	{
		string_path pname;
		strconcat(sizeof(pname), pname, ::Render->getShaderPath(), pFileName);
		IReader* R = FS.r_open("$game_shaders$", pname);
		if (0 == R)
		{
			// possibly in shared directory or somewhere else - open directly
			R = FS.r_open("$game_shaders$", pFileName);
			if (0 == R) return E_FAIL;
		}

		// duplicate and zero-terminate
		u32 size = R->length();
		u8* data = xr_alloc<u8>(size + 1);
		CopyMemory(data, R->pointer(), size);
		data[size] = 0;
		FS.r_close(R);

		*ppData = data;
		*pBytes = size;
		return D3D_OK;
	}

	HRESULT __stdcall Close(LPCVOID pData)
	{
		xr_free(pData);
		return D3D_OK;
	}
};

static inline bool match_shader_id(LPCSTR const debug_shader_id, LPCSTR const full_shader_id,
                                   FS_FileSet const& file_set, string_path& result);

HRESULT CRender::shader_compile(
	LPCSTR name,
	DWORD const* pSrcData,
	UINT SrcDataLen,
	LPCSTR pFunctionName,
	LPCSTR pTarget,
	DWORD Flags,
	void*& result)
{
	D3D_SHADER_MACRO defines [128];
	int def_it = 0;
	char c_smapsize [32];
	char c_sun_shafts [32];
	char c_ssao [32];
	char c_sun_quality [32];
	char c_smaa_quality [32];
	
	// SSS preprocessor stuff
	char c_ssfx_sss_dir_quality[32];
	char c_ssfx_sss_omni_quality[32];
	char c_ssfx_terrain_pom_refine[32];
	char c_ssfx_pom_refine[32];
	char c_ssfx_il[32];
	char c_ssfx_ao[32];
	char c_ssfx_water[32];
	char c_ssfx_water_parallax[32];
	char c_ssr_quality[32];
	char c_rain_quality[32];
	char c_inter_grass[32];
	char c_shader_bus[32];

	char sh_name[MAX_PATH] = "";

	for (u32 i = 0; i < m_ShaderOptions.size(); ++i)
	{
		defines[def_it++] = m_ShaderOptions[i];
	}

	u32 len = xr_strlen(sh_name);
	// options
	const int m_skinning = Engine.External.GetSkinningMode();
	{
		xr_sprintf(c_smapsize, "%04d", u32(o.smapsize));
		defines[def_it].Name = "SMAP_size";
		defines[def_it].Definition = c_smapsize;
		def_it ++;
		VERIFY(xr_strlen(c_smapsize) == 4);
		xr_strcat(sh_name, c_smapsize);
		len += 4;
	}

	if (o.fp16_filter)
	{
		defines[def_it].Name = "FP16_FILTER";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.fp16_filter);
	++len;

	if (o.fp16_blend)
	{
		defines[def_it].Name = "FP16_BLEND";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.fp16_blend);
	++len;

	if (o.HW_smap)
	{
		defines[def_it].Name = "USE_HWSMAP";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.HW_smap);
	++len;

	if (o.HW_smap_PCF)
	{
		defines[def_it].Name = "USE_HWSMAP_PCF";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.HW_smap_PCF);
	++len;

	if (o.HW_smap_FETCH4)
	{
		defines[def_it].Name = "USE_FETCH4";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.HW_smap_FETCH4);
	++len;

	if (o.sjitter)
	{
		defines[def_it].Name = "USE_SJITTER";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.sjitter);
	++len;

	if (HW.Caps.raster_major >= 3)
	{
		defines[def_it].Name = "USE_BRANCHING";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(HW.Caps.raster_major >= 3);
	++len;

	if (HW.Caps.geometry.bVTF)
	{
		defines[def_it].Name = "USE_VTF";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(HW.Caps.geometry.bVTF);
	++len;

	if (o.Tshadows)
	{
		defines[def_it].Name = "USE_TSHADOWS";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.Tshadows);
	++len;

	if (ps_r2_anomaly_flags.test(R2_AN_FLAG_MBLUR))
	{
		defines[def_it].Name = "USE_MBLUR";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(ps_r2_anomaly_flags.test(R2_AN_FLAG_MBLUR));
	++len;

	if (o.sunfilter)
	{
		defines[def_it].Name = "USE_SUNFILTER";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.sunfilter);
	++len;

	if (o.sunstatic)
	{
		defines[def_it].Name = "USE_R2_STATIC_SUN";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.sunstatic);
	++len;

	if (o.forceskinw)
	{
		defines[def_it].Name = "SKIN_COLOR";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.forceskinw);
	++len;

	if (o.ssao_blur_on)
	{
		defines[def_it].Name = "USE_SSAO_BLUR";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(o.ssao_blur_on);
	++len;

	if (o.ssao_hdao)
	{
		defines[def_it].Name = "HDAO";
		defines[def_it].Definition = "1";
		def_it ++;
		sh_name[len] = '1';
		++len;
		sh_name[len] = '0';
		++len;
		sh_name[len] = '0';
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
		sh_name[len] = '0' + char(o.ssao_hbao);
		++len;
		sh_name[len] = '0' + char(o.ssao_half_data);
		++len;
		if (o.ssao_hbao)
		{
			defines[def_it].Name = "SSAO_OPT_DATA";
			if (o.ssao_half_data)
			{
				defines[def_it].Definition = "2";
			}
			else
			{
				defines[def_it].Definition = "1";
			}
			def_it ++;

			if (o.hbao_vectorized)
			{
				defines[def_it].Name = "VECTORIZED_CODE";
				defines[def_it].Definition = "1";
				def_it ++;
			}

			defines[def_it].Name = "USE_HBAO";
			defines[def_it].Definition = "1";
			def_it ++;
		}
	}

	if (o.dx10_msaa)
	{
		static char def[ 256 ];
		//if( m_MSAASample < 0 )
		//{
		def[0] = '0';
		//	sh_name[len]='0'; ++len;
		//}
		//else
		//{
		//	def[0]= '0' + char(m_MSAASample);
		//	sh_name[len]='0' + char(m_MSAASample); ++len;
		//}
		def[1] = 0;
		defines[def_it].Name = "ISAMPLE";
		defines[def_it].Definition = def;
		def_it ++;
		sh_name[len] = '0';
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	// skinning
	if (m_skinning < 0)
	{
		defines[def_it].Name = "SKIN_NONE";
		defines[def_it].Definition = "1";
		def_it ++;
		sh_name[len] = '1';
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	if (0 == m_skinning)
	{
		defines[def_it].Name = "SKIN_0";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(0 == m_skinning);
	++len;

	if (1 == m_skinning)
	{
		defines[def_it].Name = "SKIN_1";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(1 == m_skinning);
	++len;

	if (2 == m_skinning)
	{
		defines[def_it].Name = "SKIN_2";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(2 == m_skinning);
	++len;

	if (3 == m_skinning)
	{
		defines[def_it].Name = "SKIN_3";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(3 == m_skinning);
	++len;

	if (4 == m_skinning)
	{
		defines[def_it].Name = "SKIN_4";
		defines[def_it].Definition = "1";
		def_it ++;
	}
	sh_name[len] = '0' + char(4 == m_skinning);
	++len;

	//	Igor: need restart options
	if (RImplementation.o.advancedpp && ps_r2_ls_flags.test(R2FLAG_SOFT_WATER))
	{
		defines[def_it].Name = "USE_SOFT_WATER";
		defines[def_it].Definition = "1";
		def_it ++;
		sh_name[len] = '1';
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	if (RImplementation.o.advancedpp && ps_r2_ls_flags.test(R2FLAG_SOFT_PARTICLES))
	{
		defines[def_it].Name = "USE_SOFT_PARTICLES";
		defines[def_it].Definition = "1";
		def_it ++;
		sh_name[len] = '1';
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	if (RImplementation.o.advancedpp && ps_r2_ls_flags.test(R2FLAG_DOF))
	{
		defines[def_it].Name = "USE_DOF";
		defines[def_it].Definition = "1";
		def_it ++;
		sh_name[len] = '1';
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	if (RImplementation.o.advancedpp && ps_sunshafts_mode)
	{
		xr_sprintf(c_sun_shafts, "%d", ps_r_sun_shafts);
		defines[def_it].Name = "SUN_SHAFTS_QUALITY";
		defines[def_it].Definition = c_sun_shafts;
		def_it ++;
		sh_name[len] = '0' + char(ps_r_sun_shafts);
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	if (RImplementation.o.advancedpp && ps_r_ssao)
	{
		xr_sprintf(c_ssao, "%d", ps_r_ssao);
		defines[def_it].Name = "SSAO_QUALITY";
		defines[def_it].Definition = c_ssao;
		def_it ++;
		sh_name[len] = '0' + char(ps_r_ssao);
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	if (RImplementation.o.advancedpp && ps_r_sun_quality)
	{
		xr_sprintf(c_sun_quality, "%d", ps_r_sun_quality);
		defines[def_it].Name = "SUN_QUALITY";
		defines[def_it].Definition = c_sun_quality;
		def_it ++;
		sh_name[len] = '0' + char(ps_r_sun_quality);
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	if (RImplementation.o.advancedpp && ps_r2_ls_flags.test(R2FLAG_STEEP_PARALLAX))
	{
		defines[def_it].Name = "ALLOW_STEEPPARALLAX";
		defines[def_it].Definition = "1";
		def_it ++;
		sh_name[len] = '1';
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	//////////////////////////////////lvutner	

	if (ps_r2_anomaly_flags.test(R2_AN_FLAG_WATER_REFLECTIONS))
	{
		defines[def_it].Name = "USE_REFLECTIONS";
		defines[def_it].Definition = "1";
		def_it ++;
		sh_name[len] = '1';
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	if (ps_smaa_quality)
	{
		xr_sprintf(c_smaa_quality, "%d", ps_smaa_quality);
		defines[def_it].Name = "SMAA_QUALITY";
		defines[def_it].Definition = c_smaa_quality;
		def_it++;
		sh_name[len] = '0' + char(ps_smaa_quality);
		++len;
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	//Useful shit. 
	if (HW.Caps.id_vendor == 0x1002) //AMD hardware
	{
		defines[def_it].Name = "INT_RENDER_AMD";
		defines[def_it].Definition = "1";
		def_it++;
	}

	if (HW.Caps.id_vendor == 0x10DE) //NVidia hardware
	{
		defines[def_it].Name = "INT_RENDER_NVIDIA";
		defines[def_it].Definition = "1";
		def_it++;
	}
	
	/////////////////////////////////////////////


	//R_ASSERT						( !o.dx10_sm4_1 );
	if (o.dx10_sm4_1)
	{
		defines[def_it].Name = "SM_4_1";
		defines[def_it].Definition = "1";
		def_it++;
	}
	sh_name[len] = '0' + char(o.dx10_sm4_1);
	++len;

	R_ASSERT(HW.FeatureLevel>=D3D_FEATURE_LEVEL_11_0);
	if (HW.FeatureLevel >= D3D_FEATURE_LEVEL_11_0)
	{
		defines[def_it].Name = "SM_5";
		defines[def_it].Definition = "1";
		def_it++;
	}
	sh_name[len] = '0' + char(HW.FeatureLevel >= D3D_FEATURE_LEVEL_11_0);
	++len;

	if (o.dx10_minmax_sm)
	{
		defines[def_it].Name = "USE_MINMAX_SM";
		defines[def_it].Definition = "1";
		def_it++;
	}
	sh_name[len] = '0' + char(o.dx10_minmax_sm != 0);
	++len;
	
	if (ps_ssfx_rain_1.w > 0)
	{
		xr_sprintf(c_rain_quality, "%d", u8(ps_ssfx_rain_1.w));
		defines[def_it].Name = "SSFX_RAIN_QUALITY";
		defines[def_it].Definition = c_rain_quality;
		def_it++;
		xr_strcat(sh_name, c_rain_quality);
		len += xr_strlen(c_rain_quality);
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	if (ps_ssfx_grass_interactive.y > 0)
	{
		xr_sprintf(c_inter_grass, "%d", u8(ps_ssfx_grass_interactive.y));
		defines[def_it].Name = "SSFX_INT_GRASS";
		defines[def_it].Definition = c_inter_grass;
		def_it++;
		xr_strcat(sh_name, c_inter_grass);
		len += xr_strlen(c_inter_grass);
	}
	else
	{
		sh_name[len] = '0';
		++len;
	}

	xr_sprintf(c_ssr_quality, "%d", u8(std::min(std::max(ps_ssfx_ssr_quality, 0), 5)));
	defines[def_it].Name = "SSFX_SSR_QUALITY";
	defines[def_it].Definition = c_ssr_quality;
	def_it++;
	xr_strcat(sh_name, c_ssr_quality);
	len += xr_strlen(c_ssr_quality);

	xr_sprintf(c_ssfx_water, "%d", u8(std::min(std::max(ps_ssfx_water_quality.x, 0.0f), 4.0f)));
	defines[def_it].Name = "SSFX_WATER_QUALITY";
	defines[def_it].Definition = c_ssfx_water;
	def_it++;
	xr_strcat(sh_name, c_ssfx_water);
	len += xr_strlen(c_ssfx_water);

	xr_sprintf(c_ssfx_water_parallax, "%d", u8(std::min(std::max(ps_ssfx_water_quality.y, 0.0f), 3.0f)));
	defines[def_it].Name = "SSFX_WATER_PARALLAX";
	defines[def_it].Definition = c_ssfx_water_parallax;
	def_it++;
	xr_strcat(sh_name, c_ssfx_water_parallax);
	len += xr_strlen(c_ssfx_water_parallax);

	xr_sprintf(c_ssfx_il, "%d", u8(std::min(std::max(ps_ssfx_il_quality, 0), 64)));
	defines[def_it].Name = "SSFX_IL_QUALITY";
	defines[def_it].Definition = c_ssfx_il;
	def_it++;
	xr_strcat(sh_name, c_ssfx_il);
	len += xr_strlen(c_ssfx_il);

	xr_sprintf(c_ssfx_ao, "%d", u8(std::min(std::max(ps_ssfx_ao_quality, 2), 8)));
	defines[def_it].Name = "SSFX_AO_QUALITY";
	defines[def_it].Definition = c_ssfx_ao;
	def_it++;
	xr_strcat(sh_name, c_ssfx_ao);
	len += xr_strlen(c_ssfx_ao);

	xr_sprintf(c_ssfx_pom_refine, "%d", u8(std::min(std::max(ps_ssfx_pom_refine, 0), 1)));
	defines[def_it].Name = "SSFX_POM_REFINE";
	defines[def_it].Definition = c_ssfx_pom_refine;
	def_it++;
	xr_strcat(sh_name, c_ssfx_pom_refine);
	len += xr_strlen(c_ssfx_pom_refine);

	xr_sprintf(c_ssfx_terrain_pom_refine, "%d", u8(std::min(std::max(ps_ssfx_terrain_pom_refine, 0), 1)));
	defines[def_it].Name = "SSFX_TERRA_POM_REFINE";
	defines[def_it].Definition = c_ssfx_terrain_pom_refine;
	def_it++;
	xr_strcat(sh_name, c_ssfx_terrain_pom_refine);
	len += xr_strlen(c_ssfx_terrain_pom_refine);

	xr_sprintf(c_ssfx_sss_dir_quality, "%d", u8(std::min(std::max((int)ps_ssfx_sss_quality.x, 1), 24)));
	defines[def_it].Name = "SSFX_SSS_DIR_QUALITY";
	defines[def_it].Definition = c_ssfx_sss_dir_quality;
	def_it++;
	xr_strcat(sh_name, c_ssfx_sss_dir_quality);
	len += xr_strlen(c_ssfx_sss_dir_quality);

	xr_sprintf(c_ssfx_sss_omni_quality, "%d", u8(std::min(std::max((int)ps_ssfx_sss_quality.y, 1), 12)));
	defines[def_it].Name = "SSFX_SSS_OMNI_QUALITY";
	defines[def_it].Definition = c_ssfx_sss_omni_quality;
	def_it++;
	xr_strcat(sh_name, c_ssfx_sss_omni_quality);
	len += xr_strlen(c_ssfx_sss_omni_quality);

	defines[def_it].Name = "SSFX_MODEXE";
	defines[def_it].Definition = "1";
	def_it++;
	sh_name[len] = '1';
	++len;

	//Be carefull!!!!! this should be at the end to correctly generate
	//compiled shader name;
	// add a #define for DX10_1 MSAA support
	if (o.dx10_msaa)
	{
		defines[def_it].Name = "USE_MSAA";
		defines[def_it].Definition = "1";
		def_it ++;
		sh_name[len] = '1';
		++len;

		static char samples[2];

		defines[def_it].Name = "MSAA_SAMPLES";
		samples[0] = char(o.dx10_msaa_samples) + '0';
		samples[1] = 0;
		defines[def_it].Definition = samples;
		def_it ++;
		sh_name[len] = '0' + char(o.dx10_msaa_samples);
		++len;

		if (o.dx10_msaa_opt)
		{
			defines[def_it].Name = "MSAA_OPTIMIZATION";
			defines[def_it].Definition = "1";
			def_it ++;
		}
		sh_name[len] = '0' + char(o.dx10_msaa_opt);
		++len;

		switch (o.dx10_msaa_alphatest)
		{
		case MSAA_ATEST_DX10_0_ATOC:
			defines[def_it].Name = "MSAA_ALPHATEST_DX10_0_ATOC";
			defines[def_it].Definition = "1";
			def_it ++;
			sh_name[len] = '1';
			++len;
			sh_name[len] = '0';
			++len;
			sh_name[len] = '0';
			++len;
			break;
		case MSAA_ATEST_DX10_1_ATOC:
			defines[def_it].Name = "MSAA_ALPHATEST_DX10_1_ATOC";
			defines[def_it].Definition = "1";
			def_it ++;
			sh_name[len] = '0';
			++len;
			sh_name[len] = '1';
			++len;
			sh_name[len] = '0';
			++len;
			break;
		case MSAA_ATEST_DX10_1_NATIVE:
			defines[def_it].Name = "MSAA_ALPHATEST_DX10_1";
			defines[def_it].Definition = "1";
			def_it ++;
			sh_name[len] = '0';
			++len;
			sh_name[len] = '0';
			++len;
			sh_name[len] = '1';
			++len;
			break;
		default:
			sh_name[len] = '0';
			++len;
			sh_name[len] = '0';
			++len;
			sh_name[len] = '0';
			++len;
		}
	}
	else
	{
		sh_name[len] = '0';
		++len;
		sh_name[len] = '0';
		++len;
		sh_name[len] = '0';
		++len;
		sh_name[len] = '0';
		++len;
		sh_name[len] = '0';
		++len;
		sh_name[len] = '0';
		++len;
	}

	// the bus version, in the cache name too so each version keeps its own build
	xr_sprintf(c_shader_bus, "%d", ShaderBus::version());
	defines[def_it].Name = "SHADER_BUS";
	defines[def_it].Definition = c_shader_bus;
	def_it++;
	xr_strcat(sh_name, c_shader_bus);
	len += xr_strlen(c_shader_bus);

	sh_name[len] = 0;

	// finish
	defines[def_it].Name = 0;
	defines[def_it].Definition = 0;
	def_it ++;

	// 
	if (0 == xr_strcmp(pFunctionName, "main"))
	{
		if ('v' == pTarget[0])
		{
			if (HW.FeatureLevel == D3D_FEATURE_LEVEL_10_0)
				pTarget = "vs_4_0";
			else if (HW.FeatureLevel == D3D_FEATURE_LEVEL_10_1)
				pTarget = "vs_4_1";
            else if (HW.FeatureLevel == D3D_FEATURE_LEVEL_11_0 || HW.FeatureLevel == D3D_FEATURE_LEVEL_11_1)
				pTarget = "vs_5_0";
		}
		else if ('p' == pTarget[0])
		{
			if (HW.FeatureLevel == D3D_FEATURE_LEVEL_10_0)
				pTarget = "ps_4_0";
			else if (HW.FeatureLevel == D3D_FEATURE_LEVEL_10_1)
				pTarget = "ps_4_1";
            else if (HW.FeatureLevel == D3D_FEATURE_LEVEL_11_0 || HW.FeatureLevel == D3D_FEATURE_LEVEL_11_1)
				pTarget = "ps_5_0";
		}
		else if ('g' == pTarget[0])
		{
			if (HW.FeatureLevel == D3D_FEATURE_LEVEL_10_0)
				pTarget = "gs_4_0";
			else if (HW.FeatureLevel == D3D_FEATURE_LEVEL_10_1)
				pTarget = "gs_4_1";
            else if (HW.FeatureLevel == D3D_FEATURE_LEVEL_11_0 || HW.FeatureLevel == D3D_FEATURE_LEVEL_11_1)
				pTarget = "gs_5_0";
		}
		else if ('c' == pTarget[0])
		{
            if (HW.FeatureLevel == D3D_FEATURE_LEVEL_11_0 || HW.FeatureLevel == D3D_FEATURE_LEVEL_11_1)
				pTarget = "cs_5_0";
		}
	}

	HRESULT _result = E_FAIL;

	string_path folder_name, folder;
	xr_strcpy(folder, "r3\\objects\\r4\\");
	xr_strcat(folder, name);
	xr_strcat(folder, ".");

	char extension[3];
	strncpy_s(extension, pTarget, 2);
	xr_strcat(folder, extension);

	FS.update_path(folder_name, "$game_shaders$", folder);
	xr_strcat(folder_name, "\\");

	m_file_set.clear();
	FS.file_list(m_file_set, folder_name, FS_ListFiles | FS_RootOnly, "*");

	string_path temp_file_name, file_name;
	bool const useGeneratedShaderCache =
		psDeviceFlags2.test(rsPrecompiledShaders) || !match_shader_id(name, sh_name, m_file_set, temp_file_name);
	if (useGeneratedShaderCache)
	{
		string_path file;
		xr_strcpy(file, "shaders_cache\\r4\\");
		xr_strcat(file, name);
		xr_strcat(file, ".");
		xr_strcat(file, extension);
		xr_strcat(file, "\\");
		xr_strcat(file, sh_name);
		FS.update_path(file_name, "$app_data_root$", file);
	}
	else
	{
		xr_strcpy(file_name, folder_name);
		xr_strcat(file_name, temp_file_name);
	}

	u32 source_crc = 0;
	if (useGeneratedShaderCache)
		source_crc = getShaderSourceCrc32(pSrcData, SrcDataLen, ::Render->getShaderPath());

	if (FS.exist(file_name))
	{
		IReader* file = FS.r_open(file_name);
		if (useGeneratedShaderCache)
		{
			if (file->length() > 8)
			{
				u32 const saved_source_crc = file->r_u32();
				if (saved_source_crc == source_crc)
				{
					u32 const crc = file->r_u32();
					u32 const real_crc = crc32(file->pointer(), file->elapsed());

					if (real_crc == crc)
					{
						_result = create_shader(pTarget, (DWORD*)file->pointer(), file->elapsed(), file_name, result, o.disasm);
					}
				}
				else
				{
					Msg("~Shader cache source CRC mismatch for '%s': cached=0x%08x current=0x%08x, recompiling",
						name, saved_source_crc, source_crc);
				}
			}
		}
		else if (file->length() > 4)
		{
			u32 const crc = file->r_u32();

			u32 const real_crc = crc32(file->pointer(), file->elapsed());

			if (real_crc == crc)
			{
				_result = create_shader(pTarget, (DWORD*)file->pointer(), file->elapsed(), file_name, result, o.disasm);
			}
		}
		file->close();
	}

	if (FAILED(_result))
	{
		includer Includer;
		LPD3DBLOB pShaderBuf = NULL;
		LPD3DBLOB pErrorBuf = NULL;
		_result =
			D3DCompile(
				pSrcData,
				SrcDataLen,
				"", //NULL, //LPCSTR pFileName,	//	NVPerfHUD bug workaround.
				defines, &Includer, pFunctionName,
				pTarget,
				Flags, 0,
				&pShaderBuf,
				&pErrorBuf
			);

		if (SUCCEEDED(_result))
		{
			//	A successful compile can still carry warnings in the error blob.
			//	Surface them only when renderer diagnostics are on; the blob is
			//	released below on both outcomes either way.
			if (pErrorBuf && pErrorBuf->GetBufferSize() && RenderDebug::Enabled())
				RenderDebug::Log(ELogCategory::Pipeline, ELogSeverity::Warning,
					ERendererLogVisibility::PreferDedicated,
					"D3DCompile warnings for %s: %s", file_name, (LPCSTR)pErrorBuf->GetBufferPointer());

			IWriter* file = FS.w_open(file_name);

			u32 const crc = crc32(pShaderBuf->GetBufferPointer(), pShaderBuf->GetBufferSize());

			if (useGeneratedShaderCache)
				file->w_u32(source_crc);

			file->w_u32(crc);
			file->w(pShaderBuf->GetBufferPointer(), (u32)pShaderBuf->GetBufferSize());
			FS.w_close(file);

			_result = create_shader(pTarget, (DWORD*)pShaderBuf->GetBufferPointer(), (u32)pShaderBuf->GetBufferSize(),
			                        file_name, result, o.disasm);
		}
		else
		{
			//			Msg						( "! shader compilation failed" );
			Log("! ", file_name);
			if (pErrorBuf)
				Log("! error: ", (LPCSTR)pErrorBuf->GetBufferPointer());
			else
				Msg("Can't compile shader hr=0x%08x", _result);
		}
		_RELEASE(pErrorBuf);
	}

	return _result;
}

static inline bool match_shader(LPCSTR const debug_shader_id, LPCSTR const full_shader_id, LPCSTR const mask,
                                size_t const mask_length)
{
	u32 const full_shader_id_length = xr_strlen(full_shader_id);
	R_ASSERT2(
		full_shader_id_length == mask_length,
		make_string(
			"bad cache for shader %s, [%s], [%s]",
			debug_shader_id,
			mask,
			full_shader_id
		)
	);
	char const* i = full_shader_id;
	char const* const e = full_shader_id + full_shader_id_length;
	char const* j = mask;
	for (; i != e; ++i, ++j)
	{
		if (*i == *j)
			continue;

		if (*j == '_')
			continue;

		return false;
	}

	return true;
}

static inline bool match_shader_id(LPCSTR const debug_shader_id, LPCSTR const full_shader_id,
                                   FS_FileSet const& file_set, string_path& result)
{
#if 0
	strcpy_s					( result, "" );
	return						false;
#else // #if 1
#ifdef DEBUG
	LPCSTR temp					= "";
	bool found					= false;
	FS_FileSet::const_iterator	i = file_set.begin();
	FS_FileSet::const_iterator	const e = file_set.end();
	for ( ; i != e; ++i ) {
		if ( match_shader(debug_shader_id, full_shader_id, (*i).name.c_str(), (*i).name.size() ) ) {
			VERIFY				( !found );
			found				= true;
			temp				= (*i).name.c_str();
		}
	}

	xr_strcpy					( result, temp );
	return						found;
#else // #ifdef DEBUG
	FS_FileSet::const_iterator i = file_set.begin();
	FS_FileSet::const_iterator const e = file_set.end();
	for (; i != e; ++i)
	{
		if (match_shader(debug_shader_id, full_shader_id, (*i).name.c_str(), (*i).name.size()))
		{
			xr_strcpy(result, (*i).name.c_str());
			return true;
		}
	}

	return false;
#endif // #ifdef DEBUG
#endif// #if 1
}
