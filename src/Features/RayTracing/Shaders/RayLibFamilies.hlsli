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
// (R6) Under kFamLightSelection the GROUP-ONLY sources follow the header (Backend kPointGroupRecord): every light the frame lists that has no entry in
// the table, full PLSource records. They never take a slot; they join the ratio group and its CDF pick. Count: the header's PosRadius.x (uint bits).
static const uint kFamGroupRecord = 196u;    // Backend kPointGroupRecord
static const uint kFamGroupRecords = 1024u;  // Backend kPointGroupRecords
static const uint kFamGroupWords = 32u;      // a tile's mask of them: kFamGroupRecords / 32

/// The number of a light (its record in Sources) in the bytes the fog's and the water's traces write: the same rule as FroxelLightId in R6Producer.h.
/// 1 - 64 a table entry, 65 - 126 and 128 - 254 a group record; 127 stays the fog's rest ratio (kRestId); kFamLightIdNone: a record past those.
static const uint kFamLightIdNone = 255u;
uint FroxelLightId(uint a_record)
{
	const uint g = a_record - kFamGroupRecord;
	return a_record < kFamGroupRecord ? a_record + 1u : (g < 62u ? 65u + g : min(66u + g, kFamLightIdNone));
}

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
// 128u, 256u, 512u (bits 7 - 9): not used again (older recordings carry them: the R6 estimate's trial switches)
static const uint kFamNoShared = 1024u;      // R6 A/B (54m): Shared Estimate off: no remainder sample, every planned slot has w = 1

/// Every light a kernel that ranks them for itself (the fog, the water) has to choose from: a_scan table entries, and under New Rules: Light Selection
/// the group-only lights behind them. FamLightRecord: the record of the i-th.
uint FamLightCount(uint a_scan)
{
	const uint4 header = Sources[kFamHeaderRecord].Info;
	return a_scan + ((header.x & kFamLightSelection) != 0u ? min(asuint(Sources[kFamHeaderRecord].PosRadius.x), kFamGroupRecords) : 0u);
}
uint FamLightRecord(uint a_i, uint a_scan)
{
	return a_i < a_scan ? a_i : kFamGroupRecord + a_i - a_scan;
}

/// (R6) The light's weight in the remainder group: (s - w) x C for a slotted light (its energy not carried by its slot), s x C for one without a slot; s =
/// its share (TracePointLightsCS GroupShare). With all s = 1 the shown light sum(w C V) + R sum(g) has the expectation sum(C V) for every w (2.3).
float FamGroupWeight(float a_contribution, float a_share, float a_slotWeight)
{
	return max(saturate(a_share) - a_slotWeight, 0.0) * a_contribution;
}

#endif
