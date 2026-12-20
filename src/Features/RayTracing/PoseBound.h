#pragma once
// (U1-1) The pose displacement bound of a skinned shape (pure, header only: CharacterCore.h includes it; tools\pose_bound_test.cpp checks it).
//
// PositionBox: the box (min x y z, max x y z) of a_count positions of a_stride floats each (x y z first). False: none, or a value that is not finite.
// PoseDisplacementBound: an upper bound, in units, of how far any vertex of a skinned shape moves between two poses: a_fresh and a_held are the
// shape's bone matrices (12 floats each, rows of 3 x 4, translation last in each row; relative to the same origin), a_box the box of its rest
// positions. A skinned vertex is a convex combination of its bones' transforms of its rest position (weights normalized, none negative), so it
// moves at most as far as the farthest any bone's change moves any point of the box, and that is reached at a corner (a norm of an affine map is
// convex). Grown by the float rounding of the two skinnings. < 0: not known (no bone, a value that is not finite).

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace RayTracingCharacterCore
{
	inline bool PositionBox(const float* a_positions, std::size_t a_count, std::size_t a_stride, float o_box[6])
	{
		if (!a_positions || a_count == 0 || a_stride < 3)
			return false;
		float lo[3] = { a_positions[0], a_positions[1], a_positions[2] }, hi[3] = { a_positions[0], a_positions[1], a_positions[2] };
		bool finite = true;
		for (std::size_t v = 0; v < a_count; ++v) {
			const float* p = a_positions + v * a_stride;
			for (int a = 0; a < 3; ++a) {
				finite = finite && std::isfinite(p[a]);
				lo[a] = std::min(lo[a], p[a]);
				hi[a] = std::max(hi[a], p[a]);
			}
		}
		if (!finite)
			return false;
		std::copy_n(lo, 3, o_box);
		std::copy_n(hi, 3, o_box + 3);
		return true;
	}

	inline float PoseDisplacementBound(const float* a_fresh, const float* a_held, std::size_t a_bones, const float a_box[6])
	{
		if (!a_fresh || !a_held || a_bones == 0)
			return -1.0f;
		double worst = 0.0, scale = 0.0;
		for (std::size_t b = 0; b < a_bones; ++b) {
			const float* f = a_fresh + b * 12;
			const float* h = a_held + b * 12;
			double d[12];
			bool same = true;
			for (int k = 0; k < 12; ++k) {
				d[k] = static_cast<double>(f[k]) - static_cast<double>(h[k]);
				same = same && f[k] == h[k];
				if (k % 4 == 3)
					scale = std::max(scale, std::abs(static_cast<double>(f[k])));  // the translations: the skinned positions' magnitude (with the box)
			}
			if (same)
				continue;
			for (int corner = 0; corner < 8; ++corner) {
				const double p[3] = { a_box[(corner & 1) ? 3 : 0], a_box[(corner & 2) ? 4 : 1], a_box[(corner & 4) ? 5 : 2] };
				double sum = 0.0;
				for (int r = 0; r < 3; ++r) {
					const double v = d[r * 4] * p[0] + d[r * 4 + 1] * p[1] + d[r * 4 + 2] * p[2] + d[r * 4 + 3];
					sum += v * v;
				}
				worst = std::max(worst, sum);
			}
		}
		if (!std::isfinite(worst) || !std::isfinite(scale))
			return -1.0f;
		if (worst == 0.0)
			return 0.0f;  // every bone bit-identical: the same skinned vertices
		// The two skinnings round in float: a few ULP of the positions' magnitude each (four weighted 3 x 4 products).
		double reach = 0.0;
		for (int k = 0; k < 6; ++k)
			reach = std::max(reach, std::abs(static_cast<double>(a_box[k])));
		const double rounding = 32.0 * 1.1920929e-7 * std::max(1.0, scale + 2.0 * reach);
		return static_cast<float>(std::sqrt(worst) * (1.0 + 1e-5) + rounding);
	}
}
