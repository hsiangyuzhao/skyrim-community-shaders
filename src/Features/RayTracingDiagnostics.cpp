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
	if (!backend.IsReady()) {
		selfTestReadyFrames = 0;
		return;
	}
	if (!selfTestRequested) {
		// Inside the black screen after a load (the first world frames, nothing visible yet) when there is one; when Ray Tracing was switched on
		// in play, after 120 frames of it running (once).
		++selfTestReadyFrames;
		if (!blackScreen && !inTransition && selfTestReadyFrames < 120)
			return;
	}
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

void RayTracing::FlightRecordFrame()
{
	// Called at the start of Prepass: records the frame that just ended (its flags are not reset yet).
	if (!flightRecorderOn) {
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
		flightSettingsHash = FlightRecorder::Hash(settingsJson.dump());
		flightRecorderStarted = true;
		flightSavedOnRemoval = false;
		flightLastQpc = static_cast<std::int64_t>(nowMs * 1000.0);
		flightWords = {};
		flightStatus = "Flight Recorder: recording (last 600 frames)";
		return;
	}
	// The settings change only through the menu: compared every frame while it is open, else every 60 frames.
	if ((globals::menu && globals::menu->IsEnabled) || ++flightSettingsCountdown >= 60) {
		flightSettingsCountdown = 0;
		json settingsJson;
		try {
			SaveSettings(settingsJson);
			flightSettingsHash = FlightRecorder::Hash(settingsJson.dump());
			flightRing.NoteSettings(settingsJson, frame - 1);
		} catch (...) {
		}
	}
	FlightRecorder::Record r;
	r.frame = frame - 1;
	r.frameMs = nowMs - static_cast<double>(flightLastQpc) / 1000.0;
	flightLastQpc = static_cast<std::int64_t>(nowMs * 1000.0);
	r.cpuMs = lastCpuMs;
	r.gpuMs = backend.GetStats().smoothedGpuMs;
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
	service("rtao", aoThisFrame, aoThisFrame ? "" : "not traced this frame");
	service("reflections", reflectThisFrame, reflectThisFrame ? "" : "not traced this frame");
	service("fog", backend.GetStats().fogTracedLastFrame, "");
	service("characters", !skinDraws.empty(), skinDraws.empty() ? "no character draws" : "");
	r.pointK = pointK;
	r.pointScan = flightWords.pointScan;
	r.pointSelected = pointSelector.GetStats().sources;
	r.instances = backend.GetStats().instancesLastFrame;
	r.skinDraws = static_cast<std::uint32_t>(skinDraws.size());
	r.blasBuilds = backend.GetStats().buildsLastFrame;
	r.blasCompactions = backend.GetStats().compactionsLastFrame;
	r.skinBuilds = backend.GetSkinStats().buildsLastFrame;
	r.groupBuilds = backend.GetSkinStats().groupBuildsLastFrame;
	r.sunFlags = flightWords.sunFlags;
	r.sunRules = flightWords.sunRules;
	r.pointFlags = flightWords.pointFlags;
	r.pointBodyRules = flightWords.pointBodyRules;
	r.pointParams = flightWords.pointParams;
	r.hairFlags = flightWords.hairFlags;
	r.deviceRemoved = backend.DeviceRemoved() ? 1 : 0;
	r.hang = r.frameMs > FlightRecorder::kHangMs ? 1 : 0;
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
		out << FlightRecorder::ToJson(flightRing, header).dump(1);
	if (!out) {
		flightStatus = std::format("Flight Recorder: could not write {}", path.string());
		logger::warn("[RayTracing] {}", flightStatus);
		return false;
	}
	flightStatus = std::format("Flight Recorder: {} frames written ({}) to SKSE\\CommunityShaders\\Perf\\flight-{}.json", flightRing.count, a_reason, stamp);
	logger::info("[RayTracing] {}", flightStatus);
	return true;
}
