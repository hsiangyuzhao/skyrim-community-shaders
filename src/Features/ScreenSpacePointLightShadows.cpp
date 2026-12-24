#include "ScreenSpacePointLightShadows.h"

#include "JiayeStatement.h"
#include "RayTracing.h"
#include "Util.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	ScreenSpacePointLightShadows::Settings,
	Enable,
	Strength,
	StepLimit,
	RayLength,
	CompareToleranceScale,
	MaxDistance,
	EnableSoftShadows,
	SoftShadowScale,
	MaxShadowedLights)
// (50r) RtNoAnswerOnly (fixed on) and KeepBesideRtIndoors (removed): their keys are ignored on load and not written.

void ScreenSpacePointLightShadows::DrawSettings()
{
	ImGui::Checkbox("Enable Screen Space Point Light Shadows", (bool*)&settings.Enable);

	ImGui::Spacing();
	ImGui::Spacing();

	ImGui::SliderFloat("Strength", &settings.Strength, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("How dark these shadows are. 0 = none, 1 = full.");
	ImGui::SliderInt("Max Step", (int*)&settings.StepLimit, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Search steps per pixel (fewer farther away). Higher = more accurate shadows but slower.");
	ImGui::SliderFloat("Ray Length", &settings.RayLength, 0.0f, 1.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("How much of the way toward the light is searched for blockers. Higher = longer shadows. 0 = off.");
	ImGui::SliderFloat("Compare Tolerance Scale", &settings.CompareToleranceScale, 0.0f, 10.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("How thick objects are assumed to be when blocking light. Higher = fuller shadows, but more false shadows.");
	ImGui::SliderFloat("Max Distance", &settings.MaxDistance, 0.0f, 8192.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Shadows fade out toward this distance from the camera (game units). Lower = cheaper.");

	ImGui::Spacing();
	// (50p) With Ray Tracing's point-light shadows. (50r) "Only Where Ray Tracing Has No Answer" is permanent (the checkbox became this
	// note) and the 50q diagnostic "Keep Screen-Space Shadows Beside Ray-Traced Lights Indoors" is gone.
	ImGui::SeparatorText("With Ray-Traced Point Light Shadows");
	{
		ImGui::TextDisabled("Screen-space shadows only fill in where the ray-traced point-light shadows have no answer.");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Always on while ray-traced point-light shadows are on:");
			ImGui::Text("  - indoors, a light that has a ray-traced shadow at a pixel gets no screen-space shadow there (no halos, no double");
			ImGui::Text("    darkening); outdoors only grass, terrain and distant LOD shadow it this way (the on-screen shadow rays do not see those);");
			ImGui::Text("  - window beams and spot lights whose shadow is ray traced at a pixel get none there either (no double shadow);");
			ImGui::Text("  - the \"Max Shadowed Lights per Pixel\" budget goes to the lights without a ray-traced shadow (fill lights,");
			ImGui::Text("    window fills, lights the tracer left out at that pixel).");
			ImGui::Text("Without ray-traced point-light shadows these screen-space shadows work on every light as before.");
		}
		if (!globals::features::rayTracing.PointShadowsWanted())
			ImGui::TextDisabled("Ray-traced point-light shadows are off: every light gets screen-space shadows now.");
	}

	ImGui::Spacing();
	// (47k) Cost
	ImGui::SeparatorText("Cost");
	{
		int maxLights = static_cast<int>(std::clamp(settings.MaxShadowedLights, 1u, 8u));
		if (ImGui::SliderInt("Max Shadowed Lights per Pixel", &maxLights, 1, 8, maxLights >= 8 ? "unlimited" : "%d", ImGuiSliderFlags_AlwaysClamp))
			settings.MaxShadowedLights = static_cast<uint>(maxLights);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Each pixel searches screen-space shadows only for its brightest few point lights (brightness x distance falloff x");
			ImGui::Text("  how much it faces the light); the others still light it, just without these shadows (like the small \"simple\"");
			ImGui::Text("  lights). The last one fades in and out smoothly, so a light dropping out of the set does not leave a seam.");
			ImGui::Text("  Default 3. 8 = unlimited (every light, as in 47j). Rooms with many candles / braziers are much cheaper.");
		}
		// (47o) Skip on Translucent Surfaces (47h), Skip Weak Lights, Smarter Steps and Skip SSPLS on Water (47k) are permanent.
		ImGui::TextDisabled("Max Step: the default is 4; 8 costs about 5 ms more in rooms with many lights.");
	}
	ImGui::Spacing();

	ImGui::Checkbox("Enable Soft Shadows", (bool*)&settings.EnableSoftShadows);
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("Blurs the shadow edges based on the light's size.");
	ImGui::SliderFloat("Soft Shadow Scale", &settings.SoftShadowScale, 0.0f, 50.0f, "%.2f");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("How soft the edges get with Enable Soft Shadows. Higher = softer.");

	JiayeStatement::GetSingleton()->DrawJSInfo();
}

std::string ScreenSpacePointLightShadows::DescribeForTrace() const
{
	if (!loaded)
		return "SSPLS not loaded";
	const auto& s = settings;
	const uint maxLights = std::clamp(s.MaxShadowedLights, 1u, 8u);
	return std::format("SSPLS {} (strength {:.2f}, step limit {}, ray length {:.2f}, compare tolerance {:.2f}, max distance {:.0f}, soft shadows {} x{:.2f}; "
					   "(47k) max shadowed lights per pixel {}; skip translucent / weak lights / smarter steps / skip on water permanent (47o); "
					   "(50p) only where RT has no answer: (50r) fixed{})",
		s.Enable ? "on" : "off", s.Strength, s.StepLimit, s.RayLength, s.CompareToleranceScale, s.MaxDistance, s.EnableSoftShadows ? "on" : "off", s.SoftShadowScale,
		maxLights >= 8u ? std::string("unlimited") : std::to_string(maxLights),
		!globals::features::rayTracing.PointShadowsWanted() ? " (inactive: RT point lights off)" : "");
}

void ScreenSpacePointLightShadows::RestoreDefaultSettings()
{
	settings = {};
}

void ScreenSpacePointLightShadows::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.MaxShadowedLights = std::clamp(settings.MaxShadowedLights, 1u, 8u);  // (47k)
}

void ScreenSpacePointLightShadows::SaveSettings(json& o_json)
{
	o_json = settings;
}

ScreenSpacePointLightShadows::PerFrame ScreenSpacePointLightShadows::GetCommonBufferData()
{
	PerFrame data = {
		// (45) Fixed Math / Stable Noise travel as bits of Enable (see SSPLS.hlsli SettingFlags); (45o) always on.
		// (46y) bit 3: Ray Tracing debug view SSPLS Coverage (drawn by Lighting.hlsl; only while SSPLS is on).
		// (47h) bit 4 Skip on Translucent Surfaces, (47k) bits 5-7 Skip Weak Lights, Smarter Steps, Skip SSPLS on Water: (47o) permanent in
		// the shaders, still set (reserved); bits 8-11: Max Shadowed Lights per Pixel (0 = unlimited).
		// (50p) bit 12: Only Where Ray Tracing Has No Answer ((50r) fixed on), while ray-traced point-light shadows are on (SSPLS.hlsli
		// SettingFlags::RtNoAnswerOnly).
		.Enable = settings.Enable ? (1u | 2u | 4u | 16u | 32u | 64u | 128u |
										((settings.MaxShadowedLights >= 1u && settings.MaxShadowedLights < 8u) ? (settings.MaxShadowedLights << 8) : 0u) |
										(globals::features::rayTracing.PointShadowsWanted() ? (1u << 12) : 0u)) :
		                            0u,
		.Strength = settings.Strength,
		.StepLimit = settings.StepLimit,
		.RayLength = settings.RayLength,
		.CompareToleranceScale = settings.CompareToleranceScale,
		.MaxDistance = settings.MaxDistance,
		.EnableSoftShadows = settings.EnableSoftShadows,
		.SoftShadowScale = settings.SoftShadowScale
	};
	return data;
}
