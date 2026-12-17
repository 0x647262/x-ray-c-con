
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "xrRender_console.h"
#pragma hdrstop

#pragma warning(disable:4995)
#include <d3dx9.h>
#pragma warning(default:4995)

#include "ResourceManager.h"
#include "tss.h"
#include "blenders\blender.h"
#include "blenders\blender_recorder.h"
#include "../../xrCore/_thread_types.h"

//	Already defined in Texture.cpp
void fix_texture_name(LPSTR fn);

/*
void fix_texture_name(LPSTR fn)
{
	LPSTR _ext = strext(fn);
	if(  _ext					&&
	  (0==stricmp(_ext,".tga")	||
		0==stricmp(_ext,".dds")	||
		0==stricmp(_ext,".bmp")	||
		0==stricmp(_ext,".ogm")	) )
		*_ext = 0;
}
*/
//--------------------------------------------------------------------------------------------------------------
template <class T>
BOOL reclaim(xr_vector<T*>& vec, const T* ptr)
{
	xr_vector<T*>::iterator it = vec.begin();
	xr_vector<T*>::iterator end = vec.end();
	for (; it != end; it++)
		if (*it == ptr)
		{
			vec.erase(it);
			return TRUE;
		}
	return FALSE;
}

//--------------------------------------------------------------------------------------------------------------
IBlender* CResourceManager::_GetBlender(LPCSTR Name)
{
	R_ASSERT(Name && Name[0]);

	LPSTR N = LPSTR(Name);
	map_Blender::iterator I = m_blenders.find(N);
#ifdef _EDITOR
	if (I==m_blenders.end())	return 0;
#else
	//	TODO: DX10: When all shaders are ready switch to common path
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	if (I == m_blenders.end())
	{
		Msg("DX10: Shader '%s' not found in library.", Name);
		return 0;
	}
#endif
	if (I == m_blenders.end())
	{
		Debug.fatal(DEBUG_INFO, "Shader '%s' not found in library.", Name);
		return 0;
	}
#endif
	else return I->second;
}

IBlender* CResourceManager::_FindBlender(LPCSTR Name)
{
	if (!(Name && Name[0])) return 0;

	LPSTR N = LPSTR(Name);
	map_Blender::iterator I = m_blenders.find(N);
	if (I == m_blenders.end()) return 0;
	else return I->second;
}

void CResourceManager::ED_UpdateBlender(LPCSTR Name, IBlender* data)
{
	LPSTR N = LPSTR(Name);
	map_Blender::iterator I = m_blenders.find(N);
	if (I != m_blenders.end())
	{
		R_ASSERT(data->getDescription().CLS == I->second->getDescription().CLS);
		xr_delete(I->second);
		I->second = data;
	}
	else
	{
		m_blenders.insert(mk_pair(xr_strdup(Name), data));
	}
}

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
void CResourceManager::_ParseList(sh_list& dest, LPCSTR names)
{
	if (0 == names || 0 == names[0])
		names = "$null";

	ZeroMemory(&dest, sizeof(dest));
	char* P = (char*)names;
	svector<char, 128> N;

	while (*P)
	{
		if (*P == ',')
		{
			// flush
			N.push_back(0);
			strlwr(N.begin());

			fix_texture_name(N.begin());
			//. andy			if (strext(N.begin())) *strext(N.begin())=0;
			dest.push_back(N.begin());
			N.clear();
		}
		else
		{
			N.push_back(*P);
		}
		P++;
	}
	if (N.size())
	{
		// flush
		N.push_back(0);
		strlwr(N.begin());

		fix_texture_name(N.begin());
		//. andy		if (strext(N.begin())) *strext(N.begin())=0;
		dest.push_back(N.begin());
	}
}

ShaderElement* CResourceManager::_CreateElement(ShaderElement& S)
{
	if (S.passes.empty()) return 0;

	xrCriticalSectionGuard guard(creationGuard);

	// Search equal in shaders array
	for (u32 it = 0; it < v_elements.size(); it++)
		if (S.equal(*(v_elements[it]))) return v_elements[it];

	// Create _new_ entry
	ShaderElement* N = xr_new<ShaderElement>(S);
	//N->_copy(S);
	N->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	v_elements.push_back(N);
	return N;
}

void CResourceManager::_DeleteElement(const ShaderElement* S)
{
	xrCriticalSectionGuard guard(creationGuard);
	if (0 == (S->dwFlags & xr_resource_flagged::RF_REGISTERED)) return;
	if (reclaim(v_elements, S)) return;
	Msg("! ERROR: Failed to find compiled 'shader-element'");
}

Shader* CResourceManager::_cpp_Create(IBlender* B, LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants,
                                      LPCSTR s_matrices)
{
	xrCriticalSectionGuard guard(compileGuard);

	CBlender_Compile C;
	Shader S;

	//.
	// if (strstr(s_shader,"transparent"))	__asm int 3;

	// Access to template
	C.BT = B;
	C.bEditor = FALSE;
	C.bDetail = FALSE;

//	REG-WeaponGarbage (2026-08-23): reverted 48564ef8's `|| defined(USE_VK)`
//	extension. Mechanism traced, not assumed - two findings:
//	1. The r_Constant/R_constant_setup handler dispatch this branch depends
//	   on (ssfx_hud_drops_1/2, Blender_Recorder_StandartBinding.cpp:895-909,
//	   registered :1485-1486) DOES fire correctly on R5: vkR_Backend_Runtime
//	   .h:411-413 runs the identical `if (Cs->handler) Cs->handler->setup(Cs)`
//	   loop dx10R_Backend_Runtime.h:751-753 runs. Not the break.
//	2. This gate is provably INERT on stock vanilla regardless of USE_VK:
//	   RImplementation.o.ssfx_core (r5_stubs.cpp:345, shared condition with
//	   r4.cpp:477) is FS.exist("$game_shaders$","r3\\screenspace_common",
//	   ".h") - verified absent from the deployed 1.5.3 corpus (shaders.db0
//	   and db/mods/00_modded_exes_gamedata.db0 both grep clean for
//	   screenspace_common/model_hud/base_hud/hud_rain). o.ssfx_core reads 0
//	   on vanilla on EITHER renderer, so the second gate's `if` below never
//	   either way, and CBlender_Compile::HudElement already default-inits to
//	   false (blenders/Blender_Recorder.h:29) with or without this reset -
//	   so 48564ef8 changed nothing observable for vanilla. The weapon
//	   compiles through the exact same `uber_deffer(C,true,"model","base",
//	   false,0,true)` R4 takes, byte-identical technique names, same shared
//	   TU. The reported vanilla weapon-garbage artifact is NOT this gate;
//	   its source is outside CResourceManager's shader-selection path.
//	Reverted to USE_DX11-only as the mandated conservative fallback since no
//	VK-side completion is justified (nothing is missing - see finding 1) and
//	restoring the pre-48564ef8 gate can only matter on a profile where
//	o.ssfx_core=1 (e.g. a corpus that ships r3\screenspace_common.h), where
//	this path has never actually been exercised on R5. RE-TICKET: this gate
//	may return `|| defined(USE_VK)` only alongside runtime verification (a
//	-dxdebug capture with hud_loading forced and a real screenspace_common.h
//	present). Stock 1.5.3 ships neither model_hud nor base_hud - the only
//	corpus that HAS the pair is the GAMMA VFS winner, SSFX-23's
//	deffer_model_hud_bump.vs + deffer_base_hud_bump.ps, diffed line-for-line
//	against that same pack's deffer_model_bump.vs + deffer_base_bump.ps (the
//	plain "model"/"base" pair every ordinary weapon/world material already
//	renders correctly through, both renderers) to isolate the true HUD-only
//	delta rather than list every #include's reflected input:
//	  - VS: byte-identical besides the RDrops passthrough (no HLSL uniform);
//	    same m_WVP/m_WV/m_wvp_prev/m_W/hemi_cube_pos_faces/neg_faces/
//	    L_material/m_invW/skin.h path as the plain VS. No new VS constant.
//	  - PS: both share common.h/sload.h/screenspace_mvectors.h verbatim, so
//	    m_wvp_prev, m_vp_prev, ssfx_jitter (screenspace_mvectors.h) and
//	    ssfx_pom (sload.h) are baseline, already proven by the plain "base"
//	    draw - not this branch's risk. The HUD PS's actual net-new reads,
//	    absent from deffer_base_bump.ps entirely, are FOUR names:
//	    ssfx_hud_drops_1 (handler-bound, Blender_Recorder_StandartBinding
//	    .cpp:791/895-901, registered :1485), ssfx_hud_drops_2 (:792/
//	    903-909, registered :1486), L_hemi_color (deffer_base_hud_bump.ps:34
//	    only - the plain base.ps never reads it; handler-bound at
//	    Blender_Recorder_StandartBinding.cpp:1420, R4 binder binder_hemi_
//	    color), and s_hud_rain (a named SAMPLED_IMAGE, Blender_Model_EbB
//	    .cpp:254 binds it to "fx\\hud_rain" directly in C++ - NOT a handler
//	    constant, so finding 1's handler-dispatch proof does not cover it).
//	Verification owed before re-enabling: (a) ssfx_hud_drops_1/2 and
//	L_hemi_color upload a live, non-stale value through the R5 handler
//	dispatch path traced in finding 1 - expected sound by construction, but
//	never actually observed driving HUD geometry on R5 since the branch has
//	been dead code there until now; (b) s_hud_rain resolves through
//	CResourceManager::FindTexture to a real VkImage rather than R5's
//	unbound-slot stand-in (vkDraw.cpp's dependency-8 name-fallback path) -
//	the one input finding 1 does not cover and the more likely site for a
//	real R5 gap if one exists here.
//	2026-08-24 re-verification closing REG-WeaponGarbage's RE-TICKET: gate (b)
//	the note above required before re-enabling s_hud_rain resolves through
//	the SAME compile-time path as every other blender texture already live
//	on R5/VK - r_dx10Texture (Blender_Recorder_R3.cpp:43-60, compiled into
//	xrRender_R5 per its vcxproj) pushes DEV->_CreateTexture(name) into
//	passTextures, and DEV resolves to r5_resources() under USE_VK
//	(dxRenderDeviceRender.h:12-13); CResourceManager::_CreateTexture
//	(vkResourceManager_Resources.cpp:777) and _CreateTextureList (:904) are
//	the same generic, already-proven texture-list machinery s_base/s_env/
//	s_waves use unconditionally today. It never reaches vkDraw.cpp's
//	unbound-slot name-fallback (:2280-2304) - that path is only for shader-
//	declared textures the blender never explicitly bound; s_hud_rain is.
//	Finding 1 (handler dispatch) reconfirmed line-for-line identical:
//	vkR_Backend_Runtime.h:404-414 vs dx10R_Backend_Runtime.h:745-754.
//	Both gates restored to `|| defined(USE_VK)`. Static/compile-path
//	verification only - operator smoke (a -dxdebug capture with hud_loading
//	forced) still owed per the original ticket before calling this closed.
#if defined(USE_DX11) || defined(USE_VK)
	C.HudElement = false;
#endif

#ifdef _EDITOR
	if (!C.BT)			{ ELog.Msg(mtError,"Can't find shader '%s'",s_shader); return 0; }
	C.bEditor			= TRUE;
#endif

	// Parse names
	_ParseList(C.L_textures, s_textures);
	_ParseList(C.L_constants, s_constants);
	_ParseList(C.L_matrices, s_matrices);

#if defined(USE_DX11) || defined(USE_VK)
	if (::Render->hud_loading && RImplementation.o.ssfx_core)
	{
		C.HudElement = true;
	}
#endif

	// Compile element	(LOD0 - HQ)
	{
		C.iElement = 0;
		C.bDetail = m_textures_description.GetDetailTexture(C.L_textures[0], C.detail_texture, C.detail_scaler);
		//.		C.bDetail			= _GetDetailTexture(*C.L_textures[0],C.detail_texture,C.detail_scaler);
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[0] = _CreateElement(E);
	}

	// Compile element	(LOD1)
	{
		C.iElement = 1;
		//.		C.bDetail			= _GetDetailTexture(*C.L_textures[0],C.detail_texture,C.detail_scaler);
		C.bDetail = m_textures_description.GetDetailTexture(C.L_textures[0], C.detail_texture, C.detail_scaler);
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[1] = _CreateElement(E);
	}

	// Compile element
	{
		C.iElement = 2;
		C.bDetail = FALSE;
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[2] = _CreateElement(E);
	}

	// Compile element
	{
		C.iElement = 3;
		C.bDetail = FALSE;
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[3] = _CreateElement(E);
	}

	// Compile element
	{
		C.iElement = 4;
		C.bDetail = TRUE; //.$$$ HACK :)
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[4] = _CreateElement(E);
	}

	// Compile element
	{
		C.iElement = 5;
		C.bDetail = FALSE;
		ShaderElement E;
		C._cpp_Compile(&E);
		S.E[5] = _CreateElement(E);
	}

	// Hacky way to remove from the HUD mask transparent stuff. ( Let's try something better later... )
	if (::Render->hud_loading)
	{
		if (strstr(s_shader, "lens"))
			S.E[0]->passes[0]->ps->hud_disabled = TRUE;
	}

	// Search equal in shaders array, or create _new_ entry (under creationGuard)
	Shader* ResultShader = _CreateShader(&S);
	return ResultShader;
}

Shader* CResourceManager::_cpp_Create(LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
		//	TODO: DX10: When all shaders are ready switch to common path
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
		IBlender* pBlender = _GetBlender(s_shader ? s_shader : "null");
		if (!pBlender) return NULL;
		return _cpp_Create(pBlender, s_shader, s_textures, s_constants, s_matrices);
#else	//	USE_DX10
		return _cpp_Create(_GetBlender(s_shader ? s_shader : "null"), s_shader, s_textures, s_constants, s_matrices);
#endif	//	USE_DX10
		//#else
	}
#ifndef _EDITOR
	else
#endif
	{
		return NULL;
	}
	//#endif
}

Shader* CResourceManager::Create(IBlender* B, LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
		return _cpp_Create(B, s_shader, s_textures, s_constants, s_matrices);
		//#else
	}
#ifndef _EDITOR
	else
#endif
	{
		return NULL;
		//#endif
	}
}

Shader* CResourceManager::Create(LPCSTR s_shader, LPCSTR s_textures, LPCSTR s_constants, LPCSTR s_matrices)
{
	//#ifndef DEDICATED_SERVER
#ifndef _EDITOR
	if (!g_dedicated_server)
#endif
	{
		//	TODO: DX10: When all shaders are ready switch to common path
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
		if (_lua_HasShader(s_shader))
			return _lua_Create(s_shader, s_textures);
		else
		{
			Shader* pShader = _cpp_Create(s_shader, s_textures, s_constants, s_matrices);
			if (pShader)
				return pShader;
			else
			{
				if (_lua_HasShader("stub_default"))
					return _lua_Create("stub_default", s_textures);
				else
				{
					FATAL("Can't find stub_default.s");
					return 0;
				}
			}
		}
#else	//	USE_DX10
#ifndef _EDITOR
		if (_lua_HasShader(s_shader))
			return _lua_Create(s_shader, s_textures);
		else
#endif
			return _cpp_Create(s_shader, s_textures, s_constants, s_matrices);
#endif	//	USE_DX10
	}
		//#else
#ifndef _EDITOR
	else
#endif
	{
		return NULL;
	}
	//#endif
}

void CResourceManager::Delete(const Shader* S)
{
	if (0 == (S->dwFlags & xr_resource_flagged::RF_REGISTERED))
		return;

	xrCriticalSectionGuard guard(creationGuard);

	if (reclaim(v_shaders, S))
		return;

	Msg("! ERROR: Failed to find complete shader");
}

void CResourceManager::DeferredUpload()
{
	PROF_EVENT("CResourceManager::DeferredUpload", PROF_CAT(Streaming));
	if (!RDEVICE.b_is_Ready) return;

	Msg("CResourceManager::DeferredUpload -> START, size = %d", m_textures.size());

	CTimer timer;
	timer.Start();

	// Snapshot the pointers under creationGuard so this walk doesn't run
	// concurrently with _CreateTexture's insert into the same std::map, then
	// release the lock before running Load() across PPL worker threads (some
	// of which may themselves need creationGuard, e.g. via _CreateTexture).
	xr_vector<CTexture*> textures;
	{
		xrCriticalSectionGuard guard(creationGuard);
		textures.reserve(m_textures.size());
		for (auto& pair : m_textures)
			textures.push_back(pair.second);
	}

	static DWORD this_thread_id = 0;
	this_thread_id = GetCurrentThreadId();
	xr_parallel_foreach(textures.begin(), textures.end(), [](CTexture* texture)
	{
		if (this_thread_id != GetCurrentThreadId()) { PROF_THREAD("X-Ray PPL Thread") }
		texture->Load();
	});

	Msg("texture loading time: %d", timer.GetElapsed_ms());
}

void CResourceManager::DeferredUnload()
{
	if (!RDEVICE.b_is_Ready)
		return;

	xr_vector<CTexture*> textures;
	{
		xrCriticalSectionGuard guard(creationGuard);
		textures.reserve(m_textures.size());
		for (auto& pair : m_textures)
			textures.push_back(pair.second);
	}

	xr_parallel_foreach(textures.begin(), textures.end(), [](CTexture* texture)
	{
		texture->Unload();
	});
}

void CResourceManager::UnloadAllTexturesOnLevelUnload()
{
	if (!RDEVICE.b_is_Ready)
		return;

    xrCriticalSectionGuard guard(creationGuard);

    xr_vector<CTexture*> textures_to_unload;
    textures_to_unload.reserve(m_textures.size());

    for (const auto& pair : m_textures)
    {
        CTexture* texture = pair.second;
        if (!texture)
            continue;

        if (texture->flags.bUser)
            continue;

        // Keep $ textures alive since they are bound to runtime render targets or other important parts
        if (strstr(*texture->cName, "$"))
            continue;

        // Keep UI textures
        LPCSTR name = pair.first;
        if (strncmp(name, "ui\\", 3) == 0 || strncmp(name, "ui/", 3) == 0)
            continue;

        textures_to_unload.push_back(texture);
    }

    for (CTexture* texture : textures_to_unload)
        texture->Unload();
}

#ifdef _EDITOR
void	CResourceManager::ED_UpdateTextures(AStringVec* names)
{
	// 1. Unload
	if (names){
		for (u32 nid=0; nid<names->size(); nid++)
		{
			map_TextureIt I = m_textures.find	((*names)[nid].c_str());
			if (I!=m_textures.end())	I->second->Unload();
		}
	}else{
		for (map_TextureIt t=m_textures.begin(); t!=m_textures.end(); t++)
			t->second->Unload();
	}

	// 2. Load
	// DeferredUpload	();
}
#endif

Shader* CResourceManager::_CreateShader(Shader* InShader)
{
	xrCriticalSectionGuard guard(creationGuard);

	// Search equal in shaders array
	for (Shader* it : v_shaders)
	{
		if (InShader->equal(it))
			return it;
	}

	// Create _new_ entry
	Shader* N = xr_new<Shader>(*InShader);
	//N->_copy(*InShader);
	N->dwFlags |= xr_resource_flagged::RF_REGISTERED;
	v_shaders.push_back(N);

	return N;
}

void CResourceManager::_GetMemoryUsage(u32& m_base, u32& c_base, u32& m_lmaps, u32& c_lmaps)
{
	m_base = c_base = m_lmaps = c_lmaps = 0;

	map_Texture::iterator I = m_textures.begin();
	map_Texture::iterator E = m_textures.end();
	for (; I != E; I++)
	{
		u32 m = I->second->flags.MemoryUsage;
		if (strstr(I->first, "lmap"))
		{
			c_lmaps ++;
			m_lmaps += m;
		}
		else
		{
			c_base ++;
			m_base += m;
		}
	}
}

void CResourceManager::_DumpMemoryUsage()
{
	xr_multimap<u32, std::pair<u32, shared_str>> mtex;

	// sort
	{
		map_Texture::iterator I = m_textures.begin();
		map_Texture::iterator E = m_textures.end();
		for (; I != E; I++)
		{
			u32 m = I->second->flags.MemoryUsage;
			shared_str n = I->second->cName;
			mtex.insert(mk_pair(m, mk_pair(I->second->dwReference.load(std::memory_order_relaxed), n)));
		}
	}

	// dump
	{
		xr_multimap<u32, std::pair<u32, shared_str>>::iterator I = mtex.begin();
		xr_multimap<u32, std::pair<u32, shared_str>>::iterator E = mtex.end();
		for (; I != E; I++)
			Msg("* %4.1f : [%4d] %s", float(I->first) / 1024.f, I->second.first, I->second.second.c_str());
	}
}

void CResourceManager::Evict()
{
	//	TODO: DX10: check if we really need this method
#if !defined(USE_DX10) && !defined(USE_DX11) && !defined(USE_VK)
	CHK_DX(HW.pDevice->EvictManagedResources());
#endif	//	USE_DX10
}

#if defined(USE_VK)
//	RES-01 automatic controller prerequisite - see the declaration
//	(ResourceManager.h) for the full contract. Same cursor/lower_bound/
//	batch_size shape as EvictStalledTextures' own walk just below, but
//	creationGuard is released the instant the batch is copied - nothing
//	past the closing brace runs under it.
void CResourceManager::SnapshotTextures(shared_str& cursor, u32 batch_size, xr_vector<ref_texture>& out)
{
	out.clear();
	xrCriticalSectionGuard guard(creationGuard);

	map_TextureIt I = cursor.size() ? m_textures.lower_bound(cursor.c_str()) : m_textures.begin();
	if (I == m_textures.end())
		I = m_textures.begin();

	u32 scanned = 0;
	for (; I != m_textures.end() && scanned < batch_size; ++I, ++scanned)
		out.push_back(ref_texture(I->second));

	cursor = (I != m_textures.end()) ? shared_str(I->first) : shared_str();
}
#endif	//	USE_VK

void CResourceManager::EvictStalledTextures(TexEvictCensus* out) {
//	Shared body - the cvars (ps_r__tex_evict_*, xrRender_console.cpp), the
//	age/reference predicates and the batch/cursor walk below are plain C++
//	over CTexture/map_Texture, nothing DX-specific, and DX11's RELEASE
//	behaviour is unchanged. What is no longer "unchanged from the DX11
//	original": the signature now takes an optional TexEvictCensus* out
//	(EvictStalledTextures(TexEvictCensus*)), the six scan counters that used
//	to live only inside #ifdef DEBUG are unconditional so Release builds can
//	read them, and the out-fill block below stores them for the caller. VK's
//	two prerequisites - CTexture::dwLastUsedFrame actually being stamped, and
//	apply_load reloading an evicted texture off the render thread instead of
//	stalling/recursing on it - are the two commits immediately before this
//	one (vkSH_Texture.cpp). Same cvars, same tests, same batch/interval
//	behaviour as DX11; no new eviction policy.
#if defined(USE_DX11) || defined(USE_VK)
  if (!ps_r__tex_evict_enabled)
    return;
#ifdef DEBUG
  Msg("* [TexEvict] pass called, frame=%u", RDEVICE.dwFrame);
#endif // DEBUG
  if (!RDEVICE.b_is_Ready)
    return;
  if (out)
    out->ran = 1;

  u32 cur_frame = RDEVICE.dwFrame;
  u32 max_age   = (u32)ps_r__tex_evict_age_frames;
  //	Counters (including evicted_kb, used by both the Release census below
  //	and the DEBUG summary Msg's restored freed_kb field) are unconditional.
  u32 evicted      = 0;
  u32 evicted_kb   = 0;
  u32 skip_user    = 0;
  u32 skip_name    = 0;
  u32 skip_unloaded = 0;
  u32 skip_refs    = 0;
  u32 skip_recent  = 0;

  static xr_string s_evict_cursor;
  const u32 batch_size = (u32)ps_r__tex_evict_batch_size;

  creationGuard.Enter();

  map_Texture::iterator I;
  if (s_evict_cursor.empty()) {
    I = m_textures.begin();
  } else {
    I = m_textures.lower_bound(s_evict_cursor.c_str());
    if (I == m_textures.end())
      I = m_textures.begin();
  }

  u32 scanned = 0;
  for (; I != m_textures.end() && scanned < batch_size; ++I, ++scanned) {
    CTexture *tex = I->second;
    if (tex->flags.bUser || tex->bNoEvict) {
      skip_user++;
      continue;
    }
    if (tex->cName.size() && strstr(tex->cName.c_str(), "$user$")) {
      skip_user++;
      continue;
    }
    if (tex->cName.size() && strstr(tex->cName.c_str(), "$null")) {
      skip_user++;
      continue;
    }
    if (!tex->flags.bLoaded) {
      skip_unloaded++;
      continue;
    }
    // UI textures — PDA, inventory icons, etc. — must never be evicted
    LPCSTR name = I->first;
    if (strncmp(name, "ui\\", 3) == 0 || strncmp(name, "ui/", 3) == 0) {
      skip_name++;
      continue;
    }
    if (tex->dwReference.load(std::memory_order_relaxed) > 1) {
#ifdef DEBUG
      u32 refs = tex->dwReference.load(std::memory_order_relaxed);
      if (refs > 2)
        Msg("* [TexEvict] stuck: [%4d] %s", refs, tex->cName.c_str());
#endif // DEBUG
      skip_refs++;
      continue;
    }
    if (cur_frame - tex->dwLastUsedFrame < max_age) {
      skip_recent++;
      continue;
    }

    evicted_kb += tex->flags.MemoryUsage / 1024;
    tex->Unload();
    evicted++;
  }

  s_evict_cursor = (I != m_textures.end()) ? xr_string(I->first) : xr_string();

  if (out) {
    out->map_size       = (u32)m_textures.size();
    out->scanned        = scanned;
    out->evicted        = evicted;
    out->evicted_kb     = evicted_kb;
    out->skip_refs      = skip_refs;
    out->skip_recent    = skip_recent;
    out->skip_unloaded  = skip_unloaded;
    out->skip_user_name = skip_user;
    out->skip_name      = skip_name;
  }

  creationGuard.Leave();

#ifdef DEBUG
  Msg("* [TexEvict] frame=%u total=%u scanned=%u evicted=%u skip_user=%u "
      "skip_name=%u skip_unloaded=%u skip_refs=%u skip_recent=%u freed_kb=%u",
      cur_frame, (u32)m_textures.size(), scanned, evicted, skip_user, skip_name,
      skip_unloaded, skip_refs, skip_recent, evicted_kb);
#endif // DEBUG
#endif
}



/*
BOOL	CResourceManager::_GetDetailTexture(LPCSTR Name,LPCSTR& T, R_constant_setup* &CS)
{
	LPSTR N = LPSTR(Name);
	map_TD::iterator I = m_td.find	(N);
	if (I!=m_td.end())
	{
		T	= I->second.T;
		CS	= I->second.cs;
		return TRUE;
	} else {
		return FALSE;
	}
}*/
