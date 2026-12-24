#ifndef COMMON_REMAINDER_SAMPLE_HLSLI
#define COMMON_REMAINDER_SAMPLE_HLSLI
// The shared shadow estimate of the lights without a slot of their own ("remainder", the ratio estimator: Heitz, Hill & McGuire, I3D 2018), RGBA8: how
// its texels are written and read, one definition for the trace (TracePointLightsCS), the denoiser (PointRemainderCS) and every reader of the result.
//
//   the trace's sample (PLRem)           x the picked light's visibility here, y 1 = a sample here,
//                                        z the weight of the pixel's whole group, the sum its pick was drawn from (RemEncodeWeight),
//                                        w how wide the shadow's edge is here (RemEncodeRadius; 1 = not blocked).
//   the denoised ratio (t44, history)    x the group's visibility, y a byte: 16 x (a sample here) + the history length (0 - 15), z / w the denoiser's own.
//
// Outside the denoiser only x and y of the denoised ratio are read, and only through RemRatio.

// z: log2 of the weight over 2^-24 .. 2^24 (a smaller weight is a sample all the same: y says whether there is one).
static const float kRemWeightLog2Bias = 24.0;
static const float kRemWeightLog2Range = 48.0;
float RemEncodeWeight(float a_sum)
{
	return saturate((log2(max(a_sum, 1e-30)) + kRemWeightLog2Bias) * (1.0 / kRemWeightLog2Range));
}
/// The ratio of two groups' weights, from their encoded values.
float RemWeightRatioOf(float a_zq, float a_zp)
{
	return exp2((a_zq - a_zp) * kRemWeightLog2Range);
}

// w: the radius of the shadow's edge in world units, whatever kind of light threw it: log2 over 2^-6 .. 2^7 units in the bytes 0 - 254 (3.6 % a step),
// 255 = not blocked. A lamp of radius E blocked at the share q of its distance: E q / (1 - q); a beam of half angle a blocked t units away: t tan a.
static const float kRemRadiusLog2Min = -6.0;
static const float kRemRadiusLog2Range = 13.0;
float RemEncodeRadius(float a_radius)
{
	return round(saturate((log2(max(a_radius, 1e-6)) - kRemRadiusLog2Min) * (1.0 / kRemRadiusLog2Range)) * 254.0) * (1.0 / 255.0);
}
float RemDecodeRadius(float a_w)
{
	return exp2(a_w * (255.0 / 254.0) * kRemRadiusLog2Range + kRemRadiusLog2Min);
}

/// The group's visibility from the x and y of a texel of the denoised ratio; false (and 1): no sample here.
bool RemRatio(float2 a_xy, out float o_visibility)
{
	const bool sampled = a_xy.y > (15.5 / 255.0);
	o_visibility = sampled ? a_xy.x : 1.0;
	return sampled;
}

#endif  // COMMON_REMAINDER_SAMPLE_HLSLI
