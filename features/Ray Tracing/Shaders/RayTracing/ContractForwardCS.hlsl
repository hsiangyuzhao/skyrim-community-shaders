// (S4, specs/spec-s4.md 4.3) The D1 translation of the legacy hair layer (53aj, t56) into the visibility contract's forward record
// (RayTracing/VisibilityContract.hlsli, records A / B at t54 / t58). Runs only in the "Visibility Rules: New" build (VISIBILITY_CONTRACT),
// once per frame after the hair layer and the point slots' ids (t41) Lighting reads are bound.
//   bits   0 - 31: the legacy entry word w0 (tag in bits 0 - 7, recorded distance in 8 - 31, bit 31 = transmission entry), copied;
//   bits  32 - 37: the sun's V6 = legacy bits 24 - 29;
//   bits  38 - 49: remainder buckets 0 / 1 = 63 (none: the hair layer has no remainder);
//   slot k (0 - 5): id (7 bits) at 50 + 13 k, V6 at 57 + 13 k. Slots 0 - 3: the t41 id of this pixel (as the legacy reader decodes it)
//   and legacy bits 6 k - 6 k + 5; slots 4 - 5 empty (id 0, V6 63).
// The legacy reader matches the light's source against the same t41 ids and decodes V the same way (/ 62), so both arms give identical answers.

cbuffer ContractForwardCB : register(b0)
{
	uint4 Size;  // xy: render size
};

Texture2D<uint4> HairLayer : register(t0);  // t56: R16G16B16A16_UINT, the two legacy words as 16-bit halves
Texture2D<unorm float4> Sources : register(t1);  // t41: per slot source + 1 (low 7 bits)
RWTexture2D<uint4> RecordA : register(u0);  // record bits 0 - 63 as 16-bit halves
RWTexture2D<uint4> RecordB : register(u1);  // record bits 64 - 127

static const uint kSourceMask = 0x7Fu;
static const uint kV6None = 63u;

/// Writes a_width bits of a_value at bit a_pos of the 128-bit record (a_pos + a_width <= 128, a_width <= 16).
void Put(inout uint4 io_rec, uint a_pos, uint a_width, uint a_value)
{
	const uint v = a_value & ((1u << a_width) - 1u);
	const uint i = a_pos >> 5u;
	const uint o = a_pos & 31u;
	const uint lo = v << o;
	const uint hi = o + a_width > 32u ? v >> (32u - o) : 0u;
	[unroll] for (uint w = 0u; w < 4u; ++w)
	{
		if (w == i)
			io_rec[w] |= lo;
		if (w == i + 1u)
			io_rec[w] |= hi;
	}
}

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID) {
	if (any(dtid.xy >= Size.xy))
		return;
	const int3 pixel = int3(dtid.xy, 0);
	const uint4 h = HairLayer.Load(pixel);
	const uint w0 = h.x | (h.y << 16u);
	const uint bits = h.z | (h.w << 16u);
	const uint4 ids = uint4(Sources.Load(pixel) * 255.0 + 0.5) & kSourceMask;
	uint4 rec = uint4(w0, 0u, 0u, 0u);
	Put(rec, 32u, 6u, (bits >> 24u) & 63u);
	Put(rec, 38u, 6u, kV6None);
	Put(rec, 44u, 6u, kV6None);
	[unroll] for (uint k = 0u; k < 6u; ++k)
	{
		const uint id = k < 4u ? ids[min(k, 3u)] : 0u;
		const uint v6 = k < 4u ? (bits >> (6u * k)) & 63u : kV6None;
		Put(rec, 50u + 13u * k, 7u, id);
		Put(rec, 57u + 13u * k, 6u, v6);
	}
	RecordA[dtid.xy] = uint4(rec.x & 0xFFFFu, rec.x >> 16u, rec.y & 0xFFFFu, rec.y >> 16u);
	RecordB[dtid.xy] = uint4(rec.z & 0xFFFFu, rec.z >> 16u, rec.w & 0xFFFFu, rec.w >> 16u);
}
