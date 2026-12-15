#pragma once

#include "../RRRoute.h"

#include <cstdint>
#include <string_view>

// (S3.2 C2) The denoise route machine as pure functions (no engine, no ImGui; unit-tested by tools/rr_route_test.cpp against the
// b90edf9c6 code they replace). Per registry entry (DenoiseRegistry.h): what is asked for (the settings + the global DLSS RR route of
// RRRoute.h), what runs, why something does not run, and the producer's sampling for the route in effect (restored on every route change,
// as Remix's preset switching does: here it is derived from the effective route every frame, so a change can never leave stale sampling).
//
// The global RR route stays RRRoute (one flag, per-participant choice / NonRR, Reconcile once per epoch, Pick, Debounce); the participants'
// constants live here so every caller and the harness use the same values. DN04 (the participants share the route) is kept as it is.
namespace DenoiseRoute
{
	/// A participant of the global RR route: its RR value and the value it falls back to when its NonRR is RR itself.
	struct Participant
	{
		int rr;
		int fallback;
	};
	// Sun: 0 Off, 2 Penumbra, 3 DLSS RR, 4 SIGMA (RayTracing::DenoiserMode). Points: 2 Penumbra v2, 3 DLSS RR (RayTracing::PointDenoiserMode).
	// SSRT: 0 Off, 1 SVGF, 2 REBLUR, 3 DLSS RR (ScreenSpaceRayTracing::DenoiserMethodValue).
	inline constexpr Participant kSun{ 3, 2 };
	inline constexpr Participant kPoint{ 3, 2 };
	inline constexpr Participant kSsrt{ 3, 2 };
	inline constexpr int kSunOff = 0, kSunPenumbra = 2, kSunRR = 3, kSunSigma = 4, kSunModeCount = 5;
	inline constexpr int kPointOff = 0, kPointV2 = 2, kPointRR = 3, kPointModeCount = 4;
	inline constexpr int kSsrtOff = 0, kSsrtSvgf = 1, kSsrtReblur = 2, kSsrtRR = 3;

	/// Off, Penumbra, DLSS RR or SIGMA; anything else (the removed Temporal = 1) reads as Penumbra.
	[[nodiscard]] constexpr int ValidSun(int a_value) { return (a_value == kSunOff || (a_value >= kSunPenumbra && a_value < kSunModeCount)) ? a_value : kSunPenumbra; }
	[[nodiscard]] constexpr int ClampPoint(int a_value) { return a_value < 0 ? 0 : (a_value > kPointModeCount - 1 ? kPointModeCount - 1 : a_value); }

	/// The sun denoiser in effect: RR only while it is selected and running; otherwise the remembered non-RR choice.
	[[nodiscard]] constexpr int SunEffective(int a_choice, int a_nonRR, bool a_rrRunning)
	{
		return RRRoute::Effective(ValidSun(a_choice), ValidSun(a_nonRR), kSun.rr, kSun.fallback, a_rrRunning);
	}
	/// The point denoiser the route asks for (before the failure ladder, PointRun).
	[[nodiscard]] constexpr int PointEffective(int a_choice, int a_nonRR, bool a_rrRunning)
	{
		return RRRoute::Effective(ClampPoint(a_choice), ClampPoint(a_nonRR), kPoint.rr, kPoint.fallback, a_rrRunning);
	}

	/// (S3.2 C8) The point failure ladder (DEC #1, Q3): Penumbra v2's chain failed for the session -> DLSS RR if it runs this frame;
	/// otherwise nothing can denoise the point lights: kPointWithdraw (the point RT shadows are switched off for the session, the reason on
	/// the page). The RR decode failing leaves nothing either.
	inline constexpr int kPointWithdraw = -1;
	[[nodiscard]] constexpr int PointRun(int a_effective, bool a_chainFailed, bool a_rrDecodeFailed, bool a_rrRunning)
	{
		if (a_effective == kPointV2 && a_chainFailed)
			return (a_rrRunning && !a_rrDecodeFailed) ? kPointRR : kPointWithdraw;
		if (a_effective == kPointRR && a_rrDecodeFailed)
			return kPointWithdraw;
		return a_effective;
	}
	/// The remainder takes the point slots' route (registry: routeFollows).
	[[nodiscard]] constexpr int RemainderMode(int a_pointMode) { return a_pointMode; }

	/// The sun producer's sampling for the denoiser in effect (RayTracing frame setup): world-locked noise and no extra rays only with Off;
	/// R2-stepped animated rays and the adaptive extra rays with every denoiser that averages frames; SIGMA (running) one ray per pixel and
	/// no trace patterns (its input is one shadow ray's penumbra). DLSS RR: fresh animated noise (DLSS-RR guide: independent samples).
	struct SunSampling
	{
		bool worldNoise;
		bool adaptive;
		bool singleRay;
	};
	[[nodiscard]] constexpr SunSampling SunSamplingFor(int a_effective, bool a_sigmaRunning)
	{
		return { a_effective == kSunOff, a_effective != kSunOff && !a_sigmaRunning, a_sigmaRunning };
	}
	/// The point producer: independent white noise per pixel / frame / slot on the RR route (DN19), the tiled blue noise otherwise.
	[[nodiscard]] constexpr bool PointWhiteNoise(int a_pointMode) { return a_pointMode == kPointRR; }

	/// (S3.2 C10) SSRT: what a chain asks for -- DenoiserMethod, except under DLSS RR: specular RR while RR runs, else NonRR; diffuse always
	/// NonRR (never RR).
	[[nodiscard]] constexpr int SsrtRequested(int a_method, int a_nonRR, bool a_specular, bool a_rrRunning)
	{
		if (a_method != kSsrtRR)
			return a_method;
		if (a_specular && a_rrRunning)
			return kSsrtRR;
		return a_nonRR == kSsrtRR ? kSsrtReblur : a_nonRR;
	}
	/// SSRT's ladder for one chain: RR -> the Off dispatch path (raw for RR); REBLUR -> SVGF -> Off; SVGF -> Off. The fallback reason
	/// index (0 none) is SsrtFallbackText's.
	enum class SsrtFallback : std::uint8_t
	{
		kNone,
		kSvgfFailed,
		kReblurVR,
		kReblurNoNRD,
		kReblurFailed,
		kNothingLoaded
	};
	struct SsrtResolved
	{
		int effective;
		SsrtFallback reason;
	};
	[[nodiscard]] constexpr SsrtResolved SsrtResolve(int a_requested, bool a_reblurReady, bool a_svgfOk, bool a_vr, bool a_nrdLoaded)
	{
		switch (a_requested) {
		case kSsrtRR:
		case kSsrtOff:
			return { kSsrtOff, SsrtFallback::kNone };
		case kSsrtSvgf:
			return a_svgfOk ? SsrtResolved{ kSsrtSvgf, SsrtFallback::kNone } : SsrtResolved{ kSsrtOff, SsrtFallback::kSvgfFailed };
		default:
			if (a_reblurReady)
				return { kSsrtReblur, SsrtFallback::kNone };
			if (a_svgfOk)
				return { kSsrtSvgf, a_vr ? SsrtFallback::kReblurVR : (!a_nrdLoaded ? SsrtFallback::kReblurNoNRD : SsrtFallback::kReblurFailed) };
			return { kSsrtOff, SsrtFallback::kNothingLoaded };
		}
	}
	/// The frame's one fallback reason from the two chains, resolved diffuse first, then specular: an SVGF failure or "nothing loaded"
	/// replaces the reason so far; a REBLUR fallback reason only fills an empty one.
	[[nodiscard]] constexpr SsrtFallback SsrtCombineReason(SsrtFallback a_sofar, SsrtFallback a_next)
	{
		switch (a_next) {
		case SsrtFallback::kSvgfFailed:
		case SsrtFallback::kNothingLoaded:
			return a_next;
		case SsrtFallback::kReblurVR:
		case SsrtFallback::kReblurNoNRD:
		case SsrtFallback::kReblurFailed:
			return a_sofar == SsrtFallback::kNone ? a_next : a_sofar;
		default:
			return a_sofar;
		}
	}
	[[nodiscard]] constexpr const char* SsrtFallbackText(SsrtFallback a_reason)
	{
		switch (a_reason) {
		case SsrtFallback::kSvgfFailed:
			return "SVGF failed to load (see the log).";
		case SsrtFallback::kReblurVR:
			return "REBLUR is not available in VR.";
		case SsrtFallback::kReblurNoNRD:
			return "the NRD feature is not loaded.";
		case SsrtFallback::kReblurFailed:
			return "REBLUR failed to start (see the log).";
		case SsrtFallback::kNothingLoaded:
			return "neither REBLUR nor SVGF could be loaded (see the log).";
		default:
			return nullptr;
		}
	}

	/// Why an entry runs or does not (G8: every route reports "running" or the reason it is not).
	enum class Reason : std::uint8_t
	{
		kRunning,
		kRRSelectedNotRunning,  // DLSS RR selected but not running (FSR / TAA, unavailable, a failed evaluate): the NonRR route runs
		kSwitchedOff,           // the user's setting
		kFeatureOff,            // the signal is not produced (RT, sun, point lights, reflections or the feature off)
		kCreationFailed,        // a shader / texture / NRD instance could not be created (detail: which)
		kNoInputThisFrame,      // nothing to denoise this frame (no trace, no lights)
		kNoDenoiser,            // the signal has no denoiser on any route yet (hair, skin transmission)
		kOwnedElsewhere         // another feature owns the denoiser (status read from it)
	};
	[[nodiscard]] constexpr std::string_view ReasonText(Reason a_reason)
	{
		switch (a_reason) {
		case Reason::kRunning:
			return "running";
		case Reason::kRRSelectedNotRunning:
			return "DLSS RR selected but not running";
		case Reason::kSwitchedOff:
			return "switched off";
		case Reason::kFeatureOff:
			return "not produced (feature off)";
		case Reason::kCreationFailed:
			return "creation failed";
		case Reason::kNoInputThisFrame:
			return "no input this frame";
		case Reason::kNoDenoiser:
			return "no denoiser yet";
		case Reason::kOwnedElsewhere:
			return "owned by another feature";
		}
		return "?";
	}
	/// A participant of the global route: RR selected (its choice) but the non-RR route runs.
	[[nodiscard]] constexpr bool RRSelectedNotRunning(int a_choice, int a_rr, bool a_rrRunning) { return a_choice == a_rr && !a_rrRunning; }
}
