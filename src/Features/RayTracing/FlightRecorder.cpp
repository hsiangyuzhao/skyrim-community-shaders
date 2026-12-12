// (54e) S0.4 flight recorder: the ring and its JSON writer / reader (FlightRecorder.h). No game or D3D dependency.

#include "FlightRecorder.h"

#include <algorithm>
#include <cstring>
#include <format>

namespace FlightRecorder
{
	namespace
	{
		template <std::size_t N>
		std::string Text(const char (&a_field)[N])
		{
			return std::string(a_field, strnlen(a_field, N));
		}
		std::string Hex(std::uint64_t a_v)
		{
			return std::format("{:016x}", a_v);
		}
		std::string Hex32(std::uint32_t a_v)
		{
			return std::format("0x{:08x}", a_v);
		}
		std::uint32_t ParseHex32(const std::string& a_text)
		{
			return static_cast<std::uint32_t>(std::stoul(a_text, nullptr, 16));
		}
	}

	std::uint64_t Hash(const std::string& a_text)
	{
		std::uint64_t h = 0xcbf29ce484222325ull;
		for (const unsigned char c : a_text) {
			h ^= c;
			h *= 0x100000001b3ull;
		}
		return h;
	}

	void Flatten(const nlohmann::json& a_json, const std::string& a_prefix, std::map<std::string, std::string>& o_out)
	{
		if (a_json.is_object() && !a_json.empty()) {
			for (auto it = a_json.begin(); it != a_json.end(); ++it)
				Flatten(it.value(), a_prefix.empty() ? it.key() : a_prefix + "." + it.key(), o_out);
			return;
		}
		o_out[a_prefix] = a_json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);  // (54e review F1) never throws on bad UTF-8
	}

	void Ring::Start(const nlohmann::json& a_settings, std::uint64_t a_frame)
	{
		records.assign(kFrames, Record{});  // preallocated once (about 1 KB each)
		head = 0;
		count = 0;
		base.clear();
		Flatten(a_settings, "", base);
		current = base;
		baseFrame = a_frame;
		changes.clear();
		started = true;
	}

	void Ring::Stop()
	{
		records.clear();
		records.shrink_to_fit();
		base.clear();
		current.clear();
		changes.clear();
		changes.shrink_to_fit();
		head = count = 0;
		started = false;
	}

	std::uint64_t Ring::OldestFrame() const
	{
		if (count == 0)
			return baseFrame;
		const std::uint32_t oldest = count < kFrames ? 0u : head;
		return records[oldest].frame;
	}

	void Ring::Push(const Record& a_record)
	{
		if (!started || records.size() != kFrames)
			return;
		records[head] = a_record;
		head = (head + 1) % kFrames;
		count = std::min(count + 1, kFrames);
		// The snapshot stays "at the start of the ring": changes the ring no longer covers fold into it.
		const std::uint64_t oldest = OldestFrame();
		std::size_t fold = 0;
		while (fold < changes.size() && changes[fold].frame <= oldest) {
			base[changes[fold].key] = changes[fold].value;
			++fold;
		}
		if (fold) {
			changes.erase(changes.begin(), changes.begin() + static_cast<std::ptrdiff_t>(fold));
		}
		baseFrame = std::max(baseFrame, oldest);
	}

	bool Ring::NoteSettings(const nlohmann::json& a_settings, std::uint64_t a_frame)
	{
		if (!started)
			return false;
		std::map<std::string, std::string> now;
		Flatten(a_settings, "", now);
		bool changed = false;
		for (const auto& [key, value] : now) {
			const auto it = current.find(key);
			if (it == current.end() || it->second != value) {
				changes.push_back({ a_frame, key, value });
				changed = true;
			}
		}
		for (const auto& [key, value] : current) {
			if (!now.contains(key)) {
				changes.push_back({ a_frame, key, "(removed)" });
				changed = true;
			}
		}
		if (changed)
			current = std::move(now);
		return changed;
	}

	nlohmann::json ToJson(const Ring& a_ring, const Header& a_header)
	{
		using nlohmann::json;
		json j;
		j["format"] = "cs-rt-flight-recorder";
		j["version"] = 1;
		j["build"] = a_header.build;
		j["time"] = a_header.time;
		j["reason"] = a_header.reason;
		j["location"] = a_header.location;
		j["frameCapacity"] = kFrames;
		json settings = json::object();
		for (const auto& [key, value] : a_ring.base)
			settings[key] = value;
		j["settingsSnapshot"] = { { "frame", a_ring.baseFrame }, { "values", settings } };
		json changes = json::array();
		for (const auto& c : a_ring.changes)
			changes.push_back({ { "frame", c.frame }, { "key", c.key }, { "value", c.value } });
		j["settingsChanges"] = changes;
		json frames = json::array();
		const std::uint32_t first = a_ring.count < kFrames ? 0u : a_ring.head;
		for (std::uint32_t i = 0; i < a_ring.count; ++i) {
			const Record& r = a_ring.records[(first + i) % kFrames];
			json services = json::array();
			for (std::uint32_t s = 0; s < std::min(r.serviceCount, kServices); ++s)
				services.push_back({ { "name", Text(r.services[s].name) }, { "running", r.services[s].running != 0 }, { "reason", Text(r.services[s].reason) } });
			frames.push_back({ { "frame", r.frame }, { "frameMs", r.frameMs }, { "cpuMs", r.cpuMs }, { "gpuMs", r.gpuMs }, { "gpuMsSmoothed", r.gpuMsSmoothed }, { "gpuReadbacks", r.gpuReadbacks }, { "settingsHash", Hex(r.settingsHash) },
				{ "status", r.status }, { "statusReason", Text(r.statusReason) }, { "services", services },
				{ "point", { { "slotsPerPixel", r.pointK }, { "scanned", r.pointScan }, { "selected", r.pointSelected } } },
				{ "instances", r.instances }, { "skinDraws", r.skinDraws },
				{ "builds", { { "blas", r.blasBuilds }, { "compactions", r.blasCompactions }, { "skin", r.skinBuilds }, { "groups", r.groupBuilds } } },
				{ "flags", { { "sun", Hex32(r.sunFlags) }, { "sunRules", Hex32(r.sunRules) }, { "point", Hex32(r.pointFlags) }, { "pointBodyRules", Hex32(r.pointBodyRules) },
							   { "pointParams", Hex32(r.pointParams) }, { "hair", Hex32(r.hairFlags) } } },
				{ "deviceRemoved", r.deviceRemoved != 0 }, { "hang", r.hang != 0 }, { "note", Text(r.note) } });
		}
		j["frames"] = frames;
		return j;
	}

	bool FromJson(const nlohmann::json& a_json, Ring& o_ring, Header& o_header, std::string& o_error)
	{
		try {
			if (a_json.value("format", std::string()) != "cs-rt-flight-recorder" || a_json.value("version", 0) != 1) {
				o_error = "not a flight-recorder file of version 1";
				return false;
			}
			o_header.build = a_json["build"];
			o_header.time = a_json["time"];
			o_header.reason = a_json["reason"];
			o_header.location = a_json["location"];
			o_ring = Ring{};
			o_ring.records.assign(kFrames, Record{});
			o_ring.started = true;
			o_ring.baseFrame = a_json["settingsSnapshot"]["frame"];
			for (auto it = a_json["settingsSnapshot"]["values"].begin(); it != a_json["settingsSnapshot"]["values"].end(); ++it)
				o_ring.base[it.key()] = it.value().get<std::string>();
			for (const auto& c : a_json["settingsChanges"])
				o_ring.changes.push_back({ c["frame"].get<std::uint64_t>(), c["key"].get<std::string>(), c["value"].get<std::string>() });
			const auto& frames = a_json["frames"];
			if (frames.size() > kFrames) {
				o_error = "more frames than the ring holds";
				return false;
			}
			for (const auto& f : frames) {
				Record r;
				r.frame = f["frame"];
				r.frameMs = f["frameMs"];
				r.cpuMs = f["cpuMs"];
				r.gpuMs = f["gpuMs"];
				r.gpuMsSmoothed = f.value("gpuMsSmoothed", 0.0f);  // (54f) absent in older files
				r.gpuReadbacks = f.value("gpuReadbacks", 0u);
				r.settingsHash = std::stoull(f["settingsHash"].get<std::string>(), nullptr, 16);
				r.status = f["status"];
				CopyText(f["statusReason"].get<std::string>(), r.statusReason);
				for (const auto& s : f["services"]) {
					if (r.serviceCount >= kServices)
						break;
					auto& out = r.services[r.serviceCount++];
					CopyText(s["name"].get<std::string>(), out.name);
					out.running = s["running"].get<bool>() ? 1 : 0;
					CopyText(s["reason"].get<std::string>(), out.reason);
				}
				r.pointK = f["point"]["slotsPerPixel"];
				r.pointScan = f["point"]["scanned"];
				r.pointSelected = f["point"]["selected"];
				r.instances = f["instances"];
				r.skinDraws = f["skinDraws"];
				r.blasBuilds = f["builds"]["blas"];
				r.blasCompactions = f["builds"]["compactions"];
				r.skinBuilds = f["builds"]["skin"];
				r.groupBuilds = f["builds"]["groups"];
				r.sunFlags = ParseHex32(f["flags"]["sun"]);
				r.sunRules = ParseHex32(f["flags"]["sunRules"]);
				r.pointFlags = ParseHex32(f["flags"]["point"]);
				r.pointBodyRules = ParseHex32(f["flags"]["pointBodyRules"]);
				r.pointParams = ParseHex32(f["flags"]["pointParams"]);
				r.hairFlags = ParseHex32(f["flags"]["hair"]);
				r.deviceRemoved = f["deviceRemoved"].get<bool>() ? 1 : 0;
				r.hang = f["hang"].get<bool>() ? 1 : 0;
				CopyText(f["note"].get<std::string>(), r.note);
				o_ring.records[o_ring.head] = r;
				o_ring.head = (o_ring.head + 1) % kFrames;
				++o_ring.count;
			}
			o_ring.current = o_ring.base;
			for (const auto& c : o_ring.changes)
				o_ring.current[c.key] = c.value;
		} catch (const std::exception& e) {
			o_error = std::format("malformed flight-recorder file: {}", e.what());
			return false;
		}
		return true;
	}
}
