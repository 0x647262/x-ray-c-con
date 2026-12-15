#include "stdafx.h"
#pragma hdrstop

#include <intrin.h>

#include "../xrRender/r_constants_cache.h"

dx10ConstantBuffer& R_constants::GetCBuffer(R_constant* C, BufferType BType)
{
	if (BType == BT_PixelBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_pixel_cb_index_mask) >> RC_dest_pixel_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(RCache.m_aPixelConstants[iBufferIndex]);
		RCache.m_dirtyCBMask[BT_PixelBuffer] |= u16(1u << iBufferIndex);
		return *RCache.m_aPixelConstants[iBufferIndex];
	}
	else if (BType == BT_VertexBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_vertex_cb_index_mask) >> RC_dest_vertex_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(RCache.m_aVertexConstants[iBufferIndex]);
		RCache.m_dirtyCBMask[BT_VertexBuffer] |= u16(1u << iBufferIndex);
		return *RCache.m_aVertexConstants[iBufferIndex];
	}
	else if (BType == BT_GeometryBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_geometry_cb_index_mask) >> RC_dest_geometry_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(RCache.m_aGeometryConstants[iBufferIndex]);
		RCache.m_dirtyCBMask[BT_GeometryBuffer] |= u16(1u << iBufferIndex);
		return *RCache.m_aGeometryConstants[iBufferIndex];
	}
#ifdef USE_DX11
	else if (BType == BT_HullBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_hull_cb_index_mask) >> RC_dest_hull_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(RCache.m_aHullConstants[iBufferIndex]);
		RCache.m_dirtyCBMask[BT_HullBuffer] |= u16(1u << iBufferIndex);
		return *RCache.m_aHullConstants[iBufferIndex];
	}
	else if (BType == BT_DomainBuffer)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_domain_cb_index_mask) >> RC_dest_domain_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(RCache.m_aDomainConstants[iBufferIndex]);
		RCache.m_dirtyCBMask[BT_DomainBuffer] |= u16(1u << iBufferIndex);
		return *RCache.m_aDomainConstants[iBufferIndex];
	}
	else if (BType == BT_Compute)
	{
		//	Decode index
		int iBufferIndex = (C->destination & RC_dest_compute_cb_index_mask) >> RC_dest_compute_cb_index_shift;

		VERIFY(iBufferIndex<CBackend::MaxCBuffers);
		VERIFY(RCache.m_aComputeConstants[iBufferIndex]);
		RCache.m_dirtyCBMask[BT_Compute] |= u16(1u << iBufferIndex);
		return *RCache.m_aComputeConstants[iBufferIndex];
	}
#endif

	FATAL("Unreachable code");
	//Just hack to avoid warning;
	dx10ConstantBuffer* ptr = 0;
	return *ptr;
}

void R_constants::flush_cache()
{
	//	Only slots whose bit is set can hold a changed buffer (see
	//	CBackend::m_dirtyCBMask): GetCBuffer marks every written slot and
	//	set_Constants seeds buffers that were already dirty when bound.
	ref_cbuffer* const aStage[CBackend::CBS_Count] =
	{
		RCache.m_aPixelConstants,
		RCache.m_aVertexConstants,
		RCache.m_aGeometryConstants,
#ifdef USE_DX11
		RCache.m_aHullConstants,
		RCache.m_aDomainConstants,
		RCache.m_aComputeConstants,
#else
		nullptr, nullptr, nullptr,
#endif
	};

	for (u32 s = 0; s < CBackend::CBS_Count; ++s)
	{
		u32 mask = RCache.m_dirtyCBMask[s];
		if (!mask)
			continue;

		RCache.m_dirtyCBMask[s] = 0;
		ref_cbuffer* pStage = aStage[s];
		while (mask)
		{
			unsigned long i;
			_BitScanForward(&i, mask);
			mask &= mask - 1;

			if (pStage[i])
				pStage[i]->Flush();
		}
	}
}

/*
void R_constants::flush_cache()
{
	if (a_pixel.b_dirty)
	{
		// fp
		R_constant_array::t_f&	F	= a_pixel.c_f;
		{
			//if (F.r_lo() <= 32) //. hack
			{		
				void	*pBuffer;
				const int iVectorElements = 4;
				const int iVectorNumber = 256;
				RCache.m_pPixelConstants->Map(D3Dxx_MAP_WRITE_DISCARD, 0, &pBuffer);
				CopyMemory(pBuffer, F.access(0), iVectorNumber*iVectorElements*sizeof(float));
				RCache.m_pPixelConstants->Unmap();
			}
		}
		a_pixel.b_dirty		= false;
	}
	if (a_vertex.b_dirty)
	{
		// fp
		R_constant_array::t_f&	F	= a_vertex.c_f;
		{
			u32		count		= F.r_hi()-F.r_lo();
			if (count)			{
#ifdef DEBUG
				if (F.r_hi() > HW.Caps.geometry.dwRegisters)
				{
					Debug.fatal(DEBUG_INFO,"Internal error setting VS-constants: overflow\nregs[%d],hi[%d]",
						HW.Caps.geometry.dwRegisters,F.r_hi()
						);
				}
				PGO		(Msg("PGO:V_CONST:%d",count));
#endif
				{		
					void	*pBuffer;
					const int iVectorElements = 4;
					const int iVectorNumber = 256;
					RCache.m_pVertexConstants->Map(D3Dxx_MAP_WRITE_DISCARD, 0, &pBuffer);
					CopyMemory(pBuffer, F.access(0), iVectorNumber*iVectorElements*sizeof(float));
					RCache.m_pVertexConstants->Unmap();
				}
				F.flush	();
			}
		}
		a_vertex.b_dirty	= false;
	}
}
*/
