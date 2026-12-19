// (54n E) "Characters: Smooth Coarse Heads in RT (Phong 1->4)": the ray-traced copy of a coarse head / face part (the vanilla 996-vertex head,
// ~0.66 u edges around nose and lips) refined once into 4 sub-triangles per triangle with Phong tessellation (Boubekeur & Alexa 2008,
// alpha = 3/4, the offline reference's tess5 surface), and its vertex normals recomputed on the denser mesh (the welded, area-weighted rule of
// CharacterCore MakeVertexNormals). Runs after the skinning (SkinMergedCS / SkinCharactersCS) and before the BLAS builds / refits, every frame
// the shape is skinned, so poses and face morphs (Sync Faces Every Frame) are followed.
//
// Two dispatches (Backend::RecordSkinTess), a UAV barrier between them:
//   (default)     one thread per traced vertex: the corners copy the skinned positions, edge vertex e of (a, b) gets the Phong point at the
//                 edge middle, p* = (1 - alpha) m + alpha (pi_a(m) + pi_b(m)) / 2 with m = (p_a + p_b) / 2 and pi_i(m) = m - ((m - p_i) . n_i) n_i,
//                 from the skinned positions and normals.
//   TESS_NORMALS  one thread per traced vertex: the sum of cross(p1 - p0, p2 - p0) over the sub-triangle corners of its weld group (a static
//                 list), turned by the shape's sign, octahedral-encoded after the traced positions (the skinned output's layout).
//
//   TESS_BASE     (54o E2, row flag 2) one thread per corner, dispatched before the edge points: the Phong step's base normal of every corner
//                 recomputed from THIS frame's skinned positions with MakeVertexNormals' rule (the sum of cross(p_b - p_a, p_c - p_a) over the
//                 parent triangles of its weld group, turned by the shape's sign), written to the corner's slot of the traced normals (the
//                 normals pass overwrites it afterwards). The skinned normals are the capture's rest normals turned by the bones: face morphs
//                 (expressions, phonemes, blinks; Sync Faces Every Frame) move the positions but never these normals (UpdateSkinRest uploads
//                 positions only), so at a moving mouth corner the Phong step projected onto tangent planes of another expression: a dent or
//                 ridge as large as the whole Phong lift there. Phong tessellation needs the vertex normals of the surface it refines
//                 (Boubekeur & Alexa 2008, section 3); deforming meshes recompute them from the deformed positions (UE skin cache
//                 "Recompute Tangents" for morph targets / cloth). The edge-point pass then reads these instead of the skinned normals.
//
// Root signature: the merged skinning's (Backend::CreateSkinMergedPipelines, 11 DWORDs, unchanged); Bones (t1) and Surface (u0) are unused.
//   b0 constants: x first group of this dispatch, y the group-row array's byte offset in Table, z the row array's byte offset, w unused
//   t2 Table: per group its row index (uint), then the rows (64 bytes each)
//   RestBlocks (t0 space1): the static topology; OutputUav (u0 space1): the skinned outputs (read) and the traced copies (written), all UAV.
// Row (uint4 x 4): (traced vertices, vertices, triangles, flags: 1 = flip, 2 = base normals from this frame's positions (54o E2)), (skinned block, skinned offset, traced block, traced offset),
//                  (static block, edges byte, weld groups byte, group starts byte), (group lists byte, sub-triangle indices byte, first group, 0)

cbuffer TessConstants : register(b0)
{
	uint GroupBase;
	uint GroupRowsOffset;
	uint RowsOffset;
	uint Unused;
};

ByteAddressBuffer Table : register(t2);
ByteAddressBuffer RestBlocks[32] : register(t0, space1);
RWByteAddressBuffer OutputUav[32] : register(u0, space1);

static const float kPhongAlpha = 0.75;
static const uint kMaxRing = 128u;  // per weld group (the CPU builder refuses a shape with a larger one)

uint OctEncode(float3 n)
{
	n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1e-20);
	float2 e = n.xy;
	if (n.z < 0.0)
		e = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	const int2 q = int2(round(clamp(e, -1.0, 1.0) * 32767.0));
	return (uint(q.x) & 0xFFFFu) | ((uint(q.y) & 0xFFFFu) << 16u);
}

float3 OctDecode(uint p)
{
	const float2 e = float2(asint(uint2(p << 16u, p)) >> 16) * (1.0 / 32767.0);
	float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
	const float t = max(-n.z, 0.0);
	n.xy += float2(n.x >= 0.0 ? -t : t, n.y >= 0.0 ? -t : t);
	return normalize(n);
}

[numthreads(64, 1, 1)] void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
	const uint group = GroupBase + gid.x;
	const uint row = Table.Load(GroupRowsOffset + group * 4u);
	const uint at = RowsOffset + row * 64u;
	const uint4 r0 = Table.Load4(at), r1 = Table.Load4(at + 16u), r2 = Table.Load4(at + 32u), r3 = Table.Load4(at + 48u);
	const uint traced = r0.x, vertices = r0.y, triangles = r0.z, flags = r0.w;
	const uint skinBlock = r1.x, skinOffset = r1.y, tessBlock = r1.z, tessOffset = r1.w;
	const uint staticBlock = r2.x, edgesAt = r2.y, weldAt = r2.z, groupsAt = r2.w;
	const uint listsAt = r3.x, indicesAt = r3.y, firstGroup = r3.z;
	const uint v = (group - firstGroup) * 64u + gtid.x;
	if (v >= traced || vertices == 0u)
		return;
	const ByteAddressBuffer topo = RestBlocks[NonUniformResourceIndex(staticBlock)];
	RWByteAddressBuffer skinned = OutputUav[NonUniformResourceIndex(skinBlock)];
	RWByteAddressBuffer tess = OutputUav[NonUniformResourceIndex(tessBlock)];
	const uint skinNormals = (vertices * 12u + 255u) & ~255u;
	const uint tessNormals = (traced * 12u + 255u) & ~255u;
#if defined(TESS_BASE)
	// (54o E2) The corner's base normal from this frame's positions. Its weld group's list holds one sub-triangle per parent-triangle corner in
	// the group (4t + k, k < 3: the corner's own sub-triangle), so the sum below is MakeVertexNormals' sum over the parents, each counted once
	// per corner it has in the group. A parent's corners: a = sub(4t).x, b = sub(4t + 1).y, c = sub(4t + 2).z.
	if (v >= vertices || (flags & 2u) == 0u)
		return;
	{
		const uint weld = topo.Load(weldAt + v * 4u);
		const uint2 span = topo.Load2(groupsAt + weld * 4u);
		const uint last = min(span.y, span.x + kMaxRing);
		float3 sum = 0.0;
		for (uint i = span.x; i < last; ++i) {
			const uint t = min(topo.Load(listsAt + i * 4u), triangles * 4u - 1u) >> 2u;
			const uint a = min(topo.Load(indicesAt + (t * 4u) * 12u), vertices - 1u);
			const uint b = min(topo.Load(indicesAt + (t * 4u + 1u) * 12u + 4u), vertices - 1u);
			const uint c = min(topo.Load(indicesAt + (t * 4u + 2u) * 12u + 8u), vertices - 1u);
			const float3 p0 = asfloat(skinned.Load3(skinOffset + a * 12u));
			const float3 p1 = asfloat(skinned.Load3(skinOffset + b * 12u));
			const float3 p2 = asfloat(skinned.Load3(skinOffset + c * 12u));
			sum += cross(p1 - p0, p2 - p0);
		}
		if (flags & 1u)
			sum = -sum;
		const float3 n = all(isfinite(sum)) && dot(sum, sum) > 1e-20 ? sum : OctDecode(skinned.Load(skinOffset + skinNormals + v * 4u));
		tess.Store(tessOffset + tessNormals + v * 4u, OctEncode(n));
	}
#else
	// The skinned normal(s) this vertex's surface starts from (corner: its own; edge point: the mean of its edge's two).
	float3 base;
	uint2 edge = uint2(v, v);
	if (v >= vertices)
		edge = min(topo.Load2(edgesAt + (v - vertices) * 8u), vertices - 1u);
	const float3 na = OctDecode(skinned.Load(skinOffset + skinNormals + edge.x * 4u));
	const float3 nb = OctDecode(skinned.Load(skinOffset + skinNormals + edge.y * 4u));
	base = na + nb;
	base = dot(base, base) > 1e-20 ? normalize(base) : na;
#if defined(TESS_NORMALS)
	const uint weld = topo.Load(weldAt + v * 4u);
	const uint2 span = topo.Load2(groupsAt + weld * 4u);
	const uint last = min(span.y, span.x + kMaxRing);
	float3 sum = 0.0;
	for (uint i = span.x; i < last; ++i) {
		const uint t = min(topo.Load(listsAt + i * 4u), triangles * 4u - 1u);
		const uint3 idx = min(topo.Load3(indicesAt + t * 12u), traced - 1u);
		const float3 p0 = asfloat(tess.Load3(tessOffset + idx.x * 12u));
		const float3 p1 = asfloat(tess.Load3(tessOffset + idx.y * 12u));
		const float3 p2 = asfloat(tess.Load3(tessOffset + idx.z * 12u));
		sum += cross(p1 - p0, p2 - p0);
	}
	if (flags & 1u)
		sum = -sum;
	const float3 n = all(isfinite(sum)) && dot(sum, sum) > 1e-20 ? sum : base;
	tess.Store(tessOffset + tessNormals + v * 4u, OctEncode(n));
#else
	float3 p;
	const float3 pa = asfloat(skinned.Load3(skinOffset + edge.x * 12u));
	if (v < vertices)
		p = pa;
	else {
		const float3 pb = asfloat(skinned.Load3(skinOffset + edge.y * 12u));
		const float3 m = 0.5 * (pa + pb);
		// (54o E2) Row flag 2: the corners' base normals of this frame (TESS_BASE, written to the traced normals' corner slots before this pass).
		const bool fresh = (flags & 2u) != 0u;
		const float3 ma = fresh ? OctDecode(tess.Load(tessOffset + tessNormals + edge.x * 4u)) : na;
		const float3 mb = fresh ? OctDecode(tess.Load(tessOffset + tessNormals + edge.y * 4u)) : nb;
		const float3 qa = m - dot(m - pa, ma) * ma;
		const float3 qb = m - dot(m - pb, mb) * mb;
		p = (1.0 - kPhongAlpha) * m + kPhongAlpha * (0.5 * qa + 0.5 * qb);
		if (!all(isfinite(p)))
			p = m;
	}
	tess.Store3(tessOffset + v * 12u, asuint(p));
#endif
#endif  // TESS_BASE
}
