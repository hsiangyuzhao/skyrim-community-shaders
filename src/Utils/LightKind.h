#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

/**
 * @brief What a light is, and whether the user turned it off: the one definition, without engine types (tools/light_kind_test.cpp compiles this
 * file). The light registry reads the facts from the engine (LightKinds.cpp) and is the only caller of Decide and Verdict.
 *
 * A kind follows from data only: which engine system holds a pointer to the light, what the light hangs on, what burns or glows next to it.
 * Never from a light's, node's, model's or plugin's name.
 */
namespace LightKind
{
	enum class Kind : std::uint8_t
	{
		Unknown = 0,       ///< not decided yet, or an actor's light no rule claims: treated like any other light
		LightSpell,        ///< candlelight and the like
		CastingHand,       ///< a spell held in the hand, a ward
		HeldLight,         ///< torch, lantern in the hand
		EquipmentGlow,     ///< a light on another worn or held item, or of its enchantment
		StatusGlow,        ///< hit and status effects, a creature's own light
		Projectile,        ///< projectile, explosion, hazard on the ground
		ObjectWindowFill,  ///< on an object with lit window glass, next to that glass, indoors
		FlameFixture,      ///< on an object with flames
		WindowGlow,        ///< on a building with lit windows, outdoors
		OtherEmitter,      ///< on any other object
		SunBeam,           ///< the big shadow-casting spot through a window or a hole in the roof
		WindowFill,        ///< placed on its own by a lit window
		SkyFill,           ///< placed on its own, coloured by the sky, no window near it
		FlameCompanion,    ///< placed on its own by a flame
		GlowCompanion,     ///< placed on its own by something that glows or carries lights
		NoSource,          ///< placed on its own with nothing near it that could give the light
		Count
	};

	/// How a kind is written in files (settings, light census). Never change one.
	inline constexpr std::array<const char*, static_cast<std::size_t>(Kind::Count)> kKeys = { "Unknown", "LightSpell", "CastingHand", "HeldLight", "EquipmentGlow",
		"StatusGlow", "Projectile", "ObjectWindowFill", "FlameFixture", "WindowGlow", "OtherEmitter", "SunBeam", "WindowFill", "SkyFill", "FlameCompanion",
		"GlowCompanion", "NoSource" };
	[[nodiscard]] constexpr const char* KeyOf(Kind a_kind) { return kKeys[static_cast<std::size_t>(a_kind)]; }
	[[nodiscard]] inline Kind FromKey(std::string_view a_key)
	{
		const auto it = std::find(kKeys.begin(), kKeys.end(), a_key);
		return it == kKeys.end() ? Kind::Unknown : static_cast<Kind>(it - kKeys.begin());
	}

	/// The groups of the settings.
	enum class Group : std::uint8_t
	{
		None = 0,
		SunAndWindows,
		Fixtures,
		OtherEmitters,
		TorchesAndLightSpells,
		CastingAndProjectiles,
		StatusGlow,
		NoSource,
		ExteriorWindows,
		Count
	};

	[[nodiscard]] constexpr Group GroupOf(Kind a_kind, bool a_ownModel = false)
	{
		switch (a_kind) {
		case Kind::LightSpell:
		case Kind::HeldLight:
			return Group::TorchesAndLightSpells;
		case Kind::CastingHand:
		case Kind::Projectile:
			return Group::CastingAndProjectiles;
		case Kind::EquipmentGlow:
		case Kind::StatusGlow:
			return Group::StatusGlow;
		case Kind::ObjectWindowFill:
		case Kind::SunBeam:
		case Kind::WindowFill:
		case Kind::SkyFill:
			return Group::SunAndWindows;
		case Kind::FlameFixture:
		case Kind::FlameCompanion:
			return Group::Fixtures;
		case Kind::OtherEmitter:
			return a_ownModel ? Group::Fixtures : Group::OtherEmitters;
		case Kind::GlowCompanion:
			return Group::OtherEmitters;
		case Kind::WindowGlow:
			return Group::ExteriorWindows;
		case Kind::NoSource:
			return Group::NoSource;
		default:
			return Group::None;
		}
	}

	/// How far a light placed on its own may stand from what it belongs to (census of the whole load order: the share of flame-coloured flickering
	/// lights with a flame in reach is flat from here on, chance matches keep growing).
	inline constexpr float kSourceReach = 200.0f;
	/// A shadow-casting spot beyond this radius is a sun beam.
	inline constexpr float kBeamRadius = 4096.0f;

	/// The nearest thing of each sort: distance from the light to it, negative = none within reach.
	struct Surroundings
	{
		bool known = false;  ///< everything around the light has its 3D and was looked at
		float flame = -1.0f;
		float glow = -1.0f;  ///< a surface with a glow map
		float lit = -1.0f;   ///< a light of another object
		float pane = -1.0f;  ///< glass lit by the sky
	};

	/// How an actor's light was recognised. All false: nothing claims it.
	struct ActorFacts
	{
		bool lightEffect = false;     ///< the light of one of its active light effects
		bool caster = false;          ///< the light of one of its magic casters, or under a caster's node
		bool heldLight = false;       ///< under an equipped item that is a light
		bool equipment = false;       ///< under another equipped item, or under a weapon enchantment's root
		bool statusProof = false;     ///< on the actor's root itself, or under the 3D of a hit effect on it
	};

	struct Facts
	{
		bool readable = false;   ///< the engine data could be read
		bool owner = false;      ///< an object reference owns it
		bool actor = false;      ///< ... an actor
		bool transient = false;  ///< ... a projectile, an explosion or a hazard
		ActorFacts onActor;
		bool bodyless = false;  ///< a placed light without a model of its own
		bool ownModel = false;  ///< a placed light with one
		bool projected = false;  ///< the engine draws a shadow map for it (a property, not a kind)
		bool spot = false;
		float radius = 0.0f;
		bool interior = false;
		bool followsSky = false;  ///< its emittance source is a region
		bool flickers = false;
		// Lights on an object: the object's own surfaces.
		bool objectKnown = false;   ///< they were looked at (its 3D is there and its particle systems are loaded)
		bool objectFlame = false;
		bool objectPane = false;    ///< a surface with external emittance (candles and lamps have them too: glass only together with followsSky)
		float paneDistance = -1.0f;  ///< from the light to the nearest such surface's centre
		// Lights on their own.
		Surroundings around;
	};

	/// The kind. First rule that holds wins. Unknown while a fact the answer needs is missing.
	[[nodiscard]] inline Kind Decide(const Facts& f)
	{
		if (!f.readable)
			return Kind::Unknown;
		if (f.actor) {
			if (f.onActor.lightEffect)
				return Kind::LightSpell;
			if (f.onActor.caster)
				return Kind::CastingHand;
			if (f.onActor.heldLight)
				return Kind::HeldLight;
			if (f.onActor.equipment)
				return Kind::EquipmentGlow;
			// A status glow casts no shadow, a torch must: only on proof, not because nothing else was found.
			return f.onActor.statusProof ? Kind::StatusGlow : Kind::Unknown;
		}
		if (!f.owner || f.transient)
			return Kind::Projectile;
		const auto within = [](float a_distance) { return a_distance >= 0.0f && a_distance <= kSourceReach; };
		if (!f.bodyless) {
			if (!f.objectKnown)
				return Kind::Unknown;
			const bool glass = f.objectPane && f.followsSky;
			if (f.interior && !f.projected && glass && within(f.paneDistance))
				return Kind::ObjectWindowFill;
			if (f.objectFlame)
				return Kind::FlameFixture;
			if (!f.interior && glass)
				return Kind::WindowGlow;
			return Kind::OtherEmitter;
		}
		if (f.projected && f.spot && f.radius > kBeamRadius)
			return Kind::SunBeam;
		const auto& a = f.around;
		if (!a.known)
			return Kind::Unknown;
		if (f.followsSky)
			return within(a.pane) ? Kind::WindowFill : Kind::SkyFill;
		if (within(a.flame))
			return Kind::FlameCompanion;
		if (within(a.glow) || within(a.lit))
			return Kind::GlowCompanion;
		if (within(a.pane))
			return Kind::WindowFill;
		return Kind::NoSource;
	}

	/// Only a light placed on its own needs its surroundings, and not when it is a sun beam.
	[[nodiscard]] inline bool NeedsSurroundings(const Facts& f)
	{
		return f.readable && f.owner && !f.actor && !f.transient && f.bodyless && !(f.projected && f.spot && f.radius > kBeamRadius);
	}

	/// Lights that come and go with an actor or a spell: no identity that lasts, nothing about them is saved.
	[[nodiscard]] constexpr bool Temporary(Kind a_kind)
	{
		return a_kind == Kind::LightSpell || a_kind == Kind::CastingHand || a_kind == Kind::HeldLight || a_kind == Kind::EquipmentGlow ||
		       a_kind == Kind::StatusGlow || a_kind == Kind::Projectile;
	}

	/// Where a light was found. The addresses are only compared: the game uses the memory of a light that ended for the next one.
	struct Sighting
	{
		const void* niLight = nullptr;
		const void* owner = nullptr;
		const void* parent = nullptr;  ///< the node it hangs on
		std::uint32_t frame = 0;
	};
	/// Whether the light at an address must be recognised anew. One that was away or hangs elsewhere must, whatever its address says; not one placed on
	/// its own (a_alone): its owner says what it is, and working out its surroundings again would light it for a moment.
	[[nodiscard]] constexpr bool Anew(const Sighting& a_before, const Sighting& a_now, bool a_alone)
	{
		if (a_before.niLight != a_now.niLight || a_before.owner != a_now.owner)
			return true;
		return !a_alone && (a_now.frame - a_before.frame > 1u || a_before.parent != a_now.parent);
	}
	/// Whether a new look at an actor's light replaces what was said of it. What it was recognised by may go before the light does: only another pointer
	/// to it overrules one.
	[[nodiscard]] constexpr bool Overrules(Kind a_new, Kind a_old)
	{
		return a_old == Kind::Unknown || a_new == Kind::LightSpell || a_new == Kind::CastingHand || a_new == Kind::HeldLight || a_new == Kind::EquipmentGlow;
	}

	// ---- What glows on an object ----

	enum class Emitter : std::uint8_t
	{
		Flame,     ///< additive particles
		Glow,      ///< a surface with a glow map
		External,  ///< a surface lit by its emittance source (window glass, when that source is a region)
	};

	/// The material facts of a surface that decides whether it glows on the screen.
	struct SurfaceFacts
	{
		bool particles = false;
		bool effectShader = false;
		bool additive = false;  ///< alpha blending with destination factor one
		bool lightingShader = false;
		bool ownEmit = false, external = false, glowMap = false;
		bool pbr = false;           ///< a PBR material shows its emission only through a texture
		bool pbrEmission = false;   ///< ... and has one
		float emission = 0.0f;      ///< brightest channel x multiplier
	};
	/// False: it gives no light worth matching.
	[[nodiscard]] inline bool EmitterOf(const SurfaceFacts& s, Emitter& o_emitter)
	{
		if (s.effectShader) {
			o_emitter = Emitter::Flame;
			return s.particles && s.additive;
		}
		if (!s.lightingShader || (s.pbr && !s.pbrEmission))
			return false;
		if (s.external) {
			o_emitter = Emitter::External;  // whatever its colour is now: it follows the time of day, the kind must not
			return true;
		}
		o_emitter = Emitter::Glow;
		return (s.glowMap || (s.pbr && s.ownEmit)) && s.emission > 0.05f;
	}

	/// What a light may belong to, in world space.
	struct Source
	{
		enum class Type : std::uint8_t
		{
			Flame,
			Glow,
			Lit,
			Pane
		};
		Type type;
		float position[3];
		float radius;
	};
	/// Takes a_source into o_around if it is the nearest of its type (the distance to its surface). a_reach: kSourceReach for the kind; the page
	/// shows distances from further away.
	inline void Consider(const float (&a_light)[3], const Source& a_source, Surroundings& io_around, float a_reach = kSourceReach)
	{
		const float d[3] = { a_light[0] - a_source.position[0], a_light[1] - a_source.position[1], a_light[2] - a_source.position[2] };
		const float reach = a_reach + a_source.radius;
		const float d2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
		if (!(d2 <= reach * reach))
			return;
		const float distance = std::max(std::sqrt(d2) - a_source.radius, 0.0f);
		float& nearest = a_source.type == Source::Type::Flame ? io_around.flame :
		                 a_source.type == Source::Type::Glow  ? io_around.glow :
		                 a_source.type == Source::Type::Lit   ? io_around.lit :
		                                                        io_around.pane;
		if (nearest < 0.0f || distance < nearest)
			nearest = distance;
	}
}
