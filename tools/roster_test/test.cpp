// roster_test: who of a crowd is in the ray-traced scene, who has surface records, whom a frame's rays meet. The rules are the plugin's (SceneTable.h
// Admit / Most, CharacterNormalsLayout.h CapacityFor / ServeInOrder, Relevance.h); around them a small model of Characters::Update and of the memory.
// ROSTER_59D: the tree has 59d7e24cc's rules (GivesWay / FitsAgain, a whole table or none, no reflection rays): the same crowds, to show what they do.
#include "Features/RayTracing/CharacterNormalsLayout.h"
#include "Features/RayTracing/Relevance.h"
#include "Features/RayTracing/SceneTable.h"

#include <cfloat>
#include <cstdio>
#include <numeric>
#include <random>

namespace T = RayTracingSceneTable;
namespace
{
	int g_failures = 0;
	void Verdict(bool a_ok, const char* a_what)
	{
		g_failures += a_ok ? 0 : 1;
		std::printf("  %s  %s\n", a_ok ? "ok  " : "FAIL", a_what);
	}

	constexpr std::uint64_t kLimit = 640ull << 20;  // Backend::kSkinBudgetBytes
	struct Part
	{
		std::uint64_t bytes = 0, records = 0;
		bool held = false, refused = false, leaving = false;
	};
	struct Person
	{
		std::vector<Part> parts;
		float at = 0.0f;
		bool player = false, reachable = true, in = false;
		std::uint64_t need = 0;  // 59d7e24cc: what it held when it gave way
		int absent = 0;          // frames it is wholly out though somebody clearly behind it is in
		[[nodiscard]] bool Wholly() const { return std::all_of(parts.begin(), parts.end(), [](const Part& a) { return a.held && !a.leaving; }); }
		[[nodiscard]] bool Any() const { return std::any_of(parts.begin(), parts.end(), [](const Part& a) { return a.held && !a.leaving; }); }
	};
	struct Crowd
	{
		std::vector<Person> people;
		std::uint64_t used = 0, usedRecords = 0;
		std::uint64_t hidden = 0;  // another pool's end, which no need tells of (0: none): parts held at most
#if !defined(ROSTER_59D)
		T::Most most;
		bool refusedForRoom = false, refusedLast = false;
#endif

		Crowd(int a_count, std::uint64_t a_bytes, std::uint64_t a_records, unsigned a_seed)
		{
			std::mt19937 rng(a_seed);
			for (int p = 0; p < a_count; ++p) {
				Person person;
				person.player = p == 0;
				person.at = p == 0 ? 150.0f : 200.0f + 100.0f * static_cast<float>(p);
				const int count = 10 + static_cast<int>(rng() % 12);
				for (int k = 0; k < count; ++k)
					person.parts.push_back({ a_bytes / count, a_records / count });
				people.push_back(person);
			}
		}
		[[nodiscard]] bool Fits(const Part& a_part) const
		{
			std::size_t held = 0;
			if (hidden != 0)
				for (const auto& person : people)
					for (const auto& part : person.parts)
						held += part.held ? 1 : 0;
			return used + a_part.bytes <= kLimit && (hidden == 0 || held < hidden)
#if !defined(ROSTER_59D)
				&& usedRecords + a_part.records <= CharacterNormalsLayout::kMaxRecords
#endif
				;
		}
		void Take(Part& a_part)
		{
			a_part.held = true;
			a_part.refused = false;
			used += a_part.bytes;
			usedRecords += a_part.records;
		}
		void Frame()
		{
			int captures = 0;
#if defined(ROSTER_59D)
			std::vector<T::Place> places;
			for (const auto& person : people)
				places.push_back({ person.at, person.player, person.reachable, person.Any() });
			std::vector<std::uint32_t> order(people.size());
			std::iota(order.begin(), order.end(), 0u);
			std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return T::Before(places[a], places[b]); });
			for (const std::uint32_t p : order)
				for (auto& part : people[p].parts) {
					if (part.held || captures >= 6)
						continue;
					if (part.refused && !T::FitsAgain(kLimit - used, std::max(part.bytes, people[p].need)))
						continue;
					people[p].need = 0;
					++captures;
					if (Fits(part)) {
						Take(part);
						continue;
					}
					part.refused = true;
					if (const std::size_t other = T::GivesWay(places, p); other != SIZE_MAX) {
						people[other].need = 0;
						for (auto& theirs : people[other].parts)
							if (theirs.held) {
								theirs.leaving = theirs.refused = true;
								people[other].need += theirs.bytes;
							}
						places[other].holds = false;
					}
				}
#else
			std::vector<T::Place> places;
			bool leaving = false;
			std::size_t in = 0;
			for (const auto& person : people) {
				T::Room need;
				for (const auto& part : person.parts) {
					need.bytes += part.bytes;
					need.records += part.records;
				}
				places.push_back({ person.at, person.player, person.reachable, person.in, need });
				in += person.in ? 1 : 0;
			}
			most.Frame(refusedForRoom, refusedLast, in);
			std::vector<std::uint32_t> order;
			std::vector<std::uint8_t> admitted;
			T::Admit(places, { kLimit, CharacterNormalsLayout::kMaxRecords }, most.most, order, admitted);
			for (std::size_t p = 0; p < people.size(); ++p) {
				if (people[p].in && !admitted[p])
					for (auto& part : people[p].parts)
						part.leaving = part.held;
				people[p].in = admitted[p] != 0;
				for (const auto& part : people[p].parts)
					leaving = leaving || part.leaving;
			}
			refusedForRoom = refusedLast = false;
			std::uint32_t last = 0;
			for (const std::uint32_t p : order)
				last = people[p].in ? p : last;
			for (const std::uint32_t p : order)
				for (auto& part : people[p].parts) {
					if (!people[p].in || part.held || captures >= 6)
						continue;
					if (Fits(part)) {
						++captures;
						Take(part);
					} else if (!leaving && !refusedForRoom) {
						refusedForRoom = true;
						refusedLast = p == last;
					}
				}
#endif
			for (auto& person : people)  // EndFrame
				for (auto& part : person.parts)
					if (part.leaving) {
						used -= part.bytes;
						usedRecords -= part.records;
						part.held = part.leaving = false;
					}
			// Who is out though somebody clearly behind is in?
			for (auto& person : people) {
				bool behind = false;
				for (const auto& other : people)
					behind = behind || (other.Any() && !other.player && (person.player || (person.reachable && !other.reachable) ||
																			(person.reachable == other.reachable && person.at < other.at * 0.85f)));
				person.absent = !person.Any() && behind ? person.absent + 1 : 0;
			}
		}
		[[nodiscard]] int Absent() const
		{
			int worst = 0;
			for (const auto& person : people)
				worst = std::max(worst, person.absent);
			return worst;
		}
	};

	constexpr int kPatience = 90;  // frames: the ones that give way leave, six parts a frame come in

	void Order()
	{
		std::printf("who is in: people, memory each, and who stays out longest though somebody clearly behind is in\n");
		for (const int count : { 34, 45, 60 })
			for (const std::uint64_t mb : { 10ull, 15ull, 22ull }) {
				Crowd crowd(count, mb << 20, 78384, static_cast<unsigned>(count));
				int worst = 0, playerOut = 0;
				auto run = [&](int a_frames, auto&& a_move) {
					for (int f = 0; f < a_frames; ++f) {
						a_move(f);
						crowd.Frame();
						if (crowd.used > kLimit)
							Verdict(false, "past the memory");
						worst = std::max(worst, crowd.Absent());
						playerOut += f > 30 && !crowd.people[0].Wholly() ? 1 : 0;
					}
				};
				auto still = [](int) {};
				run(400, still);
				// The last one walks up to the player and stays.
				run(600, [&](int) { crowd.people.back().at = std::max(160.0f, crowd.people.back().at - 12.0f); });
				run(200, still);
				const bool walker = crowd.people.back().Wholly();
				// The camera goes to the other end of the crowd.
				run(600, [&](int) {
					for (std::size_t p = 1; p < crowd.people.size(); ++p) {
						const float target = 200.0f + 100.0f * static_cast<float>(crowd.people.size() - p);
						crowd.people[p].at += std::clamp(target - crowd.people[p].at, -12.0f, 12.0f);
					}
				});
				run(300, still);
				// Half of them behind the camera, then in front again.
				run(200, [&](int) { for (std::size_t p = 1; p < crowd.people.size(); ++p) crowd.people[p].reachable = p % 2 == 0; });
				run(300, [&](int) { for (auto& person : crowd.people) person.reachable = true; });
				int in = 0;
				for (const auto& person : crowd.people)
					in += person.Wholly() ? 1 : 0;
				std::printf("  %d people of %2llu MB: %2d in at the end; longest %d frames; the one who walked up is %s\n", count, static_cast<unsigned long long>(mb), in, worst,
					walker ? "in" : "OUT");
				Verdict(worst <= kPatience && walker, "nobody waits behind somebody clearly farther away");
				Verdict(playerOut == 0, "the player is always wholly in");
			}
	}

	void Still()
	{
		// Nobody moves (they breathe: a few units to and fro): nobody comes or goes.
		Crowd crowd(60, 15ull << 20, 78384, 7);
		std::mt19937 rng(3);
		for (int f = 0; f < 600; ++f)
			crowd.Frame();
		int changes = 0;
		std::vector<bool> was;
		for (const auto& person : crowd.people)
			was.push_back(person.Any());
		const auto home = crowd.people;
		for (int f = 0; f < 3000; ++f) {
			for (std::size_t p = 1; p < crowd.people.size(); ++p)
				crowd.people[p].at = home[p].at + static_cast<float>(rng() % 160) - 80.0f;
			crowd.Frame();
			for (std::size_t p = 0; p < crowd.people.size(); ++p) {
				changes += was[p] != crowd.people[p].Any() ? 1 : 0;
				was[p] = crowd.people[p].Any();
			}
		}
		std::printf("a crowd that sways by 80 units for 3000 frames: %d came or went\n", changes);
		Verdict(changes == 0, "two side by side do not take turns");
	}

	void OtherPool()
	{
#if !defined(ROSTER_59D)
		// Another pool ends (300 parts), which the needs do not tell of: the last in order goes without, not whoever asked last.
		Crowd crowd(45, 10ull << 20, 78384, 11);
		std::reverse(crowd.people.begin() + 1, crowd.people.end());  // asked in the order they are in the list otherwise
		for (std::size_t p = 1; p < crowd.people.size(); ++p)
			crowd.people[p].at = 200.0f + 100.0f * static_cast<float>(p);
		crowd.hidden = 300;
		for (int f = 0; f < 200; ++f)
			crowd.Frame();
		crowd.people.back().at = 180.0f;  // the farthest walks up
		int worst = 0;
		for (int f = 0; f < 400; ++f) {
			crowd.Frame();
			worst = std::max(worst, crowd.Absent());
		}
		std::printf("another pool ends at 300 parts: longest %d frames\n", worst);
		Verdict(crowd.people.back().Wholly() && crowd.people[0].Wholly(), "another pool's end: the near ones are in all the same");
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
#if defined(ROSTER_59D)
			const std::uint64_t count = std::bit_ceil(std::max<std::uint64_t>(triangles, CharacterNormalsLayout::kMinCapacity));
			const bool made = count <= CharacterNormalsLayout::kMaxRecords;
			with = made ? people : 0;
			player = made;
#else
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
#endif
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
#if defined(ROSTER_59D)
			// RayTracing::CharacterRelevance: with characters in reflections nobody is left out, without them the region (which has no reflection rays) decides.
			R::Region region;
			region.Build(in, 1.03, 64.0, 16.0);
			const bool banner = characters || region.Meets(behindLo, behindHi), person = banner, ahead = region.Meets(aheadLo, aheadHi);
#else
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
#endif
			std::printf("  Characters in Reflections %s: a banner behind the camera %s, a person %s\n", characters ? "on" : "off", banner ? "met" : "NOT met", person ? "met" : "not met");
			Verdict(banner, "a banner (the world's mask) is met by reflection rays, whatever Characters in Reflections says");
			Verdict(person == characters, "a person is met by them when characters are in reflections");
			Verdict(ahead, "what is in view is met");
		}
	}
}

int main()
{
	Order();
	Still();
	OtherPool();
	Records();
	Rays();
	std::printf(g_failures ? "%d FAILED\n" : "all passed\n", g_failures);
	return g_failures != 0;
}
