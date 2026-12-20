#include "MotionBlur.h"
#include "Features/Upscaling/MotionVectors.h"  // (54p) the frame's render space
#include "Features/Upscaling/WorldCamera.h"    // (54o) the one world-camera read
#include "ShaderCache.h"
#include "State.h"              // (54o rework 3) frameCount
#include "Utils/ViewHistory.h"  // (V2 M4) view resets

#pragma warning(disable: 4324)

// Define serialization for settings
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	MotionBlur::Settings,
	VelocityScale,
	SampleCount,
	ExposureTimeMs,
	CameraRotationOnly,
	EdgeReconstructionFixed,
	RotationStrength,
	TranslationStrength,
	ObjectStrength)

void MotionBlur::SetupResources()
{
	auto device = globals::d3d::device;

	// Create samplers
	D3D11_SAMPLER_DESC samplerDesc = {
		.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR,
		.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP,
		.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP,
		.ComparisonFunc = D3D11_COMPARISON_NEVER,
		.MinLOD = 0,
		.MaxLOD = D3D11_FLOAT32_MAX
	};

	device->CreateSamplerState(&samplerDesc, linearSampler.put());

	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	device->CreateSamplerState(&samplerDesc, pointSampler.put());

	// Initialize constant buffer structs
	motionBlurCB = {
		.VelocityScale = settings.VelocityScale,
		.SampleCount = (settings.SampleCount * 2) & ~1  // Double and ensure it's always even
	};

	reductionPassCB = {
		.VelocityScale = settings.VelocityScale
	};

	// Create the actual D3D constant buffers
	try {
		// Create constant buffers using the ConstantBuffer helper class
		blurConstantBufferObj = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<MotionBlurConstantBuffer>());
		reductionPassConstantBufferObj = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<ReductionPassConstantBuffer>());
		v2ConstantBufferObj = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<MotionBlurV2ConstantBuffer>());             // (54o)
		renderSpaceConstantBufferObj = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<RenderSpace::ShaderConstants>());  // (54p)

		// Initial update
		blurConstantBufferObj->Update(motionBlurCB);
		reductionPassConstantBufferObj->Update(reductionPassCB);

		// Cache the initial values
		lastMotionBlurCB = motionBlurCB;
		lastReductionPassCB = reductionPassCB;
	} catch (const std::exception& e) {
		logger::error("Motion blur error initializing constant buffers: {}", e.what());
	}

	instance = this;  // (54o rework 3) NotePreForward
	logger::info("Motion blur resources initialized");
}

// (batch 16, item P14) Shader compilation is no longer part of SetupResources, so that the
// memory SetupResources allocates can be handed back while the effect is off without paying
// a D3DCompileFromFile on every re-enable.
void MotionBlur::SetupShaders()
{
	CompileComputeShaders();
}

// (batch 16, item P14) Mirror of SetupResources plus CheckAndResizeResources: motion blur is
// the one sub-feature that was already allocating its grid textures lazily, so the release
// side has to cover both. Zeroing lastWidth/lastHeight is what makes CheckAndResizeResources
// rebuild them from scratch on the next draw.
void MotionBlur::ReleaseResources()
{
	blurConstantBufferObj = nullptr;
	reductionPassConstantBufferObj = nullptr;

	horizontalPassTexture = nullptr;
	verticalPassTexture = nullptr;
	neighborMaxTexture = nullptr;
	blurOutputTexture = nullptr;

	lastWidth = lastHeight = 0;
	v2ConstantBufferObj = nullptr;           // (54o)
	renderSpaceConstantBufferObj = nullptr;  // (54p)
	prepVelocityTexture = nullptr;
	tileMaxTexture = nullptr;
	mvPreForwardTexture = nullptr;  // (54o rework 3)
	tileNeighborTexture = nullptr;
	prepWidth = prepHeight = tileCountX = tileCountY = 0;
}

void MotionBlur::CompileComputeShaders()
{
	// Clear existing shaders
	horizontalPassShader = nullptr;
	verticalPassShader = nullptr;
	neighborMaxPassShader = nullptr;
	blurPassShader = nullptr;
	prepShader = nullptr;
	tileMaxShader = nullptr;
	neighborMaxShader = nullptr;
	reconstructShader = nullptr;

	struct ShaderInfo
	{
		winrt::com_ptr<ID3D11ComputeShader>* shader;
		const char* filename;
	};

	ShaderInfo shaders[] = {
		{ &horizontalPassShader, "motionblur_horizontalpass.cs.hlsl" },
		{ &verticalPassShader, "motionblur_verticalpass.cs.hlsl" },
		{ &neighborMaxPassShader, "motionblur_neighborpass.cs.hlsl" },
		{ &blurPassShader, "motionblur_blurpass.cs.hlsl" },
		// (54o) Rework passes, compiled with the originals at startup (no first-use compile).
		{ &prepShader, "motionblur_prep.cs.hlsl" },
		{ &tileMaxShader, "motionblur_tilemax.cs.hlsl" },
		{ &neighborMaxShader, "motionblur_neighbormax.cs.hlsl" },
		{ &reconstructShader, "motionblur_reconstruct.cs.hlsl" }
	};

	// Compile each shader
	for (const auto& info : shaders) {
		auto path = std::filesystem::path("Data\\Shaders\\PostProcessing\\MotionBlur") / info.filename;

		try {
			auto rawPtr = reinterpret_cast<ID3D11ComputeShader*>(
				Util::CompileShader(path.c_str(), {}, "cs_5_0", "main"));

			if (rawPtr) {
				info.shader->attach(rawPtr);
				logger::info("Compiled shader: {}", info.filename);
			} else {
				logger::error("Failed to compile shader: {}", info.filename);
			}
		} catch (const std::exception& e) {
			logger::error("Failed to compile {}: {}", info.filename, e.what());
		}
	}

	if (!horizontalPassShader || !verticalPassShader || !neighborMaxPassShader || !blurPassShader) {
		logger::error("One or more motion blur shaders failed to compile");
	}
	if (!prepShader || !tileMaxShader || !neighborMaxShader || !reconstructShader)
		logger::error("One or more motion blur rework shaders failed to compile: the switches that need them fall back to the original passes");
}

void MotionBlur::ClearShaderCache()
{
	// Release resources
	horizontalPassShader = nullptr;
	verticalPassShader = nullptr;
	neighborMaxPassShader = nullptr;
	blurPassShader = nullptr;

	horizontalPassTexture = nullptr;
	verticalPassTexture = nullptr;
	neighborMaxTexture = nullptr;
	blurOutputTexture = nullptr;

	// Release constant buffer objects
	blurConstantBufferObj = nullptr;
	reductionPassConstantBufferObj = nullptr;

	// (54o)
	prepShader = nullptr;
	tileMaxShader = nullptr;
	neighborMaxShader = nullptr;
	reconstructShader = nullptr;
	prepVelocityTexture = nullptr;
	tileMaxTexture = nullptr;
	mvPreForwardTexture = nullptr;  // (54o rework 3)
	tileNeighborTexture = nullptr;
	v2ConstantBufferObj = nullptr;
	renderSpaceConstantBufferObj = nullptr;  // (54p)
	prepWidth = prepHeight = tileCountX = tileCountY = 0;

	lastWidth = lastHeight = 0;
}

void MotionBlur::RestoreDefaultSettings()
{
	// Reset to defaults
	settings = Settings{};
	settings.VelocityScale = 300.0f;
	settings.SampleCount = 8;  // 8 base samples = 16 actual samples
}

void MotionBlur::LoadSettings(json& j)
{
	try {
		settings = j;

		// Enforce valid ranges
		settings.VelocityScale = std::clamp(settings.VelocityScale, 10.0f, 800.0f);
		settings.SampleCount = std::clamp(settings.SampleCount, 8, 16);
		settings.RotationStrength = std::clamp(settings.RotationStrength, 0.0f, 1.0f);  // (54o)
		settings.TranslationStrength = std::clamp(settings.TranslationStrength, 0.0f, 1.0f);
		settings.ObjectStrength = std::clamp(settings.ObjectStrength, 0.0f, 1.0f);
		// (V2 M1) An old file's ScalePreset is not a field any more: from_json ignores it (no error, nothing else rewritten).
		if (!std::isfinite(settings.ExposureTimeMs))
			settings.ExposureTimeMs = MotionBlurParams::kDefaultExposureMs;
		settings.ExposureTimeMs = std::clamp(settings.ExposureTimeMs, MotionBlurParams::kMinExposureMs, MotionBlurParams::kMaxExposureMs);
	} catch (json::exception&) {
		RestoreDefaultSettings();
	}
}

void MotionBlur::SaveSettings(json& j)
{
	j = settings;
}

void MotionBlur::DrawSettings()
{
	ImGui::Text("Motion Blur Settings");

	// (V2 M1) Exposure time in milliseconds, in place of the five "Motion Length" presets: the streak is the on-screen speed x this time
	// (MotionBlurParams::ExposureFraction: per-frame motion x exposure / the frame's real time, at most one frame).
	ImGui::SliderFloat("Exposure Time (ms)", &settings.ExposureTimeMs, MotionBlurParams::kMinExposureMs, MotionBlurParams::kMaxExposureMs, "%.1f",
		ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("How long the virtual camera shutter stays open. Longer = longer motion blur streaks; 0 = no blur.");
		ImGui::TextUnformatted("A streak is how far a point moves on screen during this time, so the same camera turn gives the same blur");
		ImGui::TextUnformatted("at any frame rate (40, 60 or 120 fps). At most one frame's worth: above the frame time, the streak is one frame's movement.");
		ImGui::Text("No streak is longer than %.0f%% of the screen width, at any resolution or upscaler setting.", MotionBlurParams::kMaxStreakWidthFraction * 100.0f);
		ImGui::Text("Default %.1f ms (about 1/8 of a frame at 60 fps). Applies with Edge Reconstruction: Fixed (new);", MotionBlurParams::kDefaultExposureMs);
		ImGui::TextUnformatted("Edge Reconstruction: Original (old) keeps its own fixed length.");
	}

	// Samples (each UI sample represents 2 actual samples)
	ImGui::SliderInt("Samples", &settings.SampleCount, 8, 16, "%d");
	ImGui::SameLine();
	ImGui::TextDisabled("(?)");
	if (ImGui::IsItemHovered()) {
		ImGui::BeginTooltip();
		ImGui::Text("Sample count is doubled internally for smoother results.\nMore samples = better quality but slower performance");
		ImGui::EndTooltip();
	}

	// (54o) Rework switches, alphabetical: "Camera Motion", then "Edge Reconstruction". Both at the old side = the original effect exactly.
	ImGui::SeparatorText("Rework (A/B)");
	static constexpr const char* kCameraMotion[] = { "All (old)", "Rotation Only (new)" };
	int cameraMotion = settings.CameraRotationOnly ? 1 : 0;
	if (ImGui::Combo("Camera Motion", &cameraMotion, kCameraMotion, IM_ARRAYSIZE(kCameraMotion)))
		settings.CameraRotationOnly = cameraMotion == 1;
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("Which movement gets blurred.");
		ImGui::TextUnformatted("All (old): every on-screen movement, so running forward blurs the buildings ahead (they zoom outwards on screen).");
		ImGui::TextUnformatted("Rotation Only (new): turning the camera blurs (in third person: the camera moving around your character, who stays sharp);");
		ImGui::TextUnformatted("your character's own movement (walking, running, riding) blurs only by Walking Blur Strength;");
		ImGui::TextUnformatted("things that move by themselves (people, animals, objects) keep their full blur.");
	}
	if (settings.CameraRotationOnly) {
		ImGui::Indent();
		ImGui::SliderFloat("Turning Blur Strength", &settings.RotationStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted("Blur from turning the camera, i.e. the camera's movement relative to your character (first person: turning; third person: also orbiting). 1 = full.");
		ImGui::SliderFloat("Walking Blur Strength", &settings.TranslationStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted("Blur from your character moving through the world, which carries the camera along (walking, running, riding). 0 = none (default), 1 = as with All.");
		ImGui::SliderFloat("Moving Object Blur Strength", &settings.ObjectStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted("Blur of things that move by themselves (people, animals, objects). 1 = full.");
		ImGui::Unindent();
	}
	static constexpr const char* kEdges[] = { "Original (old)", "Fixed (new)" };
	int edges = settings.EdgeReconstructionFixed ? 1 : 0;
	if (ImGui::Combo("Edge Reconstruction", &edges, kEdges, IM_ARRAYSIZE(kEdges)))
		settings.EdgeReconstructionFixed = edges == 1;
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("How the blur is spread around moving edges.");
		ImGui::TextUnformatted("Original (old): screen cut into 20 x 20 large cells, near/far test not working, its own fixed length (Exposure Time does not apply).");
		ImGui::TextUnformatted("Fixed (new): cells as large as the longest blur, a working near/far test (fast ground no longer smears onto the house behind it),");
		ImGui::TextUnformatted("streak length = the on-screen movement during the Exposure Time (the same at any frame rate), at most a fixed share of the screen width.");
	}
	ImGui::TextDisabled("%s", statusText.c_str());
}

void MotionBlur::Draw(TextureInfo& inout_tex)
{
	// Skip if disabled
	if (!enabled)
		return;

	try {
		auto renderer = globals::game::renderer;
		if (!renderer) {
			logger::error("Motion blur error: Renderer is null");
			return;
		}

		// First validate that motion vector and depth resources exist and are valid
		auto& motionVectorTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
		auto& depthData = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];

		// Check that the required resources are valid
		if (!motionVectorTex.texture || !motionVectorTex.SRV) {
			logger::error("Motion blur error: Motion vector texture is invalid");
			return;
		}

		if (!depthData.texture || !depthData.depthSRV) {
			logger::error("Motion blur error: Depth texture is invalid");
			return;
		}

		// Check that the input texture is valid
		if (!inout_tex.tex || !inout_tex.srv) {
			logger::error("Motion blur error: Input texture is invalid");
			return;
		}

		// (54p) The frame's render space, from the one computation the motion-vector debug view uses (MotionVectors::FrameRenderSpace, the
		// upscaler's render size of this frame). With DLSS / FSR below render scale 1 the motion vectors and the pre-upscale depth fill only the
		// top-left render rectangle of output-sized textures; every pass reads them through motionblur_renderspace.hlsli with these constants.
		const auto frameSpace = MotionVectors::FrameRenderSpace();
		if (!frameSpace || !renderSpaceConstantBufferObj) {
			statusText = !frameSpace ? "Not running: no render size yet (the first frame after upscaling sets it)." : "Not running: resources missing (see the log).";
			return;
		}
		const RenderSpace::Space& space = *frameSpace;
		// (54p) The pre-upscale final depth in the motion vectors' space: kMAIN_COPY (the copy Upscaling::UpscaleDepth takes right before it
		// upscales kMAIN in place) when an upscaler ran below render scale 1, kMAIN itself otherwise (not upscaled).
		auto& finalDepth = renderer->GetDepthStencilData().depthStencils[space.Scaled() ? RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN_COPY : RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		{
			// Every render-space texture must have the motion vectors' layout, and the colour the output size: otherwise one set of
			// constants cannot address them all. Refuse (status line + one warning) rather than read the wrong texels.
			const auto sizeOf = [](ID3D11Texture2D* a_texture) {
				D3D11_TEXTURE2D_DESC desc{};
				if (a_texture)
					a_texture->GetDesc(&desc);
				return std::pair{ desc.Width, desc.Height };
			};
			const auto mvSize = sizeOf(motionVectorTex.texture);
			const auto preSize = sizeOf(depthData.texture);
			const auto finalSize = finalDepth.texture ? sizeOf(finalDepth.texture) : mvSize;
			const auto outSize = sizeOf(inout_tex.tex);
			const bool layoutOk = mvSize == std::pair{ space.textureWidth, space.textureHeight } && preSize == mvSize && finalSize == mvSize &&
			                      outSize == std::pair{ space.outputWidth, space.outputHeight };
			if (!layoutOk) {
				statusText = std::format("Not running: texture sizes disagree (motion vectors {}x{}, depth {}x{} / {}x{}, colour {}x{}; expected {}x{} and output {}x{}).",
					mvSize.first, mvSize.second, preSize.first, preSize.second, finalSize.first, finalSize.second, outSize.first, outSize.second, space.textureWidth,
					space.textureHeight, space.outputWidth, space.outputHeight);
				if (!layoutWarned) {
					layoutWarned = true;
					logger::warn("[Motion Blur] {}", statusText);
				}
				return;
			}
		}
		const RenderSpace::ShaderConstants spaceConstants = RenderSpace::MakeShaderConstants(space);
		renderSpaceConstantBufferObj->Update(spaceConstants);
		ID3D11Buffer* spaceCB = renderSpaceConstantBufferObj->CB();
		auto context = globals::d3d::context;
		context->CSSetConstantBuffers(1, 1, &spaceCB);  // b1 of every pass for the whole effect
		struct UnbindSpace
		{
			ID3D11DeviceContext* context;
			~UnbindSpace()
			{
				ID3D11Buffer* none = nullptr;
				context->CSSetConstantBuffers(1, 1, &none);
			}
		} unbindSpace{ context };
		const std::string spaceText = std::format("render {}x{} of output {}x{}", space.renderWidth, space.renderHeight, space.outputWidth, space.outputHeight);

		// (54o) Either rework switch at the new side: the rework path (the original passes may still run, see DrawRework).
		if (settings.CameraRotationOnly || settings.EdgeReconstructionFixed) {
			// (54o rework 2) The rework reads the final scene depth (as Depth of Field does): kPOST_ZPREPASS_COPY is taken before water and the
			// forward passes (Deferred.cpp, end of Main_RenderWorld_BlendedDecals), so their pixels had another surface's depth. (54p) Pre-upscale.
			// (54p) Without a view of the final depth the rework reads kPOST_ZPREPASS_COPY (pre-upscale too, but taken before water and the forward
			// passes): said on the status line and logged once, never silently.
			const bool finalDepthMissing = !finalDepth.depthSRV;
			DrawRework(inout_tex, space, motionVectorTex.SRV, motionVectorTex.texture, finalDepthMissing ? depthData.depthSRV : finalDepth.depthSRV, depthData.depthSRV);
			statusText += " " + spaceText + ".";
			if (finalDepthMissing) {
				const char* depthName = space.Scaled() ? "kMAIN_COPY" : "kMAIN";
				statusText += std::format(" Final depth ({}) has no shader view: using kPOST_ZPREPASS_COPY (water and forward passes not in it).", depthName);
				if (!depthFallbackWarned) {
					depthFallbackWarned = true;
					logger::warn("[Motion Blur] the final depth {} has no shader view; the rework reads kPOST_ZPREPASS_COPY instead (water and forward passes are not in it)", depthName);
				}
			}
			return;
		}

		// Check for resize and update resources if needed
		CheckAndResizeResources(inout_tex);

		// (54o) lastWidth / lastHeight are the output size the textures were built for (the grid and the blur dispatch cover the output).
		// (54p) Where the vectors and the depth are inside their textures is the render space above (b1), not these sizes.

		statusText = "Running: the original effect (Camera Motion: All, Edge Reconstruction: Original), " + spaceText + ".";

		// Update constant buffers
		UpdateConstantBuffers();

		// Execute passes
		ExecuteVerticalPass();
		ExecuteNeighborMaxPass();
		ExecuteBlurPass(inout_tex);
	} catch (const std::exception& e) {
		logger::error("Motion blur error: {}", e.what());
	} catch (...) {
		logger::error("Motion blur error: Unknown exception occurred");
	}
}

bool MotionBlur::CheckAndResizeResources(const TextureInfo& inout_tex)
{
	if (!inout_tex.tex) {
		logger::error("Motion blur error: Input texture is null in CheckAndResizeResources");
		return false;
	}

	try {
		// Get dimensions
		D3D11_TEXTURE2D_DESC texDesc;
		inout_tex.tex->GetDesc(&texDesc);
		uint32_t width = texDesc.Width;
		uint32_t height = texDesc.Height;

		// Check if dimensions changed
		if (width == lastWidth && height == lastHeight && verticalPassTexture) {
			return false;
		}

		// Update tracking
		lastWidth = width;
		lastHeight = height;

		auto device = globals::d3d::device;
		if (!device) {
			logger::error("Motion blur error: D3D device is null in CheckAndResizeResources");
			return false;
		}

		// Fixed grid dimensions
		uint32_t gridWidth = FixedGridSize;
		uint32_t gridHeight = FixedGridSize;
		uint32_t horizontalPassHeight = height;

		// Create texture descriptor
		D3D11_TEXTURE2D_DESC gridDesc = {
			.Width = gridWidth,
			.Height = gridHeight,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};

		// Create horizontal pass texture descriptor
		D3D11_TEXTURE2D_DESC horizontalDesc = gridDesc;
		horizontalDesc.Height = horizontalPassHeight;

		// Release previous resources
		verticalPassTexture = nullptr;
		neighborMaxTexture = nullptr;
		blurOutputTexture = nullptr;
		horizontalPassTexture = nullptr;

		// Create textures with error handling
		try {
			// For grid-based textures (using R16G16B16A16_FLOAT format)
			D3D11_SHADER_RESOURCE_VIEW_DESC gridSrvDesc = {
				.Format = gridDesc.Format,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
			};

			D3D11_UNORDERED_ACCESS_VIEW_DESC gridUavDesc = {
				.Format = gridDesc.Format,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = 0 }
			};

			horizontalPassTexture = eastl::make_unique<Texture2D>(horizontalDesc);
			horizontalPassTexture->CreateSRV(gridSrvDesc);
			horizontalPassTexture->CreateUAV(gridUavDesc);

			verticalPassTexture = eastl::make_unique<Texture2D>(gridDesc);
			verticalPassTexture->CreateSRV(gridSrvDesc);
			verticalPassTexture->CreateUAV(gridUavDesc);

			neighborMaxTexture = eastl::make_unique<Texture2D>(gridDesc);
			neighborMaxTexture->CreateSRV(gridSrvDesc);
			neighborMaxTexture->CreateUAV(gridUavDesc);

			// Create full-resolution output texture with format matching the input texture
			D3D11_TEXTURE2D_DESC blurDesc = texDesc;
			blurDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

			// Output texture views need to match its format
			D3D11_SHADER_RESOURCE_VIEW_DESC blurSrvDesc = {
				.Format = blurDesc.Format,
				.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 }
			};

			D3D11_UNORDERED_ACCESS_VIEW_DESC blurUavDesc = {
				.Format = blurDesc.Format,
				.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
				.Texture2D = { .MipSlice = 0 }
			};

			blurOutputTexture = eastl::make_unique<Texture2D>(blurDesc);
			blurOutputTexture->CreateSRV(blurSrvDesc);
			blurOutputTexture->CreateUAV(blurUavDesc);
		} catch (const std::exception& e) {
			logger::error("Motion blur error creating textures: {}", e.what());
			return false;
		}

		// Validate that all textures were created successfully
		if (!horizontalPassTexture || !verticalPassTexture || !neighborMaxTexture || !blurOutputTexture) {
			logger::error("Motion blur error: Failed to create one or more required textures");
			return false;
		}

		return true;
	} catch (const std::exception& e) {
		logger::error("Motion blur resource resize error: {}", e.what());
		return false;
	} catch (...) {
		logger::error("Motion blur resource resize error: Unknown exception occurred");
		return false;
	}
}

bool MotionBlur::UpdateConstantBuffers()
{
	auto context = globals::d3d::context;
	if (!context) {
		logger::error("Motion blur error: D3D context is null in UpdateConstantBuffers");
		return false;
	}

	if (!blurConstantBufferObj || !reductionPassConstantBufferObj) {
		logger::error("Motion blur error: Constant buffers are invalid");
		return false;
	}

	bool updated = false;

	// The original passes' own length (V2: no preset maps onto it any more)
	float velocityScale = settings.VelocityScale;

	// Set current values
	motionBlurCB = {
		.VelocityScale = velocityScale,
		.SampleCount = (settings.SampleCount * 2) & ~1  // Double and ensure it's always even
	};

	reductionPassCB = {
		.VelocityScale = velocityScale
	};

	// Update blur constant buffer if needed
	if (memcmp(&motionBlurCB, &lastMotionBlurCB, sizeof(MotionBlurConstantBuffer)) != 0) {
		try {
			blurConstantBufferObj->Update(motionBlurCB);
			lastMotionBlurCB = motionBlurCB;
			updated = true;
		} catch (const std::exception& e) {
			logger::error("Motion blur error updating blur constant buffer: {}", e.what());
			return false;
		}
	}

	// Update reduction pass constant buffer if needed
	if (memcmp(&reductionPassCB, &lastReductionPassCB, sizeof(ReductionPassConstantBuffer)) != 0) {
		try {
			reductionPassConstantBufferObj->Update(reductionPassCB);
			lastReductionPassCB = reductionPassCB;
			updated = true;
		} catch (const std::exception& e) {
			logger::error("Motion blur error updating reduction constant buffer: {}", e.what());
			return false;
		}
	}

	return updated;
}

void MotionBlur::SetupComputePass(
	ID3D11ComputeShader* shader,
	ID3D11ShaderResourceView** srvs,
	uint32_t srvCount,
	ID3D11UnorderedAccessView* uav,
	ID3D11Buffer* constantBuffer)
{
	auto context = globals::d3d::context;
	context->CSSetShader(shader, nullptr, 0);
	context->CSSetShaderResources(0, srvCount, srvs);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetConstantBuffers(0, 1, &constantBuffer);
}

void MotionBlur::ClearComputeResources(uint32_t srvCount)
{
	auto context = globals::d3d::context;

	ID3D11ShaderResourceView* nullSRVs[8] = { nullptr };
	ID3D11UnorderedAccessView* nullUAV[1] = { nullptr };
	ID3D11Buffer* nullCB[1] = { nullptr };

	context->CSSetShaderResources(0, srvCount, nullSRVs);
	context->CSSetUnorderedAccessViews(0, 1, nullUAV, nullptr);
	context->CSSetConstantBuffers(0, 1, nullCB);
}

void MotionBlur::ExecuteVerticalPass()
{
	auto context = globals::d3d::context;
	if (!context) {
		logger::error("Motion blur error: D3D context is null in vertical pass");
		return;
	}

	// First do horizontal reduction
	ExecuteHorizontalPass();

	// Validate resources before vertical pass
	if (!verticalPassTexture || !verticalPassTexture->uav) {
		logger::error("Motion blur error: Vertical pass texture is invalid");
		return;
	}

	if (!horizontalPassTexture || !horizontalPassTexture->srv) {
		logger::error("Motion blur error: Horizontal pass texture is invalid in vertical pass");
		return;
	}

	if (!verticalPassShader) {
		logger::error("Motion blur error: Vertical pass shader is invalid");
		return;
	}

	// Check if constant buffer is valid
	if (!reductionPassConstantBufferObj) {
		logger::error("Motion blur error: Reduction pass constant buffer is null in vertical pass");
		return;
	}

	// Setup vertical pass with horizontal pass texture as input
	ID3D11ShaderResourceView* horizontalSRV = horizontalPassTexture->srv.get();
	ID3D11Buffer* reductionCB = reductionPassConstantBufferObj->CB();
	SetupComputePass(verticalPassShader.get(), &horizontalSRV, 1, verticalPassTexture->uav.get(), reductionCB);

	// Dispatch vertical pass. verticalPassTexture is FixedGridSize x FixedGridSize and the
	// shader early-outs above GRID_SIZE in both axes, so the dispatch domain is the grid, not
	// the screen. Sizing it off lastWidth/lastHeight launched a full-screen grid of groups
	// (~131k at 4K) of which only these few did any work.
	uint32_t dispatchX = (FixedGridSize + 7) / 8;
	uint32_t dispatchY = (FixedGridSize + 7) / 8;
	context->Dispatch(dispatchX, dispatchY, 1);

	ClearComputeResources(1);
}

void MotionBlur::ExecuteHorizontalPass()
{
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	if (!context || !renderer) {
		logger::error("Motion blur error: D3D context or renderer is null");
		return;
	}

	// Get motion vectors from engine
	auto& motionVectorTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];

	// Safety check for valid texture and SRV
	if (!motionVectorTex.texture || !motionVectorTex.SRV) {
		logger::error("Motion blur error: Motion vector texture is invalid in horizontal pass");
		return;
	}

	ID3D11ShaderResourceView* velocitySRV = velocityOverride ? velocityOverride : motionVectorTex.SRV;  // (54o) the camera split's output

	// Validate before use
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
	velocitySRV->GetDesc(&srvDesc);
	if (srvDesc.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2D) {
		logger::error("Motion blur error: Motion vector SRV has invalid dimension");
		return;
	}

	// Validate horizontal pass texture
	if (!horizontalPassTexture || !horizontalPassTexture->uav) {
		logger::error("Motion blur error: Horizontal pass texture is invalid");
		return;
	}

	// Check if constant buffer is valid
	if (!reductionPassConstantBufferObj) {
		logger::error("Motion blur error: Reduction pass constant buffer is null");
		return;
	}

	if (!horizontalPassShader) {
		logger::error("Motion blur error: Horizontal pass shader is null");
		return;
	}

	// Setup horizontal pass
	ID3D11Buffer* reductionCB = reductionPassConstantBufferObj->CB();
	SetupComputePass(horizontalPassShader.get(), &velocitySRV, 1, horizontalPassTexture->uav.get(), reductionCB);

	// Dispatch horizontal pass. It reduces [width x height] down to
	// [FixedGridSize x height], so only the height axis spans the screen -- the shader
	// early-outs above the output width. X was previously sized off the screen width.
	uint32_t dispatchX = (FixedGridSize + 7) / 8;
	uint32_t dispatchY = (lastHeight + 7) / 8;
	context->Dispatch(dispatchX, dispatchY, 1);

	ClearComputeResources(1);
}

void MotionBlur::ExecuteNeighborMaxPass()
{
	auto context = globals::d3d::context;
	if (!context) {
		logger::error("Motion blur error: D3D context is null in neighbor max pass");
		return;
	}

	// Validate resources before neighbor pass
	if (!verticalPassTexture || !verticalPassTexture->srv) {
		logger::error("Motion blur error: Vertical pass texture is invalid in neighbor pass");
		return;
	}

	if (!neighborMaxTexture || !neighborMaxTexture->uav) {
		logger::error("Motion blur error: Neighbor max texture is invalid");
		return;
	}

	if (!neighborMaxPassShader) {
		logger::error("Motion blur error: Neighbor max pass shader is invalid");
		return;
	}

	if (!reductionPassConstantBufferObj) {
		logger::error("Motion blur error: Reduction pass constant buffer is invalid in neighbor pass");
		return;
	}

	// Setup neighbor pass
	ID3D11ShaderResourceView* verticalPassSRV = verticalPassTexture->srv.get();
	ID3D11Buffer* reductionCB = reductionPassConstantBufferObj->CB();
	SetupComputePass(neighborMaxPassShader.get(), &verticalPassSRV, 1, neighborMaxTexture->uav.get(), reductionCB);

	// Dispatch neighbor pass. Reads and writes FixedGridSize x FixedGridSize textures and the
	// shader early-outs above GRID_SIZE, so the dispatch domain is the grid, not the screen.
	uint32_t dispatchX = (FixedGridSize + 7) / 8;
	uint32_t dispatchY = (FixedGridSize + 7) / 8;
	context->Dispatch(dispatchX, dispatchY, 1);

	ClearComputeResources(1);
}

void MotionBlur::ExecuteBlurPass(TextureInfo& inout_tex)
{
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	if (!context || !renderer) {
		logger::error("Motion blur error: D3D context or renderer is null in blur pass");
		return;
	}

	// Get engine resources
	auto& motionVectorTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
	auto& depthData = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];

	// Validate resources
	if (!motionVectorTex.texture || !motionVectorTex.SRV) {
		logger::error("Motion blur error: Motion vector texture is invalid in blur pass");
		return;
	}

	if (!depthData.texture || !depthData.depthSRV) {
		logger::error("Motion blur error: Depth texture is invalid in blur pass");
		return;
	}

	if (!inout_tex.tex || !inout_tex.srv) {
		logger::error("Motion blur error: Input texture is invalid in blur pass");
		return;
	}

	if (!neighborMaxTexture || !neighborMaxTexture->srv) {
		logger::error("Motion blur error: Neighborhood max texture is invalid");
		return;
	}

	if (!blurOutputTexture || !blurOutputTexture->uav) {
		logger::error("Motion blur error: Blur output texture is invalid");
		return;
	}

	ID3D11ShaderResourceView* velocitySRV = velocityOverride ? velocityOverride : motionVectorTex.SRV;  // (54o) the camera split's output
	ID3D11ShaderResourceView* depthSRV = depthData.depthSRV;

	// Set samplers
	if (!linearSampler || !pointSampler) {
		logger::error("Motion blur error: Samplers are invalid");
		return;
	}

	ID3D11SamplerState* samplers[] = { linearSampler.get(), pointSampler.get() };
	context->CSSetSamplers(0, 2, samplers);

	// Make sure constant buffer is valid
	if (!blurConstantBufferObj) {
		logger::error("Motion blur error: Blur constant buffer is null");
		return;
	}

	// Setup blur pass
	ID3D11ShaderResourceView* srvs[] = { inout_tex.srv, velocitySRV, neighborMaxTexture->srv.get(), depthSRV };
	ID3D11Buffer* blurCB = blurConstantBufferObj->CB();

	if (!blurPassShader) {
		logger::error("Motion blur error: Blur pass shader is invalid");
		return;
	}

	SetupComputePass(blurPassShader.get(), srvs, 4, blurOutputTexture->uav.get(), blurCB);

	// Dispatch blur pass
	uint32_t width = lastWidth;
	uint32_t height = lastHeight;
	uint32_t dispatchX = (width + 7) / 8;
	uint32_t dispatchY = (height + 7) / 8;
	context->Dispatch(dispatchX, dispatchY, 1);

	// Cleanup
	ClearComputeResources(4);
	ID3D11SamplerState* nullSamplers[2] = { nullptr, nullptr };
	context->CSSetSamplers(0, 2, nullSamplers);
	context->CSSetShader(nullptr, nullptr, 0);

	// Set output only if we have valid resources
	if (blurOutputTexture && blurOutputTexture->resource && blurOutputTexture->srv) {
		inout_tex = { blurOutputTexture->resource.get(), blurOutputTexture->srv.get() };
	}
}
// ---------------------------------------------------------------------------------------------
// (54o) Motion blur rework: camera / object split (motionblur_prep) and the fixed reconstruction (tile max = blur radius,
// neighbour max, McGuire 2012 / Jimenez 2014 gather). See the shader headers for the precedents.
// ---------------------------------------------------------------------------------------------

bool MotionBlur::EnsureReworkResources(uint32_t a_velocityWidth, uint32_t a_velocityHeight, uint32_t a_outputWidth, uint32_t a_outputHeight, bool a_split, bool a_fixed)
{
	const auto makeRG16 = [](uint32_t a_width, uint32_t a_height) {
		D3D11_TEXTURE2D_DESC desc = {
			.Width = a_width,
			.Height = a_height,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		auto texture = eastl::make_unique<Texture2D>(desc);
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = { .Format = desc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } };
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = { .Format = desc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } };
		texture->CreateSRV(srvDesc);
		texture->CreateUAV(uavDesc);
		return texture;
	};

	try {
		if (a_split) {
			if (!prepVelocityTexture || prepWidth != a_velocityWidth || prepHeight != a_velocityHeight) {
				prepVelocityTexture = makeRG16(a_velocityWidth, a_velocityHeight);
				prepWidth = a_velocityWidth;
				prepHeight = a_velocityHeight;
			}
		} else if (prepVelocityTexture) {
			prepVelocityTexture = nullptr;  // hand the memory back while the switch is at the old side
			prepWidth = prepHeight = 0;
		}
		if (a_fixed) {
			const uint32_t tile = MotionBlurParams::TileSize(a_outputWidth);  // (54p) the largest reach, a share of the output width
			const uint32_t countX = (a_outputWidth + tile - 1) / tile;
			const uint32_t countY = (a_outputHeight + tile - 1) / tile;
			if (!tileMaxTexture || !tileNeighborTexture || countX != tileCountX || countY != tileCountY) {
				tileMaxTexture = makeRG16(countX, countY);
				tileNeighborTexture = makeRG16(countX, countY);
				tileCountX = countX;
				tileCountY = countY;
			}
		} else if (tileMaxTexture || tileNeighborTexture) {
			tileMaxTexture = nullptr;
			tileNeighborTexture = nullptr;
			tileCountX = tileCountY = 0;
		}
	} catch (const std::exception& e) {
		logger::error("Motion blur error creating rework textures: {}", e.what());
		return false;
	}
	return (!a_split || (prepVelocityTexture && prepVelocityTexture->srv && prepVelocityTexture->uav)) &&
	       (!a_fixed || (tileMaxTexture && tileMaxTexture->uav && tileNeighborTexture && tileNeighborTexture->uav));
}

void MotionBlur::DrawRework(TextureInfo& inout_tex, const RenderSpace::Space& a_space, ID3D11ShaderResourceView* motionVectorSRV, ID3D11Texture2D* motionVectorTexture,
	ID3D11ShaderResourceView* depthSRV, ID3D11ShaderResourceView* depthPreSRV)
{
	auto context = globals::d3d::context;

	// The shaders are compiled at startup with the originals; if one failed, the switches that need it fall back to the original passes.
	const bool split = settings.CameraRotationOnly && prepShader;
	const bool fixed = settings.EdgeReconstructionFixed && tileMaxShader && neighborMaxShader && reconstructShader;

	// The world camera these motion vectors were written with: PerFrame right after the world batches drew (Deferred.cpp snapshot).
	// (contract "世界相机单一来源") The world camera's PerFrame copy from the one entry: the matrices the G-buffer vectors were drawn with.
	// (V2 M2/M3) The player's positions and the real frame time come with it (WorldCamera's frame record, the same frames).
	const auto worldCamera = UpscalingCamera::GetWorldCamera();

	// (V2 M4) Frames whose previous frame is not this view (ViewHistory: cut, teleport, load, POV switch, map, render-size change, end of a
	// pausing menu) are not blurred: their per-frame motion spans the cut. Also frames without what the split / the exposure needs. The
	// colour passes through untouched (inout_tex unchanged).
	std::string skip;
	if (Util::ViewHistory::Enabled()) {
		if (const std::uint32_t bits = Util::ViewHistory::ResetBits(Util::ViewHistory::Consumer::kMotionBlur))
			skip = "view reset (" + Util::ViewHistory::BitNames(bits) + ")";
	}
	if (skip.empty() && split && !worldCamera.playerValid)
		skip = "player position of the last frame unknown";
	if (skip.empty() && fixed && !MotionBlurParams::FrameTimeKnown(worldCamera.realFrameSeconds))
		skip = "frame time unknown";
	if (!skip.empty()) {
		++skippedFrames;
		lastSkipReason = skip;
		statusText = std::format("Skipped this frame: {} (frames skipped so far: {}).", skip, skippedFrames);
		return;
	}

	// The output texture (and the original passes' grids, small) as before.
	CheckAndResizeResources(inout_tex);
	if (!blurOutputTexture || !blurOutputTexture->uav || !v2ConstantBufferObj) {
		statusText = "Not running: resources missing (see the log).";
		return;
	}

	D3D11_TEXTURE2D_DESC velocityDesc{};
	motionVectorTexture->GetDesc(&velocityDesc);
	D3D11_TEXTURE2D_DESC outputDesc{};
	inout_tex.tex->GetDesc(&outputDesc);
	if (!EnsureReworkResources(velocityDesc.Width, velocityDesc.Height, outputDesc.Width, outputDesc.Height, split, fixed)) {
		statusText = "Not running: rework textures could not be created (see the log).";
		return;
	}
	// (54o rework 3) The pre-forward motion-vector copy (NotePreForward fills it after the depth copy): same texture description as the
	// motion vectors (CopyResource), shader-resource only. Made here with the other rework textures; gone while the camera split is off.
	if (split) {
		D3D11_TEXTURE2D_DESC preDesc = velocityDesc;
		preDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		preDesc.MiscFlags = 0;
		preDesc.CPUAccessFlags = 0;
		preDesc.Usage = D3D11_USAGE_DEFAULT;
		D3D11_TEXTURE2D_DESC have{};
		if (mvPreForwardTexture && mvPreForwardTexture->resource)
			mvPreForwardTexture->resource->GetDesc(&have);
		if (!mvPreForwardTexture || have.Width != preDesc.Width || have.Height != preDesc.Height || have.Format != preDesc.Format) {
			try {
				D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
				motionVectorSRV->GetDesc(&srvDesc);
				mvPreForwardTexture = eastl::make_unique<Texture2D>(preDesc);
				mvPreForwardTexture->CreateSRV(srvDesc);
				mvPreForwardFrame = UINT32_MAX;
			} catch (const std::exception& e) {
				logger::error("Motion blur error creating the pre-forward motion vector copy: {}", e.what());
				mvPreForwardTexture = nullptr;
			}
		}
	} else if (mvPreForwardTexture) {
		mvPreForwardTexture = nullptr;
		mvPreForwardFrame = UINT32_MAX;
	}

	const auto& fb = *worldCamera.frameBuffer;
	MotionBlurV2ConstantBuffer cb{};
	std::memcpy(cb.InvViewProj, &fb.GetCameraViewProjInverse(0), sizeof(cb.InvViewProj));
	std::memcpy(cb.ViewProjUnjittered, &fb.GetCameraViewProjUnjittered(0), sizeof(cb.ViewProjUnjittered));
	std::memcpy(cb.PrevViewProjUnjittered, &fb.GetCameraPreviousViewProjUnjittered(0), sizeof(cb.PrevViewProjUnjittered));
	const float4 posNow = fb.GetCameraPosAdjust(0), posPrev = fb.GetCameraPreviousPosAdjust(0);
	// The world origin moves with the player in large absolute coordinates: subtract in double, hand over the small difference.
	cb.CameraDelta[0] = static_cast<float>(static_cast<double>(posNow.x) - posPrev.x);
	cb.CameraDelta[1] = static_cast<float>(static_cast<double>(posNow.y) - posPrev.y);
	cb.CameraDelta[2] = static_cast<float>(static_cast<double>(posNow.z) - posPrev.z);
	// (V2 M2) The player's move between the same two frames (WorldCamera's frame record): the prep reprojects with CameraDelta - PlayerDelta
	// for the camera's motion relative to the player. Without a known last position the split does not run (skipped above).
	if (worldCamera.playerValid) {
		const auto& p = worldCamera.playerPosition;
		const auto& q = worldCamera.previousPlayerPosition;
		cb.PlayerDelta[0] = static_cast<float>(static_cast<double>(p.x) - q.x);
		cb.PlayerDelta[1] = static_cast<float>(static_cast<double>(p.y) - q.y);
		cb.PlayerDelta[2] = static_cast<float>(static_cast<double>(p.z) - q.z);
	}
	cb.Strengths[0] = settings.RotationStrength;
	cb.Strengths[1] = settings.TranslationStrength;
	cb.Strengths[2] = settings.ObjectStrength;
	const float4 cameraData = Util::GetCameraData();
	std::memcpy(cb.DepthParams, &cameraData, sizeof(cb.DepthParams));
	// (54p) Sizes and addresses come from the render-space constants (b1). (V2 M1/M3) Strength in exposure terms: the user's exposure time over
	// this rendered frame's real time, at most 1 (MotionBlurParams).
	const float exposureFraction = MotionBlurParams::ExposureFraction(settings.ExposureTimeMs, worldCamera.realFrameSeconds);
	cb.ReachPerFrameMotion = MotionBlurParams::ReachPerFrameMotion(settings.ExposureTimeMs, worldCamera.realFrameSeconds);
	const uint32_t tile = MotionBlurParams::TileSize(outputDesc.Width);
	cb.MaxRadiusPx = MotionBlurParams::MaxRadiusPx(outputDesc.Width);
	cb.SampleCount = static_cast<uint32_t>((settings.SampleCount * 2) & ~1);
	cb.TileSize = tile;
	cb.TileCount[0] = tileCountX;
	cb.TileCount[1] = tileCountY;
	cb.SoftZ = 1.0f / 0.5625f;  // Jimenez 2014's one inch; a Skyrim unit is 0.5625 inch
	// (54o rework 3) The pre-forward motion-vector copy is this frame's (NotePreForward ran after the depth copy), and whether the player is in first person.
	const bool preForward = split && mvPreForwardTexture && mvPreForwardTexture->srv && depthPreSRV && mvPreForwardFrame == globals::state->frameCount;
	const auto* playerCamera = RE::PlayerCamera::GetSingleton();
	cb.Flags = (preForward ? kFlagPreForward : 0u) | (playerCamera && playerCamera->IsInFirstPerson() ? kFlagFirstPerson : 0u);
	v2ConstantBufferObj->Update(cb);
	ID3D11Buffer* v2CB = v2ConstantBufferObj->CB();

	ID3D11ShaderResourceView* velocitySRV = motionVectorSRV;
	if (split) {
		// (54o rework 3) t2 / t3: the motion vectors and depth from before water and the forward passes (null without this frame's copy: Flags says so).
		ID3D11ShaderResourceView* srvs[] = { motionVectorSRV, depthSRV, preForward ? mvPreForwardTexture->srv.get() : nullptr, preForward ? depthPreSRV : nullptr };
		SetupComputePass(prepShader.get(), srvs, 4, prepVelocityTexture->uav.get(), v2CB);
		context->Dispatch((a_space.renderWidth + 7) / 8, (a_space.renderHeight + 7) / 8, 1);  // (54p) one thread per valid render texel
		ClearComputeResources(4);
		velocitySRV = prepVelocityTexture->srv.get();
	}

	if (fixed) {
		SetupComputePass(tileMaxShader.get(), &velocitySRV, 1, tileMaxTexture->uav.get(), v2CB);
		context->Dispatch(tileCountX, tileCountY, 1);
		ClearComputeResources(1);

		ID3D11ShaderResourceView* tileSRV = tileMaxTexture->srv.get();
		SetupComputePass(neighborMaxShader.get(), &tileSRV, 1, tileNeighborTexture->uav.get(), v2CB);
		context->Dispatch((tileCountX + 7) / 8, (tileCountY + 7) / 8, 1);
		ClearComputeResources(1);

		ID3D11SamplerState* samplers[] = { linearSampler.get(), pointSampler.get() };
		context->CSSetSamplers(0, 2, samplers);
		ID3D11ShaderResourceView* srvs[] = { inout_tex.srv, velocitySRV, tileNeighborTexture->srv.get(), depthSRV };
		SetupComputePass(reconstructShader.get(), srvs, 4, blurOutputTexture->uav.get(), v2CB);
		context->Dispatch((outputDesc.Width + 7) / 8, (outputDesc.Height + 7) / 8, 1);
		ClearComputeResources(4);
		ID3D11SamplerState* nullSamplers[2] = { nullptr, nullptr };
		context->CSSetSamplers(0, 2, nullSamplers);
		context->CSSetShader(nullptr, nullptr, 0);
		inout_tex = { blurOutputTexture->resource.get(), blurOutputTexture->srv.get() };
	} else {
		// Camera split into the original reconstruction: the original passes read the split's velocity instead of the G-buffer's.
		UpdateConstantBuffers();
		velocityOverride = velocitySRV;
		ExecuteVerticalPass();
		ExecuteNeighborMaxPass();
		ExecuteBlurPass(inout_tex);
		velocityOverride = nullptr;
	}

	statusText = std::format("Running: camera motion {}{}, edge reconstruction {}{}; camera from {};",
		split ? "Rotation Only" : "All", (settings.CameraRotationOnly && !split) ? " (prep shader failed to compile: All)" : "",
		fixed ? "Fixed" : ((settings.EdgeReconstructionFixed && !fixed) ? "Original (rework shaders failed to compile)" : "Original"),
		fixed ? std::format(" (exposure {:.1f} ms over a {:.2f} ms frame: streak {:.3g} of the frame's motion, at most {:.0f}% of the width; tile {} px, {} x {} tiles)",
					settings.ExposureTimeMs, worldCamera.realFrameSeconds * 1000.0f, exposureFraction, MotionBlurParams::kMaxStreakWidthFraction * 100.0f, tile,
					tileCountX, tileCountY) :
				std::string(" (original lengths)"),
		!worldCamera.singleSource ? "PerFrame as it is (World Camera off)" : (worldCamera.frameBufferVerified ? "the world camera's PerFrame (World Camera)" : "PerFrame as it is (World Camera: none identified yet)"));
	if (skippedFrames)
		statusText += std::format(" frames skipped so far: {} (last: {});", skippedFrames, lastSkipReason);
}

// (54o rework 3) Deferred.cpp, right after kPOST_ZPREPASS_COPY is taken (end of Main_RenderWorld_BlendedDecals): the motion vectors as they
// are at the same moment. Only while the camera split runs and its copy texture exists (DrawRework makes it).
void MotionBlur::NotePreForward()
{
	if (instance)
		instance->CopyPreForward();
}

void MotionBlur::CopyPreForward()
{
	if (!enabled || !settings.CameraRotationOnly || !prepShader || !mvPreForwardTexture || !mvPreForwardTexture->resource || !globals::state)
		return;
	auto* renderer = globals::game::renderer;
	if (!renderer)
		return;
	auto& motionVectorTex = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
	if (!motionVectorTex.texture)
		return;
	D3D11_TEXTURE2D_DESC src{}, dst{};
	motionVectorTex.texture->GetDesc(&src);
	mvPreForwardTexture->resource->GetDesc(&dst);
	if (src.Width != dst.Width || src.Height != dst.Height || src.Format != dst.Format)
		return;
	globals::d3d::context->CopyResource(mvPreForwardTexture->resource.get(), motionVectorTex.texture);
	mvPreForwardFrame = globals::state->frameCount;
}
