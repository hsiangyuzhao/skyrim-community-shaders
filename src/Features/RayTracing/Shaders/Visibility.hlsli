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
// scene's character surface records and table, Backend kDynPointCharSurf / kDynPointCharTable); with RT_ALPHA: bool AlphaBlocks(id, primitive,
// bary, footprint) and kAlphaCandidateBudget, (53af / 53al) bool AlphaCoverage(id, primitive, bary, footprint, noFloor, out alpha, out flags);
// the DBG_CAND hook (an empty macro outside the debug variants); optionally VIS_DBG_SMOOTH(...)
// (the probe's record of the smooth start).

#ifndef VIS_DBG_SMOOTH
#	define VIS_DBG_SMOOTH(lift, hitP, n0, n1, n2, bary, ns)
#endif
#ifndef VIS_RULE_OWNTRI_INSIDE
#	define VIS_RULE_OWNTRI_INSIDE 2u  // the debug variants name it (DebugTools kRuleOwnTriInside); the normal variants never read it
#endif

static const uint kVisCharacterMasks = 0x06u;      // the player | the other actors (Backend kCharacterMask | kNpcMask)
static const float kBodyProbe = 4.0;               // the receiver probe reaches this far to either side of the pixel (TraceAOCS kSelfProbe)
static const uint kBodyKeyUnknown = 0xFFFFFFFFu;
static const uint kBodyFrontKnown = 0x40000000u;   // receiver code bits above the 24-bit key: the outer side's front-face value is known
static const uint kBodyOuterFront = 0x80000000u;   //   ... and is true
static const float kBodySmoothEps = 0.02;          // (53v) the smooth start's lift along Ns (units)
static const float kBodyOnTolBase = 0.75;          // (53v) item 6: the receiver probe's hit within this + kBodyOnTolPerUnit x distance of the pixel,
static const float kBodyOnTolPerUnit = 0.002;      //   at most kBodyOnTolMax (a body 2 units from a wall never qualifies its wall pixels)
static const float kBodyOnTolMax = 1.75;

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
//                     hit nearer than kVisNearReleaseT whose smooth normal lies within acos(kVisNearReleaseCos) of the receiver's (the same
//                     sheet of skin) is not a candidate. The coarse character mesh's neighbouring facets rise above the smooth surface where
//                     Hanika's lift does not reach (concave regions: no lift by construction) and block grazing rays a fraction of a unit
//                     from the start (the notched terminator); in the smooth limit the same sheet cannot shadow a sample above its tangent
//                     plane that close. Folds (the blocker facing back toward the receiver) and casters from kVisNearReleaseT on still block.
//                     No published precedent for this exact test (Cycles / Hanika handle the convex case only); thresholds measured.
static const uint kVisNearRelease = 64u;
// Values: tools/bodyrender "ai" on the user's head and body, 4 views x 9 lights (specs/spec-batch53ai.md). kVisNearReleaseT: the largest
// distance that leaves the own shadows from 1.5 u on (nose, chin, breasts) unchanged in every case (1.5 already lets some through: 16 of 36 cases, up to +0.007);
// the facet re-hits (2-ring blockers) lie at t p50 0.3 - 1.0, p90 0.6 - 2.0 (t / the pixel triangle's longest edge p90 1.6).
// kVisNearReleaseCos: the folds (under the breasts, the armpit, the jaw over the neck) meet skin whose smooth normal is turned away
// (Ns . Ns_blocker p50 -0.4 .. 0.0, p90 0.3 - 0.55), the facet re-hits face the same way (p50 0.6 - 0.99); without this test the near
// rule let the jaw-over-neck contact through (mean visibility 0.02 -> 0.81 under a side light).
static const float kVisNearReleaseT = 1.0;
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
static const uint kVisBbSceneRef = 2u;  // RT_POLICY_SCENE_OFFSET: the scene ray (only) starts at the Waechter-Binder offset scale
static const uint kVisBbSheet = 4u;     // (S0.4 round 6) rules bit 9: hairTwin=sheet (a second hit on the same shape within kVisSheetT); bit 7 = copy
static const float kVisSceneRefPerUnit = 256.0 / 8388608.0;  // 256 ULPs of the position's magnitude (2^-23 per unit), no grazing term
#endif
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
// (54e) S0.4 policy switch "Hair Density Counted Once" (R100): the twin part of 53bb's "Each Layer Counted Once" (dbab02fae / a5f1d1d5e), ported
// alone (53bb's BackSheet / Prefilter / Local / Match are not). The rules word's bit 7: g_visBb = (g_visAy >> 7) & 1 (53bb's layout: bit 7 =
// kVisBbTwin; set only by the Backend under FrameInput::hairTwinPolicy, never by the plugin's RulesWord, so 0 = 53az exactly):
//   kVisBbTwin  (a) a hair record flagged kAlphaFlagShadowTwin -- the dropped copy of a coincident hair shape pair (Backend::DetectHairTwins: same
//               owner, vertex / triangle / bone counts, bone matrices, sampled rest positions; KS Hairdos ship every style twice, Feather.nif blended
//               + tested > 40 and FeatherHl.nif tested > 200, the multi-pass hair of ATI Ruby / NVIDIA Nalu, 2004 - 2005: one physical layer drawn
//               twice) is not a candidate of shadow rays (the camera probes keep it); (b) a second hit on the same shape (instance + geometry)
//               within kVisSheetT of the previous one on the same ray is the card's coincident back sheet (double-sided by a duplicated, flipped
//               copy) and is not counted again.
// kVisSheetT (53bb): probe 20261208-213509 measured the front / back sheets of one card 0.01 u apart; a ray crossing the card at 10 deg from its
// plane meets the second sheet 0.01 / sin(10 deg) = 0.058 u later, so 0.06 u takes every crossing steeper than about 10 deg. Distinct cards of one
// hairstyle lie 0.1 - 0.5 u apart. Fails where: a ray grazes a card within ~10 deg of its plane (the back sheet still counts); two real cards of
// the same shape crossed within 0.06 u of each other (one layer lost).
static const uint kVisBbTwin = 1u;
static const uint kAlphaFlagShadowTwin = 8u;  // Backend kAlphaFlagShadowTwin
static const float kVisSheetT = 0.06;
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
//                     the facet scale (kVisNearReleaseT) -- any opaque crossing blocks, there is no facing-weighted discount (53r / 53t, which let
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
	                  ((g_visBb & kVisBbSheet) != 0u && io_s.inst == a_inst && io_s.geom == a_geom && abs(a_t - io_s.t) <= kVisSheetT);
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
	if (!AlphaCoverage(a_id, a_prim, a_bary, 1.0e6, true, alpha, aflags))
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
	if (!AlphaCoverage(a_id, a_prim, a_bary, a_footprint, false, alpha, flags))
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
	const bool solidTest = AlphaBlocks(a_id, a_prim, a_bary, a_footprint);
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
	if (!AlphaCoverage(a_id, a_prim, a_bary, a_footprint, true, alpha, flags))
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
		const bool solidTest = AlphaBlocks(a_id, a_prim, a_bary, a_footprint);
		return g_alphaUnread ? VisUnreadableBlocks(a_id, a_prim, a_dir) : solidTest;  // (53az) the includer's AlphaBlocks flags an unreadable record
	}
	float alpha;
	uint flags;
	if (!AlphaCoverage(a_id, a_prim, a_bary, a_footprint, false, alpha, flags))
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

// (53v) An octahedral snorm16 x 2 normal (SkinCharactersCS OctEncode).
float3 OctDecode(uint p)
{
	const float2 e = float2(asint(uint2(p << 16u, p)) >> 16) * (1.0 / 32767.0);
	float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
	const float t = max(-n.z, 0.0);
	n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
	return normalize(n);
}

// (53v) Own Body: Smooth-Surface Ray Start: a character triangle's surface record (table t13 -> records t12 in the point trace, 32 bytes each)
// -> the shading point lifted onto the smooth surface (Hanika 2021: P' = P_hit - sum_i b_i min(0, dot(P_hit - p_i, n_i)) n_i, with
// dot(P_hit - p_i, n_i) = sum_j b_j e_ij) and the interpolated normal Ns. False: no record, or a normal facing away from the side the probe met.
bool SmoothStartAt(uint a_inst, uint a_geom, uint a_prim, float2 a_bary, float3 a_hitP, float3 a_probeDir, out float3 o_origin, out float3 o_ns)
{
	o_origin = 0.0;
	o_ns = 0.0;
	const uint2 head = CharSurfaceTable.Load2(0u);
	if (a_inst < head.x || a_inst - head.x >= head.y)
		return false;
	const uint2 entry = CharSurfaceTable.Load2((1u + a_inst - head.x) * 8u);
	if (entry.x == 0xFFFFFFFFu || a_geom >= entry.y)
		return false;
	const uint2 member = CharSurfaceTable.Load2((entry.x + a_geom) * 8u);
	if (a_prim >= member.y)
		return false;
	const uint base = (member.x + a_prim) * 32u;
	const uint3 np = CharSurface.Load3(base);
	const uint3 ep = CharSurface.Load3(base + 16u);
	const float3 n0 = OctDecode(np.x), n1 = OctDecode(np.y), n2 = OctDecode(np.z);
	const float2 e0 = f16tof32(uint2(ep.x, ep.x >> 16u)), e1 = f16tof32(uint2(ep.y, ep.y >> 16u)), e2 = f16tof32(uint2(ep.z, ep.z >> 16u));
	const float b1 = a_bary.x, b2 = a_bary.y, b0 = 1.0 - b1 - b2;
	const float d0 = b1 * e0.x + b2 * e0.y, d1 = b0 * e1.x + b2 * e1.y, d2 = b0 * e2.x + b1 * e2.y;
	const float3 lifted = a_hitP - (b0 * min(d0, 0.0) * n0 + b1 * min(d1, 0.0) * n1 + b2 * min(d2, 0.0) * n2);
	float3 ns = b0 * n0 + b1 * n1 + b2 * n2;
	const float len = length(ns);
	if (!(len > 1e-4) || !all(isfinite(lifted)))
		return false;
	ns /= len;
	VIS_DBG_SMOOTH(length(lifted - a_hitP), a_hitP, n0, n1, n2, float3(b0, b1, b2), ns);
	if (dot(ns, -a_probeDir) < -0.25)
		return false;  // the met side is the outer one: a normal well behind it is an inverted mesh normal
	o_ns = ns;
	o_origin = lifted + ns * kBodySmoothEps;
	return true;
}

// (53ai) The interpolated vertex normal of a character triangle at a hit (the same surface record as SmoothStartAt). False: no record.
bool VisSmoothNormalAt(uint a_inst, uint a_geom, uint a_prim, float2 a_bary, out float3 o_ns)
{
	o_ns = 0.0;
	const uint2 head = CharSurfaceTable.Load2(0u);
	if (a_inst < head.x || a_inst - head.x >= head.y)
		return false;
	const uint2 entry = CharSurfaceTable.Load2((1u + a_inst - head.x) * 8u);
	if (entry.x == 0xFFFFFFFFu || a_geom >= entry.y)
		return false;
	const uint2 member = CharSurfaceTable.Load2((entry.x + a_geom) * 8u);
	if (a_prim >= member.y)
		return false;
	const uint3 np = CharSurface.Load3((member.x + a_prim) * 32u);
	const float3 ns = (1.0 - a_bary.x - a_bary.y) * OctDecode(np.x) + a_bary.x * OctDecode(np.y) + a_bary.y * OctDecode(np.z);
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
bool BodyProbe(float3 origin, float3 dir, bool a_alphaKey, float a_tol, bool a_smooth, inout BodyRecv io_r)
{
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	// (53ay) kVisAyProbeWindow: only the window the hit must lie in (a nearer part cannot be the closest hit and fail the test below).
	const bool window = (g_visAy & kVisAyProbeWindow) != 0u && a_tol > 0.0;
	ray.TMin = window ? max(kBodyProbe - a_tol, 0.0) : 0.0;
	ray.TMax = window ? kBodyProbe + a_tol : 2.0 * kBodyProbe;
	uint alphaKey = 0u;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, kVisCharacterMasks, ray);
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		if (q.CandidateInstanceID() == 0u) {
			DBG_CAND(q, kVerdictAccepted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
		} else if (a_alphaKey && alphaKey == 0u && (a_tol <= 0.0 || abs(q.CandidateTriangleRayT() - kBodyProbe) <= a_tol)) {
			DBG_CAND(q, kVerdictNoted, kRuleNone);
			alphaKey = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		} else {
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);
		}
	}
	const bool opaque = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT && (a_tol <= 0.0 || abs(q.CommittedRayT() - kBodyProbe) <= a_tol);
	if (!opaque) {
		if (alphaKey == 0u)
			return false;
		io_r.code = alphaKey;
		io_r.smooth = 0u;
		io_r.behind = 0.0;
		return true;
	}
	io_r.code = (q.CommittedInstanceContributionToHitGroupIndex() & 0xFFFFFFu) | kBodyFrontKnown | (q.CommittedTriangleFrontFace() ? kBodyOuterFront : 0u);
	io_r.behind = q.CommittedRayT() - kBodyProbe;  // (53af)
	io_r.inst = q.CommittedInstanceIndex();
	io_r.geom = q.CommittedGeometryIndex();
	io_r.prim = q.CommittedPrimitiveIndex();
	io_r.smooth = 0u;
	[branch] if (a_smooth)
	{
		io_r.smooth = SmoothStartAt(io_r.inst, io_r.geom, io_r.prim, q.CommittedTriangleBarycentrics(), origin + dir * q.CommittedRayT(), dir, io_r.origin, io_r.ns) ? 1u : 0u;
		// (53ay) kVisAySelfId: no smooth record -- a flat start on the probe hit (the depth normal, turned to the side the probe met).
		[branch] if (io_r.smooth == 0u && (g_visAy & kVisAySelfId) != 0u)
		{
			const float3 nf = dot(g_visFlatN, dir) > 0.0 ? -g_visFlatN : g_visFlatN;
			io_r.ns = nf;
			io_r.origin = origin + dir * q.CommittedRayT() + nf * kBodySmoothEps;
			io_r.smooth = 2u;
		}
	}
	return true;
}

// (53ay) kVisAyThisFrame: does the pixel show a drawn character cut-out (a hair card, lace) this frame -- a candidate within a_tol of the pixel along
// the view ray that passes its raster alpha test (the picture draws it there)? Such a pixel is a card over the skin, never a body receiver (its
// probe would find the scalp beneath it and hand it the scalp's start). Without RT_ALPHA no cut-out is in the scene: false.
bool VisCardAtPixel(float3 P, float3 V, float a_tol, float a_footprint)
{
#if defined(RT_ALPHA)
	RayDesc ray;
	ray.Origin = P + V * a_tol;
	ray.Direction = -V;
	ray.TMin = 0.0;
	ray.TMax = 2.0 * a_tol;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, kVisCharacterMasks, ray);
	bool card = false;
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		const uint id = q.CandidateInstanceID();
		if (id == 0u)
			continue;
		float alpha;
		uint aflags;
		bool drawn = true;
		[branch] if (AlphaCoverage(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), a_footprint, false, alpha, aflags))
		{
			const float raster = float((aflags >> 8u) & 0xFFu) * (1.0 / 255.0);
			drawn = (aflags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
		}
		if (drawn) {
			card = true;
			q.Abort();
		}
	}
	return card;
#else
	return false;
#endif
}

// (53r) The receiver (code 0 = none); (53t) as a receiver code (BodyProbe). a_alphaKey: (53t item 4) a third probe along the view ray accepts an
// alpha-tested character (hair cards) for the key alone. (53v) a_onBody (item 6): every probe's hit within the pixel's tolerance; a_smooth:
// the hit's smooth start (kBody2Smooth).
BodyRecv BodyKeyAt(float3 P, float3 V, float3 N, float dist, bool a_alphaKey, bool a_onBody, bool a_smooth, inout uint rays)
{
	g_visFlatN = N;  // (53ay) kVisAySelfId
	BodyRecv r = BodyRecvUnknown();
	r.code = 0u;
	const float tol = a_onBody ? min(kBodyOnTolBase + kBodyOnTolPerUnit * dist, kBodyOnTolMax) : 0.0;
	rays += 1u;
	if (BodyProbe(P + V * kBodyProbe, -V, false, tol, a_smooth, r))
		return r;
	rays += 1u;
	if (BodyProbe(P + N * kBodyProbe, -N, false, tol, a_smooth, r) || !a_alphaKey)
		return r;
	rays += 1u;
	BodyProbe(P + V * kBodyProbe, -V, true, tol, a_smooth, r);
	return r;
}

// (53v) Own Body: Smooth-Surface Ray Start: the receiver's own triangles from the smooth start r.origin toward the same sample (dir, tMax).
// a_side (53t item 1): an outer side blocks (true, o_tHit), inner sides with no outer side on the ray go to o_selfT (the caller's rule for them);
// item 1 off: every hit goes to o_selfT. owner / ownerTMax: a light the receiver carries (its hand and arm within the carrier clearance do not
// block). (53ac) a_rules: kVisOwnTriSide / kVisHairCaster / kVisClosest (0 = 53aa exactly); a_footprint + t x a_footprintPerT: the alpha mip
// of the own cut-out parts (kVisHairCaster).
bool OwnBodySmooth(BodyRecv r, float3 dir, float tMax, uint mask, bool a_side, uint owner, float ownerTMax, uint a_rules, float a_footprint,
	float a_footprintPerT, out float o_tHit, out float o_selfT)
{
	o_selfT = -1.0;
	const uint receiver = r.code & 0xFFFFFFu;
	const bool side = a_side && (r.code & kBodyFrontKnown) != 0u;
	const bool outerFront = (r.code & kBodyOuterFront) != 0u;
	const bool ownTriSide = (a_rules & kVisOwnTriSide) != 0u && side;
	const bool closest = (a_rules & kVisClosest) != 0u;
	const bool nearRelease = (a_rules & kVisNearRelease) != 0u && dot(r.ns, dir) > 0.0;  // (53ai)
	// (53ay) kVisAyHorizon: a sample below the smooth tangent plane is blocked by the smooth body itself (no ray); kVisAyExit: exits past the facet
	// scale block (no o_selfT discount).
	const bool horizon = (g_visAy & kVisAyHorizon) != 0u;
	const bool exitRule = (g_visAy & kVisAyExit) != 0u;
	[branch] if (horizon && dot(r.ns, dir) < 0.0)
	{
		o_tHit = 0.0;
		return true;
	}
#if defined(RT_ALPHA)
	const bool hairCaster = (a_rules & kVisHairCaster) != 0u;
	const bool hairOnly = (a_rules & kVisHairOnly) != 0u;                       // (53af) B.
	const bool hairStoch = (a_rules & kVisHairStoch) != 0u;                     // (53af) C.
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#endif
	float backMin = 1e30;
	RayDesc ray;
	ray.Origin = r.origin;
	ray.Direction = dir;
	ray.TMin = 0.0;
	ray.TMax = tMax;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, mask, ray);
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		const uint id = q.CandidateInstanceID();
		if (q.CandidateInstanceContributionToHitGroupIndex() != receiver) {
			DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
			continue;
		}
		if (id != 0u) {
#if defined(RT_ALPHA)
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
			if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT())) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (54e) a hair layer already counted
				continue;
			}
#endif
			// (53al) Own Clothing Cut-outs: Average Coverage: the receiver's non-hair cut-outs (fishnet, lace, sheer fabric) are casters of this
			// ray from the smooth start at their prefiltered coverage (VisClothBlocks): a net lying on the skin darkens all of it by its thread
			// coverage instead of only where a ray happens to reach it past the character TMin (the blotches). The callers leave these parts to
			// this ray (no second test). Footprint: the pixel's (the sun: g_visPixelFootprint) plus the light cone's growth.
			[branch] if (g_visClothCov && !VisIsHair(id))
			{
				const float tc = q.CandidateTriangleRayT();
				if (owner != 0u && receiver == owner && tc >= ownerTMax) {
					DBG_CAND(q, kVerdictRejected, kRuleCarrier);
					continue;
				}
				const float fp = (g_visPixelFootprint > 0.0 ? g_visPixelFootprint : a_footprint) + tc * (a_footprintPerT + g_visConePerT);
				if (budget == 0u ? VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir) : VisClothBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), fp, dir)) {
					DBG_CAND(q, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
					q.CommitNonOpaqueTriangleHit();
					if (!closest)
						q.Abort();
				} else {
					DBG_CAND(q, kVerdictRejected, kRuleAlpha);
					budget -= 1u;
				}
				continue;
			}
			// (53ac) Own hair / cut-outs as ordinary casters: from the smooth start, TMin 0, the alpha test at the footprint mip, committed.
			// (53af) B.: hair class only (other own cut-outs: as 53aa, not candidates of this ray).
			[branch] if (hairCaster)
			{
				if (hairOnly && !VisIsHair(id)) {
					DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
					continue;
				}
				const float tc = q.CandidateTriangleRayT();
				if (owner != 0u && receiver == owner && tc >= ownerTMax) {
					DBG_CAND(q, kVerdictRejected, kRuleCarrier);
					continue;
				}
				if (budget == 0u ? VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir) : VisOwnCutBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), a_footprint + tc * a_footprintPerT, dir, hairStoch)) {
					DBG_CAND(q, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
					q.CommitNonOpaqueTriangleHit();
					if (!closest)
						q.Abort();
				} else {
					DBG_CAND(q, kVerdictRejected, kRuleAlpha);
					budget -= 1u;
				}
				continue;
			}
#endif
			DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
			continue;
		}
		const float t = q.CandidateTriangleRayT();
		if (owner != 0u && receiver == owner && t >= ownerTMax) {
			DBG_CAND(q, kVerdictRejected, kRuleCarrier);
			continue;
		}
		const bool front = q.CandidateTriangleFrontFace();
		if (q.CandidateInstanceIndex() == r.inst && q.CandidateGeometryIndex() == r.geom && q.CandidatePrimitiveIndex() == r.prim) {
			// The receiving triangle. 53v: always skipped (the smooth surface lies above it). (53ac) kVisOwnTriSide: met from its outer side the
			// ray goes below its plane (Ng . dir < 0): it blocks as any outer side does; met from inside (the start lay under the plane, the light
			// above it): skipped -- Cycles' r_skip_self (the own triangle is skipped only when Ng . L > 0).
			if (horizon || !ownTriSide || front != outerFront) {  // (53ay) horizon: always skipped (self by id; Ns decides the terminator)
				DBG_CAND(q, kVerdictRejected, ownTriSide ? VIS_RULE_OWNTRI_INSIDE : kRulePrimitive);
				continue;
			}
		}
		// (53ai) kVisNearRelease: a hit nearer than kVisNearReleaseT on the same sheet of the surface (its smooth normal within
		// acos(kVisNearReleaseCos) of the receiver's: a neighbouring facet or a coincident seam), the smooth surface facing the sample.
		// A fold (the blocker facing the receiver: under the breasts, the jaw over the neck) keeps blocking.
		[branch] if (nearRelease && t < kVisNearReleaseT)
		{
			float3 nh;
			if (VisSmoothNormalAt(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), nh) &&
				dot(nh, r.ns) > kVisNearReleaseCos) {
				DBG_CAND(q, kVerdictRejected, VIS_RULE_NEAR);
				continue;
			}
		}
		// (53ay) kVisAyExit: an entry (or a hit whose side is unknown) blocks; an exit blocks past the facet scale, inside it it is the own sheet.
		[branch] if (exitRule)
		{
			if (!side || front == outerFront || t >= kVisNearReleaseT) {
				DBG_CAND(q, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
				q.CommitNonOpaqueTriangleHit();
				if (!closest)
					q.Abort();
			} else {
				DBG_CAND(q, kVerdictRejected, kRuleInside);
			}
			continue;
		}
		if (!side) {
			DBG_CAND(q, kVerdictNoted, kRuleFacing);
			o_selfT = o_selfT < 0.0 ? t : min(o_selfT, t);
			continue;
		}
		if (front == outerFront) {
			DBG_CAND(q, closest ? kVerdictAccepted : kVerdictCommitted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
			if (!closest)
				q.Abort();
		} else {
			DBG_CAND(q, kVerdictNoted, kRuleInside);
			backMin = min(backMin, t);
		}
	}
	o_tHit = q.CommittedRayT();
	const bool blocked = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	if (!blocked && backMin < 1e30)
		o_selfT = backMin;
	return blocked;
}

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
static const float kVisNearEps = 0.05;
bool VisNearOthers(float3 a_origin, float3 a_dir, float a_tMax, uint a_mask, uint a_ownKey, uint a_owner, float a_ownerTMax, float a_footprint, float a_perT,
	bool a_cutoutsBlock, out float o_tHit)
{
	RayDesc ray;
	ray.Origin = a_origin;
	ray.Direction = a_dir;
	ray.TMin = 0.0;
	ray.TMax = a_tMax;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, a_mask, ray);
#if defined(RT_ALPHA)
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
#endif
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		const float t = q.CandidateTriangleRayT();
		if (a_ownKey != 0u && key == a_ownKey) {
#if defined(RT_POLICY_RECORD3)  // (S0.4 round 7, replay-only) not a TMin release: own instances are not candidates of this query by design
			DBG_CAND(q, kVerdictRejected, kRuleNotOwn);
#else
			DBG_CAND(q, kVerdictRejected, kRuleTMin);  // the receiver's own instances keep the character ray's TMin
#endif
			continue;
		}
		if (a_owner != 0u && key == a_owner && t >= a_ownerTMax) {
			DBG_CAND(q, kVerdictRejected, kRuleCarrier);
			continue;
		}
		const uint id = q.CandidateInstanceID();
		bool blocks;
		if (id == 0u) {
			float3 ns;
			blocks = VisSmoothNormalAt(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), ns) &&
			         dot(ns, a_dir) < 0.0;
			if (!blocks) {
				DBG_CAND(q, kVerdictRejected, kRuleInside);  // leaving the other actor (or no surface record)
			}
		} else {
#if defined(RT_ALPHA)
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
			if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), t)) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);  // (54e) a hair layer already counted
				continue;
			}
#endif
			blocks = budget == 0u ? VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), a_dir) : VisCutBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), a_footprint + t * a_perT, a_dir);
			if (!blocks) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
				budget -= 1u;
			}
#else
			blocks = a_cutoutsBlock;
			if (!blocks) {
				DBG_CAND(q, kVerdictRejected, kRuleAlpha);
			}
#endif
		}
		if (blocks) {
			DBG_CAND(q, kVerdictCommitted, kRuleNone);
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
		}
	}
	o_tHit = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}
