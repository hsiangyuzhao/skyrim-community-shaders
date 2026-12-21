// (46t) Ray-traced ambient occlusion: the constant buffer shared by its D3D11 passes (RTAOFilterCS, RTAOTemporalCS,
// RTAOCompositeCS). Mirrors RayTracing::AOCompositeCB in src/Features/RayTracing.h.

cbuffer RTAOCB : register(b0)
{
	uint4 Size;     // render width, height, flags, debug view
	float4 Params;  // x strength, y this frame's weight in the history, z history clamp slack, w RT fade-in (0..1)
	float4 Detail;  // (46t) x detail strength, y normal weight power (0 = only the 45 degree gate), zw unused
	float4 Camera;  // (46t) the game's CameraData (far, near, far - near, far * near): linear depth = w / (x - depth * z)
	// (47l) "RTAO: Temporal v2" (kFlagTemporalV2). Appended (the fields above keep their offsets); filled every frame.
	row_major float4x4 InvViewProj;   // this frame's (jittered, camera-relative), as TraceAOCS'
	row_major float4x4 PrevViewProj;  // last frame's (jittered), relative to its own camera: clip.w = its linear depth
	row_major float4x4 ViewInverse;   // this frame's view-to-world (rotation part: the G-buffer's view-space normal to world)
	float4 CameraDelta;               // xyz this camera minus last frame's (world units); w pixels per unit at linear depth 1 (0.5 x height x proj[1][1])
	float4 Temporal;                  // x min history weight (0.1), y large-scale filter sigma (world units), z history-fix frames, w max history length
	float4 Clamp;                     // x statistical clamp k (x the 5x5 standard deviation); its minimum half width: y detail, z large-scale; w unused
};

static const uint kFlagContact = 1u;         // the SSGI contact AO is kept (RTAO mode "keeps SSGI contact AO")
static const uint kFlagDarker = 2u;          // RTAO mode "darker of RTAO and SSGI AO"
static const uint kFlagHistory = 4u;         // the large-scale history holds last frame
static const uint kFlagSplit = 8u;           // debug split
static const uint kFlagDetail = 16u;         // (46t) the detail term is multiplied in (TraceAOCS .a, RTAOFilterCS RTAO_DETAIL)
static const uint kFlagValidity = 32u;       // (46t) TraceAOCS .b is the far sample's weight (two scales), not the hit distance
static const uint kFlagDetailHistory = 64u;  // (46t) the detail history holds last frame
static const uint kFlagNormalDebug = 128u;   // (47k) t5 of RTAOCompositeCS holds this frame's Smooth Normals debug view (AONormalPrepCS)
static const uint kFlagTemporalV2 = 256u;    // (47l) RTAO: Temporal v2 (RTAOTemporalCS RTAO_TEMPORAL_V2; RTAOFilterCS: the large-scale sigma in world units)
static const uint kFlagGeometryValid = 512u; // (47l) Temporal v2: last frame's geometry (linear depth, normal) and history lengths are valid

// Debug views (RayTracing::AODebugView)
static const uint kViewRaw = 1u;
static const uint kViewFiltered = 2u;
static const uint kViewSplit = 3u;
static const uint kViewRawDetail = 4u;       // (46t)
static const uint kViewFilteredDetail = 5u;  // (46t)
static const uint kViewFinal = 6u;           // (46t)
static const uint kViewNormalConfidence = 7u;  // (47k) Smooth Normals: confidence
static const uint kViewNormalNs = 8u;          // (47k) Smooth Normals: the hemisphere normal
static const uint kViewNormalNg = 9u;          // (47k) Smooth Normals: the depth normal
static const uint kViewHistory = 10u;          // (47n) Temporal v2: history rejected / clamp active / length / moving-occluder flag (RTAOTemporalCS writes it)

static const uint kFlagDynamicHistory = 1024u; // (47n) RTAO: Tight History Near Moving Things (RTAOTemporalCS RTAO_TEMPORAL_V2)

// (47n) TraceAOCS .b: the far sample's weight w (0, 0.5, 1) stored as 0.4 w, plus 0.6 where one of the pixel's rays was blocked by a
// character or a moving object (exact in 8 bits too). RTAOResolveCS writes the same layout with a continuous w.
// (53c) "Only Near Hits Shorten the Detail History" (TraceAOCS kFlagNearDynamic): a pixel flagged only by a hit beyond the detail length
// is written as (115 + 24 w) / 255 (115, 127, 139 / 255), inside the gap (0.42, 0.58) that no 47n code and no resolve output uses (those
// are <= 0.4 or >= 0.6). Such a pixel is "dynamic" for the broad term (RawDynamic) but not for the detail term (RawDynamicNear). Every
// 47n value decodes exactly as before (the gap test is false for it): with the switch off nothing changes.
bool RawFarOnly(float a_b)
{
	return a_b > 0.42 && a_b < 0.58;
}
float RawFarWeight(float a_b)
{
	[flatten] if (RawFarOnly(a_b))
		return saturate(round((a_b * 255.0 - 115.0) / 12.0) * 0.5);
	return saturate((a_b > 0.5 ? a_b - 0.6 : a_b) * 2.5);
}
// A moving occluder at any range (the broad term's flag).
bool RawDynamic(float a_b)
{
	return a_b > 0.5 || RawFarOnly(a_b);
}
// (53c) A moving occluder nearer than the detail length (the detail term's flag; = RawDynamic without kFlagNearDynamic).
bool RawDynamicNear(float a_b)
{
	return a_b > 0.5 && !RawFarOnly(a_b);
}

// (47r) "RTAO: Filter Only Where Traced" (kFlagTileSkip): t10 holds, per 8x8 tile of the render size, the Chebyshev distance in tiles to the
// nearest tile with a traced pixel (TraceAOCS .g > 0; RTAOFilterCS RTAO_TILE_MARK / RTAO_TILE_DIST; 255 = farther than the largest reach).
// A pass skips a group whose tiles are all farther than the reach its consumers need from it (the traced pixels read nothing it skipped:
// every traced pixel's value is exactly 47q's). Unbound (the flag off): reads 0, nothing is skipped.
static const uint kFlagTileSkip = 2048u;
// (49h) "RTAO: Count Contact Once" (KeepContact mode): the contact AO and the RTAO detail term see the same centimetre-scale creases; the
// darker of the two is taken instead of their product (large scale x min(detail, contact)).
static const uint kFlagContactOnce = 4096u;
// (53c) "Only Near Hits Shorten the Detail History": the detail term's moving-occluder rule reads RawDynamicNear (this frame) and bit 7 of
// its own stored history length (last frame) instead of the broad term's flag (RTAOTemporalCS). Off: the 47n rule exactly.
static const uint kFlagDetailNearDynamic = 8192u;
Texture2D<uint> TileDist : register(t10);

bool TilesFar(int2 a_lo, int2 a_hi, uint a_reach)
{
	if (!(Size.z & kFlagTileSkip))
		return false;
	const int2 maxT = int2((Size.xy + 7u) / 8u) - 1;
	const int2 hi = min(a_hi, maxT);
	uint d = 255u;
	for (int y = a_lo.y; y <= hi.y; ++y)
		for (int x = a_lo.x; x <= hi.x; ++x)
			d = min(d, TileDist[int2(x, y)]);
	return d > a_reach;
}

// ---- (U1-3, contract "character RT shadow" U1-3) NO ANSWER: TraceAOCS writes (w, 0, 117 / 255, 0) for a pixel whose receiving surface the
// entry could not tell (no ray: a missing sample, never a valid one); w is the RT weight the pixel would have had (its distance fade).
//   g 0: no ray-traced AO measured here (tile marks, RTAOResolveCS, the composite's old weight and debug views read it as untraced);
//   b 117 / 255: inside the far-only gap (RawFarOnly), RawFarWeight 0: never a sample of the large-scale chain. No traced pixel writes it
//     with a 0 (a far weight of 1 / 12 or more needs an open near segment, so a >= 2 / 255) and the far-only codes of a traced pixel are
//     115 / 127 / 139 (+ the sheer garments' continuous far weights, again with a > 0); RTAOResolveCS's own codes come with a = 1. (An untraced
//     pixel is (1, 0, 0.4, 1); a traced pixel with its weight rounded to 0 at the fade's end keeps its own b and a.)
//   a 0: told apart by it (the detail filter takes no no-answer pixel as a sample: RTAOFilterCS RTAO_DETAIL).
// It is no sample of any filter or history; its moving-occluder code (RawDynamic) is not a flag. Its value is the large-scale filter's fill
// from its surface (NoAnswerFill.hlsli: (F2-D) the same surface identity, besides each pass's own depth / normal gates), or with no support there
// SSGI's AO (RTAOCompositeCS). Only the true trace (t0 of the detail pass, NaRaw t11 of the others) carries the code: the resolve's output
// (the far input of the large-scale passes) does not.
static const uint kFlagNaIdentity = 16384u;  // (F2-D) the surface identity texture (t28) was written this frame (RayTracing::BindNaSurfId)
Texture2D<float4> NaRaw : register(t11);      // (U1-3) the raw trace (Backend AORawSRV), where a pass's t0 is another input
Texture2D<float> NaDepthMask : register(t12); // (U1-3) the RT signed depth with the marks (Backend DepthMaskSRV)
#include "Common/HistoryReproject.hlsli"
#define NA_SURF_ID_REGISTER t28  // (F2-D) NoAnswerFill.hlsli NaSurfId (RayTracing::BindNaSurfId)
#include "Common/NoAnswerFill.hlsli"
bool RawNoAnswer(float4 a_raw)
{
	return a_raw.g <= 0.0 && abs(a_raw.b * 255.0 - 117.0) < 0.5 && a_raw.a <= (0.5 / 255.0);
}
/// (F2-D) The surface identity of the pixel a_p (NoAnswerFill.hlsli NaIdentityAt; 0 where none: then it matches nothing, NaIdentityMatch).
uint AoIdentity(int2 a_p)
{
	return NaIdentityAt(a_p, (Size.z & kFlagNaIdentity) != 0u);
}
// The large-scale visibility of a no-answer pixel in the filtered (R16_UNORM) textures: a fill is stored x kAoNaFillScale (at most 65534 / 65535),
// no support as exactly 1 (65535) -- no other value reaches it. Valid pixels keep their own values. RTAOTemporalCS passes it through.
static const float kAoNaFillScale = 65534.0 / 65535.0;
static const float kAoNaNoSupport = 65534.5 / 65535.0;  // stored value at or above: no support (RTAOCompositeCS)
