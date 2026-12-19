#ifndef HISTORY_REPROJECT_HLSLI
#define HISTORY_REPROJECT_HLSLI

// (C5a) One home for the "same surface" tests of the temporal passes: the camera reprojection (this frame's camera-relative point into
// last frame's clip space / UV) and, per signal, the form of the test that decides whether a history tap shows the same surface.
// This commit is a pure move: every helper keeps its site's own arithmetic, operand order and types, so the compiled shaders are
// byte-identical to before. The forms stay different on purpose (each row is what its site did); C5b replaces them with one
// plane-distance rule with per-signal parameter rows.
// fxc and dxc compatible: no templates, no SharedData; the callers pass their own cbuffer values.

// ---------------------------------------------------------------------------------------------------------------------------------
// Camera reprojection. P: this frame's point relative to this frame's camera; cameraDelta: this camera minus last frame's (world
// units); prevViewProj: last frame's view-projection, relative to its own camera.
// Used by: CombineCS (ClampedHistoryWith), PointDenoiseV2FastCS (main), PointRemainderCS (pass 1), RTAOTemporalCS (clip.w only),
// ReflectReprojectCS.

// Last frame's clip position of P.
float4 HR_Reproject(float3 P, float3 cameraDelta, row_major float4x4 prevViewProj)
{
	return mul(prevViewProj, float4(P + cameraDelta, 1.0));
}

// Last frame's clip position is in front of its camera (the UV below is meaningful).
bool HR_ClipValid(float4 prevClip)
{
	return prevClip.w > 1e-4;
}

// Last frame's UV (0..1, y down) of a clip position (check HR_ClipValid first).
float2 HR_ClipToUv(float4 prevClip)
{
	return float2(prevClip.x / prevClip.w * 0.5 + 0.5, 0.5 - prevClip.y / prevClip.w * 0.5);
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Row kRadial: the distance from last frame's camera must match the stored one within 2 % + 8 units; the denoisers that also run a
// plane test use 1 % + 2 units for it.
// Used by: CombineCS (sun Penumbra history: HistoryTaps, ClampedHistoryWith), PointDenoiseV2FastCS (HistoryTaps, HistoryTapsMatch,
// main: planeTolerance and the camera reprojection), PointRemainderCS (pass 1: planeTolerance and the history taps).
static const float kHRRadialRel = 0.02;
static const float kHRRadialAbs = 8.0;
static const float kHRRadialPlaneRel = 0.01;
static const float kHRRadialPlaneAbs = 2.0;

// The distance P had from last frame's camera.
float HR_RadialExpected(float3 P, float3 cameraDelta)
{
	return length(P + cameraDelta);
}

float HR_RadialTolerance(float expected)
{
	return expected * kHRRadialRel + kHRRadialAbs;
}

// A history tap's stored distance (histDist) shows the same surface.
bool HR_RadialAccept(float histDist, float expected, float tolerance)
{
	return abs(histDist - expected) <= tolerance;
}

// The plane test's tolerance at distance dist (PointDenoiseV2FastCS px.planeTolerance, PointRemainderCS planeTolerance).
float HR_RadialPlaneTolerance(float dist)
{
	return dist * kHRRadialPlaneRel + kHRRadialPlaneAbs;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Row kRtaoSlope: last frame's linear depth (clip.w) must match within 2 % + 2 x slope + 6 units (a smooth ramp out to twice that),
// times a normal agreement ramp 0.6 .. 0.85.
// Used by: RTAOTemporalCS (main: the 2x2 history taps).
static const float kHRRtaoRel = 0.02;      // relative, plus the slope and kHRRtaoAbs
static const float kHRRtaoSlope = 2.0;
static const float kHRRtaoAbs = 6.0;       // a moving surface moves a few units a frame along the view (a running character)
static const float kHRRtaoNormalLo = 0.6;
static const float kHRRtaoNormalHi = 0.85;

float HR_RtaoSlopeTolerance(float zExpected, float slope)
{
	return kHRRtaoRel * zExpected + kHRRtaoSlope * slope + kHRRtaoAbs;
}

// How well a history tap (zPrev, nPrev) agrees with this surface (zExpected, n): 0 .. 1.
float HR_RtaoSlopeAgree(float tol, float zPrev, float zExpected, float3 nPrev, float3 n)
{
	return (1.0 - smoothstep(tol, 2.0 * tol, abs(zPrev - zExpected))) * smoothstep(kHRRtaoNormalLo, kHRRtaoNormalHi, dot(nPrev, n));
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Row kReflect4u2p: last frame's surface point at the reprojected pixel must lie within 4 units + 2 % of the distance of P from last
// frame's camera.
// Used by: ReflectReprojectCS (Reflections One Frame Late).
static const float kHRReflectAbs = 4.0;
static const float kHRReflectRel = 0.02;

// prevP: P relative to last frame's camera (P + cameraDelta).
float HR_Reflect4u2pTolerance(float3 prevP)
{
	return kHRReflectAbs + kHRReflectRel * length(prevP);
}

// Q: last frame's surface point at the reprojected pixel (relative to last frame's camera).
bool HR_Reflect4u2pAccept(float3 Q, float3 prevP, float tolerance)
{
	return length(Q - prevP) < tolerance;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Row kSsrt5p4u: the stored view depth must match within 5 % + 4 units and the stored world normal within dot > 0.9.
// Used by: ssrt_rt_smooth.hlsl (RTSmoothHistory). Two functions (not one) so the site's && chain keeps its order.
static const float kHRSsrtRel = 0.05;
static const float kHRSsrtAbs = 4.0;
static const float kHRSsrtNormalMin = 0.9;

// historyZ: the stored view depth (half float); viewZ: this frame's (the comparison clamps it to the half range as stored).
bool HR_Ssrt5p4uDepthAccept(float historyZ, float viewZ)
{
	return abs(historyZ - min(viewZ, 65000.0)) <= kHRSsrtRel * viewZ + kHRSsrtAbs;
}

bool HR_Ssrt5p4uNormalAccept(float3 historyNormal, float3 normal)
{
	return dot(historyNormal, normal) > kHRSsrtNormalMin;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Row kSsgi10p: last frame's surface point must lie within a share of this pixel's depth (the setting DepthDisocclusion, 10 % by
// default); the normal test stays off as before.
// Used by: ScreenSpaceGI radianceDisocc.cs.hlsl (readHistory).
float HR_Ssgi10pTolerance(float currDepth, float depthDisocclusion)
{
	return currDepth * depthDisocclusion;
}

// deltaPos: this frame's point minus last frame's (world units).
bool HR_Ssgi10pAccept(float3 deltaPos, float threshold)
{
	return dot(deltaPos, deltaPos) < threshold * threshold;
}

#endif  // HISTORY_REPROJECT_HLSLI
