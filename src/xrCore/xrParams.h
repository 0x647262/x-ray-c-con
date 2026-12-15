#pragma once

#include "../3rd party/magic_enum/magic_enum.hpp"

enum class ECoreParams : u8
{
	// Core
	auto_load_arch,
	overlaypath,
	nolog,
	build,
	ebuild,
	mem_debug,

	// Engine
	xclsx,
	no_center_screen,
	dxdebug,
	perfhud_hack,
	nes_texture_storing,
	noprefetch,
	demomode,
	nosound,
	r2,
	r4,

	// Render
	nocolormap,
	skinw,
	disasm,
	nonvs,
	tsh,
	noshadows,
	ss_tga,
	no_occq,
	nodistort,

	// Game
	use_callstack,
	debug_ge,
	
	// API
	renderdoc,
	rdoc_refall,
	rdoc_cmdlists,

	// Anomaly
	no_dialog_header,
	game_designer,
	r4_dev,
	no_bump_mode1,
	no_bump_mode2,
	noramtex,
	nodf24,
	r4xx,
	smap1536,
	smap2048,
	smap2560,
	smap3072,
	smap4096,
	bug,
	sunfilter,
	sjitter,
	depth16,
	mt_cdb,
	pure_alloc,
	memo,
	x86,
	editor,
	tune,
	dbg,
	dbgdev,
	ltx,
	r2a,
	slowdown,
	slowdown2x,
	dbgact,
	dbgbullet,
	nointro,
	skiplogo,
	designer,
	netsim,
	dump_traffic,
	nojit,
	_g,
	break_on_assert,
	prefetch_sounds,
	keep_lua,
	_60hz,
	dxgi_old,
	dxgi_dbg,
	gloss,
	start,
	load,
	psp,
	ignore_save_incompatibility,
	sound_constant_speed,
	savescreenshots,
	lua_studio,
	clear_cs_constants,

    //.peak volumetrics
    volumetric1,
    volumetric2,
    volumetric4,

	// Appended after the upstream values so existing slots keep their bit indices.
	// Renderer API validation layers (D3D debug layer, etc.). -dxgi-dbg and
	// its spellings also set this; see xrParams::LoadParams.
	dxvalidate,
	// GPU timeline markers/object names without loading a capture tool. Kept
	// apart from `renderdoc`, which makes renderdoc_integration load renderdoc.dll.
	gpu_markers,
	// R5 Vulkan diagnostics
	vkdebug,
    //	Validates the entire process heap on every texture creation
    //	(vkTexture.cpp, r5_heap_check -> HeapValidate(heap, 0, nullptr)) -
    //	roughly 5,800 full heap walks per level load. SEPARATE from -vkdebug
    //	for the same reason -vkvalidate is: expensive per-allocation checking
    //	that would distort every profiled run if it were bundled into the
    //	general diagnostics switch.
    vkheapcheck,
    //	Vulkan validation layers. SEPARATE from -vkdebug on purpose: -vkdebug
    //	turns on this renderer's own diagnostics, and it used to enable the
    //	validation layers too. That made every instrumented run roughly 10x
    //	slower and cost a full session chasing a phantom performance
    //	regression - the diagnostics you need to measure a frame were exactly
    //	what made the frame unmeasurable. Keep them independent.
    //	(This slot was the retired -vkshadows token, which had no consumers.)
    vkvalidate,
    //	Requests robustBufferAccess on the Vulkan device (off by default: it adds
    //	bounds checks to every buffer access on some vendors). For tracking down
    //	out-of-bounds buffer reads/writes only.
    vkrobust,
    //	Opt-in boot selftests of the shader/reflection/pipeline stack.
    vkselftest,
    //	Opt-in GPU crash breadcrumbs (never implied by -dxdebug: they can add
    //	pipeline barriers and distort timing).
    gpu_breadcrumbs,
    //	Cap the instance at Vulkan 1.3.
    vkapi13,
    //	Read by vkHW.cpp; parsed by name in LoadParams.
    vkeagerframe,
};

// magic_enum reflects only [-128, 127] by default, which for this u8 enum means
// slots 0..127: past that xr_bitsetflags<ECoreParams> would be sized too small
// and set() on a later enumerator would index out of range. The whole u8 range
// is reflected instead. This specialization must stay visible before the first
// use of magic_enum on ECoreParams (xrCore.h includes this header first).
namespace magic_enum::customize {
	template <>
	struct enum_range<ECoreParams> {
		static constexpr int min = 0;
		static constexpr int max = 255;
	};
}

static_assert(std::is_same_v<std::underlying_type_t<ECoreParams>, u8>,
	"ECoreParams must stay a u8 enum: slots are bit indices capped at 255");
static_assert(magic_enum::enum_count<ECoreParams>() < 256,
	"ECoreParams is out of slots: the u8 underlying type cannot index more");

// Set by LoadParams when the deprecated -vkdebug spelling was used (it is an
// alias of -dxdebug); x_ray.cpp logs the one-shot deprecation warning.
extern XRCORE_API bool g_vkdebug_deprecated_used;

namespace xrParams {
	void LoadParams();
}
