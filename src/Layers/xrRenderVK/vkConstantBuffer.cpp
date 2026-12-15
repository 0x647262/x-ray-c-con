// vkConstantBuffer.cpp : CPU-side constant block shadow.

#include "stdafx.h"
#include "../xrRender/RenderDebug.h"
#include "vkConstantBuffer.h"
#include "vkConstantRing.h"
#include "vkDraw.h"
#include "vkLog.h"
#include "../xrRender/r_constants.h"

//	Write-through admission rule (VK_ConstantBufferShadow::AccessDirect). Only
//	blocks whose direct region is both BIG and most of the block are handed ring
//	memory: the saving is one copy of the region per draw, the standing cost is
//	one copy of the block whenever an ordinary set_c pulls it back out of the
//	ring (SyncFromRing). Both bounds are needed - a 128-byte lights array inside
//	a 2 KB block would pay the pull-back for almost no saving.
//	As filed, this admits exactly one class: the detail manager's per-instance
//	`array` (hw_BatchSize * 4 float4 = 3904 B of a ~4-6 KB $Globals), which the
//	measurements name as the ring's dominant customer at ~26 MB/frame.
static const u32 k_direct_min_bytes = 1024;
VK_BonePaletteStats BonePaletteStatsVK;


void VK_ConstantBufferShadow::Reserve(u32 bytes)
{
    //	Always the current requirement, even when the buffer is already big
    //	enough: the descriptor range and the upload are sized from this, and a
    //	stale value would either overrun what was written or waste the ring.
    m_active = bytes;
    if (bytes <= m_size)
        return;
    m_size = bytes;
    m_data.resize(bytes, 0);
    m_overflow_logged = false;
}

void VK_ConstantBufferShadow::SyncFromRing()
{
    if (!m_ring_direct)
        return;
    m_ring_direct = false;
    //	m_ring_mapped, not ConstantRingVK.mapped: the direct write this is
    //	unwinding may have gone to the spill buffer (VK_ConstantRing::Alloc,
    //	when the primary slice was full at the time), and
    //	ConstantRingVK.mapped only ever names the PRIMARY buffer - reading
    //	through it here would pull bytes from the wrong buffer entirely
    //	whenever this block's direct write actually landed in the spill.
    if (!m_ring_mapped)
        return;
    //	Bounded by both sides: the slice covers m_ring_size, the shadow m_size,
    //	and a Reserve between the write and here can have moved either.
    const u32 n = (m_ring_size < m_size) ? m_ring_size : m_size;
    if (n)
        CopyMemory(m_data.data(), m_ring_mapped + m_ring_offset, n);
    //	Deliberately NOT frame-gated. A slice from an earlier frame holds bytes
    //	the GPU may already have consumed, but it is still this block's own
    //	storage and still the last thing written to it - and the alternative,
    //	leaving the shadow's stale pre-write bytes in place, is strictly worse.
    //
    //	ponytail: this READS the ring, which is host-write-combined memory
    //	(VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT, vkConstantRing.cpp)
    //	and therefore slow to read back. It runs once per direct epoch, not per
    //	batch - the detail path opens one epoch per pass - so it is a few KB a
    //	pass against the per-batch copies it removes. If that ever shows up,
    //	record the direct region's offset/extent and restore only that range:
    //	everything else in the slice was copied FROM the shadow and is already
    //	there.
}

void* VK_ConstantBufferShadow::Access(u32 offset, u32 extent, LPCSTR who)
{
    //	An ordinary write makes the shadow the authority again, so anything the
    //	producer wrote straight into the ring has to come back first - otherwise
    //	the full-block upload this write triggers would publish the shadow's
    //	pre-write bytes over it.
    if (m_ring_direct)
        SyncFromRing();

    if (offset + extent > m_size)
    {
        // One line per shadow, not per draw: a mismatch fires thousands of
        // times a frame and would bury the rest of the log.
        if (!m_overflow_logged)
        {
            m_overflow_logged = true;
            if (RenderDebug::Enabled())
                RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                	"VK constants: '%s' writes %u..%u, block is %u B - constant dropped",
                    who ? who : "<unnamed>", offset, offset + extent, m_size);
        }
        return nullptr;
    }
    m_changed = true;
    if (offset + extent > m_active)
    {
        //	Within capacity but past what this shader declared: the upload is
        //	sized from m_active, so the write would never reach the GPU. Capacity
        //	is a high-water mark, so this means the reflected layouts of two
        //	shaders sharing the slot disagree.
        if (!m_active_logged)
        {
            m_active_logged = true;
            if (RenderDebug::Enabled())
                RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                	"VK constants: '%s' writes %u..%u, bound block is %u B - not uploaded",
                    who ? who : "<unnamed>", offset, offset + extent, m_active);
        }
    }
    return m_data.data() + offset;
}

void VK_ConstantBufferShadow::set(R_constant* C, R_constant_load& L, const Fmatrix& A)
{
    VERIFY(RC_float == C->type);

    u32 rows = 0;
    switch (L.cls)
    {
    case RC_2x4: rows = 2; break;
    case RC_3x4: rows = 3; break;
    case RC_4x4: rows = 4; break;
    default:
        //	Budgeted, not per-call. See the vector overload below for the full
        //	reasoning and the outstanding cross-backend TODO; the same applies
        //	here. dxdebug short-circuits FIRST because r5_report_once spends
        //	a budget slot as a side effect (vkDraw.cpp:91-96).
        if (RenderDebug::Enabled() && r5_report_once("VK constants: run-time class is not a matrix", 8))
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            	"VK constants: '%s' has run-time class %u, not a matrix", C->name.c_str(), u32(L.cls));
        return;
    }

    Fvector4* it = (Fvector4*)Access(u32(L.index), rows * lineSize, C->name.c_str());
    if (!it)
        return;

    // Transposed on the way in, exactly as D3D11 does: the shader side is
    // row-major (-Zpr) and the engine's Fmatrix is column-major.
    it[0].set(A._11, A._21, A._31, A._41);
    if (rows > 1) it[1].set(A._12, A._22, A._32, A._42);
    if (rows > 2) it[2].set(A._13, A._23, A._33, A._43);
    if (rows > 3) it[3].set(A._14, A._24, A._34, A._44);
}

void VK_ConstantBufferShadow::set(R_constant* C, R_constant_load& L, const Fvector4& A)
{
    VERIFY(RC_float == C->type);

    u32 count = 4;
    switch (L.cls)
    {
    case RC_1x1: count = 1; break;
    case RC_1x2: count = 2; break;
    case RC_1x3: count = 3; break;
    case RC_1x4: count = 4; break;
    default:
        //	Budgeted at 8 reports per level, NOT one per call: r5_report_once
        //	re-arms on level transition. A run-time class that is not a vector
        //	(matrix, sampler, ...) is refused; L.cls is the reflected shader
        //	type and writing four floats into a smaller slot would corrupt the
        //	adjacent members.
        //
        //	RC_1x1 is accepted with count = 1: a scalar-declared constant that
        //	reaches this vector overload only takes `.x`, so no neighbour is
        //	touched. (DX11's release build instead falls through to count = 4
        //	for RC_1x1 and writes 16 bytes into the 4-byte slot.) The shared
        //	`ssfx_wpn_dof_2` binder calls the scalar overload directly.
        if (RenderDebug::Enabled() && r5_report_once("VK constants: run-time class is not a vector", 8))
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            	"VK constants: '%s' has run-time class %u, not a vector", C->name.c_str(), u32(L.cls));
        return;
    }

    // Only `count` floats: writing all four would stomp the next member, which
    // for a float3 packed against a float is a live corruption.
    void* it = Access(u32(L.index), count * sizeof(float), C->name.c_str());
    if (it)
        CopyMemory(it, &A[0], count * sizeof(float));
}

void VK_ConstantBufferShadow::set(R_constant* C, R_constant_load& L, float A)
{
    VERIFY(RC_float == C->type);
    VERIFY(RC_1x1 == L.cls);
    void* it = Access(u32(L.index), sizeof(float), C->name.c_str());
    if (it)
        *(float*)it = A;
}

void VK_ConstantBufferShadow::set(R_constant* C, R_constant_load& L, int A)
{
    VERIFY(RC_int == C->type);
    VERIFY(RC_1x1 == L.cls);
    void* it = Access(u32(L.index), sizeof(int), C->name.c_str());
    if (it)
        *(int*)it = A;
}

void VK_ConstantBufferShadow::seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A)
{
    VERIFY(RC_float == C->type);

    u32 rows = 0;
    switch (L.cls)
    {
    case RC_2x4: rows = 2; break;
    case RC_3x4: rows = 3; break;
    case RC_4x4: rows = 4; break;
    default:
        if (RenderDebug::Enabled())
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
            	"VK constants: '%s' has run-time class %u, not a matrix array", C->name.c_str(), u32(L.cls));
        return;
    }

    const u32 base = u32(L.index) + rows * lineSize * e;
    Fvector4* it = (Fvector4*)Access(base, rows * lineSize, C->name.c_str());
    if (!it)
        return;

    it[0].set(A._11, A._21, A._31, A._41);
    if (rows > 1) it[1].set(A._12, A._22, A._32, A._42);
    if (rows > 2) it[2].set(A._13, A._23, A._33, A._43);
    if (rows > 3) it[3].set(A._14, A._24, A._34, A._44);
}

void VK_ConstantBufferShadow::seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A)
{
    VERIFY(RC_float == C->type);
    VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);

    // Array elements are one full float4 apart whatever the element's own
    // width, matching dx10ConstantBuffer_impl.h.
    const u32 base = u32(L.index) + lineSize * e;
    Fvector4* it = (Fvector4*)Access(base, lineSize, C->name.c_str());
    if (it)
        it->set(A);
}

void VK_ConstantBufferShadow::set_bytes(R_constant* C, R_constant_load& L, const void* data, u32 bytes)
{
    const u32 size = L.size;
    if (!size)
        return;

    const u32 offset = u32(L.index);
    const u32 copied = (bytes < size) ? bytes : size;

    //	Value compare first, on the shadow as it stands: the bus rewrites every
    //	lane for every draw and a write that changes nothing must not re-upload
    //	the block. Only valid while the shadow is the authority; a ring-direct
    //	block goes through Access() (which pulls the ring back) and writes
    //	unconditionally. An out-of-block offset also falls through so Access()
    //	logs it once and drops the write.
    if (!m_ring_direct && offset + size <= m_size && offset + size <= m_active)
    {
        const u8* cur = m_data.data() + offset;
        bool same = !copied || memcmp(cur, data, copied) == 0;
        for (u32 i = copied; same && i < size; ++i)
            same = (cur[i] == 0);
        if (same)
            return;
    }

    u8* it = (u8*)Access(offset, size, C->name.c_str());
    if (!it)
        return;
    if (copied)
        CopyMemory(it, data, copied);
    if (size > copied)
        ZeroMemory(it + copied, size - copied);
}

void VK_ConstantBufferShadow::seta_rows(R_constant* C, R_constant_load& L, u32 e, const Fvector4* rows, u32 row_count)
{
    VERIFY(RC_float == C->type);
    VERIFY(RC_1x4 == L.cls || RC_1x3 == L.cls || RC_1x2 == L.cls);

    // Same arithmetic as seta(Fvector4): array elements are one full float4
    // apart, element `e` starts at L.index + 16*e.
    const u32 base = u32(L.index) + lineSize * e;
    //	Per-row overflow parity: the per-row path calls Access(base + 16*i, 16)
    //	for each row and drops the row when base + 16*(i+1) > m_size, so exactly
    //	the first max_rows rows land. Rows are dropped from the tail only (a later
    //	row is further past the end), never from the middle.
    const u32 max_rows = (m_size > base) ? (m_size - base) / lineSize : 0;
    const u32 n = (row_count < max_rows) ? row_count : max_rows;
    if (n < row_count)
    {
        //	Row `n` is the first one the per-row path would have dropped. Run it
        //	through Access() so the once-per-shadow overflow log fires exactly as
        //	it does there; it returns null (base + 16*(n+1) > m_size by
        //	construction of max_rows), so nothing is written or marked changed.
        Access(base + lineSize * n, lineSize, C->name.c_str());
    }
    if (!n)
        return;

    u8* dst = (u8*)Access(base, lineSize * n, C->name.c_str());
    if (!dst)
        return;

    if (RenderDebug::Enabled())
    {
        BonePaletteStatsVK.bulk_calls.fetch_add(1, std::memory_order_relaxed);
        BonePaletteStatsVK.bulk_rows.fetch_add(n, std::memory_order_relaxed);
    }
    memcpy(dst, rows, lineSize * n);
}

u32 VK_ConstantBufferShadow::VerifyRows(R_constant* C, R_constant_load& L, u32 e, const Fvector4* rows, u32 row_count)
{
    const u32 base = u32(L.index) + lineSize * e;
    u32 bad = 0;
    u32 checked = 0;
    u32 first_bad = u32(-1);
    //	Legacy parity, derived row by row (NOT from seta_rows' max_rows): row i is
    //	present iff base + 16*(i+1) <= m_size; the first row that is not ends the run.
    for (u32 i = 0; i < row_count; ++i)
    {
        const u32 off = base + lineSize * i;
        if (off + lineSize > m_size)
            break;
        ++checked;
        if (0 != memcmp(m_data.data() + off, &rows[i], lineSize))
        {
            if (first_bad == u32(-1))
                first_bad = i;
            ++bad;
        }
    }
    BonePaletteStatsVK.verify_calls.fetch_add(1, std::memory_order_relaxed);
    BonePaletteStatsVK.verify_rows.fetch_add(checked, std::memory_order_relaxed);
    if (bad)
    {
        BonePaletteStatsVK.verify_bad_calls.fetch_add(1, std::memory_order_relaxed);
        BonePaletteStatsVK.verify_bad_rows.fetch_add(bad, std::memory_order_relaxed);
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true, std::memory_order_relaxed))
            RendererLog(ELogCategory::Resource, ELogSeverity::Error, ERendererLogVisibility::MainAndDedicated,
                "VK bone palette: bulk set_ca_rows left %u of %u rows differing from the legacy per-row write "
                "('%s' element %u, first bad row %u) - the packing or the bulk write is wrong",
                bad, checked, C->name.c_str(), e, first_bad);
    }
    return bad;
}

void* VK_ConstantBufferShadow::AccessDirect(R_constant_load& L, u32 DataSize)
{
    const u32 offset = u32(L.index);

    //	Write-through. The default path hands the producer shadow memory and the
    //	draw path then copies the WHOLE block into the ring, so a ~4 KB block
    //	filled per batch is walked twice per batch. Here the producer is given
    //	the ring slice itself: it writes once, and PrepareDrawVK's existing
    //	"unchanged, this frame, big enough" gate finds nothing to upload and just
    //	names the offset.
    //
    //	Three invariants this must not break, in the order they bite:
    //
    //	(a) per-frame re-allocation. A slice belongs to one frame in flight, so
    //	    an offset from an earlier frame names storage that has been handed to
    //	    someone else. Nothing special is needed to honour it here - every
    //	    epoch takes a FRESH Alloc, and the reuse branch below is gated on
    //	    RingFrame() == this frame.
    //	(b) the detail manager's post-flush remap (vkDetailManager_VS.cpp,
    //	    CDetailManager::hw_Render_dump). Its re-Access after each batch used
    //	    to matter only for the dirty flag; here it is what takes the next
    //	    slice, since the batch just recorded reads the previous one. Same
    //	    contract, harder consequence - it still must not be hoisted.
    //	(c) partial writes. Everything OUTSIDE the direct region is copied into
    //	    the new slice from whichever copy is live - the previous slice while
    //	    this block is still ring-direct, the shadow otherwise - so members
    //	    another producer set by name survive. INSIDE the region nothing is
    //	    copied: the producer asked for DataSize bytes and the draw it issues
    //	    covers only what it filled (the detail draw is sized dwBatch
    //	    instances, not hw_BatchSize). A producer that writes part of its
    //	    region and then draws ALL of it would read uninitialised ring bytes -
    //	    which is why admission is a named class, not a size test alone.
    //	Shares the draw-path memo's bisect switch rather than growing a second
    //	console var: 0 puts this block back on the shadow AND forces every draw
    //	to re-record, so one toggle takes the whole CPU-saving layer out. A
    //	defect that survives `r__vkdebug_elision 0` has exonerated both; one that
    //	heals under it is separated afterwards by the write-through count on the
    //	`* VK elision:` line, which reads 0 while the switch is off.
    extern int r__vkdebug_elision;
    if (r__vkdebug_elision && m_active && offset + DataSize <= m_active && ConstantRingVK.mapped)
    {
        const bool live = (m_ring_direct && m_ring_frame == Device.dwFrame && m_ring_size >= m_active);

        //	Second direct block of the same draw (the detail pass takes `array`
        //	and `exdata` back to back): the slice is still open, so it must be
        //	appended to rather than replaced, whatever its own size test says.
        if (live && !m_ring_drawn)
            return m_ring_mapped + m_ring_offset + offset;

        //	An epoch may not open while a producer still holds a SHADOW pointer
        //	from an earlier AccessDirect on this same block, because the open
        //	copies the shadow ONCE and everything written through that pointer
        //	afterwards lands in the shadow the draw no longer reads. The detail
        //	pass does exactly that: it takes `exdata` (too small to admit) before
        //	`array`, then fills both inside the batch loop. So the batch that
        //	opens a pass stays on the shadow, and the post-flush re-arm - which
        //	asks for `array` FIRST, after MarkDrawn cleared this - is what puts
        //	every batch after it on the ring. That is the shape the traffic is
        //	in: one shadow batch per pass, the rest write-through.
        //	MEASURED NET LOSS, OFF BY DEFAULT (2026-08-11). The saving is one
        //	cached 4 KB memcpy per batch, about a microsecond. The cost is that
        //	the shadow is no longer authoritative, so any later touch of ANOTHER
        //	constant in the same $Globals block has to SyncFromRing - a 4 KB read
        //	out of HOST_ACCESS_SEQUENTIAL_WRITE memory, which is uncached and
        //	roughly two orders of magnitude slower than the copy it replaced. The
        //	detail path sets other constants every batch, so it paid that on
        //	every one: the census measured 19.9 us per batch against DX11's ~3.8,
        //	1104 batches a frame, ~22 ms of a 37 ms frame. Turning it off is a
        //	one-line change to this gate rather than a revert because the
        //	mechanism is sound and re-earns its keep the moment the shadow stops
        //	being a read-back source - keep the block's own mirror updated on the
        //	direct write, and SyncFromRing disappears along with the WC read.
        extern int r__vk_const_writethrough;
        if (r__vk_const_writethrough && !m_direct_shadow_out &&
            DataSize >= k_direct_min_bytes && DataSize * 2 >= m_active)
        {
            //	The slice is closed (drawn) or belongs to a past frame, so a new
            //	one is due and the shadow is about to be its source for
            //	everything outside the direct region. Reclaim first, or that copy
            //	publishes the shadow's pre-write bytes over whatever a previous
            //	direct write put in the ring.
            if (m_ring_direct && !live)
                SyncFromRing();

            VkBuffer new_buffer = VK_NULL_HANDLE;
            u32 new_offset = 0;
            void* dst = ConstantRingVK.Alloc(m_active, new_offset, new_buffer);
            if (dst)
            {
                const u8* src = live ? (m_ring_mapped + m_ring_offset) : m_data.data();
                if (offset)
                    CopyMemory(dst, src, offset);
                const u32 tail = offset + DataSize;
                if (tail < m_active)
                    CopyMemory((u8*)dst + tail, src + tail, m_active - tail);

                m_ring_buffer = new_buffer;
                //	Reconstructs the mapped base Alloc() wrote into (dst ==
                //	base + new_offset for both the primary and spill cases),
                //	rather than adding a second out-parameter to Alloc() for
                //	a value the caller already has the arithmetic for.
                m_ring_mapped = (u8*)dst - new_offset;
                m_ring_offset = new_offset;
                m_ring_frame = Device.dwFrame;
                m_ring_size = m_active;
                m_ring_direct = true;
                m_ring_drawn = false;
                //	The bytes are already where the draw will read them, so the
                //	upload gate must find the block clean. MarkUploaded is not
                //	used: it means "copied FROM the shadow" and clears exactly
                //	the flag being set here.
                m_changed = false;
                //	What the draw path would have copied, minus what was copied
                //	here. See VK_DrawStats::direct_writethrough.
                ++DrawStatsVK.direct_writethrough;
                DrawStatsVK.direct_bytes_saved += DataSize;
                return (u8*)dst + offset;
            }
            //	Slice full - fall through to the shadow. The draw path allocates
            //	too and reports the drop there; failing twice over one frame's
            //	exhaustion would say nothing new.
        }
    }

    //	Shadow path. The pointer outlives this call - the producer fills it and
    //	the draw follows - so record that one is outstanding; see the guard above.
    void* p = Access(offset, DataSize, "AccessDirect");
    if (p)
        m_direct_shadow_out = true;
    return p;
}
