#pragma once

#include "Utils/LightShadowRecord.h"

#include <format>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace LightShadow
{
	/// Reason in the log, the overlay and a saved frame.
	inline constexpr std::array<const char*, static_cast<std::size_t>(Reason::kCount)> kReasonNames = { "off", "not_installed", "other_scene", "unreadable",
		"failed_check", "new_light", "resumed", "view_changes", "rooms_change", "scene_changes", "map_size", "map_taken", "too_many_objects", "contradicted", "not_drawn", "missed_writes",
		"nothing_casts", "waits_its_turn", "watching", "no_free_map", "no_memory" };

	/// What the caller knows of a light before anything of it is compared.
	struct Standing
	{
		bool installed = true;
		bool enabled = true;
		bool otherScene = false;  ///< it lights a menu's 3D: such a light never is in the list the lights are known from
		bool listed = true;       ///< it was in the engine's list at the start of the frame
		bool readable = true;     ///< its position and radius are known
	};
	/// The reason why it is drawn the game's way, else kCount.
	[[nodiscard]] constexpr Reason Refusal(const Standing& a_light)
	{
		return !a_light.installed ? Reason::kNotInstalled : !a_light.enabled ? Reason::kOff : a_light.otherScene ? Reason::kOtherScene : !a_light.listed ? Reason::kNewLight :
		       !a_light.readable ? Reason::kUnreadable :
		                           Reason::kCount;
	}

	/// a_scene: the shadow scene node the light is of (0: the world's); a_objects: the walk was asked for with objects of its own. Only the walk
	/// of a menu's scene is (1408D2F80, of node 1).
	[[nodiscard]] constexpr Standing StandingOf(bool a_installed, bool a_enabled, std::uint32_t a_scene, bool a_objects, bool a_listed, bool a_readable)
	{
		return { .installed = a_installed, .enabled = a_enabled, .otherScene = a_scene != 0 || a_objects, .listed = a_listed, .readable = a_listed && a_readable };
	}

	/// Why a round of the self-check says nothing. None of these is an inconsistency.
	enum class Void : std::uint8_t
	{
		kMapChanged,     ///< something of the kept map was drawn again meanwhile
		kObjectChanged,  ///< an object changed between the comparison and its draw (Flow::lastVoid says what)
		kNotDrawn,       ///< the light was walked and not drawn
		kLightGone,      ///< it is not drawn any more, or has no kept map any more
		kNothingDrawn,   ///< nothing came to be drawn for the comparison
		kNoAnswer,       ///< the GPU's answer was lost
		kCount
	};
	inline constexpr std::array<const char*, static_cast<std::size_t>(Void::kCount)> kVoidNames = { "map_changed", "object_changed", "not_drawn", "light_gone", "nothing_drawn", "no_answer" };

	/**
	 * @brief All lights through a frame: what LightShadowCache does between the engine's calls, without the engine's calls.
	 *
	 * Collect() is a light's scene walk from the engine's call to its return. It refuses the light (Refuse, with the reason) or has Prepare()
	 * compare its record with the scene and decide on its walk; the engine walks, with Enter(), Leave() and Append() around it if the walk is
	 * recorded; AfterWalk() says whether it has to walk once more. BeginMap() / EndMap() stand around the engine's draws of each of the light's
	 * maps, SortPass() / BindTarget() before each draw.
	 *
	 * The self-check takes one light at a time through a round: its still objects are drawn once more, some per frame, into a map of their own,
	 * which is compared with the kept map, tile by tile; then the light's map of the frame is compared with the kept map it was copied from.
	 * Between rounds, one tile of every joined map is looked at. What comes of it is one of these, counted apart:
	 *  - passed (Stats::rounds), for this light's present record (Light::Rounds);
	 *  - void: the round says nothing, and why (Void);
	 *  - an inconsistency nothing explains (Stats::unexplained): counted and logged from the first one on. The light is drawn the game's way
	 *    until the player is somewhere else at once if maps differ, after kOddRounds rounds in a row if an object is not drawn as recorded;
	 *  - it does not run: the caller's to say.
	 *
	 * A light is known by a number (LightId); nothing here looks into the engine's light. `Gpu` is MapGpu or a stand-in with the same functions;
	 * `Scene` is EngineScene. Render thread only.
	 */
	template <class Scene, class Key, class Gpu, class User>
	class Flow
	{
	public:
		using Cache = LightCache<Scene, Key>;
		using Rec = typename Cache::Rec;
		using Object = typename Scene::Object;
		using KeptMap = typename Gpu::Map;
		/// The address a light had: a number to know it by, for as long as it is in this frame's list.
		enum class LightId : std::uintptr_t
		{
		};

		/// What a walk started from (RootsOf).
		struct Starts
		{
			std::uint32_t roots = 0;   ///< each once
			std::uint32_t again = 0;   ///< entries of the engine's list that had come before
			std::uint32_t nested = 0;  ///< roots below another one: what they hand over is drawn every frame (known while the walk is recorded)
			float checkMs = 0.0f;      ///< the comparison (the caller's)
		};
		/// In how many frames a light's kept map was used, and in how many it was not, by reason.
		struct Shares
		{
			std::uint32_t kept = 0;
			std::array<std::uint32_t, static_cast<std::size_t>(Reason::kCount)> plain{};

			/// Of a menu's scene is none of them.
			[[nodiscard]] std::uint32_t All() const { return std::accumulate(plain.begin(), plain.end(), kept) - plain[static_cast<std::size_t>(Reason::kOtherScene)]; }
		};
		/// What the walk hands to a light with a kept map: what the map holds of it and what is drawn in every frame all the same.
		struct Objects
		{
			std::uint32_t casting = 0;  ///< in the map, with an image
			std::uint32_t idle = 0;     ///< still, and casting nothing
			std::uint32_t moving = 0;  ///< or just moved
			std::uint32_t never = 0;   ///< for one of Scene::Unkept's reasons
			std::uint32_t nested = 0;  ///< of these: below a root that hangs below another one
		};
		/// A light over the time since TakeTallies().
		struct Tally
		{
			std::string name;
			Shares shares;
			Starts starts;    ///< the last ones
			Objects objects;  ///< a moment ago
			std::uint32_t rounds = 0;
		};
		struct Light
		{
			User user{};                   ///< the caller's
			Cache cache;
			std::unique_ptr<KeptMap> kept;
			std::uint32_t walk = 0;        ///< the last scene walk of it
			std::uint32_t seen = 0;        ///< the last frame it was in the light list
			double seenAt = 0.0;
			std::uint32_t born = 0;        ///< counts lights: another one at the same address has another number
			bool unpainted = false;        ///< this frame's plan changes the kept map and its draws have not come yet
			Reason why = Reason::kCount;   ///< the game's way in its last walk, and why; else kCount
			Reason noMap = Reason::kCount; ///< why it could not be given a kept map in its last walk; else kCount
			Starts starts;                 ///< of its last walk
			Shares shares;                 ///< since TakeTallies()
			Objects objects;               ///< looked at once in a second while its kept map is in use; since TakeTallies() at the earliest
			double objectsAt = -1.0e9;
			std::map<std::string, std::uint32_t> named;  ///< those drawn for Scene::kNamed, and how many of each
			// the self-check
			double triedAt = 0.0;          ///< its last turn, however that ended
			std::vector<typename Scene::Raw> rawNow;
			std::uint32_t ofRecord = 0;    ///< the record the next two are about (LightCache::restarts)
			std::uint32_t passed = 0;
			std::vector<typename Scene::Raw> rawGood;

			/// Rounds its present record passed. Whatever ends a record ends what was found out about it.
			[[nodiscard]] std::uint32_t Rounds() const { return ofRecord == cache.restarts ? passed : 0; }
		};
		struct Stats
		{
			std::uint32_t wholeMaps = 0, parts = 0, copies = 0, joins = 0, stillDraws = 0, probeDraws = 0, keptFrames = 0, secondWalks = 0;
			std::uint32_t rounds = 0;
			std::uint32_t unexplained = 0;  ///< inconsistencies nothing explains
			std::uint32_t failures = 0;     ///< lights drawn the game's way because of them
			std::array<std::uint32_t, static_cast<std::size_t>(Void::kCount)> voided{};
			std::array<std::uint32_t, static_cast<std::size_t>(Reason::kCount)> plain{};
		};
		/// What a light's frame depends on, from the caller.
		struct Request
		{
			Key key;
			const Roots<Object>* roots = nullptr;  ///< RootsOf
			std::uint32_t mark = 0;
			bool mayKeep = true;     ///< a kept map may be begun
			bool preprocess = true;  ///< Scene::preprocess
		};
		/// The engine's call for a light's walk.
		struct Call
		{
			Standing standing;
			std::span<const Object> list;  ///< what the engine wrote down for the light and the frame
			Object sceneRoot{};
			std::uint32_t number = 0;      ///< the light's in this frame
			bool mayKeep = true;           ///< Request::mayKeep
		};
		enum class Walk : std::uint8_t
		{
			kDone,     ///< no other one (AfterWalk)
			kPlain,    ///< the engine's own
			kRecorded  ///< with Enter / Leave / Append
		};

		static constexpr std::uint32_t kMostMaps = 6;       ///< the four lights the game draws at a time, and two it drew a moment ago
		static constexpr double kForgetSeconds = 10.0;      ///< a light that is not drawn any more
		static constexpr std::uint32_t kProbesPerFrame = 64;
		static constexpr double kCheckSeconds = 30.0, kRetrySeconds = 2.0;
		static constexpr std::uint32_t kOddRounds = 3;

		Gpu gpu;
		std::function<void(bool a_error, const std::string&)> log;
		std::function<std::string(const User&)> nameOf;  ///< a light's name in a Tally

		// ---- a frame ---------------------------------------------------------------------------------------------------------------------------

		/// a_place: where the player is; a light that failed its check is given another chance when that changes. a_missedWrites: something in
		/// memory was rewritten in the frame before the last.
		void BeginFrame(double a_now, const void* a_place, bool a_missedWrites)
		{
			++frame;
			guests[1] = std::exchange(guests[0], {});
			now = a_now;
			if (a_place && a_place != place) {
				place = a_place;
				failed.clear();
				odd.clear();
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
						TakeTally(light, departed);
						it = lights.erase(it);
						continue;
					}
				}
				++it;
			}
			const auto gone = [this](LightId a_id) {  // or not looked at any more: Prepare does not come to it
				const auto* light = Find(a_id);
				return !light || light->walk + 2 < frame || IsRefusal(light->why);
			};
			if (check.phase != Phase::kIdle && check.phase != Phase::kReading && (gone(check.light) || Find(check.light)->cache.Now() != Cache::State::kKept))
				VoidRound(Void::kLightGone);
			// What was counted counts, whether the light is still there or not.
			std::optional<typename Gpu::Counts> counts;
			if (check.phase == Phase::kReading && gone(check.light) && gpu.ReadCount(Gpu::kRound, counts)) {
				if (counts && (counts->differ || counts->inSlice))
					Unexplained(check.light, std::format("{} texels of its kept map and {} of its map of a frame differed when it was last drawn", counts->differ, counts->inSlice));
				VoidRound(Void::kLightGone);
			}
			if (check.joinReading && gone(check.joinLight) && gpu.ReadCount(Gpu::kJoins, counts)) {
				check.joinReading = false;
				if (counts && counts->inSlice)
					Unexplained(check.joinLight, std::format("{} texels of its map of a frame lacked what its kept map held when it was last drawn", counts->inSlice));
			}
			Scene::NewFrame();
		}
		/// A light of this frame's list.
		Light& See(LightId a_id)
		{
			auto& light = lights[a_id];
			if (!light) {
				light = std::make_unique<Light>();
				light->born = ++births;
			}
			light->seen = frame;
			light->seenAt = now;
			return *light;
		}
		/// Another light at the same address: before the caller's part of it changes.
		void Renew(Light& a_light)
		{
			TakeTally(a_light, departed);
			a_light.named.clear();
			a_light.cache.Restart(now, frame, Reason::kNewLight);
			a_light.unpainted = false;
			a_light.born = ++births;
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

		/**
		 * @brief A light's walk (LightShadowCache::Collect). a_light: null if it is not in this frame's list.
		 *
		 * a_engine: ReadKey(Key&, bool& o_preprocess) fills the key in zeroed memory, false if the light cannot be read; Check(what) calls
		 * `what`, the comparison, and returns the milliseconds it took; Walk(recorded) is the engine's walk, from the light's number on.
		 */
		template <class Engine>
		void Collect(LightId a_id, Light* a_light, const Call& a_call, Engine&& a_engine)
		{
			const auto refuse = [&](Reason a_why) {
				Refuse(a_light, a_why);
				a_engine.Walk(false);
			};
			if (const Reason why = Refusal(a_call.standing); why != Reason::kCount)
				return refuse(why);
			Request request;
			if (!a_engine.ReadKey(request.key, request.preprocess))
				return refuse(Reason::kUnreadable);
			RootsOf<Object>(a_call.list, a_call.sceneRoot, [](Object a_object) { return Scene::Hidden(a_object); }, roots);
			request.roots = &roots;
			request.mark = a_call.number <= 0x1E ? 1u << a_call.number : 0u;  // as 14132CFD0 and 14132E140
			request.mayKeep = a_call.mayKeep;
			Walk walk = Walk::kPlain;
			const float ms = a_engine.Check([&] { walk = Prepare(a_id, *a_light, request); });
			a_light->starts.checkMs = ms;
			if (walk == Walk::kPlain)
				return a_engine.Walk(false);
			// Twice if the first walk found that more has to be drawn. What it handed over stays registered (nothing at the start of a walk takes
			// it back: 1412CC6A0 is empty, 1412D7200 and 140D51100 touch the culling process only).
			do
				a_engine.Walk(true);
			while (AfterWalk(a_id, *a_light) != Walk::kDone);
		}
		void Refuse(Light* a_light, Reason a_why)
		{
			if (a_light) {
				a_light->cache.Restart(now, frame, a_why);
				a_light->starts = {};
			}
			CountPlain(a_light, a_why);
		}
		/// The light, not another one that had its address, failed its check here.
		[[nodiscard]] bool Failed(LightId a_id, const Light& a_light) const
		{
			const auto it = failed.find(a_id);
			return it != failed.end() && it->second == a_light.born;
		}

		Walk Prepare(LightId a_id, Light& a_light, const Request& a_request)
		{
			auto& cache = a_light.cache;
			record = nullptr;
			handed.clear();
			if (Failed(a_id, a_light)) {
				Refuse(&a_light, Reason::kFailedCheck);
				return Walk::kPlain;
			}
			if (IsRefusal(cache.Why()))
				cache.Restart(now, frame, Reason::kResumed);
			if (std::exchange(a_light.unpainted, false))  // the kept map is not what the record says
				Restart(a_light, Reason::kNotDrawn);
			a_light.walk = frame;
			cache.record.scene.preprocess = a_request.preprocess;
			if (a_light.kept && !gpu.Fits(*a_light.kept)) {
				Restart(a_light, Reason::kMapSize);
				a_light.kept.reset();
				--made;
			}
			const bool turn = turnFrame != frame && a_request.mayKeep;
			a_light.noMap = turn && cache.Now() == Cache::State::kWatching ? GetMap(a_light) : Reason::kCount;
			const auto& plan = cache.Begin(a_request.key, *a_request.roots, frame, now, a_request.mark, turn && a_light.noMap == Reason::kCount);
			a_light.starts = { static_cast<std::uint32_t>(a_request.roots->each.size()), a_request.roots->again, cache.record.NestedRoots() };
			if (cache.Begins())
				turnFrame = frame;
			NameOdd(a_id, a_light);
			ReadCounts(a_id, a_light);
			CheckTurn(a_id, a_light);
			if (plan.walk != Cache::Walk::kPlain) {
				record = &cache.record;
				again = false;
				return Walk::kRecorded;
			}
			CountPlain(&a_light, WhyPlain(a_light));
			return Walk::kPlain;
		}

		// Around the engine's walk, if it is recorded.
		using Step = typename Rec::Step;
		Step Enter(Object a_object) { return record ? record->Enter(a_object) : Step{}; }
		void Leave(const Step& a_step)
		{
			if (record)
				record->Leave(a_step);
		}
		/// The walk hands a shape over. False: the engine must not get it. A shape it gets twice in a frame is registered while it is in the
		/// light's lists (1412C7220).
		bool Append(Object a_object)
		{
			if (again && std::binary_search(handed.begin(), handed.end(), a_object, std::less<Object>{}))
				return false;
			if (record && !record->Append(a_object))
				return false;
			if (!again)
				handed.push_back(a_object);
			return true;
		}
		/// After a recorded walk Prepare or this function asked for: whether there has to be another one (kRecorded), or not (kDone).
		Walk AfterWalk(LightId a_id, Light& a_light)
		{
			auto& cache = a_light.cache;
			const auto& plan = cache.ThisFrame();
			if (again) {
				if (record)
					cache.AfterSecondWalk();
				FinishWalks(a_light);
				return Walk::kDone;
			}
			const auto next = cache.AfterWalk();
			if (next == Cache::Next::kDone) {
				if (plan.kept)
					FinishWalks(a_light);
				else
					CountPlain(&a_light, WhyPlain(a_light));
				return Walk::kDone;
			}
			std::sort(handed.begin(), handed.end(), std::less<Object>{});
			again = true;
			Count([](Stats& s) { ++s.secondWalks; });
			if (next == Cache::Next::kWhole) {
				record = nullptr;
				if (check.light == a_id)
					VoidRound(Void::kLightGone);
				CountPlain(&a_light, cache.Why());
			}
			return Walk::kRecorded;
		}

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
			const bool nothing = cache.ThisFrame().paintAll && cache.record.Selected() && !draw.sent;
			typename Rec::Finish finish;
			cache.record.FinishDraws(finish);
			const bool drawing = check.light == draw.id && check.phase == Phase::kDrawing;
			if (drawing && (!finish.odd.empty() || finish.overlooked))
				Odd(draw.id, light, finish);  // whatever else happened in this frame
			if (drawing && !finish.changed.empty()) {
				lastVoid = finish.changed;
				VoidRound(Void::kObjectChanged);
			}
			if (draw.paints) {
				if (check.light == draw.id && check.phase != Phase::kReading)
					VoidRound(Void::kMapChanged);
				CountJoin(draw.id, light);
				if (nothing)
					Restart(light, Reason::kNothingCasts);
				return;
			}
			if (check.light != draw.id || !cache.ThisFrame().kept)
				return;
			AdvanceRound(light);
		}

		// ---- looking at it ---------------------------------------------------------------------------------------------------------------------

		struct Now
		{
			std::uint32_t lights = 0, still = 0, moving = 0, unmeasured = 0, nodes = 0, maps = 0;
			std::uint32_t checked = 0;  ///< of the lights: with a round passed by their present record
			std::array<std::uint32_t, kUnkeptCodes> unkept{};
			std::array<std::uint32_t, static_cast<std::size_t>(Reason::kCount)> plain{};

			/// All lights with a shadow map: those with a kept one (`lights`) and the others.
			[[nodiscard]] std::uint32_t All() const { return std::accumulate(plain.begin(), plain.end(), lights); }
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
				result.checked += light->Rounds() != 0;
				result.still += counts.still;
				result.moving += counts.moving;
				result.unmeasured += counts.unmeasured;
				result.nodes += counts.nodes;
				for (std::size_t i = 0; i < counts.unkept.size(); ++i)
					result.unkept[i] += counts.unkept[i];
			}
			for (std::size_t i = 0; i < result.plain.size(); ++i)
				result.plain[i] += std::max(guests[0][i], guests[1][i]);
			return result;
		}
		[[nodiscard]] const auto& Lights() const { return lights; }
		[[nodiscard]] bool AnyRecord() const
		{
			return std::any_of(lights.begin(), lights.end(), [](const auto& a_pair) { return a_pair.second->cache.Now() != Cache::State::kPlain; });
		}
		/// "in effect for 3 of 4 lights with a shadow map": the first thing anybody is told.
		[[nodiscard]] static std::string Effect(const Now& a_now) { return std::format("in effect for {} of {} lights with a shadow map", a_now.lights, a_now.All()); }
		/// The same over a while, whatever became of the lights since.
		[[nodiscard]] static std::string Effect(const std::vector<Tally>& a_tallies)
		{
			std::uint32_t kept = 0, all = 0;
			for (const auto& tally : a_tallies)
				if (const std::uint32_t frames = tally.shares.All())
					++all, kept += tally.shares.kept * 2 > frames;
			return std::format("in effect for {} of {} lights with a shadow map, in more than half of their frames", kept, all);
		}
		/// That a light has a kept map does not say that it is of much use: how much of what it reaches is in it.
		/// a_kept: it had one in the time that is told of.
		[[nodiscard]] static std::string Holds(const Objects& a_objects, bool a_kept)
		{
			if (!a_kept)
				return "no kept map";
			const std::uint32_t drawn = a_objects.moving + a_objects.never;
			return std::format("{} objects cast from the kept map ({} more cast nothing), {} drawn every frame ({} moving or just moved, {} nested_root){}", a_objects.casting, a_objects.idle, drawn,
				a_objects.moving, a_objects.nested, drawn > a_objects.casting ? ", MOST ARE DRAWN EVERY FRAME" : "");
		}
		/// In how many frames, with every reason and its share. A reason with more than half is said to be so: then the kept maps do not do here
		/// what they are for.
		[[nodiscard]] static std::string Effect(const Shares& a_shares)
		{
			const std::uint32_t all = a_shares.All();
			if (!all)
				return "no light";
			const auto share = [all](std::uint32_t a_count) { return 100.0 * a_count / all; };
			std::string text = std::format("in effect in {} of {} frames ({:.1f}%)", a_shares.kept, all, share(a_shares.kept));
			for (std::size_t i = 0; i < a_shares.plain.size(); ++i)
				if (const std::uint32_t count = a_shares.plain[i]; count && i != static_cast<std::size_t>(Reason::kOtherScene))
					text += std::format(", {} {} ({:.1f}%{})", kReasonNames[i], count, share(count), count * 2 > all ? ", MORE THAN HALF" : "");
			return text;
		}
		/// Every light that was walked since the last call, those that are gone as well.
		std::vector<Tally> TakeTallies()
		{
			auto tallies = std::exchange(departed, {});
			for (auto& [id, light] : lights)
				TakeTally(*light, tallies);
			return tallies;
		}
		[[nodiscard]] std::uint32_t Frame() const { return frame; }
		[[nodiscard]] double Time() const { return now; }
		/// The self-check in words, for the overlay and the log: never "no difference" while something is unexplained.
		[[nodiscard]] static std::string Verdict(const Stats& a_stats)
		{
			if (a_stats.unexplained)
				return std::format("{} INCONSISTENCIES NOTHING EXPLAINS ({} lights given up), {} rounds passed", a_stats.unexplained, a_stats.failures, a_stats.rounds);
			return a_stats.rounds ? std::format("{} rounds passed, no difference", a_stats.rounds) : std::string("no round finished yet");
		}
		/// What the self-check found, or why it is not running. a_notRunning: why nothing is kept at all, else empty.
		[[nodiscard]] static std::string Report(const Stats& a_stats, const Now& a_now, std::string_view a_notRunning, bool a_enabled)
		{
			if (!a_notRunning.empty())
				return std::format("not running ({})", a_notRunning);
			const std::string verdict = Verdict(a_stats);
			return !a_enabled ? "not running now (switched off); before that: " + verdict : !a_now.lights ? "not running now (no light has a kept map); before that: " + verdict : verdict;
		}
		Stats window, total;
		std::string lastUnexplained, lastVoid;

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
			LightId light{};
			std::uint32_t cursor = 0, tile = 0;
			std::uint32_t casting = 0;             ///< still objects with an image when the round began
			std::uint32_t ofRecord = 0;            ///< the light's record it is about (LightCache::restarts)
			bool begins = false, ends = false;
			bool awaited = false;                  ///< the last walk was asked for objects whose draws have not come
			double nextAt = 0.0;
			std::unique_ptr<KeptMap> map;
			// joins
			bool joinReading = false;
			LightId joinLight{};
			std::uint32_t joinTile = 0;
		};
		struct Draw
		{
			Light* light = nullptr;  ///< whose map the engine is drawing now
			LightId id{};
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
				++a_light->shares.plain[static_cast<std::size_t>(a_why)];
			} else {
				++guests[0][static_cast<std::size_t>(a_why)];
			}
		}
		static Reason WhyPlain(const Light& a_light)
		{
			const Reason why = a_light.cache.Why();
			return why == Reason::kWaitsTurn && a_light.noMap != Reason::kCount ? a_light.noMap : why;
		}
		void Restart(Light& a_light, Reason a_why)
		{
			if (a_light.cache.Now() != Cache::State::kPlain)
				a_light.cache.Restart(now, frame, a_why);
			a_light.unpainted = false;
		}
		void FinishWalks(Light& a_light)
		{
			const auto& plan = a_light.cache.ThisFrame();
			if (!plan.kept)
				return;
			Count([](Stats& s) { ++s.keptFrames; });
			++a_light.shares.kept;
			a_light.why = Reason::kCount;
			if (now - a_light.objectsAt >= 1.0)
				LookAtObjects(a_light);
			a_light.unpainted = plan.paintAll || !plan.clear.empty() || a_light.cache.record.Paints();
		}

		/// Right after a light's walk: the shapes it handed over may be looked at.
		void LookAtObjects(Light& a_light)
		{
			const auto counts = a_light.cache.record.Count();
			const std::uint32_t before = std::accumulate(a_light.named.begin(), a_light.named.end(), 0u, [](std::uint32_t a_sum, const auto& a_pair) { return a_sum + a_pair.second; });
			a_light.objectsAt = now;
			a_light.objects = { counts.casting, counts.still - counts.casting, counts.moving, std::accumulate(counts.unkept.begin(), counts.unkept.end(), 0u), counts.unkept[kNested] };
			if (counts.unkept[Scene::kNamed] == before)
				return;
			a_light.named.clear();
			for (const auto& shape : a_light.cache.record.Shapes())
				if (shape.kind != Rec::Kind::kDead && shape.always == Scene::kNamed && shape.passFrame == frame)
					++a_light.named[Scene::Describe(shape.object)];
		}
		void TakeTally(Light& a_light, std::vector<Tally>& o_tallies)
		{
			if (a_light.shares.All())
				o_tallies.push_back({ nameOf ? nameOf(a_light.user) : std::string(), a_light.shares, a_light.starts, a_light.objects, a_light.Rounds() });
			a_light.shares = {};
			a_light.objects = {};
			a_light.objectsAt = -1.0e9;
		}
		void FreeMap(Light& a_light)
		{
			if (a_light.kept)
				freeMaps.push_back(std::move(a_light.kept));
		}
		/// The light gets a map: a free one, a new one, or that of the light drawn longest ago. Else why not.
		Reason GetMap(Light& a_light)
		{
			if (a_light.kept)
				return Reason::kCount;
			made -= static_cast<std::uint32_t>(std::erase_if(freeMaps, [this](const auto& a_map) { return !gpu.Fits(*a_map); }));
			if (freeMaps.empty() && made >= kMostMaps) {
				Light* oldest = nullptr;
				for (auto& [id, other] : lights)
					if (other->kept && other->walk + 1 < frame && (!oldest || other->walk < oldest->walk))
						oldest = other.get();
				if (!oldest)
					return Reason::kNoFreeMap;
				Restart(*oldest, Reason::kMapTaken);
				if (gpu.Fits(*oldest->kept)) {
					FreeMap(*oldest);
				} else {
					oldest->kept.reset();
					--made;
				}
			}
			if (!freeMaps.empty()) {
				a_light.kept = std::move(freeMaps.back());
				freeMaps.pop_back();
			} else if ((a_light.kept = gpu.Make()) != nullptr) {
				++made;
				Log(false, std::format("Kept shadow map {} made: {}x{}", made, gpu.Width(), gpu.Height()));
			}
			return a_light.kept ? Reason::kCount : Reason::kNoMemory;
		}
		void Log(bool a_error, const std::string& a_text)
		{
			if (log)
				log(a_error, a_text);
		}

		// ---- the self-check --------------------------------------------------------------------------------------------------------------------

		static std::string Name(LightId a_id) { return std::format("{:X}", static_cast<std::uintptr_t>(a_id)); }

		void VoidRound(Void a_why)
		{
			if (check.phase == Phase::kIdle)
				return;
			check.phase = Phase::kIdle;
			check.nextAt = now + kRetrySeconds;
			Count([a_why](Stats& s) { ++s.voided[static_cast<std::size_t>(a_why)]; });
		}
		/// An inconsistency nothing explains.
		void Unexplained(LightId a_id, const std::string& a_what)
		{
			Count([](Stats& s) { ++s.unexplained; });
			lastUnexplained = a_what;
			Log(true, std::format("SELF-CHECK, light {}: {}, and nothing explains it", Name(a_id), a_what));
		}
		/// The light is drawn the game's way until the player is somewhere else.
		void GiveUp(LightId a_id, Light& a_light)
		{
			Count([](Stats& s) { ++s.failures; });
			Log(true, std::format("light {} is drawn the game's way until the player is somewhere else", Name(a_id)));
			failed[a_id] = a_light.born;
			odd.erase(a_id);
			Restart(a_light, Reason::kFailedCheck);
			FreeMap(a_light);
			if (check.light == a_id && check.phase != Phase::kIdle) {
				check.phase = Phase::kIdle;
				check.nextAt = now + kCheckSeconds;
			}
		}
		/// Objects of the kept map were not drawn as recorded. Their names are asked for when the scene has been compared again.
		void Odd(LightId a_id, Light& a_light, const typename Rec::Finish& a_finish)
		{
			Unexplained(a_id, std::format("the game did not draw {} objects as recorded, and came to {} nodes' children that it had passed by", a_finish.odd.size(), a_finish.overlooked));
			auto& state = odd[a_id];
			state.shapes = a_finish.odd;
			state.ofRecord = a_light.cache.restarts;
			state.last = ++state.rounds >= kOddRounds;
			check.phase = Phase::kIdle;
			check.nextAt = now + kRetrySeconds;
		}
		void NameOdd(LightId a_id, Light& a_light)
		{
			const auto it = odd.find(a_id);
			if (it == odd.end())
				return;
			if (auto shapes = std::exchange(it->second.shapes, {}); !shapes.empty()) {
				if (it->second.ofRecord == a_light.cache.restarts)
					List(a_light, shapes);
				else
					Log(true, "  (their record is gone)");
			}
			if (it->second.last)
				GiveUp(a_id, a_light);
		}
		/// The objects, with what changed in their memory since the last round that passed. With the record just compared.
		void List(Light& a_light, const std::vector<std::uint32_t>& a_shapes)
		{
			const auto& shapes = a_light.cache.record.Shapes();
			std::size_t listed = 0;
			for (const std::uint32_t index : a_shapes) {
				if (index >= shapes.size() || shapes[index].kind == Rec::Kind::kDead)
					continue;
				if (++listed > 8)
					break;
				const auto name = Scene::Describe(shapes[index].object);
				const bool known = a_light.Rounds() && index < a_light.rawGood.size() && index < a_light.rawNow.size();
				Log(true, std::format("  {}:{}", name, known ? Scene::DescribeRaw(a_light.rawGood[index], a_light.rawNow[index]) : std::string(" (first round of this record: nothing to compare with)")));
				if (listed == 1)
					lastUnexplained += ": " + name;
			}
			if (listed < a_shapes.size())
				Log(true, std::format("  and {} more", a_shapes.size() - std::min<std::size_t>(listed, 8)));
		}
		void Differs(LightId a_id, Light& a_light, const std::string& a_what, const std::vector<std::uint32_t>& a_shapes)
		{
			Unexplained(a_id, a_what);
			List(a_light, a_shapes);
			GiveUp(a_id, a_light);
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
					Count([](Stats& s) { ++s.voided[static_cast<std::size_t>(Void::kMapChanged)]; });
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
				check.ofRecord = cache.restarts;
				check.begins = true;
				check.awaited = false;
			}
			if (check.phase != Phase::kDrawing || check.light != a_id || !quiet)
				return;  // if its kept map changes, EndMap makes the round void
			if (check.awaited)
				return VoidRound(Void::kNotDrawn);
			check.awaited = true;
			auto& rec = cache.record;
			const std::uint32_t from = check.cursor;
			check.ends = !rec.SelectProbes(check.cursor, kProbesPerFrame);
			a_light.rawNow.resize(rec.Shapes().size());
			for (std::uint32_t i = from; i < check.cursor; ++i)
				if (rec.Shapes()[i].probeFrame == frame)
					a_light.rawNow[i] = Scene::ReadRaw(rec.Shapes()[i].object);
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
			if (!counts)
				return VoidRound(Void::kNoAnswer);
			if (counts->differ) {
				std::vector<std::uint32_t> there;
				a_light.cache.record.ForEachIn(counts->where, a_light.cache.Views(), a_light.cache.ViewsSerial(), [&there](std::uint32_t a_index) { there.push_back(a_index); });
				// Those whose memory changed since the last good check first.
				std::stable_partition(there.begin(), there.end(), [&a_light](std::uint32_t a_index) {
					return a_light.Rounds() && a_index < a_light.rawGood.size() && a_index < a_light.rawNow.size() && a_light.rawGood[a_index] != a_light.rawNow[a_index];
				});
				const auto& r = counts->where;
				Differs(a_id, a_light, std::format("{} texels of its kept map differ from the same objects drawn now, in {},{} - {},{}", counts->differ, r.x0, r.y0, r.x1, r.y1), there);
			} else if (counts->inSlice) {
				Differs(a_id, a_light, std::format("{} texels of its map of a frame differ from the kept map it was copied from", counts->inSlice), {});
			} else if (check.casting && !counts->drawn) {
				VoidRound(Void::kNothingDrawn);
			} else {
				check.phase = Phase::kIdle;
				check.nextAt = now + kCheckSeconds;
				Count([](Stats& s) { ++s.rounds; });
				odd.erase(a_id);
				if (check.ofRecord == a_light.cache.restarts) {  // else it was about a record that is gone
					a_light.passed = a_light.Rounds() + 1;
					a_light.ofRecord = a_light.cache.restarts;
					a_light.rawGood.swap(a_light.rawNow);
				}
			}
		}

		struct OddState
		{
			std::uint32_t rounds = 0;           ///< in a row
			std::vector<std::uint32_t> shapes;  ///< still to be named
			std::uint32_t ofRecord = 0;
			bool last = false;                  ///< once named, the light is given up
		};
		std::map<LightId, std::unique_ptr<Light>> lights;
		std::map<LightId, OddState> odd;  // apart from the lights: it outlives them
		std::unordered_map<LightId, std::uint32_t> failed;  // Light::born
		std::uint32_t births = 0;
		/// Lights this knows nothing of, by reason: in this frame and the last.
		std::array<std::array<std::uint32_t, static_cast<std::size_t>(Reason::kCount)>, 2> guests{};
		std::vector<Tally> departed;  ///< lights that are gone, until the next TakeTallies()
		Roots<Object> roots;          ///< of the light that is being walked
		std::vector<std::unique_ptr<KeptMap>> freeMaps;
		std::uint32_t frame = 0, turnFrame = 0, made = 0;
		double now = 0.0;
		const void* place = nullptr;
		bool sorting = false;
		// the walk
		Rec* record = nullptr;
		bool again = false;
		std::vector<Object> handed;
		Draw draw;
		Check check;
	};
}
