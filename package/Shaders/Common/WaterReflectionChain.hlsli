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
	static const uint kLayers = 14u;  // (53j) 8 -> 13: the ray-traced layer's own answer (kLayerRTScreen .. kLayerRTNoColour); (53p) 14: + remembered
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
	// (53j) What the ray-traced layer itself answered per water pixel (before the chain's blending; the readout's "RT water" line):
	static const uint kLayerRTScreen = 8u;    // a hit coloured from the screen (yellow)
	static const uint kLayerRTMaterial = 9u;  // a hit with its material colour (orange)
	static const uint kLayerRTNoRay = 10u;    // no water ray near this pixel
	static const uint kLayerRTMiss = 11u;     // the ray found nothing (sky, or past its range)
	static const uint kLayerRTNoColour = 12u; // a hit without a usable colour (hidden on screen and no material colour)
	static const uint kLayerRTRemembered = 13u; // (53p) a hit with the remembered screen colour (pink; the clean path)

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

	// ---- (53h) "Cubemap March: Clean Edges" (WaterCapture flag kFlagMarchClean) ------------------------------------------------------
	// 53e's march decided per 128^2 capture texel, hit or miss (a binary < tolerance test), and took that one texel's colour: blocky
	// reflections that flip as the camera or the ripples move. Worse, the capture's position of a texel on a silhouette is a single
	// bilinear depth sample (UpdateCubemapCS): half tree, half sky gives a point floating behind the tree (or, lerped over captures with
	// sky, a texel whose position says "geometry" while its colour is mostly sky) - the dark tree blocks on the sky's reflection and the
	// white sky blobs on dark water. The clean march:
	//  - hit quality: 1 - smoothstep(0.5, 1, behind / tolerance) after the bisection (no binary edge);
	//  - the texel must be what it claims: its geometry share (position w / raw a: the share of captures that saw geometry within 10240
	//    units there) smoothstep(0.7, 0.95), its convergence smoothstep(0.3, 0.75, raw a) (after a loading screen half-captured texels fade);
	//  - silhouette rejection: against its 3x3 neighbours on the face: a texel farther than its nearest geometry neighbour (x 1.15 .. 1.5)
	//    next to sky / never-captured texels is a mixed depth (a point floating behind the silhouette): confidence -> 0; with no such
	//    neighbour the same depth jump only halves it (a real step, e.g. a trunk in front of a cliff);
	//  - colour: bilinear over the 2x2 texels around the hit direction, each weighted by its geometry share (sky colour does not bleed in);
	//  - a weak hit (confidence < 0.05) does not end the march (the ray goes on, as past a thickness failure);
	//  - (53h) with the ray-traced layer active, the march only answers where RT had none: an RT miss (sky) is an answer (no march); an RT hit
	//    without a material colour lets the march colour it only where the march finds the same point (8 % + 64 units).
	static const uint kFlagMarchClean = 128u;

	struct CleanTexel
	{
		float3 P;
		float3 color;
		float weight;  // raw.a
		float geo;     // position w / raw a: the share of captures that saw geometry (within 10240 units) here
		bool info;     // captured and not sky
	};

	CleanTexel LoadClean(int4 a_c, float a_far)
	{
		const float4 pos = WaterCapture::Position.Load(a_c);
		const float4 raw = WaterCapture::Raw.Load(a_c);
		const float inv = raw.a > 1e-3 ? rcp(raw.a) : 0.0;
		CleanTexel t;
		t.P = pos.xyz * (1000.0 * inv);
		t.color = raw.rgb * inv;
		t.weight = raw.a;
		t.geo = saturate(pos.w * inv);
		t.info = raw.a >= WaterCapture::kMinWeight && length(t.P) < a_far;
		return t;
	}

	/// The face and the continuous texel coordinate of direction a_d (WaterCapture::TexelOf before rounding).
	uint FaceCoord(float3 a_d, uint a_size, out float2 o_xy)
	{
		const float3 a = abs(a_d);
		uint face;
		float2 sc;
		float ma;
		[flatten] if (a.x >= a.y && a.x >= a.z)
		{
			face = a_d.x > 0.0 ? 0u : 1u;
			ma = a.x;
			sc = float2(a_d.x > 0.0 ? -a_d.z : a_d.z, -a_d.y);
		}
		else if (a.y >= a.z)
		{
			face = a_d.y > 0.0 ? 2u : 3u;
			ma = a.y;
			sc = float2(a_d.x, a_d.y > 0.0 ? a_d.z : -a_d.z);
		}
		else
		{
			face = a_d.z > 0.0 ? 4u : 5u;
			ma = a.z;
			sc = float2(a_d.z > 0.0 ? a_d.x : -a_d.x, -a_d.y);
		}
		o_xy = (0.5 * sc / max(ma, 1e-20) + 0.5) * (float)a_size;
		return face;
	}

	/// How much the hit texel a_c can be trusted (geometry share x convergence x silhouette test against its 3x3 neighbours).
	float CleanTrust(int4 a_c, CleanTexel a_hit, float a_far)
	{
		const int size = (int)WaterCapture::Params[0].CubeSize;
		const float dHit = length(a_hit.P);
		float dMin = dHit;
		uint sky = 0u, geometry = 0u;
		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				[branch] if (dx != 0 || dy != 0)
				{
					const int4 c = int4(clamp(a_c.xy + int2(dx, dy), 0, size - 1), a_c.z, 0);
					const CleanTexel n = LoadClean(c, a_far);
					[flatten] if (n.info && n.geo > 0.5)
					{
						dMin = min(dMin, length(n.P));
						++geometry;
					}
					else
						++sky;
				}
			}
		}
		const float jump = smoothstep(1.15, 1.5, dHit / max(dMin, 1.0));
		const float silhouette = 1.0 - jump * (sky > 0u ? 1.0 : 0.5);
		const float isolated = smoothstep(0.0, 3.0, (float)geometry);  // a lone texel among sky: a speck, not an object
		return smoothstep(0.7, 0.95, a_hit.geo) * smoothstep(0.3, 0.75, a_hit.weight) * silhouette * isolated;
	}

	/// The colour at direction a_d: bilinear over the 2x2 texels, each weighted by its geometry share (and capture weight); w = the bilinear
	/// coverage of texels that show the hit's surface (geometry within 20 % of the hit's distance): it falls to 0.5 exactly where the nearest
	/// texel turns into sky, so (coverage - 0.5) x 2 takes the edge to 0 without a step (the outline eroded by half a texel, soft).
	float4 CleanSample(float3 a_d, CleanTexel a_hit, float a_far)
	{
		const int size = (int)WaterCapture::Params[0].CubeSize;
		float2 xy;
		const uint face = FaceCoord(a_d, (uint)size, xy);
		// texel i shows st = i / size: the continuous index is xy itself; bilinear between floor and floor + 1.
		const float2 base = floor(xy);
		const float2 f = xy - base;
		const float dHit = length(a_hit.P);
		float3 sum = 0.0;
		float total = 0.0, coverage = 0.0;
		[unroll] for (int k = 0; k < 4; ++k)
		{
			const int2 o = int2(k & 1, k >> 1);
			const int4 c = int4(clamp(int2(base) + o, 0, size - 1), (int)face, 0);
			const CleanTexel t = LoadClean(c, a_far);
			const float bilinear = (o.x ? f.x : 1.0 - f.x) * (o.y ? f.y : 1.0 - f.y);
			const float w = bilinear * (t.info ? t.geo : 0.0) * saturate(t.weight);
			sum += w * max(t.color, 0.0);
			total += w;
			coverage += (t.info && abs(length(t.P) - dHit) <= 0.2 * dHit) ? bilinear * t.geo : 0.0;
		}
		return float4(total > 1e-4 ? sum / total : max(a_hit.color, 0.0), coverage);
	}

	/// (53h) The clean march. a_rtDistance: the ray-traced layer's answer for this pixel (-1 none, 0 a miss = sky, > 0 its hit distance).
	Layer MarchClean(float3 a_Wc, float3 a_R, uint eyeIndex, float2 a_pixel, bool a_fog, float a_rtDistance)
	{
		Layer result;
		result.color = 0.0;
		result.conf = 0.0;
		const float3 captureOffset = WaterCapture::Params[0].CaptureOffset.xyz;
		const float3 origin = a_Wc + captureOffset;
		const float far = 0.5 * WaterCapture::FarDistance();
		float tPrev = 0.0;
		float behindPrev = -1.0;
		float t = kStart;
		uint crossings = 0u;
		// RT saw sky in this direction (a_rtDistance 0): nothing for the march to find, no step runs.
		const uint steps = a_rtDistance == 0.0 ? 0u : kSteps;
		[loop] for (uint i = 0u; i < steps; ++i)
		{
			WaterCapture::Texel texel;
			const float behind = Behind(origin + t * a_R, far, texel);
			[branch] if (behind >= 0.0 && behindPrev < 0.0)
			{
				float lo = tPrev;
				float hi = t;
				float behindHi = behind;
				[loop] for (uint b = 0u; b < kBisections; ++b)
				{
					const float mid = 0.5 * (lo + hi);
					WaterCapture::Texel texelMid;
					const float behindMid = Behind(origin + mid * a_R, far, texelMid);
					[flatten] if (behindMid >= 0.0)
					{
						hi = mid;
						behindHi = behindMid;
					}
					else
						lo = mid;
				}
				const float3 S = origin + hi * a_R;
				const float tolerance = max(kMinTolerance, kRelTolerance * length(S));
				const float quality = 1.0 - smoothstep(0.5 * tolerance, tolerance, behindHi);
				const int4 c = WaterCapture::TexelOf(S, WaterCapture::Params[0].CubeSize);
				const CleanTexel hit = LoadClean(c, far);
				float conf = quality * (hit.info ? CleanTrust(c, hit, far) : 0.0) * (1.0 - smoothstep(0.6 * kEnd, kEnd, hi));
				const float3 hitWS = hit.P - captureOffset;  // camera-relative
				[branch] if (a_rtDistance > 0.0)
				{
					// RT hit this direction without a colour: the march may colour that very point only.
					const float3 rtHit = a_Wc + a_R * a_rtDistance;
					conf *= 1.0 - smoothstep(0.5, 1.0, length(hitWS - rtHit) / max(64.0, 0.08 * a_rtDistance));
				}
				float4 sampled = 0.0;
				[branch] if (conf > 0.0)
				{
					sampled = CleanSample(S, hit, far);
					conf *= saturate(2.0 * sampled.w - 1.0);
				}
				[branch] if (conf >= 0.05)
				{
					const float3 color = Color::IrradianceToGamma(sampled.rgb);
					result.color = FogHit(color, hitWS, eyeIndex, a_pixel, a_fog);
					result.conf = conf;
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

	/// (53j) The ray-traced layer's own answer at this pixel (before the chain's blending): a_conf its confidence, a_onScreen the screen
	/// share of it, a_status WaterRT::kStatus* (0 no water ray, 1 a miss, 2 a hit).
	void CountRTAnswer(uint2 a_pixel, float a_conf, float a_onScreen, uint a_status, float a_remembered)
	{
		const uint bucket = (a_pixel.x & 7u) | ((a_pixel.y & 3u) << 3);
		const float c = saturate(a_conf);
		CountLayer(kLayerRTScreen, bucket, c * a_onScreen);
		CountLayer(kLayerRTRemembered, bucket, c * a_remembered);  // (53p)
		CountLayer(kLayerRTMaterial, bucket, c * saturate(1.0 - a_onScreen - a_remembered));
		CountLayer(kLayerRTNoRay, bucket, a_status == 0u ? 1.0 : 0.0);
		CountLayer(kLayerRTMiss, bucket, a_status == 1u ? 1.0 : 0.0);
		CountLayer(kLayerRTNoColour, bucket, a_status == 2u ? 1.0 - c : 0.0);
	}
}

#endif
