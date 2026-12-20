// (53k) "Reflections One Frame Late" (F11 > Ray Tracing > Reflections > Advanced; off by default): the land Gap Fill reads LAST frame's
// reflection record, reprojected into this frame's pixels, so the Screen Space Ray Tracing march never waits for this frame's D3D12
// reflection list.
//
// Dispatched at the start of the ray-tracing frame (RayTracing::RunFrame, right after the D3D11 queue took last frame's reflection wait: that
// list had a whole frame to finish, and this frame's trace only starts after the D3D11 ready signal that follows this dispatch, so the shared
// record is complete and not yet rewritten). Per pixel of this frame:
//   P      = this frame's surface (the post-prepass depth, this frame's jittered inverse view-projection, camera-relative);
//   q      = P seen by last frame's camera (P + this camera - last camera, last frame's view-projection), nearest pixel;
//   valid  = q on screen and last frame's surface at q (its DepthMask, |value| = depth) within 4 u + 2 % of P (no disocclusion, no moving
//            object in between);
//   output = last frame's record words at q (hit / direction / surface record) -- the ray reused from this pixel's own surface point, as
//            Band Resolve reuses a neighbour's ray -- or 0 (not traced: the consumer fills from traced neighbours or keeps the cubemap).
// Water records (bit 10) are dropped: the water SSR pass still reads this frame's record (mirrors and water must not ghost).
// (U1-3) A record WITHOUT AN ANSWER (0x40: TraceReflectCS could not tell the pixel's receiving surface and traced nothing) is carried as it is
// (on the same surface test): the consumer (SSRT's band resolve) then fills it only from neighbours with its marks, as with this frame's record.

#if defined(HR_ONE_RULE)
#include "Common/HistoryReproject.hlsli"

#endif
cbuffer ReflectReprojectCB : register(b0)
{
	row_major float4x4 InvViewProj;      // this frame (FrameBuffer::CameraViewProjInverse, jittered as the depth)
	row_major float4x4 PrevViewProj;     // last frame's trace camera (its jittered view-projection)
	row_major float4x4 PrevInvViewProj;  // ... and its inverse (the trace's own InvViewProj)
	float4 CameraDelta;                  // xyz this camera minus last frame's (world units)
	uint4 Size;                          // xy render size (the same last frame), zw unused
};

Texture2D<float> Depth : register(t0);          // this frame's depth after the prepass
Texture2D<float> PrevDepthMask : register(t1);  // last frame's DepthMask (|value| = depth; not yet overwritten this frame)
Texture2D<uint> PrevOut : register(t2);
Texture2D<uint> PrevDir : register(t3);
Texture2D<uint> PrevSurf0 : register(t4);
Texture2D<uint> PrevSurf1 : register(t5);
RWTexture2D<uint> LateOut : register(u0);
RWTexture2D<uint> LateDir : register(u1);
RWTexture2D<uint> LateSurf0 : register(u2);
RWTexture2D<uint> LateSurf1 : register(u3);

static const uint kTraced = 0x80u, kWaterRecord = 0x400u;
static const uint kNoAnswer = 0x40u;  // (U1-3) TraceReflectCS kReflectNoAnswer

float3 Unproject(float2 uv, float depth, float4x4 invViewProj)
{
	const float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
	const float4 pos = mul(invViewProj, clip);
	return pos.xyz / pos.w;
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const uint2 p = dtid.xy;
	if (any(p >= Size.xy))
		return;
	uint w0 = 0u, dir = 0u, s0 = 0u, s1 = 0u;
	const float depth = Depth[p];
	[branch] if (depth > 0.0 && depth < 1.0)
	{
		const float2 uv = (float2(p) + 0.5) / float2(Size.xy);
		const float3 P = Unproject(uv, depth, InvViewProj);
		const float3 prevP = P + CameraDelta.xyz;
#if defined(HR_ONE_RULE)
		const float4 clip = HR_Reproject(P, CameraDelta.xyz, PrevViewProj);
		[branch] if (HR_ClipValid(clip))
#else
		const float4 clip = mul(PrevViewProj, float4(prevP, 1.0));
		[branch] if (clip.w > 1e-4)
#endif
		{
#if defined(HR_ONE_RULE)
			const float2 uvPrev = HR_ClipToUv(clip);
#else
			const float2 uvPrev = float2(clip.x / clip.w * 0.5 + 0.5, 0.5 - clip.y / clip.w * 0.5);
#endif
			[branch] if (all(uvPrev >= 0.0) && all(uvPrev < 1.0))
			{
				const uint2 q = min(uint2(uvPrev * float2(Size.xy)), Size.xy - 1u);
				const float prevDepth = abs(PrevDepthMask[q]);
				const float3 Q = Unproject((float2(q) + 0.5) / float2(Size.xy), prevDepth, PrevInvViewProj);
#if defined(HR_ONE_RULE)
				const float tolerance = HR_Tolerance(length(prevP), 0.0, kHRNear);  // (stage C) the one same-surface test
#else
				const float tolerance = 4.0 + 0.02 * length(prevP);
#endif
				const uint record = PrevOut[q];
#if defined(HR_ONE_RULE)
				[branch] if (prevDepth > 0.0 && prevDepth < 1.0 && HR_Accept(length(Q - prevP), tolerance, kHRNear) && (record & kTraced) && !(record & kWaterRecord))
#else
				[branch] if (prevDepth > 0.0 && prevDepth < 1.0 && length(Q - prevP) < tolerance && (record & kTraced) && !(record & kWaterRecord))
#endif
				{
					w0 = record;
					dir = PrevDir[q];
					s0 = PrevSurf0[q];
					s1 = PrevSurf1[q];
				}
#if defined(HR_ONE_RULE)
				else if (prevDepth > 0.0 && prevDepth < 1.0 && HR_Accept(length(Q - prevP), tolerance, kHRNear) && (record & 0xC0u) == kNoAnswer)
#else
				else if (prevDepth > 0.0 && prevDepth < 1.0 && length(Q - prevP) < tolerance && (record & 0xC0u) == kNoAnswer)
#endif
				{
					w0 = kNoAnswer;  // (U1-3) no ray, no direction or surface words
				}
			}
		}
	}
	LateOut[p] = w0;
	LateDir[p] = dir;
	LateSurf0[p] = s0;
	LateSurf1[p] = s1;
}
