#pragma once

struct ScreenSpacePointLightShadows : Feature
{
	static ScreenSpacePointLightShadows* GetSingleton()
	{
		static ScreenSpacePointLightShadows singleton;
		return &singleton;
	}

	virtual inline std::string GetName() override { return "Screen Space Point Light Shadows"; }
	virtual inline std::string GetShortName() override { return "ScreenSpacePointLightShadows"; }
	virtual inline std::string_view GetShaderDefineName() override { return "SSPLS"; }
	bool HasShaderDefine(RE::BSShader::Type) override { return true; };
	virtual std::string_view GetCategory() const override { return "Lighting"; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Screen Space Point Light Shadows adds contact shadows and soft shadows for point lights in the game.",
			{
				"Adjustable settings",
				"Drain your GPU",
				"Greatly enhances vibes",
				"Won't really look correct"
			}
		};
	}

	struct Settings
	{
		uint Enable = true;
		float Strength = 1.0f;
		uint StepLimit = 4;
		float RayLength = 0.2f;
		float CompareToleranceScale = 0.2f;
		float MaxDistance = 2048.0f;
		uint EnableSoftShadows = true;
		float SoftShadowScale = 2.5f;
		// (47o) Skip on Translucent Surfaces (47h), Skip Weak Lights, Smarter Steps, Skip SSPLS on Water (47k): permanent (Enable bits 4-7).
		// (47k) Cost (all on / 3 by default; 8 + all off = 47j). MaxShadowedLights: only the pixel's strongest N lights (by brightness
		// x falloff x N.L, scored without texture reads) are marched, the rest are lit unshadowed by SSPLS; 8 = every light (Enable
		// bits 8-11, 0 = unlimited). SkipWeakLights: no march for a light under about 5 % of the pixel's strongest (or nearly black),
		// faded (bit 5). SmarterSteps: the march starts past the receiver's own 2 pixels, steps at least 2 px apart, the 24-unit contact
		// rays of shadow-map lights 2-3 steps (bit 6). SkipOnWater: no screen-space light shadows on water (bit 7).
		uint MaxShadowedLights = 3;
		// (50p) "Only Where Ray Tracing Has No Answer" (default on; off = exactly 50o). With ray-traced point-light shadows on: R1 indoors no
		// SSPLS for a light at the pixels where it has a traced shadow (outdoors only the non-RT casters, contact length 0; RayTracing.cpp
		// PreparePointLights), R2 those lights leave the budget's ranking (Lighting.hlsl), R3 spot / beam lights whose mask channel is traced
		// at the pixel get none either (light tag bits 24-30). Travels as Enable bit 12, set only while ray-traced point-light shadows are on
		// (without them SSPLS is the only point-light shadow: as 50o). (50q) R4 (thin thickness + stop behind a surface) removed: every
		// march is 50o's again (it drew dark lines where objects touch walls and let light leak under furniture).
		uint RtNoAnswerOnly = true;
		// (50q) Diagnostics "Keep Screen-Space Shadows Beside Ray-Traced Lights Indoors" (default off = R1 active): with the switch above on,
		// indoors the traced lights keep their 50o SSPLS beside RT (tag kSSPLSNonRT + 50o contact length; RayTracing.cpp PreparePointLights)
		// and stay in the ranking; R2 for the other lights, R3 and outdoors R1 stay. No shader change, no new bit.
		uint KeepBesideRtIndoors = false;
	} settings;
	/// (47k) For the F7 trace header.
	std::string DescribeForTrace() const;
	/// (50p) The switch is on and SSPLS runs (Ray Tracing's light tags follow it: R1 / R3).
	[[nodiscard]] bool RtNoAnswerOnlyWanted() const { return loaded && settings.Enable && settings.RtNoAnswerOnly; }
	/// (50q) The R1 diagnostic is on (only read while RtNoAnswerOnlyWanted()).
	[[nodiscard]] bool KeepBesideRtIndoorsWanted() const { return settings.KeepBesideRtIndoors != 0; }

	/// Mirrors SharedData::SSPLSSettings (package/Shaders/Common/SharedData.hlsli). Its size is pinned
	/// by the FeatureData layout asserts in FeatureBuffer.cpp, so new switches travel as bits in Enable.
	struct alignas(16) PerFrame
	{
		uint Enable;
		float Strength;
		uint StepLimit;
		float RayLength;
		float CompareToleranceScale;
		float MaxDistance;
		uint EnableSoftShadows;
		float SoftShadowScale;
	};

	// (45 SSPLS) The orphan PrepareDepth chain (depth copy + linear depth mips + blur, bound to
	// t56/t57 that no shader read) and the never-dispatched depth-aware blur/upscale shaders were
	// removed, together with the ClearShaderCache double Release (E6). The shadows themselves are
	// traced inline in Lighting.hlsl / Water.hlsl, so their GPU cost sits in the engine's object rows.

	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual bool SupportsVR() override { return true; };

	PerFrame GetCommonBufferData();
};
