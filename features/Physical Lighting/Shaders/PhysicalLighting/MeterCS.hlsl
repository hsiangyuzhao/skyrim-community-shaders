// (52a) Physical Lighting > Light Meter: the deferred buffers at the crosshair, written into float4 slots for a CPU readback. Only
// dispatched while the meter is on.
// (52d) Two passes into the same buffer:
//  - MeterMode 0 ("pre"), right before the deferred composite: the Lighting shader's own deferred output (direct + ambient + lamps
//    + emissive, x albedo; no specular, no reflections, no screen AO, no aerial perspective), Masks.z, albedo, and per pixel the
//    sun's visibility terms exactly as deferred Lighting multiplies them (N.L, the shadow mask, the contact / screen-space shadow
//    texture, cloud and terrain shadows, the weather fog's sun attenuation). Also the composite's screen AO.
// (52e) Also the reflectance target (t8): the albedo Vanilla Fresnel took out of the G-buffer (slot 11); the direct and ambient parts of
//    Lighting's output kept apart, in the YCoCg Y of Masks.z (slot 6).
//  - MeterMode 1 ("post"), after the composite: the final picture (luminance) and the direct specular.
// (52g) A spot instead of the centre 3x3: a disk at the centre of the rendered area (diameter = SpotRadius x 2 render pixels), read on a
//    grid of SampleStep pixels (at most 129 x 129 points) by one group of 64 threads. Pass 1 counts the disk and builds a histogram of
//    log2(view depth) of the usable pixels; its median is the spot's depth. Pass 2 sums the pixels that are not sky, not water (last
//    frame's water mask from the SSR's normal / mask target, or below the cell's water height), not skin (Masks.xy, written for skin
//    when Subsurface Scattering is loaded) and within DepthTolerance of the median depth. Every slot holds the mean over those N pixels,
//    so the CPU's ratios of means are ratios of sums (spec-batch52g.md); slot 12 adds the albedo-weighted visibility / N.L the sun
//    estimate needs over an area, slot 13 the per-pixel ratio measured / estimated (its spread across the spot), 14-15 the counts.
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
Texture2D<float4> MasksTexture : register(t3);            // x, y = skin (Subsurface Scattering), z = ambient luminance (DALC x amount + IBL, x albedo)
Texture2D<float4> SpecularTexture : register(t4);         // direct specular (post)
Texture2D<float> DepthTexture : register(t5);
Texture2D<float4> ShadowMaskTexture : register(t6);       // x = the sun's shadow visibility (engine / RT shadow mask)
Texture2D<float4> SsgiAoTexture : register(t7);           // the composite's AO input (1 - x = visibility), may be unbound
Texture2D<float4> ReflectanceTexture : register(t8);      // (52e) the reflectance target (Vanilla Fresnel: G-buffer albedo = base x (1 - R)), may be unbound
Texture2D<float4> WaterMaskTexture : register(t9);        // (52g) the water SSR's normal / mask target (z > 0 = water), last frame's; may be unbound

cbuffer MeterCB : register(b0)
{
	uint MeterMode;   // 0 = pre (before the composite), 1 = post
	uint MeterFlags;  // bit 0: AO texture bound; bit 1: the composite darkens direct light by sqrt(AO) (SSGI, not "AO Spares Direct");
	                  // bit 2 (52e): t8 bound; (52g) bit 3: t9 bound; bit 4: Masks.xy mark skin; bit 5: the direct part divides by the
	                  // Vanilla Fresnel albedo (slot 13's ratio); bit 6: WaterHeight valid
	float SpotRadius;      // (52g) render pixels
	uint SampleStep;       // (52g) pixels between grid points
	float DepthTolerance;  // (52g) relative to the median view depth
	float WaterHeight;     // (52g) absolute world z of the cell's water (bit 6)
	float SunScale;        // (52g) direct light per unit visibility (material multiplier x colour x atmosphere x S), last reading
	float LampScale;       // (52g) lamps (material multiplier x lamp sum x S), last reading
};

RWStructuredBuffer<float4> MeterOut : register(u0);

static const uint kThreads = 64;
static const uint kBins = 256;
static const float kLogDepthMin = 4.0;    // log2 of 16 units
static const float kLogDepthMax = 20.0;   // log2 of ~1M units
static const float kAlbedoFloor = 0.005;  // as PhysicalLightingMeterMath::kAlbedoFloor

groupshared uint gHistogram[kBins];
groupshared uint gTotal;
groupshared float gMedian;
groupshared float4 gAcc[12][kThreads];

int2 SpotCentre()
{
	const float2 centreUv = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(float2(0.5, 0.5));
	return int2(centreUv * SharedData::BufferDim.xy);
}

float LinearDepth(float a_depth)
{
	return SharedData::GetScreenDepth(a_depth);
}

float GBufferY(float3 c)
{
	return Color::RGBToYCoCg(c).x;
}

float LogDepthBin(float a_linearDepth)
{
	return saturate((log2(max(a_linearDepth, 1.0)) - kLogDepthMin) / (kLogDepthMax - kLogDepthMin)) * (kBins - 1);
}

/// Grid point a_index of the spot: false outside the disk or the buffer.
bool SpotPixel(uint a_index, uint a_side, int a_halfSide, int2 a_centre, out int2 a_pixel)
{
	const int2 offset = int2(int(a_index % a_side) - a_halfSide, int(a_index / a_side) - a_halfSide) * int(SampleStep);
	a_pixel = a_centre + offset;
	const float r = SpotRadius;
	return dot(float2(offset), float2(offset)) <= r * r && all(a_pixel >= 0) && all(a_pixel < int2(SharedData::BufferDim.xy));
}

/// 0 = usable, 1 = sky, 2 = water, 3 = skin.
uint Classify(int2 pixel, float depth, float3 positionWS)
{
	if (depth >= 0.999999)
		return 1u;
	if (MeterFlags & 8u) {
		const float2 uv = (float2(pixel) + 0.5) * SharedData::BufferDim.zw;
		uint w, h;
		WaterMaskTexture.GetDimensions(w, h);
		const float mask = WaterMaskTexture.Load(int3(int2(uv * float2(w, h)), 0)).z;
		if (mask > 1e-5)
			return 2u;
	}
	if ((MeterFlags & 64u) && positionWS.z + FrameBuffer::CameraPosAdjust[0].z < WaterHeight)
		return 2u;
	if (MeterFlags & 16u) {
		const float2 skin = MasksTexture.Load(int3(pixel, 0)).xy;
		if (skin.x > 0.0 || skin.y > 0.0)
			return 3u;
	}
	return 0u;
}

float3 PositionWS(int2 pixel, float depth)
{
	const float2 pixelUv = (float2(pixel) + 0.5) * SharedData::BufferDim.zw * FrameBuffer::DynamicResolutionParams2.xy;
	float4 positionWS = float4(2.0 * float2(pixelUv.x, 1.0 - pixelUv.y) - 1.0, depth, 1.0);
	positionWS = mul(FrameBuffer::CameraViewProjInverse[0], positionWS);
	return positionWS.xyz / positionWS.w;  // camera-relative, as Lighting's input.WorldPosition
}

[numthreads(8, 8, 1)] void main(uint3 gtid : SV_GroupThreadID) {
	const uint tid = gtid.y * 8 + gtid.x;
	const int2 centre = SpotCentre();
	const int halfSide = int(floor(SpotRadius / float(max(SampleStep, 1u))));
	const uint side = uint(2 * halfSide + 1);
	const uint count = side * side;

	if (MeterMode == 1) {
		// The final picture and the direct specular over the spot (sky excluded).
		float4 lit = 0.0, spec = 0.0;
		for (uint i = tid; i < count; i += kThreads) {
			int2 pixel;
			if (!SpotPixel(i, side, halfSide, centre, pixel))
				continue;
			if (DepthTexture.Load(int3(pixel, 0)) >= 0.999999)
				continue;
			lit += float4(max(MainTexture.Load(int3(pixel, 0)).rgb, 0.0), 1.0);
			spec += float4(max(SpecularTexture.Load(int3(pixel, 0)).rgb, 0.0), 1.0);
		}
		gAcc[0][tid] = lit;
		gAcc[1][tid] = spec;
		GroupMemoryBarrierWithGroupSync();
		[unroll] for (uint stride = kThreads / 2; stride > 0; stride >>= 1)
		{
			if (tid < stride) {
				gAcc[0][tid] += gAcc[0][tid + stride];
				gAcc[1][tid] += gAcc[1][tid + stride];
			}
			GroupMemoryBarrierWithGroupSync();
		}
		if (tid == 0) {
			MeterOut[8] = gAcc[0][0] / max(gAcc[0][0].w, 1.0);
			MeterOut[9] = gAcc[1][0] / max(gAcc[1][0].w, 1.0);
		}
		return;  // uniform: MeterMode is the same for the whole group
	}

	// ---- pre, pass 1: the disk's size and the usable pixels' depth histogram ----
	for (uint b = tid; b < kBins; b += kThreads)
		gHistogram[b] = 0;
	if (tid == 0)
		gTotal = 0;
	GroupMemoryBarrierWithGroupSync();
	uint total = 0;
	for (uint i = tid; i < count; i += kThreads) {
		int2 pixel;
		if (!SpotPixel(i, side, halfSide, centre, pixel))
			continue;
		++total;
		const float depth = DepthTexture.Load(int3(pixel, 0));
		if (Classify(pixel, depth, PositionWS(pixel, depth)) != 0u)
			continue;
		InterlockedAdd(gHistogram[uint(LogDepthBin(LinearDepth(depth)))], 1u);
	}
	InterlockedAdd(gTotal, total);
	GroupMemoryBarrierWithGroupSync();
	if (tid == 0) {
		uint usable = 0;
		for (uint k = 0; k < kBins; ++k)
			usable += gHistogram[k];
		float median = 0.0;
		uint running = 0;
		for (uint k2 = 0; k2 < kBins; ++k2) {
			const uint n = gHistogram[k2];
			if (n > 0 && running + n >= (usable + 1) / 2) {
				// Inside the bin, linearly by rank (the bins are 1/16 octave).
				const float within = (float((usable + 1) / 2 - running) - 0.5) / float(n);
				median = exp2(kLogDepthMin + (float(k2) + saturate(within)) / float(kBins - 1) * (kLogDepthMax - kLogDepthMin));
				break;
			}
			running += n;
		}
		gMedian = median;
	}
	GroupMemoryBarrierWithGroupSync();
	const float median = gMedian;

	// ---- pre, pass 2: sums over the used pixels ----
	float4 acc[12] = (float4[12])0;
	const float3 L = normalize(SharedData::DirLightDirection.xyz);
	for (uint i2 = tid; i2 < count; i2 += kThreads) {
		int2 pixel;
		if (!SpotPixel(i2, side, halfSide, centre, pixel))
			continue;
		const float depth = DepthTexture.Load(int3(pixel, 0));
		const float3 positionWS = PositionWS(pixel, depth);
		const uint kind = Classify(pixel, depth, positionWS);
		if (kind != 0u) {
			acc[10] += float4(0.0, kind == 1u ? 1.0 : 0.0, kind == 2u ? 1.0 : 0.0, kind == 3u ? 1.0 : 0.0);  // y sky, z water, w skin
			continue;
		}
		if (median <= 0.0 || abs(LinearDepth(depth) - median) > DepthTolerance * median)
			continue;  // a depth outlier (the edge of another object)

		const float3 lit = max(MainTexture.Load(int3(pixel, 0)).rgb, 0.0);
		const float3 albedo = AlbedoTexture.Load(int3(pixel, 0)).rgb;
		const float ambientY = MasksTexture.Load(int3(pixel, 0)).z;
		const float3 normalGlossiness = NormalRoughnessTexture.Load(int3(pixel, 0)).xyz;
		const float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);
		const float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse[0], float4(normalVS, 0)).xyz);

		// The sun's terms, as deferred Lighting applies them to the directional light (Lighting.hlsl, before dirDiffuseColor).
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
			terrain = TerrainShadows::GetTerrainShadow(positionWS + FrameBuffer::CameraPosAdjust[0].xyz, LinearSampler);
#endif
#if defined(CLOUD_SHADOWS)
			if (!SharedData::InMapMenu)
				cloud = CloudShadows::GetCloudShadowMult(positionWS, LinearSampler);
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
		const float albedoLum = Color::RGBToLuminance(albedo);
		const float mbao = Color::MultiBounceAO(albedoLum.xxx, ao).x;
		const float directKeep = (MeterFlags & 2u) ? sqrt(mbao) : 1.0;
		// (52e) In the YCoCg Y of Masks.z, the direct part and the ambient part kept apart.
		const float litY = GBufferY(lit);
		const float ambientPart = clamp(ambientY, 0.0, litY);
		const float restY = litY - ambientPart;

		// (52e) Vanilla Fresnel: the G-buffer albedo is base x vertex colour x (1 - R).
		float3 reflectance = 0.0;
		if (MeterFlags & 4u)
			reflectance = saturate(ReflectanceTexture.Load(int3(pixel, 0)).rgb);
		const float3 albedoVf = albedo / max(1.0 - reflectance, 0.05);
		const float aG = GBufferY(albedo);
		const float aVf = GBufferY(albedoVf);

		// (52g) Per pixel: the light that reaches it (direct part over its albedo + ambient part over the G-buffer albedo) over what the
		// last reading's model gives it (sun per unit visibility x its visibility + lamps + its ambient) - flat on an evenly lit, well
		// modelled surface; its spread across the spot is the "uneven surface" note.
		const float aD = (MeterFlags & 32u) ? aVf : aG;
		const float ambientIrradiance = ambientPart / max(aG, kAlbedoFloor);
		const float measuredPixel = restY / max(aD, kAlbedoFloor) + ambientIrradiance;
		const float estimatedPixel = SunScale * visibility + LampScale + ambientIrradiance;
		const float ratio = estimatedPixel > 1e-8 ? measuredPixel / estimatedPixel : 0.0;

		acc[0] += float4(lit, ambientY);
		acc[1] += float4(albedo, ao);
		acc[2] += float4(normalWS, normalGlossiness.z);
		acc[3] += float4(positionWS, depth);
		acc[4] += float4(nl, shadowMask, contact, cloud);
		acc[5] += float4(terrain, fog, visibility, nl * shadowMask);
		acc[6] += float4(restY * directKeep, directKeep, mbao, ambientPart * mbao);
		acc[7] += float4(albedoVf, GBufferY(reflectance));
		acc[8] += float4(aG * visibility, aVf * visibility, aG * nl, aVf * nl);
		acc[9] += float4(aG, aVf, ratio, ratio * ratio);
		acc[10].x += 1.0;
		acc[11] += float4(estimatedPixel > 1e-8 ? 1.0 : 0.0, 0.0, 0.0, 0.0);
	}
	[unroll] for (uint a2 = 0; a2 < 12; ++a2)
		gAcc[a2][tid] = acc[a2];
	GroupMemoryBarrierWithGroupSync();
	if (tid != 0)
		return;
	// Thread 0 adds the 64 partial sums (a loop: a 12-wide tree unrolled took fxc 10 s).
	[loop] for (uint t = 1; t < kThreads; ++t)
	{
		[unroll] for (uint a3 = 0; a3 < 12; ++a3)
			acc[a3] += gAcc[a3][t];
	}
	[unroll] for (uint a4 = 0; a4 < 12; ++a4)
		gAcc[a4][0] = acc[a4];

	const float used = gAcc[10][0].x;
	const float inv = 1.0 / max(used, 1.0);
	MeterOut[0] = gAcc[0][0] * inv;  // lit (pre-composite) rgb, Masks.z
	MeterOut[1] = gAcc[1][0] * inv;  // albedo rgb, screen AO visibility
	MeterOut[2] = gAcc[2][0] * inv;  // normal (mean, not renormalised), glossiness
	MeterOut[3] = gAcc[3][0] * inv;  // camera-relative position, depth
	MeterOut[4] = gAcc[4][0] * inv;  // N.L, shadow mask, contact shadow, cloud shadow
	MeterOut[5] = gAcc[5][0] * inv;  // terrain shadow, weather fog, product of all six, N.L x shadow mask
	MeterOut[6] = gAcc[6][0] * inv;  // (52e) direct part x direct keep, direct keep, ambient keep, ambient part x ambient keep (YCoCg Y)
	MeterOut[7] = float4(float2(centre), SharedData::BufferDim.xy);
	// The centre pixel (last-frame raw, for comparison with 52a-52c): shadow mask, linear depth.
	const float centreDepth = DepthTexture.Load(int3(centre, 0));
	MeterOut[10] = float4(saturate(ShadowMaskTexture.Load(int3(centre, 0)).x), LinearDepth(centreDepth), float(MeterFlags), 0.0);
	MeterOut[11] = gAcc[7][0] * inv;  // (52e) albedo / max(1 - R, 0.05) rgb, YCoCg Y of R
	// (52g) The sun estimate over an area: sum(albedo x visibility) / sum(albedo), for the G-buffer and the Vanilla Fresnel albedo; same for N.L.
	const float4 w = gAcc[9][0];
	const float4 v = gAcc[8][0];
	MeterOut[12] = float4(v.x / max(w.x, 1e-8), v.y / max(w.y, 1e-8), v.z / max(w.x, 1e-8), v.w / max(w.y, 1e-8));
	// (52g) used N, all M, the ratio's mean and mean square (over the pixels it was defined for)
	const float ratioCount = max(gAcc[11][0].x, 1.0);
	MeterOut[13] = float4(used, float(gTotal), w.z / ratioCount, w.w / ratioCount);
	// (52g) sky, water, skin; median view depth
	MeterOut[14] = float4(gAcc[10][0].y, gAcc[10][0].z, gAcc[10][0].w, median);
	MeterOut[15] = float4(SpotRadius, float(SampleStep), ratioCount, 0.0);
}
