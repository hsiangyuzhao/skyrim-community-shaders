#pragma once

#include "Buffer.h"

struct IBL : Feature
{
public:
	virtual bool SupportsVR() override { return true; };
	virtual bool IsCore() const override { return false; };

	virtual inline std::string GetName() override { return "Image Based Lighting"; }
	virtual inline std::string GetShortName() override { return "ImageBasedLighting"; }
	virtual inline std::string_view GetShaderDefineName() override { return "IBL"; }
	virtual std::string_view GetCategory() const override { return "Lighting"; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Image Based Lighting provides realistic diffuse ambient lighting for exteriors.",
			{ "Realistic diffuse ambient lighting from environment maps",
				"Spherical harmonics-based ambient light calculation",
				"Enhanced exterior ambient lighting quality",
				"Configurable intensity and saturation, mixing with DALC" }
		};
	}

	bool HasShaderDefine(RE::BSShader::Type) override { return true; };

	std::unique_ptr<Texture2D> diffuseIBLTexture;
	std::unique_ptr<Texture2D> diffuseSkyIBLTexture;
	ID3D11ComputeShader* diffuseIBLCS = nullptr;

	virtual void RestoreDefaultSettings() override;
	virtual void DrawSettings() override;

	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;

	virtual void EarlyPrepass() override;
	virtual void Prepass() override;
	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;

	struct Settings
	{
		uint EnableDiffuseIBL = 1;
		uint PreserveFogLuminance = 0;
		uint UseStaticIBL = 1;
		uint EnableInterior = 0;
		float DiffuseIBLScale = 1.0f;
		float DALCAmount = 0.33f;
		float IBLSaturation = 1.0f;
		float FogAmount = 0.0f;
		uint EffectNormalization = 0;
		float EffectNormalizationMult = 5.0f;
		float MinEffectMult = 1.0f;
		// (B7) Per-source trim on the two probes GetIBLColor splits the ambient into. All four
		// default to 1.0 and each is an exact no-op at that value, so a default install renders
		// bit-for-bit what it rendered before they existed; see IBL.hlsli's GetIBLColor.
		// DiffuseIBLScale / IBLSaturation above stay where they are - they remain the master
		// gate applied by the callers on the combined result, these four sit underneath it.
		float EnvIBLScale = 1.0f;
		float SkyIBLScale = 1.0f;
		float EnvIBLSaturation = 1.0f;
		float SkyIBLSaturation = 1.0f;
		float pad;
	} settings;
	STATIC_ASSERT_ALIGNAS_16(Settings);

	eastl::unique_ptr<Texture2D> staticDiffuseIBLTexture = nullptr;
	eastl::unique_ptr<Texture2D> staticSpecularIBLTexture = nullptr;

	ID3D11ComputeShader* GetDiffuseIBLCS();

	/// (53y) "Ambient Follows Position, Not View" (this page): the diffuse IBL integrates the Dynamic Cubemaps capture with each texel weighted
	/// by where it was captured from (DiffuseIBLCS, IBL_FOLLOW_POSITION). Off = the 53u integral exactly. Saved as "FollowPosition", kept out
	/// of Settings because Settings is mirrored byte for byte in SharedData's IBLSettings (Lighting).
	bool followPosition = true;
	/// (53y) "Fill Directions Never Seen" (under it, default off, speculative): never-captured texels take the fallback level instead of the
	/// 53u infill. Saved as "FillNeverSeen".
	bool fillNeverSeen = false;
	ID3D11ComputeShader* diffuseIBLFollowCS = nullptr;
	bool followCompileFailed = false;
	struct alignas(16) FollowCB
	{
		float3 CaptureEye;
		uint ProbeIndex;
		float3 AnchorNow;
		uint ResetHistory;
		float LevelAlpha;
		float OutputAlpha;
		float ParallaxStart;
		float ParallaxEnd;
		float MinDistance;
		float LevelClamp;
		float CoverageFull;
		uint FillNeverSeen;
	};
	STATIC_ASSERT_ALIGNAS_16(FollowCB);
	std::unique_ptr<ConstantBuffer> followCB[2];
	std::unique_ptr<StructuredBuffer> followHistory;  ///< 16 float4: 8 per probe (output sh2 R G B, level, shape mean / output valid)
	winrt::com_ptr<ID3D11SamplerState> pointSampler;
	uint32_t followSeenReset[2] = { ~0u, ~0u };  ///< DynamicCubemaps::captureResetCount last seen per probe
	bool followWasActive = false;
	ID3D11ComputeShader* GetDiffuseIBLFollowCS();
	void DispatchFollow(ID3D11DeviceContext* a_context, int a_probe, ID3D11UnorderedAccessView* a_output, float a_dt);

	/// (53i) Diagnostics (Dynamic Cubemaps > Diagnostics, F12 "sky_light"): the L0 band of the two diffuse SH as a mean radiance
	/// (c0 x Y00), read back every 30 frames without waiting. [0] the plain probe (envTexture), [1] the sky probe (envReflectionsTexture).
	bool shValid = false;
	float shMeanRGB[2][3] = {};
	float shMeanLuminance[2] = {};
	std::array<winrt::com_ptr<ID3D11Texture2D>, 2> shStaging = {};
	bool shPending = false;
	uint32_t shFrame = 0;
	uint32_t shLastCopy = 0;
	void ReadBackSH();
};
