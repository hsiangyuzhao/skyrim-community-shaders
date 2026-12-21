// (48a) RT reflections step 1: reflection rays, trace only (no shading), inline RayQuery (DXR 1.1), cs_6_5.
//
// Recorded into the RTAO list right behind the RTAO dispatch (Backend::RecordAOTrace): it runs where RTAO runs and the game's queue takes
// it with the RTAO wait (WaitForAO); no fence, no wait of its own. Compiled at build time like TraceAOCS (see CMakeLists.txt).
//
// Per pixel: the surface from this frame's depth (DepthMask: |value| = the depth after the prepass); the normal, roughness and whether it
// reflects at all from LAST frame's G-buffer, reprojected by AONormalPrepCS (RT_REFLECT variant) into ReflectPrep (the trace runs
// before this frame's G-buffer exists, as RTAO). Pixels without a reflection there (REFLECTANCE 0, sky, no data) are not traced.
// The direction: one GGX half vector per pixel and frame (Karis' ImportanceSampleGGX with a2 = roughness^4, as Screen Space Ray
// Tracing's specular rays), the view ray reflected about it (mirror where the roughness is ~0, and where the sample would point below
// the surface). The noise is a static IGN pattern stepped along R2 per frame (SSRT's blue-noise texture does not exist here).
// One closest-hit ray against the scene (mask 0x01, plus kTerrainMask with terrain), the cut-outs tested against their alpha (RT_ALPHA,
// as RTAO; without it they are culled), and one closest-hit ray against the characters (0x06, TMin Bias.z) where it passes their
// bounds; the nearer hit wins.
//
// Output (shared R32_UINT; the debug views and (48d) the SSRT specular ray march's gap fill): 0 = not traced; else bit 7 set, bits 0-2
// the hit type (kHitMiss .. kHitRangeEnd), bits 3-5 the prep's normal confidence (0..7), bits 16-31 the hit distance (f16, units; 0 for a
// miss). (48d) ReflectDir (u2, shared R32_UINT): the ray direction, octahedral 16 + 16 bits (unorm, 0..65535 = -1..1); written with it.
// RayCounter[0]: pixels traced (monotonic, read back for F7).
//
// (48d) Which pixels: only those the prep selected (importance p = g(roughness) x saturate(lum(reflectance) / 0.04), stochastic with a
// rolling noise; AONormalPrepCS). "Rough Rays: Leaves Solid" (kFlagRoughSolid): above roughness ~0.35 the cut-out candidate budget falls
// smoothly from 16 to 0 (0 = the first cut-out candidate counts as a hit: leaves are solid), and the ray range shortens smoothly from the
// full length to 30 % between roughness 0.4 and 0.9; a shortened ray that hits nothing is kHitRangeEnd (not a sky miss: the gap fill
// leaves such a pixel to the old cubemap path).
//
// (48f) RT_MATERIAL (Capture Materials; the data half of the material step, nothing in the picture uses it yet): for every traced pixel
// also the hit surface record, two shared R32_UINT words (D3D11 reads them: the RT Albedo view now, 48g's shading later):
//   ReflectSurf0 (u3): the interpolated texcoord at the hit (half2, the mesh's texcoord 0 before the material's transform); terrain: the
//     six layer weights at the hit, 5 bits each (bits 0-29);
//   ReflectSurf1 (u4): bits 0-15 the material id (0xFFFF none, 0xFFFE the instance has no attributes, 0xFFFD a character: 48f stores
//     none for characters), bits 16-31 the hit's face normal (world axes, octahedral 8 + 8, turned towards the ray's origin).
// The instance's entry in InstanceAttrs (t6, TLAS order = CommittedInstanceIndex) gives its attribute base and triangle count, its own
// material (objects, cut-outs) and its type; Attributes (t7) holds 16 bytes per triangle (MaterialAttributes.h): three corner texcoords
// (terrain: corner layer weights) and the material | face normal word.
//
// (48g) RT_MATERIAL also: characters get their record (corner texcoords + the shape's material from the instance table; merged character
// BLASes through one entry per member geometry; the normal faces the ray, no skinned positions are readable here), and a sun visibility ray
// from every hit whose face turns towards the sun (Sun.w = 1): any-hit, cut-outs solid, scene + terrain as occluders; ReflectOut bit 9 =
// tested, bit 8 = lit. ReflectShadeCS (D3D11) shades the hits from this record.
//
// (53f) RT reflections revived (water layer + land Gap Fill, no denoiser):
//  - Land pixels: AONormalPrepCS now selects deterministically by a density class (bits 30-31 of the prep word: 1 every pixel, 2 a
//    checkerboard, 3 one pixel of each 2x2, the phase rotating per frame; 0 = not traced) instead of a stochastic IGN pick, and the GGX
//    direction's random numbers are drawn on the traced pixels' own dense grid (the 50q lesson: screen-space IGN evaluated on a subset
//    clusters into blotches). The prep's confidence is 2 bits now (bits 28-29), written to the record as 0 / 2 / 5 / 7.
//  - Water pixels (kFlagWater): last frame's water surface height (WaterHeight t8, absolute world z; WaterPrepCS RT_REFLECT_WATER after the
//    water draws), intersected with THIS frame's view ray (camera motion safe); where that point lies in front of this frame's opaque depth
//    (the riverbed / ground in the prepass depth) one deterministic mirror ray (flat water normal, as the engine's water SSR) is traced from
//    it, range 2 x Params.z; every s-th pixel (s = flag bits 8-11, the stride the water SSR image reads). The record gets kWaterRecord
//    (bit 10); the land consumer ignores such records, the water SSR pass (ISReflectionsRayTracing, t118) reads only them.
//  - kFlagLeavesSolid: cut-outs count as solid for every ray ("Leaves See-through" off); kFlagNoPlayer: the player is not traced
//    (first person, "Show Yourself" off).
// (53o) Shading Matches Screen (RT_MATERIAL):
//  - kFlagVertexColor: the hit instance's average vertex colour (InstanceAttrs.w = RGB8 | 1 << 24 when known; Backend from the captured
//    meshes) as 3 bits of ReflectOut (b = round(7 sqrt(1 - luminance)): bits 0-1 -> 14-15, bit 2 -> 6; 0 = white, also for characters,
//    terrain and instances without data). ReflectShadeCS multiplies it in (1 - (b / 7)^2).
//  - kFlagSunAlpha (RT_ALPHA): the sun ray of a cut-out hit (a leaf card) tests the cut-outs it passes against their alpha (the primary
//    ray's budget: Rough Rays / Leaves Solid apply to it as well), and a leaf turned away from the sun traces from its far side (leaf
//    cards are lit through; ReflectShadeCS adds the back light).

struct RFConstants
{
	row_major float4x4 InvViewProj;  // FrameBuffer::CameraViewProjInverse (jittered, as the depth)
	float4 RenderSize;               // xy render size, zw 1 / size
	float4 Params;                   // x frame, y flags (asuint), z max ray length (units), w (53f) camera world z (water heights are absolute)
	float4 Bias;                     // x constant ray offset, y per unit of distance, z character ray TMin, w the packed Max Distance limits (land tMax bits 0 - 15, water 16 - 31; kFlagRangeLimit)
	float4 Spheres[2];               // character bounds (camera-relative xyz, radius; 0 = none): [0] the player, [1] the others
#if defined(RT_MATERIAL)
	float4 Sun;                      // (48g) xyz the direction to the sun (world), w 1 = trace the sun visibility ray
#endif
};

ConstantBuffer<RFConstants> C : register(b0);
RaytracingAccelerationStructure Scene : register(t0);
Texture2D<float> DepthMask : register(t1);
Texture2D<uint> ReflectPrep : register(t5);
RWTexture2D<uint> ReflectOut : register(u0);
RWByteAddressBuffer RayCounter : register(u1);
RWTexture2D<uint> ReflectDir : register(u2);  // (48d)
// (S1.3 C0) Replay-only coverage counters (tools\screfrender\s13-definitions.md S13.3; empty unless RT_POLICY_COVER): RayCounter words 16 - 18
// (row 12, filter 18 = the primary ray's character query).
#define RL_COVER_BUF RayCounter
#define RL_COVER_DEFAULT_ROW 12u
#define RL_COVER_INDEX(r, f, e) (16u + (e))
#include "RayLibCover.hlsli"
// (S3.1a C4 / C5) Unanswered-light counters (count variants TraceReflectMat{,Alpha}Count and the cover build): RayCounter words 1 + site.
// Sites: 0 lamps in range of a hit that got no ray (all but the strongest, or every one when no lamp passes the gate), 1 hits whose sun
// was not tested (spec-s31 N14).
#define RL_UNANSWERED_BUF RayCounter
#define RL_UNANSWERED_BASE 1u
#if defined(RL_UNANSWERED_ON)
static uint g_lvLampsLit = 0u;  // lamps with a score at this hit (LampScore)
#endif
Texture2D<float> WaterHeight : register(t8);   // (53f) last frame's water surface world z per pixel (|value| >= 1e30: no water)

#if defined(RT_MATERIAL)
// (53h) "Shadows for Off-screen Hits": the lamp list (one more range in the reflection table, t9; RayTracing::BuildReflectLamps):
// [0] = (count, asuint(gate share), asuint(sun raw luminance), asuint(ambient raw luminance)); lamp i at 1 + 3 i:
// (camera-relative position, radius), (raw luminance x fade, inverse radius, ISL fade zone, ISL size bias), (Light Limit Fix flags, -, -, -).
StructuredBuffer<uint4> Lamps : register(t9);
static const uint kLampTested = 0x800u, kLampLit = 0x1000u;  // ReflectOut bits 11 / 12
static const uint kLightInverseSquare = 1u << 10;              // LightLimitFix::LightFlags::InverseSquare
static const uint kMatNone = 0xFFFFu, kMatNoAttr = 0xFFFEu, kMatCharacter = 0xFFFDu;  // Backend: kNoMaterial, markers past kMaterialMaxIds
static const uint kInstTerrain = 1u;                                                   // Backend.cpp kInstanceAttrTerrain
static const uint kInstCharacterGroup = 3u;                                            // (48g) Backend.cpp kInstanceAttrCharacterGroup
static const uint kSunLit = 0x100u, kSunTested = 0x200u;                               // (48g) ReflectOut bits 8 / 9
StructuredBuffer<uint4> InstanceAttrs : register(t6);  // attribute base (UINT_MAX none), triangles, material | type << 16, unused
StructuredBuffer<uint4> Attributes : register(t7);
RWTexture2D<uint> ReflectSurf0 : register(u3);
RWTexture2D<uint> ReflectSurf1 : register(u4);
#endif

static const uint kFlagCharacters = 1u;   // characters are in the TLAS: the character ray
static const uint kFlagFirstPerson = 2u;  // no character ray for pixels near the camera
static const uint kFlagTerrain = 4u;      // terrain instances exist (kTerrainMask): include them
static const uint kFlagRoughSolid = 8u;   // (48d) "Rough Rays: Leaves Solid"
static const uint kFlagWater = 16u;       // (53f) water mirror rays (WaterHeight holds last frame's water)
static const uint kFlagWaterFill = 32u;   // (53j) "Water: Fill Newly Uncovered Water": WaterOrigin searches a wider ring of last frame's heights
static const uint kFlagLeavesSolid = 64u; // (53f) "Leaves See-through" off: every cut-out counts as solid
static const uint kFlagNoPlayer = 128u;   // (53f) first person, "Show Yourself" off: the player is not in any reflection
static const uint kFlagLampRay = 4096u;   // (53h) "Shadows for Off-screen Hits": the strongest lamp's shadow ray (RT_MATERIAL; t9 bound)
static const uint kFlagLampNear = 8192u;  // (53k) "Lamps in Reflections: Nearest 16 Only": the lamp grid after the list (StrongestLamp)
// (53k) "RT Reflection Max Distance" / "Water: RT Max Distance": Bias.w = asfloat(land limit | water limit << 16) in units; a ray that finds
// nothing within its limit is kHitRangeEnd (no RT answer: the cubemap / screen answers), never a sky miss.
static const uint kFlagRangeLimit = 16384u;
// (53k) "Rough Rays: Leaves Solid" from roughness 0.25: land rays of rougher pixels take cut-outs as opaque (mirrors and water keep the test).
static const uint kFlagRoughSolid25 = 32768u;
// (53k) "Lamps Only on Smooth Surfaces": no lamp shadow ray for land pixels with roughness >= 0.3; their record gets kRoughRecord (bit 13),
// so ReflectShadeCS lights those hits with sun + ambient only.
static const uint kFlagLampsSmooth = 65536u;
static const uint kFlagSunAlpha = 0x20000u;     // (53o) Shading Matches Screen: Foliage (alpha-tested sun ray of cut-out hits)
static const uint kFlagVertexColor = 0x40000u;  // (53o) Shading Matches Screen: Vertex Colour (InstanceAttrs.w into ReflectOut bits 6 / 14 / 15)
// (53p) Shading Matches Screen, more sub-switches (each off = 53o):
//  - kFlagCharNormal: a character hit's record normal is the horizontal of -R tilted by -0.25 R.z (a standing body's side facing the ray)
//    instead of -R itself (looking down into a floor reflection -R points down: no sun on it, 0.29 of the screen);
//  - kFlagSunAlphaAll (RT_ALPHA): every hit's sun ray tests the cut-outs on its way against their alpha (at least 8 candidates), not only a
//    leaf's: canopies let the dappled sun through as the shadow map does.
static const uint kFlagCharNormal = 0x80000u;
static const uint kFlagSunAlphaAll = 0x100000u;
// (R1 / R2, specs\spec-r1-r2.md) kFlagRayStart: every ray starts on the surface moved by the position's error bound, TMin 0 -- but the character query of a
// land pixel inside a character's bounds (no receiver probe here: F1's). kFlagCharTable: characters shadow the sun at a hit on the scene; the hidden
// third-person body is told by identity.
// RT_NEW_RULES variants only (the Backend picks them by these flags). In the other variants the flags are 0 and the new code folds away: the DXIL is
// batch54j's. A run-time test in one kernel moved 1 - 9 pixels of the old rules (the driver contracts the origin arithmetic differently).
#if defined(RT_NEW_RULES)
static const uint kFlagRayStart = 0x200000u;
static const uint kFlagCharTable = 0x400000u;
// (A2) "New Rules: Ray Start: One Start in Every Pass": a land pixel inside a character's bounds takes RayOrigin.hlsli's receiver start instead of the
// old bias (spec-r1-r2 A5): the flat receiver probe (RTAO's: no surface records here, the Hanika start is for direct light only, A4) finds the
// traced triangle at the pixel; the character ray starts on it (RayOriginProbeHit) with that triangle excluded by its id, TMin 0; a marked pixel the
// probe misses keeps the mismatch TMin (RayOriginCharTMin); any other pixel is a world surface (the scene ray's start, TMin 0).
static const uint kFlagOneStart = 0x1000000u;
#else
static const uint kFlagRayStart = 0u;
static const uint kFlagCharTable = 0u;
static const uint kFlagOneStart = 0u;
#endif
static const uint kFlagActorMarks = 0x800000u;  // DepthMask's two low bits are marks (RayOrigin.hlsli kRulesMarks)
#include "RayOrigin.hlsli"
#include "../../../../package/Shaders/Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test
/// The offset of a ray that starts at a hit (a_dist: the whole path).
float HitOffset(float a_dist)
{
#if RO_NEW_PATH  // (A2) RayOriginTable.hlsli
	return (asuint(C.Params.y) & kFlagRayStart) != 0u ? RayOriginTracedError(a_dist) : RayOriginOldBias(C.Bias.x, C.Bias.y, a_dist);
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
	return (asuint(C.Params.y) & kFlagRayStart) != 0u ? RayOriginTracedError(a_dist) : C.Bias.x + C.Bias.y * a_dist;
#endif
}
static const uint kRoughRecord = 0x2000u;
static const uint kWaterRecord = 0x400u;  // (53f) ReflectOut bit 10: a water mirror ray
#include "RayLibConstants.hlsli"  // (A2 r9) the shared kernel constants: one definition each
static const uint kTerrainMask = 0x08u;      // Backend::kTerrainMask
static const uint kTerrainKey = 0x400000u;   // Backend kTerrainInstanceKey
static const uint kObjectKey = 0x200000u;    // Backend kObjectInstanceKey
static const uint kHitMiss = 0u, kHitStatic = 1u, kHitObject = 2u, kHitCutout = 3u, kHitCharacter = 4u, kHitTerrain = 5u, kHitRangeEnd = 6u;
static const uint kTraced = 0x80u;

#if defined(RT_ALPHA)
static const uint kAlphaCandidateBudget = 16u;  // per ray; past it the ray stops (counts as a cut-out hit there: bounded cost)

struct AlphaInfo
{
	uint UvBase;
	uint Triangles;
	uint Texture;  // bindless slot, or kAlphaFallbackBit | layer of AlphaLayers
	uint Flags;
	float Threshold;
	float AlphaScale;
	float TextureSize;
	float TextureLevels;
	float4 UvTransform;
};

StructuredBuffer<AlphaInfo> AlphaInfos : register(t2);
StructuredBuffer<uint2> AlphaUVs : register(t3);
Texture2DArray<float> AlphaLayers : register(t4);
Texture2D<float4> AlphaTextures[kAlphaTextureSlots] : register(t0, space1);
SamplerState AlphaSampler : register(s0);

// (S1.3 C1) The cut-out test is RayLib's (RayLibAlpha.hlsli), with the reflection rule: no texel floor, the copy layers at mip 0.
// (R3, spec-r3-r5 section 1.5) The dropped hair draw copy and duplicate sheets never block here; new-rules variants only (spec-r1-r2 A13: the
// old variants keep their DXIL).
#if defined(RT_NEW_RULES)
#	define RL_ALPHA_SKIP_COPIES
#endif
#include "RayLibAlpha.hlsli"
#endif

float3 PositionAt(int2 p, float depth)
{
	float2 uv = (float2(p) + 0.5) * C.RenderSize.zw;
	float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
	float4 pos = mul(C.InvViewProj, clip);
	return pos.xyz / pos.w;
}

#if RO_NEW_PATH
// (A2) The octahedral decoders are Common/OctNormal.hlsli's (OctDecodeUnorm11, OctDecodeUnorm8): one per storage format.
#include "../../../../package/Shaders/Common/OctNormal.hlsli"
#else  // the old-rule production variants: the former copies (spec-r1-r2 A13), deleted with the old arm
float3 OctDecode(float2 e)
{
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	const float t = saturate(-n.z);
	n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
	return normalize(n);
}
#	define OctDecodeUnorm8(a_w) OctDecode8(a_w)
#endif

// (48d) Octahedral encode of a unit vector (-1..1 per axis), the inverse of OctDecode.
float2 OctEncode(float3 n)
{
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	float2 e = n.xy;
	if (n.z < 0.0)
		e = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	return e;
}

#if defined(RT_MATERIAL)
// (48f) MaterialAttributes.h PackOct8 / UnpackOct8.
#if !RO_NEW_PATH  // the old-rule production variants: the former copy (spec-r1-r2 A13), deleted with the old arm
float3 OctDecode8(uint e)
{
	return OctDecode(float2(e & 0xFFu, (e >> 8) & 0xFFu) / 255.0 * 2.0 - 1.0);
}
#endif
uint OctEncode8(float3 n)
{
	const uint2 o = uint2(round(saturate(OctEncode(n) * 0.5 + 0.5) * 255.0));
	return o.x | (o.y << 8);
}

float2 UnpackHalf2(uint packed)
{
	return f16tof32(uint2(packed & 0xFFFFu, packed >> 16));
}

// (48f) The hit surface record of a committed scene hit.
// (53o) The instance's average vertex colour as ReflectOut's 3 vertex-colour bits (0 = white / unknown).
uint VertexColorBits(uint a_word)
{
	if (!(a_word & 0x1000000u))
		return 0u;
	const float3 c = float3(a_word & 0xFFu, (a_word >> 8) & 0xFFu, (a_word >> 16) & 0xFFu) / 255.0;
	const uint b = min(uint(round(7.0 * sqrt(saturate(1.0 - dot(c, float3(0.2125, 0.7154, 0.0721)))))), 7u);
	return ((b & 3u) << 14) | (((b >> 2) & 1u) << 6);
}

void SurfaceRecord(uint instanceIndex, uint primitive, float2 bary, float3x3 objectToWorld, float3 R, out uint o_surf0, out uint o_surf1, out uint o_vertexColor)
{
	const uint4 inst = InstanceAttrs[instanceIndex];
	o_vertexColor = (inst.z >> 16) == kInstTerrain ? 0u : VertexColorBits(inst.w);
	if (inst.x == 0xFFFFFFFFu || primitive >= inst.y) {
		o_surf0 = 0u;
		o_surf1 = kMatNoAttr | (OctEncode8(-R) << 16);
		return;
	}
	const uint4 a = Attributes[inst.x + primitive];
	uint material = inst.z & 0xFFFFu;
	if (material == kMatNone)
		material = a.w & 0xFFFFu;  // cell chunks / terrain: the triangle's own
	float3 n = mul(objectToWorld, OctDecodeUnorm8(a.w >> 16));
	n = dot(n, n) > 1e-12 ? normalize(n) : -R;
	if (dot(n, R) > 0.0)
		n = -n;
	const float w0 = 1.0 - bary.x - bary.y;
	[branch] if ((inst.z >> 16) == kInstTerrain)
	{
		uint packed = 0u;
		[unroll] for (uint i = 0u; i < 6u; ++i)
		{
			const uint s = 5u * i;
			const float w = float((a.x >> s) & 31u) * w0 + float((a.y >> s) & 31u) * bary.x + float((a.z >> s) & 31u) * bary.y;
			packed |= min(uint(round(w)), 31u) << s;
		}
		o_surf0 = packed;
	}
	else
	{
		float2 uv = UnpackHalf2(a.x) * w0 + UnpackHalf2(a.y) * bary.x + UnpackHalf2(a.z) * bary.y;
		if (!all(isfinite(uv)))
			uv = 0.0;
		o_surf0 = f32tof16(uv.x) | (f32tof16(uv.y) << 16);
	}
	o_surf1 = material | (OctEncode8(n) << 16);
}

// (48g) The hit surface record of a committed character hit: the shape's corner texcoords and material (a merged character BLAS: the entry
// of the instance points at one entry per member geometry). No face normal is stored for characters (their skinned positions are not
// readable here): the record's normal faces the ray (-R). No attributes: kMatCharacter as in 48f.
void CharacterSurfaceRecord(uint instanceIndex, uint geometryIndex, uint primitive, float2 bary, float3 R, out uint o_surf0, out uint o_surf1)
{
	o_surf0 = 0u;
	o_surf1 = kMatCharacter | (OctEncode8(-R) << 16);
	uint4 inst = InstanceAttrs[instanceIndex];
	if ((inst.z >> 16) == kInstCharacterGroup) {
		if (geometryIndex >= inst.y)
			return;
		inst = InstanceAttrs[inst.x + geometryIndex];
	}
	[branch] if (inst.w & 0x80000000u)
	{
		// (54n E) Smooth Coarse Heads: a Phong 1->4 copy (Backend kInstanceAttrTessellated). Sub-triangle k of parent t = (a, ab, ca), (ab, b, bc),
		// (ca, bc, c), (ab, bc, ca) with edge points at the edge middles in the parent's parameter domain: the parent's barycentrics are affine in
		// the sub-triangle's (Phong moves the point off the flat triangle, not its parameters).
		const uint k = primitive & 3u;
		const float w0 = 1.0 - bary.x - bary.y;
		float3 p;  // parent weights of corners a, b, c
		if (k == 0u)
			p = float3(w0 + 0.5 * (bary.x + bary.y), 0.5 * bary.x, 0.5 * bary.y);
		else if (k == 1u)
			p = float3(0.5 * w0, 0.5 * w0 + bary.x + 0.5 * bary.y, 0.5 * bary.y);
		else if (k == 2u)
			p = float3(0.5 * w0, 0.5 * bary.x, 0.5 * w0 + 0.5 * bary.x + bary.y);
		else
			p = float3(0.5 * (w0 + bary.y), 0.5 * (w0 + bary.x), 0.5 * (bary.x + bary.y));
		bary = p.yz;
		primitive >>= 2u;
	}
	if (inst.x == 0xFFFFFFFFu || primitive >= inst.y || (inst.z & 0xFFFFu) == kMatNone)
		return;
	const uint4 a = Attributes[inst.x + primitive];
	const float w0 = 1.0 - bary.x - bary.y;
	float2 uv = UnpackHalf2(a.x) * w0 + UnpackHalf2(a.y) * bary.x + UnpackHalf2(a.z) * bary.y;
	if (!all(isfinite(uv)))
		uv = 0.0;
	o_surf0 = f32tof16(uv.x) | (f32tof16(uv.y) << 16);
	o_surf1 = (inst.z & 0xFFFFu) | (OctEncode8(-R) << 16);
}

// (48g) Is the sun visible from a hit point? One any-hit ray (accept the first hit, end the search), cut-outs solid (force opaque), the
// scene and (when traced) the terrain as occluders; characters are not occluders here. (S1.3 C2) Row kReflectSun_Plain (RayLib.hlsli).
#include "RayLib.hlsli"
#define RL_ROW kReflectSun_Plain
#define RL_SIGNATURE bool SunVisible(float3 hitPos, float3 n, float3 L, float dist, uint sceneMask)
#define RL_ORIGIN RayOriginProbeHit(hitPos, n, HitOffset(dist))  // (A2) RayOriginTable.hlsli: a start at a traced hit
#define RL_DIR L
#define RL_TMIN 0.0
#define RL_TMAX C.Params.z * 4.0
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK sceneMask
#define RL_FOOTPRINT 0.0
#define RL_EPILOGUE return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"

#if defined(RT_ALPHA)
// (53o) Foliage: the sun ray of a cut-out hit with the cut-outs it passes tested against their alpha (a_budget candidates, then they
// count as solid, as ClosestHit); n: the side the ray leaves from (the face normal, or minus it for the far side). (S1.3 C2) Row
// kReflectSun_Alpha.
#define RL_ROW kReflectSun_Alpha
#define RL_SIGNATURE bool SunVisibleAlpha(float3 hitPos, float3 n, float3 L, float dist, uint sceneMask, float footprint, uint a_budget)
#define RL_ORIGIN RayOriginProbeHit(hitPos, n, HitOffset(dist))  // (A2) RayOriginTable.hlsli: a start at a traced hit
#define RL_DIR L
#define RL_TMIN 0.0
#define RL_TMAX C.Params.z * 4.0
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK sceneMask
#define RL_FOOTPRINT footprint
#define RL_EPILOGUE return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"
#endif

// (53h) The strongest lamp at a hit (ReflectShadeCS uses the same score over the same list: raw luminance x fade x the 48g attenuation x
// N.L) and whether it is worth a ray: its share of (all lamps + the sun at the hit + the ambient) reaches the gate. o_toLamp = from the hit.
// (53k) Lamp grid (Lamps in Reflections: Nearest 16 Only). After the lamp list: G0 = (origin xyz, cell size) camera-relative, G1 = (cells x, y, z,
// -), then one word per cell (first index << 8 | count, 4 per uint4), then the lamp indices (4 per uint4). A cell lists every lamp of the list
// whose radius sphere touches it (in list order, at most 16: past that the 16 with the most light at the cell's centre), so the lamps a hit
// is looped over are exactly the ones with a non-zero score there: the same best and the same sum as the full loop.
uint LampWord(uint a_index)
{
	const uint4 v = Lamps[a_index >> 2];
	const uint k = a_index & 3u;
	return k == 0u ? v.x : (k == 1u ? v.y : (k == 2u ? v.z : v.w));
}

void LampScore(uint i, float3 hitPos, float3 n, inout float best, inout float sum, inout float3 o_toLamp, inout float o_dist)
{
	const uint4 a = Lamps[1u + 3u * i];
	const uint4 b = Lamps[2u + 3u * i];
	const uint flags = Lamps[3u + 3u * i].x;
	const float3 toLight = asfloat(a.xyz) - hitPos;
	const float d = length(toLight);
	const float radius = asfloat(a.w);
	if (d >= radius || d <= 1e-3)
		return;
	float attenuation;
	[branch] if (flags & kLightInverseSquare)
	{
		const float t = saturate((radius - d) * asfloat(b.z));
		attenuation = kScaledUnitsSq / (d * d + asfloat(b.w)) * (t * t * (3.0 - 2.0 * t));
	}
	else
	{
		const float f = saturate(d * asfloat(b.y));
		attenuation = 1.0 - f * f;
	}
	const float nl = saturate(dot(n, toLight / d));
	const float score = (attenuation > 0.0 && nl > 0.0) ? asfloat(b.x) * attenuation * nl : 0.0;
#if defined(RL_UNANSWERED_ON)
	g_lvLampsLit += score > 0.0 ? 1u : 0u;
#endif
	sum += score;
	[flatten] if (score > best)
	{
		best = score;
		o_toLamp = toLight;
		o_dist = d;
	}
}

bool StrongestLamp(float3 hitPos, float3 n, float sunTerm, uint traceFlags, out float3 o_toLamp, out float o_dist)
{
	o_toLamp = 0.0;
	o_dist = 0.0;
	const uint4 header = Lamps[0];
	const uint count = header.x;
	float best = 0.0, sum = 0.0;
	[branch] if (traceFlags & kFlagLampNear)
	{
		const uint gridBase = 1u + 3u * count;
		const float4 g0 = asfloat(Lamps[gridBase]);
		const uint4 g1 = Lamps[gridBase + 1u];
		const int3 cell = int3(floor((hitPos - g0.xyz) / g0.w));
		if (any(cell < 0) || any(cell >= int3(g1.xyz)))
			return false;  // outside every lamp's radius
		const uint cellIndex = (uint(cell.z) * g1.y + uint(cell.y)) * g1.x + uint(cell.x);
		const uint cellsWord = (gridBase + 2u) * 4u;
		const uint indexWord = (gridBase + 2u + ((g1.x * g1.y * g1.z + 3u) >> 2)) * 4u;
		const uint w = LampWord(cellsWord + cellIndex);
		const uint first = w >> 8, listed = w & 0xFFu;
		[loop] for (uint k = 0u; k < listed; ++k)
			LampScore(LampWord(indexWord + first + k), hitPos, n, best, sum, o_toLamp, o_dist);
	}
	else
	{
		[loop] for (uint i = 0u; i < count; ++i)
			LampScore(i, hitPos, n, best, sum, o_toLamp, o_dist);
	}
	return best > 0.0 && best >= asfloat(header.y) * (sum + sunTerm + asfloat(header.w));
}

// (53h) Is the lamp seen from the hit? Any-hit, cut-outs solid, the scene (+ terrain); the ray stops short of the lamp by its fixture's
// clearance (lantern glass, sconce: 24 units + 3 %). (S1.3 C2) Row kReflectLamp (RayLib.hlsli).
#define RL_ROW kReflectLamp
#define RL_SIGNATURE bool LampVisible(float3 hitPos, float3 n, float3 toLamp, float lampDist, float dist, uint sceneMask)
#define RL_ORIGIN RayOriginProbeHit(hitPos, n, HitOffset(dist))  // (A2) RayOriginTable.hlsli: a start at a traced hit
#define RL_DIR toLamp / lampDist
#define RL_TMIN 0.0
#define RL_TMAX max(lampDist - (24.0 + 0.03 * lampDist), 0.0)
#define RL_PRE_QUERY       \
	if (ray.TMax <= 1.0)   \
		return true;
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK sceneMask
#define RL_FOOTPRINT 0.0
#define RL_EPILOGUE return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
#include "RayLibTrace.inl"

// (S3.1a) The kernel's light-visibility entry (RayLibLight.inl): the reflection-hit rows.
#define RL_LV_REFLECT_SUN
#define RL_LV_REFLECT_LAMP
#include "RayLibLight.inl"
#endif

// Karis, "Real Shading in Unreal Engine 4" (ssrt_common.hlsli ImportanceSampleGGX): a half vector around +z.
float3 ImportanceSampleGGX(float2 E, float a2)
{
	const float phi = 6.2831853 * E.x;
	const float cosTheta = sqrt((1.0 - E.y) / (1.0 + (a2 - 1.0) * E.y));
	const float sinTheta = sqrt(saturate(1.0 - cosTheta * cosTheta));
	return float3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
}

// Closest hit against a_mask; o_type = the hit's type (static / object / cut-out / terrain), o_t = its distance. (48d) a_budget: cut-out
// candidates tested against their alpha before the next one counts as a hit (16 = 48a; 0 = cut-outs solid). (S1.3 C2) Row kReflectPrimary
// (RayLib.hlsli).
#include "RayLib.hlsli"
#define RL_ROW kReflectPrimary
#if defined(RT_MATERIAL)
#	define RL_SIGNATURE bool ClosestHit(float3 origin, float3 dir, float tMin, float tMax, uint mask, float footprint, uint a_budget, out uint o_type, out float o_t, out uint o_surf0, out uint o_surf1, out uint o_vertexColor)
#	define RL_PROLOGUE        \
		o_type = kHitMiss;     \
		o_t = tMax;            \
		o_surf0 = 0u;          \
		o_surf1 = kMatNone;    \
		o_vertexColor = 0u;
#	define RL_SURFACE_RECORD SurfaceRecord(q.CommittedInstanceIndex(), q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), (float3x3)q.CommittedObjectToWorld3x4(), dir, o_surf0, o_surf1, o_vertexColor);
#else
#	define RL_SIGNATURE bool ClosestHit(float3 origin, float3 dir, float tMin, float tMax, uint mask, float footprint, uint a_budget, out uint o_type, out float o_t)
#	define RL_PROLOGUE        \
		o_type = kHitMiss;     \
		o_t = tMax;
#	define RL_SURFACE_RECORD
#endif
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#define RL_FOOTPRINT footprint
#define RL_EPILOGUE                                                                      \
	const bool hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;                      \
	if (hit) {                                                                           \
		o_t = q.CommittedRayT();                                                         \
		const uint key = q.CommittedInstanceContributionToHitGroupIndex();               \
		if (q.CommittedInstanceID() != 0u)                                               \
			o_type = kHitCutout; /* an alpha-tested instance (its record + 1) */         \
		else if (key == kTerrainKey)                                                     \
			o_type = kHitTerrain;                                                        \
		else if (key == kObjectKey || key == kMovingKey)                                 \
			o_type = kHitObject;                                                         \
		else                                                                             \
			o_type = kHitStatic;                                                         \
		RL_SURFACE_RECORD                                                                \
	}                                                                                    \
	return hit;
#include "RayLibTrace.inl"
#undef RL_SURFACE_RECORD

#if defined(RT_NEW_RULES) && RO_SURFACE_HIT
// (U1-2) The receiving surface's entry (SurfaceHit.hlsli): the character surface records and table with the deformation versions (Backend
// kDynPointCharSurf / kDynPointCharTable: two more ranges of this pass's descriptor table, no root DWORD).
ByteAddressBuffer CharSurface : register(t10);
ByteAddressBuffer CharSurfaceTable : register(t11);
#	include "SurfaceHit.hlsli"
// (U1-3) NO ANSWER: the record of a pixel whose receiving surface the entry could not tell. Nothing is traced from it (kTraced clear: every
// reader goes on with its own reflection, as for a pixel this pass did not trace); the consumers tell it from 0 (SSRT's band resolve fills it
// from neighbours on its surface only: package/Shaders/Common/NoAnswerFill.hlsli). RayCounter word [9]: such pixels (Backend reflectNoAnswerPerFrame).
static const uint kReflectNoAnswer = 0x40u;
static const uint kReflectNoAnswerWord = 9u;
#endif
#if defined(RT_NEW_RULES)
// (A2, kFlagOneStart) The flat receiver probe (RayLibFilters.inl RL_F_FLAT_RECEIVER, shared with TraceAOCS): of the character surfaces within a_tol
// of the pixel along the probe, the one nearest to it; its triangle in g_roRecvId.
// (contract E2) With the receiving surface's entry this is the switch-off arm of "New Rules: Character Table" alone.
#define RL_ROW kChar
#define RL_FILTER RL_F_FLAT_RECEIVER
#define RL_SIGNATURE bool ReflectReceiverProbe(float3 origin, float3 dir, float a_tol, float a_footprint, uint a_mask, out uint o_owner, out bool o_front, out float3 o_hit)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN max(kRoProbeReach - a_tol, 0.0)
#define RL_TMAX kRoProbeReach + a_tol
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK a_mask
#include "RayLibTrace.inl"

#if defined(RT_NEW_RULES) && RO_SURFACE_HIT
// (U2) The hit's sun and lamp rays of the segment's arm: the same rows, from a ray segment (RayOriginTable.hlsli RaySegmentOf: the reflection
// hit as a traced surface -- the hit, its record's normal, the traced bound of the whole path; a leaf card two-sided -- toward the sun to the
// row's scene bound C.Params.z x 4, or toward the lamp's point with its fixture clearance 24 units + 3 % and its former "lit within 1 unit").
#	define RL_ROW kReflectSun_Plain
#	define RL_SIGNATURE bool SunVisibleSeg(RaySegment a_g, uint sceneMask)
#	define RL_ORIGIN a_g.origin
#	define RL_DIR a_g.dir
#	define RL_TMIN a_g.tMin
#	define RL_TMAX a_g.tMax
#	define RL_FLAGS RAY_FLAG_NONE
#	define RL_MASK sceneMask
#	define RL_FOOTPRINT 0.0
#	define RL_EPILOGUE return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
#	include "RayLibTrace.inl"
#	if defined(RT_ALPHA)
#		define RL_ROW kReflectSun_Alpha
#		define RL_SIGNATURE bool SunVisibleAlphaSeg(RaySegment a_g, uint sceneMask, float footprint, uint a_budget)
#		define RL_ORIGIN a_g.origin
#		define RL_DIR a_g.dir
#		define RL_TMIN a_g.tMin
#		define RL_TMAX a_g.tMax
#		define RL_FLAGS RAY_FLAG_NONE
#		define RL_MASK sceneMask
#		define RL_FOOTPRINT footprint
#		define RL_EPILOGUE return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
#		include "RayLibTrace.inl"
#	endif
#	define RL_ROW kReflectLamp
#	define RL_SIGNATURE bool LampVisibleSeg(RaySegment a_g, uint sceneMask)
#	define RL_ORIGIN a_g.origin
#	define RL_DIR a_g.dir
#	define RL_TMIN a_g.tMin
#	define RL_TMAX a_g.tMax
#	define RL_FLAGS RAY_FLAG_NONE
#	define RL_MASK sceneMask
#	define RL_FOOTPRINT 0.0
#	define RL_EPILOGUE return q.CommittedStatus() != COMMITTED_TRIANGLE_HIT;
#	include "RayLibTrace.inl"
/// The hit's surface for its sun and lamp segments.
RaySurface ReflectHitSurface(float3 a_hitPos, float3 a_n, float a_path, bool a_twoSided)
{
	return RaySurfaceMake(a_hitPos, a_n, RayOriginTracedError(a_path), a_twoSided ? kRaySurfTwoSided : kRaySurfOpaque);
}
#endif

/// (A2) The character ray of a land pixel whose receiver the probe found: closest hit, cut-outs solid (as the reflection's character ray), the receiving
/// triangle (a_recv) excluded by its id -- the own-triangle rule of every other pass (RayOrigin.hlsli). a_recv.x = 0xFFFFFFFF: none excluded.
bool ReflectCharacterHit(float3 a_origin, float3 a_dir, float a_tMin, float a_tMax, uint a_mask, uint3 a_recv, out uint3 o_id, out float2 o_bary, out float o_t)
{
	RayDesc ray;
	ray.Origin = a_origin;
	ray.Direction = a_dir;
	ray.TMin = a_tMin;
	ray.TMax = a_tMax;
	[branch] if (a_recv.x != 0xFFFFFFFFu)
	{
		RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
		q.TraceRayInline(Scene, RAY_FLAG_NONE, a_mask, ray);
		RL_COVER_EVENT(18u, 0u);
		while (q.Proceed()) {
			if (q.CandidateInstanceIndex() == a_recv.x && q.CandidateGeometryIndex() == a_recv.y && q.CandidatePrimitiveIndex() == a_recv.z)
			{
				RO_SEG_SELF_HIT(a_dir);  // (U2-3) counted before the identity filter drops it
				continue;
			}
			q.CommitNonOpaqueTriangleHit();  // the nearest so far (the traversal goes on with the shorter ray)
		}
		RL_COVER_COMMIT(q, 18u);
		o_id = uint3(q.CommittedInstanceIndex(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex());
		o_bary = q.CommittedTriangleBarycentrics();
		o_t = q.CommittedRayT();
		return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	}
	// No receiver to exclude: the old query (opaque closest hit, one Proceed).
	RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, a_mask, ray);
	RL_COVER_EVENT(18u, 0u);
	q.Proceed();
	RL_COVER_COMMIT(q, 18u);
	o_id = uint3(q.CommittedInstanceIndex(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex());
	o_bary = q.CommittedTriangleBarycentrics();
	o_t = q.CommittedRayT();
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}
#endif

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

// (53f) Interleaved gradient noise (Jimenez 2014) at a dense grid coordinate.
float IGN(float2 g)
{
	return frac(52.9829189 * frac(dot(g, float2(0.06711056, 0.00583715))));
}

// (53f) The water surface this frame's view ray D (unit, camera-relative) meets: last frame's water height at pixel p (or at a neighbour one
// stride away: a water body is one plane), intersected with D. False: no water there last frame, the camera is not above it, the ray does
// not go down, or the point lies behind this frame's opaque surface (a_opaqueDist). o_dist: the camera-to-water distance.
// (53j) a_fill ("Water: Fill Newly Uncovered Water"): where neither this pixel nor its stride neighbours held water last frame (a character
// or the screen edge covered it then), the nearest ring of 2 / 4 / 8 / 16 x max(stride, 2) pixels that did (+-4 / 8 / 16 / 32 at stride 1-2;
// at stride 4, where +-4 is the stride ring itself, 8 / 16 / 32 / 64; at most 16 more loads, only for such pixels).
// Whether there is water here is still this frame's opaque test below (a borrowed height never puts a ray on a surface in front of it).
bool WaterOrigin(int2 p, float3 D, float a_opaqueDist, int a_stride, bool a_fill, out float o_dist)
{
	o_dist = 0.0;
	const int2 maxP = int2(C.RenderSize.xy) - 1;
	float h = WaterHeight[p];
	[branch] if (!(abs(h) < 1e30))
	{
		const int2 offsets[4] = { int2(a_stride, 0), int2(-a_stride, 0), int2(0, a_stride), int2(0, -a_stride) };
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			const float hk = WaterHeight[clamp(p + offsets[k], int2(0, 0), maxP)];
			if (!(abs(h) < 1e30) && abs(hk) < 1e30)
				h = hk;
		}
	}
	[branch] if (a_fill && !(abs(h) < 1e30))
	{
		[loop] for (uint r = 0u; r < 4u && !(abs(h) < 1e30); ++r)
		{
			const int d = max(a_stride, 2) << (r + 1u);
			{
				const int2 offsets[4] = { int2(d, 0), int2(-d, 0), int2(0, d), int2(0, -d) };
				[unroll] for (uint k = 0u; k < 4u; ++k)
				{
					const float hk = WaterHeight[clamp(p + offsets[k], int2(0, 0), maxP)];
					if (!(abs(h) < 1e30) && abs(hk) < 1e30)
						h = hk;
				}
			}
		}
	}
	if (!(abs(h) < 1e30))
		return false;
	const float rel = h - C.Params.w;  // the water's height relative to the camera
	if (!(rel < -0.5) || !(D.z < -1e-4))
		return false;
	const float t = rel / D.z;
	if (!(t < a_opaqueDist - max(1.0, 0.002 * a_opaqueDist)))
		return false;
	o_dist = t;
	return true;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int2 p = int2(dtid.xy);
	const bool inside = all(float2(p) < C.RenderSize.xy);
	const uint flags = asuint(C.Params.y);
	uint result = 0u;
	uint traced = 0u;
#if defined(RT_NEW_RULES) && RO_SURFACE_HIT
	bool reflectNoAnswer = false;  // (U1-3)
#endif
	[branch] if (inside)
	{
		const float depth = abs(DepthMask[p]);
		const uint prep = ReflectPrep[p];
		const bool hasSurface = depth > 0.0 && depth < 0.999999;
		const float3 Pd = PositionAt(p, hasSurface ? depth : 0.999999);
		const float distD = length(Pd);
		const float3 D = distD > 0.0 ? Pd / distD : float3(0, 0, -1);  // camera to pixel
		// (53f) Which ray, if any: a water mirror ray (water class), a land ray (the prep's density class), or none.
		bool water = false;
		float waterDist = 0.0;
		[branch] if (flags & kFlagWater)
		{
			const int stride = int(max((flags >> 8) & 0xFu, 1u));
			[branch] if (all((p % stride) == (stride >> 1)))
				water = WaterOrigin(p, D, hasSurface ? distD : 1e30, stride, (flags & kFlagWaterFill) != 0u, waterDist);
		}
		const uint landClass = prep >> 30;
		[branch] if (water || (landClass != 0u && hasSurface))
		{
			float3 origin;
			float3 R;
			float3 Ng;
			float dist;
			float roughness = 0.0;
			uint confidence = 7u;
			float tMax = C.Params.z;
			uint budget = 16u;
			[branch] if (water)
			{
				// (53f) One deterministic mirror ray off the flat water surface (Water.hlsl's ripples stay its own uv offset).
				Ng = float3(0.0, 0.0, 1.0);
				dist = waterDist;
				R = reflect(D, Ng);
#if RO_NEW_PATH  // (A2) RayOriginTable.hlsli
				origin = RayOriginScene(D * waterDist, Ng, (flags & kFlagRayStart) != 0u ? RayOriginDepthError(dist, length(PositionAt(p, 0.0))) : RayOriginOldBias(C.Bias.x, C.Bias.y, dist));
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
				origin = D * waterDist + Ng * ((flags & kFlagRayStart) != 0u ? RayOriginDepthError(dist, length(PositionAt(p, 0.0))) : C.Bias.x + C.Bias.y * dist);
#endif
				tMax = C.Params.z * 2.0;
			}
			else
			{
				const float3 P = Pd;
				dist = distD;
				// This frame's depth normal (the ray start's offset, as the other traces).
				const int2 maxP = int2(C.RenderSize.xy) - 1;
				const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
				const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
				const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
#if RO_NEW_PATH
				Ng = RtDepthNormal(P, depth, dl, dr, du, dd, PositionAt(pl, dl), PositionAt(pr, dr), PositionAt(pu, du), PositionAt(pd, dd), -D, kRtNormalFlip);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule production variants: the former lines (spec-r1-r2 A13), deleted with the old arm
				const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - PositionAt(pl, dl) : PositionAt(pr, dr) - P;
				const float3 dy = abs(du - depth) < abs(dd - depth) ? P - PositionAt(pu, du) : PositionAt(pd, dd) - P;
				Ng = cross(dy, dx);
				const float nLen = length(Ng);
				Ng = nLen > 1e-12 ? Ng / nLen : -D;
				if (dot(Ng, D) > 0.0)
					Ng = -Ng;
#endif
				// Last frame's smooth normal and roughness (AONormalPrepCS RT_REFLECT): 11 + 11 bits octahedral (0..1 = -1..1), 6 bits
				// roughness, (53f) 2 bits confidence (0..3), 2 bits density class.
#if RO_NEW_PATH
				float3 N = OctDecodeUnorm11(prep);  // (A2) Common/OctNormal.hlsli
#else
				const float2 e = float2(prep & 0x7FFu, (prep >> 11) & 0x7FFu) / 2047.0 * 2.0 - 1.0;
				float3 N = OctDecode(e);
#endif
				if (HR_Reject(0.0, 1.0, N, Ng, kHRReflectStale))  // (stage C) the one test
					N = Ng;  // a normal that disagrees with the surface (stale, wrong reprojection): the facet
				roughness = float((prep >> 22) & 0x3Fu) / 63.0;
				confidence = (((prep >> 28) & 0x3u) * 7u + 1u) / 3u;  // 0 / 2 / 5 / 7 (the record keeps 3 bits)
				R = reflect(D, N);
				[branch] if (roughness >= 0.001)
				{
					// The GGX half vector around N (a basis built from N; any rotation about N is as good for one isotropic sample).
					const float3 helper = abs(N.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
					const float3 T = normalize(cross(helper, N));
					const float3 B = cross(N, T);
					const uint frame = uint(C.Params.x);
					// (53f) The random numbers on the traced pixels' own dense grid: every pixel (class 1), one per column pair of a row
					// (class 2, the checkerboard), one per 2x2 block (class 3); evenly spread over exactly the pixels that trace.
					const float2 g = float2(landClass == 2u ? int2(p.x >> 1, p.y) : (landClass == 3u ? (p >> 1) : p));
					const float a = IGN(g + float2(23.0, 71.0));
					const float b = IGN(g.yx + float2(47.0, 13.0));
					const float2 E = frac(float2(a, b) + float(frame % 1024u) * float2(0.7548776662, 0.5698402910));
					const float r2 = roughness * roughness;
					const float3 H = ImportanceSampleGGX(E, r2 * r2);
					const float3 Rg = reflect(D, normalize(T * H.x + B * H.y + N * H.z));
					if (dot(Rg, Ng) > 0.0)
						R = Rg;
				}
				R = normalize(R);
#if RO_NEW_PATH  // (A2) RayOriginTable.hlsli
				origin = RayOriginScene(P, Ng, (flags & kFlagRayStart) != 0u ? RayOriginDepthError(dist, length(PositionAt(p, 0.0))) : RayOriginOldBias(C.Bias.x, C.Bias.y, dist));
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
				origin = P + Ng * ((flags & kFlagRayStart) != 0u ? RayOriginDepthError(dist, length(PositionAt(p, 0.0))) : C.Bias.x + C.Bias.y * dist);
#endif
				// (48d) Rough Rays: Leaves Solid: the cut-out budget and the range fall smoothly with the roughness (no hard step).
				[branch] if (flags & kFlagRoughSolid)
				{
					budget = uint(round(16.0 * (1.0 - smoothstep(0.35, 0.5, roughness))));
					tMax *= lerp(1.0, 0.3, smoothstep(0.4, 0.9, roughness));
				}
				// (53k) Leaves solid from roughness 0.25 (smoothly over 0.2 - 0.25).
				[branch] if (flags & kFlagRoughSolid25)
					budget = min(budget, uint(round(16.0 * (1.0 - smoothstep(0.2, 0.25, roughness)))));
			}
			if (flags & kFlagLeavesSolid)
				budget = 0u;  // (53f) "Leaves See-through" off
			// (53k) Max Distance: the land / water limit (a miss within it is range end, below).
			const float fullRange = water ? C.Params.z * 2.0 : C.Params.z;
			[branch] if (flags & kFlagRangeLimit)
			{
				const uint limits = asuint(C.Bias.w);
				tMax = min(tMax, float(water ? (limits >> 16) : (limits & 0xFFFFu)));
			}
			const bool shortened = tMax < fullRange * 0.999 && (!water || (flags & kFlagRangeLimit));  // water: 53j never shortened
			const float footprint = dist * 2.0 * C.RenderSize.w;
#if defined(RT_NEW_RULES) && RO_SURFACE_HIT
			// (U1-2 / U1-3) The receiving surface's entry (SurfaceHitAt) is asked BEFORE any ray, where the character table's arm below takes its
			// receiver (the same condition: One Start, the new start, a land pixel, characters, the table, inside a character's bounds; with the
			// table on and no water "characters" is kFlagCharacters alone): a pixel without an answer traces nothing. The view model (R2, its own
			// handling: the marks, first person, near, its ray through the player's bounds) whose surface the entry missed (kSurfMissed, the entry's
			// verdict alone) is a world pixel, as before.
			const bool naViewModel = (flags & kFlagCharTable) != 0u && !water && dist < kRoFirstPersonNear && (flags & (kFlagFirstPerson | kFlagActorMarks)) == (kFlagFirstPerson | kFlagActorMarks) &&
			                         (asuint(DepthMask[p]) & 3u) != 0u && SphereOnSegment(Pd, R, 0.0, C.Spheres[0]);
			const bool naAsked = (flags & kFlagOneStart) != 0u && (flags & kFlagRayStart) != 0u && !water && (flags & kFlagCharacters) != 0u && (flags & kFlagCharTable) != 0u &&
			                     (RayOriginInBounds(Pd, C.Spheres[0]) || RayOriginInBounds(Pd, C.Spheres[1]));
			SurfaceHit naHit = SurfaceHitNone();
			[branch] if (naAsked)
			{
				SurfaceProbeNotes notes;
				uint recvRays = 0u;
				naHit = SurfaceHitAt(SURFACE_PIXEL_AT(p, depth), (flags & kFlagFirstPerson) != 0u, (flags & kFlagActorMarks) != 0u, 0.0, notes,
					recvRays);  // the pixel as every pass sees it
			}
			// (U2) The segment's arm (New Rules: Ray Start, One Start in Every Pass, Character Table): the pixel's receiving surface for the ray segment
			// (RayOriginTable.hlsli RaySegmentOf) -- the water surface, a land pixel's depth point and normal, or the entry's record -- and NO ANSWER is its
			// valid bit. The reflection ray and the character ray start from its segment (with their own direction and range: contract U2, the
			// reflections take the receiving surface, the start and the TMin only).
			const bool reflSegArm = (flags & (kFlagRayStart | kFlagOneStart | kFlagCharTable)) == (kFlagRayStart | kFlagOneStart | kFlagCharTable);
			g_roSegArm = reflSegArm;
			const float reflDepthErr = RayOriginDepthError(dist, length(PositionAt(p, 0.0)));
			RaySurface reflSurf = RaySurfaceOf(naHit, RaySurfaceKindOf(naHit, naViewModel && naHit.reason == kSurfMissed), naHit.position, Pd, Ng, reflDepthErr);
			if (water)
				reflSurf = RaySurfaceMake(D * waterDist, float3(0.0, 0.0, 1.0), reflDepthErr, kRaySurfOpaque);  // the water surface
			RaySegment reflSeg = (RaySegment)0;  // made in the segment's arm only (a switched-off arm makes no segment)
			[branch] if (reflSegArm)
			{
				reflSeg = RaySegmentOf(reflSurf, RayTargetToward(R, tMax));
				origin = reflSeg.origin;
			}
			// (U2-3) No answer: no valid receiving surface, or no valid segment (a non-finite start or direction): no ray, the no-answer code.
			reflectNoAnswer = reflSegArm && (!RaySurfaceValid(reflSurf) || reflSeg.state == kRaySegNone);
			[branch] if (!reflectNoAnswer)
			{
#endif
			uint type = kHitMiss;
			float tHit = tMax;
			const uint sceneMask = kSceneMask | ((flags & kFlagTerrain) ? kTerrainMask : 0u);
#if defined(RT_MATERIAL)
			uint surf0 = 0u, surf1 = kMatNone, vertexColor = 0u;
#	if defined(RT_NEW_RULES) && RO_SURFACE_HIT
			ClosestHit(origin, R, reflSegArm ? reflSeg.tMin : 0.0, tMax, sceneMask, footprint, budget, type, tHit, surf0, surf1, vertexColor);  // (U2-2) the segment's TMin in its arm
#	else
			ClosestHit(origin, R, 0.0, tMax, sceneMask, footprint, budget, type, tHit, surf0, surf1, vertexColor);
#	endif
#else
#	if defined(RT_NEW_RULES) && RO_SURFACE_HIT
			ClosestHit(origin, R, reflSegArm ? reflSeg.tMin : 0.0, tMax, sceneMask, footprint, budget, type, tHit);  // (U2-2) the segment's TMin in its arm
#	else
			ClosestHit(origin, R, 0.0, tMax, sceneMask, footprint, budget, type, tHit);
#	endif
#endif
			// Characters: (53f) the player only when allowed (first person: "Show Yourself"); in first person never for land pixels near the
			// camera (it sits inside the body); water rays start on the water.
			const bool noPlayer = (flags & kFlagNoPlayer) != 0u;
			const bool charTable = (flags & kFlagCharTable) != 0u;  // (R2)
#if defined(RT_NEW_RULES) && RO_SURFACE_HIT
			const bool viewModel = naViewModel;  // (U1-3) computed once above (the entry is asked before any ray)
#else
			const bool viewModel = charTable && !water && dist < kRoFirstPersonNear && (flags & (kFlagFirstPerson | kFlagActorMarks)) == (kFlagFirstPerson | kFlagActorMarks) && (asuint(DepthMask[p]) & 3u) != 0u &&
			                       SphereOnSegment(Pd, R, 0.0, C.Spheres[0]);  // the view model sits in the camera: inside the player's bounds
#endif
			const uint characterMask = (noPlayer || viewModel) ? kNpcMask : kCharacterMasks;
			const bool characters = (flags & kFlagCharacters) && (water || charTable || !((flags & kFlagFirstPerson) && dist < kRoFirstPersonNear));
			// (R1) A land pixel that may lie on a character keeps the old start and TMin for the character query.
			const bool ownMesh = (flags & kFlagRayStart) != 0u && !water && (SphereOnSegment(origin, R, 0.0, C.Spheres[0]) || SphereOnSegment(origin, R, 0.0, C.Spheres[1]));
#if RO_NEW_PATH  // (A2) RayOriginTable.hlsli (One Start off: the old rules' row, spec-r1-r2 A5)
			const float3 charOrigin = ownMesh ? RayOriginScene(Pd, Ng, RayOriginOldBias(C.Bias.x, C.Bias.y, dist)) : origin;
#else  // the old-rule production variants (spec-r1-r2 A13), deleted with the old arm
			const float3 charOrigin = ownMesh ? Pd + Ng * (C.Bias.x + C.Bias.y * dist) : origin;
#endif
#if defined(RT_NEW_RULES)
			// (A2, kFlagOneStart) RayOrigin.hlsli's receiver start for the pixels the old start kept (ownMesh).
			float3 charOriginA = charOrigin;
			float charTMinA = ((flags & kFlagRayStart) != 0u && !ownMesh) ? RayOriginCharTMin(kRoRecvWorld) : RayOriginOldCharTMin(C.Bias.z);  // (A2) RayOriginTable.hlsli; Bias.z: the old rules' TMin (One Start off)
			uint3 recvId = 0xFFFFFFFFu;
#	if RO_SURFACE_HIT
			// (U1-2) With the character table the receiver is the entry's (SurfaceHitAt, asked above before any ray): the same surface the sun and
			// the lamps start from (asked inside the same bounds, with the receiver's own mask: the hidden first-person body is never one).
			// (U1-3) A pixel without an answer never comes here (it traced nothing); the view model (R2) is a world pixel: no TMin stands in for a
			// missing surface. Table off: the former probe below, as it was (contract E2).
			[branch] if (naAsked)
			{
				g_roDepthErr = RayOriginDepthError(dist, length(PositionAt(p, 0.0)));
				const SurfaceHit h = naHit;
				recvId = h.valid ? uint3(h.inst, h.geom, h.prim) : uint3(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
			}
			[branch] if (reflSegArm)
			{
				charOriginA = reflSeg.origin;  // (U2) the character ray from the same segment, its TMin
				charTMinA = reflSeg.tMin;
			}
			[branch] if ((flags & kFlagOneStart) != 0u && ownMesh && characters && !charTable)
#	else
			[branch] if ((flags & kFlagOneStart) != 0u && ownMesh && characters)
#	endif
			{
				g_roDepthErr = RayOriginDepthError(dist, length(PositionAt(p, 0.0)));
				const float err = RayOriginTracedError(dist);
				const float tol = RayOriginReceiverTolerance(dist, charTable);
				uint recvOwner;
				bool recvFront;
				float3 recvHit;
				const bool found = ReflectReceiverProbe(RayOriginAlong(Pd, -D, kRoProbeReach), D, tol, footprint, characterMask, recvOwner, recvFront, recvHit) ||
				                   ReflectReceiverProbe(RayOriginAlong(Pd, Ng, kRoProbeReach), -Ng, tol, footprint, characterMask, recvOwner, recvFront, recvHit);
				const bool marked = (flags & kFlagActorMarks) != 0u && (asuint(DepthMask[p]) & 3u) != 0u;
				charOriginA = found ? RayOriginProbeHit(recvHit, Ng, err) : origin;
				charTMinA = RayOriginCharTMin((!found && marked) ? kRoRecvMissed : (found ? kRoRecvFlat : kRoRecvWorld));
				recvId = found ? g_roRecvId : uint3(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu);
			}
#endif
			[branch] if (characters && ((!noPlayer && SphereOnSegment(origin, R, tHit, C.Spheres[0])) || SphereOnSegment(origin, R, tHit, C.Spheres[1])))
			{
#if defined(RT_NEW_RULES)
				// (A2) The new rules' character ray: the start and TMin above, the receiving triangle excluded by its id (none outside kFlagOneStart:
				// then this is the old query's answer -- the same opaque closest hit).
				uint3 cId;
				float2 cBary;
				float cT;
				if (ReflectCharacterHit(charOriginA, R, charTMinA, tHit, characterMask, recvId, cId, cBary, cT)) {
					type = kHitCharacter;
					tHit = cT;
#	if defined(RT_MATERIAL)
					vertexColor = 0u;  // (53o) characters: no vertex colour
					CharacterSurfaceRecord(cId.x, cId.y, cId.z, cBary, R, surf0, surf1);  // (48g)
					[branch] if (flags & kFlagCharNormal)
					{
						const float2 h = -R.xy;
						const float3 nc = dot(h, h) > 1e-6 ? normalize(float3(normalize(h), -0.25 * R.z)) : -R;
						surf1 = (surf1 & 0xFFFFu) | (OctEncode8(nc) << 16);  // (53p)
					}
#	endif
				}
#else
				RayDesc ray;
				ray.Origin = charOrigin;
				ray.Direction = R;
				ray.TMin = ((flags & kFlagRayStart) != 0u && !ownMesh) ? RayOriginCharTMin(kRoRecvWorld) : RayOriginOldCharTMin(C.Bias.z);
				ray.TMax = tHit;
				RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
				q.TraceRayInline(Scene, RAY_FLAG_NONE, characterMask, ray);
				RL_COVER_EVENT(18u, 0u);
				q.Proceed();
				RL_COVER_COMMIT(q, 18u);
				if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
					type = kHitCharacter;
					tHit = q.CommittedRayT();
#if defined(RT_MATERIAL)
					vertexColor = 0u;  // (53o) characters: no vertex colour
					// (48g) The shape's texcoords and material (no attributes: kMatCharacter as in 48f).
					CharacterSurfaceRecord(q.CommittedInstanceIndex(), q.CommittedGeometryIndex(), q.CommittedPrimitiveIndex(), q.CommittedTriangleBarycentrics(), R,
						surf0, surf1);
					[branch] if (flags & kFlagCharNormal)
					{
						const float2 h = -R.xy;
						const float3 nc = dot(h, h) > 1e-6 ? normalize(float3(normalize(h), -0.25 * R.z)) : -R;
						surf1 = (surf1 & 0xFFFFu) | (OctEncode8(nc) << 16);  // (53p)
					}
#endif
				}
#endif
			}
			if (type == kHitMiss && shortened)
				type = kHitRangeEnd;  // (48d) nothing within the shortened range: unknown, not the sky
			const float distance = (type == kHitMiss || type == kHitRangeEnd) ? 0.0 : min(tHit, 65000.0);
			result = kTraced | type | (min(confidence, 7u) << 3) | (f32tof16(distance) << 16) | (water ? kWaterRecord : 0u);
#if defined(RT_MATERIAL)
			if ((flags & kFlagVertexColor) && type != kHitMiss && type != kHitRangeEnd)
				result |= vertexColor;  // (53o)
			// (48g) Sun visibility at the hit (the shading pass's direct sun): only where the hit's face turns towards the sun; bit 9 = tested,
			// bit 8 = lit (facing and nothing in the way). Characters: their record's normal faces the ray.
			RL_UNANSWERED_ADD(1u, (!(C.Sun.w > 0.5) && type != kHitMiss && type != kHitRangeEnd) ? 1u : 0u);  // (S3.1a) N14 sun
			[branch] if (C.Sun.w > 0.5 && type != kHitMiss && type != kHitRangeEnd)
			{
				const float3 n = OctDecodeUnorm8(surf1 >> 16);
				const float3 L = C.Sun.xyz;
				// (R2) Characters shadow the scene at a hit. A hit on a character: its record's normal is not its surface's (48g, 53p), so it stays as it was (F1).
				const uint sunMask = sceneMask | ((charTable && (flags & kFlagCharacters) != 0u && type != kHitCharacter) ? (noPlayer ? kNpcMask : kCharacterMasks) : 0u);
				result |= kSunTested;
#	if defined(RT_NEW_RULES) && RO_SURFACE_HIT
				[branch] if (reflSegArm)  // (U2) the segment's arm: the hit's sun ray from its segment (the rules: as below)
				{
#		if defined(RT_ALPHA)
					const bool leafSeg = (flags & kFlagSunAlpha) && type == kHitCutout;
					const bool alphaSeg = leafSeg || (flags & kFlagSunAlphaAll) != 0u;
#		else
					const bool leafSeg = false, alphaSeg = false;
#		endif
					[branch] if (leafSeg || dot(n, L) > 0.0)
					{
						const RaySegment sunSeg = RaySegmentOf(ReflectHitSurface(origin + R * tHit, n, dist + tHit, leafSeg), RayTargetToward(L, C.Params.z * 4.0));
						bool sunLit = sunSeg.state == kRaySegLit;
						[branch] if (sunSeg.state == kRaySegEmit)
						{
#		if defined(RT_ALPHA)
							[branch] if (alphaSeg)
								sunLit = SunVisibleAlphaSeg(sunSeg, sunMask, footprint + tHit * 0.002, leafSeg ? budget : max(budget, 8u));
							else
								sunLit = SunVisibleSeg(sunSeg, sunMask);
#		else
							sunLit = SunVisibleSeg(sunSeg, sunMask);
#		endif
						}
						if (sunSeg.state == kRaySegNone)
							result &= ~kSunTested;  // (U2-3) no valid segment: the hit's sun has no answer (not tested)
						if (sunLit)
							result |= kSunLit;
					}
				}
				else
				{
#	endif
#	if defined(RT_ALPHA)
				// (53o) Foliage: a leaf card's sun ray tests the cut-outs on the way (and traces from the far side when it faces away).
				const bool leaf = (flags & kFlagSunAlpha) && type == kHitCutout;
				[branch] if (leaf)
				{
					const float side = dot(n, L) > 0.0 ? 1.0 : -1.0;
					if (LightVisibilityB(kLvReflectSun_Alpha)(origin + R * tHit, n * side, L, dist + tHit, sunMask, footprint + tHit * 0.002, budget))
						result |= kSunLit;
				}
				else if (flags & kFlagSunAlphaAll)
				{
					// (53p) Sun Through Leaves: any other hit's sun ray sees the cut-outs with their holes.
					if (dot(n, L) > 0.0 && LightVisibilityB(kLvReflectSun_Alpha)(origin + R * tHit, n, L, dist + tHit, sunMask, footprint + tHit * 0.002, max(budget, 8u)))
						result |= kSunLit;
				}
				else
				{
#	endif
				[branch] if (dot(n, L) > 0.0)
				{
					if (LightVisibilityB(kLvReflectSun)(origin + R * tHit, n, L, dist + tHit, sunMask))
						result |= kSunLit;
				}
#	if defined(RT_ALPHA)
				}
#	endif
#	if defined(RT_NEW_RULES) && RO_SURFACE_HIT
				}
#	endif
			}
			// (53h) Shadows for Off-screen Hits: one ray to the strongest lamp where it carries enough of the hit's light (bit 11 tested,
			// bit 12 lit). The sun's part in the gate: its raw luminance x N.L, x its ray's answer when traced.
			// (53k) Lamps Only on Smooth Surfaces: rough land pixels' hits get no lamp (ReflectShadeCS reads kRoughRecord), so no lamp ray either.
			const bool roughNoLamps = (flags & kFlagLampsSmooth) && !water && roughness >= 0.3;
			if (roughNoLamps)
				result |= kRoughRecord;
			[branch] if ((flags & kFlagLampRay) && type != kHitMiss && type != kHitRangeEnd && !roughNoLamps)
			{
				const float3 n = OctDecodeUnorm8(surf1 >> 16);
				const float3 hitPos = origin + R * tHit;
				const bool sunKnown = (result & kSunTested) != 0u;
				const float sunTerm = asfloat(Lamps[0].z) * saturate(dot(n, C.Sun.xyz)) * ((sunKnown && !(result & kSunLit)) ? 0.0 : 1.0);
				float3 toLamp;
				float lampDist;
#if defined(RL_UNANSWERED_ON)
				g_lvLampsLit = 0u;
#endif
				[branch] if (StrongestLamp(hitPos, n, sunTerm, flags, toLamp, lampDist))
				{
					result |= kLampTested;
#	if defined(RT_NEW_RULES) && RO_SURFACE_HIT
					[branch] if (reflSegArm)  // (U2) the segment's arm: to the lamp's point, its fixture clearance (24 units + 3 % of the lamp's distance, as before)
					{
						const RaySegment lampSeg = RaySegmentOf(ReflectHitSurface(hitPos, n, dist + tHit, false), RayTargetLamp(hitPos + toLamp, 24.0 + 0.03 * lampDist, 1.0));
						bool lampLit = lampSeg.state == kRaySegLit;
						[branch] if (lampSeg.state == kRaySegEmit)
						{
							lampLit = LampVisibleSeg(lampSeg, sceneMask);
						}
						if (lampSeg.state == kRaySegNone)
							result &= ~kLampTested;  // (U2-3) no valid segment: the lamp has no answer (not tested)
						if (lampLit)
							result |= kLampLit;
					}
					else
#	endif
					if (LightVisibilityB(kLvReflectLamp)(hitPos, n, toLamp, lampDist, dist + tHit, sceneMask))
						result |= kLampLit;
				}
#if defined(RL_UNANSWERED_ON)
				RL_UNANSWERED_ADD(0u, (result & kLampTested) ? (g_lvLampsLit > 0u ? g_lvLampsLit - 1u : 0u) : g_lvLampsLit);  // (S3.1a) N14 lamps
#endif
			}
#endif
			traced = 1u;
			// (48d) The direction word: what the gap fill reads (its hit point, the lobe check, the miss lookup).
			const uint2 o = uint2(round(saturate(OctEncode(R) * 0.5 + 0.5) * 65535.0));
			ReflectDir[p] = o.x | (o.y << 16);
#if defined(RT_MATERIAL)
			if (type == kHitMiss || type == kHitRangeEnd) {
				surf0 = 0u;
				surf1 = kMatNone;
			}
			ReflectSurf0[p] = surf0;
			ReflectSurf1[p] = surf1;
#endif
#if defined(RT_NEW_RULES) && RO_SURFACE_HIT
			}
			else
			{
				result = kReflectNoAnswer;  // (U1-3) no ray: the record says the receiving surface is not known
			}
#endif
		}
		ReflectOut[p] = result;
	}
	const uint waveTraced = WaveActiveSum(traced);
	if (WaveIsFirstLane() && waveTraced > 0u) {
		uint previous;
		RayCounter.InterlockedAdd(0, waveTraced, previous);
	}
#if defined(RT_NEW_RULES) && RO_SURFACE_HIT
	const uint waveNoAnswer = WaveActiveCountBits(reflectNoAnswer);  // (U1-3) the diagnostics' count
	if (WaveIsFirstLane() && waveNoAnswer > 0u) {
		uint previousNoAnswer;
		RayCounter.InterlockedAdd(kReflectNoAnswerWord * 4u, waveNoAnswer, previousNoAnswer);
	}
	RO_SEG_COUNTERS_FLUSH(RayCounter, 10u);  // (U2-3) RayCounter words 10 - 14: the ray segment's counters (Backend kReflectSegWord)
#endif
}
