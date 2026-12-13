#pragma once

// TEMPORARY (S2.1 only; DELETE IN S2.2 together with the Mirror Check). tools/screfrender/s21-definitions.md S21.0 / S21.4.
// The frozen pre-S2.1 light code, kept as the "control" of the in-game Light Registry Mirror Check (GitHub Scientist's control / candidate;
// Fowler's Branch by Abstraction / parallel change): Light Limit Fix's A2 "Lights Fade In and Out" statements with their original types
// (LightLimitFix.cpp at cd27bce70: UpdateLights :673-704 clock / snap, :733-738 fresh state, :777-817 step, :842-873 copies; PresenceShare
// :519-530; EffectiveLodDimmer / OrdinaryLodDimmer :440-517) and the engine-list walk Ray Tracing, Light Limit Fix and Window Light each did.
// The registry runs the moved copy (Utils/LightRegistryCore.h); while the Mirror Check is on the consumers run both and use THIS result
// wherever they differ, so behaviour stays that of cd27bce70. Do not edit except to delete.

#include "Features/LightLimitFix.h"

#include <array>
#include <chrono>
#include <unordered_map>
#include <vector>

namespace LegacyLights
{
	using LightData = LightLimitFix::LightData;

#pragma warning(push)
#pragma warning(disable: 4324)  // LightData is alignas(16)
	/// LightLimitFix::Presence at cd27bce70 (LightLimitFix.h:240-257).
	struct Presence
	{
		const void* niLight = nullptr;
		LightData data{};                    // the last upload without lodDimmer (fade = before lodDimmer); no position / rooms
		RE::NiPoint3 pos{};                  // its world position (the copy's)
		RE::NiPoint3 anchor{};               // its node's parent world position (the movement test)
		std::array<RE::NiNode*, 8> rooms{};  // its room / portal nodes (pointers only, never read: the copy's room bits)
		std::uint8_t roomCount = 0;
		bool roomsOverflow = false;  // more rooms than kept: no copy
		bool portalStrict = false;
		bool hasData = false;
		bool dynamic = false;     // by its census category (actor / player / effect / window beam)
		bool classified = false;
		bool shadowFlag = false;  // uploaded with its engine shadow map last frame: no copy (the slot is someone else's next)
		float level = 0.0f;       // the smoothed lodDimmer
		float target = 0.0f;      // (53s) the lodDimmer it moves toward (PresenceShare)
		std::uint32_t frame = 0;  // last UpdateLights it was in the engine's lists
	};

	/// One copy of a light that left the lists, as the copies loop (:857-866) read it.
	struct Copy
	{
		const RE::BSLight* light = nullptr;
		LightData data{};
		float level = 0.0f;
		RE::NiPoint3 pos{};
		bool portalStrict = false;
		std::uint8_t roomCount = 0;
		std::array<RE::NiNode*, 8> rooms{};
	};
#pragma warning(pop)

	/// The A2 state and statements (LightLimitFix members presence / presenceLast / presenceFrame / presenceCell / presenceWorld /
	/// presenceInterior / presenceWasOn / presencePlayer at cd27bce70).
	struct A2
	{
		std::unordered_map<const RE::BSLight*, Presence> presence;
		std::chrono::steady_clock::time_point presenceLast{};
		std::uint32_t presenceFrame = 0;
		const void* presenceCell = nullptr;
		const void* presenceWorld = nullptr;
		bool presenceInterior = false;
		bool presenceWasOn = false;
		RE::NiPoint3 presencePlayer{};
		bool presenceSnap = false;
		float presenceAlpha = 1.0f;

		/// :673-704 (the clock is passed in: the same time point as the registry's).
		void Begin(std::chrono::steady_clock::time_point a_now, bool a_presenceOn);
		/// :733-738.
		Presence* Touch(const RE::BSLight* a_light, const RE::NiLight* a_niLight, bool& o_fresh);
		/// :777-817. a_classified / a_dynamic: ClassifyCached's result if it was called for this light this frame (called only while
		/// !p->classified). a_lod: EffectiveLodDimmer(light) (the same call, made once by the caller). Returns false: dropped (FadedOut).
		bool Step(Presence* p, bool a_fresh, LightData& io_light, const RE::NiLight* a_niLight, float a_lod, bool a_lit, bool a_classified, bool a_dynamic,
			bool& o_fading);
		/// :842-873 up to the emission: the copies in map order.
		void Copies(std::vector<Copy>& o_copies);
		/// :519-530 (a_enabled = Light Limit Fix loaded and Lights Fade In and Out on).
		[[nodiscard]] float Share(const RE::BSLight* a_light, bool a_enabled) const;
	};

	/// LightLimitFix::EffectiveLodDimmer at cd27bce70 (:440-452) with its OrdinaryLodDimmer (:455-517).
	float EffectiveLodDimmer(RE::BSLight* a_light);

	/// The walk every consumer did (activeLights, then activeShadowLights; non-null; in order). False: the lists could not be read.
	bool WalkLists(std::vector<RE::BSLight*>& o_lights);
}
