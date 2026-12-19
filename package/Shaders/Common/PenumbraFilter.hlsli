#ifndef PENUMBRA_FILTER_HLSLI
#define PENUMBRA_FILTER_HLSLI

#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test (also used by PenumbraSpatialBody.hlsli)

#endif
// (53b) The Penumbra denoiser's filter, shared by Ray Tracing (RayTracing/DenoiseSpatialCS.hlsl, the upsample in
// RayTracing/CombineCS.hlsl) and Volumetric Shadows' "Soft Sun Shadows by Blocker Distance" (VolumetricShadows/SoftSunShadowsCS.hlsl),
// so the two cannot drift apart. The text is Ray Tracing's (45k-47y) with its inputs named by PF_* macros; Ray Tracing defines them
// as its own identifiers, so its shaders compile to the same code as before.
//
//   radius (px) = 0.5 * penumbra width / pixel footprint,  penumbra width = 2 * blocker distance * tan(sun cone)
//
// The blocker distance is the average over the 3x3 tiles around the pixel (8x8 pixels each: x average blocker distance, y pixels with
// a blocker, z / w lowest / highest visibility), interpolated between tile centres (PF_FLAG_SMOOTH_TILE_RADIUS); where the tiles are
// flat nothing is filtered, and contact shadows (blocker near the receiver) keep a radius below a pixel: they stay sharp. Weights: a
// Gaussian over the radius times a plane-distance test against the depth normal. Deterministic (no random rotation, no history).
//
// One pass of the separable blur is Common/PenumbraSpatialBody.hlsli, included inside main(uint3 dtid) (PF_VERTICAL for the second
// pass; as text rather than a function: fxc lays out an inlined function with early returns differently). The includer defines:
//   PF_SCALE (1 full / 2 half resolution), PF_SIZE (uint2 full render size), PF_FLAGS, PF_FLAG_SMOOTH_TILE_RADIUS, PF_FLAG_FALLOFF,
//   PF_TAN_CONE, PF_MAX_RADIUS (full pixels), PF_MAX_TAPS, PF_FALLOFF (x / y start / end distance, z radius scale beyond the end),
//   PF_SOURCE (the input: x visibility (half: -1 = none), y radius in the vertical pass), PF_DEPTH(f) (depth of full pixel f),
//   PF_POSITION(f, depth) (camera-relative position), PF_TRACED(q, out Pq) (q takes part, its position), PF_FULL_PIXEL(q), PF_TILES,
//   PF_OUTPUT (float2: visibility, radius in filter pixels).
// PF_UPSAMPLE (the half-resolution result back to full resolution), the includer defines:
//   PF_UP_RAW(p) (this pixel's unfiltered visibility), PF_UP_HALF_SIZE(), PF_UP_DENOISED (the half-resolution result), PF_POSITION,
//   PF_DEPTH.

#if defined(PF_UPSAMPLE)
// (45l) The half-resolution penumbra filter brought back to this pixel: bilinear over the four
// nearest half samples, each weighted by how close its depth is to this pixel's. Where the filter
// radius is under a pixel (contact shadows) this pixel's own value is kept.
float PenumbraUpsample(int2 p, float dist, out float radiusFull)
{
	radiusFull = 0.0;
	const float raw = PF_UP_RAW(p);
	const float2 hp = (float2(p) + 0.5) * 0.5 - 0.5;
	const int2 base = int2(floor(hp));
	const float2 f = hp - float2(base);
	const int2 maxH = PF_UP_HALF_SIZE() - 1;
	float sum = 0.0, weights = 0.0;
	[unroll] for (int t = 0; t < 4; ++t)
	{
		const int2 o = int2(t & 1, t >> 1);
		const int2 q = clamp(base + o, int2(0, 0), maxH);
		const float2 v = PF_UP_DENOISED[q];
		if (v.x < 0.0)
			continue;
		const int2 fq = q * 2;
		const float distQ = length(PF_POSITION(fq, PF_DEPTH(fq)));
		const float bw = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
#if defined(HR_ONE_RULE)
		const float w = max(bw, 1e-3) * HR_EdgeWeight(distQ - dist, HR_Tolerance(dist, 0.0, kHRNear));
#else
		const float w = max(bw, 1e-3) * exp(-abs(distQ - dist) / (dist * 0.02 + 4.0));
#endif
		sum += v.x * w;
		weights += w;
		radiusFull = max(radiusFull, v.y * 2.0);
	}
	if (weights < 1e-4)
		return raw;
	return lerp(raw, sum / weights, saturate(radiusFull - 0.5));
}
#endif  // PF_UPSAMPLE

#endif  // PENUMBRA_FILTER_HLSLI
