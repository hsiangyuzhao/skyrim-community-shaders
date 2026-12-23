#pragma once

#include <cstdint>

/**
 * @brief Rules deciding which shadow casters are left out of a shadow map. No engine types: tools/shadow_caster_cull_test.cpp compiles this file.
 */
namespace ShadowCasterCull
{
	/// Whose part a scene node is, from the references on its parents.
	enum class Owner : std::uint8_t
	{
		kCharacter,  ///< a node on the way to the root belongs to an actor
		kOther,      ///< the root was reached; there are references, none of them an actor
		kUnknown     ///< no reference anywhere, or the root was not reached
	};
	inline constexpr int kMaxParents = 64;  ///< more than any real chain: stops a loop

	/// a_reference(node): 0 no reference, 1 a reference that is not an actor, 2 an actor.
	template <class Node, class ParentFn, class ReferenceFn>
	[[nodiscard]] inline Owner FindOwner(const Node* a_node, ParentFn&& a_parent, ReferenceFn&& a_reference)
	{
		bool referenced = false;
		for (int i = 0; i < kMaxParents; ++i) {
			if (!a_node)
				return referenced ? Owner::kOther : Owner::kUnknown;
			const int reference = a_reference(a_node);
			if (reference == 2)
				return Owner::kCharacter;
			referenced = referenced || reference == 1;
			a_node = a_parent(a_node);
		}
		return Owner::kUnknown;
	}
}
