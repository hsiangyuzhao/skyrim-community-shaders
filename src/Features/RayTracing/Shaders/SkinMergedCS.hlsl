// (S1.4a C4, specs/spec-s14.md §3) Merged character skinning: one dispatch skins every shape of the frame (SkinCharactersCS did one dispatch
// per shape), and with SKIN_SURFACE one dispatch writes every surface record (SkinCharactersCS SKIN_SURFACE: one per job).
// The per-shape work is SkinCharactersCS's exactly (the same loads, the same arithmetic in the same order, the same stores); only where a
// shape's data is found changes: a table row per shape / job instead of root constants and root views. Any change to the arithmetic of
// SkinCharactersCS.hlsl must be made here as well (screplay compares the skinned outputs of both paths byte for byte, s14-definitions S14.4).
//
// Groups: every shape / job owns ceil(count / 64) consecutive groups (a group never spans two rows), so a group's row is uniform.
// Root bindings (Backend::CreateSkinMergedPipelines, 11 DWORDs):
//   b0 constants: x first group of this dispatch (a dispatch covers at most 65 535 groups), y the group-row array's byte offset in Table,
//                 z the row array's byte offset in Table, w unused
//   t1 Bones (raw, root SRV): per bone 48 bytes (SkinCharactersCS); the surface pass binds Table here (unused)
//   t2 Table (raw, root SRV): the per-group row index (uint each) and the rows (48 bytes each), written per frame by the CPU
//   table: t0 space1 RestBlocks[32]: raw SRVs of the skin static pool blocks (rest vertices, normals, index buffers)
//          t0 space2 OutputSrv[32]:  raw SRVs of the skinned-output pool blocks (the surface pass reads them)
//          u0 space1 OutputUav[32]:  raw UAVs of the same blocks (the skinning writes them)
//   u0 Surface (raw, root UAV): the character surface records (the surface pass)
// Skinning row (uint4 x 3): (vertices, first bone, bone count, flags), (rest block, rest offset, output block, output offset), (first group, 0, 0, 0)
// Surface row (uint4 x 3): (triangles, first record, 0, vertex count), (index block, index offset, output block, output offset), (first group, 0, 0, 0)

#include "../../../../package/Shaders/Common/OctNormal.hlsli"  // (A2) OctDecodeSnorm16: the one decoder of this format
#include "CharVersionRule.hlsli"  // (F6-2) the surface record's scale word (CHAR_RECORD_SCALE_WORD): one definition for both record passes
cbuffer MergedConstants : register(b0)
{
	uint GroupBase;
	uint GroupRowsOffset;
	uint RowsOffset;
	uint Unused;
};

ByteAddressBuffer Bones : register(t1);
ByteAddressBuffer Table : register(t2);
ByteAddressBuffer RestBlocks[32] : register(t0, space1);
ByteAddressBuffer OutputSrv[32] : register(t0, space2);
RWByteAddressBuffer OutputUav[32] : register(u0, space1);
RWByteAddressBuffer Surface : register(u0);

static const uint kFlagNormals = 1u;

uint OctEncode(float3 n)
{
	n /= max(abs(n.x) + abs(n.y) + abs(n.z), 1e-20);
	float2 e = n.xy;
	if (n.z < 0.0)
		e = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
	const int2 q = int2(round(clamp(e, -1.0, 1.0) * 32767.0));
	return (uint(q.x) & 0xFFFFu) | ((uint(q.y) & 0xFFFFu) << 16u);
}

// (A2) The decoder is Common/OctNormal.hlsli OctDecodeSnorm16 (one per storage format).

#if defined(SKIN_SURFACE)

[numthreads(64, 1, 1)] void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
	const uint group = GroupBase + gid.x;
	const uint row = Table.Load(GroupRowsOffset + group * 4u);
	const uint4 r0 = Table.Load4(RowsOffset + row * 48u);
	const uint4 r1 = Table.Load4(RowsOffset + row * 48u + 16u);
	const uint firstGroup = Table.Load(RowsOffset + row * 48u + 32u);
	const uint triangles = r0.x;
	const uint recordBase = r0.y;
	const uint vertices = r0.w;
	const uint indexBlock = r1.x, indexOffset = r1.y, outBlock = r1.z, outOffset = r1.w;
	const uint t = (group - firstGroup) * 64u + gtid.x;
	if (t >= triangles)
		return;
	const ByteAddressBuffer indices = RestBlocks[NonUniformResourceIndex(indexBlock)];
	const ByteAddressBuffer skinned = OutputSrv[NonUniformResourceIndex(outBlock)];
	const uint3 idx = min(indices.Load3(indexOffset + t * 12u), max(vertices, 1u) - 1u);
	const uint normalBase = (vertices * 12u + 255u) & ~255u;
	const float3 p0 = asfloat(skinned.Load3(outOffset + idx.x * 12u)), p1 = asfloat(skinned.Load3(outOffset + idx.y * 12u)),
				 p2 = asfloat(skinned.Load3(outOffset + idx.z * 12u));
	const uint3 np = uint3(skinned.Load(outOffset + normalBase + idx.x * 4u), skinned.Load(outOffset + normalBase + idx.y * 4u),
		skinned.Load(outOffset + normalBase + idx.z * 4u));
	const float3 n0 = OctDecodeSnorm16(np.x), n1 = OctDecodeSnorm16(np.y), n2 = OctDecodeSnorm16(np.z);
	float3 e01e02 = float3(dot(p1 - p0, n0), dot(p2 - p0, n0), 0.0);
	float3 e10e12 = float3(dot(p0 - p1, n1), dot(p2 - p1, n1), 0.0);
	float3 e20e21 = float3(dot(p0 - p2, n2), dot(p1 - p2, n2), 0.0);
	const bool ok = all(isfinite(e01e02.xy)) && all(isfinite(e10e12.xy)) && all(isfinite(e20e21.xy)) && all(abs(e01e02.xy) < 60000.0) &&
	                all(abs(e10e12.xy) < 60000.0) && all(abs(e20e21.xy) < 60000.0);
	if (!ok) {
		e01e02 = 0.0;
		e10e12 = 0.0;
		e20e21 = 0.0;
	}
	float3 g = cross(p1 - p0, p2 - p0);
	const float3 nMean = n0 + n1 + n2;
	if (!all(isfinite(g)) || dot(g, g) < 1e-20)
		g = nMean;
	if (dot(g, nMean) < 0.0)
		g = -g;
	const uint base = (recordBase + t) * 32u;
	Surface.Store4(base, uint4(np, OctEncode(g)));
	Surface.Store4(base + 16u, uint4(f32tof16(e01e02.x) | (f32tof16(e01e02.y) << 16u), f32tof16(e10e12.x) | (f32tof16(e10e12.y) << 16u),
								   f32tof16(e20e21.x) | (f32tof16(e20e21.y) << 16u), CHAR_RECORD_SCALE_WORD(p0, p1, p2)));  // (F6-2) s
}

#else

float3 Transform(uint boneBase, uint bone, float4 position)
{
	const uint offset = (boneBase + bone) * 48u;
	const float4 r0 = asfloat(Bones.Load4(offset));
	const float4 r1 = asfloat(Bones.Load4(offset + 16u));
	const float4 r2 = asfloat(Bones.Load4(offset + 32u));
	return float3(dot(r0, position), dot(r1, position), dot(r2, position));
}

[numthreads(64, 1, 1)] void main(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID)
{
	const uint group = GroupBase + gid.x;
	const uint row = Table.Load(GroupRowsOffset + group * 4u);
	const uint4 r0 = Table.Load4(RowsOffset + row * 48u);
	const uint4 r1 = Table.Load4(RowsOffset + row * 48u + 16u);
	const uint firstGroup = Table.Load(RowsOffset + row * 48u + 32u);
	const uint VertexCount = r0.x, BoneBase = r0.y, BoneCount = r0.z, Flags = r0.w;
	const uint restBlock = r1.x, restOffset = r1.y, outBlock = r1.z, outOffset = r1.w;
	const uint v = (group - firstGroup) * 64u + gtid.x;
	if (v >= VertexCount || BoneCount == 0u)
		return;
	const ByteAddressBuffer Rest = RestBlocks[NonUniformResourceIndex(restBlock)];
	const uint base = restOffset + v * 32u;
	const float4 position = float4(asfloat(Rest.Load3(base)), 1.0);
	const uint bones = Rest.Load(base + 12u);
	const float4 weights = asfloat(Rest.Load4(base + 16u));
	const uint last = BoneCount - 1u;

	float3 result = 0.0;
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const uint bone = min((bones >> (8u * i)) & 0xFFu, last);
		if (weights[i] != 0.0)
			result += weights[i] * Transform(BoneBase, bone, position);
	}
	if (!all(isfinite(result))) {
		result = Transform(BoneBase, min(bones & 0xFFu, last), position);
		if (!all(isfinite(result)))
			result = 0.0;
	}
	OutputUav[NonUniformResourceIndex(outBlock)].Store3(outOffset + v * 12u, asuint(result));
	[branch] if (Flags & kFlagNormals)
	{
		const float4 n = float4(OctDecodeSnorm16(Rest.Load(restOffset + ((VertexCount * 32u + 255u) & ~255u) + v * 4u)), 0.0);
		float3 sn = 0.0;
		[unroll] for (uint j = 0u; j < 4u; ++j)
		{
			const uint bone = min((bones >> (8u * j)) & 0xFFu, last);
			if (weights[j] != 0.0)
				sn += weights[j] * Transform(BoneBase, bone, n);
		}
		if (!all(isfinite(sn)) || dot(sn, sn) < 1e-20)
			sn = Transform(BoneBase, min(bones & 0xFFu, last), n);
		if (!all(isfinite(sn)) || dot(sn, sn) < 1e-20)
			sn = n.xyz;
		OutputUav[NonUniformResourceIndex(outBlock)].Store(outOffset + ((VertexCount * 12u + 255u) & ~255u) + v * 4u, OctEncode(sn));
	}
}

#endif
