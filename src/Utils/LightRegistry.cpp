#include "Utils/LightRegistry.h"

#include "Features/RayTracing.h"
#include "Globals.h"
#include "State.h"

// (S2.1) The light registry's engine side (LightRegistry.h). Render thread.

namespace Util::LightRegistry
{
	static_assert(LightRegistryCore::kPresenceSeconds == LightLimitFix::kPresenceSeconds && LightRegistryCore::kPresenceDrop == LightLimitFix::kPresenceDrop &&
	              LightRegistryCore::kPresenceMoveUnits == LightLimitFix::kPresenceMoveUnits && LightRegistryCore::kPresenceGapSeconds == LightLimitFix::kPresenceGapSeconds &&
	              LightRegistryCore::kPresenceJumpUnits == LightLimitFix::kPresenceJumpUnits,
		"A2's constants moved with the table");

	namespace
	{
		std::int64_t QpcNow()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}
		double QpcToMs(std::int64_t a_ticks)
		{
			static const double perMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return static_cast<double>(f.QuadPart) / 1000.0;
			}();
			return static_cast<double>(a_ticks) / perMs;
		}
		std::uint32_t FloatBits(float a_value)
		{
			return std::bit_cast<std::uint32_t>(a_value);
		}

		/// Copies the two light lists (activeLights, then activeShadowLights; non-null), as Ray Tracing's Collect did.
		__declspec(noinline) void CollectUnsafe(RE::ShadowSceneNode* a_node, std::vector<RE::BSLight*>& o_lights)
		{
			for (auto& e : a_node->GetRuntimeData().activeLights)
				if (e)
					o_lights.push_back(e.get());
			for (auto& e : a_node->GetRuntimeData().activeShadowLights)
				if (e)
					o_lights.push_back(e.get());
		}

		__declspec(noinline) void ReadItemUnsafe(RE::BSLight* a_light, LightRegistryCore::ListItem& o_item)
		{
			o_item.light = a_light;
			auto* niLight = a_light->light.get();
			o_item.niLight = niLight;
			o_item.owner = niLight ? niLight->GetUserData() : nullptr;
		}

		bool ReadItem(RE::BSLight* a_light, LightRegistryCore::ListItem* o_item)
		{
			__try {
				ReadItemUnsafe(a_light, *o_item);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}
	}

	const char* KindName(Kind a_kind)
	{
		switch (a_kind) {
		case Kind::List:
			return "list";
		case Kind::PresenceLight:
			return "presence (light)";
		case Kind::PresenceCopies:
			return "presence (copies)";
		case Kind::PresenceShare:
			return "PresenceShare";
		case Kind::LodDimmer:
			return "lodDimmer";
		case Kind::HistoryIdentity:
			return "History identity";
		case Kind::Trait:
			return "trait (classifier cache)";
		case Kind::Directional:
			return "directional (sun / moon)";
		default:
			return "?";
		}
	}

	Registry& Registry::Get()
	{
		static Registry registry;
		return registry;
	}

	bool Registry::CollectLists(std::vector<RE::BSLight*>* o_lights)
	{
		auto* smState = globals::game::smState;
		auto* node = smState ? smState->shadowSceneNode[0] : nullptr;
		if (!node)
			return false;
		__try {
			CollectUnsafe(node, *o_lights);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	void Registry::Tick()
	{
		const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
		if (frame == tickFrame_)
			return;
		tickFrame_ = frame;
		mismatchesLastFrame_ = mismatchesThisFrame_;
		mismatchesThisFrame_ = 0;
		costLastFrameMs_ = QpcToMs(costTicksThisFrame_);
		if (mirrorThisFrame_)
			costEmaMs_ = costEmaMs_ < 0.0 ? costLastFrameMs_ : costEmaMs_ + (costLastFrameMs_ - costEmaMs_) * 0.05;
		costTicksThisFrame_ = 0;
		permanentLastFrameMs_ = QpcToMs(permanentTicksThisFrame_);
		permanentEmaMs_ = permanentEmaMs_ < 0.0 ? permanentLastFrameMs_ : permanentEmaMs_ + (permanentLastFrameMs_ - permanentEmaMs_) * 0.05;
		permanentTicksThisFrame_ = 0;
		// (S2.1-fix) Without Ray Tracing the check has no menu (its switch is on Ray Tracing's Diagnostics page): it does not run, for the session.
		if (!mirrorStopped_ && mirrorOffReason_.empty() && !globals::features::rayTracing.loaded) {
			mirrorOffReason_ = "Ray Tracing is not loaded (the check's switch and status are on its Diagnostics page)";
			logger::info("[LightRegistry] Mirror Check not running: {}", mirrorOffReason_);
		}
		mirrorThisFrame_ = mirrorWanted_ && !mirrorStopped_ && mirrorOffReason_.empty();
		const auto& llf = globals::features::lightLimitFix;
		fadeOffThisFrame_ = !llf.loaded || !llf.settings.PresenceFade;
	}

	bool Registry::Held(const void* a_light) const
	{
		for (const auto& holds : holders_)
			if (holds && holds(a_light))
				return true;
		// Light Limit Fix's A2 entries (the copies of lights that left are keyed by address too).
		return presence_.Find(a_light) != nullptr || legacyPresence_.presence.contains(static_cast<const RE::BSLight*>(a_light));
	}

	bool Registry::FrameLights(std::vector<RE::BSLight*>& o_lights)
	{
		Tick();
		const std::int64_t start = QpcNow();
		const std::uint32_t frame = tickFrame_;
		if (listFrame_ != frame || listReleased_) {
			listFrame_ = frame;
			listReleased_ = false;
			list_.clear();
			listValid_ = CollectLists(&list_);
			if (listValid_) {
				items_.clear();
				items_.reserve(list_.size());
				for (auto* light : list_) {
					LightRegistryCore::ListItem item;
					if (ReadItem(light, &item))
						items_.push_back(item);
				}
				// The identity table observes each frame once (a rebuild after ReleaseFrame in the same frame only refreshes the list).
				if (identityFrame_ != frame) {
					identityFrame_ = frame;
					const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
					identity_.Observe(frame, seconds, items_, [this](const void* a_light) { return Held(a_light); });  // (S2.1-fix SF1)
				}
			} else {
				list_.clear();
			}
		}
		o_lights.assign(list_.begin(), list_.end());
		const std::int64_t ticks = QpcNow() - start;
		permanentTicksThisFrame_ += ticks;
		permanentTicksForTrace_ += ticks;
		return listValid_;
	}

	void Registry::ReleaseFrame()
	{
		list_.clear();
		listReleased_ = true;
	}

	float Registry::PresenceShare(const RE::BSLight* a_light)
	{
		Tick();
		const auto& llf = globals::features::lightLimitFix;
		const bool enabled = llf.loaded && llf.settings.PresenceFade;
		const float live = presence_.Share(a_light, enabled);
		if (!mirrorThisFrame_)
			return live;
		MirrorTimer timer(true);
		const float legacy = legacyPresence_.Share(a_light, enabled);
		if (FloatBits(live) != FloatBits(legacy)) {
			Mismatch(Kind::PresenceShare, [&] { return std::format("light {:016X}: registry {:08X} ({}), legacy {:08X} ({})", reinterpret_cast<std::uintptr_t>(a_light), FloatBits(live), live,
											  FloatBits(legacy), legacy); });
			return legacy;  // legacy wins (S21.4)
		}
		return live;
	}

	float Registry::EffectiveLodDimmer(RE::BSLight* a_light)
	{
		Tick();
		float live;
		{
			// (53s, moved from LightLimitFix.cpp:440-452)
			const float lod = a_light->lodDimmer;
			const auto& llf = globals::features::lightLimitFix;
			if (!llf.loaded || !llf.settings.KeepSlotlessLit || !llf.settings.KeepLitBeyondShadowDistance || !a_light->IsShadowLight()) {
				live = lod;
			} else {
				auto* shadowLight = static_cast<RE::BSShadowLight*>(a_light);
				if (shadowLight->IsDirectionalLight() || shadowLight->IsSpotLight()) {
					live = lod;
				} else {
					// The larger of the two: with a slot inside the shadow distance the engine's is 1 (the ordinary fade is 1 there too: light fade
					// begins far beyond the shadow distance), past it the engine's falls to 0 and the ordinary one holds; no dip at the slot change.
					const float ordinary = OrdinaryLodDimmer(a_light);
					live = std::max(std::isfinite(lod) ? lod : 0.0f, ordinary);
				}
			}
		}
		if (!mirrorThisFrame_)
			return live;
		MirrorTimer timer(true);
		const float legacy = LegacyLights::EffectiveLodDimmer(a_light);
		if (FloatBits(live) != FloatBits(legacy)) {
			Mismatch(Kind::LodDimmer, [&] { return std::format("light {:016X}: registry {:08X} ({}), legacy {:08X} ({})", reinterpret_cast<std::uintptr_t>(a_light), FloatBits(live), live,
										  FloatBits(legacy), legacy); });
			return legacy;  // legacy wins (S21.4)
		}
		return live;
	}

	float Registry::OrdinaryLodDimmer(const RE::BSLight* a_light)
	{
		// (53s, moved from LightLimitFix.cpp:455-517)
		struct FrameParams
		{
			std::uint32_t frame = UINT32_MAX;
			bool valid = false;
			bool interior = false;
			float start = 0.0f, end = 0.0f;
			RE::NiPoint3 camera{};
		};
		static FrameParams f;
		const std::uint32_t now = globals::state->frameCount;
		if (f.frame != now) {
			f.frame = now;
			f.valid = false;
			const auto cam = globals::game::frameBufferCached.GetCameraPosAdjust(0);
			f.camera = { cam.x, cam.y, cam.z };
			auto* player = RE::PlayerCharacter::GetSingleton();
			auto* cell = player ? player->GetParentCell() : nullptr;
			if (cell && cell->IsInteriorCell()) {
				// The cell's light fade distances, or its lighting template's when the cell inherits them (census: Avanchnzel's template 3000 / 4000
				// matches its ordinary lights' lodDimmer; Fort Dawnguard 31000 / 41000: ordinary lights at 5700 units stay at 1).
				const RE::INTERIOR_DATA* data = cell->GetLighting();
				if (data && data->lightingTemplateInheritanceFlags.any(RE::INTERIOR_DATA::Inherit::kLightFadeDistances)) {
					if (auto* tmpl = cell->GetRuntimeData().lightingTemplate)
						data = &tmpl->data;
				}
				if (data) {
					f.start = data->lightFadeStart;
					f.end = data->lightFadeEnd;
					f.interior = true;
					f.valid = std::isfinite(f.start) && std::isfinite(f.end) && f.end > f.start && f.start >= 0.0f;
				}
			} else {
				// The game's own light distance settings (the preference file's value wins, as in the game).
				const auto iniFloat = [](const char* a_name, float& o_value) {
					for (auto* collection : { static_cast<RE::INISettingCollection*>(globals::game::iniPrefSettingCollection), globals::game::iniSettingCollection }) {
						if (!collection)
							continue;
						if (auto* setting = collection->GetSetting(a_name)) {
							o_value = setting->data.f;
							return true;
						}
					}
					return false;
				};
				float start = 0.0f, range = 0.0f;
				if (iniFloat("fLightLODStartFade:Display", start) && iniFloat("fLightLODRange:Display", range)) {
					f.start = start;
					f.end = start + range;
					f.interior = false;
					f.valid = std::isfinite(f.start) && std::isfinite(f.end) && f.end > f.start && f.start >= 0.0f;
				}
			}
		}
		if (!f.valid || !a_light || !a_light->light)
			return 1.0f;
		const float d = a_light->light->world.translate.GetDistance(f.camera);
		if (!std::isfinite(d) || d <= f.start)
			return 1.0f;
		const float x = std::clamp((d - f.start) / (f.end - f.start), 0.0f, 1.0f);
		return f.interior ? 1.0f - x : 1.0f - x * x;
	}

	bool Registry::MirrorActive()
	{
		Tick();
		return mirrorThisFrame_;
	}

	void Registry::SetMirrorWanted(bool a_on)
	{
		if (!a_on && mirrorWanted_)
			mirrorStopped_ = true;  // the legacy state stops advancing now: it cannot resume this session
		mirrorWanted_ = a_on;
	}

	bool Registry::CountMismatch(Kind a_kind)
	{
		const int k = static_cast<int>(a_kind);
		++mismatchesThisFrame_;
		++mismatchesForTrace_;
		++mismatchesTotal_;
		++mismatchesByKind_[k];
		// (S2.1-fix SF2) Only the first mismatch of a kind per frame is formatted.
		if (detailFrame_[k] == tickFrame_ + 1u)
			return false;
		detailFrame_[k] = tickFrame_ + 1u;
		return true;
	}

	void Registry::RecordMismatch(Kind a_kind, const std::string& a_detail)
	{
		const int k = static_cast<int>(a_kind);
		lastMismatch_ = std::format("{} at frame {}: {}", KindName(a_kind), tickFrame_, a_detail);
		if (!loggedKind_[k]) {
			loggedKind_[k] = true;
			logger::warn("[LightRegistry] Mirror Check: first {} mismatch (frame {}; the legacy result is used): {}", KindName(a_kind), tickFrame_, a_detail);
		}
	}

	namespace
	{
		const char* PresenceNote(bool a_llfLoaded, bool a_fadeOff)
		{
			if (!a_llfLoaded)
				return "; Light Limit Fix not loaded: list, lodDimmer and History identity only";
			return a_fadeOff ? "; Lights Fade In and Out is off: the presence kinds compare nothing" : "";
		}
	}

	std::string Registry::MirrorStatus() const
	{
		const std::string cost = std::format("registry cost {:.3f} ms last frame ({:.3f} avg)", permanentLastFrameMs_, std::max(permanentEmaMs_, 0.0));
		if (!mirrorOffReason_.empty())
			return std::format("not running: {}; {}", mirrorOffReason_, cost);
		if (mirrorStopped_ || !mirrorWanted_)
			return std::format("off: stopped for this session (restart to re-enable); {}", cost);
		std::string kinds;
		for (int k = 0; k < static_cast<int>(Kind::Count); ++k)
			if (mismatchesByKind_[k])
				kinds += std::format("{}{} {}", kinds.empty() ? "" : ", ", KindName(static_cast<Kind>(k)), mismatchesByKind_[k]);
		const auto& llf = globals::features::lightLimitFix;
		return std::format("running, {} mismatches since load{}{}; check cost {:.3f} ms last frame ({:.3f} avg), {}; lists {}, carried over {}, new {}{}",
			mismatchesTotal_, kinds.empty() ? "" : " (" + kinds + ")", lastMismatch_.empty() ? "" : " (last: " + lastMismatch_ + ")", costLastFrameMs_,
			std::max(costEmaMs_, 0.0), cost, identity_.Listed(), identity_.CarriedOver(), identity_.NewThisFrame(),
			PresenceNote(llf.loaded, fadeOffThisFrame_));
	}

	void Registry::SweepPresenceShare()
	{
		if (!mirrorThisFrame_)
			return;
		MirrorTimer timer(true);
		const auto& llf = globals::features::lightLimitFix;
		const bool enabled = llf.loaded && llf.settings.PresenceFade;
		const auto compare = [&](const void* a_key) {
			const float live = presence_.Share(a_key, enabled);
			const float legacy = legacyPresence_.Share(static_cast<const RE::BSLight*>(a_key), enabled);
			if (FloatBits(live) != FloatBits(legacy))
				Mismatch(Kind::PresenceShare, [&] { return std::format("sweep, light {:016X}: registry {:08X} ({}), legacy {:08X} ({})", reinterpret_cast<std::uintptr_t>(a_key),
												  FloatBits(live), live, FloatBits(legacy), legacy); });
		};
		presence_.ForEachKey(compare);
		for (const auto& [key, entry] : legacyPresence_.presence)
			if (!presence_.Find(key))
				compare(key);
	}

	double Registry::TakeTraceMirrorMs()
	{
		const double ms = QpcToMs(costTicksForTrace_);
		costTicksForTrace_ = 0;
		return ms;
	}

	double Registry::TakeTraceCostMs()
	{
		const double ms = QpcToMs(permanentTicksForTrace_);
		permanentTicksForTrace_ = 0;
		return ms;
	}

	void Registry::OnTraceStart()
	{
		mismatchesForTrace_ = 0;
		costTicksForTrace_ = 0;
		permanentTicksForTrace_ = 0;
	}

	Registry::MirrorTimer::MirrorTimer(bool a_on)
	{
		start_ = a_on ? QpcNow() : 0;
	}

	Registry::MirrorTimer::~MirrorTimer()
	{
		if (start_ != 0)
			Registry::Get().AddMirrorTicks(QpcNow() - start_);
	}
}

namespace Util::LightRegistry
{
	bool Registry::ConsumerLights(const char* a_consumer, std::vector<RE::BSLight*>& o_lights)
	{
		const bool valid = FrameLights(o_lights);
		if (!mirrorThisFrame_)
			return valid;
		MirrorTimer timer(true);
		static thread_local std::vector<RE::BSLight*> own;
		const bool ownValid = LegacyLights::WalkLists(own);
		if (ownValid != valid || own != o_lights) {
			std::size_t at = 0;
			while (at < own.size() && at < o_lights.size() && own[at] == o_lights[at])
				++at;
			Mismatch(Kind::List, [&] { return std::format("{}: registry list {} lights (valid {}), own walk {} (valid {}); first difference at {}: registry {:016X}, own {:016X}", a_consumer,
									 o_lights.size(), valid, own.size(), ownValid, at, at < o_lights.size() ? reinterpret_cast<std::uintptr_t>(o_lights[at]) : 0,
									 at < own.size() ? reinterpret_cast<std::uintptr_t>(own[at]) : 0); });
			o_lights = own;  // legacy wins (S21.4)
			return ownValid;
		}
		return valid;
	}

	bool Registry::HistoryReset(const RE::BSLight* a_light, const void* a_historyNiLight, std::uint32_t a_historySerial, const void* a_niLight)
	{
		Tick();
		const bool live = a_historySerial != identity_.SerialOf(a_light);
		if (!mirrorThisFrame_)
			return live;
		MirrorTimer timer(true);
		const bool legacy = a_historyNiLight != a_niLight;  // PointLights.cpp:1008 at cd27bce70
		if (live != legacy) {
			const auto* e = identity_.Find(a_light);
			Mismatch(Kind::HistoryIdentity, [&] { return std::format("light {:016X}: registry reset {} (History serial {}, registry serial {}, registry NiLight {:016X}), legacy reset {} (History "
													"NiLight {:016X}, NiLight {:016X})",
												reinterpret_cast<std::uintptr_t>(a_light), live, a_historySerial, e ? e->serial : 0u,
												e ? reinterpret_cast<std::uintptr_t>(e->niLight) : 0, legacy, reinterpret_cast<std::uintptr_t>(a_historyNiLight),
												reinterpret_cast<std::uintptr_t>(a_niLight)); });
			return legacy;  // legacy wins (S21.4)
		}
		return live;
	}

	bool SameLight(const LightLimitFix::LightData& a, const LightLimitFix::LightData& b, const char** o_field)
	{
		const auto same = [&](const void* x, const void* y, std::size_t n, const char* name) {
			if (std::memcmp(x, y, n) == 0)
				return true;
			if (o_field)
				*o_field = name;
			return false;
		};
		const auto flagsA = a.lightFlags.underlying(), flagsB = b.lightFlags.underlying();
		return same(&a.color, &b.color, sizeof(a.color), "color") && same(&a.fade, &b.fade, sizeof(float), "fade") && same(&a.radius, &b.radius, sizeof(float), "radius") &&
		       same(&a.invRadius, &b.invRadius, sizeof(float), "invRadius") && same(&a.fadeZone, &b.fadeZone, sizeof(float), "fadeZone") &&
		       same(&a.sizeBias, &b.sizeBias, sizeof(float), "sizeBias") && same(&a.positionWS[0], &b.positionWS[0], sizeof(a.positionWS[0]), "positionWS[0]") &&
		       same(&a.positionWS[1], &b.positionWS[1], sizeof(a.positionWS[1]), "positionWS[1]") && same(&a.roomFlags, &b.roomFlags, sizeof(a.roomFlags), "roomFlags") &&
		       same(&flagsA, &flagsB, sizeof(flagsA), "lightFlags") && same(&a.shadowMaskIndex, &b.shadowMaskIndex, sizeof(std::uint32_t), "shadowMaskIndex") &&
		       same(&a.rtShadow, &b.rtShadow, sizeof(std::uint32_t), "rtShadow") && same(&a.falloffBlend, &b.falloffBlend, sizeof(a.falloffBlend), "falloffBlend");
	}

	std::string LightText(const LightLimitFix::LightData& a_light)
	{
		const auto f = [](float v) { return std::format("{:08X}", std::bit_cast<std::uint32_t>(v)); };
		return std::format("color {} {} {}, fade {}, radius {}, pos {} {} {} / {} {} {}, flags {:X}, shadow {}, tag {:X}", f(a_light.color.x), f(a_light.color.y), f(a_light.color.z),
			f(a_light.fade), f(a_light.radius), f(a_light.positionWS[0].data.x), f(a_light.positionWS[0].data.y), f(a_light.positionWS[0].data.z), f(a_light.positionWS[1].data.x),
			f(a_light.positionWS[1].data.y), f(a_light.positionWS[1].data.z), a_light.lightFlags.underlying(), a_light.shadowMaskIndex, a_light.rtShadow);
	}
}
