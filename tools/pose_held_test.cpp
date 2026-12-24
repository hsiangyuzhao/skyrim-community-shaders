// Offline check of src/Features/RayTracing/PoseHeld.h: a character part's skinned pose is reused only while the traced BLAS holds it, and a merged BLAS
// whose changed part list cannot be built yet is refit with its last list, never kept at an older pose. The rules are
// the plugin's; the producer (Characters::Update) and the skinning's record (Backend::RecordSkinning) around it are small models: no game, no device.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\pose_held_test.cpp && pose_held_test.exe
#include "Features/RayTracing/PoseHeld.h"

#include <cstdio>
#include <vector>

namespace
{
	int g_failures = 0;
	void Check(bool a_ok, const char* a_what)
	{
		if (!a_ok) {
			++g_failures;
			std::printf("FAIL %s\n", a_what);
		}
	}

	struct Group
	{
		std::vector<std::uint64_t> serials;
		std::vector<std::uint32_t> versions;
		bool built = false, seen = false;
		std::vector<int> bones;  // per member: the game's pose its vertices show
	};

	struct Part
	{
		std::uint64_t serial = 0;
		int bones = 0, matrices = 0;  // the game's pose now; the one the producer holds
		std::uint32_t poseFrame = 0;  // ... and the frame it was read in
		bool built = false, reuse = false, drawn = true;
		std::uint32_t skinnedFrame = 0;  // the pose frame of its skinned vertices
		int skinnedBones = 0;
		int skins = 0, unanswered = 0;   // skinnings recorded; recorded frames whose traced pose is not the one its draw names (no bound)
		int late = 0, absent = 0;        // recorded frames: traced at an older pose than the game shows; drawn and not traced
	};

	/// One character's merged parts. a_rule false: the producer before this rule (still = the matrices did not change).
	struct Character
	{
		explicit Character(bool a_rule, int a_parts) :
			rule(a_rule)
		{
			for (int i = 0; i < a_parts; ++i)
				parts.push_back(Part{ static_cast<std::uint64_t>(10 + i) });
			groups.resize(1);
		}

		bool rule;
		std::vector<Part> parts;
		std::vector<Group> groups;
		std::uint32_t frame = 0;

		void Update()
		{
			++frame;
			for (auto& part : parts) {
				part.reuse = false;
				if (rule && !(part.built && RayTracingRT::GroupsHoldPose(groups, part.serial, part.poseFrame))) {
					part.matrices = part.bones;
					part.poseFrame = frame;
				} else if (part.built && part.matrices == part.bones) {
					part.reuse = true;
				} else {
					part.matrices = part.bones;
					part.poseFrame = frame;
				}
			}
		}

		/// a_poolFull: a changed list cannot be built. fit: the last list is refit at this frame's pose; else the BLAS stays as it was (54z).
		bool fit = true;
		std::size_t gone = 0;  // parts of the last list that collapsed to a point
		void Record(bool a_poolFull = false)
		{
			std::vector<std::uint64_t> members;
			bool anySkinned = false;
			auto at = [&](std::uint64_t a_serial) -> Part& {
				for (auto& part : parts)
					if (part.serial == a_serial)
						return part;
				return parts[0];
			};
			for (auto& part : parts)
				if (part.drawn) {
					members.push_back(part.serial);
					if (!part.reuse) {
						part.skinnedFrame = part.poseFrame;
						part.skinnedBones = part.matrices;
						++part.skins;
						anySkinned = true;
					}
				}
			auto& group = groups[0];
			group.seen = true;
			const bool same = group.built && group.serials == members;
			const bool build = !same && !a_poolFull;
			if (!same && a_poolFull && fit && group.built) {
				std::vector<std::uint32_t> drawsOfList;
				const std::size_t drawn = RayTracingRT::PartsOfLastList(group.serials, [&](std::uint64_t a_serial) {
					for (std::uint32_t p = 0; p < parts.size(); ++p)
						if (parts[p].serial == a_serial && parts[p].drawn)
							return p;
					return RayTracingRT::kNoDraw;
				}, drawsOfList);
				Check(drawsOfList.size() == group.serials.size(), "the last list keeps its length (a refit)");
				gone = group.serials.size() - drawn;
				for (std::size_t g = 0; g < drawsOfList.size(); ++g) {
					const bool there = drawsOfList[g] != RayTracingRT::kNoDraw;
					group.versions[g * 3] = there ? parts[drawsOfList[g]].skinnedFrame : 0u;
					group.bones[g] = there ? parts[drawsOfList[g]].skinnedBones : -1;
				}
			}
			if (build || (same && anySkinned)) {
				group.serials = members;
				group.versions.clear();
				group.bones.clear();
				group.built = !members.empty();
				for (const auto serial : members) {
					group.versions.insert(group.versions.end(), { at(serial).skinnedFrame, 0u, 0u });
					group.bones.push_back(at(serial).skinnedBones);
				}
			}
			for (auto& part : parts) {
				if (!part.drawn)
					continue;
				const auto it = std::find(group.serials.begin(), group.serials.end(), part.serial);
				if (!group.built || it == group.serials.end()) {
					part.built = false;
					++part.absent;
					continue;
				}
				part.built = true;
				const auto g = static_cast<std::size_t>(it - group.serials.begin());
				part.unanswered += group.versions[g * RayTracingRT::kGroupVersionWords] != part.poseFrame ? 1 : 0;
				part.late += group.bones[g] != part.bones ? 1 : 0;
			}
		}

		void Run(int a_frames)
		{
			for (int i = 0; i < a_frames; ++i) {
				Update();
				Record();
			}
		}
		void Move()
		{
			for (auto& part : parts)
				++part.bones;
		}
	};
}

int main()
{
	// 1. The rule itself.
	{
		std::vector<Group> groups(2);
		groups[0] = { { 3, 7, 12 }, { 40, 1, 0, 41, 1, 0, 42, 1, 0 }, true, true };
		Check(RayTracingRT::GroupsHoldPose(groups, 7, 41), "a member's own pose is held");
		Check(!RayTracingRT::GroupsHoldPose(groups, 7, 42) && !RayTracingRT::GroupsHoldPose(groups, 12, 41), "another member's pose, a newer one: not held");
		Check(!RayTracingRT::GroupsHoldPose(groups, 8, 41) && !RayTracingRT::GroupsHoldPose(groups, 13, 42), "not a member: not held");
		groups[1] = { { 7 }, { 45, 1, 0 }, true, true };
		Check(!RayTracingRT::GroupsHoldPose(groups, 7, 45) && !RayTracingRT::GroupsHoldPose(groups, 7, 41), "in two traced groups with two poses: neither is held");
		groups[0].seen = false;
		Check(RayTracingRT::GroupsHoldPose(groups, 7, 45), "a group not drawn any more (kept for a while) does not count");
		groups[1].built = false;
		Check(!RayTracingRT::GroupsHoldPose(groups, 7, 45), "a group not built holds nothing");
		groups[1] = { { 7 }, {}, true, true };
		Check(!RayTracingRT::GroupsHoldPose(groups, 7, 0), "no version: not held");
	}
	// 2. Normal play: moving, then still for long. Not one skinning more than before the rule, never without an answer. One part keeps moving.
	{
		int skins[2]{};
		for (int rule = 0; rule < 2; ++rule) {
			Character c(rule != 0, 3);
			c.Run(2);
			for (int i = 0; i < 20; ++i) {
				c.Move();
				c.Run(1);
			}
			c.Run(500);
			for (int i = 0; i < 100; ++i) {
				++c.parts[1].bones;
				c.Run(1);
			}
			for (const auto& part : c.parts) {
				skins[rule] += part.skins;
				Check(part.unanswered == 0, "normal play: every frame has an answer");
			}
			Check(c.parts[0].skins == 21 && c.parts[1].skins == 121, "normal play: a part is skinned once built only when it moves");
		}
		std::printf("normal play: %d skinnings before the rule, %d with it\n", skins[0], skins[1]);
		Check(skins[0] == skins[1], "normal play: the rule adds no skinning");
	}
	// 3. The pose changes while nothing is recorded (a busy GPU, an early return, a loading screen: 1 - 30 frames), then stays still.
	for (const int lost : { 1, 2, 30 })
		for (int rule = 0; rule < 2; ++rule) {
			Character c(rule != 0, 3);
			c.Move();
			c.Run(5);
			const int before = c.parts[0].skins;
			c.Move();
			for (int i = 0; i < lost; ++i)
				c.Update();
			c.Run(1000);
			std::printf("%d updates not recorded, then 1000 still frames, %s: %d frames without an answer, %d skinnings\n", lost, rule ? "the rule" : "before it",
				c.parts[0].unanswered, c.parts[0].skins - before);
			Check(c.parts[0].unanswered == (rule ? 0 : 1000), "not recorded, then still: before the rule never an answer again, with it from the next recorded frame");
			Check(c.parts[0].skins - before == rule, "not recorded, then still: one skinning makes it up");
		}
	// 4. A walking character takes out a new part while the pool has no room for 1 - 30 frames.
	for (const int full : { 1, 3, 30 })
		for (int fit = 0; fit < 2; ++fit) {
			Character c(true, 4);
			c.fit = fit != 0;
			c.parts[3].drawn = false;
			c.Move();
			c.Run(5);
			c.parts[3].drawn = true;
			for (int i = 0; i < full; ++i) {
				c.Move();
				c.Update();
				c.Record(true);
			}
			const int absent = c.parts[3].absent;
			for (int i = 0; i < 100; ++i) {
				c.Move();
				c.Run(1);
			}
			int late = 0, old = 0;
			for (const auto& part : c.parts) {
				late = std::max(late, part.late);
				old += &part != &c.parts[3] ? part.absent : 0;
			}
			std::printf("no room for %2d frames, %s: traced at an older pose on %d frames; the new part not traced on %d, the others on %d\n", full,
				fit ? "the last list refit" : "the old BLAS kept  ", late, absent, old);
			Check(late == (fit ? 0 : full), "no room: before, the character stood still in its shadow; now never an older pose");
			Check(!fit || (absent == full && old == 0), "no room: the new part waits, the parts already in stay in");
			Check(c.parts[3].absent == absent, "room again: the new part is in at once");
		}
	// 5. As 4, but a part it had is gone and another came, and nothing moves: what stays is reused, the gone one collapses, nothing is skinned that need not be.
	{
		Character c(true, 4);
		c.parts[3].drawn = false;
		c.Run(5);
		const int before = c.parts[0].skins;
		c.parts[3].drawn = true;
		c.parts[1].drawn = false;
		for (int i = 0; i < 3; ++i) {
			c.Update();
			c.Record(true);
		}
		Check(c.gone == 1 && c.parts[3].absent == 3 && c.parts[0].absent == 0 && c.parts[2].absent == 0, "one gone, one new: the new one waits, the rest stays");
		c.Run(100);
		Check(c.parts[0].skins == before && c.parts[0].unanswered == 0 && c.parts[0].late == 0, "one gone, one new: the still parts are reused");
		Check(c.parts[3].skins == 4 && c.parts[3].absent == 3, "one gone, one new: skinned until it is in, then reused");
	}
	// 6. Random: parts come and go, the lists cannot be built now and then. Every frame every traced part shows this frame's pose.
	{
		std::uint32_t seed = 1;
		auto next = [&](std::uint32_t a_n) { return (seed = seed * 1664525u + 1013904223u) / 65536u % a_n; };
		long late[2]{}, frames = 0;
		for (int fit = 0; fit < 2; ++fit)
			for (int run = 0; run < 200; ++run) {
				Character c(true, 8);
				c.fit = fit != 0;
				for (int i = 0; i < 400; ++i, ++frames) {
					for (auto& part : c.parts) {
						part.bones += next(3) == 0 ? 1 : 0;
						if (next(20) == 0)
							part.drawn = !part.drawn;
					}
					c.Update();
					if (next(30) != 0)
						c.Record(next(3) == 0);
				}
				for (const auto& part : c.parts) {
					late[fit] += part.late;
					Check(!fit || part.unanswered == 0, "random: every traced part has an answer");
				}
			}
		std::printf("random, %ld frames: older poses traced %ld times with the old BLAS kept, %ld now\n", frames, late[0], late[1]);
		Check(late[0] > 0 && late[1] == 0, "random: an older pose is never traced");
	}
	std::printf(g_failures == 0 ? "pose_held_test: PASS\n" : "pose_held_test: %d FAILURES\n", g_failures);
	return g_failures == 0 ? 0 : 1;
}
