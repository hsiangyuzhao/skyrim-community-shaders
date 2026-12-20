#ifndef NO_ANSWER_FILL_HLSLI
#define NO_ANSWER_FILL_HLSLI
// (U1-3, contract "character RT shadow" U1-3) A pixel with NO ANSWER -- the receiving surface's entry (src/Features/RayTracing/Shaders/
// SurfaceHit.hlsli SurfaceHitAt) could not tell its surface: a marked pixel it missed, more than one surface, a geometry of an older version
// without a bound -- is a MISSING SAMPLE, never a valid one. It is filled from a valid neighbour on the same surface; only a pixel without such a
// neighbour falls back to its channel's answer without ray tracing (and is counted on its own).
//
// THE same-surface test of every channel's fill (the D3D12 traces and the D3D11 consumers alike). A donor q of the pixel p:
//   (1) has a valid answer in that channel: traced, not without an answer, not itself filled (a filled value is never a donor). Each caller
//       tests its own channel's encoding for this;
//   (2) carries the same DepthMask marks as p (the two low bits, this frame's raster classes: 1 skin, 2 actor; never a part or a character of
//       another class). Only where the marks were made this frame (a_marksOn): otherwise the bits are the depth's own and say nothing;
//   (3) lies on p's surface by depth continuity: HR_AcceptAt(distQ - distP, distP, 0, row), with the existing same-surface rows -- kHRRtFill
//       inside the D3D12 sun trace's group (its own group fill's row), kHRPlane in the D3D11 consumers (their filters' gate). No new parameter;
//   (4) in a D3D12 kernel, where the donors' receiving surfaces are known: is of the NEAREST donor's identity (character key + geometry; a world
//       donor has its own), never a mix of surfaces (NaSameIdentity).
// The pixel without an answer has no identity of its own (the entry found none): (2) - (4) are its "same surface".
// Includer: Common/HistoryReproject.hlsli first.

// The reach of a fill: rings 1 - 7 around the pixel (the D3D12 sun trace's 8 x 8 group: every pixel of it; the D3D11 fills search as far).
static const int kNaFillRings = 7;

/// The marks of a DepthMask value (the signed depth with the marks in its two lowest mantissa bits), 0 where none were made this frame.
uint NaMarks(float a_depthMask, bool a_marksOn)
{
	return a_marksOn ? (asuint(a_depthMask) & 3u) : 0u;
}

/// (2) + (3): may q (marks, distance from the camera) fill the pixel p without an answer?
bool NaSameSurface(uint a_marksP, uint a_marksQ, float a_distP, float a_distQ, HR_Row a_row)
{
	return a_marksP == a_marksQ && HR_AcceptAt(a_distQ - a_distP, a_distP, 0.0, a_row);
}

/// (4) A donor's identity: x its character key with bit 31 set (0: a world surface), y the geometry it is (0xFFFFFFFF: a world surface).
uint2 NaIdentity(bool a_character, uint a_key, uint a_geom)
{
	return a_character ? uint2((a_key & 0xFFFFFFu) | 0x80000000u, a_geom) : uint2(0u, 0xFFFFFFFFu);
}
bool NaSameIdentity(uint2 a_a, uint2 a_b)
{
	return all(a_a == a_b);
}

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
