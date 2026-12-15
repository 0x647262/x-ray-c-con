#ifndef	dx10ConstantBuffer_impl_included
#define	dx10ConstantBuffer_impl_included
#pragma once

//	Copies `bytes` of already-built data into the shadow at `offset`, and
//	marks the buffer for upload only when the bytes actually differ.
//	The shadow always equals what the GPU buffer holds after a Flush (Flush
//	copies the whole shadow), and a freshly built buffer starts with
//	m_bChanged set, so skipping an identical write cannot lose an upload.
//	A write that would cross the buffer end is dropped (the old per-row code
//	only had a debug VERIFY for it).
ICF bool dx10ConstantBuffer::Store(u32 offset, const void* src, u32 bytes)
{
	VERIFY(offset + bytes <= m_uiBufferSize);
	if (offset + bytes > m_uiBufferSize)
		return false;

	BYTE* dst = ((BYTE*)m_pBufferData) + offset;
	if (!memcmp(dst, src, bytes))
		return false;

	CopyMemory(dst, src, bytes);
	m_bChanged = true;
	return true;
}

//	Zero-fill counterpart of Store(): the shadow is rewritten (and the buffer
//	marked changed) only if it holds a non-zero byte in the range.
ICF bool dx10ConstantBuffer::StoreZero(u32 offset, u32 bytes)
{
	VERIFY(offset + bytes <= m_uiBufferSize);
	if (!bytes || offset + bytes > m_uiBufferSize)
		return false;

	BYTE* dst = ((BYTE*)m_pBufferData) + offset;
	//	All bytes zero <=> first byte is zero and the range equals itself shifted by one.
	if (!dst[0] && !memcmp(dst, dst + 1, bytes - 1))
		return false;

	ZeroMemory(dst, bytes);
	m_bChanged = true;
	return true;
}

//	Fills `it` (up to 4 rows) with the transposed 2x4/3x4/4x4 layout the
//	shaders expect and returns the row count.
ICF static u32 dx10_pack_matrix(R_constant* C, const R_constant_load& L, const Fmatrix& A, Fvector4 (&it)[4])
{
	switch (L.cls)
	{
	case RC_2x4:
		it[0].set(A._11, A._21, A._31, A._41);
		it[1].set(A._12, A._22, A._32, A._42);
		return 2;
	case RC_3x4:
		it[0].set(A._11, A._21, A._31, A._41);
		it[1].set(A._12, A._22, A._32, A._42);
		it[2].set(A._13, A._23, A._33, A._43);
		return 3;
	case RC_4x4:
		it[0].set(A._11, A._21, A._31, A._41);
		it[1].set(A._12, A._22, A._32, A._42);
		it[2].set(A._13, A._23, A._33, A._43);
		it[3].set(A._14, A._24, A._34, A._44);
		return 4;
	default:
#ifdef DEBUG
		Debug.fatal		(DEBUG_INFO,"Invalid constant run-time-type for '%s'",*C->name);
#else
		NODEFAULT;
#endif
	}
	return 0;
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, const Fmatrix& A)
{
	VERIFY(RC_float == C->type);

	Fvector4 rows[4];
	const u32 n = dx10_pack_matrix(C, L, A, rows);
	VERIFY(u32((u32)L.index+n*lineSize) <= m_uiBufferSize);
	Store(L.index, rows, n * lineSize);
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, const Fvector4& A)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls || RC_1x1 == L.cls);

	size_t count = 4;
	switch (L.cls)
	{
	case RC_1x1:
		count = 1;
		break;
	case RC_1x2:
		count = 2;
		break;
	case RC_1x3:
		count = 3;
		break;
	case RC_1x4:
		count = 4;
		break;
	default:
		break;
	}

	VERIFY(u32((u32)L.index+count*sizeof(float)) <= m_uiBufferSize);
	Store(L.index, &A[0], u32(count * sizeof(float)));
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, float A)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x1 == L.cls);
	VERIFY(u32((u32)L.index+sizeof(float)) <= m_uiBufferSize);
	Store(L.index, &A, sizeof(float));
}

IC void dx10ConstantBuffer::set(R_constant* C, R_constant_load& L, int A)
{
	VERIFY(RC_int == C->type);
	VERIFY(RC_1x1 == L.cls);
	VERIFY(u32((u32)L.index+sizeof(int)) <= m_uiBufferSize);
	Store(L.index, &A, sizeof(int));
}

IC void dx10ConstantBuffer::seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A)
{
	VERIFY(RC_float == C->type);

	Fvector4 rows[4];
	const u32 n = dx10_pack_matrix(C, L, A, rows);
	//	Element e starts n rows after element e-1
	const u32 base = (u32)L.index + n * lineSize * e;
	VERIFY((base+n*lineSize) <= m_uiBufferSize);
	Store(base, rows, n * lineSize);
}

IC void dx10ConstantBuffer::seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);

	const u32 base = (u32)L.index + lineSize * e;
	VERIFY((base+lineSize) <= m_uiBufferSize);
	Store(base, &A, lineSize);
}

//	Bulk form of seta(C, L, e + i, rows[i]) for i in [0, row_count): one
//	compare and copy over the whole run instead of one per row. Byte-identical
//	to that loop for every row that fits the buffer; rows past the buffer end
//	are dropped.
IC void dx10ConstantBuffer::seta_rows(R_constant* C, R_constant_load& L, u32 e, const Fvector4* rows, u32 row_count)
{
	VERIFY(RC_float == C->type);
	VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);

	const u32 base = (u32)L.index + lineSize * e;
	if (!row_count || base >= m_uiBufferSize)
		return;

	const u32 fit = (m_uiBufferSize - base) / lineSize;
	if (row_count > fit)
		row_count = fit;

	Store(base, rows, row_count * lineSize);
}

//	Raw bytes over the declared size (Shader Bus lanes): `bytes` of data, then
//	zeros up to L.size. Goes through the same value-compare Store() as every
//	other writer, so m_bChanged is only raised when the shadow really changes
//	and R_constants::set_bytes (via GetCBuffer) has already marked the slot dirty.
IC void dx10ConstantBuffer::set_bytes(R_constant_load& L, const void* data, u32 bytes)
{
	VERIFY((u32)L.index + L.size <= m_uiBufferSize);
	const u32 copied = _min(bytes, L.size);
	if (copied)
		Store(L.index, data, copied);
	if (L.size > copied)
		StoreZero(L.index + copied, L.size - copied);
}

IC void* dx10ConstantBuffer::AccessDirect(R_constant_load& L, u32 DataSize)
{
	//	Check buffer size in client code: don't know if actual data will cross
	//	buffer boundaries.
	VERIFY(L.index<(int)m_uiBufferSize);
	BYTE* res = ((BYTE*)m_pBufferData) + L.index;

	if ((u32)L.index + DataSize <= m_uiBufferSize)
	{
		m_bChanged = true;
		return res;
	}
	else return 0;
}

#endif	//	dx10ConstantBuffer_impl_included
