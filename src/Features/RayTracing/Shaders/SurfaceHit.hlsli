#ifndef SURFACE_HIT_HLSLI
#define SURFACE_HIT_HLSLI
// (U1-2 / U1-3, contract "character RT shadow" U1) The receiving surface: ONE entry for every pass. Included only where RO_SURFACE_HIT is 1
// (RayOriginTable.hlsli: the RT_NEW_RULES twins and the plugin's diagnostic variants).
//
// The includer declares before including: RaytracingAccelerationStructure Scene; ByteAddressBuffer CharSurface / CharSurfaceTable (the character
// surface records and table with the deformation versions: Backend kDynPointCharSurf / kDynPointCharTable); RayLib.hlsli and RayOrigin.hlsli
// (the table); with RT_ALPHA RL_AlphaCoverage (RayLibAlpha.hlsli). Optional: SURF_HAIR_LAYERS (Visibility.hlsli: the moded hair layers' rule),
// DBG_CAND (the debug variants' candidate hook; empty otherwise).
#include "CharacterNormals.hlsli"
#ifndef DBG_CAND
#	define DBG_CAND(q, verdict, rule)
#endif

// ---- (U1-2 / U1-3) The receiving surface: THE entry of every pass that asks which traced character surface a pixel shows (the sun, the lamps and
// their remainder, the hair pass, AO, the reflections). One probe (SurfaceHitProbe), one tolerance (RayOriginSurfaceTolerance: an error interval),
// one footprint (RayOriginReceiverFootprint), one drawn test (SurfaceDrawn), one answer: the surface record below, valid or not, with the reason.
// (U1-3) A record invalid for any reason but kSurfNone is NO ANSWER: its pass traces nothing from the pixel and writes its channel's no-answer
// code; the pixel is a missing sample, filled from a valid neighbour on its surface or left to the channel's answer without ray tracing
// (package/Shaders/Common/NoAnswerFill.hlsli). Never a ray with a longer TMin.
// The hair pass's HAIR receiver (a blended card that writes no depth, found along the view ray in front of the depth surface: TraceHairCS
// HairProbe) is not asked here: the contract's one registered second determination (U1-2's exception, left to U4 / U5).
static const uint kSurfValid = 0u;      // the receiving surface
static const uint kSurfNone = 1u;       // no character surface within the tolerance at a pixel no mark names a character: a world surface
static const uint kSurfMissed = 2u;     // a marked character pixel with no traced surface within the tolerance (another pose, level or mesh)
static const uint kSurfAmbiguous = 3u;  // more than one surface within the tolerance: the receiver cannot be told
static const uint kSurfVersion = 4u;    // the only surface there is of an older deformation version without a bound
static const uint kSurfFront = 0x80000000u;   // SurfaceHit.surface: the probe met the triangle's front face
static const uint kSurfNormalProbe = 1u;      // SurfaceHit.flags: found by the probe along the depth normal (silhouettes), not the view ray
static const uint kSurfRecord = 2u;           //   its triangle has a surface record (ng, ns)
static const uint kSurfAssumed = 4u;          //   its deformation version is a recording's assumption
struct SurfaceHit
{
	float3 position;  // the traced surface's point at the pixel (camera-relative)
	float3 error;     // its position error bound, per axis
	float3 ng;        // the traced triangle's geometric normal, to the side the probe met (0: no surface record holds it)
	float3 ns;        // the smooth (interpolated vertex) normal (0: none)
	uint inst, geom, prim;  // the triangle: TLAS instance, geometry, primitive
	float2 bary;
	uint surface;     // the physical surface it belongs to: the character's key (24 bits) | kSurfFront
	uint material;    // its cut-out record + 1 (0: opaque)
	uint poseFrame, morphFrame;  // its deformation version (the frames its pose and its morph belong to)
	float deform;     // the deformation bound its acceptance used (0: this frame's geometry)
	float offset;     // the traced point's distance from the drawn one along the probe
	uint reason;      // kSurf*: kSurfValid, or why there is no answer
	uint flags;
	bool valid;       // reason == kSurfValid
};
// The probe's notes for the diagnostics (never a decision): the nearest drawn character surface of the searched interval (its distance from the
// pixel, 1e30 none), the candidates accepted, those within the tolerance whose version has no bound.
struct SurfaceProbeNotes
{
	float nearAny;
	uint nearInst, nearGeom;
	uint accepted;
	uint versionRejects;
};

SurfaceHit SurfaceHitNone()
{
	SurfaceHit h;
	h.position = 0.0;
	h.error = 0.0;
	h.ng = 0.0;
	h.ns = 0.0;
	h.inst = 0u;
	h.geom = 0u;
	h.prim = 0u;
	h.bary = 0.0;
	h.surface = 0u;
	h.material = 0u;
	h.poseFrame = 0u;
	h.morphFrame = 0u;
	h.deform = 0.0;
	h.offset = 0.0;
	h.reason = kSurfNone;
	h.flags = 0u;
	h.valid = false;
	return h;
}

#if defined(RT_ALPHA)
/// Is a cut-out candidate (alpha record a_id, not 0) drawn at the pixel? Its raster alpha test (NiAlphaProperty: the threshold and comparison in the
/// record's flags) on the coverage at the pixel's own footprint mip, with no texel floor: the mip the rasteriser draws it with. One function for
/// every pass (the passes' own cut-out tests pick their mips by their own rules: the sun's fine mips, the lamps' texel floor), so the same
/// candidate is the receiver in all of them or in none. A record that cannot be read is drawn (solid), as in the passes' own tests.
bool SurfaceDrawn(uint a_id, uint a_prim, float2 a_bary, float a_footprint)
{
	const AlphaInfo info = AlphaInfos[a_id - 1u];
	if (a_prim >= info.Triangles)
		return true;
	[branch] if ((info.Flags & (kRLAlphaR7 | kRLAlphaR7Character)) == (kRLAlphaR7 | kRLAlphaR7Character))
	{
		return RL_AlphaBlocksR7(info, a_prim, a_bary, a_footprint);  // (R7) a fur shell: never drawn / solid
	}
	const uint base = info.UvBase + a_prim * 2u;
	const uint2 c0 = AlphaUVs[base];
	const uint2 c1 = AlphaUVs[base + 1u];
	const float w0 = 1.0 - a_bary.x - a_bary.y;
	float2 uv = UnpackTexcoord(c0.x) * w0 + UnpackTexcoord(c0.y) * a_bary.x + UnpackTexcoord(c1.x) * a_bary.y;
	const float3 cornerAlpha = float3(uint3(c1.y, c1.y >> 8u, c1.y >> 16u) & 0xFFu) / 255.0;
	const float vertexAlpha = cornerAlpha.x * w0 + cornerAlpha.y * a_bary.x + cornerAlpha.z * a_bary.y;
	uv = uv * info.UvTransform.zw + info.UvTransform.xy;
	if (!all(isfinite(uv)))
		return true;
	const float footprintUV = max(a_footprint, 1e-3) / kAlphaTextureWorld;
	float alpha;
	[branch] if (info.Texture & kAlphaFallbackBit)
	{
		// (U1-3) The copy holds the texture at 256 x 256 (Backend's alpha copies of the textures D3D12 cannot open). Where the raster samples the
		// texture finer than that -- its mip (the full texture's rule below) under the copy's finest, log2(TextureSize / 256) -- the copy averages
		// the texels the raster tests one by one: a lace or a net reads as one grey there and fails the test exactly where the raster drew it (the
		// replays' no-answer pixels on such equipment: the rejected candidate at the pixel, its copy alpha 0.2 - 0.3 under the threshold). The test
		// cannot be decided at this pixel: the candidate is drawn, as every cut-out of the variants without RT_ALPHA (RECV_CUT_SOLID); whether it
		// is the pixel's surface rests on the tolerance alone, as for an opaque one.
		if (log2(info.TextureSize * footprintUV) + 0.5 < log2(max(info.TextureSize, 1.0) / 256.0))
			return true;
		alpha = AlphaLayers.SampleLevel(AlphaSampler, float3(uv, float(info.Texture & 0xFFFFu)), clamp(log2(256.0 * footprintUV) + 0.5, 0.0, 4.0));  // the 256 x 256 copy (5 mips)
	}
	else
	{
		alpha = AlphaTextures[NonUniformResourceIndex(info.Texture)].SampleLevel(AlphaSampler, uv, clamp(log2(info.TextureSize * footprintUV) + 0.5, 0.0, max(info.TextureLevels - 1.0, 0.0))).a;
	}
	const float coverage = alpha * info.AlphaScale * vertexAlpha;
	const float raster = float((info.Flags >> 8u) & 0xFFu) * (1.0 / 255.0);
	return (info.Flags & 2u) != 0u ? coverage > raster : coverage >= raster;  // 2: the raster test is "greater" (Backend kAlphaFlagGreater)
}
#endif

/// The surface record's normals of a character triangle: the geometric normal of the triangle the BLAS holds (the record is made from the same
/// skinned vertices) and the interpolated vertex normal. False: no record.
bool SurfaceNormalsAt(uint a_inst, uint a_geom, uint a_prim, float2 a_bary, out float3 o_ng, out float3 o_ns)
{
	o_ng = 0.0;
	o_ns = 0.0;
	uint recordByte;
	if (!CharSurfaceRecordAt(a_inst, a_geom, a_prim, recordByte))  // a merged character's member, or a cut-out shape with a BLAS of its own
		return false;
	const uint4 w = CharSurface.Load4(recordByte);
	o_ng = OctDecodeSnorm16(w.w);
	const float3 ns = (1.0 - a_bary.x - a_bary.y) * OctDecodeSnorm16(w.x) + a_bary.x * OctDecodeSnorm16(w.y) + a_bary.y * OctDecodeSnorm16(w.z);
	const float len = length(ns);
	o_ns = len > 1e-4 ? ns / len : float3(0.0, 0.0, 0.0);
	return true;
}

// The pixel as the entry sees it: its point, view direction, depth normal (the probe's fall-back direction at silhouettes), distance, the depth and
// traced error bounds and the cut-out test's footprint. Made by ONE function from the depth buffer's values (SURFACE_PIXEL_AT), every value
// precise: each pass compiles this into its own kernel, and a contraction or reassociation there rounds the normal or a bound differently, which
// at the error interval's edge gives the same pixel another receiver in another pass. The entry reads nothing of the pass's own state.
struct SurfacePixel
{
	float3 P, V, Nd;
	float dist, depthErr, tracedErr, footprint;
};
SurfacePixel SurfacePixelOf(float3 a_P, float3 a_P0, float a_d, float a_dl, float a_dr, float a_du, float a_dd, float3 a_PL, float3 a_PR, float3 a_PU,
	float3 a_PD, float a_pixelPerUnit)
{
	precise float3 P = a_P;
	precise float dist = length(P);
	precise float3 V = dist > 0.0 ? -P / dist : float3(0.0, 0.0, 1.0);
	precise float3 Nd = RtDepthNormal(P, a_d, a_dl, a_dr, a_du, a_dd, a_PL, a_PR, a_PU, a_PD, V, kRtNormalFlip);  // Common/SurfaceNormal.hlsli
	precise float depthErr = RayOriginDepthError(dist, length(a_P0));
	precise float tracedErr = RayOriginTracedError(dist);
	precise float footprint = RayOriginReceiverFootprint(dist, a_pixelPerUnit);
	SurfacePixel s;
	s.P = P;
	s.V = V;
	s.Nd = Nd;
	s.dist = dist;
	s.depthErr = depthErr;
	s.tracedErr = tracedErr;
	s.footprint = footprint;
	return s;
}
/// The pixel a_p (a_d: its depth-buffer value) for the entry, in the includer's own frame (its PositionAt, DepthMask, render size and
/// g_roPixelPerUnit): the neighbours per axis as every pass takes them (the depth normal's rule, SurfaceNormal.hlsli).
#define SURFACE_PIXEL_AT(a_p, a_d) \
	SurfacePixelOf(PositionAt(a_p, a_d), PositionAt(a_p, 0.0), a_d, abs(DepthMask[int2(max((a_p).x - 1, 0), (a_p).y)]), \
		abs(DepthMask[int2(min((a_p).x + 1, int(C.RenderSize.x) - 1), (a_p).y)]), abs(DepthMask[int2((a_p).x, max((a_p).y - 1, 0))]), \
		abs(DepthMask[int2((a_p).x, min((a_p).y + 1, int(C.RenderSize.y) - 1))]), \
		PositionAt(int2(max((a_p).x - 1, 0), (a_p).y), abs(DepthMask[int2(max((a_p).x - 1, 0), (a_p).y)])), \
		PositionAt(int2(min((a_p).x + 1, int(C.RenderSize.x) - 1), (a_p).y), abs(DepthMask[int2(min((a_p).x + 1, int(C.RenderSize.x) - 1), (a_p).y)])), \
		PositionAt(int2((a_p).x, max((a_p).y - 1, 0)), abs(DepthMask[int2((a_p).x, max((a_p).y - 1, 0))])), \
		PositionAt(int2((a_p).x, min((a_p).y + 1, int(C.RenderSize.y) - 1)), abs(DepthMask[int2((a_p).x, min((a_p).y + 1, int(C.RenderSize.y) - 1))])), \
		g_roPixelPerUnit)

// One probe through the pixel's point: origin = the point moved a_window back along the probe, so a candidate at t lies t - a_window from the point.
// a_window: the searched interval's half width (the tolerance and the largest deformation bound; the diagnostics search wider and only note).
// a_tol: the acceptance of a geometry of this frame's version; a_err: the traced error (two candidates within twice of it are one point).
#define RL_ROW kChar
#define RL_FILTER RL_F_SURFACE
#define RL_SIGNATURE bool SurfaceHitProbe(float3 origin, float3 dir, uint a_mask, float a_window, float a_tol, float a_err, float a_footprint, inout SurfaceHit io_h, \
	inout SurfaceProbeNotes io_s)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN 0.0
#define RL_TMAX 2.0 * a_window
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK a_mask
#include "RayLibTrace.inl"

/// THE receiving surface at a pixel. a_px: the pixel (SURFACE_PIXEL_AT: its point, view direction, depth normal -- the match's fall-back probe
/// direction at silhouettes, nothing else --, bounds and footprint); a_marked: a mark names the pixel a character's. a_search: 0, or the
/// diagnostics' wider search interval (acceptance is the tolerance's alone).
SurfaceHit SurfaceHitAt(SurfacePixel a_px, uint a_mask, bool a_marked, float a_search, out SurfaceProbeNotes o_notes, inout uint rays)
{
	const float3 P = a_px.P, V = a_px.V, Nd = a_px.Nd;
	const float dist = a_px.dist, a_footprint = a_px.footprint;
	o_notes.nearAny = 1e30;
	o_notes.nearInst = 0u;
	o_notes.nearGeom = 0u;
	o_notes.accepted = 0u;
	o_notes.versionRejects = 0u;
	SurfaceHit h = SurfaceHitNone();
	precise float tol = RayOriginSurfaceTolerance(a_px.depthErr, RayOriginProjectionError(dist, abs(dot(Nd, V))), a_px.tracedErr, 0.0);
	// The largest deformation bound of this frame's character geometry widens the search (the acceptance stays each candidate's own).
	precise float window = max(tol + CharVersionBoundMax(), a_search);
	rays += 1u;
	bool found = SurfaceHitProbe(RayOriginAlong(P, V, window), -V, a_mask, window, tol, a_px.tracedErr, a_footprint, h, o_notes);
	[branch] if (!found)
	{
		rays += 1u;
		found = SurfaceHitProbe(RayOriginAlong(P, Nd, window), -Nd, a_mask, window, tol, a_px.tracedErr, a_footprint, h, o_notes);
		h.flags |= found ? kSurfNormalProbe : 0u;
	}
	[branch] if (!found)
	{
		h.reason = o_notes.versionRejects != 0u ? kSurfVersion : (a_marked ? kSurfMissed : kSurfNone);
		return h;
	}
	h.error = a_px.tracedErr;
	float3 ng, ns;
	[branch] if (SurfaceNormalsAt(h.inst, h.geom, h.prim, h.bary, ng, ns))
	{
		const float3 side = (h.flags & kSurfNormalProbe) != 0u ? Nd : V;
		h.ng = dot(ng, side) < 0.0 ? -ng : ng;
		h.ns = ns;
		h.flags |= kSurfRecord;
	}
	h.valid = h.reason == kSurfValid;
	return h;
}

#endif  // SURFACE_HIT_HLSLI
