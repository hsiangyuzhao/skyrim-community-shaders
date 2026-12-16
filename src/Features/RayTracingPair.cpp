// (54c) RT refactor S0.2: Ray Tracing > Diagnostics > Capture Fidelity Pair. One static frame recorded twice over: as a scene snapshot (the 54b
// format, minor version 2) and as the Backend's complete input stream since a fresh start plus that frame's raw outputs, so that tools\screplay
// can replay the GPU half headless and compare it bit for bit. Format and flow: specs\spec-batch54c.md.
#include "RayTracing.h"

#include "BuildLabel.h"
#include "Menu.h"
#include "State.h"
#include "Utils/OnScreenMessage.h"
#include "Utils/Screenshot.h"
#include "RayTracing/LightRec.h"
#include "RayTracing/SelectorMirror.h"  // (S3.1b B8.SF2) its status in pair.json

#include <format>

namespace
{
	std::int64_t PairQpc()
	{
		LARGE_INTEGER v;
		QueryPerformanceCounter(&v);
		return v.QuadPart;
	}
	double PairMs(std::int64_t a_ticks)
	{
		static LARGE_INTEGER f{};
		if (f.QuadPart == 0)
			QueryPerformanceFrequency(&f);
		return 1000.0 * static_cast<double>(a_ticks) / static_cast<double>(f.QuadPart);
	}
	constexpr std::uint64_t kPairMinFreeBytes = 20ull << 30;  // stream + captures + snapshot: a few GB; refused below 20 GB free
	constexpr double kPairMinRebuildSeconds = 5.0;            // at least this long after the restart
	constexpr std::uint32_t kPairStableFrames = 120;          // frames in a row without a new object, every queue empty
	constexpr double kPairRebuildTimeoutSeconds = 240.0;
	constexpr double kPairRecordTimeoutSeconds = 30.0;

	/// (54i) How a capture ended or why it did not start, on screen (54h's messages: above every menu, also without the HUD; before, the game's
	/// own notification, which the Performance Overlay covers). The user stands still and cannot watch the status line. Only at the end or
	/// before the start, never while recording. Messages are also not drawn on the frame whose image is taken (OnScreenMessage, CapturePending);
	/// arming clears older ones as well.
	void PairNotify(std::string a_text, Util::OnScreenMessage::Kind a_kind)
	{
		Util::OnScreenMessage::Show(std::move(a_text), a_kind);
	}

	/// A whole file written with the error checked (the render hook never throws: Deferred's Prepass call has no handler).
	bool PairWrite(const std::filesystem::path& a_path, const void* a_data, std::size_t a_bytes)
	{
		std::ofstream out(a_path, std::ios::binary | std::ios::trunc);
		out.write(static_cast<const char*>(a_data), static_cast<std::streamsize>(a_bytes));
		out.close();
		return !out.fail();
	}

	/// The pair folder's size on disk (a failed pair keeps its folder: the status line says how much).
	double PairFolderGB(const std::filesystem::path& a_folder)
	{
		std::error_code ec;
		std::uint64_t bytes = 0;
		for (auto it = std::filesystem::recursive_directory_iterator(a_folder, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
			std::error_code sizeError;
			if (it->is_regular_file(sizeError))
				bytes += it->file_size(sizeError);
		}
		return static_cast<double>(bytes) / 1e9;
	}
}

void RayTracing::PairFail(const std::string& a_reason)
{
	RayTracingLightRec::End(nullptr);  // (S3.1b C12) a failed pair keeps what it recorded, without an end blob
	std::string ignored;
	backend.AttachRecorder(nullptr, ignored);
	pairRecorder.Close(a_reason);
	if (sceneSnapshot.PairMode() && sceneSnapshot.GetState() == RayTracingSnapshot::Capture::State::Armed)
		sceneSnapshot.Fail("fidelity pair: " + a_reason);  // never fired: the snapshot button is free again
	pairPhase = PairPhase::Failed;
	// The folder stays (never deleted automatically); its size tells whether something worth reporting is in it.
	pairStatus = pairFolder.empty() ? "failed: " + a_reason : std::format("failed: {}; folder kept: {} ({:.2f} GB)", a_reason, pairFolder.string(), PairFolderGB(pairFolder));
	logger::warn("[RayTracing] Fidelity pair: {}", pairStatus);
	PairNotify(std::format("Fidelity capture failed: {}. Details: F11 > Ray Tracing > Diagnostics", a_reason), Util::OnScreenMessage::Kind::Error);
}

void RayTracing::PairFrameStart()
{
	if (pairPhase == PairPhase::Idle || pairPhase == PairPhase::Done || pairPhase == PairPhase::Failed)
		return;
	const std::int64_t now = PairQpc();
	auto* ui = RE::UI::GetSingleton();
	const bool menuOpen = (globals::menu && globals::menu->IsEnabled) || (ui && (ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)));
	switch (pairPhase) {
	case PairPhase::WaitMenu:
		if (PairMs(now - pairArmQpc) > 120000.0) {
			PairFail("no world frame with the menu closed within 120 s");
			return;
		}
		if (menuOpen || !globals::state->inWorld) {
			pairClosedQpc = 0;
			return;
		}
		if (pairClosedQpc == 0) {
			pairClosedQpc = now;
			return;
		}
		if (PairMs(now - pairClosedQpc) < 1000.0)
			return;
		if (!RtWanted()) {  // (54i) switched off after the button was pressed
			PairFail(PairOffReason());
			return;
		}
		if (status != Status::Active || !backend.IsReady()) {
			PairFail(std::format("Ray Tracing is not tracing (status: {})", statusReason.empty() ? "not active" : statusReason));
			return;
		}
		pairPhase = PairPhase::Restart;
		pairRestartThisFrame = true;
		pairStatus = "rebuilding: Ray Tracing restarts (stand still)";
		return;
	case PairPhase::Rebuilding:
		{
			if (!RtWanted()) {
				PairFail("Ray Tracing was switched off before the frame was recorded");
				return;
			}
			const double seconds = PairMs(now - pairRestartQpc) / 1000.0;
			if (seconds > kPairRebuildTimeoutSeconds) {
				PairFail(std::format("not rebuilt and stable within {:.0f} s ({})", kPairRebuildTimeoutSeconds, pairStatus));
				return;
			}
			if (!pairRecorder.Error().empty()) {
				PairFail(pairRecorder.Error());
				return;
			}
			const auto creations = pairRecorder.CreationRecords();
			const bool ready = backend.IsReady();
			const std::uint32_t queued = ready ? backend.QueuedBuilds() : 0;
			const std::uint32_t skinUploads = ready ? backend.PendingSkinUploads() : 0;
			const std::uint32_t alphaCopies = ready ? backend.PendingAlphaCopies() : 0;
			const std::uint32_t compactions = ready ? backend.CompactionsDue() : 0;
			const std::uint32_t materialCopies = ready ? backend.GetMaterialStats().texturesPending : 0;
			const bool quiet = ready && activeThisFrame && phase == Phase::Play && !menuOpen && queued == 0 && skinUploads == 0 && alphaCopies == 0 && compactions == 0 &&
			                   materialCopies == 0 && creations == pairLastCreations;
			pairLastCreations = creations;
			pairStableFrames = quiet ? pairStableFrames + 1 : 0;
			pairStatus = std::format("rebuilding ({:.0f} s): {} objects created, queued builds {}, character uploads {}, alpha copies {}, compactions {}, material copies {}; "
									 "stable {} / {} frames{}",
				seconds, creations, queued, skinUploads, alphaCopies, compactions, materialCopies, pairStableFrames, kPairStableFrames, menuOpen ? " (close the menu)" : "");
			if (seconds < kPairMinRebuildSeconds || pairStableFrames < kPairStableFrames)
				return;
			pairRecorder.ArmPreviousFrame();
			pairPhase = PairPhase::Recording;
			pairStableSinceQpc = now;
			pairSnapshotFired = false;
			pairStatus = "recording (stand still)";
			logger::info("[RayTracing] Fidelity pair: rebuilt and stable after {:.1f} s ({} records, {:.0f} MB); recording", seconds, pairRecorder.Records(),
				static_cast<double>(pairRecorder.Bytes()) / 1e6);
			return;
		}
	case PairPhase::Recording:
		{
			if (!pairRecorder.Error().empty()) {
				PairFail("recorder: " + pairRecorder.Error());
				return;
			}
			// The menu (or a pause) during the two capture frames would be in the snapshot's screen and presented image.
			if (menuOpen) {
				PairFail("the menu was opened during recording; capture again and keep the menu closed");
				return;
			}
			if (PairMs(now - pairStableSinceQpc) > kPairRecordTimeoutSeconds * 1000.0) {
				PairFail("the two capture frames did not run within 30 s (no trace: menu open, interior without lights, loading?)");
				return;
			}
			// Same frame: the recorded ExecuteFrame must have run in the frame the snapshot fired in (checked at the next frame start).
			if (pairSnapshotFired && !pairRecorder.RecordedFrameDone() && globals::state->frameCount != pairRecordedGameFrame) {
				PairFail("the snapshot's frame had no trace (the recorded frame would be a later one); capture again");
				return;
			}
			if (pairSnapshotFired && pairRecorder.CaptureRestarted()) {
				PairFail("the recorded frame's trace did not run (no free command context); capture again");
				return;
			}
			if (!pairSnapshotFired && pairRecorder.RecordedFrameNext()) {
				// This frame is the recorded one: the snapshot fires now (SnapshotFrameStart follows), the selection state before it is kept.
				pairSnapshotFired = true;
				pairRecordedGameFrame = globals::state->frameCount;
				sceneSnapshot.FirePair();
				std::vector<std::uint8_t> blob;
				json layout;
				pointSelector.StateBlob(blob, layout);
				std::error_code ec;
				std::filesystem::create_directories(pairFolder / "cpu", ec);
				if (ec || !PairWrite(pairFolder / "cpu" / "selector_before.bin", blob.data(), blob.size())) {
					PairFail("cpu\\selector_before.bin not written" + (ec ? ": " + ec.message() : std::string(" (disk full?)")));
					return;
				}
				pairCpu["selectorBefore"] = { { "file", "cpu/selector_before.bin" }, { "layout", layout }, { "when", "frame start of the recorded frame (before its selection)" } };
				pairCpu["rtFrameIndexAtFrameStart"] = frameIndex;
				return;
			}
			if (pairRecorder.RecordedFrameDone()) {
				std::vector<std::uint8_t> blob;
				json layout;
				pointSelector.StateBlob(blob, layout);
				if (!PairWrite(pairFolder / "cpu" / "selector_after.bin", blob.data(), blob.size())) {
					PairFail("cpu\\selector_after.bin not written (disk full?)");
					return;
				}
				pairCpu["selectorAfter"] = { { "file", "cpu/selector_after.bin" }, { "layout", layout }, { "when", "frame start of the frame after the recorded one" } };
				RayTracingLightRec::End(&pointSelector);  // (S3.1b C12) after the recorded frame's Select: the end blob
				// Nothing more is recorded: the Backend runs on without the recorder from here.
				std::string ignored;
				backend.AttachRecorder(nullptr, ignored);
				pairRecorder.Close(pairRecorder.Error());  // the End record carries any error (Close may add a failed final write)
				pairPhase = PairPhase::Finishing;
				pairStatus = "finishing (writing the snapshot)";
			}
			return;
		}
	case PairPhase::Finishing:
		{
			const auto state = sceneSnapshot.GetState();
			if (state == RayTracingSnapshot::Capture::State::Done || state == RayTracingSnapshot::Capture::State::Failed)
				PairFinish();
			return;
		}
	default:
		return;
	}
}

void RayTracing::PairRestart()
{
	// The switch-off path of this frame (scene, characters and their Backend objects released; nothing traced), then the Backend itself
	// stopped: the next frame starts it again exactly as a switch-on does, and from Initialize on every call goes into the stream.
	SwitchedOffFrame();
	if (backend.IsReady())
		backend.Shutdown(true);
	std::string error;
	if (!pairRecorder.Open(pairFolder, &backend, error) || !backend.AttachRecorder(&pairRecorder, error)) {
		PairFail("recorder: " + error);
		return;
	}
	// (S3.1b C12, s31b-definitions B1) The light-input recording: every Select from the first one after this restart (the Selector was just
	// cleared by the switch-off path) through the recorded frame's.
	if (!RayTracingLightRec::Begin(pairFolder, 0, error)) {
		PairFail(error);
		return;
	}
	pairPhase = PairPhase::Rebuilding;
	pairRestartQpc = PairQpc();
	pairLastCreations = 0;
	pairStableFrames = 0;
	logger::info("[RayTracing] Fidelity pair: Ray Tracing restarted with the recorder attached ({})", pairFolder.string());
}

void RayTracing::PairFinish()
{
	const bool snapshotOk = sceneSnapshot.GetState() == RayTracingSnapshot::Capture::State::Done;
	const std::string recorderError = pairRecorder.Error();  // a GPU-wait timeout, a failed stream / capture write: the pair is not usable
	const std::string lightRecError = RayTracingLightRec::Error();  // (S3.1b C12)
	pairCpu["rtFrame"] = "rt_frame.json (the snapshot section: frame index and rules word of the recorded frame's trace)";
	pairCpu["selectorAtTrace"] = "lights/selector_state.json (the snapshot section: after the recorded frame's selection, at trace time)";
	pairCpu["previousPLIdx"] = "backend/captures.jsonl set \"entry\": resource PointSources (last frame's light indices; the Backend copies them before the trace)";
	pairCpu["previousWide"] = "backend/captures.jsonl set \"entry\": resource PointWide";
	pairCpu["previousDepthPointTrace"] = "backend/captures.jsonl set \"previous-entry\": DepthMask of the frame before (copied after its trace into the point trace's previous depth)";
	pairCpu["aoNormalPrepInputs"] = "ao_prev/inputs.json (previous depth; last frame's normals and motion: screen/prepass)";
	pairCpu["chunkMembership"] = "geometry/chunk_membership.json";
	pairCpu["uploads"] = "backend/stream.bin: the recorded frame's ExecuteFrame record (GpuSource table, wall-test and opening records, instances, skin draws, bones, "
	                     "TraceConstants / PointTraceConstants / AOTraceConstants / ReflectTraceConstants / FogTraceConstants, lamp words)";
	const std::string cpuText = pairCpu.dump(1);
	const bool cpuOk = PairWrite(pairFolder / "cpu" / "cpu.json", cpuText.data(), cpuText.size());
	json pair{ { "format", "cs-fidelity-pair" }, { "version", 1 }, { "build", BuildLabel::kBuild }, { "streamVersion", RayTracingRT::kRecVersion },
		{ "recordedGameFrame", pairRecordedGameFrame }, { "recordedExecuteFrame", pairRecorder.RecordedFrameIndex() }, { "streamRecords", pairRecorder.Records() },
		{ "streamBytes", pairRecorder.Bytes() }, { "executeFrames", pairRecorder.Frames() }, { "captures", pairRecorder.CaptureSummary() },
		{ "snapshot", snapshotOk ? "manifest.json (this folder)" : "failed: " + sceneSnapshot.StatusLine() }, { "cpu", "cpu/cpu.json" },
		{ "sameFrame", "the snapshot fired on the recorded frame's frame start; the stream's entry / afterReady / outputs captures are of that frame's ExecuteFrame" } };
	// (S3.1b C12) Minor version 1: the light-input recording (lightrec\, s31b-definitions B1).
	pair["minor"] = 1;
	pair["lightrec"] = { { "folder", "lightrec/" }, { "format", RayTracingLightRec::kFormatVersion }, { "frames", RayTracingLightRec::Frames() }, { "bytes", RayTracingLightRec::Bytes() },
		{ "error", lightRecError },
		// (S3.1b B8.SF2) The selector mirror during the recording: the frames whose outputs it replaced, and its state at the end.
		{ "mirror", { { "adoptedFrames", RayTracingLightRec::AdoptedFrames() }, { "status", RayTracingSelectorMirror::Status() } } } };
	std::string error;
	if (!recorderError.empty())
		error = "recorder: " + recorderError;
	else if (!snapshotOk)
		error = "the snapshot did not finish (" + sceneSnapshot.StatusLine() + ")";
	else if (!cpuOk)
		error = "cpu\\cpu.json not written (disk full?)";
	else if (!lightRecError.empty())
		error = "lightrec: " + lightRecError;
	if (!error.empty())
		pair["error"] = error;
	const std::string pairText = pair.dump(1);
	if (!PairWrite(pairFolder / "pair.json", pairText.data(), pairText.size()) && error.empty())
		error = "pair.json not written (disk full?)";
	if (!error.empty()) {
		PairFail(error);
		return;
	}
	pairPhase = PairPhase::Done;
	pairStatus = std::format("done: {} (light-input recording: {} selections, {:.1f} MB)", pairFolder.string(), RayTracingLightRec::Frames(),
		static_cast<double>(RayTracingLightRec::Bytes()) / 1e6);  // (S3.1b C12)
	if (const auto& adopted = RayTracingLightRec::AdoptedFrames(); !adopted.empty())  // (S3.1b B8.SF2)
		pairStatus += std::format("; selector mirror diverged at frame {} (its outputs replaced the live ones that frame)", adopted.front());
	logger::info("[RayTracing] Fidelity pair: {}", pairStatus);
	PairNotify("Fidelity capture done", Util::OnScreenMessage::Kind::Done);
}

std::string RayTracing::PairOffReason() const
{
	// (54i) In the user's words: which switch to turn on.
	return settings.Enabled ? "Ray Tracing is switched off (Sun, Point Lights and RT AO are all Off). Nothing was captured" :
	                          "Ray Tracing is switched off. Nothing was captured";
}

void RayTracing::DrawPairUI()
{
	// Ray Tracing > Diagnostics > Capture Fidelity Pair (alphabetical: before Capture Scene Snapshot).
	const bool running = pairPhase != PairPhase::Idle && pairPhase != PairPhase::Done && pairPhase != PairPhase::Failed;
	const bool busy = running || sceneSnapshot.Busy() || pointCapture.Busy() || sunCapture.Busy() || aoCapture.Busy();
	if (busy)
		ImGui::BeginDisabled();
	if (ImGui::Button("Capture Fidelity Pair")) {
		std::string error;
		auto dir = logger::log_directory();
		try {
			if (!RtWanted())  // (54i) said at once, not a second after the menu closes
				throw std::runtime_error(PairOffReason());
			if (!dir)
				throw std::runtime_error("the SKSE log folder was not found");
			const auto root = *dir / "CommunityShaders" / "Capture";
			std::filesystem::create_directories(root);
			const auto space = std::filesystem::space(root);
			if (space.available < kPairMinFreeBytes)
				throw std::runtime_error(std::format("not enough free disk space: {:.1f} GB free, {:.0f} GB needed", static_cast<double>(space.available) / 1e9,
					static_cast<double>(kPairMinFreeBytes) / 1e9));
			std::string tag;
			for (char c : SnapshotCellTag())
				tag.push_back(std::isalnum(static_cast<unsigned char>(c)) ? c : '_');
			if (tag.size() > 40)
				tag.resize(40);
			const std::string stamp = Util::Screenshot::MakeStamp().substr(0, 15);
			auto folder = root / std::format("fidelity-{}-{}", stamp, tag.empty() ? "unknown" : tag);
			for (int i = 2; std::filesystem::exists(folder); ++i)
				folder = root / std::format("fidelity-{}-{}-{}", stamp, tag.empty() ? "unknown" : tag, i);
			std::filesystem::create_directories(folder);
			if (!sceneSnapshot.ArmPair(folder, error))
				throw std::runtime_error(error);
			pairFolder = folder;
			pairCpu = json::object();
			pairPhase = PairPhase::WaitMenu;
			pairArmQpc = PairQpc();
			pairClosedQpc = 0;
			pairStatus = "armed: close the menu and stand still until \"Fidelity capture done\" shows on the screen";
			Util::OnScreenMessage::Clear();  // (54i) an earlier message must not be in the recorded image
			logger::info("[RayTracing] Fidelity pair armed: {}", folder.string());
		} catch (const std::exception& e) {
			pairPhase = PairPhase::Failed;
			pairStatus = std::string("not started: ") + e.what();
			logger::warn("[RayTracing] Fidelity pair: {}", pairStatus);
			PairNotify(std::format("Fidelity capture not started: {}.", e.what()), Util::OnScreenMessage::Kind::Error);
		}
	}
	if (busy)
		ImGui::EndDisabled();
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("For the offline replay check: close the menu and stand still until \"Fidelity capture done\" shows on the screen (10 - 30 s; keep the menu closed). Ray Tracing restarts (a few seconds of");
		ImGui::Text("  game shadows while it rebuilds), every BLAS is built again, and once nothing changes any more one frame is recorded:");
		ImGui::Text("  a scene snapshot plus everything the ray tracer was given and what it produced. Written to Documents\\My Games\\");
		ImGui::Text("  Skyrim Special Edition\\SKSE\\CommunityShaders\\Capture\\fidelity-<time>-<cell>. Needs 20 GB free disk space; a pair takes a");
		ImGui::Text("  few GB. No change to the picture afterwards.");
	}
	ImGui::TextWrapped("  Fidelity pair: %s", pairPhase == PairPhase::Idle ? "idle" : pairStatus.c_str());
	if (running && RayTracingLightRec::Active())  // (S3.1b B8.N4) the light-input recording so far
		ImGui::TextWrapped("  Light-input recording: %u selections, %.1f MB", RayTracingLightRec::Frames(), static_cast<double>(RayTracingLightRec::Bytes()) / 1e6);
}
