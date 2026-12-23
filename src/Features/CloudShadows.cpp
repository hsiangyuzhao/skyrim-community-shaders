#include "CloudShadows.h"

#include "State.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CloudShadows::Settings,
	Opacity)

namespace
{
	bool HasFullSky()
	{
		const auto sky = globals::game::sky;
		return sky && sky->mode.get() == RE::Sky::Mode::kFull && sky->currentClimate;
	}
}

void CloudShadows::DrawSettings()
{
	ImGui::SliderFloat("Opacity", &settings.Opacity, 0.0f, 1.0f, "%.1f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"Higher values make cloud shadows darker.");
	}

	// The capture status shows only when the cloud picture is not current under a full sky: one orange line.
	if (loaded && HasFullSky() && !captureWindow.IsCurrent(globals::state->frameCount)) {
		ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Cloud shadows are off until the cloud picture is complete again");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"The cloud picture the shadows come from is redrawn one face per frame by the reflection cube. After a pause the shadows\n"
				"stay off until every face has been redrawn. In menus and under a sky without clouds that is expected.");
		}
	}
}

void CloudShadows::LoadSettings(json& o_json)
{
	settings = o_json;
}

void CloudShadows::SaveSettings(json& o_json)
{
	o_json = settings;
}

void CloudShadows::RestoreDefaultSettings()
{
	settings = {};
}

ID3D11ShaderResourceView* CloudShadows::ReflectionShadowSRV() const
{
	// An occlusion older than one cube of captures belongs to another sky, and so do the faces not yet redrawn in the first cube
	// after a gap: nothing until the window is current again (official #3331).
	if (!loaded || !texCubemapCloudOccCopy || !HasFullSky())
		return nullptr;
	if (!captureWindow.IsCurrent(globals::state->frameCount))
		return nullptr;
	return texCubemapCloudOccCopy->srv.get();
}

void CloudShadows::BindOcclusion()
{
	ID3D11ShaderResourceView* srv = ReflectionShadowSRV();
	auto context = globals::d3d::context;
	context->PSSetShaderResources(25, 1, &srv);
	context->CSSetShaderResources(25, 1, &srv);
}

void CloudShadows::CheckResourcesSide(int side)
{
	static Util::FrameChecker frame_checker[6];
	if (!frame_checker[side].IsNewFrame())
		return;

	auto context = globals::d3d::context;

	float black[4] = { 0, 0, 0, 0 };
	context->ClearRenderTargetView(cubemapCloudOccRTVs[side], black);
	occlusionChanged = true;
}

void CloudShadows::SkyShaderHacks()
{
	if (!overrideSky)
		return;
	overrideSky = false;

	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	auto reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS];

	// render targets
	ID3D11RenderTargetView* rtvs[3] = {};
	ID3D11DepthStencilView* dsv = nullptr;
	context->OMGetRenderTargets(3, rtvs, &dsv);

	int side = -1;
	for (int i = 0; i < 6; ++i)
		if (rtvs[0] == reflections.cubeSideRTV[i]) {
			side = i;
			break;
		}

	if (side >= 0) {
		CheckResourcesSide(side);

		ID3D11RenderTargetView* captureRTVs[4] = { rtvs[0], rtvs[1], rtvs[2], cubemapCloudOccRTVs[side] };
		context->OMSetRenderTargets(4, captureRTVs, nullptr);

		float blendFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		UINT sampleMask = 0xffffffff;

		context->OMSetBlendState(cloudShadowBlendState, blendFactor, sampleMask);
		// (#2872) Make the engine re-apply its own targets and blend state on the next draw
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);

		auto cubemapDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kCUBEMAP_REFLECTIONS];
		context->PSSetShaderResources(17, 1, &cubemapDepth.depthSRV);

		captureWindow.Record(globals::state->frameCount);  // (#3331)
		occlusionChanged = true;                           // (#3166)
	}

	// Release the references OMGetRenderTargets added
	for (int i = 0; i < 3; ++i) {
		if (rtvs[i])
			rtvs[i]->Release();
	}
	if (dsv)
		dsv->Release();
}

int CloudShadows::FindCloudLayer(RE::BSRenderPass* Pass) const
{
	auto sky = globals::game::sky;
	if (!sky || !sky->clouds)
		return -1;

	// Slots past numLayers can still hold a previous weather's cloud geometry
	const int layerCount = std::min(static_cast<int>(sky->clouds->numLayers), kMaxCloudLayers);
	for (int i = 0; i < layerCount; i++) {
		if (sky->clouds->clouds[i].get() == Pass->geometry)
			return i;
	}
	return -1;
}

void CloudShadows::ModifySky(RE::BSRenderPass* Pass)
{
	auto shadowState = globals::game::shadowState;

	GET_INSTANCE_MEMBER(cubeMapRenderTarget, shadowState);

	auto skyProperty = static_cast<const RE::BSSkyShaderProperty*>(Pass->shaderProperty);
	if (skyProperty->uiSkyObjectType != RE::BSSkyShaderProperty::SkyObject::SO_CLOUDS)
		return;

	const bool reflection = cubeMapRenderTarget == RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS;
	if (FindCloudLayer(Pass) < 0)
		return;

	occlusionClearedWithoutClouds = false;  // (#2904) a cloud layer draws again
	if (reflection)                         // the main view does not write the occlusion
		overrideSky = true;
}

void CloudShadows::ReflectionsPrepass()
{
	if (reflectionsPrepassFrame.IsNewFrame()) {
		if (!HasFullSky())
			return;

		auto context = globals::d3d::context;

		// (#2872) No cloud layer draws, so nothing would overwrite the last weather's occlusion
		auto clouds = globals::game::sky->clouds;
		if (!clouds || clouds->numLayers == 0) {
			if (!occlusionClearedWithoutClouds) {
				float black[4] = { 0, 0, 0, 0 };
				for (auto* rtv : cubemapCloudOccRTVs)
					context->ClearRenderTargetView(rtv, black);
				occlusionClearedWithoutClouds = true;
				occlusionChanged = true;
			}
		} else {
			occlusionClearedWithoutClouds = false;
		}

		// (#3166) Copy only when a face changed
		if (std::exchange(occlusionChanged, false))
			context->CopyResource(texCubemapCloudOccCopy->resource.get(), texCubemapCloudOcc->resource.get());

		BindOcclusion();
	}
}

void CloudShadows::EarlyPrepass()
{
	// The reflection cube (this frame's face included) was rendered before the main view; draws outside the reflection pass read
	// t25 too. Copy only when a face changed, and only while the capture window is current (official #3331, #3166).
	if (captureWindow.IsCurrent(globals::state->frameCount) && std::exchange(occlusionChanged, false))
		globals::d3d::context->CopyResource(texCubemapCloudOccCopy->resource.get(), texCubemapCloudOcc->resource.get());

	BindOcclusion();
}

void CloudShadows::SetupResources()
{
	auto renderer = globals::game::renderer;
	auto device = globals::d3d::device;

	{
		auto reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS];

		D3D11_TEXTURE2D_DESC texDesc{};
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};

		reflections.texture->GetDesc(&texDesc);
		reflections.SRV->GetDesc(&srvDesc);

		texDesc.Format = srvDesc.Format = DXGI_FORMAT_R8_UNORM;

		texCubemapCloudOcc = std::make_unique<Texture2D>(texDesc);
		texCubemapCloudOcc->CreateSRV(srvDesc);

		for (int i = 0; i < 6; ++i) {
			reflections.cubeSideRTV[i]->GetDesc(&rtvDesc);
			rtvDesc.Format = texDesc.Format;
			DX::ThrowIfFailed(device->CreateRenderTargetView(texCubemapCloudOcc->resource.get(), &rtvDesc, cubemapCloudOccRTVs + i));
		}

		texCubemapCloudOccCopy = std::make_unique<Texture2D>(texDesc);
		texCubemapCloudOccCopy->CreateSRV(srvDesc);

		for (int i = 0; i < 6; ++i) {
			reflections.cubeSideRTV[i]->GetDesc(&rtvDesc);
			rtvDesc.Format = texDesc.Format;
			DX::ThrowIfFailed(device->CreateRenderTargetView(texCubemapCloudOccCopy->resource.get(), &rtvDesc, cubemapCloudOccCopyRTVs + i));
		}
	}
	{
		D3D11_BLEND_DESC blendDesc = {};
		blendDesc.AlphaToCoverageEnable = false;
		blendDesc.IndependentBlendEnable = false;

		blendDesc.RenderTarget[0].BlendEnable = true;
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;

		DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, &cloudShadowBlendState));
	}
}

void CloudShadows::Hooks::BSSkyShader_SetupMaterial::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::cloudShadows.ModifySky(Pass);
	func(This, Pass, RenderFlags);
}
