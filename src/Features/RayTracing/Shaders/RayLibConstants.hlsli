#ifndef RAY_LIB_CONSTANTS_HLSLI
#define RAY_LIB_CONSTANTS_HLSLI
// (A2 r9) The constants every ray-tracing kernel shares, one definition each (each kernel includes this where its first former copy stood).

// Instance masks (Backend: kSceneMask, the characters, kNpcMask) and the moved-instance key bit.
static const uint kSceneMask = 0x01u;
static const uint kCharacterMasks = 0x06u;
static const uint kNpcMask = 0x04u;  // (46d) the other actors only (SceneTable.h Mask::kNpc): rays of the player's own lights
static const uint kMovingKey = 0x800000u;  // (47n) Backend kMovingInstanceKey: a scene instance that moved since last frame
// A beam-like source's ray flags (the fixture's front faces culled).
static const uint kBeamCull = RAY_FLAG_CULL_FRONT_FACING_TRIANGLES;
// The point-light source record's Info.x flags (RayTracingPointLights::kSource*), shared by the point and fog traces.
static const uint kSourceISL = 1u;
static const uint kSourceSpot = 8u;
static const uint kSourceBeam = 16u;
static const uint kSourceNoPlayer = 32u;
static const uint kSourceAim = 64u;
static const uint kSourceRoomBox = 256u;
// The cut-out texture table (Backend::kAlphaTextureSlots) and its fallback bit.
static const uint kAlphaTextureSlots = 4096u;
static const uint kAlphaFallbackBit = 0x80000000u;
/// The assumed world size of one texture repeat (the cut-out mip estimate only; RayLibAlpha.hlsli, Visibility.hlsli VisTexcoordAt).
static const float kAlphaTextureWorld = 128.0;
/// InverseSquareLighting SCALED_UNITS_SQ (the point and fog light ranking, the reflection lamps).
static const float kScaledUnitsSq = 0.8 * 70.0 * 70.0;

#endif  // RAY_LIB_CONSTANTS_HLSLI
