// (54b) RT refactor S0.1: the scene snapshot's frame hooks and sections owned by Ray Tracing (SceneSnapshot.h; format specs\spec-batch54b.md).
#include "RayTracing.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read

#include "BuildLabel.h"
#include "Deferred.h"
#include "Features/ExponentialHeightFog.h"
#include "Features/LightLimitFix.h"
#include "Features/RayTracing/LightRec.h"  // (S3.1b C12)
#include "Features/Upscaling.h"
#include "Features/Upscaling/MotionVectors.h"
#include "Menu.h"
#include "State.h"
#include "Utils/LightCensus.h"
#include "Utils/Screenshot.h"
#include "Plugin.h"

#include <format>

namespace
{
	using json = nlohmann::json;
	std::int64_t Qpc()
	{
		LARGE_INTEGER v;
		QueryPerformanceCounter(&v);
		return v.QuadPart;
	}
	double QpcMs()
	{
		static LARGE_INTEGER f{};
		if (f.QuadPart == 0)
			QueryPerformanceFrequency(&f);
		return 1000.0 / static_cast<double>(f.QuadPart);
	}
	std::string Hex(std::uint64_t a_value) { return SnapshotIO::Hex(a_value); }

	json MatrixJson(const void* a_matrix)
	{
		const auto* m = static_cast<const float*>(a_matrix);
		json r = json::array();
		for (int i = 0; i < 16; ++i)
			r.push_back(m[i]);
		return r;
	}
	json Float4Json(const float4& a_v) { return json::array({ a_v.x, a_v.y, a_v.z, a_v.w }); }

	/// (54c) An editor ID only when it is one: printable ASCII without spaces (a few tweaks return the localized name instead).
	bool ValidEditorID(const std::string& a_id)
	{
		if (a_id.empty())
			return false;
		for (unsigned char c : a_id)
			if (c <= 0x20 || c >= 0x7F)
				return false;
		return true;
	}

	/// (54c) The localized name (TESFullName) as UTF-8; bytes that are not valid UTF-8 are replaced when the JSON is written.
	std::string LocalizedName(RE::TESForm* a_form)
	{
		if (!a_form)
			return {};
		const char* name = a_form->GetName();
		return name ? name : "";
	}

	std::string FormEditorID(const RE::TESForm* a_form)
	{
		if (!a_form)
			return {};
		const char* id = a_form->GetFormEditorID();
		return id ? id : "";
	}

	/// The MO2 profile (ModOrganizer.ini above the game folder: selected_profile) and a hash of its modlist.txt; read only.
	json Mo2Profile()
	{
		json r;
		wchar_t exe[MAX_PATH]{};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		std::filesystem::path dir = std::filesystem::path(exe).parent_path();
		std::error_code ec;
		for (int up = 0; up < 4 && !dir.empty(); ++up, dir = dir.parent_path()) {
			const auto ini = dir / "ModOrganizer.ini";
			if (!std::filesystem::exists(ini, ec))
				continue;
			r["mo2Root"] = dir.string();
			std::ifstream in(ini);
			std::string line, profile;
			while (std::getline(in, line)) {
				if (line.rfind("selected_profile=", 0) == 0) {
					profile = line.substr(17);
					if (profile.rfind("@ByteArray(", 0) == 0 && profile.size() > 12)
						profile = profile.substr(11, profile.size() - 12);
					break;
				}
			}
			r["profile"] = profile;
			if (!profile.empty()) {
				const auto modlist = dir / "profiles" / std::filesystem::path(profile) / "modlist.txt";
				std::ifstream list(modlist, std::ios::binary);
				if (list) {
					std::string text((std::istreambuf_iterator<char>(list)), std::istreambuf_iterator<char>());
					r["modlistFnv1a64"] = Hex(SnapshotIO::Hash(text.data(), text.size()));
					r["modlistLines"] = std::count(text.begin(), text.end(), '\n');
				} else {
					r["modlistError"] = "cannot read " + modlist.string();
				}
			}
			return r;
		}
		r["error"] = "ModOrganizer.ini not found above the game folder (not run through MO2?)";
		return r;
	}

	/// The effective settings (every feature's SaveSettings, as State::Save writes them; Upscaling without its ini side effect).
	json EffectiveSettings()
	{
		json settings;
		for (auto* feature : Feature::GetFeatureList()) {
			try {
				if (feature == &globals::features::upscaling)
					globals::features::upscaling.SaveSettingsValues(settings[feature->GetName()]);
				else
					feature->SaveSettings(settings[feature->GetName()]);
			} catch (const std::exception& e) {
				settings[feature->GetName()] = json{ { "error", e.what() } };
			}
		}
		if (auto* state = globals::state) {
			json s;
			for (const auto& [name, disabled] : state->disabledFeatures)
				s["Disable at Boot"][name] = disabled;
			State::ForEachShaderTypeWithIndex([&](auto type, int classIndex) { s["Replace Original Shaders"][std::string(magic_enum::enum_name(type))] = state->enabledClasses[classIndex]; });
			s["Shader Defines"] = state->shaderDefinesString;
			settings["(State)"] = std::move(s);
		}
		return settings;
	}

	RayTracing* g_snapshotOwner = nullptr;
}

std::string RayTracing::SnapshotCellTag() const
{
	auto* player = RE::PlayerCharacter::GetSingleton();
	auto* cell = player ? player->GetParentCell() : nullptr;
	if (!cell)
		return "unknown";
	// (54c) An exterior cell without a real editor ID: "cell<formID hex>" (it was "_" per non-ASCII byte of a localized name).
	const std::string id = FormEditorID(cell);
	if (ValidEditorID(id))
		return id;
	return std::format("cell{:X}", cell->GetFormID());
}

void RayTracing::SnapshotFrameStart()
{
	if (!sceneSnapshot.Busy())
		return;
	try {
		if (!sceneSnapshot.FrameStart(globals::state->frameCount, SnapshotCellTag()))
			return;
	} catch (const std::exception& e) {
		sceneSnapshot.Fail(std::string("exception at frame start: ") + e.what());
		return;
	}
	// (S3.1b C12, s31b-definitions B1) A standalone snapshot records this frame's point-light selection (start blob, the frame, end blob) in
	// lightrec\ (outside the manifest); a fidelity pair records its own from its restart.
	if (!sceneSnapshot.PairMode()) {
		std::string lightRecError;
		if (RayTracingLightRec::Begin(sceneSnapshot.Out().Root(), 1, lightRecError))
			lightRecSnapshot = true;  // (B8.N3) its section is written when it closes (RayTracing::Prepass)
		else
			sceneSnapshot.Section("lightrec", false, lightRecError);
	}
	try {
		SnapshotFirstPieces();
	} catch (const std::exception& e) {
		sceneSnapshot.Section("meta", false, std::string("exception: ") + e.what());
	}
	try {
		SnapshotCameraPiece();
	} catch (const std::exception& e) {
		sceneSnapshot.Section("camera", false, std::string("exception: ") + e.what());
	}
	// (54c) Last frame's DepthMask (RTAO's normal prep reads it as the previous depth), before this frame's PrepareCS overwrites it.
	try {
		if (auto* depthMask = backend.IsReady() ? backend.DepthMaskTexture() : nullptr) {
			auto* file = sceneSnapshot.Out().Open("ao_prev/depthmask_last_frame.bin");
			json d = SnapshotIO::ReadTexture2D(globals::d3d::device, globals::d3d::context, depthMask, *file);
			sceneSnapshot.Out().Close("ao_prev/depthmask_last_frame.bin");
			sceneSnapshot.Out().WriteJson("ao_prev/depthmask_last_frame.json", d);
		}
	} catch (const std::exception& e) {
		logger::warn("[RayTracing] Scene snapshot: last frame's DepthMask: {}", e.what());
	}
}

void RayTracing::SnapshotFirstPieces()
{
	const std::uint32_t frame = globals::state->frameCount;
	auto& out = sceneSnapshot.Out();
	// The Light Census of this very frame (Light Limit Fix gathers after this prepass).
	if (!globals::features::lightLimitFix.loaded)
		sceneSnapshot.SetCensusRequested(false, "Light Limit Fix is not loaded (the census reads its light list)");
	else if (Util::LightCensus::Busy())
		sceneSnapshot.SetCensusRequested(false, "a Light Census was already running");
	else {
		Util::LightCensus::RequestCapture();
		sceneSnapshot.SetCensusRequested(true, "");
	}

	// ---- meta ----
	json meta;
	meta["format"] = "cs-scene-snapshot";
	meta["version"] = RayTracingSnapshot::kFormatVersion;
	meta["minorVersion"] = RayTracingSnapshot::kFormatMinorVersion;
	meta["build"] = BuildLabel::kBuild;
	meta["pluginVersion"] = Plugin::VERSION.string();
	meta["frame"] = frame;
	meta["created"] = Util::Screenshot::MakeStamp();
	meta["mo2"] = Mo2Profile();
	auto* player = RE::PlayerCharacter::GetSingleton();
	if (player) {
		const auto pos = player->GetPosition();
		meta["playerPosition"] = { pos.x, pos.y, pos.z };
		if (auto* cell = player->GetParentCell()) {
			meta["cell"] = json{ { "formID", Hex(cell->GetFormID()) }, { "interior", cell->IsInteriorCell() }, { "name", LocalizedName(cell) } };
			if (const std::string id = FormEditorID(cell); ValidEditorID(id))
				meta["cell"]["editorID"] = id;  // (54c) only a real editor ID
			if (cell->IsExteriorCell())
				if (const auto* c = cell->GetCoordinates())
					meta["cell"]["grid"] = { c->cellX, c->cellY };
		}
		if (auto* world = player->GetWorldspace()) {
			meta["worldspace"] = json{ { "formID", Hex(world->GetFormID()) }, { "name", LocalizedName(world) } };
			if (const std::string id = FormEditorID(world); ValidEditorID(id))
				meta["worldspace"]["editorID"] = id;
		}
	}
	if (auto* calendar = RE::Calendar::GetSingleton())
		meta["gameTime"] = json{ { "hour", calendar->GetHour() }, { "day", calendar->GetDay() }, { "month", calendar->GetMonth() }, { "daysPassed", calendar->GetDaysPassed() } };
	if (auto* sky = globals::game::sky) {
		json weather;
		weather["mode"] = static_cast<int>(sky->mode.get());
		if (sky->currentWeather)
			weather["current"] = json{ { "formID", Hex(sky->currentWeather->GetFormID()) }, { "editorID", FormEditorID(sky->currentWeather) } };
		if (sky->lastWeather)
			weather["last"] = json{ { "formID", Hex(sky->lastWeather->GetFormID()) }, { "editorID", FormEditorID(sky->lastWeather) } };
		weather["currentWeatherPct"] = sky->currentWeatherPct;
		meta["weather"] = weather;
	}
	{
		auto* accumulator = *globals::game::currentAccumulator.get();
		auto* shadowSceneNode = accumulator ? accumulator->GetRuntimeData().activeShadowSceneNode : nullptr;
		auto* sunLight = shadowSceneNode && shadowSceneNode->GetRuntimeData().sunLight ? skyrim_cast<RE::NiDirectionalLight*>(shadowSceneNode->GetRuntimeData().sunLight->light.get()) : nullptr;
		if (sunLight) {
			const auto d = sunLight->GetWorldDirection();
			const auto& data = sunLight->GetLightRuntimeData();
			meta["sunLight"] = json{ { "direction", { d.x, d.y, d.z } }, { "diffuse", { data.diffuse.red, data.diffuse.green, data.diffuse.blue } },
				{ "note", "the engine's directional light (sun or moon, whichever casts the shadows); the traced cone size is in trace.json" } };
		} else {
			meta["sunLight"] = json{ { "error", "no directional light this frame" } };
		}
	}
	meta["cloudTransmittance"] = json{ { "error", "not captured in 54b (no engine value read; Cloud Shadows computes it per pixel on the GPU)" } };
	if (auto* camera = RE::PlayerCamera::GetSingleton())
		meta["firstPerson"] = camera->IsInFirstPerson();
	auto& up = globals::features::upscaling;
	const float2 output = globals::state->screenSize;
	meta["outputResolution"] = { output.x, output.y };
	meta["renderResolution"] = { std::floor(output.x * up.resolutionScale.x), std::floor(output.y * up.resolutionScale.y) };
	meta["upscaler"] = json{ { "method", static_cast<int>(up.GetUpscaleMethod()) }, { "rr", up.RRRunning() }, { "jitter", { up.jitter.x, up.jitter.y } },
		{ "dlssPreset", up.settings.DLSSPreset } };
	meta["rayTracing"] = json{ { "status", static_cast<int>(status) }, { "statusReason", statusReason }, { "wanted", RtWanted() } };
	meta["motionVectors"] = MotionVectors::DescribeForTrace();
	if (player) {
		if (auto* root = player->Get3D()) {
			std::uint32_t counter = 0;
			if (RayTracingSnapshot::SafeCopy(&counter, reinterpret_cast<const std::uint8_t*>(root) + 0x104, sizeof(counter)))
				meta["engineFrameCounters"] = json{ { "playerRootLastUpdatedFrame", counter },
					{ "note", "NiAVObject +0x104 of the player's 3D root (updated every frame) = the engine's update counter this frame; shapes compare their lastUpdatedFrame with it (geometry previousWorldAge). Skinning: characters frameIDReference" } };
		}
	}
	meta["settings"] = EffectiveSettings();
	out.WriteJson("meta.json", meta);
	sceneSnapshot.Section("meta", true, "", json{ { "file", "meta.json" } });

}

void RayTracing::SnapshotCameraPiece()
{
	// ---- camera ----
	auto& out = sceneSnapshot.Out();
	auto& up = globals::features::upscaling;
	const auto& fb = *UpscalingCamera::GetWorldCamera().frameBuffer;  // (54o) the world camera (UpscalingCamera)
	json camera;
	camera["view"] = MatrixJson(&fb.GetCameraView(0));
	camera["proj"] = MatrixJson(&fb.GetCameraProj(0));
	camera["viewProj"] = MatrixJson(&fb.GetCameraViewProj(0));
	camera["viewProjUnjittered"] = MatrixJson(&fb.GetCameraViewProjUnjittered(0));
	camera["previousViewProjUnjittered"] = MatrixJson(&fb.GetCameraPreviousViewProjUnjittered(0));
	camera["projUnjittered"] = MatrixJson(&fb.GetCameraProjUnjittered(0));
	camera["viewInverse"] = MatrixJson(&fb.GetCameraViewInverse(0));
	camera["viewProjInverse"] = MatrixJson(&fb.GetCameraViewProjInverse(0));
	camera["posAdjust"] = Float4Json(fb.GetCameraPosAdjust(0));
	camera["previousPosAdjust"] = Float4Json(fb.GetCameraPreviousPosAdjust(0));
	camera["frameParams"] = Float4Json(fb.GetFrameParams());
	camera["dynamicResolution"] = { Float4Json(fb.GetDynamicResolutionParams1()), Float4Json(fb.GetDynamicResolutionParams2()) };
	{
		// (54r F5) The depth prepass's projection (UpscalingCamera::GetDepthCamera, the reconstruction's one source; its viewport depth range
		// already folded in): the replay reconstructs from these. The fields above stay the world camera's (older readers).
		const auto depthCamera = UpscalingCamera::GetDepthCamera();
		const auto& pre = *depthCamera.frameBuffer;
		json prepass;
		prepass["fromPrepass"] = depthCamera.fromPrepass;
		prepass["depthRange"] = { depthCamera.minDepth, depthCamera.maxDepth };
		prepass["proj"] = MatrixJson(&pre.GetCameraProj(0));
		prepass["viewProj"] = MatrixJson(&pre.GetCameraViewProj(0));
		prepass["viewProjUnjittered"] = MatrixJson(&pre.GetCameraViewProjUnjittered(0));
		prepass["previousViewProjUnjittered"] = MatrixJson(&pre.GetCameraPreviousViewProjUnjittered(0));
		prepass["viewProjInverse"] = MatrixJson(&pre.GetCameraViewProjInverse(0));
		prepass["posAdjust"] = Float4Json(pre.GetCameraPosAdjust(0));
		prepass["outcome"] = DepthCameraSelect::OutcomeName(depthCamera.outcome);
		// (54s F5 fix) Every upload of the last prepass record (raw, unfolded; "uploadViewport" is the viewport at the moment of the upload,
		// information only), the viewports of the world / character draws made with each, and the choice: the offline check of the rule.
		const auto report = UpscalingCamera::GetPrepassReport();
		const auto& rec = report.record;
		const auto& sel = report.selection;
		json uploads = json::array();
		for (std::uint32_t i = 0; i < rec.uploadCount; ++i) {
			const auto& fbu = report.frameBuffers[i];
			const auto& u = rec.uploads[i];
			json draws = json::array();
			for (std::uint32_t g = 0; g < rec.groupCount; ++g)
				if (rec.groups[g].upload == static_cast<std::int32_t>(i))
					draws.push_back(json{ { "viewport", { rec.groups[g].minDepth, rec.groups[g].maxDepth } }, { "world", rec.groups[g].world }, { "character", rec.groups[g].character } });
			uploads.push_back(json{ { "index", i }, { "atPrepassEntry", u.atEntry }, { "mainCamera", ((sel.mainMask >> i) & 1u) != 0 },
				{ "selected", sel.outcome == DepthCameraSelect::Outcome::kSelected && sel.upload == static_cast<std::int32_t>(i) },
				{ "nearPlane", DepthCameraSelect::NearPlane(u.projRow2) }, { "view", MatrixJson(&fbu.GetCameraView(0)) }, { "proj", MatrixJson(&fbu.GetCameraProj(0)) },
				{ "projUnjittered", MatrixJson(&fbu.GetCameraProjUnjittered(0)) }, { "viewProj", MatrixJson(&fbu.GetCameraViewProj(0)) },
				{ "viewProjInverse", MatrixJson(&fbu.GetCameraViewProjInverse(0)) }, { "posAdjust", Float4Json(fbu.GetCameraPosAdjust(0)) },
				{ "uploadViewport", { report.uploadViewports[i][0], report.uploadViewports[i][1] } }, { "draws", draws } });
		}
		json noUpload = json::array();
		for (std::uint32_t g = 0; g < rec.groupCount; ++g)
			if (rec.groups[g].upload < 0)
				noUpload.push_back(json{ { "viewport", { rec.groups[g].minDepth, rec.groups[g].maxDepth } }, { "world", rec.groups[g].world }, { "character", rec.groups[g].character } });
		camera["prepassUploads"] = uploads;
		prepass["selection"] = json{ { "recordFrame", report.frame }, { "resolvedFrame", report.resolvedFrame }, { "outcome", DepthCameraSelect::OutcomeName(sel.outcome) },
			{ "upload", sel.upload }, { "depthRange", { sel.minDepth, sel.maxDepth } }, { "mainDraws", sel.mainDraws }, { "chosenDraws", sel.chosenDraws },
			{ "otherCameraDraws", sel.otherDraws }, { "mixedViewports", sel.mixedViewports }, { "worldCharacterConflict", sel.worldCharacterConflict },
			{ "worldViewport", { sel.worldMin, sel.worldMax } }, { "characterViewport", { sel.characterMin, sel.characterMax } },
			{ "worldDraws", sel.worldDraws }, { "characterDraws", sel.characterDraws }, { "drawsWithNoRecordedUpload", noUpload },
			{ "uploadsNotRecorded", rec.uploadsDropped }, { "drawsNotRecorded", rec.drawsDropped },
			{ "worldCamera", { { "valid", report.world.valid }, { "posAdjust", { report.world.posAdjust[0], report.world.posAdjust[1], report.world.posAdjust[2] } } } },
			{ "tolerance", { { "view", DepthCameraSelect::kViewTolerance }, { "posAdjust", DepthCameraSelect::kPosAdjustTolerance } } } };
		camera["prepass"] = prepass;
	}
	camera["jitter"] = { up.jitter.x, up.jitter.y };
	camera["matrixLayout"] = "row-major as HLSL row_major (FrameBuffer.hlsli), camera-relative (world minus posAdjust)";
	json ring = json::array();
	for (const auto& r : motionFrames)
		ring.push_back(json{ { "frame", r.frame }, { "invViewProj", MatrixJson(r.invViewProj) }, { "viewProjUnjittered", MatrixJson(r.viewProjUnjittered) },
			{ "prevViewProjUnjittered", MatrixJson(r.prevViewProjUnjittered) }, { "camera", { r.camera[0], r.camera[1], r.camera[2] } },
			{ "prevCamera", { r.prevCamera[0], r.prevCamera[1], r.prevCamera[2] } } });
	camera["motionFrameRing"] = ring;
	out.WriteJson("camera.json", camera);
	sceneSnapshot.Section("camera", true, "", json{ { "file", "camera.json" } });
}

json RayTracing::SnapshotScreen(const char* a_dir, bool a_prepass, std::uint32_t a_width, std::uint32_t a_height)
{
	auto* renderer = globals::game::renderer;
	auto& rt = renderer->GetRuntimeData().renderTargets;
	auto& depths = renderer->GetDepthStencilData().depthStencils;
	struct Target
	{
		const char* name;
		ID3D11Resource* resource;
		bool crop;
		const char* note;
	};
	std::vector<Target> targets;
	if (a_prepass) {
		targets.push_back({ "depth", depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY].texture, true, "kPOST_ZPREPASS_COPY: the prepass depth the trace reads" });
		targets.push_back({ "shadow_mask", rt[RE::RENDER_TARGET::kSHADOW_MASK].texture, true, "kSHADOW_MASK at trace time: this frame's engine shadow mask after the Volumetric Shadows soft-sun pass" });
		targets.push_back({ "motion_vectors_last_frame", rt[RE::RENDER_TARGETS::kMOTION_VECTOR].texture, true, "kMOTION_VECTOR before this frame's G-buffer clears it: last frame's game vectors" });
		targets.push_back({ "normals_last_frame", rt[NORMALROUGHNESS].texture, true, "the G-buffer normal / roughness target at trace time (last frame's; this frame's normals do not exist yet)" });
		targets.push_back({ "masks_last_frame", rt[MASKS].texture, true, "the G-buffer masks target at trace time (skin / actor marks of last frame)" });
		ID3D11Resource* hair = nullptr;
		if (auto* view = backend.HairLayerSRV())
			view->GetResource(&hair);
		targets.push_back({ "hair_layer_t56", hair, true, "the hair layer bound at t56 (the trace's own output of last frame: the fragments Lighting reads)" });
		if (hair)
			hair->Release();  // the backend holds it; the pointer stays valid this frame
	} else {
		targets.push_back({ "depth", depths[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture, true, "kMAIN depth after the opaque and forward passes" });
		targets.push_back({ "motion_vectors", rt[RE::RENDER_TARGETS::kMOTION_VECTOR].texture, true, "this frame's game vectors (all writers)" });
		targets.push_back({ "normals", rt[NORMALROUGHNESS].texture, true, "this frame's G-buffer normal / roughness" });
		targets.push_back({ "albedo", rt[ALBEDO].texture, true, "this frame's G-buffer albedo" });
		targets.push_back({ "masks", rt[MASKS].texture, true, "this frame's G-buffer masks" });
		targets.push_back({ "main_hdr", rt[RE::RENDER_TARGETS::kMAIN].texture, true, "kMAIN before upscaling and post-processing (linear HDR, render resolution)" });
	}
	json list = json::array();
	std::uint32_t ok = 0;
	for (const auto& t : targets) {
		json d;
		if (!t.resource) {
			d = json{ { "name", t.name }, { "error", "not available" } };
		} else {
			auto* file = sceneSnapshot.Out().Open(std::format("{}/{}.bin", a_dir, t.name));
			d = SnapshotIO::ReadTexture2D(globals::d3d::device, globals::d3d::context, t.resource, *file, t.crop ? a_width : 0, t.crop ? a_height : 0);
			sceneSnapshot.Out().Close(std::format("{}/{}.bin", a_dir, t.name));
			d["name"] = t.name;
			if (!d.contains("error"))
				++ok;
		}
		d["note"] = t.note;
		list.push_back(std::move(d));
	}
	sceneSnapshot.Out().WriteJson(std::format("{}/targets.json", a_dir), json{ { "renderWidth", a_width }, { "renderHeight", a_height }, { "targets", list } });
	json errors = json::array();
	for (const auto& d : list)
		if (d.contains("error"))
			errors.push_back(std::format("{}: {}", d.value("name", "?"), d["error"].get<std::string>()));
	return json{ { "file", std::format("{}/targets.json", a_dir) }, { "targets", targets.size() }, { "readBack", ok }, { "partial", ok < targets.size() }, { "targetErrors", errors } };
}

void RayTracing::SnapshotCpuSections(const RayTracingRT::FrameInput* a_input)
{
	auto& ctx = sceneSnapshot.Ctx();
	auto& out = sceneSnapshot.Out();
	const bool rtScene = backend.IsReady();
	ctx.backend = rtScene ? &backend : nullptr;  // (54k) the held rest poses
	// (R3) The engine's update counter this frame: the player's 3D root is updated every frame.
	if (auto* player = RE::PlayerCharacter::GetSingleton()) {
		if (auto* root = player->Get3D())
			ctx.referenceUpdateValid = RayTracingSnapshot::SafeCopy(&ctx.referenceUpdateFrame, reinterpret_cast<const std::uint8_t*>(root) + 0x104, sizeof(std::uint32_t));
	}
	// Each section in its own try: whatever is not done is listed missing with the reason (the manifest lists every name).
	auto guarded = [&](const char* a_name, auto&& a_body) {
		try {
			a_body();
		} catch (const std::exception& e) {
			if (!sceneSnapshot.HasSection(a_name))
				sceneSnapshot.Section(a_name, false, std::string("exception: ") + e.what());
		}
	};
	// ---- geometry (world shapes + land quadrants; their alpha and reflection material textures) ----
	guarded("geometry", [&] {
		scene.CompleteRecords();  // (S1.1 review SF1) the records' facts are read on demand
		json summary = scene.WriteSnapshot(ctx);
		summary["rtBackendReady"] = rtScene;
		const auto cells = summary.value("terrainCells", 0u);
		sceneSnapshot.Section("terrain", cells > 0, cells > 0 ? "" : "no captured exterior cell with loaded land (interiors have none)",
			json{ { "file", "geometry/terrain.jsonl" }, { "cells", cells }, { "inRtTerrain", summary.value("terrainInRt", 0u) }, { "terrainSwitch", summary.value("terrainSwitch", false) } });
		if (summary.value("references", 0) == 0)
			sceneSnapshot.Section("geometry", false,
				!RtWanted() ? "Ray Tracing is off: its scene holds no references (turn it on and capture again)" : "Ray Tracing's scene holds no references yet (cells still being captured)",
				summary);
		else
			sceneSnapshot.Section("geometry", true, "", summary);
	});
	// ---- characters ----
	guarded("characters", [&] {
		if (characters.Empty())
			sceneSnapshot.Section("characters", false, settings.Characters ? "no character tracked by Ray Tracing this frame" : "Characters is not set to Ray traced (nothing tracked)");
		else {
			characters.CompleteRecords();  // (S1.1 review SF1)
			sceneSnapshot.Section("characters", true, "", characters.WriteSnapshot(ctx));
		}
	});
	// RT's per-draw inputs of this frame (our skin draws and bone matrices: what the BVH was built from).
	guarded("frame_draws", [&] {
		if (a_input && a_input->skinDraws && a_input->skinBones) {
			json draws = json::array();
			for (const auto& d : *a_input->skinDraws)
				draws.push_back(json{ { "shape", d.shape }, { "origin", { d.x, d.y, d.z } }, { "boneOffset", d.boneOffset }, { "alphaInfo", d.alphaInfo }, { "npc", d.npc },
					{ "owner", d.owner }, { "reuse", d.reuse }, { "group", d.group }, { "partClass", d.partClass },
					{ "frame", d.frame }, { "poseFrame", d.poseFrame }, { "morphFrame", d.morphFrame }, { "poseBound", d.poseBound }, { "morphBound", d.morphBound } });  // (U1-1) the deformation version; (54r F3) the morph's bound
			json bones = ctx.WriteBlob("characters/frame_bones.bin", a_input->skinBones->data(), a_input->skinBones->size() * sizeof(float));
			out.Close("characters/frame_bones.bin");
			out.WriteJson("characters/frame_draws.json", json{ { "draws", draws }, { "bones", bones }, { "boneLayout", "12 floats per bone (3x4 row-major), relative to the draw origin" } });
		}
	});
	// ---- wind ----
	guarded("wind", [&] {
		json wind = scene.WindSnapshot(globals::state->frameCount);
		wind["windTimersYCheck54a"] = MotionVectors::DescribeForTrace();
		const auto mv = MotionVectors::LastFrame();
		wind["windTimersYCheck54aLastFrame"] = json{ { "match", mv.windMatch }, { "taken", mv.windConsumed }, { "other", mv.windMismatch }, { "confirmed", mv.windConfirmed } };
		out.WriteJson("wind.json", wind);
		sceneSnapshot.Section("wind", true, "", json{ { "file", "wind.json" }, { "instances", wind["instances"].size() } });
	});
	// ---- textures (alpha cut-outs, reflection materials, land layers: written by the parts into the shared store) ----
	guarded("textures", [&] {
		out.Close("textures/textures.jsonl");
		out.Close("geometry/meshes.jsonl");
		out.Close("geometry/meshes.bin");
		out.Close("characters/blobs.bin");
		json summary{ { "file", "textures/textures.jsonl" }, { "textures", ctx.textures.size() }, { "storeNewBytes", ctx.textureBytesNew },
			{ "storeReusedBytes", ctx.textureBytesReused }, { "pathOnly", ctx.texturesPathOnly }, { "errors", ctx.textureErrors }, { "store", "../texture-store/" } };
		if (ctx.textures.empty())
			sceneSnapshot.Section("textures", false, "no texture referenced by the captured shapes", summary);
		else
			sceneSnapshot.Section("textures", true, "", summary);
		sceneSnapshot.Section("materials", !ctx.textures.empty(), ctx.textures.empty() ? "no Lighting-shader shape captured" : "",
			json{ { "where", "geometry/shapes.jsonl and characters/shapes.jsonl: each record's \"material\"; terrain.jsonl: \"terrainMaterial\"" } });
	});
	// ---- lights: our selection (diagnostic); the raw table is the Light Census, copied in when written ----
	guarded("lights_selection", [&] {
		out.WriteJson("lights/selection.json", pointSelector.SnapshotJson(globals::state->frameCount));
		sceneSnapshot.Section("lights_selection", true, "", json{ { "file", "lights/selection.json" }, { "note", "diagnostic only" } });
	});
	// ---- water and volumes ----
	guarded("water", [&] {
		json water;
		auto* player = RE::PlayerCharacter::GetSingleton();
		if (auto* cell = player ? player->GetParentCell() : nullptr)
			water["cellWaterHeight"] = cell->GetExteriorWaterHeight();
		json objects = json::array();
		if (auto* system = RE::TESWaterSystem::GetSingleton()) {
			for (const auto& object : system->waterObjects) {
				if (!object)
					continue;
				json o{ { "plane", { object->plane.normal.x, object->plane.normal.y, object->plane.normal.z, object->plane.constant } }, { "flags", object->flags } };
				if (object->waterType)
					o["waterType"] = Hex(object->waterType->GetFormID());
				if (auto* shape = object->shape.get())
					o["shape"] = json{ { "name", shape->name.c_str() }, { "world", RayTracingSnapshot::TransformJson(shape->world) },
						{ "previousWorld", RayTracingSnapshot::TransformJson(shape->previousWorld) } };
				objects.push_back(std::move(o));
			}
		}
		water["waterObjects"] = objects;
		water["note"] = "current = world, previous = previousWorld of each water plane's shape; the engine keeps no previous plane constant";
		const auto& fog = globals::features::exponentialHeightFog;
		water["froxels"] = json{ { "loaded", fog.loaded }, { "gridSize", { fog.currentGridSize.x, fog.currentGridSize.y, fog.currentGridSize.z, fog.currentGridSize.w } },
			{ "farGridSize", { fog.currentFarGridSize.x, fog.currentFarGridSize.y, fog.currentFarGridSize.z, fog.currentFarGridSize.w } }, { "lastBuildFrame", fog.lastBuildFrame },
			{ "note", "grid sizes only: the Z distribution is computed from the settings (meta.json settings) each frame" } };
		out.WriteJson("water.json", water);
		sceneSnapshot.Section("water", true, "", json{ { "file", "water.json" }, { "waterObjects", objects.size() } });
	});
	// ---- the trace's own frame description (for S0.2 replay; ours, not a game input) ----
	guarded("trace_description", [&] {
		if (a_input) {
			const auto& c = a_input->constants;
			out.WriteJson("trace.json", json{ { "renderWidth", a_input->renderWidth }, { "renderHeight", a_input->renderHeight },
				{ "camera", { a_input->cameraX, a_input->cameraY, a_input->cameraZ } }, { "sun", a_input->sun }, { "toSun", { c.toSun[0], c.toSun[1], c.toSun[2], c.toSun[3] } },
				{ "pointLights", a_input->pointLights != nullptr }, { "instances", a_input->instances ? a_input->instances->size() : 0 },
				{ "skinDraws", a_input->skinDraws ? a_input->skinDraws->size() : 0 }, { "note", "toSun.w = tan(sun cone half angle) as traced" } });
		}
	});
	// ---- (54c) minor version 2: the CPU half's carried state and the previous-frame inputs ----
	guarded("rt_frame", [&] {
		out.WriteJson("rt_frame.json", json{ { "frameIndex", frameIndex }, { "traceFrame", frameIndex % 1024 }, { "rulesWord", settings.RulesWord() },
										  { "paramsY", "frameIndex % 1024 + 1024 x rulesWord (TraceConstants / PointTraceConstants params[1])" }, { "gameFrame", globals::state->frameCount } });
		sceneSnapshot.Section("rt_frame", true, "", json{ { "file", "rt_frame.json" }, { "frameIndex", frameIndex } });
	});
	guarded("selector_state", [&] {
		std::vector<std::uint8_t> blob;
		json layout;
		pointSelector.StateBlob(blob, layout);
		json where = ctx.WriteBlob("lights/selector_state.bin", blob.data(), blob.size());
		out.Close("lights/selector_state.bin");
		layout["blob"] = where;
		layout["when"] = "trace time (this frame's selection made, before the trace)";
		out.WriteJson("lights/selector_state.json", layout);
		sceneSnapshot.Section("selector_state", true, "", json{ { "file", "lights/selector_state.json" }, { "bytes", blob.size() } });
	});
	guarded("ao_prev_inputs", [&] {
		json r{ { "normals", "screen/prepass/normals_last_frame.bin" }, { "motion", "screen/prepass/motion_vectors_last_frame.bin" },
			{ "previousDepth", "ao_prev/depthmask_last_frame.bin (frame start: DepthMask before this frame's PrepareCS)" } };
		if (aoPrevDepth) {
			auto* file = out.Open("ao_prev/ao_prev_depth.bin");
			json d = SnapshotIO::ReadTexture2D(globals::d3d::device, globals::d3d::context, aoPrevDepth.get(), *file);
			out.Close("ao_prev/ao_prev_depth.bin");
			r["aoPrevDepth"] = d;
			r["aoPrevDepthNote"] = "Start Sun Trace Earlier + Smooth Normals: the D3D11 copy of last frame's DepthMask the deferred normal prep reads";
		}
		r["note"] = "what RTAO's normal prep (DispatchAONormal) reads: depth (this frame's DepthMask), previous depth, last frame's normals and motion";
		out.WriteJson("ao_prev/inputs.json", r);
		sceneSnapshot.Section("ao_prev_inputs", true, "", json{ { "file", "ao_prev/inputs.json" } });
	});
	guarded("chunk_membership", [&] {
		out.WriteJson("geometry/chunk_membership.json", scene.ChunkMembership());
		sceneSnapshot.Section("chunk_membership", true, "", json{ { "file", "geometry/chunk_membership.json" } });
	});
}

void RayTracing::SnapshotTrace(const RayTracingRT::FrameInput& a_input)
{
	const std::uint32_t frame = globals::state->frameCount;
	if (!sceneSnapshot.Firing(frame) || sceneSnapshot.TraceCaptured())
		return;
	sceneSnapshot.NoteTraceTime(true);
	const std::int64_t start = Qpc();
	try {
		json screen = SnapshotScreen("screen/prepass", true, a_input.renderWidth, a_input.renderHeight);
		const bool any = screen.value("readBack", 0u) > 0;
		sceneSnapshot.Section("screen_prepass", any, any ? "" : "no target could be read back", screen);
	} catch (const std::exception& e) {
		sceneSnapshot.Section("screen_prepass", false, std::string("exception: ") + e.what());
	}
	try {
		SnapshotCpuSections(&a_input);
	} catch (const std::exception& e) {
		logger::warn("[RayTracing] Scene snapshot: CPU sections: {}", e.what());
	}
	logger::info("[RayTracing] Scene snapshot: trace-time sections in {:.0f} ms", static_cast<double>(Qpc() - start) * QpcMs());
}


namespace
{
	void SnapshotImageTapBody(ID3D11Texture2D* a_image, bool a_pq);

	void SnapshotImageTap(ID3D11Texture2D* a_image, bool a_pq)
	{
		try {
			SnapshotImageTapBody(a_image, a_pq);
		} catch (const std::exception& e) {
			Util::Screenshot::SetFinalImageTap(nullptr);
			if (g_snapshotOwner)
				g_snapshotOwner->sceneSnapshot.ImageDone(false, std::string("exception: ") + e.what());
		}
	}

	void SnapshotImageTapBody(ID3D11Texture2D* a_image, bool a_pq)
	{
		Util::Screenshot::SetFinalImageTap(nullptr);
		if (!g_snapshotOwner)
			return;
		auto& capture = g_snapshotOwner->sceneSnapshot;
		capture.SetTapInstalled(false);
		D3D11_TEXTURE2D_DESC desc{};
		a_image->GetDesc(&desc);
		if (desc.SampleDesc.Count != 1 || !Util::Screenshot::IsSupportedFormat(desc.Format)) {
			capture.ImageDone(false, std::format("unsupported image format {}", static_cast<int>(desc.Format)));
			return;
		}
		D3D11_TEXTURE2D_DESC sd = desc;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.BindFlags = 0;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		sd.MiscFlags = 0;
		winrt::com_ptr<ID3D11Texture2D> staging;
		if (FAILED(globals::d3d::device->CreateTexture2D(&sd, nullptr, staging.put()))) {
			capture.ImageDone(false, "staging texture not created");
			return;
		}
		auto* context = globals::d3d::context;
		context->CopyResource(staging.get(), a_image);
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (FAILED(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped))) {
			capture.ImageDone(false, "map failed");
			return;
		}
		std::string error;
		const auto path = capture.Out().Root() / "screen" / "final" / "final.png";
		std::error_code ec;
		std::filesystem::create_directories(path.parent_path(), ec);
		const bool ok = Util::Screenshot::SaveSdrPng(static_cast<const std::uint8_t*>(mapped.pData), mapped.RowPitch, desc, a_pq, 203.0f, 1000.0f, path, error);
		context->Unmap(staging.get(), 0);
		if (ok)
			capture.Out().Register("screen/final/final.png");
		capture.ImageDone(ok, ok ? "" : error);
	}
}

void RayTracing::SnapshotAfterGBuffer(float2 a_renderSize)
{
	const std::uint32_t frame = globals::state->frameCount;
	if (!sceneSnapshot.Firing(frame))
		return;
	try {
		const std::int64_t start = Qpc();
		if (!sceneSnapshot.TraceCaptured()) {
			const std::string reason = !RtWanted() ? "Ray Tracing is off (no trace this frame)" :
			                                         std::format("no trace this frame (Ray Tracing: {})", statusReason.empty() ? "not running" : statusReason);
			sceneSnapshot.Section("screen_prepass", false, reason);
			try {
				SnapshotCpuSections(nullptr);
			} catch (const std::exception& e) {
				sceneSnapshot.Section("cpu_sections", false, std::string("exception: ") + e.what());
			}
		}
		try {
			json screen = SnapshotScreen("screen/final", false, static_cast<std::uint32_t>(a_renderSize.x), static_cast<std::uint32_t>(a_renderSize.y));
			const bool any = screen.value("readBack", 0u) > 0;
			sceneSnapshot.Section("screen_final", any, any ? "" : "no target could be read back", screen);
		} catch (const std::exception& e) {
			sceneSnapshot.Section("screen_final", false, std::string("exception: ") + e.what());
		}
		// The presented image: the final-image tap (one owner at a time: the pipeline captures use it too).
		const bool tapBusy = pointCapture.Busy() || sunCapture.Busy() || aoCapture.Busy();
		if (tapBusy) {
			sceneSnapshot.Section("final_image", false, "another capture (point lights, sun or RTAO) holds the presented-image tap");
			sceneSnapshot.EndFiring(false);
		} else {
			g_snapshotOwner = this;
			Util::Screenshot::SetFinalImageTap(&SnapshotImageTap);
			sceneSnapshot.SetTapInstalled(true);
			sceneSnapshot.EndFiring(true);
		}
		logger::info("[RayTracing] Scene snapshot: after-G-buffer sections in {:.0f} ms", static_cast<double>(Qpc() - start) * QpcMs());
	} catch (const std::exception& e) {
		sceneSnapshot.Fail(std::string("exception after the G-buffer: ") + e.what());
	}
}

void RayTracing::DrawSnapshotUI()
{
	// Ray Tracing > Diagnostics > Capture Scene Snapshot (first: alphabetical).
	const bool busy = sceneSnapshot.Busy() || pointCapture.Busy() || sunCapture.Busy() || aoCapture.Busy();
	if (busy)
		ImGui::BeginDisabled();
	if (ImGui::Button("Capture Scene Snapshot")) {
		std::string error;
		snapshotError = sceneSnapshot.Arm(error) ? std::string() : error;
	}
	if (busy)
		ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("One static frame of everything Ray Tracing reads from the game (geometry, characters, alpha textures, lights, screen,");
		ImGui::Text("  camera, wind, water) for the offline scene library. Close the menu afterwards: the frame is taken 1 s later, with a");
		ImGui::Text("  short freeze. Written to Documents\\My Games\\Skyrim Special Edition\\SKSE\\CommunityShaders\\Capture\\scene-<time>-<cell>.");
		ImGui::Text("  Needs at least 4 GB free disk space. No change to the picture.");
	}
	ImGui::TextWrapped("  Snapshot: %s", snapshotError.empty() ? sceneSnapshot.StatusLine().c_str() : ("not started: " + snapshotError).c_str());
}
