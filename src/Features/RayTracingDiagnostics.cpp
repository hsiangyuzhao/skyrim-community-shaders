// (54e) RT refactor S0.4 in-game diagnostics (spec-s04 §4, Q0-4): F11 > Ray Tracing > Ray Tracing > Diagnostics > Self-Test (the Backend's
// device self-test, once after the first world frame and on the button) and Flight Recorder (the last 600 frames of metadata, saved on the
// button and on device removal). The provenance view "Deciding Family" lives with the other character debug views (RayTracing.cpp,
// OverlayCS CHAR_DEBUG view 3).
#include "RayTracing.h"

#include "BuildLabel.h"
#include "Menu.h"
#include "State.h"
#include "Utils/FrameTrace.h"
#include "Utils/Screenshot.h"

#include <chrono>
#include <format>
#include <fstream>

namespace
{
	std::string LocalTime()
	{
		const auto now = std::chrono::system_clock::now();
		const std::time_t t = std::chrono::system_clock::to_time_t(now);
		std::tm local{};
		localtime_s(&local, &t);
		char text[32];
		std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
		return text;
	}
	double SteadyMs()
	{
		return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
	const char* PointDropName(int a_drop)
	{
		switch (a_drop) {
		case -1: return "not running in this state";
		case 0: return "";
		case 1: return "the frame was not traced";
		case 2: return "no free command context";
		case 3: return "traced without the characters (Early Prep did not pair)";
		case 4: return "no light selected / resources";
		case 5: return "the frame ended before the point lights";
		case 6: return "the point lights ended before the denoiser";
		case 7: return "denoised without history";
		case 8: return "a target texture was not available";
		case 9: return "nothing to trace in yet";
		case 10: return "the trace could not be submitted";
		case 11: return "the trace went out without the point lights";
		default: return "other";
		}
	}
	const char* StatusName(int a_status)
	{
		static constexpr const char* kNames[] = { "off", "unavailable", "failed", "inactive", "waiting", "active" };
		return a_status >= 0 && a_status < 6 ? kNames[a_status] : "?";
	}
}

void RayTracing::RunSelfTestIfDue()
{
	if (selfTestDone && selfTestReport.lazyPending) {
		// The background part (the pipeline states made on first use): one check of its future per frame until it is in.
		if (backend.SelfTestCollect(selfTestReport, false)) {
			const std::string text = selfTestReport.Text();
			if (selfTestReport.passed)
				logger::info("[RayTracing] {}", text);
			else
				logger::warn("[RayTracing] {}", text);
		}
		if (!selfTestRequested)
			return;
	}
	if (!backend.IsReady())
		return;
	if (selfTestRequested) {
		// "Run Self-Test Again": the user's choice, now (the menu disables the button while the background part still runs; a request that
		// arrives then waits for it instead of blocking this thread).
		if (backend.SelfTestBusy())
			return;
	} else if (!blackScreen) {
		// (54e review F5) The automatic run: only inside a loading screen's black frames (after the load, before the fade-in: nothing is
		// visible), never in the fade-in or in play. Ray Tracing switched on in play: pending until the next loading screen.
		selfTestPendingLoad = true;
		return;
	}
	// (54o) Only the user's Run Self-Test Again makes the diagnostic pipelines not made yet (tasks of the compile queue, counted as a diagnostic).
	backend.SetSelfTestCompilesDiagnostics(selfTestRequested);
	selfTestPendingLoad = false;
	selfTestRequested = false;
	selfTestDone = true;
	selfTestReport = backend.SelfTest();
	selfTestTime = LocalTime();
	if (!selfTestReport.passed)
		logger::warn("[RayTracing] {}", selfTestReport.Text());  // a pass is logged once the background part is in
}

void RayTracing::NoteFlightWords(const RayTracingRT::FrameInput& a_input)
{
	flightWords.sunFlags = std::bit_cast<std::uint32_t>(a_input.constants.params[2]);
	flightWords.sunRules = static_cast<std::uint32_t>(a_input.constants.params[1]) >> 10;
	if (const auto* p = a_input.pointLights) {
		flightWords.pointFlags = std::bit_cast<std::uint32_t>(p->constants.params[2]);
		flightWords.pointBodyRules = static_cast<std::uint32_t>(p->constants.params[0]) >> 8;
		flightWords.pointParams = static_cast<std::uint32_t>(p->constants.params[3]);
		flightWords.pointScan = p->scan;
	} else {
		flightWords.pointFlags = flightWords.pointBodyRules = flightWords.pointParams = flightWords.pointScan = 0;
	}
	flightWords.hairFlags = a_input.hair ? std::bit_cast<std::uint32_t>(a_input.hair->constants.params[0]) : 0u;
}

void RayTracing::NoteFlightTrace(const RayTracingRT::FrameInput& a_input, bool a_traced)
{
	// (54f) Right after ExecuteFrame: this frame's fog list, characters and build counts. On an Early Prep frame the builds and skinning went
	// out in PrepareFrame of this same frame and ExecuteFrame keeps those counts; the next frame's Early Prep overwrites them (and refills
	// skinDraws) before the next Prepass records this frame, which is why they are copied here. A frame that did not trace records zeros.
	if (!a_traced)
		return;
	const auto& st = backend.GetStats();
	flightLatch.fogTraced = a_input.fog != nullptr && st.fogTracedLastFrame;
	flightLatch.instances = st.instancesLastFrame;
	flightLatch.skinDraws = static_cast<std::uint32_t>(skinDraws.size());
	flightLatch.blasBuilds = st.buildsLastFrame;
	flightLatch.blasCompactions = st.compactionsLastFrame;
	flightLatch.skinBuilds = backend.GetSkinStats().buildsLastFrame;
	flightLatch.groupBuilds = backend.GetSkinStats().groupBuildsLastFrame;
}

void RayTracing::FlightRecordFrame()
{
	// Called at the start of Prepass: records the frame that just ended (its flags are not reset yet).
	if (!flightRecorderOn) {
		backend.ClearDeviceRemovedSeen();  // (54e review F2) a plain store
		if (flightRecorderStarted) {
			flightRing.Stop();
			flightRecorderStarted = false;
			flightStatus = "Flight Recorder: off (its memory released)";
		}
		return;
	}
	if (!globals::state)
		return;
	const std::uint64_t frame = globals::state->frameCount;
	const double nowMs = SteadyMs();
	if (!flightRecorderStarted) {
		json settingsJson;
		try {
			SaveSettings(settingsJson);
		} catch (...) {
		}
		flightRing.Start(settingsJson, frame);
		flightSettingsHash = FlightRecorder::Hash(settingsJson.dump(-1, ' ', false, json::error_handler_t::replace));
		flightRecorderStarted = true;
		flightSavedOnRemoval = false;
		backend.ClearDeviceRemovedSeen();  // (54e review F2) a removal before the recording started is not this ring's
		flightLastQpc = static_cast<std::int64_t>(nowMs * 1000.0);
		flightWords = {};
		flightGpuReadsSeen = backend.GetStats().gpuTimesRead;  // (54f)
		flightStatus = "Flight Recorder: recording (last 600 frames)";
		return;
	}
	// (54e review F5) Settings change through the menu (compared once when it closes) or LoadSettings (a preset / reload: flagged there);
	// never polled while playing.
	const bool menuOpen = globals::menu && globals::menu->IsEnabled;
	const bool menuClosed = flightMenuWasOpen && !menuOpen;
	flightMenuWasOpen = menuOpen;
	if (menuClosed || flightSettingsDirty) {
		flightSettingsDirty = false;
		json settingsJson;
		try {
			SaveSettings(settingsJson);
			flightSettingsHash = FlightRecorder::Hash(settingsJson.dump(-1, ' ', false, json::error_handler_t::replace));
			flightRing.NoteSettings(settingsJson, frame - 1);
		} catch (...) {
		}
	}
	FlightRecorder::Record r;
	r.frame = frame - 1;
	r.frameMs = nowMs - static_cast<double>(flightLastQpc) / 1000.0;
	flightLastQpc = static_cast<std::int64_t>(nowMs * 1000.0);
	r.cpuMs = lastCpuMs;
	// (54f) Raw, not smoothed: the newest GPU time read back since the last record (time stamps come back a few submissions late), -1 when
	// none arrived; the count says how many arrived (more than one: only the newest is kept). The smoothed value rides along for reference.
	const auto& gpuStats = backend.GetStats();
	r.gpuReadbacks = gpuStats.gpuTimesRead - flightGpuReadsSeen;
	flightGpuReadsSeen = gpuStats.gpuTimesRead;
	r.gpuMs = r.gpuReadbacks > 0 ? gpuStats.lastGpuMs : -1.0f;
	r.gpuMsSmoothed = gpuStats.smoothedGpuMs;
	r.settingsHash = flightSettingsHash;
	r.status = static_cast<std::uint32_t>(status);
	FlightRecorder::CopyText(statusReason.empty() ? std::string(StatusName(static_cast<int>(status))) : statusReason, r.statusReason);
	auto service = [&](const char* a_name, bool a_running, const std::string& a_reason) {
		if (r.serviceCount >= FlightRecorder::kServices)
			return;
		auto& s = r.services[r.serviceCount++];
		FlightRecorder::CopyText(a_name, s.name);
		s.running = a_running ? 1 : 0;
		FlightRecorder::CopyText(a_reason, s.reason);
	};
	service("trace", activeThisFrame, activeThisFrame ? std::string() : std::string(StatusName(static_cast<int>(status))) + (statusReason.empty() ? "" : ": " + statusReason));
	service("interior", interiorThisFrame, "");
	service("point", pointThisFrame, PointDropName(pointDrop));
	// (54f) From the latch taken when the trace went out: aoThisFrame is consumed by DrawAmbientOcclusion before this record (it read "not
	// traced" on every frame), and Early Prep has refilled skinDraws and the build counts for the next frame by now.
	service("rtao", flightLatch.aoTraced, !flightLatch.aoTraced ? "not traced this frame" : aoComposited ? "" : "traced, not mixed in (Screen Space GI did not run or the filter stopped)");
	service("reflections", flightLatch.reflectTraced, flightLatch.reflectTraced ? "" : "not traced this frame");
	service("fog", flightLatch.fogTraced, flightLatch.fogTraced ? "" : "not traced this frame");
	service("characters", flightLatch.skinDraws > 0, flightLatch.skinDraws > 0 ? "" : "no character draws");
	r.pointK = pointK;
	r.pointScan = flightWords.pointScan;
	r.pointSelected = pointSelector.GetStats().sources;
	r.instances = flightLatch.instances;
	r.skinDraws = flightLatch.skinDraws;
	r.blasBuilds = flightLatch.blasBuilds;
	r.blasCompactions = flightLatch.blasCompactions;
	r.skinBuilds = flightLatch.skinBuilds;
	r.groupBuilds = flightLatch.groupBuilds;
	r.sunFlags = flightWords.sunFlags;
	r.sunRules = flightWords.sunRules;
	r.pointFlags = flightWords.pointFlags;
	r.pointBodyRules = flightWords.pointBodyRules;
	r.pointParams = flightWords.pointParams;
	r.hairFlags = flightWords.hairFlags;
	r.deviceRemoved = backend.TakeDeviceRemoved() ? 1 : 0;  // (54e review F2) sticky across the Backend shutdown of the failing frame
	// (54e review F5) Not across a loading screen: the first frame after one spans the whole load (Prepass does not run during it).
	r.hang = r.frameMs > FlightRecorder::kHangMs && !inTransition ? 1 : 0;
	flightRing.Push(r);
	flightWords = {};  // the next frame's trace sets them again (zero = no trace that frame)
	if (r.deviceRemoved && !flightSavedOnRemoval) {
		flightSavedOnRemoval = true;
		SaveFlightRecorder("device removed");
	}
}

bool RayTracing::SaveFlightRecorder(const char* a_reason)
{
	if (!flightRecorderStarted || flightRing.count == 0) {
		flightStatus = "Flight Recorder: nothing recorded yet";
		return false;
	}
	const auto dir = logger::log_directory();
	if (!dir) {
		flightStatus = "Flight Recorder: no log directory; nothing written";
		return false;
	}
	const std::filesystem::path folder = *dir / "CommunityShaders" / "Perf";
	const std::string stamp = Util::Screenshot::MakeStamp();
	const std::filesystem::path path = folder / std::format("flight-{}.json", stamp);
	FlightRecorder::Header header;
	header.build = BuildLabel::kBuild;
	header.time = LocalTime();
	header.reason = a_reason;
	const auto location = Util::FrameTrace::CurrentLocation();
	header.location = std::format("{} {} ({}, {}, {})", location.interior ? "interior" : location.world, location.cell, location.x, location.y, location.z);
	std::error_code ec;
	std::filesystem::create_directories(folder, ec);
	std::ofstream out(path, std::ios::binary);
	if (out)
		out << FlightRecorder::ToJson(flightRing, header).dump(1, ' ', false, json::error_handler_t::replace);  // (54e review F1) never throws on bad UTF-8 (cell names, cut text)
	if (!out) {
		flightStatus = std::format("Flight Recorder: could not write {}", path.string());
		logger::warn("[RayTracing] {}", flightStatus);
		return false;
	}
	flightStatus = std::format("Flight Recorder: {} frames written ({}) to SKSE\\CommunityShaders\\Perf\\flight-{}.json", flightRing.count, a_reason, stamp);
	logger::info("[RayTracing] {}", flightStatus);
	return true;
}
