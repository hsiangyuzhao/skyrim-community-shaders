// (46f) Ray-traced ambient occlusion: the optional history blend, AFTER the spatial filter (hard constraint #3:
// the AO multiplies the ambient light, so it comes from this frame's rays through a spatial bilateral filter; a
// history may only refine that, clamped to this frame's filtered neighbourhood -- never a per-pixel average of
// unfiltered values, never anything of NRD).
//
// Current: this frame's filtered visibility (full render size). History: last frame's output of this pass,
// reprojected with the game's motion vectors (render-extent screen space, as Screen Space GI's contact AO).
// The history is clamped into the min / max of the current 3x3 neighbourhood (plus a small slack) before the
// blend, so a moving occluder leaves no dark trail beyond one frame's filtered range.
// (46t) The same pass for the detail term (RTAO_DETAIL_HISTORY: its own history, its own flag).
//
// (47l) RTAO_TEMPORAL_V2 "RTAO: Temporal v2": one pass for both terms (the large-scale one and, with kFlagDetail, the detail one):
//   - per pixel and term a history length n (u2 / t5, R8G8: n / 255); this frame's weight a = max(1 / (n + 1), Temporal.x);
//   - disocclusion: our own last-frame geometry (u3 / t6: linear depth f16 | octahedral world normal 8:8, written here every
//     frame for the next) against where this pixel was last frame (the camera's PrevViewProj: clip.w = the depth it must have had)
//     and this frame's world normal; the 2x2 bilinear history taps are weighted by that agreement (a tap of another surface counts
//     0); nothing usable = a new pixel (n = 0), a partial match lowers n;
//   - a statistical clamp of each term: mean +- Clamp.x x the standard deviation of this frame's filtered 5x5 (at least +- Clamp.z / Clamp.y),
//     widened to include this frame's own value (the large-scale term too: with the longer history its 47k min / max + 0.08 let an
//     occluder that left -- same surface, no disocclusion -- linger twice as long offline; the slack Params.z is unused here);
//   - history fix: while n < Temporal.z the current value is replaced (fading out as n grows) by a wider edge-aware blur of this
//     frame's filtered result (5x5 taps, 3 / 2 pixels apart): a fresh pixel starts from a smooth value, never from older frames.
//   Nothing is blurred after this blend (the composite reads it as it is).
// (47n) kFlagDynamicHistory "RTAO: Tight History Near Moving Things": a pixel whose own rays or a 3x3 neighbour's were blocked by a
//   character or a moving object this frame (TraceAOCS .b, t9), or that was such a pixel last frame (bit 7 of its stored large-scale
//   length), keeps at most 1 frame of history (n <= 1) and is clamped to mean +- 1 sd of this frame's 3x3 (at least the usual
//   minimum half width): the dark trail a walking character or a swinging door left behind is gone within a frame or two.
// (53c) kFlagDetailNearDynamic "Only Near Hits Shorten the Detail History": the detail term's rule above uses its own flag: a hit nearer
//   than the detail length in the 3x3 this frame (RawDynamicNear) or, last frame, bit 7 of the stored detail length; the broad term keeps
//   the flag of any range (RawDynamic, bit 7 of the large-scale length). Off: both terms use the broad term's flag, as 47n.
// (47n) Without Temporal v2 (the 47k history) kFlagDynamicHistory makes a pixel with the flag in its 3x3 take half of this frame and
//   no clamp slack (t3: the raw trace). (53c) The detail variant (RTAO_DETAIL_HISTORY) reads the near flag with kFlagDetailNearDynamic.
// (47n) Debug view "Temporal v2: History" (Size.w == kViewHistory, u4): red = no usable history (rejected), green = the clamp moved
//   the history, blue = history length / 32, whitened = the moving-occluder flag of this frame.

#include "RayTracing/RTAOCommon.hlsli"
#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"
#endif

#if defined(RTAO_TEMPORAL_V2)
// ---------------------------------------------------------------------------------------------------------------------
#	include "Common/GBuffer.hlsli"

Texture2D<unorm float> Current : register(t0);        // this frame's filtered large-scale visibility
Texture2D<unorm float> History : register(t1);        // last frame's output (large-scale)
Texture2D<float2> MotionVectors : register(t2);
Texture2D<unorm float> CurrentDetail : register(t3);  // this frame's filtered detail visibility (kFlagDetail)
Texture2D<unorm float> HistoryDetail : register(t4);  // last frame's detail output (kFlagDetailHistory)
Texture2D<unorm float2> HistoryLength : register(t5); // last frame's n / 255 (x large, y detail)
Texture2D<uint> PrevGeometry : register(t6);          // last frame's linear depth (f16, low half) and octahedral world normal (8:8, high half)
Texture2D<float> DepthTexture : register(t7);         // this frame's depth (after the prepass)
Texture2D<float4> NormalRoughness : register(t8);     // this frame's G-buffer normal (view space, octahedral)
RWTexture2D<unorm float> Output : register(u0);
RWTexture2D<unorm float> OutputDetail : register(u1);
RWTexture2D<unorm float2> LengthOut : register(u2);
RWTexture2D<uint> GeometryOut : register(u3);
Texture2D<float4> Raw : register(t9);                 // (47n) TraceAOCS' output: .b carries the moving-occluder flag (RawDynamic)
RWTexture2D<unorm float4> HistoryDebug : register(u4); // (47n) the debug view (only bound while it is on)

// (47r) RTAO_WIDE (RTAO: Filter Only Where Traced): 16x16 groups, the same per-pixel work with less of the tile loaded twice (the 6-pixel
// apron is 28 x 28 for 256 pixels instead of 20 x 20 for 64).
#	if defined(RTAO_WIDE)
#		define GROUP_SIZE 16
#	else
#		define GROUP_SIZE 8
#	endif
static const int kTileRadius = 6;  // the history fix reaches 2 x 3 pixels
static const int kTile = GROUP_SIZE + 2 * kTileRadius;
static const int kTileCount = kTile * kTile;
#if !defined(HR_ONE_RULE)
static const float kDepthTol = 0.02;      // relative, plus the slope and kDepthTolUnits
static const float kDepthTolUnits = 6.0;  // a moving surface moves a few units a frame along the view (a running character)
#endif
static const float kFixDepthTol = 0.02;

groupshared float g_large[kTileCount];
groupshared float g_detail[kTileCount];
groupshared float g_z[kTileCount];
groupshared float3 g_n[kTileCount];
groupshared uint g_dyn[kTileCount];  // (47n) this frame's moving-occluder flag per tile pixel: 1 any range, (53c) 2 near (the detail term's)
// (U1-3) g_dyn bit 4 (kNaSlot): a pixel without an answer (RTAOCommon.hlsli RawNoAnswer): no flag, no sample of any statistic or blur here.
static const uint kNaSlot = 4u;

float LinearDepth(float a_depth)
{
	return Camera.w / max(Camera.x - a_depth * Camera.z, 1e-6);
}

float2 OctEncode(float3 n)
{
	n /= abs(n.x) + abs(n.y) + abs(n.z);
	float2 e = n.xy;
	if (n.z < 0.0)
		e = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	return e;
}

#if defined(RT_NEW_PATH)  // (A2) the new-path twin (RayTracing A2NewPathTwin: latched with Visibility Rules New): Common/OctNormal.hlsli
#	include "Common/OctNormal.hlsli"
#else  // the old-rule variant: the former decoder (its own rounding of the unfold; spec-r1-r2 A13), deleted with the old arm
float3 OctDecode(float2 e)
{
	float3 n = float3(e.x, e.y, 1.0 - abs(e.x) - abs(e.y));
	if (n.z < 0.0)
		n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	return normalize(n);
}
#endif

uint PackGeometry(float a_z, float3 a_n)
{
	const uint2 e = uint2(round(saturate(OctEncode(a_n) * 0.5 + 0.5) * 255.0));
	return (f32tof16(min(a_z, 65000.0)) & 0xFFFFu) | (e.x << 16) | (e.y << 24);
}

void UnpackGeometry(uint a_packed, out float o_z, out float3 o_n)
{
	o_z = f16tof32(a_packed & 0xFFFFu);
#if defined(RT_NEW_PATH)
	o_n = OctDecodeUnorm8(a_packed >> 16);  // (A2) 2 x 8-bit unorm in bits 16 - 31
#else
	o_n = OctDecode(float2((a_packed >> 16) & 0xFFu, a_packed >> 24) / 255.0 * 2.0 - 1.0);
#endif
}

// A wider edge-aware blur of this frame's filtered value (the history fix): 5x5 taps a_step pixels apart, on the centre's
// surface (depth within the slope's reach, normal within ~35 degrees).
float FixBlur(bool a_detail, int a_centre, float a_z, float a_slope, float3 a_n, int a_step)
{
	float sum = 0.0, sumW = 0.0;
	[unroll] for (int dy = -2; dy <= 2; ++dy)
	{
		[unroll] for (int dx = -2; dx <= 2; ++dx)
		{
			const int slot = a_centre + (dy * kTile + dx) * a_step;
			const float reach = (float)(max(abs(dx), abs(dy)) * a_step);
#if defined(HR_ONE_RULE)
			const float tol = HR_Tolerance(a_z, a_slope * reach, HR_RowWith(kHRFixBlur, kFixDepthTol, kHRFixBlur.abs));  // (stage C) the one test
#else
			const float tol = kFixDepthTol * a_z + a_slope * reach * 1.5 + 1.0;
#endif
			const float spatial = exp(-(float)(dx * dx + dy * dy) / 4.5);
#if defined(HR_ONE_RULE)
			float w = HR_Accept(g_z[slot] - a_z, tol, g_n[slot], a_n, kHRFixBlur) ? spatial : 0.0;
#else
			float w = (abs(g_z[slot] - a_z) <= tol && dot(g_n[slot], a_n) > 0.82) ? spatial : 0.0;
#endif
			if ((g_dyn[slot] & kNaSlot) != 0u)
				w = 0.0;  // (U1-3) no sample
			sum += w * (a_detail ? g_detail[slot] : g_large[slot]);
			sumW += w;
		}
	}
	return sumW > 0.0 ? sum / sumW : (a_detail ? g_detail[a_centre] : g_large[a_centre]);
}

[numthreads(GROUP_SIZE, GROUP_SIZE, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gtid : SV_GroupThreadID, uint3 gid : SV_GroupID)
{
	const int2 maxP = max(int2(Size.xy) - 1, int2(0, 0));
	const bool detail = (Size.z & kFlagDetail) != 0u;
	// (47r) RTAO: Filter Only Where Traced: a group farther than 1 tile from every traced tile is not composited (RT weight 0); it
	// leaves "no history" (geometry 0, length 0) and open values for the next frame.
	{
		const int2 t0 = int2(gid.xy) * (GROUP_SIZE / 8);
		if (TilesFar(t0, t0 + (GROUP_SIZE / 8 - 1), 1u)) {
			if (all(dtid.xy < Size.xy)) {
				Output[dtid.xy] = 1.0;
				if (detail)
					OutputDetail[dtid.xy] = 1.0;
				LengthOut[dtid.xy] = 0.0;
				GeometryOut[dtid.xy] = 0u;
			}
			return;
		}
	}
	{
		const int2 tileOrigin = int2(gid.xy) * GROUP_SIZE - kTileRadius;
		const uint lane = gtid.y * GROUP_SIZE + gtid.x;
		for (uint slot = lane; slot < (uint)kTileCount; slot += GROUP_SIZE * GROUP_SIZE) {
			const int2 q = clamp(tileOrigin + int2(slot % kTile, slot / kTile), int2(0, 0), maxP);
			g_large[slot] = Current[q];
			g_detail[slot] = detail ? CurrentDetail[q] : 1.0;
			const float d = DepthTexture[q];
			g_z[slot] = (d > 0.0 && d < 1.0) ? LinearDepth(d) : 0.0;
			g_n[slot] = float3(GBuffer::DecodeNormal(NormalRoughness[q].xy));
			const float4 rawQ = Raw[q];
			const float rawB = rawQ.b;
			const bool nearOwn = (Size.z & kFlagDetailNearDynamic) != 0u;  // (53c)
			g_dyn[slot] = RawNoAnswer(rawQ) ? kNaSlot :  // (U1-3)
			              ((Size.z & kFlagDynamicHistory) != 0u ? ((RawDynamic(rawB) ? 1u : 0u) | ((nearOwn ? RawDynamicNear(rawB) : RawDynamic(rawB)) ? 2u : 0u)) : 0u);
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (any(dtid.xy >= Size.xy))
		return;
	const int2 p = int2(dtid.xy);
	const int c = (int(gtid.y) + kTileRadius) * kTile + int(gtid.x) + kTileRadius;
	const bool detailNear = (Size.z & kFlagDetailNearDynamic) != 0u;  // (53c)
	// (U1-3) A pixel without an answer accumulates nothing: this frame's filtered values pass through untouched (the large-scale filter's fill
	// or its no-support code: RTAOCommon.hlsli kAoNaFillScale), and it leaves no history (length 0, geometry 0: no tap of the next frame
	// agrees with it).
	[branch] if ((g_dyn[c] & kNaSlot) != 0u)
	{
		Output[p] = g_large[c];
		if (detail)
			OutputDetail[p] = g_detail[c];
		LengthOut[p] = 0.0;
		GeometryOut[p] = 0u;
		return;
	}
	const float z = g_z[c];
	const float3 nView = g_n[c];
	float3 n = mul((float3x3)ViewInverse, nView);
	const float nLen = length(n);
	n = nLen > 1e-4 ? n / nLen : float3(0.0, 0.0, 1.0);
	// The depth slope (units per pixel; per axis the smaller one-sided step: an edge does not count).
	const float slope = max(min(abs(g_z[c - 1] - z), abs(g_z[c + 1] - z)), min(abs(g_z[c - kTile] - z), abs(g_z[c + kTile] - z)));

	// This frame's 5x5 mean and standard deviation of each term: the history is held within mean +- Clamp.x sd (at least
	// +- Clamp.z for the large-scale term, Clamp.y for the detail term), widened to include this frame's own value.
	const float current = g_large[c];
	const float currentDetail = g_detail[c];
	// (U1-3) A pixel without an answer is no sample (keep 0); with all 25 kept the statistics are exactly the former ones.
	float m1 = 0.0, m2 = 0.0, d1 = 0.0, d2 = 0.0, kept5 = 0.0;
	[unroll] for (int ey = -2; ey <= 2; ++ey)
	{
		[unroll] for (int ex = -2; ex <= 2; ++ex)
		{
			const float keep = (g_dyn[c + ey * kTile + ex] & kNaSlot) != 0u ? 0.0 : 1.0;
			const float s = keep * g_large[c + ey * kTile + ex];
			m1 += s;
			m2 += s * s;
			const float t = keep * g_detail[c + ey * kTile + ex];
			d1 += t;
			d2 += t * t;
			kept5 += keep;
		}
	}
	float halfWidth, halfWidthDetail;
	[branch] if (kept5 >= 25.0)
	{
		m1 /= 25.0;
		d1 /= 25.0;
		halfWidth = max(Clamp.x * sqrt(max(m2 / 25.0 - m1 * m1, 0.0)), Clamp.z);
		halfWidthDetail = max(Clamp.x * sqrt(max(d2 / 25.0 - d1 * d1, 0.0)), Clamp.y);
	}
	else
	{
		m1 /= kept5;  // the centre is kept: kept5 >= 1
		d1 /= kept5;
		halfWidth = max(Clamp.x * sqrt(max(m2 / kept5 - m1 * m1, 0.0)), Clamp.z);
		halfWidthDetail = max(Clamp.x * sqrt(max(d2 / kept5 - d1 * d1, 0.0)), Clamp.y);
	}
	// (47n) The moving-occluder flag of this frame in the 3x3 around the pixel, and the 3x3 statistics for its tight clamp.
	bool dynNow = false;
	bool dynNowNear = false;  // (53c) the detail term's (= dynNow without kFlagDetailNearDynamic)
	float s1 = 0.0, s2 = 0.0, t1 = 0.0, t2 = 0.0, kept3 = 0.0;
	[unroll] for (int fy = -1; fy <= 1; ++fy)
	{
		[unroll] for (int fx = -1; fx <= 1; ++fx)
		{
			const int slot = c + fy * kTile + fx;
			dynNow = dynNow || (g_dyn[slot] & 1u) != 0u;
			dynNowNear = dynNowNear || (g_dyn[slot] & 2u) != 0u;
			const float keep = (g_dyn[slot] & kNaSlot) != 0u ? 0.0 : 1.0;  // (U1-3)
			const float sl = keep * g_large[slot], sd = keep * g_detail[slot];
			s1 += sl;
			s2 += sl * sl;
			t1 += sd;
			t2 += sd * sd;
			kept3 += keep;
		}
	}
	const bool all3 = kept3 >= 9.0;  // (U1-3) every 3x3 sample kept: the former statistics exactly (the literal divisor)

	// Last frame: the 2x2 bilinear taps around where the motion vectors put this pixel, each weighted by how well its stored
	// geometry matches this surface (depth where the camera says it must have been, normal).
	float histLarge = current, histDetail = currentDetail;
	float nLarge = 0.0, nDetail = 0.0;
	bool dynPrev = false;  // (47n) last frame's flag at an agreeing history tap
	bool dynPrevNear = false;  // (53c) the detail term's: bit 7 of the stored detail length (kFlagDetailNearDynamic)
	// This point (camera-relative) and its view depth by the matrices (1 / w of the inverse: the same measure as last frame's
	// clip.w below, so no near / far convention can bias the comparison). Stored for next frame.
	const float2 uv = (float2(p) + 0.5) / float2(Size.xy);
	const float4 h = mul(InvViewProj, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, DepthTexture[p], 1.0));
	const float zView = (z > 0.0 && abs(h.w) > 1e-12) ? abs(1.0 / h.w) : 0.0;
	const bool geometryValid = (Size.z & kFlagGeometryValid) != 0u && zView > 0.0;
	[branch] if (geometryValid)
	{
		const float2 prevUv = uv + MotionVectors[p];
		// Where this point was relative to last frame's camera: its depth then (clip.w).
		const float3 P = h.xyz / h.w;
#if defined(HR_ONE_RULE)
		const float zExpected = abs(HR_Reproject(P, CameraDelta.xyz, PrevViewProj).w);
		const float tol = HR_Tolerance(zExpected, slope, kHRRtao);
#else
		const float zExpected = abs(mul(PrevViewProj, float4(P + CameraDelta.xyz, 1.0)).w);
		const float tol = kDepthTol * zExpected + 2.0 * slope + kDepthTolUnits;
#endif
		const float2 prevPix = prevUv * float2(Size.xy) - 0.5;
		const int2 base = int2(floor(prevPix));
		const float2 f = prevPix - float2(base);
		float sumW = 0.0, sumL = 0.0, sumD = 0.0, sumNL = 0.0, sumND = 0.0;
		[branch] if (all(prevUv > 0.0) && all(prevUv < 1.0) && zExpected > 0.0)
		{
			[unroll] for (int t = 0; t < 4; ++t)
			{
				const int2 o = int2(t & 1, t >> 1);
				const int2 q = base + o;
				if (any(q < 0) || any(q > maxP))
					continue;
				float zPrev;
				float3 nPrev;
				UnpackGeometry(PrevGeometry[q], zPrev, nPrev);
				const float bilinear = (o.x != 0 ? f.x : 1.0 - f.x) * (o.y != 0 ? f.y : 1.0 - f.y);
#if defined(HR_ONE_RULE)
				const float agree = HR_Agree(zPrev - zExpected, tol, nPrev, n, kHRRtao);
#else
				const float agree = (1.0 - smoothstep(tol, 2.0 * tol, abs(zPrev - zExpected))) * smoothstep(0.6, 0.85, dot(nPrev, n));
#endif
				const float w = bilinear * agree;
				float2 len = HistoryLength[q] * 255.0;
				// (47n) Bit 7 of the large-scale length: that pixel had a moving occluder last frame.
				const bool tapDyn = len.x >= 127.5;
				len.x = tapDyn ? len.x - 128.0 : len.x;
				dynPrev = dynPrev || (tapDyn && w > 0.0);
				// (53c) Bit 7 of the detail length: that pixel's near flag last frame (written only with kFlagDetailNearDynamic; always
				// stripped, so a frame after switching it off reads a plain length).
				const bool tapDynNear = len.y >= 127.5;
				len.y = tapDynNear ? len.y - 128.0 : len.y;
				dynPrevNear = dynPrevNear || (tapDynNear && w > 0.0);
				sumW += w;
				sumL += w * History[q];
				sumNL += w * len.x;
				if (detail) {
					sumD += w * HistoryDetail[q];
					sumND += w * len.y;
				}
			}
		}
		[branch] if (sumW > 0.02)
		{
			// A partial match (an edge of the surface, half the taps on another one) lowers the history's length.
			const float confidence = smoothstep(0.02, 0.6, sumW);
			histLarge = sumL / sumW;
			nLarge = (Size.z & kFlagHistory) ? sumNL / sumW * confidence : 0.0;
			histDetail = detail ? sumD / sumW : currentDetail;
			nDetail = (detail && (Size.z & kFlagDetailHistory)) ? sumND / sumW * confidence : 0.0;
		}
	}

	// (47n) Tight history near moving things: at most 1 frame of history and mean +- 1 sd of the 3x3 (at least the minimum widths).
	// (53c) Each term by its own flag: the broad term by a moving occluder at any range, the detail term (kFlagDetailNearDynamic) only by
	// one nearer than the detail length. Off: dynNowNear = dynNow (g_dyn bit 2 = bit 1) and dynPrevNear is replaced by dynPrev: as 47n.
	const bool dynamicPixel = (Size.z & kFlagDynamicHistory) != 0u && (dynNow || dynPrev);
	const bool dynamicDetail = (Size.z & kFlagDynamicHistory) != 0u && (dynNowNear || (detailNear ? dynPrevNear : dynPrev));
	float lo, hi, dLo, dHi;
	[branch] if (dynamicPixel)
	{
		nLarge = min(nLarge, 1.0);
		const float mean = all3 ? s1 / 9.0 : s1 / kept3;
		halfWidth = max(sqrt(max((all3 ? s2 / 9.0 : s2 / kept3) - mean * mean, 0.0)), Clamp.z);
		lo = min(mean - halfWidth, current);
		hi = max(mean + halfWidth, current);
	}
	else
	{
		lo = min(m1 - halfWidth, current);
		hi = max(m1 + halfWidth, current);
	}
	[branch] if (dynamicDetail)
	{
		nDetail = min(nDetail, 1.0);
		const float meanD = all3 ? t1 / 9.0 : t1 / kept3;
		halfWidthDetail = max(sqrt(max((all3 ? t2 / 9.0 : t2 / kept3) - meanD * meanD, 0.0)), Clamp.y);
		dLo = min(meanD - halfWidthDetail, currentDetail);
		dHi = max(meanD + halfWidthDetail, currentDetail);
	}
	else
	{
		dLo = min(d1 - halfWidthDetail, currentDetail);
		dHi = max(d1 + halfWidthDetail, currentDetail);
	}
	const bool rejected = nLarge <= 0.0;

	// History fix: a short history starts from a wider blur of this frame (fading out by Temporal.z frames).
	const float fixLarge = saturate(1.0 - nLarge / Temporal.z);
	float useLarge = current;
	[branch] if (fixLarge > 0.0)
		useLarge = lerp(current, FixBlur(false, c, z, slope, nView, 3), fixLarge);
	const float aLarge = max(1.0 / (nLarge + 1.0), Temporal.x);
	const float clampedLarge = clamp(histLarge, lo, hi);
	Output[p] = lerp(clampedLarge, useLarge, aLarge);

	float nDetailNew = 0.0;
	[branch] if (detail)
	{
		const float fixDetail = saturate(1.0 - nDetail / Temporal.z);
		float useDetail = currentDetail;
		[branch] if (fixDetail > 0.0)
			useDetail = lerp(currentDetail, FixBlur(true, c, z, slope, nView, 2), fixDetail);
		const float aDetail = max(1.0 / (nDetail + 1.0), Temporal.x);
		OutputDetail[p] = lerp(clamp(histDetail, dLo, dHi), useDetail, aDetail);
		nDetailNew = min(nDetail + 1.0, Temporal.w);
	}
	// (47n) Bit 7 of the large-scale length: this pixel's moving-occluder flag (n stays <= Temporal.w = 32). (53c) Bit 7 of the detail
	// length: its near flag, only with kFlagDetailNearDynamic (off: the 47n lengths exactly).
	LengthOut[p] = float2(min(nLarge + 1.0, Temporal.w) + (dynNow ? 128.0 : 0.0), nDetailNew + ((detailNear && dynNowNear) ? 128.0 : 0.0)) / 255.0;
	[branch] if (Size.w == kViewHistory)
	{
		const bool clampActive = abs(histLarge - clampedLarge) > 0.002;
		float3 colour = float3(rejected ? 1.0 : 0.0, clampActive ? 1.0 : 0.0, saturate(nLarge / 32.0));
		if (dynNow)
			colour = lerp(colour, 1.0, 0.6);
		HistoryDebug[p] = float4(colour, 1.0);
	}
	GeometryOut[p] = zView > 0.0 ? PackGeometry(zView, n) : 0u;
}

#else
// ---------------------------------------------------------------------------------------------------------------------
#	if defined(RTAO_DETAIL_HISTORY)
static const uint kHistoryFlag = kFlagDetailHistory;
#	else
static const uint kHistoryFlag = kFlagHistory;
#	endif

Texture2D<unorm float> Current : register(t0);
Texture2D<unorm float> History : register(t1);
Texture2D<float2> MotionVectors : register(t2);
Texture2D<float4> Raw : register(t3);  // (47n) TraceAOCS' output: its moving-occluder flag (kFlagDynamicHistory)
SamplerState LinearClamp : register(s0);
RWTexture2D<unorm float> Output : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID) {
	if (any(dtid.xy >= Size.xy))
		return;
	// (47r) RTAO: Filter Only Where Traced (see the v2 pass): open, nothing read.
	if (TilesFar(int2(gid.xy), int2(gid.xy), 1u)) {
		Output[dtid.xy] = 1.0;
		return;
	}
	const int2 p = int2(dtid.xy);
	const int2 maxP = int2(Size.xy) - 1;
	const float current = Current[p];
	// (U1-3) A pixel without an answer (RTAOCommon.hlsli RawNoAnswer) accumulates nothing, and its value enters no history: this output is next
	// frame's history, sampled bilinearly without a per-texel test, so it keeps the pixel's reprojected history (carried unchanged), or without
	// one the mean of this frame's valid 3 x 3 neighbours -- never the pixel's own (filled) value. Its value for this frame is the filter's
	// (RTAOCompositeCS reads the filtered texture there).
	[branch] if (RawNoAnswer(Raw[p]))
	{
		float carried = current;
		bool have = false;
		[branch] if (Size.z & kHistoryFlag)
		{
			const float2 naUv = (float2(p) + 0.5) / float2(Size.xy) + MotionVectors[p];
			if (all(naUv >= 0.0) && all(naUv <= 1.0)) {
				carried = History.SampleLevel(LinearClamp, naUv, 0);
				have = true;
			}
		}
		[branch] if (!have)
		{
			float sum = 0.0, n = 0.0;
			[unroll] for (int ny = -1; ny <= 1; ++ny)
			{
				[unroll] for (int nx = -1; nx <= 1; ++nx)
				{
					const int2 q = clamp(p + int2(nx, ny), int2(0, 0), maxP);
					if (any(q != p) && !RawNoAnswer(Raw[q])) {
						sum += Current[q];
						n += 1.0;
					}
				}
			}
			carried = n > 0.0 ? sum / n : 1.0;  // none valid around: open (no value of a pixel without an answer)
		}
		Output[p] = carried;
		return;
	}
	float lo = current;
	float hi = current;
	bool dyn = false;  // (47n) a moving occluder in the 3x3 this frame: half of this frame, no clamp slack
	[unroll] for (int dy = -1; dy <= 1; ++dy)
	{
		[unroll] for (int dx = -1; dx <= 1; ++dx)
		{
			const int2 q = clamp(p + int2(dx, dy), int2(0, 0), maxP);
			const float4 rawQ = Raw[q];
			if (RawNoAnswer(rawQ))
				continue;  // (U1-3) no sample, no flag
			const float s = Current[q];
			lo = min(lo, s);
			hi = max(hi, s);
#	if defined(RTAO_DETAIL_HISTORY)
			// (53c) kFlagDetailNearDynamic: the detail history only by a moving occluder nearer than the detail length.
			const float rawB = rawQ.b;
			dyn = dyn || ((Size.z & kFlagDynamicHistory) != 0u && ((Size.z & kFlagDetailNearDynamic) ? RawDynamicNear(rawB) : RawDynamic(rawB)));
#	else
			dyn = dyn || ((Size.z & kFlagDynamicHistory) != 0u && RawDynamic(rawQ.b));
#	endif
		}
	}
	float result = current;
	[branch] if (Size.z & kHistoryFlag)
	{
		const float2 uv = (float2(p) + 0.5) / float2(Size.xy);
		const float2 prevUv = uv + MotionVectors[p];
		if (all(prevUv >= 0.0) && all(prevUv <= 1.0)) {
			const float history = History.SampleLevel(LinearClamp, prevUv, 0);
			const float slack = dyn ? 0.0 : Params.z;
			const float clamped = clamp(history, max(lo - slack, 0.0), min(hi + slack, 1.0));
			result = lerp(clamped, current, dyn ? max(Params.y, 0.5) : Params.y);
		}
	}
	Output[p] = result;
}
#endif
