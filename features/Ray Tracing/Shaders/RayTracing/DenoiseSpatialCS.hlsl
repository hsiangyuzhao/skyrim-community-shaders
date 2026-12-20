// (45k) Ray Tracing, Denoiser "Penumbra" steps 2 and 3: a separable, geometry-aware blur of this
// frame's traced visibility whose radius follows the penumbra width (built twice: horizontal,
// and with DENOISE_VERTICAL).
//
//   radius (px) = 0.5 * penumbra width / pixel footprint,  penumbra width = 2 * blocker distance * tan(sun cone)
//
// The blocker distance is the average over the 3x3 tiles around the pixel (DenoiseTileCS), so the
// radius is smooth; where those tiles are flat (deep shadow, open light) nothing is filtered,
// and contact shadows (blocker near the receiver) keep a radius below a pixel: they stay sharp.
// Weights: a Gaussian over the radius times a plane-distance test against the depth normal, so
// shadows do not bleed across depth edges. Sky, untraced and skipped pixels are left out.
//   Output: x visibility, y radius in pixels (the vertical pass reuses it; the debug view shows it).
//
// (45l) With DENOISE_HALF (two more variants) it runs on the half-resolution input the tile pass
// wrote (one value per 2x2, -1 = none): a quarter of the pixels, radius and taps in half pixels;
// CombineCS upsamples it. The taps per side come from Extra.w (quality), the radius shrinks with
// distance (Falloff) when kFlagFalloffDenoise is set; the flat-tile early-out is tested first.

#include "RayTracing/Common.hlsli"
#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test (PenumbraSpatialBody.hlsli)
#endif
#if defined(RT_NEW_PATH)  // (A2) the new-path twin (RayTracing GetShader: launch-latched with Visibility Rules New)
#	include "Common/SurfaceNormal.hlsli"
#endif

#if defined(DENOISE_VERTICAL) || defined(DENOISE_HALF)
Texture2D<float2> Source : register(t0);  // the horizontal pass, or (half, horizontal) the tile pass's half input
#else
Texture2D<unorm float4> Source : register(t0);  // Visibility
#endif
Texture2D<float> DepthMask : register(t1);
Texture2D<float4> Tiles : register(t2);
RWTexture2D<float2> Output : register(u0);

#if defined(DENOISE_HALF)
static const int kScale = 2;
#else
static const int kScale = 1;
#endif

// Full-resolution pixel of a filter sample (its top-left pixel at half resolution).
int2 FullPixel(int2 q)
{
	return q * kScale;
}

#if !defined(DENOISE_HALF)
// (U1-3) The trace's own output at full resolution (both passes): a pixel without an answer (Common.hlsli RTSunNoSample) is no sample of its
// neighbours' filter (a filled centre still filters itself and its traced neighbours).
Texture2D<unorm float4> SunCodes : register(t3);
static int2 g_centre = int2(-1, -1);
#endif

bool Traced(int2 q, out float3 Pq)
{
	Pq = 0.0;
#if defined(DENOISE_HALF)
	if (Source[q].x < 0.0)
		return false;
#endif
	const int2 f = FullPixel(q);
	const float sd = DepthMask[f];
	const float d = abs(sd);
#if defined(DENOISE_HALF)
	// The half sample stands for its traced pixels; its top-left one may be the skipped / sky one.
	if (RTIsSky(d))
		return false;
	Pq = RTPosition(f, d);
	return true;
#else
	if (RTIsSky(d) || ((asuint(Band.z) & kFlagTraceSkipped) && sd < 0.0))
		return false;
	if (any(q != g_centre) && RTSunNoSample(SunCodes[f], asuint(Band.z)))
		return false;  // (U1-3)
	Pq = RTPosition(f, d);
	return Pq.x >= Rect.x && Pq.y >= Rect.y && Pq.x <= Rect.z && Pq.y <= Rect.w;
#endif
}

// (53b) The filter itself is Common/PenumbraSpatialBody.hlsli (inputs listed in Common/PenumbraFilter.hlsli), shared with Volumetric
// Shadows' Soft Sun Shadows by Blocker Distance (the shadow-map sun shadows get the same penumbra). These name its inputs, so this
// shader compiles to the same code as before.
#if defined(DENOISE_VERTICAL)
#	define PF_VERTICAL
#endif
#define PF_SCALE kScale
#define PF_SIZE Size.xy
#define PF_FLAGS asuint(Band.z)
#define PF_FLAG_SMOOTH_TILE_RADIUS kFlagSmoothTileRadius
#define PF_FLAG_FALLOFF kFlagFalloffDenoise
#define PF_TAN_CONE Denoise.x
#define PF_MAX_RADIUS Denoise.y
#define PF_MAX_TAPS Extra.w
#define PF_FALLOFF Falloff
#define PF_SOURCE Source
#define PF_DEPTH(f) abs(DepthMask[f])
#define PF_POSITION RTPosition
#define PF_TRACED Traced
#define PF_FULL_PIXEL FullPixel
#define PF_TILES Tiles
#define PF_OUTPUT Output

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
#if !defined(DENOISE_HALF)
	g_centre = int2(dtid.xy);  // (U1-3)
#endif
#include "Common/PenumbraSpatialBody.hlsli"
}
