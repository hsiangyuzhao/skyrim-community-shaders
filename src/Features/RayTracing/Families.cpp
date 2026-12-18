// (R6 / R7 / R8, specs\spec-r6-r8.md 0.1) The rule stage D2 families: whether each runs this frame and why not, their header bits, and their
// Diagnostics items (New Rules group, Speculative group). Each family runs alone and only under the new rules (NewRuleBits() != 0).
#include "Features/RayTracing.h"

#include "Features/RayTracing/FamilyBits.h"

namespace
{
	/// Whether this build carries the family's producer (spec-r6-r8 5, the steps). A family whose producer is not built yet never runs and says so.
	constexpr bool kBuilt[static_cast<std::size_t>(RayTracing::Family::kCount)] = {
		true,   // R6 light selection: the producer (R6Producer), t57 U = 1, PointResolveCS
		true,   // R7 fur shells: step 3 (Backend::ApplyAlphaRules kAlphaRuleFur)
		false,  // R7 characters beyond the limit: step 6
		false,  // R8 fog this frame: step 7
		false,  // R8 water this frame: step 8
		true,   // R7 foliage: step 2 (Backend::ApplyAlphaRules kAlphaRuleWorld; Q8 1024 copies)
	};
}

const char* RayTracing::FamilyWhyNot(Family a_family) const
{
	const auto f = static_cast<std::size_t>(a_family);
	if (f >= static_cast<std::size_t>(Family::kCount))
		return "unknown family";
	const bool on[] = { settings.NewRuleLightSelection, settings.NewRuleFur, settings.NewRuleCharactersBeyond, settings.NewRuleFogThisFrame,
		settings.NewRuleWaterThisFrame, settings.NewRuleFoliage };
	if (!on[f])
		return "switched off";
	if (NewRuleBits() == 0u)
		return settings.VisibilityRules != 1u ? "Visibility Rules (top of this page) is Old" :
		       !VisibilityContractCompiled()  ? "Visibility Rules was Old at launch (restart)" :
		                                        "New Rules: Ray Start is switched off (every family needs it)";
	if (!kBuilt[f])
		return a_family == Family::kBeyondLimit ? "not enabled: the capsule stand-ins (spec step 6) are not in this build" : "not in this build yet";
	if (a_family == Family::kFoliage || a_family == Family::kFur) {
		// (R7) The rule rides on the cut-out records: it needs Ray Tracing and its alpha-tested casters (the records exist only with them).
		if (!loaded || !settings.Enabled || status == Status::Unavailable || status == Status::Failed)
			return "Ray Tracing is off or not available";
		if (!backend.AlphaFault().empty())
			return "alpha-tested casters switched themselves off (see the log)";
	}
	if (a_family == Family::kLightSelection) {
		// (R6) The producer writes the point trace's table: it needs the point lights traced, the remainder ratio (the group's estimate) and its own
		// band texture / resolve pass.
		if (!loaded || !settings.Enabled || status == Status::Unavailable || status == Status::Failed)
			return "Ray Tracing is off or not available";
		if (!PointLightsOn())
			return settings.PointLights ? "Point Light Shadows switched itself off (see its status)" : "Point Light Shadows is switched off";
		if (pointRemFailed)
			return "the remainder ratio (Remainder Ray) failed this session (see the log)";
		if (pointR6Fault)
			return pointR6Fault;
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
	if (FamilyRuns(Family::kFoliage) || FamilyRuns(Family::kFur))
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
	static constexpr const char* kLabels[] = { "New Rules: Light Selection (R6)", "New Rules: Fur Shells (R7)", "New Rules: Characters Beyond the Limit (R7)",
		"New Rules: Fog This Frame (R8)", "New Rules: Water This Frame (R8)", "New Rules: Foliage (R7)" };
	bool* values[] = { &settings.NewRuleLightSelection, &settings.NewRuleFur, &settings.NewRuleCharactersBeyond, &settings.NewRuleFogThisFrame,
		&settings.NewRuleWaterThisFrame, &settings.NewRuleFoliage };
	const auto f = static_cast<std::size_t>(a_family);
	if (!kBuilt[f]) {
		// (D9-55) A family whose producer is not in this build has no switch in the menu, only its status line.
		ImGui::TextWrapped("%s: not in this build.", kLabels[f]);
		return;
	}
	ImGui::Checkbox(kLabels[f], values[f]);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		switch (a_family) {
		case Family::kLightSelection:
			ImGui::Text("On: one list of lights ranked by how much each lights the screen; a light entering or leaving fades over half a second, and the");
			ImGui::Text("  lights beyond a pixel's own shadow slots share one shadow estimate instead of being unshadowed. Off: the old cuts and holds.");
			break;
		case Family::kFoliage:
			ImGui::Text("Off by default (not yet confirmed against the reference). On: leaves and other cut-outs block light exactly where the game");
			ImGui::Text("  draws them (the texture's own detail and threshold, from a 1024 x 1024 copy of the leaf texture). Off: the old per-kernel rules.");
			break;
		case Family::kFur:
			ImGui::Text("On: fur is shadowed by the animal's body instead of its 16 - 32 fur layers (or by the innermost layer where no body lies");
			ImGui::Text("  under it). Off: every fur layer is traced with the old rules.");
			break;
		case Family::kBeyondLimit:
			ImGui::Text("On: characters past the 16 traced ones keep a shadow from simple capsules (the game's own ragdoll shapes), and a character");
			ImGui::Text("  that is dropped or added fades over half a second. Off: their shadow disappears at once under lamps.");
			break;
		case Family::kFogThisFrame:
			ImGui::Text("On: the fog's light shafts use this frame's shadows (no one-frame lag behind moving torches), and a light past the four the");
			ImGui::Text("  fog traces shares one shadow estimate instead of being unshadowed. Off: last frame's.");
			break;
		default:
			ImGui::Text("On: lamp shadows on water use this frame's water surface and the water's own lights. Off: last frame's surface and the");
			ImGui::Text("  lights of the bed below. Changing it the first time recompiles the water shaders.");
			break;
		}
	}
	const char* why = FamilyWhyNot(a_family);
	if (!why && a_family == Family::kFoliage) {
		// (R7) Running = the world records carry the new rule (Backend::ApplyAlphaRules); the counts of this application.
		const auto st = backend.GetAlphaRuleStatus();
		if ((st.families & RayTracingRT::kAlphaRuleWorld) == 0u)
			ImGui::TextWrapped("Status: running, idle: no frame was traced with it yet.");
		else
			ImGui::TextWrapped("Status: running: %u world cut-outs take the game's own test (%u on a 1024 x 1024 copy, %u still on a 256 x 256 copy: %u copies "
							   "waiting, %u not made (limit or error), %.0f MB; %u without a measured texture scale, %u without an instance this frame).",
				st.worldRecords, st.worldFine, st.worldCopies, st.finePending, st.fineRefused, static_cast<double>(st.fineBytes) / (1024.0 * 1024.0),
				st.worldDensityUnknown, st.worldNoInstance);
		return;
	}
	if (!why && a_family == Family::kFur) {
		const auto st = backend.GetAlphaRuleStatus();
		if ((st.families & RayTracingRT::kAlphaRuleFur) == 0u)
			ImGui::TextWrapped("Status: running, idle: no frame was traced with it yet.");
		else
			ImGui::TextWrapped("Status: running: %u fur shell groups (%u layers), %u shadowed by the body, %u by the innermost layer.", st.furGroups, st.furShells,
				st.furBody, st.furSolid);
		return;
	}
	if (!why && a_family == Family::kLightSelection) {
		// (R6) Running = this frame's point table came from the new selection (the header carries its bit); else why it waits.
		if (pointR6ThisFrame) {
			const auto& c = pointR6.Counts();
			ImGui::TextWrapped("Status: running: this frame's point lights are chosen by importance (%u valid, %u in the table, %u more in the shared shadow estimate, %u past both).",
				c.candidates, c.table, c.groupOnly, c.capLights);
		} else
			ImGui::TextWrapped("Status: running, idle this frame: no point light trace (no traced point light in view, or a loading screen).");
		return;
	}
	ImGui::TextWrapped("Status: %s.", why ? std::format("not running: {}", why).c_str() : "running");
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
		ImGui::Text("Off by default; low confidence. With Foliage on: the small copies of leaf textures keep the share of leaf in each");
		ImGui::Text("  smaller version (Castano), so distant trees do not thin out. The game's own drawing does not do this.");
	}
	DrawSpeculativeStatus(settings.SpeculativeLeafCoverage, Family::kFoliage, "Foliage");
	ImGui::Checkbox("Speculative: Split Bright and Dim Remainder", &settings.SpeculativeSplitRemainder);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Off by default; low confidence. With Light Selection on: the lights without their own shadow slot are split into a bright and");
		ImGui::Text("  a dim group, each with its own shadow estimate (one more ray per pixel).");
	}
	DrawSpeculativeStatus(settings.SpeculativeSplitRemainder, Family::kLightSelection, "Light Selection");
}
