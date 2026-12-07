#pragma once

#include <cstdint>

// (53ad) One global DLSS Ray Reconstruction route, as pure functions (no engine, no ImGui: unit-tested standalone).
//
// The route flag is Upscaling's "Ray Reconstruction" (settings.enableDLSSRR), written only by Upscaling::SetRayReconstruction and by
// load; every write bumps Upscaling's rrEpoch. A participant (RT sun, RT point lights, SSRT specular) has a saved choice and a saved
// NonRR choice (what it had before RR):
//   - route on:  NonRR = choice, choice = RR;
//   - route off: choice = NonRR (or the participant's fallback if NonRR is RR itself);
// applied once per epoch change (Reconcile), which covers the checkbox, a pick on another page and load.
// A pick in a participant's own combo (Pick) remembers the pick and tells the caller which way to turn the route.
// While RR is selected but not running (FSR / TAA, RR unavailable, RenderDoc, a failed evaluate), the participant runs its NonRR
// (Effective); the saved values do not change, so they come back with DLSS.
namespace RRRoute
{
	inline constexpr std::uint32_t kNeverSeen = 0xFFFFFFFFu;

	// The non-RR value a participant returns to: its NonRR, or its fallback if NonRR is (invalidly) RR.
	[[nodiscard]] constexpr int NonRR(int a_nonRR, int a_rr, int a_fallback) { return a_nonRR == a_rr ? a_fallback : a_nonRR; }

	// The route turned on or off: on remembers the current choice and selects RR; off restores the remembered one.
	constexpr void Apply(int& a_choice, int& a_nonRR, int a_rr, int a_fallback, bool a_on)
	{
		if (a_on) {
			if (a_choice != a_rr) {
				a_nonRR = a_choice;
				a_choice = a_rr;
			}
		} else if (a_choice == a_rr) {
			a_choice = NonRR(a_nonRR, a_rr, a_fallback);
		}
		a_nonRR = NonRR(a_nonRR, a_rr, a_fallback);
	}

	// Once per epoch: true when it applied the route (the epoch was new to this participant).
	constexpr bool Reconcile(int& a_choice, int& a_nonRR, int a_rr, int a_fallback, bool a_on, std::uint32_t a_epoch, std::uint32_t& a_seenEpoch)
	{
		if (a_seenEpoch == a_epoch)
			return false;
		a_seenEpoch = a_epoch;
		Apply(a_choice, a_nonRR, a_rr, a_fallback, a_on);
		return true;
	}

	// What runs: RR only while it is selected and running; otherwise the remembered non-RR choice. Never "RR without RR".
	[[nodiscard]] constexpr int Effective(int a_choice, int a_nonRR, int a_rr, int a_fallback, bool a_running)
	{
		if (a_choice != a_rr)
			return a_choice;
		return a_running ? a_rr : NonRR(a_nonRR, a_rr, a_fallback);
	}

	// Evaluate-failure debounce: a failed RR evaluate drops "running" at once; it comes back only after kRecoverEvaluates consecutive
	// successful evaluates, so an intermittent failure cannot flip the participants' denoisers frame to frame. Returns true when the
	// healthy state changed (the caller logs the transition once).
	inline constexpr std::uint32_t kRecoverEvaluates = 30;
	constexpr bool Debounce(bool& a_healthy, std::uint32_t& a_okStreak, bool a_evaluateOk)
	{
		if (!a_evaluateOk) {
			a_okStreak = 0;
			if (!a_healthy)
				return false;
			a_healthy = false;
			return true;
		}
		if (a_healthy)
			return false;
		if (++a_okStreak < kRecoverEvaluates)
			return false;
		a_healthy = true;
		a_okStreak = 0;
		return true;
	}

	enum class Want : int
	{
		kNothing = -1,
		kOff = 0,
		kOn = 1
	};

	// A pick in the participant's own combo (a_choice already holds it; a_previous is the value before). Picking RR remembers the previous
	// choice and asks for the route on; picking anything else remembers it and, while the route is on, asks for the route off (the pick
	// stays; the other participants restore their NonRR on the epoch change).
	constexpr Want Pick(int& a_choice, int& a_nonRR, int a_rr, int a_fallback, int a_previous, bool a_routeOn)
	{
		if (a_choice == a_rr) {
			if (a_previous != a_rr)
				a_nonRR = NonRR(a_previous, a_rr, a_fallback);
			return a_routeOn ? Want::kNothing : Want::kOn;
		}
		a_nonRR = a_choice;
		return a_routeOn ? Want::kOff : Want::kNothing;
	}
}
