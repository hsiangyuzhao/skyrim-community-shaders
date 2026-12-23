#ifndef SSS_RAYMARCH_CB
#define SSS_RAYMARCH_CB

// Mirrors ScreenSpaceShadows::RaymarchCB (src/Features/ScreenSpaceShadows.h). Shared by the ray
// march and the edge smoothing pass.
cbuffer PerFrame : register(b1)
{
	// Runtime data returned from BuildDispatchList():
	float4 LightCoordinate;  // Values stored in DispatchList::LightCoordinate_Shader by BuildDispatchList()
	int2 WaveOffset;         // Values stored in DispatchData::WaveOffset_Shader by BuildDispatchList()

	// Renderer Specific Values:
	float FarDepthValue;   // Set to the Depth Buffer Value for the far clip plane, as determined by renderer projection matrix setup (typically 0).
	float NearDepthValue;  // Set to the Depth Buffer Value for the near clip plane, as determined by renderer projection matrix setup (typically 1).

	// Sampling data:
	float2 InvDepthTextureSize;  // Inverse of the render (dynamic) size, in render pixels
	float2 DynamicRes;

	// BendSettings
	float SurfaceThickness;
	float BilinearThreshold;
	float ShadowContrast;
	uint SettingsEnable;
	uint SettingsSampleCount;
	// (47q) World-Space Thickness / Min Thickness / Contact Length are gone: unused slots (the layout stays); (47r) the first is RtTileMask.
	uint RtTileMask;  // (47r) RT_CASTER_MASK: 1 = t2 holds the per-8x8-tile summary of RTCasterMask (bit 0 any traced caster, bit 1 any other)
	// (52e) Soft Shadows, in the former Unused1 / Unused2 slots (the layout stays): the penumbra widens with the distance to the occluder
	// like the shadow of a sun disc SoftShadowScale x its real size (0.53 degrees) - Screen Space Point Light Shadows' Soft Shadows for the sun.
	float SoftShadowScale;
	uint EnableSoftShadows;
	uint EdgeSmoothing;
	// (45k) Ray Tracing "non-RT casters only" (RT_CASTER_MASK variant): occluders that are ray-traced
	// casters shadow only within RtContactScale x the contact base (the two bias values) along the light ray.
	float RtContactScale;
	float RtBiasConstant;
	float RtBiasPerUnit;

	// (45 SSS) Edge Smoothing; (45k) the RT_CASTER_MASK contact range
	float4 CameraData;  // far, near, far - near, far * near
	float4 SunDirVS;    // xyz: towards the sun, view space
	float4 ProjInfo;    // 1 / P00, 1 / P11, render width, render height
};

// (52e) Soft Shadows constants (RaymarchCS writes, EdgeSmoothCS reads the penumbra texture).
#define SSS_SUN_ANGULAR_DIAMETER 0.00925  // radians (0.53 degrees, the real sun)
#define SSS_MAX_PENUMBRA_PIXELS 8.0       // penumbra radius cap in render pixels (Screen Space Point Light Shadows caps at 8 too)

#endif  // SSS_RAYMARCH_CB
