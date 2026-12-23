#pragma once

#include <cstdint>
#include <d3d11.h>


namespace RE
{
	class BSRenderPass;
	class BSShader;
	class BSShadowLight;
	class NiAVObject;
}

/**
 * @brief Batch 39, items 1-4: engine-level changes that belong to no single feature.
 *
 *  1. Water reflection cubemap relief (BSCubeMapCamera::RenderCubemap, Deferred.cpp).
 *  2. Depth prepass breakdown (diagnostics only; the slimming switches were removed in 44f).
 *  3. Temporal LOD dither (the fade-in/out screen door re-thresholded every frame).
 *  4. Texture clarity: DLSS mip bias on the remaining material textures, optional 16x AF.
 *
 * Only three options are left (Water > Water Effects > Reflection Cubemap), saved under
 * Advanced."Engine". Everything else is permanent since 44f (specs/ui-cleanup-44f.md): one
 * cubemap face per frame, no LOD trees in the reflection, temporal LOD dither, DLSS mip bias on
 * every material texture, 16x anisotropy. The breakdowns (overlay rows, F12 JSON) are diagnostics.
 *
 * What the engine does (SkyrimSE.exe 1.5.97, read off the binary for batch 39):
 * - TESWaterReflections::Update (ID 31373) renders the water cubemap only through
 *   BSCubeMapCamera::RenderCubemap (vfunc 0x35, ID 100778). Its second argument is a BIT MASK
 *   of the faces to draw (bit i = face i); the fourth clears the camera's scene list after
 *   the call. With the map menu closed the engine draws 2 faces per call: sides[k] and
 *   sides[5-k] for k = 0,1,2 on three consecutive frames (sides sorted by measured cost
 *   after every full turn), so a whole cube every 3 frames. With the map menu open it draws
 *   all 6 in one frame. Between full turns it waits fCubeMapRefreshRate:Water SECONDS (the
 *   timer advances by the frame time, timerValues[1]); the default is 0.0 = never waits.
 * - The scene list holds only: LOD terrain (bReflectLODLand), LOD objects
 *   (bReflectLODObjects), LOD trees (bReflectLODTrees) and the sky (bReflectSky). All four
 *   are read every update, so changing them in memory takes effect on the next frame.
 *   They live in Skyrim.ini's collection (INISettingCollection), which the game never
 *   writes back, so in-memory changes do not leak into the user's ini.
 * - bLodZPrepass:Display (default 1) is read every frame while the depth passes are built:
 *   0 keeps LOD terrain (kLODLandscape) out of the depth prepass.
 * - bEnableFrontToBackPrepass:Display (default 0) is read every frame at the end of
 *   Main::RenderShadowMaps: 1 sorts two accumulator groups front to back before the prepass.
 * - bDisableZPrepassOutput:Display changes how the depth target is bound; not exposed.
 * - bEnableStippleFade:Display (default 1) adds the 4x4 screen-door flag to the depth pass of
 *   a fading object; item 3 only changes the threshold pattern, not when it is used.
 */
namespace Batch39Engine
{
	struct Settings
	{
		// Water reflection cubemap. LOD objects stay in by default (they visibly carry distant
		// mountains and buildings), the hand-off stays off (it lags).
		bool ReflSkipLODObjects = false;            ///< bReflectLODObjects = 0
		bool ReflHandOffToDynamicCubemaps = false;  ///< no engine cubemap; water uses Dynamic Cubemaps at every distance
		float ReflHandOffCaptureWeight = 0.75f;     ///< share of a new capture while handed off (Dynamic Cubemaps: 0.5)
		// (52f) Water > Water Effects > Water Reflections (WaterReflections.h). Defaults: the fixes on.
		bool WaterReflFog = true;         ///< Fog in Water Reflections
		uint32_t WaterReflTracer = 1;     ///< WaterReflections::Tracer: 0 Vanilla, 1 SSRT
		bool WaterReflSkyHit = true;      ///< Sky Counts as a Hit (SSRT tracer)
		uint32_t WaterReflAngleFade = 1;  ///< WaterReflections::AngleFade: 0 Vanilla 45 deg, 1 Upstream, 2 Fresnel Only
		bool WaterReflEngineSkyOnly = true;  ///< (52g) Fog in Water Reflections: the engine cubemap share gets fog only where Dynamic Cubemaps sees sky
		bool WaterReflDebug = false;      ///< Diagnostics: debug view "Water Reflection Source" (not saved)
		// (53e) Water Reflection Chain (WaterReflections.h). Off = 53d exactly.
		bool WaterReflChain = true;          ///< main switch: screen tracer -> cubemap march -> cubemap chosen by parallax
		bool WaterReflChainMarch = false;    ///< Cubemap March (off-screen objects); (53j) default off (choppy; the user's saved value is off)
		bool WaterReflChainMarchClean = true;  ///< (53h) Cubemap March: Clean Edges (smooth confidence, silhouette rejection, filtered colour, RT first)
		bool WaterReflChainParallax = true;  ///< Choose Cubemap by Parallax (+ interior fix)
		bool WaterReflChainDistantCapture = true;  ///< (53j) Off-screen Distant Reflections: Use Capture (raw capture colour where the cube dropped it, engine cube rule, RT miss rule)
	};

	inline Settings settings{};

	void Load(const json& a_json);
	json Save();

	// ---- effective state -------------------------------------------------------------------
	bool ReflHandOffActive();
	/// @brief (39b) Dynamic Cubemaps' reflection capture runs every frame while it feeds water.
	bool ReflHandOffFastCaptureActive();
	/// @brief (39b) Weight of a new Dynamic Cubemaps capture (0.5 unless handed off).
	float DynamicCubemapCaptureWeight();
	bool ReflSkipLODObjectsActive();

	/// @brief SharedData::Batch39Flags (bit layout mirrored in Common/SharedData.hlsli).
	uint32_t ShaderFlags();
	namespace ShaderFlag
	{
		inline constexpr uint32_t TemporalLODDither = 1u << 0;
		inline constexpr uint32_t MipBiasMaterials = 1u << 2;
		inline constexpr uint32_t MipBiasSpecular = 1u << 3;
		inline constexpr uint32_t WaterDynamicCubemapOnly = 1u << 4;
		inline constexpr uint32_t SmoothSunShadowFilter = 1u << 5;  ///< (52e/52g) Utility.hlsl kStableSunShadowFilterFlag (always set since 53a)
		inline constexpr uint32_t ShadowMapNoMipBias = 1u << 6;     ///< (52e) Utility.hlsl kShadowMapNoMipBiasFlag (always set since 53a)
		// (52f) Water reflections (WaterReflections.h; Water.hlsl / ISReflectionsRayTracing.hlsl name them locally).
		inline constexpr uint32_t WaterReflFog = 1u << 7;        ///< Fog in Water Reflections
		inline constexpr uint32_t WaterReflSSRT = 1u << 8;       ///< Tracer = SSRT and it can run
		inline constexpr uint32_t WaterReflSkyHit = 1u << 9;     ///< Sky Counts as a Hit
		inline constexpr uint32_t WaterReflFadeShift = 10;       ///< 2 bits: Angle Fade
		inline constexpr uint32_t WaterReflDebug = 1u << 12;     ///< debug view "Water Reflection Source"
		inline constexpr uint32_t WaterReflBlurValid = 1u << 13; ///< the engine bound the blurred SSR texture last frame
		inline constexpr uint32_t SharpContactBaseFilter = 1u << 14;  ///< (53b) Utility.hlsl kSharpContactBaseFilterFlag (Volumetric Shadows)
		// (W1) Water > Water Effects > Water Body / Ripples and Flow (WaterEffects::Settings; Water.hlsl kW1*Flag). Bits 24-30 reserved by W1.
		inline constexpr uint32_t W1BodyShadow = 1u << 24;  ///< Water Body: Shadows and Sky Occlusion
		inline constexpr uint32_t W1Absorption = 1u << 25;  ///< Water Body: Colour by Depth
		inline constexpr uint32_t W1Refraction = 1u << 26;  ///< Refraction: Scale by Depth (+ #3377 clamp)
		inline constexpr uint32_t W1Ripples = 1u << 27;     ///< Ripples: Stronger, Keep Surface Detail
		inline constexpr uint32_t W1FlowMip = 1u << 28;     ///< Flowing Water: Sharp, Stable Normals (#2644)
		inline constexpr uint32_t W1ShoreFoam = 1u << 29;   ///< Shore Foam
		inline constexpr uint32_t W1Rapids = 1u << 30;      ///< Rapids White Water
		inline constexpr uint32_t ViewHistoryReset = 1u << 31;  ///< (stage C; bit 31: bits 15-23 are A1's, 24-30 W1's) the screen reset of this frame (Util::ViewHistory, the switch on): ISApplyVolumetricLighting takes no history
	}

	// ---- engine hooks -----------------------------------------------------------------------
	/// @brief Installs the always-on hooks (render pass entry, depth prepass bracket, PSSetSamplers).
	void InstallHooks();
	/// @brief Installs the context hook (called once the D3D11 context exists).
	void InstallContextHooks(ID3D11DeviceContext* a_context);

	/// @brief Frame boundary (State::Reset): engine setting overrides, diagnostics roll-over.
	void OnFrameStart();

	/// @brief The BSRenderPass being submitted right now (nullptr outside a pass).
	RE::BSRenderPass* CurrentPass();
	/// @brief True inside Main_RenderDepth (the engine's depth prepass).
	bool InDepthPrepass();

	// Shadow casters left out of a shadow map (ShadowCasterCull.h: the rules). GpuPhaseTimeline's hooks bracket the maps; between the brackets
	// RenderPassImmediately leaves out what CullCaster says. Characters always cast; in lights' maps so does what has no reference to tell its owner by.
	/// @brief (47p, A) RenderShadowmap bracket: the sun cascade being drawn (its shadowmapIndex, 0 nearest), -1 outside the sun cascades. In
	/// cascade 1 and beyond a caster is left out when its bound radius < kSmallCasterSlope x its distance to the camera.
	void SetSunCascade(int a_index);
	inline constexpr float kSmallCasterSlope = 0.03f;
	/// Passes left out by that rule during the last completed frame.
	uint32_t SmallCastersCulledLastFrame();

	/// @brief A spot (a_paraboloid false), hemisphere or omni light draws its shadow maps: a caster that changes the light's shadow mask nowhere
	/// in the world camera's view is left out, with ray tracing on or off.
	void BeginLightShadow(RE::BSShadowLight* a_light, bool a_paraboloid);
	void EndLightShadow();
	/// TEMPORARY A/B switch, not saved: Performance Overlay > Overlay options > Screenshot and frame trace > Diagnostics / A-B switches. Remove it once the user has accepted the culling.
	inline bool lightCasterCull = true;
	struct LightCasterCounts
	{
		uint32_t lights = 0;           ///< lights that drew shadow maps
		uint32_t lightsNotTested = 0;  ///< of those, with the switch on: camera or light data not usable, everything drawn (0 while the rule is stopped)
		uint32_t drawn = 0;            ///< passes drawn into their maps
		uint32_t culled = 0;           ///< passes left out
		uint32_t keptCharacter = 0;    ///< of drawn: only because they are a character's part or have no reference
	};
	/// The last completed frame.
	const LightCasterCounts& LightCastersLastFrame();
	/// Frames of this session whose depth prepass camera was compared with the camera the rule used. The first one that differs stops the rule for
	/// the rest of the session (logged, shown in the overlay).
	struct CullCameraCheck
	{
		uint64_t compared = 0;
		bool stopped = false;
	};
	const CullCameraCheck& CullCameraChecks();

	// ---- 1. reflection cubemap -------------------------------------------------------------
	/// @brief Decides which faces this RenderCubemap call draws. Returns the face mask to pass on.
	int FilterCubemapFaces(RE::NiAVObject* a_camera, int a_faceMask, bool a_clearScenesAfter);
	/// @brief Bookkeeping after the call (faces actually drawn).
	void NoteCubemapCall(int a_requestedMask, int a_drawnMask);

	// ---- 4. anisotropic filtering ----------------------------------------------------------
	/// @brief Called by the CreateSamplerState hook after the (8x-clamped) sampler was created.
	using CreateSamplerFn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, D3D11_SAMPLER_DESC*, ID3D11SamplerState**);
	void OnSamplerCreated(ID3D11Device* a_device, const D3D11_SAMPLER_DESC& a_requested, ID3D11SamplerState* a_clamped, CreateSamplerFn a_create);

	// ---- diagnostics -----------------------------------------------------------------------
	/// @brief "engine" section of the F12 frame JSON.
	json DiagnosticsJson();

	/// @brief Water > Water Effects > Reflection Cubemap: the options that stayed in the menu.
	void DrawWaterReflectionSettings();
}
