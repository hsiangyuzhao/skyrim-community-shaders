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

	/// The BLAS pool has no room for a character's grown merged BLAS this frame: the parts [a_first, a_last) its present memory takes, built there now, all at
	/// this frame's pose. Reordered: the parts the BLAS holds already (a_held) before the new ones; the last ones go until a_fits(a_first, end). The rest is
	/// not traced this frame (its reason: being built).
	template <class It, class Held, class Fits>
	It PartsThatFit(It a_first, It a_last, Held&& a_held, Fits&& a_fits)
	{
		std::stable_partition(a_first, a_last, a_held);
		while (a_last != a_first && !a_fits(a_first, a_last))
			--a_last;
		return a_last;
	}
}
