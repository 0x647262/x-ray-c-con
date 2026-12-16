#include	"stdafx.h"
#pragma		hdrstop

#include	"xrRender_console.h"
#include	"dxRenderDeviceRender.h"

#include "../../build_config_defines.h"

#if defined(USE_DX11)
    #include "NGXWrapper.h"
    #include "FSR3Wrapper.h"
#endif

#if defined(USE_VK)
//	vkHW.h first: it defines VK_USE_PLATFORM_WIN32_KHR before vulkan.h, and
//	whichever include reaches vulkan.h first fixes the platform surface for
//	the whole translation unit.
#include "../xrRenderVK/vkHW.h"
#include "../xrRenderVK/vkSamplerCache.h"
#include "../xrRenderVK/vkDraw.h"
#include "../xrRenderVK/vkResidency.h"
//	r__tex_lod's runtime-image half: extent/mip count/VkFormat of the resident
//	image, which CTexture::desc cannot answer on this backend.
#include "../xrRenderVK/vkTexture.h"
#endif

//	RenderDebug.cpp is linked into R3, R4 and R5, but only the R4 and R5
//	console tables register r__debug_verbose (see the matching guard below).
#if RENDER == R_R4 || RENDER == R_R5
#include "RenderDebug.h"
#endif

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
//	Same forward-decl convention every other consumer of these uses
//	(ResourceManager.cpp, uber_deffer.cpp, vkResidency.cpp): defined per
//	backend in xrRenderDX10/dx10Texture.cpp and xrRenderVK/vkSH_Texture.cpp,
//	with no shared header to hang them on. Both are read by r__tex_lod below.
void fix_texture_name(LPSTR fn);
BOOL renderer_texture_source_info(LPCSTR name, u32& out_width, u32& out_height, u32& out_mips,
                                  u32& out_format, BOOL& out_format_known);
#endif

u32 ps_Preset = 2;
xr_token qpreset_token [ ] = {
	{"Minimum", 0},
	{"Low", 1},
	{"Default", 2},
	{"High", 3},
	{"Extreme", 4},
	{0, 0}
};

u32 ps_r_ssao_mode = 2;
xr_token qssao_mode_token [ ] = {
	{"disabled", 0},
	{"default", 1},
	{"hdao", 2},
	{"hbao", 3},
	{0, 0}
};

u32 ps_r_sun_shafts = 2;
xr_token qsun_shafts_token [ ] = {
	{"st_opt_low", 1},
	{"st_opt_medium", 2},
	{"st_opt_high", 3},
	{0, 0}
};

u32 ps_sunshafts_mode = 2;
xr_token sunshafts_mode_token [ ] = {
	{"off", 0},
	{"volumetric", 1},
	{"screen_space", 2},
	{"combined", 3},
	{0, 0}
};

u32 ps_smaa_quality = 3;
xr_token smaa_quality_token[] = {
	{ "off", 0 },
	{ "low", 1 },
	{ "medium", 2 },
	{ "high", 3 },
	{ "ultra", 4 },
	{ 0, 0 }
};

u32 ps_r_ssao = 3;
xr_token qssao_token [ ] = {
	{"st_opt_off", 0},
	{"st_opt_low", 1},
	{"st_opt_medium", 2},
	{"st_opt_high", 3},
	//	USE_VK joins the DX10/DX11 arm: ultra selects R4's 48-valley HDAO
	//	COMPUTE kernel, and R5 has a compute pipeline now
	//	(vkPipeline.cpp:VK_PipelineManager::GetCompute). Without USE_VK here the
	//	token is unreachable from the console, so ps_r_ssao could never reach 4
	//	no matter what the renderer supported - the clamp in ssao_init was only
	//	half the reason R5's "ultra" was silently R4's "high".
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	{"st_opt_ultra", 4},
#endif
	{0, 0}
};

u32 ps_r_sun_quality = 1; //	=	0;
xr_token qsun_quality_token [ ] = {
	{"st_opt_low", 0},
	{"st_opt_medium", 1},
	{"st_opt_high", 2},
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	{"st_opt_ultra", 3},
	{"st_opt_extreme", 4},
#endif	//	USE_DX10
	{0, 0}
};

u32 ps_r3_msaa = 0; //	=	0;
xr_token qmsaa_token [ ] = {
	{"st_opt_off", 0},
	{"2x", 1},
	{"4x", 2},
	{"8x", 3},
	{0, 0}
};

u32 ps_r3_msaa_atest = 0; //	=	0;
xr_token qmsaa__atest_token [ ] = {
	{"st_opt_off", 0},
	{"st_opt_atest_msaa_dx10_0", 1},
	{"st_opt_atest_msaa_dx10_1", 2},
	{0, 0}
};

u32 ps_r3_minmax_sm = 3; //	=	0;
xr_token qminmax_sm_token [ ] = {
	{"off", 0},
	{"on", 1},
	{"auto", 2},
	{"autodetect", 3},
	{0, 0}
};

u32 ps_r_screenshot_token = 0;
xr_token screenshot_mode_token [ ] = {
	{ "jpg", 0 },
	{ "png", 1 },
	{ "tga", 2 },
	{ 0, 0 }
};

u32 ps_r_dlsspreset_token = 0;
xr_token dlsspreset_token[] = {
    { "default", 0 },
    { "preset_f", 6 },
    { "preset_j", 10 },
    { "preset_k", 11 },
    { "preset_l", 12 },
    { "preset_m", 13 },
    { 0, 0 }
};


u32 ps_r_upscaler_token = 0;
xr_token upscaler_token[] = {
    { "off", 0 },
    { "fsr", 1 },
    { "dlss", 2 },
    { 0, 0 }
};

u32 ps_r_nvreflex_token = 0;
xr_token nvreflex_token[] = {
    { "off", 0 },
    { "on", 1 },
    { "on+boost", 2 },
    { 0, 0 }
};


u32 ps_r_upscaler_qual_token = 0;
xr_token upscaler_qual_token[] = {
    { "dlaa/nativeaa", 0 },		// 1.0
    //{ "Ultra Quality", 1 },	// 0.77
    { "quality", 2 },			// 0.666
    { "balanced", 3 },			// 0.58
    { "performance", 4 },		// 0.5
    { "ultra performance", 5 }, // 0.33
    { 0, 0 }
};

//	“Off”
//	“DX10.0 style [Standard]”
//	“DX10.1 style [Higher quality]”

// Common
extern int psSkeletonUpdate;
extern float r__dtex_range;

//RFLAG_NO_RAM_TEXTURES
//RFLAG_HOM_DYNAMIC
Flags32 ps_r__common_flags = {0}; // All renders

//int		ps_r__Supersample			= 1		;
int ps_r__LightSleepFrames = 10;

float ps_r__Detail_l_ambient = 0.9f;
float ps_r__Detail_l_aniso = 0.25f;
float ps_r__Detail_density = 0.3f;
float ps_r__Detail_height = 1.0f;
float ps_r__Detail_rainbow_hemi = 0.75f;

float ps_r__Tree_w_rot = 10.0f;
float ps_r__Tree_w_speed = 1.00f;
float ps_r__Tree_w_amp = 0.005f;
Fvector ps_r__Tree_Wave = {.1f, .01f, .11f};
float ps_r__Tree_SBC = 1.5f; // scale bias correct

float ps_r__WallmarkTTL = 50.f;
float ps_r__WallmarkSHIFT = 0.0001f;
float ps_r__WallmarkSHIFT_V = 0.0001f;

float ps_r__GLOD_ssa_start = 256.f;
float ps_r__GLOD_ssa_end = 64.f;
float ps_r__LOD = 0.75f;
//. float		ps_r__LOD_Power				=  1.5f	;
float ps_r__ssaDISCARD = 7.f; //RO
float ps_r__ssaDISCARD_exp = 0.5f; // demonized
float ps_r__ssaDISCARD_fade_k = 4.0f; // demonized
float ps_r__ssaDONTSORT = 32.f; //RO
float ps_r__ssaHZBvsTEX = 96.f; //RO

int ps_r__tf_Anisotropic = 8;
float ps_r__tf_Mipbias = 0.0f;
//	R5-only ambient-occlusion strength: 0 disables AO outright, 1 is the R4
//	behaviour, above 1 exaggerates. Consumed by the embedded AO pass in
//	r5_rendertarget.cpp through a local extern; R4's r2_ssao quality tokens
//	do not map onto R5's single fixed-quality port.
float ps_r__ssao_strength = 1.f;
// R1
float ps_r1_ssaLOD_A = 64.f;
float ps_r1_ssaLOD_B = 48.f;
Flags32 ps_r1_flags = {R1FLAG_DLIGHTS}; // r1-only
float ps_r1_lmodel_lerp = 0.1f;
float ps_r1_dlights_clip = 40.f;
float ps_r1_pps_u = 0.f;
float ps_r1_pps_v = 0.f;

// R1-specific
int ps_r1_GlowsPerFrame = 16; // r1-only
float ps_r1_fog_luminance = 1.1f; // r1-only
int ps_r1_SoftwareSkinning = 0; // r1-only

// R2
float ps_r2_ssaLOD_A = 64.f;
float ps_r2_ssaLOD_B = 48.f;
BOOL ps_r2_particle_dt = FALSE;

// R2-specific
Flags32 ps_r2_ls_flags = {
	R2FLAG_SUN
	//| R2FLAG_SUN_IGNORE_PORTALS
	| R2FLAG_EXP_DONT_TEST_UNSHADOWED
	| R2FLAG_USE_NVSTENCIL | R2FLAG_EXP_SPLIT_SCENE
	| R2FLAG_EXP_MT_CALC | R3FLAG_DYN_WET_SURF
	| R3FLAG_VOLUMETRIC_SMOKE
	//| R3FLAG_MSAA
	//| R3FLAG_MSAA_OPT

	| R2FLAG_DETAIL_BUMP
	| R2FLAG_DOF
	| R2FLAG_SOFT_PARTICLES
	| R2FLAG_SOFT_WATER
	| R2FLAG_STEEP_PARALLAX
	| R2FLAG_SUN_FOCUS
	| R2FLAG_SUN_TSM
	| R2FLAG_TONEMAP
	| R2FLAG_VOLUMETRIC_LIGHTS
}; // r2-only

Flags32 ps_r2_ls_flags_ext = {
	/*R2FLAGEXT_SSAO_OPT_DATA |*/ R2FLAGEXT_SSAO_HALF_DATA
	| R2FLAGEXT_ENABLE_TESSELLATION
};


Flags32 ps_r2_anomaly_flags = {
	R2_AN_FLAG_WATER_REFLECTIONS
	| R2_AN_FLAG_MBLUR
	| R2_AN_FLAG_FLARES
};

float ps_r2_df_parallax_h = 0.02f;
float ps_r2_df_parallax_range = 75.f;
float ps_r2_tonemap_middlegray = 1.f; // r2-only
float ps_r2_tonemap_adaptation = 1.f; // r2-only
float ps_r2_tonemap_low_lum = .4f; // r2-only
float ps_r2_tonemap_amount = 0.7f; // r2-only
float ps_r2_ls_bloom_kernel_g = 3.f; // r2-only
float ps_r2_ls_bloom_kernel_b = .7f; // r2-only
float ps_r2_ls_bloom_speed = 100.f; // r2-only
float ps_r2_ls_bloom_kernel_scale = .7f; // r2-only	// gauss
float ps_r2_ls_dsm_kernel = .7f; // r2-only
float ps_r2_ls_psm_kernel = .7f; // r2-only
float ps_r2_ls_ssm_kernel = .7f; // r2-only
float ps_r2_ls_bloom_threshold = 1.f; // r2-only
Fvector ps_r2_aa_barier = {.8f, .1f, 0}; // r2-only
Fvector ps_r2_aa_weight = {.25f, .25f, 0}; // r2-only
float ps_r2_aa_kernel = .5f; // r2-only
float ps_r2_mblur = .0f; // .5f
int ps_r2_GI_depth = 1; // 1..5
int ps_r2_GI_photons = 16; // 8..64
float ps_r2_GI_clip = EPS_L; // EPS
float ps_r2_GI_refl = .9f; // .9f
float ps_r2_ls_depth_scale = 1.00001f; // 1.00001f
float ps_r2_ls_depth_bias = -0.001f; // -0.0001f
float ps_r2_ls_squality = 1.0f; // 1.00f
float ps_r2_sun_tsm_projection = 0.3f; // 0.18f
float ps_r2_sun_tsm_bias = -0.01f; //
float ps_r2_sun_near = 20.f; // 12.0f

extern float OLES_SUN_LIMIT_27_01_07; //	actually sun_far

float ps_r2_sun_near_border = 0.75f; // 1.0f
float ps_r2_sun_depth_far_scale = 1.00000f; // 1.00001f
float ps_r2_sun_depth_far_bias = -0.00002f; // -0.0000f
float ps_r2_sun_depth_near_scale = 1.0000f; // 1.00001f
float ps_r2_sun_depth_near_bias = 0.00001f; // -0.00005f
float ps_r2_sun_lumscale = 1.0f; // 1.0f
float ps_r2_sun_lumscale_hemi = 1.0f; // 1.0f
float ps_r2_sun_lumscale_amb = 1.0f;
Fvector3 ps_r2_sun_lumscale_color = { 1.f, 1.f, 1.f };
float ps_r2_gmaterial = 2.2f; //
float ps_r2_zfill = 0.25f; // .1f

float ps_r2_dhemi_sky_scale = 0.08f; // 1.5f
float ps_r2_dhemi_light_scale = 0.2f;
float ps_r2_dhemi_light_flow = 0.1f;
int ps_r2_dhemi_count = 5; // 5
int ps_r2_shadow_omnipart_vischeck = 1;
int ps_r2_wait_sleep = 0;
int ps_r2_qsync = 0;

float ps_r2_lt_smooth = 1.f; // 1.f
float ps_r2_slight_fade = 0.5f; // 1.f
float ps_r2_shadow_lod_min = 0.02f;
///////lvutner
Fvector4 ps_r2_mask_control = {.0f, .0f, .0f, .0f}; // r2-only
Fvector ps_r2_drops_control = {.0f, 1.15f, .0f}; // r2-only

int ps_r2_nightvision = 0;

//--DSR-- SilencerOverheat_start
float sil_glow_max_temp = 0.15f;				// Max possible weapon temperature
float sil_glow_shot_temp = 0.004f;				// Temperature added on 1 successful shot
float sil_glow_cool_temp_rate = 0.01f;			// Temperature removed after 1 second
Fvector sil_glow_color = { 1.f, .0f, .0f };	// Color of max temperature
//--DSR-- SilencerOverheat_end

Fvector dsr_test = { 0.f, 0.f, 0.f };
Fvector dsr_test1 = { 0.f, 0.f, 0.f };
Fvector dsr_test2 = { 0.f, 0.f, 0.f };

//--DSR-- HeatVision_start
int ps_r2_heatvision = 0;			// heatvision shader ON/OFF
float heat_vision_mode = 0.0f;		// heatvision mode - rgb/greyscale
int heat_vision_cooldown = 1;		// heatvision corpse cooling down ON/OFF
float heat_vision_cooldown_time = 20000.f;	// heatvision corpse cooling down time (in ms)
int heat_vision_zombie_cold = 0;    // heatvision zombies are not shown as hot objects ON/OFF
Fvector4 heat_vision_steps = { 0.45f, 0.65f, 0.76f, .0f };
Fvector4 heat_vision_blurring = { 15.f, 4.f, 60.f, .0f };
Fvector4 heat_vision_args_1 = { .0f, .0f, .0f, .0f };
Fvector4 heat_vision_args_2 = { .0f, .0f, .0f, .0f };
//--DSR-- HeatVision_end
//crookr
int scope_fake_enabled = 1;
int scope_3D_fake_enabled = 0; // Redotix99: for 3D Shader Based Scopes
//string32 scope_fake_texture = "wpn\\wpn_crosshair_pso1";

float ps_r2_ss_sunshafts_length = 1.f;
float ps_r2_ss_sunshafts_radius = 1.f;

float ps_r2_tnmp_a = .205f; // r2-only
float ps_r2_tnmp_b = .35f; // r2-only
float ps_r2_tnmp_c = .55f; // r2-only
float ps_r2_tnmp_d = .20f; // r2-only
float ps_r2_tnmp_e = .02f; // r2-only
float ps_r2_tnmp_f = .15f; // r2-only
float ps_r2_tnmp_w = 7.5f; // r2-only
float ps_r2_tnmp_exposure = 7.0f; // r2-only
float ps_r2_tnmp_gamma = .25f; // r2-only
float ps_r2_tnmp_onoff = .0f; // r2-only

float ps_r4_full_detail_distance_scale = 0.5f; // r4-only

// HDR10 parameters
float ps_r4_hdr10_whitepoint_nits = 400.0f; // r4-only, default = 400 nits
float ps_r4_hdr10_ui_nits         = 400.0f; // r4-only, default = 400 nits
float ps_r4_hdr10_pda_intensity   = 1.0f;   // r4-only, default = 1.0x
int   ps_r4_hdr10_pda             = 0;	    // r4-only (NOTE: this is a hack to not double HDR tonemap the 3D PDA)
int   ps_r4_hdr10_on              = 0;	    // r4-only, default = off
int   ps_r4_hdr10_colorspace      = 2;      // r4-only, default = Rec.2020

int   ps_r4_hdr10_tonemapper   		   = 0;    // r4-only, default = ACES (Narkowicz)
int   ps_r4_hdr10_tonemap_mode 		   = 1;	   // r4-only, default = Color
float ps_r4_hdr10_exposure     		   = 0.8f; // r4-only, default = 1.0x
float ps_r4_hdr10_contrast     		   = 0.0f; // r4-only, default = +0%
float ps_r4_hdr10_contrast_middle_gray = 0.5f; // r4-only, default = 0.5
float ps_r4_hdr10_saturation   		   = 0.1f; // r4-only, default = +0%
float ps_r4_hdr10_brightness		   = 0.0f; // r4-only, default = +0
float ps_r4_hdr10_gamma 			   = 1.1f; // r4-only, default = 1.0
float ps_r4_hdr10_ui_saturation        = 0.5f; // r4-only, default = +0%

int   ps_r4_hdr10_bloom_on          = 0; 	  // r4-only, default = off
int   ps_r4_hdr10_bloom_blur_passes = 20;      // r4-only, default = 8
float ps_r4_hdr10_bloom_blur_scale 	= 1.0f;   // r4-only, default = 1.0
float ps_r4_hdr10_bloom_intensity   = 0.06f;  // r4-only, default = 0.05

int      ps_r4_hdr10_flare_on 			   = 0;	     // r4-only
float    ps_r4_hdr10_flare_threshold       = 0.0f;   // r4-only
float    ps_r4_hdr10_flare_power           = 0.04f;  // r4-only
int      ps_r4_hdr10_flare_ghosts          = 1;      // r4-only
float    ps_r4_hdr10_flare_ghost_dispersal = 0.6f;   // r4-only
float    ps_r4_hdr10_flare_center_falloff  = 1.1f;   // r4-only
float    ps_r4_hdr10_flare_halo_scale      = 0.47f; // r4-only
float    ps_r4_hdr10_flare_halo_ca         = 10.0f;  // r4-only
float    ps_r4_hdr10_flare_ghost_ca        = 3.0f;   // r4-only
int      ps_r4_hdr10_flare_blur_passes     = 12;     // r4-only
float    ps_r4_hdr10_flare_blur_scale      = 1.0f;   // r4-only
float    ps_r4_hdr10_flare_ghost_intensity = 0.04f;  // r4-only
float    ps_r4_hdr10_flare_halo_intensity  = 0.04f;  // r4-only
Fvector3 ps_r4_hdr10_flare_lens_color      = {1.0f, 0.7f, 1.0f}; // r4-only

int   ps_r4_hdr10_sun_on 		   = 0;
float ps_r4_hdr10_sun_intensity    = 80.0f; // r4-only
float ps_r4_hdr10_sun_inner_radius = 0.20f; // r4-only
float ps_r4_hdr10_sun_outer_radius = 0.40f; // r4-only
float ps_r4_hdr10_sun_dawn_begin   = 4.5f;  // r4-only, 24 hour format
float ps_r4_hdr10_sun_dawn_end     = 6.0f;  // r4-only, 24 hour format
float ps_r4_hdr10_sun_dusk_begin   = 18.5f; // r4-only, 24 hour format
float ps_r4_hdr10_sun_dusk_end     = 21.0f; // r4-only, 24 hour format


// VK-only: skip water draws in the forward pass. A/B toggle for the water bug:
// with water off, a still-black lakebed region means the composite already
// wrote black there (geometry fault), a revealed bed means the water draw
// itself produces the black. Default off so behaviour is unchanged.
int ps_r_vkwater_skip = 0; // r5-only, default = off

//	VK-only BUFFER VISUALISER, and the single most productive instrument in
//	this port: the composite branches on it before the tonemap, so what
//	reaches the screen is what is IN the buffer, ungraded. It has located the
//	black sky layer, the dead distortion mask, the wet-sheen chain and the
//	depth-poisoned sky dome, each in one run.
//
//	     0  off - the lit scene
//	G-buffer, decoded through the mounted shader closure:
//	     1  eye depth, /100 ramp (near dark, far bright)
//	     2  view-space normal, decoded
//	     3  albedo, raw (no fog, no sky blend - distant geometry solidifies)
//	     4  written-by-geometry classification: GREEN geometry, RED sky/unwritten
//	     5  the live occlusion producer, raw (no no-occlusion substitution)
//	     9  R hemi as stored, G material word x0.75, B nDotV
//	   6-8  UNAVAILABLE - these reported the ambient/BRDF response, which only
//	        the mounted combine owns; the visualiser draws a magenta hatch and
//	        logs the reason rather than reproducing it
//	    10  rt_Accumulator, raw (dynamic lights before the composite)
//	    11  UNAVAILABLE - no sky-layer target exists in this renderer
//	    12  rt_Distort: R/G |offset| off the 127/255 neutral x10, B unused
//	    13  scene depth attachment, raw: BLUE far-clear, RED written (green
//	        ramps how near) - the buffer no other mode can show
//	    14  rt_spot_smap, the per-light spot shadow map, same colour key as 13
//	    15  rt_vol_spot raw, x20 - the volumetric sum BEFORE its tonemap
//
//	Read by r5_rendertarget.cpp (the composite's debug arm) only. Every mode
//	suppresses bloom, SMAA and the PP tier so an instrument never ships
//	through a grading chain.
int r__vkdebug_gbuffer = 0;
//	BISECT SWITCHES. Each turns a suspicion into one console toggle instead of
//	a build cycle; every one of them has convicted or exonerated a subsystem
//	at least once. Defaults are always the SHIPPING behaviour.
//	0 = record every draw fully, bypassing the per-command-buffer state memo.
int r__vkdebug_elision = 1;
//	Constant-ring write-through for large blocks. OFF: measured a net LOSS -
//	it trades a cached 4 KB memcpy for an uncached read out of write-combined
//	memory whenever the same block is touched again, which the detail path
//	does every batch (19.9 us/batch against DX11's 3.8). The mechanism is kept
//	behind this switch; see the gate in vkConstantBuffer.cpp:AccessDirect for
//	what would have to change for it to pay.
int r__vk_const_writethrough = 0;
// RES-01 automatic residency controller (vkResidency.cpp) - default ON.
//
// It has to be on by default because r__vk_streaming_budget below is on by
// default: the load-time pressure gate (VK_HW::HeapPressureSkip) inflates a
// texture's skip when the heap is tight and CANNOT undo it, so this
// controller is the only thing that gives those textures their mips back.
// With it off, whichever textures happened to load late stayed blurred for
// the whole session - observed directly in run 053309. "Off" is now a
// diagnostic (A/B the controller), not the shipping configuration.
//
// The manual `vk_residency` command's exact-skip transition mechanism is
// unchanged and always available regardless of this switch; ON layers a
// throttled render-thread scan/rank/admit pass on the same mechanism - see
// vkResidency.h's own header comment for the full contract.
int r__vk_residency_auto = 1;
// 5A-2 startup latches. r__vk_skin_bone_ubo feeds the R5_SKIN_BONE_UBO shader define,
// so it is read at shader compile time and needs a restart to change; 0 keeps the
// SPIR-V byte-identical. r__vk_skin_bone_cache is live (0 = per-draw shadow upload).
// NEEDS TESTING before the default flips to 1: the A/B/A/B run (-vkdebug) showed
// bone-block ring traffic 6-8 MB/f -> 0.33 MB/f with audit bad=0 and 0 mismatched
// rows, but -vkdebug's palette verify reads the shadow, not the ring slices, so the
// GPU-side data is unverified; no -vkvalidate run with 1 yet and no clean
// -vkdebug OFF perf A/B (matched-scene Render difference was inside noise).
int r__vk_skin_bone_ubo = 0;
int r__vk_skin_bone_cache = 1;
// R5 output grade (r5_output_grade.cpp) in windowed/borderless (g_screenmode != 2).
// R4 grades through IDXGIOutput::SetGammaControl, which DXGI only honours in
// fullscreen, so 0 (default) is DX11 parity: windowed/borderless frames are not
// graded. 1 grades them too (the pre-W8 R5 behaviour). Fullscreen is always
// graded regardless. Read per frame, live.
int r__vk_grade_windowed = 0;
// Fraction of the PHYSICAL device-local heap that bounds the residency
// controller's effective streaming target - a CEILING, not the target
// itself. The target's DEFAULT is the live driver budget minus an explicit
// reserve (VK_HW::DeviceLocalStreamingBudget, vkHW.cpp), which reacts to
// real available VRAM (other applications, the desktop compositor) instead
// of assuming the whole physical heap is always free; this fraction only
// stops that default from ever climbing past a fixed slice of physical
// VRAM even if the driver briefly over-reports. 0.75 leaves a fixed 25% of
// physical VRAM for the desktop and other applications.
//
// HISTORY - this default was 0.90, and an earlier 0.75 was reverted for
// having "throttled well below memory that was genuinely available", i.e.
// blurred textures while the live budget still had room. It is back at 0.75
// by operator directive, on evidence that reading did not have: with
// load-time enforcement bypassed (r__vk_pressure_skip 0) a 16368 MB heap ran
// usage to 14276 MB against a raw budget of 14276 MB - raw-free 0 MB - and
// GPU work per frame went from 3.55-11.41 ms to 186-194 ms (~5 fps), with the
// frame period tracking GPU work almost exactly
// (d031d45d9aa7e58f-r5-20260901t061134.465z.log). Saturating the driver's
// live budget costs an order of magnitude more than reduced mips do. The
// margin is taken against PHYSICAL heap size, so it also bounds the case
// where the live budget itself over-reports.
//
// The blur cost of a lower ceiling is real and unchanged: a tighter ceiling
// makes load-time degradation bind EARLIER. If textures are blurry while
// `vk_residency auto` reports headroom, this fraction is the first suspect.
// 0.80 (2026-09-04): at 0.75 a 16368 MB heap with a 14456 MB live budget
// settled in the controller's dead band at target_headroom 28 MB with ~150
// textures / ~500 MB of unmet promote deficit and 1.8 GB of raw headroom
// idle (bba71989bdd042ec-xray-20260904t025755.940z.log). The reserve baked
// into DeviceLocalStreamingBudget now protects the raw-free-0 cliff the
// 0.75 directive was written against; 0.80 leaves ~1.3 GB of raw headroom
// at full target on that GPU.
//
// A SOFT target, not a cap: render targets, static buffers, the swapchain and
// the constant rings are not demotable, so if those alone exceed it the
// controller holds at its demand-derived floor instead of demoting everything
// chasing a number it cannot reach. Never set this to 1.00 to "fix" blurred
// textures - that hides the demand/recovery problem behind an oversubscribed
// heap; use `vk_residency auto` to read why the controller is not recovering.
float r__vk_streaming_budget = 0.80f;
//	Pipeline pre-warm budget in MILLISECONDS of level-load time, 0 = off.
//	R5 builds a VkPipeline on the render thread the first time a material is
//	drawn (vkPipeline.cpp:VK_PipelineManager::GetGraphics, reached from
//	vkDraw.cpp:PrepareDrawVK), so every material first seen mid-traversal is a
//	multi-millisecond stall inside the frame. CRender::PrewarmPipelines
//	(r5_loader.cpp) spends this many ms at level load building those pipelines
//	up front instead. Also the A/B knob: 0 restores the pre-2026-08-11 load time
//	and the in-frame builds with it.
int r__vk_prewarm_ms = 1500;
//	Cap, in MB, on the decoded DDS payloads the RAM-first texture path parks in
//	system memory between load and first bind (vkSH_Texture.cpp, the block
//	comment above r5_ram_payload_make_room_locked). Before the cap a level's
//	whole texture set sat there - ~25 GB observed - and was never released.
//	Over it, the oldest payloads are freed and re-read from disk when the
//	texture is bound. 0 = no byte cap (the low-physical-RAM headroom guard stays
//	active either way). Live-settable; applies from the next payload publish.
int r__vk_ram_payload_mb = 1536;
// r5-only kill switch for the per-light accumulation scissor bound. 1 = bound
// each light to its projected screen rect (default), 0 = every light fullscreen,
// which is the pre-2026-08-10 behaviour. Here so a suspected missing-light bug
// can be convicted or cleared in ONE run instead of a build cycle.
int r__vk_light_scissor = 1;
// r5-only A/B probe for the point-light "wedge rays" defect (six-face hull
// seams around a shadowed point light). Default OFF: deployed behaviour is
// unchanged until an operator flips it live at the affected light.
// r__vk_point_unshadowed 1: every point light accumulates through the
// single-sphere UNSHADOWED element, skipping the six per-face cube-map draws
// entirely. Rays vanish -> the per-face shadow sampling is the mechanism.
int r__vk_point_unshadowed = 0;
// r5-only sun-shaft visualiser. 0 = normal blend. 1 = write the BLURRED shaft
// texture (rt_sunshafts_1) straight to the scene, opaque, so the mask and the
// radial fade can be read directly instead of inferred from a blown-out frame.
int r__vk_sunshafts_debug = 0;
// r5-only DIAGNOSTIC for the sun shadow pass. 1 = draw it (default, R4 behaviour);
// 0 = skip it, for measuring its cost. It exists because the pass was enabled with
// its cost UNMEASURED and the scene walk then went from 6.57 ms to 44-68 ms - and
// with no switch there was no way to attribute that. Not a correctness switch: the
// default is R4's behaviour and 0 is for measurement only.
int r__vkdebug_smap = 1;
// r5-only DIAGNOSTIC. 1 (default) = VK_HW::HeapPressureSkip's load-time mip
// degradation is active, which is shipping behaviour. 0 = bypass it entirely
// and let the driver decide, which is only meaningful on a device advertising
// VK_EXT_pageable_device_local_memory (there an implementation MAY page rather
// than fail a device-local allocation - MAY, never must, and never for
// host-local memory).
//
// Exists because the gate's founding premise ("R5 cannot page") predates that
// extension being enabled by thirteen days and was never re-tested. Read the
// answer from hard_failures / hard_failure_first and the once-only "refused
// both placements" error: clean plus full-resolution textures means the driver
// paged; any hard failure or 1x1 stand-in means the premise still holds.
//
// NOT a shipping toggle - on a driver that does not page this trades blur for
// missing textures. Deliberately unpersisted.
int r__vk_pressure_skip = 1;



int r__vkdebug_rainpasses = 3; // r5-only rain-pass bisect: 3 = all passes (default), 0 = off
//	r5-only stage-bypass bitmask for the SSFX stages restored 2026-08-25
//	(d0f920c6 + follow-ups) - convicts/exonerates one stage per console
//	toggle instead of a build cycle, same doctrine as the switches above.
//	Bits SKIP a stage: 1=ssfx_ssr 2=ssfx_il 4=pp blur draws 8=dof draws
//	16=ssfx_sss_ext 32=gasmask dudv/drops. 0 = shipping behaviour.
int r__vkdebug_ssfx_mask = 0;

float ps_r2_img_exposure = 1.0f; // r2-only
float ps_r2_img_gamma = 1.0f; // r2-only
float ps_r2_img_saturation = 1.0f; // r2-only
Fvector ps_r2_img_cg = {.0f, .0f, .0f}; // r2-only

float ps_r4_atlas_resolution = 0.6666667f; // r4-only
// Atlas allocation settings take effect on vid_restart.
int ps_r4_atlas = 0;
int ps_r4_atlas_width = 2048;
int ps_r4_atlas_height = 2048;
u32 ps_r4_atlas_msaa = 2; // Token index; sample count is 1 << index.
xr_token ui_3d_icons_msaa_token[] = {
	{"st_opt_off", 0},
	{"2x", 1},
	{"4x", 2},
	{0, 0}
};

Fvector4 ps_pp_bloom_thresh = { .7, .8f, .9f, .0f };
Fvector4 ps_pp_bloom_weight = { .33f, .33f, .33f, .0f };

//debug
Fvector4 ps_dev_param_1 = { .0f, .0f, .0f, .0f };
Fvector4 ps_dev_param_2 = { .0f, .0f, .0f, .0f };
Fvector4 ps_dev_param_3 = { .0f, .0f, .0f, .0f };
Fvector4 ps_dev_param_4 = { .0f, .0f, .0f, .0f };
Fvector4 ps_dev_param_5 = { .0f, .0f, .0f, .0f };
Fvector4 ps_dev_param_6 = { .0f, .0f, .0f, .0f };
Fvector4 ps_dev_param_7 = { .0f, .0f, .0f, .0f };
Fvector4 ps_dev_param_8 = { .0f, .0f, .0f, .0f };

Fvector4 ps_vignette_control = {.0f, .0f, .0f, .0f};

float ps_particle_update_coeff = 1.f;

/////////////////////////////////

// Mark Switch
int ps_markswitch_current = 0;
int ps_markswitch_count = 0;
Fvector4 ps_markswitch_color = { 0, 0, 0, 0 };

// Shader 3D Scopes
Fvector4 ps_s3ds_param_1 = { 0, 0, 0, 0 };
Fvector4 ps_s3ds_param_2 = { 0, 0, 0, 0 };
Fvector4 ps_s3ds_param_3 = { 0, 0, 0, 0 };
Fvector4 ps_s3ds_param_4 = { 0, 0, 0, 0 };

// Reflex Sights
Fvector4 ps_reflex_param = { 0, 0, 0, 0 };

float hud_fov_aim_factor = 0;

int interpolation_based_scope_zoom = 0;

// Screen Space Shaders Stuff
int trees_branches_cullmode = 0;
int trees_trunk_alphamask = 0;
Fvector4 ps_ssfx_flowmap_setup = { 0, 0, 0, 0 }; // Scale and UV ( internal setup )
Fvector4 ps_ssfx_ice = { 0.1f, 0.35f, 0.4f, 2.5f }; // Transparency, Reflection, Refraction, Texture Scale
Fvector4 ps_ssfx_ice_color_close = { 0.6f, 0.9f, 1.0f, 1.0f };
Fvector3 ps_ssfx_ice_color_far = { 1, 1, 1 };

int ps_ssfx_reflex = 1;
Fvector3 ps_ssfx_sun_delay = { 0, 1, 2 };
Fvector3 ps_ssfx_sun_resolution = { 1536, 2048, 2560 }; // 1024 1536 2048 2560 3072 4096
float ps_ssfx_upscaler_sharp = 0.5;
int ps_ssfx_upscaler = 0;
int ps_ssfx_upscaler_automipmap = 1;

//	The upscaler the render path may act on. ps_ssfx_upscaler is only ever set
//	by the "ssfx_upscaler" command, which only the R4 (USE_DX11) console
//	registers and whose wrappers only R4 links; every other renderer has no
//	upscaler, so it reads NONE here whatever the variable holds. A query, not
//	a reset: the variable is left alone.
int ssfx_effective_upscaler()
{
#if defined(USE_DX11)
	return ps_ssfx_upscaler;
#else
	return Device.Upscalers::NONE;
#endif
}

Fvector4 ps_ssfx_dev_1 = { 0,0,0,0 };
Fvector4 ps_ssfx_dev_2 = { 0,0,0,0 };
Fvector4 ps_ssfx_dev_3 = { 0,0,0,0 };

Fvector4 ps_ssfx_floravariation = { 0.025, 0.1, 0.025, 0.05 }; // Grass Int, Grass Freq, Foliage Int, Foliage Freq ( 0.025, 0.1, 0.03, 0.05 )
Fvector4 ps_ssfx_motionblur = { 6, 0, 0, 0 }; // Samples, Intensity, Only HUD, -
Fvector4 ps_ssfx_taa = { 1, 0.5f, 0.6f, 0 }; // Enable, Jitter, Sharpness, -
Fvector4 ps_ssfx_fog = { 8, 1.3f, 0.1f, 0 }; // Height, Density, SunColor, -
float ps_ssfx_fog_scattering = 0.6f; // Fog scattering intensity

int ps_ssfx_pom_refine = 0;
Fvector4 ps_ssfx_pom = { 16, 12, 0.035f, 0.4f };  // Samples , Range, Height, AO

int ps_ssfx_terrain_grass_align = 0; // Grass align
float ps_ssfx_terrain_grass_slope = 1.0f; // Grass slope limit // Recommended 0.3f
Fvector4 ps_ssfx_terrain_pom = { 12, 20, 0.04f, 1.0f }; // Samples, Range, Height, Water Limit
int ps_ssfx_terrain_pom_refine = 0;

int ps_ssfx_bloom_use_presets = 0;
Fvector4 ps_ssfx_bloom_1 = { 3.5f, 3.0f, 0.0f, 0.6f }; // Threshold, Exposure, -, Sky
Fvector4 ps_ssfx_bloom_2 = { 3.0f, 1.5f, 1.5f, 1.0f }; // Blur Radius, Vibrance, Lens, Dirt

Fvector4 ps_ssfx_sss_quality = { 12.0f, 4.0f, 1.0f, 1.0f }; // Dir Samples, Omni Samples, Dir Enable, Omni Enable
Fvector4 ps_ssfx_sss = { 1.0f, 1.0f, 1.0f, 1.0f }; // Dir Len, Omni Len, Grass shadows, FadeDist Mul

float ps_ssfx_hud_hemi = 0.15f; // HUD Hemi Offset

int ps_ssfx_il_quality = 32; // IL Samples
Fvector4 ps_ssfx_il = { 6.66f, 1.0f, 1.0f, 5.0f }; // Res, Int, Vibrance, Blur
Fvector4 ps_ssfx_il_setup1 = { 150.0f, 1.0f, 0.5f, 0.0f }; // Distance, HUD, Flora, -

int ps_ssfx_ao_quality = 4; // AO Samples
Fvector4 ps_ssfx_ao = { 1.0f, 5.0f, 1.0f, 2.5f }; // Res, AO int, Blur, Radius
Fvector4 ps_ssfx_ao_setup1 = { 150.0, 1.0, 1.0, 0.0 }; // Distance, HUD, Flora, Max OCC

Fvector4 ps_ssfx_water = { 1.0f, 0.8f, 1.0f, 1.0f }; // Res, Blur, Blur Perlin, Water Scale
Fvector3 ps_ssfx_water_quality = { 1.0, 2.0, 0.0 }; // SSR Quality, Parallax Quality, -
Fvector4 ps_ssfx_water_setup1 = { 0.6f, 3.0f, 1.0f, 0.05f }; // Distortion, Turbidity, Flow Speed, Parallax Height
Fvector4 ps_ssfx_water_setup2 = { 0.8f, 6.0f, 0.3f, 0.5f }; // Reflection, Specular, Caustics, Ripples

int ps_ssfx_ssr_quality = 0; // Quality
Fvector4 ps_ssfx_ssr = { 1.0f, 0.2f, 0.0f, 0.0f }; // Res, Blur, Temp, Noise
Fvector4 ps_ssfx_ssr_2 = { 0.0f, 1.3f, 1.0f, 0.015f }; // Quality, Fade, Int, Wpn Int

Fvector4 ps_ssfx_terrain_quality = { 8, 0, 0, 0 }; // HQ Distance
Fvector4 ps_ssfx_terrain_offset = { 0, 0, 0, 0 }; // Parallax Offset ( Layer1, Layer2, Layer3, Layer4 )

Fvector3 ps_ssfx_shadows = { 256, 1536, 0.0f }; // LOD min res, LOD max res, -
Fvector4 ps_ssfx_volumetric = { 1.0f, 1.0f, 3.0f, 0.07f }; // Force Volumetric, Vol Intensity, Vol Quality, Vol Max

Fvector3 ps_ssfx_shadow_bias = { 0.4f, 0.03f, 0.0f };

Fvector4 ps_ssfx_lut = { 0.0f, 0.0f, 0.0f, 0.0f };

Fvector4 ps_ssfx_wind_grass = { 9.5f, 1.4f, 1.5f, 0.4f };
Fvector4 ps_ssfx_wind_trees = { 11.0f, 0.15f, 0.5f, 0.15f };

Fvector4 ps_ssfx_florafixes_1 = { 0.3f, 0.21f, 0.3f, 0.21f }; // Flora fixes 1
Fvector4 ps_ssfx_florafixes_2 = { 2.0f, 1.0f, 0.0f, 0.0f }; // Flora fixes 2

Fvector4 ps_ssfx_wetsurfaces_1 = { 1.0f, 1.0f, 1.0f, 1.0f }; // Wet surfaces 1
Fvector4 ps_ssfx_wetsurfaces_2 = { 1.0f, 1.0f, 1.0f, 1.0f }; // Wet surfaces 2

int ps_ssfx_is_underground = 0;
int ps_ssfx_gloss_method = 0;
float ps_ssfx_gloss_factor = 0.5f;
Fvector3 ps_ssfx_gloss_minmax = { 0.0f,0.92f,0.0f }; // Gloss

Fvector4 ps_ssfx_lightsetup_1 = { 0.35f, 0.5f, 0.0f, 0.0f }; // Spec intensity

Fvector4 ps_ssfx_hud_drops_1 = { 1.0f, 1.0f, 1.0f, 1.0f }; // Anim Speed, Int, Reflection, Refraction
Fvector4 ps_ssfx_hud_drops_2 = { 1.5f, 0.85f, 0.0f, 2.0f }; // Density, Size, Extra Gloss, Gloss

Fvector4 ps_ssfx_blood_decals = { 0.6f, 0.6f, 0.f, 0.f };
Fvector4 ps_ssfx_rain_1 = { 2.0f, 0.1f, 0.6f, 2.f }; // Len, Width, Speed, Quality
Fvector4 ps_ssfx_rain_2 = { 0.5f, 0.1f, 1.0f, 0.5f }; // Alpha, Brigthness, Refraction, Reflection
Fvector4 ps_ssfx_rain_3 = { 0.5f, 1.0f, 0.0f, 0.0f }; // Alpha, Refraction ( Splashes )
Fvector4 ps_ssfx_rain_drops_setup = { 2500, 15, 0.0f, 0.0f };

Fvector3 ps_ssfx_shadow_cascades = { 20, 40, 160 };
Fvector4 ps_ssfx_grass_shadows = { .0f, .35f, 30.0f, .0f };

Fvector4 ps_ssfx_grass_interactive = { .0f, .0f, 2000.0f, 1.0f };
Fvector4 ps_ssfx_int_grass_params_1 = { 1.0f, 1.0f, 1.0f, 25.0f };
Fvector4 ps_ssfx_int_grass_params_2 = { 1.0f, 5.0f, 1.0f, 1.0f };

Fvector4 ps_ssfx_wpn_dof_1 = { .0f, .0f, .0f, .0f };
float ps_ssfx_wpn_dof_2 = 1.0f;

//	x - min (0), y - focus (1.4), z - max (100)
Fvector3 ps_r2_dof = { -1.25f, 0.f, 600.f };
float ps_r2_dof_sky = 30; //	distance to sky
float ps_r2_dof_kernel_size = 0.25f; //	7.0f

float ps_r3_dyn_wet_surf_near = 10.f; // 10.0f
float ps_r3_dyn_wet_surf_far = 30.f; // 30.0f
int ps_r3_dyn_wet_surf_sm_res = 256; // 256
Flags32 psDeviceFlags2 = { 0 };
Flags32 ps_actor_shadow_flags = {0}; //Swartz: actor shadow

int ps_r__tex_evict_enabled    = 0;
int ps_r__tex_evict_age_frames = 1800;
int ps_r__tex_evict_batch_size = 200;
int ps_r__tex_evict_interval   = 600;

//AVO: detail draw radius
Flags32 ps_common_flags = {0}; // r1-only
u32 ps_steep_parallax = 0;
int ps_r__detail_radius = 49;
#ifdef DETAIL_RADIUS // управление радиусом отрисовки травы
u32 dm_size = 24;
u32 dm_cache1_line = 12; //dm_size*2/dm_cache1_count
u32 dm_cache_line = 49; //dm_size+1+dm_size
u32 dm_cache_size = 2401; //dm_cache_line*dm_cache_line
float dm_fade = 47.5; //float(2*dm_size)-.5f;
u32 dm_current_size = 24;
u32 dm_current_cache1_line = 12; //dm_current_size*2/dm_cache1_count
u32 dm_current_cache_line = 49; //dm_current_size+1+dm_current_size
u32 dm_current_cache_size = 2401; //dm_current_cache_line*dm_current_cache_line
float dm_current_fade = 47.5; //float(2*dm_current_size)-.5f;
#endif
float ps_current_detail_density = 0.6f;
float ps_current_detail_height = 1.0f;
bool details_reload_pending = false;
xr_token ext_quality_token[] = {
	{"qt_off", 0},
	{"qt_low", 1},
	{"qt_medium", 2},
	{"qt_high", 3},
	{"qt_extreme", 4},
	{0, 0}
};
//-AVO

//- Mad Max
float ps_r2_gloss_factor = 4.0f;
float ps_r2_gloss_min = 0.0f;
//- Mad Max

// demonized
BOOL occq_debug = FALSE;
BOOL r_blood_decals_on_objects = FALSE;

int opt_static = 2;
int opt_dynamic = 2;

int ps_pfx_volumetric_mode = 0;
int ps_r__portal_traverse_stats = 0;
int ps_r__gpu_timeline = 0;

float r_rain_exp = 1.f;
float r_rain_k = 99.0f;

#ifndef _EDITOR
#include	"../../xrEngine/xr_ioconsole.h"
#include	"../../xrEngine/xr_ioc_cmd.h"
#include	"../../xrEngine/shader_bus.h"

#if defined(USE_DX10) || defined(USE_DX11)
#include "../xrRenderDX10/StateManager/dx10SamplerStateCache.h"
#endif	//	USE_DX10

class CCC_ssfx_cascades : public CCC_Vector3
{
public:
	void apply()
	{
#if defined(USE_DX10) || defined(USE_DX11)
		RImplementation.init_cacades();
#endif
	}

	CCC_ssfx_cascades(LPCSTR N, Fvector3* V, const Fvector3 _min, const Fvector3 _max) : CCC_Vector3(N, V, _min, _max)
	{
	};

	virtual void Execute(LPCSTR args)
	{
		CCC_Vector3::Execute(args);
		apply();
	}

	virtual void Status(TStatus& S)
	{
		CCC_Vector3::Status(S);
		apply();
	}
};

//-----------------------------------------------------------------------
//AVO: detail draw radius
#ifdef DETAIL_RADIUS
class CCC_detail_radius : public CCC_Integer
{
public:
	void apply()
	{
		dm_current_size = iFloor((float)ps_r__detail_radius / 4) * 2;
		dm_current_cache1_line = dm_current_size * 2 / 4; // assuming cache1_count = 4
		dm_current_cache_line = dm_current_size + 1 + dm_current_size;
		dm_current_cache_size = dm_current_cache_line * dm_current_cache_line;
		dm_current_fade = float(2 * dm_current_size) - .5f;
	}

	CCC_detail_radius(LPCSTR N, int* V, int _min = 0, int _max = 999) : CCC_Integer(N, V, _min, _max)
	{
	};

	virtual void Execute(LPCSTR args)
	{
		CCC_Integer::Execute(args);
		apply();
	}

	virtual void Status(TStatus& S)
	{
		CCC_Integer::Status(S);
	}
};

//-AVO
#endif

// Rebuild details on next frame
class CCC_DetailsReload : public IConsole_Command
{
public:
	CCC_DetailsReload(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		if (!RImplementation.b_loaded)
		{
			Log("! details_reload: no level loaded");
			return;
		}
		details_reload_pending = true;
	}
};

class CCC_tf_Aniso : public CCC_Integer
{
public:
	void apply()
	{
#if defined(USE_VK)
		//	R4 rebuilds every live sampler state when this changes
		//	(dx10SamplerStateCache::SetMaxAnisotropy). R5 samplers are
		//	immutable objects owned by the sampler cache and referenced by the
		//	vkStates that resolved them, so they are never destroyed on a
		//	change. Instead the cache folds the value into its lookup key and
		//	bumps a generation: the next draw or dispatch
		//	(r5_sync_sampler_generation, vkDraw.cpp) re-resolves every live
		//	vkState against the new value and retires the superseded samplers
		//	once the GPU is past them, so the change is live without a restart.
		int val = *value;
		clamp(val, 1, 16);
		if (SamplerCacheVK.SetMaxAnisotropy(val))
			Msg("* VK: r__tf_aniso=%d; applied to every live sampler state on the next draw", val);
		return;
#else
		if (0 == HW.pDevice) return;
		int val = *value;
		clamp(val, 1, 16);
#endif
#if defined(USE_DX10) || defined(USE_DX11)
		SSManager.SetMaxAnisotropy(val);
#elif !defined(USE_VK)	//	USE_DX10
		for (u32 i = 0; i < HW.Caps.raster.dwStages; i++)
			CHK_DX(HW.pDevice->SetSamplerState( i, D3DSAMP_MAXANISOTROPY, val ));
#endif	//	USE_DX10
	}

	CCC_tf_Aniso(LPCSTR N, int* v) : CCC_Integer(N, v, 1, 16)
	{
	};

	virtual void Execute(LPCSTR args)
	{
		CCC_Integer::Execute(args);
		apply();
	}

	virtual void Status(TStatus& S)
	{
		CCC_Integer::Status(S);
		apply();
	}
};

class CCC_tf_MipBias : public CCC_Float
{
public:
	void apply()
	{
#if defined(USE_VK)
		//	Same contract as the anisotropy handler above: a generation bump
		//	makes the next draw or dispatch re-resolve every live vkState
		//	against the new bias, so the change is live without a restart.
		if (SamplerCacheVK.SetMipLodBias(*value))
			Msg("* VK: r__tf_mipbias=%g; applied to every live sampler state on the next draw", *value);
		return;
#else
		if (0 == HW.pDevice) return;
#endif

#if defined(USE_DX10) || defined(USE_DX11)
		//	TODO: DX10: Implement mip bias control
		//VERIFY(!"apply not implmemented.");
		//Done. Thanks for reminding me.
		SSManager.SetMipLODBias(*value);
#elif !defined(USE_VK)	//	USE_DX10
		for (u32 i = 0; i < HW.Caps.raster.dwStages; i++)
			CHK_DX(HW.pDevice->SetSamplerState( i, D3DSAMP_MIPMAPLODBIAS, *((LPDWORD) value)));
#endif	//	USE_DX10
	}

	CCC_tf_MipBias(LPCSTR N, float* v) : CCC_Float(N, v, -3.0f, +3.0f)
	{
	};

	virtual void Execute(LPCSTR args)
	{
		CCC_Float::Execute(args);
		apply();
	}

	virtual void Status(TStatus& S)
	{
		CCC_Float::Status(S);
		apply();
	}
};

class CCC_R2GM : public CCC_Float
{
public:
	CCC_R2GM(LPCSTR N, float* v) : CCC_Float(N, v, 0.f, 4.f) { *v = 0; };

	virtual void Execute(LPCSTR args)
	{
		if (0 == xr_strcmp(args, "on"))
		{
			ps_r2_ls_flags.set(R2FLAG_GLOBALMATERIAL,TRUE);
		}
		else if (0 == xr_strcmp(args, "off"))
		{
			ps_r2_ls_flags.set(R2FLAG_GLOBALMATERIAL,FALSE);
		}
		else
		{
			CCC_Float::Execute(args);
			if (ps_r2_ls_flags.test(R2FLAG_GLOBALMATERIAL))
			{
				static LPCSTR name[4] = {"oren", "blin", "phong", "metal"};
				float mid = *value;
				int m0 = iFloor(mid) % 4;
				int m1 = (m0 + 1) % 4;
				float frc = mid - float(iFloor(mid));
				Msg("* material set to [%s]-[%s], with lerp of [%f]", name[m0], name[m1], frc);
			}
		}
	}
};

class CCC_Screenshot : public IConsole_Command
{
public:
	CCC_Screenshot(LPCSTR N) : IConsole_Command(N)
	{
	};

	virtual void Execute(LPCSTR args)
	{
		if (g_dedicated_server)
			return;

		string_path name;
		name[0] = 0;
		sscanf(args, "%s", name);
		LPCSTR image = xr_strlen(name) ? name : 0;
		::Render->Screenshot(IRender_interface::SM_NORMAL, image);
	}
};

class CCC_RestoreQuadIBData : public IConsole_Command
{
public:
	CCC_RestoreQuadIBData(LPCSTR N) : IConsole_Command(N)
	{
	};

	virtual void Execute(LPCSTR args)
	{
		RCache.RestoreQuadIBData();
	}
};

class CCC_ModelPoolStat : public IConsole_Command
{
public:
	CCC_ModelPoolStat(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		if (RImplementation.Models)
			RImplementation.Models->dump();
	}
};

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
//	Paired texture mip/LOD evidence, R4 DX11 / R3 DX10 / R5 Vulkan:
//
//	  r__tex_lod <texture_name>
//
//	Emits exactly ONE structured record per invocation into the dedicated
//	renderer log (RendererLog, Resource / Info / MainAndDedicated - the
//	"explicit console-requested report" class vkLog.h documents). Operator-only:
//	nothing here runs from a frame, a draw or a tick, so the two filesystem
//	header reads and the guarded residency read it does are irrelevant to
//	per-frame cost. No allocation beyond the fixed stack buffers below.
//
//	Every field is spelled identically on both backends so two logs diff line
//	to line. A field a backend has no API for prints the literal "n/a" and is
//	never substituted with a derived or defaulted value:
//
//	  * src fmt   - n/a on R5 only. R4's loader already reads the source format
//	                out of D3DX*GetImageInfoFromMemory; R5 has no header-only
//	                format query, and adding one means duplicating
//	                CreateFromDDS's pixel-format/DX10 decode - the second DDS
//	                parser VK_TextureRegistry::PeekDDSMips exists to avoid.
//	  * src w/h   - n/a for a PNG payload behind a logical .dds name on R5
//	                (no DDS header to read an extent from), and for any name
//	                that resolves to no readable file on either backend.
//	  * img *     - n/a while the texture holds no surface (never loaded, a
//	                load still in flight, or evicted) or while the held
//	                surface is not a Texture2D: desc_update()
//	                (dx10SH_Texture.cpp) fills CTexture::desc only for a
//	                Texture2D surface and leaves it untouched
//	                (uninitialised) for any other dimension, e.g. a 3D
//	                $user$material volume - so a non-2D surface is reported
//	                the same as no surface at all. Both backends probe the
//	                surface handle raw - the record never promotes,
//	                references or otherwise mutates the texture it reports
//	                on; only the DX desc accessors it then calls keep their
//	                own loading wait.
//	  * skip *,
//	    residency - n/a on R4/R3 by construction. Load-time mip skip there is
//	                a one-way decision inside texture_load with no recorded
//	                state and no runtime demote/promote pipeline; RES-01's
//	                SVkResidency bookkeeping is USE_VK-only (SH_Texture.h).
//
//	The record carries NO per-texture sampler field, and does not pretend to.
//	A pass binds textures by an RC_dx10texture constant's slot and samplers by
//	an RC_sampler constant's slot - two separate reflection namespaces
//	(Blender_Recorder_R3.cpp's r_dx10Texture / r_dx10Sampler) - so no existing
//	API maps a texture name to the sampler slot that reads it, and a texture is
//	routinely bound behind different samplers in different passes anyway. Any
//	pick would be an inference, so none is offered.
//
//	What IS reported is `tf global(aniso=... bias=...)`: the two texture-filter
//	values the sampler cache folds into EVERY sampler it creates, read live off
//	the cache (dx10SamplerStateCache::GetMaxAnisotropy/GetMipLODBias,
//	VK_SamplerCache::GetMaxAnisotropy/GetMipLodBias) rather than re-read from
//	ps_r__tf_Anisotropic/ps_r__tf_Mipbias, which would only assume the cache
//	agrees. Same source and same meaning on both backends, no scan. Anisotropy
//	reaches only those slots whose blender asked for an anisotropic filter -
//	both backends reset it to 1 for any other filter
//	(dx10StateUtils::ValidateState / VK_SamplerCache::GetOrCreate) - so read it
//	as a ceiling, not as every sampler's effective value.
//
//	dxRainRender.cpp's rain_report_pass_state is the pattern for the other
//	question ("what does THIS pass resolve for THIS named sampler"), which
//	starts from a known shader rather than a texture name.
//	Substring filter for the PERIODIC per-texture records emitted from
//	R_Backend_Runtime.cpp, so a matched cross-backend comparison does not
//	need the operator to type one r__tex_lod per asset per backend.
//
//	It filters the OBSERVED set only - the textures already ranked in
//	s_tex_ranked because a draw bound them this window. It performs no
//	registry lookup by name, loads nothing, probes no file for a name that
//	is not already there, and cannot keep a texture alive. A name that no
//	draw touched simply does not appear, which is itself the honest answer
//	to "is this asset bound on this backend".
//
//	Empty (the default) means the emitted record set is byte-identical to
//	what it was before this existed. Matching is case-sensitive against
//	CTexture::cName as stored - deliberately NOT a second normalisation,
//	because texture-key case is already load-bearing elsewhere in this
//	codebase (dx10SH_Texture.cpp's GetMaterial -> map_TD::find).
char r__tex_lod_watch[128] = { 0 };

class CCC_TexLod : public IConsole_Command
{
	//	One numeric field, or "n/a" - never a substitute value. Each call site
	//	gets its own scratch buffer because several results coexist in one
	//	format call.
	static LPCSTR field_u32(u32 value, BOOL known, string32& scratch)
	{
		if (!known)
			return "n/a";
		xr_sprintf(scratch, sizeof(scratch), "%u", value);
		return scratch;
	}

	//	Same, for a format id. Namespaced on purpose: a DXGI_FORMAT and a
	//	VkFormat are different enumerations, so the two logs must not present
	//	bare numbers that look comparable.
	static LPCSTR field_format(u32 value, BOOL known, LPCSTR space, string32& scratch)
	{
		if (!known)
			return "n/a";
		xr_sprintf(scratch, sizeof(scratch), "%s:%u", space, value);
		return scratch;
	}

public:
	//	bEmptyArgsHandled so a bare `r__tex_lod` reaches Execute and lands on
	//	the InvalidSyntax() path below. Left FALSE, the console would print this
	//	command's (empty) Status line instead, which tells an operator nothing.
	CCC_TexLod(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		string_path requested;
		requested[0] = 0;
		if (1 != sscanf(args, "%259s", requested) || 0 == requested[0])
		{
			//	One actionable error, the only output an invalid invocation
			//	produces - InvalidSyntax() prints this command's own Info().
			InvalidSyntax();
			return;
		}

		string_path name;
		xr_strcpy(name, requested);
		fix_texture_name(name);

		CTexture* t = DEV->FindTexture(name);
		if (!t)
		{
			//	Deliberately not _CreateTexture: a diagnostic must never make
			//	the thing it reports on exist. "not registered" is the answer,
			//	and it distinguishes a typo from a texture the level genuinely
			//	never referenced.
			Msg("! r__tex_lod: '%s' is not a registered texture (resolved from \"%s\") - "
			    "check the name against a texture the current level actually binds", name, requested);
			return;
		}

		//	--- on-disk source ------------------------------------------------
		u32 src_w = 0, src_h = 0, src_mips = 0, src_fmt = 0;
		BOOL src_fmt_known = FALSE;
		const BOOL has_src = renderer_texture_source_info(name, src_w, src_h, src_mips, src_fmt, src_fmt_known);

		//	--- resident image ------------------------------------------------
		//	A DXGI_FORMAT and a VkFormat are different enumerations; the record
		//	namespaces every format it prints so the two logs cannot be misread
		//	as sharing one numbering.
#if defined(USE_VK)
		const LPCSTR fmt_space = "vk";
#else
		const LPCSTR fmt_space = "dxgi";
#endif
		u32 img_w = 0, img_h = 0, img_mips = 0, img_fmt = 0;
		BOOL has_img = FALSE;
		BOOL img_fmt_known = FALSE;
#if defined(USE_VK)
		{
			//	Exactly the read r5_vk_residency_status performs: raw handle,
			//	no reference, no loading wait.
			ID3DBaseTexture* surface = t->surface_get_raw();
			u32 layers = 0, depth = 0;
			has_img = (nullptr != surface) &&
				TexturesVK.Shape((VkImage)surface, img_w, img_h, img_mips, layers, depth, &img_fmt);
			img_fmt_known = has_img;
		}
#else
		{
			//	surface_get_raw() (SH_Texture.h) so this diagnostic cannot
			//	mutate what it reports: the balanced surface_get() would
			//	promote a staging-loaded surface (CopyResource plus a fresh
			//	SRV) merely because an operator asked for a record. The
			//	borrowed handle answers the resource-dimension question on
			//	its own and is not released. The desc accessors below keep
			//	their own loading wait, and are only safe once a surface
			//	exists AND is a Texture2D - desc_update()
			//	(dx10SH_Texture.cpp) fills CTexture::desc only for a
			//	Texture2D surface and leaves it untouched (uninitialised)
			//	for any other dimension, so a 3D $user$material volume must
			//	never reach get_Width()/get_Height()/get_MipLevels()/get_Format().
			//	A staging surface reports the same dimension, extent, mip
			//	count and format as the surface it promotes into, so the
			//	record's img fields do not depend on that promotion.
			ID3DBaseTexture* surface = t->surface_get_raw();
			has_img = FALSE;
			if (nullptr != surface)
			{
				D3D_RESOURCE_DIMENSION surface_type = D3D_RESOURCE_DIMENSION_UNKNOWN;
				surface->GetType(&surface_type);
				has_img = (D3D_RESOURCE_DIMENSION_TEXTURE2D == surface_type);
			}
			if (has_img)
			{
				img_w = t->get_Width();
				img_h = t->get_Height();
				img_mips = t->get_MipLevels();
				img_fmt = t->get_Format();
				img_fmt_known = TRUE;
			}
		}
#endif

		//	--- texture-filter globals the sampler cache folds in --------------
		//	No per-texture sampler is resolvable from a texture name (see this
		//	class's own comment), and a compile-time seed description would say
		//	nothing about the running process - so these two live values are
		//	the whole sampler story this record tells.
		u32 tf_aniso = 0;
		float tf_bias = 0.f;
#if defined(USE_VK)
		tf_aniso = SamplerCacheVK.GetMaxAnisotropy();
		tf_bias = SamplerCacheVK.GetMipLodBias();
#else
		tf_aniso = SSManager.GetMaxAnisotropy();
		tf_bias = SSManager.GetMipLODBias();
#endif

		string32 b_srcw, b_srch, b_srcm, b_srcf;
		string32 b_imgw, b_imgh, b_imgm, b_imgf;
		string32 b_orig, b_req, b_want, b_res, b_pend, b_gen;

		//	--- mip-skip / residency bookkeeping ------------------------------
#if defined(USE_VK)
		VK_ResidencySnapshot res;
		const BOOL has_res = r5_vk_residency_snapshot(name, res);
		const LPCSTR f_orig = field_u32(res.original_mips, has_res, b_orig);
		const LPCSTR f_req = field_u32(res.requested_skip, has_res, b_req);
		const LPCSTR f_want = field_u32(res.wanted_skip, has_res, b_want);
		const LPCSTR f_res = field_u32(res.resident_skip, has_res, b_res);
		const LPCSTR f_pend = field_u32(res.pending_skip, has_res, b_pend);
		const LPCSTR f_gen = field_u32(res.generation, has_res, b_gen);
		//	res.state is a static literal on success and already "?" in the
		//	default-constructed struct; "n/a" is the record's own spelling for
		//	a field with no value, so it wins over that placeholder.
		const LPCSTR f_state = has_res ? res.state : "n/a";
#else
		//	No load-time skip record and no demote/promote pipeline on this
		//	generation - see this class's own comment.
		const LPCSTR f_orig = field_u32(0, FALSE, b_orig);
		const LPCSTR f_req = field_u32(0, FALSE, b_req);
		const LPCSTR f_want = field_u32(0, FALSE, b_want);
		const LPCSTR f_res = field_u32(0, FALSE, b_res);
		const LPCSTR f_pend = field_u32(0, FALSE, b_pend);
		const LPCSTR f_gen = field_u32(0, FALSE, b_gen);
		const LPCSTR f_state = "n/a";
#endif

		//	src w/h are reported independently of src mips: on R5 a PNG payload
		//	yields a real mip count (one) and no extent at all.
		const BOOL has_src_wh = has_src && (0 != src_w) && (0 != src_h);

		//	`tf global(...)` names exactly what it is: the live texture-filter
		//	globals, not this texture's sampler. See this class's own comment.
		LPCSTR record =
			"%s tex lod: req=\"%s\" name=\"%s\" loaded=%s"
			" | src %sx%s mips %s fmt %s"
			" | img %sx%s mips %s fmt %s"
			" | tf global(aniso=%u bias=%.3f)"
			" | skip orig=%s req=%s want=%s resident=%s pending=%s"
			" | residency state=%s gen=%s";

#if defined(USE_VK)
		LPCSTR generation = "VK";
#elif RENDER == R_R4
		LPCSTR generation = "R4";
#else
		LPCSTR generation = "R3";
#endif

		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::MainAndDedicated,
		    record,
		    generation, requested, name, t->flags.bLoaded ? "yes" : "no",
		    field_u32(src_w, has_src_wh, b_srcw), field_u32(src_h, has_src_wh, b_srch),
		    field_u32(src_mips, has_src, b_srcm),
		    field_format(src_fmt, src_fmt_known, fmt_space, b_srcf),
		    field_u32(img_w, has_img, b_imgw), field_u32(img_h, has_img, b_imgh),
		    field_u32(img_mips, has_img, b_imgm),
		    field_format(img_fmt, img_fmt_known, fmt_space, b_imgf),
		    tf_aniso, tf_bias,
		    f_orig, f_req, f_want, f_res, f_pend,
		    f_state, f_gen);
	}

	virtual void Info(TInfo& I)
	{
		xr_strcpy(I, "'<texture_name>' - one texture mip/LOD record into the dedicated renderer log");
	}
};
#endif

#if !defined(USE_VK)
//	Stands in for a VK-only command on other renderers: does nothing, but remembers
//	its last argument so saving user.ltx here writes back the value R5 persisted.
//	`persisted` = R5 writes the command to user.ltx (vk_stats); a command R5 never
//	saves (vk_residency, a one-shot action) must not appear in the file either.
class CCC_VkOnlyInert : public IConsole_Command
{
	TStatus m_last_args;
	const bool m_persisted;

public:
	CCC_VkOnlyInert(LPCSTR N, bool persisted) : IConsole_Command(N), m_persisted(persisted)
	{
		bEmptyArgsHandled = TRUE;
		xr_strcpy(m_last_args, "off");
	}
	virtual void Execute(LPCSTR args)
	{
		//	A bare `vk_stats` (empty args) must not blank the remembered value.
		if (args && args[0])
			xr_strcpy(m_last_args, args);
	}
	virtual void Status(TStatus& S) { xr_strcpy(S, m_last_args); }
	virtual void Save(IWriter* F)
	{
		if (m_persisted)
			IConsole_Command::Save(F);
	}
};
#endif

#if defined(USE_VK)
class CCC_R5_Sentinels : public IConsole_Command
{
public:
	CCC_R5_Sentinels(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		r5_report_sentinels(TRUE);
	}
};



//	`vk_stats` grammar (command contract):
//	  vk_stats | dump   -> dump the latest completed window (equivalent forms)
//	  vk_stats on | 1    -> enable automatic per-window output
//	  vk_stats off | 0   -> disable automatic output only
//	  vk_stats reset      -> request a clean baseline at the next render-frame
//	This command only toggles output/reset requests; collection, baseline
//	advancement and snapshot publication run on the render thread regardless
//	(vkDraw.h/.cpp, VkStats' territory) - this file only calls its API.
class CCC_VK_Stats : public IConsole_Command
{
public:
	CCC_VK_Stats(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		if (0 == args[0] || EQ(args, "dump"))
		{
			r5_vk_stats_dump();
		}
		else if (EQ(args, "on") || EQ(args, "1"))
		{
			r5_vk_stats_set_enabled(TRUE);
			Msg("- vk_stats on");
		}
		else if (EQ(args, "off") || EQ(args, "0"))
		{
			r5_vk_stats_set_enabled(FALSE);
			Msg("- vk_stats off");
		}
		else if (EQ(args, "reset"))
		{
			r5_vk_stats_request_reset();
			Msg("- vk_stats: reset scheduled for the next render-frame boundary");
		}
		else
			InvalidSyntax();
	}

	virtual void Status(TStatus& S)
	{
		xr_strcpy(S, r5_vk_stats_enabled() ? "on" : "off");
	}

	virtual void Info(TInfo& I)
	{
		xr_strcpy(I, "'on/off/dump/reset' or '1/0'");
	}
};

//	RES-01 manual vertical slice, plus the automatic controller's status
//	line (r__vk_residency_auto is the control - a cvar, not a command
//	argument, per RES-01's "sane fixed defaults preferred / only essential
//	tuning controls" - this grammar only adds a read-only report):
//	  vk_residency <texture_name> <skip>   - request exact resident top-mip skip
//	  vk_residency status <texture_name>   - report requested/wanted/resident/pending/state
//	  vk_residency auto                    - report the automatic controller's status line
//	Tokenizing and the synchronous admission result only - the whole
//	demotion/promotion pipeline lives in vkResidency.h/.cpp.
class CCC_VK_Residency : public IConsole_Command
{
public:
	CCC_VK_Residency(LPCSTR N) : IConsole_Command(N) {};

	virtual void Execute(LPCSTR args)
	{
		string256 tok1, tok2;
		tok1[0] = 0;
		tok2[0] = 0;
		sscanf(args, "%255s %255s", tok1, tok2);

		if (EQ(tok1, "auto"))
		{
			// RES-01 emergency-eviction telemetry follow-up: the status
			// line now also carries per-pass scan/reject counters and the
			// last no-action reason (vkResidency.cpp), string256 no longer
			// fits it without truncation.
			string1024 out;
			r5_vk_residency_auto_status(out, sizeof(out));
			Msg("- vk_residency auto: %s", out);
			return;
		}

		if (0 == tok1[0] || 0 == tok2[0])
		{
			InvalidSyntax();
			return;
		}

		if (EQ(tok1, "status"))
		{
			string256 out;
			if (r5_vk_residency_status(tok2, out, sizeof(out)))
				Msg("- vk_residency status: %s", out);
			return;
		}

		u32 skip = 0;
		if (1 != sscanf(tok2, "%u", &skip))
		{
			InvalidSyntax();
			return;
		}
		r5_vk_residency_request(tok1, skip);
	}

	virtual void Info(TInfo& I)
	{
		xr_strcpy(I, "'<texture_name> <skip>', 'status <texture_name>', or 'auto'");
	}
};

//	GATE-07 audit (docs/r5/gate07-inert-controls.md) re-derived: R3's and
//	R4's own "consumer" of this cvar (r4_rendertarget_accum_direct.cpp:
//	256-282, r4_rendertarget_draw_rain.cpp:201-216) computes zMin/zMax from
//	OLES_SUN_LIMIT_27_01_07 and then never uses either value - the one call
//	that would (`u_DBT_enable`, R2's nv-DBT early-z hint) is commented out
//	tree-wide under "TODO: DX10: Check if DX10 has analog for NV DBT". R4
//	itself is dead here, so an R5 consumer would add behavior neither
//	generation has - the opposite of parity. This control has
//	nothing to reject: R4 keeps accepting the write silently, so R5 does
//	too, byte-identical - only a one-time log is added, so a user who types
//	r2_sun_far learns it is a no-op on every renderer generation instead of
//	assuming it is an R5-only gap.
class CCC_SunFar_Inert : public CCC_Float
{
public:
	CCC_SunFar_Inert(LPCSTR N, float* V) : CCC_Float(N, V, 51.f, 180.f) {};

	virtual void Execute(LPCSTR args)
	{
		CCC_Float::Execute(args);
		Msg("! r2_sun_far has no live consumer on any renderer generation "
		    "(R4's nv-DBT early-z hint that reads it is dead/commented code, "
		    "R2/R3/R4 all compute and discard the value) - accepted for "
		    "save/replay parity, no visual effect on R5 either");
	}

	virtual void Info(TInfo& I)
	{
		xr_strcpy(I, "accepted, no effect on any renderer (equally inert - docs/r5/gate07-inert-controls.md)");
	}
};
#endif

class CCC_SSAO_Mode : public CCC_Token
{
public:
	CCC_SSAO_Mode(LPCSTR N, u32* V, xr_token* T) : CCC_Token(N, V, T)
	{
	} ;

	virtual void Execute(LPCSTR args)
	{
#if defined(USE_VK)
		//	CCC_Token::Execute's own stricmp walk leaves *value untouched
		//	on an unmatched token and still calls InvalidSyntax, but this
		//	class's switch below runs unconditionally afterward - on an
		//	invalid token *value still holds the PREVIOUS mode, so the switch
		//	silently re-applies it instead of leaving state alone as the
		//	invalid-syntax report implies. Doing the same stricmp lookup
		//	(get_token_id, case-insensitive, matching CCC_Token's own walk)
		//	up front and returning before the switch on a miss keeps state
		//	untouched on invalid input while still reaching the switch for a
		//	valid same-value repeat.
		const int id = get_token_id(tokens, args);
		if (id < 0)
		{
			InvalidSyntax();
			return;
		}
		*value = (u32)id;
#else
		CCC_Token::Execute(args);
#endif
		switch (*value)
		{
		case 0:
			{
				ps_r_ssao = 0;
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HBAO, 0);
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HDAO, 0);
				break;
			}
		case 1:
			{
				if (ps_r_ssao == 0)
				{
					ps_r_ssao = 1;
				}
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HBAO, 0);
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HDAO, 0);
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HALF_DATA, 0);
				break;
			}
		case 2:
			{
				if (ps_r_ssao == 0)
				{
					ps_r_ssao = 1;
				}
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HBAO, 0);
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HDAO, 1);
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_OPT_DATA, 0);
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HALF_DATA, 0);
				break;
			}
		case 3:
			{
				if (ps_r_ssao == 0)
				{
					ps_r_ssao = 1;
				}
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HBAO, 1);
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_HDAO, 0);
				ps_r2_ls_flags_ext.set(R2FLAGEXT_SSAO_OPT_DATA, 1);
				break;
			}
		}
	}
};

//-----------------------------------------------------------------------
class CCC_Preset : public CCC_Token
{
public:
	CCC_Preset(LPCSTR N, u32* V, xr_token* T) : CCC_Token(N, V, T)
	{
	} ;

	virtual void Execute(LPCSTR args)
	{
		CCC_Token::Execute(args);
		string_path _cfg;
		string_path cmd;

		switch (*value)
		{
		case 0: xr_strcpy(_cfg, "rspec_minimum.ltx");
			break;
		case 1: xr_strcpy(_cfg, "rspec_low.ltx");
			break;
		case 2: xr_strcpy(_cfg, "rspec_default.ltx");
			break;
		case 3: xr_strcpy(_cfg, "rspec_high.ltx");
			break;
		case 4: xr_strcpy(_cfg, "rspec_extreme.ltx");
			break;
		}
		FS.update_path(_cfg, "$game_config$", _cfg);
		strconcat(sizeof(cmd), cmd, "cfg_load", " ", _cfg);
		Console->Execute(cmd);
	}
};


class CCC_memory_stats : public IConsole_Command
{
protected :

public :

	CCC_memory_stats(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = true; };

	virtual void Execute(LPCSTR args)
	{
		u32 m_base = 0;
		u32 c_base = 0;
		u32 m_lmaps = 0;
		u32 c_lmaps = 0;

		dxRenderDeviceRender::Instance().ResourcesGetMemoryUsage(m_base, c_base, m_lmaps, c_lmaps);

		Msg("memory usage  mb \t \t video    \t managed      \t system \n");

#if defined(USE_VK)
		//	No per-pool bookkeeping on R5: VMA owns the budget. Wire
		//	vmaGetHeapBudgets in here when the numbers matter.
		float textures_managed = (float)(m_base + m_lmaps) / 1024 / 1024;
		Msg("textures          	 	 %f 	 %f 	 %f ", 0.f, textures_managed, 0.f);
#else
		float vb_video = (float)HW.stats_manager.memory_usage_summary[enum_stats_buffer_type_vertex][D3DPOOL_DEFAULT] /
			1024 / 1024;
		float vb_managed = (float)HW.stats_manager.memory_usage_summary[enum_stats_buffer_type_vertex][D3DPOOL_MANAGED]
			/ 1024 / 1024;
		float vb_system = (float)HW.stats_manager.memory_usage_summary[enum_stats_buffer_type_vertex][D3DPOOL_SYSTEMMEM]
			/ 1024 / 1024;
		Msg("vertex buffer      \t \t %f \t %f \t %f ", vb_video, vb_managed, vb_system);

		float ib_video = (float)HW.stats_manager.memory_usage_summary[enum_stats_buffer_type_index][D3DPOOL_DEFAULT] /
			1024 / 1024;
		float ib_managed = (float)HW.stats_manager.memory_usage_summary[enum_stats_buffer_type_index][D3DPOOL_MANAGED] /
			1024 / 1024;
		float ib_system = (float)HW.stats_manager.memory_usage_summary[enum_stats_buffer_type_index][D3DPOOL_SYSTEMMEM]
			/ 1024 / 1024;
		Msg("index buffer      \t \t %f \t %f \t %f ", ib_video, ib_managed, ib_system);

		float textures_managed = (float)(m_base + m_lmaps) / 1024 / 1024;
		Msg("textures          \t \t %f \t %f \t %f ", 0.f, textures_managed, 0.f);

		float rt_video = (float)HW.stats_manager.memory_usage_summary[enum_stats_buffer_type_rtarget][D3DPOOL_DEFAULT] /
			1024 / 1024;
		float rt_managed = (float)HW.stats_manager.memory_usage_summary[enum_stats_buffer_type_rtarget][D3DPOOL_MANAGED]
			/ 1024 / 1024;
		float rt_system = (float)HW.stats_manager.memory_usage_summary[enum_stats_buffer_type_rtarget][D3DPOOL_SYSTEMMEM
		] / 1024 / 1024;
		Msg("R-Targets         \t \t %f \t %f \t %f ", rt_video, rt_managed, rt_system);

		Msg("\nTotal             \t \t %f \t %f \t %f ", vb_video + ib_video + rt_video,
		    textures_managed + vb_managed + ib_managed + rt_managed,
		    vb_system + ib_system + rt_system);
#endif
	}
};

#if defined(USE_DX11)

class CCC_Upscaling_Mode : public CCC_Token
{
public:
    CCC_Upscaling_Mode(LPCSTR N, u32* V, xr_token* T) : CCC_Token(N, V, T)
    {
    };

    void vid_restart_condition(bool condition)
    {
        //if (condition && ps_ssfx_upscaler_multiplier < 1.0f)
        if (condition && ps_r_upscaler_qual_token > 0)
        {
            if (HW.pDevice)
                Console->Execute("vid_restart");
        }
    }

    virtual void Execute(LPCSTR args)
    {
        CCC_Token::Execute(args);

        if (!HW.pDevice)
        {
            ps_ssfx_upscaler = *value;
            return;
        }

        switch (*value)
        {
        case Device.Upscalers::NONE:
        {
            bool oldvalue = ps_ssfx_upscaler;
            ps_ssfx_upscaler = Device.Upscalers::NONE;

            vid_restart_condition(oldvalue > 0);
            break;
        }
        case Device.Upscalers::FSR:
        {
            if (!g_FSR3Wrapper.IsAvailable())
            {
                Msg("! AMD FSR isn't available in your system.");

                if (ps_r3_msaa)
                    Msg("! Disable MSAA if you want to use upscaling.");

                return;
            }

            bool oldvalue = ps_ssfx_upscaler;
            ps_ssfx_upscaler = Device.Upscalers::FSR;

            vid_restart_condition(oldvalue == 0);
            break;
        }
        case Device.Upscalers::DLSS:
        {
            if (!g_SLWrapper.SL_DLSS_Available())
            {
                Msg("! NVIDIA DLSS isn't available in your system.");

                if (ps_r3_msaa)
                    Msg("! Disable MSAA if you want to use upscaling.");

                return;
            }

            bool oldvalue = ps_ssfx_upscaler;
            ps_ssfx_upscaler = Device.Upscalers::DLSS;

            vid_restart_condition(oldvalue == 0);
            break;
        }
        }
    }

    virtual void Status(TStatus& S)
    {
        CCC_Token::Status(S);
    }
};


class CCC_Upscaler_Qual : public CCC_Token
{
public:
    void apply()
    {
        if (HW.pDevice)
            Console->Execute("vid_restart");
    }

    CCC_Upscaler_Qual(LPCSTR N, u32* V, xr_token* T) : CCC_Token(N, V, T)
    {
    };


    void Message()
    {
        if (ps_ssfx_upscaler == Device.Upscalers::NONE)
            Msg("- UPSCALING Disabled. Enable any upscaling tech to apply the multiplicator.", Device.Target_Width, Device.Target_Height);
        else
        {
            switch (ps_ssfx_upscaler)
            {
            case Device.Upscalers::FSR:
                Msg("- Current UPSCALING : [ FSR ] at [ %i%% ] resolution. [ %ix%i ] -> [ %ix%i ]\n# 1.0  : DLAA/NativeAA\n# 0.66 : Quality\n# 0.58 : Balanced\n# 0.5  : Performance\n# 0.33 : Ultra Performance", int(Device.Current_RenderScale * 100), Device.Real_Width, Device.Real_Height, Device.Target_Width, Device.Target_Height);
                break;
            case Device.Upscalers::DLSS:
                Msg("- Current UPSCALING : [ DLSS ] at [ %i%% ] resolution. [ %ix%i ] -> [ %ix%i ]\n# 1.0  : DLAA/NativeAA\n# 0.66 : Quality\n# 0.58 : Balanced\n# 0.5  : Performance\n# 0.33 : Ultra Performance", int(Device.Current_RenderScale * 100), Device.Real_Width, Device.Real_Height, Device.Target_Width, Device.Target_Height);
                break;
            }
        }
    }

    virtual void Execute(LPCSTR args)
    {
        u32 v = 0;

        xr_token* tok = tokens;
        while (tok->name)
        {
            if (stricmp(tok->name, args) == 0)
            {
                v = tok->id;
                break;
            }
            tok++;
        }

        if (v == ps_r_upscaler_qual_token || ps_ssfx_upscaler == Device.Upscalers::NONE)
        {
            Message();
            return;
        }
        CCC_Token::Execute(args);
        apply();
    }

    virtual void Status(TStatus& S)
    {
        CCC_Token::Status(S);
        Message();
    }
};


class CCC_DlssPreset_Mode : public CCC_Token
{
public:
    void apply()
    {
        ps_r_dlsspreset_token = *value;

        g_SLWrapper.Update_DLSSOptions();
    }

    CCC_DlssPreset_Mode(LPCSTR N, u32* V, xr_token* T) : CCC_Token(N, V, T)
    {
    };

    void Message()
    {

    }

    virtual void Execute(LPCSTR args)
    {
        CCC_Token::Execute(args);
        apply();
    }

    virtual void Status(TStatus& S)
    {
        CCC_Token::Status(S);
        Message();
    }
};


class CCC_NvReflex : public CCC_Token
{
public:
    void apply()
    {
        ps_ssfx_reflex = *value;

        if (!HW.pDevice)
            return;

        if (!g_SLWrapper.SL_Reflex_Available())
        {
            Msg("! NV Streamline : Reflex isn't available.");
            return;
        }

        LPCSTR optionstr = "OFF";
        sl::ReflexOptions reflexOptions = {};

        switch (*value)
        {
        case 0:
            reflexOptions.mode = sl::eOff;
            break;
        case 1:
            reflexOptions.mode = sl::eLowLatency;
            optionstr = "ON";
            break;
        case 2:
            reflexOptions.mode = sl::eLowLatencyWithBoost;
            optionstr = "ON+BOOST";
            break;
        }

        reflexOptions.frameLimitUs = 0; // See docs for ReflexOptions
        if (SL_FAILED(res, slReflexSetOptions(reflexOptions)))
        {
            Msg("! NV Streamline : Unable to set the Reflex option [ %s ]", sl::getResultAsStr(res));
        }
        else
        {
            Msg("- NV Streamline : Reflex set to [ %s ].", optionstr);
        }

    }

    CCC_NvReflex(LPCSTR N, u32* V, xr_token* T) : CCC_Token(N, V, T)
    {
    };

    void Message()
    {

    }

    virtual void Execute(LPCSTR args)
    {
        CCC_Token::Execute(args);
        apply();
    }

    virtual void Status(TStatus& S)
    {
        CCC_Token::Status(S);
        Message();
    }
};

#endif

#if RENDER!=R_R1
#if defined(USE_VK)
//	r_pixel_calculator is a D3D9 surface-readback utility with no R5 port;
//	the build_ssa command is left unregistered below.
#else
#include "r__pixel_calculator.h"
#endif

#if !defined(USE_VK)
class CCC_BuildSSA : public IConsole_Command
{
public:
	CCC_BuildSSA(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
#if !defined(USE_DX10) && !defined(USE_DX11)
		//	TODO: DX10: Implement pixel calculator
		r_pixel_calculator c;
		c.run();
#endif	//	USE_DX10
	}
};
#endif	// !USE_VK
#endif

class CCC_DofFar : public CCC_Float
{
public:
	CCC_DofFar(LPCSTR N, float* V, float _min = 0.0f, float _max = 10000.0f)
		: CCC_Float(N, V, _min, _max)
	{
	}

	virtual void Execute(LPCSTR args)
	{
		float v = float(atof(args));

		if (v < ps_r2_dof.y + 0.1f)
		{
			char pBuf[256];
			_snprintf(pBuf, sizeof(pBuf) / sizeof(pBuf[0]), "float value greater or equal to r2_dof_focus+0.1");
			Msg("~ Invalid syntax in call to '%s'", cName);
			Msg("~ Valid arguments: %s", pBuf);
			Console->Execute("r2_dof_focus");
		}
		else
		{
			CCC_Float::Execute(args);
			if (g_pGamePersistent)
				g_pGamePersistent->SetBaseDof(ps_r2_dof);
		}
	}

	//	CCC_Dof should save all data as well as load from config
	virtual void Save(IWriter* F) { ; }
};

class CCC_DofNear : public CCC_Float
{
public:
	CCC_DofNear(LPCSTR N, float* V, float _min = 0.0f, float _max = 10000.0f)
		: CCC_Float(N, V, _min, _max)
	{
	}

	virtual void Execute(LPCSTR args)
	{
		float v = float(atof(args));

		if (v > ps_r2_dof.y - 0.1f)
		{
			char pBuf[256];
			_snprintf(pBuf, sizeof(pBuf) / sizeof(pBuf[0]), "float value less or equal to r2_dof_focus-0.1");
			Msg("~ Invalid syntax in call to '%s'", cName);
			Msg("~ Valid arguments: %s", pBuf);
			Console->Execute("r2_dof_focus");
		}
		else
		{
			CCC_Float::Execute(args);
			if (g_pGamePersistent)
				g_pGamePersistent->SetBaseDof(ps_r2_dof);
		}
	}

	//	CCC_Dof should save all data as well as load from config
	virtual void Save(IWriter* F) { ; }
};

class CCC_DofFocus : public CCC_Float
{
public:
	CCC_DofFocus(LPCSTR N, float* V, float _min = 0.0f, float _max = 10000.0f)
		: CCC_Float(N, V, _min, _max)
	{
	}

	virtual void Execute(LPCSTR args)
	{
		float v = float(atof(args));

		if (v > ps_r2_dof.z - 0.1f)
		{
			char pBuf[256];
			_snprintf(pBuf, sizeof(pBuf) / sizeof(pBuf[0]), "float value less or equal to r2_dof_far-0.1");
			Msg("~ Invalid syntax in call to '%s'", cName);
			Msg("~ Valid arguments: %s", pBuf);
			Console->Execute("r2_dof_far");
		}
		else if (v < ps_r2_dof.x + 0.1f)
		{
			char pBuf[256];
			_snprintf(pBuf, sizeof(pBuf) / sizeof(pBuf[0]), "float value greater or equal to r2_dof_far-0.1");
			Msg("~ Invalid syntax in call to '%s'", cName);
			Msg("~ Valid arguments: %s", pBuf);
			Console->Execute("r2_dof_near");
		}
		else
		{
			CCC_Float::Execute(args);
			if (g_pGamePersistent)
				g_pGamePersistent->SetBaseDof(ps_r2_dof);
		}
	}

	//	CCC_Dof should save all data as well as load from config
	virtual void Save(IWriter* F) { ; }
};

class CCC_Dof : public CCC_Vector3
{
public:
	CCC_Dof(LPCSTR N, Fvector* V, const Fvector _min, const Fvector _max) :
		CCC_Vector3(N, V, _min, _max) { ; }

	virtual void Execute(LPCSTR args)
	{
		Fvector v;
		if (3 != sscanf(args, "%f,%f,%f", &v.x, &v.y, &v.z))
			InvalidSyntax();
		else if ((v.x > v.y - 0.1f) || (v.z < v.y + 0.1f))
		{
			InvalidSyntax();
			Msg("x <= y - 0.1");
			Msg("y <= z - 0.1");
		}
		else
		{
			CCC_Vector3::Execute(args);
			if (g_pGamePersistent)
				g_pGamePersistent->SetBaseDof(ps_r2_dof);
		}
	}

	virtual void Status(TStatus& S)
	{
		xr_sprintf(S, "%f,%f,%f", value->x, value->y, value->z);
	}

	virtual void Info(TInfo& I)
	{
		xr_sprintf(I, "vector3 in range [%f,%f,%f]-[%f,%f,%f]", min.x, min.y, min.z, max.x, max.y, max.z);
	}
};

//	A DIAGNOSTIC integer that must NEVER latch into user.ltx. Same no-save idiom
//	as CCC_DofNear/CCC_DofFar above, for the opposite reason: those own their
//	persistence elsewhere, this one must not be persisted at all.
//
//	Why this exists: r__vk_pressure_skip bypasses load-time mip degradation. Left
//	at 0 it lets the texture loader run device-local memory up to the driver's
//	live budget - a run measured usage 14332 MB against a 14331 MB budget with an
//	effective streaming target of 12276 MB, GPU work per frame at 186-194 ms
//	against 3.55-11.41 ms healthy (~5 fps), and the desktop compositor stuttering
//	alongside. The console had saved it into user.ltx, so it survived every
//	restart while the source comment claimed it was unpersisted. A switch whose
//	wrong setting is invisible in-game, costs ~30x frame time, and degrades the
//	whole machine must not outlive the session that armed it.
class CCC_IntegerNoSave : public CCC_Integer
{
public:
	CCC_IntegerNoSave(LPCSTR N, int* V, int _min = 0, int _max = 999) :
		CCC_Integer(N, V, _min, _max) { ; }

	virtual void Save(IWriter* F) { ; }
};

//	r__vk_const_writethrough is locked to 0: enabling it measured a ~22 ms/frame
//	loss (uncached write-combined readback in the detail path, see the comment
//	at its definition above). The variable stays because vkConstantBuffer.cpp
//	still gates on it; the console just cannot turn it on - a stale
//	`r__vk_const_writethrough 1` in user.ltx is forced back to 0 with a warning.
class CCC_IntegerLockedOff : public CCC_Integer
{
public:
	CCC_IntegerLockedOff(LPCSTR N, int* V) : CCC_Integer(N, V, 0, 1) { ; }

	virtual void Execute(LPCSTR args)
	{
		CCC_Integer::Execute(args);
		if (*value)
		{
			*value = 0;
			Msg("! %s is locked to 0: enabling it measured a ~22 ms/frame regression", cName);
		}
	}
};

class CCC_DumpResources : public IConsole_Command
{
public:
	CCC_DumpResources(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		if (RImplementation.Models)
			RImplementation.Models->dump();
		DEV->Dump(false);   // spelled via DEV so the R5 arm resolves too
	}
};

//	Allow real-time fog config reload
#if	(RENDER == R_R3) || (RENDER == R_R4)
#ifdef	DEBUG

#include "../xrRenderDX10/3DFluid/dx103DFluidManager.h"

class CCC_Fog_Reload : public IConsole_Command
{
public:
	CCC_Fog_Reload(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };
	virtual void Execute(LPCSTR args)
	{
		FluidManager.UpdateProfiles();
	}
};
#endif	//	DEBUG
#endif	//	(RENDER == R_R3) || (RENDER == R_R4)

static const struct
{
	LPCSTR name;
	Fvector4* value;
} legacy_lanes[] = {
	{"shader_param_1", &ps_dev_param_1},
	{"shader_param_2", &ps_dev_param_2},
	{"shader_param_3", &ps_dev_param_3},
	{"shader_param_4", &ps_dev_param_4},
	{"shader_param_5", &ps_dev_param_5},
	{"shader_param_6", &ps_dev_param_6},
	{"shader_param_7", &ps_dev_param_7},
	{"shader_param_8", &ps_dev_param_8}
};

class CCC_BusList : public IConsole_Command
{
public:
	CCC_BusList(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		const u32 lanes = ShaderBus::count();
		Msg("[SHADER-BUS] %d lanes", lanes);

		for (u32 i = 0; i < lanes; ++i)
		{
			const ShaderBus::lane* l = ShaderBus::at(i);
			if (!l)
				continue;

			string512 tags;
			tags[0] = 0;
			if (!l->rows_bound.empty() || l->rows_declared > 1)
				xr_sprintf(tags, " rows %u/%u", u32(l->rows_bound.size()), l->rows_declared);
			if (l->kind == ShaderBus::kind_uint)
				xr_strcat(tags, " uint");
			if (0 == strncmp(l->id.c_str(), "obj_", 4))
			{
				string32 objects;
				xr_sprintf(objects, " objects %u", l->objects);
				xr_strcat(tags, objects);
			}
			if (l->texture_bound.size())
			{
				string512 texture;
				xr_sprintf(texture, " texture '%s'", l->texture_bound.c_str());
				xr_strcat(tags, texture);
			}

			string256 value;
			if (l->registered)
				Msg("[SHADER-BUS] bus_%s owner '%s' = %s %s [%s changes %d writes %d bound frame %d]%s",
				    l->id.c_str(), l->owner.c_str(), ShaderBus::value_text(l, l->bound, value), l->description.c_str(),
				    l->is_forced ? "forced" : "registered", l->changes, l->writes, l->bound_frame, tags);
			else
				Msg("[SHADER-BUS] bus_%s declared by shaders, not registered [%s changes %d writes %d bound frame %d]%s",
				    l->id.c_str(), l->is_forced ? "forced" : "declared", l->changes, l->writes, l->bound_frame, tags);
		}

		for (u32 i = 0; i < sizeof(legacy_lanes) / sizeof(legacy_lanes[0]); ++i)
			Msg("[SHADER-BUS] %s legacy = (%f, %f, %f, %f)", legacy_lanes[i].name,
			    legacy_lanes[i].value->x, legacy_lanes[i].value->y,
			    legacy_lanes[i].value->z, legacy_lanes[i].value->w);
	}
};

class CCC_BusGet : public IConsole_Command
{
public:
	CCC_BusGet(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		if (!args || !args[0])
		{
			Msg("~ [SHADER-BUS] usage bus_get <id>");
			return;
		}

		Fvector4 v;
		if (!ShaderBus::get(args, v))
		{
			Msg("~ [SHADER-BUS] no lane with id %s", args);
			return;
		}
		const ShaderBus::lane* l = ShaderBus::find(args);
		string256 value;
		Msg("[SHADER-BUS] bus_%s = %s", args, ShaderBus::value_text(l, v, value));
		if (l && 0 == strncmp(l->id.c_str(), "obj_", 4))
			Msg("[SHADER-BUS] bus_%s is the default, %u objects have their own value", args, l->objects);
		if (l && l->texture_bound.size())
			Msg("[SHADER-BUS] $user$bus_%s shows '%s'", args, l->texture_bound.c_str());

		// rows past row 0 that have a value, up to sixteen in all
		const u32 rows = l ? _min(u32(l->rows_bound.size()), 16u) : 0;
		for (u32 r = 1; r < rows; ++r)
			Msg("[SHADER-BUS] bus_%s[%u] = %s", args, r, ShaderBus::value_text(l, l->rows_bound[r], value));
	}

	virtual void Info(TInfo& I) { xr_strcpy(I, "lane id"); }
};

class CCC_BusForce : public IConsole_Command
{
public:
	CCC_BusForce(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		string64 id;
		id[0] = 0;

		Fvector4 v;
		if (!args || 1 != sscanf(args, "%63s", id))
		{
			Msg("~ [SHADER-BUS] usage bus_force <id> x y z w");
			return;
		}

		// a uint lane takes four unsigned values bit for bit
		const ShaderBus::lane* l = ShaderBus::find(id);
		if (l && l->kind == ShaderBus::kind_uint)
		{
			u32 raw[4];
			if (5 != sscanf(args, "%63s %u %u %u %u", id, &raw[0], &raw[1], &raw[2], &raw[3]))
			{
				Msg("~ [SHADER-BUS] usage bus_force <id> a b c d, four unsigned values on a uint lane");
				return;
			}
			CopyMemory(&v, raw, sizeof(raw));
		}
		else
		{
			if (5 != sscanf(args, "%63s %f %f %f %f", id, &v.x, &v.y, &v.z, &v.w))
			{
				Msg("~ [SHADER-BUS] usage bus_force <id> x y z w");
				return;
			}

			if (!_finite(v.x) || !_finite(v.y) || !_finite(v.z) || !_finite(v.w))
			{
				Msg("~ [SHADER-BUS] bus_force needs finite values");
				return;
			}
		}

		if (!ShaderBus::force(id, v))
		{
			Msg("~ [SHADER-BUS] no lane with id %s", id);
			return;
		}
		string256 value;
		Msg("[SHADER-BUS] bus_%s forced to %s", id, ShaderBus::value_text(l, v, value));
	}

	virtual void Info(TInfo& I) { xr_strcpy(I, "lane id and four floats"); }
};

class CCC_BusRelease : public IConsole_Command
{
public:
	CCC_BusRelease(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		string64 id;
		id[0] = 0;

		if (!args || 1 != sscanf(args, "%63s", id))
		{
			Msg("~ [SHADER-BUS] usage bus_release <id>");
			return;
		}

		if (!ShaderBus::release(id))
		{
			Msg("~ [SHADER-BUS] no lane with id %s", id);
			return;
		}
		Msg("[SHADER-BUS] bus_%s released", id);
	}

	virtual void Info(TInfo& I) { xr_strcpy(I, "lane id"); }
};

#ifdef USE_DX11
#include "../xrRenderDX10/dx10GpuTimeline.h"

class CCC_GpuTimeline : public IConsole_Command
{
public:
	CCC_GpuTimeline(LPCSTR N) : IConsole_Command(N) { bEmptyArgsHandled = TRUE; };

	virtual void Execute(LPCSTR args)
	{
		if (!xr_strcmp(args, "freeze"))
			gpu_timeline::toggle_freeze();
		else if (!xr_strcmp(args, "log"))
			gpu_timeline::request_log();
		else if (!*args || !xr_strcmp(args, "overview") || !xr_strcmp(args, "cpu") || !xr_strcmp(args, "gpu"))
			gpu_timeline::open(args);
		else
			Msg("~ usage: gpu_timeline [overview|cpu|gpu|freeze|log]");
	}

	virtual void Info(TInfo& I)
	{
		xr_strcpy(I, "opens the performance window, on a tab when named, freeze toggles the hold, log writes scope times since the last log and the frame stats");
	}
};

// The window turns recording on, so the cvar never goes to the saved config
class CCC_GpuTimelineRecord : public CCC_Integer
{
public:
	CCC_GpuTimelineRecord(LPCSTR N, int* V) : CCC_Integer(N, V, 0, 1) {}

	virtual void Save(IWriter* F) { ; }
};
#endif

class CCC_Vector4Legacy : public CCC_Vector4
{
public:
	CCC_Vector4Legacy(LPCSTR N, Fvector4* V, const Fvector4 _min, const Fvector4 _max) :
		CCC_Vector4(N, V, _min, _max)
	{
	};

	virtual void Execute(LPCSTR args)
	{
		Fvector4 v;
		if (!parse(args, v))
		{
			InvalidSyntax();
			return;
		}
		value->set(v);

		LPCSTR caller = Console->ScriptCaller();
		LPCSTR writer = caller[0] ? caller : (Device.b_is_Ready ? "console" : Console->ConfigFile);
		ShaderBus::note_legacy_write(cName, writer);
	}
};

//-----------------------------------------------------------------------
void xrRender_initconsole()
{
	CMD3(CCC_Preset, "_preset", &ps_Preset, qpreset_token);

	CMD4(CCC_Integer, "rs_skeleton_update", &psSkeletonUpdate, 2, 128);
	CMD1(CCC_DumpResources,		"dump_resources");

	CMD4(CCC_Float, "r__dtex_range", &r__dtex_range, 5, 175);

	// Common
	CMD1(CCC_Screenshot, "screenshot");

	//	Igor: just to test bug with rain/particles corruption
	CMD1(CCC_RestoreQuadIBData, "r_restore_quad_ib_data");
#ifdef DEBUG
#if RENDER!=R_R1
#if !defined(USE_VK)
	CMD1(CCC_BuildSSA,	"build_ssa"				);
#endif
#endif
	CMD4(CCC_Integer,	"r__lsleep_frames",		&ps_r__LightSleepFrames,	4,		30		);
	CMD4(CCC_Float,		"r__ssa_glod_start",	&ps_r__GLOD_ssa_start,		128,	512		);
	CMD4(CCC_Float,		"r__ssa_glod_end",		&ps_r__GLOD_ssa_end,		16,		96		);
	CMD4(CCC_Float,		"r__wallmark_shift_pp",	&ps_r__WallmarkSHIFT,		0.0f,	1.f		);
	CMD4(CCC_Float,		"r__wallmark_shift_v",	&ps_r__WallmarkSHIFT_V,		0.0f,	1.f		);
#endif // DEBUG
	CMD1(CCC_ModelPoolStat,"stat_models"		);
#ifdef USE_DX11
	CMD2(CCC_GpuTimelineRecord, "r__gpu_timeline", &ps_r__gpu_timeline);
	CMD1(CCC_GpuTimeline, "gpu_timeline");
#endif
	CMD4(CCC_Float, "r__wallmark_ttl", &ps_r__WallmarkTTL, 1.0f, 10.f*60.f);

	CMD4(CCC_Integer, "r__supersample", &ps_r__Supersample, 1, 8);

	Fvector tw_min, tw_max;

	CMD4(CCC_Float, "r__geometry_lod", &ps_r__LOD, 0.1f, 2.5f);
	//.	CMD4(CCC_Float,		"r__geometry_lod_pow",	&ps_r__LOD_Power,			0,		2		);

	//.	CMD4(CCC_Float,		"r__detail_density",	&ps_r__Detail_density,		.05f,	0.99f	);
	CMD4(CCC_Float, "r__detail_density", &ps_current_detail_density/*&ps_r__Detail_density*/, 0.04f/*.2f*/, 1.f);
	//AVO: extended from 0.2 to 0.04 and replaced variable
	CMD4(CCC_Float, "r__detail_height", &ps_current_detail_height, 0.5f, 2.0f);
	CMD1(CCC_DetailsReload, "details_reload");

#ifdef DEBUG
	CMD4(CCC_Float,		"r__detail_l_ambient",	&ps_r__Detail_l_ambient,	.5f,	.95f	);
	CMD4(CCC_Float,		"r__detail_l_aniso",	&ps_r__Detail_l_aniso,		.1f,	.5f		);

	CMD4(CCC_Float,		"r__d_tree_w_amp",		&ps_r__Tree_w_amp,			.001f,	1.f		);
	CMD4(CCC_Float,		"r__d_tree_w_rot",		&ps_r__Tree_w_rot,			.01f,	100.f	);
	CMD4(CCC_Float,		"r__d_tree_w_speed",	&ps_r__Tree_w_speed,		1.0f,	10.f	);

	tw_min.set			(EPS,EPS,EPS);
	tw_max.set			(2,2,2);
	CMD4(CCC_Vector3,	"r__d_tree_wave",		&ps_r__Tree_Wave,			tw_min, tw_max	);
#endif // DEBUG

	// R4's default is GPU-only (RAM textures off). R5 clears the mask, so its
	// RAM-first texture path is on by default; r__no_ram_textures 1 restores
	// GPU-only and -noramtex is an unconditional override.
#if defined(USE_VK)
	ps_r__common_flags.set(RFLAG_NO_RAM_TEXTURES, FALSE);
#else
	// no RAM textures should be enabled by default on R3/R4
	if (RENDER == R_R3 || RENDER == R_R4)
		ps_r__common_flags.set(RFLAG_NO_RAM_TEXTURES, TRUE);
#endif

	CMD4(CCC_IntegerNoSave, "r__occq_debug", &occq_debug, 0, 1);

	CMD3(CCC_Mask, "r__no_ram_textures", &ps_r__common_flags, RFLAG_NO_RAM_TEXTURES);
	CMD3(CCC_Mask, "r__hom_dynamic", &ps_r__common_flags, RFLAG_HOM_DYNAMIC);
	CMD2(CCC_tf_Aniso, "r__tf_aniso", &ps_r__tf_Anisotropic); //	{1..16}
	CMD2(CCC_tf_MipBias, "r__tf_mipbias", &ps_r__tf_Mipbias); // {-3 +3}
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	//	Paired texture mip/LOD evidence, identical grammar and record schema on
	//	R3/R4 and R5 - see CCC_TexLod for the field contract.
	//
	//	TODO (operator-approved, scheduled): DROP this registration once the
	//	texture-LOD investigation closes. It is deliberately kept for now
	//	because it is the only paired R3/R4-vs-R5 mip evidence we have, and the
	//	investigation is live: the current capture shows 3,696 of 7,378 load
	//	admissions pressure-degraded by 13,978 mip-instances with zero
	//	promotion requests all session, and this command is how the DX side of
	//	that comparison gets measured at all.
	//
	//	It is retained KNOWINGLY out of contract: every other addition to a
	//	shared/R4-facing file is either compile-time USE_VK-gated or gated on
	//	-dxdebug, and this one is neither - it registers a console command on
	//	shipping DX builds. The exposure is bounded (operator-invoked,
	//	read-only, prints and returns; it mutates no render state and runs on
	//	no draw path), which is why it was allowed to stand rather than being
	//	reverted with the other DX-visible divergences this audit found.
	//	When the texture work concludes, this whole block goes.
	CMD1(CCC_TexLod, "r__tex_lod");
	//	Filters the periodic per-texture records (R_Backend_Runtime.cpp) to
	//	the observed textures whose name contains this substring, in addition
	//	to the usual worst-N. Empty = unchanged behaviour. Same command and
	//	same semantics on both backends, so one setting makes the two logs
	//	line-comparable for a named asset without per-asset operator typing.
	//	Scheduled for removal with the r__tex_lod block above.
	CMD3(CCC_String, "r__tex_lod_watch", r__tex_lod_watch, sizeof(r__tex_lod_watch));
#endif
	CMD4(CCC_Float, "r__ssao_strength", &ps_r__ssao_strength, 0.f, 2.f); // r5-only AO strength
#if defined(USE_VK)
	//	R5 debug / bisect switches. CCC_IntegerNoSave: a diagnostic bypass must not
	//	survive a restart - see the class comment for the measured cost of it
	//	latching into user.ltx. USE_VK-only: R1-R4 have no consumer for any of them
	//	(the variables stay defined above for the shared extern declarations).
	CMD4(CCC_IntegerNoSave, "r__vkdebug_smap", &r__vkdebug_smap, 0, 1); // r5-only: 0 = skip the sun shadow pass (cost measurement)
	CMD4(CCC_IntegerNoSave, "r__vk_sunshafts_debug", &r__vk_sunshafts_debug, 0, 1); // r5-only: 1 = show the blurred sun-shaft texture opaque
	CMD4(CCC_IntegerNoSave, "r__vk_pressure_skip", &r__vk_pressure_skip, 0, 1); // r5-only DIAGNOSTIC: 0 = bypass load-time mip degradation, rely on driver paging
	CMD4(CCC_IntegerNoSave, "r__vk_light_scissor", &r__vk_light_scissor, 0, 1); // r5-only: 0 = disable the per-light scissor bound (every light fullscreen)
	CMD4(CCC_IntegerNoSave, "r__vk_point_unshadowed", &r__vk_point_unshadowed, 0, 1); // r5-only A/B: point lights via the unshadowed sphere
	//	Buffer visualiser: see the mode table at r__vkdebug_gbuffer's definition.
	CMD4(CCC_IntegerNoSave, "r__vkdebug_gbuffer", &r__vkdebug_gbuffer, 0, 15);
	CMD4(CCC_IntegerNoSave, "r__vkdebug_elision", &r__vkdebug_elision, 0, 1); // 0 = no draw-state memo
	CMD4(CCC_IntegerNoSave, "r__vkdebug_rainpasses", &r__vkdebug_rainpasses, 0, 3); // r5-only: 0=rain passes off, 1=E1, 2=E1+E2, 3=all
	CMD4(CCC_IntegerNoSave, "r__vkdebug_ssfx_mask", &r__vkdebug_ssfx_mask, 0, 63); // r5-only: bit SKIPS a stage - 1=ssr 2=il 4=blur 8=dof 16=sss_ext 32=gasmask
	CMD4(CCC_IntegerNoSave, "vkwater_skip", &ps_r_vkwater_skip, 0, 1);
	CMD1(CCC_R5_Sentinels, "r5_sentinels"); // r5-only: dump the Phase 0 failure-sentinel + validation counters on demand
	CMD1(CCC_VK_Stats, "vk_stats"); // r5-only: one-second Vulkan draw/CPU/pipeline/ring performance window
	CMD1(CCC_VK_Residency, "vk_residency"); // r5-only: RES-01 manual mip-residency demotion/promotion proof
#else
	//	Inert here: the VK-only monitors below are persisted by R5 (vk_stats on) and
	//	an R4 session sharing user.ltx would otherwise print "Unknown command" on
	//	every launch and drop the line on save.
	CMD2(CCC_VkOnlyInert, "vk_stats", true);
	CMD2(CCC_VkOnlyInert, "vk_residency", false);
#endif
#if RENDER == R_R4 || RENDER == R_R5
	//	Extra-heavy -dxdebug probes (RenderDebug::VerboseEnabled); never persisted.
	CMD4(CCC_IntegerNoSave, "r__debug_verbose", &r__debug_verbose, 0, 1);
#endif
	//	Persistent R5 tuning, registered in EVERY renderer EXE: R4 and R5 share
	//	appdata/user.ltx, and an EXE that does not know a command prints
	//	"! Unknown command" on load and drops the line when it saves, silently
	//	wiping the other renderer's setting. The variables are plain ints/floats
	//	defined above, so R1-R4 carry them inertly.
	CMD4(CCC_Integer, "r__vk_residency_auto", &r__vk_residency_auto, 0, 1); // r5-only: RES-01 demand-aware residency controller, default ON (0 = A/B diagnostic)
	CMD4(CCC_Integer, "r__vk_skin_bone_ubo", &r__vk_skin_bone_ubo, 0, 1);
	CMD4(CCC_Integer, "r__vk_skin_bone_cache", &r__vk_skin_bone_cache, 0, 1);
	CMD4(CCC_Integer, "r__vk_grade_windowed", &r__vk_grade_windowed, 0, 1); // r5-only: 1 = also grade windowed/borderless (0 = DX11 parity, SetGammaControl is fullscreen-only)
	CMD4(CCC_Float, "r__vk_streaming_budget", &r__vk_streaming_budget, 0.10f, 1.00f); // r5-only: ceiling as a fraction of PHYSICAL device-local heap - see r__vk_streaming_budget's own definition comment
	CMD2(CCC_IntegerLockedOff, "r__vk_const_writethrough", &r__vk_const_writethrough); // locked to 0: large-block write-through measured ~22 ms slower
	CMD4(CCC_Integer, "r__vk_prewarm_ms", &r__vk_prewarm_ms, 0, 10000); // r5-only: level-load pipeline pre-warm budget in ms, 0 = off
	CMD4(CCC_Integer, "r__vk_ram_payload_mb", &r__vk_ram_payload_mb, 0, 65536); // r5-only: cap on parked decoded-DDS payloads in MB (default 1536), 0 = no byte cap
	CMD4(CCC_Integer, "r__blood_decals_on_objects", &r_blood_decals_on_objects, 0, 1);

	// R1
	CMD4(CCC_Float, "r1_ssa_lod_a", &ps_r1_ssaLOD_A, 16, 96);
	CMD4(CCC_Float, "r1_ssa_lod_b", &ps_r1_ssaLOD_B, 16, 64);
	CMD4(CCC_Float, "r1_lmodel_lerp", &ps_r1_lmodel_lerp, 0, 0.333f);
	CMD3(CCC_Mask, "r1_dlights", &ps_r1_flags, R1FLAG_DLIGHTS);
	CMD4(CCC_Float, "r1_dlights_clip", &ps_r1_dlights_clip, 10.f, 150.f);
	CMD4(CCC_Float, "r1_pps_u", &ps_r1_pps_u, -1.f, +1.f);
	CMD4(CCC_Float, "r1_pps_v", &ps_r1_pps_v, -1.f, +1.f);


	// R1-specific
	CMD4(CCC_Integer, "r1_glows_per_frame", &ps_r1_GlowsPerFrame, 2, 32);
	CMD3(CCC_Mask, "r1_detail_textures", &ps_r2_ls_flags, R1FLAG_DETAIL_TEXTURES);

	CMD4(CCC_Float, "r1_fog_luminance", &ps_r1_fog_luminance, 0.2f, 5.f);

	// Software Skinning
	// 0 - disabled (renderer can override)
	// 1 - enabled
	// 2 - forced hardware skinning (renderer can not override)
	CMD4(CCC_Integer, "r1_software_skinning", &ps_r1_SoftwareSkinning, 0, 2);

	// R2
	CMD4(CCC_Float, "r2_ssa_lod_a", &ps_r2_ssaLOD_A, 16, 96);
	CMD4(CCC_Float, "r2_ssa_lod_b", &ps_r2_ssaLOD_B, 32, 96);

	// R2-specific
	CMD2(CCC_R2GM, "r2em", &ps_r2_gmaterial);
	CMD3(CCC_Mask, "r2_tonemap", &ps_r2_ls_flags, R2FLAG_TONEMAP);
	CMD4(CCC_Float, "r2_tonemap_middlegray", &ps_r2_tonemap_middlegray, 0.0f, 2.0f);
	CMD4(CCC_Float, "r2_tonemap_adaptation", &ps_r2_tonemap_adaptation, 0.01f, 10.0f);
	CMD4(CCC_Float, "r2_tonemap_lowlum", &ps_r2_tonemap_low_lum, 0.0001f, 1.0f);
	CMD4(CCC_Float, "r2_tonemap_amount", &ps_r2_tonemap_amount, 0.0000f, 1.0f);
	CMD4(CCC_Float, "r2_ls_bloom_kernel_scale", &ps_r2_ls_bloom_kernel_scale, 0.05f, 2.f);
	CMD4(CCC_Float, "r2_ls_bloom_kernel_g", &ps_r2_ls_bloom_kernel_g, 1.f, 7.f);
	CMD4(CCC_Float, "r2_ls_bloom_kernel_b", &ps_r2_ls_bloom_kernel_b, 0.01f, 1.f);
	CMD4(CCC_Float, "r2_ls_bloom_threshold", &ps_r2_ls_bloom_threshold, 0.f, 1.f);
	CMD4(CCC_Float, "r2_ls_bloom_speed", &ps_r2_ls_bloom_speed, 0.f, 100.f);
	CMD3(CCC_Mask, "r2_ls_bloom_fast", &ps_r2_ls_flags, R2FLAG_FASTBLOOM);
	CMD4(CCC_Float, "r2_ls_dsm_kernel", &ps_r2_ls_dsm_kernel, .1f, 3.f);
	CMD4(CCC_Float, "r2_ls_psm_kernel", &ps_r2_ls_psm_kernel, .1f, 3.f);
	CMD4(CCC_Float, "r2_ls_ssm_kernel", &ps_r2_ls_ssm_kernel, .1f, 3.f);
	CMD4(CCC_Float, "r2_ls_squality", &ps_r2_ls_squality, .5f, 3.f);

	CMD3(CCC_Mask, "r2_zfill", &ps_r2_ls_flags, R2FLAG_ZFILL);
	CMD4(CCC_Float, "r2_zfill_depth", &ps_r2_zfill, .001f, .5f);
	CMD3(CCC_Mask, "r2_allow_r1_lights", &ps_r2_ls_flags, R2FLAG_R1LIGHTS);

	CMD3(CCC_Mask, "r__actor_shadow", &ps_actor_shadow_flags, RFLAG_ACTOR_SHADOW); //Swartz: actor shadow

	//- Mad Max
	CMD4(CCC_Float, "r2_gloss_factor", &ps_r2_gloss_factor, .001f, 10.f);
	CMD4(CCC_Float, "r2_gloss_min", &ps_r2_gloss_min, .001f, 1.0f);
	//- Mad Max

	CMD3(CCC_Token, "r_screenshot_mode", &ps_r_screenshot_token, screenshot_mode_token);

	CMD3(CCC_Mask, "r2_mt", &ps_r2_ls_flags, R2FLAG_EXP_MT_CALC);

#ifdef DEBUG
	CMD3(CCC_Mask,		"r2_use_nvdbt",			&ps_r2_ls_flags,			R2FLAG_USE_NVDBT);
#endif // DEBUG

	CMD3(CCC_Mask, "r2_sun", &ps_r2_ls_flags, R2FLAG_SUN);
	CMD3(CCC_Mask, "r2_sun_details", &ps_r2_ls_flags, R2FLAG_SUN_DETAILS);
	CMD3(CCC_Mask, "r2_lights_details", &ps_r2_ls_flags, R2FLAG_LIGHTS_DETAILS);
	CMD3(CCC_Mask, "r2_sun_focus", &ps_r2_ls_flags, R2FLAG_SUN_FOCUS);
	//	CMD3(CCC_Mask,		"r2_sun_static",		&ps_r2_ls_flags,			R2FLAG_SUN_STATIC);
	//	CMD3(CCC_Mask,		"r2_exp_splitscene",	&ps_r2_ls_flags,			R2FLAG_EXP_SPLIT_SCENE);
	//	CMD3(CCC_Mask,		"r2_exp_donttest_uns",	&ps_r2_ls_flags,			R2FLAG_EXP_DONT_TEST_UNSHADOWED);
	CMD3(CCC_Mask, "r2_exp_donttest_shad", &ps_r2_ls_flags, R2FLAG_EXP_DONT_TEST_SHADOWED);

	CMD3(CCC_Mask, "r2_sun_tsm", &ps_r2_ls_flags, R2FLAG_SUN_TSM);
	CMD4(CCC_Float, "r2_sun_tsm_proj", &ps_r2_sun_tsm_projection, .001f, 0.8f);
	CMD4(CCC_Float, "r2_sun_tsm_bias", &ps_r2_sun_tsm_bias, -0.5, +0.5);
	CMD4(CCC_Float, "r2_sun_near", &ps_r2_sun_near, 1.f, /*50.f*/150.f); //AVO: extended from 50 to 150
#if RENDER!=R_R1
#if defined(USE_VK)
	CMD2(CCC_SunFar_Inert, "r2_sun_far", &OLES_SUN_LIMIT_27_01_07); //GATE-07: equally inert on every renderer generation, log-only hide - see docs/r5/gate07-inert-controls.md
#else
	CMD4(CCC_Float, "r2_sun_far", &OLES_SUN_LIMIT_27_01_07, 51.f, 180.f);
#endif
#endif
	CMD4(CCC_Float, "r2_sun_near_border", &ps_r2_sun_near_border, .5f, 1.0f);
	CMD4(CCC_Float, "r2_sun_depth_far_scale", &ps_r2_sun_depth_far_scale, 0.5, 1.5);
	CMD4(CCC_Float, "r2_sun_depth_far_bias", &ps_r2_sun_depth_far_bias, -0.5, +0.5);
	CMD4(CCC_Float, "r2_sun_depth_near_scale", &ps_r2_sun_depth_near_scale, 0.5, 1.5);
	CMD4(CCC_Float, "r2_sun_depth_near_bias", &ps_r2_sun_depth_near_bias, -0.5, +0.5);
	CMD4(CCC_Float, "r2_sun_lumscale", &ps_r2_sun_lumscale, -1.0, +3.0);
	CMD4(CCC_Float, "r2_sun_lumscale_hemi", &ps_r2_sun_lumscale_hemi, 0.0, +3.0);
	CMD4(CCC_Float, "r2_sun_lumscale_amb", &ps_r2_sun_lumscale_amb, 0.0, +3.0);

    // demonized: possibility to tune sun color
    CMD4(CCC_Vector3, "r2_sun_lumscale_color", &ps_r2_sun_lumscale_color, Fvector3().set(0, 0, 0), Fvector3().set(1, 1, 1));

	CMD3(CCC_Mask, "r2_aa", &ps_r2_ls_flags, R2FLAG_AA);
	CMD4(CCC_Float, "r2_aa_kernel", &ps_r2_aa_kernel, 0.3f, 0.7f);
	CMD4(CCC_Float, "r2_mblur", &ps_r2_mblur, 0.0f, 1.0f);

	///////lvutner
	CMD4(CCC_Vector4, "r2_mask_control", &ps_r2_mask_control, Fvector4().set(0,0,0,0), Fvector4().set(10,3,1,1));

	tw_min.set(0, 0, 0);
	tw_max.set(1, 2, 1);
	CMD4(CCC_Vector3, "r2_drops_control", &ps_r2_drops_control, tw_min, tw_max);
	CMD3(CCC_Token, "r2_sunshafts_mode", &ps_sunshafts_mode, sunshafts_mode_token);
	CMD4(CCC_Float, "r2_ss_sunshafts_length", &ps_r2_ss_sunshafts_length, .2f, 1.5f);
	CMD4(CCC_Float, "r2_ss_sunshafts_radius", &ps_r2_ss_sunshafts_radius, .5f, 2.f);

	CMD4(CCC_Float, "r2_tnmp_a", &ps_r2_tnmp_a, 0.0f, 20.0f);
	CMD4(CCC_Float, "r2_tnmp_b", &ps_r2_tnmp_b, 0.0f, 20.0f);
	CMD4(CCC_Float, "r2_tnmp_c", &ps_r2_tnmp_c, 0.0f, 20.0f);
	CMD4(CCC_Float, "r2_tnmp_d", &ps_r2_tnmp_d, 0.0f, 20.0f);
	CMD4(CCC_Float, "r2_tnmp_e", &ps_r2_tnmp_e, 0.0f, 20.0f);
	CMD4(CCC_Float, "r2_tnmp_f", &ps_r2_tnmp_f, 0.0f, 20.0f);
	CMD4(CCC_Float, "r2_tnmp_w", &ps_r2_tnmp_w, 0.0f, 20.0f);
	CMD4(CCC_Float, "r2_tnmp_exposure", &ps_r2_tnmp_exposure, 0.0f, 20.0f);
	CMD4(CCC_Float, "r2_tnmp_gamma", &ps_r2_tnmp_gamma, 0.0f, 20.0f);
	CMD4(CCC_Float, "r2_tnmp_onoff", &ps_r2_tnmp_onoff, 0.0f, 1.0f);

	CMD4(CCC_Float, "r4_full_detail_distance_scale", &ps_r4_full_detail_distance_scale, 0.1f, 1.0f);

    CMD4(CCC_Float,   "r4_hdr10_whitepoint_nits", &ps_r4_hdr10_whitepoint_nits,  10.0f, 10000.0f);
    CMD4(CCC_Float,   "r4_hdr10_ui_nits", 		  &ps_r4_hdr10_ui_nits, 	     10.0f, 10000.0f);
    CMD4(CCC_Float,   "r4_hdr10_pda_intensity",   &ps_r4_hdr10_pda_intensity,      0.1, 2);
	CMD4(CCC_Integer, "r4_hdr10_on", 			  &ps_r4_hdr10_on, 				     0, 1);
    CMD4(CCC_Integer, "r4_hdr10_colorspace",	  &ps_r4_hdr10_colorspace, 		     0, 2);

    CMD4(CCC_Integer, "r4_hdr10_tonemapper", 	  		&ps_r4_hdr10_tonemapper,      	      0, 8);
	CMD4(CCC_Integer, "r4_hdr10_tonemap_mode",    		&ps_r4_hdr10_tonemap_mode,    	      0, 1);
	CMD4(CCC_Float,   "r4_hdr10_exposure",        		&ps_r4_hdr10_exposure, 		  	    0.1, 30);
	CMD4(CCC_Float,   "r4_hdr10_contrast",        		&ps_r4_hdr10_contrast, 		  	     -1, 1);
	CMD4(CCC_Float,   "r4_hdr10_contrast_middle_gray",  &ps_r4_hdr10_contrast_middle_gray,    0, 5);
	CMD4(CCC_Float,   "r4_hdr10_saturation", 	  		&ps_r4_hdr10_saturation,      	     -1, 1);
	CMD4(CCC_Float,   "r4_hdr10_brightness", 			&ps_r4_hdr10_brightness,			 -1, 1);
	CMD4(CCC_Float,   "r4_hdr10_gamma",   			    &ps_r4_hdr10_gamma,					0.1, 5);
	CMD4(CCC_Float,   "r4_hdr10_ui_saturation",         &ps_r4_hdr10_ui_saturation,          -1, 1);

	CMD4(CCC_Integer, "r4_hdr10_bloom_on",          &ps_r4_hdr10_bloom_on,          0, 1);
	CMD4(CCC_Integer, "r4_hdr10_bloom_blur_passes", &ps_r4_hdr10_bloom_blur_passes, 1, 32);
	CMD4(CCC_Float,   "r4_hdr10_bloom_blur_scale",  &ps_r4_hdr10_bloom_blur_scale,  0, 1);
	CMD4(CCC_Float,   "r4_hdr10_bloom_intensity",   &ps_r4_hdr10_bloom_intensity,   0, 1);

	CMD4(CCC_Integer, "r4_hdr10_flare_on",              &ps_r4_hdr10_flare_on,                   0, 1);
	CMD4(CCC_Float,   "r4_hdr10_flare_threshold",       &ps_r4_hdr10_flare_threshold,         0.0f, 10.0f);
	CMD4(CCC_Float,   "r4_hdr10_flare_power",           &ps_r4_hdr10_flare_power,             0.0f, 5.0f);
	CMD4(CCC_Integer, "r4_hdr10_flare_ghosts",          &ps_r4_hdr10_flare_ghosts,               0, 10);
	CMD4(CCC_Float,   "r4_hdr10_flare_ghost_dispersal", &ps_r4_hdr10_flare_ghost_dispersal,  0.01f, 5.0f);
	CMD4(CCC_Float,   "r4_hdr10_flare_center_falloff",  &ps_r4_hdr10_flare_center_falloff,    0.1f, 10.0f);
	CMD4(CCC_Float,   "r4_hdr10_flare_halo_scale",      &ps_r4_hdr10_flare_halo_scale,       0.01f, 5.0f);
	CMD4(CCC_Float,   "r4_hdr10_flare_halo_ca",         &ps_r4_hdr10_flare_halo_ca,           0.0f, 20.0f);
	CMD4(CCC_Float,   "r4_hdr10_flare_ghost_ca",        &ps_r4_hdr10_flare_ghost_ca,          0.0f, 20.0f);
	CMD4(CCC_Integer, "r4_hdr10_flare_blur_passes",     &ps_r4_hdr10_flare_blur_passes,          1, 32);
	CMD4(CCC_Float,   "r4_hdr10_flare_blur_scale",      &ps_r4_hdr10_flare_blur_scale,        0.0f, 1.0f);
	CMD4(CCC_Float,   "r4_hdr10_flare_ghost_intensity", &ps_r4_hdr10_flare_ghost_intensity,   0.0f, 1.0f);
	CMD4(CCC_Float,   "r4_hdr10_flare_halo_intensity",  &ps_r4_hdr10_flare_halo_intensity,    0.0f, 1.0f);
	CMD4(CCC_Vector3, "r4_hdr10_flare_lens_color",      &ps_r4_hdr10_flare_lens_color, Fvector3().set(0,0,0), Fvector3().set(1,1,1));

	CMD4(CCC_Integer, "r4_hdr10_sun_on",           &ps_r4_hdr10_sun_on,               0, 1);
	CMD4(CCC_Float,   "r4_hdr10_sun_intensity",    &ps_r4_hdr10_sun_intensity,     1.0f, 100.0f);
	CMD4(CCC_Float,   "r4_hdr10_sun_inner_radius", &ps_r4_hdr10_sun_inner_radius, 0.01f, 1.0f);
	CMD4(CCC_Float,   "r4_hdr10_sun_outer_radius", &ps_r4_hdr10_sun_outer_radius, 0.01f, 1.0f);
	CMD4(CCC_Float,   "r4_hdr10_sun_dawn_begin",   &ps_r4_hdr10_sun_dawn_begin,    0.0f, 24.0f);
	CMD4(CCC_Float,   "r4_hdr10_sun_dawn_end",     &ps_r4_hdr10_sun_dawn_end,      0.0f, 24.0f);
	CMD4(CCC_Float,   "r4_hdr10_sun_dusk_begin",   &ps_r4_hdr10_sun_dusk_begin,    0.0f, 24.0f);
	CMD4(CCC_Float,   "r4_hdr10_sun_dusk_end",     &ps_r4_hdr10_sun_dusk_end,      0.0f, 24.0f);

	CMD4(CCC_Float, "r__exposure", &ps_r2_img_exposure, 0.5f, 4.0f);
	CMD4(CCC_Float, "r__gamma", &ps_r2_img_gamma, 0.5f, 2.2f);
	CMD4(CCC_Float, "r__saturation", &ps_r2_img_saturation, 0.0f, 2.0f);

	tw_min.set(0, 0, 0);
	tw_max.set(1, 1, 1);
	CMD4(CCC_Vector3, "r__color_grading", &ps_r2_img_cg, tw_min, tw_max);

	//Refactor
	Fvector4 twb_min = { 0.f, 0.f, 0.f, 0.f };
	Fvector4 twb_max = { 1.f, 1.f, 1.f, 1.f };
	CMD4(CCC_Vector4, "r__bloom_weight", &ps_pp_bloom_weight, twb_min, twb_max);
	CMD4(CCC_Vector4, "r__bloom_thresh", &ps_pp_bloom_thresh, twb_min, twb_max);
	CMD4(CCC_Integer, "r__nightvision", &ps_r2_nightvision, 0, 3); //For beef's nightvision shader or other stuff

	CMD4(CCC_Integer, "r__fakescope", &scope_fake_enabled, 0, 1); //crookr for fake scope
	CMD4(CCC_Integer, "r__3Dfakescope", &scope_3D_fake_enabled, 0, 1); // Redotix99: for 3D Shader Based Scopes

	CMD4(CCC_Integer, "r__heatvision", &ps_r2_heatvision, 0, 1); //--DSR-- HeatVision
	CMD3(CCC_Mask, "r2_terrain_z_prepass", &ps_r2_ls_flags, R2FLAG_TERRAIN_PREPASS); //Terrain Z Prepass @Zagolski

	//////////other
	CMD3(CCC_Mask, "r2_water_reflections", &ps_r2_anomaly_flags, R2_AN_FLAG_WATER_REFLECTIONS);
	CMD3(CCC_Mask, "r2_mblur_enabled", &ps_r2_anomaly_flags, R2_AN_FLAG_MBLUR);
	CMD3(CCC_Mask, "r__lens_flares", &ps_r2_anomaly_flags, R2_AN_FLAG_FLARES);
	CMD3(CCC_Token, "r2_smaa", &ps_smaa_quality, smaa_quality_token);
	CMD3(CCC_Mask,		"r2_gi",				&ps_r2_ls_flags,			R2FLAG_GI);
	CMD4(CCC_Float,		"r2_gi_clip",			&ps_r2_GI_clip,				EPS,	0.1f	);
	CMD4(CCC_Integer,	"r2_gi_depth",			&ps_r2_GI_depth,			1,		5		);
	CMD4(CCC_Integer,	"r2_gi_photons",		&ps_r2_GI_photons,			8,		256		);
	CMD4(CCC_Float,		"r2_gi_refl",			&ps_r2_GI_refl,				EPS_L,	0.99f	);

	CMD4(CCC_Integer, "r4_atlas", &ps_r4_atlas, 0, 1);
	CMD4(CCC_Float, "r4_atlas_resolution", &ps_r4_atlas_resolution, 0.1f, 1.0f);
	CMD4(CCC_Integer, "r4_atlas_width", &ps_r4_atlas_width, 256, 8192);
	CMD4(CCC_Integer, "r4_atlas_height", &ps_r4_atlas_height, 256, 8192);
	CMD3(CCC_Token, "r4_atlas_msaa", &ps_r4_atlas_msaa, ui_3d_icons_msaa_token);

	//Shader param stuff
	Fvector4 tw2_min = { -100.f, -100.f, -100.f, -100.f };
	Fvector4 tw2_max = { 100.f, 100.f, 100.f, 100.f };
	CMD4(CCC_Vector4Legacy, "shader_param_1", &ps_dev_param_1, tw2_min, tw2_max);
	CMD4(CCC_Vector4Legacy, "shader_param_2", &ps_dev_param_2, tw2_min, tw2_max);
	CMD4(CCC_Vector4Legacy, "shader_param_3", &ps_dev_param_3, tw2_min, tw2_max);
	CMD4(CCC_Vector4Legacy, "shader_param_4", &ps_dev_param_4, tw2_min, tw2_max);
	CMD4(CCC_Vector4Legacy, "shader_param_5", &ps_dev_param_5, tw2_min, tw2_max);
	CMD4(CCC_Vector4Legacy, "shader_param_6", &ps_dev_param_6, tw2_min, tw2_max);
	CMD4(CCC_Vector4Legacy, "shader_param_7", &ps_dev_param_7, tw2_min, tw2_max);
	CMD4(CCC_Vector4Legacy, "shader_param_8", &ps_dev_param_8, tw2_min, tw2_max);

	// Mark Switch
	CMD4(CCC_Integer, "markswitch_current", &ps_markswitch_current, 0, 32);
	CMD4(CCC_Integer, "markswitch_count", &ps_markswitch_count, 0, 32);
	CMD4(CCC_Vector4, "markswitch_color", &ps_markswitch_color, Fvector4().set(0.0, 0.0, 0.0, 0.0), Fvector4().set(1.0, 1.0, 1.0, 1.0));

	// Shader 3D Scopes
    CMD4(CCC_Vector4, "s3ds_param_1", &ps_s3ds_param_1, tw2_min, tw2_max);
    CMD4(CCC_Vector4, "s3ds_param_2", &ps_s3ds_param_2, tw2_min, tw2_max);
    CMD4(CCC_Vector4, "s3ds_param_3", &ps_s3ds_param_3, tw2_min, tw2_max);
    CMD4(CCC_Vector4, "s3ds_param_4", &ps_s3ds_param_4, tw2_min, tw2_max);

	CMD1(CCC_BusList, "bus_list");
	CMD1(CCC_BusGet, "bus_get");
	CMD1(CCC_BusForce, "bus_force");
	CMD1(CCC_BusRelease, "bus_release");

	// Reflex Sights
	CMD4(CCC_Vector4, "reflex_param", &ps_reflex_param, Fvector4().set(0.0, 0.0, 0.0, 0.0), Fvector4().set(1000.0, 1000.0, 1000.0, 1000.0));

	CMD4(CCC_Float, "hud_fov_aim_factor", &hud_fov_aim_factor, 0.0f, 1.0f);

	CMD4(CCC_Integer, "interpolation_based_scope_zoom", &interpolation_based_scope_zoom, 0, 1);

	// Screen Space Shaders
    CMD4(CCC_Integer, "trees_branches_cullmode_none", &trees_branches_cullmode, 0, 1);
    CMD4(CCC_Integer, "trees_trunk_alphamask", &trees_trunk_alphamask, 0, 1);
    CMD4(CCC_Vector4, "ssfx_flowmap_setup", &ps_ssfx_flowmap_setup, Fvector4().set(-1, -1, -1, -1), Fvector4().set(1, 1, 1, 1));
    CMD4(CCC_Vector4, "ssfx_ice", &ps_ssfx_ice, Fvector4().set(0, 0, 0, 0), Fvector4().set(1, 1, 1, 10));
    CMD4(CCC_Vector4, "ssfx_ice_color_close", &ps_ssfx_ice_color_close, Fvector4().set(0, 0, 0, 0), Fvector4().set(1, 1, 1, 2));
    CMD4(CCC_Vector3, "ssfx_ice_color_far", &ps_ssfx_ice_color_far, Fvector3().set(0, 0, 0), Fvector3().set(1, 1, 1));

    CMD4(CCC_Vector3, "ssfx_cascades_resolution", &ps_ssfx_sun_resolution, Fvector3().set(0, 0, 0), Fvector3().set(4096, 4096, 4096));
    CMD4(CCC_Vector3, "ssfx_cascades_delay", &ps_ssfx_sun_delay, Fvector3().set(0, 0, 0), Fvector3().set(5, 5, 5));

    CMD4(CCC_Vector4, "ssfx_dev_1", &ps_ssfx_dev_1, Fvector4().set(-1000, -1000, -1000, -1000), Fvector4().set(1000, 1000, 1000, 1000));
    CMD4(CCC_Vector4, "ssfx_dev_2", &ps_ssfx_dev_2, Fvector4().set(-1000, -1000, -1000, -1000), Fvector4().set(1000, 1000, 1000, 1000));
    CMD4(CCC_Vector4, "ssfx_dev_3", &ps_ssfx_dev_3, Fvector4().set(-1000, -1000, -1000, -1000), Fvector4().set(1000, 1000, 1000, 1000));

#if defined(USE_DX11)

    CMD3(CCC_NvReflex, "ssfx_reflex", &ps_r_nvreflex_token, nvreflex_token);

    CMD3(CCC_DlssPreset_Mode, "ssfx_dlss_preset", &ps_r_dlsspreset_token, dlsspreset_token);
    CMD3(CCC_Upscaler_Qual, "ssfx_upscaler_resolution", &ps_r_upscaler_qual_token, upscaler_qual_token);
    CMD3(CCC_Upscaling_Mode, "ssfx_upscaler", &ps_r_upscaler_token, upscaler_token);
    CMD4(CCC_Float, "ssfx_upscaler_sharp", &ps_ssfx_upscaler_sharp, 0.0f, 2.0f);
    CMD4(CCC_Integer, "ssfx_upscaler_automipmap", &ps_ssfx_upscaler_automipmap, 0, 1);
#else
    //	Inert on this renderer (ssfx_effective_upscaler() is NONE here), registered
    //	only so a user.ltx shared with R4 keeps these lines instead of dropping them
    //	on save and printing "Unknown command" on load.
    CMD3(CCC_Token, "ssfx_dlss_preset", &ps_r_dlsspreset_token, dlsspreset_token);
    CMD3(CCC_Token, "ssfx_upscaler_resolution", &ps_r_upscaler_qual_token, upscaler_qual_token);
    CMD3(CCC_Token, "ssfx_upscaler", &ps_r_upscaler_token, upscaler_token);
    CMD4(CCC_Float, "ssfx_upscaler_sharp", &ps_ssfx_upscaler_sharp, 0.0f, 2.0f);
    CMD4(CCC_Integer, "ssfx_upscaler_automipmap", &ps_ssfx_upscaler_automipmap, 0, 1);
#endif

    CMD4(CCC_Vector4, "ssfx_floravariation", &ps_ssfx_floravariation, Fvector4().set(0, 0, 0, 0), Fvector4().set(10, 1, 10, 1));
	CMD4(CCC_Vector4, "ssfx_taa", &ps_ssfx_taa, Fvector4().set(0, 0, 0, 0), Fvector4().set(1, 1, 2, 1));
	CMD4(CCC_Vector4, "ssfx_motionblur", &ps_ssfx_motionblur, Fvector4().set(1, 0, 0, 0), Fvector4().set(16, 2, 1, 100));
	CMD4(CCC_Float, "ssfx_fog_scattering", &ps_ssfx_fog_scattering, 0, 1);
	CMD4(CCC_Vector4, "ssfx_fog", &ps_ssfx_fog, Fvector4().set(0, 0, 0, 0), Fvector4().set(20, 5, 1, 100));

	CMD4(CCC_Integer, "ssfx_pom_refine", &ps_ssfx_pom_refine, 0, 1);
	CMD4(CCC_Vector4, "ssfx_pom", &ps_ssfx_pom, Fvector4().set(0, 0, 0, 0), Fvector4().set(36, 60, 1, 1));

	CMD4(CCC_Integer, "ssfx_terrain_pom_refine", &ps_ssfx_terrain_pom_refine, 0, 1);
	CMD4(CCC_Integer, "ssfx_terrain_grass_align", &ps_ssfx_terrain_grass_align, 0, 1);
	CMD4(CCC_Float, "ssfx_terrain_grass_slope", &ps_ssfx_terrain_grass_slope, 0, 1);
	CMD4(CCC_Vector4, "ssfx_terrain_pom", &ps_ssfx_terrain_pom, Fvector4().set(0, 0, 0, 0), Fvector4().set(36, 60, 1, 2));

	CMD4(CCC_Integer, "ssfx_bloom_use_presets", &ps_ssfx_bloom_use_presets, 0, 1);
	CMD4(CCC_Vector4, "ssfx_bloom_1", &ps_ssfx_bloom_1, Fvector4().set(1, 1, 0, 0), Fvector4().set(10, 100, 100, 10));
	CMD4(CCC_Vector4, "ssfx_bloom_2", &ps_ssfx_bloom_2, Fvector4().set(1, 0, 0, 0), Fvector4().set(5, 10, 10, 10));
	CMD4(CCC_Vector4, "ssfx_sss_quality", &ps_ssfx_sss_quality, Fvector4().set(1, 1, 0, 0), Fvector4().set(24, 12, 1, 1));
	CMD4(CCC_Vector4, "ssfx_sss", &ps_ssfx_sss, Fvector4().set(0, 0, 0, 0), Fvector4().set(3, 3, 1, 2));

	CMD4(CCC_Float, "ssfx_hud_hemi", &ps_ssfx_hud_hemi, 0.0f, 1.0f);

	CMD4(CCC_Integer, "ssfx_il_quality", &ps_ssfx_il_quality, 16, 64);
	CMD4(CCC_Vector4, "ssfx_il", &ps_ssfx_il, Fvector4().set(0, 0, 0, 0), Fvector4().set(8, 10, 3, 6));
	CMD4(CCC_Vector4, "ssfx_il_setup1", &ps_ssfx_il_setup1, Fvector4().set(0, 0, 0, 0), Fvector4().set(300, 1, 1, 1));

	CMD4(CCC_Integer, "ssfx_ao_quality", &ps_ssfx_ao_quality, 2, 8);
	CMD4(CCC_Vector4, "ssfx_ao", &ps_ssfx_ao, Fvector4().set(0, 0, 0, 0), Fvector4().set(8, 10, 1, 10));
	CMD4(CCC_Vector4, "ssfx_ao_setup1", &ps_ssfx_ao_setup1, Fvector4().set(0, 0, 0, 0), Fvector4().set(300, 1, 1, 1));

	CMD4(CCC_Vector4, "ssfx_water", &ps_ssfx_water, Fvector4().set(1, 0, 0, 0.1), Fvector4().set(8, 1, 1, 5));
	CMD4(CCC_Vector3, "ssfx_water_quality", &ps_ssfx_water_quality, Fvector3().set(0, 0, 0), Fvector3().set(4, 3, 0));
	CMD4(CCC_Vector4, "ssfx_water_setup1", &ps_ssfx_water_setup1, Fvector4().set(0, 0, 0, 0), Fvector4().set(2, 10, 3, 0.1));
	CMD4(CCC_Vector4, "ssfx_water_setup2", &ps_ssfx_water_setup2, Fvector4().set(0, 0, 0, 0), Fvector4().set(1, 10, 1, 1));

	CMD4(CCC_Integer, "ssfx_ssr_quality", &ps_ssfx_ssr_quality, 0, 5);
	CMD4(CCC_Vector4, "ssfx_ssr", &ps_ssfx_ssr, Fvector4().set(1, 0, 0, 0), Fvector4().set(2, 1, 1, 1));
	CMD4(CCC_Vector4, "ssfx_ssr_2", &ps_ssfx_ssr_2, Fvector4().set(0, 0, 0, 0), Fvector4().set(2, 2, 2, 2));

	CMD4(CCC_Vector4, "ssfx_terrain_quality", &ps_ssfx_terrain_quality, Fvector4().set(0, 0, 0, 0), Fvector4().set(40, 0, 0, 0));
	CMD4(CCC_Vector4, "ssfx_terrain_offset", &ps_ssfx_terrain_offset, Fvector4().set(-1, -1, -1, -1), Fvector4().set(1, 1, 1, 1));

	CMD4(CCC_Vector3, "ssfx_shadows", &ps_ssfx_shadows, Fvector3().set(128, 1536, 0), Fvector3().set(1536, 4096, 0));
	CMD4(CCC_Vector4, "ssfx_volumetric", &ps_ssfx_volumetric, Fvector4().set(0, 0, 1.0, 0), Fvector4().set(1.0, 5.0, 5.0, 1.0));

	CMD4(CCC_Vector3, "ssfx_shadow_bias", &ps_ssfx_shadow_bias, Fvector3().set(0, 0, 0), Fvector3().set(1.0, 1.0, 1.0));

	CMD4(CCC_Vector4, "ssfx_lut", &ps_ssfx_lut, Fvector4().set(0.0, 0.0, 0.0, 0.0), tw2_max);

	CMD4(CCC_Vector4, "ssfx_wind_grass", &ps_ssfx_wind_grass, Fvector4().set(0.0, 0.0, 0.0, 0.0), Fvector4().set(20.0, 5.0, 5.0, 5.0));
	CMD4(CCC_Vector4, "ssfx_wind_trees", &ps_ssfx_wind_trees, Fvector4().set(0.0, 0.0, 0.0, 0.0), Fvector4().set(20.0, 5.0, 5.0, 1.0));

	CMD4(CCC_Vector4, "ssfx_florafixes_1", &ps_ssfx_florafixes_1, Fvector4().set(0.0, 0.0, 0.0, 0.0), Fvector4().set(1.0, 1.0, 1.0, 1.0));
	CMD4(CCC_Vector4, "ssfx_florafixes_2", &ps_ssfx_florafixes_2, Fvector4().set(0.0, 0.0, 0.0, 0.0), Fvector4().set(10.0, 1.0, 1.0, 1.0));

	CMD4(CCC_Vector4, "ssfx_wetsurfaces_1", &ps_ssfx_wetsurfaces_1, Fvector4().set(0.01, 0.01, 0.01, 0.01), Fvector4().set(2.0, 2.0, 2.0, 2.0));
	CMD4(CCC_Vector4, "ssfx_wetsurfaces_2", &ps_ssfx_wetsurfaces_2, Fvector4().set(0.01, 0.01, 0.01, 0.01), Fvector4().set(2.0, 2.0, 2.0, 2.0));

	CMD4(CCC_Integer, "ssfx_is_underground", &ps_ssfx_is_underground, 0, 1);
	CMD4(CCC_Integer, "ssfx_gloss_method", &ps_ssfx_gloss_method, 0, 1);
	CMD4(CCC_Vector3, "ssfx_gloss_minmax", &ps_ssfx_gloss_minmax, Fvector3().set(0, 0, 0), Fvector3().set(1.0, 1.0, 1.0));
	CMD4(CCC_Float, "ssfx_gloss_factor", &ps_ssfx_gloss_factor, 0.0f, 1.0f);

	CMD4(CCC_Vector4, "ssfx_lightsetup_1", &ps_ssfx_lightsetup_1, Fvector4().set(0, 0, 0, 0), Fvector4().set(1.0, 1.0, 1.0, 1.0));

	CMD4(CCC_Vector4, "ssfx_hud_drops_1", &ps_ssfx_hud_drops_1, Fvector4().set(0, 0, 0, 0), Fvector4().set(100000, 100, 100, 100));
	CMD4(CCC_Vector4, "ssfx_hud_drops_2", &ps_ssfx_hud_drops_2, Fvector4().set(0, 0, 0, 0), tw2_max);

	CMD4(CCC_Vector4, "ssfx_blood_decals", &ps_ssfx_blood_decals, Fvector4().set(0, 0, 0, 0), Fvector4().set(5, 5, 0, 0));

	CMD4(CCC_Vector4, "ssfx_rain_drops_setup", &ps_ssfx_rain_drops_setup, Fvector4().set(1000, 10, 0, 0), Fvector4().set(5000, 50, 0, 0));
	CMD4(CCC_Vector4, "ssfx_rain_1", &ps_ssfx_rain_1, Fvector4().set(0, 0, 0, 0), Fvector4().set(10, 5, 5, 2));
	CMD4(CCC_Vector4, "ssfx_rain_2", &ps_ssfx_rain_2, Fvector4().set(0, 0, 0, 0), Fvector4().set(1, 10, 10, 10));
	CMD4(CCC_Vector4, "ssfx_rain_3", &ps_ssfx_rain_3, Fvector4().set(0, 0, 0, 0), Fvector4().set(1, 10, 10, 10));

	CMD4(CCC_Vector4, "ssfx_grass_shadows", &ps_ssfx_grass_shadows, Fvector4().set(0, 0, 0, 0), Fvector4().set(3, 1, 100, 100));
	CMD4(CCC_ssfx_cascades, "ssfx_shadow_cascades", &ps_ssfx_shadow_cascades, Fvector3().set(1.0f, 1.0f, 1.0f), Fvector3().set(300, 300, 300));

	CMD4(CCC_Vector4, "ssfx_grass_interactive", &ps_ssfx_grass_interactive, Fvector4().set(0, 0, 0, 0), Fvector4().set(1, 15, 5000, 1));
	CMD4(CCC_Vector4, "ssfx_int_grass_params_1", &ps_ssfx_int_grass_params_1, Fvector4().set(0, 0, 0, 0), Fvector4().set(5, 5, 5, 60));
	CMD4(CCC_Vector4, "ssfx_int_grass_params_2", &ps_ssfx_int_grass_params_2, Fvector4().set(0, 0, 0, 0), Fvector4().set(5, 20, 1, 5));

	CMD4(CCC_Vector4, "ssfx_wpn_dof_1", &ps_ssfx_wpn_dof_1, tw2_min, tw2_max);
	CMD4(CCC_Float, "ssfx_wpn_dof_2", &ps_ssfx_wpn_dof_2, 0, 1);

	//--DSR-- SilencerOverheat_start
	CMD4(CCC_Float, "sil_glow_max_temp", &sil_glow_max_temp, 0.f, 1.f);
	CMD4(CCC_Float, "sil_glow_shot_temp", &sil_glow_shot_temp, 0.f, 1.f);
	CMD4(CCC_Float, "sil_glow_cool_temp_rate", &sil_glow_cool_temp_rate, 0.f, 1.f);
	CMD4(CCC_Vector3, "sil_glow_color", &sil_glow_color, Fvector3().set(0, 0, 0), Fvector3().set(1.0, 1.0, 1.0));
	//--DRS-- SilencerOverheat_end

	CMD4(CCC_Vector3, "dsr_test", &dsr_test, Fvector3().set(-100.f, -100.f, -100.f), Fvector3().set(100.f, 100.f, 100.f));
	CMD4(CCC_Vector3, "dsr_test1", &dsr_test1, Fvector3().set(-100.f, -100.f, -100.f), Fvector3().set(100.f, 100.f, 100.f));
	CMD4(CCC_Vector3, "dsr_test2", &dsr_test2, Fvector3().set(-100.f, -100.f, -100.f), Fvector3().set(100.f, 100.f, 100.f));

	//--DSR-- HeatVision_start
	CMD4(CCC_Integer, "heat_vision_cooldown",	&heat_vision_cooldown, 0, 1);
	CMD4(CCC_Float, "heat_vision_cooldown_time", &heat_vision_cooldown_time, 0, 300000.f);
	CMD4(CCC_Integer, "heat_vision_zombie_cold", &heat_vision_zombie_cold, 0, 1);
	CMD2(CCC_Float,   "heat_vision_mode",		&heat_vision_mode);
	CMD4(CCC_Vector4, "heat_vision_steps",		&heat_vision_steps, tw2_min, tw2_max);
	CMD4(CCC_Vector4, "heat_vision_blurring",	&heat_vision_blurring, tw2_min, tw2_max);
	CMD4(CCC_Vector4, "heat_vision_args_1",		&heat_vision_args_1, tw2_min, tw2_max);
	CMD4(CCC_Vector4, "heat_vision_args_2",		&heat_vision_args_2, tw2_min, tw2_max);
	//--DSR-- HeatVision_end

	CMD4(CCC_Float, "particle_update_mod", &ps_particle_update_coeff, 0.04f, 10.f);

    CMD4(CCC_Float, "r__rain_exp", &r_rain_exp, 0.1f, 5.f);
    CMD4(CCC_Float, "r__rain_k", &r_rain_k, 10.f, 300.f);

	// Geometry optimization
	CMD4(CCC_Integer, "r__optimize_static_geom", &opt_static, 0, 4);
	CMD4(CCC_Integer, "r__optimize_dynamic_geom", &opt_dynamic, 0, 4);
	CMD4(CCC_Integer, "r__portal_traverse_stats", &ps_r__portal_traverse_stats, 0, 1);
	psDeviceFlags2.set(rsOptShadowGeom, TRUE);
	CMD3(CCC_Mask, "r__optimize_shadow_geom", &psDeviceFlags2, rsOptShadowGeom);

	CMD4(CCC_Integer, "r2_shadow_omnipart_vischeck", &ps_r2_shadow_omnipart_vischeck, 0, 1);
	CMD4(CCC_Integer, "r2_wait_sleep", &ps_r2_wait_sleep, 0, 1);
	CMD4(CCC_Integer, "r2_qsync", &ps_r2_qsync, 0, 1);

#ifndef MASTER_GOLD
	CMD4(CCC_Integer,	"r2_dhemi_count",		&ps_r2_dhemi_count,			4,		25		);
	CMD4(CCC_Float,		"r2_dhemi_sky_scale",	&ps_r2_dhemi_sky_scale,		0.0f,	100.f	);
	CMD4(CCC_Float,		"r2_dhemi_light_scale",	&ps_r2_dhemi_light_scale,	0,		100.f	);
	CMD4(CCC_Float,		"r2_dhemi_light_flow",	&ps_r2_dhemi_light_flow,	0,		1.f	);
	CMD4(CCC_Float,		"r2_dhemi_smooth",		&ps_r2_lt_smooth,			0.f,	10.f	);
	CMD3(CCC_Mask,		"rs_hom_depth_draw",	&ps_r2_ls_flags_ext,		R_FLAGEXT_HOM_DEPTH_DRAW);
	CMD3(CCC_Mask,		"r2_shadow_cascede_zcul",&ps_r2_ls_flags_ext,		R2FLAGEXT_SUN_ZCULLING);

#endif // DEBUG

	CMD3(CCC_Mask,		"r2_shadow_cascede_old", &ps_r2_ls_flags_ext,		R2FLAGEXT_SUN_OLD);

	CMD4(CCC_Float, "r2_ls_depth_scale", &ps_r2_ls_depth_scale, 0.5, 1.5);
	CMD4(CCC_Float, "r2_ls_depth_bias", &ps_r2_ls_depth_bias, -0.5, +0.5);

	CMD4(CCC_Float, "r2_parallax_h", &ps_r2_df_parallax_h, .0f, .5f);
	//	CMD4(CCC_Float,		"r2_parallax_range",	&ps_r2_df_parallax_range,	5.0f,	175.0f	);

	CMD4(CCC_Float, "r2_slight_fade", &ps_r2_slight_fade, .2f, 1.f);
    CMD4(CCC_Float, "r2_shadow_lod_min", &ps_r2_shadow_lod_min, 0.f, 1.f);

	tw_min.set(0, 0, 0);
	tw_max.set(1, 1, 1);
	CMD4(CCC_Vector3, "r2_aa_break", &ps_r2_aa_barier, tw_min, tw_max);

	tw_min.set(0, 0, 0);
	tw_max.set(1, 1, 1);
	CMD4(CCC_Vector3, "r2_aa_weight", &ps_r2_aa_weight, tw_min, tw_max);

	//	Igor: Depth of field
	tw_min.set(-10000, -10000, 0);
	tw_max.set(10000, 10000, 10000);
	CMD4(CCC_Dof, "r2_dof", &ps_r2_dof, tw_min, tw_max);
	CMD4(CCC_DofNear, "r2_dof_near", &ps_r2_dof.x, tw_min.x, tw_max.x);
	CMD4(CCC_DofFocus, "r2_dof_focus", &ps_r2_dof.y, tw_min.y, tw_max.y);
	CMD4(CCC_DofFar, "r2_dof_far", &ps_r2_dof.z, tw_min.z, tw_max.z);

	CMD4(CCC_Float, "r2_dof_radius", &ps_r2_dof_kernel_size, .05f, 1.f);
	CMD4(CCC_Float, "r2_dof_sky", &ps_r2_dof_sky, -10000.f, 10000.f);

	ps_r2_ls_flags.set(R2FLAG_DOF, FALSE);
	CMD3(CCC_Mask, "r2_dof_enable", &ps_r2_ls_flags, R2FLAG_DOF);

	//	float		ps_r2_dof_near			= 0.f;					// 0.f
	//	float		ps_r2_dof_focus			= 1.4f;					// 1.4f

	CMD3(CCC_Mask, "r2_volumetric_lights", &ps_r2_ls_flags, R2FLAG_VOLUMETRIC_LIGHTS);
	//	CMD3(CCC_Mask,		"r2_sun_shafts",				&ps_r2_ls_flags,			R2FLAG_SUN_SHAFTS);
	CMD3(CCC_Token, "r2_sunshafts_quality", &ps_r_sun_shafts, qsun_shafts_token);
	CMD3(CCC_SSAO_Mode, "r2_ssao_mode", &ps_r_ssao_mode, qssao_mode_token);
	CMD3(CCC_Token, "r2_ssao", &ps_r_ssao, qssao_token);
	CMD3(CCC_Mask, "r2_ssao_blur", &ps_r2_ls_flags_ext, R2FLAGEXT_SSAO_BLUR); //Need restart
	CMD3(CCC_Mask, "r2_ssao_opt_data", &ps_r2_ls_flags_ext, R2FLAGEXT_SSAO_OPT_DATA); //Need restart
	CMD3(CCC_Mask, "r2_ssao_half_data", &ps_r2_ls_flags_ext, R2FLAGEXT_SSAO_HALF_DATA); //Need restart
	CMD3(CCC_Mask, "r2_ssao_hbao", &ps_r2_ls_flags_ext, R2FLAGEXT_SSAO_HBAO); //Need restart
	CMD3(CCC_Mask, "r2_ssao_hdao", &ps_r2_ls_flags_ext, R2FLAGEXT_SSAO_HDAO); //Need restart
	CMD3(CCC_Mask, "r4_enable_tessellation", &ps_r2_ls_flags_ext, R2FLAGEXT_ENABLE_TESSELLATION); //Need restart
	CMD3(CCC_Mask, "r4_wireframe", &ps_r2_ls_flags_ext, R2FLAGEXT_WIREFRAME); //Need restart
	CMD3(CCC_Mask, "r2_steep_parallax", &ps_r2_ls_flags, R2FLAG_STEEP_PARALLAX);
	CMD3(CCC_Mask, "r2_detail_bump", &ps_r2_ls_flags, R2FLAG_DETAIL_BUMP);

	CMD3(CCC_Token, "r2_sun_quality", &ps_r_sun_quality, qsun_quality_token);

	//	Igor: need restart
	CMD3(CCC_Mask, "r2_soft_water", &ps_r2_ls_flags, R2FLAG_SOFT_WATER);
	CMD3(CCC_Mask, "r2_soft_particles", &ps_r2_ls_flags, R2FLAG_SOFT_PARTICLES);

	//CMD3(CCC_Mask,		"r3_msaa",						&ps_r2_ls_flags,			R3FLAG_MSAA);
	CMD3(CCC_Token, "r3_msaa", &ps_r3_msaa, qmsaa_token);
	//CMD3(CCC_Mask,		"r3_msaa_hybrid",				&ps_r2_ls_flags,			R3FLAG_MSAA_HYBRID);
	//CMD3(CCC_Mask,		"r3_msaa_opt",					&ps_r2_ls_flags,			R3FLAG_MSAA_OPT);

	CMD3(CCC_Mask, "r3_use_dx10_1", &ps_r2_ls_flags, (u32)R3FLAG_USE_DX10_1);
	//CMD3(CCC_Mask,		"r3_msaa_alphatest",			&ps_r2_ls_flags,			(u32)R3FLAG_MSAA_ALPHATEST);
	CMD3(CCC_Token, "r3_msaa_alphatest", &ps_r3_msaa_atest, qmsaa__atest_token);
	CMD3(CCC_Token, "r3_minmax_sm", &ps_r3_minmax_sm, qminmax_sm_token);

	CMD3(CCC_Mask, "r__fast_details_update" ,&ps_r2_ls_flags, R2FLAG_FAST_DETAILS_UPDATE);

#ifdef DETAIL_RADIUS
	CMD4(CCC_detail_radius, "r__detail_radius", &ps_r__detail_radius, 0, 250);
	CMD3(CCC_Mask, "r__clear_models_on_unload", &psDeviceFlags2, rsClearModels); //Alundaio
	CMD3(CCC_Mask, "r__clear_resources_on_unload", &psDeviceFlags2, rsClearAllResources);
	CMD4(CCC_Integer, "r__tex_evict_enabled",    &ps_r__tex_evict_enabled,    0,   1    );
	CMD4(CCC_Integer, "r__tex_evict_age_frames", &ps_r__tex_evict_age_frames, 300, 36000);
	CMD4(CCC_Integer, "r__tex_evict_batch_size", &ps_r__tex_evict_batch_size, 10,  1000 );
	CMD4(CCC_Integer, "r__tex_evict_interval",   &ps_r__tex_evict_interval,   60,  3600 );
	CMD3(CCC_Mask, "r__use_precompiled_shaders", &psDeviceFlags2, rsPrecompiledShaders); //Alundaio
	CMD3(CCC_Mask, "r__enable_grass_shadow", &psDeviceFlags2, rsGrassShadow); //Alundaio
	CMD3(CCC_Mask, "r__no_scale_on_fade", &psDeviceFlags2, rsNoScale); //Alundaio
#endif

	//	Allow real-time fog config reload
#if	(RENDER == R_R3) || (RENDER == R_R4)
#ifdef	DEBUG
	CMD1(CCC_Fog_Reload,"r3_fog_reload");
#endif	//	DEBUG
#endif	//	(RENDER == R_R3) || (RENDER == R_R4)

	CMD3(CCC_Mask, "r3_dynamic_wet_surfaces", &ps_r2_ls_flags, R3FLAG_DYN_WET_SURF);
	CMD4(CCC_Float, "r3_dynamic_wet_surfaces_near", &ps_r3_dyn_wet_surf_near, 10, 70);
	CMD4(CCC_Float, "r3_dynamic_wet_surfaces_far", &ps_r3_dyn_wet_surf_far, 30, 100);
	CMD4(CCC_Integer, "r3_dynamic_wet_surfaces_sm_res", &ps_r3_dyn_wet_surf_sm_res, 64, 2048);

	CMD3(CCC_Mask, "r3_volumetric_smoke", &ps_r2_ls_flags, R3FLAG_VOLUMETRIC_SMOKE);
	CMD1(CCC_memory_stats, "render_memory_stats");

	CMD4(CCC_Vector4, "vignette_control", &ps_vignette_control, Fvector4().set(0.0f, 0.0f, 0.0f, 0.0f), Fvector4().set(1.0f, 1.0f, 1.0f, 1.0f));

	CMD4(CCC_Integer, "pfx_volumetric_mode", &ps_pfx_volumetric_mode, 0, 1);

    CMD4(CCC_Float, "r__ssa_discard", &ps_r__ssaDISCARD, 0.f, 50.0f);
    CMD4(CCC_Float, "r__ssa_discard_exp", &ps_r__ssaDISCARD_exp, 0.1f, 3.0f);
    CMD4(CCC_Float, "r__ssa_discard_fade_k", &ps_r__ssaDISCARD_fade_k, 1.f, 4.0f);

	//	CMD3(CCC_Mask,		"r2_sun_ignore_portals",		&ps_r2_ls_flags,			R2FLAG_SUN_IGNORE_PORTALS);
    CMD4(CCC_Integer, "r_particles_real_dt", &ps_r2_particle_dt, 0, 1);
}
#endif
