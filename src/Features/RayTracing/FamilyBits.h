#pragma once
// (R6 / R7 / R8, specs\spec-r6-r8.md 0.2) The family bits of the header record (Info.x). The same numbers as RayLibFamilies.hlsli kFam*.
#include <cstdint>

namespace RayTracingFamilies
{
	inline constexpr std::uint32_t kFamLightSelection = 1u;   // R6
	inline constexpr std::uint32_t kFamFoliageFur = 2u;       // R7 (3.1 - 3.3)
	inline constexpr std::uint32_t kFamBeyondLimit = 4u;      // R7 (3.4, 3.5)
	inline constexpr std::uint32_t kFamFogThisFrame = 8u;     // R8 (4.2)
	inline constexpr std::uint32_t kFamWaterThisFrame = 16u;  // R8 (4.3)
	inline constexpr std::uint32_t kFamSplitRemainder = 32u;  // speculative (2.5)
	inline constexpr std::uint32_t kFamExtraNoCrowd = 64u;    // R6 A/B (D9-55): extra ranks past K without the crowding test
	// The point kernel's copy of RayOrigin.hlsli's switches (g_roFix); bits 12 and 13 stay unused (older recordings carry them).
	inline constexpr std::uint32_t kFamRoSmooth = 1u << 14u;  // (fix54m F4)
	inline constexpr std::uint32_t kFamSoftTerm = 1u << 15u;  // (54n D1) Soft Terminator on Characters (Chiang 2019)
	inline constexpr std::uint32_t kFamSkinReliefShift = 20u;  // (contract T) bits 20 - 27: Skin: Shallow Relief Tolerance, thousandths of a unit (SkinReliefCode); bits 16 - 19 stay unused (older recordings carry them)
	inline constexpr std::uint32_t kFamShadingWeights = 128u;  // R6 fix (54m): the group weights are the shading term N.L x attenuation (Heitz 2018)
	inline constexpr std::uint32_t kFamFadeFloor = 256u;       // R6 fix (54m): the shared estimate fades out toward the floor (no hard cut)
	inline constexpr std::uint32_t kFamStableShared = 512u;    // R6 fix (54m): PLRem.z = the group weight (log), the denoiser filters S and U together
	inline constexpr std::uint32_t kFamNoShared = 1024u;       // R6 A/B (54m): Shared Estimate off: no remainder sample, every planned slot w = 1
}
