#include "stdafx.h"

#include "resource.h"
#include "log.h"
#include "TimeUtils.h"

#include "profiler.h"
#include "string_concatenations.h"

static xrLogger* theLogger = nullptr;
XRCORE_API xr_queue <xrLogger::LogRecord>* xrLogger::logData;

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
		thread_spawn(LogThreadEntryStartup, "X-Ray Log Thread", 0, nullptr);
	}	
}

void xrLogger::InternalFlushLog()
{
	xrCriticalSectionGuard g(logFlushGuard);
	PROF_EVENT("Log Flush", PROF_CAT(IO))
	if (logFile != nullptr)
	{
		IWriter* mutableWritter = (IWriter*)logFile;
		mutableWritter->flush();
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
	flushSyncCompleted(0)
{
	hLogThread = CreateEvent(nullptr, TRUE, FALSE, nullptr);
}

xrLogger::~xrLogger()
{
	InternalCloseLog();
}

void xrLogger::InternalOpenLogFile()
{
	// IXRay format
	/*string256 CurrentDate;
	string256 CurrentTime;
	Time time;
	xr_strconcat(CurrentDate, time.GetYearString().c_str(), ".", time.GetMonthString().c_str(), ".", time.GetDayString().c_str());
	xr_strconcat(CurrentTime, time.GetHoursString().c_str(), ".", time.GetMinutesString().c_str(), ".", time.GetSecondsString().c_str());
	xr_strconcat(logFileName, Core.ApplicationName, "-", CurrentDate, "-", CurrentTime, "-", Core.UserName, ".log");*/

	// Vanilla
	xr_strconcat(logFileName, Core.ApplicationName, "_", Core.UserName, ".log");

	//Alun: Backup existing log
	xr_string backup_logFName = EFS.ChangeFileExt(logFileName, ".bkp");
	FS.file_rename(logFileName, backup_logFName.c_str(), true);
	//-Alun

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
		theRecord = logData->front();
		logData->pop();
	}

	xr_vector<xr_string> LogLines = theRecord.Message.Split('\n');

	PROF_EVENT("Log: Apply Messages", PROF_CAT(IO))
	for (const xr_string& line : LogLines)
	{
		// Lines are used as-is: a fixed-size staging buffer made any
		// line >= 4096 bytes a Debug.fatal on this thread.
		const char* finalLine = line.c_str();

		// Output to MSVC debug output
		if (IsDebuggerPresent() && !bFastDebugLog)
		{
			OutputDebugStringA(finalLine);
			OutputDebugStringA("\n");
		}

		// demonized: add tempLogData in case the logFile initialization takes time.
		// logFlushGuard (recursive) serializes the writer and tempLogData between
		// the logger thread and a FlushLogSync drain on a crashing thread.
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
				mutableWritter->w(finalLine, (u32)line.size());
				mutableWritter->w("\r\n", 2);
				if (bImmediateMode)
					InternalFlushLog();
			}
			else
			{
				tempLogData.push(line);
			}
		}

		xrCriticalSectionGuard guard(&logCallbackGuard);
		for (const LogCallback& FnCallback : logCallbackList)
		{
			FnCallback(finalLine);
		}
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
