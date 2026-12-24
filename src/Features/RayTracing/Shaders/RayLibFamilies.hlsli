#ifndef RAY_LIB_FAMILIES_HLSLI
#define RAY_LIB_FAMILIES_HLSLI
// (R6 / R7 / R8, specs\spec-r6-r8.md 0.2) The rule stage D2 families: where their switches and data reach the kernels, and the functions they share.
//
// Where the families' bits and data are:
//  - the family HEADER record in the point source buffer (root SRV, 64-byte records; bound in the point, hair and fog root signatures), after the
//    window-beam opening records (Backend.h kPointHeaderRecord; the spec's "record 64" is unused):
//      Info.x = family bits (kFam*); Info.y, z, w free (0). Always allocated and written (zeros = no family): a missing header cannot be read.
//  - alpha records carry their own rule (spec-r3-r5 1.2 bit 7 = R7's world cut-out rule, bits 24 - 31 its texel density);
//  - the fog uses its flag word.
// A kernel includes this file after its PLSource declaration and its `Sources` buffer.

static const uint kFamHeaderRecord = 195u;   // Backend kPointHeaderRecord
// (R6) Under kFamLightSelection the wall-test area holds the GROUP-ONLY sources (Backend kPointGroupRecord): valid lights past the table, full
// PLSource records (keep byte = presence). They never take a slot; they join the ratio group (p C) and its CDF pick. Count: the header's
// PosRadius.x (uint bits).
static const uint kFamGroupRecord = 65u;     // Backend kPointGroupRecord
static const uint kFamGroupRecords = 64u;    // Backend kPointGroupRecords

// Family bits (Info.x of the header). Each family runs alone; a bit is set only while its switch is on AND its producer runs this frame.
static const uint kFamLightSelection = 1u;   // R6 (2): the point trace runs its PL_R6 variant
static const uint kFamFoliageFur = 2u;       // R7 (3.1 - 3.3)
// 4u (bit 2): free
static const uint kFamFogThisFrame = 8u;     // R8 (4.2)
static const uint kFamWaterThisFrame = 16u;  // R8 (4.3)
static const uint kFamSplitRemainder = 32u;  // speculative (2.5)
static const uint kFamExtraNoCrowd = 64u;    // R6 A/B (D9-55): extra ranks past K without the crowding test
// (fix54m) The point kernel's copy of RayOrigin.hlsli's switches: g_roFix = (bits >> kFamRoFixShift) & (kRoFixSmooth | kRoFixSoftTerm). Bits 12, 13 and
// 16 - 19 (older recordings carry them): not read.
static const uint kFamRoFixShift = 12u;
static const uint kFamRoSmooth = 1u << 14u;  // (F4) "Smooth Start on World Surfaces"
static const uint kFamSoftTerm = 1u << 15u;  // (54n D1) "Soft Terminator on Characters (Chiang 2019)" (g_roFix kRoFixSoftTerm)
static const uint kFamSkinReliefShift = 20u;  // (contract T) bits 20 - 27: "Skin: Shallow Relief Tolerance" in thousandths of a unit (SurfaceHit.hlsli g_skinRelief); bits 16 - 19 (older recordings carry them): not read
static const uint kFamShadingWeights = 128u; // R6 fix (54m): group weights = the shading term N.L x attenuation (Heitz 2018), not the ranking value
static const uint kFamFadeFloor = 256u;      // R6 fix (54m): the shared estimate fades to lit toward the floor instead of a hard cut
static const uint kFamStableShared = 512u;   // R6 fix (54m): PLRem.z = the pixel's group weight (log2), for the S / U filter of PointRemainderCS
static const uint kFamNoShared = 1024u;      // R6 A/B (54m): Shared Estimate off: no remainder sample, every planned slot has w = 1
// (54m) PLRem.z under kFamStableShared: the pixel's group weight sum g as (log2(g) + bias) / range (PointRemainderCS: the same constants).
static const float kRemWeightLog2Bias = 24.0;
static const float kRemWeightLog2Range = 48.0;

// The width of the hand-over band at the K boundary: 1.5 x the strongest contribution without a slot (spec-r6-r8 2.3, Q1; TracePointLightsCS
// kSoftCutRange, the old soft cut's width).
static const float kFamBandWidth = 1.5;

/// (R6, spec-r6-r8 2.3) The band weight of a slotted light: w = p x smoothstep(C_x, 1.5 C_x, C), C_x = the strongest contribution WITHOUT a slot at
/// this pixel, or the floor if that is larger. w = 1: the slot alone; w = 0: the light is shown by the remainder ratio. Two lights that swap rank have
/// C = C_x, so both show the ratio; a light entering or leaving the table has p = 0. Shared by the point kernel and R3's hair kernel (spec-r3-r5 /
/// spec-r6-r8 6: the hair filter applies it in its last pass).
// Caller: a_strongestUnslotted = max(the strongest contribution without a slot, the floor) (spec 2.3); only 1e-12 is clamped here.
float FamBandWeight(float a_contribution, float a_strongestUnslotted, float a_presence)
{
	const float cx = max(a_strongestUnslotted, 1e-12);
	return saturate(a_presence) * smoothstep(cx, kFamBandWidth * cx, a_contribution);
}

/// (R6) The light's weight in the remainder group: (p - w) x C for a slotted light (its energy not carried by its slot), p x C for one without a slot.
/// With all p = 1 the shown light sum(w C V) + R sum(g) has the expectation sum(C V) for every w (2.3).
float FamGroupWeight(float a_contribution, float a_presence, float a_band)
{
	return max(saturate(a_presence) - a_band, 0.0) * a_contribution;
}

/// (R6) The final slot value: V = w V_slot + (1 - w) R.
float FamBandBlend(float a_slot, float a_ratio, float a_band)
{
	return lerp(a_ratio, a_slot, saturate(a_band));
}

#endif
