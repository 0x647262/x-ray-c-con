// LightTrack.h: interface for the CLightTrack class.
//
//////////////////////////////////////////////////////////////////////

#if !defined(AFX_LIGHTTRACK_H__89914D61_AC0B_4C7C_BA8C_D7D810738CE7__INCLUDED_)
#define AFX_LIGHTTRACK_H__89914D61_AC0B_4C7C_BA8C_D7D810738CE7__INCLUDED_
#pragma once

//	ISpatialShared, for the lstSpatial member below. Reached transitively on
//	R1/R2/R4 (their stdafx pulls xrRender/light.h, which includes it); R5's
//	stdafx does not include light.h at all, so name it here where it is used.
#include "../../xrCDB/ISpatial.h"

const float lt_inc = 4.f;
const float lt_dec = 2.f;
const int lt_hemisamples = 26;

//	Only ever held as a pointer here, so a forward declaration is enough. R1/R2/
//	R4 get the definition from their stdafx anyway; R5 must NOT - xrRender/light.h
//	compiles a different class under USE_VK (no attenuation/falloff, and
//	CDSGraphManager left incomplete), and R5 has no `light` instances at all: its
//	lights are CLight_R5 (r5.h), which is an IRender_Light with no `light` behind
//	it. See CROS_impl::prepare_lights for what that costs.
class light;

//	LIGHT-07 (docs/r5/light07-hemi-contract.md, option (b)): R5's read-only
//	static-hemi record. Defined in xrRenderPC_R5/r5.h, forward-declared here
//	for the same reason `class light;` above is - this header must not pull
//	in a renderer-specific type just to hold a pointer to it. Only ever held
//	as a pointer in the R5-only members below; full definition is visible in
//	LightTrack.cpp on R5 through r5_stubs.h's transitive include of r5.h.
#if defined(USE_VK)
struct SHemiLight;
#endif

class CROS_impl : public IRender_ObjectSpecific
{
    friend class script_attachment;
public:
	enum CubeFaces
	{
		CUBE_FACE_POS_X,
		CUBE_FACE_POS_Y,
		CUBE_FACE_POS_Z,
		CUBE_FACE_NEG_X,
		CUBE_FACE_NEG_Y,
		CUBE_FACE_NEG_Z,
		NUM_FACES
	};

	struct Item
	{
		u32 frame_touched; // to track creation & removal
		light* source; // 
		collide::ray_cache cache; //
		float test; // note range: (-1[no]..1[yes])
		float energy; //
	};

	struct Light
	{
		light* source;
		float energy;
		Fcolor color;
	};

	//	LIGHT-07's own tracking state, typed to SHemiLight* rather than
	//	light* - R5 has no `light` instances, and the option-(b) ownership
	//	model (docs/r5/light07-hemi-contract.md §4) rejected templating or
	//	duplicating Item/Light above just to hold a second pointer type when
	//	R5's hemi set is the only user. Same field shapes as Item/Light,
	//	same per-light state (frame_touched, the ray-test cache, the
	//	lt_inc/lt_dec test, the .9/.1-smoothed energy).
#if defined(USE_VK)
	struct HemiItem
	{
		u32 frame_touched;
		const SHemiLight* source;
		collide::ray_cache cache;
		float test;
		float energy;
	};

	struct HemiLight
	{
		const SHemiLight* source;
		float energy;
		Fcolor color;
	};
#endif

public:
	// general
	u32 MODE;
	u32 dwFrame;
	u32 dwFrameSmooth;

	//
	xr_vector<Item> track; // everything what touches
	xr_vector<Light> lights; //

	bool result [lt_hemisamples];
	collide::ray_cache cache [lt_hemisamples];
	collide::ray_cache cache_sun;
	s32 result_count;
	u32 result_iterator;
	u32 result_frame;
	s32 result_sun;
public:
	u32 shadow_gen_frame;
	u32 shadow_recv_frame;
	int shadow_recv_slot;
private:
	float hemi_cube [NUM_FACES];
	float hemi_cube_smooth[NUM_FACES];

	float hemi_value;
	float hemi_smooth;
	float sun_value;
	float sun_smooth;

	Fvector approximate;

	xr_vector<ISpatialShared> lstSpatial;

#if RENDER!=R_R1
	Fvector last_position;
	s32 ticks_to_update;
	s32 sky_rays_uptodate;
#endif	// RENDER!=R_R1

#if defined(USE_VK)
	//	LIGHT-07: track/lights' SHemiLight-typed twins. Kept behind every member
	//	above because xrGame (script_attachment, built without USE_VK) reaches
	//	into the hemi/sun fields by offset; anything renderer-specific placed
	//	before them would shift those fields for that translation unit.
	xr_vector<HemiItem> hemi_track;
	xr_vector<HemiLight> hemi_lights;
#endif
public:
	virtual void force_mode(u32 mode) { MODE = mode; };

	virtual float get_luminocity()
	{
		float result = _max(approximate.x, _max(approximate.y, approximate.z));
		clamp(result, 0.f, 1.f);
		return (result);
	};
	virtual float get_luminocity_hemi() { return get_hemi(); }
	virtual float* get_luminocity_hemi_cube() { return hemi_cube_smooth; }

	void add(light* L);
#if defined(USE_VK)
	void add_hemi(const SHemiLight* L); // LIGHT-07: add()'s SHemiLight-typed twin
#endif
	void update(IRenderable* O);
	void update_smooth(IRenderable* O = 0);

	ICF float get_hemi()
	{
		if (dwFrameSmooth != Device.dwFrame) update_smooth();
		return hemi_smooth;
	}

	ICF float get_sun()
	{
		if (dwFrameSmooth != Device.dwFrame) update_smooth();
		return sun_smooth;
	}

	ICF Fvector3& get_approximate()
	{
		if (dwFrameSmooth != Device.dwFrame) update_smooth();
		return approximate;
	}

	const float* get_hemi_cube()
	{
		if (dwFrameSmooth != Device.dwFrame) update_smooth();
		return hemi_cube_smooth;
	}

	CROS_impl();

	//	Out of line: xrGame includes this header without USE_VK, so its view of
	//	the class lacks the hemi_track/hemi_lights tail. An inline destructor
	//	would be a second, conflicting definition in one LTCG binary.
	//
	//	KNOWN LIMITATION: sizeof(CROS_impl) still differs between xrGame and the
	//	USE_VK renderer (the USE_VK-only tail). That is safe only while xrGame
	//	touches fields that precede the tail and never constructs, copies or
	//	destroys a CROS_impl; keep every new member before the USE_VK block
	//	unless it is also visible to xrGame. The structural fix is a narrow
	//	virtual on IRender_ObjectSpecific (e.g. copy_lighting_from) so xrGame
	//	stops including this header and script_attachment is no longer a friend.
	virtual ~CROS_impl();

private:
	//static inline CubeFaces get_cube_face(Fvector3& dir);

	//Accumulates light from direction for corresponding faces
	static inline void accum_hemi(float* hemi_cube, Fvector3& dir, float scale);

	//Calculates sun part of ambient occlusion
	void calc_sun_value(Fvector& position, CObject* _object);

	//Calculates sky part of ambient occlusion
	void calc_sky_hemi_value(Fvector& position, CObject* _object);

	//prepares static or hemisphere lights for ambient occlusion calculations
	void prepare_lights(Fvector& position, IRenderable* O);

#if RENDER!=R_R1
	//	Updates only if makes a desizion that update is necessary
	void smart_update(IRenderable* O);
#endif	//	RENDER!=R_R1
};

#endif // !defined(AFX_LIGHTTRACK_H__89914D61_AC0B_4C7C_BA8C_D7D810738CE7__INCLUDED_)
