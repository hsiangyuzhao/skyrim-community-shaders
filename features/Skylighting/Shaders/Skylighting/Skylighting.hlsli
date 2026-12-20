#ifndef __SKYLIGHTING_DEPENDENCY_HLSL__
#define __SKYLIGHTING_DEPENDENCY_HLSL__

#include "Common/Math.hlsli"
#include "Common/Random.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/Spherical Harmonics/SphericalHarmonics.hlsli"
#include "Common/PhysicalLighting.hlsli"

namespace Skylighting
{
#if defined(PSHADER)
	Texture3D<sh2> SkylightingProbeArray : register(t50);
	Texture2DArray<float3> stbn_vec3_2Dx1D_128x128x64 : register(t51);
#endif

	const static uint3 ARRAY_DIM = uint3(256, 256, 128);
	const static float3 ARRAY_SIZE = 4096.f * 2.5f * float3(1, 1, 0.5);
	const static float3 CELL_SIZE = ARRAY_SIZE / ARRAY_DIM;

	// (49h stage 1, S4b) "Far Skylight Is Not Open Sky": beyond the probe volume the visibility is no longer the full sky (1) but
	// f(d) = 0.5 + 0.5 d.z (sky above, ground below): cosine-convolved 0.83 facing up, 0.5 sideways, 0.17 facing down. sample() and
	// sampleNoBias() blend into it over the volume's last 5 % (the fade getFadeOutFactor gave the callers); getFadeOutFactor then
	// returns 1, so every caller (forward, composite, grass, distant trees, effects, fog, SSRT) uses the blended probe unchanged.
	sh2 FarVisibilitySH()
	{
		return float4(0.5 * 3.5449077, 0.0, 0.5 * 2.0466534, 0.0);  // a sqrt(4 pi), b 0.4886 (4 pi / 3)
	}

	float getFadeOutFactorRaw(float3 positionMS)
	{
		// (batch 38, upstream 4b5b99783) The probe grid is centred on the snapped cell origin
		// (PosOffset), not on the camera: measure the edge distance the way sample() addresses
		// probes. PosOffset.w is the switch (0 = 37c: measured from the camera). Every reader --
		// forward shaders, DeferredComposite and SSRT's sky fallback -- goes through here, so
		// they stay in step.
		const SharedData::SkylightingSettings params = SharedData::skylightingSettings;
		float3 uvw = saturate((positionMS - params.PosOffset.xyz * params.PosOffset.w) / ARRAY_SIZE + .5);
		float3 dists = min(uvw, 1 - uvw);
		float edgeDist = min(dists.x, min(dists.y, dists.z));
		return saturate(edgeDist * 20);
	}

	float getFadeOutFactor(float3 positionMS)
	{
		return PhysLight::On(PhysLight::kFarSkylight) ? 1.0 : getFadeOutFactorRaw(positionMS);
	}

	// `visibility` is saturated here rather than at the call sites because three callers
	// deliberately apply an upward-facing gain before calling in -- DeferredCompositeCS.hlsl:257,
	// ssrt_raymarch.hlsl:1109 and gi.cs.hlsl:748 all multiply by
	// `1 + saturate(normalWS.z) * (1 - MinDiffuseVisibility)`, which peaks at 1.9 for a
	// straight-up normal. Without the clamp, `lerp(min, 1, 1.9)` returns up to 1.81, and the
	// worst consumer is DeferredCompositeCS.hlsl:280, where the result is a lerp WEIGHT:
	// `lerp(env, sky, 1.81)` extrapolates to `1.81*sky - 0.81*env`, subtracting most of the
	// environment probe from every up-facing surface (and going negative where env > sky).
	// The gain is meant to let grazing-visibility up-facing surfaces reach full sky, i.e. it is a
	// gain-then-clamp curve; the clamp was just missing. The other five callers already pass
	// [0,1], so this is a no-op for them.
	float mixDiffuse(SharedData::SkylightingSettings params, float visibility)
	{
		return lerp(params.MinDiffuseVisibility, 1.0, saturate(visibility));
	}

	float mixSpecular(SharedData::SkylightingSettings params, float visibility)
	{
		return lerp(params.MinSpecularVisibility, 1.0, saturate(visibility));
	}

	/// (W1) SKYLIGHTING_DIFFUSE_VISIBILITY: the diffuse sky visibility of a surface with normal a_normalWS from its probe sample, written
	/// into a_visibility (a float variable): cosine-lobe projection / pi, saturate, the 49h far fallback (a_fadeOutFactorRaw =
	/// getFadeOutFactorRaw at the surface; ignored with PhysLight kFarSkylight), Min Diffuse Visibility. The definition Lighting.hlsl and
	/// Water.hlsl (W1 water body sky occlusion) share. Remaining debt (same shape, older, each with its own far-fade handling: sampleNoBias,
	/// getFadeOutFactor, folded normals; not yet moved here): Effect.hlsl, DistantTree.hlsl, RunGrass.hlsl, DeferredCompositeCS.hlsl,
	/// ssrt_raymarch.hlsl, RayTracing ReflectShadeCS.hlsl, VolumetricFogLightScatteringCS.hlsl. A macro, not a function: Lighting's pixel shaders compile without optimization
	/// (General > Compile Lighting PS Without Optimization, default on), where a function boundary adds register moves; the macro keeps
	/// Lighting's DXBC byte for byte (W1 report). Evaluates a_fadeOutFactorRaw once.
#define SKYLIGHTING_DIFFUSE_VISIBILITY(a_visibility, a_params, a_skylightingSH, a_normalWS, a_fadeOutFactorRaw)                                         \
	a_visibility = SphericalHarmonics::FuncProductIntegral(a_skylightingSH, SphericalHarmonics::EvaluateCosineLobe(a_normalWS)) / Math::PI; \
	a_visibility = saturate(a_visibility);                                                                                                  \
	a_visibility = lerp(1.0, a_visibility, PhysLight::On(PhysLight::kFarSkylight) ? 1.0 : a_fadeOutFactorRaw);                             \
	a_visibility = Skylighting::mixDiffuse(a_params, a_visibility)

#if defined(PSHADER)
	void applySkylighting(inout float3 diffuseColor, inout float3 directionalAmbientColor, float3 albedo, float skylightingDiffuse)
	{
		float maxScale = 1.0;
		if (directionalAmbientColor.x > 0.0)
			maxScale = min(maxScale, diffuseColor.x / directionalAmbientColor.x);
		if (directionalAmbientColor.y > 0.0)
			maxScale = min(maxScale, diffuseColor.y / directionalAmbientColor.y);
		if (directionalAmbientColor.z > 0.0)
			maxScale = min(maxScale, diffuseColor.z / directionalAmbientColor.z);
		directionalAmbientColor *= maxScale;

		diffuseColor = max(0.0, diffuseColor - directionalAmbientColor);

		directionalAmbientColor = Color::IrradianceToGamma(Color::IrradianceToLinear(directionalAmbientColor) * Color::MultiBounceAO(Color::IrradianceToLinear(albedo / Color::PBRLightingScale), skylightingDiffuse));

		diffuseColor += directionalAmbientColor;
	}
#endif

	sh2 sample(SharedData::SkylightingSettings params, Texture3D<sh2> probeArray, Texture2DArray<float3> blueNoise, float2 screenPosition, float3 positionMS, float3 normalWS)
	{
		const static sh2 unitSH = float4(sqrt(4 * Math::PI), 0, 0, 0);
		sh2 scaledUnitSH = unitSH / 1e-10;

		if (SharedData::InInterior)
			return scaledUnitSH;

		positionMS.xyz += normalWS * CELL_SIZE;  // Receiver normal bias

		if (SharedData::FrameCount) {  // Check TAA
			float3 offset = blueNoise[int3(screenPosition.xy % 128, SharedData::FrameCount % 64)] * 2.0 - 1.0;
			positionMS.xyz += offset * CELL_SIZE * 0.5;
		}

		const bool farFallback = PhysLight::On(PhysLight::kFarSkylight);  // (49h stage 1, S4b)
		const float farFade = farFallback ? getFadeOutFactorRaw(positionMS) : 1.0;
		float3 positionMSAdjusted = positionMS - params.PosOffset.xyz;
		float3 uvw = positionMSAdjusted / ARRAY_SIZE + .5;

		if (any(uvw < 0) || any(uvw > 1) || (farFallback && farFade <= 0.0))
			return farFallback ? FarVisibilitySH() : scaledUnitSH;  // (49h stage 1, S4b) outside: the fallback (one exit, as before)

		float3 cellVxCoord = uvw * ARRAY_DIM;
		int3 cell000 = floor(cellVxCoord - 0.5);
		float3 trilinearPos = cellVxCoord - 0.5 - cell000;

		sh2 sum = 0;
		float wsum = 0;
		// (A1 item 9, official #3264 1176e3d6) The probe loop unrolled. Only the [unroll]: the PR's "weight 0 instead of `continue`" was
		// measured on the GPU (refout\a1\skyeq, 1 M samples) to change the rounding of 21 % of the outputs (fxc reassociates the sums),
		// while [unroll] alone is bit-identical (0 of 1 M differ) with a different instruction stream. #3186's rsqrt rewrite and the official
		// tangent weight are not ported; the 49h far fallback is unchanged.
		[unroll] for (int i = 0; i < 2; i++)
			[unroll] for (int j = 0; j < 2; j++)
				[unroll] for (int k = 0; k < 2; k++) {
					int3 offset = int3(i, j, k);
					int3 cellID = cell000 + offset;

					if (any(cellID < 0) || any((uint3)cellID >= ARRAY_DIM))
						continue;

					float3 cellCentreMS = cellID + 0.5 - ARRAY_DIM / 2;
					cellCentreMS = cellCentreMS * CELL_SIZE;

					// https://handmade.network/p/75/monter/blog/p/7288-engine_work__global_illumination_with_irradiance_probes
					// basic tangent checks
					float tangentWeight = dot(normalize(cellCentreMS - positionMSAdjusted), normalWS) * 0.5 + 0.5;

					float3 trilinearWeights = 1 - abs(offset - trilinearPos);
					float w = trilinearWeights.x * trilinearWeights.y * trilinearWeights.z * tangentWeight;

					uint3 cellTexID = (cellID + params.ArrayOrigin.xyz) % ARRAY_DIM;
					sh2 probe = SphericalHarmonics::Scale(probeArray[cellTexID], w);

					sum = SphericalHarmonics::Add(sum, probe);
					wsum += w;
				}

		sh2 result = SphericalHarmonics::Scale(sum, rcp(wsum + 1e-10));
		[flatten] if (farFallback)
			result = lerp(FarVisibilitySH(), result, farFade);  // (49h stage 1, S4b)
		return result;
	}

	sh2 sampleNoBias(SharedData::SkylightingSettings params, Texture3D<sh2> probeArray, float3 positionMS)
	{
		const static sh2 unitSH = float4(sqrt(4 * Math::PI), 0, 0, 0);
		sh2 scaledUnitSH = unitSH / 1e-10;

		if (SharedData::InInterior)
			return scaledUnitSH;

		const bool farFallback = PhysLight::On(PhysLight::kFarSkylight);  // (49h stage 1, S4b)
		const float farFade = farFallback ? getFadeOutFactorRaw(positionMS) : 1.0;

		float3 positionMSAdjusted = positionMS - params.PosOffset.xyz;
		float3 uvw = positionMSAdjusted / ARRAY_SIZE + .5;

		if (any(uvw < 0) || any(uvw > 1) || (farFallback && farFade <= 0.0))
			return farFallback ? FarVisibilitySH() : scaledUnitSH;  // (49h stage 1, S4b) outside: the fallback (one exit, as before)

		float3 cellVxCoord = uvw * ARRAY_DIM;
		int3 cell000 = floor(cellVxCoord - 0.5);
		float3 trilinearPos = cellVxCoord - 0.5 - cell000;

		sh2 sum = 0;
		float wsum = 0;
		[unroll] for (int i = 0; i < 2; i++)
			[unroll] for (int j = 0; j < 2; j++)
				[unroll] for (int k = 0; k < 2; k++)
		{
			int3 offset = int3(i, j, k);
			int3 cellID = cell000 + offset;

			if (any(cellID < 0) || any((uint3)cellID >= ARRAY_DIM))
				continue;

			float3 cellCentreMS = cellID + 0.5 - ARRAY_DIM / 2;
			cellCentreMS = cellCentreMS * CELL_SIZE;

			float3 trilinearWeights = 1 - abs(offset - trilinearPos);
			float w = trilinearWeights.x * trilinearWeights.y * trilinearWeights.z;

			uint3 cellTexID = (cellID + params.ArrayOrigin.xyz) % ARRAY_DIM;
			sh2 probe = SphericalHarmonics::Scale(probeArray[cellTexID], w);

			sum = SphericalHarmonics::Add(sum, probe);
			wsum += w;
		}

		sh2 result = SphericalHarmonics::Scale(sum, rcp(wsum + 1e-10));
		[flatten] if (farFallback)
			result = lerp(FarVisibilitySH(), result, farFade);  // (49h stage 1, S4b)
		return result;
	}
}

#endif
