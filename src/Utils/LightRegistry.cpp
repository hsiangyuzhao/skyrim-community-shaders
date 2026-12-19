#include "Utils/LightRegistry.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read

#include "Features/RayTracing.h"
#include "Features/SkySync.h"
#include "Features/WindowLight.h"
#include "Globals.h"
#include "State.h"
#include "Utils/WorldThread.h"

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
		case Kind::Selector:
			return "selector";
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
		classifyNew_ = classifyDuringLoading_;  // (S2.2 C2)
		classifyTicksThisFrame_ = 0;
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
		std::int64_t classifyExcluded = 0;  // (S2.2 C2) counted in lr_classify_ms, not lr_cost_ms
		if (const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId()); renderThread_ != thread) {
			// (S2.2a-fix F3) Set at kDataLoaded (the main thread); the frame list is built on the world thread: adopt it if they differ.
			if (renderThread_ != 0)
				logger::warn("[LightRegistry] the frame list is built on thread {}, not on the main thread {} seen at kDataLoaded: using {}", thread, renderThread_, thread);
			renderThread_ = thread;
		}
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
					// (S2.2 C2) The new mode's census reads, once per frame, before any consumer: behind a loading screen the whole list,
					// otherwise the streaming queue under its per-frame cap. (S2.2a-fix F3) No uncapped first-frame pass: while the picture still
					// counts as black after a loading screen the queue runs with the black-screen limits (8 ms), then with the normal ones.
					if (classifyNew_) {
						const std::int64_t classifyStart = QpcNow();
						bool open = false, loading = false, black = false;
						{
							std::scoped_lock lock(gateMutex_);
							open = loadGate_.LoadingOpen();
							loading = loadGate_.AtLoadingFrame(true, true);
							black = !open && loadGate_.BlackWindow(true, QpcToMs(QpcNow()), BlackWindowMs());
						}
						if (loading)
							LoadPass(PassWhy::LoadingFrame);
						else if (!open)
							RunQueue(black);  // (never between the teleport's start and finish)
						classifyExcluded = QpcNow() - classifyStart;
						classifyTicksThisFrame_ += classifyExcluded;
						classifyTicksForTrace_ += classifyExcluded;
					}
				}
			} else {
				list_.clear();
			}
		}
		o_lights.assign(list_.begin(), list_.end());
		const std::int64_t ticks = QpcNow() - start - classifyExcluded;
		permanentTicksThisFrame_ += ticks;
		permanentTicksForTrace_ += ticks;
		// (S2.2 C3, D-1) Window Light's frame state before the first consumer reads a light (its BeginFrame is once per frame; the list it
		// asks for is this one). Light Limit Fix's prepass then finds it made.
		if (windowEarlyFrame_ != frame) {
			windowEarlyFrame_ = frame;
			if (windowCurrentForRT_ && listValid_ && globals::features::lightLimitFix.loaded) {
				WindowLight::BeginFrame();
				++windowEarlyFrames_;
			}
		}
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

	float Registry::PeekPresenceShare(const RE::BSLight* a_light)
	{
		Tick();
		const auto& llf = globals::features::lightLimitFix;
		const bool enabled = llf.loaded && llf.settings.PresenceFade;
		const float live = presence_.Share(a_light, enabled);
		if (!mirrorThisFrame_)
			return live;
		const float legacy = legacyPresence_.Share(a_light, enabled);
		return FloatBits(live) != FloatBits(legacy) ? legacy : live;  // PresenceShare's choice (legacy wins)
	}

	float Registry::LiveLodDimmer(RE::BSLight* a_light)
	{
		// (53s, moved from LightLimitFix.cpp:440-452; S2.2 C4: out of EffectiveLodDimmer, unchanged, so importance reads it without the check)
		float live;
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
		return live;
	}

	float Registry::EffectiveLodDimmer(RE::BSLight* a_light)
	{
		Tick();
		const float live = LiveLodDimmer(a_light);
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
			const auto cam = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraPosAdjust(0);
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
		classifyTicksForTrace_ = 0;  // (S2.2 C2)
		lateForTrace_ = 0;
		overflowForTrace_ = 0;
	}

	// (S3.1a-fix N1) Only the outermost MirrorTimer on a thread adds its time: the frozen copy's calls inside SelectorMirror::Run open their own
	// timers (ConsumerLights, ClassifyCached, HistoryReset, PresenceShare), whose time was added a second time.
	namespace
	{
		thread_local std::uint32_t g_mirrorTimerDepth = 0;
	}

	Registry::MirrorTimer::MirrorTimer(bool a_on) :
		on_(a_on)
	{
		if (a_on && g_mirrorTimerDepth++ == 0)
			start_ = QpcNow();
	}

	Registry::MirrorTimer::~MirrorTimer()
	{
		if (on_)
			--g_mirrorTimerDepth;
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

// ---- (S2.2 C2) Classify Lights During Loading ----
namespace Util::LightRegistry
{
	namespace
	{
		constexpr double kLoadPassCapMs = 250.0;  // one pass behind the loading screen (logged when hit; the rest at the next pass)

		struct ClassifyRead
		{
			RE::NiLight* niLight = nullptr;
			RE::TESObjectREFR* owner = nullptr;
			bool owner3D = true;  // the owner's 3D is loaded (or there is no owner)
			float radius = 0.0f;
			float pos[3]{};
		};

		__declspec(noinline) void ReadClassifyUnsafe(RE::BSLight* a_light, ClassifyRead& o)
		{
			auto* niLight = a_light->light.get();
			o.niLight = niLight;
			if (!niLight)
				return;
			o.owner = niLight->GetUserData();
			o.owner3D = !o.owner || o.owner->Is3DLoaded();
			o.radius = niLight->GetLightRuntimeData().radius.x;
			o.pos[0] = niLight->world.translate.x;
			o.pos[1] = niLight->world.translate.y;
			o.pos[2] = niLight->world.translate.z;
		}

		bool ReadClassify(RE::BSLight* a_light, ClassifyRead* o_read)
		{
			__try {
				ReadClassifyUnsafe(a_light, *o_read);
				return o_read->niLight != nullptr;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		struct RegistrySinks :
			RE::BSTEventSink<RE::MenuOpenCloseEvent>,
			RE::BSTEventSink<RE::PositionPlayerEvent>
		{
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (a_event && a_event->menuName == RE::LoadingMenu::MENU_NAME)
					Registry::Get().OnLoadingMenu(a_event->opening);
				else if (a_event && a_event->menuName == RE::FaderMenu::MENU_NAME)
					Registry::Get().OnFaderMenu(a_event->opening);  // (S2.2a-fix F3) the black-screen window
				return RE::BSEventNotifyControl::kContinue;
			}
			RE::BSEventNotifyControl ProcessEvent(const RE::PositionPlayerEvent* a_event, RE::BSTEventSource<RE::PositionPlayerEvent>*) override
			{
				if (a_event)
					Registry::Get().OnPositionPlayer(static_cast<int>(a_event->type.get()));
				return RE::BSEventNotifyControl::kContinue;
			}
		};
		RegistrySinks g_sinks;
	}

	void Registry::LoadSettings(const nlohmann::json& a_block)
	{
		if (a_block.contains("Classify Lights During Loading") && a_block["Classify Lights During Loading"].is_boolean())
			classifyDuringLoading_ = a_block["Classify Lights During Loading"].get<bool>();
	}

	void Registry::SaveSettings(nlohmann::json& o_block) const
	{
		o_block["Classify Lights During Loading"] = classifyDuringLoading_;
	}

	std::uint32_t Registry::ConsumerClassifyBudget(std::uint32_t a_old)
	{
		Tick();
		return classifyNew_ ? 0u : a_old;
	}

	void Registry::RegisterSinks()
	{
		if (!sinksRegistered_) {
			if (auto* ui = RE::UI::GetSingleton()) {
				ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_sinks);
				sinksRegistered_ = true;
			}
		}
		if (!playerSinkRegistered_) {
			if (auto* player = RE::PlayerCharacter::GetSingleton()) {
				player->AsPositionPlayerEventSource()->AddEventSink(&g_sinks);
				playerSinkRegistered_ = true;
			}
		}
	}

	void Registry::OnLoadingMenu(bool a_open)
	{
		std::scoped_lock lock(gateMutex_);
		if (a_open && !loadGate_.LoadingOpen()) {
			// A new loading screen: the counters are this transition's.
			const auto loads = classifyStats_.loads + 1;
			classifyStats_ = {};
			classifyStats_.loads = loads;
		}
		loadGate_.LoadingMenu(a_open, QpcToMs(QpcNow()));
	}

	void Registry::OnFaderMenu(bool a_open)
	{
		std::scoped_lock lock(gateMutex_);
		loadGate_.FaderMenu(a_open);
	}

	std::uint32_t WorldThreadId(const char** o_source)
	{
		// (54g, analysis-54f 4a) SE sends kDataLoaded from its data-loading thread (54f log: 6308), not from the thread that renders the world
		// (33856): the game's own record of its main thread is the seed. (54i) Read at the running game's offset (the multi-runtime CommonLib
		// build compiles `main->threadID` at VR's) and checked before use: Utils/WorldThread.h.
		namespace W = Util::WorldThread;
		auto* main = RE::Main::GetSingleton();
		const std::uint32_t field = main ? REL::RelocateMember<std::uint32_t>(main, W::kMainThreadIdFlat, W::kMainThreadIdVR) : 0u;
		const W::Choice choice = W::Choose(field, W::g_pluginLoadThread, static_cast<std::uint32_t>(GetCurrentThreadId()), &W::IsLiveOwnThread);
		static std::atomic<bool> reported{ false };  // asked by the light registry and by Ray Tracing: one line for both
		const bool report = !reported.exchange(true);
		const char* source = "";
		switch (choice.from) {
		case W::From::kMainField:
			source = "RE::Main::threadID (checked: a running thread of the game)";
			if (report && W::g_pluginLoadThread != 0 && W::g_pluginLoadThread != choice.id)
				logger::info("[WorldThread] The plugin was loaded on thread {}, not on RE::Main::threadID {} (the latter is used)", W::g_pluginLoadThread, choice.id);
			break;
		case W::From::kPluginLoad:
			source = "FALLBACK: the thread that loaded the plugin";
			break;
		case W::From::kCaller:
			source = "FALLBACK: the calling thread";
			break;
		}
		if (report && choice.from != W::From::kMainField)
			logger::warn("[WorldThread] RE::Main::threadID is not usable ({}; value {} is not a running thread of this process)", main ? "Main found" : "no Main", field);
		if (o_source)
			*o_source = source;
		return choice.id;
	}

	void Registry::SetMainThread()
	{
		const char* source = nullptr;
		renderThread_ = WorldThreadId(&source);
		logger::info("[LightRegistry] World thread {} from {}; kDataLoaded arrived on thread {}", renderThread_, source, GetCurrentThreadId());
	}

	bool Registry::OnWorldThread() const
	{
		return renderThread_ != 0 && static_cast<std::uint32_t>(GetCurrentThreadId()) == renderThread_;
	}

	double Registry::BlackWindowMs() const
	{
		// RayTracing's Black Screen Window when it is loaded (its 46k rule), else its default.
		return globals::features::rayTracing.loaded ? static_cast<double>(globals::features::rayTracing.settings.BlackWindowMs) : LightRegistryCore::kBlackWindowDefaultMs;
	}

	void Registry::OnPostLoadGame()
	{
		// (S2.2a-fix F3) A save load has no teleport finish on the main thread; SKSE's post-load-game arrives on it shortly before the loading
		// screen closes (RayTracing's 49c probe: 34 - 68 ms before, on the main thread), so the list is read behind the loading screen.
		Tick();
		bool run = false;
		{
			std::scoped_lock lock(gateMutex_);
			run = loadGate_.AtFinish(classifyDuringLoading_, OnWorldThread());
		}
		if (run)
			LoadPass(PassWhy::SaveLoad);
	}

	void Registry::OnPositionPlayer(int a_stage)
	{
		const bool pre = a_stage == static_cast<int>(RE::PositionPlayerEvent::EVENT_TYPE::kPre);
		const bool finish = a_stage == static_cast<int>(RE::PositionPlayerEvent::EVENT_TYPE::kFinish);
		if (!pre && !finish)
			return;
		bool run = false;
		{
			std::scoped_lock lock(gateMutex_);
			loadGate_.Teleport(pre);
			run = finish && loadGate_.AtFinish(classifyDuringLoading_, OnWorldThread());
		}
		if (run)
			LoadPass(PassWhy::Arrival);
	}

	void Registry::OnPresent()
	{
		// (S2.2a-fix F7, review N16) The loading screen's own thread also presents: nothing here runs on it (the registry is the world
		// thread's; its counters are not shared with it).
		if (!OnWorldThread())
			return;
		RegisterSinks();
		Tick();
		bool run = false;
		{
			std::scoped_lock lock(gateMutex_);
			run = loadGate_.AtLoadingFrame(classifyNew_, true);
		}
		if (run) {
			const std::int64_t start = QpcNow();
			LoadPass(PassWhy::LoadingFrame);
			classifyTicksForTrace_ += QpcNow() - start;
		}
		PublishFrame();  // (S2.2 C4) the frame build was this thread's
		UploadTable();   // (S2.2 C5)
	}

	void Registry::LoadPass(PassWhy a_why)
	{
		Tick();
		if (!globals::features::rayTracing.loaded && !globals::features::lightLimitFix.loaded)
			return;  // nobody reads the census
		const std::int64_t start = QpcNow();
		static thread_local std::vector<RE::BSLight*> lights;
		lights.clear();
		if (!CollectLists(&lights))
			return;
		std::uint32_t classified = 0, skipped = 0;
		bool capHit = false;
		for (auto* light : lights) {
			ClassifyRead in;
			if (!ReadClassify(light, &in))
				continue;
			// (S2.2a-fix F2) A listed light already read counts as asked this frame (not trimmed while it is listed).
			if (traits_.Find(light, in.niLight, in.owner, tickFrame_)) {
				LightCensus::TouchLegacy(light, in.niLight, in.owner, tickFrame_);
				continue;
			}
			if (QpcToMs(QpcNow() - start) > kLoadPassCapMs) {
				capHit = true;
				break;
			}
			const auto ask = deferred_.Ask(light, tickFrame_);
			const bool anyway = ask == LightRegistryCore::DeferTable::Try::ReadAnyway;
			if (ask == LightRegistryCore::DeferTable::Try::Wait || (!in.owner3D && !anyway)) {
				if (!in.owner3D && ask != LightRegistryCore::DeferTable::Try::Wait)
					deferred_.Deferred(light, tickFrame_);
				++skipped;  // its neighbours' meshes may not be attached either: left to the queue
				continue;
			}
			std::uint32_t budget = 1;
			bool neighbour = false;
			LightCensus::Category category = LightCensus::Category::Unknown;
			LightCensus::ClassifyCached(light, in.radius, tickFrame_, budget, category, nullptr, anyway ? nullptr : &neighbour);
			if (neighbour) {
				deferred_.Deferred(light, tickFrame_);
				++classifyStats_.deferredNeighbour;
				++skipped;
				continue;
			}
			if (budget == 0) {
				deferred_.Done(light);
				classifyStats_.gaveUp += anyway ? 1u : 0u;
				++classified;
			}
		}
		const double ms = QpcToMs(QpcNow() - start);
		auto& s = classifyStats_;
		switch (a_why) {
		case PassWhy::Arrival:
			s.arrival += classified;
			break;
		case PassWhy::LoadingFrame:
			s.loadingFrames += classified;
			break;
		case PassWhy::SaveLoad:
			s.saveLoad += classified;
			break;
		}
		s.loadMs += ms;
		s.skipped3D = skipped;
		s.capHit |= capHit;
		if (classified > 0 || capHit)
			logger::info("[LightRegistry] Classify Lights During Loading: {} classified {} lights in {:.2f} ms ({} waiting for 3D){}",
				a_why == PassWhy::Arrival ? "teleport finish" : (a_why == PassWhy::LoadingFrame ? "loading-screen frame" : "save load (post-load-game)"), classified, ms, skipped,
				capHit ? "; the 250 ms cap was hit (the rest at the next pass)" : "");
	}

	void Registry::RunQueue(bool a_black)
	{
		struct QueueItem
		{
			RE::BSLight* light;
			float radius;
			bool anyway;  // (S2.2a-fix F4) waited kDeferGiveUpFrames: read without waiting for 3D
		};
		static thread_local std::vector<LightRegistryCore::ClassifyCandidate> candidates;
		static thread_local std::vector<QueueItem> queued;
		candidates.clear();
		queued.clear();
		classifyStats_.waiting3D = 0;
		deferred_.Forget(tickFrame_);
		const auto eye = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraPosAdjust(0);
		// (S2.2a-fix F2, review SF1 / N1) The walk: a cached listed light is marked asked (Find; its legacy twin too while the Mirror Check
		// runs) and costs one hash lookup; an uncached one waiting for 3D costs one more lookup (no engine read until its retry is due); the
		// rest one SEH read each. Bound per frame: list size x ~0.1 us + uncached-and-due x ~1 us (the reads themselves are under the cap).
		LightRegistryCore::WalkListed(
			traits_, items_, tickFrame_,
			[&](const LightRegistryCore::ListItem& a_item) { LightCensus::TouchLegacy(a_item.light, a_item.niLight, a_item.owner, tickFrame_); },
			[&](const LightRegistryCore::ListItem& a_item) {
				auto* light = static_cast<RE::BSLight*>(const_cast<void*>(a_item.light));
				const auto ask = deferred_.Ask(light, tickFrame_);
				if (ask == LightRegistryCore::DeferTable::Try::Wait) {
					++classifyStats_.waiting3D;
					return;
				}
				ClassifyRead in;
				if (!ReadClassify(light, &in))
					return;
				const bool anyway = ask == LightRegistryCore::DeferTable::Try::ReadAnyway;
				if (!in.owner3D && !anyway) {
					deferred_.Deferred(light, tickFrame_);
					++classifyStats_.waiting3D;
					return;
				}
				const float dx = in.pos[0] - eye.x, dy = in.pos[1] - eye.y, dz = in.pos[2] - eye.z;
				const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
				LightRegistryCore::ClassifyCandidate c;
				c.item = static_cast<std::uint32_t>(queued.size());
				c.distance = std::isfinite(d) ? d : FLT_MAX;
				c.isNear = std::isfinite(d) && LightRegistryCore::ClassifyNear(d, in.radius);
				candidates.push_back(c);
				queued.push_back({ light, in.radius, anyway });
			});
		if (!candidates.empty()) {
			const LightRegistryCore::ClassifyLimits limits = a_black ? LightRegistryCore::kBlackClassifyLimits : LightRegistryCore::ClassifyLimits{};
			const auto o = LightRegistryCore::RunClassifyQueue(candidates, limits, classifyEstimateMs_, [&](std::uint32_t a_item) {
				const std::int64_t t0 = QpcNow();
				const auto& q = queued[a_item];
				std::uint32_t budget = 1;
				bool neighbour = false;
				LightCensus::Category category = LightCensus::Category::Unknown;
				LightCensus::ClassifyCached(q.light, q.radius, tickFrame_, budget, category, nullptr, q.anyway ? nullptr : &neighbour);
				if (neighbour) {
					deferred_.Deferred(q.light, tickFrame_);
					++classifyStats_.deferredNeighbour;
				} else if (budget == 0) {
					deferred_.Done(q.light);
					classifyStats_.gaveUp += q.anyway ? 1u : 0u;
				}
				return QpcToMs(QpcNow() - t0);
			});
			if (a_black) {
				classifyStats_.black += o.classified;  // the black-screen window after a loading screen: not late
			} else {
				classifyStats_.streamed += o.classified;
				classifyStats_.late += o.nearClassified;
				classifyStats_.overflowFrames += o.overflow ? 1u : 0u;
				lateForTrace_ += o.nearClassified;
				overflowForTrace_ |= o.overflow ? 1u : 0u;
			}
		}
	}

	std::string Registry::ClassifyStatus() const
	{
		if (!classifyDuringLoading_)
			return "off (old mode): Ray Tracing and Light Limit Fix read new lights within their own budgets (6 and 4 a frame)";
		if (!globals::features::rayTracing.loaded && !globals::features::lightLimitFix.loaded)
			return "not running: neither Ray Tracing nor Light Limit Fix is loaded (nothing reads the light types)";
		const auto& s = classifyStats_;
		std::string last = s.loads == 0 ? std::string("no loading screen yet this session") :
		                                  std::format("last loading screen: {} lights read behind it ({} at the teleport's end, {} on its frames, {} at the save load) in {:.1f} ms, {} in its black-screen window, {} waiting for 3D{}",
											  s.arrival + s.loadingFrames + s.saveLoad, s.arrival, s.loadingFrames, s.saveLoad, s.loadMs, s.black, s.skipped3D, s.capHit ? ", 250 ms cap hit" : "");
		return std::format("running: {}; since then {} read while streaming ({} near the camera: lr_classify_late), {} overflow frames, {} deferred for a fixture without its mesh, {} read after waiting 300 frames for 3D, {} waiting for 3D now; ~{:.0f} us per read",
			last, s.streamed, s.late, s.overflowFrames, s.deferredNeighbour, s.gaveUp, s.waiting3D, classifyEstimateMs_ * 1000.0);
	}

	double Registry::TakeTraceClassifyMs()
	{
		const double ms = QpcToMs(classifyTicksForTrace_);
		classifyTicksForTrace_ = 0;
		return ms;
	}

	std::uint32_t Registry::TakeTraceClassifyLate()
	{
		const std::uint32_t n = lateForTrace_;
		lateForTrace_ = 0;
		return n;
	}

	std::uint32_t Registry::TakeTraceClassifyOverflow()
	{
		const std::uint32_t n = overflowForTrace_;
		overflowForTrace_ = 0;
		return n;
	}
}

// ---- (S2.2 C3) Window Lights Current in Ray Tracing (D-1) ----
namespace Util::LightRegistry
{
	std::string Registry::WindowCurrentStatus() const
	{
		if (!windowCurrentForRT_)
			return "off (old): Window Light's colours are made by Light Limit Fix's prepass, after Ray Tracing read the lights (one frame late there)";
		if (!globals::features::lightLimitFix.loaded)
			return "not running: Light Limit Fix is not loaded (Window Light's frame state is made by its prepass; without it there is none)";
		return std::format("running: Window Light's colours are made before Ray Tracing reads the lights ({} frames so far)", windowEarlyFrames_);
	}
}

// ---- (S2.2 C4) Importance and the published entries ----
namespace Util::LightRegistry
{
	namespace
	{
		struct PublishRead
		{
			float rgb[3]{};
			float fade = 0.0f;
			float radius = 0.0f;
			float pos[3]{};
			bool shadow = false;
			bool spot = false;
		};

		__declspec(noinline) void ReadPublishUnsafe(RE::BSLight* a_light, PublishRead& o)
		{
			auto* niLight = a_light->light.get();
			if (!niLight)
				return;
			const auto& data = niLight->GetLightRuntimeData();
			o.rgb[0] = data.diffuse.red;
			o.rgb[1] = data.diffuse.green;
			o.rgb[2] = data.diffuse.blue;
			o.fade = data.fade;
			o.radius = data.radius.x;
			o.pos[0] = niLight->world.translate.x;
			o.pos[1] = niLight->world.translate.y;
			o.pos[2] = niLight->world.translate.z;
			o.shadow = a_light->IsShadowLight();
			o.spot = o.shadow && static_cast<RE::BSShadowLight*>(a_light)->IsSpotLight();
		}

		bool ReadPublish(RE::BSLight* a_light, PublishRead* o_read)
		{
			__try {
				ReadPublishUnsafe(a_light, *o_read);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		float LodDimmerSafe(RE::BSLight* a_light)
		{
			__try {
				return Registry::LiveLodDimmer(a_light);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return 0.0f;
			}
		}
	}

	void Registry::PublishFrame()
	{
		// Once per frame, after a frame build this frame (items_ and the identity indices are this frame's).
		if (publishFrame_ == tickFrame_ || identityFrame_ != tickFrame_ || !listValid_)
			return;
		publishFrame_ = tickFrame_;
		const std::int64_t start = QpcNow();
		published_.clear();
		publishedLights_.clear();
		const auto eye = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraPosAdjust(0);
		const auto& llf = globals::features::lightLimitFix;
		const bool presenceOn = llf.loaded && llf.settings.PresenceFade;
		using namespace LightRegistryGpu;
		for (const auto& item : items_) {
			const auto* id = identity_.Find(item.light);
			if (!id || id->listedFrame != tickFrame_ || id->index != published_.size())
				continue;  // a duplicate (indexed at its first occurrence)
			auto* light = static_cast<RE::BSLight*>(const_cast<void*>(item.light));
			Entry e{};
			e.serial = id->serial;
			e.prevIndex = id->prevIndex;
			PublishRead r;
			if (item.niLight && ReadPublish(light, &r)) {
				const float lod = LodDimmerSafe(light);
				const float share = presence_.Share(item.light, presenceOn);
				const float level = share >= 0.0f ? share : 1.0f;
				const float rel[3] = { r.pos[0] - eye.x, r.pos[1] - eye.y, r.pos[2] - eye.z };
				const float d = std::sqrt(rel[0] * rel[0] + rel[1] * rel[1] + rel[2] * rel[2]);
				e.importance = LightRegistryCore::Importance(r.rgb, r.fade * lod * level, r.radius, d);
				std::uint32_t kind = r.spot ? kSpot : kPoint;
				std::uint32_t flags = r.shadow ? kShadowLight : 0u;
				if (const auto* c = traits_.Peek(item.light, item.niLight, item.owner)) {
					using C = LightCensus::Category;
					flags |= kClassified;
					const bool beam = c->category == C::WindowBeam || (c->window && c->spot && r.radius > LightCensus::kWindowBeamRadiusWide) ||
					                  (c->wsuSpot && r.radius > LightCensus::kWindowBeamRadiusWide);
					if (beam) {
						flags |= kWindowBeam;
						kind = kBeam;
					}
					if (c->category == C::Player || c->category == C::Actor)
						flags |= kCarried;
					if (c->traits.meshlessPlaced)
						flags |= kMeshless;
					if (c->category == C::Actor || c->category == C::Player || c->category == C::Effect || beam)
						flags |= kDynamic;
				}
				if (WindowLight::IsWindowLight(static_cast<RE::NiLight*>(const_cast<void*>(item.niLight))))
					flags |= kFollowsWeather;
				e.kindFlags = kind | flags;
				e.posRadius[0] = rel[0];
				e.posRadius[1] = rel[1];
				e.posRadius[2] = rel[2];
				e.posRadius[3] = r.radius;
				e.colorLevel[0] = r.rgb[0];
				e.colorLevel[1] = r.rgb[1];
				e.colorLevel[2] = r.rgb[2];
				e.colorLevel[3] = level;
			}
			published_.push_back(e);
			publishedLights_.push_back(item.light);
		}
		const auto listedCount = static_cast<std::uint32_t>(published_.size());
		AppendDirectional();  // (S2.2 C6) the sun and the moon after the listed lights
		lastListedPublished_ = listedCount;
		const std::int64_t ticks = QpcNow() - start;
		permanentTicksThisFrame_ += ticks;
		permanentTicksForTrace_ += ticks;
	}

	std::string Registry::ImportanceStatus() const
	{
		if (publishFrame_ == UINT32_MAX)
			return "not running: no light list built yet (no world frame with Ray Tracing or Light Limit Fix)";
		std::vector<std::uint32_t> order;
		for (std::uint32_t i = 0; i < publishedLights_.size(); ++i)
			order.push_back(i);
		const auto n = std::min<std::size_t>(order.size(), 8);
		std::partial_sort(order.begin(), order.begin() + n, order.end(), [&](std::uint32_t a, std::uint32_t b) { return published_[a].importance > published_[b].importance; });
		std::string top;
		for (std::size_t k = 0; k < n; ++k) {
			const auto& e = published_[order[k]];
			const float d = std::sqrt(e.posRadius[0] * e.posRadius[0] + e.posRadius[1] * e.posRadius[1] + e.posRadius[2] * e.posRadius[2]);
			top += std::format("{}#{} {:.3g} ({:.0f} u)", k ? ", " : "", e.serial, e.importance, d);
		}
		return std::format("running: {} lights published (frame {}); top {} by importance: {}", publishedLights_.size(), publishFrame_, n, top.empty() ? "-" : top);
	}
}

// ---- (S2.2 C5) The GPU light table ----
namespace Util::LightRegistry
{
	void Registry::UploadTable()
	{
		if (publishFrame_ != tickFrame_ || uploadFrame_ == tickFrame_ || gpuFailed_)
			return;
		uploadFrame_ = tickFrame_;
		auto* device = globals::d3d::device;
		auto* context = globals::d3d::context;
		if (!device || !context) {
			gpuOffReason_ = "no D3D11 device";
			return;
		}
		const std::int64_t start = QpcNow();
		const auto& prevToCurrent = identity_.PrevToCurrent();
		const auto count = static_cast<std::uint32_t>(published_.size());
		const auto mapCount = static_cast<std::uint32_t>(prevToCurrent.size());
		const std::uint32_t needed = std::max({ count, mapCount, 1u });
		if (needed > gpuCapacity_) {
			const std::uint32_t capacity = LightRegistryGpu::GrowCapacity(gpuCapacity_, needed);
			gpuTable_ = nullptr;
			gpuMap_ = nullptr;
			gpuTableSrv_ = nullptr;
			gpuMapSrv_ = nullptr;
			const auto td = LightRegistryGpu::TableDesc(capacity);
			const auto md = LightRegistryGpu::MapDesc(capacity);
			const auto sd = LightRegistryGpu::SrvDesc(capacity);
			HRESULT hr = device->CreateBuffer(&td, nullptr, gpuTable_.put());
			if (SUCCEEDED(hr))
				hr = device->CreateBuffer(&md, nullptr, gpuMap_.put());
			if (SUCCEEDED(hr))
				hr = device->CreateShaderResourceView(gpuTable_.get(), &sd, gpuTableSrv_.put());
			if (SUCCEEDED(hr))
				hr = device->CreateShaderResourceView(gpuMap_.get(), &sd, gpuMapSrv_.put());
			if (FAILED(hr)) {
				gpuFailed_ = true;
				gpuOffReason_ = std::format("creating the buffers for {} entries failed (hr {:08X}); off for the session", capacity, static_cast<std::uint32_t>(hr));
				logger::warn("[LightRegistry] GPU light table not running: {}", gpuOffReason_);
				gpuTable_ = nullptr;
				gpuMap_ = nullptr;
				gpuTableSrv_ = nullptr;
				gpuMapSrv_ = nullptr;
				return;
			}
			logger::info("[LightRegistry] GPU light table: capacity {} entries ({} + {} bytes)", capacity, td.ByteWidth, md.ByteWidth);
			gpuCapacity_ = capacity;
		}
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (count > 0 && SUCCEEDED(context->Map(gpuTable_.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, published_.data(), count * sizeof(LightRegistryGpu::Entry));
			context->Unmap(gpuTable_.get(), 0);
		}
		if (mapCount > 0 && SUCCEEDED(context->Map(gpuMap_.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
			std::memcpy(mapped.pData, prevToCurrent.data(), mapCount * sizeof(std::uint32_t));
			context->Unmap(gpuMap_.get(), 0);
		}
		gpuEntries_ = count;
		gpuMapEntries_ = mapCount;
		++gpuUploads_;
		gpuOffReason_.clear();
		const std::int64_t ticks = QpcNow() - start;
		permanentTicksThisFrame_ += ticks;
		permanentTicksForTrace_ += ticks;
	}

	std::string Registry::GpuTableStatus() const
	{
		if (!gpuOffReason_.empty())
			return "not running: " + gpuOffReason_;
		return std::format("running: {} entries and a {}-entry previous-to-current map, capacity {} ({} KB); {} uploads; nothing reads it yet (R / F families)",
			gpuEntries_, gpuMapEntries_, gpuCapacity_, gpuCapacity_ * (sizeof(LightRegistryGpu::Entry) + 4) / 1024, gpuUploads_);
	}
}

// ---- (S2.2 C6) The sun and the moon ----
namespace Util::LightRegistry
{
	namespace
	{
		struct SunRead
		{
			float dir[3]{};
			float rgb[3]{};
			bool ok = false;
		};

		__declspec(noinline) void ReadSunUnsafe(SunRead& o)
		{
			auto* smState = globals::game::smState;
			auto* node = smState ? smState->shadowSceneNode[0] : nullptr;
			auto* sun = node ? node->GetRuntimeData().sunLight : nullptr;
			auto* light = sun ? skyrim_cast<RE::NiDirectionalLight*>(sun->light.get()) : nullptr;
			if (!light)
				return;
			const auto d = light->GetWorldDirection();
			o.dir[0] = d.x;
			o.dir[1] = d.y;
			o.dir[2] = d.z;
			const auto& data = light->GetLightRuntimeData();
			o.rgb[0] = data.diffuse.red * data.fade;
			o.rgb[1] = data.diffuse.green * data.fade;
			o.rgb[2] = data.diffuse.blue * data.fade;
			o.ok = true;
		}

		bool ReadSun(SunRead* o_read)
		{
			__try {
				ReadSunUnsafe(*o_read);
				return o_read->ok;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}
	}

	void Registry::SetDirectional(const RE::NiPoint3 a_dirs[3], const float a_strength[3], DirectionalCaster a_dominant, float a_weight)
	{
		Tick();
		auto& d = directional_;
		d.frame = tickFrame_;
		for (int i = 0; i < 3; ++i) {
			d.dirs[i][0] = a_dirs[i].x;
			d.dirs[i][1] = a_dirs[i].y;
			d.dirs[i][2] = a_dirs[i].z;
			d.strength[i] = a_strength[i];
		}
		d.dominant = a_dominant;
		d.weight = a_weight;
	}

	void Registry::AppendDirectional()
	{
		using namespace LightRegistryGpu;
		SunRead sun;
		if (!ReadSun(&sun)) {
			directionalSource_ = "no engine sun light";
			return;
		}
		const bool skySync = directional_.frame != UINT32_MAX && tickFrame_ - directional_.frame <= 2u;
		float sunDir[3] = { sun.dir[0], sun.dir[1], sun.dir[2] };
		float moonDir[3]{};
		DirectionalCaster dominant = DirectionalCaster::Sun;
		float weight = 1.0f;
		if (skySync) {
			const auto& d = directional_;
			std::copy_n(d.dirs[0], 3, sunDir);
			// The moon entry: the dominant moon, else the stronger one.
			const int moon = d.dominant == DirectionalCaster::Secunda || (d.dominant != DirectionalCaster::Masser && d.strength[2] > d.strength[1]) ? 2 : 1;
			std::copy_n(d.dirs[moon], 3, moonDir);
			dominant = d.dominant;
			weight = d.weight;
			directionalSource_.clear();
		} else {
			directionalSource_ = "engine";
		}
		const bool moonDominant = dominant == DirectionalCaster::Masser || dominant == DirectionalCaster::Secunda;
		for (int k = 0; k < 2; ++k) {
			Entry e{};
			e.serial = k == 0 ? LightRegistryCore::kSunSerial : LightRegistryCore::kMoonSerial;
			e.prevIndex = lastListedPublished_ == UINT32_MAX ? kNone : lastListedPublished_ + static_cast<std::uint32_t>(k);
			const bool isDominant = k == 0 ? dominant == DirectionalCaster::Sun : moonDominant;
			e.kindFlags = kDirectional | (isDominant ? kDominant : 0u);
			const float* dir = k == 0 ? sunDir : moonDir;
			e.posRadius[0] = dir[0];
			e.posRadius[1] = dir[1];
			e.posRadius[2] = dir[2];
			const float level = isDominant ? weight : 0.0f;
			e.colorLevel[0] = sun.rgb[0];
			e.colorLevel[1] = sun.rgb[1];
			e.colorLevel[2] = sun.rgb[2];
			e.colorLevel[3] = level;
			const float m = std::max({ sun.rgb[0], sun.rgb[1], sun.rgb[2] }) * level;
			e.importance = std::isfinite(m) && m > 0.0f ? m : 0.0f;  // a directional light covers the view: no distance term
			published_.push_back(e);
		}
	}

	std::string Registry::DirectionalStatus() const
	{
		if (directionalSource_ == "engine")
			return std::format("running: from the engine sun light (Sky Sync {}; no hand-over)", globals::features::skySync.loaded ? "has not set it in the last 2 frames" : "not loaded");
		if (!directionalSource_.empty())
			return "not running: " + directionalSource_;
		static constexpr const char* kNames[] = { "Sun", "Masser", "Secunda", "None" };
		return std::format("running: from Sky Sync's hand-over (dominant {}, weight {:.2f}, phase {})", kNames[std::min<int>(static_cast<int>(directional_.dominant), 3)],
			directional_.weight, static_cast<int>(handover_.phase));
	}
}
