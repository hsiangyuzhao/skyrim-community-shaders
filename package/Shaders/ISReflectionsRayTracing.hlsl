#include "Common/Color.hlsli"
#include "Common/DummyVSTexCoord.hlsl"
#include "Common/FrameBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/VR.hlsli"
#if !defined(VR)
#	include "Common/GBuffer.hlsli"  // (52f) SSRT tracer: back-face test
#endif

typedef VS_OUTPUT PS_INPUT;

struct PS_OUTPUT
{
	float4 Color : SV_Target0;
};

#if defined(PSHADER)
SamplerState NormalSampler : register(s0);
SamplerState ColorSampler : register(s1);
SamplerState DepthSampler : register(s2);
SamplerState AlphaSampler : register(s3);

Texture2D<float4> NormalTex : register(t0);
Texture2D<float4> ColorTex : register(t1);
Texture2D<float4> DepthTex : register(t2);
Texture2D<float4> AlphaTex : register(t3);

cbuffer PerGeometry : register(b2)
{
	float4 SSRParams : packoffset(c0);  // fReflectionRayThickness in x, fReflectionMarchingRadius in y, fAlphaWeight in z, 1 / fReflectionMarchingRadius in w
	float3 DefaultNormal : packoffset(c1);
};

static const int iterations = 64.0;
static const int binaryIterations = ceil(log2(iterations));

static const float rayLength = 1.0;

float2 ConvertRaySample(float2 raySample, uint eyeIndex)
{
	return FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(Stereo::ConvertToStereoUV(raySample, eyeIndex));
}

float2 ConvertRaySamplePrevious(float2 raySample, uint eyeIndex)
{
	return FrameBuffer::GetPreviousDynamicResolutionAdjustedScreenPosition(Stereo::ConvertToStereoUV(raySample, eyeIndex));
}

// (52f) Water reflections (Water > Water Effects > Water Reflections; runtime switches, SharedData::Batch39Flags bits named
// here, SharedData.hlsli untouched; Batch39Engine::ShaderFlag::WaterRefl*):
//   Tracer = SSRT: Screen Space Ray Tracing's Hi-Z march and hit validation (Common/SSRTHiZRaymarch.hlsli) replace the
//     64-step linear march below, in the same slot with the same float4(colour, confidence) output; flat water normal, one
//     deterministic mirror ray per pixel, no denoiser. Origin from the bound (water) depth, march on SSRT's opaque-only Hi-Z
//     (t99, no water in it), colour from the engine's ColorTex as the vanilla tracer. Vanilla: the code below, unchanged.
//   Sky Counts as a Hit: a ray that reaches the far plane over on-screen sky returns that sky colour (52g: with its fog while Fog in Water Reflections is on; ColorTex is not fogged yet).
//   Debug view "Water Reflection Source": the hit colour is replaced by green (screen hit) / cyan (sky hit).
static const uint kWaterReflFogFlag = (1u << 7);  // (52g) Fog in Water Reflections: hits get ISSAOComposite's fog of their pixel
static const uint kWaterReflSSRTFlag = (1u << 8);
static const uint kWaterReflSkyHitFlag = (1u << 9);
static const uint kWaterReflFadeShift = 10u;  // 2 bits: 0 Vanilla 45 deg, 1 Upstream, 2 Fresnel Only (Water.hlsl)
static const uint kWaterReflDebugFlag = (1u << 12);

uint WaterReflFlags()
{
	return SharedData::Batch39Flags;
}

#	if defined(EXP_HEIGHT_FOG)
// (52g) Fog in Water Reflections. This pass runs before ISSAOComposite (the 52f first-run log: water stencil, this SSR, then the
// fog, then the water surface), so ColorTex is the unfogged scene: the hit colours (screen and sky hits) get the fog their pixel gets
// on screen (WaterReflectionFog::FogScreenColor, ISSAOComposite's call with its constants of the previous frame).
#		define SampColorSampler ColorSampler
#		include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#		if defined(IBL)
#			include "IBL/IBL.hlsli"
#		endif
#		include "Common/WaterReflectionFog.hlsli"
#	endif

/// (52g) A hit's screen colour as it will look after the fog (Fog in Water Reflections; unchanged while off, indoors, without a sky or
/// while the height fog is off: then ISSAOComposite does not fog the sky either).
float3 WaterReflFogHit(float3 a_color, float2 a_uv, float a_depth, uint eyeIndex, uint flags)
{
	float3 color = a_color;
#	if defined(EXP_HEIGHT_FOG)
	[branch] if ((flags & kWaterReflFogFlag) && SharedData::exponentialHeightFogSettings.enabled && !SharedData::InInterior)
		color = WaterReflectionFog::FogScreenColor(a_color, a_uv, a_depth, eyeIndex);
#	endif
	return color;
}

#	if !defined(VR)
// (52f) Bound by WaterReflections::OnDraw for this draw only while the SSRT tracer can run (else Active reads 0).
Texture2D<unorm float3> WaterNormalRoughness : register(t98);  // the G-buffer normal / roughness SSRT reads (back-face test)
Texture2D<float> DepthTextureMips : register(t99);             // SSRT's Hi-Z pyramid (this frame, opaque only)
struct WaterSSRTParams
{
	uint Active;     // 1 = the Hi-Z was built this frame and the SSRT tracer is selected
	uint MaxMips;    // top Hi-Z level built this frame
	uint MaxSteps;   // traversal iterations
	float Thickness; // hit validation thickness (game units; SSRT's own)
};
StructuredBuffer<WaterSSRTParams> WaterSSRT : register(t103);

void GetNormalRoughness(uint2 dtid, out float3 normal, out float roughness)
{
	float3 normalGlossiness = WaterNormalRoughness[dtid];
	normal = GBuffer::DecodeNormal(normalGlossiness.xy);
	roughness = 1.0f - normalGlossiness.z;
}

#		define SSRT_OPTION_INVERTED_DEPTH 0
#		define SSRT_FLOAT_MAX 3.402823466e+38
#		define SSRT_DEPTH_HIERARCHY_MAX_MIP ((int)WaterSSRT[0].MaxMips)
#		define SSRT_SELF_HIT_TEXELS 2.f
#		include "Common/SSRTHiZRaymarch.hlsli"

static const float3 kWaterReflDebugScreenHit = float3(0.0, 0.8, 0.0);
static const float3 kWaterReflDebugSkyHit = float3(0.0, 0.8, 0.8);

/// The screen colour at a hit, as the vanilla tracer takes it (+ the engine's alpha history term).
float3 WaterSSRTScreenColor(float3 a_hit, uint eyeIndex, uint flags)
{
	float3 color = ColorTex.SampleLevel(ColorSampler, ConvertRaySample(a_hit.xy, eyeIndex), 0).xyz;
	color = WaterReflFogHit(color, a_hit.xy, a_hit.z, eyeIndex, flags);  // (52g)

	float4 positionWS = float4(float2(a_hit.x, 1.0 - a_hit.y) * 2.0 - 1.0, a_hit.z, 1.0);
	positionWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;
	positionWS.w = 1.0;
	float2 cameraMotionVector = MotionBlur::GetSSMotionVector(positionWS, positionWS, eyeIndex);
	float2 reprojectedRaySample = a_hit.xy + cameraMotionVector;
	float4 alpha = 0.0;
	if (!FrameBuffer::IsOutsideFrame(reprojectedRaySample.xy))
		alpha = float4(AlphaTex.SampleLevel(AlphaSampler, ConvertRaySamplePrevious(reprojectedRaySample.xy, eyeIndex), 0).xyz, 1.0);
	return color + SSRParams.z * alpha.xyz * alpha.w;
}

/// (52f) The SSRT tracer: float4(colour, confidence), 0 = nothing found (the water uses its cubemap).
/// (53e) a_skyHit: the result is a sky hit (Sky Counts as a Hit), for the chain's pixel-share readout.
float4 WaterSSRTReflectionKind(float2 uv, float depth, float3 reflectionDirection, uint eyeIndex, uint flags, out bool a_skyHit)
{
	a_skyHit = false;
	// The render extent, as SSRT's ray march computes it (its Hi-Z grid).
	const uint2 screenSizeTexels = uint2(SharedData::BufferDim.xy * FrameBuffer::DynamicResolutionParams1.xy);
	const float2 screenSize = float2(screenSizeTexels);
	const float thickness = WaterSSRT[0].Thickness;

	// Screen-space direction of origin + t R at t = 0 (d(ndc)/dt x w; upstream #2847's analytic form): exact for any
	// projection, no second point to project.
	const float4 clipDirection = mul(FrameBuffer::CameraProj[eyeIndex], float4(reflectionDirection, 0.0));
	const float3 ndcPosition = float3(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), depth);
	float3 screenDirection = clipDirection.xyz - ndcPosition * clipDirection.w;
	screenDirection.xy *= float2(0.5, -0.5);
	const float lengthSquared = dot(screenDirection, screenDirection);
	screenDirection *= rsqrt(max(lengthSquared, 1e-20));  // degenerate: no advance, a miss

	bool validHit;
	uint iterations;
	const float3 hit = SSRT_HierarchicalRaymarch(float3(uv, depth), screenDirection, true, screenSize, 0, 0.0, thickness, WaterSSRT[0].MaxSteps, validHit, iterations);
	const float3 directionWS = mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(reflectionDirection, 0.0)).xyz;
	const bool debugView = (flags & kWaterReflDebugFlag) != 0;

	float4 result = 0.0;
	float confidence = 0.0;
	[branch] if (validHit)
	{
		float occlusion;
		confidence = SSRT_ValidateHit(hit, uv, directionWS, screenSize, thickness, eyeIndex, occlusion);
		[branch] if (confidence > 0.0)
			result = float4(debugView ? kWaterReflDebugScreenHit : WaterSSRTScreenColor(hit, eyeIndex, flags), confidence);
	}

	// Sky Counts as a Hit: the march reached the far plane (a mip-0 "hit" on a far-plane texel, or the far-plane exit) on screen,
	// over sky: nothing in the depth buffer blocks the ray there, and that pixel shows the sky in (very nearly) this direction,
	// (52g: ColorTex precedes the image-space fog; WaterReflFogHit adds it). Not indoors / without a sky, not for rays going down (underwater).
	[branch] if (!(confidence > 0.0) && (flags & kWaterReflSkyHitFlag) && !SharedData::InInterior && !SharedData::HideSky && directionWS.z > 0.0 &&
				 all(hit.xy >= 0.0) && all(hit.xy <= 1.0) && hit.z >= 1.0 - 1e-4)
	{
		const float skyDepth = SSRT_LoadDepth(int2(screenSize * hit.xy), 0);
		[branch] if (skyDepth >= 1.0 - 1e-4)
		{
			// A wider border band than for screen hits (5% of the height), so the hand-over to the cubemap sky at the screen edge
			// is a gradient, not a seam.
			const float2 band = 0.05 * float2(screenSize.y / screenSize.x, 1.0);
			const float2 border = smoothstep(0.0, band, hit.xy) * (1.0 - smoothstep(1.0 - band, 1.0, hit.xy));
			const float3 skyColor = debugView ? kWaterReflDebugSkyHit : WaterReflFogHit(ColorTex.SampleLevel(ColorSampler, ConvertRaySample(hit.xy, eyeIndex), 0).xyz, hit.xy, skyDepth, eyeIndex, flags);  // (52g) fogged as on screen
			result = float4(skyColor, border.x * border.y);
			a_skyHit = true;
		}
	}
	return result;
}

float4 WaterSSRTReflection(float2 uv, float depth, float3 reflectionDirection, uint eyeIndex, uint flags)
{
	bool skyHit;
	return WaterSSRTReflectionKind(uv, depth, reflectionDirection, eyeIndex, flags, skyHit);
}

// (53e) Water Reflection Chain: Dynamic Cubemaps' capture (t115-t117) and the chain's layers (cubemap march, composition, readout).
#		include "Common/WaterReflectionCapture.hlsli"
#		include "Common/WaterReflectionChain.hlsli"
#		include "Common/WaterReflectionRT.hlsli"  // (53f) layer (1): the ray-traced hit
#	endif

float4 GetReflectionColor(
	float3 projReflectionDirection,
	float3 projPosition,
	uint eyeIndex)
{
	float3 prevRaySample;
	float3 raySample = projPosition;

	for (int i = 0; i < iterations; i++) {
		prevRaySample = raySample;
		raySample = projPosition + (float(i) / float(iterations)) * projReflectionDirection;

		if (FrameBuffer::IsOutsideFrame(raySample.xy))
			return 0.0;

		float iterationDepth = DepthTex.SampleLevel(DepthSampler, ConvertRaySample(raySample.xy, eyeIndex), 0).x;

		if (saturate((raySample.z - iterationDepth) / SSRParams.y) > 0.0) {
			float3 binaryMinRaySample = prevRaySample;
			float3 binaryMaxRaySample = raySample;
			float3 binaryRaySample = raySample;
			float depthThicknessFactor;

			for (int k = 0; k < binaryIterations; k++) {
				binaryRaySample = lerp(binaryMinRaySample, binaryMaxRaySample, 0.5);

				iterationDepth = DepthTex.SampleLevel(DepthSampler, ConvertRaySample(binaryRaySample.xy, eyeIndex), 0).x;

				// Compute expected depth vs actual depth
				depthThicknessFactor = 1.0 - saturate(abs(binaryRaySample.z - iterationDepth) / SSRParams.y);

				if (iterationDepth < binaryRaySample.z)
					binaryMaxRaySample = binaryRaySample;
				else
					binaryMinRaySample = binaryRaySample;
			}

			// Fade based on ray length
			float ssrMarchingRadiusFadeFactor = 1.0 - saturate(length(binaryRaySample - projPosition) / rayLength);

			float2 uvResultScreenCenterOffset = binaryRaySample.xy - 0.5;

#	ifdef VR
			float2 centerDistance = abs(uvResultScreenCenterOffset.xy * 2.0);

			// Make VR fades consistent by taking the closer of the two eyes
			// Based on concepts from https://cuteloong.github.io/publications/scssr24/
			float2 otherEyeUvResultScreenCenterOffset = Stereo::ConvertMonoUVToOtherEye(float3(binaryRaySample.xy, iterationDepth), eyeIndex).xy - 0.5;
			centerDistance = min(centerDistance, abs(otherEyeUvResultScreenCenterOffset * 2.0));
#	else
			float2 centerDistance = abs(uvResultScreenCenterOffset.xy * 2.0);
#	endif

			// Fade out around screen edges
			float centerDistanceFadeFactorX = smoothstep(0.0, 0.1, saturate(1.0 - centerDistance.x));
			float centerDistanceFadeFactorY = smoothstep(0.0, 0.5, saturate(1.0 - centerDistance.y));

			float fadeFactor = depthThicknessFactor * ssrMarchingRadiusFadeFactor * centerDistanceFadeFactorX * centerDistanceFadeFactorY;

			if (fadeFactor > 0.0) {
				float3 color = ColorTex.SampleLevel(ColorSampler, ConvertRaySample(binaryRaySample.xy, eyeIndex), 0).xyz;
				color = WaterReflFogHit(color, binaryRaySample.xy, iterationDepth, eyeIndex, WaterReflFlags());  // (52g) also for the vanilla tracer

				// Final sample to world-space
				float4 positionWS = float4(float2(binaryRaySample.x, 1.0 - binaryRaySample.y) * 2.0 - 1.0, iterationDepth, 1.0);
				positionWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionWS);
				positionWS.xyz = positionWS.xyz / positionWS.w;
				positionWS.w = 1.0;

				// Compute camera motion vector
				float2 cameraMotionVector = MotionBlur::GetSSMotionVector(positionWS, positionWS, eyeIndex);

				// Reproject alpha from previous frame
				float2 reprojectedRaySample = binaryRaySample.xy + cameraMotionVector;
				float4 alpha = 0.0;

				// Check that the reprojected data is within the frame
				if (!FrameBuffer::IsOutsideFrame(reprojectedRaySample.xy))
					alpha = float4(AlphaTex.SampleLevel(AlphaSampler, ConvertRaySamplePrevious(reprojectedRaySample.xy, eyeIndex), 0).xyz, 1.0);

				float3 reflectionColor = color + SSRParams.z * alpha.xyz * alpha.w;
				return float4(reflectionColor, fadeFactor);
			}

			return 0.0;
		}
	}

	return 0.0;
}

#	if !defined(VR)
static const float3 kWaterReflDebugMarchHit = float3(0.8, 0.0, 0.8);  // (53e) magenta: cubemap march
// (53f) the ray-traced layer: yellow (from the screen) / orange (material colour), WaterRT::kDebugOnScreen / kDebugOffScreen.

/// (53e) Water Reflection Chain (F11 > Water > Water Effects > Water Reflections, main switch on; t117 bound): one fallback chain, each
/// layer only fills what the previous ones left (Common/WaterReflectionChain.hlsli). Output float4(colour, alpha = the summed weights);
/// the rest (1 - alpha) is Water.hlsl's cubemap, chosen by parallax. While the chain is on, C++ forces Angle Fade = Fresnel Only.
float4 WaterReflectionChainMain(float2 uv, float depth, float3 viewPosition, float3 viewDirection, float3 reflectionDirection, uint2 pixel, uint eyeIndex, uint flags)
{
	const uint chainFlags = WaterCapture::Flags();
	const bool debugView = (flags & kWaterReflDebugFlag) != 0;
	const float3 directionWS = normalize(mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(reflectionDirection, 0.0)).xyz);

	// ---- (53f) layer (1): the ray-traced hit (WaterCapture::kFlagRT: t118 / t119 bound) ------------------------------------------------
	// RT first (default): it owns its hits (correct occlusion, objects off screen); "Screen First": the screen tracer owns its confident
	// hits and RT fills what it leaves. Debug: yellow = RT hit coloured from the screen, orange = RT hit with its material colour.
	const bool rtActive = WaterRT::Active();
	const bool screenFirst = rtActive && WaterRT::ScreenFirst();
	WaterReflectionChain::Layer rt;
	rt.color = 0.0;
	rt.conf = 0.0;
	float rtOnScreen = 0.0;
	float rtDistance = -1.0;  // (53h) the ray's answer for the clean march (-1 none, 0 sky, > 0 its hit distance)
	uint rtStatus = 0u;       // (53j) WaterRT::kStatus* (the readout)
	float rtRemembered = 0.0;  // (53p) the remembered colour's share (the clean path; the readout)
	const bool rtClean = rtActive && WaterRT::Clean();  // (53p) "Water: One Clean Path": no screen tracer, no march
	[branch] if (rtActive)
	{
		float4 rtWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, depth, 1.0));
		const bool rtFog = (flags & kWaterReflFogFlag) && SharedData::exponentialHeightFogSettings.enabled && !SharedData::InInterior;
		rt = WaterRT::Fetch(uv, rtWS.xyz / rtWS.w, directionWS, eyeIndex, flags, rtFog, debugView, rtOnScreen, rtDistance, rtStatus, rtRemembered);
	}
	// RT first and fully sure: nothing below can show, skip it.
	const bool rtOwns = rtClean || (rtActive && !screenFirst && rt.conf >= 0.999);  // (53p) clean: RT alone

	// ---- layer (2): the screen tracer (the 53d tracers, unchanged) -------------------------------------------------------------------
	WaterReflectionChain::Layer screen;
	bool skyHit = false;
	[branch] if (rtOwns)
	{
		screen.color = 0.0;
		screen.conf = 0.0;
	}
	else if ((flags & kWaterReflSSRTFlag) && WaterSSRT[0].Active)
	{
		const float4 r = WaterSSRTReflectionKind(uv, depth, reflectionDirection, eyeIndex, flags, skyHit);
		screen.color = r.xyz;
		screen.conf = r.w;
	}
	else
	{
		float4 reflectionPosition = float4(viewPosition + reflectionDirection, 1.0);
		float4 projReflectionPosition = mul(FrameBuffer::CameraProj[eyeIndex], reflectionPosition);
		projReflectionPosition /= projReflectionPosition.w;
		projReflectionPosition.xy = projReflectionPosition.xy * float2(0.5, -0.5) + float2(0.5, 0.5);
		const float3 projPosition = float3(uv, depth);
		const float3 projReflectionDirection = normalize(projReflectionPosition.xyz - projPosition) * rayLength;
		const float4 r = GetReflectionColor(projReflectionDirection, projPosition, eyeIndex);
		screen.color = (debugView && r.w > 0.0) ? kWaterReflDebugScreenHit : r.xyz;
		screen.conf = r.w;
	}
	// (53p) Reflection Owner: the screen tracer's hits in the owner palette (a sky hit = the sky).
	[branch] if (debugView && WaterCapture::OwnerView() && screen.conf > 0.0)
		screen.color = skyHit ? ReflectionOwner::kEngineSky : ReflectionOwner::kSSRT;

	// ---- layer (3): the cubemap march, where the layers before were not sure ---------------------------------------------------------
	float4 positionWS = float4(2.0 * float2(uv.x, 1.0 - uv.y) - 1.0, depth, 1.0);
	positionWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionWS);
	const float3 waterWS = positionWS.xyz / positionWS.w;  // camera-relative
	WaterReflectionChain::Layer march;
	march.color = 0.0;
	march.conf = 0.0;
	[branch] if ((chainFlags & WaterCapture::kFlagMarch) && !rtClean && saturate(screen.conf) < 0.999 && !(rtActive && saturate(rt.conf) + saturate(screen.conf) * (1.0 - saturate(rt.conf)) >= 0.999))
	{
		const bool fog = (flags & kWaterReflFogFlag) && SharedData::exponentialHeightFogSettings.enabled && !SharedData::InInterior;
		// (53h) "Cubemap March: Clean Edges": smooth confidence, silhouette / mixed-depth rejection, filtered colour, RT answers first.
		// (53j) "Off-screen Distant Reflections: Use Capture": a ray that found nothing counts as sky only where the capture also shows sky
		// (or never saw) that direction; where it holds geometry (past the ray's range, LOD the scene lacks) the march may answer.
		[branch] if (rtActive && rtDistance == 0.0 && (chainFlags & WaterCapture::kFlagDistantCapture) && (chainFlags & WaterCapture::kFlagCaptureValid))
		{
			const WaterCapture::Texel t = WaterCapture::Fetch(directionWS);
			if (t.weight >= WaterCapture::kMinWeight && length(t.P - WaterCapture::Params[0].CaptureOffset.xyz) < 0.5 * WaterCapture::FarDistance())
				rtDistance = -1.0;
		}
		[branch] if (chainFlags & WaterReflectionChain::kFlagMarchClean)
			march = WaterReflectionChain::MarchClean(waterWS, directionWS, eyeIndex, uv * SharedData::BufferDim.xy, fog, rtActive ? rtDistance : -1.0);
		else
			march = WaterReflectionChain::March(waterWS, directionWS, eyeIndex, uv * SharedData::BufferDim.xy, fog);
		if (debugView && march.conf > 0.0)
			march.color = WaterCapture::OwnerView() ? ReflectionOwner::kCubeMatched : kWaterReflDebugMarchHit;  // (53p) owner: cyan
	}

	float w1 = 0.0, w2, w3;
	float4 result;
	[branch] if (rtActive)
		result = WaterReflectionChain::Compose3(rt, screen, march, screenFirst, w1, w2, w3);
	else
		result = WaterReflectionChain::Compose(screen, march, w2, w3);

	// ---- the pixel-share readout (Diagnostics, while the debug view is on) ---------------------------------------------------------
	[branch] if (chainFlags & WaterCapture::kFlagCounter)
	{
		// The Angle Fade's weight on flat water (Water.hlsl's formula with the flat normal: the alignment term is 1).
		const uint fadeMode = (flags >> kWaterReflFadeShift) & 3u;
		const float pointing = dot(viewDirection, reflectionDirection);
		float fade = 1.0;
		[flatten] if (fadeMode == 0u)
			fade = min(1.0, pointing);
		else if (fadeMode == 1u)
			fade = sqrt(saturate(pointing * 0.5 + 0.5));
		// The engine cubemap's share of the water's cubemap (Water.hlsl's rule: hand-off / no sky -> 0, interiors -> 0 with the parallax
		// rule, no Dynamic Cubemaps -> 1).
		float engineWeight = 1.0;
		[branch] if (chainFlags & WaterCapture::kFlagDynamicCubemaps)
		{
			if (SharedData::HideSky || (SharedData::Batch39Flags & SharedData::Batch39Flag::WaterDynamicCubemapOnly) ||
				((chainFlags & (WaterCapture::kFlagParallax | WaterCapture::kFlagRTClean)) && SharedData::InInterior))
				engineWeight = 0.0;
			else
				engineWeight = WaterCapture::EngineWeight(waterWS, directionWS, chainFlags);
		}
		[branch] if (rtActive)
		{
			WaterReflectionChain::CountRT(pixel, w1, skyHit ? 0.0 : w2, skyHit ? w2 : 0.0, w3, fade, engineWeight);
			WaterReflectionChain::CountRTAnswer(pixel, rt.conf, rtOnScreen, rtStatus, rtRemembered);  // (53j) the "RT water" readout line
		}
		else
			WaterReflectionChain::Count(pixel, skyHit ? 0.0 : w2, skyHit ? w2 : 0.0, w3, fade, engineWeight);
	}
	return result;
}
#	endif

PS_OUTPUT main(PS_INPUT input)
{
	PS_OUTPUT psout;
	psout.Color = 0;

#	ifndef ENABLESSR
	// Disable SSR raymarch
	return psout;
#	endif

	uint eyeIndex = Stereo::GetEyeIndexFromTexCoord(input.TexCoord);
	float2 uv = input.TexCoord;
	float2 screenPosition = FrameBuffer::GetDynamicResolutionAdjustedScreenPosition(uv);

	uv = Stereo::ConvertFromStereoUV(uv, eyeIndex);

	[branch] if (NormalTex.Sample(NormalSampler, screenPosition).z <= 0)
	{
		return psout;
	}

	float3 viewNormal = DefaultNormal;

	float depth = DepthTex.SampleLevel(DepthSampler, screenPosition, 0).x;

	float4 positionVS = float4(float2(uv.x, 1.0 - uv.y) * 2.0 - 1.0, depth, 1.0);
	positionVS = mul(FrameBuffer::CameraProjInverse[eyeIndex], positionVS);
	positionVS.xyz = positionVS.xyz / positionVS.w;

	float3 viewPosition = positionVS.xyz;
	float3 viewDirection = normalize(viewPosition);

	float3 reflectionDirection = reflect(viewDirection, viewNormal);
	float viewAttenuation = saturate(dot(viewDirection, reflectionDirection));
	[branch] if (viewAttenuation < 0)
	{
		return psout;
	}

#	if !defined(VR)
	// (52f) Tracer = SSRT (the Hi-Z exists this frame): SSRT's march in this slot. The early-out above can never fire
	// (saturate() >= 0); here it fires where the water would not use the result anyway: rays turning back toward the camera
	// get weight 0 from the "Vanilla 45 deg" angle fade (Water.hlsl), so they are not traced while that fade is selected.
	const uint waterReflFlags = WaterReflFlags();
	// (53e) Water Reflection Chain on (t117 bound): the whole slot comes from the chain. Off: the 53d code below, unchanged.
	[branch] if (WaterCapture::Flags() & WaterCapture::kFlagChain)
	{
		psout.Color = WaterReflectionChainMain(uv, depth, viewPosition, viewDirection, reflectionDirection, uint2(input.Position.xy), eyeIndex, waterReflFlags);
		return psout;
	}
	[branch] if ((waterReflFlags & kWaterReflSSRTFlag) && WaterSSRT[0].Active)
	{
		[branch] if (((waterReflFlags >> kWaterReflFadeShift) & 3u) == 0u && dot(viewDirection, reflectionDirection) <= 0.0)
			return psout;
		psout.Color = WaterSSRTReflection(uv, depth, reflectionDirection, eyeIndex, waterReflFlags);
		return psout;
	}
#	endif

	float4 reflectionPosition = float4(viewPosition + reflectionDirection, 1.0);
	float4 projReflectionPosition = mul(FrameBuffer::CameraProj[eyeIndex], reflectionPosition);
	projReflectionPosition /= projReflectionPosition.w;
	projReflectionPosition.xy = projReflectionPosition.xy * float2(0.5, -0.5) + float2(0.5, 0.5);

	float3 projPosition = float3(uv, depth);
	float3 projReflectionDirection = normalize(projReflectionPosition.xyz - projPosition) * rayLength;

	psout.Color = GetReflectionColor(projReflectionDirection, projPosition, eyeIndex);
#	if !defined(VR)
	// (52f) Debug view "Water Reflection Source" with the vanilla tracer: its hits show as screen hits.
	[branch] if ((waterReflFlags & kWaterReflDebugFlag) && psout.Color.w > 0.0)
		psout.Color.xyz = kWaterReflDebugScreenHit;
#	endif

	return psout;
}
#endif
