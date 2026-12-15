// DetailManager.h: interface for the CDetailManager class.
//
//////////////////////////////////////////////////////////////////////

#ifndef DetailManagerH
#define DetailManagerH
#pragma once

#include "../../xrCore/xrpool.h"
#include "detailformat.h"
#include "detailmodel.h"
#if defined(USE_VK)
//	`light` is only ever passed through here (hw_Render takes one so the shadow
//	pass can reject by range) and never dereferenced. Including light.h would
//	drag in the dsgraph manager and the light package, neither of which R5
//	builds, so the declaration is all that is wanted.
class light;

//	W5-D3 details-split window counters (-dxdebug only). Defined and flushed in
//	xrRenderVK/vkDetailManager_VS.cpp (the VK-only file), written from here
//	and from DetailManager.cpp / DetailManager_CACHE.cpp, all behind RenderDebug::Enabled().
//	Render thread, except cell_*/decomp which the MT_CALC worker may bump
//	(serialised by m_mt_calc_guard; the window flush does not lock it, so a
//	count can land one window late - acceptable for a diagnostic).
#if defined(USE_VK)
#	include "RenderDebug.h"
#endif
struct SVkDetailsD3
{
	u64 mt_ticks = 0; // QPC ticks of Render()'s MT_CALC() call
	u32 frames = 0; // Render() calls that reached the MT_CALC bracket (window denominator)
	u32 mt_hit = 0, mt_wait = 0, mt_inline = 0, mt_skip = 0; // exclusive per-frame classes
	u32 cell_stay = 0, cell_move = 0; // computed frames: eye cell == cache_cx/cz, or not
	u32 decomp = 0; // slots decompressed by cache_Update
	u64 pack_ticks = 0; // hw_Render_dump instance pack + get_ConstantDirect, submit excluded
	u64 submit_ticks = 0; // hw_Render_dump RCache.Render() calls
	u64 ring_bytes = 0; // ConstantRingVK bytes written across hw_Render_dump calls
};
extern SVkDetailsD3 g_vk_details_d3;
#else
#include "light.h"
#endif

#ifdef _EDITOR
//.	#include	"ESceneClassList.h"
	const int	dm_max_decompress	= 14;
	class CCustomObject;
	typedef u32	ObjClassID;

    typedef xr_list<CCustomObject*> 		ObjectList;
    typedef ObjectList::iterator 			ObjectIt;
    typedef xr_map<ObjClassID,ObjectList> 	ObjectMap;
    typedef ObjectMap::iterator 			ObjectPairIt;

#else
const int dm_max_decompress = 7;
#endif
//const int		dm_size				= 24;								//!
const int dm_cache1_count = 4; // 
//const int 		dm_cache1_line		= dm_size*2/dm_cache1_count;		//! dm_size*2 must be div dm_cache1_count
const int dm_max_objects = 16383; // v4 14-bit id range (0x3FFF reserved for empty)
const int dm_obj_in_slot = 4;
//const int		dm_cache_line		= dm_size+1+dm_size;
//const int		dm_cache_size		= dm_cache_line*dm_cache_line;
//const float		dm_fade				= float(2*dm_size)-.5f;
const float dm_slot_size = DETAIL_SLOT_SIZE;


//AVO: detail radius
#include "../../build_config_defines.h"
#ifdef DETAIL_RADIUS
const u32 dm_max_cache_size = 62001 * 2; // assuming max dm_size = 124
extern u32 dm_size;
extern u32 dm_cache1_line;
extern u32 dm_cache_line;
extern u32 dm_cache_size;
extern float dm_fade;
extern u32 dm_current_size; //				= iFloor((float)ps_r__detail_radius/4)*2;				//!
extern u32 dm_current_cache1_line;
//		= dm_current_size*2/dm_cache1_count;		//! dm_current_size*2 must be div dm_cache1_count
extern u32 dm_current_cache_line; //		= dm_current_size+1+dm_current_size;
extern u32 dm_current_cache_size; //		= dm_current_cache_line*dm_current_cache_line;
extern float dm_current_fade; //				= float(2*dm_current_size)-.5f;
extern float ps_current_detail_density;
extern float ps_current_detail_height;
#else
const int		dm_size = 24;								//!
const int 		dm_cache1_line = dm_size * 2 / dm_cache1_count;		//! dm_size*2 must be div dm_cache1_count
const int		dm_cache_line = dm_size + 1 + dm_size;
const int		dm_cache_size = dm_cache_line * dm_cache_line;
const float		dm_fade = float(2 * dm_size) - .5f;
#endif


class ECORE_API CDetailManager
{
public:

	float fade_distance = 99999;
	Fvector light_position;
	//	LIGHT-03a: carries the casting light's range
	//	alongside light_position, so a per-instance reject can compare against
	//	the real range instead of guessing from fade_distance. Additive-only -
	//	default leaves every existing (non-R5) caller's behaviour untouched,
	//	since nothing else ever writes or reads this field.
	float light_range = 99999;
	//	Rank 41: the sector-visible counterpart of light_range immediately
	//	above - R4's dx10DetailManager_VS.cpp:298-305 rejects a shadow-pass
	//	instance when `!L->GMLight.is_sector_visible(pOutdoorSector)`
	//	(is pOutdoorSector portal-reachable from this light's own traverse
	//	seed, not merely equal to it), in addition to the per-instance
	//	range test. R5 has no GMLight to dereference (rule 13, same reason
	//	light_range exists instead of `light*`) - the caller resolves the
	//	light's own seed sector (CLight_R5::resolve_smap_sector()), runs
	//	the SAME TraverseSectors walk it already pays for the static-
	//	caster gather, and writes whether that walk actually reached
	//	pOutdoorSector here (r5.cpp's render_smap_static_cached /
	//	m_static_caster_sector_visible). Defaults true: every existing
	//	(non-R5) caller's behaviour is unchanged, and a caller that never
	//	sets this (R5's non-shadow scene pass) still admits every instance
	//	exactly as before.
	bool light_sector_visible = true;

	void details_clear();

	struct SlotItem
	{
		// один кустик
		float scale;
		Fmatrix mRotY;
		Fmatrix mRotY_calculated;
		u32 vis_ID; // индекс в visibility списке он же тип [не качается, качается1, качается2]
		float c_hemi;
		float c_sun;
		float distance;
		Fvector position;
		Fvector normal;
		float alpha;
		float alpha_target;
#if RENDER==R_R1
		Fvector c_rgb;
#endif
	};

	DEFINE_VECTOR(SlotItem*, SlotItemVec, SlotItemVecIt);

	struct SlotPart
	{
		// 
		u32 id; // ID модельки
		SlotItemVec items; // список кустиков
		SlotItemVec r_items[3]; // список кустиков for render
	};

	enum SlotType
	{
		stReady = 0,
		// Ready to use
		stPending,
		// Pending for decompression

		stFORCEDWORD = 0xffffffff
	};

	struct Slot
	{
		// распакованый слот размером DETAIL_SLOT_SIZE
		struct
		{
			u32 empty :1;
			u32 type :1;
			u32 frame :30;
		};

		int sx, sz; // координаты слота X x Y
		vis_data vis; // 
		SlotPart G[dm_obj_in_slot]; // 
		bool hidden;

		Slot()
		{
			frame = 0;
			empty = 1;
			type = stReady;
			sx = sz = 0;
			vis.clear();
		}
	};

	struct CacheSlot1
	{
		u32 empty;
		vis_data vis;
		Slot** slots[dm_cache1_count * dm_cache1_count];

		CacheSlot1()
		{
			empty = 1;
			vis.clear();
		}
	};

	typedef xr_vector<xr_vector<SlotItemVec*>> vis_list;
	typedef xr_vector<CDetail*> DetailVec; // dynamic; 14-bit id range enforced at Load()
	typedef DetailVec::iterator DetailIt;
	typedef poolSS<SlotItem, 4096> PSS;
public:
	int dither [16][16];
public:
	// swing values
	struct SSwingValue
	{
		float rot1;
		float rot2;
		float amp1;
		float amp2;
		float speed;
		void lerp(const SSwingValue& v1, const SSwingValue& v2, float factor);
	};

	SSwingValue swing_desc[2];
	SSwingValue swing_current;
	float m_time_rot_1;
	float m_time_rot_2;
	float m_time_pos;
	float m_global_time_old;
public:
	IReader* dtFS;
	DetailHeader dtH;
	DetailSlot* dtSlots; // note: pointer into VFS
	DetailSlot DS_empty;

public:
	DetailVec objects;
	vis_list m_visibles [3]; // 0=still, 1=Wave1, 2=Wave2

#ifndef _EDITOR
	xrXRC xrc;
#endif
	//AVO: detail draw raius
	//CacheSlot1 					cache_level1[dm_cache1_line][dm_cache1_line];
	//Slot*							cache		[dm_cache_line][dm_cache_line];	// grid-cache itself
	//svector<Slot*,dm_cache_size>	cache_task;									// non-unpacked slots
	//Slot							cache_pool	[dm_cache_size];				// just memory for slots

#ifdef DETAIL_RADIUS
	CacheSlot1** cache_level1;
	Slot*** cache; // grid-cache itself
	svector<Slot*, dm_max_cache_size> cache_task; // non-unpacked slots
	Slot* cache_pool; // just memory for slots
#else
    CacheSlot1 						cache_level1[dm_cache1_line][dm_cache1_line];
    Slot*							cache[dm_cache_line][dm_cache_line];	// grid-cache itself
    svector<Slot*, dm_cache_size>	cache_task;									// non-unpacked slots
    Slot							cache_pool[dm_cache_size];				// just memory for slots*/
#endif

	int cache_cx;
	int cache_cz;

	PSS poolSI; // pool из которого выделяются SlotItem

	void UpdateVisibleM();
	void UpdateVisibleS();
public:
#ifdef _EDITOR
	virtual ObjectList* 			GetSnapList		()=0;
#endif

#if defined(USE_VK)
	//	R5 carries no CHWCaps, and there is no fixed-function path to fall back
	//	to anyway - the constant-driven batched path is the only one it has.
	IC bool UseVS() { return true; }
#else
	IC bool UseVS() { return HW.Caps.geometry_major >= 1; }
#endif

	// Software processor
	ref_geom soft_Geom;
	void soft_Load();
	void soft_Unload();
	void soft_Render();

	// Hardware processor
	ref_geom hw_Geom;
	u32 hw_BatchSize;
	ID3DVertexBuffer* hw_VB;
	ID3DIndexBuffer* hw_IB;
	ref_constant hwc_consts;
	ref_constant hwc_wave;
	ref_constant hwc_wind;
	ref_constant hwc_array;
	ref_constant hwc_s_consts;
	ref_constant hwc_s_xform;
	ref_constant hwc_s_array;
	void hw_Load();
	void hw_Load_Geom();
	void hw_Load_Shaders();
	void hw_Unload();
	void hw_Render(light* L = nullptr);
#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	void hw_Render_dump(const Fvector4 &consts, const Fvector4 &wave, const Fvector4 &wind, const Fvector4& prev_wave, const Fvector4& prev_wind, u32 var_id, u32 lod_id, light* L = nullptr);
#else	//	USE_DX10
	void hw_Render_dump(ref_constant array, u32 var_id, u32 lod_id, u32 c_base, light* L = nullptr);
#endif	//	USE_DX10

public:
	// get unpacked slot
	DetailSlot& QueryDB(int sx, int sz);

	void cache_Initialize();
	void cache_Update(int sx, int sz, Fvector& view, int limit);
	void cache_Task(int gx, int gz, Slot* D);
	Slot* cache_Query(int sx, int sz);
	void cache_Decompress(Slot* D);
	BOOL cache_Validate();
	// cache grid to world
	int cg2w_X(int x) { return cache_cx - dm_size + x; }
	int cg2w_Z(int z) { return cache_cz - dm_size + (dm_cache_line - 1 - z); }
	// world to cache grid 
	int w2cg_X(int x) { return x - cache_cx + dm_size; }
	int w2cg_Z(int z) { return cache_cz - dm_size + (dm_cache_line - 1 - z); }

	void Load();
	void Unload();
	void Render();

	/// MT stuff
	u32 m_frame_calc;
	xr_atomic_u32 m_frame_rendered;
	xrCriticalSection m_mt_calc_guard;
	void __stdcall MT_CALC();

	CDetailManager();
	virtual ~CDetailManager();
};

extern bool details_reload_pending;
void details_reload(CDetailManager*& D);

#endif //DetailManagerH
