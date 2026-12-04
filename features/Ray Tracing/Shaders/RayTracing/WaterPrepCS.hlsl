// (47i) Point Light Shadows on Water: after this frame's water draws, the water surface's distance from the camera per render
// pixel, where the water lies in front of the opaque surface the trace saw (DepthMask, |value| = depth after the prepass);
// 0 elsewhere. Next frame's point-light trace (TracePointLightsCS kFlagWater) traces the pixel's sources from that distance
// along its own view ray, and the Water shader uses the result where its fragment is at that distance (PointLightShadows.hlsli).
// (53f) RT_REFLECT_WATER (RT reflections, Water on): also the water surface's world height (absolute z = camera-relative z + the camera's
// world z of this frame) at u1, 3.0e38 where there is no water in front of the opaque surface. Next frame's reflection trace
// (TraceReflectCS kFlagWater) intersects its own view ray with that height (a water body is a horizontal plane). u0 may be unbound there
// (Point Light Shadows on Water off): its writes are dropped. The plain variant is unchanged.

cbuffer WaterPrepCB : register(b0)
{
	row_major float4x4 InvViewProj;  // this frame's (the trace's, camera-relative)
	float4 RenderSize;               // xy size, zw 1 / size
#if defined(RT_REFLECT_WATER)
	float4 Camera;                   // (53f) z: the camera's world z of InvViewProj's frame
#endif
};

Texture2D<float> WaterDepth : register(t0);   // the depth after the water (a copy)
Texture2D<float> OpaqueDepth : register(t1);  // the trace's DepthMask
RWTexture2D<float> Output : register(u0);
#if defined(RT_REFLECT_WATER)
RWTexture2D<float> WaterHeight : register(u1);  // (53f)
#endif

float3 PositionAt(uint2 p, float depth)
{
	const float2 uv = (float2(p) + 0.5) * RenderSize.zw;
	const float4 pos = mul(InvViewProj, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
	return pos.xyz / pos.w;
}

float DistanceAt(uint2 p, float depth)
{
	return length(PositionAt(p, depth));
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= uint2(RenderSize.xy)))
		return;
	const float water = WaterDepth[dtid.xy];
	const float opaque = abs(OpaqueDepth[dtid.xy]);
	float result = 0.0;
#if defined(RT_REFLECT_WATER)
	float height = 3.0e38;
#endif
	[branch] if (water > 0.0 && water < 0.999999 && water < opaque)
	{
		const float d = DistanceAt(dtid.xy, water);
		const float behind = opaque < 0.999999 ? DistanceAt(dtid.xy, opaque) : 1e30;
		if (d < behind - max(1.0, 0.002 * behind)) {
			result = d;
#if defined(RT_REFLECT_WATER)
			height = PositionAt(dtid.xy, water).z + Camera.z;
#endif
		}
	}
	Output[dtid.xy] = result;
#if defined(RT_REFLECT_WATER)
	WaterHeight[dtid.xy] = height;
#endif
}
