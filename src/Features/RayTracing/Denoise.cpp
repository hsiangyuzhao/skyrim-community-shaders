// (S3.2 C3) Denoise Status: member definitions of class RayTracing. One line per denoise registry entry (DenoiseRegistry.h): "running"
// and the route in effect, or the reason it is not running (G8; reasons: DenoiseRoute::Reason). Read-only: nothing here changes a route.
// (S3.2 SF2) DenoiseStates is allocation-free (literals and pointers into members): LogDenoiseRoutes compares it once per frame and writes
// one log line per route transition (spec-s32 section 2.3 / 6); DenoiseLines formats it for the menu and F12.

#include "Features/RayTracing.h"

#include "Features/RayTracing/DenoiseRegistry.h"
#include "Features/RayTracing/DenoiseRoute.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceRayTracing.h"
#include "Features/Upscaling.h"
#include "State.h"
#include "Utils/UI.h"

#include <algorithm>
#include <format>
#include <string>
#include <vector>

static_assert(RayTracing::kDenoiseSignals == DenoiseRegistry::kSignalCount, "RayTracing::kDenoiseSignals must match the denoise registry");

namespace
{
	const char* SunRouteName(int a_mode)
	{
		switch (a_mode) {
		case DenoiseRoute::kSunOff:
			return "Off (Combine's small blur)";
		case DenoiseRoute::kSunPenumbra:
			return "Penumbra (tiles + spatial + Combine history)";
		case DenoiseRoute::kSunRR:
			return "DLSS RR (raw animated rays)";
		case DenoiseRoute::kSunSigma:
			return "SIGMA (NRD)";
		default:
			return "?";
		}
	}

	const char* SsrtRouteName(std::uint32_t a_value, bool a_underRR)
	{
		if (a_underRR)
			return "DLSS RR (raw specular)";
		switch (a_value) {
		case ScreenSpaceRayTracing::kDenoiserOff:
			return "Off";
		case ScreenSpaceRayTracing::kDenoiserSVGF:
			return "SVGF";
		case ScreenSpaceRayTracing::kDenoiserREBLUR:
			return "REBLUR";
		default:
			return "?";
		}
	}

	std::string Why(std::uint8_t a_reason, const char* a_detail)
	{
		std::string s(DenoiseRoute::ReasonText(static_cast<DenoiseRoute::Reason>(a_reason)));
		if (a_detail && *a_detail)
			s += std::string(": ") + a_detail;
		return s;
	}
}

std::array<RayTracing::DenoiseState, RayTracing::kDenoiseSignals> RayTracing::DenoiseStates() const
{
	using DenoiseRegistry::Signal;
	using DenoiseRoute::Reason;
	std::array<DenoiseState, kDenoiseSignals> states{};
	auto set = [&](Signal a_id, bool a_running, const char* a_route, Reason a_reason, const char* a_detail = "") {
		auto& s = states[static_cast<std::size_t>(a_id)];
		s.running = a_running;
		s.route = a_route;
		s.reason = static_cast<std::uint8_t>(a_reason);
		s.detail = a_detail ? a_detail : "";
	};
	const bool rrRunning = UpscalingRRActive();

	// sun
	{
		const int choice = ValidDenoiser(settings.Denoiser);
		const int eff = static_cast<int>(EffectiveDenoiser());
		const char* route = SunRouteName(eff);
		if (!loaded || !settings.Enabled || !SunOn())
			set(Signal::kSun, false, route, Reason::kFeatureOff, "Ray Tracing or Sun Shadows off");
		else if (!sunPenumbraFault.empty() && eff == DenoiseRoute::kSunOff &&
				 DenoiseRoute::SunEffective(settings.Denoiser, settings.SunDenoiserNonRR, rrRunning) == DenoiseRoute::kSunPenumbra)
			set(Signal::kSun, false, "Combine's small filter (Penumbra failed this session)", Reason::kCreationFailed, sunPenumbraFault.c_str());  // (R9 D-15)
		else if (eff == DenoiseRoute::kSunSigma && !sigma && !sigmaFault.empty())
			set(Signal::kSun, false, "Combine's small filter (SIGMA could not be created)", Reason::kCreationFailed, sigmaFault.c_str());
		else if (DenoiseRoute::RRSelectedNotRunning(choice, DenoiseRoute::kSun.rr, rrRunning))
			set(Signal::kSun, true, route, Reason::kRRSelectedNotRunning, "its non-RR choice runs");
		else
			set(Signal::kSun, true, route, Reason::kRunning);
	}
	// point slots + remainder (the remainder follows the point route)
	{
		const int choice = std::clamp(settings.PointDenoiser, 0, kPointModeCount - 1);
		const int mode = pointModeThisFrame;
		// (S3.2 N4) DLSS RR standing in for a failed Penumbra v2 chain (the ladder, DenoiseRoute::PointRun) is its own route.
		const bool rrFallback = mode == kPointRR && choice != kPointRR && pointV2ChainFailed;
		const char* route = rrFallback      ? "DLSS RR (stands in for the failed Penumbra v2 chain)" :
		                    mode == kPointV2 ? "Penumbra v2 (one chain)" :
		                    mode == kPointRR ? "DLSS RR (decoded rays; filtered copy for effects)" :
		                    mode == kPointOff ? "Off (3x3 mean)" :
		                                        "-";
		if (!settings.PointLights)
			set(Signal::kPointSlots, false, route, Reason::kSwitchedOff, "Point Light Shadows off");
		else if (pointAutoOff)
			set(Signal::kPointSlots, false, route, Reason::kCreationFailed, pointOffReason.c_str());
		else if (!pointBound || !pointDenoised || mode < 0)
			set(Signal::kPointSlots, false, route, Reason::kNoInputThisFrame, "no point-light trace this frame");
		else if (rrFallback)
			set(Signal::kPointSlots, true, route, Reason::kCreationFailed,
				"the Penumbra v2 chain could not start this session (see the log); Retry Point Lights on the Point Lights page tries it again");
		else if (DenoiseRoute::RRSelectedNotRunning(choice, DenoiseRoute::kPoint.rr, rrRunning))
			set(Signal::kPointSlots, true, route, Reason::kRRSelectedNotRunning, "Penumbra v2 runs");
		else
			set(Signal::kPointSlots, true, route, Reason::kRunning);

		const int remMode = DenoiseRoute::RemainderMode(mode);
		const char* remRoute = remMode == kPointRR ? "raw (DLSS RR)" : "ratio filter, pass 1 + temporal";
		if (!settings.PointLights || pointAutoOff)
			set(Signal::kRemainder, false, remRoute, Reason::kFeatureOff, "point lights off");
		else if (pointRemFailed)
			set(Signal::kRemainder, false, remRoute, Reason::kCreationFailed, "PointRemainderCS or its textures (merge within 64 units instead)");
		else if (!pointRemBound)
			set(Signal::kRemainder, false, remRoute, Reason::kNoInputThisFrame);
		else
			set(Signal::kRemainder, true, remRoute, Reason::kRunning);
	}
	// hair, skin transmission: no denoiser on any route yet (DN21, VS32; planned R3)
	set(Signal::kHair, false, "raw 1 spp", Reason::kNoDenoiser, "a strand guide first (R3)");
	set(Signal::kSkinTrans, false, "raw", Reason::kNoDenoiser, "VS32 open");
	// RTAO (never RR)
	{
		const char* route = "RTAO filter chain";
		if (!settings.AO)
			set(Signal::kRtao, false, route, Reason::kSwitchedOff, "Ambient Occlusion off");
		else if (aoAutoOff)
			set(Signal::kRtao, false, "SSGI's AO", Reason::kCreationFailed, aoOffReason.c_str());
		else if (!aoComposedLastFrame)
			set(Signal::kRtao, false, route, Reason::kNoInputThisFrame);
		else
			set(Signal::kRtao, true, route, Reason::kRunning);
	}
	// froxel (the fog's own temporal; never RR)
	set(Signal::kFroxel, false, "Exponential Height Fog's RT visibility temporal", Reason::kOwnedElsewhere, "see Exponential Height Fog");
	// SSRT specular / diffuse, the RT reflections riding the specular chain
	{
		const auto& ssrt = globals::features::screenSpaceRayTracing;
		for (const bool specular : { true, false }) {
			const Signal id = specular ? Signal::kSsrtSpec : Signal::kSsrtDiff;
			const bool underRR = specular && ssrt.SpecularUnderRR();
			const std::uint32_t eff = ssrt.EffectiveDenoiser(specular);
			const std::uint32_t req = ssrt.RequestedDenoiser(specular);
			const char* route = SsrtRouteName(eff, underRR);
			const bool chainOn = ssrt.loaded && (specular ? ssrt.settings.EnableSpecular : ssrt.settings.EnableDiffuse);
			if (!chainOn)
				set(id, false, route, Reason::kFeatureOff, specular ? "SSRT specular off" : "SSRT diffuse off");
			else if (eff != req && !underRR && ssrt.denoiserFallbackReason)
				set(id, eff != ScreenSpaceRayTracing::kDenoiserOff, route, Reason::kCreationFailed, ssrt.denoiserFallbackReason);
			else if (eff == ScreenSpaceRayTracing::kDenoiserOff && !underRR)
				set(id, false, route, Reason::kSwitchedOff, "Denoiser Off");
			else if (specular && ssrt.settings.DenoiserMethod == ScreenSpaceRayTracing::kDenoiserRR && !underRR)
				set(id, true, route, Reason::kRRSelectedNotRunning, "its non-RR choice runs");
			else
				set(id, true, route, Reason::kRunning);
		}
		auto& refl = states[static_cast<std::size_t>(Signal::kReflection)];
		if (settings.ReflectionsMode == 0)
			set(Signal::kReflection, false, "-", Reason::kSwitchedOff, "Reflections off");
		else {
			refl = states[static_cast<std::size_t>(Signal::kSsrtSpec)];
			refl.routePrefix = "SSRT specular chain: ";
			if (refl.running) {
				refl.reason = static_cast<std::uint8_t>(Reason::kRunning);
				refl.detail = "";
			}
		}
	}
	// SSGI (its own feature)
	{
		const auto& ssgi = globals::features::screenSpaceGI;
		if (!ssgi.loaded || !ssgi.settings.Enabled)
			set(Signal::kSsgi, false, "SSGI temporal denoiser", Reason::kFeatureOff, "Screen Space GI off");
		else if (!ssgi.settings.EnableTemporalDenoiser)
			set(Signal::kSsgi, false, "SSGI temporal denoiser", Reason::kSwitchedOff, "Temporal Denoiser off");
		else
			set(Signal::kSsgi, true, "SSGI temporal denoiser", Reason::kOwnedElsewhere, "running (Screen Space GI)");
	}
	return states;
}

std::vector<RayTracing::DenoiseLine> RayTracing::DenoiseLines() const
{
	const auto states = DenoiseStates();
	std::vector<DenoiseLine> lines;
	lines.reserve(kDenoiseSignals);
	for (std::size_t i = 0; i < kDenoiseSignals; ++i) {
		const auto& s = states[i];
		std::string why = Why(s.reason, s.detail);
		// (R9, spec-r9 4.2) The R9 filter state on the point and sun lines. Revision 1 fallback (D9-48): the 53bc front end is not in this build.
		if (i == static_cast<std::size_t>(DenoiseRegistry::Signal::kPointSlots) || i == static_cast<std::size_t>(DenoiseRegistry::Signal::kSun))
			why += ", R9 filter: off (not in this build)";
		lines.push_back({ DenoiseRegistry::kEntries[i].name, s.running, std::string(s.routePrefix) + s.route, std::move(why) });
	}
	return lines;
}

void RayTracing::LogDenoiseRoutes()
{
	// (S3.2 SF2) One info line per route transition (spec-s32 section 2.3 / 6): a transition = another route, running state or reason. Never
	// per frame: "no input this frame" is not a transition (it comes and goes with the scene), and an entry logs at most once per 60 frames
	// (a flapping route shows its state then; a change back within that time is not logged). The first frame logs every entry once.
	constexpr std::uint32_t kMinFrames = 60;
	const std::uint32_t frame = globals::state->frameCount;
	const auto states = DenoiseStates();
	for (std::size_t i = 0; i < kDenoiseSignals; ++i) {
		const auto& s = states[i];
		auto& logged = denoiseLogged[i];
		if (s.reason == static_cast<std::uint8_t>(DenoiseRoute::Reason::kNoInputThisFrame))
			continue;
		const bool same = logged.seen && logged.running == s.running && logged.reason == s.reason && std::string_view(logged.route) == s.route &&
		                  std::string_view(logged.routePrefix) == s.routePrefix;
		if (same || (logged.seen && frame - logged.frame < kMinFrames))
			continue;
		logger::info("[RayTracing] Denoise route: {}: {}{} -- {}{}{}", DenoiseRegistry::kEntries[i].name, s.routePrefix, s.route,
			DenoiseRoute::ReasonText(static_cast<DenoiseRoute::Reason>(s.reason)), *s.detail ? ": " : "", s.detail);
		logged.seen = true;
		logged.running = s.running;
		logged.reason = s.reason;
		logged.route = s.route;
		logged.routePrefix = s.routePrefix;
		logged.frame = frame;
	}
}

void RayTracing::DrawDenoiseStatus() const
{
	ImGui::SeparatorText("Denoise Status");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Read-only. One line per denoised signal: what denoises it now, or why nothing does. DLSS RR selected but not running");
		ImGui::Text("  (FSR / TAA, unavailable, a failed evaluate) means the signal's own denoiser runs. Also in F12 (denoise_routes); each change");
		ImGui::Text("  is one line in the log (\"Denoise route\").");
	}
	for (const auto& line : DenoiseLines()) {
		const std::string text = std::format("{}: {} -- {}", line.id, line.route, line.why);
		if (line.running)
			ImGui::TextUnformatted(text.c_str());
		else
			ImGui::TextDisabled("%s", text.c_str());
	}
}
