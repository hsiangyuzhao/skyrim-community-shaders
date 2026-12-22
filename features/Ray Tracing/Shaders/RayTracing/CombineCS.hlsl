// (45) Ray Tracing (prototype): merges the traced sun visibility into the engine's shadow mask.
//
//   mask.r = lerp(mask.r, min(mask.r, rt), w)
//
// rt is the traced visibility after the denoiser; w is 1 inside the traced area and fades to 0
// over the hand-off band at its edge, where the cascades / terrain shadows take over again.
// mask.gba (local shadowed lights) are copied unchanged.
// Screen Space Shadows inside the traced area (Lighting multiplies them with the mask):
//   combine (45j) / non-RT casters only (45k): kept, rewritten as min(mask, sss) / mask so that
//     mask * sss' = min(mask, sss): contact shadows of everything the ray tracer does not see
//     (grass, leaves, characters left to the shadow map) stay, and where both see the same
//     shadow it is not darkened twice. (45l) The 45i hand-off is gone (non-RT casters only with
//     contact length 0 is what it was meant to be).
//
// Denoisers (45l):
//   Off / DLSS RR: the small depth-aware filter of 45j (radius Band.y; 0 for DLSS RR).
//   Temporal: that small filter, then the clamped history of Penumbra (the 45j blend had no
//     visible effect on world-locked noise: it averaged identical frames).
//   Penumbra: the penumbra filter of this frame (full or half resolution, upsampled here), then
//     the clamped history: reprojected with the camera (bilinear, each tap checked against the
//     expected distance), clamped to this frame's 3x3 mean +- k sigma, blended with 1 / length.
//   NRD SIGMA: SIGMA's denoised shadow, nothing of ours.
// The debug views are written as colour + opacity for OverlayCS.

#include "RayTracing/Common.hlsli"
#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"
#endif
#if defined(RT_NEW_PATH)  // (A2) the new-path twin (RayTracing GetShader: launch-latched with Visibility Rules New)
#	include "Common/SurfaceNormal.hlsli"
#endif

Texture2D<float4> Mask : register(t0);
Texture2D<unorm float4> Visibility : register(t1);  // r visibility, g coverage, w flags (R8G8B8A8_UNORM)
Texture2D<float> DepthMask : register(t2);  // signed depth, see PrepareCS (R32_FLOAT)
Texture2D<float> SigmaShadow : register(t3);  // (45l) NRD SIGMA OUT_SHADOW_TRANSLUCENCY (sqrt of the shadow)
Texture2D<float2> Denoised : register(t4);   // (45k) Penumbra: spatially filtered visibility, radius (px); (45l) half size with kFlagDenoiseHalf
Texture2D<float4> History4In : register(t5); // (45k) visibility, distance (-1 = none), history length (frames)

RWTexture2D<unorm float4> OutMask : register(u0);
RWTexture2D<unorm float> ScreenSpaceShadows : register(u1);
RWTexture2D<unorm float4> DebugColor : register(u2);
RWTexture2D<float4> History4Out : register(u4);  // (45k)
// (U1-3) 1 where the trace had no answer and no valid neighbour filled it (the engine's mask stands here: Common.hlsli RTSunFallback), inside
// the traced area; 0 elsewhere. Lighting's A1 owner of the sun reads it per pixel (LightLimitFix.hlsli A1SunAnswered, PS t66).
// (contract S3) .yzw: what the mask was made of, mask.r = lerp(y, min(y, z), w): the engine's mask, the traced visibility, its weight. A garment layer that
// borrows the mask takes its own share off the traced part alone (PointLightShadows.hlsli SunWithoutOwnLayer).
RWTexture2D<unorm float4> SunFallbackOut : register(u3);

bool TracedPixel(int2 q, uint flags)
{
	const float sq = DepthMask[q];
	const float dq = abs(sq);
	if (RTIsSky(dq) || ((flags & kFlagTraceSkipped) && sq < 0.0))
		return false;
	const float3 Pq = RTPosition(q, dq);
	return Pq.x >= Rect.x && Pq.y >= Rect.y && Pq.x <= Rect.z && Pq.y <= Rect.w;
}

/// (U1-3) A traced pixel that is a sample of pixel a_p's statistics: not one without an answer (Common.hlsli RTSunNoSample), unless it is a_p
/// itself (a filled pixel takes its own value into its own output).
bool TracedSample(int2 q, int2 a_p, uint flags)
{
	return TracedPixel(q, flags) && (all(q == a_p) || !RTSunNoSample(Visibility[q], flags));
}

uint VisFlags(int2 q)
{
	return uint(Visibility[q].w * 255.0 + 0.5);
}

int2 HalfSize()
{
	return int2((Size.xy + 1u) / 2u);
}

// The small depth-aware filter of the traced visibility (45j; radius Band.y, 0 = the pixel itself).
// Pixels the trace skipped (engine mask already 0) hold a placeholder 0 and are left out.
float SmallFilter(int2 p, float dist, uint flags)
{
	const bool skipped = (flags & kFlagTraceSkipped) != 0u;
	const int radius = int(Band.y);
	const float sigma = float(radius * radius) + 0.5;
	float sum = 0.0, weights = 0.0;
	for (int dy = -radius; dy <= radius; ++dy) {
		for (int dx = -radius; dx <= radius; ++dx) {
			const int2 q = clamp(p + int2(dx, dy), int2(0, 0), int2(Size.xy) - 1);
			const float sq = DepthMask[q];
			const float dq = abs(sq);
			if (RTIsSky(dq) || (skipped && sq < 0.0))
				continue;
			if (any(q != p) && RTSunNoSample(Visibility[q], flags))
				continue;  // (U1-3) a pixel without an answer is no sample of its neighbours
			const float distQ = length(RTPosition(q, dq));
#if defined(HR_ONE_RULE)
			const float wt = HR_EdgeWeight(distQ - dist, HR_Tolerance(dist, 0.0, kHRPlane)) * exp(-float(dx * dx + dy * dy) / sigma);
#else
			const float wt = exp(-abs(distQ - dist) / (dist * 0.01 + 2.0)) * exp(-float(dx * dx + dy * dy) / sigma);
#endif
			sum += Visibility[q].x * wt;
			weights += wt;
		}
	}
	return weights > 0.0 ? sum / weights : Visibility[p].x;
}

// (45l) The half-resolution penumbra filter brought back to this pixel (PenumbraUpsample): bilinear over the four nearest half samples,
// each weighted by how close its depth is to this pixel's; where the filter radius is under a pixel (contact shadows) this pixel's own
// traced value is kept. (53b) Common/PenumbraFilter.hlsli, shared with Volumetric Shadows' Soft Sun Shadows; these name its inputs.
#define PF_UPSAMPLE
#define PF_UP_RAW(p) Visibility[p].x
#define PF_UP_HALF_SIZE HalfSize
#define PF_UP_DENOISED Denoised
#define PF_POSITION RTPosition
#define PF_DEPTH(f) abs(DepthMask[f])
#include "Common/PenumbraFilter.hlsli"
// (45k) This frame's 3x3 statistics for the history clamp: the penumbra filter's values (full or
// half resolution), or (Temporal) the traced values themselves.
void TemporalStats(int2 p, uint flags, out float mean, out float sigma, out float n)
{
	mean = 0.0;
	n = 0.0;
	float m2 = 0.0;
	if ((flags & kFlagSpatial) && (flags & kFlagDenoiseHalf)) {
		const int2 h = int2(uint2(p) / 2u);
		const int2 maxH = HalfSize() - 1;
		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				const float v = Denoised[clamp(h + int2(dx, dy), int2(0, 0), maxH)].x;
				if (v < 0.0)
					continue;
				mean += v;
				m2 += v * v;
				n += 1.0;
			}
		}
	} else {
		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				const int2 q = clamp(p + int2(dx, dy), int2(0, 0), int2(Size.xy) - 1);
				if (!TracedSample(q, p, flags))  // (U1-3)
					continue;
				const float v = (flags & kFlagSpatial) ? Denoised[q].x : Visibility[q].x;
				mean += v;
				m2 += v * v;
				n += 1.0;
			}
		}
	}
	if (n > 0.0) {
		mean /= n;
		sigma = sqrt(max(m2 / n - mean * mean, 0.0));
	} else {
		sigma = 0.0;
	}
}

// (45k) The bilinear history taps at prevPos (last frame's pixel, centre at +0.5), each checked against the expected distance
// ((47y) split out: the camera and the motion candidate share it). Returns the bilinear weight of the valid taps.
float HistoryTaps(float2 prevPos, float expected, float tolerance, out float hv, out float hl)
{
	const int2 base = int2(floor(prevPos));
	const float2 f = prevPos - float2(base);
	hv = 0.0;
	hl = 0.0;
	float hw = 0.0;
	[unroll] for (int t = 0; t < 4; ++t)
	{
		const int2 o = int2(t & 1, t >> 1);
		const int2 q = clamp(base + o, int2(0, 0), int2(Size.xy) - 1);
		const float4 h = History4In[q];
		const float bw = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
#if defined(HR_ONE_RULE)
		if (HR_Accept(h.y > 0.0, h.y - expected, tolerance, kHRHistoryRadial) && bw > 0.0) {
#else
		if (h.y > 0.0 && abs(h.y - expected) <= tolerance && bw > 0.0) {
#endif
			hv += h.x * bw;
			hl += h.z * bw;
			hw += bw;
		}
	}
	return hw;
}

// (47y) "Moving Characters: Keep Shadow History" (kFlagMotionHistory). This pass runs before this frame's G-buffer, so the motion
// vectors at t7 are LAST frame's (StartDeferred clears the target later; as RTAO's AONormalPrepCS candidate B). At constant velocity
// this pixel's point was last frame at prevUv = uv + Motion[prevUv]: two fixed-point steps from the camera guess. A wrong guess
// (stale / cleared vectors) only fails the distance test below.
Texture2D<float2> PrevMotion : register(t7);
static const float kMotionTryBelow = 0.5;     // the camera candidate's valid tap weight under which the motion candidate is tried
static const float kMotionTolerance = 8.0;    // extra distance allowed (units): the surface itself moved (a walking character)

float2 MotionPrevUv(int2 p, float2 a_startUv)
{
	const float2 uv = (float2(p) + 0.5) / float2(Size.xy);
	float2 m = a_startUv;
	[unroll] for (int i = 0; i < 2; ++i)
	{
		const int2 q = int2(clamp(m, 0.0, 0.999999) * float2(Size.xy));
		m = uv + PrevMotion[q];
	}
	return m;
}

// (47y) "Moving Characters: Smooth When No History" (kFlagNoHistorySmooth): a pixel without usable history takes, instead of this
// frame's value alone, a blend toward a small plane-weighted mean of this frame's spatial result (5x5 full / 3x3 half samples,
// Gaussian sigma 1.5 px). Where this frame's 3x3 agrees (sigma 0: contact shadows, plain light) nothing changes.
static const float kNoHistoryBlend = 0.75;

float NoHistorySmooth(int2 p, float3 P, float rt, uint flags, float sigma)
{
	if (sigma <= 0.0)
		return rt;
	const float dist = length(P);
	const int2 maxP = int2(Size.xy) - 1;
	float3 N;
	{
		const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
		const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
		const float d0 = abs(DepthMask[p]);
		const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
#if defined(RT_NEW_PATH)
		N = RtDepthNormal(P, d0, dl, dr, du, dd, RTPosition(pl, dl), RTPosition(pr, dr), RTPosition(pu, du), RTPosition(pd, dd), (dist > 0.0 ? -P / dist : float3(0, 0, 1)), kRtNormalUnit);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule variant: the former lines (spec-r1-r2 A13), deleted with the old arm
		const float3 dx = abs(dl - d0) < abs(dr - d0) ? P - RTPosition(pl, dl) : RTPosition(pr, dr) - P;
		const float3 dy = abs(du - d0) < abs(dd - d0) ? P - RTPosition(pu, du) : RTPosition(pd, dd) - P;
		N = cross(dy, dx);
		const float len = length(N);
		N = len > 1e-12 ? N / len : (dist > 0.0 ? -P / dist : float3(0, 0, 1));
#endif
	}
#if defined(HR_ONE_RULE)
	const float planeTolerance = HR_Tolerance(dist, 0.0, kHRPlane);
#else
	const float planeTolerance = dist * 0.01 + 2.0;
#endif
	float sum = rt, weights = 1.0;
	[branch] if ((flags & kFlagSpatial) && (flags & kFlagDenoiseHalf))
	{
		const int2 h = int2(uint2(p) / 2u);
		const int2 maxH = HalfSize() - 1;
		[loop] for (uint k = 0u; k < 9u; ++k)
		{
			const int2 q = clamp(h + int2(int(k % 3u) - 1, int(k / 3u) - 1), int2(0, 0), maxH);
			const float v = Denoised[q].x;
			const int2 fq = q * 2;
			const float dq = abs(DepthMask[fq]);
			[branch] if (v >= 0.0 && !RTIsSky(dq))
			{
				const float2 r = float2(fq) + 0.5 - (float2(p) + 0.5);
#if defined(HR_ONE_RULE)
				const float w = HR_EdgeWeight(dot(N, RTPosition(fq, dq) - P), planeTolerance) * exp(-dot(r, r) / 4.5);
#else
				const float w = exp(-abs(dot(N, RTPosition(fq, dq) - P)) / planeTolerance) * exp(-dot(r, r) / 4.5);
#endif
				sum += v * w;
				weights += w;
			}
		}
	}
	else
	{
		[loop] for (uint k = 0u; k < 25u; ++k)
		{
			const int2 o = int2(int(k % 5u) - 2, int(k / 5u) - 2);
			const int2 q = clamp(p + o, int2(0, 0), maxP);
			[branch] if (any(o != 0) && TracedSample(q, p, flags))  // (U1-3)
			{
				const float v = (flags & kFlagSpatial) ? Denoised[q].x : Visibility[q].x;
#if defined(HR_ONE_RULE)
				const float w = HR_EdgeWeight(dot(N, RTPosition(q, abs(DepthMask[q])) - P), planeTolerance) * exp(-float(o.x * o.x + o.y * o.y) / 4.5);
#else
				const float w = exp(-abs(dot(N, RTPosition(q, abs(DepthMask[q])) - P)) / planeTolerance) * exp(-float(o.x * o.x + o.y * o.y) / 4.5);
#endif
				sum += v * w;
				weights += w;
			}
		}
	}
	return lerp(rt, sum / weights, kNoHistoryBlend);
}

// (45k) The clamped history: reprojected with the camera (bilinear, each tap checked against the
// expected distance), clamped to this frame's 3x3 mean +- k sigma, blended with 1 / length; the
// length grows to Denoise.z frames, less while the camera moves fast and where a character casts
// the shadow.
// (47r) With this frame's 3x3 statistics given (ClampedHistory computes them; the uniform-tile fast path knows them).
// (47y) Where the camera candidate is (partly) invalid: the motion candidate (kFlagMotionHistory), the one with more valid taps wins;
// still none: NoHistorySmooth (kFlagNoHistorySmooth) instead of this frame alone. Clamp and the character cap apply to either.
float ClampedHistoryWith(int2 p, float3 P, float rt, uint flags, uint anyFlags, float mean, float sigma, float n, out float historyLength)
{
	historyLength = 1.0;
	if (!(flags & kFlagHistoryValid))
		return rt;
	if (n <= 0.0)
		return rt;
	const float lo = mean - Denoise.w * sigma - 0.02, hi = mean + Denoise.w * sigma + 0.02;

#if defined(HR_ONE_RULE)
	const float4 prevClip = HR_Reproject(P, CameraDelta.xyz, PrevViewProj);
	const float expected = HR_RadialExpected(P, CameraDelta.xyz);
	const float tolerance = HR_Tolerance(expected, 0.0, kHRHistoryRadial);
#else
	const float4 prevClip = mul(PrevViewProj, float4(P + CameraDelta.xyz, 1.0));
	const float expected = length(P + CameraDelta.xyz);
	const float tolerance = expected * 0.02 + 8.0;
#endif
	float hv = 0.0, hl = 0.0, hw = 0.0;
	float2 prevPos = float2(p);
	float2 startUv = (float2(p) + 0.5) / float2(Size.xy);
#if defined(HR_ONE_RULE)
	[branch] if (HR_ClipValid(prevClip))
#else
	[branch] if (prevClip.w > 1e-4)
#endif
	{
#if defined(HR_ONE_RULE)
		const float2 prevUv = HR_ClipToUv(prevClip);
#else
		const float2 prevUv = float2(prevClip.x / prevClip.w * 0.5 + 0.5, 0.5 - prevClip.y / prevClip.w * 0.5);
#endif
		[branch] if (all(prevUv >= 0.0) && all(prevUv < 1.0))
		{
			startUv = prevUv;
			prevPos = prevUv * float2(Size.xy) - 0.5;
			hw = HistoryTaps(prevPos, expected, tolerance, hv, hl);
		}
	}
	[branch] if ((flags & kFlagMotionHistory) && hw < kMotionTryBelow)
	{
		const float2 motionUv = MotionPrevUv(p, startUv);
		[branch] if (all(motionUv >= 0.0) && all(motionUv < 1.0))
		{
			float mv, ml;
			const float2 motionPos = motionUv * float2(Size.xy) - 0.5;
			const float mw = HistoryTaps(motionPos, expected, tolerance + kMotionTolerance, mv, ml);
			if (mw > hw) {
				hv = mv;
				hl = ml;
				hw = mw;
				prevPos = motionPos;
			}
		}
	}
	if (hw < 0.05)
		return (flags & kFlagNoHistorySmooth) ? NoHistorySmooth(p, P, rt, flags, sigma) : rt;  // disoccluded: this frame alone
	hv = clamp(hv / hw, lo, hi);
	hl /= hw;
	const float motion = length(prevPos + 0.5 - (float2(p) + 0.5));
	float maxLength = lerp(Denoise.z, 3.0, saturate((motion - 1.0) / 24.0));
	if (anyFlags & kOutCharacter)
		maxLength = min(maxLength, 3.0);
	historyLength = clamp(hl + 1.0, 1.0, max(maxLength, 1.0));
	return lerp(hv, rt, 1.0 / historyLength);
}

float ClampedHistory(int2 p, float3 P, float rt, uint flags, uint anyFlags, out float historyLength)
{
	historyLength = 1.0;
	if (!(flags & kFlagHistoryValid))
		return rt;
	float mean, sigma, n;
	TemporalStats(p, flags, mean, sigma, n);
	return ClampedHistoryWith(p, P, rt, flags, anyFlags, mean, sigma, n, historyLength);
}

// (47r) "Sun: Fast Path for Uniform Tiles" (kFlagUniformTiles, Penumbra): the denoiser's tiles (DenoiseTileCS: lowest / highest traced
// visibility per 8x8 tile) of the 5x5 tiles around this group all equal and 0 or 1 (or without traced pixels): the penumbra filter left
// every traced pixel within 1 tile of this group as it was (its 3x3-tile test was flat there), so the spatial result of a traced pixel is
// its own visibility (full resolution; at half resolution the upsample keeps the raw value at radius 0) and the 3x3 statistics are
// mean = that value, sigma = 0, n >= 1. Exactly what the per-pixel path computes, without its positions and loads.
// Returns 1 + the value (1 or 2) for such a group, 0 otherwise.
Texture2D<float4> Tiles : register(t6);
groupshared uint gsTileLo, gsTileHiP1;

uint UniformTiles(int2 a_tile, uint a_gi)
{
	if (a_gi == 0u) {
		gsTileLo = asuint(2.0);
		gsTileHiP1 = 0u;
	}
	GroupMemoryBarrierWithGroupSync();
	if (a_gi < 25u) {
		const int2 maxTile = int2((Size.xy + 7u) / 8u) - 1;
		const float4 t = Tiles[clamp(a_tile + int2(int(a_gi % 5u) - 2, int(a_gi / 5u) - 2), int2(0, 0), maxTile)];
		InterlockedMin(gsTileLo, asuint(clamp(t.z, 0.0, 2.0)));
		InterlockedMax(gsTileHiP1, asuint(clamp(t.w, -1.0, 1.0) + 1.0));
	}
	GroupMemoryBarrierWithGroupSync();
	const float lo = asfloat(gsTileLo), hi = asfloat(gsTileHiP1) - 1.0;
	return (lo == hi && (lo == 0.0 || lo == 1.0)) ? 1u + uint(lo) : 0u;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const int2 p = int2(dtid.xy);
	// (47r) Before the bounds test (it has barriers); the flag is the same for the whole dispatch.
	uint uniformTiles = 0u;
	[branch] if ((asuint(Band.z) & (kFlagUniformTiles | kFlagSpatial | kFlagPenumbra | kFlagSigma)) == (kFlagUniformTiles | kFlagSpatial | kFlagPenumbra))
		uniformTiles = UniformTiles(int2(gid.xy), gi);
	if (any(dtid.xy >= Size.xy))
		return;

	float4 mask = Mask[p];
	const float engineMask = mask.x;
	const float signedDepth = DepthMask[p];
	const float depth = abs(signedDepth);
	const uint flags = asuint(Band.z);
	const uint view = Size.z;

	float4 debug = 0;
	float w = 0;
	float rt = 1;
	float sss = 1;
	float4 history4 = float4(1.0, -1.0, 0.0, 0.0);
	float historyLength = 0.0;
	float radiusShown = 0.0;
	float dist = 0.0;
	float fallenBack = 0.0;  // (U1-3)

	if (!RTIsSky(depth)) {
		const float3 P = RTPosition(p, depth);
		dist = length(P);
		const float edge = min(min(P.x - Rect.x, Rect.z - P.x), min(P.y - Rect.y, Rect.w - P.y));
		// (45k) Extra.x fades the traced result in after a loading screen (1 otherwise).
		w = saturate(edge / max(Band.x, 1.0)) * saturate(Extra.x);
		// (U1-3) The trace had no answer here and no valid neighbour on its surface filled it: the engine's own shadow mask (the answer without
		// ray tracing) and its screen-space shadow, no filter and no history; the "fallen back" plane tells Lighting. A filled pixel goes on as
		// a traced one below, but starts no history.
		const float4 naCode = Visibility[p];
		const bool naFilled = RTSunFilled(naCode, flags);
		[branch] if (w > 0.0 && RTSunFallback(naCode, flags))
		{
			fallenBack = 1.0;
			w = 0.0;
		}

		[branch] if (w > 0.0)
		{
			[branch] if (flags & kFlagSigma)
			{
				// (45l) NRD SIGMA's result (it stores the square root of the shadow).
				const float s = SigmaShadow[p];
				rt = saturate(s * s);
			}
			else
			{
				// This frame's spatial stage.
				// (47r) Uniform tiles (see UniformTiles), a traced (not skipped) pixel: its own visibility, the known statistics.
				const bool fast = uniformTiles != 0u && !(signedDepth < 0.0 && (flags & kFlagTraceSkipped));
				if (fast) {
					rt = Visibility[p].x;
				} else if (flags & kFlagSpatial) {
					if (flags & kFlagDenoiseHalf)
						rt = PenumbraUpsample(p, dist, radiusShown);
					else {
						const float2 d = Denoised[p];
						rt = d.x;
						radiusShown = d.y;
					}
				} else {
					rt = SmallFilter(p, dist, flags);
				}
				// The clamped history (Penumbra, Temporal).
				[branch] if (flags & kFlagPenumbra)
				{
					uint anyFlags = 0u;
					[unroll] for (int dy = -1; dy <= 1; ++dy)
					{
						[unroll] for (int dx = -1; dx <= 1; ++dx)
						{
							anyFlags |= VisFlags(clamp(p + int2(dx, dy), int2(0, 0), int2(Size.xy) - 1));
						}
					}
					if (fast)
						rt = ClampedHistoryWith(p, P, rt, flags, anyFlags, float(uniformTiles - 1u), 0.0, 1.0, historyLength);
					else
						rt = ClampedHistory(p, P, rt, flags, anyFlags, historyLength);
					history4 = naFilled ? float4(1.0, -1.0, 0.0, 0.0) : float4(rt, dist, historyLength, 0.0);  // (U1-3) a filled pixel: no history
				}
			}

			if (signedDepth < 0.0 && (flags & kFlagTraceSkipped))
				rt = 0.0;  // the engine's mask is 0 here: min() keeps it, the debug views show the shadow
			mask.x = lerp(engineMask, min(engineMask, rt), w);
			if (flags & kFlagCombineSSS) {
				sss = ScreenSpaceShadows[p];
				const float m = mask.x;
				const float ratio = m > (1.0 / 255.0) ? saturate(min(m, sss) / m) : 1.0;
				ScreenSpaceShadows[p] = lerp(sss, ratio, w);
			}
		}
	}

	OutMask[p] = mask;
	SunFallbackOut[p] = float4(fallenBack, engineMask, rt, w);  // (U1-3); (contract S3)
	if (flags & kFlagPenumbra)
		History4Out[p] = history4;
	if (flags & kFlagDebug) {
		if (view == kViewShadowSource) {
			if (w <= 0.0)
				debug = engineMask < 0.5 ? float4(0.15, 0.35, 1.0, 0.55) : float4(0.5, 0.5, 0.5, 0.2);  // outside: cascades / terrain
			else if (rt < 0.5)
				debug = float4(1.0, 0.1, 0.05, 0.6);  // ray-traced shadow
			else if (engineMask < 0.5)
				debug = float4(0.15, 0.35, 1.0, 0.6);  // shadow map: casters the ray tracer does not see
			else
				debug = float4(0.1, 1.0, 0.2, 0.15);  // lit
			if (w > 0.0 && w < 1.0)
				debug = lerp(float4(1.0, 0.85, 0.0, 0.5), debug, w);  // hand-off band
		} else if (view == kViewDisagreement) {
			if (w > 0.0) {
				const bool rtShadow = rt < 0.5, smShadow = engineMask < 0.5;
				if (rtShadow && !smShadow)
					debug = float4(1.0, 0.1, 0.05, 0.65);  // only RT says shadow
				else if (!rtShadow && smShadow)
					debug = float4(0.15, 0.35, 1.0, 0.65);  // only the shadow map says shadow
				else if (rtShadow)
					debug = float4(0.1, 0.1, 0.1, 0.3);  // both shadow
			}
		} else if (view == kViewCoverage) {
			// (45e) Primary-ray test (TraceShadowsCS): green = the visible surface is in the ray-traced
			// scene, magenta = it is not, orange = the scene has a surface in FRONT of the visible one
			// (geometry in the wrong place, or something the game hides).
			// (45h) cyan = an alpha-tested surface traced with its cut-out (0.8, Alpha-tested casters).
			// (45i) purple = a ray-traced character surface (0.65, Characters).
			if (w > 0.0) {
				const float c = Visibility[p].y;
				debug = c > 0.9 ? float4(0.1, 1.0, 0.2, 0.45) :
				        (c > 0.7 ? float4(0.0, 0.85, 1.0, 0.5) :
				        (c > 0.6 ? float4(0.55, 0.35, 1.0, 0.6) : (c > 0.375 ? float4(1.0, 0.55, 0.0, 0.6) : float4(1.0, 0.1, 1.0, 0.45))));
			}
		} else if (view == kViewHitDepth) {
			// (45e) Ray-traced first hit minus the game's depth along the view ray: white = match,
			// red = the ray tracer's surface is in front (full red at 256 units), blue = behind,
			// black = nothing within reach.
			if (w > 0.0) {
				const float2 vis = Visibility[p].yz;
				if (vis.x <= 0.0)
					debug = float4(0.0, 0.0, 0.0, 0.7);
				else {
					const float d = (vis.y - 0.5) * 2.0;  // -1 .. 1 = -256 .. 256 units, > 0 in front
					debug = d >= 0.0 ? float4(1.0, 1.0 - d, 1.0 - d, 0.7) : float4(1.0 + d, 1.0 + d, 1.0, 0.7);
				}
			}
		} else if (view == kViewRaw) {
			if (w > 0.0)
				debug = float4(Visibility[p].xxx, 1.0);
		} else if (view == kViewPenumbra) {
			// (45k) Penumbra filter radius: none (clear), small = blue, up to the maximum = red.
			if (w > 0.0 && (flags & kFlagSpatial)) {
				const float r = radiusShown / max(Denoise.y, 1.0);
				if (r > 0.0)
					debug = float4(saturate(r * 2.0), saturate(1.0 - abs(r - 0.5) * 2.0), saturate(1.0 - r * 2.0), 0.6);
			}
		} else if (view == kViewHistory) {
			// (45k) History length: red = this frame only (new / disoccluded), green = full history.
			if (w > 0.0 && (flags & kFlagPenumbra)) {
				const float h = saturate((historyLength - 1.0) / max(Denoise.z - 1.0, 1.0));
				debug = float4(1.0 - h, h, 0.1, 0.55);
			}
		} else if (view == kViewAdaptive) {
			// (45k) Magenta = adaptive extra rays traced here.
			if (w > 0.0 && (VisFlags(p) & kOutExtraRays))
				debug = float4(1.0, 0.1, 1.0, 0.6);
		} else if (view == kViewRtSurface) {
			// (45k) Screen Space Shadows mask: yellow = a ray-traced caster (its contact shadow is limited).
			if (VisFlags(p) & kOutRtSurface)
				debug = float4(1.0, 0.9, 0.1, 0.5);
		} else if (view == kViewDistance) {
			// (45l) Quality by distance: green = full quality, towards red = fewer extra rays and a smaller
			// filter (fall-off), blue = pixels filled from their neighbours this frame (checkerboard / half).
			if (w > 0.0) {
				const float fall = Falloff.y > Falloff.x ? saturate((dist - Falloff.x) / (Falloff.y - Falloff.x)) : 0.0;
				debug = (VisFlags(p) & kOutFilled) ? float4(0.15, 0.35, 1.0, 0.55) : float4(fall, 1.0 - fall, 0.1, 0.4);
			}
		} else if (view == kViewCharRays) {
			// (45l) Cyan = the character ray ran here (the sun ray passes a character's bounds), purple = it was blocked by one.
			if (w > 0.0) {
				const uint vf = VisFlags(p);
				if (vf & kOutCharacter)
					debug = float4(0.6, 0.2, 1.0, 0.6);
				else if (vf & kOutCharRay)
					debug = float4(0.0, 0.85, 1.0, 0.4);
			}
		}
		DebugColor[p] = debug;
	}
}
