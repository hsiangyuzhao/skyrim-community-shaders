// (53aj) "Hair: Own Shadow Rays": point-light and sun shadow rays traced from the hair the camera sees, inline RayQuery (DXR 1.1), cs_6_5.
//
// Hair, eyes and other surfaces drawn after the depth prepass have no traced shadow of their own: the point trace (TracePointLightsCS) and
// the sun trace start their rays from the depth-buffer surface, which at a hair pixel is the skin, scalp or back behind the hair. 53w let
// such fragments borrow the most lit traced value of the surface just behind them (PointLightShadows.hlsli Nearby, Lighting's 47h block);
// with Hair = Ray traced that surface carries the hair's own shadow, so back hair lying on the back came out about 30 % too dark.
//
// This pass gives the hair rays of its own (precedent: UE hair strands / cards ray-traced shadows -- per-pixel shadow rays from the hair's own
// depth, the strands' own self-shadow from the other strands; Frostbite strand hair uses deep opacity maps instead, Tafuri SIGGRAPH 2019):
//   1. The hair surface at each pixel, this frame: a camera ray through the pixel against the characters only (the same TLAS the traces use,
//      skinned this frame), from the near plane to just in front of the depth-buffer surface, closest hit, each alpha-tested candidate taken
//      only where the picture draws it (the shape's raster alpha test, AlphaInfo.Flags bits 8 - 15: Visibility.hlsli). A hit on a hair-class
//      part (kAlphaFlagHair, the 53z part class) is the pixel's hair receiver: its point, its character key and its triangle. Only pixels whose
//      camera ray passes a character's bounds (the traces' spheres) and inside the traced rect are probed; nothing else is written.
//   2. From that point, per slot of the pixel's point trace (PLIdx: the same sources, the same slots Lighting looks the lights up in), one
//      ray toward the source's emitter disc as the point trace's (clearance, beams, spots, the carrier's own light rule), and one sun ray in
//      the sun's cone. The scene ray is the point trace's Blocked(); the character ray (HairCharBlocked) counts every character hit from
//      kHairTMin on, except the receiving triangle itself (a ray never starts inside the card it leaves: the own-primitive exclusion) and
//      except what the carrier / player's-own-light rules leave out; the wearer's own hair cards are tested like the 53af own-hair rule
//      (Partial Transmission with kHairStoch), every other cut-out at its ray-tracing alpha test. Other hair cards of the same head do block:
//      hair-on-hair shadow (depth) stays.
//   3. Denoising: none of its own on the DLSS RR route (the raw rays are what Ray Reconstruction wants, as the point trace's rays there);
//      otherwise (kHairFilter) a 3 x 3 box over this 8 x 8 group's hair pixels of the same hair layer (distance within kHairFilterTol +
//      kHairFilterTolPerUnit x distance) that traced the same source -- one ray per light per pixel averaged over up to 9, then the
//      upscaler's temporal accumulation (the water rays have no filter at all).
// Output HairLayer (u8, R32G32_UINT, the point table's offset kDynPointHair; Lighting reads it at t56):
//   x = the receiver's distance from the camera (float bits, the low 8 mantissa bits replaced by the frame tag Params.w: a relative error
//       below 3e-5) -- distance 0 = no hair answer at this pixel;
//   y = per slot k = 0..3 six bits at 6k (0..62 = visibility x 62, 63 = no answer), the sun at bits 24 - 29 (63 = none).
// Lighting (PointLightShadows.hlsli HairEntry) uses it only where the tag is this frame's (LightLimitFix strict flags bits 24 - 31) and its
// own fragment lies at that distance (kHairTolerance), else the 53w rule as before.
//
// Constants: the point trace's PLConstants (same root signature, Backend::RecordHairPass sets its own copy):
//   InvViewProj, RenderSize, Rect, Spheres, Bounds, Bias.w (emitter radius), Extra.w (carrier clearance): as the point trace;
//   Params.x = the kHair* flags (bit pattern), y = frame, z = the point trace's flags (only kFlagWhiteNoise / kFlagBlueNoise read), w = tag;
//   Sun.xyz = to the sun, Sun.w = tan of the sun cone's half angle; Extra.x = the sun ray's length.

#define PL_HAIR_PASS 1
#ifndef RT_ALPHA
#	define RT_ALPHA 1
#endif
#include "TracePointLightsCS.hlsl"

RWTexture2D<uint2> HairLayer : register(u8);

static const uint kHairPoints = 1u;       // PLIdx holds this frame's slots: trace them
static const uint kHairSun = 2u;          // trace the sun
static const uint kHairFirstPerson = 4u;  // the player is in first person: nothing nearer than kFirstPersonNear (the third-person body)
static const uint kHairFilter = 8u;       // not the RR route: the 3 x 3 group filter
static const uint kHairStoch = 16u;       // the wearer's own hair cards by Partial Transmission (53af C, Visibility.hlsli kVisHairStoch)
static const uint kHairRayWord = 8u;      // RayCounter words: [8] rays of this pass (not in [0]: the point trace's count stays its own), [9] hair pixels answered
static const uint kHairPixelWord = 9u;
static const float kHairTMin = 0.02;      // the character ray's start (the receiving triangle is excluded by its id, not by distance)
static const float kHairNear = 1.0;       // the camera probe's start
static const uint kHairProbeBudget = 32u; // rejected (undrawn) cut-out candidates of the camera probe; past it: no answer
static const uint kHairNone = 63u;
static const float kHairFilterTol = 0.5;
static const float kHairFilterTolPerUnit = 0.002;
static const float kHairSunTan = 1.0e-3;  // a sun cone narrower than this: the centre ray

/// The hair surface on the camera ray of a pixel (step 1): true with its distance and triangle when the nearest drawn character surface in
/// front of a_tMax is a hair-class cut-out.
bool HairProbe(float3 dir, float tMin, float tMax, out float o_t, out uint o_key, out uint o_inst, out uint o_geom, out uint o_prim)
{
	o_t = 0.0;
	o_key = 0u;
	o_inst = 0u;
	o_geom = 0u;
	o_prim = 0u;
	RayDesc ray;
	ray.Origin = float3(0.0, 0.0, 0.0);
	ray.Direction = dir;
	ray.TMin = tMin;
	ray.TMax = tMax;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, kVisCharacterMasks, ray);
	uint budget = kHairProbeBudget;
	bool exhausted = false;
	const float perT = 2.0 * C.RenderSize.w;  // a pixel's size per unit of distance (the traces' footprint)
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		const uint id = q.CandidateInstanceID();
		bool drawn = true;
		[branch] if (id != 0u)
		{
			float alpha;
			uint aflags;
			[branch] if (AlphaCoverage(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), q.CandidateTriangleRayT() * perT, alpha, aflags))
			{
				const float raster = float((aflags >> 8u) & 0xFFu) * (1.0 / 255.0);
				drawn = (aflags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
			}
		}
		if (drawn) {
			q.CommitNonOpaqueTriangleHit();  // closest hit: the traversal goes on in front of it only
		} else {
			budget -= 1u;
			if (budget == 0u) {
				exhausted = true;
				q.Abort();
			}
		}
	}
	bool hair = false;
	[branch] if (!exhausted && q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
	{
		const uint id = q.CommittedInstanceID();
		hair = id != 0u && VisIsHair(id);
		o_t = q.CommittedRayT();
		o_key = q.CommittedInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		o_inst = q.CommittedInstanceIndex();
		o_geom = q.CommittedGeometryIndex();
		o_prim = q.CommittedPrimitiveIndex();
	}
	return hair;
}

/// The character ray of a hair receiver (step 2): every character hit from kHairTMin on blocks, except the receiving triangle, the carrier's
/// own instances past ownerTMax (owner != 0) and undrawn cut-out texels; the wearer's own hair cards by VisOwnCutBlocks (a_stoch: Partial
/// Transmission), other cut-outs by AlphaBlocks; past kAlphaCandidateBudget rejected cut-out candidates the ray counts as blocked.
bool HairCharBlocked(float3 origin, float3 dir, float tMax, uint mask, uint owner, float ownerTMax, uint recvKey, uint recvInst, uint recvGeom,
	uint recvPrim, float footprint, bool a_stoch, out float o_tHit)
{
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	ray.TMin = kHairTMin;
	ray.TMax = tMax;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, mask, ray);
	uint budget = kAlphaCandidateBudget;
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		if (owner != 0u && key == owner && q.CandidateTriangleRayT() >= ownerTMax)
			continue;
		if (q.CandidateInstanceIndex() == recvInst && q.CandidateGeometryIndex() == recvGeom && q.CandidatePrimitiveIndex() == recvPrim)
			continue;  // the card the ray leaves
		const uint id = q.CandidateInstanceID();
		bool blocks = id == 0u || budget == 0u;
		[branch] if (!blocks)
		{
			const uint prim = q.CandidatePrimitiveIndex();
			const float2 bary = q.CandidateTriangleBarycentrics();
			[branch] if (key == recvKey && VisIsHair(id))
			{
				blocks = VisOwnCutBlocks(id, prim, bary, footprint, dir, a_stoch);
			}
			else
			{
				blocks = AlphaBlocks(id, prim, bary, footprint);
			}
			if (!blocks)
				budget -= 1u;
		}
		if (blocks) {
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
		}
	}
	o_tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

/// The disc / cone sample of a ray: the point trace's choice of pattern (its flags in Params.z).
float2 HairSample(int2 p, uint frame, uint k, uint source, uint pointFlags)
{
	float2 u = BeamSample(float2(p), frame, k);
	[branch] if (pointFlags & kFlagBlueNoise)
	{
		u = BlueNoiseSample(uint2(p), frame, k);
	}
	[branch] if (pointFlags & kFlagWhiteNoise)
	{
		u = WhiteNoiseSample(uint2(p), frame, k, source);
	}
	return u;
}

groupshared float gsHairT[64];    // the hair receiver's distance (0 = none)
groupshared uint gsHairIds[64];   // the traced sources (4 x 8 bits; 0 = none)
groupshared float4 gsHairVis[64]; // per slot: visibility, < 0 = none
groupshared float gsHairSun[64];  // the sun: visibility, < 0 = none

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
	// No early return before the barrier: every thread reaches it.
	const int2 p = int2(dtid.xy);
	const uint hairFlags = asuint(C.Params.x);
	const uint frame = uint(C.Params.y);
	const uint pointFlags = asuint(C.Params.z);
	const uint tag = uint(C.Params.w) & 0xFFu;
	const bool stoch = (hairFlags & kHairStoch) != 0u;
	[branch] if (stoch)
	{
		VisSetPixelSeed(uint2(p), frame);
	}
	const bool inside = all(float2(p) < C.RenderSize.xy);
	const float depth = inside ? abs(DepthMask[p]) : 0.0;
	const bool surface = depth > 0.0 && depth < 0.999999;
	const float3 dir = inside ? normalize(PositionAt(p, 0.5)) : float3(0.0, 0.0, 1.0);
	// Just in front of the depth-buffer surface (the skin / scalp / back behind the hair is never the answer); the sky: up to the spheres.
	const float tSurface = surface ? length(PositionAt(p, depth)) : 1.0e5;
	const float tMax = tSurface - max(0.25, 0.001 * tSurface);
	const float tMin = (hairFlags & kHairFirstPerson) != 0u ? kFirstPersonNear : kHairNear;
	bool write = false;  // inside a character's bounds: this pixel's entry is written (answer or none)
	bool hair = false;
	float tHair = 0.0;
	uint recvKey = 0u, recvInst = 0u, recvGeom = 0u, recvPrim = 0u;
	[branch] if (inside && tMax > tMin && (SphereOnSegment(float3(0.0, 0.0, 0.0), dir, tMax, C.Spheres[0]) || SphereOnSegment(float3(0.0, 0.0, 0.0), dir, tMax, C.Spheres[1])))
	{
		write = true;
		hair = HairProbe(dir, tMin, tMax, tHair, recvKey, recvInst, recvGeom, recvPrim);
		[branch] if (hair)
		{
			const float3 P = dir * tHair;
			hair = !(P.x < C.Rect.x || P.y < C.Rect.y || P.x > C.Rect.z || P.y > C.Rect.w);  // the TLAS holds the scene inside the traced rect only
		}
	}
	uint rays = write ? 1u : 0u;
	float4 vis = -1.0;
	float sunVis = -1.0;
	uint4 idx = 0u;
	[branch] if (hair)
	{
		const float3 P = dir * tHair;
		const float footprint = tHair * 2.0 * C.RenderSize.w;
		[branch] if (hairFlags & kHairPoints)
		{
			idx = uint4(PLIdx[p] * 255.0 + 0.5);
			if (idx.x == 0xFFu)
				idx = 0u;  // (53v) a debug-view pixel
			idx &= 0x7Fu;
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				const uint id = idx[k];
				if (id == 0u)
					continue;
				const PLSource src = Sources[id - 1u];
				const bool isAim = (src.Info.x & kSourceAim) != 0u;
				const bool beamLike = (src.Info.x & kSourceBeam) != 0u || isAim;
				const bool softBeam = beamLike && C.Bounds.w > 0.0;
				const float3 rayTarget = isAim ? src.Spot.xyz : src.PosRadius.xyz;
				const float3 L0 = rayTarget - P;
				const float len0 = length(L0);
				const float3 Ln = L0 / max(len0, 1e-3);
				const float3 helper = abs(Ln.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
				const float3 T = normalize(cross(helper, Ln));
				const float3 B = cross(Ln, T);
				const float2 u = HairSample(p, frame, k, id, pointFlags);
				float sn, cs;
				sincos(6.2831853 * u.y, sn, cs);
				const float emitter = SourceEmitter(src, isAim, softBeam, len0);
				const float3 target = rayTarget + (T * cs + B * sn) * (sqrt(u.x) * emitter);
				const float3 L = target - P;
				const float len = length(L);
				const float3 rd = L / max(len, 1e-3);
				float tMaxL = len - asfloat(src.Info.y);
				if (beamLike)
					tMaxL = min(tMaxL, ExitDistance(P, rd));
				vis[k] = 1.0;
				if (tMaxL <= kHairTMin)
					continue;  // inside the fixture clearance: lit (as the point trace's skip)
				float tHit;
				bool blocked = Blocked(P, rd, tMaxL, kSceneMask, 0.0, footprint, beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
				rays += 1u;
				[branch] if (!blocked)
				{
					// (46d) The player's own light: the player is not tested, only the other actors; (46e / 46q) a carried light: the carrier only
					// farther than the clearance from the light.
					const bool ownLight = (src.Info.x & kSourceNoPlayer) != 0u;
					const uint owner = src.Info.w & 0xFFFFFFu;
					const float ownerTMax = max(len - max(C.Extra.w, 0.0), 0.0);
					blocked = HairCharBlocked(P, rd, tMaxL, ownLight ? kNpcMask : kCharacterMasks, owner, ownerTMax, recvKey, recvInst, recvGeom, recvPrim, footprint,
						stoch, tHit);
					rays += 1u;
				}
				if (blocked)
					vis[k] = 1.0 - SourceStrength(src, true, tHit, len);  // (53q) a weak source's shadow scaled as the point trace's
			}
		}
		[branch] if (hairFlags & kHairSun)
		{
			const float3 Ls = normalize(C.Sun.xyz);
			float3 sd = Ls;
			[branch] if (C.Sun.w > kHairSunTan)
			{
				const float3 helper = abs(Ls.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
				const float3 T = normalize(cross(helper, Ls));
				const float3 B = cross(Ls, T);
				const float2 u = HairSample(p, frame, 6u, 0u, pointFlags);
				float sn, cs;
				sincos(6.2831853 * u.y, sn, cs);
				sd = normalize(Ls + (T * cs + B * sn) * (sqrt(u.x) * C.Sun.w));
			}
			float tHit;
			bool blocked = Blocked(P, sd, C.Extra.x, kSceneMask, 0.0, footprint, RAY_FLAG_NONE, tHit);
			rays += 1u;
			[branch] if (!blocked)
			{
				blocked = HairCharBlocked(P, sd, C.Extra.x, kCharacterMasks, 0u, 0.0, recvKey, recvInst, recvGeom, recvPrim, footprint, stoch, tHit);
				rays += 1u;
			}
			sunVis = blocked ? 0.0 : 1.0;
		}
	}

	// Step 3: the group's 3 x 3 filter (not on the RR route).
	gsHairT[gi] = hair ? tHair : 0.0;
	gsHairIds[gi] = idx.x | (idx.y << 8u) | (idx.z << 16u) | (idx.w << 24u);
	gsHairVis[gi] = vis;
	gsHairSun[gi] = sunVis;
	GroupMemoryBarrierWithGroupSync();
	[branch] if (hair && (hairFlags & kHairFilter))
	{
		const float tol = kHairFilterTol + kHairFilterTolPerUnit * tHair;
		float4 sum = max(vis, 0.0);
		float4 n = float4(vis >= 0.0);
		float sunSum = max(sunVis, 0.0);
		float sunN = sunVis >= 0.0 ? 1.0 : 0.0;
		[loop] for (uint j = 0u; j < 9u; ++j)
		{
			const int2 g = int2(gtid.xy) + int2(int(j % 3u) - 1, int(j / 3u) - 1);
			if (j == 4u || any(g < 0) || any(g > 7))
				continue;
			const uint gj = uint(g.y) * 8u + uint(g.x);
			const float tj = gsHairT[gj];
			if (!(tj > 0.0) || abs(tj - tHair) > tol)
				continue;
			const uint idsJ = gsHairIds[gj];
			const float4 visJ = gsHairVis[gj];
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				if (idx[k] == 0u || !(vis[k] >= 0.0))
					continue;
				[unroll] for (uint m = 0u; m < 4u; ++m)
				{
					if (((idsJ >> (8u * m)) & 0xFFu) == idx[k] && visJ[m] >= 0.0) {
						sum[k] += visJ[m];
						n[k] += 1.0;
					}
				}
			}
			const float sunJ = gsHairSun[gj];
			if (sunVis >= 0.0 && sunJ >= 0.0) {
				sunSum += sunJ;
				sunN += 1.0;
			}
		}
		vis = select(n > 0.0, sum / max(n, 1.0), vis);
		sunVis = sunN > 0.0 ? sunSum / sunN : sunVis;
	}
	[branch] if (write)
	{
		uint y = 0u;
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			const uint b = vis[k] >= 0.0 ? min(uint(round(saturate(vis[k]) * 62.0)), 62u) : kHairNone;
			y |= b << (6u * k);
		}
		y |= (sunVis >= 0.0 ? min(uint(round(saturate(sunVis) * 62.0)), 62u) : kHairNone) << 24u;
		HairLayer[p] = uint2(hair ? ((asuint(tHair) & 0xFFFFFF00u) | tag) : tag, y);
	}
	const uint waveRays = WaveActiveSum(rays);
	const uint wavePixels = WaveActiveCountBits(hair);
	if (WaveIsFirstLane() && waveRays > 0u) {
		uint previous;
		RayCounter.InterlockedAdd(kHairRayWord * 4u, waveRays, previous);
		if (wavePixels > 0u)
			RayCounter.InterlockedAdd(kHairPixelWord * 4u, wavePixels, previous);
	}
}
