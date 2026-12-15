#ifndef	dx10SamplerStateCache_included
#define	dx10SamplerStateCache_included
#pragma once


class dx10SamplerStateCache
{
public:
	enum
	{
		hInvalidHandle = 0xFFFFFFFF
	};

	//	State handle
	typedef u32 SHandle;
	typedef xr_vector<SHandle> HArray;
public:
	dx10SamplerStateCache();
	~dx10SamplerStateCache();

	void ClearStateArray();

	SHandle GetState(D3D_SAMPLER_DESC& desc);

	//	The values GetState overwrites on EVERY description it hands to
	//	CreateSamplerState, as the cache currently holds them (ValidateState
	//	still resets anisotropy to 1 for a non-anisotropic filter afterwards).
	//	Read by the paired texture mip/LOD diagnostic (r__tex_lod,
	//	xrRender_console.cpp) so a report states the anisotropy and mip bias
	//	the next created sampler actually carries, rather than re-reading
	//	ps_r__tf_Anisotropic/ps_r__tf_Mipbias and inferring that the cache
	//	agrees. R5's VK_SamplerCache exposes the identical pair.
	u32 GetMaxAnisotropy() const { return m_uiMaxAnisotropy; }
	float GetMipLODBias() const { return m_uiMipLODBias; }

	void VSApplySamplers(HArray& samplers);
	void PSApplySamplers(HArray& samplers);
	void GSApplySamplers(HArray& samplers);
#ifdef USE_DX11
	void HSApplySamplers(HArray& samplers);
	void DSApplySamplers(HArray& samplers);
	void CSApplySamplers(HArray& samplers);
#endif

	void SetMaxAnisotropy(u32 uiMaxAniso);
	void SetMipLODBias(float uiMipLODBias);

	//	Marks all device sample as unused: forgets what is bound on every
	//	stage, so the next Apply* rebinds all 16 slots.
	void ResetDeviceState();

	//	Private declarations
private:
	typedef ID3DSamplerState IDeviceState;
	typedef D3D_SAMPLER_DESC StateDecs;

	//	Every record owns TWO device sampler objects (one reference each):
	//	[0] = MaxAnisotropy 1, [1] = MaxAnisotropy m_uiAnisoLevel. For a
	//	non-anisotropic filter both slots hold the same object (AddRef'd), so
	//	flipping between them never changes the pointer and never rebinds.
	//	Switching r4's disable_aniso()/enable pair is therefore a slot flip
	//	instead of a destroy/recreate of every sampler.
	struct StateRecord
	{
		u32 m_crc;
		StateDecs m_desc;	//	validated, MaxAnisotropy == m_uiAnisoLevel (1 for non-aniso filters)
		IDeviceState* m_pState[2];
	};

	//	What the device context currently holds for one shader stage's 16
	//	sampler slots, as raw (non-owning) pointers. The context owns its own
	//	references, so a bound object cannot be freed and have its address
	//	reused while it is cached here. m_uiCount: slots at index >= m_uiCount
	//	are known to be null.
	struct StageCache
	{
		ID3DSamplerState* m_pBound[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT];
		u32 m_uiCount;
	};

private:
	void CreateState(StateDecs desc, IDeviceState** ppIState);
	void CreateVariants(StateRecord& rec);
	void ReleaseVariants(StateRecord& rec);
	SHandle FindState(const StateDecs& desc, u32 StateCRC);

	//	Diffs the wanted samplers against what the stage has bound, updates the
	//	stage cache and returns true when [uiMin..uiMax] must be (re)bound.
	bool PrepareSamplerStates(
		const HArray& samplers,
		StageCache& cache,
		ID3DSamplerState* pSS[D3D_COMMONSHADER_SAMPLER_SLOT_COUNT],
		u32& uiMin,
		u32& uiMax
	);

	//	Private data
private:
	//	This must be cleared on device destroy
	xr_vector<StateRecord> m_StateArray;

	StageCache m_PSStage;
	StageCache m_VSStage;
	StageCache m_GSStage;
#ifdef USE_DX11
	StageCache m_HSStage;
	StageCache m_DSStage;
	StageCache m_CSStage;
#endif

	//	Effective anisotropy (what GetState reports as current); 1 while the
	//	aniso-1 slot is active.
	u32 m_uiMaxAnisotropy;
	//	Anisotropy carried by slot [1] of anisotropic-filter records.
	u32 m_uiAnisoLevel;
	//	Slot of StateRecord::m_pState that Apply* binds.
	u32 m_uiActiveSlot;
	float m_uiMipLODBias;	
};

extern dx10SamplerStateCache SSManager;

#endif	//	dx10SamplerStateCache_included
