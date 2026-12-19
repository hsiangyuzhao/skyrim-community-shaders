#ifndef __SCENE_LIGHT_SPLIT_HLSLI__
#define __SCENE_LIGHT_SPLIT_HLSLI__

// (batch 38, A2; W1 moved here from Effect.hlsl so Effect and Water share it) Port of upstream ShadowSampling::ExtractLighting (0f79d567a,
// official #1874): the engine lights some colours on the CPU with sun + ambient (the effect light colour, the water's shallow / deep
// colours). Split such a colour into sun and ambient by the luminance ratio of the sun colour and the ambient (DALC, with IBL where it
// replaces part of it). The one definition of that split; Effect.hlsl (sun shadow / RT sun / fog on effects) and Water.hlsl (W1 water body)
// call it. Not included by Lighting.
// Includer contract: Common/Color.hlsli, Common/SharedData.hlsli, Common/PhysicalLighting.hlsli; IBL/IBL.hlsli when IBL is defined
// (ImageBasedLighting::GetIBLColor; with SKYLIGHTING and not INTERIOR its skylighting overload).
namespace SceneLightSplit
{
	/// The ambient the split uses: the weather's up-facing DALC (converted like every other ambient with PhysLight kSmallFixes), with
	/// Diffuse IBL its DALC share plus the IBL colour.
	float3 AmbientColor()
	{
		float3 ambientColor = max(0, mul(SharedData::DirectionalAmbient, float4(0, 0, 1, 1)));
		if (PhysLight::On(PhysLight::kSmallFixes))  // (49h stage 1, S8) the weather ambient converted like every other ambient
			ambientColor = Color::Ambient(ambientColor);
#if defined(IBL)
		if (SharedData::iblSettings.EnableDiffuseIBL && (!SharedData::InInterior || SharedData::iblSettings.EnableInterior)) {
			ambientColor *= SharedData::iblSettings.DALCAmount;
#	if defined(SKYLIGHTING) && !defined(INTERIOR)
			float3 iblColor = ImageBasedLighting::GetIBLColor(float3(0, 0, -1), 1.0);
#	else
			float3 iblColor = ImageBasedLighting::GetIBLColor(float3(0, 0, -1));
#	endif
			ambientColor += Color::IrradianceToGamma(Color::Saturation(iblColor, SharedData::iblSettings.IBLSaturation) * SharedData::iblSettings.DiffuseIBLScale);
		}
#endif
		return ambientColor;
	}

	/// The sun colour the split uses (linear-lighting directional multiplier and isDirLightLinear as the engine's sun).
	float3 DirectionalColor()
	{
		float llDirLightMult = PhysLight::DirLightMultApplies() ? SharedData::linearLightingSettings.dirLightMult /* (49h stage 1, S8) + not indoors */ : 1.0f;
		return Color::DirectionalLight(SharedData::DirLightColor.xyz / max(llDirLightMult, 1e-5), SharedData::linearLightingSettings.isDirLightLinear) * llDirLightMult;
	}

	/// The sun part of a CPU-lit colour (the rest, inputColor - result, is the ambient part), given AmbientColor() and DirectionalColor()
	/// (a caller that needs those colours too evaluates them once).
	float3 DirectionalPart(float3 inputColor, float3 ambientColor, float3 dirLightColor)
	{
		float inputLuma = Color::RGBToLuminance(inputColor);
		float ambientLuma = Color::RGBToLuminance(ambientColor);
		float dirLightLuma = Color::RGBToLuminance(dirLightColor);
		float totalLuma = ambientLuma + dirLightLuma;

		// Scale the ambient so that ambient + sun luminance matches the input
		if (totalLuma > 0.0 && ambientLuma > 0.0)
			ambientColor *= inputLuma / totalLuma;

		return max(0.0, inputColor - ambientColor);
	}

	/// The sun part of a CPU-lit colour (the rest, inputColor - result, is the ambient part).
	float3 DirectionalPart(float3 inputColor)
	{
		return DirectionalPart(inputColor, AmbientColor(), DirectionalColor());
	}
}

#endif  // __SCENE_LIGHT_SPLIT_HLSLI__
