// vkLog.h : the renderer-facing wrapper over xrLogger's dedicated Vulkan log
// sink (see xrCore/log.h). xrLogger owns the queue, the writer, the admission
// flag and the file format; this header only picks category/severity/
// destination at the call site and hands the formatted text to
// xrLogger::EnqueueTargeted.
//
// One typed, variadic function - no macro family. Source-location capture is
// not a stated requirement, and a single function keeps category/severity/
// visibility explicit and type-checked at every call site instead of encoded
// into macro names.

#pragma once

#include "../../xrCore/log.h"

// DedicatedOnly     - *-r5-*.log only. Fast-returns before formatting when the
//                      sink is not currently admitting records; the core's
//                      locked re-check inside EnqueueTargeted remains the
//                      real synchronisation boundary; this is only a cheap
//                      skip that saves the vsnprintf when nobody can read it.
// MainAndDedicated  - always requests the Main target; the Vulkan target is
//                      added only if the sink's locked admission re-check
//                      succeeds. Use for anything that must stay visible in
//                      *-xray-*.log even with the dedicated sink closed: instance/device/
//                      swapchain failures, VK_ERROR_DEVICE_LOST, submit/
//                      present failure, validation ERROR, allocation
//                      failure after every fallback, a correctness-degrading
//                      fallback, fatal/assert paths, and an explicit
//                      console-requested report.
// PreferDedicated   - Vulkan-only while the sink is on, Main-only while it
//                      is off. Reserved for a producer whose own command
//                      contract promises output regardless of sink state.
using EVkLogVisibility = ERendererLogVisibility;

// Thin forwarder to RendererLogV (xrCore/log.h). Any record that reaches Main
// is marked by the logger from its severity ("! " error/fatal, "~ " warning,
// "* " info) so existing *-xray-*.log presentation and tooling that greps
// those prefixes keeps working; the body must therefore not carry its own
// mark. The mark is decoration, not routing data: the *-r5-*.log line still
// carries Category and Severity as structured fields.
void VkLog(ELogCategory category, ELogSeverity severity, EVkLogVisibility visibility, LPCSTR format, ...);

// Writes the single control/context record placed right after the *-r5-*.log
// v1 header: renderer generation, Vulkan API level, device name/vendor/device
// id and driver version, then the dxdebug/dxgi_dbg gate states. Paired field-for-field with R4's "R4 context:" record in
// CHW::CreateDevice (xrRenderDX10/dx10HW.cpp). Called exactly once by
// VK_HW::SelectPhysicalDevice when -dxdebug opens the sink; without
// -dxdebug the sink never opens. No runtime console toggle/resume path.
void VkLogWriteDeviceContext();

// ---------------------------------------------------------------------------
// Capped diagnostics: one budget table shared by every topic that reports a
// few times and then goes silent. A topic is keyed by the message pointer its
// caller passes (string literals have static storage, so identity is pointer
// equality) and reports at most `limit` times per level. One frame issues
// thousands of draws; a per-draw message would cost more than the draw did,
// and the first occurrences carry the information.
//
// Budgets are per level, not per process: the first rendered frames are the
// spawn/loading view, and a budget spent there silences the instrument for
// the gameplay a reader actually cares about. r5_report_reset() is that
// per-level tick, called at level load next to TexturesVK.ResetProbes()
// (r5_loader.cpp), for the same reason the texture registry resets its own.
//
// r5_report_once answers "should I emit now?" and leaves the message to the
// caller - for text with runtime content (texture names, multi-line dumps).
// r5_report_gap takes a constant message and emits it itself as "~ VK: %s",
// so a one-shot draw-drop site is a single call with no local state.
// ---------------------------------------------------------------------------
bool r5_report_once(LPCSTR what, u32 limit = 1);
void r5_report_gap(LPCSTR what);
void r5_report_reset();

// One diagnostic line per distinct constant name; cleared by r5_report_reset.
bool r5_slot_once(LPCSTR name);
