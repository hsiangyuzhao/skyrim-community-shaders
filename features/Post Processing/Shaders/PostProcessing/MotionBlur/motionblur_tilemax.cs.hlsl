/**
 * Motion Blur (54o) - tile max ("Edge Reconstruction: Fixed (new)").
 *
 * One thread group per tile of TileSize x TileSize output pixels, TileSize = the largest blur radius (McGuire et al. 2012: a tile
 * no larger than the radius, so the 3x3 neighbour max below covers every pixel whose blur can reach the tile and nothing beyond).
 * The velocity texture is at render resolution; each tile reads the velocity texels under its output-pixel rectangle. Output: the
 * longest blur vector in the tile, output pixels (already x shutter and clamped), unencoded (no 20-pixel cap).
 */

#include "PostProcessing/MotionBlur/motionblur_v2common.hlsli"

Texture2D<float2> TexVelocity : register(t0);
RWTexture2D<float2> RWTexTileMax : register(u0);

#define GROUP 16
groupshared float4 gMax[GROUP * GROUP];  // xy vector, z squared length

[numthreads(GROUP, GROUP, 1)] void main(uint3 Gid : SV_GroupID, uint3 GTid : SV_GroupThreadID, uint GI : SV_GroupIndex) {
	const float2 scale = VelocitySize / OutputSize;
	const uint2 v0 = min((uint2)floor(Gid.xy * TileSize * scale), (uint2)VelocitySize - 1);
	const uint2 v1 = clamp((uint2)ceil((Gid.xy + 1) * TileSize * scale), v0 + 1, (uint2)VelocitySize);

	float4 best = 0.0f;
	for (uint y = v0.y + GTid.y; y < v1.y; y += GROUP) {
		for (uint x = v0.x + GTid.x; x < v1.x; x += GROUP) {
			float2 v = VelocityToPixels(TexVelocity[uint2(x, y)]);
			float l2 = dot(v, v);
			[flatten] if (l2 > best.z) best = float4(v, l2, 0.0f);
		}
	}
	gMax[GI] = best;
	GroupMemoryBarrierWithGroupSync();

	[unroll] for (uint stride = GROUP * GROUP / 2; stride > 0; stride >>= 1)
	{
		if (GI < stride) {
			float4 other = gMax[GI + stride];
			if (other.z > gMax[GI].z)
				gMax[GI] = other;
		}
		GroupMemoryBarrierWithGroupSync();
	}

	if (GI == 0 && all(Gid.xy < TileCount))
		RWTexTileMax[Gid.xy] = gMax[0].xy;
}
