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
	// (fix54m) RayLibFamilies.hlsli kFamRoSheet / kFamRoTrust: the point kernel's copy of the R1 world-receiver fixes (RayOrigin.hlsli g_roFix)
	inline constexpr std::uint32_t kFamRoSheet = 1u << 12u;
	inline constexpr std::uint32_t kFamRoTrust = 1u << 13u;
	inline constexpr std::uint32_t kFamRoSmooth = 1u << 14u;  // (fix54m F4)
}
