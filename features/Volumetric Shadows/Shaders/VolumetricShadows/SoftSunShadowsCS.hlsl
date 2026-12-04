// (53b) Volumetric Shadows > Sun Shadow Map > "Soft Sun Shadows by Blocker Distance": the engine's sun shadow mask (red channel)
// gets the penumbra Ray Tracing's Penumbra denoiser gives the traced sun shadow -- wide under high branches, none at contacts --
// with the same formula, the same sun size (Ray Tracing's "Shadow Edge Softness (sun size)") and the same filter code
// (Common/PenumbraSpatialBody.hlsli, Common/PenumbraFilter.hlsli).
//
//   radius (px) = 0.5 * penumbra width / pixel footprint,  penumbra width = 2 * blocker distance * tan(sun cone)
//
// Where Ray Tracing knows the blocker distance from its ray, this pass reads it from the engine's own sun cascades (the array the mask
// was drawn from): for a shadowed pixel, the 4x4 shadow-map texels around its lookup; the texels in front of it (the mask's own depth
// threshold) are its blockers, and their mean depth difference along the light (orthographic: linear) is the distance in game units.
// Passes (all at the render resolution, deterministic: no random rotation, no history):
//   SOFT_SUN_TILES     full res: per 8x8 tile the average blocker distance, the pixels with one, lowest / highest visibility;
//                      per 2x2 the average visibility (the half-resolution filter input, -1 = no valid pixel)
//   SOFT_SUN_BLUR      half res, horizontal; with SOFT_SUN_VERTICAL vertical: Ray Tracing's penumbra filter (DENOISE_HALF)
//   SOFT_SUN_UPSAMPLE  full res: Ray Tracing's upsample; writes the mask (red only, green / blue / alpha copied) into the work texture
//                      that is copied over the mask's render area, and the debug colour
//   SOFT_SUN_OVERLAY   the debug view over the lit scene (as Ray Tracing's OverlayCS)
// Skipped (left as they are): sky, pixels beyond the last cascade (EndSplitDistances.z, the mask has no shadow there). The fade, the
// cascade 1 blend and the character (focus) shadows are already in the mask; the blocker search takes cascade 1 too in the blend.

cbuffer SoftSunCB : register(b0)
{
	row_major float4x4 InvViewProj;  // FrameBuffer::CameraViewProjInverse of the main view (camera-relative), as Ray Tracing's
	uint4 Size;                      // x / y render width / height, z flags, w unused
	float4 Penumbra;                 // x tan(sun cone half angle), y max radius (full pixels), z max taps per side, w max blocker distance
	float4 Falloff;                  // x / y distance fall-off start / end, z radius scale beyond the end (Ray Tracing's sun tier)
};

static const uint kFlagSmoothTileRadius = 1u;  // always set (Ray Tracing: fixed on since 48o)
static const uint kFlagFalloff = 2u;           // the sun tier has a distance fall-off
static const uint kFlagDebug = 4u;             // write the debug colour (penumbra radius view)

static const float kShadowedBelow = 0.999;  // a pixel the mask shadows at all looks for its blockers

float3 Position(int2 p, float depth)
{
	float2 uv = (float2(p) + 0.5) / float2(Size.xy);
	float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
	float4 pos = mul(InvViewProj, clip);
	return pos.xyz / pos.w;
}

bool IsSky(float depth)
{
	return depth >= 0.999999 || depth <= 0.0;
}

// Deferred::CopyShadowData's capture of the sun shadow-mask draw's constants (CopyShadowDataCS.hlsl; ShadowSampling::ShadowData).
struct ShadowData
{
	float4 VPOSOffset;
	float4 ShadowSampleParam;    // fPoissonRadiusScale / iShadowMapResolution in z and w
	float4 EndSplitDistances;    // cascade end distances int xyz, cascade count int z
	float4 StartSplitDistances;  // cascade start ditances int xyz, 4 int z
	float4 FocusShadowFadeParam;
	float4 DebugColor;
	float4 PropertyColor;
	float4 AlphaTestRef;
	float4 ShadowLightParam;  // Falloff in x, ShadowDistance squared in z
	float4x3 FocusShadowMapProj[4];
	float4x3 ShadowMapProj[2][3];
	float4x4 CameraViewProjInverse[2];
};

#if defined(SOFT_SUN_TILES) || defined(SOFT_SUN_UPSAMPLE)
StructuredBuffer<ShadowData> SharedShadowData : register(t3);

/// Inside the cascades (the mask's own test, Utility.hlsl RENDER_SHADOWMASK: device depth against the split depths).
bool InCascades(ShadowData sd, float depth)
{
	return !IsSky(depth) && sd.EndSplitDistances.z >= depth;
}
#endif

#if defined(SOFT_SUN_TILES)
Texture2D<float> Depth : register(t0);         // kPOST_ZPREPASS_COPY (the depth the mask was drawn from)
Texture2D<float4> Mask : register(t1);         // kSHADOW_MASK (r = sun)
Texture2DArray<float> ShadowMap : register(t2);  // the engine's sun cascades (the mask draw's PS t4)
SamplerState PointClamp : register(s0);
RWTexture2D<float4> Tiles : register(u0);
RWTexture2D<float2> Half : register(u1);
RWStructuredBuffer<float4> Diagnostics : register(u2);  // per cascade: texel size x / y (units), units per depth unit; then splits

groupshared float gsSum[64];
groupshared float gsCount[64];
groupshared float gsMin[64];
groupshared float gsMax[64];

/// Mean distance (game units, along the light) from the receiver at P to the texels of cascade c in front of it among the 4x4 around
/// its lookup; 0 = none. a_threshold: the mask's depth bias for that cascade (AlphaTestRef.y cascade 0, .z the others).
/// Receiver plane: each texel is compared with the receiver's own depth at that texel (the surface through P, Px, Py carried into the
/// shadow map: its depth slope per uv from the two screen neighbours), not with P's depth: on ground the light meets at a slant the
/// receiver's own texels a texel or two away are nearer to the light, and a flat comparison would count them as blockers a few units
/// away (shrinking the distance most in the coarser cascade 1: a softness step at the cascade blend).
float CascadeBlocker(ShadowData sd, uint c, float a_threshold, float3 P, float3 Px, float3 Py)
{
	const float4x3 m = sd.ShadowMapProj[0][c];
	const float3 ls = mul(transpose(m), float4(P, 1.0));
	const float3 lsx = mul(transpose(m), float4(Px, 1.0)) - ls;
	const float3 lsy = mul(transpose(m), float4(Py, 1.0)) - ls;
	uint w, h, e;
	ShadowMap.GetDimensions(w, h, e);
	const float2 size = float2(w, h);
	// Orthographic: depth is linear along the light; length of the depth row = depth units per game unit.
	const float depthPerUnit = length(float3(m[0][2], m[1][2], m[2][2]));
	// Depth slope per uv: solve [lsx.xy; lsy.xy] g = (lsx.z, lsy.z); none where the two steps are (nearly) parallel in the map; at most
	// 16 game units of depth per texel (grazing light).
	float2 g = 0.0;
	{
		const float det = lsx.x * lsy.y - lsx.y * lsy.x;
		if (abs(det) > 1e-14)
			g = float2(lsy.y * lsx.z - lsx.y * lsy.z, lsx.x * lsy.z - lsy.x * lsx.z) / det;
		const float2 gMax = 16.0 * depthPerUnit * size;
		g = clamp(g, -gMax, gMax);
	}
	// Texel-centre coordinates of the lookup; the window is texels b - 1 .. b + 2 (two by two per Gather at the shared corner b + 2k:
	// x = (col 0, row 1), y = (1, 1), z = (1, 0), w = (0, 0) of texels corner - 1 .. corner).
	const float2 b = floor(ls.xy * size - 0.5);
	float sum = 0.0, count = 0.0;
	[unroll] for (uint k = 0; k < 4; ++k)
	{
		const float2 corner = b + float2((k & 1u) * 2.0, (k >> 1u) * 2.0);
		const float4 z = ShadowMap.GatherRed(PointClamp, float3(corner / size, float(c)));
		const float2 t0 = (corner - 0.5) / size - ls.xy, t1 = (corner + 0.5) / size - ls.xy;
		const float4 receiver = ls.z + g.x * float4(t0.x, t1.x, t1.x, t0.x) + g.y * float4(t1.y, t1.y, t0.y, t0.y);
		const float4 blocker = z < receiver - a_threshold ? 1.0 : 0.0;
		sum += dot(blocker, receiver - z);
		count += dot(blocker, 1.0);
	}
	if (count <= 0.0)
		return 0.0;
	return max(sum / count, 0.0) / max(depthPerUnit, 1e-12);
}

/// The blocker distance of a shadowed pixel (0 = none found): the cascade the mask used (Utility.hlsl's rules); in the cascade 0 / 1
/// blend, cascade 1 when cascade 0 has none.
float BlockerDistance(ShadowData sd, float depth, float3 P, float3 Px, float3 Py)
{
	uint c = 0;
	float threshold = sd.AlphaTestRef.y;
	if (2.5 < sd.EndSplitDistances.w && sd.EndSplitDistances.y < depth) {
		c = 2;
		threshold = sd.AlphaTestRef.z;
	} else if (sd.EndSplitDistances.x < depth) {
		c = 1;
		threshold = sd.AlphaTestRef.z;
	}
	float d = CascadeBlocker(sd, c, threshold, P, Px, Py);
	[branch] if (d <= 0.0 && c == 0 && sd.StartSplitDistances.y < depth)
		d = CascadeBlocker(sd, 1, sd.AlphaTestRef.z, P, Px, Py);
	return min(d, Penumbra.w);
}
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID, uint gi : SV_GroupIndex) {
	const int2 p = int2(dtid.xy);
	const ShadowData sd = SharedShadowData[0];
	float sum = 0.0, count = 0.0, lo = 2.0, hi = -1.0;
	if (all(dtid.xy < Size.xy)) {
		const float depth = Depth[p];
		if (InCascades(sd, depth)) {
			const float v = Mask[p].x;
			lo = v;
			hi = v;
			[branch] if (v < kShadowedBelow)
			{
				// The receiver's neighbours (per axis the one with the smaller depth step, as the penumbra filter's plane).
				const int2 maxP = int2(Size.xy) - 1;
				const int2 pl = int2(max(p.x - 1, 0), p.y), pr = int2(min(p.x + 1, maxP.x), p.y);
				const int2 pu = int2(p.x, max(p.y - 1, 0)), pd = int2(p.x, min(p.y + 1, maxP.y));
				const float dl = Depth[pl], dr = Depth[pr], du = Depth[pu], dd = Depth[pd];
				const int2 px = abs(dl - depth) < abs(dr - depth) ? pl : pr;
				const int2 py = abs(du - depth) < abs(dd - depth) ? pu : pd;
				const float d = BlockerDistance(sd, depth, Position(p, depth), Position(px, Depth[px]), Position(py, Depth[py]));
				if (d > 0.0) {
					sum = d;
					count = 1.0;
				}
			}
		}
	}
	gsSum[gi] = sum;
	gsCount[gi] = count;
	gsMin[gi] = lo;
	gsMax[gi] = hi;
	GroupMemoryBarrierWithGroupSync();
	// One thread per 2x2: the valid pixels' average visibility (gsMin holds the pixel's own visibility, 2 = none), as DenoiseTileCS.
	if (((gtid.x | gtid.y) & 1u) == 0u) {
		float hv = 0.0, hn = 0.0;
		[unroll] for (uint k = 0; k < 4; ++k)
		{
			const float v = gsMin[gi + (k & 1u) + (k >> 1u) * 8u];
			if (v <= 1.0) {
				hv += v;
				hn += 1.0;
			}
		}
		const uint2 h = dtid.xy / 2u;
		if (all(h < (Size.xy + 1u) / 2u))
			Half[h] = float2(hn > 0.0 ? hv / hn : -1.0, hn);
	}
	GroupMemoryBarrierWithGroupSync();  // the reduction below overwrites gsMin
	[unroll] for (uint s = 32u; s > 0u; s >>= 1u)
	{
		if (gi < s) {
			gsSum[gi] += gsSum[gi + s];
			gsCount[gi] += gsCount[gi + s];
			gsMin[gi] = min(gsMin[gi], gsMin[gi + s]);
			gsMax[gi] = max(gsMax[gi], gsMax[gi + s]);
		}
		GroupMemoryBarrierWithGroupSync();
	}
	if (gi == 0u) {
		const float c = gsCount[0];
		Tiles[gid.xy] = float4(c > 0.0 ? gsSum[0] / c : 0.0, c, gsMin[0], gsMax[0]);
		if (all(gid.xy == 0u)) {
			// Diagnostics: texel size of each cascade in game units from its matrix (uv per unit = length of the x / y rows).
			uint w, h, e;
			ShadowMap.GetDimensions(w, h, e);
			[unroll] for (uint k = 0; k < 3; ++k)
			{
				const float4x3 m = sd.ShadowMapProj[0][k];
				const float ux = length(float3(m[0][0], m[1][0], m[2][0])), uy = length(float3(m[0][1], m[1][1], m[2][1]));
				const float uz = length(float3(m[0][2], m[1][2], m[2][2]));
				Diagnostics[k] = float4(ux > 0.0 ? 1.0 / (ux * float(w)) : 0.0, uy > 0.0 ? 1.0 / (uy * float(h)) : 0.0, uz > 0.0 ? 1.0 / uz : 0.0, 0.0);
			}
			Diagnostics[3] = float4(sd.EndSplitDistances.w, float(w), float(e), sd.ShadowSampleParam.z * float(w));
		}
	}
}
#endif  // SOFT_SUN_TILES

#if defined(SOFT_SUN_BLUR)
Texture2D<float2> Source : register(t0);  // horizontal: the tile pass's half input; vertical: the horizontal pass
Texture2D<float> Depth : register(t1);
Texture2D<float4> Tiles : register(t2);
RWTexture2D<float2> Output : register(u0);

static const int kScale = 2;

int2 FullPixel(int2 q)
{
	return q * kScale;
}

// The half sample stands for its valid pixels (-1 = none); its top-left one may be the sky one (Ray Tracing's DENOISE_HALF Traced).
bool Traced(int2 q, out float3 Pq)
{
	Pq = 0.0;
	if (Source[q].x < 0.0)
		return false;
	const int2 f = FullPixel(q);
	const float d = Depth[f];
	if (IsSky(d))
		return false;
	Pq = Position(f, d);
	return true;
}

#	if defined(SOFT_SUN_VERTICAL)
#		define PF_VERTICAL
#	endif
#	define PF_SCALE kScale
#	define PF_SIZE Size.xy
#	define PF_FLAGS Size.z
#	define PF_FLAG_SMOOTH_TILE_RADIUS kFlagSmoothTileRadius
#	define PF_FLAG_FALLOFF kFlagFalloff
#	define PF_TAN_CONE Penumbra.x
#	define PF_MAX_RADIUS Penumbra.y
#	define PF_MAX_TAPS Penumbra.z
#	define PF_FALLOFF Falloff
#	define PF_SOURCE Source
#	define PF_DEPTH(f) Depth[f]
#	define PF_POSITION Position
#	define PF_TRACED Traced
#	define PF_FULL_PIXEL FullPixel
#	define PF_TILES Tiles
#	define PF_OUTPUT Output

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
#	include "Common/PenumbraSpatialBody.hlsli"
}
#endif  // SOFT_SUN_BLUR

#if defined(SOFT_SUN_UPSAMPLE)
Texture2D<float> Depth : register(t0);
Texture2D<float4> Mask : register(t1);
Texture2D<float2> Denoised : register(t2);  // the vertical pass (half resolution): visibility (-1 = none), radius in half pixels
RWTexture2D<unorm float4> OutMask : register(u0);
RWTexture2D<unorm float4> DebugColor : register(u1);

int2 HalfSize()
{
	return int2((Size.xy + 1u) / 2u);
}

#	define PF_UPSAMPLE
#	define PF_UP_RAW(p) Mask[p].x
#	define PF_UP_HALF_SIZE HalfSize
#	define PF_UP_DENOISED Denoised
#	define PF_POSITION Position
#	define PF_DEPTH(f) Depth[f]
#	include "Common/PenumbraFilter.hlsli"

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= Size.xy))
		return;
	const int2 p = int2(dtid.xy);
	float4 mask = Mask[p];
	const float depth = Depth[p];
	float radiusFull = 0.0;
	[branch] if (InCascades(SharedShadowData[0], depth))
	{
		const float dist = length(Position(p, depth));
		mask.x = PenumbraUpsample(p, dist, radiusFull);
	}
	OutMask[p] = mask;
	[branch] if (Size.z & kFlagDebug)
	{
		// Penumbra radius: none (clear), small = blue, up to the maximum = red (Ray Tracing's Penumbra view).
		float4 debug = 0.0;
		const float r = radiusFull / max(Penumbra.y, 1.0);
		if (r > 0.0)
			debug = float4(saturate(r * 2.0), saturate(1.0 - abs(r - 0.5) * 2.0), saturate(1.0 - r * 2.0), 0.6);
		DebugColor[p] = debug;
	}
}
#endif  // SOFT_SUN_UPSAMPLE

#if defined(SOFT_SUN_OVERLAY)
Texture2D<unorm float4> DebugColor : register(t0);
RWTexture2D<float4> Scene : register(u0);

// Ray Tracing's OverlayCS: a light tint so the geometry underneath stays readable.
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= Size.xy))
		return;
	const float4 debug = DebugColor[dtid.xy];
	if (debug.a <= 0.0)
		return;
	float4 color = Scene[dtid.xy];
	const float3 tint = lerp(dot(debug.rgb, float3(0.3333, 0.3333, 0.3333)).xxx, debug.rgb, 0.8) * 0.6;
	color.rgb = lerp(color.rgb, tint, saturate(debug.a * 0.6));
	Scene[dtid.xy] = color;
}
#endif  // SOFT_SUN_OVERLAY
