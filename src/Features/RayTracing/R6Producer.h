#pragma once
// (R6, specs\spec-r6-r8.md 2.2 / 2.4) New Rules: Light Selection, the plugin's producer: the real per-light data of the frame (FrameIn, gathered by
// SelectorGather.h exactly as for the old Selector) through the pure core (R6Core.h: one list, one score, a presence per table entry), written as
// the trace's source records and as the old Selector's per-frame outputs (tags, mask entries, slot motion, beams, fill emitter bytes, emitter slots),
// so every consumer (Light Limit Fix's tags, PointMaskCS's mask entries, the denoiser's history drop) works unchanged.
//
// Replaces, while the family runs, the old selection's cuts (LOD dimmer, radius, intensity, distance, frustum, Only Strong Ones), merges, groups,
// Give to Nearby Fires, the representative / snap, the cap with its hold and the window extra slots (spec 2.1 table). Kept: validity (read, used,
// finite, positive, inside the traced rectangle), the steady position (46s), the peak hold (50n), the glide (53q B1) per table entry, and every
// per-light record trait (spot cone and falloff, window beam, carrier key, player, room box, window fill and aimed / soft direct fills).
// Precedents: fade instead of cut, reserve capacity (CoD MW 2019 / HDRP light culling with fades; Boksansky, Ray Tracing Gems ch. 13 13.5.2);
// the lights without a slot join one ratio estimate (Heitz, Hill, McGuire, I3D 2018): the next kPointGroupRecords of them are sent to the
// trace as group-only records (Backend.h kPointGroupRecord).

#include "Features/RayTracing/PointLights.h"
#include "Features/RayTracing/R6Core.h"

#include <array>
#include <cstdint>
#include <map>
#include <unordered_map>
#include <vector>

namespace RayTracingPointLights
{
	struct FrameIn;
	struct SelectorAsks;
}

namespace RayTracingR6
{
	/// Who answers for a light's shadow this frame: the one place that says so (Producer::AnswerOf). Every light of the frame has one.
	enum class LampAnswer : std::uint8_t
	{
		Table,         // a table entry: a ray of its own where it counts most, else the shared ratio
		Group,         // the shared ratio alone (past the table, or past Max Distance)
		UserExcluded,  // a switch of the user's leaves it out: its old shadows
		NoCone,        // a spot whose cone could not be read: its engine shadow map (its shape is only in there)
		PastCapacity,  // neither the table nor the group had room: its old shadows
		NotTraced,     // nothing to trace: a negative light, no identity yet, outside the loaded scene, not a light of this frame
	};
	struct LampAnswerOf
	{
		LampAnswer by = LampAnswer::NotTraced;
		bool spot = false;  // its shape is the engine's spot mask: the answer reaches the picture through its mask channel (PointMaskCS)
		[[nodiscard]] bool Traced() const { return by == LampAnswer::Table || by == LampAnswer::Group; }
	};

	/// Group-only records per frame (Backend.h kPointGroupRecords; static_assert in R6Producer.cpp).
	inline constexpr std::uint32_t kGroupRecords = 64;

	/// One frame's counts (F7 r6_* columns, the status readout).
	struct FrameCounts
	{
		std::uint32_t candidates = 0;   // valid lights with an importance (duplicates included)
		std::uint32_t table = 0;        // entries in use (wanted + leaving)
		std::uint32_t groupOnly = 0;    // group-only records sent
		std::uint32_t enter = 0;        // Counters::enter
		std::uint32_t leave = 0;        // Counters::leave
		std::uint32_t fadeDropped = 0;  // Counters::fadeDropped
		std::uint32_t capLights = 0;    // valid lights neither in the table nor group-only (LampAnswer::PastCapacity)
		std::uint32_t noSerial = 0;     // valid lights the registry gave no serial (left out, counted)
		std::uint32_t spotNoCone = 0;   // spot shadow lights without a readable cone (LampAnswer::NoCone)
		std::uint32_t userExcluded = 0;    // player / spell-effect lights left out by the user's tier knobs (not traced, t57 word 0)
		std::uint32_t beyondDistance = 0;  // lights past Max Distance (no table entry: they are group-only records)
	};

	class Producer
	{
	public:
		/// One frame. Fills o_sources (kMaxSources records, presence in the keep byte, strength byte 0) and io_selector's per-frame outputs; the
		/// group-only records in Group() / GroupCount(). Returns the scan (highest live entry + 1). a_in as gathered by SelectorGather.h; the census
		/// asks are logged in o_asks for the adapter to repeat (the cache stays marked as under the old Selector).
		std::uint32_t Select(RayTracingPointLights::Selector& io_selector, const RayTracingPointLights::Config& a_config, const double a_camera[3], const float a_rect[4],
			std::uint32_t a_frame, RayTracingPointLights::GpuSource* o_sources, const RayTracingPointLights::FrameIn& a_in, RayTracingPointLights::SelectorAsks& o_asks);
		[[nodiscard]] const RayTracingPointLights::GpuSource* Group() const { return group_.data(); }
		[[nodiscard]] std::uint32_t GroupCount() const { return groupCount_; }
		[[nodiscard]] const FrameCounts& Counts() const { return counts_; }
		/// Whether a light holds a table entry (the light registry's holder: it does not trim an identity in use).
		[[nodiscard]] bool Holds(const void* a_light) const;
		/// Who answers for this light's shadow this frame. Only a light the trace answers takes the group's ratio: the ratio estimator speaks for
		/// the lights in its group and no other (Heitz, Hill & McGuire 2018).
		[[nodiscard]] LampAnswerOf AnswerOf(const void* a_light) const
		{
			const auto it = std::lower_bound(answers_.begin(), answers_.end(), a_light, [](const auto& a_entry, const void* a_key) { return std::less<const void*>()(a_entry.first, a_key); });
			return it != answers_.end() && it->first == a_light ? it->second : LampAnswerOf{};
		}
		/// (R6 fix 54m) This frame's merged emitters: clusters of two or more lights, and the lights in them (status line).
		[[nodiscard]] std::uint32_t MergedClusters() const { return mergedClusters_; }
		[[nodiscard]] std::uint32_t MergedLights() const { return mergedLights_; }
		/// (R6 fix 54m) New Rules: Light Selection: Merged Emitters (the user's switch; Light Merge Distance = Config::remainderMergeDistance).
		void SetMergedEmitters(bool a_on) { mergedEmitters_ = a_on; }
		/// Forget every entry and per-light state (feature off, loading screen, the family switched on or off).
		void Clear();

	private:
		/// Per light (registry serial): the steady position (46s), the peak hold (50n), the direct fill's last window spot, the soft fill's emitter.
		struct LightState
		{
			std::uint32_t seen = 0;  // the frame it was last listed
			bool steadyValid = false;
			bool steadyParent = false;
			double steady[3]{};
			bool peakValid = false;
			float peakRadius = 0.0f, peakIntensity = 0.0f;
			double peakClock = 0.0, peakUpdated = 0.0;
			bool aimValid = false;
			double aim[3]{};
			double aimClock = 0.0;
			bool fillValid = false;
			float fillEmitter = 0.0f;
		};
		/// Per table entry: the light it held last frame, its traced (gliding) position and raw position, its last record (re-sent while it fades
		/// out after its light left the lists).
		struct EntryState
		{
			std::uint32_t serial = 0;
			bool glides = false;
			double shown[3]{};
			double raw[3]{};
			RayTracingPointLights::GpuSource record{};
			double recordCamera[3]{};
			bool boxed = false;
			double boxLo[3]{}, boxHi[3]{};
			std::uint8_t fillByte = 0;
			bool emitter = false;
			const RE::BSLight* beam = nullptr;
			std::uint32_t tag = 0;  // its last tag (re-used while its light is gone from the lists)
			bool mask = false;      // its last frame had a mask entry
			RayTracingPointLights::MaskEntry maskEntry{};
			double clusterOffset[3]{};  // its last record's merged emitter: centre - shown, radius, and which lights it stands for
			float clusterSpread = 0.0f;
			std::uint64_t clusterMembers = 0;
		};
		Core core_;
		std::unordered_map<std::uint32_t, LightState> lights_;
		std::array<EntryState, kMaxEntries> entries_{};
		std::array<RayTracingPointLights::GpuSource, kGroupRecords> group_{};
		std::uint32_t groupCount_ = 0;
		FrameCounts counts_{};
		double clock_ = 0.0;
		std::int64_t lastQpc_ = 0;
		std::vector<const void*> held_;  // sorted: the keys of the table entries
		std::vector<std::pair<const void*, LampAnswerOf>> answers_;  // sorted by light: this frame's AnswerOf
		std::uint32_t mergedClusters_ = 0, mergedLights_ = 0;  // (54m)
		bool mergedEmitters_ = false;  // (54m)
		// Merged Emitters' clusters, kept across frames (ordered containers: the same lights make the same sums on every run).
		struct ClusterMember
		{
			std::uint32_t cluster = 0;
			double pos[3]{};
			double seen = 0.0;  // clock_ when it was last listed
		};
		struct Cluster
		{
			double centre[3]{};
			std::uint8_t kind = 0;
			std::uint32_t owner = 0;
			// this frame's
			double sum[3]{};
			std::uint32_t members = 0, listed = 0;
			std::uint64_t memberHash = 0;
			float spread = 0.0f;
		};
		std::map<std::uint32_t, ClusterMember> clusterMembers_;  // by registry serial (an address can be given to another light)
		std::map<std::uint32_t, Cluster> clusters_;              // by number, in the order they were made
		std::uint32_t nextCluster_ = 1;
	};
}

namespace RayTracingPointLights
{
	/// (R6) SelectOnEngine's twin for New Rules: Light Selection (SelectorEngine.cpp): the registry's holder (the producer's entries), Gather (the same
	/// inputs as Selector::Select), the producer, its census asks repeated, the census trim. The light-input recording (LightRec) records
	/// Selector::Select only: it does not run on these frames.
	std::uint32_t SelectOnEngineR6(Selector& a_selector, RayTracingR6::Producer& a_producer, const Config& a_config, const double a_camera[3], const float a_rect[4],
		std::uint32_t a_frame, GpuSource* o_sources);
}
