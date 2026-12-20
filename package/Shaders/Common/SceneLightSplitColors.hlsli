// (W1) Body of the sun / ambient split's light colours: declares and computes float3 ambientColor (the weather's up-facing DALC, converted
// with PhysLight kSmallFixes, with Diffuse IBL its DALC share plus the IBL colour) and float3 dirLightColor (the sun, linear-lighting
// directional multiplier and isDirLightLinear as the engine's sun). The one definition: textually #included (no include guard) into each
// SceneLightSplit function body, so SceneLightSplit::DirectionalPart is token- and line-identical to the Effect.hlsl code it replaced
// (Effect DXBC byte for byte; helper functions or a one-line macro reordered fxc's output for 12 of 1296 Effect permutations).
// Includer contract: see Common/SceneLightSplit.hlsli.
	float3 ambientColor = max(0, mul(SharedData::DirectionalAmbient, float4(0, 0, 1, 1)));
	if (PhysLight::On(PhysLight::kSmallFixes))  // (49h stage 1, S8) the weather ambient converted like every other ambient
		ambientColor = Color::Ambient(ambientColor);
#		if defined(IBL)
	if (SharedData::iblSettings.EnableDiffuseIBL && (!SharedData::InInterior || SharedData::iblSettings.EnableInterior)) {
		ambientColor *= SharedData::iblSettings.DALCAmount;
#			if defined(SKYLIGHTING) && !defined(INTERIOR)
		float3 iblColor = ImageBasedLighting::GetIBLColor(float3(0, 0, -1), 1.0);
#			else
		float3 iblColor = ImageBasedLighting::GetIBLColor(float3(0, 0, -1));
#			endif
		ambientColor += Color::IrradianceToGamma(Color::Saturation(iblColor, SharedData::iblSettings.IBLSaturation) * SharedData::iblSettings.DiffuseIBLScale);
	}
#		endif

	float llDirLightMult = PhysLight::DirLightMultApplies() ? SharedData::linearLightingSettings.dirLightMult /* (49h stage 1, S8) + not indoors */ : 1.0f;
	float3 dirLightColor = Color::DirectionalLight(SharedData::DirLightColor.xyz / max(llDirLightMult, 1e-5), SharedData::linearLightingSettings.isDirLightLinear) * llDirLightMult;
