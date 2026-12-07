// (53s) Extra Lights Where Crowded: skip the slot 4 - 5 reads where no pixel near uses those slots (PointDenoiseV2CS / PointDenoiseV2StabCS).
//
// Pass 1 (default): one 8 x 8 group per tile of the render area: TileRaw[tile] = 1 when any pixel of the tile holds a source in slot 4 or 5
//   (PLWide xy: source + 1 bytes; any non-zero byte counts, a superset of what the denoisers match).
// Pass 2 (PL_TILE_DILATE): TileNear[tile] = 1 when any tile within 4 tiles (32 px each way) has TileRaw set.
//
// The denoisers read slot 4 - 5 data of the current trace (PLWide) only at taps within 32 px of the pixel (kYoungMaxRadius, the probe's 24 px,
// the 3x3, the 5x5 of the temporal stabilisation), and a tap's slot 4 - 5 entry only matters through a source id it holds. So where TileNear is
// 0 every such read would return empty ids: skipping it (empty ids, values 1) gives the same result, bit for bit. Nothing else is skipped.

#if defined(PL_TILE_DILATE)
Texture2D<uint> TileRaw : register(t0);
RWTexture2D<uint> TileNear : register(u0);

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID)
{
	uint w, h;
	TileRaw.GetDimensions(w, h);
	if (dtid.x >= w || dtid.y >= h)
		return;
	uint near = 0u;
	[loop] for (int j = -4; j <= 4; ++j)
	{
		[loop] for (int i = -4; i <= 4; ++i)
		{
			const int2 q = int2(dtid.xy) + int2(i, j);
			if (all(q >= int2(0, 0)) && all(q < int2(int(w), int(h))))
				near |= TileRaw[q];
		}
	}
	TileNear[dtid.xy] = near != 0u ? 1u : 0u;
}
#else
Texture2D<unorm float4> PLWide : register(t0);
RWTexture2D<uint> TileRaw : register(u0);

groupshared uint gsAny;

[numthreads(8, 8, 1)] void main(uint3 dtid : SV_DispatchThreadID, uint gi : SV_GroupIndex, uint3 gid : SV_GroupID)
{
	if (gi == 0u)
		gsAny = 0u;
	GroupMemoryBarrierWithGroupSync();
	uint w, h;
	PLWide.GetDimensions(w, h);
	if (dtid.x < w && dtid.y < h) {
		const uint2 bytes = uint2(PLWide[dtid.xy].xy * 255.0 + 0.5);
		if (any(bytes != 0u))
			InterlockedOr(gsAny, 1u);
	}
	GroupMemoryBarrierWithGroupSync();
	if (gi == 0u)
		TileRaw[gid.xy] = gsAny;
}
#endif
