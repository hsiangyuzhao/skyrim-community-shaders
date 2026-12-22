// (53aj) "Hair: Own Shadow Rays": point-light and sun shadow rays traced from the hair the camera sees, inline RayQuery (DXR 1.1), cs_6_5.
//
// Hair, eyes and other surfaces drawn after the depth prepass have no traced shadow of their own: the point trace (TracePointLightsCS) and
// the sun trace start their rays from the depth-buffer surface, which at a hair pixel is the skin, scalp or back behind the hair. 53w let
// such fragments borrow the most lit traced value of the surface just behind them (PointLightShadows.hlsli Nearby, Lighting's 47h block);
// with Hair = Ray traced that surface carries the hair's own shadow, so back hair lying on the back came out about 30 % too dark.
//
// This pass gives the hair rays of its own (precedent: UE hair strands / cards ray-traced shadows -- per-pixel shadow rays from the hair's own
// depth, the strands' own self-shadow from the other strands; Frostbite strand hair uses deep opacity maps instead, Tafuri SIGGRAPH 2019):
//   1. The hair surface at each pixel, this frame: a camera ray through the pixel against the characters only (the same TLAS the traces use,
//      skinned this frame), from the near plane to just in front of the depth-buffer surface, closest hit, each alpha-tested candidate taken
//      only where the picture draws it (the shape's raster alpha test, AlphaInfo.Flags bits 8 - 15: Visibility.hlsli). A hit on a hair-class
//      part (kAlphaFlagHair, the 53z part class) is the pixel's hair receiver: its point, its character key and its triangle. Only pixels whose
//      camera ray passes a character's bounds (the traces' spheres) and inside the traced rect are probed; nothing else is written.
//   2. From that point, per slot of the pixel's point trace (PLIdx: the same sources, the same slots Lighting looks the lights up in), one
//      ray toward the source's emitter disc as the point trace's (clearance, beams, spots, the carrier's own light rule), and one sun ray in
//      the sun's cone. The scene ray is the point trace's Blocked(); the character ray (HairCharBlocked) counts every character hit from
//      kRoOldHairTMin on, except the receiving triangle itself (a ray never starts inside the card it leaves: the own-primitive exclusion) and
//      except what the carrier / player's-own-light rules leave out; the wearer's own hair cards are tested like the 53af own-hair rule
//      (Partial Transmission with kHairStoch), every other cut-out at its ray-tracing alpha test. Other hair cards of the same head do block:
//      hair-on-hair shadow (depth) stays.
//   3. Denoising: none of its own, on every route -- one ray per light per pixel and frame, accumulated by the upscaler's history (DLSS RR
//      takes the raw rays as it does the point trace's on its route; the water rays likewise have no filter). A 3 x 3 same-layer box was
//      tried: on the user's hair (tools/bodyrender aj) it halved the temporal std after accumulation but doubled the error against the
//      reference (strand shadows smeared), so it was dropped.
// Output HairLayer (u8, 53ax: R16G16B16A16_UINT holding the two words below as 16-bit halves, the point table's offset kDynPointHair; Lighting reads it at t56):
//   x = the receiver's distance from the camera (float bits, the low 8 mantissa bits replaced by the frame tag Params.w: a relative error
//       below 3e-5) -- distance 0 = no hair answer at this pixel;
//   y = per slot k = 0..3 six bits at 6k (0..62 = visibility x 62, 63 = no answer), the sun at bits 24 - 29 (63 = none).
// Lighting (PointLightShadows.hlsli HairEntry) uses it only where the tag is this frame's (LightLimitFix strict flags bits 24 - 31) and its
// own fragment lies at that distance (kHairTolerance), else the 53w rule as before.
//
// (53aj B5) "Skin: Transmission Not Cut by Shadows" (kHairTrans): pixels with no hair answer whose depth-buffer surface is a character's (the
// skin mark when valid) get the TRANSMISSION visibility of the same slots and the sun: the scene ray, then every other actor -- the receiving
// character itself never blocks (the light crosses the body; its thickness is the transmittance's business). This is Jimenez et al.'s
// separable-SSS transmittance (2010 / 2015) with ray tracing: there the thickness comes from the shadow map's depth, so an outside occluder
// still blocks and only the body itself is crossed. Lights in front of the skin (N . L > kTransFrontCos) get no ray. Entry: x = kTransEntry |
// tag (sign bit: the distance reads -0, never a hair match), y as above. Lighting (TransmissionVisibility / TransmissionSun) takes it for the
// Advanced Skin transmittance only; without it the 53ag (shadowed) transmittance.
//
// Constants: the point trace's PLConstants (same root signature, Backend::RecordHairPass sets its own copy):
//   InvViewProj, RenderSize, Rect, Spheres, Bounds, Bias.w (emitter radius), Extra.w (carrier clearance): as the point trace;
//   Params.x = the kHair* flags (bit pattern), y = frame, z = the point trace's flags (only kFlagWhiteNoise / kFlagBlueNoise / (53am) kFlagBeamOpening read), w = tag;
//   Sun.xyz = to the sun, Sun.w = tan of the sun cone's half angle; Extra.x = the sun ray's length.

#define PL_HAIR_PASS 1
#define RL_LV_HAIR_POINT
#define RL_LV_HAIR_SUN
#ifndef RT_ALPHA
#	define RT_ALPHA 1
#endif
#define RL_COVER_DEFAULT_ROW 5u  // (S1.3 C0) coverage counters: row kHair (s13-definitions S13.3)
#include "TracePointLightsCS.hlsl"

// (53ax) R16G16B16A16_UINT (R32G32_UINT is not shareable with D3D11, 53aj never created it): x = .x | .y << 16, y = .z | .w << 16.
RWTexture2D<uint4> HairLayer : register(u8);

static const uint kHairPoints = 1u;       // PLIdx holds this frame's slots: trace them
static const uint kHairSun = 2u;          // trace the sun
static const uint kHairFirstPerson = 4u;  // the player is in first person: nothing nearer than kRoFirstPersonNear (the third-person body)
// 8u: (53aj draft) the 3 x 3 group filter -- removed (harness 53aj: it doubled the error of the accumulated result, the upscaler's history
// already takes the noise of one ray per light per frame).
static const uint kHairStoch = 16u;       // the wearer's own hair cards by Partial Transmission (53af C, Visibility.hlsli kVisHairStoch)
static const uint kHairOwn = 32u;         // Hair: Own Shadow Rays: hair receivers (the camera probe's hair cards)
static const uint kHairTrans = 64u;       // (53aj B5) skin receivers: the transmission visibility (scene + other actors, the own body ignored)
static const uint kHairSkinMark = 128u;   // DepthMask bit 0 (the skin mark) is valid this frame: only marked pixels are skin receivers
static const float kTransFrontCos = 0.5;  // a light this far in front of the skin (N . L above it) transmits nothing: no ray (no answer)
static const uint kTransEntry = 0x80000000u;  // HairLayer.x of a skin (transmission) entry: sign bit + tag (distance -0: never a hair match)
// (53al2) Hair Shadow Density (RayTracing.cpp kHairFlagDensity): hair cards shadow a hair pixel (and, 53ap, the B5 skin receivers' transmission ray) by density x coverage (Visibility.hlsli
// VisDensityBlocks; the density x 255 in bits 8 - 15 of Params.x). Own Clothing Cut-outs: Average Coverage does not apply to hair receivers
// (this pass has no character TMin split to fix: every cut-out is tested from kRoOldHairTMin at its ray-tracing alpha test, as before).
static const uint kHairDensity = 0x10000u;  // (53ap) bit 16: 32 - 128 are kHairOwn / kHairTrans / kHairSkinMark, 8 - 15 the density
// (53ax) bit 17: deterministic transmittance for the coverage candidates (Visibility.hlsli g_visTransmit; RayTracing.cpp kHairFlagTransmit):
// hair under Hair Shadow Density and own hair under Partial Transmission scale the ray's light instead of the per-ray coin flip.
static const uint kHairTransmit = 0x20000u;
static uint g_hairBudgetRays = 0u;  // (53az) this pixel's character rays that went past the cut-out budget (RayCounter word 12)
static const uint kHairRayWord = 8u;      // RayCounter words: [8] rays of this pass (not in [0]: the point trace's count stays its own), [9] hair pixels answered
static const uint kHairPixelWord = 9u;
#if RO_NEW_PATH
// (A2) The hair pass's new-rules twin (TraceHairRulesCS) and diagnostic twin: the receiver starts and the character TMin are RayOriginTable.hlsli's --
// a hair receiver is a card receiver (RayOriginCard: the hit, off the card to the ray's side by the traced error bound; its own triangle excluded by
// id; TMin RayOriginCharTMin(kRoRecvHair) = 0), a skin (B5) receiver a depth surface (RayOriginScene). With "New Rules: Ray Start: One Start in Every
// Pass" off (kHairOneStart clear) the old rules' row: from the point itself, TMin kRoOldHairTMin.
static const uint kHairOneStart = 0x40000u;
static const uint kHairSkinReliefShift = 19u;  // (contract T) bits 19 - 26: Skin: Shallow Relief Tolerance, thousandths of a unit (SurfaceHit.hlsli g_skinRelief)
static float g_hairCharTMin = kRoOldHairTMin;  // HairCharBlocked's TMin
#else  // the old-rule production variant (spec-r1-r2 A13), deleted with the old arm
#endif
static uint g_recvMask = 0x06u;           // (R2) the receiver probes' mask
static const uint kHairProbeBudget = 32u; // rejected (undrawn) cut-out candidates of the camera probe; past it: no answer
static const uint kHairNone = 63u;
static const float kHairSunTan = 1.0e-3;  // a sun cone narrower than this: the centre ray

/// The hair surface on the camera ray of a pixel (step 1): true with its distance and triangle when the nearest drawn character surface in
/// front of a_tMax is a hair-class cut-out.
// (S1.3 C4) A probe on RayLib's core (decision 2): row kChar, filter RL_F_HAIR_PROBE (its logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_HAIR_PROBE
#if RO_SURFACE_HIT  // (U2-1) + the hit's barycentrics: its triangle's geometric normal for the ray segment (the receiver's determination unchanged)
#	define RL_SIGNATURE bool HairProbe(float3 dir, float tMin, float tMax, out float o_t, out uint o_key, out uint o_inst, out uint o_geom, out uint o_prim, out float2 o_bary)
#else
#	define RL_SIGNATURE bool HairProbe(float3 dir, float tMin, float tMax, out float o_t, out uint o_key, out uint o_inst, out uint o_geom, out uint o_prim)
#endif
#define RL_ORIGIN float3(0.0, 0.0, 0.0)
#define RL_DIR dir
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK g_recvMask
#include "RayLibTrace.inl"

/// The character ray of a hair receiver (step 2): every character hit from kRoOldHairTMin on blocks, except the receiving triangle, the carrier's
/// own instances past ownerTMax (owner != 0) and undrawn cut-out texels; the wearer's own hair cards by VisOwnCutBlocks (a_stoch: Partial
/// Transmission), other cut-outs by AlphaBlocks ((53al2) VisCutBlocks: hair cards under Hair Shadow Density); past kAlphaCandidateBudget rejected cut-out candidates the ray counts as blocked.
// (S1.3 C3) The loop is RayLib's filter form: row kChar, filter RL_F_HAIR_CHAR_BLOCKED (its rule logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_HAIR_CHAR_BLOCKED
#define RL_SIGNATURE bool HairCharBlocked(float3 origin, float3 dir, float tMax, uint mask, uint owner, float ownerTMax, uint recvKey, uint recvInst, uint recvGeom, \
	uint recvPrim, float footprint, bool a_stoch, out float o_tHit)
#define RL_ORIGIN origin
#define RL_DIR dir
#if RO_NEW_PATH
#	define RL_TMIN g_hairCharTMin
#else
#	define RL_TMIN kRoOldHairTMin
#endif
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#include "RayLibTrace.inl"

/// The disc / cone sample of a ray: the point trace's choice of pattern (its flags in Params.z).
float2 HairSample(int2 p, uint frame, uint k, uint source, uint pointFlags)
{
	float2 u = BeamSample(float2(p), frame, k);
	[branch] if (pointFlags & kFlagBlueNoise)
	{
		u = BlueNoiseSample(uint2(p), frame, k);
	}
	[branch] if (pointFlags & kFlagWhiteNoise)
	{
		u = WhiteNoiseSample(uint2(p), frame, k, source);
	}
	return u;
}

/// (53aj B5) The character whose surface the depth buffer holds at this pixel: the closest drawn character hit within a_tMin .. a_tMax (a short
/// segment around the depth-buffer distance), its key in o_key. False: the surface is not a character's (or not drawn there).
// (S1.3 C4) A probe on RayLib's core (decision 2): row kChar, filter RL_F_SURFACE_KEY (its logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_SURFACE_KEY
#define RL_SIGNATURE bool SurfaceKey(float3 dir, float tMin, float tMax, out uint o_key)
#define RL_ORIGIN float3(0.0, 0.0, 0.0)
#define RL_DIR dir
#define RL_TMIN tMin
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK g_recvMask
#include "RayLibTrace.inl"

/// (53aj B5) The transmission ray's character part: every other actor blocks (cut-outs at their RT alpha test, budget as the point trace), the
/// receiving character's body never does (the light passes through the body: its thickness is the transmittance's business) -- its own hair
/// cards do, by the point trace's own-hair rule (VisOwnCutBlocks, a_stoch: Partial Transmission), as a shadow map would hold them; a carried light's
/// carrier only farther than the clearance from the light (owner / ownerTMax, as the point trace).
// (S1.3 C3) The loop is RayLib's filter form: row kChar, filter RL_F_EXT_CHAR_BLOCKED (its rule logic in RayLibFilters.inl).
#define RL_ROW kChar
#define RL_FILTER RL_F_EXT_CHAR_BLOCKED
#define RL_SIGNATURE bool ExtCharBlocked(float3 origin, float3 dir, float tMax, uint mask, uint recvKey, uint owner, float ownerTMax, float footprint, bool a_stoch, \
	out float o_tHit)
#define RL_ORIGIN origin
#define RL_DIR dir
#define RL_TMIN 0.0
#define RL_TMAX tMax
#define RL_FLAGS RAY_FLAG_NONE
#define RL_MASK mask
#include "RayLibTrace.inl"

#if RO_SURFACE_HIT
// (U2) The hair pass's rays of the segment's arm (New Rules: Ray Start, Character Table and One Start): every ray from the ray segment of the
// pixel's receiving surface (a_s: the hair card the camera probe met, or the skin receiver's record) -- TracePointLightsCS PointSeg toward a lamp's
// point (the fixture clearance, the carrier's yield, an interior beam's box exit), the scene bound C.Extra.x toward the sun -- the scene ray and the
// character ray from the same segment, its direction and its distance to the lamp from the moved start (no longer the receiver point's). The
// rules around the rays (the transmission front, the own body, the hair cards, the source strength) as they were.
float HairLampSeg(RaySurface a_s, PLSource src, float3 a_target, bool a_beamLike, bool a_skin, uint recvKey, uint recvInst, uint recvGeom, uint recvPrim,
	float footprint, bool a_stoch, bool a_transmit, inout uint rays)
{
	const RaySegment seg = PointSeg(a_s, src, a_target, a_beamLike);
	if (seg.state == kRaySegLit)
		return 1.0;  // inside the fixture clearance: lit (as the point trace's skip, U2-3)
	if (seg.state == kRaySegNone)
		return -1.0;  // (U2-3) no valid segment: no sample for this light (the hair layer's "none" for it)
	float tHit;
	g_visTrans = 1.0;  // (53ax) this ray's transmittance through the coverage candidates
	g_visTransmit = a_transmit;
	LightSample light = (LightSample)0;
	light.L = seg.dir;
	light.dist = seg.tMax;
	ReceiverCtx rc = (ReceiverCtx)0;
	rc.P = seg.origin;
	rc.tMin = seg.tMin;
	rc.receiverClass = kRcForward;
	rc.flags = a_beamLike ? kBeamCull : RAY_FLAG_NONE;
	rc.mask = kSceneMask;
	rc.footprint = footprint;
	const LightVisResult lv = LightVisibility(rc, light, kLvHairPoint);
	tHit = lv.tHit;
	bool blocked = lv.V == 0.0;
	RaySegCountHit(seg, blocked, tHit);
	rays += 1u;
	[branch] if (!blocked)
	{
		// (46d) The player's own light: the player is not tested, only the other actors; (46e / 46q) a carried light: the carrier only farther than
		// the clearance from the light (the segment's ownerTMax).
		const bool ownLight = (src.Info.x & kSourceNoPlayer) != 0u;
		const uint owner = src.Info.w & kOwnerMask;  // (R2) + kCarriedHand
		if (a_skin)
			blocked = ExtCharBlocked(seg.origin, seg.dir, seg.tMax, ownLight ? kNpcMask : kCharacterMasks, recvKey, owner, seg.ownerTMax, footprint, a_stoch, tHit);
		else
			blocked = HairCharBlocked(seg.origin, seg.dir, seg.tMax, ownLight ? kNpcMask : kCharacterMasks, owner, seg.ownerTMax, recvKey, recvInst, recvGeom, recvPrim,
				footprint, a_stoch, tHit);
		RaySegCountHit(seg, blocked, tHit);
		rays += 1u;
	}
	float v = 1.0;
	if (blocked)
		v = 1.0 - SourceStrength(src, true, tHit, seg.lampDist);  // (53q) a weak source's shadow scaled as the point trace's
	else if (g_visTrans < 1.0)
		v = 1.0 - (1.0 - g_visTrans) * SourceStrength(src, true, 0.0, seg.lampDist);  // (53ax) a partial shadow (a contact layer)
	g_visTransmit = false;
	g_visTrans = 1.0;
	return v;
}
float HairSunSeg(RaySurface a_s, float3 a_dir, bool a_engineShadow, bool a_skin, uint recvKey, uint recvInst, uint recvGeom, uint recvPrim, float footprint,
	bool a_stoch, bool a_transmit, inout uint rays)
{
	const RaySegment seg = RaySegmentOf(a_s, RayTargetToward(a_dir, C.Extra.x));
	[branch] if (!a_engineShadow && seg.state == kRaySegNone)
		return -1.0;  // (U2-3) no valid segment: no sample (the hair layer's "none" for the sun)
	g_visTrans = 1.0;  // (53ax)
	g_visTransmit = a_transmit;
	bool blocked = a_engineShadow;
	float tHit;
	[branch] if (!blocked)
	{
		LightSample sun = (LightSample)0;
		sun.L = seg.dir;
		sun.dist = seg.tMax;
		ReceiverCtx rc = (ReceiverCtx)0;
		rc.P = seg.origin;
		rc.tMin = seg.tMin;
		rc.receiverClass = kRcForward;
		rc.mask = kSceneMask;
		rc.footprint = footprint;
		const LightVisResult lv = LightVisibility(rc, sun, kLvHairSun);
		tHit = lv.tHit;
		blocked = lv.V == 0.0;
		RaySegCountHit(seg, blocked, tHit);
		rays += 1u;
		[branch] if (!blocked)
		{
			if (a_skin)
				blocked = ExtCharBlocked(seg.origin, seg.dir, seg.tMax, kCharacterMasks, recvKey, 0u, 0.0, footprint, a_stoch, tHit);
			else
				blocked = HairCharBlocked(seg.origin, seg.dir, seg.tMax, kCharacterMasks, 0u, 0.0, recvKey, recvInst, recvGeom, recvPrim, footprint, a_stoch, tHit);
			RaySegCountHit(seg, blocked, tHit);
			rays += 1u;
		}
	}
	const float v = blocked ? 0.0 : g_visTrans;  // (53ax) g_visTrans 1 unless transmit
	g_visTransmit = false;
	g_visTrans = 1.0;
	return v;
}

// (U1-3) A skin (transmission) receiver without an answer (the receiving surface's entry could not tell the depth-buffer surface) traces nothing;
// it takes the transmission answer of the nearest skin receiver of its group on its surface (package/Shaders/Common/NoAnswerFill.hlsli: the one
// same-surface test -- (F2-D) the same surface identity (the entry's, from this frame's geometry: character key + geometry), depth continuity by
// kHRRtFill as the sun trace's group, the nearest donor), marked filled; none: no entry (the hair layer's existing "none": Lighting's own path), counted. Only the SUN's field is taken: a point
// slot's field is keyed to the slot order of the pixel's own sources (Lighting matches it against the denoised source ids at the pixel, which the
// point denoiser fills from its own donor in D3D11), so a donor's slot fields could name other lights; they stay "none" (Lighting's own path).
// Per pixel: x its surface identity (SurfaceHit::identity; 0 not asked), y 256 a skin entry was written (a donor), z its entry's y word; and its
// distance from the camera.
#	include "../../../../package/Shaders/Common/NoAnswerFill.hlsli"
groupshared uint3 gsHairNa[64];
groupshared float gsHairDist[64];
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID)
#else
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID)
#endif
{
	const int2 p = int2(dtid.xy);
	const uint hairFlags = asuint(C.Params.x);
	const uint frame = uint(C.Params.y) & 1023u;  // (53az) + the rules word above it (RayTracing.cpp PrepareHair)
	g_visAy = uint(C.Params.y) >> 10u;
	g_visAz = (g_visAy >> 5u) & 3u;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	g_visBb = (g_visAy >> 7u) & 7u;  // (S0.4 round 6) bits 7 / 8 / 9  // (54e) kVisBbTwin (Hair Density Counted Once; set only by the Backend policy switch)
#endif
	const uint pointFlags = asuint(C.Params.z);
	const uint tag = uint(C.Params.w) & 0xFFu;
	const bool stoch = (hairFlags & kHairStoch) != 0u;
	const bool transmit = (hairFlags & kHairTransmit) != 0u;  // (53ax)
	[branch] if ((hairFlags & kHairDensity) != 0u)
	{
		g_visHairDensity = float((hairFlags >> 8u) & 0xFFu) * (1.0 / 255.0);  // (53al2)
	}
	[branch] if (stoch || (hairFlags & kHairDensity) != 0u || g_visAz != 0u)
	{
		VisSetPixelSeed(uint2(p), frame);
	}
	const bool inside = all(float2(p) < C.RenderSize.xy);
	const float depth = inside ? abs(DepthMask[p]) : 0.0;
	const bool surface = depth > 0.0 && depth < 0.999999;
	const float3 dir = inside ? normalize(PositionAt(p, 0.5)) : float3(0.0, 0.0, 1.0);
	// Just in front of the depth-buffer surface (the skin / scalp / back behind the hair is never the answer); the sky: up to the spheres.
	const float tSurface = surface ? length(PositionAt(p, depth)) : 1.0e5;
	const float tMax = tSurface - max(0.25, 0.001 * tSurface);
	const float tSurfTol = max(0.5, 0.002 * tSurface);  // (B5) the depth-buffer surface's own character: within this of tSurface
	const float tEnd = surface ? tSurface + tSurfTol : tMax;
	// (R2) In first person the hidden third-person body is told by identity: it is never a receiver (the probes' mask), at any distance.
	const bool charTable = (g_visAy & kRulesCharTable) != 0u;
	const float tMin = ((hairFlags & kHairFirstPerson) != 0u && !charTable) ? kRoFirstPersonNear : kRoHairNear;
	g_recvMask = ((hairFlags & kHairFirstPerson) != 0u && charTable) ? kNpcMask : kCharacterMasks;
	bool write = false;  // inside a character's bounds: this pixel's entry is written (answer or none)
	bool hair = false;
	bool skin = false;  // (B5) a skin (transmission) receiver: the depth-buffer surface of character recvKey
#if RO_SURFACE_HIT
	bool skinNoAnswer = false;  // (U1-3) the entry could not tell the depth-buffer surface: no skin receiver, filled from the group or none
#endif
	uint rays = 0u;
	float tHair = 0.0;
	uint recvKey = 0u, recvInst = 0u, recvGeom = 0u, recvPrim = 0u;
#if RO_SURFACE_HIT
	float2 recvBary = 0.0;  // (U2-1) the hair receiver's hit (its triangle's geometric normal)
	RaySurface hairSurf = RaySurfaceMake(0.0, 0.0, 0.0, kRaySurfNone);  // (U2) the receiving surface of the segment's arm (hair or skin)
#endif
	[branch] if (inside && tEnd > tMin && (SphereOnSegment(float3(0.0, 0.0, 0.0), dir, tEnd, C.Spheres[0]) || SphereOnSegment(float3(0.0, 0.0, 0.0), dir, tEnd, C.Spheres[1])))
	{
		write = true;
#if RO_SURFACE_HIT
		hair = (hairFlags & kHairOwn) != 0u && tMax > tMin && HairProbe(dir, tMin, tMax, tHair, recvKey, recvInst, recvGeom, recvPrim, recvBary);
#else
		hair = (hairFlags & kHairOwn) != 0u && tMax > tMin && HairProbe(dir, tMin, tMax, tHair, recvKey, recvInst, recvGeom, recvPrim);
#endif
		[branch] if (hair)
		{
			const float3 P = dir * tHair;
			hair = !(P.x < C.Rect.x || P.y < C.Rect.y || P.x > C.Rect.z || P.y > C.Rect.w);  // the TLAS holds the scene inside the traced rect only
		}
		// (53aj B5) No hair answer: a skin receiver where the depth-buffer surface is a character's (the skin mark when it is valid), inside the rect.
#if RO_SURFACE_HIT
		// (U1-2) The skin (transmission) receiver is the depth-buffer surface: with the character table and One Start it is the receiving
		// surface's entry's (SurfaceHitAt), as in every other pass; no valid surface there: no skin receiver, so this pixel's entry holds no
		// transmission answer (the hair layer's existing "none"). The HAIR receiver above (a blended card that writes no depth, found along the
		// view ray in front of the depth surface: HairProbe) is not this entry's: contract U1-2's one registered exception, left to U4 / U5.
		// (F2-D) Which pixel is skin is this frame's geometry's: the entry's found triangle (its geometry's skin bit, ShapeClassify IsSkinMaterial;
		// without an answer, the surface that leaves it without one), never last frame's skin mark (kHairSkinMark: the table-off arm, E2).
		const bool skinEntry = (g_visAy & kRulesCharTable) != 0u && (g_visAy & kRulesRayStart) != 0u && (hairFlags & kHairOneStart) != 0u;
		[branch] if (skinEntry && !hair && (hairFlags & kHairTrans) && surface)
		{
			const float3 Ps = PositionAt(p, depth);
			[branch] if (!(Ps.x < C.Rect.x || Ps.y < C.Rect.y || Ps.x > C.Rect.z || Ps.y > C.Rect.w) && (RayOriginInBounds(Ps, C.Spheres[0]) || RayOriginInBounds(Ps, C.Spheres[1])))
			{
				// The pixel as every pass sees it (SURFACE_PIXEL_AT: its own point, view direction, depth normal and bounds; nothing of this pass's).
				SurfaceProbeNotes notes;
				const SurfacePixel sp = SURFACE_PIXEL_AT(p, depth);
				g_surfHit = SurfaceHitAt(sp, (hairFlags & kHairFirstPerson) != 0u, 0.0, notes, rays);  // as every pass (F2-D: no marks)
				// (F2-D) A skin receiver: the found triangle's geometry is skin (a surface found: its skin bit; no answer: the surface
				// it rests on, SurfaceProbeNotes::met, its skin bit; a world surface: none). Any other pixel is no skin receiver (as an unmarked one was).
				const bool found = g_surfHit.reason == kSurfValid || g_surfHit.reason == kSurfAmbiguous;
				const bool skinGeometry = found ? (g_surfHit.flags & kSurfSkin) != 0u : (g_surfHit.reason != kSurfNone && notes.met.skin);
				[branch] if (skinGeometry)
				{
					// (U2-1 / U2-3) The skin receiver's surface for the ray segment: the entry's record (its traced point, geometric normal, error
					// bound, (contract S) its outer side, as every pass's), (contract T) raised as the sun's and the lamps' (ReceiverLightStart).
					// NO ANSWER is the surface's valid bit (U1-3).
					g_skinRelief = SKIN_RELIEF_OF(hairFlags, kHairSkinReliefShift);
					hairSurf = RaySurfaceOf(g_surfHit, RaySurfaceKindOf(g_surfHit, false), ReceiverLightStart(g_surfHit), sp.P, sp.Nd, sp.depthErr);
					skin = g_surfHit.valid;
					recvKey = g_surfHit.surface & 0xFFFFFFu;
					skinNoAnswer = !RaySurfaceValid(hairSurf);  // (U1-3)
				}
			}
		}
		[branch] if (!skinEntry && !hair && (hairFlags & kHairTrans) && surface && ((hairFlags & kHairSkinMark) == 0u || (asuint(DepthMask[p]) & 1u) != 0u))
#else
		[branch] if (!hair && (hairFlags & kHairTrans) && surface && ((hairFlags & kHairSkinMark) == 0u || (asuint(DepthMask[p]) & 1u) != 0u))
#endif
		{
			const float3 Ps = PositionAt(p, depth);
			skin = !(Ps.x < C.Rect.x || Ps.y < C.Rect.y || Ps.x > C.Rect.z || Ps.y > C.Rect.w) && SurfaceKey(dir, max(tSurface - tSurfTol, tMin), tEnd, recvKey);
			rays += 1u;
		}
	}
	rays += write ? 1u : 0u;
	float4 vis = -1.0;
	float sunVis = -1.0;
	uint4 idx = 0u;
	[branch] if (hair || skin)
	{
		const float tRecv = hair ? tHair : tSurface;
		const float3 P = hair ? dir * tHair : PositionAt(p, depth);
		const float footprint = tRecv * 2.0 * C.RenderSize.w;
#if RO_NEW_PATH  // (A2) the receiver's start and TMin (RayOriginTable.hlsli)
		const bool oneStart = (hairFlags & kHairOneStart) != 0u && (g_visAy & kRulesRayStart) != 0u;
		g_hairCharTMin = oneStart ? RayOriginCharTMin(kRoRecvHair) : kRoOldHairTMin;
		const float startTracedErr = RayOriginTracedError(tRecv);
		const float startDepthErr = RayOriginDepthError(tRecv, length(PositionAt(p, 0.0)));
#endif
#if RO_SURFACE_HIT
		// (U2) The segment's arm (the skin receiver's entry runs exactly there: New Rules: Ray Start, Character Table, One Start in Every Pass). A hair
		// receiver's surface: the card the camera probe met (its hit on the view ray, its record's geometric normal -- without a record the view ray's
		// direction is the only side known --, the traced bound of the probe's path); a two-sided card. The skin receiver's: made with its entry.
		const bool segArm = (g_visAy & kRulesCharTable) != 0u && oneStart;
		g_roSegArm = segArm;
		[branch] if (segArm && hair)
		{
			float3 cardNg, cardNs;
			CharSurfaceRecord cardSurface;
			const bool cardRecord = SurfaceNormalsAt(recvInst, recvGeom, recvPrim, recvBary, cardNg, cardNs, cardSurface);
			hairSurf = RaySurfaceMake(P, cardRecord ? cardNg : -dir, startTracedErr, kRaySurfTwoSided);
		}
		[branch] if (segArm)
		{
			g_hairCharTMin = kRaySegTMin;  // (U2-2) the segment's TMin
		}
#endif
		// (B5) The skin's normal from depth (per axis the neighbour with the smaller depth step, as the point trace): lights in front of it
		// (N . L > kTransFrontCos) transmit nothing through it, so they get no ray (and no answer).
		float3 N = -dir;
		[branch] if (skin)
		{
			const int2 maxP = int2(C.RenderSize.xy) - 1;
			const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
			const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
			const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
#if RO_NEW_PATH
			N = RtDepthNormal(P, depth, dl, dr, du, dd, PositionAt(pl, dl), PositionAt(pr, dr), PositionAt(pu, du), PositionAt(pd, dd), -dir, kRtNormalFlip);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule production variants: the former lines (spec-r1-r2 A13), deleted with the old arm
			const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - PositionAt(pl, dl) : PositionAt(pr, dr) - P;
			const float3 dy = abs(du - depth) < abs(dd - depth) ? P - PositionAt(pu, du) : PositionAt(pd, dd) - P;
			const float3 c = cross(dy, dx);
			const float cLen = length(c);
			N = cLen > 1e-12 ? c / cLen : -dir;
			if (dot(N, -dir) < 0.0)
				N = -N;
#endif
		}
		[branch] if (hairFlags & kHairPoints)
		{
			idx = uint4(PLIdx[p] * 255.0 + 0.5);
			if (idx.x == 0xFFu)
				idx = 0u;  // (53v) a debug-view pixel
			idx &= 0x7Fu;
			[unroll] for (uint k = 0u; k < 4u; ++k)
			{
				const uint id = idx[k];
				if (id == 0u)
					continue;
				const PLSource src = Sources[id - 1u];
				const bool isAim = (src.Info.x & kSourceAim) != 0u;
				const bool beamLike = (src.Info.x & kSourceBeam) != 0u || isAim;
				bool opening = false;  // (53am) Softness From the Opening (the point trace's flag and records)
				const float beamTan = beamLike ? BeamTan(src, id - 1u, P, pointFlags, opening) : C.Bounds.w;
				const bool softBeam = beamLike && (C.Bounds.w > 0.0 || opening);
				const float3 rayTarget = isAim ? src.Spot.xyz : src.PosRadius.xyz;
				const float3 L0 = rayTarget - P;
				const float len0 = length(L0);
				const float3 Ln = L0 / max(len0, 1e-3);
				const float3 helper = abs(Ln.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
				const float3 T = normalize(cross(helper, Ln));
				const float3 B = cross(Ln, T);
				const float2 u = HairSample(p, frame, k, id, pointFlags);
				float sn, cs;
				sincos(6.2831853 * u.y, sn, cs);
				const float emitter = SourceEmitter(src, isAim, softBeam, len0, beamTan);
				const float3 target = rayTarget + (T * cs + B * sn) * (sqrt(u.x) * emitter);
#if RO_SURFACE_HIT
				[branch] if (segArm)  // (U2) the segment's arm
				{
					if (skin && dot(N, Ln) > kTransFrontCos)
						continue;  // (B5) lit from the front: no transmission, no answer
					vis[k] = HairLampSeg(hairSurf, src, target, beamLike, skin, recvKey, recvInst, recvGeom, recvPrim, footprint, stoch, transmit, rays);
					continue;
				}
#endif
				const float3 L = target - P;
				const float len = length(L);
				const float3 rd = L / max(len, 1e-3);
				float tMaxL = len - asfloat(src.Info.y);
				if (beamLike)
					tMaxL = min(tMaxL, ExitDistance(P, rd));
				if (skin && dot(N, Ln) > kTransFrontCos)
					continue;  // (B5) lit from the front: no transmission, no answer
				vis[k] = 1.0;
#if RO_NEW_PATH
				if (tMaxL <= g_hairCharTMin)
#else
				if (tMaxL <= kRoOldHairTMin)
#endif
					continue;  // inside the fixture clearance: lit (as the point trace's skip)
				float tHit;
				g_visTrans = 1.0;  // (53ax) this ray's transmittance through the coverage candidates
				g_visTransmit = transmit;
				LightSample light = (LightSample)0;
				light.L = rd;
				light.dist = tMaxL;
#if RO_NEW_PATH  // (A2) RayOriginTable.hlsli: a hair receiver starts as a card, a skin receiver at the scene start
				const float3 start = !oneStart ? RayOriginOldHairStart(P) : (hair ? RayOriginCard(P, -dir, rd, startTracedErr) : RayOriginScene(P, N, startDepthErr));
#endif
				ReceiverCtx rc = (ReceiverCtx)0;
#if RO_NEW_PATH
				rc.P = start;
#else
				rc.P = P;
#endif
				rc.receiverClass = kRcForward;
				rc.flags = beamLike ? kBeamCull : RAY_FLAG_NONE;
				rc.mask = kSceneMask;
				rc.footprint = footprint;
				LightVisResult lv = LightVisibility(rc, light, kLvHairPoint);
				tHit = lv.tHit;
				bool blocked = lv.V == 0.0;
				rays += 1u;
				[branch] if (!blocked)
				{
					// (46d) The player's own light: the player is not tested, only the other actors; (46e / 46q) a carried light: the carrier only
					// farther than the clearance from the light.
					const bool ownLight = (src.Info.x & kSourceNoPlayer) != 0u;
					const uint owner = src.Info.w & kOwnerMask;  // (R2) + kCarriedHand
					const float ownerTMax = RayOriginOwnerTMax(len, C.Extra.w);
#if RO_NEW_PATH
					if (skin)
						blocked = ExtCharBlocked(start, rd, tMaxL, ownLight ? kNpcMask : kCharacterMasks, recvKey, owner, ownerTMax, footprint, stoch, tHit);
					else
						blocked = HairCharBlocked(start, rd, tMaxL, ownLight ? kNpcMask : kCharacterMasks, owner, ownerTMax, recvKey, recvInst, recvGeom, recvPrim,
							footprint, stoch, tHit);
#else
					if (skin)
						blocked = ExtCharBlocked(P, rd, tMaxL, ownLight ? kNpcMask : kCharacterMasks, recvKey, owner, ownerTMax, footprint, stoch, tHit);
					else
						blocked = HairCharBlocked(P, rd, tMaxL, ownLight ? kNpcMask : kCharacterMasks, owner, ownerTMax, recvKey, recvInst, recvGeom, recvPrim,
							footprint, stoch, tHit);
#endif
					rays += 1u;
				}
				if (blocked)
					vis[k] = 1.0 - SourceStrength(src, true, tHit, len);  // (53q) a weak source's shadow scaled as the point trace's
				else if (g_visTrans < 1.0)
					vis[k] = 1.0 - (1.0 - g_visTrans) * SourceStrength(src, true, 0.0, len);  // (53ax) a partial shadow (a contact layer)
				g_visTransmit = false;
				g_visTrans = 1.0;
			}
		}
		const float3 Ls = normalize(C.Sun.xyz);
		[branch] if ((hairFlags & kHairSun) && !(skin && dot(N, Ls) > kTransFrontCos))
		{
			float3 sd = Ls;
			RL_COVER_ROW(1u);  // (S1.3 C0) coverage row kSunForward (the hair-pass sun ray)
			[branch] if (C.Sun.w > kHairSunTan)
			{
				const float3 helper = abs(Ls.z) < 0.999 ? float3(0, 0, 1) : float3(1, 0, 0);
				const float3 T = normalize(cross(helper, Ls));
				const float3 B = cross(Ls, T);
				const float2 u = HairSample(p, frame, 6u, 0u, pointFlags);
				float sn, cs;
				sincos(6.2831853 * u.y, sn, cs);
				sd = normalize(Ls + (T * cs + B * sn) * (sqrt(u.x) * C.Sun.w));
			}
			float tHit;
			// (B5) The casters left to the game's sun shadow map (not in the TLAS: trees, grass, cut-outs as the per-kind menu leaves them): the engine's
			// mask, which holds only those (Ray Tracing keeps the traced kinds out of its cascades), at 0 here (DepthMask's sign, PrepareCS) blocks too.
			const bool engineShadow = skin && (asuint(DepthMask[p]) & 0x80000000u) != 0u;
#if RO_SURFACE_HIT
			[branch] if (segArm)  // (U2) the segment's arm
			{
				sunVis = HairSunSeg(hairSurf, sd, engineShadow, skin, recvKey, recvInst, recvGeom, recvPrim, footprint, stoch, transmit, rays);
			}
			else
			{
#endif
#if RO_NEW_PATH  // (A2) RayOriginTable.hlsli
			const float3 sunStart = !oneStart ? RayOriginOldHairStart(P) : (hair ? RayOriginCard(P, -dir, sd, startTracedErr) : RayOriginScene(P, N, startDepthErr));
#endif
			g_visTrans = 1.0;  // (53ax)
			g_visTransmit = transmit;
			bool blocked = engineShadow;
			[branch] if (!blocked)
			{
				LightSample sun = (LightSample)0;
				sun.L = sd;
				sun.dist = C.Extra.x;
				ReceiverCtx rc = (ReceiverCtx)0;
#if RO_NEW_PATH
				rc.P = sunStart;
#else
				rc.P = P;
#endif
				rc.receiverClass = kRcForward;
				rc.mask = kSceneMask;
				rc.footprint = footprint;
				const LightVisResult lv = LightVisibility(rc, sun, kLvHairSun);
				tHit = lv.tHit;
				blocked = lv.V == 0.0;
				rays += 1u;
			}
			[branch] if (!blocked)
			{
#if RO_NEW_PATH
				if (skin)
					blocked = ExtCharBlocked(sunStart, sd, C.Extra.x, kCharacterMasks, recvKey, 0u, 0.0, footprint, stoch, tHit);
				else
					blocked = HairCharBlocked(sunStart, sd, C.Extra.x, kCharacterMasks, 0u, 0.0, recvKey, recvInst, recvGeom, recvPrim, footprint, stoch, tHit);
#else
				if (skin)
					blocked = ExtCharBlocked(P, sd, C.Extra.x, kCharacterMasks, recvKey, 0u, 0.0, footprint, stoch, tHit);
				else
					blocked = HairCharBlocked(P, sd, C.Extra.x, kCharacterMasks, 0u, 0.0, recvKey, recvInst, recvGeom, recvPrim, footprint, stoch, tHit);
#endif
				rays += 1u;
			}
			sunVis = blocked ? 0.0 : g_visTrans;  // (53ax) g_visTrans 1 unless transmit
			g_visTransmit = false;
			g_visTrans = 1.0;
#if RO_SURFACE_HIT
			}
#endif
		}
	}

#if RO_SURFACE_HIT
	// (U1-3) The group's skin entries, for the skin receivers without an answer.
	uint naY = 0u;
	{
		uint donorY = 0u;
		[unroll] for (uint k = 0u; k < 4u; ++k)
			donorY |= (vis[k] >= 0.0 ? min(uint(round(saturate(vis[k]) * 62.0)), 62u) : kHairNone) << (6u * k);
		donorY |= (sunVis >= 0.0 ? min(uint(round(saturate(sunVis) * 62.0)), 62u) : kHairNone) << 24u;
		const uint gi = gtid.y * 8u + gtid.x;
		gsHairNa[gi] = uint3(g_surfHit.identity, (write && skin) ? 256u : 0u, donorY);  // (F2-D) the entry's identity, no marks
		gsHairDist[gi] = tSurface;
		GroupMemoryBarrierWithGroupSync();
		[branch] if (write && skinNoAnswer)
		{
			const uint identity = gsHairNa[gi].x;
			int nearest = 1000;
			uint donor = 0u;
			[loop] for (int ring = 1; ring <= kNaFillRings && nearest == 1000; ++ring)
			{
				[loop] for (int oy = -ring; oy <= ring; ++oy) {
					[loop] for (int ox = -ring; ox <= ring; ++ox) {
						const int2 g = int2(gtid.xy) + int2(ox, oy);
						if (max(abs(ox), abs(oy)) != ring || any(g < 0) || any(g >= 8))
							continue;
						const uint k = uint(g.y) * 8u + uint(g.x);
						if ((gsHairNa[k].y & 256u) == 0u || !NaSameSurface(identity, gsHairNa[k].x, tSurface, gsHairDist[k], kHRRtFill))
							continue;
						if (abs(ox) + abs(oy) < nearest) {
							nearest = abs(ox) + abs(oy);
							donor = k;
						}
					}
				}
			}
			// One donor (the nearest: its surface alone); its sun field, every slot field "none" (see above).
			naY = nearest != 1000 ? ((gsHairNa[donor].z & (63u << 24u)) | (kHairNone | (kHairNone << 6u) | (kHairNone << 12u) | (kHairNone << 18u))) : 0u;
		}
		const uint naCount = WaveActiveCountBits(write && skinNoAnswer);
		const uint naFilled = WaveActiveCountBits(write && skinNoAnswer && naY != 0u);
		// (U1-3) A filled skin receiver with lamps at the pixel: its lamp fields stay "none" (above), those lamps fall back to Lighting's own path.
		const bool ownLamps = (hairFlags & kHairPoints) != 0u && inside && any((uint4(PLIdx[p] * 255.0 + 0.5) & 0x7Fu) != 0u) && uint(PLIdx[p].x * 255.0 + 0.5) != 0xFFu;
		const uint naLampFallback = WaveActiveCountBits(write && skinNoAnswer && naY != 0u && ownLamps);
		if (WaveIsFirstLane() && naCount > 0u) {
			uint previousNa;
			RayCounter.InterlockedAdd(kHairNoAnswerWord * 4u, naCount, previousNa);
			RayCounter.InterlockedAdd(kHairFilledWord * 4u, naFilled, previousNa);
			RayCounter.InterlockedAdd(kHairFallbackWord * 4u, naCount - naFilled, previousNa);
			if (naLampFallback > 0u)
				RayCounter.InterlockedAdd(kHairLampFallbackWord * 4u, naLampFallback, previousNa);
		}
	}
#endif
	[branch] if (write)
	{
		uint y = 0u;
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			const uint b = vis[k] >= 0.0 ? min(uint(round(saturate(vis[k]) * 62.0)), 62u) : kHairNone;
			y |= b << (6u * k);
		}
		y |= (sunVis >= 0.0 ? min(uint(round(saturate(sunVis) * 62.0)), 62u) : kHairNone) << 24u;
#if RO_SURFACE_HIT
		if (naY != 0u)
			y = naY;  // (U1-3) filled from the group (a skin entry, below)
		const uint word0 = hair ? ((asuint(tHair) & 0xFFFFFF00u) | tag) : ((skin || naY != 0u) ? (kTransEntry | tag) : tag);
#else
		const uint word0 = hair ? ((asuint(tHair) & 0xFFFFFF00u) | tag) : (skin ? (kTransEntry | tag) : tag);
#endif
		HairLayer[p] = uint4(word0 & 0xFFFFu, word0 >> 16u, y & 0xFFFFu, y >> 16u);
#if defined(RL_UNANSWERED_ON)
		// (S3.1a) The forward / hair / eyes proxy (spec-s31 N7, s31-definitions amendment 3): on a receiver this pass found (hair or skin),
		// the lights it had (a point slot id, the sun when traced) whose field is still kHairNone (no answer here: the chain goes on in Lighting).
		// Pixels without a receiver (the rest of a character's bounds) are not counted: the point trace answers them.
		uint lvNone = 0u;
		[branch] if (hair || skin)
		{
			lvNone = ((hairFlags & kHairSun) != 0u && sunVis < 0.0) ? 1u : 0u;
			[unroll] for (uint uk = 0u; uk < 4u; ++uk)
				lvNone += (idx[uk] != 0u && vis[uk] < 0.0) ? 1u : 0u;
		}
		RL_UNANSWERED_ADD(5u, lvNone != 0u ? 1u : 0u);
		RL_UNANSWERED_ADD(6u, lvNone);
#endif
	}
	// (53az) RayCounter words [12] hair-pass rays past the cut-out budget, [14] unreadable cut-out records met.
	{
		const uint budgetSum = WaveActiveSum(g_hairBudgetRays);
		const uint unreadSum = WaveActiveSum(g_visCntUnreadable);
		if (WaveIsFirstLane() && (budgetSum | unreadSum) != 0u) {
			uint previousAz;
			RayCounter.InterlockedAdd(kAzHairBudgetWord * 4u, budgetSum, previousAz);
			RayCounter.InterlockedAdd(kAzUnreadWord * 4u, unreadSum, previousAz);
		}
	}
	const uint waveRays = WaveActiveSum(rays);
	const uint wavePixels = WaveActiveCountBits(hair);
	if (WaveIsFirstLane() && waveRays > 0u) {
		uint previous;
		RayCounter.InterlockedAdd(kHairRayWord * 4u, waveRays, previous);
		if (wavePixels > 0u)
			RayCounter.InterlockedAdd(kHairPixelWord * 4u, wavePixels, previous);
	}
#if RO_SURFACE_HIT
	RO_SEG_COUNTERS_FLUSH(RayCounter, kHairSegWord);  // (U2-3)
#endif
}
