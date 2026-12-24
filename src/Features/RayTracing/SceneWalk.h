#pragma once
// Whether the game draws a shape (engine side; the rule is SceneTable.h NotDrawn), found from above and from below.
// Walk, from above: the one walk over a 3D, the scene's and the characters' (and what the snapshot reads of switch nodes). It meets every geometry under the
// root: what is under a hidden node, a camera-facing node or the undrawn child of a switch node is met too, with that said. Whether a shape goes into
// the ray-traced scene is the scene table's (SceneTable.h); the walk leaves nothing out.
// Drawn, from below: the same answer for a shape met before, on every later frame.

#include <cstddef>
#include <vector>

#include <xmmintrin.h>

#include "SceneTable.h"

namespace RayTracingSceneWalk
{
	/// A NiSwitchNode? Asked of every node above every shape on every frame: remembered per class.
	inline bool IsSwitchNode(const RE::NiNode* a_node)
	{
		struct Known
		{
			const RE::NiRTTI* rtti = nullptr;
			bool is = false;
		};
		static thread_local Known known[16];
		const auto* rtti = a_node->GetRTTI();
		auto& entry = known[(reinterpret_cast<std::uintptr_t>(rtti) >> 4) & 15];
		if (entry.rtti != rtti)
			entry = { rtti, netimmerse_cast<const RE::NiSwitchNode*>(a_node) != nullptr };
		return entry.is;
	}

	/// The child of a NiSwitchNode the game draws; -1 = draw all (not a switch node / unknown).
	inline std::int32_t ActiveSwitchChild(const RE::NiNode* a_node)
	{
		if (!IsSwitchNode(a_node))
			return -1;
		// NiSwitchNode::index (0x12C SE/AE, 0x154 VR): CommonLib's member offset is not valid in the multi-runtime build.
		return REL::RelocateMember<std::int32_t>(a_node, 0x12C, 0x154);
	}

	/// a_parent does not draw this child of it now.
	inline bool OffAt(const RE::NiNode* a_parent, const RE::NiAVObject* a_child)
	{
		const std::int32_t active = ActiveSwitchChild(a_parent);
		if (active < 0)
			return false;
		const auto& children = a_parent->GetChildren();
		return active >= children.capacity() || children[static_cast<std::uint16_t>(active)].get() != a_child;
	}

	/**
	 * @brief Why the game does not draw an object now (None: it does), from below: itself and everything above it up to a_root, under which it hangs or it
	 * is hidden. a_shownRoot: as Walk. One of these serves one pass over many shapes: siblings share what is above them.
	 */
	class Drawn
	{
	public:
		[[nodiscard]] RayTracingSceneTable::Why Ask(const RE::NiAVObject* a_object, const RE::NiAVObject* a_root, bool a_shownRoot = false)
		{
			const auto hidden = [&](const RE::NiAVObject* a_at) { return a_at->GetFlags().any(RE::NiAVObject::Flag::kHidden) && !(a_shownRoot && a_at == a_root); };
			if (a_object == a_root)
				return RayTracingSceneTable::NotDrawn(hidden(a_object), false);
			const RE::NiNode* parent = a_object->parent;
			if (!parent)
				return RayTracingSceneTable::NotDrawn(true, false);
			if (parent != above_ || a_root != root_ || a_shownRoot != shownRoot_) {
				above_ = parent;
				root_ = a_root;
				shownRoot_ = a_shownRoot;
				hidden_ = inactive_ = false;
				for (const RE::NiAVObject* at = parent;; at = at->parent) {
					hidden_ = hidden_ || hidden(at);
					if (at == a_root)
						break;
					if (!at->parent) {
						hidden_ = true;  // taken off its reference's 3D
						break;
					}
					inactive_ = inactive_ || OffAt(at->parent, at);
				}
			}
			return RayTracingSceneTable::NotDrawn(hidden_ || hidden(a_object), inactive_ || OffAt(parent, a_object));
		}

	private:
		const RE::NiAVObject *above_ = nullptr, *root_ = nullptr;
		bool shownRoot_ = false, hidden_ = false, inactive_ = false;
	};

	/// Asks for a_count objects in order: a_at(i) gives { object, root }, a_visit(i, why). What is read of an object and of its parent is fetched ahead: the
	/// time goes into waiting for memory (4,500 shapes: about 0.09 ms so, twice that without).
	template <class At, class Visit>
	void AskDrawn(std::size_t a_count, At&& a_at, Visit&& a_visit)
	{
		const auto fetch = [](const RE::NiAVObject* a_object) {
			const char* at = reinterpret_cast<const char*>(a_object);
			_mm_prefetch(at + 0x30, _MM_HINT_T0);  // the parent (offsets of SE; a hint alone, never a read)
			_mm_prefetch(at + 0xF4, _MM_HINT_T0);  // the flags
		};
		constexpr std::size_t kObject = 16, kParent = 8;
		Drawn drawn;
		for (std::size_t i = 0; i < a_count; ++i) {
			if (i + kObject < a_count)
				fetch(a_at(i + kObject).first);
			if (i + kParent < a_count)
				if (const RE::NiAVObject* parent = a_at(i + kParent).first->parent)
					fetch(parent);
			const auto [object, root] = a_at(i);
			a_visit(i, drawn.Ask(object, root));
		}
	}

	/// A geometry as the walk met it.
	struct Met
	{
		RE::BSGeometry* geometry = nullptr;
		RE::NiAVObject* hiddenBy = nullptr;  // the topmost hidden node above it (or itself); null: not hidden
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
