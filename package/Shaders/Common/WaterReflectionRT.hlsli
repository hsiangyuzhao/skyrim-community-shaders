#ifndef __WATER_REFLECTION_RT_HLSLI__
#define __WATER_REFLECTION_RT_HLSLI__

// (53f) Water Reflection Chain, layer (1): the ray-traced hit (F11 > Ray Tracing > Reflections > Water). ISReflectionsRayTracing.hlsl only
// (not Water.hlsl, not Lighting). Inputs, bound by WaterReflections::OnDraw for the engine's water SSR draw only while RT water reflections
// ran this frame (WaterCapture::kFlagRT; else nothing here is read):
//  t118 Ray Tracing's hit record (TraceReflectCS ReflectOut, render size): bit 7 traced, bits 0-2 the hit type (0 miss), bit 10 a water
//       mirror ray, bits 16-31 the hit distance (f16, units). The trace ran one deterministic mirror ray (flat water normal, as this pass)
//       from last frame's water plane met by this frame's view ray, on every s-th render pixel (s = the stride below).
//  t119 ReflectShadeCS's colour of the hit (rgb Color::IrradianceToLinear units, a = how much of it to use; 0 = no material data).
//  WaterCapture::Params[0].Reserved: x = record width | height << 16, y = kRT* flags | stride << 8, z = asuint("Off-screen Hit Brightness").
// The hit point is this pass's own water point + its own mirror direction x the ray's distance (the same ray up to the sub-pixel offset).
//   on screen (the scene depth at the projected hit is the hit's, 16 units + 3 %): the engine's ColorTex there, as a screen hit
//     (WaterSSRTScreenColor: the 52g fog of that pixel, the engine's alpha history term) - exactly what layer (2) would return there;
//   off screen / hidden on screen: the material colour (t119) fogged at the exact hit position seen from the camera (HitQuery: 52g's
//     GeometryQuery at the hit, how that object looks on screen), weight = its availability;
//   miss: confidence 0 (layers (2) and (3) and the water's cubemap take over, with their sky fog).
// The on-screen / off-screen hand-over is a 5 % border band (no seam at the screen edge; the same units on both sides).
// Includer contract: everything Common/WaterReflectionChain.hlsli needs, plus WaterSSRTScreenColor / ConvertRaySample (ISReflectionsRayTracing).
namespace WaterRT
{
	Texture2D<uint> Record : register(t118);
	Texture2D<float4> Shade : register(t119);

	static const uint kRTScreenFirst = 1u;  // "Screen First": layer (2) owns its confident hits, RT fills what it leaves
	static const uint kRTShade = 2u;        // t119 holds this frame's shaded hit colours
	static const uint kRTFirefly = 4u;      // (53h) "Firefly Clamp": an off-screen material colour at most 4x the cubemap capture's luminance at R
	static const uint kRTFill = 8u;         // (53j) "Water: Fill Newly Uncovered Water": RecordPixel also searches +-4 / 8 / 16 / 32 px
	static const uint kRTStrict = 16u;      // (53j) "Water: Strict On-screen Test": the trace's own direction + one-sided occlusion test
	// (53p) "Water: One Clean Path" (RT water on): the mirror ray decides the geometry; a hit takes the screen colour (strict one-sided test),
	// else the colour the capture remembered at that very point (Dynamic Cubemaps' position match + 53h Clean Edges' trust), else its material
	// colour, else the capture's colour in that direction; a miss / no ray answers nothing (Water.hlsl: the engine cube, kFlagRTClean). The
	// screen tracer and the cubemap march do not run (ISReflectionsRayTracing). Debug sub-view (bits 12-13, Water Reflection Source on):
	// 0 the source colours, 1 the hit type, 2 the hit distance.
	static const uint kRTClean = 32u;
	static const uint kDebugShift = 12u;
	static const float3 kDebugRemembered = float3(1.0, 0.55, 0.8);  // pink: RT hit, the remembered screen colour (capture match)
	static const float3 kDebugCaptureDir = float3(0.0, 0.0, 0.8);   // blue: RT hit, only the capture's colour in its direction
	static const uint kStatusNoRay = 0u, kStatusMiss = 1u, kStatusHit = 2u;  // (53j) Fetch's o_status (the readout)
	static const uint kRecordTraced = 0x80u;
	static const uint kRecordWater = 0x400u;
	static const float3 kDebugOnScreen = float3(1.0, 0.9, 0.1);   // yellow: RT hit, colour from the screen
	static const float3 kDebugOffScreen = float3(1.0, 0.5, 0.0);  // orange: RT hit, material colour (off screen / hidden)

	/// Layer (1) runs this frame (t118 / t119 bound). Constant false in the "RT off" smoke tree.
	bool Active()
	{
		return (WaterCapture::Flags() & WaterCapture::kFlagRT) != 0u;
	}

	bool ScreenFirst()
	{
		return (WaterCapture::Params[0].Reserved.y & kRTScreenFirst) != 0u;
	}

	/// (53p) The clean path (layer (1) active and "Water: One Clean Path").
	bool Clean()
	{
		return Active() && (WaterCapture::Params[0].Reserved.y & kRTClean) != 0u;
	}

	/// (53p) The debug sub-view: 0 source colours, 1 hit type, 2 hit distance.
	uint DebugMode()
	{
		return (WaterCapture::Params[0].Reserved.y >> kDebugShift) & 3u;
	}

	/// 52g's fog of an object at a_hitWS (camera-relative) as it looks on screen: GeometryQuery along its direction at its distance.
	float3 HitQuery(float3 a_color, float3 a_hitWS, uint eyeIndex, float2 a_pixel, bool a_fog)
	{
		return WaterReflectionChain::FogHit(a_color, a_hitWS, eyeIndex, a_pixel, a_fog);
	}

	/// The record pixel this pass's pixel reads: the traced pixel of its stride cell (the same rule TraceReflectCS traces by). Mask-aware:
	/// where that pixel holds no water ray (the water's edge, a pixel newly showing water), the traced pixel of a side cell that does.
	/// (53j) kRTFill: where the side cells hold none either, the nearest ring of cells about 2 / 4 / 8 / 16 x max(stride, 2) px away that does
	/// (+-4 / 8 / 16 / 32 px at stride 2; at most 16 more loads, only for such pixels).
	int2 RecordPixel(float2 a_uv)
	{
		const uint packedSize = WaterCapture::Params[0].Reserved.x;
		const int2 size = int2(packedSize & 0xFFFFu, packedSize >> 16);
		const int stride = int(max((WaterCapture::Params[0].Reserved.y >> 8) & 0xFu, 1u));
		const int2 cell = int2(floor(a_uv * float2(size) / float(stride)));
		int2 q = clamp(cell * stride + (stride >> 1), int2(0, 0), size - 1);
		[branch] if ((Record[q] & (kRecordTraced | kRecordWater)) != (kRecordTraced | kRecordWater))
		{
			const int2 offsets[4] = { int2(stride, 0), int2(-stride, 0), int2(0, stride), int2(0, -stride) };
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				const int2 qk = clamp(cell * stride + (stride >> 1) + offsets[k], int2(0, 0), size - 1);
				if ((Record[q] & (kRecordTraced | kRecordWater)) != (kRecordTraced | kRecordWater) && (Record[qk] & (kRecordTraced | kRecordWater)) == (kRecordTraced | kRecordWater))
					q = qk;
			}
		}
		[branch] if ((WaterCapture::Params[0].Reserved.y & kRTFill) && (Record[q] & (kRecordTraced | kRecordWater)) != (kRecordTraced | kRecordWater))
		{
			[loop] for (uint r = 0u; r < 4u && (Record[q] & (kRecordTraced | kRecordWater)) != (kRecordTraced | kRecordWater); ++r)
			{
				// the trace's ring radii (2 / 4 / 8 / 16 x max(stride, 2) px) in whole cells: always 2 cells or more
				const int cells = int((uint(max(stride, 2)) << (r + 1u)) / uint(stride));
				{
					const int d = cells * stride;
					const int2 offsets[4] = { int2(d, 0), int2(-d, 0), int2(0, d), int2(0, -d) };
					[unroll] for (uint k = 0u; k < 4u; ++k)
					{
						const int2 qk = clamp(cell * stride + (stride >> 1) + offsets[k], int2(0, 0), size - 1);
						if ((Record[q] & (kRecordTraced | kRecordWater)) != (kRecordTraced | kRecordWater) && (Record[qk] & (kRecordTraced | kRecordWater)) == (kRecordTraced | kRecordWater))
							q = qk;
					}
				}
			}
		}
		return q;
	}

	/// Layer (1). a_uv = this pass's (non-DR) uv, a_waterWS = its water point (camera-relative), a_R = the mirror direction (world, unit).
	/// o_onScreen = the share of the result that came from the screen (debug colour, readout). (53h) o_rtDistance = what the ray answered
	/// for the cubemap march (-1 no water ray / range end, 0 a miss = sky, > 0 the hit distance).
	WaterReflectionChain::Layer Fetch(float2 a_uv, float3 a_waterWS, float3 a_R, uint eyeIndex, uint flags, bool a_fog, bool a_debug, out float o_onScreen,
		out float o_rtDistance, out uint o_status, out float o_remembered)
	{
		WaterReflectionChain::Layer result;
		result.color = 0.0;
		result.conf = 0.0;
		o_onScreen = 0.0;
		o_remembered = 0.0;
		// (53p) The clean path: always the strict test below; the remembered colour and the capture's direction colour after the screen.
		const bool clean = (WaterCapture::Params[0].Reserved.y & kRTClean) != 0u;
		// (53j) "Water: Strict On-screen Test": the trace's own direction rule (TraceReflectCS: reflect(camera-to-water, world up)) instead of the
		// engine's DefaultNormal in view space, and a one-sided occlusion test below.
		const bool strict = clean || (WaterCapture::Params[0].Reserved.y & kRTStrict) != 0u;
		const float3 R = strict ? reflect(normalize(a_waterWS), float3(0.0, 0.0, 1.0)) : a_R;
		const int2 q = RecordPixel(a_uv);
		const uint w0 = Record[q];
		// A water ray that hit something (a miss / no water ray: confidence 0, layers (2) and (3) answer).
		const bool valid = (w0 & (kRecordTraced | kRecordWater)) == (kRecordTraced | kRecordWater) && (w0 & 7u) != 0u && (w0 & 7u) != 6u;
		const float distance = f16tof32(w0 >> 16);
		o_rtDistance = (w0 & (kRecordTraced | kRecordWater)) != (kRecordTraced | kRecordWater) || (w0 & 7u) == 6u ? -1.0 : (valid ? max(distance, 1.0) : 0.0);
		o_status = (w0 & (kRecordTraced | kRecordWater)) != (kRecordTraced | kRecordWater) ? kStatusNoRay : (valid ? kStatusHit : kStatusMiss);
		const float3 hitWS = a_waterWS + R * distance;
		// (53p) Debug sub-views (Water Reflection Source on): the hit type / distance as the water's colour (drawn by the water pass itself).
		[branch] if (a_debug && clean && (DebugMode() == 1u || DebugMode() == 2u))  // (53p) 3 = Reflection Owner (palette below)
		{
			const uint type = w0 & 7u;
			float3 c = float3(0.35, 0.35, 0.35);  // grey: no water ray near this pixel
			[branch] if (o_status == kStatusMiss)
				c = float3(0.1, 0.3, 1.0);  // blue: the ray found nothing (sky / range end)
			else if (o_status == kStatusHit && DebugMode() == 1u)
				c = type == 1u ? float3(0.9, 0.9, 0.9) : (type == 2u ? float3(0.2, 0.9, 0.2) : (type == 3u ? float3(0.1, 0.8, 0.8) : (type == 4u ? float3(0.8, 0.2, 0.9) : float3(0.7, 0.45, 0.2))));
			else if (o_status == kStatusHit)
				c = lerp(float3(0.1, 1.0, 0.1), float3(1.0, 0.1, 0.05), saturate(log2(max(distance, 64.0) / 64.0) / 8.0));  // green 64 u .. red 16384 u
			result.color = c;
			result.conf = 1.0;
		}
		else
		{
		// (53p) One exit (fxc X4000 with early returns): the rest of Fetch runs only without a debug sub-view.
		// On screen: the projected hit, where the scene depth there is the hit's.
		float screenWeight = 0.0;
		float3 screenColor = 0.0;
		const float4 clip = mul(FrameBuffer::CameraViewProj[eyeIndex], float4(hitWS, 1.0));
		[branch] if (valid && clip.w > 1e-4)
		{
			const float3 ndc = clip.xyz / clip.w;
			const float2 uvHit = float2(ndc.x * 0.5 + 0.5, 0.5 - ndc.y * 0.5);
			[branch] if (all(uvHit > 0.0) && all(uvHit < 1.0) && ndc.z > 0.0 && ndc.z < 1.0)
			{
				const float sceneDepth = DepthTex.SampleLevel(DepthSampler, ConvertRaySample(uvHit, eyeIndex), 0).x;
				float4 scene = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], float4(2.0 * float2(uvHit.x, 1.0 - uvHit.y) - 1.0, sceneDepth, 1.0));
				scene.xyz /= scene.w;
				const float hitDistance = length(hitWS);
				const float tolerance = 16.0 + 0.03 * hitDistance;
				const float band = 0.05;
				const float2 border = smoothstep(0.0, band, uvHit) * smoothstep(0.0, band, 1.0 - uvHit);
				// 53i: a symmetric window. (53j) Strict: the scene in front of the hit by more than 4 u + 0.5 % hides it (the hit is behind a person, a
				// bridge deck, your body: their colour must not be pasted); behind it by more than the 53i window, the screen does not show the hit
				// there either. Hidden: the material colour below (or nothing).
				const float front = hitDistance - length(scene.xyz);
				const float tolFront = 4.0 + 0.005 * hitDistance;
				const float match = strict ? (1.0 - smoothstep(tolFront, 2.0 * tolFront, front)) * (1.0 - smoothstep(tolerance, 2.0 * tolerance, -front)) :
				                             (1.0 - smoothstep(tolerance, 2.0 * tolerance, abs(front)));
				screenWeight = match * border.x * border.y;
				[branch] if (screenWeight > 0.0)
					screenColor = a_debug ? (WaterCapture::OwnerView() ? ReflectionOwner::kRTScreen : kDebugOnScreen) : WaterSSRTScreenColor(float3(uvHit, sceneDepth), eyeIndex, flags);
			}
		}
		// (53p) The clean path's second stage: the colour the capture remembered at this very point (its stored position matches the hit within
		// 64 u + 5 %, smooth to 2x; the texel trusted as the clean march trusts it), fogged at the hit as the material colour below.
		float rememberW = 0.0;
		float3 rememberColor = 0.0;
		float3 captureDirColor = 0.0;
		bool captureDir = false;
		[branch] if (clean && valid && screenWeight < 1.0 && (WaterCapture::Flags() & WaterCapture::kFlagCaptureValid))
		{
			const float3 captureOffset = WaterCapture::Params[0].CaptureOffset.xyz;
			const float far = 0.5 * WaterCapture::FarDistance();
			const int4 c = WaterCapture::TexelOf(hitWS + captureOffset, WaterCapture::Params[0].CubeSize);
			const WaterReflectionChain::CleanTexel t = WaterReflectionChain::LoadClean(c, far);
			[branch] if (t.info)
			{
				const float hitDistance = length(hitWS);
				const float tol = 64.0 + 0.05 * hitDistance;
				const float match = 1.0 - smoothstep(tol, 2.0 * tol, length(t.P - captureOffset - hitWS));
				rememberW = smoothstep(0.4, 0.6, match) * WaterReflectionChain::CleanTrust(c, t, far);
				const float3 captured = HitQuery(Color::IrradianceToGamma(max(t.color, 0.0)), hitWS, eyeIndex, a_uv * SharedData::BufferDim.xy, a_fog);
				rememberColor = a_debug ? (WaterCapture::OwnerView() ? ReflectionOwner::kRTRemembered : kDebugRemembered) : captured;
				captureDirColor = a_debug ? (WaterCapture::OwnerView() ? ReflectionOwner::kCubeMatched : kDebugCaptureDir) : captured;
				captureDir = true;
			}
		}
		// Off screen (or hidden on screen): the hit's own material colour, fogged at the hit.
		float offConf = 0.0;
		float3 offColor = 0.0;
		[branch] if (valid && screenWeight < 1.0 && (WaterCapture::Params[0].Reserved.y & kRTShade))
		{
			const float4 shade = Shade[q];
			[branch] if (shade.a > 0.0)
			{
				offConf = saturate(shade.a);
				const float brightness = asfloat(WaterCapture::Params[0].Reserved.z);
				float3 offLinear = max(shade.rgb, 0.0) * brightness;
				// (53h) Firefly Clamp: a water ray is always alone, so the limit is the cubemap: 4x the capture's luminance in the mirror
				// direction (where the capture saw that direction; else no limit).
				[branch] if ((WaterCapture::Params[0].Reserved.y & kRTFirefly) && (WaterCapture::Flags() & WaterCapture::kFlagCaptureValid))
				{
					const WaterCapture::Texel cube = WaterCapture::Fetch(a_R);
					const float L = Color::RGBToLuminance(offLinear);
					const float limit = 4.0 * max(Color::RGBToLuminance(max(cube.color, 0.0)), 1e-4);
					[flatten] if (cube.weight >= WaterCapture::kMinWeight && L > limit)
						offLinear *= limit / L;
				}
				offColor = a_debug ? (WaterCapture::OwnerView() ? ReflectionOwner::kRTShaded : kDebugOffScreen) : HitQuery(Color::IrradianceToGamma(offLinear), hitWS, eyeIndex, a_uv * SharedData::BufferDim.xy, a_fog);
			}
		}
		[branch] if (clean)
		{
			// (53p) screen -> remembered -> material -> the capture's colour in the hit's direction (a hit always answers when the capture saw it).
			const float wRemember = (1.0 - screenWeight) * rememberW;
			const float wMat = (1.0 - screenWeight) * (1.0 - rememberW) * offConf;
			const float wDir = valid && captureDir ? (1.0 - screenWeight) * (1.0 - rememberW) * (1.0 - offConf) : 0.0;
			result.conf = screenWeight + wRemember + wMat + wDir;
			[branch] if (result.conf > 0.0)
			{
				result.color = Color::IrradianceToGamma((Color::IrradianceToLinear(max(screenColor, 0.0)) * screenWeight + Color::IrradianceToLinear(max(rememberColor, 0.0)) * wRemember +
															Color::IrradianceToLinear(max(offColor, 0.0)) * wMat + Color::IrradianceToLinear(max(captureDirColor, 0.0)) * wDir) /
														result.conf);
				o_onScreen = screenWeight / result.conf;
				o_remembered = wRemember / result.conf;
			}
		}
		else
		{
		const float wOff = (1.0 - screenWeight) * offConf;
		result.conf = screenWeight + wOff;
		[branch] if (result.conf > 0.0)
		{
			result.color = Color::IrradianceToGamma((Color::IrradianceToLinear(max(screenColor, 0.0)) * screenWeight + Color::IrradianceToLinear(max(offColor, 0.0)) * wOff) / result.conf);
			o_onScreen = screenWeight / result.conf;
		}
		}
		}
		return result;
	}
}

#endif
