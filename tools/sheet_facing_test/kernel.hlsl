// (R3 step 2) sheet_facing_test: what CandidateTriangleFrontFace() reports for an inline RayQuery on the character cut-out geometry's setup
// (geometry NO_DUPLICATE_ANYHIT_INVOCATION, instance TRIANGLE_CULL_DISABLE, query FORCE_NON_OPAQUE, as Backend / Visibility.hlsli). One ray per
// triangle: from Rays[i].origin toward Rays[i].dir; the first candidate of the target primitive is recorded: 0 not met, 1 front face, 2 back face.
#define RS "RootConstants(num32BitConstants=4, b0), SRV(t0), SRV(t1), UAV(u0)"

struct Ray
{
	float3 origin;
	uint target;
	float3 dir;
	float tMax;
};

RaytracingAccelerationStructure Scene : register(t0);
StructuredBuffer<Ray> Rays : register(t1);
RWStructuredBuffer<uint> Out : register(u0);

cbuffer C : register(b0)
{
	uint RayCount;
	uint pad0, pad1, pad2;
};

[RootSignature(RS)]
[numthreads(64, 1, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= RayCount)
		return;
	const Ray ray = Rays[id.x];
	RayDesc r;
	r.Origin = ray.origin;
	r.Direction = ray.dir;
	r.TMin = 0.0;
	r.TMax = ray.tMax;
	uint result = 0u;
	RayQuery<RAY_FLAG_FORCE_NON_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, r);
	while (q.Proceed()) {
		if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE || q.CandidatePrimitiveIndex() != ray.target || result != 0u)
			continue;
		result = q.CandidateTriangleFrontFace() ? 1u : 2u;
	}
	Out[id.x] = result;
}
