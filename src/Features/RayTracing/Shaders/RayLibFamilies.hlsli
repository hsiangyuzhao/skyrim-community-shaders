#ifndef RAY_LIB_FAMILIES_HLSLI
#define RAY_LIB_FAMILIES_HLSLI
// (R6 / R7 / R8, specs\spec-r6-r8.md 0.2) The rule stage D2 families: where their switches and data reach the kernels, and the functions they share.
//
// The rules word is nearly full (one exact bit left; spec-r1-r2 5), so the families use none of it:
//  - the family HEADER record in the point source buffer (root SRV, 64-byte records; bound in the point, hair and fog root signatures), after the
//    window-beam opening records (Backend.h kPointHeaderRecord; the spec's "record 64" holds the reprojection matrix since 47z):
//      Info.x = family bits (kFam*), Info.y = stand-in actors, Info.z = capsules, Info.w = actor spheres;
//    then kFamSphereRecords records of actor spheres (2 per record: centre xyz camera-relative, radius), then kFamCapsuleRecords records of stand-in
//    capsules (2 per record, 32 bytes each: point a, radius; point b, actor index | weight). Always allocated and written (zeros = no family): a missing
//    header cannot be read, and no kernel of the old arm reads it.
//  - alpha records carry their own rule (spec-r3-r5 1.2 bit 7 = R7's world cut-out rule, bits 24 - 31 its texel density);
//  - the fog uses its flag word.
// A kernel includes this file after its PLSource declaration and its `Sources` buffer.

static const uint kFamHeaderRecord = 195u;   // Backend kPointHeaderRecord
static const uint kFamSphereRecord = 196u;   // Backend kPointSphereRecord
static const uint kFamSphereRecords = 20u;   // Backend kPointSphereRecords
static const uint kFamCapsuleRecord = 216u;  // Backend kPointCapsuleRecord
static const uint kFamCapsuleRecords = 256u; // Backend kPointCapsuleRecords
// (R6) Under kFamLightSelection the wall-test area holds the GROUP-ONLY sources (Backend kPointGroupRecord): valid lights past the table, full
// PLSource records (keep byte = presence). They never take a slot; they join the ratio group (p C) and its CDF pick. Count: the header's
// PosRadius.x (uint bits).
static const uint kFamGroupRecord = 65u;     // Backend kPointGroupRecord
static const uint kFamGroupRecords = 64u;    // Backend kPointGroupRecords

// Family bits (Info.x of the header). Each family runs alone; a bit is set only while its switch is on AND its producer runs this frame.
static const uint kFamLightSelection = 1u;   // R6 (2)
static const uint kFamFoliageFur = 2u;       // R7 (3.1 - 3.3)
static const uint kFamBeyondLimit = 4u;      // R7 (3.4, 3.5): stand-in capsules in the rays
static const uint kFamFogThisFrame = 8u;     // R8 (4.2)
static const uint kFamWaterThisFrame = 16u;  // R8 (4.3)
static const uint kFamSplitRemainder = 32u;  // speculative (2.5)
static const uint kFamExtraNoCrowd = 64u;    // R6 A/B (D9-55): extra ranks past K without the crowding test
// (fix54m) The new rules' world-receiver fixes for the point kernel (RayOrigin.hlsli g_roFix = (bits >> kFamRoFixShift) & 3: kRoFixSheet,
// kRoFixTrust). Set with the R1 ray start only (RayTracing::FamilyBits); the sun and the AO carry the same switches in their own words.
static const uint kFamRoFixShift = 12u;
static const uint kFamRoSheet = 1u << 12u;   // "New Rules: Ray Start: Own Reversed Sheet"
static const uint kFamRoTrust = 1u << 13u;   // "New Rules: Ray Start: Trust the Traced Triangle"
static const uint kFamRoSmooth = 1u << 14u;  // (F4) "New Rules: Ray Start: Smooth Start on World Surfaces"
static const uint kFamSoftTerm = 1u << 15u;  // (54n D1) "Soft Terminator on Characters (Chiang 2019)" (g_roFix kRoFixSoftTerm)
static const uint kFamOneStart = 1u << 17u;  // (54p merge: bit 16 is kFamSkinMap) (A2) "New Rules: Ray Start: One Start in Every Pass": the water rays' character TMin is RayOrigin.hlsli's (0: a water point is a world receiver)
static const uint kFamSkinMap = 1u << 16u;   // (54p item 5) "New Rules: Ray Start: Skin Facing From the Normal Map" (g_roFix kRoFixSkinMap)
static const uint kFamSkinFade = 1u << 18u;  // (V1 F2) "New Rules: Ray Start: Skin Facing: Fade Near Own Bumps" (g_roFix kRoFixSkinFade, mapped by name: bit 17 is kFamOneStart)
static const uint kFamSkinReliefShift = 20u;  // (contract T) bits 20 - 27: "Skin: Shallow Relief Tolerance" in thousandths of a unit (SurfaceHit.hlsli g_skinRelief); bit 19 was the former Smooth Start on Characters (older recordings): not read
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

/// (R7, spec-r6-r8 3.5) Ray against a capsule (segment a - b, radius r): the smallest t in [a_tMin, a_tMax] where the ray enters it, or -1. A quadratic
/// for the cylinder part and one for each end sphere (Quilez's capsule intersection, exact; no cone approximation).
// a_d must be unit length (the quadratic and the end-sphere test assume it); t in the units of a_d.
float FamRayCapsule(float3 a_o, float3 a_d, float3 a_a, float3 a_b, float a_r, float a_tMin, float a_tMax)
{
	const float3 ba = a_b - a_a, oa = a_o - a_a;
	const float baba = dot(ba, ba), bard = dot(ba, a_d), baoa = dot(ba, oa), rdoa = dot(a_d, oa), oaoa = dot(oa, oa);
	const float A = baba - bard * bard;
	float t = -1.0;
	if (A > 1e-12) {
		const float B = baba * rdoa - baoa * bard;
		const float Cq = baba * oaoa - baoa * baoa - a_r * a_r * baba;
		const float h = B * B - A * Cq;
		if (h >= 0.0) {
			const float tc = (-B - sqrt(h)) / A;
			const float y = baoa + tc * bard;
			if (y > 0.0 && y < baba && tc >= a_tMin && tc <= a_tMax)
				return tc;
		}
	}
	// the end spheres
	[unroll] for (uint e = 0u; e < 2u; ++e) {
		const float3 oc = e == 0u ? oa : a_o - a_b;
		const float b = dot(oc, a_d), c = dot(oc, oc) - a_r * a_r, h = b * b - c;
		if (h >= 0.0) {
			const float ts = -b - sqrt(h);
			if (ts >= a_tMin && ts <= a_tMax && (t < 0.0 || ts < t))
				t = ts;
		}
	}
	return t;
}

/// (R7) Whether the segment from a_o along a_d (unit) to a_tMax passes within a_r of a_c (the actor sphere test before the capsules).
bool FamSegmentNearSphere(float3 a_o, float3 a_d, float a_tMax, float3 a_c, float a_r)
{
	const float t = clamp(dot(a_c - a_o, a_d), 0.0, a_tMax);
	const float3 q = a_o + a_d * t - a_c;
	return dot(q, q) <= a_r * a_r;
}

#endif
