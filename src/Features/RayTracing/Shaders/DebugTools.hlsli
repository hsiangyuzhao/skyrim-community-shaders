// (53z) Ray-tracing occluder diagnostics: the output path of the production traces (TracePointLightsCS PL_DEBUG, TraceShadowsCS SUN_DEBUG).
//
// Included only by those debug variants (CMakeLists.txt compiles them as separate blobs; the normal variants never include this file, so
// their DXIL is byte-identical to the package before). Nothing here decides anything: the production functions call the DBG_* hooks at
// the points where THEY accept, reject or delay a candidate, and the hooks only write down what was decided. Precedent: UE5's ray-tracing
// debug view modes (Instances / Triangles / Barycentrics / Hit Kind), NVIDIA Nsight Graphics' acceleration-structure viewer and PIX pixel
// history -- none of them can attach to this hybrid D3D11 + D3D12 game, so the equivalents run in engine.
//
// The includer defines the three registers first: DBG_TABLE_REG (t, raw SRV), DBG_PIXEL_REG (u, R32G32_UINT), DBG_PROBE_REG (u, raw UAV).
// Layouts are mirrored by src/Features/RayTracing/RayProbe.h (C++): change both together.

ByteAddressBuffer DbgTable : register(DBG_TABLE_REG);    // header (kDbgHeaderWords) + per TLAS instance uint2 + per member geometry uint
#if defined(RT_POLICY_RECORD3)
// (S0.4 round 6, replay-only) a third word: bits 0 - 11 every release rule, bits 16 - 31 every committed blocker class seen on the sample's rays.
RWTexture2D<uint4> DbgPixel : register(DBG_PIXEL_REG);
#else
RWTexture2D<uint2> DbgPixel : register(DBG_PIXEL_REG);   // the per-pixel record of the selected debug view
#endif
RWByteAddressBuffer DbgProbe : register(DBG_PROBE_REG);  // the single-pixel ray probe record

// --- Table header (words).
static const uint kDbgHeaderWords = 16u;
static const uint kDbgWordMode = 0u;    // bits 0-3 view, 4-7 light, 8 probe, 16-23 class filter (0 = all)
static const uint kDbgWordPixel = 1u;   // probe pixel x | y << 16
static const uint kDbgWordSerial = 2u;  // probe serial (echoed into the record: the CPU matches it)
static const uint kDbgWordCount = 3u;   // TLAS instances described
static const uint kDbgViewNone = 0u, kDbgViewBlockers = 1u, kDbgViewGeometry = 2u;
// (U1-2) "Characters: Receiver Match" (the sun trace's debug variants with characters): the per-pixel record of the receiving surface's entry
// (Visibility.hlsli SurfaceHitAt), searched kDbgRecvSearch to either side of the pixel so that a surface the tolerance refuses is still measured.
//   x: bits 0 - 3 the part class of the receiving surface (not valid: of the nearest drawn character surface; kPartUnknown none);
//      bits 4 - 6 why: the entry's own reason (kSurf*: 0 valid, 1 a world surface, 2 no answer -- missed --, 3 ambiguous, 4 version; F2-D);
//      bit 7 skin mark, 8 actor mark, 9 inside a character's bounds (asked), 10 found along the depth normal, 11 has a surface record, 12 version
//      assumed (a recording before the versions), 13 an older pose accepted by its bound, 14 a drawn surface was met within the search;
//      bits 15 - 16 the candidates accepted (3 = more);
//      bits 17 - 19 the FORMER receiver probe's kind at this pixel (kRoRecv*: 0 world, 1 smooth, 2 flat, 3 card, 4 missed, 5 hair) with the sun's
//      former footprint, bit 20 its triangle is the entry's; bits 21 - 23 and bit 24 the same with the lamps' former footprint;
//      bit 25 the receiving surface is a cut-out; bits 26 - 31 (F2-D) the production search's window (SurfaceProbeNotes::reach) in quarter
//      octaves from 1/256, rounded up: reach <= 2^(code / 4 - 8) (0: at most 1/256; 63 = more).
//   y: float bits of the traced surface's distance from the drawn point along the probe (valid: the receiver's; else the nearest drawn surface's).
static const uint kDbgViewReceiver = 3u;
static const float kDbgRecvSearch = 4.0;
static const uint kDbgLightStrongest = 0u, kDbgLightSun = 7u;  // 1..6 = traced slot 1..6
// Per instance uint2: x = class | flags << 8 | members << 16, y = the first member word (absolute word index; class per member geometry).
static const uint kDbgInstCharacter = 1u, kDbgInstNpc = 2u, kDbgInstMembers = 4u;

// --- Part classes (RayProbe.h PartClass).
static const uint kPartNone = 0u;
static const uint kPartBody = 1u;
static const uint kPartHead = 2u;
static const uint kPartHair = 3u;
static const uint kPartEyes = 4u;
static const uint kPartBrows = 5u;
static const uint kPartHands = 6u;
static const uint kPartClothing = 7u;
static const uint kPartPhysics = 8u;
static const uint kPartOtherActor = 9u;
static const uint kPartStatic = 10u;
static const uint kPartFoliage = 11u;
static const uint kPartNoRay = 12u;    // blocked by a rule without a ray (into the surface / a true back face / the dark side)
static const uint kPartUnknown = 13u;  // an instance the table does not describe
// (54e) S0.4 provenance: the two kPartNoRay outcomes that are not own-body rules, told apart (they were kPartNoRay before; the Shadow
// Blockers view still paints them black). kPartTransmit: a partial shadow from the coverage candidates' transmittance (53ax g_visTrans) with
// no single blocking hit -- which layers transmitted: the record's y bits 24 - 27 (kDbgTrans*). kPartShadeOffset: Own Body: Shading Offset.
static const uint kPartTransmit = 14u;
static const uint kPartShadeOffset = 15u;
// (54e) y bits 24 - 27 of the pixel record: the kinds of coverage candidate that multiplied this sample's transmittance (by the alpha record's
// flags: Backend kAlphaFlagHair / kAlphaFlagCharacter).
static const uint kDbgTransHair = 1u, kDbgTransCharacter = 2u, kDbgTransWorld = 4u;

// --- Why a candidate did not block (RayProbe.h ReleaseRule).
static const uint kRuleNone = 0u;
static const uint kRuleInside = 1u;       // (53t item 1) an own-body inner side after an entry: the ray leaving the body it entered (F6-1: the receiver's own skin met from its back face)
static const uint kRulePrimitive = 2u;    // (53v) the receiving triangle itself (smooth start: the smooth surface lies above it)
static const uint kRuleAlpha = 3u;        // the cut-out test let it through (faint strand / alpha below the threshold)
static const uint kRuleSmooth = 4u;       // (53v) an own-body hit of the raw ray left to the smooth-start ray (which then started past it)
static const uint kRuleTMin = 5u;         // nearer than the ray's start distance (character TMin / close-contact)
static const uint kRuleCarrier = 6u;      // the light's carrier within the carrier clearance
static const uint kRuleFacing = 7u;       // (53r) an own-body hit weighed by the facing (released, or only a partial shadow)
static const uint kRuleBelowSmooth = 8u;  // (53v) the sample lies below the smooth surface: the own body is not tested from the smooth start
static const uint kRuleNotOwn = 9u;       // a candidate this query ignores by design (another actor / a cut-out in the own-body-only query)
static const uint kRuleOwnTriInside = 10u;  // (53ac) the receiving triangle met from inside (the light above its plane: Cycles skips it then)
static const uint kRuleNear = 11u;  // (53ai) an own hit nearer than kRoNearReleaseT on the same sheet (Own Body: Facet-Scale Hits Ignored) (F6-2: the own skin nearer than k x s)
static const uint kRuleSkinMap = 12u;  // (54p item 5) the receiver's own skin shape within the normal-map disagreement's release distance (Skin Facing From the Normal Map)
static const uint kRuleSkinFade = 13u;  // (V1 F2) the receiver's own skin shape: a near bump on the same stretch of skin faded by the normal-map disagreement (Skin Facing: Fade Near Own Bumps)

// --- Candidate verdicts.
static const uint kVerdictRejected = 0u;
static const uint kVerdictCommitted = 1u;  // accepted: the ray is blocked here
static const uint kVerdictNoted = 2u;      // kept for a later rule (own-body facing rule / inner side)
static const uint kVerdictListed = 3u;     // the along-ray listing only (not part of the verdict)
static const uint kVerdictAccepted = 4u;   // accepted by a closest-hit query (a nearer one may replace it)

// --- Ray kinds.
static const uint kRayScene = 0u, kRayCharacter = 1u, kRayBody = 2u, kRayOwnSmooth = 3u, kRayReceiver = 4u, kRayListScene = 5u, kRayListChar = 6u;
static const uint kRaySunScene = 7u, kRaySunChar = 8u, kRayNear = 9u;

// --- Probe record (words). Point section at 0, sun section at kProbeSun.
static const uint kProbeMagic = 0x31425250u;  // "PRB1"
static const uint kProbeLights = 7u;          // slots 0 - 5 and the remainder ray (6)
static const uint kProbeLightBase = 128u;     // + k * kProbeLightWords
static const uint kProbeLightWords = 64u;
static const uint kProbeCandBase = 1024u;     // + (k * kProbeCandPerLight + n) * kProbeCandWords
static const uint kProbeCandPerLight = 64u;   // 32 production candidates, then 32 listed
static const uint kProbeCandMax = 32u;
static const uint kProbeCandWords = 12u;
static const uint kProbeRecvLight = 7u;       // the receiver probe's candidates go to light index 7
static const uint kProbeSun = 8192u;          // sun section: header 0..63, rays from 64 (16 words each, 16 rays), candidates from 512
static const uint kProbeSunRays = 16u;
static const uint kProbeSunRayWords = 16u;
static const uint kProbeSunCandBase = 512u;
static const uint kProbeSunCandMax = 96u;
static const uint kProbeWords = 16384u;

float DbgQuantDist(float t)
{
	return saturate(t / 140.0) * 255.0;  // 0 = contact, 255 = 2 m (140 units) or more
}

uint DbgTableMode()
{
	return DbgTable.Load(kDbgWordMode * 4u);
}

/// The part class of a TLAS instance's geometry (kPartUnknown past the table); o_flags = the instance flags.
uint DbgClassOf(uint a_inst, uint a_geom, out uint o_flags)
{
	o_flags = 0u;
	const uint count = DbgTable.Load(kDbgWordCount * 4u);
	if (a_inst >= count)
		return kPartUnknown;
	const uint2 e = DbgTable.Load2((kDbgHeaderWords + a_inst * 2u) * 4u);
	o_flags = (e.x >> 8u) & 0xFFu;
	uint cls = e.x & 0xFFu;
	if ((o_flags & kDbgInstMembers) != 0u && a_geom < (e.x >> 16u))
		cls = DbgTable.Load((e.y + a_geom) * 4u) & 0xFFu;
	return cls;
}

/// As a blocker of a receiver (receiver key 0 = not a character / unknown): another actor's parts are kPartOtherActor ((R2) bit 23: its carried group).
uint DbgBlockerClass(uint a_inst, uint a_geom, uint a_key, uint a_receiverKey)
{
	uint flags;
	const uint cls = DbgClassOf(a_inst, a_geom, flags);
	if ((flags & kDbgInstCharacter) != 0u) {
		const bool other = a_receiverKey != 0u ? ((a_key ^ a_receiverKey) & 0x7FFFFFu) != 0u : (flags & kDbgInstNpc) != 0u;
		if (other)
			return kPartOtherActor;
	}
	return cls;
}

// --- Per-thread recorder state (static = per thread).
static bool g_dbgPix = false;            // the pixel record is armed (the selected light's ray of this pixel)
static uint g_dbgLight = 0xFFFFFFFFu;    // probe: the light record candidates go to (0xFFFFFFFF = none)
static uint g_dbgCount = 0u;             // probe: production candidates logged for it
static uint g_dbgListed = 0u;            // probe: listed candidates logged for it
static uint g_dbgLost = 0u;              // probe: candidates past the cap
static uint g_dbgRay = 0u;               // the ray kind being traced
static uint g_dbgRecvKey = 0u;           // the receiver's character key (0 = none)
static float g_dbgAlpha = -1.0;          // the last cut-out test: alpha x scale x vertex alpha, its threshold (-1 = none)
static float g_dbgThreshold = 0.0;
static uint g_dbgCandBase = 0u;          // probe: the candidate array of this section (words)
static uint g_dbgCandStride = 0u;        // probe: candidates per light (point) / 0 = one shared array (sun)
static uint g_dbgCandMax = 0u;
// The pixel record: the committed blocker and the nearest released candidate.
static bool g_dbgHit = false;
static uint g_dbgHitClass = 0u;
static float g_dbgHitT = 0.0;
static uint g_dbgRelRule = 0u;
static uint g_dbgRelClass = 0u;
static float g_dbgRelT = 1e30;
// The own-body hit the facing rule weighs (noted), for the pixel record and the probe.
static uint g_dbgSelfClass = 0u;
static uint g_dbgSelfRule = 0u;
static float g_dbgSelfT = 1e30;
static uint g_dbgTransMask = 0u;  // (54e) kDbgTrans* of the armed sample
#if defined(RT_POLICY_RECORD3)
static uint g_dbgRuleMask = 0u;  // (S0.4 round 6) the third word of the armed sample
static uint g_dbgRelClassMask = 0u;  // (S0.4 round 6) the fourth word: bits 0 - 15 every released candidate's class, bits 16 - 31 those released by kRuleAlpha
#endif
// (54e) S0.4: is the committed blocker / the nearest released candidate / the noted own-body hit a cut-out (a candidate with an alpha record,
// instance ID != 0: alpha-tested or blended)? x bit 18 / y bit 28 of the pixel record. g_dbgCandCut: the candidate DbgRelease is called for.
static bool g_dbgHitCut = false;
static bool g_dbgRelCut = false;
static bool g_dbgSelfCut = false;
static bool g_dbgCandCut = false;

void DbgPixelReset()
{
	g_dbgHit = false;
	g_dbgHitClass = 0u;
	g_dbgHitT = 0.0;
	g_dbgRelRule = 0u;
	g_dbgRelClass = 0u;
	g_dbgRelT = 1e30;
	g_dbgSelfClass = 0u;
	g_dbgSelfRule = 0u;
	g_dbgSelfT = 1e30;
	g_dbgTransMask = 0u;
#if defined(RT_POLICY_RECORD3)
	g_dbgRuleMask = 0u;
	g_dbgRelClassMask = 0u;
#endif
	g_dbgHitCut = false;
	g_dbgRelCut = false;
	g_dbgSelfCut = false;
	g_dbgCandCut = false;
}

/// (54e) A coverage candidate multiplied the armed sample's transmittance (Visibility.hlsli, debug variants only); a_alphaFlags = its record's Flags.
void DbgTransmit(uint a_alphaFlags, float a_block)
{
	if (g_dbgPix && a_block > 0.0)
		g_dbgTransMask |= (a_alphaFlags & 1u) != 0u ? kDbgTransHair : ((a_alphaFlags & 4u) != 0u ? kDbgTransCharacter : kDbgTransWorld);
}

void DbgRelease(uint a_rule, uint a_class, float a_t)
{
#if defined(RT_POLICY_RECORD3)
	if (g_dbgPix) {  // every release along the sample's rays, not only the nearest
		g_dbgRuleMask |= 1u << (a_rule & 15u);
		g_dbgRelClassMask |= (1u << (a_class & 15u)) | (a_rule == kRuleAlpha ? 1u << (16u + (a_class & 15u)) : 0u);
	}
#endif
	if (g_dbgPix && a_t < g_dbgRelT) {
		g_dbgRelT = a_t;
		g_dbgRelRule = a_rule;
		g_dbgRelClass = a_class;
		g_dbgRelCut = g_dbgCandCut;  // (54e)
	}
}

void DbgWriteCand(uint a_inst, uint a_geom, uint a_prim, uint a_key, uint a_id, float a_t, bool a_front, uint a_verdict, uint a_rule, uint a_class)
{
	const bool listed = a_verdict == kVerdictListed;
	uint n;
	if (g_dbgCandStride != 0u) {
		const uint used = listed ? g_dbgListed : g_dbgCount;
		if (used >= g_dbgCandMax) {
			g_dbgLost += 1u;
			return;
		}
		n = g_dbgLight * g_dbgCandStride + (listed ? kProbeCandMax : 0u) + used;
		if (listed)
			g_dbgListed += 1u;
		else
			g_dbgCount += 1u;
	} else {
		if (g_dbgCount >= g_dbgCandMax) {
			g_dbgLost += 1u;
			return;
		}
		n = g_dbgCount;
		g_dbgCount += 1u;
	}
	const uint base = (g_dbgCandBase + n * kProbeCandWords) * 4u;
	DbgProbe.Store4(base, uint4((g_dbgLight & 0xFFu) | (g_dbgRay << 8u) | (a_verdict << 16u) | (a_rule << 24u), a_inst, a_geom, a_prim));
	DbgProbe.Store4(base + 16u, uint4(asuint(a_t), a_key, a_id, (a_front ? 1u : 0u) | (a_class << 8u)));
	DbgProbe.Store4(base + 32u, uint4(asuint(g_dbgAlpha), asuint(g_dbgThreshold), 0u, 0u));
}

/// A candidate as the production loop judged it (rule kRuleNone with a committed / accepted verdict).
void DbgCand(uint a_inst, uint a_geom, uint a_prim, uint a_key, uint a_id, float a_t, bool a_front, uint a_verdict, uint a_rule)
{
	const bool armed = g_dbgPix || g_dbgLight != 0xFFFFFFFFu;
	if (!armed) {
		g_dbgAlpha = -1.0;
		return;
	}
	const uint cls = DbgBlockerClass(a_inst, a_geom, a_key, g_dbgRecvKey);
	if (a_verdict == kVerdictRejected && a_rule != kRuleNone && a_rule != kRuleNotOwn) {
		g_dbgCandCut = a_id != 0u;  // (54e)
		DbgRelease(a_rule, cls, a_t);
		g_dbgCandCut = false;
	}
	if (a_verdict == kVerdictNoted && a_t < g_dbgSelfT) {
		g_dbgSelfClass = cls;
		g_dbgSelfRule = a_rule;
		g_dbgSelfT = a_t;
		g_dbgSelfCut = a_id != 0u;  // (54e)
	}
	if (g_dbgPix && a_verdict == kVerdictCommitted) {
		g_dbgHit = true;
		g_dbgHitClass = cls;
#if defined(RT_POLICY_RECORD3)
		g_dbgRuleMask |= 1u << (16u + (cls & 15u));
#endif
		g_dbgHitT = a_t;
		g_dbgHitCut = a_id != 0u;  // (54e)
	}
	if (g_dbgLight != 0xFFFFFFFFu)
		DbgWriteCand(a_inst, a_geom, a_prim, a_key, a_id, a_t, a_front, a_verdict, a_rule, cls);
	g_dbgAlpha = -1.0;
}

/// After a query: its committed hit. a_logOpaque: log it to the probe only when it was never a candidate (an opaque instance, ID 0 --
/// opaque triangles are committed by the traversal itself); the pixel record takes it either way.
void DbgAfter(bool a_hit, uint a_inst, uint a_geom, uint a_prim, uint a_key, uint a_id, float a_t, bool a_front, bool a_logOpaque)
{
	if (!a_hit || (!g_dbgPix && g_dbgLight == 0xFFFFFFFFu))
		return;
	const uint cls = DbgBlockerClass(a_inst, a_geom, a_key, g_dbgRecvKey);
	if (g_dbgPix) {
		g_dbgHit = true;
		g_dbgHitClass = cls;
#if defined(RT_POLICY_RECORD3)
		g_dbgRuleMask |= 1u << (16u + (cls & 15u));
#endif
		g_dbgHitT = a_t;
		g_dbgHitCut = a_id != 0u;  // (54e)
	}
	if (a_logOpaque && a_id == 0u && g_dbgLight != 0xFFFFFFFFu) {
		g_dbgAlpha = -1.0;
		DbgWriteCand(a_inst, a_geom, a_prim, a_key, a_id, a_t, a_front, kVerdictCommitted, kRuleNone, cls);
	}
}

#define DBG_CAND(q, verdict, rule)                                                                                                   \
	DbgCand(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(), q.CandidateInstanceContributionToHitGroupIndex(), \
		q.CandidateInstanceID(), q.CandidateTriangleRayT(), q.CandidateTriangleFrontFace(), verdict, rule)
#define DBG_AFTER(q, logOpaque)                                                                                                      \
	DbgAfter(q.CommittedStatus() == COMMITTED_TRIANGLE_HIT, q.CommittedInstanceIndex(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex(), \
		q.CommittedInstanceContributionToHitGroupIndex(), q.CommittedInstanceID(), q.CommittedRayT(), q.CommittedTriangleFrontFace(), logOpaque)
#define DBG_RAY(kind) g_dbgRay = (kind)
#define DBG_ALPHA(a, thr) \
	g_dbgAlpha = (a);     \
	g_dbgThreshold = (thr)

/// Probe only: every surface along the ray in [a_tMin, a_tMax] for the mask (no rule applied, nothing decided): the along-ray listing.
void DbgListRay(float3 a_origin, float3 a_dir, float a_tMin, float a_tMax, uint a_mask, uint a_kind)
{
	if (g_dbgLight == 0xFFFFFFFFu || !(a_tMax > a_tMin))
		return;
	const uint ray = g_dbgRay;
	g_dbgRay = a_kind;
	RayDesc r;
	r.Origin = a_origin;
	r.Direction = a_dir;
	r.TMin = a_tMin;
	r.TMax = a_tMax;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, a_mask, r);
	uint guard = 0u;
	while (q.Proceed()) {
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
			g_dbgAlpha = -1.0;
			const uint cls = DbgBlockerClass(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateInstanceContributionToHitGroupIndex(), g_dbgRecvKey);
			DbgWriteCand(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(), q.CandidateInstanceContributionToHitGroupIndex(),
				q.CandidateInstanceID(), q.CandidateTriangleRayT(), q.CandidateTriangleFrontFace(), kVerdictListed, kRuleNone, cls);
		}
		guard += 1u;
		if (guard >= 256u)
			q.Abort();
	}
	g_dbgRay = ray;
}

/// Pixel record only: the nearest surface of the mask in [0, a_tEnd) the production ray did not look at (its TMin skipped it): released by
/// kRuleTMin. a_skipKey: a receiver whose own rules report its own parts (0 = none). a_owner / a_ownerTMax: the carrier rule (its own parts past ownerTMax are not candidates of the production ray either).
void DbgNearSkip(float3 a_origin, float3 a_dir, float a_tEnd, uint a_mask, uint a_owner, float a_ownerTMax, uint a_skipKey)
{
	if (!g_dbgPix || !(a_tEnd > 0.0))
		return;
	RayDesc r;
	r.Origin = a_origin;
	r.Direction = a_dir;
	r.TMin = 0.0;
	r.TMax = a_tEnd;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, a_mask, r);
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		if (a_owner != 0u && q.CandidateInstanceContributionToHitGroupIndex() == a_owner && q.CandidateTriangleRayT() >= a_ownerTMax)
			continue;
		if (a_skipKey != 0u && (q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu) == a_skipKey)
			continue;  // the receiver's own body: its own rules (the smooth start, item 1) report it
		if (q.CandidateInstanceID() == 0u)
			q.CommitNonOpaqueTriangleHit();  // closest opaque one (cut-outs are not judged here)
	}
	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
		DbgRelease(kRuleTMin,
			DbgBlockerClass(q.CommittedInstanceIndex(), q.CommittedGeometryIndex(), q.CommittedInstanceContributionToHitGroupIndex(), g_dbgRecvKey),
			q.CommittedRayT());
}

/// The Shadow Blockers record. state: 0 no traced light, 1 lit, 2 blocked, 3 inside the fixture clearance (lit, no ray).
uint2 DbgPixelRecord(uint a_state, uint a_slot, float a_shadow)
{
	uint x = 0x80000000u | ((a_state & 3u) << 16u) | ((a_slot & 7u) << 13u);
	if (a_state == 2u) {
		x |= g_dbgHitClass & 0xFu;
		x |= (uint(DbgQuantDist(g_dbgHitT) + 0.5) & 0xFFu) << 4u;
		if (a_shadow < 0.999)
			x |= 1u << 12u;
		if (g_dbgHitCut)
			x |= 1u << 18u;  // (54e) the committed blocker is a cut-out
	}
	uint y = 0u;
	if (g_dbgRelRule != kRuleNone)
		y = (g_dbgRelRule & 0xFu) | ((g_dbgRelClass & 0xFu) << 4u) | ((uint(DbgQuantDist(g_dbgRelT) + 0.5) & 0xFFu) << 8u);
	y |= (uint(saturate(a_shadow) * 255.0 + 0.5) & 0xFFu) << 16u;
	y |= (g_dbgTransMask & 0xFu) << 24u;  // (54e)
	if (g_dbgRelRule != kRuleNone && g_dbgRelCut)
		y |= 1u << 28u;  // (54e) the released candidate is a cut-out
	return uint2(x, y);
}
