#include "CloudShadows.h"

#include "ShaderCache.h"
#include "State.h"
#include "Features/Upscaling/WorldCamera.h"
#include "Utils/ViewHistory.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	CloudShadows::Settings,
	Opacity)

void CloudShadows::DrawSettings()
{
	ImGui::SliderFloat("Opacity", &settings.Opacity, 0.0f, 1.0f, "%.1f");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"Higher values make cloud shadows darker.");
	}

	// (48o) Capture Clouds from the Main View (48n, official CS PR #3166) is always on. The capture status shows only when the
	// cloud picture is stale: one orange line.
	const uint32_t age = FramesSinceCapture();
	if (age != UINT32_MAX && age > kCaptureMaxAgeFrames) {
		ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Cloud shadows are off: the cloud picture is %u frames old", age);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"The cloud picture the shadows come from was not updated for a while, so cloud shadows are off until the next update.\n"
				"Indoors, in menus and under a sky without clouds that is expected. Outdoors under clouds it should not stay.");
		}
	}
	if (viewCaptureShaderMissing)
		ImGui::TextDisabled("Main-view capture: waiting for its shader to compile");

	// (54q-clouddiag) Diagnostics: observation only. The per-frame record is always written to the log ([CloudOccDiag]).
	if (ImGui::TreeNodeEx("Diagnostics")) {
		ImGui::Checkbox("Freeze Cloud Shadow Cube", &diagFreezeOcc);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"Diagnostic, off by default, not saved. While on, the cloud shadow cube is neither cleared nor redrawn and is always bound\n"
				"(the stale cutoff is ignored), so the ground and the clouds read one still picture. Turn it off to resume.");
		}
		std::string lastAnomaly;
		{
			std::scoped_lock l(diagSummaryLock);
			lastAnomaly = diagLastSummary;
		}
		ImGui::Text("Anomaly frames: %llu of %llu", static_cast<unsigned long long>(diagTotals.anomalyFrames), static_cast<unsigned long long>(diagTotals.frames));
		const uint32_t diagAge = FramesSinceCapture();
		if (diagAge == UINT32_MAX)
			ImGui::Text("Frames since capture: none yet | Frozen: %s", diagFreezeOcc ? "yes" : "no");
		else
			ImGui::Text("Frames since capture: %u | Frozen: %s", diagAge, diagFreezeOcc ? "yes" : "no");
		ImGui::TextWrapped("Last anomaly: %s", lastAnomaly.empty() ? "none" : lastAnomaly.c_str());
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Anomaly lines are written to CommunityShaders.log with the prefix [CloudOccDiag], whatever this switch is set to.");
		}
		ImGui::TreePop();
	}
}

void CloudShadows::LoadSettings(json& o_json)
{
	// (48o) The 48n "CaptureFromView" key is ignored (the capture is always on); it is dropped on the next save.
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

uint32_t CloudShadows::FramesSinceCapture() const
{
	if (lastReflectionsCaptureFrame == UINT32_MAX && lastViewCaptureFrame == UINT32_MAX)
		return UINT32_MAX;
	return globals::state->frameCount - lastCaptureFrame;
}

ID3D11ShaderResourceView* CloudShadows::ReflectionShadowSRV() const
{
	// (53o) RT reflections' off-screen shading: the same copy and the same conditions as EarlyPrepass's binding.
	if (!loaded || !texCubemapCloudOccCopy || !globals::game::sky || globals::game::sky->mode.get() != RE::Sky::Mode::kFull || !globals::game::sky->currentClimate)
		return nullptr;
	if (!diagFreezeOcc && FramesSinceCapture() > kCaptureMaxAgeFrames)
		return nullptr;
	return texCubemapCloudOccCopy->srv.get();
}

void CloudShadows::CheckResourcesSide(int side)
{
	static Util::FrameChecker frame_checker[6];
	if (!frame_checker[side].IsNewFrame())
		return;

	DiagCur().reflClearedMask |= 1u << side;
	auto context = globals::d3d::context;

	float black[4] = { 0, 0, 0, 0 };
	context->ClearRenderTargetView(cubemapCloudOccRTVs[side], black);
}

void CloudShadows::SkyShaderHacks()
{
	if (overrideSky) {
		auto renderer = globals::game::renderer;
		auto context = globals::d3d::context;

		auto reflections = renderer->GetRendererData().cubemapRenderTargets[RE::RENDER_TARGET_CUBEMAP::kREFLECTIONS];

		// render targets
		ID3D11RenderTargetView* rtvs[4];
		ID3D11DepthStencilView* dsv;
		context->OMGetRenderTargets(3, rtvs, &dsv);

		int side = -1;
		for (int i = 0; i < 6; ++i)
			if (rtvs[0] == reflections.cubeSideRTV[i]) {
				side = i;
				break;
			}
		if (side == -1) {
			DiagCur().reflNoSide++;
			return;
		}

		// (54q-clouddiag) Frozen: no clear and a null fourth target (the pixel shader's occlusion output is discarded).
		if (!diagFreezeOcc)
			CheckResourcesSide(side);

		rtvs[3] = diagFreezeOcc ? nullptr : cubemapCloudOccRTVs[side];
		context->OMSetRenderTargets(4, rtvs, nullptr);

		float blendFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		UINT sampleMask = 0xffffffff;

		context->OMSetBlendState(cloudShadowBlendState, blendFactor, sampleMask);

		auto cubemapDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kCUBEMAP_REFLECTIONS];
		context->PSSetShaderResources(17, 1, &cubemapDepth.depthSRV);

		// Release COM objects to prevent memory leaks
		for (int i = 0; i < 3; ++i) {
			if (rtvs[i])
				rtvs[i]->Release();
		}
		if (dsv)
			dsv->Release();

		overrideSky = false;
		if (diagFreezeOcc) {
			DiagCur().frozenSkip++;
			return;
		}
		lastCaptureFrame = lastReflectionsCaptureFrame = globals::state->frameCount;  // (48n)
		DiagCur().reflDrawn[side]++;
		diagFaceWritten[side] = globals::state->frameCount;
	}
}

void CloudShadows::ModifySky(RE::BSRenderPass* Pass)
{
	auto shadowState = globals::game::shadowState;

	GET_INSTANCE_MEMBER(cubeMapRenderTarget, shadowState);

	auto skyProperty = static_cast<const RE::BSSkyShaderProperty*>(Pass->shaderProperty);
	if (skyProperty->uiSkyObjectType != RE::BSSkyShaderProperty::SkyObject::SO_CLOUDS)
		return;

	if (cubeMapRenderTarget == RE::RENDER_TARGETS_CUBEMAP::kREFLECTIONS) {
		DiagCur().reflSkyLayers++;
		overrideSky = true;
		return;
	}

	// (48n) A main-view cloud layer: capture it when the reflection pass did not capture this frame.
	const auto state = globals::state;
	auto& diag = DiagCur();
	diag.skyLayers++;
	if (globals::game::isVR || !state->inWorld) {
		diag.skipNotWorld++;
		return;
	}
	if (lastReflectionsCaptureFrame == state->frameCount) {
		diag.skipReflDone++;
		return;
	}
	if (mapMenuCheckedFrame != state->frameCount) {
		mapMenuCheckedFrame = state->frameCount;
		mapMenuOpen = globals::game::ui && globals::game::ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
	}
	if (mapMenuOpen) {
		diag.skipMap++;
		return;
	}
	if (viewCapturePending)
		diag.pendingOverwritten++;
	viewCapturePending = true;
	captureGeometry = Pass->geometry;
}

void CloudShadows::CaptureFromViewIfPending()
{
	if (!viewCapturePending)
		return;
	viewCapturePending = false;

	auto& diag = DiagCur();
	if (diagFreezeOcc) {  // (54q-clouddiag) frozen: no clear, no redraw
		captureGeometry = nullptr;
		diag.frozenSkip++;
		return;
	}

	auto* geometry = std::exchange(captureGeometry, nullptr);
	auto* triShape = geometry ? geometry->AsTriShape() : nullptr;
	if (!triShape) {
		diag.earlyNoTri++;
		return;
	}
	const UINT indexCount = 3u * triShape->GetTrishapeRuntimeData().triangleCount;
	if (!indexCount) {
		diag.earlyIndex0++;
		return;
	}

	auto context = globals::d3d::context;
	winrt::com_ptr<ID3D11Buffer> indexBuffer;
	DXGI_FORMAT indexFormat = DXGI_FORMAT_UNKNOWN;
	UINT indexOffset = 0;
	context->IAGetIndexBuffer(indexBuffer.put(), &indexFormat, &indexOffset);
	if (!indexBuffer) {
		diag.earlyNoIndexBuf++;
		return;
	}

	// The bound sky vertex shader's capture variant, null until the shader cache has compiled it.
	const auto state = globals::state;
	if (!state->currentShader || state->currentShader->shaderType.get() != RE::BSShader::Type::Sky) {
		diag.earlyNotSky++;
		return;
	}
	constexpr auto captureFlag = static_cast<uint32_t>(SIE::ShaderCache::SkyShaderFlags::CloudShadowsCapture);
	auto* captureShader = globals::shaderCache->GetVertexShader(*state->currentShader, state->modifiedVertexDescriptor | captureFlag);
	viewCaptureShaderMissing = captureShader == nullptr;
	if (!captureShader) {
		diag.earlyNoVS++;
		return;
	}
	auto* captureVS = reinterpret_cast<ID3D11VertexShader*>(captureShader->shader);

	const uint32_t frame = state->frameCount;
	float black[4] = { 0, 0, 0, 0 };
	if (viewCaptureFrame != frame) {
		viewCaptureFrame = frame;
		for (uint32_t i = 0; i < kCaptureFacesPerFrame; i++) {
			const uint32_t face = (frame % kCaptureFramesPerCube) * kCaptureFacesPerFrame + i;
			viewCaptureFaces[i] = face;
			diag.mainClearedMask |= 1u << face;
			context->ClearRenderTargetView(cubemapCloudOccRTVs[face], black);
		}
	}

	ID3D11RenderTargetView* savedRTVs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
	ID3D11DepthStencilView* savedDSV = nullptr;
	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, &savedDSV);
	ID3D11BlendState* savedBlendState = nullptr;
	float savedBlendFactor[4] = {};
	UINT savedSampleMask = 0;
	context->OMGetBlendState(&savedBlendState, savedBlendFactor, &savedSampleMask);
	ID3D11RasterizerState* savedRasterizerState = nullptr;
	context->RSGetState(&savedRasterizerState);
	D3D11_VIEWPORT savedViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
	UINT savedViewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	context->RSGetViewports(&savedViewportCount, savedViewports);
	ID3D11VertexShader* savedVS = nullptr;
	context->VSGetShader(&savedVS, nullptr, nullptr);
	ID3D11Buffer* savedFaceCB = nullptr;
	context->VSGetConstantBuffers(kCaptureFaceSlot, 1, &savedFaceCB);

	D3D11_TEXTURE2D_DESC desc{};
	texCubemapCloudOcc->resource->GetDesc(&desc);
	const D3D11_VIEWPORT viewport = { 0.0f, 0.0f, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0.0f, 1.0f };
	context->RSSetViewports(1, &viewport);
	context->RSSetState(captureRasterizerState.get());
	const float blendFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
	context->OMSetBlendState(cloudShadowBlendState, blendFactor, 0xffffffff);
	context->VSSetShader(captureVS, nullptr, 0);

	for (const uint32_t face : viewCaptureFaces) {
		ID3D11Buffer* faceCB = captureFaceCBs[face].get();
		context->VSSetConstantBuffers(kCaptureFaceSlot, 1, &faceCB);
		// The occlusion is the pixel shader's fourth target; null targets discard its other outputs.
		ID3D11RenderTargetView* captureRTVs[4] = { nullptr, nullptr, nullptr, cubemapCloudOccRTVs[face] };
		context->OMSetRenderTargets(4, captureRTVs, nullptr);
		context->DrawIndexed(indexCount, 0, 0);
		diag.mainDrawn[face]++;
		diagFaceWritten[face] = frame;
	}
	diag.capturedLayers++;
	lastCaptureFrame = lastViewCaptureFrame = frame;

	context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, savedRTVs, savedDSV);
	context->OMSetBlendState(savedBlendState, savedBlendFactor, savedSampleMask);
	context->RSSetState(savedRasterizerState);
	context->RSSetViewports(savedViewportCount, savedViewports);
	context->VSSetShader(savedVS, nullptr, 0);
	context->VSSetConstantBuffers(kCaptureFaceSlot, 1, &savedFaceCB);

	for (auto* rtv : savedRTVs) {
		if (rtv)
			rtv->Release();
	}
	for (IUnknown* object : std::initializer_list<IUnknown*>{ savedDSV, savedBlendState, savedRasterizerState, savedVS, savedFaceCB }) {
		if (object)
			object->Release();
	}
}

void CloudShadows::ReflectionsPrepass()
{
	Util::FrameChecker frameChecker;
	if (frameChecker.IsNewFrame()) {
		if ((globals::game::sky->mode.get() != RE::Sky::Mode::kFull) ||
			!globals::game::sky->currentClimate)
			return;

		auto context = globals::d3d::context;

		context->CopyResource(texCubemapCloudOccCopy->resource.get(), texCubemapCloudOcc->resource.get());

		ID3D11ShaderResourceView* srv = texCubemapCloudOccCopy->srv.get();
		context->PSSetShaderResources(25, 1, &srv);
		context->CSSetShaderResources(25, 1, &srv);
	}
}

void CloudShadows::EarlyPrepass()
{
	DiagBeginFrame();  // (54q-clouddiag) the one frame boundary: settles the previous frame's record, snapshots this one

	if ((globals::game::sky->mode.get() != RE::Sky::Mode::kFull) ||
		!globals::game::sky->currentClimate)
		return;

	auto context = globals::d3d::context;

	// (48n) The main view writes the live occlusion later this frame (the sky draws after the opaque pass), so this
	// frame's draws read a copy; an occlusion older than kCaptureMaxAgeFrames belongs to another sky and is not bound.
	const uint32_t age = FramesSinceCapture();
	const bool current = diagFreezeOcc || age <= kCaptureMaxAgeFrames;  // (54q-clouddiag) frozen: the stale cutoff is ignored
	DiagCur().bound = current ? 1 : 2;
	if (current)
		context->CopyResource(texCubemapCloudOccCopy->resource.get(), texCubemapCloudOcc->resource.get());
	ID3D11ShaderResourceView* srv = current ? texCubemapCloudOccCopy->srv.get() : nullptr;
	context->PSSetShaderResources(25, 1, &srv);
	context->CSSetShaderResources(25, 1, &srv);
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
	{
		// (48n) A face projection can flip the winding the engine culls by, so the main-view capture culls nothing.
		D3D11_RASTERIZER_DESC rasterizerDesc = {};
		rasterizerDesc.FillMode = D3D11_FILL_SOLID;
		rasterizerDesc.CullMode = D3D11_CULL_NONE;
		rasterizerDesc.DepthClipEnable = true;
		DX::ThrowIfFailed(device->CreateRasterizerState(&rasterizerDesc, captureRasterizerState.put()));
	}
	{
		// CreateBuffer reads the whole ByteWidth, which ConstantBufferDesc rounds up.
		struct CaptureFace
		{
			uint32_t index;
			uint32_t pad[15];
		};
		static_assert(sizeof(CaptureFace) == GetCBufferSize(sizeof(CaptureFace)));

		for (uint32_t face = 0; face < 6; ++face) {
			const CaptureFace data = { face, {} };
			D3D11_BUFFER_DESC cbDesc = ConstantBufferDesc<CaptureFace>(false);
			cbDesc.Usage = D3D11_USAGE_IMMUTABLE;
			cbDesc.CPUAccessFlags = 0;
			const D3D11_SUBRESOURCE_DATA initData = { &data, 0, 0 };
			DX::ThrowIfFailed(device->CreateBuffer(&cbDesc, &initData, captureFaceCBs[face].put()));
		}
	}
}

// ---- (54q-clouddiag) Observation only ----

CloudShadows::DiagFrame& CloudShadows::DiagCur()
{
	const uint32_t frame = globals::state->frameCount;
	if (diagCur.frame != frame) {
		if (diagCur.frame != UINT32_MAX)
			DiagSettle(diagCur);
		diagCur = {};
		diagCur.frame = frame;
	}
	return diagCur;
}

void CloudShadows::DiagBeginFrame()
{
	auto& d = DiagCur();
	d.snapped = true;
	d.age = FramesSinceCapture();
	const auto vh = Util::ViewHistory::ThisFrame();
	if (vh.frame == globals::state->frameCount) {
		d.vhBits = vh.bits;
		d.vhReasons = vh.reasons;
	}
	// The same world camera ViewHistory reads (read only): turn since the previous frame's snapshot, in degrees.
	const auto camera = UpscalingCamera::GetWorldCamera();
	const float pos[3] = { camera.posAdjust.x, camera.posAdjust.y, camera.posAdjust.z };
	float fwd[3] = { camera.viewInverse._31, camera.viewInverse._32, camera.viewInverse._33 };
	const float len = std::sqrt(fwd[0] * fwd[0] + fwd[1] * fwd[1] + fwd[2] * fwd[2]);
	for (float& v : fwd)
		v /= std::max(len, 1e-6f);
	const bool valid = std::isfinite(pos[0]) && std::isfinite(pos[1]) && std::isfinite(pos[2]) && std::isfinite(fwd[0]);
	if (valid && diagPrevCamValid) {
		const float c = fwd[0] * diagPrevFwd[0] + fwd[1] * diagPrevFwd[1] + fwd[2] * diagPrevFwd[2];
		d.turnDeg = std::acos(std::clamp(c, -1.0f, 1.0f)) * 57.29578f;
		const float dx = pos[0] - diagPrevPos[0], dy = pos[1] - diagPrevPos[1], dz = pos[2] - diagPrevPos[2];
		d.movedUnits = std::sqrt(dx * dx + dy * dy + dz * dz);
	}
	diagPrevCamValid = valid;
	if (valid) {
		std::copy(std::begin(fwd), std::end(fwd), diagPrevFwd);
		std::copy(std::begin(pos), std::end(pos), diagPrevPos);
	}
}

void CloudShadows::DiagSettle(const DiagFrame& f)
{
	constexpr float kFastTurnDeg = 15.0f;
	constexpr uint32_t kMaxAnomalyLines = 4000;
	auto& t = diagTotals;
	++t.frames;

	uint32_t mainDrawnTotal = 0, reflDrawnTotal = 0, clearNoDrawMask = 0;
	for (uint32_t i = 0; i < 6; ++i) {
		mainDrawnTotal += f.mainDrawn[i];
		reflDrawnTotal += f.reflDrawn[i];
		if (((f.mainClearedMask >> i) & 1u) && f.mainDrawn[i] == 0)
			clearNoDrawMask |= 1u << i;
		if (((f.reflClearedMask >> i) & 1u) && f.reflDrawn[i] == 0)
			clearNoDrawMask |= 1u << i;
	}
	const uint32_t earlyTotal = f.earlyNoTri + f.earlyIndex0 + f.earlyNoIndexBuf + f.earlyNotSky + f.earlyNoVS;
	const int source = (reflDrawnTotal ? 1 : 0) | (mainDrawnTotal ? 2 : 0);
	const uint32_t lost = f.skyLayers > f.capturedLayers + f.skipReflDone + f.skipNotWorld + f.skipMap + f.frozenSkip ? f.skyLayers - (f.capturedLayers + f.skipReflDone + f.skipNotWorld + f.skipMap + f.frozenSkip) : 0;

	// A face last written exactly kCaptureMaxAgeFrames + 1 frames ago crossed the age the readers tolerate (flagged once per crossing).
	bool staleFace = false;
	uint32_t faceAge[6];
	for (uint32_t i = 0; i < 6; ++i) {
		faceAge[i] = diagFaceWritten[i] == UINT32_MAX ? UINT32_MAX : f.frame - diagFaceWritten[i];
		staleFace |= faceAge[i] == kCaptureMaxAgeFrames + 1;
	}

	std::string flags;
	auto flag = [&](bool on, const char* name) {
		if (on) {
			if (!flags.empty())
				flags += ',';
			flags += name;
		}
	};
	flag(clearNoDrawMask != 0, "CLEAR_NO_DRAW");
	const bool layerChange = diagPrevSkyLayers != UINT32_MAX && f.skyLayers != diagPrevSkyLayers;
	flag(layerChange, "LAYERS_CHANGED");
	flag(earlyTotal != 0, "EARLY_RETURN");
	flag(lost != 0, "LAYER_LOST");
	flag(f.reflNoSide != 0, "REFL_NO_SIDE");
	const bool timeoutOff = f.bound == 2 && diagPrevBound == 1;
	const bool timeoutOn = f.bound == 1 && diagPrevBound == 2;
	flag(timeoutOff, "TIMEOUT_OFF");
	flag(timeoutOn, "TIMEOUT_RESTORED");
	const bool cut = (f.vhBits & Util::ViewHistory::kCut) != 0;
	flag(cut, "CAMERA_CUT");
	flag(!cut && f.vhBits != 0, "VH_EVENT");
	const bool srcSwitch = source != 0 && diagPrevSource > 0 && source != diagPrevSource;
	flag(srcSwitch, "SOURCE_SWITCH");
	flag(staleFace, "FACE_STALE");
	const bool anomaly = !flags.empty();
	const bool fastTurn = f.turnDeg > kFastTurnDeg;
	flag(fastTurn, "FAST_TURN");

	t.skyLayersSum += f.skyLayers;
	t.capturedSum += f.capturedLayers;
	t.reflFrames += reflDrawnTotal ? 1 : 0;
	t.mainFrames += mainDrawnTotal ? 1 : 0;
	t.lostLayers += lost;
	t.clearNoDraw += clearNoDrawMask ? 1 : 0;
	t.layerChange += layerChange ? 1 : 0;
	t.earlyReturns += earlyTotal;
	t.timeoutOff += timeoutOff ? 1 : 0;
	t.timeoutOn += timeoutOn ? 1 : 0;
	t.cuts += cut ? 1 : 0;
	t.srcSwitch += srcSwitch ? 1 : 0;
	t.staleFace += staleFace ? 1 : 0;
	if (anomaly)
		++t.anomalyFrames;
	else if (fastTurn)
		++t.fastTurnFrames;

	if (!flags.empty()) {
		auto faces = [](const uint32_t clearedMask, const uint32_t (&drawn)[6]) {
			std::string s;
			for (uint32_t i = 0; i < 6; ++i)
				if (((clearedMask >> i) & 1u) || drawn[i])
					s += std::format("{}{}:{}{}", s.empty() ? "" : " ", i, drawn[i], ((clearedMask >> i) & 1u) ? "" : "(noclear)");
			return s.empty() ? std::string("-") : s;
		};
		const std::string line = std::format(
			"[CloudOccDiag] f={} flags={} | main: sky={} cap={} faces[{}] skip(refl={} notworld={} map={}) early(notri={} idx0={} noib={} notsky={} novs={} overwritten={}) | "
			"refl: sky={} faces[{}] noside={} | src={} age={} bound={} frozen={}{} | vh=0x{:X}{} turn={:.1f}deg moved={:.1f} | faceAge[{} {} {} {} {} {}]",
			f.frame, flags, f.skyLayers, f.capturedLayers, faces(f.mainClearedMask, f.mainDrawn), f.skipReflDone, f.skipNotWorld, f.skipMap,
			f.earlyNoTri, f.earlyIndex0, f.earlyNoIndexBuf, f.earlyNotSky, f.earlyNoVS, f.pendingOverwritten,
			f.reflSkyLayers, faces(f.reflClearedMask, f.reflDrawn), f.reflNoSide,
			source == 3 ? "both" : source == 2 ? "main" : source == 1 ? "refl" : "none",
			f.age == UINT32_MAX ? -1 : static_cast<int64_t>(f.age), f.bound == 1 ? "bound" : f.bound == 2 ? "NULL" : "n/a", diagFreezeOcc ? 1 : 0, f.snapped ? "" : " (no EarlyPrepass snapshot)",
			f.vhBits, f.vhReasons.empty() ? "" : std::format(" ({})", f.vhReasons), f.turnDeg, f.movedUnits,
			static_cast<int64_t>(faceAge[0] == UINT32_MAX ? -1 : faceAge[0]), static_cast<int64_t>(faceAge[1] == UINT32_MAX ? -1 : faceAge[1]),
			static_cast<int64_t>(faceAge[2] == UINT32_MAX ? -1 : faceAge[2]), static_cast<int64_t>(faceAge[3] == UINT32_MAX ? -1 : faceAge[3]),
			static_cast<int64_t>(faceAge[4] == UINT32_MAX ? -1 : faceAge[4]), static_cast<int64_t>(faceAge[5] == UINT32_MAX ? -1 : faceAge[5]));
		if (anomaly) {
			std::scoped_lock l(diagSummaryLock);
			diagLastSummary = std::format("f={} {} (sky={} cap={} src={} turn={:.0f}deg)", f.frame, flags, f.skyLayers, f.capturedLayers,
				source == 3 ? "both" : source == 2 ? "main" : source == 1 ? "refl" : "none", f.turnDeg);
		}
		if (t.linesWritten < kMaxAnomalyLines) {
			++t.linesWritten;
			logger::info("{}", line);
		} else if (!t.truncated) {
			t.truncated = true;
			logger::info("[CloudOccDiag] anomaly line limit ({}) reached: further frames are only counted in the 300-frame summaries", kMaxAnomalyLines);
		}
	}

	if (t.frames % 300 == 0) {
		logger::info(
			"[CloudOccDiag] summary frames={} anomalyFrames={} fastTurnFrames={} lines={}{} | sky={} captured={} lost={} reflFrames={} mainFrames={} | "
			"clearNoDraw={} layersChanged={} earlyReturns={} timeoutOff={} timeoutRestored={} cuts={} srcSwitch={} faceStale={} | frozen={}",
			t.frames, t.anomalyFrames, t.fastTurnFrames, t.linesWritten, t.truncated ? " (truncated)" : "", t.skyLayersSum, t.capturedSum, t.lostLayers,
			t.reflFrames, t.mainFrames, t.clearNoDraw, t.layerChange, t.earlyReturns, t.timeoutOff, t.timeoutOn, t.cuts, t.srcSwitch, t.staleFace,
			diagFreezeOcc ? 1 : 0);
	}

	diagPrevSkyLayers = f.skyLayers;
	if (source != 0)
		diagPrevSource = source;
	if (f.bound != 0)
		diagPrevBound = f.bound;
}

void CloudShadows::Hooks::BSSkyShader_SetupMaterial::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::cloudShadows.ModifySky(Pass);
	func(This, Pass, RenderFlags);
}
