#include "DynamicCubemaps.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read
#include "IBL.h"
#include "PhysicalSky.h"

#include <DDSTextureLoader.h>
#include <DirectXPackedVector.h>
#include <DirectXTex.h>

#include "ShaderCache.h"
#include "State.h"
#include "Utils/Batch39Engine.h"
#include "Utils/GpuTimers.h"
#include "Utils/ViewHistory.h"  // (stage C)

constexpr auto MIPLEVELS = 8;

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	DynamicCubemaps::Settings,
	EnabledSSR,
	EnabledCreator);

std::vector<std::pair<std::string_view, std::string_view>> DynamicCubemaps::GetShaderDefineOptions()
{
	std::vector<std::pair<std::string_view, std::string_view>> result;
	if (settings.EnabledSSR) {
		result.push_back({ "ENABLESSR", "" });
	}

	return result;
}

void DynamicCubemaps::DrawSettings()
{
	// (49h) Reflections: the cubemap reflection's brightness (composite).
	if (ImGui::TreeNodeEx("Reflections", ImGuiTreeNodeFlags_DefaultOpen)) {
		// (53b) Reflection Brightness Fix (49h) retired: always on (switch and its "Cubemap warm-up" readout removed, key ignored).
		ImGui::Checkbox("Reflection Tint Fix", &reflectionTintFix);  // (52g)
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				"On (default): with Screen Space GI and Screen Space Ray Tracing both installed, cubemap reflections (past about 80 m,\n"
				"and where a traced reflection ray found nothing) no longer get an extra layer of their own main colour: a leftover\n"
				"of SSGI's reflection term added half the cubemap's colour tint again although SSRT owns reflections there. Distant\n"
				"shiny surfaces reflect the sky and trees about 15-20%% less saturated (less blue / green), as the cubemap shows them.\n"
				"Off: as in 52f. No effect without both features.");
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx("Screen Space Reflections", ImGuiTreeNodeFlags_DefaultOpen)) {
		recompileFlag |= ImGui::Checkbox("Enable Screen Space Reflections", reinterpret_cast<bool*>(&settings.EnabledSSR));
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Enable Screen Space Reflections on Water");
			if (REL::Module::IsVR() && !enabledAtBoot) {
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.0f, 0.0f, 1.0f));
				ImGui::Text(
					"A restart is required to enable in VR. "
					"Save Settings after enabling and restart the game.");
				ImGui::PopStyleColor();
			}
		}
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx("Dynamic Cubemap Creator", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Text("You must enable creator mode by adding the shader define CREATOR");
		ImGui::Checkbox("Enable Creator", reinterpret_cast<bool*>(&settings.EnabledCreator));
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Tool for mod authors: make a plain colour/roughness cubemap and export it. Not needed for normal play.");
		if (settings.EnabledCreator) {
			ImGui::ColorEdit3("Color", reinterpret_cast<float*>(&settings.CubemapColor));
			ImGui::SliderFloat("Roughness", &settings.CubemapColor.w, 0.0f, 1.0f, "%.2f");
			if (ImGui::Button("Export")) {
				auto device = globals::d3d::device;
				auto context = globals::d3d::context;

				D3D11_TEXTURE2D_DESC texDesc{};
				texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				texDesc.Height = 1;
				texDesc.Width = 1;
				texDesc.ArraySize = 6;
				texDesc.MipLevels = 1;
				texDesc.SampleDesc.Count = 1;
				texDesc.Usage = D3D11_USAGE_DEFAULT;
				texDesc.BindFlags = 0;
				texDesc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;

				D3D11_SUBRESOURCE_DATA subresourceData[6];

				struct PixelData
				{
					uint8_t r, g, b, a;
				};

				static PixelData colorPixel{};

				colorPixel = { (uint8_t)((settings.CubemapColor.x * 255.0f) + 0.5f),
					(uint8_t)((settings.CubemapColor.y * 255.0f) + 0.5f),
					(uint8_t)((settings.CubemapColor.z * 255.0f) + 0.5f),
					std::min((uint8_t)254u, (uint8_t)((settings.CubemapColor.w * 255.0f) + 0.5f)) };

				static PixelData emptyPixel{};

				subresourceData[0].pSysMem = &colorPixel;
				subresourceData[0].SysMemPitch = sizeof(PixelData);
				subresourceData[0].SysMemSlicePitch = sizeof(PixelData);

				for (uint i = 1; i < 6; i++) {
					subresourceData[i].pSysMem = &emptyPixel;
					subresourceData[i].SysMemPitch = sizeof(PixelData);
					subresourceData[i].SysMemSlicePitch = sizeof(PixelData);
				}

				ID3D11Texture2D* tempTexture;
				DirectX::ScratchImage image;

				try {
					DX::ThrowIfFailed(device->CreateTexture2D(&texDesc, subresourceData, &tempTexture));
					DX::ThrowIfFailed(CaptureTexture(device, context, tempTexture, image));

					if (std::filesystem::create_directories(defaultDynamicCubeMapSavePath)) {
						logger::info("Missing DynamicCubeMap Creator directory created: {}", defaultDynamicCubeMapSavePath);
					}

					std::filesystem::path DynamicCubeMapSavePath = defaultDynamicCubeMapSavePath;
					std::filesystem::path filename(std::format("R{:03d}G{:03d}B{:03d}A{:03d}.dds", colorPixel.r, colorPixel.g, colorPixel.b, colorPixel.a));
					DynamicCubeMapSavePath /= filename;

					if (std::filesystem::exists(DynamicCubeMapSavePath)) {
						logger::info("DynamicCubeMap Creator file for {} already exists, skipping.", filename.string());
					} else {
						DX::ThrowIfFailed(SaveToDDSFile(image.GetImages(), image.GetImageCount(), image.GetMetadata(), DirectX::DDS_FLAGS::DDS_FLAGS_NONE, DynamicCubeMapSavePath.c_str()));
						logger::info("DynamicCubeMap Creator file for {} written", filename.string());
					}

				} catch (const std::exception& e) {
					logger::error("Failed in DynamicCubeMap Creator file: {} {}", defaultDynamicCubeMapSavePath, e.what());
				}

				image.Release();
				tempTexture->Release();
			}
		}
		ImGui::TreePop();
	}
	if (REL::Module::IsVR()) {
		if (ImGui::TreeNodeEx("Advanced VR Settings", ImGuiTreeNodeFlags_DefaultOpen)) {
			Util::RenderImGuiSettingsTree(iniVRCubeMapSettings, "VR");
			Util::RenderImGuiSettingsTree(hiddenVRCubeMapSettings, "hiddenVR");
			ImGui::TreePop();
		}
	}

	// (53i) Diagnostics: capture mode, probe brightness by part, cubemap trust, face preview.
	if (ImGui::TreeNodeEx("Diagnostics")) {
		DrawDiagnostics();
		ImGui::TreePop();
	}
}

void DynamicCubemaps::LoadSettings(json& o_json)
{
	settings = o_json;
	// (53b) "ReflectionBrightnessFix" (49h) is ignored: the fix is always on.
	reflectionTintFix = o_json.contains("ReflectionTintFix") && o_json["ReflectionTintFix"].is_boolean() ? o_json["ReflectionTintFix"].get<bool>() : true;  // (52g)
	if (REL::Module::IsVR()) {
		Util::LoadGameSettings(iniVRCubeMapSettings);
	}
	recompileFlag = true;
}

void DynamicCubemaps::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["ReflectionTintFix"] = reflectionTintFix;              // (52g)
	if (REL::Module::IsVR()) {
		Util::SaveGameSettings(iniVRCubeMapSettings);
	}
}

void DynamicCubemaps::RestoreDefaultSettings()
{
	settings = {};
	if (REL::Module::IsVR()) {
		Util::ResetGameSettingsToDefaults(iniVRCubeMapSettings);
		Util::ResetGameSettingsToDefaults(hiddenVRCubeMapSettings);
	}
	recompileFlag = true;
}

void DynamicCubemaps::DataLoaded()
{
	if (REL::Module::IsVR()) {
		// enable cubemap settings in VR
		Util::EnableBooleanSettings(iniVRCubeMapSettings, GetName());
		Util::EnableBooleanSettings(hiddenVRCubeMapSettings, GetName());
	}
	MenuOpenCloseEventHandler::Register();
}

void DynamicCubemaps::PostPostLoad()
{
	if (REL::Module::IsVR() && settings.EnabledSSR) {
		std::map<std::string, uintptr_t> earlyhiddenVRCubeMapSettings{
			{ "bScreenSpaceReflectionEnabled:Display", 0x1ED5BC0 },
		};
		for (const auto& settingPair : earlyhiddenVRCubeMapSettings) {
			const auto& settingName = settingPair.first;
			const auto address = REL::Offset{ settingPair.second }.address();
			bool* setting = reinterpret_cast<bool*>(address);
			if (!*setting) {
				logger::info("[PostPostLoad] Changing {} from {} to {} to support Dynamic Cubemaps", settingName, *setting, true);
				*setting = true;
			}
		}
		enabledAtBoot = true;
	}
}

RE::BSEventNotifyControl MenuOpenCloseEventHandler::ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*)
{
	// When entering a new cell, reset the capture. (stage C) With History Reset: One Signal for All Effects on, ViewHistory's loading-screen
	// sink resets it instead (world policy, the same moment; IBL follow sees it through captureResetCount).
	if (a_event->menuName == RE::LoadingMenu::MENU_NAME && !Util::ViewHistory::Enabled()) {
		if (!a_event->opening) {
			auto& dynamicCubemaps = globals::features::dynamicCubemaps;
			dynamicCubemaps.resetCapture[0] = true;
			dynamicCubemaps.resetCapture[1] = true;
		}
	}
	return RE::BSEventNotifyControl::kContinue;
}

bool MenuOpenCloseEventHandler::Register()
{
	static MenuOpenCloseEventHandler singleton;
	auto ui = globals::game::ui;

	if (!ui) {
		logger::error("UI event source not found");
		return false;
	}

	ui->GetEventSource<RE::MenuOpenCloseEvent>()->AddEventSink(&singleton);

	logger::info("Registered {}", typeid(singleton).name());

	return true;
}

void DynamicCubemaps::ClearShaderCache()
{
	if (updateCubemapCS) {
		updateCubemapCS->Release();
		updateCubemapCS = nullptr;
	}
	if (updateCubemapReflectionsCS) {
		updateCubemapReflectionsCS->Release();
		updateCubemapReflectionsCS = nullptr;
	}
	if (updateCubemapFakeReflectionsCS) {
		updateCubemapFakeReflectionsCS->Release();
		updateCubemapFakeReflectionsCS = nullptr;
	}
	if (inferCubemapCS) {
		inferCubemapCS->Release();
		inferCubemapCS = nullptr;
	}
	if (inferCubemapReflectionsCS) {
		inferCubemapReflectionsCS->Release();
		inferCubemapReflectionsCS = nullptr;
	}
	if (inferCubemapFakeReflectionsCS) {
		inferCubemapFakeReflectionsCS->Release();
		inferCubemapFakeReflectionsCS = nullptr;
	}
	if (specularIrradianceCS) {
		specularIrradianceCS->Release();
		specularIrradianceCS = nullptr;
	}
	if (previewCubeCS) {  // (53i)
		previewCubeCS->Release();
		previewCubeCS = nullptr;
	}
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderUpdate()
{
	if (!updateCubemapCS) {
		logger::debug("Compiling UpdateCubemapCS");
		updateCubemapCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", {}, "cs_5_0"));
	}
	return updateCubemapCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderUpdateReflections()
{
	if (!updateCubemapReflectionsCS) {
		logger::debug("Compiling UpdateCubemapCS REFLECTIONS");
		updateCubemapReflectionsCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", { { "REFLECTIONS", "" } }, "cs_5_0"));
	}
	return updateCubemapReflectionsCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderUpdateFakeReflections()
{
	if (!updateCubemapFakeReflectionsCS) {
		logger::debug("Compiling UpdateCubemapCS FAKEREFLECTIONS");
		updateCubemapFakeReflectionsCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\UpdateCubemapCS.hlsl", { { "FAKEREFLECTIONS", "" } }, "cs_5_0"));
	}
	return updateCubemapFakeReflectionsCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderInferrence()
{
	if (!inferCubemapCS) {
		logger::debug("Compiling InferCubemapCS");
		inferCubemapCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl", {}, "cs_5_0"));
	}
	return inferCubemapCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderInferrenceReflections()
{
	if (!inferCubemapReflectionsCS) {
		logger::debug("Compiling InferCubemapCS REFLECTIONS");
		inferCubemapReflectionsCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl", { { "REFLECTIONS", "" } }, "cs_5_0"));
	}
	return inferCubemapReflectionsCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderInferrenceFakeReflections()
{
	if (!inferCubemapFakeReflectionsCS) {
		logger::debug("Compiling InferCubemapCS FAKEREFLECTIONS");
		inferCubemapFakeReflectionsCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\InferCubemapCS.hlsl", { { "FAKEREFLECTIONS", "" } }, "cs_5_0"));
	}
	return inferCubemapFakeReflectionsCS;
}

ID3D11ComputeShader* DynamicCubemaps::GetComputeShaderSpecularIrradiance()
{
	if (!specularIrradianceCS) {
		logger::debug("Compiling SpecularIrradianceCS");
		specularIrradianceCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\SpecularIrradianceCS.hlsl", {}, "cs_5_0"));
	}
	return specularIrradianceCS;
}

void DynamicCubemaps::UpdateCubemapCapture(bool a_reflections)
{
	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	// One of capture / inferrence / irradiance runs per frame in a round-robin, and all
	// three report into the same bucket, so the smoothed row reads as the amortised
	// per-frame cost of keeping the cubemap up to date.
	Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::DynamicCubemaps);

	auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	// (49h stage 1, S3a) t2 / t3: the G-buffer albedo and masks, for "Screen Light Probe Without Feedback" (UpdateCubemapCS).
	auto& albedoRT = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kINDIRECT];
	auto& masksRT = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS];
	ID3D11ShaderResourceView* srvs[4] = { depth.depthSRV, main.SRV, albedoRT.SRV, masksRT.SRV };
	context->CSSetShaderResources(0, 4, srvs);

	uint index = a_reflections ? 1 : 0;

	ID3D11UnorderedAccessView* uavs[5];
	if (a_reflections) {
		uavs[0] = envCaptureReflectionsTexture->uav.get();
		uavs[1] = envCaptureRawReflectionsTexture->uav.get();
		uavs[2] = envCapturePositionReflectionsTexture->uav.get();
		uavs[3] = envCaptureValidityReflectionsTexture->uav.get();  // (53y)
		uavs[4] = envCaptureLocalReflectionsTexture->uav.get();     // (53ab)
	} else {
		uavs[0] = envCaptureTexture->uav.get();
		uavs[1] = envCaptureRawTexture->uav.get();
		uavs[2] = envCapturePositionTexture->uav.get();
		uavs[3] = envCaptureValidityTexture->uav.get();  // (53y)
		uavs[4] = envCaptureLocalTexture->uav.get();     // (53ab)
	}

	if (resetCapture[index]) {
		float clearColor[4]{ 0, 0, 0, 0 };
		context->ClearUnorderedAccessViewFloat(uavs[0], clearColor);
		context->ClearUnorderedAccessViewFloat(uavs[1], clearColor);
		context->ClearUnorderedAccessViewFloat(uavs[2], clearColor);
		context->ClearUnorderedAccessViewFloat(uavs[3], clearColor);  // (53y) nothing captured from anywhere yet
		context->ClearUnorderedAccessViewFloat(uavs[4], clearColor);  // (53ab)
		++captureResetCount[index];
		resetCapture[index] = false;
		irradianceSinceReset[index] = 0;  // (49h) the composite's raw cubemap brightness warms up again
		rebuildReason = "loading screen";  // (53i)
	}

	context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);

	UpdateCubemapCB updateData{};
	updateData.CaptureAnchor = CaptureAnchor();  // (53y)
	updateData.CaptureClock = static_cast<float>(captureClock);

	static float3 cameraPreviousPosAdjust[2] = { { 0, 0, 0 }, { 0, 0, 0 } };
	updateData.CameraPreviousPosAdjust = cameraPreviousPosAdjust[index];
	// (batch 39b) Faster convergence while Dynamic Cubemaps alone feeds the water reflections.
	updateData.CaptureWeight = a_reflections ? Batch39Engine::DynamicCubemapCaptureWeight() : 0.5f;

	auto eyePosition = UpscalingCamera::GetWorldCamera().eyePosition;
	updateData.CaptureEye = { eyePosition.x, eyePosition.y, eyePosition.z };  // (53ab)
	updateData.LocalResetRatio = 0.5f;
	updateData.LocalMinDistance = 384.0f;

	cameraPreviousPosAdjust[index] = { eyePosition.x, eyePosition.y, eyePosition.z };
	if (!a_reflections) {
		// (48d) What the positions of the plain capture are relative to from now on (read by the SSRT gap fill).
		plainCaptureEye = { eyePosition.x, eyePosition.y, eyePosition.z };
		plainCaptureValid = true;
	} else {
		reflectionsCaptureEye = { eyePosition.x, eyePosition.y, eyePosition.z };  // (52g)
		reflectionsCaptureValid = true;
	}

	updateCubemapCB->Update(updateData);

	ID3D11Buffer* buffer = updateCubemapCB->CB();
	context->CSSetConstantBuffers(0, 1, &buffer);

	context->CSSetSamplers(0, 1, &computeSampler);

	context->CSSetShader(a_reflections ? (fakeReflections ? GetComputeShaderUpdateFakeReflections() : GetComputeShaderUpdateReflections()) : GetComputeShaderUpdate(), nullptr, 0);

	context->Dispatch((uint32_t)std::ceil(envCaptureTexture->desc.Width / 8.0f), (uint32_t)std::ceil(envCaptureTexture->desc.Height / 8.0f), 6);

	uavs[0] = nullptr;
	uavs[1] = nullptr;
	uavs[2] = nullptr;
	uavs[3] = nullptr;
	uavs[4] = nullptr;
	context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);

	srvs[0] = nullptr;
	srvs[1] = nullptr;
	srvs[2] = nullptr;
	srvs[3] = nullptr;
	context->CSSetShaderResources(0, 4, srvs);

	buffer = nullptr;
	context->CSSetConstantBuffers(0, 1, &buffer);

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11SamplerState* nullSampler = { nullptr };
	context->CSSetSamplers(0, 1, &nullSampler);

	Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::DynamicCubemaps);
}

void DynamicCubemaps::Inferrence(bool a_reflections)
{
	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::DynamicCubemaps);

	// Infer local reflection information
	ID3D11UnorderedAccessView* uav = envInferredTexture->uav.get();

	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	context->GenerateMips((a_reflections ? envCaptureReflectionsTexture : envCaptureTexture)->srv.get());

	auto& cubemap = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];

	ID3D11ShaderResourceView* srvs[3] = { (a_reflections ? envCaptureReflectionsTexture : envCaptureTexture)->srv.get(), cubemap.SRV, defaultCubemap };
	context->CSSetShaderResources(0, 3, srvs);

	context->CSSetSamplers(0, 1, &computeSampler);

	context->CSSetShader(a_reflections ? (fakeReflections ? GetComputeShaderInferrenceFakeReflections() : GetComputeShaderInferrenceReflections()) : GetComputeShaderInferrence(), nullptr, 0);

	context->Dispatch((uint32_t)std::ceil(envCaptureTexture->desc.Width / 8.0f), (uint32_t)std::ceil(envCaptureTexture->desc.Height / 8.0f), 6);

	srvs[0] = nullptr;
	srvs[1] = nullptr;
	srvs[2] = nullptr;
	context->CSSetShaderResources(0, 3, srvs);

	uav = nullptr;

	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);

	context->CSSetShader(nullptr, 0, 0);

	ID3D11SamplerState* sampler = nullptr;
	context->CSSetSamplers(0, 1, &sampler);

	Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::DynamicCubemaps);
}

void DynamicCubemaps::Irradiance(bool a_reflections)
{
	auto context = globals::d3d::context;
	if (auto& n = irradianceSinceReset[a_reflections ? 1 : 0]; n < 1000u)
		n++;  // (49h) CubemapTrust

	Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::DynamicCubemaps);

	// Copy cubemap to other resources
	for (uint face = 0; face < 6; face++) {
		uint srcSubresourceIndex = D3D11CalcSubresource(0, face, MIPLEVELS);
		context->CopySubresourceRegion(a_reflections ? envReflectionsTexture->resource.get() : envTexture->resource.get(), D3D11CalcSubresource(0, face, MIPLEVELS), 0, 0, 0, envInferredTexture->resource.get(), srcSubresourceIndex, nullptr);
	}

	// Compute pre-filtered specular environment map.
	{
		auto srv = envInferredTexture->srv.get();
		context->GenerateMips(srv);

		context->CSSetShaderResources(0, 1, &srv);
		context->CSSetSamplers(0, 1, &computeSampler);
		context->CSSetShader(GetComputeShaderSpecularIrradiance(), nullptr, 0);

		ID3D11Buffer* buffer = spmapCB->CB();
		context->CSSetConstantBuffers(0, 1, &buffer);

		float const delta_roughness = 1.0f / std::max(float(MIPLEVELS - 1), 1.0f);

		std::uint32_t size = std::max(envTexture->desc.Width, envTexture->desc.Height) / 2;

		for (std::uint32_t level = 1; level < MIPLEVELS; level++, size /= 2) {
			const UINT numGroups = (UINT)std::max(1u, size / 8);

			const SpecularMapFilterSettingsCB spmapConstants = { level * delta_roughness };
			spmapCB->Update(spmapConstants);

			auto* uav = a_reflections ? uavReflectionsArray[level - 1].get() : uavArray[level - 1].get();

			context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
			context->Dispatch(numGroups, numGroups, 6);
		}
	}

	ID3D11ShaderResourceView* nullSRV = { nullptr };
	ID3D11SamplerState* nullSampler = { nullptr };
	ID3D11Buffer* nullBuffer = { nullptr };
	ID3D11UnorderedAccessView* nullUAV = { nullptr };

	context->CSSetShaderResources(0, 1, &nullSRV);
	context->CSSetSamplers(0, 1, &nullSampler);
	context->CSSetShader(nullptr, 0, 0);
	context->CSSetConstantBuffers(0, 1, &nullBuffer);
	context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);

	Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::DynamicCubemaps);
}

void DynamicCubemaps::UpdateCubemap()
{
	TracyD3D11Zone(globals::state->tracyCtx, "Cubemap Update");
	UpdateDiagnostics();  // (53i) readback / preview of the previous frames' probes while the Diagnostics node is open
	// (53y) The capture clock (envCaptureValidity*Texture.w): paused-aware seconds.
	if (globals::game::deltaTime && globals::game::ui && !globals::game::ui->GameIsPaused())
		captureClock += std::clamp(static_cast<double>(*globals::game::deltaTime), 0.0, 0.25);
	// (49h) A weather that arrives in one step (console, script: the new weather already at full share) leaves the captures
	// showing the old sky for ~5 captures; the composite's raw cubemap brightness warms up again (CubemapTrust). Normal
	// transitions blend slowly enough for the captures to follow.
	if (const auto* sky = globals::game::sky) {
		const RE::TESWeather* weather = sky->currentWeather;
		if (weather != trustWeather) {
			if (trustWeather && weather && sky->currentWeatherPct > 0.9f) {
				irradianceSinceReset[0] = std::min(irradianceSinceReset[0], 1u);
				irradianceSinceReset[1] = std::min(irradianceSinceReset[1], 1u);
				rebuildReason = "weather changed in one step";  // (53i)
			}
			trustWeather = weather;
		}
	}
	if (recompileFlag) {
		logger::debug("Recompiling for Dynamic Cubemaps");
		auto shaderCache = globals::shaderCache;
		if (!shaderCache->Clear("Data//Shaders//ISReflectionsRayTracing.hlsl"))
			// if can't find specific hlsl file cache, clear all image space files
			shaderCache->Clear(RE::BSShader::Types::ImageSpace);
		recompileFlag = false;
	}

	// (batch 39b) While Dynamic Cubemaps alone feeds the water reflections (Batch 39 hand-off with
	// its fast capture), the reflection chain -- capture, inferrence, irradiance -- runs whole
	// every frame instead of one step of six, so water reflections no longer trail the view by
	// 6+ frames. The plain (no reflections) chain runs whole every third frame, the same average
	// rate as before; each chain completes within its frame because both share envInferredTexture.
	if (activeReflections && Batch39Engine::ReflHandOffFastCaptureActive()) {
		if (++fastPlainCounter >= 3) {
			fastPlainCounter = 0;
			UpdateCubemapCapture(false);
			Inferrence(false);
			Irradiance(false);
		}
		UpdateCubemapCapture(true);
		Inferrence(true);
		Irradiance(true);
		nextTask = NextTask::kCapture;  // the round robin restarts cleanly when the fast capture ends
		return;
	}

	switch (nextTask) {
	case NextTask::kCapture:
		UpdateCubemapCapture(false);
		nextTask = NextTask::kInferrence;
		break;

	case NextTask::kInferrence:
		nextTask = NextTask::kIrradiance;
		Inferrence(false);
		break;

	case NextTask::kIrradiance:
		if (activeReflections)
			nextTask = NextTask::kCapture2;
		else
			nextTask = NextTask::kCapture;
		Irradiance(false);
		break;

	case NextTask::kCapture2:
		UpdateCubemapCapture(true);
		nextTask = NextTask::kInferrence2;
		break;

	case NextTask::kInferrence2:
		Inferrence(true);
		nextTask = NextTask::kIrradiance2;
		break;

	case NextTask::kIrradiance2:
		nextTask = NextTask::kCapture;
		Irradiance(true);
		break;
	}
}

void DynamicCubemaps::PostDeferred()
{
	auto context = globals::d3d::context;

	ID3D11ShaderResourceView* views[2] = { (activeReflections ? envReflectionsTexture : envTexture)->srv.get(), envTexture->srv.get() };
	context->PSSetShaderResources(30, 2, views);
}

void DynamicCubemaps::SetupResources()
{
	GetComputeShaderUpdate();
	GetComputeShaderUpdateReflections();
	GetComputeShaderInferrence();
	GetComputeShaderInferrenceReflections();
	GetComputeShaderSpecularIrradiance();

	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	{
		D3D11_SAMPLER_DESC samplerDesc = {};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.MaxAnisotropy = 1;
		samplerDesc.MinLOD = 0;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, &computeSampler));
	}

	auto& cubemap = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];

	{
		D3D11_TEXTURE2D_DESC texDesc;
		cubemap.texture->GetDesc(&texDesc);

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc;
		cubemap.SRV->GetDesc(&srvDesc);

		texDesc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;

		// Create additional resources

		texDesc.MipLevels = MIPLEVELS;
		texDesc.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
		srvDesc.TextureCube.MipLevels = MIPLEVELS;

		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = texDesc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
		uavDesc.Texture2DArray.MipSlice = 0;
		uavDesc.Texture2DArray.FirstArraySlice = 0;
		uavDesc.Texture2DArray.ArraySize = texDesc.ArraySize;

		envCaptureTexture = std::make_unique<Texture2D>(texDesc);
		envCaptureTexture->CreateSRV(srvDesc);
		envCaptureTexture->CreateUAV(uavDesc);

		envCaptureRawTexture = std::make_unique<Texture2D>(texDesc);
		envCaptureRawTexture->CreateSRV(srvDesc);
		envCaptureRawTexture->CreateUAV(uavDesc);

		envCapturePositionTexture = std::make_unique<Texture2D>(texDesc);
		envCapturePositionTexture->CreateSRV(srvDesc);
		envCapturePositionTexture->CreateUAV(uavDesc);

		envCaptureReflectionsTexture = std::make_unique<Texture2D>(texDesc);
		envCaptureReflectionsTexture->CreateSRV(srvDesc);
		envCaptureReflectionsTexture->CreateUAV(uavDesc);

		envCaptureRawReflectionsTexture = std::make_unique<Texture2D>(texDesc);
		envCaptureRawReflectionsTexture->CreateSRV(srvDesc);
		envCaptureRawReflectionsTexture->CreateUAV(uavDesc);

		envCapturePositionReflectionsTexture = std::make_unique<Texture2D>(texDesc);
		envCapturePositionReflectionsTexture->CreateSRV(srvDesc);
		envCapturePositionReflectionsTexture->CreateUAV(uavDesc);

		{
			// (53y) Capture validity: world positions and a clock need 32-bit floats; one mip (read with a point sampler).
			D3D11_TEXTURE2D_DESC validityDesc = texDesc;
			validityDesc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
			validityDesc.MipLevels = 1;
			validityDesc.MiscFlags = D3D11_RESOURCE_MISC_TEXTURECUBE;
			validityDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			D3D11_SHADER_RESOURCE_VIEW_DESC validitySrv = {};
			validitySrv.Format = validityDesc.Format;
			validitySrv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE;
			validitySrv.TextureCube.MostDetailedMip = 0;
			validitySrv.TextureCube.MipLevels = 1;
			D3D11_UNORDERED_ACCESS_VIEW_DESC validityUav = uavDesc;
			validityUav.Format = validityDesc.Format;
			envCaptureValidityTexture = std::make_unique<Texture2D>(validityDesc);
			envCaptureValidityTexture->CreateSRV(validitySrv);
			envCaptureValidityTexture->CreateUAV(validityUav);
			envCaptureValidityReflectionsTexture = std::make_unique<Texture2D>(validityDesc);
			envCaptureValidityReflectionsTexture->CreateSRV(validitySrv);
			envCaptureValidityReflectionsTexture->CreateUAV(validityUav);
			// (53ab) The local capture: a colour and a distance, half floats are enough (distance clamped to 60000 units in the shader).
			D3D11_TEXTURE2D_DESC localDesc = validityDesc;
			localDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
			D3D11_SHADER_RESOURCE_VIEW_DESC localSrv = validitySrv;
			localSrv.Format = localDesc.Format;
			D3D11_UNORDERED_ACCESS_VIEW_DESC localUav = validityUav;
			localUav.Format = localDesc.Format;
			envCaptureLocalTexture = std::make_unique<Texture2D>(localDesc);
			envCaptureLocalTexture->CreateSRV(localSrv);
			envCaptureLocalTexture->CreateUAV(localUav);
			envCaptureLocalReflectionsTexture = std::make_unique<Texture2D>(localDesc);
			envCaptureLocalReflectionsTexture->CreateSRV(localSrv);
			envCaptureLocalReflectionsTexture->CreateUAV(localUav);
		}

		texDesc.Format = DXGI_FORMAT_R11G11B10_FLOAT;
		srvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;

		envTexture = std::make_unique<Texture2D>(texDesc);
		envTexture->CreateSRV(srvDesc);
		envTexture->CreateUAV(uavDesc);

		envReflectionsTexture = std::make_unique<Texture2D>(texDesc);
		envReflectionsTexture->CreateSRV(srvDesc);
		envReflectionsTexture->CreateUAV(uavDesc);

		envInferredTexture = std::make_unique<Texture2D>(texDesc);
		envInferredTexture->CreateSRV(srvDesc);
		envInferredTexture->CreateUAV(uavDesc);

		updateCubemapCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<UpdateCubemapCB>());
		compositeFixCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<CompositeFixCB>());  // (49h)
	}

	{
		spmapCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SpecularMapFilterSettingsCB>());
	}

	{
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
		uavDesc.Format = envTexture->desc.Format;
		uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;

		uavDesc.Texture2DArray.FirstArraySlice = 0;
		uavDesc.Texture2DArray.ArraySize = envTexture->desc.ArraySize;

		for (std::uint32_t level = 1; level < MIPLEVELS; ++level) {
			uavDesc.Texture2DArray.MipSlice = level;
			uavArray[level - 1] = nullptr;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(envTexture->resource.get(), &uavDesc, uavArray[level - 1].put()));
		}

		for (std::uint32_t level = 1; level < MIPLEVELS; ++level) {
			uavDesc.Texture2DArray.MipSlice = level;
			uavReflectionsArray[level - 1] = nullptr;
			DX::ThrowIfFailed(device->CreateUnorderedAccessView(envReflectionsTexture->resource.get(), &uavDesc, uavReflectionsArray[level - 1].put()));
		}
	}

	{
		DirectX::CreateDDSTextureFromFile(device, L"Data\\Shaders\\DynamicCubemaps\\defaultcubemap.dds", nullptr, &defaultCubemap);
	}
}

void DynamicCubemaps::Reset()
{
	activeReflections = globals::state->activeReflections;

	if (globals::game::sky)
		fakeReflections = activeReflections && globals::game::sky->flags.any(RE::Sky::Flags::kHideSky);
	else
		fakeReflections = false;

	if (!activeReflections && !Util::IsInterior()) {
		activeReflections = true;
		fakeReflections = true;
	}
}

float3 DynamicCubemaps::CaptureAnchor()
{
	// (53y) Where the player stands: in third person the camera orbits the player, so the eye would count a look round as a move.
	if (auto* player = RE::PlayerCharacter::GetSingleton(); player && player->Get3D()) {
		const auto p = player->GetPosition();
		return { p.x, p.y, p.z };
	}
	const auto eye = UpscalingCamera::GetWorldCamera().eyePosition;
	return { eye.x, eye.y, eye.z };
}

float DynamicCubemaps::CubemapTrust() const
{
	// (49h) 0 until the first irradiance pass after a clear, 1 from the 5th (each capture blends in by half: ~97% then).
	auto ramp = [](uint32_t n) { return std::clamp((static_cast<float>(n) - 1.0f) / 4.0f, 0.0f, 1.0f); };
	float trust = ramp(irradianceSinceReset[0]);
	if (activeReflections && !Util::IsInterior())
		trust = std::min(trust, ramp(irradianceSinceReset[1]));
	return trust;
}

void DynamicCubemaps::BindCompositeConstants(ID3D11DeviceContext* a_context)
{
	// (49h) DeferredCompositeCS b3.
	if (!compositeFixCB)
		return;
	CompositeFixCB data{};
	data.flags = (reflectionBrightnessFix ? 1u : 0u) | (reflectionTintFix ? 2u : 0u);  // (52g) bit 1 = Reflection Tint Fix
	data.cubemapTrust = reflectionBrightnessFix ? CubemapTrust() : 0.0f;
	compositeFixCB->Update(data);
	ID3D11Buffer* buffer = compositeFixCB->CB();
	a_context->CSSetConstantBuffers(3, 1, &buffer);
}

// ---- (53i) Diagnostics ----

namespace
{
	/// RGBA of one texel of a mapped surface in the formats the cubes use. False if the format is unknown.
	bool DiagDecode(DXGI_FORMAT a_format, const uint8_t* a_texel, float a_rgba[4])
	{
		using namespace DirectX::PackedVector;
		a_rgba[3] = 1.0f;
		switch (a_format) {
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			{
				HALF h[4];
				std::memcpy(h, a_texel, 8);
				for (int i = 0; i < 4; ++i)
					a_rgba[i] = XMConvertHalfToFloat(h[i]);
				return true;
			}
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			std::memcpy(a_rgba, a_texel, 16);
			return true;
		case DXGI_FORMAT_R11G11B10_FLOAT:
			{
				XMFLOAT3PK pk;
				std::memcpy(&pk.v, a_texel, 4);
				DirectX::XMFLOAT3 f;
				DirectX::XMStoreFloat3(&f, XMLoadFloat3PK(&pk));
				a_rgba[0] = f.x;
				a_rgba[1] = f.y;
				a_rgba[2] = f.z;
				return true;
			}
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
			for (int i = 0; i < 4; ++i)
				a_rgba[i] = a_texel[i] / 255.0f;
			return true;
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			{
				uint32_t v;
				std::memcpy(&v, a_texel, 4);
				a_rgba[0] = (v & 1023u) / 1023.0f;
				a_rgba[1] = ((v >> 10) & 1023u) / 1023.0f;
				a_rgba[2] = ((v >> 20) & 1023u) / 1023.0f;
				a_rgba[3] = (v >> 30) / 3.0f;
				return true;
			}
		default:
			return false;
		}
	}

	uint32_t DiagTexelBytes(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
		case DXGI_FORMAT_R16G16B16A16_TYPELESS:
			return 8;
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
		case DXGI_FORMAT_R32G32B32A32_TYPELESS:
			return 16;
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
		case DXGI_FORMAT_R10G10B10A2_TYPELESS:
			return 4;
		default:
			return 0;
		}
	}

	/// World z of what a cube texel shows (unnormalised sampling-vector z): the texel at sampling vector v (GetSamplingVector) shows what lies
	/// towards v (UpdateCubemapCS writes the screen point in direction v there; InferCubemapCS, the specular sampling, DiffuseIBLCS and IBL
	/// read it with the same v). (53j) 53i returned -vz, which swapped the above / below columns, the F12 upper / lower keys and the legend.
	float DiagShownDirectionZ(uint32_t a_face, float a_u, float a_v)
	{
		const float x = 2.0f * a_u - 1.0f;
		const float y = 2.0f * (1.0f - a_v) - 1.0f;
		float vz = 0.0f;
		switch (a_face) {
		case 0:
			vz = -x;
			break;
		case 1:
			vz = x;
			break;
		case 2:
			vz = -y;
			break;
		case 3:
			vz = y;
			break;
		case 4:
			vz = 1.0f;
			break;
		case 5:
			vz = -1.0f;
			break;
		}
		return vz;
	}

	/// (53j) Elevation (degrees) of what a cube texel shows: asin of the unit sampling vector's z (the other two components are 1 and one of
	/// x, y in every face, so |v| = sqrt(1 + x^2 + y^2)).
	float DiagShownElevation(uint32_t a_face, float a_u, float a_v)
	{
		const float x = 2.0f * a_u - 1.0f;
		const float y = 2.0f * (1.0f - a_v) - 1.0f;
		const float z = DiagShownDirectionZ(a_face, a_u, a_v);
		return DirectX::XMConvertToDegrees(std::asin(std::clamp(z / std::sqrt(1.0f + x * x + y * y), -1.0f, 1.0f)));
	}

	constexpr float DiagLuminance(const float a_rgb[4]) { return 0.2126f * a_rgb[0] + 0.7152f * a_rgb[1] + 0.0722f * a_rgb[2]; }

	struct alignas(16) PreviewCubeData
	{
		float scale;
		uint32_t faceSize;
		uint32_t showAlpha;
		float pad;
	};
}

namespace
{
	const char* SkyObjectName(int a_object)
	{
		static const char* kNames[] = { "Sun", "Sun glare", "Atmosphere", "Clouds", "Sky quad", "Stars", "Moon", "Moon shadow" };
		return a_object >= 0 && a_object < 8 ? kNames[a_object] : "?";
	}

	const char* SkyTechniqueName(uint32_t a_descriptor)
	{
		static const char* kNames[] = { "SunOcclude", "SunGlare", "MoonAndStarsMask", "Stars (HORIZFADE)", "Clouds", "CloudsLerp", "CloudsFade", "Texture", "Sky" };
		const uint32_t t = a_descriptor & 255u;
		return t < 9 ? kNames[t] : "?";
	}

	const char* BlendName(int a_mode)
	{
		static const char* kNames[] = { "ONE", "ZERO", "SRCCOLOR", "INVSRCCOLOR", "DESTCOLOR", "INVDESTCOLOR", "SRCALPHA", "INVSRCALPHA", "DESTALPHA", "INVDESTALPHA", "SRCALPHASAT" };
		return a_mode >= 0 && a_mode < 11 ? kNames[a_mode] : "?";
	}

	/// The Physical Sky cloud relighting (Sky.hlsl PS_CLOUDS) runs: our shader, Physical Sky loaded, a Clouds technique (TEX + CLOUDS).
	bool HasPhysicalCloudPath(const DynamicCubemaps::SkyDraw& a_d)
	{
		const uint32_t t = a_d.pixelDescriptor & 255u;
		return a_d.csShader && globals::features::physicalSky.loaded && t >= 4u && t <= 6u;
	}
}

void DynamicCubemaps::UpdateDiagnostics()
{
	++diagFrame;
	UpdateSkyCensus();
	if (!envCaptureTexture || !envTexture || !envReflectionsTexture)
		return;
	const bool nodeOpen = static_cast<int32_t>(diagWantedUntil - diagFrame) >= 0;
	const bool wanted = diagKeepMeasuring || nodeOpen;
	if (!wanted && !diagPending)
		return;
	auto* context = globals::d3d::context;
	auto* device = globals::d3d::device;
	auto& engineCube = globals::game::renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];

	ID3D11Texture2D* sources[7] = {
		envCaptureRawTexture ? envCaptureRawTexture->resource.get() : nullptr,
		envCapturePositionTexture ? envCapturePositionTexture->resource.get() : nullptr,
		envTexture->resource.get(),
		envCaptureRawReflectionsTexture ? envCaptureRawReflectionsTexture->resource.get() : nullptr,
		envCapturePositionReflectionsTexture ? envCapturePositionReflectionsTexture->resource.get() : nullptr,
		envReflectionsTexture->resource.get(),
		engineCube.texture,
	};
	for (auto* s : sources)
		if (!s)
			return;

	// Face preview: PreviewCubeCS writes two 3 x 2 atlases (the chosen Dynamic Cubemaps cube, the engine cube) with the preview exposure.
	if (nodeOpen) {
		if (!previewCubeCS)
			previewCubeCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\DynamicCubemaps\\PreviewCubeCS.hlsl", {}, "cs_5_0"));
		if (!previewCubeCB)
			previewCubeCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PreviewCubeData>());
		const uint32_t faceSize = std::clamp(envTexture->desc.Width, 16u, 256u);
		for (auto& a : diagAtlas) {
			if (a && a->desc.Width == faceSize * 3)
				continue;
			D3D11_TEXTURE2D_DESC d{};
			d.Width = faceSize * 3;
			d.Height = faceSize * 2;
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			try {
				a = std::make_unique<Texture2D>(d);
				D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
				sv.Format = d.Format;
				sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				sv.Texture2D.MipLevels = 1;
				a->CreateSRV(sv);
				D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
				uv.Format = d.Format;
				uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
				a->CreateUAV(uv);
			} catch (const std::exception&) {
				a.reset();
			}
		}
		float scale = std::exp2(std::clamp(diagPreviewEV, -12.0f, 12.0f));
		if (diagPreviewAuto && diagProbe[1].valid && diagProbe[1].probeAll > 1e-6f)
			scale *= 0.18f / diagProbe[1].probeAll;
		diagPreviewScale = scale;
		const int src = std::clamp(diagPreviewSource, 0, 3);
		ID3D11ShaderResourceView* left = src == 0 ? envTexture->srv.get() : src == 1 ? envReflectionsTexture->srv.get() :
		                                 src == 2                         ? (envCaptureRawTexture ? envCaptureRawTexture->srv.get() : nullptr) :
		                                                                    (envCaptureRawReflectionsTexture ? envCaptureRawReflectionsTexture->srv.get() : nullptr);
		ID3D11ShaderResourceView* cubes[2] = { left, engineCube.SRV };
		if (previewCubeCS && previewCubeCB && diagAtlas[0] && diagAtlas[1]) {
			PreviewCubeData data{ scale, faceSize, diagPreviewAlpha ? 1u : 0u, 0.0f };
			previewCubeCB->Update(data);
			ID3D11Buffer* cb = previewCubeCB->CB();
			context->CSSetConstantBuffers(0, 1, &cb);
			context->CSSetSamplers(0, 1, &computeSampler);
			context->CSSetShader(previewCubeCS, nullptr, 0);
			for (int i = 0; i < 2; ++i) {
				if (!cubes[i])
					continue;
				ID3D11UnorderedAccessView* uav = diagAtlas[i]->uav.get();
				context->CSSetShaderResources(0, 1, &cubes[i]);
				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				context->Dispatch((faceSize * 3 + 7) / 8, (faceSize * 2 + 7) / 8, 1);
			}
			ID3D11ShaderResourceView* nullSrv = nullptr;
			ID3D11UnorderedAccessView* nullUav = nullptr;
			ID3D11Buffer* nullCb = nullptr;
			ID3D11SamplerState* nullSampler = nullptr;
			context->CSSetShaderResources(0, 1, &nullSrv);
			context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
			context->CSSetConstantBuffers(0, 1, &nullCb);
			context->CSSetSamplers(0, 1, &nullSampler);
			context->CSSetShader(nullptr, nullptr, 0);
		}
	}

	// Readback: mip 0 of the seven sources into staging copies, mapped without waiting a few frames later.
	if (diagPending) {
		D3D11_MAPPED_SUBRESOURCE maps[7][6] = {};
		bool ready = true;
		int mapped = 0;
		for (int t = 0; t < 7 && ready; ++t) {
			for (uint32_t face = 0; face < 6; ++face) {
				if (FAILED(context->Map(diagStaging[t].get(), face, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &maps[t][face]))) {
					ready = false;
					break;
				}
				++mapped;
			}
		}
		if (!ready) {
			for (int i = 0; i < mapped; ++i)
				context->Unmap(diagStaging[i / 6].get(), i % 6);
			if (diagFrame - diagLastReadback > 600) {
				diagPending = false;
				diagStatus = "readback timed out";
			}
			return;
		}

		D3D11_TEXTURE2D_DESC rawDesc, finalDesc, engineDesc;
		diagStaging[0]->GetDesc(&rawDesc);
		diagStaging[2]->GetDesc(&finalDesc);
		diagStaging[6]->GetDesc(&engineDesc);
		const uint32_t rawBytes = DiagTexelBytes(rawDesc.Format);
		const uint32_t finalBytes = DiagTexelBytes(finalDesc.Format);
		const uint32_t engineBytes = DiagTexelBytes(engineDesc.Format);
		std::string status = "ok";
		if (rawBytes == 0 || finalBytes == 0) {
			status = std::format("unsupported probe format ({} / {})", static_cast<int>(rawDesc.Format), static_cast<int>(finalDesc.Format));
		} else {
			for (int k = 0; k < 2; ++k) {
				double count[3] = {}, capSum[2] = {}, probeSum[3] = {}, all = 0.0, upper = 0.0, lower = 0.0;
				double nAll = 0.0, nUpper = 0.0, nLower = 0.0;
				const uint32_t w = rawDesc.Width, h = rawDesc.Height;
				const uint32_t step = std::max(1u, w / 32u);  // at most 32 x 32 samples per face
				for (uint32_t face = 0; face < 6; ++face) {
					const auto& rawMap = maps[k * 3 + 0][face];
					const auto& posMap = maps[k * 3 + 1][face];
					const auto& finMap = maps[k * 3 + 2][face];
					for (uint32_t y = step / 2; y < h; y += step) {
						for (uint32_t x = step / 2; x < w; x += step) {
							float raw[4], pos[4], fin[4];
							DiagDecode(rawDesc.Format, static_cast<const uint8_t*>(rawMap.pData) + y * rawMap.RowPitch + x * rawBytes, raw);
							DiagDecode(rawDesc.Format, static_cast<const uint8_t*>(posMap.pData) + y * posMap.RowPitch + x * rawBytes, pos);
							DiagDecode(finalDesc.Format, static_cast<const uint8_t*>(finMap.pData) + y * finMap.RowPitch + x * finalBytes, fin);
							const float probeY = DiagLuminance(fin);
							const int cls = raw[3] < 0.5f ? 2 : (pos[3] > 0.5f ? 1 : 0);
							count[cls] += 1.0;
							probeSum[cls] += probeY;
							if (cls < 2)
								capSum[cls] += DiagLuminance(raw);
							all += probeY;
							nAll += 1.0;
							const float z = DiagShownDirectionZ(face, (x + 0.5f) / w, (y + 0.5f) / h);
							if (z > 0.0f) {
								upper += probeY;
								nUpper += 1.0;
							} else if (z < 0.0f) {
								lower += probeY;
								nLower += 1.0;
							}
						}
					}
				}
				auto& d = diagProbe[k];
				d.valid = nAll > 0.0;
				for (int c = 0; c < 3; ++c) {
					d.share[c] = nAll > 0.0 ? static_cast<float>(count[c] / nAll) : 0.0f;
					d.probeMean[c] = count[c] > 0.0 ? static_cast<float>(probeSum[c] / count[c]) : 0.0f;
				}
				for (int c = 0; c < 2; ++c)
					d.captureMean[c] = count[c] > 0.0 ? static_cast<float>(capSum[c] / count[c]) : 0.0f;
				d.probeAll = nAll > 0.0 ? static_cast<float>(all / nAll) : 0.0f;
				d.probeUpper = nUpper > 0.0 ? static_cast<float>(upper / nUpper) : 0.0f;
				d.probeLower = nLower > 0.0 ? static_cast<float>(lower / nLower) : 0.0f;
			}
		}
		if (engineBytes == 0) {
			diagEngine = {};
			status += std::format("; engine cube format {} not read", static_cast<int>(engineDesc.Format));
		} else {
			double all = 0.0, upper = 0.0, lower = 0.0, nAll = 0.0, nUpper = 0.0, nLower = 0.0;
			double band[3] = {}, nBand[3] = {};  // (53j) above the horizon: 0-10, 10-45, 45-90 degrees
			const uint32_t w = engineDesc.Width, h = engineDesc.Height;
			const uint32_t step = std::max(1u, w / 32u);
			for (uint32_t face = 0; face < 6; ++face) {
				const auto& m = maps[6][face];
				for (uint32_t y = step / 2; y < h; y += step) {
					for (uint32_t x = step / 2; x < w; x += step) {
						float c[4];
						DiagDecode(engineDesc.Format, static_cast<const uint8_t*>(m.pData) + y * m.RowPitch + x * engineBytes, c);
						const float Y = DiagLuminance(c);
						all += Y;
						nAll += 1.0;
						const float z = DiagShownDirectionZ(face, (x + 0.5f) / w, (y + 0.5f) / h);
						if (z > 0.0f) {
							upper += Y;
							nUpper += 1.0;
							const float elevation = DiagShownElevation(face, (x + 0.5f) / w, (y + 0.5f) / h);
							const int b = elevation < 10.0f ? 0 : (elevation < 45.0f ? 1 : 2);
							band[b] += Y;
							nBand[b] += 1.0;
						} else if (z < 0.0f) {
							lower += Y;
							nLower += 1.0;
						}
					}
				}
			}
			diagEngine.valid = nAll > 0.0;
			diagEngine.all = nAll > 0.0 ? static_cast<float>(all / nAll) : 0.0f;
			diagEngine.upper = nUpper > 0.0 ? static_cast<float>(upper / nUpper) : 0.0f;
			diagEngine.lower = nLower > 0.0 ? static_cast<float>(lower / nLower) : 0.0f;
			for (int b = 0; b < 3; ++b)
				diagEngine.band[b] = nBand[b] > 0.0 ? static_cast<float>(band[b] / nBand[b]) : 0.0f;
		}
		diagStatus = status;
		for (int t = 0; t < 7; ++t)
			for (uint32_t face = 0; face < 6; ++face)
				context->Unmap(diagStaging[t].get(), face);
		diagPending = false;
		diagLastReadback = diagFrame;
		return;
	}

	if (!wanted || (diagFrame - diagLastReadback) < 30u)
		return;
	for (int t = 0; t < 7; ++t) {
		D3D11_TEXTURE2D_DESC sd;
		sources[t]->GetDesc(&sd);
		D3D11_TEXTURE2D_DESC cur{};
		if (diagStaging[t])
			diagStaging[t]->GetDesc(&cur);
		if (!diagStaging[t] || cur.Format != sd.Format || cur.Width != sd.Width || cur.Height != sd.Height) {
			D3D11_TEXTURE2D_DESC d = sd;
			d.MipLevels = 1;
			d.ArraySize = 6;
			d.Usage = D3D11_USAGE_STAGING;
			d.BindFlags = 0;
			d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			d.MiscFlags = 0;
			diagStaging[t] = nullptr;
			if (sd.ArraySize < 6 || FAILED(device->CreateTexture2D(&d, nullptr, diagStaging[t].put()))) {
				diagStaging[t] = nullptr;
				diagStatus = std::format("could not create the readback copy {}", t);
				return;
			}
		}
		for (uint32_t face = 0; face < 6; ++face)
			context->CopySubresourceRegion(diagStaging[t].get(), D3D11CalcSubresource(0, face, 1), 0, 0, 0, sources[t], D3D11CalcSubresource(0, face, sd.MipLevels), nullptr);
	}
	diagPending = true;
}

void DynamicCubemaps::DrawDiagnostics()
{
	diagWantedUntil = diagFrame + 3;  // keep the readback and preview running while the node is drawn

	const auto* sky = globals::game::sky;
	const bool hideSky = sky && sky->flags.any(RE::Sky::Flags::kHideSky);
	const bool interior = Util::IsInterior();
	const char* mode = !activeReflections ? "no sky (plain capture only)" : (fakeReflections ? "fake reflections (exterior without real water reflections)" : "with sky (plain + reflections captures)");
	ImGui::Text("Capture mode: %s", mode);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"With sky: a second capture keeps the sky; Image Based Lighting's sky light is the difference between the two probes.\n"
			"Fake reflections: outdoors while the game draws no water reflections: the second capture runs anyway.\n"
			"No sky: interiors without water reflections; there is no sky probe.");
	ImGui::TextDisabled("Engine water reflections %s | fake %s | Hide Sky flag %s | %s | fast capture %s", globals::state->activeReflections ? "on" : "off",
		fakeReflections ? "yes" : "no", hideSky ? "set" : "clear", interior ? "interior" : "exterior", Batch39Engine::ReflHandOffFastCaptureActive() ? "on" : "off");

	const float trust = CubemapTrust();
	if (trust < 1.0f)
		ImGui::Text("Cubemap trust: %.2f - rebuilding after %s (irradiance passes %u / %u)", trust, rebuildReason, irradianceSinceReset[0], irradianceSinceReset[1]);
	else
		ImGui::Text("Cubemap trust: 1.00 - settled (last rebuild: %s)", rebuildReason);

	auto& ibl = globals::features::ibl;
	if (ibl.loaded && ibl.shValid)
		ImGui::Text("IBL SH L0 (mean radiance, luminance): sky probe %.4f | env (plain) probe %.4f | sky term %.4f", ibl.shMeanLuminance[1], ibl.shMeanLuminance[0],
			std::max(ibl.shMeanLuminance[1] - ibl.shMeanLuminance[0], 0.0f));
	else
		ImGui::TextDisabled("IBL SH L0: %s", ibl.loaded ? "not read yet" : "Image Based Lighting not loaded");

	ImGui::SeparatorText("Cube brightness (mean luminance, linear)");
	ImGui::TextDisabled("Read every 30 frames while this node is open. Status: %s", diagStatus.c_str());
	ImGui::Checkbox("Keep Measuring With the Menu Closed", &diagKeepMeasuring);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"For the F12 snapshot: keeps reading the cubes every 30 frames after the menu is closed, so F12 records current numbers.\n"
			"Costs a short CPU pause (well under a millisecond) every 30 frames: leave off while measuring performance. Not saved.");
	if (ImGui::BeginTable("##dchemi", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit)) {
		ImGui::TableSetupColumn("Cube");
		ImGui::TableSetupColumn("Above horizon (sky side)");
		ImGui::TableSetupColumn("Below horizon");
		ImGui::TableSetupColumn("All");
		ImGui::TableHeadersRow();
		auto row = [](const char* a_name, bool a_valid, float a_up, float a_down, float a_all) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::Text("%s", a_name);
			for (float v : { a_up, a_down, a_all }) {
				ImGui::TableNextColumn();
				if (a_valid)
					ImGui::Text("%.4f", v);
				else
					ImGui::TextDisabled("-");
			}
		};
		row("Reflections probe (with sky)", diagProbe[1].valid, diagProbe[1].probeUpper, diagProbe[1].probeLower, diagProbe[1].probeAll);
		row("Plain probe (no sky)", diagProbe[0].valid, diagProbe[0].probeUpper, diagProbe[0].probeLower, diagProbe[0].probeAll);
		row("Engine reflection cube", diagEngine.valid, diagEngine.upper, diagEngine.lower, diagEngine.all);
		ImGui::EndTable();
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"Reflections probe: the finished cube Image Based Lighting's sky light and the cubemap reflections read.\n"
			"Engine reflection cube: the game's own 128 x 128 water-reflection cube; directions never on screen are filled from it.\n"
			"Above / below: as Dynamic Cubemaps reads the cubes (the same direction convention for all three).");

	if (ImGui::TreeNodeEx("By Part (Sky / Geometry / Off Screen)")) {
		if (ImGui::BeginTable("##dcdiag", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit)) {
			ImGui::TableSetupColumn("Part");
			ImGui::TableSetupColumn("Share");
			ImGui::TableSetupColumn("Capture");
			ImGui::TableSetupColumn("Probe");
			ImGui::TableHeadersRow();
			static const char* kProbe[2] = { "Plain (no sky)", "Reflections (with sky)" };
			static const char* kClass[3] = { "sky / past 146 m", "geometry", "filled (off screen)" };
			for (int k = 1; k >= 0; --k) {
				const auto& d = diagProbe[k];
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::Text("%s", kProbe[k]);
				for (int c = 0; c < 3; ++c)
					ImGui::TableNextColumn();
				for (int c = 0; c < 3; ++c) {
					ImGui::TableNextRow();
					ImGui::TableNextColumn();
					ImGui::Text("  %s", kClass[c]);
					ImGui::TableNextColumn();
					ImGui::Text("%3.0f%%", d.share[c] * 100.0f);
					ImGui::TableNextColumn();
					if (c < 2)
						ImGui::Text("%.4f", d.captureMean[c]);
					else
						ImGui::TextDisabled("-");
					ImGui::TableNextColumn();
					ImGui::Text("%.4f", d.probeMean[c]);
				}
			}
			ImGui::EndTable();
		}
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text(
				"Capture: what the last screen capture holds. Probe: the finished cube over the same texels.\n"
				"Filled: directions never on screen, taken from the engine reflection cube (reflections probe) or the default cube (plain).");
		// (53j) The engine cube's sky side by elevation (where the overcast-dusk excess sits: low dome layers vs the zenith).
		if (diagEngine.valid)
			ImGui::Text("Engine reflection cube above the horizon, by elevation: 0-10 deg %.4f | 10-45 deg %.4f | 45-90 deg %.4f", diagEngine.band[0], diagEngine.band[1],
				diagEngine.band[2]);
		else
			ImGui::TextDisabled("Engine reflection cube by elevation: not read yet");
		ImGui::TreePop();
	}

	ImGui::SeparatorText("Faces");
	static const char* kSources[4] = { "Plain probe", "Reflections probe", "Plain capture (raw)", "Reflections capture (raw)" };
	ImGui::SetNextItemWidth(200.0f);
	ImGui::Combo("Left Cube", &diagPreviewSource, kSources, IM_ARRAYSIZE(kSources));
	ImGui::Checkbox("Auto Exposure", &diagPreviewAuto);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("On: both previews are scaled so the reflections probe's mean shows as mid grey (the same factor for both cubes).");
	ImGui::SameLine();
	ImGui::SetNextItemWidth(200.0f);
	ImGui::SliderFloat("Exposure (stops)", &diagPreviewEV, -10.0f, 10.0f, "%+.1f");
	ImGui::SameLine();
	ImGui::Checkbox("Show Alpha", &diagPreviewAlpha);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Shows the alpha channel instead of the colour (raw captures: white = captured from the screen).");
	ImGui::TextDisabled("Preview factor x%.3g (the same for both cubes). Layout of each: faces 0 1 2 / 3 4 5.", diagPreviewScale);
	const float cell = 80.0f;
	for (int i = 0; i < 2; ++i) {
		if (i == 1)
			ImGui::SameLine(0.0f, 16.0f);
		ImGui::BeginGroup();
		ImGui::Text("%s", i == 0 ? kSources[std::clamp(diagPreviewSource, 0, 3)] : "Engine reflection cube");
		if (diagAtlas[i] && diagAtlas[i]->srv)
			ImGui::Image(diagAtlas[i]->srv.get(), { cell * 3.0f, cell * 2.0f });
		else
			ImGui::Dummy({ cell * 3.0f, cell * 2.0f });
		ImGui::EndGroup();
	}
	ImGui::TextDisabled(
		"As Dynamic Cubemaps reads them, face 0 shows +X, 1 -X, 2 +Y, 3 -Y, 4 up (+Z), 5 down (-Z).\n"
		"So the sky should be in face 4 and the upper halves of faces 0-3 of both cubes.");

	// (53i) Sky draw census.
	ImGui::SeparatorText("Sky Draws");
	ImGui::BeginDisabled(skyCensusArmed.load() || skyCensusReadbackPending);
	if (ImGui::Button("Count Sky Draws for 1 Frame")) {
		skyCensus.clear();
		skyCensusPhase = 0;
		skyCensusArmFrame = 0;
		skyCensusStatus = "counting...";
		skyCensusArmed = true;
	}
	ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"Lists every sky draw (sun, moons, stars, atmosphere, each cloud layer) of one frame, and of the next frame that draws the\n"
			"engine's reflection cube if the first one did not. Also written to CommunityShaders.log.\n"
			"CS: the Community Shaders sky shader was used. Phys: Physical Sky relights this draw (a Clouds technique in our shader);\n"
			"cloud layers without it are drawn in the weather's own colour. Colour: the layer's colour and alpha as the game set them.\n"
			"PParams.y (53j): the flat glow the game adds to the draw (0.833 x the image space's HDR Sky Scale; 0 for the moons and the sun\n"
			"glare); Physical Sky > Clouds > Cloud Glow Follows Sky Brightness limits it on clouds. The log line has all the constants.");
	ImGui::SameLine();
	ImGui::TextDisabled("%s", skyCensusStatus.c_str());
	if (!skyCensus.empty() && !skyCensusArmed && !skyCensusReadbackPending &&
		ImGui::BeginTable("##skycensus", 10, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY, { 0.0f, 260.0f })) {
		ImGui::TableSetupScrollFreeze(0, 1);
		for (const char* h : { "Target", "Object", "Layer", "Technique", "CS", "Phys", "Blend", "Colour (r g b a)", "PParams.y (glow)", "Texture" })
			ImGui::TableSetupColumn(h);
		ImGui::TableHeadersRow();
		for (const auto& d : skyCensus) {
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(d.target.c_str());
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(SkyObjectName(d.object));
			ImGui::TableNextColumn();
			if (d.cloudLayer >= 0)
				ImGui::Text("%d", d.cloudLayer);
			ImGui::TableNextColumn();
			ImGui::Text("%s%s", SkyTechniqueName(d.pixelDescriptor), (d.pixelDescriptor & 0x100u) ? " (deferred)" : "");
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(d.csShader ? "yes" : "no");
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(HasPhysicalCloudPath(d) ? "yes" : "-");
			ImGui::TableNextColumn();
			if (d.blend)
				ImGui::Text("%s / %s", BlendName(d.srcBlend), BlendName(d.dstBlend));
			else
				ImGui::TextDisabled("off");
			ImGui::TableNextColumn();
			ImGui::Text("%.2f %.2f %.2f  a %.2f", d.color[0], d.color[1], d.color[2], d.color[3]);
			ImGui::TableNextColumn();  // (53j)
			if (d.constantsValid)
				ImGui::Text("%.4f", d.pparams[1]);
			else
				ImGui::TextDisabled("-");
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(d.texture.c_str());
		}
		ImGui::EndTable();
	}
}

nlohmann::json DynamicCubemaps::DiagnosticsJson() const
{
	nlohmann::json j;
	j["capture_mode"] = !activeReflections ? "no_sky" : (fakeReflections ? "fake_reflections" : "with_sky");
	j["active_reflections"] = activeReflections;
	j["fake_reflections"] = fakeReflections;
	j["engine_reflections"] = globals::state->activeReflections;
	j["hide_sky"] = globals::game::sky && globals::game::sky->flags.any(RE::Sky::Flags::kHideSky);
	j["cubemap_trust"] = CubemapTrust();
	j["rebuild_reason"] = rebuildReason;
	j["irradiance_passes"] = { irradianceSinceReset[0], irradianceSinceReset[1] };
	j["readback_status"] = diagStatus;
	j["readback_age_frames"] = diagLastReadback ? diagFrame - diagLastReadback : 0u;
	static const char* kProbe[2] = { "plain_probe", "reflections_probe" };
	for (int k = 0; k < 2; ++k) {
		const auto& d = diagProbe[k];
		if (!d.valid)
			continue;
		j[kProbe[k]] = {
			{ "upper", d.probeUpper },
			{ "lower", d.probeLower },
			{ "all", d.probeAll },
			{ "share", { { "sky", d.share[0] }, { "geometry", d.share[1] }, { "filled", d.share[2] } } },
			{ "capture_mean", { { "sky", d.captureMean[0] }, { "geometry", d.captureMean[1] } } },
			{ "probe_mean", { { "sky", d.probeMean[0] }, { "geometry", d.probeMean[1] }, { "filled", d.probeMean[2] } } },
		};
	}
	if (diagEngine.valid)
		j["engine_cube"] = { { "upper", diagEngine.upper }, { "lower", diagEngine.lower }, { "all", diagEngine.all },
			{ "upper_by_elevation", { { "0_10", diagEngine.band[0] }, { "10_45", diagEngine.band[1] }, { "45_90", diagEngine.band[2] } } } };  // (53j)
	return j;
}


// ---- (53i) Sky draw census ----

void DynamicCubemaps::OnSkyDraw(RE::BSShader* a_shader, RE::BSRenderPass* a_pass)
{
	if (!a_pass || !a_pass->geometry)
		return;
	const uint32_t frame = globals::state->frameCount;
	if (skyCensusPhase == 0) {
		skyCensusPhase = 1;
		skyCensusStartFrame = frame;
		skyCensus.clear();
		skyCensusCubeSeen = false;
		skyCensusLastCubeFrame = 0;
	}
	UpdateSkyCensus();
	if (!skyCensusArmed)
		return;

	SkyDraw d;
	d.frame = frame;
	auto* context = globals::d3d::context;
	auto* renderer = globals::game::renderer;
	{
		ID3D11RenderTargetView* rtv = nullptr;
		context->OMGetRenderTargets(1, &rtv, nullptr);
		if (rtv) {
			ID3D11Resource* res = nullptr;
			rtv->GetResource(&res);
			auto& cube = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS];
			auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
			if (res && res == static_cast<ID3D11Resource*>(cube.texture))
				d.target = "reflection cube";
			else if (res && res == static_cast<ID3D11Resource*>(main.texture))
				d.target = "main";
			else {
				D3D11_TEXTURE2D_DESC td{};
				ID3D11Texture2D* tex = nullptr;
				if (res && SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex)))) {
					tex->GetDesc(&td);
					tex->Release();
				}
				d.target = std::format("other {}x{}", td.Width, td.Height);
			}
			if (res)
				res->Release();
			rtv->Release();
		} else {
			d.target = "none";
		}
	}
	const bool cube = d.target == "reflection cube";
	if (skyCensusPhase == 2 && !cube)
		return;

	auto* state = globals::state;
	d.pixelDescriptor = state->currentPixelDescriptor;
	auto* shaderCache = globals::shaderCache;
	// (53j) The PS actually bound: the SetPixelShader hook binds ours but leaves the game's object in currentPixelShader, so 53i's comparison
	// with that was always false ("CS no", "Phys no").
	if (shaderCache && shaderCache->IsEnabled() && a_shader) {
		ID3D11PixelShader* bound = nullptr;
		context->PSGetShader(&bound, nullptr, nullptr);
		if (bound) {
			auto* ours = shaderCache->GetPixelShader(*a_shader, state->modifiedPixelDescriptor);
			d.csShader = ours && reinterpret_cast<ID3D11PixelShader*>(ours->shader) == bound;
			bound->Release();
		}
	}
	// (53j) The engine's constants of this draw: copy PS b2 c0 (PParams) and VS b2 c12..c15 (EyePosition + VParams, BlendColor[0..2]) into a
	// staging slot now (GPU order keeps the contents of this draw), read back after the census.
	if (skyCensus.size() < 512 && !REL::Module::IsVR()) {  // VR: other VS constant offsets (BlendColor at c26)
		if (!skyCensusStaging) {
			D3D11_BUFFER_DESC bd{};
			bd.ByteWidth = 512 * 80;
			bd.Usage = D3D11_USAGE_STAGING;
			bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			if (FAILED(globals::d3d::device->CreateBuffer(&bd, nullptr, skyCensusStaging.put())))
				skyCensusStaging = nullptr;
		}
		winrt::com_ptr<ID3D11DeviceContext1> context1;
		if (skyCensusStaging && SUCCEEDED(context->QueryInterface(IID_PPV_ARGS(context1.put())))) {
			const UINT slot = static_cast<UINT>(skyCensus.size());
			ID3D11Buffer* ps = nullptr;
			ID3D11Buffer* vs = nullptr;
			UINT psFirst = 0, psNum = 0, vsFirst = 0, vsNum = 0;
			context1->PSGetConstantBuffers1(2, 1, &ps, &psFirst, &psNum);
			context1->VSGetConstantBuffers1(2, 1, &vs, &vsFirst, &vsNum);
			auto sizeOf = [](ID3D11Buffer* a_buffer) {
				D3D11_BUFFER_DESC desc{};
				a_buffer->GetDesc(&desc);
				return desc.ByteWidth;
			};
			if (ps && vs && sizeOf(ps) >= psFirst * 16 + 16 && sizeOf(vs) >= vsFirst * 16 + 16 * 16) {
				const D3D11_BOX psBox{ psFirst * 16, 0, 0, psFirst * 16 + 16, 1, 1 };
				const D3D11_BOX vsBox{ vsFirst * 16 + 12 * 16, 0, 0, vsFirst * 16 + 16 * 16, 1, 1 };
				context->CopySubresourceRegion(skyCensusStaging.get(), 0, slot * 80, 0, 0, ps, 0, &psBox);
				context->CopySubresourceRegion(skyCensusStaging.get(), 0, slot * 80 + 16, 0, 0, vs, 0, &vsBox);
				d.constantSlot = static_cast<int>(slot);
			}
			if (ps)
				ps->Release();
			if (vs)
				vs->Release();
		}
	}
	const auto& props = a_pass->geometry->GetGeometryRuntimeData().properties;
	if (auto* alpha = static_cast<const RE::NiAlphaProperty*>(props[RE::BSGeometry::States::kProperty].get())) {
		d.blend = alpha->GetAlphaBlending();
		d.srcBlend = static_cast<int>(alpha->GetSrcBlendMode());
		d.dstBlend = static_cast<int>(alpha->GetDestBlendMode());
	}
	if (auto* sky = netimmerse_cast<RE::BSSkyShaderProperty*>(props[1].get())) {
		d.object = static_cast<int>(sky->uiSkyObjectType.underlying());
		if (d.object == RE::BSSkyShaderProperty::SO_CLOUDS)
			d.cloudLayer = sky->usCloudLayer;
		d.color[0] = sky->kBlendColor.red;
		d.color[1] = sky->kBlendColor.green;
		d.color[2] = sky->kBlendColor.blue;
		d.color[3] = sky->kBlendColor.alpha;
		d.blendValue = sky->fBlendValue;
		if (sky->pBaseTexture)
			d.texture = sky->pBaseTexture->name.c_str() ? sky->pBaseTexture->name.c_str() : "";
	}
	d.geometry = a_pass->geometry->name.c_str() ? a_pass->geometry->name.c_str() : "";
	if (cube) {
		skyCensusCubeSeen = true;
		skyCensusLastCubeFrame = frame;
	}
	if (skyCensus.size() < 512)
		skyCensus.push_back(std::move(d));
}

void DynamicCubemaps::UpdateSkyCensus()
{
	ReadSkyCensusConstants();  // (53j) the finished census' constant copies (no-op unless pending)
	if (!skyCensusArmed)
		return;
	const uint32_t frame = globals::state->frameCount;
	if (skyCensusPhase == 0) {
		if (skyCensusArmFrame == 0)
			skyCensusArmFrame = frame;
		else if (frame - skyCensusArmFrame > 120) {
			skyCensus.clear();
			FinishSkyCensus("no sky drawn within 120 frames");
		}
		return;
	}
	if (skyCensusPhase == 1 && frame != skyCensusStartFrame) {
		if (skyCensusCubeSeen) {
			FinishSkyCensus("one frame");
			return;
		}
		skyCensusPhase = 2;  // the first frame drew nothing into the reflection cube: wait for one that does
	}
	if (skyCensusPhase == 2) {
		if (skyCensusCubeSeen && frame != skyCensusLastCubeFrame)
			FinishSkyCensus("one frame + the next reflection-cube frame");
		else if (frame - skyCensusStartFrame > 120)
			FinishSkyCensus("one frame (no reflection-cube sky draw within 120 frames)");
	}
}

void DynamicCubemaps::FinishSkyCensus(const char* a_why)
{
	skyCensusArmed = false;
	skyCensusPhase = 0;
	skyCensusArmFrame = 0;
	const auto* sky = globals::game::sky;
	const auto* weather = sky ? sky->currentWeather : nullptr;
	const auto* calendar = RE::Calendar::GetSingleton();
	skyCensusStatus = std::format("{} sky draws ({}), weather {:08X} {} at {:.2f} h", skyCensus.size(), a_why, weather ? weather->formID : 0u,
		weather && weather->GetFormEditorID() ? weather->GetFormEditorID() : "", calendar ? calendar->GetHour() : 0.0f);
	// (53j) Log once the constant copies are read back (a frame or two later; ReadSkyCensusConstants, at most 120 frames).
	skyCensusReadbackPending = true;
	skyCensusReadbackFrame = globals::state->frameCount;
	ReadSkyCensusConstants();
}

void DynamicCubemaps::ReadSkyCensusConstants()
{
	if (!skyCensusReadbackPending)
		return;
	bool anyCopy = false;
	for (const auto& d : skyCensus)
		anyCopy |= d.constantSlot >= 0;
	if (anyCopy && skyCensusStaging) {
		const uint32_t frame = globals::state->frameCount;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = frame == skyCensusReadbackFrame ? DXGI_ERROR_WAS_STILL_DRAWING :
		                                                      globals::d3d::context->Map(skyCensusStaging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (hr == DXGI_ERROR_WAS_STILL_DRAWING && frame - skyCensusReadbackFrame < 120u)
			return;
		if (SUCCEEDED(hr) && mapped.pData) {
			const auto* base = static_cast<const uint8_t*>(mapped.pData);
			for (auto& d : skyCensus) {
				if (d.constantSlot < 0)
					continue;
				float v[20];
				std::memcpy(v, base + static_cast<size_t>(d.constantSlot) * 80, sizeof(v));
				d.pparams[0] = v[0];
				d.pparams[1] = v[1];
				d.vparams = v[4 + 3];  // c12.w
				for (int c = 0; c < 3; ++c)
					for (int i = 0; i < 4; ++i)
						d.blendColor[c][i] = v[8 + c * 4 + i];
				d.constantsValid = true;
			}
			globals::d3d::context->Unmap(skyCensusStaging.get(), 0);
		}
	}
	skyCensusReadbackPending = false;
	LogSkyCensus();
}

void DynamicCubemaps::LogSkyCensus()
{
	float skyScale = -1.0f;  // the image space's HDR Sky Scale now (PParams.y should be VParams x this for every sky draw but the moons / glare)
	if (auto* imageSpaceManager = RE::ImageSpaceManager::GetSingleton())
		skyScale = !REL::Module::IsVR() ? imageSpaceManager->GetRuntimeData().data.baseData.hdr.skyScale : imageSpaceManager->GetVRRuntimeData().data.baseData.hdr.skyScale;
	skyCensusStatus += std::format("; image space HDR Sky Scale {:.4f}", skyScale);
	logger::info("[DynamicCubemaps] Sky draw census: {}", skyCensusStatus);
	for (const auto& d : skyCensus) {
		logger::info("[DynamicCubemaps]   f{} {:<15} {:<11} layer {:>2} {:<17} desc 0x{:04X} {} cs {} physCloud {} blend {} {}/{} colour ({:.3f}, {:.3f}, {:.3f}, a {:.3f}) blendValue {:.3f} tex '{}' geom '{}'{}",
			d.frame, d.target, SkyObjectName(d.object), d.cloudLayer, SkyTechniqueName(d.pixelDescriptor), d.pixelDescriptor, (d.pixelDescriptor & 0x100u) ? "deferred" : "forward",
			d.csShader ? "yes" : "no", HasPhysicalCloudPath(d) ? "yes" : "no", d.blend ? "on" : "off", BlendName(d.srcBlend), BlendName(d.dstBlend),
			d.color[0], d.color[1], d.color[2], d.color[3], d.blendValue, d.texture, d.geometry,
			d.constantsValid ? std::format(" | PParams ({:.4f}, {:.4f}) VParams {:.4f} BlendColor0 ({:.3f}, {:.3f}, {:.3f}, {:.3f}) 1 ({:.3f}, {:.3f}, {:.3f}) 2 ({:.3f}, {:.3f}, {:.3f})",
									   d.pparams[0], d.pparams[1], d.vparams, d.blendColor[0][0], d.blendColor[0][1], d.blendColor[0][2], d.blendColor[0][3],
									   d.blendColor[1][0], d.blendColor[1][1], d.blendColor[1][2], d.blendColor[2][0], d.blendColor[2][1], d.blendColor[2][2]) :
								 std::string(" | constants not read"));
	}
}

void DynamicCubemaps::PrecompileAllVariants()
{
	// (54o) The diagnostics' face preview (Dynamic Cubemaps > Diagnostics), so opening that node compiles nothing on its frame.
	Util::PrecompileShaderVariant(L"Data\\Shaders\\DynamicCubemaps\\PreviewCubeCS.hlsl", std::vector<std::pair<const char*, const char*>>{}, "cs_5_0");
}

void DynamicCubemaps::PrecompileLazy()
{
	// (54o) Feature::PrecompileLazy: the two fake-reflection variants (used the first time the sky is hidden, e.g. indoors; the other five are
	// compiled at start-up).
	GetComputeShaderUpdateFakeReflections();
	GetComputeShaderInferrenceFakeReflections();
}
