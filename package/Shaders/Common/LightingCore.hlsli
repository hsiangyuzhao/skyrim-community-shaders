#ifndef __LIGHTING_CORE_HLSLI__
#define __LIGHTING_CORE_HLSLI__

// (S4) The shared Lighting core: the vanilla / CS direct-lighting terms Lighting.hlsl evaluates, as functions of plain values, so the RT
// hit shaders (ReflectShadeCS, RTGI) can shade with the same code (refactor F1). Rules (specs/spec-s4.md section 3):
//   - no Lighting globals: no PS_INPUT, no PerGeometry / PerMaterial cbuffers, no permutation descriptors, no samplers, no textures;
//     every former global or permutation macro is a parameter (Lighting passes its cbuffer values and compile-time constants, which fxc
//     folds, so Lighting's DXBC is unchanged: gate L0);
//   - the operand order of every expression is the original one (no reassociation);
//   - texture-driven parts (sparkle taps, glow map, parallax, ...) stay in Lighting: specs/rt-simplifications.md.
// Includes only Common/BRDF.hlsli. The linear-lighting colour transforms are an interface the includer supplies, because they read the
// SharedData cbuffer, which dxc cannot compile (cbuffer members inside a namespace): Lighting includes Common/Color.hlsli before this
// file; a dxc / RT includer defines its own namespace Color with the same five members:
//   float  Color::PBRLightingCompensation;            float3 Color::DirectionalLight(float3 color, bool isLinear);
//   float3 Color::PointLight(float3 color, bool isLinear);   float Color::VanillaDiffuseMult();   float3 Color::Ambient(float3 color);

#include "Common/BRDF.hlsli"

namespace LightingCore
{
	// K1 soft lighting (Lighting: LightingEffectParams.x)
	float SoftLight(float angle, float softParam)
	{
		float softLightParam = saturate((softParam + angle) / (1 + softParam));
		float arg1 = (softLightParam * softLightParam) * (3 - 2 * softLightParam);
		float clampedAngle = saturate(angle);
		float arg2 = (clampedAngle * clampedAngle) * (3 - 2 * clampedAngle);
		float softLigtMul = saturate(arg1 - arg2);
		return softLigtMul;
	}

	// K2 rim lighting (Lighting: LightingEffectParams.y)
	float RimLight(float3 L, float3 V, float3 N, float rimPower)
	{
		float NdotV = saturate(dot(N, V));
		return exp2(rimPower * log2(1 - NdotV)) * saturate(dot(V, -L));
	}

	// K3 vanilla direct specular lobe. lobe: the permutation's lobe (SPECULAR: Phong power, SPARKLE: none, otherwise HdotN).
	// aniso: ANISO_LIGHTING; vertexN: the vertex normal (TBN z column), AN = normalize(N * 0.5 + vertexN) is formed after H as before. ggxEnable && ggxEnableGGX && !ggxVeto: VANILLA_FRESNEL's GGX lobe (its two settings and the eye veto, evaluated here as before).
	// Returns the multiplier of the light colour; hdotN returns the HdotN term the caller's sparkle taps scale.
	static const uint kLobeSpecular = 0;
	static const uint kLobeNone = 1;
	static const uint kLobeHdotN = 2;

	float3 VanillaSpecularLobe(float3 L, float3 V, float3 N, float3 vertexN, float3 F0, float roughness, float shininess, uint lobe, bool aniso, uint ggxEnable, uint ggxEnableGGX, bool ggxVeto, out float hdotN)
	{
		float3 H = normalize(V + L);
		float HdotN = 1.0;
		if (aniso) {
			float3 AN = normalize(N * 0.5 + vertexN);  // after H: the pre-S4 order (DXBC)
			float LdotAN = dot(AN, L);
			float HdotAN = dot(AN, H);
			HdotN = 1 - min(1, abs(LdotAN - HdotAN));
		} else {
			HdotN = saturate(dot(H, N));
		}

		float3 lightColorMultiplier;
		if (lobe == kLobeSpecular)
			lightColorMultiplier = exp2(shininess * log2(HdotN));
		else if (lobe == kLobeNone)
			lightColorMultiplier = 0;
		else
			lightColorMultiplier = HdotN;

		if (ggxEnable && ggxEnableGGX && !ggxVeto) {
			float NdotV = saturate(dot(N, V));
			float NdotL = saturate(dot(N, L));
			float NdotH = saturate(dot(N, H));
			float HdotV = saturate(dot(H, V));
			float D = BRDF::D_GGX(roughness, HdotN);
			float3 F = BRDF::F_Schlick(F0, HdotV);
			float G = BRDF::Vis_SmithJointApprox(roughness, NdotV, NdotL);
			lightColorMultiplier = max(D * G * F * NdotL, 0.0) * Color::PBRLightingCompensation;
		}

		if (aniso)
			lightColorMultiplier *= 0.7 * max(0, L.z);

		hdotN = HdotN;
		return lightColorMultiplier;
	}

	// K5 wet G-buffer gloss (44b / 44c)
	float CapCharacterWetGloss(float wetGloss, float dryGloss, bool character)
	{
		return character ? min(wetGloss, max(dryGloss, 0.8)) : wetGloss;
	}

	/// The gear branch of CharacterWetGBufferGloss (Lighting keeps the function's own branch: its DXBC depends on the early return being there).
	float WetGearGloss(float dryGloss, float wetWeight, float gearTarget, float gearCap)
	{
		return min(lerp(dryGloss, max(dryGloss, gearTarget), saturate(wetWeight)), max(dryGloss, gearCap));
	}

	float CharacterWetGBufferGloss(float dryGloss, float wetWeight, bool character, float gearTarget, float gearCap)
	{
		float gloss = CapCharacterWetGloss(lerp(dryGloss, max(dryGloss, wetWeight), wetWeight), dryGloss, character);
		[branch] if (gearTarget >= 0.0)
			gloss = WetGearGloss(dryGloss, wetWeight, gearTarget, gearCap);
		return gloss;
	}

	// K4 clear-coat style water film: GGX with water's F0 and a fixed roughness. The caller scales by the film weight.
	float3 WetFilmSpecular(float3 N, float3 V, float3 L, float3 lightColor, float roughness)
	{
		float3 H = normalize(V + L);
		float NdotL = saturate(dot(N, L));
		float NdotV = saturate(abs(dot(N, V)) + 1e-5);
		float NdotH = saturate(dot(N, H));
		float VdotH = saturate(dot(V, H));
		float D = BRDF::D_GGX(roughness, NdotH);
		float Vis = BRDF::Vis_SmithJointApprox(roughness, NdotV, max(NdotL, 1e-5));
		float F = BRDF::F_Schlick(0.02.xxx, VdotH).x;
		return (D * Vis * F * NdotL) * lightColor;
	}

	// K6 sun colour: the Linear Lighting multiplier (applies in world and reflection passes outside interiors) and the light colour
	float SunLinearMult(uint enableLinearLighting, uint isDirLightLinear, bool inWorld, bool inReflection, bool interior, float dirLightMult)
	{
		return enableLinearLighting && !isDirLightLinear && (inWorld || inReflection) && !interior ? dirLightMult : 1.0f;
	}

	float3 SunColor(float3 dirLightColor, float llDirLightMult, uint isDirLightLinear)
	{
		return Color::DirectionalLight(dirLightColor / max(llDirLightMult, 1e-5), isDirLightLinear) * llDirLightMult;
	}

	// K7 vanilla point-light falloff (ISL lights use InverseSquareLighting::GetAttenuation, already shared). The caller keeps its
	// `if (factor == 1) continue;` test between the two.
	float PointFalloffFactor(float lightDist, float radius)
	{
		return saturate(lightDist / radius);
	}

	float PointFalloff(float intensityFactor)
	{
		return 1 - intensityFactor * intensityFactor;
	}

	// K8 point-light colour (Light Limit Fix light). Form B (spec-s4 3.2): Lighting uses the macro, because the function form moves the
	// fade load in hair permutations (gate L0); the function is the same expression for other callers.
#define LIGHTINGCORE_POINT_LIGHT_COLOR(color, isLinear, attenuation, fade) (Color::PointLight(color, isLinear) * (attenuation) * (fade))
	float3 PointLightColor(float3 color, bool isLinear, float attenuation, float fade)
	{
		return LIGHTINGCORE_POINT_LIGHT_COLOR(color, isLinear, attenuation, fade);
	}

	// K9 vanilla direct diffuse: lightColor x saturate(NdotL) [x detail] x the vanilla diffuse multiplier, in this operand order.
	float3 VanillaDiffuse(float3 lightColor, float NdotL)
	{
		return lightColor * saturate(NdotL.xxx) * Color::VanillaDiffuseMult();
	}

	float3 VanillaDiffuseDetail(float3 lightColor, float NdotL, float detail)
	{
		return lightColor * saturate(NdotL) * detail * Color::VanillaDiffuseMult();
	}

	// K10 directional ambient (the engine's DALC matrix)
	float3 DirectionalAmbient(row_major float3x4 dalc, float3 n)
	{
		return Color::Ambient(max(0, mul(dalc, float4(n, 1.0))));
	}

	// K11 emission: the material's emit colour (Color::EmitColor, Lighting-only: it reads the Lighting cbuffer's emissiveMult) times its
	// glow (the glow texture tap stays with the caller)
	float3 Emission(float3 emitColor, float3 glow)
	{
		return emitColor * glow;
	}
}

#endif  // __LIGHTING_CORE_HLSLI__
