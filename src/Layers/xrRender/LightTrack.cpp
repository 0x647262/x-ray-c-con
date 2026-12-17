// LightTrack.cpp: implementation of the CROS_impl class.
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "LightTrack.h"
#include "../../include/xrRender/RenderVisual.h"
#include "../../xrEngine/xr_object.h"

#ifdef _EDITOR
#	include "igame_persistent.h"
#	include "environment.h"
#else
#	include "../../xrEngine/igame_persistent.h"
#	include "../../xrEngine/environment.h"
#endif

#include "../xrServerEntities/smart_cast.h"

//////////////////////////////////////////////////////////////////////
// Construction/Destruction
//////////////////////////////////////////////////////////////////////
CROS_impl::~CROS_impl()
{
}

//	Seeds this object's smoothed lighting from `src` (script_attachment hands
//	a freshly detached attachment the actor's current light). Deliberately
//	copies only the scalar/cube state: `track` and `lights` own per-frame
//	lists, and sharing them between two objects double-frees on level unload.
void CROS_impl::copy_lighting_from(const IRender_ObjectSpecific* src)
{
	const CROS_impl* from = smart_cast<CROS_impl*>(const_cast<IRender_ObjectSpecific*>(src));
	if (!from || from == this) return;

	dwFrameSmooth = from->dwFrameSmooth;
	hemi_value = from->hemi_value;
	hemi_smooth = from->hemi_smooth;
	sun_value = from->sun_value;
	sun_smooth = from->sun_smooth;
	approximate = from->approximate;
	CopyMemory(hemi_cube, from->hemi_cube, sizeof(hemi_cube));
	CopyMemory(hemi_cube_smooth, from->hemi_cube_smooth, sizeof(hemi_cube_smooth));
}

CROS_impl::CROS_impl()
{
	approximate.set(0, 0, 0);
	dwFrame = u32(-1);
	//	Was left uninitialized. update_smooth's first act is to compare it with
	//	Device.dwFrame and return early on a match, so a garbage value that
	//	happened to equal the current frame skipped the object's first update -
	//	and get_hemi_cube then handed out an uninitialized hemi_cube_smooth.
	//	u32(-1) for the same reason dwFrame above uses it: no real frame number.
	dwFrameSmooth = u32(-1);
	shadow_recv_frame = u32(-1);
	shadow_recv_slot = -1;

	result_count = 0;
	result_iterator = 0;
	result_frame = u32(-1);
	result_sun = 0;
	hemi_value = 0.5f;
	hemi_smooth = 0.5f;
	sun_value = 0.2f;
	sun_smooth = 0.2f;

#if RENDER!=R_R1
	last_position.set(0.0f, 0.0f, 0.0f);
	ticks_to_update = 0;
	sky_rays_uptodate = 0;
#endif	// RENDER!=R_R1

	//#if RENDER==R_R1
	MODE = IRender_ObjectSpecific::TRACE_ALL;
	//#else
	//	MODE				= IRender_ObjectSpecific::TRACE_HEMI + IRender_ObjectSpecific::TRACE_SUN	;
	//#endif
}

void CROS_impl::add(light* source)
{
	// Search
	for (Item& item : track)
	{
		if (source == item.source)
		{
			item.frame_touched = Device.dwFrame;
			return;
		}
	}

	// Register _new_
	Item& L = track.emplace_back();
	L.frame_touched = Device.dwFrame;
	L.source = source;
	L.cache.verts[0].set(0, 0, 0);
	L.cache.verts[1].set(0, 0, 0);
	L.cache.verts[2].set(0, 0, 0);
	L.test = 0.f;
	L.energy = 0.f;
}

#if defined(USE_VK)
//	add()'s SHemiLight-typed twin (LIGHT-07). Identical shape - keyed on the
//	record's own address, which is stable for the level's lifetime (v_hemi,
//	r5.h, is filled once at load and never reallocated mid-level: the only
//	writer is r5_loader.cpp::level_Load, and level_Unload clears it only
//	after b_loaded drops).
void CROS_impl::add_hemi(const SHemiLight* source)
{
	for (HemiItem& item : hemi_track)
	{
		if (source == item.source)
		{
			item.frame_touched = Device.dwFrame;
			return;
		}
	}

	HemiItem& L = hemi_track.emplace_back();
	L.frame_touched = Device.dwFrame;
	L.source = source;
	L.cache.verts[0].set(0, 0, 0);
	L.cache.verts[1].set(0, 0, 0);
	L.cache.verts[2].set(0, 0, 0);
	L.test = 0.f;
	L.energy = 0.f;
}
#endif


//////////////////////////////////////////////////////////////////////////
#pragma warning(push)
#pragma warning(disable:4305)

// const float		hdir		[lt_hemisamples][3] = 
// {
// 	{0.00000,	1.00000,	0.00000	},
// 	{0.52573,	0.85065,	0.00000	},
// 	{0.16246,	0.85065,	0.50000	},
// 	{-0.42533,	0.85065,	0.30902	},
// 	{-0.42533,	0.85065,	-0.30902},
// 	{0.16246,	0.85065,	-0.50000},
// 	{0.89443,	0.44721,	0.00000	},
// 	{0.27639,	0.44721,	0.85065	},
// 	{-0.72361,	0.44721,	0.52573	},
// 	{-0.72361,	0.44721,	-0.52573},
// 	{0.27639,	0.44721,	-0.85065},
// 	{0.68819,	0.52573,	0.50000	},
// 	{-0.26287,	0.52573,	0.80902	},
// 	{-0.85065,	0.52573,	-0.00000},
// 	{-0.26287,	0.52573,	-0.80902},
// 	{0.68819,	0.52573,	-0.50000},
// 	{0.95106,	0.00000,	0.30902	},
// 	{0.58779,	0.00000,	0.80902	},
// 	{-0.00000,	0.00000,	1.00000	},
// 	{-0.58779,	0.00000,	0.80902	},
// 	{-0.95106,	0.00000,	0.30902	},
// 	{-0.95106,	0.00000,	-0.30902},
// 	{-0.58779,	0.00000,	-0.80902},
// 	{0.00000,	0.00000,	-1.00000},
// 	{0.58779,	0.00000,	-0.80902},
// 	{0.95106,	0.00000,	-0.30902}
// };

const float hdir [lt_hemisamples][3] =
{
	{-0.26287, 0.52573, 0.80902},
	{0.27639, 0.44721, 0.85065},
	{-0.95106, 0.00000, 0.30902},
	{-0.95106, 0.00000, -0.30902},
	{0.58779, 0.00000, -0.80902},
	{0.58779, 0.00000, 0.80902},

	{-0.00000, 0.00000, 1.00000},
	{0.52573, 0.85065, 0.00000},
	{-0.26287, 0.52573, -0.80902},
	{-0.42533, 0.85065, 0.30902},
	{0.95106, 0.00000, 0.30902},
	{0.95106, 0.00000, -0.30902},


	{0.00000, 1.00000, 0.00000},
	{-0.58779, 0.00000, 0.80902},
	{-0.72361, 0.44721, 0.52573},
	{-0.72361, 0.44721, -0.52573},
	{-0.58779, 0.00000, -0.80902},
	{0.16246, 0.85065, -0.50000},

	{0.89443, 0.44721, 0.00000},
	{-0.85065, 0.52573, -0.00000},
	{0.16246, 0.85065, 0.50000},
	{0.68819, 0.52573, -0.50000},
	{0.27639, 0.44721, -0.85065},
	{0.00000, 0.00000, -1.00000},

	{-0.42533, 0.85065, -0.30902},
	{0.68819, 0.52573, 0.50000},
};
#pragma warning(pop)

//inline CROS_impl::CubeFaces CROS_impl::get_cube_face(Fvector3& dir)
//{
//	float x2 = dir.x*dir.x;
//	float y2 = dir.y*dir.y;
//	float z2 = dir.z*dir.z;
//
//	if (x2 >= y2 + z2)
//	{
//		return (dir.x > 0) ? CUBE_FACE_POS_X : CUBE_FACE_NEG_X;
//	}
//	else if (y2 >= z2 + x2)
//	{
//		return (dir.y > 0) ? CUBE_FACE_POS_Y : CUBE_FACE_NEG_Y;
//	}
//	/*else*/
//	return (dir.z > 0) ? CUBE_FACE_POS_Z : CUBE_FACE_NEG_Z;
//}

inline void CROS_impl::accum_hemi(float* hemi_cube, Fvector3& dir, float scale)
{
	if (dir.x > 0)
		hemi_cube[CUBE_FACE_POS_X] += dir.x * scale;
	else
		hemi_cube[CUBE_FACE_NEG_X] -= dir.x * scale; //	dir.x <= 0

	if (dir.y > 0)
		hemi_cube[CUBE_FACE_POS_Y] += dir.y * scale;
	else
		hemi_cube[CUBE_FACE_NEG_Y] -= dir.y * scale; //	dir.y <= 0

	if (dir.z > 0)
		hemi_cube[CUBE_FACE_POS_Z] += dir.z * scale;
	else
		hemi_cube[CUBE_FACE_NEG_Z] -= dir.z * scale; //	dir.z <= 0
}

//////////////////////////////////////////////////////////////////////////
void CROS_impl::update(IRenderable* O)
{
	// clip & verify
	if (dwFrame == Device.dwFrame) return;
	dwFrame = Device.dwFrame;
	if (0 == O) return;
	if (0 == O->renderable.visual) return;
	VERIFY(smart_cast<CROS_impl*> (O->renderable_ROS()));
	//float	dt			=	Device.fTimeDelta;
	PROF_EVENT("CROS_impl::update", PROF_CAT(Rendering));
	CObject* _object = O->dcast_CObject();

	// select sample, randomize position inside object
	vis_data& vis = O->renderable.visual->getVisData();
	Fvector position;
	O->renderable.xform.transform_tiny(position, vis.sphere.P);
	position.y += .3f * vis.sphere.R;

	//function call order is important at least for r1
	for (size_t i = 0; i < NUM_FACES; ++i)
	{
		hemi_cube[i] = 0;
	}

	bool bFirstTime = (0 == result_count);
	calc_sun_value(position, _object);
	calc_sky_hemi_value(position, _object);

	prepare_lights(position, O);

	// Process ambient lighting and approximate average lighting
	// Process our lights to find average luminescences
	CEnvDescriptor& desc = *g_pGamePersistent->Environment().CurrentEnv;
	Fvector accum = {desc.ambient.x, desc.ambient.y, desc.ambient.z};
	Fvector hemi = {desc.hemi_color.x, desc.hemi_color.y, desc.hemi_color.z};
	Fvector sun_ = {desc.sun_color.x, desc.sun_color.y, desc.sun_color.z};
	if (MODE & IRender_ObjectSpecific::TRACE_HEMI) hemi.mul(hemi_smooth);
	else hemi.mul(.2f);
	accum.add(hemi);
	if (MODE & IRender_ObjectSpecific::TRACE_SUN) sun_.mul(sun_smooth);
	else sun_.mul(.2f);
	accum.add(sun_);
	if (MODE & IRender_ObjectSpecific::TRACE_LIGHTS)
	{
		Fvector lacc = {0, 0, 0};
#if RENDER!=R_R1
		float hemi_cube_light[NUM_FACES] = {0, 0, 0, 0, 0, 0};
#endif
		//	R5 (LIGHT-07): `lights` (light*-typed) is still always empty here -
		//	prepare_lights' R5 arm now populates `hemi_lights` (SHemiLight*-typed)
		//	instead, restoring the static-hemi bounce without ever typing this
		//	loop to `light*`, which under USE_VK xrRender/light.h declares
		//	with no attenuation0/1/2 or falloff at all.
#if defined(USE_VK)
		for (u32 lit = 0; lit < hemi_lights.size(); lit++)
		{
			const SHemiLight* L = hemi_lights[lit].source;
			float d = L->position.distance_to(position);

			//	R4's `bStatic ? 1.f : 2.f` factor (kept verbatim in the #else
			//	arm below, unchanged for R1/R2/R3/R4) exists because non-static
			//	lights are also allowed into this term - R1's tail-appended sun,
			//	R2-R4 under R2FLAG_R1LIGHTS. R5's set is hemi-only, and hemi
			//	records are always the bStatic case (Light_DB.cpp:134's own
			//	hard-code, mirrored at load in r5_loader.cpp), so the factor is
			//	always 1.f here - spelled out as a literal `* 1.f` so the next
			//	reader sees the term was kept, not silently dropped.
			float a = (1 / (L->attenuation0 + L->attenuation1 * d + L->attenuation2 * d * d) - d * L->falloff) * 1.f;
			a = (a > 0) ? a : 0.0f;

			Fvector3 dir;
			dir.sub(L->position, position);
			dir.normalize_safe();

			//multiply intensity on attenuation and accumulate result in hemi cube face
			float koef = (hemi_lights[lit].color.r + hemi_lights[lit].color.g + hemi_lights[lit].color.b) / 3.0f * a
				* ps_r2_dhemi_light_scale;

			accum_hemi(hemi_cube_light, dir, koef);

			lacc.x += hemi_lights[lit].color.r * a;
			lacc.y += hemi_lights[lit].color.g * a;
			lacc.z += hemi_lights[lit].color.b * a;
		}
#else
		for (u32 lit = 0; lit < lights.size(); lit++)
		{
			light* L = lights[lit].source;
			float d = L->position.distance_to(position);

#if RENDER!=R_R1
			float a = (1 / (L->attenuation0 + L->attenuation1 * d + L->attenuation2 * d * d) - d * L->falloff) * (
				L->flags.bStatic ? 1.f : 2.f);
			a = (a > 0) ? a : 0.0f;

			Fvector3 dir;
			dir.sub(L->position, position);
			dir.normalize_safe();

			//multiply intensity on attenuation and accumulate result in hemi cube face
			float koef = (lights[lit].color.r + lights[lit].color.g + lights[lit].color.b) / 3.0f * a
				* ps_r2_dhemi_light_scale;

			accum_hemi(hemi_cube_light, dir, koef);
#else
			float r = L->range;
			float a = clampr(1.f - d / (r + EPS), 0.f, 1.f) * (L->flags.bStatic ? 1.f : 2.f);
#endif
			lacc.x += lights[lit].color.r * a;
			lacc.y += lights[lit].color.g * a;
			lacc.z += lights[lit].color.b * a;
		}
#endif	//	defined(USE_VK)
#if RENDER!=R_R1
		const float minHemiValue = 1 / 255.f;

		float hemi_light = (lacc.x + lacc.y + lacc.z) / 3.0f * ps_r2_dhemi_light_scale;

		hemi_value += hemi_light;
		hemi_value = std::max(hemi_value, minHemiValue);

		for (size_t i = 0; i < NUM_FACES; ++i)
		{
			hemi_cube[i] += hemi_cube_light[i] * (1 - ps_r2_dhemi_light_flow) + ps_r2_dhemi_light_flow * hemi_cube_light
				[(i + NUM_FACES / 2) % NUM_FACES];
			hemi_cube[i] = std::max(hemi_cube[i], minHemiValue);
		}
#endif

		//		lacc.x		*= desc.lmap_color.x;
		//		lacc.y		*= desc.lmap_color.y;
		//		lacc.z		*= desc.lmap_color.z;
		//		Msg				("- rgb[%f,%f,%f]",lacc.x,lacc.y,lacc.z);
		accum.add(lacc);
	}
	else accum.set(.1f, .1f, .1f);


	//clamp(hemi_value, 0.0f, 1.0f); //Possibly can change hemi value
	if (bFirstTime)
	{
		hemi_smooth = hemi_value;
		CopyMemory(hemi_cube_smooth, hemi_cube, NUM_FACES*sizeof(float));
	}

	update_smooth();
	approximate = accum;
}

#if RENDER!=R_R1

//	Update ticks settings
static const s32 s_iUTFirstTimeMin = 1;
static const s32 s_iUTFirstTimeMax = 1;
static const s32 s_iUTPosChangedMin = 3;
static const s32 s_iUTPosChangedMax = 6;
static const s32 s_iUTIdleMin = 1000;
static const s32 s_iUTIdleMax = 2000;

void CROS_impl::smart_update(IRenderable* O)
{
	if (!O) return;
	if (0 == O->renderable.visual) return;

	--ticks_to_update;

	//	Acquire current position
	Fvector position;
	VERIFY(smart_cast<CROS_impl*> (O->renderable_ROS()));
	vis_data& vis = O->renderable.visual->getVisData();
	O->renderable.xform.transform_tiny(position, vis.sphere.P);

	if (ticks_to_update <= 0)
	{
		update(O);
		last_position = position;

		if (result_count < lt_hemisamples)
			ticks_to_update = ::Random.randI(s_iUTFirstTimeMin, s_iUTFirstTimeMax + 1);
		else if (sky_rays_uptodate < lt_hemisamples)
			ticks_to_update = ::Random.randI(s_iUTPosChangedMin, s_iUTPosChangedMax + 1);
		else
			ticks_to_update = ::Random.randI(s_iUTIdleMin, s_iUTIdleMax + 1);
	}
	else
	{
		if (!last_position.similar(position, 0.15))
		{
			sky_rays_uptodate = 0;
			update(O);
			last_position = position;

			if (result_count < lt_hemisamples)
				ticks_to_update = ::Random.randI(s_iUTFirstTimeMin, s_iUTFirstTimeMax + 1);
			else
				ticks_to_update = ::Random.randI(s_iUTPosChangedMin, s_iUTPosChangedMax + 1);
		}
	}
}

#endif	//	#if RENDER!=R_R1		

extern float ps_r2_lt_smooth;

// hemi & sun: update and smooth
void CROS_impl::update_smooth(IRenderable* O)
{
	if (dwFrameSmooth == Device.dwFrame)
		return;

	dwFrameSmooth = Device.dwFrame;
	PROF_EVENT("CROS_impl::update_smooth", PROF_CAT(Rendering));
#if RENDER==R_R1
	if (O && (0 == result_count))
		update(O); // First time only
#else	//	RENDER!=R_R1
	smart_update(O);
#endif	//	RENDER!=R_R1

	float l_f = Device.fTimeDelta * ps_r2_lt_smooth;
	clamp(l_f, 0.f, 1.f);
	float l_i = 1.f - l_f;
	hemi_smooth = hemi_value * l_f + hemi_smooth * l_i;
	sun_smooth = sun_value * l_f + sun_smooth * l_i;
	for (size_t i = 0; i < NUM_FACES; ++i)
	{
		hemi_cube_smooth[i] = hemi_cube[i] * l_f + hemi_cube_smooth[i] * l_i;
	}
}

void CROS_impl::calc_sun_value(Fvector& position, CObject* _object)
{
#if defined(USE_VK)
	//	R5 has no CLight_DB, so there is no `sun_adapted` light to read a
	//	direction off. xrRenderPC_R5/r5.cpp:CRender::GetSunDirection recomputes
	//	exactly what xrRender/Light_DB.cpp:CLight_DB::Update writes into that
	//	light's `direction` - the adapted sun_dir when the sun is static, the raw
	//	one when it is not - and both point the way the light TRAVELS, downward
	//	(Light_DB asserts E.sun_dir.y < 0). The invert below is what turns it
	//	into the ray toward the sun; sign is therefore unchanged from R4.
	const Fvector sun_direction = RImplementation.GetSunDirection();
#elif RENDER==R_R1
	const Fvector sun_direction = ((light*)RImplementation.L_DB->sun_adapted._get())->direction;
#else
	const Fvector sun_direction = ((light*)RImplementation.Lights.sun_adapted._get())->direction;
#endif
	if (MODE & IRender_ObjectSpecific::TRACE_SUN)
	{
		if (--result_sun < 0)
		{
			result_sun += ::Random.randI(lt_hemisamples / 4, lt_hemisamples / 2);
			Fvector direction;
			direction.set(sun_direction).invert().normalize();
			sun_value = !(g_pGameLevel->ObjectSpace.RayTest(position, direction, 500.f, collide::rqtBoth, &cache_sun,
			                                                _object))
				            ? 1.f
				            : 0.f;
		}
	}
}

void CROS_impl::calc_sky_hemi_value(Fvector& position, CObject* _object)
{
	// hemi-tracing
	if (MODE & IRender_ObjectSpecific::TRACE_HEMI)
	{
#if RENDER!=R_R1
		sky_rays_uptodate += ps_r2_dhemi_count;
		sky_rays_uptodate = _min(sky_rays_uptodate, lt_hemisamples);
#endif	//	RENDER!=R_R1

		for (u32 it = 0; it < (u32)ps_r2_dhemi_count; it++)
		{
			// five samples per one frame
			u32 sample = 0;
			if (result_count < lt_hemisamples)
			{
				sample = result_count;
				result_count++;
			}
			else
			{
				sample = (result_iterator % lt_hemisamples);
				result_iterator++;
			}

			// take sample
			Fvector direction;
			direction.set(hdir[sample][0], hdir[sample][1], hdir[sample][2]).normalize();
			//.			result[sample]	=	!g_pGameLevel->ObjectSpace.RayTest(position,direction,50.f,collide::rqtBoth,&cache[sample],_object);
			result[sample] = !g_pGameLevel->ObjectSpace.RayTest(position, direction, 50.f, collide::rqtStatic,
			                                                    &cache[sample], _object);
			//	Msg				("%d:-- %s",sample,result[sample]?"true":"false");
		}
	}
	// hemi & sun: update and smooth
	//	float	l_f				=	dt*lt_smooth;
	//	float	l_i				=	1.f-l_f;
	int _pass = 0;
	for (int it = 0; it < result_count; it++) if (result[it]) _pass ++;
	hemi_value = float(_pass) / float(result_count ? result_count : 1);
	hemi_value *= ps_r2_dhemi_sky_scale;

	for (int it = 0; it < result_count; it++)
	{
		if (result[it])
		{
			accum_hemi(hemi_cube, Fvector3().set(hdir[it][0], hdir[it][1], hdir[it][2]), ps_r2_dhemi_sky_scale);
		}
	}
}

void CROS_impl::prepare_lights(Fvector& position, IRenderable* O)
{
#if defined(USE_VK)
	//	LIGHT-07 (option (b): a read-only hemi record, not a `light`). Every line in
	//	the #else arm below needs a real `light` (xrRender/light.h): the
	//	spatial query casts `spatial->dcast_Light()` straight to `light*`, then
	//	reads position/range/color/flags off it. R5's lights are CLight_R5
	//	(r5.h) - an IRender_Light that is NOT a `light`, so that cast is type
	//	confusion, not a shortcut. R5 also has no CLight_DB, and no `light`
	//	registered in g_SpatialSpaceLights to STYPE_LIGHTSOURCEHEMI-query in
	//	the first place - so this arm does not query it. Instead it scans
	//	RImplementation.v_hemi (r5.h) directly: a plain POD array loaded once
	//	per level (r5_loader.cpp's level_Load), a few hundred records on real
	//	levels (contract doc's counts), so a linear range test per touched
	//	object is cheap enough not to need a spatial structure.
	//
	//	What was lost before this: the bounce of nearby STATIC lamps into an
	//	object's ambient and hemi cube (accum_hemi with
	//	ps_r2_dhemi_light_scale, consumed in update() above). What was always
	//	kept: the 26-ray sky trace and the sun ray, which is where the visible
	//	occlusion lives - an NPC stepping under a roof still darkens. Restored
	//	here: the per-light term, reproducing R4's ray-test / lt_inc-lt_dec /
	//	.9-.1 energy smoothing against SHemiLight records instead of `light*`.
	CObject* _object = O->dcast_CObject();
	float dt = Device.fTimeDelta;

	vis_data& vis = O->renderable.visual->getVisData();
	float radius = vis.sphere.R;

	BOOL bTraceLights = MODE & IRender_ObjectSpecific::TRACE_LIGHTS;
	if ((!O->renderable_ShadowGenerate()) && (!O->renderable_ShadowReceive())) bTraceLights = FALSE;
	if (bTraceLights)
	{
		// Select nearest hemi lights - bounded scan, see comment above
		for (const SHemiLight& source : RImplementation.v_hemi)
		{
			float R = radius + source.range;
			if (position.distance_to(source.position) < R)
				add_hemi(&source);
		}

		// Trace visibility
		hemi_lights.clear();
		for (s32 id = 0; id < s32(hemi_track.size()); id++)
		{
			// remove untouched lights
			xr_vector<CROS_impl::HemiItem>::iterator I = hemi_track.begin() + id;
			if (I->frame_touched != Device.dwFrame)
			{
				hemi_track.erase(I);
				id--;
				continue;
			}

			// Trace visibility
			Fvector P, D;
			float amount = 0;
			const SHemiLight* xrL = I->source;
			const Fvector& LP = xrL->position;
			P = position;

			// point/spot
			float f = D.sub(P, LP).magnitude();
			if (g_pGameLevel->ObjectSpace.RayTest(LP, D.div(f), f, collide::rqtStatic, &I->cache, _object))
				amount -= lt_dec;
			else amount += lt_inc;
			I->test += amount * dt;
			clamp(I->test, -.5f, 1.f);
			I->energy = .9f * I->energy + .1f * I->test;

			//
			float E = I->energy * xrL->color.intensity();
			if (E > EPS)
			{
				//	Select light. R4's `if (!xrL->flags.bStatic) { *.5f again }`
				//	does not apply - hemi records are always the static case
				//	(same reasoning as the `* 1.f` in update() above).
				CROS_impl::HemiLight& L = hemi_lights.emplace_back();
				L.source = xrL;
				L.color.mul_rgb(xrL->color, I->energy * .5f);
				L.energy = I->energy * .5f;
			}
		}

		// Sort lights by importance
		std::sort(hemi_lights.begin(), hemi_lights.end(), [](const CROS_impl::HemiLight& L1, const CROS_impl::HemiLight& L2) { return L1.energy > L2.energy; });
	}
#else
	CObject* _object = O->dcast_CObject();
	float dt = Device.fTimeDelta;

	vis_data& vis = O->renderable.visual->getVisData();
	float radius;
	radius = vis.sphere.R;
	// light-tracing
	BOOL bTraceLights = MODE & IRender_ObjectSpecific::TRACE_LIGHTS;
	if ((!O->renderable_ShadowGenerate()) && (!O->renderable_ShadowReceive())) bTraceLights = FALSE;
	if (bTraceLights)
	{
		// Select nearest lights
		Fvector bb_size = {radius, radius, radius};

#if RENDER!=R_R1
		g_SpatialSpaceLights->q_box(lstSpatial, 0, STYPE_LIGHTSOURCEHEMI, position, bb_size);
#else
		g_SpatialSpaceLights->q_box(lstSpatial, 0, STYPE_LIGHTSOURCE, position, bb_size);
#endif
		for (u32 o_it = 0; o_it < lstSpatial.size(); o_it++)
		{
			ISpatialShared spatial = lstSpatial[o_it];
			light* source = (light*)(spatial->dcast_Light());
			VERIFY(source); // sanity check
			float R = radius + source->range;
			if (position.distance_to(source->position) < R
#if RENDER!=R_R1
				&& source->flags.bStatic
#endif
			)
				add(source);
		}

		// Trace visibility
		lights.clear();
#if RENDER==R_R1
		float traceR = radius * .5f;
#endif
		for (s32 id = 0; id < s32(track.size()); id++)
		{
			// remove untouched lights
			xr_vector<CROS_impl::Item>::iterator I = track.begin() + id;
			if (I->frame_touched != Device.dwFrame)
			{
				track.erase(I);
				id--;
				continue ;
			}

			// Trace visibility
			Fvector P, D;
			float amount = 0;
			light* xrL = I->source;
			Fvector& LP = xrL->position;
#if RENDER==R_R1
			P.mad(position, P.random_dir(), traceR); // Random point inside range
#else
			P = position;
#endif

			// point/spot
			float f = D.sub(P, LP).magnitude();
			if (g_pGameLevel->ObjectSpace.RayTest(LP, D.div(f), f, collide::rqtStatic, &I->cache, _object))
				amount -=
					lt_dec;
			else amount += lt_inc;
			I->test += amount * dt;
			clamp(I->test, -.5f, 1.f);
			I->energy = .9f * I->energy + .1f * I->test;

			// 
			float E = I->energy * xrL->color.intensity();
			if (E > EPS)
			{
				// Select light
				CROS_impl::Light& L = lights.emplace_back();
				L.source = xrL;
				L.color.mul_rgb(xrL->color, I->energy*.5f);
				L.energy = I->energy*.5f;
				if (!xrL->flags.bStatic)
				{
					L.color.mul_rgb(.5f);
					L.energy *= .5f;
				}
			}
		}

#if RENDER==R_R1
		light* sun = (light*)RImplementation.L_DB->sun_adapted._get();

		// Sun
		float E = sun_smooth * sun->color.intensity();
		if (E > EPS)
		{
			// Select light
			CROS_impl::Light& L = lights.emplace_back();
			L.source = sun;
			L.color.mul_rgb(sun->color, sun_smooth*.5f);
			L.energy = sun_smooth;
		}
#endif
		// Sort lights by importance - important for R1-shadows
		std::sort(lights.begin(), lights.end(), [](const CROS_impl::Light & L1, const CROS_impl::Light & L2) { return L1.energy > L2.energy; });
	}
#endif	//	defined(USE_VK)
}
