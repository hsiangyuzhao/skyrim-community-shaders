#pragma once

#include "Utils/LightKind.h"

#include <cctype>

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
	[[nodiscard]] inline std::string LowerCase(std::string_view a_text)
	{
		std::string text(a_text);
		for (char& c : text)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return text;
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
