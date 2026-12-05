#include "DynamicCubemaps.h"
#include "IBL.h"

#include <DDSTextureLoader.h>
#include <DirectXPackedVector.h>
#include <DirectXTex.h>

#include "ShaderCache.h"
#include "State.h"
#include "Utils/Batch39Engine.h"
#include "Utils/GpuTimers.h"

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
	// When entering a new cell, reset the capture
	if (a_event->menuName == RE::LoadingMenu::MENU_NAME) {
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

	ID3D11UnorderedAccessView* uavs[3];
	if (a_reflections) {
		uavs[0] = envCaptureReflectionsTexture->uav.get();
		uavs[1] = envCaptureRawReflectionsTexture->uav.get();
		uavs[2] = envCapturePositionReflectionsTexture->uav.get();
	} else {
		uavs[0] = envCaptureTexture->uav.get();
		uavs[1] = envCaptureRawTexture->uav.get();
		uavs[2] = envCapturePositionTexture->uav.get();
	}

	if (resetCapture[index]) {
		float clearColor[4]{ 0, 0, 0, 0 };
		context->ClearUnorderedAccessViewFloat(uavs[0], clearColor);
		context->ClearUnorderedAccessViewFloat(uavs[1], clearColor);
		context->ClearUnorderedAccessViewFloat(uavs[2], clearColor);
		resetCapture[index] = false;
		irradianceSinceReset[index] = 0;  // (49h) the composite's raw cubemap brightness warms up again
		rebuildReason = "loading screen";  // (53i)
	}

	context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);

	UpdateCubemapCB updateData{};

	static float3 cameraPreviousPosAdjust[2] = { { 0, 0, 0 }, { 0, 0, 0 } };
	updateData.CameraPreviousPosAdjust = cameraPreviousPosAdjust[index];
	// (batch 39b) Faster convergence while Dynamic Cubemaps alone feeds the water reflections.
	updateData.CaptureWeight = a_reflections ? Batch39Engine::DynamicCubemapCaptureWeight() : 0.5f;

	auto eyePosition = Util::GetEyePosition(0);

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
	context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);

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
	/// RGB of one texel of a mapped surface in the formats Dynamic Cubemaps uses (the engine cube's format, R11G11B10). False if unknown.
	bool DiagDecode(DXGI_FORMAT a_format, const uint8_t* a_texel, float a_rgba[4])
	{
		using namespace DirectX::PackedVector;
		a_rgba[3] = 1.0f;
		switch (a_format) {
		case DXGI_FORMAT_R16G16B16A16_FLOAT:
			{
				const auto* h = reinterpret_cast<const HALF*>(a_texel);
				for (int i = 0; i < 4; ++i)
					a_rgba[i] = XMConvertHalfToFloat(h[i]);
				return true;
			}
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
			std::memcpy(a_rgba, a_texel, 16);
			return true;
		case DXGI_FORMAT_R11G11B10_FLOAT:
			{
				XMFLOAT3PK pk;
				std::memcpy(&pk.v, a_texel, 4);
				DirectX::XMFLOAT3 f;
				DirectX::XMStoreFloat3(&f, DirectX::PackedVector::XMLoadFloat3PK(&pk));
				a_rgba[0] = f.x;
				a_rgba[1] = f.y;
				a_rgba[2] = f.z;
				return true;
			}
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
			for (int i = 0; i < 4; ++i)
				a_rgba[i] = a_texel[i] / 255.0f;
			return true;
		case DXGI_FORMAT_R10G10B10A2_UNORM:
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
			return 8;
		case DXGI_FORMAT_R32G32B32A32_FLOAT:
			return 16;
		case DXGI_FORMAT_R11G11B10_FLOAT:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_R10G10B10A2_UNORM:
			return 4;
		default:
			return 0;
		}
	}

	/// World z of the direction a cube texel shows: UpdateCubemapCS stores at sampling vector v (GetSamplingVector) what lies towards -v.
	float DiagShownDirectionZ(uint32_t a_face, float a_u, float a_v)
	{
		// uv as GetSamplingVector: 2 * (s, 1 - t) - 1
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
		return -vz;  // unnormalised; only its sign is used
	}

	constexpr float DiagLuminance(const float a_rgb[4]) { return 0.2126f * a_rgb[0] + 0.7152f * a_rgb[1] + 0.0722f * a_rgb[2]; }
}

void DynamicCubemaps::UpdateDiagnostics()
{
	++diagFrame;
	if (!envCaptureTexture || !envTexture)
		return;
	const bool nodeOpen = static_cast<int32_t>(diagWantedUntil - diagFrame) >= 0;
	const bool wanted = diagKeepMeasuring || nodeOpen;
	auto* context = globals::d3d::context;
	auto* device = globals::d3d::device;

	ID3D11Texture2D* sources[6] = {
		envCaptureRawTexture ? envCaptureRawTexture->resource.get() : nullptr,
		envCapturePositionTexture ? envCapturePositionTexture->resource.get() : nullptr,
		envTexture->resource.get(),
		envCaptureRawReflectionsTexture ? envCaptureRawReflectionsTexture->resource.get() : nullptr,
		envCapturePositionReflectionsTexture ? envCapturePositionReflectionsTexture->resource.get() : nullptr,
		envReflectionsTexture ? envReflectionsTexture->resource.get() : nullptr,
	};
	for (auto* s : sources)
		if (!s)
			return;

	// Face preview (one copy of mip 0 per face, while the node is open).
	if (nodeOpen) {
		const int src = std::clamp(diagPreviewSource, 0, 3);
		ID3D11Texture2D* previewSrc = src == 0 ? sources[2] : src == 1 ? sources[5] : src == 2 ? sources[0] : sources[3];
		D3D11_TEXTURE2D_DESC sd;
		previewSrc->GetDesc(&sd);
		for (uint32_t face = 0; face < 6; ++face) {
			auto& p = diagPreview[face];
			if (!p || p->desc.Format != sd.Format || p->desc.Width != sd.Width || p->desc.Height != sd.Height) {
				D3D11_TEXTURE2D_DESC d = sd;
				d.MipLevels = 1;
				d.ArraySize = 1;
				d.Usage = D3D11_USAGE_DEFAULT;
				d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
				d.CPUAccessFlags = 0;
				d.MiscFlags = 0;
				try {
					p = std::make_unique<Texture2D>(d);
					D3D11_SHADER_RESOURCE_VIEW_DESC v{};
					v.Format = d.Format;
					v.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
					v.Texture2D.MipLevels = 1;
					p->CreateSRV(v);
				} catch (const std::exception&) {
					p.reset();
					continue;
				}
			}
			context->CopySubresourceRegion(p->resource.get(), 0, 0, 0, 0, previewSrc, D3D11CalcSubresource(0, face, sd.MipLevels), nullptr);
		}
	}

	// Readback: mip 0 of the six sources into staging copies, mapped without waiting a few frames later.
	if (diagPending) {
		D3D11_MAPPED_SUBRESOURCE maps[6][6] = {};
		bool ready = true;
		int mapped = 0;
		for (int t = 0; t < 6 && ready; ++t) {
			for (uint32_t face = 0; face < 6; ++face) {
				const HRESULT hr = context->Map(diagStaging[t].get(), face, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &maps[t][face]);
				if (FAILED(hr)) {
					ready = false;
					break;
				}
				++mapped;
			}
		}
		if (!ready) {
			for (int i = 0; i < mapped; ++i)
				context->Unmap(diagStaging[i / 6].get(), i % 6);
			if (diagFrame - diagLastReadback > 600) {  // something is wrong: start over
				diagPending = false;
				diagStatus = "readback timed out";
			}
			return;
		}

		D3D11_TEXTURE2D_DESC rawDesc, finalDesc;
		diagStaging[0]->GetDesc(&rawDesc);
		diagStaging[2]->GetDesc(&finalDesc);
		const uint32_t rawBytes = DiagTexelBytes(rawDesc.Format);
		const uint32_t finalBytes = DiagTexelBytes(finalDesc.Format);
		if (rawBytes == 0 || finalBytes == 0) {
			diagStatus = std::format("unsupported cube format ({} / {})", static_cast<int>(rawDesc.Format), static_cast<int>(finalDesc.Format));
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
			diagStatus = "ok";
		}
		for (int t = 0; t < 6; ++t)
			for (uint32_t face = 0; face < 6; ++face)
				context->Unmap(diagStaging[t].get(), face);
		diagPending = false;
		diagLastReadback = diagFrame;
		return;
	}

	if (!wanted || (diagFrame - diagLastReadback) < 30u)
		return;
	for (int t = 0; t < 6; ++t) {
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
			if (FAILED(device->CreateTexture2D(&d, nullptr, diagStaging[t].put()))) {
				diagStatus = "could not create the readback copies";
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

	ImGui::SeparatorText("Probe brightness (mean luminance, linear)");
	ImGui::TextDisabled("Read every 30 frames while this node is open. Status: %s", diagStatus.c_str());
	ImGui::Checkbox("Keep Measuring With the Menu Closed", &diagKeepMeasuring);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text(
			"For the F12 snapshot: keeps reading the probes every 30 frames after the menu is closed, so F12 records current numbers.\n"
			"Costs a short CPU pause (well under a millisecond) every 30 frames: leave off while measuring performance. Not saved.");
	if (ImGui::BeginTable("##dcdiag", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit)) {
		ImGui::TableSetupColumn("Part");
		ImGui::TableSetupColumn("Share");
		ImGui::TableSetupColumn("Capture");
		ImGui::TableSetupColumn("Probe");
		ImGui::TableHeadersRow();
		static const char* kProbe[2] = { "Plain (no sky)", "Reflections (with sky)" };
		static const char* kClass[3] = { "sky / past 146 m", "geometry", "filled (off screen)" };
		for (int k = 0; k < 2; ++k) {
			const auto& d = diagProbe[k];
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			ImGui::Text("%s", kProbe[k]);
			ImGui::TableNextColumn();
			ImGui::TextDisabled("%s", d.valid ? "all" : "-");
			ImGui::TableNextColumn();
			ImGui::TextDisabled("-");
			ImGui::TableNextColumn();
			if (d.valid)
				ImGui::Text("%.4f (up %.4f, down %.4f)", d.probeAll, d.probeUpper, d.probeLower);
			else
				ImGui::TextDisabled("-");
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
			"Capture: what the last screen capture holds (before the off-screen fill). Probe: the finished cubemap that Image Based Lighting\n"
			"and the cubemap reflections read. Filled: directions never on screen, taken from the game's own reflection cubemap.\n"
			"'up' / 'down': the finished probe above / below the horizon.");

	auto& ibl = globals::features::ibl;
	if (ibl.loaded && ibl.shValid)
		ImGui::Text("IBL sky light (SH L0 mean radiance, luminance): sky probe %.4f - plain probe %.4f = sky term %.4f", ibl.shMeanLuminance[1], ibl.shMeanLuminance[0],
			std::max(ibl.shMeanLuminance[1] - ibl.shMeanLuminance[0], 0.0f));

	ImGui::SeparatorText("Faces");
	static const char* kSources[4] = { "Plain probe", "Reflections probe", "Plain capture (raw)", "Reflections capture (raw)" };
	ImGui::SetNextItemWidth(220.0f);
	ImGui::Combo("Show", &diagPreviewSource, kSources, IM_ARRAYSIZE(kSources));
	static const char* kFace[6] = { "shows -X", "shows +X", "shows -Y", "shows +Y", "shows -Z (down)", "shows +Z (up)" };
	for (uint32_t face = 0; face < 6; ++face) {
		if (face % 3 != 0)
			ImGui::SameLine();
		ImGui::BeginGroup();
		if (diagPreview[face] && diagPreview[face]->srv)
			ImGui::Image(diagPreview[face]->srv.get(), { 96.0f, 96.0f });
		else
			ImGui::Dummy({ 96.0f, 96.0f });
		ImGui::TextDisabled("%s", kFace[face]);
		ImGui::EndGroup();
	}
	ImGui::TextDisabled("Linear values shown as they are (no exposure): dark at night.");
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
	static const char* kProbe[2] = { "plain", "reflections" };
	for (int k = 0; k < 2; ++k) {
		const auto& d = diagProbe[k];
		if (!d.valid)
			continue;
		j[kProbe[k]] = {
			{ "share", { { "sky", d.share[0] }, { "geometry", d.share[1] }, { "filled", d.share[2] } } },
			{ "capture_mean", { { "sky", d.captureMean[0] }, { "geometry", d.captureMean[1] } } },
			{ "probe_mean", { { "sky", d.probeMean[0] }, { "geometry", d.probeMean[1] }, { "filled", d.probeMean[2] } } },
			{ "probe_all", d.probeAll },
			{ "probe_upper", d.probeUpper },
			{ "probe_lower", d.probeLower },
		};
	}
	return j;
}
