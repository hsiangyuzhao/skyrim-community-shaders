#ifndef SURFACE_HIT_HLSLI
#define SURFACE_HIT_HLSLI
// (U1-2 / U1-3, contract "character RT shadow" U1) The receiving surface: ONE entry for every pass. Included only where RO_SURFACE_HIT is 1
// (RayOriginTable.hlsli: the RT_NEW_RULES twins and the plugin's diagnostic variants).
//
// The includer declares before including: RaytracingAccelerationStructure Scene; ByteAddressBuffer CharSurface / CharSurfaceTable (the character
// surface records and table with the deformation versions: Backend kDynPointCharSurf / kDynPointCharTable); RayLib.hlsli and RayOrigin.hlsli
// (the table); RayLibConstants.hlsli (the character masks); DepthMask, PositionAt and C.RenderSize (SURFACE_PIXEL_AT). Optional: DBG_CAND (the debug variants' candidate hook; empty otherwise).
#include "CharacterNormals.hlsli"
#ifndef DBG_CAND
#	define DBG_CAND(q, verdict, rule)
#endif

// ---- (U1-2 / U1-3) The receiving surface: THE entry of every pass that asks which traced character surface a pixel shows (the sun, the lamps and
// their remainder, the hair pass, AO, the reflections). One probe (SurfaceHitProbe), one tolerance (RayOriginSurfaceTolerance: an error interval),
// one answer: the surface record below, valid or not, with the reason. The SAME rule for every pass and every new-rule variant:
// the entry reads nothing but the pixel (SURFACE_PIXEL_AT: the depth buffer's point, normal and bounds) and one fact of the frame the C++ gives
// every pass alike (first person); no pass, route, variant or caller policy selects another rule. (F2-D) The pixel's identity is this frame's
// geometry alone: a traced character surface found along the view ray within the error interval makes it a character pixel, none a world one;
// last frame's raster marks (PrepareCS) take no part (they stay the old rules' and the table-off arm's, E1 / E2). In
// particular no alpha test: a cut-out candidate counts as an opaque one, whether it is the pixel's surface rests on the error interval alone
// (the variants without RT_ALPHA have no alpha data, the 256 x 256 copies cannot resolve the raster's mip, and a pass that tests where another
// cannot gives the pixel another receiver: the contract's blocking condition), and no hair-layer rule (a dropped draw copy is its kept copy's
// triangles at the same point: one physical point, the smallest identity names it in every pass; the hair layers' own pairing is U4 / U5's).
// (U1-3) A record invalid for any reason but kSurfNone is NO ANSWER: its pass traces nothing from the pixel and writes its channel's no-answer
// code; the pixel is a missing sample, filled from a valid neighbour on its surface or left to the channel's answer without ray tracing
// (package/Shaders/Common/NoAnswerFill.hlsli). Never a ray with a longer TMin.
// The hair pass's HAIR receiver (a blended card that writes no depth, found along the view ray in front of the depth surface: TraceHairCS
// HairProbe) is not asked here: the contract's one registered second determination (U1-2's exception, left to U4 / U5).
static const uint kSurfValid = 0u;      // the receiving surface
static const uint kSurfNone = 1u;       // (F2-D) no traced character surface in front of the pixel within the searched window: a world surface
static const uint kSurfMissed = 2u;     // (F2-D) none accepted, one met on the view ray IN FRONT of the pixel within the window: NO ANSWER (never a world pixel)
static const uint kSurfAmbiguous = 3u;  // more than one surface within the tolerance: the receiver cannot be told
static const uint kSurfVersion = 4u;    // the only surface at the pixel on its view ray is of an older deformation version without a bound
static const uint kSurfFront = 0x80000000u;   // SurfaceHit.surface: the probe met the triangle's front face
static const uint kSurfNormalProbe = 1u;      // SurfaceHit.flags: found by the probe along the depth normal (silhouettes), not the view ray
static const uint kSurfRecord = 2u;           //   its triangle has a surface record (ng, ns)
static const uint kSurfAssumed = 4u;          //   its deformation version is a recording's assumption
static const uint kSurfSkin = 8u;             //   (F2-D) its geometry is skin (ShapeClassify IsSkinMaterial, the version entry's bit): "is it skin" is the found triangle's
static const uint kSurfSmooth = 16u;          //   (U3-2) opaque: its smooth surface holds there (ref = Ns), else the flat triangle (ref = Ng)
struct SurfaceHit
{
	float3 position;  // the traced surface's point at the pixel (camera-relative)
	float3 error;     // its position error bound, per axis
	float3 ng;        // the traced triangle's geometric normal, to the side the probe met (0: no surface record holds it)
	float3 ns;        // the smooth (interpolated vertex) normal (0: none)
	float3 ref;       // (contract S) opaque: the REFERENCE normal, the seen side's outer direction (ReceiverSurfaceAt; 0: a cut-out, or no record)
	uint inst, geom, prim;  // the triangle: TLAS instance, geometry, primitive
	float2 bary;
	uint surface;     // the physical surface it belongs to: the character's key (24 bits) | kSurfFront
	uint material;    // its cut-out record + 1 (0: opaque)
	uint poseFrame, morphFrame;  // its deformation version (the frames its pose and its morph belong to)
	float deform;     // the deformation bound its acceptance used (0: this frame's geometry)
	float accept;     // (54r F1) its acceptance: SurfaceAcceptance (tolerance + deformation bound + weight term at its distance)
	float offset;     // the traced point's distance from the drawn one along the probe
	uint reason;      // kSurf*: kSurfValid, or why there is no answer
	uint flags;
	bool valid;       // reason == kSurfValid
	uint identity;    // (F2-D) THE pixel's surface identity (SurfaceIdentityOf; 0 = not asked): the no-answer fills' same-surface test
};
// (F2-D, amendment 1) A character surface that leaves the pixel without an answer: its distance from the pixel along the view ray (in front:
// negative; 1e30: none) and what the pixel's identity and its skin are taken from.
struct SurfaceMet
{
	float d;
	uint geom, key;  // key: its character's
	bool skin;       // its geometry is skin (the version entry's bit)
};
// The probe's notes. For the diagnostics (never a decision): tol, reach, nearAny / nearInst / nearGeom (the nearest drawn character surface either
// probe met in the searched interval, on either side of the pixel; its distance, 1e30 none), accepted (the candidates accepted).
// For the entry's decision (SurfaceHitAt), from the probe along the VIEW RAY alone: front, unbounded; and the decision's own candidate: met.
struct SurfaceProbeNotes
{
	float tol;        // (54r F1) the pixel's tolerance (SurfaceTolerance): the diagnostics show it, never compute their own
	float reach;      // (F2-D) the production search's half width (a drawn surface in front of the pixel within it makes it "missed", not a world one)
	float nearAny;
	uint nearInst, nearGeom;
	uint accepted;
	SurfaceMet front;      // the nearest one in front of the pixel, accepted or not
	SurfaceMet unbounded;  // the nearest one within the acceptance whose version has no bound
	SurfaceMet met;        // the one the no-answer reason rests on (kSurfVersion: unbounded, kSurfMissed: front; d = 1e30 otherwise)
};

SurfaceMet SurfaceMetNone()
{
	SurfaceMet m;
	m.d = 1e30;
	m.geom = 0u;
	m.key = 0u;
	m.skin = false;
	return m;
}

/// Is a_m nearer to the pixel than a_o; of equally near ones the smallest (key, geometry): the traversal's order must not decide.
bool SurfaceMetNearer(SurfaceMet a_m, SurfaceMet a_o)
{
	const float m = abs(a_m.d), o = abs(a_o.d);
	return m < o || (m == o && (a_m.key < a_o.key || (a_m.key == a_o.key && a_m.geom < a_o.geom)));
}

SurfaceHit SurfaceHitNone()
{
	SurfaceHit h;
	h.position = 0.0;
	h.error = 0.0;
	h.ng = 0.0;
	h.ns = 0.0;
	h.ref = 0.0;
	h.inst = 0u;
	h.geom = 0u;
	h.prim = 0u;
	h.bary = 0.0;
	h.surface = 0u;
	h.material = 0u;
	h.poseFrame = 0u;
	h.morphFrame = 0u;
	h.deform = 0.0;
	h.accept = 0.0;
	h.offset = 0.0;
	h.reason = kSurfNone;
	h.flags = 0u;
	h.valid = false;
	h.identity = 0u;
	return h;
}

/// The surface record's normals of a character triangle: the geometric normal of the triangle the BLAS holds (the record is made from the same
/// skinned vertices) and the interpolated vertex normal. False: no record. o_record: the record itself, for the smooth surface (ReceiverSurfaceAt).
struct CharSurfaceRecord
{
	uint3 normals;  // its corner normals' words
	uint at;        // its byte offset
	bool member;    // a merged character's member (an opaque shape's; a cut-out's has no smooth surface)
};
bool SurfaceNormalsAt(uint a_inst, uint a_geom, uint a_prim, float2 a_bary, out float3 o_ng, out float3 o_ns, out CharSurfaceRecord o_record)
{
	o_ng = 0.0;
	o_ns = 0.0;
	o_record.normals = 0u;
	if (!CharSurfaceRecordAt(a_inst, a_geom, a_prim, o_record.at, o_record.member))  // a merged character's member, or a cut-out shape with a BLAS of its own
		return false;
	const uint4 w = CharSurface.Load4(o_record.at);
	o_record.normals = w.xyz;
	o_ng = OctDecodeSnorm16(w.w);
	const float3 ns = (1.0 - a_bary.x - a_bary.y) * OctDecodeSnorm16(w.x) + a_bary.x * OctDecodeSnorm16(w.y) + a_bary.y * OctDecodeSnorm16(w.z);
	const float len = length(ns);
	o_ns = len > 1e-4 ? ns / len : float3(0.0, 0.0, 0.0);
	return true;
}

// The pixel as the entry sees it: its point, view direction, depth normal (the probe's fall-back direction at silhouettes), distance, the depth and
// traced error bounds. Made by ONE function from the depth buffer's values (SURFACE_PIXEL_AT), every value
// precise: each pass compiles this into its own kernel, and a contraction or reassociation there rounds the normal or a bound differently, which
// at the error interval's edge gives the same pixel another receiver in another pass. The entry reads nothing of the pass's own state.
struct SurfacePixel
{
	float3 P, V, Nd;
	float dist, depthErr, tracedErr;
};
SurfacePixel SurfacePixelOf(float3 a_P, float3 a_P0, float a_d, float a_dl, float a_dr, float a_du, float a_dd, float3 a_PL, float3 a_PR, float3 a_PU,
	float3 a_PD)
{
	precise float3 P = a_P;
	precise float dist = length(P);
	precise float3 V = dist > 0.0 ? -P / dist : float3(0.0, 0.0, 1.0);
	precise float3 Nd = RtDepthNormal(P, a_d, a_dl, a_dr, a_du, a_dd, a_PL, a_PR, a_PU, a_PD, V, kRtNormalFlip);  // Common/SurfaceNormal.hlsli
	precise float depthErr = RayOriginDepthError(dist, length(a_P0));
	precise float tracedErr = RayOriginTracedError(dist);
	SurfacePixel s;
	s.P = P;
	s.V = V;
	s.Nd = Nd;
	s.dist = dist;
	s.depthErr = depthErr;
	s.tracedErr = tracedErr;
	return s;
}
/// The pixel a_p (a_d: its depth-buffer value) for the entry, in the includer's own frame (its PositionAt, DepthMask and render size): the neighbours per axis as every pass takes them (the depth normal's rule, SurfaceNormal.hlsli).
#define SURFACE_PIXEL_AT(a_p, a_d) \
	SurfacePixelOf(PositionAt(a_p, a_d), PositionAt(a_p, 0.0), a_d, abs(DepthMask[int2(max((a_p).x - 1, 0), (a_p).y)]), \
		abs(DepthMask[int2(min((a_p).x + 1, int(C.RenderSize.x) - 1), (a_p).y)]), abs(DepthMask[int2((a_p).x, max((a_p).y - 1, 0))]), \
		abs(DepthMask[int2((a_p).x, min((a_p).y + 1, int(C.RenderSize.y) - 1))]), \
		PositionAt(int2(max((a_p).x - 1, 0), (a_p).y), abs(DepthMask[int2(max((a_p).x - 1, 0), (a_p).y)])), \
		PositionAt(int2(min((a_p).x + 1, int(C.RenderSize.x) - 1), (a_p).y), abs(DepthMask[int2(min((a_p).x + 1, int(C.RenderSize.x) - 1), (a_p).y)])), \
		PositionAt(int2((a_p).x, max((a_p).y - 1, 0)), abs(DepthMask[int2((a_p).x, max((a_p).y - 1, 0))])), \
		PositionAt(int2((a_p).x, min((a_p).y + 1, int(C.RenderSize.y) - 1)), abs(DepthMask[int2((a_p).x, min((a_p).y + 1, int(C.RenderSize.y) - 1))])))

/// (54r F1) THE tolerance of a pixel's receiving surface: its error interval (RayOriginTable.hlsli: depth, projection and traced error bounds).
/// Every reader of the entry's tolerance takes it from here (the diagnostics through SurfaceProbeNotes::tol).
float SurfaceTolerance(SurfacePixel a_px)
{
	precise float tol = RayOriginSurfaceTolerance(a_px.depthErr, RayOriginProjectionError(a_px.dist, abs(dot(a_px.Nd, a_px.V))), a_px.tracedErr, 0.0);
	return tol;
}
/// (54r F1 / F3) THE acceptance of one candidate: the pixel's tolerance, plus its geometry's deformation bound (the version function's: pose and
/// morph), plus its weight term: the raster skins with the raw half weights about the camera (Common/Skinned.hlsli: S (X - C)), the trace with
/// normalized ones (X - C), so the drawn point lies |S - 1| |X - C| from the traced one along the view ray, |S - 1| <= the shape's max (a_weightErr,
/// CharacterCore CaptureSkin) and |X - C| = a_dist, the candidate's distance from the camera. One function: the probe below, its window, the
/// version rejects and the diagnostics.
float SurfaceAcceptance(float a_tol, float a_bound, float a_weightErr, float a_dist)
{
	precise float accept = a_tol + a_bound + a_weightErr * a_dist;
	return accept;
}

// One probe through the pixel's point: origin = the point moved a_window back along the probe, so a candidate at t lies t - a_window from the point.
// a_window: the searched interval's half width (the tolerance and the largest deformation bound; the diagnostics search wider and only note).
// a_tol: the acceptance of a geometry of this frame's version; a_err: the traced error (two candidates within twice of it are one point).
// a_viewRay: the probe runs along the pixel's view ray (its candidates may be the notes' front / unbounded), not along the depth normal.
#define RL_ROW kChar
#define RL_FILTER RL_F_SURFACE
#define RL_SIGNATURE bool SurfaceHitProbe(float3 origin, float3 dir, uint a_mask, float a_window, float a_tol, float a_err, bool a_viewRay, \
	inout SurfaceHit io_h, inout SurfaceProbeNotes io_s)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN 0.0
#define RL_TMAX 2.0 * a_window
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK a_mask
#include "RayLibTrace.inl"

/// (F2-D) THE pixel's identity (SurfaceHit::identity), made here alone from the entry's answer: a surface found (valid or more than one) its
/// character's key and geometry; no answer (missed, version) the surface that reason rests on (a_met); no character surface a world one.
/// One word (the D3D11 copy is a shareable R32_UINT texture): 0 not asked (SurfaceHitNone; the texture's cleared value), 1 a world surface, else
/// bit 31 | the geometry in bits 24 - 30 (geometries past 126 share 127: one character's) | the character's key in bits 0 - 23.
/// Every no-answer fill compares these alone (NoAnswerFill.hlsli NaSameSurface): the D3D12 group fills from the record, the D3D11 consumers
/// from the one copy SurfaceIdentityStore (Visibility.hlsli) writes.
uint SurfaceIdentityOf(SurfaceHit h, SurfaceMet a_met)
{
	[branch] if (h.reason == kSurfValid || h.reason == kSurfAmbiguous)
		return 0x80000000u | (min(h.geom, 127u) << 24u) | (h.surface & 0xFFFFFFu);
	[branch] if (h.reason == kSurfNone)
		return 1u;
	return 0x80000000u | (min(a_met.geom, 127u) << 24u) | (a_met.key & 0xFFFFFFu);
}

/// (U3-2; contract S) THE continuous surface of an opaque character receiver, made in ONE place, for every pass, on its receiving surface record h: h.ref
/// the reference normal -- the outer side its rays leave from (RaySurfaceOf), the direction a skin receiver's start is raised along (ReceiverLightStart)
/// and the one Lighting's debug terminator term compares with (Visibility.hlsli ReferenceNormalStore).
///   kSurfSmooth    the smooth surface (Hanika 2021; the record's corner normals and heights, SmoothLiftOf): the interpolated vertex normal Ns, taken
///                  only where Ns and the smooth surface's point lie on the outer side of the triangle's own plane, the side of its geometric normal
///                  Ng the probe met (Cycles shadow_ray_smooth_surface_offset: no offset unless the normal points out).
///   else           the flat triangle: the record's geometric normal Ng. Without a surface record (not expected while the entry is asked: every
///                  drawn character shape has records): none (0).
/// a_record: h's surface record, read once (SurfaceNormalsAt); a_probe: the probe that met it (the entry's own pixel, precise and the same in every pass).
void ReceiverSurfaceAt(inout SurfaceHit h, CharSurfaceRecord a_record, float3 a_probe)
{
	[branch] if ((h.flags & kSurfRecord) == 0u || h.material != 0u)
		return;
	h.ref = h.ng;
	float3 lifted, ns;
	[branch] if (a_record.member && SmoothLiftOf(a_record.normals, CharSurface.Load3(a_record.at + 16u), h.bary, h.position, a_probe, lifted, ns))
	{
		[branch] if (dot(ns, h.ng) > 0.0 && dot(lifted - h.position, h.ng) >= 0.0)
		{
			h.ref = ns;
			h.flags |= kSurfSmooth;
		}
	}
}

// ---- (contract T) Skin: Shallow Relief Tolerance. The user's length (units, 0 - 0.20, 0 = off) by which the direct light rays of a SKIN receiver start
// farther out than its traced surface, along its reference normal: a bump of the low-poly skin lower than that does not shadow it, as the engine's
// shadow map tolerates about 0.05 - 0.1 units on a face. Everything a ray meets after its start blocks as before: no TMin, no hit left out, no test of
// whose surface it is. The passes' word carries it in thousandths of a unit (8 bits; RayTracing.h SkinReliefCode, one value for all of them): the sun
// Extra.w (kPatternSkinReliefShift), the lamps the family header (kFamSkinReliefShift), the hair pass Params.x (kHairSkinReliefShift).
static float g_skinRelief = 0.0;  // set once in a kernel's main; 0 in the passes without direct light rays (AO, the reflections)
#define SKIN_RELIEF_OF(a_word, a_shift) (float(((a_word) >> (a_shift)) & 0xFFu) * 0.001)

/// (contract T) THE point the direct light rays of a receiving surface start from (the sun, the lamps and their remainder: Visibility.hlsli
/// ReceiverFromSurface; the hair pass's skin receiver), before the segment's error offset (RaySegmentOf): the traced point, raised for opaque skin
/// (the found triangle's geometry, kSurfSkin) by g_skinRelief along the reference normal. Clothes, armour, hair, cut-outs: the traced point.
float3 ReceiverLightStart(SurfaceHit h)
{
	[branch] if (g_skinRelief > 0.0 && (h.flags & kSurfSkin) != 0u && h.material == 0u)
	{
		return h.position + h.ref * g_skinRelief;
	}
	return h.position;
}

/// THE receiving surface at a pixel. a_px: the pixel (SURFACE_PIXEL_AT: its point, view direction, depth normal -- the match's fall-back probe
/// direction at silhouettes, nothing else --, and bounds); a_firstPerson: the frame is first person with the character table (the hidden
/// third-person body is no receiver). a_search: 0, or the diagnostics' wider search interval (acceptance is the tolerance's alone).
SurfaceHit SurfaceHitAt(SurfacePixel a_px, bool a_firstPerson, float a_search, out SurfaceProbeNotes o_notes, inout uint rays)
{
	const float3 P = a_px.P, V = a_px.V, Nd = a_px.Nd;
	const float dist = a_px.dist;
	// The characters asked: in first person the hidden third-person body is never a receiver (R2), else every character.
	const uint a_mask = a_firstPerson ? kNpcMask : kCharacterMasks;
	o_notes.tol = 0.0;
	o_notes.reach = 0.0;
	o_notes.nearAny = 1e30;
	o_notes.nearInst = 0u;
	o_notes.nearGeom = 0u;
	o_notes.accepted = 0u;
	o_notes.front = SurfaceMetNone();
	o_notes.unbounded = SurfaceMetNone();
	o_notes.met = SurfaceMetNone();
	SurfaceHit h = SurfaceHitNone();
	precise float tol = SurfaceTolerance(a_px);
	o_notes.tol = tol;
	// The largest deformation bound and (54r F1) the largest weight term of this frame's character geometry widen the search (the acceptance stays
	// each candidate's own): a candidate within the window lies at most dist + window from the camera, so a window w >= tol + boundMax +
	// wMax (dist + w) reaches every acceptable one. A weight term of 1/2 or more is no skin (CaptureSkin leaves degenerate weights out): searched as 1/2.
	const float wMax = min(CharWeightErrMax(), 0.5);
	precise float reach = (tol + CharVersionBoundMax() + wMax * dist) / (1.0 - wMax);  // the production search (the diagnostics may search wider)
	precise float window = max(reach, a_search);
	o_notes.reach = reach;
	rays += 1u;
	bool found = SurfaceHitProbe(RayOriginAlong(P, V, window), -V, a_mask, window, tol, a_px.tracedErr, true, h, o_notes);
	[branch] if (!found)
	{
		rays += 1u;
		found = SurfaceHitProbe(RayOriginAlong(P, Nd, window), -Nd, a_mask, window, tol, a_px.tracedErr, false, h, o_notes);
		h.flags |= found ? kSurfNormalProbe : 0u;
	}
	[branch] if (!found)
	{
		// (F2-D) This frame's geometry alone decides, none accepted: the depth point lies BEHIND or inside a traced character surface -- one met
		// on the VIEW RAY in front of the point, within the production reach -- is "missed" (no answer); every other point is a world surface: a
		// character surface behind it on the view ray (a drawn part that is not traced lies in front of the traced one: brows, a hairline, hair
		// left to the shadow map), or one met only along the depth normal (the ground under a shoe). No mark (last frame's raster) takes part.
		// A version without a bound: the view ray meets its surface AT the point, within the acceptance to either side -- there in front and behind
		// are not told apart (a surface of this frame would be the pixel's own) and nothing bounds its error: no answer. Not along the depth normal.
		h.reason = o_notes.unbounded.d < 1e30 ? kSurfVersion : (o_notes.front.d < 0.0 && -o_notes.front.d <= reach ? kSurfMissed : kSurfNone);
		[branch] if (h.reason == kSurfVersion)
			o_notes.met = o_notes.unbounded;
		else if (h.reason == kSurfMissed)
			o_notes.met = o_notes.front;
		h.identity = SurfaceIdentityOf(h, o_notes.met);
		return h;
	}
	h.error = a_px.tracedErr;
	float3 ng, ns;
	CharSurfaceRecord record;
	[branch] if (SurfaceNormalsAt(h.inst, h.geom, h.prim, h.bary, ng, ns, record))
	{
		const float3 side = (h.flags & kSurfNormalProbe) != 0u ? Nd : V;
		h.ng = dot(ng, side) < 0.0 ? -ng : ng;
		h.ns = ns;
		h.flags |= kSurfRecord;
		ReceiverSurfaceAt(h, record, -side);
	}
	h.valid = h.reason == kSurfValid;
	h.identity = SurfaceIdentityOf(h, o_notes.met);
	return h;
}

// ---- (U2-1 / U2-3) The pixel's receiving surface as the ray segment takes it (RayOriginTable.hlsli RaySurface / RaySegmentOf): the ONE mapping of
// every pass. a_kind: what the pixel is -- kRoRecvWorld (no character surface: kSurfNone, or the view model a pass treats as a world pixel),
// kRoRecvNoAnswer (U1-3: the entry could not tell the surface), else a character receiver of the record h. a_pos: the surface position the
// pass takes (h.position; for direct light rays ReceiverLightStart: the sun, the lamps, the hair pass's skin).
// a_P / a_Nd / a_depthErr: the pixel's depth-buffer point, depth normal and depth error bound (a world pixel's surface).
// A character triangle: its record's geometric normal (h.ng, to the side the probe met); a triangle without a record (not expected: every drawn
// character shape has records while the entry is asked) has no geometric normal but the depth normal to that side. The error bound: the record's
// (h.error: the traced point's bound, the same on every axis -- each coordinate's rounding is within it).
// (contract S) THE class and the outer side of the receiver, decided here alone: an opaque character triangle (skin, armour, robes, thin cloth) is
// kRaySurfBody, its rays leave from the side it is seen from, along its reference normal (h.ref; Ng without a record), whichever way they go; a
// cut-out (lace, a hair card) is a thin sheet, two-sided; a world pixel as before. No pass picks or changes a side after this.
RaySurface RaySurfaceOf(SurfaceHit h, uint a_kind, float3 a_pos, float3 a_P, float3 a_Nd, float a_depthErr)
{
	[branch] if (a_kind == kRoRecvNoAnswer)
		return RaySurfaceMake(a_P, 0.0, 0.0, kRaySurfNone);
	[branch] if (a_kind == kRoRecvWorld || !h.valid)
		return RaySurfaceMake(a_P, a_Nd, a_depthErr, kRaySurfOpaque);
	const float3 probe = (h.flags & kSurfNormalProbe) != 0u ? -a_Nd : normalize(a_P);
	const float3 ng = (h.flags & kSurfRecord) != 0u ? h.ng : (dot(a_Nd, probe) > 0.0 ? -a_Nd : a_Nd);
	RaySurface s = RaySurfaceMake(a_pos, ng, h.error, h.material != 0u ? kRaySurfTwoSided : kRaySurfBody);
	[branch] if (s.kind == kRaySurfBody)
	{
		s.outer = any(h.ref != 0.0) ? h.ref : ng;
	}
	return s;
}
/// The pixel's kind from the entry's record alone (the passes without a BodyRecv: AO, the reflections, the hair pass's skin receiver); a_world: the
/// pass treats the pixel as a world one (its view model).
#define RaySurfaceKindOf(a_h, a_world) (((a_h).valid && !(a_world)) ? kRoRecvSmooth : (((a_h).reason == kSurfNone || (a_world)) ? kRoRecvWorld : kRoRecvNoAnswer))

#endif  // SURFACE_HIT_HLSLI
