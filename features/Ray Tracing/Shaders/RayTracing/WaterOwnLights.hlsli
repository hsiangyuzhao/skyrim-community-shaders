#ifndef RT_WATER_OWN_LIGHTS_HLSLI
#define RT_WATER_OWN_LIGHTS_HLSLI
// (R8, specs\spec-r6-r8.md 4.3) "New Rules: Water This Frame": the water's own lamp shadows. Included by Water.hlsl only (after
// PointLightShadows.hlsli); Lighting never includes it, so the frozen Lighting contract (t40 - t46, t56 - t59) is untouched.
//
// t121 Surface: this frame's water surface (Ray Tracing's WaterSurfaceDraw pass before the trace): asuint of the camera distance of the nearest water
//      in front of the opaque depth at this render pixel, 0xFFFFFFFF = none. Unbound (width 0) = the new rule does not run: the caller keeps the old
//      path (RTPointShadows::GetWater, t42 / t43).
// t120 Own: the four lights that light the water point most (TraceFogCS FOG_WATER), per channel 7 bits source slot + 1, 9 bits visibility x 511.
// A light of this fragment that is not among the four has no ray (lit, as before); a fragment that is not the drawn surface (2 % + 4 units: the
// vertex waves are not in the surface) is not matched.
namespace RTWaterOwn
{
	Texture2D<uint4> Own : register(t120);
	Texture2D<uint> Surface : register(t121);

	/// o_active: the new rule runs (t121 bound). Returns true when this fragment's light has a traced visibility in o_visibility.
	bool Get(uint a_tag, float2 a_position, float2 a_screenUV, float3 a_viewPosition, out float o_visibility, out bool o_active)
	{
		o_visibility = 1.0;
		uint w, h;
		Surface.GetDimensions(w, h);
		o_active = w != 0u;
		bool found = false;
		const uint source = a_tag & RTPointShadows::kSourceMask;
		[branch] if (o_active && source != 0u && !((a_tag & RTPointShadows::kSplit) && a_screenUV.x >= 0.5))
		{
			const int3 pixel = int3(int2(a_position), 0);
			const uint raw = Surface.Load(pixel);
			const float distance = length(a_viewPosition);
			[branch] if (raw != 0xFFFFFFFFu && HR_AcceptAt(asfloat(raw) - distance, distance, 0.0, kHRNear))  // (stage C) the one test
			{
				const uint4 own = Own.Load(pixel);
				const uint4 ids = own & 0x7Fu;
				const float4 vis = float4(own >> 7u) * (1.0 / 511.0);
				const uint second = (a_tag >> RTPointShadows::kSecondShift) & RTPointShadows::kSourceMask;  // (53p) Give to Nearby Fires
				const bool4 match = ids == source.xxxx;
				const bool4 match2 = second != 0u ? ids == second.xxxx : bool4(false, false, false, false);
				[branch] if (any(match) || any(match2))
				{
					const float v1 = match.x ? vis.x : (match.y ? vis.y : (match.z ? vis.z : vis.w));
					const float v2 = match2.x ? vis.x : (match2.y ? vis.y : (match2.z ? vis.z : vis.w));
					const float w2 = float(RTPointShadows::TagCode(a_tag) + 1u) / 16.0;
					o_visibility = (any(match) && any(match2)) ? lerp(v1, v2, w2) : (any(match) ? v1 : v2);
					// (53p) Window Fill Shadow Strength, as GetWater.
					[branch] if (second == 0u && RTPointShadows::TagCode(a_tag) != 0u)
						o_visibility = 1.0 - (1.0 - o_visibility) * (1.0 - float(RTPointShadows::TagCode(a_tag)) / 7.0);
					found = true;
				}
			}
		}
		return found;
	}
}

#endif  // RT_WATER_OWN_LIGHTS_HLSLI
