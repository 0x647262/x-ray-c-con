#ifndef r_backendH
#define r_backendH
#pragma once

//#define RBackend_PGO

#ifdef	RBackend_PGO
#define PGO(a)	a
#else
#define PGO(a)
#endif

#include "r_DStreams.h"
#include "r_constants_cache.h"
#if defined(USE_VK)
#include "../xrRenderVK/vkConstantBuffer.h"
#endif
#include "r_backend_xform.h"
#include "r_backend_hemi.h"
#include "r_backend_tree.h"
#include "../../xrEngine/shader_bus.h"

#ifdef USE_DX11
#	include "..\xrRenderPC_R4\r_backend_lod.h"
#endif

#include "fvf.h"

const u32 CULL_CCW = D3DCULL_CCW;
const u32 CULL_CW = D3DCULL_CW;
const u32 CULL_NONE = D3DCULL_NONE;

///		detailed statistic
struct R_statistics_element
{
	u32 verts, dips;
	ICF void add(u32 _verts)
	{
		verts += _verts;
		dips++;
	}
};

struct R_statistics
{
	R_statistics_element s_static;
	R_statistics_element s_flora;
	R_statistics_element s_flora_lods;
	R_statistics_element s_details;
	R_statistics_element s_ui;
	R_statistics_element s_dynamic;
	R_statistics_element s_dynamic_sw;
	R_statistics_element s_dynamic_inst;
	R_statistics_element s_dynamic_1B;
	R_statistics_element s_dynamic_2B;
	R_statistics_element s_dynamic_3B;
	R_statistics_element s_dynamic_4B;
};

// shader bus obj_ lanes of the current constant table, written per draw from the drawn object
class ECORE_API R_bus_object
{
	R_constant* c[ShaderBus::max_object_lanes];
	ShaderBus::lane* lanes[ShaderBus::max_object_lanes];
	u32 count;
	bool object_applied;
	IRenderable* drawn;

	void write_object(IRenderable* O);
	void write_defaults();

public:
	// true while a mask target is bound, so a particle drawn into it keeps its smoothing as the colour draw left it
	bool redraw;

	R_bus_object() : drawn(nullptr), redraw(false) { unmap(); }
	void unmap()
	{
		count = 0;
		object_applied = false;
	}
	// writes the lane's value and keeps the constant for the draws of this table
	void map(R_constant* C, ShaderBus::lane* l);
	ICF void apply(IRenderable* O) { drawn = O; if (count) write_object(O); }
	// the object of the draw in flight, for draws that read its values themselves
	IRenderable* object() const { return drawn; }
	ICF void apply_static() { if (count) write_defaults(); }
};
#if defined(USE_VK)
// 5B: one logical draw of a grouped submission = CBackend::Render's
// (baseV, countV, startI, PC) for a D3DPT_TRIANGLELIST indexed draw.
struct VkDrawArgs
{
	u32 baseV, countV, startI, PC;
};
#endif

#pragma warning(push)
#pragma warning(disable:4324)
class ECORE_API CBackend
{
public:
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	enum MaxTextures
	{
#	if defined(USE_VK)
		//	One slot per register DXC can hand out within a class, matching
		//	R5_VK_SHIFT_SPAN in vkConstantTable.h. fxc packed registers up from
		//	zero, so the D3D9-era sizes below happened to cover every shader;
		//	DXC numbers them freely and the skybox vertex shader alone lands its
		//	tonemap at t25. A stage array narrower than the span makes the
		//	lookup miss and hand the draw a transparent-black fallback view,
		//	silently - a sampled image is never a validation error - so the
		//	array MUST cover the whole span. Each stage owns 256 resource
		//	indices, so 128 stays in range.
		mtMaxPixelShaderTextures = 128,
		mtMaxVertexShaderTextures = 128,
		mtMaxGeometryShaderTextures = 128,
		mtMaxHullShaderTextures = 128,
		mtMaxDomainShaderTextures = 128,
		mtMaxComputeShaderTextures = 128,
#	else
		//	Actually these values are 128
		mtMaxPixelShaderTextures = 128,
		mtMaxVertexShaderTextures = 4,
		mtMaxGeometryShaderTextures = 16,
#		if defined(USE_DX11)
		mtMaxHullShaderTextures = 16,
		mtMaxDomainShaderTextures = 16,
		mtMaxComputeShaderTextures = 128,
#		endif
#	endif
	};

	enum
	{
		MaxCBuffers = 14
	};

#	if defined(USE_VK)
	//	Stage windows in textures_uav below. Public because the VK layer asserts
	//	it against R5_VK_StageOrdinal's own count (vkDraw.cpp) - the array and
	//	that assert must be sized from one constant, and R_Backend.h cannot name
	//	R5_VK_STAGE_COUNT without dragging spirv-reflect into every renderer.
	enum
	{
		mtMaxUAVStages = 6
	};
#	endif
#else	//	USE_DX10
	enum MaxTextures
	{
		mtMaxPixelShaderTextures = 16,
		mtMaxVertexShaderTextures = 4,
	};
#endif	//	USE_DX10

	//	The widest stage window in this build. The slot-occupancy masks below
	//	are one type across every stage and every resource class, so they are
	//	sized from the widest window rather than per stage. Every configuration
	//	numbers the pixel stage at least as wide as the rest.
	enum
	{
		mtMaxStageTextures = mtMaxPixelShaderTextures
	};
	static_assert(mtMaxVertexShaderTextures <= mtMaxStageTextures,
	              "CBackend slot-occupancy masks must cover every stage window");
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	static_assert(mtMaxGeometryShaderTextures <= mtMaxStageTextures,
	              "CBackend slot-occupancy masks must cover every stage window");
#	if defined(USE_DX11) || defined(USE_VK)
	static_assert(mtMaxHullShaderTextures <= mtMaxStageTextures &&
	                  mtMaxDomainShaderTextures <= mtMaxStageTextures &&
	                  mtMaxComputeShaderTextures <= mtMaxStageTextures,
	              "CBackend slot-occupancy masks must cover every stage window");
#	endif
#endif	//	USE_DX10


public:
	// Dynamic geometry streams
	_VertexStream Vertex;
	_IndexStream Index;
	ID3DIndexBuffer* QuadIB;
	ID3DIndexBuffer* old_QuadIB;
	ID3DIndexBuffer* CuboidIB;
#if defined(USE_VK)
	//	Owns QuadIB's allocation; QuadIB above is its VkBuffer.
	VK_DynBuffer QuadIBvk;
#endif
	R_xforms xforms;
	R_hemi hemi;
	R_bus_object bus_object;
	R_tree tree;
#ifdef USE_DX11
	R_LOD LOD;
#endif

//	Not widened to USE_VK. ref_cbuffer is dx10ConstantBuffer, which has no
//	Vulkan counterpart: R5 streams $Globals through VK_ConstantRing and pushes
//	one descriptor per draw, so there is no per-slot buffer object to hold.
//	m_pInputLayout has none either - the vertex input state is baked into the
//	pipeline rather than bound separately.
#if defined(USE_DX10) || defined(USE_DX11)
	ref_cbuffer m_aVertexConstants[MaxCBuffers];
	ref_cbuffer m_aPixelConstants[MaxCBuffers];
	ref_cbuffer m_aGeometryConstants[MaxCBuffers];
#	ifdef USE_DX11
	ref_cbuffer m_aHullConstants[MaxCBuffers];
	ref_cbuffer m_aDomainConstants[MaxCBuffers];
	ref_cbuffer m_aComputeConstants[MaxCBuffers];
#	endif

	//	Constant-buffer slots as the device context holds them, per shader stage
	//	in R_constants::BufferType order (PS, VS, GS, HS, DS, CS; DX10 uses the
	//	first three). m_BoundCB mirrors what *SetConstantBuffers last bound
	//	(the context owns a reference to each, so a pointer cannot be recycled
	//	while it is listed here); m_numBoundCB[s] is the index of the last
	//	non-null slot + 1, which is also how many m_a*Constants entries are set.
	//	Both are cleared by Invalidate() together with m_a*Constants.
	//	m_dirtyCBMask[s] has bit i set when the buffer in slot i may need a
	//	Flush(): set by R_constants::GetCBuffer on every write and seeded by
	//	set_Constants for buffers that were already dirty when bound.
	enum { CBS_Count = 6 };
	ID3DBuffer* m_BoundCB[CBS_Count][MaxCBuffers];
	u32 m_numBoundCB[CBS_Count];
	u16 m_dirtyCBMask[CBS_Count];

	//	True while the context holds an explicit scissor rect (set_Scissor(R));
	//	false after ClearState, so set_Scissor(NULL) can skip the redundant
	//	RSSetScissorRects(0, 0). Cleared by Invalidate().
	bool m_bScissorRectsSet;

	ID3DInputLayout* m_pInputLayout;
	DWORD dummy0; //	Padding to avoid warning
	DWORD dummy1; //	Padding to avoid warning
	DWORD dummy2; //	Padding to avoid warning
#endif
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	D3D_PRIMITIVE_TOPOLOGY m_PrimitiveTopology;
#endif
#if defined(USE_VK)
	//	R5's replacement for the m_a*Constants arrays above: an active
	//	pointer per (stage, block index), reseated by set_Constants
	//	(vkR_Backend_Runtime.h) to name the CURRENTLY bound R_constant_table's
	//	OWN persistent CPU shadow for that slot - see R_constant_table::
	//	vk_block_record (r_constants.h), which owns the actual storage. Null
	//	means the bound table declares no block at that (stage, index): two
	//	shaders that both use, say, pixel block 2 each keep their own bytes in
	//	their own table, and this array only ever points at whichever one is
	//	currently bound - it never holds the storage itself, so there is
	//	nothing here for two tables to alias.
	VK_ConstantBufferShadow* m_aStageConstants[R_constants::BT_COUNT][MaxCBuffers];

	//	Reflected inputs of the bound VS, borrowed from SVS::signature. D3D11
	//	keeps an ID3DBlob here (m_pInputSignature) and hands it to
	//	CreateInputLayout; the VK pipeline builder matches semantics instead.
	const xr_vector<VK_VertexInput>* m_pVSSignature;

	//	Scissor is dynamic pipeline state in Vulkan, so unlike blend or depth it
	//	really is set per draw rather than baked.
	Irect m_scissor;
	bool m_scissor_enabled;

	//	Which call site last wrote m_scissor - a string literal, so no
	//	lifetime to manage. Read by PrepareDrawVK's clamp attribution to name
	//	the producer instead of it being inferred after the fact. Defaults to
	//	"?" for any caller that reaches the one-arg set_Scissor overload below
	//	(callers outside the VK layer, such as the shared UI renderer, keep
	//	using it).
	LPCSTR m_scissor_who;

	//	Reduced-resolution parity (AO/IL/SSR): PrepareDrawVK derives the
	//	viewport from the bound render target's own extent every draw. This
	//	overrides that for exactly the draws that set it, so a build pass can
	//	rasterize into only the top-left w x h sub-rect of a full-size target -
	//	R4's reduced-viewport trick, reproduced through Vulkan's own dynamic
	//	viewport instead of the D3D9 TL-vertex rescale R4's mechanism depends
	//	on. (0,0) means disabled (use the scope's own extent) -
	//	callers MUST pair set_ViewportSizeOverride with
	//	reset_ViewportSizeOverride before their next unrelated draw, the
	//	same one-shot-then-clear discipline rmNear/rmNormal use for depth
	//	range.
	Fvector2 m_viewport_size_override = {0.f, 0.f};
#endif
private:
	// Render-targets
	ID3DRenderTargetView* pRT[4];
	ID3DDepthStencilView* pZB;

	// Vertices/Indices/etc
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	SDeclaration* decl;
#else	//	USE_DX10
	IDirect3DVertexDeclaration9* decl;
#endif	//	USE_DX10
	ID3DVertexBuffer* vb;
	ID3DIndexBuffer* ib;
	u32 vb_stride;

	// Pixel/Vertex constants
	ALIGN(16) R_constants constants;
	R_constant_table* ctable;

	// Shaders/State
	ID3DState* state;
	ID3DPixelShader* ps;
	ID3DVertexShader* vs;
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ID3DGeometryShader* gs;
#	if defined(USE_DX11) || defined(USE_VK)
	ID3D11HullShader* hs;
	ID3D11DomainShader* ds;
	ID3D11ComputeShader* cs;
#	endif
#endif	//	USE_DX10

//	R5 keeps these outside DEBUG. Every "which shader did that?" question in the
//	Vulkan layer - an unfed vertex input, a constant that never resolved, a
//	pipeline that had to be rebuilt - is unanswerable in a release build without
//	a name to print, and those are exactly the failures that produce no
//	validation message. Two pointers and two stores per draw is nothing next to
//	shipping a diagnostic that only works in a configuration nobody runs.
#if defined(DEBUG) || defined(USE_VK)
	LPCSTR							ps_name;
	LPCSTR							vs_name;
#endif
#if defined(USE_VK)
	//	Set by set_PS(ref_ps&) from SPS::vk_compile_failed. A PS that failed to
	//	compile has no module, and a null module reads as a valid VS-only depth
	//	pipeline, so PrepareDrawVK skips the draw while this is set.
	bool							ps_compile_failed = false;
#endif
//	The remaining stages stay DEBUG-only: nothing in the VK diagnostics prints
//	them, and widening the members without widening their assignments below
//	would leave them uninitialised.
#ifdef DEBUG
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	LPCSTR							gs_name;
#	if defined(USE_DX11) || defined(USE_VK)
	LPCSTR							hs_name;
	LPCSTR							ds_name;
	LPCSTR							cs_name;
#	endif
#endif	//	USE_DX10
#endif
	u32 stencil_enable;
	u32 stencil_func;
	u32 stencil_ref;
	u32 stencil_mask;
	u32 stencil_writemask;
	u32 stencil_fail;
	u32 stencil_pass;
	u32 stencil_zfail;
	u32 colorwrite_mask;
#if defined(USE_VK)
	//	1 while colorwrite_mask is an explicit set_ColorWriteEnable, 0 while it
	//	is seeded from vkState::write_mask[0] at set_States. The pipeline
	//	builder cannot tell the two apart from the value - an override equal
	//	to the seeded mask is still an override - so the distinction travels
	//	as state, not as a value comparison.
	u32 colorwrite_override;
#endif
	u32 fill_mode;
	u32 cull_mode;
	u32 z_enable;
	u32 z_func;
	u32 alpha_ref;

	// Lists
	STextureList* T;
	SMatrixList* M;
	SConstantList* C;

	// Lists-expanded
	CTexture* textures_ps [mtMaxPixelShaderTextures]; // stages
	u32 textures_ps_used; // pixel stages from here up are empty
	//CTexture*						textures_vs	[5	];	// dmap + 4 vs
	CTexture* textures_vs [mtMaxVertexShaderTextures]; // 4 vs
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	CTexture* textures_gs [mtMaxGeometryShaderTextures]; // 4 vs
#	if defined(USE_DX11) || defined(USE_VK)
	CTexture* textures_hs [mtMaxHullShaderTextures]; // 4 vs
	CTexture* textures_ds [mtMaxDomainShaderTextures]; // 4 vs
	CTexture* textures_cs [mtMaxComputeShaderTextures]; // 4 vs
	u32 textures_cs_used; // compute stages from here up are empty
#	if defined(USE_VK)
	//	Storage images (u#) are a resource class of their own, not a second view
	//	of the sampled arrays above. The engine resource index a blender binds
	//	by names class, stage and local slot (vkConstantTable.h), so within one
	//	stage a sampled t0 and a storage u0 are two live resources: routing both
	//	through textures_cs[0] would let whichever was recorded last overwrite
	//	the other. Same width and stage order as the sampled arrays, indexed by
	//	R5_VK_StageOrdinal.
	CTexture* textures_uav [mtMaxUAVStages][mtMaxComputeShaderTextures];
#	endif
#	endif
#endif	//	USE_DX10

	//	Which slots of one stage/class window currently hold a texture, on VK
	//	only. set_Textures (R_Backend_Runtime.cpp) uses this bitmask to drop
	//	every slot the OUTGOING list populated that the incoming one does not
	//	name, including the holes BELOW the incoming list's highest slot: VK's
	//	draw-time unbound-slot diagnostic needs a slot's true state, and a
	//	draw sampling an unnoticed hole would read whatever an earlier pass
	//	bound there - never anything its own list named.
	//
	//	DX (DX10/DX11) deliberately does NOT use this: it keeps the pre-R5
	//	high-water-mark algorithm's exact semantics for reference fidelity
	//	against R4/DX11 baseline behaviour, holes and all. The one difference
	//	between the two arms is exactly those holes below the incoming list's
	//	highest slot - see set_Textures for the `#if defined(USE_VK)` split.
	struct SlotOccupancy
	{
		enum
		{
			words = (mtMaxStageTextures + 63) / 64
		};

		u64 bits[words];

		ICF void reset() { for (u32 i = 0; i < words; ++i) bits[i] = 0; }
		ICF void set(u32 slot, bool occupied)
		{
			const u64 bit = u64(1) << (slot & 63);
			if (occupied)
				bits[slot >> 6] |= bit;
			else
				bits[slot >> 6] &= ~bit;
		}
		ICF void clear(u32 slot) { bits[slot >> 6] &= ~(u64(1) << (slot & 63)); }
	};

	SlotOccupancy occupied_ps;
	SlotOccupancy occupied_vs;
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	SlotOccupancy occupied_gs;
#	if defined(USE_DX11) || defined(USE_VK)
	SlotOccupancy occupied_hs;
	SlotOccupancy occupied_ds;
	SlotOccupancy occupied_cs;
#	if defined(USE_VK)
	SlotOccupancy occupied_uav [mtMaxUAVStages];
#	endif
#	endif
#endif	//	USE_DX10
#ifdef _EDITOR
	CMatrix*						matrices	[8	];	// matrices are supported only for FFP
#endif

public:
	// Public so device-lifecycle code outside CBackend (swapchain recreate,
	// device/level teardown - r5_stubs.cpp, r5_loader.cpp) can drop every raw
	// binding and active constant-shadow pointer without waiting for the next
	// OnFrameBegin/OnFrameEnd pair, which would double-count that frame
	// boundary.
	void Invalidate();
	struct _stats
	{
		u32 polys;
		u32 verts;
		u32 calls;
		u32 vs;
		u32 ps;
#ifdef	DEBUG
		u32								decl;
		u32								vb;
		u32								ib;
		u32								states;			// Number of times the shader-state changes
		u32								textures;		// Number of times the shader-tex changes
		u32								matrices;		// Number of times the shader-xform changes
		u32								constants;		// Number of times the shader-consts changes
#endif
		u32 xforms;
		u32 target_rt;
		u32 target_zb;
        
		R_statistics r;
	} stat;

public:
#ifdef USE_VK
	//	Lowest pixel-stage slot that currently holds a texture, ~0u when none. VK
	//	keeps the slots in the shader's canonical binding order, not DX11's packed
	//	t0.., so a shader that declares one texture (s3ds_scope_late's s_position,
	//	slot 17) has nothing at slot 0 - see dxUIRender::GetActiveTextureResolution.
	IC u32 get_FirstPixelTextureSlot() const
	{
		for (u32 w = 0; w < SlotOccupancy::words; ++w)
			for (u32 b = 0; b < 64 && occupied_ps.bits[w] >> b; ++b)
				if ((occupied_ps.bits[w] >> b) & 1u)
					return w * 64 + b;
		return ~0u;
	}
	//	Name of the pixel shader of the current draw, for diagnostics (may be null).
	IC LPCSTR get_ps_name() const { return ps_name; }
#endif
	IC CTexture* get_ActiveTexture(u32 stage)
	{
		CTexture* T = NULL;
		if (stage < CTexture::rstVertex) T = textures_ps[stage];
		else if (stage < CTexture::rstGeometry) T = textures_vs[stage - CTexture::rstVertex];
#ifdef USE_DX10
		else T = textures_gs[stage - CTexture::rstGeometry];
#elif defined(USE_DX11) || defined(USE_VK)
		else if (stage < CTexture::rstHull) T = textures_gs[stage - CTexture::rstGeometry];
		else if (stage < CTexture::rstDomain) T = textures_hs[stage - CTexture::rstHull];
		else if (stage < CTexture::rstCompute) T = textures_ds[stage - CTexture::rstDomain];
		else if (stage < CTexture::rstInvalid) T = textures_cs[stage - CTexture::rstCompute];
		else
		{
			VERIFY(!"Invalid texture stage");
		}
#endif
#ifdef USE_VK
		//	Not DX's wait for bLoaded: a texture whose load failed, was never
		//	admitted or was evicted stays !bLoaded indefinitely, so that spin
		//	would hang the render thread. Wait only for a load in flight.
		if (T)
			T->vk_wait_for_load_to_settle();
#else
		while (T&&!T->flags.bLoaded)
		{
			SwitchToThread();
		}
#endif
		return T;
	}

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	IC void get_ConstantDirect(shared_str& n, u32 DataSize, void** pVData, void** pGData, void** pPData);
	// Same as above for a caller that already resolved the constant (get_c) once for the
	// bound table: skips the per-call name lookup. C must belong to the CURRENT ctable;
	// a null C answers null like a name miss.
	ICF void get_ConstantDirect(R_constant* C, u32 DataSize, void** pVData, void** pGData, void** pPData)
	{
		if (C)
			constants.access_direct(C, DataSize, pVData, pGData, pPData);
		else
		{
			if (pVData) *pVData = 0;
			if (pGData) *pGData = 0;
			if (pPData) *pPData = 0;
		}
	}
#else	//USE_DX10
	IC R_constant_array& get_ConstantCache_Vertex() { return constants.a_vertex; }
	IC R_constant_array& get_ConstantCache_Pixel() { return constants.a_pixel; }
#endif	//	USE_DX10

	// API
	IC void set_xform(u32 ID, const Fmatrix& M);
	IC void set_xform_world(const Fmatrix& M);
	IC void set_xform_view(const Fmatrix& M);
	IC void set_xform_project(const Fmatrix& M);

	IC void set_xform_world_prev(const Fmatrix& M);
	IC void set_xform_view_prev(const Fmatrix& M);
	IC void set_xform_project_prev(const Fmatrix& M);

	IC const Fmatrix& get_xform_world();
	IC const Fmatrix& get_xform_view();
	IC const Fmatrix& get_xform_project();

#if defined(USE_VK)
	//	The whole of what D3D11 does spread across its setters, done at once
	//	because a VkPipeline is immutable: select the pipeline for the recorded
	//	state, push the descriptor set, and set the dynamic state and buffers.
	//	FALSE means the draw must be skipped - no rendering scope is open, or no
	//	pipeline could be built. Defined in xrRenderVK/vkDraw.cpp.
	BOOL PrepareDrawVK(BOOL indexed);
	friend struct R5_DrawPrep; // PrepareDrawVK's steps (xrRenderVK/vkDraw.cpp)
#endif

	IC void set_RT(ID3DRenderTargetView* RT, u32 ID = 0);
	IC void set_ZB(ID3DDepthStencilView* ZB);
	IC ID3DRenderTargetView* get_RT(u32 ID = 0);
	IC ID3DDepthStencilView* get_ZB();

	IC void set_Constants(R_constant_table* C);
	IC void set_Constants(ref_ctable& C) { set_Constants(&*C); }
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	// Read-only identity of the currently bound constant table (used by per-(ctable, frame) caches).
	ICF R_constant_table* get_ctable() const { return ctable; }
#endif

	void set_Textures(STextureList* T);
	IC void set_Textures(ref_texture_list& T) { set_Textures(&*T); }
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	// drops a texture from every stage it is bound to before a copy writes it
	// (USE_VK: declared here, defined by the R5 backend)
	void unbind_texture(CTexture* t);
#endif
#if defined(USE_DX11) || defined(USE_VK)
	// unbinds every compute shader view through the cache
	// (USE_VK: declared here, defined by the R5 backend)
	void clear_cs_resources();
#endif

#ifdef _EDITOR
	IC	void						set_Matrices		(SMatrixList* M);
	IC	void						set_Matrices		(ref_matrix_list& M)				{ set_Matrices(&*M);			}
#endif

	IC void set_Element(ShaderElement* S, u32 pass = 0);
	IC void set_Element(ref_selement& S, u32 pass = 0) { set_Element(&*S, pass); }

	IC void set_Shader(Shader* S, u32 pass = 0);
	IC void set_Shader(ref_shader& S, u32 pass = 0) { set_Shader(&*S, pass); }

	ICF void set_States(ID3DState* _state);
	ICF void set_States(ref_state& _state) { set_States(_state->state); }

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ICF void set_Format(SDeclaration* _decl);
#else	//	USE_DX10
	ICF void set_Format(IDirect3DVertexDeclaration9* _decl);
#endif	//	USE_DX10

	ICF void set_PS(ID3DPixelShader* _ps, LPCSTR _n = 0);
	ICF void set_PS(ref_ps& _ps)
	{
		set_PS(_ps->ps, _ps->cName.c_str());
#if defined(USE_VK)
		ps_compile_failed = _ps->vk_compile_failed;
#endif
	}

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ICF void set_GS(ID3DGeometryShader* _gs, LPCSTR _n = 0);
	ICF void set_GS(ref_gs& _gs) { set_GS(_gs->gs, _gs->cName.c_str()); }

#	if defined(USE_DX11) || defined(USE_VK)
	ICF void set_HS(ID3D11HullShader* _hs, LPCSTR _n = 0);
	ICF void set_HS(ref_hs& _hs) { set_HS(_hs->sh, _hs->cName.c_str()); }

	ICF void set_DS(ID3D11DomainShader* _ds, LPCSTR _n = 0);
	ICF void set_DS(ref_ds& _ds) { set_DS(_ds->sh, _ds->cName.c_str()); }

	ICF void set_CS(ID3D11ComputeShader* _cs, LPCSTR _n = 0);
	ICF void set_CS(ref_cs& _cs) { set_CS(_cs->sh, _cs->cName.c_str()); }
#	endif

#endif	//	USE_DX10

#if defined(USE_DX11) || defined(USE_VK)
	ICF bool is_TessEnabled();
#else
	ICF bool is_TessEnabled() { return false; }
#endif

	ICF void set_VS(ref_vs& _vs);
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ICF void set_VS(SVS* _vs);
protected: //	In DX10 we need input shader signature which is stored in ref_vs
#endif	//	USE_DX10
	ICF void set_VS(ID3DVertexShader* _vs, LPCSTR _n = 0);
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
public:
#endif	//	USE_DX10

	ICF void set_Vertices(ID3DVertexBuffer* _vb, u32 _vb_stride);
	ICF void set_Indices(ID3DIndexBuffer* _ib);
	ICF void set_Geometry(SGeometry* _geom);
	ICF void set_Geometry(ref_geom& _geom) { set_Geometry(&*_geom); }
	IC void set_Stencil(u32 _enable, u32 _func = D3DCMP_ALWAYS, u32 _ref = 0x00, u32 _mask = 0x00,
	                    u32 _writemask = 0x00, u32 _fail = D3DSTENCILOP_KEEP, u32 _pass = D3DSTENCILOP_KEEP,
	                    u32 _zfail = D3DSTENCILOP_KEEP);
	IC void set_Z(u32 _enable);
	IC void set_ZFunc(u32 _func);
	IC void set_AlphaRef(u32 _value);
	IC u32 get_AlphaRef() { return alpha_ref; }
	IC void set_ColorWriteEnable(
		u32 _mask = D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE |
			D3DCOLORWRITEENABLE_ALPHA);
	IC void set_FillMode(u32 _mode);
	IC void set_CullMode(u32 _mode);
	IC u32 get_CullMode() { return cull_mode; }
	void set_ClipPlanes(u32 _enable, Fplane* _planes = NULL, u32 count = 0);
	void set_ClipPlanes(u32 _enable, Fmatrix* _xform = NULL, u32 fmask = 0xff);
	IC void set_Scissor(Irect* rect = NULL);
#if defined(USE_VK)
	//	Tagged overload: every VK-side producer (r5_light_scissor, ImGui, the
	//	stock UI path where it can reach one) should call this one instead, so
	//	a clamp can be attributed to its writer rather than inferred. The
	//	untagged overload above forwards here with who="?" and stays the only
	//	one dx9/dx10 implement, so R1-R4 need no change.
	IC void set_Scissor(Irect* rect, LPCSTR who);
	//	See m_viewport_size_override's own declaration for the full
	//	citation and the one-shot-then-clear contract.
	IC void set_ViewportSizeOverride(float w, float h) { m_viewport_size_override.set(w, h); }
	IC void reset_ViewportSizeOverride() { m_viewport_size_override.set(0.f, 0.f); }
	IC const Fvector2& get_ViewportSizeOverride() const { return m_viewport_size_override; }
#endif

	// constants
	ICF R_constant* get_c(LPCSTR n)
	{
		if (ctable) return ctable->get(n);
		else return nullptr;
	}

	ICF R_constant* get_c(shared_str& n)
	{
		if (ctable) return ctable->get(n);
		else return nullptr;
	}

	// constants - direct (fast)
	ICF void set_c(R_constant* C, const Fmatrix& A) { if (C) constants.set(C, A); }
	ICF void set_c(R_constant* C, const Fvector4& A) { if (C) constants.set(C, A); }
	ICF void set_c(R_constant* C, float x, float y, float z, float w) { if (C) constants.set(C, x, y, z, w); }
	ICF void set_ca(R_constant* C, u32 e, const Fmatrix& A) { if (C) constants.seta(C, e, A); }
	ICF void set_ca(R_constant* C, u32 e, const Fvector4& A) { if (C) constants.seta(C, e, A); }
	ICF void set_ca(R_constant* C, u32 e, float x, float y, float z, float w)
	{
		if (C) constants.seta(C, e, x, y, z, w);
	}
	//	Bulk form of `for i: set_ca(C, start_row + i, rows[i])` - writes row_count
	//	consecutive float4 array elements. Same result byte for byte, including the
	//	drop of any row that would land past the reflected block. R5 (USE_VK) does
	//	one shadow access per stage instead of one per row; every other renderer
	//	keeps the per-row loop, so their behaviour is unchanged.
#if defined(USE_VK)
	ICF void set_ca_rows(R_constant* C, u32 start_row, const Fvector4* rows, u32 row_count)
	{
		if (!C || !rows || !row_count)
			return;
		constants.seta_rows(C, start_row, rows, row_count);
	}
	//	-vkdebug verify of set_ca_rows (1-in-64 frames, CSkeletonX::_Render): compares
	//	the shadow bytes with `legacy_rows` as the per-row path would have left them.
	//	Returns the number of mismatching rows; read-only.
	ICF u32 vk_verify_ca_rows(R_constant* C, u32 start_row, const Fvector4* legacy_rows, u32 row_count)
	{
		if (!C || !legacy_rows || !row_count)
			return 0;
		return constants.verify_seta_rows(C, start_row, legacy_rows, row_count);
	}
#else
	ICF void set_ca_rows(R_constant* C, u32 start_row, const Fvector4* rows, u32 row_count)
	{
		if (!C || !rows)
			return;
#if defined(USE_DX10) || defined(USE_DX11)
		//	One compare/copy over the whole run; same bytes as the loop below.
		constants.seta_rows(C, start_row, rows, row_count);
#else
		for (u32 i = 0; i < row_count; ++i)
			set_ca(C, start_row + i, rows[i]);
#endif
	}
#endif
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ICF void set_c(R_constant* C, float A) { if (C) constants.set(C, A); }
	ICF void set_c(R_constant* C, int A) { if (C) constants.set(C, A); }
#endif	//	USE_DX10
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ICF void set_c_bytes(R_constant* C, const void* data, u32 bytes) { if (C) constants.set_bytes(C, data, bytes); }
#endif


	// constants - LPCSTR (slow)
	ICF void set_c(LPCSTR n, const Fmatrix& A) { if (ctable) set_c(ctable->get(n), A); }
	ICF void set_c(LPCSTR n, const Fvector4& A) { if (ctable) set_c(ctable->get(n), A); }
	ICF void set_c(LPCSTR n, float x, float y, float z, float w) { if (ctable) set_c(ctable->get(n), x, y, z, w); }
	ICF void set_ca(LPCSTR n, u32 e, const Fmatrix& A) { if (ctable) set_ca(ctable->get(n), e, A); }
	ICF void set_ca(LPCSTR n, u32 e, const Fvector4& A) { if (ctable) set_ca(ctable->get(n), e, A); }
	ICF void set_ca(LPCSTR n, u32 e, float x, float y, float z, float w)
	{
		if (ctable) set_ca(ctable->get(n), e, x, y, z, w);
	}
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ICF void set_c(LPCSTR n, float A) { if (ctable) set_c(ctable->get(n), A); }
	ICF void set_c(LPCSTR n, int A) { if (ctable) set_c(ctable->get(n), A); }
#endif	//	USE_DX10

	// constants - shared_str (average)
	ICF void set_c(shared_str& n, const Fmatrix& A) { if (ctable) set_c(ctable->get(n), A); }
	ICF void set_c(shared_str& n, const Fvector4& A) { if (ctable) set_c(ctable->get(n), A); }
	ICF void set_c(shared_str& n, float x, float y, float z, float w)
	{
		if (ctable) set_c(ctable->get(n), x, y, z, w);
	}

	ICF void set_ca(shared_str& n, u32 e, const Fmatrix& A) { if (ctable) set_ca(ctable->get(n), e, A); }
	ICF void set_ca(shared_str& n, u32 e, const Fvector4& A) { if (ctable) set_ca(ctable->get(n), e, A); }
	ICF void set_ca(shared_str& n, u32 e, float x, float y, float z, float w)
	{
		if (ctable) set_ca(ctable->get(n), e, x, y, z, w);
	}
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ICF void set_c(shared_str& n, float A) { if (ctable) set_c(ctable->get(n), A); }
	ICF void set_c(shared_str& n, int A) { if (ctable) set_c(ctable->get(n), A); }
#endif	//	USE_DX10

	ICF void Render(D3DPRIMITIVETYPE T, u32 baseV, u32 startV, u32 countV, u32 startI, u32 PC);
	ICF void Render(D3DPRIMITIVETYPE T, u32 startV, u32 PC);
#if defined(USE_VK)
	// 5B: n >= 1 indexed TRIANGLELIST draws sharing one pass + geometry, one prepare.
	ICF void RenderGroupVK(const VkDrawArgs* a, u32 n);
#endif

#if defined(USE_DX11) || defined(USE_VK)
	ICF void Compute(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ);
#endif
#if defined(USE_DX11)
	//	DX11 only: ID3D11Buffer does not exist on the VK arm. R5's counterpart is
	//	the VkBuffer overload below (the shader bus compute passes that call this
	//	live in rendertarget_phase_bus.cpp on DX11 and r5_bus_passes.cpp on R5).
	ICF void ComputeIndirect(ID3D11Buffer* args, UINT offset);
#endif
#if defined(USE_VK)
	//	R5: dispatches with the three group counts read from `args` at byte
	//	`offset` (a shader bus args lane, r5_bus_buffers.h). Same bound shader,
	//	textures, UAVs and constants as Compute(); see vk_submit_dispatch_indirect.
	ICF void ComputeIndirect(VkBuffer args, VkDeviceSize offset);
#endif

	// Device create / destroy / frame signaling
	void RestoreQuadIBData(); // Igor: is used to test bug with rain, particles corruption
	void CreateQuadIB();
	void OnFrameBegin();
	void OnFrameEnd();
	void OnDeviceCreate();
	void OnDeviceDestroy();

	// Debug render
	void dbg_DP(D3DPRIMITIVETYPE pt, ref_geom geom, u32 vBase, u32 pc);
	void dbg_DIP(D3DPRIMITIVETYPE pt, ref_geom geom, u32 baseV, u32 startV, u32 countV, u32 startI, u32 PC);
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK) || defined(USE_VK)
	//	TODO: DX10: Implement this.
	//	Vulkan has no free-standing render state either: everything these two set
	//	is baked into a pipeline, so there is nothing to poke at draw time.
	IC void dbg_SetRS(D3DRENDERSTATETYPE p1, u32 p2)
	{
		VERIFY(!"Not implemented");
	}

	IC void dbg_SetSS(u32 sampler, D3DSAMPLERSTATETYPE type, u32 value)
	{
		VERIFY(!"Not implemented");
	}
#else	//	USE_DX10
	IC void dbg_SetRS(D3DRENDERSTATETYPE p1, u32 p2)
	{
		CHK_DX(HW.pDevice->SetRenderState(p1,p2));
	}

	IC void dbg_SetSS(u32 sampler, D3DSAMPLERSTATETYPE type, u32 value)
	{
		CHK_DX(HW.pDevice->SetSamplerState(sampler,type,value));
	}
#endif	//	USE_DX10

	void dbg_Draw					(D3DPRIMITIVETYPE T, FVF::L* pVerts, int vcnt, u16* pIdx, int pcnt);
	void dbg_Draw					(D3DPRIMITIVETYPE T, FVF::L* pVerts, int pcnt);
	IC void dbg_DrawAABB			(Fvector& T, float sx, float sy, float sz, u32 C)						{	Fvector half_dim;	half_dim.set(sx,sy,sz); Fmatrix	TM;	TM.translate(T); dbg_DrawOBB(TM,half_dim,C);	}
	void dbg_DrawOBB				(Fmatrix& T, Fvector& half_dim, u32 C);
	IC void dbg_DrawTRI				(Fmatrix& T, Fvector* p, u32 C)											{	dbg_DrawTRI(T,p[0],p[1],p[2],C);	}
	void dbg_DrawTRI				(Fmatrix& T, Fvector& p1, Fvector& p2, Fvector& p3, u32 C);
	void dbg_DrawLINE				(Fmatrix& T, Fvector& p1, Fvector& p2, u32 C);
	void dbg_DrawEllipse			(Fmatrix& T, u32 C);

	CBackend() { Invalidate(); };

private:
	// Debug Draw
	void InitDebugDraw();
	void DestroyDebugDraw();

	// DX9 doesn't need this
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	ref_geom vs_L;
	ref_geom vs_TL;
#endif

#if defined(USE_DX10) || defined(USE_DX11)
private:
	//	DirectX 10 internal functionality
	//void CreateConstantBuffers();
	//void DestroyConstantBuffers();
	void ApplyVertexLayout();

private:
	ID3DBlob* m_pInputSignature;
#endif	//	USE_DX10

#if defined(USE_VK)
public:
	//	Closes whatever attachment scope is open and reopens the frame's
	//	swapchain scope, so the render layer can composite after a target phase.
	//	Needed because ApplyRTandZB is draw-driven and private: there is no draw
	//	between the last scene triangle and the first composite one that would
	//	otherwise trigger the switch.
	void set_RT_present();

	//	Opens the scope for the targets already bound, without waiting for a
	//	draw to trigger it. Same reason set_RT_present exists - ApplyRTandZB is
	//	draw-driven and private - but for the other failure shape: a phase whose
	//	draw count can legitimately be zero still owes its target the load-op
	//	clear it armed, and no draw means no scope open means no clear. See
	//	CRenderTarget::phase_accumulate.
	void set_RT_apply();
#if defined(USE_VK)
	//	Force the next set_RT_apply to re-open the rendering scope even though
	//	the bound target set has not changed. Needed after anything that ENDS
	//	the scope without rebinding - a mid-frame readback has to end it to
	//	record its barriers, and re-staging the same targets afterwards is
	//	inert because set_RT only raises the change flag on an actual change.
	//	Without this the scope stays closed and the next draw is dropped by
	//	the backend with "no rendering scope open".
	void invalidate_RT();

	//	How many layers of the bound colour targets the next opened rendering
	//	scope renders into: the depth of a layered 3D target whose slices a
	//	geometry shader routes with SV_RenderTargetArrayIndex. 1 for every
	//	ordinary 2D target, which is why no existing pass calls this.
	//
	//	Staged exactly like set_RT/set_ZB and applied by the same draw-driven
	//	switch, so a change to the layer count ALONE still restarts the scope.
	//	A caller that raises it MUST restore 1 when its layered phase ends -
	//	nothing else lowers it.
	void set_RT_Layers(u32 n);
#endif
#endif

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
private:
	//	Both backends defer the attachment/topology switch to the next draw
	//	rather than acting on the set_RT/set_ZB call.
	void ApplyRTandZB();
	void ApplyPrimitieTopology(D3D_PRIMITIVE_TOPOLOGY Topology);

	bool m_bChangedRTorZB;
#if defined(USE_VK)
	//	Staged counterpart of pRT/pZB for the rendering scope's layer count -
	//	see set_RT_Layers. Reset to 1 by Invalidate() alongside pRT.
	u32 m_rt_layers = 1;
#endif
#endif	//	USE_DX10
};
#pragma warning(pop)

extern ECORE_API CBackend RCache;

#ifndef _EDITOR
#	include "D3DUtils.h"
#endif

#endif
