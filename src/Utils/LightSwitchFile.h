#pragma once

#include "Utils/LightSwitch.h"

#include <nlohmann/json.hpp>

/// How LightKind::Switches are written in the "Inverse Square Lighting" section of the settings (tools/light_kind_test.cpp compiles this file).
namespace LightKind
{
	inline constexpr const char* kListKey = "Lights Turned Off";
	inline constexpr const char* kNoSourceKey = "Lights Without a Source Brightness";
	inline constexpr const char* kStatusKey = "Status Glow Brightness";

	namespace File
	{
		inline std::string Text(const nlohmann::json& a_object, const char* a_key)
		{
			const auto it = a_object.find(a_key);
			return it != a_object.end() && it->is_string() ? it->get<std::string>() : std::string();
		}
		inline Record ReadRecord(const nlohmann::json& a_object, const char* a_plugin, const char* a_id)
		{
			const auto id = a_object.find(a_id);
			return { LowerCase(Text(a_object, a_plugin)), id != a_object.end() && id->is_number_unsigned() ? id->get<std::uint32_t>() : 0u };
		}
	}

	/// Takes over what a_section says. What it does not mention stays as it is in io_switches. Never throws on odd content.
	inline void ReadSwitches(const nlohmann::json& a_section, Switches& io_switches)
	{
		if (!a_section.is_object())
			return;
		auto& s = io_switches;
		if (const auto list = a_section.find(kListKey); list != a_section.end() && list->is_object()) {
			s.lights.clear();
			s.scenes.clear();
			if (const auto it = list->find("lights"); it != list->end() && it->is_array()) {
				for (const auto& item : *it) {
					if (!item.is_object())
						continue;
					OffLight off;
					off.light = { File::ReadRecord(item, "plugin", "id"), File::Text(item, "node") };
					off.scene = File::ReadRecord(item, "placePlugin", "placeId");
					off.sceneName = File::Text(item, "place");
					off.name = File::Text(item, "name");
					off.kind = FromKey(File::Text(item, "kind"));
					if (!off.light.Empty() && !s.Lists(off.light))
						s.lights.push_back(std::move(off));
				}
			}
			if (const auto it = list->find("places"); it != list->end() && it->is_array()) {
				for (const auto& item : *it) {
					if (!item.is_object())
						continue;
					OffScene off{ File::ReadRecord(item, "plugin", "id"), FromKey(File::Text(item, "kind")), File::Text(item, "place") };
					if (!off.scene.Empty() && SceneKind(off.kind))
						s.scenes.push_back(std::move(off));
				}
			}
			const auto flag = [&](const char* a_key) {
				const auto it = list->find(a_key);
				return it != list->end() && it->is_boolean() && it->get<bool>();
			};
			s.noSourceOff = flag("noSourceEverywhere");
			s.skyFillOff = flag("skyFillEverywhere");
		}
		const auto number = [&](const char* a_key, float& io_value) {
			if (const auto it = a_section.find(a_key); it != a_section.end() && it->is_number())
				if (const float value = it->get<float>(); std::isfinite(value))
					io_value = std::clamp(value, 0.0f, kMaxBrightness);
		};
		number(kNoSourceKey, s.noSourceBrightness);
		number(kStatusKey, s.statusBrightness);
	}

	/// Adds the switches to a_section.
	inline void WriteSwitches(const Switches& a_switches, nlohmann::json& io_section)
	{
		auto lights = nlohmann::json::array();
		for (const auto& off : a_switches.lights)
			lights.push_back({ { "plugin", off.light.reference.plugin }, { "id", off.light.reference.id }, { "node", off.light.node }, { "placePlugin", off.scene.plugin },
				{ "placeId", off.scene.id }, { "place", off.sceneName }, { "name", off.name }, { "kind", KeyOf(off.kind) } });
		auto places = nlohmann::json::array();
		for (const auto& off : a_switches.scenes)
			places.push_back({ { "plugin", off.scene.plugin }, { "id", off.scene.id }, { "place", off.sceneName }, { "kind", KeyOf(off.kind) } });
		io_section[kListKey] = { { "lights", std::move(lights) }, { "places", std::move(places) }, { "noSourceEverywhere", a_switches.noSourceOff },
			{ "skyFillEverywhere", a_switches.skyFillOff } };
		io_section[kNoSourceKey] = a_switches.noSourceBrightness;
		io_section[kStatusKey] = a_switches.statusBrightness;
	}

	/// What the next start would bring back from a_onDisk, against what is set now. No flag that could be cleared by mistake.
	[[nodiscard]] inline bool Unsaved(const Switches& a_now, const nlohmann::json& a_onDisk)
	{
		Switches saved;
		ReadSwitches(a_onDisk, saved);
		nlohmann::json now, then;
		WriteSwitches(a_now, now);
		WriteSwitches(saved, then);
		return now != then;
	}
}
