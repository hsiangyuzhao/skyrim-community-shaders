// As much of the engine's scene graph as SceneWalk.h reads: nodes with a hidden bit, switch nodes, camera-facing nodes, shapes.
#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace RE
{
	struct NiNode;
	struct BSGeometry;
	struct NiRTTI
	{
		int kind;
	};
	struct NiAVObject
	{
		enum class Flag
		{
			kHidden = 1
		};
		struct Flags
		{
			unsigned value;
			bool any(Flag a_flag) const { return (value & static_cast<unsigned>(a_flag)) != 0; }
		};
		unsigned flags = 0;
		NiNode* parent = nullptr;
		Flags GetFlags() const { return { flags }; }
		virtual NiNode* AsNode() { return nullptr; }
		virtual BSGeometry* AsGeometry() { return nullptr; }
		virtual const NiRTTI* GetRTTI() const = 0;
		virtual ~NiAVObject() = default;
	};
	struct Child
	{
		NiAVObject* object;
		NiAVObject* get() const { return object; }
		explicit operator bool() const { return object != nullptr; }
	};
	struct Children : std::vector<Child>
	{
		std::int32_t capacity() const { return static_cast<std::int32_t>(size()); }
	};
	struct NiNode : NiAVObject
	{
		Children children;
		Children& GetChildren() { return children; }
		const Children& GetChildren() const { return children; }
		NiNode* AsNode() override { return this; }
		const NiRTTI* GetRTTI() const override
		{
			static const NiRTTI rtti{ 0 };
			return &rtti;
		}
		void Attach(NiAVObject* a_object)
		{
			children.push_back({ a_object });
			a_object->parent = this;
		}
		static void Detach(NiAVObject* a_object)
		{
			if (!a_object->parent)
				return;
			for (auto& child : a_object->parent->children)
				if (child.object == a_object)
					child.object = nullptr;  // the engine leaves a hole
			a_object->parent = nullptr;
		}
	};
	struct NiSwitchNode : NiNode
	{
		std::int32_t index = 0;
		const NiRTTI* GetRTTI() const override
		{
			static const NiRTTI rtti{ 1 };
			return &rtti;
		}
	};
	struct NiBillboardNode : NiNode
	{
		const NiRTTI* GetRTTI() const override
		{
			static const NiRTTI rtti{ 2 };
			return &rtti;
		}
	};
#if defined(SHAPE_IS_PLACED)
	struct BSGeometry : NiAVObject, Placed
#else
	struct BSGeometry : NiAVObject
#endif
	{
		BSGeometry* AsGeometry() override { return this; }
		const NiRTTI* GetRTTI() const override
		{
			static const NiRTTI rtti{ 3 };
			return &rtti;
		}
	};
}
template <class To, class From>
To netimmerse_cast(From* a_object)
{
	return dynamic_cast<To>(a_object);
}
namespace REL
{
	template <class T>
	T RelocateMember(const RE::NiNode* a_node, std::ptrdiff_t, std::ptrdiff_t)
	{
		return static_cast<const RE::NiSwitchNode*>(a_node)->index;
	}
}
