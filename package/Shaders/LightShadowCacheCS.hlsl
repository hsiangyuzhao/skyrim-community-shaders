// LightShadowCache (src/Utils/LightShadowCache.cpp), the self-check: how many texels of a light's kept shadow map differ from the same map drawn
// again bit by bit, and where. One tile per dispatch.
// The counters take the largest coordinate and the largest complement, so that a cleared buffer (0) is the empty rectangle.

Texture2D<float> Kept : register(t0);
Texture2D<float> Redrawn : register(t1);

RWByteAddressBuffer Result : register(u0);  // count, max x + 1, max y + 1, max (65535 - x), max (65535 - y)

cbuffer TileCB : register(b0)
{
	uint2 Origin;
	uint2 Size;  // of the map
};

[numthreads(8, 8, 1)] void main(uint3 id
								: SV_DispatchThreadID) {
	const uint2 texel = id.xy + Origin;
	if (any(texel >= Size) || Kept[texel] == Redrawn[texel])
		return;
	Result.InterlockedAdd(0, 1);
	Result.InterlockedMax(4, texel.x + 1);
	Result.InterlockedMax(8, texel.y + 1);
	Result.InterlockedMax(12, 65535 - texel.x);
	Result.InterlockedMax(16, 65535 - texel.y);
}
