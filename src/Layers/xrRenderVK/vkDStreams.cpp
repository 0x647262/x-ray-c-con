// vkDStreams.cpp : see vkDStreams.h.

#include "stdafx.h"
#include "vkDStreams.h"
#include "vkLog.h"

BOOL VK_DynBuffer::Allocate(u32 slice_size)
{
	//	m_buffer.size (the memory-statistics field below) and FrameBase()'s
	//	slice_size * frame-index product both compute in u32; refuse here,
	//	before either ever runs, rather than let the total silently wrap.
	//	This is the only place the total size is decided, so every later
	//	u32 use of slice_size * m_frames - including FrameBase(), which has
	//	no cheap way to re-check on its own hot path - is safe once this
	//	passes.
	if (u64(slice_size) * m_frames > 0xFFFFFFFFu)
	{
		VkLog(ELogCategory::Memory, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK_DynBuffer[%s]: %u KB x %u frames overflows - refusing", m_name.c_str(), slice_size / 1024,
		    m_frames);
		m_buffer.handle = nullptr;
		m_alloc = VK_NULL_HANDLE;
		m_slice_size = 0;
		return FALSE;
	}

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = VkDeviceSize(slice_size) * m_frames;
	bci.usage = m_index ? VK_BUFFER_USAGE_INDEX_BUFFER_BIT : VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;

	// Same allocation policy as VK_ConstantRing: VMA_MEMORY_USAGE_CPU_TO_GPU is
	// deprecated and only guarantees HOST_VISIBLE, which would let the GPU read
	// stale geometry with nothing in validation to say so.
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

	VmaAllocationInfo ai;
	VkBuffer buffer = VK_NULL_HANDLE;
	if (vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &buffer, &m_alloc, &ai) != VK_SUCCESS)
	{
		VkLog(ELogCategory::Memory, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated, "VK_DynBuffer[%s]: vmaCreateBuffer failed for %u KB", m_name.c_str(), u32(bci.size / 1024));
		m_buffer.handle = nullptr;
		m_alloc = VK_NULL_HANDLE;
		m_slice_size = 0;
		return FALSE;
	}
	m_buffer.handle = buffer;
	m_buffer.size = u32(bci.size);
	m_mapped = ai.pMappedData;
	m_slice_size = slice_size;
	//	Overwrites without freeing: Create runs Destroy() first, and GrowNow
	//	holds the previous pointer and releases it itself on success. Only
	//	the per-frame-slice streams are shadowed (see the header).
	m_shadow = (m_frames > 1) ? xr_alloc<u8>(slice_size) : nullptr;

	VkMemoryPropertyFlags props = 0;
	vmaGetAllocationMemoryProperties(HWVK.vma_allocator, m_alloc, &props);
	m_coherent = (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? TRUE : FALSE;
	if (!m_coherent)
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK_DynBuffer[%s]: heap is not HOST_COHERENT - Flush() now pays for an "
		    "explicit vmaFlushAllocation on every lock", m_name.c_str());

	VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly, "VK_DynBuffer[%s]: %u KB per frame, %u frames", m_name.c_str(), slice_size / 1024, m_frames);
	return TRUE;
}

BOOL VK_DynBuffer::Create(u32 slice_size, BOOL index, LPCSTR debug_name, u32 frames)
{
	Destroy();

	m_name = debug_name ? debug_name : "dynamic";
	m_frames = frames ? frames : 1;
	m_index = index;

	return Allocate(slice_size);
}

void VK_DynBuffer::Destroy()
{
	if (m_buffer.handle)
	{
		// Callers reach here from reset_begin (device reset) and from teardown,
		// both of which have already idled the device. Destroying a buffer the
		// GPU is still reading is silent corruption, not a validation error.
		vmaDestroyBuffer(HWVK.vma_allocator, Handle(), m_alloc);
		xr_free(m_shadow);
		m_buffer.handle = nullptr;
		m_buffer.size = 0;
		m_alloc = VK_NULL_HANDLE;
		m_mapped = nullptr;
		m_slice_size = 0;
		m_frames = 1;
	}
}

void VK_DynBuffer::NoteFrameHighWater(u32 position)
{
	frame_peak = position;
	if (position > frame_peak_max)
	{
		frame_peak_max = position;
		frame_peak_max_frame = Device.dwFrame;
	}
}

BOOL VK_DynBuffer::GrowNow(u32 used_prefix_bytes, u32 required_end_bytes)
{
	if (!m_buffer.handle)
		return FALSE;
	if (required_end_bytes <= m_slice_size)
		return TRUE;

	//	Host-visible memory, times every frame in flight, so this cannot grow
	//	without bound on its own initiative - doubling converges fast on a
	//	scene's real peak. required_end_bytes is what THIS call needs right
	//	now, though, and always wins over the ceiling: a lock about to fail
	const u32 ceiling = m_index ? 16u * 1024 * 1024 : 128u * 1024 * 1024;
	u32 want = m_slice_size;
	while (want < required_end_bytes)
	{
		//	Widen before narrowing back to `want`: want*2 as u32 can wrap,
		//	and a wrapped value would otherwise slip into the loop's own
		//	`want < required_end_bytes` test undetected.
		u64 doubled64 = u64(want) * 2u;
		if (doubled64 > 0xFFFFFFFFu)
		{
			want = required_end_bytes;
			break;
		}
		want = u32(doubled64);
	}
	if (want > ceiling)
		want = (required_end_bytes > ceiling) ? required_end_bytes : ceiling;

	//	Allocate() itself refuses (and logs) a want*m_frames that would
	//	overflow the u32 stats/FrameBase math - nothing further to check
	//	here before calling it.

	//	Command buffers already recorded name the old buffer, so it cannot be
	//	freed here. The static-buffer registry retires it against the frame
	//	timeline and frees it once the last frame using it has completed -
	//	the same handoff VK_ConstantRing::Grow uses.
	VkBuffer old_buffer = Handle();
	VmaAllocation old_alloc = m_alloc;
	void* old_mapped = m_mapped;
	u8* old_shadow = m_shadow;
	const u32 old_slice = m_slice_size;
	const u32 old_total = m_buffer.size;

	if (!Allocate(want))
	{
		//	Allocate() clears the handle/alloc/slice fields on its own
		//	failure path - put the old, still-good state straight back so
		//	the caller keeps a working (if undersized) buffer instead of a
		//	dead one. m_shadow is only assigned on Allocate()'s success path,
		//	so it still names old_shadow here.
		m_buffer.handle = old_buffer;
		m_buffer.size = old_total;
		m_alloc = old_alloc;
		m_mapped = old_mapped;
		m_slice_size = old_slice;
		VkLog(ELogCategory::Memory, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK_DynBuffer[%s]: grow to %u KB failed - keeping %u KB", m_name.c_str(), want / 1024,
		    old_slice / 1024);
		return FALSE;
	}

	//	Copy forward only what THIS frame has written so far, out of the CPU
	//	shadow - never out of the old mapping, which is write-combined
	//	(HOST_ACCESS_SEQUENTIAL_WRITE) memory where every uncached read
	//	stalls the CPU. The OTHER frames-in-flight slices in the OLD buffer
	//	belong to command buffers already recorded against it, which is why
	//	it is retired below rather than freed outright - they keep reading
	//	it, untouched, until the GPU is done with them. Flush() is the
	//	shadow -> mapped write (plus the non-coherent flush when needed).
	if (used_prefix_bytes)
	{
		R_ASSERT(old_shadow && used_prefix_bytes <= old_slice);
		memcpy(m_shadow, old_shadow, used_prefix_bytes);
		Flush(0, used_prefix_bytes);
	}
	xr_free(old_shadow);

	HWVK.RegisterStaticBuffer(old_buffer, old_alloc);
	HWVK.DestroyStaticBuffer(old_buffer);
	++grows;
	VkLog(ELogCategory::Memory, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
	    "VK_DynBuffer[%s]: grew %u KB -> %u KB per frame (immediate, %u byte prefix preserved)",
	    m_name.c_str(), old_slice / 1024, m_slice_size / 1024, used_prefix_bytes);
	return TRUE;
}

u32 VK_DynBuffer::FrameBase() const
{
	// frames == 1 collapses to 0, which is what a write-once buffer wants.
	// m_slice_size * m_frames never overflows u32 - Allocate() refuses any
	// slice_size that would make it - so m_slice_size * (an index <
	// m_frames) cannot either; no runtime check needed on this hot path.
	return m_slice_size * (FrameLoopVK.frame_index % m_frames);
}

void* VK_DynBuffer::MappedAt(u32 offset) const
{
	if (!m_mapped || offset >= m_slice_size)
		return nullptr;
	if (m_shadow)
		return m_shadow + offset;
	return (u8*)m_mapped + FrameBase() + offset;
}

void VK_DynBuffer::Flush(u32 offset, u32 size) const
{
	// Shadowed buffers: the caller wrote into the CPU shadow, so this is the
	// one sequential write into the mapped slice.
	if (m_shadow && size)
		memcpy((u8*)m_mapped + FrameBase() + offset, m_shadow + offset, size);

	// Coherent memory: writes are visible to the GPU at submit with no
	// explicit flush - the common case on every desktop GPU this runs on.
	// m_coherent is probed once in Allocate(); when it comes back FALSE this
	// is the flush the comment used to only promise.
	if (m_coherent || !m_alloc)
		return;
	vmaFlushAllocation(HWVK.vma_allocator, m_alloc, FrameBase() + offset, size);
}
