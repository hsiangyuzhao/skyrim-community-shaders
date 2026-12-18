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

// (fix54m) The world-receiver fixes of the new rules, each its own A/B switch (Diagnostics > New Rules). Set once in a kernel's main from its own
// constant (sun: Extra.w bits 8 - 10; points: the family header's bits; AO: its flag word); 0 = the 54l rules exactly.
static uint g_roFix = 0u;
static const uint kRoFixSheet = 1u;   // "Ray Start: Own Reversed Sheet": a restarted ray passes its own shape's flipped twin sheet within the shape's gap
static const uint kRoFixTrust = 2u;   // "Ray Start: Trust the Traced Triangle": when the own triangle is found, its facing alone decides the dark side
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
	// (fix54m F3, "Trust the Traced Triangle") When the own triangle was found, its facing alone decides the dark side: the depth normal is a
	// one-pixel finite difference that tilts across seams and bevels (floor planks), and an opaque triangle with the light behind it would else
	// restart BEHIND itself (offSide below) and leak the light through the seam. The depth normal decides only without the triangle. With the
	// switch on, an opaque surface therefore always restarts on its visible side (Waechter & Binder, RTG ch. 6: the offset goes to the side the
	// ray leaves from); only a cut-out (no dark side) restarts behind its card when the light is behind it.
	const bool trust = (g_roFix & kRoFixTrust) != 0u && found;
	if ((trust || side <= 0.0) && (g_ownState & kOwnCut) == 0u && !facing)
		return false;
	// Off the surface by the traced point's error bound, to the light's side of the traced triangle (the camera is on its visible side; without the
	// triangle's answer, the depth normal's side), and along the ray past a twin whose normal is the other way round.
	const float3 offSide = found ? -normalize(g_ownP) * (facing ? 1.0 : -1.0) : g_ownN * (side > 0.0 ? 1.0 : -1.0);
	o_origin = ownPoint + (offSide + dir) * g_roTracedErr;
	// (fix54m F2) The restarted ray passes the own shape's reversed sheet (RO_SHEET_SKIP). Only with the own triangle found on a cut-out and the
	// light on its visible side (looking from the cloth's other face, the sheet in the way is the cloth itself: that side keeps its shadow); the
	// own triangle's facing for this direction tells which candidates are the other sheet.
	[branch] if ((g_roFix & kRoFixSheet) != 0u && found && facing && (g_ownState & kOwnCut) != 0u)
	{
		g_roSheetOrigin = o_origin;
		g_roSheetFront = facing != ((g_ownState & kOwnFront) != 0u);
		g_roSheetCos = max(abs(dot(dir, g_ownN)), 0.05);
	}
	else
	{
		g_roSheetOrigin = 1.0e30;
	}
	return true;
}
#endif  // RAY_ORIGIN_HLSLI
