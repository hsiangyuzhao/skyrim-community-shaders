#ifndef POINT_NO_ANSWER_HLSLI
#define POINT_NO_ANSWER_HLSLI
// (U1-3, contract "character RT shadow" U1-3) The point lights' pixels WITHOUT AN ANSWER in the D3D11 consumers: THE marker test and THE donor
// search of every pass that reads them (PointDenoiseV2FastCS, PointDenoiseV2CS, PointDenoiseV2StabCS, PointDenoiseV2FixCS, PointResolveCS,
// PointRemainderCS), so that no two passes can take a different donor for the same pixel.
//
// TracePointLightsCS (the RO_SURFACE_HIT variants) traces nothing from a pixel whose receiving surface its entry could not tell, and writes it
// with the existing "no ray-traced answer" codes -- no slot (PLIdx 0), no remainder sample -- marked in fields those codes leave unread:
// PLVis 0 (an empty pixel has 1: an empty slot's value is never read, its id is 0) and, with the remainder, PLRem.z 1 (a pixel without a
// remainder sample has z 0: z is read only with a sample). An old-rule frame never writes either marker.
//
// Such a pixel is a missing sample: it takes the WHOLE raw input of the nearest valid donor on its surface (package/Shaders/Common/
// NoAnswerFill.hlsli: (F2-D) the same surface identity, depth continuity by kHRPlane, the D3D11 consumers' row; rings 1 .. kNaFillRings, then the smallest
// |dx| + |dy|, then the scan order) as ITS OWN input; it starts no history and is no sample of any neighbour (neighbours read the raw inputs,
// where it is still empty). No donor: it stays the empty encoding (Lighting goes on with the lamps' own shadows). The raw inputs are never
// written, so a filled value is never a donor.
// Includer: RayTracing/Common.hlsli (Size, RTPosition, RTIsSky) first.
#include "Common/HistoryReproject.hlsli"
#define NA_SURF_ID_REGISTER t28  // (F2-D) NoAnswerFill.hlsli NaSurfId: the entry's per-pixel surface identity (RayTracing::BindNaSurfId)
#include "Common/NoAnswerFill.hlsli"

// PointDenoiseCB PLParams.z (DenoiseCB.h kFlagNaIdentity): (F2-D) the surface identity texture was written this frame (Backend SurfIdSRV).
static const uint kPLFlagNaIdentity = 4194304u;

/// The slots' marker: no slot and PLVis 0 (a_vis, a_idx: the trace's raw PLVis / PLIdx at the pixel).
bool PLNoAnswer(float4 a_vis, float4 a_idx)
{
	return all(a_idx == 0.0) && all(a_vis == 0.0);
}
/// The remainder's marker: no remainder sample and PLRem.z 1.
bool PLRemNoAnswer(float4 a_rem)
{
	return a_rem.y < 0.5 && a_rem.z * 255.0 > 254.5;
}

static const uint kPLNaSlots = 0u;      // a donor of the slots: any pixel without the slots' marker (an empty pixel answers "no lamp")
static const uint kPLNaRemainder = 1u;  // a donor of the remainder: a pixel with a remainder sample (a_a = PLRem; a_b unread)
static const int2 kPLNaNone = int2(-1, -1);

/// THE donor of the pixel a_p without an answer (kPLNaNone: none within the reach). a_a / a_b: kPLNaSlots the raw PLVis / PLIdx,
/// kPLNaRemainder the raw PLRem (twice); a_depthMask: DepthMask (the signed depth); a_idOn: the identity texture is this frame's (F2-D).
int2 PLNaDonor(uint a_kind, Texture2D<unorm float4> a_a, Texture2D<unorm float4> a_b, Texture2D<float> a_depthMask, int2 a_p, bool a_idOn)
{
	int2 found = kPLNaNone;
	const float dmP = a_depthMask[a_p];
	const float dP = abs(dmP);
	[branch] if (!RTIsSky(dP))
	{
		const float distP = length(RTPosition(a_p, dP));
		const uint idP = NaIdentityAt(a_p, a_idOn);  // (F2-D)
		const int2 maxP = int2(Size.xy) - 1;
		// Ring by ring outwards; the first ring holding a donor ends the search (found is set there).
		[loop] for (int ring = 1; ring <= kNaFillRings && found.x < 0; ++ring)
		{
			int nearest = 1000;
			[loop] for (int oy = -ring; oy <= ring; ++oy)
			{
				[loop] for (int ox = -ring; ox <= ring; ++ox)
				{
					const int2 q = a_p + int2(ox, oy);
					if (max(abs(ox), abs(oy)) != ring || any(q < 0) || any(q > maxP) || abs(ox) + abs(oy) >= nearest)
						continue;
					const float dmQ = a_depthMask[q];
					const float dQ = abs(dmQ);
					if (RTIsSky(dQ))
						continue;
					const bool valid = a_kind == kPLNaSlots ? !PLNoAnswer(a_a[q], a_b[q]) : a_a[q].y > 0.5;
					if (!valid || !NaSameSurface(idP, NaIdentityAt(q, a_idOn), distP, length(RTPosition(q, dQ)), kHRPlane))
						continue;
					nearest = abs(ox) + abs(oy);
					found = q;
				}
			}
		}
	}
	return found;
}

/// The pixel whose slots (ids, rays, slots 4 - 5) a_p takes: a_p itself, or for a pixel without an answer its donor (kPLNaNone: none).
int2 PLSlotSource(Texture2D<unorm float4> a_vis, Texture2D<unorm float4> a_idx, Texture2D<float> a_depthMask, int2 a_p, bool a_idOn)
{
	int2 src = a_p;
	[branch] if (PLNoAnswer(a_vis[a_p], a_idx[a_p]))
	{
		src = PLNaDonor(kPLNaSlots, a_vis, a_idx, a_depthMask, a_p, a_idOn);
	}
	return src;
}
#endif  // POINT_NO_ANSWER_HLSLI
