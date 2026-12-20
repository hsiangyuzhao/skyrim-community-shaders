#pragma once
// Disable warning about structure padding due to alignment specifier
#pragma warning(disable: 4324)

/**
 * Motion Blur Effect (V2 M5: one path)
 *
 * prep -> tile max -> neighbour max -> reconstruct (motionblur_v2common.hlsli):
 * 1. prep: camera / object split from the G-buffer motion vectors and depth (camera motion relative to the player, the player's own
 *    motion, things that move by themselves), in the engine's velocity convention;
 * 2. tile max over tiles of the largest blur reach, then the 3x3 neighbour max;
 * 3. reconstruct: McGuire et al. 2012 / Jimenez 2014 gather with a linear-depth near/far test.
 * Streak = on-screen speed x the user's exposure time (MotionBlurParams). Any of the four shaders missing: the frame passes through.
 */

#include "../../Buffer.h"
#include "Features/PostProcessing/MotionBlurParams.h"
#include "Features/Upscaling/RenderSpace.h"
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

	// Settings. (V2 M5) Keys of removed settings in an old file (VelocityScale, ScalePreset, CameraRotationOnly, EdgeReconstructionFixed)
	// are ignored when read (from_json reads only these fields) and are not written back.
	struct Settings
	{
		int SampleCount = 8;  // Doubled internally before sending to shader
		// (V2 M1) Exposure time, milliseconds: streak = on-screen speed x this, at any frame rate (MotionBlurParams).
		float ExposureTimeMs = MotionBlurParams::kDefaultExposureMs;
		float RotationStrength = 1.0f;     // camera motion relative to the player (turning; in third person also orbiting)
		float TranslationStrength = 0.0f;  // the player's own motion carrying the camera (walking, running, riding)
		float ObjectStrength = 1.0f;       // things that move on their own
	};
	Settings settings;

	// D3D Resources
	winrt::com_ptr<ID3D11SamplerState> linearSampler;
	winrt::com_ptr<ID3D11SamplerState> pointSampler;

	// Compute shaders (motionblur_v2common.hlsli), compiled at startup (SetupShaders)
	winrt::com_ptr<ID3D11ComputeShader> prepShader;         // camera / object split -> velocity in the engine convention
	winrt::com_ptr<ID3D11ComputeShader> tileMaxShader;      // per tile of MaxRadius px
	winrt::com_ptr<ID3D11ComputeShader> neighborMaxShader;  // 3x3 tiles
	winrt::com_ptr<ID3D11ComputeShader> reconstructShader;  // McGuire 2012 / Jimenez 2014 gather

	// Textures
	eastl::unique_ptr<Texture2D> blurOutputTexture;    // output size, the colour format
	eastl::unique_ptr<Texture2D> prepVelocityTexture;  // (54o) R16G16_FLOAT, the motion-vector texture's size and layout (54p: valid in the render rectangle)
	/// (54o rework 3) The motion vectors as they were when the depth copy kPOST_ZPREPASS_COPY was taken (Deferred.cpp, end of
	/// Main_RenderWorld_BlendedDecals): with that depth copy the prep tells which pixels a later pass gave motion but no depth (blended effects)
	/// and finds the first-person view model.
	eastl::unique_ptr<Texture2D> mvPreForwardTexture;
	std::uint32_t mvPreForwardFrame = UINT32_MAX;  ///< State::frameCount of the last copy
	static constexpr std::uint32_t kFlagPreForward = 1u, kFlagFirstPerson = 2u;
	/// (54o rework 3) Deferred.cpp, right after the depth copy: copies the motion vectors while the effect runs.
	static void NotePreForward();
	void CopyPreForward();
	static inline MotionBlur* instance = nullptr;
	eastl::unique_ptr<Texture2D> tileMaxTexture;            // (54o) [tiles], R16G16_FLOAT, output pixels
	eastl::unique_ptr<Texture2D> tileNeighborTexture;       // (54o) [tiles], R16G16_FLOAT, output pixels
	eastl::unique_ptr<ConstantBuffer> v2ConstantBufferObj;  // (54o) MotionBlurV2CB
	/// (54p) MotionBlurRenderSpaceCB (b1 of every pass, motionblur_renderspace.hlsli): the frame's render space, filled once per Draw.
	eastl::unique_ptr<ConstantBuffer> renderSpaceConstantBufferObj;
	uint32_t prepWidth = 0, prepHeight = 0;
	uint32_t tileCountX = 0, tileCountY = 0;
	uint32_t outputWidth = 0, outputHeight = 0;  ///< the size blurOutputTexture was built for
	/// (54o) "Running + reason" for the page (updated every Draw).
	std::string statusText = "Not running: no frame drawn with Motion Blur on yet.";
	bool layoutWarned = false;         ///< (54p) the "texture sizes disagree" warning was logged
	bool depthFallbackWarned = false;  ///< (54p) the "final depth has no shader view" warning was logged
	std::uint64_t skippedFrames = 0;   ///< (V2 M4/M5) frames passed through (view reset, no player position / frame time, a shader missing)
	std::string lastSkipReason;

	// (54o) Must match motionblur_v2common.hlsli. (54p) Defined in MotionBlurParams.h so tools\motionblur_gpu_test fills the same layout.
	using MotionBlurV2ConstantBuffer = MotionBlurParams::V2Constants;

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
	void SetupComputePass(ID3D11ComputeShader* shader,
		ID3D11ShaderResourceView** srvs,
		uint32_t srvCount,
		ID3D11UnorderedAccessView* uav,
		ID3D11Buffer* constantBuffer);
	void ClearComputeResources(uint32_t srvCount = 1);

	/// (54p) a_space: the frame's render space (MotionVectors::FrameRenderSpace); a_depthSRV: the pre-upscale final depth (render space).
	void DrawPasses(TextureInfo& inout_tex, const RenderSpace::Space& a_space, ID3D11ShaderResourceView* motionVectorSRV, ID3D11Texture2D* motionVectorTexture,
		ID3D11ShaderResourceView* depthSRV, ID3D11ShaderResourceView* depthPreSRV);
	/// Output texture (output size, colour format), prep velocity (motion-vector size), tile textures (output size / tile).
	bool EnsureResources(const D3D11_TEXTURE2D_DESC& a_colorDesc, uint32_t a_velocityWidth, uint32_t a_velocityHeight);
};
