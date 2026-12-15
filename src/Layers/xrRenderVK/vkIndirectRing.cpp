// vkIndirectRing.cpp : see vkIndirectRing.h.

#include "stdafx.h"
#include "vkIndirectRing.h"
#include "vkLog.h"

VK_IndirectRing IndirectRingVK;

BOOL VK_IndirectRing::Create()
{
	if (!HWVK.has_multi_draw_indirect)
		return TRUE;

	slice_size = default_slice_size;

	VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
	bci.size = slice_size * R5_FRAMES_IN_FLIGHT;
	bci.usage = VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;

	// Same memory policy as VK_ConstantRing::Create: AUTO + sequential host
	// write lands on coherent BAR memory on every desktop GPU; coherence is
	// read back rather than assumed.
	VmaAllocationCreateInfo aci{};
	aci.usage = VMA_MEMORY_USAGE_AUTO;
	aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;

	VmaAllocationInfo ai;
	if (vmaCreateBuffer(HWVK.vma_allocator, &bci, &aci, &buffer, &allocation, &ai) != VK_SUCCESS)
	{
		VkLog(ELogCategory::Memory, ELogSeverity::Error, EVkLogVisibility::MainAndDedicated,
		    "VK_IndirectRing: vmaCreateBuffer failed - multi-draw-indirect groups fall back to direct draws");
		buffer = VK_NULL_HANDLE;
		allocation = VK_NULL_HANDLE;
		mapped = nullptr;
		return FALSE;
	}
	mapped = (u8*)ai.pMappedData;

	VkMemoryPropertyFlags props = 0;
	vmaGetAllocationMemoryProperties(HWVK.vma_allocator, allocation, &props);
	coherent = (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) ? TRUE : FALSE;
	if (!coherent)
		VkLog(ELogCategory::Memory, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
		    "VK_IndirectRing: heap is not HOST_COHERENT - flushing explicitly before every submit");

	cursor = 0;
	slice_base = 0;
	ring_peak_cmds = 0;
	VkLog(ELogCategory::Descriptor, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK_IndirectRing: %llu KB per frame, coherent %d", slice_size / 1024, coherent);
	return TRUE;
}

void VK_IndirectRing::Destroy()
{
	if (buffer)
	{
		vmaDestroyBuffer(HWVK.vma_allocator, buffer, allocation);
		buffer = VK_NULL_HANDLE;
		allocation = VK_NULL_HANDLE;
	}
	mapped = nullptr;
	cursor = 0;
	slice_base = 0;
}

void VK_IndirectRing::OnFrameBegin(u32 frame_index)
{
	//	Capture the fill level BEFORE the reset: nothing else sees it.
	ring_peak_cmds = u32(cursor / cmd_size);
	cursor = 0;
	slice_base = slice_size * (frame_index % R5_FRAMES_IN_FLIGHT);
}

void VK_IndirectRing::Flush() const
{
	if (!(coherent || !allocation || 0 == cursor))
		vmaFlushAllocation(HWVK.vma_allocator, allocation, slice_base, cursor);
}
