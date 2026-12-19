/**
 * Motion Blur (54o) - neighbour max ("Edge Reconstruction: Fixed (new)").
 *
 * The longest tile vector in the 3x3 tiles around each tile (McGuire et al. 2012). All nine tiles take part: the blur is mirrored
 * (samples on both sides of the pixel), so a diagonal tile's vector reaches the centre tile whichever way it points.
 */

#include "PostProcessing/MotionBlur/motionblur_v2common.hlsli"

Texture2D<float2> TexTileMax : register(t0);
RWTexture2D<float2> RWTexNeighborMax : register(u0);

[numthreads(8, 8, 1)] void main(uint3 DTid : SV_DispatchThreadID) {
	if (any(DTid.xy >= TileCount))
		return;

	float2 best = 0.0f;
	float bestL2 = 0.0f;
	[unroll] for (int y = -1; y <= 1; y++)
	{
		[unroll] for (int x = -1; x <= 1; x++)
		{
			int2 t = int2(DTid.xy) + int2(x, y);
			if (any(t < 0) || any(t >= (int2)TileCount))
				continue;
			float2 v = TexTileMax[t];
			float l2 = dot(v, v);
			if (l2 > bestL2) {
				bestL2 = l2;
				best = v;
			}
		}
	}
	RWTexNeighborMax[DTid.xy] = best;
}
