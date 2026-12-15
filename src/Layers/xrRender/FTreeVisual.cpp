#include "stdafx.h"
#pragma hdrstop

#include "../../xrEngine/igame_persistent.h"
#include "../../xrEngine/igame_level.h"
#include "../../xrEngine/environment.h"
#include "../../xrEngine/fmesh.h"

#include "../../build_config_defines.h"

#if defined(USE_VK) || RENDER == R_R4
#include "RenderDebug.h"
#endif

#ifdef USE_VK
//	VK_TextureRegistry::Shape() and TexturesVK: the tree-ambient probe's new
//	bound-texture format classification (below) needs the same VkFormat the
//	VK backend actually created the resource with - not a DXGI number, which
//	does not exist on this backend at all.
#include "../xrRenderVK/vkTexture.h"
#endif

#include "ftreevisual.h"

shared_str m_xform;
shared_str m_xform_v;
shared_str c_consts;
shared_str c_wave;
shared_str c_wind;
shared_str c_c_bias;
shared_str c_c_scale;
shared_str c_c_sun;

shared_str c_prev_wave;
shared_str c_prev_wind;

shared_str c_c_PrevBendersPos;
shared_str c_c_BendersPos;
shared_str c_c_BendersSetup;

//	Paired R4/R5 measurement of L_material.w at tree draw time. The mounted
//	common.h resolves the tree PS's `xmaterial` to this constant's .w
//	component whenever USE_R2_STATIC_SUN is not defined (confirmed live by
//	r5_stubs.cpp's permutation probe), and the mounted
//	deffer_tree_branch_aref_flat.ps writes it straight into the G-buffer
//	material word as `ms = xmaterial` for the LQ/distant element - so this
//	is the number that selects hmodel.h's flora ambient branch for those
//	trees. Declared once, shared by the USE_VK and RENDER==R_R4 arms in
//	Render() below, so the two logs are computed by the same code rather
//	than two hand-matched copies - and declared here, well above either
//	call site, specifically to avoid the C3861 "static helper used above
//	its definition" mistake a prior pass shipped unbuilt.
#if defined(USE_VK) || RENDER == R_R4
//	Re-derives apply_lmaterial()'s (r4.h / r5.h) own material word from the
//	CURRENTLY bound s_base sampler, rather than reading back a per-shader
//	constant shadow: the shadow is whatever set_Constants last reseated for
//	whichever table is bound NOW, which is exactly the per-draw staleness
//	class this file's own c_scale/c_bias comment below already documents
//	for the HQ/LQ element-switch boundary. The active-texture lookup here
//	is instead keyed off the sampler binding set_Textures installed for
//	THIS run - the identical lookup apply_lmaterial() itself performed
//	moments earlier for this same run, so a match confirms rather than
//	merely assumes what apply_lmaterial uploaded. Mirrors apply_lmaterial's
//	own mtl_w remap exactly, and its silent-return contract: false when
//	s_base is unbound or carries no active texture.
static bool tree_lmat_read(float& out_mtl_w, float& out_mtl_raw, LPCSTR& out_tex_name, u32& out_slot,
                           CTexture*& out_tex)
{
	out_mtl_w = 0.f;
	out_mtl_raw = 0.f;
	out_tex_name = "<none>";
	out_slot = u32(-1);
	out_tex = nullptr;
	R_constant* C = RCache.get_c("s_base");
	if (!C)
		return false;
	//	out_slot: the descriptor/sampler slot apply_lmaterial's own lookup
	//	(above) is keyed off - exposed so the probe below can print it and
	//	so the UV-probe additions never fabricate a slot-0 default for an
	//	unbound s_base.
	out_slot = u32(C->samp.index);
	CTexture* T = RCache.get_ActiveTexture(out_slot);
	if (!T)
		return false;
	//	out_tex: the SAME CTexture this function already resolved, handed
	//	back so tree_bound_format_class() below queries the identical
	//	object rather than repeating this lookup a second time under a
	//	different draw's binding.
	out_tex = T;
	out_mtl_raw = T->m_material;
	out_mtl_w = (out_mtl_raw < 5.f) ? (out_mtl_raw + .5f) / 4.f : out_mtl_raw;
	out_tex_name = T->cName.c_str() ? T->cName.c_str() : "<none>";
	return true;
}

//	Replicates the mounted gbuffer_stage.h round trip a distant tree's `ms`
//	(== xmaterial == this L_material.w) goes through before hmodel.h ever
//	reads it back: gbuf_pack_hemi_mtl's 5-bit `packed_mtl = uint((mtl /
//	1.333333333) * 31.0)` quantization, then gbuf_unpack_mtl's own
//	`packed_hemi * (1/31.0) * 1.333333333` reconstruction. The pack writes
//	the low 4 bits at G-buffer bits 21-24 and mirrors bit 4 into bit 15;
//	unpack recombines both - a lossless round trip across the 0..31 range
//	`& uint(31)` produces, which is why the single mask-and-rescale below
//	reproduces it exactly without needing the intermediate bit layout.
//	Pure host-side float/integer math - no draw-call, render-state, or
//	resource effect.
static float tree_lmat_roundtrip(float mtl_w)
{
	const double PACK_DIV = 1.333333333;
	const double PACK_LEVELS = 31.0;
	long packed = long((double(mtl_w) / PACK_DIV) * PACK_LEVELS); // HLSL uint(): truncates toward zero
	if (packed < 0)
		packed = 0;
	const u32 packed_mtl = u32(packed) & 31u; // pack's own "& uint(31)" mask
	return float((double(packed_mtl) / PACK_LEVELS) * PACK_DIV);
}

//	hmodel.h's own thresholds (common_brdf.h:23-24,49 in the mounted
//	Atmospherics/SSFX shaders): MAT_FLORA_SENTINEL 1.161290, epsilon 0.020,
//	MAT_HUD_MIN 1.180. `m_terrain` has no CPU-side signal reachable from
//	here, so "hud-or-terrain" below really means "everything hmodel.h would
//	NOT put in the dim flora branch and NOT leave at the default floor" -
//	imprecise on that one further split, exact on the split that matters:
//	whether this tree's material word lands in the flora window at all.
static LPCSTR tree_lmat_branch(float reconstructed)
{
	const float MAT_FLORA_SENTINEL = 1.161290f;
	const float MAT_FLORA_SENTINEL_E = 0.020f;
	const float MAT_HUD_MIN = 1.180f;
	if (_abs(reconstructed - MAT_FLORA_SENTINEL) <= MAT_FLORA_SENTINEL_E)
		return "flora";
	if (reconstructed > MAT_HUD_MIN)
		return "hud-or-terrain";
	return "default";
}

//	Classifies the RESOURCE FORMAT tree_lmat_read's out_tex was actually
//	created with - sRGB vs UNORM decode a TEXTURE2D sample completely
//	differently (sRGB degammas on read), so a mismatch here would darken or
//	lighten every texel with no shader constant anywhere differing, which is
//	exactly the class of bug this UV probe exists to rule in or out. DX
//	reads CTexture's own cached D3D11_TEXTURE2D_DESC (SH_Texture.h's
//	get_Format(), DX-only). VK reads the SAME resource's VkFormat back from
//	VK_TextureRegistry - the registry that actually created the VkImage
//	(vkTexture.cpp), not a value inferred from the DDS header. Domain
//	limited to the compressed/8-bit formats this renderer's own DDS/PNG
//	loaders are known to produce (vkTexture.cpp's DXGI->VkFormat table,
//	r5_stubs.cpp's swapchain SRGB/UNORM pair check) - anything else reports
//	"other" rather than guessing what an unlisted format means.
static LPCSTR tree_bound_format_class(CTexture* T)
{
	if (!T)
		return "n/a";
#if defined(USE_VK)
	u32 w = 0, h = 0, mips = 0, layers = 0, depth = 0, fmt_u = 0;
	if (!TexturesVK.Shape(T->surface_get_raw(), w, h, mips, layers, depth, &fmt_u))
		return "n/a";
	switch (VkFormat(fmt_u))
	{
	case VK_FORMAT_BC1_RGB_SRGB_BLOCK:
	case VK_FORMAT_BC1_RGBA_SRGB_BLOCK:
	case VK_FORMAT_BC2_SRGB_BLOCK:
	case VK_FORMAT_BC3_SRGB_BLOCK:
	case VK_FORMAT_BC7_SRGB_BLOCK:
	case VK_FORMAT_R8G8B8A8_SRGB:
	case VK_FORMAT_B8G8R8A8_SRGB:
		return "srgb";
	case VK_FORMAT_BC1_RGB_UNORM_BLOCK:
	case VK_FORMAT_BC1_RGBA_UNORM_BLOCK:
	case VK_FORMAT_BC2_UNORM_BLOCK:
	case VK_FORMAT_BC3_UNORM_BLOCK:
	case VK_FORMAT_BC7_UNORM_BLOCK:
	case VK_FORMAT_R8G8B8A8_UNORM:
	case VK_FORMAT_B8G8R8A8_UNORM:
		return "unorm";
	default:
		return "other";
	}
#elif RENDER == R_R4
	switch (DXGI_FORMAT(T->get_Format()))
	{
	case DXGI_FORMAT_BC1_UNORM_SRGB:
	case DXGI_FORMAT_BC2_UNORM_SRGB:
	case DXGI_FORMAT_BC3_UNORM_SRGB:
	case DXGI_FORMAT_BC7_UNORM_SRGB:
	case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
	case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
		return "srgb";
	case DXGI_FORMAT_BC1_UNORM:
	case DXGI_FORMAT_BC2_UNORM:
	case DXGI_FORMAT_BC3_UNORM:
	case DXGI_FORMAT_BC7_UNORM:
	case DXGI_FORMAT_R8G8B8A8_UNORM:
	case DXGI_FORMAT_B8G8R8A8_UNORM:
		return "unorm";
	default:
		return "other";
	}
#else
	return "n/a";
#endif
}

//	D3DDECLTYPE -> name for the vertex-source probe below. Shared,
//	backend-agnostic enum (D3DVERTEXELEMENT9 is the cross-renderer
//	declaration format every backend's own resource manager - r4.cpp,
//	r5.cpp - independently builds from the SAME .ogf OGF_GCONTAINER chunk),
//	so one table serves both arms without duplication.
static LPCSTR tree_decltype_name(u32 type)
{
	switch (type)
	{
	case D3DDECLTYPE_FLOAT1: return "float1";
	case D3DDECLTYPE_FLOAT2: return "float2";
	case D3DDECLTYPE_FLOAT3: return "float3";
	case D3DDECLTYPE_FLOAT4: return "float4";
	case D3DDECLTYPE_D3DCOLOR: return "d3dcolor";
	case D3DDECLTYPE_UBYTE4: return "ubyte4";
	case D3DDECLTYPE_SHORT2: return "short2";
	case D3DDECLTYPE_SHORT4: return "short4";
	case D3DDECLTYPE_UBYTE4N: return "ubyte4n";
	case D3DDECLTYPE_SHORT2N: return "short2n";
	case D3DDECLTYPE_SHORT4N: return "short4n";
	case D3DDECLTYPE_USHORT2N: return "ushort2n";
	case D3DDECLTYPE_USHORT4N: return "ushort4n";
	case D3DDECLTYPE_UDEC3: return "udec3";
	case D3DDECLTYPE_DEC3N: return "dec3n";
	case D3DDECLTYPE_FLOAT16_2: return "float16_2";
	case D3DDECLTYPE_FLOAT16_4: return "float16_4";
	case D3DDECLTYPE_UNUSED: return "unused";
	default: return "other";
	}
}

//	The CPU-side vertex source feeding v_tree's `int4 tc : TEXCOORD0`
//	(common_iostructs.h) - the input the tree VS scales by `consts` at
//	deffer_tree_branch_bump-hq.vs:40 before `tc = (I.tc * consts).xy`.
//	Reads SGeometry::dcl->dcl_code, the xr_vector<D3DVERTEXELEMENT9>
//	sh_atomic.h documents as populated on EVERY backend (unlike the DX-only
//	vs_to_layout/dx10_dcl_code members declared above it in SDeclaration) -
//	this visual's OWN rm_geom, built at Load() time by THIS backend's own
//	getVB_Format()/CreateGeom() from the SAME .ogf vertex-format chunk R4
//	and R5 parse independently (r4.cpp/r5.cpp), so a divergence here is a
//	genuine per-backend decode difference, never a presumed one.
static bool tree_tc_vertex_probe(const ref_geom& geom, LPCSTR& out_type, u32& out_offset, u32& out_stream)
{
	out_type = "n/a";
	out_offset = 0;
	out_stream = 0;
	if (!geom || !geom->dcl)
		return false;
	for (const D3DVERTEXELEMENT9& e : geom->dcl->dcl_code)
	{
		if (D3DDECLUSAGE_TEXCOORD == e.Usage && 0 == e.UsageIndex)
		{
			out_type = tree_decltype_name(e.Type);
			out_offset = e.Offset;
			out_stream = e.Stream;
			return true;
		}
	}
	return false;
}
#endif // defined(USE_VK) || RENDER == R_R4


FTreeVisual::FTreeVisual(void)
{
}

FTreeVisual::~FTreeVisual(void)
{
}

void FTreeVisual::Release()
{
	dxRender_Visual::Release();
}

void FTreeVisual::Load(const char* N, IReader* data, u32 dwFlags)
{
	dxRender_Visual::Load(N, data, dwFlags);

	D3DVERTEXELEMENT9* vFormat = NULL;

	// read vertices
	R_ASSERT(data->find_chunk(OGF_GCONTAINER));
	{
		// verts
		u32 ID = data->r_u32();
		vBase = data->r_u32();
		vCount = data->r_u32();
		vFormat = RImplementation.getVB_Format(ID);

		VERIFY(NULL==p_rm_Vertices);

		p_rm_Vertices = RImplementation.getVB(ID);
		p_rm_Vertices->AddRef();

		// indices
		dwPrimitives = 0;
		ID = data->r_u32();
		iBase = data->r_u32();
		iCount = data->r_u32();
		dwPrimitives = iCount / 3;

		VERIFY(NULL==p_rm_Indices);
		p_rm_Indices = RImplementation.getIB(ID);
		p_rm_Indices->AddRef();
	}

	// load tree-def
	R_ASSERT(data->find_chunk(OGF_TREEDEF2));
	{
		data->r(&xform, sizeof(xform));
		data->r(&c_scale, sizeof(c_scale));
		c_scale.rgb.mul(.5f);
		c_scale.hemi *= .5f;
		c_scale.sun *= .5f;
		data->r(&c_bias, sizeof(c_bias));
		c_bias.rgb.mul(.5f);
		c_bias.hemi *= .5f;
		c_bias.sun *= .5f;
		//Msg				("hemi[%f / %f], sun[%f / %f]",c_scale.hemi,c_bias.hemi,c_scale.sun,c_bias.sun);
	}

	// Geom
	rm_geom.create(vFormat, p_rm_Vertices, p_rm_Indices);

	// Get constants
	m_xform = "m_xform";
	m_xform_v = "m_xform_v";
	c_consts = "consts";
	c_wave = "wave";
	c_wind = "wind";
	c_c_bias = "c_bias";
	c_c_scale = "c_scale";
	c_c_sun = "c_sun";

	c_prev_wave = "prev_wave";
	c_prev_wind = "prev_wind";

	c_c_PrevBendersPos = "benders_prevpos";
	c_c_BendersPos = "benders_pos";
	c_c_BendersSetup = "benders_setup";
}

struct FTreeVisual_setup
{
	u32 dwFrame;
	float scale;
	Fvector4 wave;
	Fvector4 wind;

	FTreeVisual_setup()
	{
		dwFrame = 0;
	}

	void calculate()
	{
		dwFrame = Device.dwFrame;

		// Calc wind-vector3, scale
		float tm_rot = PI_MUL_2 * Device.fTimeGlobal / ps_r__Tree_w_rot;

#ifdef TREE_WIND_EFFECT
		CEnvDescriptor& E = *g_pGamePersistent->Environment().CurrentEnv;
		float fValue = E.m_fTreeAmplitudeIntensity;
		wind.set(_sin(tm_rot), 0, _cos(tm_rot), 0);
		wind.normalize();
#if RENDER!=R_R1
		wind.mul(fValue); // dir1*amplitude
#else // R1
		wind.mul(ps_r__Tree_w_amp); // dir1*amplitude
#endif //-RENDER!=R_R1
#else //!TREE_WIND_EFFECT
		wind.set				(_sin(tm_rot),0,_cos(tm_rot),0);	wind.normalize	();	wind.mul(ps_r__Tree_w_amp);	// dir1*amplitude
#endif //-TREE_WIND_EFFECT
		scale = 1.f / float(FTreeVisual_quant);

		// setup constants
		wave.set(ps_r__Tree_Wave.x, ps_r__Tree_Wave.y, ps_r__Tree_Wave.z,
		         Device.fTimeGlobal * ps_r__Tree_w_speed); // wave
		wave.div(PI_MUL_2);
	}
};

#if defined(USE_VK)
//	W7-P2 (Tier 1): R_constant handles for the tree draw, resolved against the
//	table RCache has bound. An R_constant records an offset inside one specific
//	table (see the by-name note in Render), so a handle is valid only for the
//	table it was resolved from; tree_vk_bind() re-resolves all of them whenever
//	CBackend::get_ctable() changes.
//
//	The table is held by reference: a freed table's address can be handed to
//	the next one, and a bare pointer compare would then accept handles into
//	freed storage. The holder is allocated once and never destroyed - a
//	file-scope resptr would release the table during exit, after the shared_str
//	pool its constant names live in may already be gone.
struct FTreeVisual_VKHandles
{
	ref_ctable* hold = nullptr;
	R_constant_table* table = nullptr;
	//	Frame whose invariant constants (consts, wave, wind, prev_wave,
	//	prev_wind, benders_*) are already in `table`'s shadows. Reset on every
	//	re-resolve, so a table switch always rewrites them.
	u32 invariant_frame = u32(-1);
	R_constant* h_m_xform_v = nullptr;
	R_constant* h_m_xform = nullptr;
	R_constant* h_consts = nullptr;
	R_constant* h_wave = nullptr;
	R_constant* h_wind = nullptr;
	R_constant* h_c_scale = nullptr;
	R_constant* h_c_bias = nullptr;
	R_constant* h_c_sun = nullptr;
	R_constant* h_prev_wave = nullptr;
	R_constant* h_prev_wind = nullptr;
	R_constant* h_benders_setup = nullptr;
};
static FTreeVisual_VKHandles s_tree_vk;

static FTreeVisual_VKHandles& tree_vk_bind()
{
	FTreeVisual_VKHandles& H = s_tree_vk;
	R_constant_table* table = RCache.get_ctable();
	if (H.table == table && H.hold)
		return H;
	if (!H.hold)
		H.hold = xr_new<ref_ctable>();
	*H.hold = ref_ctable(table);
	H.table = table;
	H.invariant_frame = u32(-1);
	H.h_m_xform_v = RCache.get_c(m_xform_v);
	H.h_m_xform = RCache.get_c(m_xform);
	H.h_consts = RCache.get_c(c_consts);
	H.h_wave = RCache.get_c(c_wave);
	H.h_wind = RCache.get_c(c_wind);
	H.h_c_scale = RCache.get_c(c_c_scale);
	H.h_c_bias = RCache.get_c(c_c_bias);
	H.h_c_sun = RCache.get_c(c_c_sun);
	H.h_prev_wave = RCache.get_c(c_prev_wave);
	H.h_prev_wind = RCache.get_c(c_prev_wind);
	H.h_benders_setup = RCache.get_c(c_c_BendersSetup);
	return H;
}
#elif RENDER == R_R4 || RENDER == R_R3
//	DX11/DX10 counterpart of the W7-P2 frame stamp above, without the handle
//	cache: R_tree already receives its handles from the table's setup
//	callbacks, and the remaining by-name lookups only run when the invariants
//	are due. Frame-invariant constants (consts, wave, wind, prev_wave,
//	prev_wind, benders_*) live in the bound table's constant-buffer CPU shadow,
//	which Flush re-uploads whole, so they survive the draws between two trees.
//	Any table switch the stamp sees rewrites them (a table A -> B -> A run is
//	rewritten, never skipped). Two tables only share a buffer object when the
//	reflected layouts are identical, and then both want the same values, so a
//	shared object cannot carry a different tree value. DX9 (R1/R2) is excluded:
//	its constant registers are indexed, not per buffer, so another shader can
//	overwrite them between two trees.
//
//	The table is identified by address plus g_handler_gen, which
//	~R_constant_table bumps: a freed table's address can be handed to the next
//	one, but only after a destruction, so the stamp never accepts a recycled
//	address (also across vid_restart). The stamp owns no reference, so it keeps
//	no table or constant buffer alive past the device.
struct TreeInvariantStamp
{
	const R_constant_table* table = nullptr;
	u32 handler_gen = 0;
	u32 frame = u32(-1);
};

static TreeInvariantStamp g_tree_invariant_stamp;

static bool tree_invariants_written(const R_constant_table* table)
{
	const TreeInvariantStamp& stamp = g_tree_invariant_stamp;
	return stamp.table == table && stamp.frame == Device.dwFrame &&
		stamp.handler_gen == g_handler_gen.load(std::memory_order_acquire);
}

static void mark_tree_invariants_written(const R_constant_table* table)
{
	g_tree_invariant_stamp = { table, g_handler_gen.load(std::memory_order_acquire), Device.dwFrame };
}
#endif

void FTreeVisual::Render(float LOD)
{
	static FTreeVisual_setup tvs, prev_tvs;
	if (tvs.dwFrame != Device.dwFrame)
	{
		prev_tvs = tvs; // Save previous frame calculations
		tvs.calculate();
	}
	// setup constants
#if RENDER!=R_R1
	Fmatrix xform_v;
	xform_v.mul_43(RCache.get_xform_view(), xform);
#endif
	float s = ps_r__Tree_SBC;
#if defined(USE_VK)
	//	Handles come from tree_vk_bind(), resolved against the table set_Element
	//	just bound. The per-tree matrices are written every draw; the frame-
	//	invariant set (wind, wave, prev wave/wind, benders) only once per table
	//	and frame, which is what the invariant_frame stamp below enforces.
	FTreeVisual_VKHandles& H = tree_vk_bind();
	RCache.set_c(H.h_m_xform_v, xform_v);
	RCache.set_c(H.h_m_xform, xform);
	const bool invariants_due = H.invariant_frame != Device.dwFrame;
	if (invariants_due)
	{
		H.invariant_frame = Device.dwFrame;
		RCache.set_c(H.h_consts, tvs.scale, tvs.scale, 0, 0);
		RCache.set_c(H.h_wave, tvs.wave);
		RCache.set_c(H.h_wind, tvs.wind);
		RCache.set_c(H.h_prev_wave, prev_tvs.wave);
		RCache.set_c(H.h_prev_wind, prev_tvs.wind);
	}
#else
#	if RENDER!=R_R1
	RCache.tree.set_m_xform_v(xform_v); // matrix
#	endif
	RCache.tree.set_m_xform(xform); // matrix
#	if RENDER == R_R4 || RENDER == R_R3
	//	Per-tree matrices every draw; the frame-invariant set once per table and
	//	frame (see tree_invariants_written).
	const R_constant_table* bound_table = RCache.get_ctable();
	const bool invariants_due = !bound_table || !tree_invariants_written(bound_table);
	if (invariants_due)
	{
		if (bound_table)
			mark_tree_invariants_written(bound_table);
		RCache.tree.set_consts(tvs.scale, tvs.scale, 0, 0); // consts/scale
		RCache.tree.set_wave(tvs.wave); // wave
		RCache.tree.set_wind(tvs.wind); // wind
		RCache.set_c(c_prev_wave, prev_tvs.wave);
		RCache.set_c(c_prev_wind, prev_tvs.wind);
	}
#	else
	RCache.tree.set_consts(tvs.scale, tvs.scale, 0, 0); // consts/scale
	RCache.tree.set_wave(tvs.wave); // wave
	RCache.tree.set_wind(tvs.wind); // wind
	RCache.set_c(c_prev_wave, prev_tvs.wave);
	RCache.set_c(c_prev_wind, prev_tvs.wind);
#	endif
#endif

#if defined(USE_VK)
	s *= 1.3333f;
	RCache.set_c(H.h_c_scale, s * c_scale.rgb.x, s * c_scale.rgb.y, s * c_scale.rgb.z, s * c_scale.hemi);
	RCache.set_c(H.h_c_bias, s * c_bias.rgb.x, s * c_bias.rgb.y, s * c_bias.rgb.z, s * c_bias.hemi);
#elif RENDER!=R_R1
	s *= 1.3333f;
	RCache.tree.set_c_scale(s * c_scale.rgb.x, s * c_scale.rgb.y, s * c_scale.rgb.z, s * c_scale.hemi); // scale
	RCache.tree.set_c_bias(s * c_bias.rgb.x, s * c_bias.rgb.y, s * c_bias.rgb.z, s * c_bias.hemi); // bias
#else
	CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
	RCache.tree.set_c_scale(s * c_scale.rgb.x, s * c_scale.rgb.y, s * c_scale.rgb.z, s * c_scale.hemi); // scale
	RCache.tree.set_c_bias(s * c_bias.rgb.x + desc.ambient.x, s * c_bias.rgb.y + desc.ambient.y,
	                       s * c_bias.rgb.z + desc.ambient.z, s * c_bias.hemi); // bias
#endif
#if defined(USE_VK)
	RCache.set_c(H.h_c_sun, s * c_scale.sun, s * c_bias.sun, 0, 0);
#else
	RCache.tree.set_c_sun(s * c_scale.sun, s * c_bias.sun, 0, 0); // sun
#endif
#if defined(USE_VK) || RENDER == R_R4
	//	Shared by R4 and R5, so the two logs are computed by the same code and
	//	diff line-for-line; only the generation tag differs.
	//
	//	The one quantity the black-tree investigation could not reach from a
	//	log: the VALUES these three uploads carry. Route (deferred tree_st),
	//	constant NAMES and types (every mounted deffer_tree*.vs declares
	//	c_scale/c_bias float4 and c_sun float2), and vertex-input feeding
	//	(155/155 layout records fed every VS input) are all already proven
	//	sound, and no unbound/reflection record names a tree shader anywhere.
	//	So either these numbers are wrong, or the per-vertex I.Nh.w they scale
	//	is - and the shaders compute ambient as `I.Nh.w * c_scale.w + c_bias.w`
	//	with `suno = I.Nh.w * c_sun.x + c_sun.y`, so a zero/near-zero scale or
	//	bias renders a tree black while everything around it lights correctly.
	//	LOD rides along because the symptom is distance-selective: the near
	//	trees look right and the background ones do not, and LOD is what
	//	separates them at the r_dtex_range HQ/LQ element switch this arm's own
	//	comment above already had to fix once.
	//	Gated on -dxdebug (RenderDebug::Enabled) and 1 Hz wall-clock throttled
	//	rather than per-draw: at ~1500 tree draws/frame a per-draw line would be
	//	unreadable and would itself perturb the frame it is measuring.
	{
#if defined(USE_VK)
		LPCSTR const tree_amb_gen = "VK";
#else
		LPCSTR const tree_amb_gen = "R4";
#endif
		static u32 s_tree_amb_next = 0;
		if (RenderDebug::Enabled() && RenderDebug::Throttled(s_tree_amb_next, 1000))
		{
			//	L_material.w at this same draw: apply_lmaterial() (r4.h/r5.h)
			//	already computed and uploaded it moments earlier for this run;
			//	tree_lmat_read() re-derives the identical value from the same
			//	CPU source (s_base's active texture m_material) instead of
			//	reading back the constant's GPU-bound shadow. roundtrip/branch
			//	replicate gbuffer_stage.h's pack/unpack so the printed number
			//	matches what hmodel.h's MAT_FLORA_SENTINEL/MAT_HUD_MIN
			//	classification actually sees.
			float lm_mtl_w = 0.f, lm_mtl_raw = 0.f;
			LPCSTR lm_tex_name = "<none>";
			u32 lm_slot = u32(-1);
			CTexture* lm_tex = nullptr;
			const bool lm_found = tree_lmat_read(lm_mtl_w, lm_mtl_raw, lm_tex_name, lm_slot, lm_tex);
			const float lm_roundtrip = tree_lmat_roundtrip(lm_mtl_w);
			LPCSTR lm_branch = tree_lmat_branch(lm_roundtrip);
			LPCSTR lm_ogf_tex = dbg_texture.c_str() ? dbg_texture.c_str() : "<none>";
			//	bound_slot: the descriptor/sampler slot tree_lmat_read
			//	resolved above, printed as text so an unresolved s_base
			//	reads "n/a" rather than a slot-0 that looks like a real
			//	binding.
			char lm_slot_str[16];
			if (lm_found)
				xr_sprintf(lm_slot_str, sizeof(lm_slot_str), "%u", lm_slot);
			else
				xr_sprintf(lm_slot_str, sizeof(lm_slot_str), "n/a");
			//	bound_fmt: sRGB vs UNORM of the SAME bound texture - see
			//	tree_bound_format_class's own comment.
			LPCSTR lm_fmt = tree_bound_format_class(lm_tex);
			//	vtx_tc: the vertex element actually feeding v_tree's `tc`
			//	input for THIS visual's own geometry - see
			//	tree_tc_vertex_probe's comment.
			LPCSTR tc_type = "n/a";
			u32 tc_offset = 0, tc_stream = 0;
			char tc_offset_str[16], tc_stream_str[16];
			if (tree_tc_vertex_probe(rm_geom, tc_type, tc_offset, tc_stream))
			{
				xr_sprintf(tc_offset_str, sizeof(tc_offset_str), "%u", tc_offset);
				xr_sprintf(tc_stream_str, sizeof(tc_stream_str), "%u", tc_stream);
			}
			else
			{
				xr_sprintf(tc_offset_str, sizeof(tc_offset_str), "n/a");
				xr_sprintf(tc_stream_str, sizeof(tc_stream_str), "n/a");
			}
			RendererLog(ELogCategory::Stats, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    "%s tree ambient: LOD %.3f s %.4f | c_scale rgb(%.3f %.3f %.3f) hemi %.3f sun %.3f | "
			    "c_bias rgb(%.3f %.3f %.3f) hemi %.3f sun %.3f | uploaded hemi_scale %.3f hemi_bias %.3f "
			    "sun_scale %.3f sun_bias %.3f | L_material found %d x_hemi %.6f y_sun %.6f z 0.000000 "
			    "w_mtl %.6f (tex_m_material %.6f roundtrip %.6f branch %s) | mtl_tex '%s' bound_tex '%s' "
			    "bound_slot %s bound_fmt %s | consts (%.6f %.6f %.6f %.6f) | vtx_tc type %s offset %s stream %s",
			    tree_amb_gen, LOD, s,
			    c_scale.rgb.x, c_scale.rgb.y, c_scale.rgb.z, c_scale.hemi, c_scale.sun,
			    c_bias.rgb.x, c_bias.rgb.y, c_bias.rgb.z, c_bias.hemi, c_bias.sun,
			    s * c_scale.hemi, s * c_bias.hemi, s * c_scale.sun, s * c_bias.sun,
			    int(lm_found), RImplementation.o_hemi, RImplementation.o_sun,
			    lm_mtl_w, lm_mtl_raw, lm_roundtrip, lm_branch,
			    lm_ogf_tex, lm_tex_name, lm_slot_str, lm_fmt,
			    tvs.scale, tvs.scale, 0.f, 0.f, tc_type, tc_offset_str, tc_stream_str);
		}
	}
#endif

//	Interactive grass/tree benders (player/character radius-of-influence
//	sway): RCache.set_c/get_ConstantDirect below are the shared by-name
//	constant APIs (R_Backend.h:339, dx10R_Backend_Runtime.h/vkR_Backend_
//	Runtime.h) - nothing here is DX11-only. R5 already compiles the
//	SSFX_INT_GRASS shader define unconditionally (r5_stubs.cpp:476) and
//	already uploads this exact benders_setup/benders_pos/benders_prevpos
//	triple for DETAIL objects (vkDetailManager_VS.cpp:360-391) - the R_R4||
//	R_R3 gate here just never got extended to the TREE mesh variant, so
//	interactive grass sway silently only ever bent DETAIL-slot grass on R5,
//	never actual tree/branch geometry. Renderer-agnostic; R5 included.
#if defined(USE_VK)
	//	W7-P2: the grass benders have the same invariants as the rest of this
	//	set (grass cvars, grass_shader_data and the camera only change in the
	//	update phase), so they are written with the invariant set - once per
	//	table and frame - through the cached handles.
	if (invariants_due && ps_ssfx_grass_interactive.y > 0)
	{
		RCache.set_c(H.h_benders_setup, ps_ssfx_int_grass_params_1);

		// Grass benders data ( Player + Characters )
		IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;
		Fvector4 player_pos = { 0, 0, 0, 0 };
		int BendersQty = _min(16, ps_ssfx_grass_interactive.y + 1);

		// Add Player?
		if (ps_ssfx_grass_interactive.x > 0)
		{
			player_pos.set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);
		}

		void* grass_data = nullptr;
		RCache.get_ConstantDirect(c_c_BendersPos, BendersQty * sizeof(Fvector4) * 2, &grass_data, 0, 0);
		Fvector4* c_grass = static_cast<Fvector4*>(grass_data);
		if (c_grass)
		{
			c_grass[0].set(player_pos);
			c_grass[16].set(0.0f, -99.0f, 0.0f, 1.0f);

			for (int Bend = 1; Bend < BendersQty; Bend++)
			{
				c_grass[Bend].set(GData.pos[Bend].x, GData.pos[Bend].y, GData.pos[Bend].z, GData.radius_curr[Bend]);
				c_grass[Bend + 16].set(GData.dir[Bend].x, GData.dir[Bend].y, GData.dir[Bend].z, GData.str[Bend]);
			}
		}

		void* prev_grass_data = nullptr;
		RCache.get_ConstantDirect(c_c_PrevBendersPos, BendersQty * sizeof(Fvector4) * 2, &prev_grass_data, 0, 0);
		Fvector4* c_prevgrass = static_cast<Fvector4*>(prev_grass_data);
		if (c_prevgrass)
		{
			for (int Bend = 0; Bend < BendersQty; Bend++)
			{
				c_prevgrass[Bend].set(GData.prev_pos[Bend]);
				c_prevgrass[Bend + 16].set(GData.prev_dir[Bend]);
			}
		}
	}
#elif RENDER==R_R4 || RENDER==R_R3

	//	Frame-invariant (see tree_invariants_written), so once per table and frame.
	if (invariants_due && ps_ssfx_grass_interactive.y > 0)
	{
		// Inter grass Settings
		RCache.set_c(c_c_BendersSetup, ps_ssfx_int_grass_params_1);

		// Grass benders data ( Player + Characters )
		IGame_Persistent::grass_data& GData = g_pGamePersistent->grass_shader_data;
		Fvector4 player_pos = { 0, 0, 0, 0 };
		int BendersQty = _min(16, ps_ssfx_grass_interactive.y + 1);

		// Add Player?
		if (ps_ssfx_grass_interactive.x > 0)
		{
			player_pos.set(Device.vCameraPosition.x, Device.vCameraPosition.y, Device.vCameraPosition.z, -1);
		}

		Fvector4* c_grass;
		{
			void* GrassData;
			RCache.get_ConstantDirect(c_c_BendersPos, BendersQty * sizeof(Fvector4) * 2, &GrassData, 0, 0);

			c_grass = (Fvector4*)GrassData;
		}
		VERIFY(c_grass);

		if (c_grass)
		{
			c_grass[0].set(player_pos);
			c_grass[16].set(0.0f, -99.0f, 0.0f, 1.0f);

			for (int Bend = 1; Bend < BendersQty; Bend++)
			{
				c_grass[Bend].set(GData.pos[Bend].x, GData.pos[Bend].y, GData.pos[Bend].z, GData.radius_curr[Bend]);
				c_grass[Bend + 16].set(GData.dir[Bend].x, GData.dir[Bend].y, GData.dir[Bend].z, GData.str[Bend]);
			}
		}

		Fvector4* c_prevgrass;
		{
			void* prevGrassData;
			RCache.get_ConstantDirect(c_c_PrevBendersPos, BendersQty * sizeof(Fvector4) * 2, &prevGrassData, 0, 0);

			c_prevgrass = (Fvector4*)prevGrassData;
		}
		VERIFY(c_prevgrass);

		if (c_prevgrass)
		{
			for (int Bend = 0; Bend < BendersQty; Bend++)
			{
				c_prevgrass[Bend].set(GData.prev_pos[Bend]);
				c_prevgrass[Bend + 16].set(GData.prev_dir[Bend]);
			}
		}
	}
#endif
}

#define PCOPY(a)	a = pFrom->a

void FTreeVisual::Copy(dxRender_Visual* pSrc)
{
	dxRender_Visual::Copy(pSrc);

	FTreeVisual* pFrom = fast_dynamic_cast<FTreeVisual*>(pSrc);

	PCOPY(rm_geom);

	PCOPY(p_rm_Vertices);
	if (p_rm_Vertices) p_rm_Vertices->AddRef();

	PCOPY(vBase);
	PCOPY(vCount);

	PCOPY(p_rm_Indices);
	if (p_rm_Indices) p_rm_Indices->AddRef();

	PCOPY(iBase);
	PCOPY(iCount);
	PCOPY(dwPrimitives);

	PCOPY(xform);
	PCOPY(c_scale);
	PCOPY(c_bias);
}

//-----------------------------------------------------------------------------------
// Stripified Tree
//-----------------------------------------------------------------------------------
FTreeVisual_ST::FTreeVisual_ST(void)
{
}

FTreeVisual_ST::~FTreeVisual_ST(void)
{
}

void FTreeVisual_ST::Release()
{
	inherited::Release();
}

void FTreeVisual_ST::Load(const char* N, IReader* data, u32 dwFlags)
{
	inherited::Load(N, data, dwFlags);
}

void FTreeVisual_ST::Render(float LOD)
{
	inherited::Render(LOD);
	RCache.set_Geometry(rm_geom);
	RCache.Render(D3DPT_TRIANGLELIST, vBase, 0, vCount, iBase, dwPrimitives);
	RCache.stat.r.s_flora.add(vCount);
}

void FTreeVisual_ST::Copy(dxRender_Visual* pSrc)
{
	inherited::Copy(pSrc);
}

//-----------------------------------------------------------------------------------
// Progressive Tree
//-----------------------------------------------------------------------------------
FTreeVisual_PM::FTreeVisual_PM(void)
{
	pSWI = 0;
	last_lod = 0;
}

FTreeVisual_PM::~FTreeVisual_PM(void)
{
}

void FTreeVisual_PM::Release()
{
	inherited::Release();
}

void FTreeVisual_PM::Load(const char* N, IReader* data, u32 dwFlags)
{
	inherited::Load(N, data, dwFlags);
	R_ASSERT(data->find_chunk(OGF_SWICONTAINER));
	{
		u32 ID = data->r_u32();
		pSWI = RImplementation.getSWI(ID);
	}
}

void FTreeVisual_PM::Render(float LOD)
{
	inherited::Render(LOD);
	int lod_id = last_lod;
	if (LOD >= 0.f)
	{
		lod_id = iFloor((1.f - LOD) * float(pSWI->count - 1) + 0.5f);
		last_lod = lod_id;
	}
	VERIFY(lod_id>=0 && lod_id<int(pSWI->count));
	FSlideWindow& SW = pSWI->sw[lod_id];
	RCache.set_Geometry(rm_geom);
	RCache.Render(D3DPT_TRIANGLELIST, vBase, 0, SW.num_verts, iBase + SW.offset, SW.num_tris);
	RCache.stat.r.s_flora.add(SW.num_verts);
}

void FTreeVisual_PM::Copy(dxRender_Visual* pSrc)
{
	inherited::Copy(pSrc);
	FTreeVisual_PM* pFrom = fast_dynamic_cast<FTreeVisual_PM*>(pSrc);
	PCOPY(pSWI);
}
