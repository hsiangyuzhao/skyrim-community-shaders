#ifndef __WATER_BODY_HLSLI__
#define __WATER_BODY_HLSLI__

// (W1) Water body (F11 > Water > Water Effects > Water Body): helpers for Water.hlsl only (not included by Lighting or any other shader).
// Includer contract: Common/Color.hlsli, Common/SharedData.hlsli.
//
// Water colour model ("Water Body: Colour by Depth"), per colour channel c, along the under-water view ray of length d:
//   body_c = T_c(d) * refraction_c + (1 - T_c(d)) * scatter_c,   T_c(d) = exp(-w_c * d / mfp)
// - scatter = the game's own lit water colour lerp(Shallow, Deep, d / FogFar) (Water.hlsl's refractionDiffuseColor, unchanged), with the
//   sun part shadowed and the ambient part sky-occluded when "Water Body: Shadows and Sky Occlusion" is on.
// - mfp (mean free path, game units) = the mean visibility distance of the game's own opacity curve for this water type,
//   T_game(d) = pow(saturate((FogFar - d) / FogRange), FogPower): mfp = integral of T_game over d (MeanFreePath below). So every water type
//   keeps its tuned clarity on average, but loses the "perfectly clear, then a wall" shape: absorption starts at the first unit of depth.
// - w_c (relative absorption per channel, luminance-weighted mean 1) from the hue of the water type's Shallow colour with the light it was
//   lit with divided out (RelativeAbsorption): at about one mean free path the bed shows that hue (mild hues exactly, strong hues such as
//   blood water a little desaturated). Deep colour = what infinitely deep water shows (T -> 0).
// Precedents: Beer-Lambert per channel with a scattering colour (UE Single Layer Water: absorption + scattering coefficients; Tessendorf,
// "Simulating Ocean Water", optics chapter); the lighting split is official Community Shaders #1874 (ShadowSampling::ExtractLighting).
namespace W1Body
{
	static const float kRefractionDepthRef = 48.0;  // "Refraction: Scale by Depth": full offset from this water depth (game units) down

	float RefractionDepthScale(float a_depth)
	{
		return saturate(a_depth / kRefractionDepthRef);
	}

	/// The game's opacity curve T(d) = pow(saturate((far - d) / range), power) integrated over d >= 0: its mean visibility distance.
	float MeanFreePath(float a_far, float a_range, float a_power)
	{
		const float dFar = max(a_far, 1.0);
		const float range = max(a_range, 1e-3);
		const float power = max(a_power, 1e-3);
		return range <= dFar ? (dFar - range) + range / (power + 1.0) : pow(dFar / range, power) * dFar / (power + 1.0);
	}

	/// The scene's sun and up-facing ambient light in the units Lighting uses for them.
	void LightColors(out float3 a_dir, out float3 a_ambient)
	{
		a_dir = Color::DirectionalLight(SharedData::DirLightColor.xyz);
		a_ambient = Color::Ambient(max(0.0, mul(SharedData::DirectionalAmbient, float4(0.0, 0.0, 1.0, 1.0))));
	}

	/// Official Community Shaders #1874 (ShadowSampling::ExtractLightingWithAmbient): the game lights the water colours on the CPU with
	/// sun + ambient; split a lit colour into the two by their luminance shares.
	void SplitLighting(float3 a_color, float3 a_dir, float3 a_ambient, out float3 a_dirPart, out float3 a_ambientPart)
	{
		const float inputLuma = Color::RGBToLuminance(a_color);
		const float ambientLuma = Color::RGBToLuminance(a_ambient);
		const float totalLuma = ambientLuma + Color::RGBToLuminance(a_dir);
		float3 ambientPart = a_ambient;
		if (totalLuma > 0.0 && ambientLuma > 0.0)
			ambientPart *= inputLuma / totalLuma;
		else
			ambientPart = 0.0;
		a_ambientPart = min(ambientPart, a_color);
		a_dirPart = max(0.0, a_color - a_ambientPart);
	}

	/// Relative absorption per channel (luminance-weighted mean 1): 1 - ln(hue) of the Shallow colour with its light divided out, hue
	/// normalised to its brightest channel (clamped to 2 %). Grey or black Shallow colours: 1, 1, 1 (colour-neutral absorption).
	float3 RelativeAbsorption(float3 a_shallowLit, float3 a_light)
	{
		const float3 unlit = a_shallowLit / max(a_light, 1e-4);
		const float peak = max(max(unlit.r, unlit.g), unlit.b);
		const float3 hue = peak > 1e-5 ? clamp(unlit / peak, 0.02, 1.0) : 1.0;
		const float3 raw = 1.0 - log(hue);
		return raw / max(dot(raw, float3(0.2126, 0.7152, 0.0722)), 1e-3);
	}

	/// Per-channel transmittance. a_pathLength >= 0: Beer-Lambert over the measured length. Else (vertex-alpha depth: no measured
	/// length) the game's own scalar transmittance with the same per-channel ratios (T_c = T^w_c, the Beer-Lambert relation between
	/// channels).
	float3 Transmittance(float a_pathLength, float a_meanFreePath, float3 a_relativeAbsorption, float a_gameTransmittance)
	{
		if (a_pathLength >= 0.0)
			return exp(-a_relativeAbsorption * (a_pathLength / max(a_meanFreePath, 1.0)));
		return pow(saturate(a_gameTransmittance), a_relativeAbsorption);
	}
}

#endif  // __WATER_BODY_HLSLI__
