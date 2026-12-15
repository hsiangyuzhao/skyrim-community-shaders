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

LightVisResult LightVisibility(ReceiverCtx rc, LightSample l, const uint row)
{
	LightVisResult r;
	r.V = 1.0;
	r.tHit = 0.0;
	r.estimator = kEstNone;
	r.answered = false;
#if defined(RL_LV_REFLECT_LAMP)
	// kLvReflectLamp (E9): one ray to the strongest lamp; l.L is the full vector to the lamp (LampVisible divides by l.dist).
	if (row == kLvReflectLamp) {
		r.V = LampVisible(rc.P, rc.N, l.L, l.dist, rc.pathDist, rc.mask) ? 1.0 : 0.0;
		r.estimator = kEstRay;
		r.answered = true;
	}
#endif
	return r;
}
