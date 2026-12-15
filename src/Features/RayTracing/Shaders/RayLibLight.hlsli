#ifndef RAYLIB_LIGHT_HLSLI
#define RAYLIB_LIGHT_HLSLI
// (S3.1a, specs\spec-s31.md sections 2 - 3; tools\screfrender\s31-definitions.md S31.1) Light visibility: the receiver classes, the light rows
// and the one entry LightVisibility(rc, light, row) (RayLibLight.inl). The numbers are ReceiverClasses.h's (C++).
//
// Receiver classes (the code as it is at the S2.2a-fix HEAD; ReceiverClasses.h holds the same table as data):
//   class            estimator chain (today)                                fallback (today)                    unanswered -> (today)
//   prepass points   slot rays (Selector top-K) -> remainder ratio ->       no source / cut / remainder gate    unshadowed (non-native) /
//                    engine map (natives) -> contact shadows                                                    engine map / cone
//   prepass sun      sun rays, min with the engine mask                     engine map outside Rect / sky       engine map
//   forward / hair   hair rays -> own-depth slots -> Nearby -> remainder    engine map, contact; sun: cascades  unshadowed (non-natives)
//   skin (B5)        skin rays (hair kernel)                                no entry -> shadowed path           shadowed path
//   water            slot rays 0-3 from last frame's water depth            -                                   unshadowed
//   froxel           sun ray; top-4 light rays; one frame late              shadow map (sun, trust 0)           unshadowed (lights)
//   reflection hit   sun ray (Mat variants); strongest lamp's ray           -                                   unshadowed
// Later packages change (not acted on here): unanswered -> remainder (R6), continuous selection (R6), fog same frame (R8), top-N lamps (F2).

#define kRcPrepassPoints 0u
#define kRcPrepassSun 1u
#define kRcForward 2u
#define kRcSkin 3u
#define kRcWater 4u
#define kRcFroxel 5u
#define kRcReflectHit 6u

// Light rows (each names the S1.3 ray rows of RayLib.hlsli it uses).
#define kLvSunPrepass 1u      // kSunPrepass_Any / _Closest, kSunChar_*            TraceShadowsCS
#define kLvPointSlot 2u       // kPointSlot (+ character filters)                  TracePointLightsCS
#define kLvPointRemainder 3u  // kPointSlot                                        TracePointLightsCS
#define kLvPointWater 4u      // kPointSlot                                        TracePointLightsCS
#define kLvHairPoint 5u       // kPointSlot, HAIR_CHAR_BLOCKED / EXT_CHAR_BLOCKED   TraceHairCS
#define kLvHairSun 6u         // kSunForward                                       TraceHairCS
#define kLvFroxelSun 7u       // kFroxel                                           TraceFogCS
#define kLvFroxelLight 8u     // kFroxel                                           TraceFogCS
#define kLvReflectSun 9u      // kReflectSun_Plain / _Alpha                        TraceReflectCS
#define kLvReflectSun_Alpha 9u  // kLvReflectSun's cut-out form (RT_ALPHA kernels), as the ray rows kReflectSun_Plain / _Alpha
#define kLvReflectLamp 10u    // kReflectLamp                                      TraceReflectCS

// Estimators (LightVisResult.estimator).
#define kEstNone 0u
#define kEstRay 1u        // one binary ray (sun, froxel, reflection)
#define kEstSlotRay 2u    // a Selector slot's ray
#define kEstRatioRay 3u   // the remainder's ratio ray
#define kEstHairRay 4u    // the hair kernel's rays

#endif
