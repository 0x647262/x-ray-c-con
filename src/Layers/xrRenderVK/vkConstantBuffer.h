// vkConstantBuffer.h : CPU-side shadow of one reflected constant block.
//
// Counterpart of dx10ConstantBuffer, minus the GPU object. D3D11 keeps a real
// ID3D11Buffer per slot and maps it at flush; R5 keeps only the bytes and
// copies them into a VK_ConstantRing slice at draw time, so the shadow is a
// plain byte array plus a dirty flag.
//
// Write semantics are byte-identical to dx10ConstantBuffer_impl.h - same
// row-major matrix expansion, same treatment of R_constant_load::index as a
// *byte* offset (not a register index), same partial write for float2/float3.
// Diverging here would show up as constants landing in the wrong slot with no
// validation error to point at it.

#pragma once

// Self-sufficient the same way vkDStreams.h is: this header embeds VkBuffer/
// VK_NULL_HANDLE by value (m_ring_buffer below), and it is reachable from
// r_constants.h - which a shared xrRender translation unit can include
// standalone, before anything else has pulled in <vulkan/vulkan.h> with the
// Win32 platform surface. Pulling the device layer in here, rather than
// relying on inclusion order elsewhere, is what makes that safe regardless
// of which header reaches this one first.
#include "vkHW.h"

struct R_constant;
struct R_constant_load;

// 4A-1 bulk bone-palette write counters (-dxdebug only; increments test
// dxdebug first). verify_* belong to the 1-in-64-frame check that compares
// the shadow bytes with what the legacy per-row path writes.
struct VK_BonePaletteStats
{
    std::atomic<u32> bulk_calls{0};          // seta_rows calls (one per stage per chunk)
    std::atomic<u64> bulk_rows{0};           // rows those calls wrote
    std::atomic<u32> verify_calls{0};        // checked (stage, chunk) ranges
    std::atomic<u64> verify_rows{0};         // rows compared
    std::atomic<u32> verify_bad_calls{0};    // ranges with >= 1 mismatching row
    std::atomic<u64> verify_bad_rows{0};     // mismatching rows
};
extern VK_BonePaletteStats BonePaletteStatsVK;

class VK_ConstantBufferShadow
{
public:
    // Reflected block size. Set when a shader binds; writes past it are a bug
    // in the reflection, not something to paper over by growing.
    void            Reserve(u32 bytes);
    u32             Size() const { return m_size; }
    const void*     Data() const { return m_data.data(); }

    bool            Changed() const { return m_changed; }
    void            MarkClean() { m_changed = false; }

    // What the currently bound shader's block actually needs, as opposed to the
    // capacity, which is a high-water mark across every shader that ever used
    // this stage slot. Uploading the capacity makes a small shader pay for the
    // largest one that preceded it, which is most of the constant traffic.
    u32             ActiveSize() const { return m_active; }

    // Where this block last landed in the constant ring, and the engine frame
    // that upload belongs to. The ring restarts every frame, so an offset from
    // an earlier frame names storage that has since been handed to someone
    // else and must not be reused.
    u32             RingOffset() const { return m_ring_offset; }
    u32             RingFrame() const { return m_ring_frame; }
    // Which VkBuffer RingOffset() is relative to - VK_ConstantRing::buffer
    // normally, or its spill buffer when the primary slice was full at
    // upload time (VK_ConstantRing::Alloc's out_buffer). A cached offset is
    // only ever meaningful together with the buffer it came from: binding it
    // against the WRONG buffer (e.g. always assuming the primary) reads
    // whatever bytes happen to sit at that offset in a buffer this block was
    // never written into.
    VkBuffer        RingBuffer() const { return m_ring_buffer; }
    void            MarkUploaded(VkBuffer buffer, u32 offset, u32 frame, u32 size)
    {
        m_ring_buffer = buffer;
        m_ring_offset = offset;
        m_ring_frame = frame;
        m_ring_size = size;
        m_changed = false;
        //	The caller copied the SHADOW into that slice, so the shadow is the
        //	authority again whatever it was before, and any direct pointer into
        //	it has been consumed by the draw that follows.
        m_ring_direct = false;
        m_ring_drawn = false;
        m_direct_shadow_out = false;
    }
    // How many bytes the cached offset actually covers. A later binding can ask
    // for a larger block without growing capacity, and reusing the offset would
    // then advertise a range longer than what was written - whose tail is other
    // draws' constants, with nothing to flag it.
    u32             RingSize() const { return m_ring_size; }

    // TRUE while the ring slice named by RingOffset - not m_data - holds this
    // block's live bytes. Set by AccessDirect when it hands a large block's
    // producer ring memory to write into; see the note there.
    bool            RingDirect() const { return m_ring_direct; }

    // A recorded draw has named the current slice. The GPU reads those bytes
    // when it reaches that command, so the next direct write must take a fresh
    // slice instead of overwriting them.
    void            MarkDrawn() { m_ring_drawn = true; m_direct_shadow_out = false; }

    // Copies a ring-resident block back into the shadow. Every path that
    // uploads from m_data must call this first, or it publishes whatever the
    // shadow held before the direct writes began. No-op unless ring-direct.
    void            SyncFromRing();

    void set(R_constant* C, R_constant_load& L, const Fmatrix& A);
    void set(R_constant* C, R_constant_load& L, const Fvector4& A);
    void set(R_constant* C, R_constant_load& L, float A);
    void set(R_constant* C, R_constant_load& L, int A);
    void seta(R_constant* C, R_constant_load& L, u32 e, const Fmatrix& A);
    void seta(R_constant* C, R_constant_load& L, u32 e, const Fvector4& A);

    // Raw bytes over the declared size (Shader Bus lanes): min(bytes, L.size) of
    // `data`, then zeros up to L.size. A write that leaves the shadow's bytes
    // unchanged does not raise the dirty flag (dx10ConstantBuffer::set_bytes
    // value-compares in Store() for the same reason: the bus rewrites every lane
    // per draw). A constant that reflected with size 0 writes nothing.
    void set_bytes(R_constant* C, R_constant_load& L, const void* data, u32 bytes);

    // Writes row_count consecutive float4 elements starting at element `e` -
    // byte-identical to row_count calls of seta(C, L, e + i, rows[i]): the same
    // first row offset (L.index + 16*e), one row at a time dropped once it would
    // leave the block (the shared overflow log fires once, as it does per row),
    // and a single Access() - so a single SyncFromRing / dirty-flag set - for
    // the rows that fit instead of one per row.
    void seta_rows(R_constant* C, R_constant_load& L, u32 e, const Fvector4* rows, u32 row_count);

    // -dxdebug: how many of `rows` (as the legacy per-row path would have left
    // them at elements e + i, dropping any row past the block) do NOT match this
    // shadow's bytes. Read-only; also feeds BonePaletteStatsVK and logs the first
    // mismatch once.
    u32 VerifyRows(R_constant* C, R_constant_load& L, u32 e, const Fvector4* rows, u32 row_count);

    void* AccessDirect(R_constant_load& L, u32 DataSize);

private:
    // Returns null when the write would leave the block, after logging once.
    // dx10ConstantBuffer VERIFYs instead, which is a no-op in release; a shader
    // mod whose reflection disagrees with the engine must not corrupt the heap.
    void* Access(u32 offset, u32 extent, LPCSTR who);

    xr_vector<u8>   m_data;
    u32             m_size = 0;
    bool            m_changed = false;
    // Bytes covered by the cached offset; see RingSize.
    u32             m_ring_size = 0;
    bool            m_active_logged = false;
    // Ring reuse bookkeeping; see MarkUploaded/RingBuffer. u32(-1) is "never
    // uploaded", which no engine frame number matches. m_ring_buffer is
    // which VkBuffer m_ring_offset is relative to; m_ring_mapped is the
    // matching CPU-mapped base, used only by the ring-direct path
    // (SyncFromRing, AccessDirect) which reads the ring back on the CPU -
    // the ordinary upload path (MarkUploaded) never reads its own upload
    // back, so it has no need for a mapped pointer, only the VkBuffer handle
    // for the next draw's descriptor bind.
    VkBuffer        m_ring_buffer = VK_NULL_HANDLE;
    u8*             m_ring_mapped = nullptr;
    u32             m_ring_offset = 0;
    u32             m_ring_frame = u32(-1);
    // Write-through bookkeeping; see RingDirect / MarkDrawn.
    bool            m_ring_direct = false;
    bool            m_ring_drawn = false;
    // TRUE while a producer still holds a raw pointer into m_data handed out by
    // AccessDirect. Opening a write-through epoch under one is what would
    // silently drop that producer's writes - see AccessDirect.
    bool            m_direct_shadow_out = false;
    // Current binding's requirement; see ActiveSize.
    u32             m_active = 0;
    bool            m_overflow_logged = false;

    static const u32 lineSize = sizeof(Fvector4);
};
