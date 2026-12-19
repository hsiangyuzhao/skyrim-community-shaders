#ifndef HISTORY_REPROJECT_HLSLI
#define HISTORY_REPROJECT_HLSLI

// (stage C, C5) The ONE "is this the same surface" test of the engine (user contract "阶段 C 历史统一", 2026-12-19), and the camera
// reprojection the temporal passes share. Every history acceptance and every same-surface tolerance of the compute denoisers calls it:
// CombineCS, PointDenoiseV2CS / V2FastCS / V2StabCS / V2FixCS, PointRemainderCS, PrepareCS, RTAOTemporalCS, RTAOResolveCS, RTSpecOccCS,
// ReflectReprojectCS, DenoiseSpatialCS / SoftSunShadowsCS (PenumbraSpatialBody / PenumbraFilter), SSGI radianceDisocc and contactAo,
// SSRT ssrt_rt_smooth and ssrt_raymarch. A signal may only choose its parameter row (the table below); nobody writes a formula of its own.
//
// The formula (one, for every row):
//   tolerance  T = rel * z + slope * s + abs           z = the receiver's distance / depth, s = its depth slope (units per pixel)
//   agreement  A = D(|d|) * N(n)                        d = the caller's separation of the two samples (a depth / distance
//                                                         difference, a distance along the normal or between the two points)
//     D = 1 - smoothstep(lo * T, hi * T, |d|)           (lo == hi: the hard test |d| <= lo * T)
//     N = smoothstep(nLo, nHi, dot(n, nOther))          (nLo == nHi: the hard test dot > nLo; nLo < -1: no normal test)
//   Filters that weight neighbours by the same test use the same T: exp(-|d| / T) (HR_EdgeWeight).
// Precedents: SVGF (Schied et al. 2017) depth + normal agreement; NRD's disocclusion threshold relative to view depth; Unreal TAA /
// TSR's history rejection by depth. One formula with per-signal parameter rows (NRD's per-denoiser settings) instead of a copy per pass.
//
// fxc and dxc compatible: no templates, no SharedData; callers pass their own cbuffer values.

struct HR_Row
{
	float rel;    // tolerance per unit of distance / depth
	float abs;    // tolerance in game units
	float slope;  // tolerance per unit of the depth slope
	float lo;     // the acceptance ramp starts at lo * T ...
	float hi;     // ... and ends at hi * T (lo == hi: a hard test)
	float nLo;    // normal agreement ramp (nLo < -1: none; nLo == nHi: dot > nLo)
	float nHi;
};

// ---------------------------------------------------------------------------------------------------------------------------------
// A row from its seven values (rows are macros over this function rather than static const structs: fxc changes the code generation of
// a shader that merely declares static const structs, so the table would not be a pure move).
HR_Row HR_MakeRow(float rel, float absTol, float slope, float lo, float hi, float nLo, float nHi)
{
	HR_Row r;
	r.rel = rel;
	r.abs = absTol;
	r.slope = slope;
	r.lo = lo;
	r.hi = hi;
	r.nLo = nLo;
	r.nHi = nHi;
	return r;
}

// A row of the soft weight (filters that weight their neighbours instead of accepting them): the tolerance part, the falloff exponent and
// the normal power. On such a row lo = hi = the falloff exponent and nLo = nHi = the normal power (the soft weight has no acceptance ramp;
// the struct keeps its seven fields: a larger struct changes fxc's code for every shader that includes this file).
HR_Row HR_MakeWeightRow(float rel, float absTol, float slope, float fall, float nPow)
{
	return HR_MakeRow(rel, absTol, slope, fall, fall, nPow, nPow);
}

// The table: every signal's row. The values are the ones each signal used before; only the formula is shared.
#define kHRHistoryRadial HR_MakeRow(0.02, 8.0, 0.0, 1.0, 1.0, -2.0, -2.0)   // sun history4, point slots, remainder: distance from last frame's camera
#define kHRPlane HR_MakeRow(0.01, 2.0, 0.0, 1.0, 1.0, -2.0, -2.0)           // RT denoisers: distance of a neighbour along this surface's plane
#define kHRNear HR_MakeRow(0.02, 4.0, 0.0, 1.0, 1.0, -2.0, -2.0)            // receiver / neighbour match: body mark, penumbra, contact AO, late reflections
#define kHRGather HR_MakeRow(0.02, 4.0, 0.0, 0.5, 1.0, 0.8, 0.95)           // SSRT RT gather: plane distance with a soft edge + normal
#define kHRRtao HR_MakeRow(0.02, 6.0, 2.0, 1.0, 2.0, 0.6, 0.85)             // RTAO Temporal v2 / resolve: last frame's linear depth + normal
#define kHRSsrt HR_MakeRow(0.05, 4.0, 0.0, 1.0, 1.0, 0.9, 0.9)              // SSRT RT smoothing history: stored view depth + normal
#define kHRClean HR_MakeRow(0.005, 3.0, 0.0, 1.0, 1.0, -2.0, -2.0)         // point slots, moving receivers: the strict history test (50e)
#define kHRCleanPlane HR_MakeRow(0.002, 1.0, 0.0, 1.0, 1.0, -2.0, -2.0)     // ... and their plane test
#define kHRMatch HR_MakeRow(1.0 / 2048.0, 0.0, 0.0, 1.0, 1.0, -2.0, -2.0)   // point slots, Match (50g): + the pixel footprint part (per pixel, HR_RowWith)
#define kHRBodyHistory HR_MakeRow(0.005, 1.0, 0.0, 1.0, 1.0, -2.0, -2.0)    // body mark (53af): last frame's view depth at the reprojected tap
#define kHRBodyPlane HR_MakeRow(0.003, 0.5, 0.0, 1.0, 1.0, -2.0, -2.0)      // body mark (53v): the tight test on the pixel's own tangent plane
#define kHRSsgi HR_MakeRow(0.1, 0.0, 0.0, 1.0, 1.0, -2.0, -2.0)             // SSGI history: rel = the setting Movement Disocclusion (HR_RowWith)
#define kHRSsrtPlane HR_MakeRow(0.0, 0.0, 0.0, 1.0, 1.0, -2.0, -2.0)         // SSRT SVGF history: plane distance per texel of footprint (slope = SSRTBuildHistoryPlane's tolerance)
#define kHRSpecOcc HR_MakeRow(0.02, 0.5, 0.0, 1.0, 1.0, -2.0, -2.0)         // RT specular occlusion blur: depth scale of the bilateral weight
#define kHRRtFill HR_MakeRow(0.03, 4.0, 0.0, 1.0, 1.0, -2.0, -2.0)          // RT sun trace: group fill weights and the traced-surface mask dilation (neighbour distance)
#define kHRSsrtConf HR_MakeRow(0.1, 0.0, 0.0, 1.0, 1.0, -2.0, -2.0)        // SSRT confidence filter: neighbour depth (relative)
#define kHRSsrtConfHistory HR_MakeRow(0.05, 0.0, 0.0, 1.0, 1.0, -2.0, -2.0)  // SSRT confidence history: stored depth vs expected
#define kHRAoNormalA HR_MakeRow(0.0, 1.5, 4.0, 1.0, 3.0, 0.1, 0.4)       // RTAO smooth normals history, camera candidate: 1.5 + 4 x slant, ramp T .. 3T
#define kHRAoNormalB HR_MakeRow(0.0, 6.0, 8.0, 1.0, 3.0, 0.1, 0.4)       // ... motion-vector candidate: 6 + 8 x slant
#define kHRSssEdge HR_MakeRow(0.03, 0.0, 0.0, 0.0, 1.0, -2.0, -2.0)        // screen-space shadow edge smoothing: neighbour depth, ramp 0 .. T
#define kHRSsrtConfNormal HR_MakeRow(0.02, 0.0, 0.0, 1.0, 1.0, 0.707, 0.707)  // SSRT confidence filter passes: relative depth (rel = the pass's tolerance) + normal gate
#define kHRSsrtConfPlane HR_MakeRow(0.02, 0.0, 0.0, 1.0, 1.0, 0.707, 0.707)  // SSRT confidence blur: 1/z against the centre plane's prediction (SSRT_CONF_LO_PLANE_TOL) + 45 degree normal gate
#define kHRSsrtFilter HR_MakeWeightRow(0.05, 0.0, 0.0, 1.0, 1.0)              // SSRT SVGF a-trous / variance / pre-blur: rel = phiD x SSRT_DEPTH_WEIGHT_SCALE, nPow = phiN (run time)
#define kHRSsrtSparse HR_MakeWeightRow(0.05, 0.0, 0.0, 1.0, 32.0)             // SSRT sparse resolve: rel = SSRT_SPARSE_DEPTH_SCALE, nPow = SSRT_SPARSE_NORMAL_PHI (set by the caller)
#define kHRSsrtNormal HR_MakeRow(0.0, 1.0, 0.0, 1.0, 1.0, 0.866, 0.866)        // SSRT SVGF history: the 30 degree normal gate
#define kHRNrGuide HR_MakeWeightRow(0.1, 0.0, 0.0, 2.0, 1.0)                 // Neural Rendering Finalize: Gaussian in relative depth, rel = DepthSigma (run time)
#define kHRAoRing HR_MakeRow(1.0, 0.0, 2.0, 0.5, 1.0, 0.5, 0.8)               // RTAO smooth normals ring: plane distance vs reach (distance + 2 footprints), 0.5..1 T, normal 0.5..0.8
#define kHRReflectStale HR_MakeRow(0.0, 1.0, 0.0, 1.0, 1.0, 0.1, 0.1)         // RT reflections: last frame's smooth normal against the facet
#define kHRAoKeep HR_MakeRow(0.0, 1.0, 0.0, 1.0, 1.0, 0.1, 0.3)               // RTAO: the smooth normal (AONormalPrep, from last frame) kept against the facet, 0.1 .. 0.3
#define kHRNormal60 HR_MakeRow(0.0, 1.0, 0.0, 1.0, 1.0, 0.5, 0.5)             // RT point trace: a wider normal fit joins the pixel's (60 degrees)
#define kHRVlBlur HR_MakeRow(1.0, 0.0, 0.0, 0.0, 1.0, -2.0, -2.0)             // volumetric lighting blur: relative depth, ramp DepthRejectStart .. End (run time)
#define kHRSsgiBlur HR_MakeRow(0.0, 1.0, 0.0, 0.0, 1.0, 0.0, 1.0)             // SSGI blur: plane distance (T = 1 / DistanceNormalisation), normal ramp cos(halfAngle) .. 1 (run time)
#define kHRRelDepth HR_MakeRow(0.02, 0.0, 0.0, 1.0, 1.0, -2.0, -2.0)        // RTAO filters: relative linear depth of a neighbour (rel = the pass's tolerance, HR_RowWith)
#define kHRRtaoPlane HR_MakeRow(0.02, 0.0, 0.0, 1.0, 1.0, -2.0, -2.0)       // RTAO filters / resolve: 1/z against the centre's plane prediction
#define kHRRtaoPlaneNormal HR_MakeRow(0.02, 0.0, 0.0, 1.0, 1.0, 0.707, 0.707)  // ... with the 45 degree normal gate (resolve's SameSurface)
#define kHRNormal45 HR_MakeRow(0.0, 0.0, 0.0, 1.0, 1.0, 0.707, 0.707)       // RTAO filters: the 45 degree normal gate alone (d = 0, T = 0)
#define kHRFixBlur HR_MakeRow(0.0, 1.0, 1.5, 1.0, 1.0, 0.82, 0.82)         // RTAO Temporal v2 fix blur: rel = kFixDepthTol (HR_RowWith), slope x reach

// A row with a run-time relative / absolute part (a user setting, a per-pixel footprint, a filter scale).
HR_Row HR_RowWith(HR_Row r, float rel, float absTol)
{
	HR_Row o = r;
	o.rel = rel;
	o.abs = absTol;
	return o;
}

// A row with a run-time acceptance ramp (lo, hi in units of T) or normal ramp (nLo, nHi).
HR_Row HR_RowWithRamp(HR_Row r, float lo, float hi)
{
	HR_Row o = r;
	o.lo = lo;
	o.hi = hi;
	return o;
}

HR_Row HR_RowWithNormalRamp(HR_Row r, float nLo, float nHi)
{
	HR_Row o = r;
	o.nLo = nLo;
	o.nHi = nHi;
	return o;
}

// A row with a run-time normal power (a filter setting).
HR_Row HR_RowWithNormalPower(HR_Row r, float nPow)
{
	HR_Row o = r;
	o.nLo = nPow;
	o.nHi = nPow;
	return o;
}

// A row with a run-time slope part (a tolerance per texel of footprint).
HR_Row HR_RowWithSlope(HR_Row r, float slopeTol)
{
	HR_Row o = r;
	o.slope = slopeTol;
	return o;
}

// The tolerance T of the formula.
float HR_Tolerance(float z, float s, HR_Row r)
{
	return z * r.rel + s * r.slope + r.abs;
}

// The agreement A of the formula for a separation d against a tolerance T (the caller may widen T, e.g. by a motion allowance) and the
// two surfaces' normals n, nOther (rows without a normal test: use the overload without normals).
float HR_Agree(float d, float T, float3 n, float3 nOther, HR_Row r)
{
	const float a = abs(d);
	float depthTerm, normalTerm;
	[flatten] if (r.lo < r.hi)
		depthTerm = 1.0 - smoothstep(r.lo * T, r.hi * T, a);
	else
		depthTerm = a <= r.lo * T ? 1.0 : 0.0;
	[flatten] if (r.nLo < -1.0)
		normalTerm = 1.0;
	else if (r.nLo < r.nHi)
		normalTerm = smoothstep(r.nLo, r.nHi + (r.nHi > r.nLo ? 0.0 : 1.0), dot(n, nOther));  // (+0 on a live row; keeps the dead branch of a hard row free of 0 / 0)
	else
		normalTerm = dot(n, nOther) > r.nLo ? 1.0 : 0.0;
	return depthTerm * normalTerm;
}

float HR_Agree(float d, float T, HR_Row r)
{
	return HR_Agree(d, T, float3(0.0, 0.0, 1.0), float3(0.0, 0.0, 1.0), r);
}

// The depth term of HR_Agree on a ramp row (lo < hi) for a caller that has already divided its separation by T (a relative depth
// difference): 1 - smoothstep(lo, hi, |d| / T), given |d| / T.
float HR_AgreeRelative(float aOverT, HR_Row r)
{
	return 1.0 - smoothstep(r.lo, r.hi, aOverT);
}

// The hard decision of the same formula (rows with lo == hi): the samples show the same surface.
// (declared first: the precondition form below is the hard test itself)
bool HR_Accept(bool precondition, float d, float T, float3 n, float3 nOther, HR_Row r);

bool HR_Accept(float d, float T, float3 n, float3 nOther, HR_Row r)
{
	// A hard row's agreement is 0 or 1: the same two comparisons, without going through the weight (identical result).
	bool accepted;
	[flatten] if (r.lo == r.hi)
		accepted = HR_Accept(true, d, T, n, nOther, r);
	else
		accepted = HR_Agree(d, T, n, nOther, r) > 0.0;
	return accepted;
}

bool HR_Accept(float d, float T, HR_Row r)
{
	// No normal test on this row and a hard depth test: the comparison itself (the hard limit of HR_Agree).
	if (r.lo == r.hi && r.nLo < -1.0)
		return abs(d) <= r.lo * T;
	return HR_Accept(d, T, float3(0.0, 0.0, 1.0), float3(0.0, 0.0, 1.0), r);
}

// The hard test behind a caller's precondition (precondition, then depth, then normal: the order the callers always evaluated).
bool HR_Accept(bool precondition, float d, float T, float3 n, float3 nOther, HR_Row r)
{
	return precondition && abs(d) <= r.lo * T && (r.nLo < -1.0 || dot(n, nOther) > r.nLo);
}

bool HR_Accept(bool precondition, float d, float T, HR_Row r)
{
	return HR_Accept(precondition, d, T, float3(0.0, 0.0, 1.0), float3(0.0, 0.0, 1.0), r);
}

// The hard test with the tolerance taken at the receiver's distance z (no normal test): |d| <= T(z, s). The separation is measured before the
// tolerance, the order the trace kernels always used (DXIL stays the same).
bool HR_AcceptAt(float d, float z, float s, HR_Row r)
{
	const float a = abs(d);
	return a <= r.lo * HR_Tolerance(z, s, r);
}

// The same hard test asked the other way round (the samples are NOT the same surface: |d| > T), for callers that branch on the rejection.
// Not !HR_Accept: a NaN separation is neither accepted nor rejected, as those callers always treated it.
bool HR_Reject(float d, float T, HR_Row r)
{
	return abs(d) > r.lo * T;
}

// The separation at which HR_EdgeWeight falls to 0.05 (ln 20), in units of T: the filters' hard gate equivalent to their weight cut.
#define kHREdgeGate 2.9957323

// The same test as a filter's edge-stopping weight (the neighbour's separation against the same tolerance).
float HR_EdgeWeight(float d, float T)
{
	return exp(-abs(d) / T);
}

// The soft weight of the same test with the row's falloff (fall 1: HR_EdgeWeight; 2: Gaussian in |d| / T) and, with normals, the row's
// normal power: W = exp(-(|d| / T)^fall) * pow(max(n.n', 0), nPow) (fall = r.lo, nPow = r.nLo on a weight row).
float HR_Weight(float d, float T, HR_Row r)
{
	const float x = abs(d) / T;
	return exp(-(r.lo == 2.0 ? x * x : x));  // weight row: lo = the falloff exponent
}

float HR_Weight(float d, float T, float3 n, float3 nOther, HR_Row r)
{
	return HR_Weight(d, T, r) * pow(max(dot(n, nOther), 0.0), r.nLo);  // weight row: nLo = the normal power
}

// The hard test asked as a rejection with the normal gate (|d| > lo T, or n.n' < nLo), for callers that branch on the rejection.
bool HR_Reject(float d, float T, float3 n, float3 nOther, HR_Row r)
{
	return abs(d) > r.lo * T || dot(n, nOther) < r.nLo;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Camera reprojection (not a same-surface test). P: this frame's point relative to this frame's camera; cameraDelta: this camera minus
// last frame's (world units); prevViewProj: last frame's view-projection, relative to its own camera.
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

// The distance P had from last frame's camera (the radial history rows' z).
float HR_RadialExpected(float3 P, float3 cameraDelta)
{
	return length(P + cameraDelta);
}

#endif  // HISTORY_REPROJECT_HLSLI
