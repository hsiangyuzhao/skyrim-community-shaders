// (45, RT prototype) Ray-traced sun visibility, inline RayQuery (DXR 1.1), cs_6_5.
//
// Compiled at build time with the Windows SDK's dxc (see CMakeLists.txt, "Ray Tracing DXIL")
// and embedded in the DLL; it runs on the feature's own D3D12 queue, never on the game's D3D11
// device. Inputs are D3D11 textures shared with D3D12:
//   t1 DepthMask (R32_FLOAT): |value| = the game's depth after the depth prepass (the value the
//      engine's shadow mask pass read); negative where the engine's sun shadow mask is already 0.
// Output u0 (R8G8B8A8_UNORM): .x = sun visibility (1 lit, 0 shadow); .y / .z = coverage class and
// ray-traced-vs-game depth difference (only computed for the coverage debug views, see below).
//
// Positions are camera-relative (the game's CameraPosAdjust space): the TLAS is built with
// instance translations relative to the same camera position, so all ray math stays near 0.
//
// (45h) Built twice: as is (every instance opaque; the pipeline of every frame without
// alpha-tested instances, identical to 45g) and with RT_ALPHA (non-opaque alpha-tested instances
// are tested against their cut-out, see AlphaBlocks).
//
// (45i) And twice more with RT_CHARACTERS (with and without RT_ALPHA): skinned characters are
// instances with mask kCharacterMask only (every other instance keeps mask 0xFF), so the scene
// ray skips them (mask kSceneMask) and a second ray (mask kCharacterMask, TMin = Bias.w) tests
// them alone: hits closer than Bias.w are ignored, which keeps a character's own coarse polygons
// from shadowing the smooth surface the game draws (terminator acne). In first person the
// character ray is not traced for pixels nearer than kRoFirstPersonNear (the arms and weapon sit
// inside the player's third-person body). Without RT_CHARACTERS the source is exactly 45h's.

struct TraceConstants
{
	row_major float4x4 InvViewProj;  // FrameBuffer::CameraViewProjInverse (jittered, as the shadow mask used)
	float4 ToSun;                    // xyz direction to the light, w = tan(cone half angle)
	float4 Params;                   // x rays per pixel, y frame index, z flags (asuint), w max ray length
	float4 RenderSize;               // xy render size in pixels, zw 1/size
	float4 Rect;                     // camera-relative xy min / max of the traced area
	float4 Bias;                     // x constant bias, y bias per unit of distance, z coverage probe length
	float4 World;                    // (45j) xyz camera world position (world-locked noise), w unused
	float4 Extra;                    // (45k) x adaptive extra rays; (45l) y / z distance fall-off start / end, w pattern bits (asuint)
	float4 Spheres[2];               // (45l) character bounds (camera-relative xyz, radius; 0 = none): [0] the player, [1] the other actors
};

ConstantBuffer<TraceConstants> C : register(b0);
RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float> DepthMask : register(t1);
RWTexture2D<unorm float4> Output : register(u0);

static const uint kFlagSkipShadowed = 1u;  // engine mask already 0: min() keeps 0, skip the rays
static const uint kFlagCoverage = 2u;      // also probe whether the surface itself is ray-traceable
// (45j) Runtime switches (RayTracing.cpp); each one off = the 45i behaviour.
static const uint kFlagWorldNoise = 8u;        // ray jitter seeded by the world position (stable while the camera moves)
static const uint kFlagStableNormal = 16u;     // depth-edge pixels use the view direction as normal
static const uint kFlagAlphaFootprint = 32u;   // alpha mip from the hit distance only (camera independent), finer mips
// (45k) Denoiser support (RayTracing.cpp); each one off = the 45j behaviour.
static const uint kFlagR2Noise = 64u;          // animated noise: per-pixel IGN + an R2 step per ray (decorrelated rays)
static const uint kFlagAdaptive = 128u;        // extra rays (Extra.x) where the pixel's rays disagree or a neighbour differs
static const uint kFlagBlockerDist = 256u;     // Output.z = blocker distance (first ray closest hit) instead of hitDelta
static const uint kFlagRtSurface = 512u;       // Output.w bit kOutRtSurface: the visible surface belongs to a traced caster
// (45l) Cost switches (RayTracing.cpp); each one off = the 45k behaviour.
static const uint kFlagBlockerEdges = 1024u;   // blocker distance from a closest hit only at shadow edges (first extra ray); elsewhere any-hit t
static const uint kFlagCharCull = 2048u;       // the character ray only where the sun ray passes a character's bounding sphere
static const uint kFlagFalloff = 4096u;        // fewer rays and a coarser pattern with distance (Extra.yzw)
// (47q) The point-light pass reuses this pass's surface probe: Output.w kOutProbed / kOutRtSurfaceRaw = the probe as the point pass
// would make it (the depth normal, before the stable-normal override; never dilated).
static const uint kFlagProbeShare = 8192u;
// (47r) With kFlagProbeShare: the point pass is its non-alpha variant: kOutProbed only where the probe means the same there.
static const uint kFlagProbeShareOpaque = 16384u;
// (50i) SIGMA: Nearest Character Blocker (RayTracing.cpp, NRD SIGMA only): the first ray's character test is a closest hit (SunRayBlocked).
static const uint kFlagCharNearest = 32768u;
// (53p) "Characters: RT vs Screen" (debug view): Output.y = the character class (with kFlagCoverage); kFlagSunOff = the probe only, no sun
// rays (interiors and Sun Shadows Off: the pass runs for this view alone and nothing reads its .x).
static const uint kFlagCharDebug = 65536u;
static const uint kFlagSunOff = 131072u;
#if defined(RT_NEW_RULES) || defined(SUN_DEBUG)
// (fix54m F4) "New Rules: Ray Start: Smooth Start on World Surfaces" (RayOrigin.hlsli RoSmoothStart): the world surface records and this frame's
// per-instance index (WorldSurfaceLayout.h; Backend kDynWorldSurf / kDynWorldSurfIndex, null views read 0: no record).
ByteAddressBuffer WorldSurf : register(t8);
ByteAddressBuffer WorldSurfIndex : register(t9);
#	define RO_WORLD_SURF
#endif
#include "RayOrigin.hlsli"  // (R1)
#include "../../../../package/Shaders/Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test
static const uint kPatternFull = 0u, kPatternChecker = 1u, kPatternHalf = 2u;
static const uint kPatternNpcReduced = 16u;    // Extra.w bit: no adaptive extra character rays against other actors
// Output.w (45j): bit flags as unorm8 (value / 255).
static const uint kOutAlphaCandidate = 1u;     // a sun ray met an alpha-tested (cut-out) candidate
static const uint kOutCharacter = 2u;          // a sun ray was blocked by a character
static const uint kOutRtSurface = 4u;          // (45k) the visible surface is a ray-traced caster (Screen Space Shadows mask)
static const uint kOutExtraRays = 8u;          // (45k) adaptive extra rays were traced here
static const uint kOutCharRay = 16u;            // (45l) the character ray was traced here (debug view Character Rays)
static const uint kOutFilled = 32u;             // (45l) not traced this frame (pattern): filled from its neighbours
static const uint kOutProbed = 64u;             // (47q) kFlagProbeShare: the surface probe ran here ...
static const uint kOutRtSurfaceRaw = 128u;      // (47q) ... and found a traced caster (undilated, depth normal)
static const float kBlockerRange = 4096.0;     // (45k) Output.z = sqrt(t / range), 0 = no blocker
// The sum over this pixel's rays of the light the moded cut-outs took (1 - their product) on rays nothing blocked; 0 without kFlagSunLayers.
static float g_sunPartial = 0.0;
#include "RayLibConstants.hlsli"  // (A2 r9) the shared kernel constants: one definition each
#if defined(RT_CHARACTERS)
static const uint kFlagFirstPerson = 4u;             // (45i) player in first person: no character ray for near pixels
static const uint kCharacterMask = 0x02u;            // the player (Backend::kCharacterMask)
static const uint kAllCharacters = 0x06u;
#	define RT_SCENE_MASK kSceneMask
#else
#	define RT_SCENE_MASK 0xF7  // (48a) every instance but terrain (Backend::kTerrainMask 0x08, RT reflections only); 0xFF before: identical without terrain
#endif
#if defined(SUN_DEBUG)
// (53z) The diagnostics variant (Ray Tracing > Diagnostics: Characters: Shadow Blockers with the sun, Characters: RT Geometry, the Ray Probe):
// this same trace with an output path (DebugTools.hlsli): t5 the part-class table, u1 the per-pixel record, u2 the probe record (sun table).
#	define DBG_TABLE_REG t5
#	define DBG_PIXEL_REG u1
#	define DBG_PROBE_REG u2
#	include "DebugTools.hlsli"
#	define VIS_RULE_OWNTRI_INSIDE kRuleOwnTriInside  // (53ac) Visibility.hlsli
#	define VIS_RULE_NEAR kRuleNear  // (53ai) Visibility.hlsli
#	define VIS_RULE_SKIN_MAP kRuleSkinMap  // (54p item 5) Visibility.hlsli
#	define VIS_RULE_SKIN_FADE kRuleSkinFade  // (V1 F2) Visibility.hlsli
static bool g_dbgProbePx = false;
static bool g_dbgSegStored = false;  // (U2) the first segment is on the probe record (words 33 - 37)
void DbgSunStore(uint a_word, uint a_value)
{
	if (g_dbgProbePx)
		DbgProbe.Store((kProbeSun + a_word) * 4u, a_value);
}
void DbgSunStore3(uint a_word, float3 a_value)
{
	if (g_dbgProbePx)
		DbgProbe.Store3((kProbeSun + a_word) * 4u, asuint(a_value));
}
/// The probe's record of sun ray i (RayProbe.h SunRay): its direction and the production verdict.
void DbgSunRay(uint a_i, float3 a_dir, bool a_blocked, float a_tHit, bool a_closest, uint a_charMask)
{
	if (!g_dbgProbePx || a_i >= kProbeSunRays)
		return;
	const uint b = (kProbeSun + 64u + a_i * kProbeSunRayWords) * 4u;
	DbgProbe.Store4(b, uint4(a_i + 1u, a_blocked ? 1u : 0u, asuint(a_tHit), a_closest ? 1u : 0u));
	DbgProbe.Store4(b + 16u, uint4(asuint(a_dir), a_charMask));
}
#else
#	define DBG_CAND(q, verdict, rule)
#	define DBG_AFTER(q, logOpaque)
#	define DBG_RAY(kind)
#	define DBG_ALPHA(a, thr)
#endif
// (S1.3 C0) Replay-only coverage counters (tools\screfrender\s13-definitions.md S13.3; empty unless RT_POLICY_COVER): the debug probe record's
// register (u2, the sun table's kDynDbgProbe range), DbgProbe itself in the debug variants.
#if defined(SUN_DEBUG)
#	define RL_COVER_BUF DbgProbe
#endif
#define RL_COVER_REG u2
#define RL_COVER_DEFAULT_ROW 0u
#include "RayLibCover.hlsli"
// (S3.1a C4) Unanswered-light counters, cover build only (RayLibCover.hlsli; no count variant of this kernel): the cover words 12288 + site.
// Sites: 0 N11 pixels inside the render size answered by the engine map (sky or outside the traced rectangle), 1 N12 pixels whose
// character rays the first-person cut drops (base and fill rays).
#define RL_UNANSWERED_BUF RL_COVER_BUF
#define RL_UNANSWERED_BASE 12288u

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

// (45j) World-locked jitter: a hash of the world position snapped to a cell about one pixel wide
// (power-of-two cell sizes, so the pattern only changes where the distance crosses a band). The
// same surface point keeps its rays while the camera moves: no crawling noise for the upscaler.
uint HashUint(uint x)
{
	x ^= x >> 16;
	x *= 0x7feb352du;
	x ^= x >> 15;
	x *= 0x846ca68bu;
	x ^= x >> 16;
	return x;
}

float2 WorldNoise(float3 P, float dist)
{
	const float footprint = max(dist * C.RenderSize.w * 1.2, 0.25);
	const float band = ceil(log2(footprint));
	const float cell = exp2(band);
	const float3 world = P + C.World.xyz;
	const int3 q = int3(floor(world / cell));
	uint h = HashUint(asuint(q.x) ^ HashUint(asuint(q.y) ^ HashUint(asuint(q.z) ^ asuint(int(band) + 64))));
	const float a = float(h & 0xFFFFu) / 65536.0;
	const float b = float(h >> 16) / 65536.0;
	return float2(a, b);
}

#if defined(RT_ALPHA)
// (45h) Alpha-tested casters (leaves, banners, fences): their instances are non-opaque, with the
// instance ID = 1 + their record. A candidate triangle is kept when the alpha of its texture at
// the hit (times material and vertex alpha) passes the shape's alpha test, as the game's own
// Lighting shader decides it. Opaque instances (ID 0) never reach this code.
static const uint kAlphaCandidateBudget = 32u;   // per ray; past it the ray counts as blocked (bounded cost)
static bool g_alphaUnread = false;  // (53az) AlphaBlocks met no readable record (set by it, read by Visibility.hlsli VisCutBlocks / VisOwnCutBlocks)

struct AlphaInfo
{
	uint UvBase;         // first entry of triangle 0 in AlphaUVs ((47q) 2 per triangle)
	uint Triangles;
	uint Texture;        // bindless slot, or kAlphaFallbackBit | layer of AlphaLayers
	uint Flags;
	float Threshold;     // keep when alpha >= threshold
	float AlphaScale;    // material alpha
	float TextureSize;   // (47q) the bindless texture's larger side and mip count (instead of GetDimensions; unused for copy layers)
	float TextureLevels;
	float4 UvTransform;  // xy offset, zw scale (the material's texcoord offset / scale)
};

StructuredBuffer<AlphaInfo> AlphaInfos : register(t2);
// (47q) Per triangle two entries: (uv0, uv1), (uv2, vertex alpha 0 | 1 << 8 | 2 << 16, 8 bits each); uv = half2 texcoord.
StructuredBuffer<uint2> AlphaUVs : register(t3);
Texture2DArray<float> AlphaLayers : register(t4);  // 256x256 alpha copies of textures D3D12 cannot open
Texture2D<float4> AlphaTextures[kAlphaTextureSlots] : register(t0, space1);
SamplerState AlphaSampler : register(s0);

// (S1.3 C1) The cut-out test is RayLib's (RayLibAlpha.hlsli), with the sun's rule: kFlagAlphaFootprint fine mips (64 / 256 texel floor, the
// copy layers at mip 0 or the footprint mip, the eased threshold), unreadable records counted (g_alphaUnread), the debug hook.
#define RL_ALPHA_FINE_MIPS ((asuint(C.Params.z) & kFlagAlphaFootprint) != 0u)
#define RL_ALPHA_UNREAD g_alphaUnread = true
#define RL_ALPHA_DBG(a, thr) DBG_ALPHA(a, thr)
#	if defined(RT_CHARACTERS)
#		define RL_ALPHA_COVERAGE
#	endif
#include "RayLibAlpha.hlsli"

// (S1.3 C2) The prepass's scene rays are RayLib's rows (RayLib.hlsli; generated by RayLibTrace.inl): kSunPrepass_Any (any hit) and
// kSunPrepass_Closest (closest hit, past the budget commit + Abort); the sun's RL_AlphaBlocks directly; footprint cone + tHit x ToSun.w.
#include "RayLib.hlsli"
#define RL_ROW kSunPrepass_Any
#define RL_SIGNATURE bool AnyHit(float3 origin, float3 direction, float tMax, float footprint, inout uint outFlags, out float tHit)
#define RL_ORIGIN origin
#define RL_DIR direction
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK RT_SCENE_MASK
#define RL_FOOTPRINT footprint
// Opaque triangles end the search on their own; a kept cut-out triangle ends it too.
#define RL_ON_CANDIDATE outFlags |= kOutAlphaCandidate; RO_SHEET_SKIP(q)  // (fix54m F2)
#define RL_ON_COMMIT DBG_CAND(q, kVerdictCommitted, kRuleNone);
#define RL_ON_REJECT DBG_CAND(q, kVerdictRejected, kRuleAlpha);
#define RL_EPILOGUE           \
	DBG_AFTER(q, true);       \
	tHit = q.CommittedRayT(); \
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"

#define RL_ROW kSunPrepass_Closest
#define RL_SIGNATURE bool ClosestHit(float3 origin, float3 direction, float tMax, float footprint, uint mask, out float tHit, out bool alphaHit)
#define RL_ON_CANDIDATE RO_SHEET_SKIP(q)  // (fix54m F2)
#define RL_ORIGIN origin
#define RL_DIR direction
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#define RL_FOOTPRINT footprint
#define RL_ON_COMMIT DBG_CAND(q, kVerdictCommitted, kRuleNone);
#define RL_ON_ACCEPT DBG_CAND(q, kVerdictAccepted, kRuleNone);
#define RL_ON_REJECT DBG_CAND(q, kVerdictRejected, kRuleAlpha);
#define RL_EPILOGUE                                                                                     \
	DBG_AFTER(q, true);                                                                                 \
	tHit = q.CommittedRayT();                                                                           \
	alphaHit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT && q.CommittedInstanceID() != 0u;          \
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"
#else
// (S1.3 C2) Without RT_ALPHA the same rows' plain form: cut-outs solid (FORCE_OPAQUE).
#include "RayLib.hlsli"
#define RL_ROW kSunPrepass_Any
#define RL_SIGNATURE bool AnyHit(float3 origin, float3 direction, float tMax, out float tHit)
#define RL_ORIGIN origin
#define RL_DIR direction
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK RT_SCENE_MASK
#define RL_FOOTPRINT 0.0
#define RL_EPILOGUE           \
	DBG_AFTER(q, true);       \
	tHit = q.CommittedRayT(); \
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"

#define RL_ROW kSunPrepass_Closest
#define RL_SIGNATURE bool ClosestHit(float3 origin, float3 direction, float tMax, uint mask, out float tHit)
#define RL_ORIGIN origin
#define RL_DIR direction
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#define RL_FOOTPRINT 0.0
#define RL_PLAIN_DRAIN
#define RL_EPILOGUE           \
	DBG_AFTER(q, true);       \
	tHit = q.CommittedRayT(); \
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"
#endif


#if defined(RT_CHARACTERS)
// (53ac) "Sun: Own Body From the Smooth Surface" (kFlagSunOwnBody; audit #2 / #3): a pixel on an opaque traced character (the shared receiver
// probe, Visibility.hlsli BodyKeyAt with the on-body tolerance) tests its OWN body from the smooth start (Hanika 2021) with the shared own-body
// verdict -- the outer side blocks from t = 0, the receiving triangle by its side (kFlagSunOwnTriSide), own hair / cut-outs as ordinary
// casters (kFlagSunHairCaster) -- instead of the 6-unit character TMin, which let every own-body hit nearer than 6 units through (lit stripes
// along the dark-side terminator, seen through skin's soft / transmission light; bangs 2 - 6 units from the forehead cast nothing). Other actors
// keep the character ray (TMin Bias.w). An own inner side met with no entry (an open garment's underside, a skinning mismatch) blocks only past
// Bias.w, as before. No receiver, no surface record or the flag off: exactly 53aa. Bindings: the scene's character surface records / table
// (t6 / t7: the point trace's t12 / t13 descriptors, more ranges of the sun table, no root DWORD).
static const uint kFlagSunOwnBody = 262144u;
static const uint kFlagSunOwnTriSide = 524288u;
static const uint kFlagSunHairCaster = 1048576u;
// (53af) Under kFlagSunHairCaster (each off = 53ae): A. a receiver probed kVisRecvOnCard behind the pixel
// (a card over the skin) takes no hair-caster rule; B. hair class only (other own cut-outs: the character ray from its TMin, 53aa);
// C. stochastic alpha on own hair hits.
static const uint kFlagSunHairOnCard = 2097152u;
static const uint kFlagSunHairOnly = 4194304u;
static const uint kFlagSunHairStoch = 8388608u;
// (53ai) Under the master Reference Rules (Debug), skin receivers with a smooth start (g_sunRecv; each off = 53af): Own Body: Facet-Scale
// Hits Ignored (kVisNearRelease in OwnBodySmooth); Own Body: Shading Offset (Visibility.hlsli VisShadingOffset of Ns . L times this
// pixel's visibility at the output; C++ sets it only without SIGMA, whose penumbra input reads the visibility as lit / shadowed).
static const uint kFlagSunNearRelease = 16777216u;
static const uint kFlagSunShadeOffset = 33554432u;
// (53al) Hair Shadow Density (density: World.w) and Own Clothing Cut-outs: Average Coverage (Visibility.hlsli g_visHairDensity / g_visClothCov;
// RayTracing.cpp kFlagSunHairDensity / kFlagSunClothCov). Each off = a16af90db. Stochastic per ray: the SIGMA route reads 0 / 1 visibility.
static const uint kFlagSunHairDensity = 67108864u;
static const uint kFlagSunClothCov = 134217728u;
// (53ao) "Other Actors: No Character TMin" (audit #4; under the master Reference Rules, off = 53al2): the character ray skips every character
// for its first Bias.w units from its offset origin, so another actor that near -- a hug, a hand on a shoulder, a body against a wall, feet on
// the floor -- cast no sun shadow. g_sunTMinKey (main, from the receiver probe): the receiving character's key (its own instances keep the
// TMin), 0 = a world surface, kSunTMinAll = unknown (the old rule). SunRayBlocked then tests that skipped range against the other characters
// from the receiving surface (Visibility.hlsli VisNearOthers). TracePointLightsCS kParamOtherTMin0 is the point lights' half.
static const uint kFlagSunOtherTMin0 = 268435456u;
// (R3 / R4, decision D-10) Moded alpha records (character cut-outs of a family on) multiply the ray's light (Visibility.hlsli VisLayerT): set on the
// Penumbra and RR routes only (the output is a fraction); SIGMA keeps the old coin flips for every record (its input is lit / shadowed).
static const uint kFlagSunLayers = 536870912u;
// (A2 / R3-R4 start, plan-unification "头发降噪" item 1) "New Rules: Hair: Sun Through Hair Without Coin Flip": the sun's character query takes the
// coverage candidates (hair under Hair Shadow Density, own hair under Partial Transmission, own clothing under Average Coverage) by their expected
// value, as the lamps and the hair pass already do (Visibility.hlsli g_visTransmit, 53ax: DXR any-hit translucent shadows, Cycles transparent
// shadows): the ray's light is scaled by 1 - coverage x density and goes on, instead of a per-ray 0 / 1 coin flip. Penumbra and RR routes only (the
// output is a fraction there; RayTracing.cpp never sets it on the SIGMA route, whose input is lit / shadowed until NRD SIGMA_SHADOW_TRANSLUCENCY).
// New rules only (CharacterTable); the light it lets through is summed into g_sunPartial like the moded records'.
static const uint kFlagSunTransmit = 0x40000000u;
static const uint kSunTMinAll = 0xFFFFFFFFu;
static const float kSunBodyMargin = 8.0;  // the character spheres grown by this much for the receiver probe (TracePointLightsCS kClothBoundsMargin)
ByteAddressBuffer CharSurface : register(t6);
ByteAddressBuffer CharSurfaceTable : register(t7);
#	if !defined(RT_ALPHA)
#		define RECV_CUT_SOLID
#	endif
#	if defined(RT_NEW_RULES) || defined(SUN_DEBUG)
#		define VIS_SKIN_MAP  // (54p item 5) Skin Facing From the Normal Map (Visibility.hlsli): the new-rules and debug variants only
#	endif
#	define VIS_REF_NORMAL_REGISTER u4  // (U3-3) Visibility.hlsli ReferenceNormalStore: this table's view (Backend kDynSunRefNormal; null unless the sun writes it)
#	include "Visibility.hlsli"
static float3 g_sunCharOrigin = 0.0;  // (R1) the character ray's start (SunOrigin)
static BodyRecv g_sunRecv;  // this pixel's receiving character (code 0 = none): set in main before its rays
static bool g_sunThisFrame = false;  // (53ay) g_sunRecv was found by this frame's probe alone (kVisAyThisFrame)
static uint g_sunTMinKey = 0xFFFFFFFFu;  // (53ao) the receiving character's key (kSunTMinAll: unknown, the old rule; 0: a world surface)
static float3 g_sunP = 0.0, g_sunNearOrigin = 0.0;  // (53ao) the receiving point and the near ray's start on it (P + N x kVisNearEps)
#	if defined(RT_NEW_RULES) || defined(SUN_DEBUG)
// (54n D1) Soft Terminator on Characters: the shading normal (Backend kDynAONormal: RTAO's normal prep, packed; a null view reads 0: none).
Texture2D<float> ShadeNormal : register(t10);
/// The pixel's soft-terminator factor (1 = not applied) and the shading normal it used (0 = none). Only a character receiver with a horizon.
/// (54p item 5) Not on a receiver the Skin Facing rule runs at (the normal map, not the smooth normal, is its surface there).
float SunSoftTerm(int2 a_p, float3 a_l, out float3 o_nsh)
{
	o_nsh = float3(0.0, 0.0, 0.0);
#		if RO_SURFACE_HIT
	// (U3-3) Not in the segment's arm: there the terminator term is Lighting's alone (RayTracing/ShadingTerminator.hlsli), and no shading normal is read
	// here; this trace-side term stays the switch-off arm's (New Rules: Character Table off, contract E2).
	[branch] if (g_roSegArm || (g_roFix & kRoFixSoftTerm) == 0u || (g_visAy & kRulesRayStart) == 0u || !RecvHasHorizon(g_sunRecv))
#		else
	[branch] if ((g_roFix & kRoFixSoftTerm) == 0u || (g_visAy & kRulesRayStart) == 0u || !RecvHasHorizon(g_sunRecv))
#		endif
		return 1.0;
	o_nsh = VisShadeNormalDecode(asuint(ShadeNormal[a_p]));
	[branch] if (SkinMapActive())
	{
		return 1.0;
	}
	return any(o_nsh != 0.0) ? VisSoftTerminator(g_sunRecv.ns, o_nsh, a_l) : 1.0;
}
#	endif
static uint g_dbgHorizonRays = 0u;  // (54n D2) SUN_DEBUG: rays this pixel decided by the horizon (below the smooth tangent plane, no ray)

// (45i) The character ray: characters only, hits nearer than tMin ignored (self-shadow acne). With RT_ALPHA alpha-tested character parts
// (hair) are non-opaque: tested against their cut-out like AnyHit. (S1.3 C3) Row kSunChar_Any, filter RL_F_CHARACTER_ANY_HIT (RayLibFilters.inl).
#define RL_ROW kSunChar_Any
#define RL_FILTER RL_F_CHARACTER_ANY_HIT
#define RL_SIGNATURE bool CharacterAnyHit(float3 origin, float3 direction, float tMin, float tMax, float footprint, uint mask, out float tHit)
#define RL_ORIGIN origin
#define RL_DIR direction
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#include "RayLibTrace.inl"

// Coverage view only: the nearest character surface along the probe (cut-outs ignored). (S1.3 C3) Row kSunChar_Closest, filter
// RL_F_CHARACTER_CLOSEST_HIT.
#define RL_ROW kSunChar_Closest
#define RL_FILTER RL_F_CHARACTER_CLOSEST_HIT
#define RL_SIGNATURE bool CharacterClosestHit(float3 origin, float3 direction, float tMax, out float tHit)
#define RL_ORIGIN origin
#define RL_DIR direction
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK kAllCharacters
#define RL_PLAIN_DRAIN
#include "RayLibTrace.inl"

// (50i, kFlagCharNearest) "SIGMA: Nearest Character Blocker": the character ray as CharacterAnyHit (characters only, TMin, cut-outs tested
// with RT_ALPHA) but closest hit: tHit is the NEAREST character blocker. Precedent: NRD README, "Distance to occluder (SIGMA)" -- the
// penumbra input must come from the closest occluder (ACCEPT_FIRST_HIT can't be used); same traversal as ClosestHit() above. (S1.3 C3) Row
// kSunChar_Nearest, filter RL_F_CHARACTER_NEAREST_HIT.
#define RL_ROW kSunChar_Nearest
#define RL_FILTER RL_F_CHARACTER_NEAREST_HIT
#define RL_SIGNATURE bool CharacterNearestHit(float3 origin, float3 direction, float tMin, float tMax, float footprint, uint mask, out float tHit)
#define RL_ORIGIN origin
#define RL_DIR direction
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#define RL_PLAIN_DRAIN
#include "RayLibTrace.inl"

// (53ac) The character ray of an own-body pixel (kFlagSunOwnBody): as CharacterAnyHit / CharacterNearestHit (TMin, cut-outs tested with RT_ALPHA,
// past the budget blocked), but the receiving character's instances (key a_skipKey) are not candidates: the smooth-start ray judges them.
// (53af) a_keepNonHair (B.): its non-hair cut-outs stay candidates of this ray (53aa: ordinary casters past the TMin).
// (S1.3 C3) The loop is RayLib's filter form: row kChar, filter RL_F_CHARACTER_SKIP_OWN (its rule logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_CHARACTER_SKIP_OWN
#define RL_SIGNATURE bool CharacterSkipOwn(float3 origin, float3 direction, float tMin, float tMax, float footprint, uint mask, uint a_skipKey, bool a_closest, bool a_keepNonHair, \
	out float tHit)
#define RL_ORIGIN origin
#define RL_DIR direction
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#include "RayLibTrace.inl"

// (53ac) The sun's character ray with the shared own-body rules: other actors from tMin, the own body from the smooth start (Visibility.hlsli
// OwnBodySmooth); closest: the nearer of the two blockers. Without an own-body receiver: the 53aa ray, unchanged.
bool SunCharacterRay(float3 origin, float3 dir, float tMin, float tMax, float footprint, uint mask, bool a_closest, out float tHit)
{
	const uint flags = asuint(C.Params.z);
	[branch] if ((flags & kFlagSunOwnBody) == 0u || !BodyRecvOpaque(g_sunRecv) || g_sunRecv.smooth == 0u)  // (53ay) 2 = kVisAySelfId's flat start
	{
		if (a_closest)
			return CharacterNearestHit(origin, dir, tMin, tMax, footprint, mask, tHit);
		return CharacterAnyHit(origin, dir, tMin, tMax, footprint, mask, tHit);
	}
	const uint own = g_sunRecv.code & 0xFFFFFFu;
	// (53af) A.: a receiver probed behind the pixel (a card over the skin) takes no hair-caster rule; B. / C. as the flags say.
	const bool hairCaster = (flags & kFlagSunHairCaster) != 0u && !((flags & kFlagSunHairOnCard) != 0u && g_sunRecv.behind > kVisRecvOnCard);
	const uint hairRules = !hairCaster ? 0u :
	                       (kVisHairCaster | ((flags & kFlagSunHairOnly) != 0u ? kVisHairOnly : 0u) |
	                        ((flags & kFlagSunHairStoch) != 0u ? kVisHairStoch : 0u));
	float tOther;
	// (53al) Own Clothing Cut-outs: Average Coverage: the non-hair cut-outs are the smooth-start ray's (OwnBodySmooth), not kept here.
	bool blocked = CharacterSkipOwn(origin, dir, tMin, tMax, footprint, mask, own, a_closest, (hairRules & kVisHairOnly) != 0u && !g_visClothCov, tOther);
	tHit = tOther;
	if (blocked && !a_closest)
		return true;
	const uint rules = ((flags & kFlagSunOwnTriSide) != 0u ? kVisOwnTriSide : 0u) | hairRules | (a_closest ? kVisClosest : 0u) |
	                   ((flags & kFlagSunNearRelease) != 0u ? kVisNearRelease : 0u);  // (53ai)
	float tOwn, selfOwn;
	DBG_RAY(kRayOwnSmooth);
	bool ownBlocked = OwnBodySmooth(g_sunRecv, dir, blocked ? tOther : tMax, mask, true, 0u, 0.0, rules, footprint, C.ToSun.w, tOwn, selfOwn);
	if (!ownBlocked && selfOwn >= RayOriginOldSunCharTMin(C.Bias.w)) {  // an inner side with no entry: as before (past the character TMin)
		ownBlocked = true;
		tOwn = selfOwn;
	}
	if (ownBlocked) {
		tHit = blocked ? min(tOther, tOwn) : tOwn;
		return true;
	}
	return blocked;
}
#endif

// (D9-56) The new rules' own variants (RT_NEW_RULES, picked by the Backend when the word has kRulesRayStart), as TraceReflectCS: the old
// variants see none of the new rules' bits (they are only ever set with kRulesRayStart: RayTracing::TraceRulesWord), so their new code folds
// away; the new variants see kRulesRayStart always, so the old start rules fold away. The SUN_DEBUG variants keep both at run time.
uint SunRulesWord()
{
	const uint w = uint(C.Params.y) >> 10u;
#if defined(RT_NEW_RULES)
	return w | kRulesRayStart;
#elif defined(SUN_DEBUG)
	return w;
#else
	return w & ~(kRulesRayStart | kRulesCharTable | kRulesCarried | kRulesMarks);
#endif
}

// (53ay) The sun ray's start: on an opaque character receiver with a smooth (or flat) start under kVisAyHorizon, offset from the Hanika-lifted
// surface along its interpolated normal (not the 1-pixel depth normal: one facet's, which flipped whole triangles at a grazing sun).
#if RO_RAY_SEGMENT
// (U2) The pixel's receiving surface for the ray segment (RayOriginTable.hlsli RaySegmentOf: every sun ray of the new rules, the scene and the
// character query from the same segment), set by SunOrigin in the arm whose switches are on (New Rules: Ray Start and Character Table); g_roSegArm
// false: a switched-off arm, its former starts (contract E2).
static RaySurface g_sunSurf;
static uint g_sunVoids = 0u;       // (U2-3) this pixel's rays without a valid segment (left out of its estimate)
static uint g_sunVoidsTaken = 0u;  // ... of them already taken off its ray count
#	define SUN_SEG_VOIDS_OFF(a_rays) { a_rays -= g_sunVoids - g_sunVoidsTaken; g_sunVoidsTaken = g_sunVoids; }
#endif
float3 SunOrigin(float3 P, float3 N, float a_bias, float3 L)
{
#if RO_RAY_SEGMENT
	[branch] if ((SunRulesWord() & (kRulesRayStart | kRulesCharTable)) == (kRulesRayStart | kRulesCharTable))
	{
		g_ownP = P;
		g_ownN = N;
#	if !defined(RT_CHARACTERS)
		g_sunSurf = RaySurfaceMake(P, N, g_roDepthErr, kRaySurfOpaque);  // a world pixel (the character variants made it in main, from the receiver)
		g_roSegArm = true;
#	endif
		return RaySegmentOf(g_sunSurf, RayTargetToward(L, C.Params.w)).origin;  // the segment's start (the culling tests' origin)
	}
#endif
#if defined(RT_CHARACTERS)
	[branch] if ((g_visAy & kRulesRayStart) != 0u)
	{
		g_sunCharOrigin = ReceiverStart(g_sunRecv, P, N, g_roDepthErr, g_roTracedErr, L);
		g_ownP = P;
		g_ownN = N;
		return SceneStart(P, N, g_roDepthErr);
	}
#else
	[branch] if ((SunRulesWord() & kRulesRayStart) != 0u)
	{
		g_ownP = P;
		g_ownN = N;
#if RO_NEW_PATH
		return RayOriginScene(P, N, g_roDepthErr);  // (A2) RayOriginTable.hlsli
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
		return P + N * g_roDepthErr;
#endif
	}
#endif
#if defined(RT_CHARACTERS)
	[branch] if ((g_visAy & kVisAyHorizon) != 0u && (asuint(C.Params.z) & kFlagSunOwnBody) != 0u && BodyRecvOpaque(g_sunRecv) && g_sunRecv.smooth != 0u)
	{
		return RayOriginAlong(RayOriginAlong(g_sunRecv.origin, g_sunRecv.ns, a_bias), L, a_bias * 0.5);  // (A2) RayOriginTable.hlsli
	}
#endif
	return RayOriginAlong(RayOriginAlong(P, N, a_bias), L, a_bias * 0.5);  // (A2) RayOriginTable.hlsli (the old rules' 53ay start)
}

// (45k, kFlagRtSurface) Is the visible surface at P part of the ray-traced scene? A short segment
// through P along the view ray, any hit (cut-outs taken as solid), every instance (characters too).
// The tolerance is tight so that grass standing on traced ground is not taken for the ground. (S1.3 C4) Probe row kSunSurfaceProbe.
#define RL_ROW kSunSurfaceProbe
#define RL_SIGNATURE bool SurfaceProbe(float3 P, float3 V, float3 N, float dist, out bool o_opaque)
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
// (47r) Whether the hit found is on an instance without a cut-out record (ID 0: forced opaque in the TLAS) -- the point pass's
// non-alpha probe (it culls the non-opaque ones) would find a hit too then.
#define RL_EPILOGUE                                                     \
	const bool hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;     \
	o_opaque = hit && q.CommittedInstanceID() == 0u;                    \
	return hit;
#include "RayLibTrace.inl"

// (45k) The direction of sun ray i of this pixel (a point on the sun disc).
float3 SunRay(float3 L, float3 T, float3 B, float n0, float n1, uint i, bool r2)
{
	// 45j: golden-ratio steps per ray. R2 (kFlagR2Noise): the 2D R2 sequence, so the extra rays of
	// a pixel and the rays of neighbouring frames stay decorrelated in both dimensions.
	const float2 step = r2 ? float2(0.7548776662, 0.5698402910) : float2(0.6180340, 0.7548777);
	const float u1 = frac(n0 + float(i) * step.x);
	const float u2 = frac(n1 + float(i) * step.y);
	const float r = sqrt(u1) * C.ToSun.w;
	float s, c;
	sincos(6.2831853 * u2, s, c);
	return normalize(L + (T * c + B * s) * r);
}

// (45k) One sun ray: blocked or not, and the blocker's distance. closest: the nearest blocker
// along the ray (where the denoiser needs the penumbra width), else any blocker.
// (45l) charMask: which characters the character ray tests (0 = none: no character ray).
#if (defined(RT_POLICY_HAIR_TWIN) || defined(RT_POLICY_SCENE_OFFSET)) && !defined(RT_CHARACTERS)  // (S0.4 round 4) Visibility.hlsli is not included here
static uint g_visBb = 0u;
#endif
#if defined(RT_POLICY_SCENE_OFFSET)
static float3 g_sunSceneShift = float3(0.0, 0.0, 0.0);  // (S0.4 round 4) replay-only: the scene ray's origin shift to the Waechter-Binder offset scale
#	define RT_SUN_SCENE_ORIGIN (origin + g_sunSceneShift)  // the scene ray only; the character rays keep origin
#else
#	define RT_SUN_SCENE_ORIGIN origin
#endif
#if RO_RAY_SEGMENT
// (U2) The scene query of one segment (rows kSunPrepass_Any / _Closest).
bool SunSceneSeg(RaySegment a_g, float footprint, bool closest, inout uint outFlags, out float tHit)
{
#	if defined(RT_ALPHA)
	[branch] if (closest)
	{
		bool alphaHit;
		return ClosestHit(a_g.origin, a_g.dir, a_g.tMax, footprint, RT_SCENE_MASK, tHit, alphaHit);
	}
	return AnyHit(a_g.origin, a_g.dir, a_g.tMax, footprint, outFlags, tHit);
#	else
	[branch] if (closest)
		return ClosestHit(a_g.origin, a_g.dir, a_g.tMax, RT_SCENE_MASK, tHit);
	return AnyHit(a_g.origin, a_g.dir, a_g.tMax, tHit);
#	endif
}

// (U2) One sun ray of the segment's arm: its start, direction and interval are the ray segment's (RayOriginTable.hlsli RaySegmentOf: the pixel's
// receiving surface g_sunSurf toward the jittered sun direction, to the scene bound C.Params.w); the scene query, the world restart's segment and the
// one character query all from it. The rules around the rays (the horizon, the restart's dark side, the character table) as they were.
bool SunRaySeg(float3 a_dir, float footprint, uint charMask, bool closest, inout uint outFlags, out float tHit)
{
	tHit = 0.0;
	const RaySegment seg = RaySegmentOf(g_sunSurf, RayTargetToward(a_dir, C.Params.w));
	g_roSegVoid = seg.state == kRaySegNone;
	g_sunVoids += g_roSegVoid ? 1u : 0u;  // (U2-3) no valid segment: this ray is left out of the pixel's estimate (main: rays -= its voids)
#	if defined(SUN_DEBUG)
	if (!g_dbgSegStored)
	{
		g_dbgSegStored = true;  // (U2) the probe's record of the pixel's first segment: the start's offset off the surface (along Ng), direction, TMax
		DbgSunStore(33u, asuint(length(seg.origin - g_sunSurf.p)));
		DbgSunStore3(34u, seg.dir);
		DbgSunStore(37u, asuint(seg.tMax));
	}
#	endif
	[branch] if (seg.state != kRaySegEmit)
		return false;  // no ray (U2-3): lit inside a clearance (never toward the sun), or no sample (counted in g_sunVoids)
#	if defined(RT_CHARACTERS)
	// (R1; U3-2) The horizon: a sample below the receiver's reference tangent plane (its continuous surface's, Visibility.hlsli ReceiverSurfaceAt) is
	// blocked by the surface itself, at its start.
	[branch] if (VIS_SEG_HORIZON_BLOCKS(g_sunRecv, seg.dir))  // (U3-2) the segment's one horizon test (Visibility.hlsli)
	{
#		if defined(SUN_DEBUG)
		g_dbgHorizonRays += 1u;  // (54n D2)
#		endif
		tHit = g_roTracedErr;
		outFlags |= kOutCharacter;
		return true;
	}
#	endif
	DBG_RAY(kRaySunScene);
	bool blocked = SunSceneSeg(seg, footprint, closest, outFlags, tHit);
	RaySegCountHit(seg, blocked, tHit);
	// (R1) A world pixel blocked close to its start: again from the traced surface (RayOrigin.hlsli), its own segment toward the same direction.
#	if defined(RT_CHARACTERS)
	const bool worldPixel = !RecvIsCharacter(g_sunRecv);
#	else
	const bool worldPixel = true;
#	endif
	float3 again;
	float2 roSkip;
	[branch] if (worldPixel && blocked && WorldRestart(seg.dir, tHit, RT_SCENE_MASK, again, roSkip))
	{
		const RaySegment rs = RaySegmentOf(g_roRestart, RayTargetToward(seg.dir, C.Params.w));
		RoRestartSegment(rs);
		// (fix54m F4) A smooth start (roSkip.y > 0) leaves its own plane's crossing out: [0, roSkip.x] then [roSkip.y, end) (RoSmoothStart).
		const bool split = roSkip.y > 0.0;
		const RaySegment first = RaySegmentUntil(rs, split ? max(roSkip.x, 0.0) : rs.tMax);
		blocked = false;
		tHit = 0.0;
		[branch] if (rs.state == kRaySegEmit && first.tMax > 0.0)
		{
			blocked = SunSceneSeg(first, footprint, closest, outFlags, tHit);
			RaySegCountHit(first, blocked, tHit);
		}
		[branch] if (rs.state == kRaySegEmit && split && !blocked && roSkip.y < rs.tMax)
		{
			const RaySegment beyond = RaySegmentFrom(rs, roSkip.y);
			blocked = SunSceneSeg(beyond, footprint, closest, outFlags, tHit);
			RaySegCountHit(beyond, blocked, tHit);
			tHit += roSkip.y;
		}
	}
#	if defined(SUN_DEBUG)
	DbgListRay(seg.origin, seg.dir, seg.tMin, seg.tMax, RT_SCENE_MASK, kRayListScene);
	DBG_RAY(kRaySunChar);
#	endif
#	if defined(RT_CHARACTERS)
	// (R1 / R2) One character query from the same segment (Visibility.hlsli CharacterTable). SIGMA: the nearest of both blockers.
	const bool nearest = closest && (asuint(C.Params.z) & kFlagCharNearest) != 0u;
	[branch] if (charMask != 0u && (!blocked || nearest))
	{
		const uint sf = asuint(C.Params.z);
		const uint rules = (nearest ? kVisClosest : 0u) | ((sf & kFlagSunHairStoch) != 0u ? kVisHairStoch : 0u) | kTableCutSolid;  // (U3-1) no near release
		float tChar;
		DBG_RAY(kRaySunChar);
#		if defined(RT_ALPHA)
		g_visTrans = 1.0;  // (R3 / R4) the moded cut-outs' product on this ray
		g_visTransmit = (sf & kFlagSunTransmit) != 0u;  // (A2) the coverage candidates by their expected value (kFlagSunTransmit)
#		endif
		const RaySegment charSeg = RaySegmentUntil(seg, blocked ? tHit : seg.tMax);  // nearer than the scene's blocker only
		const bool charBlocked = CharacterTable(g_sunRecv, charSeg.origin, charSeg.dir, charSeg.tMax, charMask, 0u, 0u, 0.0, rules, footprint, C.ToSun.w, tChar);
		RaySegCountHit(charSeg, charBlocked, tChar);
		[branch] if (charBlocked)
		{
			outFlags |= blocked ? 0u : kOutCharacter;
			tHit = tChar;
			blocked = true;
		}
#		if defined(RT_ALPHA)
		g_visTransmit = false;
		if (!blocked && g_visTrans < 1.0)
			g_sunPartial += 1.0 - g_visTrans;
		g_visTrans = 1.0;
#		endif
	}
#		if defined(SUN_DEBUG)
	if (charMask != 0u)
		DbgListRay(seg.origin, seg.dir, seg.tMin, seg.tMax, charMask, kRayListChar);
#		endif
#	endif
	return blocked;
}
#endif

bool SunRayBlocked(float3 origin, float3 dir, float footprint, uint charMask, bool closest, inout uint outFlags, out float tHit)
{
#if RO_RAY_SEGMENT
	[branch] if (g_roSegArm)
	{
		return SunRaySeg(dir, footprint, charMask, closest, outFlags, tHit);  // (U2) the segment's arm
	}
#endif
	tHit = 0.0;
	bool blocked;
#if defined(RT_CHARACTERS)
	// (R1) The horizon: a sample below the receiver's smooth tangent plane is blocked by the surface itself, at its start.
	const bool newRules = (g_visAy & kRulesRayStart) != 0u;
	[branch] if (newRules && VIS_HORIZON_BLOCKS(g_sunRecv, dir))  // (54p item 5) the one horizon test (Visibility.hlsli)
	{
#	if defined(SUN_DEBUG)
		g_dbgHorizonRays += 1u;  // (54n D2)
#	endif
		tHit = g_roTracedErr;
		outFlags |= kOutCharacter;
		return true;
	}
#endif
	DBG_RAY(kRaySunScene);
#if defined(RT_ALPHA)
	[branch] if (closest)
	{
		bool alphaHit;
		blocked = ClosestHit(RT_SUN_SCENE_ORIGIN, dir, C.Params.w, footprint, RT_SCENE_MASK, tHit, alphaHit);
	}
	else
	{
		blocked = AnyHit(RT_SUN_SCENE_ORIGIN, dir, C.Params.w, footprint, outFlags, tHit);
	}
#else
	[branch] if (closest)
		blocked = ClosestHit(RT_SUN_SCENE_ORIGIN, dir, C.Params.w, RT_SCENE_MASK, tHit);
	else
		blocked = AnyHit(RT_SUN_SCENE_ORIGIN, dir, C.Params.w, tHit);
#endif
	// (R1) A world pixel blocked close to its start: again from the traced surface (RayOrigin.hlsli).
#if defined(RT_CHARACTERS)
	const bool worldPixel = newRules && !RecvIsCharacter(g_sunRecv);
#else
	const bool worldPixel = (SunRulesWord() & kRulesRayStart) != 0u;
#endif
	float3 again;
	float2 roSkip;
	[branch] if (worldPixel && blocked && WorldRestart(dir, tHit, RT_SCENE_MASK, again, roSkip))
	{
		// (fix54m F4) A smooth start (roSkip.y > 0) leaves its own plane's crossing out: [0, roSkip.x] then [roSkip.y, end) (RoSmoothStart).
		const bool split = roSkip.y > 0.0;
		const float tEnd = split ? max(roSkip.x, 0.0) : C.Params.w;
		blocked = false;
		tHit = 0.0;
		[branch] if (tEnd > 0.0)
		{
#if defined(RT_ALPHA)
			[branch] if (closest)
			{
				bool alphaHit;
				blocked = ClosestHit(again, dir, tEnd, footprint, RT_SCENE_MASK, tHit, alphaHit);
			}
			else
			{
				blocked = AnyHit(again, dir, tEnd, footprint, outFlags, tHit);
			}
#else
			[branch] if (closest)
				blocked = ClosestHit(again, dir, tEnd, RT_SCENE_MASK, tHit);
			else
				blocked = AnyHit(again, dir, tEnd, tHit);
#endif
		}
		[branch] if (split && !blocked && roSkip.y < C.Params.w)
		{
			const float3 beyond = RayOriginAlong(again, dir, roSkip.y);  // (A2) RayOriginTable.hlsli (the split ray's continuation)
#if defined(RT_ALPHA)
			[branch] if (closest)
			{
				bool alphaHit;
				blocked = ClosestHit(beyond, dir, C.Params.w - roSkip.y, footprint, RT_SCENE_MASK, tHit, alphaHit);
			}
			else
			{
				blocked = AnyHit(beyond, dir, C.Params.w - roSkip.y, footprint, outFlags, tHit);
			}
#else
			[branch] if (closest)
				blocked = ClosestHit(beyond, dir, C.Params.w - roSkip.y, RT_SCENE_MASK, tHit);
			else
				blocked = AnyHit(beyond, dir, C.Params.w - roSkip.y, tHit);
#endif
			tHit += roSkip.y;
		}
	}
#if defined(SUN_DEBUG)
	DbgListRay(origin, dir, 0.0, C.Params.w, RT_SCENE_MASK, kRayListScene);
	DBG_RAY(kRaySunChar);
#endif
#if defined(RT_CHARACTERS)
	// (R1 / R2) One character query from the same start (Visibility.hlsli CharacterTable). SIGMA: the nearest of both blockers.
	[branch] if (newRules)
	{
		const bool nearest = closest && (asuint(C.Params.z) & kFlagCharNearest) != 0u;
		[branch] if (charMask != 0u && (!blocked || nearest))
		{
			const uint sf = asuint(C.Params.z);
			const uint rules = (nearest ? kVisClosest : 0u) | ((sf & kFlagSunNearRelease) != 0u ? kVisNearRelease : 0u) |
			                   ((sf & kFlagSunHairStoch) != 0u ? kVisHairStoch : 0u) | kTableCutSolid;
			float tChar;
			DBG_RAY(kRaySunChar);
#if defined(RT_ALPHA)
			g_visTrans = 1.0;  // (R3 / R4) the moded cut-outs' product on this ray
#	if defined(RT_NEW_RULES) || defined(SUN_DEBUG)  // (A2) a run-time write here changes the old variants' DXIL (spec-r1-r2 A13)
			g_visTransmit = (sf & kFlagSunTransmit) != 0u;  // (A2) the coverage candidates by their expected value (kFlagSunTransmit)
#	endif
#elif defined(VIS_SKIN_MAP)
			g_visTrans = 1.0;  // (V1 F2) the faded own bumps' product on this ray (Visibility.hlsli SkinMapFadeWeight)
#endif
			[branch] if (CharacterTable(g_sunRecv, g_sunCharOrigin, dir, blocked ? tHit : C.Params.w, charMask, 0u, 0u, 0.0, rules, footprint, C.ToSun.w, tChar))
			{
				outFlags |= blocked ? 0u : kOutCharacter;
				tHit = tChar;
				blocked = true;
			}
#if defined(RT_ALPHA)
#	if defined(RT_NEW_RULES) || defined(SUN_DEBUG)
			g_visTransmit = false;
#	endif
			if (!blocked && g_visTrans < 1.0)
				g_sunPartial += 1.0 - g_visTrans;
			g_visTrans = 1.0;
#elif defined(VIS_SKIN_MAP)
			if (!blocked && g_visTrans < 1.0)
				g_sunPartial += 1.0 - g_visTrans;  // (V1 F2) the light the faded own bumps took, as the moded records' (RT_ALPHA above)
			g_visTrans = 1.0;
#endif
		}
		return blocked;
	}
	// (50i, kFlagCharNearest: SIGMA mode only, the closest-hit ray) The character ray reports the nearest character blocker: closest hit
	// when the scene ray is free, and where the scene ray is blocked a character in front of that blocker (TMax = the scene's hit) shortens
	// tHit. Whether the pixel is blocked never changes (only the distance SIGMA turns into the penumbra width).
	[branch] if (closest && (asuint(C.Params.z) & kFlagCharNearest) != 0u && charMask != 0u)
	{
		if (!blocked) {
			blocked = SunCharacterRay(origin, dir, RayOriginOldSunCharTMin(C.Bias.w), C.Params.w, footprint, charMask, true, tHit);  // (53ac) + the own-body rules
			outFlags |= blocked ? kOutCharacter : 0u;
		} else if (tHit > RayOriginOldSunCharTMin(C.Bias.w)) {
			float tChar;
			if (SunCharacterRay(origin, dir, RayOriginOldSunCharTMin(C.Bias.w), tHit, footprint, charMask, true, tChar))
				tHit = tChar;
		}
	}
	else if (!blocked && charMask != 0u)
	{
		blocked = SunCharacterRay(origin, dir, RayOriginOldSunCharTMin(C.Bias.w), C.Params.w, footprint, charMask, false, tHit);  // (53ac) + the own-body rules
		outFlags |= blocked ? kOutCharacter : 0u;
	}
	// (53ao) Other Actors: No Character TMin: the range the character ray skipped (its start's offset off the surface + Bias.w) against the
	// other characters, from the receiving surface (VisNearOthers; cut-outs as the character ray: forced opaque without RT_ALPHA).
	[branch] if (!blocked && charMask != 0u && g_sunTMinKey != kSunTMinAll)
	{
		// only where a character's bounds lie within the near ray's reach of the receiving point
		const float reach = length(origin - g_sunP) + RayOriginOldSunCharTMin(C.Bias.w);
		const float3 d0 = g_sunP - C.Spheres[0].xyz, d1 = g_sunP - C.Spheres[1].xyz;
		const float r0 = C.Spheres[0].w + reach, r1 = C.Spheres[1].w + reach;
		[branch] if ((C.Spheres[0].w > 0.0 && dot(d0, d0) <= r0 * r0) || (C.Spheres[1].w > 0.0 && dot(d1, d1) <= r1 * r1))
		{
			float tNear;
			DBG_RAY(kRayNear);
			blocked = VisNearOthers(g_sunNearOrigin, dir, reach, charMask, g_sunTMinKey, 0u, 0.0, footprint, C.ToSun.w, true, tNear);
			if (blocked) {
				tHit = tNear;
				outFlags |= kOutCharacter;
			}
		}
	}
#	if defined(SUN_DEBUG)
	if (charMask != 0u) {
		DbgListRay(origin, dir, 0.0, C.Params.w, charMask, kRayListChar);
		if (!blocked)
			DbgNearSkip(origin, dir, RayOriginOldSunCharTMin(C.Bias.w), charMask, 0u, 0.0, ((asuint(C.Params.z) & kFlagSunOwnBody) != 0u && BodyRecvOpaque(g_sunRecv) && g_sunRecv.smooth == 1u) ? (g_sunRecv.code & 0xFFFFFFu) : 0u);  // the character ray starts at Bias.w: nearer character parts are not looked at
	}
#	endif
#endif
	return blocked;
}

// (S3.1a) The kernel's light-visibility entry (RayLibLight.inl): the sun prepass row.
#define RL_LV_SUN_PREPASS
#include "RayLibLight.inl"

#if defined(RT_CHARACTERS)
// (53p, kFlagCharDebug) Is P inside a character bounding sphere (camera-relative; r 0 = none)?
bool CharSphereContains(float3 P, float4 sphere)
{
	const float3 d = P - sphere.xyz;
	return sphere.w > 0.0 && dot(d, d) <= sphere.w * sphere.w;
}

// (45l, kFlagCharCull) Does the sun ray from origin pass a character's bounding sphere (the cone
// widens it by tan * distance)? The character ray is skipped otherwise.
bool SphereOnRay(float3 origin, float3 L, float4 sphere)
{
	if (sphere.w <= 0.0)
		return false;
	const float3 oc = sphere.xyz - origin;
	const float along = dot(oc, L);
	const float radius = sphere.w + max(along, 0.0) * C.ToSun.w;
	if (along < -radius)
		return false;
	return dot(oc, oc) - along * along <= radius * radius;
}
#endif

// (45l) Is this pixel traced this frame? Checkerboard: every other pixel, alternating per frame;
// half: one pixel of each 2x2, rotating per frame. The others are filled from their traced
// neighbours in the group (after the second barrier).
bool PatternActive(int2 p, uint frame, uint pattern)
{
	if (pattern == kPatternChecker)
		return ((uint(p.x) + uint(p.y) + frame) & 1u) == 0u;
	if (pattern == kPatternHalf)
		return ((uint(p.x) & 1u) + (uint(p.y) & 1u) * 2u) == (frame & 3u);
	return true;
}

#if defined(SUN_DEBUG)
// (53z) "Characters: RT Geometry": a primary ray from the camera through the pixel against the ray-traced characters only (this frame's
// skinned BLASes, the pose the shadow rays see), cut-out parts tested with the production AlphaBlocks; the nearest one of the selected part
// class (filter 0 = all). x = class | front << 4 | character hit << 5 | scene hit << 6 | written << 7 | triangle hash << 8 | half(scene t) << 16,
// y = the character hit's distance (float bits). OverlayCS CHAR_RT_GEOMETRY compares both with the final depth (hair included).
uint2 DbgSunGeometry(int2 p)
{
#	if defined(RT_CHARACTERS)
	const uint filter = (DbgTableMode() >> 16u) & 0xFFu;
	const float3 dir = normalize(PositionAt(p, 0.5));
	RayDesc r;
	r.Origin = 0.0;
	r.Direction = dir;
	r.TMin = 0.0;
	r.TMax = 1.0e5;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, kAllCharacters, r);
	uint guard = 0u;
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		uint flags;
		const uint cls = DbgClassOf(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), flags);
		guard += 1u;
		if (guard >= 512u)
			q.Abort();
		if (filter != 0u && cls != filter)
			continue;
		bool solid = q.CandidateInstanceID() == 0u;
#		if defined(RT_ALPHA)
		if (!solid)
			solid = RL_AlphaBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), q.CandidateTriangleRayT() * C.RenderSize.w * 1.2);
#		else
		solid = true;  // without RT_ALPHA the character ray takes every part as solid (FORCE_OPAQUE)
#		endif
		if (solid)
			q.CommitNonOpaqueTriangleHit();
	}
	uint x = 0x80u;
	float tc = 0.0;
	if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
		uint flags;
		const uint cls = DbgClassOf(q.CommittedInstanceIndex(), q.CommittedGeometryIndex(), flags);
		tc = q.CommittedRayT();
		const uint hash = (q.CommittedInstanceIndex() * 73856093u) ^ (q.CommittedGeometryIndex() * 19349663u) ^ (q.CommittedPrimitiveIndex() * 83492791u);
		x |= (cls & 0xFu) | (q.CommittedTriangleFrontFace() ? 0x10u : 0u) | 0x20u | (((hash ^ (hash >> 7u) ^ (hash >> 14u)) & 0x7Fu) << 8u);
	}
	RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES | RAY_FLAG_FORCE_OPAQUE> s;
	s.TraceRayInline(Scene, RAY_FLAG_NONE, RT_SCENE_MASK, r);
	while (s.Proceed()) {
	}
	if (s.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
		x |= 0x40u | (f32tof16(s.CommittedRayT()) << 16u);
	return uint2(x, asuint(tc));
#	else
	return uint2(0x80u, 0u);  // no characters in this frame's scene
#	endif
}
#endif

// (45k) Per group: each pixel's class after its first rays (adaptive rays) and whether its
// surface is a traced caster (mask dilation), with its distance to the camera.
static const uint kClassNone = 0u, kClassLit = 1u, kClassShadow = 2u, kClassMixed = 3u, kClassRtSurface = 4u;
groupshared uint gsClass[64];
groupshared float gsDist[64];
// (45l) The traced result per pixel (-1 = not traced this frame) and its blocker distance, for the pattern fill.
groupshared float gsVis[64];
groupshared float gsT[64];
#if defined(RT_CHARACTERS) && RO_SURFACE_HIT
// (U1-3) A pixel without an answer (the receiving surface's entry could not tell its surface) is not traced: it is filled from the valid
// pixels of its group on its surface (package/Shaders/Common/NoAnswerFill.hlsli: the one same-surface test) or falls back to the engine's
// mask. Per pixel: its receiving surface's identity (NaIdentity: x key, y geometry) and its DepthMask marks (z).
#	include "../../../../package/Shaders/Common/NoAnswerFill.hlsli"
groupshared uint3 gsNa[64];
static const uint kNaFilled = 1u, kNaFallback = 2u;
#endif
#if RO_RAY_SEGMENT
// The counter (Backend sunCounter_, root UAV u3 of every sun dispatch): words 0 pixels without an answer, 1 of them filled, 2 of them fallen back
// (U1-3, the character variants); (U2-3) 3 - 7 the ray segment's counters (RO_SEG_COUNTERS_FLUSH). Monotonic.
RWByteAddressBuffer SunCounter : register(u3);
static const uint kSunSegWord = 3u;
#endif

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex)
{
	// (45k) No early return before the group barriers below: every thread reaches them.
	const int2 p = int2(dtid.xy);
	const uint flags = asuint(C.Params.z);
	// (53ay) Params.y = the frame (0 - 1023) + 1024 x the "Own Body Shadows: 53ay Rules" word (Visibility.hlsli g_visAy).
	const uint frame = uint(C.Params.y) & 1023u;
#if defined(RT_CHARACTERS)
	g_visAy = SunRulesWord();  // (D9-56) the variant's rules
	g_visAz = (g_visAy >> 5u) & 3u;  // (53az)
#endif
#if defined(RT_POLICY_HAIR_TWIN) || defined(RT_POLICY_SCENE_OFFSET)  // (S0.4 round 4) the replay-only policies (every sun variant)
	g_visBb = (uint(C.Params.y) >> 17u) & 7u;  // (S0.4 round 6) + bit 9 kVisBbSheet  // the rules word's bit 7 kVisBbTwin, bit 8 kVisBbSceneRef (set only by tools\screplay)
#endif
	const bool inside = all(float2(p) < C.RenderSize.xy);
	const float dm = inside ? DepthMask[p] : 0.0;
	const float depth = abs(dm);
	bool valid = inside && depth < 0.999999 && depth > 0.0;
	float3 P = 0.0;
	if (valid) {
		P = PositionAt(p, depth);
		valid = !(P.x < C.Rect.x || P.y < C.Rect.y || P.x > C.Rect.z || P.y > C.Rect.w);
	}
	RL_UNANSWERED_ADD(0u, (inside && !valid) ? 1u : 0u);  // (S3.1a) N11

	float coverage = 0.0;
	float hitDelta = 0.5;
	float dist = 0.0;
	float3 N = float3(0, 0, 1);
	float3 Nd = float3(0, 0, 1);  // (47q) the depth normal before the stable-normal override (the point pass's normal)
	float3 V = float3(0, 0, 1);
	bool rtSurface = false;
	bool traced = false;
	bool skipped = false;
	bool filled = false;  // (45l) not traced this frame (pattern): filled from its neighbours
	float filledVis = 1.0;
	uint hits = 0u, rays = 0u, outFlags = 0u;
	float tBlocker = 0.0;
	float tSumAny = 0.0;
	uint tCountAny = 0u;
	float3 origin = 0.0, L = 0.0, T = 0.0, B = 0.0;
	float n0 = 0.0, n1 = 0.0, footprint0 = 0.0;
	uint charMask = 0u;
#if defined(RT_CHARACTERS)
	bool newRules = false, charTable = false, nearCut = false, viewModel = false;  // (R1 / R2)
#	if RO_SURFACE_HIT
	bool noAnswer = false;  // (U1-3) the receiving surface's entry could not tell this pixel's surface: no ray
	uint naState = 0u;      // (U1-3) for such a pixel: kNaFilled from its group, or kNaFallback
	float naVis = 1.0, naT = 0.0;
	g_surfHit = SurfaceHitNone();
#	endif
#endif
	uint extraRaysPx = uint(C.Extra.x);
	const bool r2 = (flags & kFlagR2Noise) != 0u;
	const bool blockerDist = (flags & kFlagBlockerDist) != 0u && (flags & kFlagCoverage) == 0u;
	// (45l) Blocker distance: closest hit on the first ray everywhere (45k), or only at the edges.
	const bool closestFirst = blockerDist && (flags & kFlagBlockerEdges) == 0u;
	const uint patternBits = asuint(C.Extra.w);
#if defined(RT_NEW_RULES) || defined(SUN_DEBUG)
	g_roFix = (patternBits >> 8u) & (kRoFixSheet | kRoFixTrust | kRoFixSmooth | kRoFixSoftTerm | kRoFixSkinMap);  // (54p item 5) + bit 12 kRoFixSkinMap; (fix54m) the R1 world-receiver fixes; (54n D1) bit 11 kRoFixSoftTerm. The R1 world-receiver fixes (RayTracing.cpp kPatternRoSheet / kPatternRoTrust / kPatternRoSmooth)
#endif
#if defined(VIS_SKIN_MAP)
	g_roFix |= (patternBits >> 8u) & kRoFixSkinFade;  // (V1 F2) bit 13: Skin Facing: Fade Near Own Bumps (RayTracing.cpp kPatternSkinFade)
#endif
#if defined(SUN_DEBUG)
	// (53z) The diagnostics' mode (DebugTools.hlsli table header).
	const uint dbgMode = DbgTableMode();
	const bool dbgSunPixel = (dbgMode & 0xFu) == kDbgViewBlockers && ((dbgMode >> 4u) & 0xFu) == kDbgLightSun;
	{
		const uint dbgPx = DbgTable.Load(kDbgWordPixel * 4u);
		g_dbgProbePx = (dbgMode & 0x100u) != 0u && uint(p.x) == (dbgPx & 0xFFFFu) && uint(p.y) == (dbgPx >> 16u);
	}
	g_dbgCandBase = kProbeSun + kProbeSunCandBase;
	g_dbgCandStride = 0u;
	g_dbgCandMax = kProbeSunCandMax;
	uint2 dbgRec = uint2(0x80000000u, 0u);
	uint2 dbgRecv = uint2(0u, 0u);  // (U1-2) Characters: Receiver Match
#if defined(RT_POLICY_RECORD3)
	uint dbgRec3 = 0u, dbgRec4 = 0u;
#endif
#endif
#if defined(RT_CHARACTERS)
	g_sunRecv = BodyRecvUnknown();
	g_sunRecv.code = 0u;
	// (53al) Hair Shadow Density (the density in World.w) / Own Clothing Cut-outs: Average Coverage; their random numbers' pixel seed.
	// (53ax) World.w = the density x 255 (bits 0 - 7) + Own Clothing Cut-outs: Shadow Strength x 255 (bits 8 - 15). The sun keeps the coin
	// flip (g_visTransmit stays false): SIGMA_SHADOW takes a 0 / 1 penumbra input (NRD's SIGMA_SHADOW_TRANSLUCENCY would be a new instance).
	const uint worldW = uint(max(C.World.w, 0.0) + 0.5);
	[branch] if ((flags & kFlagSunHairDensity) != 0u)
	{
		g_visHairDensity = float(worldW & 0xFFu) * (1.0 / 255.0);
	}
	g_visClothCov = (flags & kFlagSunClothCov) != 0u;
	g_visClothStrength = float((worldW >> 8u) & 0xFFu) * (1.0 / 255.0);
	[branch] if ((flags & (kFlagSunHairDensity | kFlagSunClothCov)) != 0u || g_visAz != 0u)  // (53az) its stochastic resolve too
	{
		VisSetPixelSeed(uint2(p), frame);
	}
#if defined(RT_ALPHA)
	g_visLayersOn = (flags & kFlagSunLayers) != 0u;  // (R3 / R4) off on the SIGMA route: the moded records keep the old rules there
	VisSetLayerSeed(uint2(p), frame);
#endif
#endif
#if defined(SUN_DEBUG)
#endif

	[branch] if (valid)
	{
		// Normal from depth: per axis the neighbour with the smaller depth step (avoids edges).
		const int2 maxP = int2(C.RenderSize.xy) - 1;
		const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
		const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
		const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
		const float3 Pl = PositionAt(pl, dl), Pr = PositionAt(pr, dr), Pu = PositionAt(pu, du), Pd = PositionAt(pd, dd);
#if RO_NEW_PATH
		dist = length(P);
		V = dist > 0.0 ? -P / dist : float3(0, 0, 1);
		N = RtDepthNormal(P, depth, dl, dr, du, dd, Pl, Pr, Pu, Pd, V, kRtNormalFlip);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule production variants: the former lines (spec-r1-r2 A13), deleted with the old arm
		const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - Pl : Pr - P;
		const float3 dy = abs(du - depth) < abs(dd - depth) ? P - Pu : Pd - P;
		N = cross(dy, dx);
		const float nLen = length(N);
		dist = length(P);
		V = dist > 0.0 ? -P / dist : float3(0, 0, 1);
		N = nLen > 1e-12 ? N / nLen : V;
		if (dot(N, V) < 0.0)
			N = -N;
#endif
		Nd = N;
		// (45j, kFlagStableNormal) A pixel whose neighbours on one axis BOTH jump in distance (a thin
		// leaf, a blade, the silhouette of a branch) has no usable depth normal: the one picked flips
		// with the jitter from frame to frame. The view direction is used there instead.
		if (flags & kFlagStableNormal) {
			const float tol = HR_Tolerance(dist, 0.0, kHRNear);  // (stage C) the one test
			const bool edgeX = HR_Reject(length(Pl) - dist, tol, kHRNear) && HR_Reject(length(Pr) - dist, tol, kHRNear);
			const bool edgeY = HR_Reject(length(Pu) - dist, tol, kHRNear) && HR_Reject(length(Pd) - dist, tol, kHRNear);
			if (edgeX || edgeY)
				N = V;
		}

		g_roDepthErr = RayOriginDepthError(dist, length(PositionAt(p, 0.0)));
		g_roTracedErr = RayOriginTracedError(dist);
#if defined(RT_CHARACTERS) && RO_SURFACE_HIT
		g_surfPixel = SURFACE_PIXEL_AT(p, depth);  // (U1-2) the pixel as the receiving surface's entry sees it, the same in every pass
#endif
#if defined(SUN_DEBUG) && defined(RT_CHARACTERS) && RO_SURFACE_HIT
		// (U1-2) Characters: Receiver Match: this pixel's record of the receiving surface's entry (DebugTools.hlsli kDbgViewReceiver), asked exactly as
		// the trace below asks it (the same mask, footprint and marks) but searched wider, and beside it the former receiver probe's answer (the
		// character table's switch-off row with the table's own tolerance: what this pixel's receiver was before the entry), with the sun's and
		// with the lamps' former footprint: the replay tells every changed pixel by them.
		[branch] if ((dbgMode & 0xFu) == kDbgViewReceiver)
		{
			const bool inBounds = RayOriginInBounds(P, C.Spheres[0]) || RayOriginInBounds(P, C.Spheres[1]);
			const uint marks = (g_visAy & kRulesMarks) != 0u ? (asuint(dm) & 3u) : 0u;
			const uint recvMask = ((flags & kFlagFirstPerson) != 0u && (g_visAy & kRulesCharTable) != 0u) ? kNpcMask : kAllCharacters;
			dbgRecv.x = kPartUnknown | (kSurfNone << 4u) | (marks << 7u);
			dbgRecv.y = asuint(1.0e30);
			[branch] if (inBounds)
			{
				SurfaceProbeNotes notes;
				uint recvRays = 0u;
				const SurfaceHit h = SurfaceHitAt(g_surfPixel, (flags & kFlagFirstPerson) != 0u && (g_visAy & kRulesCharTable) != 0u, (g_visAy & kRulesMarks) != 0u, kDbgRecvSearch, notes,
					recvRays);
				const bool met = notes.nearAny < 1.0e29;
				const bool has = h.reason == kSurfValid || h.reason == kSurfAmbiguous;
				uint clsFlags;
				const uint cls = has ? DbgClassOf(h.inst, h.geom, clsFlags) : (met ? DbgClassOf(notes.nearInst, notes.nearGeom, clsFlags) : kPartUnknown);
				const uint why = (h.reason == kSurfNone || h.reason == kSurfMissed) && met ? 5u : h.reason;
				const float tol = RayOriginSurfaceTolerance(g_surfPixel.depthErr, RayOriginProjectionError(g_surfPixel.dist, abs(dot(g_surfPixel.Nd, g_surfPixel.V))), g_surfPixel.tracedErr, 0.0);
				const BodyRecv oldSun = ReceiverAtTableOff(P, V, Nd, dist, recvMask, dist * C.RenderSize.w * 1.2, marks != 0u, recvRays);
				const BodyRecv oldLamp = ReceiverAtTableOff(P, V, Nd, dist, recvMask, dist * 2.0 * C.RenderSize.w, marks != 0u, recvRays);
				const bool sameSun = has && oldSun.smooth != 0u && oldSun.smooth != kRecvMissed && oldSun.inst == h.inst && oldSun.geom == h.geom && oldSun.prim == h.prim;
				const bool sameLamp = has && oldLamp.smooth != 0u && oldLamp.smooth != kRecvMissed && oldLamp.inst == h.inst && oldLamp.geom == h.geom && oldLamp.prim == h.prim;
				dbgRecv.x = (cls & 0xFu) | (why << 4u) | (marks << 7u) | (1u << 9u) | ((h.flags & kSurfNormalProbe) != 0u ? 1u << 10u : 0u) |
				            ((h.flags & kSurfRecord) != 0u ? 1u << 11u : 0u) | ((h.flags & kSurfAssumed) != 0u ? 1u << 12u : 0u) | (h.deform > 0.0 ? 1u << 13u : 0u) |
				            (met ? 1u << 14u : 0u) | (min(notes.accepted, 3u) << 15u) | (min(oldSun.smooth, 7u) << 17u) | (sameSun ? 1u << 20u : 0u) |
				            (min(oldLamp.smooth, 7u) << 21u) | (sameLamp ? 1u << 24u : 0u) | (has && h.material != 0u ? 1u << 25u : 0u) |
				            (min(uint(tol * 256.0 + 0.5), 63u) << 26u);
				dbgRecv.y = asuint(has ? h.offset : notes.nearAny);
			}
		}
#endif
#if defined(RT_CHARACTERS)
		// (R1) The receiver of the new rules (the old rules' probes below are skipped). (R2) In first person the hidden third-person body is never
		// a receiver; an actor pixel (last frame's raster mark) that is no other actor's is the view model, which that body does not shadow.
		newRules = (g_visAy & kRulesRayStart) != 0u;
		charTable = (g_visAy & kRulesCharTable) != 0u;
		const bool firstPerson = (flags & kFlagFirstPerson) != 0u;
		nearCut = firstPerson && !charTable && dist < kRoFirstPersonNear;
		[branch] if (newRules && !nearCut)
		{
			const float3 d0 = P - C.Spheres[0].xyz, d1 = P - C.Spheres[1].xyz;
			const float r0 = C.Spheres[0].w + kSunBodyMargin, r1 = C.Spheres[1].w + kSunBodyMargin;
			[branch] if ((C.Spheres[0].w > 0.0 && dot(d0, d0) <= r0 * r0) || (C.Spheres[1].w > 0.0 && dot(d1, d1) <= r1 * r1))
			{
				uint recvRays = 0u;
				g_sunRecv = ReceiverAt(P, V, Nd, dist, firstPerson && charTable ? kNpcMask : kAllCharacters, dist * C.RenderSize.w * 1.2,
					(g_visAy & kRulesMarks) != 0u && (asuint(dm) & 3u) != 0u, recvRays);
				VisSetPixelSeed(uint2(p), frame);
#	if defined(VIS_SKIN_MAP)
				// (54p item 5) Skin Facing From the Normal Map: does the rule run at this pixel (skin mark bit 0, the receiver, its shading normal)?
#		if RO_SURFACE_HIT
				// (U3-1) Only in the switch-off arm of New Rules: Character Table (contract E2); the segment's arm reads no normal map.
				[branch] if ((g_roFix & kRoFixSkinMap) != 0u && !charTable)
#		else
				[branch] if ((g_roFix & kRoFixSkinMap) != 0u)
#		endif
				{
					SkinMapBegin(g_sunRecv, (g_visAy & kRulesMarks) != 0u && (asuint(dm) & 1u) != 0u, VisShadeNormalDecode(asuint(ShadeNormal[p])));
				}
#	endif
			}
			// The view model sits in the camera: inside the player's own bounds.
#	if RO_SURFACE_HIT
			// (U1-2) "Missed" is the entry's verdict alone (kSurfMissed: a marked pixel with no traced surface within the tolerance), not any other
			// reason for an invalid record. (U1-3) The view model keeps its own handling (R2): a world pixel, traced against the other actors only;
			// every other pixel without an answer is traced not at all (NO ANSWER, below).
			viewModel = firstPerson && charTable && g_sunRecv.smooth == kRoRecvNoAnswer && g_surfHit.reason == kSurfMissed && CharSphereContains(P, C.Spheres[0]) &&
			            dist < kRoFirstPersonNear;
			if (viewModel)
				g_sunRecv.smooth = kRoRecvWorld;
			// (U2-3) The segment's arm (the character table on): the receiving surface for the ray segment, and NO ANSWER is its valid bit (the
			// segment makes no ray from it: RayOriginTable.hlsli RaySegmentOf). Table off: never no answer (contract E2).
			[branch] if (charTable)
			{
				g_sunSurf = RecvSurface(g_sunRecv, P, N, g_roDepthErr);
				g_roSegLifted = g_sunRecv.smooth == 1u && any(g_sunRecv.origin != g_surfHit.position);  // (U2-3) a lifted start (the counters' split)
				g_roSegNg = g_sunSurf.ng;
				g_roSegArm = true;
				noAnswer = !RaySurfaceValid(g_sunSurf);
				ReferenceNormalStore(p, g_sunRecv);  // (U3-3) the reference normal for Lighting's terminator term (Visibility.hlsli; null view unless the sun writes it)
			}
#	else
			viewModel = firstPerson && charTable && g_sunRecv.smooth == kRecvMissed && CharSphereContains(P, C.Spheres[0]) && dist < kRoFirstPersonNear;
#	endif
		}
#endif
#if defined(RT_CHARACTERS)
		// (53ac) Sun: Own Body From the Smooth Surface: the receiving character at this pixel (only inside a character's bounds; the probe hit must lie
		// at the pixel itself, 53v item 6) and its smooth start. Elsewhere code 0: every ray exactly as 53aa.
		[branch] if (!newRules && (flags & kFlagSunOwnBody) != 0u && !((flags & kFlagFirstPerson) && dist < kRoFirstPersonNear))
		{
			const float3 d0 = P - C.Spheres[0].xyz, d1 = P - C.Spheres[1].xyz;
			const float r0 = C.Spheres[0].w + kSunBodyMargin, r1 = C.Spheres[1].w + kSunBodyMargin;
			[branch] if ((C.Spheres[0].w > 0.0 && dot(d0, d0) <= r0 * r0) || (C.Spheres[1].w > 0.0 && dot(d1, d1) <= r1 * r1))
			{
				// Skin pixels only (DepthMask's skin mark, made whenever kFlagSunOwnBody is set): a hair / cut-out pixel over the scalp keeps 53aa
				// (the probe would find the scalp beneath it and hand it the scalp's smooth start and own-body skip).
				// (53ay) kVisAyThisFrame: a pixel the mark missed is a receiver where this frame's probe finds an opaque character surface at the pixel
				// itself and no drawn cut-out lies there (TracePointLightsCS: the same rule).
				g_sunThisFrame = false;
				[branch] if ((asuint(dm) & 1u) == 0u && (g_visAy & kVisAyThisFrame) != 0u)
				{
					uint ayRays = 0u;
					const BodyRecv probed = BodyKeyAt(P, V, Nd, dist, false, true, true, ayRays);
					[branch] if (BodyRecvOpaque(probed) && probed.behind <= kVisRecvOnCard && !VisCardAtPixel(P, V, max(0.25, 0.002 * dist), dist * C.RenderSize.w * 1.2))
					{
						g_sunRecv = probed;
						g_sunThisFrame = true;
						[branch] if ((flags & kFlagSunHairStoch) != 0u)
						{
							VisSetPixelSeed(uint2(p), frame);
						}
					}
				}
				[branch] if ((asuint(dm) & 1u) != 0u)
				{
					uint probeRays = 0u;
					g_sunRecv = BodyKeyAt(P, V, Nd, dist, false, true, true, probeRays);
					[branch] if ((flags & kFlagSunHairStoch) != 0u)
					{
						VisSetPixelSeed(uint2(p), frame);  // (53af) C.: the own-hair random numbers' pixel seed
					}
				}
			}
		}
		// (53ao) Other Actors: No Character TMin: the character this pixel belongs to -- the skin probe above (a skin-marked pixel it missed keeps
		// the old rule), else a probe that also accepts alpha-tested keys within the on-body tolerance (as the point lights' hair / clothing probe);
		// none found, or outside every character's bounds (each traced character lies inside its sphere): a world surface (0).
		[branch] if (!newRules && (flags & kFlagSunOtherTMin0) != 0u && !((flags & kFlagFirstPerson) && dist < kRoFirstPersonNear))
		{
			const float3 d0 = P - C.Spheres[0].xyz, d1 = P - C.Spheres[1].xyz;
			const float r0 = C.Spheres[0].w + kSunBodyMargin, r1 = C.Spheres[1].w + kSunBodyMargin;
			const bool inBounds = (C.Spheres[0].w > 0.0 && dot(d0, d0) <= r0 * r0) || (C.Spheres[1].w > 0.0 && dot(d1, d1) <= r1 * r1);
			const bool skinProbed = inBounds && (flags & kFlagSunOwnBody) != 0u && ((asuint(dm) & 1u) != 0u || g_sunThisFrame);  // (53ay) or found this frame
			uint code = 0u;
			[branch] if (skinProbed)
			{
				code = g_sunRecv.code;
			}
			else if (inBounds)
			{
				uint keyRays = 0u;
				code = BodyKeyAt(P, V, Nd, dist, true, true, false, keyRays).code;
			}
			g_sunTMinKey = code != 0u ? (code & 0xFFFFFFu) : (skinProbed ? kSunTMinAll : 0u);
			g_sunP = P;
			g_sunNearOrigin = RayOriginAlong(P, N, kVisNearEps);  // (A2) RayOriginTable.hlsli
		}
#	if defined(SUN_DEBUG)
		g_dbgRecvKey = BodyRecvOpaque(g_sunRecv) ? (g_sunRecv.code & 0xFFFFFFu) : 0u;
#	endif
#endif
		const float bias = RayOriginOldBias(C.Bias.x, C.Bias.y, dist);  // (A2) RayOriginTable.hlsli
		L = normalize(C.ToSun.xyz);
		// (45j, kFlagAlphaFootprint) The cut-out mip depends on the hit distance only, not on how far
		// the receiving pixel is from the camera.
		footprint0 = (flags & kFlagAlphaFootprint) ? 0.5 : dist * C.RenderSize.w * 1.2;
#if defined(RT_CHARACTERS)
		g_visPixelFootprint = dist * C.RenderSize.w * 1.2;  // (53al) VisClothBlocks: the pixel's own footprint (whatever kFlagAlphaFootprint says)
#endif

		// (45e) Coverage = a primary ray along this pixel's view ray, compared with the game's depth.
		// The segment starts `reach` in front of the visible surface (so first-person arms and the
		// player, which are not in the scene, never block it) and ends `reach` behind it.
		//   .y class: 0 nothing hit, 0.25 the ray tracer's first surface lies BEHIND the visible one
		//             (the visible surface is not in the scene), 0.5 it lies IN FRONT of the visible one
		//             (geometry the game does not draw there: misplaced or hidden), 1 match.
		//   .z signed distance (ray tracer - game) mapped to [0, 1]: 0.5 + d / 512, 0.5 = match.
		// The match tolerance grows at grazing angles: a surface seen edge-on moves a long way along
		// the view ray for a tiny offset across it.
		if (flags & kFlagCoverage) {
			const float cosTheta = max(abs(dot(N, V)), 0.05);
			const float reach = min(dist * 0.5, max(64.0, RayOriginSunProbeLength(C.Bias.z) * 16.0));
			const float tolerance = min((bias * 2.0 + 2.0) / cosTheta, reach * 0.75);
			float tHit;
#if defined(RT_ALPHA)
			// (45h) A match on an alpha-tested (cut-out traced) surface is its own class: 0.8.
			bool alphaHit;
			if (ClosestHit(RayOriginAlong(P, V, reach), -V, reach * 2.0, dist * C.RenderSize.w * 1.2, 0xFF, tHit, alphaHit)) {
				const float d = reach - tHit;  // > 0: the ray tracer's surface is behind the visible one
				coverage = abs(d) <= tolerance ? (alphaHit ? 0.8 : 1.0) : (d > 0.0 ? 0.25 : 0.5);
#else
			if (ClosestHit(RayOriginAlong(P, V, reach), -V, reach * 2.0, 0xFF, tHit)) {
				const float d = reach - tHit;  // > 0: the ray tracer's surface is behind the visible one
				coverage = abs(d) <= tolerance ? 1.0 : (d > 0.0 ? 0.25 : 0.5);
#endif
				hitDelta = saturate(0.5 - d / 512.0);
			} else {
				hitDelta = 0.0;  // with coverage 0: nothing within reach
			}
#if defined(RT_CHARACTERS)
			// (45i) A match on a ray-traced character is its own class: 0.65.
			float tCharacter;
			if (CharacterClosestHit(RayOriginAlong(P, V, reach), -V, reach * 2.0, tCharacter) && abs(reach - tCharacter) <= tolerance)
				coverage = 0.65;
			// (53p, kFlagCharDebug) Characters: RT vs Screen. .y: 1 the RT character surface matches the visible one, 0.6 the RT character lies
			// IN FRONT of the visible surface (a stale pose, a misplaced limb), 0.4 BEHIND it where the visible surface matches nothing
			// ray-traced (an armour plate, a cloak not in the RT scene), 0.2 inside a character's bounds with nothing ray-traced there, 0 other.
			[branch] if (flags & kFlagCharDebug)
			{
				const bool sceneMatch = coverage >= 0.79;  // 0.8 / 1: a scene surface matches (0.65 = a character, decided below)
				float tChar;
				if (CharacterClosestHit(RayOriginAlong(P, V, reach), -V, reach * 2.0, tChar)) {
					const float dc = reach - tChar;
					coverage = abs(dc) <= tolerance ? 1.0 : (dc < 0.0 ? 0.6 : (sceneMatch ? 0.0 : 0.4));
				} else {
					const bool inBounds = CharSphereContains(P, C.Spheres[0]) || CharSphereContains(P, C.Spheres[1]);
					coverage = (inBounds && !sceneMatch) ? 0.2 : 0.0;
				}
			}
#endif
		}

		// (45l) Distance fall-off: the extra rays fade out between the fall-off start and end, beyond
		// the end one base ray and the far pattern.
		uint baseRays = max(uint(C.Params.x), 1u);
		uint pattern = patternBits & 3u;
		if (flags & kFlagFalloff) {
			const float fall = saturate((dist - C.Extra.y) / max(C.Extra.z - C.Extra.y, 1.0));
			extraRaysPx = uint(floor(float(extraRaysPx) * (1.0 - fall) + 0.5));
			if (fall >= 1.0) {
				baseRays = 1u;
				pattern = max(pattern, (patternBits >> 2) & 3u);
			}
		}
		const bool active = PatternActive(p, frame, pattern);

		// (45k) Screen Space Shadows "non-RT casters only": is this surface a traced caster?
		// (45l) Pixels not traced this frame take it from their neighbours (the dilation below).
		if ((flags & kFlagRtSurface) && active) {
			bool opaqueN;
			rtSurface = SurfaceProbe(P, V, N, dist, opaqueN);
			// (47q, kFlagProbeShare) The probe as the point pass makes it (its normal is the depth normal): the same result unless the
			// stable-normal override changed N here (depth edges), then probed again with Nd.
			[branch] if (flags & kFlagProbeShare)
			{
				bool rawOpaque = opaqueN;
				bool raw = rtSurface;
				[branch] if (any(N != Nd))
					raw = SurfaceProbe(P, V, Nd, dist, rawOpaque);
				// (47r, kFlagProbeShareOpaque) For the point pass's non-alpha variant (its probe culls the cut-out instances): shared only
				// where it means the same there -- no hit, or a hit on a forced-opaque instance; a hit on a cut-out instance is left unshared
				// (the point pass probes that pixel itself). Exact.
				if (!(flags & kFlagProbeShareOpaque) || !raw || rawOpaque)
					outFlags |= kOutProbed | (raw ? kOutRtSurfaceRaw : 0u);
			}
		}

		skipped = ((flags & kFlagSkipShadowed) && dm < 0.0) || (flags & kFlagSunOff) != 0u;  // (53p) kFlagSunOff: the probe only
#if defined(RT_CHARACTERS) && RO_SURFACE_HIT
		// (U1-3) A pixel without an answer is no sample: neither traced nor filled by the pattern (its neighbours' answers are not its own); it is
		// filled below from its surface or falls back. Skipped (the engine's mask is 0 there): that answer stands, as for every pixel.
		noAnswer = noAnswer && !skipped;
		filled = !skipped && !active && !noAnswer;
		[branch] if (!skipped && active && !noAnswer)
#else
		filled = !skipped && !active;
		[branch] if (!skipped && active)
#endif
		{
			traced = true;
			origin = SunOrigin(P, N, bias, L);  // (53ay) the smooth start on a character receiver
#if defined(RT_POLICY_SCENE_OFFSET)
			g_sunSceneShift = (g_visBb & kVisBbSceneRef) != 0u ? SunOrigin(P, N, kRoSceneRefPerUnit * dist, L) - origin : float3(0.0, 0.0, 0.0);
#endif
			// Cone around the light direction (sun disc softness), jittered per pixel (and per frame, or
			// per world position with kFlagWorldNoise).
			const float3 helper = abs(L.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
			T = normalize(cross(helper, L));
			B = cross(L, T);
			if (flags & kFlagWorldNoise) {
				const float2 n = WorldNoise(P, dist);
				n0 = n.x;
				n1 = n.y;
			} else if (r2) {
				// (45k) Animated: interleaved gradient noise per pixel and frame for each dimension, from
				// two decorrelated pixel patterns (transposed and offset).
				n0 = InterleavedGradientNoise(float2(p), frame);
				n1 = InterleavedGradientNoise(float2(p.yx) + float2(29.0, 61.0), frame * 7u + 3u);
			} else {
				n0 = InterleavedGradientNoise(float2(p), frame);
				n1 = InterleavedGradientNoise(float2(p.yx) + 17.0, frame + 7u);
			}
#if defined(RT_CHARACTERS)
			const bool firstPersonCut = newRules ? nearCut : ((flags & kFlagFirstPerson) && dist < kRoFirstPersonNear);
			RL_UNANSWERED_ADD(1u, firstPersonCut ? 1u : 0u);  // (S3.1a) N12
			if (!firstPersonCut) {
				charMask = kAllCharacters;
				// (45l) Only where the sun ray passes a character at all.
				if (flags & kFlagCharCull)
					charMask = (SphereOnRay(origin, L, C.Spheres[0]) ? kCharacterMask : 0u) | (SphereOnRay(origin, L, C.Spheres[1]) ? kNpcMask : 0u);
				charMask &= viewModel ? kNpcMask : kAllCharacters;  // (R2)
			}
#endif
			[loop] for (uint i = 0; i < baseRays; ++i)
			{
				float tHit;
#if defined(SUN_DEBUG)
				DbgPixelReset();
				g_dbgPix = dbgSunPixel && i == 0u;
				g_dbgLight = (g_dbgProbePx && i < kProbeSunRays) ? i : 0xFFFFFFFFu;
#endif
				const bool blocked = LightVisibilityB(kLvSunPrepass)(origin, SunRay(L, T, B, n0, n1, i, r2), footprint0, charMask, closestFirst && i == 0u, outFlags, tHit);
#if defined(SUN_DEBUG)
				DbgSunRay(i, SunRay(L, T, B, n0, n1, i, r2), blocked, tHit, closestFirst && i == 0u, charMask);
				if (g_dbgPix)
					dbgRec = DbgPixelRecord(blocked ? 2u : 1u, 0u, blocked ? 1.0 : 0.0);
#if defined(RT_POLICY_RECORD3)
				dbgRec3 = g_dbgRuleMask;
				dbgRec4 = g_dbgRelClassMask;
#endif
#if defined(RT_POLICY_RECORD3)
					dbgRec3 = g_dbgRuleMask;
					dbgRec4 = g_dbgRelClassMask;
#endif
				g_dbgPix = false;
				g_dbgLight = 0xFFFFFFFFu;
#endif
				if (blocked) {
					hits += 1u;
					// The first ray's blocker is the nearest one (closest hit): it alone sets the distance.
					if (i == 0u && closestFirst)
						tBlocker = tHit;
					tSumAny += tHit;
					tCountAny += 1u;
				}
			}
			rays = baseRays;
#if RO_RAY_SEGMENT
			SUN_SEG_VOIDS_OFF(rays)  // (U2-3) the rays without a valid segment are no samples
#endif
		}
	}

	// (45k) Group exchange: classes for the adaptive rays, traced surfaces for the mask dilation.
	uint cls = kClassNone;
	if (traced)
		cls = (hits == 0u && g_sunPartial == 0.0) ? kClassLit : (hits == rays ? kClassShadow : kClassMixed);  // (R3 / R4) light through cut-outs: mixed
#if RO_RAY_SEGMENT
	if (traced && rays == 0u)
		cls = kClassNone;  // (U2-3) no valid sample: no class for its neighbours
#endif
	gsClass[gi] = cls | (rtSurface ? kClassRtSurface : 0u);
	gsDist[gi] = dist;
	GroupMemoryBarrierWithGroupSync();

	[branch] if (traced && (flags & kFlagAdaptive) && extraRaysPx > 0u)
	{
		// Extra rays only where the first rays disagree or a traced neighbour (in this group) differs:
		// shadow edges and penumbrae. Deep shadow and open light keep their first rays.
		bool edge = cls == kClassMixed;
		[unroll] for (int oy = -1; oy <= 1; ++oy)
		{
			[unroll] for (int ox = -1; ox <= 1; ++ox)
			{
				const int2 g = int2(gtid.xy) + int2(ox, oy);
				if (all(g >= 0) && all(g < 8)) {
					const uint c = gsClass[g.y * 8 + g.x] & 3u;
					edge = edge || (c != kClassNone && c != cls);
				}
			}
		}
		[branch] if (edge)
		{
			// (45l) Other actors at reduced quality: the extra rays test the player only.
			const uint extraMask = (patternBits & kPatternNpcReduced) ? (charMask & 0x02u) : charMask;
			// (45l, kFlagBlockerEdges) The first extra ray finds the nearest blocker: the penumbra width
			// is only needed at edges, so the closest-hit traversal runs only here.
			const bool closestExtra = blockerDist && (flags & kFlagBlockerEdges) != 0u;
			float tClosest = 0.0;
			[loop] for (uint e = 0; e < extraRaysPx; ++e)
			{
				float tHit;
#if defined(SUN_DEBUG)
				g_dbgLight = (g_dbgProbePx && rays + e < kProbeSunRays) ? rays + e : 0xFFFFFFFFu;
#endif
				const bool blocked = LightVisibilityB(kLvSunPrepass)(origin, SunRay(L, T, B, n0, n1, rays + e, r2), footprint0, extraMask, closestExtra && e == 0u, outFlags, tHit);
#if defined(SUN_DEBUG)
				DbgSunRay(rays + e, SunRay(L, T, B, n0, n1, rays + e, r2), blocked, tHit, closestExtra && e == 0u, extraMask);
				g_dbgLight = 0xFFFFFFFFu;
#endif
				if (blocked) {
					hits += 1u;
					tSumAny += tHit;
					tCountAny += 1u;
					if (closestExtra && e == 0u)
						tClosest = tHit;
				}
			}
			rays += extraRaysPx;
#if RO_RAY_SEGMENT
			SUN_SEG_VOIDS_OFF(rays)
#endif
			outFlags |= kOutExtraRays;
			if (tClosest > 0.0)
				tBlocker = tClosest;
		}
	}
	// No closest-hit blocker distance: the average of the any-hit distances.
	if (tBlocker <= 0.0 && tCountAny > 0u)
		tBlocker = tSumAny / float(tCountAny);

	// (45l) Second exchange: this frame's traced results, for the pixels the pattern left out.
	gsVis[gi] = traced ? 1.0 - (float(hits) + g_sunPartial) / float(max(rays, 1u)) : -1.0;  // (R3 / R4) + the cut-outs' share
#if RO_RAY_SEGMENT
	if (traced && rays == 0u)
		gsVis[gi] = -1.0;  // (U2-3) no valid sample: never a donor
#endif
	gsT[gi] = tBlocker;
#if defined(RT_CHARACTERS) && RO_SURFACE_HIT
	// (U1-3) This pixel as a donor: its receiving surface (the entry's record: a valid character surface, else a world surface) and its marks.
	gsNa[gi] = uint3(NaIdentity(g_surfHit.valid, g_surfHit.surface, g_surfHit.geom), NaMarks(dm, (g_visAy & kRulesMarks) != 0u));
#endif
	GroupMemoryBarrierWithGroupSync();
	[branch] if (filled)
	{
		// Distance-weighted average of the traced pixels around it in the group (3x3, then 5x5).
		float sum = 0.0, weights = 0.0, tSum = 0.0, tWeights = 0.0;
		const float tol = HR_Tolerance(dist, 0.0, kHRRtFill);  // (stage C) the one test
		for (int ring = 1; ring <= 2; ++ring)
		{
			if (weights > 0.0)
				break;
			for (int oy = -ring; oy <= ring; ++oy) {
				for (int ox = -ring; ox <= ring; ++ox) {
					const int2 g = int2(gtid.xy) + int2(ox, oy);
					if (any(g < 0) || any(g >= 8))
						continue;
					const uint k = g.y * 8 + g.x;
					const float v = gsVis[k];
					if (v < 0.0)
						continue;
					const float w = HR_EdgeWeight(gsDist[k] - dist, tol) / float(abs(ox) + abs(oy));
					sum += v * w;
					weights += w;
					if (gsT[k] > 0.0) {
						tSum += gsT[k] * w;
						tWeights += w;
					}
				}
			}
		}
		[branch] if (weights > 1e-3)
		{
			hits = 0u;
			rays = 1u;
			g_sunPartial = 0.0;
			tBlocker = tWeights > 0.0 ? tSum / tWeights : 0.0;
		}
		else
		{
			// No traced neighbour at a similar distance (thin geometry, group corner): trace it after all.
			filled = false;
			traced = true;
			origin = SunOrigin(P, N, RayOriginOldBias(C.Bias.x, C.Bias.y, dist), L);  // (53ay)
#if defined(RT_POLICY_SCENE_OFFSET)
			g_sunSceneShift = (g_visBb & kVisBbSceneRef) != 0u ? SunOrigin(P, N, kRoSceneRefPerUnit * dist, L) - origin : float3(0.0, 0.0, 0.0);
#endif
			const float3 helper = abs(L.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
			T = normalize(cross(helper, L));
			B = cross(L, T);
			n0 = InterleavedGradientNoise(float2(p), frame);
			n1 = InterleavedGradientNoise(float2(p.yx) + float2(29.0, 61.0), frame * 7u + 3u);
#if defined(RT_CHARACTERS)
			const bool firstPersonCut = newRules ? nearCut : ((flags & kFlagFirstPerson) && dist < kRoFirstPersonNear);
			RL_UNANSWERED_ADD(1u, firstPersonCut ? 1u : 0u);  // (S3.1a) N12 (fill)
			if (!firstPersonCut)
				charMask = viewModel ? kNpcMask : kAllCharacters;
#endif
			float tHit;
#if defined(SUN_DEBUG)
			DbgPixelReset();
			g_dbgPix = dbgSunPixel;
			g_dbgLight = g_dbgProbePx ? 0u : 0xFFFFFFFFu;
#endif
			const bool blocked = LightVisibilityB(kLvSunPrepass)(origin, SunRay(L, T, B, n0, n1, 0u, r2), footprint0, charMask, false, outFlags, tHit);
#if defined(SUN_DEBUG)
			DbgSunRay(0u, SunRay(L, T, B, n0, n1, 0u, r2), blocked, tHit, false, charMask);
			if (g_dbgPix)
				dbgRec = DbgPixelRecord(blocked ? 2u : 1u, 0u, blocked ? 1.0 : 0.0);
			g_dbgPix = false;
			g_dbgLight = 0xFFFFFFFFu;
#endif
			g_sunPartial = blocked ? 0.0 : g_sunPartial;
			hits = blocked ? 1u : 0u;
			rays = 1u;
#if RO_RAY_SEGMENT
			SUN_SEG_VOIDS_OFF(rays)
#endif
			tBlocker = blocked ? tHit : 0.0;
		}
		if (filled)
			filledVis = sum / weights;
	}
#if defined(RT_CHARACTERS) && RO_SURFACE_HIT
	// (U1-3) NO ANSWER: a missing sample, filled from this frame's traced pixels of the group on the same surface (NoAnswerFill.hlsli: the same
	// marks, depth continuity by the group fill's own row kHRRtFill, and only the NEAREST donor's receiving surface), ring by ring outwards: the
	// first ring holding a donor gives the distance-weighted average of its donors of that surface (the pattern fill's weights). A filled value is
	// never a donor (gsVis holds traced pixels only). No donor in the group: the engine's mask (kNaFallback).
	[branch] if (noAnswer)
	{
		const uint marks = gsNa[gi].z;
		const float tol = HR_Tolerance(dist, 0.0, kHRRtFill);
		float sum = 0.0, weights = 0.0, tSum = 0.0, tWeights = 0.0;
		[loop] for (int ring = 1; ring <= kNaFillRings; ++ring)
		{
			int nearest = 1000;
			uint2 identity = 0u;
			[loop] for (int oy = -ring; oy <= ring; ++oy) {
				[loop] for (int ox = -ring; ox <= ring; ++ox) {
					const int2 g = int2(gtid.xy) + int2(ox, oy);
					if (max(abs(ox), abs(oy)) != ring || any(g < 0) || any(g >= 8))
						continue;
					const uint k = g.y * 8 + g.x;
					if (gsVis[k] < 0.0 || !NaSameSurface(marks, gsNa[k].z, dist, gsDist[k], kHRRtFill))
						continue;
					if (abs(ox) + abs(oy) < nearest) {
						nearest = abs(ox) + abs(oy);
						identity = gsNa[k].xy;
					}
				}
			}
			if (nearest == 1000)
				continue;
			[loop] for (int qy = -ring; qy <= ring; ++qy) {
				[loop] for (int qx = -ring; qx <= ring; ++qx) {
					const int2 g = int2(gtid.xy) + int2(qx, qy);
					if (max(abs(qx), abs(qy)) != ring || any(g < 0) || any(g >= 8))
						continue;
					const uint k = g.y * 8 + g.x;
					if (gsVis[k] < 0.0 || !NaSameSurface(marks, gsNa[k].z, dist, gsDist[k], kHRRtFill) || !NaSameIdentity(gsNa[k].xy, identity))
						continue;
					const float w = HR_EdgeWeight(gsDist[k] - dist, tol) / float(abs(qx) + abs(qy));
					sum += gsVis[k] * w;
					weights += w;
					if (gsT[k] > 0.0) {
						tSum += gsT[k] * w;
						tWeights += w;
					}
				}
			}
			break;
		}
		naState = weights > 0.0 ? kNaFilled : kNaFallback;
		naVis = weights > 0.0 ? sum / weights : 1.0;
		naT = tWeights > 0.0 ? tSum / tWeights : 0.0;
	}
	{
		const uint naCount = WaveActiveCountBits(noAnswer);
		const uint naFilledCount = WaveActiveCountBits(naState == kNaFilled);
		if (WaveIsFirstLane() && naCount > 0u) {
			uint previousNa;
			SunCounter.InterlockedAdd(0u, naCount, previousNa);
			SunCounter.InterlockedAdd(4u, naFilledCount, previousNa);
			SunCounter.InterlockedAdd(8u, naCount - naFilledCount, previousNa);
		}
	}
#endif

	// (45k) Mask dilation by one pixel inside the group: a silhouette pixel the probe missed (thin
	// posts, trims) is a traced surface when a traced neighbour lies at about the same distance.
	[branch] if ((flags & kFlagRtSurface) && valid && !rtSurface)
	{
		const float tol = HR_Tolerance(dist, 0.0, kHRRtFill);  // (stage C) the one test
		[unroll] for (int oy = -1; oy <= 1; ++oy)
		{
			[unroll] for (int ox = -1; ox <= 1; ++ox)
			{
				const int2 g = int2(gtid.xy) + int2(ox, oy);
				if (all(g >= 0) && all(g < 8)) {
					const uint k = g.y * 8 + g.x;
					rtSurface = rtSurface || ((gsClass[k] & kClassRtSurface) && HR_Accept(gsDist[k] - dist, tol, kHRRtFill));
				}
			}
		}
	}

#if RO_RAY_SEGMENT
	RO_SEG_COUNTERS_FLUSH(SunCounter, kSunSegWord);  // (U2-3) every lane's rays are traced by here
#endif
	if (!inside)
		return;
#if defined(SUN_DEBUG)
	// (53z) The per-pixel record of this frame's view, and the probe's header (what this pass decided at that pixel).
	if (dbgSunPixel) {
		if ((dbgRec.x & 0x30000u) == 0u && valid && (filled || skipped))
			dbgRec.x |= 3u << 16u;  // not traced this frame: filled from its neighbours (pattern) or left to the engine's shadow map
#if defined(RT_POLICY_RECORD3)
		DbgPixel[p] = valid ? uint4(dbgRec, dbgRec3, dbgRec4) : uint4(0x80000000u, 0u, 0u, 0u);
#else
		DbgPixel[p] = valid ? dbgRec : uint2(0x80000000u, 0u);
#endif
	}
	if ((dbgMode & 0xFu) == kDbgViewGeometry)
#if defined(RT_POLICY_RECORD3)
		DbgPixel[p] = uint4(DbgSunGeometry(p), 0u, 0u);
#else
		DbgPixel[p] = DbgSunGeometry(p);
#endif
#if defined(RT_CHARACTERS) && RO_SURFACE_HIT
	if ((dbgMode & 0xFu) == kDbgViewReceiver)
		DbgPixel[p] = valid ? dbgRecv : uint2(0u, 0u);  // (U1-2) Characters: Receiver Match
#endif
	if (g_dbgProbePx) {
		float dbgVis = !valid ? 1.0 : ((!traced && !filled) ? 0.0 : (filled ? filledVis : 1.0 - (float(hits) + g_sunPartial) / float(max(rays, 1u))));
#	if defined(RT_CHARACTERS)
		// (53ai) Own Body: Shading Offset, as the output below (word 48: the factor, 1 = not applied).
		float dbgShade = 1.0;
		[branch] if (valid && (traced || filled) && (flags & kFlagSunShadeOffset) != 0u && BodyRecvOpaque(g_sunRecv) && g_sunRecv.smooth == 1u)
		{
			dbgShade = VisShadingOffset(dot(g_sunRecv.ns, L));
		}
		dbgVis *= dbgShade;
		DbgSunStore(48u, asuint(dbgShade));
		// (54n D2) Soft Terminator on Characters (word 49: the factor, 1 = not applied), the receiver's triangle (50 - 52), the shading normal it used
		// (53 - 55, 0 = none), flags (56: bit 0 the switch reached the kernel, bit 1 a shading normal was read, bit 2 new rules, bit 3 a horizon, bits 8+ BodyRecv.smooth), the rays the horizon
		// decided without a ray (57).
		float3 dbgNsh = float3(0.0, 0.0, 0.0);
		float dbgSoft = 1.0;
		[branch] if (valid && (traced || filled))
		{
			dbgSoft = SunSoftTerm(p, L, dbgNsh);
		}
		dbgVis *= dbgSoft;
		DbgSunStore(49u, asuint(dbgSoft));
		DbgSunStore(50u, g_sunRecv.inst);
		DbgSunStore(51u, g_sunRecv.geom);
		DbgSunStore(52u, g_sunRecv.prim);
		DbgSunStore3(53u, dbgNsh);
		DbgSunStore(56u, ((g_roFix & kRoFixSoftTerm) != 0u ? 1u : 0u) | (any(dbgNsh != 0.0) ? 2u : 0u) | ((g_visAy & kRulesRayStart) != 0u ? 4u : 0u) |
			(RecvHasHorizon(g_sunRecv) ? 8u : 0u) | (g_sunRecv.smooth << 8u));
		DbgSunStore(57u, g_dbgHorizonRays);
		// (54p item 5) Skin Facing From the Normal Map (words 58 - 60): 58 bit 0 the switch reached the kernel, bit 1 the rule ran at this pixel, bit 2
		// the skin mark, (V1 F2) bit 3 Fade Near Own Bumps reached the kernel; 59 dot(Ns, Nsh) of the qualifying receiver; 60 the release distance.
#		if RO_SURFACE_HIT
		// (U3) In the segment's arm the Skin Facing rule has no reader (contract U3-1): words 58 - 60 hold the receiver's continuous surface instead
		// (Visibility.hlsli ReceiverSurfaceAt; RayProbe.cpp): 58 bits 0 - 1 the surface position's source (1 the smooth surface, 2 the flat triangle with
		// its Ng, 3 the flat triangle without a record, 0 none), bit 2 the reference normal was written for Lighting (ReferenceNormalStore), bit 3 the
		// segment's arm; 59 the lift (|surface position - record point|); 60 dot(reference normal, L) toward this sun sample (the horizon: <= 0 dark).
		[branch] if (g_roSegArm)
		{
			const uint dbgSrc = g_sunRecv.smooth == 1u ? 1u : (g_sunRecv.smooth == 2u ? (any(g_sunRecv.ns != 0.0) ? 2u : 3u) : 0u);
			const bool dbgRefOut = (g_roFix & kRoFixSoftTerm) != 0u && RecvHasHorizon(g_sunRecv) && any(g_sunRecv.ns != 0.0);
			DbgSunStore(58u, dbgSrc | (dbgRefOut ? 4u : 0u) | 8u);
			DbgSunStore(59u, asuint(g_surfHit.valid ? length(g_sunRecv.origin - g_surfHit.position) : 0.0));
			DbgSunStore(60u, asuint(dot(g_sunRecv.ns, L)));
		}
		else
		{
			DbgSunStore(58u, ((g_roFix & kRoFixSkinMap) != 0u ? 1u : 0u) | (SkinMapActive() ? 2u : 0u) |
				(((g_visAy & kRulesMarks) != 0u && (asuint(dm) & 1u) != 0u) ? 4u : 0u) | ((g_roFix & kRoFixSkinFade) != 0u ? 8u : 0u));
			DbgSunStore(59u, asuint(g_skinMapCos));
			DbgSunStore(60u, asuint(g_skinMapT));
		}
#		else
		DbgSunStore(58u, ((g_roFix & kRoFixSkinMap) != 0u ? 1u : 0u) | (SkinMapActive() ? 2u : 0u) |
			(((g_visAy & kRulesMarks) != 0u && (asuint(dm) & 1u) != 0u) ? 4u : 0u) | ((g_roFix & kRoFixSkinFade) != 0u ? 8u : 0u));
		DbgSunStore(59u, asuint(g_skinMapCos));
		DbgSunStore(60u, asuint(g_skinMapT));
#		endif
#	endif
		DbgSunStore(0u, kProbeMagic);
		DbgSunStore(1u, DbgTable.Load(kDbgWordSerial * 4u));
		DbgSunStore(2u, uint(p.x) | (uint(p.y) << 16u));
		DbgSunStore(3u, (valid ? 1u : 0u) | (traced ? 2u : 0u) | (filled ? 4u : 0u) | (skipped ? 8u : 0u) | (charMask != 0u ? 16u : 0u) |
							(rtSurface ? 32u : 0u) | ((flags & kFlagSunOff) != 0u ? 64u : 0u));
		DbgSunStore3(4u, P);
		DbgSunStore(7u, asuint(dist));
		DbgSunStore3(8u, N);
		DbgSunStore3(11u, L);
		DbgSunStore(14u, rays);
		DbgSunStore(15u, extraRaysPx);
		DbgSunStore(16u, hits);
		DbgSunStore(17u, rays);
		DbgSunStore(18u, asuint(dbgVis));
		DbgSunStore(19u, asuint(tBlocker));
		DbgSunStore(20u, charMask);
		DbgSunStore(21u, asuint(RayOriginOldSunCharTMin(C.Bias.w)));
		DbgSunStore(22u, asuint(C.Params.w));
		DbgSunStore3(23u, origin);
		DbgSunStore(26u, g_dbgCount);
		DbgSunStore(27u, g_dbgLost);
		DbgSunStore(29u, asuint(filledVis));
		DbgSunStore(30u, flags);
		DbgSunStore(31u, asuint(DepthMask[p]));
		DbgSunStore(32u, asuint(C.ToSun.w));
#	if defined(RT_CHARACTERS)
		// (53ac) The own-body receiver (RayProbe.h SunHeader: words 40 - 47).
#	if RO_RAY_SEGMENT
		DbgSunStore(38u, g_roSegSelf);  // (U2-3) this pixel's receiving-triangle hits and hits behind the light
		DbgSunStore(39u, g_roSegBehind);
		DbgSunStore(61u, g_roSegSelfLiftUp);  // ... from a lifted start toward Ng / across its own plane
		DbgSunStore(62u, g_roSegSelfLiftDown);
#	endif
		DbgSunStore(40u, g_sunRecv.code);
		DbgSunStore(41u, g_sunRecv.smooth | ((flags & kFlagSunOwnBody) != 0u ? 2u : 0u));
		DbgSunStore3(42u, g_sunRecv.origin);
		DbgSunStore3(45u, g_sunRecv.ns);
#	endif
	}
#endif
	outFlags |= rtSurface ? kOutRtSurface : 0u;
	outFlags |= (charMask != 0u ? kOutCharRay : 0u) | (filled ? kOutFilled : 0u);
	if (!valid) {
		Output[p] = float4(1.0, 0.0, 0.0, 0.0);
		return;
	}
#if defined(RT_CHARACTERS) && RO_SURFACE_HIT
	// (U1-3) NO ANSWER (RayTracing/Common.hlsli RTSunCode): .y 128 / 255 filled from the group (.x the filled value, .z its blocker distance), 255 / 255
	// fallen back (.x 1: a reader that only takes the minimum with the engine's mask keeps the engine's). No filter or history takes either as a
	// sample (CombineCS and the denoisers). The coverage debug views own .y while they run (Common.hlsli kFlagSunCodes is clear then).
	[branch] if (noAnswer)
	{
		const bool naFilledHere = naState == kNaFilled;
		float naZ = hitDelta;
		if (blockerDist)
			naZ = (naFilledHere && naT > 0.0) ? max(sqrt(saturate(naT / kBlockerRange)), 1.0 / 255.0) : 0.0;
		Output[p] = float4(naFilledHere ? naVis : 1.0, (flags & kFlagCoverage) != 0u ? coverage : (naFilledHere ? 128.0 / 255.0 : 1.0), naZ, float(outFlags) / 255.0);
		return;
	}
#endif
#if RO_RAY_SEGMENT
	// (U2-3) Traced, but no ray had a valid segment: no sample at this pixel -- the channel's no-answer code, fallen back (RayTracing/Common.hlsli
	// RTSunCode: .x 1, .y 255 / 255; the coverage debug views own .y), as a pixel without an answer.
	[branch] if (traced && rays == 0u)
	{
		Output[p] = float4(1.0, (flags & kFlagCoverage) != 0u ? coverage : 1.0, hitDelta, float(outFlags) / 255.0);
		return;
	}
#endif
	if (!traced && !filled) {
		// Engine mask already 0 (skipped): min() keeps it.
		Output[p] = float4(0.0, coverage, hitDelta, float(outFlags) / 255.0);
		return;
	}
	float z = hitDelta;
	if (blockerDist)
		z = tBlocker > 0.0 ? max(sqrt(saturate(tBlocker / kBlockerRange)), 1.0 / 255.0) : 0.0;
#if defined(RT_CHARACTERS)
	// (53ai) Own Body: Shading Offset: this pixel's own factor (filled pixels too: their neighbours' values are the ray verdicts alone).
	float visibility = filled ? filledVis : 1.0 - (float(hits) + g_sunPartial) / float(rays);
	[branch] if (!newRules && (flags & kFlagSunShadeOffset) != 0u && BodyRecvOpaque(g_sunRecv) && g_sunRecv.smooth == 1u)
	{
		visibility *= VisShadingOffset(dot(g_sunRecv.ns, L));
	}
#	if defined(RT_NEW_RULES) || defined(SUN_DEBUG)
	// (54n D1) Soft Terminator on Characters (Chiang 2019): this pixel's own factor on its ray verdicts (filled pixels too: their neighbours' values
	// are the ray verdicts alone, gsVis).
	[branch] if (newRules && (g_roFix & kRoFixSoftTerm) != 0u)
	{
		float3 nsh;
		visibility *= SunSoftTerm(p, L, nsh);
	}
#	endif
#else
	const float visibility = filled ? filledVis : 1.0 - (float(hits) + g_sunPartial) / float(rays);
#endif
	Output[p] = float4(visibility, coverage, z, float(outFlags) / 255.0);
}
