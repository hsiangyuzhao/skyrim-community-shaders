// (S3.2 C7) PL_LDS, PL_STABSKIP and PL_STABREG resolved on, PL_STAB3X3 off (the one Penumbra v2 chain; tools\s32_unifdef.pl). PL_ANTILAG stays.
// (50i) Ray-traced point-light shadows, Penumbra v2: "History Clamp From Filtered Neighbourhood" (Point Light Shadows page): the temporal
// step of PointDenoiseV2CS's PL_STAB variants, done the way NRD's SIGMA_TemporalStabilization.cs.hlsl does it (NRD 4.x, extern\NRD\Shaders):
//   1. local moments m1 / m2 of the SPATIALLY FILTERED current result (PointDenoiseV2CS's 3x3 / wide pass, written to Spatial) over a 5x5
//      neighbourhood (SIGMA_5X5_TEMPORAL_KERNEL = 1, NRD_BORDER 2), Gaussian weights GetGaussianWeight(|offset| / 2) = exp(-0.66 r^2), the
//      centre with weight 1. NRD's neighbour mask is AreBothLitOrUnlit (penumbra vs not); ours: the same source in that pixel and the same
//      surface (PointDenoiseV2CS's 3x3 plane gate: exp(-|N.(X - P)| / (1 % of the distance + 2)) >= 0.05);
//   2. sigma = GetStdDev(m1, m2) x lerp(SIGMA_TS_SIGMA_SCALE = 3, 1, 1 / (1 + historyLength));
//   3. history clamped to [m1 - sigma, m1 + sigma]; antilag = sqrt01(|clamped - history|), antilag = saturate(1 - antilag), historyLength x=
//      antilag (SIGMA_ADJUST_HISTORY_LENGTH_BY_ANTILAG = 1); historyWeight = historyLength / (1 + historyLength), at most 1 - kMinWeight (v2's
//      own floor on this frame's weight, the role of NRD's gStabilizationStrength); "street magic": clamped = lerp(clamped, history,
//      0.6 x historyWeight x antilag); result = lerp(cur, clamped, historyWeight); the new length min(historyLength + 1, kLenMax).
// The same idea: Karis 2014 (UE4 TAA neighbourhood clamp), Salvi 2016 (variance clipping). Every slot, window beams included.
// Why: the 50h clamp band came from the binomial spread of this frame's samples (m (1 - m) + 1 / Neff) / Neff: at m = 0 it still left
// +-2 / Neff (+-0.26 .. 0.67 for the few same-surface taps of a limb's edge), so a "lit" history reprojected along a moving body under a
// fixed window shadow survived as a white blotch brighter than every ray around it.
//
// Inputs (PointDenoiseV2CS PL_STAB): t0 Spatial (filtered result, slots 0 - 3), t1 PLIdx, t2 DepthMask, t3 History (reprojected history,
// slots 0 - 3), t4 SpatialWide (slots 4 - 5: filtered xy, history zw), t5 PLWide (slots 4 - 5 ids); u1 OutLen holds per slot 5 bits:
// the history length x 2 (31 = none). Outputs: u0 OutVis, u1 OutLen (4 bits per slot, as PointDenoiseV2CS), u2 OutWide, u3 DebugColor.
// (53aa) PL_LDS = Penumbra v2: Fast Path (Point Light Shadows > Advanced): the group's 12 x 12 neighbourhood (8 x 8 + NRD_BORDER 2, clamped
// at the screen edge as before) is read once into shared memory (depth, position, ids, filtered values), the 5 x 5 sweep reads it from
// there: the same values, the same arithmetic, ~11 instead of up to 120 texture reads per pixel. Without PL_LDS: the 50i shader exactly.
// (53ak) Under the Fast Path (Point Light Shadows > Point Lights > Advanced), with PL_LDS; neither: the 53ah shader exactly.
//   PL_STABSKIP "Penumbra v2: Skip Temporal Sweep Without History": no 5x5 sweep where no slot has a history (its moments are not used:
//     the same result; camera cuts, new lights: about -0.2 ms at 1080p, tools/plreplay plsoft).
//   PL_STAB3X3 "Penumbra v2: 3x3 Temporal Neighbourhood": NRD_BORDER 1, SIGMA_5X5_TEMPORAL_KERNEL = 0 (NRD's own option; REBLUR's
//     TemporalStabilization uses 3x3 too). Measured: -0.27 ms at 1080p, +4 % flicker on a synthetic soft fill, entry error +3 %: default off.
// (53an) PL_ANTILAG "Penumbra v2: Anti-Lag" (same page; with PL_LDS; off: the 53ak shader exactly): the history clamp band 1.5 sigma
//   instead of SIGMA_TS_SIGMA_SCALE = 3 (scaled toward 1 sigma by the history length as before) and no "street magic" (the 0.6 x historyWeight
//   x antilag pull back toward the unclamped history): the band and the rule PointRemainderCS has used since 50r (Karis 2014: 1 - 1.5 sigma,
//   no pull-back). Why: a moving character's shadow edge kept 3 sigma of stale history (about 1.5 frames of lag at 4 px / frame, tools/plreplay
//   plsoft --motion); this frame's motion vectors do not exist yet here (the G-buffer pass writes them and reads this output), so the
//   clamp is the place to cut it. Measured: lag -33 % (moving blocker) and -71 % (moving receiver), error to truth -11 .. -27 %,
//   frame-to-frame flicker +3 % (still camera) / +6.5 % (moving camera) on soft fills.
// (53au) PL_STABREG "Penumbra v2: Register Sweeps" (same page; with PL_LDS; off: the 53an shader exactly): the 5x5 moments per slot in
//   float4 (slots 0 - 3) + float2 (slots 4 - 5) with constant components during the sweep, copied into the float[6] arrays after it. fxc keeps
//   those arrays in indexable temporaries (local memory) because the clamp below indexes them by a loop variable; the sweep then
//   read-modify-wrote local memory three times per slot and tap. The same operations in the same order: the same result bit for bit
//   (tools/plreplay plsoft); -0.12 ms at 1080p (worst moving case), -23 %.

#include "RayTracing/Common.hlsli"
#include "RayTracing/PointNoAnswer.hlsli"  // (U1-3)
#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test
#endif
#if defined(RT_NEW_PATH)  // (A2) the new-path twin (RayTracing GetShader: launch-latched with Visibility Rules New)
#	include "Common/SurfaceNormal.hlsli"
#endif

cbuffer PointDenoiseCB : register(b1)
{
	float4 PLParams;  // z flags (asuint); the rest of PointDenoiseCB is not read here
};

Texture2D<unorm float4> Spatial : register(t0);
Texture2D<unorm float4> PLIdx : register(t1);
Texture2D<float> DepthMask : register(t2);
Texture2D<unorm float4> History : register(t3);
Texture2D<unorm float4> SpatialWide : register(t4);
Texture2D<unorm float4> PLWide : register(t5);
Texture2D<uint> WideNear : register(t6);  // (53s) PointWideTilesCS's tile mask (with kPLFlagWideTiles): no slot 4 - 5 within 32 px = skip their reads

RWTexture2D<unorm float4> OutVis : register(u0);
RWTexture2D<uint> OutLen : register(u1);
RWTexture2D<unorm float4> OutWide : register(u2);
RWTexture2D<unorm float4> DebugColor : register(u3);
// (U1-3) The trace's raw PLVis (t1 is its raw PLIdx): a pixel without an answer takes its donor's slots as its own (PointNoAnswer.hlsli, the
// same donor PointDenoiseV2FastCS took); its neighbours read the raw ids, where it is empty (never their sample).
Texture2D<unorm float4> NaVis : register(t8);

static const uint kPLFlagDebug = 2u;
static const uint kPLFlagWide = 32u;
static const uint kPLFlagWideTiles = 1048576u;  // (53s) PointDenoiseV2CS
static const uint kViewPLDenoised = 15u;
static const uint kViewPLFilterPath = 18u;
static const float kLenMax = 15.0;          // PointDenoiseV2CS
static const float kMinWeight = 0.1;        // PointDenoiseV2CS: this frame weighs at least 0.1
#if defined(PL_ANTILAG)
static const float kTSSigmaScale = 1.5;     // (53an) the Remainder Ray's band (Karis 2014: 1 - 1.5 sigma; see the header)
static const float kStreetMagic = 0.0;      // (53an) no pull back toward the unclamped history
#else
static const float kTSSigmaScale = 3.0;     // SIGMA_TS_SIGMA_SCALE
static const float kStreetMagic = 0.6;      // SIGMA_TemporalStabilization
#endif
static const int kBorder = 2;               // SIGMA_5X5_TEMPORAL_KERNEL: NRD_BORDER 2
static const uint kNoHistory = 31u;

uint4 Ids(float4 a_value)
{
	return uint4(a_value * 255.0 + 0.5) & 0x7Fu;
}

// The value of source a_id in a pixel (slots 0 - 3 in a_vis, 4 - 5 in a_wideVis with ids a_wideIds), -1 = not there.
float SourceValue(uint4 a_ids, float4 a_vis, uint2 a_wideIds, float2 a_wideVis, uint a_id)
{
	float v = -1.0;
	[unroll] for (int s = 3; s >= 0; --s)
		if (a_ids[s] == a_id)
			v = a_vis[s];
	if (v < 0.0)
		v = a_wideIds.x == a_id ? a_wideVis.x : (a_wideIds.y == a_id ? a_wideVis.y : -1.0);
	return v;
}

static const int kStabTile = 8 + 2 * kBorder;
groupshared float gsDepth[kStabTile * kStabTile];      // |DepthMask|
groupshared float3 gsPos[kStabTile * kStabTile];       // RTPosition (not sky)
groupshared uint gsIds[kStabTile * kStabTile];         // Ids(PLIdx), slot s in byte s
groupshared float4 gsVis[kStabTile * kStabTile];       // Spatial
groupshared uint gsWideIds[kStabTile * kStabTile];     // Ids(PLWide.xy), bytes 0 / 1 (wideNear only)
groupshared float2 gsWideVis[kStabTile * kStabTile];   // SpatialWide.xy (wideNear only)
#if defined(PL_TEL)
// (R9 telemetry, specs\spec-r9.md 4.3; G7) Counted whatever the overlay shows, in the variants that run under New Rules. t7: PointDenoiseV2FastCS's
// OutRadius (bit 30 = a moving receiver, PL_TEL there). u4: 16 words, cleared every frame, read back a few frames late. Per (pixel, slot) with
// a light: words 0 - 4 moving pairs and their history length (this frame included, OutLen) <= 1, 2 - 3, 4 - 7, 8 - 15; 5 - 6 static pairs and
// their <= 1; 7 / 8, 9 / 10, 11 / 12 (low / high words) the sums in 1/255 of |output - this frame's spatial value| moving / static and of
// |history - clamped history| on moving pairs with a history; 13 moving pairs with a history. Each group adds into groupshared words, then
// one add per word (the moving-pixel counter's pattern).
Texture2D<uint> TelRadius : register(t7);
RWByteAddressBuffer Pv2Tel : register(u4);
static const uint kTelWords = 14u;
groupshared uint gsTel[kTelWords];
void TelAdd(uint a_word, uint a_value)
{
	if (a_value != 0u)
		InterlockedAdd(gsTel[a_word], a_value);
}
#endif

#if defined(PL_TEL)
void StabMain(uint3 dtid, uint3 gtid, uint3 gid, uint gi)
{
#else
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
#endif
	const int2 p = int2(dtid.xy);
	const uint flags = asuint(PLParams.z);
	const bool wide = (flags & kPLFlagWide) != 0u;
	// (53s) The group is one 8 x 8 tile of WideNear (p >> 3 = gid for every thread of it).
	const bool wideNear = wide && ((flags & kPLFlagWideTiles) == 0u || WideNear[gid.xy] != 0u);
	{
		const int2 maxT = int2(Size.xy) - 1;
		const int2 origin = int2(gid.xy) * 8 - kBorder;
		for (uint t = gi; t < uint(kStabTile * kStabTile); t += 64u) {
			const int2 q = clamp(origin + int2(t % uint(kStabTile), t / uint(kStabTile)), int2(0, 0), maxT);
			const float dq = abs(DepthMask[q]);
			float3 pos = 0.0;
			uint idWord = 0u, wideWord = 0u;
			float4 vq = 0.0;
			float2 wvq = 1.0;
			[branch] if (!RTIsSky(dq))
			{
				pos = RTPosition(q, dq);
				const uint4 iq = Ids(PLIdx[q]);
				idWord = iq.x | (iq.y << 8u) | (iq.z << 16u) | (iq.w << 24u);
				vq = Spatial[q];
				[branch] if (wideNear)
				{
					const uint2 wi = Ids(PLWide[q].xyxy).xy;
					wideWord = wi.x | (wi.y << 8u);
					wvq = SpatialWide[q].xy;
				}
			}
			gsDepth[t] = dq;
			gsPos[t] = pos;
			gsIds[t] = idWord;
			gsVis[t] = vq;
			gsWideIds[t] = wideWord;
			gsWideVis[t] = wvq;
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (any(dtid.xy >= Size.xy))
		return;
	const int2 naSrc = PLSlotSource(NaVis, PLIdx, DepthMask, p, (flags & kPLFlagNaIdentity) != 0u);  // (U1-3) p, or its donor
	const int2 src = all(naSrc >= 0) ? naSrc : p;
	const uint4 ids = Ids(PLIdx[src]);
	const float4 wideRaw = wide ? PLWide[src] : float4(0.0, 0.0, 1.0, 1.0);
	const uint2 wideIds = wide ? Ids(wideRaw.xyxy).xy : uint2(0u, 0u);
	const uint code = OutLen[p];
	float result[6] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 };
	float len[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
	float weight0 = 1.0;  // slot 0's weight of this frame (Filter Path view)
	const float depth = abs(DepthMask[p]);

	[branch] if (!RTIsSky(depth) && (any(ids != 0u) || any(wideIds != 0u)))
	{
		const int2 maxP = int2(Size.xy) - 1;
		const float3 P = RTPosition(p, depth);
		const float dist = length(P);
		float3 N;
		{
			// PointDenoiseV2CS's depth normal (per axis the neighbour with the smaller depth step).
			const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
			const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
			const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
#if defined(RT_NEW_PATH)
			N = RtDepthNormal(P, depth, dl, dr, du, dd, RTPosition(pl, dl), RTPosition(pr, dr), RTPosition(pu, du), RTPosition(pd, dd), (dist > 0.0 ? -P / dist : float3(0, 0, 1)), kRtNormalUnit);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule variant: the former lines (spec-r1-r2 A13), deleted with the old arm
			const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - RTPosition(pl, dl) : RTPosition(pr, dr) - P;
			const float3 dy = abs(du - depth) < abs(dd - depth) ? P - RTPosition(pu, du) : RTPosition(pd, dd) - P;
			N = cross(dy, dx);
			const float nl = length(N);
			N = nl > 1e-12 ? N / nl : (dist > 0.0 ? -P / dist : float3(0, 0, 1));
#endif
		}
#if defined(HR_ONE_RULE)
		const float planeTolerance = HR_Tolerance(dist, 0.0, kHRPlane);  // PointDenoiseV2CS
		const float planeGate = planeTolerance * kHREdgeGate;  // exp(-d / tolerance) >= 0.05 (PointDenoiseV2CS's 3x3 gate) <=> d <= tolerance x ln 20
#else
		const float planeTolerance = dist * 0.01 + 2.0;  // PointDenoiseV2CS
		const float planeGate = planeTolerance * 2.9957323;  // exp(-d / tolerance) >= 0.05 (PointDenoiseV2CS's 3x3 gate) <=> d <= tolerance x ln 20
#endif
		const uint allIds[6] = { ids.x, ids.y, ids.z, ids.w, wideIds.x, wideIds.y };
		const float4 centre = Spatial[p];
		const float4 centreWide = wide ? SpatialWide[p] : float4(1.0, 1.0, 1.0, 1.0);
		const float cur[6] = { centre.x, centre.y, centre.z, centre.w, centreWide.x, centreWide.y };

		// 1. Local moments of the filtered results (the centre with weight 1), for the slots with a history (the others take this frame alone).
		uint histMask = 0u;
		[unroll] for (uint sm = 0u; sm < 6u; ++sm)
			if (allIds[sm] != 0u && ((code >> (5u * sm)) & 31u) != kNoHistory)
				histMask |= 1u << sm;
		float m1[6], m2[6], wsum[6];
		[unroll] for (uint s0 = 0u; s0 < 6u; ++s0)
		{
			m1[s0] = cur[s0];
			m2[s0] = cur[s0] * cur[s0];
			wsum[s0] = 1.0;
		}
		// (53au) PL_STABREG: the moments in float4 (slots 0 - 3) + float2 (slots 4 - 5) registers during the 5x5 (see the header).
		float4 m1A = float4(m1[0], m1[1], m1[2], m1[3]), m2A = float4(m2[0], m2[1], m2[2], m2[3]), wsumA = 1.0;
		float2 m1B = float2(m1[4], m1[5]), m2B = float2(m2[4], m2[5]), wsumB = 1.0;
		[branch] if (histMask != 0u)  // (53ak) no slot with a history: its moments are not used
		[loop] for (int j = -kBorder; j <= kBorder; ++j)
		{
			[loop] for (int i = -kBorder; i <= kBorder; ++i)
			{
				if (i == 0 && j == 0)
					continue;
				const uint tq = uint((int(gtid.y) + kBorder + j) * kStabTile + int(gtid.x) + kBorder + i);
				const float dq = gsDepth[tq];
#if defined(HR_ONE_RULE)
				[branch] if (!RTIsSky(dq) && HR_Accept(dot(N, gsPos[tq] - P), planeGate, kHRPlane))
#else
				[branch] if (!RTIsSky(dq) && abs(dot(N, gsPos[tq] - P)) <= planeGate)
#endif
				{
					const float w = exp(-0.66 * dot(float2(i, j), float2(i, j)) / float(kBorder * kBorder));  // GetGaussianWeight(|o| / NRD_BORDER)
					const uint idWord = gsIds[tq];
					const uint4 idq = uint4(idWord, idWord >> 8u, idWord >> 16u, idWord >> 24u) & 0xFFu;
					const float4 vq = gsVis[tq];
					const uint wideWord = gsWideIds[tq];
					const uint2 widq = uint2(wideWord, wideWord >> 8u) & 0xFFu;
					const float2 wvq = gsWideVis[tq];
#	define STAB_MOMENT_SLOT(c_bit, c_id, c_m1, c_m2, c_w)       \
	[branch] if ((histMask & (c_bit)) != 0u)                     \
	{                                                            \
		const float v = SourceValue(idq, vq, widq, wvq, c_id);   \
		if (v >= 0.0) {                                          \
			c_m1 += v * w;                                       \
			c_m2 += v * v * w;                                   \
			c_w += w;                                            \
		}                                                        \
	}
					STAB_MOMENT_SLOT(1u, ids.x, m1A.x, m2A.x, wsumA.x)
					STAB_MOMENT_SLOT(2u, ids.y, m1A.y, m2A.y, wsumA.y)
					STAB_MOMENT_SLOT(4u, ids.z, m1A.z, m2A.z, wsumA.z)
					STAB_MOMENT_SLOT(8u, ids.w, m1A.w, m2A.w, wsumA.w)
					STAB_MOMENT_SLOT(16u, wideIds.x, m1B.x, m2B.x, wsumB.x)
					STAB_MOMENT_SLOT(32u, wideIds.y, m1B.y, m2B.y, wsumB.y)
#	undef STAB_MOMENT_SLOT
				}
			}
		}
		[unroll] for (uint sA = 0u; sA < 4u; ++sA)
		{
			m1[sA] = m1A[sA];
			m2[sA] = m2A[sA];
			wsum[sA] = wsumA[sA];
		}
		[unroll] for (uint sB = 0u; sB < 2u; ++sB)
		{
			m1[4u + sB] = m1B[sB];
			m2[4u + sB] = m2B[sB];
			wsum[4u + sB] = wsumB[sB];
		}

		// 2. - 3. Per slot: the clamp, antilag, the blend.
		const float4 hist = History[p];
		const float hists[6] = { hist.x, hist.y, hist.z, hist.w, centreWide.z, centreWide.w };
#if defined(PL_TEL)
		float clip[6] = { -1.0, -1.0, -1.0, -1.0, -1.0, -1.0 };  // -1: no history
#endif
		[unroll] for (uint s = 0u; s < 6u; ++s)
		{
			if (allIds[s] == 0u)
				continue;
			const uint c = (code >> (5u * s)) & 31u;
			if (c == kNoHistory) {
				result[s] = cur[s];
				len[s] = 1.0;
				continue;
			}
			const float n0 = float(c) * 0.5;
			const float mean = m1[s] / wsum[s];
			const float sigma = sqrt(abs(m2[s] / wsum[s] - mean * mean)) * lerp(kTSSigmaScale, 1.0, 1.0 / (1.0 + n0));
			const float h = hists[s];
			float clamped = clamp(h, mean - sigma, mean + sigma);
#if defined(PL_TEL)
			clip[s] = abs(clamped - h);
#endif
			const float antilag = saturate(1.0 - sqrt(saturate(abs(clamped - h))));
			const float n = n0 * antilag;
			const float historyWeight = min(n / (1.0 + n), 1.0 - kMinWeight);
			clamped = lerp(clamped, h, kStreetMagic * historyWeight * antilag);
			result[s] = lerp(cur[s], clamped, historyWeight);
			len[s] = min(n + 1.0, kLenMax);
			if (s == 0u)
				weight0 = 1.0 - historyWeight;
		}
#if defined(PL_TEL)
		{
			const bool moving = (TelRadius[p] & (1u << 30u)) != 0u;
			[unroll] for (uint st = 0u; st < 6u; ++st)
			{
				if (allIds[st] == 0u)
					continue;
				const uint l = uint(round(len[st]));
				const uint gap = uint(round(abs(saturate(result[st]) - cur[st]) * 255.0));
				if (moving) {
					TelAdd(0u, 1u);
					TelAdd(l <= 1u ? 1u : (l <= 3u ? 2u : (l <= 7u ? 3u : 4u)), 1u);
					TelAdd(7u, gap);
					if (clip[st] >= 0.0) {
						TelAdd(11u, uint(round(clip[st] * 255.0)));
						TelAdd(13u, 1u);
					}
				} else {
					TelAdd(5u, 1u);
					TelAdd(6u, l <= 1u ? 1u : 0u);
					TelAdd(9u, gap);
				}
			}
		}
#endif
	}

	OutVis[p] = saturate(float4(result[0], result[1], result[2], result[3]));
	[branch] if (wide)
		OutWide[p] = float4(wideRaw.xy, saturate(float2(result[4], result[5])));
	{
		const uint4 l4 = uint4(round(float4(len[0], len[1], len[2], len[3])));
		const uint2 l2 = uint2(round(float2(len[4], len[5])));
		OutLen[p] = (l4.x & 15u) | ((l4.y & 15u) << 4u) | ((l4.z & 15u) << 8u) | ((l4.w & 15u) << 12u) | ((l2.x & 15u) << 16u) | ((l2.y & 15u) << 20u);
	}
	[branch] if (flags & kPLFlagDebug)
	{
		const uint view = Size.z;
		if (view == kViewPLDenoised && (any(ids != 0u) || any(wideIds != 0u))) {
			float v = 1.0;
			[unroll] for (uint s = 0u; s < 4u; ++s)
				if (ids[s] != 0u)
					v *= saturate(result[s]);
			[unroll] for (uint s2 = 0u; s2 < 2u; ++s2)
				if (wideIds[s2] != 0u)
					v *= saturate(result[4u + s2]);
			DebugColor[p] = float4(v.xxx, 1.0);
		} else if (view == kViewPLFilterPath && ids.x != 0u && (p.y & 1) != 0) {
			DebugColor[p] = float4(saturate(weight0).xxx, 1.0);  // odd rows: this frame's weight (as PointDenoiseV2CS)
		}
	}
}
#if defined(PL_TEL)
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	if (gi < kTelWords)
		gsTel[gi] = 0u;  // ordered before any add by StabMain's first barrier
	StabMain(dtid, gtid, gid, gi);
	GroupMemoryBarrierWithGroupSync();
	[branch] if (gi < kTelWords && gsTel[gi] != 0u)
	{
		// Words 7 - 12 are 64-bit sums (low, high): a carry out of the low word goes into the high one.
		const bool wide64 = gi >= 7u && gi <= 12u && ((gi - 7u) & 1u) == 0u;
		uint previous;
		Pv2Tel.InterlockedAdd(gi * 4u, gsTel[gi], previous);
		if (wide64 && previous + gsTel[gi] < previous)
			Pv2Tel.InterlockedAdd((gi + 1u) * 4u, 1u, previous);
	}
}
#endif
