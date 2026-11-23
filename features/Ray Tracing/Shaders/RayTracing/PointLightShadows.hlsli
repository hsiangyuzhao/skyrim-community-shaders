#ifndef RT_POINT_LIGHT_SHADOWS_HLSLI
#define RT_POINT_LIGHT_SHADOWS_HLSLI

// (46b) Ray-traced point-light shadows in the Lighting / Water pixel shaders (define RT_POINT_SHADOWS:
// Ray Tracing is installed; whether it runs is per light, see below).
//
// Light Limit Fix writes each light's tag into Light::rtShadow (RayTracing/PointLights.h): 0 = no
// ray-traced shadow this frame (Ray Tracing off, interior, not selected, the trace did not run), so
// with the feature off every light takes exactly the old path. Otherwise the low 7 bits are the light's
// shadow source + 1; this pixel's trace (TracePointLightsCS + PointDenoiseCS, bound to t40 / t41)
// lists the up to four sources it traced. The light's visibility is used when
//   - its source is among them (the K strongest of this pixel), and
//   - the shaded fragment is the surface that was traced (its depth matches the depth buffer; water,
//     glass and other surfaces drawn after the depth prepass are not).
// Else the light keeps Screen Space Point Light Shadows / its shadow map as before.

#include "Common/SharedData.hlsli"

namespace RTPointShadows
{
	Texture2D<unorm float4> Visibility : register(t40);  // denoised visibility per slot
	Texture2D<unorm float4> Sources : register(t41);     // per slot: source + 1 (low 7 bits)

	static const uint kSourceMask = 0x7Fu;
	static const uint kNative = 1u << 8;     // an engine shadow-map light: RT replaces its shadow map
	// 1u << 9: (47o) reserved (was kKeepSSPLS, "Keep Screen-Space Contact Shadows", removed)
	static const uint kSplit = 1u << 10;     // debug A/B: RT on the left half of the screen only
	// (46y) Screen-Space Shadows for Non-RT Casters: SSPLS beside RT, an occluder that is a traced caster (Sources.w bit 7 at its
	// pixel, TracePointLightsCS) counts only within the contact length; bits 16-23 = that length in eighths of the trace's start offset.
	static const uint kSSPLSNonRT = 1u << 11;
	// (48a) Lights per pixel 5 - 6 this frame (Ray Tracing sets it in every traced light's tag only then): a light not in slots 0 - 3 is
	// looked up in slots 4 - 5 (WideSlots: xy source + 1, zw denoised visibility). The bit is the same for all lights of the frame, so
	// with K <= 4 the branch is never taken and WideSlots (null then) is never read.
	static const uint kWide = 1u << 14;
	Texture2D<unorm float4> WideSlots : register(t46);
	// (50n) Remainder Ray (Ratio Estimator; Heitz, Hill & McGuire, I3D 2018): this frame's trace also took one ray toward one of the lights that
	// light the pixel but hold none of its slots (picked in proportion to their contribution); PointRemainderCS denoised it into the shadow ratio
	// of those lights' summed light (x; y >= 16 / 255: the pixel had such a sample). A light with a source that is not in the pixel's slots then takes
	// that ratio instead of no shadow / Screen Space Point Light Shadows. Not for engine shadow-map lights (kNative: their shadow map stays
	// their fallback). The bit is the same for all lights of the frame (only set while the remainder runs; t44 is null otherwise).
	// Caveat of the estimator: one ratio for the group's summed light (the weaker lights' colours and directions are not told apart).
	static const uint kRemainder = 1u << 15;
	Texture2D<unorm float4> RemainderVisibility : register(t44);

	/// True when this pixel has a ray-traced visibility for the light with this tag (o_visibility, 0..1).
	/// a_position: SV_Position.xy (render-target pixel); a_screenUV: the shader's screen UV; a_viewDepth:
	/// the fragment's view-space depth (viewPosition.z).
	bool Get(uint a_tag, float2 a_position, float2 a_screenUV, float a_viewDepth, uint a_eyeIndex, out float o_visibility)
	{
		// One exit (fxc warns about early returns from a function called inside a condition).
		o_visibility = 1.0;
		bool found = false;
		const uint source = a_tag & kSourceMask;
		[branch] if (source != 0u && !((a_tag & kSplit) && a_screenUV.x >= 0.5))
		{
			const int3 pixel = int3(int2(a_position), 0);
			const uint4 ids = uint4(Sources.Load(pixel) * 255.0 + 0.5) & kSourceMask;
			const bool4 match = ids == source.xxxx;
			bool traced = any(match);
			float wideVisibility = 1.0;
			[branch] if (!traced && (a_tag & kWide))
			{
				const float4 wide = WideSlots.Load(pixel);
				const uint2 wideIds = uint2(wide.xy * 255.0 + 0.5) & kSourceMask;
				traced = wideIds.x == source || wideIds.y == source;
				wideVisibility = wideIds.x == source ? wide.z : wide.w;
			}
			// (50n) Not in the slots: the remainder ratio, where this pixel had a remainder sample.
			bool remainder = false;
			[branch] if (!traced && (a_tag & kRemainder) && !(a_tag & kNative))
			{
				const float2 rem = RemainderVisibility.Load(pixel).xy;
				remainder = rem.y > (15.5 / 255.0);  // byte >= 16: a remainder sample here (the low 4 bits: its history length)
				wideVisibility = rem.x;
			}
			[branch] if (traced || remainder)
			{
				// The traced surface is the one in the depth buffer.
				const float sceneDepth = SharedData::GetScreenDepth(a_screenUV, a_eyeIndex);
				[branch] if (abs(sceneDepth - a_viewDepth) <= a_viewDepth * 0.02 + 4.0)
				{
					const float4 visibility = Visibility.Load(pixel);
					o_visibility = match.x ? visibility.x : (match.y ? visibility.y : (match.z ? visibility.z : (match.w ? visibility.w : wideVisibility)));
					found = true;
				}
			}
		}
		return found;
	}

	// (47h) "Point Light Shadows on Water" (kWaterBed in the tag). Water is drawn after the depth prepass, so Get() never matches it
	// and a traced light shone on the water through walls (the Riverwood forge on the river behind its stone foundation).
	// (47i) The trace traces the pixel's sources from the water surface itself (TracePointLightsCS kFlagWater): last frame's water
	// distance at this pixel (WaterDistance, 0 = none) along this frame's view ray, the visibility per slot in WaterVisibility (same
	// slots as Sources). Used where this water fragment lies at that distance (2 % + 4 units, as Get()): then the traced point is
	// this fragment. Else the old path (47h's river-bed borrowing is gone: it failed at normal view angles).
	static const uint kWaterBed = 1u << 12;
	Texture2D<unorm float4> WaterVisibility : register(t42);
	Texture2D<float> WaterDistance : register(t43);

	/// a_viewPosition: the water fragment's view-space position; a_lightDistance: from the fragment to the light (units, unused).
	bool GetWater(uint a_tag, float2 a_position, float2 a_screenUV, float3 a_viewPosition, float a_lightDistance, uint a_eyeIndex, out float o_visibility)
	{
		o_visibility = 1.0;
		bool found = false;
		const uint source = a_tag & kSourceMask;
		[branch] if (source != 0u && (a_tag & kWaterBed) && !((a_tag & kSplit) && a_screenUV.x >= 0.5))
		{
			const int3 pixel = int3(int2(a_position), 0);
			const uint4 ids = uint4(Sources.Load(pixel) * 255.0 + 0.5) & kSourceMask;
			const bool4 match = ids == source.xxxx;
			[branch] if (any(match))
			{
				const float traced = WaterDistance.Load(pixel);
				const float distance = length(a_viewPosition);
				[branch] if (traced > 0.0 && abs(traced - distance) <= distance * 0.02 + 4.0)
				{
					const float4 visibility = WaterVisibility.Load(pixel);
					o_visibility = match.x ? visibility.x : (match.y ? visibility.y : (match.z ? visibility.z : visibility.w));
					found = true;
				}
			}
		}
		return found;
	}
}

#endif  // RT_POINT_LIGHT_SHADOWS_HLSLI
