// (46f) Ray-traced ambient occlusion: the mix with Screen Space GI's AO, written into the texture SSGI's AO
// consumers read this frame (DeferredComposite t10, SSRT t9: occlusion, they take 1 - value as visibility).
//
//   w      = the RT weight: traced, inside the traced area, fading back to SSGI's AO with distance (TraceAOCS .g),
//            times the RT fade-in after a loading screen
//   rtVis  = 1 - (1 - filtered RTAO) * strength
//   (46t)  two scales (kFlagDetail): rtVis = (1 - (1 - filtered far term) * strength) x (1 - (1 - filtered detail) * detail
//          strength) -- the far term is the visibility beyond the detail length given the near range is open, so each
//          occluder is counted once (see TraceAOCS)
//   mode "RTAO (keeps SSGI contact AO)": rtVis * contact (the contact AO's visibility; SSGI's main AO is replaced)
//          (49h) kFlagContactOnce: large x min(detail, contact) instead
//   mode "Darker of RTAO and SSGI AO":   min(rtVis, 1 - SSGI's whole AO)
//   out    = lerp(SSGI's AO, 1 - mixed, w)
// Split (debug): the right half keeps SSGI's AO as before, a line marks the middle.
// Terrain and grass are not in the TLAS: their own occlusion comes from the contact AO (or SSGI in "Darker").

#include "RayTracing/RTAOCommon.hlsli"

Texture2D<unorm float> RTAO : register(t0);    // filtered (and history-blended) visibility (two scales: the far term)
Texture2D<float4> Raw : register(t1);          // (47h float: RGBA16F or RGBA8) TraceAOCS: r this frame's ray, g RT weight, (46t) b far weight, a near visibility
Texture2D<unorm float> SsgiAo : register(t2);  // SSGI's own AO this frame (occlusion; contact AO folded in)
Texture2D<unorm float> Contact : register(t3); // SSGI's contact AO visibility (kFlagContact)
Texture2D<unorm float> DetailAO : register(t4); // (46t) filtered (and history-blended) detail visibility (kFlagDetail)
Texture2D<unorm float4> NormalDebug : register(t5);  // (47k) AONormalPrepCS's Smooth Normals debug view (kFlagNormalDebug)
RWTexture2D<unorm float> Output : register(u0);
RWTexture2D<unorm float4> Debug : register(u1);
// (U1-3) RayTracing::NaCounterUAV (NoAnswerFill.hlsli kNaWordAoFilled / kNaWordAoFallback; a null view when it could not be made: no count).
RWByteAddressBuffer NaCounter : register(u2);
// (U1-3) This frame's filtered textures, read at a pixel without an answer: the history passes keep its own value out of their history (they
// store its reprojected history there, or its valid neighbours'), so its value for this frame is the filter's.
Texture2D<unorm float> NaFiltered : register(t13);        // the large-scale filter's output (aoFiltered)
Texture2D<unorm float> NaDetailFiltered : register(t14);  // the detail filter's output (aoDetailFiltered; kFlagDetail)

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= Size.xy))
		return;
	const int2 p = int2(dtid.xy);
	const float ssgiOcclusion = saturate(SsgiAo[p]);
	const float4 raw = Raw[p];
	// (U1-3) A pixel without an answer (RTAOCommon.hlsli RawNoAnswer): the large-scale filter filled it from its surface (its value is stored
	// x kAoNaFillScale) -- then it is composited as a traced pixel with the RT weight it would have had (raw.r) --, or found no support there
	// (kAoNaNoSupport, also every group the filters or the history pass skipped): SSGI's AO, the answer without ray tracing. Each counted.
	const bool noAnswer = RawNoAnswer(raw);
	bool naFilled = false;
	[branch] if (noAnswer)
	{
		const float naLarge = NaFiltered[p];
		naFilled = naLarge < kAoNaNoSupport;
		uint previousNa;
		NaCounter.InterlockedAdd((naFilled ? kNaWordAoFilled : kNaWordAoFallback) * 4u, 1u, previousNa);
	}
	// No support: weight 0 = SSGI's AO exactly (lerp(x, y, 0) = x; with Filter Only Where Traced the early-out below).
	const float weight = noAnswer ? (naFilled ? saturate(raw.r * Params.w) : 0.0) : saturate(raw.g * Params.w);
	// (47r) RTAO: Filter Only Where Traced: not traced = SSGI's AO exactly (lerp(x, y, 0) = x); the filtered textures are not read (the
	// filter skipped most such pixels). Not with a debug view (the flag is off then).
	[branch] if ((Size.z & kFlagTileSkip) && !(weight > 0.0))
	{
		Output[p] = ssgiOcclusion;
		return;
	}
	const float largeVis = 1.0 - saturate((1.0 - (noAnswer ? saturate(NaFiltered[p] / kAoNaFillScale) : RTAO[p])) * Params.x);
	const bool detail = (Size.z & kFlagDetail) != 0;
	const float detailVis = detail ? 1.0 - saturate((1.0 - (noAnswer ? NaDetailFiltered[p] : DetailAO[p])) * Detail.x) : 1.0;
	const float rtVis = largeVis * detailVis;
	float mixed;
	[branch] if (Size.z & kFlagDarker)
	{
		mixed = min(rtVis, 1.0 - ssgiOcclusion);
	}
	else
	{
		const float contact = (Size.z & kFlagContact) ? saturate(Contact[p]) : 1.0;
		// (49h) Count Contact Once: large x min(detail, contact) (each crease darkened once); off: large x detail x contact (49g).
		mixed = (Size.z & kFlagContactOnce) ? largeVis * min(detailVis, contact) : rtVis * contact;
	}
	float occlusion = lerp(ssgiOcclusion, 1.0 - mixed, weight);
	const bool rightHalf = (Size.z & kFlagSplit) && dtid.x >= Size.x / 2u;
	if (rightHalf)
		occlusion = ssgiOcclusion;
	Output[p] = occlusion;

	[branch] if (Size.w != 0u)
	{
		const float4 notTraced = float4(0.1, 0.2, 1.0, 0.35);
		float4 debug = 0.0;
		if (Size.w == kViewRaw) {
			// White = the ray found nothing, black = blocked; blue tint = not traced (SSGI's AO there).
			// (46t) Two scales: the far segment; orange = no far sample (the near segment of that direction was blocked).
			if (weight <= 0.0)
				debug = notTraced;
			else if ((Size.z & kFlagValidity) && RawFarWeight(raw.b) <= 0.0)
				debug = float4(1.0, 0.5, 0.1, 1.0);
			else
				debug = float4(raw.rrr, 1.0);
		} else if (Size.w == kViewFiltered) {
			// The (large-scale) RTAO visibility after the filter (and history), with Strength, as it enters the mix.
			debug = weight > 0.0 ? float4(largeVis.xxx, 1.0) : notTraced;
		} else if (Size.w == kViewSplit) {
			const uint middle = Size.x / 2u;
			debug = (dtid.x + 1u >= middle && dtid.x <= middle + 1u) ? float4(1.0, 1.0, 0.2, 1.0) : float4(0.0, 0.0, 0.0, 0.0);
		} else if (Size.w == kViewRawDetail) {
			// (46t) This frame's near segments: the open share (white all open, black all blocked); magenta = detail off.
			debug = !detail ? float4(0.8, 0.1, 0.8, 0.35) : (weight > 0.0 ? float4(raw.aaa, 1.0) : notTraced);
		} else if (Size.w == kViewFilteredDetail) {
			// (46t) The detail term after its filter (and history), with Detail Strength.
			debug = !detail ? float4(0.8, 0.1, 0.8, 0.35) : (weight > 0.0 ? float4(detailVis.xxx, 1.0) : notTraced);
		} else if (Size.w == kViewFinal) {
			// (46t) What the lighting gets: 1 - the final occlusion (RTAO mixed with SSGI's AO), everywhere.
			debug = float4((1.0 - occlusion).xxx, 1.0);
		} else if (Size.w >= kViewNormalConfidence && Size.w <= kViewNormalNg) {
			// (47k) Smooth Normals: written by AONormalPrepCS this frame (blue tint: it did not run, e.g. Smooth Normals off).
			debug = (Size.z & kFlagNormalDebug) ? NormalDebug[p] : notTraced;
		} else if (Size.w == kViewHistory) {
			// (47n) Written by RTAOTemporalCS (Temporal v2) this frame; without v2 a blue tint.
			if (Size.z & kFlagTemporalV2)
				return;
			debug = notTraced;
		}
		Debug[p] = debug;
	}
}
