// (46b) Ray-traced point-light shadows, inline RayQuery (DXR 1.1), cs_6_5.
//
// Runs on Ray Tracing's own D3D12 queue right after the sun trace, in the same command list and against
// the same TLAS (compiled at build time like TraceShadowsCS, see CMakeLists.txt). Per 8x8 group the
// shadow sources (RayTracing/PointLights.h, at most 64, one bit each) whose sphere reaches the group's
// surfaces are found first; per pixel the K sources that light it most (attenuation x N.L x intensity,
// as Lighting.hlsl attenuates them) are picked and one ray is traced toward a point on each source's
// small emitter sphere (soft edges, cleaned by PointDenoiseCS). Sources under Extra.x of the pixel's
// total point light are not traced.
//
// Inputs: t0 TLAS, t1 DepthMask (|value| = depth after the prepass, see PrepareCS), t2 this frame's sun trace, t3 the sources.
// Sun gate: at a sunlit pixel a point light under Extra.z of the sun's light there is not traced (its shadow would not
// show): in daylight only the surroundings of strong fixtures are traced.
// Outputs (R8G8B8A8_UNORM, shared with D3D11), per slot s = 0..3 (slots past K are empty; (48c) unless Extra Lights Where Crowded
// traced a rank there, kFlagExtra):
//   PLVis[s]: 1 = lit; < 1 = blocked, the value is sqrt(blocker distance / light distance) * 254/255
//             (the denoiser's penumbra width); (49m) with kFlagSoftCut the fractional encoding (see kFlagSoftCut);
//   PLIdx[s]: byte = source slot + 1 (0 = empty slot), bit 7 of byte s = bit s of the pixel's candidate
//             count (0..15, the debug view). (46y) The count has 3 bits (bytes 0-2, 0..7); bit 7 of byte 3 = the visible
//             surface is a ray-traced caster (kFlagRtSurface; Screen-Space Shadows for Non-RT Casters, SSPLS.hlsli).
// Positions are camera-relative (the TLAS is built around the same camera position).
//
// Rays: the scene (instance mask 0x01, every opaque instance) and, when characters are in the TLAS, a
// second ray against them (masks 0x06, TMin = Bias.z against their own coarse polygons, as the sun's).
// Non-opaque (alpha-tested) instances are culled: leaves and cut-outs cast no point-light shadow in 46b.
// (46c) With RT_ALPHA (interiors) they are tested against their cut-out instead (Window Shadows Ultimate's
// window masks: the window pattern of its beams), at most kAlphaCandidateBudget candidates per ray.
// The ray ends the source's clearance short of the light: the light's own fixture (lantern frame,
// brazier bowl, the torch in a hand) does not shadow it.
// (46c) Spot sources (the engine's spot shadow lights indoors): only surfaces inside the cone are candidates,
// weighted like the engine's spot mask (1 - (tan angle / tan half width)^falloff). Window beams (Window Shadows
// Ultimate's huge spots far outside the windows): no attenuation in the ranking, no clearance, and the ray stops
// where it leaves the captured interior (Rect xy, Bounds z): nothing beyond it is in the scene.
// (46x) Direct fill lights (the floor patch of a light shaft): ranked as the point light they are, but aimed at the window
// spot above them (kSourceAim: rays like a window beam's), or with their own emitter radius (kSourceEmitter). Room-bound
// lights (kSourceRoomBox) are not ranked at pixels outside their rooms' box.

struct PLConstants
{
	row_major float4x4 InvViewProj;  // FrameBuffer::CameraViewProjInverse (jittered, as the shadow mask used)
	float4 RenderSize;               // xy render size, zw 1 / size
	float4 Rect;                     // camera-relative xy min / max of the traced area
	float4 Params;                   // x sources to scan, y frame, z flags (asuint), w K (1..4)
	float4 Bias;                     // x constant ray offset, y per unit of distance, z character ray TMin, w emitter radius
	float4 Extra;                    // x least share of the pixel's point light that is traced, y least absolute contribution,
	                                 // z least share of the sun's light at a sunlit pixel (the sun gate), (46q) w carrier clearance
	                                 // (units; (47n) always >= 0: the 46p "never tests its carrier" path is gone)
	float4 Spheres[2];               // character bounds (camera-relative xyz, radius; 0 = none): [0] the player, [1] the others
	float4 Sun;                      // xyz to the sun (world axes), w its strength (brightest channel; 0 = no sun gate)
	float4 Bounds;                   // (46c) x / y camera-relative z min / max of the interior, z ray margin past it,
	                                 // (46o) w tan of the window beams' angular size (half angle; 0 = 46n: the emitter sphere)
};

struct PLSource
{
	float4 PosRadius;  // camera-relative position, radius
	float4 Atten;      // inverse radius, ISL fade zone, ISL size bias, intensity
	float4 Spot;       // (46c) spot: direction (light to surface, world axes), tan of the larger half width
	uint4 Info;        // flags, clearance (float bits), (46c) spot falloff exponent (float bits), (46e) carrier key (0 = none)
};

ConstantBuffer<PLConstants> C : register(b0);
RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float> DepthMask : register(t1);
Texture2D<unorm float4> SunVisibility : register(t2);  // this frame's sun trace (.x: 1 lit, 0 shadow)
StructuredBuffer<PLSource> Sources : register(t3);
#include "RayLibFamilies.hlsli"  // (R6) the family header record (kFamHeaderRecord), the band functions
#include "../../../../package/Shaders/Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test
RWTexture2D<unorm float4> PLVis : register(u0);
RWTexture2D<unorm float4> PLIdx : register(u1);
RWByteAddressBuffer RayCounter : register(u2);  // rays traced (monotonic, read back for the F7 trace)
// (S3.1a C4 / C5) Unanswered-light counters (RayLibCover.hlsli RL_UNANSWERED_ADD; only the count variants and the cover build): RayCounter
// words 56 + site. Sites: 0 N1 pixels (inside the rectangle, no source reaches the pixel), 1 N2 pairs (sources reaching the pixel with
// no slot ray), 2 N3 pixels (with the remainder on: sources without a slot reach the pixel, no remainder sample), 3 N8 water pairs (water
// pixels traced from the water surface x their lights in slots 4 - 5 or without a slot), 4 N8 water pixels not traced, 5 hair pixels with
// an unanswered field (TraceHairCS, the proxy), 6 unanswered hair fields, 7 N12 pixels whose character rays the first-person cut drops.
#define RL_UNANSWERED_BUF RayCounter
#define RL_UNANSWERED_BASE 56u
// (47i) "Point Light Shadows on Water" (kFlagWater): last frame's water, as the distance from the camera of the water surface
// seen at each pixel (0 = no water in front of the opaque surface there; RayTracing/WaterPrepCS.hlsl after the water draws).
// The water point is rebuilt along this frame's view ray at that distance, and the pixel's own traced sources (PLIdx, same
// slots) are traced again from it into PLWaterVis; the Water shader uses it only where its fragment lies at that distance
// (RTPointShadows::GetWater), so the point traced is the fragment itself.
Texture2D<float> WaterDist : register(t7);
RWTexture2D<unorm float4> PLWaterVis : register(u3);
Texture2D<unorm float4> PLIdxPrev : register(t8);  // (47z) last frame's PLIdx (kFlagStickyReproject)
// (48a) Lights per pixel above 4 (kFlagWide, K 5 - 6): slots 4 and 5 in a second texture, x / y = source + 1 of slot 4 / 5 (plain
// bytes, no count or caster bits), z / w = their PLVis values. Not touched (and not allocated: null views) while K <= 4.
RWTexture2D<unorm float4> PLWide : register(u4);
Texture2D<unorm float4> PLWidePrev : register(t9);  // (48a) last frame's PLWide (kFlagStickyReproject with kFlagWidePrev)
// (50b) Blue-Noise Sampling (kFlagBlueNoise): Skylighting's spatiotemporal blue noise, RGBA8, 64 slices of 128 x 128 (the DDS data as it is).
ByteAddressBuffer BlueNoise : register(t10);
// (50l) Stable Light Choice: Same Surface Only (kFlagStickySameSurface): the last traced frame's DepthMask (|value| = depth), render size.
Texture2D<float> DepthPrev : register(t11);
// (50n) Remainder Ray (kFlagRemainder): the remainder sample per pixel (see kFlagRemainder). Not touched (a null view) without the flag.
RWTexture2D<unorm float4> PLRem : register(u5);
// (R6, spec-r6-r8 2.3 / 2.4) New Rules: Light Selection: each slot's band weight w (6 x 5 bits: round(w x 31) at bits 5k), read by PointResolveCS
// (V = w V_slot + (1 - w) R). Written only while the header record carries kFamLightSelection (a null view otherwise).
RWTexture2D<uint> PLBand : register(u9);
// (53v) Own Body: Smooth-Surface Ray Start (kBody2Smooth): the merged characters' surface records (SkinSurfaceCS: 24 bytes per triangle) and
// this frame's table (uint2 entries: [0] = first character TLAS instance, character instances; then per character instance (first member
// entry, members; 0xFFFFFFFF = none); then per member geometry (first record, triangles; 0 = none)). Null views read 0: no record.
ByteAddressBuffer CharSurface : register(t12);
ByteAddressBuffer CharSurfaceTable : register(t13);
#if defined(PL_DEBUG)
// (53z) The diagnostics variant (Ray Tracing > Diagnostics: Characters: Shadow Blockers, the Ray Probe): this same trace with an output path
// (DebugTools.hlsli): t14 the part-class table, u6 the per-pixel record, u7 the probe record (point table, Backend kDynDbg*).
#	define DBG_TABLE_REG t14
#	define DBG_PIXEL_REG u6
#	define DBG_PROBE_REG u7
#	include "DebugTools.hlsli"
static bool g_dbgProbePx = false;  // this thread is the probe pixel
// The probe record's per-light words (RayProbe.h ProbeLight).
static const uint kPLStatusTraced = 1u, kPLStatusSkip = 2u, kPLStatusInto = 4u, kPLStatusOwn = 8u, kPLStatusCloth = 16u, kPLStatusBody = 32u,
				  kPLStatusSmoothOwn = 64u, kPLStatusBeam = 128u, kPLStatusCharTest = 256u, kPLStatusCharCulled = 512u, kPLStatusOwnLight = 1024u,
				  kPLStatusBelowSmooth = 2048u, kPLStatusSmoothRay = 4096u, kPLStatusBlocked = 8192u, kPLStatusCut = 16384u, kPLStatusFirst = 32768u,
				  kPLStatusBelowTested = 65536u,  // (53ac) a sample below the smooth surface tested from the smooth start anyway (kBody2NoGate)
				  kPLStatusShadeOffset = 131072u,  // (53ai) Own Body: Shading Offset scaled this sample (word 50: the factor)
				  kPLStatusSoftTerm = 262144u;     // (54n D1) Soft Terminator on Characters scaled this sample (word 51: the factor; 52 / 53 the smooth / shading N.L)
void DbgLightStore(uint a_word, uint a_value)
{
	if (g_dbgLight < kProbeLights)
		DbgProbe.Store((kProbeLightBase + g_dbgLight * kProbeLightWords + a_word) * 4u, a_value);
}
void DbgLightStore3(uint a_word, float3 a_value)
{
	if (g_dbgLight < kProbeLights)
		DbgProbe.Store3((kProbeLightBase + g_dbgLight * kProbeLightWords + a_word) * 4u, asuint(a_value));
}
void DbgLightOr(uint a_bits)
{
	if (g_dbgLight < kProbeLights) {
		const uint a = (kProbeLightBase + g_dbgLight * kProbeLightWords + 1u) * 4u;
		DbgProbe.Store(a, DbgProbe.Load(a) | a_bits);
	}
}
void DbgHeaderStore(uint a_word, uint a_value)
{
	if (g_dbgProbePx)
		DbgProbe.Store(a_word * 4u, a_value);
}
void DbgHeaderStore3(uint a_word, float3 a_value)
{
	if (g_dbgProbePx)
		DbgProbe.Store3(a_word * 4u, asuint(a_value));
}
// (53ac) Visibility.hlsli's hooks: the probe's receiver record of the smooth start (53v words 55 - 86) and the 53ac rule name.
#	define VIS_DBG_SMOOTH(lift, hitP, n0, n1, n2, bary, ns) \
		DbgHeaderStore(55u, asuint(lift));                     \
		DbgHeaderStore3(56u, hitP);                            \
		DbgHeaderStore3(72u, n0);                              \
		DbgHeaderStore3(75u, n1);                              \
		DbgHeaderStore3(78u, n2);                              \
		DbgHeaderStore3(81u, bary);                            \
		DbgHeaderStore3(84u, ns)
#	define VIS_RULE_OWNTRI_INSIDE kRuleOwnTriInside
#	define VIS_RULE_NEAR kRuleNear  // (53ai)
#	define VIS_RULE_SKIN_MAP kRuleSkinMap  // (54p item 5)
#	define VIS_RULE_SKIN_FADE kRuleSkinFade  // (V1 F2)
#else
#	define DBG_CAND(q, verdict, rule)
#	define DBG_AFTER(q, logOpaque)
#	define DBG_RAY(kind)
#	define DBG_ALPHA(a, thr)
#endif
// (S1.3 C0) Replay-only coverage counters (tools\screfrender\s13-definitions.md S13.3; empty unless RT_POLICY_COVER): the debug probe record's
// register (u7, the point table's kDynDbgProbe range; also TraceHairCS), DbgProbe itself in the debug variants. Rows: slot 2 (the default),
// remainder 3, water 4, near-skip 11; TraceHairCS sets 5 (hair) / 1 (the hair-pass sun ray).
#if defined(PL_DEBUG)
#	define RL_COVER_BUF DbgProbe
#endif
#define RL_COVER_REG u7
#ifndef RL_COVER_DEFAULT_ROW
#	define RL_COVER_DEFAULT_ROW 2u
#endif
#include "RayLibCover.hlsli"

static const uint kFlagCharacters = 1u;   // characters are in the TLAS: the character ray
static const uint kFlagFirstPerson = 2u;  // no character ray for pixels near the camera
static const uint kFlagCharCull = 4u;     // the character ray only where the segment passes a character's bounds
static const uint kFlagSticky = 8u;          // (46g) last frame's sources of the pixel rank x kStickyBonus and pass at half the share cut
// (46g) Window beam rays cull triangles facing the ray start (the room shell from inside). (47q) Always (Window Beam Culling has been fixed
// at "Faces Toward the Room" since 47m): the flag (16) and the cull-back flag (32, gone in 47n) are no more.
#include "RayLibConstants.hlsli"  // (A2 r9) the shared kernel constants: one definition each
static const uint kFlagRtSurface = 64u;      // (46y) probe whether the visible surface is a traced caster (PLIdx.w bit 7)
static const uint kFlagWater = 128u;         // (47i) trace the pixel's sources from last frame's water surface too (PLWaterVis)
static const uint kFlagSunProbe = 256u;      // (47q) with kFlagRtSurface: the sun pass's probe (SunVisibility.w) where it made one ((47r) both variants)
// (47w) Adaptive skip: per slot of an engine shadow-map light (kSourceNative), the pixels it lights (contribution above the pixel's cut,
// or traced there) and of those the pixels whose top K do not hold it (they get no traced shadow), into RayCounter from kCoverageWordBase.
static const uint kFlagCoverage = 512u;
// (47x) Trace Lights on Curved Surfaces Reliably: the ranking (and the coverage count) take a normal fitted over the 1- and 2-pixel
// neighbours and a wrapped facing term (N.L > -kRankWrap, weight (N.L + w) / (1 + w)): faceted skin and hair, whose depth normal turns
// away from a light the smooth shading normal is still lit by, rank that light (47w: the 1-pixel depth normal, N.L > 0).
static const uint kFlagCurvedRanking = 1024u;
static const float kRankWrap = 0.4;
// (47x) Close-Contact Shadows on Characters: the character ray's TMin is kRoOldCloseContactTMin instead of Bias.z (6), rising back to Bias.z
// where the light grazes the ranking normal (N.L 0.3 -> 0: the terminator, where facets of the body itself would shadow it).
static const uint kFlagCloseContact = 2048u;
#if defined(PL_NEARSKIP)
// (50i) Capture-only variant (Point Lights > Diagnostics > Capture Shadow Pipeline Frames; the normal variants are compiled without it): per
// pixel and slot, was this frame's ray lit only because the character ray ignored a character hit nearer than its TMin (charTMin)? The
// unblocked character ray is tested again from min(kRoOldCloseContactTMin, Bias.z) to charTMin. Written to RayCounter (Backend binds a larger
// copy of the counter buffer for these frames) from word kNearSkipWordBase: one word per pixel, (frame & 0xFFFF) << 16 | slot bits.
static const uint kNearSkipWordBase = 384u;  // Backend kPointCounterWords
static bool g_nearSkip = false;
#endif
// (47z) Window Beams: Respect Their Range: a window beam ranks 0 past its radius (PosRadius.w; the per-group sphere test already used it, so
// whole 8x8 tiles gained / lost a full-strength beam: stair steps in the candidate / traced-light regions) and stays out of the share
// cut's total (its full strength pushed the pixel's other lights under the minimum share). The coverage count takes the same Contribution.
static const uint kFlagBeamRange = 4096u;
// (47z) Stable Light Choice When the Camera Moves: the sticky sources are last frame's at the pixel this surface had last frame (camera
// reprojection: Sources[kReprojectRecord] holds the matrix, rows in PosRadius / Atten / Spot / Info), read from a copy of last frame's
// PLIdx (PLIdxPrev, made before this dispatch: PLIdx itself may already hold this frame's value at another pixel). 47y: the same pixel.
static const uint kFlagStickyReproject = 8192u;
// (48a) Lights per pixel 5 - 6: slots 4 and 5 go to PLWide (u4); kFlagWidePrev: PLWide (and its copy PLWidePrev) holds last frame's slots
// 4 - 5 (last frame's trace was wide too), else they count as empty for the sticky bonus and the churn.
static const uint kFlagWide = 16384u;
static const uint kFlagWidePrev = 32768u;
// (48a) Window Beams: Smooth Edges: a window beam's disc sample is a static per-pixel pattern (IGN on swapped axes, offsets the denoiser's
// rotation never takes) stepped per frame along the R2 sequence (47z: IGN slid diagonally every frame, the same IGN that rotates the
// denoiser's taps: the lit / blocked pattern along an edge travelled across the screen); a beam ray from a surface facing away from it
// (depth normal) counts as blocked at once (it enters the surface it starts on: beam rays cull front faces, the character ray skips its
// first 6 units, so thin parts and back faces came out lit).
static const uint kFlagBeamSmooth = 65536u;
// (48c) Extra Lights Where Crowded (K < 6): the top 6 are ranked; ranks K..5 are traced as well, into slots K..5 (4 - 5 in PLWide, only with
// kFlagWide), but only where that light holds at least kExtraShare of the pixel's point light (the share cut's total), or half of it where
// the pixel traced the light last frame (no flipping at the threshold). Off: exactly 48b (the ranking stops at K).
static const uint kFlagExtra = 131072u;
static const float kExtraShare = 0.07;
// (48k) Point Lights: Noise Fix, the trace's two parts (off: exactly 48j).
// kFlagNoiseDecorrelate "Decorrelated Sampling": every slot's disc sample comes from BeamSample (the 48a beam pattern: static per pixel, stepped
// along R2 per frame), not from IGN(p, frame), the same IGN that rotated the denoiser's taps (the filter's tap set was a fixed function of the
// pixel's own sample: a regular dotted lattice survived the denoiser). The water rays keep n0 / n1.
// kFlagNoiseDarkSide "Consistent Dark Side": a ray toward a point light whose direction the pixel's ranking normal (NRank: the smoothed one with
// Trace Lights on Curved Surfaces Reliably, else the depth normal) faces away from counts as blocked at once, but only on a traced caster (the
// surface probe: kFlagRtSurface's result, else one probe ray per such pixel): a closed traced object facing away from the light is in its own
// shadow; before, the ray from P + N x bias sometimes slipped past the grazing facets (lit specks, a saw-tooth along the terminator). Surfaces
// the rays do not see (grass, culled leaves) keep their rays: no wrongly darkened backlit cut-outs. Not for beam-like sources (Beam Smooth).
static const uint kFlagNoiseDecorrelate = 262144u;
static const uint kFlagNoiseDarkSide = 524288u;
// (49m) "Dark Side Test: Tolerant" (with kFlagNoiseDarkSide; Point Lights > Advanced): the 48k test above decided per depth facet (NRank:
// 1- and 2-pixel fits) at N.L = 0 exactly, so on a faceted body lit at a grazing angle (a torch beside a character) every facet tilted a few
// degrees away became a hard 0 next to lit facets: a mosaic of dark islands on skin and cloth while the smooth shading normal is still lit.
// Tolerant: the normal is the mean of the 1-, 2-, 4- and 8-pixel fits (those within 60 degrees of the 1-pixel one), and a sample counts as
// blocked without a ray only below N.L = -margin, margin = kDarkMarginBase + kDarkMarginSpread x the largest angle (radians) between those
// fits (a faceted / curved spot gets more slack), at most kDarkMarginMax. True back faces (well past the terminator) stay in their own
// shadow as in 48k; in the band between, rays are traced (the character ray skips its first 6 units there).
static const uint kFlagDarkTolerant = 1048576u;
static const float kDarkMarginBase = 0.12;
static const float kDarkMarginSpread = 1.0;
static const float kDarkMarginMax = 0.35;
// (49m) "Grazing-Angle Offset": where a light grazes the surface the ray start moves out further: the scene ray's normal offset x (1 + the
// grazing share, saturate(1 - N.L / kGrazeStart): up to 2x at N.L <= 0), and with Close-Contact Shadows the character ray's TMin is
// kRoOldCloseContactTMin / N.L (clamped to [kRoOldCloseContactTMin, Bias.z]) instead of the 47x linear ramp: a mismatch d between the raster and the traced
// surface along the normal is crossed after d / N.L along the ray (47x: 2 units down to N.L = 0.3, so a 1-unit mismatch shadowed a body lit at
// N.L 0.3 - 0.5). Off: exactly 49j.
static const uint kFlagGrazeOffset = 2097152u;
static const float kGrazeStart = 0.5;
// (50b) 4194304u was (49m) "Smooth Shadow Edges (extra rays)" (3 more rays from sub-pixel positions at sharp edges): deleted; (53r) kFlagBodyBeam.
// (49m) "Soft Hand-Off for Weak Lights": a light traced only just above its cut (the share cut / absolute minimum / sun gate, or the 7 % of an
// extra rank) has its shadow faded in: full only from kSoftCutRange x that cut up; at the cut it is lit, as on the untraced side next to it.
static const uint kFlagSoftCut = 8388608u;
// (50b) "Blue-Noise Sampling": every point slot's disc sample (u.x radius, u.y angle) from the spatiotemporal blue noise (the vec3 STBN's first two
// numbers: blue noise as a pair, in space and over its 64 frames), the texel at the pixel shifted per slot (decorrelated slots), the slice
// = the frame. Replaces the R2 / beam patterns for the point rays (the water rays keep theirs). Off: exactly as before.
static const uint kFlagBlueNoise = 16777216u;
// (50e) "RR: White-Noise Sampling" (only set while the point lights take the DLSS RR route): every point slot's disc sample from an
// independent hash of (pixel, frame, slot, source): white noise, no screen-space pattern and nothing shared between lights, as Ray
// Reconstruction asks of its input. Takes precedence over kFlagBlueNoise. Off: exactly as before.
static const uint kFlagWhiteNoise = 33554432u;
// (50k) "Window Beams: No Soft Hand-Off" (with kFlagSoftCut): window-beam slots keep their full shadow (fade 1). Off: exactly as before.
static const uint kFlagBeamNoSoftCut = 67108864u;
// (50n) 134217728u was (50l) "Weak-Light Cut: Hysteresis at the Floor" (the user saw no effect): deleted (the sticky floors equal the new ones);
// (53r) kFlagBodyLamp.
// (50l) "Stable Light Choice: Same Surface Only" (kFlagStickySameSurface, with kFlagStickyReproject): last frame's sources at the reprojected
// pixel count as sticky only when that pixel showed this surface last frame: last frame's depth there (DepthPrev, t11: a copy of the last
// traced frame's DepthMask) taken to that camera's view depth through rows 2 / 3 of the reprojection record (z = p22 + p23 / w) must match the
// reprojected w within 2 % + 8 units (the denoiser's history test). Else no sticky bonus there (47z inherited another surface's sources, with
// the x 1.5 rank bonus and the half cut, where a turning third-person camera uncovered this surface). Off: exactly as before.
static const uint kFlagStickySameSurface = 268435456u;
// (50n) "Memoryless Per-Pixel Choice (GPU)" (kFlagMemoryless): the per-pixel set depends only on this frame's geometry and light data (research
// Option 2; RTG1 ch. 13 moves hysteresis from the output to the cost, ReSTIR / MegaLights keep history only in the sampling probability): no
// sticky x kStickyBonus rank bonus, no half share cut for last frame's sources, no half extra-rank share for a light traced here last frame
// (equal contributions: the lower source id wins, as the strict comparison of the insertion already does -- not a history tie-break, which
// would bring back the history dependence exactly at the near-tie pixels), and the sun gate takes a spatially filtered sun visibility
// (FilteredSunVisibility: this frame's sun rays over a 5 x 5 footprint on the same surface) instead of the pixel's own binary sun ray. Off:
// exactly as before (kFlagSticky decides).
static const uint kFlagMemoryless = 536870912u;
// (50n) "Remainder Ray (Ratio Estimator)" (kFlagRemainder): Heitz, Hill & McGuire, "Combining Analytic Direct Illumination and Stochastic
// Shadows" (I3D 2018). Every source that lights the pixel (Contribution > 0) and holds no slot of the pixel -- ranks past K, lights under the
// share cut / absolute minimum, extra ranks under their share -- forms the remainder group R (engine shadow-map lights and spots excluded: their
// fallback is the engine's shadow map, never "no shadow"). One more ray per pixel goes to ONE light j of R picked with p_j = C_j / sum_R C (the
// ranking's contribution, CDF walk over the tile mask); its visibility V_j (0 / 1) is an unbiased estimate of the group's shadow ratio
// E[V_j] = sum_R C_i V_i / sum_R C_i. Written to PLRem (u5): x V_j (1 = lit), y 1 = R is not empty (a sample was taken), z an 8-bit hash of the
// pixel's traced set (R's composition: the denoiser's same-group test), w the blocked ray's sqrt(blocker distance / light distance) (1 = lit).
// The remainder denoiser (PointRemainderCS) denoises x per pixel.
// The slots' Soft Hand-Off is off with it: a light under the cut is no longer "no shadow" but part of R (the hand-over is mean-preserving).
// Where sum_R C is under the absolute minimum / the sun gate (the whole group invisible by the per-light rule) no sample is taken (y = 0).
static const uint kFlagRemainder = 1073741824u;
static const float kSoftCutRange = 1.5;
// (49m) Encoding with kFlagSoftCut (PointDenoiseCS kPLFlagFractional): 255 = lit; 128..254 = partly lit, (b - 128) / 126 the
// lit fraction (no blocker distance); 0..127 = blocked, b / 127 = sqrt(blocker distance / light distance). Without them: as before.
// (53r) "No Patches on Bodies" (Point Light Shadows page; both with kFlagSoftCut, whose fractional encoding carries their partial shadows).
// A body pixel = character skin: DepthMask's lowest mantissa bit, set by PrepareCS RT_BODY_MARK from last frame's G-buffer masks (Lighting's
// SSS + SKIN output) reprojected with last frame's motion -- no ray, so it holds when Characters is Shadow map too. On a body pixel the facing
// tests use bodyN (the mean of the 1- / 2- / 4- / 8-pixel depth fits, Dark Side Test: Tolerant's normal) and bodyMargin (its margin), and the
// character ray ignores the receiving character's own instances where the sample faces away: an own-body hit shadows by
// smoothstep(kBodySelfStart, kBodySelfFull, bodyN . L) (none on the dark side, full from N.L 0.25 up: the arm on the torso stays), other actors
// and the scene as before. Skin's dark-side light (Advanced Skin transmission over the whole back hemisphere, vanilla soft lighting down to
// N.L = -fSubSurfaceLightRolloff) is multiplied by this visibility: the own body is exactly the blocker that term fakes light through.
// kFlagBodyBeam "Window Light: No Patches on Bodies": a beam / aimed-fill sample on a body pixel is blocked without a ray only on a true back
// face, faded in over kBodyBackFade below N.L = -bodyMargin (48a: the 1-pixel normal at 0, a ragged facet mosaic on skin, and that with no
// instance at all); in the band it is traced. Static surfaces keep 48a exactly (their back faces must not light up through culled faces).
// kFlagBodyLamp "Lamp Light: No Patches on Bodies": the ranking, the remainder and the coverage count take bodyN with a facing wrap of 1
// (kBodyRankWrap: every light Lighting lights skin with, the transmission reaching N.L = -1), the engine shadow-map lights and spots (no remainder
// fallback) rank first in a pixel-independent order (their intensity) and skip the cuts, so a body's slots for them are the same on every pixel
// (no RT / shadow-map seam), the rest is ranked as before and covered by the remainder; the Consistent Dark Side block is replaced by the
// own-body rule above. Off (each): exactly 53q.
static const uint kFlagBodyBeam = 4194304u;
static const uint kFlagBodyLamp = 134217728u;
static const float kBodyBackFade = 0.25;
static const float kBodySelfStart = 0.0;
static const float kBodySelfFull = 0.25;
static const float kBodyRankWrap = 1.0;
static const float kBodyFirst = 1.0e30;  // the rank value of a first-ranked light (x 1 + intensity / 1000, capped)
// (53t) Characters' RT shadows without the shadow-terminator problem: a second flag word, Params.x bits 8 and up (Params.x = the sources to
// scan + 256 x these flags; all off = 53s's value, scan <= 64). Each needs a 53r rule (kFlagBodyBeam for beam-like samples, kFlagBodyLamp for
// the others); off (each) = 53s.
// kBody2Side "Own Body: Only Outside Hits Shadow" (item 1): an own-body hit on a body pixel is judged by the side of the triangle it hits, not
// by the 53r facing smoothstep. The receiver probe's hit is the body's outer side seen from outside, so its CandidateTriangleFrontFace() is
// the outer side's (the character instances have identity rotations, the skinning puts every shape in world axes: one winding per body; no
// instance flag flips it). Outer side hit = the ray enters a part of the body from outside: it blocks, at any facing (the chin over the neck,
// the breast over the belly, the arm on the torso). Inner side hit after an entry = the ray leaving the body it entered (it started into the
// surface: the terminator, the dark side): ignored. Inner side hit with no entry before it (an open garment's underside, a ray that started
// inside after a skinning mismatch) and alpha-tested parts (two-sided cards: the side means nothing) keep the 53r facing rule; so does every
// inner side hit while item 2 is off (an entry before the TMin may then be a part in close contact). The own-body query starts at 0 (the
// entries before the character TMin are seen); other actors still count from the TMin.
// (53v) kBody2Smooth "Own Body: Smooth-Surface Ray Start" (replaces 53t item 2, the receiving facet's plane cut, which took the 1-pixel depth
// normal: blocky patches on the backs of the thighs, notches when off; Hanika 2021 "Hacking the Shadow Terminator", RTG II ch. 4): the
// receiver probe's triangle (instance / geometry / primitive, barycentrics) gives its record (t12 via the table t13, SkinSurfaceCS: the
// corners' skinned vertex normals and tangent-plane heights); the own-body ray starts at the shading point lifted onto the smooth surface
// (P' = P_hit - sum b_i min(0, dot(P_hit - p_i, n_i)) n_i) plus kBodySmoothEps along the interpolated normal Ns, the receiving triangle itself
// skipped. An own-body hit counts only while the sample is above that smooth surface (Ns . dir >= 0: below it the smooth body is entered at once,
// the lighting's soft term shades it), then by item 1's sides (outer: blocks at any facing, from t = 0: contact shadows; inner after an entry:
// ignored; inner without one: the 53r facing rule). Other actors, the receiver's alpha-tested parts and the scene keep the old ray (P + N x
// offset, the character TMin). No record (a shape without normals, a held BLAS, no surface buffer): the 53u own-body ray (item 2 off).
// (53v) kBody2OnBody "No Shadow Ghost Next to Bodies" (item 6): the body rules only where the pixel lies on a character: with characters in the
// BVH the receiver probe must find one within kBodyOnTolBase + kBodyOnTolPerUnit x distance of the pixel (along the view ray, else along the
// normal), probed before the ranking (a wall pixel the reprojected / dilated skin mark spilled onto -- the body passing 2 - 10 units in front of it
// -- found the body through the normal probe: natives ranked first and the character's own-body rules on the wall, a band following her
// silhouette); without characters in the BVH, PrepareCS's tight mark alone (BodyParams.y).
// kBody2NoBack "Window Light on Skin: No Ray-less Dark Side" (item 3): no back-face fade (53r bodyBack, made from the depth-fit normal: its
// stripes) on body pixels: the dark side is Lighting's own N.L / soft term, the rays decide the rest (item 1: the own body does not block them).
// kBody2Cloth "Hair and Clothing: Same as Skin" (item 4): a pixel the skin mark does not cover (hair, clothing, armour) inside a traced
// character's bounds whose receiver probe finds a character takes the body rules too: no 1-pixel-normal into-surface block (48a beams, the
// Consistent Dark Side for the others), the own-body rules of items 1 - 2 (the 53r rule if both are off). Needs the character in the BVH (the
// probe); with Characters = Shadow map nothing changes.
static const uint kBody2Side = 1u;
static const uint kBody2Smooth = 2u;  // (53v) was (53t) kBody2Terminator
static const uint kBody2NoBack = 4u;
static const uint kBody2Cloth = 8u;
static const uint kBody2OnBody = 16u;  // (53v)
// (53v) Debug view "Point Lights: Character Smooth Normal" (RayTracing::DebugView::PLCharNormal): on character pixels (the skin mark or a
// hair / clothing candidate the receiver probe confirms) PLVis = a normal as colour (n x 0.5 + 0.5, camera-relative world axes), PLIdx all
// 0xFF (source 127: no light, the denoisers' debug branch shows PLVis there); 16-pixel columns alternate between the skinned smooth normal at
// the receiver probe's hit (Ns; magenta = a character but no surface record) and the depth-fit normal the 53r rules used (bodyN).
static const uint kBody2DebugNormal = 32u;
// (53w) kBody2ClothMark "Hair and Clothing: Works With Characters on Shadow Map": PrepareCS wrote the actor mark into DepthMask bit 1 (Lighting's
// G-buffer masks .y = 0.5 on a character's non-skin draws, reprojected and dilated as the skin mark, the 53v tight rules included). Without
// characters in the BVH a marked pixel is an item-4 candidate (kBody2Cloth): the body rules (no 1-pixel-normal into-surface block, no 48a
// beam block past the margin, no Consistent Dark Side), with no receiver probe (nothing to probe; recv stays unknown, so the own-body ray
// rules never run). With characters in the BVH: unchanged (the 53t probe decides).
static const uint kBody2ClothMark = 64u;
// (53ac) The shared Visibility rules (Visibility.hlsli; RayTracing "Shared Visibility Rules" master switch and its items; each off = 53aa):
// kBody2NoGate "Own Body: Tested Below the Smooth Surface Too" (audit #8a): the own body is tested from the smooth start for every sample, not only
//   while Ns . dir >= 0 (53v left samples below the smooth surface to the lighting's soft term: the dark side came out lit, the probes' rule 8).
// kBody2OwnTriSide "Own Body: Receiving Triangle by Its Side" (#6): the receiving triangle blocks when met from outside (kVisOwnTriSide).
// kBody2HairCaster "Own Hair Casts Like Any Caster" (#10): on an opaque body receiver the own alpha-tested parts are judged by the smooth-start
//   ray (TMin 0, footprint mip, committed; kVisHairCaster) -- without a smooth start by the raw ray from TMin 0, committed; never the facing
//   weight. Hair / clothing receivers (no opaque receiver) keep 53aa (hair own rays are a later package).
// kBody2WaterTMin0 "Water: Characters From the Surface" (#5): the water rays' character TMin is 0 (a water point is never a character).
static const uint kBody2NoGate = 128u;
static const uint kBody2OwnTriSide = 256u;
static const uint kBody2HairCaster = 512u;
static const uint kBody2WaterTMin0 = 1024u;
// (53af) Under kBody2HairCaster (each off = 53ae): A. Not on the Pixel's Own Card (a receiver whose probe hit lies
// kVisRecvOnCard behind the pixel keeps hairMode 0), B. Hair Only (non-hair own cut-outs keep 53aa), C. Partial Transmission (stochastic alpha on own hair hits).
static const uint kBody2HairOnCard = 2048u;
static const uint kBody2HairOnly = 4096u;
static const uint kBody2HairStoch = 8192u;
// (53ai) Under the master Reference Rules (Debug); skin receivers (bodyRule) with a smooth start only (each off = 53af):
// kBody2NearRelease "Own Body: Facet-Scale Hits Ignored" (kVisNearRelease in OwnBodySmooth);
// kBody2ShadeOffset "Own Body: Shading Offset" (Cycles shift_cos_in folded into the sample's visibility: Visibility.hlsli VisShadingOffset).
// C++ packs bodyRules x 256 into a float (Params.x): bits up to 32768 stay exact (2^24), no room for more.
static const uint kBody2NearRelease = 16384u;
static const uint kBody2ShadeOffset = 32768u;
// (53al) Params.w above K (bits 0 - 2): Hair Shadow Density (the density x 255 in bits 5 - 12) and Own Clothing Cut-outs: Average Coverage
// (Visibility.hlsli g_visHairDensity / g_visClothCov; RayTracing.cpp kPointParamHairDensity / kPointParamClothCov). Both off = a16af90db.
static const uint kParamHairDensity = 8u;
static const uint kParamClothCov = 16u;
static bool g_clothOnSmooth = false;  // (53al) this sample's smooth-start ray tests the own clothing cut-outs (BlockedBody leaves them to it)
// (53ao) Other Actors: No Character TMin (Params.w bit 13 = 8192): g_tminKey = the receiving character at this pixel (its key: only its own
// instances keep the character ray's TMin; 0: a world surface, none keeps it; kTMinAll: unknown -- every character keeps it, as before). Set once
// per pixel in main from the receiver probe; SlotRay then tests the skipped near range against the others (Visibility.hlsli VisNearOthers).
static const uint kParamOtherTMin0 = 8192u;
// (53ax) Params.w bit 14: deterministic transmittance for the coverage candidates (Visibility.hlsli g_visTransmit; off = "Clothing and Hair
// Shadows: Stochastic (Old)", the 53al coin flip); bits 15 - 22: Own Clothing Cut-outs: Shadow Strength x 255 (g_visClothStrength).
static const uint kParamTransmit = 16384u;
static const uint kParamClothStrengthShift = 15u;
static bool g_visTransmitOn = false;  // set once in main; SlotRay arms g_visTransmit around its rays only
// (53ax) Params.w bit 23: Direct Fills: Own-Body Shadow Toward the Lamp (SlotRay aimLamp; RayTracing.cpp kPointParamAimOwnLamp).
static const uint kParamAimOwnLamp = 8388608u;
static bool g_aimOwnLamp = false;
static uint g_cntBudgetRays = 0u;  // (53az) this pixel's samples whose rays went past the cut-out budget
// (53ay) Params.y = the frame (0 - 1023) + 1024 x the "Own Body Shadows: 53ay Rules" word (Visibility.hlsli g_visAy; 5 bits, exact in a float).
uint PLFrame()
{
	return uint(C.Params.y) & 1023u;
}
static const uint kTMinAll = 0xFFFFFFFFu;
static uint g_tminKey = 0xFFFFFFFFu;
static const float kClothBoundsMargin = 8.0;  // (item 4) the character spheres grown by this much for the probe test
static const uint kAyBodyWord = 10u;   // (53ay) RayCounter words: [10] body receivers, [11] of which found by this frame's probe alone
static const uint kAzHairBudgetWord = 12u;  // (53az) RayCounter words: [12] hair-pass rays past the cut-out budget (TraceHairCS),
static const uint kAzBudgetWord = 13u;      //   [13] point samples past it, [14] unreadable cut-out records met (point + hair pass)
static const uint kAzUnreadWord = 14u;
static const uint kAyAddedWord = 11u;
static const uint kTracedPixelWord = 3u;     // (48c) RayCounter words: [3] pixels with a traced light ((50f) every trace),
static const uint kExtraPixelWord = 4u;      //   [4] of which with at least one extra rank traced,
static const uint kExtraWideWantWord = 5u;   //   [5] pixels where an extra rank 4 - 5 passed its cut (traced, or not for want of PLWide)
static const uint kReprojectRecord = 64u;  // Backend kPointReprojectRecord
static const uint kSunOutProbed = 64u, kSunOutRtSurfaceRaw = 128u;  // TraceShadowsCS kOutProbed / kOutRtSurfaceRaw
static const float kStickyBonus = 1.5;
static const uint kChurnWord = 1u;           // (46g) RayCounter words: [1] pixels whose source set changed
static const uint kWaterRayWord = 2u;        // (47j) RayCounter word [2]: the rays traced from the water surface (also in [0])
static const uint kBeamWordBase = 64u;       // ... from 64: per slot, sampled beam cone pixels traced / blocked
static const uint kCoverageWordBase = 256u;  // (47w) ... from 256: per slot, lit pixels / of which not in the pixel's top K (Backend kPointCoverageBase)
static const uint kSourceNative = 4u;  // (47w) RayTracingPointLights::kSourceNative: holds an engine shadow-map light
static const uint kSourceEmitter = 128u;   // (46x) Spot.w = this source's emitter radius
// (50a) RayTracingPointLights::kSourceFill: a Soft fill light (Lights Without a Visible Flame), with kSourceEmitter (Spot.w = its emitter
// radius, up to ~320 units). Its disc is clamped per pixel to kFillDiscFraction x the receiver-light distance: every disc point is then
// within atan(0.5) = 26.6 degrees of the light's centre seen from the receiver, so a receiver facing the light at N.L >= 0.45 never aims a
// sample behind its own plane (and a receiver closer than the radius does not sample the far side of the disc around itself).
static const uint kSourceFill = 512u;
static const float kFillDiscFraction = 0.5;
// (53p) RayTracingPointLights::kSourceWindowFill (a window fill traced soft: the displacement count, words 6 / 7). 2048u: (53p) kSourceShaft
// (Light Shafts: Soft), deleted in 53r.
static const uint kSourceWindowFill = 1024u;
static const uint kWindowPixelWord = 6u;     // (53p) RayCounter words: [6] pixels with a window fill traced, [7] of which it displaced a non-window light
static const uint kWindowDisplaceWord = 7u;
// (53s) Merge Far Lights: Not Through Walls (RayTracingPointLights::Selector::PairRecords): the first 8 x 8 group's threads each answer one
// wall test before their pixel work: Sources[kPairRecordBase + gi] = PosRadius (one light, camera-relative; w its clearance), Atten (the
// other light; w its clearance), Info.x = token (0 = none). The ray between them, each end its clearance short of its light, against the
// static scene (kSceneMask, cut-outs culled in every variant): RayCounter word kPairWordBase + gi = token << 2 | (2 blocked, 1 open).
static const uint kPairRecordBase = 65u;  // Backend kPointPairRecord
static const uint kPairRecords = 64u;     // Backend kPointPairs
static const uint kPairWordBase = 192u;   // Backend kPointPairWordBase
// (53am) "Window Beams: Softness From the Opening" (kFlagBeamOpening; RayTracing BeamOpening.h). The sky seen through a beam's opening is its
// emitter: a beam source with kSourceOpening has an opening record at Sources[kOpeningRecordBase + its slot] (PosRadius: the opening's centre,
// camera-relative, w its equivalent radius sqrt(area / pi); Atten.xyz: the opening plane's normal toward the room = the spot direction). Per
// receiver the beam's cone (around the direction to the light, as before) takes the opening's solid angle: tan = R_eq x sqrt(cos gamma) / r
// (OpeningTan), at least Bounds.w (the slider), at most kOpenTanMax. With the flag every soft beam-like sample encodes its blocker distance x
// (its tan / kOpenTanMax) (the denoisers get PLExtra.w = kOpenTanMax, so their penumbra width = blocker distance x the sample's own tan).
// The probe: groups (1, 0) and (2, 0) answer Sources[kOpeningProbeBase + j] (see OpeningProbe), 64 rays each, into counter words
// kOpeningWordBase + j x kOpeningWordsPerProbe (token, then three 10-bit ray codes per word). Off: no record read, no probe (53ai exactly).
static const uint kFlagBeamOpening = 16u;
static const uint kSourceOpening = 2048u;            // RayTracingPointLights::kSourceOpening
static const uint kOpeningProbeBase = 129u;          // Backend kPointOpeningProbeRecord
static const uint kOpeningProbeSlots = 2u;           // BeamOpening kProbeSlots
static const uint kOpeningRecordBase = 131u;         // Backend kPointOpeningRecord (+ the source's slot)
static const uint kOpeningWordBase = 10u;            // BeamOpening kWordBase (free counter words 10 - 63; 8 / 9 = TraceHairCS kHairRayWord / kHairPixelWord)
static const uint kOpeningWordsPerProbe = 23u;       // BeamOpening kWordsPerProbe
static const float kOpenTanMax = 0.36397023;         // BeamOpening kTanMax (tan 20 deg)

// (53q) Steady Light Shadows (RayTracingPointLights::kSourceStrengthShift / kSourceKeepShift): Info.x bits 24 - 31 = (1 - strength) x 255
// (0 = full strength, as 53p: B1 a source fading in / out, B2 the distance band), bits 16 - 23 = Screen Space Point Light Shadows' ray as a
// share of the light distance. A blocker within that share keeps its full shadow (SSPLS shows it once the source is gone / before it comes),
// the rest of the shadow is scaled by the strength: vis' = lerp(1, vis, strength).
float SourceStrength(PLSource a_src, bool a_blocked, float a_tHit, float a_len)
{
	const uint weak = a_src.Info.x >> 24u;
	if (weak == 0u)
		return 1.0;
	if (a_blocked && a_tHit < float((a_src.Info.x >> 16u) & 0xFFu) * (1.0 / 255.0) * a_len)
		return 1.0;
	return 1.0 - float(weak) * (1.0 / 255.0);
}

/// The emitter disc radius of a source seen from a receiver at distance a_len0 (49j and earlier: the same expression without the fill clamp).
/// (53am) a_beamTan: a soft beam's cone tan (BeamTan: Bounds.w, or the opening's).
float SourceEmitter(PLSource src, bool isAim, bool softBeam, float len0, float a_beamTan)
{
	float emitter = softBeam ? len0 * a_beamTan : (((src.Info.x & kSourceEmitter) && !isAim) ? src.Spot.w : C.Bias.w);
	[branch] if ((src.Info.x & kSourceFill) && !isAim && !softBeam)
		emitter = min(emitter, kFillDiscFraction * len0);
	return emitter;
}

/// (53am) A beam-like source's cone tan at receiver P: Bounds.w (the slider), or with Softness From the Opening (kFlagBeamOpening and the
/// source's kSourceOpening) its opening's equal-solid-angle cone (BeamOpening.h PixelTan: same expression), at least Bounds.w, at most
/// kOpenTanMax. o_opening: the source has an opening this frame.
float BeamTan(PLSource a_src, uint a_slot, float3 a_P, uint a_flags, out bool o_opening)
{
	o_opening = (a_flags & kFlagBeamOpening) != 0u && (a_src.Info.x & kSourceOpening) != 0u;
	float t = C.Bounds.w;
	[branch] if (o_opening)
	{
		const PLSource o = Sources[kOpeningRecordBase + a_slot];
		const float3 d = a_P - o.PosRadius.xyz;
		const float r = length(d);
		const float cg = dot(o.Atten.xyz, d) / max(r, 1e-3);
		const float tOpen = cg > 0.0 ? o.PosRadius.w * sqrt(cg) / max(r, 1.0) : 0.0;
		t = min(max(t, tOpen), kOpenTanMax);
	}
	return t;
}
// (46o) Soft window beams: their blocked samples encode sqrt(blocker distance / kBeamBlockerRange) instead of the ratio to the
// (far away) light; PointDenoiseCS turns it into the penumbra width blocker distance x tan(angle). Same constant there.
static const float kBeamBlockerRange = 2048.0;

#if defined(RT_ALPHA)
// (46c) Alpha-tested instances (instance ID = 1 + record), as TraceShadowsCS RT_ALPHA: a candidate blocks when the
// alpha of its texture at the hit passes the shape's test.
static const uint kAlphaCandidateBudget = 24u;  // per ray; past it the ray counts as blocked (bounded cost)
static bool g_alphaUnread = false;  // (53az) AlphaBlocks met no readable record (set by it, read by Visibility.hlsli VisCutBlocks / VisOwnCutBlocks)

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

StructuredBuffer<AlphaInfo> AlphaInfos : register(t4);
StructuredBuffer<uint2> AlphaUVs : register(t5);  // (47q) per triangle: (uv0, uv1), (uv2, vertex alpha 0 | 1 << 8 | 2 << 16, 8 bits each)
Texture2DArray<float> AlphaLayers : register(t6);
Texture2D<float4> AlphaTextures[kAlphaTextureSlots] : register(t0, space1);
SamplerState AlphaSampler : register(s0);

// (S1.3 C1) The cut-out test is RayLib's (RayLibAlpha.hlsli), with the point rule: a 256-texel floor (coarser mips average a window's
// lattice away), the copy layers at mip 0, unreadable records counted (g_alphaUnread), the debug hook, and the coverage form.
#define RL_ALPHA_MIN_TEXELS 256.0
#define RL_ALPHA_UNREAD g_alphaUnread = true
#define RL_ALPHA_DBG(a, thr) DBG_ALPHA(a, thr)
#define RL_ALPHA_COVERAGE
#include "RayLibAlpha.hlsli"
#else
static bool g_rlR7Limit = false;  // (R7) no cut-outs tested in this variant
#endif

#if defined(RT_NEW_RULES) || defined(PL_DEBUG)
// (fix54m F4) "New Rules: Ray Start: Smooth Start on World Surfaces" (RayOrigin.hlsli RoSmoothStart): the world surface records and this frame's
// per-instance index (WorldSurfaceLayout.h; Backend kDynWorldSurf / kDynWorldSurfIndex, null views read 0: no record).
ByteAddressBuffer WorldSurf : register(t15);
ByteAddressBuffer WorldSurfIndex : register(t16);
#	define RO_WORLD_SURF
#endif
// (53ac) The shared character / surface visibility rules (receiver probe, smooth start, own-body verdict).
#if defined(RT_NEW_RULES) || defined(PL_DEBUG)
#	define VIS_SKIN_MAP  // (54p item 5) Skin Facing From the Normal Map (Visibility.hlsli): the new-rules and debug variants only
#endif
#define VIS_REF_NORMAL_REGISTER u10  // (U3-3) Visibility.hlsli ReferenceNormalStore: this table's view (Backend kDynPointRefNormal; null unless the point trace writes it)
#define VIS_SURF_ID_REGISTER u11     // (F2-D) Visibility.hlsli SurfaceIdentityStore: this table's view (Backend kDynPointSurfId; null unless the point trace writes it)
#include "Visibility.hlsli"
#if defined(RT_NEW_RULES) || defined(PL_DEBUG)
// (54n D1) "New Rules: Ray Start: Soft Terminator on Characters (Chiang 2019)": the shading normal (Backend kDynAONormal, point table offset 8: RTAO's
// normal prep, packed; a null view reads 0: none). Read once per pixel in main into g_shadeN.
Texture2D<float> ShadeNormal : register(t17);
#endif
static float3 g_shadeN = float3(0.0, 0.0, 0.0);  // (54n D1) this pixel's shading normal (0 = none / not read)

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

// (48a, kFlagBeamSmooth; (48k) kFlagNoiseDecorrelate: every slot) The window beams' disc sample: a static spatial pattern (IGN with swapped axes plus an offset whose x / y differ, so
// it never equals the denoiser's IGN(p, frame), which slides both axes equally) plus the frame times the 2D R2 step; slot k a further
// fixed offset. u.x: radius (sqrt), u.y: angle.
float2 BeamSample(float2 p, uint frame, uint k)
{
	const float a = frac(52.9829189 * frac(dot(p + float2(17.0, 41.0), float2(0.00583715, 0.06711056))));
	const float b = frac(52.9829189 * frac(dot(p + float2(83.0, 29.0), float2(0.06711056, 0.00583715))));
	const float f = float(frame);
	return frac(float2(a, b) + f * float2(0.7548776662, 0.5698402910) + float(k) * float2(0.4142135624, 0.7320508076));
}

// (50b) kFlagBlueNoise: the disc sample from the blue noise (t10).
float2 BlueNoiseSample(uint2 p, uint frame, uint k)
{
	const uint2 t = (p + uint2(37u, 71u) * k) & 127u;
	const uint word = BlueNoise.Load(((((frame & 63u) << 7u) + t.y) << 7u | t.x) << 2u);
	return (float2(word & 0xFFu, (word >> 8u) & 0xFFu) + 0.5) * (1.0 / 256.0);
}

// (50e) kFlagWhiteNoise: PCG hash chain (Jarzynski / Olano 2020, as PointDenoiseV2CS's) over pixel, frame, slot and source; two
// independent 24-bit numbers.
uint PcgHash(uint a_v)
{
	const uint state = a_v * 747796405u + 2891336453u;
	const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}
float2 WhiteNoiseSample(uint2 p, uint frame, uint k, uint source)
{
	const uint h = PcgHash(p.x ^ PcgHash(p.y ^ PcgHash(frame ^ PcgHash(k * 131u + source * 7919u + 0x9E3779B9u))));
	const uint h2 = PcgHash(h ^ 0x85EBCA6Bu);
	return float2(float(h >> 8u), float(h2 >> 8u)) * (1.0 / 16777216.0);
}

// (50n) Remainder Ray: the light-selection number (one per pixel and frame), independent of every slot's disc sample: the blue noise's third
// channel at its own texel shift (k = 7) with kFlagBlueNoise, else a PCG hash of (pixel, frame) of its own.
float RemainderPick(uint2 p, uint frame, bool blueNoise)
{
	float u;
	[branch] if (blueNoise)
	{
		const uint2 t = (p + uint2(37u, 71u) * 7u) & 127u;
		const uint word = BlueNoise.Load(((((frame & 63u) << 7u) + t.y) << 7u | t.x) << 2u);
		u = (float((word >> 16u) & 0xFFu) + 0.5) * (1.0 / 256.0);
	}
	else
	{
		u = float(PcgHash(p.x ^ PcgHash(p.y ^ PcgHash(frame ^ 0x6A09E667u))) >> 8u) * (1.0 / 16777216.0);
	}
	return u;
}

// Lighting.hlsl's attenuation (InverseSquareLighting::GetAttenuation, or 1 - (d / r)^2).
float Attenuation(PLSource s, float d)
{
	if (d >= s.PosRadius.w)
		return 0.0;
	[branch] if (s.Info.x & kSourceISL)
	{
		const float t = saturate((s.PosRadius.w - d) * s.Atten.y);
		return kScaledUnitsSq / (d * d + s.Atten.z) * t * t * (3.0 - 2.0 * t);
	}
	const float f = d * s.Atten.x;
	return 1.0 - f * f;
}

// (46c) Spot sources: the share of the light the engine's spot mask lets through at P (0 outside the cone).
float SpotFactor(PLSource s, float3 P)
{
	[branch] if (!(s.Info.x & kSourceSpot))
		return 1.0;
	const float3 v = P - s.PosRadius.xyz;
	const float len = length(v);
	const float c = len > 1e-3 ? dot(v / len, s.Spot.xyz) : 0.0;
	if (c <= 1e-4)
		return 0.0;
	const float tanAngle = sqrt(saturate(1.0 - c * c)) / c;
	const float r = tanAngle / max(s.Spot.w, 1e-4);
	if (r >= 1.0)
		return 0.0;
	return saturate(1.0 - pow(max(r, 1e-6), max(asfloat(s.Info.z), 0.01)));
}

// The ranking's contribution of a source at P (normal N): attenuation x N.L x intensity x the spot's cone; 0 = it does not light P
// (outside its rooms' box, facing away, out of range or outside the cone). (47w) Shared by the ranking and the coverage count.
// (47x) a_wrap > 0 (Curved Surfaces): facing away only below N.L = -a_wrap, the N.L term wrapped; a_wrap = 0: exactly 47w.
float Contribution(PLSource src, float3 P, float3 N, float a_wrap)
{
	// (46x) A room-bound light (Light Limit Fix lights only the geometry of its rooms): not ranked outside its rooms' box.
	[branch] if (src.Info.x & kSourceRoomBox)
	{
		const uint3 b = asuint(src.Spot.xyz);
		const float3 lo = float3(f16tof32(b.x), f16tof32(b.x >> 16), f16tof32(b.y));
		const float3 hi = float3(f16tof32(b.y >> 16), f16tof32(b.z), f16tof32(b.z >> 16));
		if (any(P < lo) || any(P > hi))
			return 0.0;
	}
	const float3 toLight = src.PosRadius.xyz - P;
	const float d = length(toLight);
	const float ndl = d > 1e-3 ? dot(N, toLight / d) : 0.0;
	if (ndl <= -a_wrap)
		return 0.0;
	const float facing = a_wrap > 0.0 ? (ndl + a_wrap) / (1.0 + a_wrap) : ndl;
	// (46c) Window beams: the sun through a window, no fall-off with distance; spots: inside their cone only.
	// (47z, kFlagBeamRange) ... but nothing past the beam's radius (the engine's spot does not light there either).
	const bool beam = (src.Info.x & kSourceBeam) != 0u;
	if (beam && (asuint(C.Params.z) & kFlagBeamRange) && d >= src.PosRadius.w)
		return 0.0;
	const float atten = beam ? 1.0 : Attenuation(src, d);
	return src.Atten.w * atten * facing * SpotFactor(src, P);
}

/// (R6 fix 54m, New Rules: Light Selection: Shading Weights) The light's unshadowed shading term as Lighting has it (N.L x attenuation x cone,
/// no ranking wrap), from its ranking value a_contribution (> 0) made with a_rankN / a_rankW: the same attenuation and cone, the facing swapped.
/// Heitz, Hill & McGuire (I3D 2018): the ratio estimator's weights must be the unshadowed term it multiplies, else R is the visibility of
/// another weighting (grazing / back-facing lights, more often blocked, weigh too much: recesses too dark). a_N: the depth normal (the kernel
/// has no normal map; Lighting's normal-mapped N.L averages to it over the filter).
float ShadingFromContribution(PLSource src, float3 P, float a_contribution, float3 a_rankN, float a_rankW, float3 a_N)
{
	const float3 toLight = src.PosRadius.xyz - P;
	const float d = length(toLight);
	if (d <= 1e-3 || a_contribution <= 0.0)
		return 0.0;
	const float3 L = toLight / d;
	const float ndl = dot(a_N, L);
	if (ndl <= 0.0)
		return 0.0;
	const float rankNdl = dot(a_rankN, L);
	const float rankFacing = a_rankW > 0.0 ? (rankNdl + a_rankW) / (1.0 + a_rankW) : rankNdl;
	return rankFacing > 1e-6 ? a_contribution * (ndl / rankFacing) : 0.0;
}

// (46c) Distance along dir from origin to where the ray leaves the interior box (Rect xy, Bounds xy as z).
float ExitDistance(float3 origin, float3 dir)
{
	const float3 lo = float3(C.Rect.x, C.Rect.y, C.Bounds.x);
	const float3 hi = float3(C.Rect.z, C.Rect.w, C.Bounds.y);
	float tExit = 1e30;
	[unroll] for (uint a = 0u; a < 3u; ++a)
	{
		if (dir[a] > 1e-6)
			tExit = min(tExit, (hi[a] - origin[a]) / dir[a]);
		else if (dir[a] < -1e-6)
			tExit = min(tExit, (lo[a] - origin[a]) / dir[a]);
	}
	return max(tExit, 0.0) + C.Bounds.z;
}

// (S1.3 C2) The point trace's scene / plain character ray is RayLib's row kPointSlot (RayLib.hlsli; generated by RayLibTrace.inl): cut-outs
// by Visibility.hlsli (VisCutBlocks; past the budget VisBudgetBlocks); constant footprint; without RT_ALPHA cut-outs culled. kPointRemainder,
// kPointWater and the hair pass's scene rays (kHair, kSunForward) call the same function with their own masks, flags and origins.
#include "RayLib.hlsli"
#define RL_ROW kPointSlot
#define RL_SIGNATURE bool Blocked(float3 origin, float3 dir, float tMax, uint mask, float tMin, float footprint, uint rayFlags, out float tHit)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_FLAGS rayFlags
#define RL_MASK mask
#define RL_FOOTPRINT footprint
#define RL_AFTER_TRACE RL_COVER_EVENT_IF((mask & 0x06u) != 0u, 5u, 0u);
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
#	define RL_LOCALS VisSheet sheet = VisSheetNew();  // (54e)
// (54e) Hair Density Counted Once (hair records only; the scene's cut-outs never match).
#	define RL_ON_CANDIDATE                                                                                                         \
		RL_COVER_EVENT_IF((mask & 0x06u) != 0u, 5u, 1u);                                                                          \
		if (VisLayerSkip(sheet, q.CandidateInstanceID(), q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT())) { \
			DBG_CAND(q, kVerdictRejected, kRuleAlpha);                                                                            \
			continue;                                                                                                             \
		}
#else
#	define RL_ON_CANDIDATE RL_COVER_EVENT_IF((mask & 0x06u) != 0u, 5u, 1u); RO_SHEET_SKIP(q)  // (fix54m F2)
#endif
#define RL_ON_COMMIT DBG_CAND(q, kVerdictCommitted, kRuleNone);
#define RL_ON_REJECT DBG_CAND(q, kVerdictRejected, kRuleAlpha);
#define RL_EPILOGUE                                   \
	RL_COVER_COMMIT_IF((mask & 0x06u) != 0u, q, 5u); \
	DBG_AFTER(q, true);                               \
	tHit = q.CommittedRayT();                         \
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"

// (46e) The character ray of a light a character carries (an NPC's torch): that character's instances (their
// InstanceContributionToHitGroupIndex = its key, Backend) are not tested. Every candidate comes back (forced
// non-opaque); the opaque instances (ID 0) block as usual, the alpha-tested ones are tested against their cut-out
// (RT_ALPHA) or ignored (without it they are culled in Blocked() too).
// (46q) Carrier Casts Shadows from Its Own Light (always, 47n): the carrier's own instances do block, but only where the ray
// meets them before ownerTMax (farther than the carrier clearance from the light): the hand and arm holding the torch do not.
// (S1.3 C3) The loop is RayLib's filter form: row kChar, filter RL_F_BLOCKED_EXCEPT (its rule logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_BLOCKED_EXCEPT
#define RL_SIGNATURE bool BlockedExcept(float3 origin, float3 dir, float tMax, uint mask, float tMin, float footprint, uint owner, float ownerTMax, out float tHit)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#include "RayLibTrace.inl"

// (53r) No Patches on Bodies: the character ray of a body pixel. As BlockedExcept (owner: a carried light's carrier, 0 = none, its rule
// first), and the receiving character's own instances (key receiver) never block: o_selfT = their nearest blocking hit (-1 = none), which
// the caller weighs by the sample's facing. Other actors block as usual.
// (53t) a_rules: kBody2Side (0 = 53s exactly). receiverCode: the key (low 24 bits) and the outer side's front-face value (kBodyFrontKnown /
// kBodyOuterFront). (53v) The 53t plane rule (item 2) is gone: this is 53t with item 2 off. a_smoothOwn: the receiver's opaque triangles are
// judged by the smooth-start ray (OwnBodySmooth) and skipped here (its alpha-tested parts keep the 53r rule here).
// (53ac) a_hairMode (kBody2HairCaster, opaque body receivers only): the receiver's own alpha-tested parts -- 0: the 53r rule (53aa); 1: ordinary
// casters of this ray from t = 0 (no smooth start: alpha test, committed); 2: left to the smooth-start ray (it tests them: kVisHairCaster).
// (53af) a_hairRules (with a_hairMode != 0): kVisHairOnly (B: non-hair own cut-outs take the 53aa path below), kVisHairStoch (C: stochastic alpha); 0 = 53ae.
// (S1.3 C3) The loop is RayLib's filter form: row kChar, filter RL_F_BLOCKED_BODY (its rule logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_BLOCKED_BODY
#define RL_SIGNATURE bool BlockedBody(float3 origin, float3 dir, float tMax, uint mask, float tMin, float footprint, uint owner, float ownerTMax, uint receiverCode, \
	uint a_rules, bool a_smoothOwn, uint a_hairMode, uint a_hairRules, out float tHit, out float o_selfT)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN (side || a_hairMode != 0u) ? 0.0 : tMin
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#include "RayLibTrace.inl"

// (46y, kFlagRtSurface) Is the visible surface at P part of the ray-traced scene, as the point-light rays see it? A short segment
// through P along the view ray, any hit (TraceShadowsCS SurfaceProbe; tight, so grass on traced ground is not the ground). Without
// RT_ALPHA the alpha-tested instances are culled, as in Blocked(): they block no point light, so they are not traced casters.
// (S1.3 C4) Probe row kPointSurfaceProbe.
#define RL_ROW kPointSurfaceProbe
#define RL_SIGNATURE bool SurfaceProbe(float3 P, float3 V, float3 N, float dist)
#define RL_PROLOGUE                                       \
	const float cosTheta = max(abs(dot(N, V)), 0.25); \
	const float tolerance = min(clamp(1.5 + dist * 0.002, 1.5, 24.0) / cosTheta, 48.0);
#define RL_ORIGIN RayOriginAlong(P, V, tolerance)  // (A2) RayOriginTable.hlsli: the probe starts on the view ray, in front of the pixel
#define RL_DIR -V
#define RL_TMIN 0.0
#define RL_TMAX tolerance * 2.0
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK 0xF7  // (48a) not the terrain (reflections only)
#define RL_FOOTPRINT 0.0
#define RL_EPILOGUE return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"

// (S3.1a) The kernel's light-visibility entry (RayLibLight.inl): the point rows.
#define RL_LV_POINT_SLOT
#define RL_LV_POINT_REMAINDER
#define RL_LV_POINT_WATER
#include "RayLibLight.inl"

// (53t item 4) Is P within the sphere grown by a_margin (radius 0 = none)?
bool PointInSphere(float3 P, float4 sphere, float a_margin)
{
	const float3 d = P - sphere.xyz;
	const float r = sphere.w + a_margin;
	return sphere.w > 0.0 && dot(d, d) <= r * r;
}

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

// (49m) Dark Side Test: Tolerant: the depth normal fitted over the s-pixel neighbours (per axis the side with the smaller depth step, as the
// 1-pixel one), facing the camera; false where none can be made.
bool FitNormal(int2 p, int s, float depth, float3 P, float3 V, int2 maxP, out float3 o_n)
{
	const int2 pl = int2(max(p.x - s, 0), p.y), pr = int2(min(p.x + s, maxP.x), p.y);
	const int2 pu = int2(p.x, max(p.y - s, 0)), pd = int2(p.x, min(p.y + s, maxP.y));
	const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
#if RO_NEW_PATH
	o_n = RtDepthNormal(P, depth, dl, dr, du, dd, PositionAt(pl, dl), PositionAt(pr, dr), PositionAt(pu, du), PositionAt(pd, dd), V, kRtNormalFlip | kRtNormalZero);  // (A2) Common/SurfaceNormal.hlsli
	const bool made = any(o_n != 0.0);
	o_n = made ? o_n : V;
	return made;
#else  // the old-rule production variants: the former lines (spec-r1-r2 A13), deleted with the old arm
	const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - PositionAt(pl, dl) : PositionAt(pr, dr) - P;
	const float3 dy = abs(du - depth) < abs(dd - depth) ? P - PositionAt(pu, du) : PositionAt(pd, dd) - P;
	const float3 n = cross(dy, dx);
	const float len = length(n);
	o_n = len > 1e-12 ? n / len : V;
	if (dot(o_n, V) < 0.0)
		o_n = -o_n;
	return len > 1e-12;
#endif
}

// (49m) What a slot's rays share (split out of the slot loop: the main ray and the edge rays use it; the values are the 49j ones unless
// Grazing-Angle Offset is on).
struct SlotGeom
{
	float3 rayTarget;
	float3 T;
	float3 B;
	float emitter;
	float offset;    // the ray start's distance from the surface along the depth normal
	float charTMin;  // the character ray's TMin
	bool isBeam;
	bool beamLike;
	bool softBeam;
	float encScale;  // (53am) a soft beam sample's blocker-distance scale (its tan / kOpenTanMax with kFlagBeamOpening, else 1)
};

SlotGeom MakeSlotGeom(PLSource src, uint slot, float3 P, float3 N, float3 NRank, float bias, uint flags)
{
	SlotGeom g;
	g.isBeam = (src.Info.x & kSourceBeam) != 0u;
	// (46x) A direct fill aimed at its window spot: its rays go to the spot like the beam's (it is the beam's floor patch).
	const bool isAim = (src.Info.x & kSourceAim) != 0u;
	g.beamLike = g.isBeam || isAim;
	// (46o) A soft window beam: the disc subtends the beam's angular size seen from the surface (like the sun's cone).
	// (53am) Softness From the Opening: the cone of the opening's solid angle at this receiver (soft also with the slider at 0).
	bool opening = false;
	const float beamTan = g.beamLike ? BeamTan(src, slot, P, flags, opening) : C.Bounds.w;
	g.softBeam = g.beamLike && (C.Bounds.w > 0.0 || opening);
	g.encScale = (flags & kFlagBeamOpening) ? beamTan * (1.0 / kOpenTanMax) : 1.0;
	g.rayTarget = isAim ? src.Spot.xyz : src.PosRadius.xyz;
	const float3 toTarget = g.rayTarget - P;
	const float ndl = dot(NRank, toTarget) * rsqrt(max(dot(toTarget, toTarget), 1e-6));
	g.offset = bias;
	[branch] if ((flags & kFlagGrazeOffset) && !g.beamLike && (g_visAy & kRulesRayStart) == 0u)  // (R1) bias is the error bound there
	{
		g.offset = bias * (1.0 + saturate(1.0 - ndl / kGrazeStart));  // (49m) Grazing-Angle Offset
	}
	// A point on the emitter's disc facing the surface.
#if RO_NEW_PATH  // (A2) the new rules: the scene start of RayOriginTable.hlsli
	const float3 L0 = g.rayTarget - ((g_visAy & kRulesRayStart) != 0u ? RayOriginScene(P, N, g_roDepthErr) : RayOriginAlong(P, N, g.offset));
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
	const float3 L0 = g.rayTarget - (P + N * g.offset);
#endif
	const float len0 = length(L0);
	const float3 Ln = L0 / max(len0, 1e-3);
	const float3 helper = abs(Ln.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
	g.T = normalize(cross(helper, Ln));
	g.B = cross(Ln, g.T);
	// (46x) A direct fill without a window spot: its own (larger) emitter.
	g.emitter = SourceEmitter(src, isAim, g.softBeam, len0, beamTan);  // (50a) + the Soft fill's per-pixel disc clamp
	// (47x) Close-Contact Shadows on Characters: TMin 2 units, back to Bias.z (6) where the light grazes the surface. (49m) Grazing-Angle
	// Offset: 2 / N.L, within [2, Bias.z].
#if RO_NEW_PATH  // (A2) the new rules take the character TMin from RayOriginTable.hlsli (per receiver, in CharacterTable); this is the old rules' ramp
	g.charTMin = (g_visAy & kRulesRayStart) != 0u ? RayOriginCharTMin(kRoRecvWorld) : RayOriginOldCharTMin(C.Bias.z);
	[branch] if ((flags & kFlagCloseContact) && (g_visAy & kRulesRayStart) == 0u)
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
	g.charTMin = C.Bias.z;
	[branch] if (flags & kFlagCloseContact)
#endif
	{
		[branch] if (flags & kFlagGrazeOffset)
			g.charTMin = clamp(kRoOldCloseContactTMin / max(ndl, 1e-3), min(kRoOldCloseContactTMin, RayOriginOldCharTMin(C.Bias.z)), RayOriginOldCharTMin(C.Bias.z));
		else
			g.charTMin = lerp(RayOriginOldCharTMin(C.Bias.z), min(kRoOldCloseContactTMin, RayOriginOldCharTMin(C.Bias.z)), saturate(ndl / kRoOldCloseContactGraze));
	}
	return g;
}

// (R1 / R2, specs\spec-r1-r2.md) SlotRay under the new rules: one start (ReceiverStart), the horizon of a smooth receiver, the scene ray and one character
// query from that start. World surfaces need no dark-side rule: the surface blocks a ray that goes into it when it is in the scene. Beam rays cull
// front faces, so they keep the plane test (48a).
static bool g_viewModel = false;  // (R2) set in main: the pixel is the first-person view model, which the hidden third-person body never shadows
bool SlotRayNew(PLSource src, SlotGeom g, float2 u, float3 P, float3 N, float dist, uint flags, bool characters, bool beamSmooth, uint bodyRules, BodyRecv recv,
	inout uint rays, out float o_tHit, out float o_len, out bool o_skip, out float o_shadow)
{
	float sn, cs;
	sincos(6.2831853 * u.y, sn, cs);
	const float3 target = g.rayTarget + (g.T * cs + g.B * sn) * (sqrt(u.x) * g.emitter);
	const float3 origin = SceneStart(P, N, g_roDepthErr);
	// The character ray: its own start, toward the same sample.
	const float3 charOrigin = ReceiverStart(recv, P, N, g_roDepthErr, g_roTracedErr, target - P);
	const float3 L = target - origin;
	const float len = length(L);
	const float3 dir = L / max(len, 1e-3);
	o_len = len;
	o_tHit = 0.0;
	o_skip = false;
	o_shadow = 1.0;
	float tMax = len - asfloat(src.Info.y);
	if (g.beamLike)
		tMax = min(tMax, ExitDistance(origin, dir));
	// (53ax) Direct Fills: Own-Body Shadow Toward the Lamp: the self cell aims where the shading does.
	const bool aimLamp = RecvIsCharacter(recv) && g_aimOwnLamp && (src.Info.x & kSourceAim) != 0u;
	const float3 LC = target - charOrigin;
	const float lenC = length(LC);
	const float3 dirC = LC / max(lenC, 1e-3);
	float tMaxC = lenC - asfloat(src.Info.y);
	if (g.beamLike)
		tMaxC = min(tMaxC, ExitDistance(charOrigin, dirC));
	float3 dirO = dirC;
	float tMaxO = tMaxC, lenO = lenC;
	[branch] if (aimLamp)
	{
		const float3 Lc = src.PosRadius.xyz - charOrigin;
		const float lc = length(Lc);
		const float3 nc = Lc / max(lc, 1e-3);
		const float3 helperC = abs(nc.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
		const float3 Tc = normalize(cross(helperC, nc));
		const float3 Bc = cross(nc, Tc);
		const float3 LO = src.PosRadius.xyz + (Tc * cs + Bc * sn) * (sqrt(u.x) * min(C.Bias.w, kFillDiscFraction * lc)) - charOrigin;
		lenO = length(LO);
		dirO = LO / max(lenO, 1e-3);
		tMaxO = lenO - asfloat(src.Info.y);
	}
	const bool below = VIS_HORIZON_BLOCKS(recv, dirO) ||  // (R1; 54p item 5) the one horizon test (Visibility.hlsli)
	                    (beamSmooth && g.beamLike && !RecvIsCharacter(recv) && dot(N, dir) <= 0.0);
#if defined(PL_DEBUG)
	DbgLightStore3(2u, origin);
	DbgLightStore3(5u, origin - P);
	DbgLightStore(8u, asuint(length(origin - P)));
	DbgLightStore(9u, asuint(tMax));
	DbgLightStore(10u, asuint(0.0));
	DbgLightStore(11u, asuint(len));
	DbgLightStore3(12u, target);
	DbgLightStore3(15u, dir);
	DbgLightStore(40u, asuint(u.x));
	DbgLightStore(41u, asuint(u.y));
	DbgLightStore(42u, asuint(g.emitter));
	DbgLightOr(kPLStatusTraced | (g.beamLike ? kPLStatusBeam : 0u) | (RecvIsCharacter(recv) ? kPLStatusOwn : 0u) | (below ? kPLStatusInto : 0u) |
			   ((tMax <= 0.0 && !below) ? kPLStatusSkip : 0u));
#endif
	if (tMax <= 0.0 && !below) {
		o_skip = true;  // the surface is inside the fixture clearance: lit
		return false;
	}
	g_visTrans = 1.0;
	g_visTransmit = g_visTransmitOn;
	float tHit = 0.0;
	const float footprint = dist * 2.0 * C.RenderSize.w;
	bool blocked = below;
	[branch] if (!below)
	{
		DBG_RAY(kRayScene);
		blocked = Blocked(origin, dir, tMax, kSceneMask, 0.0, footprint, g.beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
		rays += 1u;
		// (R1) A world pixel blocked close to its start: again from the traced surface (RayOrigin.hlsli).
		g_ownP = P;
		g_ownN = N;
		float3 again;
		float2 roSkip;
		[branch] if (blocked && !RecvIsCharacter(recv) && WorldRestart(dir, tHit, kSceneMask, again, roSkip))
		{
			const float tRest = tMax - dot(again - origin, dir);
			// (fix54m F4) A smooth start (roSkip.y > 0) leaves its own plane's crossing out: [0, roSkip.x] then [roSkip.y, tRest) (RoSmoothStart).
			const bool split = roSkip.y > 0.0;
			const float tEnd = split ? min(max(roSkip.x, 0.0), tRest) : tRest;
			blocked = false;
			[branch] if (tEnd > 0.0)
			{
				blocked = Blocked(again, dir, tEnd, kSceneMask, 0.0, footprint, g.beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
				rays += 1u;
			}
			[branch] if (split && !blocked && roSkip.y < tRest)
			{
				blocked = Blocked(RayOriginAlong(again, dir, roSkip.y), dir, tRest - roSkip.y, kSceneMask, 0.0, footprint, g.beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
				tHit += roSkip.y;
				rays += 1u;
			}
		}
#if defined(PL_DEBUG)
		DbgListRay(origin, dir, 0.0, tMax, kSceneMask, kRayListScene);
#endif
	}
	[branch] if (!blocked && characters)
	{
		// kSourceNoPlayer: the player's own light in first person while the hand can't be told by identity (no carrier key).
		const bool noPlayer = g_viewModel || (src.Info.x & kSourceNoPlayer) != 0u;
		uint mask = 0u;
		if ((flags & kFlagCharCull) != 0u && !aimLamp) {
			mask = ((!noPlayer && SphereOnSegment(origin, dir, tMax, C.Spheres[0])) ? kPlayerMask : 0u) | (SphereOnSegment(origin, dir, tMax, C.Spheres[1]) ? kOthersMask : 0u);
		} else {
			mask = noPlayer ? kOthersMask : kCharacterMasks;
		}
		[branch] if (mask != 0u)
		{
			const uint owner = src.Info.w & kOwnerMask;
			const float clearance = RayOriginOwnerClearance(C.Extra.w);
			const uint rules = ((bodyRules & kBody2HairStoch) != 0u ? kVisHairStoch : 0u) | ((bodyRules & kBody2NearRelease) != 0u ? kVisNearRelease : 0u);
			g_visConePerT = g.emitter / max(len, 1.0);
			DBG_RAY(kRayBody);
			blocked = CharacterTable(recv, charOrigin, dirO, tMaxO, mask, aimLamp ? 1u : 0u, owner, RayOriginOwnerTMaxFrom(lenO, clearance), rules, footprint, 0.0, tHit);
			rays += 1u;
#if defined(PL_DEBUG)
			DbgLightOr(kPLStatusCharTest);
			DbgListRay(charOrigin, dirO, 0.0, tMaxO, mask, kRayListChar);
#endif
			[branch] if (aimLamp && !blocked)
			{
				DBG_RAY(kRayCharacter);
				blocked = CharacterTable(recv, charOrigin, dirC, tMaxC, mask, 2u, owner, RayOriginOwnerTMaxFrom(lenC, clearance), rules, footprint, 0.0, tHit);
				rays += 1u;
			}
		}
	}
	g_cntBudgetRays += (g_visRayBudget || g_rlR7Limit) ? 1u : 0u;  // (R7) + rays at the 64-test limit of the new cut-out rule
	g_rlR7Limit = false;
	g_visRayBudget = false;
	// (53ax) A lit sample behind coverage candidates: a partial shadow without one blocker.
	g_visTransmit = false;
	[branch] if (g_visTrans < 1.0 && !blocked)
	{
		blocked = true;
		tHit = 0.0;
		o_shadow = 1.0 - g_visTrans;
#if defined(PL_DEBUG)
		if (g_dbgPix) {
			g_dbgHit = true;
			g_dbgHitClass = kPartTransmit;
			g_dbgHitT = 0.0;
		}
#endif
	}
	g_visTrans = 1.0;
	// (54n D1) Soft Terminator on Characters (Chiang, Li & Burley 2019; Visibility.hlsli VisSoftTerminator): above the horizon, the sample's lit share
	// times G(smooth normal, shading normal, the sample's direction) -- the term the paper multiplies into the light's contribution, the ray deciding
	// the lit part. A full shadow stays full; a lit or partly lit sample becomes a partial shadow (tHit 0 when it was lit: a property of the receiving
	// point, not of a blocker). Below the horizon the sample stays dark without a ray (G = 0 there as well: continuous).
#if defined(RT_NEW_RULES) || defined(PL_DEBUG)  // (the old variants' DXIL stays as 54m: the R6 remainder reaches SlotRayNew there too)
	// (54p item 5) Not on a receiver the Skin Facing rule runs at (Visibility.hlsli SkinMapBegin: the normal map is its surface there).
	[branch] if ((g_roFix & kRoFixSoftTerm) != 0u && !below && RecvHasHorizon(recv) && any(g_shadeN != 0.0) && !(blocked && o_shadow >= 1.0) && !SkinMapActive())
	{
		const float soft = VisSoftTerminator(recv.ns, g_shadeN, dirO);
		[branch] if (soft < 1.0)
		{
			const float lit = blocked ? 1.0 - o_shadow : 1.0;
#if defined(PL_DEBUG)
			if (!blocked && g_dbgPix) {
				g_dbgHit = true;
				g_dbgHitClass = kPartShadeOffset;  // the Shadow Blockers view: a rule without a ray, at partial strength
				g_dbgHitT = 0.0;
			}
#endif
			if (!blocked)
				tHit = 0.0;
			blocked = true;
			o_shadow = 1.0 - lit * soft;
		}
#if defined(PL_DEBUG)
		DbgLightOr(soft < 1.0 ? kPLStatusSoftTerm : 0u);
		DbgLightStore(51u, asuint(soft));
#endif
	}
#endif
#if defined(PL_DEBUG)
	DbgLightStore(52u, asuint(dot(recv.ns, dirO)));  // (54n D2) the smooth normal's N.L toward this sample (the horizon's test)
	DbgLightStore(53u, asuint(any(g_shadeN != 0.0) ? dot(g_shadeN, dirO) : -2.0));  // the shading normal's N.L (-2: none read)
	DbgLightStore(54u, ((g_roFix & kRoFixSkinMap) != 0u ? 1u : 0u) | (SkinMapActive() ? 2u : 0u) | ((g_roFix & kRoFixSkinFade) != 0u ? 4u : 0u));  // (54p item 5) bit 0 the Skin Facing switch reached the kernel, bit 1 it runs at this pixel; (V1 F2) bit 2 Fade Near Own Bumps reached the kernel
	DbgLightStore(55u, asuint(g_skinMapT));  // (54p item 5) its release distance (dot(Ns, Nsh): word 56)
	DbgLightStore(56u, asuint(g_skinMapCos));
	if (below && g_dbgPix) {
		g_dbgHit = true;
		g_dbgHitClass = kPartNoRay;
		g_dbgHitT = 0.0;
	}
	DbgLightStore(18u, asuint(tHit));
	DbgLightStore(19u, asuint(o_shadow));
	DbgLightOr(blocked ? kPLStatusBlocked : 0u);
#endif
	o_tHit = tHit;
	return blocked;
}

#if RO_RAY_SEGMENT
// (U2) The pixel's receiving surface for the ray segment (set in main in the segment's arm, from the receiver: SurfaceHit.hlsli RaySurfaceOf).
static RaySurface g_plSurf;
/// (U2) The segment toward a lamp's point (RayOriginTable.hlsli RaySegmentOf): the fixture clearance PLSource.Info.y, the carrier's yield
/// C.Extra.w, a beam / aimed fill ending at the interior box's exit (C.Rect / C.Bounds), as the point pass had them (contract E3).
RaySegment PointSeg(RaySurface a_s, PLSource src, float3 a_point, bool a_box)
{
	return RaySegmentOf(a_s, RayTargetInBox(RayTargetCarrier(RayTargetLamp(a_point, asfloat(src.Info.y), 0.0), C.Extra.w), a_box,
		float3(C.Rect.x, C.Rect.y, C.Bounds.x), float3(C.Rect.z, C.Rect.w, C.Bounds.y), C.Bounds.z));
}

// (U2) SlotRay of the segment's arm: one segment per sample from the pixel's receiving surface (g_plSurf) to the sampled lamp point -- the scene
// ray, the world restart's segment and the character query all from it (one start, its direction and interval: RayOriginTable.hlsli
// RaySegmentOf); Direct Fills: Own-Body Shadow Toward the Lamp's self cell its own segment to its own point. The rules around the rays (the horizon,
// the beam's plane test, the character table, the partial shadows, the soft terminator) as SlotRayNew has them.
bool SlotRaySeg(PLSource src, SlotGeom g, float2 u, float3 P, float3 N, float dist, uint flags, bool characters, bool beamSmooth, uint bodyRules, BodyRecv recv,
	inout uint rays, out float o_tHit, out float o_len, out bool o_skip, out float o_shadow)
{
	float sn, cs;
	sincos(6.2831853 * u.y, sn, cs);
	const float3 target = g.rayTarget + (g.T * cs + g.B * sn) * (sqrt(u.x) * g.emitter);
	const RaySegment seg = PointSeg(g_plSurf, src, target, g.beamLike);
	o_len = seg.lampDist;
	o_tHit = 0.0;
	o_skip = false;
	o_shadow = 1.0;
	// (53ax) Direct Fills: Own-Body Shadow Toward the Lamp: the self cell aims where the shading does (its own point on the lamp, its own segment).
	const bool aimLamp = RecvIsCharacter(recv) && g_aimOwnLamp && (src.Info.x & kSourceAim) != 0u;
	RaySegment segO = seg;
	[branch] if (aimLamp)
	{
		const float3 Lc = src.PosRadius.xyz - seg.origin;
		const float lc = length(Lc);
		const float3 nc = Lc / max(lc, 1e-3);
		const float3 helperC = abs(nc.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
		const float3 Tc = normalize(cross(helperC, nc));
		const float3 Bc = cross(nc, Tc);
		segO = PointSeg(g_plSurf, src, src.PosRadius.xyz + (Tc * cs + Bc * sn) * (sqrt(u.x) * min(C.Bias.w, kFillDiscFraction * lc)), false);
	}
	// (U2-3) No valid segment (a non-finite start or direction): no ray and no sample -- the caller leaves this light out (g_roSegVoid).
	g_roSegVoid = seg.state == kRaySegNone || (aimLamp && segO.state == kRaySegNone);
	[branch] if (g_roSegVoid)
	{
		return false;
	}
	const bool below = VIS_SEG_HORIZON_BLOCKS(recv, segO.dir) ||  // (R1; U3-2) the segment's one horizon test (Visibility.hlsli): the reference normal
	                    (beamSmooth && g.beamLike && !RecvIsCharacter(recv) && dot(N, seg.dir) <= 0.0);
#if defined(PL_DEBUG)
	DbgLightStore3(2u, seg.origin);
	DbgLightStore3(5u, seg.origin - P);
	DbgLightStore(8u, asuint(length(seg.origin - g_plSurf.p)));  // (U2) the start's offset off the receiving surface (along Ng)
	DbgLightStore(9u, asuint(seg.tMax));
	DbgLightStore(10u, asuint(seg.tMin));
	DbgLightStore(11u, asuint(seg.lampDist));
	DbgLightStore3(12u, target);
	DbgLightStore3(15u, seg.dir);
	DbgLightStore(40u, asuint(u.x));
	DbgLightStore(41u, asuint(u.y));
	DbgLightStore(42u, asuint(g.emitter));
	DbgLightOr(kPLStatusTraced | (g.beamLike ? kPLStatusBeam : 0u) | (RecvIsCharacter(recv) ? kPLStatusOwn : 0u) | (below ? kPLStatusInto : 0u) |
			   ((seg.state == kRaySegLit && !below) ? kPLStatusSkip : 0u));
#endif
	if (seg.state == kRaySegLit && !below) {
		o_skip = true;  // the surface is inside the fixture clearance: lit (U2-3: the clearance rule, as before)
		return false;
	}
	g_visTrans = 1.0;
	g_visTransmit = g_visTransmitOn;
	float tHit = 0.0;
	const float footprint = dist * 2.0 * C.RenderSize.w;
	bool blocked = below;
	[branch] if (!below)
	{
		DBG_RAY(kRayScene);
		blocked = Blocked(seg.origin, seg.dir, seg.tMax, kSceneMask, seg.tMin, footprint, g.beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
		RaySegCountHit(seg, blocked, tHit);
		rays += 1u;
		// (R1) A world pixel blocked close to its start: again from the traced surface (RayOrigin.hlsli), its own segment to the same lamp point.
		g_ownP = P;
		g_ownN = N;
		float3 again;
		float2 roSkip;
		[branch] if (blocked && !RecvIsCharacter(recv) && WorldRestart(seg.dir, tHit, kSceneMask, again, roSkip))
		{
			const RaySegment rs = PointSeg(g_roRestart, src, target, g.beamLike);
			RoRestartSegment(rs);
			// (fix54m F4) A smooth start (roSkip.y > 0) leaves its own plane's crossing out: [0, roSkip.x] then [roSkip.y, end) (RoSmoothStart).
			const bool split = roSkip.y > 0.0;
			const RaySegment first = RaySegmentUntil(rs, split ? max(roSkip.x, 0.0) : rs.tMax);
			blocked = false;
			[branch] if (rs.state == kRaySegEmit && first.tMax > 0.0)
			{
				blocked = Blocked(first.origin, first.dir, first.tMax, kSceneMask, first.tMin, footprint, g.beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
				RaySegCountHit(first, blocked, tHit);
				rays += 1u;
			}
			[branch] if (rs.state == kRaySegEmit && split && !blocked && roSkip.y < rs.tMax)
			{
				const RaySegment beyond = RaySegmentFrom(rs, roSkip.y);
				blocked = Blocked(beyond.origin, beyond.dir, beyond.tMax, kSceneMask, beyond.tMin, footprint, g.beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
				RaySegCountHit(beyond, blocked, tHit);
				tHit += roSkip.y;
				rays += 1u;
			}
		}
#if defined(PL_DEBUG)
		DbgListRay(seg.origin, seg.dir, seg.tMin, seg.tMax, kSceneMask, kRayListScene);
#endif
	}
	[branch] if (!blocked && characters)
	{
		// kSourceNoPlayer: the player's own light in first person while the hand can't be told by identity (no carrier key).
		const bool noPlayer = g_viewModel || (src.Info.x & kSourceNoPlayer) != 0u;
		uint mask = 0u;
		if ((flags & kFlagCharCull) != 0u && !aimLamp) {
			mask = ((!noPlayer && SphereOnSegment(seg.origin, seg.dir, seg.tMax, C.Spheres[0])) ? kPlayerMask : 0u) | (SphereOnSegment(seg.origin, seg.dir, seg.tMax, C.Spheres[1]) ? kOthersMask : 0u);
		} else {
			mask = noPlayer ? kOthersMask : kCharacterMasks;
		}
		[branch] if (mask != 0u)
		{
			const uint owner = src.Info.w & kOwnerMask;
			const uint rules = (bodyRules & kBody2HairStoch) != 0u ? kVisHairStoch : 0u;  // (U3-1) no near release
			g_visConePerT = g.emitter / max(seg.lampDist, 1.0);
			DBG_RAY(kRayBody);
			[branch] if (segO.state == kRaySegEmit)
			{
				blocked = CharacterTable(recv, segO.origin, segO.dir, segO.tMax, mask, aimLamp ? 1u : 0u, owner, segO.ownerTMax, rules, footprint, 0.0, tHit);
				RaySegCountHit(segO, blocked, tHit);
				rays += 1u;
			}
#if defined(PL_DEBUG)
			DbgLightOr(kPLStatusCharTest);
			DbgListRay(segO.origin, segO.dir, segO.tMin, segO.tMax, mask, kRayListChar);
#endif
			[branch] if (aimLamp && !blocked && seg.state == kRaySegEmit)
			{
				DBG_RAY(kRayCharacter);
				blocked = CharacterTable(recv, seg.origin, seg.dir, seg.tMax, mask, 2u, owner, seg.ownerTMax, rules, footprint, 0.0, tHit);
				RaySegCountHit(seg, blocked, tHit);
				rays += 1u;
			}
		}
	}
	g_cntBudgetRays += (g_visRayBudget || g_rlR7Limit) ? 1u : 0u;  // (R7) + rays at the 64-test limit of the new cut-out rule
	g_rlR7Limit = false;
	g_visRayBudget = false;
	// (53ax) A lit sample behind coverage candidates: a partial shadow without one blocker.
	g_visTransmit = false;
	[branch] if (g_visTrans < 1.0 && !blocked)
	{
		blocked = true;
		tHit = 0.0;
		o_shadow = 1.0 - g_visTrans;
#if defined(PL_DEBUG)
		if (g_dbgPix) {
			g_dbgHit = true;
			g_dbgHitClass = kPartTransmit;
			g_dbgHitT = 0.0;
		}
#endif
	}
	g_visTrans = 1.0;
	// (U3-3) No trace-side terminator term here: in the segment's arm it is Lighting's alone (RayTracing/ShadingTerminator.hlsli, with this pixel's
	// reference normal, Visibility.hlsli ReferenceNormalStore); the visibility is the geometry's and the materials' transmission only.
#if defined(PL_DEBUG)
	DbgLightStore(52u, asuint(dot(recv.ns, segO.dir)));  // (U3-2) the reference normal's N.L toward this sample (the horizon's test; 0 normal: no horizon)
	// (U3) Words 53 - 56 in the segment's arm (RayProbe.cpp): the surface position's source (1 smooth, 2 flat with Ng, 3 flat without a record) | 8 (this
	// arm), the lift (|surface position - record point|), the reference normal written for Lighting (1 / 0), and 0xFFFFFFFF.
	DbgLightStore(53u, (recv.smooth == 1u ? 1u : (recv.smooth == 2u ? (any(recv.ns != 0.0) ? 2u : 3u) : 0u)) | 8u);
	DbgLightStore(54u, asuint(g_surfHit.valid ? length(recv.origin - g_surfHit.position) : 0.0));
	DbgLightStore(55u, ((g_roFix & kRoFixSoftTerm) != 0u && RecvHasHorizon(recv) && any(recv.ns != 0.0)) ? 1u : 0u);
	DbgLightStore(56u, 0xFFFFFFFFu);  // the segment's arm (never a float the switch-off arm writes here)
	if (below && g_dbgPix) {
		g_dbgHit = true;
		g_dbgHitClass = kPartNoRay;
		g_dbgHitT = 0.0;
	}
	DbgLightStore(57u, g_roSegSelf);  // (U2-3) the pixel's receiving-triangle hits and hits behind the light so far
	DbgLightStore(58u, g_roSegBehind);
	DbgLightStore(59u, g_roSegSelfLiftUp);  // ... from a lifted start toward Ng / across its own plane
	DbgLightStore(60u, g_roSegSelfLiftDown);
	DbgLightStore(18u, asuint(tHit));
	DbgLightStore(19u, asuint(o_shadow));
	DbgLightOr(blocked ? kPLStatusBlocked : 0u);
#endif
	o_tHit = tHit;
	return blocked;
}
#endif

// (49m) One ray of a slot from origin toward the point rayTarget + (T cos + B sin) sqrt(u.x) emitter (split out of the slot loop, unchanged:
// the main ray and the edge rays). Returns true = blocked (o_tHit; 0 = into the surface without a ray), false = lit; o_skip: the surface lies
// inside the fixture clearance (lit, no ray). darkN / darkLimit: Consistent Dark Side's normal and N.L limit (48k: NRank, 0).
// (53r) bodyBeam / bodyLamp: this is a body pixel and No Patches on Bodies is on for beam-like / other sources (bodyN, bodyMargin). o_shadow:
// the blocked verdict's shadow amount (1 = full; less only with those rules: a back face's fade-in or a facing-weighted own-body hit). (53t)
// bodyRules: the second flag word's kBody2* bits (0 = 53s); clothCand: a pixel item 4 may take (not skin, inside a traced character's bounds).
// (53v) recv: the receiving character (BodyRecv; probed on first need, or before the ranking with item 6) and its smooth start (made on first
// need with kBody2Smooth).
bool SlotRay(PLSource src, SlotGeom g, float3 origin, float2 u, float3 P, float3 V, float3 N, float dist, uint flags, bool characters,
	bool beamSmooth, bool darkSide, float3 darkN, float darkLimit, bool rtSurface, inout bool darkProbed, inout bool darkTraced,
	bool bodyBeam, bool bodyLamp, float3 bodyN, float bodyMargin, uint bodyRules, bool clothCand, inout BodyRecv recv, inout uint rays,
	out float o_tHit, out float o_len, out bool o_skip, out float o_shadow)
{
#if RO_RAY_SEGMENT
	[branch] if (g_roSegArm)  // (U2) the segment's arm (New Rules: Ray Start and Character Table)
	{
		return SlotRaySeg(src, g, u, P, N, dist, flags, characters, beamSmooth, bodyRules, recv, rays, o_tHit, o_len, o_skip, o_shadow);
	}
#endif
	[branch] if ((g_visAy & kRulesRayStart) != 0u)  // (R1 / R2)
	{
		return SlotRayNew(src, g, u, P, N, dist, flags, characters, beamSmooth, bodyRules, recv, rays, o_tHit, o_len, o_skip, o_shadow);
	}
	// (53ay) kVisAyHorizon on an opaque character receiver with a smooth (or flat) start: every ray of the sample starts from the Hanika-lifted
	// surface and every surface test uses its interpolated normal Ns, not the 1-pixel depth normal -- that normal is one facet's, so with a
	// grazing light whole triangles went lit / dark together and flipped as the cone sample moved (cells in Raw Rays under the soft top light).
	// The scene ray keeps its offset (g.offset) along Ns; the into-surface test, the facing / back-face rules use Ns.
	[branch] if ((g_visAy & kVisAyHorizon) != 0u && BodyRecvOpaque(recv) && recv.smooth != 0u)
	{
		origin = RayOriginAlong(recv.origin, recv.ns, g.offset);  // (A2) RayOriginTable.hlsli (the old rules' offset)
		N = recv.ns;
		bodyN = recv.ns;
	}
	float sn, cs;
	sincos(6.2831853 * u.y, sn, cs);
	const float3 target = g.rayTarget + (g.T * cs + g.B * sn) * (sqrt(u.x) * g.emitter);
	const float3 L = target - origin;
	const float len = length(L);
	const float3 dir = L / max(len, 1e-3);
	o_len = len;
	o_tHit = 0.0;
	o_skip = false;
	o_shadow = 1.0;
	float tMax = len - asfloat(src.Info.y);
	// (46c) A window beam's light is far outside: the ray ends where it leaves the captured interior. (46x) So does an aimed fill's.
	if (g.beamLike)
		tMax = min(tMax, ExitDistance(origin, dir));
#if defined(RT_POLICY_SCENE_OFFSET)
	// (S0.4 round 4) Replay-only: the scene ray alone starts at the Waechter-Binder offset scale (the character / water rays keep production's).
	float3 sceneOrigin = origin, sceneDir = dir;
	float sceneTMax = tMax;
	[branch] if ((g_visBb & kVisBbSceneRef) != 0u)
	{
		sceneOrigin = RayOriginSceneRef(origin, N, g.offset, dist);  // (A2) RayOriginTable
		const float3 Ls = target - sceneOrigin;
		const float lenS = length(Ls);
		sceneDir = Ls / max(lenS, 1e-3);
		sceneTMax = lenS - asfloat(src.Info.y);
		if (g.beamLike)
			sceneTMax = min(sceneTMax, ExitDistance(sceneOrigin, sceneDir));
	}
#endif
#if defined(PL_DEBUG)
	DbgLightStore3(2u, origin);
	DbgLightStore3(5u, origin - P);
	DbgLightStore(8u, asuint(length(origin - P)));
	DbgLightStore(9u, asuint(tMax));
	DbgLightStore(10u, asuint(g.charTMin));
	DbgLightStore(11u, asuint(len));
	DbgLightStore3(12u, target);
	DbgLightStore3(15u, dir);
	DbgLightStore(40u, asuint(u.x));
	DbgLightStore(41u, asuint(u.y));
	DbgLightStore(42u, asuint(g.emitter));
	DbgLightOr(kPLStatusTraced | (g.beamLike ? kPLStatusBeam : 0u));
#endif
	// (48a) Window Beams: Smooth Edges: a beam ray into the surface it starts from (depth normal facing away from it) is blocked there,
	// with no ray (47z traced it: front faces culled for beams, the character ray's first units skipped, so it often came out lit).
	bool intoSurface = beamSmooth && g.beamLike && dot(N, dir) <= 0.0;
	// (53r) No Patches on Bodies: the body rules for this sample (beam-like: Window Light, with Smooth Edges; else Lamp Light).
	const bool bodyRule = g.beamLike ? (bodyBeam && beamSmooth) : bodyLamp;
	// (53t item 4) Hair and Clothing: Same as Skin: a pixel the skin mark misses takes the body rules where the receiver probe finds a character,
	// under the same 53r switch as skin for this kind of sample. (53v) recv is probed once per pixel before the slots (main).
	bool clothRule = false;
	[branch] if (!bodyRule && clothCand && (g.beamLike ? ((flags & kFlagBodyBeam) != 0u && beamSmooth) : (flags & kFlagBodyLamp) != 0u))
	{
		clothRule = recv.code != 0u;
	}
	const bool ownRule = bodyRule || clothRule;
	// (53ax) Direct Fills: Own-Body Shadow Toward the Lamp (diagnostic hypothesis, default off): an aimed direct fill (kSourceAim) sends its rays
	// to its window spot while Lighting shades it from the lamp's own position, so on a character's vertical limbs the shadow rays graze the
	// skin (comb teeth along the triangle columns) where the shading is bright. With the switch the own-body tests of a character receiver (the
	// facing / back-face rule, the character ray and the smooth-start ray) aim at the lamp instead (the shading direction: shadow and shading
	// directions agree); the scene ray and the other actors' near range keep aiming at the window spot.
	const bool aimLamp = ownRule && g_aimOwnLamp && (src.Info.x & kSourceAim) != 0u;
	float3 targetO = target;
	float3 dirO = dir;
	float tMaxO = tMax;
	float lenO = len;
	[branch] if (aimLamp)
	{
		const float3 Lc = src.PosRadius.xyz - origin;
		const float lc = length(Lc);
		const float3 nc = Lc / max(lc, 1e-3);
		const float3 helperC = abs(nc.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
		const float3 Tc = normalize(cross(helperC, nc));
		const float3 Bc = cross(nc, Tc);
		targetO = src.PosRadius.xyz + (Tc * cs + Bc * sn) * (sqrt(u.x) * min(C.Bias.w, kFillDiscFraction * lc));
		const float3 LO = targetO - origin;
		lenO = length(LO);
		dirO = LO / max(lenO, 1e-3);
		tMaxO = lenO - asfloat(src.Info.y);
	}
	float bodyFacing = 1.0;
	float bodyBack = 0.0;  // Window Light: 1 = a true back face (blocked without a ray), the fade-in below N.L = -bodyMargin
	[branch] if (ownRule)
	{
		bodyFacing = dot(bodyN, dirO);
		[branch] if (g.beamLike)
		{
			// (53t item 3) Window Light on Skin: No Ray-less Dark Side: no back-face fade (and no 48a block); the rays decide.
			[branch] if ((bodyRules & kBody2NoBack) == 0u)
			{
				const float b = saturate((-bodyMargin - bodyFacing) / kBodyBackFade);
				bodyBack = b * b * (3.0 - 2.0 * b);
				intoSurface = bodyBack >= 1.0;
			}
			else
				intoSurface = false;
		}
	}
	// (48k) Consistent Dark Side: the smoothed surface faces away from this sample of the light -> blocked, on traced casters only (not
	// inside the fixture clearance: lit there as before). (49m) Tolerant: darkN / darkLimit as set by the pixel. (53r) Not under Lamp Light's
	// body rule (the own body does not shadow the dark side there). (53t item 4) Nor under the hair / clothing rule.
	[branch] if (darkSide && !g.beamLike && !ownRule && tMax > 1.0 && dot(darkN, dir) <= darkLimit)
	{
		if (!darkProbed) {
			darkProbed = true;
			[branch] if (flags & kFlagRtSurface)
			{
				darkTraced = rtSurface;
			}
			else
			{
				darkTraced = SurfaceProbe(P, V, N, dist);
				rays += 1u;
			}
		}
		intoSurface = darkTraced;
	}
#if defined(PL_DEBUG)
	DbgLightOr((ownRule ? kPLStatusOwn : 0u) | (clothRule ? kPLStatusCloth : 0u) | (bodyRule ? kPLStatusBody : 0u) | (intoSurface ? kPLStatusInto : 0u) |
			   ((tMax <= 1.0 && !intoSurface) ? kPLStatusSkip : 0u));
	DbgLightStore(20u, asuint(bodyFacing));
	DbgLightStore(22u, asuint(bodyBack));
#endif
	if (tMax <= 1.0 && !intoSurface) {
		o_skip = true;  // the surface is inside the clearance: lit
		return false;
	}
	// (53ax) This sample's transmittance through the coverage candidates of all its rays (scene, character, smooth start, near range).
	g_visTrans = 1.0;
	g_visTransmit = g_visTransmitOn;
	float tHit = 0.0;
	const float footprint = dist * 2.0 * C.RenderSize.w;  // about a pixel's size there (alpha mip choice)
	bool blocked = true;
	[branch] if (!intoSurface)
	{
		DBG_RAY(kRayScene);
#if defined(RT_POLICY_SCENE_OFFSET)
		blocked = Blocked(sceneOrigin, sceneDir, sceneTMax, kSceneMask, 0.0, footprint, g.beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
#else
		blocked = Blocked(origin, dir, tMax, kSceneMask, 0.0, footprint, g.beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
#endif
		rays += 1u;
#if defined(PL_DEBUG)
		DbgListRay(origin, dir, 0.0, tMax, kSceneMask, kRayListScene);
#endif
	}
	float selfT = -1.0;  // (53r) the receiver's own nearest hit (body rule only)
	if (!blocked && characters) {
		// (46d) The player's own light: the player's body (torch, arm, torso) is not tested, only the other actors.
		const bool ownLight = (src.Info.x & kSourceNoPlayer) != 0u;
		bool test = true;
		if (flags & kFlagCharCull)
			test = (!ownLight && SphereOnSegment(origin, dir, tMax, C.Spheres[0])) || SphereOnSegment(origin, dir, tMax, C.Spheres[1]);
#if defined(PL_DEBUG)
		DbgLightOr((test ? kPLStatusCharTest : kPLStatusCharCulled) | (ownLight ? kPLStatusOwnLight : 0u));
#endif
		if (test) {
			// (46e) A light carried by a traced character (Info.w = its key): that character's body is not tested.
			const uint owner = src.Info.w & 0xFFFFFFu;
			// (46q) Carrier Casts Shadows (Extra.w >= 0): its body blocks except within the carrier clearance of the light.
			const float ownerTMax = RayOriginOwnerTMax(len, C.Extra.w);
			// (53t) Item 1 inside (bodyRules). (53v) Smooth-Surface Ray Start: the receiver's opaque triangles from the smooth start instead.
			[branch] if (ownRule && recv.code != 0u)
			{
				const uint charMask = ownLight ? kNpcMask : kCharacterMasks;
				const float ownerTMaxO = aimLamp ? RayOriginOwnerTMax(lenO, C.Extra.w) : ownerTMax;  // (53ax)
				const bool smoothOwn = (bodyRules & kBody2Smooth) != 0u && recv.smooth != 0u;  // (53ay) 2 = the flat start of kVisAySelfId
				// The same sample point seen from the smooth start. 53v: above the smooth surface only (below it the smooth body was taken as entered
				// at once and left to the lighting's soft term). (53ac) kBody2NoGate: every sample (Hanika 2021 / Cycles trace every shadow ray of a
				// smooth-normal receiver from the lifted point; a sample below the smooth surface meets the own body there and is blocked by it).
				const float3 LS = targetO - recv.origin;  // (53ax) the lamp with Own-Body Shadow Toward the Lamp
				const float lenS = length(LS);
				const float3 dirS = LS / max(lenS, 1e-3);
				float tMaxS = lenS - asfloat(src.Info.y);
				[branch] if (smoothOwn && g.beamLike && !aimLamp)
				{
					tMaxS = min(tMaxS, ExitDistance(recv.origin, dirS));
				}
				const bool smoothRuns = smoothOwn && ((bodyRules & kBody2NoGate) != 0u || (g_visAy & kVisAyHorizon) != 0u || dot(recv.ns, dirS) >= 0.0) && tMaxS > 0.0;  // (53ay) horizon: every sample (below: blocked by OwnBodySmooth without a ray)
				// (53ac) kBody2HairCaster on an opaque body receiver: own hair / cut-outs as ordinary casters (smooth-start ray, else this ray from 0).
				// Skin pixels only (bodyRule: the skin mark): a hair / clothing candidate whose probe found the scalp beneath keeps the 53aa rule (its own
				// card would otherwise block its rays from t = 0).
				// (53af) A.: not where the probe's skin lies kVisRecvOnCard behind the pixel (the pixel shows a card over the skin: a hair pixel the mark
				// took for skin, e.g. reprojected from last frame).
				const bool onCard = (bodyRules & kBody2HairOnCard) != 0u && recv.behind > kVisRecvOnCard;
				const uint hairMode0 = (bodyRule && (bodyRules & kBody2HairCaster) != 0u && (recv.code & kBodyFrontKnown) != 0u) ? (smoothRuns ? 2u : 1u) : 0u;
				const uint hairMode = onCard ? 0u : hairMode0;
				const uint hairRules = hairMode == 0u ? 0u :
				                       (((bodyRules & kBody2HairOnly) != 0u ? kVisHairOnly : 0u) |
				                        ((bodyRules & kBody2HairStoch) != 0u ? kVisHairStoch : 0u));
				const uint visRules = ((bodyRules & kBody2OwnTriSide) != 0u ? kVisOwnTriSide : 0u) | (hairMode == 2u ? (kVisHairCaster | hairRules) : 0u) |
				                      ((bodyRule && (bodyRules & kBody2NearRelease) != 0u) ? kVisNearRelease : 0u);  // (53ai) skin receivers only
				g_visConePerT = g.emitter / max(len, 1.0);  // (53al) VisClothBlocks: the light cone's footprint growth per unit of t (emitter radius / distance)
				g_clothOnSmooth = g_visClothCov && smoothRuns;
				DBG_RAY(kRayBody);
				blocked = BlockedBody(origin, dirO, tMaxO, charMask, g.charTMin, footprint, owner, ownerTMaxO, recv.code, bodyRules, smoothOwn, hairMode, hairRules, tHit, selfT);
#if defined(PL_DEBUG)
				DbgLightOr(smoothOwn ? kPLStatusSmoothOwn : 0u);
				DbgLightStore(23u, smoothOwn ? 1u : 0u);
#endif
				[branch] if (!blocked && smoothOwn)
				{
#if defined(PL_DEBUG)
					DbgLightStore3(24u, recv.origin);
					DbgLightStore3(28u, dirS);
					DbgLightStore(31u, asuint(tMaxS));
					DbgLightOr(smoothRuns ? kPLStatusSmoothRay : kPLStatusBelowSmooth);
					if (smoothRuns && dot(recv.ns, dirS) < 0.0)
						DbgLightOr(kPLStatusBelowTested);  // (53ac) below the smooth surface, tested anyway (kBody2NoGate)
					if (!smoothRuns && g_dbgRelRule == kRuleSmooth)
						g_dbgRelRule = kRuleBelowSmooth;  // the own-body hits the raw ray left to the smooth start: below the smooth surface, never tested
#endif
					[branch] if (smoothRuns)
					{
						float tOwn, selfOwn;
						DBG_RAY(kRayOwnSmooth);
						blocked = OwnBodySmooth(recv, dirS, tMaxS, charMask, (bodyRules & kBody2Side) != 0u, owner, RayOriginOwnerTMax(lenS, C.Extra.w), visRules,
							footprint, 0.0, tOwn, selfOwn);
						rays += 1u;
						if (blocked)
							tHit = tOwn;
						else if (selfOwn >= 0.0)
							selfT = selfT < 0.0 ? selfOwn : min(selfT, selfOwn);
					}
				}
#if defined(PL_DEBUG)
				DbgListRay(origin, dirO, 0.0, tMaxO, charMask, kRayListChar);
				if (!blocked)
					DbgNearSkip(origin, dirO, min(g.charTMin, tMaxO), charMask, owner, ownerTMaxO, recv.code & 0xFFFFFFu);
#endif
			}
			else if (owner != 0u) {
				DBG_RAY(kRayCharacter);
				blocked = BlockedExcept(origin, dir, tMax, ownLight ? kNpcMask : kCharacterMasks, g.charTMin, footprint, owner, ownerTMax, tHit);
			} else {
				DBG_RAY(kRayCharacter);
				blocked = Blocked(origin, dir, tMax, ownLight ? kNpcMask : kCharacterMasks, g.charTMin, footprint, RAY_FLAG_NONE, tHit);
			}
#if defined(PL_DEBUG)
			if (!(ownRule && recv.code != 0u)) {
				DbgListRay(origin, dir, 0.0, tMax, ownLight ? kNpcMask : kCharacterMasks, kRayListChar);
				if (!blocked)
					DbgNearSkip(origin, dir, min(g.charTMin, tMax), ownLight ? kNpcMask : kCharacterMasks, owner, ownerTMax, 0u);
			}
#endif
			rays += 1u;
#if defined(PL_NEARSKIP)
			const float nearTMin = min(kRoOldCloseContactTMin, RayOriginOldCharTMin(C.Bias.z));
			[branch] if (!blocked && g.charTMin > nearTMin)
			{
				g_visTransmit = false;  // (53ax) a diagnostic ray: its candidates do not belong to the sample's transmittance
				float tNear;
				RL_COVER_PUSH(11u);  // (S1.3 C0) coverage row kPointNearSkip
				if (owner != 0u)
					g_nearSkip = BlockedExcept(origin, dir, min(g.charTMin, tMax), ownLight ? kNpcMask : kCharacterMasks, nearTMin, footprint, owner, ownerTMax, tNear);
				else
					g_nearSkip = Blocked(origin, dir, min(g.charTMin, tMax), ownLight ? kNpcMask : kCharacterMasks, nearTMin, footprint, RAY_FLAG_NONE, tNear);
				RL_COVER_POP();
				g_visTransmit = g_visTransmitOn;
			}
#endif
		}
		// (53ao) Other Actors: No Character TMin (g_tminKey: the receiver's key, 0 = a world surface; kTMinAll = not this pixel): the range the
		// character ray skipped (its offset origin + TMin) against the other characters, from the receiving surface (Visibility.hlsli
		// VisNearOthers). Its sphere test: the bounds that can hold another actor -- a pixel outside the others' bounds with a key is the player's
		// own (the others' sphere holds every other actor), so the player's sphere is skipped there.
		[branch] if (!blocked && g_tminKey != kTMinAll)
		{
			const float3 originN = RayOriginAlong(P, N, kVisNearEps);  // (A2) RayOriginTable.hlsli (as the sun's near origin)
			const float3 LN = target - originN;
			const float lenN = length(LN);
			const float3 dirN = LN / max(lenN, 1e-3);
			// as far as the character ray's TMin reaches (its start lies length(origin - P) off the surface), within the light's clearance / the
			// beam's interior as the main ray
			float tMaxN = min(lenN - asfloat(src.Info.y), length(origin - P) + g.charTMin);
			if (g.beamLike)
				tMaxN = min(tMaxN, ExitDistance(originN, dirN));
			const bool playerOwn = g_tminKey != 0u && !PointInSphere(P, C.Spheres[1], kClothBoundsMargin);
			const bool nearTest = tMaxN > 0.0 && ((!ownLight && !playerOwn && SphereOnSegment(originN, dirN, tMaxN, C.Spheres[0])) ||
			                                      SphereOnSegment(originN, dirN, tMaxN, C.Spheres[1]));
			[branch] if (nearTest)
			{
				const uint owner = src.Info.w & 0xFFFFFFu;
				const float ownerTMaxN = RayOriginOwnerTMax(lenN, C.Extra.w);
				float tNearHit;
				DBG_RAY(kRayNear);
				blocked = VisNearOthers(originN, dirN, tMaxN, ownLight ? kNpcMask : kCharacterMasks, g_tminKey, owner, ownerTMaxN, footprint, 0.0, false, tNearHit);
				rays += 1u;
				if (blocked)
					tHit = tNearHit;
			}
		}
	}
	// (53r) A lit verdict under a body rule: the back face's fade-in and the facing-weighted own-body hit as a partial shadow. (53t) Or the
	// hair / clothing rule.
	[branch] if (ownRule && !blocked)
	{
		const float s = saturate((bodyFacing - kBodySelfStart) / (kBodySelfFull - kBodySelfStart));
		const float self = selfT >= 0.0 ? s * s * (3.0 - 2.0 * s) : 0.0;
		const float shadow = max(bodyBack, self);
		[branch] if (shadow > 0.0)
		{
			blocked = true;
			tHit = self >= bodyBack ? selfT : 0.0;
			o_shadow = shadow;
		}
#if defined(PL_DEBUG)
		// (53z) The facing rule's outcome: the own-body hit (noted by BlockedBody / OwnBodySmooth) is released by the facing weight (fully when
		// self = 0, partly below 1); a true back face blocks with no ray.
		if (selfT >= 0.0 && self < 0.999)
		{
			g_dbgCandCut = g_dbgSelfCut;  // (54e)
			DbgRelease(g_dbgSelfRule == kRuleInside ? kRuleInside : kRuleFacing, g_dbgSelfClass, selfT);
			g_dbgCandCut = false;
		}
		if (shadow > 0.0) {
			g_dbgHit = g_dbgPix;
			g_dbgHitClass = self >= bodyBack ? g_dbgSelfClass : kPartNoRay;
			g_dbgHitT = tHit;
		}
#endif
	}
	// (53az) This sample's rays went past the cut-out budget (status line: RayCounter word 13).
	g_cntBudgetRays += (g_visRayBudget || g_rlR7Limit) ? 1u : 0u;  // (R7) + rays at the 64-test limit of the new cut-out rule
	g_rlR7Limit = false;
	g_visRayBudget = false;
	// (53ax) The coverage candidates' transmittance (g_visTransmit): a lit or partly lit sample keeps that share of its light -- a partial
	// shadow as the body rules' (the fractional encoding of kFlagSoftCut); tHit 0 when it was lit (no single blocker: the layers lie on or
	// near the receiver, so the denoisers keep the pattern sharp). A full shadow stays full.
	g_visTransmit = false;
	[branch] if (g_visTrans < 1.0 && !(blocked && o_shadow >= 1.0))
	{
		const float lit = (blocked ? 1.0 - o_shadow : 1.0) * g_visTrans;
		const bool wasLit = !blocked;
		if (wasLit)
			tHit = 0.0;
		blocked = true;
		o_shadow = 1.0 - lit;
#if defined(PL_DEBUG)
		if (g_dbgPix && wasLit) {
			g_dbgHit = true;
			g_dbgHitClass = kPartTransmit;  // the Shadow Blockers view: a partial shadow without one blocking hit ((54e) was kPartNoRay)
			g_dbgHitT = 0.0;
		}
#endif
	}
	g_visTrans = 1.0;
	// (53ai) Own Body: Shading Offset: a skin receiver with a smooth start (characters traced, the receiver probed): the sample's lit share
	// times VisShadingOffset(Ns . dir) -- Cycles' eval *= shift_cos_in(cosNO) folded into the visibility Lighting multiplies in. A full
	// shadow stays full; a lit or partly lit sample becomes a partial shadow (tHit 0 when it was lit: the factor is a property of the
	// receiving point, not of a blocker).
	[branch] if ((bodyRules & kBody2ShadeOffset) != 0u && bodyRule && (bodyRules & kBody2Smooth) != 0u && recv.smooth == 1u && BodyRecvOpaque(recv) &&
				 !(blocked && o_shadow >= 1.0))
	{
		const float factor = VisShadingOffset(dot(recv.ns, normalize(targetO - recv.origin)));  // (53ax) targetO: the lamp with Own-Body Shadow Toward the Lamp
		[branch] if (factor < 1.0)
		{
			const float lit = blocked ? 1.0 - o_shadow : 1.0;
#	if defined(PL_DEBUG)
			if (!blocked && g_dbgPix) {
				g_dbgHit = true;
				g_dbgHitClass = kPartShadeOffset;  // the Shadow Blockers view: a rule without a ray, at partial strength ((54e) was kPartNoRay)
				g_dbgHitT = 0.0;
			}
#	endif
			if (!blocked)
				tHit = 0.0;
			blocked = true;
			o_shadow = 1.0 - lit * factor;
		}
#	if defined(PL_DEBUG)
		DbgLightOr(factor < 1.0 ? kPLStatusShadeOffset : 0u);
		DbgLightStore(50u, asuint(factor));
#	endif
	}
#if defined(PL_DEBUG)
	if (intoSurface && g_dbgPix) {
		g_dbgHit = true;
		g_dbgHitClass = kPartNoRay;
		g_dbgHitT = 0.0;
	}
	DbgLightStore(18u, asuint(tHit));
	DbgLightStore(19u, asuint(o_shadow));
	DbgLightStore(21u, asuint(selfT));
	DbgLightOr(blocked ? kPLStatusBlocked : 0u);
#endif
	o_tHit = tHit;
	return blocked;
}

// (47i) Point Light Shadows on Water: the pixel's traced sources (idx, same slots and jitter as its own rays) traced again from
// the water surface at waterDist along this frame's view ray (normal up). 1 = lit, 0 = blocked (no denoiser: one ray each).
// (53ac) a_charTMin: the character ray's TMin (Bias.z = 53aa; 0 with kBody2WaterTMin0: a water point is never a character, the TMin hack only
// exists for a receiver's own mesh -- legs within 6 units of the water surface shadow it again).
float4 TraceFromWater(int2 p, uint4 idx, float waterDist, uint flags, float n0, float n1, float a_charTMin, inout uint rays)
{
	float4 vis = 1.0;
	const float3 W = normalize(PositionAt(p, 0.5)) * waterDist;
	const float3 N = float3(0.0, 0.0, 1.0);
	const bool newRules = (g_visAy & kRulesRayStart) != 0u;  // (R1) the error bound of the water surface's own depth
#if RO_NEW_PATH
	const float3 origin = newRules ? RayOriginScene(W, N, RayOriginDepthError(waterDist, length(PositionAt(p, 0.0)))) : RayOriginScene(W, N, RayOriginOldBias(C.Bias.x, C.Bias.y, waterDist));  // (A2) RayOriginTable.hlsli (One Start off: the old rules' row)
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
	const float3 origin = W + N * (newRules ? RayOriginDepthError(waterDist, length(PositionAt(p, 0.0))) : C.Bias.x + C.Bias.y * waterDist);
#endif
	const bool characters = (flags & kFlagCharacters) && ((g_visAy & kRulesCharTable) != 0u || !((flags & kFlagFirstPerson) && waterDist < kRoFirstPersonNear));  // (R2) water is a world surface
	const float footprint = waterDist * 2.0 * C.RenderSize.w;
	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		const uint id = idx[k] & 0x7Fu;
		if (id == 0u)
			continue;
		const PLSource src = Sources[id - 1u];
		const bool isAim = (src.Info.x & kSourceAim) != 0u;
		const bool beamLike = (src.Info.x & kSourceBeam) != 0u || isAim;
		bool opening = false;  // (53am) Softness From the Opening at the water point
		const float beamTan = beamLike ? BeamTan(src, id - 1u, W, flags, opening) : C.Bounds.w;
		const bool softBeam = beamLike && (C.Bounds.w > 0.0 || opening);
		const float3 rayTarget = isAim ? src.Spot.xyz : src.PosRadius.xyz;
		if (dot(N, rayTarget - W) <= 0.0)
			continue;  // the light is below the water surface: no shadow from here (lit)
		const float3 L0 = rayTarget - origin;
		const float len0 = length(L0);
		const float3 Ln = L0 / max(len0, 1e-3);
		const float3 helper = abs(Ln.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
		const float3 T = normalize(cross(helper, Ln));
		const float3 B = cross(Ln, T);
		const float u1 = frac(n0 + float(k) * 0.7548776662);
		const float u2 = frac(n1 + float(k) * 0.5698402910);
		float sn, cs;
		sincos(6.2831853 * u2, sn, cs);
		const float emitter = SourceEmitter(src, isAim, softBeam, len0, beamTan);  // (50a)
		const float3 target = rayTarget + (T * cs + B * sn) * (sqrt(u1) * emitter);
		const float3 L = target - origin;
		const float len = length(L);
		const float3 dir = L / max(len, 1e-3);
		float tMax = len - asfloat(src.Info.y);
		if (beamLike)
			tMax = min(tMax, ExitDistance(origin, dir));
		if (tMax <= (newRules ? 0.0 : 1.0))
			continue;
		float tHit;
		bool blocked = LightVisibilityB(kLvPointWater)(origin, dir, tMax, kSceneMask, 0.0, footprint, beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
		float waterTrans = 1.0;
		rays += 1u;
		if (!blocked && characters) {
			const bool ownLight = (src.Info.x & kSourceNoPlayer) != 0u;
			bool test = true;
			if (flags & kFlagCharCull)
				test = (!ownLight && SphereOnSegment(origin, dir, tMax, C.Spheres[0])) || SphereOnSegment(origin, dir, tMax, C.Spheres[1]);
			if (test) {
				const uint owner = src.Info.w & 0xFFFFFFu;
				const float ownerTMax = RayOriginOwnerTMax(len, C.Extra.w);
				[branch] if (newRules)
				{
					BodyRecv none = BodyRecvUnknown();
					g_visTrans = 1.0;  // (R3 / R4) the moded cut-outs' product (nothing else multiplies here: g_visTransmit is off on water rays)
					blocked = CharacterTable(none, origin, dir, tMax, ownLight ? kOthersMask : kCharacterMasks, 0u, src.Info.w & kOwnerMask, ownerTMax, 0u, footprint, 0.0, tHit);
					waterTrans = g_visTrans;
					g_visTrans = 1.0;
				}
				else if (owner != 0u)
					blocked = BlockedExcept(origin, dir, tMax, ownLight ? kNpcMask : kCharacterMasks, a_charTMin, footprint, owner, ownerTMax, tHit);
				else
					blocked = Blocked(origin, dir, tMax, ownLight ? kNpcMask : kCharacterMasks, a_charTMin, footprint, RAY_FLAG_NONE, tHit);
				rays += 1u;
			}
		}
		if (blocked)
			vis[k] = 1.0 - SourceStrength(src, false, 0.0, 0.0);  // (53q) 0 at full strength (no SSPLS on water: no kept share)
		else if (waterTrans < 1.0)
			vis[k] = 1.0 - SourceStrength(src, false, 0.0, 0.0) * (1.0 - waterTrans);  // (R3 / R4) the light through moded cut-outs, scaled as a full block is
	}
	return vis;
}

#if RO_RAY_SEGMENT
// (U2) TraceFromWater of the segment's arm: the water point is a world receiving surface (this frame's view ray at waterDist, normal up, the depth
// error bound of the water's own distance); every lamp's scene ray and character query from one segment to its sampled point (RayOriginTable.hlsli
// RaySegmentOf). The rules around the rays (a light below the water lit, the character table, the source strength) as TraceFromWater has them.
float4 TraceFromWaterSeg(int2 p, uint4 idx, float waterDist, uint flags, float n0, float n1, inout uint rays)
{
	float4 vis = 1.0;
	const float3 W = normalize(PositionAt(p, 0.5)) * waterDist;
	const float3 N = float3(0.0, 0.0, 1.0);
	const RaySurface water = RaySurfaceMake(W, N, RayOriginDepthError(waterDist, length(PositionAt(p, 0.0))), kRaySurfOpaque);
	const float3 start = RaySegmentOf(water, RayTargetToward(N, 1.0)).origin;  // the segments' start (the emitter disc faces it)
	const bool characters = (flags & kFlagCharacters) != 0u;  // (R2) water is a world surface (the character table is on in this arm)
	const float footprint = waterDist * 2.0 * C.RenderSize.w;
	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		const uint id = idx[k] & 0x7Fu;
		if (id == 0u)
			continue;
		const PLSource src = Sources[id - 1u];
		const bool isAim = (src.Info.x & kSourceAim) != 0u;
		const bool beamLike = (src.Info.x & kSourceBeam) != 0u || isAim;
		bool opening = false;  // (53am) Softness From the Opening at the water point
		const float beamTan = beamLike ? BeamTan(src, id - 1u, W, flags, opening) : C.Bounds.w;
		const bool softBeam = beamLike && (C.Bounds.w > 0.0 || opening);
		const float3 rayTarget = isAim ? src.Spot.xyz : src.PosRadius.xyz;
		if (dot(N, rayTarget - W) <= 0.0)
			continue;  // the light is below the water surface: no shadow from here (lit)
		const float3 L0 = rayTarget - start;
		const float len0 = length(L0);
		const float3 Ln = L0 / max(len0, 1e-3);
		const float3 helper = abs(Ln.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
		const float3 T = normalize(cross(helper, Ln));
		const float3 B = cross(Ln, T);
		const float u1 = frac(n0 + float(k) * 0.7548776662);
		const float u2 = frac(n1 + float(k) * 0.5698402910);
		float sn, cs;
		sincos(6.2831853 * u2, sn, cs);
		const float emitter = SourceEmitter(src, isAim, softBeam, len0, beamTan);  // (50a)
		const RaySegment seg = PointSeg(water, src, rayTarget + (T * cs + B * sn) * (sqrt(u1) * emitter), beamLike);
		if (seg.state != kRaySegEmit)
			continue;  // inside the fixture clearance: lit (U2-3, as before); no ray without a direction
		float tHit;
		bool blocked = LightVisibilityB(kLvPointWater)(seg.origin, seg.dir, seg.tMax, kSceneMask, seg.tMin, footprint, beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
		RaySegCountHit(seg, blocked, tHit);
		float waterTrans = 1.0;
		rays += 1u;
		if (!blocked && characters) {
			const bool ownLight = (src.Info.x & kSourceNoPlayer) != 0u;
			bool test = true;
			if (flags & kFlagCharCull)
				test = (!ownLight && SphereOnSegment(seg.origin, seg.dir, seg.tMax, C.Spheres[0])) || SphereOnSegment(seg.origin, seg.dir, seg.tMax, C.Spheres[1]);
			if (test) {
				BodyRecv none = BodyRecvUnknown();
				g_visTrans = 1.0;  // (R3 / R4) the moded cut-outs' product (nothing else multiplies here: g_visTransmit is off on water rays)
				blocked = CharacterTable(none, seg.origin, seg.dir, seg.tMax, ownLight ? kOthersMask : kCharacterMasks, 0u, src.Info.w & kOwnerMask, seg.ownerTMax, 0u, footprint, 0.0, tHit);
				RaySegCountHit(seg, blocked, tHit);
				waterTrans = g_visTrans;
				g_visTrans = 1.0;
				rays += 1u;
			}
		}
		if (blocked)
			vis[k] = 1.0 - SourceStrength(src, false, 0.0, 0.0);  // (53q) 0 at full strength (no SSPLS on water: no kept share)
		else if (waterTrans < 1.0)
			vis[k] = 1.0 - SourceStrength(src, false, 0.0, 0.0) * (1.0 - waterTrans);  // (R3 / R4) the light through moded cut-outs, scaled as a full block is
	}
	return vis;
}
#endif

// (50n) Memoryless Per-Pixel Choice: the sun gate's sun visibility, spatially filtered: the mean of this frame's sun rays (SunVisibility.x, one
// binary sample per pixel) over 3 x 3 taps at a 2-pixel stride (a 5 x 5 footprint), each tap only where it shows this surface (its distance from
// the camera within 2 % + 4 units of P's, the history test of the denoisers). One binary ray per pixel made the gate flicker per pixel and frame
// in sun penumbrae (a point light passing / failing it with the noise); the filtered value is this frame's data only (no history).
#if RO_SURFACE_HIT
// (U1-3) RayCounter words 384 - 387 (Backend kPointNoAnswerWord ..., between the coverage words and PL_NEARSKIP's kNearSkipWordBase): [384] pixels
// of this pass without an answer, [385] the hair pass's skin receivers without one, [386] of them filled from the group, [387] fallen back.
static const uint kNoAnswerWord = 384u, kHairNoAnswerWord = 385u, kHairFilledWord = 386u, kHairFallbackWord = 387u;
// (U1-3) [388] of the hair pass's filled skin receivers, those with lamps traced at the pixel: their lamp fields stay "none" (the donor's
// slots are another pixel's ranking), so those lamps take Lighting's path without a hair-pass answer: fallen back.
static const uint kHairLampFallbackWord = 388u;
// (U2-3) The ray segment's counters (RayOriginTable.hlsli RO_SEG_COUNTERS_FLUSH: receiving-triangle hits from an unlifted start, from a lifted start with Ng . dir > 0 / <= 0, hits behind the light, empty intervals):
// [389 - 393] this pass's rays (not counted by the PL_NEARSKIP variants: their per-pixel words start at kNearSkipWordBase), [394 - 398] the hair pass's
// (Backend kPointSegWord / kHairSegWord).
static const uint kPointSegWord = 389u, kHairSegWord = 394u;
#endif
#if RO_SURFACE_HIT
// (U1-3) The sun trace's no-answer codes (RayTracing/Common.hlsli RTSunFilled / RTSunFallback: .y 128 / 255 filled from its surface, 255 / 255
// fallen back to the engine's mask). Neither is a sample of the gate's filter; at the pixel itself a fallen-back sun has no ray-traced answer
// (0: no sun term, the gate skips no lamp on it), a filled one its filled value. Read only on the frames whose sun output carries the codes
// (kFlagSunCodes, the C++ sets it as Combine's: a traced sun, not a coverage debug view, whose class owns .y): never a debug class read as a code.
static const uint kFlagSunCodes = 32u;  // RayTracing.cpp kPointFlagSunCodes (free since 47n)
static bool g_sunCodes = false;
bool SunNoSample(float4 a_sun)
{
	if (!g_sunCodes)
		return false;
	const float c = a_sun.y * 255.0;
	return abs(c - 128.0) < 0.5 || c > 254.5;
}
float SunGateAt(float4 a_sun)
{
	return g_sunCodes && a_sun.y * 255.0 > 254.5 ? 0.0 : a_sun.x;
}
#endif
float FilteredSunVisibility(int2 p, float dist, int2 maxP)
{
	float sum = 0.0, count = 0.0;
	[unroll] for (int dy = -2; dy <= 2; dy += 2)
	{
		[unroll] for (int dx = -2; dx <= 2; dx += 2)
		{
			const int2 q = clamp(p + int2(dx, dy), int2(0, 0), maxP);
			const float dq = abs(DepthMask[q]);
			[branch] if (dq > 0.0 && dq < 0.999999)
			{
				const float distQ = length(PositionAt(q, dq));
#if RO_SURFACE_HIT
				const float4 sunQ = SunVisibility[q];
				if (HR_AcceptAt(distQ - dist, dist, 0.0, kHRNear) && !SunNoSample(sunQ)) {  // (stage C) the one test; (U1-3) no code
					sum += sunQ.x;
					count += 1.0;
				}
#else
				if (HR_AcceptAt(distQ - dist, dist, 0.0, kHRNear)) {  // (stage C) the one test
					sum += SunVisibility[q].x;
					count += 1.0;
				}
#endif
			}
		}
	}
#if RO_SURFACE_HIT
	return count > 0.0 ? sum / count : SunGateAt(SunVisibility[p]);
#else
	return count > 0.0 ? sum / count : SunVisibility[p].x;
#endif
}

// (53aj) TraceHairCS.hlsl includes this file for its helpers (PL_HAIR_PASS) and has a main of its own.
#if !defined(PL_HAIR_PASS)
// (D9-56) The new rules' own variants (RT_NEW_RULES, picked by the Backend when the rules word has kRulesRayStart), as TraceShadowsCS: the old
// variants see none of the new rules' bits (RayTracing::TraceRulesWord sets kRulesCharTable / kRulesCarried / kRulesMarks only with
// kRulesRayStart) and no family bits (RayTracing::FamilyBits is non-zero only under the new rules: FamilyWhyNot), so R1 / R2 and the R6 table
// code fold away; the new variants see kRulesRayStart always. The debug tools (PL_DEBUG), the capture record (PL_NEARSKIP), Count Unanswered
// Lights (RT_COUNT_UNANSWERED) and the replay-only policies keep both at run time (diagnostic shaders, one kernel for either rule set).
#if defined(RT_NEW_RULES)
#	define PL_RULES_ARM 1
#elif defined(PL_DEBUG) || defined(PL_NEARSKIP) || defined(RT_COUNT_UNANSWERED) || defined(RT_POLICY_HAIR_TWIN) || defined(RT_POLICY_SCENE_OFFSET) || \
	defined(RT_POLICY_COVER) || defined(RT_POLICY_RECORD3)
#	define PL_RULES_ARM 2
#else
#	define PL_RULES_ARM 0
#endif
uint PointRulesWord()
{
	const uint w = uint(C.Params.y) >> 10u;
#if PL_RULES_ARM == 1
	return w | kRulesRayStart;
#elif PL_RULES_ARM == 2
	return w;
#else
	return w & ~(kRulesRayStart | kRulesCharTable | kRulesCarried | kRulesMarks);
#endif
}
uint PointFamilyBits()
{
#if PL_RULES_ARM == 0
	return 0u;
#else
	return Sources[kFamHeaderRecord].Info.x;
#endif
}

groupshared float3 gsMin[64];
groupshared float3 gsMax[64];
groupshared uint gsMask[4];  // [0 - 1] the table's sources, (R6) [2 - 3] the group-only sources (kFamGroupRecord)
groupshared uint gsOpening[64];  // (53am) the probe group's ray codes (OpeningProbe), packed after the first barrier

// (53am) Softness From the Opening: one probe ray (thread a_i of probe group j) of the record pr = Sources[kOpeningProbeBase + j]:
// PosRadius = the light (camera-relative), w the depth code's scale tNorm; Atten = the spot direction, w the cone's tan; Spot = the pass's
// region in the cone's unit disc (x, y centre, z radius), w the pass (0 / 1); Info.x = token (0 = none), Info.y = the light's reach (float).
// The ray (BeamOpening.h ProbePoint: Vogel point i of the pass, the same expression) runs from a margin before where it enters the interior's
// box until its first hit, culling back faces: the mirror of the beam rays' kBeamCull (they run the other way), so it stops on exactly the
// surfaces that block them. Cut-outs are see-through but counted (a patterned window). Returns the 10-bit code: bit 9 = crossed a cut-out,
// bits 0 - 8: 0 = never entered the box, 511 = no hit (left the box or the reach), else 1 + t / tNorm x 509.
uint OpeningProbe(PLSource pr, uint a_i)
{
	const float pass = pr.Spot.w;
	const float r = sqrt((float(a_i) + (pass > 0.5 ? 0.75 : 0.25)) / 64.0);
	const float phi = float(a_i) * 2.3999632 + (pass > 0.5 ? 3.14159265 : 0.0);
	float sn, cs;
	sincos(phi, sn, cs);
	const float2 xy = pr.Spot.xy + pr.Spot.z * r * float2(cs, sn);
	const float3 D = pr.Atten.xyz;
	const float3 helper = abs(D.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
	const float3 T = normalize(cross(helper, D));
	const float3 B = cross(D, T);
	const float3 dir = normalize(D + (T * xy.x + B * xy.y) * pr.Atten.w);
	const float3 lo = float3(C.Rect.x, C.Rect.y, C.Bounds.x);
	const float3 hi = float3(C.Rect.z, C.Rect.w, C.Bounds.y);
	float t0 = 0.0, t1 = 1e30;
	bool inside = true;
	[unroll] for (uint a = 0u; a < 3u; ++a)
	{
		if (abs(dir[a]) < 1e-9) {
			inside = inside && pr.PosRadius[a] >= lo[a] && pr.PosRadius[a] <= hi[a];
		} else {
			float ta = (lo[a] - pr.PosRadius[a]) / dir[a], tb = (hi[a] - pr.PosRadius[a]) / dir[a];
			t0 = max(t0, min(ta, tb));
			t1 = min(t1, max(ta, tb));
		}
	}
	const float tEnd = min(t1 + C.Bounds.z, asfloat(pr.Info.y));
	if (!inside || t0 >= tEnd)
		return 0u;
	const float ts = max(t0 - C.Bounds.z, 0.0);  // a margin before the box: the room's own outer faces lie on its boundary
	RayDesc ray;
	ray.Origin = RayOriginAlong(pr.PosRadius.xyz, dir, ts);  // (A2) RayOriginTable.hlsli (from the light, a margin before the box)
	ray.Direction = dir;
	ray.TMin = 0.0;
	ray.TMax = tEnd - ts;
	RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_CULL_BACK_FACING_TRIANGLES, kSceneMask, ray);
	bool cutout = false;
	uint candidates = 0u;
	while (q.Proceed()) {
		if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE) {
			cutout = true;  // see-through (not committed), counted
			if (++candidates >= 64u)
				q.Abort();
		}
	}
	uint code = 511u;
	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
		code = 1u + uint(round(saturate((ts + q.CommittedRayT()) / max(pr.PosRadius.w, 1.0)) * 509.0));
	return code | (cutout ? 512u : 0u);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex)
{
	// (R6) Under the family bit the wall-test area holds the group-only sources (kFamGroupRecord): no wall test.
	const uint famBits = PointFamilyBits();  // (D9-56) 0 in the old variants
	const uint groupScan = (famBits & kFamLightSelection) != 0u ? min(asuint(Sources[kFamHeaderRecord].PosRadius.x), kFamGroupRecords) : 0u;
	// (53s) Merge Far Lights: Not Through Walls: the first group answers this frame's wall tests (kPairRecordBase), one per thread.
	if (dtid.x < 8u && dtid.y < 8u && gi < kPairRecords && (famBits & kFamLightSelection) == 0u) {
		const PLSource pr = Sources[kPairRecordBase + gi];
		if (pr.Info.x != 0u) {
			const float3 pd = pr.Atten.xyz - pr.PosRadius.xyz;
			const float plen = length(pd);
			const float pt0 = max(pr.PosRadius.w, 0.0), pt1 = plen - max(pr.Atten.w, 0.0);
			bool pairBlocked = false;
			if (plen > 1e-3 && pt1 > pt0) {
				RayDesc pray;
				pray.Origin = pr.PosRadius.xyz;  // (A2) at the light itself: a point in air, RayOriginTable kRoAirStart (no offset)
				pray.Direction = pd / plen;
				pray.TMin = pt0;
				pray.TMax = pt1;
				RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_CULL_NON_OPAQUE> pq;
				pq.TraceRayInline(Scene, RAY_FLAG_NONE, kSceneMask, pray);
				pq.Proceed();
				pairBlocked = pq.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
			}
			RayCounter.Store((kPairWordBase + gi) * 4u, ((pr.Info.x & 0x3FFFFFFFu) << 2u) | (pairBlocked ? 2u : 1u));
		}
	}
	// (53am) Softness From the Opening: groups (1, 0) and (2, 0) answer this frame's opening probes, one ray per thread (packed after the
	// first barrier). The record is zero (no probe) whenever the switch is off.
	const bool openingGroup = dtid.y < 8u && dtid.x >= 8u && dtid.x < 8u + 8u * kOpeningProbeSlots;
	const uint openingSlot = dtid.x / 8u - 1u;
	PLSource openingRec = (PLSource)0;
	[branch] if (openingGroup)
	{
		openingRec = Sources[kOpeningProbeBase + openingSlot];
		gsOpening[gi] = openingRec.Info.x != 0u ? OpeningProbe(openingRec, gi) : 0u;
	}
	// No early return before the barriers: every thread reaches them.
	const int2 p = int2(dtid.xy);
	const uint flags = asuint(C.Params.z);
	const uint scanWord = uint(C.Params.x);                // (53t) the sources to scan + 256 x the second flag word
	const uint scan = min(scanWord & 0xFFu, 64u);
	const uint bodyRules = scanWord >> 8u;
	// (53al) Params.w: K (bits 0 - 2) | kParamHairDensity | kParamClothCov | the hair density x 255 << 5 (RayTracing.cpp; all exact in a float).
	const uint paramWord = uint(C.Params.w);
	g_visAy = PointRulesWord();  // (53ay) (D9-56) the variant's rules
	g_visAz = (g_visAy >> 5u) & 3u;  // (53az)
#if defined(RT_NEW_RULES) || defined(PL_DEBUG)
	g_roFix = (PointFamilyBits() >> kFamRoFixShift) & (kRoFixSheet | kRoFixTrust | kRoFixSmooth | kRoFixSoftTerm | kRoFixSkinMap);  // (fix54m) 0 in the old variants; (54n D1) + bit 15; (54p item 5) + bit 16
#else
	g_roFix = (PointFamilyBits() >> kFamRoFixShift) & (kRoFixSheet | kRoFixTrust | kRoFixSmooth);  // (fix54m) 0 in the old variants
#endif
#if defined(VIS_SKIN_MAP)
	g_roFix |= (PointFamilyBits() & kFamSkinFade) != 0u ? kRoFixSkinFade : 0u;  // (V1 F2) family bit 18 by name (bit 17 above the shift is kFamOneStart)
#endif
#if defined(RT_POLICY_HAIR_TWIN) || defined(RT_POLICY_SCENE_OFFSET)  // (S0.4 round 4) the replay-only policies
	g_visBb = (g_visAy >> 7u) & 7u;  // (S0.4 round 6) + bit 9 kVisBbSheet  // bit 7 kVisBbTwin, bit 8 kVisBbSceneRef (set only by tools\screplay)
#endif
	[branch] if ((paramWord & kParamHairDensity) != 0u)
	{
		g_visHairDensity = float((paramWord >> 5u) & 0xFFu) * (1.0 / 255.0);
	}
	g_visClothCov = (paramWord & kParamClothCov) != 0u;
	g_visClothStrength = float((paramWord >> kParamClothStrengthShift) & 0xFFu) * (1.0 / 255.0);  // (53ax)
	g_visTransmitOn = (paramWord & kParamTransmit) != 0u;                                          // (53ax)
	g_aimOwnLamp = (paramWord & kParamAimOwnLamp) != 0u;  // (53ax)
	[branch] if ((bodyRules & kBody2HairStoch) != 0u || (paramWord & (kParamHairDensity | kParamClothCov)) != 0u || g_visAz != 0u)
	{
		VisSetPixelSeed(uint2(p), PLFrame());  // (53af) C.: the own-hair random numbers' pixel seed ((53al) and Hair Shadow Density / clothing coverage)
	}
#if defined(RT_ALPHA)
	g_visLayersOn = true;  // (R3 / R4) moded records multiply on every point ray (records carry a mode only while their family is on)
	VisSetLayerSeed(uint2(p), PLFrame());
#endif
	const bool wide = (flags & kFlagWide) != 0u;  // (48a) K 5 - 6: slots 4 - 5 in PLWide
	const uint K = clamp(paramWord & 7u, 1u, wide ? 6u : 4u);
	// (48c) Extra Lights Where Crowded: the ranking keeps 6 entries (ranks K..5 are the extra candidates); off: K, as 48b.
	const bool extra = (flags & kFlagExtra) != 0u && K < 6u;
	const uint KR = extra ? 6u : K;
	const bool inside = all(float2(p) < C.RenderSize.xy);
	const float depth = inside ? abs(DepthMask[p]) : 0.0;
	bool valid = inside && depth < 0.999999 && depth > 0.0;
	float3 P = 0.0;
	if (valid) {
		P = PositionAt(p, depth);
		valid = !(P.x < C.Rect.x || P.y < C.Rect.y || P.x > C.Rect.z || P.y > C.Rect.w);
	}

	// The group's box, then the sources whose sphere reaches it.
	gsMin[gi] = valid ? P : float3(1e30, 1e30, 1e30);
	gsMax[gi] = valid ? P : float3(-1e30, -1e30, -1e30);
	if (gi < 4u)
		gsMask[gi] = 0u;
	GroupMemoryBarrierWithGroupSync();
	// (53am) The probe group's words: token, then three 10-bit ray codes per word (BeamOpening.h Unpack).
	[branch] if (openingGroup && openingRec.Info.x != 0u && gi < kOpeningWordsPerProbe)
	{
		uint word = openingRec.Info.x;
		if (gi > 0u) {
			const uint r0 = (gi - 1u) * 3u;
			word = gsOpening[r0] | (r0 + 1u < 64u ? gsOpening[min(r0 + 1u, 63u)] << 10u : 0u) | (r0 + 2u < 64u ? gsOpening[min(r0 + 2u, 63u)] << 20u : 0u);
		}
		RayCounter.Store((kOpeningWordBase + openingSlot * kOpeningWordsPerProbe + gi) * 4u, word);
	}
	[unroll] for (uint s = 32u; s > 0u; s >>= 1u)
	{
		if (gi < s) {
			gsMin[gi] = min(gsMin[gi], gsMin[gi + s]);
			gsMax[gi] = max(gsMax[gi], gsMax[gi + s]);
		}
		GroupMemoryBarrierWithGroupSync();
	}
	if (gi < scan && gsMin[0].x <= gsMax[0].x) {
		const PLSource src = Sources[gi];
		const float3 c = clamp(src.PosRadius.xyz, gsMin[0], gsMax[0]);
		const float3 e = c - src.PosRadius.xyz;
		if (src.Atten.w > 0.0 && dot(e, e) < src.PosRadius.w * src.PosRadius.w)
			InterlockedOr(gsMask[gi >> 5], 1u << (gi & 31u));
	}
	// (R6) The group-only sources reaching the box (same test).
	if (gi < groupScan && gsMin[0].x <= gsMax[0].x) {
		const PLSource gsrc = Sources[kFamGroupRecord + gi];
		const float3 c = clamp(gsrc.PosRadius.xyz, gsMin[0], gsMax[0]);
		const float3 e = c - gsrc.PosRadius.xyz;
		if (gsrc.Atten.w > 0.0 && dot(e, e) < gsrc.PosRadius.w * gsrc.PosRadius.w)
			InterlockedOr(gsMask[2u + (gi >> 5)], 1u << (gi & 31u));
	}
	GroupMemoryBarrierWithGroupSync();

	if (!inside)
		return;
	// (46g) Last frame's sources of this pixel (read before it is overwritten): stickiness and the churn count.
	// (47z, kFlagStickyReproject) For a traced surface: at the pixel it had last frame (camera only; nothing there = no sticky source).
	const bool beamRange = (flags & kFlagBeamRange) != 0u;
	// (48a) Last frame's slots 4 - 5 only when last frame's trace wrote them (else 0: no sticky bonus, nothing churned).
	const bool widePrev = wide && (flags & kFlagWidePrev) != 0u;
	uint4 prevIdx = 0u;
	uint2 prevIdx2 = 0u;
	[branch] if ((flags & kFlagStickyReproject) && valid)
	{
		const PLSource m = Sources[kReprojectRecord];
		const float4 P1 = float4(P, 1.0);
		const float4 prevClip = float4(dot(m.PosRadius, P1), dot(m.Atten, P1), dot(m.Spot, P1), dot(asfloat(m.Info), P1));
		if (prevClip.w > 1e-6) {
			const float2 prevUv = float2(prevClip.x / prevClip.w * 0.5 + 0.5, 0.5 - prevClip.y / prevClip.w * 0.5);
			if (all(prevUv >= 0.0) && all(prevUv < 1.0)) {  // (false for NaN)
				const int2 prevP = min(int2(prevUv * C.RenderSize.xy), int2(C.RenderSize.xy) - 1);
				// (50l) Same Surface Only: last frame's surface at prevP must be this one (its view depth vs the reprojected w).
				bool sameSurface = true;
				[branch] if (flags & kFlagStickySameSurface)
				{
					const float3 r3 = asfloat(m.Info.xyz);
					const float p22 = dot(m.Spot.xyz, r3) / max(dot(r3, r3), 1e-20);
					const float p23 = m.Spot.w - p22 * asfloat(m.Info.w);
					const float zPrev = abs(DepthPrev[prevP]);
					const float wPrev = (zPrev > 0.0 && zPrev < 0.999999 && abs(zPrev - p22) > 1e-12) ? p23 / (zPrev - p22) : -1.0;
					sameSurface = wPrev > 0.0 && HR_AcceptAt(wPrev - prevClip.w, prevClip.w, 0.0, kHRHistoryRadial);  // (stage C) the one test
				}
				[branch] if (sameSurface)
				{
					prevIdx = uint4(PLIdxPrev[prevP] * 255.0 + 0.5) & 0x7Fu;
					[branch] if (widePrev)
						prevIdx2 = uint2(PLWidePrev[prevP].xy * 255.0 + 0.5) & 0x7Fu;
				}
			}
		}
	}
	else
	{
		prevIdx = uint4(PLIdx[p] * 255.0 + 0.5) & 0x7Fu;
		[branch] if (widePrev)
			prevIdx2 = uint2(PLWide[p].xy * 255.0 + 0.5) & 0x7Fu;
	}
	// (50n) Memoryless Per-Pixel Choice: last frame's sources are read only for the churn count, never for the choice.
	const bool memoryless = (flags & kFlagMemoryless) != 0u;
	const bool remainder = (flags & kFlagRemainder) != 0u;  // (50n)
	// (R6, spec-r6-r8 2.3) New Rules: Light Selection: the header record's family bit (set by the producer only while its table is in Sources). It
	// needs the remainder ratio (fixed on). Per pixel: the top K by contribution, no stickiness, no body-first rank, no share cut; one floor
	// (the absolute minimum, raised by the sun gate as a ray budget); every light that holds no slot (engine-map lights, spots and window beams
	// included) joins the ratio group, a slotted light with its band remainder (p - w) C; the band weights go to PLBand for PointResolveCS.
	const bool r6 = remainder && (famBits & kFamLightSelection) != 0u;
	// (R6, D9-55) the extra ranks past K keep the crowding test (their light holds kExtraShare of the pixel's point light, no memory) unless
	// New Rules: Extra Ranks Without Crowding Test (kFamExtraNoCrowd, A/B, default off). Without it the extra ranks were traced 5 x as often.
	const bool r6Crowd = r6 && (famBits & kFamExtraNoCrowd) == 0u;
	const uint2 maskG = r6 ? uint2(gsMask[2], gsMask[3]) : uint2(0u, 0u);  // (R6) group-only sources of the tile
	const bool sticky = (flags & kFlagSticky) != 0u && !memoryless && !r6;
	const uint2 mask = uint2(gsMask[0], gsMask[1]);
#if defined(PL_DEBUG)
	// (53z) The diagnostics' mode (DebugTools.hlsli table header): which output this frame wants.
	const uint dbgMode = DbgTableMode();
	const uint dbgLightSel = (dbgMode >> 4u) & 0xFu;
	const bool dbgPixelOut = (dbgMode & 0xFu) == kDbgViewBlockers && dbgLightSel != kDbgLightSun;
	{
		const uint dbgPx = DbgTable.Load(kDbgWordPixel * 4u);
		g_dbgProbePx = (dbgMode & 0x100u) != 0u && uint(p.x) == (dbgPx & 0xFFFFu) && uint(p.y) == (dbgPx >> 16u);
	}
	g_dbgCandBase = kProbeCandBase;
	g_dbgCandStride = kProbeCandPerLight;
	g_dbgCandMax = kProbeCandMax;
	if (g_dbgProbePx) {
		DbgHeaderStore(0u, kProbeMagic);
		DbgHeaderStore(1u, DbgTable.Load(kDbgWordSerial * 4u));
		DbgHeaderStore(2u, uint(p.x) | (uint(p.y) << 16u));
		DbgHeaderStore(3u, (valid ? 1u : 0u) | (all(mask == 0u) ? 256u : 0u));
		DbgHeaderStore3(4u, P);
		DbgHeaderStore(7u, asuint(DepthMask[p]));
		DbgHeaderStore(8u, asuint(length(P)));
		DbgHeaderStore(30u, flags);
		DbgHeaderStore(31u, scanWord >> 8u);
		DbgHeaderStore(32u, K);
		DbgHeaderStore(62u, asuint(float(PLFrame())));
		[unroll] for (uint dl = 0u; dl < kProbeLights; ++dl)
		{
			DbgProbe.Store((kProbeLightBase + dl * kProbeLightWords) * 4u, 0u);  // no light in this record (yet)
			[unroll] for (uint dw = 51u; dw <= 56u; ++dw)  // (54p item 5) + 54 - 56; (54n D2) the soft terminator / horizon words: none until a new-rules sample writes them
				DbgProbe.Store((kProbeLightBase + dl * kProbeLightWords + dw) * 4u, 0u);
			DbgProbe.Store((kProbeLightBase + dl * kProbeLightWords + 1u) * 4u, 0u);
		}
		DbgProbe.Store((kProbeLightBase + kProbeRecvLight * kProbeLightWords + 32u) * 4u, 0u);
	}
	if (dbgPixelOut && (!valid || all(mask == 0u)))
#if defined(RT_POLICY_RECORD3)
		DbgPixel[p] = uint4(0x80000000u, 0u, 0u, 0u);  // no traced light here
#else
		DbgPixel[p] = uint2(0x80000000u, 0u);  // no traced light here
#endif
#endif
	if (!valid || all(mask == 0u)) {
		RL_UNANSWERED_ADD(0u, valid ? 1u : 0u);  // (S3.1a) N1
		PLVis[p] = 1.0;
		PLIdx[p] = 0.0;
		[branch] if (wide)
			PLWide[p] = float4(0.0, 0.0, 1.0, 1.0);
		[branch] if (remainder)
			PLRem[p] = float4(1.0, 0.0, 0.0, 1.0);  // (50n) no remainder sample
		[branch] if (r6)
			PLBand[p] = 0u;  // (R6) no slot
		const uint emptied = WaveActiveCountBits(any(prevIdx != 0u) || any(prevIdx2 != 0u));
		if (WaveIsFirstLane() && emptied > 0u) {
			uint previousChurn;
			RayCounter.InterlockedAdd(kChurnWord * 4u, emptied, previousChurn);
		}
		return;
	}
#if defined(RT_NEW_RULES) || defined(PL_DEBUG)
	// (54n D1) Soft Terminator on Characters: the pixel's shading normal (applied only to character receivers with a horizon, SlotRayNew).
#	if RO_SURFACE_HIT
	// (U3-1 / U3-3) Only for the switch-off arm of New Rules: Character Table (contract E2: SlotRayNew's trace-side term and the Skin Facing rule); the
	// segment's arm (Ray Start and Character Table both on) reads no shading normal.
	[branch] if ((g_roFix & (kRoFixSoftTerm | kRoFixSkinMap)) != 0u && (g_visAy & (kRulesRayStart | kRulesCharTable)) != (kRulesRayStart | kRulesCharTable))
#	else
	[branch] if ((g_roFix & (kRoFixSoftTerm | kRoFixSkinMap)) != 0u)  // (54p item 5) the Skin Facing rule reads it too
#	endif
	{
		g_shadeN = VisShadeNormalDecode(asuint(ShadeNormal[p]));
	}
#endif

	// Normal from depth: per axis the neighbour with the smaller depth step (as the sun trace).
	const int2 maxP = int2(C.RenderSize.xy) - 1;
	const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
	const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
	const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
#if RO_NEW_PATH
	const float dist = length(P);
	const float3 V = dist > 0.0 ? -P / dist : float3(0, 0, 1);
	const float3 N = RtDepthNormal(P, depth, dl, dr, du, dd, PositionAt(pl, dl), PositionAt(pr, dr), PositionAt(pu, du), PositionAt(pd, dd), V, kRtNormalFlip);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule production variants: the former lines (spec-r1-r2 A13), deleted with the old arm
	const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - PositionAt(pl, dl) : PositionAt(pr, dr) - P;
	const float3 dy = abs(du - depth) < abs(dd - depth) ? P - PositionAt(pu, du) : PositionAt(pd, dd) - P;
	const float dist = length(P);
	const float3 V = dist > 0.0 ? -P / dist : float3(0, 0, 1);
	float3 N = cross(dy, dx);
	const float nLen = length(N);
	N = nLen > 1e-12 ? N / nLen : V;
	if (dot(N, V) < 0.0)
		N = -N;
#endif
	// (47x, kFlagCurvedRanking) The ranking's normal: the 1-pixel normal averaged with one fitted over the 2-pixel neighbours (per axis
	// the side with the smaller depth step, as above), unless the wider one straddles an edge (more than 60 degrees apart); the ray
	// origin, the surface probe and the sun gate keep the 1-pixel normal.
	const bool curved = (flags & kFlagCurvedRanking) != 0u;
	const float rankWrap = curved ? kRankWrap : 0.0;
	float3 NRank = N;
	[branch] if (curved)
	{
		const int2 pl2 = int2(max(p.x - 2, 0), p.y), pr2 = int2(min(p.x + 2, maxP.x), p.y);
		const int2 pu2 = int2(p.x, max(p.y - 2, 0)), pd2 = int2(p.x, min(p.y + 2, maxP.y));
		const float dl2 = abs(DepthMask[pl2]), dr2 = abs(DepthMask[pr2]), du2 = abs(DepthMask[pu2]), dd2 = abs(DepthMask[pd2]);
#if RO_NEW_PATH  // (A2) Common/SurfaceNormal.hlsli: no normal = none to average in
		const float3 N2 = RtDepthNormal(P, depth, dl2, dr2, du2, dd2, PositionAt(pl2, dl2), PositionAt(pr2, dr2), PositionAt(pu2, du2), PositionAt(pd2, dd2), V,
			kRtNormalFlip | kRtNormalZero);
		if (any(N2 != 0.0) && HR_Accept(0.0, 1.0, N2, N, kHRNormal60))  // (stage C) the one test (54p merge: also in A2's new-path copy)
			NRank = normalize(N + N2);
#else  // the old-rule production variants: the former lines (spec-r1-r2 A13), deleted with the old arm
		const float3 dx2 = abs(dl2 - depth) < abs(dr2 - depth) ? P - PositionAt(pl2, dl2) : PositionAt(pr2, dr2) - P;
		const float3 dy2 = abs(du2 - depth) < abs(dd2 - depth) ? P - PositionAt(pu2, du2) : PositionAt(pd2, dd2) - P;
		float3 N2 = cross(dy2, dx2);
		const float n2Len = length(N2);
		if (n2Len > 1e-12) {
			N2 /= n2Len;
			if (dot(N2, V) < 0.0)
				N2 = -N2;
			if (HR_Accept(0.0, 1.0, N2, N, kHRNormal60))  // (stage C) the one test
				NRank = normalize(N + N2);
		}
#endif
	}
	// (46y) Is this surface a traced caster (an occluder for other pixels' Screen Space Point Light Shadows)?
	bool rtSurface = false;
	bool probeShared = false;
	[branch] if (flags & kFlagRtSurface)
	{
		// (47q, kFlagSunProbe) The sun pass probed this pixel the same way (same depth, rect, depth normal, opaque-forced probe against
		// every instance): its result. (47r) The non-alpha variant too (its probe culls the cut-outs): the sun pass then marks a pixel
		// probed only where its hit was on a forced-opaque instance or there was none (TraceShadowsCS kFlagProbeShareOpaque).
		const uint sunFlags = (flags & kFlagSunProbe) ? uint(SunVisibility[p].w * 255.0 + 0.5) : 0u;
		probeShared = (sunFlags & kSunOutProbed) != 0u;
		rtSurface = probeShared ? (sunFlags & kSunOutRtSurfaceRaw) != 0u : SurfaceProbe(P, V, N, dist);
	}
	const bool darkSide = (flags & kFlagNoiseDarkSide) != 0u;  // (48k)
	const bool softCut = (flags & kFlagSoftCut) != 0u;         // (49m)
	// (53r) No Patches on Bodies: a body pixel (character skin, marked by PrepareCS in DepthMask's lowest mantissa bit; only with a body
	// switch on is the bit a mark) and its switches.
#if RO_SURFACE_HIT
	// (F2-D) The new rules' arm (Ray Start and Character Table): a body pixel is the entry's alone (below: its opaque receiver), never last frame's mark.
	bool bodyPixel = softCut && (flags & (kFlagBodyBeam | kFlagBodyLamp)) != 0u && (g_visAy & (kRulesRayStart | kRulesCharTable)) != (kRulesRayStart | kRulesCharTable) &&
	                 (asuint(DepthMask[p]) & 1u) != 0u;
#else
	bool bodyPixel = softCut && (flags & (kFlagBodyBeam | kFlagBodyLamp)) != 0u && (asuint(DepthMask[p]) & 1u) != 0u;
#endif
	const bool newRules = (g_visAy & kRulesRayStart) != 0u;    // (R1)
	const bool charTable = (g_visAy & kRulesCharTable) != 0u;  // (R2)
	const bool firstPerson = (flags & kFlagFirstPerson) != 0u;
	g_roDepthErr = RayOriginDepthError(dist, length(PositionAt(p, 0.0)));
	g_roTracedErr = RayOriginTracedError(dist);
#if RO_SURFACE_HIT
	g_surfHit = SurfaceHitNone();
	g_surfPixel = SURFACE_PIXEL_AT(p, depth);  // (U1-2) the pixel as the receiving surface's entry sees it, the same in every pass
	g_sunCodes = (flags & kFlagSunCodes) != 0u;  // (U1-3) the sun output carries its no-answer codes this frame
#endif
	const bool characters = (flags & kFlagCharacters) && (charTable || !(firstPerson && dist < kRoFirstPersonNear));
	RL_UNANSWERED_ADD(7u, ((flags & kFlagCharacters) && !characters) ? 1u : 0u);  // (S3.1a) N12
	// (53v item 6) No Shadow Ghost Next to Bodies: with characters in the BVH a marked pixel takes the body rules only where the receiver probe
	// finds a character at the pixel itself (before the ranking, which the rules change); the probe's answer is the receiver for its rays.
	BodyRecv recv = BodyRecvUnknown();  // (53r) the receiving character (probed on first need)
	uint bodyProbeRays = 0u;
	// (R1) One receiver probe for every pixel inside a character's bounds (opaque and cut-out); the old rules' probes are skipped. (R2) The hidden
	// third-person body is never a receiver in first person; an actor pixel of no other actor is the view model.
	[branch] if (newRules && characters)
	{
		recv.code = 0u;
		[branch] if (PointInSphere(P, C.Spheres[0], kClothBoundsMargin) || PointInSphere(P, C.Spheres[1], kClothBoundsMargin))
		{
			recv = ReceiverAt(P, V, N, dist, firstPerson && charTable ? kOthersMask : kCharacterMasks, dist * 2.0 * C.RenderSize.w,
				(g_visAy & kRulesMarks) != 0u && (asuint(DepthMask[p]) & 3u) != 0u, bodyProbeRays);
		}
#if defined(VIS_SKIN_MAP)
		// (54p item 5) Skin Facing From the Normal Map: does the rule run at this pixel (skin mark bit 0, the receiver, its shading normal)?
#	if RO_SURFACE_HIT
		// (U3-1) Only in the switch-off arm of New Rules: Character Table (contract E2); the segment's arm reads no normal map.
		[branch] if ((g_roFix & kRoFixSkinMap) != 0u && !charTable)
#	else
		[branch] if ((g_roFix & kRoFixSkinMap) != 0u)
#	endif
		{
			SkinMapBegin(recv, (g_visAy & kRulesMarks) != 0u && (asuint(DepthMask[p]) & 1u) != 0u, g_shadeN);
		}
#endif
#if RO_SURFACE_HIT
		// (54r F2) No view model rule (as the sun: TraceShadowsCS): a pixel without an answer traces no lamp (NO ANSWER, below); g_viewModel stays
		// false. The first-person view's marks are left out where they are made (PrepareCS).
#else
		g_viewModel = firstPerson && charTable && recv.smooth == kRecvMissed && PointInSphere(P, C.Spheres[0], 0.0) && dist < kRoFirstPersonNear;  // it sits in the camera: inside the player's bounds
#endif
		bodyPixel = softCut && (flags & (kFlagBodyBeam | kFlagBodyLamp)) != 0u && BodyRecvOpaque(recv);  // the ranking's body rules
	}
#if RO_SURFACE_HIT
	// (U1-3) NO ANSWER: the receiving surface's entry could not tell this pixel's surface. No lamp is traced from it (no TMin stands in for the
	// missing surface). It is written with the existing codes for "no ray-traced answer here" -- no slot, no remainder sample (Lighting goes on
	// with the lamps' own shadows) -- marked as a pixel WITHOUT an answer in fields those codes leave unread: PLVis 0 (an empty pixel has 1) and,
	// with the remainder, PLRem.z 1 (no sample: z unread). The D3D11 consumers fill it from a valid neighbour on its surface (PointDenoiseV2FastCS /
	// PointDenoiseV2CS: the slots; PointRemainderCS: the remainder; package/Shaders/Common/NoAnswerFill.hlsli) or leave it to that fall-back. RayCounter
	// word kNoAnswerWord: such pixels.
	// (U2-3) The segment's arm (New Rules: Ray Start and Character Table): the pixel's receiving surface for the ray segment (RayOriginTable.hlsli
	// RaySegmentOf), and NO ANSWER is its valid bit. Table off: never no answer (contract E2).
	[branch] if (newRules && charTable)
	{
		g_plSurf = RecvSurface(recv, P, N, g_roDepthErr);
		g_roSegLifted = recv.smooth == 1u && any(recv.origin != g_surfHit.position);  // (U2-3) a lifted start (the counters' split)
		g_roSegNg = g_plSurf.ng;
		g_roSegArm = true;
		ReferenceNormalStore(p, recv);  // (U3-3) the reference normal for Lighting's terminator term (Visibility.hlsli; null view unless this pass writes it)
		SurfaceIdentityStore(p);  // (F2-D) the pixel's surface identity for the D3D11 no-answer fills (Visibility.hlsli; null view unless this pass writes it)
	}
	[branch] if (g_roSegArm && !RaySurfaceValid(g_plSurf))
	{
#	if defined(PL_DEBUG)
		if (dbgPixelOut)
#		if defined(RT_POLICY_RECORD3)
			DbgPixel[p] = uint4(0x80000000u, 0u, 0u, 0u);  // no traced light here
#		else
			DbgPixel[p] = uint2(0x80000000u, 0u);  // no traced light here
#		endif
#	endif
		PLVis[p] = 0.0;
		PLIdx[p] = 0.0;
		[branch] if (wide)
			PLWide[p] = float4(0.0, 0.0, 1.0, 1.0);
		[branch] if (remainder)
			PLRem[p] = float4(1.0, 0.0, 1.0, 1.0);  // no remainder sample, without an answer
		[branch] if (r6)
			PLBand[p] = 0u;  // no slot
		const uint unanswered = WaveActiveCountBits(true);
		const uint emptiedNow = WaveActiveCountBits(any(prevIdx != 0u) || any(prevIdx2 != 0u));
		if (WaveIsFirstLane()) {
			uint previousNoAnswer;
#	if !defined(PL_NEARSKIP)  // its larger counter copy holds per-pixel words from kNearSkipWordBase: this frame is not counted
			RayCounter.InterlockedAdd(kNoAnswerWord * 4u, unanswered, previousNoAnswer);
#	endif
			if (emptiedNow > 0u)
				RayCounter.InterlockedAdd(kChurnWord * 4u, emptiedNow, previousNoAnswer);
		}
		return;
	}
#endif
	[branch] if (!newRules && bodyPixel && characters && (bodyRules & kBody2OnBody) != 0u)
	{
#if defined(PL_DEBUG)
		g_dbgLight = g_dbgProbePx ? kProbeRecvLight : 0xFFFFFFFFu;
		g_dbgCount = 0u;
		g_dbgListed = 0u;
		g_dbgRay = kRayReceiver;
#endif
		recv = BodyKeyAt(P, V, N, dist, false, true, (bodyRules & (kBody2Smooth | kBody2DebugNormal)) != 0u, bodyProbeRays);
#if defined(PL_DEBUG)
		if (g_dbgProbePx)
			DbgProbe.Store((kProbeLightBase + kProbeRecvLight * kProbeLightWords + 32u) * 4u, g_dbgCount);
		g_dbgLight = 0xFFFFFFFFu;
#endif
		bodyPixel = recv.code != 0u;
	}
	// (53ay) kVisAyThisFrame (Receiver Found This Frame): inside a traced character's bounds, a pixel last frame's reprojected skin mark missed
	// (movement start, a fast turn, hair edges) is a body receiver when this frame's probe finds an opaque character surface at the pixel itself
	// (within kVisRecvOnCard behind it) and no drawn cut-out lies at the pixel (a card over the skin keeps the hair / clothing rules).
	bool ayAdded = false;
	[branch] if (!newRules && (g_visAy & kVisAyThisFrame) != 0u && !bodyPixel && recv.code == kBodyKeyUnknown && characters && softCut &&
				 (flags & (kFlagBodyBeam | kFlagBodyLamp)) != 0u &&
				 (PointInSphere(P, C.Spheres[0], kClothBoundsMargin) || PointInSphere(P, C.Spheres[1], kClothBoundsMargin)))
	{
		const BodyRecv probed = BodyKeyAt(P, V, N, dist, false, true, (bodyRules & (kBody2Smooth | kBody2DebugNormal)) != 0u, bodyProbeRays);
		bodyProbeRays += 1u;
		[branch] if (BodyRecvOpaque(probed) && probed.behind <= kVisRecvOnCard && !VisCardAtPixel(P, V, max(0.25, 0.002 * dist), dist * 2.0 * C.RenderSize.w))
		{
			recv = probed;
			bodyPixel = true;
			ayAdded = true;
		}
	}
	const bool bodyBeam = bodyPixel && (flags & kFlagBodyBeam) != 0u;
	const bool bodyLamp = bodyPixel && (flags & kFlagBodyLamp) != 0u;
	// (48k) The dark side's normal and N.L limit; (49m) Dark Side Test: Tolerant: the mean of the 1- / 2- / 4- / 8-pixel fits and a margin
	// growing with their spread (kFlagDarkTolerant). (53r) The same fit is a body pixel's bodyN / bodyMargin (made here, before the ranking).
	float3 darkN = NRank;
	float darkLimit = 0.0;
	float3 bodyN = NRank;
	float bodyMargin = kDarkMarginBase;
	const bool tolerant = darkSide && (flags & kFlagDarkTolerant);
	[branch] if (tolerant || bodyPixel)
	{
		float3 nSum = N;
		float minCos = 1.0;
		[unroll] for (uint ds = 0u; ds < 3u; ++ds)
		{
			float3 nf;
			if (FitNormal(p, int(2u << ds), depth, P, V, maxP, nf) && HR_Accept(0.0, 1.0, nf, N, kHRNormal60)) {  // (stage C) the one test
				nSum += nf;
				minCos = min(minCos, dot(nf, N));
			}
		}
		const float3 fitN = normalize(nSum);
		const float spread = sqrt(max(2.0 * (1.0 - minCos), 0.0));  // the chord of the largest angle (about the angle in radians)
		const float margin = clamp(kDarkMarginBase + kDarkMarginSpread * spread, kDarkMarginBase, kDarkMarginMax);
		if (tolerant) {
			darkN = fitN;
			darkLimit = -margin;
		}
		bodyN = fitN;
		bodyMargin = margin;
	}
	// (53r) Lamp Light: the ranking's normal and facing wrap on a body pixel.
	const float3 rankN = bodyLamp ? bodyN : NRank;
	const float rankW = bodyLamp ? kBodyRankWrap : rankWrap;
	// (R6 fix 54m) New Rules: Light Selection: Shading Weights (kFamShadingWeights): the ratio group's weights are the shading term (N.L, no wrap)
	// on world pixels; a body pixel keeps its ranking terms (its own wrap stands in for the skin's wrapped lighting).
	const bool r6Shade = r6 && (famBits & kFamShadingWeights) != 0u && !bodyLamp;

	// Top K by contribution. (48a) Up to 6 (K <= 4 leaves entries 4 - 5 empty: their insertion steps are behind a uniform branch).
	float best[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };   // ranking value (x kStickyBonus for last frame's sources)
	float bestC[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };  // (46g) the contribution itself
	uint bestIdx[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
	float outC = 0.0;  // (53p) the best contribution that did not make the ranking, and its source
	uint outIdx = 0u;
	// (R6) The ratio group's first pass, made by the ranking itself (one Contribution per light, not two): sum of p C over the tile's lights
	// that light P, and the four largest p C (the set hash). C_x = the strongest contribution without a slot = outC or a ranked entry left
	// without a slot (below).
	float r6SumPC = 0.0;
	float r6TopV[4] = { 0.0, 0.0, 0.0, 0.0 };
	uint r6TopI[4] = { 0u, 0u, 0u, 0u };
	float total = 0.0;
	uint count = 0u;
	[loop] for (uint word = 0u; word < 2u; ++word)
	{
		uint bits = mask[word];
		[loop] while (bits != 0u)
		{
			const uint bit = firstbitlow(bits);
			bits &= bits - 1u;
			const uint i = word * 32u + bit;
			const PLSource src = Sources[i];
			const float contribution = Contribution(src, P, rankN, rankW);  // (47w) the same terms as before, in a function; (47x) NRank / wrap
			if (contribution <= 0.0)
				continue;
			[branch] if (r6)
			{
				// (54m) Shading Weights: the group weight is p x the shading term (ShadingFromContribution), else p x C.
				const float gw = r6Shade ? ShadingFromContribution(src, P, contribution, rankN, rankW, N) : contribution;
				float tv = float((src.Info.x >> 16u) & 0xFFu) * (1.0 / 255.0) * gw;
				r6SumPC += tv;
				uint ti = i + 1u;
				[unroll] for (uint t = 0u; t < 4u; ++t)
				{
					if (tv > r6TopV[t]) {
						const float sv = r6TopV[t];
						const uint si = r6TopI[t];
						r6TopV[t] = tv;
						r6TopI[t] = ti;
						tv = sv;
						ti = si;
					}
				}
			}
			// (47z, kFlagBeamRange) A window beam does not raise the share cut of the pixel's other lights.
			if (!(beamRange && (src.Info.x & kSourceBeam)))
				total += contribution;
			count += 1u;
			// (53r) Lamp Light on a body pixel: an engine shadow-map light / spot ranks first, by its intensity alone (no sticky bonus).
			const bool first = !r6 && bodyLamp && (src.Info.x & (kSourceNative | kSourceSpot)) != 0u;  // (R6) no body-first rank
			// Insert into the sorted top K. (46g) Last frame's sources of the pixel rank higher (stable selection).
			const bool wasThere = !first && sticky && (any(prevIdx == (i + 1u)) || any(prevIdx2 == (i + 1u)));
			float v = first ? kBodyFirst * (1.0 + min(src.Atten.w, 1000.0) * 0.001) : contribution * (wasThere ? kStickyBonus : 1.0);
			float vc = contribution;
			uint vi = i + 1u;
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				if (k < KR && v > best[k]) {  // (48c) KR: K, or 6 with Extra Lights Where Crowded
					const float tv = best[k];
					const float tc = bestC[k];
					const uint ti = bestIdx[k];
					best[k] = v;
					bestC[k] = vc;
					bestIdx[k] = vi;
					v = tv;
					vc = tc;
					vi = ti;
				}
			}
			[branch] if (wide || extra)  // (48a) entries 4 - 5; (48c) ranked for the extra slots too (traced only with PLWide)
			{
				[unroll] for (uint k2 = 4u; k2 < 6u; ++k2)
				{
					if (k2 < KR && v > best[k2]) {
						const float tv = best[k2];
						const float tc = bestC[k2];
						const uint ti = bestIdx[k2];
						best[k2] = v;
						bestC[k2] = vc;
						bestIdx[k2] = vi;
						v = tv;
						vc = tc;
						vi = ti;
					}
				}
			}
			// (53p) The best entry that fell out of the ranking (the window fill displacement count).
			if (vi != 0u && vc > outC) {
				outC = vc;
				outIdx = vi;
			}
		}
	}

	const float bias = newRules ? g_roDepthErr : RayOriginOldBias(C.Bias.x, C.Bias.y, dist);  // (A2) RayOriginTable.hlsli
	const float n0 = InterleavedGradientNoise(float2(p), PLFrame());
	const float n1 = InterleavedGradientNoise(float2(p.yx) + float2(29.0, 61.0), PLFrame() * 7u + 3u);
	// (53t item 4) Hair and Clothing: Same as Skin: a pixel the mark misses, inside a traced character's bounds (the receiver probe decides, in
	// SlotRay, on first need).
	// (53w) Without characters in the BVH: the actor mark (kBody2ClothMark, DepthMask bit 1).
#if RO_SURFACE_HIT
	// (F2-D) In the new rules' arm no mark names a character: without characters in the BVH there is none to find (a world pixel).
	const bool clothCand = softCut && (bodyRules & kBody2Cloth) != 0u && (flags & (kFlagBodyBeam | kFlagBodyLamp)) != 0u && !bodyPixel &&
	                       (characters ? (PointInSphere(P, C.Spheres[0], kClothBoundsMargin) || PointInSphere(P, C.Spheres[1], kClothBoundsMargin)) :
	                                     (!(newRules && charTable) && (bodyRules & kBody2ClothMark) != 0u && (asuint(DepthMask[p]) & 2u) != 0u));
#else
	const bool clothCand = softCut && (bodyRules & kBody2Cloth) != 0u && (flags & (kFlagBodyBeam | kFlagBodyLamp)) != 0u && !bodyPixel &&
	                       (characters ? (PointInSphere(P, C.Spheres[0], kClothBoundsMargin) || PointInSphere(P, C.Spheres[1], kClothBoundsMargin)) :
	                                     ((bodyRules & kBody2ClothMark) != 0u && (asuint(DepthMask[p]) & 2u) != 0u));
#endif
	// (53r) The receiving character for the body rules' rays (53v: once per pixel, at this one probe site; with item 6 the skin pixels already
	// have it from before the ranking). Hair / clothing candidates accept an alpha-tested key (item 4); item 6 keeps every probe at the pixel.
	[branch] if (recv.code == kBodyKeyUnknown && characters && (bodyPixel || clothCand))
	{
#if defined(PL_DEBUG)
		g_dbgLight = g_dbgProbePx ? kProbeRecvLight : 0xFFFFFFFFu;
		g_dbgCount = 0u;
		g_dbgListed = 0u;
		g_dbgRay = kRayReceiver;
#endif
		recv = BodyKeyAt(P, V, N, dist, !bodyPixel, !bodyPixel && (bodyRules & kBody2OnBody) != 0u, (bodyRules & (kBody2Smooth | kBody2DebugNormal)) != 0u, bodyProbeRays);
#if defined(PL_DEBUG)
		if (g_dbgProbePx)
			DbgProbe.Store((kProbeLightBase + kProbeRecvLight * kProbeLightWords + 32u) * 4u, g_dbgCount);
		g_dbgLight = 0xFFFFFFFFu;
#endif
	}
	// (53ao) Other Actors: No Character TMin: which character this pixel belongs to. The receiver probe's answer (made above for skin pixels
	// and for every pixel inside a traced character's bounds): a character's key = only its own instances keep the TMin; 0 = a world surface
	// (the floor under her feet, a wall she leans on) = none keeps it, unless the raster marks (skin mark, actor mark) say the pixel is a
	// character the probe missed (then kTMinAll: the old rule). A pixel inside the bounds the body rules did not probe (their switches off)
	// gets its own key probe here (alpha-tested keys and the on-body tolerance, as item 4's hair / clothing probe), kept apart from recv so no
	// other rule changes. Outside the bounds (every traced character lies inside its sphere): a world surface.
	[branch] if (!newRules && (paramWord & kParamOtherTMin0) != 0u && characters)
	{
		uint code = recv.code;
		[branch] if (code == kBodyKeyUnknown && (PointInSphere(P, C.Spheres[0], kClothBoundsMargin) || PointInSphere(P, C.Spheres[1], kClothBoundsMargin)))
		{
			code = BodyKeyAt(P, V, N, dist, true, true, false, bodyProbeRays).code;
		}
		if (code == kBodyKeyUnknown)
			code = 0u;
		const uint dmBits = asuint(DepthMask[p]);
		const bool markedActor = (softCut && (flags & (kFlagBodyBeam | kFlagBodyLamp)) != 0u && (dmBits & 1u) != 0u) ||
		                         ((bodyRules & kBody2ClothMark) != 0u && (dmBits & 2u) != 0u);
		g_tminKey = code != 0u ? (code & 0xFFFFFFu) : (markedActor ? kTMinAll : 0u);
	}
	float threshold = max(total * C.Extra.x, C.Extra.y);
	float stickyThreshold = max(total * C.Extra.x * 0.5, C.Extra.y);  // (46g) last frame's sources: half the share cut ((50n) the floors as new ones)
	// The sun gate (outside the traced area the sun trace wrote 1: lit). (50n) Memoryless Per-Pixel Choice: the filtered sun visibility.
	float sunGate = 0.0;
	[branch] if (C.Sun.w > 0.0)
	{
#if RO_SURFACE_HIT
		const float sunVisibility = memoryless ? FilteredSunVisibility(p, dist, maxP) : SunGateAt(SunVisibility[p]);  // (U1-3)
#else
		const float sunVisibility = memoryless ? FilteredSunVisibility(p, dist, maxP) : SunVisibility[p].x;
#endif
		const float sunTerm = C.Sun.w * saturate(dot(N, C.Sun.xyz)) * sunVisibility;
		sunGate = sunTerm * C.Extra.z;
		threshold = max(threshold, sunGate);
		stickyThreshold = max(stickyThreshold, sunGate);
	}
	// (R6) No share cut: the floor alone (the absolute minimum; the sun gate only as a ray budget). It is also the band's least C_x (2.3).
	[branch] if (r6)
	{
		threshold = max(C.Extra.y, sunGate);
		stickyThreshold = threshold;
	}
	// (R6, spec-r6-r8 2.3) C_x and the band weights before any slot ray. The slots-to-be: ranked, at the floor, slots 4 - 5 only with PLWide (the
	// slot loop's own rules in the new arm). C_x = the strongest contribution without a slot (outC: the best that fell out of the ranking; a
	// ranked entry under the floor; a group-only source), at least the floor. A slot whose quantized band weight is 0 shows R alone (the resolve
	// reads w = code / 31), so its own ray has no value in the picture: it is not traced and joins the group with g = p C (cost, step 5 item 4).
	// The group weights use the quantized w, so the resolve's w and the group's (p - w) C match exactly (the 2.3 expectation identity).
	float r6Cx = 0.0;
	float r6SumGO = 0.0;  // the group-only sources' sum of p C
	uint r6Band = 0u;     // 6 x 5-bit quantized w of the planned slots
	[branch] if (r6)
	{
		float cxr = outC;
		[unroll] for (uint ck = 0u; ck < 6u; ++ck)
		{
			const bool planned = bestIdx[ck] != 0u && bestC[ck] >= threshold && (ck < 4u || wide) && (ck < K || !r6Crowd || bestC[ck] >= total * kExtraShare);
			if (bestIdx[ck] != 0u && !planned)
				cxr = max(cxr, bestC[ck]);
		}
		[loop] for (uint gw = 0u; gw < 2u; ++gw)
		{
			uint gbits = maskG[gw];
			[loop] while (gbits != 0u)
			{
				const uint gbit = firstbitlow(gbits);
				gbits &= gbits - 1u;
				const uint gIndex = kFamGroupRecord + gw * 32u + gbit;
				const PLSource gsrc = Sources[gIndex];
				const float gc = max(Contribution(gsrc, P, rankN, rankW), 0.0);
				if (gc <= 0.0)
					continue;
				cxr = max(cxr, gc);
				float tv = float((gsrc.Info.x >> 16u) & 0xFFu) * (1.0 / 255.0) * (r6Shade ? ShadingFromContribution(gsrc, P, gc, rankN, rankW, N) : gc);
				r6SumGO += tv;
				uint ti = gIndex + 1u;
				[unroll] for (uint t = 0u; t < 4u; ++t)
				{
					if (tv > r6TopV[t]) {
						const float sv = r6TopV[t];
						const uint si = r6TopI[t];
						r6TopV[t] = tv;
						r6TopI[t] = ti;
						tv = sv;
						ti = si;
					}
				}
			}
		}
		r6Cx = max(cxr, threshold);
		[unroll] for (uint bk = 0u; bk < 6u; ++bk)
		{
			[branch] if (bestIdx[bk] != 0u && bestC[bk] >= threshold && (bk < 4u || wide) && (bk < K || !r6Crowd || bestC[bk] >= total * kExtraShare))
			{
				const float pk = float((Sources[bestIdx[bk] - 1u].Info.x >> 16u) & 0xFFu) * (1.0 / 255.0);
				// (54m) Shared Estimate off (kFamNoShared, A/B): every planned slot shows its own ray alone (w = 1) and is traced.
				r6Band |= ((famBits & kFamNoShared) != 0u ? 31u : min(uint(round(FamBandWeight(bestC[bk], r6Cx, pk) * 31.0)), 31u)) << (5u * bk);
			}
		}
	}
	const bool beamSample = ((p.x & 3) | (p.y & 3)) == 0;  // (46g) 1 of 16 pixels feeds the beam counters
	uint rays = (((flags & kFlagRtSurface) && !probeShared) ? 1u : 0u) + bodyProbeRays;  // (46y) the surface probe above; (53v) the receiver probe
	const bool beamSmooth = (flags & kFlagBeamSmooth) != 0u;  // (48a)
	const bool noiseDecorrelate = (flags & kFlagNoiseDecorrelate) != 0u;  // (48k)
	bool darkProbed = false;   // (48k) Consistent Dark Side: the traced-caster test made for this pixel (lazily, once)
	bool darkTraced = false;   // ... its result
	// (48a) Six slots (4 - 5 only with K > 4: otherwise bestIdx is 0 there and the slot is skipped at once).
	float visA[6] = { 1.0, 1.0, 1.0, 1.0, 1.0, 1.0 };
	uint idxA[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
	// (49m) Kept small (registers): per slot 3 bits of blocked rays (bits 3s..3s+2), the Soft Hand-Off
	// fade-in per slot in 8 bits (255 = full shadow; slots 0 - 3 / 4 - 5). The first blocked ray's distance ratio is in visA (49j encoding).
	uint hitBits = 0u;
#if defined(PL_NEARSKIP)
	uint nearSkipBits = 0u;  // (50i) capture only
#endif
	uint fadeLo = 0xFFFFFFFFu, fadeHi = 0xFFFFu;
	bool extraUsed = false;      // (48c) an extra rank traced here
	bool extraWideWant = false;  // (48c) an extra rank 4 - 5 passed its cut (traced with PLWide, else left out)
#if defined(PL_DEBUG)
	// (53z) The receiver as the production code sees it (probe header), and the pixel record's choice (the strongest traced light or a slot).
	g_dbgRecvKey = (recv.code != kBodyKeyUnknown) ? (recv.code & 0xFFFFFFu) : 0u;
	if (g_dbgProbePx) {
		DbgHeaderStore(3u, 1u | (bodyPixel ? 2u : 0u) | (clothCand ? 4u : 0u) | (characters ? 8u : 0u) | (rtSurface ? 16u : 0u) | (bodyBeam ? 32u : 0u) |
							   (bodyLamp ? 64u : 0u));
		DbgHeaderStore3(9u, N);
		DbgHeaderStore3(12u, NRank);
		DbgHeaderStore3(15u, bodyN);
		DbgHeaderStore(18u, asuint(bodyMargin));
		DbgHeaderStore(19u, recv.code);
		DbgHeaderStore(20u, recv.inst);
		DbgHeaderStore(21u, recv.geom);
		DbgHeaderStore(22u, recv.prim);
		DbgHeaderStore(23u, recv.smooth);
		DbgHeaderStore3(24u, recv.origin);
		DbgHeaderStore3(27u, recv.ns);
		DbgHeaderStore(33u, asuint(threshold));
		DbgHeaderStore(34u, asuint(total));
		DbgHeaderStore(35u, asuint(sunGate));
		[unroll] for (uint dh = 0u; dh < 6u; ++dh)
		{
			DbgHeaderStore(36u + dh, bestIdx[dh]);
			DbgHeaderStore(42u + dh, asuint(bestC[dh]));
		}
		DbgHeaderStore(54u, count);
		uint recvFlags;
		DbgHeaderStore(59u, (recv.code != kBodyKeyUnknown && recv.code != 0u && (recv.code & kBodyFrontKnown) != 0u) ? DbgClassOf(recv.inst, recv.geom, recvFlags) : kPartNone);
		DbgHeaderStore(63u, asuint(bias));
	}
	float dbgBestC = -1.0;
	uint2 dbgRec = uint2(0x80000000u, 0u);
#if defined(RT_POLICY_RECORD3)
	uint dbgRec3 = 0u, dbgRec4 = 0u;
#endif
#endif
	[unroll] for (uint k = 0u; k < 6u; ++k)
	{
		// (53r) Lamp Light on a body pixel: a first-ranked light (engine shadow-map light / spot) skips the cuts (traced wherever it lights the skin).
		bool firstK = false;
		[branch] if (!r6 && bodyLamp && bestIdx[k] != 0u)  // (R6) no body-first rank
		{
			firstK = (Sources[bestIdx[k] - 1u].Info.x & (kSourceNative | kSourceSpot)) != 0u;
		}
#if defined(PL_DEBUG)
		g_dbgLight = g_dbgProbePx ? k : 0xFFFFFFFFu;
		if (g_dbgProbePx && bestIdx[k] != 0u) {
			const PLSource ds = Sources[bestIdx[k] - 1u];
			DbgLightStore(0u, bestIdx[k]);
			DbgLightStore(1u, kPLStatusCut | (firstK ? kPLStatusFirst : 0u));
			DbgLightStore(35u, asuint(bestC[k]));
			DbgLightStore(36u, asuint(threshold));
			DbgLightStore(43u, ds.Info.x);
			DbgLightStore(44u, ds.Info.w);
			DbgLightStore3(45u, ds.PosRadius.xyz);
			DbgLightStore(48u, asuint(ds.PosRadius.w));
			DbgLightStore(49u, k);
			DbgLightStore(32u, 0u);
			DbgLightStore(33u, 0u);
			DbgLightStore(34u, 0u);
			DbgLightStore(39u, 255u);
		}
		g_dbgLight = 0xFFFFFFFFu;
#endif
		if (bestIdx[k] == 0u || (!firstK && bestC[k] < ((sticky && (any(prevIdx == bestIdx[k]) || any(prevIdx2 == bestIdx[k]))) ? stickyThreshold : threshold)))
			continue;
		float softStart = threshold;  // (49m) Soft Hand-Off: the cut this light passed (the non-sticky one)
		// (48c) Extra Lights Where Crowded: a rank past K only with kExtraShare of the pixel's point light (half where it was traced here last
		// frame); its slot is its rank, slots 4 - 5 only with PLWide. (Without kFlagExtra bestIdx is 0 past K: never reached.)
		[branch] if (k >= K)
		{
			const bool wasHere = !memoryless && (any(prevIdx == bestIdx[k]) || any(prevIdx2 == bestIdx[k]));  // (50n) never with Memoryless
			if (!firstK && (r6 ? (r6Crowd && bestC[k] < total * kExtraShare) : bestC[k] < total * (wasHere ? kExtraShare * 0.5 : kExtraShare)))  // (R6) crowding test unless kFamExtraNoCrowd
				continue;
			if (k >= 4u) {
				extraWideWant = true;
				if (!wide)
					continue;
			}
			extraUsed = true;
			softStart = max(softStart, total * kExtraShare);
		}
		// (R6) Band weight 0: the picture shows R alone for this light, so no ray (it joins the ratio group unslotted).
		if (r6 && ((r6Band >> (5u * k)) & 31u) == 0u)
			continue;
#if defined(PL_DEBUG)
		g_dbgLight = g_dbgProbePx ? k : 0xFFFFFFFFu;
		DbgLightStore(1u, firstK ? kPLStatusFirst : 0u);
		g_dbgCount = 0u;
		g_dbgListed = 0u;
		g_dbgLost = 0u;
		DbgPixelReset();
		g_dbgPix = dbgPixelOut && (dbgLightSel == kDbgLightStrongest || dbgLightSel - 1u == k);
#endif
		const PLSource src = Sources[bestIdx[k] - 1u];
		const SlotGeom g = MakeSlotGeom(src, bestIdx[k] - 1u, P, N, NRank, bias, flags);
		// A point on the emitter's disc (R2 step per slot: the slots decorrelate).
		float2 u = float2(frac(n0 + float(k) * 0.7548776662), frac(n1 + float(k) * 0.5698402910));
		// (48a) Window Beams: Smooth Edges: the beam's disc sample from its own static pattern stepped along R2 per frame.
		// (48k) Decorrelated Sampling: every slot takes the beam pattern.
		[branch] if ((beamSmooth && g.softBeam) || noiseDecorrelate)
		{
			u = BeamSample(float2(p), PLFrame(), k);
		}
		[branch] if (flags & kFlagBlueNoise)
		{
			u = BlueNoiseSample(uint2(p), PLFrame(), k);  // (50b)
		}
		[branch] if (flags & kFlagWhiteNoise)
		{
			u = WhiteNoiseSample(uint2(p), PLFrame(), k, bestIdx[k]);  // (50e) the DLSS RR route
		}
		idxA[k] = bestIdx[k];
		// (49m) Soft Hand-Off for Weak Lights: no shadow at the cut, the full shadow from kSoftCutRange x the cut.
		[branch] if (softCut)
		{
			uint fade = uint(round(smoothstep(softStart, softStart * kSoftCutRange, bestC[k]) * 255.0));
			// (50k) Window Beams: No Soft Hand-Off: a window beam's fallback is the engine's spot shadow map (PointMaskCS), not "no shadow":
			// its shadow is never faded (blocked rays stay blocked, 0..127; lit 255).
			if ((flags & kFlagBeamNoSoftCut) && g.isBeam)
				fade = 255u;
			// (50n) Remainder Ray: no fade at all. A light under the cut is part of the remainder group (its shadow from the remainder ray), so
			// fading its own shadow toward the cut would only lighten it (a leak); the hand-over between the own ray and the remainder ratio keeps
			// the mean (both are unbiased estimates of the same visibility).
			if (remainder)
				fade = 255u;
			// (53r) A first-ranked light on a body pixel: its full shadow (it passed no cut to fade from).
			if (firstK)
				fade = 255u;
			if (k < 4u)
				fadeLo = (fadeLo & ~(0xFFu << (8u * k))) | (fade << (8u * k));
			else
				fadeHi = (fadeHi & ~(0xFFu << (8u * (k - 4u)))) | (fade << (8u * (k - 4u)));
		}
		float tHit, len;
		bool skip;
		float shadowAmount;  // (53r) 1, or a body rule's partial shadow
#if defined(PL_NEARSKIP)
		g_nearSkip = false;
#endif
		RL_COVER_ROW(2u);  // (S1.3 C0) coverage row kPointSlot
		const bool blocked = LightVisibilityB(kLvPointSlot)(src, g, RayOriginAlong(P, N, g.offset), u, P, V, N, dist, flags, characters, beamSmooth, darkSide, darkN, darkLimit, rtSurface,
			darkProbed, darkTraced, bodyBeam, bodyLamp, bodyN, bodyMargin, bodyRules, clothCand, recv, rays, tHit, len, skip, shadowAmount);
#if defined(PL_NEARSKIP)
		if (!blocked && !skip && g_nearSkip)
			nearSkipBits |= 1u << k;
#endif
#if defined(PL_DEBUG)
		DbgLightStore(32u, g_dbgCount);
		DbgLightStore(33u, g_dbgListed);
		DbgLightStore(34u, g_dbgLost);
		if (g_dbgPix) {
			const uint2 dr = DbgPixelRecord(skip ? 3u : (blocked ? 2u : 1u), k, blocked ? shadowAmount : 0.0);
			if (dbgLightSel != kDbgLightStrongest || bestC[k] > dbgBestC) {
				dbgRec = dr;
#if defined(RT_POLICY_RECORD3)
				dbgRec3 = g_dbgRuleMask;
				dbgRec4 = g_dbgRelClassMask;
#endif
				dbgBestC = bestC[k];
			}
		}
		g_dbgPix = false;
		g_dbgLight = 0xFFFFFFFFu;
#endif
#if RO_RAY_SEGMENT
		[branch] if (g_roSegVoid)  // (U2-3) no valid segment: this light has no ray-traced sample here (an empty slot: its own shadow)
		{
			g_roSegVoid = false;
			idxA[k] = 0u;
			continue;
		}
#endif
		if (skip)
			continue;  // the surface is inside the clearance: lit
		if (blocked) {
			visA[k] = min(sqrt(saturate(((flags & kFlagBeamOpening) && g.softBeam ? tHit * g.encScale : tHit) / (g.softBeam ? kBeamBlockerRange : max(len, 1.0)))), 1.0) * (254.0 / 255.0);
			hitBits |= 1u << (3u * k);
		}
		// (53q) Steady Light Shadows: the source's strength scales its shadow (the fractional encoding below; Soft Hand-Off is fixed on).
		// (53r) So does a body rule's partial shadow (shadowAmount < 1 only on a body pixel, which needs kFlagSoftCut).
		[branch] if (softCut && ((src.Info.x >> 24u) != 0u || shadowAmount < 1.0))
		{
			const float strength = SourceStrength(src, blocked, tHit, len) * shadowAmount;
			if (k < 4u) {
				const uint f = uint(round(float((fadeLo >> (8u * k)) & 0xFFu) * strength));
				fadeLo = (fadeLo & ~(0xFFu << (8u * k))) | (f << (8u * k));
			} else {
				const uint f = uint(round(float((fadeHi >> (8u * (k - 4u))) & 0xFFu) * strength));
				fadeHi = (fadeHi & ~(0xFFu << (8u * (k - 4u)))) | (f << (8u * (k - 4u)));
			}
		}
		if (g.isBeam && beamSample) {
			const uint word = kBeamWordBase + (bestIdx[k] - 1u) * 2u;
			uint previousBeam;
			RayCounter.InterlockedAdd(word * 4u, 1u, previousBeam);
			if (blocked)
				RayCounter.InterlockedAdd((word + 1u) * 4u, 1u, previousBeam);
		}
	}
	// (49m) The fractional encoding (kFlagSoftCut; PointDenoiseCS kPLFlagFractional): lit 255, partly lit 128..254, blocked
	// 0..127 (sqrt of the distance ratio x 127).
	[branch] if (softCut)
	{
		[unroll] for (uint fs = 0u; fs < 6u; ++fs)
		{
			if (idxA[fs] == 0u)
				continue;
			const uint hits = (hitBits >> (3u * fs)) & 7u;
			const float fade = float(fs < 4u ? (fadeLo >> (8u * fs)) & 0xFFu : (fadeHi >> (8u * (fs - 4u))) & 0xFFu) / 255.0;
			const float shadow = float(hits) * fade;  // hits is 0 or 1 (one ray per slot)
			if (shadow <= 0.0)
				visA[fs] = 1.0;
			else if (shadow >= 1.0)
				visA[fs] = round(saturate(visA[fs] * (255.0 / 254.0)) * 127.0) / 255.0;
			else
				visA[fs] = (128.0 + round((1.0 - shadow) * 126.0)) / 255.0;
		}
	}
#if defined(PL_DEBUG)
	// (53z) The probe: each slot's value as written to PLVis / PLWide (the self-check compares the read-back texture with it) and its fade byte.
	if (g_dbgProbePx) {
		[unroll] for (uint dv = 0u; dv < 6u; ++dv)
		{
			g_dbgLight = dv;
			if (idxA[dv] != 0u) {
				DbgLightStore(39u, uint(saturate(visA[dv]) * 255.0 + 0.5));
				DbgLightStore(37u, dv < 4u ? (fadeLo >> (8u * dv)) & 0xFFu : (fadeHi >> (8u * (dv - 4u))) & 0xFFu);
				DbgLightStore(38u, (hitBits >> (3u * dv)) & 7u);
			}
		}
		g_dbgLight = 0xFFFFFFFFu;
	}
#endif
#if defined(RL_UNANSWERED_ON)
	// (S3.1a) N2: the sources reaching the pixel (count: contribution > 0) without a slot ray here.
	uint lvSlotted = 0u;
	[unroll] for (uint us = 0u; us < 6u; ++us)
		lvSlotted += idxA[us] != 0u ? 1u : 0u;
	RL_UNANSWERED_ADD(1u, count > lvSlotted ? count - lvSlotted : 0u);
	bool lvRemSampled = false;
	const uint lvCount = count;  // (count is clamped to 3 bits further down)
#endif
	// (50n) Remainder Ray (Ratio Estimator, Heitz et al. 2018; see kFlagRemainder): R = the sources of the tile that light P and hold no slot here
	// (engine shadow-map lights and spots excluded). Pass 1 sums their contributions, pass 2 walks the CDF to the light j with
	// sum_{i<=j} C_i >= u x sum_R C (p_j = C_j / sum_R C), whose ray (the slot rays' geometry, disc sample of its own) gives V_j.
	// (R6, spec-r6-r8 2.3) The new arm's group: every source of the tile that lights P (Contribution > 0) -- engine shadow-map lights, spots and
	// window beams included (ARCH G1, U = 1) -- with weight g = p C without a slot here and g = (p - w) C with one, w = the slot's band weight
	// p x smoothstep(C_x, 1.5 C_x, C) (FamBandWeight; C_x = the strongest contribution without a slot, at least the floor). Shown light
	// sum(w C V_slot) + R sum(g) has the expectation sum(C V) for every w (with all p = 1): the band blends two unbiased estimators. p = the
	// source's presence (keep byte, Info.x bits 16 - 23, written by the R6 producer). One ray, CDF over g (Heitz, Hill, McGuire 2018), as the old
	// arm. Under the floor (the absolute minimum, or the sun gate as a ray budget) no sample (y = 0). Group-only sources (records kFamGroupRecord.., the lights past the table) join the group and the pick: every valid light is in the table or the ratio (P5).
	// z hashes only the lights holding more than 25 % of the group (it changes smoothly with the band). The band weights go to PLBand.
	[branch] if (r6)
	{
		float4 rem = float4(1.0, 0.0, 0.0, 1.0);
		// The group's weight: sum(p C) over the tile's lights (the ranking's pass) and the group-only sources, minus each slot's band share w C,
		// so the slotted lights count (p - w) C and the others p C (2.3), w = the quantized band weight (r6Band, also what the resolve reads).
		// A planned slot left without a ray (band 0, or the slot loop's own skips) is unslotted: w = 0.
		float gSlot[6] = { 0.0, 0.0, 0.0, 0.0, 0.0, 0.0 };
		float sumG = r6SumPC + r6SumGO;
		uint band = 0u;
		[unroll] for (uint bk = 0u; bk < 6u; ++bk)
		{
			[branch] if (idxA[bk] != 0u)
			{
				const uint code = (r6Band >> (5u * bk)) & 31u;
				const float wq = float(code) * (1.0 / 31.0);
				const PLSource ssrc = Sources[idxA[bk] - 1u];
				const float pk = float((ssrc.Info.x >> 16u) & 0xFFu) * (1.0 / 255.0);
				const float sk = r6Shade ? ShadingFromContribution(ssrc, P, bestC[bk], rankN, rankW, N) : bestC[bk];  // (54m) Shading Weights
				gSlot[bk] = FamGroupWeight(sk, pk, wq);
				sumG -= wq * sk;
				band |= code << (5u * bk);
			}
		}
		sumG = max(sumG, 0.0);
		PLBand[p] = band;
		// (54m) Shared Estimate off (kFamNoShared, A/B): no sample; the lights without a slot show unshadowed (Lighting: U = 1 without an answer).
		[branch] if (sumG > threshold && (famBits & kFamNoShared) == 0u)
		{
			// The CDF walk (Heitz, Hill, McGuire 2018): the table's lights in mask order (slotted: their g; others: p C), then the group-only
			// sources (p C). Source id = record + 1.
			const float target = RemainderPick(uint2(p), PLFrame(), (flags & kFlagBlueNoise) != 0u) * sumG;
			float acc = 0.0;
			uint pick = 0u;  // record + 1
			[loop] for (uint pw = 0u; pw < 4u; ++pw)
			{
				uint pbits = pw < 2u ? mask[pw] : maskG[pw - 2u];
				[loop] while (pbits != 0u)
				{
					const uint pbit = firstbitlow(pbits);
					pbits &= pbits - 1u;
					const uint pIndex = pw < 2u ? pw * 32u + pbit : kFamGroupRecord + (pw - 2u) * 32u + pbit;
					const uint pid = pIndex + 1u;
					float pg = -1.0;
					[unroll] for (uint sk = 0u; sk < 6u; ++sk)
						pg = idxA[sk] == pid ? gSlot[sk] : pg;
					[branch] if (pg < 0.0)
					{
						const PLSource psrc = Sources[pIndex];
						const float pc = max(Contribution(psrc, P, rankN, rankW), 0.0);
						pg = float((psrc.Info.x >> 16u) & 0xFFu) * (1.0 / 255.0) * (r6Shade ? ShadingFromContribution(psrc, P, pc, rankN, rankW, N) : pc);
					}
					if (pg <= 0.0)
						continue;
					acc += pg;
					pick = pid;
					if (acc >= target)
						pbits = 0u;
				}
				if (acc >= target)
					break;
			}
			[branch] if (pick != 0u)
			{
#if defined(RL_UNANSWERED_ON)
				lvRemSampled = true;
#endif
				const PLSource src = Sources[pick - 1u];
				const SlotGeom g = MakeSlotGeom(src, pick - 1u, P, N, NRank, bias, flags);
				float2 u = BeamSample(float2(p), PLFrame(), 6u);
				[branch] if (flags & kFlagBlueNoise)
				{
					u = BlueNoiseSample(uint2(p), PLFrame(), 6u);
				}
				[branch] if (flags & kFlagWhiteNoise)
				{
					u = WhiteNoiseSample(uint2(p), PLFrame(), 6u, pick);
				}
				float tHit, len;
				bool skip;
				float shadowAmount;
#if defined(PL_NEARSKIP)
				g_nearSkip = false;
#endif
#if defined(PL_DEBUG)
				g_dbgLight = 0xFFFFFFFFu;
#endif
				RL_COVER_ROW(3u);  // (S1.3 C0) coverage row kPointRemainder
				const bool blocked = LightVisibilityB(kLvPointRemainder)(src, g, RayOriginAlong(P, N, g.offset), u, P, V, N, dist, flags, characters, beamSmooth, darkSide, darkN, darkLimit, rtSurface,
					darkProbed, darkTraced, bodyBeam, bodyLamp, bodyN, bodyMargin, bodyRules, clothCand, recv, rays, tHit, len, skip, shadowAmount);
				const bool shadowed = blocked && !skip;
				rem.x = shadowed ? 1.0 - SourceStrength(src, true, tHit, len) * shadowAmount : 1.0;
				// (54m) Fade at the Floor (kFamFadeFloor): the estimate fades to lit over sum g in [floor, 2 x floor] (the pixels under the floor take
				// no sample and show lit): no hard step at the floor's iso-line (fade, never cut: CoD MW 2019 / HDRP light and shadow fades).
				[branch] if ((famBits & kFamFadeFloor) != 0u)
				{
					rem.x = lerp(1.0, rem.x, saturate(sumG / max(threshold, 1e-12) - 1.0));
				}
				rem.y = 1.0;
				// The set hash: the lights holding more than 25 % of the group (at most three). Slotted: their g; the others from the four largest
				// p C (a light past those four can exceed 25 % only when four slotted lights with larger p C keep little g: not hashed, by design).
				uint setHash = 0u;
				[unroll] for (uint hk = 0u; hk < 6u; ++hk)
				{
					if (idxA[hk] != 0u && gSlot[hk] > 0.25 * sumG)
						setHash ^= PcgHash(idxA[hk] * 0x9E3779B9u);
				}
				[unroll] for (uint hs = 0u; hs < 4u; ++hs)
				{
					const uint hid = r6TopI[hs];
					const bool slotted = hid != 0u && (idxA[0] == hid || idxA[1] == hid || idxA[2] == hid || idxA[3] == hid || idxA[4] == hid || idxA[5] == hid);
					if (hid != 0u && !slotted && r6TopV[hs] > 0.25 * sumG)
						setHash ^= PcgHash(hid * 0x9E3779B9u);
				}
				rem.z = float((setHash ^ (setHash >> 8u) ^ (setHash >> 16u) ^ (setHash >> 24u)) & 0xFFu) / 255.0;
				// (54m) Stable Shared Estimate (kFamStableShared): z = the group weight sum g (log2, RemEncodeWeight) in place of the set hash:
				// PointRemainderCS filters the shadowed sum (g V) and the unshadowed sum (g) with the same weights and takes their ratio (Heitz,
				// Hill & McGuire 2018), so neighbours of another group composition need not be cut off.
				[branch] if ((famBits & kFamStableShared) != 0u)
				{
					rem.z = saturate((log2(max(sumG, 1e-30)) + kRemWeightLog2Bias) * (1.0 / kRemWeightLog2Range));
				}
				rem.w = shadowed ? min(sqrt(saturate(((flags & kFlagBeamOpening) && g.softBeam ? tHit * g.encScale : tHit) / (g.softBeam ? kBeamBlockerRange : max(len, 1.0)))), 1.0) : 1.0;
#if RO_RAY_SEGMENT
				[branch] if (g_roSegVoid)  // (U2-3) no valid segment: no remainder sample
				{
					g_roSegVoid = false;
					rem = float4(1.0, 0.0, 0.0, 1.0);
				}
#endif
			}
		}
		PLRem[p] = rem;
#if defined(RL_UNANSWERED_ON)
		RL_UNANSWERED_ADD(2u, (!lvRemSampled && count > lvSlotted) ? 1u : 0u);  // (S3.1a) N3
#endif
#if defined(PL_DEBUG)
		DbgHeaderStore(70u, asuint(rem.x));
		DbgHeaderStore(71u, asuint(rem.y));
#endif
	}
	else [branch] if (remainder)
	{
		float4 rem = float4(1.0, 0.0, 0.0, 1.0);
		float sumR = 0.0;
		[loop] for (uint rw = 0u; rw < 2u; ++rw)
		{
			uint rbits = mask[rw];
			[loop] while (rbits != 0u)
			{
				const uint rbit = firstbitlow(rbits);
				rbits &= rbits - 1u;
				const uint ri = rw * 32u + rbit;
				const PLSource rsrc = Sources[ri];
				if ((rsrc.Info.x & (kSourceNative | kSourceSpot)) != 0u)
					continue;
				const uint rid = ri + 1u;
				if (idxA[0] == rid || idxA[1] == rid || idxA[2] == rid || idxA[3] == rid || idxA[4] == rid || idxA[5] == rid)
					continue;
				sumR += max(Contribution(rsrc, P, rankN, rankW), 0.0);  // (53r) the ranking's normal and wrap (the body's on a body pixel)
			}
		}
		// The whole group under the absolute minimum / the sun gate: invisible by the per-light rule, no sample (Lighting keeps the old path).
		[branch] if (sumR > max(C.Extra.y, sunGate))
		{
			const float target = RemainderPick(uint2(p), PLFrame(), (flags & kFlagBlueNoise) != 0u) * sumR;
			float acc = 0.0;
			uint pick = 0u;  // source + 1
			[loop] for (uint pw = 0u; pw < 2u; ++pw)
			{
				uint pbits = mask[pw];
				[loop] while (pbits != 0u)
				{
					const uint pbit = firstbitlow(pbits);
					pbits &= pbits - 1u;
					const uint pIndex = pw * 32u + pbit;
					const PLSource psrc = Sources[pIndex];
					if ((psrc.Info.x & (kSourceNative | kSourceSpot)) != 0u)
						continue;
					const uint pid = pIndex + 1u;
					if (idxA[0] == pid || idxA[1] == pid || idxA[2] == pid || idxA[3] == pid || idxA[4] == pid || idxA[5] == pid)
						continue;
					const float pc = Contribution(psrc, P, rankN, rankW);
					if (pc <= 0.0)
						continue;
					acc += pc;
					pick = pid;  // the last light with a contribution, should rounding leave acc just under the target
					if (acc >= target)
						pbits = 0u;
				}
				if (acc >= target)
					break;
			}
			[branch] if (pick != 0u)
			{
#if defined(RL_UNANSWERED_ON)
				lvRemSampled = true;
#endif
				const PLSource src = Sources[pick - 1u];
				const SlotGeom g = MakeSlotGeom(src, pick - 1u, P, N, NRank, bias, flags);
				// The disc sample: the slots' rules with its own index (k = 6: never a slot's), so it is decorrelated from them.
				float2 u = BeamSample(float2(p), PLFrame(), 6u);
				[branch] if (flags & kFlagBlueNoise)
				{
					u = BlueNoiseSample(uint2(p), PLFrame(), 6u);
				}
				[branch] if (flags & kFlagWhiteNoise)
				{
					u = WhiteNoiseSample(uint2(p), PLFrame(), 6u, pick);
				}
				float tHit, len;
				bool skip;
				float shadowAmount;
#if defined(PL_NEARSKIP)
				g_nearSkip = false;
#endif
#if defined(PL_DEBUG)
				g_dbgLight = g_dbgProbePx ? 6u : 0xFFFFFFFFu;
				g_dbgCount = 0u;
				g_dbgListed = 0u;
				g_dbgLost = 0u;
				DbgLightStore(0u, pick);
				DbgLightStore(1u, 0u);
				DbgLightStore(43u, src.Info.x);
				DbgLightStore(44u, src.Info.w);
				DbgLightStore3(45u, src.PosRadius.xyz);
				DbgLightStore(48u, asuint(src.PosRadius.w));
				DbgLightStore(49u, 6u);
				DbgLightStore(36u, asuint(sumR));
#endif
				RL_COVER_ROW(3u);  // (S1.3 C0) coverage row kPointRemainder
				const bool blocked = LightVisibilityB(kLvPointRemainder)(src, g, RayOriginAlong(P, N, g.offset), u, P, V, N, dist, flags, characters, beamSmooth, darkSide, darkN, darkLimit, rtSurface,
					darkProbed, darkTraced, bodyBeam, bodyLamp, bodyN, bodyMargin, bodyRules, clothCand, recv, rays, tHit, len, skip, shadowAmount);
#if defined(PL_DEBUG)
				DbgLightStore(32u, g_dbgCount);
				DbgLightStore(33u, g_dbgListed);
				DbgLightStore(34u, g_dbgLost);
				g_dbgLight = 0xFFFFFFFFu;
#endif
				const bool shadowed = blocked && !skip;
				// (53q) 0 at full strength, as before. (53r) A body rule's partial shadow scales it (shadowAmount is 1 elsewhere).
				rem.x = shadowed ? 1.0 - SourceStrength(src, true, tHit, len) * shadowAmount : 1.0;
				rem.y = 1.0;
				// z: an 8-bit hash of the pixel's traced set (order-free): the remainder group's composition changes only where it changes,
				// and the remainder denoiser filters only across pixels of the same group (the ratio jumps where the group changes).
				uint setHash = 0u;
				[unroll] for (uint hs = 0u; hs < 6u; ++hs)
				{
					if (idxA[hs] != 0u)
						setHash ^= PcgHash(idxA[hs] * 0x9E3779B9u);
				}
				rem.z = float((setHash ^ (setHash >> 8u) ^ (setHash >> 16u) ^ (setHash >> 24u)) & 0xFFu) / 255.0;
				rem.w = shadowed ? min(sqrt(saturate(((flags & kFlagBeamOpening) && g.softBeam ? tHit * g.encScale : tHit) / (g.softBeam ? kBeamBlockerRange : max(len, 1.0)))), 1.0) : 1.0;
#if RO_RAY_SEGMENT
				[branch] if (g_roSegVoid)  // (U2-3) no valid segment: no remainder sample
				{
					g_roSegVoid = false;
					rem = float4(1.0, 0.0, 0.0, 1.0);
				}
#endif
			}
		}
		PLRem[p] = rem;
#if defined(RL_UNANSWERED_ON)
		RL_UNANSWERED_ADD(2u, (!lvRemSampled && count > lvSlotted) ? 1u : 0u);  // (S3.1a) N3
#endif
#if defined(PL_DEBUG)
		DbgHeaderStore(70u, asuint(rem.x));
		DbgHeaderStore(71u, asuint(rem.y));
#endif
	}
	// (53p) Window Fill Lights: Trace Soft: per wave, the pixels where a window fill holds a traced slot, and of those the pixels whose best
	// light left out of the ranking is not a window fill and passes the pixel's cut (a fixture the window fill pushed out of the top K).
	{
		bool windowTraced = false;
		[unroll] for (uint wk = 0u; wk < 6u; ++wk)
		{
			[branch] if (idxA[wk] != 0u)
				windowTraced = windowTraced || (Sources[idxA[wk] - 1u].Info.x & kSourceWindowFill) != 0u;
		}
		bool displaced = false;
		[branch] if (windowTraced && outIdx != 0u)
			displaced = outC >= threshold && (Sources[outIdx - 1u].Info.x & kSourceWindowFill) == 0u;
		const uint windowCount = WaveActiveCountBits(windowTraced);
		const uint displaceCount = WaveActiveCountBits(displaced);
		if (WaveIsFirstLane() && windowCount > 0u) {
			uint previousWindow;
			RayCounter.InterlockedAdd(kWindowPixelWord * 4u, windowCount, previousWindow);
			if (displaceCount > 0u)
				RayCounter.InterlockedAdd(kWindowDisplaceWord * 4u, displaceCount, previousWindow);
		}
	}
	// (50f) Per wave, the pixels with a traced light (a non-zero id), on every trace (was only with kFlagExtra): Ray Tracing's per-frame
	// count of them (F7 rt_pl_id_pixels; a trace that came out empty shows 0).
	{
		const bool tracedAny = idxA[0] != 0u || idxA[1] != 0u || idxA[2] != 0u || idxA[3] != 0u || idxA[4] != 0u || idxA[5] != 0u;
		const uint tracedCount = WaveActiveCountBits(tracedAny);
		if (WaveIsFirstLane() && tracedCount > 0u) {
			uint previousTraced;
			RayCounter.InterlockedAdd(kTracedPixelWord * 4u, tracedCount, previousTraced);
		}
	}
	// (53az) RayCounter words [13] point samples past the cut-out budget, [14] unreadable cut-out records met (point trace + hair pass).
	{
		const uint budgetSum = WaveActiveSum(g_cntBudgetRays);
		const uint unreadSum = WaveActiveSum(g_visCntUnreadable);
		if (WaveIsFirstLane() && (budgetSum | unreadSum) != 0u) {
			uint previousAz;
			RayCounter.InterlockedAdd(kAzBudgetWord * 4u, budgetSum, previousAz);
			RayCounter.InterlockedAdd(kAzUnreadWord * 4u, unreadSum, previousAz);
		}
	}
	// (53ay) RayCounter words [10] body receivers this frame, [11] of which found by this frame's probe alone (Receiver Found This Frame).
	{
		const uint bodyCount = WaveActiveCountBits(bodyPixel);
		const uint addedCount = WaveActiveCountBits(ayAdded);
		if (WaveIsFirstLane() && bodyCount > 0u) {
			uint previousBody;
			RayCounter.InterlockedAdd(kAyBodyWord * 4u, bodyCount, previousBody);
			if (addedCount > 0u)
				RayCounter.InterlockedAdd(kAyAddedWord * 4u, addedCount, previousBody);
		}
	}
	// (48c) Extra Lights Where Crowded: per wave, the pixels with an extra rank traced / wanting PLWide for one (F7 rt_pl_extra_pct with the
	// count above; Ray Tracing keeps the slot 4 - 5 textures while the last one is non-zero). kFlagExtra is uniform: no work without it.
	[branch] if (extra)
	{
		const uint extraCount = WaveActiveCountBits(extraUsed);
		const uint wantCount = WaveActiveCountBits(extraWideWant);
		if (WaveIsFirstLane()) {
			uint previousExtra;
			if (extraCount > 0u)
				RayCounter.InterlockedAdd(kExtraPixelWord * 4u, extraCount, previousExtra);
			if (wantCount > 0u)
				RayCounter.InterlockedAdd(kExtraWideWantWord * 4u, wantCount, previousExtra);
		}
	}
	uint4 idx = uint4(idxA[0], idxA[1], idxA[2], idxA[3]);
	float4 vis = float4(visA[0], visA[1], visA[2], visA[3]);
	const uint2 idx2 = uint2(idxA[4], idxA[5]);  // (48a) 0 unless K > 4
	// (46g) Churn: the pixel's source set (order aside) differs from last frame's. (48a) Slots 4 - 5 too.
	bool changed = false;
	[unroll] for (uint a = 0u; a < 4u; ++a)
	{
		changed = changed || (idx[a] != 0u && !any(prevIdx == idx[a]) && !any(prevIdx2 == idx[a])) ||
		          (prevIdx[a] != 0u && !any(idx == prevIdx[a]) && !any(idx2 == prevIdx[a]));
	}
	[unroll] for (uint a2 = 0u; a2 < 2u; ++a2)
	{
		changed = changed || (idx2[a2] != 0u && !any(prevIdx == idx2[a2]) && !any(prevIdx2 == idx2[a2])) ||
		          (prevIdx2[a2] != 0u && !any(idx == prevIdx2[a2]) && !any(idx2 == prevIdx2[a2]));
	}
	const uint churned = WaveActiveCountBits(changed);
	if (WaveIsFirstLane() && churned > 0u) {
		uint previousChurn;
		RayCounter.InterlockedAdd(kChurnWord * 4u, churned, previousChurn);
	}
	// (47w) Adaptive skip: how much of each engine shadow-map light's lit area its traced shadow covers. The mask is the group's (the
	// same for every lane of the wave), so the loop and the wave counts are uniform; lanes that returned above are not counted.
	// Lit = it lights the pixel above the pixel's cut (or the pixel traced it anyway: the sticky half cut); uncovered = lit, not traced.
	[branch] if (flags & kFlagCoverage)
	{
		[loop] for (uint cw = 0u; cw < 2u; ++cw)
		{
			uint cbits = mask[cw];
			[loop] while (cbits != 0u)
			{
				const uint cbit = firstbitlow(cbits);
				cbits &= cbits - 1u;
				const uint ci = cw * 32u + cbit;
				const PLSource csrc = Sources[ci];
				if (!(csrc.Info.x & kSourceNative))
					continue;
				const float cc = Contribution(csrc, P, rankN, rankW);  // (47x) as the ranking; (53r) its normal and wrap
				const bool covered = any(idx == (ci + 1u).xxxx) || any(idx2 == (ci + 1u).xx);
				const bool lit = cc > 0.0 && (covered || cc >= threshold);
				const uint litCount = WaveActiveCountBits(lit);
				const uint uncoveredCount = WaveActiveCountBits(lit && !covered);
				if (WaveIsFirstLane() && litCount > 0u) {
					uint previousCoverage;
					RayCounter.InterlockedAdd((kCoverageWordBase + ci * 2u) * 4u, litCount, previousCoverage);
					if (uncoveredCount > 0u)
						RayCounter.InterlockedAdd((kCoverageWordBase + ci * 2u + 1u) * 4u, uncoveredCount, previousCoverage);
				}
			}
		}
	}
	count = min(count, 7u);  // (46y) 3 bits; byte 3's bit 7 is the traced-caster mark
	[unroll] for (uint b = 0u; b < 3u; ++b)
		idx[b] |= ((count >> b) & 1u) << 7;
	if (rtSurface)
		idx[3] |= 0x80u;
	// (53v) Debug view "Point Lights: Character Smooth Normal" (kBody2DebugNormal): this frame's shadows are not shown there.
	[branch] if ((bodyRules & kBody2DebugNormal) != 0u && characters && (bodyPixel || clothCand))
	{
		const BodyRecv dr = recv;  // probed above with its smooth start (kBody2DebugNormal)
		[branch] if (dr.code != 0u)
		{
			float3 colour;
			if (((uint(p.x) >> 4u) & 1u) != 0u)
				colour = bodyN * 0.5 + 0.5;
			else
				colour = dr.smooth == 1u ? dr.ns * 0.5 + 0.5 : float3(1.0, 0.0, 1.0);
			vis = float4(colour, 1.0);
			idx = 0xFFu;
		}
	}
#if defined(PL_DEBUG)
	if (dbgPixelOut)
#if defined(RT_POLICY_RECORD3)
		DbgPixel[p] = uint4(dbgRec, dbgRec3, dbgRec4);
#else
		DbgPixel[p] = dbgRec;
#endif
	DbgHeaderStore(61u, rays);
	DbgHeaderStore(3u, (g_dbgProbePx ? DbgProbe.Load(3u * 4u) : 0u) | (remainder ? 512u : 0u) | (wide ? 1024u : 0u) | (softCut ? 2048u : 0u));
#endif
	PLVis[p] = vis;
#if defined(PL_NEARSKIP)
	RayCounter.Store((kNearSkipWordBase + uint(p.y) * uint(C.RenderSize.x) + uint(p.x)) * 4u, ((PLFrame() & 0xFFFFu) << 16u) | nearSkipBits);
#endif
	PLIdx[p] = float4(idx) / 255.0;
	[branch] if (wide)  // (48a) slots 4 - 5
		PLWide[p] = float4(float2(idx2) / 255.0, visA[4], visA[5]);
	// (47i) Point Light Shadows on Water: a water surface in front of this pixel's opaque surface last frame.
	uint waterRays = 0u;  // (47j) counted on their own too (F7 rt_pl_water_rays)
	[branch] if (flags & kFlagWater)
	{
		const float waterDist = WaterDist[p];
		RL_COVER_ROW(4u);  // (S1.3 C0) coverage row kPointWater
		if (waterDist > 1.0 && waterDist < dist - max(2.0, 0.01 * dist) && any((idx & 0x7Fu) != 0u) && idx.x != 0xFFu)  // (53v) not a debug-view pixel
#if defined(RL_UNANSWERED_ON)
		{
#endif
#if PL_RULES_ARM == 0  // the old variants: their DXIL stays byte-identical (spec-r1-r2 A13)
			PLWaterVis[p] = TraceFromWater(p, idx, waterDist, flags, n0, n1, (bodyRules & kBody2WaterTMin0) != 0u ? 0.0 : RayOriginOldCharTMin(C.Bias.z), waterRays);
#elif RO_RAY_SEGMENT  // (U2) the segment's arm (Ray Start, Character Table and One Start in Every Pass: the switches that governed the water rays'
			// start and character TMin) takes TraceFromWaterSeg; any of them off: as before (contract E2: One Start off keeps the 6-unit TMin unless kBody2WaterTMin0)
		{
			[branch] if (g_roSegArm && (PointFamilyBits() & kFamOneStart) != 0u)
				PLWaterVis[p] = TraceFromWaterSeg(p, idx, waterDist, flags, n0, n1, waterRays);
			else
				PLWaterVis[p] = TraceFromWater(p, idx, waterDist, flags, n0, n1, ((bodyRules & kBody2WaterTMin0) != 0u || (PointFamilyBits() & kFamOneStart) != 0u) ? RayOriginCharTMin(kRoRecvWorld) : RayOriginOldCharTMin(C.Bias.z), waterRays);
		}
#else  // (A2) One Start in Every Pass: a water point is a world receiver (RayOriginCharTMin)
			PLWaterVis[p] = TraceFromWater(p, idx, waterDist, flags, n0, n1, ((bodyRules & kBody2WaterTMin0) != 0u || (PointFamilyBits() & kFamOneStart) != 0u) ? RayOriginCharTMin(kRoRecvWorld) : RayOriginOldCharTMin(C.Bias.z), waterRays);
#endif
#if defined(RL_UNANSWERED_ON)
			// (S3.1a) N8: the lights reaching the pixel that the water trace does not trace (slots 4 - 5, no slot).
			const uint lvWaterSlots = (idxA[0] != 0u ? 1u : 0u) + (idxA[1] != 0u ? 1u : 0u) + (idxA[2] != 0u ? 1u : 0u) + (idxA[3] != 0u ? 1u : 0u);
			RL_UNANSWERED_ADD(3u, lvCount > lvWaterSlots ? lvCount - lvWaterSlots : 0u);
		} else if (waterDist > 1.0) {
			RL_UNANSWERED_ADD(4u, 1u);  // (S3.1a) N8: a water pixel not traced from the water
		}
#endif
	}
	rays += waterRays;
	const uint waveWaterRays = WaveActiveSum(waterRays);
	if (WaveIsFirstLane() && waveWaterRays > 0u) {
		uint previousWater;
		RayCounter.InterlockedAdd(kWaterRayWord * 4u, waveWaterRays, previousWater);
	}
	// One atomic per wave (the lanes that returned early traced nothing).
	const uint waveRays = WaveActiveSum(rays);
	if (WaveIsFirstLane() && waveRays > 0u) {
		uint previous;
		RayCounter.InterlockedAdd(0, waveRays, previous);
	}
#if RO_SURFACE_HIT && !defined(PL_NEARSKIP)
	RO_SEG_COUNTERS_FLUSH(RayCounter, kPointSegWord);  // (U2-3)
#endif
}
#endif  // !PL_HAIR_PASS
