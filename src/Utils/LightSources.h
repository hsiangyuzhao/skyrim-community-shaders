#pragma once

#include "Utils/LightKind.h"

#include <span>
#include <unordered_map>

/**
 * @brief What stands around the lights and could give their light, kept up to date while the player stays: the memory behind
 * LightKind::Surroundings, without engine types (tools/light_kind_test.cpp compiles this file).
 *
 * LightKinds.cpp shows it every loaded reference again and again (Note), in rounds. What is new counts at once. What is gone counts when a second
 * round has not found it either: a flame that blinks is a flame. An answer is given only by a round that began after the light was there.
 * References are known by their form number, never by an address.
 */
namespace LightKind
{
	class SourceTable
	{
	public:
		enum class State : std::uint8_t
		{
			Nothing,  ///< disabled, or nothing of it can give light
			Waiting,  ///< its 3D, or a particle system it uses, is still to come
			Here
		};
		static constexpr double kGiveUpSeconds = 5.0;  ///< how long an answer waits for a reference that stays without its 3D
		static constexpr float kShownReach = 1024.0f;   ///< how far the page looks for what is nearest to a light; no kind depends on it
		static constexpr float kWaitingReach = 512.0f;  ///< how far from its origin an object's surfaces are expected

		void Clear()
		{
			const auto revision = revision_;
			*this = {};
			revision_ = revision + 1;  // no answer from before looks current
		}

		/// a_now: seconds played (the clock stands still behind loading screens).
		void BeginRound(double a_now)
		{
			++round_;
			roundBegan_ = a_now;
			inRound_ = true;
		}
		void EndRound()
		{
			if (!inRound_)
				return;
			inRound_ = false;
			for (auto it = references_.begin(); it != references_.end();) {
				auto& r = it->second;
				if (r.round != round_)
					Missed(r);
				it = Empty(r) ? references_.erase(it) : std::next(it);
			}
			complete_ = round_;
			completeBegan_ = roundBegan_;
		}
		[[nodiscard]] bool InRound() const { return inRound_; }
		[[nodiscard]] double RoundBegan() const { return roundBegan_; }

		void Note(std::uint32_t a_id, State a_state, const float (&a_position)[3], std::span<const Source> a_sources = {})
		{
			const bool nothing = a_state == State::Nothing || (a_state == State::Here && a_sources.empty());
			auto it = references_.find(a_id);
			if (it == references_.end()) {
				if (nothing)
					return;
				it = references_.try_emplace(a_id).first;
			}
			auto& r = it->second;
			r.round = round_;
			std::copy_n(a_position, 3, r.position);
			if (a_state == State::Waiting) {
				if (!r.waiting) {
					r.waitingSince = roundBegan_;
					++touched_;
				}
				r.waiting = true;
				return;
			}
			Arrived(r);
			if (a_state == State::Nothing) {
				Missed(r);
				return;
			}
			if (Same(r.sources, a_sources)) {
				r.missed = 0;
				return;
			}
			if (a_sources.size() < r.sources.size() && ++r.missed < 2)
				return;
			r.missed = 0;
			r.sources.assign(a_sources.begin(), a_sources.end());
			Changed();
		}

		/// A light hangs on a_id. It counts as long as the reference is there, whatever the game's light lists say meanwhile.
		/// a_light tells the lights of one reference apart: one that moves is one light.
		void NoteLit(std::uint32_t a_id, const void* a_light, const float (&a_position)[3])
		{
			auto& r = references_[a_id];
			for (std::size_t i = 0; i < r.lit.size(); ++i) {
				if (r.litBy[i] != a_light && Distance2(r.lit[i].position, a_position) > kFlicker * kFlicker)
					continue;
				r.litBy[i] = a_light;  // (the game makes a light anew in its old place)
				if (Distance2(r.lit[i].position, a_position) <= kFlicker * kFlicker)
					return;
				std::copy_n(a_position, 3, r.lit[i].position);
				Changed();
				return;
			}
			if (r.lit.size() >= kMostLit) {
				r.lit.erase(r.lit.begin());
				r.litBy.erase(r.litBy.begin());
			}
			if (r.lit.empty() && r.sources.empty() && !r.waiting) {
				r.round = round_;
				std::copy_n(a_position, 3, r.position);
			}
			r.lit.push_back({ Source::Type::Lit, { a_position[0], a_position[1], a_position[2] }, 0.0f });
			r.litBy.push_back(a_light);
			Changed();
		}
		/// Changes whenever an answer may have.
		[[nodiscard]] std::uint32_t Revision() const { return revision_; }
		[[nodiscard]] std::uint32_t Rounds() const { return complete_; }

		/// a_since: when the light was first seen; known stays false until the answer rests on enough.
		[[nodiscard]] Surroundings Around(const float (&a_position)[3], double a_since, double a_now) const
		{
			Surroundings around;
			around.known = complete_ != 0 && completeBegan_ >= a_since;
			Flatten();
			for (const auto& source : flat_)
				Consider(a_position, source, around);
			constexpr float reach = kSourceReach + kWaitingReach;
			for (const auto& w : flatWaiting_)
				if (a_now - std::max(w.since, a_since) < kGiveUpSeconds && Distance2(w.position, a_position) <= reach * reach)
					around.known = false;
			return around;
		}

		/// How far the nearest thing of each sort is, up to kShownReach; known: every loaded reference was looked at.
		[[nodiscard]] Surroundings Nearest(const float (&a_position)[3]) const
		{
			Surroundings nearest;
			nearest.known = complete_ != 0;
			Flatten();
			for (const auto& source : flat_)
				Consider(a_position, source, nearest, kShownReach);
			return nearest;
		}

		struct Size
		{
			std::uint32_t references = 0, sources = 0, waiting = 0;
		};
		[[nodiscard]] Size GetSize() const
		{
			Size size;
			for (const auto& [id, r] : references_) {
				++size.references;
				size.sources += static_cast<std::uint32_t>(r.sources.size() + r.lit.size());
				size.waiting += r.waiting ? 1u : 0u;
			}
			return size;
		}

	private:
		struct Waiting
		{
			float position[3];
			double since;
		};
		void Flatten() const
		{
			if (flatOf_ == touched_)
				return;
			flatOf_ = touched_;
			flat_.clear();
			flatWaiting_.clear();
			for (const auto& [id, r] : references_) {
				flat_.insert(flat_.end(), r.sources.begin(), r.sources.end());
				flat_.insert(flat_.end(), r.lit.begin(), r.lit.end());
				if (r.waiting)
					flatWaiting_.push_back({ { r.position[0], r.position[1], r.position[2] }, r.waitingSince });
			}
		}
		static constexpr float kFlicker = 16.0f;
		static constexpr std::size_t kMostLit = 32;
		struct Reference
		{
			float position[3]{};
			std::vector<Source> sources;
			std::vector<Source> lit;
			std::vector<const void*> litBy;  ///< beside lit; only compared
			bool waiting = false;
			double waitingSince = 0.0;
			std::uint32_t round = 0;
			std::uint32_t missed = 0;  ///< rounds in a row that did not find what is kept
		};
		static bool Empty(const Reference& r) { return !r.waiting && r.sources.empty() && r.lit.empty(); }
		static float Distance2(const float (&a)[3], const float (&b)[3])
		{
			const float d[3] = { a[0] - b[0], a[1] - b[1], a[2] - b[2] };
			return d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
		}
		static bool Same(const std::vector<Source>& a_kept, std::span<const Source> a_seen)
		{
			return std::equal(a_kept.begin(), a_kept.end(), a_seen.begin(), a_seen.end(), [](const Source& a, const Source& b) {
				return a.type == b.type && Distance2(a.position, b.position) <= 4.0f * 4.0f && std::abs(a.radius - b.radius) <= 4.0f;
			});
		}
		void Changed()
		{
			++revision_;
			++touched_;
		}
		void Arrived(Reference& r)
		{
			touched_ += r.waiting ? 1u : 0u;
			r.waiting = false;
		}
		void Missed(Reference& r)
		{
			Arrived(r);
			if ((r.sources.empty() && r.lit.empty()) || ++r.missed < 2)
				return;
			r.sources.clear();
			r.lit.clear();
			r.litBy.clear();
			Changed();
		}

		std::unordered_map<std::uint32_t, Reference> references_;
		std::uint32_t round_ = 0, complete_ = 0;
		std::uint32_t revision_ = 1;
		double roundBegan_ = 0.0, completeBegan_ = 0.0;
		bool inRound_ = false;
		std::uint64_t touched_ = 1;  ///< anything Around reads has changed
		mutable std::uint64_t flatOf_ = 0;
		mutable std::vector<Source> flat_;
		mutable std::vector<Waiting> flatWaiting_;
	};
}
