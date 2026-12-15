#pragma once
//	Log2 duration histogram used by the R5 statistics (gpu idle, queue lock
//	wait, in-frame pipeline builds, frame distribution) and R5_ENGINE_DIAG.
//
//	Only the accumulator is local to R5. The engine-side per-frame profiler that
//	used to own this type (SEngineFrameDiag, EngineSplit*, secondary_wait_stats)
//	is not part of this stack, so R5 carries the two small types it needs itself.
//	A tree whose device.h declares the engine's copy defines
//	XRAY_HAS_ENGINE_LOG2US_STATS there and this header steps aside.

#include <atomic>

//	R5_ENGINE_DIAG: the "VK wait/main phases/engine split|clients|sections|callbacks/task"
//	rows read the engine frame profiler (Device.frame_diag, Device.secondary_wait_stats,
//	EngineSplit*SnapshotAndReset). The engine frame profiler is not part of this stack;
//	R5 -dxdebug engine rows are disabled until a CRenderDevice::FrameRecord adapter exists.
#ifndef R5_ENGINE_DIAG
#define R5_ENGINE_DIAG 0
#endif

#if !defined(XRAY_HAS_ENGINE_LOG2US_STATS)

// Plain (copyable) snapshot of SLog2UsStats.
struct SLog2UsSample
{
	enum { BUCKETS = 24 };
	u32 hist[BUCKETS];
	u64 total_us;
	u32 count;
	u32 max_us;
	u32 over_a; // samples above SLog2UsStats::over_a_us (0 when the accumulator has no threshold a)
	u32 over_b; // same for threshold b
};

// Lock-free log2 histogram of durations in microseconds. Written by any thread,
// drained by whatever reports it (SnapshotAndReset).
// hist: bucket 0 = under 1 us, bucket k = [2^(k-1), 2^k) us, the last bucket
// is open-ended (2^22 us = 4.2 s and up). over_a/over_b count samples strictly
// above two optional exact thresholds (0 = unused) because the bucket edges
// are powers of two and cannot answer "above 1 ms" or "above 2000 ms".
struct SLog2UsStats
{
	std::atomic<u32> hist[SLog2UsSample::BUCKETS];
	std::atomic<u64> total_us;
	std::atomic<u32> count;
	std::atomic<u32> max_us;
	std::atomic<u32> over_a;
	std::atomic<u32> over_b;
	const u32 over_a_us;
	const u32 over_b_us;

	explicit SLog2UsStats(u32 over_a_threshold_us = 0, u32 over_b_threshold_us = 0)
		: over_a_us(over_a_threshold_us), over_b_us(over_b_threshold_us)
	{
		for (u32 i = 0; i < SLog2UsSample::BUCKETS; ++i)
			hist[i].store(0, std::memory_order_relaxed);
		total_us.store(0, std::memory_order_relaxed);
		count.store(0, std::memory_order_relaxed);
		max_us.store(0, std::memory_order_relaxed);
		over_a.store(0, std::memory_order_relaxed);
		over_b.store(0, std::memory_order_relaxed);
	}

	void Record(u64 qpc_ticks)
	{
		const u64 freq = CPU::qpc_freq ? CPU::qpc_freq : 1;
		RecordUs(qpc_ticks * 1000000ull / freq);
	}

	void RecordUs(u64 us64)
	{
		const u32 us = us64 > 0xFFFFFFFFull ? 0xFFFFFFFFu : u32(us64);

		// bucket = bit length of us (0 -> 0, 1 -> 1, 2..3 -> 2, ...), capped at the open-ended last bucket
		u32 bucket = 0;
		for (u32 v = us; v && bucket < SLog2UsSample::BUCKETS - 1; v >>= 1)
			++bucket;

		hist[bucket].fetch_add(1, std::memory_order_relaxed);
		total_us.fetch_add(us, std::memory_order_relaxed);
		count.fetch_add(1, std::memory_order_relaxed);
		if (over_a_us && us > over_a_us)
			over_a.fetch_add(1, std::memory_order_relaxed);
		if (over_b_us && us > over_b_us)
			over_b.fetch_add(1, std::memory_order_relaxed);

		u32 cur = max_us.load(std::memory_order_relaxed);
		while (us > cur && !max_us.compare_exchange_weak(cur, us, std::memory_order_relaxed))
		{
		}
	}

	void SnapshotAndReset(SLog2UsSample& out)
	{
		for (u32 i = 0; i < SLog2UsSample::BUCKETS; ++i)
			out.hist[i] = hist[i].exchange(0, std::memory_order_relaxed);
		out.total_us = total_us.exchange(0, std::memory_order_relaxed);
		out.count = count.exchange(0, std::memory_order_relaxed);
		out.max_us = max_us.exchange(0, std::memory_order_relaxed);
		out.over_a = over_a.exchange(0, std::memory_order_relaxed);
		out.over_b = over_b.exchange(0, std::memory_order_relaxed);
	}
};

#endif // !XRAY_HAS_ENGINE_LOG2US_STATS
