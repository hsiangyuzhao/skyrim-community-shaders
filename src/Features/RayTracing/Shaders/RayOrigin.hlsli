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

// The receiving triangle of a WORLD pixel, by its id. The prepass has no primitive id, so it is looked up in the traced scene, and only where a ray is
// blocked close to its start: the drawn and the traced surface differ there by more than the error bound (a swaying plant's pose; a leaf card, whose
// one-pixel depth normal is a neighbour's), and the surface would shadow itself. Every other triangle blocks, however near.
static const float kOwnTolerance = 0.75;  // Visibility.hlsli kBodyOnTolBase: the raster / ray tracing mismatch of animated geometry
static float3 g_ownP = 0.0;               // the pixel's surface point (camera-relative), set with g_roDepthErr
static uint g_ownState = 0u;              // 0 not looked up, 1 found, 2 none
static uint3 g_ownTriangle = 0u;

/// Is the triangle that blocked the ray (origin, dir) at a_t the pixel's own? a_mask: the scene ray's.
bool WorldOwnHit(float3 origin, float3 dir, float a_t, uint a_mask)
{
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
		float best = 1e30;
		while (q.Proceed()) {
			const float away = abs(q.CandidateTriangleRayT() - tol);
			if (away < best) {
				best = away;
				g_ownTriangle = uint3(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex());
				g_ownState = 1u;
			}
		}
	}
	if (g_ownState != 1u)
		return false;
	RayDesc ray;
	ray.Origin = origin;
	ray.Direction = dir;
	ray.TMin = max(a_t - g_roTracedErr, 0.0);
	ray.TMax = a_t + g_roTracedErr;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, a_mask, ray);
	while (q.Proceed()) {
		if (all(uint3(q.CandidateInstanceIndex(), q.CandidateGeometryIndex(), q.CandidatePrimitiveIndex()) == g_ownTriangle))
			return true;
	}
	return false;
}
#endif  // RAY_ORIGIN_HLSLI
