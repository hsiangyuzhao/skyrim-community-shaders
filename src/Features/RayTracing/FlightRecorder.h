#pragma once

// (54e) S0.4 flight recorder (spec-s04 §4, Q0-4; decision §7.7): a preallocated ring of the last kFrames frames of Ray Tracing metadata
// (about 1 KB each), the settings as one full snapshot at the start of the ring plus the changes after it (changed keys only, with the frame
// number), written as JSON on request or on device removal. This header and FlightRecorder.cpp have no game or D3D dependency: the plugin
// feeds it (RayTracing::FlightRecordFrame), tools\screplay feeds it a synthetic sequence and round-trips the JSON (screplay flight-roundtrip).
//
// Precedent: aviation flight data recorders (a fixed-size loop of the last N minutes, dumped on an event); in engines, UE's crash-time
// "breadcrumbs" (GPU breadcrumbs / RHI context markers) and NVIDIA Aftermath markers.

#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace FlightRecorder
{
	inline constexpr std::uint32_t kFrames = 600;
	inline constexpr std::uint32_t kServices = 8;

	/// One Ray Tracing service's state on a frame (fixed size: the ring never allocates per frame).
	struct Service
	{
		char name[16]{};
		std::uint8_t running = 0;
		char reason[95]{};
	};

	/// One frame (POD, preallocated in the ring).
	struct Record
	{
		std::uint64_t frame = 0;
		double frameMs = 0.0;  // since the previous recorded frame
		float cpuMs = 0.0f;    // Ray Tracing's render-thread CPU this frame
		float gpuMs = -1.0f;   // (54f) raw: the RT queue's newest GPU time read back since the previous record (a frame a few submissions old); -1 = none arrived
		float gpuMsSmoothed = 0.0f;     // (54f) the menu's smoothed value, for reference only
		std::uint32_t gpuReadbacks = 0;  // (54f) GPU times read back since the previous record (> 1: only the newest is in gpuMs)
		std::uint64_t settingsHash = 0;
		std::uint32_t status = 0;  // RayTracing::Status
		char statusReason[96]{};
		std::uint32_t serviceCount = 0;
		std::array<Service, kServices> services{};
		std::uint32_t pointK = 0, pointScan = 0, pointSelected = 0;  // slots per pixel, sources scanned, sources selected
		std::uint32_t instances = 0, skinDraws = 0;
		std::uint32_t blasBuilds = 0, blasCompactions = 0, skinBuilds = 0, groupBuilds = 0;
		std::uint32_t sunFlags = 0, sunRules = 0;                          // TraceShadowsCS Params.z, Params.y >> 10 (0; older records carry a rules word)
		std::uint32_t pointFlags = 0, pointBodyRules = 0, pointParams = 0;  // TracePointLightsCS Params.z, Params.x >> 8 (only the debug view's bit), Params.w
		std::uint32_t hairFlags = 0;                                       // TraceHairCS Params.x
		std::uint8_t deviceRemoved = 0;
		std::uint8_t hang = 0;  // the frame took longer than kHangMs
		char note[128]{};
	};
	inline constexpr double kHangMs = 1000.0;

	/// A settings change (flattened key "a.b.c", its value as compact JSON).
	struct Change
	{
		std::uint64_t frame = 0;
		std::string key, value;
	};

	/// The ring. Plain struct: no globals (the plugin owns one, screplay makes its own).
	struct Ring
	{
		std::vector<Record> records;  // kFrames once Start() ran
		std::uint32_t head = 0;       // next slot
		std::uint32_t count = 0;
		std::map<std::string, std::string> base;  // the settings at baseFrame (the start of the ring)
		std::uint64_t baseFrame = 0;
		std::vector<Change> changes;              // after baseFrame, in frame order
		std::map<std::string, std::string> current;
		bool started = false;

		/// Preallocates the ring and takes the full settings snapshot (flattened).
		void Start(const nlohmann::json& a_settings, std::uint64_t a_frame);
		void Stop();
		/// Appends a frame (overwrites the oldest past kFrames; settings changes older than the ring's start fold into the snapshot).
		void Push(const Record& a_record);
		/// The settings as they are now: the changed keys become changes at a_frame. Returns true when something changed.
		bool NoteSettings(const nlohmann::json& a_settings, std::uint64_t a_frame);
		[[nodiscard]] std::uint64_t OldestFrame() const;
	};

	struct Header
	{
		std::string build, time, reason, location;
	};

	/// Flattens a JSON object into "a.b.c" -> compact value.
	void Flatten(const nlohmann::json& a_json, const std::string& a_prefix, std::map<std::string, std::string>& o_out);
	/// The ring as JSON (frames oldest first; the settings snapshot at the oldest frame; the changes after it).
	nlohmann::json ToJson(const Ring& a_ring, const Header& a_header);
	/// Reads ToJson's output back (the round-trip check). False with o_error on a malformed document.
	bool FromJson(const nlohmann::json& a_json, Ring& o_ring, Header& o_header, std::string& o_error);
	/// Copies a string into a fixed text field (truncated, always terminated).
	template <std::size_t N>
	void CopyText(const std::string& a_text, char (&o_field)[N])
	{
		std::size_t n = a_text.size() < N - 1 ? a_text.size() : N - 1;
		// (54e review F1) Cut on a UTF-8 character boundary: when the cut lands on a continuation byte (10xxxxxx), drop the whole character.
		if (n < a_text.size())
			while (n > 0 && (static_cast<unsigned char>(a_text[n]) & 0xC0u) == 0x80u)
				--n;
		for (std::size_t i = 0; i < n; ++i)
			o_field[i] = a_text[i];
		o_field[n] = 0;
	}
	/// FNV-1a 64 of a string (the settings hash).
	std::uint64_t Hash(const std::string& a_text);
}
