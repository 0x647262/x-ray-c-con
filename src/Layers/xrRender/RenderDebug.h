#pragma once
//	Diagnostics surface for the DirectX renderer backends: cached command-line
//	gates, a throttle, a (id, scope) validation census and the D3D11 info-queue
//	bridge.
//
//	Everything here is DirectX-header free unless USE_DX11 selects the D3D11
//	declarations at the bottom. Every gate is a cached-flag test: the process
//	command line is parsed once, on first use, and no call below reads a clock,
//	a timer or a parameter string afterwards.
//
//	The gates are deliberately orthogonal, mirroring the command-line contract:
//	  Enabled()            -dxdebug           timing-representative telemetry
//	  ValidationEnabled()  -dxvalidate        API validation layers (slow by design)
//	  MarkersEnabled()     -gpu_markers, -renderdoc, or any of: dxdebug, dxvalidate,
//	                       a debugger, renderdoc.dll. Says "naming GPU objects is
//	                       worthwhile"; the per-event capture-tool gating of the
//	                       coloured PIX markers lives in dx10EventWrapper.cpp.

#include <atomic>

//	Trees that predate the renderer sink (no XRAY_HAS_RENDERER_SINK in log.h)
//	have no log enums; Log() below needs the types, and falls back to the main log.
#ifndef XRAY_HAS_RENDERER_SINK
enum class ELogSeverity : u8 { Trace, Info, Warning, Error, Fatal };
enum class ELogCategory : u8 { General, Control, Debug, Stats, Validation, Device, Memory, Resource, Pipeline, Descriptor, Synchronization, Presentation, Gap };
enum class ERendererLogVisibility : u8 { DedicatedOnly, MainAndDedicated, PreferDedicated };
#endif

//	Defined in RenderDebug.cpp (compiled into R3, R4 and R5), registered as a
//	console cvar by the R4 and R5 console tables only, so it stays 0 in R3.
//	0 = off. Only meaningful together with -dxdebug.
extern int r__debug_verbose;

namespace RenderDebug
{
	enum : u32
	{
		kInit        = 0x80000000u,	//	parameters sampled
		kEnabled     = 1u << 0,
		kValidation  = 1u << 1,
		kMarkers     = 1u << 2
	};

	extern std::atomic<u32> g_flags;
	void Init();	//	idempotent, benign if two threads race the first call

	inline u32 Flags()
	{
		u32 f = g_flags.load(std::memory_order_relaxed);
		if (!(f & kInit))
		{
			Init();
			f = g_flags.load(std::memory_order_relaxed);
		}
		return f;
	}

	inline bool Enabled()           { return (Flags() & kEnabled) != 0; }
	inline bool ValidationEnabled() { return (Flags() & kValidation) != 0; }
	inline bool MarkersEnabled()    { return (Flags() & kMarkers) != 0; }
	//	r__debug_verbose: extra-heavy probes, only on top of -dxdebug.
	inline bool VerboseEnabled()    { return Enabled() && r__debug_verbose != 0; }

	//	Wrap-safe throttle on the engine clock (Device.dwTimeGlobal, milliseconds).
	//	True at most once per period_ms for a given last_ms; a zero last_ms means
	//	"never fired", so the first call always passes.
	bool Throttled(u32& last_ms, u32 period_ms);

	//	Routes to the dedicated renderer log where this tree has one
	//	(XRAY_HAS_RENDERER_SINK), to the main log otherwise. printf-style.
	void Log(ELogCategory category, ELogSeverity severity,
		ERendererLogVisibility visibility, LPCSTR format, ...);

	//	Validation messages grouped by (id, scope). Each key logs its first
	//	kCopyCap occurrences, then only counts; the first message of every severity
	//	bucket is latched for the final report. Thread-safe: backends call Note from
	//	whichever thread their driver / layer callback runs on.
	class ValidationCensus
	{
	public:
		//	Same order as D3D11_MESSAGE_SEVERITY, so the D3D11 bridge casts directly.
		enum Bucket : u32 { Corruption, Error, Warning, Info, Message, kBuckets };
		static constexpr u32 kSlots   = 64;
		static constexpr u32 kCopyCap = 6;

		//	scope == nullptr is recorded as "-". Returns true when the occurrence
		//	was logged (one of the first kCopyCap copies of its key).
		//	emit == false counts, dedups and latches exactly the same but prints
		//	nothing; the return value is then "would have been logged", for callers
		//	that keep their own per-message line and only feed the shared totals.
		bool Note(Bucket bucket, u32 id, LPCSTR scope, LPCSTR text, bool emit = true);

		//	final == false: one summary line, only if something changed since the
		//	last report. final == true: totals, latched firsts and the noisiest keys;
		//	best-effort lock so it is safe from a crash handler.
		void Report(bool final);

		u32 Total(Bucket bucket) const { return m_total[bucket]; }
		u32 Unique() const { return m_used; }

	private:
		struct Slot
		{
			u32 id;
			u32 count;
			u32 bucket;
			char scope[40];
		};
		struct First
		{
			u32 id;
			char scope[40];
			char text[200];
		};

		Slot  m_slots[kSlots] = {};
		First m_first[kBuckets] = {};
		u32   m_total[kBuckets] = {};
		u32   m_used = 0;
		u32   m_overflow = 0;		//	occurrences whose key found no free slot
		u32   m_reported_total = 0;	//	sum of m_total at the last Report()
		std::atomic<bool> m_lock{ false };

		static constexpr u32 kNoisiest = 3;
		//	What one Report() prints, copied under the lock so no I/O runs inside it.
		struct Snapshot
		{
			bool due = false;		//	false: nothing new since the last report
			bool final = false;
			u32 total[kBuckets] = {};
			u32 used = 0;
			u32 overflow = 0;
			u32 suppressed = 0;
			First first[kBuckets] = {};		//	final only
			Slot noisiest[kNoisiest] = {};	//	final only, worst first
			u32 noisiest_count = 0;
		};

		void Lock();
		bool TryLockBounded();
		void Unlock() { m_lock.store(false, std::memory_order_release); }
		Snapshot TakeSnapshotLocked(bool final);
		static void Emit(const Snapshot& snapshot);
	};

	ValidationCensus& Census();

	//	Crash-handler body: prints the final census. Takes no engine locks.
	void OnCrash();
}

#if defined(USE_DX11)
namespace RenderDebug
{
	//	ID3D11InfoQueue -> Census() bridge (dx10RenderDebug.cpp). Attaches only when
	//	ValidationEnabled() and the device was created with the debug layer.
	void AttachInfoQueue(ID3D11Device* device, bool debug_layer_active);
	void ReattachInfoQueue(ID3D11Device* device);	//	same device, after a swapchain reset
	void DrainInfoQueue();							//	cheap when nothing is attached
	void ReleaseInfoQueue();						//	drains first
}
#endif
