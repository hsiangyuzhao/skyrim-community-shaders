#include "Utils/LightRegistry.h"
#include "Utils/LightSwitchFile.h"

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

		Record RecordOf(const RE::TESForm* a_form)
		{
			const auto* file = a_form ? a_form->GetFile(0) : nullptr;
			return file ? LightKind::RecordFrom(file->GetFilename(), a_form->GetFormID()) : Record{};
		}

		std::string NodeOf(const RE::NiLight* a_light, const RE::TESObjectREFR* a_owner, bool a_placed)
		{
			std::array<std::string_view, 11> names;
			std::size_t count = 0;
			const auto* root = a_owner->Get3D();
			for (const RE::NiAVObject* node = a_light; node && count < names.size(); node = node->parent) {
				const char* name = node->name.c_str();
				names[count++] = name ? name : "";
				if (node == root)
					break;
			}
			return LightKind::NodeFrom({ names.data(), count }, a_placed);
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
			return name && *name ? LightKind::Savable(name) : std::format("{:08X}", a_scene->GetFormID());
		}

		struct Description
		{
			Identity identity;
			Record scene;
			std::string sceneName;
		};
		__declspec(noinline) void DescribeUnsafe(const KindTable::Entry& a_entry, Description& o)
		{
			o.identity = IdentityOf(a_entry);
			const auto* scene = SceneOf(a_entry.owner);
			o.scene = RecordOf(scene);
			o.sceneName = SceneName(scene);
		}
		/// False: the owner's memory does not read (see LightKinds.cpp); the light then has no identity.
		bool Describe(const KindTable::Entry* a_entry, Description* o_description)
		{
			__try {
				DescribeUnsafe(*a_entry, *o_description);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// The active plugins by the name records have for them. The load order does not change while the game runs.
		const RE::TESFile* ActivePlugin(const std::string& a_key)
		{
			static const auto plugins = [] {
				std::unordered_map<std::string, const RE::TESFile*> found;
				for (const auto* file : RE::TESDataHandler::GetSingleton()->files)
					if (file && file->compileIndex != 0xFF)
						found.try_emplace(LightKind::PluginKey(file->GetFilename()), file);
				return found;
			}();
			const auto it = plugins.find(a_key);
			return it == plugins.end() ? nullptr : it->second;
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

	}

	// ---- settings ----

	void Registry::LoadSwitches(const nlohmann::json& a_section)
	{
		LightKind::ReadSwitches(a_section, switches_);
		++switchesRevision_;
	}

	void Registry::SaveSwitches(nlohmann::json& o_section) const { LightKind::WriteSwitches(switches_, o_section); }

	void Registry::NoteSwitchesOnDisk(const nlohmann::json& a_section) { switchesOnDisk_ = a_section; }

	bool Registry::SwitchesUnsaved() const { return LightKind::Unsaved(switches_, switchesOnDisk_); }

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

	double Registry::AdvanceClock()
	{
		if (clockFrame_ == tickFrame_)
			return 0.0;
		clockFrame_ = tickFrame_;
		const double wall = QpcSeconds();
		const double seconds = std::clamp(wall - clockSeconds_, 0.0, 0.1);
		clockSeconds_ = wall;
		playedSeconds_ += seconds;
		return seconds;
	}

	void Registry::UpdateLevels(const std::vector<RE::BSLight*>& a_lights)
	{
		const std::uint32_t frame = tickFrame_;
		const double seconds = AdvanceClock();
		const bool view = viewFrame_ != UINT32_MAX && frame - viewFrame_ <= 8u;
		const bool wanted = SwitchesWork() && (switches_.Any() || turnedOffByHand_ || view);
		// Lights that were lit before the rules came into force fade; lights that come later start where they belong.
		const bool alreadyLit = !levelsWanted_ && levelListFrame_ != UINT32_MAX && frame - levelListFrame_ <= 2u;
		levelsWanted_ = wanted;
		levelListFrame_ = frame;
		if (!wanted && levels_.empty())
			return;

		auto& kinds = Kinds();
		const auto now = KindNow();
		if (wanted && (switches_.NeedsKinds() || view)) {
			bool black = false;
			{
				std::scoped_lock lock(gateMutex_);
				black = loadGate_.LoadingOpen() || loadGate_.BlackWindow(true, clockSeconds_ * 1000.0, BlackWindowMs());
			}
			kinds.Prepare(a_lights, now, black ? kBlackPrepareMs : kPrepareMs, KindTable::Pace::Playing);
		}

		bool atRest = true;
		for (auto* light : a_lights) {
			const auto* entry = kinds.At(light, now);
			if (!entry)
				continue;
			auto& level = levels_[light];
			if (level.frame == frame && level.niLight == entry->niLight)
				continue;  // in both engine lists
			const bool fresh = level.serial != entry->serial;  // the kind table says when it is another light
			if (fresh) {
				level = {};
				level.serial = entry->serial;
				level.niLight = entry->niLight;
				Description description;
				if (Describe(entry, &description)) {
					level.identity = std::move(description.identity);
					level.scene = std::move(description.scene);
					level.sceneName = std::move(description.sceneName);
				}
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
			level.fade.Step(level.verdict, fresh && !alreadyLit, static_cast<float>(seconds));
			atRest &= level.fade.Value() == 1.0f;
			// Lights Fade In and Out keeps the last look of a light that leaves the list and lets it glimmer for a second: this one has faded already.
			if (level.fade.Value() == 0.0f)
				presence_.Forget(light);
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

	void Registry::PrepareKindsDuringLoading(const std::vector<RE::BSLight*>& a_lights, double a_ms, bool a_arrived)
	{
		if (!SwitchesWork() || !switches_.NeedsKinds())
			return;
		auto& kinds = Kinds();
		kinds.Prepare(a_lights, KindNow(), a_ms, a_arrived ? KindTable::Pace::Arrived : KindTable::Pace::Loading);
		const auto cost = kinds.GetCost();
		if (a_arrived)
			logger::info("[LightRegistry] Light kinds behind the loading screen: {:.2f} ms ({:.2f} ms since it opened){}, {} base objects, {} references with {} things that give light, {} waiting for 3D",
				cost.lastMs, cost.loadMs, cost.complete ? "" : " (not all looked at yet)", cost.objects, cost.table.references, cost.table.sources, cost.table.waiting);
	}

	// ---- the page (world thread: the loading screen's own thread also draws the menu, and must not touch any of this) ----

	void Registry::SceneLights(std::vector<SceneLight>& o_lights)
	{
		Tick();
		viewFrame_ = tickFrame_;
		o_lights.clear();
		static thread_local std::vector<RE::BSLight*> lights;
		static thread_local std::unordered_set<const RE::BSLight*> seen;
		lights.clear();
		seen.clear();
		if (!CollectLists(&lights))
			return;
		auto& kinds = Kinds();
		if (!SwitchesWork()) {  // UpdateLevels does nothing then
			AdvanceClock();
			kinds.Prepare(lights, KindNow(), kPrepareMs, KindTable::Pace::Playing);
		}
		const auto now = KindNow();
		for (auto* light : lights) {
			const auto* entry = kinds.At(light, now);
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
				out.brightness = it->second.verdict.brightness;
				out.gaveUp = it->second.fade.GaveUp();
				out.listed = it->second.listed;
				out.byHand = it->second.byHand;
				out.lasting = !it->second.identity.Empty();
			}
			o_lights.push_back(std::move(out));
		}
	}

	void Registry::TurnLight(const void* a_light, bool a_off, std::string_view a_name)
	{
		const auto* light = static_cast<const RE::BSLight*>(a_light);
		const auto it = levels_.find(light);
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
			const auto* entry = kinds_.Find(light, level.niLight);
			switches_.lights.push_back({ level.identity, level.scene, level.sceneName, LightKind::Savable(a_name), entry ? entry->kind : Kind::Unknown });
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

	void Registry::TurnAllOn()
	{
		switches_.TurnAllOn();
		for (auto& [light, level] : levels_)
			level.byHand = false;
		turnedOffByHand_ = false;
		++switchesRevision_;
	}

	LightKind::Surroundings Registry::NearestTo(const RE::NiPoint3& a_position) const { return kinds_.Nearest({ a_position.x, a_position.y, a_position.z }); }

	Registry::Place Registry::CurrentPlace() const
	{
		const auto* scene = SceneOf(RE::PlayerCharacter::GetSingleton());
		return { RecordOf(scene), SceneName(scene) };
	}

	LightKind::OffState Registry::StateOf(const LightKind::OffLight& a_off) const
	{
		LightKind::OffFacts facts;
		for (const auto& [light, level] : levels_) {
			if (level.frame != levelListFrame_ || level.identity != a_off.light)
				continue;
			const auto* entry = kinds_.Find(light, level.niLight);
			facts.lightHere = true;
			facts.projected = entry && entry->facts.projected;
		}
		const auto& plugin = a_off.light.reference.plugin;
		auto* handler = RE::TESDataHandler::GetSingleton();
		facts.working = SwitchesWork();
		const auto* file = ActivePlugin(plugin);
		facts.pluginActive = file != nullptr;
		if (file) {
			const auto* reference = handler->LookupForm<RE::TESObjectREFR>(a_off.light.reference.id, file->GetFilename());
			facts.objectExists = reference != nullptr;
			facts.objectLoaded = reference && reference->Is3DLoaded() && !reference->IsDisabled();
		}
		const auto* place = SceneOf(RE::PlayerCharacter::GetSingleton());
		facts.insideItsPlace = place && place->GetFormType() == RE::FormType::Cell && a_off.scene == RecordOf(place);
		return LightKind::StateFrom(facts);
	}
}
