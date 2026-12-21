// (50n) Ray-traced point-light shadows: the denoiser of the remainder ray ("Remainder Ray (Ratio Estimator)", Point Light Shadows page).
//
// TracePointLightsCS (kFlagRemainder) traces, per pixel, one ray to ONE light j of the remainder group R (the lights that light the pixel
// but hold none of its slots), picked with p_j = C_j / sum_R C, and writes V_j (0 / 1) to PLRem.x (PLRem.y = 1: R was not empty). E[V_j] is
// the shadow ratio of R's summed light, sum_R C_i V_i / sum_R C_i (Heitz, Hill & McGuire, "Combining Analytic Direct Illumination and
// Stochastic Shadows", I3D 2018): this pass denoises that ratio as ONE channel per pixel. Its history is keyed on the pixel only (never on
// which light was sampled, never on the slots), so it does not restart when the pixel's top K change; the samples' light just changes.
//
// The Penumbra v2 machinery, for one channel:
//   pass 1 (this file without REM_TEMPORAL): the camera reprojection with the history distance gate (PointDenoiseV2CS: |history distance -
//     expected| <= 2 % + 8 units on each bilinear tap, at least half of the footprint passing = the same surface), its history length n0 (the
//     failing share counting as length 0, PointDenoiseV2CS F2); youth y = 1 - n0 / 8; a plane-weighted Vogel disc of radius lerp(kOldRadius,
//     kYoungRadius, y) (never wider than the physical penumbra of the 3 x 3's blocked samples: 2 E q / (1 - q), E = Light Size), rotated per
//     pixel and frame, the 3 x 3 always: the spatial mean m of this frame's samples (only pixels with a sample, only taps on this pixel's
//     tangent plane: PointDenoiseV2CS's plane gate). Scratch (RGBA8): x m, y 1 = a sample here, z the reprojected history, w its length
//     (0 = none, else (n0 + 1) / 16);
//   pass 2 (REM_TEMPORAL): PointDenoiseV2StabCS's temporal step (50i "History Clamp From Filtered Neighbourhood", NRD
//     SIGMA_TemporalStabilization): the history clamped to the 5 x 5 moments of the filtered m, antilag on the history length, this frame
//     weighs at least kMinWeight; n = min(n + 1, 15). Its band is narrower (kTSSigmaScale) and nothing of the clamped part is re-admitted.
//   Both passes average only pixels of the same remainder group (PLRem.z: a hash of the pixel's traced set; the ratio jumps where it changes).
// Output (RGBA8; Lighting t44, RTPointShadows::Get; next frame's history): x the remainder visibility; y byte = 16 x (a remainder sample here)
// + the history length (0 .. 15) -- Lighting uses x where y >= 16 / 255, else it keeps the old path; z / w the pixel's distance from the camera
// (16 bits, log-encoded: EncodeDist), the history's same-surface test (the slot denoiser's distance is written only where a slot was traced).
// Flags (RemParams.y): kRemHistory = last frame's output is bound (t2); kRemOff = Point Light Shadows > Denoiser Off: the 3 x 3 only, no
// history; kRemRaw = DLSS RR route: this frame's sample as it is (Ray Reconstruction cleans it).
// (53ak) REM_LDS = Penumbra v2: Shared-Memory Remainder (under the Fast Path): pass 2 reads its 5 x 5 from the group's 12 x 12 neighbourhood in
// shared memory (as PointDenoiseV2StabCS PL_LDS; filled only on frames with a history): the same result, about -0.07 ms at 1080p with a
// remainder sample on every pixel. (A shared-memory pass 1 was measured: no gain, left out.) Without it: the 53ah shader exactly.

#include "RayTracing/Common.hlsli"
#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"
#endif
#if defined(RT_NEW_PATH)  // (A2) the new-path twin (RayTracing GetShader: launch-latched with Visibility Rules New)
#	include "Common/SurfaceNormal.hlsli"
#endif
#include "RayTracing/PointNoAnswer.hlsli"  // (U1-3)
cbuffer PointRemainderCB : register(b1)
{
	float4 RemParams;  // x emitter radius (Light Size, units), y flags (asuint), z unused, w frame (asuint)
};

static const uint kRemHistory = 1u;
static const uint kRemOff = 2u;
static const uint kRemRaw = 4u;
// (R6 fix 54m) New Rules: Light Selection: Stable Shared Estimate: PLRem.z holds the pixel's group weight sum g (TracePointLightsCS
// kFamStableShared: (log2 g + kRemWeightLog2Bias) / kRemWeightLog2Range) instead of the group hash. Heitz, Hill & McGuire (I3D 2018) denoise the
// shadowed estimate (g V: one sample of the CDF pick is an unbiased estimate of sum g V) and the unshadowed sum (g, exact) with the SAME filter
// and take the ratio: the taps weigh g_q / g_p, and no tap is cut off for another group composition (the hash split left a pixel with few or no
// same-group taps while the camera moves: the 1-sample noise went straight into the history). The temporal clamp takes NRD SIGMA's band
// (SIGMA_TS_SIGMA_SCALE 3) instead of 1.5: with the wider spatial support the means it is built from are steady enough.
static const uint kRemStable = 8u;
// (U1-3) DepthMask's two low bits are this frame's marks (RayTracing::ActorMarks): the no-answer donor search's same-surface test reads them.
// A pixel WITHOUT AN ANSWER (PointNoAnswer.hlsli PLRemNoAnswer: no sample, PLRem.z 1) takes, in pass 1, the raw sample of the nearest
// same-surface pixel with a sample (PLNaDonor kPLNaRemainder) as its own -- in its own computation only: neighbours read Raw, where it has
// no sample -- and reads no history; pass 2 writes it without history (the far distance bytes: next frame's distance gate fails) and keeps it
// out of its neighbours' moments. No donor: no sample (the lamps' own shadows).
static const uint kRemNaIdentity = 16u;
static const float kRemWeightLog2Bias = 24.0;   // RayLibFamilies.hlsli
static const float kRemWeightLog2Range = 48.0;  // RayLibFamilies.hlsli
static const float kRemStableSigmaScale = 3.0;  // NRD SIGMA_TS_SIGMA_SCALE
static const float kRemStableMaxRatio = 64.0;   // a tap's g_q / g_p is held to [1/64, 64] (8-bit log weights; one bright tap cannot take the disc)
/// The tap weight of the S / U filter: g_q / g_p from the two encoded weights (1 without kRemStable).
float RemWeightRatio(uint a_flags, float a_zq, float a_zp)
{
	return (a_flags & kRemStable) ? clamp(exp2((a_zq - a_zp) * kRemWeightLog2Range), 1.0 / kRemStableMaxRatio, kRemStableMaxRatio) : 1.0;
}
/// Whether a tap may join (the same group hash; with kRemStable every tap: the weights carry the composition).
bool RemSameGroup(uint a_flags, float a_zq, uint a_group)
{
	return (a_flags & kRemStable) || uint(a_zq * 255.0 + 0.5) == a_group;
}

static const float kLenMax = 15.0;       // PointDenoiseV2CS
static const float kYouthFrames = 8.0;   // PointDenoiseV2CS
static const float kMinWeight = 0.1;     // PointDenoiseV2CS / PointDenoiseV2StabCS
// The clamp band: 1.5 sigma for an old history (NRD SIGMA_TS_SIGMA_SCALE is 3, with "street magic" re-admitting 60 % of the clamped part:
// PointDenoiseV2StabCS). A slot's visibility changes only with the geometry; the remainder ratio also changes when the group's composition or
// its lights' brightness changes (another light enters / leaves the top K, a light flares): the synthetic test (plremsynth: a candle flaring
// x 6) showed NRD's band lagging ~10 frames (MAE 0.056 after the flare); 1.5 sigma without re-admission (Karis 2014: a plain neighbourhood
// clamp) halves it (0.029) for +0.001 still-frame error.
static const float kTSSigmaScale = 1.5;
static const int kBorder = 2;            // 5 x 5 (PointDenoiseV2StabCS)
static const float kOldRadius = 4.0;     // px: a converged pixel (the group's samples change light per frame; with the tighter clamp: plremsynth)
static const float kYoungRadius = 16.0;  // px: no history (PointDenoiseV2CS kYoungMaxRadius is 32 for one light; R is a mix of weaker lights)
static const float kMinRadius = 1.5;     // px: the 3 x 3 always
static const float kMinCoverage = 0.5;   // the share of the bilinear history footprint that must pass the distance gate
static const float2 kGoldenTurn = float2(-0.7373688, 0.6754903);  // cos / sin of the golden angle

Texture2D<float> DepthMask : register(t1);  // both passes

float3 DepthNormal(int2 p, float depth, float3 P, float dist, int2 maxP, out float o_footprint)
{
	// PointDenoiseV2CS's depth normal (per axis the neighbour with the smaller depth step).
	const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
	const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
	const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
#if defined(RT_NEW_PATH)
	float3 N = RtDepthNormal(P, depth, dl, dr, du, dd, RTPosition(pl, dl), RTPosition(pr, dr), RTPosition(pu, du), RTPosition(pd, dd), (dist > 0.0 ? -P / dist : float3(0, 0, 1)), kRtNormalUnit);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule variant: the former lines (spec-r1-r2 A13), deleted with the old arm
	const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - RTPosition(pl, dl) : RTPosition(pr, dr) - P;
	const float3 dy = abs(du - depth) < abs(dd - depth) ? P - RTPosition(pu, du) : RTPosition(pd, dd) - P;
	float3 N = cross(dy, dx);
	const float nl = length(N);
	N = nl > 1e-12 ? N / nl : (dist > 0.0 ? -P / dist : float3(0, 0, 1));
#endif
	o_footprint = max(length(RTPosition(pr, depth) - P), 1e-3);
	return N;
}

// The distance from the camera in two UNORM bytes: log2(1 + d / 4) / 16 in 16 bits (up to ~262000 units; 1.7e-4 relative steps, 0.5 units at
// 3000), far finer than the history gate (2 % + 8 units).
float2 EncodeDist(float a_dist)
{
	const uint d16 = uint(round(saturate(log2(1.0 + max(a_dist, 0.0) * 0.25) / 16.0) * 65535.0));
	return float2(d16 >> 8u, d16 & 255u) / 255.0;
}
float DecodeDist(float2 a_bytes)
{
	const uint2 b = uint2(a_bytes * 255.0 + 0.5);
	return (exp2(float((b.x << 8u) | b.y) / 65535.0 * 16.0) - 1.0) * 4.0;
}

#if !defined(REM_TEMPORAL)

Texture2D<unorm float4> Raw : register(t0);           // TracePointLightsCS PLRem
Texture2D<unorm float4> HistRem : register(t2);       // last frame's output
RWTexture2D<unorm float4> Scratch : register(u0);
RWByteAddressBuffer NaCounter : register(u1);  // (U1-3) RayTracing::NaCounterUAV: kNaWordRemFilled / kNaWordRemFallback

uint Pcg(uint a_v)
{
	const uint state = a_v * 747796405u + 2891336453u;
	const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int2 p = int2(dtid.xy);
	if (any(dtid.xy >= Size.xy))
		return;
	const uint flags = asuint(RemParams.y);
	float4 raw = Raw[p];
	bool naFilled = false;  // (U1-3)
	[branch] if (PLRemNoAnswer(raw))
	{
		const int2 donor = PLNaDonor(kPLNaRemainder, Raw, Raw, DepthMask, p, (flags & kRemNaIdentity) != 0u);
		naFilled = all(donor >= 0);
		if (naFilled)
			raw = Raw[donor];
		uint previousNa;
		NaCounter.InterlockedAdd((naFilled ? kNaWordRemFilled : kNaWordRemFallback) * 4u, 1u, previousNa);
	}
	// The remainder group's composition (TracePointLightsCS: a hash of the pixel's traced set): the ratio jumps where it changes, so only taps
	// of the same group are averaged (as the slot denoiser averages only taps of the same source).
	const uint group = uint(raw.z * 255.0 + 0.5);
	const float depth = abs(DepthMask[p]);
	float4 outScratch = float4(1.0, 0.0, 1.0, 0.0);
	[branch] if (raw.y > 0.5 && !RTIsSky(depth))
	{
		const int2 maxP = int2(Size.xy) - 1;
		const float3 P = RTPosition(p, depth);
		const float dist = length(P);
		float footprint;
		const float3 N = DepthNormal(p, depth, P, dist, maxP, footprint);
#if defined(HR_ONE_RULE)
		const float planeTolerance = HR_Tolerance(dist, 0.0, kHRPlane);  // PointDenoiseV2CS
#else
		const float planeTolerance = dist * 0.01 + 2.0;  // PointDenoiseV2CS
#endif

		// History: the camera reprojection, each bilinear tap gated by its distance (the same surface) and having had a sample itself.
		float h = 1.0, n0 = -1.0;
		[branch] if ((flags & kRemHistory) && !(flags & (kRemOff | kRemRaw)) && !naFilled)  // (U1-3) a filled pixel reads no history
		{
#if defined(HR_ONE_RULE)
			const float4 prevClip = HR_Reproject(P, CameraDelta.xyz, PrevViewProj);
			[branch] if (HR_ClipValid(prevClip))
#else
			const float4 prevClip = mul(PrevViewProj, float4(P + CameraDelta.xyz, 1.0));
			[branch] if (prevClip.w > 1e-4)
#endif
			{
#if defined(HR_ONE_RULE)
				const float2 prevUv = HR_ClipToUv(prevClip);
				const float expected = HR_RadialExpected(P, CameraDelta.xyz);
				const float tolerance = HR_Tolerance(expected, 0.0, kHRHistoryRadial);
#else
				const float2 prevUv = float2(prevClip.x / prevClip.w * 0.5 + 0.5, 0.5 - prevClip.y / prevClip.w * 0.5);
				const float expected = length(P + CameraDelta.xyz);
				const float tolerance = expected * 0.02 + 8.0;
#endif
				const float2 prevPos = prevUv * float2(Size.xy) - 0.5;
				const int2 base = int2(floor(prevPos));
				const float2 f = prevPos - float2(base);
				float hv = 0.0, hn = 0.0, hw = 0.0;
				[unroll] for (int t = 0; t < 4; ++t)
				{
					const int2 o = int2(t & 1, t >> 1);
					const int2 q = base + o;
					const float bw = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
					[branch] if (all(q >= 0) && all(q <= maxP) && bw > 0.0)
					{
						const float4 hr = HistRem[q];
						const uint code = uint(hr.y * 255.0 + 0.5);
#if defined(HR_ONE_RULE)
						if (HR_Accept(code >= 16u, DecodeDist(hr.zw) - expected, tolerance, kHRHistoryRadial)) {
#else
						if (code >= 16u && abs(DecodeDist(hr.zw) - expected) <= tolerance) {
#endif
							hv += hr.x * bw;
							hn += float(code & 15u) * bw;
							hw += bw;
						}
					}
				}
				if (all(prevUv >= 0.0) && all(prevUv < 1.0) && hw >= kMinCoverage) {
					h = hv / hw;
					n0 = hn;  // the mean length x the passing share: the failing taps count as length 0 (PointDenoiseV2CS F2)
				}
			}
		}
		const float youth = n0 < 0.0 ? 1.0 : saturate(1.0 - n0 / kYouthFrames);

		// The 3 x 3 (always): the samples on this pixel's plane, and the smallest blocker distance ratio of their blocked rays.
		float sum = raw.x, wsum = 1.0;
		float qMin = 2.0;
		if (raw.x < 0.5)
			qMin = raw.w * raw.w;
		[unroll] for (int k = 0; k < 9; ++k)
		{
			const int2 q = clamp(p + int2(k % 3 - 1, k / 3 - 1), int2(0, 0), maxP);
			[branch] if (k != 4)
			{
				const float4 rq = Raw[q];
				const float dq = abs(DepthMask[q]);
				[branch] if (rq.y > 0.5 && RemSameGroup(flags, rq.z, group) && !RTIsSky(dq))
				{
#if defined(HR_ONE_RULE)
					const float wp = HR_EdgeWeight(dot(N, RTPosition(q, dq) - P), planeTolerance);
#else
					const float wp = exp(-abs(dot(N, RTPosition(q, dq) - P)) / planeTolerance);
#endif
					const float w = wp * RemWeightRatio(flags, rq.z, raw.z);
					if (wp >= 0.05) {
						sum += rq.x * w;
						wsum += w;
						if (rq.x < 0.5)
							qMin = min(qMin, rq.w * rq.w);
					}
				}
			}
		}
		// The disc: radius by youth, never wider than the physical penumbra of the blocked samples around (PointDenoiseV2CS).
		float radius = (flags & kRemOff) ? 0.0 : lerp(kOldRadius, kYoungRadius, youth);
		[branch] if (qMin < 1.5)
		{
			const float qc = clamp(qMin, 0.0, 0.95);
			const float physical = clamp(0.5 * (2.0 * max(RemParams.x, 0.5) * qc / (1.0 - qc)) / footprint, kMinRadius, kYoungRadius);
			radius = min(radius, physical);
		}
		[branch] if (radius > kMinRadius)
		{
			const uint taps = youth >= 0.5 ? 24u : 12u;
			const float rotation = 6.2831853 * float(Pcg(uint(p.x) + Pcg(uint(p.y) + Pcg(asuint(RemParams.w) ^ 0x51ED270Bu))) >> 8) * (1.0 / 16777216.0);
			float2 dir;
			sincos(rotation, dir.y, dir.x);
			[loop] for (uint i = 0u; i < taps; ++i)
			{
				const float r = radius * sqrt((float(i) + 0.5) / float(taps));
				const int2 q = clamp(p + int2(round(dir * r)), int2(0, 0), maxP);
				dir = float2(dir.x * kGoldenTurn.x - dir.y * kGoldenTurn.y, dir.x * kGoldenTurn.y + dir.y * kGoldenTurn.x);
				const float4 rq = Raw[q];
				const float dq = abs(DepthMask[q]);
				[branch] if (rq.y > 0.5 && RemSameGroup(flags, rq.z, group) && !RTIsSky(dq))
				{
#if defined(HR_ONE_RULE)
					const float wp = HR_EdgeWeight(dot(N, RTPosition(q, dq) - P), planeTolerance);
#else
					const float wp = exp(-abs(dot(N, RTPosition(q, dq) - P)) / planeTolerance);
#endif
					const float w = wp * RemWeightRatio(flags, rq.z, raw.z);
					if (wp >= 0.05) {
						sum += rq.x * w;
						wsum += w;
					}
				}
			}
		}
		// (U1-3) A filled pixel: z its donor's raw sample (the DLSS RR route's "sample as it is"), w 0 (no history).
		outScratch = naFilled ? float4(sum / wsum, 1.0, raw.x, 0.0) : float4(sum / wsum, 1.0, h, n0 < 0.0 ? 0.0 : (min(n0, kLenMax) + 1.0) / 16.0);
	}
	Scratch[p] = outScratch;
}

#else  // REM_TEMPORAL

Texture2D<unorm float4> Scratch : register(t0);  // pass 1
Texture2D<unorm float4> Raw : register(t2);      // TracePointLightsCS PLRem (the DLSS RR route reads it as it is)
RWTexture2D<unorm float4> Output : register(u0);

#if defined(REM_LDS)
// (53ak) Penumbra v2: Shared-Memory Remainder (with the Fast Path): the group's 12 x 12 neighbourhood (8 x 8 + kBorder 2, clamped at the
// screen edge as before) read once into shared memory, as PointDenoiseV2StabCS PL_LDS does: per texel the filtered mean, its position
// and a key = the remainder group where it holds a sample and is not sky (else none). The 5 x 5 sweep reads it from there: the same values,
// the same tests, the same order (bit for bit the pass without it).
static const int kRemTile = 8 + 2 * kBorder;
static const uint kRemNoKey = 0xFFFFFFFFu;
groupshared float3 gsRemPos[kRemTile * kRemTile];
groupshared float gsRemMean[kRemTile * kRemTile];
groupshared uint gsRemKey[kRemTile * kRemTile];
groupshared float gsRemZ[kRemTile * kRemTile];  // (54m) PLRem.z (the weight under kRemStable)

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const int2 p = int2(dtid.xy);
	// Only frames with a history sweep the 5 x 5 (uniform: the flags of the dispatch); the others skip the fill.
	[branch] if ((asuint(RemParams.y) & (kRemHistory | kRemOff | kRemRaw)) == kRemHistory)
	{
		const int2 maxT = int2(Size.xy) - 1;
		const int2 origin = int2(gid.xy) * 8 - kBorder;
		for (uint t = gi; t < uint(kRemTile * kRemTile); t += 64u) {
			const int2 q = clamp(origin + int2(t % uint(kRemTile), t / uint(kRemTile)), int2(0, 0), maxT);
			const float4 sq = Scratch[q];
			const float dq = abs(DepthMask[q]);
			uint key = kRemNoKey;
			float3 pos = 0.0;
			const float4 rawQ = Raw[q];
			[branch] if (sq.y > 0.5 && !RTIsSky(dq) && !PLRemNoAnswer(rawQ))  // (U1-3) a filled pixel is no neighbour's sample
			{
				key = uint(rawQ.z * 255.0 + 0.5);
				pos = RTPosition(q, dq);
			}
			gsRemZ[t] = key == kRemNoKey ? 0.0 : float(key) * (1.0 / 255.0);
			gsRemPos[t] = pos;
			gsRemMean[t] = sq.x;
			gsRemKey[t] = key;
		}
		GroupMemoryBarrierWithGroupSync();
	}
	if (any(dtid.xy >= Size.xy))
		return;
#else
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int2 p = int2(dtid.xy);
	if (any(dtid.xy >= Size.xy))
		return;
#endif
	const uint flags = asuint(RemParams.y);
	const float4 s = Scratch[p];
	float4 result = float4(1.0, 0.0, 0.0, 0.0);
	[branch] if (s.y > 0.5)
	{
		const int2 maxP = int2(Size.xy) - 1;
		const float depth = abs(DepthMask[p]);
		const float3 P = RTPosition(p, depth);
		const float dist = length(P);
		const float2 distBytes = EncodeDist(dist);
		const float n0 = s.w > 0.0 ? s.w * 16.0 - 1.0 : -1.0;
		if (PLRemNoAnswer(Raw[p])) {
			// (U1-3) Filled in pass 1 (a sample here, its donor's): this frame alone (the RR route: the donor's raw sample), and no history -- the far
			// distance bytes (EncodeDist's maximum, ~262000 units) fail next frame's distance gate.
			result = (flags & kRemRaw) ? float4(s.z, 16.0 / 255.0, 1.0, 1.0) : float4(s.x, 17.0 / 255.0, 1.0, 1.0);
		} else if (flags & kRemRaw) {
			result = float4(Raw[p].x, 16.0 / 255.0, distBytes);
		} else if ((flags & kRemOff) || n0 < 0.0) {
			result = float4(s.x, 17.0 / 255.0, distBytes);  // no history: this frame's filtered mean, length 1
		} else {
			// PointDenoiseV2StabCS: the 5 x 5 moments of the filtered means on this pixel's plane (Gaussian weights, the centre 1).
			float footprint;
			const float3 N = DepthNormal(p, depth, P, dist, maxP, footprint);
#if defined(HR_ONE_RULE)
			const float planeGate = HR_Tolerance(dist, 0.0, kHRPlane) * kHREdgeGate;  // PointDenoiseV2StabCS
#else
			const float planeGate = (dist * 0.01 + 2.0) * 2.9957323;  // PointDenoiseV2StabCS
#endif
			const float zp = Raw[p].z;
			const uint group = uint(zp * 255.0 + 0.5);  // the same remainder group only (pass 1); (54m) kRemStable: every tap, weighed g_q / g_p
			float m1 = s.x, m2 = s.x * s.x, wsum = 1.0;
			[loop] for (int j = -kBorder; j <= kBorder; ++j)
			{
				[loop] for (int i = -kBorder; i <= kBorder; ++i)
				{
					if (i == 0 && j == 0)
						continue;
#if defined(REM_LDS)
					const uint tq = uint((int(gtid.y) + kBorder + j) * kRemTile + int(gtid.x) + kBorder + i);
					const float4 sq = float4(gsRemMean[tq], 0.0, 0.0, 0.0);
					const float zq = gsRemZ[tq];
#if defined(HR_ONE_RULE)
					[branch] if (gsRemKey[tq] != kRemNoKey && RemSameGroup(flags, zq, group) && HR_Accept(dot(N, gsRemPos[tq] - P), planeGate, kHRPlane))
#else
					[branch] if (gsRemKey[tq] != kRemNoKey && RemSameGroup(flags, zq, group) && abs(dot(N, gsRemPos[tq] - P)) <= planeGate)
#endif
					{
#else
					const int2 q = clamp(p + int2(i, j), int2(0, 0), maxP);
					const float4 sq = Scratch[q];
					const float dq = abs(DepthMask[q]);
					const float4 rawQ = Raw[q];
					const float zq = rawQ.z;
#if defined(HR_ONE_RULE)
					[branch] if (sq.y > 0.5 && RemSameGroup(flags, zq, group) && !RTIsSky(dq) && HR_Accept(dot(N, RTPosition(q, dq) - P), planeGate, kHRPlane) && !PLRemNoAnswer(rawQ))  // (U1-3)
#else
					[branch] if (sq.y > 0.5 && RemSameGroup(flags, zq, group) && !RTIsSky(dq) && abs(dot(N, RTPosition(q, dq) - P)) <= planeGate && !PLRemNoAnswer(rawQ))  // (U1-3)
#endif
					{
#endif
						const float w = exp(-0.66 * dot(float2(i, j), float2(i, j)) / float(kBorder * kBorder)) * RemWeightRatio(flags, zq, zp);
						m1 += sq.x * w;
						m2 += sq.x * sq.x * w;
						wsum += w;
					}
				}
			}
			const float mean = m1 / wsum;
			const float sigma = sqrt(abs(m2 / wsum - mean * mean)) * lerp((flags & kRemStable) ? kRemStableSigmaScale : kTSSigmaScale, 1.0, 1.0 / (1.0 + n0));
			const float h = s.z;
			float clamped = clamp(h, mean - sigma, mean + sigma);
			const float antilag = saturate(1.0 - sqrt(saturate(abs(clamped - h))));
			const float n = n0 * antilag;
			const float historyWeight = min(n / (1.0 + n), 1.0 - kMinWeight);
			const uint len = uint(round(min(n + 1.0, kLenMax)));
			result = float4(saturate(lerp(s.x, clamped, historyWeight)), float(16u + len) / 255.0, distBytes);
		}
	}
	Output[p] = result;
}

#endif
