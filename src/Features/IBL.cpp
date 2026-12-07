#include "IBL.h"

#include "Deferred.h"
#include "DynamicCubemaps.h"
#include "JiayeStatement.h"
#include "Shadercache.h"
#include "State.h"

#include <DDSTextureLoader.h>
#include <DirectXPackedVector.h>
#include <DirectXTex.h>

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	IBL::Settings,
	EnableDiffuseIBL,
	PreserveFogLuminance,
	UseStaticIBL,
	EnableInterior,
	DiffuseIBLScale,
	DALCAmount,
	IBLSaturation,
	FogAmount,
	EffectNormalization,
	EffectNormalizationMult,
	MinEffectMult,
	EnvIBLScale,
	SkyIBLScale,
	EnvIBLSaturation,
	SkyIBLSaturation)

void IBL::DrawSettings()
{
	ImGui::Checkbox("Enable Diffuse IBL", (bool*)&settings.EnableDiffuseIBL);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Adds ambient light coloured by the real surroundings and sky (IBL, image-based lighting) alongside Skyrim's flat ambient light (see DALC Amount).");
	ImGui::SliderFloat("Diffuse IBL Scale", &settings.DiffuseIBLScale, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Overall brightness of the IBL ambient light. Higher = brighter shadows and ambient areas.");
	// (49i) Slider order (user decision): the three scales, the three saturations, DALC Amount.
	// (B7) The two halves the ambient probe is split into, trimmable independently. The Diffuse pair stays the master gate on the
	// combined result; the Env / Sky ones sit underneath it.
	ImGui::SliderFloat("Env IBL Scale", &settings.EnvIBLScale, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"Brightness of light bounced from surrounding objects (not the sky). It isn't blocked by cover, so it lights shaded spots\n"
			"like arches, eaves and alleys. Lower it if those look too bright or too tinted by nearby walls.");
	}
	ImGui::SliderFloat("Sky IBL Scale", &settings.SkyIBLScale, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"Brightness of light from the sky. Strongest in the open and on upward-facing surfaces, fading out under cover.\n"
			"Lower it if open outdoor areas look too blue.");
	}
	ImGui::SliderFloat("Diffuse IBL Saturation", &settings.IBLSaturation, 0.0f, 2.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Colour strength of the IBL ambient light. 0 = grey, 1 = unchanged, above 1 = more colourful.");
	ImGui::SliderFloat("Env IBL Saturation", &settings.EnvIBLSaturation, 0.0f, 2.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Colour strength of the bounced (surroundings) light only. 0 = grey, 1 = unchanged.");
	}
	ImGui::SliderFloat("Sky IBL Saturation", &settings.SkyIBLSaturation, 0.0f, 2.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Colour strength of the sky light only. 0 = grey, 1 = unchanged.");
	}
	ImGui::SliderFloat("DALC Amount", &settings.DALCAmount, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("How much of Skyrim's own ambient light (DALC, directional ambient lighting) is kept when IBL is on. 1 = all of it.");
	ImGui::Checkbox("Enable Interior", (bool*)&settings.EnableInterior);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Also use IBL indoors. Off = interiors keep vanilla ambient light.");
	// (53y)
	ImGui::Checkbox("Ambient Follows Position, Not View", &followPosition);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"The IBL ambient is built from what the camera has seen around you. On: only what was seen from near where you stand\n"
			"counts, at its own brightness; what was seen from somewhere else (another room) is replaced by the average of what was\n"
			"seen here. So the same spot looks the same after a walk or after staring at a dark wall, and changes glide over about a second.\n"
			"Off: as before (the ambient followed where you had been and what was on screen).");
	}
	{
		ImGui::Indent();
		ImGui::BeginDisabled(!followPosition);
		ImGui::Checkbox("Fill Directions Never Seen", &fillNeverSeen);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"Directions the camera never looked at since the last loading screen (often straight up and down) are kept dark-ish as before.\n"
				"On: they get the average brightness of what was seen here instead. Brighter where you never looked up or down.");
		}
		ImGui::EndDisabled();
		ImGui::Unindent();
	}
	ImGui::Checkbox("Use Static IBL For Out-of-World Objects", (bool*)&settings.UseStaticIBL);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Enables the use of static IBL textures for objects that are not in the world (e.g. inventory items).");
	}
	ImGui::SliderFloat("Fog Mix", &settings.FogAmount, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("How much fog colour is replaced by the IBL ambient colour. 0 = vanilla fog colour, 1 = fully IBL-coloured.");
	ImGui::Checkbox("Preserve Fog Luminance", (bool*)&settings.PreserveFogLuminance);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("With Fog Mix, only change the fog's colour and keep its original brightness.");
	ImGui::Checkbox("Effect Normalization", (bool*)&settings.EffectNormalization);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Normalizes effect shader brightness based on IBL brightness.");
	}
	ImGui::SliderFloat("Effect Normalization Multiplier", &settings.EffectNormalizationMult, 0.0f, 100.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("With Effect Normalization: overall brightness of effects (smoke, magic, particles). Higher = brighter.");
	ImGui::SliderFloat("Minimum Effect Multiplier", &settings.MinEffectMult, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("With Effect Normalization: effects never get darker than this, even in very dark places.");

	JiayeStatement::GetSingleton()->DrawJSInfo();
}

void IBL::LoadSettings(json& o_json)
{
	settings = o_json;
	followPosition = o_json.value("FollowPosition", true);  // (53y)
	fillNeverSeen = o_json.value("FillNeverSeen", false);
}

void IBL::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["FollowPosition"] = followPosition;  // (53y)
	o_json["FillNeverSeen"] = fillNeverSeen;
}

void IBL::RestoreDefaultSettings()
{
	settings = {};
	followPosition = true;  // (53y)
	fillNeverSeen = false;
}

void IBL::EarlyPrepass()
{
	if (loaded && diffuseIBLTexture && diffuseSkyIBLTexture && staticDiffuseIBLTexture && staticSpecularIBLTexture) {
		auto context = globals::d3d::context;

		// Set PS shader resource
		{
			std::array<ID3D11ShaderResourceView*, 4> srvs = {
				diffuseIBLTexture->srv.get(),
				diffuseSkyIBLTexture->srv.get(),
				staticDiffuseIBLTexture->srv.get(),
				staticSpecularIBLTexture->srv.get()
			};
			context->PSSetShaderResources(76, 4, srvs.data());
		}
	}
}

void IBL::Prepass()
{
	auto context = globals::d3d::context;
	auto state = globals::state;

	auto& dynamicCubemaps = globals::features::dynamicCubemaps;

	auto& envTexture = dynamicCubemaps.envTexture;
	auto& envReflectionsTexture = dynamicCubemaps.envReflectionsTexture;

	// Unset PS shader resource
	{
		ID3D11ShaderResourceView* views[2]{ nullptr, nullptr };
		context->PSSetShaderResources(76, 2, views);
	}

	state->BeginPerfEvent("IBL");
	std::array<ID3D11ShaderResourceView*, 1> srvs = { (dynamicCubemaps.loaded && envTexture) ? envTexture->srv.get() : nullptr };
	std::array<ID3D11UnorderedAccessView*, 1> uavs = { diffuseIBLTexture->uav.get() };
	std::array<ID3D11SamplerState*, 1> samplers = { Deferred::GetSingleton()->linearSampler.get() };

	// (53y) Ambient Follows Position, Not View.
	const bool follow = followPosition && dynamicCubemaps.loaded && envTexture && envReflectionsTexture && dynamicCubemaps.envCaptureRawTexture &&
	                    dynamicCubemaps.envCapturePositionTexture && dynamicCubemaps.envCaptureValidityTexture && dynamicCubemaps.envCaptureRawReflectionsTexture &&
	                    dynamicCubemaps.envCapturePositionReflectionsTexture && dynamicCubemaps.envCaptureValidityReflectionsTexture &&
	                    dynamicCubemaps.defaultCubemap && followHistory && pointSampler && followCB[0] && followCB[1] && GetDiffuseIBLFollowCS();
	if (follow) {
		if (!followWasActive) {
			// Switched on (or first frame): no history yet.
			const UINT zero[4] = { 0, 0, 0, 0 };
			context->ClearUnorderedAccessViewUint(followHistory->UAV(), zero);
			followSeenReset[0] = followSeenReset[1] = ~0u;
		}
		const bool paused = !globals::game::ui || globals::game::ui->GameIsPaused();
		const float dt = (paused || !globals::game::deltaTime) ? 0.0f : std::clamp(*globals::game::deltaTime, 0.0f, 0.25f);
		DispatchFollow(context, 0, diffuseIBLTexture->uav.get(), dt);
		DispatchFollow(context, 1, diffuseSkyIBLTexture->uav.get(), dt);
	} else {
		// IBL
		{
			samplers[0] = Deferred::GetSingleton()->linearSampler.get();

			context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
			context->CSSetShader(GetDiffuseIBLCS(), nullptr, 0);
			context->Dispatch(1, 1, 1);
		}

		// IBL with sky
		{
			srvs.at(0) = (dynamicCubemaps.loaded && envReflectionsTexture) ? envReflectionsTexture->srv.get() : nullptr;
			uavs.at(0) = diffuseSkyIBLTexture->uav.get();

			context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
			context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
			context->Dispatch(1, 1, 1);
		}
	}
	followWasActive = follow;

	// Reset
	{
		srvs.fill(nullptr);
		uavs.fill(nullptr);
		samplers.fill(nullptr);

		context->CSSetSamplers(0, (uint)samplers.size(), samplers.data());
		context->CSSetShaderResources(0, (uint)srvs.size(), srvs.data());
		context->CSSetUnorderedAccessViews(0, (uint)uavs.size(), uavs.data(), nullptr);
		context->CSSetShader(nullptr, nullptr, 0);
	}
	state->EndPerfEvent();

	// Set PS shader resource
	{
		ID3D11ShaderResourceView* views[2]{ diffuseIBLTexture->srv.get(), diffuseSkyIBLTexture->srv.get() };
		context->PSSetShaderResources(76, 2, views);
	}

	ReadBackSH();  // (53i)
}

void IBL::DispatchFollow(ID3D11DeviceContext* a_context, int a_probe, ID3D11UnorderedAccessView* a_output, float a_dt)
{
	// (53y) One probe: 0 = the plain capture (envTexture -> DiffuseIBLTexture), 1 = the capture with sky (envReflectionsTexture -> sky probe).
	auto& dc = globals::features::dynamicCubemaps;
	const bool sky = a_probe == 1;

	FollowCB data{};
	data.CaptureEye = sky ? dc.reflectionsCaptureEye : dc.plainCaptureEye;
	data.ProbeIndex = static_cast<uint>(a_probe);
	data.AnchorNow = DynamicCubemaps::CaptureAnchor();
	// The capture was cleared (loading screen) since this probe last ran: the level starts again from the first valid frame.
	data.ResetHistory = followSeenReset[a_probe] != dc.captureResetCount[a_probe] ? 1u : 0u;
	followSeenReset[a_probe] = dc.captureResetCount[a_probe];
	data.LevelAlpha = 1.0f - std::exp(-a_dt / 1.0f);   // level: tau 1 s (x coverage / 0.2 in the shader)
	data.OutputAlpha = 1.0f - std::exp(-a_dt / 0.5f);  // output: tau 0.5 s
	data.ParallaxStart = 1.0f;  // |anchor now - anchor then| / |hit - anchor then|: full weight up to 1 ...
	data.ParallaxEnd = 2.5f;    // ... none from 2.5
	data.MinDistance = 384.0f;  // game units: walls closer than this count as this far
	data.LevelClamp = 4.0f;     // x the log-average
	data.CoverageFull = 0.2f;   // share of the sphere valid for the level to follow at full rate
	data.FillNeverSeen = fillNeverSeen ? 1u : 0u;
	followCB[a_probe]->Update(data);

	ID3D11ShaderResourceView* srvs[5] = {
		(sky ? dc.envReflectionsTexture : dc.envTexture)->srv.get(),
		(sky ? dc.envCaptureRawReflectionsTexture : dc.envCaptureRawTexture)->srv.get(),
		(sky ? dc.envCapturePositionReflectionsTexture : dc.envCapturePositionTexture)->srv.get(),
		(sky ? dc.envCaptureValidityReflectionsTexture : dc.envCaptureValidityTexture)->srv.get(),
		dc.defaultCubemap
	};
	ID3D11UnorderedAccessView* uavs[2] = { a_output, followHistory->UAV() };
	ID3D11SamplerState* samplers[2] = { Deferred::GetSingleton()->linearSampler.get(), pointSampler.get() };
	ID3D11Buffer* cb = followCB[a_probe]->CB();

	a_context->CSSetSamplers(0, 2, samplers);
	a_context->CSSetShaderResources(0, 5, srvs);
	a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
	a_context->CSSetConstantBuffers(0, 1, &cb);
	a_context->CSSetShader(GetDiffuseIBLFollowCS(), nullptr, 0);
	a_context->Dispatch(1, 1, 1);

	ID3D11ShaderResourceView* nullSrvs[5] = {};
	ID3D11UnorderedAccessView* nullUavs[2] = {};
	ID3D11SamplerState* nullSamplers[2] = {};
	ID3D11Buffer* nullCb = nullptr;
	a_context->CSSetShaderResources(0, 5, nullSrvs);
	a_context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
	a_context->CSSetSamplers(0, 2, nullSamplers);
	a_context->CSSetConstantBuffers(0, 1, &nullCb);
}

void IBL::ReadBackSH()
{
	auto* context = globals::d3d::context;
	++shFrame;
	if (!diffuseIBLTexture || !diffuseSkyIBLTexture)
		return;
	if (shPending) {
		D3D11_MAPPED_SUBRESOURCE maps[2] = {};
		if (FAILED(context->Map(shStaging[0].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &maps[0])))
			return;
		if (FAILED(context->Map(shStaging[1].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &maps[1]))) {
			context->Unmap(shStaging[0].get(), 0);
			return;
		}
		// R16G16B16A16 sh2 per channel (texel 0 R, 1 G, 2 B); .x = L0. Mean radiance = c0 x Y00 (c0 = 4 pi Y00 x mean).
		constexpr float kY00 = 0.28209479f;
		for (int k = 0; k < 2; ++k) {
			const auto* h = static_cast<const DirectX::PackedVector::HALF*>(maps[k].pData);
			for (int c = 0; c < 3; ++c)
				shMeanRGB[k][c] = DirectX::PackedVector::XMConvertHalfToFloat(h[c * 4]) * kY00;
			shMeanLuminance[k] = 0.2126f * shMeanRGB[k][0] + 0.7152f * shMeanRGB[k][1] + 0.0722f * shMeanRGB[k][2];
		}
		context->Unmap(shStaging[1].get(), 0);
		context->Unmap(shStaging[0].get(), 0);
		shPending = false;
		shValid = true;
		return;
	}
	if (shFrame - shLastCopy < 30u)
		return;
	for (int k = 0; k < 2; ++k) {
		if (!shStaging[k]) {
			D3D11_TEXTURE2D_DESC d = diffuseIBLTexture->desc;
			d.Usage = D3D11_USAGE_STAGING;
			d.BindFlags = 0;
			d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			d.MiscFlags = 0;
			if (FAILED(globals::d3d::device->CreateTexture2D(&d, nullptr, shStaging[k].put())))
				return;
		}
	}
	context->CopyResource(shStaging[0].get(), diffuseIBLTexture->resource.get());
	context->CopyResource(shStaging[1].get(), diffuseSkyIBLTexture->resource.get());
	shLastCopy = shFrame;
	shPending = true;
}

void IBL::SetupResources()
{
	GetDiffuseIBLCS();

	{
		// (53y) Ambient Follows Position, Not View: per-probe constants, the history (8 float4 per probe) and a point sampler.
		auto* device = globals::d3d::device;
		followCB[0] = std::make_unique<ConstantBuffer>(ConstantBufferDesc<FollowCB>());
		followCB[1] = std::make_unique<ConstantBuffer>(ConstantBufferDesc<FollowCB>());
		followHistory = std::make_unique<StructuredBuffer>(StructuredBufferDesc<float4>(uint64_t{ 16 }, true, false), 16u);
		followHistory->CreateUAV();
		D3D11_SAMPLER_DESC pointDesc = {};
		pointDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		pointDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
		pointDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
		pointDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		pointDesc.MaxLOD = D3D11_FLOAT32_MAX;
		DX::ThrowIfFailed(device->CreateSamplerState(&pointDesc, pointSampler.put()));
		followWasActive = false;
	}
	if (globals::features::dynamicCubemaps.loaded)
		GetDiffuseIBLFollowCS();  // (53y) compile with the other one, not on the first frame it is used

	{
		D3D11_TEXTURE2D_DESC texDesc{
			.Width = 3,
			.Height = 1,
			.MipLevels = 1,
			.ArraySize = 1,
			.Format = DXGI_FORMAT_R16G16B16A16_FLOAT,
			.SampleDesc = { 1, 0 },
			.Usage = D3D11_USAGE_DEFAULT,
			.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
			.CPUAccessFlags = 0,
			.MiscFlags = 0
		};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D,
			.Texture2D = {
				.MostDetailedMip = 0,
				.MipLevels = texDesc.MipLevels }
		};
		D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {
			.Format = texDesc.Format,
			.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D,
			.Texture2D = { .MipSlice = 0 }
		};

		diffuseIBLTexture = std::make_unique<Texture2D>(texDesc);
		diffuseIBLTexture->CreateSRV(srvDesc);
		diffuseIBLTexture->CreateUAV(uavDesc);
		diffuseSkyIBLTexture = std::make_unique<Texture2D>(texDesc);
		diffuseSkyIBLTexture->CreateSRV(srvDesc);
		diffuseSkyIBLTexture->CreateUAV(uavDesc);
	}

	auto device = globals::d3d::device;

	logger::debug("Loading static Diffuse IBL textures...");
	{
		DirectX::ScratchImage image;
		try {
			std::filesystem::path path = "Data\\Shaders\\IBL\\DiffuseIBL.dds";

			DX::ThrowIfFailed(LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			loaded = false;
			return;
		}

		ID3D11Resource* pResource = nullptr;
		try {
			DX::ThrowIfFailed(CreateTexture(device,
				image.GetImages(), image.GetImageCount(),
				image.GetMetadata(), &pResource));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			loaded = false;
			return;
		}

		staticDiffuseIBLTexture = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pResource));

		staticDiffuseIBLTexture->desc.MiscFlags |= D3D11_RESOURCE_MISC_TEXTURECUBE;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = staticDiffuseIBLTexture->desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE,
			.TextureCube = {
				.MostDetailedMip = 0,
				.MipLevels = 1 }
		};
		staticDiffuseIBLTexture->CreateSRV(srvDesc);
	}

	logger::debug("Loading static Specular IBL textures...");
	{
		DirectX::ScratchImage image;
		try {
			std::filesystem::path path = "Data\\Shaders\\IBL\\SpecIBL.dds";

			DX::ThrowIfFailed(LoadFromDDSFile(path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			loaded = false;
			return;
		}

		ID3D11Resource* pResource = nullptr;
		try {
			DX::ThrowIfFailed(CreateTexture(device,
				image.GetImages(), image.GetImageCount(),
				image.GetMetadata(), &pResource));
		} catch (const DX::com_exception& e) {
			logger::error("{}", e.what());
			loaded = false;
			return;
		}

		staticSpecularIBLTexture = eastl::make_unique<Texture2D>(reinterpret_cast<ID3D11Texture2D*>(pResource));

		staticSpecularIBLTexture->desc.MiscFlags |= D3D11_RESOURCE_MISC_TEXTURECUBE;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {
			.Format = staticSpecularIBLTexture->desc.Format,
			.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE,
			.TextureCube = {
				.MostDetailedMip = 0,
				.MipLevels = 8 }
		};
		staticSpecularIBLTexture->CreateSRV(srvDesc);
	}
}

void IBL::ClearShaderCache()
{
	if (diffuseIBLCS)
		diffuseIBLCS->Release();
	diffuseIBLCS = nullptr;
	if (diffuseIBLFollowCS)  // (53y)
		diffuseIBLFollowCS->Release();
	diffuseIBLFollowCS = nullptr;
	followCompileFailed = false;
}

ID3D11ComputeShader* IBL::GetDiffuseIBLCS()
{
	std::vector<std::pair<const char*, const char*>> defines;
	if (globals::features::dynamicCubemaps.loaded)
		defines.push_back({ "DYNAMIC_CUBEMAPS", nullptr });
	if (!diffuseIBLCS)
		diffuseIBLCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\IBL\\DiffuseIBLCS.hlsl", defines, "cs_5_0"));
	return diffuseIBLCS;
}

ID3D11ComputeShader* IBL::GetDiffuseIBLFollowCS()
{
	// (53y) Only meaningful with Dynamic Cubemaps (the capture it weighs); Prepass checks that before asking.
	if (!diffuseIBLFollowCS && !followCompileFailed) {
		std::vector<std::pair<const char*, const char*>> defines = { { "DYNAMIC_CUBEMAPS", nullptr }, { "IBL_FOLLOW_POSITION", nullptr } };
		diffuseIBLFollowCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\IBL\\DiffuseIBLCS.hlsl", defines, "cs_5_0"));
		followCompileFailed = diffuseIBLFollowCS == nullptr;  // the 53u integral then (no retry every frame)
	}
	return diffuseIBLFollowCS;
}
