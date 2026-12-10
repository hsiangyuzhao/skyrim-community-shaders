// (54e) S0.4 device self-test (Backend::SelfTest): the known-answer trace. One triangle (0,0,0) (1,0,0) (0,1,0) in a BLAS, one TLAS instance
// translated by (2, 3, 4). Thread 0 traces from (2.25, 3.25, 14) straight down (expected: a hit at t = 10), thread 1 straight up (expected: a miss).
// Out: per thread uint2 (hit 0 / 1, asuint(t) or asuint(-1)). Root signature: root SRV t0 (TLAS), root UAV u0 (Out).

RaytracingAccelerationStructure Scene : register(t0);
RWByteAddressBuffer Out : register(u0);

[numthreads(2, 1, 1)] void main(uint3 tid : SV_DispatchThreadID) {
	RayDesc ray;
	ray.Origin = float3(2.25, 3.25, 14.0);
	ray.Direction = tid.x == 0u ? float3(0.0, 0.0, -1.0) : float3(0.0, 0.0, 1.0);
	ray.TMin = 0.0;
	ray.TMax = 100.0;
	RayQuery<RAY_FLAG_FORCE_OPAQUE | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
	q.TraceRayInline(Scene, RAY_FLAG_NONE, 0xFF, ray);
	q.Proceed();
	const bool hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
	Out.Store2(tid.x * 8u, uint2(hit ? 1u : 0u, asuint(hit ? q.CommittedRayT() : -1.0)));
}
