#pragma once
// (R6, specs\spec-r6-r8.md 2.2 / 2.7) The light selection's new core: one list, one score, a presence per table entry, no decision memory.
// Pure (no game, D3D or plugin type), so tools\screplay compiles it and runs it on the recorded light inputs (property tests P1 - P6).
//
//  - Candidates: every valid light (finite, lit, radius > 0) with its importance = LightRegistryCore::Importance (the registry's continuous
//    score: max(r, g, b) x fade x min((r / d)^2, 4)), its identity = the registry serial. Duplicates (a light listed twice) count once.
//  - Wanted: the top N by importance (ties: the lower serial), N = the user's Max Lights (at most kMaxEntries - kReserve).
//  - Presence p in [0, 1] per table entry, linear over kFadeSeconds: a wanted light's rises, any other's falls; an entry is freed at p = 0.
//    A leaving light keeps its entry while p > 0 (the kReserve entries above N make room for it); with no free entry the least important leaving
//    light is dropped and counted (fadeDropped): never hidden.
//  - No hold, no x 1.25, no stickiness: the selection is a function of this frame's inputs; only p has state (and, outside this core, the glide
//    and the steady position). A light flipping at the boundary changes by at most dt / kFadeSeconds per frame, and its weight is complementary to
//    the remainder ratio (2.3), so a flip costs nothing in the picture.
// Precedents: fade instead of cut, reserve capacity (CoD MW 2019 / HDRP, research-rt-refactor-precedents 3); Boksansky RTG ch. 13 13.5.2
// (the attenuation reaches zero so that a culled light returns without popping).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <vector>

namespace RayTracingR6
{
	inline constexpr std::uint32_t kMaxEntries = 64;  // 7-bit source id (TracePointLightsCS), RayTracingPointLights::kMaxSources
	inline constexpr std::uint32_t kReserve = 4;      // entries for lights fading out (spec 2.2.2)
	inline constexpr float kFadeSeconds = 0.5f;       // presence 0 -> 1 (spec 2.2.2; the old fade, kSlotFadeSeconds)
	// The absolute floor (spec 2.1 / 2.3 "below the absolute minimum a light cannot be seen"; the spec gives no number): one 8-bit display step.
	// Importance estimates the unshadowed contribution of a pixel it covers (intensity x min(cover^2, 4)); under 1 / 255 it changes no 8-bit output
	// value. A light under it leaves like any other (presence fades). [choice of this implementation; reported for confirmation]
	inline constexpr float kImportanceFloor = 1.0f / 255.0f;
	// Exact duplicates (spec 2.1 merge row): the same owner within 16 u is one light, represented by its lowest serial (the group's largest importance).
	inline constexpr float kDuplicateDistance = 16.0f;
	inline constexpr float kCoverCap = 4.0f;  // the score's area term: a light filling the screen (LightRegistryCore::kImportanceCoverCap)

	struct Candidate
	{
		std::uint32_t serial = 0;   // the light registry's serial (identity; 0 = none: not a candidate)
		float importance = 0.0f;    // LightRegistryCore::Importance
		const void* key = nullptr;  // the caller's handle (BSLight address); carried, never compared
		const void* owner = nullptr;  // the light's reference (null: never a duplicate of another light)
		float pos[3]{};               // world position (for the duplicate rule only)
	};

	struct Entry
	{
		std::uint32_t serial = 0;  // 0 = free
		const void* key = nullptr;
		float presence = 0.0f;
		float importance = 0.0f;  // this frame's (a leaving light keeps its last)
		bool wanted = false;      // in this frame's top N
	};

	struct Counters
	{
		std::uint32_t enter = 0;        // lights that took an entry this frame
		std::uint32_t leave = 0;        // entries freed at p = 0 this frame
		std::uint32_t fadeDropped = 0;  // leaving lights dropped before p = 0 (no free entry)
		std::uint32_t capLights = 0;    // valid lights not in the table (they read the remainder ratio)
		std::uint32_t refused = 0;      // wanted lights that found no entry (0 by construction: counted to prove it)
	};

	/// The deliberate faults of the property tests (spec 2.7: each property gets one mutation that must fail). kNone in every build.
	enum class Mutation : std::uint32_t
	{
		kNone,
		kJumpIn,        // P1: an entering light starts at full presence
		kSwapHidden,    // P2: a full table takes a leaving entry over without counting it (and at p > 0)
		kInputOrder,    // P3: ties broken by input order instead of the serial
		kSharedState,   // P4: ties broken by a counter shared by every Core (state outside the inputs)
		kFloorCut,      // P5: lights under 1 % of the strongest are left out without being counted
		kHold,          // P6: a light that was wanted stays wanted 1.5 s longer (decision memory)
		kRangeCover,    // P7: a spot light's score takes its range sphere as its size (the window-beam artifact: radius 133695, cover capped at 4)
	};

	/// The validity rule (spec 2.1 "validity checks stay"): finite, positive; NaN / unused / negative never enter.
	[[nodiscard]] inline bool ValidImportance(float a_importance) { return std::isfinite(a_importance) && a_importance >= kImportanceFloor; }

	/// A light's geometry for its score. A spot with a known cone (the engine's shadow frustum: tan of its half width / height) lights only inside
	/// that cone, so its size on screen is bounded by the cone's, not by its range sphere.
	struct ScoreGeom
	{
		float rgb[3]{};
		float fade = 0.0f;
		float radius = 0.0f;
		float toLight[3]{};  // light position - camera
		bool cone = false;   // a spot with a valid cone
		float dir[3]{};      // its axis (unit)
		float tanHalf = 0.0f;  // max(semiWidth, semiHeight)
	};

	/// The largest angular radius (as a tangent ratio) the cone subtends from the camera, along its axis up to its range: at axis distance t its
	/// section has radius tanHalf x t at distance sqrt(h^2 + (t - t0)^2) from the camera (t0 = the camera's position along the axis, h = its
	/// distance from the axis); the ratio t / sqrt(h^2 + (t - t0)^2) peaks at t* = (h^2 + t0^2) / t0 with value |camera - light| / h (t0 > 0).
	/// Infinite when the camera is inside the cone (h <= tanHalf x t0): it can fill the view.
	[[nodiscard]] inline float ConeCover(const ScoreGeom& a_g)
	{
		const float c[3] = { -a_g.toLight[0], -a_g.toLight[1], -a_g.toLight[2] };  // camera - light
		const float t0 = c[0] * a_g.dir[0] + c[1] * a_g.dir[1] + c[2] * a_g.dir[2];
		const float dd = c[0] * c[0] + c[1] * c[1] + c[2] * c[2];
		const float h = std::sqrt(std::max(dd - t0 * t0, 0.0f));
		if (h <= a_g.tanHalf * std::max(t0, 0.0f))
			return std::numeric_limits<float>::infinity();
		auto ratio = [&](float t) { return a_g.tanHalf * t / std::sqrt(h * h + (t - t0) * (t - t0)); };
		if (t0 > 0.0f) {
			const float ts = (h * h + t0 * t0) / t0;
			return ts <= a_g.radius ? a_g.tanHalf * std::sqrt(dd) / h : ratio(a_g.radius);
		}
		return ratio(a_g.radius);  // behind the light: the ratio grows along the axis, largest at the range
	}

	/// R6's score: the registry's Importance (intensity x min(cover^2, 4), cover = radius / distance), its cover also bounded by the cone for spots
	/// (coordinator verdict on the 2026-12-18 in / out list: no light scores above its physically bounded contribution; window beams are traced by the
	/// reference, tools\screfrender\render.cpp 1253 - 1323, so they stay candidates with an honest score).
	[[nodiscard]] inline float BoundedImportance(const ScoreGeom& a_g, Mutation a_mutation = Mutation::kNone)
	{
		const float intensity = std::max({ a_g.rgb[0], a_g.rgb[1], a_g.rgb[2] }) * a_g.fade;
		const float d = std::sqrt(a_g.toLight[0] * a_g.toLight[0] + a_g.toLight[1] * a_g.toLight[1] + a_g.toLight[2] * a_g.toLight[2]);
		if (!(intensity > 0.0f) || !std::isfinite(intensity) || !(a_g.radius > 0.0f) || !std::isfinite(a_g.radius) || !std::isfinite(d))
			return 0.0f;
		float cover = a_g.radius / std::max(d, 1.0f);
		if (a_g.cone && a_g.tanHalf > 0.0f && a_mutation != Mutation::kRangeCover)
			cover = std::min(cover, ConeCover(a_g));
		return intensity * std::min(cover * cover, kCoverCap);
	}

	/// A total order on a candidate's content (key, owner, position): the tie-break between listings of one serial.
	[[nodiscard]] inline bool LessContent(const Candidate& a, const Candidate& b)
	{
		if (a.key != b.key)
			return std::less<const void*>()(a.key, b.key);
		if (a.owner != b.owner)
			return std::less<const void*>()(a.owner, b.owner);
		for (int i = 0; i < 3; ++i)
			if (a.pos[i] != b.pos[i])
				return a.pos[i] < b.pos[i];
		return false;
	}

	/// Two candidates are one light (the duplicate rule): the same serial, or the same non-null owner within kDuplicateDistance.
	[[nodiscard]] inline bool SameLight(const Candidate& a, const Candidate& b)
	{
		if (a.serial == b.serial)
			return true;
		if (!a.owner || a.owner != b.owner)
			return false;
		const float d[3] = { a.pos[0] - b.pos[0], a.pos[1] - b.pos[1], a.pos[2] - b.pos[2] };
		return d[0] * d[0] + d[1] * d[1] + d[2] * d[2] <= kDuplicateDistance * kDuplicateDistance;
	}

	class Core
	{
	public:
		/// One frame. a_candidates in any order (duplicates allowed); a_maxLights = the user's Max Lights; a_dt = seconds since the last step
		/// (the registry's clock; clamped to [0, 0.25]). The table is in Entries(); the frame's counts in o_counters.
		void Step(const std::vector<Candidate>& a_candidates, std::uint32_t a_maxLights, float a_dt, Counters& o_counters, Mutation a_mutation = Mutation::kNone)
		{
			o_counters = {};
			const float dt = std::isfinite(a_dt) ? std::clamp(a_dt, 0.0f, 0.25f) : 0.0f;
			const float step = dt / kFadeSeconds;
			// Max Lights 61 - 64 run as 60: the table and its 4 reserve entries share the 64 source ids (7-bit id). [reported]
			const std::uint32_t n = std::min(a_maxLights, kMaxEntries - kReserve);
			const std::uint32_t capacity = std::min(n + kReserve, kMaxEntries);
			now_ += dt;
			// Candidates: finite and positive, duplicates merged, the floor applied; ordered by importance, then serial.
			list_.clear();
			for (std::size_t i = 0; i < a_candidates.size(); ++i) {
				const Candidate& c = a_candidates[i];
				if (c.serial == 0u || !std::isfinite(c.importance) || c.importance <= 0.0f)
					continue;
				list_.push_back({ c, static_cast<std::uint32_t>(i) });
			}
			{
				// Duplicates: in serial order (a total order of the inputs, so the grouping is independent of the list order), each candidate joins
				// the first representative it is the same light as; the representative keeps its serial and takes the group's largest importance.
				std::sort(list_.begin(), list_.end(), [](const Item& a, const Item& b) {
					if (a.c.serial != b.c.serial)
						return a.c.serial < b.c.serial;
					if (a.c.importance != b.c.importance)
						return a.c.importance > b.c.importance;
					return LessContent(a.c, b.c);  // not the input order: the representative must not depend on it
				});
				std::size_t reps = 0;
				for (std::size_t i = 0; i < list_.size(); ++i) {
					bool merged = false;
					for (std::size_t r = 0; r < reps && !merged; ++r) {
						if (SameLight(list_[r].c, list_[i].c)) {
							list_[r].c.importance = std::max(list_[r].c.importance, list_[i].c.importance);
							merged = true;
						}
					}
					if (!merged)
						list_[reps++] = list_[i];
				}
				list_.resize(reps);
				// The floor, after the merge (a group is judged by its largest importance).
				std::erase_if(list_, [](const Item& a) { return !ValidImportance(a.c.importance); });
			}
			const bool byInput = a_mutation == Mutation::kInputOrder;
			static std::uint32_t s_shared = 0;  // the kSharedState mutation only
			const bool flip = a_mutation == Mutation::kSharedState && (s_shared++ % 1000u) < 500u;
			std::sort(list_.begin(), list_.end(), [byInput, flip](const Item& a, const Item& b) {
				if (a.c.importance != b.c.importance)
					return a.c.importance > b.c.importance;
				if (flip)
					return a.c.serial > b.c.serial;
				return byInput ? a.order < b.order : a.c.serial < b.c.serial;
			});
			if (a_mutation == Mutation::kFloorCut && !list_.empty()) {
				const float floor = list_.front().c.importance * 0.01f;
				std::erase_if(list_, [floor](const Item& a) { return a.c.importance < floor; });
			}
			// The wanted set (top n), with the P6 mutation's hold.
			wanted_.clear();
			for (std::size_t i = 0; i < list_.size() && wanted_.size() < n; ++i)
				wanted_.push_back(i);
			if (a_mutation == Mutation::kHold) {
				for (auto& e : entries_)
					if (e.serial != 0u && e.wanted)
						heldUntil_[e.serial % kHoldSlots] = { e.serial, now_ + 1.5 };
			}
			// Entries: presence steps; wanted flags.
			auto findItem = [&](std::uint32_t a_serial) -> const Item* {
				for (const std::size_t i : wanted_)
					if (list_[i].c.serial == a_serial)
						return &list_[i];
				return nullptr;
			};
			auto findListed = [&](std::uint32_t a_serial) -> const Item* {
				for (const auto& it : list_)
					if (it.c.serial == a_serial)
						return &it;
				return nullptr;
			};
			for (auto& e : entries_) {
				if (e.serial == 0u)
					continue;
				const Item* w = findItem(e.serial);
				bool held = false;
				if (!w && a_mutation == Mutation::kHold) {
					const auto& h = heldUntil_[e.serial % kHoldSlots];
					held = h.first == e.serial && h.second > now_;
				}
				e.wanted = w != nullptr || held;
				// This frame's importance for every entry (the drop below compares leaving lights by it): a light no longer listed counts 0.
				if (const Item* l = w ? w : findListed(e.serial)) {
					e.importance = l->c.importance;
					e.key = l->c.key;
				} else
					e.importance = 0.0f;
				e.presence = e.wanted ? std::min(1.0f, e.presence + step) : std::max(0.0f, e.presence - step);
				if (!e.wanted && e.presence <= 0.0f) {
					e = {};
					++o_counters.leave;
				}
			}
			// Wanted lights without an entry, strongest first. The first that a cleared table takes (a save loaded, another place, ray tracing restarted) are
			// in at once: there is no picture of theirs before to hand over from, and half in, every lamp borrows the shared shadow. Any later light
			// fades in, a cut of the camera included.
			const bool first = empty_;
			empty_ = empty_ && wanted_.empty();
			for (const std::size_t i : wanted_) {
				const Candidate& c = list_[i].c;
				bool present = false;
				for (const auto& e : entries_)
					present = present || e.serial == c.serial;
				if (present)
					continue;
				int slot = -1;
				for (std::uint32_t s = 0; s < capacity && slot < 0; ++s)
					if (entries_[s].serial == 0u)
						slot = static_cast<int>(s);
				if (slot < 0) {
					// No free entry: the least important leaving light gives its entry up (counted). Ties: the higher serial.
					for (std::uint32_t s = 0; s < capacity; ++s) {
						const Entry& e = entries_[s];
						if (e.wanted)
							continue;
						if (slot < 0 || e.importance < entries_[slot].importance || (e.importance == entries_[slot].importance && e.serial > entries_[slot].serial))
							slot = static_cast<int>(s);
					}
					if (slot >= 0 && a_mutation != Mutation::kSwapHidden)
						++o_counters.fadeDropped;
				}
				if (slot < 0) {
					++o_counters.refused;
					continue;
				}
				Entry& e = entries_[static_cast<std::size_t>(slot)];
				if (a_mutation == Mutation::kSwapHidden && e.serial != 0u) {
					// the mutation: the leaving light's presence is handed on (the entry changes light at p > 0)
					e.serial = c.serial;
					e.key = c.key;
					e.importance = c.importance;
					e.wanted = true;
					++o_counters.enter;
					continue;
				}
				e = { c.serial, c.key, (first || a_mutation == Mutation::kJumpIn) ? 1.0f : std::min(1.0f, step), c.importance, true };
				++o_counters.enter;
			}
			// Valid lights not in the table read the remainder ratio (counted).
			for (const Item& it : list_) {
				bool in = false;
				for (const auto& e : entries_)
					in = in || e.serial == it.c.serial;
				o_counters.capLights += in ? 0u : 1u;
			}
		}
		[[nodiscard]] const std::array<Entry, kMaxEntries>& Entries() const { return entries_; }
		/// Whether a serial holds an entry (its index, or -1).
		[[nodiscard]] int EntryOf(std::uint32_t a_serial) const
		{
			for (std::uint32_t s = 0; s < kMaxEntries; ++s)
				if (entries_[s].serial == a_serial && a_serial != 0u)
					return static_cast<int>(s);
			return -1;
		}
		void Clear()
		{
			entries_ = {};
			heldUntil_ = {};
			now_ = 0.0;
			empty_ = true;
		}

	private:
		struct Item
		{
			Candidate c;
			std::uint32_t order = 0;
		};
		static constexpr std::size_t kHoldSlots = 256;
		std::array<Entry, kMaxEntries> entries_{};
		bool empty_ = true;  // cleared, and no light taken since
		std::vector<Item> list_;
		std::vector<std::size_t> wanted_;
		std::array<std::pair<std::uint32_t, double>, kHoldSlots> heldUntil_{};  // the kHold mutation only
		double now_ = 0.0;
	};
}
