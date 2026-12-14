#pragma once

// (S2.1, specs/spec-s21.md §3; tools/screfrender/s21-definitions.md) The light registry's pure core: no game, D3D or plugin dependency, so
// tools\screplay compiles it (selftest-lights). Two parts:
//   - IdentityTable: one entry per BSLight address (identity = address + NiLight; an allocation serial), the frame's listed order and the
//     previous <-> current index map (RTXDI's light index mapping; CPU only in S2.1).
//   - PresenceTable: Light Limit Fix's A2 "Lights Fade In and Out" state machine {target, level, rate}, MOVED VERBATIM from
//     LightLimitFix.cpp at cd27bce70 (UpdateLights :667-704 snap / clock, :776-818 step, :839-873 copies). The container is the same
//     std::unordered_map keyed by the light's address, and every insert / erase happens in the same order as before, because the copies'
//     iteration order is the light buffer's order (spec-s21 §0.5). Templated on the light "look" (LightLimitFix::LightData in the plugin, a
//     test type in screplay) through a Traits type that also supplies the distance function the old code used (NiPoint3::GetDistance).
// Precedents: NVIDIA RTX Remix LightManager (stable identity across frames, lights kept alive after the game stops submitting them),
// RTXDI light index mapping, Boksansky (Ray Tracing Gems ch. 13: attenuation to zero, no popping).

#include <algorithm>
#include <array>
#include <chrono>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace LightRegistryCore
{
	// Constants of A2 (the same values as LightLimitFix.h; the plugin static_asserts that they agree).
	inline constexpr float kPresenceSeconds = 0.28f;
	inline constexpr float kPresenceDrop = 0.02f;
	/// (S2.2 C6) Identity serials 1 and 2 are the directional entries (sun, moon); listed lights start at 3.
	inline constexpr std::uint32_t kSunSerial = 1, kMoonSerial = 2, kFirstListedSerial = 3;
	inline constexpr float kPresenceMoveUnits = 4.0f;
	inline constexpr double kPresenceGapSeconds = 0.2;
	inline constexpr float kPresenceJumpUnits = 4096.0f;

	// ------------------------------------------------------------------------------------------------------------------------------
	// Identity
	// ------------------------------------------------------------------------------------------------------------------------------
	struct ListItem
	{
		const void* light = nullptr;    // BSLight address (a key; never dereferenced here)
		const void* niLight = nullptr;  // null: no NiLight this frame (the observation is ignored for the identity)
		const void* owner = nullptr;    // the NiLight's user data (the census / Window Light identity input; recorded, not a key)
	};

	struct IdentityEntry
	{
		const void* niLight = nullptr;
		const void* owner = nullptr;
		std::uint32_t serial = 0;  // allocation serial: new when the address is new or its (non-null) NiLight changed
		std::uint32_t firstFrame = 0;
		std::uint32_t listedFrame = 0;      // last frame it was in the engine's lists
		std::uint32_t prevListedFrame = 0;  // the one before
		double listedSeconds = 0.0;
		std::uint32_t index = UINT32_MAX;      // dense index in this frame's list (first occurrence), UINT32_MAX = not listed this frame
		std::uint32_t prevIndex = UINT32_MAX;  // its index last frame (UINT32_MAX = not listed last frame)
	};

	/// (S2.2 C1) The census classifier cache, moved from LightCensus.cpp (g_classCache and TrimClassifierCache, statements unchanged): keyed by
	/// the BSLight address, an entry is valid while its NiLight and owner match. Entry needs niLight, owner and lastFrame members.
	template <class Entry>
	class TraitCache
	{
	public:
		/// A valid entry, marked asked-for this frame (the old lookup); null when absent or another light.
		Entry* Find(const void* a_light, const void* a_niLight, const void* a_owner, std::uint32_t a_frame)
		{
			if (auto it = map_.find(a_light); it != map_.end() && static_cast<const void*>(it->second.niLight) == a_niLight && static_cast<const void*>(it->second.owner) == a_owner) {
				auto& e = it->second;
				e.lastFrame = a_frame;
				return &e;
			}
			return nullptr;
		}
		/// The same test without marking it (the registry's queue: whether a listed light still needs a read).
		[[nodiscard]] const Entry* Peek(const void* a_light, const void* a_niLight, const void* a_owner) const
		{
			if (auto it = map_.find(a_light); it != map_.end() && static_cast<const void*>(it->second.niLight) == a_niLight && static_cast<const void*>(it->second.owner) == a_owner)
				return &it->second;
			return nullptr;
		}
		void Insert(const void* a_light, const Entry& a_entry) { map_[a_light] = a_entry; }
		/// Drops entries not asked for since a_maxAge frames; runs every 64 frames, or at once at 8192 entries.
		void Trim(std::uint32_t a_frame, std::uint32_t a_maxAge)
		{
			// Every 64 frames is enough: the entries are small and validated on every lookup.
			if (a_frame - lastTrim_ < 64u && map_.size() < 8192)
				return;
			lastTrim_ = a_frame;
			std::erase_if(map_, [&](const auto& a_entry) { return a_frame - a_entry.second.lastFrame > a_maxAge; });
		}
		[[nodiscard]] std::size_t Size() const { return map_.size(); }
		void Clear()
		{
			map_.clear();
			lastTrim_ = 0;
		}

	private:
		std::unordered_map<const void*, Entry> map_;
		std::uint32_t lastTrim_ = 0;
	};


	// ---- (S2.2 C4) Importance: one continuous score per entry, an estimate of its unshadowed screen contribution ----
	inline constexpr float kImportanceCoverCap = 4.0f;
	/// max(r, g, b) x fade x min((radius / max(d, 1))^2, 4) (RT's candidate score, PointLights.cpp:896-898, from the registry's inputs;
	/// Boksansky RTG ch. 13's attenuated-contribution proxy). 0 for an unlit, zero-radius or non-finite light. Published only (R6 adopts it).
	[[nodiscard]] inline float Importance(const float a_rgb[3], float a_fade, float a_radius, float a_distance)
	{
		const float intensity = std::max({ a_rgb[0], a_rgb[1], a_rgb[2] }) * a_fade;
		if (!(intensity > 0.0f) || !std::isfinite(intensity) || !(a_radius > 0.0f) || !std::isfinite(a_radius) || std::isnan(a_distance))
			return 0.0f;
		const float cover = a_radius / std::max(a_distance, 1.0f);
		return intensity * std::min(cover * cover, kImportanceCoverCap);
	}

	// ---- (S2.2 C2) Classify Lights During Loading: the pure parts (selftest-lights) ----

	/// A listed light the census has not read yet, as the streaming queue sees it.
	struct ClassifyCandidate
	{
		std::uint32_t item = 0;  // the caller's index
		float distance = 0.0f;   // from the camera (units)
		bool isNear = false;       // within the near radius (classified at once, up to the near limit)
	};
	/// The per-frame limits (s22-definitions S22.1): near lights at once up to nearLimit and while the frame's total stays under capMs; far
	/// lights nearest first while the total stays under farCapMs (part of capMs). Precedent: time-sliced streaming work (UE level streaming /
	/// World Partition time limits; Unity asyncUploadTimeSlice): a fixed per-frame budget, the rest carried over.
	struct ClassifyLimits
	{
		std::uint32_t nearLimit = 16;
		double capMs = 0.5;
		double farCapMs = 0.3;
	};
	struct ClassifyOutcome
	{
		std::uint32_t classified = 0;
		std::uint32_t nearClassified = 0;
		std::uint32_t nearLeft = 0;  // near lights carried over (cap or limit)
		bool overflow = false;       // nearLeft > 0
		double ms = 0.0;
	};
	inline constexpr double kClassifyEstimateStartMs = 0.05;
	/// (S2.2a-fix F3) The queue's limits while the picture still counts as black after a loading screen: no near limit, 8 ms (RayTracing's
	/// black budgets, 46k: kBlackCaptureBudgetMs = 8 ms). The window: RayTracing's Black Screen Window (default 200 ms), at most 4000 ms.
	inline constexpr ClassifyLimits kBlackClassifyLimits{ 0xFFFFFFFFu, 8.0, 8.0 };
	inline constexpr double kBlackWindowDefaultMs = 200.0;
	inline constexpr double kBlackWindowMaxMs = 4000.0;
	inline constexpr float kClassifyNearUnits = 4096.0f;
	inline constexpr float kClassifyNearMargin = 2048.0f;
	/// The near test: max(4096 u, radius + 2048 u).
	[[nodiscard]] inline bool ClassifyNear(float a_distance, float a_radius)
	{
		return a_distance < std::max(kClassifyNearUnits, a_radius + kClassifyNearMargin);
	}
	/// Orders a_candidates (near first, each group nearest first; stable) and calls a_classify(item) -> measured ms for each one that fits.
	/// A read is started only when the frame's total plus io_estimateMs (an EMA of measured reads) stays within the cap of its group.
	template <class F>
	ClassifyOutcome RunClassifyQueue(std::vector<ClassifyCandidate>& a_candidates, const ClassifyLimits& a_limits, double& io_estimateMs, F&& a_classify)
	{
		std::stable_sort(a_candidates.begin(), a_candidates.end(), [](const ClassifyCandidate& a, const ClassifyCandidate& b) {
			if (a.isNear != b.isNear)
				return a.isNear;
			return a.distance < b.distance;
		});
		ClassifyOutcome o;
		for (const auto& c : a_candidates) {
			if (c.isNear) {
				if (o.nearClassified >= a_limits.nearLimit || o.ms + io_estimateMs > a_limits.capMs) {
					++o.nearLeft;
					continue;
				}
			} else if (o.ms + io_estimateMs > std::min(a_limits.farCapMs, a_limits.capMs)) {
				break;
			}
			const double t = a_classify(c.item);
			o.ms += t;
			++o.classified;
			o.nearClassified += c.isNear ? 1u : 0u;
			io_estimateMs += (t - io_estimateMs) * 0.25;
		}
		o.overflow = o.nearLeft > 0;
		return o;
	}

	/// When the load pass may run (the engine side feeds it the loading menu, the Fader Menu and the teleport stages).
	/// (S2.2a-fix F3) No first-frame pass: after the loading screen the queue runs with the black-screen limits while the picture still counts
	/// as black (BlackWindow), then with the normal ones. No flag is armed, so a mode switch mid-session never runs an uncapped pass.
	class LoadGate
	{
	public:
		void LoadingMenu(bool a_open, double a_nowMs)
		{
			if (!a_open && open_) {
				closedMs_ = a_nowMs;
				closedOnce_ = true;
				midTeleport_ = false;
			}
			open_ = a_open;
		}
		void FaderMenu(bool a_open) { fader_ = a_open; }
		void Teleport(bool a_pre) { midTeleport_ = a_pre; }
		[[nodiscard]] bool LoadingOpen() const { return open_; }
		[[nodiscard]] bool MidTeleport() const { return midTeleport_; }
		/// At the teleport's finish (or SKSE's post-load-game): on the world thread, behind the loading screen.
		[[nodiscard]] bool AtFinish(bool a_newMode, bool a_worldThread) const { return a_newMode && open_ && a_worldThread; }
		/// On a frame behind the loading screen (not between the teleport's start and finish).
		[[nodiscard]] bool AtLoadingFrame(bool a_newMode, bool a_worldThread) const { return a_newMode && open_ && a_worldThread && !midTeleport_; }
		/// The black-screen window after a loading screen: new mode, the loading screen closed at least once, the Fader Menu still open and
		/// at most a_windowMs (clamped to kBlackWindowMaxMs) since it closed (RayTracing's 46k Black Screen Window rule).
		[[nodiscard]] bool BlackWindow(bool a_newMode, double a_nowMs, double a_windowMs) const
		{
			const double since = a_nowMs - closedMs_;
			return a_newMode && !open_ && closedOnce_ && fader_ && since >= 0.0 && since <= std::clamp(a_windowMs, 0.0, kBlackWindowMaxMs);
		}

	private:
		bool open_ = false;
		bool midTeleport_ = false;
		bool fader_ = false;
		bool closedOnce_ = false;
		double closedMs_ = 0.0;
	};

	/// (S2.2a-fix F2, review SF1) The new mode's walk over the frame's list. A listed light that is still cached is marked asked-for this
	/// frame (Find): the registry's own walk counts as asking, so a light no consumer asks about is never trimmed while listed and never read
	/// again while its identity (BSLight, NiLight, owner) is unchanged. a_onHit(item) runs for each hit (the legacy container's touch while
	/// the Mirror Check runs); a_emit(item) for each light that needs a read, once per light (both engine lists: once). Cost per frame: one
	/// hash lookup per listed light, one set insert per uncached one.
	template <class Cache, class OnHit, class Emit>
	void WalkListed(Cache& a_cache, const std::vector<ListItem>& a_items, std::uint32_t a_frame, OnHit&& a_onHit, Emit&& a_emit)
	{
		static thread_local std::unordered_set<const void*> emitted;
		emitted.clear();
		for (const auto& item : a_items) {
			if (a_cache.Find(item.light, item.niLight, item.owner, a_frame)) {
				a_onHit(item);
				continue;
			}
			if (!emitted.insert(item.light).second)
				continue;
			a_emit(item);
		}
	}

	/// (S2.2a-fix F4, review SF3 / N3) Lights whose read waits for 3D (their owner's, or a fixture neighbour's for a meshless light): retried
	/// every kDeferRetryFrames, classified anyway after kDeferGiveUpFrames (so none stays unclassified for good). Entries of lights no longer
	/// listed go at Forget.
	inline constexpr std::uint32_t kDeferRetryFrames = 8;
	inline constexpr std::uint32_t kDeferGiveUpFrames = 300;
	class DeferTable
	{
	public:
		enum class Try : std::uint8_t
		{
			Read,        // read now (not deferred, or its retry is due)
			Wait,        // deferred, retry not due
			ReadAnyway   // deferred for kDeferGiveUpFrames: read even without the 3D
		};
		[[nodiscard]] Try Ask(const void* a_light, std::uint32_t a_frame) const
		{
			const auto it = map_.find(a_light);
			if (it == map_.end())
				return Try::Read;
			if (a_frame - it->second.first >= kDeferGiveUpFrames)
				return Try::ReadAnyway;
			return a_frame - it->second.last >= kDeferRetryFrames ? Try::Read : Try::Wait;
		}
		void Deferred(const void* a_light, std::uint32_t a_frame)
		{
			auto [it, fresh] = map_.try_emplace(a_light, Entry{ a_frame, a_frame });
			if (!fresh)
				it->second.last = a_frame;
		}
		void Done(const void* a_light) { map_.erase(a_light); }
		/// Drops entries not seen for 64 frames (no longer listed).
		void Forget(std::uint32_t a_frame)
		{
			std::erase_if(map_, [&](const auto& e) { return a_frame - e.second.last > 64u + kDeferRetryFrames; });
		}
		[[nodiscard]] std::size_t Size() const { return map_.size(); }
		void Clear() { map_.clear(); }

	private:
		struct Entry
		{
			std::uint32_t first;
			std::uint32_t last;
		};
		std::unordered_map<const void*, Entry> map_;
	};

	// ---- (S2.2 C6) The directional entries' presence rule ----

	/// Sky Sync's sun / moon hand-over (SkySync::CombinedHandover: SkySync.h:153-180, Reset / Step in SkySync.cpp at 9f4cc0620), moved with its
	/// statements unchanged as the light registry's presence rule for directional entries (A2 stays the rule for points and spots: the same
	/// machine, two rule sets; both only ramp). Vec: RE::NiPoint3 in the plugin (Unitize / Dot / * / + as CommonLibSSE-NG); CasterT: an enum
	/// with Sun, Masser, Secunda, None. Only the original's two helpers are spelled out: SkySync::SmoothStep and DirectX::XMConvertToDegrees
	/// (x * (180.0f / XM_PI), XM_PI = 3.141592654f).
	template <class Vec, class CasterT>
	class DirectionalHandover
	{
	public:
		enum class Phase : std::uint8_t
		{
			Steady,
			Turn,
			FadeOut,
			FadeIn
		};

		static constexpr float FadeTime = 100.0f;     // game seconds: 5 real seconds at timescale 20
		static constexpr float TurnMaxAngle = 25.0f;  // degrees: closer than this, turn instead of fading
		static constexpr float Hysteresis = 1.25f;    // a new body must be this much brighter to take over

		Phase phase = Phase::Steady;
		CasterT dominant = CasterT::None;  // body whose direction the light uses now
		CasterT target = CasterT::None;    // body it is heading to
		float weight = 1.0f;               // hand-over brightness (1 outside a fade)
		float turnTimer = 0.0f;
		Vec turnFrom = { 0.0f, 0.0f, 1.0f };
		Vec lastDir = { 0.0f, 0.0f, 1.0f };
		float previousHoursPassed = -1.0f;

		void Reset()
		{
			phase = Phase::Steady;
			dominant = CasterT::None;
			target = CasterT::None;
			weight = 1.0f;
			turnTimer = 0.0f;
			turnFrom = { 0.0f, 0.0f, 1.0f };
			lastDir = { 0.0f, 0.0f, 1.0f };
			previousHoursPassed = -1.0f;
		}

		// ---- (S2.2a-fix F5, review B1 / SF4) Sky Sync's wiring around Step, moved (SkySync.cpp at 9f4cc0620: the cell-change reset in
		// Update, the hysteresis and the snap test before Step), so that the selftest covers it and the Mirror Check compares it. ----

		/// A cell change resets the hand-over only when the player changes between interior and exterior or between worldspaces. Returns
		/// whether it reset.
		bool OnCellChange(bool a_hadCell, bool a_interiorChanged, bool a_worldspaceChanged)
		{
			if (a_hadCell && (a_interiorChanged || a_worldspaceChanged)) {
				Reset();
				return true;
			}
			return false;
		}
		/// The hysteresis (D1): the body the light is heading to keeps it until another is Hysteresis times brighter. a_allowed[i]: body i
		/// may cast (the moons per "Moon Light Source"; the sun always).
		[[nodiscard]] CasterT Hold(CasterT a_best, float a_bestWeight, const float a_weight[3], const bool a_allowed[3]) const
		{
			if (const auto held = target; held != CasterT::None && a_best != held) {
				const float heldWeight = a_weight[static_cast<int>(held)];
				const bool heldAllowed = held == CasterT::Sun || a_allowed[static_cast<int>(held)];
				if (heldAllowed && heldWeight > 0.0f && a_bestWeight < heldWeight * Hysteresis)
					return held;
			}
			return a_best;
		}
		/// Time skips (waiting, fast travel, console) and a stopped clock jump straight to the result. Records the hours.
		bool SnapAndRecord(float a_hoursPassed, float a_timeScale)
		{
			const bool snap = previousHoursPassed < 0.0f || a_timeScale <= 0.0f || std::abs(a_hoursPassed - previousHoursPassed) >= 0.01f;
			previousHoursPassed = a_hoursPassed;
			return snap;
		}

		/// Advances by a_advance game seconds towards a_best; a_snap jumps straight there (time skip, load). Returns the direction to use.
		Vec Step(const CasterT a_best, const Vec a_dirs[3], const float a_advance, const bool a_snap)
		{
			// A usable direction for a body (None: keep the last one; the light is ~0 then anyway).
			auto dirOf = [&](const CasterT c) {
				if (c == CasterT::None)
					return lastDir;
				Vec d = a_dirs[static_cast<int>(c)];
				if (d.Unitize() <= FLT_EPSILON)  // D6: never a zero vector
					return lastDir;
				return d;
			};
			auto angleDeg = [](const Vec& a, const Vec& b) {
				return std::acos(std::clamp(a.Dot(b), -1.0f, 1.0f)) * (180.0f / 3.141592654f);  // DirectX::XMConvertToDegrees
			};

			if (a_snap) {
				dominant = target = a_best;
				phase = Phase::Steady;
				weight = 1.0f;
				lastDir = dirOf(dominant);
				return lastDir;
			}

			const float half = FadeTime * 0.5f;
			if (a_best != target) {
				target = a_best;
				if (dominant == CasterT::None || target == CasterT::None) {
					// Coming from or going to "no light": the sum is ~0 at that moment, so the direction can
					// change at once; the body's own horizon ramp does the fading.
					if (phase == Phase::FadeOut || phase == Phase::FadeIn)
						phase = Phase::FadeIn;  // finish bringing the weight back up
					else
						phase = Phase::Steady;
					if (target != CasterT::None)
						dominant = target;
					else
						dominant = CasterT::None;
				} else if (phase != Phase::FadeOut && phase != Phase::FadeIn && angleDeg(lastDir, dirOf(target)) <= TurnMaxAngle) {
					phase = Phase::Turn;
					turnFrom = lastDir;
					turnTimer = 0.0f;
					dominant = target;
				} else if (phase == Phase::FadeOut && target == dominant) {
					phase = Phase::FadeIn;  // the old body is back on top: fade back in, same direction
				} else if (phase != Phase::FadeOut) {
					phase = Phase::FadeOut;  // from the current weight (re-planned mid fade-in, D2)
				}
			}

			Vec dir = dirOf(dominant);
			switch (phase) {
			case Phase::Turn:
				{
					turnTimer = std::min(turnTimer + a_advance, FadeTime);
					const float st = std::clamp((turnTimer / FadeTime - 0.0f) / (1.0f - 0.0f), 0.0f, 1.0f);  // SkySync::SmoothStep(0, 1, x)
					const float t = st * st * (3.0f - 2.0f * st);
					Vec blended = turnFrom * (1.0f - t) + dir * t;  // < 25 degrees apart: no cancellation
					if (blended.Unitize() > FLT_EPSILON)
						dir = blended;
					weight = 1.0f;
					if (turnTimer >= FadeTime)
						phase = Phase::Steady;
					break;
				}
			case Phase::FadeOut:
				weight = std::max(weight - a_advance / half, 0.0f);
				dir = lastDir;  // the old direction, held while the light fades (also mid-turn)
				if (weight <= 0.0f) {
					// The direction changes only here, at zero light (D2).
					dominant = target;
					dir = dirOf(dominant);
					phase = target == CasterT::None ? Phase::Steady : Phase::FadeIn;
					if (target == CasterT::None)
						weight = 1.0f;
				}
				break;
			case Phase::FadeIn:
				weight = std::min(weight + a_advance / half, 1.0f);
				if (weight >= 1.0f)
					phase = Phase::Steady;
				break;
			case Phase::Steady:
			default:
				weight = 1.0f;
				break;
			}

			lastDir = dir;
			return dir;
		}
	};
	class IdentityTable
	{
	public:
		/// The frame's lists in order (activeLights, then activeShadowLights; duplicates allowed: the first occurrence is indexed).
		/// a_held (optional): whether a consumer still holds an address (S2.1-fix SF1); a held entry is never trimmed.
		void Observe(std::uint32_t a_frame, double a_seconds, const std::vector<ListItem>& a_list, const std::function<bool(const void*)>& a_held = {});
		[[nodiscard]] const IdentityEntry* Find(const void* a_light) const;
		/// 0 when the address is not in the table.
		[[nodiscard]] std::uint32_t SerialOf(const void* a_light) const;
		/// prev <-> current index map of the last Observe (UINT32_MAX = none).
		[[nodiscard]] const std::vector<std::uint32_t>& PrevToCurrent() const { return prevToCurrent_; }
		[[nodiscard]] const std::vector<std::uint32_t>& CurrentToPrev() const { return currentToPrev_; }
		[[nodiscard]] std::uint32_t Listed() const { return static_cast<std::uint32_t>(currentToPrev_.size()); }
		[[nodiscard]] std::uint32_t CarriedOver() const { return carried_; }
		[[nodiscard]] std::uint32_t NewThisFrame() const { return fresh_; }
		[[nodiscard]] std::size_t Size() const { return entries_.size(); }
		void Clear();
		/// Entries unlisted for more than both of these are trimmed, unless a consumer still holds them (S2.1-fix SF1: the consumers trim on their
		/// own clocks: RT History only on Select frames, its 10 s on the Selector clock, which barely moves while no world frame runs; so the
		/// windows below cannot by themselves outlast it, and Observe asks the holders instead). They bound only addresses nobody holds.
		static constexpr std::uint32_t kTrimFrames = 3600;
		static constexpr double kTrimSeconds = 30.0;

	private:
		std::unordered_map<const void*, IdentityEntry> entries_;
		std::vector<std::uint32_t> prevToCurrent_, currentToPrev_;
		std::uint32_t nextSerial_ = kFirstListedSerial;  // (S2.2 C6) 1 and 2 are the sun and the moon
		std::uint32_t lastFrame_ = 0;
		std::uint32_t lastTrim_ = 0;
		std::uint32_t carried_ = 0, fresh_ = 0;
	};

	// ------------------------------------------------------------------------------------------------------------------------------
	// Presence (A2), moved verbatim
	// ------------------------------------------------------------------------------------------------------------------------------
#if defined(_MSC_VER)
#	pragma warning(push)
#	pragma warning(disable: 4324)  // the look may be alignas(16) (LightLimitFix::LightData)
#endif
	template <class Look>
	struct PresenceEntry
	{
		const void* niLight = nullptr;
		Look data{};                           // the last upload without lodDimmer (fade = before lodDimmer); no position / rooms
		float pos[3]{};                        // its world position (the copy's)
		float anchor[3]{};                     // its node's parent world position (the movement test)
		std::array<const void*, 8> rooms{};    // its room / portal nodes (pointers only, never read: the copy's room bits)
		std::uint8_t roomCount = 0;
		bool roomsOverflow = false;  // more rooms than kept: no copy
		bool portalStrict = false;
		bool hasData = false;
		bool dynamic = false;     // by its census category (actor / player / effect / window beam)
		bool classified = false;
		bool shadowFlag = false;  // uploaded with its engine shadow map last frame: no copy (the slot is someone else's next)
		float level = 0.0f;       // the smoothed lodDimmer
		float target = 0.0f;      // (53s) the lodDimmer it moves toward (PresenceShare)
		std::uint32_t frame = 0;  // last UpdateLights it was in the engine's lists
	};

	/// The frame-level inputs of A2's snap rule (UpdateLights :672-701).
	struct FrameInputs
	{
		std::chrono::steady_clock::time_point now{};
		bool on = false;  // Lights Fade In and Out
		const void* cell = nullptr;
		const void* world = nullptr;
		bool interior = false;
		bool havePlayer = false;
		float playerPos[3]{};
	};

	/// The per-light inputs of A2's step (UpdateLights :776-818).
	struct LightInputs
	{
		bool lit = false;  // lit(light) on the light as FillLightData made it, before the step
		float lod = 0.0f;  // EffectiveLodDimmer
		float anchor[3]{};
		float worldPos[3]{};
	};

	/// The copy of a light that left the lists (UpdateLights :857-866 reads these).
	template <class Look>
	struct CopyOut
	{
		const void* light = nullptr;
		Look data{};
		float level = 0.0f;
		float pos[3]{};
		bool portalStrict = false;
		std::uint8_t roomCount = 0;
		std::array<const void*, 8> rooms{};
	};

	/// Traits: static float Distance(const float a[3], const float b[3]) (the old NiPoint3::GetDistance); static float& Fade(Look&);
	/// static bool Shadow(const Look&); static bool PortalStrict(const Look&); static void KeepFrame(Look& kept, const Look& now) (copies
	/// positionWS, roomFlags, lightFlags, shadowMaskIndex, rtShadow from this frame's light into the kept look).
	template <class Look, class Traits>
	class PresenceTable
	{
	public:
		using Entry = PresenceEntry<Look>;

		/// The frame's step setup: the clock, the snap rule, the switch (A2 :667-704). Returns this frame's alpha.
		float BeginStep(const FrameInputs& a_in)
		{
			const auto presenceNow = a_in.now;
			const double presenceDt = last_.time_since_epoch().count() != 0 ? std::chrono::duration<double>(presenceNow - last_).count() : 1e9;
			last_ = presenceNow;
			if (++frame_ == 0)
				frame_ = 1;
			// No fades (copies cleared, every light at its lodDimmer): just switched on, after a pause / loading screen, on an interior /
			// worldspace change, or a jump of the player (fast travel within a worldspace).
			bool presenceSnap = !wasOn_ || !(presenceDt <= kPresenceGapSeconds);
			{
				const void* cell = nullptr;
				const void* world = nullptr;
				bool interior = false;
				float playerPos[3] = { player_[0], player_[1], player_[2] };
				if (a_in.havePlayer) {
					cell = a_in.cell;
					interior = a_in.interior;
					world = a_in.world;
					std::copy_n(a_in.playerPos, 3, playerPos);
				}
				if ((cell != cell_ && (interior || interior_)) || world != world_ || !(Traits::Distance(playerPos, player_) <= kPresenceJumpUnits))
					presenceSnap = true;
				cell_ = cell;
				world_ = world;
				interior_ = interior;
				std::copy_n(playerPos, 3, player_);
			}
			wasOn_ = a_in.on;
			if (!a_in.on && !presence_.empty())
				presence_.clear();
			snap_ = presenceSnap;
			alpha_ = presenceSnap ? 1.0f : static_cast<float>(1.0 - std::exp(-std::clamp(presenceDt, 0.0, kPresenceGapSeconds) / kPresenceSeconds));
			return alpha_;
		}

		/// presence[light], a fresh state for a new NiLight at the address (A2 :731-738).
		Entry* Touch(const void* a_light, const void* a_niLight, bool& o_fresh)
		{
			Entry* p = &presence_[a_light];
			o_fresh = p->niLight != a_niLight;
			if (o_fresh) {
				*p = Entry{};
				p->niLight = a_niLight;
			}
			return p;
		}

		static void BeginRooms(Entry* p) { p->roomCount = 0; }
		static void AddRoom(Entry* p, const void* a_node)
		{
			if (p->roomCount < p->rooms.size())
				p->rooms[p->roomCount++] = a_node;
		}
		static void SetRoomsOverflow(Entry* p, std::size_t a_rooms) { p->roomsOverflow = a_rooms > p->rooms.size(); }
		/// Not uploaded (inactive shadow light): no copy when it leaves (A2 :766-767).
		static void NotUploaded(Entry* p) { p->frame = 0; }

		/// The step for a light in the lists (A2 :776-818). a_classify(bool& o_dynamic) -> bool: the census classification (called only
		/// while the light is unclassified). Returns false when the light is dropped (no data yet: FadedOut); o_fading: uploaded below
		/// its lodDimmer.
		template <class Classify>
		bool Step(Entry* p, bool a_fresh, Look& io_light, const LightInputs& a_in, Classify&& a_classify, bool& o_fading)
		{
			auto& light = io_light;
			o_fading = false;
			// (53q) A2: the light's lodDimmer smoothed (static lights), its last lit look kept for the frames it reads as faded out.
			if (!p->classified) {
				bool dynamic = false;
				if (a_classify(dynamic)) {
					p->classified = true;
					p->dynamic = dynamic;
				}
			}
			const bool moved = !a_fresh && !(Traits::Distance(a_in.anchor, p->anchor) <= kPresenceMoveUnits);
			std::copy_n(a_in.anchor, 3, p->anchor);
			const float lod = a_in.lod;  // (53s) the same value FillLightData used
			float target = 0.0f;
			if (a_in.lit && std::isfinite(lod) && lod > 1e-3f) {
				p->data = light;
				Traits::Fade(p->data) = Traits::Fade(light) / lod;
				p->hasData = true;
				std::copy_n(a_in.worldPos, 3, p->pos);
				p->portalStrict = Traits::PortalStrict(light);
				target = lod;
			} else if (p->hasData) {
				// Faded out now: the kept look with this frame's rooms, shadow fields, tag and position.
				Look kept = p->data;
				Traits::KeepFrame(kept, light);
				light = kept;
			}
			const bool pass = snap_ || p->dynamic || moved;
			p->level = pass ? target : p->level + (target - p->level) * alpha_;
			p->target = target;  // (53s) PresenceShare
			p->frame = frame_;
			p->shadowFlag = Traits::Shadow(light);
			if (!p->hasData)
				return false;
			Traits::Fade(light) = Traits::Fade(p->data) * p->level;
			if (std::abs(p->level - target) > 0.01f * std::max(target, 0.05f))
				o_fading = true;
			return true;
		}

		/// Copies of static lights that left the lists this frame (A2 :842-873): decayed, erased below kPresenceDrop, emitted in the map's
		/// iteration order through a_emit(const CopyOut<Look>&).
		template <class Emit>
		void Copies(Emit&& a_emit)
		{
			for (auto it = presence_.begin(); it != presence_.end();) {
				auto& p = it->second;
				if (p.frame == frame_) {
					++it;
					continue;
				}
				if (snap_ || p.frame == 0 || p.dynamic || !p.hasData || p.shadowFlag || p.roomsOverflow) {
					it = presence_.erase(it);
					continue;
				}
				p.level -= p.level * alpha_;
				if (!(p.level >= kPresenceDrop)) {
					it = presence_.erase(it);
					continue;
				}
				CopyOut<Look> c;
				c.light = it->first;
				c.data = p.data;
				c.level = p.level;
				std::copy_n(p.pos, 3, c.pos);
				c.portalStrict = p.portalStrict;
				c.roomCount = p.roomCount;
				c.rooms = p.rooms;
				a_emit(c);
				++it;
			}
		}

		/// (53s) PresenceShare (LightLimitFix.cpp:519-530): a_enabled = Light Limit Fix loaded and Lights Fade In and Out on.
		[[nodiscard]] float Share(const void* a_light, bool a_enabled) const
		{
			if (!a_enabled || !wasOn_)
				return -1.0f;
			const auto it = presence_.find(a_light);
			if (it == presence_.end() || !it->second.hasData)
				return 0.0f;  // new to the lists (or never lit): it fades in from 0 at its next update
			const auto& p = it->second;
			if (p.dynamic || !(p.target > 1e-3f) || !std::isfinite(p.level))
				return 1.0f;  // passes through, or fading out (nothing to follow upward)
			return std::clamp(p.level / p.target, 0.0f, 1.0f);
		}

		[[nodiscard]] bool Snap() const { return snap_; }
		[[nodiscard]] float Alpha() const { return alpha_; }
		[[nodiscard]] std::uint32_t Frame() const { return frame_; }
		[[nodiscard]] std::size_t Size() const { return presence_.size(); }
		/// Every key in the table's iteration order (the PresenceShare sweep of the Mirror Check).
		template <class F>
		void ForEachKey(F&& a_f) const
		{
			for (const auto& entry : presence_)
				a_f(entry.first);
		}
		[[nodiscard]] const Entry* Find(const void* a_light) const
		{
			const auto it = presence_.find(a_light);
			return it == presence_.end() ? nullptr : &it->second;
		}

	private:
		std::unordered_map<const void*, Entry> presence_;
		std::chrono::steady_clock::time_point last_{};
		std::uint32_t frame_ = 0;
		const void* cell_ = nullptr;
		const void* world_ = nullptr;
		bool interior_ = false;
		bool wasOn_ = false;
		float player_[3]{};
		bool snap_ = false;
		float alpha_ = 1.0f;
	};
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif
}
