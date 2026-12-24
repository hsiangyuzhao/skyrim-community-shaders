#pragma once

#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace LightShadow
{
	/**
	 * @brief Lights that stand at their rest point with their held radius for a while, and then as they were.
	 *
	 * `Engine` says what a light is and how it is held:
	 *  - `Light*`, the engine's light; `Hold`, a reference to whatever of it is written, and Hold Of(Light*) (empty: it has none)
	 *  - ForEachCurrent(f): f(Light*) for the lights the engine lists now
	 *  - `Pose` with ==, Pose Read(const Hold&), void Write(const Hold&, const Pose&)
	 * and the caller, for a light: the pose it should have, or null.
	 *
	 * A light is looked into only if the engine has just handed it over or lists it now. An address remembered from earlier in the frame is not
	 * good enough: the engine takes lights out and frees them between the start of a frame and the drawing of the shadow masks (1412B9C30).
	 */
	template <class Engine>
	class SteadyPins
	{
	public:
		using Light = typename Engine::Light;
		using Pose = typename Engine::Pose;

		/// One light the engine has just handed over.
		template <class Wanted>
		void Pin(Light* a_light, const Wanted& a_wanted)
		{
			const Pose* const pose = a_wanted(a_light);
			if (!pose)
				return;
			auto hold = Engine::Of(a_light);
			if (!hold)
				return;
			const Pose now = Engine::Read(hold);
			if (now == *pose)
				return;
			Engine::Write(hold, *pose);
			pins.emplace_back(std::move(hold), now);
		}
		/// Every light the engine lists now.
		template <class Wanted>
		void PinAll(const Wanted& a_wanted)
		{
			Engine::ForEachCurrent([&](Light* a_light) { Pin(a_light, a_wanted); });
		}
		[[nodiscard]] std::size_t Count() const { return pins.size(); }
		/// Back to the first a_count.
		void Release(std::size_t a_count)
		{
			for (; pins.size() > a_count; pins.pop_back())
				Engine::Write(pins.back().first, pins.back().second);
		}

	private:
		std::vector<std::pair<typename Engine::Hold, Pose>> pins;
	};

	/// The number a Flow knows a light by.
	template <class Flow, class Light>
	[[nodiscard]] typename Flow::LightId IdOf(const Flow&, const Light* a_light)
	{
		return static_cast<typename Flow::LightId>(reinterpret_cast<std::uintptr_t>(a_light));
	}
	/// What a Flow knows of a light the engine has just handed over or lists now. Null: it was not in the list at the start of the frame; another
	/// one may have been at its address then. Flow's User holds a reference to what that one was made of (niLight), so nothing else can have come
	/// to the address of that.
	template <class Flow, class Light>
	[[nodiscard]] typename Flow::Light* KnownLight(const Flow& a_flow, const Light* a_light)
	{
		auto* const entry = a_flow.Current(IdOf(a_flow, a_light));
		return entry && entry->user.niLight == a_light->light ? entry : nullptr;
	}
}
