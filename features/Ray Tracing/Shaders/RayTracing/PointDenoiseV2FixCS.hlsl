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
// Why: on moving hair, cloth and limbs (and on edges just uncovered) a slot keeps a history of 0 - 1 frames, so v2 showed that pixel's few
// rays almost unaveraged: a rare lit ray of a very bright window beam on dark hair became a white sparkle.
//
// Inputs: t0 Accum (a copy of this frame's OutVis), t1 PLIdx, t2 DepthMask, t3 Len (this frame's OutLen, 4 bits per slot), t4 AccumWide (a
// copy of OutWide: ids xy, values zw), t5 Radius (PointDenoiseV2CS PL_FILL: 5 bits per slot, px). Outputs: u0 OutVis, u2 OutWide (written only where a slot is rebuilt: elsewhere OutVis / OutWide
// already hold the copied values), u3 DebugColor.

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
RWTexture2D<unorm float4> OutWide : register(u2);
RWTexture2D<unorm float4> DebugColor : register(u3);

static const uint kPLFlagDebug = 2u;
static const uint kPLFlagWide = 32u;
static const uint kViewPLDenoised = 15u;
static const uint kHistoryFixFrameNum = 3u;          // NRD historyFixFrameNum (default)
static const float kHistoryFixBasePixelStride = 14.0;  // NRD historyFixBasePixelStride (default)
static const int kAntiFireflyRadius = 4;               // REBLUR_ANTI_FIREFLY_FILTER_RADIUS
static const float kAntiFireflySigmaScale = 2.0;       // REBLUR_ANTI_FIREFLY_SIGMA_SCALE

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

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int2 p = int2(dtid.xy);
	if (any(dtid.xy >= Size.xy))
		return;
	const uint flags = asuint(PLParams.z);
	const bool wide = (flags & kPLFlagWide) != 0u;
	const uint4 ids = Ids(PLIdx[p]);
	const float4 wideC = wide ? AccumWide[p] : float4(0.0, 0.0, 1.0, 1.0);
	const uint2 wideIds = wide ? Ids(wideC.xyxy).xy : uint2(0u, 0u);
	const uint allIds[6] = { ids.x, ids.y, ids.z, ids.w, wideIds.x, wideIds.y };
	const uint lenBits = Len[p];
	bool young = false;
	[unroll] for (uint s0 = 0u; s0 < 6u; ++s0)
	{
		const uint l = (lenBits >> (4u * s0)) & 15u;
		young = young || (allIds[s0] != 0u && l >= 1u && l <= kHistoryFixFrameNum);
	}
	const float depth = abs(DepthMask[p]);
	[branch] if (!young || RTIsSky(depth))
	{
		return;  // nothing rebuilt: OutVis / OutWide already hold this frame's values (the Denoised view as the pass before wrote it)
	}
	const int2 maxP = int2(Size.xy) - 1;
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
	const uint radiusBits = Radius[p];
	const float4 c4 = Accum[p];
	float value[6] = { c4.x, c4.y, c4.z, c4.w, wideC.z, wideC.w };

	// Anti-firefly statistics, one 9x9 sweep of the same-source, same-surface neighbours: RCRS's [min, max] of the 8 around the centre, and
	// REBLUR's ring (REBLUR_HistoryFix: "variance in NRD_BORDER x NRD_BORDER skipping central 3x3", REBLUR_ANTI_FIREFLY_FILTER_RADIUS = 4).
	float lo[6] = { 2.0, 2.0, 2.0, 2.0, 2.0, 2.0 }, hi[6] = { -1.0, -1.0, -1.0, -1.0, -1.0, -1.0 };
	float rm1[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 }, rm2[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 }, rn[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
	[loop] for (int ky = -kAntiFireflyRadius; ky <= kAntiFireflyRadius; ++ky)
	{
		[loop] for (int kx = -kAntiFireflyRadius; kx <= kAntiFireflyRadius; ++kx)
		{
			const int2 o = int2(kx, ky);
			const int2 q = p + o;
			if (all(o == 0) || any(q < 0) || any(q > maxP))
				continue;  // (RELAX: neighbours off the screen are skipped)
			const bool inner = abs(kx) <= 1 && abs(ky) <= 1;
			const float dq = abs(DepthMask[q]);
			[branch] if (!RTIsSky(dq) && exp(-abs(dot(N, RTPosition(q, dq) - P)) / planeTolerance) >= 0.05)
			{
				const float4 wq = wide ? AccumWide[q] : float4(0.0, 0.0, 1.0, 1.0);
				const uint4 idq = Ids(PLIdx[q]);
				const float4 vq = Accum[q];
				const uint2 widq = wide ? Ids(wq.xyxy).xy : uint2(0u, 0u);
				[unroll] for (uint s = 0u; s < 6u; ++s)
				{
					if (allIds[s] == 0u)
						continue;
					const float v = SourceValue(idq, vq, widq, wq.zw, allIds[s]);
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

	// History fix: per young slot, the sparse 5x5 grid at its own stride (the slots of one pixel can have different lengths).
	[unroll] for (uint s = 0u; s < 6u; ++s)
	{
		const uint l = (lenBits >> (4u * s)) & 15u;
		if (allIds[s] == 0u || l < 1u || l > kHistoryFixFrameNum)
			continue;
		const uint id = allIds[s];
		float centreValue = value[s];
		if (hi[s] >= lo[s])
			centreValue = min(centreValue, hi[s]);  // upper side only (see the header)
		const float penumbraRadius = float((radiusBits >> (5u * s)) & 31u);
		const float nrdStride = round(kHistoryFixBasePixelStride / (1.0 + float(l)));
		const float r = min(nrdStride, floor(penumbraRadius * 0.5));
		float sum = centreValue, wsum = 1.0;
		[loop] for (int j = -2; j <= 2; ++j)
		{
			[loop] for (int i = -2; i <= 2; ++i)
			{
				if ((i == 0 && j == 0) || r < 1.0)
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
