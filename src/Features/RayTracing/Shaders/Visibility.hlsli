// (53ac) The Visibility rule library: one set of character / surface rules for every RT light path that sees characters (TracePointLightsCS:
// slots, remainder ray, window beams and aimed fills; TraceShadowsCS: the sun). First step of the architecture review's Visibility service
// (reviews/architecture-rt-2026-12.md). Audit: reviews/audit-rt-visibility-rules-2026-12.md; spec: specs/spec-batch53ac.md.
//
// What lives here:
//   - the receiving character (BodyRecv), made from the receiving surface's entry (SurfaceHit.hlsli SurfaceHitAt; ReceiverAt);
//   - the character query (CharacterTable): every candidate decided by its cell of the character table;
//   - the cut-out and layer rules (hair density, own clothing coverage, the alpha material rule).
//
// The includer declares before including: RaytracingAccelerationStructure Scene; ByteAddressBuffer CharSurface / CharSurfaceTable (the
// scene's character surface records and table, Backend kDynPointCharSurf / kDynPointCharTable); with RT_ALPHA: bool RL_AlphaBlocks(id, primitive,
// bary, footprint) and kAlphaCandidateBudget, (53af / 53al) bool RL_AlphaCoverage(id, primitive, bary, footprint, noFloor, out alpha, out flags);
// the DBG_CAND hook (an empty macro outside the debug variants).

// (A2) The one ray start's table (RayOriginTable.hlsli): its constants (the receiver kinds) are this library's too.
#include "RayOriginTable.hlsli"

static const uint kBodyKeyUnknown = 0xFFFFFFFFu;
static const uint kBodyFrontKnown = 0x40000000u;   // receiver code bits above the 24-bit key: the outer side's front-face value is known
static const uint kBodyOuterFront = 0x80000000u;   //   ... and is true

// The character query's rule flags (CharacterTable a_rules).
static const uint kVisClosest = 4u;  // closest-hit traversal (the sun's SIGMA blocker distance); off: the first blocking hit ends the ray
//   kVisHairStoch  C. Partial transmission: an own hair hit blocks when its coverage alpha x scale x vertex alpha exceeds a uniform random
//                     number xi (per pixel, ray, layer and frame) -- stochastic transparency (Enderton et al. 2010), the expected visibility
//                     Prod(1 - alpha_i) that the denoisers average -- instead of the binary threshold. Coverage below the shape's raster alpha
//                     test (what the picture never draws) still passes.
static const uint kVisHairStoch = 32u;
// (53af) AlphaInfo.Flags (Backend kAlphaFlag*): bit 0 hair class, bit 1 the raster test is "greater" (else greater-or-equal), bits 8 - 15 the
// raster alpha test threshold (0 - 255, NiAlphaProperty).
static const uint kAlphaFlagHair = 1u;
static const uint kAlphaFlagGreater = 2u;
static const uint kAlphaFlagCharacter = 4u;  // (53az) a character's cut-out (Backend kAlphaFlagCharacter; world records never have it)
// (53az) The cut-out policy bits and counters (functions below, under RT_ALPHA: VisBudgetBlocks / VisUnreadableBlocks).
static const uint kVisAzBudget = 1u;
static const uint kVisAzUnreadable = 2u;
static const float kVisUnreadableHair = 0.5;
static uint g_visAz = 0u;
static uint g_visCntUnreadable = 0u;
static bool g_visRayBudget = false;

// (53af) C.: the per-pixel seed (set once in main) and the random number of one own-hair candidate: a PCG hash chain (Jarzynski / Olano 2020,
// the 50e white-noise hash) of the pixel, the frame, the ray (its direction bits: distinct for every slot / disc sample / sun ray, and the
// same in the diagnostics variant) and the candidate (alpha record, primitive) -- independent of the light-sample numbers (own salt).
static uint g_visPixelSeed = 0u;
uint VisHash(uint a_v)
{
	const uint state = a_v * 747796405u + 2891336453u;
	const uint word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
	return (word >> 22u) ^ word;
}
void VisSetPixelSeed(uint2 a_p, uint a_frame)
{
	g_visPixelSeed = VisHash(a_p.x ^ VisHash(a_p.y ^ VisHash(a_frame ^ 0x3C6EF372u)));
}
float VisXi(float3 a_dir, uint a_id, uint a_prim)
{
	const uint ray = VisHash(g_visPixelSeed ^ VisHash(asuint(a_dir.x) ^ VisHash(asuint(a_dir.y) ^ VisHash(asuint(a_dir.z) ^ 0xA54FF53Au))));
	return float(VisHash(ray ^ VisHash(a_id * 0x9E3779B9u ^ a_prim)) >> 8u) * (1.0 / 16777216.0);
}

// (53al) Partial occlusion by thin see-through layers; set once per pixel in the includer's main (with the pixel seed), each off = a16af90db:
//   g_visHairDensity  Hair Shadow Density (>= 0: on, the density 0 - 1; < 0: off). Precedent: Unreal Engine groom "Hair Shadow Density"
//                     (FHairShadowSettings::HairShadowDensity, a unitless scale of the hair's opacity in its shadow / transmittance pass);
//                     its default 1 is ours: at 1 an own hair layer behaves exactly as 53af C.
//   g_visClothCov     Own Clothing Cut-outs: Average Coverage (VisClothBlocks).
//   g_visConePerT     the current ray's footprint growth per unit of t (the light's cone; set by the caller before its character ray).
//   g_visPixelFootprint the sun's pixel footprint for VisClothBlocks (its own footprint0 is camera independent with kFlagAlphaFootprint).
static float g_visHairDensity = -1.0;
static bool g_visClothCov = false;
static float g_visConePerT = 0.0;
// (53ax) "Own Clothing Cut-outs: Shadow Strength": the fraction of the prefiltered coverage that blocks (VisClothBlocks; 1 = 53al).
static float g_visClothStrength = 1.0;
// (53ax) Deterministic transmittance (point lights and the hair pass; Clothing and Hair Shadows: Stochastic (Old) off): while g_visTransmit is
// set (only around one light sample's rays: TracePointLightsCS SlotRay, TraceHairCS's slot / sun rays) the coverage candidates -- own clothing
// (VisClothBlocks), hair under Hair Shadow Density (VisDensityBlocks) and own hair under Partial Transmission (VisOwnCutBlocks) -- no longer
// block with probability f (the per-ray coin flip that left 0 / 1 noise under a sheer bodysuit) but multiply the sample's transmittance by
// 1 - f and let the ray go on: the expected value of the coin flip, without its variance. Precedent: DXR any-hit translucent shadows (the
// any-hit shader scales the payload's transmittance and calls IgnoreHit; NO_DUPLICATE_ANYHIT_INVOCATION on the cut-out character geometry,
// BackendSkin), Cycles' transparent shadows (shadow_transparency accumulated over the transparent intersections). Opaque hits still end the
// ray; a transmittance below kVisTransOpaque counts as opaque (the candidate commits). The caller reads g_visTrans after the ray(s).
static bool g_visTransmit = false;
static float g_visTrans = 1.0;
static const float kVisTransOpaque = 1.0 / 512.0;
/// (53ax) One coverage candidate under g_visTransmit: true = the ray's light is used up (block as an opaque hit).
bool VisTransmitThrough(float a_block)
{
	g_visTrans *= 1.0 - saturate(a_block);
	return g_visTrans < kVisTransOpaque;
}
static float g_visPixelFootprint = 0.0;  // (53al) the sun: the pixel's footprint at the receiver (the points pass theirs)
// (53ay) "Own Body Shadows: 53ay Rules" (one master switch; each bit its own sub-switch; 0 = 53ax exactly). Set once per pixel by the includer's
// main (the point trace and the sun: Params.y >> 10). Precedents per rule:
//   kVisAyHorizon     Smooth Surface Decides Near the Skin (Hanika): the receiver's own body is judged against the smooth surface the shading uses
//                     (the interpolated vertex normal Ns at the Hanika-lifted start, Hanika 2021 / RTG II ch. 4). A sample below the smooth tangent
//                     plane (Ns . dir < 0) is blocked by the smooth body itself, with no ray -- the horizon clip of an area light (Heitz et al. 2016
//                     LTC: the polygon clipped to the horizon; per emitter sample here, so the denoisers see the fraction of the disc above the
//                     horizon): the terminator follows Ns, a smooth line, instead of the coarse facets' columns (the comb on vertical limbs under a
//                     grazing light). Above it the own-body ray runs from the smooth start as 53v (TMin 0, the receiving triangle skipped by its
//                     id), facet-scale same-sheet hits released as 53ai (the near release, now sound because of kVisAyExit). Replaces the 53ac
//                     "below the smooth surface, tested anyway" gate (callers treat every sample as tested).
//   kVisAyExit        Exit Hits Always Shadow: an own-body hit met from inside (leaving a part of the body) blocks like an entry when it lies past
//                     the facet scale (kRoNearReleaseT) -- any opaque crossing blocks, there is no facing-weighted discount (53r / 53t, which let
//                     the PL_Embers / under-breast light through after the entry was released). Inside the facet scale it is the receiver's own
//                     sheet (a start inside an overlapping mesh: the feet over the body) and does not count.
//   kVisAySelfId      Self by Triangle, Not Distance: a receiver whose probe found its triangle but no smooth record gets a flat start (the probe
//                     hit + the depth normal x kBodySmoothEps, smooth = 2) instead of the character TMin, so its own body is tested like
//                     everyone else's from the surface with only the receiving triangle excluded (Waechter & Binder, RTG ch. 6: a small
//                     scale-aware offset plus self-exclusion by primitive id).
//   kVisAyProbeWindow Body Probe: Only at the Pixel: the receiver probe's query covers [kBodyProbe - tol, kBodyProbe + tol] only, so a nearer part
//                     (the breast above a fold) cannot be the closest hit and fail the probe (the probe then fell back to the old rules).
//   kVisAyThisFrame   Receiver Found This Frame: inside a character's bounds the probe decides who the receiver is this frame where last frame's
//                     reprojected skin mark is missing (movement start, fast turns, hair edges) -- a same-frame visibility identity (UE5's
//                     visibility buffer / Frostbite's stencil ids), not a one-frame-old mask. Callers: TracePointLightsCS / TraceShadowsCS main.
static const uint kVisAyHorizon = 1u;
static const uint kVisAyExit = 2u;
static const uint kVisAySelfId = 4u;
static const uint kVisAyProbeWindow = 8u;
static const uint kVisAyThisFrame = 16u;
static uint g_visAy = 0u;

#if defined(RT_ALPHA)
/// (53af) B.: the alpha record is hair class.
bool VisIsHair(uint a_id)
{
	return a_id != 0u && (AlphaInfos[a_id - 1u].Flags & kAlphaFlagHair) != 0u;
}


// (53az) Cut-out policy switches (the rules word's bits 5 - 6: g_visAy >> 5; set by the includer's main with g_visAy):
//   kVisAzBudget      "Cut-outs: No Solid Cards Past the Layer Limit": past kAlphaCandidateBudget rejected cut-out candidates a CHARACTER cut-out no
//                     longer blocks as solid (the next candidate in traversal order -- not the nearest -- used to stop the whole ray, so one
//                     arbitrary hair triangle cast its full, straight-edged shape: the plates on dense hair). It keeps being evaluated at its
//                     prefiltered average coverage (the record's coarsest mip x vertex alpha: one cheap fetch, Williams 1983), resolved as the
//                     ray's other coverage candidates are: multiplied into the transmittance (g_visTransmit, 53ax) or by stochastic transparency
//                     (Enderton et al. 2010: block with probability = coverage, the expected transmittance unchanged). The ray still ends on any
//                     opaque hit or once its transmittance is used up, so the cost stays bounded (a few dozen layers at most). World cut-outs
//                     (foliage, window lattices) keep the old rule (solid past the budget).
//   kVisAzUnreadable  "Cut-outs Without Readable Alpha: Partly Transparent": a character cut-out whose record cannot be read at the hit (the
//                     primitive past its record's triangles, a non-finite texcoord) is not a solid plate: hair class blocks kVisUnreadableHair x
//                     Hair Shadow Density, other character cut-outs the clothing Shadow Strength; world records stay solid.
// g_visCntUnreadable / g_visRayBudget: per-thread counts for the status line (RayCounter words 12 - 14).

/// (53az) A character cut-out whose alpha cannot be read here: blocks? (counted; solid unless kVisAzUnreadable and a character record).
bool VisUnreadableBlocks(uint a_id, uint a_prim, float3 a_dir)
{
	g_visCntUnreadable += 1u;
	if ((g_visAz & kVisAzUnreadable) == 0u || a_id == 0u)
		return true;
	const uint flags = AlphaInfos[a_id - 1u].Flags;
	if ((flags & kAlphaFlagCharacter) == 0u)
		return true;  // world cut-outs: solid as before
	const float f = (flags & kAlphaFlagHair) != 0u ? kVisUnreadableHair * (g_visHairDensity >= 0.0 ? g_visHairDensity : 1.0) : g_visClothStrength;
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, f);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(f);
	}
	return f > VisXi(a_dir, a_id, a_prim);
}

/// (53az) A cut-out candidate past the ray's candidate budget: blocks? (old rule: always; kVisAzBudget: character cut-outs at their average coverage).
bool VisBudgetBlocks(uint a_id, uint a_prim, float2 a_bary, float3 a_dir)
{
	if ((g_visAz & kVisAzBudget) == 0u || a_id == 0u)
		return true;
	const uint flags = AlphaInfos[a_id - 1u].Flags;
	if ((flags & kAlphaFlagCharacter) == 0u)
		return true;  // world cut-outs: solid past the budget, as before
	g_visRayBudget = true;
	float alpha;
	uint aflags;
	if (!RL_AlphaCoverage(a_id, a_prim, a_bary, 1.0e6, true, alpha, aflags))
		return VisUnreadableBlocks(a_id, a_prim, a_dir);
	float f = alpha;  // the coarsest mip: the texture's average coverage there, x vertex alpha
	if ((flags & kAlphaFlagHair) != 0u && g_visHairDensity >= 0.0)
		f *= g_visHairDensity;
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, f);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(f);
	}
	return f > VisXi(a_dir, a_id, a_prim);
}

/// (53al) Hair Shadow Density (g_visHairDensity >= 0): a hair-class candidate blocks with probability density x coverage -- every layer of
/// hair a ray crosses lets 1 - density x coverage of the light through, so N layers transmit Prod(1 - d c_i) once the denoiser has averaged the
/// rays (stochastic transparency, Enderton et al. 2010, as 53af C.). The coverage is the one AlphaBlocks tests (texel, mip, vertex alpha); its
/// raster test still applies (what the picture never draws casts nothing). density 1 = 53af C. exactly.
bool VisDensityBlocks(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir)
{
	float alpha;
	uint flags;
	if (!RL_AlphaCoverage(a_id, a_prim, a_bary, a_footprint, false, alpha, flags))
		return VisUnreadableBlocks(a_id, a_prim, a_dir);  // as AlphaBlocks: no readable record / texcoord = solid; (53az) kVisAzUnreadable
	const float xi = VisXi(a_dir, a_id, a_prim);
	const float raster = float((flags >> 8u) & 0xFFu) * (1.0 / 255.0);
	DBG_ALPHA(alpha * g_visHairDensity, max(xi, raster));
	const bool drawn = (flags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, drawn ? alpha * g_visHairDensity : 0.0);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(drawn ? alpha * g_visHairDensity : 0.0);  // (53ax) the expected value of the test below
	}
	return drawn && alpha * g_visHairDensity > xi;
}

/// (53al) Any alpha-tested candidate outside the own-hair caster rule (other actors' hair, the scene's cut-outs): hair-class records under Hair
/// Shadow Density take VisDensityBlocks, everything else the includer's AlphaBlocks (off: AlphaBlocks, a16af90db).
bool VisCutBlocks(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir)
{
	[branch] if (g_visHairDensity >= 0.0 && VisIsHair(a_id))
	{
		return VisDensityBlocks(a_id, a_prim, a_bary, a_footprint, a_dir);
	}
	g_alphaUnread = false;
	const bool solidTest = RL_AlphaBlocks(a_id, a_prim, a_bary, a_footprint);
	return g_alphaUnread ? VisUnreadableBlocks(a_id, a_prim, a_dir) : solidTest;  // (53az) the includer's AlphaBlocks flags an unreadable record
}

/// (53al) Own Clothing Cut-outs: Average Coverage (g_visClothCov): a non-hair cut-out of the receiving character (fishnet, lace) blocks with
/// probability = its coverage prefiltered over the ray's footprint (a_footprint: the pixel's footprint plus the light cone's growth to the
/// hit) -- the mip chain's average alpha is the fraction of the net's area that is thread, i.e. the fraction of a footprint's light it stops
/// (texture prefiltering, Williams 1983; stochastic resolve as above). No raster test and no 256-texel floor: a net's threads are thinner than
/// the floor's texels at a pixel's footprint and their binary hits alias into blotches on the skin. World cut-outs keep the floor (window
/// lattices stay crisp); they never take this path.
bool VisClothBlocks(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir)
{
	float alpha;
	uint flags;
	if (!RL_AlphaCoverage(a_id, a_prim, a_bary, a_footprint, true, alpha, flags))
		return VisUnreadableBlocks(a_id, a_prim, a_dir);  // (53az)
	const float xi = VisXi(a_dir, a_id, a_prim);
	const float block = alpha * g_visClothStrength;  // (53ax) Shadow Strength: the fraction of the coverage that blocks
	DBG_ALPHA(block, xi);
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, block);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(block);  // (53ax) the expected value of the test below
	}
	return block > xi;
}

/// (53af) An own cut-out candidate of the hair-caster rule: blocks? a_stoch (C.): the stochastic test against VisXi (the includer's
/// AlphaCoverage: the same texel / mip / vertex alpha as its AlphaBlocks); else the includer's AlphaBlocks (53ac).
/// (53al) Hair Shadow Density on: hair-class candidates take VisDensityBlocks (C. folded in: density 1 = C.).
bool VisOwnCutBlocks(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir, bool a_stoch)
{
	[branch] if (g_visHairDensity >= 0.0 && VisIsHair(a_id))
	{
		return VisDensityBlocks(a_id, a_prim, a_bary, a_footprint, a_dir);
	}
	[branch] if (!a_stoch)
	{
		g_alphaUnread = false;
		const bool solidTest = RL_AlphaBlocks(a_id, a_prim, a_bary, a_footprint);
		return g_alphaUnread ? VisUnreadableBlocks(a_id, a_prim, a_dir) : solidTest;  // (53az) the includer's AlphaBlocks flags an unreadable record
	}
	float alpha;
	uint flags;
	if (!RL_AlphaCoverage(a_id, a_prim, a_bary, a_footprint, false, alpha, flags))
		return VisUnreadableBlocks(a_id, a_prim, a_dir);  // as AlphaBlocks: no readable record / texcoord = solid; (53az) kVisAzUnreadable
	const float xi = VisXi(a_dir, a_id, a_prim);
	const float raster = float((flags >> 8u) & 0xFFu) * (1.0 / 255.0);
	DBG_ALPHA(alpha, max(xi, raster));
	const bool drawn = (flags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
	[branch] if (g_visTransmit)
	{
#if defined(DBG_PIXEL_REG)
		DbgTransmit(AlphaInfos[a_id - 1u].Flags, drawn ? alpha : 0.0);  // (54e) S0.4 provenance: which layers transmitted (debug variants only)
#endif
		return VisTransmitThrough(drawn ? alpha : 0.0);  // (53ax) the expected value of the test below
	}
	return drawn && alpha > xi;
}

// ---- (R3 / R4, specs\spec-r3-r5.md section 1) The alpha material rule: one cut-out candidate's transmittance by what the game composes. ----
// AlphaInfo.Flags (Backend kAlpha*; written by the Backend only while the record's family is on, else 0 = the old functions above):
//   bits 4 - 5  mode: 1 test only, 2 blend only (or blend with test ALWAYS), 3 test + blend;   bit 3 (with a mode) the dropped hair draw copy;
//   bit 6       a blended garment (status);   bits 16 - 23 opaqueAbove (alpha >= it / 255: opaque, a folded test-only draw copy; 0 none);
//   bits 24 - 31 texel density: round(8 log2(texcoords per unit)) + 128 (0 unknown: kAlphaTextureWorld per texture).
// The texcoord record's last word, bits 24 - 31: the triangle's sheet state (Backend SheetPairing.h): 0 single, 1 one of a front / back pair (counts
// only when met from the facing kSheetCountFront), 2 a duplicate that never counts.
static const uint kAlphaModeMask = 0x30u;
static const uint kAlphaFlagDrop = 8u;  // with a mode: the dropped hair draw copy (Backend kAlphaFlagShadowTwin)
static const uint kSheetPairedState = 1u, kSheetDuplicateState = 2u;
// (tools\sheet_facing_test on the real driver, 4095 of 4095 rays) The reference counts the sheet whose cross(p1 - p0, p2 - p0) points toward the light;
// DXR reports exactly those as back faces. Backend SheetPairing.h kSheetCountFrontFace.
static const bool kSheetCountFront = false;
static const uint kVisLayerMax = 64u;   // counted layers per ray; past them the ray keeps its transmittance (g_visRayBudget counts it)
static const float kVisMateTexels = 2.0;
static const uint kVisLayerSalt = 0x7F4A7C15u;  // the stochastic texture filter's random numbers (own salt and own pixel seed: VisXi's users untouched)
static uint g_visLayerSeed = 0u;
void VisSetLayerSeed(uint2 a_p, uint a_frame)
{
	g_visLayerSeed = VisHash(a_p.x ^ VisHash(a_p.y ^ VisHash(a_frame ^ kVisLayerSalt)));
}
/// Two numbers in [-0.5, 0.5) for this ray and candidate (16 bits each).
float2 VisLayerJitter(float3 a_dir, uint a_id, uint a_prim)
{
	const uint ray = VisHash(g_visLayerSeed ^ VisHash(asuint(a_dir.x) ^ VisHash(asuint(a_dir.y) ^ VisHash(asuint(a_dir.z) ^ kVisLayerSalt))));
	const uint h = VisHash(ray ^ VisHash(a_id * 0x9E3779B9u ^ a_prim));
	return float2(float(h >> 16u), float(h & 0xFFFFu)) * (1.0 / 65536.0) - 0.5;
}
// Set per pixel / ray by the includer: g_visLayersOn (the moded records multiply on this ray: the point trace, the sun's Penumbra and RR routes; off =
// the SIGMA route, where every record keeps the old rules: decision D-10); g_visLayers counts this ray's layers (CharacterTable resets it);
// g_visRecvUv / g_visRecvTexel: the hair receiver's texcoord and texel size (the receiver probe), for the mate exclusion.
static bool g_visLayersOn = false;
static uint g_visLayers = 0u;
static float2 g_visRecvUv = float2(-1.0e6, -1.0e6);
static float g_visRecvTexel = 0.0;

uint VisAlphaMode(uint a_flags)
{
	return (a_flags & kAlphaModeMask) >> 4u;
}

/// The triangle's sheet state (0 when the record cannot be read).
uint VisSheetState(uint a_id, uint a_prim)
{
	const AlphaInfo info = AlphaInfos[a_id - 1u];
	if (a_prim >= info.Triangles)
		return 0u;
	return AlphaUVs[info.UvBase + a_prim * 2u + 1u].y >> 24u;
}

/// The candidate's texcoord (the material's transform applied) and the texture's texel size in texcoords; false: unreadable.
bool VisTexcoordAt(uint a_id, uint a_prim, float2 a_bary, out float2 o_uv, out float o_texel)
{
	o_uv = 0.0;
	o_texel = 0.0;
	const AlphaInfo info = AlphaInfos[a_id - 1u];
	if (a_prim >= info.Triangles)
		return false;
	const uint base = info.UvBase + a_prim * 2u;
	const uint2 c0 = AlphaUVs[base];
	const uint2 c1 = AlphaUVs[base + 1u];
	const float w0 = 1.0 - a_bary.x - a_bary.y;
	o_uv = (UnpackTexcoord(c0.x) * w0 + UnpackTexcoord(c0.y) * a_bary.x + UnpackTexcoord(c1.x) * a_bary.y) * info.UvTransform.zw + info.UvTransform.xy;
	o_texel = (info.Texture & kAlphaFallbackBit) != 0u ? 1.0 / 256.0 : 1.0 / max(info.TextureSize, 1.0);
	return all(isfinite(o_uv));
}

/// The record's texture alpha at a texcoord and level of detail (the 256 x 256 copy layers have 5 levels).
float VisAlphaSample(AlphaInfo a_info, float2 a_uv, float a_lod)
{
	[branch] if (a_info.Texture & kAlphaFallbackBit)
	{
		return AlphaLayers.SampleLevel(AlphaSampler, float3(a_uv, float(a_info.Texture & 0xFFFFu)), min(a_lod, 4.0));
	}
	return AlphaTextures[NonUniformResourceIndex(a_info.Texture)].SampleLevel(AlphaSampler, a_uv, min(a_lod, max(a_info.TextureLevels - 1.0, 0.0))).a;
}

/// (R3 / R4) VisLayerT: the transmittance of one moded cut-out candidate before the user's strength (spec section 1.1). a_footprint: the world size the
/// ray's light covers at the hit (hair: the light's cone; cloth: the receiver's pixel plus the cone).
///   mode 2: 1 - a, a prefiltered over the footprint (1 - a is linear in a: the mip chain is exact for one layer; Williams 1983);
///   modes 1 / 3: stochastic texture filtering (Fajardo, Wronski, Salvi, Pharr 2023: filter after the non-linear step): the texcoord jittered inside the
///   footprint with this ray's own random numbers, the finest level read, then the game's test: failed 1; passed 0 (mode 1) or 1 - a (mode 3).
///   opaqueAbove (a folded test-only draw copy) first: a >= it is opaque. Unreadable record: the texture's coarsest level (its mean alpha), the
///   prefilter's limit, as a blend.
float VisLayerT(uint a_id, uint a_prim, float2 a_bary, float a_footprint, float3 a_dir)
{
	const AlphaInfo info = AlphaInfos[a_id - 1u];
	const uint mode = VisAlphaMode(info.Flags);
	float2 uv;
	float texel;
	float vertexAlpha = 1.0;
	[branch] if (!VisTexcoordAt(a_id, a_prim, a_bary, uv, texel))
	{
		g_visCntUnreadable += 1u;
		const float mean = VisAlphaSample(info, float2(0.5, 0.5), 16.0) * info.AlphaScale;
		return saturate(1.0 - mean);
	}
	{
		const uint corners = AlphaUVs[info.UvBase + a_prim * 2u + 1u].y;
		const float3 ca = float3(uint3(corners, corners >> 8u, corners >> 16u) & 0xFFu) / 255.0;
		vertexAlpha = ca.x * (1.0 - a_bary.x - a_bary.y) + ca.y * a_bary.x + ca.z * a_bary.y;
	}
	const uint densityByte = info.Flags >> 24u;
	const float uvPerUnit = densityByte != 0u ? exp2((float(densityByte) - 128.0) * 0.125) : 1.0 / kAlphaTextureWorld;
	const float footprintUV = max(a_footprint, 0.0) * uvPerUnit;
	float alpha;
	[branch] if (mode == 2u)
	{
		const float size = (info.Texture & kAlphaFallbackBit) != 0u ? 256.0 : max(info.TextureSize, 1.0);
		alpha = VisAlphaSample(info, uv, max(log2(max(size * footprintUV, 1e-6)), 0.0)) * info.AlphaScale * vertexAlpha;
	}
	else
	{
		const float2 jitter = VisLayerJitter(a_dir, a_id, a_prim);
		alpha = VisAlphaSample(info, uv + jitter * footprintUV, 0.0) * info.AlphaScale * vertexAlpha;
	}
	const uint opaqueAbove = (info.Flags >> 16u) & 0xFFu;
	if (opaqueAbove != 0u && alpha >= float(opaqueAbove) * (1.0 / 255.0))
		return 0.0;
	[branch] if (mode != 2u)
	{
		const float raster = float((info.Flags >> 8u) & 0xFFu) * (1.0 / 255.0);
		const bool drawn = (info.Flags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
		if (!drawn)
			return 1.0;
		if (mode == 1u)
			return 0.0;
	}
	return saturate(1.0 - alpha);
}

/// (R3) Is this moded hair candidate counted at all (the dropped draw copy, a duplicate sheet, the sheet facing away, the hair receiver's own mate)?
bool VisLayerCounts(uint a_flags, uint a_id, uint a_prim, float2 a_bary, bool a_front, bool a_receiverMate, float a_t)
{
	if ((a_flags & kAlphaFlagDrop) != 0u)
		return false;
	if ((a_flags & kAlphaFlagHair) == 0u)
		return true;  // garments: every layer counts (spec section 3.2)
	const uint sheet = VisSheetState(a_id, a_prim);
	if (sheet == kSheetDuplicateState)
		return false;
	if (sheet == kSheetPairedState) {
		if (a_front != kSheetCountFront)
			return false;
		float2 uv;
		float texel;
		if (a_receiverMate && a_t <= kRoMateT && VisTexcoordAt(a_id, a_prim, a_bary, uv, texel) &&
			all(abs(uv - g_visRecvUv) <= kVisMateTexels * max(texel, g_visRecvTexel)))
			return false;
	}
	return true;
}
#else
bool VisIsHair(uint a_id)
{
	return true;
}
#endif

// (53v) The receiving character as the receiver probe found it: code (key | kBodyFrontKnown | kBodyOuterFront as 53t; 0 = none; kBodyKeyUnknown
// = not probed yet), its hit triangle (TLAS instance, geometry, primitive) and its smooth start (smooth: 1 made, 0 none; (53ay) 2 the flat start of kVisAySelfId).
struct BodyRecv
{
	uint code;
	uint inst;
	uint geom;
	uint prim;
	uint smooth;
	float3 origin;  // P' + Ns x kBodySmoothEps
	float3 ns;
};

BodyRecv BodyRecvUnknown()
{
	BodyRecv r;
	r.code = kBodyKeyUnknown;
	r.inst = 0u;
	r.geom = 0u;
	r.prim = 0u;
	r.smooth = 0u;
	r.origin = 0.0;
	r.ns = 0.0;
	return r;
}

/// (53ac) The receiver is an opaque character surface whose outer side is known (the own-body rules apply to its rays).
bool BodyRecvOpaque(BodyRecv r)
{
	return r.code != kBodyKeyUnknown && r.code != 0u && (r.code & kBodyFrontKnown) != 0u;
}

// (S1.2) The published skinned-normals buffer's access (the table walk, the record load, OctDecode). Included here, where OctDecode was
// defined before S1.2: the position keeps the DXIL identical (dxc declares intrinsics in first-use order).
#include "CharacterNormals.hlsli"

// (53v) Own Body: Smooth-Surface Ray Start: a character triangle's surface record (table t13 -> records t12 in the point trace, 32 bytes each;
// read through CharacterNormals.hlsli, S1.2)
// -> the shading point lifted onto the smooth surface (Hanika 2021: P' = P_hit - sum_i b_i min(0, dot(P_hit - p_i, n_i)) n_i, with
// dot(P_hit - p_i, n_i) = sum_j b_j e_ij) and the interpolated normal Ns. False: no record, or a normal facing away from the side the probe met.
#include "RayLib.hlsli"
// ---- (R1 / R2, specs\spec-r1-r2.md) The receiver and the character query. ----
#include "RayOrigin.hlsli"  // the restart queries (part 2), where they always were; the table (part 1) is included at the top
// (A2) The receiver kinds, the starts and the character TMin are RayOrigin.hlsli's (included at the top): BodyRecv.smooth holds a kRoRecv* kind.
// BodyRecv.smooth: 1 the Hanika start, 2 a flat start (no surface record), kRecvCard a drawn cut-out (hair card, lace): origin = the hit, ns = the probe's side.
static const uint kRecvCard = kRoRecvCard;
static const uint kRecvHair = kRoRecvHair;      // kRecvCard, and hair
// The carried group's key (R2): the hand parts and held items of character k carry k ^ kCarriedKey (a key may use every one of its 24 bits).
static const uint kCarriedKey = 0x800000u;
static const uint kPlayerMask = 0x02u, kOthersMask = 0x04u;

/// Do two instance keys name the same character (its carried group belongs to it)?
bool SameCharacter(uint a_key, uint a_other)
{
	return ((a_key ^ a_other) & 0x7FFFFFu) == 0u;
}

/// A carried light (a_owner: its carrier's key, 0 none): the hand and the held item (the carried group) do not block it. Only where the carrier has a hand
/// part of its own (kCarriedHand, set per light with the carried groups); else, as before, nothing of the carrier within the clearance of the light blocks.
static const uint kOwnerMask = 0x1FFFFFFu;  // PLSource.Info.w: the key and kCarriedHand
static const uint kCarriedHand = 1u << 24u;
bool VisCarrierSkip(uint a_key, uint a_owner, float a_t, float a_ownerTMax)
{
	const uint owner = a_owner & 0xFFFFFFu;
	return owner != 0u && ((a_owner & kCarriedHand) != 0u ? a_key == (owner ^ kCarriedKey) : (SameCharacter(a_key, owner) && a_t >= a_ownerTMax));
}

bool RecvIsCharacter(BodyRecv r)
{
	return r.smooth != 0u && r.smooth != kRoRecvNoAnswer;  // (U1-3) a pixel without an answer has no receiver
}

bool RecvHasHorizon(BodyRecv r)
{
	return r.smooth == 1u || r.smooth == 2u;
}

// (U1-2 / U1-3) The receiving surface's entry (SurfaceHitAt): its own file, so that every pass includes the same one (this library for the sun
// and the lamps; TraceAOCS and TraceReflectCS directly).
#	include "SurfaceHit.hlsli"

// (U1-2) This pixel's surface record, as the entry answered it (the kernels' diagnostics read it; the rays read the receiver made from it).
static SurfaceHit g_surfHit;
// (U1-2) This pixel as the entry sees it: set by the kernel (SURFACE_PIXEL_AT, SurfaceHit.hlsli) before it asks ReceiverAt.
static SurfacePixel g_surfPixel;

/// (U1-2) The receiver the kernels' rays still start from (BodyRecv: the start's form until the ray segment's unit replaces it), made in ONE place
/// from the entry's surface record: an opaque triangle its traced point -- (contract T) raised for skin by the shallow relief tolerance
/// (SurfaceHit.hlsli ReceiverLightStart) -- with its reference normal (ReceiverSurfaceAt), a drawn cut-out its hit (its start is made per ray). No
/// valid record: a world surface (kSurfNone), or (U1-3) NO ANSWER (kRoRecvNoAnswer; the entry's reason: a traced character surface met on the view
/// ray in front of the pixel and none accepted, more than one surface, or the surface at the pixel of an older version without a bound): the
/// kernels trace nothing from it (no TMin stands in for the missing surface).
BodyRecv ReceiverFromSurface(SurfaceHit h, float3 V, float3 N)
{
#if defined(RT_ALPHA)
	g_visRecvUv = float2(-1.0e6, -1.0e6);  // (R3) set below when the receiver is a card
#endif
	BodyRecv r = BodyRecvUnknown();
	r.code = 0u;
	[branch] if (!h.valid)
	{
		r.smooth = h.reason == kSurfNone ? 0u : kRoRecvNoAnswer;
		return r;
	}
	const float3 dir = (h.flags & kSurfNormalProbe) != 0u ? -N : -V;  // the probe that met it
	const float3 flatN = dot(N, dir) > 0.0 ? -N : N;
	r.inst = h.inst;
	r.geom = h.geom;
	r.prim = h.prim;
	r.code = h.surface & 0xFFFFFFu;
	[branch] if (h.material != 0u)
	{
		r.smooth = VisIsHair(h.material) ? kRecvHair : kRecvCard;
#if defined(RT_ALPHA)
		// (R3) The card receiver's texcoord: its front / back mate is told apart by it (VisLayerCounts).
		if (!VisTexcoordAt(h.material, h.prim, h.bary, g_visRecvUv, g_visRecvTexel))
			g_visRecvUv = float2(-1.0e6, -1.0e6);
#endif
		r.origin = h.position;
		r.ns = flatN;
		return r;
	}
	r.code |= kBodyFrontKnown | ((h.surface & kSurfFront) != 0u ? kBodyOuterFront : 0u);
	// (U2-1) r.origin is the SURFACE POSITION the ray segment starts from (RayOriginTable.hlsli RaySegmentOf moves it off along the
	// reference normal by its error bound, SurfaceHit.hlsli RaySurfaceOf), (contract T) raised for skin by the shallow relief tolerance
	// (ReceiverLightStart). (U3-2) r.ns, the reference normal (0: none), is the record's (SurfaceHit.hlsli ReceiverSurfaceAt).
	r.smooth = (h.flags & kSurfSmooth) != 0u ? kRoRecvSmooth : kRoRecvFlat;
	r.origin = ReceiverLightStart(h);
	r.ns = h.ref;
	return r;
}

/// (U2) The pixel's receiving surface for the ray segment of the sun and the lamps (their BodyRecv: the kind, and r.origin the surface position).
#	define RecvSurface(a_r, a_P, a_N, a_depthErr) \
		RaySurfaceOf(g_surfHit, RecvIsCharacter(a_r) ? kRoRecvSmooth : ((a_r).smooth == kRoRecvNoAnswer ? kRoRecvNoAnswer : kRoRecvWorld), (a_r).origin, (a_P), (a_N), (a_depthErr))

#	if defined(VIS_REF_NORMAL_REGISTER)
// (U3-3, refout contract "character RT shadow" U3) The per-pixel reference normal of Lighting's terminator term (RayTracing/ShadingTerminator.hlsli,
// PS t67): ONE texture (Backend refNormal_), cleared to 0 ("none") before the trace; its UAV is in the table of the ONE pass that writes it this
// frame -- the sun trace when it runs, else the point trace (Backend kDynSunRefNormal / kDynPointRefNormal: the other pass's view is null). The
// includer names the register (the sun's u4, the point trace's u10).
RWTexture2D<unorm float4> RefNormalOut : register(VIS_REF_NORMAL_REGISTER);
/// THE write of the reference normal: the receiving surface's (SurfaceHit.hlsli ReceiverSurfaceAt, carried as r.ns of an opaque receiver) at pixel a_p, with
/// Soft Terminator on (g_roFix kRoFixSoftTerm: it asks for Lighting's term). Nothing for any other pixel (the cleared 0: Lighting's term is 1 there). xyz = n / 2 + 1/2, w = 1.
void ReferenceNormalStore(int2 a_p, BodyRecv r)
{
	[branch] if (g_roSegArm && (g_roFix & kRoFixSoftTerm) != 0u && RecvHasHorizon(r) && any(r.ns != 0.0))
	{
		RefNormalOut[a_p] = float4(r.ns * 0.5 + 0.5, 1.0);
	}
}
#	endif
#	if defined(VIS_SURF_ID_REGISTER)
// (F2-D, refout contract "F2-D 本帧几何身份") The per-pixel surface identity the D3D11 no-answer fills compare (package/Shaders/Common/
// NoAnswerFill.hlsli; PointNoAnswer.hlsli, RTAOCommon.hlsli, ssrt_raymarch.hlsl): ONE R32_UINT texture (Backend surfId_), cleared to 0 ("not
// asked") before the trace; its UAV is in the table of the ONE pass that writes it this frame -- the reference normal's writer rule without its
// switch: the sun trace when it runs, else the point trace (Backend kDynSunSurfId / kDynPointSurfId: the other pass's view is
// null). The includer names the register (the sun's u5, the point trace's u11).
RWTexture2D<uint> SurfIdOut : register(VIS_SURF_ID_REGISTER);
/// THE write of the identity: the entry's own (SurfaceHit::identity, made by SurfaceIdentityOf from this frame's geometry) at pixel a_p, for a pixel the entry was asked at. Nothing for any other pixel (the cleared 0).
void SurfaceIdentityStore(int2 a_p)
{
	[branch] if (g_roSegArm && g_surfHit.identity != 0u)
	{
		SurfIdOut[a_p] = g_surfHit.identity;
	}
}
#	endif

/// (U1-2) The receiver: the receiving surface's entry (SurfaceHitAt), the ONLY place that tells which traced character surface the pixel shows (the
/// entry reads the pixel itself, g_surfPixel, and first person; F2-D: no mark).
BodyRecv ReceiverAt(float3 V, float3 N, uint a_mask, inout uint rays)
{
	SurfaceProbeNotes notes;
	g_surfHit = SurfaceHitAt(g_surfPixel, (a_mask & kPlayerMask) == 0u, 0.0, notes, rays);  // the pixel as the kernel set it (SURFACE_PIXEL_AT); (F2-D) no marks
	return ReceiverFromSurface(g_surfHit, V, N);
}

// The character query (one per shadow ray): every candidate decided by its cell of the character table (spec-r1-r2 section 2.2).
// a_which: 0 every character, 1 the receiver's own, 2 the others (Direct Fills: the own body is tested toward the lamp, SC65).
// a_rules: kVisClosest, kVisHairStoch, kTableCutSolid (the sun's variant without RT_ALPHA takes cut-outs as solid).
static const uint kTableCutSolid = 0x100u;
#define RL_ROW kChar
#define RL_FILTER RL_F_CHARACTER_TABLE
#define RL_SIGNATURE bool CharacterTable(BodyRecv r, float3 origin, float3 dir, float tMax, uint mask, uint a_which, uint owner, float ownerTMax, uint a_rules, float a_footprint, \
	float a_perT, out float o_tHit)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN kRaySegTMin  // (U2-2) the segment's TMin (RayOriginTable.hlsli)
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#include "RayLibTrace.inl"
