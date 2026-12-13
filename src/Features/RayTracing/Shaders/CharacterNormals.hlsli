// (53v; S1.2, spec-rt-refactor-2026-12.md section 1.3 / section 3.2) Reading the published skinned-normals buffer ("character normals"):
// the one access include for every reader. Layout: Features/RayTracing/CharacterNormalsLayout.h (records kRecordBytes = 32 per triangle;
// table uint2 entries; kNoEntry = 0xFFFFFFFF); specs\spec-batch53v.md "Scene: skinned normals buffer".
//
// The includer declares before including: ByteAddressBuffer CharSurface (the records) and CharSurfaceTable (the table), bound at the
// Backend's staged slots kDynPointCharSurf / kDynPointCharTable in its own descriptor table (null views when the frame did not make them:
// the table reads 0 characters). The code below is SmoothStartAt's / VisSmoothNormalAt's, moved unchanged (53v).

#ifndef CHARACTER_NORMALS_HLSLI
#define CHARACTER_NORMALS_HLSLI

// (53v) An octahedral snorm16 x 2 normal (SkinCharactersCS OctEncode).
float3 OctDecode(uint p)
{
	const float2 e = float2(asint(uint2(p << 16u, p)) >> 16) * (1.0 / 32767.0);
	float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
	const float t = max(-n.z, 0.0);
	n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
	return normalize(n);
}

/// The table walk: the record of a character hit (TLAS instance, geometry, primitive), expanded in the reader. It returns false from the
/// reader when there is no record (not a character instance of this frame's table, an instance without member entries, a member without
/// records); otherwise CHAR_SURFACE_RECORD_BYTE(rec, prim) is the record's byte offset. Macros, not functions: dxc emits a helper after
/// its caller and a returned flag adds a merge point, either of which changes the readers' DXIL (S1.2 keeps it identical; checked per shader).
#define CHAR_SURFACE_WALK_OR_RETURN(a_inst, a_geom, a_prim, rec) \
	const uint2 rec##Head = CharSurfaceTable.Load2(0u); \
	if ((a_inst) < rec##Head.x || (a_inst) - rec##Head.x >= rec##Head.y) \
		return false; \
	const uint2 rec##Entry = CharSurfaceTable.Load2((1u + (a_inst) - rec##Head.x) * 8u); \
	if (rec##Entry.x == 0xFFFFFFFFu || (a_geom) >= rec##Entry.y) \
		return false; \
	const uint2 rec##Member = CharSurfaceTable.Load2((rec##Entry.x + (a_geom)) * 8u); \
	if ((a_prim) >= rec##Member.y) \
		return false
#define CHAR_SURFACE_RECORD_BYTE(rec, a_prim) ((rec##Member.x + (a_prim)) * 32u)

/// One record, expanded in the reader: declares the corners' skinned vertex normals n0, n1, n2 (decoded) and the corner tangent-plane
/// heights e0 = (e01, e02), e1 = (e10, e12), e2 = (e20, e21) with eij = dot(p_j - p_i, n_i) (Hanika 2021), from the record at byte a_base.
/// A macro for the same reason as the walk.
#define CHAR_SURFACE_LOAD(a_base, n0, n1, n2, e0, e1, e2) \
	const uint3 n0##n1##Words = CharSurface.Load3(a_base); \
	const uint3 e0##e1##Words = CharSurface.Load3((a_base) + 16u); \
	const float3 n0 = OctDecode(n0##n1##Words.x), n1 = OctDecode(n0##n1##Words.y), n2 = OctDecode(n0##n1##Words.z); \
	const float2 e0 = f16tof32(uint2(e0##e1##Words.x, e0##e1##Words.x >> 16u)), e1 = f16tof32(uint2(e0##e1##Words.y, e0##e1##Words.y >> 16u)), \
	             e2 = f16tof32(uint2(e0##e1##Words.z, e0##e1##Words.z >> 16u))

/// The corner normals' words (uint3) of the record at byte a_base; decode each with OctDecode. A macro too (as above).
#define CHAR_SURFACE_NORMAL_WORDS(a_base) CharSurface.Load3(a_base)

#endif  // CHARACTER_NORMALS_HLSLI
