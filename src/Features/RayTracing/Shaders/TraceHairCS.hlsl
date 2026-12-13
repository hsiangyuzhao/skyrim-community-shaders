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
//      kHairTMin on, except the receiving triangle itself (a ray never starts inside the card it leaves: the own-primitive exclusion) and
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
#ifndef RT_ALPHA
#	define RT_ALPHA 1
#endif
#define RL_COVER_DEFAULT_ROW 5u  // (S1.3 C0) coverage counters: row kHair (s13-definitions S13.3)
#include "TracePointLightsCS.hlsl"

// (53ax) R16G16B16A16_UINT (R32G32_UINT is not shareable with D3D11, 53aj never created it): x = .x | .y << 16, y = .z | .w << 16.
RWTexture2D<uint4> HairLayer : register(u8);

static const uint kHairPoints = 1u;       // PLIdx holds this frame's slots: trace them
static const uint kHairSun = 2u;          // trace the sun
static const uint kHairFirstPerson = 4u;  // the player is in first person: nothing nearer than kFirstPersonNear (the third-person body)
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
// (this pass has no character TMin split to fix: every cut-out is tested from kHairTMin at its ray-tracing alpha test, as before).
static const uint kHairDensity = 0x10000u;  // (53ap) bit 16: 32 - 128 are kHairOwn / kHairTrans / kHairSkinMark, 8 - 15 the density
// (53ax) bit 17: deterministic transmittance for the coverage candidates (Visibility.hlsli g_visTransmit; RayTracing.cpp kHairFlagTransmit):
// hair under Hair Shadow Density and own hair under Partial Transmission scale the ray's light instead of the per-ray coin flip.
static const uint kHairTransmit = 0x20000u;
static uint g_hairBudgetRays = 0u;  // (53az) this pixel's character rays that went past the cut-out budget (RayCounter word 12)
static const uint kHairRayWord = 8u;      // RayCounter words: [8] rays of this pass (not in [0]: the point trace's count stays its own), [9] hair pixels answered
static const uint kHairPixelWord = 9u;
static const float kHairTMin = 0.02;      // the character ray's start (the receiving triangle is excluded by its id, not by distance)
static const float kHairNear = 1.0;       // the camera probe's start
static const uint kHairProbeBudget = 32u; // rejected (undrawn) cut-out candidates of the camera probe; past it: no answer
static const uint kHairNone = 63u;
static const float kHairSunTan = 1.0e-3;  // a sun cone narrower than this: the centre ray

/// The hair surface on the camera ray of a pixel (step 1): true with its distance and triangle when the nearest drawn character surface in
/// front of a_tMax is a hair-class cut-out.
bool HairProbe(float3 dir, float tMin, float tMax, out float o_t, out uint o_key, out uint o_inst, out uint o_geom, out uint o_prim)
{
	o_t = 0.0;
	o_key = 0u;
	o_inst = 0u;
	o_geom = 0u;
	o_prim = 0u;
	RayDesc ray;
	ray.Origin = float3(0.0, 0.0, 0.0);
	ray.Direction = dir;
	ray.TMin = tMin;
	ray.TMax = tMax;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, kVisCharacterMasks, ray);
	RL_COVER_EVENT(15u, 0u);
	uint budget = kHairProbeBudget;
	bool exhausted = false;
	const float perT = 2.0 * C.RenderSize.w;  // a pixel's size per unit of distance (the traces' footprint)
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		RL_COVER_EVENT(15u, 1u);
		const uint id = q.CandidateInstanceID();
		bool drawn = true;
		[branch] if (id != 0u)
		{
			float alpha;
			uint aflags;
			[branch] if (RL_AlphaCoverage(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), q.CandidateTriangleRayT() * perT, false, alpha, aflags))
			{
				const float raster = float((aflags >> 8u) & 0xFFu) * (1.0 / 255.0);
				drawn = (aflags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
			}
		}
		if (drawn) {
			q.CommitNonOpaqueTriangleHit();  // closest hit: the traversal goes on in front of it only
		} else {
			budget -= 1u;
			if (budget == 0u) {
				exhausted = true;
				q.Abort();
			}
		}
	}
	bool hair = false;
	[branch] if (!exhausted && q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
	{
		const uint id = q.CommittedInstanceID();
		hair = id != 0u && VisIsHair(id);
		o_t = q.CommittedRayT();
		o_key = q.CommittedInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		o_inst = q.CommittedInstanceIndex();
		o_geom = q.CommittedGeometryIndex();
		o_prim = q.CommittedPrimitiveIndex();
	}
	return hair;
}

/// The character ray of a hair receiver (step 2): every character hit from kHairTMin on blocks, except the receiving triangle, the carrier's
/// own instances past ownerTMax (owner != 0) and undrawn cut-out texels; the wearer's own hair cards by VisOwnCutBlocks (a_stoch: Partial
/// Transmission), other cut-outs by AlphaBlocks ((53al2) VisCutBlocks: hair cards under Hair Shadow Density); past kAlphaCandidateBudget rejected cut-out candidates the ray counts as blocked.
bool HairCharBlocked(float3 origin, float3 dir, float tMax, uint mask, uint owner, float ownerTMax, uint recvKey, uint recvInst, uint recvGeom,
	uint recvPrim, float footprint, bool a_stoch, out float o_tHit)
{
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	ray.TMin = kHairTMin;
	ray.TMax = tMax;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, mask, ray);
	RL_COVER_EVENT(8u, 0u);
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		RL_COVER_EVENT(8u, 1u);
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		if (owner != 0u && key == owner && q.CandidateTriangleRayT() >= ownerTMax)
			continue;
		if (q.CandidateInstanceIndex() == recvInst && q.CandidateGeometryIndex() == recvGeom && q.CandidatePrimitiveIndex() == recvPrim)
			continue;  // the card the ray leaves
		const uint id = q.CandidateInstanceID();
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
		if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT()))  // (54e) a hair layer already counted
			continue;
#endif
		bool blocks = id == 0u;
		[branch] if (!blocks && budget == 0u)
		{
			blocks = VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir);  // (53az) past the budget: solid only with the switch off
		}
		else if (!blocks)
		{
			const uint prim = q.CandidatePrimitiveIndex();
			const float2 bary = q.CandidateTriangleBarycentrics();
			[branch] if (key == recvKey && VisIsHair(id))
			{
				blocks = VisOwnCutBlocks(id, prim, bary, footprint, dir, a_stoch);
			}
			else
			{
				blocks = VisCutBlocks(id, prim, bary, footprint, dir);  // (53al2) other actors' hair under Hair Shadow Density; else AlphaBlocks
			}
			if (!blocks)
				budget -= 1u;
		}
		if (blocks) {
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
		}
	}
	g_hairBudgetRays += g_visRayBudget ? 1u : 0u;  // (53az)
	g_visRayBudget = false;
	o_tHit = q.CommittedRayT();
	RL_COVER_COMMIT(q, 8u);
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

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
bool SurfaceKey(float3 dir, float tMin, float tMax, out uint o_key)
{
	o_key = 0u;
	RayDesc ray;
	ray.Origin = float3(0.0, 0.0, 0.0);
	ray.Direction = dir;
	ray.TMin = tMin;
	ray.TMax = tMax;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, kVisCharacterMasks, ray);
	RL_COVER_EVENT(16u, 0u);
	const float perT = 2.0 * C.RenderSize.w;
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		RL_COVER_EVENT(16u, 1u);
		const uint id = q.CandidateInstanceID();
		bool drawn = true;
		[branch] if (id != 0u)
		{
			float alpha;
			uint aflags;
			[branch] if (RL_AlphaCoverage(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), q.CandidateTriangleRayT() * perT, false, alpha, aflags))  // (53ap) the raster test keeps the floor, as HairProbe
			{
				const float raster = float((aflags >> 8u) & 0xFFu) * (1.0 / 255.0);
				drawn = (aflags & kAlphaFlagGreater) != 0u ? alpha > raster : alpha >= raster;
			}
		}
		if (drawn)
			q.CommitNonOpaqueTriangleHit();
	}
	const bool hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	if (hit)
		o_key = q.CommittedInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
	return hit;
}

/// (53aj B5) The transmission ray's character part: every other actor blocks (cut-outs at their RT alpha test, budget as the point trace), the
/// receiving character's body never does (the light passes through the body: its thickness is the transmittance's business) -- its own hair
/// cards do, by the point trace's own-hair rule (VisOwnCutBlocks, a_stoch: Partial Transmission), as a shadow map would hold them; a carried light's
/// carrier only farther than the clearance from the light (owner / ownerTMax, as the point trace).
bool ExtCharBlocked(float3 origin, float3 dir, float tMax, uint mask, uint recvKey, uint owner, float ownerTMax, float footprint, bool a_stoch,
	out float o_tHit)
{
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	ray.TMin = 0.0;
	ray.TMax = tMax;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, mask, ray);
	RL_COVER_EVENT(9u, 0u);
	uint budget = kAlphaCandidateBudget;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
	VisSheet sheet = VisSheetNew();  // (54e)
#endif
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
			continue;
		RL_COVER_EVENT(9u, 1u);
		const uint key = q.CandidateInstanceContributionToHitGroupIndex() & 0xFFFFFFu;
		const uint id = q.CandidateInstanceID();
		const bool own = key == recvKey;
		if (own && !VisIsHair(id))
			continue;  // the body itself (and its other cut-outs): crossed
		if (owner != 0u && key == owner && q.CandidateTriangleRayT() >= ownerTMax)
			continue;
#if defined(RT_POLICY_HAIR_TWIN)  // (54e review) the R100 replay policy: compiled only for tools\screplay
		if (VisLayerSkip(sheet, id, q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidateTriangleRayT()))  // (54e) a hair layer already counted
			continue;
#endif
		bool blocks = id == 0u;
		[branch] if (!blocks && budget == 0u)
		{
			blocks = VisBudgetBlocks(id, q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics(), dir);  // (53az) past the budget: solid only with the switch off
		}
		else if (!blocks)
		{
			const uint prim = q.CandidatePrimitiveIndex();
			const float2 bary = q.CandidateTriangleBarycentrics();
			blocks = own ? VisOwnCutBlocks(id, prim, bary, footprint, dir, a_stoch) : VisCutBlocks(id, prim, bary, footprint, dir);  // (53ap) other actors' hair under Hair Shadow Density
			if (!blocks)
				budget -= 1u;
		}
		if (blocks) {
			q.CommitNonOpaqueTriangleHit();
			q.Abort();
		}
	}
	g_hairBudgetRays += g_visRayBudget ? 1u : 0u;  // (53az)
	g_visRayBudget = false;
	o_tHit = q.CommittedRayT();
	RL_COVER_COMMIT(q, 9u);
	return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID)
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
	const float tMin = (hairFlags & kHairFirstPerson) != 0u ? kFirstPersonNear : kHairNear;
	bool write = false;  // inside a character's bounds: this pixel's entry is written (answer or none)
	bool hair = false;
	bool skin = false;  // (B5) a skin (transmission) receiver: the depth-buffer surface of character recvKey
	uint rays = 0u;
	float tHair = 0.0;
	uint recvKey = 0u, recvInst = 0u, recvGeom = 0u, recvPrim = 0u;
	[branch] if (inside && tEnd > tMin && (SphereOnSegment(float3(0.0, 0.0, 0.0), dir, tEnd, C.Spheres[0]) || SphereOnSegment(float3(0.0, 0.0, 0.0), dir, tEnd, C.Spheres[1])))
	{
		write = true;
		hair = (hairFlags & kHairOwn) != 0u && tMax > tMin && HairProbe(dir, tMin, tMax, tHair, recvKey, recvInst, recvGeom, recvPrim);
		[branch] if (hair)
		{
			const float3 P = dir * tHair;
			hair = !(P.x < C.Rect.x || P.y < C.Rect.y || P.x > C.Rect.z || P.y > C.Rect.w);  // the TLAS holds the scene inside the traced rect only
		}
		// (53aj B5) No hair answer: a skin receiver where the depth-buffer surface is a character's (the skin mark when it is valid), inside the rect.
		[branch] if (!hair && (hairFlags & kHairTrans) && surface && ((hairFlags & kHairSkinMark) == 0u || (asuint(DepthMask[p]) & 1u) != 0u))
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
		// (B5) The skin's normal from depth (per axis the neighbour with the smaller depth step, as the point trace): lights in front of it
		// (N . L > kTransFrontCos) transmit nothing through it, so they get no ray (and no answer).
		float3 N = -dir;
		[branch] if (skin)
		{
			const int2 maxP = int2(C.RenderSize.xy) - 1;
			const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
			const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
			const float dl = abs(DepthMask[pl]), dr = abs(DepthMask[pr]), du = abs(DepthMask[pu]), dd = abs(DepthMask[pd]);
			const float3 dx = abs(dl - depth) < abs(dr - depth) ? P - PositionAt(pl, dl) : PositionAt(pr, dr) - P;
			const float3 dy = abs(du - depth) < abs(dd - depth) ? P - PositionAt(pu, du) : PositionAt(pd, dd) - P;
			const float3 c = cross(dy, dx);
			const float cLen = length(c);
			N = cLen > 1e-12 ? c / cLen : -dir;
			if (dot(N, -dir) < 0.0)
				N = -N;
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
				const float3 L = target - P;
				const float len = length(L);
				const float3 rd = L / max(len, 1e-3);
				float tMaxL = len - asfloat(src.Info.y);
				if (beamLike)
					tMaxL = min(tMaxL, ExitDistance(P, rd));
				if (skin && dot(N, Ln) > kTransFrontCos)
					continue;  // (B5) lit from the front: no transmission, no answer
				vis[k] = 1.0;
				if (tMaxL <= kHairTMin)
					continue;  // inside the fixture clearance: lit (as the point trace's skip)
				float tHit;
				g_visTrans = 1.0;  // (53ax) this ray's transmittance through the coverage candidates
				g_visTransmit = transmit;
				bool blocked = Blocked(P, rd, tMaxL, kSceneMask, 0.0, footprint, beamLike ? kBeamCull : RAY_FLAG_NONE, tHit);
				rays += 1u;
				[branch] if (!blocked)
				{
					// (46d) The player's own light: the player is not tested, only the other actors; (46e / 46q) a carried light: the carrier only
					// farther than the clearance from the light.
					const bool ownLight = (src.Info.x & kSourceNoPlayer) != 0u;
					const uint owner = src.Info.w & 0xFFFFFFu;
					const float ownerTMax = max(len - max(C.Extra.w, 0.0), 0.0);
					if (skin)
						blocked = ExtCharBlocked(P, rd, tMaxL, ownLight ? kNpcMask : kCharacterMasks, recvKey, owner, ownerTMax, footprint, stoch, tHit);
					else
						blocked = HairCharBlocked(P, rd, tMaxL, ownLight ? kNpcMask : kCharacterMasks, owner, ownerTMax, recvKey, recvInst, recvGeom, recvPrim,
							footprint, stoch, tHit);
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
			g_visTrans = 1.0;  // (53ax)
			g_visTransmit = transmit;
			bool blocked = engineShadow;
			[branch] if (!blocked)
			{
				blocked = Blocked(P, sd, C.Extra.x, kSceneMask, 0.0, footprint, RAY_FLAG_NONE, tHit);
				rays += 1u;
			}
			[branch] if (!blocked)
			{
				if (skin)
					blocked = ExtCharBlocked(P, sd, C.Extra.x, kCharacterMasks, recvKey, 0u, 0.0, footprint, stoch, tHit);
				else
					blocked = HairCharBlocked(P, sd, C.Extra.x, kCharacterMasks, 0u, 0.0, recvKey, recvInst, recvGeom, recvPrim, footprint, stoch, tHit);
				rays += 1u;
			}
			sunVis = blocked ? 0.0 : g_visTrans;  // (53ax) g_visTrans 1 unless transmit
			g_visTransmit = false;
			g_visTrans = 1.0;
		}
	}

	[branch] if (write)
	{
		uint y = 0u;
		[unroll] for (uint k = 0u; k < 4u; ++k)
		{
			const uint b = vis[k] >= 0.0 ? min(uint(round(saturate(vis[k]) * 62.0)), 62u) : kHairNone;
			y |= b << (6u * k);
		}
		y |= (sunVis >= 0.0 ? min(uint(round(saturate(sunVis) * 62.0)), 62u) : kHairNone) << 24u;
		const uint word0 = hair ? ((asuint(tHair) & 0xFFFFFF00u) | tag) : (skin ? (kTransEntry | tag) : tag);
		HairLayer[p] = uint4(word0 & 0xFFFFu, word0 >> 16u, y & 0xFFFFu, y >> 16u);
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
}
