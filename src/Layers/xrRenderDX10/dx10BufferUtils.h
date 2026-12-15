#ifndef	dx10BufferUtils_included
#define	dx10BufferUtils_included
#pragma once
//	The name stays dx10BufferUtils under USE_VK too. Every declaration here is
//	API-free - ID3DVertexBuffer and friends are aliases that resolve to VkBuffer
//	on R5 - and the callers are shared files (FVisual, FSkinned,
//	DetailManager_VS, the level loader) that spell this namespace directly.
//	Renaming it would churn all of them to say the same thing.
//	R5's implementations live in xrRenderVK/vkBufferUtils.cpp.
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)

namespace dx10BufferUtils
{
	HRESULT CreateVertexBuffer(ID3DVertexBuffer** ppBuffer, const void* pData, UINT DataSize, bool bImmutable = true);
	HRESULT CreateIndexBuffer(ID3DIndexBuffer** ppBuffer, const void* pData, UINT DataSize, bool bImmutable = true);
#if !defined(USE_VK)
	//	No constant-buffer objects on R5: $Globals streams through
	//	VK_ConstantRing and is named by a push descriptor per draw.
	HRESULT CreateConstantBuffer(ID3DBuffer** ppBuffer, UINT DataSize);
	void ConvertVertexDeclaration(const xr_vector<D3DVERTEXELEMENT9>& declIn,
	                              xr_vector<D3D_INPUT_ELEMENT_DESC>& declOut);
#endif
};

#endif	//	USE_DX10
#endif	//	dx10BufferUtils_included
