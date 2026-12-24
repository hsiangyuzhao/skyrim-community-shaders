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
}
