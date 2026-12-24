#pragma once
// What the game draws of a 3D (engine side): switch nodes. Read by the scene's, the characters' and the snapshot's walks.

namespace RayTracingSceneWalk
{
	/// The child of a NiSwitchNode the game draws; -1 = draw all (not a switch node / unknown).
	inline std::int32_t ActiveSwitchChild(const RE::NiNode* a_node)
	{
		if (!netimmerse_cast<const RE::NiSwitchNode*>(a_node))
			return -1;
		// NiSwitchNode::index (0x12C SE/AE, 0x154 VR): CommonLib's member offset is not valid in the multi-runtime build.
		return REL::RelocateMember<std::int32_t>(a_node, 0x12C, 0x154);
	}

	/// The game shows it: active at every switch node above it (up to a_root when given).
	inline bool ShownBySwitches(const RE::NiAVObject* a_object, const RE::NiAVObject* a_root = nullptr)
	{
		int depth = 0;
		for (const RE::NiAVObject* child = a_object; child && child != a_root && child->parent && depth < 64; child = child->parent, ++depth) {
			const std::int32_t active = ActiveSwitchChild(child->parent);
			if (active < 0)
				continue;
			const auto& children = child->parent->GetChildren();
			if (active >= children.capacity() || children[static_cast<std::uint16_t>(active)].get() != child)
				return false;
		}
		return true;
	}
}
