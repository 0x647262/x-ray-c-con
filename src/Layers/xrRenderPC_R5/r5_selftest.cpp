// r5_selftest.cpp - -vkselftest: the shader corpus walk, the reflection checks
// and the pipeline build, all run once right after device create.

#include "stdafx.h"
#include "r5_stubs.h"
#include "r5_stubs_internal.h"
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
#include "../xrRender/xrRender_console.h"
//	CDetailManager is a complete type here because the frame heartbeat reports
//	its live batch size and visible slot count.
#include "../xrRender/DetailManager.h"

#include "../../xrEngine/xr_ioc_cmd.h"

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

void r5_reflection_selftest()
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
