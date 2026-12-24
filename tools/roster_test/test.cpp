// roster_test: who of a crowd is in the ray-traced scene and how long somebody who changes takes to be whole in it, who has surface records, whom a frame's
// rays meet. The rules are the plugin's (SceneTable.h Admit / Intake / Estimate, CharacterNormalsLayout.h CapacityFor / ServeInOrder, Relevance.h); around
// them a small model of the frame as Characters::Update, RecordSkinning and EndFrame run it: who leaves is still there until the frame's end, six parts a
// frame are captured by rank, three merged BLASes and eight single ones a frame are built, a part never measured is guessed by its vertices.
//   test.exe [seeds]     people.txt: the parts (vertices, triangles, merged) of the 91 different people in 27 captures.
// ROSTER_21E: the tree has 21e7a0459's rules (Most, the second check at the capture, eight frames' wait, two seconds' grace): the same crowds, to show what
// they do.
#include "Features/RayTracing/CharacterNormalsLayout.h"
#include "Features/RayTracing/Relevance.h"
#include "Features/RayTracing/SceneTable.h"

#include <cfloat>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <numeric>
#include <random>
#include <sstream>
#include <string>

namespace T = RayTracingSceneTable;
namespace
{
	int g_failures = 0;
	void Verdict(bool a_ok, const std::string& a_what)
	{
		g_failures += a_ok ? 0 : 1;
		std::printf("  %s  %s\n", a_ok ? "ok  " : "FAIL", a_what.c_str());
	}

	constexpr std::uint64_t kBytes = 640ull << 20;  // Backend::kSkinBudgetBytes
	constexpr std::uint64_t kRecords = CharacterNormalsLayout::kMaxRecords;
	std::uint64_t g_cutouts = 4ull << 20;           // Backend::kAlphaUvBytes / 16, less the world's

	struct Size  // as Backend::CreateSkinShapeBody makes it: rest 36 B a vertex, skinned 16, index 12 B a triangle, record 32, BLAS 64 (d2\pre.cpp: 63.3 .. 66.1)
	{
		std::uint64_t own = 0, blas = 0, records = 0, cutouts = 0;
	};
	struct Part
	{
		std::uint32_t vertices = 0, triangles = 0;
		bool merged = true;
		int id = 0;
		bool drawn = true;      // the game draws it now
		bool held = false, leaving = false, built = false, measured = false;
		bool refused = false;
		[[nodiscard]] Size Takes() const
		{
			return { 52ull * vertices + 44ull * triangles, 64ull * triangles, triangles, merged ? 0u : triangles };
		}
	};
	struct Person
	{
		std::vector<Part> parts;
		float at = 0.0f;
		bool player = false, reachable = true, in = false, gone = false;
		std::vector<int> list;       // what its merged BLAS was built with
		std::uint64_t merged = 0;    // ... and takes (21e: 1.25 times its need, kept two seconds)
		std::uint64_t mergedMemory = 0;
		int unseen = 0, wait = 0, rank = 0;
		int absent = 0;              // frames nothing of it is in though somebody clearly behind it is
		int passedOver = 0;          // ... and it was not even let in
		[[nodiscard]] bool Whole() const
		{
			return std::all_of(parts.begin(), parts.end(), [&](const Part& a) {
				return !a.drawn || (a.held && !a.leaving && (a.merged ? std::find(list.begin(), list.end(), a.id) != list.end() : a.built));
			});
		}
		[[nodiscard]] bool Any() const { return std::any_of(parts.begin(), parts.end(), [](const Part& a) { return a.held && !a.leaving; }); }
	};
	using Look = std::vector<Part>;
	std::vector<Look> g_looks;
	int g_id = 0;
	Look Copy(const Look& a_look)
	{
		Look out = a_look;
		for (auto& part : out)
			part.id = ++g_id;
		return out;
	}

	struct Crowd
	{
		std::vector<Person> people;
		std::vector<std::uint32_t> order;
		double perVertex = 270.0;
		std::uint64_t peak = 0;
		int refusals = 0;
#if defined(ROSTER_21E)
		T::Most most;
		bool refusedForRoom = false;
		int refusedRank = 0;
#else
		T::Intake intake;
#endif
		[[nodiscard]] std::uint64_t Used() const
		{
			std::uint64_t used = 0;
			for (const auto& person : people) {
				for (const auto& part : person.parts)
					if (part.held)
#if defined(ROSTER_21E)
						used += part.Takes().own + (part.merged ? 0 : part.Takes().blas);
				used += person.merged;
#else
						used += part.Takes().own + part.Takes().blas;
#endif
			}
			return used;
		}
		[[nodiscard]] std::uint64_t Records() const
		{
			std::uint64_t used = 0;
			for (const auto& person : people)
				for (const auto& part : person.parts)
					used += part.held ? part.Takes().records : 0;
			return used;
		}
		/// The scan's part of Characters::NeedOf.
		[[nodiscard]] T::Room NeedOf(const Person& a_person) const
		{
			T::Room need;
#if defined(ROSTER_21E)
			need.bytes = a_person.mergedMemory;
#endif
			for (const auto& part : a_person.parts) {
				if (!part.drawn || part.leaving)
					continue;
				const auto takes = part.Takes();
#if defined(ROSTER_21E)
				need.bytes += part.measured ? takes.own + (part.merged ? 0 : takes.blas) : static_cast<std::uint64_t>(part.vertices * perVertex);
				need.records += part.measured ? takes.records : part.vertices * 3u / 2u;
#else
				need += part.measured ? T::Room{ takes.own + takes.blas, takes.records, takes.cutouts } : T::Estimate(part.vertices, perVertex);
#endif
			}
			return need;
		}
		void Frame()
		{
			// The game's changes: parts it does not draw any more go this frame.
			std::vector<T::Place> places;
			std::uint64_t vertices = 0, bytes = 0;
			for (auto& person : people) {
				for (auto& part : person.parts)
					if (part.held && !part.leaving) {
						vertices += part.vertices;
						bytes += part.Takes().own + part.Takes().blas;
					}
#if defined(ROSTER_21E)
				if (person.in && person.merged != 0)
					person.mergedMemory = person.merged;
#endif
				places.push_back({ person.at, person.player, person.reachable, person.in, NeedOf(person) });
			}
			if (vertices > 200000)
				perVertex = static_cast<double>(bytes) / static_cast<double>(vertices);
			std::vector<std::uint8_t> admitted;
#if defined(ROSTER_21E)
			std::size_t in = 0;
			int last = 0;
			for (const auto& person : people) {
				in += person.in ? 1 : 0;
				last = person.in ? std::max(last, person.rank) : last;
			}
			most.Frame(refusedForRoom, refusedRank >= last, in);  // (its test for somebody leaving read the lists EndFrame had emptied)
			T::Admit(places, { kBytes, kRecords }, most.most, order, admitted);
			refusedForRoom = false;
#else
			T::Admit(places, { kBytes, kRecords, g_cutouts }, order, admitted);
#endif
			for (std::size_t r = 0; r < order.size(); ++r)
				people[order[r]].rank = static_cast<int>(r);
			for (std::size_t p = 0; p < people.size(); ++p) {
				auto& person = people[p];
				const bool was = std::exchange(person.in, admitted[p] != 0 && !person.gone);
				for (auto& part : person.parts)
					part.leaving = part.leaving || (part.held && (!part.drawn || (was && !person.in) || person.gone));
			}
			// Captures, by rank.
			int captures = 0;
			for (const std::uint32_t p : order)
				for (auto& part : people[p].parts) {
					auto& person = people[p];
					if (!person.in || part.held || !part.drawn)
						continue;
					const auto takes = part.Takes();
#if defined(ROSTER_21E)
					const std::uint64_t need = takes.own + (part.merged ? 0 : takes.blas), used = Used(), records = Records();
					if (part.refused) {
						if (person.wait > 0 || need + used > kBytes || takes.records + records > kRecords)
							continue;
						part.refused = false;
					}
					if (captures >= 6)
						break;
					++captures;
					part.measured = true;
					if (used + need > kBytes || records + takes.records > kRecords) {
						part.refused = true;
						if (!refusedForRoom)
							refusedRank = person.rank;
						refusedForRoom = true;
						person.wait = 9;
						++refusals;
						continue;
					}
#else
					if (captures >= 6 || !intake.Takes(part.measured ? T::Room{ takes.own + takes.blas, takes.records, takes.cutouts } : T::Estimate(part.vertices, perVertex)))
						break;
					++captures;
					part.measured = true;
					intake.Took({ takes.own + takes.blas, takes.records, takes.cutouts });
#endif
					part.held = true;
					part.built = false;
				}
			// Builds, by rank: lists that changed.
			int single = 0, merged = 0;
			for (const std::uint32_t p : order) {
				auto& person = people[p];
				std::vector<int> list;
				std::uint64_t triangles = 0;
				for (auto& part : person.parts) {
					if (!part.held || (part.leaving && !part.drawn))
						continue;
					if (!part.merged) {
						if (!part.built && single < 8) {
							part.built = true;
							++single;
						}
						continue;
					}
					list.push_back(part.id);
					triangles += part.triangles;
				}
				person.unseen = list.empty() ? person.unseen + 1 : 0;
				if (!list.empty() && list != person.list && merged < 3) {
					++merged;
					person.list = list;
#if defined(ROSTER_21E)
					person.merged = std::max<std::uint64_t>(person.merged, static_cast<std::uint64_t>(80.0 * static_cast<double>(triangles)));
#endif
				}
				person.wait -= person.wait > 0 ? 1 : 0;
			}
			peak = std::max(peak, Used());
			// EndFrame.
			for (auto& person : people) {
				for (auto& part : person.parts)
					if (part.leaving)
						part.held = part.leaving = part.built = false;
				std::erase_if(person.parts, [](const Part& a) { return !a.drawn && !a.held; });
				if (std::none_of(person.parts.begin(), person.parts.end(), [](const Part& a) { return a.held && a.merged; })) {
					person.list.clear();
#if defined(ROSTER_21E)
					if (person.unseen > 120)
#endif
						person.merged = 0;
				}
			}
			std::erase_if(people, [](const Person& a) { return a.gone && a.parts.empty() && a.merged == 0; });
#if !defined(ROSTER_21E)
			intake.FrameEnds();
#endif
			// Who is out though somebody clearly behind is in?
			for (auto& person : people) {
				bool behind = false;
				for (const auto& other : people)
					behind = behind || (other.Any() && !other.player && (person.player || (person.reachable && !other.reachable) ||
																			(person.reachable == other.reachable && person.at < other.at * 0.85f)));
				person.absent = !person.Any() && behind && !person.gone ? person.absent + 1 : 0;
				person.passedOver = person.absent > 0 && !person.in ? person.passedOver + 1 : 0;
			}
		}
		void Frames(int a_count)
		{
			for (int f = 0; f < a_count; ++f)
				Frame();
		}
		/// The frames six captures each take for every part of whoever is in.
		[[nodiscard]] int Pace() const
		{
			std::size_t parts = 0;
			for (const auto& person : people)
				parts += person.in ? person.parts.size() : 0;
			return static_cast<int>(parts / 6 + 1);
		}
		[[nodiscard]] int In() const
		{
			return static_cast<int>(std::count_if(people.begin(), people.end(), [](const Person& a) { return a.Whole(); }));
		}
		[[nodiscard]] Person* At(float a_at)
		{
			for (auto& person : people)
				if (person.at == a_at && !person.gone)
					return &person;
			return nullptr;
		}
		/// Its 3D is another now: the old one leaves as somebody of its own.
		void NewLook(float a_at, const Look& a_look)
		{
			Person old = *At(a_at), now;
			now.at = a_at;
			now.player = old.player;
			now.parts = Copy(a_look);
			*At(a_at) = now;
			old.gone = true;
			old.player = false;
			old.at = FLT_MAX;
			for (auto& part : old.parts)
				part.drawn = false;
			people.push_back(old);
		}
		/// Its largest part is another now.
		void NewArmour(float a_at, const Part& a_part)
		{
			auto& parts = At(a_at)->parts;
			std::max_element(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return (a.drawn ? a.triangles : 0u) < (b.drawn ? b.triangles : 0u); })->drawn = false;
			parts.push_back(a_part);
			parts.back().id = ++g_id;
		}
		/// Frames until the one there is whole.
		int Wait(float a_at)
		{
			int frames = 0;
			do {
				Frame();
				++frames;
			} while (!At(a_at)->Whole() && frames < 3000);
			return frames;
		}
	};
	Crowd Make(int a_count, std::mt19937& a_rng, int a_times = 1)
	{
		Crowd crowd;
		for (int p = 0; p < a_count; ++p) {
			Person person;
			person.player = p == 0;
			person.at = p == 0 ? 150.0f : 200.0f + 100.0f * static_cast<float>(p);
			person.parts = Copy(g_looks[a_rng() % g_looks.size()]);
			for (auto& part : person.parts) {
				part.vertices *= a_times;
				part.triangles *= a_times;
			}
			crowd.people.push_back(person);
		}
		return crowd;
	}

	/// R-9: with the memory full, the player and the near ones take no longer to be whole after a change than each would alone in the scene.
	void AsIfAlone(int a_seeds)
	{
		std::printf("who changes is whole again no later than alone in the scene (%d random crowds each)\n", a_seeds);
		for (const int times : { 1, 2 })
			for (const int count : { 20, 45, 60, 100 }) {
				struct Row
				{
					const char* what;
					int worst = 0, over = 0, late = 0;
				} rows[] = { { "the player's armour" }, { "the player's new 3D" }, { "a near one's new 3D" }, { "a near one's armour" }, { "somebody comes near as another leaves" },
					{ "ten change armour at once: the player" }, { "all come at once (a door): the player" }, { "the player's new 3D as the camera turns" } };
				double in = 0.0;
				std::uint64_t peak = 0;
				for (int seed = 0; seed < a_seeds; ++seed) {
					std::mt19937 rng(static_cast<unsigned>(seed * 131 + count + times * 7));
					Crowd crowd = Make(count, rng, times);
					auto note = [&](Row& a_row, int a_frames, int a_alone) {
						a_row.worst = std::max(a_row.worst, a_frames);
						a_row.late = std::max(a_row.late, a_frames - a_alone);
						a_row.over += a_frames > a_alone ? 1 : 0;
					};
					auto alone = [&](float a_at, auto&& a_change) {
						Crowd one;
						one.people.push_back(*crowd.At(a_at));
						for (auto& part : one.people[0].parts)
							part = Part{ part.vertices, part.triangles, part.merged, part.id, part.drawn };
						one.people[0].list.clear();
						one.people[0].merged = one.people[0].mergedMemory = 0;
						one.people[0].in = false;
						one.people[0].wait = 0;
						one.Frames(60);
						a_change(one);
						return one.Wait(a_at);
					};
					auto look = [&] {
						Look out = g_looks[rng() % g_looks.size()];
						for (auto& part : out) {
							part.vertices *= times;
							part.triangles *= times;
						}
						return out;
					};
					{
						Crowd one;
						one.people.push_back(crowd.people[0]);
						const int a = one.Wait(150.0f);
						note(rows[6], crowd.Wait(150.0f), a);
					}
					crowd.Frames(700);
					in += crowd.In();
					for (int round = 0; round < 3; ++round) {
						const float nearOne = 200.0f + 100.0f * static_cast<float>(1 + rng() % 5);
						const auto event = [&](Row& a_row, float a_at, auto&& a_change) {
							const int a = alone(a_at, a_change);
							a_change(crowd);
							note(a_row, crowd.Wait(a_at), a);
							crowd.Frames(30 + static_cast<int>(rng() % 200));
						};
						const Look l1 = look(), l2 = look(), l3 = look();
						const Part p1 = l1[rng() % l1.size()], p2 = l2[rng() % l2.size()];
						event(rows[0], 150.0f, [&](Crowd& c) { c.NewArmour(150.0f, p1); });
						event(rows[1], 150.0f, [&](Crowd& c) { c.NewLook(150.0f, l1); });
						event(rows[2], nearOne, [&](Crowd& c) { c.NewLook(nearOne, l2); });
						event(rows[3], nearOne, [&](Crowd& c) { c.NewArmour(nearOne, p2); });
						// The one there walks off and is unloaded, somebody else stands there in the same frame.
						event(rows[4], nearOne, [&](Crowd& c) { c.NewLook(nearOne, l3); });
						{
							const int a = alone(150.0f, [&](Crowd& c) { c.NewArmour(150.0f, p2); });
							for (int k = 1; k < 10; ++k)
								crowd.NewArmour(200.0f + 100.0f * static_cast<float>(k), g_looks[rng() % g_looks.size()][0]);
							crowd.NewArmour(150.0f, p2);
							note(rows[5], crowd.Wait(150.0f), a);
							crowd.Frames(60);
						}
						{
							const int a = alone(150.0f, [&](Crowd& c) { c.NewLook(150.0f, l2); });
							const float end = 200.0f + 100.0f * static_cast<float>(count);
							for (auto& person : crowd.people)
								if (!person.player && !person.gone)
									person.at = end + 200.0f - person.at;
							crowd.NewLook(150.0f, l2);
							note(rows[7], crowd.Wait(150.0f), a);
							crowd.Frames(400);
						}
					}
					peak = std::max(peak, crowd.peak);
				}
				std::printf(" %d people%s: %.1f in, at most %.0f MB\n", count, times == 1 ? "" : " of twice the size", in / a_seeds, static_cast<double>(peak) / 1048576.0);
				for (const auto& row : rows)
					Verdict(row.over == 0, std::string(row.what) + ": at most " + std::to_string(row.worst) + " frames" +
							(row.over ? ", " + std::to_string(row.over) + " times later than alone, by up to " + std::to_string(row.late) : std::string()));
				Verdict(peak <= kBytes, "never more than the whole");
			}
	}

	void Order(int a_seeds)
	{
		std::printf("who is in: who stays out longest though somebody clearly behind is in\n");
		for (const int count : { 34, 45, 60, 100 }) {
			int worst = 0, passedOver = 0, late = 0, playerOut = 0, walkers = 0, leastIn = 1000;
			for (int seed = 0; seed < a_seeds; ++seed) {
				std::mt19937 rng(static_cast<unsigned>(seed * 977 + count));
				Crowd crowd = Make(count, rng);
				auto run = [&](int a_frames, auto&& a_move) {
					for (int f = 0; f < a_frames; ++f) {
						a_move();
						crowd.Frame();
						const int pace = crowd.Pace();
						for (const auto& person : crowd.people) {
							worst = std::max(worst, person.absent);
							passedOver = std::max(passedOver, person.passedOver);
							late += person.absent > pace ? 1 : 0;
						}
						playerOut += crowd.people[0].Whole() ? 0 : 1;
					}
				};
				auto still = [] {};
				crowd.Frames(700);
				leastIn = std::min(leastIn, crowd.In());
				// The last one walks up to the player and stays.
				run(900, [&] { crowd.people.back().at = std::max(160.0f, crowd.people.back().at - 12.0f); });
				run(100, still);
				walkers += crowd.people.back().Whole() ? 1 : 0;
				// The camera goes to the other end of the crowd.
				run(900, [&] {
					for (std::size_t p = 1; p < crowd.people.size(); ++p) {
						const float target = 200.0f + 100.0f * static_cast<float>(crowd.people.size() - p);
						crowd.people[p].at += std::clamp(target - crowd.people[p].at, -12.0f, 12.0f);
					}
				});
				// Half of them behind the camera, then in front again.
				run(200, [&] { for (std::size_t p = 1; p < crowd.people.size(); ++p) crowd.people[p].reachable = p % 2 == 0; });
				run(300, [&] { for (auto& person : crowd.people) person.reachable = true; });
			}
			std::printf(" %d people: at least %d in; let in and waiting for its captures: longest %d frames\n", count, leastIn, worst);
			Verdict(passedOver == 0, "nobody is passed over for somebody clearly farther away");
			Verdict(late == 0 && walkers == a_seeds, "nobody waits longer than the captures of all who are in take, and whoever walks up is in");
			Verdict(playerOut == 0, "the player, unchanged, is always wholly in");
		}
	}

	void Still(int a_seeds)
	{
		// Nobody moves (they breathe: a few units to and fro): nobody comes and goes again and again. Once each at most: one never measured may come in by a
		// guess that was low, and goes when it is measured; it is not guessed again.
		int came = 0, went = 0, turns = 0;
		for (int seed = 0; seed < a_seeds; ++seed) {
			std::mt19937 rng(static_cast<unsigned>(3 + seed));
			Crowd crowd = Make(70, rng);
			crowd.Frames(900);
			std::vector<bool> was;
			std::vector<float> home;
			std::vector<int> changes(crowd.people.size());
			for (const auto& person : crowd.people) {
				was.push_back(person.Any());
				home.push_back(person.at);
			}
			for (int f = 0; f < 1000; ++f) {
				for (std::size_t p = 1; p < crowd.people.size(); ++p)
					crowd.people[p].at = home[p] + static_cast<float>(rng() % 160) - 80.0f;
				crowd.Frame();
				for (std::size_t p = 0; p < crowd.people.size(); ++p) {
					changes[p] += was[p] != crowd.people[p].Any() ? 1 : 0;
					came += !was[p] && crowd.people[p].Any() ? 1 : 0;
					went += was[p] && !crowd.people[p].Any() ? 1 : 0;
					was[p] = crowd.people[p].Any();
				}
			}
			turns += static_cast<int>(std::count_if(changes.begin(), changes.end(), [](int a) { return a > 2; }));
		}
		std::printf("crowds that sway by 80 units for 1000 frames: %d came (a smaller one into what is left), %d went (a low guess, or somebody 15 %% nearer came), %d again and again\n", came, went, turns);
		Verdict(turns == 0, "two side by side do not take turns");
	}

	void Cutouts()
	{
#if !defined(ROSTER_21E)
		// The world leaves little of the cut-outs' buffer: the last in order go without, not whoever asked last.
		std::mt19937 rng(11);
		Crowd crowd = Make(45, rng);
		g_cutouts = 700000;
		crowd.Frames(700);
		crowd.people.back().at = 160.0f;  // the farthest walks up
		crowd.Frames(100);
		std::uint64_t used = 0;
		for (const auto& person : crowd.people)
			for (const auto& part : person.parts)
				used += part.held ? part.Takes().cutouts : 0;
		std::printf("room for %llu cut-out triangles: %d in, %llu taken\n", static_cast<unsigned long long>(g_cutouts), crowd.In(), static_cast<unsigned long long>(used));
		Verdict(crowd.people.back().Whole() && crowd.people[0].Whole() && used <= g_cutouts, "the cut-outs' buffer goes by the same order");
		g_cutouts = 4ull << 20;
#endif
	}

	void Records()
	{
		std::printf("surface records\n");
		// Frames of more and more triangles: does the player (rank 0) have records?
		for (const std::uint64_t triangles : { 1371680ull, 2097152ull, 2097153ull, 2665056ull, 4194302ull, 5000000ull }) {
			struct Job
			{
				std::uint32_t rank = 0, count = 0, base = 0;
				bool fits = true;
			};
			std::vector<Job> jobs;
			const std::uint32_t people = 40;
			for (std::uint32_t p = 0; p < people; ++p)
				jobs.push_back({ people - 1 - p, static_cast<std::uint32_t>(triangles / people) });
			jobs[0].count += static_cast<std::uint32_t>(triangles % people);
			std::uint32_t with = 0;
			bool player = false, orderly = true;
			const std::uint64_t capacity = CharacterNormalsLayout::CapacityFor(triangles);
			CharacterNormalsLayout::ServeInOrder(jobs, capacity);
			std::uint32_t lastServed = 0, firstNot = people;
			for (const auto& job : jobs) {
				with += job.fits ? 1 : 0;
				player = player || (job.rank == 0 && job.fits);
				(job.fits ? lastServed : firstNot) = job.fits ? std::max(lastServed, job.rank) : std::min(firstNot, job.rank);
				orderly = orderly && (!job.fits || job.base + static_cast<std::uint64_t>(job.count) <= capacity);
			}
			orderly = orderly && lastServed < firstNot;
			std::printf("  %llu triangles of 40 people: %u with records\n", static_cast<unsigned long long>(triangles), with);
			Verdict(player && orderly, "the first in order have their records");
			Verdict(triangles > CharacterNormalsLayout::kMaxRecords || with == people, "everybody has, as long as the largest buffer holds them");
		}
	}

	void Rays()
	{
		std::printf("whom reflection rays meet\n");
		namespace R = RayTracingRelevance;
		R::Inputs in;
		in.valid = true;
		// A camera at the origin looking along +y, 90 degrees wide.
		const float inv[16] = { 1, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 1 };
		std::copy_n(inv, 16, in.invViewProj);
		in.sun = true;
		in.toSun[1] = 1.0;
		in.sunLength = 10000.0;
		in.rect[0] = in.rect[1] = -8192.0;
		in.rect[2] = in.rect[3] = 8192.0;
		in.nearReach = 200.0;
		const double behindLo[3] = { -50, -3000, -50 }, behindHi[3] = { 50, -2900, 50 }, aheadLo[3] = { -50, 900, -50 }, aheadHi[3] = { 50, 1000, 50 };
		for (const bool characters : { false, true }) {
			in.masks = R::MasksOf({ true, false, true, true, characters, true });
			R::Region region;
			region.Build(in, 1.03, 64.0, 16.0);
			const bool banner = region.Meets(behindLo, behindHi, T::MaskOf(T::Class::Skin)), person = region.Meets(behindLo, behindHi, T::MaskOf(T::Class::Body, true)),
					   ahead = region.Meets(aheadLo, aheadHi, T::MaskOf(T::Class::Body, true));
			auto none = in;
			none.masks = R::MasksOf({ true, false, true, false, characters, true });
			R::Region without;
			without.Build(none, 1.03, 64.0, 16.0);
			Verdict(!without.Meets(behindLo, behindHi, T::MaskOf(T::Class::Skin)), "no reflections: a banner behind the camera is met by no ray");
			Verdict(!region.Meets(behindLo, behindHi, T::Mask::kWorld, R::Rays::Reflection), "a plant leaves the reflection rays out");
			std::printf("  Characters in Reflections %s: a banner behind the camera %s, a person %s\n", characters ? "on" : "off", banner ? "met" : "NOT met", person ? "met" : "not met");
			Verdict(banner, "a banner (the world's mask) is met by reflection rays, whatever Characters in Reflections says");
			Verdict(person == characters, "a person is met by them when characters are in reflections");
			Verdict(ahead, "what is in view is met");
		}
	}
}

int main(int argc, char** argv)
{
	const int seeds = argc > 2 ? std::atoi(argv[2]) : 20;
	std::ifstream in(argc > 1 ? argv[1] : "people.txt");
	std::string line;
	while (std::getline(in, line)) {
		std::istringstream s(line);
		int count = 0, merged = 0;
		s >> count;
		Look look(static_cast<std::size_t>(count));
		for (auto& part : look) {
			s >> part.vertices >> part.triangles >> merged;
			part.merged = merged != 0;
		}
		g_looks.push_back(look);
	}
	Verdict(g_looks.size() > 50, "people.txt read");
	if (g_looks.empty())
		return 1;
	AsIfAlone(seeds);
	Order(std::max(seeds / 4, 2));
	Still(std::max(seeds / 10, 2));
	Cutouts();
	Records();
	Rays();
	std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
	return g_failures != 0;
}
