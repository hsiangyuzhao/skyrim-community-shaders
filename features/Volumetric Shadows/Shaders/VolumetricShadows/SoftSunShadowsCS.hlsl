// (53b) Volumetric Shadows > Sun Shadow Map > "Soft Sun Shadows by Blocker Distance": the engine's sun shadow mask (red channel)
// gets the penumbra Ray Tracing's Penumbra denoiser gives the traced sun shadow -- wide under high branches, none at contacts --
// with the same formula, the same sun size (Ray Tracing's "Shadow Edge Softness (sun size)") and the same filter code (the upsample
// from Common/PenumbraFilter.hlsli; (53d) the blur is a copy of Common/PenumbraSpatialBody.hlsli below, extended for the RT-matched width).
//
//   radius (px) = 0.5 * penumbra width / pixel footprint,  penumbra width = 2 * blocker distance * tan(sun cone)
//
// Where Ray Tracing knows the blocker distance from its ray, this pass reads it from the engine's own sun cascades (the array the mask
// was drawn from): for a shadowed pixel, the 4x4 shadow-map texels around its lookup; the texels in front of it (the mask's own depth
// threshold) are its blockers, and their mean depth difference along the light (orthographic: linear) is the distance in game units.
// (53d) RT-Matched Penumbra Width (kFlagRtMatched, default on): Ray Tracing's sun penumbra is wider than its denoiser alone -- every ray
// samples the whole sun disc (a penumbra of full width W = 2 d tan(cone), sigma W / 4), the denoiser (capped at its tier radius) comes on
// top. 53b reproduced the denoiser stage only. Now the blur's sigma is sqrt((W/4)^2 + (0.456 min(W/2, tier radius))^2), its radius
// sigma / 0.456 (the Gaussian below), capped at Falloff.w (64 full px); up to 16 taps per side; and the uniform-tile test and the blocker
// distance of pixels with no blocker in their own 3x3 tiles look over (2 Size.w + 1)^2 tiles (Size.w = cap / 8: the widest blur cannot
// reach a pixel the test skips), from SOFT_SUN_DILATE. The blur body is this file's own copy of Ray Tracing's (Ray Tracing unchanged).
// Passes (all at the render resolution, deterministic: no random rotation, no history):
//   SOFT_SUN_TILES     full res: per 8x8 tile the average blocker distance, the pixels with one, lowest / highest visibility;
//                      per 2x2 the average visibility (the half-resolution filter input, -1 = no valid pixel)
//   SOFT_SUN_DILATE    (53d) tile grid, horizontal; with SOFT_SUN_VERTICAL vertical: the tiles over +-Size.w tiles (sum / count / min / max)
//   SOFT_SUN_BLUR      half res, horizontal; with SOFT_SUN_VERTICAL vertical: Ray Tracing's penumbra filter (DENOISE_HALF)
//   SOFT_SUN_UPSAMPLE  full res: Ray Tracing's upsample; writes the mask (red only, green / blue / alpha copied) into the work texture
//                      that is copied over the mask's render area, and the debug colour
//   SOFT_SUN_OVERLAY   the debug view over the lit scene (as Ray Tracing's OverlayCS)
// Skipped (left as they are): sky, pixels beyond the last cascade (EndSplitDistances.z, the mask has no shadow there). The fade, the
// cascade 1 blend and the character (focus) shadows are already in the mask; the blocker search takes cascade 1 too in the blend.

#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"  // (stage C) the one same-surface test

#endif
cbuffer SoftSunCB : register(b0)
{
	row_major float4x4 InvViewProj;  // FrameBuffer::CameraViewProjInverse of the main view (camera-relative), as Ray Tracing's
	uint4 Size;                      // x / y render width / height, z flags, w (53d) dilation radius in tiles (kFlagRtMatched)
	float4 Penumbra;                 // x tan(sun cone half angle), y denoiser max radius (full pixels), z max taps per side, w max blocker distance
	float4 Falloff;                  // x / y distance fall-off start / end, z radius scale beyond the end (Ray Tracing's sun tier),
									 // w (53d) blur radius cap (full pixels) with kFlagRtMatched
};

static const uint kFlagSmoothTileRadius = 1u;  // always set (Ray Tracing: fixed on since 48o)
static const uint kFlagFalloff = 2u;           // the sun tier has a distance fall-off
static const uint kFlagDebug = 4u;             // write the debug colour (penumbra radius view)
static const uint kFlagRtMatched = 8u;         // (53d) RT-Matched Penumbra Width (off: 53b's width, denoiser stage only)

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

#if defined(SOFT_SUN_DILATE)
// (53d) The tiles over +-Size.w tiles along one axis (the index clamped at the grid edge per axis, as the blur's 3x3 neighbourhood):
// horizontal: Tiles (average distance, count, lowest, highest visibility) in, (distance sum, count, lowest, highest) out;
// vertical: the horizontal result in, (average distance, count, lowest, highest) out.
Texture2D<float4> Source : register(t0);
RWTexture2D<float4> Output : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int2 tiles = int2((Size.xy + 7u) / 8u);
	const int2 t = int2(dtid.xy);
	if (any(t >= tiles))
		return;
#	if defined(SOFT_SUN_VERTICAL)
	const int2 axis = int2(0, 1);
#	else
	const int2 axis = int2(1, 0);
#	endif
	const int radius = int(min(Size.w, 16u));
	float sum = 0.0, count = 0.0, lo = 2.0, hi = -1.0;
	[loop] for (int k = -radius; k <= radius; ++k)
	{
		const float4 s = Source[clamp(t + axis * k, int2(0, 0), tiles - 1)];
#	if defined(SOFT_SUN_VERTICAL)
		sum += s.x;
#	else
		sum += s.x * s.y;
#	endif
		count += s.y;
		lo = min(lo, s.z);
		hi = max(hi, s.w);
	}
#	if defined(SOFT_SUN_VERTICAL)
	Output[t] = float4(count > 0.0 ? sum / count : 0.0, count, lo, hi);
#	else
	Output[t] = float4(sum, count, lo, hi);
#	endif
}
#endif  // SOFT_SUN_DILATE

#if defined(SOFT_SUN_BLUR)
#if defined(RT_NEW_PATH)  // (A2) the new-path twin (VolumetricShadows: launch-latched with Ray Tracing's Visibility Rules New)
#	include "Common/SurfaceNormal.hlsli"
#endif
Texture2D<float2> Source : register(t0);  // horizontal: the tile pass's half input; vertical: the horizontal pass
Texture2D<float> Depth : register(t1);
Texture2D<float4> Tiles : register(t2);  // the tile pass's tiles (average distance, count, lowest / highest visibility)
Texture2D<float4> Wide : register(t3);   // (53d) SOFT_SUN_DILATE's: the same over +-Size.w tiles (kFlagRtMatched; unbound otherwise)
RWTexture2D<float2> Output : register(u0);

static const int kScale = 2;
static const int kMaxTapsRtMatched = 16;  // (53d) taps per side: a step of at most 2 half pixels up to the 64 px cap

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

// (53d) One pass of the separable penumbra blur: this file's own copy of Common/PenumbraSpatialBody.hlsli (Ray Tracing's 45l-47y filter,
// which Ray Tracing keeps unchanged), with the RT-matched width (kFlagRtMatched). Without the flag it computes what 53b's shared body did.
[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int2 p = int2(dtid.xy);
	const int2 size = int2((Size.xy + uint(kScale - 1)) / uint(kScale));
	if (any(p >= size))
		return;
	const float center = Source[p].x;
	const int2 maxP = size - 1;
	const uint flags = Size.z;
	const bool rtMatched = (flags & kFlagRtMatched) != 0u;

#	if defined(SOFT_SUN_VERTICAL)
	const float radius0 = Source[p].y;
	const int2 axis = int2(0, 1);
	if (radius0 < 0.5) {
		Output[p] = float2(center, radius0);
		return;
	}
#	else
	const int2 axis = int2(1, 0);
	const int2 maxTile = int2((Size.xy + 7u) / 8u) - 1;
	// (45l) Uniform tiles first (cheap): nothing to filter, no position needed. Ray Tracing's 3x3 tiles; (53d) RT-matched: the uniform
	// test over the dilated tiles (a pixel up to the widest blur away from a shadow still blurs), and a pixel with no blocker in its own
	// 3x3 tiles (lit, farther from the shadow than Ray Tracing's neighbourhood reaches) takes the dilated tiles' blocker distance.
	float tileBlocker = 0.0;
	bool flat = true;
	{
		const int2 tile = int2(uint2(FullPixel(p)) / 8u);
		float sum = 0.0, count = 0.0, lo = 2.0, hi = -1.0;
		[unroll] for (int ty = -1; ty <= 1; ++ty)
		{
			[unroll] for (int tx = -1; tx <= 1; ++tx)
			{
				const float4 t = Tiles[clamp(tile + int2(tx, ty), int2(0, 0), maxTile)];
				sum += t.x * t.y;
				count += t.y;
				lo = min(lo, t.z);
				hi = max(hi, t.w);
			}
		}
		flat = !(hi - lo > 0.02 && count > 0.0);
		tileBlocker = count > 0.0 ? sum / count : 0.0;
		[branch] if (rtMatched)
		{
			const float4 w = Wide[clamp(tile, int2(0, 0), maxTile)];
			flat = !(w.w - w.z > 0.02 && w.y > 0.0);
			if (count <= 0.0)
				tileBlocker = w.y > 0.0 ? w.x : 0.0;
		}
	}
	if (flat) {
		Output[p] = float2(center, 0.0);
		return;
	}
#	endif
	float3 P;
	if (!Traced(p, P)) {
		Output[p] = float2(center, 0.0);
		return;
	}
	const float dist = length(P);

#	if defined(SOFT_SUN_VERTICAL)
	const float radius = radius0;
#	else
	// Penumbra radius (in filter pixels) from the 3x3 tiles' blocker distance.
	// (47y) Smooth: interpolated per pixel, bilinear between the 4 nearest tile centres' own 3x3-tile values (a centre whose 3x3 tiles have
	// no blocker is left out; (53d) RT-matched: it takes its dilated tiles' value instead), never below kOwnTileGuard x this pixel's own value.
	[branch] if (flags & kFlagSmoothTileRadius)
	{
		static const float kOwnTileGuard = 0.5;
		const float2 tf = (float2(FullPixel(p)) + 0.5 * float(kScale)) / 8.0 - 0.5;
		const int2 t0 = int2(floor(tf));
		const float2 ft = tf - float2(t0);
		// The 4x4 tiles around the 4 centres t0 .. t0 + 1: blocker sum and count each.
		float tSum[16], tCount[16];
		[unroll] for (int k = 0; k < 16; ++k)
		{
			const float4 t = Tiles[clamp(t0 + int2(k % 4 - 1, k / 4 - 1), int2(0, 0), maxTile)];
			tSum[k] = t.x * t.y;
			tCount[k] = t.y;
		}
		float bSum = 0.0, bWeight = 0.0;
		[unroll] for (int c = 0; c < 4; ++c)
		{
			const int cx = c & 1, cy = c >> 1;
			float s = 0.0, n = 0.0;
			[unroll] for (int j = 0; j < 9; ++j)
			{
				const int idx = (cy + j / 3) * 4 + (cx + j % 3);
				s += tSum[idx];
				n += tCount[idx];
			}
			float value = n > 0.0 ? s / n : 0.0;
			bool valid = n > 0.0;
			[branch] if (rtMatched && !valid)
			{
				const float4 w = Wide[clamp(t0 + int2(cx, cy), int2(0, 0), maxTile)];
				value = w.x;
				valid = w.y > 0.0;
			}
			const float bw = (cx ? ft.x : 1.0 - ft.x) * (cy ? ft.y : 1.0 - ft.y);
			if (valid) {
				bSum += bw * value;
				bWeight += bw;
			}
		}
		const float interpolated = bWeight > 1e-4 ? bSum / bWeight : tileBlocker;
		tileBlocker = max(interpolated, kOwnTileGuard * tileBlocker);
	}
	float radius;
	{
		const float width = 2.0 * tileBlocker * Penumbra.x;
		const float3 Px = Position(FullPixel(p) + int2(kScale, 0), Depth[FullPixel(p)]);
		const float footprint = max(length(Px - P), 1e-3);
		float maxRadius = Penumbra.y / float(kScale);
		if (flags & kFlagFalloff)
			maxRadius *= lerp(1.0, Falloff.z, saturate((dist - Falloff.x) / max(Falloff.y - Falloff.x, 1.0)));
		radius = clamp(0.5 * width / footprint, 0.0, maxRadius);  // Ray Tracing's denoiser radius (53b's width)
		[branch] if (rtMatched)
		{
			// (53d) The full disc penumbra W (filter pixels): the rays' sigma W / 4 and the denoiser's 0.456 x radius together, as one
			// Gaussian of sigma 0.456 x the radius below (exp(-2 x^2) over [-1, 1], measured), capped at Falloff.w.
			const float W = width / footprint;
			const float denoiserSigma = 0.456 * radius;
			const float sigma = sqrt(0.0625 * W * W + denoiserSigma * denoiserSigma);
			radius = min(sigma / 0.456, Falloff.w / float(kScale));
		}
	}
	if (radius < 0.5) {
		Output[p] = float2(center, radius);
		return;
	}
#	endif

	// Plane of this pixel (depth normal, smaller step per axis as in the trace), at full resolution.
	float3 N;
	{
		const int2 f = FullPixel(p);
		const int2 maxF = int2(Size.xy) - 1;
		const int2 pl = int2(max(f.x - 1, 0), f.y), pr = int2(min(f.x + 1, maxF.x), f.y);
		const int2 pu = int2(f.x, max(f.y - 1, 0)), pd = int2(f.x, min(f.y + 1, maxF.y));
		const float d0 = Depth[f];
		const float dl = Depth[pl], dr = Depth[pr], du = Depth[pu], dd = Depth[pd];
#if defined(RT_NEW_PATH)
		N = RtDepthNormal(P, d0, dl, dr, du, dd, Position(pl, dl), Position(pr, dr), Position(pu, du), Position(pd, dd), (dist > 0.0 ? -P / dist : float3(0, 0, 1)), kRtNormalUnit);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule variant: the former lines (spec-r1-r2 A13), deleted with the old arm
		const float3 dx = abs(dl - d0) < abs(dr - d0) ? P - Position(pl, dl) : Position(pr, dr) - P;
		const float3 dy = abs(du - d0) < abs(dd - d0) ? P - Position(pu, du) : Position(pd, dd) - P;
		N = cross(dy, dx);
		const float len = length(N);
		N = len > 1e-12 ? N / len : (dist > 0.0 ? -P / dist : float3(0, 0, 1));
#endif
	}
#if defined(HR_ONE_RULE)
	const float planeTolerance = HR_Tolerance(dist, 0.0, HR_RowWith(kHRPlane, kHRPlane.rel, kHRPlane.abs * float(kScale)));  // (stage C) the plane row at this filter's scale
#else
	const float planeTolerance = dist * 0.01 + 2.0 * float(kScale);
#endif

	const int maxTaps = rtMatched ? kMaxTapsRtMatched : clamp(int(Penumbra.z), 1, 8);
	const int taps = min(int(ceil(radius)), maxTaps);
	const float stepPx = radius / float(taps);
	float sum = center, weights = 1.0;
	[loop] for (int k = -taps; k <= taps; ++k)
	{
		if (k == 0)
			continue;
		const float o = float(k) * stepPx;
		const int2 q = clamp(p + axis * int(round(o)), int2(0, 0), maxP);
		float3 Pq;
		if (!Traced(q, Pq))
			continue;
		const float x = o / radius;
#if defined(HR_ONE_RULE)
		const float w = exp(-2.0 * x * x) * HR_EdgeWeight(dot(N, Pq - P), planeTolerance);
#else
		const float w = exp(-2.0 * x * x) * exp(-abs(dot(N, Pq - P)) / planeTolerance);
#endif
		sum += Source[q].x * w;
		weights += w;
	}
	Output[p] = float2(sum / weights, radius);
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
		// Penumbra radius: none (clear), small = blue, up to the maximum = red (Ray Tracing's Penumbra view); (53d) RT-matched: red = the
		// blur cap (Falloff.w), not the denoiser radius.
		float4 debug = 0.0;
		const float r = radiusFull / max((Size.z & kFlagRtMatched) ? Falloff.w : Penumbra.y, 1.0);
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
