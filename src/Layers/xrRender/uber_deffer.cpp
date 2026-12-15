#include "stdafx.h"
#include "uber_deffer.h"
void fix_texture_name(LPSTR fn);

#include "dxRenderDeviceRender.h"

#ifdef USE_VK
#include "../xrRenderVK/vkLog.h"
#if defined(USE_VK)
#	include "RenderDebug.h"
#endif
#endif

void uber_deffer(CBlender_Compile& C, bool hq, LPCSTR _vspec, LPCSTR _pspec, BOOL _aref, LPCSTR _detail_replace,
                 bool DO_NOT_FINISH, bool DO_NOT_WRITE)
{
	// Uber-parse
	string256 fname, fnameA, fnameB;
	xr_strcpy(fname, *C.L_textures[0]); //. andy if (strext(fname)) *strext(fname)=0;
	fix_texture_name(fname);
	ref_texture _t;
	_t.create(fname);
	bool bump = _t.bump_exist();

	// detect lmap
	bool lmap = true;
	if (C.L_textures.size() < 3) lmap = false;
	else
	{
		pcstr tex = C.L_textures[2].c_str();
		if (tex[0] == 'l' && tex[1] == 'm' && tex[2] == 'a' && tex[3] == 'p') lmap = true;
		else lmap = false;
	}


	string256 ps, vs, dt;
	strconcat(sizeof(vs), vs, "deffer_", _vspec, lmap ? "_lmh" : "");
	strconcat(sizeof(ps), ps, "deffer_", _pspec, lmap ? "_lmh" : "");
	xr_strcpy(dt, sizeof(dt), _detail_replace ? _detail_replace : (C.detail_texture ? C.detail_texture : ""));

	// detect detail bump
	string256 texDetailBump = {'\0'};
	string256 texDetailBumpX = {'\0'};
	bool bHasDetailBump = false;
	if (C.bDetail_Bump)
	{
		LPCSTR detail_bump_texture = DEV->m_textures_description.GetBumpName(dt).c_str();
		//	Detect and use detail bump
		if (detail_bump_texture)
		{
			bHasDetailBump = true;
			xr_strcpy(texDetailBump, sizeof(texDetailBump), detail_bump_texture);
			xr_strcpy(texDetailBumpX, sizeof(texDetailBumpX), detail_bump_texture);
			xr_strcat(texDetailBumpX, "#");
		}
	}

	if (_aref)
	{
		xr_strcat(ps, "_aref");
	}

	if (!bump)
	{
		fnameA[0] = fnameB[0] = 0;
		xr_strcat(vs, "_flat");
		xr_strcat(ps, "_flat");
		if (hq && (C.bDetail_Diffuse || C.bDetail_Bump))
		{
			xr_strcat(vs, "_d");
			xr_strcat(ps, "_d");
		}
	}
	else
	{
		xr_strcpy(fnameA, _t.bump_get().c_str());
		strconcat(sizeof(fnameB), fnameB, fnameA, "#");
		xr_strcat(vs, "_bump");
		if (hq && C.bUseSteepParallax)
		{
			xr_strcat(ps, "_steep");
		}
		else
		{
			xr_strcat(ps, "_bump");
		}
		if (hq && (C.bDetail_Diffuse || C.bDetail_Bump))
		{
			xr_strcat(vs, "_d");
			if (bHasDetailBump)
				xr_strcat(ps, "_db"); //	bump & detail & hq
			else
				xr_strcat(ps, "_d");
		}
	}

	// HQ
	if (bump && hq)
	{
		xr_strcat(vs, "-hq");
		xr_strcat(ps, "-hq");
	}

	//	Paired VARIANT CENSUS. The flat-vs-bump decision above is the one that
	//	matters for flora: the mounted deffer_tree_branch_aref_bump-hq.ps
	//	writes the flora G-buffer sentinel as a HARDCODED constant
	//	(`float ms = 1.182796f;`), while deffer_tree_branch_aref_flat.ps writes
	//	`ms = xmaterial`, i.e. a RENDERER-SUPPLIED value (L_material.w when
	//	USE_R2_STATIC_SUN is undefined). hmodel.h then classifies on that word
	//	against MAT_FLORA_SENTINEL 1.161290 +/- 0.020, and the flora branch has
	//	a deliberately different ambient (amb floor 0.05 vs 0.4-0.55, env_s
	//	-55%). So a material that selects `_flat` instead of `_bump-hq` is
	//	shaded as a character or a HUD object rather than as foliage.
	//
	//	Neither renderer logged which variant it chose, so "VK and DX pick the
	//	same variant" was an ASSUMPTION - and the operator correctly refused it.
	//	This records the decision and its inputs on both backends in the same
	//	schema so the two logs can be diffed directly.
	//
	//	Keyed on (base texture, vs, ps) so the record carries MATERIAL IDENTITY,
	//	not just which variants exist. Without the texture the census answers
	//	"what was constructed" but cannot answer "did the SAME tree pick a
	//	different variant on each backend", which is the actual question - the
	//	`_bump-hq` pixel shader hardcodes the flora G-buffer sentinel while
	//	`_flat` writes `ms = xmaterial`, so a per-material divergence changes
	//	shading with no shader file differing. Still not a draw trace: this
	//	fires at blender-compile time, so it proves what each MATERIAL was
	//	built with, not what any individual visual drew with.
	//
	//	Bounded: one line per distinct (texture, vs, ps) triple, not per draw.
	//	Blender compilation is load-time work, so the set stays small and this
	//	cannot reach a frame path. Gated per backend; emits nothing on a
	//	default launch.
	{
#if defined(USE_VK)
		const bool dbg = RenderDebug::Enabled();
		LPCSTR who = "VK";
#else
		const bool dbg = !!Core.ParamsData.test(ECoreParams::dxdebug);
		//	This file compiles into xrRender_R2, _R3 and _R4: the DX arm must
		//	select the label from RENDER, not assume R4, or a non-R4 build's
		//	blender-variant decisions get attributed to the wrong generation
		//	in the paired log. #error rather than a silent default - an
		//	unhandled generation must fail the build, not emit a wrong name.
#	if RENDER == R_R4
		LPCSTR who = "R4";
#	elif RENDER == R_R3
		LPCSTR who = "R3";
#	elif RENDER == R_R2
		LPCSTR who = "R2";
#	else
#		error "uber_deffer.cpp variant census: unhandled RENDER generation"
#	endif
#endif
		if (dbg)
		{
			//	Load-time only and single-threaded in practice; a plain static
			//	set is adequate here and avoids adding a lock to shared code.
			static xr_set<xr_string> s_seen;
			//	L_textures[0] is the material's base texture - the stable name
			//	both backends can be matched on. Guarded: some blenders compile
			//	with no texture list at all.
			LPCSTR base_tex = C.L_textures.empty() ? "-" : C.L_textures[0].c_str();
			if (!base_tex)
				base_tex = "-";
			xr_string key(base_tex);
			key += "|";
			key += vs;
			key += "|";
			key += ps;
			if (s_seen.insert(key).second)
#if defined(USE_VK)
				VkLog(ELogCategory::Pipeline, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
#else
				DxLog(ELogCategory::Pipeline, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
#endif
				    "%s variant: tex '%s' vs '%s' ps '%s' | inputs - bump %d, hq %d, aref %d, lmap %d | "
				    "detail_diffuse %d, detail_bump %d, has_detail_bump %d, steep_parallax %d",
				    who, base_tex, vs, ps, int(!!bump), int(!!hq), int(!!_aref), int(lmap),
				    int(!!C.bDetail_Diffuse), int(!!C.bDetail_Bump), int(bHasDetailBump),
				    int(!!C.bUseSteepParallax));
		}
	}

	// Uber-construct
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
#	if defined(USE_DX11) || defined(USE_VK)
	if (bump && hq && RImplementation.o.dx11_enable_tessellation && C.TessMethod != 0)
	{
		char hs[256], ds[256]; // = "DX11\\tess", ds[256] = "DX11\\tess";
		char params[256] = "(";

		if (C.TessMethod == CBlender_Compile::TESS_PN || C.TessMethod == CBlender_Compile::TESS_PN_HM)
		{
			RImplementation.addShaderOption("TESS_PN", "1");
			xr_strcat(params, "TESS_PN,");
		}

		if (C.TessMethod == CBlender_Compile::TESS_HM || C.TessMethod == CBlender_Compile::TESS_PN_HM)
		{
			RImplementation.addShaderOption("TESS_HM", "1");
			xr_strcat(params, "TESS_HM,");
		}

		if (lmap)
		{
			RImplementation.addShaderOption("USE_LM_HEMI", "1");
			xr_strcat(params, "USE_LM_HEMI,");
		}

		if (C.bDetail_Diffuse)
		{
			RImplementation.addShaderOption("USE_TDETAIL", "1");
			xr_strcat(params, "USE_TDETAIL,");
		}

		if (C.bDetail_Bump)
		{
			RImplementation.addShaderOption("USE_TDETAIL_BUMP", "1");
			xr_strcat(params, "USE_TDETAIL_BUMP,");
		}

		xr_strcat(params, ")");

		strconcat(sizeof(vs), vs, "deffer_", _vspec, "_bump", params);
		strconcat(sizeof(ps), ps, "deffer_", _pspec, _aref ? "_aref" : "", "_bump", params);
		strconcat(sizeof(hs), hs, "DX11\\tess", params);
		strconcat(sizeof(ds), ds, "DX11\\tess", params);

		VERIFY(strstr(vs, "bump")!=0);
		VERIFY(strstr(ps, "bump")!=0);
		C.r_TessPass(vs, hs, ds, "null", ps, FALSE);
		RImplementation.clearAllShaderOptions();
		u32 stage = C.r_dx10Sampler("smp_bump_ds");
		if (stage != -1)
		{
			C.i_dx10Address(stage, D3DTADDRESS_WRAP);
			C.i_dx10FilterAnizo(stage, TRUE);
		}
		if (ps_r2_ls_flags_ext.test(R2FLAGEXT_WIREFRAME))
			C.R().SetRS(D3DRS_FILLMODE, D3DFILL_WIREFRAME);
		C.r_dx10Texture("s_tbump", fnameA);
		C.r_dx10Texture("s_tbumpX", fnameB); // should be before base bump
		if (bHasDetailBump)
		{
			C.r_dx10Texture("s_tdetailBumpX", texDetailBumpX);
		}
	}
	else
#	endif
	if (DO_NOT_WRITE) C.r_Pass(vs, ps, FALSE, TRUE, FALSE);
	else C.r_Pass(vs, ps, FALSE);
	//C.r_Sampler		("s_base",		C.L_textures[0],	false,	D3DTADDRESS_WRAP,	D3DTEXF_ANISOTROPIC,D3DTEXF_LINEAR,	D3DTEXF_ANISOTROPIC);
	//C.r_Sampler		("s_bumpX",		fnameB,				false,	D3DTADDRESS_WRAP,	D3DTEXF_ANISOTROPIC,D3DTEXF_LINEAR,	D3DTEXF_ANISOTROPIC);	// should be before base bump
	//C.r_Sampler		("s_bump",		fnameA,				false,	D3DTADDRESS_WRAP,	D3DTEXF_ANISOTROPIC,D3DTEXF_LINEAR,	D3DTEXF_ANISOTROPIC);
	//C.r_Sampler		("s_bumpD",		dt,					false,	D3DTADDRESS_WRAP,	D3DTEXF_ANISOTROPIC,D3DTEXF_LINEAR,	D3DTEXF_ANISOTROPIC);
	//C.r_Sampler		("s_detail",	dt,					false,	D3DTADDRESS_WRAP,	D3DTEXF_ANISOTROPIC,D3DTEXF_LINEAR,	D3DTEXF_ANISOTROPIC);
	C.r_dx10Texture("s_base", C.L_textures[0]);
	C.r_dx10Texture("s_bumpX", fnameB); // should be before base bump
	C.r_dx10Texture("s_bump", fnameA);
	C.r_dx10Texture("s_bumpD", dt);
	C.r_dx10Texture("s_detail", dt);
	if (bHasDetailBump)
	{
		C.r_dx10Texture("s_detailBump", texDetailBump);
		C.r_dx10Texture("s_detailBumpX", texDetailBumpX);
	}
	C.r_dx10Sampler("smp_base");
	C.r_dx10Sampler("smp_linear");
	if (lmap)
	{
		//C.r_Sampler("s_hemi",	C.L_textures[2],	false,	D3DTADDRESS_CLAMP,	D3DTEXF_LINEAR,		D3DTEXF_NONE,	D3DTEXF_LINEAR);
		C.r_dx10Texture("s_hemi", C.L_textures[2]);
		C.r_dx10Sampler("smp_rtlinear");
	}
#else	//	USE_DX10
	if (DO_NOT_WRITE) C.r_Pass(vs, ps, FALSE, TRUE, FALSE);
	else C.r_Pass(vs, ps, FALSE);
	VERIFY(C.L_textures[0].size());
	if (bump)
	{
		VERIFY2(xr_strlen(fnameB), C.L_textures[0].c_str());
		VERIFY2(xr_strlen(fnameA), C.L_textures[0].c_str());
	}
	if (bHasDetailBump)
	{
		VERIFY2(xr_strlen(texDetailBump), C.L_textures[0].c_str());
		VERIFY2(xr_strlen(texDetailBumpX), C.L_textures[0].c_str());
	}
	C.r_Sampler("s_base", C.L_textures[0], false, D3DTADDRESS_WRAP, D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR,
	            D3DTEXF_ANISOTROPIC);
	C.r_Sampler("s_bumpX", fnameB, false, D3DTADDRESS_WRAP, D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTEXF_ANISOTROPIC);
	// should be before base bump
	C.r_Sampler("s_bump", fnameA, false, D3DTADDRESS_WRAP, D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTEXF_ANISOTROPIC);
	C.r_Sampler("s_bumpD", dt, false, D3DTADDRESS_WRAP, D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTEXF_ANISOTROPIC);
	C.r_Sampler("s_detail", dt, false, D3DTADDRESS_WRAP, D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR, D3DTEXF_ANISOTROPIC);
	if (bHasDetailBump)
	{
		C.r_Sampler("s_detailBump", texDetailBump, false, D3DTADDRESS_WRAP, D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR,
		            D3DTEXF_ANISOTROPIC);
		C.r_Sampler("s_detailBumpX", texDetailBumpX, false, D3DTADDRESS_WRAP, D3DTEXF_ANISOTROPIC, D3DTEXF_LINEAR,
		            D3DTEXF_ANISOTROPIC);
	}
	if (lmap)C.r_Sampler("s_hemi", C.L_textures[2], false, D3DTADDRESS_CLAMP, D3DTEXF_LINEAR, D3DTEXF_NONE,
	                     D3DTEXF_LINEAR);
#endif	//	USE_DX10

	if (!DO_NOT_FINISH) C.r_End();
}

#if defined(USE_DX11) || defined(USE_VK)
void uber_shadow(CBlender_Compile& C, LPCSTR _vspec)
{
	// Uber-parse
	string256 fname, fnameA, fnameB;
	xr_strcpy(fname, *C.L_textures[0]); //. andy if (strext(fname)) *strext(fname)=0;
	fix_texture_name(fname);
	ref_texture _t;
	_t.create(fname);
	bool bump = _t.bump_exist();

	// detect lmap
	bool lmap = true;
	if (C.L_textures.size() < 3) lmap = false;
	else
	{
		pcstr tex = C.L_textures[2].c_str();
		if (tex[0] == 'l' && tex[1] == 'm' && tex[2] == 'a' && tex[3] == 'p') lmap = true;
		else lmap = false;
	}


	string256 vs, dt;
	xr_strcpy(dt, sizeof(dt), C.detail_texture ? C.detail_texture : "");

	// detect detail bump
	string256 texDetailBump = {'\0'};
	string256 texDetailBumpX = {'\0'};
	bool bHasDetailBump = false;
	if (C.bDetail_Bump)
	{
		LPCSTR detail_bump_texture = DEV->m_textures_description.GetBumpName(dt).c_str();
		//	Detect and use detail bump
		if (detail_bump_texture)
		{
			bHasDetailBump = true;
			xr_strcpy(texDetailBump, sizeof(texDetailBump), detail_bump_texture);
			xr_strcpy(texDetailBumpX, sizeof(texDetailBumpX), detail_bump_texture);
			xr_strcat(texDetailBumpX, "#");
		}
	}


	if (!bump)
	{
		fnameA[0] = fnameB[0] = 0;
	}
	else
	{
		xr_strcpy(fnameA, _t.bump_get().c_str());
		strconcat(sizeof(fnameB), fnameB, fnameA, "#");
	}

	if (bump && RImplementation.o.dx11_enable_tessellation && C.TessMethod != 0)
	{
		char hs[256], ds[256]; // = "DX11\\tess", ds[256] = "DX11\\tess";
		char params[256] = "(";

		if (C.TessMethod == CBlender_Compile::TESS_PN || C.TessMethod == CBlender_Compile::TESS_PN_HM)
		{
			RImplementation.addShaderOption("TESS_PN", "1");
			xr_strcat(params, "TESS_PN,");
		}

		if (C.TessMethod == CBlender_Compile::TESS_HM || C.TessMethod == CBlender_Compile::TESS_PN_HM)
		{
			RImplementation.addShaderOption("TESS_HM", "1");
			xr_strcat(params, "TESS_HM,");
		}

		if (lmap)
		{
			RImplementation.addShaderOption("USE_LM_HEMI", "1");
			xr_strcat(params, "USE_LM_HEMI,");
		}

		if (C.bDetail_Diffuse)
		{
			RImplementation.addShaderOption("USE_TDETAIL", "1");
			xr_strcat(params, "USE_TDETAIL,");
		}

		if (C.bDetail_Bump)
		{
			RImplementation.addShaderOption("USE_TDETAIL_BUMP", "1");
			xr_strcat(params, "USE_TDETAIL_BUMP,");
		}

		xr_strcat(params, ")");

		strconcat(sizeof(vs), vs, "deffer_", _vspec, "_bump", params);
		strconcat(sizeof(hs), hs, "DX11\\tess", params);
		strconcat(sizeof(ds), ds, "DX11\\tess_shadow", params);

		C.r_TessPass(vs, hs, ds, "null", "dumb", FALSE,TRUE,TRUE,FALSE);
		RImplementation.clearAllShaderOptions();
		C.r_dx10Texture("s_base", C.L_textures[0]);
		C.r_dx10Texture("s_bumpX", fnameB); // should be before base bump
		C.r_dx10Texture("s_bump", fnameA);
		if (bHasDetailBump)
		{
			C.r_dx10Texture("s_detailBump", texDetailBump);
			C.r_dx10Texture("s_detailBumpX", texDetailBumpX);
		}
		u32 stage = C.r_dx10Sampler("smp_bump_ds");
		if (stage != -1)
		{
			C.i_dx10Address(stage, D3DTADDRESS_WRAP);
			C.i_dx10FilterAnizo(stage, TRUE);
		}
		if (ps_r2_ls_flags_ext.test(R2FLAGEXT_WIREFRAME))
			C.R().SetRS(D3DRS_FILLMODE, D3DFILL_WIREFRAME);
	}
	else
		C.r_Pass("shadow_direct_base", "dumb", FALSE,TRUE,TRUE,FALSE);
}
#endif
