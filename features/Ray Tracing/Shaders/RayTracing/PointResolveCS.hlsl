// (R6, specs\spec-r6-r8.md 0.4 / 2.3 / 2.4) New Rules: Light Selection: the final slot values. After the point denoiser (or the DLSS RR decode) and
// PointRemainderCS, before the values are bound for Lighting (t40 / t46), PointMaskCS and the effect draws: per pixel and slot k
//
//     V_final = w_k V_slot + (1 - w_k) R
//
// w_k = the slot's band weight (TracePointLightsCS PLBand: 6 x 5 bits, round(w x 31) at bit 5k; w = p x smoothstep(C_x, 1.5 C_x, C), FamBandWeight),
// R = the denoised remainder ratio of the pixel (t44 layout). The trace gave a slotted light the group weight (p - w) C, so the light shown,
// sum(w C V_slot) + R sum(g), keeps the expectation sum(C V) for every w (Heitz, Hill, McGuire, "Combining Analytic Direct Illumination and
// Stochastic Shadows", I3D 2018: the ratio estimator; the band blends two unbiased estimators). Two lights that swap rank at the K boundary both
// have w = 0 and show R: no hard switch between the estimators (fades instead of cuts: CoD MW 2019 / HDRP light culling).
// Where the pixel has no remainder sample (R empty after PointRemainderCS's neighbourhood fill) the slot keeps its own value: it is the only
// measured visibility there (never "lit" for want of R).
// The outputs are separate textures: the denoiser's history (t0 / t1 here) stays the slot's own value.

#include "RayTracing/Common.hlsli"
#include "RayTracing/PointNoAnswer.hlsli"  // (U1-3)
cbuffer PointDenoiseCB : register(b1)
{
	float4 PLParams;  // z flags (asuint): kPLFlagNaIdentity; the rest of PointDenoiseCB is not read here
};

Texture2D<unorm float4> SlotVis : register(t0);    // slots 0 - 3: denoised visibility (DLSS RR route: the decoded rays)
Texture2D<unorm float4> WideVis : register(t1);    // slots 4 - 5: xy source + 1, zw visibility (null with K <= 4)
Texture2D<uint> BandIn : register(t2);             // PLBand ((U1-3) named apart from RayTracing/Common.hlsli's cbuffer member Band)
Texture2D<unorm float4> Remainder : register(t3);  // PointRemainderCS output: x ratio, y byte >= 16 = a sample here

// (U1-3) The trace's raw PLVis / PLIdx and DepthMask: a pixel without an answer that took its donor's slots (PointNoAnswer.hlsli, the same donor
// as the denoiser's) takes the donor's band weights with them.
Texture2D<unorm float4> NaVis : register(t4);
Texture2D<unorm float4> NaIdx : register(t5);
Texture2D<float> NaDepthMask : register(t6);

RWTexture2D<unorm float4> OutVis : register(u0);
RWTexture2D<unorm float4> OutWide : register(u1);  // null with K <= 4

float BandWeight(uint a_band, uint a_slot)
{
	return float((a_band >> (5u * a_slot)) & 31u) * (1.0 / 31.0);
}

[numthreads(8, 8, 1)] void main(uint3 a_id : SV_DispatchThreadID)
{
	uint width, height;
	OutVis.GetDimensions(width, height);
	if (a_id.x >= width || a_id.y >= height)
		return;
	const int3 p = int3(a_id.xy, 0);
	const int2 naSrc = PLSlotSource(NaVis, NaIdx, NaDepthMask, p.xy, (asuint(PLParams.z) & kPLFlagNaIdentity) != 0u);  // (U1-3) p, or its donor
	const uint band = BandIn.Load(int3(all(naSrc >= 0) ? naSrc : p.xy, 0));
	const float2 rem = Remainder.Load(p).xy;
	const bool haveRem = rem.y > (15.5 / 255.0);  // PointLightShadows.hlsli's test
	float4 v = SlotVis.Load(p);
	[branch] if (haveRem)
	{
		v.x = lerp(rem.x, v.x, BandWeight(band, 0u));
		v.y = lerp(rem.x, v.y, BandWeight(band, 1u));
		v.z = lerp(rem.x, v.z, BandWeight(band, 2u));
		v.w = lerp(rem.x, v.w, BandWeight(band, 3u));
	}
	OutVis[a_id.xy] = v;
	uint wideWidth, wideHeight;
	OutWide.GetDimensions(wideWidth, wideHeight);
	[branch] if (wideWidth > 0u)
	{
		float4 w = WideVis.Load(p);
		[branch] if (haveRem)
		{
			w.z = lerp(rem.x, w.z, BandWeight(band, 4u));
			w.w = lerp(rem.x, w.w, BandWeight(band, 5u));
		}
		OutWide[a_id.xy] = w;
	}
}
