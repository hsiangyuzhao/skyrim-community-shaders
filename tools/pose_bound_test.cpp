// (U1-1) Offline check of src/Features/RayTracing/PoseBound.h: the displacement bound of a reused skinned pose (the deformation bound a receiver
// of an older pose is matched with) really bounds every skinned vertex's move, is 0 for an identical pose, and refuses bad input.
// (54z) And for a smoothed head (Smooth Coarse Heads, SkinTessCS.hlsl) held in an older pose: that bound plus the held pose's Phong lift.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\pose_bound_test.cpp && pose_bound_test.exe
#include "Features/RayTracing/PoseBound.h"

#include <algorithm>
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

	// ---- (54z) Smooth Coarse Heads: the traced head is its Phong 1->4 copy, made from the HELD skinned pose (SkinTessCS.hlsl).
	void OctRoundTrip(const float a_n[3], float o_n[3])  // the normals' storage: octahedral snorm16 x 2 (SkinTessCS OctEncode, OctNormal.hlsli)
	{
		const float s = std::max(std::abs(a_n[0]) + std::abs(a_n[1]) + std::abs(a_n[2]), 1e-20f);
		const float nx = a_n[0] / s, ny = a_n[1] / s;
		float x = nx, y = ny;
		if (a_n[2] < 0.0f) {
			x = (1.0f - std::abs(ny)) * (nx >= 0.0f ? 1.0f : -1.0f);
			y = (1.0f - std::abs(nx)) * (ny >= 0.0f ? 1.0f : -1.0f);
		}
		x = std::round(std::clamp(x, -1.0f, 1.0f) * 32767.0f) / 32767.0f;
		y = std::round(std::clamp(y, -1.0f, 1.0f) * 32767.0f) / 32767.0f;
		const float z = 1.0f - std::abs(x) - std::abs(y), t = std::max(-z, 0.0f);
		x += x >= 0.0f ? -t : t;
		y += y >= 0.0f ? -t : t;
		const float l = std::sqrt(x * x + y * y + z * z);
		o_n[0] = x / l;
		o_n[1] = y / l;
		o_n[2] = z / l;
	}

	/// SkinTessCS's edge point: p* = (1 - alpha) m + alpha (pi_a(m) + pi_b(m)) / 2, m the edge's middle.
	void PhongMid(const float a_pa[3], const float a_pb[3], const float a_na[3], const float a_nb[3], float o_p[3])
	{
		constexpr float kPhongAlpha = 0.75f;
		float m[3], da = 0.0f, db = 0.0f;
		for (int k = 0; k < 3; ++k) {
			m[k] = 0.5f * (a_pa[k] + a_pb[k]);
			da += (m[k] - a_pa[k]) * a_na[k];
			db += (m[k] - a_pb[k]) * a_nb[k];
		}
		for (int k = 0; k < 3; ++k)
			o_p[k] = (1.0f - kPhongAlpha) * m[k] + kPhongAlpha * (0.5f * (m[k] - da * a_na[k]) + 0.5f * (m[k] - db * a_nb[k]));
	}

	double Distance(const double a_a[3], const double a_b[3])
	{
		return std::sqrt((a_a[0] - a_b[0]) * (a_a[0] - a_b[0]) + (a_a[1] - a_b[1]) * (a_a[1] - a_b[1]) + (a_a[2] - a_b[2]) * (a_a[2] - a_b[2]));
	}

	/// A coarse head: a bumpy ellipsoid in the mesh's space (edges about 0.7 - 1.7 units), four bone weights per vertex.
	struct Head
	{
		std::vector<float> positions, normals;  // 3 per vertex
		std::vector<std::uint32_t> triangles;   // 3 per triangle
		std::vector<std::uint32_t> index;       // 4 per vertex
		std::vector<float> weight;              // 4 per vertex, their sum 1
		float box[6]{};
		std::size_t Vertices() const { return positions.size() / 3; }
	};

	Head MakeHead(std::mt19937& a_rng, std::uint32_t a_bones, bool a_rigid)
	{
		std::uniform_real_distribution<float> unit(0.0f, 1.0f);
		constexpr std::uint32_t kRings = 20, kSides = 30;
		Head h;
		for (std::uint32_t r = 0; r <= kRings; ++r)
			for (std::uint32_t s = 0; s < kSides; ++s) {
				const float a = 3.14159265f * (0.08f + 0.84f * static_cast<float>(r) / kRings), b = 6.2831853f * static_cast<float>(s) / kSides;
				const float bump = 1.0f + 0.05f * (unit(a_rng) - 0.5f);
				h.positions.push_back(6.0f * bump * std::sin(a) * std::cos(b));
				h.positions.push_back(8.0f * bump * std::sin(a) * std::sin(b) + 2.0f);
				h.positions.push_back(9.0f * bump * std::cos(a) + 120.0f);
				float w[4], sum = 0.0f;
				for (float& x : w)
					sum += x = unit(a_rng);
				for (int i = 0; i < 4; ++i) {
					h.index.push_back(a_rigid ? 0u : static_cast<std::uint32_t>(unit(a_rng) * static_cast<float>(a_bones)) % a_bones);
					h.weight.push_back(w[i] / sum);
				}
			}
		for (std::uint32_t r = 0; r < kRings; ++r)
			for (std::uint32_t s = 0; s < kSides; ++s) {
				const std::uint32_t a = r * kSides + s, b = r * kSides + (s + 1) % kSides, c = a + kSides, d = b + kSides;
				for (const std::uint32_t v : { a, c, b, b, c, d })
					h.triangles.push_back(v);
			}
		std::vector<float> sums(h.positions.size(), 0.0f);
		for (std::size_t t = 0; t < h.triangles.size(); t += 3) {
			const float* p[3] = { &h.positions[h.triangles[t] * 3], &h.positions[h.triangles[t + 1] * 3], &h.positions[h.triangles[t + 2] * 3] };
			const float u[3] = { p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2] }, v[3] = { p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2] };
			const float n[3] = { u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0] };
			for (int c = 0; c < 3; ++c)
				for (int k = 0; k < 3; ++k)
					sums[h.triangles[t + c] * 3 + k] += n[k];
		}
		h.normals.resize(sums.size());
		for (std::size_t v = 0; v < h.Vertices(); ++v)
			OctRoundTrip(&sums[v * 3], &h.normals[v * 3]);
		CC::PositionBox(h.positions.data(), h.Vertices(), 3, h.box);
		return h;
	}

	/// The head skinned by a pose: its positions, and its normals through the bones' 3 x 3 parts (SkinCharactersCS), stored as above.
	void SkinHead(const Head& a_head, const std::vector<float>& a_bones, std::vector<float>& o_positions, std::vector<float>& o_normals)
	{
		o_positions.resize(a_head.positions.size());
		o_normals.resize(a_head.normals.size());
		std::vector<float> rotation = a_bones;
		for (std::size_t k = 3; k < rotation.size(); k += 4)
			rotation[k] = 0.0f;
		for (std::size_t v = 0; v < a_head.Vertices(); ++v) {
			float n[3];
			Skin(a_bones.data(), &a_head.index[v * 4], &a_head.weight[v * 4], &a_head.positions[v * 3], &o_positions[v * 3]);
			Skin(rotation.data(), &a_head.index[v * 4], &a_head.weight[v * 4], &a_head.normals[v * 3], n);
			OctRoundTrip(n, &o_normals[v * 3]);
		}
	}

	/// The largest lift of the edge points off the flat edges' middles, as Backend::BuildSkinTess takes it (there: at rest).
	double LiftMax(const Head& a_head, const std::vector<float>& a_positions, const std::vector<float>& a_normals)
	{
		double worst = 0.0;
		for (std::size_t t = 0; t < a_head.triangles.size(); t += 3)
			for (int e = 0; e < 3; ++e) {
				const std::size_t a = a_head.triangles[t + e] * 3, b = a_head.triangles[t + (e + 1) % 3] * 3;
				float p[3];
				PhongMid(&a_positions[a], &a_positions[b], &a_normals[a], &a_normals[b], p);
				const double lifted[3] = { p[0], p[1], p[2] };
				const double mid[3] = { 0.5 * (static_cast<double>(a_positions[a]) + a_positions[b]), 0.5 * (static_cast<double>(a_positions[a + 1]) + a_positions[b + 1]),
					0.5 * (static_cast<double>(a_positions[a + 2]) + a_positions[b + 2]) };
				worst = std::max(worst, Distance(lifted, mid));
			}
		return worst;
	}

	/// The largest distance from a point of the held pose's smoothed surface to the same point (parent triangle, barycentrics) of this frame's flat one:
	/// a_samples random points per sub-triangle and its corners. o_over: how many lie farther than a_limit.
	double SmoothedToFlat(std::mt19937& a_rng, const Head& a_head, const std::vector<float>& a_held, const std::vector<float>& a_heldNormals, const std::vector<float>& a_fresh,
		int a_samples, double a_limit, std::uint64_t& io_points, std::uint64_t& io_over)
	{
		std::uniform_real_distribution<double> unit(0.0, 1.0);
		// The sub-triangles' corners (a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca): 0 - 2 the corners, 3 - 5 the edge points; their parent barycentrics.
		static constexpr int kSub[4][3] = { { 0, 3, 5 }, { 3, 1, 4 }, { 5, 4, 2 }, { 3, 4, 5 } };
		static constexpr double kBary[6][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 }, { 0.5, 0.5, 0 }, { 0, 0.5, 0.5 }, { 0.5, 0, 0.5 } };
		double worst = 0.0;
		for (std::size_t t = 0; t < a_head.triangles.size(); t += 3) {
			const std::size_t c[3] = { a_head.triangles[t] * std::size_t{ 3 }, a_head.triangles[t + 1] * std::size_t{ 3 }, a_head.triangles[t + 2] * std::size_t{ 3 } };
			float p[6][3];
			for (int k = 0; k < 3; ++k) {
				std::copy_n(&a_held[c[k]], 3, p[k]);
				PhongMid(&a_held[c[k]], &a_held[c[(k + 1) % 3]], &a_heldNormals[c[k]], &a_heldNormals[c[(k + 1) % 3]], p[3 + k]);
			}
			for (const auto& sub : kSub)
				for (int s = 0; s < 3 + a_samples; ++s) {
					double w[3] = { s == 0 ? 1.0 : 0.0, s == 1 ? 1.0 : 0.0, s == 2 ? 1.0 : 0.0 };
					if (s >= 3) {
						const double u = std::sqrt(unit(a_rng)), v = unit(a_rng);
						w[0] = 1.0 - u;
						w[1] = u * (1.0 - v);
						w[2] = u * v;
					}
					double traced[3]{}, flat[3]{};
					for (int k = 0; k < 3; ++k)
						for (int x = 0; x < 3; ++x) {
							traced[x] += w[k] * p[sub[k]][x];
							for (int q = 0; q < 3; ++q)
								flat[x] += w[k] * kBary[sub[k]][q] * a_fresh[c[q] + x];
						}
					const double d = Distance(traced, flat);
					worst = std::max(worst, d);
					++io_points;
					io_over += d > a_limit ? 1u : 0u;
				}
		}
		return worst;
	}

	/// Every bone's 3 x 3 part times a_lo .. a_hi (one scale for the whole skeleton, or one per bone).
	void ScaleBones(std::mt19937& a_rng, std::vector<float>& io_bones, float a_lo, float a_hi, bool a_each)
	{
		std::uniform_real_distribution<float> scale(a_lo, a_hi);
		float s = scale(a_rng);
		for (std::size_t b = 0; b < io_bones.size(); b += 12) {
			if (a_each)
				s = scale(a_rng);
			for (int k = 0; k < 12; ++k)
				io_bones[b + k] *= k % 4 == 3 ? 1.0f : s;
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
	// 5. (54z) A smoothed head held in an older pose: a point of its traced surface (the Phong copy of the held pose) lies within that pose's lift plus
	// PoseDisplacementBound of the same point of this frame's flat triangle, the one the raster draws -- Backend::PublishedVersion's pose + lift.
	{
		struct Move
		{
			const char* name;
			float noise;         // every value of a matrix by up to noise x max(1, |value|) (Characters BonesWithinTolerance: 1e-4 counts as still)
			float angle, shift;  // or a further rigid move of each bone
		};
		constexpr Move moves[] = { { "bone noise 1e-4", 1e-4f, 0.0f, 0.0f }, { "bone noise 1e-3", 1e-3f, 0.0f, 0.0f }, { "bone noise 1e-2", 1e-2f, 0.0f, 0.0f },
			{ "a small move", 0.0f, 0.02f, 0.5f }, { "a large move", 0.0f, 0.5f, 8.0f } };
		std::uniform_real_distribution<float> sided(-1.0f, 1.0f);
		for (const Move& move : moves) {
			std::uint64_t points = 0, over = 0, overPose = 0, overLift = 0, unused = 0;
			double worstRatio = 0.0, largest = 0.0, largestBound = 0.0;
			for (int trial = 0; trial < 40; ++trial) {
				const std::uint32_t bones = 1 + static_cast<std::uint32_t>(unit(rng) * 11.0f);
				const Head head = MakeHead(rng, bones, trial % 4 == 0);
				std::vector<float> held(bones * std::size_t{ 12 }), fresh;
				float common[12];
				MakeBone(rng, 3.0f, 100.0f, common);
				for (std::uint32_t b = 0; b < bones; ++b) {
					// A skeleton: one placement, each bone turned a little from it (every fourth trial: any poses).
					float own[12];
					MakeBone(rng, trial % 4 == 3 ? 3.0f : 0.05f, trial % 4 == 3 ? 50.0f : 0.5f, own);
					for (int row = 0; row < 3; ++row)
						for (int col = 0; col < 4; ++col)
							held[b * 12 + row * 4 + col] = common[row * 4] * own[col] + common[row * 4 + 1] * own[4 + col] + common[row * 4 + 2] * own[8 + col] + (col == 3 ? common[row * 4 + 3] : 0.0f);
				}
				if (trial % 2 == 1)
					ScaleBones(rng, held, 0.8f, 1.2f, trial % 4 == 3);
				fresh = held;
				if (move.noise > 0.0f)
					for (float& x : fresh)
						x += sided(rng) * move.noise * std::max(1.0f, std::abs(x));
				else
					for (std::uint32_t b = 0; b < bones; ++b) {
						float d[12];
						MakeBone(rng, move.angle, move.shift, d);
						for (int row = 0; row < 3; ++row)
							for (int col = 0; col < 4; ++col)
								fresh[b * 12 + row * 4 + col] = d[row * 4] * held[b * 12 + col] + d[row * 4 + 1] * held[b * 12 + 4 + col] + d[row * 4 + 2] * held[b * 12 + 8 + col] + (col == 3 ? d[row * 4 + 3] : 0.0f);
					}
				const float pose = CC::PoseDisplacementBound(fresh.data(), held.data(), bones, head.box);
				Check(pose > 0.0f, "smoothed head: a held pose has a bound");
				std::vector<float> heldP, heldN, freshP, freshN;
				SkinHead(head, held, heldP, heldN);
				SkinHead(head, fresh, freshP, freshN);
				const double lift = LiftMax(head, heldP, heldN);
				const double worst = SmoothedToFlat(rng, head, heldP, heldN, freshP, 4, pose + lift, points, over);
				if (trial % 4 != 3) {  // a head's poses (not the any-pose trials): the figures, and that neither part alone does
					worstRatio = std::max(worstRatio, worst / (pose + lift));
					largest = std::max(largest, worst);
					largestBound = std::max(largestBound, static_cast<double>(pose));
					SmoothedToFlat(rng, head, heldP, heldN, freshP, 0, pose, unused, overPose);
					SmoothedToFlat(rng, head, heldP, heldN, freshP, 0, lift, unused, overLift);
				}
			}
			std::printf(
				"smoothed head, %s: %llu points, %llu past pose + lift (must be 0), largest distance / (pose + lift) %.4f, largest distance %.4f u, largest pose bound %.4f u; "
				"past the pose bound alone %llu, past the lift alone %llu\n",
				move.name, static_cast<unsigned long long>(points), static_cast<unsigned long long>(over), worstRatio, largest, largestBound,
				static_cast<unsigned long long>(overPose), static_cast<unsigned long long>(overLift));
			Check(over == 0, "smoothed head: every point of the held smoothed surface within pose bound + lift of this frame's flat triangle");
			Check(worstRatio > 0.5, "smoothed head: the bound is reached to within a factor 2");
			Check(overLift > 0, "smoothed head: the lift alone is not enough (the pose part is needed)");
			Check(move.noise != 1e-4f || overPose > 0, "smoothed head: the pose bound alone is not enough (the lift is needed)");
		}
	}
	// 6. (54z) The lift Backend::BuildSkinTess takes is made AT REST. Held as a rigid piece it is the held pose's (asserted, the normals' storage aside);
	// with bones that scale or bend the head the held pose's own lift differs: reported, not asserted (an approximation the version function has).
	{
		struct Kind
		{
			const char* name;
			bool rigid, each;
			float lo, hi, bend;
		};
		constexpr Kind kinds[] = { { "rigid, no scale", true, false, 1.0f, 1.0f, 0.0f }, { "one scale 0.8 - 1.2", true, false, 0.8f, 1.2f, 0.0f },
			{ "bones bent up to 0.05 rad, no scale", false, false, 1.0f, 1.0f, 0.05f }, { "bones bent up to 0.05 rad, one scale 0.8 - 1.2", false, false, 0.8f, 1.2f, 0.05f } };
		for (const Kind& kind : kinds) {
			double worstRatio = 0.0, worstOver = 0.0, restMax = 0.0;
			int past = 0;
			constexpr int kTrials = 100;
			for (int trial = 0; trial < kTrials; ++trial) {
				const std::uint32_t bones = kind.rigid ? 1u : 6u;
				const Head head = MakeHead(rng, bones, kind.rigid);
				std::vector<float> held(bones * std::size_t{ 12 });
				for (std::uint32_t b = 0; b < bones; ++b) {
					MakeBone(rng, kind.rigid ? 3.0f : kind.bend, kind.rigid ? 100.0f : 0.0f, held.data() + b * 12);
					// about the head's middle, so that a bone's turn bends the head and does not carry its vertices apart
					const float c[3] = { 0.0f, 2.0f, 120.0f };
					for (int row = 0; row < 3 && !kind.rigid; ++row)
						held[b * 12 + row * 4 + 3] = c[row] - (held[b * 12 + row * 4] * c[0] + held[b * 12 + row * 4 + 1] * c[1] + held[b * 12 + row * 4 + 2] * c[2]);
				}
				ScaleBones(rng, held, kind.lo, kind.hi, kind.each);
				std::vector<float> heldP, heldN;
				SkinHead(head, held, heldP, heldN);
				const double rest = LiftMax(head, head.positions, head.normals), lift = LiftMax(head, heldP, heldN);
				worstRatio = std::max(worstRatio, lift / rest);
				worstOver = std::max(worstOver, lift - rest);
				restMax = std::max(restMax, rest);
				past += lift > rest + 1e-3 ? 1 : 0;
			}
			std::printf("lift at rest against the held pose's, %s: %d of %d heads past it by more than 0.001 u, largest held / rest %.4f, largest excess %.4f u (largest lift at rest %.4f u)\n",
				kind.name, past, kTrials, worstRatio, worstOver, restMax);
			if (kind.rigid && kind.lo == 1.0f && kind.hi == 1.0f)
				Check(worstOver <= 1e-3, "lift at rest: a rigid head without scale keeps it (0.001 u for the normals' storage and the float positions)");
		}
	}
	std::printf(g_failures == 0 ? "pose_bound_test: PASS\n" : "pose_bound_test: %d FAILURES\n", g_failures);
	return g_failures == 0 ? 0 : 1;
}
