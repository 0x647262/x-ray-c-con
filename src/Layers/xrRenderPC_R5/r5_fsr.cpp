//	r5_fsr.cpp - dev-only FSR native AA backend (FidelityFX SDK 2.4 through its dynamically loaded
//	C API). See r5_fsr.h for the contract, the engine conventions the flags encode and the image
//	states in and out of r5_fsr_dispatch.
#include "stdafx.h"
#include "r5_fsr.h"
#include "../xrRenderVK/vkLog.h"

#include "api/include/ffx_api.h"
#include "api/include/vk/ffx_api_vk.h"
#include "upscalers/include/ffx_upscale.h"

#include <string>
#include <vector>

namespace
{
//	The engine's TAA jitter adds jitter_px * 2 / size * w to hpos.xy (ssfx_jitter, StandartBinding), i.e.
//	+y moves the image UP in D3D/HLSL clip space. FSR's jitterOffset is in pixel space with +y DOWN (its own
//	sample builds the projection offset as { 2*jx/w, -2*jy/h }), so x passes through and y flips. R4's
//	NGXWrapper flips y for the same reason; R4's FSR3Wrapper does not. Flip this constant if a native-AA
//	capture shows vertical shimmer or sub-pixel judder that only the y axis explains.
constexpr float kJitterYSign = -1.f;

//	After this many consecutive failed frames the feature disables itself (r5_fsr_ensure_ready() turns
//	false, so the caller's gate falls back to TAA for good) until r5_fsr_shutdown(). This is the only
//	failure latch of the feature; the caller mirrors it instead of counting on its own.
constexpr int kMaxDispatchFailures = 3;

struct FsrState
{
	HMODULE dll = nullptr;
	PfnFfxCreateContext create_fn = nullptr;
	PfnFfxDestroyContext destroy_fn = nullptr;
	PfnFfxConfigure configure_fn = nullptr;
	PfnFfxQuery query_fn = nullptr;
	PfnFfxDispatch dispatch_fn = nullptr;
	bool load_attempted = false; //	the DLL load is attempted once per process (until shutdown)

	ffxContext ctx = nullptr;
	unsigned ctx_w = 0, ctx_h = 0;
	bool ctx_hdr = false;   //	the colour encoding the context was created for (see create_context)
	int ctx_version = -1;   //	r5_fsr_version the context was created under; a change recreates it
	bool ctx_fresh = false; //	the next dispatch must carry reset: history of a new context is empty

	//	One failed creation per (w,h,hdr) is logged and latched; a different key retries.
	unsigned fail_w = 0, fail_h = 0;
	bool fail_hdr = false;
	int fail_version = -1;

	int dispatch_failures = 0;
	bool disabled = false;
	bool bad_input_logged = false;
	bool bad_depth_logged = false;
};

FsrState g;

//	FFX runtime messages (errors / warnings, and the debug checker when R5_FSR_DEBUG is set).
void ffx_message(uint32_t type, const wchar_t* message)
{
	char buf[512];
	buf[0] = 0;
	if (message)
		WideCharToMultiByte(CP_UTF8, 0, message, -1, buf, int(sizeof(buf)), nullptr, nullptr);
	buf[sizeof(buf) - 1] = 0;
	VkLog(ELogCategory::Pipeline, FFX_API_MESSAGE_TYPE_ERROR == type ? ELogSeverity::Error : ELogSeverity::Warning,
	    EVkLogVisibility::MainAndDedicated, "FSR native AA: runtime: %s", buf);
}

//	One failed frame toward the latch (kMaxDispatchFailures); the last one disables the feature.
void count_failure()
{
	if (++g.dispatch_failures >= kMaxDispatchFailures && !g.disabled)
	{
		g.disabled = true;
		VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR native AA: disabled after %d consecutive failed dispatches", kMaxDispatchFailures);
	}
}

//	With o.dx11_hdr10 the scene chain is the unclamped extended-gamma FP16 one (r5_rendertarget.cpp, fmt_hdr_f16).
bool scene_is_hdr()
{
	return 0 != RImplementation.o.dx11_hdr10;
}

const char* rc_name(ffxReturnCode_t rc)
{
	switch (rc)
	{
	case FFX_API_RETURN_OK: return "OK";
	case FFX_API_RETURN_ERROR: return "ERROR";
	case FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE: return "ERROR_UNKNOWN_DESCTYPE";
	case FFX_API_RETURN_ERROR_RUNTIME_ERROR: return "ERROR_RUNTIME_ERROR";
	case FFX_API_RETURN_NO_PROVIDER: return "NO_PROVIDER";
	case FFX_API_RETURN_ERROR_MEMORY: return "ERROR_MEMORY";
	case FFX_API_RETURN_ERROR_PARAMETER: return "ERROR_PARAMETER";
	case FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE: return "PROVIDER_NO_SUPPORT_NEW_DESCTYPE";
	}
	return "?";
}

bool load_dll()
{
	if (g.load_attempted)
		return nullptr != g.dll;
	g.load_attempted = true;

	//	Exe directory, not the cwd or the default search order: the DLLs ship next to xrEngine's exe and the
	//	loader DLL finds the upscaler provider next to itself.
	char exe[MAX_PATH] = {};
	DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
	if (0 == n || n >= MAX_PATH)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR native AA: unavailable, cannot resolve the exe directory (error %lu); keeping SSFX TAA", GetLastError());
		return false;
	}
	std::string path(exe, n);
	size_t slash = path.find_last_of("\\/");
	path.resize(slash == std::string::npos ? 0 : slash + 1);
	path += "amd_fidelityfx_loader_vk.dll";

	//	LOAD_WITH_ALTERED_SEARCH_PATH: the loader's own dependencies (the upscaler provider DLL) resolve from
	//	its directory first.
	g.dll = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
	if (!g.dll)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR native AA: unavailable, cannot load '%s' (error %lu); keeping SSFX TAA", path.c_str(), GetLastError());
		return false;
	}

	g.create_fn = (PfnFfxCreateContext)GetProcAddress(g.dll, "ffxCreateContext");
	g.destroy_fn = (PfnFfxDestroyContext)GetProcAddress(g.dll, "ffxDestroyContext");
	g.configure_fn = (PfnFfxConfigure)GetProcAddress(g.dll, "ffxConfigure");
	g.query_fn = (PfnFfxQuery)GetProcAddress(g.dll, "ffxQuery");
	g.dispatch_fn = (PfnFfxDispatch)GetProcAddress(g.dll, "ffxDispatch");
	if (!g.create_fn || !g.destroy_fn || !g.query_fn || !g.dispatch_fn)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR native AA: unavailable, '%s' lacks ffxCreateContext/ffxDestroyContext/ffxQuery/ffxDispatch; keeping SSFX TAA",
		    path.c_str());
		FreeLibrary(g.dll);
		g.dll = nullptr;
		g.create_fn = nullptr;
		g.destroy_fn = nullptr;
		g.configure_fn = nullptr;
		g.query_fn = nullptr;
		g.dispatch_fn = nullptr;
		return false;
	}
	return true;
}

VkDeviceContext device_context()
{
	VkDeviceContext dc{};
	dc.vkDevice = HWVK.device;
	dc.vkPhysicalDevice = HWVK.physical_device;
	//	Exported by the Vulkan loader the engine links; the same function the device layer resolves its
	//	extension entry points through (vkHW.cpp).
	dc.vkDeviceProcAddr = vkGetDeviceProcAddr;
	return dc;
}

//	Provider list for this device. Passing the real VkDeviceContext matters: with a null device the loader
//	silently reports only the FSR 3.1 analytic provider.
struct Provider
{
	uint64_t id;
	std::string name;
};

bool query_providers(VkDeviceContext& dc, std::vector<Provider>& out)
{
	uint64_t count = 0;
	ffxQueryDescGetVersions q{};
	q.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
	q.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	q.device = &dc;
	q.outputCount = &count;
	ffxReturnCode_t rc = g.query_fn(nullptr, &q.header);
	if (FFX_API_RETURN_OK != rc || 0 == count)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR native AA: provider enumeration failed (%s, %llu versions)", rc_name(rc), (unsigned long long)count);
		return false;
	}
	std::vector<uint64_t> ids(size_t(count), 0);
	std::vector<const char*> names(size_t(count), nullptr);
	q.versionIds = ids.data();
	q.versionNames = names.data();
	q.outputCount = &count; //	capacity in, filled count out
	rc = g.query_fn(nullptr, &q.header);
	if (FFX_API_RETURN_OK != rc)
	{
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR native AA: provider enumeration failed on the second query (%s)", rc_name(rc));
		return false;
	}
	out.clear();
	for (uint64_t i = 0; i < count && i < ids.size(); ++i)
		out.push_back({ids[size_t(i)], names[size_t(i)] ? names[size_t(i)] : "?"});
	return !out.empty();
}

//	Index of the provider to request. r5_fsr_version >= 0 forces that index (dev A/B of ML vs analytic; the
//	provider list is logged at every context creation); -1, or an index the loader does not list, takes the
//	first provider whose display name carries a "4." (FSR 4.x, the ML one), else the first listed, which is
//	the loader's own default.
size_t pick_provider(const std::vector<Provider>& v, int requested)
{
	if (requested >= 0)
	{
		if (size_t(requested) < v.size())
			return size_t(requested);
		VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR native AA: r5_fsr_version %d is out of range (%zu providers), using automatic selection", requested, v.size());
	}
	for (size_t i = 0; i < v.size(); ++i)
		if (v[i].name.find("4.") != std::string::npos)
			return i;
	return 0;
}

void destroy_context()
{
	if (g.ctx)
	{
		//	Frames still in flight reference the context's internal images and pipelines; the callers that
		//	reach here (size change, shutdown) accept the stall. Loader/residency threads submit on the same
		//	queue, so the idle wait runs under queue_guard (vkHW.h); the upload wait stays outside it and the
		//	flush inside it keeps the queue_guard -> upload batch guard order.
		if (HWVK.device)
		{
			(void)HWVK.DrainUploads();
			VK_QueueGuard guard(HWVK.queue_guard);
			HWVK.FlushUploadBatch();
			vkDeviceWaitIdle(HWVK.device);
		}
		g.destroy_fn(&g.ctx, nullptr);
		g.ctx = nullptr;
	}
	g.ctx_w = g.ctx_h = 0;
	g.ctx_hdr = false;
	g.ctx_version = -1;
	g.ctx_fresh = false;
}

bool create_context(unsigned w, unsigned h, bool hdr, int version)
{
	VkDeviceContext dc = device_context();
	std::vector<Provider> providers;
	if (!query_providers(dc, providers))
		return false;

	const size_t chosen = pick_provider(providers, version);
	for (size_t i = 0; i < providers.size(); ++i)
		VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
		    "FSR native AA: provider[%zu] id=0x%llx '%s'%s", i, (unsigned long long)providers[i].id,
		    providers[i].name.c_str(), i == chosen ? " <- requested" : "");

	ffxCreateContextDescUpscale cd{};
	cd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
	//	Auto exposure: no exposure resource is fed. Non-linear colour: see r5_fsr.h. HDR only for the FP16
	//	extended-gamma scene (o.dx11_hdr10). No inverted or infinite depth, no jitter cancellation,
	//	render-resolution motion vectors (all default).
	cd.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE;
	if (hdr)
		cd.flags |= FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE;
	if (GetEnvironmentVariableA("R5_FSR_DEBUG", nullptr, 0) > 0)
		cd.flags |= FFX_UPSCALE_ENABLE_DEBUG_CHECKING;
	cd.maxRenderSize = {w, h};
	cd.maxUpscaleSize = {w, h};
	cd.fpMessage = ffx_message;

	ffxCreateBackendVKDesc bd{};
	bd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
	bd.deviceContext = dc;

	//	The FSR 3.1.4 Vulkan provider predates VkDeviceContext and recognises only the deprecated backend
	//	descriptor type; the layout of the three handles is identical.
	ffxCreateBackendVKDesc_DEPRECATED bdd{};
	bdd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK_DEPRECATED;
	bdd.vkDevice = dc.vkDevice;
	bdd.vkPhysicalDevice = dc.vkPhysicalDevice;
	bdd.vkDeviceProcAddr = dc.vkDeviceProcAddr;

	ffxCreateContextDescUpscaleVersion vd{};
	vd.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
	vd.version = FFX_UPSCALER_VERSION;

	ffxOverrideVersion ov{};
	ov.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
	ov.versionId = providers[chosen].id;

	//	Most specific request first; each later attempt drops something an older provider may reject
	//	(PROVIDER_NO_SUPPORT_NEW_DESCTYPE / UNKNOWN_DESCTYPE). pNext chains are rebuilt per attempt.
	struct Attempt
	{
		bool deprecated_backend, version_desc, override_version;
		const char* what;
	};
	static const Attempt attempts[] = {
		{false, true, true, "backend+version+override"},
		{false, true, false, "backend+version"},
		{false, false, false, "backend"},
		{true, false, true, "deprecated backend+override"},
		{true, false, false, "deprecated backend"},
	};
	ffxReturnCode_t last_rc = FFX_API_RETURN_ERROR;
	std::string log_codes;
	for (const Attempt& a : attempts)
	{
		ffxApiHeader* tail = &cd.header;
		auto link = [&tail](ffxApiHeader& next) {
			tail->pNext = &next;
			next.pNext = nullptr;
			tail = &next;
		};
		cd.header.pNext = nullptr;
		link(a.deprecated_backend ? bdd.header : bd.header);
		if (a.version_desc)
			link(vd.header);
		if (a.override_version)
			link(ov.header);

		ffxContext ctx = nullptr;
		last_rc = g.create_fn(&ctx, &cd.header, nullptr);
		if (FFX_API_RETURN_OK == last_rc && ctx)
		{
			g.ctx = ctx;
			g.ctx_w = w;
			g.ctx_h = h;
			g.ctx_hdr = hdr;
			g.ctx_version = version;
			g.ctx_fresh = true;

			ffxQueryGetProviderVersion pv{};
			pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
			const char* pname = "?";
			unsigned long long pid = 0;
			if (FFX_API_RETURN_OK == g.query_fn(&g.ctx, &pv.header) && pv.versionName)
			{
				pname = pv.versionName;
				pid = pv.versionId;
			}
			VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
			    "FSR native AA: context %ux%u created, provider id=0x%llx '%s' (request: %s)", w, h, pid, pname, a.what);

			//	Which inputs this provider insists on / would consume; helps when a dispatch is rejected.
			ffxQueryDescUpscaleGetResourceRequirements rq{};
			rq.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS;
			if (FFX_API_RETURN_OK == g.query_fn(&g.ctx, &rq.header))
				VkLog(ELogCategory::Device, ELogSeverity::Info, EVkLogVisibility::MainAndDedicated,
				    "FSR native AA: resources required=0x%llx optional=0x%llx (1 color, 2 depth, 4 mv, 8 exposure, 16 reactive, 32 t&c)",
				    (unsigned long long)rq.required_resources, (unsigned long long)rq.optional_resources);
			return true;
		}
		if (!log_codes.empty())
			log_codes += ", ";
		log_codes += a.what;
		log_codes += "=";
		log_codes += rc_name(last_rc);
	}
	VkLog(ELogCategory::Device, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
	    "FSR native AA: unavailable, context creation failed for %ux%u (%s); keeping SSFX TAA", w, h, log_codes.c_str());
	return false;
}

//	True when a context for exactly (w,h,hdr) exists afterwards. A size or encoding change destroys the old one first.
bool ensure_context(unsigned w, unsigned h, bool hdr)
{
	const int version = r5_fsr_version;
	if (g.ctx && g.ctx_w == w && g.ctx_h == h && g.ctx_hdr == hdr && g.ctx_version == version)
		return true;
	if (w == g.fail_w && h == g.fail_h && hdr == g.fail_hdr && version == g.fail_version && w != 0)
		return false; //	already failed (and logged) for this key
	destroy_context();
	if (create_context(w, h, hdr, version))
	{
		g.fail_w = g.fail_h = 0;
		g.fail_hdr = false;
		g.fail_version = -1;
		return true;
	}
	g.fail_w = w;
	g.fail_h = h;
	g.fail_hdr = hdr;
	g.fail_version = version;
	return false;
}

//	FFX consumes depth as floating point; D24 maps to an integer surface format that bad_format() accepts.
bool depth_format_ok(VkFormat f)
{
	return VK_FORMAT_D32_SFLOAT_S8_UINT == f || VK_FORMAT_D32_SFLOAT == f || VK_FORMAT_D16_UNORM == f;
}

//	The description comes from the SDK helper unmodified: for a depth-stencil image it carries DEPTHTARGET and
//	STENCILTARGET, which is what the backend reconstructs the image format from (and it picks the depth aspect
//	for the sampled view itself).
FfxApiResource make_image(VkImage image, VkFormat format, unsigned w, unsigned h, bool storage, uint32_t state)
{
	VkImageCreateInfo ci{};
	ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	ci.imageType = VK_IMAGE_TYPE_2D;
	ci.format = format;
	ci.extent = {w, h, 1};
	ci.mipLevels = 1;
	ci.arrayLayers = 1;
	ci.samples = VK_SAMPLE_COUNT_1_BIT;
	ci.usage = VK_IMAGE_USAGE_SAMPLED_BIT | (storage ? VK_IMAGE_USAGE_STORAGE_BIT : 0u);
	return ffxApiGetResourceVK((void*)image, ffxApiGetImageResourceDescriptionVK(image, ci, 0), state);
}

bool bad_format(VkFormat f)
{
	return FFX_API_SURFACE_FORMAT_UNKNOWN == ffxApiGetSurfaceFormatVK(f);
}
} // namespace

bool r5_fsr_ensure_ready()
{
	if (g.disabled)
		return false;
	if (!load_dll())
		return false;
	if (VK_NULL_HANDLE == HWVK.device || VK_NULL_HANDLE == HWVK.physical_device)
		return false;
	return ensure_context(Device.dwWidth, Device.dwHeight, scene_is_hdr());
}

bool r5_fsr_dispatch(const R5FsrFrame& f)
{
	if (g.disabled)
		return false;
	if (!load_dll())
		return false;

	if (VK_NULL_HANDLE == f.cmd || VK_NULL_HANDLE == f.color || VK_NULL_HANDLE == f.depth ||
	    VK_NULL_HANDLE == f.motion || VK_NULL_HANDLE == f.output || 0 == f.width || 0 == f.height ||
	    bad_format(f.color_fmt) || bad_format(f.depth_fmt) || bad_format(f.motion_fmt) || bad_format(f.output_fmt))
	{
		if (!g.bad_input_logged)
		{
			g.bad_input_logged = true;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "FSR native AA: dispatch refused, bad input (cmd %p color %p/%d depth %p/%d motion %p/%d output %p/%d size %ux%u); "
			    "falling back to SSFX TAA for the frame",
			    (void*)f.cmd, (void*)f.color, int(f.color_fmt), (void*)f.depth, int(f.depth_fmt), (void*)f.motion,
			    int(f.motion_fmt), (void*)f.output, int(f.output_fmt), f.width, f.height);
		}
		count_failure();
		return false;
	}
	if (!depth_format_ok(f.depth_fmt))
	{
		if (!g.bad_depth_logged)
		{
			g.bad_depth_logged = true;
			VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
			    "FSR native AA: dispatch refused, depth format %d is not floating point (need D32_SFLOAT[_S8_UINT] or D16_UNORM); "
			    "falling back to SSFX TAA",
			    int(f.depth_fmt));
		}
		count_failure();
		return false;
	}

	if (!ensure_context(f.width, f.height, scene_is_hdr()))
		return false;

	ffxDispatchDescUpscale d{};
	d.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
	d.commandList = f.cmd;
	d.color = make_image(f.color, f.color_fmt, f.width, f.height, false, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	d.depth = make_image(f.depth, f.depth_fmt, f.width, f.height, false, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	d.motionVectors = make_image(f.motion, f.motion_fmt, f.width, f.height, false, FFX_API_RESOURCE_STATE_COMPUTE_READ);
	d.output = make_image(f.output, f.output_fmt, f.width, f.height, true, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
	d.jitterOffset = {f.jitter_x, kJitterYSign * f.jitter_y};
	d.motionVectorScale = {f.motion_scale_x, f.motion_scale_y};
	d.renderSize = {f.width, f.height};
	d.upscaleSize = {f.width, f.height};
	d.enableSharpening = f.sharpness > 0.f;
	d.sharpness = f.sharpness < 0.f ? 0.f : (f.sharpness > 1.f ? 1.f : f.sharpness);
	//	The SDK debug check rejects < 1 ms and Device.fTimeDelta can floor far below that.
	d.frameTimeDelta = f.frame_time_ms > 0.f ? (f.frame_time_ms < 1.f ? 1.f : (f.frame_time_ms > 1000.f ? 1000.f : f.frame_time_ms)) : 16.6f;
	d.preExposure = 1.f;
	d.reset = f.reset || g.ctx_fresh; //	a context created this frame has no history to keep
	d.cameraNear = f.near_z;
	d.cameraFar = f.far_z;
	d.cameraFovAngleVertical = f.fov_y;
	d.viewSpaceToMetersFactor = 1.f; //	X-Ray world units are metres
	d.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;

	ffxReturnCode_t rc = g.dispatch_fn(&g.ctx, &d.header);
	if (FFX_API_RETURN_OK != rc)
	{
		VkLog(ELogCategory::Pipeline, ELogSeverity::Warning, EVkLogVisibility::MainAndDedicated,
		    "FSR native AA: dispatch failed (%s, %d/%d); falling back to SSFX TAA for this frame", rc_name(rc),
		    g.dispatch_failures + 1, kMaxDispatchFailures);
		count_failure();
		return false;
	}
	g.dispatch_failures = 0;
	g.ctx_fresh = false;
	return true;
}

void r5_fsr_shutdown()
{
	destroy_context();
	if (g.dll)
	{
		FreeLibrary(g.dll);
		g.dll = nullptr;
	}
	g = FsrState{};
}
