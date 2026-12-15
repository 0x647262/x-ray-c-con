#include "stdafx.h"
#pragma hdrstop

#include "ResourceManager.h"
#include "R_DStreams.h"
#if defined(USE_VK)
#include "../xrRenderVK/vkLog.h"
#endif

#include "../xrRender/dxRenderDeviceRender.h"
//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////

int rsDVB_Size = 4096; //512+1024; //what the fuck. it should be 4096
int rsDIB_Size = 512;

void _VertexStream::Create()
{
	//dxRenderDeviceRender::Instance().Resources->Evict		();
	DEV->Evict();

	mSize = rsDVB_Size * 1024;
#if defined(USE_DX10) || defined(USE_DX11)
	D3D_BUFFER_DESC bufferDesc;
	bufferDesc.ByteWidth = mSize;
	bufferDesc.Usage = D3D_USAGE_DYNAMIC;
	bufferDesc.BindFlags = D3D_BIND_VERTEX_BUFFER;
	bufferDesc.CPUAccessFlags = D3D_CPU_ACCESS_WRITE;
	bufferDesc.MiscFlags = 0;

	R_CHK(HW.pDevice->CreateBuffer ( &bufferDesc, 0, &pVB ));
	HW.stats_manager.increment_stats_vb(pVB);
#elif defined(USE_VK)
	//	4x the D3D capacity. On D3D a full buffer discards mid-frame and the
	//	driver keeps the old pages alive for queued draws; here a mid-frame wrap
	//	overwrites this frame's earliest geometry before the GPU has read any of
	//	it - the command buffer executes at submit. The size is the entire
	//	protection, so the wrap branch in Lock logs when it fires mid-frame.
	mSize *= 4;
	vk.Create(mSize, FALSE, "DVB");
	pVB = vk.Buffer();
#else	//	USE_DX10
	R_CHK(HW.pDevice->CreateVertexBuffer ( mSize, D3DUSAGE_WRITEONLY|D3DUSAGE_DYNAMIC, 0, D3DPOOL_DEFAULT, &pVB, NULL));
	HW.stats_manager.increment_stats_vb(pVB);
#endif	//	USE_DX10

	R_ASSERT(pVB);

	mPosition = 0;
	mDiscardID = 0;

	Msg("* DVB created: %dK", mSize / 1024);
}

void _VertexStream::Destroy()
{
#if defined(USE_VK)
	vk.Destroy();
	pVB = NULL;
#else
	HW.stats_manager.decrement_stats_vb(pVB);
	_RELEASE(pVB);
#endif
	_clear();
}

void* _VertexStream::Lock(u32 vl_Count, u32 Stride, u32& vOffset)
{
#ifdef USE_DX11
	D3D11_MAPPED_SUBRESOURCE MappedSubRes;
#endif

#ifdef DEBUG
	PGO					(Msg("PGO:VB_LOCK:%d",vl_Count));
	VERIFY				(0==dbg_lock);
	dbg_lock			++;
#endif
#if defined(USE_VK)
	//	Stride feeds a divide below (mPosition / Stride); vl_Count == 0 is
	//	a no-op request the D3D backends only catch via the dismissible
	//	assert further down. Checked before anything else so neither can
	//	reach that divide or arm vk_locked on a request that was never
	//	going to lock anything.
	if (0 == Stride || 0 == vl_Count)
		Debug.do_exit(make_string("VK dstream: DVB Lock called with vl_Count=%u, Stride=%u", vl_Count, Stride));

	//	Enforced in every build, not DEBUG-only: GrowNow below may move the
	//	backing buffer, which is only safe because there is never more than
	//	one outstanding pointer into this stream - a second Lock before the
	//	first's Unlock would let growth pull the buffer out from under a
	//	pointer the caller still holds. Debug.do_exit, not R_ASSERT2 or
	//	Debug.fatal - both of those can be dismissed and continue past.
	if (vk_locked)
		Debug.do_exit(make_string("VK dstream: DVB Lock called while already locked"));
	vk_locked = TRUE;
#endif

#if defined(USE_VK)
	//	vl_Count*Stride below is unguarded for every backend (pre-existing);
	//	widen-check it here, BEFORE that narrow multiply runs, since it also
	//	feeds the immediate-growth arithmetic below.
	if (u64(vl_Count) * u64(Stride) > 0xFFFFFFFFu)
		Debug.do_exit(make_string("VK dstream: DVB lock request overflows (vl_Count=%u, Stride=%u)", vl_Count, Stride));
#endif

	// Ensure there is enough space in the VB for this data
	u32 bytes_need = vl_Count * Stride;

#if defined(USE_VK)
	if (!vk_frame_start)
	{
		//	Whatever does not fit past mPosition - either this single
		//	request is bigger than the whole slice, or the append would run
		//	past the end of it - grows the slice right now instead of
		//	wrapping to 0 and corrupting what this frame already wrote.
		//	The actual append lands at the stride-gap position below
		//	(vl_mPosition*Stride, mirroring the shared formula further
		//	down), not at the raw mPosition - a changed Stride since the
		//	last Lock can make that gap nonzero, and sizing off mPosition
		//	alone would let this land past the grown slice's end.
		//	mPosition/Stride+1 stays in u64 throughout - narrowing it to u32
		//	first (as the shared formula further down does) can wrap on its
		//	own +1 when Stride is 1 and mPosition is near U32_MAX.
		u64 vl_mPosition_grow64 = u64(mPosition) / u64(Stride) + 1u;
		u64 required_end64 = vl_mPosition_grow64 * u64(Stride) + u64(bytes_need);
		if (required_end64 > 0xFFFFFFFFu)
			Debug.do_exit(make_string("VK dstream: DVB grow overflows (mPosition=%u, Stride=%u, bytes_need=%u)",
			    mPosition, Stride, bytes_need));
		u32 required_end = u32(required_end64);
		if (required_end > mSize)
		{
			//	The prefix to preserve is mPosition itself - real bytes
			//	already written - not the stride-gap-rounded position.
			if (!vk.GrowNow(mPosition, required_end))
				Debug.do_exit(make_string("VK dstream: DVB mid-frame grow failed for %u bytes", required_end));
			mSize = vk.SliceSize();
		}
	}
	else if (bytes_need > mSize)
	{
		//	Oversized FIRST lock of the frame: nothing to preserve (the
		//	frame has not written anything into this slice yet - the
		//	FLUSH-LOCK branch below starts it at offset 0 regardless of any
		//	stride gap), but the assert below must not fire before growth
		//	gets a chance.
		if (!vk.GrowNow(0, bytes_need))
			Debug.do_exit(make_string("VK dstream: DVB grow-on-oversized-lock failed for %u bytes", bytes_need));
		mSize = vk.SliceSize();
	}
#endif

	R_ASSERT2((bytes_need<=mSize) && vl_Count,
	          make_string("bytes_need = %d, mSize = %d, vl_Count = %d", bytes_need, mSize, vl_Count));

	// Vertex-local info
	u32 vl_mSize = mSize / Stride;
	u32 vl_mPosition = mPosition / Stride + 1;

	// Check if there is need to flush and perform lock
	BYTE* pData = 0;
#if defined(USE_VK)
	//	True frame start - not the D3D-derived wrap arithmetic below, which
	//	growth above has already made moot - decides FLUSH vs APPEND here.
	//	Mid-frame growth always keeps mPosition (retained on mid-frame
	//	growth); only a genuine new frame resets it.
	BOOL flush_lock = vk_frame_start;
#else
	BOOL flush_lock = (vl_Count + vl_mPosition) >= vl_mSize;
#endif
	if (flush_lock)
	{
		// FLUSH-LOCK
		mPosition = 0;
		vOffset = 0;
		mDiscardID ++;

#if defined(USE_VK)
		vk_frame_start = FALSE;
		pData = (BYTE*)vk.MappedAt(0);
#elif defined(USE_DX11)
		HW.pContext->Map(pVB, 0, D3D_MAP_WRITE_DISCARD, 0, &MappedSubRes);
		pData = (BYTE*)MappedSubRes.pData;
		pData += vOffset;
#elif defined(USE_DX10)
		pVB->Map(D3D_MAP_WRITE_DISCARD, 0, (void**)&pData);
		pData += vOffset;
#else	//	USE_DX10
		HRESULT res = pVB->Lock(mPosition, bytes_need, (void**)&pData, LOCKFLAGS_FLUSH);

		if (res != D3D_OK)
			Msg(" pVB->Lock - failed: res = %d,mPosition = %d, bytes_need = %d, &pData = %x, LOCKFLAGS_FLUSH", res,
			    mPosition, bytes_need, (void**)&pData);

#endif	//	USE_DX10
	}
	else
	{
		// APPEND-LOCK
		mPosition = vl_mPosition * Stride;
		vOffset = vl_mPosition;

#if defined(USE_VK)
		//	Both branches reduce to the same thing on a persistently mapped
		//	buffer: the write lands at mPosition bytes into this frame's slice.
		vk_frame_start = FALSE;
		pData = (BYTE*)vk.MappedAt(mPosition);
#elif defined(USE_DX11)
		HW.pContext->Map(pVB, 0, D3D_MAP_WRITE_NO_OVERWRITE, 0, &MappedSubRes);
		pData = (BYTE*)MappedSubRes.pData;
		pData += vOffset * Stride;
#elif defined(USE_DX10)
		pVB->Map(D3D_MAP_WRITE_NO_OVERWRITE, 0, (void**)&pData);
		pData += vOffset * Stride;
#else	//	USE_DX10
		HRESULT res = pVB->Lock(mPosition, bytes_need, (void**)&pData, LOCKFLAGS_APPEND);

		if (res != D3D_OK)
			Msg(" pVB->Lock - failed: res = %d,mPosition = %d, bytes_need = %d, &pData = %x, LOCKFLAGS_APPEND", res,
			    mPosition, bytes_need, (void**)&pData);

#endif	//	USE_DX10
	}
#if defined(USE_VK)
	//	VERIFY below is dismissible - a null MappedAt() result must not
	//	fall through it and hand the caller an invalid writable pointer.
	if (!pData)
		Debug.do_exit(make_string("VK dstream: DVB Lock produced a null pointer (mSize=%u, mPosition=%u)", mSize,
		    mPosition));

	//	Recorded only on a successful Lock: Unlock's reservation check
	//	trusts these to reflect exactly what was granted just above, not
	//	what Unlock's caller later claims.
	vk_reserved_count = vl_Count;
	vk_reserved_stride = Stride;
#endif
	VERIFY(pData);

	return LPVOID(pData);
}

void _VertexStream::Unlock(u32 Count, u32 Stride)
{
#ifdef DEBUG
	PGO					(Msg("PGO:VB_UNLOCK:%d",Count));
	VERIFY				(1==dbg_lock);
	dbg_lock			--;
#endif
#if defined(USE_VK)
	//	Debug.do_exit, not R_ASSERT2 or Debug.fatal - both of those can be
	//	dismissed and continue past. An unmatched Unlock is checked here,
	//	before mPosition mutates.
	if (!vk_locked)
		Debug.do_exit(make_string("VK dstream: DVB Unlock called without a matching Lock"));

	//	Legal Unlock reports Count <= what Lock reserved, zero included -
	//	never more, and never against a different Stride than the one
	//	Lock's pointer was mapped for: either would let cursor math or
	//	Flush() below reinterpret or run past bytes this Lock never
	//	granted.
	if (Count > vk_reserved_count || Stride != vk_reserved_stride)
		Debug.do_exit(make_string("VK dstream: DVB Unlock exceeds reservation (Count=%u, Stride=%u, reserved_count=%u, reserved_stride=%u)",
		    Count, Stride, vk_reserved_count, vk_reserved_stride));

	//	Checked once, widened, and reused below for both the mutation and
	//	the Flush() range - not re-derived from Count*Stride as a raw u32 a
	//	second and third time.
	u64 delta64 = u64(Count) * u64(Stride);
	if (u64(mPosition) + delta64 > 0xFFFFFFFFu)
		Debug.do_exit(make_string("VK dstream: DVB Unlock overflows (mPosition=%u, Count=%u, Stride=%u)",
		    mPosition, Count, Stride));
	u32 delta = u32(delta64);

	mPosition += delta;
#else
	mPosition += Count * Stride;
#endif

	VERIFY(pVB);

#if defined(USE_VK)
	//	Nothing to unmap: the allocation stays mapped for its whole life.
	vk.Flush(mPosition - delta, delta);
	vk_locked = FALSE;
#elif defined(USE_DX11)
	HW.pContext->Unmap(pVB, 0);
#elif defined(USE_DX10)
	pVB->Unmap();
#else	//	USE_DX10
	pVB->Unlock();
#endif	//	USE_DX10
}

void _VertexStream::reset_begin()
{
	old_pVB = pVB;
	Destroy();
}

void _VertexStream::reset_end()
{
	Create();
	//old_pVB				= NULL;
}

_VertexStream::_VertexStream()
{
	_clear();
};

void _VertexStream::_clear()
{
	pVB = NULL;
	mSize = 0;
	mPosition = 0;
	mDiscardID = 0;
#ifdef DEBUG
	dbg_lock	= 0;
#endif
#if defined(USE_VK)
	vk_frame_start = TRUE;
	vk_locked = FALSE;
	vk_reserved_count = 0;
	vk_reserved_stride = 0;
#endif
}

//////////////////////////////////////////////////////////////////////////
void _IndexStream::Create()
{
	//dxRenderDeviceRender::Instance().Resources->Evict		();
	DEV->Evict();

	mSize = rsDIB_Size * 1024;

#if defined(USE_DX10) || defined(USE_DX11)
	D3D_BUFFER_DESC bufferDesc;
	bufferDesc.ByteWidth = mSize;
	bufferDesc.Usage = D3D_USAGE_DYNAMIC;
	bufferDesc.BindFlags = D3D_BIND_INDEX_BUFFER;
	bufferDesc.CPUAccessFlags = D3D_CPU_ACCESS_WRITE;
	bufferDesc.MiscFlags = 0;

	R_CHK(HW.pDevice->CreateBuffer( &bufferDesc, 0, &pIB ));
	HW.stats_manager.increment_stats_ib(pIB);
#elif defined(USE_VK)
	//	Same 4x as the vertex stream above, same reason: a mid-frame wrap on a
	//	persistently mapped ring corrupts this frame's earliest indices.
	mSize *= 4;
	vk.Create(mSize, TRUE, "DIB");
	pIB = vk.Buffer();
#else	//	USE_DX10
	R_CHK(HW.pDevice->CreateIndexBuffer( mSize, D3DUSAGE_WRITEONLY|D3DUSAGE_DYNAMIC, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &
		pIB, NULL));
	HW.stats_manager.increment_stats_ib(pIB);
#endif	//	USE_DX10
	R_ASSERT(pIB);

	mPosition = 0;
	mDiscardID = 0;

	Msg("* DIB created: %dK", mSize / 1024);
}

void _IndexStream::Destroy()
{
#if defined(USE_VK)
	vk.Destroy();
	pIB = NULL;
#else
	HW.stats_manager.decrement_stats_ib(pIB);
	_RELEASE(pIB);
#endif
	_clear();
}

u16* _IndexStream::Lock(u32 Count, u32& vOffset)
{
#ifdef USE_DX11
	D3D11_MAPPED_SUBRESOURCE MappedSubRes;
#endif
	PGO(Msg("PGO:IB_LOCK:%d",Count));
#if defined(USE_VK)
	//	Count == 0 is a no-op request the D3D backends only catch via the
	//	dismissible R_ASSERT further down - checked first so it cannot fall
	//	through that and return a pointer for a request that locks nothing.
	if (0 == Count)
		Debug.do_exit(make_string("VK dstream: DIB Lock called with Count=0"));

	//	Enforced in every build, not DEBUG-only: GrowNow below may move the
	//	backing buffer, which is only safe because there is never more than
	//	one outstanding pointer into this stream. Debug.do_exit, not
	//	R_ASSERT2 or Debug.fatal - both of those can be dismissed and
	//	continue past.
	if (vk_locked)
		Debug.do_exit(make_string("VK dstream: DIB Lock called while already locked"));
	vk_locked = TRUE;

	//	Count*2 below is unguarded for every backend (pre-existing); widen-
	//	check it here, BEFORE that narrow multiply runs, since it also feeds
	//	the immediate-growth arithmetic below.
	if (u64(Count) * 2u > 0xFFFFFFFFu)
		Debug.do_exit(make_string("VK dstream: DIB lock request overflows (Count=%u)", Count));
#endif
	vOffset = 0;
	BYTE* pLockedData = 0;

#if defined(USE_VK)
	u32 bytes_need = Count * 2; // safe: just checked widened above

	if (!vk_frame_start)
	{
		//	Whatever does not fit past mPosition - either this single
		//	request is bigger than the whole slice, or the append would run
		//	past the end of it - grows the slice right now instead of
		//	wrapping to 0 and corrupting what this frame already wrote.
		//	Index units: mPosition is an index count, mSize/required_end are
		//	bytes - the *2 is that conversion, same as the D3D branches
		//	below. Both the prefix and the total are widened and checked
		//	explicitly before either narrows back to u32, rather than
		//	inferring the prefix's safety from the total's check.
		u64 used_prefix64 = u64(mPosition) * 2u;
		if (used_prefix64 > 0xFFFFFFFFu)
			Debug.do_exit(make_string("VK dstream: DIB grow prefix overflows (mPosition=%u)", mPosition));
		u32 used_prefix = u32(used_prefix64);

		u64 required_end64 = used_prefix64 + u64(bytes_need);
		if (required_end64 > 0xFFFFFFFFu)
			Debug.do_exit(make_string("VK dstream: DIB grow overflows (mPosition=%u, Count=%u)", mPosition, Count));
		u32 required_end = u32(required_end64);
		if (required_end > mSize)
		{
			//	The prefix to preserve is used_prefix bytes - real indices
			//	already written.
			if (!vk.GrowNow(used_prefix, required_end))
				Debug.do_exit(make_string("VK dstream: DIB mid-frame grow failed for %u bytes", required_end));
			mSize = vk.SliceSize();
		}
	}
	else if (bytes_need > mSize)
	{
		//	Oversized FIRST lock of the frame: nothing to preserve (the
		//	FLUSH-LOCK branch below starts it at offset 0), but the assert
		//	below must not fire before growth gets a chance.
		if (!vk.GrowNow(0, bytes_need))
			Debug.do_exit(make_string("VK dstream: DIB grow-on-oversized-lock failed for %u bytes", bytes_need));
		mSize = vk.SliceSize();
	}
#endif

	// Ensure there is enough space in the VB for this data
	R_ASSERT((2*Count<=mSize) && Count);

	// If either user forced us to flush,
	// or there is not enough space for the index data,
	// then flush the buffer contents
	u32 dwFlags = LOCKFLAGS_APPEND;
#if defined(USE_VK)
	//	True frame start - not the D3D-derived wrap arithmetic below, which
	//	growth above has already made moot - decides FLUSH vs APPEND here.
	//	Mid-frame growth always keeps mPosition; only a genuine new frame
	//	resets it.
	BOOL flush_lock = vk_frame_start;
#else
	BOOL flush_lock = (2 * (Count + mPosition) >= mSize);
#endif
	if (flush_lock)
	{
		mPosition = 0; // clear position
		dwFlags = LOCKFLAGS_FLUSH; // discard it's contens
		mDiscardID ++;
	}
#if defined(USE_VK)
	//	mPosition counts indices, not bytes - hence the *2, same as the D3D
	//	paths below.
	vk_frame_start = FALSE;
	(void)dwFlags;
	pLockedData = (BYTE*)vk.MappedAt(mPosition * 2);
#elif defined(USE_DX11)
	D3D_MAP MapMode = (dwFlags == LOCKFLAGS_APPEND) ? D3D_MAP_WRITE_NO_OVERWRITE : D3D_MAP_WRITE_DISCARD;
	HW.pContext->Map(pIB, 0, MapMode, 0, &MappedSubRes);
	pLockedData = (BYTE*)MappedSubRes.pData;
	pLockedData += mPosition * 2;
#elif defined(USE_DX10)
	D3D_MAP MapMode = (dwFlags == LOCKFLAGS_APPEND) ? D3D_MAP_WRITE_NO_OVERWRITE : D3D_MAP_WRITE_DISCARD;
	pIB->Map(MapMode, 0, (void**)&pLockedData);
	pLockedData += mPosition * 2;

#else	//	USE_DX10
	pIB->Lock(mPosition * 2, Count * 2, (void**)&pLockedData, dwFlags);
#endif	//	USE_DX10
#if defined(USE_VK)
	//	VERIFY below is dismissible - a null MappedAt() result must not
	//	fall through it and hand the caller an invalid writable pointer.
	if (!pLockedData)
		Debug.do_exit(make_string("VK dstream: DIB Lock produced a null pointer (mSize=%u, mPosition=%u)", mSize,
		    mPosition));

	//	Recorded only on a successful Lock: Unlock's reservation check
	//	trusts this to reflect exactly what was granted just above.
	vk_reserved_count = Count;
#endif
	VERIFY(pLockedData);

	vOffset = mPosition;

	return LPWORD(pLockedData);
}

void _IndexStream::Unlock(u32 RealCount)
{
	PGO(Msg("PGO:IB_UNLOCK:%d",RealCount));
#if defined(USE_VK)
	//	Debug.do_exit, not R_ASSERT2 or Debug.fatal - both of those can be
	//	dismissed and continue past. An unmatched Unlock is checked here,
	//	before mPosition mutates.
	if (!vk_locked)
		Debug.do_exit(make_string("VK dstream: DIB Unlock called without a matching Lock"));

	//	Legal Unlock reports RealCount <= what Lock reserved, zero
	//	included - never more: that would let the mPosition mutation or
	//	Flush() below run past bytes this Lock never granted.
	if (RealCount > vk_reserved_count)
		Debug.do_exit(make_string("VK dstream: DIB Unlock exceeds reservation (RealCount=%u, reserved_count=%u)", RealCount, vk_reserved_count));

	//	Checked in bytes (the unit Flush() below actually uses), not index
	//	count: the *2 conversion can overflow u32 even when the index-count
	//	sum alone would not. Widened once and reused for both the mPosition
	//	mutation and the Flush() range, rather than re-derived as raw u32
	//	multiplies afterward.
	u64 old_position_bytes64 = u64(mPosition) * 2u;
	u64 delta_bytes64 = u64(RealCount) * 2u;
	if (old_position_bytes64 + delta_bytes64 > 0xFFFFFFFFu)
		Debug.do_exit(make_string("VK dstream: DIB Unlock overflows (mPosition=%u, RealCount=%u)", mPosition,
		    RealCount));
	u32 old_position_bytes = u32(old_position_bytes64);
	u32 delta_bytes = u32(delta_bytes64);
#endif
	mPosition += RealCount;
	VERIFY(pIB);
#if defined(USE_VK)
	vk.Flush(old_position_bytes, delta_bytes);
	vk_locked = FALSE;
#elif defined(USE_DX11)
	HW.pContext->Unmap(pIB, 0);
#elif defined(USE_DX10)
	pIB->Unmap();
#else	//	USE_DX10
	pIB->Unlock();
#endif	//	USE_DX10
}

void _IndexStream::reset_begin()
{
	old_pIB = pIB;
	Destroy();
}

void _IndexStream::reset_end()
{
	Create();
	//old_pIB				= NULL;
}
