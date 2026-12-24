#pragma once

#include "Utils/LightKind.h"

#include <span>

/**
 * @brief Lights the user turned off, and how bright two kinds are: rules, identity and fades, without engine types
 * (tools/light_kind_test.cpp compiles this file). The light registry applies them where it hands out the frame's lights, so everything that is lit,
 * traced or drawn by a light sees the same answer.
 */
namespace LightKind
{
	/// The number a form has inside its plugin: the same whatever the load order.
	[[nodiscard]] constexpr std::uint32_t LocalId(std::uint32_t a_formId)
	{
		return (a_formId >> 24) == 0xFEu ? a_formId & 0xFFFu : a_formId & 0xFFFFFFu;
	}
	[[nodiscard]] constexpr bool MadeByTheGame(std::uint32_t a_formId) { return (a_formId >> 24) == 0xFFu; }
	/// Latin letters only: the name of a plugin in any code page stays itself.
	[[nodiscard]] inline std::string LowerCase(std::string_view a_text)
	{
		std::string text(a_text);
		for (char& c : text)
			if (c >= 'A' && c <= 'Z')
				c += 'a' - 'A';
		return text;
	}
	/// Text of the game as it can be saved and found again: UTF-8 stays, any other byte is spelled out (<9f>), always the same way.
	[[nodiscard]] inline std::string Savable(std::string_view a_text)
	{
		std::string out;
		for (std::size_t i = 0; i < a_text.size();) {
			const auto byte = [&](std::size_t k) { return static_cast<unsigned char>(a_text[k]); };
			const unsigned char lead = byte(i);
			const std::size_t length = lead < 0x80 ? 1 : lead >= 0xC2 && lead <= 0xDF ? 2 : lead >= 0xE0 && lead <= 0xEF ? 3 : lead >= 0xF0 && lead <= 0xF4 ? 4 : 0;
			bool valid = length != 0 && i + length <= a_text.size();
			for (std::size_t k = 1; valid && k < length; ++k)
				valid = (byte(i + k) & 0xC0) == 0x80;
			if (valid && length == 3)
				valid = !(lead == 0xE0 && byte(i + 1) < 0xA0) && !(lead == 0xED && byte(i + 1) > 0x9F);
			if (valid && length == 4)
				valid = !(lead == 0xF0 && byte(i + 1) < 0x90) && !(lead == 0xF4 && byte(i + 1) > 0x8F);
			if (valid) {
				out.append(a_text.substr(i, length));
				i += length;
			} else {
				constexpr char digits[] = "0123456789abcdef";
				out += { '<', digits[lead >> 4], digits[lead & 15], '>' };
				++i;
			}
		}
		return out;
	}

	/// A record: its plugin (lower case) and its number there.
	struct Record
	{
		std::string plugin;
		std::uint32_t id = 0;
		[[nodiscard]] bool Empty() const { return plugin.empty(); }
		auto operator<=>(const Record&) const = default;
	};
	/// Which light: the reference it belongs to and its node there ("placed" for a placed light; a light on an object is told from its neighbours by
	/// its node, not by its number, which another lighting mod would change).
	struct Identity
	{
		Record reference;
		std::string node;
		[[nodiscard]] bool Empty() const { return reference.Empty(); }
		auto operator<=>(const Identity&) const = default;
	};
	inline constexpr std::string_view kPlacedNode = "placed";

	/// a_names: the light's node, its parent and so on, up to the reference's root. A node Light Placer made names its light by itself. Names only
	/// say which light it is, never what it is.
	[[nodiscard]] inline std::string NodeFrom(std::span<const std::string_view> a_names, bool a_placed)
	{
		std::string chain;
		for (std::size_t i = 0; i < a_names.size(); ++i) {
			if (a_names[i].starts_with("LP_"))
				return Savable(a_names[i]);
			if (i)
				chain += '<';
			chain += a_names[i];
		}
		return a_placed ? std::string(kPlacedNode) : Savable(chain);
	}
	/// A plugin as records name it. To find the plugin again, compare this: a name with bytes that are not UTF-8 is not the name of a file.
	[[nodiscard]] inline std::string PluginKey(std::string_view a_plugin) { return Savable(LowerCase(a_plugin)); }
	[[nodiscard]] inline Record RecordFrom(std::string_view a_plugin, std::uint32_t a_formId)
	{
		return MadeByTheGame(a_formId) || a_plugin.empty() ? Record{} : Record{ PluginKey(a_plugin), LocalId(a_formId) };
	}

	/// What can be said about a light of the list now. Only what is certain: a light that is merely far away is not missing.
	enum class OffState : std::uint8_t
	{
		Off,        ///< here, and off
		Projected,  ///< here, but the game draws a shadow map for it: not supported yet, it is on
		NotNearby,  ///< its object is not loaded
		NotFound,   ///< its object is here and carries no such light, or its place is this one and has no such object
		PluginOff,  ///< its plugin is not active
		NotWorking  ///< nothing is turned off at all now: Light Limit Fix is not loaded
	};
	struct OffFacts
	{
		bool working = true;
		bool lightHere = false, projected = false;
		bool pluginActive = false;
		bool objectExists = false;  ///< the game knows the reference
		bool objectLoaded = false;  ///< ... and it has its 3D
		bool insideItsPlace = false;  ///< the player is in the interior the light belongs to (all of an interior is loaded at once)
	};
	[[nodiscard]] constexpr OffState StateFrom(const OffFacts& f)
	{
		if (!f.working)
			return OffState::NotWorking;
		if (f.lightHere)
			return f.projected ? OffState::Projected : OffState::Off;
		if (!f.pluginActive)
			return OffState::PluginOff;
		if (f.objectLoaded || (f.insideItsPlace && !f.objectExists))
			return OffState::NotFound;
		return OffState::NotNearby;
	}

	struct OffLight
	{
		Identity light;
		Record scene;
		// Only shown.
		std::string sceneName, name;
		Kind kind = Kind::Unknown;
	};
	/// All lights of a kind in one place: an interior, or a world space.
	struct OffScene
	{
		Record scene;
		Kind kind = Kind::Unknown;
		std::string sceneName;
	};

	/// Only these two may be turned off in the whole game.
	enum class Everywhere : std::uint8_t
	{
		NoSource,
		SkyFill
	};
	/// A kind that can be turned off for a place: its lights stay there.
	[[nodiscard]] constexpr bool SceneKind(Kind a_kind)
	{
		return a_kind != Kind::Unknown && a_kind != Kind::SunBeam && a_kind < Kind::Count && !Temporary(a_kind);
	}
	/// A single light of it may be turned off (status glows are gone before one could).
	[[nodiscard]] constexpr bool SingleKind(Kind a_kind) { return a_kind != Kind::StatusGlow && a_kind != Kind::EquipmentGlow && a_kind != Kind::SunBeam; }

	inline constexpr float kMaxBrightness = 2.0f;

	/// The settings. Saved except where noted.
	struct Switches
	{
		std::vector<OffLight> lights;
		std::vector<OffScene> scenes;
		bool noSourceOff = false;
		bool skyFillOff = false;
		float noSourceBrightness = 1.0f;
		float statusBrightness = 1.0f;

		// Not saved.
		bool regularFalloffOff = false;  ///< the light editor's two switches, while it is on
		bool inverseSquareOff = false;

		/// Something needs the kinds of all lights, those on their own included.
		[[nodiscard]] bool KindRules() const { return noSourceOff || skyFillOff || !scenes.empty(); }
		[[nodiscard]] bool NeedsKinds() const { return KindRules() || noSourceBrightness != 1.0f || statusBrightness != 1.0f; }
		/// Whether a light is listed.
		[[nodiscard]] bool Lists(const Identity& a_light) const
		{
			return !a_light.Empty() && std::any_of(lights.begin(), lights.end(), [&](const OffLight& a_off) { return a_off.light == a_light; });
		}
		/// The kinds turned off in a place, one bit each.
		[[nodiscard]] std::uint32_t KindsOff(const Record& a_scene) const
		{
			std::uint32_t kinds = 0;
			for (const auto& off : scenes)
				if (off.scene == a_scene && SceneKind(off.kind))
					kinds |= Bit(off.kind);
			return kinds;
		}
		/// Every light as the mods made it: the lists, the two rules for the whole game, and a brightness of 0.
		void TurnAllOn()
		{
			lights.clear();
			scenes.clear();
			noSourceOff = skyFillOff = false;
			for (float* brightness : { &noSourceBrightness, &statusBrightness })
				if (*brightness <= 0.0f)
					*brightness = 1.0f;
		}
		[[nodiscard]] static constexpr std::uint32_t Bit(Kind a_kind) { return 1u << static_cast<std::uint32_t>(a_kind); }
		[[nodiscard]] bool Any() const { return NeedsKinds() || !lights.empty() || regularFalloffOff || inverseSquareOff; }
	};

	struct LightView
	{
		Kind kind = Kind::Unknown;
		bool undecided = false;  ///< the kind is still being worked out
		bool projected = false;
		bool pointLight = true;
		bool inverseSquare = false;
		bool single = false;               ///< turned off by itself
		std::uint32_t sceneKindsOff = 0;  ///< Switches::KindsOff of its place
	};
	struct Verdict
	{
		enum class Why : std::uint8_t
		{
			On,
			Single,
			Scene,
			Everywhere,
			Editor,
			Waiting,  ///< a kind rule is in force and the kind is not known yet
		};
		Why why = Why::On;
		float brightness = 1.0f;
		[[nodiscard]] bool Off() const { return why != Why::On && why != Why::Waiting; }
	};

	[[nodiscard]] inline Verdict Judge(const Switches& s, const LightView& a_light)
	{
		Verdict v;
		using Why = Verdict::Why;
		// The editor's switches always took shadow-casting point lights too. The list does not: the game would go on drawing their shadow maps.
		if (a_light.pointLight && (a_light.inverseSquare ? s.inverseSquareOff : s.regularFalloffOff))
			v.why = Why::Editor;
		if (!a_light.projected && v.why == Why::On) {
			const auto kind = a_light.kind;
			if (a_light.single && SingleKind(kind))
				v.why = Why::Single;
			else if ((kind == Kind::NoSource && s.noSourceOff) || (kind == Kind::SkyFill && s.skyFillOff))
				v.why = Why::Everywhere;
			else if (a_light.sceneKindsOff & Switches::Bit(kind))
				v.why = Why::Scene;
			else if (a_light.undecided && (s.noSourceOff || s.skyFillOff || a_light.sceneKindsOff != 0))
				v.why = Why::Waiting;
		}
		if (v.Off())
			v.brightness = 0.0f;
		else if (GroupOf(a_light.kind) == Group::NoSource)
			v.brightness = std::clamp(s.noSourceBrightness, 0.0f, kMaxBrightness);
		else if (GroupOf(a_light.kind) == Group::StatusGlow)
			v.brightness = std::clamp(s.statusBrightness, 0.0f, kMaxBrightness);
		return v;
	}

	/// The factor on a light's brightness: exactly what the verdict says at rest, a straight ramp in between.
	class Fade
	{
	public:
		static constexpr float kSeconds = 0.5f;       ///< from full to none
		static constexpr float kWaitSeconds = 1.5f;  ///< a new light stays dark at most this long for want of its kind

		/// a_new: the light was not there before (it starts where it belongs instead of fading there).
		float Step(const Verdict& a_verdict, bool a_new, float a_seconds)
		{
			if (a_new) {
				waiting = a_verdict.why == Verdict::Why::Waiting;
				waited = 0.0f;
				value = waiting ? 0.0f : a_verdict.brightness;
				return value;
			}
			if (a_verdict.why != Verdict::Why::Waiting)
				waiting = false;
			if (waiting) {
				waited += a_seconds;
				if (waited < kWaitSeconds)
					return value;
				waiting = false;  // lit after all; the page says it was not recognised
				gaveUp = true;
			}
			const float step = std::max(a_seconds, 0.0f) / kSeconds;
			value = value < a_verdict.brightness ? std::min(value + step, a_verdict.brightness) : std::max(value - step, a_verdict.brightness);
			return value;
		}
		[[nodiscard]] float Value() const { return value; }
		[[nodiscard]] bool GaveUp() const { return gaveUp; }

	private:
		float value = 1.0f;
		float waited = 0.0f;
		bool waiting = false;
		bool gaveUp = false;
	};
}
