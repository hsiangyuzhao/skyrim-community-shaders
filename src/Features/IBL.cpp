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
		// (53ab)
		ImGui::Checkbox("Forget Colour From Other Rooms", &followLocal);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"On: the ambient's colour comes only from what was seen near where you stand. Directions you never looked at keep their\n"
				"brightness but take the colour of what was seen here, so a warm room you walked through no longer tints the place you\n"
				"came back to. Off: as in 53y (those directions kept a blur of everything seen since the loading screen).");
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

	// (53ab) Diagnostics: where the ambient comes from (debug only, not saved).
	if (ImGui::TreeNodeEx("Diagnostics")) {
		DrawDiagnostics();
		ImGui::TreePop();
	}

	JiayeStatement::GetSingleton()->DrawJSInfo();
}

void IBL::LoadSettings(json& o_json)
{
	settings = o_json;
	followPosition = o_json.value("FollowPosition", true);  // (53y)
	fillNeverSeen = o_json.value("FillNeverSeen", false);
	followLocal = o_json.value("FollowLocal", true);  // (53ab)
}

void IBL::SaveSettings(json& o_json)
{
	o_json = settings;
	o_json["FollowPosition"] = followPosition;  // (53y)
	o_json["FillNeverSeen"] = fillNeverSeen;
	o_json["FollowLocal"] = followLocal;  // (53ab)
}

void IBL::RestoreDefaultSettings()
{
	settings = {};
	followPosition = true;  // (53y)
	fillNeverSeen = false;
	followLocal = true;  // (53ab)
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
		// (53ab) Diagnostics: the validity map while the node is open or the corner map is on.
		if (FollowLocalActive() && (diagCornerMap || static_cast<int32_t>(diagWantedUntil - shFrame) >= 0))
			DispatchValidityMap(context);
		else
			followAtlasValid = false;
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
	if (!follow)
		followAtlasValid = false;  // (53ab)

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
	ReadBackFollowStats();  // (53ab)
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
	data.HereRadius = 64.0f;  // (53ab)
	data.FaceSize = followAtlasFace;
	followCB[a_probe]->Update(data);

	// (53ab) Forget Colour From Other Rooms: the local variant (with the readout while it is wanted); else 53y's.
	ID3D11ComputeShader* shader = GetDiffuseIBLFollowCS();
	bool debug = false;
	if (FollowLocalActive()) {
		if (ID3D11ComputeShader* localShader = GetDiffuseIBLFollowLocalCS(false)) {
			shader = localShader;
			if (FollowDebugWanted() && followStats) {
				if (ID3D11ComputeShader* debugShader = GetDiffuseIBLFollowLocalCS(true)) {
					shader = debugShader;
					debug = true;
				}
			}
		}
	}

	ID3D11ShaderResourceView* srvs[6] = {
		(sky ? dc.envReflectionsTexture : dc.envTexture)->srv.get(),
		(sky ? dc.envCaptureRawReflectionsTexture : dc.envCaptureRawTexture)->srv.get(),
		(sky ? dc.envCapturePositionReflectionsTexture : dc.envCapturePositionTexture)->srv.get(),
		(sky ? dc.envCaptureValidityReflectionsTexture : dc.envCaptureValidityTexture)->srv.get(),
		dc.defaultCubemap,
		dc.envCaptureLocalTexture ? (sky ? dc.envCaptureLocalReflectionsTexture : dc.envCaptureLocalTexture)->srv.get() : nullptr
	};
	ID3D11UnorderedAccessView* uavs[3] = { a_output, followHistory->UAV(), debug ? followStats->UAV() : nullptr };
	ID3D11SamplerState* samplers[2] = { Deferred::GetSingleton()->linearSampler.get(), pointSampler.get() };
	ID3D11Buffer* cb = followCB[a_probe]->CB();

	a_context->CSSetSamplers(0, 2, samplers);
	a_context->CSSetShaderResources(0, 6, srvs);
	a_context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
	a_context->CSSetConstantBuffers(0, 1, &cb);
	a_context->CSSetShader(shader, nullptr, 0);
	a_context->Dispatch(1, 1, 1);

	ID3D11ShaderResourceView* nullSrvs[6] = {};
	ID3D11UnorderedAccessView* nullUavs[3] = {};
	ID3D11SamplerState* nullSamplers[2] = {};
	ID3D11Buffer* nullCb = nullptr;
	a_context->CSSetShaderResources(0, 6, nullSrvs);
	a_context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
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
		// (53ab) the readout (16 float4 per probe) and its CPU copy
		followStats = std::make_unique<StructuredBuffer>(StructuredBufferDesc<float4>(uint64_t{ 32 }, true, false), 32u);
		followStats->CreateUAV();
		D3D11_BUFFER_DESC stagingDesc{};
		stagingDesc.ByteWidth = sizeof(float4) * 32;
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		stagingDesc.StructureByteStride = sizeof(float4);
		stagingDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		DX::ThrowIfFailed(device->CreateBuffer(&stagingDesc, nullptr, followStatsStaging.put()));
	}
	if (globals::features::dynamicCubemaps.loaded) {
		GetDiffuseIBLFollowCS();  // (53y) compile with the other one, not on the first frame it is used
		GetDiffuseIBLFollowLocalCS(false);  // (53ab)
	}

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
	for (auto* shader : { &diffuseIBLFollowLocalCS, &diffuseIBLFollowDebugCS, &followViewCS }) {  // (53ab)
		if (*shader)
			(*shader)->Release();
		*shader = nullptr;
	}
	followLocalCompileFailed = followDebugCompileFailed = followViewCompileFailed = false;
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

// ---- (53ab) Forget Colour From Other Rooms, readout, validity map ----

void IBL::PrecompileAllVariants()
{
	// (54o) The Follow Local debug variant and the validity map (diagnostics), at the game start (the one compile queue).
	if (!globals::features::dynamicCubemaps.loaded)
		return;
	using D = std::vector<std::pair<const char*, const char*>>;
	Util::PrecompileShaderVariant(L"Data\\Shaders\\IBL\\DiffuseIBLCS.hlsl",
		D{ { "DYNAMIC_CUBEMAPS", nullptr }, { "IBL_FOLLOW_POSITION", nullptr }, { "IBL_FOLLOW_LOCAL", nullptr }, { "IBL_FOLLOW_DEBUG", nullptr } }, "cs_5_0");
	Util::PrecompileShaderVariant(L"Data\\Shaders\\IBL\\DiffuseIBLCS.hlsl",
		D{ { "DYNAMIC_CUBEMAPS", nullptr }, { "IBL_FOLLOW_POSITION", nullptr }, { "IBL_FOLLOW_LOCAL", nullptr }, { "IBL_FOLLOW_VIEW", nullptr } }, "cs_5_0");
}

ID3D11ComputeShader* IBL::GetDiffuseIBLFollowLocalCS(bool a_debug)
{
	ID3D11ComputeShader*& shader = a_debug ? diffuseIBLFollowDebugCS : diffuseIBLFollowLocalCS;
	bool& failed = a_debug ? followDebugCompileFailed : followLocalCompileFailed;
	if (!shader && !failed) {
		std::vector<std::pair<const char*, const char*>> defines = { { "DYNAMIC_CUBEMAPS", nullptr }, { "IBL_FOLLOW_POSITION", nullptr }, { "IBL_FOLLOW_LOCAL", nullptr } };
		if (a_debug)
			defines.push_back({ "IBL_FOLLOW_DEBUG", nullptr });
		shader = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\IBL\\DiffuseIBLCS.hlsl", defines, "cs_5_0"));
		failed = shader == nullptr;  // 53y's rule then (no retry every frame)
	}
	return shader;
}

bool IBL::FollowLocalActive() const
{
	const auto& dc = globals::features::dynamicCubemaps;
	return followPosition && followLocal && !followLocalCompileFailed && dc.envCaptureLocalTexture && dc.envCaptureLocalReflectionsTexture;
}

bool IBL::FollowDebugWanted() const
{
	return diagKeepMeasuring || static_cast<int32_t>(diagWantedUntil - shFrame) >= 0;
}

void IBL::ReadBackFollowStats()
{
	if (!followStats || !followStatsStaging)
		return;
	auto* context = globals::d3d::context;
	if (followStatsPending) {
		D3D11_MAPPED_SUBRESOURCE map{};
		if (FAILED(context->Map(followStatsStaging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map)))
			return;
		const auto* f = static_cast<const float*>(map.pData);
		for (int p = 0; p < 2; ++p) {
			const float* e = f + p * 16 * 4;
			auto& r = followReadout[p];
			r.valid = e[11 * 4 + 3] > 0.5f;
			for (int c = 0; c < 3; ++c) {
				r.total[c] = e[0 * 4 + c];
				for (int k = 0; k < 5; ++k)
					r.parts[k][c] = e[(1 + k) * 4 + c];
				for (int g = 0; g < 3; ++g)
					r.groups[g][c] = e[(6 + g) * 4 + c];
				r.level[c] = e[9 * 4 + c];
				r.output[c] = e[10 * 4 + c];
			}
			r.coverage = e[0 * 4 + 3];
			r.fillNeverSeen = e[4 * 4 + 3] > 0.5f;
			r.levelValid = e[9 * 4 + 3] > 0.5f;
		}
		context->Unmap(followStatsStaging.get(), 0);
		followStatsPending = false;
		followReadoutFrame = shFrame;
		return;
	}
	if (!FollowDebugWanted() || !FollowLocalActive() || !followWasActive || shFrame - followStatsLastCopy < 30u)
		return;
	winrt::com_ptr<ID3D11Resource> resource;
	followStats->UAV()->GetResource(resource.put());
	context->CopyResource(followStatsStaging.get(), resource.get());
	followStatsLastCopy = shFrame;
	followStatsPending = true;
}

void IBL::DispatchValidityMap(ID3D11DeviceContext* a_context)
{
	auto& dc = globals::features::dynamicCubemaps;
	if (!dc.envCaptureValidityTexture || !dc.envCaptureLocalTexture || !dc.envTexture || !followCB[0])
		return;
	if (!followViewCS && !followViewCompileFailed) {
		std::vector<std::pair<const char*, const char*>> defines = { { "DYNAMIC_CUBEMAPS", nullptr }, { "IBL_FOLLOW_POSITION", nullptr }, { "IBL_FOLLOW_LOCAL", nullptr },
			{ "IBL_FOLLOW_VIEW", nullptr } };
		followViewCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\IBL\\DiffuseIBLCS.hlsl", defines, "cs_5_0"));
		followViewCompileFailed = followViewCS == nullptr;
	}
	if (!followViewCS)
		return;
	const uint32_t face = std::clamp(dc.envTexture->desc.Width, 16u, 128u);
	if (!followAtlas || followAtlasFace != face) {
		D3D11_TEXTURE2D_DESC d{};
		d.Width = face * 3;
		d.Height = face * 2;
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		d.SampleDesc.Count = 1;
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		try {
			followAtlas = std::make_unique<Texture2D>(d);
			D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
			sv.Format = d.Format;
			sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sv.Texture2D.MipLevels = 1;
			followAtlas->CreateSRV(sv);
			D3D11_UNORDERED_ACCESS_VIEW_DESC uv{};
			uv.Format = d.Format;
			uv.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			followAtlas->CreateUAV(uv);
		} catch (const std::exception&) {
			followAtlas.reset();
			return;
		}
		followAtlasFace = face;
		followAtlasValid = false;
		return;  // the constants carry the face size from the next frame on
	}
	ID3D11ShaderResourceView* srvs[6] = { nullptr, nullptr, nullptr, dc.envCaptureValidityTexture->srv.get(), nullptr, dc.envCaptureLocalTexture->srv.get() };
	ID3D11UnorderedAccessView* uav = followAtlas->uav.get();
	ID3D11SamplerState* samplers[2] = { nullptr, pointSampler.get() };
	ID3D11Buffer* cb = followCB[0]->CB();
	a_context->CSSetShaderResources(0, 6, srvs);
	a_context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	a_context->CSSetSamplers(0, 2, samplers);
	a_context->CSSetConstantBuffers(0, 1, &cb);
	a_context->CSSetShader(followViewCS, nullptr, 0);
	a_context->Dispatch((face * 3 + 7) / 8, (face * 2 + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[6] = {};
	ID3D11UnorderedAccessView* nullUav = nullptr;
	ID3D11SamplerState* nullSamplers[2] = {};
	ID3D11Buffer* nullCb = nullptr;
	a_context->CSSetShaderResources(0, 6, nullSrvs);
	a_context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	a_context->CSSetSamplers(0, 2, nullSamplers);
	a_context->CSSetConstantBuffers(0, 1, &nullCb);
	a_context->CSSetShader(nullptr, nullptr, 0);
	followAtlasValid = true;
}

namespace
{
	constexpr const char* kFollowPartNames[5] = { "Seen here", "Seen elsewhere, still valid", "Stale -> fallback (level x default cube)", "Never seen", "Sky (infill)" };
	constexpr const char* kFollowPartKeys[5] = { "fresh", "elsewhere_valid", "stale_fallback", "never_seen", "sky" };
	constexpr const char* kFollowGroupNames[3] = { "Up", "Down", "Horizontal" };
	constexpr const char* kFollowGroupKeys[3] = { "up", "down", "horizontal" };
	float FollowLuminance(const float a_rgb[3]) { return 0.2126f * a_rgb[0] + 0.7152f * a_rgb[1] + 0.0722f * a_rgb[2]; }
	float FollowWarmth(const float a_rgb[3]) { return a_rgb[0] / std::max(a_rgb[2], 1e-9f); }
}

void IBL::DrawDiagnostics()
{
	diagWantedUntil = shFrame + 3;  // keep the readout running while the node is drawn
	if (!FollowLocalActive()) {
		ImGui::TextWrapped("The readout needs \"Ambient Follows Position, Not View\" and \"Forget Colour From Other Rooms\" on (and Dynamic Cubemaps).");
		return;
	}
	ImGui::Checkbox("Keep Measuring With Menu Closed", &diagKeepMeasuring);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Keeps the numbers below updating after you close the menu, so an F12 snapshot taken later contains them. Not saved.");
	ImGui::Checkbox("Show Validity Map In Screen Corner", &diagCornerMap);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"With the menu closed, draws the capture behind the ambient as six squares in the top-right corner:\n"
			"green = seen near where you stand, yellow = seen elsewhere but still valid, red = stale (replaced by an average),\n"
			"purple = never seen since the loading screen, blue = sky. Darker = seen farther from here. Not saved.");
	}
	const bool fresh = followReadoutFrame != 0 && shFrame - followReadoutFrame < 120u;
	ImGui::TextDisabled("Mean light of the ambient's sphere (before Diffuse IBL Scale %.2f). R/B = red over blue: above 1 warmer, below 1 cooler.%s",
		settings.DiffuseIBLScale, fresh ? "" : " (waiting for a reading)");
	static constexpr const char* kProbes[2] = { "Surroundings probe (env)", "Probe with sky" };
	for (int p = 0; p < 2; ++p) {
		const auto& r = followReadout[p];
		if (!r.valid)
			continue;
		const float total = std::max(FollowLuminance(r.total), 1e-9f);
		ImGui::Text("%s: RGB %.4f %.4f %.4f, luminance %.4f, R/B %.2f, valid sphere %.0f%%%s", kProbes[p], r.total[0], r.total[1], r.total[2],
			FollowLuminance(r.total), FollowWarmth(r.total), r.coverage * 100.0f, r.levelValid ? "" : " (no level yet: output held)");
		if (ImGui::BeginTable(p == 0 ? "##iblFollow0" : "##iblFollow1", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit)) {
			ImGui::TableSetupColumn("Source / direction");
			ImGui::TableSetupColumn("Share");
			ImGui::TableSetupColumn("Luminance");
			ImGui::TableSetupColumn("R/B");
			ImGui::TableHeadersRow();
			auto row = [&](const char* a_name, const float a_rgb[3]) {
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(a_name);
				ImGui::TableNextColumn();
				ImGui::Text("%.0f%%", 100.0f * FollowLuminance(a_rgb) / total);
				ImGui::TableNextColumn();
				ImGui::Text("%.4f", FollowLuminance(a_rgb));
				ImGui::TableNextColumn();
				if (FollowLuminance(a_rgb) > 1e-7f)
					ImGui::Text("%.2f", FollowWarmth(a_rgb));
				else
					ImGui::TextDisabled("-");
			};
			for (int k = 0; k < 5; ++k)
				row(kFollowPartNames[k], r.parts[k]);
			for (int g = 0; g < 3; ++g)
				row(kFollowGroupNames[g], r.groups[g]);
			ImGui::EndTable();
		}
	}
	if (followAtlasValid && followAtlas) {
		ImGui::TextDisabled("Validity map of the surroundings probe (faces 0 1 2 / 3 4 5; colours as in the tooltip above):");
		const float cell = static_cast<float>(followAtlasFace) * 1.5f;
		ImGui::Image(followAtlas->srv.get(), { cell * 3.0f, cell * 2.0f });
	}
}

void IBL::DrawCornerMap()
{
	if (!diagCornerMap || !followAtlasValid || !followAtlas || !FollowLocalActive())
		return;
	const ImVec2 display = ImGui::GetIO().DisplaySize;
	const float width = std::max(display.x * 0.25f, 192.0f);
	const ImVec2 p1(display.x - 16.0f, 16.0f + width * (2.0f / 3.0f));
	const ImVec2 p0(p1.x - width, 16.0f);
	ImDrawList* list = ImGui::GetForegroundDrawList();
	list->AddImage(reinterpret_cast<ImTextureID>(followAtlas->srv.get()), p0, p1);
	list->AddRect(p0, p1, IM_COL32(255, 255, 255, 160));
	list->AddText(ImVec2(p0.x, p1.y + 4.0f), IM_COL32(255, 255, 255, 220),
		"IBL validity: green here, yellow elsewhere-valid, red stale, purple never seen, blue sky; darker = farther");
}

nlohmann::json IBL::FollowJson() const
{
	nlohmann::json j;
	j["follow_position"] = followPosition;
	j["forget_colour_from_other_rooms"] = followLocal;
	j["fill_never_seen"] = fillNeverSeen;
	j["local_active"] = FollowLocalActive();
	j["measuring"] = FollowDebugWanted();
	j["frames_since_reading"] = followReadoutFrame != 0 ? static_cast<int64_t>(shFrame - followReadoutFrame) : -1;
	static constexpr const char* kProbeKeys[2] = { "env_probe", "sky_probe" };
	for (int p = 0; p < 2; ++p) {
		const auto& r = followReadout[p];
		if (!r.valid)
			continue;
		auto entry = [](const float a_rgb[3], float a_total) {
			const float l = FollowLuminance(a_rgb);
			return nlohmann::json{ { "rgb", { a_rgb[0], a_rgb[1], a_rgb[2] } }, { "luminance", l }, { "share", l / std::max(a_total, 1e-9f) },
				{ "r_over_b", FollowWarmth(a_rgb) } };
		};
		const float total = FollowLuminance(r.total);
		nlohmann::json e;
		e["total"] = entry(r.total, total);
		e["valid_sphere_share"] = r.coverage;
		for (int k = 0; k < 5; ++k)
			e["sources"][kFollowPartKeys[k]] = entry(r.parts[k], total);
		for (int g = 0; g < 3; ++g)
			e["directions"][kFollowGroupKeys[g]] = entry(r.groups[g], total);
		e["level"] = { { "rgb", { r.level[0], r.level[1], r.level[2] } }, { "valid", r.levelValid } };
		e["output_l0_mean"] = entry(r.output, FollowLuminance(r.output));
		j[kProbeKeys[p]] = std::move(e);
	}
	return j;
}

std::string IBL::DescribeForTrace() const
{
	std::string text = std::format("IBL follow position {}, forget colour from other rooms {}, fill never seen {}", followPosition ? "on" : "off",
		followLocal ? "on" : "off", fillNeverSeen ? "on" : "off");
	const auto& r = followReadout[0];
	if (r.valid && followReadoutFrame != 0 && shFrame - followReadoutFrame < 120u) {
		const float total = std::max(FollowLuminance(r.total), 1e-9f);
		text += std::format(" (env probe: luminance {:.4f}, R/B {:.2f}, valid {:.0f}%; here {:.0f}% / elsewhere {:.0f}% / stale {:.0f}% / never {:.0f}% / sky {:.0f}%; "
							"R/B up {:.2f} down {:.2f} horizontal {:.2f})",
			FollowLuminance(r.total), FollowWarmth(r.total), r.coverage * 100.0f, 100.0f * FollowLuminance(r.parts[0]) / total,
			100.0f * FollowLuminance(r.parts[1]) / total, 100.0f * FollowLuminance(r.parts[2]) / total, 100.0f * FollowLuminance(r.parts[3]) / total,
			100.0f * FollowLuminance(r.parts[4]) / total, FollowWarmth(r.groups[0]), FollowWarmth(r.groups[1]), FollowWarmth(r.groups[2]));
	} else {
		text += " (no readout: tick Image Based Lighting > Diagnostics > Keep Measuring With Menu Closed)";
	}
	return text;
}
