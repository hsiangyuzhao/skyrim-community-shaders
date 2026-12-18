#ifndef RAY_ORIGIN_HLSLI
#define RAY_ORIGIN_HLSLI
// (R1, specs\spec-r1-r2.md section 2.1) RayOrigin: the one ray start of the new rules. A ray starts on the surface, moved off it by the BOUND of the
// position's floating-point error along the geometric normal (Waechter & Binder, "A Fast and Robust Method for Avoiding Self-Intersection", RTG ch. 6;
// the variant of RTX Remix: along the geometric normal, the error summed over the transforms). No tuned bias, no TMin, no grazing term.
//
// The new rules' bits of the rules word (Params.y >> 10 of the sun, point and hair traces; RayTracing.h RulesWord). 0 - 6 are the old rules', 7 - 9 the replay's.
static const uint kRulesRayStart = 1u << 10u;   // R1
static const uint kRulesCharTable = 1u << 11u;  // R2 (set only with R1)
static const uint kRulesCarried = 1u << 12u;    // R2: this frame's scene holds the carried groups (hands, held items); old recordings do not
static const uint kRulesMarks = 1u << 13u;      // DepthMask's two low bits are this frame's skin and actor marks (else depth bits: never read them)
// A character pixel (marked) where the receiver probe finds no traced surface: the traced mesh is another pose or level of the drawn one. Ray start bias by
// the known mismatch of the casting mesh (Call of Duty: Modern Warfare's per-caster tBias): the old character TMin. Only for those pixels.
static const float kMismatchTMin = 6.0;

// The float spacing of the world coordinates (|x| up to 262144 units): the rasteriser's and the ray tracer's object transforms each round once.
static const float kRoWorldUlp = 1.0 / 64.0;
// The traversal's rounding: 256 ULP of the position's magnitude (RTG ch. 6 intScale).
static const float kRoTraversal = 256.0 / 8388608.0;
// The reconstruction from depth. Device depth is linear in 1 / r along a pixel's ray, so a depth step s moves the point by r^2 / rNear x s (rNear: the
// point at device depth 0). Four steps of 2^-24: the stored depth, the NDC coordinate, two matrix rows.
static const float kRoDepthSteps = 4.0 / 16777216.0;

// This pixel's bounds, set once in a kernel's main under the new rules.
static float g_roDepthErr = 0.0;
static float g_roTracedErr = 0.0;

/// The position error of a point the ray tracer found itself (a hit): a_path = the length of the path to it.
float RayOriginTracedError(float a_path)
{
	return kRoWorldUlp + kRoTraversal * a_path;
}

/// The position error of a point reconstructed from the depth buffer: a_r its distance from the camera, a_rNear that of its pixel's ray at device depth 0.
float RayOriginDepthError(float a_r, float a_rNear)
{
	return RayOriginTracedError(a_r) + a_r * a_r / max(a_rNear, 1e-3) * kRoDepthSteps;
}

// The traced surface of a WORLD pixel. Where the drawn and the traced surface differ by more than the error bound (a swaying plant's pose; a leaf card,
// whose one-pixel depth normal is a neighbour's), the surface would shadow itself. So a ray that is blocked close to its start starts again as a
// character pixel's does: at the traced surface's own point, with that surface (and a coincident twin card) behind the start. Every other triangle
// blocks, however near. Looked up once per pixel, only for such rays.
static const float kOwnTolerance = 0.75;  // Visibility.hlsli kBodyOnTolBase: the raster / ray tracing mismatch of animated geometry
static float3 g_ownP = 0.0;               // the pixel's surface point (camera-relative), set with g_roDepthErr
static float3 g_ownN = 0.0;               // its geometric normal
static uint g_ownState = 0u;              // bits 0 - 1: 0 not looked up, 1 found, 2 none; (D9-56) bit 2 kOwnFront, bit 3 kOwnCut
static const uint kOwnFront = 4u;         // the view ray meets its front
static const uint kOwnCut = 8u;           // on an instance with cut-outs (a leaf card: both sides are lit)
static float g_ownT = 0.0;                // (D9-56) the point's t on the lookup ray (OwnPoint), not the point: fewer registers live across the rays
static uint3 g_ownId = 0u;                // instance, geometry, triangle

// The traced surface's own point: the lookup ray's (WorldRestart) at g_ownT, the same expression as the lookup's.
float3 OwnPoint(float a_tol)
{
	const float3 d = normalize(g_ownP);
	return (g_ownP - d * a_tol) + d * g_ownT;
}

/// The second start of a ray blocked at a_t (false: the block stands). a_mask: the scene ray's.
bool WorldRestart(float3 dir, float a_t, uint a_mask, out float3 o_origin)
{
	o_origin = g_ownP;
	const float tol = kOwnTolerance + g_roDepthErr;
	if (!(a_t < 8.0 * tol))  // the own plane is tol away: farther only for rays within 7 degrees of it
		return false;
	[branch] if (g_ownState == 0u)
	{
		g_ownState = 2u;
		RayDesc ray;
		ray.Direction = normalize(g_ownP);
		ray.Origin = g_ownP - ray.Direction * tol;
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
	{
		RayDesc through;
		through.Direction = dir;
		through.Origin = ownPoint - dir * tol;
		through.TMin = 0.0;
		through.TMax = 2.0 * tol;
		RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
		q.TraceRayInline(Scene, RAY_FLAG_NONE, a_mask, through);
		while (q.Proceed()) {
			if (all(uint3(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex()) == g_ownId)) {
				facing = q.CandidateTriangleFrontFace() != ((g_ownState & kOwnFront) != 0u);
				found = true;
				break;
			}
		}
	}
	if (side <= 0.0 && (g_ownState & kOwnCut) == 0u && !facing)
		return false;
	// Off the surface by the traced point's error bound, to the light's side of the traced triangle (the camera is on its visible side; without the
	// triangle's answer, the depth normal's side), and along the ray past a twin whose normal is the other way round.
	const float3 offSide = found ? -normalize(g_ownP) * (facing ? 1.0 : -1.0) : g_ownN * (side > 0.0 ? 1.0 : -1.0);
	o_origin = ownPoint + (offSide + dir) * g_roTracedErr;
	return true;
}
#endif  // RAY_ORIGIN_HLSLI
