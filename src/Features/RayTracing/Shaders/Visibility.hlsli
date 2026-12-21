// (53ac) The Visibility rule library: one set of character / surface rules for every RT light path that sees characters (TracePointLightsCS:
// slots, remainder ray, window beams and aimed fills; TraceShadowsCS: the sun). First step of the architecture review's Visibility service
// (reviews/architecture-rt-2026-12.md). Audit: reviews/audit-rt-visibility-rules-2026-12.md; spec: specs/spec-batch53ac.md.
//
// What lives here (moved unchanged from TracePointLightsCS 53aa unless marked 53ac):
//   - the receiving character (BodyRecv), found by a short receiver probe (BodyProbe / BodyKeyAt, 53r / 53t / 53v);
//   - its smooth start (SmoothStartAt: Hanika 2021 "Hacking the Shadow Terminator", RTG II ch. 4; Cycles shadow_ray_smooth_surface_offset);
//   - the own-body verdict from the smooth start (OwnBodySmooth), with the 53ac rules as flags (each off = 53aa):
//       kVisOwnTriSide  the receiving triangle blocks when met from its outer side (the light below its plane, Cycles: the own triangle is
//                       skipped only when Ng . L > 0), skipped when met from inside; off: always skipped (53v);
//       kVisHairCaster  the receiver's own alpha-tested parts (hair, cut-outs) are ordinary casters of this ray: TMin 0 from the smooth start,
//                       alpha-tested at the footprint mip, committed (UE5 / Frostbite: hair casts on its wearer); off: not candidates (53v);
//       kVisClosest     closest-hit traversal (the sun's SIGMA blocker distance); off: the first outer hit ends the ray (53v).
//
// The includer declares before including: RaytracingAccelerationStructure Scene; ByteAddressBuffer CharSurface / CharSurfaceTable (the
// scene's character surface records and table, Backend kDynPointCharSurf / kDynPointCharTable); with RT_ALPHA: bool RL_AlphaBlocks(id, primitive,
// bary, footprint) and kAlphaCandidateBudget, (53af / 53al) bool RL_AlphaCoverage(id, primitive, bary, footprint, noFloor, out alpha, out flags);
// the DBG_CAND hook (an empty macro outside the debug variants); optionally VIS_DBG_SMOOTH(...)
// (the probe's record of the smooth start).

#ifndef VIS_DBG_SMOOTH
#	define VIS_DBG_SMOOTH(lift, hitP, n0, n1, n2, bary, ns)
#endif
#ifndef VIS_RULE_OWNTRI_INSIDE
#	define VIS_RULE_OWNTRI_INSIDE 2u  // the debug variants name it (DebugTools kRuleOwnTriInside); the normal variants never read it
#endif

// (A2) The one ray start's table (RayOriginTable.hlsli): its constants (the mesh tolerance, the probe reach, the receiver kinds) are this library's too.
#include "RayOriginTable.hlsli"
#if RO_NEW_PATH
#	include "../../../../package/Shaders/Common/OctNormal.hlsli"  // (A2) OctDecodeHalf2 (VisShadeNormalDecode)
#endif

static const uint kVisCharacterMasks = 0x06u;      // the player | the other actors (Backend kCharacterMask | kNpcMask)
static const float kBodyProbe = kRoProbeReach;     // the receiver probe reaches this far to either side of the pixel (RayOrigin.hlsli; TraceAOCS kSelfProbe)
static const uint kBodyKeyUnknown = 0xFFFFFFFFu;
static const uint kBodyFrontKnown = 0x40000000u;   // receiver code bits above the 24-bit key: the outer side's front-face value is known
static const uint kBodyOuterFront = 0x80000000u;   //   ... and is true
static const float kBodySmoothEps = kRoOldSmoothLift;          // (53v) the smooth start's lift along Ns (units; old rules: the new ones offset by RayOriginTracedError)
static const float kBodyOnTolBase = kRoMeshTolerance;     // (53v) item 6: the receiver probe's hit within this + kBodyOnTolPerUnit x distance of the pixel,
static const float kBodyOnTolPerUnit = kRoMeshTolPerUnit; //   at most kBodyOnTolMax (a body 2 units from a wall never qualifies its wall pixels)
static const float kBodyOnTolMax = kRoMeshTolMax;         //   (A2) RayOrigin.hlsli's mesh tolerance: one definition

// (53ac) OwnBodySmooth rule flags.
static const uint kVisOwnTriSide = 1u;
static const uint kVisHairCaster = 2u;
static const uint kVisClosest = 4u;
// (53af) Sub-rules of kVisHairCaster (each off = 53ae exactly; all three off = 53ae):
//   (A. Not on the pixel's own card is applied by the callers: a receiver whose probe hit lies more than kVisRecvOnCard behind the pixel
//                     takes no hair-caster rule -- the pixel shows a card over the skin. The brief's clearance (own cut-out hits nearer than
//                     charTMin not counted) is not implemented: the user's bangs lie within it -- specs/spec-batch53af.md.)
//   kVisHairOnly   B. Hair only: the caster rule applies to own cut-outs of hair class (AlphaInfo.Flags kAlphaFlagHair, set by the capture from
//                     the 53z part class); other own cut-outs keep the pre-53ac rule (point: selfT / facing; smooth ray: not own; sun: the
//                     character ray from its TMin).
//   kVisHairStoch  C. Partial transmission: an own hair hit blocks when its coverage alpha x scale x vertex alpha exceeds a uniform random
//                     number xi (per pixel, ray, layer and frame) -- stochastic transparency (Enderton et al. 2010), the expected visibility
//                     Prod(1 - alpha_i) that the denoisers average -- instead of the binary threshold. Coverage below the shape's raster alpha
//                     test (what the picture never draws) still passes.
static const uint kVisHairOnly = 16u;
static const uint kVisHairStoch = 32u;
// (53ai) kVisNearRelease  Own Body: Facet-Scale Hits Ignored: on a skin receiver whose smooth normal faces the sample (Ns . dir > 0), an own opaque
//                     hit nearer than kRoNearReleaseT whose smooth normal lies within acos(kVisNearReleaseCos) of the receiver's (the same
//                     sheet of skin) is not a candidate. The coarse character mesh's neighbouring facets rise above the smooth surface where
//                     Hanika's lift does not reach (concave regions: no lift by construction) and block grazing rays a fraction of a unit
//                     from the start (the notched terminator); in the smooth limit the same sheet cannot shadow a sample above its tangent
//                     plane that close. Folds (the blocker facing back toward the receiver) and casters from kRoNearReleaseT on still block.
//                     No published precedent for this exact test (Cycles / Hanika handle the convex case only); thresholds measured.
static const uint kVisNearRelease = 64u;
// Values: tools/bodyrender "ai" on the user's head and body, 4 views x 9 lights (specs/spec-batch53ai.md). kRoNearReleaseT: the largest
// distance that leaves the own shadows from 1.5 u on (nose, chin, breasts) unchanged in every case (1.5 already lets some through: 16 of 36 cases, up to +0.007);
// the facet re-hits (2-ring blockers) lie at t p50 0.3 - 1.0, p90 0.6 - 2.0 (t / the pixel triangle's longest edge p90 1.6).
// kVisNearReleaseCos: the folds (under the breasts, the armpit, the jaw over the neck) meet skin whose smooth normal is turned away
// (Ns . Ns_blocker p50 -0.4 .. 0.0, p90 0.3 - 0.55), the facet re-hits face the same way (p50 0.6 - 0.99); without this test the near
// rule let the jaw-over-neck contact through (mean visibility 0.02 -> 0.81 under a side light).
static const float kVisNearReleaseCos = 0.5;
// (53ai) Own Body: Shading Offset (callers; kBody2ShadeOffset / kFlagSunShadeOffset): Cycles' second shadow-terminator control
// (kernel/closure/bsdf.h shift_cos_in, "taken from Appleseed", applied in bsdf_eval to every closure while cos = N . wo >= 0; object
// property shadow_terminator_shading_offset s -> frequency multiplier f = 1 / (1 - s / 2), scene/object.cpp). The BSDF is scaled by
// max(cos(f acos(cos)), 0) / cos, which ends the lit side at acos = 90 deg / f instead of 90 deg, ahead of the coarse mesh's facet shadows.
// Folded into the RT visibility of the sample (which Lighting multiplies into the light's whole contribution): V' = V x factor, cos = the
// receiver's smooth normal Ns . the sample direction (the coarse mesh's terminator follows Ns).
// Value f = 1.05 (Cycles s = 2 (1 - 1 / f) = 0.095): the lit side then ends at Ns . L = cos(90 deg / f) = 0.075, the median Ns . L of the
// facet re-hits measured offline (0.04 - 0.31 by light, most near 0.08). Cost: 4 - 15 % less light on unshadowed lit skin (bodyrender).
static const float kVisShadeOffsetFreq = 1.05;
float VisShadingOffset(float a_cos)
{
	if (a_cos < 0.0)
		return 1.0;  // Cycles: cosNO < 0 is left alone (the transmission side)
	const float c = min(a_cos, 1.0);
	const float a = acos(c) * kVisShadeOffsetFreq;
	return a >= 1.5707963 ? 0.0 : min(cos(a) / c, 1.0);
}
// (54n D1) "New Rules: Ray Start: Soft Terminator on Characters (Chiang 2019)" (RayOrigin.hlsli kRoFixSoftTerm). The bump-terminator shadowing term of
// Chiang, Li & Burley 2019 ("Taming the Shadow Terminator", SIGGRAPH Talks; Cycles bump_shadowing_term): G = min(1, (Ng . L) / ((Ns . L)(Ng . Ns))),
// smoothed G' = -G^3 + G^2 + G. Here the role of Chiang's geometric normal Ng is the receiver's smooth (skinned vertex) normal -- the surface the R1
// horizon decides with (a sample below it is dark without a ray) -- and the role of the shading normal is the G-buffer's normal-mapped normal Lighting
// shades with. G -> 0 continuously as the smooth N.L -> 0, so the lit side meets the horizon's dark side without a step; G = 1 wherever the normal map
// does not lean further toward the light than the smooth surface (no dimming there, unlike the Cycles shading offset, which dims all slanted skin).
// Composition (the paper's): the term multiplies the light's contribution; the shadow ray still decides the lit part (V' = G x V_ray); the horizon
// (smooth N.L <= 0) still decides before any ray (G = 0 there too). Alternatives with the same contract: Estevez, Lecocq & Stein 2019 (RTG ch. 12,
// microfacet G1 from the bump angle) and Deshmukh & Green 2020 (targeted softening, a tuned width); Chiang's is parameter-free.
// Deviations, by the fold into the visibility Lighting multiplies in: the shading's dark side (shading N.L <= 0) keeps 1 (as VisShadingOffset: the
// wrap / transmission terms there are left alone); a shading normal more than 87 degrees off the smooth one is taken as a failed reprojection (1).
float VisSoftTerminator(float3 a_ns, float3 a_nsh, float3 a_l)
{
	const float cosS = dot(a_nsh, a_l);
	if (!(cosS > 0.0))
		return 1.0;
	const float cosG = dot(a_ns, a_l);
	if (cosG <= 0.0)
		return 0.0;
	const float cosNs = dot(a_ns, a_nsh);
	if (cosNs < 0.05)
		return 1.0;
	const float g = cosG / (cosS * cosNs);
	if (g >= 1.0)
		return 1.0;
	return g * (1.0 + g - g * g);
}
// (54n D1) The shading normal at a pixel: RTAO's normal prep (AONormalPrepCS: last frame's G-buffer normal reprojected to this frame, two f16 of the
// octahedral world normal mapped to 0.25 .. 0.75; 0 = none). Returns 0 for none.
float3 VisShadeNormalDecode(uint a_packed)
{
#if RO_NEW_PATH
	return OctDecodeHalf2(a_packed);  // (A2) Common/OctNormal.hlsli
#else  // the old-rule production variants: the former copy (spec-r1-r2 A13), deleted with the old arm
	if (a_packed == 0u)
		return float3(0.0, 0.0, 0.0);
	const float2 e = (f16tof32(uint2(a_packed >> 16, a_packed & 0xFFFFu)) - 0.5) * 4.0;
	float3 s = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	if (s.z < 0.0)
		s.xy = (1.0 - abs(s.yx)) * float2(s.x >= 0.0 ? 1.0 : -1.0, s.y >= 0.0 ? 1.0 : -1.0);
	const float l = length(s);
	return l > 1e-4 ? s / l : float3(0.0, 0.0, 0.0);
#endif
}
#ifndef VIS_RULE_NEAR
#	define VIS_RULE_NEAR 2u  // the debug variants name it (DebugTools kRuleNear); the normal variants never read it
#endif
// (53af) A. (callers): the receiver probe found its opaque hit this far behind the pixel: the pixel lies on a card (hair) over the skin, not on the skin.
// Value: tools/bodyrender "af" measurement (specs/spec-batch53af.md): skin pixels sit at 0 (in game: the raster / BLAS agreement), the
// hair-over-skin pixels of the user's hair from the measured card-to-skin offsets.
static const float kVisRecvOnCard = 0.5;
// (53af) AlphaInfo.Flags (Backend kAlphaFlag*): bit 0 hair class, bit 1 the raster test is "greater" (else greater-or-equal), bits 8 - 15 the
// raster alpha test threshold (0 - 255, NiAlphaProperty).
static const uint kAlphaFlagHair = 1u;
static const uint kAlphaFlagGreater = 2u;
static const uint kAlphaFlagCharacter = 4u;  // (53az) a character's cut-out (Backend kAlphaFlagCharacter; world records never have it)
// (53az) The cut-out policy bits and counters (functions below, under RT_ALPHA: VisBudgetBlocks / VisUnreadableBlocks).
static const uint kVisAzBudget = 1u;
static const uint kVisAzUnreadable = 2u;
static const float kVisUnreadableHair = 0.5;
static uint g_visAz = 0u;
static uint g_visCntUnreadable = 0u;
static bool g_visRayBudget = false;
#if defined(RT_POLICY_HAIR_TWIN) || defined(RT_POLICY_SCENE_OFFSET)  // (S0.4 round 4) the replay-only policies (tools\screplay policy build)
// The rules word's bits 7 (kVisBbTwin) and 8 (kVisBbSceneRef): g_visBb = (g_visAy >> 7) & 3. Never set by the plugin's RulesWord.
static uint g_visBb = 0u;
static const uint kVisBbSheet = 4u;     // (S0.4 round 6) rules bit 9: hairTwin=sheet (a second hit on the same shape within kRoSheetT); bit 7 = copy
#endif
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
// (54e) S0.4 policy switch "Hair Density Counted Once" (R100): the twin part of 53bb's "Each Layer Counted Once" (dbab02fae / a5f1d1d5e), ported
// alone (53bb's BackSheet / Prefilter / Local / Match are not). The rules word's bit 7: g_visBb = (g_visAy >> 7) & 1 (53bb's layout: bit 7 =
// kVisBbTwin; set only by the Backend under FrameInput::hairTwinPolicy, never by the plugin's RulesWord, so 0 = 53az exactly):
//   kVisBbTwin  (a) a hair record flagged kAlphaFlagShadowTwin -- the dropped copy of a coincident hair shape pair (Backend::DetectHairTwins: same
//               owner, vertex / triangle / bone counts, bone matrices, sampled rest positions; KS Hairdos ship every style twice, Feather.nif blended
//               + tested > 40 and FeatherHl.nif tested > 200, the multi-pass hair of ATI Ruby / NVIDIA Nalu, 2004 - 2005: one physical layer drawn
//               twice) is not a candidate of shadow rays (the camera probes keep it); (b) a second hit on the same shape (instance + geometry)
//               within kRoSheetT of the previous one on the same ray is the card's coincident back sheet (double-sided by a duplicated, flipped
//               copy) and is not counted again.
// kRoSheetT (53bb): probe 20261208-213509 measured the front / back sheets of one card 0.01 u apart; a ray crossing the card at 10 deg from its
// plane meets the second sheet 0.01 / sin(10 deg) = 0.058 u later, so 0.06 u takes every crossing steeper than about 10 deg. Distinct cards of one
// hairstyle lie 0.1 - 0.5 u apart. Fails where: a ray grazes a card within ~10 deg of its plane (the back sheet still counts); two real cards of
// the same shape crossed within 0.06 u of each other (one layer lost).
static const uint kVisBbTwin = 1u;
static const uint kAlphaFlagShadowTwin = 8u;  // Backend kAlphaFlagShadowTwin
/// The last hair hit of a ray (kVisBbTwin (b)): its shape and distance.
struct VisSheet
{
	uint inst;
	uint geom;
	float t;
};
VisSheet VisSheetNew()
{
	VisSheet s;
	s.inst = 0xFFFFFFFFu;
	s.geom = 0xFFFFFFFFu;
	s.t = -1.0e30;
	return s;
}
#endif

// (53af) C.: the per-pixel seed (set once in main) and the random number of one own-hair candidate: a PCG hash chain (Jarzynski / Olano 2020,
// the 50e white-noise hash) of the pixel, the frame, the ray (its direction bits: distinct for every slot / disc sample / sun ray, and the
// same in the diagnostics variant) and the candidate (alpha record, primitive) -- independent of the light-sample numbers (own salt).
static uint g_visPixelSeed = 0u;
uint VisHash(uint a_v)
{
	const uint state = a_v * 747796405u + 2891336453u;
	const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}
void VisSetPixelSeed(uint2 a_p, uint a_frame)
{
	g_visPixelSeed = VisHash(a_p.x ^ VisHash(a_p.y ^ VisHash(a_frame ^ 0x3C6EF372u)));
}
float VisXi(float3 a_dir, uint a_id, uint a_prim)
{
	const uint ray = VisHash(g_visPixelSeed ^ VisHash(asuint(a_dir.x) ^ VisHash(asuint(a_dir.y) ^ VisHash(asuint(a_dir.z) ^ 0xA54FF53Au))));
	return float(VisHash(ray ^ VisHash(a_id * 0x9E3779B9u ^ a_prim)) >> 8u) * (1.0 / 16777216.0);
}

// (53al) Partial occlusion by thin see-through layers; set once per pixel in the includer's main (with the pixel seed), each off = a16af90db:
//   g_visHairDensity  Hair Shadow Density (>= 0: on, the density 0 - 1; < 0: off). Precedent: Unreal Engine groom "Hair Shadow Density"
//                     (FHairShadowSettings::HairShadowDensity, a unitless scale of the hair's opacity in its shadow / transmittance pass);
//                     its default 1 is ours: at 1 an own hair layer behaves exactly as 53af C.
//   g_visClothCov     Own Clothing Cut-outs: Average Coverage (VisClothBlocks).
//   g_visConePerT     the current ray's footprint growth per unit of t (the light's cone; set by the caller before its character ray).
//   g_visPixelFootprint the sun's pixel footprint for VisClothBlocks (its own footprint0 is camera independent with kFlagAlphaFootprint).
static float g_visHairDensity = -1.0;
static bool g_visClothCov = false;
static float g_visConePerT = 0.0;
// (53ax) "Own Clothing Cut-outs: Shadow Strength": the fraction of the prefiltered coverage that blocks (VisClothBlocks; 1 = 53al).
static float g_visClothStrength = 1.0;
// (53ax) Deterministic transmittance (point lights and the hair pass; Clothing and Hair Shadows: Stochastic (Old) off): while g_visTransmit is
// set (only around one light sample's rays: TracePointLightsCS SlotRay, TraceHairCS's slot / sun rays) the coverage candidates -- own clothing
// (VisClothBlocks), hair under Hair Shadow Density (VisDensityBlocks) and own hair under Partial Transmission (VisOwnCutBlocks) -- no longer
// block with probability f (the per-ray coin flip that left 0 / 1 noise under a sheer bodysuit) but multiply the sample's transmittance by
// 1 - f and let the ray go on: the expected value of the coin flip, without its variance. Precedent: DXR any-hit translucent shadows (the
// any-hit shader scales the payload's transmittance and calls IgnoreHit; NO_DUPLICATE_ANYHIT_INVOCATION on the cut-out character geometry,
// BackendSkin), Cycles' transparent shadows (shadow_transparency accumulated over the transparent intersections). Opaque hits still end the
// ray; a transmittance below kVisTransOpaque counts as opaque (the candidate commits). The caller reads g_visTrans after the ray(s).
static bool g_visTransmit = false;
static float g_visTrans = 1.0;
static const float kVisTransOpaque = 1.0 / 512.0;
/// (53ax) One coverage candidate under g_visTransmit: true = the ray's light is used up (block as an opaque hit).
bool VisTransmitThrough(float a_block)
{
	g_visTrans *= 1.0 - saturate(a_block);
	return g_visTrans < kVisTransOpaque;
}
static float g_visPixelFootprint = 0.0;  // (53al) the sun: the pixel's footprint at the receiver (the points pass theirs)
// (53ay) "Own Body Shadows: 53ay Rules" (one master switch; each bit its own sub-switch; 0 = 53ax exactly). Set once per pixel by the includer's
// main (the point trace and the sun: Params.y >> 10). Precedents per rule:
//   kVisAyHorizon     Smooth Surface Decides Near the Skin (Hanika): the receiver's own body is judged against the smooth surface the shading uses
//                     (the interpolated vertex normal Ns at the Hanika-lifted start, Hanika 2021 / RTG II ch. 4). A sample below the smooth tangent
//                     plane (Ns . dir < 0) is blocked by the smooth body itself, with no ray -- the horizon clip of an area light (Heitz et al. 2016
//                     LTC: the polygon clipped to the horizon; per emitter sample here, so the denoisers see the fraction of the disc above the
//                     horizon): the terminator follows Ns, a smooth line, instead of the coarse facets' columns (the comb on vertical limbs under a
//                     grazing light). Above it the own-body ray runs from the smooth start as 53v (TMin 0, the receiving triangle skipped by its
//                     id), facet-scale same-sheet hits released as 53ai (the near release, now sound because of kVisAyExit). Replaces the 53ac
//                     "below the smooth surface, tested anyway" gate (callers treat every sample as tested).
//   kVisAyExit        Exit Hits Always Shadow: an own-body hit met from inside (leaving a part of the body) blocks like an entry when it lies past
//                     the facet scale (kRoNearReleaseT) -- any opaque crossing blocks, there is no facing-weighted discount (53r / 53t, which let
//                     the PL_Embers / under-breast light through after the entry was released). Inside the facet scale it is the receiver's own
//                     sheet (a start inside an overlapping mesh: the feet over the body) and does not count.
//   kVisAySelfId      Self by Triangle, Not Distance: a receiver whose probe found its triangle but no smooth record gets a flat start (the probe
//                     hit + the depth normal x kBodySmoothEps, smooth = 2) instead of the character TMin, so its own body is tested like
//                     everyone else's from the surface with only the receiving triangle excluded (Waechter & Binder, RTG ch. 6: a small
//                     scale-aware offset plus self-exclusion by primitive id).
//   kVisAyProbeWindow Body Probe: Only at the Pixel: the receiver probe's query covers [kBodyProbe - tol, kBodyProbe + tol] only, so a nearer part
//                     (the breast above a fold) cannot be the closest hit and fail the probe (the probe then fell back to the old rules).
//   kVisAyThisFrame   Receiver Found This Frame: inside a character's bounds the probe decides who the receiver is this frame where last frame's
//                     reprojected skin mark is missing (movement start, fast turns, hair edges) -- a same-frame visibility identity (UE5's
//                     visibility buffer / Frostbite's stencil ids), not a one-frame-old mask. Callers: TracePointLightsCS / TraceShadowsCS main.
static const uint kVisAyHorizon = 1u;
static const uint kVisAyExit = 2u;
static const uint kVisAySelfId = 4u;
static const uint kVisAyProbeWindow = 8u;
static const uint kVisAyThisFrame = 16u;
static uint g_visAy = 0u;
static float3 g_visFlatN = float3(0.0, 0.0, 1.0);  // (53ay) kVisAySelfId: the depth normal BodyKeyAt was given (the flat start's normal)

#if defined(RT_ALPHA)
/// (53af) B.: the alpha record is hair class.
bool VisIsHair(uint a_id)
{
	return a_id != 0u && (AlphaInfos[a_id - 1u].Flags & kAlphaFlagHair) != 0u;
}

#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
/// (54e, from 53bb) kVisBbTwin: is this candidate a hair layer already counted (the shadow twin, or the coincident back sheet of the last hit)?
/// Skipped hits do not use the candidate budget.
bool VisLayerSkip(inout VisSheet io_s, uint a_id, uint a_inst, uint a_geom, float a_t)
{
	// (S0.4 round 6) split: bit 7 (kVisBbTwin) = hairTwin=copy (the shadow-twin record), bit 9 (kVisBbSheet) = hairTwin=sheet (the coincident sheet).
	if ((g_visBb & (kVisBbTwin | kVisBbSheet)) == 0u || a_id == 0u)
		return false;
	const uint flags = AlphaInfos[a_id - 1u].Flags;
	if ((flags & kAlphaFlagHair) == 0u)
		return false;
	const bool skip = ((g_visBb & kVisBbTwin) != 0u && (flags & kAlphaFlagShadowTwin) != 0u) ||
	                  ((g_visBb & kVisBbSheet) != 0u && io_s.inst == a_inst && io_s.geom == a_geom && abs(a_t - io_s.t) <= kRoSheetT);
	if (!skip) {
		io_s.inst = a_inst;
		io_s.geom = a_geom;
		io_s.t = a_t;
	}
	return skip;
}
#endif

// (53az) Cut-out policy switches (the rules word's bits 5 - 6: g_visAy >> 5; set by the includer's main with g_visAy):
//   kVisAzBudget      "Cut-outs: No Solid Cards Past the Layer Limit": past kAlphaCandidateBudget rejected cut-out candidates a CHARACTER cut-out no
//                     longer blocks as solid (the next candidate in traversal order -- not the nearest -- used to stop the whole ray, so one
//                     arbitrary hair triangle cast its full, straight-edged shape: the plates on dense hair). It keeps being evaluated at its
//                     prefiltered average coverage (the record's coarsest mip x vertex alpha: one cheap fetch, Williams 1983), resolved as the
//                     ray's other coverage candidates are: multiplied into the transmittance (g_visTransmit, 53ax) or by stochastic transparency
//                     (Enderton et al. 2010: block with probability = coverage, the expected transmittance unchanged). The ray still ends on any
//                     opaque hit or once its transmittance is used up, so the cost stays bounded (a few dozen layers at most). World cut-outs
//                     (foliage, window lattices) keep the old rule (solid past the budget).
//   kVisAzUnreadable  "Cut-outs Without Readable Alpha: Partly Transparent": a character cut-out whose record cannot be read at the hit (the
//                     primitive past its record's triangles, a non-finite texcoord) is not a solid plate: hair class blocks kVisUnreadableHair x
//                     Hair Shadow Density, other character cut-outs the clothing Shadow Strength; world records stay solid.
// g_visCntUnreadable / g_visRayBudget: per-thread counts for the status line (RayCounter words 12 - 14).

/// (53az) A character cut-out whose alpha cannot be read here: blocks? (counted; solid unless kVisAzUnreadable and a character record).
bool VisUnreadableBlocks(uint a_id, uint a_prim, float3 a_dir)
{
	g_visCntUnreadable += 1u;
	if ((g_visAz & kVisAzUnreadable) == 0u || a_id == 0u)
		return true;
	const uint flags = AlphaInfos[a_id - 1u].Flags;
	if ((flags & kAlphaFlagCharacter) == 0u)
		return true;  // world cut-outs: solid as before
	const float f = (flags & kAlphaFlagHair) != 0u ? kVisUnreadableHair * (g_visHairDensity >= 0.0 ? g_visHairDensity : 1.0) : g_visClothStrength;
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, f);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(f);
	}
	return f > VisXi(a_dir, a_id, a_prim);
}

/// (53az) A cut-out candidate past the ray's candidate budget: blocks? (old rule: always; kVisAzBudget: character cut-outs at their average coverage).
bool VisBudgetBlocks(uint a_id, uint a_prim, float2 a_bary, float3 a_dir)
{
	if ((g_visAz & kVisAzBudget) == 0u || a_id == 0u)
		return true;
	const uint flags = AlphaInfos[a_id - 1u].Flags;
	if ((flags & kAlphaFlagCharacter) == 0u)
		return true;  // world cut-outs: solid past the budget, as before
	g_visRayBudget = true;
	float alpha;
	uint aflags;
	if (!RL_AlphaCoverage(a_id, a_prim, a_bary, 1.0e6, true, alpha, aflags))
		return VisUnreadableBlocks(a_id, a_prim, a_dir);
	float f = alpha;  // the coarsest mip: the texture's average coverage there, x vertex alpha
	if ((flags & kAlphaFlagHair) != 0u && g_visHairDensity >= 0.0)
		f *= g_visHairDensity;
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, f);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(f);
	}
	return f > VisXi(a_dir, a_id, a_prim);
}

/// (53al) Hair Shadow Density (g_visHairDensity >= 0): a hair-class candidate blocks with probability density x coverage -- every layer of
/// hair a ray crosses lets 1 - density x coverage of the light through, so N layers transmit Prod(1 - d c_i) once the denoiser has averaged the
/// rays (stochastic transparency, Enderton et al. 2010, as 53af C.). The coverage is the one AlphaBlocks tests (texel, mip, vertex alpha); its
/// raster test still applies (what the picture never draws casts nothing). density 1 = 53af C. exactly.
bool VisDensityBlocks(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir)
{
	float alpha;
	uint flags;
	if (!RL_AlphaCoverage(a_id, a_prim, a_bary, a_footprint, false, alpha, flags))
		return VisUnreadableBlocks(a_id, a_prim, a_dir);  // as AlphaBlocks: no readable record / texcoord = solid; (53az) kVisAzUnreadable
	const float xi = VisXi(a_dir, a_id, a_prim);
	const float raster = float((flags >> 8u) & 0xFFu) * (1.0 / 255.0);
	DBG_ALPHA(alpha * g_visHairDensity, max(xi, raster));
	const bool drawn = (flags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, drawn ? alpha * g_visHairDensity : 0.0);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(drawn ? alpha * g_visHairDensity : 0.0);  // (53ax) the expected value of the test below
	}
	return drawn && alpha * g_visHairDensity > xi;
}

/// (53al) Any alpha-tested candidate outside the own-hair caster rule (other actors' hair, the scene's cut-outs): hair-class records under Hair
/// Shadow Density take VisDensityBlocks, everything else the includer's AlphaBlocks (off: AlphaBlocks, a16af90db).
bool VisCutBlocks(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir)
{
	[branch] if (g_visHairDensity >= 0.0 && VisIsHair(a_id))
	{
		return VisDensityBlocks(a_id, a_prim, a_bary, a_footprint, a_dir);
	}
	g_alphaUnread = false;
	const bool solidTest = RL_AlphaBlocks(a_id, a_prim, a_bary, a_footprint);
	return g_alphaUnread ? VisUnreadableBlocks(a_id, a_prim, a_dir) : solidTest;  // (53az) the includer's AlphaBlocks flags an unreadable record
}

/// (53al) Own Clothing Cut-outs: Average Coverage (g_visClothCov): a non-hair cut-out of the receiving character (fishnet, lace) blocks with
/// probability = its coverage prefiltered over the ray's footprint (a_footprint: the pixel's footprint plus the light cone's growth to the
/// hit) -- the mip chain's average alpha is the fraction of the net's area that is thread, i.e. the fraction of a footprint's light it stops
/// (texture prefiltering, Williams 1983; stochastic resolve as above). No raster test and no 256-texel floor: a net's threads are thinner than
/// the floor's texels at a pixel's footprint and their binary hits alias into blotches on the skin. World cut-outs keep the floor (window
/// lattices stay crisp); they never take this path.
bool VisClothBlocks(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir)
{
	float alpha;
	uint flags;
	if (!RL_AlphaCoverage(a_id, a_prim, a_bary, a_footprint, true, alpha, flags))
		return VisUnreadableBlocks(a_id, a_prim, a_dir);  // (53az)
	const float xi = VisXi(a_dir, a_id, a_prim);
	const float block = alpha * g_visClothStrength;  // (53ax) Shadow Strength: the fraction of the coverage that blocks
	DBG_ALPHA(block, xi);
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, block);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(block);  // (53ax) the expected value of the test below
	}
	return block > xi;
}

/// (53af) An own cut-out candidate of the hair-caster rule: blocks? a_stoch (C.): the stochastic test against VisXi (the includer's
/// AlphaCoverage: the same texel / mip / vertex alpha as its AlphaBlocks); else the includer's AlphaBlocks (53ac).
/// (53al) Hair Shadow Density on: hair-class candidates take VisDensityBlocks (C. folded in: density 1 = C.).
bool VisOwnCutBlocks(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir, bool a_stoch)
{
	[branch] if (g_visHairDensity >= 0.0 && VisIsHair(a_id))
	{
		return VisDensityBlocks(a_id, a_prim, a_bary, a_footprint, a_dir);
	}
	[branch] if (!a_stoch)
	{
		g_alphaUnread = false;
		const bool solidTest = RL_AlphaBlocks(a_id, a_prim, a_bary, a_footprint);
		return g_alphaUnread ? VisUnreadableBlocks(a_id, a_prim, a_dir) : solidTest;  // (53az) the includer's AlphaBlocks flags an unreadable record
	}
	float alpha;
	uint flags;
	if (!RL_AlphaCoverage(a_id, a_prim, a_bary, a_footprint, false, alpha, flags))
		return VisUnreadableBlocks(a_id, a_prim, a_dir);  // as AlphaBlocks: no readable record / texcoord = solid; (53az) kVisAzUnreadable
	const float xi = VisXi(a_dir, a_id, a_prim);
	const float raster = float((flags >> 8u) & 0xFFu) * (1.0 / 255.0);
	DBG_ALPHA(alpha, max(xi, raster));
	const bool drawn = (flags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, drawn ? alpha : 0.0);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(drawn ? alpha : 0.0);  // (53ax) the expected value of the test below
	}
	return drawn && alpha > xi;
}

// ---- (R3 / R4, specs\spec-r3-r5.md section 1) The alpha material rule: one cut-out candidate's transmittance by what the game composes. ----
// AlphaInfo.Flags (Backend kAlpha*; written by the Backend only while the record's family is on, else 0 = the old functions above):
//   bits 4 - 5  mode: 1 test only, 2 blend only (or blend with test ALWAYS), 3 test + blend;   bit 3 (with a mode) the dropped hair draw copy;
//   bit 6       a blended garment (status);   bits 16 - 23 opaqueAbove (alpha >= it / 255: opaque, a folded test-only draw copy; 0 none);
//   bits 24 - 31 texel density: round(8 log2(texcoords per unit)) + 128 (0 unknown: kAlphaTextureWorld per texture).
// The texcoord record's last word, bits 24 - 31: the triangle's sheet state (Backend SheetPairing.h): 0 single, 1 one of a front / back pair (counts
// only when met from the facing kSheetCountFront), 2 a duplicate that never counts.
static const uint kAlphaModeMask = 0x30u;
static const uint kAlphaFlagDrop = 8u;  // with a mode: the dropped hair draw copy (Backend kAlphaFlagShadowTwin)
static const uint kSheetPairedState = 1u, kSheetDuplicateState = 2u;
// (tools\sheet_facing_test on the real driver, 4095 of 4095 rays) The reference counts the sheet whose cross(p1 - p0, p2 - p0) points toward the light;
// DXR reports exactly those as back faces. Backend SheetPairing.h kSheetCountFrontFace.
static const bool kSheetCountFront = false;
static const uint kVisLayerMax = 64u;   // counted layers per ray; past them the ray keeps its transmittance (g_visRayBudget counts it)
static const float kVisMateTexels = 2.0;
static const uint kVisLayerSalt = 0x7F4A7C15u;  // the stochastic texture filter's random numbers (own salt and own pixel seed: VisXi's users untouched)
static uint g_visLayerSeed = 0u;
void VisSetLayerSeed(uint2 a_p, uint a_frame)
{
	g_visLayerSeed = VisHash(a_p.x ^ VisHash(a_p.y ^ VisHash(a_frame ^ kVisLayerSalt)));
}
/// Two numbers in [-0.5, 0.5) for this ray and candidate (16 bits each).
float2 VisLayerJitter(float3 a_dir, uint a_id, uint a_prim)
{
	const uint ray = VisHash(g_visLayerSeed ^ VisHash(asuint(a_dir.x) ^ VisHash(asuint(a_dir.y) ^ VisHash(asuint(a_dir.z) ^ kVisLayerSalt))));
	const uint h = VisHash(ray ^ VisHash(a_id * 0x9E3779B9u ^ a_prim));
	return float2(float(h >> 16u), float(h & 0xFFFFu)) * (1.0 / 65536.0) - 0.5;
}
// Set per pixel / ray by the includer: g_visLayersOn (the moded records multiply on this ray: the point trace, the sun's Penumbra and RR routes; off =
// the SIGMA route, where every record keeps the old rules: decision D-10); g_visLayers counts this ray's layers (CharacterTable resets it);
// g_visRecvUv / g_visRecvTexel: the hair receiver's texcoord and texel size (the receiver probe), for the mate exclusion.
static bool g_visLayersOn = false;
static uint g_visLayers = 0u;
static float2 g_visRecvUv = float2(-1.0e6, -1.0e6);
static float g_visRecvTexel = 0.0;

uint VisAlphaMode(uint a_flags)
{
	return (a_flags & kAlphaModeMask) >> 4u;
}

/// The triangle's sheet state (0 when the record cannot be read).
uint VisSheetState(uint a_id, uint a_prim)
{
	const AlphaInfo info = AlphaInfos[a_id - 1u];
	if (a_prim >= info.Triangles)
		return 0u;
	return AlphaUVs[info.UvBase + a_prim * 2u + 1u].y >> 24u;
}

/// The candidate's texcoord (the material's transform applied) and the texture's texel size in texcoords; false: unreadable.
bool VisTexcoordAt(uint a_id, uint a_prim, float2 a_bary, out float2 o_uv, out float o_texel)
{
	o_uv = 0.0;
	o_texel = 0.0;
	const AlphaInfo info = AlphaInfos[a_id - 1u];
	if (a_prim >= info.Triangles)
		return false;
	const uint base = info.UvBase + a_prim * 2u;
	const uint2 c0 = AlphaUVs[base];
	const uint2 c1 = AlphaUVs[base + 1u];
	const float w0 = 1.0 - a_bary.x - a_bary.y;
	o_uv = (UnpackTexcoord(c0.x) * w0 + UnpackTexcoord(c0.y) * a_bary.x + UnpackTexcoord(c1.x) * a_bary.y) * info.UvTransform.zw + info.UvTransform.xy;
	o_texel = (info.Texture & kAlphaFallbackBit) != 0u ? 1.0 / 256.0 : 1.0 / max(info.TextureSize, 1.0);
	return all(isfinite(o_uv));
}

/// The record's texture alpha at a texcoord and level of detail (the 256 x 256 copy layers have 5 levels).
float VisAlphaSample(AlphaInfo a_info, float2 a_uv, float a_lod)
{
	[branch] if (a_info.Texture & kAlphaFallbackBit)
	{
		return AlphaLayers.SampleLevel(AlphaSampler, float3(a_uv, float(a_info.Texture & 0xFFFFu)), min(a_lod, 4.0));
	}
	return AlphaTextures[NonUniformResourceIndex(a_info.Texture)].SampleLevel(AlphaSampler, a_uv, min(a_lod, max(a_info.TextureLevels - 1.0, 0.0))).a;
}

/// (R3 / R4) VisLayerT: the transmittance of one moded cut-out candidate before the user's strength (spec section 1.1). a_footprint: the world size the
/// ray's light covers at the hit (hair: the light's cone; cloth: the receiver's pixel plus the cone).
///   mode 2: 1 - a, a prefiltered over the footprint (1 - a is linear in a: the mip chain is exact for one layer; Williams 1983);
///   modes 1 / 3: stochastic texture filtering (Fajardo, Wronski, Salvi, Pharr 2023: filter after the non-linear step): the texcoord jittered inside the
///   footprint with this ray's own random numbers, the finest level read, then the game's test: failed 1; passed 0 (mode 1) or 1 - a (mode 3).
///   opaqueAbove (a folded test-only draw copy) first: a >= it is opaque. Unreadable record: the texture's coarsest level (its mean alpha), the
///   prefilter's limit, as a blend.
float VisLayerT(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir)
{
	const AlphaInfo info = AlphaInfos[a_id - 1u];
	const uint mode = VisAlphaMode(info.Flags);
	float2 uv;
	float texel;
	float vertexAlpha = 1.0;
	[branch] if (!VisTexcoordAt(a_id, a_prim, a_bary, uv, texel))
	{
		g_visCntUnreadable += 1u;
		const float mean = VisAlphaSample(info, float2(0.5, 0.5), 16.0) * info.AlphaScale;
		return saturate(1.0 - mean);
	}
	{
		const uint corners = AlphaUVs[info.UvBase + a_prim * 2u + 1u].y;
		const float3 ca = float3(uint3(corners, corners >> 8u, corners >> 16u) & 0xFFu) / 255.0;
		vertexAlpha = ca.x * (1.0 - a_bary.x - a_bary.y) + ca.y * a_bary.x + ca.z * a_bary.y;
	}
	const uint densityByte = info.Flags >> 24u;
	const float uvPerUnit = densityByte != 0u ? exp2((float(densityByte) - 128.0) * 0.125) : 1.0 / kAlphaTextureWorld;
	const float footprintUV = max(a_footprint, 0.0) * uvPerUnit;
	float alpha;
	[branch] if (mode == 2u)
	{
		const float size = (info.Texture & kAlphaFallbackBit) != 0u ? 256.0 : max(info.TextureSize, 1.0);
		alpha = VisAlphaSample(info, uv, max(log2(max(size * footprintUV, 1e-6)), 0.0)) * info.AlphaScale * vertexAlpha;
	}
	else
	{
		const float2 jitter = VisLayerJitter(a_dir, a_id, a_prim);
		alpha = VisAlphaSample(info, uv + jitter * footprintUV, 0.0) * info.AlphaScale * vertexAlpha;
	}
	const uint opaqueAbove = (info.Flags >> 16u) & 0xFFu;
	if (opaqueAbove != 0u && alpha >= float(opaqueAbove) * (1.0 / 255.0))
		return 0.0;
	[branch] if (mode != 2u)
	{
		const float raster = float((info.Flags >> 8u) & 0xFFu) * (1.0 / 255.0);
		const bool drawn = (info.Flags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
		if (!drawn)
			return 1.0;
		if (mode == 1u)
			return 0.0;
	}
	return saturate(1.0 - alpha);
}

/// (R3) Is this moded hair candidate counted at all (the dropped draw copy, a duplicate sheet, the sheet facing away, the hair receiver's own mate)?
bool VisLayerCounts(uint a_flags, uint a_id, uint a_prim, float2 a_bary, bool a_front, bool a_receiverMate, float a_t)
{
	if ((a_flags & kAlphaFlagDrop) != 0u)
		return false;
	if ((a_flags & kAlphaFlagHair) == 0u)
		return true;  // garments: every layer counts (spec section 3.2)
	const uint sheet = VisSheetState(a_id, a_prim);
	if (sheet == kSheetDuplicateState)
		return false;
	if (sheet == kSheetPairedState) {
		if (a_front != kSheetCountFront)
			return false;
		float2 uv;
		float texel;
		if (a_receiverMate && a_t <= kRoMateT && VisTexcoordAt(a_id, a_prim, a_bary, uv, texel) &&
			all(abs(uv - g_visRecvUv) <= kVisMateTexels * max(texel, g_visRecvTexel)))
			return false;
	}
	return true;
}
#else
bool VisIsHair(uint a_id)
{
	return true;
}
#endif

// (53v) The receiving character as the receiver probe found it: code (key | kBodyFrontKnown | kBodyOuterFront as 53t; 0 = none; kBodyKeyUnknown
// = not probed yet), its hit triangle (TLAS instance, geometry, primitive) and its smooth start (smooth: 1 made, 0 none; (53ay) 2 the flat start of kVisAySelfId).
struct BodyRecv
{
	uint code;
	uint inst;
	uint geom;
	uint prim;
	uint smooth;
	float3 origin;  // P' + Ns x kBodySmoothEps
	float3 ns;
	float behind;   // (53af) the opaque probe hit's distance behind the pixel along the probe (0: none / alpha key)
};

BodyRecv BodyRecvUnknown()
{
	BodyRecv r;
	r.code = kBodyKeyUnknown;
	r.inst = 0u;
	r.geom = 0u;
	r.prim = 0u;
	r.smooth = 0u;
	r.origin = 0.0;
	r.ns = 0.0;
	r.behind = 0.0;
	return r;
}

/// (53ac) The receiver is an opaque character surface whose outer side is known (the own-body rules apply to its rays).
bool BodyRecvOpaque(BodyRecv r)
{
	return r.code != kBodyKeyUnknown && r.code != 0u && (r.code & kBodyFrontKnown) != 0u;
}

// (S1.2) The published skinned-normals buffer's access (the table walk, the record load, OctDecode). Included here, where OctDecode was
// defined before S1.2: the position keeps the DXIL identical (dxc declares intrinsics in first-use order).
#include "CharacterNormals.hlsli"

// (53v) Own Body: Smooth-Surface Ray Start: a character triangle's surface record (table t13 -> records t12 in the point trace, 32 bytes each;
// read through CharacterNormals.hlsli, S1.2)
// -> the shading point lifted onto the smooth surface (Hanika 2021: P' = P_hit - sum_i b_i min(0, dot(P_hit - p_i, n_i)) n_i, with
// dot(P_hit - p_i, n_i) = sum_j b_j e_ij) and the interpolated normal Ns. False: no record, or a normal facing away from the side the probe met.
#if RO_SURFACE_HIT
/// (U2-1) The lifted point itself (no start offset: the ray segment moves the start, RayOriginTable.hlsli RaySegmentOf) and Ns. False as SmoothStartAt.
/// (U3-2) o_reach: the largest height of the triangle's own record (max |e_ij|): within the triangle no lift is longer (the lift is a convex
/// combination of the corners' projections, each no longer than its height), the bound the receiver's surface takes instead of a global clamp.
bool SmoothLiftAt(uint a_inst, uint a_geom, uint a_prim, float2 a_bary, float3 a_hitP, float3 a_probeDir, out float3 o_lifted, out float3 o_ns, out float o_reach)
{
	o_lifted = 0.0;
	o_ns = 0.0;
	o_reach = 0.0;
	CHAR_SURFACE_WALK_OR_RETURN(a_inst, a_geom, a_prim, rec);  // (S1.2) CharacterNormals.hlsli
	const uint base = CHAR_SURFACE_RECORD_BYTE(rec, a_prim);
	CHAR_SURFACE_LOAD(base, n0, n1, n2, e0, e1, e2);  // (S1.2) CharacterNormals.hlsli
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
/// The former start (contract E2: the Character Table switch-off arm's probe, RayLibFilters.inl RL_F_RECEIVER / RL_F_BODY_PROBE): the lifted point
/// moved kBodySmoothEps along Ns.
bool SmoothStartAt(uint a_inst, uint a_geom, uint a_prim, float2 a_bary, float3 a_hitP, float3 a_probeDir, out float3 o_origin, out float3 o_ns)
{
	float3 lifted;
	float reach;
	o_origin = 0.0;
	if (!SmoothLiftAt(a_inst, a_geom, a_prim, a_bary, a_hitP, a_probeDir, lifted, o_ns, reach))
		return false;
	o_origin = RayOriginProbeHit(lifted, o_ns, kBodySmoothEps);  // (A2) RayOriginTable.hlsli
	return true;
}
#else  // the variants without the receiving surface's entry: as it was
bool SmoothStartAt(uint a_inst, uint a_geom, uint a_prim, float2 a_bary, float3 a_hitP, float3 a_probeDir, out float3 o_origin, out float3 o_ns)
{
	o_origin = 0.0;
	o_ns = 0.0;
	CHAR_SURFACE_WALK_OR_RETURN(a_inst, a_geom, a_prim, rec);  // (S1.2) CharacterNormals.hlsli
	const uint base = CHAR_SURFACE_RECORD_BYTE(rec, a_prim);
	CHAR_SURFACE_LOAD(base, n0, n1, n2, e0, e1, e2);  // (S1.2) CharacterNormals.hlsli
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
	o_origin = RayOriginProbeHit(lifted, ns, kBodySmoothEps);  // (A2) RayOriginTable.hlsli
	return true;
}
#endif

// (53ai) The interpolated vertex normal of a character triangle at a hit (the same surface record as SmoothStartAt). False: no record.
bool VisSmoothNormalAt(uint a_inst, uint a_geom, uint a_prim, float2 a_bary, out float3 o_ns)
{
	o_ns = 0.0;
	CHAR_SURFACE_WALK_OR_RETURN(a_inst, a_geom, a_prim, rec);  // (S1.2) CharacterNormals.hlsli
	const uint3 np = CHAR_SURFACE_NORMAL_WORDS(CHAR_SURFACE_RECORD_BYTE(rec, a_prim));
	const float3 ns = (1.0 - a_bary.x - a_bary.y) * OctDecodeSnorm16(np.x) + a_bary.x * OctDecodeSnorm16(np.y) + a_bary.y * OctDecodeSnorm16(np.z);
	const float len = length(ns);
	if (!(len > 1e-4))
		return false;
	o_ns = ns / len;
	return true;
}

// (53r) The character a body pixel shows (its instances' key; 0 = none traced there): the nearest opaque character hit of a short probe
// through P along the view ray, else along the normal (silhouettes), as TraceAOCS CharacterAt.
// (53t) The code: the key with kBodyFrontKnown and, if the hit triangle's front face was the one met (the outer side, seen from outside),
// kBodyOuterFront. a_alphaKey (item 4 only): with no opaque hit, an alpha-tested character candidate's key (no alpha test; front unknown).
// (53v) io_r takes the hit (instance, geometry, primitive; with a_smooth its smooth start) and is left as it was when nothing qualifies.
// a_tol > 0 (item 6): the hit must lie within a_tol of the pixel (the probe starts kBodyProbe before it).
#include "RayLib.hlsli"
// (S1.3 C4) A probe on RayLib's core (decision 2): row kChar, filter RL_F_BODY_PROBE (its logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_BODY_PROBE
#define RL_SIGNATURE bool BodyProbe(float3 origin, float3 dir, bool a_alphaKey, float a_tol, bool a_smooth, inout BodyRecv io_r)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN window ? max(kBodyProbe - a_tol, 0.0) : 0.0
#define RL_TMAX window ? kBodyProbe + a_tol : 2.0 * kBodyProbe
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK kVisCharacterMasks
#include "RayLibTrace.inl"

// (53ay) kVisAyThisFrame: does the pixel show a drawn character cut-out (a hair card, lace) this frame -- a candidate within a_tol of the pixel along
// the view ray that passes its raster alpha test (the picture draws it there)? Such a pixel is a card over the skin, never a body receiver (its
// probe would find the scalp beneath it and hand it the scalp's start). Without RT_ALPHA no cut-out is in the scene: false.
// (S1.3 C4) A probe on RayLib's core (decision 2): row kChar, filter RL_F_VIS_CARD_AT_PIXEL (its logic in RayLibFilters.inl).
#if defined(RT_ALPHA)
#define RL_ROW kChar
#define RL_FILTER RL_F_VIS_CARD_AT_PIXEL
#define RL_SIGNATURE bool VisCardAtPixel(float3 P, float3 V, float a_tol, float a_footprint)
#define RL_ORIGIN RayOriginAlong(P, V, a_tol)  // (A2) RayOriginTable.hlsli
#define RL_DIR -V
#define RL_TMIN 0.0
#define RL_TMAX 2.0 * a_tol
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK kVisCharacterMasks
#include "RayLibTrace.inl"
#else
bool VisCardAtPixel(float3 P, float3 V, float a_tol, float a_footprint)
{
	return false;
}
#endif

// (53r) The receiver (code 0 = none); (53t) as a receiver code (BodyProbe). a_alphaKey: (53t item 4) a third probe along the view ray accepts an
// alpha-tested character (hair cards) for the key alone. (53v) a_onBody (item 6): every probe's hit within the pixel's tolerance; a_smooth:
// the hit's smooth start (kBody2Smooth).
BodyRecv BodyKeyAt(float3 P, float3 V, float3 N, float dist, bool a_alphaKey, bool a_onBody, bool a_smooth, inout uint rays)
{
	g_visFlatN = N;  // (53ay) kVisAySelfId
	BodyRecv r = BodyRecvUnknown();
	r.code = 0u;
#if RO_NEW_PATH
	const float tol = a_onBody ? RayOriginReceiverTolerance(dist, false) : 0.0;  // (A2) RayOriginTable.hlsli (the old rules' row)
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
	const float tol = a_onBody ? min(kBodyOnTolBase + kBodyOnTolPerUnit * dist, kBodyOnTolMax) : 0.0;
#endif
	rays += 1u;
	if (BodyProbe(RayOriginAlong(P, V, kBodyProbe), -V, false, tol, a_smooth, r))
		return r;
	rays += 1u;
	if (BodyProbe(RayOriginAlong(P, N, kBodyProbe), -N, false, tol, a_smooth, r) || !a_alphaKey)
		return r;
	rays += 1u;
	BodyProbe(RayOriginAlong(P, V, kBodyProbe), -V, true, tol, a_smooth, r);
	return r;
}

// (53v) Own Body: Smooth-Surface Ray Start: the receiver's own triangles from the smooth start r.origin toward the same sample (dir, tMax).
// a_side (53t item 1): an outer side blocks (true, o_tHit), inner sides with no outer side on the ray go to o_selfT (the caller's rule for them);
// item 1 off: every hit goes to o_selfT. owner / ownerTMax: a light the receiver carries (its hand and arm within the carrier clearance do not
// block). (53ac) a_rules: kVisOwnTriSide / kVisHairCaster / kVisClosest (0 = 53aa exactly); a_footprint + t x a_footprintPerT: the alpha mip
// of the own cut-out parts (kVisHairCaster).
// (S1.3 C3) The loop is RayLib's filter form: row kChar, filter RL_F_OWN_BODY_SMOOTH (its rule logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_OWN_BODY_SMOOTH
#define RL_SIGNATURE bool OwnBodySmooth(BodyRecv r, float3 dir, float tMax, uint mask, bool a_side, uint owner, float ownerTMax, uint a_rules, float a_footprint, \
	float a_footprintPerT, out float o_tHit, out float o_selfT)
#define RL_ORIGIN r.origin
#define RL_DIR dir
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#include "RayLibTrace.inl"

// (53ao) Other Actors: No Character TMin (audit #4): the near segment of a shadow ray against the OTHER characters, from the receiving surface
// itself. The character ray starts at the normal-offset origin (P + N x 2 - 4 units) and skips every character for its first Bias.z / Bias.w
// units (45i: the acne guard for the receiver's own coarse mesh), so another actor nearer than that -- a hand on the shoulder, an arm over it,
// a body against a wall or a floor, feet on the ground -- cast no shadow. This ray covers that range for the others only: from P + N x
// kVisNearEps (the receiving surface, as the reference's start: Hanika 2021 / Cycles offset the shadow ray only by a hair), up to where the
// character ray's TMin ends; the receiver's own instances (a_ownKey; 0 = a world surface: none) are not candidates, so its own mesh can't
// shadow it here. Testing the others from the offset origin instead (measured, tools/bodyrender ao): the origin jumps over thin contact geometry
// (fingers 0.5 units over the shoulder) and lands inside the other actor -- 20 - 40x the false shadows. An opaque hit blocks only where the ray
// enters that actor (its interpolated vertex normal, the scene's character surface record, faces the ray): a start inside the other actor (the
// two clip into each other, or P is off by the depth precision) exits through its surface and is not a shadow; no record: no block (the old
// rule). Cut-outs: their alpha test, as the includer's character ray (a_cutoutsBlock: the variant without RT_ALPHA). Carrier rule as
// BlockedExcept (owner != 0: its body within the clearance of the light, past ownerTMax, does not block).
static const float kVisNearEps = kRoNearStart;  // (A2) RayOriginTable.hlsli
// (S1.3 C3) The loop is RayLib's filter form: row kChar, filter RL_F_VIS_NEAR_OTHERS (its rule logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_VIS_NEAR_OTHERS
#define RL_SIGNATURE bool VisNearOthers(float3 a_origin, float3 a_dir, float a_tMax, uint a_mask, uint a_ownKey, uint a_owner, float a_ownerTMax, float a_footprint, float a_perT, \
	bool a_cutoutsBlock, out float o_tHit)
#define RL_ORIGIN a_origin
#define RL_DIR a_dir
#define RL_TMIN 0.0
#define RL_TMAX a_tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK a_mask
#include "RayLibTrace.inl"

// ---- (R1 / R2, specs\spec-r1-r2.md) The new rules' receiver and character query. The functions above stay the old rules'. ----
#include "RayOrigin.hlsli"  // the restart queries (part 2), where they always were; the table (part 1) is included at the top
// (A2) The receiver kinds, the starts and the character TMin are RayOrigin.hlsli's (included at the top): BodyRecv.smooth holds a kRoRecv* kind.
// BodyRecv.smooth: 1 the Hanika start, 2 a flat start (no surface record), kRecvCard a drawn cut-out (hair card, lace): origin = the hit, ns = the probe's side.
static const uint kRecvCard = kRoRecvCard;
static const uint kRecvHair = kRoRecvHair;      // kRecvCard, and hair
static const uint kRecvMissed = kRoRecvMissed;  // a marked character pixel without a traced surface at it: no key, no start of its own (RayOriginCharTMin)
// Remix calcShadowTerminatorOffset maxLength (2 cm): the lift of a large triangle would leak light.
static const float kTerminatorMaxLift = kRoSmoothMaxLift;  // (A2) RayOrigin.hlsli
// The carried group's key (R2): the hand parts and held items of character k carry k ^ kCarriedKey (a key may use every one of its 24 bits).
static const uint kCarriedKey = 0x800000u;
static const uint kPlayerMask = 0x02u, kOthersMask = 0x04u;

/// Do two instance keys name the same character (its carried group belongs to it)?
bool SameCharacter(uint a_key, uint a_other)
{
	return ((a_key ^ a_other) & ((g_visAy & kRulesCarried) != 0u ? 0x7FFFFFu : 0xFFFFFFu)) == 0u;
}

/// A carried light (a_owner: its carrier's key, 0 none): the hand and the held item (the carried group) do not block it. Only where the carrier has a hand
/// part of its own (kCarriedHand, set per light with the carried groups); else, as before, nothing of the carrier within the clearance of the light blocks.
static const uint kOwnerMask = 0x1FFFFFFu;  // PLSource.Info.w: the key and kCarriedHand
static const uint kCarriedHand = 1u << 24u;
bool VisCarrierSkip(uint a_key, uint a_owner, float a_t, float a_ownerTMax)
{
	const uint owner = a_owner & 0xFFFFFFu;
	return owner != 0u && ((a_owner & kCarriedHand) != 0u ? a_key == (owner ^ kCarriedKey) : (SameCharacter(a_key, owner) && a_t >= a_ownerTMax));
}

bool RecvIsCharacter(BodyRecv r)
{
#if RO_SURFACE_HIT
	return r.smooth != 0u && r.smooth != kRecvMissed && r.smooth != kRoRecvNoAnswer;  // (U1-3) a pixel without an answer has no receiver
#else
	return r.smooth != 0u && r.smooth != kRecvMissed;
#endif
}

bool RecvHasHorizon(BodyRecv r)
{
	return r.smooth == 1u || r.smooth == 2u;
}

// ---- (54p item 5, specs\contracts\face-normalmap-facing.zh.md; diagnosis reviews\face-selfshadow-54o-2026-12-20.md section 4.1) ----
// "New Rules: Ray Start: Skin Facing From the Normal Map": the ONE rule of the sun and the lamps for character skin with a normal map. On such skin the
// normal map (baked from the high-poly sculpt) is the accurate surface and the traced mesh -- its vertex normals Ns and the Phong surface built from
// them -- the approximation, so Ns no longer decides the facing and the mesh's own near hits within the disagreement's reach do not shadow it.
// Compiled only where the includer defines VIS_SKIN_MAP (the sun's and the point trace's new-rules and debug variants): the old variants never see it.
// A receiver qualifies (SkinMapBegin, once per pixel in each kernel's main) when: the switch reached the kernel (g_roFix kRoFixSkinMap); the new ray
// start runs; the pixel carries this frame's skin mark (DepthMask bit 0 under kRulesMarks: drawn with the skin shader, Lighting's SKIN mask
// reprojected); the receiver probe found an opaque character triangle with a surface record there (smooth 1: its shape -- TLAS instance and geometry --
// and its smooth normal Ns are known); and the shading normal Nsh (the G-buffer's normal-mapped normal: RTAO's normal prep, the one 54n reads) exists
// and lies within 87 degrees of Ns (else a failed reprojection: the old rules stay, as in VisSoftTerminator). For such a receiver:
//   1. Facing (VIS_HORIZON_BLOCKS): a sample is dark without a ray only when Nsh AND Ns both face away from it; where the two disagree the ray is
//      traced. Chiang's term (VisSoftTerminator, which takes Ns for the true surface) is not applied (SunSoftTerm / SlotRayNew).
//   2. Release (SkinMapReleases, in CharacterTable): an opaque candidate on the receiver's OWN SHAPE -- the same TLAS instance index and geometry index
//      (one skin shape; hair, brows, lashes, eyes, mouth, helmets, jewellery and garments of the same character are each their own geometry and are
//      never released) -- nearer than g_skinMapT is released when it is the same stretch of skin: met from inside (leaving the skin it started under),
//      or met from outside with its smooth normal within acos(kVisNearReleaseCos) of the receiver's (53ai's sheet test: folds -- the brow over the eye,
//      the lip over the mouth corner, the nostril wing -- face the other way and keep blocking).
//      g_skinMapT = kRoSkinMapCap x min(angle(Ns, Nsh) / kSkinMapFullAngle, 1): 0 where the mesh and the normal map agree, monotonic, at most kRoSkinMapCap.
//   53ai's Facet-Scale Hits Ignored (kVisNearRelease) is not applied to such a receiver (CharacterTable): this rule replaces it.
// Values: kRoSkinMapCap 1 unit = 53ai's facet scale (own shadows from 1.5 u on -- the nose on the cheek, the chin on the neck -- are untouched; the user
// lowers it first if the eye sockets, nostril wings or the lip shadow flatten in game). kSkinMapFullAngle 30 degrees: the cheek of the 54o probe (24
// degrees between Ns and Nsh, own-head hit at t 0.14 u) gets 0.8 u. No published method scales a self-hit distance by the normal disagreement
// (diagnosis section 3); the nearest are Hanika 2021 (an offset scaled by the geometry / vertex-normal discrepancy) and slope-scaled shadow-map bias.
// (V1, roadmap "V1 面部光追阴影", contract F1 / F2) Two more parts of the same rule, in the same entry (SkinMapReleases, sun and lamps alike):
//   F1. An exit of the own shape (met from inside) beyond g_skinMapT is no longer capped when no entry of the own shape lies nearer on the ray: the ray
//      started under the coarse skin (Ns faces away, Nsh toward the light: VIS_HORIZON_BLOCKS traced it) and the first own surface it meets is where it
//      leaves the head (the capture: such exits at 2.44 u side-lit / 1.30 u front-lit against a 0.82 u release). An exit after an own entry hit (the
//      ray went through a lump of the head: the nose, a lip) still blocks; an entry this rule releases (the start's own neighbouring facet, met at
//      t 0.1 - 0.7) is the same stretch of skin, not a hit. The candidates come in no order, so such exits are held (g_skinMapExit*) and decided
//      after the query (SkinMapHeldExitBlocks): they block when an own entry hit was met nearer than the farthest of them.
//   F2 (switch g_roFix kRoFixSkinFade, "Skin Facing: Fade Near Own Bumps", default on). An entry of the own shape on the same stretch of skin (the
//      53ai sheet test: folds facing back toward the receiver keep blocking) beyond g_skinMapT and nearer than
//      kRoSkinFadeReach no longer blocks outright: it keeps the share 1 - w of its shadow: VisTransmitThrough(1 - w) multiplies the ray's light by w (g_visTrans, the 53ax deterministic
//      transmittance) and the ray goes on; its exit within kRoSkinFadeReach is released with it (one bump, one fade). SkinMapFadeWeight:
//      w = A x B x C, A = min(angle(Ns, Nsh) / kSkinMapFullAngle, 1) (the disagreement share, the same ramp as g_skinMapT); B = 1 - smoothstep(s, 2 s,
//      Nsh . L), s = sin(angle(Ns, Nsh)): the ray rises above the normal map's tangent plane by t (Nsh . L) at distance t, the mesh's tilt alone
//      can stand t s above it there, so a hit is explained by the disagreement while Nsh . L <= s and is real relief from 2 s on; C = 1 - smoothstep(
//      kRoSkinMapCap, kRoSkinFadeReach, t) (the facet scale fully, nothing from kRoSkinFadeReach on: RayOriginTable.hlsli gives its basis).
#if defined(VIS_SKIN_MAP)
static const float kSkinMapFullAngle = 0.52359878;  // 30 degrees
static const float kSkinMapMinCos = 0.05;           // VisSoftTerminator's failed-reprojection limit (about 87 degrees)
static float3 g_skinMapN = float3(0.0, 0.0, 0.0);   // the receiver's shading normal while the rule runs at this pixel (0: it does not)
static float g_skinMapT = 0.0;                      // the release distance on the receiver's own shape
static float g_skinMapCos = 0.0;                    // dot(Ns, Nsh) of the qualifying receiver (the Ray Probe)
static float g_skinMapA = 0.0;                      // (V1 F2) min(angle(Ns, Nsh) / kSkinMapFullAngle, 1): g_skinMapT = kRoSkinMapCap x this
// (V1 F1) Per ray (SkinMapRayBegin, CharacterTable's prologue): the nearest own entry hit (not released by this rule) and the held own exits beyond g_skinMapT.
static float g_skinMapEntryT = 1.0e30;
static float g_skinMapExitNear = 1.0e30;
static float g_skinMapExitFar = -1.0;
static uint4 g_skinMapExitNearId = uint4(0u, 0u, 0u, 0u);  // instance, geometry, primitive, hit-group key (the debug variants' record)
static uint4 g_skinMapExitFarId = uint4(0u, 0u, 0u, 0u);
// SkinMapReleases' verdicts.
static const uint kSkinMapKeep = 0u;     // not this rule's: the candidate goes on to the table
static const uint kSkinMapRelease = 1u;  // released (within g_skinMapT; F2: the exit of a faded bump)
static const uint kSkinMapFade = 2u;     // (F2) faded: the ray's light was multiplied, the ray goes on
static const uint kSkinMapHold = 3u;     // (F1) an exit beyond g_skinMapT, decided after the query
#	ifndef VIS_RULE_SKIN_MAP
#		define VIS_RULE_SKIN_MAP 2u  // the debug variants name it (DebugTools kRuleSkinMap); the normal variants never read it
#	endif
#	ifndef VIS_RULE_SKIN_FADE
#		define VIS_RULE_SKIN_FADE 2u  // (V1 F2) the debug variants name it (DebugTools kRuleSkinFade)
#	endif

/// Once per pixel, in each kernel's main after its receiver probe. a_skinMark: this frame's skin mark at the pixel; a_nsh: the shading normal (0: none).
/// True: the rule runs at this pixel.
bool SkinMapBegin(BodyRecv r, bool a_skinMark, float3 a_nsh)
{
	g_skinMapN = float3(0.0, 0.0, 0.0);
	g_skinMapT = 0.0;
	g_skinMapCos = 0.0;
	g_skinMapA = 0.0;
	if ((g_roFix & kRoFixSkinMap) == 0u || (g_visAy & kRulesRayStart) == 0u || !a_skinMark || r.smooth != 1u || !BodyRecvOpaque(r))
		return false;
	const float c = dot(r.ns, a_nsh);
	if (!(c >= kSkinMapMinCos))  // no shading normal (0), or a failed reprojection
		return false;
	g_skinMapN = a_nsh;
	g_skinMapCos = c;
	g_skinMapA = saturate(acos(min(c, 1.0)) / kSkinMapFullAngle);
	g_skinMapT = kRoSkinMapCap * g_skinMapA;
	return true;
}

/// The rule runs at this pixel.
bool SkinMapActive()
{
	return any(g_skinMapN != 0.0);
}

/// (V1 F1) Once per character query, before its candidates: no own entry met, no exit held.
void SkinMapRayBegin()
{
	g_skinMapEntryT = 1.0e30;
	g_skinMapExitNear = 1.0e30;
	g_skinMapExitFar = -1.0;
}

/// (V1 F2) w: the share of an own entry's shadow that the normal-map disagreement explains at distance a_t toward a_dir, i.e. the share of the ray's
/// light it lets through (the caller multiplies the light by w; 0: none, it blocks).
float SkinMapFadeWeight(float a_t, float3 a_dir)
{
	const float s = sqrt(saturate(1.0 - g_skinMapCos * g_skinMapCos));  // sin(angle(Ns, Nsh))
	const float b = s > 0.0 ? 1.0 - smoothstep(s, 2.0 * s, dot(g_skinMapN, a_dir)) : 0.0;
	return g_skinMapA * b * (1.0 - smoothstep(kRoSkinMapCap, kRoSkinFadeReach, a_t));
}

/// Rule 2 (with V1 F1 / F2): this opaque own candidate (TLAS instance, geometry, primitive, barycentrics, front face, distance, the ray's direction, its
/// hit-group key) for the receiver r: kSkinMapKeep / kSkinMapRelease / kSkinMapFade / kSkinMapHold.
uint SkinMapReleases(BodyRecv r, uint a_inst, uint a_geom, uint a_prim, float2 a_bary, bool a_front, float a_t, float3 a_dir, uint a_key)
{
	if (!SkinMapActive() || r.smooth != 1u || a_inst != r.inst || a_geom != r.geom)
		return kSkinMapKeep;
	const bool fade = (g_roFix & kRoFixSkinFade) != 0u;
	if (a_front != ((r.code & kBodyOuterFront) != 0u))
	{
		// Met from inside: leaving the skin. Within g_skinMapT: released (54p). (F2) Within the fade's reach: the exit of a bump whose entry was
		// faded (an entry the fade kept has blocked the ray already). (F1) Beyond: held, decided after the query by the own entries met.
		if (a_t < g_skinMapT || (fade && a_t < kRoSkinFadeReach))
			return kSkinMapRelease;
		const uint4 id = uint4(a_inst, a_geom, a_prim, a_key);
		if (a_t < g_skinMapExitNear) {
			g_skinMapExitNear = a_t;
			g_skinMapExitNearId = id;
		}
		if (a_t > g_skinMapExitFar) {
			g_skinMapExitFar = a_t;
			g_skinMapExitFarId = id;
		}
		return kSkinMapHold;
	}
	// (F1) An entry counts as a hit before the held exits unless this rule releases it (a released entry -- the receiver's own neighbouring facet,
	// crossed at t 0.1 - 0.7 just after the start -- is the same stretch of skin, not a hit: counting it kept every exit of the capture blocked).
	float3 nh;
	const bool sheet = (a_t < g_skinMapT || (fade && a_t < kRoSkinFadeReach)) && VisSmoothNormalAt(a_inst, a_geom, a_prim, a_bary, nh) &&
	                   dot(nh, r.ns) > kVisNearReleaseCos;  // the same stretch of skin (not a fold), within this rule's reach
	if (sheet && a_t < g_skinMapT)
		return kSkinMapRelease;
	g_skinMapEntryT = min(g_skinMapEntryT, a_t);  // a hit: kept (it blocks) or faded below
	if (!sheet)
		return kSkinMapKeep;
	const float w = SkinMapFadeWeight(a_t, a_dir);
	return (w > 0.0 && !VisTransmitThrough(1.0 - w)) ? kSkinMapFade : kSkinMapKeep;
}

/// (V1 F1) After the character query: does a held own exit block (an own entry lies nearer than it)? a_committed / a_committedT: the query's own
/// result (a nearer committed hit stands). o_t: the held exit's distance (the nearest held exit beyond the nearest entry when that is known, else
/// the farthest); o_id: its instance, geometry, primitive and key.
bool SkinMapHeldExitBlocks(bool a_committed, float a_committedT, out float o_t, out uint4 o_id)
{
	const bool nearOne = g_skinMapExitNear > g_skinMapEntryT;
	o_t = nearOne ? g_skinMapExitNear : g_skinMapExitFar;
	o_id = nearOne ? g_skinMapExitNearId : g_skinMapExitFarId;
	return g_skinMapExitFar > g_skinMapEntryT && (!a_committed || o_t < a_committedT);
}
#endif

/// (R1; 54p item 5) The horizon of the new rules, the one test of the sun and the lamps: is the sample toward dir dark without a ray? A receiver with a
/// horizon (smooth 1 / 2) whose smooth normal faces away -- unless the Skin Facing rule runs at this pixel and the normal map faces the sample (the two
/// disagree: the ray decides). A macro, not a function (as CharacterNormals.hlsli): a call changes the DXIL of the point trace's Count / NearSkip
/// variants (both rule sets at run time, no VIS_SKIN_MAP), which must stay 54o's byte for byte; without VIS_SKIN_MAP it expands to 54o's expression.
#if defined(VIS_SKIN_MAP)
#	define VIS_SKIN_MAP_FACING(r, dir) && (!SkinMapActive() || dot(g_skinMapN, (dir)) <= 0.0)
#else
#	define VIS_SKIN_MAP_FACING(r, dir)
#endif
#define VIS_HORIZON_BLOCKS(r, dir) (RecvHasHorizon(r) && dot((r).ns, (dir)) <= 0.0 VIS_SKIN_MAP_FACING(r, dir))
#if RO_SURFACE_HIT
/// (U3-2, refout contract "character RT shadow" U3) THE horizon of the segment's arm (New Rules: Ray Start and Character Table; the sun's SunRaySeg
/// and the lamps' SlotRaySeg): is the sample toward dir dark without a ray? Only the receiver's REFERENCE NORMAL decides, the normal of the same
/// surface representation its start lies on (ReceiverSurfaceAt: the smooth surface's Ns with the lifted start, the record's geometric normal Ng with
/// the record point); no depth normal and no normal map (the shading normal is Lighting's: its terminator term, RTTerminator). A receiver without a
/// reference normal (no surface record) has no horizon: its rays decide. VIS_HORIZON_BLOCKS above stays the switch-off arm's (contract E2).
#	define VIS_SEG_HORIZON_BLOCKS(r, dir) (RecvHasHorizon(r) && any((r).ns != 0.0) && dot((r).ns, (dir)) <= 0.0)
#endif

#if RO_SURFACE_HIT
// (U1-2 / U1-3) The receiving surface's entry (SurfaceHitAt): its own file, so that every pass includes the same one (this library for the sun
// and the lamps; TraceAOCS and TraceReflectCS directly).
#	include "SurfaceHit.hlsli"
#endif

// The receiver: of the character surfaces the picture draws within a_tol of the pixel along the probe, the one nearest the pixel (not the one nearest the
// camera: blended hair in front of the skin writes no depth). a_err: the start's offset (RayOriginTracedError).
#define RL_ROW kChar
#define RL_FILTER RL_F_RECEIVER
#define RL_SIGNATURE bool ReceiverProbe(float3 origin, float3 dir, uint a_mask, float a_tol, float a_footprint, float a_err, inout BodyRecv io_r)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN max(kBodyProbe - a_tol, 0.0)
#define RL_TMAX kBodyProbe + a_tol
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK a_mask
#include "RayLibTrace.inl"

/// The character surface at the pixel (smooth 0: none, a world surface): along the view ray, else along the normal (silhouettes).
#if RO_SURFACE_HIT
/// (contract E2) In the variants with the receiving surface's entry this is the switch-off arm of "New Rules: Character Table" alone, kept as it was
/// until the old path's cleanup unit: ReceiverAt (below) takes it only while kRulesCharTable is off.
BodyRecv ReceiverAtTableOff(float3 P, float3 V, float3 N, float dist, uint a_mask, float a_footprint, bool a_marked, inout uint rays)
#else
BodyRecv ReceiverAt(float3 P, float3 V, float3 N, float dist, uint a_mask, float a_footprint, bool a_marked, inout uint rays)
#endif
{
	g_visFlatN = N;
#if defined(RT_ALPHA)
	g_visRecvUv = float2(-1.0e6, -1.0e6);  // (R3) set by the probe when the receiver is a card
#endif
	BodyRecv r = BodyRecvUnknown();
	r.code = 0u;
	// The raster / ray tracing mismatch (kBodyOnTolBase) plus the old distance term, or (R2) nothing that depends on the camera but the depth's own error.
	const float err = RayOriginTracedError(dist);
#if RO_NEW_PATH
	const float tol = RayOriginReceiverTolerance(dist, (g_visAy & kRulesCharTable) != 0u);  // (A2) RayOriginTable.hlsli
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
	const float tol = (g_visAy & kRulesCharTable) != 0u ? kBodyOnTolBase + g_roDepthErr : min(kBodyOnTolBase + kBodyOnTolPerUnit * dist, kBodyOnTolMax);
#endif
	rays += 1u;
	if (ReceiverProbe(RayOriginAlong(P, V, kBodyProbe), -V, a_mask, tol, a_footprint, err, r))
		return r;
	rays += 1u;
	if (!ReceiverProbe(RayOriginAlong(P, N, kBodyProbe), -N, a_mask, tol, a_footprint, err, r) && a_marked)
		r.smooth = kRecvMissed;
	return r;
}

#if RO_SURFACE_HIT
// (U1-2) This pixel's surface record, as the entry answered it (the kernels' diagnostics read it; the rays read the receiver made from it).
static SurfaceHit g_surfHit;
// (U1-2) This pixel as the entry sees it: set by the kernel (SURFACE_PIXEL_AT, SurfaceHit.hlsli) before it asks ReceiverAt.
static SurfacePixel g_surfPixel;

/// (U3-2, refout contract "character RT shadow" U3) THE continuous surface of an opaque character receiver, made in ONE place on its receiving surface
/// record h (SurfaceHit.hlsli): o_pos the surface position its rays start from (the ray segment moves it off by its error bound), o_ref the reference
/// normal of that same surface (the segment's horizon, VIS_SEG_HORIZON_BLOCKS, and Lighting's terminator term read it: ReferenceNormalStore). Returns
/// the kind:
///   kRoRecvSmooth  the smooth surface (Hanika 2021; the record's corner normals and heights, RAY_ORIGIN_SMOOTH_* via SmoothLiftAt): the lifted point and
///                  the interpolated vertex normal Ns. The lift is bounded by the triangle's OWN quantities only: no longer than its record's largest
///                  height (o_reach of SmoothLiftAt; no global clamp), and taken only where Ns and the lifted point lie on the outer side of the
///                  triangle's own plane, the side of its geometric normal Ng the probe met (Cycles shadow_ray_smooth_surface_offset: no offset
///                  unless the normal points out). A ray from the start toward Ng's upper half then never meets its own triangle.
///   kRoRecvFlat    else the flat triangle: the record point and the record's geometric normal Ng (no depth normal, no normal map); without a
///                  surface record (not expected while the entry is asked: every drawn character shape has records) no reference normal (0).
/// The probe direction is the entry's own pixel (g_surfPixel, precise and the same in every pass), not the kernel's.
uint ReceiverSurfaceAt(SurfaceHit h, out float3 o_pos, out float3 o_ref)
{
	o_pos = h.position;
	o_ref = 0.0;
	[branch] if ((h.flags & kSurfRecord) == 0u)
		return kRoRecvFlat;
	o_ref = h.ng;
	const float3 probe = (h.flags & kSurfNormalProbe) != 0u ? -g_surfPixel.Nd : -g_surfPixel.V;
	float3 lifted, ns;
	float reach;
	[branch] if (SmoothLiftAt(h.inst, h.geom, h.prim, h.bary, h.position, probe, lifted, ns, reach))
	{
		float3 lift = lifted - h.position;
		const float liftLen = length(lift);
		lift *= liftLen > reach ? reach / liftLen : 1.0;  // the triangle's own bound (inside it, a no-op)
		[branch] if (dot(ns, h.ng) > 0.0 && dot(lift, h.ng) >= 0.0)
		{
			o_pos = h.position + lift;
			o_ref = ns;
			return kRoRecvSmooth;
		}
	}
	return kRoRecvFlat;
}

/// (U1-2) The receiver the kernels' rays still start from (BodyRecv: the start's form until the ray segment's unit replaces it), made in ONE place
/// from the entry's surface record: an opaque triangle its continuous surface (U3-2, ReceiverSurfaceAt: the Hanika start or the flat one, each with
/// its reference normal), a drawn cut-out its hit (its start is made per ray). No valid record: a world surface
/// (kSurfNone), or (U1-3) NO ANSWER (kRoRecvNoAnswer: a marked pixel missed, more than one surface, a version without a bound): the kernels trace
/// nothing from it (no TMin stands in for the missing surface).
BodyRecv ReceiverFromSurface(SurfaceHit h, float3 V, float3 N)
{
	g_visFlatN = N;
#if defined(RT_ALPHA)
	g_visRecvUv = float2(-1.0e6, -1.0e6);  // (R3) set below when the receiver is a card
#endif
	BodyRecv r = BodyRecvUnknown();
	r.code = 0u;
	[branch] if (!h.valid)
	{
		r.smooth = h.reason == kSurfNone ? 0u : kRoRecvNoAnswer;
		return r;
	}
	const float3 dir = (h.flags & kSurfNormalProbe) != 0u ? -N : -V;  // the probe that met it
	const float3 flatN = dot(N, dir) > 0.0 ? -N : N;
	r.inst = h.inst;
	r.geom = h.geom;
	r.prim = h.prim;
	r.behind = h.offset;
	r.code = h.surface & 0xFFFFFFu;
	[branch] if (h.material != 0u)
	{
		r.smooth = VisIsHair(h.material) ? kRecvHair : kRecvCard;
#if defined(RT_ALPHA)
		// (R3) The card receiver's texcoord: its front / back mate is told apart by it (VisLayerCounts).
		if (!VisTexcoordAt(h.material, h.prim, h.bary, g_visRecvUv, g_visRecvTexel))
			g_visRecvUv = float2(-1.0e6, -1.0e6);
#endif
		r.origin = h.position;
		r.ns = flatN;
		return r;
	}
	r.code |= kBodyFrontKnown | ((h.surface & kSurfFront) != 0u ? kBodyOuterFront : 0u);
	// (U2-1) r.origin is the SURFACE POSITION the ray segment starts from (RayOriginTable.hlsli RaySegmentOf moves it off along the record's
	// geometric normal by its error bound, SurfaceHit.hlsli RaySurfaceOf). (U3-2) It, the horizon's normal and Lighting's reference normal are the
	// ONE continuous surface of the record (ReceiverSurfaceAt): r.ns is that reference normal (0: none).
	r.smooth = ReceiverSurfaceAt(h, r.origin, r.ns);
	return r;
}

/// (U2) The pixel's receiving surface for the ray segment of the sun and the lamps (their BodyRecv: the kind, and r.origin the surface position).
#	define RecvSurface(a_r, a_P, a_N, a_depthErr) \
		RaySurfaceOf(g_surfHit, RecvIsCharacter(a_r) ? kRoRecvSmooth : ((a_r).smooth == kRoRecvNoAnswer ? kRoRecvNoAnswer : kRoRecvWorld), (a_r).origin, (a_P), (a_N), (a_depthErr))

#	if defined(VIS_REF_NORMAL_REGISTER)
// (U3-3, refout contract "character RT shadow" U3) The per-pixel reference normal of Lighting's terminator term (RayTracing/ShadingTerminator.hlsli,
// PS t67): ONE texture (Backend refNormal_), cleared to 0 ("none") before the trace; its UAV is in the table of the ONE pass that writes it this
// frame -- the sun trace when it runs, else the point trace (Backend kDynSunRefNormal / kDynPointRefNormal: the other pass's view is null). The
// includer names the register (the sun's u4, the point trace's u10).
RWTexture2D<unorm float4> RefNormalOut : register(VIS_REF_NORMAL_REGISTER);
/// THE write of the reference normal: the receiving surface's (ReceiverSurfaceAt, carried as r.ns of a receiver with a horizon) at pixel a_p, in the
/// segment's arm with Soft Terminator on (g_roFix kRoFixSoftTerm: in that arm it asks for Lighting's term; the switch-off arm keeps the former
/// trace-side term, contract E2). Nothing for any other pixel (the cleared 0: Lighting's term is 1 there). xyz = n / 2 + 1/2, w = 1.
void ReferenceNormalStore(int2 a_p, BodyRecv r)
{
	[branch] if (g_roSegArm && (g_roFix & kRoFixSoftTerm) != 0u && RecvHasHorizon(r) && any(r.ns != 0.0))
	{
		RefNormalOut[a_p] = float4(r.ns * 0.5 + 0.5, 1.0);
	}
}
#	endif
#	if defined(VIS_SURF_ID_REGISTER)
// (F2-D, refout contract "F2-D 本帧几何身份") The per-pixel surface identity the D3D11 no-answer fills compare (package/Shaders/Common/
// NoAnswerFill.hlsli; PointNoAnswer.hlsli, RTAOCommon.hlsli, ssrt_raymarch.hlsl): ONE R32_UINT texture (Backend surfId_), cleared to 0 ("not
// asked") before the trace; its UAV is in the table of the ONE pass that writes it this frame -- the reference normal's writer rule without its
// switch: the sun trace when it runs in the segment's arm, else the point trace (Backend kDynSunSurfId / kDynPointSurfId: the other pass's view is
// null). The includer names the register (the sun's u5, the point trace's u11).
RWTexture2D<uint> SurfIdOut : register(VIS_SURF_ID_REGISTER);
/// THE write of the identity: the entry's own (SurfaceHit::identity, made by SurfaceIdentityOf from this frame's geometry) at pixel a_p, in the
/// segment's arm, for a pixel the entry was asked at. Nothing for any other pixel (the cleared 0).
void SurfaceIdentityStore(int2 a_p)
{
	[branch] if (g_roSegArm && g_surfHit.identity != 0u)
	{
		SurfIdOut[a_p] = g_surfHit.identity;
	}
}
#	endif

/// (U1-2) The receiver of the new rules: the receiving surface's entry (SurfaceHitAt), the ONLY place that tells which traced character surface
/// the pixel shows. a_footprint / a_marked: the table-off arm's own (the entry reads the pixel itself, g_surfPixel, and first person; F2-D: no mark).
BodyRecv ReceiverAt(float3 P, float3 V, float3 N, float dist, uint a_mask, float a_footprint, bool a_marked, inout uint rays)
{
	[branch] if ((g_visAy & kRulesCharTable) == 0u)
	{
		g_surfHit = SurfaceHitNone();
		return ReceiverAtTableOff(P, V, N, dist, a_mask, a_footprint, a_marked, rays);  // (contract E2)
	}
	SurfaceProbeNotes notes;
	g_surfHit = SurfaceHitAt(g_surfPixel, (a_mask & kPlayerMask) == 0u, 0.0, notes, rays);  // the pixel as the kernel set it (SURFACE_PIXEL_AT); (F2-D) no marks
	return ReceiverFromSurface(g_surfHit, V, N);
}
#endif

/// Where the scene ray starts: the pixel, also on a character (its mesh is not in the scene; a foot sunk into the floor must not start below the floor).
float3 SceneStart(float3 P, float3 N, float a_depthErr)
{
#if RO_NEW_PATH
	return RayOriginScene(P, N, a_depthErr);  // (A2) RayOriginTable.hlsli
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
	return P + N * a_depthErr;
#endif
}

/// Where the character ray toward dir starts: the receiver's own start, or the pixel moved off its surface by the depth error.
float3 ReceiverStart(BodyRecv r, float3 P, float3 N, float a_depthErr, float a_tracedErr, float3 dir)
{
	if (RecvHasHorizon(r))
		return r.origin;  // the receiver probe made it (the Hanika start or RayOriginProbeHit)
#if RO_NEW_PATH  // (A2) RayOriginTable.hlsli
	if (r.smooth == kRecvCard || r.smooth == kRecvHair)
		return RayOriginCard(r.origin, r.ns, dir, a_tracedErr);
	return RayOriginScene(P, N, a_depthErr);
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
	if (r.smooth == kRecvCard || r.smooth == kRecvHair)
		return r.origin + r.ns * (dot(r.ns, dir) >= 0.0 ? a_tracedErr : -a_tracedErr);  // a two-sided card: the light's side
	return P + N * a_depthErr;
#endif
}

#if RO_SURFACE_HIT
// ---- (F6, refout contract "F6 face near-field self-occlusion"; U3-1 amended: one purely geometric near-field rule) The receiver's own skin, in
// the segment's arm of the character table only (g_roSegArm; the switch-off arm is the old rules', unchanged). It applies to an opaque character
// receiver (BodyRecvOpaque: its outer side's winding is known) whose geometry is skin (the version entry's skin bit, ShapeClassify
// IsSkinMaterial at capture) and to a candidate of the same character that is opaque (instance ID 0) and skin. Geometry only: the candidate
// triangle's winding against the ray, its distance t and the receiving triangle's own mesh scale; no shading normal, no normal map.
//   F6-1  An own skin triangle met from its back face: the ray's start lies inside the closed skin (a start behind the drawn surface at a
//         crease, the ray leaving through a neighbour's back face). That hit is ignored and the ray goes on. Contract: "the own back face met
//         FIRST"; candidates arrive in traversal order, not by distance, so the rule is applied to every own skin back face: on closed skin
//         any later back face lies behind a front face of the same skin, which either blocks (the verdict and the nearest hit are that
//         front face's) or is released by F6-2 (then that back face is the first own hit counted, the case the contract ignores).
//   F6-2  HEAD skin only (main agent ruling 12-22: the receiver AND the candidate are head skin -- skin of the legacy part class head, the
//         version entry's CHAR_VERSION_HEAD_SKIN_BIT made once at capture; body skin keeps its contact shadows, arm on torso, under the
//         breasts): an own head skin triangle nearer than k x s (s: the receiving triangle's longest edge, its surface record's scale word;
//         k = kSelfNearK), the low-poly head's own neighbours (eyelid, upper lip, nostril) at the facet scale, released. F6-1 stays on all
//         own skin: a ray that starts outside a closed mesh cannot meet its back face first, on the body as on the head.
static const float kSelfNearK = 2.0;
static const uint kSelfKeep = 0u, kSelfInside = 1u, kSelfNear = 2u;
/// Once per character query: whether the F6 rules apply to this receiver (o_on: F6-1) and F6-2's reach k x s (0: not head skin, or no record
/// scale: F6-2 off).
float SelfSkinReach(BodyRecv r, out bool o_on)
{
	const CharVersion v = CharVersionAt(r.inst, r.geom);
	o_on = g_roSegArm && BodyRecvOpaque(r) && v.skin;
	return (o_on && v.headSkin) ? kSelfNearK * CharRecordScaleAt(r.inst, r.geom, r.prim) : 0.0;
}
/// THE F6 decision for one candidate of the receiver's own character (opaque: instance ID 0): kSelfKeep (not the own skin, or neither rule),
/// kSelfInside (F6-1) or kSelfNear (F6-2).
uint SelfSkinRelease(BodyRecv r, float a_reach, uint a_inst, uint a_geom, bool a_frontFace, float a_t)
{
	const CharVersion v = CharVersionAt(a_inst, a_geom);
	if (!v.skin)
		return kSelfKeep;
	if (a_frontFace != ((r.code & kBodyOuterFront) != 0u))
		return kSelfInside;  // F6-1: any own skin
	return (v.headSkin && a_t < a_reach) ? kSelfNear : kSelfKeep;  // F6-2: head skin to head skin (a_reach is 0 unless the receiver is head skin)
}
#endif

// The character query (one per shadow ray): every candidate decided by its cell of the character table (spec-r1-r2 section 2.2).
// a_which: 0 every character, 1 the receiver's own, 2 the others (Direct Fills: the own body is tested toward the lamp, SC65).
// a_rules: kVisClosest, kVisNearRelease, kVisHairStoch, kTableCutSolid (the sun's variant without RT_ALPHA takes cut-outs as solid).
static const uint kTableCutSolid = 0x100u;
#define RL_ROW kChar
#define RL_FILTER RL_F_CHARACTER_TABLE
#define RL_SIGNATURE bool CharacterTable(BodyRecv r, float3 origin, float3 dir, float tMax, uint mask, uint a_which, uint owner, float ownerTMax, uint a_rules, float a_footprint, \
	float a_perT, out float o_tHit)
#define RL_ORIGIN origin
#define RL_DIR dir
#if RO_SURFACE_HIT
// (U2-2) The segment's arm: the segment's TMin (RayOriginTable.hlsli kRaySegTMin). (contract E2) The table-off arm: its missed pixel's row.
#	define RL_TMIN (g_roSegArm ? kRaySegTMin : RayOriginCharTMinTableOff(r.smooth))
#else
#	define RL_TMIN RayOriginCharTMin(r.smooth)  // (A2) RayOrigin.hlsli
#endif
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#include "RayLibTrace.inl"
