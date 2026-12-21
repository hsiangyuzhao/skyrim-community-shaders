#include "MotionBlur.h"
#include "Features/Upscaling/MotionVectors.h"  // (54p) the frame's render space
#include "Features/Upscaling/WorldCamera.h"    // (54o) the one world-camera read
#include "ShaderCache.h"
#include "State.h"              // (54o rework 3) frameCount
#include "Utils/ViewHistory.h"  // (V2 M4) view resets

#pragma warning(disable: 4324)

// Define serialization for settings. (V2 M5) Only these keys are read: the removed settings' keys in an old file are ignored, no error.
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	MotionBlur::Settings,
	SampleCount,
	ExposureTimeMs,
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

	try {
		v2ConstantBufferObj = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<MotionBlurV2ConstantBuffer>());             // (54o)
		renderSpaceConstantBufferObj = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<RenderSpace::ShaderConstants>());  // (54p)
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

// (batch 16, item P14) Mirror of SetupResources plus EnsureResources (the textures are made lazily on the first draw). Zeroing the sizes
// makes EnsureResources rebuild them from scratch on the next draw.
void MotionBlur::ReleaseResources()
{
	blurOutputTexture = nullptr;
	v2ConstantBufferObj = nullptr;           // (54o)
	renderSpaceConstantBufferObj = nullptr;  // (54p)
	prepVelocityTexture = nullptr;
	tileMaxTexture = nullptr;
	mvPreForwardTexture = nullptr;  // (54o rework 3)
	tileNeighborTexture = nullptr;
	prepWidth = prepHeight = tileCountX = tileCountY = outputWidth = outputHeight = 0;
}

void MotionBlur::CompileComputeShaders()
{
	prepShader = nullptr;
	tileMaxShader = nullptr;
	neighborMaxShader = nullptr;
	reconstructShader = nullptr;

	struct ShaderInfo
	{
		winrt::com_ptr<ID3D11ComputeShader>* shader;
		const char* filename;
	};

	// Compiled at startup (SetupShaders), never on a visible frame; a missing one makes every frame pass through (DrawPasses).
	ShaderInfo shaders[] = {
		{ &prepShader, "motionblur_prep.cs.hlsl" },
		{ &tileMaxShader, "motionblur_tilemax.cs.hlsl" },
		{ &neighborMaxShader, "motionblur_neighbormax.cs.hlsl" },
		{ &reconstructShader, "motionblur_reconstruct.cs.hlsl" }
	};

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

	if (!prepShader || !tileMaxShader || !neighborMaxShader || !reconstructShader)
		logger::error("One or more motion blur shaders failed to compile: frames pass through unblurred");
}

void MotionBlur::ClearShaderCache()
{
	prepShader = nullptr;
	tileMaxShader = nullptr;
	neighborMaxShader = nullptr;
	reconstructShader = nullptr;
	ReleaseResources();
}

void MotionBlur::RestoreDefaultSettings()
{
	settings = Settings{};  // 8 base samples = 16 actual samples
}

void MotionBlur::LoadSettings(json& j)
{
	try {
		settings = j;

		// Enforce valid ranges
		settings.SampleCount = std::clamp(settings.SampleCount, 8, 16);
		settings.RotationStrength = std::clamp(settings.RotationStrength, 0.0f, 1.0f);  // (54o)
		settings.TranslationStrength = std::clamp(settings.TranslationStrength, 0.0f, 1.0f);
		settings.ObjectStrength = std::clamp(settings.ObjectStrength, 0.0f, 1.0f);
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

	// (V2 M1) Exposure time in milliseconds: the streak is the on-screen speed x this time
	// (MotionBlurParams::ExposureFraction: per-frame motion x exposure / the frame's real time, at most one frame).
	ImGui::SliderFloat("Exposure Time (ms)", &settings.ExposureTimeMs, MotionBlurParams::kMinExposureMs, MotionBlurParams::kMaxExposureMs, "%.1f",
		ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("How long the virtual camera shutter stays open. Longer = longer motion blur streaks; 0 = no blur.");
		ImGui::TextUnformatted("A streak is how far a point moves on screen during this time, so the same camera turn gives the same blur");
		ImGui::TextUnformatted("at any frame rate (40, 60 or 120 fps). At most one frame's worth: above the frame time, the streak is one frame's movement.");
		ImGui::Text("No streak is longer than %.0f%% of the screen width, at any resolution or upscaler setting.", MotionBlurParams::kMaxStreakWidthFraction * 100.0f);
		ImGui::Text("Default %.1f ms (about 1/8 of a frame at 60 fps).", MotionBlurParams::kDefaultExposureMs);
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

	// (54o) Which movement gets blurred (motionblur_prep's split). (V2 M5) Always on: the A/B switches are gone.
	ImGui::SeparatorText("Blur Strength");
	ImGui::SliderFloat("Turning Blur Strength", &settings.RotationStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted("Blur from turning the camera, i.e. the camera's movement relative to your character (first person: turning; third person: also orbiting). 1 = full.");
	ImGui::SliderFloat("Walking Blur Strength", &settings.TranslationStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted("Blur from your character moving through the world, which carries the camera along (walking, running, riding). 0 = none (default), 1 = full.");
	ImGui::SliderFloat("Moving Object Blur Strength", &settings.ObjectStrength, 0.0f, 1.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted("Blur of things that move by themselves (people, animals, objects). 1 = full.");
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

		// (54o rework 2) The passes read the final scene depth (as Depth of Field does): kPOST_ZPREPASS_COPY is taken before water and the
		// forward passes (Deferred.cpp, end of Main_RenderWorld_BlendedDecals), so their pixels had another surface's depth. (54p) Pre-upscale.
		// (54p) Without a view of the final depth they read kPOST_ZPREPASS_COPY (pre-upscale too, but taken before water and the forward
		// passes): said on the status line and logged once, never silently.
		const bool finalDepthMissing = !finalDepth.depthSRV;
		DrawPasses(inout_tex, space, motionVectorTex.SRV, motionVectorTex.texture, finalDepthMissing ? depthData.depthSRV : finalDepth.depthSRV, depthData.depthSRV);
		statusText += " " + spaceText + ".";
		if (finalDepthMissing) {
			const char* depthName = space.Scaled() ? "kMAIN_COPY" : "kMAIN";
			statusText += std::format(" Final depth ({}) has no shader view: using kPOST_ZPREPASS_COPY (water and forward passes not in it).", depthName);
			if (!depthFallbackWarned) {
				depthFallbackWarned = true;
				logger::warn("[Motion Blur] the final depth {} has no shader view; motion blur reads kPOST_ZPREPASS_COPY instead (water and forward passes are not in it)", depthName);
			}
		}
	} catch (const std::exception& e) {
		logger::error("Motion blur error: {}", e.what());
	} catch (...) {
		logger::error("Motion blur error: Unknown exception occurred");
	}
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

// ---------------------------------------------------------------------------------------------
// (54o) camera / object split (motionblur_prep) and the reconstruction (tile max = blur radius, neighbour max, McGuire 2012 / Jimenez 2014
// gather). See the shader headers for the precedents. (V2 M5) The only path.
// ---------------------------------------------------------------------------------------------

bool MotionBlur::EnsureResources(const D3D11_TEXTURE2D_DESC& a_colorDesc, uint32_t a_velocityWidth, uint32_t a_velocityHeight)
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
		// The output: the colour's size and format, shader resource + unordered access.
		D3D11_TEXTURE2D_DESC have{};
		if (blurOutputTexture && blurOutputTexture->resource)
			blurOutputTexture->resource->GetDesc(&have);
		if (!blurOutputTexture || outputWidth != a_colorDesc.Width || outputHeight != a_colorDesc.Height || have.Format != a_colorDesc.Format) {
			blurOutputTexture = nullptr;
			D3D11_TEXTURE2D_DESC blurDesc = a_colorDesc;
			blurDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			D3D11_SHADER_RESOURCE_VIEW_DESC blurSrvDesc = { .Format = blurDesc.Format, .ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D, .Texture2D = { .MostDetailedMip = 0, .MipLevels = 1 } };
			D3D11_UNORDERED_ACCESS_VIEW_DESC blurUavDesc = { .Format = blurDesc.Format, .ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D, .Texture2D = { .MipSlice = 0 } };
			blurOutputTexture = eastl::make_unique<Texture2D>(blurDesc);
			blurOutputTexture->CreateSRV(blurSrvDesc);
			blurOutputTexture->CreateUAV(blurUavDesc);
			outputWidth = a_colorDesc.Width;
			outputHeight = a_colorDesc.Height;
		}
		if (!prepVelocityTexture || prepWidth != a_velocityWidth || prepHeight != a_velocityHeight) {
			prepVelocityTexture = makeRG16(a_velocityWidth, a_velocityHeight);
			prepWidth = a_velocityWidth;
			prepHeight = a_velocityHeight;
		}
		const uint32_t tile = MotionBlurParams::TileSize(a_colorDesc.Width);  // (54p) the largest reach, a share of the output width
		const uint32_t countX = (a_colorDesc.Width + tile - 1) / tile;
		const uint32_t countY = (a_colorDesc.Height + tile - 1) / tile;
		if (!tileMaxTexture || !tileNeighborTexture || countX != tileCountX || countY != tileCountY) {
			tileMaxTexture = makeRG16(countX, countY);
			tileNeighborTexture = makeRG16(countX, countY);
			tileCountX = countX;
			tileCountY = countY;
		}
	} catch (const std::exception& e) {
		logger::error("Motion blur error creating textures: {}", e.what());
		blurOutputTexture = nullptr;
		outputWidth = outputHeight = 0;
		return false;
	}
	return blurOutputTexture && blurOutputTexture->srv && blurOutputTexture->uav && prepVelocityTexture && prepVelocityTexture->srv && prepVelocityTexture->uav &&
	       tileMaxTexture && tileMaxTexture->uav && tileNeighborTexture && tileNeighborTexture->uav;
}

void MotionBlur::DrawPasses(TextureInfo& inout_tex, const RenderSpace::Space& a_space, ID3D11ShaderResourceView* motionVectorSRV, ID3D11Texture2D* motionVectorTexture,
	ID3D11ShaderResourceView* depthSRV, ID3D11ShaderResourceView* depthPreSRV)
{
	auto context = globals::d3d::context;

	// The world camera these motion vectors were written with: PerFrame right after the world batches drew (Deferred.cpp snapshot).
	// (contract "世界相机单一来源") The world camera's PerFrame copy from the one entry: the matrices the G-buffer vectors were drawn with.
	// (V2 M2/M3) The player's positions and the real frame time come with it (WorldCamera's frame record, the same frames).
	const auto worldCamera = UpscalingCamera::GetWorldCamera();

	// (V2 M4/M5) The one skip exit: the colour passes through untouched (inout_tex unchanged) when
	//  - a shader is missing (compiled at startup; never compiled on a visible frame),
	//  - the previous frame is not this view (ViewHistory: cut, teleport, load, POV switch, map, render-size change, end of a pausing menu):
	//    the per-frame motion spans the cut,
	//  - the split or the exposure lacks its input (the player's last position, the frame time).
	std::string skip;
	if (!prepShader || !tileMaxShader || !neighborMaxShader || !reconstructShader)
		skip = "a motion blur shader failed to compile (see the log)";
	if (skip.empty() && Util::ViewHistory::Enabled()) {
		if (const std::uint32_t bits = Util::ViewHistory::ResetBits(Util::ViewHistory::Consumer::kMotionBlur))
			skip = "view reset (" + Util::ViewHistory::BitNames(bits) + ")";
	}
	if (skip.empty() && !worldCamera.playerValid)
		skip = "player position of the last frame unknown";
	if (skip.empty() && !MotionBlurParams::FrameTimeKnown(worldCamera.realFrameSeconds))
		skip = "frame time unknown";
	if (!skip.empty()) {
		++skippedFrames;
		lastSkipReason = skip;
		statusText = std::format("Skipped this frame: {} (frames skipped so far: {}).", skip, skippedFrames);
		return;
	}

	D3D11_TEXTURE2D_DESC velocityDesc{};
	motionVectorTexture->GetDesc(&velocityDesc);
	D3D11_TEXTURE2D_DESC outputDesc{};
	inout_tex.tex->GetDesc(&outputDesc);
	if (!v2ConstantBufferObj || !EnsureResources(outputDesc, velocityDesc.Width, velocityDesc.Height)) {
		statusText = "Not running: resources missing (see the log).";
		return;
	}
	// (54o rework 3) The pre-forward motion-vector copy (NotePreForward fills it after the depth copy): same texture description as the
	// motion vectors (CopyResource), shader-resource only. Without it the prep runs without the depthless / view-model tests (Flags says so).
	{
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
	}

	// (54r F5) The depth prepass's projection: the reconstruction from depth (InvViewProj) and its forward pair (this and last frame's).
	const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;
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
	// for the camera's motion relative to the player (known here: an unknown last position skipped the frame above).
	{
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
	const bool preForward = mvPreForwardTexture && mvPreForwardTexture->srv && depthPreSRV && mvPreForwardFrame == globals::state->frameCount;
	const auto* playerCamera = RE::PlayerCamera::GetSingleton();
	cb.Flags = (preForward ? kFlagPreForward : 0u) | (playerCamera && playerCamera->IsInFirstPerson() ? kFlagFirstPerson : 0u);
	v2ConstantBufferObj->Update(cb);
	ID3D11Buffer* v2CB = v2ConstantBufferObj->CB();

	// prep: (54o rework 3) t2 / t3: the motion vectors and depth from before water and the forward passes (null without this frame's copy: Flags says so).
	{
		ID3D11ShaderResourceView* srvs[] = { motionVectorSRV, depthSRV, preForward ? mvPreForwardTexture->srv.get() : nullptr, preForward ? depthPreSRV : nullptr };
		SetupComputePass(prepShader.get(), srvs, 4, prepVelocityTexture->uav.get(), v2CB);
		context->Dispatch((a_space.renderWidth + 7) / 8, (a_space.renderHeight + 7) / 8, 1);  // (54p) one thread per valid render texel
		ClearComputeResources(4);
	}
	ID3D11ShaderResourceView* velocitySRV = prepVelocityTexture->srv.get();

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

	statusText = std::format("Running: exposure {:.1f} ms over a {:.2f} ms frame: streak {:.3g} of the frame's motion, at most {:.0f}% of the width; tile {} px, {} x {} tiles; camera from {};",
		settings.ExposureTimeMs, worldCamera.realFrameSeconds * 1000.0f, exposureFraction, MotionBlurParams::kMaxStreakWidthFraction * 100.0f, tile, tileCountX, tileCountY,
		!worldCamera.singleSource ? "PerFrame as it is (World Camera off)" : (worldCamera.frameBufferVerified ? "the world camera's PerFrame (World Camera)" : "PerFrame as it is (World Camera: none identified yet)"));
	if (skippedFrames)
		statusText += std::format(" frames skipped so far: {} (last: {});", skippedFrames, lastSkipReason);
}

// (54o rework 3) Deferred.cpp, right after kPOST_ZPREPASS_COPY is taken (end of Main_RenderWorld_BlendedDecals): the motion vectors as they
// are at the same moment. Only while the effect runs and its copy texture exists (DrawPasses makes it).
void MotionBlur::NotePreForward()
{
	if (instance)
		instance->CopyPreForward();
}

void MotionBlur::CopyPreForward()
{
	if (!enabled || !prepShader || !mvPreForwardTexture || !mvPreForwardTexture->resource || !globals::state)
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
