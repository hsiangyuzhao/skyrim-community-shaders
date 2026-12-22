#pragma once

#include <array>
#include <cstdint>

// (contract S3) What a character's own blended and alpha-tested garment tells its forward fragments, so they can take its own share off the shadow they
// borrow from the wearer's surface behind it (features/Ray Tracing/Shaders/RayTracing/PointLightShadows.hlsli, RT_OWN_LAYER: the same constants).
namespace RayTracingOwnLayer
{
	// The per-draw word: State::ExtraShaderDescriptors::OwnLayer (bits 17 - 31), 0 = no such garment in this frame's trace.
	inline constexpr std::uint32_t kDescriptorShift = 17u;
	inline constexpr std::uint32_t kKeyMask = 0x1FFFu;    // the wearer's key of this frame (Characters::CollectDraws: 1, 2, ...); the lamp's carrier in the table
	inline constexpr std::uint32_t kSun = 1u << 13;       // every sun ray of its wearer's surfaces met it (not with other actors at reduced quality)
	inline constexpr std::uint32_t kCarried = 1u << 14;   // in the carried group (a hand part, a held item)
	// The table (PS t69): [0] = the garment's strength in the sun's rays, in the lamps' rays, the carrier clearance (floats), 0; [source + 1] = the
	// source's camera-relative position (floats), then its carrier's key | kHeld | (1 - strength) x 255 in bits 24 - 31.
	inline constexpr std::uint32_t kHeld = 1u << 13;
	inline constexpr std::uint32_t kWeakShift = 24u;
	inline constexpr std::uint32_t kSources = 64u;  // RayTracingPointLights::kMaxSources
	using Table = std::array<std::array<std::uint32_t, 4>, kSources + 1>;
}
