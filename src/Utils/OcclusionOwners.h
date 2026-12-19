#pragma once

#include <cstdint>

/**
 * @brief (A1, stage A line 1, principle 1) Who darkens direct light: one owner per lighting term.
 *
 * One switch per item; every switch off = the 54n picture (the shaders keep the old path verbatim behind each bit / define).
 * Report: reviews\a1-occlusion-report.md. Where each switch is drawn and saved:
 *  - AoRtOwnsDirect (item 1), MicroShadows (item 2): F11 > Ray Tracing > Ambient Occlusion (RayTracing JSON).
 *  - TerrainShadowRt (item 3), ForwardSunOwner (item 4), ContactOnlyFollowsSkip (item 5): F11 > Ray Tracing > Sun Shadows > Advanced
 *    (RayTracing JSON).
 *  - SpecularAA (item 6): F11 > Materials > Extended Materials (its JSON).
 *  - CharLightNoTexture (item 7): F11 > Characters > Skin (its JSON).
 *  - BuriedTerrainNormal (item 8): F11 > Landscape & Textures > Terrain Blending (its JSON).
 *  - CausticsSun (item 10): F11 > Water > Water Effects (its JSON).
 * The Lighting-side items travel as bits of the existing SharedData::Batch39Flags word (Batch39Engine::ShaderFlags), no SharedData
 * layout change: Common/OcclusionOwners.hlsli kA1Flag* (Lighting, PBR, RunGrass, Effect). Item 1 / 2's composite part is a DeferredCompositeCS variant
 * (RT_AO_DIRECT_OWNER, precompiled with the other composite variants); item 5 is C++ only.
 */
namespace OcclusionOwners
{
	struct Settings
	{
		bool AoRtOwnsDirect = true;          ///< item 1: per light, AO no longer darkens a light whose visibility Ray Tracing answered this frame
		bool MicroShadows = true;            ///< item 2: material AO as a per-light directional micro-shadow on direct light (official #2752)
		bool TerrainShadowRt = true;         ///< item 3: a ray-traced sun answer drops the heightmap term (weighted across the hand-off band)
		bool ForwardSunOwner = true;         ///< item 4: one sun estimator per forward receiver class (hair / eyes / other); off = the 54n chain
		bool ContactOnlyFollowsSkip = true;  ///< item 5: Volumetric Shadows' Contact Only follows Skip Ray-Traced Casters (no RT slider)
		bool SpecularAA = false;             ///< item 6: base-material specular AA (Tokuyoshi & Kaplanyan 2019); default off until the A/B
		bool CharLightNoTexture = true;      ///< item 7: official #3215, the character light ignores the leftover t11 texture
		bool BuriedTerrainNormal = true;     ///< item 8: official #3010 (normal half), buried parts lit like the ground
		bool CausticsSun = true;             ///< item 10: water caustics along the refracted sun, faded by the path in water
	};
	inline Settings settings;

	/// Batch39Flags bits (shaders: Common/OcclusionOwners.hlsli kA1Flag*, the one shader-side definition). A1 holds bits 15 - 23 of that word;
	/// 0 - 14 are Batch39Engine's own, 24 - 30 are reserved by W1 (water).
	namespace Bit
	{
		inline constexpr std::uint32_t ForwardSunOwner = 1u << 15;
		inline constexpr std::uint32_t MicroShadows = 1u << 16;
		inline constexpr std::uint32_t CausticsSun = 1u << 17;
		inline constexpr std::uint32_t DirectOwner = 1u << 18;    ///< item 1: Lighting / grass write the per-light ray-traced share (Deferred binds DIRECT_OWN)
		inline constexpr std::uint32_t VertexAoOwner = 1u << 19;  ///< item 1: trees' vertex AO acts on the direct light without a ray-traced answer only
		inline constexpr std::uint32_t SpecularAA = 1u << 20;
		inline constexpr std::uint32_t CharLightNoTexture = 1u << 21;
		inline constexpr std::uint32_t BuriedTerrainNormal = 1u << 22;
		inline constexpr std::uint32_t TerrainShadowRt = 1u << 23;  ///< item 3: Lighting, grass and lit effects
	}

	/// The bits of this frame (Batch39Engine::ShaderFlags): each switch, where the feature it needs is loaded.
	std::uint32_t ShaderFlags();
}
