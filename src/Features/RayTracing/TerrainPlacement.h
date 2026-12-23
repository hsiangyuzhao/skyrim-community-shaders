#pragma once

// Where a cell's land stands (RT reflections' terrain, SceneCore::TerrainQuad): THE transform of its four quadrants. Pure std: the plugin, the
// replay tool and tools/terrain_placement_test.cpp share it.
//
// The engine keeps a quadrant's vertices, and LoadedLandData::heights, relative to one point of the cell: its centre in x and y, the middle of
// LoadedLandData::heightExtents in z. Of the four shapes in LoadedLandData::geom only quadrant 3 carries that point as its world transform (and
// a world bound); 0 - 2 are outside the scene graph and hold an identity transform and an empty bound. So no shape's own transform is
// read: every quadrant, from its vertex copy or from heights, is placed by Place().

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace RayTracingTerrain
{
	inline constexpr std::uint32_t kSide = 17;                 // vertices along a quadrant's edge
	inline constexpr std::uint32_t kVertices = kSide * kSide;  // of a quadrant
	inline constexpr float kSpacing = 128.0f;                  // units between two of them
	inline constexpr float kQuadUnits = 2048.0f;               // a quadrant's edge = the cell centre's distance from its origin, in x and y
	inline constexpr float kTolerance = 0.01f;                 // units two descriptions of the same land may differ by (float noise: world land heights are multiples of 8)

	/// The cell's one transform: a point relative to the cell's centre and middle height -> relative to the cell's origin (x, y), world height (z).
	struct Transform
	{
		float middle = 0.0f;  // world z of local z 0
		void Place(const float a_local[3], float o_p[3]) const
		{
			o_p[0] = a_local[0] + kQuadUnits;
			o_p[1] = a_local[1] + kQuadUnits;
			o_p[2] = a_local[2] + middle;
		}
	};

	/// The transform from the cell's height extents (lowest, highest world z). False: they do not describe a_heights (all four quadrants): the lowest
	/// and the highest of these, placed, must be the extents. This check needs no world bound.
	inline bool CellTransform(const float (*a_heights)[kVertices], const float a_extents[2], Transform& o_transform)
	{
		if (!a_heights || !std::isfinite(a_extents[0]) || !std::isfinite(a_extents[1]) || std::abs(a_extents[0]) >= 1.0e6f || std::abs(a_extents[1]) >= 1.0e6f)
			return false;
		float lowest = a_heights[0][0], highest = lowest;
		for (std::uint32_t q = 0; q < 4; ++q)
			for (std::uint32_t i = 0; i < kVertices; ++i) {
				if (!std::isfinite(a_heights[q][i]))
					return false;
				lowest = std::min(lowest, a_heights[q][i]);
				highest = std::max(highest, a_heights[q][i]);
			}
		o_transform.middle = 0.5f * (a_extents[0] + a_extents[1]);
		return std::abs(lowest + o_transform.middle - a_extents[0]) <= kTolerance && std::abs(highest + o_transform.middle - a_extents[1]) <= kTolerance;
	}

	/// Vertex a_i of quadrant a_quad from the height array, relative to the transform's point (the vertex copy's space).
	inline void HeightVertex(int a_quad, std::uint32_t a_i, float a_height, float o_local[3])
	{
		o_local[0] = static_cast<float>(a_quad & 1) * kQuadUnits - kQuadUnits + static_cast<float>(a_i % kSide) * kSpacing;
		o_local[1] = static_cast<float>(a_quad >> 1) * kQuadUnits - kQuadUnits + static_cast<float>(a_i / kSide) * kSpacing;
		o_local[2] = a_height;
	}

	/// a_a is a finite position and the same vertex as a_b (finite).
	inline bool SameVertex(const float a_a[3], const float a_b[3])
	{
		return std::isfinite(a_a[0]) && std::isfinite(a_a[1]) && std::isfinite(a_a[2]) && std::abs(a_a[0] - a_b[0]) <= kTolerance && std::abs(a_a[1] - a_b[1]) <= kTolerance && std::abs(a_a[2] - a_b[2]) <= kTolerance;
	}
}
