#ifndef REFLECTION_OWNER_HLSLI
#define REFLECTION_OWNER_HLSLI

// (53p) Debug view "Reflection Owner" (F11 > Ray Tracing > Reflections > Diagnostics > Reflection Debug View): who finally supplied each
// pixel's reflection. One palette for the land (ssrt_raymarch writes the owner mix, OverlayCS draws it) and the water (the water chain's
// debug colours in this palette while WaterCapture's debug sub-mode is 3). RayTracing.cpp's tooltip lists the same colours.
namespace ReflectionOwner
{
	static const float3 kSSRT = float3(0.10, 0.90, 0.10);          // 1 green: the screen-space march (SSRT / the water's screen tracer) found it
	static const float3 kRTScreen = float3(1.00, 0.90, 0.10);      // 2 yellow: RT hit, colour from the screen
	static const float3 kRTRemembered = float3(1.00, 0.45, 0.75);  // 3 pink: RT hit, the remembered screen colour (cubemap position match)
	static const float3 kRTShaded = float3(1.00, 0.45, 0.00);      // 4 orange: RT hit, the parity-shaded material colour
	static const float3 kCubeMatched = float3(0.00, 0.80, 0.90);   // 5 cyan: dynamic cubemap, position-matched (or the water's cubemap march)
	static const float3 kCube = float3(0.10, 0.30, 1.00);          // 5 blue: dynamic cubemap, not position-matched
	static const float3 kEngineSky = float3(0.55, 0.10, 0.85);     // 6 purple: the engine reflection cube / sky
	static const float3 kNone = float3(0.35, 0.35, 0.35);          // 7 grey: no reflection (too rough, or none for this surface)
	static const float kFloor = 0.3;                               // brightness floor (weak owners stay readable)

	/// Brightness for a reflection weight w (Fresnel x strength, 0..1): floor + the rest by sqrt(w / 0.5).
	float Brightness(float a_weight)
	{
		return kFloor + (1.0 - kFloor) * sqrt(saturate(a_weight / 0.5));
	}
}

#endif  // REFLECTION_OWNER_HLSLI
