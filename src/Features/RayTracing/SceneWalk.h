#pragma once
// The one walk over a 3D (engine side): the scene's, the characters' and what the snapshot reads of switch nodes. It meets every geometry under the
// root: what is under a hidden node, a camera-facing node or the undrawn child of a switch node is met too, with that said. Whether a shape goes into
// the ray-traced scene is the scene table's (SceneTable.h); the walk leaves nothing out.

#include <vector>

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

	/// A geometry as the walk met it.
	struct Met
	{
		RE::BSGeometry* geometry = nullptr;
		RE::NiAVObject* hiddenBy = nullptr;  // the topmost hidden node above it (or itself); null: not hidden
		bool switched = false;               // under a switch node
		bool inactive = false;               // under the child a switch node does not draw now
		bool billboard = false;              // under a camera-facing node
	};

	/// Calls a_visit(const Met&) for every geometry under a_root, children in order; false from it ends the walk (and Walk returns false).
	/// a_shownRoot: a_root counts as shown whatever its flag (the player's third-person 3D in first person).
	template <class Visit>
	bool Walk(RE::NiAVObject* a_root, bool a_shownRoot, Visit&& a_visit)
	{
		struct Item
		{
			RE::NiAVObject* object;
			Met above;
		};
		static thread_local std::vector<std::vector<Item>> pool;  // one stack per nested walk of this thread, kept
		static thread_local std::size_t nested = 0;
		if (pool.size() <= nested)
			pool.emplace_back();
		struct Nest
		{
			Nest() { ++nested; }
			~Nest() { --nested; }
		};
		const std::size_t level = nested;
		const Nest nest;
		pool[level].clear();
		if (a_root)
			pool[level].push_back({ a_root, {} });
		while (!pool[level].empty()) {
			Item item = pool[level].back();
			pool[level].pop_back();
			Met& met = item.above;
			if (!met.hiddenBy && item.object->GetFlags().any(RE::NiAVObject::Flag::kHidden) && !(a_shownRoot && item.object == a_root))
				met.hiddenBy = item.object;
			if (auto* node = item.object->AsNode()) {
				met.billboard = met.billboard || netimmerse_cast<RE::NiBillboardNode*>(node);
				const std::int32_t active = ActiveSwitchChild(node);
				met.switched = met.switched || active >= 0;
				const std::size_t first = pool[level].size();
				std::int32_t index = 0;
				for (auto& child : node->GetChildren()) {
					Met below = met;
					below.inactive = met.inactive || (active >= 0 && index != active);
					++index;
					if (child)
						pool[level].push_back({ child.get(), below });
				}
				std::reverse(pool[level].begin() + static_cast<std::ptrdiff_t>(first), pool[level].end());
				continue;
			}
			met.geometry = item.object->AsGeometry();
			if (met.geometry && !a_visit(static_cast<const Met&>(met)))
				return false;
		}
		return true;
	}
}
