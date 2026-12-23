// The one placement of a cell's land (src/Features/RayTracing/TerrainPlacement.h) on synthetic cells: two neighbours with different middle heights,
// heights relative to them as LoadedLandData keeps them.
// Build (x64 VS prompt): cl /nologo /std:c++20 /O2 /EHsc /W4 /WX /I src\Features\RayTracing tools\terrain_placement_test.cpp
// Run: terrain_placement_test (exit 0 = all pass)

#include "TerrainPlacement.h"

#include <cstdio>
#include <limits>
#include <memory>

namespace
{
	using namespace RayTracingTerrain;
	int g_failed = 0;
	void Check(const char* a_what, bool a_ok)
	{
		std::printf("%s %s\n", a_ok ? "PASS" : "FAIL", a_what);
		g_failed += a_ok ? 0 : 1;
	}

	/// World height at world vertex (x, y) in vertex steps: multiples of 8, as the game's land records.
	float World(int a_x, int a_y) { return static_cast<float>(8 * ((a_x * 7 + a_y * 5) % 61) - 3000 + 8 * (a_x / 3) - 16 * (a_y / 5)); }

	struct Cell
	{
		int x = 0;
		float heights[4][kVertices]{};
		float extents[2]{};
	};
	std::unique_ptr<Cell> Make(int a_x)
	{
		auto c = std::make_unique<Cell>();
		c->x = a_x;
		float lo = 1e9f, hi = -1e9f;
		for (int pass = 0; pass < 2; ++pass)
			for (int q = 0; q < 4; ++q)
				for (std::uint32_t i = 0; i < kVertices; ++i) {
					const float w = World(a_x * 32 + (q & 1) * 16 + static_cast<int>(i % kSide), (q >> 1) * 16 + static_cast<int>(i / kSide));
					lo = std::min(lo, w);
					hi = std::max(hi, w);
					if (pass)
						c->heights[q][i] = w - 0.5f * (lo + hi);
				}
		c->extents[0] = lo;
		c->extents[1] = hi;
		return c;
	}
	void Placed(const Cell& a_cell, const Transform& a_t, int a_q, std::uint32_t a_i, double o_world[3])
	{
		float local[3], p[3];
		HeightVertex(a_q, a_i, a_cell.heights[a_q][a_i], local);
		a_t.Place(local, p);
		o_world[0] = p[0] + a_cell.x * 4096.0;
		o_world[1] = p[1];
		o_world[2] = p[2];
	}
}

int main()
{
	const auto a = Make(0), b = Make(1);
	Transform ta, tb;
	Check("extents that describe the heights are taken", CellTransform(a->heights, a->extents, ta) && CellTransform(b->heights, b->extents, tb));
	Check("the two cells have different middles", ta.middle != tb.middle);

	bool exact = true;
	for (const auto* c : { a.get(), b.get() })
		for (int q = 0; q < 4; ++q)
			for (std::uint32_t i = 0; i < kVertices; ++i) {
				double w[3];
				Placed(*c, c == a.get() ? ta : tb, q, i, w);
				const int vx = c->x * 32 + (q & 1) * 16 + static_cast<int>(i % kSide), vy = (q >> 1) * 16 + static_cast<int>(i / kSide);
				exact = exact && w[0] == vx * 128.0 && w[1] == vy * 128.0 && w[2] == World(vx, vy);
			}
	Check("every vertex of every quadrant stands at its world position", exact);

	bool seams = true;
	auto same = [&](const Cell& a_a, const Transform& a_ta, int a_qa, std::uint32_t a_ia, const Cell& a_b, const Transform& a_tb, int a_qb, std::uint32_t a_ib) {
		double p[3], q[3];
		Placed(a_a, a_ta, a_qa, a_ia, p);
		Placed(a_b, a_tb, a_qb, a_ib, q);
		seams = seams && p[0] == q[0] && p[1] == q[1] && p[2] == q[2];
	};
	for (std::uint32_t k = 0; k < kSide; ++k) {
		const std::uint32_t right = k * kSide + kSide - 1, left = k * kSide, top = (kSide - 1) * kSide + k, bottom = k;
		same(*a, ta, 0, right, *a, ta, 1, left);
		same(*a, ta, 2, right, *a, ta, 3, left);
		same(*a, ta, 0, top, *a, ta, 2, bottom);
		same(*a, ta, 1, top, *a, ta, 3, bottom);
		same(*a, ta, 1, right, *b, tb, 0, left);
		same(*a, ta, 3, right, *b, tb, 2, left);
	}
	Check("quadrants and neighbouring cells meet at the same points", seams);

	Transform t;
	auto extents = [&](float a_lo, float a_hi) {
		const float e[2] = { a_lo, a_hi };
		return CellTransform(a->heights, e, t);
	};
	Check("extents with one end moved are refused", !extents(a->extents[0], a->extents[1] + 64.0f) && !extents(a->extents[0] - 64.0f, a->extents[1]));
	Check("extents in the wrong order are refused", !extents(a->extents[1], a->extents[0]));
	Check("extents that are not numbers are refused", !extents(std::numeric_limits<float>::quiet_NaN(), a->extents[1]) && !extents(a->extents[0], std::numeric_limits<float>::infinity()));
	auto absolute = Make(0);
	absolute->heights[2][5] = std::numeric_limits<float>::quiet_NaN();
	Check("a height that is not a number is refused", !CellTransform(absolute->heights, absolute->extents, t));
	absolute = Make(0);
	for (auto& quad : absolute->heights)
		for (float& z : quad)
			z += ta.middle;
	Check("absolute heights are refused (the middle would count twice)", !CellTransform(absolute->heights, absolute->extents, t));
	Check("no heights are refused", !CellTransform(nullptr, a->extents, t));

	float p[3];
	HeightVertex(1, 20, 8.0f, p);
	const float moved[3] = { p[0], p[1], p[2] + 8.0f }, nan[3] = { p[0], p[1], std::numeric_limits<float>::quiet_NaN() };
	Check("a vertex copy one height step off differs", SameVertex(p, p) && !SameVertex(moved, p) && !SameVertex(nan, p));
	std::printf("%d failed\n", g_failed);
	return g_failed ? 1 : 0;
}
