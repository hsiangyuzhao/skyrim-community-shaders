// (U1-1) Offline check of src/Features/RayTracing/PoseBound.h: the displacement bound of a reused skinned pose (the deformation bound a receiver
// of an older pose is matched with) really bounds every skinned vertex's move, is 0 for an identical pose, and refuses bad input.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\pose_bound_test.cpp && pose_bound_test.exe
#include "Features/RayTracing/PoseBound.h"

#include <cstdint>
#include <cstdio>
#include <limits>
#include <random>
#include <vector>

namespace
{
	namespace CC = RayTracingCharacterCore;
	int g_failures = 0;
	void Check(bool a_ok, const char* a_what)
	{
		if (!a_ok) {
			++g_failures;
			std::printf("FAIL %s\n", a_what);
		}
	}

	/// A bone matrix (rows of 3 x 4, translation last in each row): a rotation about an axis, a uniform scale near 1, a translation.
	void MakeBone(std::mt19937& a_rng, float a_angle, float a_translate, float* o_m)
	{
		std::uniform_real_distribution<float> unit(-1.0f, 1.0f);
		float axis[3] = { unit(a_rng), unit(a_rng), unit(a_rng) };
		const float len = std::sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
		for (float& a : axis)
			a = len > 1e-6f ? a / len : (&a == axis ? 1.0f : 0.0f);
		const float angle = a_angle * unit(a_rng), c = std::cos(angle), s = std::sin(angle), t = 1.0f - c;
		const float r[9] = { t * axis[0] * axis[0] + c, t * axis[0] * axis[1] - s * axis[2], t * axis[0] * axis[2] + s * axis[1],
			t * axis[0] * axis[1] + s * axis[2], t * axis[1] * axis[1] + c, t * axis[1] * axis[2] - s * axis[0],
			t * axis[0] * axis[2] - s * axis[1], t * axis[1] * axis[2] + s * axis[0], t * axis[2] * axis[2] + c };
		for (int row = 0; row < 3; ++row) {
			for (int k = 0; k < 3; ++k)
				o_m[row * 4 + k] = r[row * 3 + k];
			o_m[row * 4 + 3] = a_translate * unit(a_rng);
		}
	}

	/// The skinning of SkinCharactersCS in float: the weighted sum of the bones' transforms of the rest position.
	void Skin(const float* a_bones, const std::uint32_t a_index[4], const float a_weight[4], const float a_p[3], float o_v[3])
	{
		o_v[0] = o_v[1] = o_v[2] = 0.0f;
		for (int i = 0; i < 4; ++i) {
			const float* m = a_bones + a_index[i] * 12;
			for (int row = 0; row < 3; ++row)
				o_v[row] += a_weight[i] * (m[row * 4] * a_p[0] + m[row * 4 + 1] * a_p[1] + m[row * 4 + 2] * a_p[2] + m[row * 4 + 3]);
		}
	}
}

int main()
{
	std::mt19937 rng(20261220u);
	std::uniform_real_distribution<float> unit(0.0f, 1.0f);

	// 1. PositionBox.
	{
		const float p[] = { 1.0f, -2.0f, 3.0f, 9.0f, -4.0f, 5.0f, 6.0f, 7.0f, 9.0f, 0.5f, 8.0f, -1.0f, 2.0f, 9.0f, 0.0f, 1.0f };  // stride 4
		float box[6]{};
		Check(CC::PositionBox(p, 4, 4, box) && box[0] == -4.0f && box[1] == -2.0f && box[2] == 0.0f && box[3] == 9.0f && box[4] == 9.0f && box[5] == 8.0f, "PositionBox: stride 4 box");
		Check(!CC::PositionBox(p, 0, 4, box) && !CC::PositionBox(nullptr, 4, 4, box) && !CC::PositionBox(p, 4, 2, box), "PositionBox: refuses no data / a short stride");
		float bad[] = { 0.0f, std::numeric_limits<float>::quiet_NaN(), 0.0f };
		Check(!CC::PositionBox(bad, 1, 3, box), "PositionBox: refuses a value that is not finite");
	}

	const float box[6] = { -40.0f, -25.0f, 0.0f, 40.0f, 25.0f, 130.0f };  // a body's rest positions (units)
	// 2. An identical pose: exactly 0. No bones, null data, a value that is not finite: unknown (< 0).
	{
		std::vector<float> a(12 * 8);
		for (std::size_t b = 0; b < 8; ++b)
			MakeBone(rng, 3.0f, 200.0f, a.data() + b * 12);
		Check(CC::PoseDisplacementBound(a.data(), a.data(), 8, box) == 0.0f, "identical pose: bound 0");
		std::vector<float> same = a;
		Check(CC::PoseDisplacementBound(a.data(), same.data(), 8, box) == 0.0f, "bit-identical copy: bound 0");
		Check(CC::PoseDisplacementBound(a.data(), a.data(), 0, box) < 0.0f && CC::PoseDisplacementBound(nullptr, a.data(), 8, box) < 0.0f, "no bones / null: unknown");
		std::vector<float> nan = a;
		nan[5] = std::numeric_limits<float>::infinity();
		Check(CC::PoseDisplacementBound(nan.data(), a.data(), 8, box) < 0.0f, "a value that is not finite: unknown");
	}
	// 3. One bone translated by d: the bound is |d| within its rounding allowance (not looser than 3e-3 units here).
	{
		std::vector<float> a(12 * 4), b;
		for (std::size_t k = 0; k < 4; ++k)
			MakeBone(rng, 3.0f, 100.0f, a.data() + k * 12);
		b = a;
		b[2 * 12 + 3] += 0.75f;
		b[2 * 12 + 7] -= 1.0f;
		const double d = std::sqrt(static_cast<double>(b[2 * 12 + 3] - a[2 * 12 + 3]) * (b[2 * 12 + 3] - a[2 * 12 + 3]) + static_cast<double>(b[2 * 12 + 7] - a[2 * 12 + 7]) * (b[2 * 12 + 7] - a[2 * 12 + 7]));
		const float bound = CC::PoseDisplacementBound(b.data(), a.data(), 4, box);
		Check(bound >= d && bound <= d + 3e-3, "one translated bone: the bound is its translation plus the rounding allowance (under 3e-3 units here)");
	}
	// 4. The property: for random poses, no skinned vertex of the box moves farther than the bound (float skinning, as the GPU's).
	{
		double worstRatio = 0.0;
		std::uint64_t vertices = 0;
		for (int trial = 0; trial < 400; ++trial) {
			const std::size_t bones = 1 + static_cast<std::size_t>(unit(rng) * 59.0f);
			const float angle = trial % 4 == 0 ? 1e-4f : (trial % 4 == 1 ? 0.02f : (trial % 4 == 2 ? 0.5f : 3.0f));  // bone noise, a small move, a step, anything
			const float shift = trial % 4 == 0 ? 0.01f : (trial % 4 == 1 ? 0.5f : 8.0f);
			std::vector<float> held(bones * 12), fresh(bones * 12);
			for (std::size_t b = 0; b < bones; ++b) {
				MakeBone(rng, 3.0f, 150.0f, held.data() + b * 12);
				float delta[12];
				MakeBone(rng, angle, shift, delta);
				// fresh = delta x held (a further rigid move of the bone)
				for (int row = 0; row < 3; ++row)
					for (int col = 0; col < 4; ++col)
						fresh[b * 12 + row * 4 + col] = delta[row * 4] * held[b * 12 + col] + delta[row * 4 + 1] * held[b * 12 + 4 + col] + delta[row * 4 + 2] * held[b * 12 + 8 + col] + (col == 3 ? delta[row * 4 + 3] : 0.0f);
			}
			const float bound = CC::PoseDisplacementBound(fresh.data(), held.data(), bones, box);
			Check(bound >= 0.0f, "random pose: a bound exists");
			for (int v = 0; v < 500; ++v, ++vertices) {
				// corners and edges as often as the inside (the maximum is at a corner)
				float p[3];
				for (int a = 0; a < 3; ++a) {
					const float u = unit(rng);
					p[a] = v % 3 == 0 ? (u < 0.5f ? box[a] : box[a + 3]) : box[a] + (box[a + 3] - box[a]) * u;
				}
				std::uint32_t index[4];
				float weight[4], sum = 0.0f;
				for (int i = 0; i < 4; ++i) {
					index[i] = static_cast<std::uint32_t>(unit(rng) * static_cast<float>(bones)) % static_cast<std::uint32_t>(bones);
					weight[i] = v % 5 == 0 && i > 0 ? 0.0f : unit(rng);
					sum += weight[i];
				}
				for (float& w : weight)
					w /= sum;
				float a[3], b[3];
				Skin(held.data(), index, weight, p, a);
				Skin(fresh.data(), index, weight, p, b);
				const double moved = std::sqrt(static_cast<double>(b[0] - a[0]) * (b[0] - a[0]) + static_cast<double>(b[1] - a[1]) * (b[1] - a[1]) + static_cast<double>(b[2] - a[2]) * (b[2] - a[2]));
				if (moved > bound) {
					++g_failures;
					std::printf("FAIL trial %d vertex %d: moved %.9g > bound %.9g\n", trial, v, moved, static_cast<double>(bound));
				}
				if (bound > 0.0f)
					worstRatio = std::max(worstRatio, moved / bound);
			}
		}
		std::printf("property: %llu skinned vertices over 400 random poses, largest move / bound %.6f (must be <= 1)\n", static_cast<unsigned long long>(vertices), worstRatio);
		Check(worstRatio <= 1.0 && worstRatio > 0.5, "random poses: every vertex within the bound, and the bound is reached to within a factor 2");
	}
	std::printf(g_failures == 0 ? "pose_bound_test: PASS\n" : "pose_bound_test: %d FAILURES\n", g_failures);
	return g_failures == 0 ? 0 : 1;
}
