// vkLog.cpp : see vkLog.h. Every Vulkan-owned log record goes through
// RendererLog (xrCore/log.h), the one renderer-wide entry point; this file
// holds no formatter of its own, never opens, closes, flushes or writes the
// *-r5-*.log sink, and never retains state across calls - admission is
// re-checked on every call because it can change between two VkLog
// invocations on different threads.

#include "stdafx.h"
#include "vkLog.h"
#include "vkHW.h"
#include "vkDraw.h" // r5_vk_stats_enabled() - the real "is periodic output armed" gate
#include "../xrRender/RenderDebug.h"

// MainAndDedicated/PreferDedicated-with-sink-off records reach the main log,
// where xrLogger::EnqueueRenderer decorates them with the console mark chosen
// from severity alone (Error/Fatal "! ", Warning "~ ", Info/Trace "* "). The
// mark is decoration, never parsed back out to decide anything.
//
// PRODUCER BODY RULE (load-bearing): because the mark is added for you, a
// producer's body must NOT carry its own leading mark - that printed
// `* * VK cost:`. The body keeps its `VK <noun>:` token verbatim, so every
// existing grep token (`VK cost`, `VK sentinels`, `VK smap face`) still hits.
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
	//	NOT shared: each renderer names its own tail (-vkheapcheck/vkstats have
	//	no DirectX counterpart at all). The gate switches are the unified
	//	-dxdebug / -dxvalidate pair, spelled `dxdebug=`/`dxvalidate=` exactly as
	//	R1..R4's context records do; the retired `vkdebug=`/`vkvalidate=` tokens
	//	are gone. The `gpu=`/`driver=` tokens keep their spelling.
	VkLog(ELogCategory::Control, ELogSeverity::Info, EVkLogVisibility::DedicatedOnly,
	    "VK context: renderer=\"r5\" api=\"Vulkan %u.%u.%u\" gpu=\"%s\" vendor=%04X device=%04X"
	    " driver=\"%s\" dxdebug=%d dxvalidate=%d vkheapcheck=%d vkstats=%d",
	    VK_VERSION_MAJOR(HWVK.physical_device_props.apiVersion),
	    VK_VERSION_MINOR(HWVK.physical_device_props.apiVersion),
	    VK_VERSION_PATCH(HWVK.physical_device_props.apiVersion),
	    HWVK.physical_device_props.deviceName,
	    u32(HWVK.physical_device_props.vendorID),
	    u32(HWVK.physical_device_props.deviceID),
	    driver_version,
	    RenderDebug::Enabled() ? 1 : 0,
	    RenderDebug::ValidationEnabled() ? 1 : 0,
	    Core.ParamsData.test(ECoreParams::vkheapcheck) ? 1 : 0,
	    r5_vk_stats_enabled() ? 1 : 0);
}
