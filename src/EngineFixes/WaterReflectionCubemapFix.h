#pragma once

#include "EngineFix.h"

/**
 * @brief (54q-cloudfix3) The outdoor reflection cube of official Community Shaders PR #3166, hand-ported (no common history).
 *
 * The engine renders the reflection cube (cubemapRenderTargets[kREFLECTIONS], where Cloud Shadows captures the clouds) only for
 * water with a dynamic cubemap reflection. On sky-lit exterior frames where no water reflection rendered a face, CS's own dynamic
 * TESWaterReflections (built like an exterior water's, with no water material) is updated right after Main::RenderWaterEffects,
 * so the cube, and with it the cloud occlusion, keeps updating with no water in range.
 *
 * Only the #3166 part is ported. The earlier parts of the official file (ResetCubemapOnSceneChange, #2814, and the
 * BSWaterShader::SetupGeometry interior block, #2926) change what water reflects and are not part of this fix.
 *
 * Differences from the official version:
 *  - Batch39Engine::FilterCubemapFaces draws one face per frame (permanent since 44f), so this cube also turns once every 6 frames.
 *  - State::activeReflections is put back after CS's own update: Dynamic Cubemaps (and IBL through it) keep their fake-reflection
 *    mode outdoors without water exactly as before. Only Cloud Shadows reads the extra faces.
 *  - Flat runtimes only (TESWaterReflections' layout is not verified for VR): nothing is installed in VR.
 */
struct WaterReflectionCubemapFix : EngineFix
{
	std::string GetName() override { return "Water Reflection Cubemap Fix"; }

	void Install() override;

private:
	/** @brief Renders the reflection cubemap on sky-lit exterior frames where no water reflection rendered it. */
	static void RenderExteriorCubemap();

	/** @brief CS's own dynamic reflection, built like an exterior water's; it lives for the session. */
	static inline RE::TESWaterReflections* exteriorReflections = nullptr;
	/** @brief Frame in which a reflection cubemap face last rendered (any reflection: water's or CS's own). */
	static inline uint32_t lastCubemapFrame = UINT32_MAX;

	struct Main_RenderWaterEffects
	{
		static void thunk();
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct BSCubeMapCamera_RenderCubemap
	{
		static void thunk(RE::NiAVObject* camera, int faces, bool a3, bool a4, bool a5);
		static inline REL::Relocation<decltype(thunk)> func;
	};
};
