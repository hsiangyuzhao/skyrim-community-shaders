// (53h) "RT Smoothing" (F11 > Ray Tracing > Reflections): the land Gap Fill's RT colour, smoothed before the SSRT specular ray march reads it.
// Compiled with the SSRT_RT_REFLECT permutation's defines (ScreenSpaceRayTracing::RTGapFillDefines) + SSRT_RT_SMOOTH = 1 (pass A) or 2
// (pass B); dispatched right before the march with exactly the march's bindings (t0-t18, b1, s0) plus its own (t19-t22, u3 / u4).
//
// Pass A (spatial, this frame's rays only): every band pixel takes SSRT_RTGather's resolve - up to 9 of this frame's traced rays from its
// 3x3 (and, on the one-ray-per-2x2 lattice, the 5x5 ring: the stride-2 grid taps), each reused from this pixel's own surface point, with
// the Firefly Clamp and the luminance-weighted average; mirrors that traced keep their own ray (as 53g). Output u3 RGBA16F (rgb the RT colour
// as SSRT_RTFill gives it, a its weight), u4 R32_UINT (f16 mean hit distance | unorm16 the normalised hit distance REBLUR would get:
// lerp(1, NormHitDist(mean), share of the rays that hit)).
// Pass B (temporal, after the spatial pass - the rule-3 pattern): this pixel's pass-A result, the previous frame's pass-B result reprojected
// by the motion vector (nearest texel), accepted only where its view depth (5 % + 4 units) and world normal (dot > 0.9) match this frame's
// surface, clamped to this frame's pass-A 3x3 neighbourhood (YCoCg mean +- 1.25 sigma), blended with 1 / N, N <= Nmax = 1 + 7 x
// smoothstep(0.1, 0.25, roughness): rough surfaces about 8 frames, below roughness 0.1 this frame alone (mirrors never smear). The Firefly
// Clamp also limits this pixel's pass-A luminance to 4x its neighbours' mean. No NRD output is read anywhere. Output u3 RGBA16F (as pass A),
// u4 R32G32_UINT (x: as pass A's word; y: f16 view depth | 6 + 6 bit octahedral world normal << 16 | N << 28): the march's input (t19 /
// t20) and the next frame's history (t21 / t22).
#if !defined(SSRT_RT_SMOOTH)
#	define SSRT_RT_SMOOTH 1
#endif
#include "ScreenSpaceRayTracing/ssrt_raymarch.hlsl"

#if SSRT_RT_FILL
RWTexture2D<float4> RTSmoothOutColor : register(u3);
#	if SSRT_RT_SMOOTH == 1
RWTexture2D<uint> RTSmoothOutAux : register(u4);
#	else
Texture2D<float4> RTHistoryColor : register(t21);
Texture2D<uint2> RTHistoryAux : register(t22);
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
	[branch] if (s.valid)
	{
		const bool firefly = (RTResolve & kRTResolveFirefly) != 0u;
		const bool selfTraced = (RTReflectHit[p] & (0x80u | kRTRecordWater)) == 0x80u;
		float envLum = -1.0;
		[branch] if (firefly)
		{
			const float3 V = -normalize(s.positionWS);
			envLum = Color::RGBToLuminance(SSRT_RTEnvColor(reflect(-V, s.normalWS), true));
		}
		float3 color;
		uint use;
		float share;
		float weight;
		[branch] if (!(RTResolve & kRTResolveOn) || (selfTraced && s.roughness < 0.15))
		{
			// As 53g: a mirror that traced keeps its own ray (deterministic); clamped (alone: 4x the cubemap) only from roughness 0.1.
			weight = SSRT_RTFill(p, s.positionWS, s.normalWS, s.roughness, screen_size, s.eye, color, use, distance);
			share = distance > 0.0 ? 1.0 : 0.0;
			const float L = Color::RGBToLuminance(color);
			const float limit = kRTFireflyRatio * max(envLum, 1e-4);
			[flatten] if (firefly && s.roughness >= 0.1 && L > limit)
				color *= limit / L;
		}
		else
		{
			weight = SSRT_RTGather(p, s.positionWS, s.normalWS, s.roughness, screen_size, s.eye, true, firefly, envLum, color, use, distance, share);
		}
		result = float4(color, weight);
		normHit = lerp(1.0, distance > 0.0 ? REBLUR_FrontEnd_GetNormHitDist(distance, SSRT_NRDViewZ(s.depth), SSRT_NRDHitDistParams(), s.rawRoughness) : 1.0, share);
	}
	RTSmoothOutColor[p] = result;
	RTSmoothOutAux[p] = RTSmoothPackAux(distance, normHit);
}
#	else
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

float3 RTSmoothOctDecode6(uint w)
{
	const float2 e = float2(w & 63u, (w >> 6) & 63u) / 63.0 * 2.0 - 1.0;
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	const float t = saturate(-n.z);
	n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
	return normalize(n);
}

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
		// This frame's pass-A neighbourhood (pixels with an RT weight): the clamp box, the weight range, the others' mean luminance.
		const int2 maxQ = int2(screen_size) - 1;
		float3 m1 = 0.0, m2 = 0.0;
		float n = 0.0, lumOthers = 0.0, nOthers = 0.0, wMin = 1.0, wMax = 0.0;
		[unroll] for (int dy = -1; dy <= 1; ++dy)
		{
			[unroll] for (int dx = -1; dx <= 1; ++dx)
			{
				const int2 q = clamp(int2(p) + int2(dx, dy), int2(0, 0), maxQ);
				const float4 a = RTSmoothColor[q];
				wMin = min(wMin, a.a);
				wMax = max(wMax, a.a);
				[branch] if (a.a > 1e-3)
				{
					const float3 y = Color::RGBToYCoCg(a.rgb);
					m1 += y;
					m2 += y * y;
					n += 1.0;
					[flatten] if (dx != 0 || dy != 0)
					{
						lumOthers += Color::RGBToLuminance(a.rgb);
						nOthers += 1.0;
					}
				}
			}
		}
		float3 color = current.rgb;
		[branch] if ((RTResolve & kRTResolveFirefly) && nOthers >= 2.0)
		{
			const float L = Color::RGBToLuminance(color);
			const float limit = kRTFireflyRatio * max(lumOthers / nOthers, 1e-4);
			[flatten] if (L > limit)
				color *= limit / L;
		}
		result.rgb = color;
		const float nMax = 1.0 + 7.0 * smoothstep(0.1, 0.25, s.roughness);
		[branch] if ((RTResolve & kRTResolveHistory) && nMax > 1.001 && n >= 1.0)
		{
			float2 prevUV;
			ReprojectHit(MotionVectorTexture, float3(s.uv, s.depth), s.eye, prevUV);
			const int2 hp = int2(floor(prevUV * FrameBuffer::DynamicResolutionParams1.xy * SharedData::BufferDim.xy));
			[branch] if (all(hp >= 0) && all(hp < int2(screen_size)))
			{
				const uint2 historyAux = RTHistoryAux[hp];
				const float historyN = float(historyAux.y >> 28);
				const float historyZ = f16tof32(historyAux.y & 0xFFFFu);
				const float3 historyNormal = RTSmoothOctDecode6((historyAux.y >> 16) & 0xFFFu);
				const bool sameSurface = historyN >= 1.0 && abs(historyZ - min(viewZ, 65000.0)) <= 0.05 * viewZ + 4.0 && dot(historyNormal, s.normalWS) > 0.9;
				[branch] if (sameSurface)
				{
					float4 history = RTHistoryColor[hp];
					const float3 mean = m1 / n;
					const float3 sigma = sqrt(max(m2 / n - mean * mean, 0.0));
					history.rgb = max(Color::YCoCgToRGB(clamp(Color::RGBToYCoCg(history.rgb), mean - 1.25 * sigma, mean + 1.25 * sigma)), 0.0);
					N = min(historyN + 1.0, nMax);
					const float alpha = 1.0 / N;
					result.rgb = lerp(history.rgb, color, alpha);
					result.a = lerp(clamp(history.a, wMin, wMax), current.a, alpha);
					const float historyDistance = f16tof32(historyAux.x & 0xFFFFu);
					distance = (historyDistance > 0.0 && distance > 0.0) ? lerp(historyDistance, distance, alpha) : distance;
					normHit = lerp(float(historyAux.x >> 16) / 65535.0, normHit, alpha);
				}
			}
		}
	}
	RTSmoothOutColor[p] = result;
	RTSmoothOutAux[p] = uint2(RTSmoothPackAux(distance, normHit), f32tof16(min(viewZ, 65000.0)) | (RTSmoothOctEncode6(s.normalWS) << 16) | (uint(s.valid ? N : 0.0) << 28));
}
#	endif
#else
// Without Dynamic Cubemaps / SSRT_RT_REFLECT there is nothing to smooth (C++ never dispatches it then).
[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {}
#endif
