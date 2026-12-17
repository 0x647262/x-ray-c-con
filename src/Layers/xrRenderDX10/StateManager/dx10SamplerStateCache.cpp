#include "stdafx.h"
#include "dx10SamplerStateCache.h"

#include "../dx10StateUtils.h"

using dx10StateUtils::operator==;

dx10SamplerStateCache SSManager;

namespace
{
	//	Stage-cache entry meaning "unknown": never equal to a real sampler or to
	//	null, so the next Prepare treats every slot (including empty ones) as
	//	dirty and rebinds it.
	//	(A function, not a namespace-scope const: SSManager above is constructed
	//	in this TU's static init and calls ResetDeviceState before any later
	//	dynamically-initialised const would hold its value.)
	inline ID3DSamplerState* UnknownSampler()
	{
		return reinterpret_cast<ID3DSamplerState*>(~static_cast<size_t>(0));
	}

	bool IsAnisotropicFilter(const D3D_SAMPLER_DESC& desc)
	{
		//	Same condition as dx10StateUtils::ValidateState
		return (desc.Filter == D3D_FILTER_ANISOTROPIC) || (desc.Filter == D3D_FILTER_COMPARISON_ANISOTROPIC);
	}
}

dx10SamplerStateCache::dx10SamplerStateCache():
	m_uiMaxAnisotropy(1), m_uiAnisoLevel(1), m_uiActiveSlot(0), m_uiMipLODBias(0.0f)
{
	static const int iMaxRSStates = 10;
	m_StateArray.reserve(iMaxRSStates);
	ResetDeviceState();
}

dx10SamplerStateCache::~dx10SamplerStateCache()
{
	ClearStateArray();
}

dx10SamplerStateCache::SHandle dx10SamplerStateCache::GetState(D3D_SAMPLER_DESC& desc)
{
	SHandle hResult;

	//	MaxAnisitropy is reset by ValidateState if not aplicable
	//	to the filter mode used. The record keeps the full-aniso variant of
	//	the description; the aniso-1 variant is derived in CreateVariants.
	desc.MaxAnisotropy = m_uiAnisoLevel;
	desc.MipLODBias = m_uiMipLODBias;
	dx10StateUtils::ValidateState(desc);

	u32 crc = dx10StateUtils::GetHash(desc);

	hResult = FindState(desc, crc);

	if (hResult == hInvalidHandle)
	{
		StateRecord rec;
		rec.m_crc = crc;
		rec.m_desc = desc;
		CreateVariants(rec);
		hResult = m_StateArray.size();
		m_StateArray.push_back(rec);
	}

	return hResult;
}

void dx10SamplerStateCache::CreateState(StateDecs desc, IDeviceState** ppIState)
{
	CHK_DX(HW.pDevice->CreateSamplerState( &desc, ppIState));
}

void dx10SamplerStateCache::CreateVariants(StateRecord& rec)
{
	rec.m_pState[0] = nullptr;
	rec.m_pState[1] = nullptr;

	StateDecs descOne = rec.m_desc;
	descOne.MaxAnisotropy = 1;
	CreateState(descOne, &rec.m_pState[0]);

	if (rec.m_desc.MaxAnisotropy == 1)
	{
		//	Both variants are the same object; each slot owns one reference.
		rec.m_pState[1] = rec.m_pState[0];
		if (rec.m_pState[1])
			rec.m_pState[1]->AddRef();
	}
	else
	{
		CreateState(rec.m_desc, &rec.m_pState[1]);
	}
}

void dx10SamplerStateCache::ReleaseVariants(StateRecord& rec)
{
	_RELEASE(rec.m_pState[0]);
	_RELEASE(rec.m_pState[1]);
}

dx10SamplerStateCache::SHandle dx10SamplerStateCache::FindState(const StateDecs& desc, u32 StateCRC)
{
	for (u32 i = 0; i < m_StateArray.size(); ++i)
	{
		if (m_StateArray[i].m_crc == StateCRC && m_StateArray[i].m_desc == desc)
			return i;
	}

	return (SHandle)hInvalidHandle;
}

void dx10SamplerStateCache::ClearStateArray()
{
	for (u32 i = 0; i < m_StateArray.size(); ++i)
	{
		ReleaseVariants(m_StateArray[i]);
	}

	m_StateArray.clear_not_free();

	//	Whatever was bound is no longer backed by this cache.
	ResetDeviceState();
}

bool dx10SamplerStateCache::PrepareSamplerStates(
	const HArray& samplers,
	StageCache& cache,
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT],
	u32& uiMin,
	u32& uiMax
)
{
	//	Slots at or above both the wanted count and the cached count are null
	//	on both sides: nothing to compare.
	const u32 uiWanted = (u32)samplers.size();
	const u32 uiLimit = uiWanted > cache.m_uiCount ? uiWanted : cache.m_uiCount;

	uiMin = 0xFFFFFFFF;
	uiMax = 0;
	u32 uiCount = 0;

	for (u32 i = 0; i < uiLimit; ++i)
	{
		ID3DSamplerState* pWant = nullptr;
		if (i < uiWanted && samplers[i] != hInvalidHandle)
		{
			VERIFY(samplers[i]<m_StateArray.size());
			pWant = m_StateArray[samplers[i]].m_pState[m_uiActiveSlot];
		}

		pSS[i] = pWant;
		if (pWant)
			uiCount = i + 1;

		if (cache.m_pBound[i] != pWant)
		{
			if (uiMin == 0xFFFFFFFF)
				uiMin = i;
			uiMax = i;
		}
	}

	if (uiMin == 0xFFFFFFFF)
		return false;

	//	The caller binds [uiMin..uiMax] right after this returns.
	for (u32 i = uiMin; i <= uiMax; ++i)
		cache.m_pBound[i] = pSS[i];

	//	Slots in [uiLimit..15] were already null and stay null; slots below
	//	uiLimit now equal pSS, so the highest wanted slot is the new count.
	cache.m_uiCount = uiCount;
	return true;
}

void dx10SamplerStateCache::VSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	if (PrepareSamplerStates(samplers, m_VSStage, pSS, uiMin, uiMax))
		HW.pContext->VSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

void dx10SamplerStateCache::PSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	if (PrepareSamplerStates(samplers, m_PSStage, pSS, uiMin, uiMax))
		HW.pContext->PSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

void dx10SamplerStateCache::GSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	if (PrepareSamplerStates(samplers, m_GSStage, pSS, uiMin, uiMax))
		HW.pContext->GSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

#ifdef USE_DX11
void dx10SamplerStateCache::HSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	if (PrepareSamplerStates(samplers, m_HSStage, pSS, uiMin, uiMax))
		HW.pContext->HSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

void dx10SamplerStateCache::DSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	if (PrepareSamplerStates(samplers, m_DSStage, pSS, uiMin, uiMax))
		HW.pContext->DSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}

void dx10SamplerStateCache::CSApplySamplers(HArray& samplers)
{
	ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
	u32 uiMin;
	u32 uiMax;
	if (PrepareSamplerStates(samplers, m_CSStage, pSS, uiMin, uiMax))
		HW.pContext->CSSetSamplers(uiMin, uiMax - uiMin + 1, &pSS[uiMin]);
}
#endif


void dx10SamplerStateCache::SetMaxAnisotropy(u32 uiMaxAniso)
{
	clamp(uiMaxAniso, (u32)1, (u32)16);

	if (m_uiMaxAnisotropy == uiMaxAniso)
		return;

	m_uiMaxAnisotropy = uiMaxAniso;

	if (uiMaxAniso == 1)
	{
		//	O(1): slot [0] always carries MaxAnisotropy 1.
		m_uiActiveSlot = 0;
		return;
	}

	if (uiMaxAniso != m_uiAnisoLevel)
	{
		//	Slot [1] only changes when the configured level changes, not on
		//	every disable_aniso()/enable pair. Non-aniso filters share their
		//	object between both slots and are untouched.
		m_uiAnisoLevel = uiMaxAniso;

		for (u32 i = 0; i < m_StateArray.size(); ++i)
		{
			StateRecord& rec = m_StateArray[i];

			if (!IsAnisotropicFilter(rec.m_desc))
				continue;

			rec.m_desc.MaxAnisotropy = m_uiAnisoLevel;
			//	GetState finds records by hash: keep it in step with the desc.
			rec.m_crc = dx10StateUtils::GetHash(rec.m_desc);

			_RELEASE(rec.m_pState[1]);
			CreateState(rec.m_desc, &rec.m_pState[1]);
		}

		//	Old slot-[1] objects are gone: drop what we believe is bound so no
		//	stage is diffed against a released pointer.
		ResetDeviceState();
	}

	m_uiActiveSlot = 1;
}

void dx10SamplerStateCache::SetMipLODBias(float uiMipLODBias)
{
    if (ps_ssfx_upscaler != Device.Upscalers::NONE)
    {
        if (ps_ssfx_upscaler_automipmap)
        {
            // Formula from the DLSS/FSR programming guide
            uiMipLODBias = log2(float(Device.Real_Width) / Device.Target_Width) - 1.0f;
            Msg("- UPSCALING : Auto Mip-Map Bias [ %f ]", uiMipLODBias);
        }
        else
            Msg("- UPSCALING : Auto Mip-Map disabled by command.");
    }

    if (m_uiMipLODBias == uiMipLODBias)
        return;

	m_uiMipLODBias = uiMipLODBias;

	//	Both slots carry the bias: rebuild both for every record.
	for (u32 i = 0; i < m_StateArray.size(); ++i)
	{
		StateRecord& rec = m_StateArray[i];

		rec.m_desc.MipLODBias = m_uiMipLODBias;
		rec.m_crc = dx10StateUtils::GetHash(rec.m_desc);

		ReleaseVariants(rec);
		CreateVariants(rec);
	}

	ResetDeviceState();
}


void dx10SamplerStateCache::InvalidatePSSlot(u32 uiSlot)
{
	VERIFY(uiSlot < D3D_COMMONSHADER_SAMPLER_SLOT_COUNT);
	if (uiSlot >= D3D_COMMONSHADER_SAMPLER_SLOT_COUNT)
		return;

	m_PSStage.m_pBound[uiSlot] = UnknownSampler();
	//	Prepare only diffs slots below max(wanted, m_uiCount); make sure this
	//	one is inside the range even when the cache thought it empty.
	if (m_PSStage.m_uiCount <= uiSlot)
		m_PSStage.m_uiCount = uiSlot + 1;
}

void dx10SamplerStateCache::ResetDeviceState()
{
	StageCache* const stages[] =
	{
		&m_PSStage, &m_VSStage, &m_GSStage,
#ifdef USE_DX11
		&m_HSStage, &m_DSStage, &m_CSStage,
#endif
	};

	for (StageCache* pStage : stages)
	{
		for (int i = 0; i < D3D_COMMONSHADER_SAMPLER_SLOT_COUNT; ++i)
			pStage->m_pBound[i] = UnknownSampler();
		pStage->m_uiCount = D3D_COMMONSHADER_SAMPLER_SLOT_COUNT;
	}
}
