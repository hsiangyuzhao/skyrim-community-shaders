#ifndef RAY_ORIGIN_HLSLI
#define RAY_ORIGIN_HLSLI
// (A2) Part 1, the receiver table (RayOriginTable.hlsli); part 2 below: the restart queries and the world smooth start.
#include "RayOriginTable.hlsli"
// (A2) The one depth-reconstructed normal (shared with the D3D11 passes; by its path in the source tree). Macros only.
#include "../../../../package/Shaders/Common/SurfaceNormal.hlsli"
// The traced surface of a WORLD pixel. Where the drawn and the traced surface differ by more than the error bound (a swaying plant's pose; a leaf card,
// whose one-pixel depth normal is a neighbour's), the surface would shadow itself. So a ray that is blocked close to its start starts again as a
// character pixel's does: at the traced surface's own point, with that surface (and a coincident twin card) behind the start. Every other triangle
// blocks, however near. Looked up once per pixel, only for such rays.
// (A2) The own-surface reach is the receiver's mesh tolerance, kRoMeshTolerance (one constant; PointLightShadows.hlsli kOwnTolerance is Lighting's hair-entry match, another quantity).
static float3 g_ownP = 0.0;               // the pixel's surface point (camera-relative), set with g_roDepthErr
static float3 g_ownN = 0.0;               // its geometric normal
static uint g_ownState = 0u;              // bits 0 - 1: 0 not looked up, 1 found, 2 none; (D9-56) bit 2 kOwnFront, bit 3 kOwnCut
static const uint kOwnFront = 4u;         // the view ray meets its front
static const uint kOwnCut = 8u;           // on an instance with cut-outs (a leaf card: both sides are lit)
static float g_ownT = 0.0;                // (D9-56) the point's t on the lookup ray (OwnPoint), not the point: fewer registers live across the rays
static uint3 g_ownId = 0u;                // instance, geometry, triangle

// (fix54m) The world-receiver fixes of the new rules, each its own A/B switch (Diagnostics > New Rules). Set once in a kernel's main from its own
// constant (sun: Extra.w bits 8 - 10; points: the family header's bits; AO: its flag word); 0 = the 54l rules exactly.
static uint g_roFix = 0u;
static const uint kRoFixSheet = 1u;   // "Ray Start: Own Reversed Sheet": a restarted ray passes its own shape's flipped twin sheet within the shape's gap
static const uint kRoFixTrust = 2u;   // "Ray Start: Trust the Traced Triangle": when the own triangle is found, its facing alone decides the dark side
static const uint kRoFixSmooth = 4u;  // (F4) "Ray Start: Smooth Start on World Surfaces": a curved triangle facing away starts on its smooth surface (RoSmoothStart)
// (54n D1) "Ray Start: Soft Terminator on Characters (Chiang 2019)": a character receiver with a horizon (smooth 1 / 2) takes the bump-terminator
// shadowing term of its shading normal against its smooth normal (Visibility.hlsli VisSoftTerminator). Sun: Extra.w bit 11; points: family bit 15.
static const uint kRoFixSoftTerm = 8u;
// (54p item 5) "Ray Start: Skin Facing From the Normal Map": character skin with a normal map takes its facing from the normal map and releases its own
// skin shape's hits within a distance set by the coarse / normal-map disagreement (Visibility.hlsli SkinMapBegin). Sun: Extra.w bit 12; points: family bit 16.
static const uint kRoFixSkinMap = 16u;
// (V1 F2) "Ray Start: Skin Facing: Fade Near Own Bumps" (under kRoFixSkinMap): an own entry on the same stretch of skin within kRoSkinFadeReach fades by
// the normal-map disagreement (Visibility.hlsli SkinMapFadeWeight). Sun: Extra.w bit 13 (not on the SIGMA route); points: family bit 18 (kFamSkinFade:
// bit 17 above the family shift is kFamOneStart, so the point kernel maps it by name).
static const uint kRoFixSkinFade = 32u;
// (contract S, a temporary A/B) "Ray Start: Smooth Start on Characters": the sun's and the lamps' rays of an opaque character receiver start from its
// smooth surface (Hanika 2021; SurfaceHit.lift), not from the seen point. The outer side (the reference normal) is the same either way.
// Sun: Extra.w bit 14; points: family bit 19 (kFamCharSmooth, mapped by name).
static const uint kRoFixCharSmooth = 64u;
static const float kRoSmoothReach = 64.0;  // (F4) the smooth start looks up blocks up to this x the own tolerance (rays down to ~1 degree off the facet)
// (fix54m F2) The own reversed sheet. A double-sided cut-out made of a duplicated, flipped copy (a market canopy, a banner: same texcoords, opposite
// winding; R3's sheet identity, SheetPairing.h, decision D-1) is one cloth: the raster culls the inner sheet, the rays do not, and where the two
// sheets cross by up to the shape's measured gap g the inner one shadows the visible one. The restarted ray (and only it: g_roSheetOrigin) ignores
// a candidate on the receiver's own instance and geometry that faces the other way from the own triangle and lies within the sheet band
// t |cos| <= g + 2 e. The shape's g is in the top byte of each triangle's last texcoord word (Backend CreateBlasBody, world cut-outs only;
// kRoSheetGapBase.. 255 = 0 .. kRoSheetGapMax units; 0 = not a two-sheet shape). Opaque two-sheet shapes are not covered (no record to read).
static const uint kRoSheetGapBase = 3u;      // SheetPairing.h kWorldSheetByteBase: above the character sheet states 0 - 2
static const float kRoSheetGapMax = 1.0;     // SheetPairing.h kWorldSheetGapCap
static float3 g_roSheetOrigin = 1.0e30;      // the restarted ray's origin (no other ray starts there)
static bool g_roSheetFront = false;          // the own triangle's CandidateTriangleFrontFace for the restarted ray's direction
static float g_roSheetCos = 1.0;             // |dot(dir, own normal)|, at least 0.05
#if RO_RAY_SEGMENT
static bool g_roSheetWanted = false;         // (U2) WorldRestart asked for the sheet skip (the segment's arm names its start: RoRestartSegment)
#endif
float RoSheetGap(uint a_byte)
{
	return float(a_byte - kRoSheetGapBase) * (kRoSheetGapMax / float(255u - kRoSheetGapBase));
}
// The candidate hook of the scene rows (RL_ON_CANDIDATE of TraceShadowsCS AnyHit / ClosestHit, TraceAOCS Visibility / ClosestBlocker,
// TracePointLightsCS Blocked). Compiled only into the new rules' variants with cut-outs (and the sun's debug variants, where it never fires under the old
// rules: g_roSheetOrigin is set only by WorldRestart). Needs AlphaInfos / AlphaUVs (it expands inside the row, after their declarations).
#if defined(RT_ALPHA) && (defined(RT_NEW_RULES) || defined(SUN_DEBUG))
#	define RO_SHEET_SKIP(q)                                                                                                                       \
		[branch] if (all(q.WorldRayOrigin() == g_roSheetOrigin) && q.CandidateInstanceIndex() == g_ownId.x && q.CandidateGeometryIndex() == g_ownId.y && \
					 q.CandidateTriangleFrontFace() != g_roSheetFront && q.CandidateInstanceID() != 0u)                                                \
		{                                                                                                                                         \
			const AlphaInfo roInfo = AlphaInfos[q.CandidateInstanceID() - 1u];                                                                    \
			const uint roByte = q.CandidatePrimitiveIndex() < roInfo.Triangles ? (AlphaUVs[roInfo.UvBase + q.CandidatePrimitiveIndex() * 2u + 1u].y >> 24u) : 0u; \
			if (roByte >= kRoSheetGapBase && (roInfo.Flags & 4u) == 0u && q.CandidateTriangleRayT() * g_roSheetCos <= RoSheetGap(roByte) + 2.0 * g_roTracedErr) \
				continue;                                                                                                                         \
		}
#else
#	define RO_SHEET_SKIP(q)
#endif

// (fix54m F4) "Ray Start: Smooth Start on World Surfaces". An opaque world triangle that faces away from the light keeps its shadow only if the
// smooth surface the vertex normals describe faces away too; else the ray starts on that smooth surface (Hanika 2021, "Hacking the Shadow
// Terminator", Ray Tracing Gems II ch. 4: P' = sum_i b_i (P - min(0, dot(P - p_i, n_i)) n_i); Cycles shadow_ray_smooth_surface_offset), moved off
// it by the traced point's error bound along the face normal (Waechter & Binder, RTG ch. 6), with its own triangle excluded (Cycles: the ray's
// self primitive). Opaque world instances are forced opaque in the TLAS, so the exclusion is by distance: the ray's crossing of the own triangle's
// plane (t_c, within the error bound: t_c +- w) is left out of the trace -- the caller traces [0, t_c - w] and [t_c + w, end) -- which is the own
// triangle where the crossing lies on it and only empty space or the own plane's coincident twins otherwise (convex neighbours lie below the plane
// there). Two short traversals only for these rays, no non-opaque traversal of the scene (RAY_FLAG_FORCE_NON_OPAQUE would send every opaque
// candidate through the shader). Records: WorldSurfaceLayout.h (written once per BLAS at CreateBlas, curved triangles only; a flat triangle's
// smooth surface is its plane: the shadow stays).
#if defined(RO_WORLD_SURF)
// The includer declares ByteAddressBuffer WorldSurf (the records) and WorldSurfIndex (one uint per TLAS instance: block + 1, 0 = none).
// (A2) The decoder is Common/OctNormal.hlsli OctDecodeSnorm16 (one per storage format), included here where RoOctDecode stood.
#include "../../../../package/Shaders/Common/OctNormal.hlsli"
/// 0: no record (a flat triangle, no normals): the caller's rules decide. 1: the smooth surface faces away too: the shadow stays. 2: restart from
/// o_origin, with o_skip the own plane's crossing window on the ray (x <= 0: no first segment, y <= 0: no crossing, one trace).
uint RoSmoothStart(uint3 a_id, float2 a_bary, float3x4 a_o2w, float3 a_p, float3 a_dir, out float3 o_origin, out float2 o_skip)
{
	o_origin = a_p;
	o_skip = 0.0;
	const uint idx = WorldSurfIndex.Load(a_id.x * 4u);
	if (idx == 0u)
		return 0u;
	const uint block = (idx - 1u) * 16u;
	const uint4 head = WorldSurf.Load4(block);  // triangles, mask entries, first record (16 B units), records
	if (a_id.z >= head.x)
		return 0u;
	const uint2 m = WorldSurf.Load2(block + 16u + (a_id.z >> 5u) * 8u);
	const uint bit = 1u << (a_id.z & 31u);
	if ((m.x & bit) == 0u)
		return 0u;  // flat
	const uint rec = block + head.z * 16u + (m.y + countbits(m.x & (bit - 1u))) * 32u;
	const uint4 nw = WorldSurf.Load4(rec);
	const uint3 ew = WorldSurf.Load3(rec + 16u);
	const float3x3 r = (float3x3)a_o2w;
	const float s = length(mul(r, float3(1.0, 0.0, 0.0)));  // the instance's (uniform) scale: the heights are in object units
	const float3 n0 = normalize(mul(r, OctDecodeSnorm16(nw.x))), n1 = normalize(mul(r, OctDecodeSnorm16(nw.y))), n2 = normalize(mul(r, OctDecodeSnorm16(nw.z)));
	float3 nf = normalize(mul(r, OctDecodeSnorm16(nw.w)));
	nf = dot(nf, a_p) > 0.0 ? -nf : nf;  // the side it is seen from (camera-relative positions): the offset goes there (Waechter & Binder)
	const float3 b = float3(1.0 - a_bary.x - a_bary.y, a_bary.x, a_bary.y);
	const float3 ns = normalize(b.x * n0 + b.y * n1 + b.z * n2);
	if (dot(ns, a_dir) <= 0.0)
		return 1u;  // the smooth surface faces away too: its own shadow
	const float2 e0 = f16tof32(uint2(ew.x, ew.x >> 16u)), e1 = f16tof32(uint2(ew.y, ew.y >> 16u)), e2 = f16tof32(uint2(ew.z, ew.z >> 16u));
	RAY_ORIGIN_SMOOTH_HEIGHTS(h0, h1, h2, b.x, b.y, b.z, e0, e1, e2);  // (A2) the one smooth start (RayOriginTable.hlsli)
	const float3 lifted = RAY_ORIGIN_SMOOTH_LIFT(a_p, b.x, b.y, b.z, n0, n1, n2, s * h0, s * h1, s * h2);
#if RO_RAY_SEGMENT
	// (U2-1) The ray segment's arm: the restart's surface is the lifted point with its triangle's normal and the traced bound; its start is the
	// segment's (RayOriginTable.hlsli RaySegmentOf). The switched-off arm: the former start (contract E2).
	[branch] if (g_roSegArm)
	{
		g_roRestart = RaySurfaceMake(lifted, nf, g_roTracedErr, kRaySurfOpaque);
		o_origin = RaySegmentOf(g_roRestart, RayTargetToward(a_dir, 1.0)).origin;
	}
	else
	{
		o_origin = lifted + nf * g_roTracedErr;
	}
#else
	o_origin = lifted + nf * g_roTracedErr;
#endif
	const float dn = dot(a_dir, nf);
	[branch] if (dn < 0.0)
	{
		const float tc = dot(o_origin - a_p, nf) / -dn;
		const float w = 2.0 * g_roTracedErr / max(-dn, 0.05);
		o_skip = float2(tc - w, tc + w);
	}
	return 2u;
}
#endif

// The traced surface's own point: the lookup ray's (WorldRestart) at g_ownT, the same expression as the lookup's.
float3 OwnPoint(float a_tol)
{
	const float3 d = normalize(g_ownP);
	return (g_ownP - d * a_tol) + d * g_ownT;
}

/// The second start of a ray blocked at a_t (false: the block stands). a_mask: the scene ray's.
/// (fix54m F4) o_skip: the smooth start's own-plane window (RoSmoothStart; y <= 0: none, trace once from o_origin).
bool WorldRestart(float3 dir, float a_t, uint a_mask, out float3 o_origin, out float2 o_skip)
{
	o_origin = g_ownP;
	o_skip = 0.0;
	const float tol = RayOriginReceiverTolerance(0.0, true);  // (A2) the receiver tolerance row (character table: mesh mismatch + depth error)
	const bool nearStart = a_t < 8.0 * tol;  // the own plane is tol away: farther only for rays within 7 degrees of it
	// (fix54m F4) The smooth start's cases are grazing by nature (a facet turned slightly away from the light: the start's own plane is met at
	// tol / |cos|): with the switch on, blocks up to kRoSmoothReach x tol (about 1 degree) are looked up too, for RoSmoothStart only.
	const bool smoothReach = (g_roFix & kRoFixSmooth) != 0u && a_t < kRoSmoothReach * tol;
	if (!nearStart && !smoothReach)
		return false;
	[branch] if (g_ownState == 0u)
	{
		g_ownState = 2u;
		RayDesc ray;
		ray.Direction = normalize(g_ownP);
		ray.Origin = RayOriginAlong(g_ownP, -ray.Direction, tol);  // (A2) the table's row: tol back along the ray
		ray.TMin = 0.0;
		ray.TMax = 2.0 * tol;
		RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
		q.TraceRayInline(Scene, RAY_FLAG_NONE, a_mask, ray);
		// (D9-56) The loop carries the nearest candidate's t, id and two bits only (its point is OwnPoint): the same choice, fewer live registers.
		float bestT = 1e30;
		uint3 bestId = 0u;
		uint bestBits = 0u;  // kOwnFront, kOwnCut
		while (q.Proceed()) {
			const float t = q.CandidateTriangleRayT();
			if (abs(t - tol) < abs(bestT - tol)) {
				bestT = t;
				bestId = uint3(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex());
				bestBits = (q.CandidateTriangleFrontFace() ? kOwnFront : 0u) | (q.CandidateInstanceID() != 0u ? kOwnCut : 0u);
			}
		}
		// Written whether found or not (read only when g_ownState is 1), so the previous values are dead here.
		g_ownState = bestT < 1e30 ? 1u | bestBits : 2u;
		g_ownT = bestT;
		g_ownId = bestId;
	}
	if ((g_ownState & 3u) != 1u)
		return false;
	const float3 ownPoint = OwnPoint(tol);
	// An opaque surface that faces away from the light keeps its own shadow. The depth normal tells, or else the traced triangle (at an edge the depth
	// normal is the neighbour's): the view ray and this ray cross it in opposite senses if the light is on the viewer's side. A cut-out has no dark side
	// (spec-rt-refactor 3.5, VS25): the game lights both sides of a leaf with its vertex normal.
	// (R1/R2 review) The start's side comes from the traced triangle too: at an edge the depth normal is the neighbour's, and an offset along it can land
	// behind the true triangle, which the restarted ray then meets again.
	const float side = dot(g_ownN, dir);
	bool facing = side > 0.0, found = false;
#if defined(RO_WORLD_SURF)
	float2 ownBary = 0.0;
	float3x4 ownO2W = (float3x4)0;
#endif
	{
		RayDesc through;
		through.Direction = dir;
		through.Origin = RayOriginAlong(ownPoint, -dir, tol);  // (A2) the table's row: tol back along the ray
		through.TMin = 0.0;
		through.TMax = 2.0 * tol;
		RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
		q.TraceRayInline(Scene, RAY_FLAG_NONE, a_mask, through);
		while (q.Proceed()) {
			if (all(uint3(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex()) == g_ownId)) {
				facing = q.CandidateTriangleFrontFace() != ((g_ownState & kOwnFront) != 0u);
				found = true;
#if defined(RO_WORLD_SURF)
				ownBary = q.CandidateTriangleBarycentrics();
				ownO2W = q.CandidateObjectToWorld3x4();
#endif
				break;
			}
		}
	}
	// (fix54m F3, "Trust the Traced Triangle") When the own triangle was found, its facing alone decides the dark side: the depth normal is a
	// one-pixel finite difference that tilts across seams and bevels (floor planks), and an opaque triangle with the light behind it would else
	// restart BEHIND itself (offSide below) and leak the light through the seam. The depth normal decides only without the triangle. With the
	// switch on, an opaque surface therefore always restarts on its visible side (Waechter & Binder, RTG ch. 6: the offset goes to the side the
	// ray leaves from); only a cut-out (no dark side) restarts behind its card when the light is behind it.
#if defined(RO_WORLD_SURF)
	// (fix54m F4) An opaque own triangle facing away with a smooth record: the smooth surface decides (RoSmoothStart); without a record the
	// rules below (F3 / 54l) decide as before.
	[branch] if ((g_roFix & kRoFixSmooth) != 0u && found && (g_ownState & kOwnCut) == 0u && !facing)
	{
		float3 smoothOrigin;
		float2 smoothSkip;
		const uint smooth = RoSmoothStart(g_ownId, ownBary, ownO2W, ownPoint, dir, smoothOrigin, smoothSkip);
		[branch] if (smooth != 0u)
		{
#if RO_RAY_SEGMENT
			g_roSheetWanted = false;
#endif
			g_roSheetOrigin = 1.0e30;
			o_origin = smoothOrigin;
			o_skip = smoothSkip;
			return smooth == 2u;
		}
	}
#endif
	if (!nearStart)
		return false;  // (fix54m F4) past the 8 tol reach: only the smooth start restarts it
	const bool trust = (g_roFix & kRoFixTrust) != 0u && found;
	if ((trust || side <= 0.0) && (g_ownState & kOwnCut) == 0u && !facing)
		return false;
	// Off the surface by the traced point's error bound, to the light's side of the traced triangle (the camera is on its visible side; without the
	// triangle's answer, the depth normal's side), and along the ray past a twin whose normal is the other way round.
	const float3 offSide = found ? -normalize(g_ownP) * (facing ? 1.0 : -1.0) : g_ownN * (side > 0.0 ? 1.0 : -1.0);
#if RO_RAY_SEGMENT
	// (U2-1) The ray segment's arm: the restart's surface is the traced point with the pixel's geometric normal (the depth normal, g_ownN) turned to
	// the side the restarted ray leaves from -- the traced triangle's facing tells it (the light on the viewer's side: the visible side; a cut-out
	// with the light behind it: its back), without the triangle the depth normal's side -- and the traced bound; its start, direction and interval
	// are the segment's (the caller builds it: RayOriginTable.hlsli RaySegmentOf). No offset along the ray (the former dir x err: a TMin in disguise).
	// The switched-off arm: the former start (contract E2).
	[branch] if (g_roSegArm)
	{
		g_roRestart = RaySurfaceMake(ownPoint, g_ownN, g_roTracedErr, kRaySurfOpaque);
		o_origin = RaySegmentOf(g_roRestart, RayTargetToward(dir, 1.0)).origin;
	}
	else
	{
		o_origin = ownPoint + (offSide + dir) * g_roTracedErr;
	}
#else
	o_origin = ownPoint + (offSide + dir) * g_roTracedErr;
#endif
	// (fix54m F2) The restarted ray passes the own shape's reversed sheet (RO_SHEET_SKIP). Only with the own triangle found on a cut-out and the
	// light on its visible side (looking from the cloth's other face, the sheet in the way is the cloth itself: that side keeps its shadow); the
	// own triangle's facing for this direction tells which candidates are the other sheet.
	[branch] if ((g_roFix & kRoFixSheet) != 0u && found && facing && (g_ownState & kOwnCut) != 0u)
	{
#if RO_RAY_SEGMENT
		g_roSheetWanted = true;  // (U2) the segment's arm: RoRestartSegment names the restarted segment's start
#endif
		g_roSheetOrigin = o_origin;
		g_roSheetFront = facing != ((g_ownState & kOwnFront) != 0u);
		g_roSheetCos = max(abs(dot(dir, g_ownN)), 0.05);
	}
	else
	{
#if RO_RAY_SEGMENT
		g_roSheetWanted = false;
#endif
		g_roSheetOrigin = 1.0e30;
	}
	return true;
}
#if RO_RAY_SEGMENT
/// (U2) The restarted segment (the caller built it from g_roRestart: RayOriginTable.hlsli RaySegmentOf) names the start of the own reversed sheet's
/// skip (RO_SHEET_SKIP) when WorldRestart asked for it: the start the ray is traced from, made once.
void RoRestartSegment(RaySegment a_rs)
{
	g_roSheetOrigin = g_roSheetWanted ? a_rs.origin : 1.0e30;
}
#endif
/// The callers without a smooth start (RTAO: RO_WORLD_SURF is not defined there, o_skip stays 0).
bool WorldRestart(float3 dir, float a_t, uint a_mask, out float3 o_origin)
{
	float2 skip;
	return WorldRestart(dir, a_t, a_mask, o_origin, skip);
}
#endif  // RAY_ORIGIN_HLSLI
