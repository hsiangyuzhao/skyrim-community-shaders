#ifndef CHAR_VERSION_RULE_HLSLI
#define CHAR_VERSION_RULE_HLSLI
// (54r F1 / F3) THE rule of a character geometry's version entry (CharacterNormalsLayout.h "Deformation versions"), ONE text for both readers:
// the shaders (CharacterNormals.hlsli CharVersionAt) and the C++ counts (BackendNormals.cpp NormalsVersion) include this file. Plain macros only
// (valid HLSL and C++; no declaration, so an old-rule kernel that includes it keeps its DXIL).
//
// The entry's words: pose frame, morph frame, the deformation bound as float bits (Backend::PublishedVersion, the one version function: the pose's
// part plus the morph's part, 0 where this frame's; CHAR_VERSION_NO_BOUND: none), the fourth word = the cut-out shape's first record + 1 (low 23
// bits) and the weight term's code (high 9 bits).
//   current:  both frames are this frame's (the table's producer frame, not 0): no deformation between the drawn and the traced geometry.
//   bounded:  not current, and the version function gave a bound: a candidate is accepted within the tolerance plus that bound.
//   neither:  no bound (a failed face read; a pose no bound was made for): a candidate within the tolerance is not accepted (kSurfVersion).
// (54r F3) The former rule "the morph not confirmed this frame: no bound" is gone: the morph's part of the bound is the version function's.
#define CHAR_VERSION_NO_BOUND 0xFFFFFFFFu
#define CHAR_VERSION_CURRENT(a_pose, a_morph, a_frame) ((a_frame) != 0u && (a_pose) == (a_frame) && (a_morph) == (a_frame))
#define CHAR_VERSION_BOUNDED(a_pose, a_morph, a_frame, a_boundBits) \
	(!CHAR_VERSION_CURRENT(a_pose, a_morph, a_frame) && (a_frame) != 0u && (a_boundBits) != CHAR_VERSION_NO_BOUND)
// (F2-D) The entry's bound is taken by a current geometry too (its only part there: Smooth Coarse Heads' Phong lift, PublishedVersion; 0 else)
// and by a bounded one; never where there is none.
#define CHAR_VERSION_TAKES_BOUND(a_pose, a_morph, a_frame, a_boundBits) \
	((CHAR_VERSION_CURRENT(a_pose, a_morph, a_frame) || CHAR_VERSION_BOUNDED(a_pose, a_morph, a_frame, a_boundBits)) && (a_boundBits) != CHAR_VERSION_NO_BOUND)


// (54r F1) The fourth word: first record + 1 in CHAR_VERSION_RECORD_MASK (the record count stays below 2^22 - 1: CharacterNormalsLayout::kMaxRecords),
// (F2-D) the geometry's skin bit CHAR_VERSION_SKIN_BIT (ShapeClassify IsSkinMaterial, decided once per shape at capture: CaptureSkin),
// the weight term max |S - 1| above it as a 9-bit code rounded UP (a float's sign, exponent and top 4 mantissa bits, offset; code 0 = none):
// decode = asfloat((code + CHAR_WEIGHT_CODE_BIAS) << 19), from 2^-29 to 7.5, at most 1/16 above the value (a value above 7.5 is no skin weight sum: coded 7.5).
#define CHAR_VERSION_RECORD_MASK 0x003FFFFFu
#define CHAR_VERSION_SKIN_BIT 0x00400000u
#define CHAR_WEIGHT_CODE_SHIFT 23u
#define CHAR_WEIGHT_CODE_BIAS 1567u
#define CHAR_WEIGHT_CODE_MAX 511u

// (F6-2) The fifth word: the geometry's flags. CHAR_VERSION_HEAD_SKIN_BIT: the geometry is head skin -- skin (the skin bit above) and of the
// legacy part class head (ShapeClassify LegacyPartClass kPartHead), decided once per shape at capture (CaptureSkin). The sixth word is 0.
#define CHAR_VERSION_HEAD_SKIN_BIT 0x00000001u

// (F6-2, refout contract "F6 face near-field self-occlusion") The surface record's last word (byte 28: the fourth word of its second uint4,
// CharacterNormalsLayout.h): the triangle's mesh scale s, its longest edge (camera-relative world units) as float bits, 0 when not finite.
// Written by the record passes (SkinCharactersCS / SkinMergedCS SKIN_SURFACE) from the same skinned corners as the record's heights; read only by
// CharacterNormals.hlsli CharRecordScaleAt (the near-field rule's receiver scale, Visibility.hlsli SelfSkinReach). ONE definition for both passes.
#define CHAR_RECORD_EDGE_MAX(a_p0, a_p1, a_p2) max(max(length((a_p1) - (a_p0)), length((a_p2) - (a_p1))), length((a_p0) - (a_p2)))
#define CHAR_RECORD_SCALE_WORD(a_p0, a_p1, a_p2) \
	(isfinite(CHAR_RECORD_EDGE_MAX(a_p0, a_p1, a_p2)) ? asuint(CHAR_RECORD_EDGE_MAX(a_p0, a_p1, a_p2)) : 0u)

#endif  // CHAR_VERSION_RULE_HLSLI
