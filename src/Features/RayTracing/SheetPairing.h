#pragma once
// (R3, specs\spec-r3-r5.md sections 1.2, 1.3 and 2.2) Pure functions on a captured cut-out shape's rest data, run once per shape when the Backend
// creates it (Backend::CreateSkinShape: the game and the replay of old recordings alike). No device, no state: tools\sheet_pairing_test.cpp tests them.
//
// Sheet state (the top byte of each triangle's last texcoord word; the shaders read it only for hair records with an alpha mode, Visibility.hlsli):
//   0  single: counts from both sides;
//   1  one of a front / back pair (a double-sided card made of a duplicated, flipped copy): opposite winding, the same three texcoords, the same bone
//      weights, every corner within kSheetGap of its partner's in the rest pose. A ray through the card meets one sheet facing each way, so counting a
//      state-1 hit only on one fixed facing counts the card exactly once, in any traversal order and with no distance window (decision D-1);
//   2  duplicate that never counts: the same winding and the same place as another triangle of the shape.
// kSheetGap = 0.1 u: the reference's strand gap (tools\screfrender kStrandGap).
//
// Texel density (section 1.3): sqrt(sum of texcoord area / sum of rest-pose area) of the shape, texcoords before the material's transform (the
// Backend scales it by the transform). 0 = unknown.

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace RayTracingSheets
{
	inline constexpr float kSheetGap = 0.1f;
	inline constexpr float kWeightTolerance = 2.0e-3f;  // bone weights are stored from 8-bit values: equal copies differ by float rounding only
	inline constexpr std::uint32_t kSheetSingle = 0u, kSheetPaired = 1u, kSheetDuplicate = 2u;
	inline constexpr std::uint32_t kSheetShift = 24u;  // in the triangle's last texcoord word (the three vertex alphas use bits 0 - 23)

	/// A texcoord half2 (as PackAlphaCorners stores it: x in the low 16 bits) as floats.
	inline float HalfToFloat(std::uint32_t a_h)
	{
		const std::uint32_t sign = (a_h & 0x8000u) << 16, exponent = (a_h >> 10) & 0x1Fu, mantissa = a_h & 0x3FFu;
		std::uint32_t bits;
		if (exponent == 0) {
			if (mantissa == 0)
				bits = sign;
			else {  // subnormal
				int e = -1;
				std::uint32_t m = mantissa;
				do {
					++e;
					m <<= 1;
				} while ((m & 0x400u) == 0);
				bits = sign | (static_cast<std::uint32_t>(127 - 15 - e) << 23) | ((m & 0x3FFu) << 13);
			}
		} else if (exponent == 31)
			bits = sign | 0x7F800000u | (mantissa << 13);
		else
			bits = sign | ((exponent + 112u) << 23) | (mantissa << 13);
		return std::bit_cast<float>(bits);
	}

	struct Result
	{
		std::vector<std::uint8_t> state;  // per triangle
		std::uint32_t paired = 0;         // triangles in state 1
		std::uint32_t duplicates = 0;     // triangles in state 2
		std::uint32_t ambiguous = 0;      // a match under both windings (degenerate texcoords and positions): left single
		float uvPerUnit = 0.0f;           // texel density (texcoords per world unit), 0 = unknown
	};

	namespace detail
	{
		inline constexpr std::array<std::array<int, 3>, 6> kPerms = { { { 0, 1, 2 }, { 1, 2, 0 }, { 2, 0, 1 }, { 0, 2, 1 }, { 2, 1, 0 }, { 1, 0, 2 } } };
		inline bool OddPermutation(std::size_t a_index) { return a_index >= 3; }

		inline std::uint64_t Mix(std::uint64_t a_x)
		{
			a_x ^= a_x >> 33;
			a_x *= 0xFF51AFD7ED558CCDull;
			a_x ^= a_x >> 33;
			a_x *= 0xC4CEB9FE1A85EC53ull;
			a_x ^= a_x >> 33;
			return a_x;
		}
	}

	/// a_vertices: the rest vertices (V has position[3], bones (4 x u8), weights[4]); a_indices: 3 per triangle; a_corners: PackAlphaCorners' output
	/// (4 words per triangle: uv0, uv1, uv2 as half2, the vertex alphas). The pairing compares texcoord words bit for bit (the same texcoords).
	template <class V>
	Result PairSheets(const std::vector<V>& a_vertices, const std::vector<std::uint32_t>& a_indices, const std::vector<std::uint32_t>& a_corners)
	{
		Result out;
		const std::size_t triangles = a_indices.size() / 3;
		out.state.assign(triangles, static_cast<std::uint8_t>(kSheetSingle));
		if (triangles == 0 || a_corners.size() != triangles * 4)
			return out;
		auto pos = [&](std::size_t a_t, int a_c) -> const float* { return a_vertices[a_indices[a_t * 3 + a_c]].position; };
		auto uvWord = [&](std::size_t a_t, int a_c) { return a_corners[a_t * 4 + a_c]; };
		auto valid = [&](std::size_t a_t) {
			for (int c = 0; c < 3; ++c)
				if (a_indices[a_t * 3 + c] >= a_vertices.size())
					return false;
			return true;
		};
		// Texel density: texcoord area over rest area.
		double uvArea = 0.0, area = 0.0;
		for (std::size_t t = 0; t < triangles; ++t) {
			if (!valid(t))
				continue;
			float uv[3][2];
			for (int c = 0; c < 3; ++c) {
				uv[c][0] = HalfToFloat(uvWord(t, c) & 0xFFFFu);
				uv[c][1] = HalfToFloat(uvWord(t, c) >> 16);
			}
			const double ua = 0.5 * std::abs((double(uv[1][0]) - uv[0][0]) * (double(uv[2][1]) - uv[0][1]) - (double(uv[2][0]) - uv[0][0]) * (double(uv[1][1]) - uv[0][1]));
			const float* p0 = pos(t, 0);
			const float* p1 = pos(t, 1);
			const float* p2 = pos(t, 2);
			const double e1[3] = { double(p1[0]) - p0[0], double(p1[1]) - p0[1], double(p1[2]) - p0[2] };
			const double e2[3] = { double(p2[0]) - p0[0], double(p2[1]) - p0[1], double(p2[2]) - p0[2] };
			const double cx = e1[1] * e2[2] - e1[2] * e2[1], cy = e1[2] * e2[0] - e1[0] * e2[2], cz = e1[0] * e2[1] - e1[1] * e2[0];
			const double pa = 0.5 * std::sqrt(cx * cx + cy * cy + cz * cz);
			if (std::isfinite(ua) && std::isfinite(pa)) {
				uvArea += ua;
				area += pa;
			}
		}
		if (uvArea > 0.0 && area > 0.0)
			out.uvPerUnit = static_cast<float>(std::sqrt(uvArea / area));

		// Buckets: the sorted texcoord triple and the centroid's cell (kSheetGap): partners lie in the same or a neighbouring cell.
		auto uvKey = [&](std::size_t a_t) {
			std::array<std::uint32_t, 3> w = { uvWord(a_t, 0), uvWord(a_t, 1), uvWord(a_t, 2) };
			std::sort(w.begin(), w.end());
			return detail::Mix(w[0] ^ detail::Mix(w[1] ^ detail::Mix(w[2] ^ 0x9E3779B97F4A7C15ull)));
		};
		auto cellOf = [&](std::size_t a_t, int o_cell[3]) {
			for (int k = 0; k < 3; ++k)
				o_cell[k] = static_cast<int>(std::floor((pos(a_t, 0)[k] + pos(a_t, 1)[k] + pos(a_t, 2)[k]) / (3.0f * kSheetGap)));
		};
		auto key = [&](std::uint64_t a_uv, const int a_cell[3]) {
			return detail::Mix(a_uv ^ detail::Mix(static_cast<std::uint32_t>(a_cell[0]) ^ (std::uint64_t(static_cast<std::uint32_t>(a_cell[1])) << 21) ^
												 (std::uint64_t(static_cast<std::uint32_t>(a_cell[2])) << 42)));
		};
		std::vector<std::uint64_t> uvKeys(triangles);
		std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> buckets;
		buckets.reserve(triangles);
		for (std::size_t t = 0; t < triangles; ++t) {
			if (!valid(t))
				continue;
			uvKeys[t] = uvKey(t);
			int cell[3];
			cellOf(t, cell);
			buckets[key(uvKeys[t], cell)].push_back(static_cast<std::uint32_t>(t));
		}
		auto sameVertex = [&](std::uint32_t a_va, std::uint32_t a_vb) {
			const V& a = a_vertices[a_va];
			const V& b = a_vertices[a_vb];
			for (int k = 0; k < 3; ++k)
				if (!(std::abs(a.position[k] - b.position[k]) <= kSheetGap))
					return false;
			// The same bone weights: every bone with weight in one has the same weight in the other.
			for (int i = 0; i < 4; ++i) {
				const auto weightOf = [](const V& a_v, std::uint32_t a_bone) {
					float w = 0.0f;
					for (int j = 0; j < 4; ++j)
						if (((a_v.bones >> (8 * j)) & 0xFFu) == a_bone)
							w += a_v.weights[j];
					return w;
				};
				if (a.weights[i] != 0.0f) {
					const std::uint32_t bone = (a.bones >> (8 * i)) & 0xFFu;
					if (!(std::abs(weightOf(a, bone) - weightOf(b, bone)) <= kWeightTolerance))
						return false;
				}
				if (b.weights[i] != 0.0f) {
					const std::uint32_t bone = (b.bones >> (8 * i)) & 0xFFu;
					if (!(std::abs(weightOf(a, bone) - weightOf(b, bone)) <= kWeightTolerance))
						return false;
				}
			}
			return true;
		};
		// Match: 0 none, 1 the same winding, 2 the opposite winding, 3 both (ambiguous). o_gap: the largest corner distance of the best match.
		auto match = [&](std::uint32_t a_a, std::uint32_t a_b, float& o_gap) {
			int found = 0;
			o_gap = 1e30f;
			for (std::size_t p = 0; p < detail::kPerms.size(); ++p) {
				const auto& perm = detail::kPerms[p];
				bool ok = true;
				float gap = 0.0f;
				for (int c = 0; c < 3 && ok; ++c) {
					ok = uvWord(a_a, c) == uvWord(a_b, perm[c]) && sameVertex(a_indices[a_a * 3 + c], a_indices[a_b * 3 + perm[c]]);
					if (ok) {
						const float* pa = pos(a_a, c);
						const float* pb = pos(a_b, perm[c]);
						gap = std::max({ gap, std::abs(pa[0] - pb[0]), std::abs(pa[1] - pb[1]), std::abs(pa[2] - pb[2]) });
					}
				}
				if (!ok)
					continue;
				found |= detail::OddPermutation(p) ? 2 : 1;
				o_gap = std::min(o_gap, gap);
			}
			return found;
		};
		auto forNeighbours = [&](std::uint32_t a_t, auto&& a_visit) {
			int cell[3];
			cellOf(a_t, cell);
			for (int dz = -1; dz <= 1; ++dz)
				for (int dy = -1; dy <= 1; ++dy)
					for (int dx = -1; dx <= 1; ++dx) {
						const int c[3] = { cell[0] + dx, cell[1] + dy, cell[2] + dz };
						const auto it = buckets.find(key(uvKeys[a_t], c));
						if (it == buckets.end())
							continue;
						for (const std::uint32_t other : it->second)
							if (other != a_t && uvKeys[other] == uvKeys[a_t])
								a_visit(other);
					}
		};
		std::vector<std::uint8_t> ambiguous(triangles, 0);
		// Pass 1: duplicates (the same winding, the same place): the later one never counts.
		for (std::uint32_t a = 0; a < triangles; ++a) {
			if (!valid(a) || out.state[a] == kSheetDuplicate)
				continue;
			forNeighbours(a, [&](std::uint32_t b) {
				if (b <= a || out.state[b] == kSheetDuplicate)
					return;
				float gap;
				const int m = match(a, b, gap);
				if (m == 3)
					ambiguous[a] = ambiguous[b] = 1;
				else if (m == 1)
					out.state[b] = static_cast<std::uint8_t>(kSheetDuplicate);
			});
		}
		// Pass 2: front / back pairs (the opposite winding), each triangle at most once, the nearest partner first.
		std::vector<std::uint8_t> paired(triangles, 0);
		for (std::uint32_t a = 0; a < triangles; ++a) {
			if (!valid(a) || out.state[a] != kSheetSingle || paired[a] || ambiguous[a])
				continue;
			std::uint32_t best = UINT32_MAX;
			float bestGap = 1e30f;
			forNeighbours(a, [&](std::uint32_t b) {
				if (out.state[b] != kSheetSingle || paired[b] || ambiguous[b])
					return;
				float gap;
				if (match(a, b, gap) == 2 && (gap < bestGap || (gap == bestGap && b < best))) {
					bestGap = gap;
					best = b;
				}
			});
			if (best != UINT32_MAX) {
				paired[a] = paired[best] = 1;
				out.state[a] = out.state[best] = static_cast<std::uint8_t>(kSheetPaired);
			}
		}
		for (std::size_t t = 0; t < triangles; ++t) {
			out.paired += out.state[t] == kSheetPaired ? 1u : 0u;
			out.duplicates += out.state[t] == kSheetDuplicate ? 1u : 0u;
			out.ambiguous += ambiguous[t];
		}
		return out;
	}

	/// The sheet state written into PackAlphaCorners' records (the top byte of each triangle's last word; the vertex alphas keep bits 0 - 23).
	inline void WriteSheetState(std::vector<std::uint32_t>& io_corners, const std::vector<std::uint8_t>& a_state)
	{
		if (io_corners.size() != a_state.size() * 4)
			return;
		for (std::size_t t = 0; t < a_state.size(); ++t)
			io_corners[t * 4 + 3] = (io_corners[t * 4 + 3] & 0x00FFFFFFu) | (static_cast<std::uint32_t>(a_state[t]) << kSheetShift);
	}

	/// Texel density as the record's byte (AlphaInfoGpu::flags bits 24 - 31): round(8 log2(uv per unit)) + 128, 1 - 255; 0 = unknown.
	inline std::uint32_t DensityByte(float a_uvPerUnit)
	{
		if (!(a_uvPerUnit > 0.0f) || !std::isfinite(a_uvPerUnit))
			return 0u;
		const long v = std::lround(8.0 * std::log2(static_cast<double>(a_uvPerUnit))) + 128;
		return static_cast<std::uint32_t>(std::clamp(v, 1l, 255l));
	}

	/// (R3 step 2) The facing that counts a state-1 sheet: the reference counts the sheet whose geometric normal cross(p1 - p0, p2 - p0) points toward
	/// the light (dot > 0 with the ray's direction, which runs from the receiver toward the light). DXR reports a triangle front-facing when its vertices
	/// appear clockwise from the ray origin in a left-handed system, i.e. dot(cross(p1 - p0, p2 - p0), direction) < 0. So the counted sheet is the
	/// one met from its BACK face. Fixed by the GPU test tools\sheet_facing_test (CandidateTriangleFrontFace on the real driver), not by this comment;
	/// Visibility.hlsli kSheetCountFront must equal this value.
	inline constexpr bool kSheetCountFrontFace = false;
	/// The CPU form of the facing rule (the reference's): this sheet counts for a ray in direction a_dir.
	inline bool SheetCounts(const float a_p0[3], const float a_p1[3], const float a_p2[3], const float a_dir[3])
	{
		const float e1[3] = { a_p1[0] - a_p0[0], a_p1[1] - a_p0[1], a_p1[2] - a_p0[2] };
		const float e2[3] = { a_p2[0] - a_p0[0], a_p2[1] - a_p0[1], a_p2[2] - a_p0[2] };
		const float n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
		return n[0] * a_dir[0] + n[1] * a_dir[1] + n[2] * a_dir[2] > 0.0f;
	}

	// (fix54m F2) World cut-out shapes: a double-sided cloth made of a duplicated, flipped sheet (a market canopy: WRMarketStand01:40, 120 + 120
	// triangles, partners with identical texcoords and gaps of 0 - 0.6 u). The same identity as PairSheets (D-1: the same three texcoords, opposite
	// winding) without bone weights, and with the gap MEASURED (Euclidean, the largest corner distance of a pair) instead of fixed: the shape's g is
	// the largest gap of its pairs, capped at kWorldSheetGapCap. Stored in the top byte of every triangle's last packed texcoord word of the shape
	// (RayOrigin.hlsli RO_SHEET_SKIP): kWorldSheetByteBase.. 255 = 0 .. cap; 0 = not a two-sheet shape. The character sheet states 0 - 2 use that
	// byte on character records only; world records never had it (PackAlphaCorners writes the vertex alphas in bits 0 - 23).
	inline constexpr float kWorldSheetGapCap = 1.0f;
	inline constexpr std::uint32_t kWorldSheetByteBase = 3u;

	struct WorldSheetResult
	{
		std::uint32_t paired = 0;  // triangles with a flipped partner
		float gap = 0.0f;          // the largest partner distance (units), <= cap; meaningful when paired > 0
	};

	/// a_positions: xyz per vertex; a_indices: 3 per triangle; a_packed: PackAlphaCorners' output (4 words per triangle: uv0, uv1, uv2, alphas).
	inline WorldSheetResult PairWorldSheets(const std::vector<float>& a_positions, const std::vector<std::uint32_t>& a_indices, const std::vector<std::uint32_t>& a_packed,
		float a_cap = kWorldSheetGapCap)
	{
		WorldSheetResult out;
		const std::size_t triangles = a_indices.size() / 3;
		const std::size_t vertices = a_positions.size() / 3;
		if (triangles == 0 || a_packed.size() != triangles * 4 || !(a_cap > 0.0f))
			return out;
		auto valid = [&](std::size_t a_t) {
			for (int c = 0; c < 3; ++c)
				if (a_indices[a_t * 3 + c] >= vertices)
					return false;
			return true;
		};
		auto pos = [&](std::size_t a_t, int a_c) { return a_positions.data() + static_cast<std::size_t>(a_indices[a_t * 3 + a_c]) * 3; };
		auto uvWord = [&](std::size_t a_t, int a_c) { return a_packed[a_t * 4 + a_c]; };
		auto uvKey = [&](std::size_t a_t) {
			std::array<std::uint32_t, 3> w = { uvWord(a_t, 0), uvWord(a_t, 1), uvWord(a_t, 2) };
			std::sort(w.begin(), w.end());
			return detail::Mix(w[0] ^ detail::Mix(w[1] ^ detail::Mix(w[2] ^ 0x9E3779B97F4A7C15ull)));
		};
		auto cellOf = [&](std::size_t a_t, int o_cell[3]) {
			for (int k = 0; k < 3; ++k)
				o_cell[k] = static_cast<int>(std::floor((pos(a_t, 0)[k] + pos(a_t, 1)[k] + pos(a_t, 2)[k]) / (3.0f * a_cap)));
		};
		auto key = [&](std::uint64_t a_uv, const int a_cell[3]) {
			return detail::Mix(a_uv ^ detail::Mix(static_cast<std::uint32_t>(a_cell[0]) ^ (std::uint64_t(static_cast<std::uint32_t>(a_cell[1])) << 21) ^
												 (std::uint64_t(static_cast<std::uint32_t>(a_cell[2])) << 42)));
		};
		std::vector<std::uint64_t> uvKeys(triangles, 0);
		std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> buckets;
		buckets.reserve(triangles);
		for (std::size_t t = 0; t < triangles; ++t) {
			if (!valid(t))
				continue;
			uvKeys[t] = uvKey(t);
			int cell[3];
			cellOf(t, cell);
			buckets[key(uvKeys[t], cell)].push_back(static_cast<std::uint32_t>(t));
		}
		// The opposite-winding match with the smallest gap (an odd permutation of the corners with the same texcoords).
		auto flippedGap = [&](std::uint32_t a_a, std::uint32_t a_b) {
			float best = 1e30f;
			for (std::size_t p = 3; p < detail::kPerms.size(); ++p) {
				const auto& perm = detail::kPerms[p];
				float gap = 0.0f;
				bool ok = true;
				for (int c = 0; c < 3 && ok; ++c) {
					ok = uvWord(a_a, c) == uvWord(a_b, perm[c]);
					if (ok) {
						const float* pa = pos(a_a, c);
						const float* pb = pos(a_b, perm[c]);
						const float dx = pa[0] - pb[0], dy = pa[1] - pb[1], dz = pa[2] - pb[2];
						gap = std::max(gap, std::sqrt(dx * dx + dy * dy + dz * dz));
					}
				}
				if (ok && std::isfinite(gap))
					best = std::min(best, gap);
			}
			return best;
		};
		for (std::uint32_t a = 0; a < triangles; ++a) {
			if (!valid(a))
				continue;
			int cell[3];
			cellOf(a, cell);
			float best = 1e30f;
			for (int dz = -1; dz <= 1; ++dz)
				for (int dy = -1; dy <= 1; ++dy)
					for (int dx = -1; dx <= 1; ++dx) {
						const int c[3] = { cell[0] + dx, cell[1] + dy, cell[2] + dz };
						const auto it = buckets.find(key(uvKeys[a], c));
						if (it == buckets.end())
							continue;
						for (const std::uint32_t b : it->second)
							if (b != a && uvKeys[b] == uvKeys[a])
								best = std::min(best, flippedGap(a, b));
					}
			if (best <= a_cap) {
				++out.paired;
				out.gap = std::max(out.gap, best);
			}
		}
		return out;
	}

	/// The byte RO_SHEET_SKIP reads (0: not a two-sheet shape).
	inline std::uint32_t WorldSheetByte(const WorldSheetResult& a_result, float a_cap = kWorldSheetGapCap)
	{
		if (a_result.paired == 0)
			return 0u;
		const float f = std::clamp(a_result.gap / a_cap, 0.0f, 1.0f);
		return kWorldSheetByteBase + static_cast<std::uint32_t>(std::ceil(f * static_cast<float>(255u - kWorldSheetByteBase)));
	}

	/// Writes the byte into every triangle of PackAlphaCorners' output (the vertex alphas keep bits 0 - 23).
	inline void WriteWorldSheetByte(std::vector<std::uint32_t>& io_packed, std::uint32_t a_byte)
	{
		for (std::size_t t = 0; t + 3 < io_packed.size(); t += 4)
			io_packed[t + 3] = (io_packed[t + 3] & 0x00FFFFFFu) | (a_byte << 24);
	}
}
