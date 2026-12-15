#pragma once
#include "DateTime.hpp"
#include <atomic>
#define VPUSH(a)	((a).x), ((a).y), ((a).z)

void 	XRCORE_API		Msg	(const char* format, ...);

// Old shit
void 	XRCORE_API		Log			(const char* msg);
void 	XRCORE_API		Log			(const char* msg, const Fvector& dop);
void 	XRCORE_API		Log			(const char* msg, const Fmatrix& dop);
void 	XRCORE_API		Log			(const char* msg, const char* dop);
void 	XRCORE_API		Log			(const char* msg, u32 dop);
void 	XRCORE_API		Log			(const char* msg, int dop);
void 	XRCORE_API		Log			(const char* msg, float dop);
void 	XRCORE_API		LogWinErr(const char* msg, long err_code);

xr_string FormatString(LPCSTR fmt, ...);

// Main and renderer targets share one queued record model.
// ELogTarget is a bitmask; combine with operator| below.
enum class ELogTarget : u8
{
	Main    = 1u << 0,
	Renderer = 1u << 1,
};

enum class ELogSeverity : u8
{
	Trace,
	Info,
	Warning,
	Error,
	Fatal,
};

enum class ELogCategory : u8
{
	General,
	Control,
	Debug,
	Stats,
	Validation,
	Device,
	Memory,
	Resource,
	Pipeline,
	Descriptor,
	Synchronization,
	Presentation,
	Gap,
};

// Routing policy shared by Vulkan and DirectX renderer adapters.
enum class ERendererLogVisibility : u8
{
    DedicatedOnly,
    MainAndDedicated,
    PreferDedicated,
};

// Defined once the dedicated renderer sink (xrLogger::RendererSinkEnable /
// EnqueueRenderer / RendererLog) exists. Code shared with trees that predate
// the sink guards its use with #ifdef XRAY_HAS_RENDERER_SINK and falls back to
// plain Msg.
#define XRAY_HAS_RENDERER_SINK 1

// Single renderer logging entry point for every backend. Formats into a
// 4095-byte body (longer text is truncated) and routes through xrLogger's
// dedicated renderer sink according to `visibility`. A DedicatedOnly record is
// dropped before formatting while no sink is open.
void XRCORE_API RendererLogV(ELogCategory category, ELogSeverity severity,
    ERendererLogVisibility visibility, LPCSTR format, va_list args);
void XRCORE_API RendererLog(ELogCategory category, ELogSeverity severity,
    ERendererLogVisibility visibility, LPCSTR format, ...);

// Forwarding shim for RendererLog, kept while call sites migrate.
void XRCORE_API DxLog(ELogCategory category, ELogSeverity severity,
    ERendererLogVisibility visibility, LPCSTR format, ...);

constexpr ELogTarget operator|(ELogTarget lhs, ELogTarget rhs)
{
	return static_cast<ELogTarget>(static_cast<u8>(lhs) | static_cast<u8>(rhs));
}

constexpr ELogTarget operator&(ELogTarget lhs, ELogTarget rhs)
{
	return static_cast<ELogTarget>(static_cast<u8>(lhs) & static_cast<u8>(rhs));
}

constexpr ELogTarget& operator|=(ELogTarget& lhs, ELogTarget rhs)
{
	lhs = lhs | rhs;
	return lhs;
}

constexpr bool HasTarget(ELogTarget targets, ELogTarget flag)
{
	return (static_cast<u8>(targets) & static_cast<u8>(flag)) != 0;
}

class XRCORE_API xrLogger
{
public:
	using LogCallback = void(*)	(const char* string);

	void Msg(LPCSTR Msg, va_list argList);
	void SimpleMessage(LPCSTR Message, u32 MessageSize = 0);

	static void OpenLogFile();
	static const string_path& GetLogPath();
	static void EnableFastDebugLog();
	static void InitLog();
	// Asynchronous: requests a flush and returns immediately.
	static void FlushLog();
	// Synchronous: on return every record enqueued before the call has been
	// printed and the log files flushed (true), or the bounded wait expired
	// (false; files are still flushed best-effort). Never waits on the logger
	// thread from the logger thread itself and never holds a logger lock while
	// waiting, so it is safe on fatal/device-lost paths.
	static bool FlushLogSync(u32 timeoutMs = 2000);
	static void CloseLog();
	static void SetImmediateMode(bool enable);

	static void AddLogCallback(LogCallback logCb);
	static void RemoveLogCallback(LogCallback logCb);

	// One dedicated sink for the renderer active in this process.
	static bool RendererSinkEnable(LPCSTR producer, LPCSTR rendererName);
	static bool RendererSinkEnabled();
	static const string_path& RendererSinkPath();
	static void EnqueueRenderer(ELogCategory category, ELogSeverity severity,
	    ERendererLogVisibility visibility, LPCSTR text);
	static void EnqueueTargeted(ELogTarget targets, ELogSeverity severity, ELogCategory category, LPCSTR text);

	void PauseLogging();
	void UnpauseLogging();

	xrLogger();
	~xrLogger();

	void LogThreadEntry();

private:
	void InternalCloseLog();
	volatile bool bIsAlive;
	ThreadID hLogThread;

	void InternalOpenLogFile();

	void InternalPrintRecord();
	void InternalPrintAllRecords();

	void InternalFlushLog();
	bool InternalFlushLogSync(u32 timeoutMs);

	string_path logFileName;
	volatile IWriter* logFile;

	struct LogRecord
	{
		LogRecord() {}
		LogRecord(LPCSTR Msg, u32 sizeMsg);
		xr_string Message;
		Time time;

		// Renderer metadata is assigned only when a record targets the
		// dedicated renderer sink; main-only records avoid this work.
		u64 Sequence = 0;
		u64 UtcFileTime = 0;
		u64 QpcTicks = 0;
		u32 ThreadId = 0;
		ELogTarget Targets = ELogTarget::Main;
		ELogSeverity Severity = ELogSeverity::Info;
		ELogCategory Category = ELogCategory::General;
	};

	xrCriticalSection logDataGuard;
	xrCriticalSection logCallbackGuard;
	xrCriticalSection logFlushGuard;
	bool bFastDebugLog;

	std::atomic_bool bFlushRequested;
	bool bImmediateMode;

	// FlushLogSync handshake: the logger thread publishes the request count it
	// observed before draining; a waiter's ticket is satisfied once that
	// published value reaches it (signed-difference compare, wrap safe).
	std::atomic_bool bLogThreadRunning;
	std::atomic<u32> logThreadId;
	std::atomic<u32> flushSyncRequested;
	std::atomic<u32> flushSyncCompleted;

	//LogCallback onLogMsg;
	xr_list<LogCallback> logCallbackList;
	xr_fixedqueue<xr_string, 512> tempLogData;

	// --- Active renderer sink ------------------------------------------
	void InternalCaptureLaunchIdentity();
	bool InternalOpenRendererLogFile();
	bool InternalResolveUniqueLogPath(LPCSTR producer, string_path& outResolved);
	void InternalWriteRendererHeader(IWriter* writer, LPCSTR resolvedPath);
	void InternalWriteRendererRecord(const LogRecord& record);
	void InternalAssignRendererMetadata_NoLock(LogRecord& record);
	void InternalEnqueueForcedRendererRecord_NoLock(LPCSTR text, ELogCategory category,
	    ELogSeverity severity, ELogTarget targets);
	void InternalCloseRendererSink();

	// Serializes RendererSinkEnable (open + producer/name publication).
	// Outermost renderer lock: taken first, may be held while logDataGuard or
	// rendererSinkGuard are taken, never the other way round. Do not call
	// RendererSinkEnable from a log callback.
	xrCriticalSection rendererInitGuard;

	// Strictly innermost lock: never enqueue, take another logger lock, or
	// open/close files while holding it. (Residual: the writer's own
	// R_ASSERT on a full disk would Msg under it; the process is dying then.)
	xrCriticalSection rendererSinkGuard;
	std::atomic_bool bRendererAdmission;
	volatile IWriter* rendererLogFile;
	string_path rendererLogFileName;
	u64 rendererSequenceCounter;
	u64 launchUtcFileTime;
	s64 launchQpcTicks;
	s64 qpcFrequency;
	string64 launchTimestampCompact;
	string128 executableHash;
	string32 executableHashShort;
	string32 rendererProducer;
	string128 rendererName;

public:
	static xr_queue <LogRecord>* logData;
};
