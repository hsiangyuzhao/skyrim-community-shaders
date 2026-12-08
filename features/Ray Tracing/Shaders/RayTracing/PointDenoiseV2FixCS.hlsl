// (50i) Ray-traced point-light shadows, Penumbra v2: "Short-History Fill" (Point Light Shadows page). After v2's temporal step (PointDenoiseV2CS,
// or PointDenoiseV2StabCS with History Clamp From Filtered Neighbourhood), a slot whose history length L (this frame included, 1 = this
// frame alone) is at most kHistoryFixFrameNum is rebuilt from its neighbours, as NRD's history fix does (extern\NRD\Shaders):
//   - RELAX_HistoryFix.cs.hlsl: runs where historyLength <= gHistoryFixFrameNum (default 3: RelaxSettings / ReblurSettings
//     historyFixFrameNum); a sparse cross-bilateral 5x5 grid, the centre with weight 1, stride r = round(gHistoryFixBasePixelStride /
//     (1 + historyLength)) (default 14: 7 px for a pixel seen for the first time, 5 / 4 px the next two frames), taps mirrored at the
//     screen edges (MirrorUv), each tap weighted by the plane distance to the centre's tangent plane (GetPlaneDistanceWeight_Atrous; NRD's
//     step at 0.3 % of viewZ assumes G-buffer normals: ours come from depth, so v2's own plane weight is used, exp(-|N.(X - P)| / (1 % of the
//     distance + 2)), the weight of PointDenoiseV2CS's 3x3 and wide pass). 14 px is NRD's default for its usual 1080p - 1440p internal
//     resolution, which is ours (2227 x 1253 .. 2560 x 1440 with DLSS): kept;
//   - the stride is limited so that the grid (2 r from the centre) stays inside the pixel's own penumbra radius R (v2's wide-pass radius,
//     PointDenoiseV2CS PL_FILL OutRadius): r = min(the NRD stride, floor(R / 2)); R = 0 (no blocked ray around) or r < 1: anti-firefly only.
//     Precedents: REBLUR_HistoryFix.cs.hlsl scales its stride by the signal's own blur scale (hitDistFactor: lerp(0.25 + 0.75 sqrt(hitDistFactor),
//     1, nonLinearAccumSpeed)); for a shadow that scale is the penumbra (SIGMA_Blur: blur radius from the penumbra; PointDenoiseV2CS: "never
//     wider than the physical penumbra"). Replayed on the user's captures, the unlimited 14 px stride smeared the window-shadow edge on a
//     moving body (white leaks x 10 - 40) while the limited one does not;
//   - anti-firefly (RELAX_AntiFirefly.cs.hlsl runRCRS, rank-conditioned rank selection): the centre value is clamped to the [min, max] of its
//     8 neighbours (the same source; RELAX compares material IDs, we use v2's 3x3 same-surface gate). RELAX runs it as a later pass on the
//     history-fixed signal; in this single pass it is applied to the centre sample before it enters the reconstruction (the neighbours'
//     fixed values do not exist yet), so a short-history pixel never shows its single ray.
//   - REBLUR's anti-firefly on the rebuilt value (REBLUR_HistoryFix.cs.hlsl): clamped to m1 + REBLUR_ANTI_FIREFLY_SIGMA_SCALE (2) sigma of
//     the ring between the 3x3 and REBLUR_ANTI_FIREFLY_FILTER_RADIUS (4): a strand-shaped cluster of lit rays widens a 3x3 range but not
//     the ring's statistics;
//   - deviation from NRD (measured): both clamps act on the upper side only. NRD clamps both ways (luminance); for a shadow a dark young
//     pixel is usually right (a surface that just moved into shadow), and the two-sided clamps raised it towards its lit neighbours:
//     white leaks +50 % on the moving-character capture. A firefly is a bright outlier, which the upper side alone removes.
// Why: on moving hair, cloth and limbs (and on edges just uncovered) a slot keeps a history of 0 - 1 frames, so v2 showed that pixel's few
// rays almost unaveraged: a rare lit ray of a very bright window beam on dark hair became a white sparkle.
//
// Inputs: t0 Accum (a copy of this frame's OutVis), t1 PLIdx, t2 DepthMask, t3 Len (this frame's OutLen, 4 bits per slot), t4 AccumWide (a
// copy of OutWide: ids xy, values zw), t5 Radius (PointDenoiseV2CS PL_FILL: 5 bits per slot, px). Outputs: u0 OutVis, u2 OutWide (written only where a slot is rebuilt: elsewhere OutVis / OutWide
// already hold the copied values), u3 DebugColor.
// (53aa) PL_NOCOPY = Penumbra v2: Fast Path (Point Light Shadows > Advanced): t0 / t4 are PointDenoiseV2StabCS's outputs themselves (it wrote
// them into the scratch textures instead of OutVis / OutWide), and this pass writes every pixel of OutVis / OutWide: the pixels it does not
// rebuild get t0 / t4 unchanged (the same bytes the two copies gave). Without PL_NOCOPY: the 50i shader exactly.
// (53ah) PL_COUNT = Penumbra v2: Count Filter Work (with PL_NOCOPY): u1 PLStats words 6 / 7 += the pixels / slots rebuilt here (per group, one
// add each). Without it: the 53ae shader exactly.
// (53ak) PL_FIXPERF = Penumbra v2: History Fix Performance Mode (with PL_NOCOPY): NRD REBLUR_PERFORMANCE_MODE's anti-firefly radius
// (REBLUR_ANTI_FIREFLY_FILTER_RADIUS 3 instead of 4: a 7x7 ring) and REBLUR_HistoryFix's 5x5 grid without its four corners (20 taps). Measured
// (tools/plreplay plsoft, synthetic soft fill): -0.11 ms at 1080p moving, -0.65 ms on a camera cut / new light; error to the truth and
// flicker within +-0.7 %. Without it: the 53ah shader exactly.
// (53au) PL_FIXREG = Penumbra v2: Register Sweeps (with PL_NOCOPY): the anti-firefly sweep keeps its per-slot statistics in vector registers
// instead of the float[6] arrays fxc places in local memory (see the sweep). The same result bit for bit (tools/plreplay plsoft); at 1080p
// -0.2 ms on a camera cut / new light, -0.035 ms moving. Without it: the 53ak shader exactly.
// (53av) PL_FIXLITE = Penumbra v2: Light Rebuild (with PL_NOCOPY; default off, not exact): (a) every rebuilt pixel (all its young slots
// have 1 - 3 frames of history) sweeps a 5 x 5 anti-firefly ring (radius 2) instead of 7 x 7 / 9 x 9; (b) a slot with one frame of
// history rebuilds from the 3 x 3 of REBLUR_HistoryFix's grid at the same NRD stride (8 taps) instead of the 5 x 5 (20 / 24 taps). Measured
// (tools/plreplay plsoft, 1080p, vs 53au): camera cut Fix 1.61 -> 0.90 ms, error to truth +0.5 %, flicker +2.0 %; light entering 1.50 ->
// 0.86 ms, +1.4 % / +2.1 %; torch 1.47 -> 1.21 ms, -0.4 % / +0.7 %; moving 0.31 -> 0.22 ms; contact edges MAD <= 0.3 / 255. (a) alone
// measured no loss (error +-0.03 %, flicker <= +0.06 %, -0.26 .. -0.28 ms on cuts / new lights); (b) on 2 - 3-frame slots lost (torch:
// flicker +15 %), so it stays at one frame (FIXLITE_GRID_LEN). Without it: the 53au shader exactly.
// (53aw) PL_FIXRING = Penumbra v2: Smaller Sparkle Check (with PL_NOCOPY; default on; PL_FIXLITE implies it, the two are not defined
// together): part (a) of PL_FIXLITE alone, the 5 x 5 anti-firefly ring on every rebuilt pixel. Not bit-exact, measured without loss
// (see the 53aw numbers in RayTracing.h). Without both: the 53au shader exactly.

#include "RayTracing/Common.hlsli"

cbuffer PointDenoiseCB : register(b1)
{
	float4 PLParams;  // z flags (asuint)
};

Texture2D<unorm float4> Accum : register(t0);
Texture2D<unorm float4> PLIdx : register(t1);
Texture2D<float> DepthMask : register(t2);
Texture2D<uint> Len : register(t3);
Texture2D<unorm float4> AccumWide : register(t4);
Texture2D<uint> Radius : register(t5);

RWTexture2D<unorm float4> OutVis : register(u0);
#if defined(PL_COUNT)
RWByteAddressBuffer PLStats : register(u1);  // (53ah) PointDenoiseV2FastCS PL_COUNT: words 6 / 7 = pixels / slots rebuilt here
groupshared uint gsFixCount[2];
#endif
RWTexture2D<unorm float4> OutWide : register(u2);
RWTexture2D<unorm float4> DebugColor : register(u3);

static const uint kPLFlagDebug = 2u;
static const uint kPLFlagWide = 32u;
static const uint kViewPLDenoised = 15u;
static const uint kHistoryFixFrameNum = 3u;          // NRD historyFixFrameNum (default)
static const float kHistoryFixBasePixelStride = 14.0;  // NRD historyFixBasePixelStride (default)
#if defined(PL_FIXPERF)
static const int kAntiFireflyRadius = 3;               // (53ak) REBLUR_PERFORMANCE_MODE: REBLUR_ANTI_FIREFLY_FILTER_RADIUS 3
#else
static const int kAntiFireflyRadius = 4;               // REBLUR_ANTI_FIREFLY_FILTER_RADIUS
#endif
static const float kAntiFireflySigmaScale = 2.0;       // REBLUR_ANTI_FIREFLY_SIGMA_SCALE
#if defined(PL_FIXLITE) || defined(PL_FIXRING)
// (53av) Penumbra v2: Light Rebuild (not exact; see the header). FIXLITE_RING_LEN / FIXLITE_GRID_LEN: the largest history length that gets
// the smaller anti-firefly ring / the smaller grid (0 = never; tools/plreplay plsoft overrides them for measurements).
#	ifndef FIXLITE_RING_LEN
#		define FIXLITE_RING_LEN 3
#	endif
#	ifndef FIXLITE_GRID_LEN
#		if defined(PL_FIXLITE)
#			define FIXLITE_GRID_LEN 1
#		else
#			define FIXLITE_GRID_LEN 0  // (53aw) PL_FIXRING: the ring alone
#		endif
#	endif
static const int kLiteSweepRadius = 2;                    // the 5 x 5 ring (REBLUR_ANTI_FIREFLY_FILTER_RADIUS 2)
static const uint kLiteRingMaxLen = FIXLITE_RING_LEN;     // all young slots (kHistoryFixFrameNum): measured without loss
static const uint kLiteGridMaxLen = FIXLITE_GRID_LEN;     // one-frame slots only: longer ones lost (torch: flicker +15 %)
#endif

uint4 Ids(float4 a_value)
{
	return uint4(a_value * 255.0 + 0.5) & 0x7Fu;
}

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

// The anti-firefly sweep reads the (8 + 2 R)^2 neighbourhood of the group from shared memory (positions, ids, values), loaded only by
// groups that hold a pixel to rebuild.
static const int kTile = 8 + 2 * kAntiFireflyRadius;
groupshared float3 gsPos[kTile * kTile];
groupshared uint gsIds[kTile * kTile];   // slots 0 - 3 ids (8 bits each; 0 = none / off screen / sky)
groupshared uint gsVals[kTile * kTile];  // slots 0 - 3 values (8 bits each)
groupshared uint gsWide[kTile * kTile];  // slots 4 - 5: ids (bits 0 - 15), values (bits 16 - 31)
groupshared uint gsAnyYoung;

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	// No early return before the barriers: every thread reaches them.
	const int2 p = int2(dtid.xy);
	const bool inside = all(dtid.xy < Size.xy);
	const int2 maxP = int2(Size.xy) - 1;
	const int2 pc = min(p, maxP);
	const uint flags = asuint(PLParams.z);
	const bool wide = (flags & kPLFlagWide) != 0u;
	const uint4 ids = Ids(PLIdx[pc]);
	const float4 wideC = wide ? AccumWide[pc] : float4(0.0, 0.0, 1.0, 1.0);
	const uint2 wideIds = wide ? Ids(wideC.xyxy).xy : uint2(0u, 0u);
	const uint allIds[6] = { ids.x, ids.y, ids.z, ids.w, wideIds.x, wideIds.y };
	const uint lenBits = Len[pc];
	const uint radiusBits = Radius[pc];
	const float4 c4 = Accum[pc];
	float value[6] = { c4.x, c4.y, c4.z, c4.w, wideC.z, wideC.w };
	// The slots to rebuild. A young slot at 0 with no reconstruction (stride < 1) is left out: the anti-firefly clamps only lower a value,
	// so nothing could change there (same result, less work).
	uint youngMask = 0u;
	[unroll] for (uint s0 = 0u; s0 < 6u; ++s0)
	{
		const uint l = (lenBits >> (4u * s0)) & 15u;
		const float stride = min(round(kHistoryFixBasePixelStride / (1.0 + float(l))), floor(float((radiusBits >> (5u * s0)) & 31u) * 0.5));
		if (allIds[s0] != 0u && l >= 1u && l <= kHistoryFixFrameNum && (value[s0] > 0.0 || stride >= 1.0))
			youngMask |= 1u << s0;
	}
	const float depth = abs(DepthMask[pc]);
	const bool work = inside && youngMask != 0u && !RTIsSky(depth);
	if (gi == 0u)
		gsAnyYoung = 0u;
#if defined(PL_COUNT)
	if (gi < 2u)
		gsFixCount[gi] = 0u;
#endif
	GroupMemoryBarrierWithGroupSync();
	uint previousYoung;
	if (work)
		InterlockedOr(gsAnyYoung, 1u, previousYoung);
#if defined(PL_COUNT)
	if (work) {
		InterlockedAdd(gsFixCount[0], 1u, previousYoung);
		InterlockedAdd(gsFixCount[1], countbits(youngMask), previousYoung);
	}
#endif
	GroupMemoryBarrierWithGroupSync();
#if defined(PL_COUNT)
	if (gi < 2u && gsFixCount[gi] != 0u)
		PLStats.InterlockedAdd((6u + gi) * 4u, gsFixCount[gi], previousYoung);
#endif
	[branch] if (gsAnyYoung == 0u)
	{
#if defined(PL_NOCOPY)
		[branch] if (inside)
		{
			OutVis[p] = c4;
			[branch] if (wide)
				OutWide[p] = wideC;
		}
#endif
		return;  // (uniform) nothing rebuilt here: OutVis / OutWide already hold this frame's values (and the Denoised view the pass before wrote)
	}
	{
		const int2 origin = int2(gid.xy) * 8 - kAntiFireflyRadius;
		for (uint t = gi; t < uint(kTile * kTile); t += 64u) {
			const int2 q = origin + int2(t % uint(kTile), t / uint(kTile));
			uint idWord = 0u, valWord = 0u, wideWord = 0u;
			float3 pos = 0.0;
			if (all(q >= 0) && all(q <= maxP)) {
				const float dq = abs(DepthMask[q]);
				if (!RTIsSky(dq)) {
					pos = RTPosition(q, dq);
					const uint4 iq = Ids(PLIdx[q]);
					const uint4 vq = uint4(Accum[q] * 255.0 + 0.5);
					idWord = iq.x | (iq.y << 8u) | (iq.z << 16u) | (iq.w << 24u);
					valWord = vq.x | (vq.y << 8u) | (vq.z << 16u) | (vq.w << 24u);
					[branch] if (wide)
					{
						const float4 wq = AccumWide[q];
						const uint2 wi = Ids(wq.xyxy).xy;
						const uint2 wv = uint2(wq.zw * 255.0 + 0.5);
						wideWord = wi.x | (wi.y << 8u) | (wv.x << 16u) | (wv.y << 24u);
					}
				}
			}
			gsPos[t] = pos;
			gsIds[t] = idWord;
			gsVals[t] = valWord;
			gsWide[t] = wideWord;
		}
	}
	GroupMemoryBarrierWithGroupSync();
	[branch] if (!work)
	{
#if defined(PL_NOCOPY)
		[branch] if (inside)
		{
			OutVis[p] = c4;
			[branch] if (wide)
				OutWide[p] = wideC;
		}
#endif
		return;
	}
	const float2 size = float2(Size.xy);
	const float3 P = RTPosition(p, depth);
	const float dist = length(P);
	float3 N;
	{
		const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
		const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
		const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
		const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - RTPosition(pl, dl) : RTPosition(pr, dr) - P;
		const float3 dy = abs(du - depth) < abs(dd - depth) ? P - RTPosition(pu, du) : RTPosition(pd, dd) - P;
		N = cross(dy, dx);
		const float nl = length(N);
		N = nl > 1e-12 ? N / nl : (dist > 0.0 ? -P / dist : float3(0, 0, 1));
	}
	const float planeTolerance = dist * 0.01 + 2.0;  // PointDenoiseV2CS
	const float planeGate = planeTolerance * 2.9957323;  // exp(-d / tolerance) >= 0.05 (PointDenoiseV2CS's 3x3 gate) <=> d <= tolerance x ln 20

	// Anti-firefly statistics, one 9x9 sweep of the same-source, same-surface neighbours: RCRS's [min, max] of the 8 around the centre, and
	// REBLUR's ring (REBLUR_HistoryFix: "variance in NRD_BORDER x NRD_BORDER skipping central 3x3", REBLUR_ANTI_FIREFLY_FILTER_RADIUS = 4).
#if defined(PL_FIXLITE) || defined(PL_FIXRING)
	// (53av) PL_FIXLITE: a pixel whose young slots all have at most kLiteRingMaxLen frames of history (by default every pixel this pass
	// rebuilds) sweeps the 5 x 5 ring (kLiteSweepRadius) instead of 7 x 7 / 9 x 9.
	bool liteRing = kLiteRingMaxLen != 0u;
	[unroll] for (uint s3 = 0u; s3 < 6u; ++s3)
		if ((youngMask & (1u << s3)) != 0u && ((lenBits >> (4u * s3)) & 15u) > kLiteRingMaxLen)
			liteRing = false;
	const int kSweepRadius = liteRing ? kLiteSweepRadius : kAntiFireflyRadius;
#else
#	define kSweepRadius kAntiFireflyRadius
#endif
#if defined(PL_FIXREG)
	// (53au) PL_FIXREG: the same sweep with its per-slot statistics (and the slot ids) in vector registers. fxc keeps the float[6] arrays below
	// in indexable temporaries (local memory: the history fix indexes them by a loop variable), and the sweep read-modify-wrote them per tap.
	// Here the sweep works on float4 (slots 0 - 3) + float2 (slots 4 - 5) with constant components, the same operations in the same order,
	// and copies the results into the arrays once: the same values bit for bit.
	float lo[6], hi[6], rm1[6], rm2[6], rn[6];
	{
		float4 loA = 2.0, hiA = -1.0, m1A = 0.0, m2A = 0.0, nA = 0.0;
		float2 loB = 2.0, hiB = -1.0, m1B = 0.0, m2B = 0.0, nB = 0.0;
		[loop] for (int ky = -kSweepRadius; ky <= kSweepRadius; ++ky)
		{
			[loop] for (int kx = -kSweepRadius; kx <= kSweepRadius; ++kx)
			{
				if (kx == 0 && ky == 0)
					continue;
				const bool inner = abs(kx) <= 1 && abs(ky) <= 1;
				const uint t = uint((int(gtid.y) + kAntiFireflyRadius + ky) * kTile + int(gtid.x) + kAntiFireflyRadius + kx);
				const uint idWord = gsIds[t];
				const uint wideWord = gsWide[t];
				[branch] if ((idWord | (wideWord & 0xFFFFu)) != 0u && abs(dot(N, gsPos[t] - P)) <= planeGate)
				{
					const uint4 idq = uint4(idWord, idWord >> 8u, idWord >> 16u, idWord >> 24u) & 0xFFu;
					const uint valWord = gsVals[t];
					const float4 vq = float4(uint4(valWord, valWord >> 8u, valWord >> 16u, valWord >> 24u) & 0xFFu) / 255.0;
					const uint2 widq = uint2(wideWord, wideWord >> 8u) & 0xFFu;
					const float2 wvq = float2(uint2(wideWord >> 16u, wideWord >> 24u) & 0xFFu) / 255.0;
#define FIX_SWEEP_SLOT(c_bit, c_id, c_lo, c_hi, c_m1, c_m2, c_n)              \
	[branch] if ((youngMask & (c_bit)) != 0u)                                  \
	{                                                                          \
		const float v = SourceValue(idq, vq, widq, wvq, c_id);                 \
		if (v >= 0.0) {                                                        \
			if (inner) {                                                       \
				c_lo = min(c_lo, v);                                           \
				c_hi = max(c_hi, v);                                           \
			} else {                                                           \
				c_m1 += v;                                                     \
				c_m2 += v * v;                                                 \
				c_n += 1.0;                                                    \
			}                                                                  \
		}                                                                      \
	}
					FIX_SWEEP_SLOT(1u, ids.x, loA.x, hiA.x, m1A.x, m2A.x, nA.x)
					FIX_SWEEP_SLOT(2u, ids.y, loA.y, hiA.y, m1A.y, m2A.y, nA.y)
					FIX_SWEEP_SLOT(4u, ids.z, loA.z, hiA.z, m1A.z, m2A.z, nA.z)
					FIX_SWEEP_SLOT(8u, ids.w, loA.w, hiA.w, m1A.w, m2A.w, nA.w)
					FIX_SWEEP_SLOT(16u, wideIds.x, loB.x, hiB.x, m1B.x, m2B.x, nB.x)
					FIX_SWEEP_SLOT(32u, wideIds.y, loB.y, hiB.y, m1B.y, m2B.y, nB.y)
#undef FIX_SWEEP_SLOT
				}
			}
		}
		[unroll] for (uint s = 0u; s < 4u; ++s)
		{
			lo[s] = loA[s];
			hi[s] = hiA[s];
			rm1[s] = m1A[s];
			rm2[s] = m2A[s];
			rn[s] = nA[s];
		}
		[unroll] for (uint w = 0u; w < 2u; ++w)
		{
			lo[4u + w] = loB[w];
			hi[4u + w] = hiB[w];
			rm1[4u + w] = m1B[w];
			rm2[4u + w] = m2B[w];
			rn[4u + w] = nB[w];
		}
	}
#else
	float lo[6] = { 2.0, 2.0, 2.0, 2.0, 2.0, 2.0 }, hi[6] = { -1.0, -1.0, -1.0, -1.0, -1.0, -1.0 };
	float rm1[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 }, rm2[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 }, rn[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
	[loop] for (int ky = -kSweepRadius; ky <= kSweepRadius; ++ky)
	{
		[loop] for (int kx = -kSweepRadius; kx <= kSweepRadius; ++kx)
		{
			if (kx == 0 && ky == 0)
				continue;
			const bool inner = abs(kx) <= 1 && abs(ky) <= 1;
			const uint t = uint((int(gtid.y) + kAntiFireflyRadius + ky) * kTile + int(gtid.x) + kAntiFireflyRadius + kx);
			const uint idWord = gsIds[t];
			const uint wideWord = gsWide[t];
			// (RELAX: neighbours off the screen are skipped; here they, and the sky, carry no ids)
			[branch] if ((idWord | (wideWord & 0xFFFFu)) != 0u && abs(dot(N, gsPos[t] - P)) <= planeGate)
			{
				const uint4 idq = uint4(idWord, idWord >> 8u, idWord >> 16u, idWord >> 24u) & 0xFFu;
				const uint valWord = gsVals[t];
				const float4 vq = float4(uint4(valWord, valWord >> 8u, valWord >> 16u, valWord >> 24u) & 0xFFu) / 255.0;
				const uint2 widq = uint2(wideWord, wideWord >> 8u) & 0xFFu;
				const float2 wvq = float2(uint2(wideWord >> 16u, wideWord >> 24u) & 0xFFu) / 255.0;
				[unroll] for (uint s = 0u; s < 6u; ++s)
				{
					if ((youngMask & (1u << s)) == 0u)
						continue;
					const float v = SourceValue(idq, vq, widq, wvq, allIds[s]);
					if (v < 0.0)
						continue;
					if (inner) {
						lo[s] = min(lo[s], v);
						hi[s] = max(hi[s], v);
					} else {
						rm1[s] += v;
						rm2[s] += v * v;
						rn[s] += 1.0;
					}
				}
			}
		}
	}
#endif

	// History fix: per young slot, the sparse 5x5 grid at its own stride (the slots of one pixel can have different lengths).
	[unroll] for (uint s = 0u; s < 6u; ++s)
	{
		const uint l = (lenBits >> (4u * s)) & 15u;
		if ((youngMask & (1u << s)) == 0u)
			continue;
		const uint id = allIds[s];
		float centreValue = value[s];
		if (hi[s] >= lo[s])
			centreValue = min(centreValue, hi[s]);  // upper side only (see the header)
		const float penumbraRadius = float((radiusBits >> (5u * s)) & 31u);
		const float nrdStride = round(kHistoryFixBasePixelStride / (1.0 + float(l)));
		const float r = min(nrdStride, floor(penumbraRadius * 0.5));
		float sum = centreValue, wsum = 1.0;
		[branch] if (r >= 1.0)
		[loop] for (int j = -2; j <= 2; ++j)
		{
			[loop] for (int i = -2; i <= 2; ++i)
			{
#if defined(PL_FIXLITE) && defined(PL_FIXPERF)
				if ((i == 0 && j == 0) || r < 1.0 || abs(i) + abs(j) == 4 || (l <= kLiteGridMaxLen && max(abs(i), abs(j)) == 2))  // (53av)
#elif defined(PL_FIXLITE)
				if ((i == 0 && j == 0) || r < 1.0 || (l <= kLiteGridMaxLen && max(abs(i), abs(j)) == 2))  // (53av)
#elif defined(PL_FIXPERF)
				if ((i == 0 && j == 0) || r < 1.0 || abs(i) + abs(j) == 4)  // (53ak) REBLUR_HistoryFix: the 5x5 without its corners
#else
				if ((i == 0 && j == 0) || r < 1.0)
#endif
					continue;
				// MirrorUv (NRD Common.hlsli): taps off the screen are mirrored back into it.
				float2 uv = (float2(p + int2(i, j) * int(r)) + 0.5) / size;
				uv = 1.0 - abs(1.0 - frac(uv * 0.5) * 2.0);
				const int2 q = min(int2(uv * size), maxP);
				const float dq = abs(DepthMask[q]);
				[branch] if (!RTIsSky(dq))
				{
					const float w = exp(-abs(dot(N, RTPosition(q, dq) - P)) / planeTolerance);
					[branch] if (w > 1e-4)
					{
						const float4 wq = wide ? AccumWide[q] : float4(0.0, 0.0, 1.0, 1.0);
						const uint2 widq = wide ? Ids(wq.xyxy).xy : uint2(0u, 0u);
						const float v = SourceValue(Ids(PLIdx[q]), Accum[q], widq, wq.zw, id);
						if (v >= 0.0) {
							sum += v * w;
							wsum += w;
						}
					}
				}
			}
		}
		float fixedValue = sum / wsum;
		// REBLUR anti-firefly on the rebuilt value: clamped to m1 +- REBLUR_ANTI_FIREFLY_SIGMA_SCALE (2) sigma of the ring (a cluster of a
		// few lit rays inside the 3x3 cannot widen its own range, unlike RCRS; at a real shadow edge the ring holds both sides: no change).
		if (rn[s] > 0.0) {
			const float m1 = rm1[s] / rn[s];
			const float sigma = sqrt(abs(rm2[s] / rn[s] - m1 * m1)) * kAntiFireflySigmaScale;
			fixedValue = min(fixedValue, m1 + sigma);  // upper side only (see the header)
		}
		value[s] = fixedValue;
	}

	OutVis[p] = saturate(float4(value[0], value[1], value[2], value[3]));
	[branch] if (wide)
		OutWide[p] = float4(wideC.xy, saturate(float2(value[4], value[5])));
	[branch] if ((flags & kPLFlagDebug) && Size.z == kViewPLDenoised)
	{
		float v = 1.0;
		[unroll] for (uint s = 0u; s < 6u; ++s)
			if (allIds[s] != 0u)
				v *= saturate(value[s]);
		DebugColor[p] = float4(v.xxx, 1.0);
	}
}
