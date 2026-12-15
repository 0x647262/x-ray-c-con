#ifndef	dx10R_Backend_Runtime_included
#define	dx10R_Backend_Runtime_included
#pragma once

#include "StateManager/dx10StateManager.h"
#include "StateManager/dx10ShaderResourceStateCache.h"

#include "../../xrCore/profiler.h"

IC void CBackend::set_xform(u32 ID, const Fmatrix& M)
{
	stat.xforms ++;
	//	TODO: DX10: Implement CBackend::set_xform
	//VERIFY(!"Implement CBackend::set_xform");
}

IC void CBackend::set_RT(ID3DRenderTargetView* RT, u32 ID)
{
	if (RT != pRT[ID])
	{
		PGO(Msg("PGO:setRT"));
		stat.target_rt ++;
		pRT[ID] = RT;
		//	Mark RT array dirty
		//HW.pDevice->OMSetRenderTargets(sizeof(pRT)/sizeof(pRT[0]), pRT, 0);
		//HW.pDevice->OMSetRenderTargets(sizeof(pRT)/sizeof(pRT[0]), pRT, pZB);
		//	Reset all RT's here to allow RT to be bounded as input
		if (!m_bChangedRTorZB)
			HW.pContext->OMSetRenderTargets(0, 0, 0);

		m_bChangedRTorZB = true;
	}
}

IC void CBackend::set_ZB(ID3DDepthStencilView* ZB)
{
	if (ZB != pZB)
	{
		PGO(Msg("PGO:setZB"));
		stat.target_zb ++;
		pZB = ZB;
		//HW.pDevice->OMSetRenderTargets(0, 0, pZB);
		//HW.pDevice->OMSetRenderTargets(sizeof(pRT)/sizeof(pRT[0]), pRT, pZB);
		//	Reset all RT's here to allow RT to be bounded as input
		if (!m_bChangedRTorZB)
			HW.pContext->OMSetRenderTargets(0, 0, 0);
		m_bChangedRTorZB = true;
	}
}

ICF void CBackend::set_Format(SDeclaration* _decl)
{
	if (decl != _decl)
	{
		PGO(Msg("PGO:v_format:%x",_decl));
#ifdef DEBUG
		stat.decl		++;
#endif
		decl = _decl;
	}
}

ICF void CBackend::set_PS(ID3DPixelShader* _ps, LPCSTR _n)
{
	if (ps != _ps)
	{
		PGO(Msg("PGO:Pshader:%x",_ps));
		stat.ps ++;
		ps = _ps;
#ifdef USE_DX11
		HW.pContext->PSSetShader(ps, 0, 0);
#else
		HW.pContext->PSSetShader(ps);
#endif

#ifdef DEBUG
		ps_name			= _n;
#endif
	}
}

ICF void CBackend::set_GS(ID3DGeometryShader* _gs, LPCSTR _n)
{
	if (gs != _gs)
	{
		PGO(Msg("PGO:Gshader:%x",_ps));
		//	TODO: DX10: Get statistics for G Shader change
		//stat.gs			++;
		gs = _gs;
#ifdef USE_DX11
		HW.pContext->GSSetShader(gs, 0, 0);
#else
		HW.pContext->GSSetShader(gs);
#endif

#ifdef DEBUG
		gs_name			= _n;
#endif
	}
}

#	ifdef USE_DX11
ICF void CBackend::set_HS(ID3D11HullShader* _hs, LPCSTR _n)
{
	if (hs!=_hs)
	{
		PGO				(Msg("PGO:Hshader:%x",_ps));
		//	TODO: DX10: Get statistics for H Shader change
		//stat.hs			++;
		hs				= _hs;
		HW.pContext->HSSetShader(hs, 0, 0);

#ifdef DEBUG
		hs_name			= _n;
#endif
	}
}

ICF void CBackend::set_DS(ID3D11DomainShader* _ds, LPCSTR _n)
{
	if (ds!=_ds)
	{
		PGO				(Msg("PGO:Dshader:%x",_ps));
		//	TODO: DX10: Get statistics for D Shader change
		//stat.ds			++;
		ds				= _ds;
		HW.pContext->DSSetShader(ds, 0, 0);

#ifdef DEBUG
		ds_name			= _n;
#endif
	}
}

ICF void CBackend::set_CS(ID3D11ComputeShader* _cs, LPCSTR _n)
{
	if (cs!=_cs)
	{
		PGO				(Msg("PGO:Cshader:%x",_ps));
		//	TODO: DX10: Get statistics for D Shader change
		//stat.cs			++;
		cs				= _cs;
		HW.pContext->CSSetShader(cs, 0, 0);

#ifdef DEBUG
		cs_name			= _n;
#endif
	}
}

ICF	bool CBackend::is_TessEnabled()
{
	return HW.FeatureLevel>=D3D_FEATURE_LEVEL_11_0 && (ds!=0 || hs!=0);
}

#	endif


ICF void CBackend::set_VS(ID3DVertexShader* _vs, LPCSTR _n)
{
	if (vs != _vs)
	{
		PGO(Msg("PGO:Vshader:%x",_vs));
		stat.vs ++;
		vs = _vs;
#ifdef USE_DX11
		HW.pContext->VSSetShader(vs, 0, 0);
#else
		HW.pContext->VSSetShader(vs);
#endif

#ifdef DEBUG
		vs_name			= _n;
#endif
	}
}

ICF void CBackend::set_Vertices(ID3DVertexBuffer* _vb, u32 _vb_stride)
{
	if ((vb != _vb) || (vb_stride != _vb_stride))
	{
		PGO(Msg("PGO:VB:%x,%d",_vb,_vb_stride));
#ifdef DEBUG
		stat.vb			++;
#endif
		vb = _vb;
		vb_stride = _vb_stride;
		//CHK_DX			(HW.pDevice->SetStreamSource(0,vb,0,vb_stride));
		//UINT StreamNumber,
		//IDirect3DVertexBuffer9 * pStreamData,
		//UINT OffsetInBytes,
		//UINT Stride

		//UINT StartSlot,
		//UINT NumBuffers,
		//ID3DxxBuffer *const *ppVertexBuffers,
		//const UINT *pStrides,
		//const UINT *pOffsets
		u32 iOffset = 0;
		HW.pContext->IASetVertexBuffers(0, 1, &vb, &_vb_stride, &iOffset);
	}
}

ICF void CBackend::set_Indices(ID3DIndexBuffer* _ib)
{
	if (ib != _ib)
	{
		PGO(Msg("PGO:IB:%x",_ib));
#ifdef DEBUG
		stat.ib			++;
#endif
		ib = _ib;
		HW.pContext->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
	}
}

IC D3D_PRIMITIVE_TOPOLOGY TranslateTopology(D3DPRIMITIVETYPE T)
{
	static D3D_PRIMITIVE_TOPOLOGY translateTable[] =
	{
		D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, //	None
		D3D_PRIMITIVE_TOPOLOGY_POINTLIST, //	D3DPT_POINTLIST = 1,
		D3D_PRIMITIVE_TOPOLOGY_LINELIST, //	D3DPT_LINELIST = 2,
		D3D_PRIMITIVE_TOPOLOGY_LINESTRIP, //	D3DPT_LINESTRIP = 3,
		D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST, //	D3DPT_TRIANGLELIST = 4,
		D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, //	D3DPT_TRIANGLESTRIP = 5,
		D3D_PRIMITIVE_TOPOLOGY_UNDEFINED, //	D3DPT_TRIANGLEFAN = 6,
	};

	VERIFY(T<sizeof(translateTable)/sizeof(translateTable[0]));
	VERIFY(T>=0);

	D3D_PRIMITIVE_TOPOLOGY result = translateTable[T];

	VERIFY(result != D3D_PRIMITIVE_TOPOLOGY_UNDEFINED);

	return result;
}

IC u32 GetIndexCount(D3DPRIMITIVETYPE T, u32 iPrimitiveCount)
{
	switch (T)
	{
	case D3DPT_POINTLIST:
		return iPrimitiveCount;
	case D3DPT_LINELIST:
		return iPrimitiveCount * 2;
	case D3DPT_LINESTRIP:
		return iPrimitiveCount + 1;
	case D3DPT_TRIANGLELIST:
		return iPrimitiveCount * 3;
	case D3DPT_TRIANGLESTRIP:
		return iPrimitiveCount + 2;
	default: NODEFAULT;
#ifdef DEBUG
		return 0;
#endif // #ifdef DEBUG
	}
}

IC void CBackend::ApplyPrimitieTopology(D3D_PRIMITIVE_TOPOLOGY Topology)
{
	if (m_PrimitiveTopology != Topology)
	{
		m_PrimitiveTopology = Topology;
		HW.pContext->IASetPrimitiveTopology(m_PrimitiveTopology);
	}
}

#ifdef USE_DX11
IC void CBackend::Compute(UINT ThreadGroupCountX, UINT ThreadGroupCountY, UINT ThreadGroupCountZ)
{
	stat.calls++;

	SRVSManager.Apply();
	StateManager.Apply();
	//	State manager may alter constants
	constants.flush();
	HW.pContext->Dispatch(ThreadGroupCountX,ThreadGroupCountY,ThreadGroupCountZ);
}

IC void CBackend::ComputeIndirect(ID3D11Buffer* args, UINT offset)
{
	stat.calls++;

	SRVSManager.Apply();
	StateManager.Apply();
	//	State manager may alter constants
	constants.flush();
	HW.pContext->DispatchIndirect(args, offset);
}
#endif

IC void CBackend::Render(D3DPRIMITIVETYPE T, u32 baseV, u32 startV, u32 countV, u32 startI, u32 PC)
{
	//VERIFY(vs);
	//HW.pDevice->VSSetShader(vs);
	//HW.pDevice->GSSetShader(0);

	D3D_PRIMITIVE_TOPOLOGY Topology = TranslateTopology(T);
	u32 iIndexCount = GetIndexCount(T, PC);

	//!!! HACK !!!
#ifdef USE_DX11
	if (hs != 0 || ds != 0)
	{
		R_ASSERT(Topology == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		Topology = D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST;
	}
#endif

	stat.calls++;
	stat.verts += countV;
	stat.polys += PC;

	ApplyPrimitieTopology(Topology);

	//CHK_DX(HW.pDevice->DrawIndexedPrimitive(T,baseV, startV, countV,startI,PC));
	//D3DPRIMITIVETYPE Type,
	//INT BaseVertexIndex,
	//UINT MinIndex,
	//UINT NumVertices,
	//UINT StartIndex,
	//UINT PriResmitiveCount

	//UINT IndexCount,
	//UINT StartIndexLocation,
	//INT BaseVertexLocation
	SRVSManager.Apply();
	ApplyRTandZB();
	ApplyVertexLayout();
	StateManager.Apply();
	//	State manager may alter constants
	constants.flush();
	//	Msg("DrawIndexed: Start");
	//	Msg("iIndexCount=%d, startI=%d, baseV=%d", iIndexCount, startI, baseV);
	HW.pContext->DrawIndexed(iIndexCount, startI, baseV);
	//	Msg("DrawIndexed: End\n");

	PGO(Msg("PGO:DIP:%dv/%df",countV,PC));
}

IC void CBackend::Render(D3DPRIMITIVETYPE T, u32 startV, u32 PC)
{
	//	TODO: DX10: Remove triangle fan usage from the engine
	if (T == D3DPT_TRIANGLEFAN)
		return;

	//VERIFY(vs);
	//HW.pDevice->VSSetShader(vs);

	D3D_PRIMITIVE_TOPOLOGY Topology = TranslateTopology(T);
	u32 iVertexCount = GetIndexCount(T, PC);

	stat.calls++;
	stat.verts += 3 * PC;
	stat.polys += PC;

	ApplyPrimitieTopology(Topology);
	SRVSManager.Apply();
	ApplyRTandZB();
	ApplyVertexLayout();
	StateManager.Apply();
	//	State manager may alter constants
	constants.flush();
	//	Msg("Draw: Start");
	//	Msg("iVertexCount=%d, startV=%d", iVertexCount, startV);
	//CHK_DX				(HW.pDevice->DrawPrimitive(T, startV, PC));
	HW.pContext->Draw(iVertexCount, startV);
	//	Msg("Draw: End\n");
	PGO(Msg("PGO:DIP:%dv/%df",3*PC,PC));
}

IC void CBackend::set_Geometry(SGeometry* _geom)
{
	set_Format(&*_geom->dcl);

	set_Vertices(_geom->vb, _geom->vb_stride);
	set_Indices(_geom->ib);
}

IC void CBackend::set_Scissor(Irect* R)
{
	if (R)
	{
		//CHK_DX		(HW.pDevice->SetRenderState(D3DRS_SCISSORTESTENABLE,TRUE));		
		StateManager.EnableScissoring();
		RECT* clip = (RECT *)R;
		HW.pContext->RSSetScissorRects(1, clip);
		m_bScissorRectsSet = true;
	}
	else
	{
		//CHK_DX		(HW.pDevice->SetRenderState(D3DRS_SCISSORTESTENABLE,FALSE));
		StateManager.EnableScissoring(FALSE);
		if (m_bScissorRectsSet)
		{
			HW.pContext->RSSetScissorRects(0, 0);
			m_bScissorRectsSet = false;
		}
	}
}

IC void CBackend::set_Stencil(u32 _enable, u32 _func, u32 _ref, u32 _mask, u32 _writemask, u32 _fail, u32 _pass,
                              u32 _zfail)
{
	StateManager.SetStencil(_enable, _func, _ref, _mask, _writemask, _fail, _pass, _zfail);
	// Simple filter
	//if (stencil_enable		!= _enable)		{ stencil_enable=_enable;		CHK_DX(HW.pDevice->SetRenderState	( D3DRS_STENCILENABLE,		_enable				)); }
	//if (!stencil_enable)					return;
	//if (stencil_func		!= _func)		{ stencil_func=_func;			CHK_DX(HW.pDevice->SetRenderState	( D3DRS_STENCILFUNC,		_func				)); }
	//if (stencil_ref			!= _ref)		{ stencil_ref=_ref;				CHK_DX(HW.pDevice->SetRenderState	( D3DRS_STENCILREF,			_ref				)); }
	//if (stencil_mask		!= _mask)		{ stencil_mask=_mask;			CHK_DX(HW.pDevice->SetRenderState	( D3DRS_STENCILMASK,		_mask				)); }
	//if (stencil_writemask	!= _writemask)	{ stencil_writemask=_writemask;	CHK_DX(HW.pDevice->SetRenderState	( D3DRS_STENCILWRITEMASK,	_writemask			)); }
	//if (stencil_fail		!= _fail)		{ stencil_fail=_fail;			CHK_DX(HW.pDevice->SetRenderState	( D3DRS_STENCILFAIL,		_fail				)); }
	//if (stencil_pass		!= _pass)		{ stencil_pass=_pass;			CHK_DX(HW.pDevice->SetRenderState	( D3DRS_STENCILPASS,		_pass				)); }
	//if (stencil_zfail		!= _zfail)		{ stencil_zfail=_zfail;			CHK_DX(HW.pDevice->SetRenderState	( D3DRS_STENCILZFAIL,		_zfail				)); }
}

IC void CBackend::set_Z(u32 _enable)
{
	StateManager.SetDepthEnable(_enable);
	//if (z_enable != _enable)
	//{ 
	//	z_enable=_enable;
	//	CHK_DX(HW.pDevice->SetRenderState	( D3DRS_ZENABLE, _enable )); 
	//}
}

IC void CBackend::set_ZFunc(u32 _func)
{
	StateManager.SetDepthFunc(_func);
	//if (z_func!=_func)
	//{
	//	z_func = _func;
	//	CHK_DX(HW.pDevice->SetRenderState( D3DRS_ZFUNC, _func));
	//}
}

IC void CBackend::set_AlphaRef(u32 _value)
{
	//	TODO: DX10: Implement rasterizer state update to support alpha ref
	VERIFY(!"Not implemented.");
	//if (alpha_ref != _value)
	//{ 
	//	alpha_ref = _value;
	//	CHK_DX(HW.pDevice->SetRenderState(D3DRS_ALPHAREF,_value));
	//}
}

IC void CBackend::set_ColorWriteEnable(u32 _mask)
{
	StateManager.SetColorWriteEnable(_mask);
	//if (colorwrite_mask		!= _mask)		{ 
	//	colorwrite_mask=_mask;		
	//	CHK_DX(HW.pDevice->SetRenderState	( D3DRS_COLORWRITEENABLE,	_mask	));	
	//	CHK_DX(HW.pDevice->SetRenderState	( D3DRS_COLORWRITEENABLE1,	_mask	));	
	//	CHK_DX(HW.pDevice->SetRenderState	( D3DRS_COLORWRITEENABLE2,	_mask	));	
	//	CHK_DX(HW.pDevice->SetRenderState	( D3DRS_COLORWRITEENABLE3,	_mask	));	
	//}
}

ICF void CBackend::set_FillMode(u32 _mode)
{
	StateManager.SetFillMode(_mode);
}

ICF void CBackend::set_CullMode(u32 _mode)
{
	StateManager.SetCullMode(_mode);
	//if (cull_mode		!= _mode)		{ cull_mode = _mode;			CHK_DX(HW.pDevice->SetRenderState	( D3DRS_CULLMODE,			_mode				)); }
}

IC void CBackend::ApplyVertexLayout()
{
	VERIFY(vs);
	VERIFY(decl);
	VERIFY(m_pInputSignature);

	//	1-entry cache per declaration: the signature of the last vertex shader
	//	that drew with it and the layout built for that pair. Reset by
	//	CResourceManager::_DeleteVS when that layout is erased.
	ID3DInputLayout* pLayout;
	if (decl->m_lastSig == m_pInputSignature)
	{
		pLayout = decl->m_lastLayout;
	}
	else
	{
		xr_map<ID3DBlob*, ID3DInputLayout*>::iterator it;

		it = decl->vs_to_layout.find(m_pInputSignature);

		if (it == decl->vs_to_layout.end())
		{
			ID3DInputLayout* pNewLayout;

			CHK_DX(HW.pDevice->CreateInputLayout(
				&decl->dx10_dcl_code[0],
				decl->dx10_dcl_code.size()-1,
				m_pInputSignature->GetBufferPointer(),
				m_pInputSignature->GetBufferSize(),
				&pNewLayout
			));

			it = decl->vs_to_layout.insert(
				std::pair<ID3DBlob*, ID3DInputLayout*>(m_pInputSignature, pNewLayout)).first;
		}

		pLayout = it->second;
		decl->m_lastSig = m_pInputSignature;
		decl->m_lastLayout = pLayout;
	}

	if (m_pInputLayout != pLayout)
	{
		m_pInputLayout = pLayout;
		HW.pContext->IASetInputLayout(m_pInputLayout);
	}
}

ICF void CBackend::set_VS(ref_vs& _vs)
{
	m_pInputSignature = _vs->signature->signature;
	set_VS(_vs->vs, _vs->cName.c_str());
}

ICF void CBackend::set_VS(SVS* _vs)
{
	m_pInputSignature = _vs->signature->signature;
	set_VS(_vs->vs, _vs->cName.c_str());
}

IC void CBackend::set_Constants(R_constant_table* C)
{
	// caching
	if (ctable == C) return;
	ctable = C;
	xforms.unmap();
	hemi.unmap();
	bus_object.unmap();
	tree.unmap();
#ifdef USE_DX11
	LOD.unmap		();
#endif
	StateManager.UnmapConstants();
	if (0 == C) return;

	PGO(Msg("PGO:c-table"));


	//	Setup constant tables
	{
#ifdef USE_DX11
		const u32 uiStages = 6;
#else
		const u32 uiStages = 3;
#endif
		//	Per-stage m_a*Constants arrays, in R_constants::BufferType order
		ref_cbuffer* const aStage[CBS_Count] =
		{
			m_aPixelConstants,
			m_aVertexConstants,
			m_aGeometryConstants,
#ifdef USE_DX11
			m_aHullConstants,
			m_aDomainConstants,
			m_aComputeConstants,
#else
			NULL, NULL, NULL,
#endif
		};

		//	Drop the previous table's references; only the slots that were set
		//	can be non-null.
		for (u32 s = 0; s < uiStages; ++s)
		{
			ref_cbuffer* pStage = aStage[s];
			for (u32 i = 0, n = m_numBoundCB[s]; i < n; ++i)
				pStage[i] = 0;
			m_dirtyCBMask[s] = 0;
		}

		ID3DBuffer* aWant[CBS_Count][MaxCBuffers];
		ZeroMemory(aWant, sizeof(aWant));
		u32 aWantCount[CBS_Count] = {0, 0, 0, 0, 0, 0};

		R_constant_table::cb_table::iterator it = C->m_CBTable.begin();
		R_constant_table::cb_table::iterator end = C->m_CBTable.end();
		for (; it != end; ++it)
		{
			const u32 uiBufferIndex = it->first;
			const u32 uiSlot = uiBufferIndex & CB_BufferIndexMask;
			u32 s;

			if ((uiBufferIndex & CB_BufferTypeMask) == CB_BufferPixelShader)
				s = 0;
			else if ((uiBufferIndex & CB_BufferTypeMask) == CB_BufferVertexShader)
				s = 1;
			else if ((uiBufferIndex & CB_BufferTypeMask) == CB_BufferGeometryShader)
				s = 2;
#ifdef USE_DX11
			else if ((uiBufferIndex & CB_BufferTypeMask) == CB_BufferHullShader)
				s = 3;
			else if ((uiBufferIndex & CB_BufferTypeMask) == CB_BufferDomainShader)
				s = 4;
			else if ((uiBufferIndex & CB_BufferTypeMask) == CB_BufferComputeShader)
				s = 5;
#endif
			else
			{
				VERIFY("Invalid enumeration");
				continue;
			}

			VERIFY(uiSlot<MaxCBuffers);
			aStage[s][uiSlot] = it->second;
			aWant[s][uiSlot] = it->second->GetBuffer();
			if (uiSlot >= aWantCount[s])
				aWantCount[s] = uiSlot + 1;

			//	A buffer written while it was bound elsewhere (or never
			//	uploaded yet) must be flushed before its first draw here.
			if (it->second->IsChanged())
				m_dirtyCBMask[s] |= u16(1u << uiSlot);
		}

		//	Bind only the [min..max] span whose device binding differs.
		for (u32 s = 0; s < uiStages; ++s)
		{
			const u32 uiLimit = _max(m_numBoundCB[s], aWantCount[s]);
			u32 uiMin = 0xFFFFFFFF;
			u32 uiMax = 0;

			for (u32 i = 0; i < uiLimit; ++i)
			{
				if (m_BoundCB[s][i] != aWant[s][i])
				{
					if (uiMin == 0xFFFFFFFF)
						uiMin = i;
					uiMax = i;
				}
			}

			m_numBoundCB[s] = aWantCount[s];
			if (uiMin == 0xFFFFFFFF)
				continue;

			for (u32 i = uiMin; i <= uiMax; ++i)
				m_BoundCB[s][i] = aWant[s][i];

			const u32 uiCount = uiMax - uiMin + 1;
			ID3DBuffer* const* ppBuf = &aWant[s][uiMin];
			switch (s)
			{
			case 0: HW.pContext->PSSetConstantBuffers(uiMin, uiCount, ppBuf); break;
			case 1: HW.pContext->VSSetConstantBuffers(uiMin, uiCount, ppBuf); break;
			case 2: HW.pContext->GSSetConstantBuffers(uiMin, uiCount, ppBuf); break;
#ifdef USE_DX11
			case 3: HW.pContext->HSSetConstantBuffers(uiMin, uiCount, ppBuf); break;
			case 4: HW.pContext->DSSetConstantBuffers(uiMin, uiCount, ppBuf); break;
			case 5: HW.pContext->CSSetConstantBuffers(uiMin, uiCount, ppBuf); break;
#endif
			}
		}
	}

	// process constant-loaders
	//	The handler-bearing subset is cached on the table and only rebuilt after
	//	a handler attach or a change to the table's constant list
	//	(g_handler_gen), so a table switch walks handlers, not every constant.
	const u32 handler_gen = g_handler_gen.load(std::memory_order_acquire);
	if (C->m_HandlerGen != handler_gen)
	{
		C->m_HandlerConstants.clear();
		for (const ref_constant& c : C->table)
		{
			R_constant* Cs = &*c;
			if (Cs && Cs->handler)
				C->m_HandlerConstants.push_back(Cs);
		}
		C->m_HandlerGen = handler_gen;
	}
	for (R_constant* Cs : C->m_HandlerConstants)
		Cs->handler->setup(Cs);
}

ICF void CBackend::ApplyRTandZB()
{
	if (m_bChangedRTorZB)
	{
		m_bChangedRTorZB = false;
		HW.pContext->OMSetRenderTargets(sizeof(pRT) / sizeof(pRT[0]), pRT, pZB);
	}
}

IC void CBackend::get_ConstantDirect(shared_str& n, u32 DataSize, void** pVData, void** pGData, void** pPData)
{
	R_constant* C = get_c(n);

	if (C)
		constants.access_direct(C, DataSize, pVData, pGData, pPData);
	else
	{
		if (pVData) *pVData = 0;
		if (pGData) *pGData = 0;
		if (pPData) *pPData = 0;
	}
}

#endif	//	dx10R_Backend_Runtime_included
