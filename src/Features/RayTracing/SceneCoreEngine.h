#pragma once

#include "SceneCore.h"

/**
 * @brief (S1.1a) Plugin side of the SceneCore seam: engine values as SceneCore facts (Scene.cpp, Characters.cpp). Not compiled into
 * tools\screplay (its snapshot reader builds the same facts from a scene snapshot).
 */
namespace RayTracingSceneCore
{
	inline Xform ToXform(const RE::NiTransform& a_t)
	{
		Xform x;
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				x.rotate[r][c] = a_t.rotate.entry[r][c];
		x.translate[0] = a_t.translate.x;
		x.translate[1] = a_t.translate.y;
		x.translate[2] = a_t.translate.z;
		x.scale = a_t.scale;
		return x;
	}
	inline Sphere ToSphere(const RE::NiBound& a_b)
	{
		Sphere s;
		s.center[0] = a_b.center.x;
		s.center[1] = a_b.center.y;
		s.center[2] = a_b.center.z;
		s.radius = a_b.radius;
		return s;
	}
	inline std::uint64_t DescBits(const RE::BSGraphics::VertexDesc& a_desc)
	{
		std::uint64_t bits = 0;
		std::memcpy(&bits, &a_desc, sizeof(bits));
		return bits;
	}
}
