// LightShadowCache (src/Utils/LightShadowGpu.h), the self-check: counts of texels that are not as they should be. One tile per dispatch.
//   Mode 0  a light's kept shadow map against the same objects drawn again: how many differ, and where; how many were drawn at all
//   Mode 1  the light's map of this frame against the kept map it was just copied from: how many differ
//   Mode 2  the light's map of this frame against the kept map that just joined it: how many are farther than the kept one
// The coordinates are the largest ones and the largest complements, so that a cleared buffer (0) is the empty rectangle.

Texture2D<float> Kept : register(t0);
Texture2D<float> Redrawn : register(t1);
Texture2DArray<float> Slice : register(t2);  // one slice of the game's maps

RWByteAddressBuffer Result : register(u0);  // differ, max x + 1, max y + 1, max (65535 - x), max (65535 - y), drawn, wrong in the slice

cbuffer TileCB : register(b0)
{
	uint2 Origin;
	uint2 Size;  // of the map
	uint Mode;
	uint3 pad;
};

[numthreads(8, 8, 1)] void main(uint3 id
								: SV_DispatchThreadID) {
	const uint2 texel = id.xy + Origin;
	if (any(texel >= Size))
		return;
	const float kept = Kept[texel];
	if (Mode != 0) {
		const float slice = Slice[uint3(texel, 0)];
		if (Mode == 1 ? slice != kept : slice > kept)
			Result.InterlockedAdd(24, 1);
		return;
	}
	const float redrawn = Redrawn[texel];
	if (redrawn < 1.0)
		Result.InterlockedAdd(20, 1);
	if (kept == redrawn)
		return;
	Result.InterlockedAdd(0, 1);
	Result.InterlockedMax(4, texel.x + 1);
	Result.InterlockedMax(8, texel.y + 1);
	Result.InterlockedMax(12, 65535 - texel.x);
	Result.InterlockedMax(16, 65535 - texel.y);
}
