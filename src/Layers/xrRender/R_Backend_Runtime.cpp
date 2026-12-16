#include "stdafx.h"
#pragma hdrstop

#pragma warning(push)
#pragma warning(disable:4995)
#include <d3dx9.h>
#pragma warning(pop)

#include "../../xrCDB/frustum.h"

//	_BitScanForward64, for set_Textures' stale-slot walks.
#include <intrin.h>

//	Defined in xrRender_console.cpp beside the r__tex_lod command it extends.
//	Declared at file scope deliberately: the census below lives in an
//	anonymous namespace, where a block-scope `extern` would acquire internal
//	linkage and fail to resolve (C7631).
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
extern char r__tex_lod_watch[];
#endif

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
//	DEV - the resource manager tex_obs_flush re-resolves observed names
//	through (dxRenderDeviceRender.h: r5_resources() on VK, Resources on DX).
#include "dxRenderDeviceRender.h"
#include "RenderDebug.h"
#if defined(USE_DX10) || defined(USE_DX11)
#include "../xrRenderDX10/StateManager/dx10StateManager.h"
#include "../xrRenderDX10/StateManager/dx10ShaderResourceStateCache.h"
#endif
#if defined(USE_VK)
//	The engine resource-index encoding set_Textures routes storage-image binds
//	by; the VK layer owns it because reflection is what produces those indices.
#include "../xrRenderVK/vkConstantTable.h"
//	The automatic paired-texture census below (tex_obs_flush) reads these
//	read-only: r5_vk_residency_snapshot (vkResidency.h) for
//	the mip-skip/residency tail, TexturesVK::Shape/ImageBytes (vkTexture.h)
//	for the resident image's own extent/mip count/format and byte size.
//	vkHW.h/vkResidency.cpp/vkSH_Texture.cpp are never touched by this file.
#include "../xrRenderVK/vkResidency.h"
#include "../xrRenderVK/vkTexture.h"
#endif
#endif	USE_DX10

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
#if defined(USE_VK)
//	Same forward-decl convention xrRender_console.cpp's r__tex_lod uses for
//	this: defined per backend (dx10Texture.cpp / vkSH_Texture.cpp), no
//	shared header to hang it on. Used ONLY for the emitted rows below (see
//	tex_obs_flush's emit loop) - never per candidate, never per draw. DX
//	needs no such call here at all: CTexture::src_lod_* (SH_Texture.h) is
//	handed back by texture_load itself (dx10Texture.cpp) out of the SAME
//	D3DX*_IMAGE_INFO it already parses to create the surface - free, on
//	every load, unconditionally; never a second file open.
BOOL renderer_texture_source_info(LPCSTR name, u32& out_width, u32& out_height, u32& out_mips,
                                  u32& out_format, BOOL& out_format_known);
#endif

//	---------------------------------------------------------------------
//	Automatic paired R4/R5 "worst bound textures" census.
//
//	set_Textures below records identity/stage/slot/bind-count evidence for
//	every texture it actually (re)binds into fixed-capacity storage - no
//	allocation, no lock, no string work, no log call, gated on a single flag
//	test per set_Textures invocation (tex_obs_active), so a normal run pays
//	nothing beyond that test. OnFrameEnd flushes the window at ~1 Hz, gated
//	the same way every other periodic renderer diagnostic in this directory
//	is (-dxdebug; see dxRainRender.cpp's rain_throttled and
//	dxRenderDeviceRender.cpp's per-frame census for the identical pattern).
//
//	R4 ranks its whole candidate pool from CTexture::src_lod_* (SH_Texture.h)
//	- genuinely free: texture_load (dx10Texture.cpp) hands these back out of
//	the header it already parsed to create the surface, unconditionally on
//	every load, never gated, never a second file open.
//
//	R5 ranks its whole pool from r5_vk_residency_snapshot (vkResidency.h) -
//	a guarded struct read, FILE-FREE for any texture that has completed a
//	normal DDS load: r5_vk_residency_note_normal_load (vkResidency.h) is
//	called from CTexture::Load's DDS success path on EVERY such load,
//	unconditionally, and fills original_mips from that SAME already-open
//	load (vkSH_Texture.cpp) - exactly the DX pattern above. The one
//	remaining case is a texture this census observes bound to its FALLBACK
//	view while still mid-load (Shape() resolves the fallback, so has_surface
//	is true, but original_mips is still the zero sentinel): the snapshot's
//	own refresh_resident_state (vkResidency.cpp) then does one lazy DDS
//	header peek to seed it - cached on the CTexture forever after, so at
//	most once per texture, ever, and self-limiting (the window closes the
//	moment that texture's real load lands). This is not a new risk this
//	census introduces: r__tex_lod (this file's own paired command, above)
//	already exercises the identical lazy peek on any operator query;
//	scanning a bounded (kTexObsCapacity) window of textures actually seen
//	bound, once a second, only while an operator has -dxdebug on, stays in
//	the same cost class as that existing, accepted path.
//
//	renderer_texture_source_info (a real file open, R5's SOURCE fields only
//	- R4 needs no call at all, see above) runs ONLY inside the emit loop
//	below, ONLY for the rows actually emitted - at most 8 calls per flush,
//	never per candidate, never per draw.
//
//	Every base field is spelled identically on R4 and R5, same order, same
//	units, mirroring r__tex_lod's own record above; the residency/demand/
//	bytes tail is R5-only and reads "n/a" on DX, same convention as that
//	command for the same reason (SH_Texture.h: RES-01 bookkeeping is
//	USE_VK-only). Logical names are exactly what r__tex_lod accepts, so an
//	operator reading this automatic log can paste a name straight into a
//	follow-up manual query.
namespace
{
	enum { kTexObsCapacity = 128 };

	//	Mirrors set_Textures' own branches one-to-one. uav_stage is
	//	meaningful only when stage == ObsUav (VK storage images are a
	//	resource class - and stage window - of their own; see set_Textures'
	//	own comment on textures_uav).
	enum EObsStage : u8 { ObsPS, ObsVS, ObsGS, ObsHS, ObsDS, ObsCS, ObsUav };

	LPCSTR obs_stage_name(EObsStage stage, u8 uav_stage)
	{
		switch (stage)
		{
		case ObsPS: return "ps";
		case ObsVS: return "vs";
		case ObsGS: return "gs";
		case ObsHS: return "hs";
		case ObsDS: return "ds";
		case ObsCS: return "cs";
		case ObsUav:
			switch (uav_stage)
			{
			case 0: return "uav_ps";
			case 1: return "uav_vs";
			case 2: return "uav_gs";
			case 3: return "uav_hs";
			case 4: return "uav_ds";
			case 5: return "uav_cs";
			default: return "uav";
			}
		}
		return "?";
	}

	//	One distinct bound texture this window. Keyed on `name` - the
	//	texture's own interned cName (xrstring.h's str_container pools
	//	identical content behind one shared_str value, so two CTexture
	//	objects that share a logical name compare equal here by pointer). A
	//	shared_str, not the raw CTexture* or its c_str(): this table outlives
	//	the frame it observed by up to the flush throttle (~1 s), and a level
	//	change destroys textures inside that window. A raw pointer then
	//	dereferenced at flush read a freed object - CRT invalid_parameter in
	//	r5_vk_residency_snapshot's strcpy of cName (crash on map change,
	//	2026-09-05, -dxdebug only because the lane is gated). The shared_str
	//	keeps the NAME alive; the object is re-resolved through the resource
	//	manager at flush and a name that no longer resolves is skipped.
	struct STexObs
	{
		shared_str name;
		u32 bind_count;
		u32 slot;
		EObsStage stage;
		u8 uav_stage;
	};

	STexObs s_tex_obs[kTexObsCapacity];
	u32 s_tex_obs_count = 0;
	u32 s_tex_obs_binds = 0;
	//	Dropped OBSERVATIONS once the table above is full - not a distinct-
	//	texture count (a single over-budget stage rebinding the same
	//	texture on every draw would need unbounded storage to dedup exactly
	//	against a full table, which defeats the point of a fixed-capacity
	//	table). Saturates instead of wrapping: bounded in the ONE sense that
	//	actually matters here - fixed memory, a single counter, no growth -
	//	same as every other field in this struct.
	u32 s_tex_obs_overflow = 0;

	//	Called only from the "this slot's texture actually changed" branches
	//	in set_Textures below - the SAME gate that decides whether to call
	//	load_surf->bind(load_id), so a same-pointer same-slot rebind that
	//	set_Textures itself elides costs this function nothing. Bounded
	//	linear scan over a fixed-capacity table; the shared_str compare is a
	//	pointer compare, and the assignment is a refcount bump, no string
	//	work.
	void tex_obs_record(CTexture* tex, EObsStage stage, u8 uav_stage, u32 slot)
	{
		++s_tex_obs_binds;
		const shared_str& name = tex->cName;
		for (u32 i = 0; i < s_tex_obs_count; ++i)
		{
			if (s_tex_obs[i].name == name)
			{
				++s_tex_obs[i].bind_count;
				s_tex_obs[i].stage = stage;
				s_tex_obs[i].uav_stage = uav_stage;
				s_tex_obs[i].slot = slot;
				return;
			}
		}
		if (s_tex_obs_count < kTexObsCapacity)
		{
			STexObs& o = s_tex_obs[s_tex_obs_count++];
			o.name = name;
			o.bind_count = 1;
			o.stage = stage;
			o.uav_stage = uav_stage;
			o.slot = slot;
		}
		else
		{
			if (s_tex_obs_overflow < 0xFFFFFFFFu)
				++s_tex_obs_overflow;
		}
	}

	//	One numeric field, or "n/a" - never a substitute value. Same shape
	//	as r__tex_lod's own field_u32/field_format (xrRender_console.cpp);
	//	duplicated here rather than shared because that class keeps its
	//	helpers private and this file owns no cross-TU header to hang a
	//	shared copy on.
	LPCSTR obs_field_u32(u32 value, BOOL known, string32& scratch)
	{
		if (!known) return "n/a";
		xr_sprintf(scratch, sizeof(scratch), "%u", value);
		return scratch;
	}

	LPCSTR obs_field_u64(u64 value, BOOL known, string32& scratch)
	{
		if (!known) return "n/a";
		xr_sprintf(scratch, sizeof(scratch), "%llu", (unsigned long long)value);
		return scratch;
	}

	LPCSTR obs_field_float(float value, BOOL known, string32& scratch)
	{
		if (!known) return "n/a";
		xr_sprintf(scratch, sizeof(scratch), "%.1f", value);
		return scratch;
	}

	LPCSTR obs_field_hex(u32 value, BOOL known, string32& scratch)
	{
		if (!known) return "n/a";
		xr_sprintf(scratch, sizeof(scratch), "0x%02X", value);
		return scratch;
	}

	//	Namespaced like r__tex_lod's own field_format: a DXGI_FORMAT and a
	//	VkFormat are different enumerations, so a bare number never appears
	//	unqualified.
	LPCSTR obs_field_format(u32 value, BOOL known, LPCSTR space, string32& scratch)
	{
		if (!known) return "n/a";
		xr_sprintf(scratch, sizeof(scratch), "%s:%u", space, value);
		return scratch;
	}

	//	"shape" is the resident image's actual dimensionality/array-ness,
	//	captured even when it is NOT a 2D texture - unlike has_img (which
	//	only gates the numeric W/H/mips fields), so a 3D $user$material
	//	volume or a missing surface stays distinguishable from an ordinary
	//	2D texture instead of collapsing into the same img fields' "n/a".
#if defined(USE_VK)
	LPCSTR obs_vk_shape_name(BOOL has_surface, BOOL shape_resolved, u32 layers, u32 depth)
	{
		if (!has_surface) return "none";
		//	A surface exists but TexturesVK.Shape() failed (retired/unknown
		//	handle) - layers/depth are untouched zeros in that case, which
		//	must not be read as "an ordinary single 2D image".
		if (!shape_resolved) return "unknown";
		if (depth > 1) return "3d";
		if (layers > 1) return "2d_array";
		return "2d";
	}
#else
	LPCSTR obs_dx_shape_name(BOOL has_surface, D3D_RESOURCE_DIMENSION type)
	{
		if (!has_surface) return "none";
		switch (type)
		{
		case D3D_RESOURCE_DIMENSION_BUFFER: return "buffer";
		case D3D_RESOURCE_DIMENSION_TEXTURE1D: return "1d";
		case D3D_RESOURCE_DIMENSION_TEXTURE2D: return "2d";
		case D3D_RESOURCE_DIMENSION_TEXTURE3D: return "3d";
		default: return "unknown";
		}
	}
#endif

	//	Resolved-per-candidate row for one flush. Static, fixed capacity,
	//	filled and sorted once a second - never per draw. Deliberately holds
	//	no source-metadata fields: R4 reads CTexture::src_lod_* directly out
	//	of `tex` when it needs them (cached, zero I/O); R5 resolves them
	//	fresh in the emit loop, bounded to the rows actually emitted.
	struct SRanked
	{
		CTexture* tex;
		u32 bind_count;
		u32 slot;
		EObsStage stage;
		u8 uav_stage;

		BOOL has_img;
		u32 img_w, img_h, img_mips, img_fmt;
		BOOL img_fmt_known;
		LPCSTR img_shape;

#if defined(USE_VK)
		VK_ResidencySnapshot res;
		BOOL has_res;
		u64 bytes;
#endif

		u32 deficit;
		double rank1, rank2, rank3;
	};

	SRanked s_tex_ranked[kTexObsCapacity];

	void tex_obs_flush()
	{
		const u32 count = s_tex_obs_count;
		if (0 == count && 0 == s_tex_obs_overflow)
			return;	//	quiet window (e.g. main menu) - stay quiet

#if defined(USE_VK)
		const LPCSTR fmt_space = "vk";
		const LPCSTR generation = "VK";
#else
		const LPCSTR fmt_space = "dxgi";
#	if RENDER == R_R4
		const LPCSTR generation = "R4";
#	else
		const LPCSTR generation = "R3";
#	endif
#endif

		//	--- rank every observed candidate - no file touched here on
		//	either backend (see this block's own header comment).
		//	Re-resolve each name through the resource manager: the row was
		//	recorded up to a second ago and the texture may have died since
		//	(level change). A name that no longer resolves is dropped here,
		//	never dereferenced. `ranked` counts the survivors and is what
		//	every loop below walks.
		u32 ranked = 0;
		for (u32 i = 0; i < count; ++i)
		{
			const STexObs& o = s_tex_obs[i];
			CTexture* t = DEV->FindTexture(o.name.c_str());
			if (!t)
				continue;
			SRanked& r = s_tex_ranked[ranked++];
			r.tex = t;
			r.bind_count = o.bind_count;
			r.slot = o.slot;
			r.stage = o.stage;
			r.uav_stage = o.uav_stage;

			//	Raw handle, no reference, no loading wait, no staging
			//	promotion - exactly r__tex_lod's own probe.
			ID3DBaseTexture* surface = t->surface_get_raw();
			r.has_img = FALSE;
			r.img_w = r.img_h = r.img_mips = r.img_fmt = 0;
			r.img_fmt_known = FALSE;
#if defined(USE_VK)
			{
				u32 layers = 0, depth = 0;
				r.has_img = (nullptr != surface) &&
					TexturesVK.Shape((VkImage)surface, r.img_w, r.img_h, r.img_mips, layers, depth, &r.img_fmt);
				r.img_fmt_known = r.has_img;
				r.img_shape = obs_vk_shape_name(nullptr != surface, r.has_img, layers, depth);
				r.bytes = (nullptr != surface) ? TexturesVK.ImageBytes((VkImage)surface) : 0;
				r.has_res = r5_vk_residency_snapshot(t->cName.c_str(), r.res);
				r.deficit = r.has_res ? r.res.resident_skip : 0;
				r.rank1 = double(r.deficit);
				r.rank2 = r.has_res ? double(r.res.wanted_skip) : 0.0;
				r.rank3 = double(r.bytes);
			}
#else
			{
				D3D_RESOURCE_DIMENSION surface_type = D3D_RESOURCE_DIMENSION_UNKNOWN;
				if (nullptr != surface)
				{
					surface->GetType(&surface_type);
					r.has_img = (D3D_RESOURCE_DIMENSION_TEXTURE2D == surface_type);
				}
				r.img_shape = obs_dx_shape_name(nullptr != surface, surface_type);
				if (r.has_img)
				{
					r.img_w = t->get_Width();
					r.img_h = t->get_Height();
					r.img_mips = t->get_MipLevels();
					r.img_fmt = t->get_Format();
					r.img_fmt_known = TRUE;
				}
				//	Zero file I/O: src_lod_mips is a load-time cache
				//	(SH_Texture.h / dx10SH_Texture.cpp), never resolved here.
				r.deficit = (t->src_lod_known && r.has_img && t->src_lod_mips > r.img_mips)
					? (t->src_lod_mips - r.img_mips) : 0;
				r.rank1 = double(r.deficit);
				r.rank2 = double(t->flags.MemoryUsage);
				r.rank3 = double(r.bind_count);
			}
#endif
		}

		std::sort(s_tex_ranked, s_tex_ranked + ranked, [](const SRanked& a, const SRanked& b)
		{
			if (a.rank1 != b.rank1) return a.rank1 > b.rank1;
			if (a.rank2 != b.rank2) return a.rank2 > b.rank2;
			if (a.rank3 != b.rank3) return a.rank3 > b.rank3;
			//	Deterministic tiebreak: std::sort gives no order guarantee
			//	among equal keys, and a level with many same-size same-
			//	frequency zero-deficit textures hits this constantly. Name
			//	first (the field an operator actually reads), stage/slot
			//	only to break a same-name impossibility.
			const int name_cmp = xr_strcmp(a.tex->cName.c_str(), b.tex->cName.c_str());
			if (0 != name_cmp) return name_cmp < 0;
			if (a.stage != b.stage) return a.stage < b.stage;
			return a.slot < b.slot;
		});

		u32 deficit_count = 0;
		for (u32 i = 0; i < ranked; ++i)
			if (s_tex_ranked[i].deficit > 0)
				++deficit_count;

		//	--- emit the worst 8, plus any observed texture matching
		//	r__tex_lod_watch. Source metadata is resolved HERE, per emitted
		//	row only - see this block's own header comment - which is why the
		//	set stays bounded rather than printing all `ranked` (resolved) rows.
		//
		//	The watch pass re-selects from s_tex_ranked ONLY. Every entry
		//	there was bound by a draw this window, so it is already loaded
		//	and already alive: no name lookup, no registry probe, no load,
		//	no lifetime extension. It starts at worst_n so a texture already
		//	printed above is never printed twice. Empty watch string costs
		//	one char test and reproduces the previous record set exactly.
		//	r__tex_lod_watch is declared at file scope (see this file's head).
		//	Worst-N stays 8, as before. The watch pass may add up to
		//	k_tex_lod_watch_max more rows; the sum bounds emit_idx and the
		//	per-row source-metadata resolution cost.
		const u32 k_tex_lod_worst_n = 8;
		const u32 k_tex_lod_watch_max = 16;
		const u32 worst_n = (ranked < k_tex_lod_worst_n) ? ranked : k_tex_lod_worst_n;
		u32 emit_idx[k_tex_lod_worst_n + k_tex_lod_watch_max];
		u32 emit_n = 0;
		for (u32 i = 0; i < worst_n; ++i)
			emit_idx[emit_n++] = i;
		if (r__tex_lod_watch[0])
			for (u32 i = worst_n;
			     i < ranked && emit_n < (k_tex_lod_worst_n + k_tex_lod_watch_max); ++i)
				if (strstr(s_tex_ranked[i].tex->cName.c_str(), r__tex_lod_watch))
					emit_idx[emit_n++] = i;

		for (u32 k = 0; k < emit_n; ++k)
		{
			const u32 i = emit_idx[k];
			const SRanked& r = s_tex_ranked[i];
			CTexture* t = r.tex;
			LPCSTR name = t->cName.c_str();

			u32 src_w = 0, src_h = 0, src_mips = 0, src_fmt = 0;
			BOOL src_fmt_known = FALSE, has_src = FALSE;
#if defined(USE_VK)
			has_src = renderer_texture_source_info(name, src_w, src_h, src_mips, src_fmt, src_fmt_known);
#else
			has_src = t->src_lod_known;
			src_w = t->src_lod_width;
			src_h = t->src_lod_height;
			src_mips = t->src_lod_mips;
			src_fmt = t->src_lod_format;
			//	Gated on has_src (src_lod_known), not the raw field alone:
			//	texture_load always writes src_lod_format_known together
			//	with the rest of src_lod_* (dx10Texture.cpp), but Unload()
			//	resetting src_lod_known must be what an unloaded/reloading
			//	texture's record obeys, not a copy that could independently
			//	go stale.
			src_fmt_known = has_src;
#endif
			const BOOL has_src_wh = has_src && (0 != src_w) && (0 != src_h);

			string32 b_srcw, b_srch, b_srcm, b_srcf;
			string32 b_imgw, b_imgh, b_imgm, b_imgf;
			string32 b_orig, b_req, b_want, b_resd, b_pend;
			string32 b_demf, b_dempx, b_demflg, b_bytes;

#if defined(USE_VK)
			const LPCSTR f_orig = obs_field_u32(r.res.original_mips, r.has_res, b_orig);
			const LPCSTR f_req = obs_field_u32(r.res.requested_skip, r.has_res, b_req);
			const LPCSTR f_want = obs_field_u32(r.res.wanted_skip, r.has_res, b_want);
			const LPCSTR f_resd = obs_field_u32(r.res.resident_skip, r.has_res, b_resd);
			const LPCSTR f_pend = obs_field_u32(r.res.pending_skip, r.has_res, b_pend);
			const LPCSTR f_state = r.has_res ? r.res.state : "n/a";
			const LPCSTR f_demframe = obs_field_u32(t->vk_demand_frame, TRUE, b_demf);
			const LPCSTR f_dempx = obs_field_float(t->vk_projected_pixels_max, TRUE, b_dempx);
			const LPCSTR f_demflags = obs_field_hex(t->vk_demand_flags, TRUE, b_demflg);
			const LPCSTR f_visible = (t->vk_demand_frame == Device.dwFrame) ? "yes" : "no";
			const LPCSTR f_bytes = obs_field_u64(r.bytes, TRUE, b_bytes);
#else
			const LPCSTR f_orig = obs_field_u32(0, FALSE, b_orig);
			const LPCSTR f_req = obs_field_u32(0, FALSE, b_req);
			const LPCSTR f_want = obs_field_u32(0, FALSE, b_want);
			const LPCSTR f_resd = obs_field_u32(0, FALSE, b_resd);
			const LPCSTR f_pend = obs_field_u32(0, FALSE, b_pend);
			const LPCSTR f_state = "n/a";
			const LPCSTR f_demframe = "n/a";
			const LPCSTR f_dempx = "n/a";
			const LPCSTR f_demflags = "n/a";
			const LPCSTR f_visible = "n/a";
			const LPCSTR f_bytes = "n/a";
#endif

			LPCSTR record =
				"%s tex lod auto #%u/%u: name=\"%s\" loaded=%s"
				" | src %sx%s mips %s fmt %s"
				" | img %sx%s mips %s fmt %s shape=%s"
				" | stage=%s slot=%u binds=%u"
				" | skip orig=%s req=%s want=%s resident=%s pending=%s"
				" | residency state=%s"
				" | demand frame=%s px=%s flags=%s visible=%s"
				" | bytes=%s";

			RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
			    record,
			    generation, k + 1, emit_n, name, t->flags.bLoaded ? "yes" : "no",
			    obs_field_u32(src_w, has_src_wh, b_srcw), obs_field_u32(src_h, has_src_wh, b_srch),
			    obs_field_u32(src_mips, has_src, b_srcm),
			    obs_field_format(src_fmt, src_fmt_known, fmt_space, b_srcf),
			    obs_field_u32(r.img_w, r.has_img, b_imgw), obs_field_u32(r.img_h, r.has_img, b_imgh),
			    obs_field_u32(r.img_mips, r.has_img, b_imgm),
			    obs_field_format(r.img_fmt, r.img_fmt_known, fmt_space, b_imgf), r.img_shape,
			    obs_stage_name(r.stage, r.uav_stage), r.slot, r.bind_count,
			    f_orig, f_req, f_want, f_resd, f_pend,
			    f_state,
			    f_demframe, f_dempx, f_demflags, f_visible,
			    f_bytes);
		}

		LPCSTR worst = (ranked > 0) ? s_tex_ranked[0].tex->cName.c_str() : "n/a";
		RendererLog(ELogCategory::Resource, ELogSeverity::Info, ERendererLogVisibility::DedicatedOnly,
		    "%s tex lod auto: window observed=%u distinct=%u resolved=%u overflow=%u deficit=%u worst=\"%s\"",
		    generation, s_tex_obs_binds, count, ranked, s_tex_obs_overflow, deficit_count, worst);

		s_tex_obs_count = 0;
		s_tex_obs_binds = 0;
		s_tex_obs_overflow = 0;
	}

	//	-dxdebug gate plus the ~1 Hz wall-clock throttle every other
	//	periodic renderer diagnostic in this directory uses (dxRainRender.
	//	cpp's rain_throttled, dxRenderDeviceRender.cpp's per-frame census).
	//	These launch-time switches never change mid-process, so there is no
	//	toggle-off case to reset the table for: while the flag is off,
	//	set_Textures never writes to it (tex_obs_active below) and this
	//	function is never called to read it.
	void tex_obs_maybe_flush()
	{
		if (!RenderDebug::Enabled())
			return;
		static u32 s_next_pulse = 0;
		if (!RenderDebug::Throttled(s_next_pulse, 1000))
			return;

		tex_obs_flush();
	}
} // namespace
#endif	//	USE_DX10 || USE_DX11 || USE_VK


void CBackend::OnFrameEnd()
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
		tex_obs_maybe_flush();
#endif
#if defined(USE_VK)
		//	No immediate context to clear. Everything D3D11 unbinds here lives
		//	in a pipeline or a descriptor push, both of which are rebuilt from
		//	CBackend's own fields on the next draw; dropping those fields is
		//	exactly what Invalidate does.
		Invalidate();
#elif defined(USE_DX10) || defined(USE_DX11)
		HW.pContext->ClearState();
		Invalidate();
#else	//	USE_DX10

		for (u32 stage = 0; stage < HW.Caps.raster.dwStages; stage++)
			CHK_DX(HW.pDevice->SetTexture(0,0));
		CHK_DX(HW.pDevice->SetStreamSource (0,0,0,0));
		CHK_DX(HW.pDevice->SetIndices (0));
		CHK_DX(HW.pDevice->SetVertexShader (0));
		CHK_DX(HW.pDevice->SetPixelShader (0));
		Invalidate();
#endif	//	USE_DX10
	}
	//#endif
}

void CBackend::OnFrameBegin()
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
		PGO(Msg("PGO:*****frame[%d]*****",RDEVICE.dwFrame));
#if defined(USE_VK)
		//	Base RT and ZB are bound by the render-target layer when it begins
		//	a pass, not here: the swapchain image for this frame is not known
		//	until acquire, which happens after this call.
		Invalidate();
#elif defined(USE_DX10) || defined(USE_DX11)
		Invalidate();
		//	DX9 sets base rt nd base zb by default
		RImplementation.rmNormal();
		set_RT(HW.pBaseRT);
		set_ZB(HW.pBaseZB);
#endif	//	USE_DX10
		Memory.mem_fill(&stat, 0, sizeof(stat));
#if defined(USE_VK)
		//	Flush plus the grow check: a mid-frame wrap last frame corrupted
		//	that frame's earliest geometry, and this is the only safe point to
		//	swap the backing store (recorded command buffers name the old one).
		Vertex.vk_frame_begin();
		Index.vk_frame_begin();
#else
		Vertex.Flush();
		Index.Flush();
#endif
		set_Stencil(FALSE);
	}
	//#endif
}

#if defined(USE_DX10) || defined(USE_DX11)
void CBackend::unbind_texture(CTexture* t)
{
	for (u32 i = 0; i < mtMaxPixelShaderTextures; ++i)
		if (textures_ps[i] == t)
		{
			textures_ps[i] = nullptr;
			SRVSManager.SetPSResource(i, nullptr);
		}
	for (u32 i = 0; i < mtMaxVertexShaderTextures; ++i)
		if (textures_vs[i] == t)
		{
			textures_vs[i] = nullptr;
			SRVSManager.SetVSResource(i, nullptr);
		}
	for (u32 i = 0; i < mtMaxGeometryShaderTextures; ++i)
		if (textures_gs[i] == t)
		{
			textures_gs[i] = nullptr;
			SRVSManager.SetGSResource(i, nullptr);
		}
#ifdef USE_DX11
	for (u32 i = 0; i < mtMaxHullShaderTextures; ++i)
		if (textures_hs[i] == t)
		{
			textures_hs[i] = nullptr;
			SRVSManager.SetHSResource(i, nullptr);
		}
	for (u32 i = 0; i < mtMaxDomainShaderTextures; ++i)
		if (textures_ds[i] == t)
		{
			textures_ds[i] = nullptr;
			SRVSManager.SetDSResource(i, nullptr);
		}
	for (u32 i = 0; i < mtMaxComputeShaderTextures; ++i)
		if (textures_cs[i] == t)
		{
			textures_cs[i] = nullptr;
			SRVSManager.SetCSResource(i, nullptr);
		}
#endif

	// the next set_Textures must rebind even an equal list
	T = nullptr;
	SRVSManager.Apply();
}
#endif

#ifdef USE_DX11
void CBackend::clear_cs_resources()
{
	for (u32 i = 0; i < mtMaxComputeShaderTextures; ++i)
	{
		textures_cs[i] = nullptr;
		SRVSManager.SetCSResource(i, nullptr);
	}
	T = nullptr;
	SRVSManager.Apply();
}
#endif

#if defined(USE_VK)
void r5_blend_constants_reset(); // vkDraw.h
#endif

void CBackend::Invalidate()
{
	pRT[0] = NULL;
	pRT[1] = NULL;
	pRT[2] = NULL;
	pRT[3] = NULL;
	pZB = NULL;

	decl = NULL;
	vb = NULL;
	ib = NULL;
	vb_stride = 0;

	state = NULL;
	ps = NULL;
#if defined(USE_VK)
	ps_compile_failed = false;
	//	A blend factor a mask redraw set must not outlive the state it was set under (vkDraw.h)
	r5_blend_constants_reset();
#endif
	vs = NULL;
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	gs = NULL;
#endif
	
#if defined(USE_DX11) || defined(USE_VK)
	hs = 0;
	ds = 0;
	cs = 0;
#endif
	ctable = NULL;

	T = NULL;
	M = NULL;
	C = NULL;

	stencil_enable = u32(-1);
	stencil_func = u32(-1);
	stencil_ref = u32(-1);
	stencil_mask = u32(-1);
	stencil_writemask = u32(-1);
	stencil_fail = u32(-1);
	stencil_pass = u32(-1);
	stencil_zfail = u32(-1);
	fill_mode = u32(-1);
	cull_mode = u32(-1);
	z_enable = u32(-1);
	z_func = u32(-1);
	alpha_ref = u32(-1);
	colorwrite_mask = u32(-1);
#if defined(USE_VK)
	colorwrite_override = 0;
	//	Same reset as pRT/pZB above: a layered phase that raised this must not
	//	leak the raised count into the next frame's first scope.
	m_rt_layers = 1;
#endif

	//	Since constant buffers are unmapped (for DirecX 10)
	//	transform setting handlers should be unmapped too.
	xforms.unmap();

	//	The bus obj_ lanes name constants of the table dropped above, and the
	//	drawn object belongs to a frame that is over: a particle effect drawn
	//	before the next apply() must not read it back through object().
	//	unmap() first so apply(nullptr) only clears the drawn pointer.
	bus_object.unmap();
	bus_object.apply(nullptr);

#if defined(USE_DX10) || defined(USE_DX11)
	m_pInputLayout = NULL;
	m_PrimitiveTopology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
	m_bChangedRTorZB = false;
	m_pInputSignature = NULL;
	for (int i = 0; i < MaxCBuffers; ++i)
	{
		m_aPixelConstants[i] = 0;
		m_aVertexConstants[i] = 0;
		m_aGeometryConstants[i] = 0;
#ifdef USE_DX11
		m_aHullConstants[i] = 0;
		m_aDomainConstants[i] = 0;
		m_aComputeConstants[i] = 0;
#endif
	}
	//	ClearState / a fresh context leaves every constant-buffer slot empty
	for (u32 s = 0; s < CBS_Count; ++s)
	{
		for (u32 i = 0; i < MaxCBuffers; ++i)
			m_BoundCB[s][i] = NULL;
		m_numBoundCB[s] = 0;
		m_dirtyCBMask[s] = 0;
	}
	m_bScissorRectsSet = false;
	StateManager.Reset();
	//	Redundant call. Just no note that we need to unmap const
	//	if we create dedicated class.
	StateManager.UnmapConstants();
	SSManager.ResetDeviceState();
	SRVSManager.ResetDeviceState();
#elif defined(USE_VK)
	//	Every active shadow pointer names a block owned by whatever table was
	//	bound when it was set (r_constants.h). ctable is already dropped
	//	above; drop these too, or a stray RCache.set_c() between now and the
	//	next set_Constants would write through a pointer into a table this
	//	frame boundary just walked away from - harmless if that table is
	//	still alive, but reads exactly like the cross-table bleed this
	//	ownership model exists to rule out if it is not.
	for (u32 bt = 0; bt < R_constants::BT_COUNT; ++bt)
		for (u32 i = 0; i < MaxCBuffers; ++i)
			m_aStageConstants[bt][i] = nullptr;
#endif	//	USE_DX10
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)

	for (u32 gs_it = 0; gs_it < mtMaxGeometryShaderTextures;) textures_gs[gs_it++] = 0;
	occupied_gs.reset();
#	if defined(USE_DX11) || defined(USE_VK)
	for (u32 hs_it = 0; hs_it < mtMaxHullShaderTextures;) textures_hs[hs_it++] = 0;
	for (u32 ds_it = 0; ds_it < mtMaxDomainShaderTextures;) textures_ds[ds_it++] = 0;
	for (u32 cs_it = 0; cs_it < mtMaxComputeShaderTextures;) textures_cs[cs_it++] = 0;
	textures_cs_used = 0;
	occupied_hs.reset();
	occupied_ds.reset();
	occupied_cs.reset();
#		if defined(USE_VK)
	for (u32 uav_stage = 0; uav_stage < mtMaxUAVStages; ++uav_stage)
	{
		for (u32 uav_slot = 0; uav_slot < mtMaxComputeShaderTextures;) textures_uav[uav_stage][uav_slot++] = 0;
		occupied_uav[uav_stage].reset();
	}
#		endif
#	endif
#endif	//	USE_DX10

	for (u32 ps_it = 0; ps_it < mtMaxPixelShaderTextures;) textures_ps[ps_it++] = 0;
	textures_ps_used = 0;
	for (u32 vs_it = 0; vs_it < mtMaxVertexShaderTextures;) textures_vs[vs_it++] = 0;
	//	The masks and the arrays are one state: a mask that outlived its array
	//	would make set_Textures skip a live slot's clear, or clear a slot it
	//	never populated.
	occupied_ps.reset();
	occupied_vs.reset();
#ifdef _EDITOR
	for (u32 m_it =0; m_it< 8;)		matrices	[m_it++]	= 0;
#endif
}

void CBackend::set_ClipPlanes(u32 _enable, Fplane* _planes /*=NULL */, u32 count/* =0*/)
{
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	//	TODO: DX10: Implement in the corresponding vertex shaders
	//	Use this to set up location, were shader setup code will get data
	//	Vulkan is in the same position: no fixed-function clip planes, they
	//	have to come back as SV_ClipDistance out of the vertex shader.
	//VERIFY(!"CBackend::set_ClipPlanes not implemented!");
	return;
#else	//	USE_DX10
	if (0 == HW.Caps.geometry.dwClipPlanes) return;
	if (!_enable)
	{
		CHK_DX(HW.pDevice->SetRenderState(D3DRS_CLIPPLANEENABLE,FALSE));
		return;
	}

	// Enable and setup planes
	VERIFY(_planes && count);
	if (count > HW.Caps.geometry.dwClipPlanes) count = HW.Caps.geometry.dwClipPlanes;

	D3DXMATRIX worldToClipMatrixIT;
	D3DXMatrixInverse(&worldToClipMatrixIT,NULL, (D3DXMATRIX*)&RDEVICE.mFullTransform);
	D3DXMatrixTranspose(&worldToClipMatrixIT, &worldToClipMatrixIT);
	for (u32 it = 0; it < count; it++)
	{
		Fplane& P = _planes[it];
		D3DXPLANE planeWorld(-P.n.x, -P.n.y, -P.n.z, -P.d), planeClip;
		D3DXPlaneNormalize(&planeWorld, &planeWorld);
		D3DXPlaneTransform(&planeClip, &planeWorld, &worldToClipMatrixIT);
		CHK_DX(HW.pDevice->SetClipPlane(it,planeClip));
	}

	// Enable them
	u32 e_mask = (1 << count) - 1;
	CHK_DX(HW.pDevice->SetRenderState(D3DRS_CLIPPLANEENABLE,e_mask));
#endif	//	USE_DX10
}

#ifndef DEDICATED_SREVER
void CBackend::set_ClipPlanes(u32 _enable, Fmatrix* _xform /*=NULL */, u32 fmask/* =0xff */)
{
#if defined(USE_VK)
	//	See the Fplane overload above: no fixed-function clip planes.
	return;
#else
	if (0 == HW.Caps.geometry.dwClipPlanes) return;
	if (!_enable)
	{
#if defined(USE_DX10) || defined(USE_DX11)
		//	TODO: DX10: Implement in the corresponding vertex shaders
		//	Use this to set up location, were shader setup code will get data
		//VERIFY(!"CBackend::set_ClipPlanes not implemented!");
#else	//	USE_DX10
		CHK_DX(HW.pDevice->SetRenderState(D3DRS_CLIPPLANEENABLE,FALSE));
#endif	//	USE_DX10
		return;
	}
	VERIFY(_xform && fmask);
	CFrustum F;
	F.CreateFromMatrix(*_xform, fmask);
	set_ClipPlanes(_enable, F.planes, F.p_count);
#endif	//	USE_VK
}

void CBackend::set_Textures(STextureList* _T)
{
	if (T == _T) return;
	T = _T;

	//	Automatic paired R4/R5 texture census (tex_obs_flush, OnFrameEnd) -
	//	one flag test per set_Textures call when off, nothing else. Shared by
	//	both arms below: it only observes bindings, it never drives the
	//	algorithm that decides them.
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	const bool tex_obs_active = RenderDebug::Enabled();
#else
	const bool tex_obs_active = Core.ParamsData.test(ECoreParams::dxdebug);
#endif

#if defined(USE_VK)
	//	VK: occupancy-bitmask stale-slot tracking (SlotOccupancy, R_Backend.h).
	//	See R_Backend.h:331 for why VK needs this and DX below deliberately
	//	does not: the draw-time unbound-slot diagnostic depends on a slot's
	//	true state, including the holes below the incoming list's highest
	//	slot that a high-water mark cannot see.

	//	Walks the set bits of one occupancy mask, lowest slot first, and hands
	//	each to `drop`. The stale masks below hold only the slots the outgoing
	//	list left occupied that the incoming one never names, so a walk visits
	//	exactly those - never the width of a stage window.
	auto for_each_occupied = [](const SlotOccupancy& stale, auto&& drop)
	{
		for (u32 w = 0; w < SlotOccupancy::words; ++w)
		{
			u64 bits = stale.bits[w];
			while (bits)
			{
				unsigned long slot_in_word;
				_BitScanForward64(&slot_in_word, bits);
				bits &= bits - 1;
				drop((w << 6) + u32(slot_in_word));
			}
		}
	};

	//	Every slot the OUTGOING list left occupied. Each arm below clears the
	//	bit for a slot this list names, so what survives the walk is exactly the
	//	set of bindings the incoming list does not account for - including the
	//	holes below its highest slot, which a high-water mark could not see.
	//	A draw may only sample what its own list bound.
	SlotOccupancy stale_ps = occupied_ps;
	SlotOccupancy stale_vs = occupied_vs;
	SlotOccupancy stale_gs = occupied_gs;
	SlotOccupancy stale_hs = occupied_hs;
	SlotOccupancy stale_ds = occupied_ds;
	SlotOccupancy stale_cs = occupied_cs;
	//	One mask per UAV stage window: the sampled arrays need only one each
	//	because each is a single window, while textures_uav is six.
	SlotOccupancy stale_uav[mtMaxUAVStages];
	for (u32 uav_init = 0; uav_init < mtMaxUAVStages; ++uav_init)
		stale_uav[uav_init] = occupied_uav[uav_init];

	STextureList::iterator _it = _T->begin();
	STextureList::iterator _end = _T->end();

	for (; _it != _end; _it++)
	{
		std::pair<u32, ref_texture>& loader = *_it;
		u32 load_id = loader.first;
		CTexture* load_surf = &*loader.second;
		if (load_id < CTexture::rstVertex)
		{
			//	Set up pixel shader resources
			VERIFY(load_id<mtMaxPixelShaderTextures);
			// ordinary pixel surface
			stale_ps.clear(load_id);
			if (textures_ps[load_id] != load_surf)
			{
				textures_ps[load_id] = load_surf;
				occupied_ps.set(load_id, load_surf != nullptr);
#ifdef DEBUG
				stat.textures			++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsPS, 0, load_id);
				}
			}
		}
		else if (load_id < CTexture::rstGeometry)
		{
			//	Set up vertex shader resources
			VERIFY(load_id < CTexture::rstVertex+mtMaxVertexShaderTextures);

			// vertex only //d-map or vertex	
			u32 load_id_remapped = load_id - CTexture::rstVertex;
			stale_vs.clear(load_id_remapped);
			if (textures_vs[load_id_remapped] != load_surf)
			{
				textures_vs[load_id_remapped] = load_surf;
				occupied_vs.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsVS, 0, load_id_remapped);
				}
			}
		}
		else if (load_id < CTexture::rstHull)
		{
			//	Set up geometry shader resources
			VERIFY(load_id < CTexture::rstGeometry+mtMaxGeometryShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstGeometry;
			stale_gs.clear(load_id_remapped);
			if (textures_gs[load_id_remapped] != load_surf)
			{
				textures_gs[load_id_remapped] = load_surf;
				occupied_gs.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsGS, 0, load_id_remapped);
				}
			}
		}
		else if (load_id < CTexture::rstDomain)
		{
			//	Set up hull shader resources
			VERIFY(load_id < CTexture::rstHull+mtMaxHullShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstHull;
			stale_hs.clear(load_id_remapped);
			if (textures_hs[load_id_remapped] != load_surf)
			{
				textures_hs[load_id_remapped] = load_surf;
				occupied_hs.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsHS, 0, load_id_remapped);
				}
			}
		}
		else if (load_id < CTexture::rstCompute)
		{
			//	Set up domain shader resources
			VERIFY(load_id < CTexture::rstDomain+mtMaxDomainShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstDomain;
			stale_ds.clear(load_id_remapped);
			if (textures_ds[load_id_remapped] != load_surf)
			{
				textures_ds[load_id_remapped] = load_surf;
				occupied_ds.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsDS, 0, load_id_remapped);
				}
			}
		}
		else if (load_id < CTexture::rstInvalid)
		{
			//	Set up compute shader resources
			VERIFY(load_id < CTexture::rstCompute+mtMaxComputeShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstCompute;
			stale_cs.clear(load_id_remapped);
			if (textures_cs[load_id_remapped] != load_surf)
			{
				textures_cs[load_id_remapped] = load_surf;
				occupied_cs.set(load_id_remapped, load_surf != nullptr);
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsCS, 0, load_id_remapped);
				}
			}
		}
		//	Storage-image window. Indices at or above CTexture::rstInvalid
		//	name a u# resource: same stage-local slot numbering as the
		//	sampled arms above, but a class of its own, so a u0 recorded
		//	here never disturbs the t0 the arms above recorded.
		else if (load_id < R5_RST_INDEX_LIMIT)
		{
			//	Dropped rather than clamped when it decomposes to no real
			//	(stage, slot): a reflected index always does, so a failure
			//	here is a hand-built list, and binding it somewhere else
			//	would be worse than not binding it.
			R5_VK_StageOrdinal uav_stage;
			u32 uav_slot;
			if (!r5_vk_resource_index_decompose(load_id, uav_stage, uav_slot))
				continue;

			stale_uav[uav_stage].clear(uav_slot);
			if (textures_uav[uav_stage][uav_slot] != load_surf)
			{
				textures_uav[uav_stage][uav_slot] = load_surf;
				occupied_uav[uav_stage].set(uav_slot, load_surf != nullptr);
#ifdef DEBUG
				stat.textures++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:uav%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsUav, u8(uav_stage), uav_slot);
				}
			}
		}
		else
			VERIFY("Invalid enum");
	}

	// clear the stages this list dropped (PS)
	for_each_occupied(stale_ps, [this](u32 slot)
	{
		textures_ps[slot] = 0;
		occupied_ps.clear(slot);
		//	Clearing the member is the whole job: the descriptor set is pushed
		//	from these arrays at draw time, so a slot dropped here is simply
		//	absent from the next push. There is no persistent binding to undo.
	});
	// clear the stages this list dropped (VS)
	for_each_occupied(stale_vs, [this](u32 slot)
	{
		textures_vs[slot] = 0;
		occupied_vs.clear(slot);
		//	See the pixel-stage walk above.
	});
	// clear the stages this list dropped (GS)
	for_each_occupied(stale_gs, [this](u32 slot)
	{
		textures_gs[slot] = 0;
		occupied_gs.clear(slot);
		//	See the pixel-stage walk above.
	});
	for_each_occupied(stale_hs, [this](u32 slot)
	{
		textures_hs[slot] = 0;
		occupied_hs.clear(slot);
		//	See the pixel-stage walk above.
	});
	for_each_occupied(stale_ds, [this](u32 slot)
	{
		textures_ds[slot] = 0;
		occupied_ds.clear(slot);
		//	See the pixel-stage walk above.
	});
	for_each_occupied(stale_cs, [this](u32 slot)
	{
		textures_cs[slot] = 0;
		occupied_cs.clear(slot);
		//	See the pixel-stage walk above.
	});
	//	Same contract as the sampled walks above: clearing the member is the
	//	whole job, since every storage-image descriptor is pushed from this
	//	array at dispatch time.
	for (u32 uav_stage = 0; uav_stage < mtMaxUAVStages; ++uav_stage)
		for_each_occupied(stale_uav[uav_stage], [this, uav_stage](u32 slot)
		{
			textures_uav[uav_stage][slot] = 0;
			occupied_uav[uav_stage].clear(slot);
		});

#elif defined(USE_DX10) || defined(USE_DX11)
	//	DX: reproduces HEAD's set_Textures (pre-R5) byte-for-byte in
	//	behaviour - see `git show HEAD:src/Layers/xrRender/R_Backend_Runtime.cpp`.
	//	Deliberately NOT the VK bitmask above: see R_Backend.h:331 for why DX
	//	keeps the high-water mark's exact reference semantics, holes and all,
	//	on purpose.

	//	If resources weren't set at all we should clear from resource #0.
	int _last_ps = -1;
	int _last_vs = -1;
	int _last_gs = -1;
#if defined(USE_DX11)
	int _last_hs = -1;
	int _last_ds = -1;
	int _last_cs = -1;
#endif

	STextureList::iterator _it = _T->begin();
	STextureList::iterator _end = _T->end();

	for (; _it != _end; _it++)
	{
		std::pair<u32, ref_texture>& loader = *_it;
		u32 load_id = loader.first;
		CTexture* load_surf = &*loader.second;
		if (load_id < CTexture::rstVertex)
		{
			//	Set up pixel shader resources
			VERIFY(load_id<mtMaxPixelShaderTextures);
			// ordinary pixel surface
			if ((int)load_id > _last_ps) _last_ps = load_id;
			if (textures_ps[load_id] != load_surf)
			{
				textures_ps[load_id] = load_surf;
#ifdef DEBUG
				stat.textures			++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsPS, 0, load_id);
				}
			}
		}
		else if (load_id < CTexture::rstGeometry)
		{
			//	Set up vertex shader resources
			VERIFY(load_id < CTexture::rstVertex+mtMaxVertexShaderTextures);

			// vertex only //d-map or vertex	
			u32 load_id_remapped = load_id - CTexture::rstVertex;
			if ((int)load_id_remapped > _last_vs) _last_vs = load_id_remapped;
			if (textures_vs[load_id_remapped] != load_surf)
			{
				textures_vs[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsVS, 0, load_id_remapped);
				}
			}
		}
		else if (load_id < CTexture::rstHull)
		{
			//	Set up geometry shader resources
			VERIFY(load_id < CTexture::rstGeometry+mtMaxGeometryShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstGeometry;
			if ((int)load_id_remapped > _last_gs) _last_gs = load_id_remapped;
			if (textures_gs[load_id_remapped] != load_surf)
			{
				textures_gs[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsGS, 0, load_id_remapped);
				}
			}
		}
#if defined(USE_DX11)
		else if (load_id < CTexture::rstDomain)
		{
			//	Set up hull shader resources
			VERIFY(load_id < CTexture::rstHull+mtMaxHullShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstHull;
			if ((int)load_id_remapped > _last_hs) _last_hs = load_id_remapped;
			if (textures_hs[load_id_remapped] != load_surf)
			{
				textures_hs[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsHS, 0, load_id_remapped);
				}
			}
		}
		else if (load_id < CTexture::rstCompute)
		{
			//	Set up domain shader resources
			VERIFY(load_id < CTexture::rstDomain+mtMaxDomainShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstDomain;
			if ((int)load_id_remapped > _last_ds) _last_ds = load_id_remapped;
			if (textures_ds[load_id_remapped] != load_surf)
			{
				textures_ds[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsDS, 0, load_id_remapped);
				}
			}
		}
		else if (load_id < CTexture::rstInvalid)
		{
			//	Set up compute shader resources
			VERIFY(load_id < CTexture::rstCompute+mtMaxComputeShaderTextures);

			u32 load_id_remapped = load_id - CTexture::rstCompute;
			if ((int)load_id_remapped > _last_cs) _last_cs = load_id_remapped;
			if (textures_cs[load_id_remapped] != load_surf)
			{
				textures_cs[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
					if (tex_obs_active) tex_obs_record(load_surf, ObsCS, 0, load_id_remapped);
				}
			}
		}
#endif	//	USE_DX11
		else
			VERIFY("Invalid enum");
	}

	// clear remaining stages (PS)
	const u32 ps_used = u32(_last_ps + 1);
	for (++_last_ps; _last_ps < int(textures_ps_used); _last_ps++)
	{
		if (!textures_ps[_last_ps])
			continue;

		textures_ps[_last_ps] = 0;
		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		SRVSManager.SetPSResource(_last_ps, pRes);
	}
	textures_ps_used = ps_used;
	// clear remaining stages (VS)
	for (++_last_vs; _last_vs < mtMaxVertexShaderTextures; _last_vs++)
	{
		if (!textures_vs[_last_vs])
			continue;

		textures_vs[_last_vs] = 0;
		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		SRVSManager.SetVSResource(_last_vs, pRes);
	}
	// clear remaining stages (GS)
	for (++_last_gs; _last_gs < mtMaxGeometryShaderTextures; _last_gs++)
	{
		if (!textures_gs[_last_gs])
			continue;

		textures_gs[_last_gs] = 0;
		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		SRVSManager.SetGSResource(_last_gs, pRes);
	}
#if defined(USE_DX11)
	for (++_last_hs; _last_hs < mtMaxHullShaderTextures; _last_hs++)
	{
		if (!textures_hs[_last_hs])
			continue;

		textures_hs[_last_hs] = 0;
		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		SRVSManager.SetHSResource(_last_hs, pRes);
	}
	for (++_last_ds; _last_ds < mtMaxDomainShaderTextures; _last_ds++)
	{
		if (!textures_ds[_last_ds])
			continue;

		textures_ds[_last_ds] = 0;
		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		SRVSManager.SetDSResource(_last_ds, pRes);
	}
	const u32 cs_used = u32(_last_cs + 1);
	for (++_last_cs; _last_cs < int(textures_cs_used); _last_cs++)
	{
		if (!textures_cs[_last_cs])
			continue;

		textures_cs[_last_cs] = 0;
		//	TODO: DX10: Optimise: set all resources at once
		ID3DShaderResourceView* pRes = 0;
		SRVSManager.SetCSResource(_last_cs, pRes);
	}
	textures_cs_used = cs_used;
#endif	//	USE_DX11
#else	//	R1 / R2 (D3D9): neither USE_DX10, USE_DX11 nor USE_VK is
	//	defined here, so a bare `#else` on `#if defined(USE_VK)` would also
	//	catch this arm - SRVSManager is a DX10/DX11 state-cache type
	//	(dx10ShaderResourceStateCache.h, included only under
	//	`#if defined(USE_DX10) || defined(USE_DX11)` above) and is never
	//	declared for R1/R2, so referencing it here is a C2065. Keep this a
	//	distinct `#elif`/`#else` pair, one arm per generation family, never
	//	a two-way VK/not-VK split.
	//	R1/R2 have no geometry/hull/domain/compute shader stages at all,
	//	so only PS and VS are tracked, and stale slots are cleared through
	//	the fixed-function D3D9 device directly.
	int _last_ps = -1;
	int _last_vs = -1;

	STextureList::iterator _it = _T->begin();
	STextureList::iterator _end = _T->end();

	for (; _it != _end; _it++)
	{
		std::pair<u32, ref_texture>& loader = *_it;
		u32 load_id = loader.first;
		CTexture* load_surf = &*loader.second;
		if (load_id < CTexture::rstVertex)
		{
			//	Set up pixel shader resources
			VERIFY(load_id<mtMaxPixelShaderTextures);
			// ordinary pixel surface
			if ((int)load_id > _last_ps) _last_ps = load_id;
			if (textures_ps[load_id] != load_surf)
			{
				textures_ps[load_id] = load_surf;
#ifdef DEBUG
				stat.textures			++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
				}
			}
		}
		else
		{
			//	Set up vertex shader resources
			VERIFY(load_id < CTexture::rstVertex+mtMaxVertexShaderTextures);

			// vertex only //d-map or vertex	
			u32 load_id_remapped = load_id - CTexture::rstVertex;
			if ((int)load_id_remapped > _last_vs) _last_vs = load_id_remapped;
			if (textures_vs[load_id_remapped] != load_surf)
			{
				textures_vs[load_id_remapped] = load_surf;
#ifdef DEBUG
				stat.textures	++;
#endif
				if (load_surf)
				{
					PGO(Msg("PGO:tex%d:%s",load_id,load_surf->cName.c_str()));
					load_surf->bind(load_id);
				}
			}
		}
	}

	// clear remaining stages (PS)
	for (++_last_ps; _last_ps < mtMaxPixelShaderTextures; _last_ps++)
	{
		if (!textures_ps[_last_ps])
			continue;

		textures_ps[_last_ps] = 0;
		CHK_DX(HW.pDevice->SetTexture(_last_ps,NULL));
	}
	// clear remaining stages (VS)
	for (++_last_vs; _last_vs < mtMaxVertexShaderTextures; _last_vs++)
	{
		if (!textures_vs[_last_vs])
			continue;

		textures_vs[_last_vs] = 0;
		CHK_DX(HW.pDevice->SetTexture(_last_vs+CTexture::rstVertex,NULL));
	}

#endif	//	USE_VK
}
#else

void	CBackend::set_ClipPlanes	(u32 _enable, Fmatrix*	_xform  /*=NULL */, u32 fmask/* =0xff */) {}
void CBackend::set_Textures			(STextureList* _T) {}

#endif
