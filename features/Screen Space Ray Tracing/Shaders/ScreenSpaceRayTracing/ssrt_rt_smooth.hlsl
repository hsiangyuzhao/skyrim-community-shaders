// (53h) "RT Smoothing" (F11 > Ray Tracing > Reflections): the land Gap Fill's RT colour, smoothed before the SSRT specular ray march reads it.
// Compiled with the SSRT_RT_REFLECT permutation's defines (ScreenSpaceRayTracing::RTGapFillDefines) + SSRT_RT_SMOOTH = 1 (pass A) or 2
// (pass B); dispatched right before the march with exactly the march's bindings (t0-t18, b1, s0) plus its own (t19-t22, u3 / u4).
//
// Pass A (spatial, this frame's rays only): every band pixel takes SSRT_RTGather's resolve - up to 9 of this frame's traced rays from its
// 3x3 (and, on the one-ray-per-2x2 lattice, the 5x5 ring: the stride-2 grid taps), each reused from this pixel's own surface point, with
// the Firefly Clamp (each ray at most 4x the mean of the others, or 4x what this pixel showed last frame if that is brighter: a real bright
// reflection that comes back every frame keeps its light, a lone speck does not); mirrors that traced keep their own ray (as 53g).
// Output u3 RGBA16F (rgb the RT colour as SSRT_RTFill gives it, a its weight), u4 R32_UINT (f16 mean hit distance | unorm16 the normalised
// hit distance REBLUR would get: lerp(1, NormHitDist(mean), share of the rays that hit)).
// Pass B (temporal, after the spatial pass - the rule-3 pattern): this pixel's pass-A result, the previous frame's pass-B result reprojected
// by the motion vector (nearest texel), accepted only where its view depth (5 % + 4 units) and world normal (dot > 0.9) match this frame's
// surface, clamped to this frame's pass-A neighbourhood (YCoCg mean +- 1.25 sigma over the 3x3 at stride 2: neighbours that share fewer
// rays, so sigma is not underestimated), blended with 1 / N, N <= Nmax = 1 + 7 x smoothstep(0.1, 0.25, roughness): rough surfaces about 8
// frames, below roughness 0.1 this frame alone (mirrors never smear). From roughness 0.1 the Firefly Clamp also limits this pixel's
// pass-A luminance to 4x max(its 8 neighbours' mean, its history). No NRD output is read anywhere. Output u3 RGBA16F (as pass A), u4
// R32G32_UINT (x: as pass A's word; y: f16 view depth | 6 + 6 bit octahedral world normal << 16 | N << 28): the march's input (t19 / t20)
// and the next frame's history (t21 / t22).
#if !defined(SSRT_RT_SMOOTH)
#	define SSRT_RT_SMOOTH 1
#endif
#include "ScreenSpaceRayTracing/ssrt_raymarch.hlsl"
#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"
#endif

#if SSRT_RT_FILL
RWTexture2D<float4> RTSmoothOutColor : register(u3);
Texture2D<float4> RTHistoryColor : register(t21);  // the previous frame's pass B (valid with kRTResolveHistory)
Texture2D<uint2> RTHistoryAux : register(t22);
#	if SSRT_RT_SMOOTH == 1
RWTexture2D<uint> RTSmoothOutAux : register(u4);
#	else
RWTexture2D<uint2> RTSmoothOutAux : register(u4);
#	endif

struct RTSmoothPixel
{
	float depth;
	float3 positionWS;
	float3 normalWS;
	float roughness;     // clamped as the march (0.02 .. 1)
	float rawRoughness;  // as REBLUR's front end gets it
	uint eye;
	float2 uv;
	bool valid;          // a surface the march may fill (not sky, within Specular Max Roughness)
};

RTSmoothPixel RTSmoothSurface(uint2 a_p, uint2 a_screenSize)
{
	RTSmoothPixel s;
	s.depth = DepthTexture[a_p].x;
	s.uv = (float2(a_p) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
	s.eye = Stereo::GetEyeIndexFromTexCoord(s.uv);
	float3 normalVS;
	GetNormalRoughness(a_p, normalVS, s.rawRoughness);
	s.roughness = clamp(s.rawRoughness, 0.02f, 1.0f);
	s.normalWS = normalize(mul(FrameBuffer::CameraViewInverse[s.eye], float4(normalVS, 0)).xyz);
	float4 positionWS = mul(FrameBuffer::CameraViewProjInverse[s.eye], float4(2 * float2(s.uv.x, -s.uv.y + 1) - 1, s.depth, 1));
	s.positionWS = positionWS.xyz / positionWS.w;
	s.valid = all(a_p < a_screenSize) && !SSRT_IS_FAR_PLANE(s.depth) && s.roughness <= SpecularMaxRoughness;
	return s;
}

uint RTSmoothPackAux(float a_distance, float a_normHit)
{
	return f32tof16(a_distance) | (uint(round(saturate(a_normHit) * 65535.0)) << 16);
}

// 6 + 6 bit octahedral world normal (enough for the dot > 0.9 history test).
uint RTSmoothOctEncode6(float3 n)
{
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	float2 e = n.xy;
	if (n.z < 0.0)
		e = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	const uint2 o = uint2(round(saturate(e * 0.5 + 0.5) * 63.0));
	return o.x | (o.y << 6);
}

// (A2) The decoder is Common/OctNormal.hlsli OctDecodeUnorm6 (one per storage format; included by ssrt_raymarch.hlsl).

// The previous frame's pass-B result at this surface point: reprojected by the motion vector (nearest texel), accepted only where its view
// depth and world normal match this frame's surface. False: no history (first frame at this size, disocclusion, off screen last frame).
bool RTSmoothHistory(RTSmoothPixel a_s, uint2 a_screenSize, out float4 o_color, out uint2 o_aux)
{
	o_color = 0.0;
	o_aux = 0u;
	bool valid = false;
	[branch] if ((RTResolve & kRTResolveHistory) && a_s.valid)
	{
		float2 prevUV;
		ReprojectHit(MotionVectorTexture, float3(a_s.uv, a_s.depth), a_s.eye, prevUV);
		const int2 hp = int2(floor(prevUV * FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy));
		[branch] if (all(hp >= 0) && all(hp < int2(a_screenSize)))
		{
			o_aux = RTHistoryAux[hp];
			const float viewZ = SSRT_NRDViewZ(a_s.depth);
			const float historyN = float(o_aux.y >> 28);
			const float historyZ = f16tof32(o_aux.y & 0xFFFFu);
			const float3 historyNormal = OctDecodeUnorm6((o_aux.y >> 16) & 0xFFFu);
#if defined(HR_ONE_RULE)
			valid = HR_Accept(historyN >= 1.0, historyZ - min(viewZ, 65000.0), HR_Tolerance(viewZ, 0.0, kHRSsrt), historyNormal, a_s.normalWS, kHRSsrt);
#else
			valid = historyN >= 1.0 && abs(historyZ - min(viewZ, 65000.0)) <= 0.05 * viewZ + 4.0 && dot(historyNormal, a_s.normalWS) > 0.9;
#endif
			[branch] if (valid)
				o_color = RTHistoryColor[hp];
		}
	}
	return valid;
}

#	if SSRT_RT_SMOOTH == 1
[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	const uint2 screen_size = uint2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy);
	const uint2 p = DTid.xy;
	[branch] if (any(p >= screen_size))
		return;
	const RTSmoothPixel s = RTSmoothSurface(p, screen_size);
	float4 result = 0.0;
	float distance = -1.0;
	float normHit = 1.0;
	// Past the RT weight's roughness ramp (Rough Fade End) every ray would get weight 0 here: nothing to gather.
	[branch] if (s.valid && s.roughness < RTRoughEnd)
	{
		const bool firefly = (RTResolve & kRTResolveFirefly) != 0u;
		const bool selfTraced = (RTReflectHit[p] & (0x80u | kRTRecordWater)) == 0x80u;
		float envLum = -1.0;
		float historyLum = -1.0;
		[branch] if (firefly)
		{
			const float3 V = -normalize(s.positionWS);
			envLum = Color::RGBToLuminance(SSRT_RTEnvColor(reflect(-V, s.normalWS), true));
			float4 history;
			uint2 historyAux;
			[branch] if (RTSmoothHistory(s, screen_size, history, historyAux))
				historyLum = Color::RGBToLuminance(max(history.rgb, 0.0));
		}
		float3 color;
		uint use;
		float share;
		float weight;
		[branch] if (!(RTResolve & kRTResolveOn) || (selfTraced && s.roughness < 0.15))
		{
			// As 53g: a mirror that traced keeps its own ray (deterministic), never clamped; with Band Resolve off a rough pixel's own ray
			// is alone: 4x max(the cubemap, its history).
			weight = SSRT_RTFill(p, s.positionWS, s.normalWS, s.roughness, screen_size, s.eye, color, use, distance);
			share = distance > 0.0 ? 1.0 : 0.0;
			const float L = Color::RGBToLuminance(color);
			const float limit = kRTFireflyRatio * max(max(envLum, 1e-4), historyLum);
			[flatten] if (firefly && s.roughness >= 0.15 && L > limit)
				color *= limit / L;
		}
		else
		{
			weight = SSRT_RTGather(p, s.positionWS, s.normalWS, s.roughness, screen_size, s.eye, true, firefly, envLum, historyLum, color, use, distance, share);
		}
		result = float4(color, weight);
		normHit = lerp(1.0, distance > 0.0 ? REBLUR_FrontEnd_GetNormHitDist(distance, SSRT_NRDViewZ(s.depth), SSRT_NRDHitDistParams(), s.rawRoughness) : 1.0, share);
		// (U1-3) A pixel without an answer (record 0x40): filled by the gather from its surface (its marks), or no RT colour. Counted here, where
		// RT Smoothing decides (the march reads pass B's result and does not count again).
		[branch] if (SSRT_RTNoAnswer(p))
			SSRT_RTNaCount(weight > 0.0);
	}
	RTSmoothOutColor[p] = result;
	RTSmoothOutAux[p] = RTSmoothPackAux(distance, normHit);
}
#	else
[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	const uint2 screen_size = uint2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy);
	const uint2 p = DTid.xy;
	[branch] if (any(p >= screen_size))
		return;
	const RTSmoothPixel s = RTSmoothSurface(p, screen_size);
	const float4 current = RTSmoothColor[p];
	const uint currentAux = RTSmoothAux[p].x;
	float4 result = current;
	float distance = f16tof32(currentAux & 0xFFFFu);
	float normHit = float(currentAux >> 16) / 65535.0;
	float N = 1.0;
	const float viewZ = SSRT_NRDViewZ(s.depth);
	[branch] if (s.valid)
	{
		// This frame's pass-A neighbourhood (pixels with an RT weight): the clamp box (3x3 at stride 2), the weight range and the 8 direct
		// neighbours' mean luminance (firefly reference).
		const int2 maxQ = int2(screen_size) - 1;
		float3 m1 = 0.0, m2 = 0.0;
		float n = 0.0, lumOthers = 0.0, nOthers = 0.0, wMin = 1.0, wMax = 0.0;
		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				const int2 qa = clamp(int2(p) + int2(dx, dy), int2(0, 0), maxQ), qb = clamp(int2(p) + 2 * int2(dx, dy), int2(0, 0), maxQ);
				const float4 a = RTSmoothColor[qa];
				const float4 b = RTSmoothColor[qb];
				// (U1-3) A pixel without an answer holds a filled value: never a sample of its neighbours' clamp box, weight range or reference.
				const bool naA = SSRT_RTNoAnswer(uint2(qa)), naB = SSRT_RTNoAnswer(uint2(qb));
				wMin = naA ? wMin : min(wMin, a.a);
				wMax = naA ? wMax : max(wMax, a.a);
				[branch] if (b.a > 1e-3 && !naB)
				{
					const float3 y = Color::RGBToYCoCg(b.rgb);
					m1 += y;
					m2 += y * y;
					n += 1.0;
				}
				[flatten] if ((dx != 0 || dy != 0) && a.a > 1e-3 && !naA)
				{
					lumOthers += Color::RGBToLuminance(a.rgb);
					nOthers += 1.0;
				}
			}
		}
		float4 history;
		uint2 historyAux;
		const bool historyValid = RTSmoothHistory(s, screen_size, history, historyAux);
		float3 color = current.rgb;
		// (mirrors below roughness 0.1: a lone bright point there is a real reflected lamp, kept)
		[branch] if ((RTResolve & kRTResolveFirefly) && nOthers >= 2.0 && s.roughness >= 0.1)
		{
			const float L = Color::RGBToLuminance(color);
			const float limit = kRTFireflyRatio * max(max(lumOthers / nOthers, 1e-4), historyValid ? Color::RGBToLuminance(max(history.rgb, 0.0)) : 0.0);
			[flatten] if (L > limit)
				color *= limit / L;
		}
		result.rgb = color;
		const float nMax = 1.0 + 7.0 * smoothstep(0.1, 0.25, s.roughness);
		[branch] if (historyValid && nMax > 1.001 && n >= 1.0)
		{
			const float3 mean = m1 / n;
			const float3 sigma = sqrt(max(m2 / n - mean * mean, 0.0));
			history.rgb = max(Color::YCoCgToRGB(clamp(Color::RGBToYCoCg(history.rgb), mean - 1.25 * sigma, mean + 1.25 * sigma)), 0.0);
			N = min(float(historyAux.y >> 28) + 1.0, nMax);
			const float alpha = 1.0 / N;
			result.rgb = lerp(history.rgb, color, alpha);
			result.a = lerp(clamp(history.a, wMin, wMax), current.a, alpha);
			const float historyDistance = f16tof32(historyAux.x & 0xFFFFu);
			distance = (historyDistance > 0.0 && distance > 0.0) ? lerp(historyDistance, distance, alpha) : distance;
			normHit = lerp(float(historyAux.x >> 16) / 65535.0, normHit, alpha);
		}
	}
	RTSmoothOutColor[p] = result;
	// (U1-3) A pixel without an answer (a filled value) starts no history: N 0 (RTSmoothHistory takes N >= 1 only).
	RTSmoothOutAux[p] = uint2(RTSmoothPackAux(distance, normHit), f32tof16(min(viewZ, 65000.0)) | (RTSmoothOctEncode6(s.normalWS) << 16) |
	                                                                (uint((s.valid && !SSRT_RTNoAnswer(p)) ? N : 0.0) << 28));
}
#	endif
#else
// Without Dynamic Cubemaps / SSRT_RT_REFLECT there is nothing to smooth (C++ never dispatches it then).
[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {}
#endif
