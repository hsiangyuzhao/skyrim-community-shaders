#ifndef COMMON_SURFACE_NORMAL_HLSLI
#define COMMON_SURFACE_NORMAL_HLSLI
// (A2, contract 2026-12-19 "起点、法线、分类各一份") The ONE depth-reconstructed normal: RtDepthNormal, one function, its finishing policy a parameter.
// Per screen axis the neighbour with the smaller depth step (the one-sided difference that does not straddle a depth edge: the standard edge-aware
// reconstruction of screen-space AO and denoisers), crossed as cross(dy, dx), normalised; where the neighbours give none (|n| <= 1e-12): a_view, or 0
// with kRtNormalZero; with kRtNormalFlip turned to face a_view (the direction to the camera).
//   kRtNormalFlip              the ray-tracing passes' normal (fallback: the view direction);
//   kRtNormalFlip | Zero       the point trace's 2-pixel ranking normal (no normal: none to average in);
//   0                          the denoisers' plane normal (they use only |distance to the plane|; fallback a_view, not re-oriented).
//   kRtNormalForward | Flip | Zero  AONormalPrepCS's ring samples (47k: forward differences; 0 = no surface there).
// Users: the D3D12 traces' new-rules variants and their diagnostic twins (RayOriginTable.hlsli RO_NEW_PATH): TraceShadowsCS, TracePointLightsCS
// (the pixel normal, FitNormal, the 2-pixel ranking normal), TraceAOCS, TraceHairCS, TraceReflectCS. Their old-rule production variants keep the
// former literal lines under #if !RO_NEW_PATH (spec-r1-r2 A13: any rewrite moves their DXIL), to be deleted with the old arm. Not included by Lighting.
static const uint kRtNormalUnit = 0u;  // unit, a_view where none, not re-oriented (the denoisers' plane normal)
static const uint kRtNormalFlip = 1u;
static const uint kRtNormalZero = 2u;
static const uint kRtNormalForward = 4u;  // the forward differences (right and down neighbours) instead of the smaller depth step: AONormalPrepCS's ring samples

/// P (at device depth a_d0) from its left / right / up / down neighbours' depths and positions.
float3 RtDepthNormal(float3 P, float a_d0, float a_dl, float a_dr, float a_du, float a_dd, float3 a_PL, float3 a_PR, float3 a_PU, float3 a_PD,
	float3 a_view, uint a_policy)
{
	const float3 dx = ((a_policy & kRtNormalForward) == 0u && abs(a_dl - a_d0) < abs(a_dr - a_d0)) ? P - a_PL : a_PR - P;
	const float3 dy = ((a_policy & kRtNormalForward) == 0u && abs(a_du - a_d0) < abs(a_dd - a_d0)) ? P - a_PU : a_PD - P;
	float3 n = cross(dy, dx);
	const float len = length(n);
	n = len > 1e-12 ? n / len : ((a_policy & kRtNormalZero) != 0u ? float3(0.0, 0.0, 0.0) : a_view);
	if ((a_policy & kRtNormalFlip) != 0u && dot(n, a_view) < 0.0)
		n = -n;
	return n;
}

// The octahedral decoders are Common/OctNormal.hlsli.

#endif  // COMMON_SURFACE_NORMAL_HLSLI
