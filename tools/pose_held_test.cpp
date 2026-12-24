// (54z) Offline check of src/Features/RayTracing/PoseHeld.h: a character part's skinned pose is reused only while the traced BLAS holds it. The rule is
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
	};

	struct Part
	{
		std::uint64_t serial = 0;
		int bones = 0, matrices = 0;  // the game's pose now; the one the producer holds
		std::uint32_t poseFrame = 0;  // ... and the frame it was read in
		bool built = false, reuse = false, drawn = true;
		std::uint32_t skinnedFrame = 0;  // the pose frame of its skinned vertices
		int skins = 0, unanswered = 0;   // skinnings recorded; recorded frames whose traced pose is not the one its draw names (no bound)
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

		/// a_hold: a changed member list cannot be built now (the build budget): the old BLAS stays.
		void Record(bool a_hold = false)
		{
			std::vector<std::uint64_t> members;
			bool anySkinned = false;
			for (auto& part : parts)
				if (part.drawn) {
					members.push_back(part.serial);
					if (!part.reuse) {
						part.skinnedFrame = part.poseFrame;
						++part.skins;
						anySkinned = true;
					}
				}
			auto& group = groups[0];
			group.seen = true;
			const bool same = group.built && group.serials == members;
			if ((!same && !a_hold) || (same && anySkinned)) {
				group.serials = members;
				group.versions.clear();
				group.built = true;
				for (auto& part : parts)
					if (part.drawn) {
						group.versions.insert(group.versions.end(), { part.skinnedFrame, 0u, 0u });
						part.built = true;
					}
			}
			for (std::size_t g = 0; g < group.serials.size(); ++g)
				for (auto& part : parts)
					if (part.drawn && part.serial == group.serials[g])
						part.unanswered += group.versions[g * RayTracingRT::kGroupVersionWords] != part.poseFrame ? 1 : 0;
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
	// 4. The pose changes while a changed member list waits for its build (the old BLAS is held, at most 4 frames), then the list is the old one again.
	for (int rule = 0; rule < 2; ++rule) {
		Character c(rule != 0, 3);
		c.parts[2].drawn = false;
		c.Run(5);
		const int before = c.parts[0].skins;
		c.parts[2].drawn = true;  // a new part: the list changed
		c.Move();
		for (int i = 0; i < 3; ++i) {
			c.Update();
			c.Record(true);
		}
		c.parts[2].drawn = false;
		c.Run(1000);
		std::printf("held for 3 frames, then the old member list, %s: %d frames without an answer, %d skinnings\n", rule ? "the rule" : "before it", c.parts[0].unanswered,
			c.parts[0].skins - before);
		Check(rule ? c.parts[0].unanswered == 3 : c.parts[0].unanswered == 1003, "held, then the old list: an answer again once the hold is over");
		Check(c.parts[0].skins - before == (rule ? 4 : 1), "held, then the old list: skinned on the held frames and once after them, no more");
	}
	// 5. Held while nothing moved: the held BLAS has the pose. No skinning for the parts it holds; the new one is skinned until it is built in.
	{
		Character c(true, 3);
		c.parts[2].drawn = false;
		c.Run(5);
		const int before = c.parts[0].skins;
		c.parts[2].drawn = true;
		for (int i = 0; i < 3; ++i) {
			c.Update();
			c.Record(true);
		}
		Check(!c.parts[2].built && c.parts[2].skins == 3, "a new part: skinned every frame until its first build, as before");
		c.Run(100);
		Check(c.parts[0].skins == before && c.parts[0].unanswered == 0, "held without a move: reused, with an answer");
		Check(c.parts[2].skins == 4 && c.parts[2].unanswered == 0, "a new part: reused from its first build on");
	}
	std::printf(g_failures == 0 ? "pose_held_test: PASS\n" : "pose_held_test: %d FAILURES\n", g_failures);
	return g_failures == 0 ? 0 : 1;
}
