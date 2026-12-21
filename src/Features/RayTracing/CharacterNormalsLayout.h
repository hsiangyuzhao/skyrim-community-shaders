#pragma once
// (53v; S1.2, spec-rt-refactor-2026-12.md section 1.3 / section 3.1) The published skinned-normals buffer ("character normals"): its layout,
// for the C++ owner (Backend::CharacterNormals, BackendNormals.cpp) and every reader. The HLSL side (Shaders/CharacterNormals.hlsli) follows
// these numbers; specs\spec-batch53v.md "Scene: skinned normals buffer" is the long description.
//
// Records (one default-heap raw buffer, rewritten every frame for the merged characters in the TLAS, TLAS order):
//   kRecordBytes per triangle = uint4 (n0, n1, n2, nf): the corners' skinned vertex normals in index order and the face normal (turned to the
//   corner normals' side), octahedral snorm16 x 2 each (x low 16 bits, y high); then uint4 (half2 (e01, e02), half2 (e10, e12), half2 (e20, e21),
//   s) with eij = dot(p_j - p_i, n_i), the corner tangent-plane heights of Hanika's shading-point offset, and (F6-2) s the triangle's longest
//   edge as float bits (Shaders/CharVersionRule.hlsli CHAR_RECORD_SCALE_WORD; 0 not finite). Positions and normals are in
//   camera-relative world axes (character instances have identity rotation).
// Table (per frame and command context, raw upload buffer, uint2 entries):
//   [0] = (first character TLAS instance, character instance count); then per character instance in TLAS order (first member entry, member
//   count), kNoEntry = none (an alpha-tested own-BLAS shape, a held merged BLAS); then per member geometry (first record, triangle count),
//   0 triangles = none (a shape without normals, not skinned yet).
// Lookup from a hit (instance, geometry, primitive): h = table[0]; valid if h.x <= inst < h.x + h.y; e = table[1 + inst - h.x]; valid if
//   e.x != kNoEntry && geom < e.y; m = table[e.x + geom]; valid if prim < m.y; the record at byte (m.x + prim) x kRecordBytes.
// (U1-1) Deformation versions, in the same table between the instance entries and the member entries (a reader of the records alone never
//   meets them: it follows e.x): table[1 + h.y] = (this frame's producer frame, flags: kVersionFlagAssumed); table[2 + h.y] = (the largest
//   deformation bound published this frame as float bits, (54r F1) the largest weight term published as float bits): how far a reader must
//   search; then per character instance in
//   TLAS order (first version entry, geometries) -- EVERY character instance has one, also an alpha-tested own-BLAS shape and a held merged
//   BLAS; then per geometry kVersionWords words = (pose frame, morph frame, (54r F3) the deformation bound -- pose and morph -- as float bits or
//   kVersionNoBound, first record + 1 of a cut-out shape with a BLAS of its own -- 0: none; a merged member's records are in its member entry --
//   in the low 22 bits, (F2-D) the geometry's skin bit (bit 22: ShapeClassify IsSkinMaterial) and (54r F1) the weight term's code in the high 9: Shaders/CharVersionRule.hlsli; (F6-2) the geometry's flags -- CHAR_VERSION_HEAD_SKIN_BIT: head skin --; 0): the frames the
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

#include "Shaders/CharVersionRule.hlsli"  // (54r F1 / F3) the version entry's rule and codes, one text for the shaders and here

namespace CharacterNormalsLayout
{
	inline constexpr std::uint64_t kRecordBytes = 32;           // per triangle
	inline constexpr std::uint64_t kMaxRecords = (4ull << 20) - 2;  // 128 MB at most; past it: no records this frame. (F2-D) first record + 1 fits 22 bits (the skin bit above it)
	inline constexpr std::uint64_t kMinCapacity = 128 * 1024;   // the record buffer grows in powers of two from here
	inline constexpr std::uint32_t kTableEntryWords = 2;        // uint2
	inline constexpr std::uint32_t kNoEntry = 0xFFFFFFFFu;      // an instance without member entries
	inline constexpr std::uint32_t kNormalWord[3] = { 0, 1, 2 };  // n0, n1, n2 (octahedral snorm16 x 2)
	inline constexpr std::uint32_t kFaceNormalWord = 3;           // nf
	inline constexpr std::uint32_t kHeightsByte = 16;             // the second uint4 (half2 corner heights)
	inline constexpr std::uint32_t kVersionWords = 6;             // (U1-1) per geometry: pose frame, morph frame, pose bound (float bits), cut-out first record + 1; (F6-2) flags, 0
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
