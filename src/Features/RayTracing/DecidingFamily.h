#pragma once

// (54e) S0.4 provenance: the C++ side of the "deciding family" table. The table itself lives in one file shared with the HLSL overlay
// (features/Ray Tracing/Shaders/RayTracing/DecidingFamily.hlsli, the Debug View "Deciding Family"), so the in-game view and the offline
// tools (tools\screplay's dump analysis, the S0.4 diff) cannot drift. Mapping and colour key: specs/spec-s04.md §8.

#include <cstdint>

namespace DecidingFamilyMap
{
	using uint = std::uint32_t;
#define DF_INLINE inline
#include "../../../features/Ray Tracing/Shaders/RayTracing/DecidingFamily.hlsli"
#undef DF_INLINE

	inline constexpr const char* kFamilyNames[kDfFamilies] = { "none (lit, nothing met / no record)", "R1 ray origin", "R2 character table", "R3 hair",
		"R4 equipment / sheer", "R5 fixture parts", "R6 selection", "R7 foliage / world alpha", "R8 water", "world (static opaque)", "unattributed" };
	[[nodiscard]] inline const char* FamilyName(uint a_family) { return a_family < kDfFamilies ? kFamilyNames[a_family] : "?"; }
}
