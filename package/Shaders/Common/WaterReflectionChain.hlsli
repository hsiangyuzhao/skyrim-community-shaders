#ifndef __WATER_REFLECTION_CHAIN_HLSLI__
#define __WATER_REFLECTION_CHAIN_HLSLI__

// (53e) Water Reflection Chain (F11 > Water > Water Effects > Water Reflections), the water SSR pass's part. ISReflectionsRayTracing.hlsl
// only (not Water.hlsl: it includes WaterReflectionFog.hlsli, which therefore stays untouched; not Lighting).
// One chain, each layer only fills what the layers before it could not answer, blended only by confidence:
//   (1) ray-traced hit         - reserved for 53f (t118, kFlagRT; see the marked insertion point in ISReflectionsRayTracing.hlsl)
//   (2) screen tracer          - the existing SSRT tracer (WaterSSRTReflection) or the vanilla tracer (GetReflectionColor)
//   (3) cubemap march          - March() below: along the reflected ray through Dynamic Cubemaps' position cube
//   remainder (alpha < 1)      - Water.hlsl's cubemap fallback (Dynamic Cubemaps or the engine cubemap, chosen by parallax) through its
//                                existing lerp(cube, ssr, ssrFraction).
// out = sum(c_i w_i) / sum(w_i), alpha = sum(w_i), w_i = conf_i x prod_{j<i}(1 - conf_j) (Compose()).
// Includer contract: Common/Color.hlsli, Common/FrameBuffer.hlsli, Common/SharedData.hlsli, Common/WaterReflectionCapture.hlsli; with
// EXP_HEIGHT_FOG also Common/WaterReflectionFog.hlsli (the hits get the fog they have on screen, 52g's rule).
namespace WaterReflectionChain
{
	// Cubemap march: 16 exponential steps from 32 units to ~10,000 units (x 1.467 per step), then 4 bisections at the first crossing.
	static const uint kSteps = 16u;
	static const float kStart = 32.0;
	static const float kGrowth = 1.467;
	static const float kEnd = 10000.0;  // ~ kStart x kGrowth^15
	static const uint kBisections = 4u;
	static const uint kMaxCrossings = 2u;  // a crossing that fails the thickness test (the ray passed behind something): go on once more
	static const float kMinTolerance = 48.0;
	static const float kRelTolerance = 0.06;  // of the hit's distance from the capture eye (texel footprint 0.012 d + bisection 0.027 t)

	// Pixel-share readout (Diagnostics; bound only while the debug view and the chain are on): kLayers x kBuckets uints, fixed point
	// weight x kCounterScale, spread over buckets by the pixel's position in a 8 x 4 tile (no single hot address).
	RWByteAddressBuffer Counter : register(u1);
	static const uint kLayers = 8u;
	static const uint kBuckets = 32u;
	static const float kCounterScale = 1024.0;
	static const uint kLayerScreen = 0u;     // green: screen hit
	static const uint kLayerSky = 1u;        // cyan: sky hit (Sky Counts as a Hit)
	static const uint kLayerMarch = 2u;      // magenta: cubemap march
	static const uint kLayerDCCube = 3u;     // blue: Dynamic Cubemaps (the water's cubemap fallback)
	static const uint kLayerEngineCube = 4u; // purple: the engine cubemap (the water's cubemap fallback)
	static const uint kLayerNoWeight = 5u;   // grey: the Angle Fade leaves the slot nothing
	static const uint kLayerRT = 6u;         // orange: (53f) ray-traced hit
	static const uint kLayerTotal = 7u;      // water pixels

	struct Layer
	{
		float3 color;  // ColorTex units (as the screen tracer outputs)
		float conf;
	};

	/// The march hit's colour as it looks on screen (52g: GeometryQuery at the hit, camera origin, ISSAOComposite's constants), only where
	/// the screen tracer's hits are fogged too.
	float3 FogHit(float3 a_color, float3 a_hitWS, uint eyeIndex, float2 a_pixel, bool a_fog)
	{
		float3 color = a_color;
#if defined(EXP_HEIGHT_FOG)
		[branch] if (a_fog && (WaterReflectionFog::Flags() & WaterReflectionFog::kFlagFogValid))
		{
			const float distance = max(length(a_hitWS), 1.0);
			const WaterReflectionFog::Query q = WaterReflectionFog::GeometryQuery(a_hitWS / distance, distance, eyeIndex);
			const float4 fog = WaterReflectionFog::Evaluate(q, eyeIndex, a_pixel, 0.0, 0.0, 1.0);
			color = lerp(a_color, fog.rgb, fog.a);
		}
#endif
		return color;
	}

	/// How far a march sample is behind what the capture recorded in its direction: >= 0 behind (occluded), < 0 in front or no
	/// information (never captured, sky).
	float Behind(float3 a_S, float a_far, out WaterCapture::Texel a_texel)
	{
		const float dS = length(a_S);
		a_texel = WaterCapture::Fetch(a_S);
		const float dP = length(a_texel.P);
		return (a_texel.weight >= WaterCapture::kMinWeight && dP < a_far) ? dS - dP : -1.0;
	}

	/// (3) The cubemap march. a_Wc = the water point, camera-relative world; a_R = the reflected direction (world, unit). Returns the
	/// hit's raw capture colour (ColorTex units, fogged as on screen) and its confidence; conf 0 = nothing found.
	Layer March(float3 a_Wc, float3 a_R, uint eyeIndex, float2 a_pixel, bool a_fog)
	{
		Layer result;
		result.color = 0.0;
		result.conf = 0.0;
		const float3 captureOffset = WaterCapture::Params[0].CaptureOffset.xyz;
		const float3 origin = a_Wc + captureOffset;  // relative to the capture eye
		const float far = 0.5 * WaterCapture::FarDistance();  // beyond: sky
		float tPrev = 0.0;
		float behindPrev = -1.0;  // the water point is visible: in front of what the capture saw behind it
		float t = kStart;
		uint crossings = 0u;
		[loop] for (uint i = 0u; i < kSteps; ++i)
		{
			WaterCapture::Texel texel;
			const float behind = Behind(origin + t * a_R, far, texel);
			[branch] if (behind >= 0.0 && behindPrev < 0.0)
			{
				// Crossed the recorded surface between tPrev and t: bisect.
				float lo = tPrev;
				float hi = t;
				float behindHi = behind;
				WaterCapture::Texel texelHi = texel;
				[loop] for (uint b = 0u; b < kBisections; ++b)
				{
					const float mid = 0.5 * (lo + hi);
					WaterCapture::Texel texelMid;
					const float behindMid = Behind(origin + mid * a_R, far, texelMid);
					[flatten] if (behindMid >= 0.0)
					{
						hi = mid;
						behindHi = behindMid;
						texelHi = texelMid;
					}
					else
						lo = mid;
				}
				const float tolerance = max(kMinTolerance, kRelTolerance * length(origin + hi * a_R));
				[branch] if (behindHi < tolerance)
				{
					const float3 hitWS = texelHi.P - captureOffset;  // camera-relative
					const float3 color = Color::IrradianceToGamma(max(texelHi.color, 0.0));
					result.color = FogHit(color, hitWS, eyeIndex, a_pixel, a_fog);
					// Barely converged texels and the end of the march fade in, so neither shows as an edge.
					result.conf = smoothstep(WaterCapture::kMinWeight, 0.5, texelHi.weight) * (1.0 - smoothstep(0.6 * kEnd, kEnd, hi));
					break;
				}
				if (++crossings >= kMaxCrossings)
					break;
			}
			behindPrev = behind;
			tPrev = t;
			t *= kGrowth;
		}
		return result;
	}

	/// The chain's composition over (2) and (3): w2 = c2, w3 = c3 (1 - c2); colour = sum(c w) / sum(w) (in linear irradiance, as Water.hlsl
	/// blends the slot), alpha = sum(w) <= 1, w3 <= c3, w2 <= c2.
	/// (53f) Layer (1) enters here first: w1 = c1, and w2, w3 are multiplied by (1 - c1).
	float4 Compose(Layer a_screen, Layer a_march, out float a_w2, out float a_w3)
	{
		a_w2 = saturate(a_screen.conf);
		a_w3 = saturate(a_march.conf) * (1.0 - a_w2);
		const float alpha = a_w2 + a_w3;
		float3 color = 0.0;
		[branch] if (alpha > 0.0)
			color = Color::IrradianceToGamma((Color::IrradianceToLinear(max(a_screen.color, 0.0)) * a_w2 + Color::IrradianceToLinear(max(a_march.color, 0.0)) * a_w3) / alpha);
		return float4(color, alpha);
	}

	/// (53f) With layer (1), the ray-traced hit: RT first (default) w1 = c1, w2 = c2 (1 - w1), w3 = c3 (1 - w1 - w2); "Screen First" w2 = c2,
	/// w1 = c1 (1 - w2), w3 = c3 (1 - w1 - w2). Colour = sum(c w) / sum(w) in linear irradiance, alpha = sum(w) <= 1.
	float4 Compose3(Layer a_rt, Layer a_screen, Layer a_march, bool a_screenFirst, out float a_w1, out float a_w2, out float a_w3)
	{
		const float c1 = saturate(a_rt.conf);
		const float c2 = saturate(a_screen.conf);
		[flatten] if (a_screenFirst)
		{
			a_w2 = c2;
			a_w1 = c1 * (1.0 - a_w2);
		}
		else
		{
			a_w1 = c1;
			a_w2 = c2 * (1.0 - a_w1);
		}
		a_w3 = saturate(a_march.conf) * saturate(1.0 - a_w1 - a_w2);
		const float alpha = a_w1 + a_w2 + a_w3;
		float3 color = 0.0;
		[branch] if (alpha > 0.0)
			color = Color::IrradianceToGamma((Color::IrradianceToLinear(max(a_rt.color, 0.0)) * a_w1 + Color::IrradianceToLinear(max(a_screen.color, 0.0)) * a_w2 +
												 Color::IrradianceToLinear(max(a_march.color, 0.0)) * a_w3) /
											 alpha);
		return float4(color, alpha);
	}

	void CountLayer(uint a_layer, uint a_bucket, float a_weight)
	{
		const uint v = (uint)(saturate(a_weight) * kCounterScale + 0.5);
		[branch] if (v > 0u)
			Counter.InterlockedAdd((a_layer * kBuckets + a_bucket) * 4u, v);
	}

	/// The pixel-share readout: what Water.hlsl will show at this pixel, by layer. a_fade = the Angle Fade's weight (flat water);
	/// a_engineWeight = the engine cubemap's share of the water's cubemap fallback (the same rule Water.hlsl uses).
	void Count(uint2 a_pixel, float a_wScreen, float a_wSky, float a_wMarch, float a_fade, float a_engineWeight)
	{
		const uint bucket = (a_pixel.x & 7u) | ((a_pixel.y & 3u) << 3);
		CountLayer(kLayerTotal, bucket, 1.0);
		[branch] if (!(a_fade > 0.0))
		{
			CountLayer(kLayerNoWeight, bucket, 1.0);
			return;
		}
		CountLayer(kLayerScreen, bucket, a_wScreen * a_fade);
		CountLayer(kLayerSky, bucket, a_wSky * a_fade);
		CountLayer(kLayerMarch, bucket, a_wMarch * a_fade);
		const float remainder = saturate(1.0 - (a_wScreen + a_wSky + a_wMarch) * a_fade);
		CountLayer(kLayerDCCube, bucket, remainder * (1.0 - a_engineWeight));
		CountLayer(kLayerEngineCube, bucket, remainder * a_engineWeight);
	}

	/// (53f) The readout with layer (1): its weight a_wRT counted as kLayerRT and taken out of the cubemap remainder.
	void CountRT(uint2 a_pixel, float a_wRT, float a_wScreen, float a_wSky, float a_wMarch, float a_fade, float a_engineWeight)
	{
		const uint bucket = (a_pixel.x & 7u) | ((a_pixel.y & 3u) << 3);
		CountLayer(kLayerTotal, bucket, 1.0);
		[branch] if (!(a_fade > 0.0))
		{
			CountLayer(kLayerNoWeight, bucket, 1.0);
			return;
		}
		CountLayer(kLayerRT, bucket, a_wRT * a_fade);
		CountLayer(kLayerScreen, bucket, a_wScreen * a_fade);
		CountLayer(kLayerSky, bucket, a_wSky * a_fade);
		CountLayer(kLayerMarch, bucket, a_wMarch * a_fade);
		const float remainder = saturate(1.0 - (a_wRT + a_wScreen + a_wSky + a_wMarch) * a_fade);
		CountLayer(kLayerDCCube, bucket, remainder * (1.0 - a_engineWeight));
		CountLayer(kLayerEngineCube, bucket, remainder * a_engineWeight);
	}
}

#endif
