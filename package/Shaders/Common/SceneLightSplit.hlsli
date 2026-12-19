#ifndef __SCENE_LIGHT_SPLIT_HLSLI__
#define __SCENE_LIGHT_SPLIT_HLSLI__

// (batch 38, A2; W1 moved here from Effect.hlsl so Effect and Water share it) Port of upstream ShadowSampling::ExtractLighting (0f79d567a,
// official #1874): the engine lights some colours on the CPU with sun + ambient (the effect light colour, the water's shallow / deep
// colours). Split such a colour into sun and ambient by the luminance ratio of the sun colour and the ambient (DALC, with IBL where it
// replaces part of it). The one definition of that split; Effect.hlsl (sun shadow / RT sun / fog on effects) and Water.hlsl (W1 water body)
// call it. Not included by Lighting. The light colours themselves are written once, in Common/SceneLightSplitColors.hlsli.
// Includer contract: Common/Color.hlsli, Common/SharedData.hlsli, Common/PhysicalLighting.hlsli; IBL/IBL.hlsli when IBL is defined
// (ImageBasedLighting::GetIBLColor; with SKYLIGHTING and not INTERIOR its skylighting overload).
namespace SceneLightSplit
{
	/// The sun part of a CPU-lit colour (the rest, inputColor - result, is the ambient part).
	float3 DirectionalPart(float3 inputColor)
	{
#include "Common/SceneLightSplitColors.hlsli"

		float inputLuma = Color::RGBToLuminance(inputColor);
		float ambientLuma = Color::RGBToLuminance(ambientColor);
		float dirLightLuma = Color::RGBToLuminance(dirLightColor);
		float totalLuma = ambientLuma + dirLightLuma;

		// Scale the ambient so that ambient + sun luminance matches the input
		if (totalLuma > 0.0 && ambientLuma > 0.0)
			ambientColor *= inputLuma / totalLuma;

		return max(0.0, inputColor - ambientColor);
	}

	/// The ambient the split uses.
	float3 AmbientColor()
	{
#include "Common/SceneLightSplitColors.hlsli"
		return ambientColor;
	}

	/// The sun colour the split uses.
	float3 DirectionalColor()
	{
#include "Common/SceneLightSplitColors.hlsli"
		return dirLightColor;
	}
}

#endif  // __SCENE_LIGHT_SPLIT_HLSLI__
