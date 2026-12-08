// (53at) "Penumbra v2: Half-Resolution Wide Filter" (Point Light Shadows > Point Lights > Advanced, under the Fast Path): the half-resolution
// input PointDenoiseV2FastCS's wide pass reads for wide radii (PL_WIDEMIP). One texel per 2 x 2 block of the render area:
//   x = the four slot ids of the block's top-left pixel (the representative, as PLPacked.x),
//   y = per slot (byte s) the mean visibility (Lit, 0 - 255) of the block's pixels that hold the same source in slots 0 - 3 and lie on the
//       representative's surface (distance from the camera within 1 % + 2 units, the denoiser's plane tolerance),
//   z = per slot (byte s) how many pixels that mean has (0 - 4),
//   w = the representative's depth (float bits).
// One tap of the wide pass then reads four pixels' worth of samples in one load, so it needs fewer taps for the same sample count.
// Precedent: denoisers that run their wide stages on reduced-resolution / pre-averaged input (NRD REBLUR's mip-based history fix,
// SIGMA / FidelityFX Shadows' per-tile work, half-resolution modes with depth-aware reconstruction).

#include "RayTracing/Common.hlsli"

cbuffer PointDenoiseCB : register(b1)
{
	float4 PLParams;  // z flags (asuint); the rest of PointDenoiseCB is not read here
};

Texture2D<uint2> PLPacked : register(t0);
Texture2D<float> DepthMask : register(t1);

RWTexture2D<uint4> OutMip : register(u0);

static const uint kPLFlagFractional = 65536u;  // PointDenoiseV2FastCS

// PointDenoiseV2FastCS's Lit() from the ray byte.
float LitByte(uint a_b)
{
	const bool partial = (asuint(PLParams.z) & kPLFlagFractional) != 0u && a_b >= 128u;
	return a_b >= 255u ? 1.0 : (partial ? saturate((float(a_b) - 128.0) / 126.0) : 0.0);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	const int2 rep = int2(dtid.xy) * 2;
	if (any(rep >= int2(Size.xy)))
		return;
	const int2 maxP = int2(Size.xy) - 1;
	const float d0 = abs(DepthMask[rep]);
	const uint2 r0 = PLPacked[rep];
	uint4 o = uint4(r0.x, 0u, 0u, asuint(d0));
	[branch] if (!RTIsSky(d0) && r0.x != 0u)
	{
		const float dist0 = length(RTPosition(rep, d0));
		const float tol = dist0 * 0.01 + 2.0;
		float4 sum = 0.0, cnt = 0.0;
		[unroll] for (int k = 0; k < 4; ++k)
		{
			const int2 q = min(rep + int2(k & 1, k >> 1), maxP);
			const float dq = abs(DepthMask[q]);
			const uint2 pq = k == 0 ? r0 : PLPacked[q];
			[branch] if ((k == 0 || any(q != rep)) && !RTIsSky(dq) && abs(length(RTPosition(q, dq)) - dist0) <= tol)
			{
				[unroll] for (uint s = 0u; s < 4u; ++s)
				{
					const uint id = (r0.x >> (8u * s)) & 0xFFu;
					uint rayByte = 0u;
					bool found = false;
					[unroll] for (int t = 3; t >= 0; --t)
					{
						if (id != 0u && ((pq.x >> (8u * uint(t))) & 0xFFu) == id) {
							rayByte = (pq.y >> (8u * uint(t))) & 0xFFu;
							found = true;
						}
					}
					if (found) {
						sum[s] += LitByte(rayByte);
						cnt[s] += 1.0;
					}
				}
			}
		}
		[unroll] for (uint s = 0u; s < 4u; ++s)
		{
			const uint mean = cnt[s] > 0.0 ? uint(sum[s] / cnt[s] * 255.0 + 0.5) : 0u;
			o.y |= mean << (8u * s);
			o.z |= uint(cnt[s]) << (8u * s);
		}
	}
	OutMip[dtid.xy] = o;
}
