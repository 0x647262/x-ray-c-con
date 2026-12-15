// vkIndirectRing.h : per-frame ring of VkDrawIndexedIndirectCommand records.
//
// Design: the 5B shadow multi-draw-indirect path writes one command per
// logical draw of an (SPass*, SGeometry*) group into this ring and issues the
// group with a single vkCmdDrawIndexedIndirect. The buffer is split into
// R5_FRAMES_IN_FLIGHT slices exactly like VK_ConstantRing; OnFrameBegin runs
// only after BeginFrame returned, i.e. after the timeline wait on this slot's
// previous submit, so rewriting the slice is safe.
//
// No barrier is recorded: every host write lands before the frame's single
// vkQueueSubmit2, and submission makes host writes visible to the whole
// submission (non-coherent memory additionally needs Flush()). The ring is an
// optimisation only: Alloc() returning nullptr means "issue the draws with
// the direct vkCmdDrawIndexed loop", never "drop the draws".
//
// The ring is created only when HWVK.has_multi_draw_indirect; otherwise
// `buffer` stays null and Alloc() always returns nullptr.

#pragma once

#include "vkHW.h"

class VK_IndirectRing
{
public:
	VkBuffer buffer = VK_NULL_HANDLE;
	VmaAllocation allocation = VK_NULL_HANDLE;
	u8* mapped = nullptr;

	VkDeviceSize slice_size = 0; // bytes per frame in flight
	VkDeviceSize cursor = 0;     // write offset inside the current slice
	VkDeviceSize slice_base = 0; // start of the current frame's slice
	BOOL coherent = FALSE;       // heap is HOST_COHERENT: no explicit flush needed

	//	Commands the PREVIOUS frame wrote into its slice, captured in
	//	OnFrameBegin before the cursor reset (the only moment the slice's real
	//	fill level is visible).
	u32 ring_peak_cmds = 0;

	static constexpr VkDeviceSize cmd_size = sizeof(VkDrawIndexedIndirectCommand);   // 20: multiple of 4
	static constexpr VkDeviceSize default_slice_size = 256 * 1024;

	// Creates the buffer when HWVK.has_multi_draw_indirect; no-op returning
	// TRUE when the feature is absent. Returns FALSE only when the
	// allocation failed (the ring then stays null, Alloc returns nullptr).
	BOOL Create();
	void Destroy();

	// call once per frame after VK_FrameLoop::BeginFrame
	void OnFrameBegin(u32 frame_index);

	// Reserves `count` consecutive commands, all-or-nothing. Returns the
	// write pointer and sets `offset` to the byte offset into `buffer` for
	// vkCmdDrawIndexedIndirect (a multiple of 20, hence of 4). nullptr when
	// the ring does not exist or the slice cannot hold `count` more commands.
	VkDrawIndexedIndirectCommand* Alloc(u32 count, VkDeviceSize& offset)
	{
		const VkDeviceSize bytes = cmd_size * count;
		if (!mapped || cursor + bytes > slice_size)
			return nullptr;
		offset = slice_base + cursor;
		cursor += bytes;
		return reinterpret_cast<VkDrawIndexedIndirectCommand*>(mapped + offset);
	}

	// Commands written so far this frame.
	u32 CmdsThisFrame() const { return u32(cursor / cmd_size); }

	// Commands the previous frame wrote (high-water of that frame's slice).
	u32 PeakCmds() const { return ring_peak_cmds; }

	// One flush for the slice range this frame wrote, called from
	// VK_FrameLoop::EndFrame right before vkEndCommandBuffer. No-op when
	// coherent (the desktop-GPU common case).
	void Flush() const;
};

extern VK_IndirectRing IndirectRingVK;
