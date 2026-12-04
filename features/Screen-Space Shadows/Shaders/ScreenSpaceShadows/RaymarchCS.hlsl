#include "Common/SharedData.hlsli"

#if defined(RT_CASTER_MASK)
// (45k) Ray Tracing visibility texture: alpha bit 4 = the visible surface is a ray-traced caster.
Texture2D<unorm float4> RTCasterMask : register(t1);
// (47r) Per 8x8 tile of RTCasterMask: bit 0 some traced caster, bit 1 some other pixel (RtTileMask; RayTracing DenoiseTileCS SSS_CASTER_TILES).
Texture2D<uint> RTCasterTiles : register(t2);
#elif defined(SSS_CONTACT_ONLY)
// (53g) Volumetric Shadows' Contact Only, decided by shadow-map casters: each occluder sample is looked up in the engine's sun cascades
// (the array the mask was drawn from, Deferred::engineShadowMap) with the mask draw's constants (Deferred::perShadow, the capture of
// CopyShadowDataCS; the same struct as Volumetric Shadows' SoftSunShadowsCS / Common/ShadowSampling.hlsli).
struct SssShadowData
{
	float4 VPOSOffset;
	float4 ShadowSampleParam;    // fPoissonRadiusScale / iShadowMapResolution in z and w
	float4 EndSplitDistances;    // cascade end distances in xyz, cascade count in w
	float4 StartSplitDistances;  // cascade start distances in xyz
	float4 FocusShadowFadeParam;
	float4 DebugColor;
	float4 PropertyColor;
	float4 AlphaTestRef;      // y: cascade 0 depth threshold (bias), z: the other cascades'
	float4 ShadowLightParam;  // Falloff in x, ShadowDistance squared in z
	float4x3 FocusShadowMapProj[4];
	float4x3 ShadowMapProj[2][3];
	float4x4 CameraViewProjInverse[2];
};
Texture2DArray<float> SunShadowCascades : register(t1);
StructuredBuffer<SssShadowData> SunShadowData : register(t2);
// (53d) the sun shadow mask (r, after the soft pass): the mask-value gate, used only when the map-caster test is off (RtTileMask bit 0
// clear: "Decide by Shadow-Map Casters" off, or no engine shadow capture this frame).
Texture2D<unorm float4> SunShadowMask : register(t3);
#endif

#include "ScreenSpaceShadows/bend_sss_gpu.hlsli"

// (45 SSS, upstream) Match bend_sss_gpu.hlsli's DepthTexture type.
// TERRAIN_BLENDING ON -> R32_FLOAT (no unorm). OFF -> R24_UNORM_X8_TYPELESS (unorm).
#if defined(TERRAIN_BLENDING)
Texture2D<float> DepthTexture : register(t0);  // Depth Buffer Texture (R32_FLOAT blended depth)
#else
Texture2D<unorm half> DepthTexture : register(t0);  // Depth Buffer Texture (rasterized non-linear depth)
#endif
RWTexture2D<unorm half> OutputTexture : register(u0);  // Output screen-space shadow buffer (typically single-channel, 8bit)
SamplerState PointBorderSampler : register(s0);        // A point sampler, with Wrap Mode set to Clamp-To-Border-Color (D3D12_TEXTURE_ADDRESS_MODE_BORDER), and Border Color set to "FarDepthValue" (typically zero), or some other far-depth value out of DepthBounds.
													   // If you have issues where invalid shadows are appearing from off-screen, it is likely that this sampler is not correctly setup

#include "ScreenSpaceShadows/RaymarchCB.hlsli"

// (52e) Soft Shadows: the penumbra radius of each shadowed pixel, / SSS_MAX_PENUMBRA_PIXELS (0 = lit or no occluder); EdgeSmoothCS blurs by it.
RWTexture2D<unorm half> PenumbraTexture : register(u1);

[numthreads(WAVE_SIZE, 1, 1)] void main(
	int3 groupID
	: SV_GroupID,
	int groupThreadID
	: SV_GroupThreadID) {
	DispatchParameters parameters;
	parameters.SetDefaults();

	parameters.LightCoordinate = LightCoordinate;
	parameters.WaveOffset = WaveOffset;
	parameters.FarDepthValue = 1;
	parameters.NearDepthValue = 0;
	parameters.InvDepthTextureSize = InvDepthTextureSize;
	parameters.DepthTexture = DepthTexture;
	parameters.OutputTexture = OutputTexture;
	parameters.PointBorderSampler = PointBorderSampler;

	parameters.SurfaceThickness = SurfaceThickness;
	parameters.BilinearThreshold = BilinearThreshold;
	parameters.ShadowContrast = ShadowContrast;

	parameters.DynamicRes = DynamicRes;

	parameters.UsePrecisionOffset = true;

	parameters.CameraData = CameraData;
	parameters.SunDirVS = SunDirVS.xyz;
	parameters.ProjInfo = ProjInfo.xy;
	parameters.RtContactScale = RtContactScale;
	parameters.RtBias = float2(RtBiasConstant, RtBiasPerUnit);
	parameters.RtTileMask = RtTileMask;
	// (52e) Soft Shadows: the angle of the scaled sun disc (radians), 0 = off; the march writes each pixel's penumbra radius into u1.
	parameters.SoftShadowAngle = (EnableSoftShadows != 0u) ? max(SoftShadowScale, 0.0) * SSS_SUN_ANGULAR_DIAMETER : 0.0;
	parameters.PenumbraTexture = PenumbraTexture;
	parameters.PenumbraNorm = 1.0 / SSS_MAX_PENUMBRA_PIXELS;

	WriteScreenSpaceShadow(parameters, groupID, groupThreadID);
}
