// (52a) Physical Lighting > Light Meter: the deferred buffers at the crosshair (a 3x3 average around the centre of the rendered area),
// written into float4 slots for a CPU readback. Only dispatched while the meter is on (one group, 3x3 threads).
// (52d) Two passes into the same buffer:
//  - MeterMode 0 ("pre"), right before the deferred composite: the Lighting shader's own deferred output (direct + ambient + lamps
//    + emissive, x albedo; no specular, no reflections, no screen AO, no aerial perspective), Masks.z, albedo, and per pixel the
//    sun's visibility terms exactly as deferred Lighting multiplies them (N.L, the shadow mask, the contact / screen-space shadow
//    texture, cloud and terrain shadows, the weather fog's sun attenuation) - each averaged over the 3x3 and their product averaged
//    per pixel (so the estimate uses the mean of the product, not the product of the means). Also the composite's screen AO.
// (52e) Also the reflectance target (t8): the albedo Vanilla Fresnel took out of the G-buffer (slot 11); the direct and ambient parts of
//    Lighting's output kept apart, in the YCoCg Y of Masks.z (slot 6).
//  - MeterMode 1 ("post"), after the composite: the final picture (luminance) and the direct specular.
// Defines (C++, only for loaded features, as Lighting gets them): SCREEN_SPACE_SHADOWS, CLOUD_SHADOWS, TERRAIN_SHADOWS, EXP_HEIGHT_FOG.
#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/SharedData.hlsli"

SamplerState LinearSampler : register(s0);

#if defined(SCREEN_SPACE_SHADOWS)
#	include "ScreenSpaceShadows/ScreenSpaceShadows.hlsli"  // t45, what deferred Lighting read
#endif
#if defined(TERRAIN_SHADOWS)
#	include "TerrainShadows/TerrainShadows.hlsli"  // t60
#endif
#if defined(CLOUD_SHADOWS)
#	include "CloudShadows/CloudShadows.hlsli"  // t25
#endif
#if defined(EXP_HEIGHT_FOG)
#	include "ExponentialHeightFog/WeatherFog.hlsli"
#endif

Texture2D<float4> MainTexture : register(t0);             // pre: Lighting's deferred output; post: the composite's result
Texture2D<float4> AlbedoTexture : register(t1);           // G-buffer albedo (R10G10B10A2)
Texture2D<float4> NormalRoughnessTexture : register(t2);  // encoded view-space normal, glossiness
Texture2D<float4> MasksTexture : register(t3);            // z = ambient luminance (DALC x amount + IBL, x albedo, after skylighting)
Texture2D<float4> SpecularTexture : register(t4);         // direct specular (post)
Texture2D<float> DepthTexture : register(t5);
Texture2D<float4> ShadowMaskTexture : register(t6);       // x = the sun's shadow visibility (engine / RT shadow mask)
Texture2D<float4> SsgiAoTexture : register(t7);           // the composite's AO input (1 - x = visibility), may be unbound
Texture2D<float4> ReflectanceTexture : register(t8);      // (52e) the reflectance target (Vanilla Fresnel: G-buffer albedo = base x (1 - R)), may be unbound

cbuffer MeterCB : register(b0)
{
	uint MeterMode;   // 0 = pre (before the composite), 1 = post
	uint MeterFlags;  // bit 0: AO texture bound; bit 1: the composite darkens direct light by sqrt(AO) (SSGI, not "AO Spares Direct");
	                  // bit 2 (52e): t8 bound
	uint2 MeterPad;
};

RWStructuredBuffer<float4> MeterOut : register(u0);

groupshared float4 gA[9];
groupshared float4 gB[9];
groupshared float4 gC[9];
groupshared float4 gD[9];
groupshared float4 gE[9];
groupshared float4 gF[9];
groupshared float4 gG[9];
groupshared float4 gH[9];

[numthreads(3, 3, 1)] void main(uint3 gtid : SV_GroupThreadID) {
	const uint index = gtid.y * 3 + gtid.x;
	const float2 centreUv = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(float2(0.5, 0.5));
	const int2 centre = int2(centreUv * SharedData::BufferDim.xy);
	const int2 pixel = clamp(centre + int2(gtid.xy) - 1, int2(0, 0), int2(SharedData::BufferDim.xy) - 1);

	if (MeterMode == 1) {
		gA[index] = float4(max(MainTexture.Load(int3(pixel, 0)).rgb, 0.0), 1.0);
		gB[index] = float4(max(SpecularTexture.Load(int3(pixel, 0)).rgb, 0.0), 1.0);
		GroupMemoryBarrierWithGroupSync();
		if (index == 0) {
			float4 lit = 0.0, spec = 0.0;
			[unroll] for (uint i = 0; i < 9; ++i)
			{
				lit += gA[i];
				spec += gB[i];
			}
			MeterOut[8] = lit / 9.0;
			MeterOut[9] = spec / 9.0;
		}
		return;  // uniform: MeterMode is the same for the whole group
	}

	// ---- pre: per pixel ----
	const float3 lit = max(MainTexture.Load(int3(pixel, 0)).rgb, 0.0);
	const float3 albedo = AlbedoTexture.Load(int3(pixel, 0)).rgb;
	const float ambientY = MasksTexture.Load(int3(pixel, 0)).z;
	const float3 normalGlossiness = NormalRoughnessTexture.Load(int3(pixel, 0)).xyz;
	const float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);
	const float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse[0], float4(normalVS, 0)).xyz);

	const float depth = DepthTexture.Load(int3(pixel, 0));
	const float2 pixelUv = (float2(pixel) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
	float4 positionWS = float4(2.0 * float2(pixelUv.x, 1.0 - pixelUv.y) - 1.0, depth, 1.0);
	positionWS = mul(FrameBuffer::CameraViewProjInverse[0], positionWS);
	positionWS.xyz /= positionWS.w;  // camera-relative, as Lighting's input.WorldPosition

	// The sun's terms, as deferred Lighting applies them to the directional light (Lighting.hlsl, before dirDiffuseColor).
	const float3 L = normalize(SharedData::DirLightDirection.xyz);
	const float nl = saturate(dot(normalWS, L));
	const float shadowMask = saturate(ShadowMaskTexture.Load(int3(pixel, 0)).x);
	float contact = 1.0;
#if defined(SCREEN_SPACE_SHADOWS)
	if (!SharedData::InInterior)
		contact = ScreenSpaceShadows::ScreenSpaceShadowsTexture.Load(int3(pixel, 0)).x;
#endif
	float terrain = 1.0, cloud = 1.0;
	if (!SharedData::InInterior && !SharedData::HideSky) {
#if defined(TERRAIN_SHADOWS)
		terrain = TerrainShadows::GetTerrainShadow(positionWS.xyz + FrameBuffer::CameraPosAdjust[0].xyz, LinearSampler);
#endif
#if defined(CLOUD_SHADOWS)
		if (!SharedData::InMapMenu)
			cloud = CloudShadows::GetCloudShadowMult(positionWS.xyz, LinearSampler);
#endif
	}
	float fog = 1.0;
#if defined(EXP_HEIGHT_FOG)
	fog = WeatherFog::SunlightAttenuation(positionWS.z);
#endif
	const float visibility = nl * shadowMask * contact * terrain * cloud * fog;

	// The composite's screen AO (DeferredCompositeCS: ao = 1 - t10.x; ambient x MultiBounceAO, the rest x sqrt of it unless spared).
	float ao = 1.0;
	if (MeterFlags & 1u)
		ao = saturate(1.0 - SsgiAoTexture.Load(int3(pixel, 0)).x);
	const float albedoY = Color::RGBToLuminance(albedo);
	const float mbao = Color::MultiBounceAO(albedoY.xxx, ao).x;
	const float directKeep = (MeterFlags & 2u) ? sqrt(mbao) : 1.0;
	// (52e) In the YCoCg Y of Masks.z, the direct part and the ambient part kept apart (the CPU divides each by its own albedo).
	const float litY = Color::RGBToYCoCg(lit).x;
	const float ambientPart = clamp(ambientY, 0.0, litY);
	const float restY = litY - ambientPart;

	// (52e) Vanilla Fresnel: the G-buffer albedo is base x vertex colour x (1 - R) with R the reflectance target (max(R, wet R) with the
	// water film), while direct light and lamps were multiplied by base x vertex colour. Per pixel, per channel.
	float3 reflectance = 0.0;
	if (MeterFlags & 4u)
		reflectance = saturate(ReflectanceTexture.Load(int3(pixel, 0)).rgb);
	const float3 albedoVf = albedo / max(1.0 - reflectance, 0.05);

	gA[index] = float4(lit, ambientY);
	gB[index] = float4(albedo, ao);
	gC[index] = float4(normalWS, normalGlossiness.z);
	gD[index] = float4(positionWS.xyz, depth);
	gE[index] = float4(nl, shadowMask, contact, cloud);
	gF[index] = float4(terrain, fog, visibility, nl * shadowMask);
	gG[index] = float4(restY * directKeep, directKeep, mbao, ambientPart * mbao);
	gH[index] = float4(albedoVf, Color::RGBToYCoCg(reflectance).x);
	GroupMemoryBarrierWithGroupSync();

	if (index != 0)
		return;

	float4 a = 0.0, b = 0.0, c = 0.0, d = 0.0, e = 0.0, f = 0.0, g = 0.0, h = 0.0;
	[unroll] for (uint i = 0; i < 9; ++i)
	{
		a += gA[i];
		b += gB[i];
		c += gC[i];
		d += gD[i];
		e += gE[i];
		f += gF[i];
		g += gG[i];
		h += gH[i];
	}
	MeterOut[0] = a / 9.0;  // lit (pre-composite) rgb, Masks.z
	MeterOut[1] = b / 9.0;  // albedo rgb, screen AO visibility
	MeterOut[2] = c / 9.0;  // normal (mean, not renormalised), glossiness
	MeterOut[3] = d / 9.0;  // camera-relative position, depth
	MeterOut[4] = e / 9.0;  // N.L, shadow mask, contact shadow, cloud shadow
	MeterOut[5] = f / 9.0;  // terrain shadow, weather fog, product of all six, N.L x shadow mask
	MeterOut[6] = g / 9.0;  // (52e) direct part x direct keep, direct keep, ambient keep, ambient part x ambient keep (YCoCg Y)
	MeterOut[7] = float4(float2(centre), SharedData::BufferDim.xy);
	// The single centre pixel (last-frame raw, for comparison with 52a-52c): shadow mask, linear depth.
	MeterOut[10] = float4(gE[4].y, SharedData::GetScreenDepth(gD[4].w), float(MeterFlags), 0.0);
	MeterOut[11] = h / 9.0;  // (52e) albedo / max(1 - R, 0.05) rgb, YCoCg Y of R
}
