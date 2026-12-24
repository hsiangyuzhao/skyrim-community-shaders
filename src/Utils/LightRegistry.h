#pragma once

// (S2.1, specs/spec-s21.md §3; tools/screfrender/s21-definitions.md) The light registry's engine side: one owner of "which lights exist this
// frame" (the frame list), of light identity (LightRegistryCore::IdentityTable) and of presence (Light Limit Fix's A2 table, moved here
// verbatim; its views PresenceShare / EffectiveLodDimmer / OrdinaryLodDimmer). Render thread only (every consumer is: Ray Tracing's
// Prepass, Light Limit Fix's Prepass, Window Light). Light Limit Fix stays the uploader.

#include "Utils/LightCensus.h"
#include "Utils/LightKinds.h"
#include "Utils/LightSwitch.h"
#include "Utils/LightRegistryCore.h"
#include "Utils/LightRegistryGpu.h"
#include "Utils/LightRegistryTraits.h"

#include "Features/LightLimitFix.h"

#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace Util::LightRegistry
{
	/// (54g) The thread that renders the world: the game's main thread (RE::Main::threadID, (54i) read at the running game's offset and checked
	/// to be a running thread of this process), else the thread that loaded the plugin, else the caller's.
	std::uint32_t WorldThreadId(const char** o_source = nullptr);  // o_source: which one, for the log

	using LiveTable = LightRegistryCore::PresenceTable<LightLimitFix::LightData, LookTraits>;
	using Copy = LightRegistryCore::CopyOut<LightLimitFix::LightData>;

	/// (S2.2 C6) The bodies of the sun / moon hand-over (SkySync::Caster's values, in its order).
	enum class DirectionalCaster : std::uint8_t
	{
		Sun,
		Masser,
		Secunda,
		None
	};
	using SunMoonHandover = LightRegistryCore::DirectionalHandover<RE::NiPoint3, DirectionalCaster>;

	/// (S2.1-fix SF1) Consumers that keep per-light state by address (Observe never trims an identity one of them holds).
	enum class Holder : std::uint8_t
	{
		RayTracing,  // the Selector's History
		Count
	};

	class Registry
	{
	public:
		static Registry& Get();

		// ---- frame ----
		/// The frame's light list (activeLights, then activeShadowLights; non-null, in order, duplicates kept), built once per frame by the
		/// first consumer (raw pointers, as each consumer's own walk kept them; valid within the frame's prepasses, until ReleaseFrame). False: the
		/// engine lists could not be read.
		bool FrameLights(std::vector<RE::BSLight*>& o_lights);
		/// The last consumer of the frame (Light Limit Fix's upload) drops the list (a later call this frame walks the lists again).
		void ReleaseFrame();

		// ---- identity ----
		[[nodiscard]] std::uint32_t SerialOf(const RE::BSLight* a_light) const { return identity_.SerialOf(a_light); }
		[[nodiscard]] const LightRegistryCore::IdentityTable& Identity() const { return identity_; }

		// ---- kinds ----
		/// What a light is (LightKind.h), the one answer for every effect. Kinds of lights on actors, spells and objects are there at the first
		/// call. A light placed on its own is Unknown until something needs its surroundings (this call does not make it): treat Unknown as an
		/// ordinary light. World thread.
		LightKind::Kind KindOf(RE::BSLight* a_light);
		/// The facts behind it; null when the light does not read.
		const LightKind::Facts* KindFactsOf(RE::BSLight* a_light);

		// ---- lights turned off by the user (LightSwitch.h, LightSwitches.cpp) ----
		/// The rules; every change goes through here. They act only with Light Limit Fix and Inverse Square Lighting loaded.
		[[nodiscard]] const LightKind::Switches& Switches() const { return switches_; }
		template <class Edit>
		void EditSwitches(Edit&& a_edit)
		{
			a_edit(switches_);
			++switchesRevision_;
		}
		/// The "Inverse Square Lighting" section of the settings.
		void LoadSwitches(const nlohmann::json& a_section);
		void SaveSwitches(nlohmann::json& o_section) const;
		/// That section as the user's settings file holds it: read from it, or written to it without an error (State::Load, State::Save).
		void NoteSwitchesOnDisk(const nlohmann::json& a_section);
		[[nodiscard]] bool SwitchesUnsaved() const;
		void ResetSwitches();  ///< the lists stay
		void SetEditorSwitches(bool a_regularOff, bool a_inverseSquareOff);
		[[nodiscard]] static bool SwitchesWork();
		/// The user's factor on a light's brightness this frame: 1 unless a rule or a fade touches it. FillLightData is its only reader.
		[[nodiscard]] float UserLevel(const RE::BSLight* a_light) const;

		/// One light for the page, also when it is off. The pointers are good until the frame's lists change: not to be kept.
		struct SceneLight
		{
			RE::BSLight* light = nullptr;
			RE::NiLight* niLight = nullptr;
			RE::TESObjectREFR* owner = nullptr;
			LightKind::Kind kind = LightKind::Kind::Unknown;
			LightKind::Facts facts;
			LightKind::Verdict::Why why = LightKind::Verdict::Why::On;
			float brightness = 1.0f;
			bool gaveUp = false;   ///< lit without its kind known
			bool listed = false;   ///< in the saved list
			bool byHand = false;   ///< off until it is gone
			bool lasting = false;  ///< it can be saved
		};
		/// The world thread runs now (the page shows nothing of this section from another one).
		[[nodiscard]] bool OnWorldThread() const;
		/// All lights the game has now; while it is called, kinds are worked out for all of them.
		void SceneLights(std::vector<SceneLight>& o_lights);
		void TurnLight(const void* a_light, bool a_off, std::string_view a_name);  // a_light: SceneLight::light, only compared
		void TurnKindHere(LightKind::Kind a_kind, bool a_off);
		void TurnAllOn();  // Switches::TurnAllOn, and what was turned off by hand for the moment
		/// How far from there the nearest flame, glow, light and window are (up to LightKind::SourceTable::kShownReach), for the page.
		[[nodiscard]] LightKind::Surroundings NearestTo(const RE::NiPoint3& a_position) const;
		[[nodiscard]] KindTable::Cost LookingAround() const { return kinds_.GetCost(); }
		struct Place
		{
			LightKind::Record record;
			std::string name;
		};
		[[nodiscard]] Place CurrentPlace() const;
		[[nodiscard]] LightKind::OffState StateOf(const LightKind::OffLight& a_off) const;

		// ---- traits (S2.2) ----
		/// (C1) The census classifier cache (LightCensus::ClassifyCached is its only reader and writer).
		LightRegistryCore::TraitCache<LightCensus::ClassEntry>& Traits() { return traits_; }

		// ---- Classify Lights During Loading (S2.2 C2) ----
		/// The "Light Registry" block of SettingsUser.json (State::Load / State::Save: loaded whatever features are on).
		void LoadSettings(const nlohmann::json& a_block);
		void SaveSettings(nlohmann::json& o_block) const;
		/// The saved switch (default on = new). Read once per frame (latched).
		bool& ClassifyDuringLoading() { return classifyDuringLoading_; }
		/// The census reads a consumer may make this frame: a_old in the old mode, 0 in the new one (the registry reads, consumers use the cache).
		std::uint32_t ConsumerClassifyBudget(std::uint32_t a_old);
		[[nodiscard]] std::string ClassifyStatus() const;
		/// Present (State::Reset), once per presented frame: event sinks, the pass behind a loading screen, the GPU table.
		void OnPresent();
		void OnLoadingMenu(bool a_open);
		void OnFaderMenu(bool a_open);  // (S2.2a-fix F3)
		void OnPositionPlayer(int a_stage);
		/// (S2.2a-fix F3) SKSE kPostLoadGame (main thread, behind the loading screen of a save load): the load pass.
		void OnPostLoadGame();
		/// (S2.2a-fix F3) SKSE kDataLoaded (main thread): the world thread, before the first frame list.
		void SetMainThread();
		/// F7 lr_classify_ms / lr_classify_late / lr_classify_overflow since the previous row.
		double TakeTraceClassifyMs();
		std::uint32_t TakeTraceClassifyLate();
		std::uint32_t TakeTraceClassifyOverflow();

		// ---- Window Lights Current in Ray Tracing (S2.2 C3, D-1) ----
		/// Not saved, default on: Window Light's frame state is made in the frame build (before Ray Tracing reads the lights), not by Light Limit
		/// Fix's prepass after it. Acts only with Light Limit Fix loaded (which makes that state today).
		bool& WindowCurrentForRT() { return windowCurrentForRT_; }
		[[nodiscard]] std::string WindowCurrentStatus() const;

		// ---- importance and the published table (S2.2 C4 / C5) ----
		/// This frame's entries (the GPU light table's contents), built once per frame at present after the frame build.
		[[nodiscard]] const std::vector<LightRegistryGpu::Entry>& Published() const { return published_; }
		[[nodiscard]] std::string ImportanceStatus() const;
		/// (C5) The GPU light table (D3D11, Utils/LightRegistryGpu.h): created on first use, refilled each frame; nothing binds it yet.
		[[nodiscard]] std::string GpuTableStatus() const;
		[[nodiscard]] ID3D11ShaderResourceView* GpuTableSrv() const { return gpuTableSrv_.get(); }
		[[nodiscard]] ID3D11ShaderResourceView* GpuPrevToCurrentSrv() const { return gpuMapSrv_.get(); }

		// ---- sun and moon (S2.2 C6) ----
		/// The hand-over that drives the directional entries and the Combined light model's direction (Sky Sync steps it).
		SunMoonHandover& Handover() { return handover_; }
		/// Sky Sync, after its hand-over step: each body's direction and strength, and the result (the directional entries).
		void SetDirectional(const RE::NiPoint3 a_dirs[3], const float a_strength[3], DirectionalCaster a_dominant, float a_weight);
		[[nodiscard]] std::string DirectionalStatus() const;

		// ---- presence ----
		LiveTable& Presence() { return presence_; }
		/// (53s) Lights Fade In and Out: how far a light had faded in at the last Light Limit Fix upload (smoothed level / its target, 0 - 1; 0 for
		/// a light not tracked: new to the lists); -1 when Lights Fade In and Out is off (Ray Tracing's Fade Without Flashes then has nothing to
		/// follow).
		[[nodiscard]] float PresenceShare(const RE::BSLight* a_light) const;
		/// (53s) The lodDimmer Light Limit Fix, Ray Tracing's selection and the published importance use for a light: the engine's, or for an omni /
		/// hemi shadow light with Keep Lit: Also Beyond Shadow Distance, max(engine, OrdinaryLodDimmer).
		static float EffectiveLodDimmer(RE::BSLight* a_light);
		/// (53s) The fade an ordinary (non-shadow) light gets at this light's distance from the camera: indoors the cell's light fade distances
		/// (its lighting template's when it inherits them): 1 before Light Fade Begin, linear to 0 at Light Fade End; outdoors the game's
		/// fLightLODStartFade / fLightLODRange (read at run time): 1 - ((d - start) / range)^2 past start.
		static float OrdinaryLodDimmer(const RE::BSLight* a_light);

		// ---- cost ----
		/// This frame list's cost and size (F7 header): the last frame's and the average ms, the lights listed, carried over and new.
		[[nodiscard]] std::string CostStatus() const;
		/// F7 lr_cost_ms: the value since the previous trace row (one row per frame while tracing).
		double TakeTraceCostMs();
		/// (S2.1-fix) A trace starts: the per-row counters start from zero.
		void OnTraceStart();

		// ---- holders (S2.1-fix SF1) ----
		/// A consumer that keeps per-light state keyed by address registers here; the identity table never trims an address a holder holds.
		void SetHolder(Holder a_holder, std::function<bool(const void*)> a_holds) { holders_[static_cast<int>(a_holder)] = std::move(a_holds); }

	private:
		KindTable& Kinds();  // let go of the last place first
		KindTable kinds_;
		std::atomic<bool> placeLeft_{ false };  // set by the menu events, on any thread

		static constexpr double kPrepareMs = 0.3, kBlackPrepareMs = 8.0, kLoadPrepareMs = 250.0;
		static double QpcSeconds();
		void UpdateLevels(const std::vector<RE::BSLight*>& a_lights);
		void DropTurnedOff(std::vector<RE::BSLight*>& io_lights) const;
		void PrepareKindsDuringLoading(const std::vector<RE::BSLight*>& a_lights, double a_ms, bool a_arrived);
		[[nodiscard]] KindTable::Now KindNow() const { return { playedSeconds_, tickFrame_ }; }
		LightKind::Switches switches_;
		std::uint32_t switchesRevision_ = 1;
		nlohmann::json switchesOnDisk_;
		struct Level
		{
			std::uint32_t serial = 0;       // KindTable::Entry::serial
			const void* niLight = nullptr;  // only compared
			LightKind::Identity identity;
			LightKind::Record scene;
			std::string sceneName;
			std::uint32_t revision = 0;
			bool listed = false;
			bool byHand = false;
			std::uint32_t sceneKindsOff = 0;
			LightKind::Verdict verdict;
			LightKind::Fade fade;
			std::uint32_t frame = 0;
		};
		std::unordered_map<const RE::BSLight*, Level> levels_;  // empty: no rule, no fade, nothing is done
		bool turnedOffByHand_ = false;
		bool levelsWanted_ = false;  // last frame
		double AdvanceClock();  // once a frame; the frame's seconds
		std::uint32_t clockFrame_ = UINT32_MAX;
		double clockSeconds_ = 0.0;   // the wall clock at the last frame
		double playedSeconds_ = 0.0;  // sum of the frames' times: stands still behind loading screens
		std::uint32_t levelListFrame_ = UINT32_MAX;
		std::uint32_t levelFrame_ = UINT32_MAX;
		std::uint32_t viewFrame_ = UINT32_MAX;
		void Tick();  // the frame roll-over (cost, the latched switch)
		static bool CollectLists(std::vector<RE::BSLight*>* o_lights);
		[[nodiscard]] bool Held(const void* a_light) const;
		// (S2.2 C2) Classify Lights During Loading.
		enum class PassWhy : std::uint8_t
		{
			Arrival,       // the teleport's finish, behind the loading screen
			LoadingFrame,  // a frame behind the loading screen
			SaveLoad       // (S2.2a-fix F3) SKSE's post-load-game, behind a save load's loading screen
		};
		void LoadPass(PassWhy a_why);
		void RunQueue(bool a_black);
		[[nodiscard]] double BlackWindowMs() const;
		LightRegistryCore::DeferTable deferred_;  // (S2.2a-fix F4)
		void RegisterSinks();
		void PublishFrame();  // (S2.2 C4)
		std::uint32_t publishFrame_ = UINT32_MAX;
		std::vector<LightRegistryGpu::Entry> published_;
		std::vector<const void*> publishedLights_;  // the BSLight of each listed entry (the readout's labels)
		void UploadTable();  // (S2.2 C5)
		std::uint32_t uploadFrame_ = UINT32_MAX;
		winrt::com_ptr<ID3D11Buffer> gpuTable_, gpuMap_;
		winrt::com_ptr<ID3D11ShaderResourceView> gpuTableSrv_, gpuMapSrv_;
		std::uint32_t gpuCapacity_ = 0, gpuEntries_ = 0, gpuMapEntries_ = 0;
		std::uint64_t gpuUploads_ = 0;
		std::string gpuOffReason_ = "no frame published yet";
		bool gpuFailed_ = false;
		SunMoonHandover handover_;  // (S2.2 C6)
		struct DirectionalState
		{
			std::uint32_t frame = UINT32_MAX;  // the frame Sky Sync last set it
			float dirs[3][3]{};
			float strength[3]{};
			DirectionalCaster dominant = DirectionalCaster::None;
			float weight = 1.0f;
		} directional_;
		std::string directionalSource_ = "no frame published yet";
		std::uint32_t lastListedPublished_ = UINT32_MAX;  // last frame's listed entries (the directional entries follow them)
		void AppendDirectional();
		bool windowCurrentForRT_ = true;  // (S2.2 C3) not saved
		std::uint32_t windowEarlyFrame_ = UINT32_MAX;
		std::uint64_t windowEarlyFrames_ = 0;
		bool classifyDuringLoading_ = true;  // saved ("Light Registry"."Classify Lights During Loading")
		bool classifyNew_ = true;            // latched per frame
		LightRegistryCore::LoadGate loadGate_;
		std::mutex gateMutex_;  // the gate is fed by event sinks
		std::uint32_t renderThread_ = 0;  // the thread that builds the frame list (the world's)
		bool sinksRegistered_ = false, playerSinkRegistered_ = false;
		double classifyEstimateMs_ = LightRegistryCore::kClassifyEstimateStartMs;
		struct ClassifyStats
		{
			std::uint32_t arrival = 0, loadingFrames = 0, saveLoad = 0, skipped3D = 0;  // the last loading screen
			std::uint32_t black = 0;                                                     // read in its black-screen window
			std::uint64_t deferredNeighbour = 0, gaveUp = 0;                             // (S2.2a-fix F4) since then
			double loadMs = 0.0;
			bool capHit = false;
			std::uint64_t streamed = 0, late = 0, overflowFrames = 0;  // since then
			std::uint32_t waiting3D = 0;                               // this frame's queue
			std::uint32_t loads = 0;
		} classifyStats_;
		std::int64_t classifyTicksThisFrame_ = 0, classifyTicksForTrace_ = 0;
		std::uint32_t lateForTrace_ = 0, overflowForTrace_ = 0;

		LightRegistryCore::IdentityTable identity_;
		LightRegistryCore::TraitCache<LightCensus::ClassEntry> traits_;  // (S2.2 C1)
		LiveTable presence_;
		std::uint32_t tickFrame_ = UINT32_MAX;
		std::uint32_t listFrame_ = UINT32_MAX;
		std::uint32_t identityFrame_ = UINT32_MAX;
		bool listValid_ = false;
		bool listReleased_ = true;
		std::vector<RE::BSLight*> list_;
		std::vector<LightRegistryCore::ListItem> items_;
		std::function<bool(const void*)> holders_[static_cast<int>(Holder::Count)];

		std::int64_t costTicksThisFrame_ = 0, costTicksForTrace_ = 0;  // list walk, reads, observe pass, list copies
		double costLastFrameMs_ = 0.0, costEmaMs_ = -1.0;
	};

	inline Registry& Get() { return Registry::Get(); }
}
