// (50m) "Broad Term: Temporal Checkerboard Reconstruction" (RT Ambient Occlusion > Advanced; RayTracing::Settings::AOCheckerboardResolve).
//
// With a partial broad ray rate (TraceAOCS kFlagHalfFar: a checkerboard swapped every frame; kFlagQuarterFar: one pixel of each 2x2,
// rotating over 4 frames) the trace writes a far sample only on this frame's lattice; 50l's filters (RTAOFilterCS) then fill the other
// pixels from this frame's neighbours. The filtered result is a mean over one lattice in one frame and over the other lattice in the
// next, so wherever the two lattices see a different share of the occluder (a chair leg, a wall corner, a 2x2 block on an edge) the
// broad AO alternates with a 2- (or 4-) frame period, and Temporal v2's clamp to this frame's filtered neighbourhood follows it.
//
// This pass runs before the filters and gives them a full-resolution far input every frame (as checkerboard rendering resolves before
// any post-processing reads the image): RTAOFilterCS (down / up / full horizontal) reads this pass's output as its t0 instead of the
// raw trace; nothing else changes (the detail filter, the temporal pass and the composite still read the raw trace).
//
// Per pixel, precedents:
//   - Traced this frame (the same lattice test as TraceAOCS, from the trace's own frame value): its own fresh sample, unchanged
//     ("cells with VALID data", NRD CheckerboardMode; NRD REBLUR / RELAX TemporalAccumulation: `diffHasData` pixels take the input).
//     Likewise where the trace did not run (RT weight 0: its default far sample is on every pixel).
//   - Not traced: its own sample from the frame(s) it was last traced, reprojected with the game's motion vectors (El Mansouri,
//     "Rendering Rainbow Six Siege", GDC 2016, "Filling in the blanks": the unknown pixel samples the history colour and Z through the
//     motion vector; Wihlidal, "4K Checkerboard in Battlefield 1 and Mass Effect Andromeda", GDC 2017: a spatial + temporal resolve over
//     frames N and N+1; NRD REBLUR / RELAX TemporalAccumulation: a `!hasData` pixel keeps its reprojected history).
//     . Validated by the same test Temporal v2 uses (RTAOTemporalCS RTAO_TEMPORAL_V2, 47l): last frame's linear depth and world normal
//       (Temporal v2's geometry texture, or this pass's own when Temporal v2 is off) at the 2x2 bilinear taps against the depth this
//       point must have had in last frame's camera and this frame's normal; a tap of another surface counts 0, the taps' weights are
//       renormalised (NRD: Filtering::GetBilinearCustomWeights with the occlusion weights), confidence = smoothstep(0.02, 0.6, sum) as
//       Temporal v2's.
//     . A held sample is used only within one trace period of its ray (half: the previous frame; one in four: up to 3 frames): checkerboard
//       resolves fill a cell from the frame that rendered it (El Mansouri: the previous frame's samples, even / odd frames; NRD:
//       "Even frame (0) / Odd frame (1)" cells); a one-in-four pixel is retraced every 4 frames (as Horizon Zero Dawn's clouds render one
//       pixel of each 4x4 per frame and reproject the rest: Schneider, "The Real-time Volumetric Cloudscapes of Horizon Zero Dawn",
//       SIGGRAPH 2015). Older (a reprojection that never met a traced pixel) = no history.
//     . A moving occluder (TraceAOCS .b flag: a character or a moving scene instance) in this frame's 3x3, or flagged on the held
//       sample's pixel since it was traced: at most 1 frame of history (47n "Tight History Near Moving Things":
//       n <= 1; in the role of El Mansouri's "motion coherency test"). (Forcing the clamp there as well was tried offline: on 1-sample
//       binary far values it lightened the still surroundings of a flagged object, +0.005 mean, and did not reduce the moving case's error.)
//     . Clamped into the min / max of this frame's traced far samples around it on the same surface (half: its 3x3 = the four direct
//       neighbours, El Mansouri's "We clamp the re-projected color with ABEF"; one in four: its 5x5), then blended back toward the
//       unclamped value by the depth confidence (El Mansouri: "a confidence value ... used to blend back toward the unclamped value";
//       his flow: clamping = ghosting-- flickering++, un-clamping = flickering-- ghosting++). The same-surface gate is the detail
//       filter's (RTAO_DETAIL: 1/z on the centre's plane, the normal weight).
//     . Its weight = the held sample's far weight x the confidence (El Mansouri's "final blending" of the history with the colour
//       interpolated from the direct neighbours: here the filters' weighted mean supplies the interpolated part, exactly 50l's fill,
//       for the share the confidence does not give the held sample). Carried on in the stored weight, so a sample reprojected again
//       (one in four) keeps the product of its confidences (NRD: the accumulated speed is multiplied by the footprint quality every
//       frame, `diffAccumSpeed *= lerp( diffHistoryConfidence, 1.0, ... )`).
//   - No usable history (disocclusion, off screen, first frame, camera cut, a sample too old): far weight 0 = 50l's neighbour fill.
// Hard constraint #3 (RTAO exception): the held samples are rays of the last 1 (one in four: up to 3) frames, not this frame's -- the
// user's decision of 2026-11-23 for this switch (off = this frame's rays only, 50l). Nothing is averaged per pixel here; every value
// still goes through the spatial filters and then Temporal v2's clamp to this frame's filtered neighbourhood, as in 50l.
//
// Output (R8G8B8A8_UNORM, also next frame's history): r the far sample, g the sample's age in frames (/ 255; 0 = traced this frame,
// 255 = none), b the far weight x 0.4 + 0.6 for this frame's moving-occluder flag (TraceAOCS' encoding: RTAOCommon.hlsli RawFarWeight /
// RawDynamic), a 1. (53c) A traced pixel passes the trace's .b on as it is, so it may also hold the trace's far-only code ((115 + 24 w) /
// 255, "Only Near Hits Shorten the Detail History"); RawFarWeight / RawDynamic read it (a broad-term flag: this pass, like the broad term,
// treats a moving occluder at any range as moving). A held pixel writes the 47n layout (a continuous weight, + 0.6 when flagged).
//
// Constants (RTAOCB): Detail.z the trace's frame value (TraceAOCS Params.x), Detail.w = broad rate (1 half, 2 one in four) + 4 (history
// valid) + 8 (write this pass's own geometry: Temporal v2 off); the camera matrices / delta as Temporal v2 reads them.

#include "Common/GBuffer.hlsli"
#include "RayTracing/RTAOCommon.hlsli"
#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test
#endif

Texture2D<float4> Raw : register(t0);                // TraceAOCS' output this frame
Texture2D<unorm float4> History : register(t1);      // last frame's output of this pass
Texture2D<float2> MotionVectors : register(t2);
Texture2D<uint> PrevGeometry : register(t3);         // last frame's linear depth (f16) and octahedral world normal (8:8), Temporal v2's layout
Texture2D<float> DepthTexture : register(t4);        // this frame's depth (after the prepass)
Texture2D<float4> NormalRoughness : register(t5);    // this frame's G-buffer normal (view space, octahedral)
RWTexture2D<unorm float4> Output : register(u0);
RWTexture2D<uint> GeometryOut : register(u1);        // this frame's geometry for the next one (own geometry only)

static const uint kResolveHistory = 4u, kResolveOwnGeometry = 8u;
static const int kRadius = 2;  // the one-in-four clamp window (5x5); the half rate uses the 3x3 inside it
static const int kTile = 8 + 2 * kRadius;
static const int kTileCount = kTile * kTile;
// Temporal v2's disocclusion test (RTAOTemporalCS RTAO_TEMPORAL_V2), the same values.
#if defined(HR_ONE_RULE)
// (stage C) Temporal v2's disocclusion test (RTAOTemporalCS): the same row, kHRRtao in Common/HistoryReproject.hlsli.
#else
static const float kDepthTol = 0.02;
static const float kDepthTolUnits = 6.0;
#endif
// The detail filter's same-surface gate (RTAOFilterCS RTAO_DETAIL), the same values.
static const float kNormalCos = 0.707;
static const float kMinDepth = 1e-5;
static const float kPlaneTol = 0.02;
static const float kGradTol = 0.03;
static const float kNoAge = 255.0;

groupshared float g_value[kTileCount];   // this frame's far sample (traced pixels with a far weight above 0), else -1
groupshared float g_z[kTileCount];       // linear depth (0 = sky / no surface)
groupshared float3 g_n[kTileCount];      // view-space G-buffer normal
groupshared uint g_dyn[kTileCount];      // this frame's moving-occluder flag

float LinearDepth(float a_depth)
{
	return Camera.w / max(Camera.x - a_depth * Camera.z, 1e-6);
}

float2 OctEncode(float3 n)
{
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	float2 e = n.xy;
	if (n.z < 0.0)
		e = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	return e;
}

#if defined(RT_NEW_PATH)  // (A2) the new-path twin (RayTracing A2NewPathTwin: latched with Visibility Rules New): Common/OctNormal.hlsli
#	include "Common/OctNormal.hlsli"
#else  // the old-rule variant: the former decoder (its own rounding of the unfold; spec-r1-r2 A13), deleted with the old arm
float3 OctDecode(float2 e)
{
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	if (n.z < 0.0)
		n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	return normalize(n);
}
#endif

uint PackGeometry(float a_z, float3 a_n)
{
	const uint2 e = uint2(round(saturate(OctEncode(a_n) * 0.5 + 0.5) * 255.0));
	return (f32tof16(min(a_z, 65000.0)) & 0xFFFFu) | (e.x << 16) | (e.y << 24);
}

void UnpackGeometry(uint a_packed, out float o_z, out float3 o_n)
{
	o_z = f16tof32(a_packed & 0xFFFFu);
#if defined(RT_NEW_PATH)
	o_n = OctDecodeUnorm8(a_packed >> 16);  // (A2) 2 x 8-bit unorm in bits 16 - 31
#else
	o_n = OctDecode(float2((a_packed >> 16) & 0xFFu, a_packed >> 24) / 255.0 * 2.0 - 1.0);
#endif
}

// TraceAOCS' lattice: does pixel a_p carry this frame's far sample?
bool TracedHere(int2 a_p, uint a_frame, uint a_rate)
{
	// kQuarterOrder = { 0, 3, 1, 2 } as TraceAOCS, packed 2 bits per frame.
	const uint quad = (uint(a_p.x) & 1u) | ((uint(a_p.y) & 1u) << 1);
	const uint quarterPick = (0x9Cu >> ((a_frame & 3u) * 2u)) & 3u;
	return a_rate == 2u ? quad == quarterPick : ((uint(a_p.x) + uint(a_p.y) + a_frame) & 1u) == 0u;
}

// RTAOFilterCS PlaneGradient / PlaneAgrees / NormalWeight (the detail filter's same-surface gate).
float PlaneGradient(float a_c, float3 a_cn, float a_m, float3 a_mn, float a_p, float3 a_pn)
{
#if defined(HR_ONE_RULE)
	const bool usable = HR_Accept(a_m - a_c, HR_Tolerance(max(a_c, kMinDepth), 0.0, HR_RowWith(kHRRelDepth, kGradTol, 0.0)), kHRRelDepth) &&  // (stage C)
	                    HR_Accept(a_p - a_c, HR_Tolerance(max(a_c, kMinDepth), 0.0, HR_RowWith(kHRRelDepth, kGradTol, 0.0)), kHRRelDepth) &&
	                    HR_Accept(0.0, 0.0, a_cn, a_mn, kHRNormal45) && HR_Accept(0.0, 0.0, a_cn, a_pn, kHRNormal45);
#else
	const bool usable = abs(a_m - a_c) / max(a_c, kMinDepth) < kGradTol && abs(a_p - a_c) / max(a_c, kMinDepth) < kGradTol && dot(a_cn, a_mn) >= kNormalCos &&
	                    dot(a_cn, a_pn) >= kNormalCos;
#endif
	const float g = 0.5 * (rcp(max(a_p, kMinDepth)) - rcp(max(a_m, kMinDepth)));
	return (usable && abs(g) < 1e30) ? g : 0.0;
}

bool SameSurface(float a_centreInv, float a_predictedInv, float a_tapZ, float3 a_cn, float3 a_tn)
{
#if defined(HR_ONE_RULE)
	return HR_Accept(a_tapZ > 0.0, rcp(max(a_tapZ, kMinDepth)) - a_predictedInv, HR_Tolerance(a_centreInv, 0.0, kHRRtaoPlane), a_cn, a_tn, kHRRtaoPlaneNormal);  // (stage C)
#else
	return a_tapZ > 0.0 && abs(rcp(max(a_tapZ, kMinDepth)) - a_predictedInv) <= kPlaneTol * a_centreInv && dot(a_cn, a_tn) >= kNormalCos;
#endif
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
	const int2 maxP = max(int2(Size.xy) - 1, int2(0, 0));
	const uint frame = (uint)Detail.z;
	const uint control = (uint)Detail.w;
	const uint rate = (control & 3u) == 2u ? 2u : 1u;
	{
		const int2 tileOrigin = int2(gid.xy) * 8 - kRadius;
		const uint lane = gtid.y * 8 + gtid.x;
		for (uint slot = lane; slot < (uint)kTileCount; slot += 64) {
			const int2 tp = tileOrigin + int2(slot % kTile, slot / kTile);
			const int2 q = clamp(tp, int2(0, 0), maxP);
			const float4 raw = Raw[q];
			// Off-screen taps (clamped) are not neighbours: no sample.
			const bool inside = all(tp == q);
			g_value[slot] = (inside && (TracedHere(q, frame, rate) || !(raw.g > 0.0)) && RawFarWeight(raw.b) > 0.0) ? raw.r : -1.0;
			const float d = DepthTexture[q];
			g_z[slot] = (d > 0.0 && d < 1.0) ? LinearDepth(d) : 0.0;
			g_n[slot] = float3(GBuffer::DecodeNormal(NormalRoughness[q].xy));
			g_dyn[slot] = (RawDynamic(raw.b) && !RawNoAnswer(raw)) ? 1u : 0u;  // (53c) any range (the far-only code included); (U1-3) a no-answer code is no flag
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (any(dtid.xy >= Size.xy))
		return;
	const int2 p = int2(dtid.xy);
	const int c = (int(gtid.y) + kRadius) * kTile + int(gtid.x) + kRadius;
	const float4 raw = Raw[p];
	const float z = g_z[c];
	const float3 nView = g_n[c];
	float3 n = mul((float3x3)ViewInverse, nView);
	const float nLen = length(n);
	n = nLen > 1e-4 ? n / nLen : float3(0.0, 0.0, 1.0);
	// This point (camera-relative) and its view depth by the matrices (as Temporal v2: 1 / w of the inverse).
	const float2 uv = (float2(p) + 0.5) / float2(Size.xy);
	const float4 h = mul(InvViewProj, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, DepthTexture[p], 1.0));
	const float zView = (z > 0.0 && abs(h.w) > 1e-12) ? abs(1.0 / h.w) : 0.0;
	[branch] if (control & kResolveOwnGeometry)
		GeometryOut[p] = zView > 0.0 ? PackGeometry(zView, n) : 0u;

	const float dynCode = RawDynamic(raw.b) ? 0.6 : 0.0;
	[branch] if (TracedHere(p, frame, rate) || !(raw.g > 0.0))
	{
		// This frame's own sample, unchanged (also where the trace did not run: RT weight 0, its default far sample on every pixel).
		Output[p] = float4(raw.r, 0.0, raw.b, 1.0);
		return;
	}

	float value = 1.0, weight = 0.0, age = kNoAge;
	bool dynNear = false;  // a moving occluder in this frame's 3x3 (47n)
	[unroll] for (int fy = -1; fy <= 1; ++fy)
	{
		[unroll] for (int fx = -1; fx <= 1; ++fx)
			dynNear = dynNear || g_dyn[c + fy * kTile + fx] != 0u;
	}
	[branch] if ((control & kResolveHistory) && zView > 0.0)
	{
		// The depth slope (units per pixel; per axis the smaller one-sided step), as Temporal v2.
		const float slope = max(min(abs(g_z[c - 1] - z), abs(g_z[c + 1] - z)), min(abs(g_z[c - kTile] - z), abs(g_z[c + kTile] - z)));
		const float2 prevUv = uv + MotionVectors[p];
		const float3 P = h.xyz / h.w;
		const float zExpected = abs(mul(PrevViewProj, float4(P + CameraDelta.xyz, 1.0)).w);
#if defined(HR_ONE_RULE)
		const float tol = HR_Tolerance(zExpected, slope, kHRRtao);
#else
		const float tol = kDepthTol * zExpected + 2.0 * slope + kDepthTolUnits;
#endif
		const float2 prevPix = prevUv * float2(Size.xy) - 0.5;
		const int2 base = int2(floor(prevPix));
		const float2 f = prevPix - float2(base);
		const float maxAge = rate == 2u ? 2.0 : 0.0;  // a held sample is at most period - 1 frames old when used
		float sumG = 0.0, sumA = 0.0, sumW = 0.0, sumV = 0.0, ageMax = 0.0;
		[branch] if (all(prevUv > 0.0) && all(prevUv < 1.0) && zExpected > 0.0)
		{
			[unroll] for (int t = 0; t < 4; ++t)
			{
				const int2 o = int2(t & 1, t >> 1);
				const int2 q = base + o;
				if (any(q < 0) || any(q > maxP))
					continue;
				float zPrev;
				float3 nPrev;
				UnpackGeometry(PrevGeometry[q], zPrev, nPrev);
				const float bilinear = (o.x != 0 ? f.x : 1.0 - f.x) * (o.y != 0 ? f.y : 1.0 - f.y);
#if defined(HR_ONE_RULE)
				const float agree = HR_Agree(zPrev - zExpected, tol, nPrev, n, kHRRtao);
#else
				const float agree = (1.0 - smoothstep(tol, 2.0 * tol, abs(zPrev - zExpected))) * smoothstep(0.6, 0.85, dot(nPrev, n));
#endif
				const float a = bilinear * agree;
				sumG += a;
				const float4 held = History[q];
				const float heldAge = round(held.g * 255.0);
				// Near a moving occluder (this frame's 3x3, or the held sample's flag) at most 1 frame of history (47n).
				const bool heldDyn = RawDynamic(held.b);
				if (a > 0.0 && heldAge <= ((dynNear || heldDyn) ? 0.0 : maxAge)) {
					const float w = RawFarWeight(held.b);
					sumA += a;
					sumW += a * w;
					sumV += a * w * held.r;
					ageMax = max(ageMax, heldAge);
				}
			}
		}
		[branch] if (sumG > 0.02 && sumA > 1e-4 && sumW > 1e-6)
		{
			const float confidence = smoothstep(0.02, 0.6, sumG);
			value = sumV / sumW;
			// The min / max of this frame's traced far samples around it on its surface (the four direct neighbours at the half rate).
			const float cInv = rcp(max(z, kMinDepth));
			const float gx = PlaneGradient(z, nView, g_z[c - 1], g_n[c - 1], g_z[c + 1], g_n[c + 1]);
			const float gy = PlaneGradient(z, nView, g_z[c - kTile], g_n[c - kTile], g_z[c + kTile], g_n[c + kTile]);
			const int r = rate == 2u ? 2 : 1;
			float lo = 2.0, hi = -1.0;
			[unroll] for (int dy = -kRadius; dy <= kRadius; ++dy)
			{
				[unroll] for (int dx = -kRadius; dx <= kRadius; ++dx)
				{
					const int slot = c + dy * kTile + dx;
					const float s = g_value[slot];
					if (abs(dx) <= r && abs(dy) <= r && s >= 0.0 && SameSurface(cInv, cInv + (float)dx * gx + (float)dy * gy, g_z[slot], nView, g_n[slot])) {
						lo = min(lo, s);
						hi = max(hi, s);
					}
				}
			}
			if (hi >= lo)
				value = lerp(clamp(value, lo, hi), value, confidence);
			weight = sumW / sumA * confidence;
			age = ageMax + 1.0;
		}
	}
	Output[p] = float4(saturate(value), age / 255.0, saturate(weight) * 0.4 + dynCode, 1.0);
}
