#pragma once

#include <winrt/base.h>

struct WaterEffects : Feature
{
private:
	static constexpr std::string_view MOD_ID = "112762";

public:
	winrt::com_ptr<ID3D11ShaderResourceView> causticsView;
	virtual inline std::string GetName() override { return "Water Effects"; }
	virtual inline std::string GetShortName() override { return "WaterEffects"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline std::string_view GetShaderDefineName() override { return "WATER_EFFECTS"; }
	virtual std::string_view GetCategory() const override { return "Water"; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Water Effects enhances water rendering with realistic caustics and underwater lighting effects.\n"
			"This feature adds dynamic light patterns and improved water visual quality.",
			{ "Realistic water caustics",
				"Enhanced underwater lighting",
				"Dynamic light patterns on water surfaces",
				"Improved water visual fidelity",
				"Atmospheric underwater effects" }
		};
	}

	bool HasShaderDefine(RE::BSShader::Type shaderType) override;

	/// (W1) Water body and ripples (F11 > Water > Water Effects > Water Body / Ripples and Flow). One new/old switch per fix; all off = 54o.
	struct Settings
	{
		bool BodyShadows = true;         ///< Water Body: Shadows and Sky Occlusion
		bool BodyAbsorption = true;      ///< Water Body: Colour by Depth (per-channel absorption; deep colour on far water)
		bool RefractionDepth = true;     ///< Refraction: Scale by Depth (+ clamp to the rendered area, official #3377)
		bool StrongRipples = true;       ///< Ripples: Stronger, Keep Surface Detail
		bool FlowMipFix = true;          ///< Flowing Water: Sharp, Stable Normals (official #2644)
		bool ShoreFoam = true;           ///< Shore Foam
		bool RapidsWhiteWater = false;   ///< Rapids White Water (off: Natural Waterfalls already places foam meshes on rapids)
	};
	Settings settings;

	/// (W1) SharedData::Batch39Flags bits 24-30 (Batch39Engine::ShaderFlag::W1*); 0 while the feature is not loaded.
	uint32_t ShaderFlagBits() const;
	/// (W1) Every water draw (WaterReflections::OnDraw): counts the main water passes by their permutation for the "running" lines.
	static void NoteWaterDraw(uint32_t a_pixelDescriptor);

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual void SetupResources() override;

	virtual void Prepass() override;

	virtual void DrawSettings() override;
	// (A1 item 10) "Water Caustics Follow the Sun" (OcclusionOwners::settings.CausticsSun), saved here ("CausticsFollowSun").
	virtual void SaveSettings(json& o_json) override;
	virtual void LoadSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;

	virtual bool SupportsVR() override { return true; };
};
