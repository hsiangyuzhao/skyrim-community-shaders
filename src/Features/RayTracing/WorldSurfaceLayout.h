#pragma once
// (fix54m F4) The world surface records: the smooth surface of an opaque world BLAS for the new rules' world-receiver smooth start
// ("New Rules: Ray Start: Smooth Start on World Surfaces"; RayOrigin.hlsli RoSmoothStart). Hanika 2021, "Hacking the Shadow Terminator"
// (Ray Tracing Gems II ch. 4); Cycles' shadow_ray_smooth_surface_offset: the shading point lifted onto the curved surface the vertex normals
// describe, the shadow ray started there with the own triangle excluded (Cycles' ray self primitive).
//
// One block per opaque BLAS whose captured vertex normals (ChunkGeometry::normals) make at least one triangle curved, written once at
// CreateBlas into the world surface buffer (Backend::worldSurf_, 16-byte units, a range per BLAS for its life):
//   words 0 - 3   header: triangles, mask entries (ceil(triangles / 32)), first record (16-byte units from the block start), records
//   then          per 32 triangles uint2 (bits: the triangle has a record, prefix: records before this entry)
//   then          from the first record, kRecordBytes per curved triangle in triangle order: the character record format
//                 (CharacterNormalsLayout.h): uint4 (n0, n1, n2, nf) octahedral snorm16 x 2 (x low 16 bits), the corners' vertex normals and
//                 the face normal turned to their side; uint4 (half2 (e01, e02), half2 (e10, e12), half2 (e20, e21), 0) with
//                 eij = dot(p_j - p_i, n_i). Object (BLAS) space.
// A triangle without a record is flat (every corner normal within kFlatCos of the face normal: its smooth surface is its plane) or has no
// usable normal. Per frame, one uint per TLAS instance (Backend StageWorldSurf, t9 sun / t16 points): the block's first 16-byte unit + 1,
// 0 = none (characters, cut-outs, two-sided shapes, terrain, BLASes without normals).

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace WorldSurfaceLayout
{
	inline constexpr std::uint32_t kRecordBytes = 32;
	inline constexpr std::uint32_t kHeaderWords = 4;
	inline constexpr float kFlatCos = 0.9999f;  // about 0.8 degrees: closer to the face normal = flat (no lift: Hanika's offset is 0 there)
	inline constexpr double kLiftFraction = 0.005;  // a corner below a neighbour's tangent plane by more than this x the edge: a lift (8-bit normals: ~0.4 degree noise)

	/// An octahedral snorm16 x 2 normal (CharacterNormals.hlsli OctDecode's inverse, as SkinCharactersCS OctEncode). 0 = no normal.
	inline std::uint32_t OctEncode(float a_x, float a_y, float a_z)
	{
		const float l = std::abs(a_x) + std::abs(a_y) + std::abs(a_z);
		if (!(l > 1e-6f))
			return 0u;
		float x = a_x / l, y = a_y / l;
		if (a_z < 0.0f) {
			const float ox = (1.0f - std::abs(y)) * (x >= 0.0f ? 1.0f : -1.0f);
			const float oy = (1.0f - std::abs(x)) * (y >= 0.0f ? 1.0f : -1.0f);
			x = ox;
			y = oy;
		}
		const auto q = [](float v) { return static_cast<std::uint32_t>(static_cast<std::uint16_t>(static_cast<std::int16_t>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)))); };
		return q(x) | (q(y) << 16);
	}
	inline void OctDecode(std::uint32_t a_p, float o_n[3])
	{
		const float ex = static_cast<float>(static_cast<std::int16_t>(a_p & 0xFFFFu)) / 32767.0f;
		const float ey = static_cast<float>(static_cast<std::int16_t>(a_p >> 16)) / 32767.0f;
		float n[3] = { ex, ey, 1.0f - std::abs(ex) - std::abs(ey) };
		const float t = std::max(-n[2], 0.0f);
		n[0] += n[0] >= 0.0f ? -t : t;
		n[1] += n[1] >= 0.0f ? -t : t;
		const float l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
		for (int i = 0; i < 3; ++i)
			o_n[i] = l > 0.0f ? n[i] / l : 0.0f;
	}
	inline std::uint32_t Half(float a_v)
	{
		// IEEE half, round to nearest (the heights are small: no denormal care needed beyond flushing).
		std::uint32_t f;
		std::memcpy(&f, &a_v, 4);
		const std::uint32_t sign = (f >> 16) & 0x8000u;
		const std::int32_t e = static_cast<std::int32_t>((f >> 23) & 0xFFu) - 127 + 15;
		std::uint32_t m = f & 0x7FFFFFu;
		if (e <= 0)
			return sign;
		if (e >= 31)
			return sign | 0x7BFFu;  // clamp to the largest finite half
		std::uint32_t h = sign | (static_cast<std::uint32_t>(e) << 10) | (m >> 13);
		if ((m & 0x1FFFu) > 0x1000u || ((m & 0x1FFFu) == 0x1000u && (h & 1u)))
			++h;
		return h;
	}

	struct BlockStats
	{
		std::uint32_t triangles = 0, records = 0;
		std::uint32_t noLift = 0;  // curved but never lifted (concave): no record
	};

	/// The block of one BLAS (words, a multiple of 4), empty when no triangle is curved or the normals do not match the vertices.
	/// a_normals: one octahedral word per vertex (0 = none), in the positions' space.
	inline std::vector<std::uint32_t> BuildBlock(const std::vector<float>& a_positions, const std::vector<std::uint32_t>& a_indices, const std::vector<std::uint32_t>& a_normals,
		BlockStats* o_stats = nullptr)
	{
		std::vector<std::uint32_t> out;
		const std::size_t vertices = a_positions.size() / 3;
		const std::uint32_t triangles = static_cast<std::uint32_t>(a_indices.size() / 3);
		if (triangles == 0 || a_normals.size() != vertices)
			return out;
		const std::uint32_t entries = (triangles + 31) / 32;
		const std::uint32_t maskWords = entries * 2;
		const std::uint32_t recordUnit = (kHeaderWords + maskWords + 3) / 4;  // 16-byte units
		std::vector<std::uint32_t> mask(maskWords, 0u);
		std::vector<std::uint32_t> records;
		std::uint32_t count = 0;
		for (std::uint32_t t = 0; t < triangles; ++t) {
			if ((t & 31u) == 0)
				mask[(t >> 5) * 2 + 1] = count;
			std::uint32_t c[3];
			bool ok = true;
			for (int k = 0; k < 3; ++k) {
				c[k] = a_indices[static_cast<std::size_t>(t) * 3 + k];
				ok = ok && c[k] < vertices && a_normals[c[k]] != 0u;
			}
			if (!ok)
				continue;
			double p[3][3], n[3][3];
			for (int k = 0; k < 3; ++k) {
				float nf[3];
				OctDecode(a_normals[c[k]], nf);
				for (int a = 0; a < 3; ++a) {
					p[k][a] = a_positions[static_cast<std::size_t>(c[k]) * 3 + a];
					n[k][a] = nf[a];
				}
			}
			const double e1[3] = { p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2] };
			const double e2[3] = { p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2] };
			double f[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
			const double fl = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
			if (!(fl > 1e-12))
				continue;  // degenerate
			for (double& v : f)
				v /= fl;
			double side = 0.0;
			for (int k = 0; k < 3; ++k)
				side += f[0] * n[k][0] + f[1] * n[k][1] + f[2] * n[k][2];
			if (side < 0.0)
				for (double& v : f)
					v = -v;
			bool flat = true;
			for (int k = 0; k < 3; ++k)
				flat = flat && f[0] * n[k][0] + f[1] * n[k][1] + f[2] * n[k][2] >= kFlatCos;
			if (flat)
				continue;
			// No lift anywhere on it: every neighbour corner lies on or above each corner's tangent plane (concave or flat within the 8-bit normals'
			// noise, kLiftFraction of the edge). Hanika's P' is then P itself, and the restarted ray would leave below its own plane into the
			// surface behind it (blocked there): the shadow stays, as without a record. Only convex (or saddle) triangles get one.
			bool lifts = false;
			for (int i = 0; i < 3; ++i)
				for (int j = 0; j < 3; ++j) {
					if (i == j)
						continue;
					const double d[3] = { p[j][0] - p[i][0], p[j][1] - p[i][1], p[j][2] - p[i][2] };
					const double len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
					lifts = lifts || d[0] * n[i][0] + d[1] * n[i][1] + d[2] * n[i][2] < -kLiftFraction * len;
				}
			if (!lifts) {
				if (o_stats)
					++o_stats->noLift;
				continue;
			}
			mask[(t >> 5) * 2] |= 1u << (t & 31u);
			++count;
			auto height = [&](int i, int j) {
				return static_cast<float>((p[j][0] - p[i][0]) * n[i][0] + (p[j][1] - p[i][1]) * n[i][1] + (p[j][2] - p[i][2]) * n[i][2]);
			};
			records.push_back(a_normals[c[0]]);
			records.push_back(a_normals[c[1]]);
			records.push_back(a_normals[c[2]]);
			records.push_back(OctEncode(static_cast<float>(f[0]), static_cast<float>(f[1]), static_cast<float>(f[2])));
			records.push_back(Half(height(0, 1)) | (Half(height(0, 2)) << 16));
			records.push_back(Half(height(1, 0)) | (Half(height(1, 2)) << 16));
			records.push_back(Half(height(2, 0)) | (Half(height(2, 1)) << 16));
			records.push_back(0u);
		}
		if (o_stats) {
			o_stats->triangles = triangles;
			o_stats->records = count;
		}
		if (count == 0)
			return out;
		out.assign(static_cast<std::size_t>(recordUnit) * 4, 0u);
		out[0] = triangles;
		out[1] = entries;
		out[2] = recordUnit;
		out[3] = count;
		std::copy(mask.begin(), mask.end(), out.begin() + kHeaderWords);
		out.insert(out.end(), records.begin(), records.end());
		return out;
	}
}
