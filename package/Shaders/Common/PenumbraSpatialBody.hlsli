// (53b) The body of one pass of the Penumbra denoiser's separable blur, included INSIDE the compute shader's main(uint3 dtid)
// (Ray Tracing's RayTracing/DenoiseSpatialCS.hlsl, Volumetric Shadows' VolumetricShadows/SoftSunShadowsCS.hlsl): as text, not as a
// function, so Ray Tracing's shader keeps exactly the code it had before 53b. The PF_* inputs are listed in Common/PenumbraFilter.hlsli.
// No include guard on purpose. Statements only; returns from main.
	const int2 p = int2(dtid.xy);
	const int2 size = int2((PF_SIZE + uint(PF_SCALE - 1)) / uint(PF_SCALE));
	if (any(p >= size))
		return;
	const float center = PF_SOURCE[p].x;
	const int2 maxP = size - 1;
	const uint flags = PF_FLAGS;

#	if defined(PF_VERTICAL)
	const float radius0 = PF_SOURCE[p].y;
	const int2 axis = int2(0, 1);
	if (radius0 < 0.5) {
		PF_OUTPUT[p] = float2(center, radius0);
		return;
	}
#	else
	const int2 axis = int2(1, 0);
	// (45l) Uniform tiles first (cheap): nothing to filter, no position needed.
	float tileBlocker = 0.0;
	bool flat = true;
	{
		const int2 tile = int2(uint2(PF_FULL_PIXEL(p)) / 8u);
		const int2 maxTile = int2((PF_SIZE + 7u) / 8u) - 1;
		float sum = 0.0, count = 0.0, lo = 2.0, hi = -1.0;
		[unroll] for (int ty = -1; ty <= 1; ++ty)
		{
			[unroll] for (int tx = -1; tx <= 1; ++tx)
			{
				const float4 t = PF_TILES[clamp(tile + int2(tx, ty), int2(0, 0), maxTile)];
				sum += t.x * t.y;
				count += t.y;
				lo = min(lo, t.z);
				hi = max(hi, t.w);
			}
		}
		flat = !(hi - lo > 0.02 && count > 0.0);
		tileBlocker = count > 0.0 ? sum / count : 0.0;
	}
	if (flat) {
		PF_OUTPUT[p] = float2(center, 0.0);
		return;
	}
#	endif
	float3 P;
	if (!PF_TRACED(p, P)) {
		PF_OUTPUT[p] = float2(center, 0.0);
		return;
	}
	const float dist = length(P);

#	if defined(PF_VERTICAL)
	const float radius = radius0;
#	else
	// Penumbra radius (in filter pixels) from the 3x3 tiles' blocker distance.
	// (47y) "Smooth Blur Width Between Tiles" (PF_FLAG_SMOOTH_TILE_RADIUS): that 3x3-tile blocker distance is known per tile, so the radius
	// steps at every 8x8 tile edge. Interpolated per pixel instead: bilinear between the 4 nearest tile centres' own 3x3-tile values
	// (a centre whose 3x3 tiles have no blocker is left out), never below kOwnTileGuard x this pixel's own tile value (a penumbra at a
	// shadow edge is not shrunk much by a neighbouring contact shadow; along tile edges the bilinear value already stays above it).
	[branch] if (flags & PF_FLAG_SMOOTH_TILE_RADIUS)
	{
		static const float kOwnTileGuard = 0.5;
		const int2 maxTile = int2((PF_SIZE + 7u) / 8u) - 1;
		const float2 tf = (float2(PF_FULL_PIXEL(p)) + 0.5 * float(PF_SCALE)) / 8.0 - 0.5;
		const int2 t0 = int2(floor(tf));
		const float2 ft = tf - float2(t0);
		// The 4x4 tiles around the 4 centres t0 .. t0 + 1: blocker sum and count each.
		float tSum[16], tCount[16];
		[unroll] for (int k = 0; k < 16; ++k)
		{
			const float4 t = PF_TILES[clamp(t0 + int2(k % 4 - 1, k / 4 - 1), int2(0, 0), maxTile)];
			tSum[k] = t.x * t.y;
			tCount[k] = t.y;
		}
		float bSum = 0.0, bWeight = 0.0;
		[unroll] for (int c = 0; c < 4; ++c)
		{
			const int cx = c & 1, cy = c >> 1;
			float s = 0.0, n = 0.0;
			[unroll] for (int j = 0; j < 9; ++j)
			{
				const int idx = (cy + j / 3) * 4 + (cx + j % 3);
				s += tSum[idx];
				n += tCount[idx];
			}
			const float bw = (cx ? ft.x : 1.0 - ft.x) * (cy ? ft.y : 1.0 - ft.y);
			if (n > 0.0) {
				bSum += bw * s / n;
				bWeight += bw;
			}
		}
		const float interpolated = bWeight > 1e-4 ? bSum / bWeight : tileBlocker;
		tileBlocker = max(interpolated, kOwnTileGuard * tileBlocker);
	}
	float radius;
	{
		const float width = 2.0 * tileBlocker * PF_TAN_CONE;
		const float3 Px = PF_POSITION(PF_FULL_PIXEL(p) + int2(PF_SCALE, 0), PF_DEPTH(PF_FULL_PIXEL(p)));
		const float footprint = max(length(Px - P), 1e-3);
		float maxRadius = PF_MAX_RADIUS / float(PF_SCALE);
		if (flags & PF_FLAG_FALLOFF)
			maxRadius *= lerp(1.0, PF_FALLOFF.z, saturate((dist - PF_FALLOFF.x) / max(PF_FALLOFF.y - PF_FALLOFF.x, 1.0)));
		radius = clamp(0.5 * width / footprint, 0.0, maxRadius);
	}
	if (radius < 0.5) {
		PF_OUTPUT[p] = float2(center, radius);
		return;
	}
#	endif

	// Plane of this pixel (depth normal, smaller step per axis as in the trace), at full resolution.
	float3 N;
	{
		const int2 f = PF_FULL_PIXEL(p);
		const int2 maxF = int2(PF_SIZE) - 1;
		const int2 pl = int2(max(f.x - 1, 0), f.y), pr = int2(min(f.x + 1, maxF.x), f.y);
		const int2 pu = int2(f.x, max(f.y - 1, 0)), pd = int2(f.x, min(f.y + 1, maxF.y));
		const float d0 = PF_DEPTH(f);
		const float dl = PF_DEPTH(pl), dr = PF_DEPTH(pr), du = PF_DEPTH(pu), dd = PF_DEPTH(pd);
#if defined(RT_NEW_PATH)
		N = RtDepthNormal(P, d0, dl, dr, du, dd, PF_POSITION(pl, dl), PF_POSITION(pr, dr), PF_POSITION(pu, du), PF_POSITION(pd, dd), (dist > 0.0 ? -P / dist : float3(0, 0, 1)), kRtNormalUnit);  // (A2) Common/SurfaceNormal.hlsli
#else  // the old-rule variant: the former lines (spec-r1-r2 A13), deleted with the old arm
		const float3 dx = abs(dl - d0) < abs(dr - d0) ? P - PF_POSITION(pl, dl) : PF_POSITION(pr, dr) - P;
		const float3 dy = abs(du - d0) < abs(dd - d0) ? P - PF_POSITION(pu, du) : PF_POSITION(pd, dd) - P;
		N = cross(dy, dx);
		const float len = length(N);
		N = len > 1e-12 ? N / len : (dist > 0.0 ? -P / dist : float3(0, 0, 1));
#endif
	}
#if defined(HR_ONE_RULE)
	const float planeTolerance = HR_Tolerance(dist, 0.0, HR_RowWith(kHRPlane, kHRPlane.rel, kHRPlane.abs * float(PF_SCALE)));  // (stage C) the plane row at this filter's scale
#else
	const float planeTolerance = dist * 0.01 + 2.0 * float(PF_SCALE);
#endif

	const int maxTaps = clamp(int(PF_MAX_TAPS), 1, 8);
	const int taps = min(int(ceil(radius)), maxTaps);
	const float stepPx = radius / float(taps);
	float sum = center, weights = 1.0;
	[loop] for (int k = -taps; k <= taps; ++k)
	{
		if (k == 0)
			continue;
		const float o = float(k) * stepPx;
		const int2 q = clamp(p + axis * int(round(o)), int2(0, 0), maxP);
		float3 Pq;
		if (!PF_TRACED(q, Pq))
			continue;
		const float x = o / radius;
#if defined(HR_ONE_RULE)
		const float w = exp(-2.0 * x * x) * HR_EdgeWeight(dot(N, Pq - P), planeTolerance);
#else
		const float w = exp(-2.0 * x * x) * exp(-abs(dot(N, Pq - P)) / planeTolerance);
#endif
		sum += PF_SOURCE[q].x * w;
		weights += w;
	}
	PF_OUTPUT[p] = float2(sum / weights, radius);
