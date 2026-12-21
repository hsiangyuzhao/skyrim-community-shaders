// (46f) Ray-traced ambient occlusion (RTAO), inline RayQuery (DXR 1.1), cs_6_5.
//
// Runs on Ray Tracing's own D3D12 queue in its own command list, submitted right after the sun trace (and its
// point lights) and signalling a second fence: the game's queue waits for it only right before the AO is used
// (after Screen Space GI, in the deferred passes), never before the opaque pass (rt_sync is not extended).
// Compiled at build time like TraceShadowsCS (see CMakeLists.txt).
//
// Per pixel: the surface from the depth (DepthMask: |value| = the depth after the prepass) and a normal from the
// depth (per axis the neighbour with the smaller depth step, as the sun and point-light traces), one cosine-weighted
// ray into the hemisphere above it, at most Params.z units long, any hit ends it. The noise changes every frame:
// the D3D11 side averages the rays spatially (1/4-resolution bilateral filter) and then, optionally, with a clamped
// history. Nothing of NRD.
//
// Output (shared with D3D11; (47h) R16G16B16A16_FLOAT, or R8G8B8A8_UNORM where the GPU cannot share that -- kFlagDither8: the
// weight .g, the only value with many levels, then gets a +-0.5 LSB triangular dither so its distance fade has no 8-bit steps):
//   r = this frame's ray: 1 = open, 0 = blocked (1 where not traced)
//   g = weight of the ray-traced result (1 inside the traced area and nearer than Fade.x, to 0 at Fade.y; 0 = not traced)
//   b = the hit distance / ray length where blocked (1 = open; debug)
//   a = unused (1)
//
// (46t) Two scales (kFlagDetail; off = the 46s output above, exactly). Detail length D = Extra.y (< ray length L).
//   The long direction is traced in two segments: [0, D] (the near part) and, only where that is open, [D, L] (the
//   far part, a conditional sample: "is the far range open, given the near range is"). Extra.z more directions are
//   traced over [0, D] only. Then
//     r = the far sample (1 open, 0 blocked; 1 where it was not traced)
//     b = the far sample's weight: the near segment of the long direction (1 open, 0 blocked: no far sample here)
//     a = near visibility: the open share of the 1 + Extra.z near segments
//   The D3D11 side filters r weighted by b (a ratio estimator of the conditional far visibility) and a on its own, and
//   multiplies them: V = V(near) x V(far | near open). An occluder is counted once: by the near term if it is closer
//   than D along that direction, by the far term otherwise. (A single long ray with TMin = D would count a direction
//   blocked near AND far twice -- in crevices and next to walls the long ray passes through the near wall and hits the
//   same mesh's other side -- darkening exactly the places the detail term is for.)
//   (46y) kFlagSingleRay: the long direction is one closest-hit ray over [0, L], classified by its hit distance (the same
//   near / far values with one ray instead of two; past the alpha budget the two segments are traced instead). kFlagHalfFar: the
//   far part only on a checkerboard that swaps every frame; elsewhere .b = 0 (no far sample), filled by the filter's weighted mean.
//
// Rays: the scene (instance mask 0x01) and, when characters are in the TLAS, a second ray against them (0x06, TMin =
// Extra.x against their own coarse polygons) where the segment passes a character's bounds. Without RT_ALPHA the
// alpha-tested instances (traced leaves / cut-outs) are culled; with it they are tested against their cut-out, at
// most kAlphaCandidateBudget candidates per ray (past it the ray counts as blocked: bounded cost). (46t) AO Alpha
// Budget: past the budget the ray may instead count as half open (kFlagAlphaHalf) or open (kFlagAlphaOpen).
//
// (47n) Fine Detail (kFlagDetail), Single Long Ray, the Character Self-Occlusion Fix and Smooth Normals v2 are always on (their
// off paths are gone; the flags stay as they were set). The 47l blue-noise rays (t6) are gone.
// (47n) kFlagDynamic "RTAO: Tight History Near Moving Things": .b carries whether any of the pixel's rays was blocked by a
// character (the character rays) or a moving scene instance (InstanceContributionToHitGroupIndex == kMovingKey): the far weight
// w (0, 0.5 or 1) is stored as 0.4 w, plus 0.6 for such a pixel (exact in 8 bits too; RTAOCommon.hlsli RawFarWeight / RawDynamic).
//
// (53c) "Steady Detail AO on Characters" (RT Ambient Occlusion > Advanced; both flags off = 53b exactly, bit for bit in .b):
//   kFlagOwnNotDynamic "Own Body Is Not a Moving Occluder": at a character pixel (SelfInfo valid) a character ray blocked by that
//     same character (CharacterVisibilitySelf / CharacterClosestSelf report the owner: the committed hit's key == self.owner, or the
//     own inner-side hit) does not set the moving-occluder flag: the receiver moves with its own body and the motion vectors carry
//     both, so there is no trail to cut. Another character's hits and kMovingKey scene instances still set it.
//   kFlagNearDynamic "Only Near Hits Shorten the Detail History": the flag is kept per range: dynNear = such a hit nearer than the
//     detail length D (the near segments, the detail rays, the long ray's hits before D), dynFar = one in [D, L]. The broad term keeps
//     the flag of either range; the detail term (RTAOTemporalCS) only dynNear. A pixel flagged by a far hit only is written as a code of
//     its own (see .b below). Off: one flag for both ranges (the 47n codes only).
//   .b, every code exact in 8 bits (w = the far weight 0 / 0.5 / 1, RTAOCommon.hlsli RawFarWeight / RawDynamic / RawDynamicNear):
//     no flag 0.4 w (0, 51, 102 / 255); a near hit (or kFlagNearDynamic off and any hit) 0.4 w + 0.6 (153, 204, 255 / 255) = 47n;
//     a far hit only (115 + 24 w) / 255 (115, 127, 139 / 255): inside the gap (0.42, 0.58) that no 47n code and no RTAOResolveCS
//     output (0.4 x a continuous weight, + 0.6 when flagged) ever uses, so one decoder reads the trace and the resolve output alike.
//
// (47h) kFlagSelfFix "RTAO: Character Self-Occlusion Fix": the character ray already starts Extra.x (6 units) along, yet near a
// character's silhouette the ray-traced (GPU-skinned) mesh is a little off the drawn one, so a ray from a body pixel can start just
// inside its own traced mesh and leave it through the inside of the surface (a dark band along the sides of the legs, strongest
// with the short detail rays). At a pixel that is a character (CharacterAt: a short probe from the camera side finds that
// character's traced mesh; it gives the owner key and which side of its triangles faces outward), the character rays skip that
// character's opaque triangles met from their inner side when the ray did not enter that character first (before the TMin): such a
// ray started inside its own traced mesh. The ray start also moves out by up to kSelfGrazeOffset more along the normal, the more the
// ray grazes the surface. A real contact (an arm against the torso, the other leg, also within the TMin) still counts, as in 47g;
// static geometry and every other pixel are unchanged. (Hits on the same character closer than 1.5-2 units are
// already ignored by the 6-unit character TMin; the band came from rays leaving their own mesh beyond it.)

struct AOConstants
{
	row_major float4x4 InvViewProj;  // FrameBuffer::CameraViewProjInverse (jittered, as the depth)
	float4 RenderSize;               // xy render size, zw 1 / size
	float4 Rect;                     // camera-relative xy min / max of the traced area
	float4 Params;                   // x frame, y flags (asuint), z ray length (units), w unused
	float4 Fade;                     // x / y distance where the weight starts to fall / reaches 0, z constant ray offset, w per unit of distance
	float4 Extra;                    // x character ray TMin, (46t) y detail length (units, < Params.z), z detail directions (extra), w unused
	float4 Spheres[2];               // character bounds (camera-relative xyz, radius; 0 = none): [0] the player, [1] the others
};

ConstantBuffer<AOConstants> C : register(b0);
RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float> DepthMask : register(t1);
RWTexture2D<float4> AOOut : register(u0);  // (47h) float: RGBA16F, or RGBA8 (kFlagDither8)
RWByteAddressBuffer RayCounter : register(u1);  // rays traced (monotonic, read back for the F7 trace)
Texture2D<float> AONormals : register(t5);   // (47j) kFlagSmoothNormals: AONormalPrepCS output (packed octahedral world normal, 0 = none)
// (49a) kFlagBent "RT Specular Occlusion": the mean of the near AO rays' directions weighted by whether each was open (world,
// camera-relative), rgb = x 0.5 + 0.5, a = 1 where traced (0 elsewhere). RGBA8, shared with D3D11 (RTSpecOccCS, RTSpecOcc.hlsli).
RWTexture2D<unorm float4> AOBentOut : register(u2);
// (S1.3 C0) Replay-only coverage counters (tools\screfrender\s13-definitions.md S13.3; empty unless RT_POLICY_COVER): RayCounter words 16 - 35
// (row 6; filters 10, 11, 14, 19, 20 -> slots 0 - 4).
#define RL_COVER_BUF RayCounter
#define RL_COVER_DEFAULT_ROW 6u
#define RL_COVER_INDEX(r, f, e) (16u + ((f) == 10u ? 0u : (f) == 11u ? 1u : (f) == 14u ? 2u : (f) == 19u ? 3u : 4u) * 4u + (e))
#include "RayLibCover.hlsli"

static const uint kFlagCharacters = 1u;   // characters are in the TLAS: the character ray
static const uint kFlagFirstPerson = 2u;  // no character ray for pixels near the camera
static const uint kFlagDetail = 4u;       // (46t) two scales (see the top)
static const uint kFlagAlphaHalf = 8u;    // (46t) past the alpha candidate budget: half open
static const uint kFlagAlphaOpen = 16u;   // (46t) past the alpha candidate budget: open
static const uint kFlagSingleRay = 32u;   // (46y) two scales: the long direction as one closest-hit ray (see ClosestBlocker)
static const uint kFlagHalfFar = 64u;     // (46y) two scales: the far part only on a checkerboard that swaps every frame
static const uint kFlagDither8 = 128u;    // (47h) the output is RGBA8: dither the weight (.g)
static const uint kFlagSelfFix = 256u;    // (47h) RTAO: Character Self-Occlusion Fix (see the top)
static const uint kFlagSmoothNormals = 512u;  // (47j) RTAO: Smooth Normals (see main)
static const uint kFlagSmoothNormals2 = 1024u;  // (47k) RTAO: Smooth Normals v2 (with kFlagSmoothNormals): offsets along Ns, projection
static const uint kFlagDynamic = 2048u;         // (47n) RTAO: Tight History Near Moving Things (see the top)
#include "RayLibConstants.hlsli"  // (A2 r9) the shared kernel constants: one definition each
static const uint kFlagQuarterFar = 4096u;      // (47q) two scales: the far part on one pixel of each 2x2, rotating every frame
static const uint kFlagBent = 8192u;            // (49a) RT Specular Occlusion: write the bent normal (AOBentOut, see main)
// (50p) Capture RTAO Frames (only while a capture records this frame; never otherwise): AOBentOut holds the long ray's blocker instead of
// the bent normal (the C++ then skips RT Specular Occlusion for the frame): rg = its distance / Params.z in 16 bits (r high byte, g low;
// 1 = not blocked), b = kCap* bits / 255, a = 1 where the pixel was traced (0 elsewhere). Nothing else of the trace changes.
static const uint kFlagCaptureHit = 16384u;
static const uint kCapLongRay = 1u;    // the single long closest-hit ray ran here (farHere, its result complete)
static const uint kCapCharacter = 2u;  // the recorded blocker is a character
static const uint kCapFarHere = 4u;    // this pixel carries the broad (far) sample this frame (the lattice)
static const uint kCapSegments = 8u;   // the two-segment fallback ran (past the alpha budget, or no far sample here): the distance is the
                                       // segment's blocker (near [0, D], then far [D, L] where the near one was open)
static const uint kCapNearBlocked = 16u;
static const uint kCapDynamic = 32u;   // a character / moving instance blocked one of the pixel's rays
// (50q) "Broad Term: Noise on the Traced Pixels' Own Grid" (set only with kFlagHalfFar or kFlagQuarterFar): the ray-direction noise is
// taken on the traced lattice's own dense grid instead of the screen pixel (see main). Not set: exactly 50p.
static const uint kFlagNoiseGrid = 32768u;
static const uint kFlagOwnNotDynamic = 65536u;  // (53c) Own Body Is Not a Moving Occluder (see the top)
static const uint kFlagNearDynamic = 131072u;   // (53c) Only Near Hits Shorten the Detail History (see the top)
// (R1 / R2, specs\spec-r1-r2.md) The new rules: every ray from the surface itself, TMin 0 (kFlagRayStart); the character table (kFlagCharTable: the
// hidden third-person body is told by identity, not by distance). On a character pixel the rays start at the traced mesh's own point and only the
// triangle they start on is skipped (by id); no outward shift, no inner-side release.
static const uint kFlagRayStart = 262144u;
static const uint kFlagCharTable = 524288u;
static const uint kFlagActorMarks = 1048576u;  // DepthMask's two low bits are marks (RayOrigin.hlsli kRulesMarks)
// (fix54m) The R1 fixes (Diagnostics > New Rules), read only by the new rules' variants. kFlagOwnSheer: a skin pixel's AO ray passes its own
// character's non-hair cut-out garment (a sheer bodysuit, stockings: a closed shell 0.05 - 0.5 u above the skin, which the new TMin 0 start now
// sees from inside) with the transmittance 1 - coverage x strength (strength = Own Clothing Cut-outs: Shadow Strength x 255 in bits 24 - 31): the
// 53al rule the sun and the points already apply to the same garment (Visibility.hlsli VisClothBlocks, Williams 1983 prefiltered coverage), here
// resolved as its expected value (Heitz et al. 2016 / DXR any-hit translucency: scale the visibility and let the ray go on) instead of the
// binary alpha test that closed the whole hemisphere. Opaque hits still block. kFlagRoSheet / kFlagRoTrust: RayOrigin.hlsli kRoFixSheet / kRoFixTrust.
static const uint kFlagOwnSheer = 0x200000u;
static const uint kFlagRoSheet = 0x400000u;
static const uint kFlagRoTrust = 0x800000u;
static const uint kSheerStrengthShift = 24u;
#include "RayOrigin.hlsli"
#include "../../../../package/Shaders/Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test
#if RO_NEW_PATH
#	include "../../../../package/Shaders/Common/OctNormal.hlsli"  // (A2) OctDecodeHalf2 (the smooth normals)
#endif
static const uint kAoKeys = 0x7FFFFFu;   // (R2) an instance key without the carried group bit (Visibility.hlsli kCarriedKey)
static bool g_aoRules = false;           // kFlagRayStart
// A cut-out of the receiving character within the old near range of a cut-out receiver: its twin and layers, R3's (spec-r1-r2 A12).
#define AO_OWN_CARD(q, t) (g_aoRules && g_roRecvCard && t < RayOriginCardNearRange(C.Extra.x) && ((q.CandidateInstanceContributionToHitGroupIndex() ^ self.owner) & kAoKeys) == 0u)
static float3 g_aoCharShift = 0.0;        // the character ray's start less the scene ray's (a character pixel: the traced mesh's point)
static float g_aoCharTMin = 0.0;         // kMismatchTMin on a marked character pixel the probe misses
#if RO_SURFACE_HIT
static RaySurface g_aoSurf;              // (U2) the pixel's receiving surface for the ray segment (the segment's arm)
#endif
static uint g_aoCharMask = 0x06u;        // the character ray's mask (view model: the other actors)
static const uint kMaxDetailRays = 4u;
static const float kSelfProbe = kRoProbeReach; // (47h, A2: RayOrigin.hlsli) CharacterAt: the probe reaches this far to either side of the pixel (units)
static const float kSelfGrazeOffset = kRoOldAoGraze;    // (47h) extra ray start offset at a character pixel for a ray along the surface (units)

#if defined(RT_ALPHA)
static const uint kAlphaCandidateBudget = 8u;   // per ray; past it the ray counts as blocked (bounded cost)

struct AlphaInfo
{
	uint UvBase;
	uint Triangles;
	uint Texture;  // bindless slot, or kAlphaFallbackBit | layer of AlphaLayers
	uint Flags;
	float Threshold;
	float AlphaScale;
	float TextureSize;    // (47q) the bindless texture's larger side and mip count (instead of GetDimensions; unused for copy layers)
	float TextureLevels;
	float4 UvTransform;
};

StructuredBuffer<AlphaInfo> AlphaInfos : register(t2);
StructuredBuffer<uint2> AlphaUVs : register(t3);  // (47q) per triangle: (uv0, uv1), (uv2, vertex alpha 0 | 1 << 8 | 2 << 16, 8 bits each)
Texture2DArray<float> AlphaLayers : register(t4);
Texture2D<float4> AlphaTextures[kAlphaTextureSlots] : register(t0, space1);
SamplerState AlphaSampler : register(s0);

// (S1.3 C1) The cut-out test is RayLib's (RayLibAlpha.hlsli), with the RTAO rule: no texel floor, the copy layers at mip 0.
// (R3, spec-r3-r5 section 1.5) The dropped hair draw copy and duplicate sheets never block here.
#if defined(RT_NEW_RULES)
#	define RL_ALPHA_COVERAGE  // (fix54m) kFlagOwnSheer
#endif
#define RL_ALPHA_SKIP_COPIES
#include "RayLibAlpha.hlsli"
#if defined(RT_NEW_RULES)
// (fix54m, kFlagOwnSheer) The receiver's own non-hair character cut-out over a skin receiver (not a card: AO_OWN_CARD keeps those), tested in the
// AO character filters (RayLibFilters.inl): its transmittance multiplies g_aoSheerT and the ray goes on.
static bool g_aoSheer = false;
static float g_aoSheerStrength = 0.0;
static float g_aoSheerT = 1.0;
#	define AO_OWN_SHEER(q, id) (g_aoSheer && !g_roRecvCard && ((q.CandidateInstanceContributionToHitGroupIndex() ^ self.owner) & kAoKeys) == 0u && (AlphaInfos[(id) - 1u].Flags & 5u) == 4u)
float AoSheerTransmit(uint a_id, uint a_prim, float2 a_bary, float a_footprint)
{
	float alpha;
	uint unused;
	if (!RL_AlphaCoverage(a_id, a_prim, a_bary, a_footprint, true, alpha, unused))
		alpha = 1.0;  // unreadable: full coverage at the garment's strength (Visibility.hlsli VisUnreadableBlocks' cloth weight)
	return 1.0 - saturate(alpha * g_aoSheerStrength);
}
#endif
#endif

float3 PositionAt(int2 p, float depth)
{
	float2 uv = (float2(p) + 0.5) * C.RenderSize.zw;
	float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
	float4 pos = mul(C.InvViewProj, clip);
	return pos.xyz / pos.w;
}

float InterleavedGradientNoise(float2 p, uint frame)
{
	p += float(frame % 64u) * 5.588238;
	return frac(52.9829189 * frac(dot(p, float2(0.06711056, 0.00583715))));
}

// (S1.3 C2) The two RTAO rays are RayLib's rows (RayLib.hlsli; generated by RayLibTrace.inl): RL_AlphaBlocks with no texel floor; without
// RT_ALPHA cut-outs culled.
#include "RayLib.hlsli"

// One ray against the scene (or the characters: a_mask), any hit ends it. 1 = open, 0 = blocked; (46t) past the alpha
// candidate budget 0 (46s), 0.5 (kFlagAlphaHalf) or 1 (kFlagAlphaOpen). tHit = where it was blocked (else TMax). Row kAO_Any (budget 8).
#define RL_ROW kAO_Any
#define RL_SIGNATURE float Visibility(float3 origin, float3 dir, float tMin, float tMax, uint mask, float footprint, uint flags, out float tHit, inout bool dyn)
#define RL_PROLOGUE \
	tHit = tMax;    \
	if (!(tMin < tMax)) \
		return 1.0;
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#define RL_FOOTPRINT footprint
#define RL_AFTER_TRACE RL_COVER_EVENT_IF((mask & kCharacterMasks) != 0u, 19u, 0u);
#define RL_LOCALS bool exceeded = false;
#define RL_ON_CANDIDATE RL_COVER_EVENT_IF((mask & kCharacterMasks) != 0u, 19u, 1u); RO_SHEET_SKIP(q)  // (fix54m F2)
#define RL_EPILOGUE_LOOP                                                                                                             \
	RL_COVER_COMMIT_IF((mask & kCharacterMasks) != 0u, q, 19u);                                                                     \
	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {                                                                            \
		tHit = q.CommittedRayT();                                                                                                   \
		dyn = dyn || (mask & kCharacterMasks) != 0u || q.CommittedInstanceContributionToHitGroupIndex() == kMovingKey; /* (47n) */ \
		return 0.0;                                                                                                                 \
	}                                                                                                                               \
	return exceeded ? ((flags & kFlagAlphaOpen) ? 1.0 : 0.5) : 1.0;
#define RL_EPILOGUE_PLAIN                                                                                                            \
	RL_COVER_COMMIT_IF((mask & kCharacterMasks) != 0u, q, 19u);                                                                     \
	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {                                                                            \
		tHit = q.CommittedRayT();                                                                                                   \
		dyn = dyn || (mask & kCharacterMasks) != 0u || q.CommittedInstanceContributionToHitGroupIndex() == kMovingKey; /* (47n) */ \
		return 0.0;                                                                                                                 \
	}                                                                                                                               \
	return 1.0;
#include "RayLibTrace.inl"

// (46y, kFlagSingleRay) The nearest blocker on [tMin, tMax] (closest hit; cut-outs tested against their alpha as in Visibility):
// o_hit / o_tHit. Returns false when the ray went past the alpha candidate budget (twice Visibility's: it covers both segments);
// the caller then traces the two segments instead, so the near / far result is always the one the segments define. Row kAO_Closest.
#define RL_ROW kAO_Closest
#define RL_SIGNATURE bool ClosestBlocker(float3 origin, float3 dir, float tMin, float tMax, uint mask, float footprint, out bool o_hit, out float o_tHit, inout bool dyn)
#define RL_PROLOGUE \
	o_hit = false;  \
	o_tHit = tMax;  \
	if (!(tMin < tMax)) \
		return true;
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_PRE_QUERY bool complete = true;
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#define RL_FOOTPRINT footprint
#define RL_AFTER_TRACE RL_COVER_EVENT_IF((mask & kCharacterMasks) != 0u, 20u, 0u);
#define RL_ON_CANDIDATE RL_COVER_EVENT_IF((mask & kCharacterMasks) != 0u, 20u, 1u); RO_SHEET_SKIP(q)  // (fix54m F2)
#define RL_EPILOGUE                                                                                                                  \
	RL_COVER_COMMIT_IF((mask & kCharacterMasks) != 0u, q, 20u);                                                                     \
	if (complete && q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {                                                                \
		o_hit = true;                                                                                                               \
		o_tHit = q.CommittedRayT();                                                                                                 \
		dyn = dyn || (mask & kCharacterMasks) != 0u || q.CommittedInstanceContributionToHitGroupIndex() == kMovingKey; /* (47n) */ \
	}                                                                                                                               \
	return complete;
#include "RayLibTrace.inl"

// Does the segment origin -> origin + dir * tMax pass the sphere?
bool SphereOnSegment(float3 origin, float3 dir, float tMax, float4 sphere)
{
	if (sphere.w <= 0.0)
		return false;
	const float3 oc = sphere.xyz - origin;
	const float along = clamp(dot(oc, dir), 0.0, tMax);
	const float3 closest = origin + dir * along - sphere.xyz;
	return dot(closest, closest) <= sphere.w * sphere.w;
}

// (47h) The character this pixel shows, for the self-occlusion fix (kFlagSelfFix): valid = the pixel is on a traced character,
// owner = its key (the instances' InstanceContributionToHitGroupIndex, Backend), outerFront = CandidateTriangleFrontFace() of its
// triangles seen from outside (the side the probe met first). Only the opaque instances (ID 0) count: hair cards are two-sided.
struct SelfInfo
{
	bool valid;
	uint owner;
	bool outerFront;
};

// (S1.3 C4) A probe on RayLib's core (decision 2): row kChar, filter RL_F_AO_PROBE_CHARACTER (its logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_AO_PROBE_CHARACTER
#define RL_ALL_CANDIDATES
#define RL_SIGNATURE bool ProbeCharacter(float3 origin, float3 dir, out uint o_owner, out bool o_front)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN 0.0
#define RL_TMAX 2.0 * kSelfProbe
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK kCharacterMasks
#include "RayLibTrace.inl"

SelfInfo CharacterAt(float3 P, float3 V, float3 N)
{
	SelfInfo s;
	s.valid = false;
	s.owner = 0u;
	s.outerFront = true;
	// Along the view ray from the camera side first (the surface the camera sees), else along the normal (silhouettes, where the
	// traced mesh is off the drawn one sideways).
	if (ProbeCharacter(RayOriginAlong(P, V, kSelfProbe), -V, s.owner, s.outerFront) || ProbeCharacter(RayOriginAlong(P, N, kSelfProbe), -N, s.owner, s.outerFront))
		s.valid = true;
	return s;
}

// (R1) The receiver probe (Visibility.hlsli ReceiverProbe without the surface records): of the character surfaces within a_tol of the pixel, the
// one nearest to it, cut-outs where their alpha test keeps them.
#define RL_ROW kChar
#define RL_FILTER RL_F_FLAT_RECEIVER
#define RL_SIGNATURE bool ReceiverProbe(float3 origin, float3 dir, float a_tol, float a_footprint, out uint o_owner, out bool o_front, out float3 o_hit)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN max(kSelfProbe - a_tol, 0.0)
#define RL_TMAX kSelfProbe + a_tol
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK g_aoCharMask
#include "RayLibTrace.inl"

#if RO_SURFACE_HIT
// (U1-2) The receiving surface's entry (SurfaceHit.hlsli): the character surface records and table with the deformation versions (Backend
// kDynPointCharSurf / kDynPointCharTable: two more ranges of this pass's descriptor table, no root DWORD).
ByteAddressBuffer CharSurface : register(t6);
ByteAddressBuffer CharSurfaceTable : register(t7);
#	include "SurfaceHit.hlsli"
#endif

bool PointInSphere(float3 P, float4 sphere)
{
	const float3 d = P - sphere.xyz;
	return sphere.w > 0.0 && dot(d, d) <= sphere.w * sphere.w;
}

// (47h) Visibility() / ClosestBlocker() against the characters for a pixel that is a character (SelfInfo), over [tStart, tMax] as
// the 47g ray (tStart >= Extra.x, the character TMin). The query starts at 0 so the ray's entries before the TMin are seen too;
// every candidate comes back (forced non-opaque). Rules, as 47g except one: an opaque hit (ID 0) in [tStart, tMax] blocks -- unless it
// is the pixel's own character seen from its inner side and the ray did not enter that character before the TMin (Extra.x): then the
// ray started inside its own traced mesh (the traced copy sits a little off the drawn one) and is leaving it, a false hit. With an
// entry before the TMin it is the far side of a nearby part of the same body (the other leg, an arm), real contact, as in 47g. The
// candidates come in no order, so such inner-side hits wait for the end. Alpha-tested instances as in Visibility / ClosestBlocker.
// (53c) o_own: the blocking hit is on the pixel's own character (the committed hit's key, the own inner-side hit, or, past the alpha
// budget, the candidate it stopped at).
// (S1.3 C3) The loop is RayLib's filter form: row kChar, filter RL_F_AO_CHARACTER_VISIBILITY_SELF (its rule logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_AO_CHARACTER_VISIBILITY_SELF
#define RL_SIGNATURE float CharacterVisibilitySelf(float3 origin, float3 dir, float tStart, float tMax, float footprint, uint flags, SelfInfo self, out float tHit, out bool o_own)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK g_aoCharMask
#include "RayLibTrace.inl"

// (53c) o_own: the nearest blocker is on the pixel's own character (its committed hit's key, or the own inner-side hit).
// (S1.3 C3) The loop is RayLib's filter form: row kChar, filter RL_F_AO_CHARACTER_CLOSEST_SELF (its rule logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_AO_CHARACTER_CLOSEST_SELF
#define RL_SIGNATURE bool CharacterClosestSelf(float3 origin, float3 dir, float tStart, float tMax, float footprint, SelfInfo self, out bool o_hit, out float o_tHit, out bool o_own)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK g_aoCharMask
#include "RayLibTrace.inl"


// One segment [tMin, tMax] of a direction: the scene, then (still open and passing a character's bounds) the characters
// (their ray starts at least Extra.x along). The darker of the two; tHit = where it was blocked. Counts its rays.
// (53c) dyn: the caller passes the flag of the segment's range (dynNear for [0, D]; for [D, L] a local that goes to dynFar, or to the
// one 47n flag without kFlagNearDynamic); with kFlagOwnNotDynamic a block by the pixel's own character does not set it.
float Segment(float3 origin, float3 dir, float tMin, float tMax, float footprint, uint flags, bool characters, SelfInfo self, inout uint rays, out float tHit,
	inout bool dyn)
{
	const bool dynIn = dyn;
	float v = Visibility(origin, dir, tMin, tMax, kSceneMask, footprint, flags, tHit, dyn);
	rays += 1u;
	// (R1) Blocked close to its start: again from the traced surface (RayOrigin.hlsli).
	float3 again;
	[branch] if (g_aoRules && v == 0.0 && !self.valid && WorldRestart(dir, tHit, kSceneMask, again))
	{
		dyn = dynIn;
		v = Visibility(again, dir, tMin, tMax, kSceneMask, footprint, flags, tHit, dyn);
		rays += 1u;
	}
	[branch] if (v > 0.0 && characters && (SphereOnSegment(origin, dir, tMax, C.Spheres[0]) || SphereOnSegment(origin, dir, tMax, C.Spheres[1])))
	{
#if RO_SURFACE_HIT
		const float charTMin = g_roSegArm ? kRaySegTMin : (g_aoRules ? g_aoCharTMin : RayOriginOldCharTMin(C.Extra.x));  // (U2-2) the segment's TMin in its arm
		float tCharacter;
#else
		const float charTMin = g_aoRules ? g_aoCharTMin : RayOriginOldCharTMin(C.Extra.x);  // (R1; A2 RayOriginTable.hlsli: the old rules' row)
		float tCharacter;
#endif
		bool unused = false;
		bool own = false;  // (53c)
#if defined(AO_OWN_SHEER)
		g_aoSheerT = 1.0;  // (fix54m) the own sheer garment's transmittance on this ray (CharacterVisibilitySelf)
#endif
		const float vb = self.valid ? CharacterVisibilitySelf(origin + g_aoCharShift, dir, max(tMin, charTMin), tMax, footprint, flags, self, tCharacter, own) :
		                              Visibility(origin + g_aoCharShift, dir, max(tMin, charTMin), tMax, g_aoCharMask, footprint, flags, tCharacter, unused);
#if defined(AO_OWN_SHEER)
		const float vc = vb * g_aoSheerT;
#else
		const float vc = vb;
#endif
		rays += 1u;
		if (vc < v) {
			v = vc;
			tHit = tCharacter;
		}
		dyn = dyn || (vb < 1.0 && !(own && (flags & kFlagOwnNotDynamic) != 0u));  // (47n) a character blocked it; (53c) not the own one; (fix54m) vb: without the own sheer garment

	}
	return v;
}

// (47j, 47k) Smooth Normals: a direction below the depth normal's plane laid onto it (lifted to 0.02 above it; the 47j mirror is gone
// since 47n: it flipped the directions next to the plane between the two sides of a facet edge). With Ns = Ng nothing changes.
float3 AboveNg(float3 d, float3 Ng, bool a_on)
{
	const float k = dot(d, Ng);
	return (a_on && k < 0.02) ? normalize(d - Ng * (k - 0.02)) : d;
}

// Cosine-weighted direction in the hemisphere around N (T, B: its tangent frame) from two uniform numbers.
float3 CosineDirection(float2 u, float3 T, float3 B, float3 N)
{
	const float r = sqrt(u.x);
	float sn, cs;
	sincos(6.2831853 * u.y, sn, cs);
	return normalize(T * (r * cs) + B * (r * sn) + N * sqrt(saturate(1.0 - u.x)));
}

// (47q) Thread groups of 16 x 8 (one wave of 32 covers 16 x 2 pixels: rays of neighbouring rows stay together) in a swizzled order:
// the groups are walked in vertical strips kTileGroups groups wide (NVIDIA's ThreadGroupTilingX), so groups running at the same time
// trace neighbouring screen areas (shared BVH nodes in the caches). Every pixel is still visited exactly once.
static const uint2 kGroupSize = uint2(16u, 8u);
static const uint kTileGroups = 8u;

uint2 SwizzledGroup(uint2 a_group)
{
	const uint2 grid = (uint2(C.RenderSize.xy) + kGroupSize - 1u) / kGroupSize;
	const uint flat = a_group.y * grid.x + a_group.x;
	const uint perStrip = kTileGroups * grid.y;
	const uint strip = flat / perStrip;
	const uint inStrip = flat - strip * perStrip;
	const uint lastWidth = grid.x - (grid.x / kTileGroups) * kTileGroups;  // the last strip may be narrower
	const uint width = (strip == grid.x / kTileGroups && lastWidth != 0u) ? lastWidth : kTileGroups;
	return uint2(strip * kTileGroups + inStrip % width, inStrip / width);
}

[numthreads(16, 8, 1)] void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
	const int2 p = int2(SwizzledGroup(gid.xy) * kGroupSize + gtid.xy);
	if (any(float2(p) >= C.RenderSize.xy))
		return;
	// (D9-56) The new rules' own variants (RT_NEW_RULES, picked by the Backend when kFlagRayStart is set), as TraceReflectCS: the old variants
	// see none of the new rules' flags (set only with kFlagRayStart: RayTracing.cpp kAOTrace*), the new ones always see kFlagRayStart.
#if defined(RT_NEW_RULES)
	const uint flags = asuint(C.Params.y) | kFlagRayStart;
#else
	const uint flags = asuint(C.Params.y) & ~(kFlagRayStart | kFlagCharTable | kFlagActorMarks);
#endif
	const float depth = abs(DepthMask[p]);
	uint rays = 0u;
	float4 result = float4(1.0, 0.0, 0.4, 1.0);  // (47n) .b: far weight 1 (x 0.4), not traced
	float4 bentResult = float4(0.5, 0.5, 0.5, 0.0);  // (49a) kFlagBent: not traced
	float capT = -1.0;   // (50p) kFlagCaptureHit: the recorded blocker distance (-1 = the pixel was not traced)
	uint capBits = 0u;
#if RO_SURFACE_HIT
	uint aoNoAnswerPixels = 0u;  // (U1-3) this pixel had no answer (RayCounter word 1)
#endif
	[branch] if (depth < 0.999999 && depth > 0.0)
	{
		const float3 P = PositionAt(p, depth);
		const float dist = length(P);
		const bool insideRect = !(P.x < C.Rect.x || P.y < C.Rect.y || P.x > C.Rect.z || P.y > C.Rect.w);
		const float weight = insideRect ? 1.0 - smoothstep(C.Fade.x, C.Fade.y, dist) : 0.0;
		[branch] if (weight > 0.0)
		{
			// Normal from depth: per axis the neighbour with the smaller depth step.
			const int2 maxP = int2(C.RenderSize.xy) - 1;
			const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
			const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
			const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
#if RO_NEW_PATH
			const float3 V = dist > 0.0 ? -P / dist : float3(0, 0, 1);
			const float3 N = RtDepthNormal(P, depth, dl, dr, du, dd, PositionAt(pl, dl), PositionAt(pr, dr), PositionAt(pu, du), PositionAt(pd, dd), V, kRtNormalFlip);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule production variants: the former lines (spec-r1-r2 A13), deleted with the old arm
			const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - PositionAt(pl, dl) : PositionAt(pr, dr) - P;
			const float3 dy = abs(du - depth) < abs(dd - depth) ? P - PositionAt(pu, du) : PositionAt(pd, dd) - P;
			const float3 V = dist > 0.0 ? -P / dist : float3(0, 0, 1);
			float3 N = cross(dy, dx);
			const float nLen = length(N);
			N = nLen > 1e-12 ? N / nLen : V;
			if (dot(N, V) < 0.0)
				N = -N;
#endif

			// Cosine-weighted direction (noise changes every frame; the D3D11 filter averages it).
			const uint frame = uint(C.Params.x);
			// (46y, kFlagHalfFar) The far part on half the pixels (checkerboard, swapped every frame); the others write far weight 0
			// (.b), which the filter's weighted mean already reads as "no far sample here" (as where the near part was blocked).
			// (47q, kFlagQuarterFar) One pixel of each 2x2 block (the down filter's block), a different one every frame (all four in 4
			// frames, in a crossing order); the others write far weight 0 as above. (50q) Moved up from below the ray start (unchanged):
			// the noise needs it.
			const uint quad = (uint(p.x) & 1u) | ((uint(p.y) & 1u) << 1);
			static const uint kQuarterOrder[4] = { 0u, 3u, 1u, 2u };
			const bool farHere = (flags & kFlagQuarterFar) ? quad == kQuarterOrder[frame & 3u] :
			                                               (!(flags & kFlagHalfFar) || (((uint(p.x) + uint(p.y) + frame) & 1u) == 0u));
			// (50q) kFlagNoiseGrid "Broad Term: Noise on the Traced Pixels' Own Grid": the noise's coordinate np. Interleaved gradient noise
			// (Jimenez, "Next Generation Post Processing in Call of Duty: Advanced Warfare", SIGGRAPH 2014) is built so that every 3 x 3
			// neighbourhood of a DENSE pixel grid holds well spread values. Taken at the screen pixel, the far rays of a partial broad rate
			// see it only on their lattice: Half traces the pixels with (x + y + frame) even, a lattice spanned by the steps (1, 1) and
			// (1, -1), along which (u1, u2) move by (-0.135, -0.135) and (+0.246, -0.246) (u2 reads p.yx: both move together), so a region's
			// far rays sample the hemisphere on a coarse clumped grid that drifts with the per-frame offset (capture ao-20261128-212309: a
			// coherent blob holding ~9 frames, repeating every 64). Checkerboard renderers shade the checkerboard as a dense half-resolution
			// target and take screen-space noise in its coordinates (El Mansouri, "Rendering Rainbow Six Siege", GDC 2016; Wihlidal, "4K
			// Checkerboard in Battlefield 1 and Mass Effect Andromeda", GDC 2017); so does this, per frame:
			//   Half:        np = (x >> 1, y): the traced pixel of row y (x = 2k + ((y + frame) & 1)) gets (k, y), a dense grid;
			//   One in four: np = (x >> 1, y >> 1): this frame's traced pixel of each 2 x 2 block, a dense quarter-resolution grid;
			// the other pixels (they trace the near term and the detail rays only) get the same grid moved by half a cell (Half: (0.5, 0);
			// One in four: half a cell along each axis in which their 2 x 2 position differs from the traced one), so every set of pixels
			// traced together is a dense IGN grid of its own. The frame index is unchanged. No flag (Every pixel, or switched off): np = p,
			// bit-identical to 50p. The detail rays' directions derive from (u1, u2) (R2 offsets around the long direction: one pixel's set
			// stays spread) and follow it. The weight's dither (d0, d1 below) keeps the screen pixel: a +-0.5 LSB dither of the distance
			// fade, written on every pixel, not a direction.
			float2 np = float2(p);
			[branch] if (flags & kFlagNoiseGrid)
			{
				[branch] if (flags & kFlagQuarterFar)
				{
					const uint k = quad ^ kQuarterOrder[frame & 3u];  // 0 on this frame's traced pixel of the block
					np = float2(uint2(p) >> 1) + 0.5 * float2(k & 1u, k >> 1);
				}
				else if (flags & kFlagHalfFar)
				{
					np = float2(uint(p.x) >> 1, p.y) + (farHere ? float2(0.0, 0.0) : float2(0.5, 0.0));
				}
			}
			const float u1 = InterleavedGradientNoise(np, frame);
			const float u2 = frac(InterleavedGradientNoise(np.yx + float2(29.0, 61.0), frame * 7u + 3u) + float(frame % 64u) * 0.6180339887);
			// (47j) kFlagSmoothNormals: the hemisphere (every cosine direction, the Fine Detail ones too) is built around the smooth
			// normal Ns (AONormalPrepCS: last frame's G-buffer normal reprojected, already blended toward Ng by its confidence), bent
			// smoothly toward the depth normal N (= Ng) where they disagree; (47k, always since 47n) a direction below the Ng plane is
			// laid onto it and the ray start offsets follow Ns. Off: Ns = Ng (47i exactly).
			float3 Ns = N;
			const bool smoothOn = (flags & kFlagSmoothNormals) != 0u;
			[branch] if (smoothOn)
			{
				const uint packed = asuint(AONormals[p]);
#if RO_NEW_PATH  // (A2) Common/OctNormal.hlsli OctDecodeHalf2 (0 where none)
				const float3 s = OctDecodeHalf2(packed);
				[branch] if (any(s != 0.0))
				{
					const float keep = HR_Agree(0.0, 1.0, s, N, kHRAoKeep);  // (stage C) the one test (54p merge: also in A2's new-path copy)
					const float3 b = lerp(N, s, keep);
					const float bl = length(b);
					Ns = bl > 1e-4 ? b / bl : N;
				}
#else  // the old-rule production variants: the former copy (spec-r1-r2 A13), deleted with the old arm
				[branch] if (packed != 0u)
				{
					const float2 e = (f16tof32(uint2(packed >> 16, packed & 0xFFFFu)) - 0.5) * 4.0;
					float3 s = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
					if (s.z < 0.0)
						s.xy = (1.0 - abs(s.yx)) * float2(s.x >= 0.0 ? 1.0 : -1.0, s.y >= 0.0 ? 1.0 : -1.0);
					const float sl = length(s);
					[branch] if (sl > 1e-4)
					{
						s /= sl;
						const float keep = HR_Agree(0.0, 1.0, s, N, kHRAoKeep);  // (stage C) the one test
						const float3 b = lerp(N, s, keep);
						const float bl = length(b);
						Ns = bl > 1e-4 ? b / bl : N;
					}
				}
#endif
			}
			const float3 helper = abs(Ns.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
			const float3 T = normalize(cross(helper, Ns));
			const float3 B = cross(Ns, T);
			const float3 dir = AboveNg(CosineDirection(float2(u1, u2), T, B, Ns), N, smoothOn);

			const float rayLength = C.Params.z;
			const float bias = RayOriginOldBias(C.Fade.z, C.Fade.w, dist);  // (A2) RayOriginTable.hlsli: AO's old offset (its C.Fade.z + w per unit)
			const float footprint = dist * 2.0 * C.RenderSize.w;  // about a pixel's size there (alpha mip choice)
			const bool firstPerson = (flags & kFlagFirstPerson) != 0u;
			const bool charTable = (flags & kFlagCharTable) != 0u;  // (R2)
			g_aoRules = (flags & kFlagRayStart) != 0u;              // (R1)
#if defined(RT_NEW_RULES)
			g_roFix = ((flags & kFlagRoSheet) != 0u ? kRoFixSheet : 0u) | ((flags & kFlagRoTrust) != 0u ? kRoFixTrust : 0u);  // (fix54m)
#	if defined(RT_ALPHA)
			g_aoSheer = (flags & kFlagOwnSheer) != 0u;
			g_aoSheerStrength = float(flags >> kSheerStrengthShift) * (1.0 / 255.0);
#	endif
#endif
						const bool characters = (flags & kFlagCharacters) && (charTable || !(firstPerson && dist < kRoFirstPersonNear));
			// (47h) Character Self-Occlusion Fix (always, 47n): is this pixel a character (only inside the character bounds)?
			SelfInfo self;
			self.valid = false;
			self.owner = 0u;
			self.outerFront = true;
			[branch] if (characters && (PointInSphere(P, C.Spheres[0]) || PointInSphere(P, C.Spheres[1])))
			{
				[branch] if (!g_aoRules)
				{
					self = CharacterAt(P, V, N);
				}
				rays += 1u;
			}
			// (R1) The start on the surface itself: the traced mesh's point on a character, else the pixel moved by the depth error along Ng (the
			// directions never go below that plane, AboveNg).
			const float depthErr = RayOriginDepthError(dist, length(PositionAt(p, 0.0)));
			const float3 startNew = RayOriginScene(P, N, depthErr);  // (A2) RayOrigin.hlsli
			g_ownP = P;
			g_ownN = N;
			g_roDepthErr = depthErr;
			g_roTracedErr = RayOriginTracedError(dist);
			const bool marked = (flags & kFlagActorMarks) != 0u && (asuint(DepthMask[p]) & 3u) != 0u;
#if RO_SURFACE_HIT
			// (U1-2 / U1-3) With the character table the receiver is the entry's (SurfaceHitAt): the same surface the sun and the lamps start from,
			// or NO ANSWER (an invalid record of anything but a world pixel): nothing is traced, the output carries the no-answer code (below).
			// Table off: the former probe below, as it was (contract E2).
			bool aoMissed = false, aoNoAnswer = false;
			// (U2) The segment's arm (New Rules: Ray Start and Character Table): every AO ray from the ray segment of the pixel's receiving surface
			// (RayOriginTable.hlsli RaySegmentOf): a world pixel's depth point, else the entry's record (SurfaceHit.hlsli RaySurfaceOf). NO ANSWER is its valid bit.
			g_roSegArm = g_aoRules && charTable;
			g_aoSurf = RaySurfaceMake(P, N, depthErr, kRaySurfOpaque);
			SurfaceHit aoHit = SurfaceHitNone();
			[branch] if (g_aoRules && characters && charTable)
			{
				if (firstPerson)
					g_aoCharMask = 0x04u;  // the hidden third-person body is never a receiver
				[branch] if (RayOriginInBounds(P, C.Spheres[0]) || RayOriginInBounds(P, C.Spheres[1]))
				{
					SurfaceProbeNotes notes;
					const SurfaceHit h = SurfaceHitAt(SURFACE_PIXEL_AT(p, depth), firstPerson, (flags & kFlagActorMarks) != 0u, 0.0, notes, rays);  // the pixel as every pass sees it
					self.valid = h.valid;
					self.owner = h.surface & 0xFFFFFFu;
					self.outerFront = (h.surface & kSurfFront) != 0u;
					[branch] if (h.valid)
					{
						g_roRecvId = uint3(h.inst, h.geom, h.prim);
						g_roRecvCard = h.material != 0u;
					}
					aoHit = h;
					aoMissed = h.reason == kSurfMissed;
				}
				// The view model (R2), as it was: "missed" is the entry's verdict alone (kSurfMissed). (U1-3) It keeps its own handling (a world
				// pixel against the other actors), not NO ANSWER.
				const bool viewModel = firstPerson && aoMissed && PointInSphere(P, C.Spheres[0]) && dist < kRoFirstPersonNear;
				g_aoSurf = RaySurfaceOf(aoHit, RaySurfaceKindOf(aoHit, viewModel), aoHit.position, P, N, depthErr);
				aoNoAnswer = !RaySurfaceValid(g_aoSurf);  // (U1-3) no TMin stands in for the missing surface
				g_aoCharMask = viewModel ? 0x04u : kCharacterMasks;
			}
			[branch] if (g_aoRules && characters && !charTable)
#else
			[branch] if (g_aoRules && characters)
#endif
			{
				if (firstPerson && charTable)
					g_aoCharMask = 0x04u;  // the hidden third-person body is never a receiver
				[branch] if (PointInSphere(P, C.Spheres[0]) || PointInSphere(P, C.Spheres[1]))
				{
					const float err = RayOriginTracedError(dist);
#if defined(RT_NEW_RULES)
					const float tol = RayOriginReceiverTolerance(dist, charTable);  // (A2) RayOrigin.hlsli, as Visibility.hlsli ReceiverAt
#else  // dead in the old variants (g_aoRules folds to false); the literal keeps their DXIL byte-identical (spec-r1-r2 A13)
					const float tol = charTable ? 0.75 + depthErr : min(0.75 + 0.002 * dist, 1.75);
#endif
					float3 hit = 0.0;
					self.valid = ReceiverProbe(RayOriginAlong(P, V, kSelfProbe), -V, tol, footprint, self.owner, self.outerFront, hit) ||
					             ReceiverProbe(RayOriginAlong(P, N, kSelfProbe), -N, tol, footprint, self.owner, self.outerFront, hit);
					if (self.valid)
#if defined(RT_NEW_RULES)
						g_aoCharShift = RayOriginProbeHit(hit, N, err) - startNew;  // (A2) RayOrigin.hlsli: the flat start
#else
						g_aoCharShift = hit + N * err - startNew;
#endif
					else if (marked)
#if defined(RT_NEW_RULES)
						g_aoCharTMin = RayOriginCharTMin(kRoRecvMissed);  // (A2) RayOrigin.hlsli
#else
						g_aoCharTMin = kMismatchTMin;
#endif
				}
				const bool viewModel = firstPerson && charTable && !self.valid && marked && PointInSphere(P, C.Spheres[0]) && dist < kRoFirstPersonNear;
				g_aoCharMask = viewModel ? 0x04u : kCharacterMasks;
			}
#if RO_SURFACE_HIT
			[branch] if (aoNoAnswer)
			{
				// (U1-3) NO ANSWER (features\Ray Tracing\Shaders\RayTracing\RTAOCommon.hlsli RawNoAnswer): no ray. g 0 = no ray-traced AO measured here
				// (tile marks, resolve, debug: untraced), b 117 / 255 = a far-only code with far weight 0 (never a sample of the large-scale filter),
				// a 0 (told apart from every traced pixel by it); r = the RT weight this pixel would have had (its distance fade): the composite takes
				// it when the filter filled the pixel from its surface, else SSGI's AO (RTAOCompositeCS). An untraced pixel is (1, 0, 0.4, 1).
				result = float4(weight, 0.0, 117.0 / 255.0, 0.0);
				aoNoAnswerPixels = 1u;
			}
			else
			{
#endif
			// The ray start: the 47g offset along the normal ((47k) the smooth one; Ns = N without data); (47h) at a character pixel up
			// to kSelfGrazeOffset more for a grazing ray.
			const float3 Noff = Ns;
#if RO_SURFACE_HIT
			// (U2) The segment's arm: the start and TMin of the ray segment toward this direction (RayOriginTable.hlsli RaySegmentOf; AO keeps its own
			// directions and ranges: contract U2, AO takes the receiving surface, the start and the TMin only). The scene and the character rays from it.
			RaySegment aoSeg = (RaySegment)0;  // made in the segment's arm only (a switched-off arm makes no segment)
			[branch] if (g_roSegArm)
			{
				aoSeg = RaySegmentOf(g_aoSurf, RayTargetToward(dir, rayLength));
			}
			// (U2-3) No valid segment toward the main direction: it is left out of the estimate (no near, no far sample, no weight).
			const bool aoMainVoid = g_roSegArm && aoSeg.state == kRaySegNone;
			const float3 origin = g_roSegArm ? aoSeg.origin : (g_aoRules ? startNew : RayOriginAlong(P, Noff, bias));  // (A2) RayOriginTable.hlsli (the old rules' offset)
			const float3 origin0 = (self.valid && !g_aoRules) ? RayOriginAlong(P, Noff, bias + kSelfGrazeOffset * (1.0 - abs(dot(Noff, dir)))) : origin;
			const float charTMin = g_roSegArm ? aoSeg.tMin : (g_aoRules ? g_aoCharTMin : RayOriginOldCharTMin(C.Extra.x));  // (R1; A2 RayOriginTable.hlsli: the old rules' row)
#else
			const float3 origin = g_aoRules ? startNew : RayOriginAlong(P, Noff, bias);  // (A2) RayOriginTable.hlsli (the old rules' offset)
			const float3 origin0 = (self.valid && !g_aoRules) ? RayOriginAlong(P, Noff, bias + kSelfGrazeOffset * (1.0 - abs(dot(Noff, dir)))) : origin;
			const float charTMin = g_aoRules ? g_aoCharTMin : RayOriginOldCharTMin(C.Extra.x);  // (R1; A2 RayOriginTable.hlsli: the old rules' row)
#endif
			// (46t) Two scales (always, 47n): the long direction's near and (where that is open) far segment, more near-only directions.
			const float shortLength = clamp(C.Extra.y, 1.0, rayLength);
			// (50q) The lattice test (quad / farHere) is above the noise now.
			float near0 = 1.0;
			float far = 1.0;
			bool traced = false;
			// (47n) a ray of this pixel was blocked by a character or a moving object; (53c) kept per range: nearer than D / in [D, L]
			bool dynNear = false;
			bool dynFar = false;
			// (46y, Single Long Ray: always, 47n) One closest-hit ray over [0, L]: blocked before D = near blocked (no far sample),
			// between D and L = near open and far blocked, nothing = both open: the two segments' result with one ray. The character ray
			// likewise, over [Extra.x, D] when the scene already blocks the far part, else over [Extra.x, L].
#if RO_SURFACE_HIT
			[branch] if (!aoMainVoid && farHere && shortLength < rayLength)
#else
			[branch] if (farHere && shortLength < rayLength)
#endif
			{
				bool sceneHit, charHit = false;
				float tScene, tChar = rayLength;
				bool sceneDyn = false;
				bool complete = ClosestBlocker(origin0, dir, 0.0, rayLength, kSceneMask, footprint, sceneHit, tScene, sceneDyn);
				rays += 1u;
				// (R1) As in Segment.
				float3 again;
				[branch] if (g_aoRules && complete && sceneHit && !self.valid && WorldRestart(dir, tScene, kSceneMask, again))
				{
					sceneDyn = false;
					complete = ClosestBlocker(again, dir, 0.0, rayLength, kSceneMask, footprint, sceneHit, tScene, sceneDyn);
					rays += 1u;
				}
				const bool nearBlockedByScene = sceneHit && tScene < shortLength;
				const float charEnd = sceneHit ? shortLength : rayLength;
				bool charOwn = false;  // (53c)
#if defined(AO_OWN_SHEER)
				g_aoSheerT = 1.0;  // (fix54m) the own sheer garment's transmittance on the character ray below (if it runs)
#endif
				[branch] if (complete && !nearBlockedByScene && characters && (SphereOnSegment(origin0, dir, charEnd, C.Spheres[0]) || SphereOnSegment(origin0, dir, charEnd, C.Spheres[1])))
				{
					bool unused = false;
					complete = self.valid ? CharacterClosestSelf(origin0 + g_aoCharShift, dir, max(0.0, charTMin), charEnd, footprint, self, charHit, tChar, charOwn) :
					                        ClosestBlocker(origin0 + g_aoCharShift, dir, max(0.0, charTMin), charEnd, g_aoCharMask, footprint, charHit, tChar, unused);
					rays += 1u;
				}
				[branch] if (complete)
				{
					const bool nearBlocked = nearBlockedByScene || (charHit && tChar < shortLength);
					near0 = nearBlocked ? 0.0 : 1.0;
#if defined(AO_OWN_SHEER)
					near0 *= g_aoSheerT;  // (fix54m) the own sheer garment lies on the skin: inside the near range
#endif
					far = (!nearBlocked && (sceneHit || charHit)) ? 0.0 : 1.0;
					// (47n) sceneDyn || charHit; (53c) the own character's hit not counted (kFlagOwnNotDynamic) and, with kFlagNearDynamic,
					// each by its own hit distance (off: one flag, kept in dynNear).
					const bool charDyn = charHit && !(charOwn && (flags & kFlagOwnNotDynamic) != 0u);
					[flatten] if (flags & kFlagNearDynamic)
					{
						dynNear = (sceneDyn && tScene < shortLength) || (charDyn && tChar < shortLength);
						dynFar = (sceneDyn && !(tScene < shortLength)) || (charDyn && !(tChar < shortLength));
					}
					else
						dynNear = sceneDyn || charDyn;
					traced = true;
					// (50p) kFlagCaptureHit: the nearer of the scene / character blockers.
					const bool charNearer = charHit && (!sceneHit || tChar < tScene);
					capT = charNearer ? tChar : (sceneHit ? tScene : rayLength);
					capBits = kCapLongRay | (charNearer ? kCapCharacter : 0u);
				}
			}
#if RO_SURFACE_HIT
			[branch] if (!traced && !aoMainVoid)
#else
			[branch] if (!traced)
#endif
			{
				float tNear;
				near0 = Segment(origin0, dir, 0.0, shortLength, footprint, flags, characters, self, rays, tNear, dynNear);
				far = 1.0;
				float tFar = rayLength;
				[branch] if (near0 > 0.0 && shortLength < rayLength && farHere)
				{
					// (53c) The far segment's flag goes to dynFar with kFlagNearDynamic, else to the one flag (dynNear) as 47n.
					bool segDyn = false;
					far = Segment(origin0, dir, shortLength, rayLength, footprint, flags, characters, self, rays, tFar, segDyn);
					dynFar = dynFar || (segDyn && (flags & kFlagNearDynamic) != 0u);
					dynNear = dynNear || (segDyn && (flags & kFlagNearDynamic) == 0u);
				}
				capT = near0 < 1.0 ? tNear : (far < 1.0 ? tFar : rayLength);  // (50p) kFlagCaptureHit
				capBits = kCapSegments;
			}
			capBits |= (farHere ? kCapFarHere : 0u) | (near0 < 1.0 ? kCapNearBlocked : 0u);
			float nearSum = near0;
			float3 bentSum = dir * near0;  // (49a) kFlagBent: open directions (the near segments, as the detail term)
#if RO_SURFACE_HIT
			uint aoValid = aoMainVoid ? 0u : 1u;  // (U2-3) the directions with a valid segment (the estimate's weight)
			[branch] if (aoMainVoid)
			{
				nearSum = 0.0;
				bentSum = 0.0;
			}
#endif
			const uint extra = min(uint(C.Extra.z), kMaxDetailRays);
			[loop] for (uint i = 1u; i <= extra; ++i)
			{
				// Offsets of the R2 sequence: the extra directions stay well spread around the first one.
				const float2 u = frac(float2(u1, u2) + float(i) * float2(0.7548776662, 0.5698402910));
				const float3 dirExtra = AboveNg(CosineDirection(u, T, B, Ns), N, smoothOn);
#if RO_SURFACE_HIT
				float3 originExtra = (self.valid && !g_aoRules) ? RayOriginAlong(P, Noff, bias + kSelfGrazeOffset * (1.0 - abs(dot(Noff, dirExtra)))) : origin;  // (A2) RayOriginTable.hlsli
				[branch] if (g_roSegArm)  // (U2) this direction's own segment; none valid: out of the estimate (U2-3)
				{
					const RaySegment segExtra = RaySegmentOf(g_aoSurf, RayTargetToward(dirExtra, shortLength));
					if (segExtra.state == kRaySegNone)
						continue;
					originExtra = segExtra.origin;
				}
				aoValid += 1u;
#else
				const float3 originExtra = (self.valid && !g_aoRules) ? RayOriginAlong(P, Noff, bias + kSelfGrazeOffset * (1.0 - abs(dot(Noff, dirExtra)))) : origin;  // (A2) RayOriginTable.hlsli
#endif
				float tExtra;
				const float openExtra = Segment(originExtra, dirExtra, 0.0, shortLength, footprint, flags, characters, self, rays, tExtra, dynNear);
				nearSum += openExtra;
				bentSum += dirExtra * openExtra;
			}
#if RO_SURFACE_HIT
			bentResult = float4(saturate(bentSum / float(max(aoValid, 1u)) * 0.5 + 0.5), 1.0);
#else
			bentResult = float4(saturate(bentSum / float(extra + 1u) * 0.5 + 0.5), 1.0);
#endif
			// .b: the far weight x 0.4, + 0.6 for a pixel with a moving occluder (kFlagDynamic; see the top). (53c) kFlagNearDynamic: a pixel
			// flagged only by a hit beyond D gets the far-only code (115 + 24 w) / 255 instead (see the top); off, or a near hit: as 47n.
			const bool dyn = dynNear || dynFar;
			const bool dynamicHere = dyn && (flags & kFlagDynamic) != 0u;
			const bool farOnly = dynamicHere && !dynNear && (flags & kFlagNearDynamic) != 0u;
			capBits |= dyn ? kCapDynamic : 0u;  // (50p) kFlagCaptureHit
#if RO_SURFACE_HIT
			const float farWeight = (farHere && !aoMainVoid) ? near0 : 0.0;
			const float code = farOnly ? (115.0 + 24.0 * farWeight) / 255.0 : farWeight * 0.4 + (dynamicHere ? 0.6 : 0.0);
			result = float4(far, weight, code, nearSum / float(max(aoValid, 1u)));
			[branch] if (aoValid == 0u)
			{
				result = float4(weight, 0.0, 117.0 / 255.0, 0.0);  // (U2-3) no valid sample at the pixel: RTAO's no-answer code (RTAOCommon.hlsli RawNoAnswer)
				bentResult = float4(0.5, 0.5, 0.5, 0.0);
			}
#else
			const float farWeight = farHere ? near0 : 0.0;
			const float code = farOnly ? (115.0 + 24.0 * farWeight) / 255.0 : farWeight * 0.4 + (dynamicHere ? 0.6 : 0.0);
			result = float4(far, weight, code, nearSum / float(extra + 1u));
#endif
			// (47h) RGBA8 output: the weight's distance fade gets a +-0.5 LSB triangular dither (two uniform numbers), only inside
			// the fade (exactly 0 and 1 stay exact).
			[branch] if ((flags & kFlagDither8) && result.g > 0.0 && result.g < 1.0)
			{
				const float d0 = InterleavedGradientNoise(float2(p) + float2(47.0, 17.0), frame);
				const float d1 = InterleavedGradientNoise(float2(p.yx) + float2(5.0, 91.0), frame * 3u + 1u);
				result.g = saturate(result.g + (d0 + d1 - 1.0) * (0.5 / 255.0));
			}
#if RO_SURFACE_HIT
			}
#endif
		}
	}
	AOOut[p] = result;
	[branch] if (flags & kFlagCaptureHit)
	{
		// (50p) Capture RTAO Frames: the blocker record instead of the bent normal (see kFlagCaptureHit).
		const uint q = capT >= 0.0 ? uint(round(saturate(capT / max(C.Params.z, 1e-3)) * 65535.0)) : 65535u;
		AOBentOut[p] = float4(float(q >> 8) / 255.0, float(q & 0xFFu) / 255.0, float(capBits) / 255.0, capT >= 0.0 ? 1.0 : 0.0);
	}
	else if (flags & kFlagBent)
		AOBentOut[p] = bentResult;
	// One atomic per wave.
	const uint waveRays = WaveActiveSum(rays);
	if (WaveIsFirstLane() && waveRays > 0u) {
		uint previous;
		RayCounter.InterlockedAdd(0, waveRays, previous);
	}
#if RO_SURFACE_HIT
	const uint waveNoAnswer = WaveActiveSum(aoNoAnswerPixels);  // (U1-3) RayCounter word 1: pixels without an answer (Backend aoNoAnswerPerFrame)
	if (WaveIsFirstLane() && waveNoAnswer > 0u) {
		uint previousNoAnswer;
		RayCounter.InterlockedAdd(4u, waveNoAnswer, previousNoAnswer);
	}
	RO_SEG_COUNTERS_FLUSH(RayCounter, 2u);  // (U2-3) RayCounter words 2 - 6: the ray segment's counters (Backend kAoSegWord)
#endif
}
