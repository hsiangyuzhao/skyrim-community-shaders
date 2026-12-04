// (50p) Capture RTAO Frames: this frame's RTAO channels packed into four small textures before the capture copies them (RayTracing.cpp
// DrawAmbientOcclusionImpl, only while a capture records; never otherwise). 14 bytes per render pixel instead of ~44: 96 consecutive
// frames at 2560 x 1440 stay near 5 GB. Missing inputs (a pass that did not run: null views read 0) are named in the frame's meta.
//
//   Pack0 (RGBA8): the raw trace (TraceAOCS u0): r far sample, g RT weight, b far weight x 0.4 + 0.6 moving flag, a near visibility.
//                  The far sample is 0 / 1 (0.5 past the alpha budget), the near visibility k / (1 .. 4): exact in 8 bits.
//                  (53c) b may also be the far-only code (115 + 24 w) / 255 = 115 / 127 / 139 (a moving occluder beyond the detail length
//                  only, "Only Near Hits Shorten the Detail History"): decode with RTAOCommon.hlsli RawFarWeight / RawDynamic / RawDynamicNear.
//   Pack1 (RGBA8): the long ray's blocker (the capture-only record, TraceAOCS kFlagCaptureHit): rg its distance / ray length in 16 bits
//                  (r high byte, 65535 = not blocked), b its flags (1 long ray, 2 character, 4 far sample here, 8 segment fallback,
//                  16 near blocked, 32 dynamic) + 64 where the pixel was traced; a Temporal v2's history length (RTAOTemporalCS .r).
//   Pack2 (RGBA8): RTAOResolveCS (50m): r the far sample it holds, g its age (/ 255, 255 = none); b the filtered broad term (the path that
//                  ran), a the other filter path on the same input (capture only).
//   Pack3 (RG8):   r the broad term after the history (Temporal v2 / 47k), g the final AO the lighting reads (occlusion: 1 - visibility).
// 8 bits for the filtered / history / final values: one step is 1 / 255 = 0.004, far below the dark blob being chased (its swing in the
// raw broad term is 0 -> 1 and in the filtered one well over 0.05); a 16-bit copy would only resolve noise nobody sees.

#include "RayTracing/RTAOCommon.hlsli"

Texture2D<float4> RawIn : register(t0);
Texture2D<unorm float4> HitIn : register(t1);
Texture2D<unorm float2> LengthIn : register(t2);
Texture2D<unorm float4> ResolveIn : register(t3);
Texture2D<unorm float> FilteredIn : register(t4);
Texture2D<unorm float> OtherIn : register(t5);
Texture2D<unorm float> TemporalIn : register(t6);
Texture2D<unorm float> FinalIn : register(t7);
RWTexture2D<unorm float4> Pack0 : register(u0);
RWTexture2D<unorm float4> Pack1 : register(u1);
RWTexture2D<unorm float4> Pack2 : register(u2);
RWTexture2D<unorm float2> Pack3 : register(u3);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= Size.xy))
		return;
	const int2 p = int2(dtid.xy);
	Pack0[p] = saturate(RawIn[p]);
	const float4 hit = HitIn[p];
	// The traced flag (hit .a) moves into bit 6 of the flags byte; .a carries the history length.
	const uint flags = (uint(round(hit.b * 255.0)) & 63u) | (hit.a > 0.5 ? 64u : 0u);
	Pack1[p] = float4(hit.r, hit.g, float(flags) / 255.0, LengthIn[p].r);
	const float4 resolve = ResolveIn[p];
	Pack2[p] = float4(resolve.r, resolve.g, FilteredIn[p], OtherIn[p]);
	Pack3[p] = float2(TemporalIn[p], FinalIn[p]);
}
