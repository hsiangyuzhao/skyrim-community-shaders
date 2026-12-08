// (53ah) "Penumbra v2: Tile Classification" (Point Light Shadows > Point Lights > Advanced, under Penumbra v2: Fast Path). The tile pre-pass
// of NRD SIGMA (SIGMA_ClassifyTiles: per tile whether any pixel is in shadow, so the blur skips the rest) and of AMD FidelityFX Shadows
// (ffx_denoiser_shadows_tileclassification: fully lit / fully shadowed 8 x 8 tiles are not filtered), per light source, since our slots hold
// different lights per pixel.
//
// Per 8 x 8 tile of the render area and per source (ids 1 - 64), one byte:
//   bits 0 - 4  floor(t x 31) of the smallest blocked sample's distance ratio t (TracePointLightsCS: sqrt(blocker distance / light
//               distance)); 31 with no blocked sample;
//   bit 5       some sample of the source is blocked (PointDenoiseV2FastCS's BlockerT);
//   bit 6       some sample is not fully lit (Lit < 1: blocked, or a Soft Hand-Off fraction);
//   bit 7       some sample is not blocked.
// Stored as 16 uints per tile (4 sources per uint, source s in byte s & 3 of uint s >> 2), raw byte address buffer.
// Pass 1 (default): one 8 x 8 group per tile; slots 0 - 3 from PointTapPackCS's packed record (t0), slots 4 - 5 from PLWide (t1, with
//   kPLFlagWide). Every sample of the tile counts (no plane test: a superset of the samples PointDenoiseV2FastCS's taps accept).
// Pass 2 (PL_TILE_DILATE_H) / 3 (PL_TILE_DILATE_V): the records combined over +-4 tiles horizontally, then vertically (min of the ratio
//   field, or of the bits; separable): the 9 x 9 tiles around a tile = at least 32 px around each of its pixels, the farthest any tap of
//   PointDenoiseV2FastCS reaches (kYoungMaxRadius 32, the probe 24).
// PointDenoiseV2FastCS PL_TILECLASS reads the dilated byte of its own tile: no bit 6 (all samples within 32 px fully lit) or no bit 7 (all
// blocked) = the wide pass would return the 3x3's mean exactly: its taps are skipped; no blocked sample in the 3x3 = the probe's
// blocker ratio is (bits 0 - 4 / 31)^2 (bit 5 clear: none, no wide pass) instead of its 12 taps.

#include "RayTracing/Common.hlsli"

cbuffer PointDenoiseCB : register(b1)
{
	float4 PLParams;  // z flags (asuint)
};

static const uint kPLFlagWide = 32u;
static const uint kPLFlagFractional = 65536u;
static const uint kSources = 64u;
static const uint kWords = 16u;     // uints per tile
static const uint kEmpty = 0x1F1F1F1Fu;  // no sample: ratio field 31, no bits
static const int kDilate = 4;

#if defined(PL_TILE_DILATE_H) || defined(PL_TILE_DILATE_V)
ByteAddressBuffer TileIn : register(t0);
RWByteAddressBuffer TileOut : register(u0);

uint Combine(uint a_a, uint a_b)
{
	uint r = 0u;
	[unroll] for (uint k = 0u; k < 4u; ++k)
	{
		const uint a = (a_a >> (8u * k)) & 0xFFu, b = (a_b >> (8u * k)) & 0xFFu;
		r |= (min(a & 31u, b & 31u) | ((a | b) & 0xE0u)) << (8u * k);
	}
	return r;
}

// One thread per (tile, word): 4 tiles x 16 words per group of 64.
[numthreads(64, 1, 1)] void main(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	const int tw = int((Size.x + 7u) >> 3u), th = int((Size.y + 7u) >> 3u);
	const int2 tile = int2(int(gid.x) * 4 + int(gi >> 4u), int(gid.y));
	const uint word = gi & 15u;
	if (tile.x >= tw || tile.y >= th)
		return;
	uint r = kEmpty;
	[loop] for (int k = -kDilate; k <= kDilate; ++k)
	{
#	if defined(PL_TILE_DILATE_H)
		const int2 q = int2(tile.x + k, tile.y);
#	else
		const int2 q = int2(tile.x, tile.y + k);
#	endif
		if (all(q >= int2(0, 0)) && q.x < tw && q.y < th)
			r = Combine(r, TileIn.Load((uint(q.y * tw + q.x) * kWords + word) * 4u));
	}
	TileOut.Store((uint(tile.y * tw + tile.x) * kWords + word) * 4u, r);
}
#else
Texture2D<uint2> PLPacked : register(t0);
Texture2D<unorm float4> PLWide : register(t1);
RWByteAddressBuffer TileOut : register(u0);

groupshared uint gsMin[kSources];
groupshared uint gsBits[kSources];

void Note(uint a_id, uint a_byte, bool a_fractional)
{
	if (a_id == 0u || a_id > kSources)
		return;
	const bool blocked = a_fractional ? a_byte <= 127u : a_byte <= 254u;  // BlockerT: raw < 127.5 / 255 (fractional), raw < 0.999
	const bool fullyLit = a_byte == 255u;                                  // Lit: raw >= 0.999
	uint previous;
	if (blocked) {
		const float t = float(a_byte) * (a_fractional ? (1.0 / 127.0) : (1.0 / 254.0));
		InterlockedMin(gsMin[a_id - 1u], min(uint(t * 31.0), 31u), previous);
	}
	const uint bits = (blocked ? 32u : 128u) | (fullyLit ? 0u : 64u);
	InterlockedOr(gsBits[a_id - 1u], bits, previous);
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint3 gid : SV_GroupID, uint gi : SV_GroupIndex) {
	gsMin[gi] = 31u;
	gsBits[gi] = 0u;
	GroupMemoryBarrierWithGroupSync();
	const uint flags = asuint(PLParams.z);
	const bool fractional = (flags & kPLFlagFractional) != 0u;
	if (all(dtid.xy < Size.xy)) {
		const uint2 packed = PLPacked[dtid.xy];
		[unroll] for (uint s = 0u; s < 4u; ++s)
			Note((packed.x >> (8u * s)) & 0xFFu, (packed.y >> (8u * s)) & 0xFFu, fractional);
		[branch] if (flags & kPLFlagWide)
		{
			const uint4 w = uint4(PLWide[dtid.xy] * 255.0 + 0.5);
			Note(w.x & 0x7Fu, w.z, fractional);
			Note(w.y & 0x7Fu, w.w, fractional);
		}
	}
	GroupMemoryBarrierWithGroupSync();
	if (gi < kWords) {
		uint r = 0u;
		[unroll] for (uint k = 0u; k < 4u; ++k)
			r |= (gsMin[gi * 4u + k] | gsBits[gi * 4u + k]) << (8u * k);
		const uint tw = (Size.x + 7u) >> 3u;
		TileOut.Store(((gid.y * tw + gid.x) * kWords + gi) * 4u, r);
	}
}
#endif
