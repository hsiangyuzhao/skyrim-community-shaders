// (53v; S1.2, spec-rt-refactor-2026-12.md section 1.3 / section 3.2) Reading the published skinned-normals buffer ("character normals"):
// the one access include for every reader. Layout: Features/RayTracing/CharacterNormalsLayout.h (records kRecordBytes = 32 per triangle;
// table uint2 entries; kNoEntry = 0xFFFFFFFF); specs\spec-batch53v.md "Scene: skinned normals buffer".
//
// The includer declares before including: ByteAddressBuffer CharSurface (the records) and CharSurfaceTable (the table), bound at the
// Backend's staged slots kDynPointCharSurf / kDynPointCharTable in its own descriptor table (null views when the frame did not make them:
// the table reads 0 characters). The code below is SmoothStartAt's / VisSmoothNormalAt's, moved unchanged (53v).

#ifndef CHARACTER_NORMALS_HLSLI
#define CHARACTER_NORMALS_HLSLI
#include "CharVersionRule.hlsli"  // (54r F1 / F3) the version entry's rule, one text with the C++ (macros only)

// (53v) An octahedral snorm16 x 2 normal (SkinCharactersCS OctEncode).
// (A2) The decoder is Common/OctNormal.hlsli OctDecodeSnorm16 (one per storage format), included here: where the old OctDecode stood (dxc declares
// intrinsics in first-use order, so the kernels keep their DXIL).
#include "../../../../package/Shaders/Common/OctNormal.hlsli"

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
/// A macro for the same reason as the walk. CHAR_SURFACE_DECODE: the same from the record's words already read (its normal and its height words).
#define CHAR_SURFACE_DECODE(a_normalWords, a_heightWords, n0, n1, n2, e0, e1, e2) \
	const float3 n0 = OctDecodeSnorm16(a_normalWords.x), n1 = OctDecodeSnorm16(a_normalWords.y), n2 = OctDecodeSnorm16(a_normalWords.z); \
	const float2 e0 = f16tof32(uint2(a_heightWords.x, a_heightWords.x >> 16u)), e1 = f16tof32(uint2(a_heightWords.y, a_heightWords.y >> 16u)), \
	             e2 = f16tof32(uint2(a_heightWords.z, a_heightWords.z >> 16u))
#define CHAR_SURFACE_LOAD(a_base, n0, n1, n2, e0, e1, e2) \
	const uint3 n0##n1##Words = CharSurface.Load3(a_base); \
	const uint3 e0##e1##Words = CharSurface.Load3((a_base) + 16u); \
	CHAR_SURFACE_DECODE(n0##n1##Words, e0##e1##Words, n0, n1, n2, e0, e1, e2)

/// The corner normals' words (uint3) of the record at byte a_base; decode each with OctDecode. A macro too (as above).
#define CHAR_SURFACE_NORMAL_WORDS(a_base) CharSurface.Load3(a_base)

// (U1-1) The deformation version of a character hit's geometry as the traced BLAS holds it (CharacterNormalsLayout.h, "Deformation versions").
// The only reader of the version entries; never called by an old-rule variant (an unused function leaves their DXIL as it is).
struct CharVersion
{
	bool known;       // the table describes this geometry and this frame's producer frame is known
	bool current;     // its pose and its morph are this frame's: no deformation between the drawn and the traced geometry
	bool bounded;     // (54r F3) not current, and the version function gave a deformation bound (pose and morph): CharVersionRule.hlsli
	bool assumed;     // the versions are a recording's assumption (a capture made before them)
	float bound;      // (54r F3) the deformation bound (0 when current; meaningless unless current or bounded)
	float weightErr;  // (54r F1) the geometry's weight term max |S - 1| (decoded, rounded up; 0 none)
	bool skin;        // (F2-D) the geometry is skin (ShapeClassify IsSkinMaterial at capture: the entry's CHAR_VERSION_SKIN_BIT)
	uint poseFrame, morphFrame, frame;
};

CharVersion CharVersionAt(uint a_inst, uint a_geom)
{
	CharVersion v;
	v.known = false;
	v.current = false;
	v.bounded = false;
	v.assumed = false;
	v.bound = 0.0;
	v.weightErr = 0.0;
	v.skin = false;
	v.poseFrame = 0u;
	v.morphFrame = 0u;
	v.frame = 0u;
	const uint2 head = CharSurfaceTable.Load2(0u);
	if (a_inst < head.x || a_inst - head.x >= head.y)
		return v;
	const uint2 frame = CharSurfaceTable.Load2((1u + head.y) * 8u);
	const uint2 entry = CharSurfaceTable.Load2((3u + head.y + a_inst - head.x) * 8u);
	v.frame = frame.x;
	v.assumed = (frame.y & 1u) != 0u;
	if (a_geom >= entry.y)
		return v;
	const uint4 words = CharSurfaceTable.Load4((entry.x + a_geom * 2u) * 8u);
	v.poseFrame = words.x;
	v.morphFrame = words.y;
	v.known = frame.x != 0u;
	v.current = CHAR_VERSION_CURRENT(words.x, words.y, frame.x);
	v.bounded = CHAR_VERSION_BOUNDED(words.x, words.y, frame.x, words.z);
	v.bound = CHAR_VERSION_TAKES_BOUND(words.x, words.y, frame.x, words.z) ? asfloat(words.z) : 0.0;  // (F2-D) a current geometry's lift too

	const uint weightCode = words.w >> CHAR_WEIGHT_CODE_SHIFT;
	v.weightErr = weightCode != 0u ? asfloat((weightCode + CHAR_WEIGHT_CODE_BIAS) << 19u) : 0.0;
	v.skin = (words.w & CHAR_VERSION_SKIN_BIT) != 0u;
	return v;
}

/// (U1-2) The byte offset of a character triangle's surface record: a merged character's member (its member entry, as CHAR_SURFACE_WALK_OR_RETURN),
/// else a cut-out shape with a BLAS of its own (its version entry's fourth word: first record + 1). False: no record. Only the receiving
/// surface's entry reads a cut-out's record (SurfaceHit.hlsli); the smooth start's readers keep the member walk and never meet one.
/// o_member: it is a merged character's member (what CHAR_SURFACE_WALK_OR_RETURN finds, by the same tests).
bool CharSurfaceRecordAt(uint a_inst, uint a_geom, uint a_prim, out uint o_byte, out bool o_member)
{
	o_byte = 0u;
	o_member = false;
	const uint2 head = CharSurfaceTable.Load2(0u);
	if (a_inst < head.x || a_inst - head.x >= head.y)
		return false;
	const uint2 entry = CharSurfaceTable.Load2((1u + a_inst - head.x) * 8u);
	if (entry.x != 0xFFFFFFFFu) {
		if (a_geom >= entry.y)
			return false;
		const uint2 member = CharSurfaceTable.Load2((entry.x + a_geom) * 8u);
		o_byte = (member.x + a_prim) * 32u;
		o_member = a_prim < member.y;
		return o_member;
	}
	const uint2 version = CharSurfaceTable.Load2((3u + head.y + a_inst - head.x) * 8u);
	if (a_geom >= version.y)
		return false;
	const uint first = CharSurfaceTable.Load((version.x + a_geom * 2u) * 8u + 12u) & CHAR_VERSION_RECORD_MASK;  // (54r F1 / F2-D) the skin bit and the weight code above it
	o_byte = (first - 1u + a_prim) * 32u;
	return first != 0u;
}

#if RO_SURFACE_HIT
#	ifndef VIS_DBG_SMOOTH
#		define VIS_DBG_SMOOTH(lift, hitP, n0, n1, n2, bary, ns)  // the point trace's debug variants define it (the probe's record of the smooth start)
#	endif
/// (U2-1) The lifted point itself (no start offset: the ray segment moves the start, RayOriginTable.hlsli RaySegmentOf) and Ns, from the words of the
/// triangle's record (the receiving surface's entry has read it; SmoothLiftAt below looks it up). False as SmoothStartAt.
/// (U3-2) o_reach: the largest height of the triangle's own record (max |e_ij|): within the triangle no lift is longer (the lift is a convex
/// combination of the corners' projections, each no longer than its height), the bound the receiver's surface takes instead of a global clamp.
bool SmoothLiftOf(uint3 a_normalWords, uint3 a_heightWords, float2 a_bary, float3 a_hitP, float3 a_probeDir, out float3 o_lifted, out float3 o_ns, out float o_reach)
{
	o_lifted = 0.0;
	o_ns = 0.0;
	o_reach = 0.0;
	CHAR_SURFACE_DECODE(a_normalWords, a_heightWords, n0, n1, n2, e0, e1, e2);
	const float b1 = a_bary.x, b2 = a_bary.y, b0 = 1.0 - b1 - b2;
	// (A2) The one smooth start (RayOriginTable.hlsli RAY_ORIGIN_SMOOTH_*), shared with the world surfaces' RoSmoothStart.
	RAY_ORIGIN_SMOOTH_HEIGHTS(d0, d1, d2, b0, b1, b2, e0, e1, e2);
	const float3 lifted = RAY_ORIGIN_SMOOTH_LIFT(a_hitP, b0, b1, b2, n0, n1, n2, d0, d1, d2);
	float3 ns = b0 * n0 + b1 * n1 + b2 * n2;
	const float len = length(ns);
	if (!(len > 1e-4) || !all(isfinite(lifted)))
		return false;
	ns /= len;
	VIS_DBG_SMOOTH(length(lifted - a_hitP), a_hitP, n0, n1, n2, float3(b0, b1, b2), ns);
	if (dot(ns, -a_probeDir) < -0.25)
		return false;  // the met side is the outer one: a normal well behind it is an inverted mesh normal
	o_ns = ns;
	o_lifted = lifted;
	o_reach = max(max(max(abs(e0.x), abs(e0.y)), max(abs(e1.x), abs(e1.y))), max(abs(e2.x), abs(e2.y)));
	return true;
}
/// The same of a character hit whose record is not read yet (the switch-off arm's probe, Visibility.hlsli SmoothStartAt: contract E2).
bool SmoothLiftAt(uint a_inst, uint a_geom, uint a_prim, float2 a_bary, float3 a_hitP, float3 a_probeDir, out float3 o_lifted, out float3 o_ns, out float o_reach)
{
	o_lifted = 0.0;
	o_ns = 0.0;
	o_reach = 0.0;
	CHAR_SURFACE_WALK_OR_RETURN(a_inst, a_geom, a_prim, rec);  // (S1.2) CharacterNormals.hlsli
	const uint base = CHAR_SURFACE_RECORD_BYTE(rec, a_prim);
	return SmoothLiftOf(CharSurface.Load3(base), CharSurface.Load3(base + 16u), a_bary, a_hitP, a_probeDir, o_lifted, o_ns, o_reach);
}
#endif

/// (U1-1) The largest deformation bound of this frame's character geometry (0: every traced character geometry is this frame's, or none is bounded).
float CharVersionBoundMax()
{
	const uint2 head = CharSurfaceTable.Load2(0u);
	return head.y != 0u ? max(asfloat(CharSurfaceTable.Load((2u + head.y) * 8u)), 0.0) : 0.0;
}

/// (54r F1) The largest weight term of this frame's character geometry (decoded as CharVersionAt decodes each; 0: none).
float CharWeightErrMax()
{
	const uint2 head = CharSurfaceTable.Load2(0u);
	return head.y != 0u ? max(asfloat(CharSurfaceTable.Load((2u + head.y) * 8u + 4u)), 0.0) : 0.0;
}

#endif  // CHARACTER_NORMALS_HLSLI
