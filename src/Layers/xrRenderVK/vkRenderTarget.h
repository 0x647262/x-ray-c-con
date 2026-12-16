// vkRenderTarget.h : render-target images and the rendering-scope switcher.
//
// Two jobs that have to live together.
//
// 1. Storage behind CRT. Like textures, a VkImage carries no view and no
//    format record, so the registry keyed by VkImageView (which is what the
//    ID3DRenderTargetView alias resolves to) owns all three - and the PSO key
//    needs FormatOf() because a pipeline bakes its attachment formats.
//
// 2. The scope. On D3D11 u_setrt is four independent OMSetRenderTargets slots;
//    with dynamic rendering an attachment set *is* a vkCmdBeginRendering
//    scope, so changing targets means ending one scope and beginning another.
//    Layout transitions are illegal inside a scope, which makes the switch the
//    only correct place to move a target between "attachment" and "sampled" -
//    and X-Ray's phases are exactly "write A, then read A while writing B", so
//    the switch boundary is where every transition it needs falls out.

#pragma once

#include "vkHW.h"

// One regeneration of a target's mip levels 1.., captured under the
// registry lock so the blits can be recorded without it. image is
// VK_NULL_HANDLE when there is nothing to regenerate.
struct VK_MipChainJob
{
	VkImage image = VK_NULL_HANDLE;
	VkExtent2D extent{};
	u32 levels = 1;
	VkFilter filter = VK_FILTER_NEAREST;
	VkImageLayout prior_layout = VK_IMAGE_LAYOUT_UNDEFINED;
};

class VK_RenderTargets
{
public:
	// Creates an attachment image + view. `depth` picks depth-stencil usage
	// and layout handling; every target is also SAMPLED, because X-Ray reads
	// its G-buffer back as textures - except a multisampled one, which is
	// never sampled directly (no sampler2DMS support in this shader layer);
	// what gets read back there is the paired single-sample resolve image
	// described on Record below.
	//
	// `samples` defaults to 1x, so every caller that does not pass it gets
	// byte-identical output to before this parameter existed. A caller that
	// asks for more gets a probed, log-and-degrade count: unsupported
	// sample/format combinations and a failed resolve-image allocation both
	// fall back to 1x rather than handing back a target nothing can read.
	//
	// `shadow_map` marks a depth target that is only ever a shadow map: its
	// stencil aspect (present only when the device could not give it a
	// depth-only format) is never read by anything, so VK_RenderScope::Set
	// opens it with DONT_CARE load/store on the stencil plane instead of
	// preserving it. FALSE for every other target, and meaningless for a
	// colour one.
	//
	// `mip_levels` > 1 asks for a mip chain (CRT::create's `mips` / the
	// `samples == -1` request, vkSH_RT.cpp). Only a single-sample colour
	// target can carry one; for a depth or multisampled target it is ignored
	// (answered with 1, like every other degrade here) and it is clamped to
	// the full chain for the extent. The attachment view still covers mip 0
	// alone (a render scope needs levelCount 1); the SAMPLED view covers the
	// whole chain. Barriers and the tracked layout always cover the whole
	// chain, so one Record::layout still describes every level. Mips 1.. hold
	// no defined contents until GenerateMips() runs: the target is born
	// "mips dirty" and every later write to mip 0 marks it dirty again.
	// 1 (the default) is byte-identical to the single-mip path.
	VkImageView Create(LPCSTR debug_name, u32 width, u32 height, VkFormat format, BOOL depth, BOOL uav,
	                   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, BOOL shadow_map = FALSE,
	                   u32 mip_levels = 1);

	// Mip levels the target actually has (1 for an unknown view or any target
	// created without a chain).
	u32 MipsOf(VkImageView view) const;

	// TRUE while a mip-chained target's levels 1.. are stale: never generated,
	// or mip 0 written (attachment, compute or CopyColor destination) since.
	// FALSE for a single-mip or unknown view.
	BOOL MipsDirty(VkImageView view) const;

	// Regenerates levels 1.. of a mip-chained colour target from level 0 with
	// vkCmdBlitImage (LINEAR where the format filters linearly, NEAREST
	// otherwise), leaving the whole image in SHADER_READ_ONLY_OPTIMAL and the
	// target no longer dirty. Returns FALSE with nothing recorded and the
	// record untouched when the view is unknown, has no chain, is already
	// clean, has no defined mip 0 (UNDEFINED layout) or the format cannot be
	// blitted. Same legality as CopyColor: illegal inside a rendering scope,
	// and the caller MUST invalidate its staged RT bindings afterwards
	// (RCache.invalidate_RT()).
	BOOL GenerateMips(VkCommandBuffer cmd, VkImageView view);

	// Fills EVERY level of a plain single-sample colour target with `rgba`
	// (vkCmdClearColorImage, whole image) and leaves it in SHADER_READ_ONLY_OPTIMAL
	// with a clean mip chain. The old contents are dead (the barrier leaves UNDEFINED),
	// so it is also the way to give a new target defined contents. FALSE with nothing
	// recorded for an unknown view, a depth, multisampled or layered target. Same
	// legality as CopyColor: illegal inside a rendering scope, and the caller MUST
	// invalidate its staged RT bindings afterwards (RCache.invalidate_RT()).
	BOOL ClearColor(VkCommandBuffer cmd, VkImageView view, const float rgba[4]);

	// A 3D colour-attachment volume: ONE image reachable both as a layered
	// attachment and as a volume texture. Two views are required, not a
	// convenience - a 2D_ARRAY view cannot back an HLSL Texture3D sample, and
	// a 3D view cannot be a layered attachment.
	//
	// Returns the ATTACHMENT view (2D_ARRAY, one layer per depth slice), which
	// is this target's identity everywhere else in this registry - Destroy,
	// FormatOf, Transition, LayersOf and the render scope all take it, exactly
	// as they take Create's return value. `*out_sample_view` receives the 3D
	// view a Texture3D slot samples through and `*out_image` the image both
	// views alias; this registry OWNS both, and Destroy frees them - a caller
	// must never destroy either itself.
	//
	// VK_NULL_HANDLE on any failure, with nothing registered and no GPU object
	// leaked, so a caller that gated its whole resource set on Supports3D
	// first may treat a null here as a hard error.
	VkImageView Create3D(LPCSTR debug_name, u32 width, u32 height, u32 depth, VkFormat format,
	                     VkImageView* out_sample_view, VkImage* out_image);

	// Whether this device can back a Create3D volume of this exact shape. 3D
	// plus COLOR_ATTACHMENT is legal but uncommon and its extent limits are
	// lower than the 2D ones, so a caller MUST ask this once per format
	// BEFORE creating any of its volumes and abandon the feature as a whole on
	// FALSE: giving up part-way leaves a half-built resource set nothing can
	// use. `need_blend` additionally demands COLOR_ATTACHMENT_BLEND, for the
	// formats a caller's passes blend into rather than overwrite.
	BOOL Supports3D(VkFormat format, u32 width, u32 height, u32 depth, BOOL need_blend) const;

	// Whether a plain 2D target of this format can be drawn into, blended into and sampled
	// (COLOR_ATTACHMENT, COLOR_ATTACHMENT_BLEND and SAMPLED_IMAGE in optimal tiling). The 2D
	// Create path does not check blending, so a caller whose passes blend into the target asks
	// this once before creating it: the shader bus object masks write R32_SFLOAT through a blend
	// factor and refuse to turn on when this is FALSE.
	BOOL SupportsColorBlend(VkFormat format) const;

	// NOT an immediate vkDestroyImage. Moves the record onto
	// a retired list keyed to the timeline value the CURRENTLY-recording
	// frame's own submit will signal, exactly so a target released mid-frame
	// cannot free an image the still-open frame command buffer already
	// referenced earlier this same frame. (The per-light shadow-map resize,
	// ensure_spot_smap_size/ensure_point_smap_size in r5_rendertarget.cpp,
	// no longer destroys and recreates: it repoints cached size buckets.)
	// See the .cpp body and CollectGarbage() below for the full mechanism.
	void Destroy(VkImageView view);

	// VK_FORMAT_UNDEFINED for an unknown view. The swapchain views answer with
	// the swapchain format, so the backbuffer works as a target like any other.
	VkFormat FormatOf(VkImageView view) const;
	// The aspect mask a barrier/view/copy over this target's image must name:
	// DEPTH alone for a depth-only format (shadow maps), DEPTH|STENCIL for a
	// combined one, COLOUR otherwise and for an unknown view.
	VkImageAspectFlags AspectOf(VkImageView view) const;
	VkImage ImageOf(VkImageView view) const;
	//	Companion to FormatOf, for the same reason: a scope's renderArea has to
	//	match the target actually bound rather than whatever the swapchain
	//	happens to be. Answers the swapchain extent for views that are not ours.
	VkExtent2D ExtentOf(VkImageView view) const;

	// The view to sample a target through, given the image a CTexture stored.
	// The texture registry asks this before falling back, because a target's
	// image is registered here and not there - without it every G-buffer read
	// silently resolves to the unbound-slot fallback.
	VkImageView SampledViewOf(VkImage image) const;

	// The view to bind a target through as a STORAGE_IMAGE descriptor: the
	// target's own level-0, single-level view. A storage image descriptor names
	// one mip level, and SampledViewOf answers with the whole chain for a
	// target created with mips. VK_NULL_HANDLE for an image this registry did
	// not create and for a depth target, which can never be a storage image.
	VkImageView StorageViewOf(VkImage image) const;

	// How many layers a target's ATTACHMENT view covers: the depth of a
	// Create3D volume, and 1 for every 2D target and every unknown view.
	// VK_RenderScope::Set clamps its scope layer count against this, because
	// with no viewMask every bound attachment view must cover at least as many
	// layers as the scope asks for (VUID-VkRenderingInfo-viewMask-10859).
	u32 LayersOf(VkImageView view) const;

	// The view type SampledViewOf answers with: VK_IMAGE_VIEW_TYPE_3D for a
	// Create3D volume, VK_IMAGE_VIEW_TYPE_2D for every other target, and
	// VK_IMAGE_VIEW_TYPE_MAX_ENUM for an image this registry did not create.
	// The texture layer needs it to decide whether a bound target satisfies a
	// shader slot's declared dimension without duplicating this registry's
	// bookkeeping (vkTexture.cpp ViewFor).
	VkImageViewType SampledViewTypeOf(VkImage image) const;

	// Moves a target between attachment and shader-read layouts. No-op when it
	// is already there. Illegal inside a rendering scope - the scope switcher
	// below is what calls it. `discard_old` (only meaningful with
	// to_attachment) records the transition from oldLayout UNDEFINED so the
	// contents need not survive - the DiscardNextOpen path; the prior scope's
	// stage/access still form the source scope, so execution and memory
	// ordering against whatever last touched the image are kept.
	void Transition(VkCommandBuffer cmd, VkImageView view, BOOL to_attachment, BOOL discard_old = FALSE);

	// Attachment slots a scope can bind: four colour plus depth. Index 4 is
	// always the depth view in the arrays TransitionScope takes and fills.
	static constexpr u32 k_scope_slots = 5;

	// What VK_RenderScope::Set needs to know about each incoming attachment,
	// read in the same locked lookup that transitions it. Defaults are what an
	// unbound slot (or a view this registry does not own and that is not a
	// swapchain view) answers - the same answers the one-attribute accessors
	// above give.
	struct ScopeAttachment
	{
		VkFormat format = VK_FORMAT_UNDEFINED;
		VkImageView resolve_view = VK_NULL_HANDLE;
		VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
		BOOL shadow_map = FALSE;
	};

	// The whole boundary of one scope switch in one call: ONE m_guard lock, one
	// registry lookup per view, ONE vkCmdPipelineBarrier2 carrying every
	// transition (none recorded when every target is already where it needs to
	// be). `to_read[i]` (null = skip) are the outgoing views, moved to the
	// shader-read layout; `to_attach[i]` (null = skip) are the incoming ones,
	// moved to attachment layout, and `out_attach[i]` is filled for each of
	// them. Each barrier keeps exactly the stage/access/layout/range
	// Transition() computes for that image - batching changes only how many
	// vkCmdPipelineBarrier2 calls carry them. Bit i of `discard_mask` moves
	// incoming slot i from oldLayout UNDEFINED (Transition's discard_old).
	// Same legality as Transition(): no scope open.
	void TransitionScope(VkCommandBuffer cmd, const VkImageView to_read[k_scope_slots],
	                     const VkImageView to_attach[k_scope_slots], ScopeAttachment out_attach[k_scope_slots],
	                     u32 discard_mask = 0);

	// Direct 1:1 colour copy of one target into another (the DX11
	// CopyResource equivalent): ONE batched vkCmdPipelineBarrier2 moving src
	// to TRANSFER_SRC_OPTIMAL and dst to TRANSFER_DST_OPTIMAL from their
	// TRACKED layouts, one vkCmdCopyImage (mip 0, layer 0, full extent), then
	// ONE batched barrier returning both to SHADER_READ_ONLY_OPTIMAL (both
	// records' tracked layout is updated to match). Returns FALSE with
	// nothing recorded and no record touched when a view is unknown, the two
	// are the same target, either is depth / multisampled / a Create3D volume,
	// the format or extent differs, or src has no defined contents - the
	// caller then falls back to a draw. Illegal inside a rendering scope:
	// the caller MUST have closed it (RenderScopeVK.End(cmd)) and MUST
	// invalidate its staged RT bindings afterwards (RCache.invalidate_RT()),
	// because the raw End bypasses RCache and a same-set set_RT_apply would
	// otherwise early-out and never reopen a scope.
	BOOL CopyColor(VkCommandBuffer cmd, VkImageView src_view, VkImageView dst_view);

	// What CopyColorToBuffer did.
	enum class BufferCopy : u8
	{
		Recorded,    // the copy is in the command buffer
		Unavailable, // unknown view, or no defined contents yet: nothing recorded, try again later
		Refused      // depth, multisampled, layered or a block outside the image: nothing recorded, will never copy
	};

	// Copies the w x h block at (x, y) of mip 0 of a plain single-sample colour target into the
	// start of `dst` (tightly packed rows, no row padding), for a host readback: ONE barrier from the
	// TRACKED layout to TRANSFER_SRC_OPTIMAL, one vkCmdCopyImageToBuffer, ONE barrier back to the
	// SAME layout the record held (the record is untouched, unlike CopyColor which rests in
	// SHADER_READ_ONLY_OPTIMAL). `dst` needs TRANSFER_DST usage and w * h * texel bytes of room;
	// ordering the buffer write against the host is the caller's. Same legality as CopyColor:
	// illegal inside a rendering scope, and the caller MUST invalidate its staged RT bindings
	// afterwards (r5_rt_close_scope does both).
	BufferCopy CopyColorToBuffer(VkCommandBuffer cmd, VkImageView view, VkBuffer dst, u32 x, u32 y, u32 w, u32 h);

	// Third layout, for a target a compute shader writes as a storage image:
	// GENERAL is the only layout VK_DESCRIPTOR_TYPE_STORAGE_IMAGE accepts, but
	// the graphics draw path (vkDraw.cpp:PrepareDrawVK) hardcodes
	// SHADER_READ_ONLY_OPTIMAL for every SAMPLED_IMAGE it pushes - so a UAV
	// target has to leave GENERAL the moment the dispatch that wrote it
	// returns, or the next draw that samples it is a layout mismatch. Legal
	// inside a rendering scope only if the caller already closed one - compute
	// dispatch itself requires no scope open at all (vkDraw.cpp:vk_submit_dispatch).
	// No-op for an image this registry did not create (writing == FALSE with
	// no prior GENERAL transition, or an image outside m_by_image).
	void TransitionForCompute(VkCommandBuffer cmd, VkImage image, BOOL writing);
	// Non-recording twin of TransitionForCompute for batching: writes the
	// barriers into `out` (room for 2: the MSAA resolve case) instead of
	// recording them, advances the tracked layout exactly as the recording
	// form does, and returns how many were written - 0 for a null or foreign
	// image or one already at the target layout. TransitionForCompute is a
	// thin wrapper over this, so the two cannot disagree. The caller must
	// record `out` before any later command depends on the new layout.
	u32 AppendTransitionForCompute(VkImage image, BOOL writing, VkImageMemoryBarrier2* out);

	void DestroyAll();

	// Frees retired targets whose last-use frame the timeline has passed.
	// Call once per frame from the same place TexturesVK.CollectGarbage()
	// runs (r5_stubs.cpp, right after vk_frame_begin) - mirrors that
	// method exactly, same reason: a queued/still-recording frame may still
	// reference a target Destroy() above just retired. force=TRUE (used at
	// level unload, r5_loader.cpp, right after an explicit
	// vkDeviceWaitIdle) frees unconditionally.
	void CollectGarbage(BOOL force = FALSE);

	// vk_stats memory attribution. Retired bytes are captured from VMA at
	// creation, then carried with the deferred record; no close-time VMA
	// allocation-info walk is needed.
	// Attribution-only census under m_guard. Live and retired bytes overlap
	// VMA heap usage; callers must not add them to VmaBudget pressure.
	void Stats(u32& live, u64& live_bytes, u32& retired, u64& retired_bytes) const;

	// Retirement snapshot for the reset-memory record. Same population and
	// single m_guard scope as Stats() above - live sums alloc_bytes+
	// resolve_alloc_bytes over m_records. retire_min/retire_max are the
	// smallest/largest Retired::timeline_value this call observed - the
	// timeline value each retiree becomes safe to free at, not a byte
	// size. Both are 0 when retired_count == 0; a caller MUST check
	// retired_count before treating 0 as a real timeline value.
	struct MemorySnapshot
	{
		u32 live_count = 0;
		u32 retired_count = 0;
		u64 live_bytes = 0;
		u64 retired_bytes = 0;
		u64 retire_min = 0;
		u64 retire_max = 0;
	};
	MemorySnapshot SnapshotMemory() const;

	// Bumped once per successful Create()/Create3D() insertion (never on
	// Destroy() - retirement does not shrink the population that mattered to
	// a census). A shadow-map bucket (ensure_spot_smap_size/
	// ensure_point_smap_size, r5_rendertarget.cpp) is created lazily the
	// FIRST time a light asks for a size this run has not seen yet, which can
	// happen minutes into a session - long after any load-time settle window
	// has already closed and a one-shot dump has already fired. Comparing
	// this value across two points in time is how a caller (vkDraw.cpp's RT
	// census trigger) detects "a new target appeared, the last dump is stale"
	// without walking m_records itself.
	u32 CreationGeneration() const;

	// One-shot per-target dump - see the definition (vkRenderTarget.cpp) for
	// the full contract. Walks the SAME m_records Stats() above sums, and
	// prices every image by BOTH its dimension-derived byte count (the exact
	// per-texel formula RecordBytes-style helpers elsewhere in this codebase
	// use) and its VMA-actual allocation size (Record::alloc_bytes,
	// vmaGetAllocationInfo at creation) - the two are different populations
	// for any depth/stencil target (see the definition's own comment on
	// VK_FORMAT_D32_SFLOAT_S8_UINT) and both are reported, labelled, rather
	// than one silently standing in for the other.
	//
	// One "VK RT census #i/n: ..." VkLog/DedicatedOnly line per LIVE target,
	// fixed order: name, WxH, VkFormat (numeric only - no symbolic VkFormat
	// table exists anywhere in this file, and none is invented here), mips
	// (always 1), layers, sample count, depth/stencil aspect flags,
	// dimension-derived bytes, VMA-actual bytes. Grouped into family
	// subtotals (sun cascade / rain / spot bucket / point bucket / G-buffer /
	// HDR-bloom / other - derived from the target's own registry NAME, never
	// a hardcoded size table), a cross-family stencil-aspect aggregate, and a
	// grand total of each population, so an operator diffs this dump's
	// totals directly against "VK memory attribution"'s own "RT %u live
	// %llu MB" figure with no arithmetic required.
	//
	// ONE-SHOT DIAGNOSTIC: builds a temporary xr_vector sized to the live
	// record count in order to sort and group it. Acceptable ONLY because the
	// call site (vkDraw.cpp) fires this at most once per settled population -
	// see that call site's own comment for the re-arm mechanism
	// CreationGeneration() above feeds. NEVER call this from a per-frame or
	// per-draw path.
	void DumpTargets();

private:
	struct Record
	{
		VkImage image = VK_NULL_HANDLE;
		//	The debug_name the creation call was made with - the registry
		//	NAME shared code knows the target by (an r2_RT_* constant or a
		//	"$user$..." literal, always what CRT::create's Name parameter
		//	forwards straight through, vkSH_RT.cpp). Docked once at creation
		//	so DumpTargets() can name and family-classify a target from its
		//	own record with no second lookup - a VkImageView handle alone
		//	cannot be traced back to which shadow bucket/G-buffer slot/chain
		//	stage it is.
		shared_str name;
		//	Equals view for a 2D colour target; a Create3D volume gets a 3D
		//	view of the same image, because its attachment view is 2D_ARRAY.
		//	A depth target gets a second,
		//	DEPTH-only view, because the attachment view's DEPTH|STENCIL aspect
		//	is illegal in a sampler descriptor. A multisampled target instead
		//	gets whatever view on resolve_image below is legal to sample -
		//	resolve_view itself for colour, a third depth-only view on
		//	resolve_image for depth (same DEPTH|STENCIL restriction, now on
		//	the resolve image instead of `image`).
		VkImageView sampled_view = VK_NULL_HANDLE;
		VmaAllocation alloc = VK_NULL_HANDLE;
		u64 alloc_bytes = 0;
		VkImageView view = VK_NULL_HANDLE;
		VkFormat format = VK_FORMAT_UNDEFINED;
		u32 width = 0, height = 0;
		BOOL depth = FALSE;
		//	Create()'s shadow_map argument; see there.
		BOOL shadow_map = FALSE;
		VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;

		//	Mip chain (Create()'s mip_levels). `mips` is the image's level
		//	count: 1 for every target without a chain, every Create3D volume and
		//	every resolve/multisample image. `layout` above is ONE value for the
		//	whole chain - barriers always span all `mips` levels. `mips_dirty`
		//	is only ever TRUE when mips > 1 (see MipsDirty). `can_blit` /
		//	`blit_linear` are the format's optimal-tiling BLIT_SRC+BLIT_DST
		//	support and whether it also filters linearly, probed once at
		//	creation for GenerateMips.
		u32 mips = 1;
		BOOL mips_dirty = FALSE;
		BOOL can_blit = FALSE;
		BOOL blit_linear = FALSE;

		//	Create3D only. `layers` is the volume's depth, which is exactly
		//	the layerCount its 2D_ARRAY attachment view covers, and
		//	`sampled_view_type` is VK_IMAGE_VIEW_TYPE_3D because
		//	`sampled_view` above is then a genuinely different view of the
		//	same image rather than an aspect variation of the attachment
		//	one. A 2D target keeps the defaults, so every query on such a
		//	target is unaffected by either field.
		u32 layers = 1;
		VkImageViewType sampled_view_type = VK_IMAGE_VIEW_TYPE_2D;

		//	MSAA. A target created with the default 1x sample count has
		//	samples == 1 and resolve_image == VK_NULL_HANDLE - Create() only
		//	populates the rest when a caller actually asks for more, which
		//	nothing does yet. `image` above is the multisample
		//	attachment image in that case; `resolve_image` is the paired
		//	single-sample image vkCmdEndRendering resolves into (via
		//	VkRenderingAttachmentInfo::resolveImageView), and is what every
		//	other query on this record (SampledViewOf, and the format/extent
		//	which are identical between the two) answers with once it exists.
		VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
		VkImage resolve_image = VK_NULL_HANDLE;
		//	Full-aspect attachment view on resolve_image - same role as
		//	`view` above, one level down. What resolveImageView binds.
		VkImageView resolve_view = VK_NULL_HANDLE;
		VmaAllocation resolve_alloc = VK_NULL_HANDLE;
		u64 resolve_alloc_bytes = 0;
		VkImageLayout resolve_layout = VK_IMAGE_LAYOUT_UNDEFINED;
	};

	// What Destroy() below needs to actually free later, captured out of a
	// Record before that Record is erased - the record itself cannot
	// survive in m_records/m_by_image (every query, SampledViewOf included,
	// must stop seeing a destroyed target immediately), but the GPU objects
	// underneath it must outlive the currently-recording frame.
	struct Retired
	{
		VkImage image = VK_NULL_HANDLE;
		VkImageView sampled_view = VK_NULL_HANDLE;
		VkImageView view = VK_NULL_HANDLE;
		VmaAllocation alloc = VK_NULL_HANDLE;
		u64 alloc_bytes = 0;
		VkImage resolve_image = VK_NULL_HANDLE;
		VkImageView resolve_view = VK_NULL_HANDLE;
		VmaAllocation resolve_alloc = VK_NULL_HANDLE;
		u64 resolve_alloc_bytes = 0;
		u64 timeline_value = 0; // safe to free once the timeline reaches this
		// ...and the upload timeline reaches this: the target's asynchronous
		// initial transition (InitialTransition, no host wait) was submitted
		// at or before it.
		u64 upload_value = 0;
	};

	// Actually issues vkDestroyImageView/vmaDestroyImage for one retired
	// entry - the one place both CollectGarbage() and DestroyAll() call
	// into, so the free logic exists exactly once.
	static void FreeRetired(Retired& r);

	// Claims a stale mip chain for regeneration: marks the target clean and
	// resting in SHADER_READ_ONLY_OPTIMAL, which is where the recorded blits
	// leave it. Returns an empty job when GenerateMips has nothing to do.
	VK_MipChainJob TakeDirtyMipChain(VkImageView view);

	// Appends this record's attachment<->shader-read barriers to `out` (0, 1,
	// or 2 for an MSAA target entering attachment layout: the multisample
	// image and its resolve companion) and advances the record's tracked
	// layouts to match. Caller holds m_guard and records the barriers.
	static u32 AppendTransition(Record& rec, BOOL to_attachment, VkImageMemoryBarrier2* out,
	                            BOOL discard_old = FALSE);

	// Puts a freshly created target into the shader-read resting layout, so it
	// is legal to sample before any phase has rendered into it. Takes the
	// image/format/layout explicitly rather than a Record so Create() can
	// point it at either `image` (the plain 1x path) or `resolve_image` (the
	// MSAA path) - the multisample image itself is never sampled and so
	// never runs through here; see Transition() in the .cpp for the same
	// split applied to the attachment<->shader-read barrier.
	//
	// `zero_first` additionally clears the image to (0,0,0,0) in the same
	// one-shot submit. Create3D needs it: a volume is sampled by passes that
	// run before the pass filling it, and D3D's 3D render targets start
	// cleared, so undefined contents there are visible garbage rather than
	// the fixed boundary condition a solver reads. A 2D target does not ask
	// for it - its contents are simply undefined at creation.
	//
	// `mips` is the image's level count; the barrier and the optional clear
	// cover every level, so the whole chain starts in the resting layout.
	static void InitialTransition(VkImage image, VkFormat format, VkImageLayout& out_layout,
	                             BOOL zero_first = FALSE, u32 mips = 1);

	xr_unordered_map<VkImageView, Record> m_records;
	xr_unordered_map<VkImage, VkImageView> m_by_image;
	xr_vector<Retired> m_retired;
	mutable xrCriticalSection m_guard;

	// Backs CreationGeneration() above. Touched only under m_guard, at the
	// exact two insertion points (Create()/Create3D()) that add a Record to
	// m_records - Destroy() deliberately does not touch it, since a census
	// re-arm only cares about NEW population an old dump could not have
	// seen, never about population that shrank.
	u32 m_creation_generation = 0;

	//	Teardown-ordering wait latch. R4's CRender::destroy() (r4.cpp)
	//	unconditionally xr_delete()s Target with no explicit wait, and R5's
	//	CRender::destroy() (r5.cpp) reproduces that exact order byte-for-byte -
	//	the teardown ordering contract R4 sets is "release in this textual
	//	sequence, nothing more". What R4 gets for free that VK does not: a
	//	D3D9 Release() only decrements a COM refcount, and the driver defers
	//	the actual GPU resource free until it independently knows no
	//	submitted work still touches it. vkDestroyImage has no such
	//	deferral - VUID-vkDestroyImage-image-01000 fires the instant a
	//	destroy races a still-in-flight command buffer, and
	//	CRenderTarget::~CRenderTarget() (r5_rendertarget.h) runs Destroy()
	//	while CRender::destroy() is unwinding, BEFORE
	//	CRenderDeviceRenderR5::OnDeviceDestroy's own vkDeviceWaitIdle
	//	(r5_stubs.cpp) - that wait exists, it is just too late for this call
	//	chain. Reordering the engine-level destroy sequence would itself be
	//	the R4 divergence this must avoid, so the wait is reproduced here.
	//
	//	Destroy() issues no immediate vkDestroyImage, so this latch does not
	//	gate a Destroy() racing a still-recording frame - retirement is what
	//	covers that. What this latch covers is the teardown-ordering race
	//	against SUBMITTED queue work, which the timeline semaphore alone does
	//	not cover for a target created and destroyed in the same run without
	//	ever going through a full frame (nothing bumped the timeline for it to
	//	wait on). CollectGarbage(force=TRUE) and DestroyAll() below check it,
	//	latched: the FIRST of either since the last Create() blocks for the
	//	device to go idle, every subsequent one in the same teardown batch is a
	//	free no-op.
	bool m_idle_pending = true;
};

extern VK_RenderTargets RenderTargetsVK;

// ---------------------------------------------------------------------------
// The one open rendering scope. The frame loop opens a swapchain scope at
// BeginFrame; u_setrt replaces it and EndFrame closes whatever is current.
// ---------------------------------------------------------------------------
class VK_RenderScope
{
public:
	// Ends the open scope (if any), transitions the outgoing targets to
	// shader-read and the incoming ones to attachment, then opens the new
	// scope. Passing all-null closes the scope and leaves none open.
	//
	// `layers` is how many layers of the bound attachments this scope renders
	// into - the depth of a Create3D volume whose slices a geometry shader
	// routes with SV_RenderTargetArrayIndex, and 1 for every ordinary 2D
	// target. It is clamped to what the bound views actually cover
	// (VUID-VkRenderingInfo-viewMask-10859) and takes part in the
	// same-attachment-set early-out below, so changing ONLY the layer count
	// still restarts the scope.
	void Set(VkCommandBuffer cmd, VkImageView const rt[4], VkImageView zb, u32 width, u32 height,
	         u32 layers = 1);

	// The frame's default single-attachment scope: either the acquired
	// swapchain image (frame loop presentation mode) or the registered
	// offscreen final-frame target (VK_FrameLoop's suppressed mode) - both
	// go through the SAME path rather than a WSI branch per consumer, since
	// VK_RenderTargets::Transition()/FormatOf()/ExtentOf() already no-op/
	// fall back correctly for an unregistered (swapchain) view. Goes through
	// here rather than a bare vkCmdBeginRendering in the frame loop so that a
	// later u_setrt can End() it - two owners of the scope would nest, which
	// is invalid.
	void SetFrameTarget(VkCommandBuffer cmd, VkImageView view, VkExtent2D extent,
	                    float r, float g, float b, BOOL clear = TRUE);

	void End(VkCommandBuffer cmd);

	// Makes the next Set open its COLOUR attachments with a clear load op
	// instead of LOAD. One-shot: the scene phase asks for it once a frame, and a
	// scope switch inside that phase must not wipe what the phase already drew.
	// The colour is normally black; a non-zero one is a diagnostic, so that
	// "the pass wrote nothing" can be told from "the pass wrote black".
	//
	// Depth is NOT cleared by this - ask for that explicitly below. A shared
	// flag would mean a phase wanting a colour clear silently discards the
	// depth buffer along with it.
	// `who` names the call site arming the latch: m_clear_armed_by and the
	// stale-latch counting below need it, and a caller that forgets to update
	// its call site fails to compile instead of silently mis-attributing a
	// leaked clear. Every caller passes a short literal describing its phase,
	// e.g. "scene begin".
	void ClearNextOpen(LPCSTR who, float v = 0.f)
	{
		//	Stale-latch leak path: a second arm over a still-unconsumed one
		//	silently discards the first arm's colour and its intended
		//	consumer. Counted, not fixed.
		if (m_clear_next)
			++m_stale_clear_latches;
		m_clear_next = TRUE;
		m_clear_armed_by = who;
		m_clear_value[0] = m_clear_value[1] = m_clear_value[2] = m_clear_value[3] = v;
	}

	//	Per-channel form. Exists because R4's distortion-mask clear is
	//	{127/255, 127/255, 0, 127/255} - blue MUST be 0 or the haze term in
	//	combine_2 (mask.z) lerps the whole frame toward bloom; the broadcast
	//	overload above cannot express that.
	void ClearNextOpen(LPCSTR who, float r, float g, float b, float a)
	{
		if (m_clear_next)
			++m_stale_clear_latches;
		m_clear_next = TRUE;
		m_clear_armed_by = who;
		m_clear_value[0] = r;
		m_clear_value[1] = g;
		m_clear_value[2] = b;
		m_clear_value[3] = a;
	}

	// Per-slot colour clear override for the next Set(), for a caller whose
	// single scope open must CLEAR some colour slots and LOAD others - the
	// uniform latch above cannot express that split within one open. Depth is
	// untouched - ClearDepthNextOpen still governs it separately, same as it
	// does alongside the uniform latch.
	// One-shot like ClearNextOpen, consumed (or counted stale) by the next
	// Set(). Also forces that Set() past its same-attachment early-out (see
	// Set(), this header) - a caller reaching for a per-slot mask needs its
	// clear guaranteed, and the uniform-latch callers only get that guarantee
	// for free because their forced-open call historically bound a
	// distinctive intermediate attachment set that could never already be
	// open; a per-slot caller has no such guarantee from its final set alone.
	// `mask` bit i set = slot i clears to (0,0,0,0) if bound; clear bit = LOAD.
	void ClearColorSlotsNextOpen(LPCSTR who, u32 mask)
	{
		if (m_clear_next || m_use_color_mask)
			++m_stale_clear_latches;
		m_use_color_mask = TRUE;
		m_color_clear_mask = mask;
		m_clear_armed_by = who;
		m_clear_value[0] = m_clear_value[1] = m_clear_value[2] = m_clear_value[3] = 0.f;
	}

	// Depth-only counterpart, for a phase that genuinely wants the depth buffer
	// reset at scope open. Separate because the overwhelming majority of phases
	// want their colour target cleared and the scene depth left alone.
	// `value` is the depth the next open clears to; 1.0 (the default) is what every phase wants but
	// the shader bus hidden-object depth, which starts at 0 ("the near plane elsewhere"). One-shot,
	// consumed and reset to 1.0 with the clear itself.
	void ClearDepthNextOpen(LPCSTR who, float value = 1.f)
	{
		m_clear_depth_next = TRUE;
		m_clear_depth_value = value;
		m_clear_armed_by = who;
	}

	BOOL IsOpen() const { return m_open; }

	//	-dxdebug accounting: how many times a COLOUR clear has actually been
	//	consumed by a scope open, and which view took the last one. A clear is
	//	armed by name but consumed by whichever scope opens next, so "who armed
	//	it" and "who received it" can differ - that mismatch is the shape of
	//	every latch bug this file has produced. Counting the consumption is the
	//	only way to see it from outside; the arm site alone never shows it.
	u32 ColorClearOpens() const { return m_color_clear_opens; }
	VkImageView LastColorClearView() const { return m_last_color_clear_view; }

	//	Which view slot i is currently rendering into. A draw goes wherever the
	//	scope is bound at the moment it opens, which is not necessarily what the
	//	caller last staged - so "the draw was issued" and "the draw landed in the
	//	target the caller meant" are different facts, and only this one answers
	//	the second.
	VkImageView ColorView(u32 i) const { return (i < 4) ? m_rt[i] : VK_NULL_HANDLE; }

	// What the PSO key needs: the formats the current scope was begun with.
	u32 ColorCount() const { return m_color_count; }
	VkFormat ColorFormat(u32 i) const { return (i < 4) ? m_color_formats[i] : VK_FORMAT_UNDEFINED; }
	VkFormat DepthFormat() const { return m_depth_format; }
	// The open (or last open) scope's depth attachment view, VK_NULL_HANDLE for none.
	VkImageView DepthView() const { return m_zb; }
	// Depth/stencil clear provenance for the -vkdebug occlusion flip report
	// (CRender::occq_apply_harvest): whether the CURRENT scope opened with a
	// CLEAR depth load op (stencil shares the depth attachment's load op, except
	// for a shadow map), and the last scope open that cleared depth - the engine
	// frame, the opens counter (Opens() - LastDepthClearOpens() = scope opens
	// since, all of which LOADed), the view cleared and ClearArmedBy() as it
	// stood then (a later ClearNextOpen can have renamed the armer, so read it as
	// "who armed last", not a proof of who armed depth). Plain stores at scope
	// open; nothing reads them in a normal run.
	BOOL OpenedWithDepthClear() const { return m_open_depth_clear; }
	u32 LastDepthClearFrame() const { return m_last_depth_clear_frame; }
	u32 LastDepthClearOpens() const { return m_last_depth_clear_opens; }
	VkImageView LastDepthClearView() const { return m_last_depth_clear_view; }
	LPCSTR LastDepthClearWho() const { return m_last_depth_clear_who; }
	// TRUE when the scope's depth attachment carries a stencil plane that holds
	// defined contents: false for none, for depth-only formats such as a
	// D32_SFLOAT shadow map, and for a shadow map on the D32_SFLOAT_S8_UINT
	// fallback, whose stencil opens DONT_CARE and must never be tested.
	BOOL DepthHasStencil() const;
	VkExtent2D Extent() const { return m_extent; }

	// The sample count every attachment in the current
	// scope actually carries (Vulkan requires them uniform within one scope,
	// so the first bound attachment's count speaks for all of them), read from
	// the registry (TransitionScope's ScopeAttachment::samples, after Create()'s
	// probe/degrade) at Set() time. vkDraw.cpp
	// bakes this into VK_PipelineKey::samples instead of a hardcoded 1x, so a
	// pipeline's rasterizationSamples always matches what it will actually
	// render into. VK_SAMPLE_COUNT_1_BIT for every scope today, since nothing
	// yet creates a target with more.
	VkSampleCountFlagBits Samples() const { return m_samples; }

	// Reopens the same attachment set after an explicit End - used by the
	// frame loop when it needs a barrier mid-frame.
	//
	// m_label_open is DROPPED here, not closed - deliberately, and it takes
	// no VkCommandBuffer for that reason. Two independent facts make the
	// drop the only correct action. The caller reaches this after
	// vkDeviceWaitIdle and then tears down every frame slot's command buffer
	// (RecreateSwapchainBracket), and even if it did not, the ONLY route
	// back to a submit is VK_FrameLoop::BeginFrame, whose first recording
	// act is vkResetCommandPool - so the vkCmdBeginDebugUtilsLabelEXT this
	// flag stands for is discarded and never submitted. Recording the
	// matching end into the fresh buffer would therefore be an end with no
	// begin, which is what VUID-vkCmdEndDebugUtilsLabelEXT-commandBuffer-
	// 01912 forbids.
	void Invalidate()
	{
		m_open = FALSE;
		++m_generation;
		m_pass_row_at_open = nullptr;
		m_label_open = FALSE;
	}

	// Bumped every time a scope opens or closes. The draw path memoises what it
	// last recorded into the command buffer (vkDraw.cpp:VK_DrawStateCache) and
	// throws that memo away when this changes, so a scope switch made anywhere -
	// including the End+SetFrameTarget pair r5_rendertarget.cpp drives for the PDA
	// - re-records everything without that file knowing the memo exists.
	u32 Generation() const { return m_generation; }

	// Total scope opens this run - bumped at both
	// vkCmdBeginRendering sites (Set and SetFrameTarget). Never reset.
	u32 Opens() const { return m_opens; }

	// A ClearNextOpen/ClearDepthNextOpen latch that was still armed when the
	// scope closed or re-opened without ever being consumed by a scope open -
	// counted at exactly the three stale-latch leak paths marked in Set(),
	// SetFrameTarget() and ClearNextOpen(). Counting only: none of those three
	// change the control flow that leaks them. Never reset.
	u32 StaleClearLatches() const { return m_stale_clear_latches; }

	// Which phase last armed ClearNextOpen/ClearDepthNextOpen - the "who" the
	// stale-latch counters above attribute a leak to, and the fallback pass
	// name for the per-pass ring/CPU accounting below when a phase never
	// calls SetPassName directly.
	LPCSTR ClearArmedBy() const { return m_clear_armed_by; }

	// Names the pass about to open a scope, for the per-pass ring-bytes/
	// CPU-time table below. Optional: most call sites already pass a name to
	// ClearNextOpen/ClearDepthNextOpen, so End() falls back to
	// m_clear_armed_by when a pass never calls this.
	void SetPassName(LPCSTR name) { m_pass_name = name; }

	// The identity of the pass currently running, for a draw/dispatch-time
	// diagnostic that has to attribute a fault to one.
	//
	// m_pass_name is live whenever it is non-null: End() nulls it at every
	// scope close, so a non-null value outside a scope can only have been set
	// by the phase now running. m_clear_armed_by is NOT - nothing ever clears
	// it - so it may only speak for a scope that is actually open, where it is
	// the same fallback the per-pass cost table interns and the two therefore
	// name a pass identically. Outside an open scope it is last frame's
	// leftover, and a compute dispatch reaches this having just closed the
	// graphics scope it interrupted (vkDraw.cpp: vk_submit_dispatch must end
	// the scope before vkCmdDispatch), so honouring it there would label every
	// compute fault with the wrong pass. Null means "no live identity" and the
	// diagnostic says so rather than guessing.
	LPCSTR PassName() const { return m_pass_name ? m_pass_name : (m_open ? m_clear_armed_by : nullptr); }

	// Coarse per-pass ring-bytes + CPU-time accounting - a "who's expensive"
	// breakdown, not a full per-pass cost model.
	// ponytail: fixed 128-entry table, first-come-first-served row assignment,
	// reached through a fixed 256-bucket open-addressed name index (see
	// k_pass_bucket_count below) so a bigger table does not lengthen the scan.
	// A pass past the 128th is silently uncounted here (its draws still count
	// everywhere else), and PassRowSaturations() reports it if that happens.
	struct PassCost
	{
		LPCSTR name = nullptr;
		u64 ring_bytes = 0;
		u64 cpu_ticks = 0;
		u32 opens = 0;

		// PassAttribution: window-delta draw-call count and vertex/primitive
		// count this pass's scope submitted (P4 parity: "VK 3321 vs DX 2976
		// DIPs" needed a per-pass owner). Same snapshot-at-open/delta-at-close
		// mechanism as ring_bytes/cpu_ticks above: DrawStatsVK.draws/
		// draw_verts/draw_polys are already monotonic, incremented once per
		// successful vk_submit_draw (vkDraw.cpp), so no per-draw pass-row
		// lookup is added here - the delta is taken once per scope close,
		// same cost shape as everything else in this row.
		u32 draws = 0;
		u64 verts = 0;
		u64 polys = 0;

		// Where in the ring slice this pass's scope opened - the
		// entry cursor, not the delta ring_bytes already carries. Distinguishes
		// "this pass is expensive" (ring_bytes) from "this pass ran late in an
		// already-full slice" (entry_cursor_last/_max), which ring_bytes alone
		// cannot tell apart.
		u64 entry_cursor_last = 0;
		u64 entry_cursor_max = 0;

		// How many times a renderer-side budget walk named this pass
		// in NoteBudgetDrop, and the allowance it was breaking against, so the
		// report can say which pass dropped draws and why, not just that some
		// pass somewhere did.
		u32 budget_breaks = 0;
		VkDeviceSize allowance_last = 0;

		// GPU phase timestamps, same row as the CPU fields above -
		// this pass's Set/SetFrameTarget open and End close write a begin/end
		// timestamp pair keyed by this row's index (VK_HW::GpuTimestamp*),
		// and a completed read adds its masked, converted, sanity-checked
		// delta here. gpu_samples == 0 means this pass never got a valid GPU
		// read (timestamps unsupported, the pass never ran, or every attempt
		// this run hit VK_NOT_READY/the sanity ceiling) - the report must
		// treat that as ABSENT, not as a zero-cost pass.
		//
		// FIRST SCOPE PER FRAME ONLY: gpu_begin_written (vkHW.h) is a single
		// bit per phase index, cleared once at BeginFrame, so a phase whose
		// named scope opens more than once a frame (cascades, per-light
		// passes) only ever times its first open - opens can run well ahead
		// of gpu_samples. Reported as "gpu1st" beside opens (vkDraw.cpp), not
		// as a total. Per-logical-phase query pairs would close that gap;
		// not implemented.
		double gpu_ms_total = 0.0;
		u32 gpu_samples = 0;
	};
	//	vk_stats PassCost baselines: the CPU-side row count.
	//	NOT equal to k_max_gpu_phases (vkHW.h) - it is asserted >= it
	//	below, and only the FIRST k_max_gpu_phases rows can ever carry GPU
	//	timing (see the first-32 contract on NoteGpuPhaseTime).
	//
	//	32 saturated: 19 distinct scope names on a vanilla-parity session,
	//	27 with all 8 VK_SpotSmapSlotName spot rows, and 98 (census: 103)
	//	once the SSFX sub-pass names are in play - past 32 those names were
	//	dropped entirely, so the window was reported INVALID rather than
	//	reporting them. 128 retains all of them at the load factor the bucket
	//	index below needs (<= 0.5).
	//
	//	The old note here said a bigger array widens FindOrCreatePassCost's
	//	linear xr_strcmp scan against 327,984 scope-opens/second, and that the
	//	correct fix would be interning/hashing the name. That is what this now
	//	is: FindOrCreatePassCost (vkRenderTarget.cpp) hashes the name once and
	//	probes k_pass_bucket_count buckets, comparing a u32 hash before any
	//	xr_strcmp, so lookup cost is O(name length + probes) and independent
	//	of k_pass_table_size. The scope-open path resolves the row ONCE and
	//	caches it (m_pass_row_at_open), so End()/NotePassCost reuse it instead
	//	of interning the same name two more times.
	static constexpr u32 k_pass_table_size = 128;

	//	Open-addressed (linear-probe) name index over m_pass_costs: power of
	//	two so the probe wraps with a mask, and >= 2 * k_pass_table_size so
	//	the table never exceeds a 0.5 load factor - which both bounds the
	//	probe run and guarantees an empty bucket always exists, so the probe
	//	loop terminates without a full-table walk. Fixed storage, no
	//	allocation, no lock, never rehashed, never reset.
	static constexpr u32 k_pass_bucket_count = 256;
	static_assert(0 == (k_pass_bucket_count & (k_pass_bucket_count - 1)),
	              "k_pass_bucket_count must be a power of two: the probe wraps with a mask");
	static_assert(k_pass_bucket_count >= 2 * k_pass_table_size,
	              "load factor must stay <= 0.5 so linear probing stays bounded and always finds a free bucket");

	const PassCost* PassCosts() const { return m_pass_costs; }

	// vk_stats PassCost baselines: lifetime saturation count -
	// bumped by FindOrCreatePassCost every time a name that has no row yet
	// arrives with all k_pass_table_size rows already claimed. Never reset;
	// vkDraw.cpp baselines it like every other monotonic counter.
	// Render-thread-only, same as PassCosts() above - no lock, no allocation.
	u64 PassRowSaturations() const { return m_pass_row_saturations; }

	// How many of the k_pass_table_size rows are currently claimed. Rows are
	// handed out densely from 0 by FindOrCreatePassCost and never released,
	// so this is exactly the count of rows with name != nullptr - no walk, no
	// lock, no allocation.
	u32 PassRowsClaimed() const { return m_pass_rows_used; }

	// Routes one completed GPU timestamp pair's delta (already masked to
	// timestampValidBits, wrapped, converted via timestampPeriod and
	// sanity-ceiling-checked by VK_HW::GpuTimestampReadSlot) into the
	// PassCost row at `phase_index` - the same row index the scope-open write
	// used, and the same table the per-pass report reads. Called from
	// VK_HW, which owns the query pool and cannot see FindOrCreatePassCost.
	//
	// FIRST-32 CONTRACT: the query pool is sized for k_max_gpu_phases (32)
	// pairs per frame slot, while the CPU table holds k_pass_table_size (128)
	// rows. VK_HW::GpuTimestampBegin/End already reject any phase_index >=
	// k_max_gpu_phases, so rows 32..127 simply never get a begin/end pair
	// written - they report CPU ticks, ring bytes, entry cursor, draw counts
	// and budget breaks with gpu_samples == 0, which the report must read as
	// ABSENT (not as a zero-cost pass), exactly as it already must for a pass
	// whose reads all failed. Which names land in the first 32 rows is
	// first-come-first-served across the run, i.e. roughly frame-one open
	// order.
	void NoteGpuPhaseTime(u32 phase_index, double ms);

	// Routes renderer-side budget breaks into the PassCost row named `name`,
	// using the same first-come-first-served table as the
	// scope-open path - a budget break can arrive for a pass that has not
	// opened a scope yet this frame, so this can create a row the scope path
	// has not. This is the one interning lookup that is NOT served by the
	// scope-open cache: it has no open scope to read the cache from.
	void NoteBudgetBreak(LPCSTR name, VkDeviceSize allowance, VkDeviceSize cursor_at_break);

private:
	// Interns `name` into the bucket index above, claiming the next free row
	// on first sight. Returns nullptr only when every row is claimed and
	// `name` is new (saturation, counted). Hashes the name once, then probes;
	// a bucket only costs an xr_strcmp when its stored hash matches, and
	// pointer-equal names (every call site passes a string literal or a
	// VK_SpotSmapSlotName static) skip the strcmp entirely.
	PassCost* FindOrCreatePassCost(LPCSTR name);

	// FNV-1a over the name bytes. The only part of a lookup that scales with
	// anything, and it scales with name length (~20 chars), not table size.
	static u32 PassNameHash(LPCSTR name)
	{
		u32 h = 2166136261u;
		for (const char* p = name; *p; ++p)
			h = (h ^ u32(u8(*p))) * 16777619u;
		return h;
	}

	// Resolves the opening scope's pass row exactly once (SetPassName's
	// override, else the clear-armer's name), caches it for End()/
	// NotePassCost, and opens its GPU timestamp span. Clears the cache on
	// every path that does not produce a row - no name, or a saturated
	// table - so End() can never attribute this scope to a stale row.
	void BeginPassRow(VkCommandBuffer cmd);

	VkImageView m_rt[4] = {};
	VkImageView m_zb = VK_NULL_HANDLE;
	VkFormat m_color_formats[4] = {};
	VkFormat m_depth_format = VK_FORMAT_UNDEFINED;
	//	TRUE while the open scope's depth target is a shadow map: its stencil
	//	plane (present only on the D32_SFLOAT_S8_UINT fallback) opens
	//	DONT_CARE, so nothing may stencil-test against it - see DepthHasStencil.
	BOOL m_depth_shadow_map = FALSE;
	VkSampleCountFlagBits m_samples = VK_SAMPLE_COUNT_1_BIT;
	u32 m_color_count = 0;
	VkExtent2D m_extent{};
	//	The layer count the currently open scope was begun with, after Set's
	//	clamp - part of the same-attachment-set identity, so a caller that
	//	rebinds the same targets with a different layer count still gets a
	//	scope restart. 1 for every scope a 2D-only pass opens.
	u32 m_layers = 1;
	BOOL m_open = FALSE;
	// TRUE exactly while a vkCmdBeginDebugUtilsLabelEXT region recorded at
	// this scope's open is still unclosed. Separate from m_open because the
	// region only exists when VK_EXT_debug_utils resolved, and because its
	// close must never be re-gated on availability - an unbalanced region is
	// a validation error of its own.
	BOOL m_label_open = FALSE;
	BOOL m_clear_next = FALSE;
	u32 m_color_clear_opens = 0;
	VkImageView m_last_color_clear_view = VK_NULL_HANDLE;
	BOOL m_clear_depth_next = FALSE;
	float m_clear_depth_value = 1.f;
	BOOL m_open_depth_clear = FALSE;
	u32 m_last_depth_clear_frame = 0;
	u32 m_last_depth_clear_opens = 0;
	VkImageView m_last_depth_clear_view = VK_NULL_HANDLE;
	LPCSTR m_last_depth_clear_who = nullptr;
	BOOL m_use_color_mask = FALSE;
	u32 m_color_clear_mask = 0;
	u32 m_generation = 0;
	float m_clear_value[4] = {};

	u32 m_opens = 0;
	u32 m_stale_clear_latches = 0;
	LPCSTR m_clear_armed_by = nullptr;

	LPCSTR m_pass_name = nullptr;
	u64 m_ring_at_open = 0;
	u64 m_qpc_at_open = 0;
	u32 m_draws_at_open = 0;
	u64 m_verts_at_open = 0;
	u64 m_polys_at_open = 0;
	PassCost m_pass_costs[k_pass_table_size];

	// Bucket -> row index, empty when row == k_pass_row_none. `hash` is the
	// full 32-bit hash of that row's name, kept so a probe rejects a
	// non-matching bucket on a u32 compare instead of an xr_strcmp.
	static constexpr u32 k_pass_row_none = 0xFFFFFFFFu;
	struct PassBucket
	{
		u32 hash = 0;
		u32 row = k_pass_row_none;
	};
	PassBucket m_pass_buckets[k_pass_bucket_count];
	u32 m_pass_rows_used = 0;
	u64 m_pass_row_saturations = 0;

	// The row the currently open scope was resolved to at open time, or
	// nullptr if this scope has no name (or the table saturated). One
	// interning lookup per opened scope: the GPU begin, the GPU end and the
	// CPU accounting all read this instead of re-interning the name.
	PassCost* m_pass_row_at_open = nullptr;

	void NotePassCost(PassCost* e, u64 ring_bytes, u64 cpu_ticks, u64 entry_cursor, u32 draws, u64 verts, u64 polys);
};

extern VK_RenderScope RenderScopeVK;

// The shadowed-spot depth pass arms ONE literal scope name ("spot smap
// begin", r5_rendertarget.cpp's phase_spot_smap_begin) for every light that
// wins a slot this frame - so PassCost's gpu1st limit above (FIRST SCOPE PER
// FRAME ONLY) means only the FIRST shadowed spot in a frame ever gets a real
// GPU number; the 2nd/3rd slot's opens keep climbing while gpu_samples stays
// pinned to whatever the 1st slot read. This gives each spot-smap census row
// (r5_rendertarget.cpp's fixed R5_SPOT_SMAP_CENSUS_ROWS=8 diagnostic table -
// a diagnostics bound only, NOT a rendering cap: shadowing itself is
// uncapped) its own literal name, so each gets its own PassCost row and its
// own gpu_begin_written bit. The caller (r5_rendertarget.cpp's
// phase_accumulate, the one site that knows a light's slot ordinal) calls
// RenderScopeVK.SetPassName(VK_SpotSmapSlotName(slot)) before opening it;
// the note above explains why that override is picked up at the scope's
// next open. Table is fixed at 8 so it does not need r5.h; a slot past 8
// falls back to the shared name, which just re-creates the gpu1st
// undercount for that slot alone rather than for the whole pass.
LPCSTR VK_SpotSmapSlotName(u32 slot0based);

// The GPU query pool is sized off k_max_gpu_phases (vkHW.h) rather
// than reaching into VK_RenderScope, so the relationship between the two has
// to be asserted here instead of sharing one definition. They are NOT equal:
// the CPU table is deliberately larger (128 vs 32) so no pass name is ever
// dropped, and the GPU table covers only the FIRST k_max_gpu_phases rows -
// see the first-32 contract on VK_RenderScope::NoteGpuPhaseTime. CPU rows
// must never be FEWER than GPU phases, or VK_HW could write a begin/end pair
// for a phase index with no CPU row to report it.
static_assert(VK_RenderScope::k_pass_table_size >= k_max_gpu_phases,
              "PERF-04 keys GPU timestamps by PassCost row index; the CPU table must cover every GPU phase index");
