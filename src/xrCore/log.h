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
public:
	static xr_queue <LogRecord>* logData;
};
