/**
 * Motion Blur (54o) - reconstruction ("Edge Reconstruction: Fixed (new)").
 *
 * McGuire et al. 2012 "A Reconstruction Filter for Plausible Motion Blur" with the mirrored sampling and depth / spread classification
 * of Jimenez 2014 "Next Generation Post Processing in Call of Duty: Advanced Warfare". What the original pass got wrong:
 *   - depth: it compared raw hardware depth, whose neighbour differences are ~1e-3, against a soft extent of 1, so every sample was
 *     weighted (0.5, 0.5) and fast pixels bled both ways. Here both depths are linear view depth in game units and the soft extent is
 *     Jimenez's one inch (1.78 Skyrim units);
 *   - spread: it compared a spread in sample units with an offset in pixels. Here offset and both spreads are in sample units
 *     (pixels / sample spacing), so a pixel contributes only as far as its own blur actually reaches;
 *   - lengths: (54p) reach on each side = per-frame pixel motion x half the shutter fraction, so the whole streak is the shutter fraction
 *     of the per-frame motion; one clamp (MaxRadiusPx = tile size, a fixed fraction of the output width), no preset square root, no 20 px cap.
 *
 * (54p) Render space: the velocities and the depth are the pre-upscale ones (render texels), read at output UVs through
 * motionblur_renderspace.hlsli; only the colour is read at output resolution.
 */

#include "PostProcessing/MotionBlur/motionblur_v2common.hlsli"

Texture2D<float4> TexColor : register(t0);
Texture2D<float2> TexVelocity : register(t1);     // engine convention (UV per frame): the G-buffer vectors or the camera split's output
Texture2D<float2> TexNeighborMax : register(t2);  // output pixels
Texture2D<float> TexDepth : register(t3);         // (54p) the pre-upscale final depth (render space), the camera split's depth
RWTexture2D<float4> RWTexOut : register(u0);

SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);

// (Jimenez 2014) x: the sample is behind the centre (the centre's spread decides), y: the sample is in front (its own spread decides).
float2 DepthCmp(float centerDepth, float sampleDepth)
{
	return saturate(0.5f + float2(1.0f, -1.0f) * (sampleDepth - centerDepth) / SoftZ);
}

// (Jimenez 2014) Offset and spreads in sample units: full weight while the spread reaches the sample, fading out over one sample.
float2 SpreadCmp(float offsetSamples, float2 spreadSamples)
{
	return saturate(spreadSamples - max(offsetSamples - 1.0f, 0.0f));
}

// 2x2 checkerboard jitter of +-0.25 sample, as the original pass (removes banding between neighbouring pixels).
float DitherSamples(uint2 position)
{
	uint2 m = position & 1;
	return (-0.25f + 0.5f * m.x) * (-1.0f + 2.0f * m.y);
}

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	if (any(DTid.xy >= (uint2)RSOutputSize))
		return;

	const float2 invOutput = 1.0f / RSOutputSize;
	const float2 uv = (DTid.xy + 0.5f) * invOutput;
	const float4 centerColor = TexColor[DTid.xy];

	const uint2 tile = min(DTid.xy / TileSize, TileCount - 1);
	const float2 vN = TexNeighborMax[tile];
	const float lenN = length(vN);
	[branch] if (lenN < 0.5f)
	{
		RWTexOut[DTid.xy] = centerColor;
		return;
	}

	const float2 dirN = vN / lenN;
	const uint halfCount = max(SampleCount / 2, 1u);
	const float stepPx = lenN / halfCount;  // sample spacing along one direction
	const float pxToSamples = 1.0f / stepPx;

	const float centerDepth = LinearDepth(MBSample(TexDepth, PointSampler, uv));
	const float centerSpread = length(VelocityToPixels(MBSample(TexVelocity, PointSampler, uv))) * pxToSamples;
	const float jitter = DitherSamples(DTid.xy);

	float4 sum = 0.0f;
	for (uint i = 0; i < halfCount; i++) {
		const float offsetSamples = i + 0.5f + jitter;
		const float2 offsetUV = dirN * (offsetSamples * stepPx) * invOutput;
		[unroll] for (int side = 0; side < 2; side++)
		{
			const float2 sampleUV = side == 0 ? uv + offsetUV : uv - offsetUV;
			const float sampleDepth = LinearDepth(MBSample(TexDepth, PointSampler, sampleUV));
			const float sampleSpread = length(VelocityToPixels(MBSample(TexVelocity, PointSampler, sampleUV))) * pxToSamples;
			const float weight = dot(DepthCmp(centerDepth, sampleDepth), SpreadCmp(offsetSamples, float2(centerSpread, sampleSpread)));
			const float3 sampleColor = TexColor.SampleLevel(LinearSampler, sampleUV, 0).rgb;
			sum += weight * float4(sampleColor, 1.0f);
		}
	}

	const float rcpCount = 1.0f / (2.0f * halfCount);
	sum *= rcpCount;
	RWTexOut[DTid.xy] = float4(sum.rgb + saturate(1.0f - sum.w) * centerColor.rgb, 1.0f);
}
