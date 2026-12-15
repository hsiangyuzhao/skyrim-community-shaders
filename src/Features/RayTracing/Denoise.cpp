// (S3.2 C3) Denoise Status: member definitions of class RayTracing. One line per denoise registry entry (DenoiseRegistry.h): "running"
// and the route in effect, or the reason it is not running (G8; reasons: DenoiseRoute::Reason). Read-only: nothing here changes a route.

#include "Features/RayTracing.h"

#include "Features/RayTracing/DenoiseRegistry.h"
#include "Features/RayTracing/DenoiseRoute.h"
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpaceRayTracing.h"
#include "Features/Upscaling.h"
#include "Utils/UI.h"

#include <algorithm>
#include <format>
#include <string>
#include <vector>

namespace
{
	std::string Why(DenoiseRoute::Reason a_reason, std::string_view a_detail = {})
	{
		std::string s(DenoiseRoute::ReasonText(a_reason));
		if (!a_detail.empty())
			s += std::string(": ") + std::string(a_detail);
		return s;
	}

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
}

std::vector<RayTracing::DenoiseLine> RayTracing::DenoiseLines() const
{
	using DenoiseRegistry::Signal;
	using DenoiseRoute::Reason;
	std::vector<DenoiseLine> lines;
	lines.reserve(DenoiseRegistry::kSignalCount);
	auto add = [&](Signal a_id, bool a_running, std::string a_route, std::string a_why) {
		lines.push_back({ DenoiseRegistry::Get(a_id).name, a_running, std::move(a_route), std::move(a_why) });
	};
	const bool rrRunning = UpscalingRRActive();

	// sun
	{
		const int choice = ValidDenoiser(settings.Denoiser);
		const int eff = static_cast<int>(EffectiveDenoiser());
		std::string route = SunRouteName(eff);
		if (!loaded || !settings.Enabled || !SunOn())
			add(Signal::kSun, false, route, Why(Reason::kFeatureOff, "Ray Tracing or Sun Shadows off"));
		else if (eff == DenoiseRoute::kSunSigma && !sigma && !sigmaFault.empty())
			add(Signal::kSun, false, "Combine's small filter (SIGMA could not be created)", Why(Reason::kCreationFailed, sigmaFault));
		else if (DenoiseRoute::RRSelectedNotRunning(choice, DenoiseRoute::kSun.rr, rrRunning))
			add(Signal::kSun, true, route, Why(Reason::kRRSelectedNotRunning, "its non-RR choice runs"));
		else
			add(Signal::kSun, true, route, Why(Reason::kRunning));
	}
	// point slots + remainder (the remainder follows the point route)
	{
		const int choice = std::clamp(settings.PointDenoiser, 0, kPointModeCount - 1);
		const int mode = pointModeThisFrame;
		std::string route = mode == kPointV2 ? "Penumbra v2 (one chain)" :
		                    mode == kPointRR ? "DLSS RR (decoded rays; filtered copy for effects)" :
		                    mode == kPointPenumbra ? "Penumbra v1 (Penumbra v2 failed)" :
		                    mode == kPointOff ? "Off (3x3 mean)" : "-";
		if (!settings.PointLights)
			add(Signal::kPointSlots, false, route, Why(Reason::kSwitchedOff, "Point Light Shadows off"));
		else if (pointAutoOff)
			add(Signal::kPointSlots, false, route, Why(Reason::kCreationFailed, pointOffReason));
		else if (!pointBound || !pointDenoised || mode < 0)
			add(Signal::kPointSlots, false, route, Why(Reason::kNoInputThisFrame, "no point-light trace this frame"));
		else if (DenoiseRoute::RRSelectedNotRunning(choice, DenoiseRoute::kPoint.rr, rrRunning))
			add(Signal::kPointSlots, true, route, Why(Reason::kRRSelectedNotRunning, "Penumbra v2 runs"));
		else
			add(Signal::kPointSlots, true, route, Why(Reason::kRunning));

		const int remMode = DenoiseRoute::RemainderMode(mode);
		std::string remRoute = remMode == kPointRR ? "raw (DLSS RR)" : "ratio filter, pass 1 + temporal";
		if (!settings.PointLights || pointAutoOff)
			add(Signal::kRemainder, false, remRoute, Why(Reason::kFeatureOff, "point lights off"));
		else if (pointRemFailed)
			add(Signal::kRemainder, false, remRoute, Why(Reason::kCreationFailed, "PointRemainderCS or its textures (merge within 64 units instead)"));
		else if (!pointRemBound)
			add(Signal::kRemainder, false, remRoute, Why(Reason::kNoInputThisFrame));
		else
			add(Signal::kRemainder, true, remRoute, Why(Reason::kRunning));
	}
	// hair, skin transmission: no denoiser on any route yet (DN21, VS32; planned R3)
	add(Signal::kHair, false, "raw 1 spp", Why(Reason::kNoDenoiser, "a strand guide first (R3)"));
	add(Signal::kSkinTrans, false, "raw", Why(Reason::kNoDenoiser, "VS32 open"));
	// RTAO (never RR)
	{
		const std::string route = "RTAO filter chain";
		if (!settings.AO)
			add(Signal::kRtao, false, route, Why(Reason::kSwitchedOff, "Ambient Occlusion off"));
		else if (aoAutoOff)
			add(Signal::kRtao, false, "SSGI's AO", Why(Reason::kCreationFailed, aoOffReason));
		else if (!aoComposedLastFrame)
			add(Signal::kRtao, false, route, Why(Reason::kNoInputThisFrame));
		else
			add(Signal::kRtao, true, route, Why(Reason::kRunning));
	}
	// froxel (the fog's own temporal; never RR)
	add(Signal::kFroxel, false, "Exponential Height Fog's RT visibility temporal", Why(Reason::kOwnedElsewhere, "see Exponential Height Fog"));
	// SSRT specular / diffuse, the RT reflections riding the specular chain
	{
		const auto& ssrt = globals::features::screenSpaceRayTracing;
		for (const bool specular : { true, false }) {
			const Signal id = specular ? Signal::kSsrtSpec : Signal::kSsrtDiff;
			const bool underRR = specular && ssrt.SpecularUnderRR();
			const std::uint32_t eff = ssrt.EffectiveDenoiser(specular);
			const std::uint32_t req = ssrt.RequestedDenoiser(specular);
			std::string route = SsrtRouteName(eff, underRR);
			const bool chainOn = ssrt.loaded && (specular ? ssrt.settings.EnableSpecular : ssrt.settings.EnableDiffuse);
			if (!chainOn)
				add(id, false, route, Why(Reason::kFeatureOff, specular ? "SSRT specular off" : "SSRT diffuse off"));
			else if (eff != req && !underRR && ssrt.denoiserFallbackReason)
				add(id, eff != ScreenSpaceRayTracing::kDenoiserOff, route, Why(Reason::kCreationFailed, ssrt.denoiserFallbackReason));
			else if (eff == ScreenSpaceRayTracing::kDenoiserOff && !underRR)
				add(id, false, route, Why(Reason::kSwitchedOff, "Denoiser Off"));
			else if (specular && ssrt.settings.DenoiserMethod == ScreenSpaceRayTracing::kDenoiserRR && !underRR)
				add(id, true, route, Why(Reason::kRRSelectedNotRunning, "its non-RR choice runs"));
			else
				add(id, true, route, Why(Reason::kRunning));
		}
		const DenoiseLine spec = lines[lines.size() - 2];  // the specular line (added first of the two)
		if (settings.ReflectionsMode == 0)
			add(Signal::kReflection, false, "-", Why(Reason::kSwitchedOff, "Reflections off"));
		else
			add(Signal::kReflection, spec.running, "SSRT specular chain: " + spec.route, spec.running ? Why(Reason::kRunning) : spec.why);
	}
	// SSGI (its own feature)
	{
		const auto& ssgi = globals::features::screenSpaceGI;
		if (!ssgi.loaded || !ssgi.settings.Enabled)
			add(Signal::kSsgi, false, "SSGI temporal denoiser", Why(Reason::kFeatureOff, "Screen Space GI off"));
		else if (!ssgi.settings.EnableTemporalDenoiser)
			add(Signal::kSsgi, false, "SSGI temporal denoiser", Why(Reason::kSwitchedOff, "Temporal Denoiser off"));
		else
			add(Signal::kSsgi, true, "SSGI temporal denoiser", Why(Reason::kOwnedElsewhere, "running (Screen Space GI)"));
	}
	// Registry order (the reflection line was added after the two SSRT lines).
	std::sort(lines.begin(), lines.end(), [](const DenoiseLine& a, const DenoiseLine& b) {
		auto index = [](std::string_view a_id) {
			for (std::size_t i = 0; i < DenoiseRegistry::kSignalCount; ++i)
				if (DenoiseRegistry::kEntries[i].name == a_id)
					return i;
			return DenoiseRegistry::kSignalCount;
		};
		return index(a.id) < index(b.id);
	});
	return lines;
}

void RayTracing::DrawDenoiseStatus() const
{
	ImGui::SeparatorText("Denoise Status");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Read-only. One line per denoised signal: what denoises it now, or why nothing does. DLSS RR selected but not running");
		ImGui::Text("  (FSR / TAA, unavailable, a failed evaluate) means the signal's own denoiser runs. Also in F12 (denoise_routes).");
	}
	for (const auto& line : DenoiseLines()) {
		const std::string text = std::format("{}: {} -- {}", line.id, line.route, line.why);
		if (line.running)
			ImGui::TextUnformatted(text.c_str());
		else
			ImGui::TextDisabled("%s", text.c_str());
	}
}
