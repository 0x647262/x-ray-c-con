// vkLog.cpp : see vkLog.h. Every Vulkan-owned log record goes through
// RendererLog (xrCore/log.h), the one renderer-wide entry point; this file
// holds no formatter of its own and never opens, closes, flushes or writes the
// *-r5-*.log sink. The only state it keeps is the report-dedupe tables below
// (r5_report_once / r5_slot_once); log admission itself is re-checked on every
// call because it can change between two VkLog invocations on different
// threads.

#include "stdafx.h"
#include "vkLog.h"
#include "vkHW.h"
#include "../xrRender/RenderDebug.h"
#include <mutex>

// MainAndDedicated/PreferDedicated-with-sink-off records reach the main log,
// where xrLogger::EnqueueRenderer decorates them with the console mark chosen
// from severity alone (Error/Fatal "! ", Warning "~ ", Info/Trace "* "). The
// mark is decoration, never parsed back out to decide anything.
//
// PRODUCER BODY RULE (load-bearing): because the mark is added for you, a
// producer's body must NOT carry its own leading mark (it would print twice).
// The body keeps its `VK <noun>:` token verbatim so grep tokens still hit.
void VkLog(ELogCategory category, ELogSeverity severity, EVkLogVisibility visibility, LPCSTR format, ...)
{
	va_list args;
	va_start(args, format);
	RendererLogV(category, severity, visibility, format, args);
	va_end(args);
}

void VkLogWriteDeviceContext()
{
	string64 driver_version;
	xr_sprintf(driver_version, sizeof(driver_version), "%u.%u.%u",
	    VK_VERSION_MAJOR(HWVK.physical_device_props.driverVersion),
	    VK_VERSION_MINOR(HWVK.physical_device_props.driverVersion),
	    VK_VERSION_PATCH(HWVK.physical_device_props.driverVersion));

	//	Dedicated-only: a control/session marker (dedicated-only by
	//	default), not something a user asked to see in *-xray-*.log. Emitted
	//	only right after a first-time-open header, so the sink is always on
	//	when this runs and DedicatedOnly's fast admission check always passes.
	//
	//	R5's half of the paired session/context record. The R4 half is in
	//	CHW::CreateDevice (xrRenderDX10/dx10HW.cpp, "R4 context: ..."); the
	//	leading renderer/api/gpu/vendor/device/driver run is identical in field
	//	order, units and meaning on both sides. The gate tail is deliberately
	//	NOT shared: each renderer names its own tail. The gate switches are the
	//	unified -dxdebug / -dxgi-dbg pair, spelled `dxdebug=`/`dxgi_dbg=`. The
	//	`gpu=`/`driver=` tokens keep their spelling.
	VkLog(ELogCategory::Control, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK context: renderer=\"r5\" api=\"Vulkan %u.%u.%u\" gpu=\"%s\" vendor=%04X device=%04X"
	    " driver=\"%s\" dxdebug=%d dxgi_dbg=%d",
	    VK_VERSION_MAJOR(HWVK.physical_device_props.apiVersion),
	    VK_VERSION_MINOR(HWVK.physical_device_props.apiVersion),
	    VK_VERSION_PATCH(HWVK.physical_device_props.apiVersion),
	    HWVK.physical_device_props.deviceName,
	    u32(HWVK.physical_device_props.vendorID),
	    u32(HWVK.physical_device_props.deviceID),
	    driver_version,
	    RenderDebug::Enabled() ? 1 : 0,
	    RenderDebug::ValidationEnabled() ? 1 : 0);
}

// One budget table for every capped diagnostic, keyed by the message pointer
// (all keys are string literals with static storage). Counts the occurrences
// actually reported, so "report at most N times" is one mechanism for both the
// one-shot draw gaps (limit 1) and the probe budgets (limit 8).
struct R5_ReportEntry
{
	LPCSTR what = nullptr;
	u32 count = 0;
};
static R5_ReportEntry s_reports[32];
//	Both dedupe tables are reached from the render thread and from loader and
//	residency workers; the find-or-insert and the reset are not atomic on their
//	own. Only diagnostic paths land here, so one uncontended lock is enough.
static std::mutex s_report_guard;

bool r5_report_once(LPCSTR what, u32 limit)
{
	std::lock_guard<std::mutex> lock(s_report_guard);
	for (R5_ReportEntry& e : s_reports)
	{
		if (e.what == what)
		{
			//	Count EVERY occurrence and gate only the printing. A count that
			//	froze at the limit would make a fault firing once and one firing
			//	every frame produce byte-identical logs, so a gap happening 60
			//	times a second would read exactly like a one-off at boot.
			++e.count;
			return e.count <= limit;
		}
		if (!e.what)
		{
			e.what = what;
			e.count = 1;
			return true;
		}
	}
	//	32 topics is far past what the renderer knows; reaching here is a
	//	wiring bug. Report rather than drop - silence is the failure mode this
	//	table exists to prevent.
	return true;
}

//	The budget above counts OCCURRENCES against one key, so a slot that misses
//	every frame starves the rest: a 12-report budget spent entirely on two
//	recurring slots hides however many others miss once. These diagnostics want
//	one line per distinct slot instead, so they dedupe on the constant name -
//	a shared_str, whose c_str() pointer is stable for the constant's lifetime.
//	Cleared by r5_report_reset with everything else, so a level transition
//	re-arms it rather than reporting the first level's slots forever.
static LPCSTR s_slot_seen[64];

bool r5_slot_once(LPCSTR name)
{
	std::lock_guard<std::mutex> lock(s_report_guard);
	for (LPCSTR& e : s_slot_seen)
	{
		if (e == name)
			return false;
		if (!e)
		{
			e = name;
			return true;
		}
	}
	return false;
}

void r5_report_gap(LPCSTR what)
{
	//	dxdebug MUST short-circuit first: r5_report_once() has the side
	//	effect of marking `what` as seen and spending its budget slot, so
	//	evaluating it while un-instrumented would silently consume the
	//	first occurrence and leave a later -dxdebug run permanently
	//	suppressed for that topic.
	if (RenderDebug::Enabled() && r5_report_once(what))
		RendererLog(ELogCategory::Gap, ELogSeverity::Warning, ERendererLogVisibility::MainAndDedicated,
			"VK: %s", what);
}

void r5_report_reset()
{
	std::lock_guard<std::mutex> lock(s_report_guard);
	for (R5_ReportEntry& e : s_reports)
	{
		e.what = nullptr;
		e.count = 0;
	}
	//	The per-slot set is capped; without this it fills during the loading
	//	screen and goes permanently silent, which reads as "no problem".
	for (LPCSTR& e : s_slot_seen)
		e = nullptr;
}
