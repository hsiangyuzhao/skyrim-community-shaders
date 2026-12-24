// (47j) "RTAO: Smooth Normals": the smooth (vertex-interpolated, normal-mapped) surface normal for this frame's RTAO trace.
//
// The trace runs right after the depth prepass, before this frame's G-buffer exists, so the normal comes from LAST frame's
// G-buffer (NORMALROUGHNESS still holds it until StartDeferred clears it), reprojected to this frame's pixels:
//   A. by the camera alone (exact for anything that does not move), and
//   B. by last frame's motion vectors at constant velocity (characters, moving objects): prevUv = uv + Motion[prevUv].
// Each candidate is checked against last frame's depth (the trace's DepthMask, |value|, before PrepareCS overwrites it) and
// against this frame's depth normal Ng; their confidences (smooth, never a hard switch) weight the two normals, and the result
// is blended toward Ng by that confidence: N = normalize(lerp(Ng, Ns, c)). Disoccluded, cleared or fast-moving pixels drift to
// Ng (the 47i look) instead of flickering between the two.
//
// (47k) "RTAO: Smooth Normals v2" ((47n) always; (47q) the 47j v1 path is gone, Flags.x unused): each candidate takes the best match in the 3x3 pixels around its spot in last frame's
// depth; the tolerances grow with the pixel footprint / max(N.V, 0.2) (slanted surfaces reconstruct less exactly); the fallback
// at low confidence is a depth-only smoothed normal (a sparse ring of depth normals around the pixel, weighted by how well they
// agree with its plane: the same surface, not across a real corner or a depth edge) instead of the raw facet.
// Motion vectors: B validates its own guess against last frame's depth, so whether kMOTION_VECTOR still holds last frame's vectors
// at this point (before the G-buffer pass) or was cleared, a wrong guess only lowers B's confidence (the debug view shows it).
//
// Output (shared R32_FLOAT, read by TraceAOCS kFlagSmoothNormals): two f16 of the octahedral world normal mapped to
// 0.25..0.75 (so the high half is always a normal float: no denormal flush, no NaN), packed as a uint; 0 = no smooth normal.
// (47k) Debug (Flags.y, u1 RGBA8): 1 confidence (green used, red fell back, blue no data), 2 Ns, 3 Ng (RGB = xyz * 0.5 + 0.5).

// RT_LAMP_NORMAL: a pass of its own, before the trace and on every frame of New Rules: Light Selection: last frame's normals of the pixel's surface as
// the lamps' lighting will see them (LampNormal.hlsli: mean and spread of the 3x3 around the match). The same two candidates, told apart by distance
// alone: a normal that disagrees with the depth normal is exactly what the lamps are weighed by. It reads nothing of RTAO's settings or faults.

#include "Common/GBuffer.hlsli"
#if defined(HR_ONE_RULE) || defined(RT_LAMP_NORMAL)
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test (HR_ONE_RULE build)
#endif
#include "Common/SurfaceNormal.hlsli"

cbuffer AONormalCB : register(b0)
{
	row_major float4x4 InvViewProj;      // this frame's (jittered, camera-relative), as the trace's
	row_major float4x4 PrevViewProj;     // last frame's (jittered), relative to its own camera
	row_major float4x4 PrevInvViewProj;  // last frame's inverse
	row_major float4x4 PrevViewInverse;  // last frame's view-to-world (rotation part used)
	float4 CameraDelta;                  // xyz: this camera minus last frame's camera (world units), w unused
	float4 RenderSize;                   // xy size, zw 1 / size (the same this frame and last)
	uint4 Flags;                         // (47k) x unused ((47q) v2 always), y debug view (0 none, 1 confidence, 2 Ns, 3 Ng)
	float4 SkipRect;                     // (47p) the trace's rect (camera-relative xy min / max)
	float4 SkipFade;                     // (47p) x: the trace's fade end (units), y: 1 = skip the pixels the trace never reads
#if defined(RT_REFLECT)
	// (48d) Which pixels trace a reflection ray: x / y the roughness fade (g = 1 - smoothstep(x, y, roughness); "Full Roughness Range"
	// sends 2 / 3, so g = 1), z the SSR distance limit along the view axis (units; 0 = none: no limit or "Also Beyond SSR Distance").
	float4 ReflectSelect;
	uint4 ReflectFlags;                  // (48d) x frame (the rolling noise), y bit 0: material from the more confident candidate
	                                     // (53f) z bit 0: land pixels trace at all (the Gap Fill consumer runs), bit 1: Band Resolve (reduced
	                                     // density in the band; off = every selected pixel traces)
	                                     // (53p) z bit 2: Mirrors -- x / y are the mirror ramp (RT Mirror Start / End); every pixel below the end with
	                                     // some reflectance traces (class 1, one deterministic mirror ray: roughness sent as 0), none above it
#endif
};

Texture2D<float> Depth : register(t0);         // this frame's depth (after the prepass)
Texture2D<float> PrevDepth : register(t1);     // last frame's DepthMask (|value| = depth)
Texture2D<float4> PrevNormal : register(t2);   // last frame's NORMALROUGHNESS (view-space octahedral normal in xy)
Texture2D<float2> PrevMotion : register(t3);   // last frame's motion vectors (uv: previous = uv + motion)
#if defined(RT_LAMP_NORMAL)
#include "Common/OctNormal.hlsli"
#include "Common/LampNormal.hlsli"
RWTexture2D<uint> LampNormal : register(u0);
#else
RWTexture2D<float> Output : register(u0);
RWTexture2D<unorm float4> DebugOut : register(u1);  // (47k) only bound while a Smooth Normals debug view is on
#endif
// (48a) RT_REFLECT (RT reflections step 1 on): the same reprojection also feeds the reflection rays (TraceReflectCS): every pixel (also
// those RTAO skips), its normal, last frame's roughness (1 - NORMALROUGHNESS.z) and confidence, where last frame's REFLECTANCE was not
// black (the pixels the composite reflects at all). Packed: bits 0-10 / 11-21 octahedral normal (0..2047 = -1..1), 22-27 roughness
// (0..63), 28-30 confidence (0..7), bit 31 valid (0 = no reflection ray: no reflectance, sky, nothing reprojected).
// (48d) Bit 31 is now "selected": importance p = g(roughness) x saturate(lum(reflectance) / 0.04) (g = 1 - smoothstep(a, b, r)); below
// 1/32 never; else traced where a per-frame rolling noise (animated interleaved gradient noise) is below p. No 1/p weight: an untraced
// pixel keeps the cubemap, so over a few frames p is the RT / cubemap blend. Not past the SSR distance limit (unless "Also Beyond SSR
// Distance"). The material (reflectance, roughness) comes from the more confident of the two reprojection candidates (ReflectFlags.y
// bit 0; 48a always took the camera candidate, so a moving character read the background behind it).
// (53f) No stochastic pick any more (it needed a denoiser): the selection is deterministic by a density class, smooth in roughness through
// the consumer's own weight ramp. Bits 28-29 = confidence (0..3), bits 30-31 = class (0 not traced, 1 every pixel, 2 checkerboard, 3 one
// pixel of each 2x2; the phase rotates per frame). p >= 0.6: class 1 (smooth surfaces, dense and deterministic); 0.25 <= p < 0.6: class 2;
// 1/32 <= p < 0.25: class 3. With Band Resolve off every selected pixel is class 1. The consumer (SSRT_RTFill + its band resolve) fills
// the untraced pixels from traced neighbours of this frame.
#if defined(RT_REFLECT)
Texture2D<float4> PrevReflectance : register(t4);  // last frame's REFLECTANCE (Deferred.h)
RWTexture2D<uint> ReflectPrep : register(u2);
// (53k) ReflectFlags.w: bit 0 "Band Resolve: Spread Phases" (class 3: an 8-frame low-discrepancy corner order instead of the period-4
// raster order); bit 1 "Trace Only Where the Screen Missed": ScreenMiss (t5, last frame's march: 1 = its
// screen hit was not confident) holds valid data for last frame at this size -- a land pixel traces only where it or a pixel within 2 px
// of its reprojected position (last frame's grid, the material's own candidate) was marked.
Texture2D<uint> ScreenMiss : register(t5);
static const uint kSpreadPhases = 1u, kMissMask = 2u;
bool ScreenMissedNear(int2 q)
{
	const int2 maxQ = int2(RenderSize.xy) - 1;
	const int2 taps[13] = { int2(0, 0), int2(1, 0), int2(-1, 0), int2(0, 1), int2(0, -1), int2(1, 1), int2(-1, 1), int2(1, -1), int2(-1, -1),
		int2(2, 0), int2(-2, 0), int2(0, 2), int2(0, -2) };
	uint any = 0u;
	[unroll] for (uint k = 0u; k < 13u; ++k)
		any |= ScreenMiss[clamp(q + taps[k], int2(0, 0), maxQ)];
	return any != 0u;
}
#endif

float3 PositionAt(float2 uv, float depth, float4x4 invViewProj)
{
	const float4 pos = mul(invViewProj, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
	return pos.xyz / pos.w;
}

float3 PositionAtPixel(int2 p, float depth)
{
	return PositionAt((float2(p) + 0.5) * RenderSize.zw, depth, InvViewProj);
}

float2 OctEncode(float3 n)
{
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	float2 e = n.xy;
	if (n.z < 0.0)
		e = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	return e;
}

// One reprojection candidate at last frame's uv: its world normal and confidence (0..1). a_expected: this pixel's point in last
// frame's camera space (the camera candidate: where it must be); a_tolerance: allowed distance (units). (47k) The best
// match (smallest distance) of the 3x3 pixels around it ((47q) always). o_data: last frame had a surface there (in screen, not sky, written).
// (47r) Split in two: the 3x3 search (a function of the spot q0 and a_expected only) and the rest (the tolerance), so the motion candidate
// B reuses A's search where both land on the same pixel (a static surface: nearly everywhere). Exact (Flags.x bit 2, RTAO: Filter Only
// Where Traced).
bool CandidateSearch(float2 prevUv, float3 a_expected, out int2 o_q0, out int2 o_q, out float o_err)
{
	o_q0 = int2(0, 0);
	o_q = int2(0, 0);
	o_err = 1e30;
	if (any(prevUv <= 0.0) || any(prevUv >= 1.0))
		return false;
	const int2 q0 = int2(prevUv * RenderSize.xy);
	o_q0 = q0;
	int2 q = q0;
	float err = 1e30;
	const int2 maxQ = int2(RenderSize.xy) - 1;
	const int reach = 1;
	[loop] for (int j = -reach; j <= reach; ++j)
	{
		[loop] for (int i = -reach; i <= reach; ++i)
		{
			const int2 qi = clamp(q0 + int2(i, j), int2(0, 0), maxQ);
			const float d = abs(PrevDepth[qi]);
			if (d <= 0.0 || d >= 0.999999)
				continue;
			const float e = length(PositionAt((float2(qi) + 0.5) * RenderSize.zw, d, PrevInvViewProj) - a_expected);
			if (e < err) {
				err = e;
				q = qi;
			}
		}
	}
	o_q = q;
	o_err = err;
	return true;
}

float CandidateFinish(bool a_inScreen, int2 q, float err, float a_tolerance, float3 Ng, out float3 o_normal, out bool o_data)
{
	o_normal = Ng;
	o_data = false;
	if (!a_inScreen)
		return 0.0;
	if (!(err < 1e29))
		return 0.0;  // sky
	const float4 raw = PrevNormal[q];
	if (all(raw.xy == 0.0))
		return 0.0;  // a cleared / never written G-buffer
	o_data = true;
#if !defined(HR_ONE_RULE)
	const float depthConf = 1.0 - smoothstep(a_tolerance, 3.0 * a_tolerance, err);
#endif
	const float3 nVS = GBuffer::DecodeNormal(raw.xy);
	float3 n = mul((float3x3)PrevViewInverse, nVS);
	const float len = length(n);
	if (!(len > 1e-4))
		return 0.0;
	n /= len;
	o_normal = n;
#if defined(HR_ONE_RULE)
	// (stage C) Depth and normal agreement in one call of the one test (normal ramp 0.1 .. 0.4 in the row).
	return HR_Agree(err, a_tolerance, n, Ng, kHRAoNormalA);
#else
	// Normal agreement with the depth normal: a smooth normal differs from its facet by tens of degrees at most.
	const float agree = smoothstep(0.1, 0.4, dot(n, Ng));
	return depthConf * agree;
#endif
}

float Candidate(float2 prevUv, float3 a_expected, float a_tolerance, float3 Ng, out float3 o_normal, out bool o_data)
{
	int2 q0, q;
	float err;
	const bool inScreen = CandidateSearch(prevUv, a_expected, q0, q, err);
	return CandidateFinish(inScreen, q, err, a_tolerance, Ng, o_normal, o_data);
}

// (47k) A forward-difference depth normal at pixel q (facing the camera); false where there is no surface.
bool RingNormal(int2 q, int2 maxP, out float3 o_pos, out float3 o_normal)
{
	o_pos = 0.0;
	o_normal = float3(0.0, 0.0, 1.0);
	const int2 qc = clamp(q, int2(1, 1), maxP - 1);
	const float d0 = Depth[qc];
	if (d0 <= 0.0 || d0 >= 0.999999)
		return false;
	const float dx = Depth[qc + int2(1, 0)], dy = Depth[qc + int2(0, 1)];
	o_pos = PositionAtPixel(qc, d0);
	// (A2) Common/SurfaceNormal.hlsli: forward differences, facing the camera, 0 where none.
	o_normal = RtDepthNormal(o_pos, d0, d0, dx, d0, dy, o_pos, PositionAtPixel(qc + int2(1, 0), dx), o_pos, PositionAtPixel(qc + int2(0, 1), dy), -o_pos,
		kRtNormalForward | kRtNormalFlip | kRtNormalZero);
	return any(o_normal != 0.0);
}

// (47k) Depth-only smoothed normal: Ng plus a sparse ring (8 at 12 px) of depth normals that lie on the same smooth surface (close to
// this pixel's plane for their distance, and within ~45 degrees of Ng); a real corner (90 degrees) or a depth edge is left out.
float3 RingSmoothedNormal(int2 p, float3 P, float3 Ng, float footprint)
{
	static const float2 kRing[8] = { float2(1.0, 0.0), float2(0.7071, 0.7071), float2(0.0, 1.0), float2(-0.7071, 0.7071), float2(-1.0, 0.0),
		float2(-0.7071, -0.7071), float2(0.0, -1.0), float2(0.7071, -0.7071) };
	const int2 maxP = int2(RenderSize.xy) - 1;
	float3 sum = Ng;
	[loop] for (uint k = 0u; k < 8u; ++k)
	{
		float3 Q, Nq;
		[branch] if (RingNormal(p + int2(round(kRing[k] * 12.0)), maxP, Q, Nq))
		{
#if defined(HR_ONE_RULE)
			const float w = HR_Agree(dot(Q - P, Ng), HR_Tolerance(length(Q - P), footprint, kHRAoRing), Nq, Ng, kHRAoRing);  // (stage C) the one test
#else
			const float reach = length(Q - P) + 2.0 * footprint;
			const float plane = abs(dot(Q - P, Ng));
			const float w = (1.0 - smoothstep(0.5 * reach, reach, plane)) * smoothstep(0.5, 0.8, dot(Nq, Ng));
#endif
			sum += Nq * w;
		}
	}
	const float l = length(sum);
	return l > 1e-5 ? sum / l : Ng;
}

#if defined(RT_LAMP_NORMAL)
/// The spots of pixel p's surface point last frame: the camera's (x, y) and, at constant velocity, the motion vectors' (z, w).
bool PreviousSpots(int2 p, float3 a_prevP, out float2 o_camera, out float2 o_motion)
{
	const float4 clip = mul(PrevViewProj, float4(a_prevP, 1.0));
	o_camera = o_motion = float2(-1.0, -1.0);
	if (clip.w <= 1e-4)
		return false;
	o_camera = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
	o_motion = o_camera;
	const float2 uv = (float2(p) + 0.5) * RenderSize.zw;
	[unroll] for (int i = 0; i < 2; ++i)
		o_motion = uv + PrevMotion[int2(clamp(o_motion, 0.0, 0.999999) * RenderSize.xy)];
	return true;
}

/// Last frame's G-buffer normal at pixel q in world space (false: none written there).
bool PreviousNormal(int2 q, out float3 o_n)
{
	const float2 raw = PrevNormal[q].xy;
	const float3 n = mul((float3x3)PrevViewInverse, GBuffer::DecodeNormal(raw));
	const float l = length(n);
	o_n = l > 1e-4 ? n / l : float3(0.0, 0.0, 0.0);
	return any(raw != 0.0) && l > 1e-4;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int2 p = int2(dtid.xy);
	if (any(float2(p) >= RenderSize.xy))
		return;
	const float depth = Depth[p];
	uint word = 0u;
	[branch] if (depth > 0.0 && depth < 0.999999)
	{
		const float3 P = PositionAtPixel(p, depth);
		const float dist = length(P);
		const float3 V = dist > 0.0 ? -P / dist : float3(0.0, 0.0, 1.0);
		const int2 maxP = int2(RenderSize.xy) - 1;
		const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
		const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
		const float dl = Depth[pl], dr = Depth[pr], du = Depth[pu], dd = Depth[pd];
		const float3 Ng = RtDepthNormal(P, depth, dl, dr, du, dd, PositionAtPixel(pl, dl), PositionAtPixel(pr, dr), PositionAtPixel(pu, du), PositionAtPixel(pd, dd), V, kRtNormalFlip);  // (A2) Common/SurfaceNormal.hlsli
		const float footprint = length(PositionAt((float2(p) + float2(1.5, 0.5)) * RenderSize.zw, depth, InvViewProj) - P);
		const float slant = footprint / max(dot(Ng, V), 0.2);
		const float tolA = HR_Tolerance(0.0, slant, kHRLampNormalA), tolB = HR_Tolerance(0.0, slant, kHRLampNormalB);
		const float3 prevP = P + CameraDelta.xyz;
		float2 uvA, uvB;
		int2 q = int2(-1, -1);
		[branch] if (PreviousSpots(p, prevP, uvA, uvB))
		{
			// The candidate that lies closer, each in units of its own tolerance.
			int2 q0, qA, qB;
			float errA, errB;
			const bool inA = CandidateSearch(uvA, prevP, q0, qA, errA);
			const bool inB = CandidateSearch(uvB, prevP, q0, qB, errB);
			const bool okA = HR_Accept(inA, errA, tolA, kHRLampNormalA), okB = HR_Accept(inB, errB, tolB, kHRLampNormalB);
			if (okA && (!okB || errA * tolB <= errB * tolA))
				q = qA;
			else if (okB)
				q = qB;
		}
		[branch] if (q.x >= 0)
		{
			// The mean over the 3x3 around it that lies on its tangent plane (the denoisers' plane test).
			const float3 Q0 = PositionAt((float2(q) + 0.5) * RenderSize.zw, abs(PrevDepth[q]), PrevInvViewProj);
			const float planeTol = HR_Tolerance(dist, 0.0, kHRPlane);
			float3 sum = 0.0;
			float count = 0.0;
			[loop] for (uint k = 0u; k < 9u; ++k)
			{
				const int2 t = clamp(q + int2(k % 3u, k / 3u) - 1, int2(0, 0), maxP);
				const float d = abs(PrevDepth[t]);
				float3 n;
				if (PreviousNormal(t, n) && d > 0.0 && d < 0.999999 &&
					HR_Accept(dot(Ng, PositionAt((float2(t) + 0.5) * RenderSize.zw, d, PrevInvViewProj) - Q0), planeTol, kHRPlane)) {
					sum += n;
					count += 1.0;
				}
			}
			const float l = length(sum);
			if (l > 1e-3)
				word = LampNormalPack(OctEncode(sum / l), LampSpreadOf(l / count));
		}
	}
	LampNormal[p] = word;
}
#else
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int2 p = int2(dtid.xy);
	if (any(float2(p) >= RenderSize.xy))
		return;
	const uint debugView = Flags.y;
	const float depth = Depth[p];
	uint packed = 0u;
	float4 debug = 0.0;
	bool unusedForAO = false;  // (48a) RTAO never reads this pixel (RT_REFLECT: still prepared for the reflection rays)
#if defined(RT_REFLECT)
	uint reflectPacked = 0u;
	int2 reflectQ = int2(-1, -1);  // last frame's pixel the reflection data is read from (-1 = none)
#endif
	[branch] if (depth > 0.0 && depth < 0.999999)
	{
		const float3 P = PositionAtPixel(p, depth);
		const float dist = length(P);
		// (47p) The trace reads this only where its weight is above 0 (inside its rect, nearer than its fade end): elsewhere "no
		// smooth normal", as for the sky. 64 units / 1 % of margin cover the two passes' float differences.
		unusedForAO = SkipFade.y > 0.0 && debugView == 0u &&
		              (dist >= SkipFade.x * 1.01 + 64.0 || P.x < SkipRect.x - 64.0 || P.y < SkipRect.y - 64.0 || P.x > SkipRect.z + 64.0 || P.y > SkipRect.w + 64.0);
#if !defined(RT_REFLECT)
		[branch] if (unusedForAO)
		{
			Output[p] = 0.0;
			return;
		}
#endif
		// This frame's depth normal, exactly as TraceAOCS builds Ng (per axis the neighbour with the smaller depth step).
		const int2 maxP = int2(RenderSize.xy) - 1;
		const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
		const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
		const float dl = Depth[pl], dr = Depth[pr], du = Depth[pu], dd = Depth[pd];
		const float3 V = dist > 0.0 ? -P / dist : float3(0, 0, 1);
		float3 Ng = RtDepthNormal(P, depth, dl, dr, du, dd, PositionAtPixel(pl, dl), PositionAtPixel(pr, dr), PositionAtPixel(pu, du), PositionAtPixel(pd, dd), V, kRtNormalFlip);  // (A2) Common/SurfaceNormal.hlsli
		// (47k) Tolerances by the pixel's world size over the view angle.
		const float footprint = length(PositionAt((float2(p) + float2(1.5, 0.5)) * RenderSize.zw, depth, InvViewProj) - P);
		const float slant = footprint / max(dot(Ng, V), 0.2);
#if defined(HR_ONE_RULE)
		const float tolA = HR_Tolerance(0.0, slant, kHRAoNormalA);  // (stage C) the one test
		const float tolB = HR_Tolerance(0.0, slant, kHRAoNormalB);
#else
		const float tolA = 1.5 + 4.0 * slant;
		const float tolB = 6.0 + 8.0 * slant;
#endif

		// A. Camera only: this point in last frame's camera space and screen.
		const float3 prevP = P + CameraDelta.xyz;
		const float4 clip = mul(PrevViewProj, float4(prevP, 1.0));
		float3 nA = Ng, nB = Ng;
		float cA = 0.0, cB = 0.0;
		bool dataA = false, dataB = false;
		[branch] if (clip.w > 1e-4)
		{
			const float2 uvA = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
			int2 q0A, qA;
			float errA;
			const bool inA = CandidateSearch(uvA, prevP, q0A, qA, errA);
			cA = CandidateFinish(inA, qA, errA, tolA, Ng, nA, dataA);
#if defined(RT_REFLECT)
			int2 reflectQB = int2(-1, -1);  // (48d) the motion candidate's pixel (its 3x3 best match)
#endif
			// B. Constant velocity: last frame's motion at the point it moved from (two fixed-point steps from the camera guess).
			const float2 uv = (float2(p) + 0.5) * RenderSize.zw;
			float2 uvB = uvA;
			[unroll] for (int i = 0; i < 2; ++i)
			{
				const int2 q = int2(clamp(uvB, 0.0, 0.999999) * RenderSize.xy);
				uvB = uv + PrevMotion[q];
			}
			// A moving surface moved: allow its motion in a frame (a walking character: a few units) on top of the depth noise.
			// (47r) The same spot as A (same pixel, both in screen): A's search with B's tolerance.
			const bool inB = !(any(uvB <= 0.0) || any(uvB >= 1.0));
#if defined(RT_REFLECT)
			// (48d) The same two candidates as below (Candidate = CandidateSearch + CandidateFinish), keeping the motion candidate's pixel.
			[branch] if ((Flags.x & 2u) && inA && inB && all(int2(uvB * RenderSize.xy) == q0A))
			{
				cB = CandidateFinish(true, qA, errA, tolB, Ng, nB, dataB);
				reflectQB = qA;
			}
			else
			{
				int2 q0B, qB;
				float errB;
				const bool inB2 = CandidateSearch(uvB, prevP, q0B, qB, errB);
				cB = CandidateFinish(inB2, qB, errB, tolB, Ng, nB, dataB);
				reflectQB = qB;
			}
			[branch] if (ReflectFlags.y & 1u)
			{
				// The material of the more confident candidate (a moving character: the motion one; a static surface: the camera one).
				if (dataA && dataB)
					reflectQ = cB > cA ? reflectQB : qA;
				else if (dataA)
					reflectQ = qA;
				else if (dataB)
					reflectQ = reflectQB;
			}
			else
			{
				// 48a: the camera candidate whenever it had data.
				if (dataA)
					reflectQ = qA;
				else if (dataB)
					reflectQ = clamp(int2(uvB * RenderSize.xy), int2(0, 0), int2(RenderSize.xy) - 1);
			}
#else
			[branch] if ((Flags.x & 2u) && inA && inB && all(int2(uvB * RenderSize.xy) == q0A))
				cB = CandidateFinish(true, qA, errA, tolB, Ng, nB, dataB);
			else
				cB = Candidate(uvB, prevP, tolB, Ng, nB, dataB);
#endif
		}
		const float c = max(cA, cB);
		// (47k) Below full confidence the fallback is the ring-smoothed depth normal (only computed there).
		float3 fallback = Ng;
		[branch] if (c < 0.999)
			fallback = RingSmoothedNormal(p, P, Ng, footprint);
		float3 n = Ng;
		[branch] if (c > 0.0)
		{
			float3 ns = nA * cA + nB * cB;
			const float l = length(ns);
			ns = l > 1e-5 ? ns / l : Ng;
			n = normalize(lerp(fallback, ns, c));
		}
		else
			n = fallback;
		[branch] if (c > 0.0 || dot(n, Ng) < 0.99999)
		{
			const float2 e = OctEncode(n) * 0.25 + 0.5;
			packed = (f32tof16(e.x) << 16) | f32tof16(e.y);
		}
#if defined(RT_REFLECT)
		[branch] if (reflectQ.x >= 0)
		{
			const float3 reflectance = max(PrevReflectance[reflectQ].rgb, 0.0);
			const float roughness = saturate(1.0 - PrevNormal[reflectQ].z);
			// (48d) Importance: how visible the reflection is (its weight, F0 0.04 = a plain dielectric = 1) times the roughness fade.
			const float importance = (1.0 - smoothstep(ReflectSelect.x, ReflectSelect.y, roughness)) * saturate(dot(reflectance, float3(0.2126, 0.7152, 0.0722)) / 0.04);
			// Past the SSR distance limit the composite never reads the specular result (the same view-axis distance as SSRT's limit).
			bool inRange = true;
			[branch] if (ReflectSelect.z > 0.0)
			{
				const float3 forward = normalize(PositionAt(float2(0.5, 0.5), 0.5, InvViewProj));
				inRange = dot(P, forward) < ReflectSelect.z * 1.01;
			}
			// (53f) The density class and whether this pixel traces this frame (deterministic, rotating phase).
			const uint frame = ReflectFlags.x;
			const bool resolve = (ReflectFlags.z & 2u) != 0u;
			uint densityClass = 0u;
			const bool mirrors = (ReflectFlags.z & 4u) != 0u;  // (53p)
			[flatten] if (mirrors)
			{
				// (53p) Mirrors: below the ramp's end, reflectance as the importance's own gate; no density classes (the consumer's weight ramp fades it).
				if ((ReflectFlags.z & 1u) && roughness < ReflectSelect.y && saturate(dot(reflectance, float3(0.2126, 0.7152, 0.0722)) / 0.04) >= 1.0 / 32.0 && inRange)
					densityClass = 1u;
			}
			else if ((ReflectFlags.z & 1u) && importance >= 1.0 / 32.0 && inRange)
				densityClass = (!resolve || importance >= 0.6) ? 1u : (importance >= 0.25 ? 2u : 3u);
			bool traces = densityClass == 1u;
			// (53k) Spread Phases: the corner order runs over 8 frames, low-discrepancy (0 3 1 2 3 0 2 1: diagonal corners follow each
			// other), instead of the period-4 raster order; the screen still steps together (the 53h smoothing's stride-2 taps assume one
			// lattice per frame: per-block offsets measured 7-18 % more temporal noise offline and were dropped). Each corner twice per 8 frames.
			uint phase3 = frame;
			[branch] if (ReflectFlags.w & kSpreadPhases)
			{
				static const uint kOrder8[8] = { 0u, 3u, 1u, 2u, 3u, 0u, 2u, 1u };
				phase3 = kOrder8[frame & 7u];
			}
			[flatten] if (densityClass == 2u)
				traces = ((uint(p.x) + uint(p.y) + frame) & 1u) == 0u;
			else if (densityClass == 3u)
				traces = (uint(p.x) & 1u) == (phase3 & 1u) && (uint(p.y) & 1u) == ((phase3 >> 1) & 1u);
			// (53k) Trace Only Where the Screen Missed (land): only near last frame's screen misses.
			[branch] if (traces && (ReflectFlags.w & kMissMask))
				traces = ScreenMissedNear(reflectQ);
			if (traces) {
				const uint2 o = uint2(round(saturate(OctEncode(n) * 0.5 + 0.5) * 2047.0));
				reflectPacked = o.x | (o.y << 11) | (uint(round((mirrors ? 0.0 : roughness) * 63.0)) << 22) | (uint(round(saturate(c) * 3.0)) << 28) | (densityClass << 30);
			}
		}
#endif
		[branch] if (debugView != 0u)
		{
			if (debugView == 1u) {
				debug = (dataA || dataB) ? float4(lerp(float3(1.0, 0.15, 0.1), float3(0.1, 1.0, 0.2), c), 1.0) : float4(0.1, 0.2, 1.0, 1.0);
			} else if (debugView == 2u) {
				// As TraceAOCS uses it: bent back toward Ng where they disagree by more than ~73 degrees.
#if defined(HR_ONE_RULE)
				const float keep = HR_Agree(0.0, 1.0, n, Ng, kHRAoKeep);  // (stage C) as TraceAOCS
#else
				const float keep = smoothstep(0.1, 0.3, dot(n, Ng));
#endif
				const float3 b = normalize(lerp(Ng, n, keep));
				debug = float4(b * 0.5 + 0.5, 1.0);
			} else {
				debug = float4(Ng * 0.5 + 0.5, 1.0);
			}
		}
	}
#if defined(RT_REFLECT)
	Output[p] = asfloat(unusedForAO ? 0u : packed);
	ReflectPrep[p] = reflectPacked;
#else
	Output[p] = asfloat(packed);
#endif
	[branch] if (debugView != 0u)
		DebugOut[p] = debug;
}
#endif  // RT_LAMP_NORMAL
