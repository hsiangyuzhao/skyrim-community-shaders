#pragma once
// Disable warning about structure padding due to alignment specifier
#pragma warning(disable: 4324)

/**
 * Motion Blur Effect
 * 
 * Three-pass compute shader approach based on CoD:AW:
 * 1. Reduction: Horizontal pass to [grid×height], then vertical to [grid×grid]
 * 2. Neighbor: Calculate neighborhood max velocities in 3×3 grid groups
 * 3. Blur: Apply motion blur using neighborhood velocities and depth comparison
 */

#include "../../Buffer.h"
#include "PostProcessFeature.h"
#include <EASTL/unique_ptr.h>

struct MotionBlur : public PostProcessFeature
{
	// Feature interface
	inline std::string GetType() const override { return "Motion Blur"; }
	inline std::string GetDesc() const override
	{
		return "Creates cinematic motion blur based on camera and object movement.";
	}
	virtual inline bool DisableInMainLoadingMenu() const override { return true; }

	// Constants
	static constexpr float MaxBlurRadius = 40.0f;
	static constexpr float DepthBiasFactor = 1.5f;
	static constexpr int UseDepthBounds = 1;
	static constexpr int FixedGridSize = 20;

	// Motion scale presets
	enum class MotionScale
	{
		VeryShort = 0,
		Short = 1,
		Medium = 2,
		Long = 3,
		VeryLong = 4
	};

	// Settings
	struct Settings
	{
		float VelocityScale = 300.0f;  // Will be mapped from MotionScale
		int SampleCount = 8;           // Doubled internally before sending to shader
		MotionScale ScalePreset = MotionScale::Medium;
		// (54o) Rework, F11 > Motion Blur page. New defaults; both switches at the old side give the pre-54o effect exactly.
		// "Camera Motion": true = Rotation Only (new: camera translation and object motion split from the G-buffer vectors, motionblur_prep),
		// false = All (old: the G-buffer vectors as they are).
		bool CameraRotationOnly = true;
		// "Edge Reconstruction": true = Fixed (new: tile = blur radius, linear depth compare, consistent spread units, shutter-fraction
		// lengths), false = Original (old: the four original passes).
		bool EdgeReconstructionFixed = true;
		float RotationStrength = 1.0f;     // camera turning
		float TranslationStrength = 0.0f;  // camera moving (walking, running, riding)
		float ObjectStrength = 1.0f;       // things that move on their own
	};
	Settings settings;

	// Function to map MotionScale enum to actual velocity scale value
	float GetScaleValueFromPreset(MotionScale preset) const
	{
		switch (preset) {
		case MotionScale::VeryShort:
			return 100.0f;
		case MotionScale::Short:
			return 200.0f;
		case MotionScale::Medium:
			return 300.0f;
		case MotionScale::Long:
			return 400.0f;
		case MotionScale::VeryLong:
			return 500.0f;
		default:
			return 300.0f;
		}
	}

	// D3D Resources
	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	winrt::com_ptr<ID3D11SamplerState> pointSampler;

	// Compute shaders
	winrt::com_ptr<ID3D11ComputeShader> horizontalPassShader;   // Pass 1a
	winrt::com_ptr<ID3D11ComputeShader> verticalPassShader;     // Pass 1b
	winrt::com_ptr<ID3D11ComputeShader> neighborMaxPassShader;  // Pass 2
	winrt::com_ptr<ID3D11ComputeShader> blurPassShader;         // Pass 3

	// (54o) Rework passes (motionblur_v2common.hlsli)
	winrt::com_ptr<ID3D11ComputeShader> prepShader;         // camera / object split -> velocity in the engine convention
	winrt::com_ptr<ID3D11ComputeShader> tileMaxShader;      // per tile of MaxRadius px
	winrt::com_ptr<ID3D11ComputeShader> neighborMaxShader;  // 3x3 tiles
	winrt::com_ptr<ID3D11ComputeShader> reconstructShader;  // McGuire 2012 / Jimenez 2014 gather

	// ConstantBuffer wrapper objects
	eastl::unique_ptr<ConstantBuffer> blurConstantBufferObj;
	eastl::unique_ptr<ConstantBuffer> reductionPassConstantBufferObj;

	// Textures
	eastl::unique_ptr<Texture2D> horizontalPassTexture;  // [grid x height]
	eastl::unique_ptr<Texture2D> verticalPassTexture;    // [grid x grid]
	eastl::unique_ptr<Texture2D> neighborMaxTexture;     // [grid x grid]
	eastl::unique_ptr<Texture2D> blurOutputTexture;      // Full resolution
	eastl::unique_ptr<Texture2D> prepVelocityTexture;    // (54o) render resolution, R16G16_FLOAT
	/// (54o rework 3) The motion vectors as they were when the depth copy kPOST_ZPREPASS_COPY was taken (Deferred.cpp, end of
	/// Main_RenderWorld_BlendedDecals): with that depth copy it tells which pixels a later pass gave motion but no depth (blended effects).
	eastl::unique_ptr<Texture2D> mvPreForwardTexture;
	std::uint32_t mvPreForwardFrame = UINT32_MAX;  ///< State::frameCount of the last copy
	static constexpr std::uint32_t kFlagPreForward = 1u, kFlagFirstPerson = 2u;
	/// (54o rework 3) Deferred.cpp, right after the depth copy: copies the motion vectors when the camera split runs.
	static void NotePreForward();
	void CopyPreForward();
	static inline MotionBlur* instance = nullptr;
	eastl::unique_ptr<Texture2D> tileMaxTexture;         // (54o) [tiles], R16G16_FLOAT, output pixels
	eastl::unique_ptr<Texture2D> tileNeighborTexture;    // (54o) [tiles], R16G16_FLOAT, output pixels
	eastl::unique_ptr<ConstantBuffer> v2ConstantBufferObj;  // (54o) MotionBlurV2CB
	uint32_t prepWidth = 0, prepHeight = 0;
	uint32_t tileCountX = 0, tileCountY = 0;
	/// (54o) When set, the original horizontal and blur passes read this velocity texture instead of the G-buffer vectors.
	ID3D11ShaderResourceView* velocityOverride = nullptr;
	/// (54o) "Running + reason" for the page (updated every Draw).
	std::string statusText = "Not running: no frame drawn with Motion Blur on yet.";

	// Dimensions tracking
	uint32_t lastWidth = 0;
	uint32_t lastHeight = 0;

	// Constant buffer structs
	struct alignas(16) MotionBlurConstantBuffer
	{
		float VelocityScale;
		int32_t SampleCount;
	};

	struct alignas(16) ReductionPassConstantBuffer
	{
		float VelocityScale;
	};

	// (54o) Must match motionblur_v2common.hlsli
	struct alignas(16) MotionBlurV2ConstantBuffer
	{
		float InvViewProj[16];
		float ViewProjUnjittered[16];
		float PrevViewProjUnjittered[16];
		float4 CameraDelta;
		float4 Strengths;
		float4 DepthParams;
		float2 OutputSize;
		float2 VelocitySize;
		float ShutterFraction;
		float MaxRadiusPx;
		uint32_t SampleCount;
		uint32_t TileSize;
		uint32_t TileCount[2];
		float SoftZ;
		uint32_t Flags;  // (54o rework 3) kFlagPreForward, kFlagFirstPerson (motionblur_v2common.hlsli)
	};
	static_assert(sizeof(MotionBlurV2ConstantBuffer) == 18 * 16);

	/// (54o) Shutter fraction per Motion Length preset: monotonic (the original mapping gave longer presets a shorter cap).
	static float GetShutterFromPreset(MotionScale preset)
	{
		constexpr float kShutter[] = { 0.25f, 0.375f, 0.5f, 0.75f, 1.0f };
		const int i = std::clamp(static_cast<int>(preset), 0, 4);
		return kShutter[i];
	}

	// CB instances
	MotionBlurConstantBuffer motionBlurCB;
	ReductionPassConstantBuffer reductionPassCB;

	// Cache for optimization
	MotionBlurConstantBuffer lastMotionBlurCB = {};
	ReductionPassConstantBuffer lastReductionPassCB = {};

	// Interface methods
	void SetupResources() override;
	void SetupShaders() override;
	void ReleaseResources() override;
	void ClearShaderCache() override;
	void RestoreDefaultSettings() override;
	void LoadSettings(json&) override;
	void SaveSettings(json&) override;
	void DrawSettings() override;
	void Draw(TextureInfo&) override;

	// Helper methods
	void CompileComputeShaders();
	bool CheckAndResizeResources(const TextureInfo& inout_tex);
	bool UpdateConstantBuffers();
	void SetupComputePass(ID3D11ComputeShader* shader,
		ID3D11ShaderResourceView** srvs,
		uint32_t srvCount,
		ID3D11UnorderedAccessView* uav,
		ID3D11Buffer* constantBuffer);
	void ClearComputeResources(uint32_t srvCount = 1);
	void ExecuteHorizontalPass();
	void ExecuteVerticalPass();
	void ExecuteNeighborMaxPass();
	void ExecuteBlurPass(TextureInfo& inout_tex);

	// (54o)
	void DrawRework(TextureInfo& inout_tex, ID3D11ShaderResourceView* motionVectorSRV, ID3D11Texture2D* motionVectorTexture, ID3D11ShaderResourceView* depthSRV,
		ID3D11ShaderResourceView* depthPreSRV);
	bool EnsureReworkResources(uint32_t a_velocityWidth, uint32_t a_velocityHeight, uint32_t a_outputWidth, uint32_t a_outputHeight, bool a_split, bool a_fixed);
};