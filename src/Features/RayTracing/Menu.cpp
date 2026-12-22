// (53ae) R1: moved verbatim from RayTracing.cpp (no logic change); member definitions of class RayTracing.

#include "Features/RayTracing.h"
#include <bit>  // (53k) std::bit_ceil
#include "Utils/Dred.h"  // (53af) E.

#include "Deferred.h"
#include "Features/RayTracing/CasterFilter.h"
#include "Features/RayTracing/ReceiverClasses.h"  // (S3.1a C3) Visibility Status
#include "Features/RayTracing/SelectorMirror.h"  // (S3.1a C7) TEMPORARY: the Mirror Check's kind "selector"
#include "Features/RayTracing/Wind.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ExponentialHeightFog.h"  // (49b) Particles Use RT Shadows needs its volumetric fog grid
#include "Features/SubsurfaceScattering.h"  // (A2) the skin-mark switch's status
#include "Features/GrassOptimizations.h"  // (49c) the loading-screen thread's grass uploads, the grass staging probe
#include "Features/LightLimitFix.h"  // (48g) the hit shading reads its light list
#include "Features/InteriorSun.h"    // (53h) Interior Sun cells: the reflection hits' sun ray
#include "Features/InverseSquareLighting.h"  // (53h) Brightness Fix: Lighting's attenuation follows whether ISL is loaded
#include "Features/IBL.h"           // (53o) Shading Matches Screen: Ambient as on Screen (its SH probes)
#include "Features/CloudShadows.h"  // (53o) Shading Matches Screen: Cloud Shadows
#include "Features/DynamicSnow.h"     // (53p) Shading Matches Screen: Snow
#include "Features/WetnessEffects.h"  // (53p) Shading Matches Screen: Wet Banks
#include "Features/WindowLight.h"   // (53o) Shading Matches Screen: Window Light Glass
#include "Features/ScreenSpaceRayTracing.h"  // (U1-3) the reflections' fills go into its REBLUR
#include "Features/Skylighting.h"    // (48g) and its probes
#include "Features/VolumetricShadows.h"  // (54o) RT Caster Contact Length: Contact Only reads it
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpacePointLightShadows.h"
#include "Features/RenderDoc.h"  // (53m) RenderDoc: Keep Ray Tracing
#include "Features/ScreenSpaceRayTracing.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/VolumetricShadows.h"  // (A1 item 5) Contact Only reads RT Caster Contact Length unless it follows Skip
#include "Utils/OcclusionOwners.h"         // (A1)
#include "Features/Upscaling.h"
#include "Features/RRRoute.h"  // (53ad) the global DLSS RR route
#include "Menu.h"  // (53p) Attribute Buffer: Grow With Free VRAM (DXGI budget)
#include "BuildLabel.h"  // (53z) the Ray Probe's header
#include "State.h"
#include "Utils/FrameTrace.h"
#include "Utils/PerfOptions.h"
#include "Utils/Batch39Engine.h"
#include "Utils/GpuTimers.h"
#include "Utils/LightCensus.h"
#include "Utils/LightRegistry.h"
#include "Utils/WaterReflections.h"
#include "Utils/HistoryRegistry.h"  // (stage C, C4)
#include "Utils/ViewHistory.h"  // (stage C, C1)
#include "Features/RayTracing/Internal.h"
#include "Features/RayTracing/MenuCommon.h"

// ---------------------------------------------------------------------------------------------
// Page
// ---------------------------------------------------------------------------------------------


void RayTracing::DrawSettings()
{
	// (46r) The "Ray Tracing" entry: the master switch and status, a one-line summary, Advanced (loading screens) and the
	// diagnostics (both collapsed). Sun Shadows, Point Light Shadows, Ambient Occlusion and (48i) Reflections have their own entries in the
	// Ray Tracing category (each shows the switch and the status on top).
	ImGui::PushID("rtMainPage");  // tree-node open states of its own (other pages also have Advanced / Diagnostics)
	DrawMasterHeader(true);
	// (S4) Visibility Rules: read once at launch (a Lighting permutation of its own; never a recompile in play).
	{
		const char* rules[] = { "Old", "New" };
		int rule = static_cast<int>(std::min(settings.VisibilityRules, 1u));
		if (ImGui::Combo("Visibility Rules", &rule, rules, 2))
			settings.VisibilityRules = static_cast<std::uint32_t>(rule);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("How lit surfaces read the ray-traced lamp and hair shadows. Old: as before. New: the same answers through the new shared");
			ImGui::Text("  visibility rules (the base of the coming ray-tracing rebuild). New also runs the new shadow rules, one family at a");
			ImGui::Text("  time under Diagnostics > New Rules: shadows start at the surface itself, and who shadows whom is told by identity.");
			ImGui::Text("Switching recompiles the lighting shaders once (about 25 min), then it is cached. Takes effect at the next start: save,");
			ImGui::Text("  then restart the game. It never recompiles while you play.");
		}
		const bool compiled = VisibilityContractCompiled();
		if ((settings.VisibilityRules == 1u) != compiled)
			ImGui::TextColored({ 1.0f, 0.8f, 0.3f, 1.0f }, "Visibility Rules: %s now; %s after a restart (save first). The next start recompiles the lighting shaders once (about 25 min).",
				compiled ? "New" : "Old", compiled ? "Old" : "New");
	}
	// (47y) Moving Characters: Keep Shadow History / Smooth When No History: (48o) fixed on (no switches).
	DrawObjectRows();  // (47n) one per-kind choice for the sun, the point lights and RTAO
	// (49f) Particles Use RT Shadows moved to the Fog & Particles entry. (50b) The loading-screen master is in Diagnostics (DrawDiagnostics).
	DrawDiagnostics();
	ImGui::PopID();
}

void RayTracing::DrawFogParticlesPage()
{
	// (49f) The "Fog & Particles" entry of the Ray Tracing category: what reads the volumetric fog's ray-traced visibility. The fog
	// switches stay in Exponential Height Fog's settings, the particle switch in Ray Tracing's (saved values carry over).
	ImGui::PushID("rtFogParticlesPage");
	DrawMasterHeader();
	ImGui::SeparatorText("Fog");
	globals::features::exponentialHeightFog.DrawRayTracedFogSettings();
	ImGui::SeparatorText("Particles");
	DrawParticlesSection();
	// (53b) Smooth Shadows on Smoke and Water Sheets (50a; this page's Diagnostics since 50b) retired: always on; the node is gone.
	ImGui::PopID();
}

void RayTracing::DrawParticlesSection()
{
	// (49b) Particles Use RT Shadows (lit effects read the volumetric fog's ray-traced visibility). (49f) Section title by the caller.
	ImGui::Checkbox("Particles Use RT Shadows", &settings.ParticlesRTShadows);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("On (default): smoke, dust and mist sheets (lit effects) take the ray-traced shadows the volumetric fog traces: they darken in the");
		ImGui::Text("  shade of trees, characters and objects (Ray Tracing took those out of the game's shadow map), and lights that Ray Tracing");
		ImGui::Text("  shadows (torches, fireplaces, window beams) light them only where the light is not blocked. Fireplaces and chandeliers that");
		ImGui::Text("  cast engine shadows now light smoke too (before, such lights were skipped for effects).");
		ImGui::Text("Needs Exponential Height Fog's Volumetric Fog (its near grid holds the data; indoors also Skip Volumetric Fog Indoors off).");
		ImGui::Text("Flames, magic and glowing effects are not lit and do not change. Off: as before.");
	}
	// (50a) Smooth Shadows on Smoke and Water Sheets: (53b) always on (switch removed).
	if (settings.ParticlesRTShadows && settings.Enabled) {
		auto& fog = globals::features::exponentialHeightFog;
		if (!fog.loaded || !fog.VolumetricFogActive())
			ImGui::TextColored({ 1.0f, 0.85f, 0.3f, 1.0f }, "Volumetric Fog is not built here: particles keep their old lighting.");
	}
}

void RayTracing::DrawSunCapture()
{
	// Capture Sun Shadow (SIGMA) Frames: N consecutive frames of NRD SIGMA's inputs and output (only while the sun's denoiser is NRD SIGMA).
	using CS = RayTracingPointCapture::Capture::State;
	const CS state = sunCapture.GetState();
	const bool busy = sunCapture.Busy();
	const bool sigmaOn = settings.SunShadows && EffectiveDenoiser() == DenoiserMode::Sigma && sigmaFault.empty();
	ImGui::BeginDisabled(busy);
	ImGui::SliderInt("Sun Capture Frame Count", &sunCaptureFrames, 4, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
	ImGui::SliderFloat("Sun Capture Start Delay", &sunCaptureDelay, 0.0f, 5.0f, "%.1f s", ImGuiSliderFlags_AlwaysClamp);
	ImGui::EndDisabled();
	const std::uint64_t perFrame = SunCaptureBytesPerFrame();
	const double totalGb = static_cast<double>(perFrame) * sunCaptureFrames / 1e9;
	if (!busy) {
		ImGui::BeginDisabled(!sigmaOn || pointCapture.Busy() || aoCapture.Busy());  // (50p) + the RTAO capture
		if (ImGui::Button("Capture Sun Shadow (SIGMA) Frames")) {
			json header;
			header["what"] = "Sun shadow NRD SIGMA capture (50i)";
			header["ray_tracing"] = DescribeJson();
			header["render_size"] = { pending.width, pending.height };
			header["output_size"] = { globals::state->screenSize.x, globals::state->screenSize.y };
			header["interior"] = Util::IsInterior();
			header["format_note"] =
				"frameNNN/frame.json lists every texture: file, register (tN before SIGMA's dispatches, uN after them), DXGI format, width x height "
				"(cropped to the render size), rows tightly packed, top row first. t0 Visibility / t1 DepthMask = what SigmaPrepCS read; t2 - t5 = "
				"SIGMA's inputs as SigmaPrepCS wrote them; t6 = SIGMA's history (its output of the last frame); u0 = its output this frame. cb0 = "
				"RayTracingCB (Common.hlsli). nrd_common_settings / nrd_sigma_settings = the values passed to NRD.";
			sunCaptureError.clear();
			if (!sunCapture.Start(static_cast<std::uint32_t>(sunCaptureFrames), sunCaptureDelay, perFrame, std::move(header), sunCaptureError))
				logger::warn("[RayTracing] Sun SIGMA capture not started: {}", sunCaptureError);
		}
		ImGui::EndDisabled();
	} else if (state == CS::Armed || state == CS::Capturing) {
		if (ImGui::Button("Stop Sun Capture"))
			sunCapture.Stop("stopped from the menu");
	} else {
		ImGui::TextDisabled("Writing the files...");
	}
	ImGui::SameLine();
	ImGui::TextDisabled("about %.0f MB per frame, %.1f GB in total", static_cast<double>(perFrame) / 1e6, totalGb);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Records NVIDIA SIGMA's inputs and output of the next frames for diagnosis (nothing in the picture changes):");
		ImGui::Text("  the sun rays' result, the depth, what SIGMA is given (depth, normal, motion, penumbra width), its history and its result,");
		ImGui::Text("  the settings passed to it, and the finished frame as a picture.");
		ImGui::Text("Only with Denoiser = NRD SIGMA. Press it, close this menu, and look at the problem area (move a little) for about 2 s.");
		ImGui::Text("Files: Documents\\My Games\\Skyrim Special Edition\\SKSE\\CommunityShaders\\Capture\\sun-<date-time>. Needs twice the size shown free.");
	}
	const std::string line = sunCapture.StatusLine();
	if (!sigmaOn && !busy)
		ImGui::TextDisabled("Available with Sun Shadows on and Denoiser = NRD SIGMA.");
	if (!sunCaptureError.empty() && !busy)
		ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.3f, 1.0f), "Not started: %s", sunCaptureError.c_str());
	else if (!line.empty())
		ImGui::TextWrapped("%s", line.c_str());
}

void RayTracing::DrawMasterHeader(bool a_switch)
{
	// (50b) The master checkbox only on the main "Ray Tracing" entry; the other entries show whether it is on (and the status).
	if (a_switch) {
		ImGui::Checkbox("Ray Tracing", &settings.Enabled);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: sun shadows of buildings, rocks, furniture, doors, items and characters inside the loaded area are ray traced.");
			ImGui::Text("Trees, leaves, hair (unless changed under Objects in Ray Tracing), grass and the terrain itself (hills) keep their normal shadows;");
			ImGui::Text("  the ground still receives traced shadows.");
			ImGui::Text("Screen Space Shadows are switched off where ray tracing is in charge.");
			ImGui::Text("Off: the game's shadows exactly as before (nothing of this feature runs).");
		}
	} else {
		ImGui::TextDisabled("Ray Tracing: %s (the switch is on the Ray Tracing entry)", settings.Enabled ? "on" : "off");
	}
	const char* statusText = "Off";
	ImVec4 color{ 0.7f, 0.7f, 0.7f, 1.0f };
	switch (status) {
	case Status::Off:
		statusText = !settings.Enabled ? "Off" : (RtWanted() ? "Starting" : "Off (sun, point lights and RT AO are all Off)");
		break;
	case Status::Unavailable:
		statusText = "Off, could not start (the game's shadows are used)";
		color = { 1.0f, 0.4f, 0.3f, 1.0f };
		break;
	case Status::Failed:
		statusText = "Off, stopped after an error (the game's shadows are used)";
		color = { 1.0f, 0.4f, 0.3f, 1.0f };
		break;
	case Status::Inactive:
		statusText = "Paused";
		break;
	case Status::Waiting:
		statusText = "Loading the scene";
		color = { 1.0f, 0.85f, 0.3f, 1.0f };
		break;
	case Status::Active:
		statusText = "Active";
		color = { 0.4f, 1.0f, 0.4f, 1.0f };
		break;
	}
	ImGui::TextColored(color, "Status: %s", statusText);
	if (!statusReason.empty()) {
		if (status == Status::Unavailable || status == Status::Failed) {
			// The reason is the whole point here (and can be long): its own wrapped line.
			ImGui::PushStyleColor(ImGuiCol_Text, color);
			ImGui::TextWrapped("Reason: %s", statusReason.c_str());
			ImGui::PopStyleColor();
		} else {
			ImGui::SameLine();
			ImGui::TextDisabled("(%s)", statusReason.c_str());
		}
	}
	if (status == Status::Unavailable || status == Status::Failed) {
		if (ImGui::Button("Try Again")) {
			backend.ForgetRefusals();  // (54o-b review b) a pipeline the driver refused is asked for again
			backendTried = false;
			status = Status::Off;
			statusReason.clear();
		}
	}
	ImGui::Separator();
}

void RayTracing::DrawSunPage()
{
	ImGui::PushID("rtSunPage");
	DrawMasterHeader();
	if (ImGui::TreeNodeEx("Sun Shadows", ImGuiTreeNodeFlags_DefaultOpen)) {
		// (47n) Off first (SunShadows false, QualityLevel kept), five tiers, Custom. Picking a tier never touches the Custom values.
		settings.QualityLevel = std::clamp(settings.QualityLevel, 0, static_cast<int>(Quality::Count) - 1);
		{
			int pick = settings.SunShadows ? settings.QualityLevel + 1 : 0;
			if (ImGui::Combo("Quality", &pick, kSunQualityNames, IM_ARRAYSIZE(kSunQualityNames))) {
				pick = std::clamp(pick, 0, static_cast<int>(Quality::Count));
				settings.SunShadows = pick != 0;
				if (pick != 0)
					settings.QualityLevel = pick - 1;
			}
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			if (!settings.SunShadows) {
				ImGui::Text("Off: the sun's shadows are the game's own (shadow cascades and Screen Space Shadows, exactly as with Ray Tracing off).");
				ImGui::Text("  Point-light shadows and RT ambient occlusion keep working. Saves the sun trace, its denoiser and the merge.");
			} else if (settings.QualityLevel < static_cast<int>(Quality::Custom)) {
				ImGui::Text("%s", kTiers[settings.QualityLevel].tooltip);
			} else {
				ImGui::Text("Custom: the values under Advanced.");
			}
			ImGui::Text("Changing a value under Advanced switches to Custom (starting from the tier shown); picking a tier keeps your Custom values.");
		}

		if (settings.SunShadows) {
			// Denoiser: Off / Penumbra / DLSS RR / NRD SIGMA (stored values 0 / 2 / 3 / 4).
			SyncRRRoute();  // (53ad)
			static constexpr DenoiserMode kOrder[] = { DenoiserMode::Off, DenoiserMode::Penumbra, DenoiserMode::DLSSRR, DenoiserMode::Sigma };
			const char* denoisers[] = { "Off", "Penumbra", "DLSS RR", "NRD SIGMA" };
			settings.Denoiser = ValidDenoiser(settings.Denoiser);
			int denoiserIndex = 1;
			for (int i = 0; i < IM_ARRAYSIZE(kOrder); ++i)
				if (settings.Denoiser == static_cast<int>(kOrder[i]))
					denoiserIndex = i;
			if (Upscaling::RRCombo("Denoiser", &denoiserIndex, denoisers, IM_ARRAYSIZE(denoisers), 2)) {
				const int previous = settings.Denoiser;
				sunPenumbraFault.clear();  // (R9 D-15) picking the Denoiser again retries a Penumbra that failed this session
				settings.Denoiser = static_cast<int>(kOrder[std::clamp(denoiserIndex, 0, IM_ARRAYSIZE(kOrder) - 1)]);
				OnDenoiserPicked(false, previous);  // (53ad) the global RR route
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("How the grainy soft edges of the traced shadows are cleaned up.");
				ImGui::Text("  Off: only a small blur.");
				ImGui::Text("  Penumbra (default): blurs each soft edge as wide as it really is (wide under tall trees, none at");
				ImGui::Text("    contact shadows), then blends the last ~12 frames; extra rays only at shadow edges.");
				ImGui::Text("  DLSS RR: no cleanup of ours; DLSS Ray Reconstruction cleans up the raw noise.");
				ImGui::Text("    One switch for everything (the same as Upscaling > Ray Reconstruction): picking it here switches RR on, and the");
				ImGui::Text("    point-light shadows and the SSRT reflections go to RR too. Picking another one here keeps it for the sun, switches RR");
				ImGui::Text("    off, and the others return to the denoiser they had before RR. RT ambient occlusion and SSRT bounce light keep their own.");
				ImGui::Text("    While RR cannot run (Upscaling not on DLSS, RR unavailable), the sun uses its last other choice -- never raw grain.");
				ImGui::Text("  NRD SIGMA: NVIDIA's shadow denoiser (one ray per pixel, its own blur and history).");
			}
			if (!sunPenumbraFault.empty() && settings.Denoiser == static_cast<int>(DenoiserMode::Penumbra)) {
				// (R9 D-15) Penumbra failed this session (the sun runs Combine's small filter; the saved choice stays Penumbra). The combo
				// only reports a change of item, so retrying is a button: it clears the fault and Penumbra is built again next frame.
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{ 1.0f, 0.85f, 0.3f, 1.0f });
				ImGui::TextWrapped("Penumbra failed this session: %s. The sun uses Combine's small filter.", sunPenumbraFault.c_str());
				ImGui::PopStyleColor();
				if (ImGui::Button("Retry Penumbra"))
					sunPenumbraFault.clear();
			}
			if (settings.Denoiser == static_cast<int>(DenoiserMode::DLSSRR) && !UpscalingRRActive()) {
				auto& upscaling = globals::features::upscaling;
				const char* why = upscaling.RRNotRunningReason();
				ImGui::PushStyleColor(ImGuiCol_Text, ImVec4{ 1.0f, 0.85f, 0.3f, 1.0f });
				ImGui::TextWrapped("Ray Reconstruction is not running: %s The sun uses %s until it does.", why ? why : "Upscaling is off.",
					denoisers[ValidDenoiser(settings.SunDenoiserNonRR) == static_cast<int>(DenoiserMode::Off) ? 0 :
							  ValidDenoiser(settings.SunDenoiserNonRR) == static_cast<int>(DenoiserMode::Sigma) ? 3 : 1]);
				ImGui::PopStyleColor();
			}
			if (settings.Denoiser == static_cast<int>(DenoiserMode::Sigma)) {
				ImGui::Indent();
				ImGui::SliderInt("SIGMA Stabilisation", &settings.SigmaStabilizedFrames, 0, 5, "%d frames");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Frames SIGMA's last stage averages. More = calmer shadows, but shadows of moving characters trail a little.");
					ImGui::Text("  0 = no trailing at all (a little more flicker).");
				}
				// (50p) Fixed on (switches removed): (50i) SIGMA: Nearest Character Blocker, (50j) SIGMA: Shadow From Trace Only (No N.L Forcing).
				if (sigmaThinFailed)
					ImGui::TextDisabled("SIGMA: Shadow From Trace Only: its shader did not compile this session.");
				if (!sigmaFault.empty())
					ImGui::TextColored({ 1.0f, 0.4f, 0.3f, 1.0f }, "SIGMA could not start: %s", sigmaFault.c_str());
				ImGui::Unindent();
			}
			if (!typedUavLoadR8)
				ImGui::TextDisabled("This GPU cannot rewrite Screen Space Shadows; they are kept as with Ray Tracing off.");
			// (47q) A look slider of its own, outside the tiers and Custom.
			ImGui::SliderFloat("Shadow Edge Softness (sun size)", &settings.SunSize, kSunSizeMin, kSunSizeMax, "%.2f deg", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("How big the sun looks to the shadows (degrees, half angle). 0.27 (default) = the real sun: sharp contact edges that");
				ImGui::Text("  widen with the distance to the caster. Larger = softer, wider shadow edges everywhere (until 47p High and Ultra used 0.5).");
				ImGui::Text("  Not part of the quality tiers: picking a tier keeps it.");
			}
			// (53w) Characters in the forward cascades (CasterFilter).
			ImGui::Checkbox("See-through Surfaces: Characters in the Sun Shadow Map", &settings.KeepCharactersInSunMap);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Hair, eyes, glass, water, smoke and fog read the game's sun shadow map, not the ray-traced shadow. Characters that are ray");
				ImGui::Text("  traced were left out of that map, so their sun shadow was missing there: a face's shadow did not darken the hair and eyes");
				ImGui::Text("  under it, and a person cast no shadow on water or into fog. They are now drawn into the copy of the map these surfaces read");
				ImGui::Text("  (the opaque surfaces keep the ray-traced shadow; nothing is shadowed twice). Costs drawing the characters into 2 cascades.");
				ImGui::Text("Off: 53v.");
			}
			// (53ac) The shared Visibility rules for the sun (master: Point Light Shadows > Reference Rules (Debug)).
			ImGui::BeginDisabled(!settings.VisReferenceRules);
			ImGui::Checkbox("Sun: Own Body From the Smooth Surface", &settings.VisSunOwnBody);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("A character's skin tests her own body for the sun from the smooth skin, with the same rules as the point lights: the");
				ImGui::Text("  side turned away from the sun is shadowed by the body itself (no thin lit stripes along the shadow line on skin), and");
				ImGui::Text("  the own hair shadows the face right up to it. Other people and the world keep the old rays.");
				ImGui::Text("  Follows Point Light Shadows > Reference Rules (Debug). Needs Characters on Ray traced.");
				ImGui::Text("Off: 53aa (own-body hits nearer than 6 units ignored).");
			}
			ImGui::EndDisabled();
			// (47r) Sun: Fast Path for Uniform Tiles and Screen Space Shadows: Tile Mask for RT Casters: (48o) fixed on (no switches).
		} else {
			ImGui::TextDisabled("Sun shadows: the game's own. Objects in Ray Tracing (main page) still decide what blocks point lights and RT AO.");
		}

		// Advanced (collapsed): every value of the quality in effect (editing one switches to Custom, started from the tier shown).
		if (ImGui::TreeNodeEx("Advanced")) {
			ImGui::BeginDisabled(!settings.SunShadows);
			const QualityParams q = ResolveQuality();
			const bool custom = settings.QualityLevel == static_cast<int>(Quality::Custom);
			// The values in effect, in the Custom keys' form.
			int baseRays = static_cast<int>(q.baseRays), extraRays = static_cast<int>(q.extraRays);
			int traceRes = static_cast<int>(q.tracePattern), farQuality = static_cast<int>(q.farPattern);
			float falloffStart = q.falloffStart, falloffEnd = q.falloffEnd, farScale = q.farDenoiseScale;
			int npc = q.npcReduced ? 1 : 0;
			float radius = q.denoiseRadius;
			int taps = static_cast<int>(q.denoiseTaps);
			bool half = q.denoiseHalf;
			int history = static_cast<int>(q.history);
			float clampSigma = q.clampSigma;
			float npcFull = q.npcFullDistance;
			bool changed = false;
			changed |= ImGui::SliderInt("Rays per Pixel", &baseRays, 1, 4);
			changed |= ImGui::SliderInt("Extra Rays at Shadow Edges", &extraRays, 0, 8);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Extra rays only where a shadow edge is (cleaner soft edges). 0 = none.");
			changed |= ImGui::Combo("Trace Resolution", &traceRes, kPatternNames, 3);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Full: every pixel traced every frame. Checkerboard: half of them, alternating each frame. Half: one pixel of each 2x2, rotating.");
				ImGui::Text("  The others are filled from their traced neighbours (and the denoiser's history averages the frames).");
			}
			changed |= ImGui::SliderFloat("Fall-off Start", &falloffStart, 0.0f, 16384.0f, "%.0f units");
			changed |= ImGui::SliderFloat("Fall-off End", &falloffEnd, 0.0f, 32768.0f, "%.0f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("From the start to the end distance the extra rays fade out and the denoiser blur shrinks to Far Blur Scale;");
				ImGui::Text("  beyond the end: 1 ray per pixel and the Far Quality pattern. 70 units = 1 m. End at or below the start = no fall-off.");
			}
			changed |= ImGui::Combo("Far Quality", &farQuality, kPatternNames, 3);
			changed |= ImGui::SliderFloat("Far Blur Scale", &farScale, 0.0f, 1.0f, "%.2f");
			const char* npcModes[] = { "Full", "Reduced" };
			changed |= ImGui::Combo("Other Characters", &npc, npcModes, 2);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("The player always gets full quality. Reduced: other characters get no extra edge rays.");
			changed |= ImGui::SliderFloat("Other Characters: All Parts Within", &npcFull, 0.0f, 8192.0f, npcFull > 0.0f ? "%.0f units" : "no limit");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Other characters farther than this from the camera are traced with their body and armour only (one merged shape):");
				ImGui::Text("  capes / skirts with physics, hair and cut-out parts keep the game's shadow-map shadow, and the body is re-posed every");
				ImGui::Text("  other frame (characters take turns). Closer ones and the player: every part, every frame. 0 = no limit (Ultra).");
				ImGui::Text("  Very Low 700 (10 m), Low 1400 (20 m), Medium 2450 (35 m), High 3150 (45 m). Characters are traced up to 40 m at most.");
				ImGui::Text("  With Sun Shadows Off the point-light quality decides (then RT AO's): Low 20 m, Medium 35 m, High 45 m, Ultra / Custom none.");
			}
			changed |= ImGui::SliderFloat("Denoiser Radius", &radius, 2.0f, 32.0f, "%.0f px");
			changed |= ImGui::SliderInt("Denoiser Taps per Side", &taps, 1, 8);
			changed |= ImGui::Checkbox("Denoiser at Half Resolution", &half);
			changed |= ImGui::SliderInt("History Length", &history, 1, 32, "%d frames");
			changed |= ImGui::SliderFloat("History Clamp", &clampSigma, 0.5f, 4.0f, "%.2f sigma");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("How far the history may differ from this frame's neighbourhood: smaller = less ghosting, more grain.");
			if (changed) {
				// (47n) An edit: Custom, seeded from the tier in effect, then the edited value (only the one that differs).
				if (!custom) {
					CopyTierToCustom(settings.QualityLevel);
					settings.QualityLevel = static_cast<int>(Quality::Custom);
				}
				const QualityParams seeded = ResolveQuality();
				if (npcFull != seeded.npcFullDistance)
					settings.CustomNpcFullDistance = std::clamp(npcFull, 0.0f, 8192.0f);
				if (baseRays != static_cast<int>(seeded.baseRays))
					settings.CustomBaseRays = std::clamp(baseRays, 1, 4);
				if (extraRays != static_cast<int>(seeded.extraRays))
					settings.CustomExtraRays = std::clamp(extraRays, 0, 8);
				if (traceRes != static_cast<int>(seeded.tracePattern))
					settings.CustomTraceResolution = std::clamp(traceRes, 0, 2);
				if (farQuality != static_cast<int>(seeded.farPattern))
					settings.CustomFarQuality = std::clamp(farQuality, 0, 2);
				if (falloffStart != seeded.falloffStart)
					settings.CustomFalloffStart = std::clamp(falloffStart, 0.0f, 32768.0f);
				if (falloffEnd != seeded.falloffEnd)
					settings.CustomFalloffEnd = std::clamp(falloffEnd, 0.0f, 65536.0f);
				if (farScale != seeded.farDenoiseScale)
					settings.CustomFarDenoiseScale = std::clamp(farScale, 0.0f, 1.0f);
				if ((npc == 1) != seeded.npcReduced)
					settings.CustomNpcQuality = std::clamp(npc, 0, 1);
				if (radius != seeded.denoiseRadius)
					settings.CustomDenoiseRadius = std::clamp(radius, 2.0f, 32.0f);
				if (taps != static_cast<int>(seeded.denoiseTaps))
					settings.CustomDenoiseTaps = std::clamp(taps, 1, 8);
				if (half != seeded.denoiseHalf)
					settings.CustomDenoiseHalf = half;
				if (history != static_cast<int>(seeded.history))
					settings.CustomHistory = std::clamp(history, 1, 32);
				if (clampSigma != seeded.clampSigma)
					settings.CustomDenoiseClamp = std::clamp(clampSigma, 0.5f, 4.0f);
			}
			ImGui::Separator();
			// (47y) Smooth Blur Width Between Tiles and (47z) Keep Buildings in the Game's Sun Shadow Map: (48o) fixed on (no switches).
			// (A1 item 5)
			ImGui::Checkbox("Contact Only: Follow Skip Ray-Traced Casters", &OcclusionOwners::settings.ContactOnlyFollowsSkip);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default), with Skip Ray-Traced Casters on: Volumetric Shadows' Screen Space Shadows: Contact Only (used on frames");
				ImGui::Text("  the ray tracer does not merge the sun) adds a contact shadow only as long as the shadow map itself loses at that spot,");
				ImGui::Text("  at least the ray tracer's start gap; RT Caster Contact Length is no longer read (no ~8-12 unit bands under straps).");
				ImGui::Text("Off: 54n (Contact Only sized by RT Caster Contact Length).");
			}
			{
				const auto& sssFeat = globals::features::screenSpaceShadows;
				const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
				if (!OcclusionOwners::settings.ContactOnlyFollowsSkip)
					ImGui::TextDisabled("Contact Only follows Skip: no -- switch off (54n rule)");
				else if (!settings.SssSkipRtCasters)
					ImGui::TextDisabled("Contact Only follows Skip: no -- Skip Ray-Traced Casters is off");
				else if (sssFeat.contactFollowsSkipFrame != UINT32_MAX && frame - sssFeat.contactFollowsSkipFrame <= 2u)
					ImGui::TextDisabled("Contact Only follows Skip: yes (Contact Only ran in the last frames)");
				else
					ImGui::TextDisabled("Contact Only follows Skip: idle -- Contact Only has not run lately (the ray tracer merges the sun)");
			}
			// (A1 item 4)
			ImGui::Checkbox("Forward Receivers: One Sun Answer per Class", &OcclusionOwners::settings.ForwardSunOwner);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): one sun shadow per kind of see-through surface, whenever the ray tracer drew this frame's sun shadow:");
				ImGui::Text("  hair takes its own traced rays (the shadow map only if no ray was traced for it); eyes take the traced shadow of the");
				ImGui::Text("  lids and brows just behind them, never blended with the map; glass and other surfaces take the traced shadow where");
				ImGui::Text("  they are the visible surface, else the shadow map at their own position.");
				ImGui::Text("Off: 54n (hair, eyes and glass pick among four sun shadows by how far they float in front of the surface behind).");
			}
			// (54n F) Before the slider it overrides.
			ImGui::Checkbox("Screen Space Shadows: Skip Ray-Traced Casters", &settings.SssSkipRtCasters);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): with ray-traced sun shadows, Screen Space Shadows add shadow only from objects the ray tracer does not");
				ImGui::Text("  have (grass, terrain, untraced objects). Anything in the ray-traced scene -- buildings, characters, clothing, hair --");
				ImGui::Text("  is shadowed by the ray tracer alone, so there is no extra flickering band under thin straps, no extra darkening of hair");
				ImGui::Text("  and faces, and nothing that changes with the camera distance. The slider below is then not used.");
				ImGui::Text("Off: 54m (ray-traced objects still cast screen-space shadows within RT Caster Contact Length).");
			}
			{
				// (54n F) Status: whether the last frame's Screen Space Shadows skipped the ray-traced casters, and why not.
				const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
				const bool drawnRecently = sssDrawnFrame != UINT32_MAX && frame - sssDrawnFrame <= 2u;
				const auto& sss = globals::features::screenSpaceShadows;
				const char* why = nullptr;
				if (!settings.SssSkipRtCasters)
					why = "switch off (54m rule)";
				else if (!sss.loaded || !sss.bendSettings.Enable)
					why = "Screen Space Shadows is off";
				else if (!drawnRecently)
					why = "Ray Tracing does not draw Screen Space Shadows now (sun shadows off, interior, loading, or not running)";
				else if (!sss.rtMaskLastFrame)
					why = "the caster-mask ray march did not compile (see the log)";
				else if (!sssDrawnSkip)
					why = "not applied yet";
				if (why)
					ImGui::TextDisabled("SSS: skipping RT casters: no -- %s", why);
				else
					ImGui::TextDisabled("SSS: skipping RT casters: yes");
			}
			// (A1 item 5) Volumetric Shadows' Contact Only reads the slider unless Contact Only: Follow Skip Ray-Traced Casters is on (above),
			// so it is greyed exactly when nothing reads it.
			const auto& volShadows = globals::features::volumetricShadows;
			const bool contactOnlyReads = volShadows.loaded && volShadows.settings.SssContactOnly && volShadows.settings.SoftSunShadows &&
			                              !(settings.SssSkipRtCasters && OcclusionOwners::settings.ContactOnlyFollowsSkip);
			ImGui::BeginDisabled(settings.SssSkipRtCasters && !contactOnlyReads);
			ImGui::SliderFloat("RT Caster Contact Length", &settings.RtContactScale, 0.0f, 32.0f, "%.1f x ray offset");
			ImGui::EndDisabled();
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("How far (along the sun ray) a ray-traced object may still cast a small screen-space contact shadow at its base,");
				ImGui::Text("  where the ray tracer cannot resolve it. Default 8 = about 16 units near the camera. 0 = none.");
				ImGui::Text("  Larger = softer bases, but thin posts get fatter. Everything the ray tracer does not see keeps its contact shadows.");
				ImGui::Text("  Used by Screen Space Shadows while Skip Ray-Traced Casters is off, and by Volumetric Shadows' Screen Space Shadows:");
				ImGui::Text("  Contact Only (with Soft Sun Shadows) unless Contact Only: Follow Skip Ray-Traced Casters is on. Greyed out when unused.");
			}
			ImGui::EndDisabled();
			ImGui::TreePop();
		}
		// (50i) Diagnostics (collapsed): Capture Sun Shadow (SIGMA) Frames.
		if (ImGui::TreeNodeEx("Diagnostics")) {
			DrawSunCapture();
			// (perf-keptgroup) A/B switches of the ray-traced casters that are also drawn into the game's sun shadow map for see-through
			// surfaces (Keep Buildings 47z / Characters 53w). Alphabetical: after Capture Sun Shadow (SIGMA) Frames; inside: Follow..., Group....
			// Not saved: on at every start.
			ImGui::SeparatorText("RT Casters in the Game's Sun Shadow Map");
			ImGui::Checkbox("Follow the Game's Target (Lost-Draw Fix)", &keptLostDrawFix);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Not saved. On: these shadow draws follow the game's own shadow-map target, so none lands in (or leaves behind) the");
				ImGui::Text("  wrong cascade. Can change shadows where that went wrong before (see the line below: lost / caught).");
			}
			ImGui::Checkbox("Group Consecutive Draws", &keptGroupDraws);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Not saved. On: back-to-back draws of these casters share one depth-target switch instead of two each (faster, same picture).");
			ImGui::TextWrapped("Last frame: %s", RayTracingCasterFilter::DescribeKeptDraws().c_str());
			ImGui::TreePop();
		}
		ImGui::TreePop();
	}
	ImGui::PopID();
}

void RayTracing::DrawObjectRows()
{
	// (47n) What the ray tracer takes over, per kind of object: one choice for the sun, the point lights and RTAO (one scene, one
	// TLAS). Moved here unchanged from Sun Shadows > Advanced.
	if (!ImGui::TreeNodeEx("Objects in Ray Tracing", ImGuiTreeNodeFlags_DefaultOpen))
		return;
	ImGui::TextWrapped("What the ray tracer takes over, per kind of object, for the sun, the point lights and RT ambient occlusion alike. "
					   "\"Shadow map\" = not ray traced: the sun's shadow comes from the game's shadow cascades and Screen Space Shadows, a point "
					   "light's from Screen Space Point Light Shadows (the game's own shadow-casting lights keep their shadow maps). Changing a row "
					   "re-captures the scene over the next frames.");
	if (!alphaOffReason.empty())
		RtErrorLine("Ray-traced foliage / cut-outs were switched off automatically", alphaOffReason);
	if (!charactersOffReason.empty())
		RtErrorLine("Characters was switched off automatically", charactersOffReason);
	const char* twoModes[] = { "Shadow map", "Ray traced" };
	auto row = [&](const char* a_label, bool& a_value, const char* a_tip1, const char* a_tip2) {
		int value = a_value ? 1 : 0;
		if (ImGui::Combo(a_label, &value, twoModes, 2))
			a_value = value == 1;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("%s", a_tip1);
			if (a_tip2)
				ImGui::Text("%s", a_tip2);
		}
	};
	row("Buildings", settings.Buildings, "Statics, furniture, containers, rocks, walls (default: Ray traced).",
		"Also big one-sided shapes whose cut-out only trims their edges (roof tiles, plank ends), taken as solid.");
	row("Objects", settings.Objects, "Doors, activators, movable objects, lights and loose items (default: Ray traced).", nullptr);
	{
		// (50b) Trees + Foliage merged: Shadow map (Trees off, Foliage 0) / Trunks only (on, 0) / Trunks and leaves (on, 1) / Both (on, 2).
		const char* plantModes[] = { "Shadow map", "Trunks only", "Trunks and leaves", "Both" };
		settings.Foliage = std::clamp(settings.Foliage, 0, 2);
		int plants = settings.Trees ? settings.Foliage + 1 : 0;  // a saved Trees-off / Foliage-on pair loads with Trees on (LoadSettings)
		if (ImGui::Combo("Trees and Plants", &plants, plantModes, 4)) {
			plants = std::clamp(plants, 0, 3);
			settings.Trees = plants != 0;
			settings.Foliage = plants == 0 ? 0 : plants - 1;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Trees and plants (default: Shadow map).");
			ImGui::Text("  Shadow map: trunks, branches and leaves keep the game's shadows and their screen-space contact shadows.");
			ImGui::Text("  Trunks only: trunks and branches ray traced; leaves, bushes and plants with a cut-out keep the game's shadows.");
			ImGui::Text("  Trunks and leaves: the leaves are traced with their cut-out too (sharper; they sway with Sway in RT Shadows on).");
			ImGui::Text("  Both: trunks and leaves traced AND the leaves kept in the shadow map; the darker of both wins (fullest shadow).");
			ImGui::Text("(50b: was two rows, Trees and Foliage.)");
		}
		// (47l) Foliage sway; (47n) per plant, with each plant's own wind.
		ImGui::Indent();
		ImGui::BeginDisabled(settings.Foliage == static_cast<int>(RayTracingScene::FoliageMode::ShadowMap));
		ImGui::Checkbox("Sway in RT Shadows", &settings.FoliageSway);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): ray-traced leaves, bushes, swaying branches and banners move with the wind in their shadow, each plant");
			ImGui::Text("  exactly as the game moves it (its own wind timer and strength, every frame), for the sun, point lights and RT AO.");
			ImGui::Text("  Costs GPU time (F7: rt_wind_* columns, rt_prep_gpu_ms). Off: they are traced at rest.");
			ImGui::Text("  No effect while the leaves are not ray traced (Trees and Plants: Shadow map or Trunks only).");
		}
		ImGui::EndDisabled();
		// (47q) Keep Leaves Moving on Long Frames, (47r) Learn on Any Frame: (48o) fixed on (no switches). The sway stats line is in
		// Developer (main page).
		if (!windOffReason.empty())
			RtErrorLine("Sway in RT Shadows was switched off automatically", windOffReason);
		ImGui::Unindent();
	}
	row("Cut-outs", settings.Cutouts, "Fences, grilles, static (non-animated) banners and other non-plant cut-outs (default: Shadow map).",
		"Ray traced: traced with their cut-out (the holes stay lit). (47h) Blended-only shapes with a fully opaque material (an arch, a trellis) are traced as cut-outs at half alpha.");
	row("Characters", settings.Characters, "The player and nearby NPCs and creatures: body, clothes, armour, weapons (default: Ray traced).",
		"Up to 16 characters within 40 m inside the ray-traced area, posed every frame.");
	{
		ImGui::Indent();
		ImGui::BeginDisabled(!settings.Characters);
		row("Physics parts", settings.PhysicsParts, "Capes, skirts and other HDT-SMP / HDT-PE parts, not hair (default: Ray traced).", nullptr);
		row("Hair", settings.Hair, "Hair and wigs (default: Shadow map: the hair shader's own shadowing looks better than solid cards).", nullptr);
		// (49h) Hair: Ignore Faint Strands in RT: (50b) retired, always on.
		// (53ac) Skin overlay layers (master: Point Light Shadows > Reference Rules (Debug)).
		ImGui::BeginDisabled(!settings.VisReferenceRules);
		ImGui::Checkbox("Skin Overlay Layers: Not Traced", &settings.VisSkipOverlays);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("RaceMenu puts up to 7 see-through copies of the body on a character for tattoos and paint ('Body [Ovl0]' and so on).");
			ImGui::Text("  They sit exactly on the skin, so they cast nothing of their own, but every shadow ray had to test each of them and ran");
			ImGui::Text("  out of its test budget on them. A see-through part that lies exactly on another part of the same character (same");
			ImGui::Text("  vertex data, or every sampled vertex in the same place) is now left out; a name alone never decides. Listed under");
			ImGui::Text("  Diagnostics > Details > Characters > Per Shape as 'class: overlay (not traced)'. Changing it rebuilds the characters.");
			ImGui::Text("Off: 53aa.");
		}
		ImGui::EndDisabled();
		ImGui::Checkbox("Player in first person", &settings.FirstPersonPlayer);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Off (default): in first person the player keeps the shadow-map shadow (camera mods can hide the arms");
			ImGui::Text("  from a traced shadow). On: the player is ray traced in first person too.");
		}
		// (49m) Refresh Changed Character Shapes: (50b) retired, always on.
		// (50p) Characters: Keep Shadows While Rebuilding: (50r) fixed on (switch removed).
		ImGui::Checkbox("Character Refresh: Update in Place", &settings.CharRefreshInPlace);  // (53k)
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default, 53k): when a face or body changes shape (blinks, expressions, talking; about 4 times a second near a follower),");
			ImGui::Text("  only its new vertex positions are uploaded into the copy the ray tracer already has, and the next posing picks them up:");
			ImGui::Text("  no new copy and no rebuild of the character's ray-tracing structure. A real change (equip, dismember) still makes a new");
			ImGui::Text("  copy, but the character's structure is rebuilt once for it instead of twice. Shapes captured before switching it on");
			ImGui::Text("  keep the old way until they are captured again. Off: as 53j.");
			const auto& ch = characters.GetStats();
			ImGui::Text("Refreshes so far: face %u, body %u, changed identity %u; updated in place %u, re-captured with the material kept %u.", ch.refreshFace,
				ch.refreshBody, ch.refreshSig, ch.refreshInPlace, ch.refreshKeptMaterial);
		}
		// (54m) Characters: Sync Faces Every Frame.
		ImGui::Checkbox("Characters: Sync Faces Every Frame", &settings.CharFaceSync);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default, 54m): the ray-traced copy of a face follows its expression and lip movement every frame it changes, so the");
			ImGui::Text("  shadows and AO on lips, teeth and cheeks match the face you see while a character talks. For the player and for NPCs");
			ImGui::Text("  traced with all their parts (nearby); farther NPCs keep the old, slower refresh. At most about 65,000 face vertices are");
			ImGui::Text("  sent per frame, nearest face first (a face that had to wait goes earlier next frame), so many talking NPCs cannot cause a");
			ImGui::Text("  spike. Needs Character Refresh: Update in Place. Cost in F7: rt_ch_face_* columns.");
			ImGui::Text("Off: 54l (a changed face is refreshed at most every 64 frames, one shape per frame).");
		}
		{
			const auto& ch = characters.GetStats();
			std::string line;
			if (!settings.CharFaceSync)
				line = "Face sync: off";
			else if (!settings.Enabled || !settings.Characters)
				line = "Face sync: not running (characters are not ray traced)";
			else if (!settings.CharRefreshInPlace)
				line = "Face sync: not running (needs Character Refresh: Update in Place)";
			else if (ch.faceChecked == 0)
				line = "Face sync: running, no face near you to follow now";
			else
				line = std::format("Face sync: {} faces followed, {} synced this frame ({} vertices, {} waiting); last sync {} frames ago; CPU {:.3f} + {:.3f} ms",
					ch.faceChecked, ch.faceSynced, ch.faceSyncedVertices, ch.faceDeferred,
					ch.faceLastSyncFrame == 0 ? std::string("never") : std::to_string(characters.Frame() - ch.faceLastSyncFrame), ch.faceReadMs, ch.faceApplyMs);
			ImGui::TextDisabled("%s", line.c_str());
		}
		// (54o E2b) Characters: Face Normals Follow Expressions (every face part: smoothed heads and the others alike, one rule).
		ImGui::Checkbox("Characters: Face Normals Follow Expressions", &settings.CharFaceNormals);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The ray-traced copy of a face needs the direction its surface faces at each point (its normals): shadows on the face");
			ImGui::Text("  start from them and the smoothing of coarse heads bends along them. They were worked out once, when the character was");
			ImGui::Text("  captured, and smoothed straight across the sharp fold at the mouth corner (where the lips turn into the mouth), so a");
			ImGui::Text("  smiling or talking mouth kept the normals of another expression and the mouth corner could get a false dark spot.");
			ImGui::Text("On (default): every face's normals are worked out again from the face as it is whenever it changes (with Sync Faces");
			ImGui::Text("  Every Frame: each frame it moves), keeping sharp folds sharp. Smoothed and unsmoothed heads alike. Cost: a few");
			ImGui::Text("  hundredths of a millisecond of CPU per face that changed, within the face sync's own per-frame limit; no GPU cost.");
			ImGui::Text("  Worst case: about 30 faces changing expression in the same frame (the face sync's full limit) cost about 1.5 ms");
			ImGui::Text("  of CPU in that frame.");
			ImGui::Text("Off: as 54n (the normals from the capture). Changing it rebuilds the characters.");
		}
		{
			const auto& sk = backend.GetSkinStats();
			std::string line;
			if (!settings.CharFaceNormals)
				line = "Face normals: off (taken once at capture)";
			else if (!settings.Enabled || !settings.Characters)
				line = "Face normals: not running (characters are not ray traced)";
			else if (sk.faceNormalShapes == 0)
				line = "Face normals: running, no face near you now";
			else
				line = std::format("Face normals: {} face parts follow their expressions ({} sharp folds kept in total); {} rebuilt this frame ({} vertices)",
					sk.faceNormalShapes, sk.faceNormalSplits, sk.faceNormalRebuildsLastFrame, sk.faceNormalVerticesLastFrame);
			ImGui::TextDisabled("%s", line.c_str());
		}
		// (54n E) Characters: Smooth Coarse Heads in RT (Phong 1->4).
		ImGui::Checkbox("Characters: Smooth Coarse Heads in RT (Phong 1->4)", &settings.CharTessHeads);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Some follower and NPC heads (vanilla-style heads of about 1,000 vertices) are coarse: the ray-traced copy of the face");
			ImGui::Text("  is made of large flat triangles, so ray-traced shadows on cheeks, nose and mouth corners show facets. On: such a head");
			ImGui::Text("  is traced as a smooth copy with 4 times the triangles, each new point lifted onto the curved surface the normals");
			ImGui::Text("  describe (Phong tessellation), and its normals recomputed. Chosen once per head by its triangle size, never by");
			ImGui::Text("  distance; finer heads (High Poly Head) are left as they are. Only the ray-traced copy changes, not the face you see.");
			ImGui::Text("  Cost: about 1 MB of video memory and a small GPU pass per smoothed head; F7 columns rt_ch_tess_*.");
			ImGui::Text("Off (default): as 54m. Changing it rebuilds the characters.");
		}
		{
			const auto& sk = backend.GetSkinStats();
			std::string line;
			if (!settings.CharTessHeads)
				line = "Smooth heads: off";
			else if (!settings.Enabled || !settings.Characters)
				line = "Smooth heads: not running (characters are not ray traced)";
			else if (!backend.SkinTessAvailable())
				line = "Smooth heads: not running (the driver rejected its shader; see the log)";
			else if (sk.tessShapes == 0)
				line = std::format("Smooth heads: running, no coarse head near you now ({} fine heads left as they are, {} refused)", sk.tessFineTotal, sk.tessRefusedTotal);
			else
				line = std::format("Smooth heads: {} heads, {} -> {} triangles traced, {:.1f} MB; {} smoothed this frame ({} vertices)", sk.tessShapes,
					sk.tessParentTriangles, sk.tessTriangles, static_cast<double>(sk.tessBytes) / (1024.0 * 1024.0), sk.tessShapesLastFrame, sk.tessVerticesLastFrame);
			ImGui::TextDisabled("%s", line.c_str());
		}
		ImGui::EndDisabled();
		ImGui::Unindent();
	}
	// (47u) RT: Start Sun Trace Earlier, RT: Skip Updates That Cannot Affect the Image: (48o) fixed on; RT: Spatial Static Chunks:
	// fixed off (no switches). The skipped-updates stats line is in Developer (main page).
	ImGui::TreePop();
}

std::string RayTracing::CharacterBonesStatus() const
{
	const char* rule = charSkinWideBones ? "on (as the game reads them)" : "off (old: through each part's bone list when that fits)";
	if (!settings.Enabled || !settings.Characters)
		return std::format("{}; not running: {}", rule, settings.Enabled ? "Objects in Ray Tracing > Characters is Shadow map" : "Ray Tracing is off");
	const auto& ch = characters.GetStats();
	if (ch.shapes == 0)
		return std::format("{}; no character near you is in the ray-traced scene now", rule);
	return std::format("{}; {} of {} character parts now are read differently by the two rules ({} of them traced now){}", rule, ch.remappedShapes, ch.shapes,
		ch.remappedTraced, ch.remappedShapes == 0 ? ": switching changes nothing on these" : "");
}

void RayTracing::DrawDiagnostics()
{
	const auto& rt = backend.GetStats();
	const auto& alphaBytes = backend.GetAlphaStats();
	const std::uint64_t vram = rt.blasBytes + rt.scratchBytes + rt.tlasBytes + rt.uploadBytes + rt.sharedTextureBytes + d3d11Bytes +
	                           alphaBytes.uvBytes + alphaBytes.layerBytes + alphaBytes.infoBytes +
	                           backend.GetSkinStats().bytes + backend.GetSkinStats().scratchBytes + backend.GetSkinStats().boneBytes +
	                           backend.PointWideBytes() + backend.ReflectBytes() + backend.PointBlueNoiseBytes() + backend.PointRemainderBytes();  // (48a) (50b) (50n)

	// Summary for players: where the settings are, what is on, what it costs.
	ImGui::TextWrapped("The settings are on the Sun Shadows, Point Light Shadows, Ambient Occlusion and Reflections pages (below this one in the list).");
	if (settings.Enabled) {
		// (53f) Reflections are back in this line (hidden 48k-53e).
		ImGui::Text("In use: sun shadows %s, point-light shadows %s, ambient occlusion %s, reflections %s",
			settings.SunShadows ? kQualityNames[std::clamp(settings.QualityLevel, 0, 5)] : "Off", settings.PointLights ? kTierNames[std::clamp(settings.PointQuality, 0, kTierCustom) + 1] : "Off",
			settings.AO ? kTierNames[std::clamp(settings.AOQuality, 0, kTierCustom) + 1] : "Off",
			settings.ReflectionsMode == 0 ? "Off" : (settings.ReflectionsMode == 1 ? "Trace Only" : settings.ReflectionsMode == 3 ? "Water Only" : settings.ReflectionsMode == 4 ? "Mirrors" : kReflectionQualityNames[std::clamp(settings.ReflectionsQuality, 0, kReflectionCustom)]));
		if (status == Status::Active || status == Status::Inactive || status == Status::Waiting)
			ImGui::Text("Cost: %.1f ms on the graphics card, %s of video memory", rt.smoothedGpuMs, Megabytes(vram).c_str());
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Graphics-card time of the ray-tracing work (scene updates and tracing, smoothed) and the video memory it holds.");
		if (overVramBudget)
			ImGui::TextColored({ 1.0f, 0.85f, 0.3f, 1.0f }, "Over the 1.2 GB scene budget: no further cells are captured.");
	}

	// (48o) Developer (collapsed): the loading-screen preparation's budgets (the preparation itself is always on since 47m; this
	// was "Advanced") and a few stats lines for bug hunting (they were shown on the pages before).
	if (ImGui::TreeNodeEx("Developer")) {
		ImGui::SeparatorText("Stats");
		if (scene.SwayActive()) {
			const auto& ws = scene.GetWindStats();
			const auto& bs = backend.GetWindStats();
			ImGui::TextDisabled("Foliage sway: %u of %u plants in reach (%u in all), %llu vertices, %.1f MB, %u refits this frame", ws.swaying, ws.inRadius,
				ws.candidates, static_cast<unsigned long long>(bs.vertices), static_cast<double>(bs.bytes) / (1024.0 * 1024.0), bs.refitsLastFrame);
		} else {
			ImGui::TextDisabled("Foliage sway: not active");
		}
		{
			// (47u) Skip Updates That Cannot Affect the Image (always on since 48o).
			const auto& ws = backend.GetWindStats();
			ImGui::TextDisabled("Skipped updates last frame: %u plant refits skipped, %u refit late; %u NPCs skipped; %llu character redos so far",
				ws.culledLastFrame, ws.lateLastFrame, relNpcCulledThisFrame, static_cast<unsigned long long>(relFallbacks));
		}
		// (47z) Keep Buildings in the Game's Sun Shadow Map (always on since 48o).
		ImGui::TextDisabled("Kept for see-through surfaces: %u draws last frame (%u could not be kept: left out; %u self-check misses), %.1f MB%s",
			RayTracingCasterFilter::KeptLastFrame(), RayTracingCasterFilter::RedirectFailedLastFrame(), RayTracingCasterFilter::RedirectLostLastFrame(),
			static_cast<double>(RayTracingCasterFilter::KeptBytes() + (forwardMerged ? static_cast<std::uint64_t>(forwardMergedDesc.Width) * forwardMergedDesc.Height * forwardMergedDesc.ArraySize * 4u : 0u)) / (1024.0 * 1024.0),
			globals::state && forwardMergedFrame != UINT32_MAX && globals::state->frameCount - forwardMergedFrame <= 1u ? "" : " (not merged this frame)");
		ImGui::SeparatorText("Loading screens");
		ImGui::SliderFloat("Loading Screen Work (ms per frame)", &settings.LoadingPumpMs, 2.0f, 32.0f, "%.0f ms");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("While a loading screen is up, the place you arrive at is captured and built for ray tracing, so the first frames you");
			ImGui::Text("  see do not have to do it. This is the CPU time Ray Tracing may use per loading-screen frame. More: ready sooner, but");
			ImGui::Text("  the game's own loading gets less time.");
		}
		ImGui::SliderFloat("Black Screen Window (ms)", &settings.BlackWindowMs, 0.0f, 2000.0f, "%.0f ms");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("How long after the loading screen the picture still counts as black (large budgets; the switch to RT happens here).");
			ImGui::Text("After it the budgets shrink over the fade-in to the small per-frame budgets of normal play.");
		}
		ImGui::SliderFloat("Work per Loaded Cell (ms)", &settings.CellEventMs, 2.0f, 50.0f, "%.0f ms");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Each cell of the place you arrive at is captured and built for ray tracing the moment it finishes loading, behind the");
			ImGui::Text("  loading screen. CPU time per loaded cell: the loading screen gets longer by about this much per cell (about 25 cells");
			ImGui::Text("  per fast travel).");
		}
		ImGui::TreePop();
	}

	if (ImGui::TreeNodeEx("Diagnostics")) {
		{
			// (54o) Background Start (alphabetical: before Capture Fidelity Pair): the deferred start's report (its pipeline states in the one compile queue).
			const auto& t = backend.GetStartTimings();
			std::string line;
			bool warn = bgLateFrames > 0;
			if (!t.deferred) {
				line = backendTried ? "Background Start: not started (see the status above)" : "Background Start: not started yet";
			} else if (backend.PipelinesPending()) {
				line = std::format("Background Start: running since {}: pipelines {} of {} in the compile queue", bgStartWhere, backend.PipelinesDone(), t.total);
			} else {
				line = std::format("Background Start: done at {}, ready after {:.0f} ms (device {:.1f} ms, root signatures {:.1f} ms, pipelines {:.0f} ms in the compile queue, "
								   "longest {:.0f} ms {}); diagnostic pipelines are made when that diagnostic is turned on",
					bgStartWhere, bgReadyMs, t.deviceMs, t.recordMs, t.psoWallMs, t.longestMs, t.longestName);
			}
			if (bgLateFrames)
				line += std::format("; NOT READY on {} visible frames (last: {})", bgLateFrames, bgLateLast);
			if (t.fallbackRerun)
				line += "; a pipeline was refused: the set was made again the old way";
			if (warn)
				ImGui::TextColored({ 1.0f, 0.6f, 0.2f, 1.0f }, "%s", line.c_str());
			else
				ImGui::TextDisabled("%s", line.c_str());
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Ray tracing starts at the game start; its graphics-card programs compile in the one compile queue with every other");
				ImGui::Text("  shader (one progress bar). Where the start began, how long each stage took, and the frames that wanted ray tracing");
				ImGui::Text("  before it was ready (they went on without it; nothing is ever compiled on such a frame). The log has the per-pipeline");
				ImGui::Text("  times ([Precompile]) and the waits ([Precompile]).");
			}
		}
		DrawPairUI();      // (54c) "Capture Fidelity Pair" (alphabetical: first)
		DrawSnapshotUI();  // (54b) "Capture Scene Snapshot"
		// (54j) A/B (alphabetical: after Capture Scene Snapshot, before Count Unanswered Lights). Not saved.
		ImGui::Checkbox("Character Bones: As the Game Reads Them", &charSkinWideBones);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Not saved. On (new, default): every body part of a ray-traced character is posed with the bones the game itself uses for it.");
			ImGui::Text("  Off (old, before 54j): some parts made of several pieces (bare forearms of some outfits, the belts of some guard armour) were posed with the");
			ImGui::Text("  wrong bones: stretched or shifted in the traced shadows, ambient occlusion and reflections, not in the picture itself.");
			ImGui::Text("  Switching captures all characters again (under a second or so); no restart.");
		}
		ImGui::TextWrapped("Status: %s", CharacterBonesStatus().c_str());
		// (S3.1a C5, s31-definitions S31.2) Count Unanswered Lights (alphabetical: after Character Bones). Not saved, default off.
		ImGui::Checkbox("Count Unanswered Lights", &countUnanswered);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Not saved; off by default. Counts, per frame, the lights the ray tracer leaves unanswered for prepass pixels, water, hair");
			ImGui::Text("  and eyes (a proxy) and reflection hits: the shaders are swapped for copies that also count (their pictures are the same,");
			ImGui::Text("  checked offline). The counts are in Visibility Status below and in the F7 columns vis_unanswered_prepass, _water, _hair,");
			ImGui::Text("  _reflect (empty while this is off). Costs some GPU time while on.");
		}
		ImGui::TextWrapped("Status: %s", backend.CountUnansweredStatus().c_str());
		// (53af) E. Crash Diagnostics (DRED): read from the saved settings at the next start (the D3D12 device is made before the menu exists).
		ImGui::Checkbox("Crash Diagnostics (DRED)", &settings.CrashDiagnostics);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("If the graphics card crashes (the game freezes or closes with a device-removed error), the log names the GPU work that was");
			ImGui::Text("  running and the memory it touched (Windows' DRED). No change to the picture. Costs a few percent of the D3D12");
			ImGui::Text("  work (Microsoft: 2-5%), so it is off by default: tick it, save, restart the game. Takes effect after a restart. Currently %s.", Util::Dred::Enabled() ? "on" : "off");
		}
		// (53b) The loading-screen kill switch (Finish Loading Work Behind the Loading Screen) retired: always on.
		const char* views[] = { "Off", "Shadow Source", "RT vs Shadow Map", "BLAS Coverage", "Raw RT Visibility", "RT Hit vs Depth", "Penumbra Radius",
			"History Length", "Adaptive Rays", "SSS: RT Casters", "Distance Quality", "Character Rays", "Point Lights: Candidates", "Point Lights: Traced Lights",
			"Point Lights: Raw Rays", "Point Lights: Denoised", "Point Lights: SSPLS Coverage", "Point Lights: Moving Pixels", "Point Lights: Filter Path", "Characters: RT vs Screen",
			"Point Lights: Character Smooth Normal", "Characters: Shadow Blockers", "Characters: RT Geometry", "Shadow Rays: Deciding Rule Family", "Characters: Receiver Match" };  // (48m) + 2, (53p) + 1, (53v) + 1, (53z) + 2, (54e) + 1, (U1-2) + 1
		static_assert(IM_ARRAYSIZE(views) == static_cast<int>(DebugView::Count));
		// (49h) "Point Lights: SSPLS Coverage" is retired (its Lighting code is gone): the list skips it; the enum keeps its value.
		if (debugView == DebugView::PLSsplsCoverage)
			debugView = DebugView::Off;
		const char* shown[IM_ARRAYSIZE(views) - 1];
		int shownView[IM_ARRAYSIZE(views) - 1];
		int shownCount = 0, pick = 0;
		for (int i = 0; i < IM_ARRAYSIZE(views); ++i) {
			if (i == static_cast<int>(DebugView::PLSsplsCoverage))
				continue;
			if (i == static_cast<int>(debugView))
				pick = shownCount;
			shown[shownCount] = views[i];
			shownView[shownCount++] = i;
		}
		if (ImGui::Combo("Debug View", &pick, shown, shownCount))
			debugView = static_cast<DebugView>(shownView[std::clamp(pick, 0, shownCount - 1)]);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Not saved.");
			ImGui::Text("Shadow Source: red = ray-traced shadow, blue = shadow-map shadow (characters, trees, grass, terrain), green = lit,");
			ImGui::Text("  grey = outside the ray-traced area (cascades and terrain shadows, unchanged), yellow = hand-off band.");
			ImGui::Text("  Terrain shadows are applied later by the lighting and are not shown.");
			ImGui::Text("RT vs Shadow Map: inside the ray-traced area, red = only RT sees a shadow, blue = only the shadow map does.");
			ImGui::Text("  While this view is on, the shadow map keeps every caster so the two can be compared.");
			ImGui::Text("BLAS Coverage: green = the surface is in the ray-traced scene, magenta = it is not (character, leaves, grass, terrain, skipped object;");
			ImGui::Text("  terrain is always magenta here: the probe tests the shadow scene, the reflection-only terrain layer is not tested),");
			ImGui::Text("  yellow/orange = the ray-traced scene has a surface up to a few metres IN FRONT of the depth the game wrote here:");
			ImGui::Text("  something the game does not draw (faded out, switched off), a part that moved since capture, or a surface");
			ImGui::Text("  missing from the depth buffer (seen through alpha-tested cut-outs). Small yellow seams along edges are harmless.");
			ImGui::Text("  Cyan = an alpha-tested surface traced with its cut-out, purple = a ray-traced character.");
			ImGui::Text("Raw RT Visibility: the traced result before smoothing and merging.");
			ImGui::Text("RT Hit vs Depth: white = the ray-traced surface sits exactly where the game draws it,");
			ImGui::Text("  red = it is in front (full red = 256 units), blue = behind, black = nothing there.");
			ImGui::Text("Penumbra Radius (Denoiser Penumbra): blur width per pixel, clear = none (sharp), blue = small, red = 16 px.");
			ImGui::Text("History Length (Denoiser Penumbra): red = this frame only (new, uncovered or fast camera), green = 12 frames.");
			ImGui::Text("Adaptive Rays: magenta = extra rays were traced here (shadow edges).");
			ImGui::Text("SSS: RT Casters (Screen-space shadows: Non-RT casters only): yellow = a ray-traced caster; its screen-space");
			ImGui::Text("  contact shadow is limited to the contact length.");
			ImGui::Text("Distance Quality: green = full quality, towards red = fewer extra rays and a smaller blur with distance,");
			ImGui::Text("  blue = pixels not traced this frame (checkerboard / half pattern), filled from their neighbours.");
			ImGui::Text("Character Rays: cyan = the extra ray against characters ran here, purple = a character shadows it.");
			ImGui::Text("Point Lights: Candidates: shadow-casting lights that reach the pixel (its lit side): green 1, yellow 2, orange 3-4, red 5+.");
			ImGui::Text("Point Lights: Traced Lights: a colour per light; stripes = a second (third, fourth) light traced there too.");
			ImGui::Text("Point Lights: Raw Rays / Denoised: the point-light shadows before / after the clean-up (white = lit).");
			// (48m)
			ImGui::Text("Point Lights: Moving Pixels: where the lamp-shadow clean-up sees a moving surface (game motion vectors): red = it took that");
			ImGui::Text("  surface's own last frame, yellow = none usable (this frame only), magenta = moving but Clean Shadow History is not running");
			ImGui::Text("  (Penumbra v2: its switch on the Point Light Shadows page is off; Penumbra: its shader did not compile). (50e) Penumbra v2 too.");
			// (50g)
			ImGui::Text("  Cyan (Penumbra v2 with Precise Surface Match on) = background a moving character has just uncovered: not moving, treated");
			ImGui::Text("  as a normal pixel (it has no last frame of its own anyway).");
			ImGui::Text("Point Lights: Filter Path: the strongest traced light per pixel. Even rows: red = window beam path, green = Stable Penumbra,");
			ImGui::Text("  blue = standard path, brighter = wider blur (full at 12 px). Odd rows: how much of this frame goes in (dark = 10 %, white = all).");
			// (53p)
			ImGui::Text("Characters: RT vs Screen (indoors with point lights only too): per pixel on and around characters, green = the ray-traced");
			ImGui::Text("  character surface sits where the game draws it, orange = the ray-traced character is IN FRONT of what you see (an old pose,");
			ImGui::Text("  a limb in the wrong place), blue = it is BEHIND what you see (the visible part, e.g. an armour plate or a cloak, is not");
			ImGui::Text("  ray-traced), magenta = a character pixel with nothing ray-traced there at all. Hair is drawn after this view and covers");
			ImGui::Text("  it: hair pixels show what lies under the hair. The per-shape list is under Details > Characters.");
			// (53v)
			ImGui::Text("Point Lights: Character Smooth Normal (needs a No Patches on Bodies switch on, Characters on Ray traced, and a lamp or window");
			ImGui::Text("  light reaching the body): on a character, 16-pixel columns alternate between the body's own smooth normal from its");
			ImGui::Text("  vertex normals (what Smooth-Surface Ray Start uses) and the normal guessed from the screen's depth. Colour = direction");
			ImGui::Text("  (red = +x, green = +y, blue = up). Right: neighbouring columns of the same body area show nearly the same colour and the");
			ImGui::Text("  smooth columns change gently, without facets. Magenta = a character with no vertex normals there. Shadows are not shown.");
			// (53z)
			ImGui::Text("Characters: Shadow Blockers: what blocked each pixel's shadow ray, as the real trace decided it (the same shader with a");
			ImGui::Text("  recorder). Light: the strongest traced lamp at the pixel (default), a traced slot 1-6, or the sun (outdoors, sun shadows on).");
			ImGui::Text("  Solid colour = the part that blocked the ray: pink = body skin, orange = head / face, yellow = hair, white = eyes,");
			ImGui::Text("  brown = brows / lashes / beard, peach = hands, blue = clothing / armour, purple = physics part, red = another actor,");
			ImGui::Text("  grey = static world, green = tree / foliage, black = blocked by a rule without a ray (into the surface / dark side).");
			ImGui::Text("  Bright = the blocker touches the surface, dim = about 2 m away. Half-strength colour = only a partial shadow (facing rule).");
			ImGui::Text("  Diagonal stripes = the ray DID hit something there but a rule let it through; stripe colour = the rule: cyan = inside hit,");
			ImGui::Text("  magenta = the receiving triangle itself (primitive exclusion), yellow = alpha / faint strand, green = left to the smooth");
			ImGui::Text("  start, white = nearer than the ray start, orange = the light's carrier, blue = own-body facing rule, violet = below the smooth");
			ImGui::Text("  surface (own body not tested: 53aa only), teal = the receiving triangle met from inside (the light above it), light green");
			ImGui::Text("  = the same stretch of skin within the facet scale (53ai Facet-Scale Hits Ignored), red = other. (53ai) With Own Body:");
			ImGui::Text("  Shading Offset a lit skin sample the offset dims shows as half-strength black (a rule without a ray).");
			ImGui::Text("  (53af) With Own Hair: Partial Transmission a strand lets a ray through by chance (yellow stripe = let through this");
			ImGui::Text("  frame): thin strands look speckled and change every frame -- the filter averages them.");
			ImGui::Text("  No colour = lit. Dark grey dots = a light inside the fixture clearance / a pixel not traced this frame. Drawn over");
			ImGui::Text("  hair and other see-through surfaces (after them).");
			ImGui::Text("Characters: RT Geometry: the ray-traced characters as the shadow rays see them this frame (this frame's skinned pose),");
			ImGui::Text("  seen straight from the camera. Fill colour = part class (as above), thin dark lines = triangle edges. Compared with the");
			ImGui::Text("  picture (hair included): green edge = matches what you see, orange = the ray-traced surface is IN FRONT of what you see");
			ImGui::Text("  (the occluder is fatter than the model), magenta = a character pixel on screen with no ray-traced surface (missing).");
			ImGui::Text("  Only Part Class shows one class alone (e.g. Hair).");
			// (54e)
			ImGui::Text("Shadow Rays: Deciding Rule Family (every pixel, not only characters): the same record as Shadow Blockers (same Blocker Light), each pixel coloured by the family of rules that");
			ImGui::Text("  decided its ray: what blocked it, or for a lit pixel the rule that let a hit through. Colours: see the legend line.");
			ImGui::Text("  Strong colour = shadowed by that family, light colour = lit because of that family's rule. No colour = lit, nothing met.");
			// (U1-2)
			ImGui::Text("Characters: Receiver Match (outdoors, the sun trace): which ray-traced character surface each pixel inside a character's bounds receives on.");
			ImGui::Text("  Light green = one surface found (cyan: found along the surface normal at a silhouette, blue: an older pose accepted by its bound).");
			ImGui::Text("  Red = no answer: a traced character surface lies near the pixel but none fits its error interval; yellow = more than one fits;");

			ImGui::Text("  magenta = the only surface is an older pose with no bound. No colour = a world surface (or not asked).");
			// (47h)
			ImGui::Text("Note: see-through surfaces drawn after the solid pass (glass, blended arches and banners, water, particles) are drawn");
			ImGui::Text("  over these views: the colours there describe what lies behind them, not the see-through surface itself.");
		}
		// (54r F4) A diagnostic's shaders compile in the background on first use (the game never waits for them): until then its view is empty.
		if (const std::string preparing = DiagnosticsPreparingText(); !preparing.empty())
			ImGui::TextColored({ 1.0f, 0.8f, 0.3f, 1.0f }, "%s", preparing.c_str());
		// (53z) The two character views' own choices, and the Ray Probe (all not saved).
		if (debugView == DebugView::CharFamily) {
			// (54e) The legend (DecidingFamily.hlsli; OverlayCS DbgFamilyColour).
			ImGui::TextWrapped("Legend: white R1 ray origin, pink R2 character rules, yellow R3 hair, blue R4 clothing / armour, orange R5 fixture "
							   "clearance, near black R6 no traced light here, green R7 foliage / world cut-outs, grey world (static), red unattributed.");
		}
		if (BlockerRecordView()) {
			const char* lights[] = { "Strongest Traced Light", "Slot 1", "Slot 2", "Slot 3", "Slot 4", "Slot 5", "Slot 6", "Sun" };
			ImGui::Combo("Blocker Light", &dbgBlockerLight, lights, IM_ARRAYSIZE(lights));
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Not saved. Which light's shadow ray the view shows: the strongest point light traced at each pixel, one traced slot");
				ImGui::Text("  (slot order = the pixel's light ranking), or the sun (outdoors with Sun Shadows on; nothing is shown indoors).");
			}
		}
		if (debugView == DebugView::CharRtGeometry) {
			const char* classes[] = { "All", "Body Skin", "Head / Face", "Hair", "Eyes", "Brows / Lashes / Facial Hair", "Hands", "Clothing / Armour", "Physics Part" };
			ImGui::Combo("Only Part Class", &dbgGeometryClass, classes, IM_ARRAYSIZE(classes));
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Not saved. Shows one part class of the ray-traced characters alone (the others are see-through), e.g. Hair.");
		}
		if (BlockerRecordView() || CharRecordView()) {
			if (backend.DebugToolsFailed())
				ImGui::TextColored({ 1.0f, 0.5f, 0.3f, 1.0f }, "The debug variants could not be set up (see the log): this view stays empty.");
			else if (backend.DebugToolsPreparing())
				ImGui::TextColored({ 1.0f, 0.8f, 0.3f, 1.0f }, "Preparing: the debug variants are compiling in the background (the game goes on; the view appears when they are in).");  // (54r F4)
			else if (dbgPixelFrame != UINT32_MAX && globals::state && globals::state->frameCount - dbgPixelFrame <= 2u)
				ImGui::TextDisabled("Drawn this frame.");
			else
				ImGui::TextDisabled(CharRecordView() ? "Nothing drawn: no ray-traced character in the scene (or Ray Tracing not running here)." :
				                    dbgBlockerLight == 7 ? "Nothing drawn: no sun trace here (indoors, or Sun Shadows Off)." :
				                                           "Nothing drawn: no point-light trace here (Point Light Shadows off / not running).");
		}
		DrawDenoiseStatus();  // (S3.2 C3) Denoise Status (alphabetical: after Debug View, before Flight Recorder)
		// (54e) S0.4 flight recorder (alphabetical: after Debug View, before Ray Probe). Not saved. (54e review) Its own header, so it does not
		// read as part of the debug view's controls above.
		ImGui::SeparatorText("Flight Recorder");
		ImGui::Checkbox("Flight Recorder", &flightRecorderOn);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Not saved. While on, Ray Tracing keeps the last 600 frames of what it did (frame time, each part's state and why, the");
			ImGui::Text("  settings, light and character counts, rebuilds, the trace's switch words) in memory (about 0.7 MB). Save Flight");
			ImGui::Text("  Recorder writes them to Documents\\My Games\\Skyrim Special Edition\\SKSE\\CommunityShaders\\Perf\\flight-<time>.json; it is");
			ImGui::Text("  also written by itself if the graphics card is lost (device removed). No change to the picture; off costs nothing.");
		}
		ImGui::SameLine();
		ImGui::BeginDisabled(!flightRecorderStarted || flightRing.count == 0);
		if (ImGui::SmallButton("Save Flight Recorder"))
			SaveFlightRecorder("button");
		ImGui::EndDisabled();
		if (!flightStatus.empty())
			ImGui::TextWrapped("%s", flightStatus.c_str());
		// (S2.1f) A/B (alphabetical: after Flight Recorder, before Light Registry Mirror Check). Not saved.
		ImGui::SeparatorText("Fog Waits Before Depth Write (Race Fix)");
		ImGui::Checkbox("Fog Waits Before Depth Write (Race Fix)", &fogWaitBeforeDepth);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Not saved. On (new, default): before this frame's depth is written, the graphics card first finishes last frame's fog");
			ImGui::Text("  shadow rays (Particles Use RT Shadows / volumetric fog), which still read that depth. Off (old, before 54-S2.1f): the depth");
			ImGui::Text("  can be overwritten while those rays still run, which can make fog light shafts flicker at depth edges now and then.");
			ImGui::Text("  The fog rays are normally long finished by then, so On usually costs nothing (F7 trace: rt_fog_depth_wait, 2 = it had to wait).");
		}
		ImGui::TextDisabled("Status: %s", FogDepthWaitStatus().c_str());
		// (stage C, C1) History Reset (last): alphabetical, after Fog Waits Before Depth Write, before Light Registry Mirror Check.
		// (stage C, C4) History Registry: alphabetical, after Fog Waits Before Depth Write, before History Reset (last).
		ImGui::SeparatorText("History Registry");
		Util::HistoryRegistry::DrawDiagnostics();
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Every temporal history in the game (ray tracing, SSGI, SSRT, fog, upscalers, VRS, Skylighting, cubemaps): its reset policy, when it");
			ImGui::Text("  last dropped its history, the motion it reprojects with, whether it runs. Reset self-test: on a frame with a history reset every");
			ImGui::Text("  screen-space history that ran must have dropped it (F7 vh_reset_missed). Motion self-test: each row's registered motion matches");
			ImGui::Text("  what its shader is actually given. Both are also in the log.");
		}
		ImGui::SeparatorText("History Reset (last)");
		ImGui::TextWrapped("History Reset (last): %s", Util::ViewHistory::StatusLine().c_str());
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("The one \"the previous frame is not this view\" signal (camera moved more than 300 units or turned more than 50 degrees in a frame,");
			ImGui::Text("  a loading screen, a first/third-person switch, the map, a render-size change). The switch is F11 > Display > Upscaling > Advanced >");
			ImGui::Text("  History Reset (A/B). The camera check must stay at 0 mismatches; \"old rules disagreed\" counts frames where DLSS's or ray tracing's");
			ImGui::Text("  own rule decided differently (each is in the log with both reasons). F7 columns vh_*.");
		}
		// (S2.1) TEMPORARY (removed in S2.2b with Utils/LegacyLights): alphabetical, after Fog Waits Before Depth Write, before Light Registry Status. Not saved.
		ImGui::SeparatorText("Light Registry Mirror Check");
		{
			auto& registry = Util::LightRegistry::Get();
			bool mirrorOn = registry.MirrorWanted() && !registry.MirrorStopped();
			ImGui::BeginDisabled(registry.MirrorStopped());
			if (ImGui::Checkbox("Light Registry Mirror Check", &mirrorOn))
				registry.SetMirrorWanted(mirrorOn);
			ImGui::EndDisabled();
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Not saved; on by default. Since 54-S2.1 one shared light list decides which lights exist each frame, how a light that");
				ImGui::Text("  appears or leaves fades in and out (Light Limit Fix's Lights Fade In and Out) and when Ray Tracing treats a light as a new");
				ImGui::Text("  one. While this is on, the old code runs beside it and the picture always uses the old result where the two differ, so");
				ImGui::Text("  nothing changes on screen; each difference is counted below (and in the F7 trace, lr_mirror_mismatches). Off stops the");
				ImGui::Text("  check for this session (the old copy stops following the game, so it cannot be switched back on until a restart).");
				ImGui::Text("Since 54-S2.2 it also compares the shared light-type cache (kind trait) and the sun / moon hand-over (kind directional:\n  its direction, brightness and phase, and its own reset, target and time-skip decisions).");
				ImGui::Text("Since 54-S3.1a it also runs the point-light selection as it was before (kind selector) and compares every output of it\n  bit for bit; on a difference the old selection's lights are used that frame; (54g) it keeps comparing, counts the differing frames\n  (F7 sel_mirror_mismatch) and logs the first frame of the first 8 runs field by field.\n  (54i) Both get the same light values of the frame; a light the game changes while the check runs is counted on its own and replaces nothing.\n  It runs only in the new classify mode (Classify Lights During Loading on) and only from the start of the session.");
			}
			// (S2.1-fix SF2) Wrapped: the last mismatch's detail is several hundred characters.
			const std::string mirrorStatus = registry.MirrorStatus();
			ImGui::PushStyleColor(ImGuiCol_Text, registry.MirrorMismatchesTotal() > 0 ? ImVec4(1.0f, 0.5f, 0.3f, 1.0f) : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
			ImGui::TextWrapped("Status: %s", mirrorStatus.c_str());
			ImGui::PopStyleColor();
			ImGui::TextWrapped("%s", RayTracingSelectorMirror::Status().c_str());  // (S3.1a C7) TEMPORARY
		}
		// (S2.2) Status only (alphabetical: after Light Registry Mirror Check, before Merged Skin Dispatch): whether each new light-registry
		// path runs, and why not.
		ImGui::SeparatorText("Light Registry Status");
		{
			auto& registry = Util::LightRegistry::Get();
			ImGui::TextWrapped("Classify Lights During Loading: %s", registry.ClassifyStatus().c_str());
			ImGui::TextWrapped("Importance: %s", registry.ImportanceStatus().c_str());
			ImGui::TextWrapped("GPU light table: %s", registry.GpuTableStatus().c_str());
			ImGui::TextWrapped("Sun and moon entries: %s", registry.DirectionalStatus().c_str());
		}
		// (S1.4a C4) A/B (alphabetical: after Light Registry Status, before Ray Probe). Not saved.
		ImGui::SeparatorText("Merged Skin Dispatch");
		ImGui::Checkbox("Merged Skin Dispatch", &mergedSkinDispatch);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Not saved. On (new, default): the ray-traced characters' vertices are posed for the frame by one GPU job for all");
			ImGui::Text("  characters, and their smooth-surface records by one more. Off (old): one GPU job per body part, as before 54-S1.4a.");
			ImGui::Text("  The picture must be identical either way (the offline check compares every posed vertex); On saves CPU time in");
			ImGui::Text("  Ray Tracing's frame work (F7 trace: rt_e_skin_ms) when many characters are around.");
		}
		// (S1.4a fix SF3) The Backend's own state line (off / not running / idle / partly / running), so a reason never outlives its frame.
		{
			using State = RayTracingRT::Backend::MergedSkinState;
			const State state = !mergedSkinDispatch ? State::Off : backend.GetMergedSkinState();
			const std::string skinStatus = !mergedSkinDispatch ? std::string("off (switch): one dispatch per shape") : backend.MergedSkinStatus();
			if (state == State::NotRunning || state == State::Partly)
				ImGui::TextColored({ 1.0f, 0.5f, 0.3f, 1.0f }, "Status: %s", skinStatus.c_str());
			else
				ImGui::TextDisabled("Status: %s", skinStatus.c_str());
		}
		// (R1 / R2) The new rules' families (alphabetical: after Merged Skin Dispatch, before Ray Probe). Saved.
		ImGui::SeparatorText("New Rules");
		ImGui::Checkbox("New Rules: Character Table (R2)", &settings.NewRuleCharacterTable);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: who shadows whom on and around characters is told by identity, not by distance. In first person your body's shadow no longer");
			ImGui::Text("  stops 1.4 m around the camera and people next to you keep theirs; your arms are never shadowed by the hidden body. A carried");
			ImGui::Text("  torch is not blocked by the hand and the torch, but by the rest of its carrier. Characters also shadow the light of lamps in");
			ImGui::Text("  the fog and the sun on things seen in reflections. Off: the old distances. Needs New Rules: Ray Start.");
		}
		// (R6 - R8) alphabetical with R1 - R4 (Families.cpp)
		DrawFamilyItem(Family::kBeyondLimit);
		ImGui::Checkbox("New Rules: Clothing (R4)", &settings.NewRuleClothing);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: see-through clothing (nets, lace, blended fabric) of every character -- you, followers and NPCs -- lets light through by");
			ImGui::Text("  exactly what the game draws of it: the alpha test's holes pass, blended cloth passes its transparency, several layers multiply.");
			ImGui::Text("  Its strength is Own Clothing Cut-outs: Shadow Strength, for everybody. A garment never shadows its own triangle.");
			ImGui::Text("  Point lights and the sun (Penumbra / DLSS RR; SIGMA keeps the old rule). Off: the old rules. Needs Character Table and Ray Start.");
		}
		DrawExtraRanksItem();  // (R6, D9-55) alphabetical: after Clothing, before Fog This Frame
		DrawFamilyItem(Family::kFogThisFrame);
		DrawFamilyItem(Family::kFoliage);
		DrawFamilyItem(Family::kFur);  // "Fur Shells" (alphabetical: Foliage, Fur, Hair)
		ImGui::Checkbox("New Rules: Hair (R3)", &settings.NewRuleHair);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: each hair card counts once in a shadow, however the hairstyle is built (a card drawn twice, or made of a front and a");
			ImGui::Text("  back sheet, used to count two to four times), and light is multiplied through the cards by what the game draws of them.");
			ImGui::Text("  Hair Shadow Density stays your setting: the same value now gives lighter hair shadows than before (compare it with 1).");
			ImGui::Text("  Point lights and the sun (Penumbra / DLSS RR; SIGMA keeps the old rule). Off: the old rules. Needs Character Table and Ray Start.");
		}
		DrawFamilyItem(Family::kLightSelection);
		DrawLightSelectionFixItems();  // (R6 fix 54m) "New Rules: Light Selection: ..." (alphabetical: after "Light Selection (R6)")
		ImGui::Checkbox("New Rules: Ray Start (R1)", &settings.NewRuleRayStart);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: every shadow, ambient occlusion and reflection ray starts on the surface itself, so shadows touch what casts them (feet, cups,");
			ImGui::Text("  clothes on skin, fingers). Off: rays start a few units away, as before.");
		}
		{
			const std::uint32_t bits = NewRuleBits();
			const char* why = bits == 3u                         ? "both families run" :
			                  bits == 1u                         ? "ray start runs; character table is switched off" :
			                  settings.VisibilityRules != 1u     ? "off: Visibility Rules (top of this page) is Old" :
			                  !VisibilityContractCompiled()      ? "off until a restart: Visibility Rules was Old at launch" :
			                                                       "off: New Rules: Ray Start is switched off (the character table needs it)";
			const char* detail = !bits                  ? "" :
			                    !ContractInBuild()     ? " Light Limit Fix is not loaded, so Lighting keeps the old arm (the visibility contract needs it); only the ray-side rules apply." :  // (54o, unification audit)
			                    !activeThisFrame       ? " Ray Tracing does not run this frame." :
			                    skinDraws.empty()      ? " No ray-traced characters this frame: only the ray start applies." :
			                    settings.ReflectionsMode != 0 && !backend.ReflectRulesAvailable() ? " Reflections keep the old rules (their shader was rejected by the driver)." :
			                    !ActorMarks()          ? " The character marks could not be made: your body may shadow your own arms in first person." :
			                    bits != 3u             ? "" :
			                    characters.PlayerHoldsLight() ? " You hold a light: your hand and the item are told by identity." :
			                                             " You hold no light: other lights on you keep the old distance rule.";
			ImGui::TextWrapped("Status: %s.%s", why, detail);
		}
		{
			// (R3 / R4) The alpha material rule: which families run, and why not.
			const std::uint32_t alpha = AlphaRuleBits();
			const bool asked = settings.NewRuleHair || settings.NewRuleClothing;
			const auto st = backend.GetAlphaRuleStatus();
			const bool sigmaRoute = settings.SunShadows && EffectiveDenoiser() == DenoiserMode::Sigma;
			if (!asked)
				ImGui::TextWrapped("Hair / Clothing: off (switches). Sheet pairing: %s.", backend.SheetPairingWanted() ? "computed (Hair or Clothing ran earlier this session)" : "not computed until Hair or Clothing runs (no CPU time spent)");
			else if (!alpha)
				ImGui::TextWrapped("Hair / Clothing: not running: %s.", NewRuleBits() == 0u ? "the new rules are off (see the line above)" : "they need New Rules: Character Table");
			else
				ImGui::TextWrapped("Hair / Clothing: %s%s%s. %u hair and %u clothing cut-outs follow the rule (%u test only, %u blended, %u test + blend%s); hair draw copies "
								   "folded: %u (%u with the tested copy's threshold), left separate: %u; hair sheets paired: %.0f %%, duplicates never counted: %.0f %%.%s%s",
					(alpha & 1u) ? "hair runs" : "hair off", (alpha & 2u) ? ", clothing runs" : ", clothing off",
					sigmaRoute ? " (sun: SIGMA keeps the old rules until its translucent mode exists)" : "", st.hairRecords, st.clothRecords, st.modes[1], st.modes[2], st.modes[3],
					st.blendUnknown ? std::format(", {} without blend information taken as test only", st.blendUnknown).c_str() : "", st.drawCopies, st.opaqueAbove,
					st.copiesSeparate, st.hairTriangles ? 100.0 * static_cast<double>(st.sheetPaired) / static_cast<double>(st.hairTriangles) : 0.0,
					st.hairTriangles ? 100.0 * static_cast<double>(st.sheetDuplicates) / static_cast<double>(st.hairTriangles) : 0.0,
					st.densityUnknown ? std::format(" {} cut-outs without a texel density (128 u per texture).", st.densityUnknown).c_str() : "",
					" The ray-traced AO, fog and reflections keep the old rules; blend-only hair and garments are not traced yet.");
		}
		// (fix54m) The R1 fixes, alphabetical after "Ray Start (R1)" ('(' sorts before ':'). Saved; each acts only while the new ray start runs.
		ImGui::Checkbox("New Rules: Ray Start: AO Through Own Sheer Clothing", &settings.NewRuleAOOwnSheer);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: the ray-traced AO of skin under the character's own see-through clothing (a sheer bodysuit, stockings, nets) lets");
			ImGui::Text("  the ambient light through by the cloth's coverage x Own Clothing Cut-outs: Shadow Strength, as the sun and the lamps");
			ImGui::Text("  already do. Off: the cloth counts as solid for the AO, so the skin under it goes black (54l). Needs Ray Start (R1).");
		}
		ImGui::Checkbox("New Rules: Ray Start: One Start in Every Pass", &settings.NewRuleOneStart);  // (A2)
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: the passes that still started their rays on characters their own way now use the same start as the sun and the lamps:");
			ImGui::Text("  a character seen in a reflection of its own body (the reflection ray starts on the traced body, skipping only the triangle it");
			ImGui::Text("  starts on, instead of a few units off), hair's own shadow rays (from the hair card itself, 0.02 units nearer), and lamp");
			ImGui::Text("  shadows on water (characters touching the water shadow it right up to the contact). Off: as 54o. Needs Ray Start (R1).");
		}
		if (settings.NewRuleOneStart) {
			// (A2) Per pass: "running" only for a pass that ran with the table's starts within the last frame (stamped where its flag is set).
			const std::uint32_t frame = globals::state->frameCount;
			auto ran = [frame](std::uint32_t a_stamp) { return a_stamp != UINT32_MAX && frame - a_stamp <= 1u; };
			if (NewRuleBits() == 0u) {
				ImGui::TextDisabled("Status (One Start in Every Pass): not running: Ray Start (R1) does not run (see its status).");
			} else {
				const char* reflect = ran(oneStartReflectFrame) ? "running" :
				                      settings.ReflectionsMode == 0          ? "not running: RT reflections are off" :
				                      !backend.ReflectRulesAvailable()      ? "not running: the new-rules reflection shader was rejected by the driver" :
				                                                              "not running: no reflection trace this frame";
				const char* hair = ran(oneStartHairFrame) ? "running" :
				                   !backend.HairRulesAvailable() ? "not running: the hair new-rules shader was rejected by the driver" :
				                                                   "not running: no hair pass this frame (Hair: Own Shadow Rays off, or no character near)";
				const char* water = ran(oneStartWaterFrame) ? "running (where lamps light water in view)" :
				                    !pointWaterOn            ? "not running: Point Light Shadows on Water is unavailable" :
				                                               "not running: no point-light trace this frame";
				ImGui::TextDisabled("Status (One Start in Every Pass): reflections %s; hair %s; water %s.", reflect, hair, water);
			}
		}
		ImGui::Checkbox("New Rules: Ray Start: Own Reversed Sheet", &settings.NewRuleOwnSheet);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: a double-sided cloth made of two copies of one sheet (market canopies, banners, tents) no longer shadows itself where");
			ImGui::Text("  its hidden inner copy pokes through the visible one (black patches stuck on the cloth). Sun, lamps and AO.");
			ImGui::Text("  Off: the hidden copy blocks (54l). Needs Ray Start (R1).");
		}
		// (U3-1) With New Rules: Character Table on, geometric visibility no longer reads the normal map: these two switches have no reader there and are
		// shown greyed with a note (their saved values are kept; only the Character Table switch-off arm still reads them until they are removed).
		const bool skinFacingIdle = NewCharacterTable();
		ImGui::BeginDisabled(skinFacingIdle);
		ImGui::Checkbox("New Rules: Ray Start: Skin Facing From the Normal Map", &settings.NewRuleSkinNormalMap);  // (54p item 5)
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: on character skin, which way the skin faces a light is taken from its normal map (the detailed face you see), not");
			ImGui::Text("  from the low-poly mesh the rays hit. The skin is dark without a ray only where both say it faces away; where they");
			ImGui::Text("  disagree the ray decides. The mesh's own skin no longer shadows itself within a short distance set by how far the");
			ImGui::Text("  two disagree (none where they agree, at most 1 unit); hair, brows, helmets and other parts always cast. The Soft");
			ImGui::Text("  Terminator is not applied to such skin. Sun and lamps; needs Ray Start (R1). Off: the 54o rules.");
			ImGui::Text("  Also (always with it): where the ray starts under the low-poly skin and only leaves the head further on, with no skin");
			ImGui::Text("  surface met before, the head no longer shadows that skin (the dark patches on side-lit cheeks and lips).");
		}
		{
			ImGui::Indent();
			ImGui::Checkbox("New Rules: Ray Start: Skin Facing: Fade Near Own Bumps", &settings.NewRuleSkinNearFade);  // (V1 F2)
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (with Skin Facing From the Normal Map): a bump of the low-poly skin a little way off (under 3 units) on the same stretch");
				ImGui::Text("  of skin no longer shadows it outright: the more the normal map and the mesh disagree there, and the lower the light");
				ImGui::Text("  stands over the normal-mapped skin, the more light it lets through (none past 3 units; folds turned back toward the");
				ImGui::Text("  skin, and other parts -- hair, brows, clothes -- always cast). Sun (not with SIGMA) and lamps. Off: such bumps shadow fully.");
			}
			ImGui::Unindent();
		}
		ImGui::EndDisabled();
		if (skinFacingIdle)
			ImGui::TextDisabled("  (no effect with Character Table on: shadows no longer read the normal map; the setting is kept)");
		ImGui::Checkbox("New Rules: Ray Start: Smooth Start on Characters (Temporary A/B)", &settings.NewRuleCharacterSmoothStart);  // (contract S)
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A temporary comparison: pick the one that looks better in play; the other, and this switch, are then removed.");
			ImGui::Text("On: the shadow rays of skin, armour and clothes start slightly above the low-poly mesh, on the rounded surface its vertex normals");
			ImGui::Text("  describe (Hanika 2021). Shadow edges are rounder; on coarse cloth some light can leak through folds.");
			ImGui::Text("Off (default): they start right on the surface you see. No such leaks; shadow edges can follow the mesh's flat facets.");
			ImGui::Text("Sun and lamps, at once, no restart. World surfaces, hair and lace are not affected. Needs Ray Start (R1) and Character Table.");
		}
		if (settings.NewRuleCharacterSmoothStart)
			ImGui::TextDisabled("Status (Smooth Start on Characters): %s", CharacterSmoothStart() ? "running." : "not running: Ray Start (R1) or Character Table is not in effect.");
		ImGui::Checkbox("New Rules: Ray Start: Smooth Start on World Surfaces", &settings.NewRuleSmoothWorld);  // (fix54m F4)
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: a rounded but low-poly world surface (stones, pillars, barrels) gets a soft sun and lamp terminator: where a flat facet faces");
			ImGui::Text("  away from the light but the surface the lighting shades (its vertex normals) faces it, the shadow ray starts on that smooth");
			ImGui::Text("  surface (Hanika 2021) and passes its own facet. Off: the facet decides (hard, faceted edge, 54l). Needs Ray Start (R1).");
			ImGui::Text("  Switching it re-captures the scene (vertex normals are read only while it is on: about 10 MB indoors, 100 - 160 MB outdoors).");
		}
		ImGui::Checkbox("New Rules: Ray Start: Soft Terminator on Characters (Chiang 2019)", &settings.NewRuleSoftTerminator);  // (54n D1)
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: on skin and other character surfaces near a low sun or lamp, the lit side fades into the shadowed side instead of");
			ImGui::Text("  stopping at a hard, polygon-shaped line. It uses Chiang, Li & Burley 2019 (\"Taming the Shadow Terminator\", the term");
			ImGui::Text("  film renderers use): how far the shading normal (with the normal map) leans past the smooth body surface toward the light");
			ImGui::Text("  dims the light there smoothly to 0 at that surface's edge. Off: the surface's edge cuts hard (54m). Sun (not with SIGMA)");
			ImGui::Text("  and lamps; needs Ray Start (R1). Runs RTAO's normal prep every frame (about 0.1 ms at 4K) even when RTAO is off.");
			ImGui::Text("  (U3) With Character Table on, the term is applied where the surface is shaded (Lighting), with the surface the rays");
			ImGui::Text("  start from as its reference: the shadow rays carry no terminator term any more, and no normal prep runs for it.");
			ImGui::Text("  Sun and lamps, every denoiser route. Off: the light is not dimmed toward the edge (the shadow rays alone).");
		}
		ImGui::Checkbox("New Rules: Ray Start: Trust the Traced Triangle", &settings.NewRuleTrustTriangle);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: whether a surface faces away from a light is told by its own traced triangle, not by the screen's one-pixel normal,");
			ImGui::Text("  so a ray never restarts behind a floor or wall and light cannot leak through plank seams. Sun, lamps and AO.");
			ImGui::Text("  Off: the screen normal decides first (54l). Needs Ray Start (R1).");
		}
		if (NewRuleBits() == 0u && (settings.NewRuleAOOwnSheer || settings.NewRuleOwnSheet || settings.NewRuleSmoothWorld || settings.NewRuleSoftTerminator ||
		                             settings.NewRuleTrustTriangle || settings.NewRuleSkinNormalMap))
			ImGui::TextDisabled("Status: the Ray Start fixes above do nothing: Ray Start (R1) does not run (see its status).");
		else {
			if (settings.NewRuleOwnSheet)
				ImGui::TextDisabled("Status (Own Reversed Sheet): %s", backend.WorldSheetStatus().c_str());
			if (settings.NewRuleSkinNormalMap) {  // (54p item 5): running only when this frame's traces got the rule with its inputs
				const std::uint32_t frame = globals::state->frameCount;
				const bool sent = skinMapSentFrame != UINT32_MAX && frame - skinMapSentFrame <= 1u;
				if (const char* why = SkinMapWhyNot())
					ImGui::TextDisabled("Status (Skin Facing From the Normal Map): not running: %s.", why);
				else if (!sent)
					ImGui::TextDisabled("Status (Skin Facing From the Normal Map): not running: no sun or lamp trace this frame.");
				else if (!bodyMarkMade)
					ImGui::TextDisabled("Status (Skin Facing From the Normal Map): not running: no skin mark this frame (no traced character, or Subsurface Scattering off).");
				else if (!softNormalsThisFrame)
					ImGui::TextDisabled("Status (Skin Facing From the Normal Map): not running this frame: no shading normals (first frame after a cut or resize).");
				else
					ImGui::TextDisabled("Status (Skin Facing From the Normal Map): running (sun and lamps; skin pixels with a shading normal). Ray Probe: per pixel.");
				if (const char* why = SkinFadeWhyNot())  // (V1 F2)
					ImGui::TextDisabled("Status (Fade Near Own Bumps): not running: %s.", why);
				else if (settings.SunShadows && EffectiveDenoiser() == DenoiserMode::Sigma)
					ImGui::TextDisabled("Status (Fade Near Own Bumps): with the rule above, lamps only (the sun is denoised by SIGMA, whose input is lit or shadowed).");
				else
					ImGui::TextDisabled("Status (Fade Near Own Bumps): with the rule above (sun and lamps).");
			}
			if (settings.NewRuleSmoothWorld)
				ImGui::TextDisabled("Status (Smooth Start on World Surfaces): %s", backend.WorldSurfStatus().c_str());
			if (settings.NewRuleSoftTerminator) {  // (54n D1)
				if (const char* why = SoftTerminatorWhyNot())
					ImGui::TextDisabled("Status (Soft Terminator on Characters): not running: %s.", why);
				else if (SoftTerminatorInLighting())  // (U3-3)
					ImGui::TextDisabled("Status (Soft Terminator on Characters): running in Lighting (sun and lamps); reference normal %s this frame (%llu frames bound).",
						refNormalBound ? "bound" : "not traced", static_cast<unsigned long long>(refNormalFrames));
				else
					ImGui::TextDisabled("Status (Soft Terminator on Characters): running; shading normals this frame: %s (%llu frames with, %llu without)%s.",
						softNormalsThisFrame ? "yes" : "no (hard edge this frame)", static_cast<unsigned long long>(softNormalsFrames),
						static_cast<unsigned long long>(softNormalsMissed), EffectiveDenoiser() == DenoiserMode::Sigma ? "; the sun keeps the hard edge on the SIGMA route" : "");
			}
		}
		// (A2) "New Rules: Skin Marks ..." (alphabetical: after "Ray Start", before "Sun").
		ImGui::Checkbox("New Rules: Skin Marks Without Subsurface Scattering", &settings.NewRuleSkinMarkNoSss);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: with Subsurface Scattering not loaded, skin still tells Ray Tracing it is skin (the same mark SSS writes), so its shadow");
			ImGui::Text("  rules (no patches on bodies, own-body shadows, skin transmission) treat it as skin, not as clothing. Off: as 54o (without SSS");
			ImGui::Text("  skin is taken for clothing). With SSS loaded nothing changes. Takes effect after the Lighting recompile of this package.");
		}
		if (settings.NewRuleSkinMarkNoSss) {
			ImGui::TextDisabled("Status (Skin Marks Without Subsurface Scattering): %s",
				globals::features::subsurfaceScattering.loaded ? "not running: Subsurface Scattering is loaded (it writes the skin mark itself)." :
				!ActorMasksMark()                               ? "not running: Ray Tracing asks for no character marks this session (see Ray Start (R1))." :
				!globals::features::lightLimitFix.loaded        ? "not running: Light Limit Fix is not loaded (the flag travels in its constants)." :
				                                                  "running.");
		}
		// (A2) "New Rules: Sun: ..." (alphabetical: after "Ray Start", before "Water").
		ImGui::Checkbox("New Rules: Sun: Hair and Sheer Cloth Without Coin Flip", &settings.NewRuleSunTransmit);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On: sunlight through hair (Hair Shadow Density) and through a character's own see-through clothing is dimmed by how much");
			ImGui::Text("  the strands or the cloth cover, on every ray, as the lamps already do. Off: each sun ray is either fully blocked or fully");
			ImGui::Text("  free by chance (a coin flip weighted by the coverage), which leaves grain on faces under hair that the denoiser cannot");
			ImGui::Text("  smooth (54o). Not with the SIGMA denoiser (it needs lit-or-shadowed input); needs Ray Start (R1).");
		}
		if (settings.NewRuleSunTransmit) {
			if (const char* why = SunTransmitWhyNot())
				ImGui::TextDisabled("Status (Sun: Hair and Sheer Cloth Without Coin Flip): not running: %s.", why);
			else if (!backend.SunTransmitRead())
				ImGui::TextDisabled("Status (Sun: Hair and Sheer Cloth Without Coin Flip): not running: the sun ran without characters with cut-outs this frame (the only variant that reads it).");
			else
				ImGui::TextDisabled("Status (Sun: Hair and Sheer Cloth Without Coin Flip): running.");
		}
		DrawFamilyItem(Family::kWaterThisFrame);  // (R8) after Ray Start (alphabetical)
		ImGui::SeparatorText("Ray Probe");
		ImGui::Checkbox("Ray Probe (Key, Menu Closed)", &rayProbeEnabled);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Not saved. While on, a small crosshair marks the screen centre. Close the menu, aim at a spot, press the key: that pixel's");
			ImGui::Text("  shadow rays (every traced point light and the sun) are traced once more by the real shaders with a recorder, and");
			ImGui::Text("  every surface each ray met is written down with the rule that decided it. Files: Documents\\My Games\\Skyrim Special");
			ImGui::Text("  Edition\\SKSE\\CommunityShaders\\Perf\\ray-probe-<time>.json and .txt. The probe checks itself against the real result at");
			ImGui::Text("  that pixel: a mismatch is written at the top of the file and on the line below.");
			ImGui::Text("53ax: the time in the name has milliseconds (quick presses no longer overwrite each other), and each probe also saves");
			ImGui::Text("  ray-probe-<time>.png: the middle 512 x 512 of the picture on screen, the probed pixel between four magenta brackets.");
		}
		ImGui::SameLine();
		if (capturingRayProbeKey) {
			ImGui::TextUnformatted("press a key (Esc cancels)");
		} else {
			if (ImGui::SmallButton(std::format("Key: {}##rayprobekey", Util::Input::KeyIdToString(rayProbeKey)).c_str()))
				capturingRayProbeKey = true;
		}
		if (!rayProbeStatus.empty())
			ImGui::TextWrapped("%s", rayProbeStatus.c_str());
		// (S3.3 C7) Schedule Status (alphabetical: after Ray Probe, before Self-Test).
		DrawScheduleStatus();
		// (54e) S0.4 device self-test (alphabetical: after Ray Probe, Schedule Status).
		ImGui::SeparatorText("Self-Test");
		if (!selfTestReport.ran && selfTestRequested)
			ImGui::TextDisabled("Self-Test: requested; runs on the next frame with Ray Tracing running");
		else if (!selfTestReport.ran && selfTestPendingLoad)
			ImGui::TextDisabled("Self-Test: pending next load (it runs inside a loading screen; Ray Tracing came on after the last one)");
		else if (!selfTestReport.ran)
			ImGui::TextDisabled("Self-Test: not run yet (runs once inside the first loading screen with Ray Tracing running)");
		else if (selfTestReport.passed && selfTestReport.lazyPending)
			ImGui::TextDisabled("Self-Test: passed so far -- %s (%.1f ms); the pipeline states made on first use are still being checked", selfTestTime.c_str(), selfTestReport.ms);
		else if (selfTestReport.passed)
			ImGui::TextColored({ 0.6f, 0.9f, 0.6f, 1.0f }, "Self-Test: passed -- %s (%.1f ms)", selfTestTime.c_str(), selfTestReport.ms);
		else
			ImGui::TextColored({ 1.0f, 0.5f, 0.3f, 1.0f }, "Self-Test: failed (%s) -- %s", selfTestReport.failure.c_str(), selfTestTime.c_str());
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("A check of the graphics card side of Ray Tracing, run once per game start inside a loading screen (nothing visible): every");
			ImGui::Text("  root signature within the 64-DWORD limit (computed), every pipeline state created, every shared texture kind created");
			ImGui::Text("  on this card, and one test ray against a one-triangle scene (must hit at distance 10) and one that must miss.");
			ImGui::Text("  It checks the device and the shaders, not the picture. The full report is in CommunityShaders.log.");
			if (selfTestReport.ran)
				for (const auto& r : selfTestReport.rootSignatures)
					ImGui::Text("  root signature %s: %u DWORDs%s", r.name.c_str(), r.dwords, r.ok ? "" : " (FAIL)");
		}
		// (54e review F4) Not while the background part still runs (it would wait for it on this thread), not while Ray Tracing is not running.
		const bool selfTestBusy = backend.SelfTestBusy() || selfTestRequested;
		ImGui::BeginDisabled(selfTestBusy || !backend.IsReady());
		if (ImGui::SmallButton("Run Self-Test Again"))
			selfTestRequested = true;
		ImGui::EndDisabled();
		if (selfTestBusy) {
			ImGui::SameLine();
			ImGui::TextDisabled("still checking");
		} else if (!backend.IsReady()) {
			ImGui::SameLine();
			ImGui::TextDisabled("Ray Tracing is not running");
		}
		// (S1.1b) Shape Records (alphabetical: after Self-Test). Each captured shape's record: the class from engine data beside the decision
		// the capture made with today's rules (which is what everything still uses). Not saved; no change to the picture.
		ImGui::SeparatorText("Shape Records");
		{
			// (S1.1 review SF1) The records' facts are read here, on demand (never in the capture loops).
			scene.CompleteRecords();
			characters.CompleteRecords();
			const auto world = scene.RecordSummary();
			const auto chars = characters.RecordSummary();
			const double buildMax = std::max(world.clock.maxFrameMs, chars.clock.maxFrameMs);
			if (!backend.IsReady())
				ImGui::TextDisabled("Shape Records: not running (Ray Tracing is not running)");
			else if (world.records == 0 && chars.records == 0)
				ImGui::TextDisabled("Shape Records: not running (no shape captured yet: no scene here, or every object switch is off)");
			else {
				ImGui::Text("Shape Records: running: %u world and %u character records; %u mismatches; build %.2f ms max", world.records, chars.records, world.selfCheck, buildMax);
				ImGui::Text("  Compared with today's rules: %u differ, %u cannot be decided (data missing), %u left out by today's rules (no record), "
							"%u stale (3D changed); hair twin pairs %u",
					world.disagreements + chars.disagreements, world.undetermined + chars.undetermined, world.dropped + chars.dropped, world.stale + chars.stale,
					chars.twinPairs);
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Every captured shape carries a record: what it is according to the game's own data (the hair material, the head-part");
				ImGui::Text("  type, the armour slot, the base object's type) next to the decision today's rules made (words in names and texture");
				ImGui::Text("  paths). Ray Tracing still uses today's decisions only: the counts are for checking.");
				ImGui::Text("Mismatches must stay 0: a cut-out whose recorded foliage value differs from the one its capture used.");
				ImGui::Text("Build: the largest time the capture spent on records in one frame (%.3f ms over the session). The rest of a record is read", world.clock.totalMs + chars.clock.totalMs);
				ImGui::Text("  only when this section, the log button, the Per Shape list or a snapshot needs it (%.1f ms in all, at most %.1f ms at once).",
					world.clock.completeMs + chars.clock.completeMs, std::max(world.clock.maxCompleteMs, chars.clock.maxCompleteMs));
				ImGui::Text("Cannot be decided = the data needed is not readable for that shape (never counted as a difference). Left out = shapes");
				ImGui::Text("  today's rules drop before a record exists (hair / physics parts / cut-outs off, tiny face parts, foliage on the shadow map).");
				ImGui::Text("Stale = the object or character was rebuilt (its 3D changed) after the shape was captured: not compared until it is captured again.");
				ImGui::Text("  Face details (beards, brows kept) are recorded but not compared (with Drop Tiny Face Parts on, today's rule decides only what it drops).");
				ImGui::Text("Hair twin pairs = one character's hair drawn twice (found when the hair is captured; only recorded).");
				if (!settings.Characters)
					ImGui::Text("Characters are not ray traced (Objects in Ray Tracing > Characters): no character records.");
			}
			ImGui::BeginDisabled(world.records == 0 && chars.records == 0);
			if (ImGui::SmallButton("Log Shape Records")) {
				scene.LogShapeClassReport();
				characters.LogShapeClassReport();
			}
			ImGui::EndDisabled();
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Writes into CommunityShaders.log one line per shape whose class from data differs from today's decision (with its inputs), and the counts by reason.");
		}
		// (R6 / R7) Speculative (alphabetical: after Shape Records, before Visibility Contract View; Families.cpp).
		ImGui::SeparatorText("Speculative");
		DrawSpeculativeItems();
		// (S4) Visibility Contract View (alphabetical: after Shape Records, before Visibility Status).
		ImGui::SeparatorText("Visibility Contract View");
		DrawVisibilityContractView();
		// (S3.1a C3) Visibility Status (alphabetical: after Shape Records): the receiver classes' unanswered-light counts.
		ImGui::SeparatorText("Visibility Status");
		DrawVisibilityStatus();
		// (S2.2 C3, D-1) A/B (alphabetical: after Visibility Status, the last entry). Not saved; on = new.
		ImGui::SeparatorText("Window Lights Current in Ray Tracing");
		{
			auto& registry = Util::LightRegistry::Get();
			ImGui::Checkbox("Window Lights Current in Ray Tracing", &registry.WindowCurrentForRT());
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Not saved; on by default. Window Light (Linear Lighting's window colours that follow the sun and the weather) works out");
				ImGui::Text("  each frame's window-light colours. Ray Tracing read the lights before that happened, so its window lights used last");
				ImGui::Text("  frame's colours (and on entering an interior, one frame without them). On: the colours are worked out first, so Ray");
				ImGui::Text("  Tracing and the screen use the same frame's. Off: as before. Needs Light Limit Fix (which works them out).");
			}
			ImGui::TextWrapped("Status: %s", registry.WindowCurrentStatus().c_str());
		}
		ImGui::Separator();  // the status lines below belong to no entry
		if (!lastEventsSummary.empty())
			ImGui::TextWrapped("Last transition: %s", lastEventsSummary.c_str());
		{
			// (46q) Builds budgeted by GPU time (always, 47m; F7 rt_bud_* columns).
			const auto& bud = backend.GetBudgetSample();
			ImGui::TextDisabled("Build budget: %.1f GPU ms per million triangles, prep base %.2f ms, budget %u triangles", bud.msPerMillionTris, bud.prepBaseMs,
				bud.triBudget);
		}

		const auto& sc = scene.GetStats();
		const auto& skip = sc.skipped;
		const auto& check = backend.GetTlasCheck();
		std::uint32_t mismatched = 0, notBuilt = 0;
		for (int c = 0; c < RayTracingRT::kInstanceCategories; ++c) {
			mismatched += check.mismatched[c];
			notBuilt += check.notBuilt[c];
		}
		const float frameMs = Util::GpuPassTimers::GetSingleton()->SmoothedMs(Util::GpuBucket::RayTracing);
		ImGui::Text("GPU: %.2f ms on the RT queue (builds + trace)%s", rt.smoothedGpuMs,
			frameMs > 0.0f ? std::format(", {:.2f} ms in the frame (Performance Overlay row)", frameMs).c_str() : "");
		ImGui::Text("CPU: %.2f ms this frame, capture %.2f ms (worst %.2f ms, last cell %.1f ms in total)", lastCpuMs, sc.lastGatherMs,
			sc.maxGatherMs, sc.lastCellMs);
		ImGui::SameLine();
		if (ImGui::SmallButton("Reset worst")) {
			scene.ResetPeaks();
			characters.ResetPeaks();
			cpuWorst = {};
		}
		ImGui::Text("VRAM: %s total", Megabytes(vram).c_str());
		const ImVec4 bad{ 1.0f, 0.5f, 0.3f, 1.0f }, good{ 0.6f, 0.9f, 0.6f, 1.0f };
		ImGui::TextColored(mismatched ? bad : good, "Self-check: %u of %u instances outside the game's own bounds (%llu so far, should be 0)", mismatched,
			check.checked, static_cast<unsigned long long>(check.mismatchedTotal));
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("Each ray-traced instance, exactly as handed to the GPU, must lie inside the bounds the game computed for its shapes. Details in the log.");
		ImGui::TextColored(sc.missedConfirmed ? bad : good, "Missed casters: %u big shapes cast a shadow-map shadow inside the traced area but are not in the scene",
			sc.missedConfirmed);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Shapes with a bound radius of %.0f units or more drawn into the sun shadow map inside the traced area.", RayTracingCasterFilter::kMissedMinRadius);
			ImGui::Text("Counted once each, only after their cell finished capturing and their BLAS was built (%u were re-checked later).", sc.missedPending);
			ImGui::Text("Each distinct one is described in the log (8 per 10 s, 200 per session; characters and tree leaves are not).");
			ImGui::Text("A reference its cell did not have when captured gets one recapture first (%u requested so far).", sc.missedRecaptures);
		}
		{
			static constexpr const char* kDenoiserNames[] = { "Off", "Penumbra", "Penumbra", "DLSS RR", "NRD SIGMA" };
			const auto& q = lastQuality;
			ImGui::Text("In effect: denoiser %s, %u+%u rays, pattern %s / far %s, fall-off %.0f-%.0f, other characters %s (%u of %u shapes re-used)",
				kDenoiserNames[static_cast<int>(lastEffectiveDenoiser)], q.baseRays, q.extraRays, kPatternNames[std::min(q.tracePattern, 2u)],
				kPatternNames[std::min(q.farPattern, 2u)], q.falloffStart, q.falloffEnd, q.npcReduced ? "reduced" : "full", backend.GetSkinStats().reusedLastFrame,
				backend.GetSkinStats().drawsLastFrame);
		}

		if (ImGui::TreeNodeEx("Details")) {
			if (!lastLoadingSummary.empty())
				ImGui::TextWrapped("Last loading screen: %s", lastLoadingSummary.c_str());
			{
				const auto& pools = rt.pools;
				ImGui::Text("  Pools: %s reserved in %u blocks, %s in use; blocks made behind loading / black screens %llu, on the pool thread %llu, released %llu",
					Megabytes(pools.reservedBytes).c_str(), pools.blocks, Megabytes(pools.usedBytes).c_str(), static_cast<unsigned long long>(pools.syncBlocksTotal),
					static_cast<unsigned long long>(pools.asyncBlocksTotal), static_cast<unsigned long long>(pools.blocksReleased));
			}
			if (!backend.AdapterDescription().empty())
				ImGui::Text("GPU: %s", backend.AdapterDescription().c_str());
			ImGui::Text("Cells: %u captured, %u loading, %u recaptured (total)", sc.cellsComplete, sc.cellsGathering, sc.recaptures);
			ImGui::Text("Scene: %u shapes, %.2f M triangles (persistent references taken: %u statics, %u objects)", sc.shapes,
				static_cast<double>(sc.triangles) / 1e6, sc.persistentRefs, sc.persistentObjects);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::Text("Persistent references are kept by the worldspace, not by the cell they stand in; they are taken with that cell.");
			{
				const auto& ob = sc.objects;
				ImGui::Text("Objects: %u now (captured so far: doors/activators/movable %u, items %u, trees/plants %u), %u shapes in the scene,",
					ob.captured, ob.refs[0], ob.refs[1], ob.refs[2], ob.registeredShapes);
				ImGui::Text("  %u distinct meshes (%.2f M triangles)%s", ob.meshes, static_cast<double>(ob.meshTriangles) / 1e6,
					ob.overBudget ? std::format(", {} new meshes left out (VRAM budget)", ob.overBudget).c_str() : "");
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Doors, activators, movable statics, lights, loose items and the opaque parts of trees and plants (trunks, branches).");
					ImGui::Text("Each is traced where it is this frame. Leaves and other alpha-tested parts keep their shadow-map shadow");
					ImGui::Text("  unless Foliage / Cut-outs are ray traced.");
				}
			}
			{
				// Alpha-tested casters.
				const auto& al = sc.alpha;
				const auto& ab = alphaBytes;
				ImGui::Text("Alpha-tested: %u shapes traced with their cut-out (%u captured, %u meshes, %.2f M triangles, %u instances last frame)",
					al.registered, al.captured, al.meshes, static_cast<double>(al.meshTriangles) / 1e6, ab.instancesLastFrame);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Captured shapes wait until their BLAS is built and their texture is ready; then they leave the shadow map.");
					ImGui::Text("Cyan in BLAS Coverage = an alpha-tested surface the ray tracer sees with its cut-out.");
				}
				ImGui::Text("  Textures: %u as 256x256 alpha copies (%u being made)", ab.texturesFallback, ab.texturesPending);
				ImGui::Text("  VRAM: texcoords %s of %s, copies %s, records %s; left to the shadow map: %u mesh, %u texture, %u buffer full",
					Megabytes(ab.uvBytesUsed).c_str(), Megabytes(ab.uvBytes).c_str(), Megabytes(ab.layerBytes).c_str(), Megabytes(ab.infoBytes).c_str(),
					al.failedMesh, al.failedTexture, al.failedRecord);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Texcoords: 24 bytes per alpha-tested triangle (one buffer of %s, allocated on first use). Copies: 256x256 alpha layers.",
						Megabytes(64ull << 20).c_str());
					ImGui::Text("Left to the shadow map (since start): mesh unreadable or too big, texture not registrable, texcoord buffer / copy layers / records full");
					ImGui::Text("  (copy layers full %llu, texcoords full %llu, records full %llu).", static_cast<unsigned long long>(ab.layersFull),
						static_cast<unsigned long long>(ab.uvFull), static_cast<unsigned long long>(ab.infosFull));
				}
			}
			{
				// Characters.
				const auto& ch = characters.GetStats();
				const auto& sk = backend.GetSkinStats();
				ImGui::Text("Characters: %u actors (%u in range), %u shapes traced of %u captured (%u skinned, %u rigid, %u physics, %u hair, %u alpha-tested)",
					ch.actors, ch.inRange, ch.registered, ch.shapes, ch.skinnedShapes, ch.rigidShapes, ch.physicsShapes, ch.hairShapes, ch.alphaShapes);
				ImGui::Text("  Hair recognised (since capture): %u by the hair tint material, %u by name / texture; left to the shadow map (Hair off) %u",
					ch.hairByTint, ch.hairByName, ch.skipHairOff);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Traced = in the TLAS and left out of the shadow map. Rigid = weapons, shields, quivers (one bone: the shape itself).");
					ImGui::Text("Purple in BLAS Coverage = a character surface the ray tracer sees.");
				}
				ImGui::Text("  Skinned %.2f M vertices last frame, %u in the TLAS; refits %u, builds %u (%llu total), %u not ready; %u waiting for upload",
					static_cast<double>(sk.verticesLastFrame) / 1e6, sk.drawsLastFrame, sk.refitsLastFrame, sk.buildsLastFrame,
					static_cast<unsigned long long>(sk.buildsTotal), sk.notReadyLastFrame, sk.pending);
				ImGui::Text("  VRAM: %s (of %s budget), scratch %s, bones %s; CPU %.2f ms (worst %.2f ms)", Megabytes(sk.bytes).c_str(),
					Megabytes(RayTracingRT::Backend::kSkinBudgetBytes).c_str(), Megabytes(sk.scratchBytes).c_str(), Megabytes(sk.boneBytes).c_str(), ch.lastMs, ch.maxMs);
				ImGui::Text("  CPU ms: actors %.2f, reads %.2f (%u lanes, %u bones, %u full scans), captures %.2f, still check %.2f, filter %.2f, draw list %.2f",
					ch.candidatesMs, ch.readsMs, ch.lanes, ch.bonesRead, ch.rescans, ch.captureMs, ch.commitMs, ch.filterMs, characters.LastCollectMs());
				ImGui::Text("  Merged: %u characters (%u parts), %u built, %u refit, %u kept; %u TLAS instances, %u skinning dispatches", sk.groupsLastFrame,
					sk.groupShapesLastFrame, sk.groupBuildsLastFrame, sk.groupRefitsLastFrame, sk.groupKeptLastFrame, sk.instancesLastFrame, sk.dispatchesLastFrame);
				// (U1-1) The deformation versions published with the traced geometry (diagnostic counts only).
				ImGui::Text("  Deformation versions: %u traced geometries, %u not this frame's pose or morph (%u of them without a bound: their receivers are unmatched)",
					sk.versionGeometriesLastFrame, sk.versionStaleLastFrame, sk.versionUnboundLastFrame);
				// (54r F3 / F1) Where the morphs' bounds came from, and the weight term's stand-ins (a held character's part that left it).
				ImGui::Text("  Morphs: %u faces waiting with a bound, %u face reads failed (no bound: no answer there), %u other morphing parts checked (%u unchanged); "
				            "%u weight terms taken as the frame's largest",
					ch.faceBounded, ch.faceReadFailed, ch.morphChecked, ch.morphConfirmed, sk.versionWeightAssumedLastFrame);
				{
					// (U1-3) Pixels without an answer (the receiving surface's entry could not tell their surface: nothing traced there), per frame, by
					// channel: counted in the traces (no answer; the sun and the hair pass also fill in the trace), the D3D11 fills / fall-backs read back
					// a few frames late (RayTracing::NaCounterValues). "?" = not known yet. Filled = from a valid neighbour on the same surface;
					// fallen back = no such neighbour: the channel's answer without ray tracing.
					auto num = [](std::int64_t a_v) { return a_v >= 0 ? std::to_string(a_v) : std::string("?"); };
					const auto& na = NaCounterValues();
					const DenoiserMode sunRoute = EffectiveDenoiser();
					const bool sunExternal = sunRoute == DenoiserMode::DLSSRR || sunRoute == DenoiserMode::Sigma;
					const bool reblur = globals::features::screenSpaceRayTracing.ReblurSelected();
					ImGui::Text("  No answer, pixels per frame: sun %s (filled %s, fallen back %s; filled into %s %s), point lights %s (filled %s, fallen back %s;",
						num(rt.sunNoAnswerPerFrame).c_str(), num(rt.sunFilledPerFrame).c_str(), num(rt.sunFallbackPerFrame).c_str(),
						sunRoute == DenoiserMode::Sigma ? "SIGMA" : "DLSS RR", sunExternal ? num(rt.sunFilledPerFrame).c_str() : "0", num(rt.pointNoAnswerPerFrame).c_str(),
						num(na[0]).c_str(), num(na[1]).c_str());
					ImGui::Text("    remainder filled %s, fallen back %s), hair-pass skin %s (filled %s, of them lamp fields fallen back %s; fallen back %s), RTAO %s (filled %s, fallen back %s),",
						num(na[6]).c_str(), num(na[7]).c_str(), num(rt.hairNoAnswerPerFrame).c_str(), num(rt.hairFilledPerFrame).c_str(), num(rt.hairLampFallbackPerFrame).c_str(),
						num(rt.hairFallbackPerFrame).c_str(), num(rt.aoNoAnswerPerFrame).c_str(), num(na[2]).c_str(), num(na[3]).c_str());
					ImGui::Text("    reflections %s (filled %s, fallen back %s; filled into REBLUR %s)", num(rt.reflectNoAnswerPerFrame).c_str(), num(na[4]).c_str(),
						num(na[5]).c_str(), reblur ? num(na[4]).c_str() : "0");
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("No answer: a character pixel whose traced surface the receiving-surface entry could not tell (missed, ambiguous, stale pose).");
						ImGui::Text("Nothing is traced there. Filled: taken from a valid neighbour on the same surface (same marks, same depth plane).");
						ImGui::Text("Fallen back: no such neighbour; the channel's answer without ray tracing (shadow map, SSGI AO, screen reflections).");
						ImGui::Text("Reflections: filled / fallen back count only the pixels that need a ray-traced reflection (not those the screen reflection answers");
						ImGui::Text("  or out of its roughness range), so there no answer >= filled + fallen back. Hair-pass skin: a filled receiver keeps its lamp fields empty (another pixel's lamps),");
						ImGui::Text("  so its lamps take Lighting's own path: counted as lamp fields fallen back.");
						ImGui::Text("Filled into SIGMA / DLSS RR / REBLUR: filled values those denoisers accumulate (their own history).");
						ImGui::Text("The reflections count only pixels whose screen-space reflection needed the ray-traced one.");
					}
				}
				{
					// (U2-3) The ray segment's counters (RayOriginTable.hlsli RaySegmentOf: the one start, direction and interval of every visibility ray
					// of the new rules), per frame, by pass; "?" = not known yet (the pass did not run, or the arm with New Rules: Ray Start / Character
					// Table off). Expected 0 for the first two and the hits behind the light.
					auto num = [](std::int64_t a_v) { return a_v >= 0 ? std::to_string(a_v) : std::string("?"); };
					static const char* const kPass[RayTracingRT::Stats::kSegPasses] = { "sun", "point lights", "hair pass", "RTAO", "reflections", "fog (per read-back)" };
					constexpr std::size_t kN = RayTracingRT::Stats::kSegCounters;
					std::array<std::int64_t, kN> total{ -1, -1, -1, -1, -1 };  // the passes known
					for (const auto& s : rt.segPerFrame)
						for (std::size_t i = 0; i < kN; ++i)
							if (s[i] >= 0)
								total[i] = std::max<std::int64_t>(total[i], 0) + s[i];
					ImGui::Text("  Ray segments, per frame: receiving-triangle hits %s (opaque characters: %s staying outside, %s going through), hits behind the light %s, empty intervals %s",
						num(total[0]).c_str(), num(total[1]).c_str(), num(total[2]).c_str(), num(total[3]).c_str(), num(total[4]).c_str());
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("Every visibility ray of the new rules starts on its receiving surface, moved off by the surface's floating-point error bound");
						ImGui::Text("only (opaque characters: always to the side you see); its direction and length are recomputed from that start (to the light's point, less the lamp's clearance).");
						ImGui::Text("Receiving-triangle hits: candidates on the receiving triangle itself, counted before any filter drops them. First number (world,");
						ImGui::Text("  hair, lace: the ray starts on the side it goes to): expected 0. Opaque characters: a ray staying on the seen side never meets its");
						ImGui::Text("  own triangle (expected 0); a ray to a light behind the surface goes through it right after the start (left out by its identity; no expected value).");
						ImGui::Text("Hits behind the light: a blocker at or past the light's point (expected 0). Empty intervals: no ray (inside the lamp's clearance: lit).");
						ImGui::Text("Per pass: receiving-triangle hits / characters staying outside / characters going through, behind the light, empty intervals.");
						for (std::size_t p = 0; p < RayTracingRT::Stats::kSegPasses; ++p)
							ImGui::Text("  %s: %s / %s / %s, %s, %s", kPass[p], num(rt.segPerFrame[p][0]).c_str(), num(rt.segPerFrame[p][1]).c_str(),
								num(rt.segPerFrame[p][2]).c_str(), num(rt.segPerFrame[p][3]).c_str(), num(rt.segPerFrame[p][4]).c_str());
					}
				}
				ImGui::Text("  Left to the shadow map: physics off %u, alpha off %u, alpha failed %u, shader %u, type %u, no CPU data %u, bad data %u,",
					ch.skipPhysicsOff, ch.skipAlphaOff, ch.skipAlphaFailed, ch.skipShader, ch.skipGeometryType, ch.skipNoCpuData, ch.skipBadData);
				ImGui::Text("    placement %u, budget/size %u (VRAM %llu), shape cap %u; bone indices: partition list %u, skin-wide %u; faces (morphs at capture) %u",
					ch.skipPlacement, ch.skipBackend, static_cast<unsigned long long>(sk.overBudget), ch.skipShapeCap, ch.paletteMode, ch.globalMode,
					ch.dynamicShapes);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Each distinct shape is counted once. Placement: its skinned vertices did not fit the game's own bounds (details in the log).");
					ImGui::Text("Shader: decals, effect shaders, alpha-blended only, does not cast shadows. Changes (equip, dismember) so far: %u.", ch.retiredShapes);
				ImGui::Text("  Of those re-captured because their shape changed (Refresh Changed Character Shapes, 49m): %u.", ch.refreshedShapes);
				// (53k) The churn counters (F7 rt_ch_refresh_face / body / sig, rt_ch_change_group_builds).
				ImGui::Text("  (53k) Refreshes: face %u, body %u, identity %u; updated in place %u, material kept %u; rest re-uploads %llu, retiring parts", ch.refreshFace,
					ch.refreshBody, ch.refreshSig, ch.refreshInPlace, ch.refreshKeptMaterial, static_cast<unsigned long long>(sk.restUploadsTotal));
				ImGui::Text("    left out of a merged rebuild (last frame) %u, merged builds for changed parts (last frame) %u, attribute ranges kept %llu.",
					sk.supersededLastFrame, sk.groupChangeBuildsLastFrame, static_cast<unsigned long long>(sk.attrInheritedTotal));
				}
				// (53p) Per Shape: every part of the tracked characters, traced or not and why (the shapes behind "Characters: RT vs Screen").
				if (ImGui::TreeNodeEx("Per Shape")) {
					characters.CompleteRecords();  // (S1.1 review SF1) the data class column
					const auto shapeLines = characters.ShapeReport(backend);
					if (ImGui::Button("Log Once")) {
						logger::info("[RayTracing] (53p) Characters per shape ({} lines):", shapeLines.size());
						for (const auto& line : shapeLines)
							logger::info("[RayTracing]   {}", line);
					}
					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::Text("Writes the list below into CommunityShaders.log once.");
						ImGui::Text("TRACED = in the ray-traced scene. waiting = captured, not traced yet. NOT TRACED = left out (the reason as judged when");
						ImGui::Text("  the part was first seen; it keeps its shadow-map shadow). Merged = in the character's one BLAS. Hair is listed but is");
						ImGui::Text("  drawn after the debug views: judge it by this list, not by the colours.");
					}
					for (const auto& line : shapeLines)
						ImGui::TextUnformatted(line.c_str());
					ImGui::TreePop();
				}
			}
			ImGui::Text("BLAS: %u built (%.2f M triangles), %u queued, %u instances, %llu builds total", rt.blasCount,
				static_cast<double>(rt.blasTriangles) / 1e6, rt.blasQueued, rt.instancesLastFrame, static_cast<unsigned long long>(rt.buildsTotal));
			ImGui::Text("VRAM: BLAS %s, scratch %s, TLAS %s, uploads %s, textures %s", Megabytes(rt.blasBytes).c_str(), Megabytes(rt.scratchBytes).c_str(),
				Megabytes(rt.tlasBytes).c_str(), Megabytes(rt.uploadBytes).c_str(), Megabytes(rt.sharedTextureBytes + d3d11Bytes).c_str());
			if (rt.compactedSavedBytes)
				ImGui::Text("  Compaction saved %s so far", Megabytes(rt.compactedSavedBytes).c_str());
			{
				// Last samples per pass (the GPU timers run while the overlay table or an F7 trace is on).
				auto* timers = Util::GpuPassTimers::GetSingleton();
				auto ms = [&](Util::GpuBucket a_bucket) { return std::max(timers->LastSampleMs(a_bucket), 0.0f); };
				// (54o, unification audit) "-" on frames that did not trace (F7 writes -1 there); the readback would be a stale value.
				const auto rtMs = [this](float a_ms) { return activeThisFrame ? std::format("{:.2f}", std::max(a_ms, 0.0f)) : std::string("-"); };
				ImGui::Text("GPU last frame: builds/skinning/TLAS %s, trace %s; denoiser tiles %.2f, filter %.2f, SIGMA %.2f; combine %.2f; game queue waiting %.2f ms",
					rtMs(rt.lastPrepGpuMs).c_str(), rtMs(rt.lastTraceGpuMs).c_str(), ms(Util::GpuBucket::RayTracingDenoise), ms(Util::GpuBucket::RayTracingDenoiseFilter),
					ms(Util::GpuBucket::RayTracingSigma), ms(Util::GpuBucket::RayTracingCombine), ms(Util::GpuBucket::RayTracingSync));
			}
			{
				// Where the CPU goes (average / worst since reset); every frame of it is in the F7 trace (rt_* columns).
				const auto& a = cpuSmoothed;
				const auto& w = cpuWorst;
				ImGui::Text("  avg / worst ms: scene %.2f / %.1f, characters %.2f / %.1f, instances %.2f / %.1f, missed casters %.2f / %.1f", a.scene, w.scene,
					a.characters, w.characters, a.instances, w.instances, a.missed, w.missed);
				ImGui::Text("  D3D12 record + submit %.2f / %.1f, D3D11 passes %.2f / %.1f, end of frame %.2f / %.1f; engine objects waiting to be dropped %u",
					a.execute, w.execute, a.d3d11, w.d3d11, a.endFrame, w.endFrame, scene.GetFrameTimes().releasePending);
			}
			ImGui::Text("Shadow map: %u casters handed to RT, %u draws left out last frame%s", RayTracingCasterFilter::RegisteredCount(),
				RayTracingCasterFilter::SkippedLastFrame(), filterLatched ? "" : " (not active)");
			// (47z) Keep Buildings in the Game's Sun Shadow Map: (48o) its "Kept for see-through surfaces" line is in Developer.
			ImGui::Text("TLAS: %u cell chunks, %u doors/activators, %u items, %u trees, %u alpha-tested, %u character parts (%u not built yet)",
				check.written[RayTracingRT::kCategoryCell], check.written[RayTracingRT::kCategoryMovable], check.written[RayTracingRT::kCategoryItem],
				check.written[RayTracingRT::kCategoryTree], check.written[RayTracingRT::kCategoryAlpha], check.written[RayTracingRT::kCategoryCharacter], notBuilt);
			{
				// Missed casters by reason (this area).
				std::string reasons;
				for (int r = 0; r < static_cast<int>(RayTracingScene::MissReason::Count); ++r) {
					if (sc.missedByReason[r])
						reasons += std::format("{}{} {}", reasons.empty() ? "" : ", ", RayTracingScene::kMissReasonNames[r], sc.missedByReason[r]);
				}
				if (!reasons.empty())
					ImGui::TextWrapped("  By reason: %s", reasons.c_str());
			}
			if (rt.skippedFramesBusy || latchedWithoutTrace)
				ImGui::Text("Frames without a trace (D3D12 busy): %u, of which with casters left out of the shadow map: %u (should be 0)",
					rt.skippedFramesBusy, latchedWithoutTrace);
			// (50f) Point-light drop-outs: frames traced without the characters (Early Prep), the D3D11 steps that left before binding the
			// result, short gaps between denoised frames, and the newest per-frame counts (also F7 rt_pl_*).
			ImGui::Text("Traced without characters (Early Prep mismatch): %u; point lights left early: FinishFrame %u, denoiser %u; short gaps %u",
				rt.earlySkinMismatchFrames, finishFrameEarlyOuts, finishPointEarlyOuts, pointShortDrops);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("All should stay 0 (short gaps: 1 - 3 frames without the point-light result between two frames that had it; each is");
				ImGui::Text("described in the log with its reason, at most one line every 2 s).");
			}
			if (pointCleanStatsFrame != 0) {
				ImGui::Text("Point lights, newest read-back: %u pixels with a traced light, moving-pixel test on %u, moving %u (%.1f %%), uncovered %u", pointCleanStats[0],
					pointCleanStats[1], pointCleanStats[2],
					pointCleanStats[1] ? 100.0 * static_cast<double>(pointCleanStats[2]) / static_cast<double>(pointCleanStats[1]) : 0.0, pointCleanStats[3]);
				if (auto _tt = Util::HoverTooltipWrapper())  // (50g)
					ImGui::Text("Uncovered: background a moving character has just uncovered (Penumbra v2: Precise Surface Match; not counted as moving).");
			}
			if (ImGui::TreeNodeEx("Skipped objects")) {
				ImGui::Text("Characters %u, markers/other %u, disabled/no 3D %u, tree-animated parts of static objects %u",
					skip.actors, skip.markers, skip.disabled, skip.foliage);
				ImGui::Text("Shapes: hidden %u, alpha-tested %u, alpha-blended %u, decals %u, skinned %u, no shadow %u",
					skip.hidden, skip.alphaTested, skip.alphaBlended, skip.decals, skip.skinned, skip.noShadow);
				ImGui::Text("Shapes: not Lighting shader %u, other geometry types %u, no CPU vertex copy %u, bad data %u",
					skip.notLighting, skip.otherGeometry, skip.noCpuData, skip.badData);
				ImGui::Text("Shapes: camera-facing billboards %u, refraction (heat haze) %u, switched-off children %u; alpha-tested taken as opaque %u",
					skip.billboard, skip.refraction, skip.switchedOff, skip.cutoutAsOpaque);
				ImGui::Text("Statics with a Havok-driven part (hinged signs) traced as moving objects: %u", skip.physicsParts);
				ImGui::Text("Alpha-tested traced with their cut-out %u, alpha-tested that could not be (small, no texture / texcoords, test) %u",
					skip.alphaAnyHit, skip.alphaUnusable);
				ImGui::Text("Alpha-blended traced as cut-outs (fully opaque material, Cut-outs on) %u", skip.alphaBlendedTraced);  // (47h)
				ImGui::Text("Placement check: %u shapes checked, %u fixed (other vertex format), %u left out (wrong place), %u without bound",
					sc.placementChecked, sc.placementFixed, sc.placementRejected, sc.placementUnchecked);
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::Text("Each captured shape must fit inside the bound sphere the game computed for it. Details of the first misfits are in the log.");
				ImGui::TreePop();
			}
			ImGui::TreePop();
		}
		ImGui::TreePop();
	}
}

// (S3.1a C3, tools\screfrender\s31-definitions.md S31.2) Diagnostics > Visibility Status: per receiver class (ReceiverClasses.h), the lights it
// leaves unanswered this frame, where the count comes from, and whether it runs (and why not). "Now visible, not changed": nothing here
// changes a picture.
void RayTracing::DrawVisibilityStatus()
{
	namespace Rc = RayTracingReceivers;
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Each kind of receiver (prepass pixels, hair and eyes, water, fog, reflection hits) gets its light visibility from a chain of");
		ImGui::Text("  ray-traced answers. Where none of them answers, the light shines unshadowed or falls back to another estimate (the game's");
		ImGui::Text("  shadow map, contact shadows). These counts show how often that happens this frame. They change nothing on screen.");
		ImGui::Text("  F7 columns: vis_unanswered_lights, vis_overcap_characters; with Count Unanswered Lights: vis_unanswered_prepass, _water, _hair, _reflect.");
	}
	const bool counted = activeThisFrame && pointThisFrame && visCountedThisFrame;
	{
		const auto& row = Rc::Of(Rc::Class::kPrepassPoints);
		if (counted)
			ImGui::TextWrapped("%.*s: running: %lld lit lights got no source this frame (%lld of them answered by the game's shadow map). "
							   "Unanswered today: %.*s.",
				static_cast<int>(row.name.size()), row.name.data(), static_cast<long long>(visUnansweredLights), static_cast<long long>(visUnansweredNative),
				static_cast<int>(row.unanswered.size()), row.unanswered.data());
		else
			ImGui::TextWrapped("%.*s: not running (%s).", static_cast<int>(row.name.size()), row.name.data(),
				!activeThisFrame ? "Ray Tracing is not running" : "point lights are not ray traced this frame");
	}
	{
		const auto& ch = characters.GetStats();
		if (activeThisFrame && settings.Characters)
			ImGui::TextWrapped("Characters left out of the ray-traced scene by the %u-character cap: running: %u (of %u in range).", RayTracingCharacters::kMaxActors,
				ch.inRange > RayTracingCharacters::kMaxActors ? ch.inRange - RayTracingCharacters::kMaxActors : 0u, ch.inRange);
		else
			ImGui::TextWrapped("Characters left out by the cap: not running (%s).", !activeThisFrame ? "Ray Tracing is not running" : "characters are not ray traced");
	}
	// (S3.1a C5) The count variants' per-frame counts (Diagnostics > Count Unanswered Lights), per class with an in-game count.
	const auto& bs = backend.GetStats();
	const auto& up = bs.unansweredPoint;
	const auto& ur = bs.unansweredReflect;
	auto gpuCount = [&](Rc::Class a_class) -> std::string {
		if (!countUnanswered)
			return "in-game count off (Count Unanswered Lights)";
		switch (a_class) {
		case Rc::Class::kPrepassPoints:
			return up[0] < 0 ? "in-game count: not run this frame" :
			                   std::format("in-game count: {} (pixels no source reaches {}, light-pixel pairs without a slot ray {}, pixels without a remainder sample {})",
								   up[0] + up[1] + up[2], up[0], up[1], up[2]);
		case Rc::Class::kWater:
			return up[3] < 0 ? "in-game count: not run this frame" : std::format("in-game count: {} (light-pixel pairs not traced from the water {}, water pixels not traced {})", up[3] + up[4], up[3], up[4]);
		case Rc::Class::kForward:
			return up[5] < 0 ? "in-game count: not run this frame" : std::format("in-game count (a proxy): {} hair or skin pixels with an unanswered light ({} unanswered fields)", up[5], up[6]);
		case Rc::Class::kReflectHit:
			return !bs.reflectTracedLastFrame || ur[0] < 0 ? "in-game count: not run this frame (needs reflections traced this frame and Capture Materials)" :  // (S3.1a-fix SF3)
			                   std::format("in-game count: {} (lamps in range without a ray {}, hits whose sun was not tested {})", ur[0] + ur[1], ur[0], ur[1]);
		default:
			return "counted offline only (tools: the cover build)";
		}
	};
	for (const auto& row : Rc::kClasses) {
		const std::string source = row.f7Column.empty() ? std::string("counted offline only (tools: the cover build)") : gpuCount(row.id);
		ImGui::TextDisabled("%.*s: %s. Unanswered today: %.*s.", static_cast<int>(row.name.size()), row.name.data(), source.c_str(), static_cast<int>(row.unanswered.size()),
			row.unanswered.data());
	}
	// (S3.1a, spec-s31 §10 Q14) The selection that feeds these counts: the same line as under Light Registry Mirror Check (whether the
	// frozen pre-S3.1a selection still runs beside it, and why it stopped). TEMPORARY with the mirror.
	ImGui::TextWrapped("Point-light selection check (Light Registry Mirror Check): %s", RayTracingSelectorMirror::Status().c_str());
	// (S4, spec-s4 2.9) The visibility contract: which arm Lighting runs, or why the new one has no records.
	{
		std::string vc;
		// (S4 review S3) The same predicate as ShaderCache (ContractInBuild); New saved but not in the build names its reason.
		if (!VisibilityContractCompiled())
			vc = settings.VisibilityRules == 1u ? "running, old arm (New is saved: takes effect after a restart)" : "running, old arm (Visibility Rules was Old at launch)";
		else if (!globals::features::lightLimitFix.loaded)
			vc = "running, old arm: New is not in the build because Light Limit Fix is not loaded (the contract needs it)";
		else if (ContractFault())
			vc = std::format("NOT RUNNING, old arm: {} (falls back for this session)", vcFault);
		else if (!activeThisFrame)
			vc = std::format("running: new arm, no records (Ray Tracing {})", RtWanted() ? "is not running this frame" : "off");
		else if (globals::state && vcRecordsFrame != UINT32_MAX && globals::state->frameCount - vcRecordsFrame <= 1u)
			vc = vcStatus;
		else
			vc = "running: new arm, no hair layer this frame (nothing to translate; every answer comes from the screen as with Old)";
		ImGui::TextWrapped("Visibility Contract: %s", vc.c_str());
	}
}
