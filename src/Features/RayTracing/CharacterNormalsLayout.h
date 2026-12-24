#pragma once
// (53v; S1.2, spec-rt-refactor-2026-12.md section 1.3 / section 3.1) The published skinned-normals buffer ("character normals"): its layout,
// for the C++ owner (Backend::CharacterNormals, BackendNormals.cpp) and every reader. The HLSL side (Shaders/CharacterNormals.hlsli) follows
// these numbers; specs\spec-batch53v.md "Scene: skinned normals buffer" is the long description.
//
// Records (one default-heap raw buffer, rewritten every frame for the merged characters in the TLAS, TLAS order):
//   kRecordBytes per triangle = uint4 (n0, n1, n2, nf): the corners' skinned vertex normals in index order and the face normal (turned to the
//   corner normals' side), octahedral snorm16 x 2 each (x low 16 bits, y high); then uint4 (half2 (e01, e02), half2 (e10, e12), half2 (e20, e21),
//   0) with eij = dot(p_j - p_i, n_i), the corner tangent-plane heights of Hanika's shading-point offset. Positions and normals are in
//   camera-relative world axes (character instances have identity rotation).
// Table (per frame and command context, raw upload buffer, uint2 entries):
//   [0] = (first character TLAS instance, character instance count); then per character instance in TLAS order (first member entry, member
//   count), 0xFFFFFFFF = none (an alpha-tested own-BLAS shape); then per member geometry (first record, triangle count),
//   0 triangles = none (a shape without normals, not skinned yet).
// Lookup from a hit (instance, geometry, primitive): h = table[0]; valid if h.x <= inst < h.x + h.y; e = table[1 + inst - h.x]; valid if
//   e.x != 0xFFFFFFFF && geom < e.y; m = table[e.x + geom]; valid if prim < m.y; the record at byte (m.x + prim) x kRecordBytes.
// (U1-1) Deformation versions, in the same table between the instance entries and the member entries (a reader of the records alone never
//   meets them: it follows e.x): table[1 + h.y] = (this frame's producer frame, flags: kVersionFlagAssumed); table[2 + h.y] = (the largest
//   deformation bound published this frame as float bits, (54r F1) the largest weight term published as float bits): how far a reader must
//   search; then per character instance in
//   TLAS order (first version entry, geometries) -- EVERY character instance has one, also an alpha-tested own-BLAS shape;
//   then per geometry kVersionWords words = (pose frame, morph frame, (54r F3) the deformation bound -- pose and morph -- as float bits or
//   kVersionNoBound, first record + 1 of a cut-out shape with a BLAS of its own -- 0: none; a merged member's records are in its member entry --
//   in the low 22 bits, (F2-D) the geometry's skin bit (bit 22: ShapeClassify IsSkinMaterial) and (54r F1) the weight term's code in the high 9: Shaders/CharVersionRule.hlsli): the frames the
//   pose and the rest positions (morph) of the geometry AS THE TRACED BLAS HOLDS IT belong to, and for a pose that is not this frame's the
//   upper bound of any vertex's distance from this frame's pose. Frame 0 = unknown. The one writer of a shape's version is the skinning
//   dispatch (Backend::RecordSkinning); Backend::PublishedVersion decides what a reader is told.
// Version lookup from a hit (instance, geometry): h as above; v = table[3 + h.y + inst - h.x]; valid if geom < v.y; the words at entry
//   v.x + geom x (kVersionWords / 2). Current / bounded: Shaders/CharVersionRule.hlsli (54r F3: a bound, the morph frame current or not).
// Binding: two ranges of the reader's descriptor table at the staged slots Backend::kDynPointCharSurf (records) / kDynPointCharTable (table):
//   no root DWORD. Null views when not made this frame (reads 0: no character).

#include <algorithm>
#include <bit>
#include <cstdint>
#include <numeric>
#include <vector>

#include "Shaders/CharVersionRule.hlsli"  // (54r F1 / F3) the version entry's rule and codes, one text for the shaders and here

namespace CharacterNormalsLayout
{
	inline constexpr std::uint64_t kRecordBytes = 32;           // per triangle
	inline constexpr std::uint64_t kMaxRecords = (4ull << 20) - 2;  // 128 MB at most; past it: no shape more (Backend::CreateSkinShape). (F2-D) first record + 1 fits 22 bits (the skin bit above it)
	inline constexpr std::uint64_t kMinCapacity = 128 * 1024;   // the record buffer grows in powers of two from here
	/// The buffer's records for a frame that needs a_records: a power of two, at most kMaxRecords.
	[[nodiscard]] constexpr std::uint64_t CapacityFor(std::uint64_t a_records) { return std::min(std::bit_ceil(std::max(a_records, kMinCapacity)), kMaxRecords); }
	/// Which of a frame's shapes get their records when the buffer holds a_capacity: by rank, the first ones in order, up to the first that does not fit.
	/// a_jobs: { rank, count, base, fits }; base and fits are written.
	template <class Jobs>
	void ServeInOrder(Jobs& io_jobs, std::uint64_t a_capacity)
	{
		std::vector<std::uint32_t> order(io_jobs.size());
		std::iota(order.begin(), order.end(), 0u);
		std::stable_sort(order.begin(), order.end(), [&](std::uint32_t a, std::uint32_t b) { return io_jobs[a].rank < io_jobs[b].rank; });
		std::uint64_t used = 0;
		bool full = false;
		for (const std::uint32_t at : order) {
			auto& job = io_jobs[at];
			full = full || used + job.count > a_capacity;
			job.fits = !full;
			job.base = full ? 0u : static_cast<std::uint32_t>(used);
			used += full ? 0u : job.count;
		}
	}
	inline constexpr std::uint32_t kVersionWords = 4;             // (U1-1) per geometry: pose frame, morph frame, pose bound (float bits), cut-out first record + 1
	inline constexpr std::uint32_t kVersionNoBound = 0xFFFFFFFFu; // (U1-1) no bound for a pose that is not this frame's
	inline constexpr std::uint32_t kVersionFlagAssumed = 1u;      // (U1-1) the versions are a recording's assumption (BackendRecord), not the producer's
	static_assert(kVersionNoBound == CHAR_VERSION_NO_BOUND);
	static_assert(kMaxRecords + 1 <= CHAR_VERSION_RECORD_MASK, "(54r F1 / F2-D) a cut-out's first record + 1 must fit below the skin bit and the weight code");

	/// (54r F1) The weight term's 9-bit code (CharVersionRule.hlsli), rounded up: the decoded value is never below a_weightErr (up to 7.5).
	inline std::uint32_t WeightCode(float a_weightErr)
	{
		if (!(a_weightErr > 0.0f))
			return 0u;
		const std::uint32_t bits = std::bit_cast<std::uint32_t>(std::min(a_weightErr, 7.5f));
		const std::int64_t code = static_cast<std::int64_t>((static_cast<std::uint64_t>(bits) + (1u << 19) - 1u) >> 19) - CHAR_WEIGHT_CODE_BIAS;
		return static_cast<std::uint32_t>(std::clamp<std::int64_t>(code, 1, CHAR_WEIGHT_CODE_MAX));
	}
	/// (54r F1) The value a reader takes from a code (the shaders: CharVersionAt, the same bits).
	inline float WeightDecode(std::uint32_t a_code)
	{
		return a_code == 0u ? 0.0f : std::bit_cast<float>((a_code + CHAR_WEIGHT_CODE_BIAS) << 19);
	}
}
