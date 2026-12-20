#ifndef RAYLIB_HLSLI
#define RAYLIB_HLSLI
// (S1.3 C2, specs\spec-s13.md sections 2 - 3) RayLib: the policy rows of every RT visibility ray, and the traversal they instantiate
// (RayLibTrace.inl). Pure move: each row's columns reproduce one pre-S1.3 kernel loop exactly, quirks included (spec section 9 lists them
// for later rule packages; nothing is unified here).
//
// A row is a set of column macros named <row>_<COLUMN>:
//   _TEMPLATE        the RayQuery template flags of the alpha form (the RT_ALPHA variants)
//   _NOALPHA         the template of the non-alpha variants (no candidate loop): FORCE_OPAQUE (cut-outs solid) or CULL_NON_OPAQUE
//                    (cut-outs invisible)
//   _LOOP            the candidate loop runs: 2 always, 1 in the kernel variants that test cut-outs (RT_ALPHA), 0 never (one Proceed;
//                    the template decides)
//   _EXHAUST         the decision form, which also fixes the decrement and at-zero columns:
//                      RL_EXHAUST_COMMIT        a kept cut-out commits (any-hit: ends the search); rejected candidates spend the budget; past it a candidate is solid
//                      RL_EXHAUST_BUDGET_BLOCKS any-hit; past the budget RL_EXHAUST_TEST decides; a candidate it releases still spends
//                                               (the uint budget wraps to 0xFFFFFFFF: spec section 0.8, kept)
//                      RL_EXHAUST_COMMIT_ABORT  closest hit; every tested candidate spends; past the budget commit + Abort (traversal-order
//                                               tHit, kept)
//                      RL_EXHAUST_AO_HALF_OPEN  RTAO any-hit; past the budget: abort and count half open / open (kFlagAlphaHalf / Open), or
//                                               solid
//                      RL_EXHAUST_ABORT_INCOMPLETE  RTAO closest; past the budget: abort, incomplete (the caller traces segments)
//   _BUDGET          the candidate budget (an expression; the caller's names may appear: a_budget)
//   _ALPHA(q, f)     the cut-out test of candidate q with the caller's footprint f (RayLibAlpha.hlsli or Visibility.hlsli's policies)
//   _EXHAUST_TEST(q) RL_EXHAUST_BUDGET_BLOCKS only: the past-the-budget decision
// RayLibTrace.inl generates each ray function from these columns; the kernel supplies the function's S1.2 name and signature, the ray, its
// gates and its hooks (debug records, output flags, coverage counters): no wrapper layer (it changed dxc's output, measured). Rows
// that share one S1.2 function share it: kPointRemainder, kPointWater, kHair's and kSunForward's scene rays use kPointSlot's
// (TracePointLightsCS Blocked), kFroxelSun and kFroxelLight kFroxel's; their masks, runtime flags and origins differ at the call sites.


#define RL_EXHAUST_COMMIT 1
#define RL_EXHAUST_BUDGET_BLOCKS 2
#define RL_EXHAUST_COMMIT_ABORT 3
#define RL_EXHAUST_AO_HALF_OPEN 4
#define RL_EXHAUST_ABORT_INCOMPLETE 5

#define RL_CAT2(a, b) a##b
#define RL_CAT(a, b) RL_CAT2(a, b)
#define RL_COL(c) RL_CAT(RL_ROW, c)

// (S1.3 C3) The filter form (RayLibTrace.inl with RL_FILTER): the parts of a named filter (RayLibFilters.inl) and the filters, numbered as the
// S13.3 coverage counters (tools\screfrender\s13-definitions.md).
#define RL_P_PROLOGUE 1
#define RL_P_PRE_QUERY 2
#define RL_P_AFTER_TRACE 3
#define RL_P_BODY 4
#define RL_P_EPILOGUE 5
#define RL_P_AFTER_TRACE_PLAIN 6
#define RL_P_EPILOGUE_PLAIN 7
#define RL_F_CHARACTER_ANY_HIT 0
#define RL_F_CHARACTER_NEAREST_HIT 1
#define RL_F_CHARACTER_SKIP_OWN 2
#define RL_F_OWN_BODY_SMOOTH 3
#define RL_F_VIS_NEAR_OTHERS 4
#define RL_F_BLOCKED_EXCEPT 6
#define RL_F_BLOCKED_BODY 7
#define RL_F_HAIR_CHAR_BLOCKED 8
#define RL_F_EXT_CHAR_BLOCKED 9
#define RL_F_AO_CHARACTER_VISIBILITY_SELF 10
#define RL_F_AO_CHARACTER_CLOSEST_SELF 11
#define RL_F_BODY_PROBE 12
#define RL_F_VIS_CARD_AT_PIXEL 13
#define RL_F_AO_PROBE_CHARACTER 14
#define RL_F_HAIR_PROBE 15
#define RL_F_SURFACE_KEY 16
#define RL_F_CHARACTER_CLOSEST_HIT 17
// (R1 / R2) 18 - 20 are coverage counters of other queries (TraceAOCS, TraceReflectCS).
#define RL_F_CHARACTER_TABLE 21
#define RL_F_RECEIVER 22
#define RL_F_FLAT_RECEIVER 23
#define RL_F_SURFACE 24  // (U1-2) SurfaceHitProbe (Visibility.hlsli): the receiving surface's one probe

// ---- kSunPrepass: the sun prepass's scene ray (TraceShadowsCS). Mask 0x01 (character variants) / 0xF7; the cut-out test is the sun's
// RL_AlphaBlocks directly, NOT Visibility.hlsli (an unreadable record is solid); footprint cone: + tHit x ToSun.w. ----
#define kSunPrepass_Any_TEMPLATE (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kSunPrepass_Any_NOALPHA (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE)
#define kSunPrepass_Any_LOOP 1
#define kSunPrepass_Any_EXHAUST RL_EXHAUST_COMMIT
#define kSunPrepass_Any_BUDGET kAlphaCandidateBudget
#define kSunPrepass_Any_ALPHA(q, f) RL_AlphaBlocks((q).CandidateInstanceID(), (q).CandidatePrimitiveIndex(), (q).CandidateTriangleBarycentrics(), \
	(f) + (q).CandidateTriangleRayT() * C.ToSun.w)
#define kSunPrepass_Closest_TEMPLATE (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kSunPrepass_Closest_NOALPHA (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE)
#define kSunPrepass_Closest_LOOP 1
#define kSunPrepass_Closest_EXHAUST RL_EXHAUST_COMMIT_ABORT
#define kSunPrepass_Closest_BUDGET kAlphaCandidateBudget
#define kSunPrepass_Closest_ALPHA(q, f) kSunPrepass_Any_ALPHA(q, f)

// ---- kPointSlot: the point trace's scene / plain character ray (TracePointLightsCS Blocked). Also the scene ray of kPointRemainder
// (the same SlotRay), kPointWater (TraceFromWater), kHair and kSunForward (TraceHairCS: the point Blocked with the scene mask). Dynamic
// flags kBeamCull for beam-like sources (call site); cut-outs by Visibility.hlsli (VisCutBlocks over the point RL_AlphaBlocks, past the
// budget VisBudgetBlocks); constant footprint; no-alpha: cut-outs culled. ----
#define kPointSlot_TEMPLATE (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kPointSlot_NOALPHA (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_CULL_NON_OPAQUE)
#define kPointSlot_LOOP 1
#define kPointSlot_EXHAUST RL_EXHAUST_BUDGET_BLOCKS
#define kPointSlot_BUDGET kAlphaCandidateBudget
#define kPointSlot_ALPHA(q, f) VisCutBlocks((q).CandidateInstanceID(), (q).CandidatePrimitiveIndex(), (q).CandidateTriangleBarycentrics(), (f), RL_DIR)
#define kPointSlot_EXHAUST_TEST(q) VisBudgetBlocks((q).CandidateInstanceID(), (q).CandidatePrimitiveIndex(), (q).CandidateTriangleBarycentrics(), RL_DIR)
// (R7, spec-r6-r8 3.1) Toward a point light: under the new cut-out rule the footprint at a candidate is the cone from the receiver's pixel to the
// light sample, footprint x (1 - t / tMax) (ray cones, Akenine-Moller et al., RTG ch. 20). Rows toward the sun, and AO / reflection rays: the row's own.
#define kPointSlot_R7CONE 1

// ---- kAO: RTAO (TraceAOCS). Any-hit Visibility (budget 8; past it half open / open / solid) and the long-ray closest form
// ClosestBlocker (budget 16; past it incomplete); RL_AlphaBlocks with no texel floor; constant footprint; no-alpha: cut-outs culled. ----
#define kAO_Any_TEMPLATE (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kAO_Any_NOALPHA (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_CULL_NON_OPAQUE)
#define kAO_Any_LOOP 1
#define kAO_Any_EXHAUST RL_EXHAUST_AO_HALF_OPEN
#define kAO_Any_BUDGET kAlphaCandidateBudget
#define kAO_Any_ALPHA(q, f) RL_AlphaBlocks((q).CandidateInstanceID(), (q).CandidatePrimitiveIndex(), (q).CandidateTriangleBarycentrics(), (f))
#define kAO_Closest_TEMPLATE (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kAO_Closest_NOALPHA (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_CULL_NON_OPAQUE)
#define kAO_Closest_LOOP 1
#define kAO_Closest_EXHAUST RL_EXHAUST_ABORT_INCOMPLETE
#define kAO_Closest_BUDGET kAlphaCandidateBudget * 2u
#define kAO_Closest_ALPHA(q, f) kAO_Any_ALPHA(q, f)

// ---- kFroxelSun / kFroxelLight: RT fog (TraceFogCS Blocked; the sun ray with mask 0xF7, characters included as plain occluders; the
// light ray with mask 0x01 and kBeamCull: call sites). Budget 8; past it solid; RL_AlphaBlocks with the 64-texel floor; constant
// footprint; no-alpha: cut-outs solid. ----
#define kFroxel_TEMPLATE (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kFroxel_NOALPHA (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE)
#define kFroxel_LOOP 1
#define kFroxel_EXHAUST RL_EXHAUST_COMMIT
#define kFroxel_BUDGET kAlphaCandidateBudget
#define kFroxel_ALPHA(q, f) RL_AlphaBlocks((q).CandidateInstanceID(), (q).CandidatePrimitiveIndex(), (q).CandidateTriangleBarycentrics(), (f))

// ---- kReflectSun: the reflection hit's sun ray (TraceReflectCS, RT_MATERIAL). Plain form: cut-outs solid (no loop); the alpha form
// (Shading Matches Screen: Foliage): budget min(the primary's, 8), past it solid; RL_AlphaBlocks with no texel floor; footprint cone
// + tHit x 0.002. kReflectLamp: the strongest lamp's ray, cut-outs solid, never a loop. ----
#define kReflectSun_Plain_TEMPLATE (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kReflectSun_Plain_NOALPHA kReflectSun_Plain_TEMPLATE
#define kReflectSun_Plain_LOOP 0
#define kReflectSun_Alpha_TEMPLATE (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kReflectSun_Alpha_NOALPHA kReflectSun_Plain_TEMPLATE
#define kReflectSun_Alpha_LOOP 1
#define kReflectSun_Alpha_EXHAUST RL_EXHAUST_COMMIT
#define kReflectSun_Alpha_BUDGET min(a_budget, kAlphaCandidateBudget)
#define kReflectSun_Alpha_ALPHA(q, f) RL_AlphaBlocks((q).CandidateInstanceID(), (q).CandidatePrimitiveIndex(), (q).CandidateTriangleBarycentrics(), \
	(f) + (q).CandidateTriangleRayT() * 0.002)
#define kReflectLamp_TEMPLATE (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kReflectLamp_NOALPHA kReflectLamp_TEMPLATE
#define kReflectLamp_LOOP 0

// ---- kReflectPrimary: the reflection ray (TraceReflectCS ClosestHit). Closest hit; budget min(the setting, 8) (0 = cut-outs solid), past it
// the candidate commits and the search goes on (no Abort); RL_AlphaBlocks with no texel floor; footprint cone + tHit x 0.002; no-alpha:
// cut-outs culled. ----
#define kReflectPrimary_TEMPLATE (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kReflectPrimary_NOALPHA (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_CULL_NON_OPAQUE)
#define kReflectPrimary_LOOP 1
#define kReflectPrimary_EXHAUST RL_EXHAUST_COMMIT
#define kReflectPrimary_BUDGET min(a_budget, kAlphaCandidateBudget)
#define kReflectPrimary_ALPHA(q, f) kReflectSun_Alpha_ALPHA(q, f)

// ---- (S1.3 C3) kChar: the character loops (filter form). Every candidate comes back (FORCE_NON_OPAQUE); the named filter (RayLibFilters.inl)
// decides each one: owner, carrier, own-body, hair and cut-out rules verbatim, its own budget. ----
#define kChar_TEMPLATE (RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kChar_NOALPHA kChar_TEMPLATE
#define kChar_LOOP 2

// ---- (S1.3 C3) The sun's character rays (filter form): kSunChar_Any (CharacterAnyHit: any hit; without RT_ALPHA cut-outs solid),
// kSunChar_Nearest (CharacterNearestHit: closest hit; without RT_ALPHA solid, drained), kSunChar_Closest (CharacterClosestHit, the coverage
// view: closest, cut-outs solid, drained). ----
#define kSunChar_Any_TEMPLATE (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kSunChar_Any_NOALPHA (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE)
#define kSunChar_Any_LOOP 1
#define kSunChar_Nearest_TEMPLATE (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES)
#define kSunChar_Nearest_NOALPHA (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE)
#define kSunChar_Nearest_LOOP 1
#define kSunChar_Closest_TEMPLATE (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE)
#define kSunChar_Closest_NOALPHA (RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE)
#define kSunChar_Closest_LOOP 0

// ---- (S1.3 C4) Probe rows (decision 2: the same core, their own entries). kSunSurfaceProbe (TraceShadowsCS SurfaceProbe: any hit, cut-outs
// solid) and kPointSurfaceProbe (TracePointLightsCS SurfaceProbe: any hit, cut-outs solid with RT_ALPHA, culled without); one Proceed each.
// The character probes (BodyProbe, VisCardAtPixel, ProbeCharacter, HairProbe, SurfaceKey) are kChar with their filters. ----
#define kSunSurfaceProbe_TEMPLATE (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE)
#define kSunSurfaceProbe_NOALPHA kSunSurfaceProbe_TEMPLATE
#define kSunSurfaceProbe_LOOP 0
#if defined(RT_ALPHA)
#	define kPointSurfaceProbe_NOALPHA (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE)
#else
#	define kPointSurfaceProbe_NOALPHA (RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_CULL_NON_OPAQUE)
#endif
#define kPointSurfaceProbe_TEMPLATE kPointSurfaceProbe_NOALPHA
#define kPointSurfaceProbe_LOOP 0
#endif
