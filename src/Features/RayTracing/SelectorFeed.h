#pragma once
// (54i) TEMPORARY (delete with LegacyPointLights.cpp): the Selector Mirror Check's input feed. The frozen Selector reads the engine inside its
// loop, after the live copy gathered the same values, and the engine changes lights in between (54g: the fade of a light stepping as the
// second copy read it), so the two copies chose from different numbers. With the feed the frozen copy's reads are answered from the inputs the
// live copy gathered (SelectorInput.h FrameIn): a difference is then a difference of logic (GitHub Scientist: same inputs, two code paths).
// What the check no longer covers: the readers themselves (the frozen copy's own ones only run for a value that was not gathered), so a fault in
// SelectorEngine.cpp's light, room or room box reader reaches both copies and does not show as a difference.
// tools\selector_mirror_test runs it.

#include "SelectorInput.h"

#include <cstddef>

namespace LegacyPointLights
{
	class GatheredFeed
	{
	public:
		/// nullptr: no feed (the frozen copy reads the engine, as before).
		void Set(const RayTracingPointLights::FrameIn* a_in)
		{
			in_ = a_in;
			cursor_ = 0;
			misses_ = 0;
		}
		[[nodiscard]] bool Active() const { return in_ != nullptr; }
		/// Reads of the last selection the gathered inputs did not hold (read from the engine instead; none expected).
		[[nodiscard]] std::uint32_t Misses() const { return misses_; }

		/// The light loop's read, in list order: the next entry of a_light (both copies walk the same list; a duplicate dropped by Keep Lit is
		/// skipped). nullptr: not gathered.
		const RayTracingPointLights::LightIn* Light(const RE::BSLight* a_light)
		{
			for (std::size_t i = cursor_; i < in_->lights.size(); ++i)
				if (in_->lights[i].light == a_light) {
					cursor_ = i + 1;
					return &in_->lights[i];
				}
			++misses_;
			return nullptr;
		}
		/// The rooms of a light of the loop. nullptr: not asked by Gather.
		const RayTracingPointLights::LightIn* Rooms(const RE::BSLight* a_light)
		{
			for (const auto& l : in_->lights)
				if (l.light == a_light && l.roomsAsked)
					return &l;
			++misses_;
			return nullptr;
		}
		/// A room node's world box. nullptr: not gathered.
		const RayTracingPointLights::RoomBox* Box(const RE::NiNode* a_node)
		{
			for (const auto& b : in_->roomBoxes)
				if (b.node == a_node)
					return &b;
			++misses_;
			return nullptr;
		}

	private:
		const RayTracingPointLights::FrameIn* in_ = nullptr;
		std::size_t cursor_ = 0;
		std::uint32_t misses_ = 0;
	};
}
