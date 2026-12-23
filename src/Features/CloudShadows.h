#pragma once

#include "CloudCaptureWindow.h"

// TODO: consider cam height in cloud intersection

struct CloudShadows : Feature
{
private:
	static constexpr std::string_view MOD_ID = "139185";

public:
	struct alignas(16) Settings
	{
		float Opacity = 0.8f;
		float pad[3];
	};

	Settings settings;

	virtual inline std::string GetName() override { return "Cloud Shadows"; }
	virtual inline std::string GetShortName() override { return "CloudShadows"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual std::string_view GetCategory() const override { return "Sky"; }
	virtual inline std::string_view GetShaderDefineName() override { return "CLOUD_SHADOWS"; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Adds realistic cloud shadows that move across the landscape, creating dynamic lighting changes as clouds pass overhead, enhancing atmospheric immersion.",
			{ "Dynamic cloud shadow projection on terrain and objects",
				"Configurable shadow opacity for artistic control",
				"Real-time shadow movement synchronized with cloud motion",
				"Cubemap-based shadow calculation for accurate projection",
				"Enhanced sky rendering integration" }
		};
	}
	virtual inline bool HasShaderDefine(RE::BSShader::Type) override { return true; }

	bool overrideSky = false;
	void SkyShaderHacks();

	// ---- (54q-cloudfix3) The occlusion is captured only in the reflection cube pass (official CS #2872, #3331, #3166) ----
	// The cube renders outdoors every frame, with or without water (WaterReflectionCubemapFix). Each cloud layer of the current
	// weather drawn into a reflection face also writes the occlusion of that face (fourth render target).
	static constexpr int kMaxCloudLayers = RE::Clouds::kTotalLayers;
	/// Faces the reflection cube draws per frame: the engine asks for 2, Batch39Engine::FilterCubemapFaces draws 1 (permanent
	/// since 44f), so a whole cube takes 6 frames.
	static constexpr uint32_t kCaptureFacesPerFrame = 1;
	static constexpr uint32_t kCaptureFramesPerCube = 6 / kCaptureFacesPerFrame;
	/** @brief (#3331) The occlusion is bound at t25 only while this reports it current. */
	CloudCaptureWindow captureWindow{ .framesPerCube = kCaptureFramesPerCube };
	/** @brief (#3166) Set when a face of the occlusion was written since it was last copied for binding. */
	bool occlusionChanged = true;
	/** @brief (#2872) Set once the occlusion has been cleared for a weather without cloud layers. */
	bool occlusionClearedWithoutClouds = false;

	/** @brief (#2872) The index of the current weather's cloud layer this pass draws, or -1 (slots past numLayers can hold a previous weather's geometry). */
	int FindCloudLayer(RE::BSRenderPass* Pass) const;
	/** @brief The occlusion copy this frame's draws read, or null (not loaded, no full sky, or the capture window is not current). The one decision every reader uses. */
	ID3D11ShaderResourceView* ReflectionShadowSRV() const;
	/** @brief (#3331) The one t25 binding: binds ReflectionShadowSRV() for pixel and compute shaders. */
	void BindOcclusion();

	std::unique_ptr<Texture2D> texCubemapCloudOcc;
	std::unique_ptr<Texture2D> texCubemapCloudOccCopy;

	ID3D11RenderTargetView* cubemapCloudOccRTVs[6] = { nullptr };
	ID3D11RenderTargetView* cubemapCloudOccCopyRTVs[6] = { nullptr };

	ID3D11BlendState* cloudShadowBlendState = nullptr;

	virtual void SetupResources() override;

	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void RestoreDefaultSettings() override;

	void CheckResourcesSide(int side);
	void ModifySky(RE::BSRenderPass* Pass);

	virtual void ReflectionsPrepass() override;
	virtual void EarlyPrepass() override;

	virtual inline void PostPostLoad() override { Hooks::Install(); }

	struct Hooks
	{
		struct BSSkyShader_SetupMaterial
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_vfunc<0x6, BSSkyShader_SetupMaterial>(RE::VTABLE_BSSkyShader[0]);
			logger::info("[Cloud Shadows] Installed hooks");
		}
	};
	virtual bool SupportsVR() override { return true; };

private:
	/** @brief (#2978) Once per frame: ReflectionsPrepass runs before every reflection cube call. */
	Util::FrameChecker reflectionsPrepassFrame;
};
