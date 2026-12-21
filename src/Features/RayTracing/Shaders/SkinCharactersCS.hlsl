// (45i, RT characters) Skins a character shape's vertices on the ray tracer's D3D12 queue
// (cs_6_5, compiled at build time with the Windows SDK's dxc like TraceShadowsCS).
//
// One dispatch per shape, 64 vertices per group. Root bindings (Backend::CreateSkinPipeline):
//   b0 constants: x vertex count, y first bone of this shape in Bones, z bone count, w (53v) flags (bit 0: the shape has vertex normals)
//   t0 Rest  (raw): per vertex 32 bytes = float3 position (the mesh's own space), uint 4 x u8 bone
//                   index, float4 weights (normalized on the CPU); (53v) then, from the next 256-byte boundary, one
//                   octahedral snorm16 x 2 normal per vertex (with flag bit 0)
//   t1 Bones (raw): per bone 48 bytes = row-major float3x4, bone world * skin-to-bone, with the
//                   translation relative to the shape's draw origin (the actor), filled per frame
//   u0 Out   (raw): per vertex float3 position relative to the same origin = the BLAS vertex buffer; (53v) then, from the
//                   next 256-byte boundary, the skinned normal per vertex (octahedral snorm16 x 2; with flag bit 0)
// Bone indices were checked against the bone count on the CPU; they are clamped here as well.
// A non-finite result (a bad bone) falls back to the first bone alone, then to the origin, so a
// BLAS never holds NaN vertices (an update may not turn triangles inactive).
//
// (53v) SKIN_SURFACE: the surface record pass (Smooth-Surface Ray Start, TracePointLightsCS), one thread per triangle of a shape whose
// skinning has run (this frame or before: its output range holds the pose its BLAS was built / refit from). Bindings (same root signature):
//   b0 constants: x triangle count, y the shape's first record in Surface, z unused, w vertex count
//   t0 the shape's index buffer (raw, uint32 x 3 per triangle), t1 its output range (skinned positions + normals, as above)
//   u0 Surface (raw): per triangle 32 bytes (the scene's character normals buffer, layout in spec-batch53v.md "Scene: skinned normals
//      buffer") = uint4 (n0, n1, n2: the corners' skinned vertex normals in index order, nf: the face normal; octahedral snorm16 x 2 each),
//      uint4 (half2 (e01, e02), half2 (e10, e12), half2 (e20, e21), s) with eij = dot(p_j - p_i, n_i): the corner tangent-plane heights
//      Hanika's shading-point offset needs (dot(P - p_i, n_i) = sum_j b_j eij for P = sum_j b_j p_j).

#include "../../../../package/Shaders/Common/OctNormal.hlsli"  // (A2) OctDecodeSnorm16: the one decoder of this format
#include "CharVersionRule.hlsli"  // (F6-2) the surface record's scale word (CHAR_RECORD_SCALE_WORD): one definition for both record passes
cbuffer SkinConstants : register(b0)
{
	uint VertexCount;
	uint BoneBase;
	uint BoneCount;
	uint Flags;
};

ByteAddressBuffer Rest : register(t0);
ByteAddressBuffer Bones : register(t1);
RWByteAddressBuffer Out : register(u0);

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

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID)
{
	// VertexCount = the triangle count here, BoneBase the first record, Flags the vertex count (names from the skinning's constants).
	const uint t = dtid.x;
	if (t >= VertexCount)
		return;
	const uint vertices = Flags;
	const uint3 idx = min(Rest.Load3(t * 12u), max(vertices, 1u) - 1u);
	const uint normalBase = (vertices * 12u + 255u) & ~255u;
	const float3 p0 = asfloat(Bones.Load3(idx.x * 12u)), p1 = asfloat(Bones.Load3(idx.y * 12u)), p2 = asfloat(Bones.Load3(idx.z * 12u));
	const uint3 np = uint3(Bones.Load(normalBase + idx.x * 4u), Bones.Load(normalBase + idx.y * 4u), Bones.Load(normalBase + idx.z * 4u));
	const float3 n0 = OctDecodeSnorm16(np.x), n1 = OctDecodeSnorm16(np.y), n2 = OctDecodeSnorm16(np.z);
	float3 e01e02 = float3(dot(p1 - p0, n0), dot(p2 - p0, n0), 0.0);
	float3 e10e12 = float3(dot(p0 - p1, n1), dot(p2 - p1, n1), 0.0);
	float3 e20e21 = float3(dot(p0 - p2, n2), dot(p1 - p2, n2), 0.0);
	// Non-finite or out of half range (a bad vertex): no offset (the flat triangle).
	const bool ok = all(isfinite(e01e02.xy)) && all(isfinite(e10e12.xy)) && all(isfinite(e20e21.xy)) && all(abs(e01e02.xy) < 60000.0) &&
	                all(abs(e10e12.xy) < 60000.0) && all(abs(e20e21.xy) < 60000.0);
	if (!ok) {
		e01e02 = 0.0;
		e10e12 = 0.0;
		e20e21 = 0.0;
	}
	// (53v) The face normal (the winding's own sign, turned to the side the corner normals point to: outward), for consumers that want the flat
	// facet; a degenerate triangle takes the mean corner normal.
	float3 g = cross(p1 - p0, p2 - p0);
	const float3 nMean = n0 + n1 + n2;
	if (!all(isfinite(g)) || dot(g, g) < 1e-20)
		g = nMean;
	if (dot(g, nMean) < 0.0)
		g = -g;
	const uint base = (BoneBase + t) * 32u;
	Out.Store4(base, uint4(np, OctEncode(g)));
	Out.Store4(base + 16u, uint4(f32tof16(e01e02.x) | (f32tof16(e01e02.y) << 16u), f32tof16(e10e12.x) | (f32tof16(e10e12.y) << 16u),
							   f32tof16(e20e21.x) | (f32tof16(e20e21.y) << 16u), CHAR_RECORD_SCALE_WORD(p0, p1, p2)));  // (F6-2) s
}

#else

float3 Transform(uint bone, float4 position)
{
	const uint offset = (BoneBase + bone) * 48u;
	const float4 r0 = asfloat(Bones.Load4(offset));
	const float4 r1 = asfloat(Bones.Load4(offset + 16u));
	const float4 r2 = asfloat(Bones.Load4(offset + 32u));
	return float3(dot(r0, position), dot(r1, position), dot(r2, position));
}

[numthreads(64, 1, 1)] void main(uint3 dtid : SV_DispatchThreadID)
{
	const uint v = dtid.x;
	if (v >= VertexCount || BoneCount == 0u)
		return;
	const uint base = v * 32u;
	const float4 position = float4(asfloat(Rest.Load3(base)), 1.0);
	const uint bones = Rest.Load(base + 12u);
	const float4 weights = asfloat(Rest.Load4(base + 16u));
	const uint last = BoneCount - 1u;

	float3 result = 0.0;
	[unroll] for (uint i = 0u; i < 4u; ++i)
	{
		const uint bone = min((bones >> (8u * i)) & 0xFFu, last);
		if (weights[i] != 0.0)
			result += weights[i] * Transform(bone, position);
	}
	if (!all(isfinite(result))) {
		result = Transform(min(bones & 0xFFu, last), position);
		if (!all(isfinite(result)))
			result = 0.0;
	}
	Out.Store3(v * 12u, asuint(result));
	// (53v) The vertex normal through the same bones' rotation part (w = 0: no translation), renormalised.
	[branch] if (Flags & kFlagNormals)
	{
		const float4 n = float4(OctDecodeSnorm16(Rest.Load(((VertexCount * 32u + 255u) & ~255u) + v * 4u)), 0.0);
		float3 sn = 0.0;
		[unroll] for (uint j = 0u; j < 4u; ++j)
		{
			const uint bone = min((bones >> (8u * j)) & 0xFFu, last);
			if (weights[j] != 0.0)
				sn += weights[j] * Transform(bone, n);
		}
		if (!all(isfinite(sn)) || dot(sn, sn) < 1e-20)
			sn = Transform(min(bones & 0xFFu, last), n);
		if (!all(isfinite(sn)) || dot(sn, sn) < 1e-20)
			sn = n.xyz;
		Out.Store(((VertexCount * 12u + 255u) & ~255u) + v * 4u, OctEncode(sn));
	}
}

#endif
