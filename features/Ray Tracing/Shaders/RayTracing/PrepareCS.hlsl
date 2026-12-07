// (45) Ray Tracing (prototype): copies what the ray tracer reads into its shared texture
// (R32_FLOAT: two-channel formats cannot be shared with D3D12, 45d):
//   |value| = the depth the engine's sun shadow mask was computed from (after the depth prepass)
//   sign    = negative where the engine's sun shadow mask (red channel) is already 0, so the
//             tracer can skip those pixels. Readers take abs() for the depth.
// (53r) RT_BODY_MARK (No Patches on Bodies on): the lowest mantissa bit = character skin (set) or not (cleared), a change of at most one
// ulp of the depth. Skin = last frame's G-buffer masks (Lighting's SSS + SKIN output: x the skin's alpha, y the human mark), still
// in their target at this point (the G-buffer clears it later), reprojected to this frame: with the camera (a static or slow body) and
// with last frame's motion vectors at constant velocity (a walking character; uvPrev = uv + Motion[uvPrev], two steps, as CombineCS),
// dilated over a 5 x 5 footprint (3 x 3 taps, 2-pixel stride) where a tap shows this surface (its distance within 2 % + 4 units: the mark
// never spreads across a silhouette onto the background).

#include "RayTracing/Common.hlsli"

Texture2D<float> Depth : register(t0);
Texture2D<float4> Mask : register(t1);
RWTexture2D<float> Output : register(u0);

#if defined(RT_BODY_MARK)
Texture2D<float4> PrevMasks : register(t2);   // RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS (MASKS): last frame's
Texture2D<float2> PrevMotion : register(t3);  // kMOTION_VECTOR: last frame's

cbuffer BodyMarkCB : register(b1)
{
	row_major float4x4 BodyPrevViewProj;  // last frame's unjittered view-projection, taking positions relative to this frame's camera
	float4 BodyParams;                    // x 1 = BodyPrevViewProj valid, yzw unused
};

static const float kSkinThreshold = 0.004;  // about 1 / 255: any skin output

bool SkinAt(float2 uv)
{
	if (any(uv < 0.0) || any(uv >= 1.0))
		return false;
	const float2 m = PrevMasks[int2(uv * float2(Size.xy))].xy;
	return m.x > kSkinThreshold || m.y > kSkinThreshold;
}

bool BodyAt(int2 p, float depth)
{
	const float2 size = float2(Size.xy);
	const int2 maxP = int2(Size.xy) - 1;
	const float3 P = RTPosition(p, depth);
	const float dist = length(P);
	const float tolerance = dist * 0.02 + 4.0;
	// The motion candidate's offset, made at the pixel and shared by the taps (a body moves as a whole at this scale).
	const float2 uv = (float2(p) + 0.5) / size;
	float2 m = uv;
	[unroll] for (int i = 0; i < 2; ++i)
	{
		const int2 q = int2(clamp(m, 0.0, 0.999999) * size);
		m = uv + PrevMotion[q];
	}
	const float2 motionOffset = m - uv;
	const bool camera = BodyParams.x > 0.0;
	[loop] for (uint k = 0u; k < 9u; ++k)
	{
		const int2 q = clamp(p + int2(int(k % 3u) * 2 - 2, int(k / 3u) * 2 - 2), int2(0, 0), maxP);
		const float dq = Depth[q];
		if (RTIsSky(dq))
			continue;
		const float3 Pq = RTPosition(q, dq);
		if (abs(length(Pq) - dist) > tolerance)
			continue;
		const float2 uvq = (float2(q) + 0.5) / size;
		if (SkinAt(uvq + motionOffset))
			return true;
		[branch] if (camera)
		{
			const float4 clip = mul(BodyPrevViewProj, float4(Pq, 1.0));
			[branch] if (clip.w > 1e-4)
			{
				if (SkinAt(float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5)))
					return true;
			}
		}
	}
	return false;
}
#endif

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= Size.xy))
		return;
	const float depth = Depth[dtid.xy];
#if defined(RT_BODY_MARK)
	uint bits = asuint(Mask[dtid.xy].x <= (0.5 / 255.0) ? -depth : depth) & ~1u;
	[branch] if (!RTIsSky(depth))
	{
		if (BodyAt(int2(dtid.xy), depth))
			bits |= 1u;
	}
	Output[dtid.xy] = asfloat(bits);
#else
	Output[dtid.xy] = Mask[dtid.xy].x <= (0.5 / 255.0) ? -depth : depth;
#endif
}
