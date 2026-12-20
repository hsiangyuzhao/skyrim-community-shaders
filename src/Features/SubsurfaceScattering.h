#pragma once

#include "Buffer.h"

#define SSSS_N_SAMPLES 21

struct SubsurfaceScattering : Feature
{
private:
	static constexpr std::string_view MOD_ID = "114114";

public:
	struct DiffusionProfile
	{
		float BlurRadius;
		float Thickness;
		float3 Strength;
		float3 Falloff;
	};

	/// (batch 38, item 3) Albedo handling of the upgraded Separable SSS (upstream 98ffc7f66).
	enum ScatterMode : int
	{
		kPreScatter = 0,
		kPostScatter = 1,
		kPreAndPostScatter = 2,
	};

	struct Settings
	{
		uint EnableCharacterLighting = false;
		float CharacterLightingStrength = 1.0f;
		int SSMode = 1;
		// (batch 38, item 3) The SSS upgrade (diffuse-extraction pre-pass, scatter modes, LL albedo
		// fix) is the only path since 44f; the 37c shaders are gone. Old key Batch38Upgrade ignored.
		/// (batch 38, item 3) Separable SSS only; Burley always takes the albedo out fully.
		int ScatterMode = kPreAndPostScatter;
		DiffusionProfile BaseProfile{ 0.5f, 1.0f, { 0.48f, 0.41f, 0.28f }, { 0.56f, 0.56f, 0.56f } };
		DiffusionProfile HumanProfile{ 0.5f, 1.0f, { 0.48f, 0.41f, 0.28f }, { 1.0f, 0.37f, 0.3f } };
		uint BurleySamples = 16;
		float4 MeanFreePathBase = { 0.56f, 0.56f, 0.56f, 2.67f };
		float4 MeanFreePathHuman = { 1.0f, 0.37f, 0.3f, 2.67f };
		// (53ag) Fixes (each default on, all off = 53af; shader bits SSSCommon.hlsli kSSSFix*, sent in BaseProfile.z / .w):
		bool FixBurleyUnits = true;       // B1 "Burley: Correct Units"
		bool FixBurleyProfile = true;     // B3 "Burley: One Consistent Profile"
		bool FixBurleyStratified = true;  // port cf579d611 "Burley: Stratified Samples"
		bool FixRoundKernel = true;       // B2 "Round Scatter (True Vertical Scale)"
		bool FixSampleBounds = true;      // ports 643c9ea4e / 01e6baa "Taps Kept Inside the Picture"
		bool FixSkinTaps = true;          // B4 "Separable: Skin Taps Only"
	};

	Settings settings;

	float CharacterLightingStrengthOriginal = -1.0f;

	struct alignas(16) Kernel
	{
		float4 Sample[SSSS_N_SAMPLES];
	};
	STATIC_ASSERT_ALIGNAS_16(Kernel);

	struct alignas(16) BlurCB
	{
		Kernel BaseKernel;
		Kernel HumanKernel;
		float4 BaseProfile;
		float4 HumanProfile;
		float SSSS_FOVY;
		uint BurleySamples;
		uint ScatterMode;      // (batch 38) v2 shaders only; padding for the 37c shaders
		uint PrepassMaskOnly;  // (batch 38) v2 pre-pass writes skin pixels only (Burley)
		float4 MeanFreePathBase;
		float4 MeanFreePathHuman;
	};
	STATIC_ASSERT_ALIGNAS_16(BlurCB);

	std::unique_ptr<ConstantBuffer> blurCB;
	BlurCB blurCBData{};

	bool validMaterial = true;
	bool updateKernels = true;
	bool validMaterials = false;

	std::unique_ptr<Texture2D> blurHorizontalTemp;
	std::unique_ptr<Texture2D> sssGuide;
	/// (batch 38) Lit image with the albedo taken out (pre-pass output).
	std::unique_ptr<Texture2D> diffuseNoAlbedoTex;

	// (batch 38) v2 shaders (the only ones since 44f)
	ID3D11ComputeShader* prepassSSV2 = nullptr;
	ID3D11ComputeShader* horizontalSSBlurV2 = nullptr;
	ID3D11ComputeShader* verticalSSBlurV2 = nullptr;
	ID3D11ComputeShader* burleySSV2 = nullptr;
	bool blurOneRule = false;  // (stage C) the blur objects are the HR_ONE_RULE build

	/// @brief (batch 38) Whether DrawSSS ran at all in the last ~second (faces on screen).
	std::chrono::steady_clock::time_point lastDrawTime{};
	RE::BGSKeyword* isBeastRaceKeyword = nullptr;

	virtual inline std::string GetName() override { return "Subsurface Scattering"; }
	virtual inline std::string GetShortName() override { return "SubsurfaceScattering"; }
	virtual inline std::string GetFeatureModLink() override { return MakeNexusModURL(MOD_ID); }
	virtual inline std::string_view GetShaderDefineName() override { return "SSS"; }
	virtual std::string_view GetCategory() const override { return "Characters"; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Subsurface Scattering simulates light penetration through translucent materials like skin, creating more realistic character lighting.\n"
			"This technique makes organic materials appear more lifelike and natural.",
			{ "Realistic skin lighting",
				"Light penetration simulation",
				"Separate profiles for different materials",
				"Enhanced character appearance",
				"Configurable scattering properties" }
		};
	}

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	virtual void SetupResources() override;
	/// (46q) Size Buffers to Render Resolution: the work textures at a size (may throw) / re-made when the render size changes.
	void CreateTextures(UINT a_width, UINT a_height);
	bool EnsureTextures();
	int retryFrames = 0;
	virtual void Reset() override;
	virtual void RestoreDefaultSettings() override;

	virtual void DrawSettings() override;

	float3 Gaussian(DiffusionProfile& a_profile, float variance, float r);
	float3 Profile(DiffusionProfile& a_profile, float r);
	void CalculateKernel(DiffusionProfile& a_profile, Kernel& kernel);

	void DrawSSS();

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void ClearShaderCache() override;
	virtual void PrecompileLazy() override;  // (54o) the four blur passes
	virtual void PrecompileAllVariants() override;  // (stage C) the blur passes, both History Reset builds
	void SyncHistoryRule();                         // (stage C) drops the blur objects after a History Reset switch change
	ID3D11ComputeShader* GetComputeShaderPrepassV2();
	ID3D11ComputeShader* GetComputeShaderHorizontalBlurV2();
	ID3D11ComputeShader* GetComputeShaderVerticalBlurV2();
	ID3D11ComputeShader* GetComputeShaderBurleyV2();

	/// @brief (batch 38) The upgraded chain: pre-pass, then Separable or Burley straight into MAIN (+ DLSS-RR guide).
	void DrawSSSUpgrade(const Util::DispatchCount& a_dispatchCount);
	void DrawFixes53ag();  // (53ag)
	/// @brief (batch 38) Settings UI of the upgrade (Separable scatter mode).
	void DrawBatch38Settings();

	virtual void DataLoaded() override;
	virtual void PostPostLoad() override;

	void BSLightingShader_SetupSkin(RE::BSRenderPass* Pass);

	struct Hooks
	{
		struct BSLightingShader_SetupGeometry
		{
			static void thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags);
			static inline REL::Relocation<decltype(thunk)> func;
		};

		static void Install()
		{
			stl::write_vfunc<0x6, BSLightingShader_SetupGeometry>(RE::VTABLE_BSLightingShader[0]);
			logger::info("[SSS] Installed hooks");
		}
	};

	virtual bool SupportsVR() override { return true; };
};
