// (53ae) R1: moved verbatim from RayTracing.cpp (no logic change); member definitions of class RayTracing.

#include "Features/RayTracing.h"
#include <bit>  // (53k) std::bit_ceil

#include "Deferred.h"
#include "Features/RayTracing/CasterFilter.h"
#include "Features/RayTracing/Wind.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ExponentialHeightFog.h"  // (49b) Particles Use RT Shadows needs its volumetric fog grid
#include "Features/GrassOptimizations.h"  // (49c) the loading-screen thread's grass uploads, the grass staging probe
#include "Features/LightLimitFix.h"  // (48g) the hit shading reads its light list
#include "Features/InteriorSun.h"    // (53h) Interior Sun cells: the reflection hits' sun ray
#include "Features/InverseSquareLighting.h"  // (53h) Brightness Fix: Lighting's attenuation follows whether ISL is loaded
#include "Features/IBL.h"           // (53o) Shading Matches Screen: Ambient as on Screen (its SH probes)
#include "Features/CloudShadows.h"  // (53o) Shading Matches Screen: Cloud Shadows
#include "Features/DynamicSnow.h"     // (53p) Shading Matches Screen: Snow
#include "Features/WetnessEffects.h"  // (53p) Shading Matches Screen: Wet Banks
#include "Features/WindowLight.h"   // (53o) Shading Matches Screen: Window Light Glass
#include "Features/Skylighting.h"    // (48g) and its probes
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpacePointLightShadows.h"
#include "Features/RenderDoc.h"  // (53m) RenderDoc: Keep Ray Tracing
#include "Features/ScreenSpaceRayTracing.h"
#include "Features/ScreenSpaceShadows.h"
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
#include "Utils/WaterReflections.h"
#include "Features/RayTracing/Internal.h"
#include "Features/RayTracing/MenuCommon.h"

void RayTracing::DrawReflectionsPage()
{
	// (48i) Was the "Reflections (experimental)" section of the main page (48a-48h). Same values, same behaviour; the top holds the switch,
	// the Quality preset and the brightness calibration, Advanced what the presets set, Diagnostics the fixes kept for A/B, the debug view
	// and the detailed status.
	ImGui::PushID("rtReflectPage");
	DrawMasterHeader();
	settings.ReflectionsMode = std::clamp(settings.ReflectionsMode, 0, 4);  // (53p) + Mirrors
	settings.ReflectionsQuality = std::clamp(settings.ReflectionsQuality, 0, kReflectionCustom);
	settings.ReflectionsOffscreenColor = std::clamp(settings.ReflectionsOffscreenColor, 0, 1);
	settings.ReflectionsRoughStart = std::clamp(settings.ReflectionsRoughStart, 0.0f, 0.95f);
	settings.ReflectionsRoughEnd = std::clamp(settings.ReflectionsRoughEnd, 0.05f, 1.0f);
	settings.ReflectionsOffscreenBrightness = std::clamp(settings.ReflectionsOffscreenBrightness, 0.25f, 4.0f);
	settings.ReflectionsRoughLimit = std::clamp(settings.ReflectionsRoughLimit, 0.2f, 1.0f);  // (53k)
	settings.ReflectionsMaxDistance = std::clamp(settings.ReflectionsMaxDistance, 500.0f, 16384.0f);
	settings.ReflectionsWaterMaxDistance = std::clamp(settings.ReflectionsWaterMaxDistance, 1000.0f, 32768.0f);
	if (ImGui::TreeNodeEx("Reflections", ImGuiTreeNodeFlags_DefaultOpen)) {
		// (53f) Off / Gap Fill. Trace Only (the same rays, nothing in the picture) is under Diagnostics. (53k) + Water Only.
		{
			const char* preview = settings.ReflectionsMode == 0 ? "Off" :
			                      (settings.ReflectionsMode == 2 ? "Gap Fill" : (settings.ReflectionsMode == 3 ? "Water Only" : (settings.ReflectionsMode == 4 ? "Mirrors" : "Trace Only (see Diagnostics)")));
			if (ImGui::BeginCombo("RT Reflections", preview)) {
				if (ImGui::Selectable("Off", settings.ReflectionsMode == 0))
					settings.ReflectionsMode = 0;
				if (ImGui::Selectable("Water Only", settings.ReflectionsMode == 3))
					settings.ReflectionsMode = 3;
				if (ImGui::Selectable("Mirrors", settings.ReflectionsMode == 4))  // (53p)
					settings.ReflectionsMode = 4;
				if (ImGui::Selectable("Gap Fill (comparison)", settings.ReflectionsMode == 2))
					settings.ReflectionsMode = 2;
				ImGui::EndCombo();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Ray-traced reflections fill what the screen cannot show.");
				ImGui::Text("  Gap Fill (default): water - rivers and lakes reflect banks, trees and buildings above the screen edge or behind");
				ImGui::Text("  something, with the same fog as on screen (the first step of the water's reflection chain); land - where Screen Space");
				ImGui::Text("  Ray Tracing's reflections find nothing and the cubemap would be shown (eaves, indoors, wet stone, polished floors), a");
				ImGui::Text("  reflection ray says what is really there. Land needs Screen Space Ray Tracing > Enable Specular with its Dynamic");
				ImGui::Text("  Cubemaps fallback; without it only the water uses rays.");
				ImGui::Text("  Water Only (53k): just the water part. No land rays, no land smoothing (its textures are released), and the land's");
				ImGui::Text("  Screen Space Ray Tracing pass never waits for the ray-tracing queue. Land reflections show the cubemap where the screen");
				ImGui::Text("  finds nothing (as with Off).");
				ImGui::Text("  Mirrors (53p): the water as Water Only, plus smooth land (polished floors, wet stone, metal): below RT Mirror Start the");
				ImGui::Text("  ray-traced mirror owns the reflection (screen colour where the reflected point is visible, else the remembered screen");
				ImGui::Text("  colour, else its own shading), fading to Screen Space Ray Tracing + cubemap up to RT Mirror End; rougher surfaces get no");
				ImGui::Text("  rays at all. Gap Fill stays in the list as a comparison until the menu cleanup.");
				ImGui::Text("Off: exactly as 53e (no terrain in the scene, no textures, no rays).");
				ImGui::Text("Trace Only (the same rays, results only in the debug views and F7) is under Diagnostics.");
			}
		}
		// (53p) Mirrors: the two ramp sliders and the comparison switch.
		if (settings.ReflectionsMode == 4) {
			ImGui::SliderFloat("RT Mirror Start", &settings.ReflectionsMirrorStart, 0.0f, 0.6f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Surfaces smoother than this (roughness, 0 = a perfect mirror) are reflected by ray tracing alone (default 0.12).");
			}
			ImGui::SliderFloat("RT Mirror End", &settings.ReflectionsMirrorEnd, 0.02f, 0.8f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Between Start and End the ray-traced reflection fades smoothly into Screen Space Ray Tracing + cubemap (default 0.22).");
				ImGui::Text("  Rougher than End: no rays at all. End is kept at least 0.02 above Start (never a hard cut).");
			}
			ImGui::Checkbox("Smooth Surfaces: Screen First (old)", &settings.ReflectionsMirrorScreenFirst);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Off (default): on smooth surfaces the ray-traced mirror owns the reflection; its colour is the screen's where the");
				ImGui::Text("  reflected point is visible on screen (one-sided hiding test), else the colour remembered from the screen, else its own shading.");
				ImGui::Text("On: a comparison - the old order (the screen tracer first, rays only where it found nothing), with the same Start / End.");
			}
		}
		// (53f) What the rays do (each switch on its own; changes apply on the next frame).
		ImGui::BeginDisabled(settings.ReflectionsMode == 0);
		ImGui::Checkbox("Water", &settings.ReflectionsWater);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): rivers and lakes get one exact mirror ray per pixel (no noise, no denoiser), the first step of the water's");
			ImGui::Text("  reflection chain (F11 > Water > Water Effects > Water Reflections). Banks, trees and buildings above the screen edge or behind");
			ImGui::Text("  something appear in the water, fogged as on screen. Where the ray finds sky, the chain's later steps answer as before.");
			ImGui::Text("  Needs the Water Reflection Chain and Dynamic Cubemaps > Enable Screen Space Reflections.");
		}
		ImGui::Indent();
		ImGui::BeginDisabled(!settings.ReflectionsWater);
		ImGui::Checkbox("Screen First", &settings.ReflectionsScreenFirst);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Off (default): the ray-traced hit comes first (correct hiding, objects off screen); the screen tracer only fills what it leaves.");
			ImGui::Text("On: the screen tracer comes first (keeps grass and distant LOD it can see on screen); rays fill what it misses.");
		}
		ImGui::Checkbox("Water: Half Resolution", &settings.ReflectionsWaterHalf);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Off (default): one ray for every pixel the water's reflection image has.");
			ImGui::Text("On: one ray per 2x2 of those pixels (about a third of the water cost); reflections a little softer at edges.");
		}
		// (53j)
		ImGui::Checkbox("Water: Fill Newly Uncovered Water", &settings.ReflectionsWaterFill);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): water that a walking person (or the screen edge while turning) uncovered this frame gets its ray right away.");
			ImGui::Text("  The rays start from last frame's water surface; where a character stood on it last frame there was none, so those");
			ImGui::Text("  pixels fell back to the screen tracer and the cubemap and left a band (a trail) behind the person. Now the nearest water");
			ImGui::Text("  up to 32 pixels away gives the height. Whether there is water there is still decided by this frame's picture.");
			ImGui::Text("Off: as in 53i (for comparing).");
		}
		// (53p)
		ImGui::Checkbox("Water: One Clean Path", &settings.ReflectionsWaterClean);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): the water's mirror ray alone decides what is reflected. Where it hits something, the colour is the screen's if");
			ImGui::Text("  that point is visible on screen (strict test), else the colour Dynamic Cubemaps remembered at that very point, else the hit's");
			ImGui::Text("  own shading; where it hits nothing, the game's own reflection cube (far LOD and sky). The screen tracer, the cubemap march and");
			ImGui::Text("  the parallax cube choice do not run for water; strength by Fresnel only. Screen First and Strict On-screen Test are then");
			ImGui::Text("  ignored (always strict). Off: the 53o chain (for comparing). Water Reflection Source (F11 > Water > Water Effects > Water");
			ImGui::Text("  Reflections > Diagnostics) shows the source per pixel, with sub-views for the hit type and distance.");
		}
		ImGui::Checkbox("Water: Strict On-screen Test", &settings.ReflectionsWaterStrict);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): a ray-traced hit takes its colour from the screen only where the screen really shows that point. Before,");
			ImGui::Text("  a hit hidden behind something on screen (a person, a bridge deck, your own body) took that thing's colour if it was");
			ImGui::Text("  within about 16 units + 3 % of the distance (ghost copies of people in the water). Now anything in front of the hit");
			ImGui::Text("  by more than 4 units + 0.5 % counts as hiding it: the hit's own material colour is used (or nothing). The water");
			ImGui::Text("  pass also uses exactly the ray's own direction now.");
			ImGui::Text("  Shares: F11 > Water > Water Effects > Settings > Water Reflections > Diagnostics, with the debug view on.");
			ImGui::Text("Off: as in 53i (for comparing).");
		}
		ImGui::EndDisabled();
		ImGui::Unindent();
		ImGui::Checkbox("Characters in Reflections", &settings.ReflectionsCharacters);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("On (default): people and creatures appear in ray-traced reflections. Off: rays pass through them (a little cheaper).");
		ImGui::Checkbox("Leaves See-through", &settings.ReflectionsLeavesSeeThrough);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): leaves and other cut-outs are tested against their texture, so reflections show the gaps between leaves.");
			ImGui::Text("Off: cut-outs count as solid (cheaper; tree crowns look like solid blobs in reflections).");
		}
		ImGui::Checkbox("Show Yourself (first person)", &settings.ReflectionsShowYourself);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Off (default): in first person your own body is left out of ray-traced reflections (it is not drawn on screen either).");
			ImGui::Text("On: it is reflected in water and floors. Third person: always reflected.");
		}
		ImGui::Checkbox("Band Resolve", &settings.ReflectionsBandResolve);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Land only. On (default): semi-rough surfaces (satin, worn stone) trace every second or fourth pixel and every pixel there");
			ImGui::Text("  takes this frame's rays of its neighbours on the same surface (by depth, normal and roughness). Cheaper and calmer.");
			ImGui::Text("Off: every such pixel traces its own ray (more rays, more grain); for comparing. Mirror-like surfaces always trace every pixel.");
		}
		// (53k)
		ImGui::Indent();
		ImGui::BeginDisabled(!settings.ReflectionsBandResolve);
		ImGui::Checkbox("Band Resolve: Spread Phases", &settings.ReflectionsSpreadPhases);
		ImGui::EndDisabled();
		ImGui::Unindent();
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Off (default; 53k, for A/B): on the roughest surfaces that trace one pixel of every 2x2, the corner order repeats every 8");
			ImGui::Text("  frames in a scattered order (diagonal corners in turn) instead of the 4-frame raster order. Offline about 1 %% more grain on");
			ImGui::Text("  plain scenes, none on bright lights; try it if you see a steady 4-frame shimmer or 4-frame stutter. Off: as 53j.");
		}
		ImGui::Checkbox("Trace Only Where the Screen Missed", &settings.ReflectionsTraceMissed);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Land only. On (default, 53k): a surface gets reflection rays only where the screen's own reflection (Screen Space Ray");
			ImGui::Text("  Tracing) found nothing reliable there last frame (and 2 pixels around it). Elsewhere the ray result was never used, so");
			ImGui::Text("  most rays are saved. A spot that just came into view keeps the cubemap for one frame; after a camera cut or a");
			ImGui::Text("  resolution change every candidate pixel traces for that frame. Off: as 53j (every candidate pixel traces).");
		}
		ImGui::Checkbox("Lights Only on Smooth Surfaces", &settings.ReflectionsLampsSmoothOnly);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default, 53k): lights (candles, torches, fireplaces, window light, spells) shine on off-screen reflected surfaces");
			ImGui::Text("  (and get their shadow ray) only for reflections on smooth");
			ImGui::Text("  surfaces (roughness below 0.3) and on water. Blurry reflections on rougher surfaces get the sun and the sky light");
			ImGui::Text("  only: slightly darker near lights at night there, much cheaper. Off: as 53j.");
		}
		// (53h) The fixes after the 53f feedback, one switch each (default on; off = exactly 53g for that part).
		ImGui::Checkbox("Brightness Fix", &settings.ReflectionsBrightnessFix);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): off-screen hits are lit the way the game lights the real surface: the sun and lights get Linear Lighting's");
			ImGui::Text("  diffuse multiplier (53f left it out, so reflective floors and wet stone came out about 2.5x too bright), the sun's extra");
			ImGui::Text("  multiplier only outdoors, and light fall-off exactly as the game's lighting. Off: as 53g.");
		}
		ImGui::Checkbox("Automatic Brightness", &settings.ReflectionsAutoBrightness);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): the measured shading / screen ratio (the line below) sets the brightness of off-screen hits by itself");
			ImGui::Text("  (between 0.5x and 2x; only once enough hits are also on screen; back to 1x after 5 s without any; starts at 1x in a new");
			ImGui::Text("  interior or worldspace). Off-screen Hit Brightness becomes a trim on top: leave it at 1.00. Off: the slider alone (53g).");
		}
		ImGui::Checkbox("RT Smoothing", &settings.ReflectionsSmoothing);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Land only. On (default): the rays of semi-rough surfaces are averaged over neighbouring pixels of the same surface (bright");
			ImGui::Text("  rays count less), then over the last frames (about 8 on rough surfaces, held inside what this frame shows, so moving");
			ImGui::Text("  things do not smear). Mirror-like surfaces (roughness below 0.1) use only this frame. No denoiser needed.");
			ImGui::Text("Off: as 53g (Band Resolve inside the ray march, this frame only).");
		}
		ImGui::Checkbox("Firefly Clamp", &settings.ReflectionsFireflyClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("On (default): a single ray much brighter than its neighbours (more than 4x their average; a ray on its own: more than 4x");
			ImGui::Text("  the cubemap there) is brought down to that limit, so lone bright specks stop flickering. Land and water. Off: as 53g.");
		}
		ImGui::Checkbox("Stable Hit Distance for NRD", &settings.ReflectionsStableHitDistance);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Land only; matters only with the SSRT denoiser on REBLUR. On (default): REBLUR gets the smoothed hit distance of the");
			ImGui::Text("  rays, blended in by how much of the pixel they carry, so its blur no longer switches width from frame to frame (it can then");
			ImGui::Text("  remove the remaining specks). Off: as 53g (the ray's own distance where it carries at least half of the pixel).");
		}
		ImGui::EndDisabled();
		ImGui::BeginDisabled(!LandFillMode() || !settings.ReflectionsMaterials);
		ImGui::SliderFloat("Off-screen Hit Brightness", &settings.ReflectionsOffscreenBrightness, 0.25f, 4.0f, "%.2f");
		settings.ReflectionsOffscreenBrightness = std::clamp(settings.ReflectionsOffscreenBrightness, 0.25f, 4.0f);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Default 1.00. Scales the Material colour of off-screen hits. With Automatic Brightness on it is only a trim on top of the");
			ImGui::Text("  automatic value: leave it at 1.00. Reflection Debug View > RT Shading vs Screen (Diagnostics) and the line below show how");
			ImGui::Text("  much brighter (> 1) or darker (< 1) the shading measures where a hit is also on screen. Not part of the presets.");
			ImGui::Text("  Needs Off-screen Hit Color: Material (Advanced).");
		}
		ImGui::EndDisabled();
		// (48h) The stable brightness ratio and the slider value it suggests (only while the off-screen shading runs).
		if (LandFillMode()) {
			const bool shading = settings.ReflectionsMaterials && MaterialsWanted() && ShadeWanted() && !reflectShadeFailed && reflectShadeCS;
			if (!shading) {
				ImGui::TextDisabled("Brightness shading / screen: - (only while Off-screen Hit Color: Material is shading)");
			} else {
				if (shadeRatioSmoothed > 0.0f) {
					const float suggested = std::clamp(1.0f / shadeRatioSmoothed, 0.25f, 4.0f);
					if (settings.ReflectionsAutoBrightness)
						ImGui::Text("Brightness shading / screen (2 s average): %.2f (%.0f px per frame); automatic brightness x%.2f (in use: x%.2f)",
							shadeRatioSmoothed, shadeSmoothPixels, autoBrightness, OffscreenBrightness());
					else
						ImGui::Text("Brightness shading / screen (2 s average): %.2f (%.0f px per frame) -> set Off-screen Hit Brightness to about %.2f",
							shadeRatioSmoothed, shadeSmoothPixels, suggested);
				} else {
					ImGui::TextDisabled("Brightness shading / screen: - (no hit that is also on screen yet)%s",
						settings.ReflectionsAutoBrightness ? std::format("; automatic brightness x{:.2f}", autoBrightness).c_str() : "");
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Where a ray's hit is also visible on screen, how bright the shading is against the screen there (1.00 = equal), as a");
					ImGui::Text("  typical value (geometric mean of the per-pixel ratios, each limited to 16x either way) averaged over about 2 seconds,");
					ImGui::Text("  so single bright spots no longer make it jump. Measured before Off-screen Hit Brightness and the automatic factor:");
					ImGui::Text("  with Brightness Fix on it should read about 1. Automatic Brightness uses 1 / this ratio (limited to 0.5 - 2).");
					ImGui::Text("  This frame: %s; 48g's old formula (ratio of the means, outlier-prone): %s (%u groups).",
						shadeRatio > 0.0f ? std::format("{:.2f} over {} px", shadeRatio, shadeRatioPixels).c_str() : "-",
						shadeRatioArith >= 0.0f ? std::format("{:.2f}", shadeRatioArith).c_str() : "-", shadeRatioGroups);
				}
			}
		}
		// (53o) The readout by hit class (Gap Fill: land + water records; Water Only: the water records, measured at the water SSR draw).
		if (settings.ReflectionsMode >= 2 && settings.ReflectionsMode <= 4) {
			const bool shading = settings.ReflectionsMaterials && MaterialsWanted() && ShadeWanted() && !reflectShadeFailed && reflectShadeCS;
			if (shading)
				DrawShadeClassReadout();
			else if (settings.ReflectionsMode == 3)
				ImGui::TextDisabled("By hit class: - (only while Off-screen Hit Color: Material is shading)");
		}
		// (48e) Background compiles of the reflection shaders (no first-use freeze).
		if (settings.ReflectionsMode != 0) {
			auto& ssrtFeature = globals::features::screenSpaceRayTracing;
			const bool prepCompiling = aoNormalReflectAsync.GetStatus() == Util::AsyncComputeShader::Status::Compiling;
			const bool fillCompiling = LandFillMode() && ssrtFeature.raymarchSpecularRTAsync.GetStatus() == Util::AsyncComputeShader::Status::Compiling;
			if (prepCompiling || fillCompiling)
				ImGui::TextDisabled("Preparing the reflection shaders in the background (the picture uses the old path until they are ready)...");
			// (53f) Which consumers run.
			if (LandFillMode() && !GapFillConsumer())
				ImGui::TextDisabled("Land: off - needs F11 > Lighting > Screen Space Ray Tracing > Enable Specular (with its Dynamic Cubemaps fallback).");
			else if (LandFillMode())
				ImGui::TextDisabled("Land: on (where Screen Space Ray Tracing's reflections find nothing).");
			{
				const std::string waterState = WaterReflectionsState();
				ImGui::TextDisabled("Water: %s", waterState.empty() ? "on (first step of the water's reflection chain)" : waterState.c_str());
			}
			if (!reflectOffReason.empty())
				RtErrorLine("RT reflections were switched off automatically", reflectOffReason);
			else if (backend.IsReady() && !backend.ReflectAvailable())
				RtErrorLine("RT reflections unavailable", backend.ReflectFault().empty() ? std::string("the GPU driver did not accept their shader") : backend.ReflectFault());
		}

		// Advanced (collapsed): what the presets set. Any change switches the Quality to Custom.
		if (ImGui::TreeNodeEx("Advanced")) {
			ImGui::BeginDisabled(settings.ReflectionsMode == 0);
			{
				int pick = settings.ReflectionsQuality;
				if (ImGui::Combo("Quality##Reflections", &pick, kReflectionQualityNames, IM_ARRAYSIZE(kReflectionQualityNames))) {
					pick = std::clamp(pick, 0, kReflectionCustom);
					if (pick != settings.ReflectionsQuality) {
						if (settings.ReflectionsQuality == kReflectionCustom)
							settings.ReflectionsCustom = CurrentReflectionValues();  // kept for when Custom is picked again
						settings.ReflectionsQuality = pick;
						ApplyReflectionValues(pick == kReflectionCustom ? settings.ReflectionsCustom : kReflectionPresets[pick]);
					}
				}
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Reflections pay off on smooth surfaces (polished floors, calm water, metal, wet stone); the cost grows with how many");
					ImGui::Text("  rougher surfaces also trace, with the material shading, reflected characters and the sun shadow ray.");
					for (const auto& lines : kReflectionPresetTooltips)
						for (const char* line : lines)
							if (line[0] != '\0')
								ImGui::Text("%s", line);
					ImGui::Text("Custom: the values under Advanced (kept when you pick a preset; picking Custom brings them back).");
					ImGui::Text("Changing a value under Advanced switches to Custom. A preset never changes RT Reflections (Off / On), Off-screen Hit");
					ImGui::Text("  Brightness or anything under Diagnostics. Picking one that changes Capture Materials or Characters captures the scene again.");
				}
			}
			ImGui::EndDisabled();
			// (53k) Cheaper / steadier (not part of the presets; each off or at its 53j value = 53j).
			ImGui::BeginDisabled(settings.ReflectionsMode == 0);
			ImGui::SliderFloat("RT Reflection Roughness Limit", &settings.ReflectionsRoughLimit, 0.2f, 1.0f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Land: how rough a surface may be and still get ray-traced reflections (default 0.50, 53j: 0.65). The ray-traced part");
				ImGui::Text("  fades out smoothly from 0.25 below this value up to it (never past Rough Fade Start / End below); rougher surfaces");
				ImGui::Text("  keep the cubemap as without rays. Lower = fewer rays, slightly duller reflections on satin surfaces. 0.65 = as 53j.");
				ImGui::Text("Now in use: fade %.2f - %.2f.", EffectiveRoughStart(), EffectiveRoughEnd());
			}
			ImGui::SliderFloat("RT Reflection Max Distance", &settings.ReflectionsMaxDistance, 500.0f, 8192.0f, "%.0f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Land: a reflection ray that hits nothing within this distance gives no ray-traced answer (default 4000 units, about");
				ImGui::Text("  57 m); the screen or the cubemap answers there, as without rays. 8192 = as 53j.");
			}
			ImGui::SliderFloat("Water: RT Max Distance", &settings.ReflectionsWaterMaxDistance, 1000.0f, 16384.0f, "%.0f units");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Water mirror rays: the same kind of limit for the water (default 16384 units = as 53j: water reflections are unchanged in 53k).");
				ImGui::Text("  Lower it only to compare costs; beyond it the water's later steps answer (the screen, the cubemap with its distant-content fix).");
			}
			ImGui::Checkbox("Keep Materials When Characters Refresh", &settings.ReflectionsKeepMaterials);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default, 53k): when a character's face or body shape is captured again only because its vertices moved (a blink,");
				ImGui::Text("  an expression), the new copy keeps the old one's material and texture coordinates instead of reading, allocating and");
				ImGui::Text("  uploading them again. Off: as 53j.");
			}
			ImGui::Checkbox("Shade Only Used Hits", &settings.ReflectionsSkipScreenHits);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default, 53k): the shading pass leaves out reflection hits that are plainly visible on screen (well inside the");
				ImGui::Text("  screen, the screen shows that very spot, no edge nearby): the land takes those from the screen and never used");
				ImGui::Text("  the shaded colour. Misses were never shaded. For the brightness measurement one pixel in four is still shaded.");
				ImGui::Text("  Land hits only (water reflections stay as in 53j). Off: as 53j.");
			}
			ImGui::Checkbox("Reflections One Frame Late", &settings.ReflectionsOneFrameLate);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Off (default). On (53k, for A/B): the land part uses the previous frame's reflection rays, moved to this frame's pixels,");
				ImGui::Text("  so the screen reflections never wait for the ray-tracing queue. Moving characters and doors show in floor reflections");
				ImGui::Text("  one frame late; after a camera cut or a resolution change it waits as before for that frame. Water always uses this");
				ImGui::Text("  frame's rays (no ghosting on mirrors and water). Costs about 16 bytes per render pixel while on.");
				if (settings.ReflectionsOneFrameLate)
					ImGui::Text("Frames using it: %u, waited instead: %u.", lateUsedFrames, lateFallbackFrames);
			}
			ImGui::Checkbox("Attribute Buffer: Cap at 96 MB", &settings.ReflectionsAttrCap);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default, 53k): the buffer of texture coordinates for reflected materials grows to 96 MB at most (53j: 128 MB).");
				ImGui::Text("  Objects that do not fit any more show the cubemap colour in off-screen reflections (as with materials off). A buffer");
				ImGui::Text("  that already grew larger stays until materials or reflections are switched off. Off: as 53j.");
			}
			ImGui::Checkbox("Attribute Buffer: Grow With Free VRAM", &settings.ReflectionsAttrGrow);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default, 53p): while at least 1.5 GB of the graphics card's memory budget is free, the buffer above may grow up to");
				ImGui::Text("  256 MB (32 MB at a time, only behind a loading screen), whatever the 96 MB cap says; with less free it keeps the old limit.");
				ImGui::Text("  Shapes that found no room show their colour after their area is loaded again. Off: as 53o.");
				ImGui::Text("Free budget now: %s, limit now: %s.", backend.AttrVramFree() ? Megabytes(backend.AttrVramFree()).c_str() : "unknown",
					Megabytes(backend.AttrLimitBytes()).c_str());
			}
			// (53o) Shading Matches Screen and its parts; Use Remembered Screen Colour.
			ImGui::Checkbox("Shading Matches Screen", &settings.ReflectionsMatchScreen);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default, 53o): reflected things the screen cannot show (off screen, behind you) are lit the way the screen lights");
				ImGui::Text("  them, so a reflection keeps its brightness when its object leaves the screen. Water uses the same shading for its");
				ImGui::Text("  off-screen hits. The parts below can be switched one by one. Off: as 53n.");
			}
			ImGui::BeginDisabled(!settings.ReflectionsMatchScreen);
			ImGui::Indent();
			ImGui::Checkbox("True PBR", &settings.ReflectionsMatchPbr);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("PBR materials and PBR landscape (e.g. Vanaheimr) take their colour as the screen does (53n made them several times too");
				ImGui::Text("  dark) and get the PBR light level; PBR landscape also reads its layers in the right order. Changing it captures the scene again.");
			}
			ImGui::Checkbox("Ambient as on Screen", &settings.ReflectionsMatchAmbient);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The soft light from all around as the screen has it: the game's ambient x DALC Amount plus Image-Based Lighting's");
				ImGui::Text("  surroundings / sky light x Diffuse IBL Scale (follows the IBL page; IBL off: the game's ambient only), with");
				ImGui::Text("  Skylighting's darkening of corners. Matters most indoors (e.g. the Blue Palace).");
			}
			ImGui::Checkbox("Vertex Colour", &settings.ReflectionsMatchVertexColor);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Meshes darkened or tinted by their vertex colours (corners, dirt) are darkened in reflections too, by each object's");
				ImGui::Text("  average (grey only: the reflection record has room for 8 levels). Changing it captures the scene again.");
			}
			ImGui::Checkbox("Window Light Glass", &settings.ReflectionsMatchGlass);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Window glass tied to the outdoor light (Window Shadows Ultimate style) glows in reflections with Window Light's colour,");
				ImGui::Text("  the colour the screen shows (Linear Lighting > Window Light), not the game's raw one. Interiors only.");
			}
			ImGui::Checkbox("Leaves", &settings.ReflectionsMatchFoliage);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Reflected leaves: their sun shadow lets light through the gaps between leaves (as the screen's shadows do), and leaves");
				ImGui::Text("  turned away from the sun are lit through (40 %%) instead of going black. Needs Leaves See-through for the gaps.");
			}
			ImGui::Checkbox("Cloud Shadows", &settings.ReflectionsMatchCloud);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Reflected sunlight is dimmed under passing clouds as on screen (needs the Cloud Shadows feature).");
			}
			// (53p) Addendum fixes (each off = 53o).
			ImGui::Checkbox("Leaf Colour Without Gaps", &settings.ReflectionsMatchLeafCopy);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The small copy of a leaf texture the reflections read is made from the leaves only: the see-through gaps (often black in");
				ImGui::Text("  the texture) no longer darken it. Changing it captures the scene again.");
			}
			ImGui::Checkbox("Tree Vertex Colour", &settings.ReflectionsMatchTreeVertex);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Animated trees always use their vertex colours on screen (the game forces them); reflections now do too (with Vertex");
				ImGui::Text("  Colour on). Changing it captures the scene again.");
			}
			ImGui::Checkbox("Leaf Wrap", &settings.ReflectionsMatchLeafWrap);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("A reflected leaf card is lit as part of a round canopy (half the sunlight even edge-on), not by its own flat card,");
				ImGui::Text("  which faces the sun at random.");
			}
			ImGui::Checkbox("Characters Facing the Ray", &settings.ReflectionsMatchCharNormal);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Reflected people are lit as standing bodies (the side you see in the reflection faces you, level) instead of facing");
				ImGui::Text("  straight down into the floor, where no sun reaches (they were about a third as bright as on screen).");
			}
			ImGui::Checkbox("Sun Through Leaves", &settings.ReflectionsMatchSunLeaves);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Everything reflected under a tree gets dappled sun through the gaps between leaves, as the screen's shadows show it");
				ImGui::Text("  (before, only reflected leaves did; everything else under a canopy was fully shaded). Needs Leaves See-through.");
			}
			ImGui::Checkbox("Snow", &settings.ReflectionsMatchSnow);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Dynamic Snow's snow cover (up-facing surfaces, its cold-region map and settings) appears in reflections of things off");
				ImGui::Text("  screen too. A material's own painted or projected snow is in its texture copy only where the texture has it.");
			}
			ImGui::Checkbox("Wet Banks", &settings.ReflectionsMatchWetBanks);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("In water reflections, banks near the water line are darkened as Wetness Effects makes them wet on screen (needs Wetness");
				ImGui::Text("  Effects). Rain wetness and puddles are not included.");
			}
			ImGui::Checkbox("Emission as on Screen", &settings.ReflectionsMatchEmission);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Glowing surfaces (window glass, lamps) reflect as bright as on screen: the glow and the colour texture are combined per");
				ImGui::Text("  sample as the screen does, not averaged first (a window off screen was a third to half as bright). Needs Material Hits: Glow.");
			}
			ImGui::Checkbox("Readout Within 2048 Units", &settings.ReflectionsMatchNearStats);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("The brightness readout by hit class counts only hits within 2048 units (about 29 m): farther away the screen shows them");
				ImGui::Text("  through fog, which the reflection shading has not got, so they read too dark. Changes the numbers only, not the picture.");
			}
			ImGui::Unindent();
			ImGui::EndDisabled();
			ImGui::Checkbox("Use Remembered Screen Colour", &settings.ReflectionsRememberColor);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default, 53o): land reflections of things that just left the screen keep the colour the screen showed them with");
				ImGui::Text("  (the dynamic cubemap remembers it by position) where that memory is reliable (not at a silhouette against the sky);");
				ImGui::Text("  the shaded material colour only where nothing reliable was seen. Land only (water comes later). Off: as 53n.");
			}
			ImGui::EndDisabled();
			const ReflectionPresetValues before = CurrentReflectionValues();
			ImGui::BeginDisabled(settings.ReflectionsMode == 0);
			ImGui::Checkbox("Terrain in RT Scene (reflections only)", &settings.ReflectionsTerrain);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (all presets): the ground of the loaded cells goes into the ray-traced scene for the reflection rays only (a separate");
				ImGui::Text("  layer no shadow or ambient-occlusion ray sees: sun shadows, light shadows and RTAO stay exactly the same).");
				ImGui::Text("  Takes effect only while RT Reflections is not Off. (53j) It does NOT show in the BLAS Coverage debug view: that view tests the");
				ImGui::Text("  shadow scene, which has no terrain, so the ground stays magenta there even while it is in the reflection scene.");
				ImGui::Text("  Off: reflection rays pass through hills (on water they may show sky where a hill should be); saves its video memory.");
			}
			// (48d) Which pixels trace a ray.
			ImGui::Checkbox("Full Roughness Range", &settings.ReflectionsFullRange);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Off (all presets): the ray's share of the reflection fades smoothly between the two roughness values below, and rougher");
				ImGui::Text("  pixels trace at reduced density (Band Resolve). Reflections never stop at a hard roughness edge.");
				ImGui::Text("  On: every reflecting surface traces with full weight, whatever its roughness (much more cost; for comparing).");
			}
			ImGui::BeginDisabled(settings.ReflectionsFullRange);
			ImGui::SliderFloat("Rough Fade Start", &settings.ReflectionsRoughStart, 0.0f, 0.9f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Roughness where the share of traced pixels starts to fall. Below it every reflecting pixel traces.");
				ImGui::Text("  Low 0.15, Medium 0.25, High 0.30 (the 48h default), Ultra 0.40.");
			}
			ImGui::SliderFloat("Rough Fade End", &settings.ReflectionsRoughEnd, 0.1f, 1.0f, "%.2f");
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Roughness where no pixel traces any more (always at least 0.05 above the start).");
				ImGui::Text("  Low 0.35, Medium 0.50, High 0.65 (the 48h default), Ultra 0.80. The biggest cost lever: a wider fade traces more pixels.");
			}
			ImGui::EndDisabled();
			settings.ReflectionsRoughStart = std::clamp(settings.ReflectionsRoughStart, 0.0f, 0.95f);
			settings.ReflectionsRoughEnd = std::clamp(settings.ReflectionsRoughEnd, 0.05f, 1.0f);
			ImGui::Checkbox("Also Beyond SSR Distance", &settings.ReflectionsBeyondSSR);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Off (Low - High): pixels beyond Screen Space Ray Tracing's distance limit trace nothing (the picture never uses them there).");
				ImGui::Text("  On (Ultra): they trace too, and while Gap Fill runs the specular chain lifts its distance limit for the gap fill (SSR");
				ImGui::Text("  itself still stops at the limit; the denoiser then also works past it). More cost.");
			}
			ImGui::Checkbox("Rough Rays: Leaves Solid", &settings.ReflectionsRoughSolid);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (all presets): rays from rough surfaces (roughness above about 0.35, fading in smoothly) treat leaves and other cut-outs");
				ImGui::Text("  as solid instead of testing up to 16 of them, and look less far (down to 30 %% of the range at roughness 0.9). A rough");
				ImGui::Text("  ray that finds nothing in its shorter range keeps the old cubemap. Off: as 48c (every ray tests its cut-outs, full range).");
			}
			// (53k) Not part of the presets (the preset comparison below ignores it).
			ImGui::Indent();
			ImGui::Checkbox("Rough Rays: Leaves Solid from 0.25", &settings.ReflectionsRoughLeavesSolid25);
			ImGui::Unindent();
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default, 53k): land rays from surfaces rougher than 0.25 (fading in from 0.2) already treat leaves and other cut-outs as");
				ImGui::Text("  solid (blurry reflections cannot show the gaps between leaves anyway). Mirror-like surfaces and water keep testing them.");
				ImGui::Text("  Off: as 53j (from about 0.35, with the switch above).");
			}
			// (48f) The data half of the material step.
			ImGui::Checkbox("Reflections: Capture Materials", &settings.ReflectionsMaterials);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (Medium - Ultra): what the reflection rays need to colour what they hit. Every captured surface keeps its texture");
				ImGui::Text("  coordinates and direction (16 bytes per triangle), every distinct texture gets a small 128x128 copy (a few per frame while");
				ImGui::Text("  playing, many in the black screen after a loading screen), and the rays note the texture and spot they hit. Check it with");
				ImGui::Text("  Reflection Debug View > RT Albedo. Changing it captures the scene again. Used by 'Off-screen Hit Color: Material' below.");
				ImGui::Text("Off (Low): nothing of it (as 48e); off-screen hits keep the cubemap colour.");
			}
			// (48g) The shading half.
			ImGui::BeginDisabled(!settings.ReflectionsMaterials);
			ImGui::Checkbox("Capture Materials: Characters", &settings.ReflectionsCharacterMaterials);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (High, Ultra): characters also keep their texture coordinates and their own texture (faces per person), so reflected");
				ImGui::Text("  people get their real colours (RT Albedo no longer shows them purple). Changing it captures the characters again (a moment");
				ImGui::Text("  of shadow-map shadows on them). Off (Low, Medium): as 48f (purple in RT Albedo, the cubemap colour in the picture).");
			}
			ImGui::EndDisabled();
			ImGui::BeginDisabled(!LandFillMode() || !settings.ReflectionsMaterials);
			{
				const char* kOffscreen[2] = { "Cubemap Approx", "Material" };
				ImGui::Combo("Off-screen Hit Color", &settings.ReflectionsOffscreenColor, kOffscreen, 2);
				settings.ReflectionsOffscreenColor = std::clamp(settings.ReflectionsOffscreenColor, 0, 1);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Gap Fill + Capture Materials. What a reflection ray that hits something OFF screen shows (hits on screen always take the");
					ImGui::Text("  screen's own colour):");
					ImGui::Text("  Material (Medium - Ultra): the hit's own texture, lit by the sun (with a shadow ray), the sky light, the lights and its own");
					ImGui::Text("    glow. Where its data is missing (texture copy still pending, no material, captured before) it fades to the cubemap guess;");
					ImGui::Text("    new copies fade in over about half a second, so nothing pops.");
					ImGui::Text("  Cubemap Approx (Low): as 48f (the dynamic cubemap where its stored point matches, else the cubemap without sky).");
					ImGui::Text("  Switching fades over about 0.4 s.");
				}
				ImGui::Checkbox("Material Hits: Sun Shadow Ray", &settings.ReflectionsSunRay);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("On (High, Ultra): each hit that faces the sun sends one more ray to the sun (leaves count as solid), so reflected shadows");
					ImGui::Text("  are dark. A small extra cost on the ray-tracing GPU queue. Off (Low, Medium): every hit facing the sun is lit (no shadows");
					ImGui::Text("  in the reflection).");
				}
				ImGui::Checkbox("Material Hits: Lights", &settings.ReflectionsShadeLights);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("On (Medium - Ultra): Light Limit Fix's lights (candles, torches, fireplaces, window light, spells) shine on the hits too");
					ImGui::Text("  (no light shadows). Off: only");
					ImGui::Text("  the sun and the sky light (cheaper in towns at night).");
				}
				// (53h) Not part of the presets.
				ImGui::Checkbox("Shadows for Off-screen Hits", &settings.ReflectionsOffscreenShadows);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("On (default; not part of the presets): reflected off-screen surfaces get shadows from the strongest light near them (one");
					ImGui::Text("  more ray per hit, only where that light carries a real share there, so rain outdoors costs little), and in");
					ImGui::Text("  Interior Sun cells the sun ray above runs indoors too (sunlight through windows). Needs Material Hits: Lights / Sun");
					ImGui::Text("  Shadow Ray. Off: as 53g (lights unshadowed, no sun ray indoors).");
				}
				// (53k) Both lamp loops (the strongest-lamp search for the shadow ray and the shading of the hits).
				ImGui::Indent();
				ImGui::BeginDisabled(!settings.ReflectionsShadeLights);
				ImGui::Checkbox("Lights in Reflections: Nearest 16 Only", &settings.ReflectionsLampsNearest16);
				ImGui::EndDisabled();
				ImGui::Unindent();
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("On (default, 53k): each reflected off-screen surface looks only at the lights that reach its spot (a coarse");
					ImGui::Text("  grid sorts the lights by area; at most the 16 strongest there), instead of every light in Light Limit Fix's list (towns at");
					ImGui::Text("  night: often 40 - 128) for every surface. A surface no light reaches skips them at once. A light adding less than");
					ImGui::Text("  0.5 %% of what the sun (in its shadow: none) and the sky give that surface is left out. Where 16 lights or fewer reach a");
					ImGui::Text("  spot, the same lights are used as before. Off: as 53j (every light, every surface).");
					if (shadeLampAll > 0)
						ImGui::Text("Last shading pass: %u lights in the list; at most %u reach one grid cell (%u cells over 16).", shadeLampAll,
							shadeLampGrid.maxPerCell, shadeLampGrid.overflowCells);
				}
				// (48h)
				ImGui::Checkbox("Material Hits: Glow", &settings.ReflectionsShadeGlow);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("On (Medium - Ultra): what glows in the game glows in the reflection too, worked out like the game does it: glowing windows");
					ImGui::Text("  (their glow texture is copied as well, and their colour follows the time of day like the real window), lamps, embers.");
					ImGui::Text("  The glow is tinted by the surface's own texture (stained glass stays coloured), so lit lamps are no longer too bright.");
					ImGui::Text("  A glowing window waits until its glow copy is ready (the cubemap until then, then a fade-in).");
					ImGui::Text("Off: as 48g (only the own glow colour of lamp-like shapes, added untinted; windows show as dark glass off screen).");
					ImGui::Text("  The glow data is captured either way, so switching is instant.");
				}
				ImGui::BeginDisabled(settings.ReflectionsOffscreenColor != 1);
				ImGui::Checkbox("Off-screen: Prefer Brighter Cubemap", &settings.ReflectionsPreferBrightCubemap);
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Material only. On (Medium - Ultra): where the dynamic cubemap stored the very point a ray hit off screen (Gap Fill:");
					ImGui::Text("  Cubemap Position Check, Diagnostics) and saw it much brighter than the Material colour (from 2x, fully at 4x), the");
					ImGui::Text("  reflection leans on the cubemap's colour instead - for fires, glows and effects the ray-traced scene cannot show.");
					ImGui::Text("  Smooth, no hard edge. (RT Reflection Use still shows them pale yellow.) Off: as 48g.");
				}
				ImGui::EndDisabled();
			}
			ImGui::EndDisabled();
			ImGui::EndDisabled();
			// An edit: Custom, with the values as they are now.
			if (!SameReflectionValues(before, CurrentReflectionValues(), 0.0f))
				settings.ReflectionsQuality = kReflectionCustom;
			ImGui::TreePop();
		}

		// Diagnostics (collapsed): the fixes kept as switches for A/B (always on by default, not touched by the presets), Trace Only,
		// the debug view and the detailed status.
		if (ImGui::TreeNodeEx("Diagnostics")) {
			ImGui::BeginDisabled(settings.ReflectionsMode == 0);
			{
				bool traceOnly = settings.ReflectionsMode == 1;
				if (ImGui::Checkbox("Trace Only (measure the cost, picture unchanged)", &traceOnly))
					settings.ReflectionsMode = traceOnly ? 1 : 2;
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("On: the same reflection rays are traced, but their results go only to the debug views and F7; the picture is as with");
					ImGui::Text("  RT Reflections Off (for measuring the cost of the rays alone). Off (default): RT Reflections On (Gap Fill).");
				}
			}
			ImGui::Checkbox("Material From Best Candidate", &settings.ReflectionsBestCandidate);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): roughness and reflectance come from whichever of last frame's two matches (camera / motion) fits better, so a");
				ImGui::Text("  moving character uses its own material. Off: as 48c (the camera match first: it read the background behind a walker).");
			}
			// (48d) Gap Fill only.
			ImGui::BeginDisabled(!LandFillMode());
			ImGui::Checkbox("Gap Fill: Direction Check", &settings.ReflectionsLobeCheck);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): a ray is used only where its direction fits this frame's surface direction and roughness (it was aimed with");
				ImGui::Text("  last frame's); where it does not (a character turned, a new edge) it fades smoothly to the old path. Off: always used.");
			}
			ImGui::Checkbox("Gap Fill: Cubemap Position Check", &settings.ReflectionsCubemapMatch);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): a hit off screen takes the dynamic cubemap's colour where the cubemap stored that same point; elsewhere the");
				ImGui::Text("  cubemap without sky. Off: always the cubemap without sky (and Prefer Brighter Cubemap has nothing to compare with).");
			}
			ImGui::Checkbox("Gap Fill: Real Hit Distance", &settings.ReflectionsHitDistance);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): the reflection denoiser gets the ray's real hit distance where the ray filled the gap (instead of 'far'),");
				ImGui::Text("  which keeps near reflections steadier when moving. Off: as before.");
			}
			ImGui::Checkbox("Gap Fill: Cubemap Warm-Up Fix", &settings.ReflectionsCubemapWarmUp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): right after a loading screen the dynamic cubemap starts empty and fills in over many frames; the position");
				ImGui::Text("  check and the off-screen colours undo that fill-in, so matched reflections appear at full strength from the first");
				ImGui::Text("  capture of that direction. Once the cubemap has settled it changes nothing. Off: as 48d (they fade in over ~0.5 s).");
			}
			ImGui::EndDisabled();
			ImGui::Checkbox("Reflections: Prepare Behind Loading Screens", &settings.ReflectionsLoadingPrep);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("On (default): the ground (terrain) for the reflection rays is built while the loading screen is up, and the switch to");
				ImGui::Text("  RT after it waits for it like for everything else. Off: as 48d (at most 4 cells of ground per frame, after the switch).");
			}
			ImGui::EndDisabled();  // (53p) the view combo works with RT Reflections Off too (Reflection Owner)
			{
				const char* kViews[] = { "Off", "Hit Type", "Hit Distance", "Normal Confidence", "RT Reflection Use", "RT Albedo", "RT Shading vs Screen", "Reflection Owner" };
				static_assert(IM_ARRAYSIZE(kViews) == static_cast<int>(ReflectDebugView::Count));  // (48j) one name per view
				int view = static_cast<int>(reflectDebugView);
				if (ImGui::Combo("Reflection Debug View", &view, kViews, IM_ARRAYSIZE(kViews)))
					reflectDebugView = static_cast<ReflectDebugView>(std::clamp(view, 0, static_cast<int>(ReflectDebugView::Count) - 1));
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Not saved. Hit Type: green building / static, orange object, cyan leaves / cut-out, purple character, brown terrain,");
					ImGui::Text("  blue = the ray left the scene (sky, far away), grey = nothing within a rough ray's shorter range. Hit Distance: white");
					ImGui::Text("  near .. dark far. Normal Confidence: how sure the reprojected last-frame surface direction is (green sure .. red fell");
					ImGui::Text("  back to the depth). Transparent = not traced.");
					ImGui::Text("RT Reflection Use (Gap Fill): what the picture used where SSR found nothing: green = a point on screen, cyan = the cubemap");
					ImGui::Text("  at a matching position, orange = the cubemap without sky (position did not match), blue = sky; brighter = more weight.");
					ImGui::Text("  Transparent = not used (SSR found it, not traced, or the direction check faded it out).");
					ImGui::Text("RT Albedo (Capture Materials): the texture colour of what each traced ray hit (ground: its layers' average colours). Magenta =");
					ImGui::Text("  captured without material data, red-orange = no readable texture, yellow / black checks = its copy is still pending,");
					ImGui::Text("  purple = a character without material data, dim blue / grey = nothing hit. Dark magenta everywhere = no material data this frame.");
					ImGui::Text("RT Reflection Use also shows pale yellow = the hit's own Material colour (Off-screen Hit Color: Material).");
					ImGui::Text("  (53h) With RT Smoothing on: lilac = the smoothed ray colour (which source each ray used is not kept after smoothing).");
					ImGui::Text("RT Shading vs Screen (Gap Fill + Capture Materials): where a ray's hit is also visible on screen, the shaded colour against");
					ImGui::Text("  the screen's: green = within about 20 %%, red = shading brighter, blue = shading darker (stronger = up to 4x). Elsewhere the");
					ImGui::Text("  shaded colour itself (hits off screen). The mean ratio is on the page's top, under Off-screen Hit Brightness.");
					ImGui::Text("  (53o) While shown, every candidate pixel is traced (Trace Only Where the Screen Missed pauses), so there is something to compare;");
					ImGui::Text("  with Water Only it shows on the water (its reflection hits), drawn over the finished picture.");
					ImGui::Text("Reflection Owner (53p; works in every RT Reflections mode, Off included): who finally supplied each pixel's reflection, land and");
					ImGui::Text("  water. Green = the screen-space march (SSRT / the water's screen tracer); yellow = RT hit, screen colour; pink = RT hit,");
					ImGui::Text("  remembered screen colour (cubemap position match); orange = RT hit, its own shaded colour; cyan = dynamic cubemap at a");
					ImGui::Text("  matching position (water: the cubemap march); blue = dynamic cubemap, position not matched (also where SSRT did not");
					ImGui::Text("  run: too rough for it, past its distance); purple = the engine's cube or the sky; grey = no reflection (the surface has");
					ImGui::Text("  none, or the water's angle fade gives it none). Mixed owners blend by their real weights (the RT Mirror Start..End band");
					ImGui::Text("  shows as a gradient). Brightness = the reflection's weight (land: reflectance; water: Fresnel), at least 30 %%. Land is");
					ImGui::Text("  drawn after the lighting (under later transparency), water by the water pass itself (needs the Water Reflection Chain).");
				}
			}
			ImGui::BeginDisabled(settings.ReflectionsMode == 0);
			ImGui::EndDisabled();
			if (settings.ReflectionsMode != 0) {
				const auto& rs = backend.GetStats();
				const auto& sc = scene.GetStats();
				const double pixels = std::max(1.0, static_cast<double>(reflectInput.constants.renderSize[0]) * reflectInput.constants.renderSize[1]);
				ImGui::Text("Rays: %s ms (wall), %.0f %% of pixels traced; gap fill %s; terrain: %u of %u cells built, %s",
					reflectThisFrame ? std::format("{:.2f}", std::max(rs.lastReflectGpuMs, 0.0f)).c_str() : "-",  // (54o) "-" on frames without reflection rays
					rs.reflectPixelsPerFrame > 0 ? 100.0 * static_cast<double>(rs.reflectPixelsPerFrame) / pixels : 0.0, reflectGapFillUsedLastFrame ? "used" : "not used",
					sc.terrainBuilt, sc.terrainCells, Megabytes(sc.terrainBytes + backend.ReflectBytes()).c_str());
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::Text("Time between the reflection rays' two GPU timestamps (wall time: other work runs in between; the real cost is the");
					ImGui::Text("  frame's GPU time with and without), the share of the render pixels traced, whether the SSR pass used them last frame,");
					ImGui::Text("  the terrain BLASes (built / made) and the video memory of terrain and the reflection textures. Terrain quadrants: %u from",
						sc.terrainQuadsCpu);
					ImGui::Text("  the game's vertex copy, %u rebuilt from its heights, %u failed.", sc.terrainQuadsHeights, sc.terrainQuadsFailed);
				}
				// (48f) Capture Materials.
				if (settings.ReflectionsMaterials) {
					const auto& ms = backend.GetMaterialStats();
					if (!MaterialsWanted())
						ImGui::TextDisabled("Capture Materials: not available (the GPU driver did not accept the material shader, or reflections are switched off)");
					else {
						ImGui::Text("Materials: %u, textures %u copied / %u waiting (%u copies last frame), %u page(s) %s, attributes %s of %s, record %s", ms.materials,
							ms.texturesReady, ms.texturesPending, ms.copiesLastFrame, ms.pages, Megabytes(ms.textureBytes).c_str(), Megabytes(ms.attrBytesUsed).c_str(),
							Megabytes(ms.attrBytes).c_str(), backend.ReflectMaterialLastFrame() ? "written" : "not written");
						if (auto _tt = Util::HoverTooltipWrapper()) {
							ImGui::Text("Registered materials (one per shape / ground quadrant, shared where texture and transform match), the 128x128 texture copies");
							ImGui::Text("  made and still waiting (the backlog after entering a new area), the copy pages (256 textures each; (48g) made on the");
							ImGui::Text("  render thread, last one in %.2f ms), the per-triangle data in use of its buffer, and whether last frame's rays wrote", ms.pageCreateMs);
							ImGui::Text("  the surface record. Pages made while playing (not at the switch-on / after a load): %u.", ms.pagesMadeInPlay);
							ImGui::Text("  Render-thread CPU of the copies last frame: %.2f ms. Surface record: %s. Material table: %s. Refused textures: %llu.",
								ms.copyCpuMs, Megabytes(backend.ReflectSurfaceBytes()).c_str(), Megabytes(ms.tableBytes).c_str(),
								static_cast<unsigned long long>(ms.texturesRefused));
						}
						if (ms.attrFull > 0 || ms.texturesFull > 0) {
							ImGui::TextColored({ 1.0f, 0.85f, 0.3f, 1.0f }, "Material buffers full: %llu shapes without data since switched on, %u textures without a copy layer",
								static_cast<unsigned long long>(ms.attrFull), ms.texturesFull);
							if (auto _tt = Util::HoverTooltipWrapper()) {
								ImGui::Text("(48g) Of the refused shapes, %llu found free memory only in pieces (no single range large enough). The last refused",
									static_cast<unsigned long long>(ms.attrRefusedFragmented));
								ImGui::Text("  range was %s with the largest free range %s. The buffer grows (64 -> 96 -> 128 MB) behind the next loading screen,",
									Megabytes(ms.attrLastRefusedBytes).c_str(), Megabytes(ms.attrLargestFreeBytes).c_str());
								ImGui::Text("  never while playing; those shapes get their data when their cell is captured again. Growths so far: %u.", ms.attrGrowths);
							}
						}
						// (48g) The shading half.
						if (LandFillMode()) {
							if (!ShadeWanted()) {
								ImGui::TextDisabled("Off-screen shading: off (Off-screen Hit Color: Cubemap Approx)");
							} else if (reflectShadeFailed) {
								ImGui::TextColored({ 1.0f, 0.4f, 0.3f, 1.0f }, "Off-screen shading: unavailable (its shader did not compile or its textures could not be made)");
							} else if (!reflectShadeCS) {
								ImGui::TextDisabled("Off-screen shading: preparing its shader in the background...");
							} else {
								const float gpu = Util::GpuPassTimers::GetSingleton()->LastSampleMs(Util::GpuBucket::RayTracingReflectShade);
								const std::string gpuText = gpu >= 0.0f && shadeLastFrame ? std::format("{:.2f} ms", gpu) : std::string("- ms");
								const std::string shareText = shadeMaterialShare >= 0.0f ? std::format("{:.0f} %", shadeMaterialShare * 100.0f) : std::string("-");
								ImGui::Text("Off-screen shading: %s GPU, %s of the hits with material data (rest: cubemap)", gpuText.c_str(), shareText.c_str());
								if (auto _tt = Util::HoverTooltipWrapper()) {
									ImGui::Text("GPU time of the hit shading pass (shown while the Performance Overlay or an F7 recording runs) and the share of the traced");
									ImGui::Text("  hits that had material data (texture copied, attributes captured) and so used their own colour.");
								}
								// (48h) Emission capture.
								ImGui::Text("Glow: %u emitting materials (%u follow a time-of-day source), %u with a glow texture (%u ready); %u glow textures, %u copy layers used",
									ms.emitMaterials, ms.emitSourced, ms.glowMaterials, ms.glowMaterialsReady, ms.glowTextures, ms.glowTexturesReady);
								if (auto _tt = Util::HoverTooltipWrapper()) {
									ImGui::Text("Material Hits: Glow's data (captured whether the switch is on or off): materials with a glow colour (own glow, External");
									ImGui::Text("  Emittance - windows whose colour follows a light / region as the time of day changes it - or a glow texture), the");
									ImGui::Text("  glow-texture ones and how many have their copy, the distinct glow textures and their 128x128 copies (layers in the");
									ImGui::Text("  same pages as the other textures). Colour refreshes that changed something so far: %llu. Switch: %s.",
										static_cast<unsigned long long>(ms.emitRefreshes), settings.ReflectionsShadeGlow ? "on" : "off");
								}
							}
						}
					}
				}
			} else {
				ImGui::TextDisabled("RT Reflections are off.");
			}
			ImGui::TreePop();
		}
		ImGui::TreePop();
	}
	// In Custom the Custom values are the live ones.
	if (settings.ReflectionsQuality == kReflectionCustom)
		settings.ReflectionsCustom = CurrentReflectionValues();
	ImGui::PopID();
}

void RayTracing::DrawShadeClassReadout()
{
	// (53o) Under the brightness line: all classes (geometric and arithmetic mean, share at the 16x limit, the sun check), then one line per
	// class with samples, split into not PBR / PBR. The last complete 2 s window; land Gap Fill and water records alike.
	if (!shadeClassValid) {
		ImGui::TextDisabled("By hit class: - (no hit that is also on screen yet)");
		return;
	}
	const auto all = shadeClassShown.Total();
	if (all.n < 1.0) {
		ImGui::TextDisabled("By hit class: - (no hit that is also on screen in the last 2 s)");
		return;
	}
	const double frames = std::max(shadeClassShown.frames, 1.0);
	ImGui::Text("All hits (2 s): typical %.2f, average %.2f, at the 16x limit %.0f%% (darker %.0f%%, brighter %.0f%%), %.0f px per frame",
		std::exp2(all.sumLog / all.n), all.sumRatio / all.n, 100.0 * (all.low + all.high) / all.n, 100.0 * all.low / all.n, 100.0 * all.high / all.n, all.n / frames);
	if (shadeClassShown.sunTested >= 1.0)
		ImGui::Text("Sun shadow disagrees with the screen: %.0f%% of %.0f px per frame where the sun matters", 100.0 * shadeClassShown.sunDisagree / shadeClassShown.sunTested,
			shadeClassShown.sunTested / frames);
	else
		ImGui::TextDisabled("Sun shadow disagrees with the screen: - (no sunlit comparison)");
	static constexpr const char* kNames[kShadeClasses] = { "Terrain", "Static", "Cut-out (leaves)", "Object", "Character", "Water reflection" };
	for (std::uint32_t c = 0; c < kShadeClasses; ++c) {
		const auto total = shadeClassShown.Total(static_cast<int>(c));
		if (total.n < 1.0)
			continue;
		std::string line = std::format("  {}: {:.2f} (avg {:.2f}, limit {:.0f}%, {:.0f} px)", kNames[c], std::exp2(total.sumLog / total.n), total.sumRatio / total.n,
			100.0 * (total.low + total.high) / total.n, total.n / frames);
		for (std::uint32_t p = 0; p < 2; ++p) {
			const auto& b = shadeClassShown.bucket[c * 2 + p];
			if (b.n >= 1.0)
				line += std::format("; {} {:.2f}", p ? "PBR" : "not PBR", std::exp2(b.sumLog / b.n));
		}
		ImGui::TextUnformatted(line.c_str());
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Where a ray's hit is also visible on screen: shaded / screen brightness, summed over the last 2 seconds.");
		ImGui::Text("  typical = geometric mean of the per-pixel ratios (each limited to 16x either way), average = their arithmetic mean,");
		ImGui::Text("  limit = share of pixels at that 16x limit (very dark or very bright shading: missing light or a wrong shadow).");
		ImGui::Text("  Sun shadow: where the sun is at least half of a hit's light, how often the ray-traced sun shadow says lit while the screen");
		ImGui::Text("  looks shadowed there, or the other way round.");
		ImGui::Text("  Water reflection: the hits of water rays (compared with the colour the water shows); its numbers do not drive Automatic");
		ImGui::Text("  Brightness (the land's do, as before).");
	}
}
