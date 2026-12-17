// vkStats.h : telemetry state shared between the draw path (vkDraw.cpp) and the reporters (vkStats.cpp).

#pragma once

enum { R5_SkinTable = 512, R5_SkinProbes = 8 };

struct R5SkinSlot
{
	const void* parent;
	u32 cls;
	u32 draws;
	u32 last_time;
	u32 distinct;
};

struct R5SkinWin
{
	u32 draws[2], reached[2], ring_draws[2], submit_skipped;
	u64 ring_bytes[2], blk_bytes[2], written_bytes[2], declared_bytes[2], bones_uploaded[2], bones_used[2];
	u32 remapped, direct;
	u32 tbl_draws, table_overflow, ucalc_values, time_changed_parents;
	u32 skels[2], sub_sum[2], sub_max[2];
	u32 run_count[2], run_draws[2], run_max[2];
	u32 skin_frames;
};

struct R5SkinProbe
{
	R5SkinSlot slots[R5_SkinTable];
	u32 cur_frame;
	u32 win_frame0;
	// The draw in flight.
	bool active;
	u32 cls;
	u32 blk_max;
	// The run in progress.
	const void* run_parent;
	u32 run_cls;
	u32 run_len;
	R5SkinWin w;
};

extern R5SkinProbe s_skin;

//	The two constant-block Alloc sites in PrepareDrawVK call this with the block
//	size they just copied; the largest one of a skinned draw is its VS $Globals.
inline void r5_skin_note_block(u32 bytes)
{
	if (s_skin.active && bytes > s_skin.blk_max)
		s_skin.blk_max = bytes;
}

inline void r5_skin_note_submit(bool prepared, u64 ring_bytes)
{
	R5SkinProbe& P = s_skin;
	++P.w.reached[P.cls];
	P.w.ring_bytes[P.cls] += ring_bytes;
	if (ring_bytes)
		++P.w.ring_draws[P.cls];
	if (!prepared)
		++P.w.submit_skipped;
}

//	One diagnostic line per distinct constant name; cleared by r5_report_reset.
bool r5_slot_once(LPCSTR name);

//	Once-per-second window flushes called from vk_submit_draw's stats pulse.
void r5_skin_probe_flush();
void r5_spike_probe_flush();
void r5_skin_bone_hist_flush();
