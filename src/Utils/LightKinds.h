#pragma once

#include "Utils/LightKind.h"
#include "Utils/LightSources.h"

#include <cstdint>
#include <unordered_map>
#include <vector>

/**
 * @brief The engine side of LightKind.h: reads the facts, keeps each light's answer. Owned by the light registry (Registry::KindOf); world thread.
 *
 * A light is looked at when it is first asked for. What it hangs on decides at once; only a light placed on its own needs its surroundings, and
 * those are gathered by Prepare, which the registry runs only while something uses them.
 */
namespace Util::LightRegistry
{
	class KindTable
	{
	public:
		struct Entry
		{
			/// Read again from the light at every At; between two calls only compared, never followed.
			RE::NiLight* niLight = nullptr;
			RE::TESObjectREFR* owner = nullptr;  ///< null as soon as the light has none
			LightKind::Sighting seen;
			LightKind::Kind kind = LightKind::Kind::Unknown;
			LightKind::Facts facts;
			bool settled = false;  ///< nothing about it can still change
			std::uint32_t serial = 0;  ///< another number, another light, whatever the addresses say
			double since = 0.0;    ///< seconds played when it was first seen
			double nextLook = 0.0;
			std::uint32_t asked = 0;  ///< SourceTable::Revision its answer rests on
		};
		/// The clock: seconds played, standing still behind loading screens; and the frame, for forgetting.
		struct Now
		{
			double seconds = 0.0;
			std::uint32_t frame = 0;
		};

		/// The light's entry, looked at now if it is new or due. Null: it has no NiLight, or its memory does not read.
		const Entry* At(RE::BSLight* a_light, const Now& a_now);
		/// The entry as it stands (no look, no engine memory read); null when there is none for this very light.
		const Entry* Find(const RE::BSLight* a_light, const void* a_niLight) const;

		enum class Pace : std::uint8_t
		{
			Playing,  ///< once a frame
			Loading,  ///< a frame behind the loading screen
			Arrived   ///< everything is there now: a whole round, whatever was looked at before
		};
		/// The surroundings of a_lights, for at most a_ms milliseconds; the rest at the next call.
		void Prepare(const std::vector<RE::BSLight*>& a_lights, const Now& a_now, double a_ms, Pace a_pace);

		/// The world was left (a loading screen).
		void Leave();
		void Trim(std::uint32_t a_frame);

		struct Cost
		{
			double lastMs = 0.0;
			double loadMs = 0.0;  ///< since the last Leave, all calls
			std::uint32_t objects = 0;
			LightKind::SourceTable::Size table;
			bool complete = false;  ///< every loaded reference was looked at once
			std::uint32_t roundFrames = 0;  ///< the last whole round: how many frames it took, and references it saw
			std::uint32_t roundReferences = 0;
		};
		[[nodiscard]] Cost GetCost() const;
		/// How far the nearest flame, glow, light and window are, for the page (SourceTable::Nearest).
		[[nodiscard]] LightKind::Surroundings Nearest(const float (&a_position)[3]) const { return sources_.Nearest(a_position); }

		static constexpr double kRetrySeconds = 0.15;
		static constexpr double kGiveUpSeconds = LightKind::SourceTable::kGiveUpSeconds;  ///< then a light on an object is decided on what is known
		static constexpr double kActorLookSeconds = 0.5;  ///< an actor's light may be there before its item is attached: looked at in every frame
		static constexpr double kActorRelookSeconds = 1.0;
		static constexpr double kRoundSeconds = 1.0;  ///< between two rounds over the loaded references
		static constexpr double kAskedRoundMs = 100.0;  ///< ... at least, by the wall clock, when a light waits for its answer

	private:
		void Answer(const std::vector<Entry*>& a_alone, double a_now, double a_until);
		/// Whether anything on a base object can give light, in whatever state a reference to it is.
		struct Object
		{
			bool shines = false;
			bool known = false;
			bool temporary = false;  ///< made by the running game: its number is used again
			double since = 0.0, nextLook = 0.0;
		};

		void Look(RE::BSLight* a_light, Entry& io_entry, double a_now);
		const Object& ObjectOf(RE::TESObjectREFR* a_ref, RE::FormID a_base, double a_now);
		void NoteReference(RE::TESObjectREFR* a_ref, const RE::TESObjectCELL* a_interior, const RE::NiPoint3& a_player, double a_now);
		void Sweep(double a_now, double a_until, bool a_all);

		std::unordered_map<const RE::BSLight*, Entry> entries_;  // keys are only compared
		std::uint32_t serial_ = 0;
		std::unordered_map<RE::FormID, Object> objects_;
		LightKind::SourceTable sources_;
		std::size_t cursor_ = 0;  // references of this round already looked at
		double nextRound_ = 0.0;
		double roundEndedMs_ = 0.0;
		std::uint32_t roundFrames_ = 0, lastRoundFrames_ = 0, lastRoundReferences_ = 0;
		std::uint32_t prepared_ = UINT32_MAX;
		std::uint32_t lastTrim_ = 0;
		double lastMs_ = 0.0, loadMs_ = 0.0;
	};
}
