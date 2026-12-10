// (54e) S0.4 provenance: the "deciding family" of a pixel's Shadow Blockers record (the 53z debug variants' DbgPixelRecord,
// src/Features/RayTracing/Shaders/DebugTools.hlsli). ONE table, shared by the HLSL overlay (OverlayCS CHAR_DEBUG, Debug View
// "Deciding Family") and the C++ offline tools (src/Features/RayTracing/DecidingFamily.h includes this file; tools\screplay's dump
// analysis). Written in the common subset of HLSL and C++ (C++ defines `uint` and DF_INLINE first). Mapping: specs/spec-s04.md §8.
//
// Record fields used (DebugTools.hlsli DbgPixelRecord): x bit 31 written, bits 16 - 17 state (0 no traced light, 1 lit, 2 blocked,
// 3 inside the fixture clearance), bits 0 - 3 the committed blocker's part class (state 2); y bits 0 - 3 the nearest released candidate's
// rule (0 = none), bits 4 - 7 its part class. Part classes: RayProbe.h PartClass / DebugTools.hlsli kPart*; rules: kRule*.
//
// Families (spec-s04 §1): what one frame's record can tell. R5 (a blocker that is the light's own fixture part), R8 (water receivers)
// and the R1 split of static-world blockers (inside the receiver's origin band) need data the record does not hold (the light's
// reference, the receiver class, the blocker distance at full precision): the offline diff assigns those; here a static-world
// blocker shows as "world".

#ifndef DF_INLINE
#	define DF_INLINE
#endif

static const uint kDfNone = 0u;          // no record, or lit with nothing met (no rule decided anything)
static const uint kDfR1 = 1u;            // R1 RayOrigin (TMin / close contact; a rule-only block on a non-character receiver)
static const uint kDfR2 = 2u;            // R2 character table (own body / other actor parts, own-body release rules)
static const uint kDfR3 = 3u;            // R3 hair
static const uint kDfR4 = 4u;            // R4 equipment / sheer (clothing / armour)
static const uint kDfR5 = 5u;            // R5 fixture parts (state 3: inside the fixture clearance)
static const uint kDfR6 = 6u;            // R6 selection (no traced light at this pixel)
static const uint kDfR7 = 7u;            // R7 foliage / world alpha
static const uint kDfR8 = 8u;            // R8 water (offline only: never returned here)
static const uint kDfWorld = 9u;         // opaque static world (R1 when within the origin band: offline only)
static const uint kDfUnattributed = 10u; // a class or rule the table does not map (unknown instance)
static const uint kDfFamilies = 11u;

/// The family of one record. a_receiverCharacter: the receiving pixel is on a character (the caller's test; OverlayCS: the depth position
/// inside a character's bound sphere; screplay: the same test on DepthMask's depth).
DF_INLINE uint DecidingFamily(uint a_x, uint a_y, bool a_receiverCharacter)
{
	if ((a_x & 0x80000000u) == 0u)
		return kDfNone;
	const uint state = (a_x >> 16u) & 3u;
	if (state == 0u)
		return kDfR6;  // no traced light here: a selection outcome
	if (state == 3u)
		return kDfR5;  // inside the fixture clearance: lit without a ray
	if (state == 2u) {
		// Blocked: the committed blocker's class decides.
		const uint c = a_x & 0xFu;
		if (c == 3u)
			return kDfR3;  // hair
		if (c == 7u)
			return kDfR4;  // clothing / armour
		if (c == 1u || c == 2u || c == 4u || c == 5u || c == 6u || c == 8u || c == 9u)
			return kDfR2;  // own body / head / eyes / brows / hands / physics part, another actor
		if (c == 10u)
			return kDfWorld;  // static world (R1 if within the origin band: offline)
		if (c == 11u)
			return kDfR7;  // tree / foliage
		if (c == 12u)
			return a_receiverCharacter ? kDfR2 : kDfR1;  // blocked by a rule without a ray
		return kDfUnattributed;  // none / unknown instance
	}
	// Lit: the nearest released candidate's rule decides (none = nothing met).
	const uint rule = a_y & 0xFu;
	const uint rc = (a_y >> 4u) & 0xFu;
	if (rule == 0u)
		return kDfNone;
	if (rule == 5u)
		return kDfR1;  // nearer than the ray start (TMin / close contact)
	if (rule == 3u) {
		// Alpha / faint strand: by the released candidate's class.
		if (rc == 3u)
			return kDfR3;
		if (rc == 7u)
			return kDfR4;
		if (rc == 10u || rc == 11u)
			return kDfR7;  // world cut-outs: foliage, alpha-tested statics
		if (rc == 1u || rc == 2u || rc == 4u || rc == 5u || rc == 6u || rc == 8u || rc == 9u)
			return kDfR2;  // a character part's cut-out (not hair / clothing)
		return kDfUnattributed;
	}
	if (rule == 1u || rule == 2u || rule == 4u || rule == 6u || rule == 7u || rule == 8u || rule == 9u || rule == 10u || rule == 11u)
		return kDfR2;  // Inside / Primitive / Smooth / Carrier / Facing / BelowSmooth / NotOwn / OwnTriInside / Near
	return kDfUnattributed;
}
