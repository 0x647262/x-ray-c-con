#include "stdafx.h"

#include "resource.h"
#include "log.h"
#include "TimeUtils.h"

#include "profiler.h"
#include "string_concatenations.h"

#include <algorithm>
#include <mutex>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")

static xrLogger* theLogger = nullptr;
XRCORE_API xr_queue <xrLogger::LogRecord>* xrLogger::logData;

// Engine build metadata, defined in xrEngine/x_ray.cpp; same extern pattern
// already used by xrCore.cpp for the startup banner.
extern XRCORE_API u32 build_id;
extern XRCORE_API LPCSTR build_date;

xr_string FormatString(LPCSTR fmt, ...)
{
	va_list mark;
	string2048 buf;
	va_start(mark, fmt);
	int sz = _vsnprintf(buf, sizeof(buf) - 1, fmt, mark);
	buf[sizeof(buf) - 1] = 0;
	va_end(mark);
	if (sz) return xr_string(buf);
	return xr_string("");
}

// Timestamp flag and helpers
BOOL logTimestamps = FALSE;
enum Console_mark;
extern bool is_console_mark(Console_mark type);

void Log(const char* s)
{
    theLogger->SimpleMessage(s);
}

void Msg(const char *format, ...)
{
	if (!format)
		return;

	va_list		mark;
	va_start	(mark, format );
	theLogger->Msg(format, mark);
    va_end		(mark);
}

void RendererLogV(ELogCategory category, ELogSeverity severity,
	ERendererLogVisibility visibility, LPCSTR format, va_list args)
{
	if (format == nullptr)
		return;
	if (visibility == ERendererLogVisibility::DedicatedOnly &&
		!xrLogger::RendererSinkEnabled())
		return;

	string4096 body;
	_vsnprintf(body, sizeof(body) - 1, format, args);
	body[sizeof(body) - 1] = 0;
	xrLogger::EnqueueRenderer(category, severity, visibility, body);
}

void RendererLog(ELogCategory category, ELogSeverity severity,
	ERendererLogVisibility visibility, LPCSTR format, ...)
{
	va_list args;
	va_start(args, format);
	RendererLogV(category, severity, visibility, format, args);
	va_end(args);
}

void Log(const char* msg, const char* dop)
{
	if (!msg)
		return;

	if (!dop)
	{
		Log(msg);
		return;
	}

	u32 buffer_size = (xr_strlen(msg) + 1 + xr_strlen(dop) + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);
	strconcat(buffer_size, buf, msg, " ", dop);
	Log(buf);
}

void Log(const char* msg, u32 dop)
{
	if (!msg)
		return;

	u32 buffer_size = (xr_strlen(msg) + 1 + 10 + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s %d", msg, dop);
	Log(buf);
}

void Log(const char* msg, int dop)
{
	if (!msg)
		return;

	u32 buffer_size = (xr_strlen(msg) + 1 + 11 + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s %i", msg, dop);
	Log(buf);
}

void Log(const char* msg, float dop)
{
	if (!msg)
		return;

	// actually, float string representation should be no more, than 40 characters,
	// but we will count with slight overhead
	u32 buffer_size = (xr_strlen(msg) + 1 + 64 + 1) * sizeof(char);
	PSTR buf = (PSTR)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s %f", msg, dop);
	Log(buf);
}

void Log (const char *msg, const Fvector &dop)
{
	if (!msg)
		return;

	u32 buffer_size = (xr_strlen(msg) + 2 + 3 * (64 + 1) + 1) * sizeof(char);
	char* buf = (char*)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s (%f,%f,%f)", msg, VPUSH(dop));
	Log(buf);
}

void Log(const char* msg, const Fmatrix& dop)
{
	if (!msg)
		return;

	u32	buffer_size = (xr_strlen(msg) + 2 + 4 * (4 * (64 + 1) + 1) + 1) * sizeof(char);
	char* buf = (char*)_alloca(buffer_size);

	xr_sprintf(buf, buffer_size, "%s:\n%f,%f,%f,%f\n%f,%f,%f,%f\n%f,%f,%f,%f\n%f,%f,%f,%f\n",
		msg,
		dop.i.x, dop.i.y, dop.i.z, dop._14_,
		dop.j.x, dop.j.y, dop.j.z, dop._24_,
		dop.k.x, dop.k.y, dop.k.z, dop._34_,
		dop.c.x, dop.c.y, dop.c.z, dop._44_
	);
	Log(buf);
}

void LogWinErr(const char* msg, long err_code)
{
	if (!msg)
		return;

	Msg("%s: %s", msg, Debug.error2string(err_code));
}

void xrLogger::Msg(LPCSTR Msg, va_list argList)
{
	if (!Msg)
		return;

	string4096	formattedMessage;
	int MsgSize = _vsnprintf(formattedMessage, sizeof(formattedMessage) - 1, Msg, argList);

	// A negative result means the text did not fit: keep the truncated
	// (sizeof - 1 byte) message instead of silently dropping it.
	if (MsgSize < 0)
		MsgSize = (int)sizeof(formattedMessage) - 1;

	formattedMessage[MsgSize] = 0;

	if (IsDebuggerPresent())
	{
		OutputDebugStringA(formattedMessage);
		OutputDebugStringA("\n");
	}

	SimpleMessage(formattedMessage, MsgSize);
}

void xrLogger::PauseLogging()
{
	ResetEvent(hLogThread);
}

void xrLogger::UnpauseLogging()
{
    if (bImmediateMode)
        InternalPrintAllRecords();
    else
	    SetEvent(hLogThread);
}

void xrLogger::SimpleMessage(LPCSTR Message, u32 MessageSize /*= 0*/)
{
	if (!Message)
		return;

	switch (MessageSize)
	{
	case (u32(-1)): return;
	case 0:			MessageSize = xr_strlen(Message); break;
	default:		break;
	}

	xr_string msgToLog = Message;
	if (logTimestamps)
	{
		xr_string t = msgToLog;
		xr_string c = "";
		if (!t.empty() && is_console_mark((Console_mark)t[0]))
		{
            c += t[0];
			c += " ";
			t.erase(0, 1);
		}
		msgToLog = c + "[" + timeInHMSMMM() + "] " + t;
	}

	xrCriticalSectionGuard guard(&logDataGuard);
	if (bIsAlive)
	{
		logData->emplace(LogRecord(msgToLog.c_str(), (u32)msgToLog.size()));
		UnpauseLogging();
	}
	
}

void xrLogger::OpenLogFile()
{
	static bool isLogOpened = false;
	if (!isLogOpened) {
		theLogger->InternalOpenLogFile();
		isLogOpened = true;
	}
}

const string_path& xrLogger::GetLogPath()
{
	return theLogger->logFileName;
}

void xrLogger::EnableFastDebugLog()
{
	theLogger->bFastDebugLog = true;
}

void LogThreadEntryStartup(void* nullParam)
{
	PROF_THREAD("Logger Thread");
	theLogger->UnpauseLogging();
	theLogger->LogThreadEntry();
}

void xrLogger::InitLog()
{
	if (theLogger == nullptr)
	{
		theLogger = new xrLogger;
		xrLogger::logData = new xr_queue <xrLogger::LogRecord>;
		theLogger->InternalCaptureLaunchTime();
		thread_spawn(LogThreadEntryStartup, "X-Ray Log Thread", 0, nullptr);
	}	
}

void xrLogger::InternalFlushLog()
{
	{
		xrCriticalSectionGuard g(logFlushGuard);
		PROF_EVENT("Log Flush", PROF_CAT(IO))
		if (logFile != nullptr)
		{
			IWriter* mutableWritter = (IWriter*)logFile;
			mutableWritter->flush();
		}
	}

	// Flush the renderer writer after releasing logFlushGuard; the sink
	// guard remains the logger's innermost lock.
	{
		xrCriticalSectionGuard sinkGuard(&rendererSinkGuard);
		if (rendererLogFile != nullptr)
		{
			IWriter* rendererWriter = (IWriter*)rendererLogFile;
			rendererWriter->flush();
		}
	}
}

void xrLogger::FlushLog()
{
	theLogger->bFlushRequested = true;
	theLogger->UnpauseLogging();
}

bool xrLogger::FlushLogSync(u32 timeoutMs)
{
	if (theLogger == nullptr)
		return false;

	return theLogger->InternalFlushLogSync(timeoutMs);
}

bool xrLogger::InternalFlushLogSync(u32 timeoutMs)
{
	// On the logger thread (e.g. from a log callback or an assert raised while
	// printing) we can neither wait for ourselves nor re-enter record
	// printing: flush what is already written and report "not drained".
	if (bLogThreadRunning.load(std::memory_order_acquire) &&
		logThreadId.load(std::memory_order_acquire) == (u32)GetCurrentThreadId())
	{
		InternalFlushLog();
		return false;
	}

	const DWORD startTick = GetTickCount();

	// Logger thread running: ask it to drain + flush and wait for its ack.
	// No logger lock is held while waiting. Immediate mode prints on the
	// calling thread already, so it takes the inline path below.
	if (bLogThreadRunning.load(std::memory_order_acquire) && bIsAlive && !bImmediateMode)
	{
		const u32 ticket = flushSyncRequested.fetch_add(1, std::memory_order_acq_rel) + 1;
		for (;;)
		{
			bFlushRequested = true;
			SetEvent(hLogThread);
			if ((s32)(flushSyncCompleted.load(std::memory_order_acquire) - ticket) >= 0)
				return true;
			if (!bLogThreadRunning.load(std::memory_order_acquire) || !bIsAlive)
				break;
			if ((DWORD)(GetTickCount() - startTick) >= timeoutMs)
				break;
			Sleep(1);
		}
	}

	// Logger thread not running (before it started, after shutdown, or it
	// failed to answer in time): drain and flush on this thread. Probe the
	// queue lock first so a thread that died holding it cannot hang a fatal
	// path; the probe lock is released again before printing because print
	// callbacks take other logger locks.
	bool drained = true;
	while (!logDataGuard.TryEnter())
	{
		if ((DWORD)(GetTickCount() - startTick) >= timeoutMs)
		{
			drained = false;
			break;
		}
		Sleep(1);
	}
	if (drained)
	{
		logDataGuard.Leave();
		InternalPrintAllRecords();
	}
	InternalFlushLog();
	return drained;
}

void xrLogger::SetImmediateMode(bool enable)
{
	if (theLogger == nullptr)
		return;

	theLogger->bImmediateMode = enable;		
}

void xrLogger::CloseLog()
{
	theLogger->InternalCloseLog();
}

void xrLogger::AddLogCallback(LogCallback logCb)
{
	if (logCb == nullptr)
		return;

	xrCriticalSectionGuard guard(&theLogger->logCallbackGuard);
	theLogger->logCallbackList.push_back(logCb);
}

void xrLogger::RemoveLogCallback(LogCallback logCb)
{
	xrCriticalSectionGuard guard(&theLogger->logCallbackGuard);
	theLogger->logCallbackList.remove(logCb);
}

void xrLogger::InternalCloseLog()
{
	SimpleMessage("[xrLogger] InternalCloseLog called, terminating thread");
	bIsAlive = false;

	InternalPrintAllRecords();
	InternalFlushLog();

	// Drain and flush both writers before filesystem teardown. Idempotent:
	// CloseLog and ~xrLogger may both reach this path.
	InternalCloseRendererSink();

	// Detach under logFlushGuard so a concurrent FlushLogSync drain cannot be
	// mid-write into the writer; close it after the guard is released.
	IWriter* tempCopy = nullptr;
	{
		xrCriticalSectionGuard fileGuard(&logFlushGuard);
		tempCopy = (IWriter*)logFile;
		logFile = nullptr;
	}

	if (tempCopy != nullptr)
		FS.w_close(tempCopy);

	UnpauseLogging();
}

xrLogger::xrLogger()
	: logFile(nullptr), bFastDebugLog(false), 
	bIsAlive(true),
	bFlushRequested(false),
	bImmediateMode(false),
	bLogThreadRunning(false),
	logThreadId(0),
	flushSyncRequested(0),
	flushSyncCompleted(0),
	bRendererAdmission(false),
	rendererLogFile(nullptr),
	rendererSequenceCounter(0),
	launchUtcFileTime(0),
	launchQpcTicks(0),
	qpcFrequency(1)
{
	hLogThread = CreateEvent(nullptr, TRUE, FALSE, nullptr);
	rendererLogFileName[0] = 0;
	launchTimestampCompact[0] = 0;
	executableHash[0] = 0;
	executableHashShort[0] = 0;
	rendererProducer[0] = 0;
	rendererName[0] = 0;
}

xrLogger::~xrLogger()
{
	InternalCloseLog();
}

void xrLogger::InternalOpenLogFile()
{
	// Vanilla: xray_<user>.log, previous log kept as .bkp. The main engine log
	// carries no identity header; that lives in the dedicated renderer log.
	xr_strconcat(logFileName, Core.ApplicationName, "_", Core.UserName, ".log");

	//Alun: Backup existing log
	xr_string backup_logFName = EFS.ChangeFileExt(logFileName, ".bkp");
	FS.file_rename(logFileName, backup_logFName.c_str(), true);
	//-Alun

	// Falls back to the current directory when '$logs$' is not registered.
	if (FS.path_exist("$logs$"))
	{
		FS.update_path(logFileName, "$logs$", logFileName);
	}
	logFile = FS.w_open(logFileName);
	CHECK_OR_EXIT(logFile, "Can't create log file");
}

void xrLogger::InternalPrintRecord()
{
	LogRecord theRecord;

	{
		xrCriticalSectionGuard g(&logDataGuard);
		// Re-checked under the lock: FlushLogSync may drain from a second
		// thread while the logger thread pops the same queue.
		if (logData->empty())
			return;
		theRecord = std::move(logData->front());
		logData->pop();
	}

	const bool wantsMain = HasTarget(theRecord.Targets, ELogTarget::Main);
	const bool wantsRenderer = HasTarget(theRecord.Targets, ELogTarget::Renderer);

	if (wantsMain)
	{
		xr_vector<xr_string> LogLines = theRecord.Message.Split('\n');

		PROF_EVENT("Log: Apply Messages", PROF_CAT(IO))
		// Lines are used as-is: a fixed-size staging buffer made any
		// line >= 4096 bytes a Debug.fatal on this thread.

		// Output to MSVC debug output
		if (IsDebuggerPresent() && !bFastDebugLog)
		{
			for (const xr_string& line : LogLines)
			{
				OutputDebugStringA(line.c_str());
				OutputDebugStringA("\n");
			}
		}

		// demonized: add tempLogData in case the logFile initialization takes time.
		// logFlushGuard (recursive) serializes the writer and tempLogData between
		// the logger thread and a FlushLogSync drain on a crashing thread. It is
		// taken once per record so a multi-line record is written contiguously.
		{
			xrCriticalSectionGuard fileGuard(&logFlushGuard);
			if (logFile != nullptr)
			{
				IWriter* mutableWritter = (IWriter*)logFile;

				while (!tempLogData.empty())
				{
					auto pending = tempLogData.front();
					tempLogData.pop();
					mutableWritter->w(pending.c_str(), pending.size());
					mutableWritter->w("\r\n", 2);
				}

				// write to file
				for (const xr_string& line : LogLines)
				{
					mutableWritter->w(line.c_str(), (u32)line.size());
					mutableWritter->w("\r\n", 2);
				}
				if (bImmediateMode)
					InternalFlushLog();
			}
			else
			{
				for (const xr_string& line : LogLines)
					tempLogData.push(line);
			}
		}

		{
			xrCriticalSectionGuard guard(&logCallbackGuard);
			for (const xr_string& line : LogLines)
			{
				const char* finalLine = line.c_str();
				for (const LogCallback& FnCallback : logCallbackList)
				{
					FnCallback(finalLine);
				}
			}
		}
	}

	// Renderer-only records bypass the main file, debugger, and callbacks.
	if (wantsRenderer)
	{
		InternalWriteRendererRecord(theRecord);
		if (bImmediateMode)
			InternalFlushLog();
	}
}

void xrLogger::InternalPrintAllRecords()
{
	while (true)
	{
		{
			xrCriticalSectionGuard g(&logDataGuard);
			if (logData->empty())
				break;
		}
		InternalPrintRecord();
	}
}

void xrLogger::LogThreadEntry()
{
	logThreadId.store((u32)GetCurrentThreadId(), std::memory_order_release);
	bLogThreadRunning.store(true, std::memory_order_release);

	while (true)
	{
		if (!bIsAlive)
		{
			bLogThreadRunning.store(false, std::memory_order_release);
			// hLogThread is deliberately not closed: FlushLogSync may still be
			// between its liveness check and SetEvent on it.
			return;
		}
		
		WaitForSingleObject(hLogThread, INFINITE);
		{
			PROF_EVENT("Log Frame", PROF_CAT(IO));
			// Every FlushLogSync ticket issued up to here was issued before
			// the drain below starts, so its records are covered by it.
			const u32 syncTarget = flushSyncRequested.load(std::memory_order_acquire);

			// Re-arm the wake-up BEFORE draining: resetting it afterwards
			// lost any record enqueued (and signalled) during the drain.
			PauseLogging();
			InternalPrintAllRecords();

			if (bFlushRequested.exchange(false) ||
				syncTarget != flushSyncCompleted.load(std::memory_order_relaxed))
				InternalFlushLog();

			flushSyncCompleted.store(syncTarget, std::memory_order_release);
		}
	}
}

xrLogger::LogRecord::LogRecord(LPCSTR Msg, u32 sizeMsg)
	: Message(Msg, sizeMsg)
{}

// =====================================================================
// Shared engine/renderer log identity and dedicated renderer sink
// =====================================================================

namespace
{
	u64 CurrentUtcFileTimeU64()
	{
		FILETIME ft;
		GetSystemTimeAsFileTime(&ft);
		ULARGE_INTEGER uli;
		uli.LowPart = ft.dwLowDateTime;
		uli.HighPart = ft.dwHighDateTime;
		return uli.QuadPart;
	}

	SYSTEMTIME FileTimeU64ToSystemTimeUtc(u64 fileTimeValue)
	{
		FILETIME ft;
		ft.dwLowDateTime = static_cast<DWORD>(fileTimeValue & 0xFFFFFFFFu);
		ft.dwHighDateTime = static_cast<DWORD>(fileTimeValue >> 32);
		SYSTEMTIME st = {};
		FileTimeToSystemTime(&ft, &st);
		return st;
	}

	// "2026-08-18T18:42:03.417Z" - used for the header and every record.
	void FormatIso8601Utc(const SYSTEMTIME& st, char* outBuf, size_t bufSize)
	{
		xr_sprintf(outBuf, bufSize, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
			st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
	}

	// "20260818T184203.417Z" - filesystem-safe, used for the file name only.
	void FormatCompactUtc(const SYSTEMTIME& st, char* outBuf, size_t bufSize)
	{
		xr_sprintf(outBuf, bufSize, "%04u%02u%02uT%02u%02u%02u.%03uZ",
			st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
	}

    bool HashExecutable(char* fullHash, size_t fullSize, char* shortHash, size_t shortSize)
    {
        if (fullSize < 65 || shortSize < 17)
            return false;

        wchar_t executablePath[MAX_PATH] = {};
        const DWORD pathLength = GetModuleFileNameW(nullptr, executablePath, MAX_PATH);
        if (pathLength == 0 || pathLength >= MAX_PATH)
            return false;

        HANDLE file = CreateFileW(executablePath, GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (file == INVALID_HANDLE_VALUE)
            return false;

        BCRYPT_ALG_HANDLE algorithm = nullptr;
        BCRYPT_HASH_HANDLE hash = nullptr;
        xr_vector<UCHAR> hashObject;
        UCHAR digest[32] = {};
        bool success = false;

        do
        {
            if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0)
                break;

            DWORD objectSize = 0;
            DWORD resultSize = 0;
            if (BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH,
                    reinterpret_cast<PUCHAR>(&objectSize), sizeof(objectSize), &resultSize, 0) < 0)
                break;

            hashObject.resize(objectSize);
            if (BCryptCreateHash(algorithm, &hash, hashObject.data(), objectSize, nullptr, 0, 0) < 0)
                break;

            UCHAR buffer[64 * 1024];
            for (;;)
            {
                DWORD bytesRead = 0;
                if (!ReadFile(file, buffer, sizeof(buffer), &bytesRead, nullptr))
                    break;
                if (bytesRead == 0)
                {
                    success = BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0;
                    break;
                }
                if (BCryptHashData(hash, buffer, bytesRead, 0) < 0)
                    break;
            }
        } while (false);

        if (hash != nullptr)
            BCryptDestroyHash(hash);
        if (algorithm != nullptr)
            BCryptCloseAlgorithmProvider(algorithm, 0);
        CloseHandle(file);

        if (!success)
            return false;

        for (u32 i = 0; i < sizeof(digest); ++i)
            xr_sprintf(fullHash + i * 2, fullSize - i * 2, "%02x", digest[i]);
        fullHash[64] = 0;
        CopyMemory(shortHash, fullHash, 16);
        shortHash[16] = 0;
        return true;
    }

	bool LogPathFileExists(LPCSTR fullPath)
	{
		return GetFileAttributesA(fullPath) != INVALID_FILE_ATTRIBUTES;
	}

	// Renderer logs kept per producer, current one included.
	constexpr size_t kRendererLogRetention = 16;

	bool IsAsciiDigit(char c) { return c >= '0' && c <= '9'; }

	// True when `name` is exactly a dedicated renderer log of `producer`:
	//   <sha16|build<N>>-<producer>-<YYYYMMDDTHHMMSS.mmmZ>[-pid<N>[-<N>]].log
	// Anything else (xray_*.log, *.bkp, other producers) never matches.
	bool IsRendererLogNameOfProducer(const char* name, const char* producer)
	{
		const size_t len = strlen(name);
		if (len < 5 || _stricmp(name + len - 4, ".log") != 0)
			return false;
		const char* end = name + len - 4;

		// identity token: 16 hex digits, or "build" + digits (hash fallback)
		const char* p = name;
		const char* idEnd = strchr(p, '-');
		if (idEnd == nullptr || idEnd >= end || idEnd == p)
			return false;
		const size_t idLen = (size_t)(idEnd - p);
		if (idLen == 16)
		{
			for (const char* c = p; c < idEnd; ++c)
				if (!isxdigit((unsigned char)*c))
					return false;
		}
		else if (idLen > 5 && _strnicmp(p, "build", 5) == 0)
		{
			for (const char* c = p + 5; c < idEnd; ++c)
				if (!IsAsciiDigit(*c))
					return false;
		}
		else
			return false;

		p = idEnd + 1;
		const size_t producerLen = strlen(producer);
		if ((size_t)(end - p) < producerLen + 1 ||
			_strnicmp(p, producer, producerLen) != 0 || p[producerLen] != '-')
			return false;
		p += producerLen + 1;

		// "20260818T184203.417Z". The file system layer lower-cases every path it
		// opens, so the files on disk read "20260818t184203.417z": compare the
		// letters case-insensitively.
		static const char kStamp[] = "dddddddd" "T" "dddddd" "." "ddd" "Z";
		const size_t stampLen = sizeof(kStamp) - 1;
		if ((size_t)(end - p) < stampLen)
			return false;
		for (size_t i = 0; i < stampLen; ++i)
		{
			if (kStamp[i] == 'd' ? !IsAsciiDigit(p[i]) : tolower((unsigned char)p[i]) != tolower((unsigned char)kStamp[i]))
				return false;
		}
		p += stampLen;

		if (p == end)
			return true;

		// optional "-pid<N>" or "-pid<N>-<N>"
		if (end - p < 5 || _strnicmp(p, "-pid", 4) != 0 || !IsAsciiDigit(p[4]))
			return false;
		p += 4;
		while (p < end && IsAsciiDigit(*p))
			++p;
		if (p == end)
			return true;
		if (*p != '-' || p + 1 >= end)
			return false;
		for (++p; p < end; ++p)
			if (!IsAsciiDigit(*p))
				return false;
		return true;
	}

	// Deletes renderer logs of `producer` in the logs directory beyond the
	// newest kRendererLogRetention (by last-write time). The log just opened
	// is never deleted. Best effort: every failure is ignored.
	void PruneRendererLogs(LPCSTR producer, LPCSTR currentLogPath)
	{
		string_path logsDir = {};
		FS.update_path(logsDir, "$logs$", "");

		string_path pattern;
		xr_sprintf(pattern, "%s*.log", logsDir);

		struct Entry
		{
			xr_string name;
			u64 writeTime;
		};
		xr_vector<Entry> entries;

		WIN32_FIND_DATAA fd;
		HANDLE find = FindFirstFileA(pattern, &fd);
		if (find == INVALID_HANDLE_VALUE)
			return;
		do
		{
			if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
				continue;
			if (!IsRendererLogNameOfProducer(fd.cFileName, producer))
				continue;
			Entry e;
			e.name = fd.cFileName;
			e.writeTime = (u64(fd.ftLastWriteTime.dwHighDateTime) << 32) | fd.ftLastWriteTime.dwLowDateTime;
			entries.push_back(std::move(e));
		} while (FindNextFileA(find, &fd));
		FindClose(find);

		if (entries.size() <= kRendererLogRetention)
			return;

		// Newest first; the launch UTC embedded in the name (everything after the
		// identity token, which is a hash and says nothing about age) breaks ties.
		std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b)
		{
			if (a.writeTime != b.writeTime)
				return a.writeTime > b.writeTime;
			const size_t ai = a.name.find('-');
			const size_t bi = b.name.find('-');
			return _stricmp(a.name.c_str() + (ai == xr_string::npos ? 0 : ai), b.name.c_str() + (bi == xr_string::npos ? 0 : bi)) > 0;
		});

		for (size_t i = kRendererLogRetention; i < entries.size(); ++i)
		{
			string_path full;
			xr_sprintf(full, "%s%s", logsDir, entries[i].name.c_str());
			if (currentLogPath != nullptr && _stricmp(full, currentLogPath) == 0)
				continue;
			DeleteFileA(full);
		}
	}

	LPCSTR LogCategoryToken(ELogCategory category)
	{
		switch (category)
		{
		case ELogCategory::General:         return "GENERAL";
		case ELogCategory::Control:         return "CONTROL";
		case ELogCategory::Debug:           return "DEBUG";
		case ELogCategory::Stats:           return "STATS";
		case ELogCategory::Validation:      return "VALIDATION";
		case ELogCategory::Device:          return "DEVICE";
		case ELogCategory::Memory:          return "MEMORY";
		case ELogCategory::Resource:        return "RESOURCE";
		case ELogCategory::Pipeline:        return "PIPELINE";
		case ELogCategory::Descriptor:      return "DESCRIPTOR";
		case ELogCategory::Synchronization: return "SYNCHRONIZATION";
		case ELogCategory::Presentation:    return "PRESENTATION";
		case ELogCategory::Gap:             return "GAP";
		}
		return "GENERAL";
	}

	LPCSTR LogSeverityToken(ELogSeverity severity)
	{
		switch (severity)
		{
		case ELogSeverity::Trace:   return "TRACE";
		case ELogSeverity::Info:    return "INFO";
		case ELogSeverity::Warning: return "WARNING";
		case ELogSeverity::Error:   return "ERROR";
		case ELogSeverity::Fatal:   return "FATAL";
		}
		return "INFO";
	}

	// Splits on '\n', trims a paired '\r', and always yields at least one
	// (possibly empty) line so a record is never silently dropped.
	xr_vector<xr_string> SplitLogMessageLines(const xr_string& message)
	{
		xr_vector<xr_string> lines = message.Split('\n');
		for (xr_string& line : lines)
		{
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
		}
		if (lines.empty())
			lines.emplace_back(xr_string());
		return lines;
	}

	// Escapes NUL and other record-breaking control bytes; '\r'/'\n' are
	// already handled by SplitLogMessageLines and never reach here.
	void AppendEscapedLogText(xr_string& out, const xr_string& text)
	{
		char hex[8];
		for (char c : text)
		{
			unsigned char uc = static_cast<unsigned char>(c);
			if (uc == 0)
			{
				out += "\\0";
			}
			else if (uc < 0x20)
			{
				xr_sprintf(hex, "\\x%02X", uc);
				out += hex;
			}
			else
			{
				out += c;
			}
		}
	}
}

void xrLogger::InternalCaptureLaunchTime()
{
    if (launchUtcFileTime != 0)
        return;

    launchUtcFileTime = CurrentUtcFileTimeU64();

    LARGE_INTEGER qpc = {};
    QueryPerformanceCounter(&qpc);
    launchQpcTicks = static_cast<s64>(qpc.QuadPart);

    LARGE_INTEGER frequency = {};
    QueryPerformanceFrequency(&frequency);
    qpcFrequency = frequency.QuadPart > 0 ? static_cast<s64>(frequency.QuadPart) : 1;

    const SYSTEMTIME launchTime = FileTimeU64ToSystemTimeUtc(launchUtcFileTime);
    FormatCompactUtc(launchTime, launchTimestampCompact, sizeof(launchTimestampCompact));
}

void xrLogger::InternalCaptureExecutableIdentity()
{
    // Hashing reads the whole executable, so only the renderer log (file name
    // and header) pays for it, once; normal launches never reach this.
    static std::once_flag hashOnce;
    std::call_once(hashOnce, [this]()
    {
        if (!HashExecutable(executableHash, sizeof(executableHash),
                executableHashShort, sizeof(executableHashShort)))
        {
            xr_strcpy(executableHash, "unavailable");
            xr_sprintf(executableHashShort, "build%u", build_id);
        }
    });
}

bool xrLogger::InternalResolveUniqueLogPath(LPCSTR producer, string_path& outResolved)
{
    if (producer == nullptr || producer[0] == 0)
        return false;

    string_path candidate;
    string_path resolved;
    xr_sprintf(candidate, "%s-%s-%s.log",
        executableHashShort, producer, launchTimestampCompact);
    FS.update_path(resolved, "$logs$", candidate);
    if (!LogPathFileExists(resolved))
    {
        xr_strcpy(outResolved, resolved);
        return true;
    }

    const u32 processId = static_cast<u32>(GetCurrentProcessId());
    xr_sprintf(candidate, "%s-%s-%s-pid%u.log",
        executableHashShort, producer, launchTimestampCompact, processId);
    FS.update_path(resolved, "$logs$", candidate);
    if (!LogPathFileExists(resolved))
    {
        xr_strcpy(outResolved, resolved);
        return true;
    }

    for (u32 suffix = 2; suffix < 1000; ++suffix)
    {
        xr_sprintf(candidate, "%s-%s-%s-pid%u-%u.log",
            executableHashShort, producer, launchTimestampCompact, processId, suffix);
        FS.update_path(resolved, "$logs$", candidate);
        if (!LogPathFileExists(resolved))
        {
            xr_strcpy(outResolved, resolved);
            return true;
        }
    }

    return false;
}

void xrLogger::InternalWriteRendererHeader(IWriter* writer, LPCSTR resolvedPath)
{
	// Runs on a writer that is not yet published, so it needs no sink guard;
	// rendererProducer/rendererName are stable under rendererInitGuard.
    string128 launchUtc;
    const SYSTEMTIME launchTime = FileTimeU64ToSystemTimeUtc(launchUtcFileTime);
    FormatIso8601Utc(launchTime, launchUtc, sizeof(launchUtc));

    string1024 line;
    writer->w_string("# renderer-log v1");
    writer->w_string("# schema=utc|elapsed|sequence|thread|category|severity|text");
    xr_sprintf(line, "# launch_utc=%s", launchUtc);
    writer->w_string(line);
    xr_sprintf(line, "# pid=%u", static_cast<u32>(GetCurrentProcessId()));
    writer->w_string(line);
    xr_sprintf(line, "# executable_sha256=%s", executableHash);
    writer->w_string(line);
    xr_sprintf(line, "# build=%u, %s", build_id, build_date ? build_date : "");
    writer->w_string(line);
    xr_sprintf(line, "# producer=%s", rendererProducer);
    writer->w_string(line);
    xr_sprintf(line, "# renderer=%s", rendererName);
    writer->w_string(line);
    xr_sprintf(line, "# file=%s", resolvedPath);
    writer->w_string(line);
}

bool xrLogger::InternalOpenRendererLogFile()
{
    if (Core.ParamsData.test(ECoreParams::nolog))
    {
        SimpleMessage("[xrLogger] renderer log disabled by -nolog");
        return false;
    }
    if (!FS.path_exist("$logs$"))
    {
        SimpleMessage("[xrLogger] '$logs$' path is not registered");
        return false;
    }

    // First (and only) consumer of the executable hash: file name + header.
    InternalCaptureExecutableIdentity();

    string_path resolvedPath = {};
    if (!InternalResolveUniqueLogPath(rendererProducer, resolvedPath))
    {
        SimpleMessage("[xrLogger] failed to resolve a unique renderer log path");
        return false;
    }

    // Open and write the header BEFORE taking the sink guard: FS.w_open and
    // the writer assert/Msg on failure, which takes logDataGuard, and that
    // must never nest inside rendererSinkGuard (logDataGuard -> sink guard is
    // the order used by immediate-mode printing). The sink guard only
    // publishes the finished writer.
    bool opened = false;
    IWriter* newWriter = FS.w_open(resolvedPath);
    if (newWriter != nullptr && newWriter->valid())
    {
        InternalWriteRendererHeader(newWriter, resolvedPath);

        xrCriticalSectionGuard sinkGuard(&rendererSinkGuard);
        if (rendererLogFile == nullptr)
        {
            rendererLogFile = newWriter;
            xr_strcpy(rendererLogFileName, resolvedPath);
            newWriter = nullptr;
        }
        opened = true;
    }
    if (newWriter != nullptr)
        FS.w_close(newWriter);

    if (opened)
        PruneRendererLogs(rendererProducer, resolvedPath);

    if (!opened)
    {
        string1024 error;
        xr_sprintf(error, "[xrLogger] failed to open renderer log '%s'", resolvedPath);
        SimpleMessage(error);
    }
    return opened;
}

void xrLogger::InternalAssignRendererMetadata_NoLock(LogRecord& record)
{
	// Called with logDataGuard held, so sequence and monotonic timestamps
	// preserve queue/file order.
	record.Sequence = ++rendererSequenceCounter;
	record.UtcFileTime = CurrentUtcFileTimeU64();

	LARGE_INTEGER qpc = {};
	QueryPerformanceCounter(&qpc);
	record.QpcTicks = static_cast<u64>(qpc.QuadPart);
}

void xrLogger::InternalEnqueueForcedRendererRecord_NoLock(LPCSTR text, ELogCategory category, ELogSeverity severity, ELogTarget targets)
{
	LogRecord record(text, (u32)xr_strlen(text));
	record.ThreadId = static_cast<u32>(GetCurrentThreadId());
	record.Targets = targets;
	record.Severity = severity;
	record.Category = category;
	InternalAssignRendererMetadata_NoLock(record);
	logData->emplace(std::move(record));
}

void xrLogger::InternalWriteRendererRecord(const LogRecord& record)
{
	xrCriticalSectionGuard sinkGuard(&rendererSinkGuard);
	if (rendererLogFile == nullptr)
		return;

	IWriter* writer = (IWriter*)rendererLogFile;

	string64 utcText;
	SYSTEMTIME st = FileTimeU64ToSystemTimeUtc(record.UtcFileTime);
	FormatIso8601Utc(st, utcText, sizeof(utcText));

	const double launchSeconds =
		static_cast<double>(record.QpcTicks - static_cast<u64>(launchQpcTicks)) /
		static_cast<double>(qpcFrequency);

	xr_vector<xr_string> lines = SplitLogMessageLines(record.Message);
	const u32 partCount = (u32)lines.size();

	for (u32 i = 0; i < partCount; ++i)
	{
		xr_string escaped;
		AppendEscapedLogText(escaped, lines[i]);

		xr_string line;
		line.reserve(96 + escaped.size());

		char numeric[128];

		line += utcText;

		xr_sprintf(numeric, "|+%.6f|seq=%llu|tid=%u|", launchSeconds,
			(unsigned long long)record.Sequence, record.ThreadId);
		line += numeric;

		line += LogCategoryToken(record.Category);
		line += "|";
		line += LogSeverityToken(record.Severity);
		line += "|";

		if (partCount > 1)
		{
			xr_sprintf(numeric, "part=%u/%u|", i + 1, partCount);
			line += numeric;
		}

		line += escaped;

		writer->w_string(line.c_str());
	}
}

void xrLogger::InternalCloseRendererSink()
{
	// Idempotent: detach the writer under the sink guard, then close it.
	IWriter* tempCopy = nullptr;
	{
		xrCriticalSectionGuard sinkGuard(&rendererSinkGuard);
		tempCopy = (IWriter*)rendererLogFile;
		rendererLogFile = nullptr;
	}

	if (tempCopy != nullptr)
		FS.w_close(tempCopy);
}

bool xrLogger::RendererSinkEnable(LPCSTR producer, LPCSTR rendererDisplayName)
{
	if (theLogger == nullptr || producer == nullptr || producer[0] == 0 ||
		rendererDisplayName == nullptr || rendererDisplayName[0] == 0)
		return false;

	// Fast path: producer/name are published before admission (release/acquire).
	if (theLogger->bRendererAdmission.load(std::memory_order_acquire))
		return xr_strcmp(theLogger->rendererProducer, producer) == 0;

	// Serialize concurrent first callers. Lock order: rendererInitGuard ->
	// logDataGuard / rendererSinkGuard; nothing takes the init guard while
	// holding either of those.
	xrCriticalSectionGuard initGuard(&theLogger->rendererInitGuard);

	if (theLogger->bRendererAdmission.load(std::memory_order_acquire))
		return xr_strcmp(theLogger->rendererProducer, producer) == 0;

	// Opened by an earlier call that then lost the race with logger shutdown.
	if (theLogger->rendererLogFile != nullptr)
		return false;

	xr_strcpy(theLogger->rendererProducer, producer);
	xr_strcpy(theLogger->rendererName, rendererDisplayName);
	if (!theLogger->InternalOpenRendererLogFile())
	{
		theLogger->rendererProducer[0] = 0;
		theLogger->rendererName[0] = 0;
		return false;
	}

	bool admitted = false;
	{
		xrCriticalSectionGuard guard(&theLogger->logDataGuard);
		if (theLogger->bIsAlive)
		{
			theLogger->InternalEnqueueForcedRendererRecord_NoLock(
				"enabled", ELogCategory::Control, ELogSeverity::Info, ELogTarget::Renderer);
			theLogger->bRendererAdmission.store(true, std::memory_order_release);
			theLogger->UnpauseLogging();
			admitted = true;
		}
	}

	// Logger shut down while the sink was opening: InternalCloseLog may already
	// have run its renderer-sink close, so nothing else would release the writer.
	// Closed outside logDataGuard (lock order is logDataGuard -> sink guard).
	if (!admitted)
		theLogger->InternalCloseRendererSink();
	return admitted;
}

bool xrLogger::RendererSinkEnabled()
{
	if (theLogger == nullptr)
		return false;

	return theLogger->bRendererAdmission.load(std::memory_order_acquire);
}

const string_path& xrLogger::RendererSinkPath()
{
	static string_path emptyPath = {};
	if (theLogger == nullptr)
		return emptyPath;

	return theLogger->rendererLogFileName;
}

void xrLogger::EnqueueRenderer(ELogCategory category, ELogSeverity severity,
	ERendererLogVisibility visibility, LPCSTR text)
{
	if (text == nullptr)
		return;

	ELogTarget targets = ELogTarget::Renderer;
	bool mirrorToMain = false;
	switch (visibility)
	{
	case ERendererLogVisibility::DedicatedOnly:
		if (!RendererSinkEnabled())
			return;
		break;
	case ERendererLogVisibility::MainAndDedicated:
		targets = ELogTarget::Main | ELogTarget::Renderer;
		mirrorToMain = true;
		break;
	case ERendererLogVisibility::PreferDedicated:
		if (!RendererSinkEnabled())
		{
			targets = ELogTarget::Main;
			mirrorToMain = true;
		}
		break;
	default:
		return;
	}

	if (!mirrorToMain)
	{
		EnqueueTargeted(targets, severity, category, text);
		return;
	}

	LPCSTR marker = "*";
	if (severity == ELogSeverity::Warning)
		marker = "~";
	else if (severity == ELogSeverity::Error || severity == ELogSeverity::Fatal)
		marker = "!";

	// "<marker> <text>": the body can be up to 4095 bytes (RendererLogV), so
	// the buffer holds marker + space + 4096 bytes + NUL. Anything longer is
	// built on the heap rather than truncated.
	const size_t textLen = xr_strlen(text);
	if (textLen <= 4096)
	{
		char mirrored[4096 + 4];
		mirrored[0] = *marker;
		mirrored[1] = ' ';
		memcpy(mirrored + 2, text, textLen + 1);
		EnqueueTargeted(targets, severity, category, mirrored);
	}
	else
	{
		xr_string mirrored;
		mirrored.reserve(textLen + 3);
		mirrored += marker;
		mirrored += ' ';
		mirrored += text;
		EnqueueTargeted(targets, severity, category, mirrored.c_str());
	}
}

void xrLogger::EnqueueTargeted(ELogTarget targets, ELogSeverity severity, ELogCategory category, LPCSTR text)
{
	if (theLogger == nullptr || text == nullptr)
		return;

	if (targets == static_cast<ELogTarget>(0))
		return;

	LogRecord record(text, (u32)xr_strlen(text));
	record.ThreadId = static_cast<u32>(GetCurrentThreadId());
	record.Targets = targets;
	record.Severity = severity;
	record.Category = category;

	xrCriticalSectionGuard guard(&theLogger->logDataGuard);
	if (!theLogger->bIsAlive)
		return;

	// Admission is rechecked while holding the queue lock; adapter-side
	// checks only avoid formatting work.
	if (HasTarget(record.Targets, ELogTarget::Renderer) &&
		!theLogger->bRendererAdmission.load(std::memory_order_acquire))
	{
		record.Targets = static_cast<ELogTarget>(
			static_cast<u8>(record.Targets) & ~static_cast<u8>(ELogTarget::Renderer));
	}

	if (record.Targets == static_cast<ELogTarget>(0))
		return;

	if (HasTarget(record.Targets, ELogTarget::Renderer))
		theLogger->InternalAssignRendererMetadata_NoLock(record);

	theLogger->logData->emplace(std::move(record));
	theLogger->UnpauseLogging();
}
