#pragma once

#include "Utils/LightShadowRecord.h"

#include <format>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>

namespace LightShadow
{
	/// Reason in the log, the overlay and a saved frame.
	inline constexpr std::array<const char*, static_cast<std::size_t>(Reason::kCount)> kReasonNames = { "off", "not_installed", "own_object_list", "other_scene", "unreadable",
		"failed_check", "no_memory", "new_light", "view_changes", "rooms_change", "scene_changes", "too_many_objects", "contradicted", "not_drawn", "missed_writes", "nothing_casts",
		"waits_its_turn", "watching" };

	/**
	 * @brief All lights through a frame: what LightShadowCache does between the engine's calls, without the engine's calls.
	 *
	 * For each light: Prepare() compares its record with the scene and decides on its walk; the caller has the engine walk; AfterWalk() accepts
	 * the walk or asks for a second one; BeginMap() / EndMap() stand around the engine's draws of each of its maps, SortPass() / BindTarget()
	 * before each draw. A light with nothing to do here is Refuse()d with the reason.
	 *
	 * The self-check takes one light at a time through a round: its still objects are drawn once more, some per frame, into a map of their own,
	 * which is compared with the kept map, tile by tile; then the light's map of the frame is compared with the kept map it was copied from. A
	 * round in which anything of the kept map changes is given up; the next light gets its turn. Between rounds, one tile of every joined map
	 * is looked at.
	 *
	 * `Gpu` is MapGpu or a stand-in with the same functions; `Scene` is EngineScene. Render thread only.
	 */
	template <class Scene, class Key, class Gpu, class User>
	class Flow
	{
	public:
		using Cache = LightCache<Scene, Key>;
		using Rec = typename Cache::Rec;
		using Object = typename Scene::Object;
		using KeptMap = typename Gpu::Map;
		using LightId = const void*;

		struct Light
		{
			User user{};                   ///< the caller's
			Cache cache;
			std::unique_ptr<KeptMap> kept;
			std::uint32_t walk = 0;        ///< the last scene walk of it
			std::uint32_t seen = 0;        ///< the last frame it was in the light list
			double seenAt = 0.0;
			bool unpainted = false;        ///< this frame's plan changes the kept map and its draws have not come yet
			Reason why = Reason::kCount;   ///< the game's way in its last walk, and why; else kCount
			// the self-check
			double triedAt = 0.0;          ///< its last turn, however that ended
			std::uint32_t rounds = 0;      ///< rounds it passed
			std::uint32_t odd = 0;         ///< rounds in a row in which an object was not drawn as recorded, for no reason seen
			std::vector<typename Scene::Raw> rawGood, rawNow;
		};
		struct Stats
		{
			std::uint32_t wholeMaps = 0, parts = 0, copies = 0, joins = 0, stillDraws = 0, probeDraws = 0, keptFrames = 0;
			std::uint32_t rounds = 0, disturbed = 0, empty = 0, differences = 0;
			std::array<std::uint32_t, static_cast<std::size_t>(Reason::kCount)> plain{};
		};
		/// What a light's frame depends on, from the caller.
		struct Request
		{
			Key key;
			Object root{};
			std::uint32_t mark = 0;
			bool mayKeep = true;     ///< a kept map may be begun
			bool preprocess = true;  ///< Scene::preprocess
		};
		enum class Walk : std::uint8_t
		{
			kPlain,    ///< the engine's own
			kRecorded  ///< Record's Enter / Leave / Append around it
		};

		static constexpr std::uint32_t kMostMaps = 6;       ///< the four lights the game draws at a time, and two it drew a moment ago
		static constexpr double kForgetSeconds = 10.0;      ///< a light that is not drawn any more
		static constexpr std::uint32_t kProbesPerFrame = 64;
		static constexpr double kCheckSeconds = 30.0, kRetrySeconds = 2.0;
		static constexpr std::uint32_t kOddRounds = 3;

		Gpu gpu;
		std::function<void(bool a_error, const std::string&)> log;

		// ---- a frame ---------------------------------------------------------------------------------------------------------------------------

		/// a_place: where the player is; a light that failed its check is given another chance when that changes. a_missedWrites: something in
		/// memory was rewritten in the frame before the last.
		void BeginFrame(double a_now, const void* a_place, bool a_missedWrites)
		{
			++frame;
			now = a_now;
			if (a_place && a_place != place) {
				place = a_place;
				failed.clear();
			}
			for (auto it = lights.begin(); it != lights.end();) {
				auto& light = *it->second;
				if (light.walk + 1 < frame) {
					if (a_missedWrites)
						Restart(light, Reason::kMissedWrites);
					if (now - light.cache.lastNow >= kForgetSeconds)
						Restart(light, Reason::kNewLight);
					if (light.cache.Now() == Cache::State::kPlain)
						FreeMap(light);
					if (light.seen + 1 < frame && now - light.seenAt >= kForgetSeconds) {
						it = lights.erase(it);
						continue;
					}
				}
				++it;
			}
			const auto gone = [this](LightId a_id) {
				const auto* light = Find(a_id);
				return !light || light->walk + 2 < frame;
			};
			if (check.phase != Phase::kIdle && (gone(check.light) || (check.phase != Phase::kReading && Find(check.light)->cache.Now() != Cache::State::kKept)))
				GiveUpRound();
			if (check.joinReading && gone(check.joinLight))
				check.joinReading = false;
		}
		/// A light of this frame's list.
		Light& See(LightId a_id)
		{
			auto& light = lights[a_id];
			if (!light)
				light = std::make_unique<Light>();
			light->seen = frame;
			light->seenAt = now;
			return *light;
		}
		/// Another light at the same address, or the same with another view of the world.
		void Renew(Light& a_light)
		{
			a_light.cache.Restart(now, frame, Reason::kNewLight);
			a_light.rounds = a_light.odd = 0;
			a_light.rawGood.clear();
		}
		[[nodiscard]] Light* Find(LightId a_id) const
		{
			const auto it = lights.find(a_id);
			return it != lights.end() ? it->second.get() : nullptr;
		}
		/// The light, if it is in this frame's list.
		[[nodiscard]] Light* Current(LightId a_id) const
		{
			auto* light = Find(a_id);
			return light && light->seen == frame ? light : nullptr;
		}

		// ---- the walk --------------------------------------------------------------------------------------------------------------------------

		void Refuse(Light* a_light, Reason a_why)
		{
			if (a_light)
				Restart(*a_light, a_why);
			CountPlain(a_light, a_why);
		}
		[[nodiscard]] bool Failed(LightId a_id) const { return failed.contains(a_id); }

		Walk Prepare(LightId a_id, Light& a_light, const Request& a_request)
		{
			auto& cache = a_light.cache;
			if (Failed(a_id)) {
				Refuse(&a_light, Reason::kFailedCheck);
				return Walk::kPlain;
			}
			if (a_light.unpainted)  // the kept map is not what the record says
				Restart(a_light, Reason::kNotDrawn);
			a_light.unpainted = false;
			a_light.walk = frame;
			cache.record.scene.preprocess = a_request.preprocess;
			if (a_light.kept && !gpu.Fits(*a_light.kept))
				DropMap(a_light);
			const bool turn = turnFrame != frame && a_request.mayKeep;
			noMemory = turn && cache.Now() == Cache::State::kWatching && !GetMap(a_light);
			const auto& plan = cache.Begin(a_request.key, a_request.root, frame, now, a_request.mark, turn && !noMemory);
			if (cache.Begins())
				turnFrame = frame;
			if (cache.Now() == Cache::State::kPlain)  // what the record's indices mean is gone
				a_light.rawGood.clear();
			ReadCounts(a_id, a_light);
			CheckTurn(a_id, a_light);
			if (plan.walk != Cache::Walk::kPlain)
				return Walk::kRecorded;
			CountPlain(&a_light, noMemory ? Reason::kNoMemory : cache.Why());
			return Walk::kPlain;
		}
		/// After a recorded walk. False: walk it again, the whole way, leaving out what the first walk handed over.
		bool AfterWalk(LightId a_id, Light& a_light)
		{
			auto& cache = a_light.cache;
			const auto& plan = cache.ThisFrame();
			missed = cache.record.Missed();
			if (!cache.EndWalk()) {
				if (check.light == a_id)
					GiveUpRound();
				CountPlain(&a_light, Reason::kContradicted);
				return false;
			}
			if (!plan.kept) {
				CountPlain(&a_light, cache.Why());
				return true;
			}
			Count([](Stats& s) { ++s.keptFrames; });
			a_light.why = Reason::kCount;
			a_light.unpainted = plan.paintAll || !plan.clear.empty() || cache.record.Paints();
			return true;
		}
		/// Objects the last walk came to that had not been there when the record was compared.
		[[nodiscard]] std::uint32_t Missed() const { return missed; }

		// ---- the draws -------------------------------------------------------------------------------------------------------------------------

		[[nodiscard]] bool UsesKeptMap(const Light& a_light) const { return a_light.walk == frame && a_light.cache.ThisFrame().kept; }
		/// The engine has bound and cleared the slice and draws one of the light's maps (one, or two halves of a slice) next.
		void BeginMap(LightId a_id, Light& a_light, std::uint32_t a_part, std::uint32_t a_parts, std::uint32_t a_slice)
		{
			auto& cache = a_light.cache;
			const auto& plan = cache.ThisFrame();
			draw.light = &a_light;
			draw.id = a_id;
			draw.part = a_part;
			draw.parts = a_parts;
			draw.slice = a_slice;
			draw.target = Rec::Target::kFrame;
			if (a_part != 0)
				return;
			sorting = cache.record.PrepareDraws();
			draw.sent = 0;
			draw.paints = plan.paintAll || !plan.clear.empty() || cache.record.Paints();
			draw.map = {};
			std::memset(&draw.map, 0, sizeof(draw.map));
			if (draw.paints) {
				if (plan.paintAll)
					gpu.Clear(*a_light.kept);
				else if (!plan.clear.empty())
					gpu.ClearParts(*a_light.kept, plan.clear);
				Count([&plan](Stats& s) { plan.paintAll ? ++s.wholeMaps : s.parts += static_cast<std::uint32_t>(plan.clear.size()); });
			} else {
				gpu.CopyToSlice(*a_light.kept, a_slice);
				Count([](Stats& s) { ++s.copies; });
				if (check.light == a_id && check.phase == Phase::kSlice)
					gpu.CountSlice(Gpu::kRound, *a_light.kept, a_slice, false, check.tile);
			}
			if (check.light == a_id && check.phase == Phase::kDrawing && check.begins) {
				gpu.Clear(*check.map);
				check.begins = false;
			}
		}
		/// Draws have to be sorted: the pass and the draw have to be announced.
		[[nodiscard]] bool Sorting() const { return sorting; }
		void SortPass(Object a_shape)
		{
			draw.target = draw.light ? draw.light->cache.record.OnDraw(a_shape) : Rec::Target::kFrame;
			if (draw.target == Rec::Target::kKept)
				Count([](Stats& s) { ++s.stillDraws; });
			else if (draw.target == Rec::Target::kProbe)
				Count([](Stats& s) { ++s.probeDraws; });
		}
		void BindTarget()
		{
			if (!draw.light)
				return;
			gpu.SendDraw(draw.target == Rec::Target::kFrame ? nullptr : draw.target == Rec::Target::kKept ? draw.light->kept.get() : check.map.get());
			if (draw.target == Rec::Target::kFrame)
				return;
			draw.light->cache.record.Drawn();
			++draw.sent;
		}
		/// After the draws of one map. a_view: how it was drawn; a_known: a footprint can be worked out from it (its viewport is right anyway).
		void EndMap(const View& a_view, bool a_known)
		{
			auto& light = *draw.light;
			auto& cache = light.cache;
			gpu.EndDraws();
			if (a_known && draw.map.count == draw.part)
				draw.map.views[draw.map.count++] = a_view;
			if (draw.paints) {
				gpu.Join(*light.kept, draw.slice, a_view.viewport);
				Count([](Stats& s) { ++s.joins; });
			}
			draw.light = nullptr;
			if (draw.part + 1 < draw.parts)
				return;
			sorting = false;
			draw.map.width = gpu.Width(), draw.map.height = gpu.Height();
			if (draw.map.count != draw.parts)
				draw.map.count = 0;  // no footprints: a change means the whole map
			cache.SetMap(draw.map);
			light.unpainted = false;
			const bool whole = cache.ThisFrame().paintAll;
			const bool some = std::any_of(cache.record.Shapes().begin(), cache.record.Shapes().end(), [this](const auto& a_shape) { return a_shape.appendFrame == frame; });
			typename Rec::Finish finish;
			cache.record.FinishDraws(finish);
			if (draw.paints) {
				if (check.light == draw.id && (check.phase == Phase::kDrawing || check.phase == Phase::kComparing || check.phase == Phase::kSlice))
					GiveUpRound();
				CountJoin(draw.id, light);
				if (whole && some && !draw.sent)
					Restart(light, Reason::kNothingCasts);
				return;
			}
			if (check.light != draw.id)
				return;
			// Another thread may have changed something and changed it back before anybody looked: once is no failure.
			if (!finish.wrong.empty() && ++light.odd >= kOddRounds)
				Differs(draw.id, light, "the game no longer draws objects of its kept map, or draws others", finish.wrong);
			else if (!finish.wrong.empty() || finish.changed)
				GiveUpRound();
			else
				AdvanceRound(light);
		}

		// ---- looking at it ---------------------------------------------------------------------------------------------------------------------

		struct Now
		{
			std::uint32_t lights = 0, still = 0, moving = 0, nodes = 0, maps = 0;
			std::uint32_t checked = 0;  ///< of the lights: with at least one round passed
			std::array<std::uint32_t, kUnkeptCodes> unkept{};
			std::array<std::uint32_t, static_cast<std::size_t>(Reason::kCount)> plain{};
		};
		[[nodiscard]] Now Look() const
		{
			Now result;
			result.maps = made + (check.map ? 1 : 0);
			for (const auto& [id, light] : lights) {
				if (light->walk + 1 < frame)
					continue;
				if (light->why != Reason::kCount) {
					++result.plain[static_cast<std::size_t>(light->why)];
					continue;
				}
				const auto counts = light->cache.record.Count();
				++result.lights;
				result.checked += light->rounds != 0;
				result.still += counts.still;
				result.moving += counts.moving;
				result.nodes += counts.nodes;
				for (std::size_t i = 0; i < counts.unkept.size(); ++i)
					result.unkept[i] += counts.unkept[i];
			}
			return result;
		}
		[[nodiscard]] const auto& Lights() const { return lights; }
		[[nodiscard]] bool AnyRecord() const
		{
			return std::any_of(lights.begin(), lights.end(), [](const auto& a_pair) { return a_pair.second->cache.Now() != Cache::State::kPlain; });
		}
		[[nodiscard]] std::uint32_t Frame() const { return frame; }
		[[nodiscard]] double Time() const { return now; }
		Stats window, total;
		std::string lastDifference;

	private:
		enum class Phase : std::uint8_t
		{
			kIdle,
			kDrawing,    ///< its still objects, some per frame
			kComparing,  ///< its kept map with them, one tile per frame
			kSlice,      ///< the light's map after the copy, one tile per frame
			kReading
		};
		struct Check
		{
			Phase phase = Phase::kIdle;
			LightId light = nullptr;
			std::uint32_t cursor = 0, tile = 0;
			std::uint32_t casting = 0;             ///< still objects with an image when the round began
			bool begins = false, ends = false;
			bool awaited = false;                  ///< the last walk was asked for objects whose draws have not come
			double nextAt = 0.0;
			std::unique_ptr<KeptMap> map;
			// joins
			bool joinReading = false;
			LightId joinLight = nullptr;
			std::uint32_t joinTile = 0;
		};
		struct Draw
		{
			Light* light = nullptr;  ///< whose map the engine is drawing now
			LightId id = nullptr;
			std::uint32_t part = 0, parts = 1, slice = 0;
			std::uint32_t sent = 0;  ///< draws that went to a map of ours
			bool paints = false;
			typename Rec::Target target = Rec::Target::kFrame;
			Map map;
		};

		template <class Change>
		void Count(const Change& a_change)
		{
			a_change(window);
			a_change(total);
		}
		void CountPlain(Light* a_light, Reason a_why)
		{
			Count([a_why](Stats& s) { ++s.plain[static_cast<std::size_t>(a_why)]; });
			if (a_light) {
				a_light->walk = frame;
				a_light->why = a_why;
			}
		}
		void Restart(Light& a_light, Reason a_why)
		{
			if (a_light.cache.Now() != Cache::State::kPlain)
				a_light.cache.Restart(now, frame, a_why);
			a_light.unpainted = false;
		}

		void FreeMap(Light& a_light)
		{
			if (a_light.kept)
				freeMaps.push_back(std::move(a_light.kept));
		}
		void DropMap(Light& a_light)
		{
			Restart(a_light, Reason::kViewChanges);
			a_light.kept.reset();
			--made;
		}
		/// The light gets a map: a free one, a new one, or that of the light drawn longest ago.
		bool GetMap(Light& a_light)
		{
			if (a_light.kept)
				return true;
			made -= static_cast<std::uint32_t>(std::erase_if(freeMaps, [this](const auto& a_map) { return !gpu.Fits(*a_map); }));
			if (freeMaps.empty() && made >= kMostMaps) {
				Light* oldest = nullptr;
				for (auto& [id, other] : lights)
					if (other->kept && other->walk + 1 < frame && (!oldest || other->walk < oldest->walk))
						oldest = other.get();
				if (!oldest)
					return false;
				Restart(*oldest, Reason::kNewLight);
				FreeMap(*oldest);
			}
			if (!freeMaps.empty()) {
				a_light.kept = std::move(freeMaps.back());
				freeMaps.pop_back();
			} else if ((a_light.kept = gpu.Make()) != nullptr) {
				++made;
				Log(false, std::format("Kept shadow map {} made: {}x{}", made, gpu.Width(), gpu.Height()));
			}
			return a_light.kept != nullptr;
		}
		void Log(bool a_error, const std::string& a_text)
		{
			if (log)
				log(a_error, a_text);
		}

		// ---- the self-check --------------------------------------------------------------------------------------------------------------------

		void GiveUpRound()
		{
			if (check.phase == Phase::kIdle)
				return;
			check.phase = Phase::kIdle;
			check.nextAt = now + kRetrySeconds;
			Count([](Stats& s) { ++s.disturbed; });
		}
		void Differs(LightId a_id, Light& a_light, const std::string& a_what, const std::vector<std::uint32_t>& a_shapes)
		{
			const auto& shapes = a_light.cache.record.Shapes();
			lastDifference = a_what;
			Log(true, std::format("SELF-CHECK FAILED for light {}: {}. It is drawn the game's way until the scene changes. {} objects there:", a_id, a_what, a_shapes.size()));
			std::size_t listed = 0;
			for (const std::uint32_t index : a_shapes) {
				if (index >= shapes.size() || shapes[index].kind != Rec::Kind::kStill)
					continue;
				if (++listed > 8)
					break;
				const auto name = Scene::Describe(shapes[index].object);
				const bool known = index < a_light.rawGood.size() && index < a_light.rawNow.size();
				Log(true, std::format("  {}:{}", name, known ? Scene::DescribeRaw(a_light.rawGood[index], a_light.rawNow[index]) : std::string(" (first check of this light: nothing to compare with)")));
				if (listed == 1)
					lastDifference += ": " + name;
			}
			Count([](Stats& s) { ++s.differences; });
			failed[a_id] = place;
			Restart(a_light, Reason::kFailedCheck);
			FreeMap(a_light);
			if (check.light == a_id && check.phase != Phase::kIdle) {
				check.phase = Phase::kIdle;
				check.nextAt = now + kCheckSeconds;
			}
		}

		/// Between a light's comparison and its walk: whether the self-check does something with it in this frame.
		void CheckTurn(LightId a_id, Light& a_light)
		{
			auto& cache = a_light.cache;
			const auto& plan = cache.ThisFrame();
			const bool quiet = plan.kept && !plan.paintAll && plan.clear.empty();
			if (check.phase == Phase::kIdle && now >= check.nextAt && plan.kept) {
				for (const auto& [id, other] : lights)  // the light whose turn was longest ago
					if (other->walk + 1 >= frame && other->cache.Now() == Cache::State::kKept && other->triedAt < a_light.triedAt)
						return;
				a_light.triedAt = now;
				if (!quiet) {  // it had its turn
					Count([](Stats& s) { ++s.disturbed; });
					return;
				}
				if (check.map && !gpu.Fits(*check.map))
					check.map.reset();
				if (!check.map)
					check.map = gpu.Make();
				if (!check.map || !gpu.BeginCount(Gpu::kRound)) {
					check.nextAt = now + kCheckSeconds;
					return;
				}
				check.phase = Phase::kDrawing;
				check.light = a_id;
				check.cursor = 0;
				check.casting = cache.record.Casting();
				check.begins = true;
				check.awaited = false;
			}
			if (check.phase != Phase::kDrawing || check.light != a_id || !quiet)
				return;  // if its kept map changes, EndMap gives the round up
			if (check.awaited)  // the light was walked but not drawn
				return GiveUpRound();
			check.awaited = true;
			auto& record = cache.record;
			const std::uint32_t from = check.cursor;
			check.ends = !record.SelectProbes(check.cursor, kProbesPerFrame);
			a_light.rawNow.resize(record.Shapes().size());
			for (std::uint32_t i = from; i < check.cursor; ++i)
				if (record.Shapes()[i].probeFrame == frame)
					a_light.rawNow[i] = Scene::ReadRaw(record.Shapes()[i].object);
		}
		/// After the light's draws of a frame in which its kept map did not change.
		void AdvanceRound(Light& a_light)
		{
			switch (check.phase) {
			case Phase::kDrawing:
				check.awaited = false;
				if (check.ends) {
					check.phase = Phase::kComparing;
					check.tile = 0;
				}
				break;
			case Phase::kComparing:
				gpu.CountMaps(Gpu::kRound, *a_light.kept, *check.map, check.tile);
				if (++check.tile >= gpu.Tiles()) {
					check.phase = Phase::kSlice;
					check.tile = 0;
				}
				break;
			case Phase::kSlice:  // counted right after the copy (BeginMap)
				if (++check.tile >= gpu.Tiles()) {
					gpu.EndCount(Gpu::kRound);
					check.phase = Phase::kReading;
				}
				break;
			default:
				break;
			}
		}
		/// One tile of a map the kept one has just joined, unless the last answer is still on its way.
		void CountJoin(LightId a_id, Light& a_light)
		{
			if (check.joinReading || !gpu.BeginCount(Gpu::kJoins))
				return;
			check.joinTile = (check.joinTile + 1) % std::max(gpu.Tiles(), 1u);
			gpu.CountSlice(Gpu::kJoins, *a_light.kept, draw.slice, true, check.joinTile);
			gpu.EndCount(Gpu::kJoins);
			check.joinReading = true;
			check.joinLight = a_id;
		}
		/// With the light's record just compared (its objects may be looked at).
		void ReadCounts(LightId a_id, Light& a_light)
		{
			std::optional<typename Gpu::Counts> counts;
			if (check.joinReading && check.joinLight == a_id && gpu.ReadCount(Gpu::kJoins, counts)) {
				check.joinReading = false;
				if (counts && counts->inSlice)
					return Differs(a_id, a_light, std::format("{} texels of its map of a frame lack what its kept map holds", counts->inSlice), {});
			}
			if (check.phase != Phase::kReading || check.light != a_id || !gpu.ReadCount(Gpu::kRound, counts))
				return;
			check.phase = Phase::kIdle;
			check.nextAt = now + kCheckSeconds;
			if (!counts)
				return;
			if (counts->differ) {
				std::vector<std::uint32_t> there;
				a_light.cache.record.ForEachIn(counts->where, a_light.cache.Views(), a_light.cache.ViewsSerial(), [&there](std::uint32_t a_index) { there.push_back(a_index); });
				// Those whose memory changed since the last good check first.
				std::stable_partition(there.begin(), there.end(), [&a_light](std::uint32_t a_index) {
					return a_index < a_light.rawGood.size() && a_index < a_light.rawNow.size() && a_light.rawGood[a_index] != a_light.rawNow[a_index];
				});
				const auto& r = counts->where;
				Differs(a_id, a_light, std::format("{} texels of its kept map differ from the same objects drawn now, in {},{} - {},{}", counts->differ, r.x0, r.y0, r.x1, r.y1), there);
			} else if (counts->inSlice) {
				Differs(a_id, a_light, std::format("{} texels of its map of a frame differ from the kept map it was copied from", counts->inSlice), {});
			} else if (check.casting && !counts->drawn) {
				Count([](Stats& s) { ++s.empty; });  // nothing was drawn again: nothing was checked
			} else {
				Count([](Stats& s) { ++s.rounds; });
				++a_light.rounds;
				a_light.odd = 0;
				a_light.rawGood.swap(a_light.rawNow);
			}
		}

		std::unordered_map<LightId, std::unique_ptr<Light>> lights;
		std::unordered_map<LightId, const void*> failed;  // -> the place it failed in
		std::vector<std::unique_ptr<KeptMap>> freeMaps;
		std::uint32_t frame = 0, turnFrame = 0, made = 0, missed = 0;
		double now = 0.0;
		const void* place = nullptr;
		bool noMemory = false, sorting = false;
		Draw draw;
		Check check;
	};
}
