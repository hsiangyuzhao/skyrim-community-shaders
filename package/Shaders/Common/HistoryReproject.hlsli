#ifndef HISTORY_REPROJECT_HLSLI
#define HISTORY_REPROJECT_HLSLI

// (stage C) The ONE "is this the same surface" test of the engine (user contract "阶段 C 历史统一", 2026-12-19), and the camera
// reprojection the temporal passes share. Every history acceptance, every same-surface tolerance and every neighbour weight built from a
// depth / plane separation or from two normals calls the one core function HR_Weight below; a signal may only choose its parameter row (the
// table below). Every other HR_* function is a thin wrapper over HR_Weight and adds no formula of its own.
//
// The formula (one core, for every row):
//   tolerance  T = rel * z + slope * s + abs           z = the receiver's distance / depth, s = its depth slope (units per pixel)
//   weight     W = D(|d|) * N(n . n')                   d = the caller's separation of the two samples
//     D by the row's shape:         kHRStep   |d| <= lo T  (1 or 0)
//                                   kHRRamp   1 - smoothstep(lo T, hi T, |d|)
//                                   kHRExp    exp(-|d| / (lo T))
//                                   kHRGauss  exp(-(|d| / (lo T))^2)
//                                   kHRLinear 1 - saturate((|d| - lo T) / ((hi - lo) T))
//                                   kHRQuad   1 - saturate((|d| - lo T) / ((hi - lo) T))^2
//                                   kHRInverse lo T / (lo T + |d|)  (inverse distance; normalised by the caller)
//                                   kHRNotNearer  d >= -lo T  (1 or 0; one-sided on the SIGNED d: the other sample is not nearer by more than lo T)
//     N by the row's normal shape:  kHRNone    1
//                                   kHRNStep   n.n' > nLo  (1 or 0)
//                                   kHRNStepGE n.n' >= nLo (1 or 0)
//                                   kHRNRamp   smoothstep(nLo, nHi, n.n')
//                                   kHRNPow    pow(max(n.n', 0), nPow)
//                                   kHRNHalfPow pow(saturate(n.n' * 0.5 + 0.5), nPow)  (half-Lambert agreement)
//   accept = W > 0; reject = not accept (the hard rows' decisions are the same function).
// Precedents: SVGF (Schied et al. 2017) depth + normal edge-stopping; NRD's disocclusion threshold relative to view depth; Unreal TAA /
// TSR's history rejection by depth. One formula with per-signal parameter rows instead of a copy per pass.
//
// fxc and dxc compatible: no templates, no SharedData; callers pass their own cbuffer values.

// The row's depth shape and normal shape (the explicit field shape (x, y) of HR_Row).
#define kHRStep 0.0
#define kHRRamp 1.0
#define kHRExp 2.0
#define kHRGauss 3.0
#define kHRLinear 4.0
#define kHRQuad 5.0
#define kHRInverse 6.0
#define kHRNotNearer 7.0
#define kHRNone 0.0
#define kHRNStep 1.0
#define kHRNStepGE 2.0
#define kHRNRamp 3.0
#define kHRNPow 4.0
#define kHRNHalfPow 5.0

struct HR_Row
{
	float rel;     // tolerance per unit of distance / depth
	float abs;     // tolerance in game units
	float slope;   // tolerance per unit of the depth slope
	float lo;      // the step / ramp start / falloff scale, in units of T ...
	float hi;      // ... and the ramp end (kHRRamp)
	float nLo;     // the normal step / ramp start ...
	float nHi;     // ... and the ramp end (kHRNRamp)
	float2 shape;  // x: the depth shape (kHRStep / kHRRamp / kHRExp / kHRGauss); y: the normal shape (kHRNone / kHRNStep / kHRNStepGE / kHRNRamp / kHRNPow)
	float nPow;    // the normal power (kHRNPow)
	// (Layout: the seven tolerance / ramp floats first, the shapes as one float2, then the power. fxc compiles every including shader to
	// the same code with this layout; three or more loose floats after the seven, or a float3, changed its code for RTSpecOccCS.)
};

// ---------------------------------------------------------------------------------------------------------------------------------
// A row from its values (rows are macros over this function rather than static const structs: fxc changes the code generation of a
// shader that merely declares static const structs).
HR_Row HR_MakeRow(float rel, float absTol, float slope, float shape, float lo, float hi, float nShape, float nLo, float nHi, float nPow)
{
	HR_Row r;
	r.rel = rel;
	r.abs = absTol;
	r.slope = slope;
	r.lo = lo;
	r.hi = hi;
	r.nLo = nLo;
	r.nHi = nHi;
	r.shape = float2(shape, nShape);
	r.nPow = nPow;
	return r;
}

// The table: every signal's row. The values are the ones each signal used before; only the formula is shared.
//                                      rel      abs  slope  shape     lo   hi   nShape      nLo    nHi   nPow
#define kHRHistoryRadial HR_MakeRow(0.02, 8.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)  // sun history4, point slots, remainder, point stable selection: distance from last frame's camera
#define kHRPlane HR_MakeRow(0.01, 2.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)          // RT denoisers: distance of a neighbour along this surface's plane (gate)
#define kHREdge HR_MakeRow(0.0, 0.0, 0.0, kHRExp, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)             // the filters' edge-stopping weight exp(-|d| / T), T from the signal's tolerance row
#define kHRNear HR_MakeRow(0.02, 4.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)           // receiver / neighbour match: body mark, penumbra, contact AO, late reflections, SSPLS / RT point / water records
#define kHROwnSurface HR_MakeRow(0.0005, 0.25, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)  // RT point shadows: the fragment's own depth against the depth buffer (own surface, forward)
#define kHRHairRecord HR_MakeRow(0.001, 0.5, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)  // RT point shadows: the fragment's distance against the recorded card (hair layer / record)
#define kHRHairShell HR_MakeRow(0.001, 6.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)   // ... the record's shell / neighbour search
#define kHRGather HR_MakeRow(0.02, 4.0, 0.0, kHRRamp, 0.5, 1.0, kHRNRamp, 0.8, 0.95, 0.0)       // SSRT RT gather: plane distance with a soft edge + normal
#define kHRRtao HR_MakeRow(0.02, 6.0, 2.0, kHRRamp, 1.0, 2.0, kHRNRamp, 0.6, 0.85, 0.0)         // RTAO Temporal v2 / resolve / checkerboard: last frame's linear depth + normal
#define kHRSsrt HR_MakeRow(0.05, 4.0, 0.0, kHRStep, 1.0, 1.0, kHRNStep, 0.9, 0.9, 0.0)          // SSRT RT smoothing history: stored view depth + normal
#define kHRClean HR_MakeRow(0.005, 3.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)         // point slots, moving receivers: the strict history test (50e)
#define kHRCleanPlane HR_MakeRow(0.002, 1.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)    // ... and their plane test
#define kHRMatch HR_MakeRow(1.0 / 2048.0, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)  // point slots, Match (50g): + the pixel footprint part (per pixel, HR_RowWith)
#define kHRBodyHistory HR_MakeRow(0.005, 1.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)   // body mark (53af): last frame's view depth at the reprojected tap
#define kHRBodyPlane HR_MakeRow(0.003, 0.5, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)     // body mark (53v): the tight test on the pixel's own tangent plane
#define kHRBodyNotNearer HR_MakeRow(0.005, 1.0, 0.0, kHRNotNearer, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)  // body mark (53af): nothing stood nearer last frame than this tap by more than T (one-sided)
#define kHRSsgi HR_MakeRow(0.1, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)            // SSGI history: rel = the setting Movement Disocclusion (HR_RowWith)
#define kHRSsrtPlane HR_MakeRow(0.0, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)       // SSRT SVGF history: plane distance per texel of footprint (slope = SSRTBuildHistoryPlane's tolerance)
#define kHRSpecOcc HR_MakeRow(0.02, 0.5, 0.0, kHRExp, 1.0, 1.0, kHRNPow, 0.0, 0.0, 8.0)         // RT specular occlusion blur: depth scale of the bilateral weight
#define kHRRtFill HR_MakeRow(0.03, 4.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)         // RT sun trace: group fill (weights by kHREdge) and the traced-surface mask dilation
#define kHRSsrtConf HR_MakeRow(0.1, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)        // SSRT confidence filter: neighbour depth (relative)
#define kHRSsrtConfHistory HR_MakeRow(0.05, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)  // SSRT confidence history: stored depth vs expected
#define kHRAoNormalA HR_MakeRow(0.0, 1.5, 4.0, kHRRamp, 1.0, 3.0, kHRNRamp, 0.1, 0.4, 0.0)      // RTAO smooth normals history, camera candidate: 1.5 + 4 x slant, ramp T .. 3T, normal 0.1 .. 0.4
#define kHRAoNormalB HR_MakeRow(0.0, 6.0, 8.0, kHRRamp, 1.0, 3.0, kHRNRamp, 0.1, 0.4, 0.0)      // ... motion-vector candidate: 6 + 8 x slant
#define kHRLampNormalA HR_MakeRow(0.0, 1.5, 4.0, kHRStep, 2.0, 2.0, kHRNone, 0.0, 0.0, 0.0)     // the lamps' shading normal (AONormalPrepCS RT_LAMP_NORMAL), camera candidate: kHRAoNormalA's distance, no normal test (the normal is the answer)
#define kHRLampNormalB HR_MakeRow(0.0, 6.0, 8.0, kHRStep, 2.0, 2.0, kHRNone, 0.0, 0.0, 0.0)     // ... motion-vector candidate
#define kHRSssEdge HR_MakeRow(0.03, 0.0, 0.0, kHRRamp, 0.0, 1.0, kHRNone, 0.0, 0.0, 0.0)        // screen-space shadow edge smoothing: neighbour depth, ramp 0 .. T
#define kHRSsrtConfNormal HR_MakeRow(0.02, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNStep, 0.707, 0.707, 0.0)  // SSRT confidence filter passes: relative depth (rel = the pass's tolerance) + normal gate
#define kHRSsrtConfPlane HR_MakeRow(0.02, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNStep, 0.707, 0.707, 0.0)   // SSRT confidence blur: 1/z against the centre plane's prediction + 45 degree normal gate
#define kHRSsrtFilter HR_MakeRow(0.05, 0.0, 0.0, kHRExp, 1.0, 1.0, kHRNPow, 0.0, 0.0, 1.0)      // SSRT SVGF a-trous / variance / pre-blur: rel = phiD x SSRT_DEPTH_WEIGHT_SCALE, nPow = phiN (run time)
#define kHRSsrtSparse HR_MakeRow(0.05, 0.0, 0.0, kHRExp, 1.0, 1.0, kHRNPow, 0.0, 0.0, 32.0)     // SSRT sparse resolve: rel = SSRT_SPARSE_DEPTH_SCALE, nPow = SSRT_SPARSE_NORMAL_PHI
#define kHRSsrtNormal HR_MakeRow(0.0, 1.0, 0.0, kHRStep, 1.0, 1.0, kHRNStepGE, 0.866, 0.866, 0.0)  // SSRT SVGF history: the 30 degree normal gate
#define kHRNrGuide HR_MakeRow(0.1, 0.0, 0.0, kHRGauss, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)        // Neural Rendering Finalize: Gaussian in relative depth, rel = DepthSigma (run time)
#define kHRAoRing HR_MakeRow(1.0, 0.0, 2.0, kHRRamp, 0.5, 1.0, kHRNRamp, 0.5, 0.8, 0.0)         // RTAO smooth normals ring: plane distance vs reach (distance + 2 footprints), 0.5..1 T, normal 0.5..0.8
#define kHRReflectStale HR_MakeRow(0.0, 1.0, 0.0, kHRStep, 1.0, 1.0, kHRNStepGE, 0.1, 0.1, 0.0)  // RT reflections: last frame's smooth normal against the facet
#define kHRAoKeep HR_MakeRow(0.0, 1.0, 0.0, kHRStep, 1.0, 1.0, kHRNRamp, 0.1, 0.3, 0.0)         // RTAO: the smooth normal (AONormalPrep, from last frame) kept against the facet, 0.1 .. 0.3
#define kHRNormal60 HR_MakeRow(0.0, 1.0, 0.0, kHRStep, 1.0, 1.0, kHRNStep, 0.5, 0.5, 0.0)       // RT point trace: a wider normal fit joins the pixel's (60 degrees)
#define kHRVlBlur HR_MakeRow(1.0, 0.0, 0.0, kHRRamp, 0.0, 1.0, kHRNone, 0.0, 0.0, 0.0)          // volumetric lighting blur: relative depth, ramp DepthRejectStart .. End (run time)
#define kHRVlHistory HR_MakeRow(0.0, 0.01, 0.0, kHRRamp, 0.0, 1.0, kHRNone, 0.0, 0.0, 0.0)      // volumetric lighting apply: last frame's depth, ramp 0 .. 0.01 (depth units)
#define kHRSssNeighbour HR_MakeRow(0.0, 1.0, 0.0, kHRQuad, 0.0, 1.0, kHRNone, 0.0, 0.0, 0.0)    // subsurface scattering taps (Separable SSS v2): the depth step, 1 - saturate(|d| / T)^2, T = 1 / (profile.y x distance to the projection window)
#define kHRSnowSss HR_MakeRow(0.0, 1.0, 0.0, kHRLinear, 0.0, 1.0, kHRNone, 0.0, 0.0, 0.0)       // snow subsurface scattering taps (ISSnowSSS): 1 - saturate(|d| / T), T = 1 / (0.1 x g_SSSParameters.y)
#define kHRSssBurleyNormal HR_MakeRow(0.0, 1.0, 0.0, kHRStep, 1.0, 1.0, kHRNHalfPow, 0.0, 0.0, 0.5)  // Separable SSS v2 Burley taps: normal agreement sqrt(half-Lambert) (d = 0, T = 1)
#define kHRSsgiBlur HR_MakeRow(0.0, 1.0, 0.0, kHRRamp, 0.0, 1.0, kHRNRamp, 0.0, 1.0, 0.0)       // SSGI blur: plane distance (T = 1 / DistanceNormalisation), normal ramp cos(halfAngle) .. 1 (run time)
#define kHRSsgiUpsample HR_MakeRow(0.0, 0.00001, 0.0, kHRInverse, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)  // SSGI upsample at depth edges: inverse depth distance (Sloan, proxy PG), T = 1e-5
#define kHRRelDepth HR_MakeRow(0.02, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)       // RTAO filters, NR Stabilise: relative linear depth of a neighbour / history (rel = the pass's tolerance)
#define kHRRtaoPlane HR_MakeRow(0.02, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNone, 0.0, 0.0, 0.0)      // RTAO filters / resolve: 1/z against the centre's plane prediction
#define kHRRtaoPlaneNormal HR_MakeRow(0.02, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNStep, 0.707, 0.707, 0.0)  // ... with the 45 degree normal gate (resolve's SameSurface)
#define kHRNormal45 HR_MakeRow(0.0, 0.0, 0.0, kHRStep, 1.0, 1.0, kHRNStep, 0.707, 0.707, 0.0)   // RTAO filters: the 45 degree normal gate alone (d = 0, T = 0)
#define kHRFixBlur HR_MakeRow(0.0, 1.0, 1.5, kHRStep, 1.0, 1.0, kHRNStep, 0.82, 0.82, 0.0)      // RTAO Temporal v2 fix blur: rel = kFixDepthTol (HR_RowWith), slope x reach

// A row with a run-time relative / absolute part (a user setting, a per-pixel footprint, a filter scale).
HR_Row HR_RowWith(HR_Row r, float rel, float absTol)
{
	HR_Row o = r;
	o.rel = rel;
	o.abs = absTol;
	return o;
}

// A row with a run-time slope part (a tolerance per texel of footprint).
HR_Row HR_RowWithSlope(HR_Row r, float slopeTol)
{
	HR_Row o = r;
	o.slope = slopeTol;
	return o;
}

// A row with a run-time ramp (lo, hi in units of T) or normal ramp (nLo, nHi).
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
	o.nPow = nPow;
	return o;
}

// The tolerance T of the formula.
float HR_Tolerance(float z, float s, HR_Row r)
{
	return z * r.rel + s * r.slope + r.abs;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// THE core: the weight W of a separation d against a tolerance T and two normals n, nOther (see the formula at the top).
float HR_Weight(float d, float T, float3 n, float3 nOther, HR_Row r)
{
	const float a = abs(d);
	float w;
	// (Constant rows fold this to the one shape the row names; the two fast forms below are the general product for those shapes.)
	[flatten] if (r.shape.x == kHRStep && (r.shape.y == kHRNone || r.shape.y == kHRNStep || r.shape.y == kHRNStepGE))
		w = (a <= r.lo * T && (r.shape.y == kHRNone || (r.shape.y == kHRNStep ? dot(n, nOther) > r.nLo : dot(n, nOther) >= r.nLo))) ? 1.0 : 0.0;
	else if (r.shape.x == kHRExp && r.shape.y == kHRNone)
		w = exp(-a / (r.lo * T));
	else {
		float depthTerm;
		[flatten] if (r.shape.x == kHRStep)
			depthTerm = a <= r.lo * T ? 1.0 : 0.0;
		else if (r.shape.x == kHRRamp)
			depthTerm = 1.0 - smoothstep(r.lo * T, (r.hi + (r.hi > r.lo ? 0.0 : 1.0)) * T, a);  // (+0 on a live row; a dead branch of another shape stays free of 0 / 0)
		else if (r.shape.x == kHRExp)
			depthTerm = exp(-a / (r.lo * T));
		else if (r.shape.x == kHRLinear)
			depthTerm = 1.0 - saturate((a - r.lo * T) / ((r.hi - r.lo + (r.hi > r.lo ? 0.0 : 1.0)) * T));
		else if (r.shape.x == kHRQuad)
			depthTerm = 1.0 - saturate((a - r.lo * T) / ((r.hi - r.lo + (r.hi > r.lo ? 0.0 : 1.0)) * T)) * saturate((a - r.lo * T) / ((r.hi - r.lo + (r.hi > r.lo ? 0.0 : 1.0)) * T));
		else if (r.shape.x == kHRInverse)
			depthTerm = (r.lo * T) / (r.lo * T + a);
		else if (r.shape.x == kHRNotNearer)
			depthTerm = d >= -(r.lo * T) ? 1.0 : 0.0;
		else
			depthTerm = exp(-(a / (r.lo * T)) * (a / (r.lo * T)));
		float normalTerm;
		[flatten] if (r.shape.y == kHRNone)
			normalTerm = 1.0;
		else if (r.shape.y == kHRNStep)
			normalTerm = dot(n, nOther) > r.nLo ? 1.0 : 0.0;
		else if (r.shape.y == kHRNStepGE)
			normalTerm = dot(n, nOther) >= r.nLo ? 1.0 : 0.0;
		else if (r.shape.y == kHRNRamp)
			normalTerm = smoothstep(r.nLo, r.nHi + (r.nHi > r.nLo ? 0.0 : 1.0), dot(n, nOther));  // (+0 on a live row)
		else if (r.shape.y == kHRNHalfPow)
			normalTerm = pow(saturate(dot(n, nOther) * 0.5 + 0.5), r.nPow);
		else
			normalTerm = pow(max(dot(n, nOther), 0.0), r.nPow);
		w = depthTerm * normalTerm;
	}
	return w;
}

// ---------------------------------------------------------------------------------------------------------------------------------
// Thin wrappers (no formula of their own).

// Without normals (rows whose normal shape is kHRNone, or a caller with no normals).
float HR_Weight(float d, float T, HR_Row r)
{
	return HR_Weight(d, T, float3(0.0, 0.0, 1.0), float3(0.0, 0.0, 1.0), r);
}

// The agreement of a history / neighbour (the weight under its historical name).
float HR_Agree(float d, float T, float3 n, float3 nOther, HR_Row r)
{
	return HR_Weight(d, T, n, nOther, r);
}

float HR_Agree(float d, float T, HR_Row r)
{
	return HR_Weight(d, T, r);
}

// The weight for a caller that has already divided its separation by T (a relative depth difference): T = 1.
float HR_AgreeRelative(float aOverT, HR_Row r)
{
	return HR_Weight(aOverT, 1.0, r);
}

// The decision: the samples show the same surface (W > 0).
bool HR_Accept(float d, float T, float3 n, float3 nOther, HR_Row r)
{
	return HR_Weight(d, T, n, nOther, r) != 0.0;
}

bool HR_Accept(float d, float T, HR_Row r)
{
	return HR_Weight(d, T, r) != 0.0;
}

// ... behind a caller's precondition.
bool HR_Accept(bool precondition, float d, float T, float3 n, float3 nOther, HR_Row r)
{
	return precondition && HR_Accept(d, T, n, nOther, r);
}

bool HR_Accept(bool precondition, float d, float T, HR_Row r)
{
	return precondition && HR_Accept(d, T, r);
}

// ... with the tolerance taken at the receiver's distance z.
bool HR_AcceptAt(float d, float z, float s, HR_Row r)
{
	return HR_Accept(d, HR_Tolerance(z, s, r), r);
}

// The rejection (not the same surface), for callers that branch on it.
bool HR_Reject(float d, float T, HR_Row r)
{
	return !HR_Accept(d, T, r);
}

bool HR_Reject(float d, float T, float3 n, float3 nOther, HR_Row r)
{
	return !HR_Accept(d, T, n, nOther, r);
}

// The separation at which the kHREdge weight falls to 0.05 (ln 20), in units of T: the filters' hard gate equivalent to their weight cut.
#define kHREdgeGate 2.9957323

// The filters' edge-stopping weight (kHREdge: exp(-|d| / T)).
float HR_EdgeWeight(float d, float T)
{
	return HR_Weight(d, T, kHREdge);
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
