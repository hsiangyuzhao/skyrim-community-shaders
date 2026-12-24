#include "Features/InverseSquareLighting/LightEditor.h"
#include "Features/LightLimitFix.h"
#include "Menu.h"
#include "State.h"

namespace
{
	using LightKind::Group;
	using LightKind::Kind;
	using Registry = Util::LightRegistry::Registry;
	using Why = LightKind::Verdict::Why;

	constexpr std::array<const char*, static_cast<std::size_t>(Kind::Count)> kKindNames = { "Not Recognised", "Light Spell", "Spell in the Hand, Ward", "Torch, Lantern in the Hand",
		"Weapon or Equipment Glow", "Status Glow", "Projectile, Explosion, Hazard", "Window Fill (on the Window)", "Flame Fixture", "Lit Window, Outside", "Other Glowing Object",
		"Sun Beam", "Window Fill (Placed)", "Sky Fill", "Fill of a Flame", "Fill of a Glowing Object", "Without a Source" };
	constexpr std::array<const char*, static_cast<std::size_t>(Group::Count)> kGroupNames = { "All Groups", "Sun and Windows", "Flames and Fixtures", "Other Glowing Objects",
		"Torches and Light Spells", "Spells and Projectiles", "Status Glows", "Lights Without a Source", "Lit Windows, Outside" };
	constexpr const char* kProjectedText = "A shadow light of the game: it may draw a shadow map for it. Turning such lights off is not supported yet.";

	const char* KindName(Kind a_kind) { return kKindNames[static_cast<std::size_t>(a_kind)]; }
	template <class Light>
	const char* KindName(const Light& a_light)
	{
		if (a_light.kind != Kind::Unknown)
			return KindName(a_light.kind);
		if (a_light.facts.actor)
			return "On a Character (Not Recognised)";
		return a_light.gaveUp ? "Not Recognised" : "Identifying...";
	}

	template <class Light>
	const char* StateName(const Light& a_light)
	{
		if (a_light.facts.projected && a_light.why == Why::On && a_light.brightness > 0.0f)
			return a_light.listed ? "On: shadow light, listed but not supported yet" : "On: shadow light";
		switch (a_light.why) {
		case Why::Single:
			return "Off";
		case Why::Scene:
			return "Off: its kind, here";
		case Why::Everywhere:
			return "Off: its kind, whole game";
		case Why::Editor:
			return "Off: editor";
		case Why::Waiting:
			return a_light.gaveUp ? "On" : "Identifying...";
		default:
			return a_light.brightness <= 0.0f ? "Off: brightness 0" : a_light.brightness != 1.0f ? "On, brightness changed" : "On";
		}
	}

	void Tip(const char* a_text)
	{
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::Text("%s", a_text);
	}

	/// The nearest flame and glow, and a light or window if there is one; whatever the light's kind is and however far they are.
	std::string Nearest(const LightKind::Surroundings& a_around)
	{
		if (!a_around.known)
			return "looking...";
		constexpr float reach = LightKind::SourceTable::kShownReach;
		std::string text;
		const auto add = [&](const char* a_name, float a_distance, bool a_always) {
			if (a_distance < 0.0f && !a_always)
				return;
			text += text.empty() ? "" : ", ";
			text += a_distance < 0.0f ? std::format("no {} within {:.0f}", a_name, reach) : std::format("{} {:.0f}", a_name, a_distance);
		};
		add("flame", a_around.flame, true);
		add("glow", a_around.glow, true);
		add("light on an object", a_around.lit, false);
		add("lit window", a_around.pane, false);
		return text;
	}

	/// What a light hangs on, by the best name there is.
	std::string HangsOn(const Registry::SceneLight& a_light, RE::TESBoundObject* a_base)
	{
		if (!a_light.owner)
			return "nothing (a spell or an effect)";
		if (a_light.facts.bodyless)
			return "nothing (placed on its own)";
		std::string name = a_base ? clib_util::editorID::get_editorID(a_base) : std::string();
		if (name.empty() && a_base && a_base->GetName())
			name = a_base->GetName();
		if (const auto* model = name.empty() && a_base ? a_base->As<RE::TESModel>() : nullptr; model && model->GetModel()) {
			const std::string_view path = model->GetModel();
			name = path.substr(path.find_last_of("\\/") + 1);
		}
		return name.empty() ? std::format("{:08X}", a_light.owner->GetFormID()) : name;
	}
}

void LightEditor::DrawSettings()
{
	drawnFrame = globals::state->frameCount;

	DrawSwitches();
	DrawEditor();
}

void LightEditor::DrawSwitches()
{
	auto& registry = Registry::Get();
	ImGui::SeparatorText("Lights Turned Off");
	const bool works = Registry::SwitchesWork();
	if (!registry.OnWorldThread()) {
		ImGui::TextUnformatted("Not shown on the loading screen.");
		return;
	}
	if (!works)
		ImGui::TextWrapped("Not running: Light Limit Fix is not loaded, so the game lights the scene by itself. Your settings here are kept.");
	ImGui::BeginDisabled(!works);

	const auto& switches = registry.Switches();
	if (registry.SwitchesUnsaved())
		ImGui::TextColored({ 1.0f, 0.75f, 0.2f, 1.0f }, "Changes to the lights turned off are not saved yet: use Save Settings to keep them.");

	const auto slider = [&](const char* a_label, float LightKind::Switches::* a_member, const char* a_tip) {
		float value = switches.*a_member;
		if (ImGui::SliderFloat(a_label, &value, 0.0f, LightKind::kMaxBrightness, "%.2f", ImGuiSliderFlags_AlwaysClamp))
			registry.EditSwitches([&](auto& a_switches) { a_switches.*a_member = value; });
		Tip(a_tip);
	};
	slider("Lights Without a Source Brightness", &LightKind::Switches::noSourceBrightness,
		"Lights placed in the open with no flame, lamp, window or glowing object within about three metres.\n1 = as the mods made them, 0 = off.");
	slider("Status Glow Brightness", &LightKind::Switches::statusBrightness,
		"The coloured light on a character that is hit, burning, frozen or healed, a creature's own light, and glowing weapons and equipment.\n"
		"Torches, lanterns in the hand and light spells are not among them, nor is a light on a character that could not be recognised.\n"
		"1 = as the mods made them, 0 = off.");

	const auto everywhere = [&](const char* a_label, bool LightKind::Switches::* a_member, const char* a_tip) {
		bool value = switches.*a_member;
		if (ImGui::Checkbox(a_label, &value))
			registry.EditSwitches([&](auto& a_switches) { a_switches.*a_member = value; });
		Tip(a_tip);
	};
	everywhere("Turn Off Lights Without a Source in the Whole Game", &LightKind::Switches::noSourceOff,
		"Shadow lights of the game stay on (not supported yet).");
	everywhere("Turn Off Sky Fill Lights in the Whole Game", &LightKind::Switches::skyFillOff,
		"Lights that take the sky's colour with no window near them, mostly in caves and ruins with a hole in the roof.\n"
		"Shadow lights of the game stay on (not supported yet).");

	DrawPlace();
	DrawTurnedOff();
	ImGui::EndDisabled();
	DrawLights(works);  // (the editor below picks its light here, also without Light Limit Fix)
	ImGui::Spacing();
}

void LightEditor::DrawPlace()
{
	auto& registry = Registry::Get();
	const auto place = registry.CurrentPlace();
	if (!ImGui::TreeNodeEx("Kinds in This Place", ImGuiTreeNodeFlags_None, "Kinds in This Place: %s", place.name.empty() ? "?" : place.name.c_str()))
		return;
	std::array<int, static_cast<std::size_t>(Kind::Count)> count{}, projected{};
	for (const auto& light : lights) {
		++count[static_cast<std::size_t>(light.kind)];
		projected[static_cast<std::size_t>(light.kind)] += light.facts.projected ? 1 : 0;
	}
	const std::uint32_t off = registry.Switches().KindsOff(place.record);
	if (ImGui::BeginTable("##kindshere", 4, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit)) {
		ImGui::TableSetupColumn("Off Here");
		ImGui::TableSetupColumn("Kind");
		ImGui::TableSetupColumn("Lights Now");
		ImGui::TableSetupColumn("Not Affected (Shadow Lights)");
		ImGui::TableHeadersRow();
		for (std::size_t k = 0; k < count.size(); ++k) {
			const auto kind = static_cast<Kind>(k);
			bool isOff = (off & LightKind::Switches::Bit(kind)) != 0;
			if (!LightKind::SceneKind(kind) || (!count[k] && !isOff))
				continue;
			ImGui::TableNextRow();
			ImGui::PushID(static_cast<int>(k));
			ImGui::TableNextColumn();
			ImGui::BeginDisabled(place.record.Empty());
			if (ImGui::Checkbox("##off", &isOff))
				registry.TurnKindHere(kind, isOff);
			ImGui::EndDisabled();
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(KindName(kind));
			ImGui::TableNextColumn();
			ImGui::Text("%d", count[k]);
			ImGui::TableNextColumn();
			ImGui::Text("%d", projected[k]);
			ImGui::PopID();
		}
		ImGui::EndTable();
	}
	ImGui::TextWrapped("A place is one interior, or outdoors the whole world space (a walled city is one of its own).");
	ImGui::TreePop();
}

bool LightEditor::Filter::Shows(const LightInfo& a_light) const
{
	const auto& facts = a_light.facts;
	const auto choice = [](int a_choice, bool a_value) { return a_choice == 0 || (a_choice == 1) == a_value; };
	const float radius = facts.radius;
	return (group == 0 || static_cast<int>(LightKind::GroupOf(a_light.kind, facts.ownModel)) == group) &&
	       (kind == 0 || static_cast<int>(a_light.kind) == kind) && choice(followsSky, facts.followsSky) && choice(flickers, facts.flickers) &&
	       choice(off, a_light.why != Why::On && a_light.why != Why::Waiting) && radius >= reach[0] && (reach[1] >= 4096.0f || radius <= reach[1]);
}

void LightEditor::DrawLights(bool a_works)
{
	if (!ImGui::TreeNodeEx("Lights Here"))
		return;
	auto& registry = Registry::Get();
	ImGui::Combo("Group", &filter.group, kGroupNames.data(), static_cast<int>(kGroupNames.size()));
	if (ImGui::BeginCombo("Kind", filter.kind ? kKindNames[filter.kind] : "All Kinds")) {
		for (int k = 0; k < static_cast<int>(kKindNames.size()); ++k)
			if (ImGui::Selectable(k ? kKindNames[k] : "All Kinds", filter.kind == k))
				filter.kind = k;
		ImGui::EndCombo();
	}
	ImGui::Combo("Follows the Sky", &filter.followsSky, "Any\0Yes\0No\0");
	ImGui::Combo("Flickers", &filter.flickers, "Any\0Yes\0No\0");
	ImGui::Combo("Turned Off", &filter.off, "Any\0Yes\0No\0");
	ImGui::DragFloatRange2("Reach (Units)", &filter.reach[0], &filter.reach[1], 8.0f, 0.0f, 4096.0f, "%.0f", filter.reach[1] >= 4096.0f ? "no limit" : "%.0f");
	int selectedSort = static_cast<int>(sortOption);
	if (ImGui::Combo("Sort By", &selectedSort, SortOptionLabels, static_cast<int>(SortOption::Count)))
		sortOption = static_cast<SortOption>(selectedSort);

	static thread_local std::vector<const LightInfo*> rows;
	rows.clear();
	for (const auto& light : lights)
		if (filter.Shows(light))
			rows.push_back(&light);
	ImGui::Text("%d of %d lights", static_cast<int>(rows.size()), static_cast<int>(lights.size()));
	const auto looking = registry.LookingAround();
	ImGui::TextDisabled("Looking around: %u loaded references in %u frames, %u give light, %u still loading", looking.roundReferences, looking.roundFrames, looking.table.references,
		looking.table.waiting);

	if (ImGui::BeginTable("##lights", 8, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX, { 0.0f, 320.0f })) {
		ImGui::TableSetupScrollFreeze(0, 1);
		for (const char* name : { "Off", "Light", "Hangs On", "Kind", "Reach", "From You", "Nearest to It (Units)", "State" })
			ImGui::TableSetupColumn(name);
		ImGui::TableHeadersRow();
		ImGuiListClipper clipper;
		clipper.Begin(static_cast<int>(rows.size()));
		while (clipper.Step()) {
			for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
				const auto& light = *rows[i];
				ImGui::PushID(i);
				ImGui::TableNextRow();
				ImGui::TableNextColumn();
				bool off = light.listed || light.byHand;
				const bool single = LightKind::SingleKind(light.kind);
				ImGui::BeginDisabled(!a_works || (!off && (light.facts.projected || !single)));
				if (ImGui::Checkbox("##off", &off))
					registry.TurnLight(light.light, off, light.name);
				ImGui::EndDisabled();
				if (light.facts.projected)
					Tip(kProjectedText);
				else if (!single)
					Tip("Gone too soon to turn off one by one: use Status Glow Brightness.");
				else if (!light.lasting)
					Tip("Made for the moment (a spell, a script, something carried): off until it is gone, not saved.");
				ImGui::TableNextColumn();
				if (ImGui::Selectable(GetLightName(light).c_str(), light == selected, ImGuiSelectableFlags_None))
					selected = light;
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(light.on.c_str());
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(KindName(light));
				ImGui::TableNextColumn();
				ImGui::Text("%.0f", light.facts.radius);
				ImGui::TableNextColumn();
				ImGui::Text("%.0f", light.distance);
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(Nearest(registry.NearestTo(light.position)).c_str());
				ImGui::TableNextColumn();
				ImGui::TextUnformatted(StateName(light));
				ImGui::PopID();
			}
		}
		ImGui::EndTable();
	}
	ImGui::TreePop();
}

void LightEditor::DrawTurnedOff()
{
	auto& registry = Registry::Get();
	const auto& switches = registry.Switches();
	if (!ImGui::TreeNodeEx("Turned Off List", ImGuiTreeNodeFlags_None, "Turned Off: %d lights, %d kinds in a place", static_cast<int>(switches.lights.size()),
			static_cast<int>(switches.scenes.size())))
		return;
	if (ImGui::Button("Turn Every Light Back On"))
		registry.TurnAllOn();
	Tip("This list, the two switches for the whole game above, lights turned off for the moment, and a brightness of 0 (back to 1).");
	int gone = -1;
	if (ImGui::BeginTable("##off", 5, ImGuiTableFlags_Borders | ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_ScrollY, { 0.0f, 240.0f })) {
		for (const char* name : { "", "Place", "Light", "Kind", "State" })
			ImGui::TableSetupColumn(name);
		ImGui::TableHeadersRow();
		const auto row = [&](int a_index, const std::string& a_place, const std::string& a_name, Kind a_kind, const char* a_state) {
			ImGui::PushID(a_index);
			ImGui::TableNextRow();
			ImGui::TableNextColumn();
			if (ImGui::SmallButton("Turn On"))
				gone = a_index;
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(a_place.c_str());
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(a_name.c_str());
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(KindName(a_kind));
			ImGui::TableNextColumn();
			ImGui::TextUnformatted(a_state);
			ImGui::PopID();
		};
		int index = 0;
		for (const auto& off : switches.scenes)
			row(index++, off.sceneName, "all of this kind", off.kind, "");
		for (const auto& off : switches.lights) {
			using State = LightKind::OffState;
			const auto state = registry.StateOf(off);
			row(index++, off.sceneName, off.name, off.kind,
				state == State::Off       ? "off" :
				state == State::Projected ? "on: it has a shadow map of the game now (not supported yet)" :
				state == State::NotNearby ? "not nearby" :
				state == State::NotFound  ? "not found: its object is not here or carries no such light (another lighting mod?)" :
				state == State::NotWorking ? "no effect: Light Limit Fix is not loaded" :
				                            "its plugin is not active");
		}
		ImGui::EndTable();
	}
	if (gone >= 0)
		registry.EditSwitches([&](auto& a_switches) {
			const int scenes = static_cast<int>(a_switches.scenes.size());
			if (gone < scenes)
				a_switches.scenes.erase(a_switches.scenes.begin() + gone);
			else
				a_switches.lights.erase(a_switches.lights.begin() + (gone - scenes));
		});
	ImGui::TreePop();
}

void LightEditor::DrawEditor()
{
	ImGui::SeparatorText("Light Editor");
	ImGui::Checkbox("Enable Light Editor", &enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text(
			"Allows for modifying lights in real-time to preview changes. "
			"Changes cannot be saved directly and it is not intended for gameplay use.");
	}

	if (!enabled)
		return;

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	ImGui::Checkbox("Disable Regular Falloff Lights", &disableRegularLights);
	ImGui::Checkbox("Disable Inverse Square Falloff Lights", &disableInvSqLights);

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (!selected.isSelected) {
		ImGui::TextWrapped("Select a light in Lights Here above to change it.");
		return;
	}
	if (!selected.editable) {
		ImGui::TextWrapped("%s: spot lights cannot be changed here.", GetLightName(selected).c_str());
		return;
	}

	if (selected.isRef || selected.isAttached) {
		ImGui::Text("Owner: 0x%08X | %s", selected.id, displayInfo.ownerEditorId.c_str());
		ImGui::Text("Owner last edited by: %s", displayInfo.ownerLastEditedBy.c_str());
		ImGui::Text("Base Object: 0x%08X | %s", displayInfo.baseObjectFormId, selected.name.c_str());
		ImGui::Text("LIGH: 0x%08X | %s", displayInfo.lighFormId, displayInfo.lighEditorId.c_str());
		ImGui::Text("Cell: %s", displayInfo.cellEditorId.c_str());
	} else {
		ImGui::Text("Memory Address: %p", selected.ptr);
		ImGui::Text("NiLight Name: %s", selected.name.c_str());
	}

	ImGui::Spacing();
	ImGui::Separator();
	ImGui::Spacing();

	if (ImGui::Button("Revert Changes")) {
		current = original;
		current.pos = { 0, 0, 0 };
		waitFrames = 1;
	}

	ImGui::Spacing();
	ImGui::Spacing();

	ImGui::CheckboxFlags("Inverse Square Light", reinterpret_cast<uint32_t*>(&current.data.flags), static_cast<uint32_t>(LightLimitFix::LightFlags::InverseSquare));
	ImGui::CheckboxFlags("Linear Light", reinterpret_cast<uint32_t*>(&current.data.flags), static_cast<uint32_t>(LightLimitFix::LightFlags::Linear));

	ImGui::Spacing();
	ImGui::Spacing();

	ImGui::ColorEdit3("Color", &current.data.diffuse.red);
	ImGui::SliderFloat("Intensity", &current.data.fade, 0.01f, 16.f, "%.3f");

	const auto isInvSq = current.data.flags.any(LightLimitFix::LightFlags::InverseSquare);

	if (isInvSq)
		ImGui::BeginDisabled();
	ImGui::SliderFloat("Radius", &current.data.radius, 2.f, 8096.f, "%.0f");
	if (isInvSq)
		ImGui::EndDisabled();

	if (isInvSq) {
		ImGui::SliderFloat("Size", &current.data.size, 0.01f, 10.0f, "%.3f");
		ImGui::SliderFloat("Cutoff", &current.data.cutoffOverride, 0.01f, 1.f, "%.3f", ImGuiSliderFlags_AlwaysClamp);
	}

	ImGui::Spacing();
	ImGui::Spacing();

	if (!selected.isOther && current.data.lighFormId != 0) {
		ImGui::Text("X: %.2f, Y: %.2f, Z: %.2f", displayInfo.pos.x, displayInfo.pos.y, displayInfo.pos.z);
		ImGui::Spacing();
		ImGui::SliderFloat3("Position Offset", &current.pos.x, -500.f, 500.f, "%.0f");

		ImGui::Spacing();
		ImGui::Spacing();

		auto* flags = reinterpret_cast<uint32_t*>(&current.tesFlags);
		ImGui::Spacing();
		ImGui::Text("Light Flags");
		ImGui::CheckboxFlags("Dynamic", flags, static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kDynamic));
		ImGui::CheckboxFlags("Negative", flags, static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kNegative));
		ImGui::CheckboxFlags("Flicker", flags, static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kFlicker));
		ImGui::CheckboxFlags("Flicker Slow", flags, static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kFlickerSlow));
		ImGui::CheckboxFlags("Pulse", flags, static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kPulse));
		ImGui::CheckboxFlags("Pulse Slow", flags, static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kPulseSlow));
		ImGui::CheckboxFlags("Hemi Shadow", flags, static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kHemiShadow));
		ImGui::CheckboxFlags("Omni Shadow", flags, static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kOmniShadow));
		ImGui::CheckboxFlags("Portal Strict", flags, static_cast<uint32_t>(RE::TES_LIGHT_FLAGS::kPortalStrict));
	}
}

std::string LightEditor::GetLightName(const LightInfo& lightInfo)
{
	if (lightInfo.isRef)
		return fmt::format("0x{:08X} - {}", lightInfo.id, lightInfo.name.c_str());
	if (lightInfo.isAttached)
		return fmt::format("0x{:08X}|{} - {}", lightInfo.id, lightInfo.index, lightInfo.name.c_str());
	return fmt::format("{:p} - {}", lightInfo.ptr, lightInfo.name.c_str());
}

void LightEditor::GatherLights()
{
	if (!Menu::GetSingleton()->ShouldSwallowInput() || (!enabled && globals::state->frameCount - drawnFrame > 4u))
		return;

	if (waitFrames > 0) {
		waitFrames--;
		return;
	}

	bool foundSelected = false;
	lights.clear();
	lightsAttached.clear();
	const auto playerPos = RE::PlayerCharacter::GetSingleton()->GetPosition();

	static thread_local std::vector<Registry::SceneLight> sceneLights;
	Registry::Get().SceneLights(sceneLights);
	for (const auto& scene : sceneLights) {
		auto* niLight = scene.niLight;
		auto* refr = scene.owner;
		if (refr && refr->IsDisabled())
			continue;

		LightInfo info;
		info.light = scene.light;
		info.kind = scene.kind;
		info.facts = scene.facts;
		info.why = scene.why;
		info.brightness = scene.brightness;
		info.gaveUp = scene.gaveUp;
		info.listed = scene.listed;
		info.byHand = scene.byHand;
		info.lasting = scene.lasting;
		info.ptr = niLight;
		RE::TESObjectLIGH* ligh = nullptr;
		if (refr) {
			if (auto* objRef = refr->GetObjectReference()) {
				if (objRef->GetFormType() == RE::FormType::Light)
					ligh = objRef->As<RE::TESObjectLIGH>();
				info.id = refr->GetFormID();
				info.name = clib_util::editorID::get_editorID(objRef);
				info.on = HangsOn(scene, objRef);
				info.index = lightsAttached[refr]++;
			}
		}
		if (info.on.empty())
			info.on = HangsOn(scene, nullptr);
		info.isRef = ligh != nullptr;

		if (const auto formId = ISLCommon::RuntimeLightDataExt::Get(niLight)->lighFormId; !info.isRef && formId != 0)
			if (auto* form = RE::TESForm::LookupByID(formId))
				ligh = form->As<RE::TESObjectLIGH>();

		info.editable = !(ligh && ligh->data.flags.any(RE::TES_LIGHT_FLAGS::kSpotlight, RE::TES_LIGHT_FLAGS::kSpotShadow));
		info.isOther = ligh == nullptr;
		info.isAttached = refr && !info.isRef && !info.isOther;
		if (info.isRef) {
			info.position = refr->GetPosition();
		} else {
			info.position = niLight->parent ? niLight->parent->world.translate : niLight->world.translate;
			if (info.isOther)
				info.name = niLight->name;
		}
		info.distance = info.position.GetDistance(playerPos);
		info.isSelected = selected == info;
		if (info.isSelected && !foundSelected) {
			foundSelected = true;
			selected = info;
			if (enabled && info.editable)
				UpdateSelectedLight(refr, ligh, niLight);
		}
		lights.push_back(std::move(info));
	}

	if (!foundSelected) {
		previous = selected;
		selected = {};
	}

	SortLights();
}

void LightEditor::UpdateSelectedLight(RE::TESObjectREFR* refr, RE::TESObjectLIGH* ligh, RE::NiLight* niLight)
{
	const auto runtimeData = ISLCommon::RuntimeLightDataExt::Get(niLight);
	auto tesFlags = ligh ? &ligh->data.flags : nullptr;

	if (previous != selected) {
		original.tesFlags = tesFlags ? static_cast<ISLCommon::TES_LIGHT_FLAGS_EXT>(tesFlags->underlying()) : static_cast<ISLCommon::TES_LIGHT_FLAGS_EXT>(0);
		original.data = *runtimeData;
		original.pos = selected.isRef ? refr->GetPosition() : niLight->parent->local.translate;
		current = original;
		current.pos = { 0, 0, 0 };
		previous = selected;
	}

	runtimeData->diffuse = current.data.diffuse;
	runtimeData->fade = current.data.fade;

	if (current.data.flags.any(LightLimitFix::LightFlags::InverseSquare)) {
		current.data.radius = runtimeData->radius;
		runtimeData->cutoffOverride = std::clamp(current.data.cutoffOverride, 0.01f, 1.0f);
		runtimeData->size = std::clamp(current.data.size, 0.1f, 50.0f);
	} else {
		runtimeData->radius = current.data.radius;
		runtimeData->cutoffOverride = current.data.cutoffOverride;
	}

	if (selected.isRef) {
		const auto currentPos = refr->GetPosition();
		const auto newPos = original.pos + current.pos;
		if (currentPos != newPos) {
			refr->SetPosition(newPos);
			waitFrames = 1;
		}
		displayInfo.pos = newPos;
	} else if (selected.isAttached) {
		const auto currentPos = niLight->parent->local.translate;
		const auto newPos = original.pos + current.pos;
		if (currentPos != newPos) {
			niLight->parent->local.translate = newPos;
			RE::NiUpdateData updateData;
			niLight->parent->Update(updateData);
			waitFrames = 1;
		}
		displayInfo.pos = newPos;
	}

	if (!selected.isOther && refr && tesFlags && current.tesFlags.underlying() != tesFlags->underlying()) {
		*tesFlags = static_cast<RE::TES_LIGHT_FLAGS>(current.tesFlags.underlying());
		refr->Disable();
		refr->Enable(false);
		waitFrames = 1;
	}

	if (current.data.flags.any(LightLimitFix::LightFlags::InverseSquare))
		runtimeData->flags.set(LightLimitFix::LightFlags::InverseSquare);
	else
		runtimeData->flags.reset(LightLimitFix::LightFlags::InverseSquare);

	if (current.data.flags.any(LightLimitFix::LightFlags::Linear))
		runtimeData->flags.set(LightLimitFix::LightFlags::Linear);
	else
		runtimeData->flags.reset(LightLimitFix::LightFlags::Linear);

	displayInfo.ownerFormId = refr ? refr->GetFormID() : 0;
	displayInfo.ownerEditorId = refr ? clib_util::editorID::get_editorID(refr) : "Unknown";
	displayInfo.baseObjectFormId = refr && refr->GetBaseObject() ? refr->GetBaseObject()->formID : 0;
	displayInfo.ownerLastEditedBy = refr && refr->GetDescriptionOwnerFile() ? refr->GetDescriptionOwnerFile()->fileName : "Unknown";
	displayInfo.cellEditorId = refr && refr->GetParentCell() ? refr->GetParentCell()->GetFormEditorID() : "Unknown";
	displayInfo.lighFormId = ligh ? ligh->GetFormID() : 0;
	displayInfo.lighEditorId = ligh ? clib_util::editorID::get_editorID(ligh) : "Unknown";
}

void LightEditor::SortLights()
{
	switch (sortOption) {
	case SortOption::Distance:
		std::ranges::sort(lights, {}, &LightInfo::distance);
		break;
	case SortOption::FormID:
		std::ranges::sort(lights, [](const LightInfo& a, const LightInfo& b) {
			return (a.id * 10 + a.index) < (b.id * 10 + b.index);
		});
		break;
	case SortOption::EditorID:
		std::ranges::sort(lights, [](const LightInfo& a, const LightInfo& b) {
			return a.name < b.name;
		});
		break;
	case SortOption::None:
	default:
		break;
	}
}