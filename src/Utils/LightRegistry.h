#pragma once

// (S2.1, specs/spec-s21.md §3; tools/screfrender/s21-definitions.md) The light registry's engine side: one owner of "which lights exist this
// frame" (the frame list), of light identity (LightRegistryCore::IdentityTable) and of presence (Light Limit Fix's A2 table, moved here
// verbatim; its views PresenceShare / EffectiveLodDimmer / OrdinaryLodDimmer). Render thread only (every consumer is: Ray Tracing's
// Prepass, Light Limit Fix's Prepass, Window Light). Light Limit Fix stays the uploader.
//
// Light Registry Mirror Check (S21.4; TEMPORARY, delete in S2.2 with LegacyLights): while on (default, not saved), the pre-S2.1 code runs
// beside the registry (each consumer's own walk of the engine lists, the frozen A2 copy, the old lodDimmer functions, the old History
// identity test) and the consumer uses the LEGACY result wherever the two differ, so behaviour stays that of cd27bce70. Mismatches are
// counted (status line, F7 lr_mirror_mismatches) and the first of each kind is logged.

#include "Utils/LegacyLights.h"
#include "Utils/LightCensus.h"
#include "Utils/LightRegistryCore.h"
#include "Utils/LightRegistryGpu.h"
#include "Utils/LightRegistryTraits.h"

#include "Features/LightLimitFix.h"

#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace Util::LightRegistry
{
	/// (54g) The thread that renders the world: the game's main thread (RE::Main::threadID, (54i) read at the running game's offset and checked
	/// to be a running thread of this process), else the thread that loaded the plugin, else the caller's.
	std::uint32_t WorldThreadId(const char** o_source = nullptr);  // o_source: which one, for the log

	using LiveTable = LightRegistryCore::PresenceTable<LightLimitFix::LightData, LookTraits>;
	using LegacyTable = LegacyLights::A2;  // TEMPORARY (S2.2: delete)
	using Copy = LightRegistryCore::CopyOut<LightLimitFix::LightData>;

	/// What the Mirror Check compares (S21.4).
	enum class Kind : std::uint8_t
	{
		List,
		PresenceLight,
		PresenceCopies,
		PresenceShare,
		LodDimmer,
		HistoryIdentity,
		Trait,        // (S2.2 C1) the census classifier cache (TEMPORARY, S2.2b: delete with the Mirror Check)
		Directional,  // (S2.2 C6) the sun / moon hand-over (TEMPORARY, S2.2b: delete with the Mirror Check)
		Selector,     // (S3.1a C7) RT's point-light selection against the frozen copy (TEMPORARY: delete with LegacyPointLights.cpp)
		Count
	};
	[[nodiscard]] const char* KindName(Kind a_kind);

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
		/// The list a consumer works on: the frame list, verified while the Mirror Check runs against the consumer's own walk (pre-S2.1),
		/// which is used instead when the two differ (verify-then-trust, spec-s21 §3.3). a_consumer names it in the mismatch detail.
		bool ConsumerLights(const char* a_consumer, std::vector<RE::BSLight*>& o_lights);
		/// The last consumer of the frame (Light Limit Fix's upload) drops the list (a later call this frame walks the lists again).
		void ReleaseFrame();

		// ---- identity ----
		[[nodiscard]] std::uint32_t SerialOf(const RE::BSLight* a_light) const { return identity_.SerialOf(a_light); }
		/// Ray Tracing's History reset ("a new light at the address of an old one"): the registry's serial differs from the one the History
		/// was made with. While the Mirror Check runs, the pre-S2.1 rule (the History's NiLight differs) decides when the two disagree.
		bool HistoryReset(const RE::BSLight* a_light, const void* a_historyNiLight, std::uint32_t a_historySerial, const void* a_niLight);
		[[nodiscard]] const LightRegistryCore::IdentityTable& Identity() const { return identity_; }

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
		/// The hand-over that drives the directional entries (Sky Sync steps it; SkySync::CombinedHandover moved, its copy kept beside it
		/// while the Mirror Check runs, kind Directional).
		SunMoonHandover& Handover() { return handover_; }
		/// Sky Sync, after its hand-over step: each body's direction and strength, and the result (the directional entries).
		void SetDirectional(const RE::NiPoint3 a_dirs[3], const float a_strength[3], DirectionalCaster a_dominant, float a_weight);
		[[nodiscard]] std::string DirectionalStatus() const;

		// ---- presence ----
		LiveTable& Presence() { return presence_; }
		LegacyTable& LegacyPresence() { return legacyPresence_; }  // TEMPORARY (S2.2: delete)
		/// (53s) How far a light had faded in at the last Light Limit Fix upload (LightLimitFix::PresenceShare's contract).
		float PresenceShare(const RE::BSLight* a_light);
		/// (S3.1a C6) PresenceShare's answer without counting a Mirror Check disagreement (the Selector's Gather; Select's asks repeat PresenceShare).
		float PeekPresenceShare(const RE::BSLight* a_light);
		/// (53s) The lodDimmer Light Limit Fix and Ray Tracing's selection use for a light (LightLimitFix::EffectiveLodDimmer's contract).
		float EffectiveLodDimmer(RE::BSLight* a_light);
		/// (53s) The ordinary-light distance fade at this light's distance (LightLimitFix::OrdinaryLodDimmer's contract).
		static float OrdinaryLodDimmer(const RE::BSLight* a_light);
		/// (S2.2 C4) EffectiveLodDimmer's registry side without the Mirror Check (importance reads it).
		static float LiveLodDimmer(RE::BSLight* a_light);

		// ---- Mirror Check (TEMPORARY, S2.2: delete) ----
		/// Whether this frame runs the legacy code beside the registry (latched at the frame's first call).
		[[nodiscard]] bool MirrorActive();
		/// The menu switch: off stops the check for the session (the legacy state is no longer advanced, so it cannot resume).
		void SetMirrorWanted(bool a_on);
		[[nodiscard]] bool MirrorWanted() const { return mirrorWanted_; }
		[[nodiscard]] bool MirrorStopped() const { return mirrorStopped_; }
		/// (S2.1-fix SF2) Counts a mismatch; a_detail (a callable returning the detail text) is called only for the first mismatch of its kind
		/// in a frame, so a lasting divergence costs a counter per light, not a formatted string.
		template <class Detail>
		void Mismatch(Kind a_kind, Detail&& a_detail)
		{
			if (CountMismatch(a_kind))
				RecordMismatch(a_kind, a_detail());
		}
		/// Adds the QPC time of mirror-only work to this frame's cost.
		void AddMirrorTicks(std::int64_t a_ticks)
		{
			costTicksThisFrame_ += a_ticks;
			costTicksForTrace_ += a_ticks;
		}
		[[nodiscard]] std::string MirrorStatus() const;
		[[nodiscard]] std::uint32_t MirrorMismatchesLastFrame() const { return mismatchesLastFrame_; }
		[[nodiscard]] std::uint64_t MirrorMismatchesTotal() const { return mismatchesTotal_; }
		/// (S2.1-fix) Light Limit Fix, after its copies: PresenceShare compared for every key of both tables (whatever Ray Tracing asks).
		void SweepPresenceShare();
		/// F7 lr_mirror_mismatches / lr_mirror_ms / lr_cost_ms: the values since the previous trace row (one row per frame while tracing).
		std::uint32_t TakeTraceMismatches()
		{
			const std::uint32_t n = mismatchesForTrace_;
			mismatchesForTrace_ = 0;
			return n;
		}
		double TakeTraceMirrorMs();
		double TakeTraceCostMs();
		/// (S2.1-fix) A trace starts: the per-row counters start from zero.
		void OnTraceStart();
		[[nodiscard]] double MirrorCostLastFrameMs() const { return costLastFrameMs_; }
		[[nodiscard]] double CostLastFrameMs() const { return permanentLastFrameMs_; }

		// ---- holders (S2.1-fix SF1) ----
		/// A consumer that keeps per-light state keyed by address registers here; the identity table never trims an address a holder holds.
		void SetHolder(Holder a_holder, std::function<bool(const void*)> a_holds) { holders_[static_cast<int>(a_holder)] = std::move(a_holds); }

		/// RAII: the enclosed mirror-only work counts toward the cost.
		class MirrorTimer
		{
		public:
			explicit MirrorTimer(bool a_on);
			~MirrorTimer();
			MirrorTimer(const MirrorTimer&) = delete;
			MirrorTimer& operator=(const MirrorTimer&) = delete;

		private:
			std::int64_t start_ = 0;  // 0: not timing (off, or nested inside another MirrorTimer)
			bool on_ = false;         // (S3.1a-fix N1) counted in the nesting depth
		};

	private:
		void Tick();  // the frame roll-over (counters, cost, the latched switch)
		static bool CollectLists(std::vector<RE::BSLight*>* o_lights);
		bool CountMismatch(Kind a_kind);  // true: the first of its kind this frame (format the detail)
		void RecordMismatch(Kind a_kind, const std::string& a_detail);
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
		[[nodiscard]] bool OnWorldThread() const;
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
		LegacyTable legacyPresence_;  // TEMPORARY (S2.2: delete)
		std::uint32_t tickFrame_ = UINT32_MAX;
		std::uint32_t listFrame_ = UINT32_MAX;
		std::uint32_t identityFrame_ = UINT32_MAX;
		bool listValid_ = false;
		bool listReleased_ = true;
		std::vector<RE::BSLight*> list_;
		std::vector<LightRegistryCore::ListItem> items_;
		std::function<bool(const void*)> holders_[static_cast<int>(Holder::Count)];

		bool mirrorWanted_ = true;
		bool mirrorStopped_ = false;
		bool mirrorThisFrame_ = false;
		std::string mirrorOffReason_;  // why the check does not run (empty: it runs, or the switch stopped it)
		bool fadeOffThisFrame_ = false;  // Lights Fade In and Out off (or Light Limit Fix not loaded): the presence kinds compare nothing
		std::uint32_t mismatchesThisFrame_ = 0, mismatchesLastFrame_ = 0, mismatchesForTrace_ = 0;
		std::uint64_t mismatchesTotal_ = 0;
		std::uint64_t mismatchesByKind_[static_cast<int>(Kind::Count)]{};
		std::uint32_t detailFrame_[static_cast<int>(Kind::Count)]{};  // the frame whose first mismatch of the kind was formatted (+1)
		bool loggedKind_[static_cast<int>(Kind::Count)]{};
		std::string lastMismatch_;
		std::int64_t costTicksThisFrame_ = 0, costTicksForTrace_ = 0;
		double costLastFrameMs_ = 0.0, costEmaMs_ = -1.0;
		std::int64_t permanentTicksThisFrame_ = 0, permanentTicksForTrace_ = 0;  // list walk, reads, observe pass, list copies
		double permanentLastFrameMs_ = 0.0, permanentEmaMs_ = -1.0;
	};

	inline Registry& Get() { return Registry::Get(); }

	/// Bit-for-bit equality of two light records (each field's bits; padding ignored). On a difference, o_field names the first one.
	bool SameLight(const LightLimitFix::LightData& a, const LightLimitFix::LightData& b, const char** o_field = nullptr);
	/// A light record as text for a mismatch log (hex bits of each field).
	std::string LightText(const LightLimitFix::LightData& a_light);
}
