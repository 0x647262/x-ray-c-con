//	r5_rendertarget_internal.h - declarations shared between the r5_rendertarget*.cpp
//	translation units. Private to them: include it after stdafx.h and
//	r5_rendertarget.h, never from anywhere else.
//
//	Objects with constructors or destructors (ref_texture, ref_geom,
//	R_constant_table) stay file-static in the one translation unit that owns
//	them and are reached through the accessors below; only plain pointers and
//	handles are declared extern here. Their teardown stays in the owner's
//	release function, called from CRenderTarget::Destroy() in the original order.

#pragma once

//	Defined in r5_rendertarget.cpp.
extern SVS* g_comp_vs;
extern VkShaderModule g_ssfxvolcombine_ps;
extern SVS* g_ssfxvolcombine_vs;
extern vkState* g_ssfxvolcombine_state;
extern STextureList* g_ssfxvolcombine_tex;

//	Defined in r5_rendertarget.cpp.
ref_texture& r5_shared_env0();
ref_texture& r5_shared_env1();
R_constant_table& r5_shared_ssfxvolcombine_table();

//	Defined in r5_rendertarget.cpp.
void r5_set_single_RT(ID3DRenderTargetView* rt, ID3DDepthStencilView* zb);
void r5_set_dual_RT(ID3DRenderTargetView* rt0, ID3DRenderTargetView* rt1, ID3DDepthStencilView* zb);
void r5_screen_quad_draw(float w, float h, const Fvector2& p0, const Fvector2& p1,
	u32 C, float z = EPS_S);
void r5_set_pass(ID3DState* state, VkShaderModule ps, LPCSTR name,
	R_constant_table* table, STextureList* tex);
void r5_destroy_module(VkShaderModule& m);
void r5_release_state(vkState*& s);
void r5_set_sampler(SimulatorStates& code, u32 slot, u32 filter,
	u32 addr = D3DTADDRESS_CLAMP);
VkShaderModule r5_comp_compile(LPCSTR src, LPCSTR target, u32 stage,
	VK_StageReflection& out, R_constant_table& table,
	LPCSTR debug_name,
	const xr_vector<std::pair<shared_str, shared_str>>* defines = nullptr);
SVS* r5_fullscreen_vs();
BOOL r5_pp_prog_samplers(R_constant_table& table, SimulatorStates& code, LPCSTR required);
BOOL r5_pp_fixed_function_state(R_constant_table& table, LPCSTR sampler_req, vkState*& out);

//	Defined in r5_rendertarget_ssfx.cpp.
void r5_ssfxao_shutdown();
STextureList* r5_ssfx_copy_list(const ref_texture& src);
void r5_ssfx_copy_blit(STextureList* src);
BOOL r5_ssfx_copy_direct(const ref_rt& src, const ref_rt& dst);
void r5_ssfxil_shutdown();
void r5_ssfxbloom_shutdown();
void r5_ssfxvolblur_shutdown();
void r5_ssfxssr_shutdown();
void r5_ssfxsss_shutdown();
void r5_ssfxsssext_shutdown();
s8 r5_ssfxsssext_slot_of(CLight_R5* light);
void r5_ssfxwater_shutdown();
void r5_ssfxfog_shutdown();
void r5_ssfxmblur_shutdown();
void r5_ssfxrain_shutdown();
void r5_ssfxtaa_shutdown();
