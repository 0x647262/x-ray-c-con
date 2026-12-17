#ifndef xrDebugH
#define xrDebugH
#pragma once

typedef void crashhandler(void);
typedef void on_dialog(bool before);

class XRCORE_API xrDebug
{
public:
	// Crash handlers run (in slot order) on every fatal path: asserts, FATAL,
	// and the unhandled-exception filter. Slot 0 is the legacy single slot
	// owned by set_crashhandler(); slots 1..kMaxCrashHandlers-1 belong to
	// AddCrashHandler(). Fixed array: registration never allocates.
	static constexpr unsigned int kMaxCrashHandlers = 4;

private:
	crashhandler* handlers[kMaxCrashHandlers];
	volatile long handler_busy[kMaxCrashHandlers];
	// Per-chain one-shot latch: set when a slot starts, cleared when the
	// outermost invoke_crashhandlers() call returns. Keeps a slot from running
	// twice if a nested (re-entered) chain returns into the outer loop.
	volatile long handler_ran[kMaxCrashHandlers];
	volatile long handler_depth;
	on_dialog* m_on_dialog;

public:
	void _initialize(const bool& dedicated);
	void _destroy();

public:
	// Legacy slot 0 only.
	crashhandler* get_crashhandler()
	{
		return handlers[0];
	};

	// Replaces (or with nullptr clears) slot 0 only; slots added through
	// AddCrashHandler are never touched.
	void set_crashhandler(crashhandler* _handler)
	{
		handlers[0] = _handler;
	};

	// Registers an additional handler in the first free slot 1..N-1.
	// Duplicate registration is a no-op (returns true); false when full.
	bool AddCrashHandler(crashhandler* _handler);
	void RemoveCrashHandler(crashhandler* _handler);

	// Runs every registered handler. A handler that faults is skipped when
	// the filter re-enters, so the remaining handlers still run.
	void invoke_crashhandlers();

	on_dialog* get_on_dialog()
	{
		return m_on_dialog;
	}

	void set_on_dialog(on_dialog* on_dialog)
	{
		m_on_dialog = on_dialog;
	}

	LPCSTR error2string(long code);

	void gather_info(const char* expression, const char* description, const char* argument0, const char* argument1,
	                 const char* file, int line, const char* function, LPSTR assertion_info,
	                 unsigned int assertion_info_size);

	template <int count>
	inline void gather_info(const char* expression, const char* description, const char* argument0,
	                        const char* argument1, const char* file, int line, const char* function,
	                        char (&assertion_info)[count])
	{
		gather_info(expression, description, argument0, argument1, file, line, function, assertion_info, count);
	}

	void fail(const char* e1, const char* file, int line, const char* function, bool& ignore_always);
	void fail(const char* e1, const std::string& e2, const char* file, int line, const char* function,
	          bool& ignore_always);
	void fail(const char* e1, const char* e2, const char* file, int line, const char* function, bool& ignore_always);
	void fail(const char* e1, const char* e2, const char* e3, const char* file, int line, const char* function,
	          bool& ignore_always);
	void fail(const char* e1, const char* e2, const char* e3, const char* e4, const char* file, int line,
	          const char* function, bool& ignore_always);
	//AVO: print, dont crash
	void soft_fail(LPCSTR e1, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, const std::string& e2, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR file, int line, LPCSTR function);
	void soft_fail(LPCSTR e1, LPCSTR e2, LPCSTR e3, LPCSTR e4, LPCSTR e5, LPCSTR file, int line, LPCSTR function);
	//-AVO
	void error(long code, const char* e1, const char* file, int line, const char* function, bool& ignore_always);
	void error(long code, const char* e1, const char* e2, const char* file, int line, const char* function,
	           bool& ignore_always);
	void _cdecl fatal(const char* file, int line, const char* function, const char* F, ...);
	void backend(const char* reason, const char* expression, const char* argument0, const char* argument1,
	             const char* file, int line, const char* function, bool& ignore_always);
	void do_exit(const std::string& message);
};

// warning
// this function can be used for debug purposes only
IC std::string __cdecl make_string(LPCSTR format, ...)
{
	va_list args;
	va_start(args, format);

	char temp[4096];
	vsprintf(temp, format, args);

	return std::string(temp);
}

extern XRCORE_API xrDebug Debug;

XRCORE_API void LogStackTrace(LPCSTR header);

#include "xrDebug_macros.h"

#endif // xrDebugH
