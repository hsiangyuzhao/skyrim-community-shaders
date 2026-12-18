// (R6 / R7 / R8, specs\spec-r6-r8.md 0.1) The rule stage D2 families: whether each runs this frame and why not, their header bits, and their
// Diagnostics items (New Rules group, Speculative group). Each family runs alone and only under the new rules (NewRuleBits() != 0).
#include "Features/RayTracing.h"

#include "Features/RayTracing/FamilyBits.h"

namespace
{
	/// Whether this build carries the family's producer (spec-r6-r8 5, the steps). A family whose producer is not built yet never runs and says so.
	constexpr bool kBuilt[static_cast<std::size_t>(RayTracing::Family::kCount)] = {
		false,  // R6 light selection: steps 4 - 5
		false,  // R7 foliage and fur: steps 2 - 3
		false,  // R7 characters beyond the limit: step 6
		true,   // R8 fog this frame: step 7
		true,   // R8 water this frame: step 8
	};
}

const char* RayTracing::FamilyWhyNot(Family a_family) const
{
	const auto f = static_cast<std::size_t>(a_family);
	if (f >= static_cast<std::size_t>(Family::kCount))
		return "unknown family";
	const bool on[] = { settings.NewRuleLightSelection, settings.NewRuleFoliageFur, settings.NewRuleCharactersBeyond, settings.NewRuleFogThisFrame,
		settings.NewRuleWaterThisFrame };
	if (!on[f])
		return a_family == Family::kFogThisFrame ? "switched off (off by default until its in-game F7 check: fog_sync_gpu_ms and frame pacing)" : "switched off";
	if (NewRuleBits() == 0u)
		return settings.VisibilityRules != 1u ? "Visibility Rules (top of this page) is Old" :
		       !VisibilityContractCompiled()  ? "Visibility Rules was Old at launch (restart)" :
		                                        "New Rules: Ray Start is switched off (every family needs it)";
	if (!kBuilt[f])
		return "not in this build yet";
	// (R8) What the producer needs at run time.
	if (a_family == Family::kFogThisFrame && !backend.FogAvailable())
		return "the ray-traced fog shaders are not available";
	if (a_family == Family::kWaterThisFrame) {
		if (!PointLightsOn())
			return "Point Light Shadows are off";
		if (!pointWaterOn)
			return "Point Light Shadows on Water failed this session";
		if (!backend.WaterOwnAvailable())
			return "its ray query shader was not created (see the log)";
		if (waterSurfFailed)
			return "its water surface shaders could not be made (see the log)";
	}
	return nullptr;
}

std::uint32_t RayTracing::FamilyBits() const
{
	std::uint32_t bits = 0;
	if (FamilyRuns(Family::kLightSelection)) {
		bits |= RayTracingFamilies::kFamLightSelection;
		if (settings.SpeculativeSplitRemainder)
			bits |= RayTracingFamilies::kFamSplitRemainder;
	}
	if (FamilyRuns(Family::kFoliageFur))
		bits |= RayTracingFamilies::kFamFoliageFur;
	if (FamilyRuns(Family::kBeyondLimit))
		bits |= RayTracingFamilies::kFamBeyondLimit;
	if (FamilyRuns(Family::kFogThisFrame))
		bits |= RayTracingFamilies::kFamFogThisFrame;
	if (FamilyRuns(Family::kWaterThisFrame))
		bits |= RayTracingFamilies::kFamWaterThisFrame;
	return bits;
}

void RayTracing::DrawFamilyItem(Family a_family)
{
	static constexpr const char* kLabels[] = { "New Rules: Light Selection (R6)", "New Rules: Foliage and Fur (R7)", "New Rules: Characters Beyond the Limit (R7)",
		"New Rules: Fog This Frame (R8)", "New Rules: Water This Frame (R8)" };
	bool* values[] = { &settings.NewRuleLightSelection, &settings.NewRuleFoliageFur, &settings.NewRuleCharactersBeyond, &settings.NewRuleFogThisFrame,
		&settings.NewRuleWaterThisFrame };
	const auto f = static_cast<std::size_t>(a_family);
	ImGui::Checkbox(kLabels[f], values[f]);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		switch (a_family) {
		case Family::kLightSelection:
			ImGui::Text("On: one list of lights ranked by how much each lights the screen; a light entering or leaving fades over half a second, and the");
			ImGui::Text("  lights beyond a pixel's own shadow slots share one shadow estimate instead of being unshadowed. Off: the old cuts and holds.");
			break;
		case Family::kFoliageFur:
			ImGui::Text("On: leaves and other cut-outs block light exactly where the game draws them (the texture's own detail and threshold); fur is");
			ImGui::Text("  shadowed by the animal's body instead of its 16 - 32 fur layers. Off: the old per-kernel rules.");
			break;
		case Family::kBeyondLimit:
			ImGui::Text("On: characters past the 16 traced ones keep a shadow from simple capsules (the game's own ragdoll shapes), and a character");
			ImGui::Text("  that is dropped or added fades over half a second. Off: their shadow disappears at once under lamps.");
			break;
		case Family::kFogThisFrame:
			ImGui::Text("On: the fog's light shafts use this frame's shadows (no one-frame lag behind moving torches), and a light past the four the");
			ImGui::Text("  fog traces shares one shadow estimate instead of being unshadowed. Off: last frame's.");
			ImGui::Text("  Off by default until its in-game F7 check (D2 cost audit: a new wait between the queues; F7 fog_sync_gpu_ms).");
			break;
		default:
			ImGui::Text("On: lamp shadows on water use this frame's water surface and the water's own lights. Off: last frame's surface and the");
			ImGui::Text("  lights of the bed below. Changing it the first time recompiles the water shaders.");
			break;
		}
	}
	const char* why = FamilyWhyNot(a_family);
	ImGui::TextWrapped("Status: %s.", why ? std::format("not running: {}", why).c_str() : "running");
	if (!why) {
		const std::string detail = R8StatusDetail(a_family);  // (R8) what ran last frame
		if (!detail.empty())
			ImGui::TextWrapped("%s", detail.c_str());
	}
}

namespace
{
	/// A speculative item's status: off; its family not running (the family's own reason); or not in this build yet (no producer exists).
	void DrawSpeculativeStatusLine(bool a_on, const char* a_familyWhyNot, const char* a_familyName)
	{
		if (!a_on)
			ImGui::TextWrapped("Status: off.");
		else if (a_familyWhyNot)
			ImGui::TextWrapped("Status: not running: New Rules: %s does not run (%s).", a_familyName, a_familyWhyNot);
		else
			ImGui::TextWrapped("Status: not in this build yet.");
	}
}

void RayTracing::DrawSpeculativeStatus(bool a_on, Family a_family, const char* a_familyName) const
{
	DrawSpeculativeStatusLine(a_on, FamilyWhyNot(a_family), a_familyName);
}

void RayTracing::DrawSpeculativeItems()
{
	ImGui::Checkbox("Speculative: Keep Leaf Coverage at Distance", &settings.SpeculativeLeafCoverage);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Off by default; low confidence. With Foliage and Fur on: the small copies of leaf textures keep the share of leaf in each");
		ImGui::Text("  smaller version (Castano), so distant trees do not thin out. The game's own drawing does not do this.");
	}
	DrawSpeculativeStatus(settings.SpeculativeLeafCoverage, Family::kFoliageFur, "Foliage and Fur");
	ImGui::Checkbox("Speculative: Split Bright and Dim Remainder", &settings.SpeculativeSplitRemainder);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Off by default; low confidence. With Light Selection on: the lights without their own shadow slot are split into a bright and");
		ImGui::Text("  a dim group, each with its own shadow estimate (one more ray per pixel).");
	}
	DrawSpeculativeStatus(settings.SpeculativeSplitRemainder, Family::kLightSelection, "Light Selection");
}
