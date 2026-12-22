#ifndef RAY_ORIGIN_TABLE_HLSLI
#define RAY_ORIGIN_TABLE_HLSLI
// (A2 contract) RO_NEW_PATH: this variant runs the new rules (the RT_NEW_RULES twins) or both rule sets (the diagnostic twins: Ray Probe / debug views,
// the capture record, Count Unanswered Lights, the replay policies). There every ray start, TMin, normal and decoder comes from the one table and the
// shared helpers. 0: an old-rule production variant, the only place where the former literal copies are still compiled (spec-r1-r2 A13: they keep
// its DXIL byte-identical); they are deleted with the old arm after the baseline is confirmed.
#if defined(RT_NEW_RULES) || defined(SUN_DEBUG) || defined(PL_DEBUG) || defined(PL_NEARSKIP) || defined(RT_COUNT_UNANSWERED) || defined(RT_POLICY_HAIR_TWIN) || \
	defined(RT_POLICY_SCENE_OFFSET) || defined(RT_POLICY_COVER) || defined(RT_POLICY_RECORD3)
#	define RO_NEW_PATH 1
#else
#	define RO_NEW_PATH 0
#endif
// (A2) RayOrigin, part 1: the receiver table (constants, error bounds, kinds, starts, character TMin, the smooth lift). No ray queries: Visibility.hlsli
// includes this part at its top (its constants are the library's), RayOrigin.hlsli (part 2, the restart queries) where it always was, so the
// kernels' intrinsic order and their old variants' DXIL stay as they were (spec-r1-r2 A13).
// (R1, specs\spec-r1-r2.md section 2.1) RayOrigin: the one ray start of the new rules. A ray starts on the surface, moved off it by the BOUND of the
// position's floating-point error along the geometric normal (Waechter & Binder, "A Fast and Robust Method for Avoiding Self-Intersection", RTG ch. 6;
// the variant of RTX Remix: along the geometric normal, the error summed over the transforms). No tuned bias, no TMin, no grazing term.
//
// The new rules' bits of the rules word (Params.y >> 10 of the sun, point and hair traces; RayTracing.h RulesWord). 0 - 6 are the old rules', 7 - 9 the replay's.
static const uint kRulesRayStart = 1u << 10u;   // R1
static const uint kRulesCharTable = 1u << 11u;  // R2 (set only with R1)
static const uint kRulesCarried = 1u << 12u;    // R2: this frame's scene holds the carried groups (hands, held items); old recordings do not
static const uint kRulesMarks = 1u << 13u;      // DepthMask's two low bits are this frame's skin and actor marks (else depth bits: never read them)
// A character pixel (marked) where the receiver probe finds no traced surface: the traced mesh is another pose or level of the drawn one. Ray start bias by
// the known mismatch of the casting mesh (Call of Duty: Modern Warfare's per-caster tBias): the old character TMin. Only for those pixels.
static const float kMismatchTMin = 6.0;

// The float spacing of the world coordinates (|x| up to 262144 units): the rasteriser's and the ray tracer's object transforms each round once.
static const float kRoWorldUlp = 1.0 / 64.0;
// The traversal's rounding: 256 ULP of the position's magnitude (RTG ch. 6 intScale).
static const float kRoTraversal = 256.0 / 8388608.0;
// The reconstruction from depth. Device depth is linear in 1 / r along a pixel's ray, so a depth step s moves the point by r^2 / rNear x s (rNear: the
// point at device depth 0). Four steps of 2^-24: the stored depth, the NDC coordinate, two matrix rows.
static const float kRoDepthSteps = 4.0 / 16777216.0;

// This pixel's bounds, set once in a kernel's main under the new rules.
static float g_roDepthErr = 0.0;
static float g_roTracedErr = 0.0;

/// The position error of a point the ray tracer found itself (a hit): a_path = the length of the path to it.
float RayOriginTracedError(float a_path)
{
	return kRoWorldUlp + kRoTraversal * a_path;
}

/// The position error of a point reconstructed from the depth buffer: a_r its distance from the camera, a_rNear that of its pixel's ray at device depth 0.
float RayOriginDepthError(float a_r, float a_rNear)
{
	return RayOriginTracedError(a_r) + a_r * a_r / max(a_rNear, 1e-3) * kRoDepthSteps;
}

// ---- (A2, plan-unification "起点、法线、分类各一份") The receiver's ray starts: ONE table for every pass (sun, points, remainder, AO, hair,
// reflections, fog). Every kernel takes its start, its character TMin and its receiver tolerance from here; the values that legitimately differ
// are named rows below, each with its precedent, never a kernel's own copy. (Waechter & Binder, RTG ch. 6: one offset function; Hanika 2021,
// RTG II ch. 4: one smooth start.) The old rules' per-kernel biases (Bias.x - w, the 2 - 6 u point ramp, the AO graze offset) stay in the old
// arm only, untouched, until D2 is accepted (spec-r1-r2 section 3).
//
// The raster / ray tracing mismatch of animated geometry (skinning, wind, a one-frame-old pose): a traced surface within this of the pixel is the
// drawn one (the receiver probe's acceptance, the world restart's own-surface reach). The old rules add a distance term (0.002 / u, at most 1.75 u).
static const float kRoMeshTolerance = 0.75;
static const float kRoMeshTolPerUnit = 0.002;
static const float kRoMeshTolMax = 1.75;
// The receiver probe reaches this far to either side of the pixel (along the view ray, else along the depth normal).
static const float kRoProbeReach = 4.0;

/// The receiver probe's acceptance window (Visibility.hlsli ReceiverAt / BodyKeyAt, TraceAOCS, TraceReflectCS): the mesh mismatch plus, (R2) with the
/// character table, nothing that depends on the camera but the depth's own error (g_roDepthErr, set first); the old distance term otherwise.
/// A macro: as a function call it reordered the point kernel's intrinsic declarations, and its old variants' DXIL must stay byte-identical (A13).
#define RayOriginReceiverTolerance(a_dist, a_charTable) \
	((a_charTable) ? kRoMeshTolerance + g_roDepthErr : min(kRoMeshTolerance + kRoMeshTolPerUnit * (a_dist), kRoMeshTolMax))

// ---- (U1-2, refout contract "character RT shadow" U1) The receiving surface's ONE entry (Visibility.hlsli SurfaceHitAt): which variants compile it.
// The RT_NEW_RULES twins and the plugin's own diagnostic variants; never an old-rule production variant (RO_NEW_PATH 0) and never a replay policy
// build (RT_POLICY_*): those keep the former probe byte for byte until the old path's cleanup unit (contract E1).
#if (defined(RT_NEW_RULES) || defined(SUN_DEBUG) || defined(PL_DEBUG) || defined(PL_NEARSKIP) || defined(RT_COUNT_UNANSWERED)) && !defined(RT_POLICY_HAIR_TWIN) && \
	!defined(RT_POLICY_SCENE_OFFSET) && !defined(RT_POLICY_COVER) && !defined(RT_POLICY_RECORD3)
#	define RO_SURFACE_HIT 1
#else
#	define RO_SURFACE_HIT 0
#endif
#if RO_SURFACE_HIT
// The acceptance of a traced surface as the drawn one is an ERROR INTERVAL, not a tuned distance (the report's section 3.2): the drawn point and the
// traced point are the same point when they lie within the sum of
//   the depth error       the drawn point's own bound: RayOriginDepthError (its transform's rounding and the depth reconstruction's steps);
//   the projection error  the pixel's ray is known to RayOriginDepthSteps of its distance across the view; on a surface seen at the angle whose
//                         cosine is a_cos that moves the point along the ray by tan of that angle (a surface seen flatter than kRoMinFacing has
//                         no better bound than the one at kRoMinFacing);
//   the transform error   the traced point's own bound: RayOriginTracedError;
//   the deformation bound 0 when the traced geometry's deformation version is this frame's (CharacterNormals.hlsli CharVersionAt), the bound of
//                         its bones' displacement when its pose is an older frame's, and no acceptance at all when there is no such bound.
static const float kRoMinFacing = 1.0 / 64.0;
#define RayOriginProjectionError(a_r, a_cos) ((a_r) * kRoDepthSteps * sqrt(saturate(1.0 - (a_cos) * (a_cos))) / max((a_cos), kRoMinFacing))
#define RayOriginSurfaceTolerance(a_depthErr, a_projErr, a_tracedErr, a_deform) ((a_depthErr) + (a_projErr) + (a_tracedErr) + (a_deform))
#endif

// The receiver's kind (Visibility.hlsli BodyRecv.smooth; the AO, hair and reflection passes take the same kinds).
static const uint kRoRecvWorld = 0u;   // a world surface (or no character at the pixel)
static const uint kRoRecvSmooth = 1u;  // an opaque character triangle with a surface record: the Hanika start (direct light only)
static const uint kRoRecvFlat = 2u;    // an opaque character triangle without a record (or a pass without the records): the probe hit, off its side
static const uint kRoRecvCard = 3u;    // a drawn character cut-out (a hair card, lace): the probe hit, off the card to the ray's side
static const uint kRoRecvMissed = 4u;  // a marked character pixel without a traced surface at it (another pose / LOD of the drawn mesh)
static const uint kRoRecvHair = 5u;    // kRoRecvCard, and hair
#if RO_SURFACE_HIT
// (U1-3) NO ANSWER: the receiving surface's entry (SurfaceHit.hlsli SurfaceHitAt) could not tell the pixel's surface (a traced character surface met on
// the view ray in front of the pixel and none accepted, more than one surface, the surface at the pixel of an older version without a bound). The passes trace
// nothing from such a pixel: it is a missing sample, filled from a valid neighbour on its surface or, without one, left to its channel's answer
// without ray tracing (package/Shaders/Common/NoAnswerFill.hlsli). No TMin stands in for the missing surface.
static const uint kRoRecvNoAnswer = 6u;
// The entry is asked where the pixel lies inside a character's bounds (camera-relative xyz, radius; 0 = none) grown by this margin: the same in
// every pass (the sun's kSunBodyMargin and the lamps' kClothBoundsMargin are this value), so that no pass asks where another does not.
static const float kRoRecvBoundsMargin = 8.0;
#define RayOriginInBounds(a_P, a_sphere) \
	((a_sphere).w > 0.0 && dot((a_P) - (a_sphere).xyz, (a_P) - (a_sphere).xyz) <= ((a_sphere).w + kRoRecvBoundsMargin) * ((a_sphere).w + kRoRecvBoundsMargin))
#endif

/// The scene ray's start: the pixel, moved off its surface by the depth's error bound -- also on a character (its mesh is not in the scene; a foot sunk
/// into the floor must not start below the floor).
/// (Macros, here and below: as function calls they reordered the old variants' intrinsic declarations, spec-r1-r2 A13.)
#define RayOriginScene(a_P, a_N, a_depthErr) ((a_P) + (a_N) * (a_depthErr))

/// The start on a probe hit (a point the ray tracer found): off the hit along a_n (its visible side) by the traced error bound a_err.
#define RayOriginProbeHit(a_hit, a_n, a_err) ((a_hit) + (a_n) * (a_err))

/// A card receiver (kRoRecvCard / kRoRecvHair: a hair card, lace) has two lit sides: its start is the probe hit, off the card to the ray's side by the
/// traced error bound (Waechter & Binder: the offset goes to the side the ray leaves from).
#define RayOriginCard(a_hit, a_n, a_dir, a_err) ((a_hit) + (a_n) * (dot((a_n), (a_dir)) >= 0.0 ? (a_err) : -(a_err)))

/// The OLD rules' offset along the normal (Bias.x + Bias.y x distance: a tuned bias, not an error bound) and their character TMin (Bias.z / Bias.w):
/// rows of this table only for the new-rules variants' switch-off arms (e.g. One Start in Every Pass off) until those switches are retired.
#define RayOriginOldBias(a_bx, a_by, a_dist) ((a_bx) + (a_by) * (a_dist))
/// The old rules' hair-pass character TMin (TraceHairCS: from the hair hit itself, the receiving triangle excluded by id).
static const float kRoOldHairTMin = 0.02;
/// The old rules' hair-pass start: the receiver point itself (no offset; kRoOldHairTMin and the receiving triangle's id keep the ray off it).
#define RayOriginOldHairStart(a_P) (a_P)
/// A start moved a_off along a_dir (TraceFogCS: a froxel point's rays toward the light / the sun).
#define RayOriginAlong(a_P, a_dir, a_off) ((a_P) + (a_dir) * (a_off))
/// (R1) A point in air (a fog froxel) has no surface and no position error to leave: its rays start at it.
static const float kRoAirStart = 0.0;
/// The old rules' fixed start offset of the fog pass (C.Lights.z, a tuned distance along the normal / the ray): the switch-off arm of its
/// kFlagRayStart until that switch is retired.
#define RayOriginOldOffset(a_off) (a_off)
/// The old rules' character TMin (C.Bias.z of the point and reflection passes: a tuned distance), the switch-off arm of One Start in Every Pass.
#define RayOriginOldCharTMin(a_bz) (a_bz)
/// The sun pass's old character TMin (its C.Bias.w: the character ray ignores hits closer than this) and its coverage probe length (C.Bias.z:
/// the probes start this far in front of the pixel, on the view ray). Old rules' rows, until those rules are retired.
#define RayOriginOldSunCharTMin(a_bw) (a_bw)
#define RayOriginSunProbeLength(a_bz) (a_bz)
/// (47h) The old rules' AO graze offset: up to this much more start offset at a character pixel for a ray along the surface (units).
static const float kRoOldAoGraze = 1.5;
/// (R3, spec-r1-r2 A12) A card receiver's near range: a cut-out of the receiving character met nearer than this (AO: its C.Extra.x, the old
/// character TMin) is the card's own twin or layer, not an occluder (AO_OWN_CARD).
#define RayOriginCardNearRange(a_range) (a_range)

// (A2 r9) The ray-interval distances that were local constants of the passes, one row each:
static const float kRoFirstPersonNear = 96.0;  // first person: a pixel nearer than this is the view model (arms, weapon); its own rules
static const float kRoHairNear = 1.0;          // the hair pass's camera probe starts this far from the camera
static const float kRoNearReleaseT = 1.0;      // (53ai) Own Body: Facet-Scale Hits Ignored: an own hit on the same sheet nearer than this
static const float kRoSkinMapCap = 1.0;        // (54p item 5) Skin Facing From the Normal Map: the most a skin receiver's own-shape release reaches (Visibility.hlsli SkinMapBegin)
// (V1 F2) Skin Facing: Fade Near Own Bumps: an own entry on the same stretch of skin fades (Visibility.hlsli SkinMapFadeWeight) up to this distance,
// fully to kRoSkinMapCap, nothing from here on. Basis (captures 20261220-153454 / -155637, probes of the dark face pixels): the coarse FaceGen head's
// bump entries lie at t p50 1.0 / 1.6, p90 1.4 / 3.3 (front / side light); the jaw cast on the neck at t p50 2.6, the nose tip cast at 0.6 (kept by
// the fade's angle and N.L terms and the sheet test only in part: 8 - 18 % of those pixels lighten, mean +0.25 - 0.34 visibility).
static const float kRoSkinFadeReach = 3.0;
static const float kRoMateT = 0.25;            // (R3) a hair receiver's own front / back mate: this near (and its texcoord within kVisMateTexels)
static const float kRoSheetT = 0.06;           // (53bb) a hit within this of the previous one on the same shape is its coincident back sheet
/// (47x) The old rules' Close-Contact Shadows on Characters (point pass): the character TMin from this (units) up to the old character TMin
/// where the light grazes the surface (N.L below kRoOldCloseContactGraze).
static const float kRoOldCloseContactTMin = 2.0;
static const float kRoOldCloseContactGraze = 0.3;
/// A carried light's carrier is not tested past the light minus the clearance (C.Extra.w of the point pass): the owner's tMax.
#define RayOriginOwnerClearance(a_clearance) max((a_clearance), 0.0)
#define RayOriginOwnerTMaxFrom(a_len, a_clear) max((a_len) - (a_clear), 0.0)  // a_clear: RayOriginOwnerClearance, computed once
#define RayOriginOwnerTMax(a_len, a_clearance) RayOriginOwnerTMaxFrom(a_len, RayOriginOwnerClearance(a_clearance))
/// The old rules' smooth-start lift along Ns (53v: Visibility.hlsli kBodySmoothEps; the new rules lift by RayOriginTracedError) and the near
/// ray's start on the receiving surface (53ao: kVisNearEps; Hanika 2021 / Cycles offset the shadow ray only by a hair).
static const float kRoOldSmoothLift = 0.02;
static const float kRoNearStart = 0.05;
/// (S0.4 replay policy RT_POLICY_SCENE_OFFSET, tools\screplay only) The scene ray's reference start: the Waechter-Binder scale alone (256 ULPs of
/// the position's magnitude, 2^-23 per unit, no grazing term) along a_N, from a start a_from that production moved a_oldOff along a_N.
static const float kRoSceneRefPerUnit = 256.0 / 8388608.0;
static const uint kVisBbSceneRef = 2u;  // the rules word's bit 8 (g_visBb bit 1): the replay policy that selects RayOriginSceneRef (tools\screplay only)
#define RayOriginSceneRef(a_from, a_N, a_oldOff, a_dist) RayOriginScene((a_from), (a_N), kRoSceneRefPerUnit * (a_dist) - (a_oldOff))

/// The character ray's start toward a_dir: Visibility.hlsli ReceiverStart (its only definition): kRoRecvSmooth / kRoRecvFlat start where the probe made the
/// start; a card (kRoRecvCard / kRoRecvHair) has two lit sides and starts off the hit to the ray's side by the traced error bound; any other pixel at
/// RayOriginScene.

/// The character ray's TMin. 0 for every receiver (the own triangle is excluded by its id, not by distance), except a marked pixel the probe missed:
/// the traced mesh is known not to be the drawn one, the per-caster bias of Call of Duty: Modern Warfare (kMismatchTMin, the old character TMin).
#define RayOriginCharTMin(a_kind) ((a_kind) == kRoRecvMissed ? kMismatchTMin : 0.0)
#if RO_SURFACE_HIT
/// (contract E2) The same row under the name of its only remaining producer in these variants: the switch-off arm of "New Rules: Character Table"
/// (kRulesCharTable off: the former receiver probe, which still names a missed pixel kRoRecvMissed). With the table on the receiving surface's entry
/// never makes that kind (a pixel without an answer is kRoRecvNoAnswer and is not traced), so this is 0 there.
#	define RayOriginCharTMinTableOff(a_kind) RayOriginCharTMin(a_kind)
#endif

// ---- (U2, refout contract "character RT shadow" U2-1 / U2-2 / U2-3) THE ray segment: the ONE place where a visibility ray of the new rules gets its
// start, direction, TMin and TMax (the sun, the lamps' slots and remainder, the direct fills, the hair pass, AO, the reflections' rays and their
// sun and lamp rays, the fog's lamps and sun, the lamps on water). Which variants compile it: those with the receiving surface's entry
// (RO_SURFACE_HIT) and the fog kernel (one DXIL, no old twin; it asks for it with RO_FOG_SEGMENT), never an old-rule production variant and never
// a replay policy build (contract E1: they keep their DXIL byte for byte). Its callers use it only in the arm whose switches are on (New Rules: Ray
// Start, Character Table and, where the pass has it, One Start); a switched-off arm keeps its former start (contract E2).
#if RO_SURFACE_HIT || (defined(RO_FOG_SEGMENT) && !defined(RT_POLICY_HAIR_TWIN) && !defined(RT_POLICY_SCENE_OFFSET) && !defined(RT_POLICY_COVER) && \
						!defined(RT_POLICY_RECORD3))
#	define RO_RAY_SEGMENT 1
#else
#	define RO_RAY_SEGMENT 0
#endif
#if RO_RAY_SEGMENT
// The receiving surface as the segment takes it (U2-1: the surface position of the receiving surface's record, its unit geometric normal Ng to the
// side it was seen from, its position error bound per axis). A character receiver: SurfaceHit.hlsli RaySurfaceOf (the entry's record; (contract S)
// an opaque one with its outer side, the reference normal); a world pixel: its depth-buffer point, the depth
// normal (the geometric normal of the drawn triangle as the depth buffer gives it) and the depth's error bound; a traced hit: the hit, its
// triangle's normal and the traced error bound; a fog froxel: a point in air.
static const uint kRaySurfOpaque = 0u;    // a world, water or hit surface (Ng to the side it was seen from); a ray leaves from the side it goes to (U2-1)
static const uint kRaySurfTwoSided = 1u;  // a cut-out card (hair, lace, a leaf) or a transmission receiver: two lit sides
static const uint kRaySurfAir = 2u;       // a point in air: no surface, no position error to leave (Ng 0)
static const uint kRaySurfNone = 3u;      // no receiving surface (U1-3: no answer): no ray, no sample (the channel's no-answer code)
static const uint kRaySurfBody = 4u;      // (contract S) an opaque character receiver: every ray leaves from its outer side (outer), whichever way it goes
struct RaySurface
{
	float3 p;
	float3 ng;
	float3 err;
	uint kind;
	float3 outer;  // (contract S) kRaySurfBody: the unit reference normal of the seen side (SurfaceHit.hlsli RaySurfaceOf); 0 else
};
RaySurface RaySurfaceMake(float3 a_p, float3 a_ng, float3 a_err, uint a_kind)
{
	RaySurface s;
	s.p = a_p;
	s.ng = a_ng;
	s.err = a_err;
	s.kind = a_kind;
	s.outer = 0.0;
	return s;
}
/// U2-3: the receiving surface is valid (the channels' one test before any ray: no answer = kRaySurfNone).
#	define RaySurfaceValid(a_s) ((a_s).kind != kRaySurfNone)
// The kernel is in the segment's arm for this pixel (set by the kernel once its switches are known; RayOrigin.hlsli WorldRestart reads it), and the
// world restart's surface (WorldRestart / RoSmoothStart: the traced point a blocked world ray starts again from; the caller builds its segment).
static bool g_roSegArm = false;
static RaySurface g_roRestart;

// What the segment goes to: a point on a light (a_point: the light's sampled point; a_clear: the lamp end's clearance, a property of the lamp --
// the fixture clearance PLSource.Info.y, the carrier's yield, the reflections' 24 units + 3 %; contract E3: values as they were, until R5's fixture
// part rule -- and a_litWithin: an interval no longer than this is inside the clearance, lit without a ray, the former threshold of the pass), or a
// direction to the scene's bound (a_bound: the pass's scene bound -- the sun's kMaxRayLength row, AO's ray length, a reflection's range). A beam or
// aimed fill inside an interior also ends where the ray leaves the interior's box (the box and its margin: C.Rect / C.Bounds of the pass).
struct RayTarget
{
	float3 at;
	bool toPoint;
	float clear;
	float litWithin;
	float bound;
	bool inBox;
	float3 boxLo;
	float3 boxHi;
	float boxMargin;
	float carrier;
};
RayTarget RayTargetLamp(float3 a_point, float a_clear, float a_litWithin)
{
	RayTarget t;
	t.at = a_point;
	t.toPoint = true;
	t.clear = a_clear;
	t.litWithin = a_litWithin;
	t.bound = 0.0;
	t.inBox = false;
	t.boxLo = 0.0;
	t.boxHi = 0.0;
	t.boxMargin = 0.0;
	t.carrier = 0.0;
	return t;
}
RayTarget RayTargetToward(float3 a_dir, float a_bound)
{
	RayTarget t = RayTargetLamp(a_dir, 0.0, 0.0);
	t.toPoint = false;
	t.bound = a_bound;
	return t;
}
/// A carried light (contract E3: the carrier's yield, C.Extra.w of the point and hair passes): the carrier's own instances are not tested past the
/// light's point less this (RaySegment.ownerTMax, the filters' ownerTMax).
RayTarget RayTargetCarrier(RayTarget a_t, float a_clearance)
{
	RayTarget t = a_t;
	t.carrier = RayOriginOwnerClearance(a_clearance);
	return t;
}
RayTarget RayTargetInBox(RayTarget a_t, bool a_on, float3 a_lo, float3 a_hi, float a_margin)
{
	RayTarget t = a_t;
	t.inBox = a_on;
	t.boxLo = a_lo;
	t.boxHi = a_hi;
	t.boxMargin = a_margin;
	return t;
}

// The segment. state: kRaySegEmit trace [tMin, tMax] = [0, tMax] from origin along the unit dir; kRaySegLit no ray: the interval is empty because
// the lamp's clearance reaches the start, or the start is the light's sampled point (lit by the clearance rule, as before); kRaySegNone no ray and no
// sample (no receiving surface, a non-finite start or direction, a zero direction toward the scene bound). lampDist: the start's distance to the light's point (the behind-the-lamp check; 1e30 toward a direction).
static const uint kRaySegEmit = 0u;
static const uint kRaySegLit = 1u;
static const uint kRaySegNone = 2u;
/// U2-2: the segment's TMin, the same for every ray (the receiving triangle is excluded by its identity, never by a distance). The character
/// queries of the segment's arm read it (Visibility.hlsli CharacterTable, TraceHairCS HairCharBlocked).
static const float kRaySegTMin = 0.0;
struct RaySegment
{
	float3 origin;
	float3 dir;
	float tMin;
	float tMax;
	float lampDist;
	float ownerTMax;
	uint state;
};

// (U2-3) The counters of the segment (one framework, every pass: each kernel adds them once per wave to its counter buffer, the Backend reads them
// back with the pass's other words; Diagnostics shows them). A candidate on the receiving triangle itself, counted before any filter drops a
// candidate (RO_SEG_SELF_HIT at the head of each receiving-triangle filter), split by the side its ray left from (contract S; until 54u: by the
// lift):
//   [0] the start is on the side the ray goes to (a cut-out, any surface but an opaque character's): it never meets its own plane; expected 0;
//   [1] the start is on an opaque character's outer side and the ray stays there (Ng . dir > 0): it never meets its own plane; expected 0;
//   [2] the start is on the outer side and the ray goes to the other one (Ng . dir <= 0): it crosses its own plane right after the start, so the
//       receiving triangle is met whenever the crossing lies on it, and is left out by its identity: diagnostic, no expected value;
// [3] a blocking hit at or behind the light's point (RaySegCountHit); [4] a segment with an empty interval (in the clearance, or no valid segment).
static uint g_roSegSelf = 0u;
static uint g_roSegSelfOuter = 0u;
static uint g_roSegSelfAcross = 0u;
static uint g_roSegBehind = 0u;
static uint g_roSegEmpty = 0u;
// The last segment's surface is an opaque character's (kRaySurfBody) and its unit geometric normal to the side it was seen from (the [1] / [2]
// split): set by RaySegmentOf alone, for every segment (a pixel may ask for a skin receiver's surface and then trace from a hair card's).
static bool g_roSegBody = false;
static float3 g_roSegNg = 0.0;
// (U2-3) The sample a channel function just made had no valid segment (kRaySegNone): its caller leaves it out of the estimate -- not lit, not
// blocked, no weight -- and, with no valid sample left at the pixel, writes the channel's no-answer code (B2 of the U2 review: one rule).
static bool g_roSegVoid = false;
#	define RO_SEG_SELF_HIT(a_dir)                                                                   \
		[branch] if (g_roSegArm)                                                                           \
		{                                                                                                   \
			if (!g_roSegBody)                                                                             \
				g_roSegSelf += 1u;                                                                          \
			else if (dot(g_roSegNg, (a_dir)) > 0.0)                                                      \
				g_roSegSelfOuter += 1u;                                                                     \
			else                                                                                          \
				g_roSegSelfAcross += 1u;                                                                    \
		}

/// The box exit of a beam / aimed fill (the former ExitDistance of the point and fog passes, as a row of the segment).
float RaySegExit(float3 a_origin, float3 a_dir, float3 a_lo, float3 a_hi, float a_margin)
{
	float tExit = 1e30;
	[unroll] for (uint a = 0u; a < 3u; ++a)
	{
		if (a_dir[a] > 1e-6)
			tExit = min(tExit, (a_hi[a] - a_origin[a]) / a_dir[a]);
		else if (a_dir[a] < -1e-6)
			tExit = min(tExit, (a_lo[a] - a_origin[a]) / a_dir[a]);
	}
	return max(tExit, 0.0) + a_margin;
}

/// THE ray segment (U2-1, U2-2, U2-3).
/// U2-1 the start: the surface position moved off by the projection of its error box on its unit geometric normal, dot(|Ng|, err) (Waechter & Binder,
///   RTG ch. 6) -- nothing else: no tuned bias, no part or material term ((contract T) the user's relief tolerance of skin is in the surface
///   position the direct light passes hand in: SurfaceHit.hlsli ReceiverLightStart). The side: (contract S) an opaque character receiver
///   (kRaySurfBody) always its outer one, along its reference normal; every other surface along Ng to the exit side of the ray (the side of Ng the
///   ray goes to: a ray never crosses its own plane, so it never meets its own triangle -- the receiving-triangle counter); whether a sample behind an opaque surface is dark is the rays' business, not the start's. A point in air does not move.
/// U2-2 the interval: the direction from the moved start, unit; TMin 0; TMax the scene's bound, or the float below (distance from the moved start to
///   the light's point - the lamp end's clearance), and no farther than an interior's box exit where the pass asks for it.
/// U2-3 no surface, a zero or non-finite direction: no ray, no sample; an interval no longer than a_litWithin: no ray, lit (the clearance rule).
RaySegment RaySegmentOf(RaySurface a_s, RayTarget a_t)
{
	RaySegment g;
	g.origin = a_s.p;
	g.dir = 0.0;
	g.tMin = kRaySegTMin;
	g.tMax = 0.0;
	g.lampDist = 1e30;
	g.ownerTMax = 0.0;
	g.state = kRaySegNone;
	g_roSegBody = a_s.kind == kRaySurfBody;
	g_roSegNg = a_s.ng;
	[branch] if (a_s.kind == kRaySurfNone)
		return g;
	const float3 toward = a_t.toPoint ? a_t.at - a_s.p : a_t.at;
	const float3 n = dot(a_s.ng, toward) < 0.0 ? -a_s.ng : a_s.ng;  // the exit side (Ng 0 in air: no offset)
	g.origin = a_s.p + (a_s.kind == kRaySurfBody ? a_s.outer * dot(abs(a_s.ng), a_s.err) : n * dot(abs(n), a_s.err));
	const float3 L = a_t.toPoint ? a_t.at - g.origin : a_t.at;
	const float len = length(L);
	// U2-3: a non-finite start or direction (or a zero direction toward the scene bound): no ray, no sample. A zero length toward a light's point
	// (the start on the light's sampled point) lies inside its clearance: lit by the clearance rule.
	[branch] if (!(len < 1e30) || !all(abs(g.origin) < 1e30) || !(len > 0.0 || a_t.toPoint))
	{
		g_roSegEmpty += g_roSegArm ? 1u : 0u;
		return g;
	}
	[branch] if (!(len > 0.0))
	{
		g.lampDist = 0.0;
		g.state = kRaySegLit;
		g_roSegEmpty += g_roSegArm ? 1u : 0u;
		return g;
	}
	g.dir = L / len;
	float tMax = a_t.bound;
	[branch] if (a_t.toPoint)
	{
		g.lampDist = len;
		g.ownerTMax = RayOriginOwnerTMaxFrom(len, a_t.carrier);
		const float reach = len - a_t.clear;
		tMax = reach > 0.0 ? asfloat(asuint(reach) - 1u) : reach;  // the float below: the light's own end never in the interval
	}
	[branch] if (a_t.inBox)
	{
		tMax = min(tMax, RaySegExit(g.origin, g.dir, a_t.boxLo, a_t.boxHi, a_t.boxMargin));
	}
	g.tMax = tMax;
	g.state = tMax > a_t.litWithin ? kRaySegEmit : kRaySegLit;
	g_roSegEmpty += (g_roSegArm && g.state == kRaySegLit) ? 1u : 0u;  // the segment's arm only (a switched-off arm makes no segment)
	return g;
}

/// The part of a segment up to a_to (the first of the smooth world start's two pieces; no other use).
RaySegment RaySegmentUntil(RaySegment a_g, float a_to)
{
	RaySegment g = a_g;
	g.tMax = min(a_g.tMax, a_to);
	return g;
}
/// The part of a segment from a_from on (the smooth world start's two pieces around its own plane's crossing, RayOrigin.hlsli RoSmoothStart: the same
/// segment, its interval split; no other use).
RaySegment RaySegmentFrom(RaySegment a_g, float a_from)
{
	RaySegment g = a_g;
	g.origin = a_g.origin + a_g.dir * a_from;
	g.tMax = a_g.tMax - a_from;
	g.lampDist = a_g.lampDist - a_from;
	g.ownerTMax = max(a_g.ownerTMax - a_from, 0.0);
	return g;
}

/// (U2-3) A traced segment's answer: a blocking hit at or behind the light's point (the interval must never reach it) is counted.
void RaySegCountHit(RaySegment a_g, bool a_blocked, float a_tHit)
{
	g_roSegBehind += (a_blocked && a_g.state == kRaySegEmit && a_tHit >= a_g.lampDist) ? 1u : 0u;
}

/// (U2-3) A kernel's counter words: once per wave, after its rays (a_buf: its counter buffer, a_word: the first of five words, in the order above).
#	define RO_SEG_COUNTER_ADD(a_buf, a_word, a_value)                                                       \
		{                                                                                                   \
			const uint roSegSum = WaveActiveSum(a_value);                                                     \
			uint roSegPrev;                                                                                   \
			if (WaveIsFirstLane() && roSegSum != 0u)                                                         \
				a_buf.InterlockedAdd((a_word) * 4u, roSegSum, roSegPrev);                                   \
		}
#	define RO_SEG_COUNTERS_FLUSH(a_buf, a_word)                                                           \
		{                                                                                                   \
			RO_SEG_COUNTER_ADD(a_buf, (a_word) + 0u, g_roSegSelf)                                           \
			RO_SEG_COUNTER_ADD(a_buf, (a_word) + 1u, g_roSegSelfOuter)                                      \
			RO_SEG_COUNTER_ADD(a_buf, (a_word) + 2u, g_roSegSelfAcross)                                     \
			RO_SEG_COUNTER_ADD(a_buf, (a_word) + 3u, g_roSegBehind)                                         \
			RO_SEG_COUNTER_ADD(a_buf, (a_word) + 4u, g_roSegEmpty)                                          \
		}
#else
#	define RO_SEG_SELF_HIT(a_dir)
#endif

// The flat receiver probe's answer (RayLibFilters.inl RL_F_FLAT_RECEIVER: TraceAOCS ReceiverProbe, TraceReflectCS ReflectReceiverProbe; the passes
// without the surface records): the receiving triangle (instance, geometry, primitive), excluded from its own rays by id, and whether it is a cut-out.
static uint3 g_roRecvId = 0xFFFFFFFFu;
static bool g_roRecvCard = false;

/// The smooth surface's heights at a point of a triangle (Hanika 2021: dot(P - p_i, n_i) = sum_j b_j e_ij, e_ij the corner j's height over the
/// tangent plane of corner i; the records store the two off-diagonal heights per corner): declares d0, d1, d2. A macro, as RAY_ORIGIN_SMOOTH_LIFT.
#define RAY_ORIGIN_SMOOTH_HEIGHTS(d0, d1, d2, b0, b1, b2, e0, e1, e2) \
	const float d0 = b1 * e0.x + b2 * e0.y, d1 = b0 * e1.x + b2 * e1.y, d2 = b0 * e2.x + b1 * e2.y

// The character smooth start's lift is clamped (Remix calcShadowTerminatorOffset maxLength, 2 cm): the records hold no triangle area to fade a large
// triangle's lift by (spec-r1-r2 A3). The world records' lift is not clamped (F4: those triangles' records bound it by their own heights).
static const float kRoSmoothMaxLift = 1.4;

/// The point lifted onto the smooth surface (Hanika 2021, RTG II ch. 4: P' = P - sum_i b_i min(0, d_i) n_i; Cycles shadow_ray_smooth_surface_offset;
/// RTX Remix calcShadowTerminatorOffset). The one smooth start of characters (Visibility.hlsli SmoothStartAt) and world surfaces (RoSmoothStart).
/// A macro: as a function it reordered the point kernel's DXIL (spec-r1-r2 A13: the old variants must stay byte-identical).
#define RAY_ORIGIN_SMOOTH_LIFT(p, b0, b1, b2, n0, n1, n2, d0, d1, d2) \
	((p) - ((b0) * min((d0), 0.0) * (n0) + (b1) * min((d1), 0.0) * (n1) + (b2) * min((d2), 0.0) * (n2)))

#endif  // RAY_ORIGIN_TABLE_HLSLI
