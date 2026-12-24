#pragma once
// (54z) Which pose of a character part a merged BLAS holds (pure, header only: Backend::SkinPoseHeld uses it; tools\pose_held_test.cpp checks it).
//
// A pose is named by the producer's frame its bones were read in (SkinDraw::poseFrame). A merged BLAS (Backend::SkinGroup) lists its members' serials in
// ascending order and, per member, three words of which the first is the pose frame its vertices had when the BLAS last read them.

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace RayTracingRT
{
	inline constexpr std::size_t kGroupVersionWords = 3;  // (pose frame, morph frame, rest version) per member

	/// Whether the merged BLASes that trace the part a_serial hold its pose a_pose: at least one lists it, and every one that does holds that pose (a
	/// part changing between its character's two groups is in both until the old one is rebuilt). Groups not built, or without a draw when the skinning was
	/// last recorded (kept for a while without an instance), trace nothing.
	template <class Groups>
	bool GroupsHoldPose(const Groups& a_groups, std::uint64_t a_serial, std::uint32_t a_pose)
	{
		bool held = false;
		for (const auto& group : a_groups) {
			if (!group.built || !group.seen)
				continue;
			const auto it = std::lower_bound(group.serials.begin(), group.serials.end(), a_serial);
			if (it == group.serials.end() || *it != a_serial)
				continue;
			const std::size_t word = static_cast<std::size_t>(it - group.serials.begin()) * kGroupVersionWords;
			if (word >= group.versions.size() || group.versions[word] != a_pose)
				return false;
			held = true;
		}
		return held;
	}

	/// Not drawn now (PartsOfLastList).
	inline constexpr std::uint32_t kNoDraw = UINT32_MAX;

	/// A changed part list that cannot be built this frame (the build budget, the pool, the driver): the BLAS there is stays, refit at this frame's pose, so
	/// its list stays the one it was built with. For every part of that list, in order, the draw a_find gives (kNoDraw: gone, it collapses to a point);
	/// how many are still drawn (0: nothing left to trace). The new parts are not traced until the list is built.
	template <class Serials, class Find, class Out>
	std::size_t PartsOfLastList(const Serials& a_serials, Find&& a_find, Out& o_draws)
	{
		std::size_t drawn = 0;
		for (const auto serial : a_serials) {
			const std::uint32_t draw = a_find(serial);
			o_draws.push_back(draw);
			drawn += draw != kNoDraw ? 1 : 0;
		}
		return drawn;
	}
}

