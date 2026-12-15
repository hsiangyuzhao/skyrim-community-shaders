// (S3.1a, specs\spec-s31.md section 3; tools\screfrender\s31-definitions.md S31.1) LightVisibility: the one light-visibility entry of a kernel.
// Include once per kernel, after the ray functions its rows call, with the kernel's rows enabled (RL_LV_<row> defined). Each row calls the
// S1.3 generated ray function (RayLibTrace.inl) it is built on, under that function's S1.2 name: form A of spec-s31 section 3.3, measured
// per row (the row's headers byte-identical with the S2.2a-fix HEAD, tools\screplay\rowcheck_s31.sh).
//
//   ReceiverCtx   what the receiver class supplies (position, normals, pixel, class, own-body key, tMin, gates, path distance, mask,
//                 footprint, budget)
//   LightSample   the light: `ref` (in S3.1 the frame's source record: slot index, CDF pick, froxel id, strongest lamp; 0 for the sun; the
//                 registry index once a package binds the GPU light table) and the sample's direction and distance
//   LightVisResult  V (0 or 1, or the row's partial value), tHit (where the row computes it today), estimator (kEst*), answered
// The result is a value, never a write: fields a caller does not read are dead and dxc removes them. The per-receiver record's packing and
// any write are S4's.

#include "RayLibLight.hlsli"

struct ReceiverCtx
{
	float3 P;
	float3 N;
	float3 smoothN;
	uint2 pixel;
	uint receiverClass;
	uint ownerKey;
	float tMin;
	uint flags;
	float pathDist;  // the distance already travelled (reflection hits: the ray's offset scales with it)
	uint mask;       // the instance mask of the scene ray
	float footprint;
	uint budget;
};

struct LightSample
{
	uint ref;
	float3 L;    // towards the light (the row's convention: unit, or the full vector with dist its length)
	float dist;  // the light's distance (0: directional)
};

struct LightVisResult
{
	float V;
	float tHit;
	uint estimator;
	bool answered;
};

// The entry: LightVisibility(rc, l, row) with `row` the row's name token (kLv...), resolved at compile time to the row's entry
// LightVisibility_<row>. Form A: a function around the generated ray function, taking a ReceiverCtx and a LightSample. Form B (rows where
// form A changed dxc's output, measured): LightVisibilityB(row), an alias of the generated function itself, called with its own arguments;
// the struct form is introduced at such a row only where it keeps the DXIL.
#define LightVisibility(rc, l, row) LightVisibility_##row(rc, l)
// Form B rows: LightVisibilityB(row)(the generated function's own arguments), the alias of that function (its answer as it returns it).
#define LightVisibilityB(row) LightVisibility_##row

#if defined(RL_LV_REFLECT_SUN)
// kLvReflectSun (E8), form B: the hit's sun ray, cut-outs solid: an alias of the generated SunVisible (kReflectSun_Plain), called with that
// function's arguments (the hit, its normal, the unit direction to the sun, the path distance, the scene mask); true = lit.
// kLvReflectSun_Alpha (RT_ALPHA kernels): the same row's cut-out form, SunVisibleAlpha (kReflectSun_Alpha; + footprint, budget).
// Form A (a function, or a ReceiverCtx built at the call site) changed TraceReflectMat{,Alpha}'s DXIL: measured, rowcheck_s31 row2a.
#	define LightVisibility_kLvReflectSun SunVisible
#	if defined(RT_ALPHA)
#		define LightVisibility_kLvReflectSun_Alpha SunVisibleAlpha
#	endif
#endif

#if defined(RL_LV_REFLECT_LAMP)
// kLvReflectLamp (E9), form B: one ray to the strongest lamp, an alias of the generated LampVisible (kReflectLamp), called with its arguments
// (the hit, its normal, the full vector to the lamp, the lamp's distance, the path distance, the scene mask); true = lit. Form A (a function
// with a ReceiverCtx / LightSample) kept the DXIL at row 1 alone (rowcheck_s31 row1a) but not beside row 2's entry (the declaration order of
// the RayQuery intrinsics moved, row2b): moved to form B at row 2.
#	define LightVisibility_kLvReflectLamp LampVisible
#endif

#if defined(RL_LV_FROXEL_LIGHT)
// kLvFroxelLight (E7), form A: a froxel's ray to one of its top-4 lights (kFroxel through Blocked; mask 0x01, kBeamCull for beam-like
// sources in rc.flags); l.L the unit direction, l.dist the ray's tMax. V = 0 when blocked.
LightVisResult LightVisibility_kLvFroxelLight(ReceiverCtx rc, LightSample l)
{
	LightVisResult r;
	r.V = Blocked(rc.P, l.L, l.dist, rc.mask, rc.flags, rc.footprint) ? 0.0 : 1.0;
	r.tHit = 0.0;
	r.estimator = kEstRay;
	r.answered = true;
	return r;
}
#endif

#if defined(RL_LV_FROXEL_SUN)
// kLvFroxelSun (E6), form A: a froxel's sun ray (kFroxel through Blocked; mask 0xF7, characters in); rc.P the froxel's position already moved
// towards the sun by the start offset, l.L the unit direction to the sun, l.dist the ray's length. V = 0 when blocked.
LightVisResult LightVisibility_kLvFroxelSun(ReceiverCtx rc, LightSample l)
{
	LightVisResult r;
	r.V = Blocked(rc.P, l.L, l.dist, rc.mask, RAY_FLAG_NONE, rc.footprint) ? 0.0 : 1.0;
	r.tHit = 0.0;
	r.estimator = kEstRay;
	r.answered = true;
	return r;
}
#endif

#if defined(RL_LV_POINT_WATER)
// kLvPointWater (E4), form B: a water point's scene ray to one of the pixel's slot lights, an alias of the generated Blocked (kPointSlot),
// called with its arguments (origin, direction to the jittered emitter point, tMax, scene mask, tMin, footprint, kBeamCull for beam-like
// sources, out tHit); true = blocked. The character rays that follow stay at the call site. Form A changed TracePointLights{,Debug}'s DXIL in
// the policy and cover builds (both field orders measured).
#	define LightVisibility_kLvPointWater Blocked
#endif

#if defined(RL_LV_HAIR_POINT)
// kLvHairPoint (E5), form A: a hair / skin receiver's scene ray to one of the slot lights of the pixel behind (kPointSlot through the point
// trace's Blocked; rc.flags kBeamCull for beam-like sources); l.L the unit direction, l.dist the ray's tMax. V = 0 when blocked; tHit as Blocked
// returns it. The character rays (HairCharBlocked / ExtCharBlocked) that follow stay at the call site.
LightVisResult LightVisibility_kLvHairPoint(ReceiverCtx rc, LightSample l)
{
	LightVisResult r;
	float tHit;
	r.V = Blocked(rc.P, l.L, l.dist, rc.mask, rc.tMin, rc.footprint, rc.flags, tHit) ? 0.0 : 1.0;
	r.tHit = tHit;
	r.estimator = kEstHairRay;
	r.answered = true;
	return r;
}
#endif

#if defined(RL_LV_HAIR_SUN)
// kLvHairSun (E5), form A: the hair / skin receiver's sun ray (kSunForward: the point Blocked with the scene mask); l.L the unit direction to
// the sun, l.dist the ray length. The character rays that follow stay at the call site.
LightVisResult LightVisibility_kLvHairSun(ReceiverCtx rc, LightSample l)
{
	LightVisResult r;
	float tHit;
	r.V = Blocked(rc.P, l.L, l.dist, rc.mask, rc.tMin, rc.footprint, RAY_FLAG_NONE, tHit) ? 0.0 : 1.0;
	r.tHit = tHit;
	r.estimator = kEstHairRay;
	r.answered = true;
	return r;
}
#endif

#if defined(RL_LV_POINT_REMAINDER)
// kLvPointRemainder (E3), form B: the remainder's ratio ray to the CDF-picked light, an alias of SlotRay (kPointSlot's scene ray, its character
// rays and body rules), called with its arguments; true = blocked (o_shadow its amount, o_tHit, o_len, o_skip). Form A (a function taking a
// ReceiverCtx with the receiver's P / N / distance and passing SlotRay's per-pixel state through) changed TracePointLights{,Alpha} in all three
// builds (measured).
#	define LightVisibility_kLvPointRemainder SlotRay
#endif

#if defined(RL_LV_POINT_SLOT)
// kLvPointSlot (E2), form B: a Selector slot's ray (the main ray and the edge rays), an alias of SlotRay (kPointSlot's scene ray, its character
// rays and body rules), called with its arguments; true = blocked. Form A as kLvPointRemainder's changed TracePointLights{,Alpha} (measured).
#	define LightVisibility_kLvPointSlot SlotRay
#endif

#if defined(RL_LV_SUN_PREPASS)
// kLvSunPrepass (E1), form B: one of a prepass pixel's sun rays (base, adaptive and fill rays), an alias of SunRayBlocked (kSunPrepass_Any /
// _Closest and the character rays kSunChar_*), called with its arguments (origin, the jittered direction, footprint, character mask, closest,
// inout output flags, out tHit); true = blocked. Form A (a function with a ReceiverCtx / LightSample, closest and the flags passed through)
// changed TraceShadows{,CharAlpha} in the game and policy builds (measured).
#	define LightVisibility_kLvSunPrepass SunRayBlocked
#endif
