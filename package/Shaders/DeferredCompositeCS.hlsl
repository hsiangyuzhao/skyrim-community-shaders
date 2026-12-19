
#include "Common/Color.hlsli"
#include "Common/FrameBuffer.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/PhysicalLighting.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "Common/VR.hlsli"

Texture2D<float3> SpecularTexture : register(t0);
Texture2D<unorm float3> AlbedoTexture : register(t1);
Texture2D<unorm float3> NormalRoughnessTexture : register(t2);
Texture2D<float3> MasksTexture : register(t3);

RWTexture2D<float4> MainRW : register(u0);
RWTexture2D<float4> NormalTAAMaskSpecularMaskRW : register(u1);
RWTexture2D<float2> MotionVectorsRW : register(u2);
Texture2D<float> DepthTexture : register(t4);

#if defined(DYNAMIC_CUBEMAPS)
Texture2D<float3> ReflectanceTexture : register(t5);
TextureCube<float3> EnvTexture : register(t6);
TextureCube<float3> EnvReflectionsTexture : register(t7);

SamplerState LinearSampler : register(s0);
#endif

#if defined(SKYLIGHTING)
#	include "Skylighting/Skylighting.hlsli"

Texture3D<sh2> SkylightingProbeArray : register(t8);
Texture2DArray<float3> stbn_vec3_2Dx1D_128x128x64 : register(t9);

#endif

#if defined(SSGI)
Texture2D<float4> SsgiAoTexture : register(t10);
Texture2D<float4> SsgiYTexture : register(t11);
Texture2D<float4> SsgiCoCgTexture : register(t12);
Texture2D<float4> SsgiSpecularTexture : register(t13);

void SampleSSGI(uint2 pixCoord, float3 normalWS, out float ao, out float3 il)
{
	ao = 1 - SsgiAoTexture[pixCoord].x;
	float4 ssgiIlYSh = SsgiYTexture[pixCoord];
	// without ZH hallucination
	// float ssgiIlY = SphericalHarmonics::FuncProductIntegral(ssgiIlYSh, SphericalHarmonics::EvaluateCosineLobe(normalWS));
	float ssgiIlY = SphericalHarmonics::SHHallucinateZH3Irradiance(ssgiIlYSh, normalWS);
	float2 ssgiIlCoCg = SsgiCoCgTexture[pixCoord].xy;
	il = max(0, Color::YCoCgToRGB(float3(ssgiIlY, ssgiIlCoCg)));
}

#	if defined(RT_SPECOCC)
// (49a) RT Specular Occlusion (Ray Tracing > Ambient Occlusion): this frame's blurred RTAO bent normal (RTSpecOccCS) and its switch
// (RayTracing::BindSpecOccComposite). The define is set only while the switch is on: without it this file compiles as in 48n.
#		include "RayTracing/RTSpecOcc.hlsli"
Texture2D<unorm float4> RTSpecOccTexture : register(t21);
cbuffer RTSpecOccCB : register(b2)
{
	uint RTSpecOccOn;  // t21 holds this frame's data (else the scalar specular AO below, as 48n)
	float RTSpecOccStrength;
	float2 RTSpecOccPad;
};
#	endif

void SampleSSGISpecular(uint2 pixCoord, sh2 lobe, out float ao, out float3 il, in float3 normal, in float3 view, in float roughness)
{
	ao = 1 - SsgiAoTexture[pixCoord].x;
	float NdotV = dot(normal, view);
	ao = Color::SpecularAOLagarde(saturate(NdotV), ao, roughness);
#	if defined(RT_SPECOCC)
	// (49a) The share of the reflection cone inside the visibility cone (bent normal, final AO) replaces the scalar term where the
	// direction is trusted (RTSpecOcc.hlsli); the scalar term stays the fallback (no data, nearly closed, rough surfaces).
	[branch] if (RTSpecOccOn != 0u)
		ao = RTSpecOcc::Occlusion(RTSpecOccTexture[pixCoord], 1 - SsgiAoTexture[pixCoord].x, ao, normal, reflect(view, normal), roughness, RTSpecOccStrength);
#	endif
	// Write the out parameter unconditionally at entry: in the SSRT permutation with
	// EnableSpecular off, no branch below ever assigned it, so the caller consumed an
	// uninitialised value. Single assignment, single exit - no early return that fxc's
	// dead-code elimination could fold away.
	il = 0;
#	if defined(SSRT)
	// SSRT owns the specular path in this permutation; the SSGI specular IL below is not
	// compiled in, so il stays 0 whether EnableSpecular is on or off.
#	else
	float4 ssgiIlYSh = SsgiYTexture[pixCoord];
	float ssgiIlY = SphericalHarmonics::FuncProductIntegral(ssgiIlYSh, lobe);
	float2 ssgiIlCoCg = SsgiCoCgTexture[pixCoord].xy;

	// pi to compensate for the /pi in specularLobe
	// i don't think there really should be a 1/PI but without it the specular is too strong
	// reflectance being ambient reflectance doesn't help either
	il = max(0, Color::YCoCgToRGB(float3(ssgiIlY, ssgiIlCoCg / Math::PI)));

	// HQ spec
	float4 hq_spec = SsgiSpecularTexture[pixCoord];
	ao *= 1 - hq_spec.a;
	il += hq_spec.rgb;
#	endif
}
#endif

#if defined(IBL)
#	if !defined(DYNAMIC_CUBEMAPS)
#		undef IBL
#	else
#		define IBL_DEFERRED
#		include "IBL/IBL.hlsli"
#	endif
#endif

#if defined(SSRT)
Texture2D<float4> SSRTexture : register(t16);
// (ambient reinjection) Spatially smoothed SSRT diffuse hit confidence, written by
// ssrt_diffuse_composite.hlsl earlier in the same frame (Deferred::DeferredPasses calls
// DrawSSRTDiffuse before this dispatch). R8_UNORM, so a read is a [0,1] value by
// construction and needs no finiteness test of its own; the write side is covered by the
// G2 sanitisation the ray march already applies to the channel it comes from.
Texture2D<float> SSRTConfidenceTexture : register(t19);
// (batch 36f) kPOST_ZPREPASS_COPY: the depth the SSRT ray march and NRD's viewZ guide are built
// from, bound so the distance limit below classifies a pixel exactly as they do. t4 above can be
// Terrain Blending's 16-bit depth, which is too coarse at distance for that.
Texture2D<float> SSRTDepthTexture : register(t20);
#	include "NRD/NRDReblurSH.hlsli"

// (batch 36f) Written by ScreenSpaceRayTracing right before this dispatch, i.e. *after* the
// specular chain has run -- which is what makes it possible to tell this shader whether t16 holds
// REBLUR's packed output this frame (fold) or linear radiance (separate unpack pass, SVGF, Off, or
// a REBLUR fallback). SharedData is uploaded long before the chain runs, so it cannot carry that.
cbuffer SSRTCompositeCB : register(b1)
{
	uint SSRTSpecularPacked;  // t16 is REBLUR's YCoCg layout: unpack it here
	uint SSRTSpecularCap;     // distance limit active on the specular chain
	float SSRTCapStart;       // fade start, NRD viewZ units (game units)
	float SSRTCapEnd;         // limit; at or beyond it the cubemap is used alone
};

// Same expression as SSRT_NRDViewZ (ssrt_common.hlsli) / prepareNRDGuides.cs.hlsl.
float SSRTCompositeViewZ(float screenDepth)
{
	if (screenDepth >= 1.0 - 1e-6 || screenDepth <= 0.0)
		return 3.402823466e+38;
	return (SharedData::CameraData.w / (-screenDepth * SharedData::CameraData.z + SharedData::CameraData.x));
}
#endif

// The ambient separation further down has two consumers, and only one of them is SSGI:
//
//  * SSGI needs the ambient MAIN already contains taken back out so it can shape it with
//    its own albedo-tinted MultiBounceAO and re-add it (the "F-A" mechanism -- the
//    estimate, then the subtract/re-add pair);
//  * SSRT's confidence-guided ambient reinjection needs the same reconstruction so it can
//    re-add only the fraction its rays did *not* resolve.
//
// features/Screen Space GI and features/Screen Space Ray Tracing are both non-CORE feature
// folders, so "SSRT installed, SSGI not" is a shipping configuration and the reconstruction
// has to exist there too. Hoisting the shared half out of the SSGI gate is the only way to
// get that without a second copy of the IBL-aware estimate, and that estimate is the one
// piece of this file a pure-SSGI user depends on being exactly right.
//
// Nothing inside the hoisted region is changed by the hoist. In an SSGI build the
// `#if defined(SSGI)` islands hold the ssgiAo / ssgiIl / multiBounceAO code verbatim and
// `ambientKeep` is a compile-time 1.0 without SSRT, so an SSGI permutation emits what it
// emitted before.
#if defined(SSGI) || defined(SSRT)
#	define COMPOSITE_AMBIENT_SEPARATION
#endif

// Skylighting's diffuse visibility is needed by the ambient estimate's IBL term. Computed once per
// pixel where it is compiled in - a plain SSGI build without IBL must not pay for a probe fetch
// nothing reads. IBL is #undef'd above without DYNAMIC_CUBEMAPS, so inside an IBL build this
// condition is exactly IBL.hlsli's own `SKYLIGHTING && !INTERIOR` and the GetIBLColor overload
// always lines up.
#if defined(SKYLIGHTING) && defined(DYNAMIC_CUBEMAPS) && !defined(INTERIOR) && defined(IBL)
#	define COMPOSITE_AMBIENT_SKY
#endif

// (49h) Composite fixes (DynamicCubemaps::BindCompositeConstants; unbound = all zero = 49g):
//  bit 0 "Reflection Brightness Fix" (F11 > Materials > Dynamic Cubemaps): the cubemap reflection at the cubemap's own brightness,
//        as SSRT's miss fallback reads it, instead of its colour at 0.5 x weather ambient + IBL brightness; while the cubemap is
//        warming up (CubemapTrust < 1) it blends from the old formula with the weather ambient in Linear Lighting units.
cbuffer CompositeFixCB : register(b3)
{
	uint CompositeFixFlags;
	float CubemapTrust;  // 0 right after a load / an instant weather change, 1 once ~5 captures are in
	float2 CompositeFixPad;
};

bool ReflectionFixOn()
{
	return (CompositeFixFlags & 1u) != 0u;
}

// (52g) bit 1 "Reflection Tint Fix" (F11 > Materials > Dynamic Cubemaps > Reflections): with SSGI and SSRT both loaded, SSGI's specular
// indirect light is 0 by design (SSRT owns the specular path), but the recombination below still added half the cubemap's chroma
// (YCoCg CoCg) as "SSGI specular": a pure-chroma vector, clamped at 0 per channel, that tinted the composite's own cubemap reflection
// (past SSRT's distance limit, or where SSRT returned 0). On: the recombination is skipped in SSRT builds. Off: 52f.
bool ReflectionTintFixOn()
{
	return (CompositeFixFlags & 2u) != 0u;
}

#if defined(SSGI) && defined(RT_AO_DIRECT_OWNER)
#	include "Common/MicroShadow.hlsli"
// (A1 items 1 and 2) "AO: Ray Tracing Owns Direct-Light Occlusion" (F11 > Ray Tracing > Ambient Occlusion; RayTracing::BindAoDirectOwner).
// The define is set only while the switch is on (Deferred.cpp composite variants, precompiled with the others); without it this file
// compiles as in 54n. Where Ray Tracing answers the direct light's visibility at a pixel (the sun's traced area, faded over its hand-off
// band and after a load exactly as CombineCS fades the mask; interiors only with every lamp answered, see the C++), the AO texture no
// longer multiplies direct light: the RT shadow already holds that occluder (one owner per lighting term; AO is an indirect-only term,
// Jimenez et al. 2016 "Practical Realtime Strategies for Accurate Indirect Occlusion", Lagarde & de Rousiers 2014). Outside, the 54n
// sqrt(multi-bounce AO) stays (no RT answer there). The ambient re-add below keeps the full AO in both cases.
// Item 2 (flag bit 0): the contact AO (SSGI's contact term, t22: visibility, 1 = open) is occlusion below the ray tracer's resolution
// (RT ray start ~2 units, terrain and grass not in the scene): on direct light it becomes a directional micro-shadow by the sun's N.L
// (Brinck & Maximov 2016, "The Technical Art of Uncharted 4"; the aperture form of Chan 2018 that Skin and TruePBR use,
// Common/MicroShadow.hlsli), not a flat product. Interiors have no single light direction here: the flat sqrt(multi-bounce
// contact AO) is kept for them.
Texture2D<unorm float> RtAoContactTexture : register(t22);
cbuffer RtAoDirectOwnerCB : register(b4)
{
	float4 RtAoOwnerRect;  // camera-relative xy min / max of the traced sun area (CombineCB Rect); interiors: unused
	float4 RtAoOwnerBand;  // x hand-off band width, y owner fade (0 = nothing owned this frame), z 1 = interior (every pixel owned), w unused
	uint4 RtAoOwnerFlags;  // x bit 0: item 2 contact micro-shadows (t22 bound); yzw 0
};

float RtAoDirectOwner(float3 a_positionCR, float a_depth)
{
	float owner = 0.0;
	[branch] if (RtAoOwnerBand.y > 0.0 && a_depth < 1.0)
	{
		if (RtAoOwnerBand.z > 0.5) {
			owner = saturate(RtAoOwnerBand.y);
		} else {
			const float edge = min(min(a_positionCR.x - RtAoOwnerRect.x, RtAoOwnerRect.z - a_positionCR.x), min(a_positionCR.y - RtAoOwnerRect.y, RtAoOwnerRect.w - a_positionCR.y));
			owner = saturate(edge / max(RtAoOwnerBand.x, 1.0)) * saturate(RtAoOwnerBand.y);
		}
	}
	return owner;
}

/// The direct-light factor where Ray Tracing owns the pixel: 1, or (item 2) the contact AO's micro-shadow.
float3 RtAoOwnedDirectFactor(uint2 a_pixel, float3 a_linAlbedo, float3 a_normalWS)
{
	float3 factor = 1.0;
	[branch] if (RtAoOwnerFlags.x & 1u)
	{
		const float contactVis = saturate(RtAoContactTexture[a_pixel]);
		if (RtAoOwnerBand.z > 0.5) {
			factor = sqrt(Color::MultiBounceAO(a_linAlbedo, contactVis));
		} else {
			factor = MicroShadow::ApproximateDirectOcculusion(contactVis, saturate(dot(a_normalWS, SharedData::DirLightDirection.xyz)));
		}
	}
	return factor;
}
#endif

#if defined(PHYSICAL_SKY)
#	define PS_DEFERRED_RSRCS
#	define PS_DEFERRED_SAMPLERS
#	include "PhysicalSky/Common.hlsli"
// Texture3D<float4> TexApLut : register(t15);
// SamplerState SampSv : register(s2); 
#endif

[numthreads(8, 8, 1)] void main(uint3 dispatchID : SV_DispatchThreadID) {
	// Early exit if dispatch thread is outside screen bounds
	if (any(dispatchID.xy >= uint2(SharedData::BufferDim.xy)))
		return;

	float2 uv = float2(dispatchID.xy + 0.5) * SharedData::BufferDim.zw;
	uv *= FrameBuffer::DynamicResolutionParams2.xy;  // adjust for dynamic res

	uint eyeIndex = Stereo::GetEyeIndexFromTexCoord(uv);
	uv = Stereo::ConvertFromStereoUV(uv, eyeIndex);

	float3 normalGlossiness = NormalRoughnessTexture[dispatchID.xy];
	float3 normalVS = GBuffer::DecodeNormal(normalGlossiness.xy);

	float3 diffuseColor = MainRW[dispatchID.xy].xyz;
	float3 specularColor = SpecularTexture[dispatchID.xy];
	float3 albedo = AlbedoTexture[dispatchID.xy];

	float depth = DepthTexture[dispatchID.xy];
	float4 positionWS = float4(2 * float2(uv.x, -uv.y + 1) - 1, depth, 1);
	positionWS = mul(FrameBuffer::CameraViewProjInverse[eyeIndex], positionWS);
	positionWS.xyz = positionWS.xyz / positionWS.w;

	if (depth == 1.0)
		MotionVectorsRW[dispatchID.xy] = MotionBlur::GetSSMotionVector(positionWS, positionWS, eyeIndex);  // Apply sky motion vectors

	float glossiness = normalGlossiness.z;

	float3 linDiffuseColor = Color::IrradianceToLinear(diffuseColor);
	float3 normalWS = normalize(mul(FrameBuffer::CameraViewInverse[eyeIndex], float4(normalVS, 0)).xyz);

#if defined(COMPOSITE_AMBIENT_SEPARATION)

#	if defined(SSGI)
	float ssgiAo;
	float3 ssgiIl;
	SampleSSGI(dispatchID.xy, normalWS, ssgiAo, ssgiIl);
#	endif

	// Skylighting diffuse visibility, shared by every consumer below.
	//
	// ambientSkyVisibility: what the forward path (Lighting.hlsl:3230-3236) and the SSRT fallback
	//     (ssrt_raymarch.hlsl:602-612) attenuate with - upward-normal boost and MinDiffuseVisibility
	//     floor applied, so it can exceed 1. Reproduced verbatim; parity includes the quirks.
	//
	// Declared only where a consumer exists, so a build without IBL compiles to the same
	// instructions it did before this block was introduced.
#	if defined(IBL)
	float ambientSkyVisibility = 1.0;
#	endif
#	ifdef COMPOSITE_AMBIENT_SKY
	{
#		if defined(VR)
		float3 ambientPositionMS = positionWS.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#		else
		float3 ambientPositionMS = positionWS.xyz;
#		endif

		sh2 ambientSkylightingSH = Skylighting::sample(SharedData::skylightingSettings, SkylightingProbeArray, stbn_vec3_2Dx1D_128x128x64, dispatchID.xy, ambientPositionMS, normalWS);

		// Fold the lower hemisphere up, as the forward path and the fallback both do.
		float3 ambientFoldedNormal = normalize(float3(normalWS.xy, max(0, normalWS.z)));

		// (49h stage 1, S8) "Small Lighting Fixes": as forward Lighting (Lighting.hlsl SKYLIGHTING ambient): the real normal, no upward boost.
		const bool forwardParity = PhysLight::On(PhysLight::kSmallFixes);
		float rawVisibility = SphericalHarmonics::FuncProductIntegral(ambientSkylightingSH, SphericalHarmonics::EvaluateCosineLobe(forwardParity ? normalWS : ambientFoldedNormal)) / Math::PI;
		rawVisibility = saturate(rawVisibility);
		rawVisibility = lerp(1.0, rawVisibility, Skylighting::getFadeOutFactor(ambientPositionMS));

		ambientSkyVisibility = rawVisibility * (1.0 + saturate(normalWS.z) * (1.0 - SharedData::skylightingSettings.MinDiffuseVisibility));
		[flatten] if (forwardParity)
			ambientSkyVisibility = rawVisibility;
		ambientSkyVisibility = Skylighting::mixDiffuse(SharedData::skylightingSettings, ambientSkyVisibility);
	}
#	endif

	// A_est: this block's estimate of the ambient light MAIN already contains, subtracted back out
	// below. Only its LUMINANCE is corrected from the G-buffer (Masks.z), so its chroma has to be
	// built the way the forward path built it (Lighting.hlsl:3217-3252) or the difference survives
	// as an additive tint.
	float3 directionalAmbientColor = Color::Ambient(max(0, mul(SharedData::DirectionalAmbient, float4(normalWS, 1.0))));

#	if defined(IBL)
	// With Image Based Lighting loaded the forward ambient is not DALC at all: DALC is scaled by
	// DALCAmount (0.33 by default, Lighting.hlsl:3224) and an SH probe term is added on top
	// (:3245-3252). Estimating it as 100% DALC and no probe therefore got the chroma badly wrong -
	// about three times too much DALC, none of the probe - which is why the residual tint tracked
	// the IBL toggle. The UseStaticIBL branch at :3220 is gated on !inWorld, so it cannot apply to
	// the deferred world G-buffer and is deliberately not reproduced.
	[branch] if (SharedData::iblSettings.EnableDiffuseIBL != 0 &&
		(!SharedData::InInterior || SharedData::iblSettings.EnableInterior != 0)) {
		directionalAmbientColor *= SharedData::iblSettings.DALCAmount;

#		ifdef COMPOSITE_AMBIENT_SKY
		float3 iblColor = ImageBasedLighting::GetIBLColor(-normalWS, ambientSkyVisibility);
#		else
		float3 iblColor = ImageBasedLighting::GetIBLColor(-normalWS);
#		endif
		iblColor = Color::IrradianceToGamma(Color::Saturation(iblColor, SharedData::iblSettings.IBLSaturation) * SharedData::iblSettings.DiffuseIBLScale);

		// The forward path shapes only the DALC half with Skylighting's albedo-tinted MultiBounceAO
		// (Skylighting.hlsli:53, reached from Lighting.hlsl:3639 after :3633 has taken the probe
		// term back out) and re-adds the probe term unshaped at :3643. Mirroring that split is what
		// sets the DALC-to-probe ratio in the enclosed places where the tint was worst.
		float3 dalcPart = directionalAmbientColor * albedo;
#		ifdef COMPOSITE_AMBIENT_SKY
		dalcPart = Color::IrradianceToGamma(Color::IrradianceToLinear(dalcPart) *
			Color::MultiBounceAO(Color::IrradianceToLinear(albedo / Color::PBRLightingScale), ambientSkyVisibility));
#		endif

		directionalAmbientColor = dalcPart + iblColor * albedo;
	} else {
		directionalAmbientColor *= albedo;
	}
#	else
	directionalAmbientColor *= albedo;
#	endif

	directionalAmbientColor = Color::RGBToYCoCg(directionalAmbientColor);
	directionalAmbientColor.x = MasksTexture[dispatchID.xy].z;
	directionalAmbientColor = Color::YCoCgToRGB(directionalAmbientColor);
	directionalAmbientColor = max(0, directionalAmbientColor);

	// Fraction of the reconstructed ambient that survives into the frame. 1 everywhere the
	// SSRT ambient reinjection is not running, which is a compile-time constant without SSRT
	// and folds the multiply below away.
	float ambientKeep = 1.0;

#	if defined(SSRT)
	// Two mutually exclusive energy models, selected at runtime so toggling either one needs
	// no composite recompile (DiffuseMult is already gated on EnableDiffuse in
	// ScreenSpaceRayTracing::GetCommonBufferData).
	//
	// Legacy (AmbientReinjection == 0, and what every configuration did before this change):
	// SSRT diffuse drives the forward directional ambient to zero through AmbientMult, so
	// Masks.z arrives at ~0 and there is nothing left to separate. Overwriting Y with 0 does
	// NOT make the term zero, though: YCoCgToRGB(0, Co, Cg) is (Co - Cg, Cg, -Co - Cg), a pure
	// chroma vector built from A_est's chroma, and max(0, ...) keeps whichever channels came
	// out positive. The subtraction below would then take that residue out of MAIN, which
	// desaturates the SSRT path for no reason. Skip the separation instead.
	//
	// Reinjection (AmbientReinjection != 0): the forward ambient is *not* zeroed
	// (GetCommonBufferData pins AmbientMult to 1), so Masks.z carries a real luminance and the
	// reconstruction above is the honest vanilla+IBL ambient this pixel already received. The
	// SSRT diffuse composite has likewise already added its own conf-weighted radiance to MAIN.
	// Removing conf * A is what turns the two of them into one term instead of two:
	//
	//     MAIN = direct + A + sum_i conf_i * L_i / N        (before this pass)
	//     out  = direct + (1 - conf) * A + conf * Lbar      with conf = sum_i conf_i / N
	//                                                       and Lbar the conf-weighted mean
	//          = direct + lerp(A, Lbar, conf)
	//
	// i.e. exactly the ambient in the directions the rays could not resolve, plus exactly the
	// traced radiance in the directions they could. No direction is counted twice and none is
	// dropped. The ray march is what makes the pairing exact: in this mode it weights its
	// radiance by the same confidence it reports (ssrt_raymarch.hlsl), rather than emitting
	// full radiance for any hit that merely passed the validation threshold.
	//
	// AmbientReinjectionStrength scales only the removal, so 0 is a deliberately additive
	// GI mode and 1 is the energy-conserving one.
	[branch] if (SharedData::ssrtSettings.DiffuseMult > 0.0) {
		[branch] if (SharedData::ssrtSettings.AmbientReinjection != 0) {
			float ssrtConfidence = SSRTConfidenceTexture[dispatchID.xy];
			ambientKeep = saturate(1.0 - ssrtConfidence * SharedData::ssrtSettings.AmbientReinjectionStrength);
		} else {
			directionalAmbientColor = 0;
		}
	}
#	endif

	float maxScale = 1.0;
	if (directionalAmbientColor.x > 0.0)
		maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
	if (directionalAmbientColor.y > 0.0)
		maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
	if (directionalAmbientColor.z > 0.0)
		maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
	directionalAmbientColor *= maxScale;

	diffuseColor = max(0.0, diffuseColor - directionalAmbientColor);

	linDiffuseColor = Color::IrradianceToLinear(diffuseColor);

#	if defined(SSGI)
	float3 linAlbedo = Color::IrradianceToLinear(albedo / Color::PBRLightingScale);
#	endif

#	if defined(SSGI)
	float3 multiBounceAO = Color::MultiBounceAO(linAlbedo, ssgiAo);

#		if !defined(SSGI_AO_SPARES_DIRECT)
#			if defined(RT_AO_DIRECT_OWNER)
	// (A1 items 1 and 2) Ray Tracing owns this pixel's direct-light occlusion: the AO stays on the ambient re-add below only.
	const float rtAoOwner = RtAoDirectOwner(positionWS.xyz, depth);
	[branch] if (rtAoOwner > 0.0)
		linDiffuseColor *= lerp(sqrt(multiBounceAO), RtAoOwnedDirectFactor(dispatchID.xy, linAlbedo, normalWS), rtAoOwner);
	else
#			endif
		linDiffuseColor *= sqrt(multiBounceAO);
#		endif
	// (batch 37b, C-4) SSGI_AO_SPARES_DIRECT ("SSGI AO does not darken direct light", off by
	// default): what is left in linDiffuseColor here is MAIN minus the reconstructed ambient,
	// i.e. direct light (plus, with SSRT diffuse on, the traced bounce light SSRT already added,
	// which carries its own occlusion). Without the sqrt(AO) above, SSGI AO acts only on the
	// ambient term re-added below and on nothing else.
#	else
	// No SSGI occlusion signal in this build, so the shaping the separation exists to apply is the
	// identity and fxc folds it out. What is left of the subtract/re-add pair is
	// `diffuseColor - (1 - ambientKeep) * A`, exactly inverting the forward path's gamma-space
	// `diffuseColor += directionalAmbientColor`.
	const float3 multiBounceAO = 1.0;
#	endif

	diffuseColor = Color::IrradianceToGamma(linDiffuseColor);
	// `ambientKeep` multiplies in gamma space, i.e. on the same side of the transfer function
	// the forward path added the term on (Lighting.hlsl `diffuseColor += directionalAmbientColor`
	// with both operands gamma-encoded). That makes the removal the exact inverse of the
	// addition; the MultiBounceAO shaping stays in linear space, where it was derived. The
	// `multiBounceAO` factor is where the SSGI AO channel (contact term included) enters.
	diffuseColor += Color::IrradianceToGamma(Color::IrradianceToLinear(directionalAmbientColor) * multiBounceAO) * ambientKeep;
	linDiffuseColor = Color::IrradianceToLinear(diffuseColor);

#	if defined(SSGI)
	// ssgiIl is now analytically normalised diffuse illumination divided by PI (see
	// ScreenSpaceGI/gi.cs.hlsl), so the term it wants is exactly one true reflectance. `linAlbedo`
	// is that: the G-buffer stores TRUE_PBR albedo pre-multiplied by PBRLightingScale
	// (Lighting.hlsl:3601, `indirectDiffuseLobeWeight *= Color::PBRLightingScale`, then :3612
	// writes it out), so dividing by PBRLightingScale is the correct de-scale and is the same
	// term the AO path uses. The separate 1/0.65 that used to sit here was never an albedo
	// de-scale - it was upstream's (2ea3b3adc) energy fudge for lowering the default GIStrength
	// from 1.5 to 1.0, and with the integrator normalised it has nothing left to compensate for.
#		if defined(SSRT)
	// SSGI IL and SSRT diffuse are competing
	// answers to "what arrives from the environment", and ssrt_diffuse_composite.hlsl has
	// already added confidence-weighted traced radiance for this pixel wherever DiffuseMult
	// is non-zero. Adding the SSGI estimate of the same hemisphere on top double-counts.
	// Runtime check, not compile-time: the SSGI and SSRT defines are independent (both
	// features can be loaded at once - Deferred.cpp composite define lists), and DiffuseMult
	// is already gated on EnableDiffuse in ScreenSpaceRayTracing::GetCommonBufferData, so
	// toggling SSRT diffuse needs no composite recompile. Only IL is gated - the SSGI AO
	// channel (contact term included) enters through multiBounceAO above and stays active.
	if (!(SharedData::ssrtSettings.DiffuseMult > 0.0))
		linDiffuseColor += ssgiIl * linAlbedo;
#		else
	linDiffuseColor += ssgiIl * linAlbedo;
#		endif
#	endif
#endif

	float3 color = linDiffuseColor + specularColor;

#if defined(DYNAMIC_CUBEMAPS)

	float3 reflectance = ReflectanceTexture[dispatchID.xy];

	if (reflectance.x > 0.0 || reflectance.y > 0.0 || reflectance.z > 0.0) {
		float3 V = normalize(positionWS.xyz);
		float3 R = reflect(V, normalWS);

		float roughness = 1.0 - glossiness;
		float level = roughness * 7.0;

		sh2 specularLobe = SphericalHarmonics::FauxSpecularLobe(normalWS, -V, roughness);

		float3 finalIrradiance = 0;

		// (49h) Reflection Brightness Fix: the weather ambient converted like every other ambient (Color::Ambient: Linear Lighting's
		// conversion; upstream compendium-clean DeferredCompositeCS.hlsl:232). Off: the raw value as in 49g.
		const float3 dalcSpecularRaw = max(0, mul(SharedData::DirectionalAmbient, float4(R, 1.0)));
		float directionalAmbientColorSpecular = Color::RGBToLuminance(ReflectionFixOn() ? Color::Ambient(dalcSpecularRaw) : dalcSpecularRaw) * Color::ReflectionNormalisationScale;
		// (49h) Reflection Brightness Fix: the cubemap at its own brightness (linear), as SSRT's miss fallback reads it.
		float3 rawCubemapIrradiance = 0.0;

#	if defined(INTERIOR)
		float3 specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);
		rawCubemapIrradiance = Color::IrradianceToLinear(specularIrradiance);

        float specularIrradianceLuminance = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));

#		if defined(IBL)
		float3 iblColor = 0;
		if (SharedData::iblSettings.EnableDiffuseIBL && SharedData::iblSettings.EnableInterior) {
			directionalAmbientColorSpecular *= SharedData::iblSettings.DALCAmount;
			iblColor += Color::Saturation(ImageBasedLighting::GetIBLColor(-R), SharedData::iblSettings.IBLSaturation) * SharedData::iblSettings.DiffuseIBLScale;
			float iblColorLuminance = Color::RGBToLuminance(Color::IrradianceToGamma(iblColor));
			directionalAmbientColorSpecular += iblColorLuminance;
		}
#		endif
        specularIrradiance = (specularIrradiance / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;

        finalIrradiance = Color::IrradianceToLinear(specularIrradiance);
#	elif defined(SKYLIGHTING)
#		if defined(VR)
		float3 positionMS = positionWS.xyz + FrameBuffer::CameraPosAdjust[eyeIndex].xyz - FrameBuffer::CameraPosAdjust[0].xyz;
#		else
		float3 positionMS = positionWS.xyz;
#		endif

		sh2 skylighting = Skylighting::sample(SharedData::skylightingSettings, SkylightingProbeArray, stbn_vec3_2Dx1D_128x128x64, dispatchID.xy, positionMS.xyz, R);

		float skylightingSpecular = SphericalHarmonics::FuncProductIntegral(skylighting, specularLobe);
		skylightingSpecular = saturate(skylightingSpecular);
		skylightingSpecular = Skylighting::mixSpecular(SharedData::skylightingSettings, skylightingSpecular);

#		if defined(IBL)
		float3 iblColor = 0;
		if (SharedData::iblSettings.EnableDiffuseIBL) {
			directionalAmbientColorSpecular *= SharedData::iblSettings.DALCAmount;
			iblColor += Color::Saturation(ImageBasedLighting::GetIBLColor(-R, skylightingSpecular), SharedData::iblSettings.IBLSaturation) * SharedData::iblSettings.DiffuseIBLScale;
			float iblColorLuminance = Color::RGBToLuminance(Color::IrradianceToGamma(iblColor));
			directionalAmbientColorSpecular += iblColorLuminance;
		}
#		endif

		float3 specularIrradianceReflections = 0.0;

		if (skylightingSpecular > 0.0){
			specularIrradianceReflections = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);

			float specularIrradianceLuminance = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));

			specularIrradianceReflections = (specularIrradianceReflections / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;

			specularIrradianceReflections = Color::IrradianceToLinear(specularIrradianceReflections);

		}

		float3 specularIrradiance = 0.0;

		if (skylightingSpecular < 1.0){
			specularIrradiance = EnvTexture.SampleLevel(LinearSampler, R, level);

			float specularIrradianceLuminance = Color::RGBToLuminance(EnvTexture.SampleLevel(LinearSampler, R, 15));

			directionalAmbientColorSpecular = Color::IrradianceToLinear(directionalAmbientColorSpecular);
			directionalAmbientColorSpecular *= skylightingSpecular;
			directionalAmbientColorSpecular = Color::IrradianceToGamma(directionalAmbientColorSpecular);

			specularIrradiance = (specularIrradiance / max(specularIrradianceLuminance, 0.001)) * directionalAmbientColorSpecular;

			specularIrradiance = Color::IrradianceToLinear(specularIrradiance);
		}

		finalIrradiance = lerp(specularIrradiance, specularIrradianceReflections, skylightingSpecular);

		// (49h) As ssrt_raymarch.hlsl's cubemap fallback (CubemapNormalization 0): the no-sky capture as it is, plus the sky the
		// full capture adds, x the specular sky visibility above.
		[branch] if (ReflectionFixOn())
		{
			const float3 envNoSky = EnvTexture.SampleLevel(LinearSampler, R, level);
			const float3 envWithSky = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);
			rawCubemapIrradiance = Color::IrradianceToLinear(envNoSky + max(envWithSky - envNoSky, 0.0) * skylightingSpecular);
		}
#	else
#		if defined(IBL)
		float3 iblColor = 0;
		if (SharedData::iblSettings.EnableDiffuseIBL) {
			directionalAmbientColorSpecular *= SharedData::iblSettings.DALCAmount;
			iblColor += Color::Saturation(ImageBasedLighting::GetIBLColor(-R), SharedData::iblSettings.IBLSaturation) * SharedData::iblSettings.DiffuseIBLScale;
			float iblColorLuminance = Color::RGBToLuminance(Color::IrradianceToGamma(iblColor));
			directionalAmbientColorSpecular += iblColorLuminance;
		}
#		endif
		float3 specularIrradianceReflections = EnvReflectionsTexture.SampleLevel(LinearSampler, R, level);

        float specularIrradianceReflectionsLuminance = Color::RGBToLuminance(EnvReflectionsTexture.SampleLevel(LinearSampler, R, 15));

		rawCubemapIrradiance = Color::IrradianceToLinear(specularIrradianceReflections);

	    specularIrradianceReflections = (specularIrradianceReflections / max(specularIrradianceReflectionsLuminance, 0.001)) * directionalAmbientColorSpecular;

		finalIrradiance = Color::IrradianceToLinear(specularIrradianceReflections);
#	endif

		// (49h) Reflection Brightness Fix: the cubemap's own brightness, blended in as the cubemap warms up after a load or an
		// instant weather change (CubemapTrust 0 -> 1 over ~5 captures; the formula above holds meanwhile). Off: 49g.
		[branch] if (ReflectionFixOn() && CubemapTrust > 0.0)
			finalIrradiance = lerp(finalIrradiance, max(rawCubemapIrradiance, 0.0), saturate(CubemapTrust));

#	if defined(SSGI)
		float ssgiAo;
		float3 ssgiIlSpecular;
		SampleSSGISpecular(dispatchID.xy, specularLobe, ssgiAo, ssgiIlSpecular, normalWS, V, roughness);

		finalIrradiance = (finalIrradiance * ssgiAo);

#		if defined(SSRT)
		[branch] if (!ReflectionTintFixOn())  // (52g) ssgiIlSpecular is 0 here: only the chroma residue would be added
#		endif
		{
			ssgiIlSpecular = Color::RGBToYCoCg(ssgiIlSpecular);
			ssgiIlSpecular = max(0, Color::YCoCgToRGB(float3(ssgiIlSpecular.x, lerp(ssgiIlSpecular.yz, Color::RGBToYCoCg(finalIrradiance).yz, 0.5))));

			finalIrradiance += ssgiIlSpecular;
		}
#	endif

#	if defined(SSRT)
		if (SharedData::ssrtSettings.EnableSpecular) {
			// (batch 36f) Distance limit: 1 = full SSR, 0 = cubemap only, smooth in between. At or
			// past the limit t16 is not read at all (nothing was traced there and REBLUR left the
			// texel unwritten).
			float ssrWeight = 1.0;
			[branch] if (SSRTSpecularCap != 0) {
				const float ssrViewZ = SSRTCompositeViewZ(SSRTDepthTexture[dispatchID.xy]);
				const float t = saturate((ssrViewZ - SSRTCapStart) / max(SSRTCapEnd - SSRTCapStart, 1e-3));
				ssrWeight = ssrViewZ >= SSRTCapEnd ? 0.0 : 1.0 - t * t * (3.0 - 2.0 * t);
			}
			[branch] if (ssrWeight > 0.0) {
				float4 ssrIrradiance = SSRTexture[dispatchID.xy];
				// (batch 36f) Folded unpack: exactly ssrt_nrd_unpack.hlsl plus the RGBA16F
				// store+load it ended with, so the value is bit-identical to the separate pass.
				[branch] if (SSRTSpecularPacked != 0) {
					float3 unpackedRadiance;
					float unpackedNormHitDist;
					REBLUR_BackEnd_UnpackRadianceAndNormHitDist(ssrIrradiance, unpackedRadiance, unpackedNormHitDist);
					ssrIrradiance.rgb = float3(f16tof32(f32tof16(unpackedRadiance.x)), f16tof32(f32tof16(unpackedRadiance.y)), f16tof32(f32tof16(unpackedRadiance.z)));
				}
				if (any(ssrIrradiance.rgb > 0))
					finalIrradiance = ssrWeight < 1.0 ? lerp(finalIrradiance, ssrIrradiance.rgb, ssrWeight) : ssrIrradiance.rgb;
			}
		}
#	endif

		color += reflectance * finalIrradiance;
	}

#endif

	color = Color::IrradianceToGamma(color);

#if defined(PHYSICAL_SKY)
	if (SharedData::physSkyData.enabled && depth < 1 - 1e-6) {
		const float4 apSample = PhysSky::SampleAp(normalize(positionWS.xyz), dispatchID.xy, length(positionWS.xyz), PhysSky::SampSv);
		color.xyz = color.xyz * apSample.w + apSample.xyz;
	}
#endif

#if defined(DEBUG)

#	if defined(VR)
	uv.x += (eyeIndex ? 0.1 : -0.1);
#	endif  // VR

	if (uv.x < 0.5 && uv.y < 0.5) {
		color = color;
	} else if (uv.x < 0.5) {
		color = albedo;
	} else if (uv.y < 0.5) {
		color = normalVS;
	} else {
		color = glossiness;
	}

#endif

	MainRW[dispatchID.xy] = float4(color, 1.0);
	NormalTAAMaskSpecularMaskRW[dispatchID.xy] = float4(GBuffer::EncodeNormalVanilla(normalVS), 0.0, 0.0);
}
