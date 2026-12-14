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
#include "Utils/LightRegistryCore.h"

#include "Features/LightLimitFix.h"

#include <functional>
#include <string>
#include <vector>

namespace Util::LightRegistry
{
	/// The look traits for LightLimitFix::LightData (the statements the A2 code used on it).
	struct LookTraits
	{
		static float Distance(const float a[3], const float b[3])
		{
			return RE::NiPoint3(a[0], a[1], a[2]).GetDistance(RE::NiPoint3(b[0], b[1], b[2]));
		}
		static float& Fade(LightLimitFix::LightData& a_light) { return a_light.fade; }
		static bool Shadow(const LightLimitFix::LightData& a_light) { return a_light.lightFlags.any(LightLimitFix::LightFlags::Shadow); }
		static bool PortalStrict(const LightLimitFix::LightData& a_light) { return a_light.lightFlags.any(LightLimitFix::LightFlags::PortalStrict); }
		static void KeepFrame(LightLimitFix::LightData& a_kept, const LightLimitFix::LightData& a_now)
		{
			std::copy_n(a_now.positionWS, 2, a_kept.positionWS);
			a_kept.roomFlags = a_now.roomFlags;
			a_kept.lightFlags = a_now.lightFlags;
			a_kept.shadowMaskIndex = a_now.shadowMaskIndex;
			a_kept.rtShadow = a_now.rtShadow;
		}
	};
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
		Count
	};
	[[nodiscard]] const char* KindName(Kind a_kind);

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

		// ---- presence ----
		LiveTable& Presence() { return presence_; }
		LegacyTable& LegacyPresence() { return legacyPresence_; }  // TEMPORARY (S2.2: delete)
		/// (53s) How far a light had faded in at the last Light Limit Fix upload (LightLimitFix::PresenceShare's contract).
		float PresenceShare(const RE::BSLight* a_light);
		/// (53s) The lodDimmer Light Limit Fix and Ray Tracing's selection use for a light (LightLimitFix::EffectiveLodDimmer's contract).
		float EffectiveLodDimmer(RE::BSLight* a_light);
		/// (53s) The ordinary-light distance fade at this light's distance (LightLimitFix::OrdinaryLodDimmer's contract).
		static float OrdinaryLodDimmer(const RE::BSLight* a_light);

		// ---- Mirror Check (TEMPORARY, S2.2: delete) ----
		/// Whether this frame runs the legacy code beside the registry (latched at the frame's first call).
		[[nodiscard]] bool MirrorActive();
		/// The menu switch: off stops the check for the session (the legacy state is no longer advanced, so it cannot resume).
		void SetMirrorWanted(bool a_on);
		[[nodiscard]] bool MirrorWanted() const { return mirrorWanted_; }
		[[nodiscard]] bool MirrorStopped() const { return mirrorStopped_; }
		void Mismatch(Kind a_kind, const std::string& a_detail);
		/// Adds the QPC time of mirror-only work to this frame's cost.
		void AddMirrorTicks(std::int64_t a_ticks) { costTicksThisFrame_ += a_ticks; }
		[[nodiscard]] std::string MirrorStatus() const;
		[[nodiscard]] std::uint32_t MirrorMismatchesLastFrame() const { return mismatchesLastFrame_; }
		[[nodiscard]] std::uint64_t MirrorMismatchesTotal() const { return mismatchesTotal_; }
		/// F7 lr_mirror_mismatches: the mismatches since the previous trace row (one row per frame while tracing; 0 when off).
		std::uint32_t TakeTraceMismatches()
		{
			const std::uint32_t n = mismatchesForTrace_;
			mismatchesForTrace_ = 0;
			return n;
		}
		[[nodiscard]] double MirrorCostLastFrameMs() const { return costLastFrameMs_; }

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
			std::int64_t start_ = 0;
		};

	private:
		void Tick();  // the frame roll-over (counters, cost, the latched switch)
		static bool CollectLists(std::vector<RE::BSLight*>* o_lights);
		[[nodiscard]] bool Held(const void* a_light) const;

		LightRegistryCore::IdentityTable identity_;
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
		std::uint32_t mismatchesThisFrame_ = 0, mismatchesLastFrame_ = 0, mismatchesForTrace_ = 0;
		std::uint64_t mismatchesTotal_ = 0;
		std::uint64_t mismatchesByKind_[static_cast<int>(Kind::Count)]{};
		bool loggedKind_[static_cast<int>(Kind::Count)]{};
		std::string lastMismatch_;
		std::int64_t costTicksThisFrame_ = 0;
		double costLastFrameMs_ = 0.0, costEmaMs_ = -1.0;
	};

	inline Registry& Get() { return Registry::Get(); }

	/// Bit-for-bit equality of two light records (each field's bits; padding ignored). On a difference, o_field names the first one.
	bool SameLight(const LightLimitFix::LightData& a, const LightLimitFix::LightData& b, const char** o_field = nullptr);
	/// A light record as text for a mismatch log (hex bits of each field).
	std::string LightText(const LightLimitFix::LightData& a_light);
}
