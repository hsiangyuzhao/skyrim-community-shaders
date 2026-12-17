// (R8, specs\spec-r6-r8.md 4.3.1) "New Rules: Water This Frame": this frame's water surface before the trace. Ray Tracing draws the loaded water
// shapes (TESWaterSystem::waterObjects; not distant LOD water) with the engine's own index buffers and a copy of their vertex positions, tested
// against the depth prepass (DepthMask), into the nearest camera distance per render pixel (InterlockedMin on the float bits: distances are positive).
// Precedent: Unreal's Single Layer Water depth prepass (the water surface known before its shading pass). The vertex waves are not reproduced.
#include "Common/FrameBuffer.hlsli"

cbuffer WaterSurfaceCB : register(b0)
{
	float4 Rows[3];  // object to camera-relative: xyz the rotation row x scale, w the translation minus the camera position
	uint4 Format;    // x vertex stride (bytes), y position offset, z 1 = float3 positions (else half4), w the shape's first byte in Vertices
};

ByteAddressBuffer Vertices : register(t0);
Texture2D<float> DepthMask : register(t1);  // |value| = the game's device depth after the depth prepass (PrepareCS); 0 = sky
RWTexture2D<uint> Surface : register(u0);

struct VSOut
{
	float4 position : SV_Position;
	float3 relative : TEXCOORD0;
};

VSOut VSMain(uint a_vertex : SV_VertexID)
{
	const uint address = Format.w + a_vertex * Format.x + Format.y;
	float3 p;
	[branch] if (Format.z != 0u)
	{
		p = asfloat(Vertices.Load3(address));
	}
	else
	{
		const uint2 h = Vertices.Load2(address);
		p = float3(f16tof32(h.x), f16tof32(h.x >> 16), f16tof32(h.y));
	}
	VSOut o;
	o.relative = float3(dot(Rows[0].xyz, p) + Rows[0].w, dot(Rows[1].xyz, p) + Rows[1].w, dot(Rows[2].xyz, p) + Rows[2].w);
	o.position = mul(FrameBuffer::CameraViewProj[0], float4(o.relative, 1.0));
	return o;
}

void PSMain(VSOut a_in)
{
	const uint2 pixel = uint2(a_in.position.xy);
	const float opaque = abs(DepthMask[pixel]);
	if (opaque > 0.0 && a_in.position.z > opaque)
		discard;  // behind the opaque surface of this pixel
	uint previous;
	InterlockedMin(Surface[pixel], asuint(length(a_in.relative)), previous);
}
