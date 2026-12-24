#pragma once

#include "Utils/LightKind.h"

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
			RE::NiLight* niLight = nullptr;
			RE::TESObjectREFR* owner = nullptr;
			LightKind::Kind kind = LightKind::Kind::Unknown;
			LightKind::Facts facts;
			bool settled = false;  ///< nothing about it can still change
			std::uint32_t firstFrame = 0, lastFrame = 0, nextLook = 0;
		};

		/// The light's entry, looked at now if it is new or due. Null: it has no NiLight, or its memory does not read.
		const Entry* At(RE::BSLight* a_light, std::uint32_t a_frame);
		/// The entry as it stands (no look); null when there is none for this very light.
		const Entry* Find(const RE::BSLight* a_light, const void* a_niLight, const void* a_owner) const;

		/// The surroundings of a_lights, for at most a_ms milliseconds; the rest at the next call.
		void Prepare(const std::vector<RE::BSLight*>& a_lights, std::uint32_t a_frame, double a_ms);

		/// The world was left (a loading screen): cells and their references are let go.
		void Leave();
		void Trim(std::uint32_t a_frame);

		struct Cost
		{
			double lastMs = 0.0;
			double loadMs = 0.0;       ///< since the last Leave, all calls
			std::uint32_t objects = 0;  ///< base objects whose surfaces are kept
			std::uint32_t sources = 0;
			std::uint32_t waiting = 0;  ///< references whose 3D is awaited
		};
		[[nodiscard]] Cost GetCost() const;

		static constexpr std::uint32_t kRetryFrames = 8;
		static constexpr std::uint32_t kGiveUpFrames = 300;  ///< then a light is decided on what is known
		static constexpr std::uint32_t kActorLookFrames = 30;  ///< an actor's light may be there before its item is attached: looked at every frame
		static constexpr std::uint32_t kActorRelookFrames = 64;

	private:
		/// What an object's 3D shows, in its root's space; kept per base object.
		struct Surface
		{
			LightKind::Emitter emitter;
			float center[3];
			float radius;
		};
		struct Object
		{
			std::vector<Surface> surfaces;
			bool known = false;
			bool temporary = false;  ///< made by the running game: its address is used again
			std::uint32_t firstFrame = 0, nextLook = 0;
		};
		struct Cell
		{
			struct Reference
			{
				RE::FormID id;  ///< looked up again each time: holding it would keep it alive
				RE::NiPoint3 position;
			};
			std::vector<Reference> waiting;
			std::size_t next = 0;  ///< the next one of waiting to look at in this round
			bool looked = false;   ///< each was looked at once
			std::uint32_t begun = 0, nextRound = 0;
			std::size_t count = 0;  ///< references the cell had when waiting was filled
			std::vector<LightKind::Source> sources;
			float distance2 = 0.0f;
		};

		void Look(RE::BSLight* a_light, Entry& io_entry, std::uint32_t a_frame);
		const Object* ObjectOf(RE::TESObjectREFR* a_owner, std::uint32_t a_frame);
		void AddSources(RE::TESObjectREFR* a_ref, const Object& a_object, std::vector<LightKind::Source>& o_sources) const;
		/// The attached cells; false: more are left for the next call (at a_until, a NowMs time).
		bool FindCells(std::uint32_t a_frame, double a_until);

		std::unordered_map<const RE::BSLight*, Entry> entries_;
		std::unordered_map<const RE::TESBoundObject*, Object> objects_;
		std::unordered_map<RE::TESObjectCELL*, Cell> cells_;
		std::uint32_t lastTrim_ = 0;
		double lastMs_ = 0.0, loadMs_ = 0.0;
	};
}
