// (45 SSS) Edge Smoothing: a 3x3 depth-aware blur of the Screen Space Shadows mask.
// Per frame only -- no history, so nothing smears or lags when the camera or the sun moves
// (specs/ssrt-denoise-hard-constraints.md rule 3: visibility terms are per-frame + spatial).
// It takes the stair-steps and the DLSS-jitter shimmer off the 1-pixel shadow edges.
// (52e) Soft Shadows: where the ray march found an occluder, the shadow edge is blurred over the penumbra that the occluder's distance
// gives (a sun disc of SoftShadowScale x 0.53 degrees), up to SSS_MAX_PENUMBRA_PIXELS: a blocker search over that radius (lit pixels
// next to a shadow need it too), then a depth-aware disc blur of the radius found. Still per frame and spatial only (no history).

#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t0);  // R32_FLOAT blended depth
#else
Texture2D<unorm float> DepthTexture : register(t0);  // R24_UNORM_X8 game depth
#endif
Texture2D<unorm float> RawShadowTexture : register(t1);  // ray march output (R8_UNORM)
Texture2D<unorm float> PenumbraTexture : register(t2);   // (52e) Soft Shadows: the ray march's penumbra radius / SSS_MAX_PENUMBRA_PIXELS
RWTexture2D<unorm float> OutputTexture : register(u0);   // ScreenSpaceShadows texture (R8_UNORM)

#include "ScreenSpaceShadows/RaymarchCB.hlsli"

#if defined(SSS_MASK_MIN)
// (53b) Volumetric Shadows' Soft Sun Shadows on and Ray Tracing not merging the sun (the contact-only ray march): written as
// min(mask, sss) / mask, as Ray Tracing's CombineCS does inside its traced area, so that Lighting's mask * sss' = min(mask, sss) --
// a contact shadow inside the soft shadow is not darkened twice.
Texture2D<unorm float4> ShadowMask : register(t3);  // kSHADOW_MASK (r = sun, after the soft pass)

float FinalShadow(uint2 dtid, float a_shadow)
{
	const float m = ShadowMask.Load(int3(dtid, 0)).x;
	return m > (1.0 / 255.0) ? saturate(min(m, a_shadow) / m) : 1.0;
}
#else
float FinalShadow(uint2 dtid, float a_shadow)
{
	return a_shadow;
}
#endif

float LinearDepth(float depth)
{
	return CameraData.w / (-depth * CameraData.z + CameraData.x);
}

// (52e) Vogel disc: tap k of n at radius sqrt((k + 0.5) / n) in golden-angle steps, turned by a fixed per-pixel rotation (no frame term).
float2 DiscTap(uint k, uint n, float rotation)
{
	float2 sc;
	sincos(float(k) * 2.39996323 + rotation, sc.y, sc.x);
	return sc * sqrt((float(k) + 0.5) / float(n));
}

/// (52e) Soft Shadows: the shadow blurred over its penumbra, or -1 where no occluder is near (the 3x3 smoothing runs then).
float SoftBlur(uint2 dtid, int2 size, float centerShadow, float centerZ, float invTolerance)
{
	static const uint kSearchTaps = 12;
	static const uint kBlurTaps = 16;
	const float rotation = 6.28318531 * frac(52.9829189 * frac(dot(float2(dtid), float2(0.06711056, 0.00583715))));

	// Blocker search: the penumbra radius recorded by the shadowed pixels around (where the march found their occluder), weighted by
	// how dark they are and whether they are this surface; over the disc of the largest radius.
	const float centerPenumbra = PenumbraTexture.Load(int3(dtid, 0));
	float radiusSum = centerPenumbra * (1.0 - centerShadow);
	float radiusWeight = centerPenumbra > 0.0 ? (1.0 - centerShadow) : 0.0;
	[unroll] for (uint k = 0; k < kSearchTaps; k++)
	{
		const int2 p = clamp((int2)dtid + (int2)round(DiscTap(k, kSearchTaps, rotation) * SSS_MAX_PENUMBRA_PIXELS), 0, size - 1);
		const float penumbra = PenumbraTexture.Load(int3(p, 0));
		[branch] if (penumbra > 0.0)
		{
			const float darkness = 1.0 - RawShadowTexture.Load(int3(p, 0));
			const float sameSurface = saturate(1.0 - abs(LinearDepth(DepthTexture.Load(int3(p, 0))) - centerZ) * invTolerance);
			radiusSum += penumbra * darkness * sameSurface;
			radiusWeight += darkness * sameSurface;
		}
	}
	const float radius = radiusWeight > 1e-3 ? radiusSum / radiusWeight * SSS_MAX_PENUMBRA_PIXELS : 0.0;
	if (radius < 1.0)
		return -1.0;

	// Depth-aware disc blur of that radius.
	float sum = centerShadow;
	float weightSum = 1.0;
	[unroll] for (uint j = 0; j < kBlurTaps; j++)
	{
		const int2 p = clamp((int2)dtid + (int2)round(DiscTap(j, kBlurTaps, rotation + 1.0) * radius), 0, size - 1);
		const float w = saturate(1.0 - abs(LinearDepth(DepthTexture.Load(int3(p, 0))) - centerZ) * invTolerance);
		sum += RawShadowTexture.Load(int3(p, 0)) * w;
		weightSum += w;
	}
	return sum / weightSum;
}

[numthreads(8, 8, 1)] void main(uint2 dtid : SV_DispatchThreadID) {
	const int2 size = (int2)ProjInfo.zw;
	if (any((int2)dtid >= size))
		return;

	const float centerShadow = RawShadowTexture.Load(int3(dtid, 0));
	const float centerDepth = DepthTexture.Load(int3(dtid, 0));
	if (centerDepth <= 0.0 || centerDepth >= 1.0) {
		OutputTexture[dtid] = FinalShadow(dtid, centerShadow);
		return;
	}

	const float centerZ = LinearDepth(centerDepth);
	// Neighbours more than ~3% of the distance in front of / behind this pixel are another surface.
	const float invTolerance = 1.0 / (0.03 * centerZ);

	// (52e) Soft Shadows
	[branch] if (EnableSoftShadows != 0u && SoftShadowScale > 0.0)
	{
		const float soft = SoftBlur(dtid, size, centerShadow, centerZ, invTolerance);
		if (soft >= 0.0) {
			OutputTexture[dtid] = FinalShadow(dtid, soft);
			return;
		}
	}

	float sum = centerShadow * 4.0;
	float weightSum = 4.0;

	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
		{
			if (x == 0 && y == 0)
				continue;
			const int2 p = clamp((int2)dtid + int2(x, y), 0, size - 1);
			const float d = DepthTexture.Load(int3(p, 0));
			const float s = RawShadowTexture.Load(int3(p, 0));
			const float kernel = (x == 0 ? 2.0 : 1.0) * (y == 0 ? 2.0 : 1.0);
			const float w = kernel * saturate(1.0 - abs(LinearDepth(d) - centerZ) * invTolerance);
			sum += s * w;
			weightSum += w;
		}
	}

	OutputTexture[dtid] = FinalShadow(dtid, sum / weightSum);
}
