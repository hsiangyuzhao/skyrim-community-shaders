#include "Utils/LightRegistry.h"

#include "Features/InverseSquareLighting.h"
#include "Features/InverseSquareLighting/Common.h"
#include "Features/Upscaling/WorldCamera.h"
#include "Globals.h"
#include "State.h"

// Lights the user turned off (Utils/LightSwitch.h): the light registry's side. The rules act on the list FrameLights hands out and on the one factor
// FillLightData multiplies in; the game's lights, references and saves are never written.

namespace Util::LightRegistry
{
	namespace
	{
		using LightKind::Identity;
		using LightKind::Kind;
		using LightKind::Record;

		constexpr const char* kListKey = "Lights Turned Off";
		constexpr const char* kNoSourceKey = "Lights Without a Source Brightness";
		constexpr const char* kStatusKey = "Status Glow Brightness";

		Record RecordOf(const RE::TESForm* a_form)
		{
			if (!a_form || LightKind::MadeByTheGame(a_form->GetFormID()))
				return {};
			const auto* file = a_form->GetFile(0);
			return file ? Record{ LightKind::LowerCase(file->GetFilename()), LightKind::LocalId(a_form->GetFormID()) } : Record{};
		}

		std::string_view NameOf(const RE::NiAVObject* a_node)
		{
			const char* name = a_node->name.c_str();
			return name ? name : "";
		}

		/// The node that tells a light from its neighbours on the same reference. Names here only say which light it is, never what it is.
		std::string NodeOf(const RE::NiLight* a_light, const RE::TESObjectREFR* a_owner, bool a_placed)
		{
			std::string chain;
			int depth = 0;
			for (const RE::NiAVObject* node = a_light; node && depth < 11; node = node->parent, ++depth) {
				const auto name = NameOf(node);
				if (name.starts_with("LP_"))
					return std::string(name);
				if (depth)
					chain += '<';
				chain += name;
				if (depth && node == a_owner->Get3D())
					break;
			}
			return a_placed ? std::string(LightKind::kPlacedNode) : chain;
		}

		Identity IdentityOf(const KindTable::Entry& a_entry)
		{
			const auto& facts = a_entry.facts;
			if (!a_entry.owner || facts.actor || facts.transient || !facts.readable)
				return {};
			Identity identity{ RecordOf(a_entry.owner), {} };
			if (!identity.Empty())
				identity.node = NodeOf(a_entry.niLight, a_entry.owner, facts.bodyless || facts.ownModel);
			return identity;
		}

		const RE::TESForm* SceneOf(const RE::TESObjectREFR* a_ref)
		{
			const auto* cell = a_ref ? a_ref->GetParentCell() : nullptr;
			if (cell && cell->IsInteriorCell())
				return cell;
			return a_ref ? a_ref->GetWorldspace() : nullptr;
		}

		std::string SceneName(const RE::TESForm* a_scene)
		{
			if (!a_scene)
				return {};
			const char* name = a_scene->GetName();
			if (!name || !*name)
				name = a_scene->GetFormEditorID();
			return name && *name ? name : std::format("{:08X}", a_scene->GetFormID());
		}

		struct LightType
		{
			bool pointLight = false;
			bool inverseSquare = false;
		};
		LightType TypeOf(const RE::BSLight* a_light)
		{
			LightType type;
			__try {
				type.pointLight = a_light->pointLight;
				type.inverseSquare = ISLCommon::RuntimeLightDataExt::Get(a_light->light.get())->flags.any(LightLimitFix::LightFlags::InverseSquare);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
			}
			return type;
		}

		std::string Text(const nlohmann::json& a_object, const char* a_key)
		{
			const auto it = a_object.find(a_key);
			return it != a_object.end() && it->is_string() ? it->get<std::string>() : std::string();
		}
		Record RecordFrom(const nlohmann::json& a_object, const char* a_plugin, const char* a_id)
		{
			const auto id = a_object.find(a_id);
			return { LightKind::LowerCase(Text(a_object, a_plugin)), id != a_object.end() && id->is_number_unsigned() ? id->get<std::uint32_t>() : 0u };
		}
	}

	// ---- settings ----

	void Registry::LoadSwitches(const nlohmann::json& a_section, bool a_fromFile)
	{
		if (a_section.is_object()) {
			// A section without a key says nothing about it (settings from before the list): what is there stays.
			if (const auto list = a_section.find(kListKey); list != a_section.end() && list->is_object()) {
				switches_.lights.clear();
				switches_.scenes.clear();
				if (const auto it = list->find("lights"); it != list->end() && it->is_array()) {
					for (const auto& item : *it) {
						if (!item.is_object())
							continue;
						LightKind::OffLight off;
						off.light = { RecordFrom(item, "plugin", "id"), Text(item, "node") };
						off.scene = RecordFrom(item, "placePlugin", "placeId");
						off.sceneName = Text(item, "place");
						off.name = Text(item, "name");
						off.kind = LightKind::FromKey(Text(item, "kind"));
						if (!off.light.Empty() && !switches_.Lists(off.light))
							switches_.lights.push_back(std::move(off));
					}
				}
				if (const auto it = list->find("places"); it != list->end() && it->is_array()) {
					for (const auto& item : *it) {
						if (!item.is_object())
							continue;
						LightKind::OffScene off{ RecordFrom(item, "plugin", "id"), LightKind::FromKey(Text(item, "kind")), Text(item, "place") };
						if (!off.scene.Empty() && LightKind::SceneKind(off.kind))
							switches_.scenes.push_back(std::move(off));
					}
				}
				const auto flag = [&](const char* a_key) {
					const auto it = list->find(a_key);
					return it != list->end() && it->is_boolean() && it->get<bool>();
				};
				switches_.noSourceOff = flag("noSourceEverywhere");
				switches_.skyFillOff = flag("skyFillEverywhere");
			}
			const auto number = [&](const char* a_key, float& io_value) {
				if (const auto it = a_section.find(a_key); it != a_section.end() && it->is_number())
					if (const float value = it->get<float>(); std::isfinite(value))
						io_value = std::clamp(value, 0.0f, LightKind::kMaxBrightness);
			};
			number(kNoSourceKey, switches_.noSourceBrightness);
			number(kStatusKey, switches_.statusBrightness);
			++switchesRevision_;
		}
		if (a_fromFile)
			NoteSwitchesSaved();
	}

	void Registry::SaveSwitches(nlohmann::json& o_section) const
	{
		auto lights = nlohmann::json::array();
		for (const auto& off : switches_.lights)
			lights.push_back({ { "plugin", off.light.reference.plugin }, { "id", off.light.reference.id }, { "node", off.light.node }, { "placePlugin", off.scene.plugin },
				{ "placeId", off.scene.id }, { "place", off.sceneName }, { "name", off.name }, { "kind", LightKind::KeyOf(off.kind) } });
		auto places = nlohmann::json::array();
		for (const auto& off : switches_.scenes)
			places.push_back({ { "plugin", off.scene.plugin }, { "id", off.scene.id }, { "place", off.sceneName }, { "kind", LightKind::KeyOf(off.kind) } });
		o_section[kListKey] = { { "lights", std::move(lights) }, { "places", std::move(places) }, { "noSourceEverywhere", switches_.noSourceOff },
			{ "skyFillEverywhere", switches_.skyFillOff } };
		o_section[kNoSourceKey] = switches_.noSourceBrightness;
		o_section[kStatusKey] = switches_.statusBrightness;
	}

	void Registry::NoteSwitchesSaved() const
	{
		savedSwitches_ = nlohmann::json::object();
		SaveSwitches(savedSwitches_);
	}

	bool Registry::SwitchesUnsaved() const
	{
		nlohmann::json now = nlohmann::json::object();
		SaveSwitches(now);
		return now != savedSwitches_;
	}

	void Registry::ResetSwitches()
	{
		switches_.noSourceOff = switches_.skyFillOff = false;
		switches_.noSourceBrightness = switches_.statusBrightness = 1.0f;
		++switchesRevision_;
	}

	void Registry::SetEditorSwitches(bool a_regularOff, bool a_inverseSquareOff)
	{
		switches_.regularFalloffOff = a_regularOff;
		switches_.inverseSquareOff = a_inverseSquareOff;
	}

	// ---- the lights ----

	bool Registry::SwitchesWork()
	{
		return globals::features::lightLimitFix.loaded && globals::features::inverseSquareLighting.loaded;
	}

	void Registry::UpdateLevels(const std::vector<RE::BSLight*>& a_lights)
	{
		const std::uint32_t frame = tickFrame_;
		const bool view = viewFrame_ != UINT32_MAX && frame - viewFrame_ <= 8u;
		const bool wanted = SwitchesWork() && (switches_.Any() || turnedOffByHand_ || view);
		// Lights that were lit before the rules came into force fade; lights that come later start where they belong.
		const bool alreadyLit = !levelsWanted_ && levelListFrame_ != UINT32_MAX && frame - levelListFrame_ <= 2u;
		levelsWanted_ = wanted;
		levelListFrame_ = frame;
		if (!wanted && levels_.empty())
			return;

		const double now = QpcSeconds();
		const float seconds = static_cast<float>(std::clamp(now - levelSeconds_, 0.0, 0.1));
		levelSeconds_ = now;
		auto& kinds = Kinds();
		if (wanted && (switches_.NeedsKinds() || view)) {
			bool black = false;
			{
				std::scoped_lock lock(gateMutex_);
				black = loadGate_.LoadingOpen() || loadGate_.BlackWindow(true, now * 1000.0, BlackWindowMs());
			}
			kinds.Prepare(a_lights, frame, black ? kBlackPrepareMs : kPrepareMs);
		}

		bool atRest = true;
		for (auto* light : a_lights) {
			const auto* entry = kinds.At(light, frame);
			if (!entry)
				continue;
			auto& level = levels_[light];
			if (level.frame == frame && level.niLight == entry->niLight)
				continue;  // in both engine lists
			const bool fresh = level.niLight != entry->niLight || level.owner != entry->owner;
			if (fresh) {
				level = {};
				level.niLight = entry->niLight;
				level.owner = entry->owner;
				level.identity = IdentityOf(*entry);
				level.scene = RecordOf(SceneOf(entry->owner));
			}
			if (fresh || level.revision != switchesRevision_) {
				level.revision = switchesRevision_;
				level.listed = switches_.Lists(level.identity);
				level.sceneKindsOff = switches_.KindsOff(level.scene);
			}
			level.frame = frame;
			LightKind::LightView in;
			in.kind = entry->kind;
			in.undecided = entry->kind == Kind::Unknown && !entry->facts.actor;
			in.projected = entry->facts.projected;
			if (switches_.regularFalloffOff || switches_.inverseSquareOff) {
				const auto type = TypeOf(light);
				in.pointLight = type.pointLight;
				in.inverseSquare = type.inverseSquare;
			}
			in.single = level.listed || level.byHand;
			in.sceneKindsOff = level.sceneKindsOff;
			level.verdict = wanted ? LightKind::Judge(switches_, in) : LightKind::Verdict{};
			level.fade.Step(level.verdict, fresh && !alreadyLit, seconds);
			atRest &= level.fade.Value() == 1.0f;
		}
		turnedOffByHand_ = false;
		std::erase_if(levels_, [&](const auto& a_level) {
			if (frame - a_level.second.frame > 60u)
				return true;
			turnedOffByHand_ |= a_level.second.byHand;
			return false;
		});
		if (!wanted && atRest)
			levels_.clear();
	}

	void Registry::DropTurnedOff(std::vector<RE::BSLight*>& io_lights) const
	{
		if (levels_.empty())
			return;
		std::erase_if(io_lights, [&](const RE::BSLight* a_light) { return UserLevel(a_light) == 0.0f; });
	}

	float Registry::UserLevel(const RE::BSLight* a_light) const
	{
		if (levels_.empty())
			return 1.0f;
		const auto it = levels_.find(a_light);
		return it != levels_.end() && it->second.frame == levelListFrame_ ? it->second.fade.Value() : 1.0f;
	}

	void Registry::PrepareKindsDuringLoading(const std::vector<RE::BSLight*>& a_lights, double a_ms)
	{
		if (!SwitchesWork() || !switches_.NeedsKinds())
			return;
		auto& kinds = Kinds();
		kinds.Prepare(a_lights, tickFrame_, a_ms);
		const auto cost = kinds.GetCost();
		if (cost.lastMs > 1.0)
			logger::info("[LightRegistry] Light kinds behind the loading screen: {:.2f} ms ({:.2f} ms since it opened), {} base objects, {} things that give light, {} references waiting for 3D",
				cost.lastMs, cost.loadMs, cost.objects, cost.sources, cost.waiting);
	}

	// ---- the page ----

	void Registry::SceneLights(std::vector<SceneLight>& o_lights)
	{
		Tick();
		viewFrame_ = tickFrame_;
		o_lights.clear();
		static thread_local std::vector<RE::BSLight*> lights;
		static thread_local std::unordered_set<const RE::BSLight*> seen;
		lights.clear();
		seen.clear();
		if (!SwitchesWork() || !CollectLists(&lights))
			return;
		auto& kinds = Kinds();
		for (auto* light : lights) {
			const auto* entry = kinds.At(light, tickFrame_);
			if (!entry || !seen.insert(light).second)
				continue;
			SceneLight out;
			out.light = light;
			out.niLight = entry->niLight;
			out.owner = entry->owner;
			out.kind = entry->kind;
			out.facts = entry->facts;
			if (const auto it = levels_.find(light); it != levels_.end() && it->second.niLight == entry->niLight) {
				out.why = it->second.verdict.why;
				out.gaveUp = it->second.fade.GaveUp();
				out.listed = it->second.listed;
				out.byHand = it->second.byHand;
				out.lasting = !it->second.identity.Empty();
			}
			o_lights.push_back(std::move(out));
		}
	}

	void Registry::TurnLight(const RE::BSLight* a_light, bool a_off, std::string a_name)
	{
		const auto it = levels_.find(a_light);
		if (it == levels_.end())
			return;
		auto& level = it->second;
		if (level.identity.Empty()) {
			level.byHand = a_off;
			turnedOffByHand_ |= a_off;
			return;
		}
		std::erase_if(switches_.lights, [&](const LightKind::OffLight& a_item) { return a_item.light == level.identity; });
		if (a_off) {
			const auto* entry = kinds_.Find(a_light, level.niLight, level.owner);
			switches_.lights.push_back({ level.identity, level.scene, SceneName(SceneOf(level.owner)), std::move(a_name), entry ? entry->kind : Kind::Unknown });
		}
		++switchesRevision_;
	}

	void Registry::TurnKindHere(Kind a_kind, bool a_off)
	{
		const auto* scene = SceneOf(RE::PlayerCharacter::GetSingleton());
		const auto record = RecordOf(scene);
		if (record.Empty() || !LightKind::SceneKind(a_kind))
			return;
		std::erase_if(switches_.scenes, [&](const LightKind::OffScene& a_item) { return a_item.kind == a_kind && a_item.scene == record; });
		if (a_off)
			switches_.scenes.push_back({ record, a_kind, SceneName(scene) });
		++switchesRevision_;
	}

	Registry::Place Registry::CurrentPlace() const
	{
		const auto* scene = SceneOf(RE::PlayerCharacter::GetSingleton());
		return { RecordOf(scene), SceneName(scene) };
	}

	Registry::OffState Registry::StateOf(const LightKind::OffLight& a_off) const
	{
		for (const auto& [light, level] : levels_) {
			if (level.identity != a_off.light)
				continue;
			const auto* entry = kinds_.Find(light, level.niLight, level.owner);
			return entry && entry->facts.projected ? OffState::Projected : OffState::Off;
		}
		if (!RE::TESDataHandler::GetSingleton()->LookupModByName(a_off.light.reference.plugin))
			return OffState::NotFound;
		return a_off.scene.id == 0 || a_off.scene != RecordOf(SceneOf(RE::PlayerCharacter::GetSingleton())) ? OffState::Elsewhere : OffState::NotHere;
	}
}
