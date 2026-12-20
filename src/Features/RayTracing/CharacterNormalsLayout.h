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
//   count), kNoEntry = none (an alpha-tested own-BLAS shape, a held merged BLAS); then per member geometry (first record, triangle count),
//   0 triangles = none (a shape without normals, not skinned yet).
// Lookup from a hit (instance, geometry, primitive): h = table[0]; valid if h.x <= inst < h.x + h.y; e = table[1 + inst - h.x]; valid if
//   e.x != kNoEntry && geom < e.y; m = table[e.x + geom]; valid if prim < m.y; the record at byte (m.x + prim) x kRecordBytes.
// (U1-1) Deformation versions, in the same table between the instance entries and the member entries (a reader of the records alone never
//   meets them: it follows e.x): table[1 + h.y] = (this frame's producer frame, flags: kVersionFlagAssumed); table[2 + h.y] = (the largest
//   pose bound published this frame as float bits, 0): how far a reader must search; then per character instance in
//   TLAS order (first version entry, geometries) -- EVERY character instance has one, also an alpha-tested own-BLAS shape and a held merged
//   BLAS; then per geometry kVersionWords words = (pose frame, morph frame, pose bound as float bits or kVersionNoBound, first record + 1
//   of a cut-out shape with a BLAS of its own -- 0: none; a merged member's records are in its member entry): the frames the
//   pose and the rest positions (morph) of the geometry AS THE TRACED BLAS HOLDS IT belong to, and for a pose that is not this frame's the
//   upper bound of any vertex's distance from this frame's pose. Frame 0 = unknown. The one writer of a shape's version is the skinning
//   dispatch (Backend::RecordSkinning); Backend::PublishedVersion decides what a reader is told.
// Version lookup from a hit (instance, geometry): h as above; v = table[3 + h.y + inst - h.x]; valid if geom < v.y; the words at entry
//   v.x + geom x (kVersionWords / 2). Current: both frames equal table[1 + h.y].x (not 0). Bounded: the morph frame current and a bound.
// Binding: two ranges of the reader's descriptor table at the staged slots Backend::kDynPointCharSurf (records) / kDynPointCharTable (table):
//   no root DWORD. Null views when not made this frame (reads 0: no character).

#include <cstdint>

namespace CharacterNormalsLayout
{
	inline constexpr std::uint64_t kRecordBytes = 32;           // per triangle
	inline constexpr std::uint64_t kMaxRecords = 4ull << 20;    // 128 MB at most; past it: no records this frame
	inline constexpr std::uint64_t kMinCapacity = 128 * 1024;   // the record buffer grows in powers of two from here
	inline constexpr std::uint32_t kTableEntryWords = 2;        // uint2
	inline constexpr std::uint32_t kNoEntry = 0xFFFFFFFFu;      // an instance without member entries
	inline constexpr std::uint32_t kNormalWord[3] = { 0, 1, 2 };  // n0, n1, n2 (octahedral snorm16 x 2)
	inline constexpr std::uint32_t kFaceNormalWord = 3;           // nf
	inline constexpr std::uint32_t kHeightsByte = 16;             // the second uint4 (half2 corner heights)
	inline constexpr std::uint32_t kVersionWords = 4;             // (U1-1) per geometry: pose frame, morph frame, pose bound (float bits), cut-out first record + 1
	inline constexpr std::uint32_t kVersionNoBound = 0xFFFFFFFFu; // (U1-1) no bound for a pose that is not this frame's
	inline constexpr std::uint32_t kVersionFlagAssumed = 1u;      // (U1-1) the versions are a recording's assumption (BackendRecord), not the producer's
}
