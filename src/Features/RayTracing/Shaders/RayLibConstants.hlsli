#ifndef RAY_LIB_CONSTANTS_HLSLI
#define RAY_LIB_CONSTANTS_HLSLI
// (A2 r9) The constants every ray-tracing kernel shares, one definition each (included where each kernel's former copy stood).

/// The assumed world size of one texture repeat (the cut-out mip estimate only; RayLibAlpha.hlsli, Visibility.hlsli VisTexcoordAt).
static const float kAlphaTextureWorld = 128.0;
/// InverseSquareLighting SCALED_UNITS_SQ (the point and fog light ranking).
static const float kScaledUnitsSq = 0.8 * 70.0 * 70.0;

#endif  // RAY_LIB_CONSTANTS_HLSLI
