#include "CloudShadows.h"

#include "EngineFixes/WaterReflectionCubemapFix.h"
#include "State.h"
#include "Features/Upscaling/WorldCamera.h"
#include "Utils/ViewHistory.h"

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

	const char* FaceSourceName(int a_source)
	{
		return a_source == 2 ? "exterior" : a_source == 1 ? "water" : "none";
	}

	const char* ExteriorResultName(uint32_t a_result)
	{
		using R = WaterReflectionCubemapFix::ExteriorResult;
		switch (static_cast<R>(a_result)) {
		case R::kRendered:
			return "rendered";
		case R::kWaterRendered:
			return "water";
		case R::kNoFullSky:
			return "nofullsky";
		case R::kMapMenu:
			return "map";
		case R::kNoPlayerOrWater:
			return "noplayer";
		case R::kCreateFailed:
			return "createfailed";
		default:
			return "notrun";
		}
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
	if (loaded && HasFullSky() && !diagFreezeOcc && !captureWindow.IsCurrent(globals::state->frameCount)) {
		ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f), "Cloud shadows are off until the cloud picture is complete again");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"The cloud picture the shadows come from is redrawn one face per frame by the reflection cube. After a pause the shadows\n"
				"stay off until every face has been redrawn. In menus and under a sky without clouds that is expected.");
		}
	}

	// (54q-clouddiag) Diagnostics: observation only. The per-frame record is always written to the log ([CloudOccDiag]).
	if (ImGui::TreeNodeEx("Diagnostics")) {
		ImGui::Checkbox("Freeze Cloud Shadow Cube", &diagFreezeOcc);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text(
				"Diagnostic, off by default, not saved. While on, the cloud shadow cube is neither cleared nor redrawn and is always bound\n"
				"(the capture window is ignored), so the ground and the clouds read one still picture. Turn it off to resume.");
		}
		std::string lastAnomaly, lastReadback;
		{
			std::scoped_lock l(diagSummaryLock);
			lastAnomaly = diagLastSummary;
			lastReadback = diagReadbackLast;
		}
		ImGui::Text("Anomaly frames: %llu of %llu", static_cast<unsigned long long>(diagTotals.anomalyFrames), static_cast<unsigned long long>(diagTotals.frames));
		const uint32_t diagAge = FramesSinceCapture();
		const bool current = captureWindow.IsCurrent(globals::state->frameCount);
		if (diagAge == UINT32_MAX)
			ImGui::Text("Frames since capture: none yet | Window current: %s | Frozen: %s", current ? "yes" : "no", diagFreezeOcc ? "yes" : "no");
		else
			ImGui::Text("Frames since capture: %u | Window current: %s | Frozen: %s", diagAge, current ? "yes" : "no", diagFreezeOcc ? "yes" : "no");
		ImGui::Text("Outdoor reflection cube: %s | last check: %s",
			WaterReflectionCubemapFix::Installed() ? "installed" : "not installed",
			ExteriorResultName(static_cast<uint32_t>(WaterReflectionCubemapFix::LastExteriorResult())));
		ImGui::TextWrapped("Last anomaly: %s", lastAnomaly.empty() ? "none" : lastAnomaly.c_str());
		ImGui::TextWrapped("Last cube readback: %s", lastReadback.empty() ? "none yet" : lastReadback.c_str());
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Anomaly lines and readbacks are written to CommunityShaders.log with the prefix [CloudOccDiag], whatever this switch is set to.");
		}
		ImGui::TreePop();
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

uint32_t CloudShadows::FramesSinceCapture() const
{
	if (captureWindow.lastCaptureFrame == CloudCaptureWindow::kNeverCaptured)
		return UINT32_MAX;
	return globals::state->frameCount - captureWindow.lastCaptureFrame;
}

ID3D11ShaderResourceView* CloudShadows::ReflectionShadowSRV() const
{
	// An occlusion older than one cube of captures belongs to another sky, and so do the faces not yet redrawn in the first cube
	// after a gap: nothing until the window is current again (official #3331). Frozen (diagnostic): the window is ignored.
	if (!loaded || !texCubemapCloudOccCopy || !HasFullSky())
		return nullptr;
	if (!diagFreezeOcc && !captureWindow.IsCurrent(globals::state->frameCount))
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

	DiagCur().reflClearedMask |= 1u << side;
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
		// (54q-clouddiag) Frozen: no clear and a null fourth target (the pixel shader's occlusion output is discarded).
		if (!diagFreezeOcc)
			CheckResourcesSide(side);

		ID3D11RenderTargetView* captureRTVs[4] = { rtvs[0], rtvs[1], rtvs[2], diagFreezeOcc ? nullptr : cubemapCloudOccRTVs[side] };
		context->OMSetRenderTargets(4, captureRTVs, nullptr);

		float blendFactor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
		UINT sampleMask = 0xffffffff;

		context->OMSetBlendState(cloudShadowBlendState, blendFactor, sampleMask);
		// (#2872) Make the engine re-apply its own targets and blend state on the next draw
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_RENDERTARGET);
		globals::game::stateUpdateFlags->set(RE::BSGraphics::ShaderFlags::DIRTY_ALPHA_BLEND);

		auto cubemapDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kCUBEMAP_REFLECTIONS];
		context->PSSetShaderResources(17, 1, &cubemapDepth.depthSRV);

		auto& diag = DiagCur();
		if (diagFreezeOcc) {
			diag.frozenSkip++;
		} else {
			const uint32_t frame = globals::state->frameCount;
			captureWindow.Record(frame);  // (#3331)
			occlusionChanged = true;      // (#3166)
			const bool exterior = WaterReflectionCubemapFix::RenderingExterior();
			diag.reflDrawn[side]++;
			if (exterior)
				diag.reflExterior++;
			diagFaceWritten[side] = frame;
			diagFaceSource[side] = exterior ? 2 : 1;
			// (54q-cloudfix4) the capture point this face was drawn from: the hook's decision of this frame's reflection update
			if (diagLastOrigin.frame == frame) {
				diag.originFaceMask |= 1u << side;
				diag.faceOrigin[side] = diagLastOrigin;
				diagFaceOriginLast[side] = diagLastOrigin;
			}
		}
	} else {
		DiagCur().reflNoSide++;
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
	auto& diag = DiagCur();
	if (FindCloudLayer(Pass) < 0) {
		if (reflection)
			diag.reflUnmatched++;
		else
			diag.mainUnmatched++;
		return;
	}

	occlusionClearedWithoutClouds = false;  // (#2904) a cloud layer draws again
	if (reflection) {
		diag.reflSkyLayers++;
		overrideSky = true;
	} else {
		diag.mainLayers++;  // reference only: the main view does not write the occlusion
	}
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
			if (!occlusionClearedWithoutClouds && !diagFreezeOcc) {
				float black[4] = { 0, 0, 0, 0 };
				for (auto* rtv : cubemapCloudOccRTVs)
					context->ClearRenderTargetView(rtv, black);
				occlusionClearedWithoutClouds = true;
				occlusionChanged = true;
				DiagCur().clearedNoClouds = true;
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
	DiagBeginFrame();  // (54q-clouddiag) the one frame boundary: settles the previous frame's record, snapshots this one

	// The reflection cube (this frame's face included) was rendered before the main view; draws outside the reflection pass read
	// t25 too. Copy only when a face changed, and only while the capture window is current (official #3331, #3166).
	auto& diag = DiagCur();
	const bool current = captureWindow.IsCurrent(globals::state->frameCount);
	if (current && std::exchange(occlusionChanged, false)) {
		globals::d3d::context->CopyResource(texCubemapCloudOccCopy->resource.get(), texCubemapCloudOcc->resource.get());
		diag.copied = true;
	}
	diag.windowCurrent = current;
	diag.bound = diag.fullSky ? (ReflectionShadowSRV() ? 1 : 2) : 0;

	BindOcclusion();
	DiagReadback();  // (54q-cloudfix2) sampled, non-blocking readback of the live cube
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

		// (54q-cloudfix2) Diagnostics readback: one face of the mip the capture writes (the face RTVs' mip slice), created once.
		diagReadbackMips = texDesc.MipLevels ? texDesc.MipLevels : 1;
		diagReadbackMip = rtvDesc.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY ? rtvDesc.Texture2DArray.MipSlice : 0;
		D3D11_TEXTURE2D_DESC stagingDesc{};
		stagingDesc.Width = std::max(texDesc.Width >> diagReadbackMip, 1u);
		stagingDesc.Height = std::max(texDesc.Height >> diagReadbackMip, 1u);
		stagingDesc.MipLevels = 1;
		stagingDesc.ArraySize = 1;
		stagingDesc.Format = texDesc.Format;
		stagingDesc.SampleDesc = { 1, 0 };
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		DX::ThrowIfFailed(device->CreateTexture2D(&stagingDesc, nullptr, diagReadbackStaging.put()));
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

// ---- (54q-clouddiag) Observation only ----

void CloudShadows::DiagNoteCaptureOrigin(const RE::NiPoint3& a_eye, const RE::NiPoint3& a_dome, bool a_haveDome, const RE::NiPoint3& a_returned, bool a_fromDome)
{
	if (!globals::state)
		return;
	diagLastOrigin.frame = globals::state->frameCount;
	diagLastOrigin.eye = a_eye;
	diagLastOrigin.dome = a_dome;
	diagLastOrigin.returned = a_returned;
	diagLastOrigin.haveDome = a_haveDome;
	diagLastOrigin.fromDome = a_fromDome;
}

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
	const uint32_t frame = globals::state->frameCount;
	d.snapped = true;
	d.fullSky = HasFullSky();
	d.numLayers = (globals::game::sky && globals::game::sky->clouds) ? globals::game::sky->clouds->numLayers : 0;
	d.age = FramesSinceCapture();
	// The reflection cube renders in Main::RenderWaterEffects, before the main view: this frame's state is final here.
	d.exteriorResult = WaterReflectionCubemapFix::LastExteriorCheckFrame() == frame ? static_cast<uint32_t>(WaterReflectionCubemapFix::LastExteriorResult()) : 0;
	d.exteriorCube = WaterReflectionCubemapFix::LastExteriorFrame() == frame;
	d.waterCube = WaterReflectionCubemapFix::LastCubemapFrame() == frame && !d.exteriorCube;
	const auto vh = Util::ViewHistory::ThisFrame();
	if (vh.frame == frame) {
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

	// Per-face layer count: a face drawn this frame with fewer cloud layers than the main view drew is a lost layer.
	uint32_t reflDrawnTotal = 0, clearNoDrawMask = 0, lostFaceMask = 0, lost = 0;
	for (uint32_t i = 0; i < 6; ++i) {
		reflDrawnTotal += f.reflDrawn[i];
		if (((f.reflClearedMask >> i) & 1u) && f.reflDrawn[i] == 0)
			clearNoDrawMask |= 1u << i;
		if (f.reflDrawn[i] && f.mainLayers && f.reflDrawn[i] < f.mainLayers) {
			lostFaceMask |= 1u << i;
			lost += f.mainLayers - f.reflDrawn[i];
		}
	}
	const int source = reflDrawnTotal ? (f.reflExterior ? 2 : 1) : 0;
	const bool noCapture = f.snapped && f.fullSky && f.numLayers && !reflDrawnTotal && !diagFreezeOcc;

	// A face last written exactly kCaptureFramesPerCube + 1 frames ago crossed the age the capture window tolerates (flagged once per crossing).
	bool staleFace = false;
	uint32_t faceAge[6];
	for (uint32_t i = 0; i < 6; ++i) {
		faceAge[i] = diagFaceWritten[i] == UINT32_MAX ? UINT32_MAX : f.frame - diagFaceWritten[i];
		staleFace |= faceAge[i] == kCaptureFramesPerCube + 1;
	}

	// (54q-cloudfix4) Capture points: eye-to-dome distance of each face drawn this frame, and the spread of the capture points of the
	// faces that make up the current cube (each face's last write within the capture window): in world units, and relative to the
	// dome centre at each face's capture (what decides where the clouds land in the cube).
	float originDistMax = 0.0f, originDistSum = 0.0f;
	uint32_t originFaces = 0, originNoNote = 0, originFromDome = 0, originFromEye = 0, originOffsetFaces = 0;
	float originOffDome = 0.0f;
	for (uint32_t i = 0; i < 6; ++i) {
		if (!f.reflDrawn[i])
			continue;
		if (!((f.originFaceMask >> i) & 1u)) {
			++originNoNote;
			continue;
		}
		const auto& o = f.faceOrigin[i];
		const float dist = o.EyeDomeDistance();
		++originFaces;
		originDistSum += dist;
		originDistMax = std::max(originDistMax, dist);
		originOffDome = std::max(originOffDome, o.haveDome ? o.returned.GetDistance(o.dome) : 0.0f);
		(o.fromDome ? originFromDome : originFromEye)++;
		if (dist > kOriginOffsetUnits)
			++originOffsetFaces;
	}
	float originSpread = 0.0f, originRelSpread = 0.0f;
	uint32_t originCubeFaces = 0;
	for (uint32_t i = 0; i < 6; ++i) {
		const auto& a = diagFaceOriginLast[i];
		if (faceAge[i] > kCaptureFramesPerCube || a.frame == UINT32_MAX)
			continue;
		++originCubeFaces;
		for (uint32_t j = i + 1; j < 6; ++j) {
			const auto& b = diagFaceOriginLast[j];
			if (faceAge[j] > kCaptureFramesPerCube || b.frame == UINT32_MAX)
				continue;
			originSpread = std::max(originSpread, a.returned.GetDistance(b.returned));
			originRelSpread = std::max(originRelSpread, (a.returned - a.dome).GetDistance(b.returned - b.dome));
		}
	}
	const bool originOffset = originOffsetFaces != 0;

	std::string flags;
	auto flag = [&](bool on, const char* name) {
		if (on) {
			if (!flags.empty())
				flags += ',';
			flags += name;
		}
	};
	flag(clearNoDrawMask != 0, "CLEAR_NO_DRAW");
	flag(lost != 0, "LAYER_LOST");
	const bool layerChange = diagPrevMainLayers != UINT32_MAX && f.mainLayers != diagPrevMainLayers;
	flag(layerChange, "LAYERS_CHANGED");
	flag(f.reflNoSide != 0, "REFL_NO_SIDE");
	flag(noCapture, "NO_CAPTURE");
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
	flag(f.clearedNoClouds, "CLEARED_NO_CLOUDS");
	flag(originOffset, "ORIGIN_OFFSET");
	const bool anomaly = !flags.empty();
	const bool fastTurn = f.turnDeg > kFastTurnDeg;
	flag(fastTurn, "FAST_TURN");

	t.mainLayersSum += f.mainLayers;
	t.reflDrawSum += reflDrawnTotal;
	t.reflFrames += reflDrawnTotal ? 1 : 0;
	t.exteriorFrames += f.exteriorCube ? 1 : 0;
	t.waterFrames += f.waterCube ? 1 : 0;
	t.noCaptureFrames += noCapture ? 1 : 0;
	t.lostLayers += lost;
	t.lostFaces += std::popcount(lostFaceMask);
	t.unmatched += f.reflUnmatched + f.mainUnmatched;
	t.currentFrames += f.windowCurrent ? 1 : 0;
	t.clearedNoClouds += f.clearedNoClouds ? 1 : 0;
	t.clearNoDraw += clearNoDrawMask ? 1 : 0;
	t.layerChange += layerChange ? 1 : 0;
	t.timeoutOff += timeoutOff ? 1 : 0;
	t.timeoutOn += timeoutOn ? 1 : 0;
	t.cuts += cut ? 1 : 0;
	t.srcSwitch += srcSwitch ? 1 : 0;
	t.staleFace += staleFace ? 1 : 0;
	t.originFaces += originFaces;
	t.originFromDome += originFromDome;
	t.originFromEye += originFromEye;
	t.originOffsetFaces += originOffsetFaces;
	t.originNoNote += originNoNote;
	t.originDistSum += originDistSum;
	t.originDistMax = std::max(t.originDistMax, originDistMax);
	t.originSpreadMax = std::max(t.originSpreadMax, originSpread);
	t.originRelSpreadMax = std::max(t.originRelSpreadMax, originRelSpread);
	t.originOffDomeMax = std::max(t.originOffDomeMax, originOffDome);
	if (anomaly)
		++t.anomalyFrames;
	else if (fastTurn)
		++t.fastTurnFrames;

	if (!flags.empty()) {
		std::string faces;
		for (uint32_t i = 0; i < 6; ++i)
			if (((f.reflClearedMask >> i) & 1u) || f.reflDrawn[i])
				faces += std::format("{}{}:{}{}", faces.empty() ? "" : " ", i, f.reflDrawn[i], ((f.reflClearedMask >> i) & 1u) ? "" : "(noclear)");
		if (faces.empty())
			faces = "-";
		const char* src = source == 2 ? "exterior" : source == 1 ? "water" : "none";
		// (54q-cloudfix4) every face drawn this frame: eye, dome centre, their distance, the returned capture point and its source
		std::string originText;
		for (uint32_t i = 0; i < 6; ++i) {
			if (!((f.originFaceMask >> i) & 1u))
				continue;
			const auto& o = f.faceOrigin[i];
			originText += std::format("{}face{} src={} eye=({:.1f},{:.1f},{:.1f}) dome={}({:.1f},{:.1f},{:.1f}) dist={:.1f} ret=({:.1f},{:.1f},{:.1f})",
				originText.empty() ? "" : "; ", i, o.fromDome ? "sky" : "eye", o.eye.x, o.eye.y, o.eye.z, o.haveDome ? "" : "none", o.dome.x, o.dome.y,
				o.dome.z, o.EyeDomeDistance(), o.returned.x, o.returned.y, o.returned.z);
		}
		if (originText.empty())
			originText = "-";
		const std::string line = std::format(
			"[CloudOccDiag] f={} flags={} | main: layers={} unmatched={} | refl: layers={} unmatched={} faces[{}] exteriorDraws={} noside={} | "
			"cube: src={} water={} exterior={} fix={} | numLayers={} fullSky={} | window: current={} age={} copied={} bound={} frozen={}{} | "
			"vh=0x{:X}{} turn={:.1f}deg moved={:.1f} | faceAge[{} {} {} {} {} {}] faceSrc[{} {} {} {} {} {}] | origin: {} distMax={:.1f} distAvg={:.1f} "
			"offDome={:.1f} cubeSpread={:.1f} cubeRelSpread={:.1f} cubeFaces={} noNote={}",
			f.frame, flags, f.mainLayers, f.mainUnmatched, f.reflSkyLayers, f.reflUnmatched, faces, f.reflExterior, f.reflNoSide,
			src, f.waterCube ? 1 : 0, f.exteriorCube ? 1 : 0, ExteriorResultName(f.exteriorResult), f.numLayers, f.fullSky ? 1 : 0,
			f.windowCurrent ? 1 : 0, f.age == UINT32_MAX ? -1 : static_cast<int64_t>(f.age), f.copied ? 1 : 0,
			f.bound == 1 ? "bound" : f.bound == 2 ? "NULL" : "n/a", diagFreezeOcc ? 1 : 0, f.snapped ? "" : " (no EarlyPrepass snapshot)",
			f.vhBits, f.vhReasons.empty() ? "" : std::format(" ({})", f.vhReasons), f.turnDeg, f.movedUnits,
			static_cast<int64_t>(faceAge[0] == UINT32_MAX ? -1 : faceAge[0]), static_cast<int64_t>(faceAge[1] == UINT32_MAX ? -1 : faceAge[1]),
			static_cast<int64_t>(faceAge[2] == UINT32_MAX ? -1 : faceAge[2]), static_cast<int64_t>(faceAge[3] == UINT32_MAX ? -1 : faceAge[3]),
			static_cast<int64_t>(faceAge[4] == UINT32_MAX ? -1 : faceAge[4]), static_cast<int64_t>(faceAge[5] == UINT32_MAX ? -1 : faceAge[5]),
			FaceSourceName(diagFaceSource[0]), FaceSourceName(diagFaceSource[1]), FaceSourceName(diagFaceSource[2]),
			FaceSourceName(diagFaceSource[3]), FaceSourceName(diagFaceSource[4]), FaceSourceName(diagFaceSource[5]),
			originText, originDistMax, originFaces ? originDistSum / static_cast<float>(originFaces) : 0.0f, originOffDome, originSpread,
			originRelSpread, originCubeFaces, originNoNote);
		if (anomaly) {
			std::scoped_lock l(diagSummaryLock);
			diagLastSummary = std::format("f={} {} (main={} refl faces[{}] src={} current={} turn={:.0f}deg)", f.frame, flags, f.mainLayers, faces, src,
				f.windowCurrent ? 1 : 0, f.turnDeg);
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
			"[CloudOccDiag] summary frames={} anomalyFrames={} fastTurnFrames={} lines={}{} | mainLayers={} reflDraws={} lostLayers={} lostFaces={} unmatched={} | "
			"reflFrames={} waterFrames={} exteriorFrames={} noCaptureFrames={} currentFrames={} | clearNoDraw={} clearedNoClouds={} layersChanged={} "
			"timeoutOff={} timeoutRestored={} cuts={} srcSwitch={} faceStale={} | frozen={} | origin(last 300): faces={} sky={} eye={} noNote={} "
			"ORIGIN_OFFSET faces={} distMax={:.1f} distAvg={:.1f} offDomeMax={:.1f} cubeSpreadMax={:.1f} cubeRelSpreadMax={:.1f}",
			t.frames, t.anomalyFrames, t.fastTurnFrames, t.linesWritten, t.truncated ? " (truncated)" : "", t.mainLayersSum, t.reflDrawSum, t.lostLayers,
			t.lostFaces, t.unmatched, t.reflFrames, t.waterFrames, t.exteriorFrames, t.noCaptureFrames, t.currentFrames, t.clearNoDraw, t.clearedNoClouds,
			t.layerChange, t.timeoutOff, t.timeoutOn, t.cuts, t.srcSwitch, t.staleFace, diagFreezeOcc ? 1 : 0, t.originFaces, t.originFromDome,
			t.originFromEye, t.originNoNote, t.originOffsetFaces, t.originDistMax,
			t.originFaces ? static_cast<float>(t.originDistSum / static_cast<double>(t.originFaces)) : 0.0f, t.originOffDomeMax, t.originSpreadMax,
			t.originRelSpreadMax);
		// the capture-point figures are per 300-frame window
		t.originFaces = t.originFromDome = t.originFromEye = t.originOffsetFaces = t.originNoNote = 0;
		t.originDistSum = 0.0;
		t.originDistMax = t.originSpreadMax = t.originRelSpreadMax = t.originOffDomeMax = 0.0f;
	}

	diagPrevMainLayers = f.mainLayers;
	if (source != 0)
		diagPrevSource = source;
	if (f.bound != 0)
		diagPrevBound = f.bound;
}

void CloudShadows::DiagReadback()
{
	if (!diagReadbackStaging || !texCubemapCloudOcc)
		return;
	auto context = globals::d3d::context;
	const uint32_t frame = globals::state->frameCount;

	// Collect: at least kDiagReadbackDelay frames after the copy, DO_NOT_WAIT; still in flight -> try again next frame.
	if (diagReadbackPending && frame - diagReadbackIssuedFrame >= kDiagReadbackDelay) {
		D3D11_MAPPED_SUBRESOURCE mapped{};
		const HRESULT hr = context->Map(diagReadbackStaging.get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
		if (SUCCEEDED(hr)) {
			D3D11_TEXTURE2D_DESC desc{};
			diagReadbackStaging->GetDesc(&desc);
			uint64_t sum = 0;
			uint32_t maxValue = 0;
			for (uint32_t y = 0; y < desc.Height; ++y) {
				const auto* row = static_cast<const uint8_t*>(mapped.pData) + static_cast<size_t>(y) * mapped.RowPitch;
				for (uint32_t x = 0; x < desc.Width; ++x) {
					sum += row[x];
					maxValue = std::max<uint32_t>(maxValue, row[x]);
				}
			}
			context->Unmap(diagReadbackStaging.get(), 0);
			diagReadbackPending = false;
			const double texels = static_cast<double>(desc.Width) * desc.Height;
			const double mean = texels > 0.0 ? static_cast<double>(sum) / (255.0 * texels) : 0.0;
			const double maxOcc = maxValue / 255.0;
			const uint32_t age = FramesSinceCapture();
			logger::info("[CloudOccDiag] readback face={} mean={:.4f} max={:.4f} src={} current={} copied=f{} read=f{} size={}x{} captureAge={} fullSky={} frozen={}",
				diagReadbackFace, mean, maxOcc, FaceSourceName(diagReadbackSource), diagReadbackCurrent ? 1 : 0, diagReadbackIssuedFrame, frame, desc.Width,
				desc.Height, age == UINT32_MAX ? -1 : static_cast<int64_t>(age), HasFullSky() ? 1 : 0, diagFreezeOcc ? 1 : 0);
			std::scoped_lock l(diagSummaryLock);
			diagReadbackLast = std::format("face {} mean {:.3f} max {:.3f} (src {}, current {}, frame {})", diagReadbackFace, mean, maxOcc,
				FaceSourceName(diagReadbackSource), diagReadbackCurrent ? 1 : 0, diagReadbackIssuedFrame);
		} else if (hr != DXGI_ERROR_WAS_STILL_DRAWING) {
			diagReadbackPending = false;
			logger::info("[CloudOccDiag] readback face={} map failed hr=0x{:08X}", diagReadbackFace, static_cast<uint32_t>(hr));
		}
	}

	// Issue: one face in turn, about every kDiagReadbackInterval frames, while no copy is in flight.
	if (!diagReadbackPending && (diagReadbackLastIssue == UINT32_MAX || frame - diagReadbackLastIssue >= kDiagReadbackInterval)) {
		diagReadbackFace = diagReadbackNextFace;
		diagReadbackNextFace = (diagReadbackNextFace + 1) % 6;
		context->CopySubresourceRegion(diagReadbackStaging.get(), 0, 0, 0, 0, texCubemapCloudOcc->resource.get(),
			D3D11CalcSubresource(diagReadbackMip, diagReadbackFace, diagReadbackMips), nullptr);
		diagReadbackPending = true;
		diagReadbackIssuedFrame = diagReadbackLastIssue = frame;
		diagReadbackSource = diagFaceSource[diagReadbackFace];
		diagReadbackCurrent = captureWindow.IsCurrent(frame);
	}
}

void CloudShadows::Hooks::BSSkyShader_SetupMaterial::thunk(RE::BSShader* This, RE::BSRenderPass* Pass, uint32_t RenderFlags)
{
	globals::features::cloudShadows.ModifySky(Pass);
	func(This, Pass, RenderFlags);
}
