// (45) Ray Tracing (prototype): copies what the ray tracer reads into its shared texture
// (R32_FLOAT: two-channel formats cannot be shared with D3D12, 45d):
//   |value| = the depth the engine's sun shadow mask was computed from (after the depth prepass)
//   sign    = negative where the engine's sun shadow mask (red channel) is already 0, so the
//             tracer can skip those pixels. Readers take abs() for the depth.
// (53r) RT_BODY_MARK (No Patches on Bodies on): the lowest mantissa bit = character skin (set) or not (cleared), a change of at most one
// ulp of the depth. Skin = last frame's G-buffer masks (Lighting's SSS + SKIN output: x the skin's alpha, y the human mark), still
// in their target at this point (the G-buffer clears it later), reprojected to this frame: with the camera (a static or slow body) and
// with last frame's motion vectors at constant velocity (a walking character; uvPrev = uv + Motion[uvPrev], two steps, as CombineCS),
// dilated over a 5 x 5 footprint (3 x 3 taps, 2-pixel stride) where a tap shows this surface (its distance within 2 % + 4 units: the mark
// never spreads across a silhouette onto the background).

#include "RayTracing/Common.hlsli"
#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test
#endif
#if defined(RT_NEW_PATH)  // (A2) the new-path twin (RayTracing GetShader: launch-latched with Visibility Rules New)
#	include "Common/SurfaceNormal.hlsli"
#endif

Texture2D<float> Depth : register(t0);
Texture2D<float4> Mask : register(t1);
RWTexture2D<float> Output : register(u0);

#if defined(RT_BODY_MARK)
Texture2D<float4> PrevMasks : register(t2);   // RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS (MASKS): last frame's
Texture2D<float2> PrevMotion : register(t3);  // kMOTION_VECTOR: last frame's
Texture2D<float> PrevDepth : register(t4);    // (53v) a copy of last frame's DepthMask (BodyParams.z)
// (54r F2) The first-person view's own draws, last frame: kMAIN's depth copied right before it (t5) and right after it (t6). Where they differ,
// the first-person view (arms, weapon) drew the pixel, and so wrote its masks: a mark there names no character (the view is drawn after the
// depth copy the trace reads: under it lies the world or an NPC). Null views (not first person last frame, or not the new rules with the
// character table: RayTracing::PrepareDepthMask): both read 0, no change.
Texture2D<float> PrevFirstPersonBefore : register(t5);
Texture2D<float> PrevFirstPersonAfter : register(t6);

cbuffer BodyMarkCB : register(b1)
{
	row_major float4x4 BodyPrevViewProj;  // last frame's unjittered view-projection, taking positions relative to this frame's camera
	float4 BodyParams;                    // x 1 = BodyPrevViewProj valid ((53af) 2 = valid + D. the mark checked against last frame), (53v) y 1 = the tight mark (No Shadow Ghost Next to Bodies), z 1 = PrevDepth
	                                      // holds last frame's DepthMask, (53w) w 1 = the actor mark (see MarkAt)
};

static const float kSkinThreshold = 0.004;  // about 1 / 255: any skin output

// (53w) BodyParams.w 1, "Hair and Clothing: Works With Characters on Shadow Map": Lighting also marks a character's non-skin pixels (hair,
// clothing, armour: its IsActorGeometry draws) with Masks.y = 0.5 (skin writes 1 or 0 there, with x = its alpha). Then skin = x above the
// threshold or y > kSkinMarkMin, the actor mark = any other y > kActorMarkMin. Returns 1 skin, 2 actor (not skin), 0 none; w 0: 53v's test.
static const float kSkinMarkMin = 0.75;
static const float kActorMarkMin = 0.25;

uint MarkAt(float2 uv)
{
	if (any(uv < 0.0) || any(uv >= 1.0))
		return 0u;
	const int2 t = int2(uv * float2(Size.xy));
	if (PrevFirstPersonBefore[t] != PrevFirstPersonAfter[t])
		return 0u;  // (54r F2) drawn by the first-person view: no character's mark
	const float2 m = PrevMasks[t].xy;
	if (BodyParams.w > 0.0)
		return (m.x > kSkinThreshold || m.y > kSkinMarkMin) ? 1u : (m.y > kActorMarkMin ? 2u : 0u);
	return (m.x > kSkinThreshold || m.y > kSkinThreshold) ? 1u : 0u;
}

// (53v) The tight mark: a static surface's skin sample counts only where last frame showed this surface there, not a nearer one (the body that
// stood in front of the wall last frame: its skin reprojected onto the wall it uncovered). a_w: the view depth the sample's surface had last
// frame (its camera reprojection); last frame's view depth at uv from PrevDepth through rows 2 / 3 of BodyPrevViewProj (z = A + B / w).
bool SameSurfaceLastFrame(float2 uv, float a_w)
{
	if (any(uv < 0.0) || any(uv >= 1.0))
		return false;
	const float z = abs(PrevDepth[int2(uv * float2(Size.xy))]);
	if (RTIsSky(z))
		return true;  // nothing nearer stood there
	const float4 r2 = BodyPrevViewProj[2], r3 = BodyPrevViewProj[3];
	const float a = dot(r2.xyz, r3.xyz) / max(dot(r3.xyz, r3.xyz), 1e-20);
	const float b = r2.w - a * r3.w;
	const float wPrev = abs(z - a) > 1e-12 ? b / (z - a) : -1.0;
#if defined(HR_ONE_RULE)
	return !(wPrev > 0.0) || HR_Accept(wPrev - a_w, HR_Tolerance(a_w, 0.0, kHRBodyNotNearer), kHRBodyNotNearer);  // (stage C) the one test, one-sided: nothing nearer by more than T
#else
	return !(wPrev > 0.0) || wPrev >= a_w - (a_w * 0.005 + 1.0);
#endif
}

// (53af) D. "Skin Mark: Checked Against Last Frame" (BodyParams.x 2): the camera reprojection of a tap is consistent when last frame showed a
// surface at the same view depth there (within the tolerance of SameSurfaceLastFrame, both sides): the tap's surface stood still in the world
// and last frame's mark at that spot is its own -- history acceptance by depth agreement (TAA / NRD disocclusion test), not by the motion
// guess. False off screen, on sky, or without a usable depth.
bool SameDepthLastFrame(float2 uv, float a_w)
{
	if (any(uv < 0.0) || any(uv >= 1.0) || !(a_w > 0.0))
		return false;
	const float z = abs(PrevDepth[int2(uv * float2(Size.xy))]);
	if (RTIsSky(z))
		return false;
	const float4 r2 = BodyPrevViewProj[2], r3 = BodyPrevViewProj[3];
	const float a = dot(r2.xyz, r3.xyz) / max(dot(r3.xyz, r3.xyz), 1e-20);
	const float b = r2.w - a * r3.w;
	const float wPrev = abs(z - a) > 1e-12 ? b / (z - a) : -1.0;
#if defined(HR_ONE_RULE)
	return HR_Accept(wPrev > 0.0, wPrev - a_w, HR_Tolerance(a_w, 0.0, kHRBodyHistory), kHRBodyHistory);  // (stage C) the one same-surface test
#else
	return wPrev > 0.0 && abs(wPrev - a_w) <= a_w * 0.005 + 1.0;
#endif
}

// (53w) 1 = skin, 2 = the actor mark only (BodyParams.w), 0 = none (was a bool: skin).
uint BodyAt(int2 p, float depth)
{
	const float2 size = float2(Size.xy);
	const int2 maxP = int2(Size.xy) - 1;
	const float3 P = RTPosition(p, depth);
	const float dist = length(P);
#if defined(HR_ONE_RULE)
	const float tolerance = HR_Tolerance(dist, 0.0, kHRNear);
#else
	const float tolerance = dist * 0.02 + 4.0;
#endif
	// The motion candidate's offset, made at the pixel and shared by the taps (a body moves as a whole at this scale).
	const float2 uv = (float2(p) + 0.5) / size;
	float2 m = uv;
	[unroll] for (int i = 0; i < 2; ++i)
	{
		const int2 q = int2(clamp(m, 0.0, 0.999999) * size);
		m = uv + PrevMotion[q];
	}
	const float2 motionOffset = m - uv;
	const bool camera = BodyParams.x > 0.0;
	const bool check = BodyParams.x > 1.5 && BodyParams.z > 0.0;  // (53af) D.: Skin Mark: Checked Against Last Frame (needs PrevDepth)
	// (53v) The tight mark: taps on the pixel's own tangent plane only (its 1-pixel depth normal; a body 2 units in front of a wall is not the
	// wall), and on a static pixel (its motion = the camera's) every skin sample checked against last frame's depth.
	const bool tight = BodyParams.y > 0.0;
	float3 n = 0.0;
	bool still = false;
	[branch] if (tight)
	{
		const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
		const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
		const float dl = Depth[pl], dr = Depth[pr], du = Depth[pu], dd = Depth[pd];
#if defined(RT_NEW_PATH)
		n = RtDepthNormal(P, depth, dl, dr, du, dd, RTPosition(pl, dl), RTPosition(pr, dr), RTPosition(pu, du), RTPosition(pd, dd), float3(0.0, 0.0, 0.0), kRtNormalZero);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule variant: the former lines (spec-r1-r2 A13), deleted with the old arm
		const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - RTPosition(pl, dl) : RTPosition(pr, dr) - P;
		const float3 dy = abs(du - depth) < abs(dd - depth) ? P - RTPosition(pu, du) : RTPosition(pd, dd) - P;
		const float3 c = cross(dy, dx);
		n = dot(c, c) > 1e-24 ? normalize(c) : 0.0;
#endif
		[branch] if (camera && BodyParams.z > 0.0)
		{
			const float4 clip = mul(BodyPrevViewProj, float4(P, 1.0));
			if (clip.w > 1e-4) {
				const float2 uvCam = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
				still = all(abs((uvCam - (uv + motionOffset)) * size) < 0.5);
			}
		}
	}
	uint found = 0u;  // (53w) an actor-mark tap; a skin tap still wins (returns at once)
	[loop] for (uint k = 0u; k < 9u; ++k)
	{
		const int2 q = clamp(p + int2(int(k % 3u) * 2 - 2, int(k / 3u) * 2 - 2), int2(0, 0), maxP);
		const float dq = Depth[q];
		if (RTIsSky(dq))
			continue;
		const float3 Pq = RTPosition(q, dq);
#if defined(HR_ONE_RULE)
		if (HR_Reject(length(Pq) - dist, tolerance, kHRNear))
#else
		if (abs(length(Pq) - dist) > tolerance)
#endif
			continue;
#if defined(HR_ONE_RULE)
		if (tight && HR_Reject(dot(Pq - P, n), HR_Tolerance(dist, 0.0, kHRBodyPlane), kHRBodyPlane))
#else
		if (tight && abs(dot(Pq - P, n)) > dist * 0.003 + 0.5)
#endif
			continue;
		float wq = 0.0;  // (53v) the tap's view depth last frame (camera reprojection)
		float2 uvCamQ = -1.0;
		[branch] if (camera)
		{
			const float4 clip = mul(BodyPrevViewProj, float4(Pq, 1.0));
			[branch] if (clip.w > 1e-4)
			{
				uvCamQ = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
				wq = clip.w;
			}
		}
		const float2 uvq = (float2(q) + 0.5) / size;
		// (53af) D.: every tap checked against last frame's depth, whether or not the pixel is still. The camera reprojection first: when last
		// frame showed this tap's surface there (same depth), its mark is the answer and the motion guess (constant velocity: wrong by many pixels
		// on the frame the camera starts or stops) is not asked -- it stamped last frame's skin onto hair-fringe pixels for one frame on a fast
		// dolly. Otherwise (a surface that moved on its own, uncovered or hidden) both candidates as before, each with the same-surface test.
		[branch] if (check)
		{
			[branch] if (SameDepthLastFrame(uvCamQ, wq))
			{
				const uint markS = MarkAt(uvCamQ);
				if (markS == 1u)
					return 1u;
				if (markS == 2u)
					found = 2u;
				continue;
			}
			const uint markMs = MarkAt(uvq + motionOffset);
			if (markMs != 0u && SameSurfaceLastFrame(uvq + motionOffset, wq)) {
				if (markMs == 1u)
					return 1u;
				found = 2u;
			}
			const uint markCs = wq > 0.0 ? MarkAt(uvCamQ) : 0u;
			if (markCs != 0u && SameSurfaceLastFrame(uvCamQ, wq)) {
				if (markCs == 1u)
					return 1u;
				found = 2u;
			}
			continue;
		}
		const uint markM = MarkAt(uvq + motionOffset);
		if (markM != 0u && (!still || SameSurfaceLastFrame(uvq + motionOffset, wq))) {
			if (markM == 1u)
				return 1u;
			found = 2u;
		}
		const uint markC = wq > 0.0 ? MarkAt(uvCamQ) : 0u;
		if (markC != 0u && (!still || SameSurfaceLastFrame(uvCamQ, wq))) {
			if (markC == 1u)
				return 1u;
			found = 2u;
		}
	}
	return found;
}
#endif

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= Size.xy))
		return;
	const float depth = Depth[dtid.xy];
#if defined(RT_BODY_MARK)
	// (53w) With the actor mark (BodyParams.w) bit 1 is a mark too: character but not skin (at most 3 ulps of the depth).
	uint bits = asuint(Mask[dtid.xy].x <= (0.5 / 255.0) ? -depth : depth) & (BodyParams.w > 0.0 ? ~3u : ~1u);
	[branch] if (!RTIsSky(depth))
	{
		const uint body = BodyAt(int2(dtid.xy), depth);
		if (body == 1u)
			bits |= 1u;
		else if (body == 2u)
			bits |= 2u;
	}
	Output[dtid.xy] = asfloat(bits);
#else
	Output[dtid.xy] = Mask[dtid.xy].x <= (0.5 / 255.0) ? -depth : depth;
#endif
}
