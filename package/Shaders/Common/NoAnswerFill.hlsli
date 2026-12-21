#ifndef NO_ANSWER_FILL_HLSLI
#define NO_ANSWER_FILL_HLSLI
// (U1-3, contract "character RT shadow" U1-3) A pixel with NO ANSWER -- the receiving surface's entry (src/Features/RayTracing/Shaders/
// SurfaceHit.hlsli SurfaceHitAt) could not tell its surface: a traced character surface met but none accepted, more than one surface, a geometry
// of an older version without a bound -- is a MISSING SAMPLE, never a valid one. It is filled from a valid neighbour on the same surface; only a
// pixel without such a neighbour falls back to its channel's answer without ray tracing (and is counted on its own).
//
// THE same-surface test of every channel's fill (the D3D12 traces and the D3D11 consumers alike). A donor q of the pixel p:
//   (1) has a valid answer in that channel: traced, not without an answer, not itself filled (a filled value is never a donor). Each caller
//       tests its own channel's encoding for this;
//   (2) (F2-D) has p's surface identity: the one word the entry makes from this frame's geometry (SurfaceHit.hlsli SurfaceIdentityOf: the found
//       character surface's key and geometry, a world surface, or for p without an answer the nearest traced character surface it met). The
//       D3D12 kernels read it from the entry's record; the D3D11 consumers from the one copy SurfaceIdentityStore (Visibility.hlsli) writes per
//       frame (Backend's surface identity texture; 0 = not asked: never the same surface). Last frame's raster marks take no part;
//   (3) lies on p's surface by depth continuity: HR_AcceptAt(distQ - distP, distP, 0, row), with the existing same-surface rows -- kHRRtFill
//       inside the D3D12 sun trace's group (its own group fill's row), kHRPlane in the D3D11 consumers (their filters' gate). No new parameter.
// Includer: Common/HistoryReproject.hlsli first.

// The reach of a fill: rings 1 - 7 around the pixel (the D3D12 sun trace's 8 x 8 group: every pixel of it; the D3D11 fills search as far).
static const int kNaFillRings = 7;

/// (2): does q carry p's surface identity (an identity of 0 -- not asked, none this frame -- matches nothing)?
bool NaIdentityMatch(uint a_idP, uint a_idQ)
{
	return a_idP != 0u && a_idP == a_idQ;
}
/// (2) + (3): may q (its surface identity, distance from the camera) fill the pixel p without an answer?
bool NaSameSurface(uint a_idP, uint a_idQ, float a_distP, float a_distQ, HR_Row a_row)
{
	return NaIdentityMatch(a_idP, a_idQ) && HR_AcceptAt(a_distQ - a_distP, a_distP, 0.0, a_row);
}

#if defined(NA_SURF_ID_REGISTER)
// (F2-D) The D3D11 consumers' copy of the identity (2): Backend's surface identity texture (R32_UINT, RayTracing::NaSurfIdSRV), bound at the
// includer's register NA_SURF_ID_REGISTER (t28 in every D3D11 consumer: RayTracing::BindNaSurfId) by the C++ before each consumer's dispatch.
Texture2D<uint> NaSurfId : register(NA_SURF_ID_REGISTER);
/// The surface identity of pixel a_p (0: not asked, or no identity this frame -- a_on false: no pass wrote it -- then no pixel has a donor).
uint NaIdentityAt(int2 a_p, bool a_on)
{
	return a_on ? NaSurfId[a_p] : 0u;
}
#endif

// The D3D11 consumers' counters (RayTracing::NaCounterUAV: one raw buffer, cleared every frame, read back by RayTracing::ReadNaCounter): the
// fills and fall-backs decided there. The D3D12 traces count their own (the no-answer pixels of every channel, the sun's fills and fall-backs,
// the hair pass's) in their RayCounter words.
static const uint kNaWordPointFilled = 0u;     // point lights: no-answer pixels filled from a donor (PointDenoiseV2FastCS / PointDenoiseV2CS)
static const uint kNaWordPointFallback = 1u;   //   ... with no donor: the lamps' own shadows (the empty slots)
static const uint kNaWordAoFilled = 2u;        // RTAO: no-answer pixels the large-scale filter filled (RTAOCompositeCS)
static const uint kNaWordAoFallback = 3u;      //   ... with no support: SSGI's AO
static const uint kNaWordReflectFilled = 4u;   // reflections: no-answer pixels the band resolve filled (SSRT, into REBLUR when it runs)
static const uint kNaWordReflectFallback = 5u; //   ... with no donor (or Band Resolve off): screen-space reflection + cubemap
static const uint kNaWordRemFilled = 6u;       // point-light remainder: no-answer pixels filled from a donor (PointRemainderCS)
static const uint kNaWordRemFallback = 7u;     //   ... with no donor: no remainder sample (the lamps' own shadows)
static const uint kNaWords = 8u;
#endif  // NO_ANSWER_FILL_HLSLI
