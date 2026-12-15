// Texture.cpp: implementation of the CTexture class.
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#pragma hdrstop

#pragma warning(disable:4995)
#include <d3dx9.h>
#pragma warning(default:4995)

#include <D3DX10Tex.h>

#include "../xrRender/dxRenderDeviceRender.h"

// #include "std_classes.h"
// #include "xr_avi.h"

void fix_texture_name(LPSTR fn)
{
	LPSTR _ext = strext(fn);
	if (_ext &&
		(0 == stricmp(_ext, ".tga") ||
			0 == stricmp(_ext, ".dds") ||
			0 == stricmp(_ext, ".bmp") ||
			0 == stricmp(_ext, ".ogm") ||
            0 == stricmp(_ext, ".gif")))
		*_ext = 0;
}

int get_texture_load_lod(LPCSTR fn)
{
	CInifile::Sect& sect = pSettings->r_section("reduce_lod_texture_list");
	CInifile::SectCIt it_ = sect.Data.begin();
	CInifile::SectCIt it_e_ = sect.Data.end();

	ENGINE_API bool is_enough_address_space_available();
	static bool enough_address_space_available = is_enough_address_space_available();

	CInifile::SectCIt it = it_;
	CInifile::SectCIt it_e = it_e_;

	for (; it != it_e; ++it)
	{
		if (strstr(fn, it->first.c_str()))
		{
			if (psTextureLOD < 1)
			{
				if (enough_address_space_available)
					return 0;
				else
					return 1;
			}
			else if (psTextureLOD < 3)
				return 1;
			else
				return 2;
		}
	}

	if (psTextureLOD < 2)
	{
		//		if ( enough_address_space_available )
		return 0;
		//		else
		//			return 1;
	}
	else if (psTextureLOD < 4)
		return 1;
	else
		return 2;
}

//	Paired texture mip/LOD diagnostic (`r__tex_lod`, xrRender_console.cpp): the
//	ON-DISK facts about the asset behind a logical texture name, before
//	texture_lod / reduce_lod_texture_list drops anything - i.e. what
//	CTexture::get_Width()/get_MipLevels() would have reported had the loader
//	skipped nothing. Header-only: the same D3DX*GetImageInfoFromMemory call
//	texture_load above already makes, never a create.
//
//	File resolution repeats texture_load's probe order deliberately rather than
//	being factored out of it: that function interleaves resolution with three
//	creation paths through a goto chain, and the "_bump" arm additionally
//	depends on ECoreParams switches that change which file a REAL load would
//	read. Those switches are honoured here for the same reason - a report that
//	named the shipped normal map while the running process was loading
//	ed_dummy_bump would be worse than no report.
//
//	Resolution here answers only "which file would a real load read", and stops
//	deliberately short of texture_load's editor stand-in: that loader arm prints
//	"! Can't find texture" and reads ed_not_existing_texture so SOMETHING binds,
//	which is load policy, not a fact about this name. The diagnostic returns
//	FALSE with the out-params untouched instead - quietly, so one command
//	invocation stays one structured record - and the caller reports n/a rather
//	than the stand-in's header wearing the requested name. The no-bump dummy
//	substitution IS reported, because a real load truly reads that file.
//
//	out_format is the source DXGI_FORMAT and out_format_known is always TRUE on
//	this backend, because D3DX hands the format over as part of the same header
//	read (R5 has no header-only format query - see
//	VK_TextureRegistry::PeekDDSMips).
BOOL renderer_texture_source_info(LPCSTR name, u32& out_width, u32& out_height, u32& out_mips,
                                  u32& out_format, BOOL& out_format_known)
{
	string_path fname, fn;
	xr_strcpy(fname, name);
	fix_texture_name(fname);

	//	Mirrors texture_load's decision order above EXACTLY, including the
	//	subtlety that a "_bump" name whose $game_textures$ asset is PRESENT and
	//	whose no_bump switches are off falls out of the bump arm entirely and
	//	re-probes $level$/$game_saves$/$game_textures$ like any other name - a
	//	level-local bump wins there, so a $game_textures$-only probe would name
	//	the wrong file. `probe` keeps that existence test off `fn`, which must
	//	still hold whichever probe actually succeeded.
	//
	//	This resolver must report the file ITS OWN loader would read, matching
	//	the no_bump flag handling above, or the returned metadata stops
	//	describing what texture_load actually loaded.
	bool resolved = false;
	string_path probe;
	const bool is_bump = nullptr != strstr(fname, "_bump");
	const bool is_bump_companion = nullptr != strstr(fname, "_bump#");
	LPCSTR dummy_bump = is_bump_companion ? "ed\\ed_dummy_bump#" : "ed\\ed_dummy_bump";
	if (is_bump && !FS.exist(probe, "$game_textures$", fname, ".dds"))
		resolved = FS.exist(fn, "$game_textures$", dummy_bump, ".dds"); // _BUMP_from_base
	else if (is_bump && Core.ParamsData.test(ECoreParams::no_bump_mode2))
		resolved = FS.exist(fn, "$game_textures$", dummy_bump, ".dds");
	else if (is_bump && is_bump_companion && Core.ParamsData.test(ECoreParams::no_bump_mode1))
		resolved = FS.exist(fn, "$game_textures$", dummy_bump, ".dds");
	else
	{
		resolved = FS.exist(fn, "$level$", fname, ".dds");
		if (!resolved) resolved = FS.exist(fn, "$game_saves$", fname, ".dds");
		if (!resolved) resolved = FS.exist(fn, "$game_textures$", fname, ".dds");
		//	No ed_not_existing_texture arm on purpose - see above.
	}
	if (!resolved)
		return FALSE;

	IReader* S = FS.r_open(fn);
	if (!S)
		return FALSE;

#ifdef USE_DX11
	D3DX11_IMAGE_INFO IMG;
#else
	D3DX10_IMAGE_INFO IMG;
#endif
	ZeroMemory(&IMG, sizeof(IMG));
#ifdef USE_DX11
	const HRESULT hr = D3DX11GetImageInfoFromMemory(S->pointer(), S->length(), 0, &IMG, 0);
#else
	const HRESULT hr = D3DX10GetImageInfoFromMemory(S->pointer(), S->length(), 0, &IMG, 0);
#endif
	FS.r_close(S);
	if (FAILED(hr))
		return FALSE;

	out_width = IMG.Width;
	out_height = IMG.Height;
	out_mips = IMG.MipLevels;
	out_format = u32(IMG.Format);
	out_format_known = TRUE;
	return TRUE;
}

u32 calc_texture_size(int lod, u32 mip_cnt, u32 orig_size)
{
	if (1 == mip_cnt)
		return orig_size;

	int _lod = lod;
	float res = float(orig_size);

	while (_lod > 0)
	{
		--_lod;
		res -= res / 1.333f;
	}
	return iFloor(res);
}

#ifdef USE_DX11
// D3DX converts A8R8G8B8 texel by texel; as A8B8G8R8 it copies the same data to the same R8G8B8A8 texture
static u32* dds_swap_red_blue(const void* file, u32 size)
{
	const u32 header = 32; // "DDS " + DDS_HEADER, in dwords
	const u32* src = (const u32*)file;
	if (size < header * sizeof(u32) || src[0] != MAKEFOURCC('D', 'D', 'S', ' '))
		return nullptr;
	// ddspf: flags RGB | ALPHAPIXELS, bit count, R/G/B/A masks
	if (src[20] != 0x41 || src[22] != 32 || src[23] != 0x00ff0000 || src[24] != 0x0000ff00 || src[25] != 0x000000ff || src[26] != 0xff000000)
		return nullptr;

	const u32 count = size / sizeof(u32);
	u32* dst = xr_alloc<u32>(count + 1);
	CopyMemory(dst, src, header * sizeof(u32));
	std::swap(dst[23], dst[25]);
	for (u32 i = header; i < count; ++i)
		dst[i] = (src[i] & 0xff00ff00) | ((src[i] >> 16) & 0xff) | ((src[i] & 0xff) << 16);
	CopyMemory(dst + count, src + count, size % sizeof(u32));
	return dst;
}
#endif

const float _BUMPHEIGH = 8.f;
//////////////////////////////////////////////////////////////////////
// Utility pack
//////////////////////////////////////////////////////////////////////
IC u32 GetPowerOf2Plus1(u32 v)
{
	u32 cnt = 0;
	while (v)
	{
		v >>= 1;
		cnt++;
	};
	return cnt;
}

IC void Reduce(int& w, int& h, int& l, int& skip)
{
	while ((l > 1) && skip)
	{
		w /= 2;
		h /= 2;
		l -= 1;

		skip--;
	}
	if (w < 1) w = 1;
	if (h < 1) h = 1;
}

IC void Reduce(UINT& w, UINT& h, int l, int skip)
{
	while ((l > 1) && skip)
	{
		w /= 2;
		h /= 2;
		l -= 1;

		skip--;
	}
	if (w < 1) w = 1;
	if (h < 1) h = 1;
}

void TW_Save(ID3DTexture2D* T, LPCSTR name, LPCSTR prefix, LPCSTR postfix)
{
	string256 fn;
	strconcat(sizeof(fn), fn, name, "_", prefix, "-", postfix);
	for (int it = 0; it < int(xr_strlen(fn)); it++)
		if ('\\' == fn[it]) fn[it] = '_';
	string256 fn2;
	strconcat(sizeof(fn2), fn2, "debug\\", fn, ".dds");
	Log("* debug texture save: ", fn2);
#ifdef USE_DX11
	R_CHK(D3DX11SaveTextureToFile(HW.pContext, T, D3DX11_IFF_DDS, fn2));
#else
	R_CHK(D3DX10SaveTextureToFile(T, D3DX10_IFF_DDS, fn2));
#endif
}

/*
ID3DTexture2D*	TW_LoadTextureFromTexture
(
 ID3DTexture2D*		t_from,
 D3DFORMAT&				t_dest_fmt,
 int						levels_2_skip,
 u32&					w,
 u32&					h
 )
{
	// Calculate levels & dimensions
	ID3DTexture2D*		t_dest			= NULL;
	D3DSURFACE_DESC			t_from_desc0	;
	R_CHK					(t_from->GetLevelDesc	(0,&t_from_desc0));
	int levels_exist		= t_from->GetLevelCount();
	int top_width			= t_from_desc0.Width;
	int top_height			= t_from_desc0.Height;
	Reduce					(top_width,top_height,levels_exist,levels_2_skip);

	// Create HW-surface
	if (D3DX_DEFAULT==t_dest_fmt)	t_dest_fmt = t_from_desc0.Format;
	R_CHK					(D3DXCreateTexture(
		HW.pDevice,
		top_width,top_height,
		levels_exist,0,t_dest_fmt,
		D3DPOOL_MANAGED,&t_dest
		));

	// Copy surfaces & destroy temporary
	ID3DTexture2D* T_src= t_from;
	ID3DTexture2D* T_dst= t_dest;

	int		L_src			= T_src->GetLevelCount	()-1;
	int		L_dst			= T_dst->GetLevelCount	()-1;
	for (; L_dst>=0; L_src--,L_dst--)
	{
		// Get surfaces
		IDirect3DSurface9		*S_src, *S_dst;
		R_CHK	(T_src->GetSurfaceLevel	(L_src,&S_src));
		R_CHK	(T_dst->GetSurfaceLevel	(L_dst,&S_dst));

		// Copy
		R_CHK	(D3DXLoadSurfaceFromSurface(S_dst,NULL,NULL,S_src,NULL,NULL,D3DX_FILTER_NONE,0));

		// Release surfaces
		_RELEASE				(S_src);
		_RELEASE				(S_dst);
	}

	// OK
	w						= top_width;
	h						= top_height;
	return					t_dest;
}

template	<class _It>
IC	void	TW_Iterate_1OP
(
 ID3DTexture2D*		t_dst,
 ID3DTexture2D*		t_src,
 const _It				pred
 )
{
	DWORD mips							= t_dst->GetLevelCount();
	R_ASSERT							(mips == t_src->GetLevelCount());
	for (DWORD i = 0; i < mips; i++)	{
		D3DLOCKED_RECT				Rsrc,Rdst;
		D3DSURFACE_DESC				desc,descS;

		t_dst->GetLevelDesc			(i, &desc);
		t_src->GetLevelDesc			(i, &descS);
		VERIFY						(desc.Format==descS.Format);
		VERIFY						(desc.Format==D3DFMT_A8R8G8B8);
		t_src->LockRect				(i,&Rsrc,0,0);
		t_dst->LockRect				(i,&Rdst,0,0);
		for (u32 y = 0; y < desc.Height; y++)	{
			for (u32 x = 0; x < desc.Width; x++)	{
				DWORD&	pSrc	= *(((DWORD*)((BYTE*)Rsrc.pBits + (y * Rsrc.Pitch)))+x);
				DWORD&	pDst	= *(((DWORD*)((BYTE*)Rdst.pBits + (y * Rdst.Pitch)))+x);
				pDst			= pred(pDst,pSrc);
			}
		}
		t_dst->UnlockRect			(i);
		t_src->UnlockRect			(i);
	}
}
template	<class _It>
IC	void	TW_Iterate_2OP
(
 ID3DTexture2D*		t_dst,
 ID3DTexture2D*		t_src0,
 ID3DTexture2D*		t_src1,
 const _It				pred
 )
{
	DWORD mips							= t_dst->GetLevelCount();
	R_ASSERT							(mips == t_src0->GetLevelCount());
	R_ASSERT							(mips == t_src1->GetLevelCount());
	for (DWORD i = 0; i < mips; i++)	{
		D3DLOCKED_RECT				Rsrc0,Rsrc1,Rdst;
		D3DSURFACE_DESC				desc,descS0,descS1;

		t_dst->GetLevelDesc			(i, &desc);
		t_src0->GetLevelDesc		(i, &descS0);
		t_src1->GetLevelDesc		(i, &descS1);
		VERIFY						(desc.Format==descS0.Format);
		VERIFY						(desc.Format==descS1.Format);
		VERIFY						(desc.Format==D3DFMT_A8R8G8B8);
		t_src0->LockRect			(i,&Rsrc0,	0,0);
		t_src1->LockRect			(i,&Rsrc1,	0,0);
		t_dst->LockRect				(i,&Rdst,	0,0);
		for (u32 y = 0; y < desc.Height; y++)	{
			for (u32 x = 0; x < desc.Width; x++)	{
				DWORD&	pSrc0	= *(((DWORD*)((BYTE*)Rsrc0.pBits + (y * Rsrc0.Pitch)))+x);
				DWORD&	pSrc1	= *(((DWORD*)((BYTE*)Rsrc1.pBits + (y * Rsrc1.Pitch)))+x);
				DWORD&	pDst	= *(((DWORD*)((BYTE*)Rdst.pBits  + (y * Rdst.Pitch)))+x);
				pDst			= pred(pDst,pSrc0,pSrc1);
			}
		}
		t_dst->UnlockRect			(i);
		t_src0->UnlockRect			(i);
		t_src1->UnlockRect			(i);
	}
}

IC u32 it_gloss_rev		(u32 d, u32 s)	{	return	color_rgba	(
	color_get_A(s),		// gloss
	color_get_B(d),
	color_get_G(d),
	color_get_R(d)		);
}
IC u32 it_gloss_rev_base(u32 d, u32 s)	{	
	u32		occ		= color_get_A(d)/3;
	u32		def		= 8;
	u32		gloss	= (occ*1+def*3)/4;
	return	color_rgba	(
		gloss,			// gloss
		color_get_B(d),
		color_get_G(d),
		color_get_R(d)
		);
}
IC u32 it_difference	(u32 d, u32 orig, u32 ucomp)	{	return	color_rgba(
	128+(int(color_get_R(orig))-int(color_get_R(ucomp)))*2,		// R-error
	128+(int(color_get_G(orig))-int(color_get_G(ucomp)))*2,		// G-error
	128+(int(color_get_B(orig))-int(color_get_B(ucomp)))*2,		// B-error
	128+(int(color_get_A(orig))-int(color_get_A(ucomp)))*2	);	// A-error	
}
IC u32 it_height_rev	(u32 d, u32 s)	{	return	color_rgba	(
	color_get_A(d),					// diff x
	color_get_B(d),					// diff y
	color_get_G(d),					// diff z
	color_get_R(s)	);				// height
}
IC u32 it_height_rev_base(u32 d, u32 s)	{	return	color_rgba	(
	color_get_A(d),					// diff x
	color_get_B(d),					// diff y
	color_get_G(d),					// diff z
	(color_get_R(s)+color_get_G(s)+color_get_B(s))/3	);	// height
}
*/
ID3DBaseTexture* CRender::texture_load(LPCSTR fRName, u32& ret_msize, bool bStaging,
    u32* out_src_width, u32* out_src_height, u32* out_src_mips, u32* out_src_format, BOOL* out_src_format_known)
{
	//	Moved here just to avoid warning
#ifdef USE_DX11
	D3DX11_IMAGE_INFO IMG;
#else
	D3DX10_IMAGE_INFO IMG;
#endif
	ZeroMemory(&IMG, sizeof(IMG));

	//	Staging control
	static bool bAllowStaging = !RImplementation.o.no_ram_textures;
	bStaging &= bAllowStaging;

	ID3DBaseTexture* pTexture2D = NULL;
	//IDirect3DCubeTexture9*	pTextureCUBE	= NULL;
	string_path fn;
	//u32						dwWidth,dwHeight;
	u32 img_size = 0;
	int img_loaded_lod = 0;
	//D3DFORMAT				fmt;
	u32 mip_cnt = u32(-1);
	//	TRUE only for the "can't find this texture at all" catch-all fallback
	//	below (ed_not_existing_texture) - NOT for the intentional "_bump"
	//	dummy substitutions, which a real load truly reads and which
	//	renderer_texture_source_info (xrRender_console.cpp/dx10Texture.cpp's
	//	own r__tex_lod pairing) already reports as genuine source facts for
	//	the same reason. Gates out_src_* below: the stand-in's own header
	//	must never be reported as if it were the REQUESTED name's source.
	bool src_is_missing_stand_in = false;
	//	TRUE once IMG has actually been parsed from a file. The _DDS: label
	//	below parses it before falling into _DDS_2D/_DDS_CUBE; the bump-
	//	dummy substitution gotos (no_bump_mode1/2, _BUMP_from_base) skip
	//	_DDS: entirely and jump straight into _DDS_2D with IMG still the
	//	zeroed struct from function entry - _DDS_2D's own guard below parses
	//	it from the SAME already-open stream in that case.
	bool img_parsed = false;
	// validation
	R_ASSERT(fRName);
	R_ASSERT(fRName[0]);

	// make file name
	string_path fname;
	xr_strcpy(fname, fRName); //. andy if (strext(fname)) *strext(fname)=0;
	fix_texture_name(fname);
	IReader* S = NULL;
	//if (!FS.exist(fn,"$game_textures$",	fname,	".dds")	&& strstr(fname,"_bump"))	goto _BUMP_from_base;
	if (strstr(fname, "_bump"))
	{
		if (!FS.exist(fn, "$game_textures$", fname, ".dds"))
			goto _BUMP_from_base;
		else if (Core.ParamsData.test(ECoreParams::no_bump_mode2))
		{
			if (strstr(fname, "_bump#"))
			{
				R_ASSERT2(FS.exist(fn,"$game_textures$", "ed\\ed_dummy_bump#", ".dds"), "ed_dummy_bump#");
				S = FS.r_open(fn);
				R_ASSERT2(S, fn);
				img_size = S->length();
				goto _DDS_2D;
			}

			R_ASSERT2(FS.exist(fn,"$game_textures$", "ed\\ed_dummy_bump", ".dds"), "ed_dummy_bump");
			S = FS.r_open(fn);

			R_ASSERT2(S, fn);

			img_size = S->length();
			goto _DDS_2D;
		}
		else if (Core.ParamsData.test(ECoreParams::no_bump_mode1) && strstr(fname, "_bump#"))
		{
			R_ASSERT2(FS.exist(fn,"$game_textures$", "ed\\ed_dummy_bump#", ".dds"), "ed_dummy_bump#");
			S = FS.r_open(fn);
			R_ASSERT2(S, fn);
			img_size = S->length();
			goto _DDS_2D;
		}
	}
	if (FS.exist(fn, "$level$", fname, ".dds")) goto _DDS;
	if (FS.exist(fn, "$game_saves$", fname, ".dds")) goto _DDS;
	if (FS.exist(fn, "$game_textures$", fname, ".dds")) goto _DDS;


#ifdef _EDITOR
	ELog.Msg(mtError,"Can't find texture '%s'",fname);
	return 0;
#else

	Msg("! Can't find texture '%s'", fname);
	R_ASSERT(FS.exist(fn,"$game_textures$", "ed\\ed_not_existing_texture",".dds"));
	src_is_missing_stand_in = true;
	goto _DDS;

	//	Debug.fatal(DEBUG_INFO,"Can't find texture '%s'",fname);

#endif

_DDS:
	{
		// Load and get header

		S = FS.r_open(fn);
#ifdef DEBUG
		Msg						("* Loaded: %s[%d]",fn,S->length());
#endif // DEBUG
		img_size = S->length();
		R_ASSERT(S);
		//R_CHK2					(D3DXGetImageInfoFromFileInMemory	(S->pointer(),S->length(),&IMG), fn);
#ifdef USE_DX11
		R_CHK2(D3DX11GetImageInfoFromMemory(S->pointer(),S->length(), 0, &IMG, 0), fn);
#else
		R_CHK2(D3DX10GetImageInfoFromMemory(S->pointer(),S->length(), 0, &IMG, 0), fn);
#endif
		img_parsed = true;
		//if (IMG.ResourceType	== D3DRTYPE_CUBETEXTURE)			goto _DDS_CUBE;
		if (IMG.MiscFlags & D3D_RESOURCE_MISC_TEXTURECUBE) goto _DDS_CUBE;
		else goto _DDS_2D;

	_DDS_CUBE:
		{
			//R_CHK(D3DXCreateCubeTextureFromFileInMemoryEx(
			//	HW.pDevice,
			//	S->pointer(),S->length(),
			//	D3DX_DEFAULT,
			//	IMG.MipLevels,0,
			//	IMG.Format,
			//	D3DPOOL_MANAGED,
			//	D3DX_DEFAULT,
			//	D3DX_DEFAULT,
			//	0,&IMG,0,
			//	&pTextureCUBE
			//	));

			//	Inited to default by provided default constructor
#ifdef USE_DX11
			D3DX11_IMAGE_LOAD_INFO LoadInfo;
#else
			D3DX10_IMAGE_LOAD_INFO LoadInfo;
#endif
			//LoadInfo.Usage = D3D_USAGE_IMMUTABLE;
			if (bStaging)
			{
				LoadInfo.Usage = D3D_USAGE_STAGING;
				LoadInfo.BindFlags = 0;
				LoadInfo.CpuAccessFlags = D3D_CPU_ACCESS_WRITE;
			}
			else
			{
				LoadInfo.Usage = D3D_USAGE_IMMUTABLE;
				LoadInfo.BindFlags = D3D_BIND_SHADER_RESOURCE;
			}

			LoadInfo.pSrcInfo = &IMG;

#ifdef USE_DX11
			u32* swapped = dds_swap_red_blue(S->pointer(), S->length());
			R_CHK(D3DX11CreateTextureFromMemory(
				HW.pDevice,
				swapped ? swapped : S->pointer(),S->length(),
				&LoadInfo,
				0,
				&pTexture2D,
				0
			));
			xr_free(swapped);
#else
			R_CHK(D3DX10CreateTextureFromMemory(
				HW.pDevice,
				S->pointer(),S->length(),
				&LoadInfo,
				0,
				&pTexture2D,
				0
			));
#endif

			FS.r_close(S);

			// OK
			mip_cnt = IMG.MipLevels;
			ret_msize = calc_texture_size(img_loaded_lod, mip_cnt, img_size);
			//	Same header fields calc_texture_size just read above, handed
			//	back for free - see this function's own declaration comment.
			//	Never for the missing-texture stand-in: its header is not a
			//	fact about the requested name.
			if (!src_is_missing_stand_in)
			{
				if (out_src_width) *out_src_width = IMG.Width;
				if (out_src_height) *out_src_height = IMG.Height;
				if (out_src_mips) *out_src_mips = IMG.MipLevels;
				if (out_src_format) *out_src_format = u32(IMG.Format);
				if (out_src_format_known) *out_src_format_known = TRUE;
			}
			else if (out_src_format_known)
				*out_src_format_known = FALSE;
			return pTexture2D;
		}
	_DDS_2D:
		{
			//	Bump-dummy substitution reached this label directly (see
			//	img_parsed's own comment) - parse IMG now, from the SAME
			//	already-open in-memory stream (S->pointer()/length(): no new
			//	file open, no extra disk I/O), before anything below reads
			//	it. The normal path already set img_parsed at _DDS: above
			//	and never pays for this twice.
			if (!img_parsed)
			{
#ifdef USE_DX11
				R_CHK2(D3DX11GetImageInfoFromMemory(S->pointer(), S->length(), 0, &IMG, 0), fn);
#else
				R_CHK2(D3DX10GetImageInfoFromMemory(S->pointer(), S->length(), 0, &IMG, 0), fn);
#endif
				img_parsed = true;
			}
			// Check for LMAP and compress if needed
			strlwr(fn);


			// Load   SYS-MEM-surface, bound to device restrictions
			//ID3DTexture2D*		T_sysmem;
			//R_CHK2(D3DXCreateTextureFromFileInMemoryEx
			//	(
			//	HW.pDevice,S->pointer(),S->length(),
			//	D3DX_DEFAULT,D3DX_DEFAULT,
			//	IMG.MipLevels,0,
			//	IMG.Format,
			//	D3DPOOL_SYSTEMMEM,
			//	D3DX_DEFAULT,
			//	D3DX_DEFAULT,
			//	0,&IMG,0,
			//	&T_sysmem
			//	), fn);

			img_loaded_lod = get_texture_load_lod(fn);

			//	Inited to default by provided default constructor
#ifdef USE_DX11
			D3DX11_IMAGE_LOAD_INFO LoadInfo;
#else
			D3DX10_IMAGE_LOAD_INFO LoadInfo;
#endif
			LoadInfo.FirstMipLevel = img_loaded_lod;
			LoadInfo.MipLevels = IMG.MipLevels;
			LoadInfo.Width = IMG.Width;
			LoadInfo.Height = IMG.Height;

			if (img_loaded_lod)
			{
				Reduce(LoadInfo.Width, LoadInfo.Height, IMG.MipLevels, img_loaded_lod);
			}

			//LoadInfo.Usage = D3D_USAGE_IMMUTABLE;
			if (bStaging)
			{
				LoadInfo.Usage = D3D_USAGE_STAGING;
				LoadInfo.BindFlags = 0;
				LoadInfo.CpuAccessFlags = D3D_CPU_ACCESS_WRITE;
			}
			else
			{
				LoadInfo.Usage = D3D_USAGE_IMMUTABLE;
				LoadInfo.BindFlags = D3D_BIND_SHADER_RESOURCE;
			}
			LoadInfo.pSrcInfo = &IMG;

         HRESULT textureLoadResult;
#ifdef USE_DX11
			u32* swapped = dds_swap_red_blue(S->pointer(), S->length());
            textureLoadResult = D3DX11CreateTextureFromMemory
								(
									HW.pDevice,swapped ? swapped : S->pointer(),S->length(),
									&LoadInfo,
									0,
									&pTexture2D,
									0
								);
			xr_free(swapped);
#else
            textureLoadResult = D3DX10CreateTextureFromMemory
								(
									HW.pDevice,S->pointer(),S->length(),
									&LoadInfo,
									0,
									&pTexture2D,
									0
									);
#endif
          if (FAILED(textureLoadResult))
			{
				HRESULT deviceRemovedReason = HW.pDevice->GetDeviceRemovedReason();
				Msg("! Texture load HRESULT: 0x%08X; GetDeviceRemovedReason: 0x%08X", (u32)textureLoadResult, (u32)deviceRemovedReason);
			}
			R_CHK2(textureLoadResult, fn);
			FS.r_close(S);
			mip_cnt = IMG.MipLevels;
			// OK
			ret_msize = calc_texture_size(img_loaded_lod, mip_cnt, img_size);
			//	Same header fields calc_texture_size just read above, handed
			//	back for free - see this function's own declaration comment.
			//	Never for the missing-texture stand-in: its header is not a
			//	fact about the requested name.
			if (!src_is_missing_stand_in)
			{
				if (out_src_width) *out_src_width = IMG.Width;
				if (out_src_height) *out_src_height = IMG.Height;
				if (out_src_mips) *out_src_mips = IMG.MipLevels;
				if (out_src_format) *out_src_format = u32(IMG.Format);
				if (out_src_format_known) *out_src_format_known = TRUE;
			}
			else if (out_src_format_known)
				*out_src_format_known = FALSE;
			return pTexture2D;
		}
	}

_BUMP_from_base:
	{
		//Msg			("! auto-generated bump map: %s",fname);
		Msg("! Fallback to default bump map: %s", fname);
		//////////////////
		if (strstr(fname, "_bump#"))
		{
			R_ASSERT2(FS.exist(fn,"$game_textures$", "ed\\ed_dummy_bump#", ".dds"), "ed_dummy_bump#");
			S = FS.r_open(fn);
			R_ASSERT2(S, fn);
			img_size = S->length();
			goto _DDS_2D;
		}
		if (strstr(fname, "_bump"))
		{
			R_ASSERT2(FS.exist(fn,"$game_textures$", "ed\\ed_dummy_bump", ".dds"), "ed_dummy_bump");
			S = FS.r_open(fn);

			R_ASSERT2(S, fn);

			img_size = S->length();
			goto _DDS_2D;
		}
		//////////////////
	}

	return 0;
}
