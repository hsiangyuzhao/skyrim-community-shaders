#ifndef __OCCLUSION_OWNERS_HLSLI__
#define __OCCLUSION_OWNERS_HLSLI__

// (A1, stage A line 1) Runtime switches of the direct-light occlusion batch: bits of the existing SharedData::Batch39Flags word
// (C++: src\Utils\OcclusionOwners.h OcclusionOwners::Bit, set by OcclusionOwners::ShaderFlags; no SharedData layout change).
// One definition for every receiver shader (Lighting, PBR, RunGrass, Effect). Every bit clear = the 54n shading.
// Bits 0 - 14: Batch39Engine's own; 24 - 30: W1 (water). A1 holds 15 - 23.
static const uint kA1FlagForwardSunOwner = 1u << 15;      // item 4: one sun estimator per forward receiver class
static const uint kA1FlagMicroShadows = 1u << 16;         // item 2: material AO as a per-light micro-shadow on direct light (PBR.hlsli)
static const uint kA1FlagCausticsSun = 1u << 17;          // item 10: water caustics along the refracted sun, faded by the path in water
static const uint kA1FlagDirectOwner = 1u << 18;          // item 1: per-light ray-traced share of the direct diffuse, written to SV_Target7 (deferred)
static const uint kA1FlagVertexAoOwner = 1u << 19;        // item 1: trees' vertex AO acts on the direct light without a ray-traced answer only
static const uint kA1FlagSpecularAA = 1u << 20;           // item 6: base-material specular AA (Tokuyoshi & Kaplanyan 2019)
static const uint kA1FlagCharLightNoTexture = 1u << 21;   // item 7: official #3215
static const uint kA1FlagBuriedTerrainNormal = 1u << 22;  // item 8: official #3010 (normal half)
static const uint kA1FlagTerrainShadowRt = 1u << 23;      // item 3: a ray-traced sun answer drops the heightmap term (weighted across the fade)

#endif  // __OCCLUSION_OWNERS_HLSLI__
