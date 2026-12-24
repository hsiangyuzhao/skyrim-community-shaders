#pragma once

// (54o E2c) The one builder of character vertex normals (contract "角色顶点法线单一实现", user 2026-12-19). Every character part's normals
// are made here: at capture (RayTracingCharacterCore::CaptureSkin) and, for a face part whose normals follow its expressions, on every rest
// update (Backend::UpdateSkinRestBody, Sync Faces Every Frame / Update in Place). (54o E2d) The rule itself (the area-weighted sum, the
// crease test, the seeds, the normalising and the sign) is Shaders/VertexNormalRule.hlsli, compiled here and by SkinTessCS TESS_NORMALS, which
// recomputes a smoothed head's dense mesh with it over these clusters (one rule, two execution sites; contract clause 4, 2026-12-20).
//
// The rule: each vertex's own fan (the sum of cross(p1 - p0, p2 - p0) over its triangles, area-weighted), coincident vertices welded by
// position (round(x * 100)), the welded sum normalised, turned outward on the whole (the sum of n . (p - centre) positive).
//   Rule::Crease: each welded point split into clusters by the offline reference's 60 degree crease angle (spec-s03 section 2.3; Boubekeur &
//     Alexa 2008: coincident vertices on one side of a crease share one normal, crack-free, sharper edges stay hard), greedy seeds in vertex
//     order; a vertex with a degenerate fan never seeds a cluster (it joins its point's first cluster, or one of its own when the point has
//     none). Face parts (Characters: Face Normals Follow Expressions on): the vanilla mouth corner, five coincident vertices of the outer lips
//     and the inner mouth folding back (their own normals up to 170 degrees apart), keeps its fold.
//   Rule::Weld: no crease (the 54n rule; the parts' authored vertex normals, when the mesh has them, are taken as they are).
//   Corners (WorldSurfaceLayout::BuildBlock, opaque world meshes): Crease with every triangle corner as a vertex of its own, so an edge whose
//     two sides share a vertex splits too; the normals keep the winding's side (a room's walls face inwards: no outward test).
// The clusters are made once from the capture positions (Topology) and kept; the normals are made from any later positions with them.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include "OctNormalCpu.h"  // the one encoder of this format (on unit vectors, as here, equal to the 54n CharacterCore one)
#include "Shaders/VertexNormalRule.hlsli"  // (54o E2d) the rule itself, shared with SkinTessCS (HLSL)

namespace RayTracingVertexNormals
{
	/// (54o E2c) What a face part is, in one place: a head part (ShapeClassify kPartHead, whatever its vertex data: skinned or rigid, morphed
	/// read or not) or any part whose morphed positions were read at capture (what Sync Faces Every Frame follows: eyes, mouth, brows).
	/// With Characters: Face Normals Follow Expressions on, a face part's normals are made by Rule::Crease (and rebuilt on its rest updates),
	/// and a smoothed head interpolates them (SkinGeometry::kTessRequestFresh); never by Rule::Weld.
	inline bool FacePart(std::uint8_t a_partClass, bool a_dynamic, bool a_morphedRead)
	{
		constexpr std::uint8_t kPartHead = 2;  // RayTracingShapeClass::kPartHead
		return a_partClass == kPartHead || (a_dynamic && a_morphedRead);
	}

	enum class Rule : std::uint8_t
	{
		Weld,    // 54n: welded by position, no crease; authored normals kept
		Crease,  // welded, split at 60 degrees; always from the positions
	};

	/// Positions: a_vertices entries of 3 floats every a_strideFloats floats.
	struct Positions
	{
		const float* base = nullptr;
		std::size_t strideFloats = 3;
		[[nodiscard]] const float* operator()(std::uint32_t a_v) const { return base + static_cast<std::size_t>(a_v) * strideFloats; }
	};

	/// Each vertex's cluster (clusters = count); splits: welded points cut into two or more clusters.
	struct Topology
	{
		std::vector<std::uint32_t> cluster;
		std::uint32_t clusters = 0;
		std::uint32_t splits = 0;
		[[nodiscard]] bool Valid() const { return !cluster.empty(); }
	};

	namespace R = RayTracingVertexNormalRule;
	inline R::float3 At(const Positions& a_p, std::uint32_t a_v)
	{
		const float* p = a_p(a_v);
		return { p[0], p[1], p[2] };
	}

	/// Each vertex's own fan (area-weighted face normals of its triangles, in index order).
	inline void Fans(const Positions& a_p, std::uint32_t a_vertices, const std::vector<std::uint32_t>& a_indices, std::vector<float>& o_fan)
	{
		o_fan.assign(static_cast<std::size_t>(a_vertices) * 3, 0.0f);
		for (std::size_t t = 0; t + 2 < a_indices.size(); t += 3) {
			const R::float3 f = R::VN_FaceWeighted(At(a_p, a_indices[t]), At(a_p, a_indices[t + 1]), At(a_p, a_indices[t + 2]));
			const float g[3] = { f.x, f.y, f.z };
			for (int k = 0; k < 3; ++k)
				for (int c3 = 0; c3 < 3; ++c3)
					o_fan[static_cast<std::size_t>(a_indices[t + k]) * 3 + c3] += g[c3];
		}
	}

	/// The point each vertex is welded to (round(x * 100) on each axis), numbered in vertex order; returns their count.
	inline std::uint32_t WeldPoints(const Positions& a_p, std::uint32_t a_vertices, std::vector<std::uint32_t>& o_point)
	{
		using Cell = std::array<std::int32_t, 3>;
		using OctNormalCpu::Round;
		o_point.resize(a_vertices);
		std::size_t slots = 16;
		while (slots < static_cast<std::size_t>(a_vertices) * 2)
			slots *= 2;
		std::vector<std::uint32_t> table(slots, UINT32_MAX);  // the points by their cell (open addressing)
		std::vector<Cell> cells;
		cells.reserve(a_vertices);
		for (std::uint32_t v = 0; v < a_vertices; ++v) {
			const float* p = a_p(v);
			const Cell cell{ Round(p[0] * 100.0f), Round(p[1] * 100.0f), Round(p[2] * 100.0f) };
			std::uint64_t h = static_cast<std::uint64_t>(cell[0]) * 0x9E3779B97F4A7C15ull ^ static_cast<std::uint64_t>(cell[1]) * 0xC2B2AE3D27D4EB4Full ^
			                  static_cast<std::uint64_t>(cell[2]) * 0x165667B19E3779F9ull;
			h ^= h >> 32;
			std::size_t i = static_cast<std::size_t>(h) & (slots - 1);
			while (table[i] != UINT32_MAX && cells[table[i]] != cell)
				i = (i + 1) & (slots - 1);
			if (table[i] == UINT32_MAX) {
				table[i] = static_cast<std::uint32_t>(cells.size());
				cells.push_back(cell);
			}
			o_point[v] = table[i];
		}
		return static_cast<std::uint32_t>(cells.size());
	}

	/// Splits each welded point (io_topo.cluster on entry: the vertices' points) into its crease clusters. a_fan(v): the vertex's own fan.
	template <class Fan>
	void SplitCreases(std::uint32_t a_points, Topology& io_topo, const Fan& a_fan)
	{
		const std::uint32_t vertices = static_cast<std::uint32_t>(io_topo.cluster.size());
		std::vector<std::uint32_t> first(static_cast<std::size_t>(a_points) + 1, 0u), members(vertices);  // the points' vertices, in vertex order
		for (const std::uint32_t p : io_topo.cluster)
			++first[static_cast<std::size_t>(p) + 1];
		for (std::uint32_t p = 0; p < a_points; ++p)
			first[static_cast<std::size_t>(p) + 1] += first[p];
		{
			auto next = first;
			for (std::uint32_t v = 0; v < vertices; ++v)
				members[next[io_topo.cluster[v]]++] = v;
		}
		std::uint32_t clusters = 0;
		std::vector<std::uint32_t> degenerate;
		std::vector<R::float3> seeds;
		for (std::uint32_t p = 0; p < a_points; ++p) {
			seeds.clear();
			degenerate.clear();
			for (std::uint32_t m = first[p]; m < first[static_cast<std::size_t>(p) + 1]; ++m) {
				const std::uint32_t v = members[m];
				const R::float3 n = a_fan(v);
				if (!R::VN_CanSeed(n)) {
					degenerate.push_back(v);  // never a seed
					continue;
				}
				std::uint32_t found = 0;
				while (found < seeds.size() && !R::VN_SameSide(n, seeds[found]))
					++found;
				if (found == seeds.size())
					seeds.push_back(n);
				io_topo.cluster[v] = clusters + found;
			}
			for (const std::uint32_t v : degenerate)
				io_topo.cluster[v] = clusters;  // the point's first cluster (its own when no vertex of the point has a fan)
			clusters += std::max<std::uint32_t>(static_cast<std::uint32_t>(seeds.size()), degenerate.empty() ? 0u : 1u);
			io_topo.splits += seeds.size() > 1 ? 1u : 0u;
		}
		io_topo.clusters = clusters;
	}

	/// The clusters from the capture positions.
	inline Topology MakeTopology(const Positions& a_p, std::uint32_t a_vertices, const std::vector<std::uint32_t>& a_indices, Rule a_rule)
	{
		Topology topo;
		const std::uint32_t points = WeldPoints(a_p, a_vertices, topo.cluster);
		if (a_rule != Rule::Crease) {
			topo.clusters = points;
			return topo;
		}
		std::vector<float> fan;
		Fans(a_p, a_vertices, a_indices, fan);
		SplitCreases(points, topo, [&](std::uint32_t a_v) { return At(Positions{ fan.data(), 3 }, a_v); });
		return topo;
	}

	/// The normals of a world mesh by triangle corner, in index order: normal[cluster[corner]] (length 1, the winding's side; 0 where only degenerate
	/// triangles meet).
	struct CornerNormals
	{
		std::vector<std::uint32_t> cluster;
		std::vector<R::float3> normal;
	};
	/// Rule::Crease with every corner a vertex of its own, its fan its triangle's.
	inline CornerNormals BuildCorners(const Positions& a_p, std::uint32_t a_vertices, const std::vector<std::uint32_t>& a_indices)
	{
		const std::uint32_t corners = static_cast<std::uint32_t>(a_indices.size() / 3 * 3);
		std::vector<R::float3> face(corners / 3);
		std::vector<std::uint32_t> point;
		const std::uint32_t points = WeldPoints(a_p, a_vertices, point);
		Topology topo;
		topo.cluster.resize(corners);
		for (std::uint32_t c = 0; c < corners; c += 3) {
			for (std::uint32_t k = 0; k < 3; ++k)
				topo.cluster[c + k] = point[a_indices[c + k]];
			face[c / 3] = R::VN_FaceWeighted(At(a_p, a_indices[c]), At(a_p, a_indices[c + 1]), At(a_p, a_indices[c + 2]));
		}
		SplitCreases(points, topo, [&](std::uint32_t a_c) { return face[a_c / 3]; });
		CornerNormals out;
		out.normal.assign(topo.clusters, R::float3(0.0f, 0.0f, 0.0f));
		for (std::uint32_t c = 0; c < corners; ++c) {
			R::float3& s = out.normal[topo.cluster[c]];
			const R::float3& f = face[c / 3];
			s = R::float3(s.x + f.x, s.y + f.y, s.z + f.z);
		}
		for (auto& s : out.normal)
			s = R::VN_Normalized(s);
		out.cluster = std::move(topo.cluster);
		return out;
	}

	/// The normals of positions a_p with topology a_topo (one word per vertex). a_authored (Rule::Weld only): the mesh's own normals, 8-bit
	/// x / y / z at a_normalOffset of each a_stride-byte vertex (taken where their length is over 0.5); null = none.
	inline std::vector<std::uint32_t> Build(const Topology& a_topo, Rule a_rule, const Positions& a_p, std::uint32_t a_vertices, const std::vector<std::uint32_t>& a_indices,
		const std::uint8_t* a_authored = nullptr, std::uint32_t a_stride = 0, std::uint32_t a_normalOffset = UINT32_MAX)
	{
		std::vector<float> n(static_cast<std::size_t>(a_vertices) * 3, 0.0f);
		std::vector<std::uint8_t> have(a_vertices, 0);
		std::uint32_t missing = a_vertices;
		if (a_rule == Rule::Weld && a_authored && a_normalOffset != UINT32_MAX && a_normalOffset + 3 <= a_stride) {
			missing = 0;
			for (std::uint32_t v = 0; v < a_vertices; ++v) {
				const std::uint8_t* p = a_authored + static_cast<std::size_t>(v) * a_stride + a_normalOffset;
				const float x = p[0] * (2.0f / 255.0f) - 1.0f, y = p[1] * (2.0f / 255.0f) - 1.0f, z = p[2] * (2.0f / 255.0f) - 1.0f;
				const float len = std::sqrt(x * x + y * y + z * z);
				if (len > 0.5f) {
					n[v * 3 + 0] = x / len;
					n[v * 3 + 1] = y / len;
					n[v * 3 + 2] = z / len;
					have[v] = 1;
				} else
					++missing;
			}
		}
		if (missing > 0) {
			std::vector<float> f;
			Fans(a_p, a_vertices, a_indices, f);
			std::vector<float> welded(static_cast<std::size_t>(a_topo.clusters) * 3, 0.0f);
			for (std::uint32_t v = 0; v < a_vertices; ++v)
				for (int c3 = 0; c3 < 3; ++c3)
					welded[static_cast<std::size_t>(a_topo.cluster[v]) * 3 + c3] += f[static_cast<std::size_t>(v) * 3 + c3];
			// Outward on the whole: the sum of n . (p - centre) over the vertices positive.
			double centre[3] = { 0.0, 0.0, 0.0 };
			for (std::uint32_t v = 0; v < a_vertices; ++v)
				for (int c3 = 0; c3 < 3; ++c3)
					centre[c3] += a_p(v)[c3];
			for (double& c3 : centre)
				c3 /= std::max<std::uint32_t>(a_vertices, 1);
			double outward = 0.0;
			std::vector<float> computed(static_cast<std::size_t>(a_vertices) * 3, 0.0f);
			for (std::uint32_t v = 0; v < a_vertices; ++v) {
				const R::float3 u = R::VN_Normalized(At(Positions{ welded.data(), 3 }, a_topo.cluster[v]));
				if (u.x == 0.0f && u.y == 0.0f && u.z == 0.0f)
					continue;  // degenerate: no normal of its own
				const float uc[3] = { u.x, u.y, u.z };
				for (int c3 = 0; c3 < 3; ++c3) {
					computed[static_cast<std::size_t>(v) * 3 + c3] = uc[c3];
					outward += computed[static_cast<std::size_t>(v) * 3 + c3] * (a_p(v)[c3] - centre[c3]);
				}
			}
			for (std::uint32_t v = 0; v < a_vertices; ++v) {
				if (have[v])
					continue;
				const R::float3 o = R::VN_Oriented(At(Positions{ computed.data(), 3 }, v), outward < 0.0);
				n[static_cast<std::size_t>(v) * 3 + 0] = o.x;
				n[static_cast<std::size_t>(v) * 3 + 1] = o.y;
				n[static_cast<std::size_t>(v) * 3 + 2] = o.z;
			}
		}
		std::vector<std::uint32_t> packed(a_vertices);
		for (std::uint32_t v = 0; v < a_vertices; ++v) {
			const float* p = n.data() + static_cast<std::size_t>(v) * 3;
			if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]) || (p[0] == 0.0f && p[1] == 0.0f && p[2] == 0.0f))
				packed[v] = OctNormalCpu::OctEncode(0.0f, 0.0f, 1.0f);  // unused / degenerate: a valid unit normal (never NaN on the GPU)
			else
				packed[v] = OctNormalCpu::OctEncode(p[0], p[1], p[2]);
		}
		return packed;
	}
}
