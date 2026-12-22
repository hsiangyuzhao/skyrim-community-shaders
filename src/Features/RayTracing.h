#pragma once

#include "Buffer.h"
#include "Feature.h"

#include "Features/NRDReblurIntegration.h"
#include "Features/RayTracing/ArrivalGate.h"  // (54k)
#include "Features/RayTracing/BeamOpening.h"
#include "Features/RayTracing/Backend.h"
#include "Features/RayTracing/Characters.h"
#include "Features/RayTracing/DenoiseCB.h"  // (R9 step 2)
#include "Features/RayTracing/OwnLayer.h"  // (contract S3)
#include "Features/RayTracing/PointCapture.h"
#include "Features/RayTracing/PointLights.h"
#include "Features/RayTracing/PointV2Plan.h"  // (S3.2)
#include "Features/RayTracing/R6Producer.h"  // (R6)
#include "Features/RayTracing/Prewarm.h"  // (S3.3)
#include "Features/RayTracing/Scene.h"
#include "Features/RayTracing/SceneSnapshot.h"  // (54b)
#include "Features/RayTracing/ScheduleSteps.h"  // (S3.3)
#include "Features/RayTracing/FlightRecorder.h"  // (54e)
#include <map>
#include <set>  // (54r F4)

/**
 * @brief (45) Ray Tracing (prototype): ray-traced sun shadows inside the loaded exterior cells.
 *
 * One switch. Off (default) = nothing of this feature runs: no D3D12 device, no hook does
 * anything, the shadow mask, Screen Space Shadows and the cascades are exactly the game's.
 * On = the static objects and landscape of the loaded cells are captured into BLASes on a
 * D3D12 device of our own (Backend.h); each frame, after the engine computed its sun shadow
 * mask and before the opaque pass, a ray query pass traces one or two rays per pixel toward
 * the sun and the result is merged into the shadow mask the Lighting shader reads (t14):
 *     mask.r = lerp(mask.r, min(mask.r, rt), w)
 * where w fades from 1 inside the loaded area to 0 over the last part of it (back to the
 * cascades / terrain shadows). Geometry the ray tracer covers is left out of the sun cascades
 * (CasterFilter.h), so the shadow map then only holds the casters the ray tracer does not see
 * (characters, trees, grass, alpha-tested and moving objects), and min() keeps their shadows.
 * Screen Space Shadows are switched off inside the traced area (its texture is set to 1 there).
 *
 * Not touched: baked AO, Skylighting, point-light shadows, LOD shadows, terrain shadows.
 */
struct RayTracing : Feature
{
public:
	/// (49h stage 1, S4a) The ray-traced sun shadows are drawn this frame (active, handed off after a loading screen).
	[[nodiscard]] bool SunTracingActive() const;
	virtual inline std::string GetName() override { return "Ray Tracing"; }
	virtual inline std::string GetShortName() override { return "RayTracing"; }
	virtual inline std::string_view GetCategory() const override { return "Ray Tracing"; }  // (46g) its own category
	virtual inline bool SupportsVR() override { return false; }
	/// (46b) Lighting / Water read the ray-traced point-light shadows (RayTracing/PointLightShadows.hlsli); inert per light
	/// unless Light Limit Fix tags it (Light::rtShadow), so the old path is taken whenever nothing is traced.
	virtual inline std::string_view GetShaderDefineName() override { return "RT_POINT_SHADOWS"; }
	virtual bool HasShaderDefine(RE::BSShader::Type a_type) override { return a_type == RE::BSShader::Type::Lighting || a_type == RE::BSShader::Type::Water; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			"Ray-traced sun shadows for the loaded area (prototype).",
			{ "One switch: on = ray-traced sun shadows, off = the game's shadows exactly",
				"Static objects and landscape of the loaded cells",
				"Characters, trees and grass keep their shadow-map shadows",
				"Ray-traced point-light shadows outdoors and indoors (incl. window light beams)",
				"Debug views: shadow source, RT vs shadow map, coverage" }
		};
	}

	/// Five tiers + Custom.
	enum class Quality : int
	{
		VeryLow = 0,
		Low = 1,
		Medium = 2,
		High = 3,
		Ultra = 4,
		Custom = 5,
		Count
	};

	enum class DebugView : int
	{
		Off = 0,
		ShadowSource,
		Disagreement,
		Coverage,
		RawVisibility,
		HitDepth,  // (45e) ray-traced first hit vs the game's depth
		PenumbraRadius,  // (45k) Denoiser Penumbra: filter radius
		HistoryLength,   // (45k) Denoiser Penumbra: history length
		AdaptiveRays,    // (45k) pixels with adaptive extra rays
		RtCasterMask,    // (45k) Screen Space Shadows "non-RT casters only": traced casters
		DistanceQuality, // (45l) fall-off and pattern-filled pixels
		CharacterRays,   // (45l) where the character ray ran
		// (46b) Point-light shadows (the point denoiser writes them, S3.2: the Penumbra v2 chain / PointDenoiseV2CS; the sun views above stay as they are).
		PLCandidates,    // shadow-casting lights that reach the pixel
		PLSources,       // which source each slot traces (colour per source)
		PLRaw,           // this frame's rays (all traced lights multiplied)
		PLDenoised,      // after the denoiser
		PLSsplsCoverage, // (46y) drawn by Lighting.hlsl: per pixel, which shadows its point lights get (RT, SSPLS, both)
		PLMoving,        // (48m) PL_CLEAN (S3.2: PointDenoiseV2FastCS / PointDenoiseV2CS): moving receivers (motion-vector history taken / none / detection only)
		PLFilterPath,    // (48m) PL_CLEAN (S3.2: PointDenoiseV2FastCS / PointDenoiseV2CS): slot 0's denoise path, wide-pass radius and history weight
		CharVsScreen,    // (53p) characters: the RT character surface vs the visible one (TraceShadowsCS kFlagCharDebug; indoors too)
		PLCharNormal,    // (53v) Point Lights: the skinned smooth normal at the receiver vs the depth-fit normal (TracePointLightsCS kBody2DebugNormal)
		CharBlockers,    // (53z) characters: what blocked each pixel's ray (the production trace's debug variant; part class, distance, released hits)
		CharRtGeometry,  // (53z) characters: the ray-traced characters seen by primary rays (part class, triangles, vs the final depth)
		CharFamily,      // (54e) S0.4 provenance "Deciding Family": the Shadow Blockers record mapped to the R-family (DecidingFamily.hlsli; OverlayCS view 3)
		CharReceiver,    // (U1-2) characters: the receiving surface's entry per pixel (DebugTools.hlsli kDbgViewReceiver; OverlayCS view 4)
		Count
	};

	/// (45k) Shadow denoiser. Stored as an int; the values are kept (1 was Temporal, removed in 45o:
	/// a saved 1 loads as Penumbra).
	enum class DenoiserMode : int
	{
		Off = 0,       // the small Combine blur only
		Penumbra = 2,  // (default) penumbra-aware spatial filter + clamped temporal + adaptive rays
		DLSSRR = 3,    // nothing of ours: raw animated noise for DLSS Ray Reconstruction
		Sigma = 4,     // NVIDIA NRD SIGMA shadow denoiser
		Count
	};
	/// (50b) The point-light denoiser (Point Light Shadows > Denoiser), stored as an int.
	enum PointDenoiserMode : int
	{
		kPointOff = 0,       // the 3x3 mean only, no history (a reference)
		kPointPenumbra = 1,  // (S3.2 C8) deleted (the 50a PointDenoiseCS); a saved 1 loads as Penumbra v2
		kPointV2 = 2,        // (default) Penumbra v2 (PointDenoiseV2CS)
		kPointRR = 3,        // nothing of ours for Lighting: the decoded rays for DLSS Ray Reconstruction
		kPointModeCount
	};

	/// (48i) The RT reflection values a Quality preset sets (Reflections page > Advanced). The defaults are the High preset (= the 48h
	/// defaults). Not part of a preset: the mode (Off / Trace Only / Gap Fill), Off-screen Hit Brightness and the Diagnostics fixes.
	struct ReflectionPresetValues
	{
		bool terrain = true;          // ReflectionsTerrain
		bool fullRange = false;       // ReflectionsFullRange
		float roughStart = 0.30f;     // ReflectionsRoughStart
		float roughEnd = 0.65f;       // ReflectionsRoughEnd
		bool beyondSSR = false;       // ReflectionsBeyondSSR
		bool roughSolid = true;       // ReflectionsRoughSolid
		bool materials = true;        // ReflectionsMaterials
		bool characters = true;       // ReflectionsCharacterMaterials
		int offscreenColor = 1;       // ReflectionsOffscreenColor (0 Cubemap Approx, 1 Material)
		bool sunRay = true;           // ReflectionsSunRay
		bool lamps = true;            // ReflectionsShadeLights
		bool glow = true;             // ReflectionsShadeGlow
		bool preferBright = true;     // ReflectionsPreferBrightCubemap
	};
	/// (48i) ReflectionsQuality: 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom.
	static constexpr int kReflectionCustom = 4;

	struct Settings
	{
		bool Enabled = false;
		int QualityLevel = static_cast<int>(Quality::Medium);
		// Per kind of object: ray traced (true) or the shadow map + screen-space shadows.
		bool Characters = true;
		bool PhysicsParts = true;  // HDT-SMP / HDT-PE parts other than hair (capes, skirts)
		// 5 = 45o (debug switches hard-wired; no migrations before it); 6 = 46o (Window Beam Guard off once; the guard is gone since
		// 47m); 7 = 47m (Skip the Game's Shadow Maps for RT-Shadowed Lights on once); 8 = 47x (... off once: the engine shadow maps are
		// kept again, user decision after 47w)
		int SettingsVersion = 8;
		bool Buildings = true;
		bool Objects = true;
		bool Trees = false;
		int Foliage = 0;           // RayTracingScene::FoliageMode
		bool Cutouts = false;      // fences, banners, grilles: traced with their cut-out
		bool Hair = false;
		bool FirstPersonPlayer = false;  // the player stays traced in first person
		int Denoiser = static_cast<int>(DenoiserMode::Penumbra);
		float RtContactScale = 8.0f;  // Screen Space Shadows: contact range of traced casters, x the ray start offset
		// Quality "Custom": what the tiers set.
		int CustomBaseRays = 1;
		int CustomExtraRays = 1;
		// (47q) The sun's cone left the tiers / Custom: SunSize below (the CustomSunCone key is read once, for the migration).
		float CustomFalloffStart = 4096.0f; // units
		float CustomFalloffEnd = 12288.0f;
		int CustomFarQuality = 0;           // beyond the fall-off end: 0 full, 1 checkerboard, 2 half
		int CustomTraceResolution = 0;      // everywhere: 0 full, 1 checkerboard, 2 half
		int CustomNpcQuality = 1;           // 0 full, 1 reduced
		float CustomDenoiseRadius = 16.0f;  // px
		int CustomDenoiseTaps = 4;          // per side
		float CustomDenoiseClamp = 1.5f;    // history clamp, sigmas
		int CustomHistory = 12;             // frames
		bool CustomDenoiseHalf = true;
		float CustomFarDenoiseScale = 0.75f;
		// NRD SIGMA: frames of its temporal stabilisation (0 = none: least lag on moving shadows).
		int SigmaStabilizedFrames = 4;
		// (46b) Point-light shadows (Ray Tracing page, Point Lights).
		bool PointLights = true;
		int PointLightsPerPixel = 2;         // K: 1, 2 or 4 lights traced per pixel
		int PointLightsMaxSources = 64;
		float PointLightsDistance = 4000.0f;  // light centre to camera (units)
		float PointLightsSize = 6.0f;        // emitter radius (soft edges)
		// The ray stops this far before the light (its own fixture casts nothing). (50b) Retired: fixed at the user's saved 20 (was the
		// "Fixture Clearance" slider, default 32; key ignored).
		static constexpr float PointLightsClearance = 20.0f;
		// (46c) Interiors: the interior cell is captured and its point lights (and window beams) traced; no sun trace.
		bool PointLightsInteriors = true;
		int PointLightsPerPixelInterior = 4;    // K indoors: 1, 2 or 4
		// Window Shadows Ultimate's window beams traced (their shadow mask channel written). (53b) Switch removed: fixed on (key ignored).
		static constexpr bool PointLightsWindowBeams = true;
		// The engine does not draw shadow maps for lights fully handled by RT (interiors); (47m) default on; (47x) default off again.
		static constexpr bool PointLightsSkipShadowMaps = false;  // (48o) fixed off (no switch, key ignored)
		// (47w) Adaptive: a light's shadow map is skipped only while its traced shadow covers (nearly) every pixel it lights; off = 47v.
		static constexpr bool PointLightsAdaptiveSkip = false;  // (48o) fixed off (no switch, key ignored)
		// (46d)
		bool PointLightsPlayer = true;          // the player's own lights (torch in hand, Quick Light, light spells) cast RT shadows (not of the player)
		bool PointLightsEffects = true;         // spell / effect lights without an owner (Magelight, projectiles) cast RT shadows
		bool PointLightsAlphaOutdoors = true;   // outdoors too, leaves / bushes / cut-outs (as the per-kind menu traces them) block point lights
		// (46o) Window beams' angular size (degrees, half angle, like the sun's cone): their rays are jittered inside it and the point-light
		// denoiser filters their shadow edges by blocker distance x tan(angle). 0 = 46n (the emitter sphere, nearly hard and unfiltered).
		// Outside the settings macro (it takes at most 64 members): read / written in Load / SaveSettings.
		float PointLightsBeamSoftness = 0.5f;
		// (46f) Ray-traced ambient occlusion (Ray Tracing page, Ambient Occlusion). (46h) Indoors too: AOInteriors.
		bool AO = false;
		int AOMode = 0;                // AOMode: 0 RTAO (keeps SSGI contact AO, darker of both), 1 darker of RTAO and SSGI AO
		float AORayLength = 100.0f;    // units (70 = 1 m): 35 - 210
		float AOStrength = 1.0f;
		static constexpr bool AOTemporal = true;  // clamped history after the spatial filter; (50b) retired, fixed on (key ignored)
		float AODistance = 4000.0f;    // from the camera: RTAO fades back to SSGI AO over the last quarter of it (outdoors)
		// (46h) RTAO indoors (the interior frame; the whole interior is in the TLAS). Only with RTAO on (itself default off), so
		// nothing changes until the user ticks RT Ambient Occlusion; then indoors follows this box (on). No distance fade indoors:
		// the RT weight is 1 everywhere inside the interior's box.
		bool AOInteriors = true;
		int AOModeInterior = 0;        // AOModeKind (indoors)
		// (49h) AOContactOnce "RTAO: Count Contact Once" (RT Ambient Occlusion > Advanced, under Mode Indoors): in the RTAO + contact AO mode
		// the darker of the RTAO detail term and the contact AO, not their product (RTAOCompositeCS kFlagContactOnce). Off = 49g.
		static constexpr bool AOContactOnce = true;  // (50b) retired, fixed on (key ignored)
		// (46k) Transitions (Ray Tracing > Advanced): the loading pump (always on since 47m) prepares the destination behind the
		// loading screen; its CPU per loading-screen frame; the frames after the loading screen still counted as black (the Fader
		// Menu cannot tell when its fade-in starts).
		float LoadingPumpMs = 8.0f;
		float BlackWindowMs = 200.0f;
		// (46n) The destination prepared on the main thread as each cell finishes loading (TESCellFullyLoadedEvent), CellEventMs
		// per event (always on since 47m): the loading screen is presented from another thread, so the per-frame pump never runs
		// behind it. The fade-in after the loading screen (Fader Menu open, the picture still mostly dark) gets budgets that start
		// large and shrink. Outside the settings macro (it takes at most 64 members): read / written in Load / SaveSettings.
		float CellEventMs = 12.0f;
		// (54o) "Start Ray Tracing at the Main Menu" is gone: the start is always the deferred one (its root signatures and pipeline states are
		// tasks of the ShaderCache's compile queue), at the game start, or later on a loading-screen / main-menu frame (never on a visible frame).
		// A saved "StartAtMainMenu" key is not read (the next save drops it).
		// (46q) Outside the settings macro too. Carrier Casts Shadows (always on since 47m): a light carried by a traced character is
		// blocked by the carrier's own body except within CarrierClearance units of the light.
		static constexpr float CarrierClearance = 28.0f;  // (50b) retired, fixed (key ignored)
		// (46s) Outside the settings macro too. Meshless Lights Near Fires: placed lights without a mesh named like a fixture
		// (vanilla "torch" lights at no visible fire) -- 0 Own (46r), 1 Snap to the nearest visible fixture's source, 2 Skip.
		// (50a) "Lights Without a Visible Flame" (RayTracingPointLights::kMeshless*): 3 Soft (default: a fill light, own position, large
		// emitter), 0 Own, 2 Skip, 1 Snap (old). Saved as "PointLightsFlameless"; a saved 49m "PointLightsMeshless" Snap migrates once to Soft.
		// (53b) Switch removed: fixed at Soft (keys "PointLightsFlameless" / "PointLightsMeshless" ignored, no longer written). The Own / Skip /
		// Snap paths of the CPU selector are unreachable.
		static constexpr int PointLightsMeshless = 3;
		// (46t) RTAO, outside the settings macro too. Two scales (AODetail): the long ray split at AODetailLength (its far part
		// counted only where the near part is open) plus near-only rays (AODetailRays near rays per pixel in all, the long ray's near part included), the near visibility filtered at full
		// resolution and multiplied in with AODetailStrength (AOStrength is then the far / large-scale term's). AONormalGuided: the
		// filters weight taps by the G-buffer normal (not only the 45 degree gate). AOFullResFilter: the large-scale term filtered at
		// full render resolution instead of 1/4. AOAlphaBudget: an AO ray past the alpha candidate budget counts as 0 blocked (46s),
		// 1 half open, 2 open. All off / 0: 46s.
		// (47n) Fine Detail (two scales) and the Normal-Guided Filter are always on (the AODetail / AONormalGuided keys are gone).
		float AODetailStrength = 1.0f;
		float AODetailLength = 20.0f;  // units: 8 - 48 (at most half the Ray Length)
		int AODetailRays = 2;          // near rays per pixel, the long ray's near part included: 1 - 4 (the RTAO Custom tier's value)
		bool AOFullResFilter = false;  // the RTAO Custom tier's value
		int AOAlphaBudget = 0;
		// (46y) Outside the settings macro too. Screen-Space Shadows for Non-RT Casters (Point Light Shadows): for ray-traced lights
		// Screen Space Point Light Shadows run as well, but only occluders the ray tracer does not see shadow (grass, terrain, LOD,
		// decals; traced casters only within PointLightsSSPLSContact x the ray start offset). Off = 46x (Keep Screen-Space Contact
		// Shadows decides). RTAO Single Long Ray: the long direction is one closest-hit ray classified by its hit distance (same
		// near / far result as the two segments; off = 46x). RTAO Half-Resolution Broad Term: the far part is traced on a checkerboard
		// that alternates every frame (the filter fills the other half from the neighbours; off = 46x, default off).
		static constexpr float PointLightsSSPLSContact = 8.0f;  // (50b) retired, fixed (key ignored)
		// (47q) AOBroadRate replaces AOHalfResFar (read once, for the migration): the RTAO Custom tier's broad (long) ray rate, 0 every
		// pixel, 1 half (checkerboard swapped every frame), 2 one in four (each 2x2 block, rotating over 4 frames).
		int AOBroadRate = 0;
		// (47h) Outside the settings macro too. AOCharacterSelfFix "RTAO: Character Self-Occlusion Fix" (TraceAOCS kFlagSelfFix).
		// SunDepthCheckTranslucent "Sun Shadow: Depth Check for Translucent Surfaces": a forward (blended) Lighting surface that is not
		// the one in the depth buffer takes the cascades at its own position instead of the ray-traced screen mask (Lighting.hlsl).
		// PointShadowsOnWater "Point Light Shadows on Water": (47i) the point trace also traces from last frame's water surface; the
		// Water shader uses that where its fragment matches (TracePointLightsCS kFlagWater, PointLightShadows.hlsli GetWater). All three off = 47g.
		// (47n) The Character Self-Occlusion Fix is always on (the AOCharacterSelfFix key is gone).
		// (47o) SunDepthCheckTranslucent, PointShadowsOnWater, PointLightsSSPLSNonRT: permanent (not settings); PointLightsKeepSSPLS: gone.
		// (47j) AOSmoothNormals "RTAO: Smooth Normals": the AO hemisphere around last frame's G-buffer normal reprojected to this frame
		// (AONormalPrepCS, confidence-blended toward the depth normal), not the per-facet depth normal. Off = 47i. (47n) The RTAO Custom
		// tier's value; its v2 refinements (the 47k AOSmoothNormals2) are always on.
		bool AOSmoothNormals = true;
		// (47l) Outside the settings macro too. AOTemporalV2 "RTAO: Temporal v2" (needs Temporal): per-pixel history length,
		// disocclusion test against our own last-frame depth and normal, depth-weighted history taps, a statistical clamp (both
		// terms), a history-fix blur while the history is short, and the large-scale blur's radius in world units (RTAOTemporalCS
		// RTAO_TEMPORAL_V2, RTAOFilterCS). Off = 47k. (47m) The 47l Blue-Noise Rays option is gone (interleaved gradient noise only).
		// (47n) The RTAO Custom tier's value.
		bool AOTemporalV2 = true;
		// (50m) Outside the settings macro too. AOCheckerboardResolve "Broad Term: Temporal Checkerboard Reconstruction" (RT Ambient Occlusion >
		// Advanced): with a Half or One-in-four broad ray rate, the pixels the broad ray skipped this frame take their own sample from the frame
		// they were traced (reprojected, validated like Temporal v2, clamped to this frame's traced neighbours) instead of only the neighbours'
		// (RTAOResolveCS before RTAOFilterCS). Off = 50l exactly (no pass, no textures).
		static constexpr bool AOCheckerboardResolve = true;  // (50r) fixed on (switch removed)
		// (50q) Outside the settings macro too. AONoiseOnTracedGrid "Broad Term: Noise on the Traced Pixels' Own Grid" (RT Ambient Occlusion >
		// Advanced): with a Half or One-in-four broad ray rate the ray-direction noise (IGN) is evaluated on the traced lattice's own dense
		// grid instead of the screen pixel (TraceAOCS kFlagNoiseGrid), so the traced pixels' directions do not clump (capture
		// ao-20261128-212309: a coherent blob holding ~9 frames). Every pixel: no effect. Off = 50p exactly.
		static constexpr bool AONoiseOnTracedGrid = true;  // (50r) fixed on (switch removed)
		// (47n) Quality tiers, outside the settings macro. SunShadows false = the sun's "Off" (QualityLevel is kept, so turning the sun
		// back on returns to its tier). PointQuality / AOQuality: 0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom; their Custom values are
		// the older keys (PointLightsPerPixel, -PerPixelInterior, -MaxSources, -Distance, -AlphaOutdoors; AODetailRays, AODistance,
		// AOHalfResFar, AOFullResFilter, AOTemporalV2, AOSmoothNormals). Their "Off" = PointLights / AO false.
		bool SunShadows = true;
		int PointQuality = 2;  // High (the 46b-47m defaults)
		int AOQuality = 1;     // Medium
		// (47n) RTAO ghosting: "RTAO: Tight History Near Moving Things" (AODynamicFlag): pixels whose AO rays hit a character or a moving
		// object (this frame or last) keep at most 1 frame of Temporal v2 history and a tight 3x3 clamp.
		static constexpr bool AODynamicFlag = true;  // (48o) fixed (no switch, key ignored)
		// (53c) "Steady Detail AO on Characters" (RT Ambient Occlusion > Advanced; AOSteadyDetail, the A/B main switch; off = 53b exactly) and
		// its two parts: AOSteadyOwnBody "Own Body Is Not a Moving Occluder" (TraceAOCS kFlagOwnNotDynamic: a character pixel's rays blocked by
		// its own body do not set the moving-occluder flag) and AOSteadyNearHits "Only Near Hits Shorten the Detail History" (TraceAOCS
		// kFlagNearDynamic + RTAOCommon kFlagDetailNearDynamic: the detail term's tight history only for a moving occluder nearer than the
		// detail length; the broad term keeps the flag of any range). Outside the settings macro (read / written in Load / SaveSettings).
		bool AOSteadyDetail = true;
		bool AOSteadyOwnBody = true;
		bool AOSteadyNearHits = true;
		// (49a) "RT Specular Occlusion" (S1): the RTAO rays also record a bent normal; the deferred composite intersects its visibility cone
		// with the reflection cone instead of the scalar (Lagarde) specular AO. Off = the 48n composite exactly (its RT_SPECOCC define off).
		bool AOSpecOcc = true;
		float AOSpecOccStrength = 1.0f;  // 0 = the scalar specular AO, 1 = the cone result where it is trusted
		// (49b) "Particles Use RT Shadows": lit effects (smoke, dust, mist sheets) take the volumetric fog's ray-traced visibility (sun and the four
		// strongest traced point-light sources per froxel; shadow-casting engine lights then light them too). Needs the volumetric fog's near grid.
		// (50b) Point Light Shadows > Denoiser (PointDenoiserMode) and each page's last choice other than DLSS RR (DLSS RR is one choice for both
		// pages: OnDenoiserPicked). PointBlueNoise "Blue-Noise Sampling": the point rays' disc samples from the spatiotemporal blue noise
		// (TracePointLightsCS kFlagBlueNoise). Outside the settings macro (read / written in Load / SaveSettings).
		int PointDenoiser = kPointV2;
		int PointDenoiserNonRR = kPointV2;
		int SunDenoiserNonRR = static_cast<int>(DenoiserMode::Penumbra);
		static constexpr bool PointBlueNoise = true;  // (53b) fixed on (switch removed, key ignored)
		// (50e) PointV2CleanHistory "Moving Characters: Clean Shadow History" for Penumbra v2 (PointDenoiseV2CS PL_CLEAN: 48m's moving-
		// receiver handling fitted to v2; off: the 50d shader exactly). PointRRWhiteNoise "RR: White-Noise Sampling": on the DLSS RR route the
		// point rays' disc samples from an independent per pixel / frame / slot / source hash (TracePointLightsCS kFlagWhiteNoise) instead
		// of the blue noise; the other denoisers unchanged. Outside the settings macro.
		static constexpr bool PointV2CleanHistory = true;  // (53b) fixed on (switch removed, key ignored)
		// (50g) PointV2PreciseMatch "Penumbra v2: Precise Surface Match" (PointDenoiseV2CS PL_MATCH: last frame's result taken only from the
		// same surface, history length by the matching share, moving receivers keep accumulating, uncovered background not "moving";
		// off: the 50f shaders exactly). Outside the settings macro.
		static constexpr bool PointV2PreciseMatch = true;  // (53b) fixed on (switch removed, key ignored)
		// (50i) Penumbra v2: History Clamp From Filtered Neighbourhood (PL_STAB: spatial pass, then PointDenoiseV2StabCS clamps the history to the
		// 5x5 moments of the filtered result, NRD SIGMA_TemporalStabilization) and Short-History Fill (PointDenoiseV2FixCS: NRD RELAX / REBLUR
		// HistoryFix + RELAX anti-firefly for slots with history length <= 3). Off: the 50h passes exactly. Outside the settings macro.
		static constexpr bool PointV2FilteredClamp = true;  // (50p) fixed on (switch removed)
		// (50k) default off: the corrected replay showed white edges on fast turns. (53b) Switch removed: fixed at the user's value, on (key ignored).
		static constexpr bool PointV2ShortHistoryFill = true;
		// (50k) "Window Beams: No Soft Hand-Off" (TracePointLightsCS kFlagBeamNoSoftCut): window-beam slots keep their full shadow at their cut.
		static constexpr bool PointBeamNoSoftCut = true;  // (50p) fixed on (switch removed)
		// (50l) RTPLS long-standing bugs, one switch per confirmed cause (off = 50k exactly):
		//   PointSteadyRange        "Steady Light Range" (PointLights Config::steadyRange; flicker of candle-lit areas)
		//   PointStickySameSurface  "Stable Light Choice: Same Surface Only" (TracePointLightsCS kFlagStickySameSurface + the previous depth copy;
		//                           shadows missing for a moment after a fast turn); (50n) default on
		//   PointKeepThroughTurns   "Keep Light Choice Through Turns" (PointLights Config::keepThroughTurns; same bug)
		// (50n) "Weak-Light Cut: Hysteresis at the Floor" (PointFloorHysteresis) deleted (no visible effect).
		// (50p) All three removed (superseded by Steady Light Selection / Memoryless Per-Pixel Choice, both fixed on); their keys are ignored.
		// (50n) RTPLS light selection redesign, three independent switches (research-rtpls-light-selection-2026-11 options 1 - 3):
		//   PointSteadySelection   "Steady Light Selection (CPU)" (PointLights Config::steadySelection): time-based steady light data (flicker
		//                          ceiling), memoryless admission (no 80 % cuts, no Keep Through Turns), no frustum culling of the table
		//   PointMemorylessChoice  "Memoryless Per-Pixel Choice (GPU)" (TracePointLightsCS kFlagMemoryless): no sticky rank bonus / half cuts,
		//                          the sun gate from a filtered sun visibility
		//   PointRemainderRay      "Remainder Ray (Ratio Estimator)" (TracePointLightsCS kFlagRemainder + PointRemainderCS + Lighting t44): one
		//                          more ray per pixel for the lights without a slot there (Heitz et al. 2018)
		static constexpr bool PointSteadySelection = true;   // (50p) fixed on (switch removed)
		static constexpr bool PointMemorylessChoice = true;  // (50p) fixed on (switch removed)
		static constexpr bool PointRemainderRay = true;  // (50r) fixed on (switch removed)
		// (50o) "Light Merge Distance" (PointLights Config::remainderMergeDistance, 0 - 64 units): while the remainder ray runs (always since
		// 50r, unless its creation failed this session), lights merge into one shadow source only within this distance, without history, a
		// merged group casting as an area light. Without the remainder ray: the 64-unit membership merge. Outside the settings macro.
		float PointRemainderMergeDistance = 16.0f;
		// (50p) "Characters: Keep Shadows While Rebuilding" (Objects in Ray Tracing > Characters; Backend::SetSkinKeep, Characters::SetRankHysteresis):
		// F1 a character whose merged BLAS must be rebuilt (its parts changed) but cannot be this frame (build budget / cap, pool allocation) keeps
		// its last built BLAS in the TLAS (new parts stay in the shadow map until built; a removed part lingers at most kSkinHoldMaxFrames
		// frames, then the build is forced); F2 changed part lists are built before periodic rebuilds, which never take the guaranteed slot
		// while one waits; F4 the 16-character cap ranks tracked characters at kRankHysteresis x their distance. Off: exactly 50o.
		// Outside the settings macro.
		static constexpr bool CharactersKeepWhileRebuilding = true;  // (50r) fixed on (switch removed)
		// (50i) NRD SIGMA input fixes (Sun Shadows > Denoiser = NRD SIGMA): the character ray reports the nearest character blocker (closest
		// hit); back-facing (depth normal) pixels of unreliable-normal surfaces take the trace's own result. Off: the 50h inputs exactly.
		static constexpr bool SigmaNearestCharacter = true;  // (50p) fixed on (switch removed)
		static constexpr bool SigmaThinBackFacing = true;    // (50p) fixed on (switch removed)
		static constexpr bool PointRRWhiteNoise = true;  // (53b) fixed on (switch removed, key ignored)
		bool ParticlesRTShadows = true;
		// (50a) "Smooth Shadows on Smoke and Water Sheets": lit effects interpolate the point-light visibility between the fog grid's cells
		// and the opaque surface behind them (Effect.hlsl RTFogVis::SmoothVisibility) instead of the nearest cell (49b: 16-px blocks).
		// Outside the settings macro (read / written in Load / SaveSettings).
		static constexpr bool ParticlesSmoothSheets = true;  // (53b) fixed on (switch removed, key ignored)
		// (49c) "Loading Screens" (replaces 49b's Hitch Fixes): the master "Finish Loading Work Behind the Loading Screen" and its three parts.
		// LoadPrepareArrival "Prepare When Arriving": at the teleport's end (PositionPlayer finish, main thread, the game's loading screen still up)
		// the destination is captured and built before the loading screen closes (at most 3 s). LoadThreadCopies "Use the Loading Screen's Thread
		// for GPU Copies": meanwhile the thread presenting the loading screen makes the cut-out texture copies and the grass uploads (D3D11).
		// ReserveUpFront "Reserve Shaders and Memory Up Front": 49b D (point-denoiser wide variants at the main menu, slot 4 - 5 kept), E (alpha
		// record buffers at full size); (49h) F (Advanced Skin remembers missing skin-mod textures) is always on now. Master off = 48o / 49a.
		// (50b) The master moved to the main page's Diagnostics (kill switch); its three parts are retired, fixed on (keys ignored).
		static constexpr bool LoadFinish = true;  // (53b) fixed on (the kill switch removed, key ignored)
		static constexpr bool LoadPrepareArrival = true;
		static constexpr bool LoadThreadCopies = true;
		static constexpr bool ReserveUpFront = true;
		// (47l) Outside the settings macro too. FoliageSway "Sway in RT Shadows" (under Foliage): with Foliage ray traced / Both, tree-
		// animated leaves, bushes and branches are traced with the game's wind (a wind BLAS per mesh, posed and refit every frame).
		// Off = 47k (frozen at their rest pose). No effect with Foliage = Shadow map.
		bool FoliageSway = true;
		// (47q) Outside the settings macro. SunSize "Shadow Edge Softness (sun size)": the sun's cone (degrees, half angle), a look slider
		// outside the tiers and Custom (0.27 = the real sun). Saved before 47q (no key): the cone the tier in effect had (High / Ultra 0.5,
		// the others 0.27, Custom its CustomSunCone), so nothing changes on screen.
		float SunSize = 0.27f;
		// (47q) The sun's Custom tier: NPCs beyond this distance (units, camera to actor) are traced with their merged body only (no physics
		// parts, hair, cut-out parts; those keep the engine cascades) and refit every other frame. 0 = no limit (all parts, every frame).
		float CustomNpcFullDistance = 3150.0f;
		// (47q) Foliage sway: "Keep Leaves Moving on Long Frames". The game itself stops advancing the tree-leaf animation timers on any frame
		// of 35 ms or more (under ~28.6 real fps, typical with frame generation): leaves on screen and their RT shadow freeze until the
		// frames get shorter. On: for the swaying plants in reach, the frozen timers are advanced as the game would (each plant's own
		// learned rate), before anything is drawn, so leaves, their shadow maps and the RT shadow keep moving. Off: as the game.
		static constexpr bool FoliageKeepMoving = true;  // (48o) fixed (no switch, key ignored)
		// (47r) Outside the settings macro. Each on by default; off = 47q exactly.
		// AOPostTracedOnly "RTAO: Filter Only Where Traced": the RTAO filter / history passes skip the 8x8 tiles that are far from every
		// traced pixel (sky, beyond the fade end, outside the traced area; a tile mask with the reach each pass needs), and the
		// history pass works in 16x16 groups. The traced pixels get exactly the 47q values.
		static constexpr bool AOPostTracedOnly = true;  // (48o) fixed (no switch, key ignored)
		// SunCombineTiles "Sun: Fast Path for Uniform Tiles": Combine skips the per-pixel statistics where the denoiser's 5x5 tiles are
		// all fully lit or all fully shadowed (Penumbra denoiser only). Exact.
		static constexpr bool SunCombineTiles = true;  // (48o) fixed (no switch, key ignored)
		// SSSTileMask "Screen Space Shadows: Tile Mask for RT Casters": the contact-shadow pass reads a per-tile summary of the traced-
		// caster mask (all traced / none traced) and the per-pixel mask only in mixed tiles. Exact.
		static constexpr bool SSSTileMask = true;  // (48o) fixed (no switch, key ignored)
		// PointProbeShareAll "Point Lights: Reuse the Sun's Surface Probe Everywhere": the point pass's non-alpha variant (Low / Medium
		// outdoors) reuses the sun's probe too where it means the same (no hit, or a hit on a forced-opaque instance). Exact.
		static constexpr bool PointProbeShareAll = true;  // (48o) fixed (no switch, key ignored)
		// FoliageLearnAnyFrame "Keep Leaves Moving: Learn on Any Frame": a plant's leaf rate is learned from every advance the game
		// makes (any frame time), and a plant that never learned uses the rate shared by the others once they agree. Off = 47q.
		static constexpr bool FoliageLearnAnyFrame = true;  // (48o) fixed (no switch, key ignored)
		// (47u) Outside the settings macro. Each off = 47t exactly (for these paths the same as 47r; 47v removed 47s / 47t).
		// SunTraceEarly "RT: Start Sun Trace Earlier": RTAO's normal prep no longer runs between the depth prepass and the signal the sun
		// trace waits for, but right behind it (beside the traces), reading last frame's depth from its own copy. Exact.
		static constexpr bool SunTraceEarly = true;  // (48o) fixed (no switch, key ignored)
		// SkipIrrelevantUpdates "RT: Skip Updates That Cannot Affect the Image": swaying plants and NPCs whose (swaying / posed) bounds no
		// ray of the frame can reach (outside the view extruded toward the sun, the point lights' reach and the near rays) are not posed /
		// refit; checked again against the frame's exact rays before the trace (anything reachable is refit that same frame first).
		static constexpr bool SkipIrrelevantUpdates = true;  // (48o) fixed (no switch, key ignored)
		// SpatialStaticChunks "RT: Spatial Static Chunks": a captured cell's statics are packed into their 131k-triangle chunks in spatial
		// (Morton) order instead of reference order, and outdoors one- and two-sided shapes share chunks (no ray there culls faces).
		// A change re-captures the scene. Default from the offline traversal test (47u as built).
		static constexpr bool SpatialStaticChunks = false;  // (48o) fixed off (no switch, key ignored)
		// (47x) Outside the settings macro. Jagged point-light shadows on characters; each on by default, off = 47w exactly.
		// PointSmoothEdges "Smoother Shadow Edges": PointDenoiseCS's wide pass takes 12 Poisson-disc taps per slot at that slot's own
		// penumbra radius, rotated per pixel and per frame (47w: one fixed 5x5 grid whose step came from the largest radius of the 4 slots).
		// PointCurvedRanking "Trace Lights on Curved Surfaces Reliably": TracePointLightsCS ranks the lights with a normal fitted over 1-
		// and 2-pixel neighbours and a wrapped facing term (N.L > -0.4), so faceted skin / hair pixels whose depth normal turns just away
		// still trace the lights their shading normal is lit by. The 47w coverage count takes the same contribution.
		static constexpr bool PointCurvedRanking = true;  // (48o) fixed (no switch, key ignored)
		// PointCloseContact "Close-Contact Shadows on Characters": the point lights' character ray starts 2 units out instead of 6 (6 kept
		// where the light grazes or faces away from the depth normal: the terminator). The sun's character ray is unchanged.
		// (49h) Re-exposed (Point Light Shadows > Point Lights > Advanced), default on (= 48o-49g). Off: the 6-unit start, as the sun.
		static constexpr bool PointCloseContact = true;  // (50b) retired, fixed on (key ignored)
		// (49i) Outside the settings macro (keys PointSmoothHardEdges / PointSteadyEdges), Point Light Shadows > Point Lights > Advanced, each
		// default on, off = 49h. PointDenoiseCS (PL_FIX variant, Stable Penumbra's slots, not on a moving receiver), on pixels whose 3x3
		// disagrees or whose history is partial:
		// PointSmoothHardEdges "Smooth Hard Edges": a sharp edge (penumbra formula <= 2.5 px) in the 5x5 -> the fixed 5x5 Gaussian (sigma 1 px)
		// instead of the rotated 2-px Poisson disc.
		// PointSteadyEdges "Steady Edges": the history clamp on edge pixels = the 5x5 Gaussian mean +- max(2 sigma, 0.25), static weight 0.1.
		// (50b) Both retired, fixed on (keys ignored); they act in the old Penumbra denoiser only (Penumbra v2 has its own rules).
		// (49m) Outside the settings macro, Point Light Shadows > Point Lights > Advanced (TracePointLightsCS; each "old" choice = 49j exactly):
		// PointDarkSideTest "Dark Side Test": 0 Off (no test, as before 48k), 1 Original (48k: blocked without a ray where the 1- / 2-pixel
		// depth normal faces away, N.L <= 0), 2 Tolerant (default: the mean of the 1- to 8-pixel fits, blocked only below N.L = -margin, the
		// margin growing with the fits' spread; kFlagDarkTolerant).
		static constexpr int PointDarkSideTest = 2;  // (50b) retired, fixed Tolerant (key ignored)
		// PointGrazingOffset "Grazing-Angle Offset": the scene ray starts up to 2x farther out where the light grazes the surface, and the
		// close-contact character ray's TMin is 2 / N.L (within 2 .. 6) instead of the 47x ramp (kFlagGrazeOffset).
		static constexpr bool PointGrazingOffset = true;  // (50b) retired, fixed on (key ignored)
		// PointEdgeRays "Smooth Shadow Edges (extra rays)": slots 0 - 3 whose ray disagrees with a neighbour's trace 3 more rays from sub-pixel
		// positions and store the lit fraction (kFlagEdgeRays; the denoiser reads the fractional encoding).
		// (50b) Retired and deleted (the trace's edge-ray loop is gone); the key is ignored.
		// PointSoftCut "Soft Hand-Off for Weak Lights": a light traced just above its cut has its shadow faded in up to 1.5x the cut, so the
		// edge between traced and untraced pixels of that light is not a hard line (kFlagSoftCut; fractional encoding).
		static constexpr bool PointSoftCut = true;  // (50b) retired, fixed on (key ignored)
		// (49m) CharRefreshShapes "Refresh Changed Character Shapes" (Objects in Ray Tracing > Characters): on each full scan a sparse sample
		// of a skinned / face shape's vertex positions is compared with the one it was captured with; a change (an in-place body morph, a
		// face expression) re-captures it, at most every Characters::kRefreshMinFrames per shape and one shape per frame.
		static constexpr bool CharRefreshShapes = true;  // (50b) retired, fixed on (key ignored)
		// (49h) HairFaintStrands "Hair: Ignore Faint Strands in RT" (Objects in Ray Tracing > Characters > Hair): hair cards keep alpha >= 0.5
		// in the trace (their faint fringe made a solid board), and every kGreater alpha test (characters and cut-out objects) keeps alpha >
		// threshold instead of >= threshold. A change re-captures characters and the scene.
		static constexpr bool HairFaintStrands = true;  // (50b) retired, fixed on (key ignored)
		// (47y) Outside the settings macro. Grainy RT shadows on moving characters; each on by default, off = 47x exactly.
		// MovingKeepHistory "Moving Characters: Keep Shadow History" (sun and point lights): where the camera-only reprojection finds no
		// valid history (a moving surface), the denoisers also try last frame's motion vectors at constant velocity (the trace runs
		// before this frame's G-buffer), accepted only where the stored history distance matches. Clamp and character cap kept.
		static constexpr bool MovingKeepHistory = true;  // (48o) fixed (no switch, key ignored)
		// MovingSmoothNoHistory "Moving Characters: Smooth When No History" (sun and point lights): pixels still without history are
		// smoothed a little instead of showing one frame's raw rays (point: every slot at least 2.5 px, the Poisson taps not rotated per
		// frame there; sun: a 5x5 plane-weighted mean of this frame's spatial result blended in).
		static constexpr bool MovingSmoothNoHistory = true;  // (48o) fixed (no switch, key ignored)
		// SunSmoothTileRadius "Smooth Blur Width Between Tiles" (Penumbra denoiser): the per-8x8-tile penumbra radius is interpolated per
		// pixel between the neighbouring tile centres (never below half its own tile's), so the blur width has no tile blocks.
		static constexpr bool SunSmoothTileRadius = true;  // (48o) fixed (no switch, key ignored)
		// (47z) Outside the settings macro. Each on by default, off = 47y exactly.
		// KeepBuildingsInSunMap "Keep Buildings in the Game's Sun Shadow Map" (Sun Shadows > Advanced): the large casters the ray tracer
		// covers (statics, landscape, doors, movable statics, non-foliage cut-outs; bound radius >= 128) are drawn into a second copy of
		// the two near sun cascades instead of being left out; the forward readers (glass, blended arches and banners, particles, water,
		// fog) sample the merge of both, the engine's shadow mask (every opaque surface) keeps the cascades without them (CasterFilter.h).
		static constexpr bool KeepBuildingsInSunMap = true;  // (48o) fixed (no switch, key ignored)
		// PointBeamRange "Window Beams: Respect Their Range" (Point Light Shadows > Advanced): a window beam ranks 0 past its radius (the
		// engine's spot lights nothing there; the per-tile sphere test already used that radius) and does not count in the share cut's
		// total (a full-strength beam no longer pushes the other lights of the pixel under the minimum share).
		static constexpr bool PointBeamRange = true;  // (48o) fixed (no switch, key ignored)
		// PointStickyReproject "Stable Light Choice When the Camera Moves" (Point Light Shadows > Advanced): the sticky selection reads
		// last frame's traced lights where this surface was last frame (camera reprojection into a copy of last frame's PLIdx), not at
		// the same screen pixel.
		static constexpr bool PointStickyReproject = true;  // (48o) fixed (no switch, key ignored)
		// (48a) Outside the settings macro. PointBeamSmooth "Window Beams: Smooth Edges" (Point Lights > Indoors, under Window Beam Softness):
		// soft window-beam slots get their own denoiser path (wide pass wherever the penumbra can be, radius up to 24 px, clamp to the
		// filtered mean +- 2 sigma, more history for static beams, tighter plane test) and the trace samples their disc with a static
		// pattern stepped along R2 per frame (not the denoiser's sliding IGN), a beam ray into its own surface counting as blocked.
		// Off = 47z exactly.
		static constexpr bool PointBeamSmooth = true;  // (48o) fixed (no switch, key ignored)
		// (48c) Outside the settings macro. Each on by default, off = 48b exactly.
		// PointStickyJitterFix "Stable Light Choice: Jitter Fix" (Point Light Shadows > Advanced, under Stable Light Choice When the Camera
		// Moves): the reprojection takes the upscaler's jitter of both frames out (last frame's jittered view-projection, shifted by this
		// frame's jitter minus last frame's), so a still camera reads last frame's lights at the same pixel (48b: up to 1 px off, about 40 %
		// of the frames a neighbour's lights: the light choice between two similar lights crawled).
		static constexpr bool PointStickyJitterFix = true;  // (48o) fixed (no switch, key ignored)
		// PointExtraSlots "Extra Lights Where Crowded" (Point Light Shadows > Advanced, under the lights-per-pixel controls): with fewer than
		// 6 lights per pixel the trace still ranks the top 6 and traces ranks K..5 where that light holds at least 7 % of the pixel's point
		// light (3.5 % where it was traced there last frame), into slots K..5 (4 - 5: the 48a slot textures, kept while such pixels exist).
		// (53q) A saved switch again (default on; off: no extra ranks, no slot 4 - 5 textures for them).
		bool PointExtraSlots = true;
		// (53s) "Extra Lights: Skip Where Unused" (under Extra Lights Where Crowded; off = 53r): with K <= 4 the Penumbra v2 denoiser (and its
		// temporal stabilisation) skips this frame's slot 4 - 5 reads in tiles with no slot 4 - 5 source within 32 px (PointWideTilesCS mask:
		// the same result, bit for bit; nothing to hold or fade in).
		// (S3.2) Removed (s32-definitions S32.2; keys ignored on load, dropped on save): PointExtraTileSkip, PointV2FastPath, PointV2StabSkip,
		// PointV2RegSweep, PointV2RemShared (fixed on); PointV2FastPlane, PointV2HistScale, PointV2Stab3x3, PointV2HalfWide, PointV2LiteFix (fixed
		// off). Penumbra v2 is one chain (PointV2Plan.h). The notes below are their history.
		// (53aa) "Penumbra v2: Fast Path" (Point Light Shadows > Advanced; off = 53w exactly): with History Clamp From Filtered Neighbourhood
		// and Short-History Fill both running, the Penumbra v2 chain runs PointTapPackCS -> PointDenoiseV2FastCS -> PointDenoiseV2StabCS
		// (PL_LDS) -> PointDenoiseV2FixCS (PL_NOCOPY): the same result bit for bit (offline replay of captured frames), faster.
		// "Penumbra v2: Fast Plane Test" (under it, default off): PL_HPLANE, the spatial taps' plane distance from the clip-space depth
		// (not exact: about 0.01 % of the values differ, by at most about 0.26).
		// (53ah) Under the Fast Path (Point Light Shadows > Point Lights > Advanced; all off = 53ae exactly):
		//   PointV2CountWork "Penumbra v2: Count Filter Work" (PL_COUNT): per-frame probe / wide-pass / Fix counts (Diagnostics line, F7); (S3.2 C6) removed
		//   PointV2TileClass "Penumbra v2: Tile Classification" (PL_TILECLASS + PointTileClassCS): per 8 x 8 tile and source the probe's
		//     answer; tiles whose samples within 32 px are all lit or all blocked skip the wide pass (same result there);
		//   PointV2HistScale "Penumbra v2: History-Scaled Wide Pass" (PL_HISTSCALE): converged slots with a partial history skip the wide pass
		//     where the history agrees with the 3x3, else fewer taps on a smaller disc;
		//   PointV2Entry "Penumbra v2: Entry Without Double Work" (PL_ENTRY + PL_TILEROT): slots the Fix pass rebuilds get no wide pass; one
		//     tap rotation per 8 x 8 block.
		bool PointV2TileClass = true;
		bool PointV2Entry = true;
		// (53ak) Under the Fast Path as well (all off = 53ah exactly; measured offline, tools\plreplay plsoft):
		//   PointV2StabSkip "Penumbra v2: Skip Temporal Sweep Without History" (PL_STABSKIP): the Stab pass's 5x5 sweep only where a slot has a
		//     history (same result; a camera cut or a new light: about -0.2 ms at 1080p);
		//   PointV2Stab3x3 "Penumbra v2: 3x3 Temporal Neighbourhood" (PL_STAB3X3, NRD SIGMA_5X5_TEMPORAL_KERNEL = 0): not exact; about
		//     -0.27 ms at 1080p, +4 % frame-to-frame flicker on a soft fill: default off;
		//   PointV2FixPerf "Penumbra v2: History Fix Performance Mode" (PL_FIXPERF, REBLUR_PERFORMANCE_MODE's anti-firefly radius 3 and
		//     REBLUR_HistoryFix's 5x5 without corners): not exact, no measured loss;
		//   PointV2RemShared "Penumbra v2: Shared-Memory Remainder" (REM_LDS): the Remainder Ray's temporal pass reads its 5x5 from shared
		//     memory (same result).
		bool PointV2FixPerf = true;
		// (53an) Under the Fast Path as well. PointV2AntiLag "Penumbra v2: Anti-Lag" (PL_ANTILAG): the Stab pass's history clamp 1.5 sigma
		// (was SIGMA's 3) without SIGMA's "street magic" pull-back, as the Remainder Ray's temporal pass (Karis 2014). A moving character's
		// shadow edge: lag -33 % (moving blocker) / -71 % (moving receiver), error to truth -11 .. -27 %, flicker +3 % (still) / +6.5 %
		// (moving camera) on soft fills (tools\plreplay plsoft --motion). Off: the 53ak shaders exactly.
		bool PointV2AntiLag = true;
		// (53ax) PointV2FollowOpening "Penumbra v2: Follow Opening Softness" (both v2 paths; runtime flag kPLFlagFollowOpening): soft window-beam
		//   slots take the spatial kernel of their physical penumbra (blocker distance x 2 x the opening's tan, per sample since 53am) instead of the
		//   converged cap kPointMaxFilterRadius; taps >= kMidTaps past the cap, the probe at kProbeRadiusYoung, the 53ah shrink from that radius.
		//   Off: 53aw.
		bool PointV2FollowOpening = true;
		// (53at) Under the Fast Path as well. PointV2HalfWide "Penumbra v2: Half-Resolution Wide Filter" (PL_WIDEMIP + PointWideMipCS): the wide
		// pass of slots 0 - 3 reads 2 x 2 block means (same source, same surface) where its radius is at least 4 px, with half the taps. Measured
		// (tools\plreplay plsoft): soft fills error to truth -7 .. -25 %, flicker -2 .. -22 %, -0.1 .. -0.24 ms at 1080p; synthetic moving shadow
		// edges error +0.8 .. +3.3 %: default off (A/B). Off: the 53aq shaders exactly.
		// (53au) Under the Fast Path as well. PointV2RegSweep "Penumbra v2: Register Sweeps" (PL_STABREG + PL_FIXREG): the Stab pass's 5x5
		// moments and the Fix pass's anti-firefly sweep keep their per-slot sums in vector registers instead of float[6] arrays (which fxc
		// places in local memory). The same result bit for bit (tools\plreplay plsoft); measured at 1080p: Stab -0.12 ms, Fix -0.035 ms
		// (moving) / -0.2 ms (camera cut, new light). Off: the 53as shaders exactly.
		// (53av) Under the Fast Path as well. PointV2LiteFix "Penumbra v2: Light Rebuild" (PL_FIXLITE): the Fix pass (pixels with 1 - 3 frames
		// of history: camera cuts, new lights, moving things) sweeps a 5 x 5 anti-firefly ring instead of 7 x 7, and one-frame slots rebuild
		// from a 3 x 3 grid at NRD's stride instead of 5 x 5 (REBLUR_HistoryFix's footprint with fewer taps). Not exact (see the GUIDE numbers in
		// PointDenoiseV2FixCS.hlsl's header): default off, for A/B. Off: the 53au shaders exactly.
		// (53aw) Under the Fast Path as well. PointV2RingFix "Penumbra v2: Smaller Sparkle Check" (PL_FIXRING): Light Rebuild's first half
		// alone, the 5 x 5 anti-firefly ring on every rebuilt pixel (REBLUR's ring at radius 2). Measured (tools\plreplay plsoft, 1080p, vs
		// 53au, all suites): error to truth unchanged to -2.4 % (moving receiver), flicker <= +0.06 %, contact edges MAD <= 0.18 / 255;
		// Fix -0.32 ms on a camera cut, -0.31 a torch, -0.30 a light entering, -0.06 moving. Default on (no measured loss). Light Rebuild on
		// includes it. Both off: the 53au shaders exactly.
		bool PointV2RingFix = true;
		// (S3.2 C8) PointNoise*, PointSmoothEdges, PointSmoothHardEdges, PointSteadyEdges and PointMovingCleanHistory (fixed constants read only by
		// the deleted Penumbra v1) removed; their notes stay as history.
		// (48k) Outside the settings macro. PointNoiseFix "Point Lights: Noise Fix" (Point Light Shadows > Point Lights > Advanced, after
		// Close-Contact Shadows on Characters): the master switch of four parts, each on by default; master off = 48j exactly.
		//   PointNoiseDecorrelate "Decorrelated Sampling": every slot's emitter-disc sample is the 48a beam pattern (a static per-pixel
		//     pattern stepped along R2 per frame, not IGN), and the denoiser rotates its taps with an independent hash (not the IGN the
		//     trace sampled with: the filter never decorrelated, a regular dotted lattice).
		//   PointNoiseStable "Stable Penumbra": the 48a beam denoise path for every point slot (wide pass also where the history is
		//     partial, at least 2 px, history clamp to the filtered mean +- 2 sigma, this frame weighs 0.1 for static lights).
		//   PointNoiseCloseBlur "Close Blockers: Minimum Blur": a disagreeing 3x3 with a very close blocker (hair on a face, contact
		//     shadows) is filtered at least 3 px wide (the penumbra formula gave 1 px: 3x3 + history only, halftone specks).
		//   PointNoiseDarkSide "Consistent Dark Side": a ray toward a point light from a traced surface whose smoothed normal faces away
		//     from it counts as blocked at once (as the 48a beam rays do): no random escapes along the shading terminator.
		// (48m) PointMovingCleanHistory "Moving Characters: Clean Shadow History" (Point Lights > Advanced, right above the Noise Fix master,
		// independent of it; replaces 48l's Fast Shadow History, JSON "PointNoiseFastHistory" read as a fallback). PointDenoiseCS PL_CLEAN on
		// every path (46b, window beams, Stable Penumbra): a moving receiver (last frame's motion vectors disagree with the camera
		// reprojection) takes only the motion-vector history (strict distance test; none otherwise), clamps it to the 3x3 exactly where that
		// agrees, weighs this frame at least 0.5, filters at most 3 px with a strict plane test, no partial-history wide pass; a static
		// receiver under a moving caster drops a history far from this frame's 3x3 mean. The motion vectors are bound for it whatever
		// MovingKeepHistory says. Off: 48k exactly (48j with the Noise Fix master off too).
		// (48a) Outside the settings macro. RT reflections step 1 ((48i) Ray Tracing > Reflections page): ReflectionsMode 0 Off (47z
		// exactly: no terrain, no textures, no dispatch), 1 Trace Only (reflection rays in the RTAO batch, no shading, debug views and F7
		// only; needs RTAO). ReflectionsTerrain "Terrain in RT Scene (reflections only)": with the rays on, the landscape of the captured
		// cells is in the TLAS under its own instance mask, which no shadow or AO ray includes.
		int ReflectionsMode = 2;  // (53f) default Gap Fill (48a-53e: 0)
		bool ReflectionsTerrain = true;
		// (48d) ReflectionsMode 2 Gap Fill: the SSRT specular ray march uses the hit record where SSR found nothing (RTAO no longer needed:
		// their own list and fence). Which pixels trace: importance g(roughness) x saturate(lum(reflectance) / 0.04), g = 1 - smoothstep(
		// ReflectionsRoughStart, ReflectionsRoughEnd, r) (ReflectionsFullRange: g = 1), stochastic (rolling noise), not past the SSR distance
		// limit unless ReflectionsBeyondSSR (the specular chain then lifts its limit while the gap fill runs). ReflectionsRoughSolid "Rough
		// Rays: Leaves Solid": rough rays treat cut-outs as solid and look less far. ReflectionsBestCandidate: the material from the more
		// confident reprojection candidate. Gap Fill only: ReflectionsLobeCheck (the ray must fit this frame's normal / roughness),
		// ReflectionsCubemapMatch (off-screen hits read the cubemap where its stored position matches), ReflectionsHitDistance (REBLUR gets
		// the real hit distance).
		float ReflectionsRoughStart = 0.30f;
		float ReflectionsRoughEnd = 0.65f;
		bool ReflectionsFullRange = false;
		bool ReflectionsBeyondSSR = false;
		bool ReflectionsRoughSolid = true;
		bool ReflectionsBestCandidate = true;
		bool ReflectionsLobeCheck = true;
		bool ReflectionsCubemapMatch = true;
		bool ReflectionsHitDistance = true;
		// (48e) ReflectionsLoadingPrep "Reflections: Prepare Behind Loading Screens": the terrain BLASes of the destination are made without
		// the 4-cells-per-update limit while a loading screen / the black screen / the warm-up is on, and the hand-off waits for them (as for
		// every other BLAS). Off: as 48d. ReflectionsCubemapWarmUp "Gap Fill: Cubemap Warm-Up Fix": Dynamic Cubemaps is cleared at every
		// loading screen and blends each new capture in by half, so its stored positions / raw colours start near zero and take ~5 captures
		// to reach their value (the position check failed meanwhile); the gap fill divides them by their own coverage (w / alpha, which
		// start at 0 and grow the same way). Converged texels are unchanged (w = alpha = 1). Off: as 48d.
		bool ReflectionsLoadingPrep = true;
		bool ReflectionsCubemapWarmUp = true;
		// (48f) ReflectionsMaterials "Reflections: Capture Materials" (the data half of the material step; nothing in the picture uses it yet): while RT
		// Reflections is not Off, every captured triangle keeps its texcoords, material and face normal (16 bytes, D3D12), every shape / terrain
		// quadrant gets a material and every distinct diffuse texture a 128x128 copy (D3D11, a few per frame), and the reflection rays write a
		// surface record (the RT Albedo view). A change re-captures the scene. Off (or RT Reflections Off): nothing of it, exactly 48e.
		bool ReflectionsMaterials = true;
		// (48g) The shading half. ReflectionsOffscreenColor "Off-screen Hit Color": 0 Cubemap Approx (as 48f), 1 Material (default): Gap Fill's hits
		// off screen take their own shaded colour (ReflectShadeCS: texture x sun / sky / lamps + emissive), fading to the cubemap path where the
		// material data is missing. ReflectionsOffscreenBrightness "Off-screen Hit Brightness" (1.0): scale of that colour (calibration by eye).
		// ReflectionsSunRay "Material Hits: Sun Shadow Ray": the trace casts a sun visibility ray from front-facing hits (off: lit by the sun
		// wherever they face it). ReflectionsShadeLights "Material Hits: Lamps": Light Limit Fix's lights light the hits. ReflectionsCharacterMaterials
		// "Capture Materials: Characters": characters keep their texcoords and material (off: purple in RT Albedo, cubemap path, as 48f).
		int ReflectionsOffscreenColor = 1;
		float ReflectionsOffscreenBrightness = 1.0f;
		bool ReflectionsSunRay = true;
		bool ReflectionsShadeLights = true;
		bool ReflectionsCharacterMaterials = true;
		// (48h) ReflectionsShadeGlow "Material Hits: Glow": the hit's emission as Lighting.hlsl makes it (EmitColor of OwnEmit / External
		// Emittance / glow-map shapes x the glow texture, tinted by the texture); off: 48g's own-emit term exactly. Data is captured either way
		// (instant A/B). ReflectionsPreferBrightCubemap "Off-screen: Prefer Brighter Cubemap": Material mode, where the cubemap position check
		// matches and the cubemap saw that point much brighter than the shading, blend to the cubemap (glows the RT scene cannot represent).
		bool ReflectionsShadeGlow = true;
		bool ReflectionsPreferBrightCubemap = true;
		// (48i) Reflections page "Quality" (0 Low, 1 Medium, 2 High, 3 Ultra, 4 Custom). The fields above stay the live values the renderer
		// reads; picking a preset writes its values into them (ReflectionPresetValues), an edit under Advanced switches to Custom.
		// ReflectionsCustom: the Custom values (kept while a preset is picked; picking Custom brings them back). On load a preset whose
		// values do not match the saved ones shows as Custom; settings saved without the key get the preset they match (else Custom).
		int ReflectionsQuality = 2;
		ReflectionPresetValues ReflectionsCustom{};
		// (53f) RT reflections revived (F11 > Ray Tracing > Reflections): ReflectionsMode 0 Off / 2 Gap Fill (1 Trace Only = Diagnostics).
		// Saved 0 before 53f (forced since 48k) counts as "never chosen" and becomes Gap Fill once (ReflectionsModeChosen marks a later choice).
		// ReflectionsWater "Water": layer (1) of the 53e water reflection chain (mirror rays from last frame's water plane); ReflectionsScreenFirst
		// "Screen First": the screen tracer owns its confident hits, RT fills the rest (off: RT first). ReflectionsCharacters "Characters in
		// Reflections": the character ray. ReflectionsLeavesSeeThrough "Leaves See-through": cut-outs tested against their alpha (off: solid).
		// ReflectionsShowYourself "Show Yourself (first person)": the player in reflections while in first person. ReflectionsWaterHalf "Water:
		// Half Resolution": one water ray per 2x2 of what the water SSR image reads. ReflectionsBandResolve "Band Resolve": the semi-rough band
		// traces at reduced density and every band pixel takes this frame's traced neighbours' rays (off: every selected pixel traces, own ray).
		bool ReflectionsModeChosen = false;
		bool ReflectionsWater = true;
		bool ReflectionsScreenFirst = false;
		bool ReflectionsCharacters = true;
		bool ReflectionsLeavesSeeThrough = true;
		bool ReflectionsShowYourself = false;
		bool ReflectionsWaterHalf = false;
		bool ReflectionsBandResolve = true;
		// (53j) ReflectionsWaterFill "Water: Fill Newly Uncovered Water": TraceReflectCS WaterOrigin and the water SSR pass's record lookup search a
		// wider ring (+-4 / 8 / 16 / 32 px) where last frame had no water (behind moving characters, the leading screen edge). ReflectionsWaterStrict
		// "Water: Strict On-screen Test": WaterRT::Fetch uses the trace's own mirror direction and a one-sided occlusion test (scene in front of the
		// hit by more than 4 u + 0.5 % = hidden: material colour or nothing). Each off = 53i.
		bool ReflectionsWaterFill = true;
		bool ReflectionsWaterStrict = true;
		// (53h) RT reflection fixes (F11 > Ray Tracing > Reflections, one checkbox each, default on; each off = 53g's arithmetic for it):
		// ReflectionsBrightnessFix "Brightness Fix" (ReflectShadeCS: VanillaDiffuseMult on sun / lamps, dirLightMult outdoors only, Lighting's
		// lamp attenuation); ReflectionsOffscreenShadows "Shadows for Off-screen Hits" (Advanced: the sun ray also in Interior Sun cells, one
		// ray to the strongest lamp, gated by its share); ReflectionsAutoBrightness "Automatic Brightness" (Off-screen Hit Brightness x
		// clamp(1 / measured ratio, 0.5, 2)); ReflectionsSmoothing "RT Smoothing" (land: spatial pass A + temporal pass B before the march);
		// ReflectionsFireflyClamp "Firefly Clamp"; ReflectionsStableHitDistance "Stable Hit Distance for NRD".
		bool ReflectionsBrightnessFix = true;
		bool ReflectionsOffscreenShadows = true;
		bool ReflectionsAutoBrightness = true;
		bool ReflectionsSmoothing = true;
		bool ReflectionsFireflyClamp = true;
		bool ReflectionsStableHitDistance = true;
		// (53k) Cheaper, steadier RT reflections (each off = 53j for that item):
		// ReflectionsLampsNearest16 "Lamps in Reflections: Nearest 16 Only" (Advanced, under Shadows for Off-screen Hits): TraceReflectCS's
		//   strongest-lamp search and ReflectShadeCS's lamp loop see at most the 16 lamps nearest the camera, both skip hits outside every lamp's
		//   reach, the shading drops lamps below 0.5 % of the hit's other light. ReflectionsSkipScreenHits "Shading: Skip Hits Seen on Screen"
		//   (Advanced): ReflectShadeCS leaves out hits every consumer takes from the screen. ReflectionsKeepMaterials "Keep Materials When
		//   Characters Refresh" (Advanced): a content-only re-capture keeps the shape's material and attribute range. ReflectionsOneFrameLate
		//   "Reflections One Frame Late" (Advanced, off): land Gap Fill reads last frame's record, reprojected (no wait). ReflectionsSpreadPhases
		//   "Band Resolve: Spread Phases": the one-per-2x2 class rotates with a per-block offset (16 phases) instead of in lockstep.
		//   ReflectionsAttrCap "Attribute Buffer: Cap at 96 MB" (Advanced).
		bool ReflectionsLampsNearest16 = true;
		bool ReflectionsSkipScreenHits = true;
		bool ReflectionsKeepMaterials = true;
		bool ReflectionsOneFrameLate = false;
		bool ReflectionsSpreadPhases = false;  // (53k) off: the offline sigma check did not pass (see the spec)
		bool ReflectionsAttrCap = true;
		// (53k) CharRefreshInPlace "Character Refresh: Update in Place" (Objects in Ray Tracing > Characters): a content-only refresh (face
		// morphs) re-uploads the rest positions into the shape's own range (same handle and serial: the next skin + refit picks it up, no
		// merged build); a real re-capture drops the old shape from the merged BLAS once the new one is uploaded (one build, not two).
		bool CharRefreshInPlace = true;
		// (54m) CharFaceSync "Characters: Sync Faces Every Frame" (Objects in Ray Tracing > Characters): faces (FaceGen expression / lip-sync
		// morphs) of the player and of NPCs traced with all their parts follow every frame they change (Characters::kFaceSyncVertexBudget).
		// Needs CharRefreshInPlace. Off = 54l.
		bool CharFaceSync = true;
		// (54n E) CharTessHeads "Characters: Smooth Coarse Heads in RT (Phong 1->4)" (Objects in Ray Tracing > Characters): a head / face part
		// whose median edge is over 0.45 u (the 996-vertex vanilla-style heads; High Poly Head is finer and stays as it is) is traced as a
		// Phong-tessellated copy (Boubekeur & Alexa 2008, alpha 3/4; 4 sub-triangles each, normals recomputed). Off = 54m.
		bool CharTessHeads = false;
		// (54o E2b) CharFaceNormals "Characters: Face Normals Follow Expressions": every face part's vertex normals are rebuilt from its own
		// positions with the offline reference's rule (welded, 60 degree crease, area-weighted) at capture and whenever its positions change
		// (Sync Faces Every Frame / Update in Place), so expressions move them; smoothed heads (CharTessHeads) also weld their Phong copy with
		// the crease. Off = 54n (the capture's normals, welded without a crease, never updated).
		bool CharFaceNormals = true;
		// (53k addendum 3, "RT reflections may be a bit lazy"; each off / at its 53j value = 53j):
		// ReflectionsTraceMissed "Trace Only Where the Screen Missed": land pixels trace only where last frame's SSRT march had no confident
		//   screen hit (its miss mask reprojected by the prep, dilated); a camera cut / resize / no mask traces as 53j for that frame.
		// ReflectionsRoughLeavesSolid25 "Rough Rays: Leaves Solid" (from roughness 0.25, land only; mirrors and water keep the cut-out test).
		// ReflectionsLampsSmoothOnly "Lamps Only on Smooth Surfaces": lamps (and the lamp shadow ray) only for hits of pixels with roughness < 0.3
		//   and water rays; rougher pixels' hits get sun + ambient.
		// ReflectionsRoughLimit "RT Reflection Roughness Limit" (Advanced, 0.50; 53j 0.65): the land fade runs from limit - 0.25 to the limit
		//   (never past the saved Rough Fade Start / End). ReflectionsMaxDistance "RT Reflection Max Distance" (land, 4000 u) and
		//   ReflectionsWaterMaxDistance "Water: RT Max Distance" (16384 u = 53j: water unchanged by default): hits beyond count as no RT answer (range end).
		bool ReflectionsTraceMissed = true;
		bool ReflectionsRoughLeavesSolid25 = true;
		bool ReflectionsLampsSmoothOnly = true;
		float ReflectionsRoughLimit = 0.5f;
		float ReflectionsMaxDistance = 4000.0f;
		float ReflectionsWaterMaxDistance = 16384.0f;  // 53j (water composition unchanged in 53k)
		// (53o) "Shading Matches Screen" (Advanced; the master and its parts, each default on; master off or a part off = 53n for it):
		// ReflectionsMatchPbr "True PBR" (PBR flag per material / landscape layer at capture: a change re-captures; ReflectShadeCS shades them
		//   as Lighting's TRUE_PBR path), ReflectionsMatchAmbient "Ambient as on Screen" (DALC x DALCAmount + IBL diffuse SH x DiffuseIBLScale,
		//   MultiBounceAO), ReflectionsMatchVertexColor "Vertex Colour" (per-instance average, re-captures), ReflectionsMatchGlass "Window
		//   Light Glass" (glass tied to a region takes Window Light's colour), ReflectionsMatchFoliage "Leaves" (alpha-tested sun ray from leaf
		//   cards, light through leaves turned away from the sun), ReflectionsMatchCloud "Cloud Shadows" (one cloud-shadow sample on the sun).
		// ReflectionsRememberColor "Use Remembered Screen Colour" (land march: a trusted cubemap position match wins over the material colour).
		bool ReflectionsMatchScreen = true;
		bool ReflectionsMatchPbr = true;
		bool ReflectionsMatchAmbient = true;
		bool ReflectionsMatchVertexColor = true;
		bool ReflectionsMatchGlass = true;
		bool ReflectionsMatchFoliage = true;
		bool ReflectionsMatchCloud = true;
		bool ReflectionsRememberColor = true;
		// (53p) Part A (Point Light Shadows page; each off = 53o for its item):
		// PointGiveToFires "Lights Without a Visible Flame: Give to Nearby Fires" (RayTracingPointLights::Config::giveToFires).
		// PointWindowFill "Window Fill Lights: Trace Soft", PointWindowFillStrength "Window Fill Shadow Strength" (0 - 1). (53r) Light
		//   Shafts: Soft (PointShaftSoft) deleted; its old json key is ignored. PointOwnRtOnly "Hair and See-through Surfaces: Own RT Shadow
		//   Only" (Lighting.hlsl through Light Limit Fix's strict flags: forward / hair fragments take the traced point / sun visibility only at
		//   their own depth).
		bool PointGiveToFires = true;
		bool PointWindowFill = true;
		float PointWindowFillStrength = 1.0f;
		// (53s) "Window Fills After Candles" / "Window Fill Lights: Only Strong Ones" (under Trace Soft; off = 53r): see
		// RayTracingPointLights::Config::windowFillAfter / windowFillStrong.
		bool PointWindowFillAfter = true;
		bool PointWindowFillStrong = true;
		bool PointOwnRtOnly = true;
		// (53r) "No Patches on Bodies" (Point Light Shadows page; each off = 53q). Both work on character skin pixels only (PrepareCS
		// RT_BODY_MARK marks them in DepthMask from last frame's G-buffer masks: Lighting's SSS + SKIN output, so Subsurface Scattering must
		// be on; no ray, so it holds with Characters = Shadow map too).
		//   PointBodyBeam "Window Light: No Patches on Bodies" (Indoors, under Window Beam Softness): a window-beam / aimed-fill sample is
		//     blocked without a ray only past the smooth (multi-scale) normal's margin, faded in; in the band the ray is traced and the
		//     receiving character's own body ignored where the sample faces away. Static surfaces keep 48a.
		//   PointBodyLamp "Lamp Light: No Patches on Bodies" (Which Lights): the ranking takes the smooth normal with a facing wrap of 1 (the
		//     skin's dark-side light reaches N.L = -1), the engine shadow-map lights and spots rank first and skip the cuts (the same slots on the
		//     whole body: no RT / shadow-map seam), the dark-side samples ignore the receiver's own body.
		bool PointBodyBeam = true;
		bool PointBodyLamp = true;
		// (53am) "Window Beams: Softness From the Opening" (Indoors, under Window Beam Softness; off = 53ai): each window beam's opening (the roof
		// hole / window the light comes through) is found by probe rays when the beam first appears (RayTracing/BeamOpening.h) and its cone
		// per receiver takes the opening's solid angle (the sky seen through it is the emitter); the slider stays the minimum. Beams through
		// cut-out window masks or a fragmented opening keep the slider (their pattern stays crisp); no opening found: the slider.
		bool PointBeamOpening = true;
		// (53t) Characters' RT shadows without the shadow-terminator problem (Point Light Shadows page, under the 53r switches; each needs one
		// of them and works within its scope; each off = 53s). TracePointLightsCS kBody2*, sent as Params.x bits 8+.
		//   PointBodySide "Own Body: Only Outside Hits Shadow" (item 1): an own-body hit blocks by the side of the triangle (outer side = the ray
		//     enters a part from outside: full shadow at any facing; inner side after an entry: ignored) instead of the 53r facing smoothstep.
		//   (53v) PointBodySmooth "Own Body: Smooth-Surface Ray Start" (replaces 53t item 2): the own-body ray starts on the smooth surface lifted
		//     from the receiver probe's triangle by its skinned vertex normals (Hanika 2021), the receiving triangle skipped; own hits count above
		//     that smooth surface only (off = 53u with item 2 off). Needs Characters in the BVH (the character normals buffer).
		//   (53v) PointBodyOnBody "No Shadow Ghost Next to Bodies" (item 6): the body rules only on pixels on a character: the receiver probe at
		//     the pixel (characters in the BVH), PrepareCS's tight mark (no dilation across depth steps, no skin from where a nearer surface stood
		//     last frame) otherwise.
		//   PointBodyNoBack "Window Light on Skin: No Ray-less Dark Side" (item 3): no 53r back-face fade (depth-fit normal stripes).
		//   PointBodyCloth "Hair and Clothing: Same as Skin" (item 4): pixels the skin mark misses inside a traced character's bounds take the
		//     body rules where the receiver probe finds a character (needs Characters in the BVH).
		bool PointBodySide = true;
		bool PointBodySmooth = true;
		bool PointBodyOnBody = true;
		bool PointBodyNoBack = true;
		// (53ax) PointDirectFillFollowLamp "Direct Fills: Body Shadows Follow the Lamp" (Indoors; (53ay) default on after the user's A/B, new key: the
		//   53ax key PointDirectFillOwnLamp is no longer read, so the saved off does not carry over): a character
		//   receiver's own-body tests of an aimed direct fill (kSourceAim) aim at the lamp (its shading direction) instead of the window spot
		//   (TracePointLightsCS SlotRay aimLamp; Params.w kParamAimOwnLamp). The scene ray keeps the window spot.
		bool PointDirectFillFollowLamp = true;
		bool PointBodyCloth = true;
		// (53w) Lighting contract batch 1 (each off = 53v for its item):
		//   PointOwnRtNearby "Hair and Eyes: Shadow of the Surface Just Behind" (under Own RT Shadow Only; LightLimitFix kStrictFlagNearby):
		//     a forward / hair fragment that is not the depth-buffer surface takes, for lights without an engine shadow map, the traced
		//     visibility of the surfaces right around and behind it (RTPointShadows::Nearby), and for the sun the screen mask of the surface
		//     behind it within 12 units (Lighting.hlsl, the 47h block) instead of none / the cascades only.
		//   KeepCharactersInSunMap "See-through Surfaces: Characters in the Sun Shadow Map" (Sun Shadows): traced characters are drawn into the
		//     47z forward cascades (t18, the shared capture: forward Lighting, water, effects, VSM, fog) instead of being left out of them.
		//   PointBodyClothMark "Hair and Clothing: Works With Characters on Shadow Map" (under Hair and Clothing: Same as Skin): Lighting marks
		//     actor geometry in the G-buffer masks (.y = 0.5), PrepareCS turns it into DepthMask bit 1, TracePointLightsCS kBody2ClothMark takes
		//     the item-4 rule there without a character in the BVH.
		bool PointOwnRtNearby = true;
		// (53aj) HairOwnRays "Hair: Own Shadow Rays" (Point Light Shadows page, after the 53w item; not under Own RT Shadow Only): TraceHairCS traces
		//   point-light and sun shadow rays from the hair the camera sees (Backend::RecordHairPass); Lighting reads them at t56 (LightLimitFix
		//   kStrictFlagHairOwn + the frame tag). Needs Characters and Hair = Ray traced and point-light shadows on; off = 53ag.
		bool HairOwnRays = true;
		bool KeepCharactersInSunMap = true;
		// (54n F) SssSkipRtCasters "Screen Space Shadows: Skip Ray-Traced Casters" (Sun Shadows > Advanced, before RT Caster Contact Length):
		//   in the RT "non-RT casters only" march, occluders in the RT scene cast no screen-space shadow at all (contact range 0); off = 54m.
		bool SssSkipRtCasters = true;
		bool PointBodyClothMark = true;
		// (53ac) The shared Visibility rules (Shaders/Visibility.hlsli; audit reviews/audit-rt-visibility-rules-2026-12.md, spec specs/spec-batch53ac.md).
		// Master VisReferenceRules "Reference Rules (Debug)" (Point Light Shadows page, under the body rules): off = 53aa for every item below.
		//   VisNoGate "Own Body: Tested Below the Smooth Surface Too" (#8a, TracePointLightsCS kBody2NoGate).
		//   VisOwnTriSide "Own Body: Receiving Triangle by Its Side" (#6, kBody2OwnTriSide; the sun's kFlagSunOwnTriSide).
		//   VisHairCaster "Own Hair Casts Like Any Caster" (#10, kBody2HairCaster; the sun's kFlagSunHairCaster).
		//   VisWaterTMin0 "Water: Characters Shadow From the Surface" (#5, kBody2WaterTMin0).
		//   VisSunOwnBody "Sun: Own Body From the Smooth Surface" (Sun Shadows page; (a), TraceShadowsCS kFlagSunOwnBody).
		//   VisSkipOverlays "Skin Overlay Layers: Not Traced" (Objects in Ray Tracing > Characters; #15, Characters::SetSkipOverlays).
		bool VisReferenceRules = true;
		bool VisNoGate = true;
		bool VisOwnTriSide = true;
		bool VisHairCaster = true;
		bool VisWaterTMin0 = true;
		bool VisSunOwnBody = true;
		bool VisSkipOverlays = true;
		// (53af) Under VisHairCaster (Point Light Shadows page, indented under "Own Hair Casts Like Any Caster"; shared by the sun and the points;
		// each off = 53ae, specs/spec-batch53af.md):
		//   VisHairOnCard "Own Hair: Not on the Pixel's Own Card" (A, kBody2HairOnCard / kFlagSunHairOnCard): a receiver whose probe hit lies
		//     more than kVisRecvOnCard (0.5 u) behind the pixel (a hair card over the skin) takes no hair-caster rule. The brief's clearance is
		//     not implemented (it removes the bangs' shadow on the forehead: spec-batch53af.md).
		//   VisHairOnly "Own Hair: Hair Parts Only" (B, kBody2HairOnly / kFlagSunHairOnly).
		//   VisHairStochastic "Own Hair: Partial Transmission" (C, kBody2HairStoch / kFlagSunHairStoch).
		// PointBodyMarkCheck "Skin Mark: Checked Against Last Frame" (D, under the body rules; PrepareCS BodyParams.x 2): the skin mark's taps
		//   take last frame's mark through the camera reprojection where last frame showed the same depth there, else both candidates with the
		//   same-surface test (no constant-velocity guess accepted unchecked). Also feeds the sun's own-body rule.
		bool VisHairOnCard = true;
		bool VisHairOnly = true;
		bool VisHairStochastic = true;
		bool PointBodyMarkCheck = true;
		// (53ai) Character self-shadow terminator (Point Light Shadows page, under "Own Body: Receiving Triangle by Its Side"; shared by the sun and
		// the points, skin receivers with a smooth start only; each off = 53af; specs/spec-batch53ai.md):
		//   VisNearRelease "Own Body: Facet-Scale Hits Ignored" (kBody2NearRelease / kFlagSunNearRelease -> Visibility.hlsli kVisNearRelease).
		//   VisShadingOffset "Own Body: Shading Offset" (Cycles shift_cos_in; kBody2ShadeOffset / kFlagSunShadeOffset; the sun only without SIGMA).
		bool VisNearRelease = true;
		bool VisShadingOffset = false;
		// (53al) Partial occlusion by thin see-through layers (Point Light Shadows page, under the Reference Rules; shared by the sun and the
		// points; each off = a16af90db; specs/spec-batch53al.md):
		//   VisHairDensityOn "Hair Shadow Density" + VisHairDensity (0 - 1, default 1 = Unreal's groom default): every hair layer a ray
		//     crosses (own and other actors') lets 1 - density x coverage of the light through, resolved per ray (Visibility.hlsli
		//     VisDensityBlocks; kPointParamHairDensity / kFlagSunHairDensity). Folds 53af C. in (density 1 = C.); C.'s checkbox applies only
		//     while this is off.
		//   VisClothCoverage "Own Clothing Cut-outs: Average Coverage": the receiver's own non-hair cut-outs (fishnet, lace) block with the
		//     coverage prefiltered over the ray footprint, no 256-texel floor (VisClothBlocks; kPointParamClothCov / kFlagSunClothCov).
		bool VisHairDensityOn = true;
		float VisHairDensity = 1.0f;
		bool VisClothCoverage = true;
		// (53ax) VisClothStrength "Own Clothing Cut-outs: Shadow Strength" (0 - 1): the fraction of the prefiltered coverage that blocks
		//   (VisClothBlocks: coverage x strength; Params.w bits 15 - 22 / the sun's World.w bits 8 - 15). 1 = 53al.
		// VisCoverageStochastic "Clothing and Hair Shadows: Stochastic (Old)" (Diagnostics): the coverage candidates (own clothing, Hair Shadow
		//   Density, own hair Partial Transmission) block by a per-ray coin flip on the point lights and the hair pass (53al); off: their
		//   transmittance is multiplied along the ray (Visibility.hlsli g_visTransmit). The sun keeps the coin flip either way (SIGMA_SHADOW).
		float VisClothStrength = 0.5f;
		// (53ay) VisAy "Own Body Shadows: 53ay Rules" (Point Light Shadows page, Reference Rules group; master, default on; off = 53ax exactly) and its
		//   sub-switches (Visibility.hlsli kVisAy*; the word rides Params.y >> 10 of the point and sun traces):
		//   VisAyProbeWindow "Body Probe: Only at the Pixel", VisAyExit "Exit Hits Always Shadow", VisAyThisFrame "Receiver Found This Frame",
		//   VisAySelfId "Self by Triangle, Not Distance", VisAyHorizon "Smooth Surface Decides Near the Skin (Hanika)".
		bool VisAy = true;
		bool VisAyProbeWindow = true;
		bool VisAyExit = true;
		bool VisAyThisFrame = true;
		bool VisAySelfId = true;
		bool VisAyHorizon = true;
		// (53az) Cut-out policies (Reference Rules group; Visibility.hlsli kVisAz*, the rules word's bits 5 - 6): VisAzBudget "Cut-outs: No Solid Cards
		//   Past the Layer Limit", VisAzUnreadable "Cut-outs Without Readable Alpha: Partly Transparent" (both: character cut-outs only).
		bool VisAzBudget = true;
		bool VisAzUnreadable = true;
		/// (53az) The traces' rules word: the 53ay bits | the 53az bits << 5 (Params.y >> 10).
		[[nodiscard]] std::uint32_t RulesWord() const
		{
			const std::uint32_t az = VisReferenceRules ? ((VisAzBudget ? 1u : 0u) | (VisAzUnreadable ? 2u : 0u)) : 0u;
			return AyWord() | (az << 5);
		}
		/// (53ay) The kVisAy* word for the traces (0 = the 53ax rules).
		[[nodiscard]] std::uint32_t AyWord() const
		{
			if (!VisAy || !VisReferenceRules)
				return 0u;
			return (VisAyHorizon ? 1u : 0u) | (VisAyExit ? 2u : 0u) | (VisAySelfId ? 4u : 0u) | (VisAyProbeWindow ? 8u : 0u) | (VisAyThisFrame ? 16u : 0u);
		}
		bool VisCoverageStochastic = false;
		// (53ao) VisOtherNoTMin "Other Actors: No Character TMin" (audit #4; under the Reference Rules; off = 53al2; specs/spec-batch53ao.md):
		//   the character ray's TMin (points 2 - 6 u, sun 6 u: the acne guard for a character's own coarse mesh) is kept only by the receiving
		//   character's own instances (the receiver probe's key): the range the character ray skips (its normal offset + TMin) is traced again
		//   against the other actors from the receiving surface (Visibility.hlsli VisNearOthers; an opaque hit blocks where the ray enters
		//   that actor, by the surface records -- requested while this is on). A world surface: every character is "other".
		//   kPointParamOtherTMin0 / kFlagSunOtherTMin0.
		bool VisOtherNoTMin = true;
		// (53af) E. CrashDiagnostics "Crash Diagnostics (DRED)" (Ray Tracing > Diagnostics): DRED auto-breadcrumbs / page faults on the D3D12 device
		// (Utils/Dred.h). Read straight from SettingsUser.json before the first D3D12 device is made: takes effect at the next start.
		// Default off (user 2026-12-08): off = no DRED call and no object names at all.
		bool CrashDiagnostics = false;
		// (R1 / R2, specs\spec-r1-r2.md) The new rules' families, running only with Visibility Rules = New (RayTracing::NewRuleBits). Diagnostics:
		//   NewRuleRayStart "New Rules: Ray Start (R1)", NewRuleCharacterTable "New Rules: Character Table (R2)" (needs R1).
		bool NewRuleRayStart = true;
		bool NewRuleCharacterTable = true;
		// (R3 / R4, specs\spec-r3-r5.md) "New Rules: Hair (R3)" / "New Rules: Clothing (R4)": the alpha material rule for hair / the other character
		//   cut-outs (RayTracing::AlphaRuleBits; need R1 and R2). Default off until their gates pass.
		bool NewRuleHair = false;
		bool NewRuleClothing = false;
		// (R6 / R7 / R8, specs\spec-r6-r8.md 0.1) The rule stage D2 families, each only while NewRuleBits() != 0 (Visibility Rules = New, New
		//   Rules: Ray Start on). Diagnostics > New Rules: NewRuleLightSelection "New Rules: Light Selection (R6)", NewRuleFoliage "New Rules:
		//   Foliage (R7)" (default off, D9-49: until the 1024 copies pass the picture gate), NewRuleFur "New Rules: Fur Shells (R7)", NewRuleCharactersBeyond "New Rules: Characters Beyond the Limit (R7)", NewRuleFogThisFrame "New Rules: Fog This
		//   Frame (R8)", NewRuleWaterThisFrame "New Rules: Water This Frame (R8)". Diagnostics > Speculative (off): SpeculativeLeafCoverage "Speculative:
		//   Keep Leaf Coverage at Distance" (3.1, Castano), SpeculativeSplitRemainder "Speculative: Split Bright and Dim Remainder" (2.5).
		//   Each family runs alone; RayTracing::FamilyWhyNot says whether it runs and why not.
		bool NewRuleLightSelection = false;  // (54m) default off: the fixed R6 still leaves large hard regions vs R1 (BluePalace 4.9 %) and more remainder flicker than R1; A/B only
		bool NewRuleFoliage = false;
		bool NewRuleFur = false;  // (D9-55) default off: no capture has fur and no cited precedent; an A/B switch only
		bool NewRuleCharactersBeyond = true;
		bool NewRuleFogThisFrame = false;  // (D2 cost audit, R8) off until the in-game F7 check (fog_sync_gpu_ms, frame pacing); A/B switch
		bool NewRuleWaterThisFrame = true;
		bool SpeculativeLeafCoverage = false;
		bool SpeculativeSplitRemainder = false;
		// (R6, D9-55) NewRuleExtraRanksNoCrowd "New Rules: Extra Ranks Without Crowding Test (R6)" (Diagnostics > New Rules, A/B): the extra
		//   ranks past K are traced without the crowding test (kFamExtraNoCrowd). Off (default): they keep it (cheaper; uncapped measured +8 - 34 % point pass).
		bool NewRuleExtraRanksNoCrowd = false;
		// (fix54m, reviews\fix54m-a-report.md) The R1 world-receiver and AO fixes, each a new / old A/B (Diagnostics > New Rules, alphabetical after
		//   "Ray Start (R1)"). They act only while the new ray start runs (NewRayStart). Off = the 54l rules exactly.
		//   NewRuleAOOwnSheer "New Rules: Ray Start: AO Through Own Sheer Clothing": the AO ray of a skin pixel passes the character's own non-hair
		//     cut-out garment with transmittance 1 - coverage x Own Clothing Cut-outs: Shadow Strength (the 53al rule of the sun and the points)
		//     instead of the binary alpha test (TraceAOCS kFlagOwnSheer).
		//   NewRuleOwnSheet "New Rules: Ray Start: Own Reversed Sheet": a restarted world ray passes its own cut-out shape's flipped twin sheet
		//     within the shape's measured gap (RayOrigin.hlsli RO_SHEET_SKIP).
		//   NewRuleTrustTriangle "New Rules: Ray Start: Trust the Traced Triangle": the found own triangle's facing alone decides the dark side.
		bool NewRuleAOOwnSheer = true;
		bool NewRuleOwnSheet = true;
		bool NewRuleTrustTriangle = true;
		//   (F4) NewRuleSmoothWorld "New Rules: Ray Start: Smooth Start on World Surfaces": an opaque world triangle facing away from the light starts
		//     its ray on the smooth surface its vertex normals describe (Hanika 2021; RayOrigin.hlsli RoSmoothStart), the own triangle left out; it
		//     keeps its shadow when that surface faces away too. Sun and lamps.
		bool NewRuleSmoothWorld = false;  // (fix54m F4) off: ref-v2 grading better against the Hanika reference, worse against the geometric one
		// (contract S, a TEMPORARY A/B: the user picks one in game, the other is deleted) NewRuleCharacterSmoothStart "New Rules: Ray Start: Smooth
		//   Start on Characters (Temporary A/B)": the sun's and the lamps' rays of an opaque character surface start from its smooth surface (Hanika
		//   2021, U3-2) instead of the seen point; the side they leave from is the same. Needs Ray Start (R1) and Character Table. Read every frame.
		bool NewRuleCharacterSmoothStart = false;
		// (contract S: a DEBUG item, default off; its own key -- the former NewRuleSoftTerminator is neither read nor written) DebugSoftTerminator
		//   "Soft Terminator on Characters (Chiang 2019)" (Diagnostics > Debug Options): the bump-terminator shadowing term of Chiang, Li & Burley 2019
		//   on opaque characters. Character Table on: Lighting's term (RayTracing/ShadingTerminator.hlsli) with the traces' reference normal; off
		//   (contract E2): the former trace-side term, sun not on the SIGMA route. Off: no trace writes, clears or binds a reference normal, the
		//   texture does not exist, Lighting's term is 1.
		bool DebugSoftTerminator = false;
		// (A2, reviews\a2-definitions-report.md) NewRuleOneStart "New Rules: Ray Start: One Start in Every Pass": the passes that still kept their own
		//   character start under the new rules take RayOrigin.hlsli's table (the receiver kinds, their starts and character TMin): reflections of
		//   land pixels on a character (the flat receiver probe, own triangle by id; was the old bias, spec-r1-r2 A5) and the point water rays
		//   (character TMin 0; was 6 u) and the hair pass (its new-rules twin TraceHairRulesCS: card start, TMin 0; was the point itself + 0.02 u). Off: 54o.
		//   Needs Ray Start (R1).
		bool NewRuleOneStart = true;
		// (A2, R3 / R4 start) NewRuleSunTransmit "New Rules: Sun: Hair and Sheer Cloth Without Coin Flip": the sun's character query takes hair (Hair Shadow
		//   Density), own hair (Partial Transmission) and own clothing (Average Coverage) by their expected value (TraceShadowsCS kFlagSunTransmit), as the
		//   lamps and the hair pass do with Clothing and Hair Shadows: Stochastic (Old) off; not on the SIGMA route. Off: the per-ray coin flip (54o).
		bool NewRuleSunTransmit = true;
		// (A2, contract item 3) NewRuleSkinMarkNoSss "New Rules: Skin Marks Without Subsurface Scattering": Lighting writes the skin mark (Masks.y = 1) for
		//   SKIN draws while Ray Tracing asks for the actor mark, also when SSS is not loaded (LightLimitFix StrictFlags bit 22). Off: those draws write the
		//   actor mark 0.5 as before, so RT takes skin for clothing without SSS. Needs the Lighting recompile of the A1 batch.
		bool NewRuleSkinMarkNoSss = false;
		// (54p item 5, specs\contracts\face-normalmap-facing.zh.md) NewRuleSkinNormalMap "New Rules: Ray Start: Skin Facing From the Normal Map":
		//   on character skin with a normal map (this frame's skin mark, an opaque traced receiver with a surface record, a shading normal within 87
		//   degrees of its smooth normal) the normal map decides the facing (no ray only where both normals face away; Chiang's term not applied) and
		//   the receiver's own skin shape's hits nearer than 1 unit x min(angle(smooth, shading) / 30 degrees, 1) are released (same stretch of skin
		//   only). One rule for the sun and the lamps (Visibility.hlsli SkinMapBegin / VisHorizonBlocks / SkinMapReleases). Off: the 54o rules.
		bool NewRuleSkinNormalMap = true;
		// (V1 F2, roadmap "V1 面部光追阴影") NewRuleSkinNearFade "New Rules: Ray Start: Skin Facing: Fade Near Own Bumps" (under the rule above):
		//   an own-skin bump on the same stretch of skin nearer than 3 units no longer shadows outright; it lets through the share of light the
		//   normal-map disagreement explains (Visibility.hlsli SkinMapFadeWeight). Sun (not on the SIGMA route) and lamps. Off: such bumps block (F1 only).
		bool NewRuleSkinNearFade = true;
		// (R6 fix 54m, reviews\fix54m-b-report.md) the R6 shared estimate's fixes, one new / old switch each (Diagnostics > New Rules):
		//   NewRuleR6MergedEmitters "New Rules: Light Selection: Merged Emitters": lights within Light Merge Distance cast from their cluster's
		//     disc (Lightcuts' representative; the old 50o merge emitter) while ranking and weights stay per light;
		//   NewRuleR6ShadingWeights "...: Shading Weights": group weights = the shading term (Heitz 2018), and a light the trace does not cover
		//     (no table entry, no group record) keeps its old shadows (t57 word 0) instead of borrowing the group's ratio;
		//   NewRuleR6FadeFloor "...: Fade at the Floor": the estimate fades to lit toward the floor instead of a hard cut;
		//   NewRuleR6StableShared "...: Stable Shared Estimate": the remainder denoiser filters g V and g together (Heitz 2018), NRD SIGMA's band;
		//   NewRuleR6SharedEstimate "New Rules: Light Selection: Shared Estimate (R6)" (A/B, on): off = no remainder sample, every planned slot
		//     w = 1 (lights without a slot unshadowed / their engine map).
		bool NewRuleR6MergedEmitters = true;
		bool NewRuleR6ShadingWeights = true;
		bool NewRuleR6FadeFloor = true;
		bool NewRuleR6StableShared = true;
		bool NewRuleR6SharedEstimate = true;
		// (S4) VisibilityRules "Visibility Rules" (Ray Tracing page, top): 0 = Old (the legacy point-light visibility reader), 1 = New (the visibility
		//   contract, VisibilityContract.hlsli). New compiles a Lighting permutation of its own (VISIBILITY_CONTRACT, ShaderCache.cpp), so the saved
		//   value is read once at launch (VisibilityContractCompiled): a change takes effect at the next start, never a recompile in play.
		std::uint32_t VisibilityRules = 0;
		// (53q) "Steady Light Shadows" (Point Light Shadows page; master off = 53p for every part below):
		//   A3: a static group that made the cap holds its place kCapHoldSecondsSteady x kCapHoldBonusSteady (53p: 0.5 s x 1.25).
		//   PointShadowFade "Fade Shadows In and Out": a source's shadow strength ramps over kSlotFadeSeconds after it gets a slot and before it
		//     gives it up (the slot stays traced while it fades out); vis = lerp(1, vis, strength) in the trace, before the denoiser.
		//   PointNoHardCut "No Hard Distance Cut": lights up to kDistanceBandFar x the distance limit are admitted, their shadow strength
		//     smoothstep(kDistanceBandFar, kDistanceBandNear, distance / limit).
		//   (PointMergeFar "Merge Far Lights" with its strength and Not Through Walls: deleted in S2.2 C7.)
		//   The master also keeps every light holding an engine shadow slot traced while it holds it (no distance / cap hand-over to its shadow map).
		bool PointSteadyShadows = true;
		bool PointShadowFade = true;
		// (53s) "Fade Without Flashes" (under Fade Shadows In and Out; off = 53r): see RayTracingPointLights::Config::fadeNoFlash.
		bool PointFadeNoFlash = true;
		// (53u) "Give to Nearby Fires: Smooth Hand-overs" (under Give to Nearby Fires) / "Lights Joining a Group Fade In" (under No Hard Distance Cut;
		// needs Fade Without Flashes): RayTracingPointLights::Config::giveSmooth / joinFade. Each off = 53t.
		bool PointGiveSmooth = true;
		bool PointJoinFade = true;
		bool PointNoHardCut = true;
		// (53p) Part B: ReflectionsMode 4 = Mirrors. ReflectionsMirrorStart / End "RT Mirror Start / End" (roughness: RT owns below Start,
		// fades to SSRT up to End, no RT work above). ReflectionsMirrorScreenFirst "Smooth Surfaces: Screen First (old)" (the mirror band keeps
		// the screen-first / RT-fills-holes composition: a comparison). ReflectionsWaterClean "Water: One Clean Path" (RT on: the mirror ray
		// decides, hit = the colour rule, miss = the engine cube; no screen tracer / march / parallax selection for water). Off = 53o.
		float ReflectionsMirrorStart = 0.12f;
		float ReflectionsMirrorEnd = 0.22f;
		bool ReflectionsMirrorScreenFirst = false;
		bool ReflectionsWaterClean = true;
		// (53p addenda) Shading Matches Screen parts (each off = 53o): ReflectionsMatchLeafCopy "Leaf Colour (alpha-weighted copy)",
		// ReflectionsMatchTreeVertex "Tree Vertex Colour as on Screen", ReflectionsMatchLeafWrap "Leaf Wrap Lighting", ReflectionsMatchCharNormal
		// "Character Normals", ReflectionsMatchSunLeaves "Sun Through Leaves on Every Hit", ReflectionsMatchSnow "Snow", ReflectionsMatchWetBanks
		// "Wet Banks (water hits)", ReflectionsMatchEmission "Emission as on Screen". ReflectionsAttrGrow "Attribute Buffer: Grow With Free VRAM".
		bool ReflectionsMatchLeafCopy = true;
		bool ReflectionsMatchTreeVertex = true;
		bool ReflectionsMatchLeafWrap = true;
		bool ReflectionsMatchCharNormal = true;
		bool ReflectionsMatchSunLeaves = true;
		bool ReflectionsMatchSnow = true;
		bool ReflectionsMatchWetBanks = true;
		bool ReflectionsMatchEmission = true;
		bool ReflectionsMatchNearStats = true;  // (53p) "Readout Within 2048 Units" (the brightness classes skip fogged far hits)
		bool ReflectionsAttrGrow = true;
	};
	/// (53o) A part of Shading Matches Screen is on (the master and the part).
	[[nodiscard]] bool MatchOn(bool a_part) const { return settings.ReflectionsMatchScreen && a_part; }
	/// (53f) What the engine's water SSR draw binds for layer (1) of the water reflection chain (AcquireWaterReflections).
	struct WaterReflectionRT
	{
		ID3D11ShaderResourceView* record = nullptr;  // t118: the hit record (word 0), render size
		ID3D11ShaderResourceView* shade = nullptr;   // t119: ReflectShadeCS output (null: no material colours this frame)
		std::uint32_t packedSize = 0;                // record width | height << 16
		std::uint32_t flags = 0;                     // WaterRT::kRT* | stride << 8
		float brightness = 1.0f;                     // "Off-screen Hit Brightness"
	};
	/// (48d) What the SSRT specular ray march needs for the gap fill this frame (AcquireReflectionGapFill).
	struct ReflectionGapFill
	{
		ID3D11ShaderResourceView* hit = nullptr;   // hit record word 0 (type, confidence, distance), render size
		ID3D11ShaderResourceView* dir = nullptr;   // word 1 (octahedral ray direction)
		ID3D11UnorderedAccessView* debug = nullptr;  // "RT Reflection Use" view target (null = view off)
		std::uint32_t flags = 0;                   // kGapFill* bits
		ID3D11ShaderResourceView* shade = nullptr;   // (48g) ReflectShadeCS output (kGapFillMaterial; t18 of the ray march)
		float shadeScale = 1.0f;                   // (48g) "Off-screen Hit Brightness"
		float roughStart = 0.30f, roughEnd = 0.65f;  // (53f) the RT weight's roughness ramp (Full Roughness Range: 2 / 3)
		std::uint32_t resolve = 0;                 // (53f) 1 = Band Resolve; (53h) kGapFillResolve* bits
		ID3D11UnorderedAccessView* missMask = nullptr;  // (53k) Trace Only Where the Screen Missed: u7 of the march (flags kGapFillMissMask)
		// (U1-3) A record without an answer (0x40) is filled by the band resolve only from neighbours of its surface: this frame's DepthMask
		// (t23 of the march and of RT Smoothing's passes, the record's pixel grid) and (F2-D) the entry's surface identity (t28: Backend SurfIdSRV;
		// null: no pass wrote it this frame, then no donor).
		ID3D11ShaderResourceView* depthMask = nullptr;
		ID3D11ShaderResourceView* surfId = nullptr;

	};
	/// (53k) The march wrote the miss mask at this size (next frame's prep may use it).
	void NoteMissMaskWritten(std::uint32_t a_width, std::uint32_t a_height);
	/// (53h) ReflectionGapFill::resolve bits (ssrt_raymarch.hlsl kRTResolve*).
	static constexpr std::uint32_t kGapFillResolveOn = 1u, kGapFillResolveFirefly = 2u, kGapFillResolveSmooth = 4u, kGapFillResolveStableDist = 8u;
	static constexpr std::uint32_t kGapFillDebug = 1u, kGapFillBeyond = 2u, kGapFillLobe = 4u, kGapFillMatch = 8u, kGapFillHitDistance = 16u,
	                                 kGapFillWarmUp = 32u,   // (48e)
	                                 kGapFillMaterial = 64u,  // (48g)
	                                 kGapFillPreferBright = 128u,  // (48h) only together with kGapFillMaterial
	                                 kGapFillMissMask = 256u,      // (53k) the march writes the miss mask (u7)
	                                 kGapFillRemember = 512u,      // (53o) Use Remembered Screen Colour (ssrt_raymarch.hlsl kRTFillRemember)
	                                 kGapFillMirrorOwn = 1024u,    // (53p) Mirrors: the RT colour owns the mirror band (kRTFillMirrorOwn)
	                                 kGapFillStrict = 2048u;       // (53p) Mirrors: one-sided on-screen test, 5 % border (kRTFillStrict)
	/// (53p) RT Reflections modes whose land pixels feed the SSRT march: Gap Fill (2) and Mirrors (4).
	[[nodiscard]] bool LandFillMode() const { return settings.ReflectionsMode == 2 || settings.ReflectionsMode == 4; }
	[[nodiscard]] bool MirrorsMode() const { return settings.ReflectionsMode == 4; }
	[[nodiscard]] float MirrorStart() const { return std::clamp(settings.ReflectionsMirrorStart, 0.0f, 0.6f); }
	[[nodiscard]] float MirrorEnd() const { return std::max(settings.ReflectionsMirrorEnd, MirrorStart() + 0.02f); }  // (53p) never a hard cut
	/// (46f) RTAO modes (Settings::AOMode); with RTAO off the AO is SSGI's, exactly as before.
	enum class AOModeKind : int
	{
		KeepContact = 0,  // RTAO replaces SSGI's AO; SSGI's contact AO kept (both multiplied: the darker of the two terms)
		Darker = 1,       // the darker of RTAO and SSGI's whole AO
		Count
	};
	enum class AODebugView : int
	{
		Off = 0,
		Raw,       // this frame's rays (white open, black blocked)
		Filtered,  // after the filter (and history)
		Split,     // left half RTAO, right half SSGI AO (as before)
		RawDetail,       // (46t) this frame's near rays (open share)
		FilteredDetail,  // (46t) the detail term after its filter (and history)
		Final,           // (46t) 1 - the final AO the lighting gets
		NormalConfidence,  // (47k) Smooth Normals: green = used (by its confidence), red = fell back, blue = no data
		NormalNs,          // (47k) the normal the AO hemisphere is built around (RGB = xyz * 0.5 + 0.5)
		NormalNg,          // (47k) the depth (facet) normal
		// (48o) History (47n "Temporal v2: History") removed.
		SpecularOcclusion, // (49a) RT Specular Occlusion: the factor the composite applies to the cubemap reflection (RTSpecOccCS kViewSpecOcc = 11)
		Count
	};
	Settings settings;
	DebugView debugView = DebugView::Off;  // not persisted

	enum class Status
	{
		Off,
		Unavailable,   // initialization failed; reason in statusReason
		Failed,        // a runtime failure (device removed, D3D12 error); reason in statusReason
		Inactive,      // interior / no sky / loading: nothing traced this frame
		Waiting,       // on, nothing captured yet
		Active
	};

	virtual void DrawSettings() override;
	// (46g) The Ray Tracing category: the feature entry (master switch, status, diagnostics) and three more entries.
	void DrawMasterHeader(bool a_switch = false);  // (50b) the checkbox on the main page only (a_switch), a status line elsewhere
	void DrawSunPage();
	/// (47n) Main page: the per-kind rows (sun, point lights and RTAO share them).
	void DrawObjectRows();
	void DrawPointLightPage();
	void DrawAOPage();
	/// (49f) The "Fog & Particles" entry: RT Sun Shafts / RT Light Shadows in Fog (Exponential Height Fog's settings) and Particles Use RT Shadows.
	void DrawFogParticlesPage();
	/// (48i) The Reflections entry of the Ray Tracing category (was the "Reflections (experimental)" section of the main page).
	void DrawReflectionsPage();
	void DrawDiagnostics();
	/// (48i) Reflection quality presets: the live values, applying a preset's, and which preset (or Custom) they equal.
	[[nodiscard]] ReflectionPresetValues CurrentReflectionValues() const;
	void ApplyReflectionValues(const ReflectionPresetValues& a_values);
	[[nodiscard]] int MatchReflectionPreset() const;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	/// (46p) Precompile Lazy Shaders: the D3D11 passes the current settings will use (main thread, outside the frame's passes). (S3.3 C5) The
	/// main-menu run of RunPrewarm (Prewarm.h keys, the point plans with their failure ladder).
	void PrecompileShaders();
	/// (54o) Every D3D11 shader variant the ray tracer can reach (settings, runtime inputs, debug views), at the game start (the one compile queue).
	virtual void PrecompileAllVariants() override;
	/// (54o) The backend's deferred start (device, root signatures here; pipeline states tasks of the ShaderCache's compile queue), at the
	/// game start (render thread; a_where: for the log). Nothing unless ray tracing is wanted and the backend has not been started.
	void StartBackendEarly(const char* a_where);
	/// (54o) Behind a loading screen or in the ray tracer's loading phase (Util::RuntimeCompile's loading test).
	[[nodiscard]] bool CompileLoadingTimePublic() const { return CompileIsLoadingTime(); }
	virtual void DataLoaded() override;
	virtual void PostPostLoad() override;
	virtual void Prepass() override;

	/// (46c) The engine is about to draw this spot / omni light's shadow maps (BSShadowLight::RenderShadowmaps hook):
	/// true = skip them (the light is fully handled by RT this frame and its mask channel will be written by RT).
	bool SkipShadowMap(RE::BSShadowLight* a_light);

	/// Deferred::Hooks::Main_RenderShadowMaps, before the engine draws any shadow map: decides
	/// whether this frame's sun cascades leave out the covered casters.
	void LatchFrame();
	/// Deferred::EndDeferred, after the deferred composite: the debug views (no-op when off).
	void DrawDebugOverlay();
	/// (53o) RT Shading vs Screen in Water Only: the water SSR draw's dispatch writes the view after the deferred overlay ran (and the water
	/// surface would cover anything drawn before it), so this composites it once more over the finished scene, right before upscaling.
	void DrawLateReflectionOverlay();
	std::uint32_t reflectDebugWaterFrame = UINT32_MAX;  // (53o) frame the water SSR draw's dispatch wrote RT Shading vs Screen (Water Only)
	/// (53z) Debug Views "Characters: Shadow Blockers" / "Characters: RT Geometry": the debug variants' per-pixel record drawn over the finished
	/// scene (hair and other forward surfaces included), right before upscaling (Upscaling::Main_PostProcessing). No-op when neither runs.
	void DrawLateCharacterOverlay();
	/// (54b) RT refactor S0.1: Diagnostics > Capture Scene Snapshot (SceneSnapshot.h, RayTracingSnapshot.cpp). Nothing runs unless the button
	/// was pressed. The firing frame's after-G-buffer piece (Upscaling::Main_PostProcessing, before upscaling; a_renderSize = the frame's render
	/// size) and the state (public: the presented-image tap reports into it).
	void SnapshotAfterGBuffer(float2 a_renderSize);
	RayTracingSnapshot::Capture sceneSnapshot;
	/// (53z) The Ray Probe key (menu closed): the next trace probes the screen centre (Diagnostics > Ray Probe). Any thread (input).
	void RequestRayProbe();
	// (53z) Ray-tracing occluder diagnostics (RayProbe.h). Not saved.
	int dbgBlockerLight = 0;   // Shadow Blockers: 0 the strongest traced point light, 1..6 traced slot, 7 the sun
	int dbgGeometryClass = 0;  // RT Geometry: Only Part Class (0 = all, else RayProbe::PartClass)
	bool rayProbeEnabled = false;
	std::uint32_t rayProbeKey = VK_HOME;
	bool capturingRayProbeKey = false;
	/// (54e) Debug Views that read the Shadow Blockers record (the trace runs the same debug variant for both).
	[[nodiscard]] bool BlockerRecordView() const { return debugView == DebugView::CharBlockers || debugView == DebugView::CharFamily; }
	/// (U1-2) The views drawn from the trace's per-pixel record after the forward pass that are not the Shadow Blockers record.
	[[nodiscard]] bool CharRecordView() const { return debugView == DebugView::CharRtGeometry || debugView == DebugView::CharReceiver; }
	// (54e) S0.4 device self-test (Backend::SelfTest): once after the first world frame (inside the black screen after a load when there is one),
	// again on the menu button. Nothing per frame after it ran (one bool test).
	RayTracingRT::SelfTestReport selfTestReport;
	bool selfTestDone = false;
	bool selfTestRequested = false;
	bool selfTestPendingLoad = false;  // (54e review F5) Ray Tracing came up outside a loading screen: the automatic run waits for the next one
	std::string selfTestTime;
	void RunSelfTestIfDue();
	// (S1.4a C4) Diagnostics > Merged Skin Dispatch (A/B, not saved): on = one skinning dispatch per frame, off = one per shape.
	bool mergedSkinDispatch = true;
	// (54j) Diagnostics > Character Bones: As the Game Reads Them (A/B, not saved): the characters' stored bone indices name the skin's bones
	// directly (CharacterCore::SkinConfig::skinWideBones); off = through the partition's bone list first, as before 54j.
	bool charSkinWideBones = true;
	[[nodiscard]] std::string CharacterBonesStatus() const;
	// (S2.1f) Diagnostics > Fog Waits Before Depth Write (Race Fix), A/B, not saved: RunFrame's D3D11 wait for the pending fog list before
	// the depth write. fogDepthWait: this frame's result (-1 off, 0 nothing pending, 1 waited / fog already done, 2 waited / fog still
	// running), fogDepthWaitFence: the fence value waited for.
	bool fogWaitBeforeDepth = true;
	int fogDepthWait = -1;
	std::uint64_t fogDepthWaitFence = 0;
	[[nodiscard]] std::string FogDepthWaitStatus() const;
	// (S3.1a C3, s31-definitions S31.2) Unanswered-light counts, CPU part: lit listed lights the Selector gave no source (N5) and, of
	// them, the engine's shadow-map lights; whether this frame counted (PreparePointLights; reset at the frame start). -1 = not counted (point lights not traced).
	std::int64_t visUnansweredLights = -1, visUnansweredNative = -1;
	bool visCountedThisFrame = false;
	// (S3.1a C5) Diagnostics > Count Unanswered Lights (not saved, default off): the count variants replace production (Backend).
	bool countUnanswered = false;
	/// Diagnostics > Visibility Status: the receiver classes' unanswered counts (ReceiverClasses.h), one line each.
	void DrawVisibilityStatus();
	/// (S3.2 C3) Diagnostics > Denoise Status (Denoise.cpp): one line per denoise registry entry (DenoiseRegistry.h), "running" and its
	/// route, or the reason it is not running (G8). Also the F12 "denoise_routes" object.
	struct DenoiseLine
	{
		std::string_view id;
		bool running = false;
		std::string route;  // what runs (or would run)
		std::string why;    // DenoiseRoute::ReasonText + detail
	};
	[[nodiscard]] std::vector<DenoiseLine> DenoiseLines() const;
	void DrawDenoiseStatus() const;
	/// (S3.3 C7) F11 > Ray Tracing > Diagnostics > Schedule Status (between Ray Probe and Self-Test): deadlines, prewarm, top-up, SIGMA, GPU scopes.
	void DrawScheduleStatus();
	/// (S3.2 SF2) The same, allocation-free (literals and pointers into members, valid until the members change), in registry order.
	static constexpr std::size_t kDenoiseSignals = 11;  // DenoiseRegistry::kSignalCount (static_assert in Denoise.cpp)
	struct DenoiseState
	{
		bool running = false;
		std::uint8_t reason = 0;      // DenoiseRoute::Reason
		const char* route = "";       // what runs (or would run)
		const char* routePrefix = "";  // (the reflection line: "SSRT specular chain: ")
		const char* detail = "";      // the reason's detail
	};
	[[nodiscard]] std::array<DenoiseState, kDenoiseSignals> DenoiseStates() const;
	/// (S3.2 SF2) Once per frame (Prepass): one log line per route transition, never per frame (Denoise.cpp).
	void LogDenoiseRoutes();
	struct DenoiseLogged
	{
		bool seen = false, running = false;
		std::uint8_t reason = 0;
		const char* route = "";
		const char* routePrefix = "";
		std::uint32_t frame = 0;
	};
	std::array<DenoiseLogged, kDenoiseSignals> denoiseLogged{};
	// (perf-keptgroup) Sun Shadows > Diagnostics > RT Casters in the Game's Sun Shadow Map: A/B switches (not saved, on at every start; RayTracingCasterFilter::SetOptions).
	bool keptGroupDraws = true;
	bool keptLostDrawFix = true;
	// (54e) S0.4 flight recorder (FlightRecorder.h): not saved; off = one bool test per frame.
	bool flightRecorderOn = false;
	bool flightRecorderStarted = false;
	bool flightSavedOnRemoval = false;
	FlightRecorder::Ring flightRing;
	std::int64_t flightLastQpc = 0;
	bool flightMenuWasOpen = false;     // (54e review F5) settings are compared when the menu closes (or after LoadSettings), never polled
	bool flightSettingsDirty = false;   // (54e review F5) LoadSettings ran (a preset / a reload): compare on the next recorded frame
	std::uint64_t flightSettingsHash = 0;
	std::string flightStatus;
	struct FlightWords
	{
		std::uint32_t sunFlags = 0, sunRules = 0, pointFlags = 0, pointBodyRules = 0, pointParams = 0, hairFlags = 0, pointScan = 0;
	} flightWords;
	// (54f) The recorder's own copy of what this frame's trace did, taken when the trace goes out. The live flags are consumed during the
	// frame (DrawAmbientOcclusion clears aoThisFrame) and Early Prep refills skinDraws and the backend's build counters for the next frame
	// before the next Prepass records this one; reset after each record and behind loading screens.
	struct FlightLatch
	{
		bool aoTraced = false, reflectTraced = false, fogTraced = false;
		std::uint32_t instances = 0, skinDraws = 0, blasBuilds = 0, blasCompactions = 0, skinBuilds = 0, groupBuilds = 0;
	} flightLatch;
	std::uint32_t flightGpuReadsSeen = 0;  // (54f) Backend::Stats::gpuTimesRead at the last record
	void FlightRecordFrame();
	void NoteFlightWords(const RayTracingRT::FrameInput& a_input);
	void NoteFlightTrace(const RayTracingRT::FrameInput& a_input, bool a_traced);
	bool SaveFlightRecorder(const char* a_reason);
	/// A loading screen opened (any thread): every captured cell is dropped on the next frame.
	/// (45k) a_open false: it closed (the warm-up starts).
	void OnLoadingScreen(bool a_open);
	/// (46g) Fader Menu open / closed (the black screen after a loading screen), from the UI thread.
	void OnFader(bool a_open);
	/// (46k) Engine events of a transition (any thread; they only record / queue, the render thread acts on them).
	void OnCellFullyLoaded(const RE::TESObjectCELL* a_cell);
	void OnPositionPlayer(int a_stage);
	void OnFastTravelEnd();
	void OnLoadGame();
	/// (46k) Present hook, every presented frame (State::Reset): the loading pump. On a frame without a world render while a
	/// loading screen is up it captures / builds the destination (D3D12 only, nothing traced); otherwise nothing.
	virtual void Reset() override;
	/// (45k) Screen Space Shadows Prepass: true = Ray Tracing draws them this frame (non-RT casters only,
	/// after its trace, with its caster mask); it then always calls ScreenSpaceShadows::DrawDeferred once.
	bool ClaimScreenSpaceShadows();
	/// (45l) Deferred::PrepassPasses, after every feature's Prepass: the D3D11 side of this frame's trace
	/// (wait, Screen Space Shadows, denoiser, combine) when Late Sync deferred it. No-op otherwise.
	void FinishPrepass();
	/// (46f) Deferred::DeferredPasses, right after Screen Space GI: the D3D11 queue waits for the RTAO trace (second fence),
	/// then its 1/4-resolution bilateral filter, the clamped history and the mix with SSGI's AO (ScreenSpaceGI::aoOverride).
	/// No-op unless this frame traced RTAO.
	void DrawAmbientOcclusion();
	/// (49a) RT Specular Occlusion: whether DeferredCompositeCS is compiled with RT_SPECOCC (the saved switch; the per-frame data may
	/// still be missing: BindSpecOccComposite then tells the shader to use the scalar specular AO).
	[[nodiscard]] bool SpecOccCompiled() const { return loaded && settings.AOSpecOcc; }
	/// (49a) Deferred::DeferredPasses, right before the composite dispatch: t21 (this frame's blurred bent normal or null) and b2.
	void BindSpecOccComposite(ID3D11DeviceContext* a_context);
	/// (A1) This frame's traced sun area, as CombineCS fades the mask: the camera-relative xy rect, the hand-off band width and the
	/// post-load fade-in. False (outputs untouched) when Ray Tracing did not write this frame's sun mask. Read by the direct-light
	/// occlusion owners: Lighting's and grass's ray-traced share of the sun (items 1 / 4, via Light Limit Fix's b3) and the composite's AO rule (item 1).
	[[nodiscard]] bool SunOwnerArea(float o_rect[4], float& o_band, float& o_fade) const;
	/// (A1 item 1) "AO: Ray Tracing Owns Direct-Light Occlusion" is on and can run (Ray Tracing and Screen Space GI loaded): Lighting writes
	/// the per-light share (Batch39Flags bit 18), Deferred binds DIRECT_OWN at slot 7 and runs the composite's RT_AO_DIRECT_OWNER variant.
	/// Which pixel / light is owned is decided per frame in Lighting from what was actually traced, never from this setting.
	[[nodiscard]] bool AoDirectOwnerCompiled() const;
	/// (49b) Particles Use RT Shadows (49f: on the Fog & Particles page). (49c) Main page: "Loading Screens".
	void DrawParticlesSection();
	/// (49b) E: the backend switch of this frame.
	void UpdateHitchState();
	// (49c) "Prepare When Arriving": the main thread at PositionPlayer finish, the game's loading screen still up (see ArrivalPrepare).
	/// (54k) Also from NotePostLoadGame (a save load has no teleport end). When it runs: ArrivalGate.h.
	void ArrivalPrepare(RayTracingArrival::From a_from, bool a_loadSucceeded);
	/// (54k) What a world frame sets before its scene update, without any D3D11 context call (cell events, ArrivalLoop).
	void ConfigureForLoading();
	void ArrivalLoop();
	static void ArrivalLoopThunk(void* a_self);
	[[nodiscard]] bool ArrivalDone(double a_elapsedMs, std::string& o_waiting);
	struct ArrivalLog
	{
		bool ran = false;
		RayTracingArrival::From from = RayTracingArrival::From::kTeleport;
		std::int64_t openQpc = 0;  // the loading screen it belongs to (TransitionEvents::loadingOpen)
		std::string skipped;  // why it did not run (empty = ran or not asked)
		double ms = 0.0;
		std::string result;   // "done" / "time limit (waiting for ...)" / "no progress (...)" / fault
		std::uint32_t iterations = 0, cells = 0, shapes = 0, builds = 0, characterShapes = 0, alphaQueued = 0;
		std::uint32_t loadingPresents = 0;   // presents of the loading-screen thread while it ran (it kept animating)
		double loadingClosedAtMs = -1.0;     // loadingOpen flipped to false during it (ms into it), -1 = still open at the end
		double waitMs = 0.0;                 // waited for our own D3D12 submissions
	};
	ArrivalLog arrivalLog;
	std::atomic<bool> arrivalActive{ false };
	std::atomic<std::uint32_t> arrivalPresents{ 0 };
	float arrivalTraceMs = -1.0f;            // F7 rt_arrival_ms: once, on the first world frame after it
	// (49c) "Use the Loading Screen's Thread for GPU Copies": D3D11 work run inside the loading-screen thread's Present hook while the main
	// thread is held in ArrivalPrepare (it then neither renders nor destroys grass). The gate opens when ArrivalPrepare starts and closes
	// (waiting for work in flight under loadThreadMutex) before ArrivalPrepare returns, so the immediate context is never used by two threads.
	std::atomic<bool> loadThreadGate{ false };
	std::mutex loadThreadMutex;
	void LoadingThreadWork();
	void CloseLoadingThreadGate();
	struct LoadThreadLog
	{
		std::uint32_t presents = 0, alphaCopies = 0, grassApplies = 0;
		double alphaMs = 0.0, grassMs = 0.0, maxMs = 0.0;
		std::string skipped;
	};
	LoadThreadLog loadThreadLog;          // written by the loading-screen thread under loadThreadMutex, read after the gate closed
	std::atomic<std::uint32_t> loadThreadCopiesTrace{ 0 };  // F7 rt_loadthread_copies (taken by the next world frame)
	// (49c) The hand-off waits until the destination is complete; this no-progress rule keeps it from waiting for ever.
	mutable std::uint64_t readySignature = 0;
	mutable std::int64_t readySignatureQpc = 0;
	mutable std::string readyWaiting;     // what DestinationReady waited for last (logged at the hand-off)
	mutable bool readyStalled = false;
	std::int32_t handOffPendingTrace = -1;  // F7 rt_handoff_pending
	// (49c) Probes.
	std::int64_t hideMessageQpc = 0, postLoadGameQpc = 0;
	std::uint32_t hideMessageThread = 0, postLoadGameThread = 0;
	bool hideMessageForce = false;
	std::vector<std::pair<std::uint32_t, std::uint32_t>> cellEventThreads;  // (thread, events) of this transition, guarded by eventsMutex

	/// (49b) RT fog / particles. Exponential Height Fog publishes its near grid each frame it builds the volumes (PublishFogGrid); Ray Tracing
	/// traces that grid in its own list after the reflection list (TraceFogCS); next frame the fog takes that result (AcquireFogTrace: a GPU
	/// wait on the fog fence for work submitted a frame earlier, normally already done) and filters it into its own 3D textures.
	struct FogGridInfo
	{
		std::uint32_t x = 0, y = 0, z = 0;
		float zParams[3]{};
		std::uint32_t frame = UINT32_MAX;
		bool sun = false;     // "RT Sun Shafts in Fog" (or particles) wants the sun pass
		bool lights = false;  // "RT Light Shadows in Fog" (or particles) wants the point-light pass
		bool thisFrame = false;  // (R8) published before Ray Tracing's prepass for this frame (Fog This Frame): traced and read in the same frame
	};
	struct FogTrace
	{
		bool sun = false;
		bool lights = false;
		ID3D11ShaderResourceView* sunSRV = nullptr;
		ID3D11ShaderResourceView* lightVisSRV = nullptr;
		ID3D11ShaderResourceView* lightIdSRV = nullptr;
		std::uint32_t grid[3]{};
		bool thisFrame = false;  // (R8) this frame's trace (read at the cell itself, no reprojection)
	};
	void PublishFogGrid(const FogGridInfo& a_info) { fogGrid = a_info; }
	/// Last frame's trace of this grid (nothing when it was not traced, or traced for another grid).
	FogTrace AcquireFogTrace(std::uint32_t a_gridX, std::uint32_t a_gridY, std::uint32_t a_gridZ);
	/// (R8, spec-r6-r8 4.2) "New Rules: Fog This Frame" runs this frame: Exponential Height Fog publishes its grid before Ray Tracing's prepass
	/// (its EarlyPrepass) and runs its passes after FinishPrepass (Deferred::PrepassPasses), reading this frame's trace.
	[[nodiscard]] bool FogThisFrameWanted() const;
	/// (R8) For the fog's status: the last frame's fog read this frame's trace (age 0) or last frame's (age 1); -1 none.
	int fogAgeLast = -1;
	/// (R8 telemetry) One line for the Performance Overlay's Ray tracing row: the fog wait and rest-ratio share, the water's unanswered lights and the
	/// surface pass cost (empty while neither rule runs).
	[[nodiscard]] std::string R8OverlayLine() const;
	/// (S3.3 C2) The schedule's runtime deadline check (ScheduleSteps.h, s33-definitions S33.2): a consumer of this frame's RT outputs is about
	/// to read them (Deferred calls it for the opaque pass and the deferred composite). Counts, logs once per step; never reorders.
	void ScheduleConsumer(Schedule::Consumer a_consumer);
	/// Creates the shared fog textures for a grid (called when the fog creates its volumes; false = no RT fog).
	bool EnsureFogResources(std::uint32_t a_gridX, std::uint32_t a_gridY, std::uint32_t a_gridZ);
	[[nodiscard]] bool ParticlesUseRT() const { return loaded && settings.Enabled && settings.ParticlesRTShadows; }
	[[nodiscard]] bool ParticlesSmoothSheets() const { return ParticlesUseRT() && settings.ParticlesSmoothSheets; }  // (50a)
	/// (50b) DLSS RR mode of the point lights: Lighting reads the raw rays at t40 / t46; Hooks.cpp calls these around every effect draw so the
	/// lit effects (Effect.hlsl, Smooth Shadows on Smoke and Water Sheets) read the filtered copy instead. No-ops in the other modes.
	void BindEffectPointVisibility();
	void RestoreEffectPointVisibility();
	/// (49b) The RT fog / particle source id of a light (slot + 1; 0 = none): its point-light shadow tag's slot, or for a window beam (spot
	/// shadow lights carry no tag) the slot of its beam source. Light Limit Fix writes it per light (t53). Render thread, this frame's selection.
	[[nodiscard]] std::uint32_t FogLightId(const RE::BSLight* a_light) const;
	/// (49c) A "Loading Screens" part in effect (the master and its own switch).
	[[nodiscard]] bool LoadOn(bool a_item) const { return settings.LoadFinish && a_item; }
	/// (49c) "Reserve Shaders and Memory Up Front" (49b D, E, F).
	[[nodiscard]] bool ReserveOn() const { return LoadOn(settings.ReserveUpFront); }
	/// (49c) The loading-screen thread may run the grass uploads now (Grass Optimizations asks; see LoadingThreadWork).
	[[nodiscard]] bool LoadingThreadWorkOpen() const { return loadThreadGate.load(); }
	/// (49c) Probes (log only): a LoadingMenu hide message and SKSE's post-load-game message, with their thread and time.
	void NoteLoadingHideMessage(bool a_force);
	/// (54k) The latter also starts the preparation of a save load's destination (ArrivalPrepare). a_succeeded: SKSE's result.
	void NotePostLoadGame(bool a_succeeded);
	/// For the fog's panel: frames the sun / light passes ran in the last second (updated by NoteFogTraced).
	[[nodiscard]] std::string FogStatusText() const;
	/// (48d) Deferred::DeferredPasses, right before the SSRT specular pass: the reflection debug views (Hit Type / Hit Distance / Normal
	/// Confidence) wait for the reflection list (third fence) and draw. No-op unless one is selected and this frame traced reflections.
	void DrawReflectionDebugViews();
	/// (48d) The SSRT specular pass, right before its ray march: with RT Reflections = Gap Fill and this frame's hit record at this size, the
	/// D3D11 queue waits for the reflection list (GPU-side) and o_fill gets the record. False (o_fill empty): the ray march runs its old path.
	/// (48g) a_screenColor / a_depth: the ray march's colour source and depth (the shading pass's on-screen comparison).
	bool AcquireReflectionGapFill(std::uint32_t a_width, std::uint32_t a_height, ReflectionGapFill& o_fill, ID3D11ShaderResourceView* a_screenColor = nullptr,
		ID3D11ShaderResourceView* a_depth = nullptr);
	/// (48d) Gap Fill has a consumer: SSRT specular on with its cubemap fallback (Dynamic Cubemaps loaded). Without it nothing is traced.
	[[nodiscard]] static bool GapFillConsumer();
	/// (53f) The engine's water SSR draw (WaterReflections::OnDraw): when this frame traced water mirror rays, the D3D11 queue waits for the
	/// reflection list (GPU-side), the hits get their material colour (ReflectShadeCS, once a frame) and o_rt the inputs of layer (1).
	/// a_ssrWidth: the SSR image's width (its stride over the render width decides which pixels the next frame's water rays take).
	bool AcquireWaterReflections(ID3D11DeviceContext* a_context, std::uint32_t a_ssrWidth, WaterReflectionRT& o_rt,
		ID3D11ShaderResourceView* a_screenColor = nullptr);  // (53o) the water SSR draw's ColorTex: water records' brightness comparison / debug view
	/// (53f) Layer (1)'s state for the water reflection status line: empty = running, else why not ("off - Ray Tracing master off", ...).
	[[nodiscard]] std::string WaterReflectionsState() const;

	/// (46b) Light Limit Fix, for each light it uploads: the ray-traced shadow tag (LightData::rtShadow), 0 unless
	/// this frame's trace has a shadow source for the light.
	/// (47z) Plus kTagMapSkipped when the light's engine shadow map was left out this frame (SSPLS Coverage view: red, not orange).
	[[nodiscard]] std::uint32_t PointLightTag(const RE::BSLight* a_light) const;
	/// (53q) Lights Fade In and Out: the tag of a light that left the engine's lists (its fading copy). The address is only a key (never read).
	[[nodiscard]] std::uint32_t PointLightTagGone(const RE::BSLight* a_light) const;
	/// (R6, specs\spec-r6-r8.md 2.4) Light Limit Fix, after its upload list: whether this frame's contract words (t57) carry U = 1 for every point light
	/// it uploads (New Rules: Light Selection made this frame's table and the trace went out with it); false: every word 0 (the D1 contract).
	[[nodiscard]] bool R6ContractWordsThisFrame() const { return pointR6ThisFrame && pointThisFrame && pointRemThisFrame; }
	/// (R6 settings) A light the user's Player / Spell-Effect Lights Cast RT Shadows knob left out of this frame's selection: its contract word stays 0
	/// (the old shadows, as under the old selection).
	[[nodiscard]] bool R6ExcludesLight(const RE::BSLight* a_light) const { return pointR6ThisFrame && pointR6.Excludes(a_light); }
	/// (R6 fix 54m) Light Limit Fix's t57 word U for a light on an R6 frame: 0 when the user's knob left it out, or (New Rules: Light Selection:
	/// Shading Weights) when the trace does not cover it at all (no table entry, no group-only record: its own old shadows, never another light's
	/// ratio: the ratio estimator answers only for the lights in its group, Heitz, Hill & McGuire 2018); else 1.
	[[nodiscard]] std::uint32_t R6ContractWord(const RE::BSLight* a_light) const
	{
		if (!pointR6ThisFrame)
			return 1u;
		if (pointR6.Excludes(a_light))
			return 0u;
		return (settings.NewRuleR6ShadingWeights && !pointR6.Covers(a_light)) ? 0u : 1u;
	}
	/// (R6 fix 54m) New Rules: Light Selection: Stable Shared Estimate runs (the kernel's kFamStableShared and PointRemainderCS's kRemStable agree).
	[[nodiscard]] bool R6StableShared() const { return settings.NewRuleR6StableShared && settings.NewRuleR6SharedEstimate; }
	/// (R6) F7 r6_enter / r6_leave / r6_fade_dropped / r6_cap_lights: the sums since the last call (-1 each when the producer made no table since).
	void TakeR6TraceCounters(std::int64_t& o_enter, std::int64_t& o_leave, std::int64_t& o_fadeDropped, std::int64_t& o_capLights);
	/// (R6) F7: a recording starts: the sums start over (the first row covers only its own frame).
	void ResetR6TraceCounters() { r6Trace = {}; }
	/// (46y) Debug view SSPLS Coverage: Screen Space Point Light Shadows asks Lighting.hlsl to draw it (SSPLS.hlsli CoverageView).
	[[nodiscard]] bool SSPLSCoverageView() const { return debugView == DebugView::PLSsplsCoverage; }
	/// (50p) Ray-traced point-light shadows are switched on and running (not auto-off): SSPLS's "Only Where Ray Tracing Has No Answer" applies.
	[[nodiscard]] bool PointShadowsWanted() const { return loaded && RtWanted() && PointLightsOn(); }
	/// (46x) Light Census: this frame's 46x class of a light (RayTracingPointLights::Decision | why << 8; 0 = none). Render thread.
	[[nodiscard]] std::uint16_t PointLightDecision(const RE::BSLight* a_light) const { return pointSelector.DecisionFor(a_light); }
	/// (46x) Light Census: this frame's point-light selection counts (fill classes, portals).
	nlohmann::json PointSelectionJson() const;
	/// (46s) Light Census: this frame's point-light shadow sources whose range covers the player (render thread).
	nlohmann::json PointSourcesReachingPlayerJson() const;

	/// True when this frame's shadow mask is (being) ray traced.
	[[nodiscard]] bool IsActiveThisFrame() const { return activeThisFrame; }
	/// (53b) What Volumetric Shadows' "Soft Sun Shadows by Blocker Distance" takes from Ray Tracing, read with Ray Tracing off too:
	/// the sun's Penumbra denoiser parameters of the tier in effect (or Custom), the cone from the one "Shadow Edge Softness (sun
	/// size)" slider, and (Screen Space Shadows: Contact Only) the RT Caster Contact Length with the ray start offset it multiplies.
	struct SunPenumbraParams
	{
		float coneDegrees = 0.27f;
		float tanCone = 0.0f;
		float maxRadiusPx = 16.0f;  ///< full-resolution pixels (the tier's denoiser radius)
		std::uint32_t taps = 6;     ///< filter taps per side
		bool falloff = false;       ///< the tier shrinks the radius with distance
		float falloffStart = 0.0f, falloffEnd = 0.0f, farScale = 1.0f;
		float contactScale = 8.0f;                         ///< RT Caster Contact Length (x the ray start offset)
		float biasConstant = 2.0f, biasPerUnit = 0.0015f;  ///< the ray start offset: units + per unit of distance
	};
	[[nodiscard]] SunPenumbraParams GetSunPenumbraParams() const;
	/// (47h) This frame's sun shadow mask was written by the trace (outdoors) and "Sun Shadow: Depth Check for Translucent Surfaces" is
	/// on: forward Lighting surfaces that are not the depth buffer's take the cascades at their own position (LightLimitFix strict flags).
	[[nodiscard]] bool SunMaskDepthCheckActive() const;
	/// (53p) "Hair and See-through Surfaces: Own RT Shadow Only" is on while ray tracing runs (Light Limit Fix kStrictFlagOwnRtOnly).
	[[nodiscard]] bool OwnRtShadowOnly() const { return settings.PointOwnRtOnly && RtWanted(); }
	// (53w) Shadow of the Surface Just Behind (with Own RT Shadow Only).
	[[nodiscard]] bool OwnRtNearby() const { return settings.PointOwnRtOnly && settings.PointOwnRtNearby && RtWanted(); }
	// (53aj) Hair: Own Shadow Rays: Light Limit Fix strict-flag bits (kStrictFlagHairOwn | tag << 24) while this frame's hair layer is bound, else 0.
	[[nodiscard]] std::uint32_t HairOwnStrictBits() const;
	/// (A2) "New Rules: Skin Marks Without Subsurface Scattering": LightLimitFix StrictFlags bit 22 (Lighting.hlsl writes the skin mark for SKIN draws
	/// without SSS); 0 when the switch is off or Ray Tracing asks for no actor mark.
	[[nodiscard]] std::uint32_t SkinMarkStrictBits() const { return loaded && settings.NewRuleSkinMarkNoSss && ActorMasksMark() ? (1u << 22) : 0u; }
	/// (S4) "Visibility Rules: New" was the saved setting at launch (latched once): Lighting is compiled with VISIBILITY_CONTRACT. Thread-safe.
	[[nodiscard]] bool VisibilityContractCompiled() const;
	/// (S4 review S3) Lighting is compiled with VISIBILITY_CONTRACT: Ray Tracing and Light Limit Fix loaded and New latched at launch.
	[[nodiscard]] bool ContractInBuild() const;
	/// (S4 review S4) ContractForwardCS or the records failed: the legacy arm for the session (ContractStrictBits returns 0).
	[[nodiscard]] bool ContractFault() const;
	/// (S4) Light Limit Fix strict-flag bits 5 - 16 of the contract (0 in the Old build). Runs the D1 record translation (ContractForwardCS) and
	/// binds records A / B (t54 / t58) when this frame's hair layer or point ids changed since the last translation.
	[[nodiscard]] std::uint32_t ContractStrictBits();
	/// (R1 / R2) The new rules in effect: bit 0 the ray start, bit 1 the character table. Only with Visibility Rules = New, saved and in this
	/// session's build; switching the setting back to Old takes the producers back at once (Lighting's reader changes at the next start).
	[[nodiscard]] std::uint32_t NewRuleBits() const
	{
		if (settings.VisibilityRules != 1u || !VisibilityContractCompiled() || !settings.NewRuleRayStart)
			return 0u;
		return settings.NewRuleCharacterTable ? 3u : 1u;
	}
	/// (R6 / R7 / R8, specs\spec-r6-r8.md 0.1) The rule stage D2 families. Each runs alone, only under the new rules (NewRuleBits() != 0).
	enum class Family : std::uint32_t
	{
		kLightSelection,  // R6 "New Rules: Light Selection (R6)"
		kFur,             // R7 "New Rules: Fur Shells (R7)" (3.2)
		kBeyondLimit,     // R7 "New Rules: Characters Beyond the Limit (R7)"
		kFogThisFrame,    // R8 "New Rules: Fog This Frame (R8)"
		kWaterThisFrame,  // R8 "New Rules: Water This Frame (R8)"
		kFoliage,         // R7 "New Rules: Foliage (R7)" (3.1; split from Fur Shells, D9-49: default off)
		kCount
	};
	/// Null: the family runs. Else why not (for its status line).
	[[nodiscard]] const char* FamilyWhyNot(Family a_family) const;
	[[nodiscard]] bool FamilyRuns(Family a_family) const { return FamilyWhyNot(a_family) == nullptr; }
	/// The header record's family bits (RayLibFamilies.hlsli kFam*) for this frame.
	[[nodiscard]] std::uint32_t FamilyBits() const;
	/// Diagnostics: one family's switch, tooltip and status line (New Rules group, alphabetical with R1 - R5); the Speculative group.
	void DrawFamilyItem(Family a_family);
	void DrawSpeculativeItems();
	void DrawExtraRanksItem();  // (R6, D9-55) "New Rules: Extra Ranks Without Crowding Test (R6)"
	void DrawLightSelectionFixItems();  // (R6 fix 54m) "New Rules: Light Selection: ..." (after "Light Selection (R6)", alphabetical)
	void DrawSpeculativeStatus(bool a_on, Family a_family, const char* a_familyName) const;
	[[nodiscard]] bool NewRayStart() const { return (NewRuleBits() & 1u) != 0u; }
	[[nodiscard]] bool NewCharacterTable() const { return (NewRuleBits() & 2u) != 0u; }
	/// (R3 / R4) The alpha material rule's families in effect (Backend FrameInput::alphaRules: bit 0 hair, bit 1 clothing): only on top of R1 and R2
	/// (their records are decided in R2's character query).
	[[nodiscard]] std::uint32_t AlphaRuleBits() const
	{
		if (NewRuleBits() != 3u)
			return 0u;
		return (settings.NewRuleHair ? RayTracingRT::kAlphaRuleHair : 0u) | (settings.NewRuleClothing ? RayTracingRT::kAlphaRuleClothing : 0u);
	}
	/// (R7) What the Backend's records carry (FrameInput::alphaRules): AlphaRuleBits, plus R7's world cut-out rule while "New Rules: Foliage" runs
	/// and the fur groups while "New Rules: Fur Shells" runs. Kept apart from AlphaRuleBits: the sun's product route (kFlagSunLayers) follows R3 / R4 only.
	[[nodiscard]] std::uint32_t AlphaRuleInput() const
	{
		return AlphaRuleBits() | (FamilyRuns(Family::kFoliage) ? RayTracingRT::kAlphaRuleWorld : 0u) | (FamilyRuns(Family::kFur) ? RayTracingRT::kAlphaRuleFur : 0u);
	}
	/// The traces' rules word (Params.y >> 10): Settings::RulesWord + RayOrigin.hlsli kRulesRayStart / kRulesCharTable / kRulesCarried.
	[[nodiscard]] std::uint32_t TraceRulesWord() const
	{
		const std::uint32_t bits = NewRuleBits();
		return settings.RulesWord() | (bits << 10) | ((bits & 2u) << 11) | (ActorMarks() ? 1u << 13 : 0u);
	}
	/// (R1 / R2) This frame's DepthMask carries the skin and actor marks for the new rules (PrepareDepthMask makes them in every path). False: its low
	/// bits are depth bits, and no kernel may read them as marks.
	[[nodiscard]] bool ActorMarks() const;
	/// (U1-3) The D3D11 consumers' no-answer counters (package/Shaders/Common/NoAnswerFill.hlsli kNaWord*: the fills and fall-backs decided in
	/// PV2, the remainder, RTAO's composite and SSRT's band resolve): one raw buffer, cleared on its first use in a frame (last frame's words are
	/// copied for the read-back then), read back a few frames late (ReadNaCounter). nullptr: it could not be created (the passes run, uncounted).
	ID3D11UnorderedAccessView* NaCounterUAV();
	/// (F2-D) The D3D11 no-answer fills' register of the entry's surface identity (NoAnswerFill.hlsli NaSurfId: NA_SURF_ID_REGISTER t28 in every
	/// D3D11 consumer -- PointNoAnswer.hlsli, RTAOCommon.hlsli, ssrt_raymarch.hlsl).
	static constexpr UINT kNaSurfIdSlot = 28;
	/// (F2-D) Binds the surface identity the last trace wrote (Backend SurfIdSRV; null when none) at kNaSurfIdSlot of the compute stage.
	void BindNaSurfId(ID3D11DeviceContext* a_context)
	{
		ID3D11ShaderResourceView* srv = backend.SurfIdSRV();
		a_context->CSSetShaderResources(kNaSurfIdSlot, 1, &srv);
	}

	/// (U1-3) The newest read-back of those words (per frame; -1 = not known) and its frame (0 = none).
	[[nodiscard]] const std::array<std::int64_t, 8>& NaCounterValues() const { return naCounterValues; }
	[[nodiscard]] std::uint32_t NaCounterFrame() const { return naCounterValuesFrame; }
	/// (contract S3) A character's own blended and alpha-tested garment (not hair) that this frame's shadow rays held as a caster: whose it is (OwnLayer.h;
	/// 0: any other geometry, or nothing bound for its fragments). Hooks.cpp puts it into State::ExtraShaderDescriptors::OwnLayer per draw.
	[[nodiscard]] std::uint32_t OwnLayerWord(const RE::BSGeometry* a_geometry) const
	{
		if (!ownLayerBound)
			return 0u;
		const auto* layer = characters.FindOwnLayer(a_geometry);
		if (!layer || !backend.CutoutTraced(layer->shape))
			return 0u;
		if (layer->key > RayTracingOwnLayer::kKeyMask)
			return 0u;
		return layer->key | (layer->carried ? RayTracingOwnLayer::kCarried : 0u) | (layer->npc && ownLayerSunPlayerOnly ? 0u : RayTracingOwnLayer::kSun);
	}
	/// (contract S3) The strength of the receiving character's own garments in a pass's character rays, as RayLibFilters.inl RL_F_CHARACTER_TABLE resolves
	/// them: by the alpha material rule (a_layers: the pass multiplies its layers; New Rules: Clothing on) or by Average Coverage (a_coverage) their
	/// Shadow Strength; else by partial transmission (a_stochastic) their whole alpha; else a raster test, whose drawn texels leave no light: 0,
	/// nothing to take off.
	[[nodiscard]] float OwnLayerStrength(bool a_layers, bool a_coverage, bool a_stochastic) const
	{
		if ((a_layers && (AlphaRuleBits() & RayTracingRT::kAlphaRuleClothing) != 0u) || a_coverage)
			return static_cast<float>(ClothStrengthByte()) / 255.0f;
		return a_stochastic ? 1.0f : 0.0f;
	}
	/// Own Clothing Cut-outs: Shadow Strength as every reader gets it: the sun's and the lamps' constants, RTAO's, and the garment's own fragments.
	[[nodiscard]] std::uint32_t ClothStrengthByte() const { return static_cast<std::uint32_t>(std::lround(std::clamp(settings.VisClothStrength, 0.0f, 1.0f) * 255.0f)); }
	// (53w) Lighting writes the actor mark into the G-buffer masks (Hooks.cpp sets State::ExtraShaderDescriptors::ActorMasksMark).
	[[nodiscard]] bool ActorMasksMark() const
	{
		if (loaded && NewRayStart() && RtWanted())
			return true;  // (R1 / R2) ActorMarks: a character pixel the receiver probe misses, the view model in first person
		return loaded && settings.PointBodyClothMark && settings.PointBodyCloth && (settings.PointBodyBeam || settings.PointBodyLamp) && settings.PointLights && RtWanted();
	}
	/// (47z) Keep Buildings in the Game's Sun Shadow Map: Deferred::CopyShadowData (the engine's sun shadow-mask draw), with the engine's
	/// cascade array: the array for the forward readers (t18, the shared capture) -- the merge with the kept casters when draws were
	/// redirected this frame, else a_cascades itself.
	ID3D11ShaderResourceView* ForwardShadowMap(ID3D11ShaderResourceView* a_cascades);
	[[nodiscard]] Status GetStatus() const { return status; }

	/// For the F7 frame trace: D3D12 GPU ms (last completed), CPU ms this frame, BLAS builds this frame.
	struct TraceSample
	{
		float gpuMs = -1.0f;
		float cpuMs = -1.0f;
		std::uint32_t builds = 0;
		std::uint32_t instances = 0;
	};
	[[nodiscard]] TraceSample GetTraceSample() const { return traceSample; }
	/// (45j) One line of the switches that matter for a profile (trace / F12 JSON headers).
	std::string DescribeForProfile() const;
	nlohmann::json DescribeJson() const;

private:
	// (R9 step 2) The layout and the fills moved to RayTracing/DenoiseCB.h (pure, shared with the dnreplay harness).
	using CombineCB = RayTracingDenoiseCB::CombineCB;
	STATIC_ASSERT_ALIGNAS_16(CombineCB);

	/// (45l) What a quality tier (or Custom) sets.
	struct QualityParams
	{
		std::uint32_t baseRays = 1, extraRays = 1;
		float coneDegrees = 0.27f;
		std::uint32_t smallFilterRadius = 1;    // the small Combine filter (Off)
		std::uint32_t tracePattern = 0, farPattern = 0;  // 0 full, 1 checkerboard, 2 half
		float falloffStart = 0.0f, falloffEnd = 0.0f;  // end <= start: no fall-off
		bool npcReduced = false;
		float denoiseRadius = 16.0f;
		std::uint32_t denoiseTaps = 6;
		bool denoiseHalf = false;
		float farDenoiseScale = 1.0f;
		float history = 12.0f;
		float clampSigma = 1.5f;
		float npcFullDistance = 0.0f;  // (47q) NPCs beyond it: body only, refit every other frame (0 = no limit)
	};
	QualityParams ResolveQuality() const;
	void CopyTierToCustom(int a_tier);
	/// (47n) What a point-light / RTAO tier (or Custom: the older keys) sets.
	struct PointTierParams
	{
		int k = 2, kInterior = 4, maxSources = 64;
		float distance = 4000.0f;
		bool alphaOutdoors = true;
		bool player = true, effects = true;  // (47q) tier knobs (Custom: PointLightsPlayer / PointLightsEffects)
	};
	struct AOTierParams
	{
		int detailRays = 1;
		float distance = 5000.0f;
		int broadRate = 1;  // (47q) 0 every pixel, 1 half, 2 one in four
		bool fullResFilter = false, temporalV2 = true, smoothNormals = true;
	};
	[[nodiscard]] PointTierParams ResolvePointTier() const;
	/// (53q) The slot 4 - 5 textures can be used with the current settings: lights per pixel above 4 (outdoors / indoors) or Extra Lights Where
	/// Crowded on. Reserve Up Front keeps / makes them only then.
	[[nodiscard]] bool PointWideMayBeUsed() const;
	[[nodiscard]] AOTierParams ResolveAOTier() const;
	void CopyPointTierToCustom(int a_tier);
	void CopyAOTierToCustom(int a_tier);
	/// (47q) The NPC rule's distance: the sun tier's; with the sun Off the point-light tier's, then RTAO's (0 = no limit).
	[[nodiscard]] float NpcFullDistance() const;
	/// (47n) The sun's shadows are traced (Sun Shadows not "Off").
	[[nodiscard]] bool SunOn() const { return settings.SunShadows; }
	/// (47n) Ray Tracing has something to do: on, and at least one of sun / point lights / RTAO not "Off" (else: as switched off).
	[[nodiscard]] bool RtWanted() const { return settings.Enabled && (settings.SunShadows || settings.PointLights || settings.AO); }
	// (47n) Sun Off outdoors: frames since it was picked (its sun-only textures go after a calm period).
	std::uint32_t sunOffFrames = 0;
	bool sunOffReleased = false;
	void ReleaseSunOnlyResources();
	/// (45l) The denoiser in effect. (53ad) DLSS RR only while it is chosen (the global route) and running; else the last non-RR choice.
	[[nodiscard]] DenoiserMode EffectiveDenoiser() const;
	/// (50b) The point-light denoiser in effect (PointDenoiserMode); (53ad) as EffectiveDenoiser.
	[[nodiscard]] int EffectivePointDenoiser() const;
	/// (53ad) The global RR route: the sun and the point lights follow Upscaling's Ray Reconstruction once per epoch (RRRoute::Reconcile).
	void SyncRRRoute();
	std::uint32_t rrSeenEpoch = 0xFFFFFFFFu;

	bool EnsureBackend();
	bool EnsureD3D11Resources(const D3D11_TEXTURE2D_DESC& a_maskDesc, bool a_maskTemp = true);
	/// (46q) The debug texture only while a debug view is on (Size Buffers to Render Resolution); false = not available.
	bool EnsureDebugColor();
	void ReleaseD3D11Resources();
	void Disable(Status a_status, std::string a_reason);
	void RunFrame();
	/// (47n) RunFrame's outdoor frame with Sun Shadows "Off": point lights and RTAO only (as RunInteriorFrame).
	void RunNoSunFrame(ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_mask, const float a_traceRect[4], double a_camX, double a_camY, double a_camZ,
		std::uint32_t a_width, std::uint32_t a_height, bool a_validate);
	bool ComputeRects(float o_traceRect[4], float o_coreRect[4], double a_camX, double a_camY);

	/// (A2, contract 2026-12-19) The D3D11 passes with a new-path twin: their depth normal from Common/SurfaceNormal.hlsli RtDepthNormal under RT_NEW_PATH,
	/// the former literal lines in the old variant. GetShader / GetShaderDefined (and the AONormalPrepCS sites) add RT_NEW_PATH for these files when the game
	/// was started with Visibility Rules New (VisibilityContractCompiled: latched at launch, so the define never changes on a visible frame). They go
	/// through the one compile queue: PrecompileAllVariants makes them at the game start with the same define lists (Util::PrecompileShaderVariant), and
	/// a later compile is counted by Util::RuntimeCompile like any other getter's.
	[[nodiscard]] bool A2NewPathTwin(const wchar_t* a_path) const;
	/// Appends RT_NEW_PATH to a compile's defines for a twin (the getters, PollAsyncShader and PrecompileAllVariants use the same lists, so the
	/// game start's precompile makes exactly the objects the getters ask for; NoteShaderCompile keeps the getter's own key).
	void A2NewPathDefines(const wchar_t* a_path, std::vector<std::pair<const char*, const char*>>& io_defines) const;
	void A2NewPathDefines(const wchar_t* a_path, std::vector<std::pair<std::string, std::string>>& io_defines) const;
	ID3D11ComputeShader* GetShader(winrt::com_ptr<ID3D11ComputeShader>& a_shader, const wchar_t* a_path, const char* a_name);

	// (54c review) Declared before the Backend so that it outlives it: ~Backend -> Shutdown runs the recorder hooks if the game quits mid-pair.
	RayTracingRT::Recorder pairRecorder;
	RayTracingRT::Backend backend;
	RayTracingScene::Scene scene;
	RayTracingCharacters::Characters characters;  // (45i)
	std::vector<RayTracingRT::SkinDraw> skinDraws;
	std::vector<float> skinBones;
	std::vector<RayTracingRT::Instance> instances;

	winrt::com_ptr<ID3D11ComputeShader> prepareCS;
	// (53r) No Patches on Bodies: PrepareCS RT_BODY_MARK (the skin mark in DepthMask's lowest bit), its constants (b1: last frame's
	// view-projection taking this frame's camera-relative positions), and whether this frame's point flags asked for it (PreparePointLights;
	// used and reset by PrepareDepthMask).
	winrt::com_ptr<ID3D11ComputeShader> prepareBodyCS;
	std::unique_ptr<ConstantBuffer> bodyMarkCB;
	bool bodyMarkThisFrame = false;
	// (contract S3) A garment layer's own share (OwnLayer.h): the table of this frame's constants and sources, its buffer (PS t69, with the surface
	// identity at t68: bound by BindOwnLayer after the trace, unbound with the point lights' views at every frame's start).
	RayTracingOwnLayer::Table ownLayerTable{};
	winrt::com_ptr<ID3D11Buffer> ownLayerBuffer;
	winrt::com_ptr<ID3D11ShaderResourceView> ownLayerSRV;
	bool ownLayerBound = false;
	bool ownLayerSunPlayerOnly = false;  // the sun's extra rays leave other actors out (their garments' share is not in every ray)
	bool bodyMarkMade = false;  // (53ac) this frame's PrepareDepthMask wrote the skin mark (the sun's own-body rule reads it only then)
	// (53v) No Shadow Ghost Next to Bodies: the tight mark this frame (BodyParams.y) and last frame's DepthMask copied before PrepareCS overwrites
	// it (t4: a static pixel's skin samples must show this surface last frame); depthMaskFrame / Size: the frame and size PrepareCS last wrote.
	bool bodyMarkTight = false;
	// (53w) Hair and Clothing: Works With Characters on Shadow Map: PrepareCS also writes the actor mark (BodyParams.w, DepthMask bit 1).
	bool bodyClothMark = false;
	winrt::com_ptr<ID3D11Texture2D> bodyPrevDepth;
	winrt::com_ptr<ID3D11ShaderResourceView> bodyPrevDepthSRV;
	D3D11_TEXTURE2D_DESC bodyPrevDepthDesc{};
	std::uint64_t depthMaskFrame = UINT64_MAX;
	std::uint32_t depthMaskWidth = 0, depthMaskHeight = 0;
	bool CopyBodyPrevDepth(ID3D11DeviceContext* a_context, std::uint32_t a_width, std::uint32_t a_height);
	winrt::com_ptr<ID3D11ComputeShader> combineCS;
	winrt::com_ptr<ID3D11ComputeShader> overlayCS;
	winrt::com_ptr<ID3D11ComputeShader> alphaMaskCS;  // (45h) 256x256 alpha copies
	ID3D11ComputeShader* GetShaderDefined(winrt::com_ptr<ID3D11ComputeShader>& a_shader, const wchar_t* a_path, const char* a_name, const char* a_define);
	bool alphaMaskRgba = false;                        // the variant alphaMaskCS was compiled as
	// (S3.3 follow-up) One compiled shader per copy format (R8, RGBA): both prewarmed in the top-up; alphaMaskCS points at the one in use.
	std::array<winrt::com_ptr<ID3D11ComputeShader>, 2> alphaMaskVariants;
	std::array<bool, 2> alphaMaskFailed{};
	std::unique_ptr<ConstantBuffer> combineCB;
	winrt::com_ptr<ID3D11Texture2D> maskTemp;  // the combined mask before it is copied over the engine's
	winrt::com_ptr<ID3D11UnorderedAccessView> maskTempUAV;
	winrt::com_ptr<ID3D11Texture2D> debugColor;  // debug view colour + opacity (RGBA8), written by CombineCS
	winrt::com_ptr<ID3D11UnorderedAccessView> debugColorUAV;
	winrt::com_ptr<ID3D11ShaderResourceView> debugColorSRV;
	// Last combined frame's camera (history reprojection). (45l) The 45j history textures are gone: Temporal
	// uses the Penumbra history (History4) now.
	float prevViewProj[16]{};
	float prevInvViewProj[16]{};  // (50g) its inverse (CameraViewProjInverse of the same frame)
	float prevViewProjUnjittered[16]{};  // (45l) SIGMA motion vectors
	double prevCamera[3]{};
	bool prevCameraValid = false;
	// (45k) Denoiser Penumbra: tiles (RGBA16F, 1/8 size), horizontal and final filter (RG16F), history ping-pong (RGBA16F).
	struct DenoiseTexture
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	};
	// (45l) denoiseHalfIn: the half-resolution filter input (RG16F); denoiseH / denoiseOut are half size when denoiseIsHalf.
	DenoiseTexture denoiseTiles, denoiseH, denoiseOut, denoiseHalfIn, history4[2];
	// (U1-3) CombineCS's "fallen back" plane (R8, the mask's work size): 1 where the sun trace had no answer and no valid neighbour filled it
	// (the engine's mask stands there), bound for Lighting at PS t66 (LightLimitFix.hlsli A1SunAnswered) with this frame's mask.
	DenoiseTexture sunFallback;
	std::uint32_t sunFallbackWidth = 0, sunFallbackHeight = 0;
	bool denoiseIsHalf = false;
	std::uint32_t history4Index = 0;
	bool history4Valid = false;
	std::uint64_t denoiseBytes = 0;
	bool EnsureDenoiser(bool a_half);
	void ReleaseDenoiser();
	winrt::com_ptr<ID3D11ComputeShader> denoiseTileCS, denoiseHCS, denoiseVCS, denoiseHalfHCS, denoiseHalfVCS;
	// (45l) Denoiser NRD SIGMA: its own NRD instance (not the SSRT ones) and its inputs / output.
	std::unique_ptr<NRDReblurIntegration> sigma;
	DenoiseTexture sigmaViewZ, sigmaNormal, sigmaMotion, sigmaPenumbra, sigmaOut;
	winrt::com_ptr<ID3D11ComputeShader> sigmaPrepCS;
	winrt::com_ptr<ID3D11ComputeShader> sigmaThinPrepCS;  // (50i) SIGMA_THIN_TRACE: SIGMA: Shadow From Trace Only (No N.L Forcing)
	std::uint64_t sigmaBytes = 0;
	std::uint32_t sigmaFrame = 0;
	bool sigmaHistoryValid = false;
	std::string sigmaFault;
	// (R9 D-15, S3.2 Q7) Denoiser Penumbra failed this session (a shader or its textures): the sun runs as Off until the Denoiser is picked again
	// or the game restarts. Never written into the saved settings.
	std::string sunPenumbraFault;
	float sigmaPrevWorldToView[16]{}, sigmaPrevProj[16]{};
	float sigmaPrevJitter[2]{};
	std::uint16_t sigmaPrevRect[2]{};
	bool EnsureSigma();
	void ReleaseSigma();
	bool RunSigma(const float a_toSun[3]);
	// (45l) The second half of a traced frame (the D3D11 wait for the trace, Screen Space Shadows, the
	// denoiser, the combine), run right after the trace (Late Sync off) or after every other prepass.
	struct PendingFrame
	{
		bool active = false;
		std::array<std::uint8_t, sizeof(CombineCB)> cbBytes{};  // the frame's CombineCB (bytes: no alignment padding here)
		std::uint32_t combineFlags = 0;
		std::uint32_t width = 0, height = 0;
		bool writeSSS = false, debug = false, penumbra = false, spatial = false, half = false, sigma = false, sssNonRT = false;
		bool interior = false;  // (46c) point lights only: no sun combine
		std::uint32_t sunTraceFlags = 0;  // (50i) TraceShadowsCS flags of this frame (the sun capture's record)
		bool noSun = false;     // (47n) outdoors with the sun "Off": point lights / RTAO only (no combine, no mask channels)
		bool traceSync = true;  // (46h) FinishFrame waits for the trace (false: an interior frame with RTAO only; the AO wait covers it)
		bool splitSun = false;  // (46m) Split Trace Sync: the sun fence first (shadow mask passes), the rest before the point lights' denoiser
		float biasConstant = 0.0f, biasPerUnit = 0.0f;
		float toSun[3]{};
		double camera[3]{};
		float viewProj[16]{}, viewProjUnjittered[16]{};
		float invViewProj[16]{};  // (50g) CameraViewProjInverse (jittered, camera-relative): the history frame's rays for PointDenoiseV2CS PL_MATCH
	};
	PendingFrame pending;
	void FinishFrame();
	void ReportFrame();
	/// (45n) Early Prep (LatchFrame): characters and this frame's builds / skinning on the D3D12 queue.
	void RunEarlyPrep();
	bool earlyThisFrame = false;       // PrepareFrame succeeded this frame
	bool charactersUpdatedEarly = false;  // characters.Update / CollectDraws already ran this frame
	float earlyCpuMs = 0.0f;           // CPU of RunEarlyPrep this frame
	float earlyCharactersMs = 0.0f;
	std::int64_t frameStart = 0;
	float prepassCpuMs = 0.0f;
	QualityParams lastQuality{};
	DenoiserMode lastEffectiveDenoiser = DenoiserMode::Off;
	DenoiserMode denoiserStableMode = DenoiserMode::Off;  // (46p) the effective denoiser and for how many frames it has held
	int denoiserStableFrames = 0;
	// (45k) Screen Space Shadows drawn by us this frame (non-RT casters only).
	bool sssClaimed = false;
	// (54n F) Status of "Screen Space Shadows: Skip Ray-Traced Casters": the frame of the last mask march drawn by us, and its switch.
	std::uint32_t sssDrawnFrame = UINT32_MAX;
	bool sssDrawnSkip = false;
	// (45k) Loading screens and the warm-up after them.
	std::atomic<bool> loadingOpen{ false };
	std::atomic<bool> loadingClosed{ false };  // set by the menu event, consumed on the render thread
	// (46g) Black: the loading screen closed, the screen is still black (Fader Menu open). Nothing visible: large
	// budgets, the hand-off and the first traced frames (denoiser history) happen here when the scene is ready.
	// WarmUp: visible, not handed off yet (moderate budgets). Play: handed off (the fade may still run).
	enum class Phase
	{
		Play,
		Loading,
		WarmUp,
		Black
	};
	Phase phase = Phase::Play;
	std::int64_t warmUpStart = 0;      // QPC when the loading screen closed
	float fade = 1.0f;                 // RT result fade-in after a loading screen
	std::uint32_t loadShapesAtOpen = 0, loadShapesAtClose = 0, loadBuildsAtOpen = 0, loadBuildsAtClose = 0;
	float lastTimeToReadyMs = -1.0f;
	std::string lastLoadingSummary;
	void UpdatePhase();
	// (46g) Transitions: the Fader Menu (black screen after a loading screen), the one global hand-off, the late batch.
	std::atomic<bool> faderOpen{ false };
	bool blackScreen = false;          // this frame: after a loading screen, the Fader Menu still open (F7 rt_black)
	bool inTransition = false;         // from the loading screen opening until the late batch is handed off
	bool handedOff = true;
	std::int64_t handOffQpc = 0;
	bool lateHold = false;             // after the hand-off: items not ready then wait for one late batch
	std::int64_t lateHoldUntil = 0;
	void HandOffNow(const char* a_when);
	/// (46g) Loading / black screen, or visible before the hand-off: capture, builds, character uploads, pool growth; no trace.
	void TransitionFrame();
	struct TransitionPhaseLog
	{
		std::uint32_t frames = 0;
		double wallStartQpc = 0.0, wallEndQpc = 0.0;
		double rtCpuMs = 0.0;
		std::uint64_t buildsAtStart = 0, buildsAtEnd = 0;
		std::uint64_t uploadsAtStart = 0, uploadsAtEnd = 0;
		std::uint64_t poolBlocksSync = 0, poolBlocksAsync = 0;
		std::uint32_t shapesAtEnd = 0;
		bool seen = false;
	};
	// [0] loading screen, [1] black screen, [2] (46n) fading in before the hand-off, [3] visible before the hand-off, [4] the first 3 s after it.
	std::array<TransitionPhaseLog, 5> transitionLog{};
	int transitionLogSlot = -1;
	std::int64_t transitionLogEndQpc = 0;
	std::string handOffSummary;
	void TransitionLogFrame(float a_rtCpuMs);
	void TransitionLogFlush();
	std::uint32_t beginFrameIndex = UINT32_MAX;  // (46g) frame of the last Backend::BeginFrame
	bool handOffThisFrame = false;               // (46g) F7 rt_handoff
	/// (46k) The destination (not the place left) is captured and built: no flush pending, every attached cell of the grid in the
	/// scene and complete, none still attaching, the player inside a captured cell, the build / upload queues empty.
	[[nodiscard]] bool DestinationReady(double a_sinceCloseMs) const;
	// (46k) Transition events (recorded by the event sinks on any thread, guarded by eventsMutex) and the loading pump.
	using TransitionEvents = RayTracingArrival::TransitionEvents;
	mutable std::mutex eventsMutex;
	TransitionEvents events;                                                      // guarded by eventsMutex
	std::vector<std::pair<const RE::TESObjectCELL*, std::int64_t>> cellEvents;  // guarded by eventsMutex
	std::atomic<std::int64_t> faderOpenQpc{ 0 }, faderCloseQpc{ 0 };
	std::atomic<std::uint32_t> renderThreadId{ 0 };  // the thread that renders the world (Prepass), the main thread in SE
	std::uint32_t lastPrepassFrame = UINT32_MAX;     // State::frameCount of the last Prepass (a world frame)
	bool pumpThisFrame = false;                      // F7 rt_pump
	float pumpCpuMs = 0.0f;
	std::uint32_t pumpFrames = 0, pumpForeignFrames = 0, pumpMidTeleport = 0;  // this transition
	double pumpCpuTotalMs = 0.0;
	bool pumpForeignLogged = false;
	std::int64_t pumpOpenSeen = 0;  // the loading screen the pump counters belong to (TransitionEvents::loadingOpen)
	// (46n) Preparation on the main thread from TESCellFullyLoadedEvent (behind the loading screen). Counters of this transition.
	struct CellEventLog
	{
		std::uint32_t events = 0;       // events while a loading screen was up and the path was on
		std::uint32_t steps = 0;        // steps run
		std::uint32_t skipped = 0;      // steps not run (backend not ready, a D3D11 wait pending, ...)
		std::uint32_t midTeleport = 0;  // steps run between the teleport's start and finish
		std::uint32_t cellsCaptured = 0;  // cells the scene took in during the steps (gate: captured)
		std::uint32_t shapes = 0;       // shapes captured during the steps
		std::uint64_t builds = 0;       // BLAS built during the steps
		double cpuMs = 0.0, maxMs = 0.0;
		std::string lastSkip;
	};
	CellEventLog cellEventLog;
	std::int64_t cellEventOpenSeen = 0;
	bool cellEventActive = false;     // re-entrancy guard
	bool cellEventBroken = false;     // a fault in a step: the path stays off for the session
	std::atomic<std::uint32_t> cellEventForeign{ 0 };  // events on another thread than the world's (nothing done there)
	std::atomic<bool> cellEventForeignLogged{ false };
	std::string cellEventFault;       // set by a faulting step (main thread), acted on by the next Prepass
	/// From OnCellFullyLoaded: one budgeted step on the world's thread while a loading screen is up.
	void PrepareOnCellEvent();
	/// The step itself (capture, pools, BLAS builds; D3D12 only, nothing D3D11). Called through an SEH guard.
	void CellEventStep(float a_budgetMs);
	static void CellEventStepThunk(void* a_self);
	float cellEventBudgetMs = 0.0f;
	/// (46n) The fade-in after the loading screen: 1 for the first second while the Fader Menu is open, then down to 0 at 3 s.
	[[nodiscard]] float FadeInFactor(double a_sinceCloseMs) const;
	float lastFadeFactor = 0.0f;
	bool eventSinksRegistered = false, playerSinkRegistered = false;
	std::string lastEventsSummary;  // the last transition's events line (page)
	std::int64_t activeNoBlasSince = 0;  // (46k) status active while no BLAS exists (should never last)
	bool activeNoBlasLogged = false;
	void RegisterEventSinks();
	/// The player has arrived during this transition (the teleport finished, or the game loaded).
	[[nodiscard]] bool Arrived() const;
	/// Fully-loaded cells queued by the event sink go to the scene (only during a transition, only those after it began).
	void DrainTransitionEvents();
	/// Behind a loading screen, from Reset(): capture / build / prepare characters, no trace.
	void LoadingPump();
	/// Ray Tracing switched off (Prepass, or the pump during a loading screen): the scene, the pools and the states go.
	void SwitchedOffFrame();
	/// Prepass after the phase update: the transition frame or the traced frame, then the end of the frame.
	void PrepassFrame();
	/// The events line once the transition is over (also with Ray Tracing off: the control run).
	void MaybeLogTransitionEvents();
	std::string DescribeTransitionEvents(const TransitionEvents& a_events) const;
	// (46g) The window beams of last frame's slots (their sampled-cone counters are read back a few frames later).
	std::uint64_t beamSamplesSeen = 0;
	std::array<const RE::BSLight*, 64> lastSlotBeams{};
	// (46n) One line per interior after its warm-up: how much of each window beam's sampled cone was blocked (with the 46n chunk split
	// expected well below 100 %). Collected from read-back 60 to 300 frames after "Interior ready".
	struct BeamShare
	{
		std::uint64_t traced = 0, blocked = 0;
	};
	std::unordered_map<const RE::BSLight*, BeamShare> beamShares;
	std::uint32_t beamShareFrom = 0, beamShareUntil = 0;
	bool beamSharePending = false;
	void UpdateBeamShares();
	/// (46n) Window Beam Culling in effect: fixed (47m) at "Faces Toward the Room" (1).
	[[nodiscard]] static constexpr int EffectiveBeamCull() { return 1; }
	/// Off, Penumbra, DLSS RR or SIGMA; anything else (the removed Temporal = 1) reads as Penumbra.
	[[nodiscard]] static int ValidDenoiser(int a_value)
	{
		return (a_value == 0 || (a_value >= 2 && a_value < static_cast<int>(DenoiserMode::Count))) ? a_value : static_cast<int>(DenoiserMode::Penumbra);
	}
	[[nodiscard]] DenoiserMode CurrentDenoiser() const { return static_cast<DenoiserMode>(ValidDenoiser(settings.Denoiser)); }
	/// (53ad) A pick in the sun (a_point false) or point-light Denoiser list, a_previous the value before: the global RR route
	/// (RRRoute::Pick). DLSS RR turns Upscaling's Ray Reconstruction on (every participant follows); anything else is remembered as this
	/// page's choice and, while RR was on, turns it off (the other participants return to their last non-RR choice).
	void OnDenoiserPicked(bool a_point, int a_previous);
	// (45j) CPU split of the last frame (also in the F7 trace), smoothed and worst for the page.
	struct CpuSplit
	{
		float total = 0, scene = 0, characters = 0, instances = 0, missed = 0, execute = 0, d3d11 = 0, endFrame = 0;
	};
	CpuSplit cpuLast{}, cpuSmoothed{}, cpuWorst{};
	void PublishCpuSplit();
	RayTracingScene::SceneConfig SceneConfigFromSettings() const;
	D3D11_TEXTURE2D_DESC maskDesc{};
	bool maskDescValid = false;       // (47n) maskDesc holds the current size (MaskTemp itself may be absent: sun Off)
	std::uint64_t maskTempBytes = 0;  // (47n)
	std::uint64_t d3d11Bytes = 0;
	bool typedUavLoadR8 = false;

	Status status = Status::Off;
	std::string statusReason;
	std::string lastFailureReason;  // shown again if the start-up is not retried (45d)
	bool backendTried = false;
	// (54o) The deferred start: where it began, when, how long until ready, the frames it was not ready on.
	bool BeginDeferredStart(const char* a_where);
	std::string bgStartWhere;
	std::int64_t bgStartQpc = 0;
	double bgReadyMs = -1.0;       // start to published
	std::uint32_t bgLateFrames = 0; // frames that wanted ray tracing while the pipelines were not ready (no loading screen to wait behind)
	std::string bgLateLast;         // where the last one was
	bool activeThisFrame = false;
	bool sunMaskWrittenThisFrame = false;  // (47h) FinishFrame merged the trace into the engine's sun shadow mask this frame
	std::uint32_t sunMaskFrame = UINT32_MAX;  // (47h) State::frameCount of that frame
	bool combinedThisFrame = false;
	bool filterLatched = false;
	bool loadingFlushRegistered = false;
	std::uint32_t frameIndex = 0;
	std::uint32_t lastOverlayFrame = UINT32_MAX;
	float filterRect[4]{};
	float lastCpuMs = 0.0f;
	TraceSample traceSample{};
	std::uint32_t latchedWithoutTrace = 0;  // (45e) frames whose shadow map left casters out but that could not trace (should stay 0)
	bool overVramBudget = false;
	Status loggedStatus = Status::Off;
	// (46i) "Loading the scene" for long while playing: one diagnostic line (scene, build queue, pools, phase).
	std::int64_t waitingSinceQpc = 0;
	bool waitingLogged = false;
	void LogStuckWaiting();
	std::int64_t lastTlasLog = 0;  // (45f) QPC of the last TLAS summary in the log (0 = log on the next active frame)
	// (45h) Alpha-tested casters (45j: Foliage / Cut-outs): as last seen (a change by the user clears an
	// old fault) and why they were switched off automatically (shown on the page).
	bool alphaRequested = false;
	std::string alphaOffReason;
	void UpdateAlphaCasters();
	void ApplyAttrBudget();  // (54g review NIT4) the attribute buffer's cap / VRAM growth (UpdateAlphaCasters and CellEventStep)
	// (45i) Characters: likewise.
	bool charactersRequested = false;
	std::string charactersOffReason;
	void UpdateCharacters();
	// (47l) Foliage sway: likewise (a wind fault switches FoliageSway off); this frame's wind into an RT frame input.
	bool windRequested = false;
	std::string windOffReason;
	void FillWind(RayTracingRT::FrameInput& a_input);
	// (47q) Static chunks per cell / overlap (F7, F12): refreshed every 120 frames.
	std::uint32_t chunkStatsFrame = UINT32_MAX;
	std::uint32_t chunkStatsCells = 0;
	float chunkStatsPerCell = 0.0f, chunkStatsOverlap = 0.0f;

	// (46b) Point-light shadows.
	// (R9 step 2) The layout, the flag bits and the fill moved to RayTracing/DenoiseCB.h (pure, shared with the dnreplay harness).
	using PointDenoiseCB = RayTracingDenoiseCB::PointDenoiseCB;
	static constexpr std::uint32_t kCleanHistIsPrev = RayTracingDenoiseCB::kCleanHistIsPrev;  // (50f) PointDenoise*CS PL_CLEAN: HistDist holds the last rendered frame's distances
	// (50f) The matrices the game wrote each frame's motion vectors with (recorded at every Prepass; the moving test of frame N uses frame
	// N - 1's record: the motion vectors it reads are that frame's).
	using MotionFrame = RayTracingDenoiseCB::MotionFrame;
	std::array<MotionFrame, 2> motionFrames{};
	void RecordMotionFrame();
	// (50f) Per-frame counts of the PL_CLEAN variants (u8: pixels with a traced light, moving test run, moving), read back a few frames late.
	winrt::com_ptr<ID3D11Buffer> pointCleanCounter;
	winrt::com_ptr<ID3D11UnorderedAccessView> pointCleanCounterUAV;
	static constexpr std::uint32_t kPointCleanRing = 4;
	std::array<winrt::com_ptr<ID3D11Buffer>, kPointCleanRing> pointCleanStaging;
	std::array<std::uint32_t, kPointCleanRing> pointCleanStagingFrame{};  // frame written (0 = empty)
	std::uint32_t pointCleanCursor = 0;
	bool pointCleanCounterFailed = false;
	std::uint32_t pointCleanStats[4]{};      // the newest read-back ((50g) [3] uncovered pixels, PL_MATCH; 0 otherwise)
	std::uint32_t pointCleanStatsFrame = 0;  // ... its frame (0 = none)
	bool pointCleanStatsNew = false;         // ... arrived this frame (F7 shows it once, with its age)
	ID3D11UnorderedAccessView* PointCleanCounterBegin();
	void PointCleanCounterEnd();
	void ReadPointCleanStats();
	void ReleasePointCleanCounter();
	// (R9 telemetry, specs\spec-r9.md 4.3, G7) PointDenoiseV2StabCS PL_TEL's 16 words (moving / static history-length bins, gap and clip sums):
	// cleared before the Stab pass, copied after it, read back a few frames late (as the moving-pixel counter). Run under New Rules only,
	// whatever the overlay shows. pv2TelFailed: the buffer could not be created (counts -1); pointV2TelFailed: the PL_TEL variants failed.
	winrt::com_ptr<ID3D11Buffer> pv2Tel;
	winrt::com_ptr<ID3D11UnorderedAccessView> pv2TelUAV;
	std::array<winrt::com_ptr<ID3D11Buffer>, kPointCleanRing> pv2TelStaging;
	std::array<std::uint32_t, kPointCleanRing> pv2TelStagingFrame{};
	std::uint32_t pv2TelCursor = 0;
	bool pv2TelFailed = false, pointV2TelFailed = false, pv2TelRan = false;
	std::uint32_t pv2TelWords[16]{};
	std::uint32_t pv2TelFrame = 0;  // frame of the newest read-back (0 = none)
	ID3D11UnorderedAccessView* Pv2TelBegin();
	void Pv2TelEnd();
	void ReadPv2Tel();
	void ReleasePv2Tel();
	// (U1-3) NaCounterUAV's buffer, its staging ring and the frame it was last cleared in.
	winrt::com_ptr<ID3D11Buffer> naCounter;
	winrt::com_ptr<ID3D11UnorderedAccessView> naCounterUAV;
	std::array<winrt::com_ptr<ID3D11Buffer>, kPointCleanRing> naCounterStaging;
	std::array<std::uint32_t, kPointCleanRing> naCounterStagingFrame{};
	std::uint32_t naCounterCursor = 0;
	std::uint32_t naCounterClearedFrame = 0;  // 0 = never used
	bool naCounterFailed = false;
	std::array<std::int64_t, 8> naCounterValues{ -1, -1, -1, -1, -1, -1, -1, -1 };
	std::uint32_t naCounterValuesFrame = 0;
	void ReadNaCounter();
	void ReleaseNaCounter();
	/// (R9) R9's telemetry runs: New Rules (master) and Penumbra v2 denoising the point lights this frame.
	[[nodiscard]] bool R9Running() const;
	void FillPv2Telemetry(Util::FrameTrace::RayTracingDetail& a_detail) const;
	// (50f) Per-frame point-light outcome (F7 rt_pl_drop_reason; kPLDrop*), the log line for short drop-outs, early-out counts.
	enum PointDrop : int
	{
		kPLDropNotRunning = -1,  // point lights off / not traced in this state (switched off, loading, no interior trace wanted)
		kPLDropOk = 0,
		kPLDropNotTraced = 1,     // the frame was not traced (status, no trace this frame)
		kPLDropBusy = 2,          // no free D3D12 command context
		kPLDropEarlySkin = 3,     // traced and denoised, but without the characters (Early Prep skinning did not pair)
		kPLDropPrepare = 4,       // PreparePointLights returned false (no light selected, resources)
		kPLDropFinishFrame = 5,   // FinishFrame left before the point lights (results not bound)
		kPLDropFinishPoints = 6,  // FinishPointLights left before the denoiser (results not bound)
		kPLDropNoHistory = 7,     // denoised, but without history (the frame after a drop-out, a reset)
		// (50l) The "not traced" frames split by where they stopped (50f counted them all as 1):
		kPLDropNoTargets = 8,     // the frame's shadow mask / depth copy / D3D11 work textures / render size were not available
		kPLDropNoScene = 9,       // nothing to trace in yet (interior not captured, cells not loaded, no sun light outdoors)
		kPLDropSubmitFailed = 10, // the trace could not be recorded / handed to the D3D12 queue (not for want of a context: that is 2)
		kPLDropNoPointList = 11,  // the trace went out without the point lights (their upload buffer or textures were missing)
	};
	/// (50l) A frame that wanted point lights (pointDrop still the default "not traced") stopped here: name the reason.
	void NotePointStop(int a_code)
	{
		if (pointDrop == kPLDropNotTraced)
			pointDrop = a_code;
	}
	// (50l) The per-frame log line of frames that wanted point lights but did not use them (NotePointOutcome): rate limit.
	std::int64_t pointMissLogWindowQpc = 0;
	std::uint32_t pointMissLogLines = 0, pointMissLogSuppressed = 0;
	void LogPointMiss(bool a_earlySkin = false);  // (50p) D3: a_earlySkin = reason 3 on a denoised frame
	/// (50p) "HH:MM:SS.mmm (game HH:MM), frame N" (the 50l lines' prefix).
	static std::string LogStamp();
	/// (50p) D1 / D2: the backend's character-group events and Characters' events, rate-limited (12 lines / 10 s). ReportFrame.
	void LogCharacterEvents();
	std::int64_t charLogWindowQpc = 0;
	std::uint32_t charLogLines = 0, charLogSuppressed = 0;
	static const char* PointDropName(int a_code);
	static constexpr std::uint32_t kPointMissLogRun = 4;  // (50l) frames of one gap that are logged (the 4th says the rest is not)
	int pointDrop = kPLDropNotRunning;
	bool pointHistoryUsed = false;   // this frame's denoiser had last frame's history
	bool pointEarlySkin = false;     // this frame's trace went out without the characters (Backend earlySkinMismatchFrames moved)
	/// (50f) Right after ExecuteFrame: the drop reason of a trace that did not go out, the carried history, the sticky state of one that did.
	void NotePointTrace(const RayTracingRT::FrameInput& a_input, bool a_traced, std::uint32_t a_busyBefore, std::uint32_t a_skinBefore);
	std::uint32_t finishFrameEarlyOuts = 0, finishPointEarlyOuts = 0;
	bool pointGoodLast = false;      // the last frame that wanted point lights denoised them
	std::uint32_t pointDropRun = 0;  // frames in a row without them since then
	int pointDropRunReasons[3]{};
	std::uint32_t pointShortDrops = 0, pointShortDropsLogged = 0;
	std::int64_t pointDropLogQpc = 0;
	void NotePointOutcome();
	// (50f) History across a frame that could not trace: the point trace was prepared but not submitted (no FinishFrame ran, so the camera
	// of the history is still prevViewProj): the history stays valid; the slot motion of the selection made for it is carried to the next
	// denoise (a slot reassigned in between drops its history there).
	bool pointSkippedTrace = false;
	std::array<std::uint8_t, RayTracingPointLights::kMaxSources> pointMotionCarry{};
	bool pointMotionCarryOn = false;
	void CarrySkippedMotion();
	std::uint32_t pointHistFrame = 0;  // State::frameCount of the last denoise (its HistDist is the moving test's when it was last frame)
	// (50f) The trace's own count of pixels with a traced light (Backend read-back word 3): the game frame of each point trace (by its
	// serial), the newest read-back shown once in F7 (rt_pl_id_pixels / rt_pl_id_age).
	std::array<std::pair<std::uint64_t, std::uint32_t>, 16> pointTraceFrames{};
	std::uint64_t pointIdReadSeen = 0;
	// (50f) The sticky selection's camera and slot 4 - 5 state of this frame's point trace: kept only once the trace was submitted (a
	// trace that did not run left PLIdx / PLWide with the older trace's ids: the next one reprojects those from the older camera).
	float pointNextViewProj[16]{};
	float pointNextJitter[2]{};
	double pointNextCamera[3]{};
	bool pointNextWide = false;
	void CommitPointTraceState();
	RayTracingPointLights::Selector pointSelector;
	std::array<RayTracingPointLights::GpuSource, RayTracingPointLights::kMaxSources> pointSources{};
	// (53s) Merge Far Lights: Not Through Walls: this frame's wall-test records, the last read-back fed to the selection, and the scene epoch
	// (a transition / hand-off: the cached results are for the old scene).
	std::array<RayTracingPointLights::GpuSource, RayTracingPointLights::kPairRays> pointPairs{};
	std::uint64_t pairEpoch = 0;
	// (R6, specs\spec-r6-r8.md 2) New Rules: Light Selection: the producer (R6Producer.h), this frame's group-only records (Backend kPointGroupRecord,
	// in PointLightInput::pairs while it runs), the family header and records (Backend kPointHeaderRecord, PointLightInput::families; zeros = no
	// family), whether it produced this frame's table, why not (a runtime reason for the status line; null = none), its resolve pass (PointResolveCS:
	// the blended slot values Lighting, PointMaskCS and the effect draws read; the denoiser keeps its own history) and the F7 counters.
	RayTracingR6::Producer pointR6;
	std::array<RayTracingPointLights::GpuSource, RayTracingR6::kGroupRecords> pointGroup{};
	std::array<std::uint8_t, RayTracingRT::kPointFamilyRecords * 64> pointFamilies{};
	bool pointR6ThisFrame = false;  // the producer made this frame's table and the header carries kFamLightSelection
	bool pointR6Last = false;       // the last selection was the producer's (a switch either way clears both selections)
	const char* pointR6Fault = nullptr;  // the band texture / resolve shader / textures failed (this session)
	DenoiseTexture pointResolved, pointResolvedWide;
	DenoiseTexture pointResolvedFx, pointResolvedFxWide;  // (R6, DLSS RR) the effect draws' filtered copy, resolved the same way
	winrt::com_ptr<ID3D11ComputeShader> pointResolveCS;
	bool pointResolvedBound = false;  // t40 / t46 hold the resolved values this frame
	bool pointResolvedFxReady = false;  // (R6, DLSS RR) pointResolvedFx holds this frame's resolved filtered copy (BindEffectPointVisibility)
	// (R6) Resolve failures: this frame's trace went out with band weights but the resolve did not run (no remainder bound, a failed pass): the
	// slots are shown as traced (band weight forced to 1: a slot shows its own ray, every light without a traced slot reads the ratio). Counted.
	bool pointResolveFailedThisFrame = false;
	std::uint64_t pointResolveFailures = 0;  // this session
	const char* pointResolveFailWhy = nullptr;  // the last failure's reason
	bool EnsurePointResolve(std::uint32_t a_width, std::uint32_t a_height, bool a_wide, bool a_effects = false);
	void ReleasePointResolve();
	bool ResolvePointBand(ID3D11ShaderResourceView* a_slots, ID3D11ShaderResourceView* a_wide, ID3D11ShaderResourceView* a_remainder, bool a_effects = false);
	struct R6TraceCounters
	{
		std::uint64_t enter = 0, leave = 0, fadeDropped = 0, capLights = 0, frames = 0;
	} r6Trace;
	// (53am) Window Beams: Softness From the Opening: the per-beam fits of this interior, this frame's probe + opening records (Backend
	// kPointOpeningProbeRecord..), the last read-back fed, and the readout (beams with a soft opening / kept crisp / none, this frame).
	RayTracingBeamOpening::Tracker beamOpenings;
	std::array<RayTracingBeamOpening::Record, RayTracingRT::kPointOpeningProbes + RayTracingRT::kPointOpenings> beamOpeningRecords{};
	std::uint64_t beamOpeningSamplesSeen = 0;
	bool beamOpeningThisFrame = false;  // some traced source has an opening record this frame (the trace's flag, the denoisers' reference tan)
	struct BeamOpeningStats
	{
		std::uint32_t beams = 0, soft = 0, masked = 0, patterned = 0, none = 0, pending = 0, aimed = 0;
	} beamOpeningStats;
	void UpdateBeamOpenings(const float a_traceRect[4], double a_camX, double a_camY, double a_camZ, bool a_interior, std::uint32_t a_scan);
	/// (53am) The tan the denoisers read for soft beams this frame (PLExtra.w): kTanMax with openings (samples encode their own tan), else the slider.
	[[nodiscard]] float PointBeamDenoiseTan() const { return beamOpeningThisFrame ? static_cast<float>(RayTracingBeamOpening::kTanMax) : pointBeamTan; }
	RayTracingRT::PointLightInput pointInput{};
	// (53aj) Hair: Own Shadow Rays: this frame's hair-pass input (PrepareHair), its tag (0 = none), and what is bound at t56 for Lighting.
	RayTracingRT::HairInput hairInput{};
	std::uint32_t hairTagThisFrame = 0;
	bool hairBound = false;
	std::uint32_t hairBoundTag = 0;
	std::uint32_t hairBoundFrame = UINT32_MAX;
	std::string hairStatus;  // (53ax) the menu status line under "Hair: Own Shadow Rays" (PrepareHair)
	// (S4) The visibility contract (VisibilityContract.cpp): the launch value of VisibilityRules, the D1 forward records (t54 / t58, render size,
	// created on first use in the New build), the translation shader, an input generation (bumped when t56 or t41 is rebound) and what was
	// translated, the Diagnostics view (not saved) and the status line.
	mutable std::once_flag vcOnce;
	mutable bool vcCompiled = false;
	DenoiseTexture vcRecordA, vcRecordB;
	std::uint32_t vcRecordWidth = 0, vcRecordHeight = 0;
	winrt::com_ptr<ID3D11ComputeShader> vcForwardCS;
	std::unique_ptr<ConstantBuffer> vcForwardCB;
	std::string vcFault;  // (S4 review S4) why the New build runs the legacy arm this session (empty: no fault)
	std::uint32_t vcInputGeneration = 1;
	std::uint32_t vcTranslatedGeneration = 0;
	std::uint32_t vcTranslatedFrame = UINT32_MAX;
	std::uint32_t vcTranslatedTag = 0;
	std::uint32_t vcRecordsFrame = UINT32_MAX;  // the last frame whose records were written (F7 vc_arm)
	bool vcBound = false;
	std::uint32_t vcDebugView = 0;
	std::string vcStatus = "off";
	bool pointThisFrame = false;     // the point-light trace was submitted with this frame's trace
	bool pointWaterOn = true;         // (47o) Point Light Shadows on Water (permanent): false only after its resources failed this session
	// (A2) The frame each pass last ran with One Start in Every Pass (for its status line: "running" only for a pass that ran with it).
	std::uint32_t oneStartReflectFrame = UINT32_MAX;
	std::uint32_t oneStartHairFrame = UINT32_MAX;
	std::uint32_t oneStartWaterFrame = UINT32_MAX;
	bool pointRequested = false;
	std::string pointOffReason;       // why they were switched off automatically
	std::uint32_t pointK = 0;         // K of this frame's trace (0 = none)
	std::uint64_t pointBeamMask = 0;  // (46o) source slots of this frame's trace that are window beams
	float pointBeamTan = 0.0f;        // (46o) tan of the window-beam softness this frame (0 = 46n)
	std::uint64_t pointEmitterMask = 0;  // (46x) source slots with their own emitter radius (direct fills without a window spot)
	float pointEmitterRadius = 0.0f;     // (46x) ... that radius
	float pointCpuMs = 0.0f;
	// Denoiser outputs (also the history, ping-pong): visibility per slot, sources per slot, distance.
	DenoiseTexture pointVis[2], pointIdx[2], pointDist[2];
	std::uint32_t pointWrite = 0;
	bool pointHistoryValid = false;
	bool pointDenoised = false;       // FinishPointLights ran this frame (the history is next frame's)
	bool pointBound = false;          // t40 / t41 of the pixel shaders hold pointVis / pointIdx
	std::uint64_t pointD3D11Bytes = 0;
	// (48a) Lights per pixel 5 - 6: the denoised slots 4 - 5 (xy source + 1, zw visibility; also next frame's history, ping-pong with
	// pointWrite). Created on the first frame whose K > 4 (with the backend's wide texture), released after kPointWideIdleFrames point
	// frames at K <= 4 (or with the point textures).
	DenoiseTexture pointWide[2];
	bool pointWideThisFrame = false;     // this frame's trace / denoiser use slots 4 - 5 (also: the light tags carry kTagWide)
	bool pointFractionalThisFrame = false;  // (49m) this frame's trace wrote the fractional encoding (PointDenoiseCS kPLFlagFractional)
	bool pointWideTraced = false;        // last frame's trace wrote slots 4 - 5 (the trace's sticky selection may read them)
	bool pointWideHistoryValid = false;  // pointWide[read] holds last frame's denoised slots 4 - 5
	std::uint32_t pointWideIdleFrames = 0;
	std::uint64_t pointWideD3D11Bytes = 0;
	// (48c) Extra Lights Where Crowded in effect this frame (switch on, K < 6); the slot 4 - 5 denoiser variant failed to compile (from then on
	// this session traces 4 slots: no K 5 - 6, no extra ranks 4 - 5; 48b kept tagging kTagWide after such a fallback).
	bool pointExtraThisFrame = false;
	bool pointWideDenoiseFailed = false;
	// (53s) Extra Lights: Skip Where Unused: the slot 4 - 5 tile masks (R32_UINT, one texel per 8 x 8 px tile), their shaders, failure latch.
	DenoiseTexture pointWideTileRaw, pointWideTileNear;
	winrt::com_ptr<ID3D11ComputeShader> pointWideTilesCS, pointWideDilateCS;
	bool pointWideTilesFailed = false;
	bool EnsurePointWideTiles(std::uint32_t a_width, std::uint32_t a_height);
	bool EnsurePointWide(std::uint32_t a_width, std::uint32_t a_height);
	void ReleasePointWide();
	// (50n) Remainder Ray (Ratio Estimator): the denoised remainder ratio (RGBA8, ping-pong with pointWrite: Lighting's t44 and next frame's
	// history), pass 1's scratch (RGBA16F), its shaders and constants. Created on first use with the switch on, released when it goes off.
	DenoiseTexture pointRem[2], pointRemScratch;
	std::uint64_t pointRemD3D11Bytes = 0;
	bool pointRemThisFrame = false;      // this frame's trace samples the remainder (also: the light tags carry kTagRemainder once denoised)
	bool pointRemHistoryValid = false;   // pointRem[read] holds last frame's denoised remainder
	bool pointRemFailed = false;         // PointRemainderCS did not compile / its textures failed: off this session
	bool pointRemBound = false;          // t44 holds pointRem this frame
	winrt::com_ptr<ID3D11ComputeShader> pointRemCS, pointRemTemporalCS;
	std::unique_ptr<ConstantBuffer> pointRemCB;
	bool EnsurePointRemainder(std::uint32_t a_width, std::uint32_t a_height);
	void ReleasePointRemainder();
	/// After the slot denoiser (FinishPointLights / FinishPointLightsV2, before pointWrite flips): denoises this frame's remainder samples into
	/// pointRem[a_write] and binds it at t44 (null when the remainder did not run). a_mode: the point denoiser of this frame.
	void DenoisePointRemainder(std::uint32_t a_write, std::uint32_t a_read, bool a_history, int a_mode);
	std::unique_ptr<ConstantBuffer> pointDenoiseCB;
	// (S3.2 C8) Penumbra v1 (PointDenoiseCS and its 46b - 48m variants) deleted: only Penumbra v2 / DLSS RR denoise the point slots.
	// (50b) Point Light Shadows > Denoiser: Penumbra v2 runs its chain, DLSS RR PointDenoiseV2CS (decode + the effects copy).
	// pointLen: per pixel and slot the history length (4 bits x 6 slots, R32_UINT, ping-pong with pointWrite); pointRaw / pointRawWide: the
	// decoded rays Lighting reads in the DLSS RR mode (slots 0 - 3 / 4 - 5), while the lit effects get the filtered copy in pointVis /
	// pointWide (BindEffectPointVisibility / RestoreEffectPointVisibility around every effect draw).
	// (S3.2 C5) The passes' shaders by "file|defines" (PointV2Plan.h: Penumbra v2 is one chain, the 53aa Fast Path; DLSS RR / Off run
	// PointDenoiseV2CS with PL_WIDE / PL_CLEAN / PL_MATCH). Compiled on first use (or PrecompileShaders).
	std::unordered_map<std::string, winrt::com_ptr<ID3D11ComputeShader>> pointV2PassShaders;
	ID3D11ComputeShader* PointV2PassShader(const PointV2Plan::Pass& a_pass);
	/// (S3.2 C5) The plan's input from this frame's state and the settings (FinishPointLightsV2, PrecompileShaders).
	PointV2Plan::In PointV2PlanInput(int a_mode, bool a_wide, bool a_motion, bool a_debug) const;
	// (S3.2 N5) The built plans and their resolved shaders by PointV2Plan::Key (no per-frame vector / string work on the render thread): an
	// entry is built the first time its input is seen and its shaders are looked up once; cleared with the shader cache, capped at kPointV2PlanCap (S3.3: the prewarm fills it for every planned input, G-g).
	struct PointV2PlanEntry
	{
		PointV2Plan::Plan plan;
		std::array<ID3D11ComputeShader*, 16> shaders{};
		bool shadersReady = false;
	};
	std::unordered_map<std::uint64_t, PointV2PlanEntry> pointV2Plans;
	static constexpr std::size_t kPointV2PlanCap = 2048;  // (S3.3) 2 routes x Prewarm::kPointRuntimeCombos (x 2 tel values, R9), with room for a latch change
	// (S3.3 C5) The shader prewarm (Prewarm.h; s33-definitions S33.4): main menu and the first loading-screen frame of every loading screen.
	enum class PrewarmWhen : std::uint8_t
	{
		kMainMenu,
		kTopUp
	};
	void RunPrewarm(PrewarmWhen a_when);
	[[nodiscard]] Prewarm::Inputs PrewarmInputsNow() const;  // (S3.3 review SF5) mapped by Prewarm::ViewOf
	[[nodiscard]] Prewarm::View PrewarmViewNow() const;
	bool PrewarmReady(Prewarm::Id a_id);
	winrt::com_ptr<ID3D11ComputeShader>& PrewarmSlot(Prewarm::Id a_id);
	bool PrewarmCompile(Prewarm::Id a_id);
	void PrewarmPointPlans(const Prewarm::View& a_view, std::uint32_t& io_m, std::uint32_t& io_n);
	bool PointV2ApplyFailure(PointV2Plan::Fallback a_fallback, const PointV2Plan::Pass& a_pass, bool& io_wide);
	bool prewarmActive = false;       // inside RunPrewarm: a compile is the prewarm's own
	std::uint32_t prewarmN = 0, prewarmM = 0;  // the last run: keys ready of keys reachable (non-point rows + distinct point pass shaders)
	std::uint32_t prewarmCompiled = 0;  // ... of which compiled by that run
	std::uint32_t prewarmRuns = 0;
	float prewarmLastMs = -1.0f;
	bool prewarmLastTopUp = false;
	// (S3.3 C5 / C7, 54o) An RT getter about to compile: a diagnostic key is marked for Util::RuntimeCompile (the one compile counter, which
	// classifies and counts the compile); a miss outside the prewarm is logged by name. The keys already logged as a miss.
	void NoteShaderCompile(const wchar_t* a_path, const char* a_defines, const char* a_name);
	/// (54r F4) A getter's request (a_list: its exact define list) for a diagnostic key (Prewarm::IsDiagnosticKey) whose object is not made: handed
	/// to the one compile queue (Util::PrecompileShaderVariant; once per key), never compiled on this thread. True: the caller returns nullptr
	/// (its diagnostic draws nothing this frame; the menu says "preparing", or "could not compile" once the task failed). False: not a diagnostic.
	bool DiagnosticShaderNotReady(const wchar_t* a_path, const char* a_defines, const std::vector<std::pair<const char*, const char*>>& a_list, const char* a_name);
	[[nodiscard]] static bool IsDiagnosticShader(const wchar_t* a_path, const char* a_defines);  // (54r F4) the one test (Prewarm::IsDiagnosticKey)
	std::string diagShaderPreparing;              // (54r F4) the last diagnostic shader asked while not ready ("" none)
	std::uint32_t diagShaderPreparingFrame = 0;   //   the frame it was asked
	std::set<std::string> diagShaderFailed;       //   diagnostic shaders whose compile failed (named in the menu, logged once)
	[[nodiscard]] std::string DiagnosticsPreparingText() const;  // (54r F4) the menu's status line ("" nothing preparing)
	[[nodiscard]] bool CompileIsLoadingTime() const;
	std::map<std::string, std::uint32_t> missCounts;  // (54i) per item: how often it was a miss (the log names repeats too)
	std::uint32_t MissToLog(const std::string& a_key);
	// (S3.3 C6) The loading-screen top-up (TopUpPrewarm, once per loading screen: TransitionEvents::loadingOpen) and its duration for F7
	// (consumed by the next row, -1 otherwise); SIGMA at the top-up; async reflection shaders still compiling on the first world frame after a
	// loading screen (async late).
	// (54g, analysis-54f 4a) Where the top-up runs: the first pump frame on the world thread (as S3.3), or -- loading screens presented only
	// on their own thread have no such frame -- the main thread inside the loading screen: Prepare When Arriving (teleports), a cell finishing
	// loading, SKSE's post-load-game message (save loads). The main-thread ones make no D3D11 immediate-context call (the loading-screen thread
	// owns it): shaders and the backend only; a SIGMA instance they reach waits for the next world-thread pump frame (TopUpSigma), else the
	// first world frame (counted, as before).
	enum class TopUpFrom : std::uint8_t
	{
		kPumpFrame,
		kArrival,
		kCellEvent,
		kPostLoadGame
	};
	static const char* TopUpFromName(TopUpFrom a_from);
	void TopUpPrewarm(TopUpFrom a_from);
	void TopUpSigma();
	void MainThreadTopUp(TopUpFrom a_from);
	[[nodiscard]] bool AlphaCopiesReachable() const;  // (54g) Prewarm::Inputs::alphaCopies from the settings, not the device
	bool prewarmSigmaPending = false;
	TopUpFrom prewarmTopUpFrom = TopUpFrom::kPumpFrame;
	std::array<std::uint32_t, 4> prewarmTopUpsFrom{};
	bool mainTopUpForeignLogged = false;
	bool EnsureMaskTempNow();  // (S3.3 review SF3) MaskTemp at the shadow mask's size, as RunFrame makes it (for SIGMA at the top-up)
	// (S3.3 review SF3) A first-use creation that is not a shader compile (the SIGMA instance): counted by the same classes.
	void NoteFirstUse(const char* a_what, bool a_covered);
	void CountAsyncLate();
	std::int64_t prewarmTopUpSeen = 0;
	std::uint32_t prewarmTopUpMissed = 0;  // (S3.3 review N6) loading screens without a top-up frame
	float prewarmTopUpMsPending = -1.0f;
	float prewarmTopUpLastMs = -1.0f;
	std::uint32_t prewarmTopUps = 0;
	std::string prewarmSigmaState = "not reached by the settings";
	bool asyncLatePending = false;
	std::uint64_t asyncLate = 0;
	// (S3.3 C2) The deadline bookkeeping (Schedule::Tracker) and which steps were already logged this session.
	void ScheduleDone(Schedule::Step a_step);
	void ScheduleViolation(Schedule::Step a_step, std::string_view a_rule);
	Schedule::Tracker scheduleTracker;
	std::array<bool, Schedule::kStepCount> scheduleLogged{};
	// (S3.3 C4) F7 dn_*_gpu_ms: per registry entry, its denoiser buckets' sum (Schedule::kEntryCosts).
	void FillScheduleDetail(Util::FrameTrace::RayTracingDetail& a_detail) const;
	// (50i) The chain's scratch textures (render size, created on first use): the filtered result (slots 0 - 3, and 4 - 5 with their
	// history), the reprojected history (slots 0 - 3), the wide-pass radius (R32_UINT).
	DenoiseTexture pointV2Spatial, pointV2SpatialWide, pointV2Hist, pointV2Radius;
	std::uint64_t pointV2ScratchBytes = 0;
	bool pointV2StabUsed = false, pointV2FillUsed = false;  // (50i) the Stab / Fix passes ran in the last Penumbra v2 dispatch (F7 timers)
	bool EnsurePointV2Scratch(std::uint32_t a_width, std::uint32_t a_height);
	void ReleasePointV2Scratch();
	// (53aa) The packed taps (R32G32_UINT, render size) and the UNORM byte ramp (R8_UNORM 256 x 1) of the chain's main pass.
	// (53ak) The Remainder's temporal pass with REM_LDS (on chain frames in the Penumbra v2 mode).
	winrt::com_ptr<ID3D11ComputeShader> pointTapPackCS, pointRemTemporalLdsCS;
	bool pointV2AntiLagUsed = false, pointV2FixPerfUsed = false, pointV2RemSharedUsed = false;  // (status line)
	bool pointV2StabVarFailed = false, pointV2FixPerfFailed = false, pointV2RemSharedFailed = false;  // a variant failed: that switch off this session
	// (S3.2) pointV2StabVarFailed: the PL_ANTILAG Stab variant failed (Anti-Lag off this session); the fixed Skip / register variants are the chain.
	bool pointV2RingFixUsed = false, pointV2RingFixFailed = false;  // (53aw) Smaller Sparkle Check
	// (53ah) Penumbra v2: Tile Classification: PointTileClassCS (classify, dilate H, dilate V) and its two raw buffers (64 bytes per 8 x 8 tile:
	// about 3.7 MB each at 2560 x 1440).
	winrt::com_ptr<ID3D11ComputeShader> pointTileClassCS, pointTileClassHCS, pointTileClassVCS;
	winrt::com_ptr<ID3D11Buffer> pointTileClassBuffer[2];
	winrt::com_ptr<ID3D11ShaderResourceView> pointTileClassSRV[2];
	winrt::com_ptr<ID3D11UnorderedAccessView> pointTileClassUAV[2];
	std::uint32_t pointTileClassTiles = 0;
	std::uint64_t pointTileClassBytes = 0;
	bool pointTileClassFailed = false;  // its shaders or buffers failed: off this session
	bool pointV2TileClassUsed = false, pointV2EntryUsed = false;  // (status line)
	bool EnsurePointTileClass(std::uint32_t a_width, std::uint32_t a_height);
	void ReleasePointTileClass();
	DenoiseTexture pointTapPacked;
	winrt::com_ptr<ID3D11Texture2D> pointUnormRamp;
	winrt::com_ptr<ID3D11ShaderResourceView> pointUnormRampSRV;
	std::uint64_t pointV2FastBytes = 0;
	bool pointV2ChainFailed = false;  // (S3.2) a shader / texture of the Penumbra v2 chain failed (this session)
	bool pointV2FastUsed = false;     // the last Penumbra v2 dispatch ran the chain (status line)
	bool EnsurePointV2Fast(std::uint32_t a_width, std::uint32_t a_height);
	void ReleasePointV2Fast();
	/// (53aa) The point-light denoiser GPU time as before the split buckets: main (tiles, tap pack) + Stab + Fix (last samples, or smoothed).
	float PointDenoiserGpuMs(bool a_smoothed) const;
	DenoiseTexture pointLen[2], pointRaw, pointRawWide;
	std::uint64_t pointV2D3D11Bytes = 0;
	bool pointLenValid = false;   // pointLen[read] holds last frame's lengths (written by PointDenoiseV2CS)
	bool pointRRBound = false;    // this frame's t40 / t46 hold the raw rays (DLSS RR mode): the effect draws swap in the filtered copy
	bool pointEffectSwapped = false;
	bool pointV2DecodeFailed = false;  // (S3.2 C8) PointDenoiseV2CS (DLSS RR) did not compile / its textures failed: the ladder (FinishPointLights)
	bool pointV2CleanFailed = false;  // (50e) a PL_CLEAN variant of PointDenoiseV2CS did not compile: v2 without it this session
	bool pointV2MatchFailed = false;  // (50g) a PL_MATCH variant did not compile: v2 without Precise Surface Match this session
	int pointModeThisFrame = -1;  // the point denoiser that ran this frame (PointDenoiserMode), -1 none
	bool EnsurePointV2(std::uint32_t a_width, std::uint32_t a_height, bool a_rr, bool a_wide);
	void ReleasePointV2();
	void FinishPointLightsV2(int a_mode);
	// (50h) Point Light Shadows > Point Lights > Diagnostics: Capture Shadow Pipeline Frames (PointCapture.h). Not saved; the capture itself
	// costs nothing while idle (Wants() / InSession() are one load).
	mutable RayTracingPointCapture::Capture pointCapture;
	// (54b) Scene snapshot (RayTracingSnapshot.cpp): the menu's error line, the frame-start / trace-time / CPU / screen pieces.
	std::string snapshotError;
	void SnapshotFrameStart();
	void SnapshotFirstPieces();  // census request + meta.json
	void SnapshotCameraPiece();  // camera.json
	void SnapshotTrace(const RayTracingRT::FrameInput& a_input);
	void SnapshotCpuSections(const RayTracingRT::FrameInput* a_input);
	json SnapshotScreen(const char* a_dir, bool a_prepass, std::uint32_t a_width, std::uint32_t a_height);
	[[nodiscard]] std::string SnapshotCellTag() const;
	void DrawSnapshotUI();
	// (54c) RT refactor S0.2: Diagnostics > Capture Fidelity Pair (RayTracingPair.cpp; format specs\spec-batch54c.md). Idle: nothing runs, the
	// recorder is detached (Backend::AttachRecorder(nullptr): every Backend hook is one null test) and holds no memory.
	enum class PairPhase
	{
		Idle,
		WaitMenu,    // armed: waiting for the menu to close (and 1 s)
		Restart,     // this frame: Ray Tracing switched off and its Backend stopped, the recorder attached
		Rebuilding,  // the Backend starts again and every object is created anew (recorded); waiting until all is built and stable
		Recording,   // the two capture frames (previous, recorded) and the snapshot of the recorded frame
		Finishing,   // the snapshot's last pieces; then pair.json
		Done,
		Failed
	};
	PairPhase pairPhase = PairPhase::Idle;
	std::filesystem::path pairFolder;
	std::string pairStatus;
	std::int64_t pairArmQpc = 0, pairClosedQpc = 0, pairRestartQpc = 0, pairStableSinceQpc = 0;
	std::uint64_t pairLastCreations = 0;
	std::uint32_t pairStableFrames = 0;
	std::uint32_t pairRecordedGameFrame = 0;
	bool pairRestartThisFrame = false;
	bool pairSnapshotFired = false;
	bool lightRecSnapshot = false;  // (S3.1b C12) a standalone scene snapshot's light-input recording runs (closed at the next frame start)
	nlohmann::json pairCpu;
	void PairFrameStart();  // Prepass, first: the phases; sets pairRestartThisFrame
	void PairRestart();     // Prepass, instead of this frame's ray tracing (the switch-off path, then the Backend stopped)
	void PairFail(const std::string& a_reason);
	[[nodiscard]] std::string PairOffReason() const;  // (54i) RtWanted() is false: why, for the on-screen message
	void PairFinish();
	void DrawPairUI();
	int pointCaptureFrames = 300;  // (50k) the cap of a capture by duration
	float pointCaptureDuration = 2.0f;  // (50k) Capture Duration (s): game time to cover
	float pointCaptureDelay = 1.0f;
	std::string pointCaptureError;
	// (50i) Sun Shadows > Diagnostics: Capture Sun Shadow (SIGMA) Frames (the same capture class, its own folder prefix "sun"). Not saved.
	mutable RayTracingPointCapture::Capture sunCapture{ "sun", "Sun SIGMA", "NRD SIGMA" };
	int sunCaptureFrames = 24;
	float sunCaptureDelay = 1.0f;
	std::string sunCaptureError;
	bool sigmaThinUsed = false;  // (50i) SigmaPrepCS SIGMA_THIN_TRACE ran this frame (SIGMA: Shadow From Trace Only (No N.L Forcing))
	bool sigmaThinFailed = false;  // (50i) its variant did not compile: off this session
	void CaptureSigmaDispatch(const nrd::CommonSettings& a_common, const nrd::SigmaSettings& a_sigma);
	std::uint64_t SunCaptureBytesPerFrame() const;
	void DrawSunCapture();
	// (50p) Ray Tracing > Ambient Occlusion > Diagnostics: Capture RTAO Frames (the same capture class, folder prefix "ao"). Not saved; nothing
	// runs while idle. Per frame: the raw trace (and, capture-only, the long ray's blocker in the bent-normal texture: TraceAOCS
	// kFlagCaptureHit; RT Specular Occlusion pauses for those frames), its inputs, every filter stage's output, the other filter path's output
	// on the same input (capture-only textures below), the settings and the camera.
	mutable RayTracingPointCapture::Capture aoCapture{ "ao", "RTAO", "the RTAO filter" };
	// A frame count, not a duration: each recorded frame stalls the game, and the flicker needs many consecutive rendered frames.
	int aoCaptureFrames = 96;
	float aoCaptureDelay = 1.0f;
	std::string aoCaptureError;
	bool aoCapHitThisFrame = false;   // this frame's trace wrote the blocker record (PrepareAO)
	std::uint32_t aoCapTraceFlags = 0;  // this frame's TraceAOCS flags (Params.y)
	DenoiseTexture aoCapAltFiltered, aoCapLoW, aoCapLoWBlur, aoCapFullTemp;  // the other filter path, only during a capture
	DenoiseTexture aoCapPack[4];  // RTAOCapturePackCS's outputs (RGBA8 x 3, RG8), only during a capture
	winrt::com_ptr<ID3D11ComputeShader> aoCapPackCS;
	// The geometry inputs (DepthMask, normals, motion, smooth normals) are recorded on a capture's first frame and whenever the camera moved
	// beyond kAOCapMove units / kAOCapTurnCos since the last recorded set.
	bool aoCapGeomValid = false;
	float aoCapGeomPos[3]{}, aoCapGeomForward[3]{};
	std::uint64_t aoCapBytes = 0;
	bool EnsureAOCaptureTextures(std::uint32_t a_width, std::uint32_t a_height);
	void ReleaseAOCaptureTextures();
	std::uint64_t AOCaptureBytesPerFrame() const;
	std::uint64_t AOCaptureBytesTotal(std::uint32_t a_frames) const;
	static constexpr std::uint32_t kAOCapImageEvery = 16;  // a presented frame (final.png) on every 16th record
	void DrawAOCapture();
	std::array<std::uint8_t, sizeof(CombineCB)> lastCombineCB{};  // the RayTracingCB last uploaded (the capture's b0; bytes: no alignment padding here)
	/// combineCB->Update with the copy kept for the capture.
	void UpdateCombineCB(const CombineCB& a_cb);
	/// Capture: this dispatch's inputs (before) and its whole meta (mode, flags, camera, the light table). (S3.2 C9) + the plan that ran (meta chain).
	/// (S3.2 SF3) a_shaderFile / a_defines: the main pass as it ran (shader_file / shader_defines; chain_format 2).
	void CapturePointDispatch(const PointDenoiseCB& a_cb, const std::string& a_shaderFile, const std::string& a_defines, ID3D11ShaderResourceView* const* a_srvs, std::uint32_t a_srvCount,
		ID3D11UnorderedAccessView* const* a_uavs, std::uint32_t a_uavCount, int a_mode, std::uint32_t a_flags, const PointV2Plan::Plan* a_plan = nullptr);
	/// Capture: what this frame bound for Lighting (t40 / t41 / t46), the drop reason and the tags' state (ReportFrame).
	json PointCaptureFrameState() const;
	/// Capture: the estimate per frame at the current render / output size.
	std::uint64_t PointCaptureBytesPerFrame() const;
	void DrawPointCapture();
	/// (48m) The point denoiser's debug views (the Penumbra v2 passes write them).
	bool PointDenoiserDebugView() const;
	/// (53p) "Characters: RT vs Screen" without a sun trace: the sun shader as the character probe only (FrameInput::charProbe).
	void SetCharacterProbe(RayTracingRT::FrameInput& a_input, bool a_characters);
	std::uint32_t charProbeFrame = UINT32_MAX;  // (53p) the frame (frameCount) whose visibility texture holds the character classes
	winrt::com_ptr<ID3D11ComputeShader> overlayCharCS;  // (53p) OverlayCS CHAR_VS_SCREEN
	// (53z) Ray-tracing occluder diagnostics: the frame's debug-tool input (FillDebugTools, before each ExecuteFrame), what it wrote (NoteDebugTools),
	// the probe's labels and the late overlay's constants.
	void FillDebugTools(RayTracingRT::FrameInput& a_input);
	void NoteDebugTools(const RayTracingRT::FrameInput& a_input, bool a_traced);
	void PollRayProbe();
	[[nodiscard]] bool DebugToolsWanted() const;
	std::atomic<bool> rayProbeRequested{ false };
	std::uint32_t rayProbeSerial = 0;
	bool rayProbeWaiting = false;       // a probe frame was submitted: its read-back is awaited
	std::uint32_t rayProbeWaitFrames = 0;
	RayProbe::Capture rayProbeMeta;     // the probe frame's labels and camera (the backend's capture is merged in)
	std::uint32_t rayProbeLabelFrame = UINT32_MAX;  // the frame whose point selection labelled the slots (rayProbeMeta.lights)
	std::string rayProbeStatus;
	std::string rayProbeStamp;  // (53ax) the probe's file stamp (YYYYMMDD-HHMMSS-mmm), made when the probe frame is staged (its centre crop too)
	std::uint32_t dbgPixelFrame = UINT32_MAX;  // frameCount whose trace wrote the per-pixel record (view dbgPixelView)
	std::uint32_t dbgPixelView = 0;
	bool dbgToolsActive = false;               // the backend holds the debug resources (released when the tools go off)
	float dbgInvViewProj[16]{};
	float dbgSpheres[8]{};
	std::uint32_t dbgRenderWidth = 0, dbgRenderHeight = 0;
	winrt::com_ptr<ID3D11ComputeShader> overlayDbgCS;  // (53z) OverlayCS CHAR_DEBUG
	std::unique_ptr<ConstantBuffer> dbgOverlayCB;
	// (53p) Reflection Owner: the SSRT march's owner mix (RGBA8, its size), cleared once per frame when handed out; OverlayCS REFLECTION_OWNER.
	winrt::com_ptr<ID3D11ComputeShader> overlayOwnerCS;
	winrt::com_ptr<ID3D11Texture2D> ownerTex;
	winrt::com_ptr<ID3D11UnorderedAccessView> ownerUAV;
	winrt::com_ptr<ID3D11ShaderResourceView> ownerSRV;
	std::uint32_t ownerWidth = 0, ownerHeight = 0;
	std::uint32_t ownerClearedFrame = UINT32_MAX;
	void DrawReflectionOwnerOverlay();

public:
	/// (53p) The SSRT specular march's u3 for "Reflection Owner" (a_width x a_height = its output size): null unless the view is shown; the
	/// texture is made at that size and cleared the first time it is handed out in a frame.
	ID3D11UnorderedAccessView* ReflectOwnerUAV(std::uint32_t a_width, std::uint32_t a_height);

private:
	/// Turns the point lights off (not the rest of Ray Tracing) with a reason for the page.
	void SwitchOffPointLights(std::string a_reason);
	void UpdatePointLights();
	bool EnsurePointDenoiser(std::uint32_t a_width, std::uint32_t a_height);
	void ReleasePointDenoiser();
	/// Selection + this frame's trace input (RunFrame, before the trace is recorded). False = no point lights this frame.
	/// (46c) a_interior: K indoors, spot lights / window beams / forced sources, interior bounds for the beams' rays.
	bool PreparePointLights(RayTracingRT::FrameInput& a_input, const float a_traceRect[4], double a_camX, double a_camY, double a_camZ, float a_sunStrength,
		bool a_interior = false);
	/// After the combine (FinishFrame): the denoiser, then the result bound for the pixel shaders.
	void FinishPointLights();
	/// Pixel shader slots t40 / t41 back to null (before any pass writes those textures, and when nothing was traced).
	void UnbindPointLights();
	/// (53aj) Hair: Own Shadow Rays: this frame's hair-pass input (after PreparePointLights; a_input.hair or null), and once the trace is waited
	/// for (FinishFrame) the hair layer bound at t56 for Lighting.
	void PrepareHair(RayTracingRT::FrameInput& a_input, const float a_traceRect[4]);
	void BindHairLayer();
	/// (U3-3) The reference normal of Lighting's terminator term (Backend::RefNormalSRV) at PS t67 for this frame, or unbound (none: the term is 1).
	void BindRefNormal();
	/// (contract S3) After WaitForTrace: PS t68 / t69 for the garment layers' forward fragments, on frames that traced such a garment.
	void BindOwnLayer();
	static constexpr UINT kOwnLayerSlot = 68;  // PS t68 - t69 (RayTracing/PointLightShadows.hlsli LayerSurface, LayerTable; free in every feature's PS bindings)
	static constexpr UINT kRefNormalSlot = 67;  // PS t67 (RayTracing/ShadingTerminator.hlsli; free in every Lighting permutation and every feature's PS bindings)
	bool refNormalBound = false;
	std::uint64_t refNormalFrames = 0;  // (U3-3) frames it was bound (Diagnostics)
	/// (S4) The D1 translation of the hair layer (t56) and the point ids (t41) into the contract's forward records (t54 / t58); true when bound.
	bool TranslateContract();
	/// (S4 review S2) ContractForwardCS and records A / B at the given size; false (and vcFault) on a failure. Counted outside the prewarm.
	bool EnsureContractResources(std::uint32_t a_width, std::uint32_t a_height);
	bool EnsureContractShader();  // (54i) its shader and constant buffer alone
	/// (S4 review S2) The prewarm keys of the contract (two when ContractInBuild).
	void PrewarmContract(std::uint32_t& io_m, std::uint32_t& io_n);
	/// (S4) Records A / B (t54 / t58) back to null.
	void UnbindContract();
	/// (S4) Diagnostics > Visibility Contract View.
	void DrawVisibilityContractView();

	// (47i) Point Light Shadows on Water: after this frame's water draws the depth (with the water) is copied and turned into the
	// water's distance from the camera per pixel (WaterPrepCS, into the backend's shared texture); next frame's point trace traces
	// the pixel's sources from there (TracePointLightsCS kFlagWater) and the Water shader reads the result (t42 / t43).
public:
	/// State::Draw, every draw: notes water draws after the opaque pass; the first other draw after them runs the water prep.
	void OnDrawStatesApplied(ID3D11DeviceContext* a_context);
	/// Deferred::EndDeferred: the opaque pass is over (water draws from here on count).
	void OnEndDeferred();
	/// (45l) Upscaling's Ray Reconstruction is running (53ad: Upscaling::RRRunning). (50j) Public: Variable Rate Shading reads it.
	static bool UpscalingRRActive();

private:
	void PrepWaterDistance(ID3D11DeviceContext* a_context, bool a_point, bool a_reflect);  // (53f) + the RT water height
	bool WaterTracking() const;
	uint32_t waterEndDeferredFrame = UINT32_MAX;
	uint32_t waterSeenFrame = UINT32_MAX;     // a water draw after the opaque pass this frame
	bool waterPrepPending = false;            // water drawn since the last prep
	uint32_t waterPrepFrame = UINT32_MAX;     // frame of the last prep (its distances are next frame's trace input)
	bool waterDistValid = false;              // the distance texture holds a prep (cleared when none ran last frame)
	bool waterTraced = false;                 // this frame's point trace traced from the water (t42 / t43 bound)
	bool waterLodSkip = false;                // (47l) distant LOD water draws do not ask for the prep this frame (out of every source's reach)
	// (47p, "Ray tracing: water prep only when a lamp can reach water") This frame's traced sources (world xyz, reach radius) and the
	// water drawn (world bounds); the prep runs when one reaches the other (1024 units of margin) on this frame or the last.
	std::vector<std::array<double, 4>> waterGateLights;
	std::vector<RE::NiBound> waterGateBounds;
	uint32_t waterGateBoundsFrame = UINT32_MAX;
	bool waterGateReachLast = true;
	uint32_t waterGateSkips = 0;  // preps left out (session)
	float waterInvViewProj[16]{};             // this frame's (the trace's) inverse view-projection
	uint32_t waterRenderWidth = 0, waterRenderHeight = 0;
	winrt::com_ptr<ID3D11Texture2D> waterDepthCopy;
	winrt::com_ptr<ID3D11ShaderResourceView> waterDepthCopySRV;
	D3D11_TEXTURE2D_DESC waterDepthCopyDesc{};
	winrt::com_ptr<ID3D11ComputeShader> waterPrepCS;
	// (47z) Keep Buildings in the Game's Sun Shadow Map: the merged cascades (an R32_FLOAT array like the engine's) and their merge.
	winrt::com_ptr<ID3D11ComputeShader> forwardMergeCS;
	winrt::com_ptr<ID3D11Texture2D> forwardMerged;
	winrt::com_ptr<ID3D11ShaderResourceView> forwardMergedSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> forwardMergedUAV;
	D3D11_TEXTURE2D_DESC forwardMergedDesc{};
	uint32_t forwardMergedFrame = UINT32_MAX;               // State::frameCount of the last merge
	ID3D11ShaderResourceView* forwardMergedFrom = nullptr;  // ... and the cascade SRV it merged (identity only)
	bool forwardMergedLastFrame = false;                    // diagnostic: the forward readers got the merge on the last mask draw
	void ReleaseForwardShadowMap();
	// (47z) Stable Light Choice When the Camera Moves: the camera of the last point trace (its jittered view-projection, position).
	float pointPrevViewProj[16]{};
	float pointPrevJitter[2]{};  // (48c) Jitter Fix: that trace's jitter (NDC), from its jittered and unjittered view-projections
	double pointPrevCamera[3]{};
	bool pointPrevValid = false;
	std::unique_ptr<ConstantBuffer> waterPrepCB;
	// (47j) RTAO: Smooth Normals. Last frame's camera and size (DepthMask still holds its depth until PrepareCS overwrites it).
	winrt::com_ptr<ID3D11ComputeShader> aoNormalCS;
	std::unique_ptr<ConstantBuffer> aoNormalCB;
	struct AONormalPrev
	{
		uint32_t frame = UINT32_MAX;
		uint32_t width = 0, height = 0;
		float viewProj[16]{};
		float invViewProj[16]{};
		float viewInverse[16]{};
		double camera[3]{};
	} aoNormalPrev;
	bool aoNormalsThisFrame = false;
	// (54n D1) Soft Terminator on Characters. softNormalsThisFrame: this frame's normal prep wrote the shading normals the sun /
	// point traces read (else the texture was cleared to "none"); softNormalsFrames / softNormalsMissed: frames with / without them since the switch went on.
	bool softNormalsThisFrame = false;
	bool softWantedThisFrame = false;
	std::uint64_t softNormalsFrames = 0, softNormalsMissed = 0;
	// (54p item 5) Skin Facing From the Normal Map: the last frame whose sun or point trace was sent the rule's bit (UINT32_MAX: never), for its status line.
	std::uint32_t skinMapSentFrame = UINT32_MAX;
	/// Null: the Skin Facing rule may run this frame (switch on, Ray Start (R1) in effect, the shading normal prep usable). Else why not.
	[[nodiscard]] const char* SkinMapWhyNot() const;
	/// The rule's bit goes to the traces this frame (SkinMapWhyNot() is null); records the frame for the status line.
	[[nodiscard]] bool SkinMapSend();
	/// (V1 F2) Null: "Skin Facing: Fade Near Own Bumps" goes with the Skin Facing rule this frame (its switch on, SkinMapWhyNot() null). Else why not.
	/// The sun takes it off the SIGMA route only (its input is lit / shadowed): RayTracing.cpp kPatternSkinFade.
	[[nodiscard]] const char* SkinFadeWhyNot() const;
	/// (contract S) Smooth Start on Characters reaches the sun's and the lamps' traces this frame (the segment's arm only).
	[[nodiscard]] bool CharacterSmoothStart() const { return settings.NewRuleCharacterSmoothStart && NewRayStart() && NewCharacterTable(); }
	/// Null: the soft terminator (a debug item, DebugSoftTerminator) runs this frame. Else why not, for its status line. (U3-3) With New Rules: Character Table on it is Lighting's terminator
	/// term (RayTracing/ShadingTerminator.hlsli, with the traces' reference normal: SoftTerminatorInLighting); off, the former trace-side term (contract
	/// E2: sun and lamps, the sun not on the SIGMA route).
	[[nodiscard]] const char* SoftTerminatorWhyNot() const;
	/// (U3-3) The switch runs Lighting's terminator term this frame (the traces write the reference normal; Lighting reads it at t67).
	[[nodiscard]] bool SoftTerminatorInLighting() const { return SoftTerminatorWhyNot() == nullptr && NewCharacterTable(); }
	/// (A2) "New Rules: Sun: Hair and Sheer Cloth Without Coin Flip" (NewRuleSunTransmit): nullptr when the sun trace takes the coverage candidates by
	/// their expected value this frame (TraceShadowsCS kFlagSunTransmit), else why not (for the status line and the trace).
	[[nodiscard]] const char* SunTransmitWhyNot() const;
	std::string aoSmoothFault;  // (47n) Smooth Normals failed this session (its texture / shader): off until RTAO is switched on again
	// (47k) RTAO debug views "Smooth Normals: Confidence" / "Ns" / "Ng": AONormalPrepCS writes the chosen view here (only while one of
	// them is on); RTAOCompositeCS copies it into the overlay.
	DenoiseTexture aoNormalDebug;
	uint32_t aoNormalDebugWidth = 0, aoNormalDebugHeight = 0;
	uint32_t aoNormalDebugFrame = UINT32_MAX;  // frame it was written in
	/// Before PrepareCS: the smooth normals for this frame's RTAO trace (sets its flag); false = the trace keeps the depth normal.
	/// (47u) a_defer: everything but the dispatch now (constants, the trace's flag); the dispatch goes behind the ready signal
	/// (DispatchDeferredAONormal, reading last frame's depth from aoPrevDepth).
	bool RunAONormalPrep(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_depth, std::uint32_t a_width, std::uint32_t a_height, bool a_defer = false, bool a_ao = true);
	/// After PrepareCS: this frame's camera, for next frame's reprojection.
	void RememberAONormalFrame(std::uint32_t a_width, std::uint32_t a_height);
	// (47u) "RT: Start Sun Trace Earlier" (Settings::SunTraceEarly): RTAO's normal prep (0.27-0.43 ms of D3D11 work that only RTAO reads)
	// no longer sits between the depth prepass and the ready signal the sun trace waits for; it runs right behind that signal, beside
	// the traces, reading last frame's depth from a D3D11 copy of DepthMask (aoPrevDepth) instead of DepthMask itself. RTAO's list waits
	// for it through the after-ready fence. Exact: the same inputs, the same dispatch.
	void DispatchAONormal(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_prevDepth, std::uint32_t a_width,
		std::uint32_t a_height, bool a_writeDebug, bool a_reflect = false);
	bool EarlyNormalPrepPossible(std::uint32_t a_width, std::uint32_t a_height);
	bool DispatchDeferredAONormal();
	void FlushDeferredAONormal();
	void FinishDepthMaskFrame(std::uint32_t a_width, std::uint32_t a_height);
	/// PrepareCS + (Smooth Normals) the normal prep in the order Start Sun Trace Earlier allows; a_input.afterReady set when deferred.
	void PrepareDepthMask(ID3D11DeviceContext* a_context, ID3D11ComputeShader* a_prepare, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_mask,
		std::uint32_t a_width, std::uint32_t a_height, RayTracingRT::FrameInput& a_input);
	struct AONormalDeferred
	{
		bool active = false;
		ID3D11ShaderResourceView* depth = nullptr;  // the engine's depth SRV of this frame (alive for the frame)
		std::uint32_t width = 0, height = 0;
		bool writeDebug = false;
		bool reflect = false;  // (48a) the RT_REFLECT variant (also writes the reflection prep)
	} aoNormalDeferred;
	// (48a) RT reflections step 1 (trace only).
	enum class ReflectDebugView : int
	{
		Off = 0,
		HitType,           // static / object / foliage-cutout / character / terrain / miss
		HitDistance,       // near white .. far dark, miss blue
		NormalConfidence,  // the reprojected last-frame normal: green sure .. red fell back
		Use,               // (48d) what the gap fill used: on-screen hit / cubemap matched / unmatched / miss (written by the SSRT ray march)
		Albedo,            // (48f) the hit's texture colour from the material copies (Capture Materials); missing data has its own colour
		ShadeVsScreen,     // (48g) the shaded colour against the screen where a hit is also on screen (written by ReflectShadeCS)
		Owner,             // (53p) "Reflection Owner": who supplied each pixel's reflection (land: the SSRT march, u3; water: the water chain's palette)
		Count
	};
	ReflectDebugView reflectDebugView = ReflectDebugView::Off;  // not persisted
	RayTracingRT::ReflectInput reflectInput{};
	bool reflectWantedThisFrame = false;  // PrepareAO: the rays may go out this frame (their textures exist)
	bool reflectPrepThisFrame = false;    // the normal prep wrote the reflection prep this frame
	bool reflectDebugDrawn = false;       // the reflection debug view wrote debugColor this frame
	bool reflectThisFrame = false;        // (48d) this frame's reflection list went out (its fence is pending until a wait)
	bool reflectGapFillUsed = false;      // (48d) the SSRT ray march used the hit record this frame
	bool reflectGapFillUsedLastFrame = false;  // (48d) for the F7 row (written before this frame's SSRT pass)
	std::string reflectOffReason;
	bool reflectRequested = false;
	// (53f) RT water reflections: wanted (mode not Off, Water on, the water chain on); last frame's water height prep (its frame, valid), this
	// frame's trace input (camera world z for WaterPrepCS, the water stride), what the water SSR draw saw (its width, frame) and whether
	// this frame's trace traced water. shadeFrame: the frame ReflectShadeCS last ran (land Gap Fill or the water SSR draw, once a frame).
	[[nodiscard]] bool ReflectWaterWanted() const;
	[[nodiscard]] bool ReflectLandWanted() const;
	std::uint32_t reflWaterPrepFrame = UINT32_MAX;
	bool reflWaterValid = false;
	double reflWaterCamZ = 0.0;        // this frame's trace camera world z (WaterPrepCS adds it to the camera-relative height)
	float reflWaterInvViewProj[16]{};  // this frame's (the trace's) inverse view-projection
	std::uint32_t reflWaterWidth = 0, reflWaterHeight = 0;
	std::uint32_t reflWaterStride = 1;
	bool reflWaterTraced = false;      // this frame's trace has the water class
	std::uint32_t waterSSRWidth = 0;   // the water SSR image width (last SSR draw)
	std::uint32_t waterSSRFrame = UINT32_MAX;
	std::uint32_t shadeFrame = UINT32_MAX;
	std::uint32_t reflWaterUsedFrame = UINT32_MAX;  // the last frame layer (1) ran (status line)
	winrt::com_ptr<ID3D11ComputeShader> waterPrepReflectCS;
	Util::AsyncComputeShader waterPrepReflectAsync;  // (53k) compiled in the background (PrewarmReflectionShaders), never on a visible frame
	std::unique_ptr<ConstantBuffer> waterPrepReflectCB;
	bool waterPrepReflectFailed = false;
	winrt::com_ptr<ID3D11ComputeShader> aoNormalReflectCS, reflectDebugCS;
	// (48e) Both compiled on a background thread (no first-use freeze): until ready the reflection rays are simply not prepared (the frame
	// runs as without reflections) / the debug view is not drawn. The prep variant is started early (PrewarmReflectionShaders).
	Util::AsyncComputeShader aoNormalReflectAsync, reflectDebugAsync;
	/// (48e) Present hook (main menu, loading screens, every frame): background compiles of the reflection shaders when RT Reflections is
	/// not Off (and SSRT's gap fill permutation with Gap Fill).
	void PrewarmReflectionShaders();
	/// (48e) Non-blocking pick-up of a background compile into a_shader; false while not ready (a failure sets a_failed).
	static bool PollAsyncShader(Util::AsyncComputeShader& a_async, winrt::com_ptr<ID3D11ComputeShader>& a_shader, const wchar_t* a_path,
		const std::vector<std::pair<std::string, std::string>>& a_defines, std::string_view a_label, bool& a_failed);
	std::unique_ptr<ConstantBuffer> reflectDebugCB;
	[[nodiscard]] bool ReflectionsWanted() const;
	void PrepareReflections(RayTracingRT::FrameInput& a_input);
	void PrepareReflectionsImpl(RayTracingRT::FrameInput& a_input);  // (48d) inside PrepareReflections' try / catch
	[[nodiscard]] static float ReflectionDistanceLimit();       // (48d) SSRT's specular distance limit (units; 0 = none)
	void DrawReflectionDebug();
	// (48f) Capture Materials: wanted (RT Reflections not Off, the switch on, the material shaders accepted), the texture copies (D3D11, never while the
	// loading screen is presented; a_transition: the black screen / warm-up budget) and their shader (compiled in the background).
	[[nodiscard]] bool MaterialsWanted() const;
	void RunMaterialCopies(bool a_transition);
	/// (49c) The alpha copy shader (compiled on first use, world thread only); nullptr when it cannot be compiled.
	ID3D11ComputeShader* AlphaMaskShader();
	ID3D11ComputeShader* AlphaMaskVariant(bool a_rgba);  // (S3.3 follow-up) compiles the variant once (counted by NoteShaderCompile)
	winrt::com_ptr<ID3D11ComputeShader> materialCopyCS;
	Util::AsyncComputeShader materialCopyAsync;
	bool materialCopyFailed = false;
	winrt::com_ptr<ID3D11SamplerState> reflectDebugSampler;
	// (48g) The shading half: ReflectShadeCS (compiled in the background), its RGBA16F output at render size (made with the surface record, at
	// enable time / a resize, never per frame), its stats buffer (cleared each frame, read back through a ring of staging copies, never
	// waited for), the Off-screen Hit Color switch's fade (0..1, about 0.4 s each way: no pop) and the measured readings.
	[[nodiscard]] bool ShadeWanted() const;
	bool EnsureShadeResources(std::uint32_t a_width, std::uint32_t a_height);
	void ReleaseShadeResources();
	/// (53k) The hit record a pass reads: the D3D12 trace's shared textures (this frame) or One Frame Late's reprojected copies.
	struct RecordViews
	{
		ID3D11ShaderResourceView* out = nullptr;
		ID3D11ShaderResourceView* dir = nullptr;
		ID3D11ShaderResourceView* surf0 = nullptr;
		ID3D11ShaderResourceView* surf1 = nullptr;
	};
	[[nodiscard]] RecordViews CurrentRecordViews() const;
	bool ShadeReflections(std::uint32_t a_width, std::uint32_t a_height, ID3D11ShaderResourceView* a_screenColor, ID3D11ShaderResourceView* a_depth,
		bool a_bindShared = false, const RecordViews* a_record = nullptr, bool a_waterOnly = false);  // (53f) a_bindShared: bind SharedData /
	// FrameBuffer for the CS stage (the water SSR draw); (53k) a_record: null = this frame's trace record; a_waterOnly: its water records only.
	static constexpr float kShadeLampFloor = 0.005f;  // (53k) Nearest 16 Only: a lamp under 0.5 % of the hit's shadowed sun + ambient is left out
	void UpdateShadeFade();         // (53f) the Off-screen Hit Color fade, once a frame (land Gap Fill or the water SSR draw)
	std::uint32_t shadeFadeFrame = UINT32_MAX;
	void ReadShadeStats();
	winrt::com_ptr<ID3D11ComputeShader> reflectShadeCS;
	Util::AsyncComputeShader reflectShadeAsync;
	bool reflectShadeFailed = false;
	std::unique_ptr<ConstantBuffer> reflectShadeCB;
	winrt::com_ptr<ID3D11Texture2D> shadeTexture;
	winrt::com_ptr<ID3D11ShaderResourceView> shadeSRV;
	winrt::com_ptr<ID3D11UnorderedAccessView> shadeUAV;
	std::uint32_t shadeWidth = 0, shadeHeight = 0;
	winrt::com_ptr<ID3D11Buffer> shadeStats;
	winrt::com_ptr<ID3D11UnorderedAccessView> shadeStatsUAV;
	static constexpr std::uint32_t kShadeStatsRing = 4;
	std::array<winrt::com_ptr<ID3D11Buffer>, kShadeStatsRing> shadeStatsStaging;
	std::array<std::uint32_t, kShadeStatsRing> shadeStatsFrame{};  // frame written (0 = empty)
	std::uint32_t shadeStatsCursor = 0;
	float shadeFade = 0.0f;          // the Off-screen Hit Color switch's fade (1 = Material fully)
	std::int64_t shadeFadeQpc = 0;
	bool shadeThisFrame = false;     // ReflectShadeCS ran this frame (its output is valid for the ray march)
	bool shadeLastFrame = false;
	bool reflectSunRayThisFrame = false;  // (48g) this frame's material trace casts sun visibility rays (ReflectOut bits 8 / 9 valid)
	// (53h) Shadows for Off-screen Hits: this frame's trace casts the strongest-lamp ray (ReflectOut bits 11 / 12 valid), the lamp list it
	// reads (header + 3 uint4 per lamp, BuildReflectLamps) and, in Interior Sun cells, the direction to the interior's sun (RunInteriorFrame).
	bool reflectLampRayThisFrame = false;
	std::vector<std::uint32_t> reflectLampWords;
	std::uint32_t reflectLampCount = 0;
	bool reflectInteriorSun = false;
	float reflectInteriorToSun[3]{};
	bool BuildReflectLamps(const RayTracingRT::FrameInput& a_input, float a_sunRaw);
	// (53k) "Lamps in Reflections: Nearest 16 Only": the lamp list's reach bound (TraceReflectCS) and ReflectShadeCS's own list of at most 16
	// Light Limit Fix lights (a D3D11 copy of the nearest ones, in LLF's order) with the sphere holding their radii.
	// (53k) RT Reflection Roughness Limit: the land fade actually used (prep selection and the march's RT weight).
	[[nodiscard]] float EffectiveRoughStart() const;
	[[nodiscard]] float EffectiveRoughEnd() const;
	// (53k) Trace Only Where the Screen Missed: R8_UINT at render size, written by the gap-fill march (u7), read by the next prep (t5).
	struct MissMaskTexture
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	} missMask;
	std::uint32_t missMaskWidth = 0, missMaskHeight = 0;
	std::uint32_t missMaskFrame = UINT32_MAX;  // the frame whose march wrote it
	bool missMaskUsedThisFrame = false;
	std::uint32_t missMaskUsedFrames = 0, missMaskFallbackFrames = 0;  // F12: prep frames with / without a valid mask (switch on, land on)
	bool EnsureMissMask(std::uint32_t a_width, std::uint32_t a_height);
	void ReleaseMissMask();
	[[nodiscard]] bool MissMaskValid(std::uint32_t a_width, std::uint32_t a_height, const float a_cameraDelta[4]);
	// (53k) Reflections One Frame Late: last frame's record reprojected into this frame's pixels (ReflectReprojectCS at RunFrame's start), read by
	// the land Gap Fill (march, RT Smoothing, ReflectShadeCS) instead of this frame's record; the water SSR pass still waits for this frame's.
	struct RecordCamera
	{
		bool valid = false;  // a land record was traced with this camera
		std::uint32_t frame = UINT32_MAX, width = 0, height = 0;
		float invViewProj[16]{};
		float viewProj[16]{};
		double camera[3]{};
	};
	RecordCamera reflectRecordCam;  // this frame's trace (PrepareReflectionsImpl)
	RecordCamera lateRecordPrev;    // last frame's, if its record went out (Prepass start)
	struct LateTexture
	{
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	};
	std::array<LateTexture, 4> lateRecord;  // out, dir, surf0, surf1 (R32_UINT, render size)
	std::uint32_t lateWidth = 0, lateHeight = 0;
	bool lateValidThisFrame = false;  // the reprojected record of this frame is ready
	bool lateUsedThisFrame = false;   // the land Gap Fill used it (the water SSR pass then shades its own water records)
	std::uint32_t lateUsedFrames = 0, lateFallbackFrames = 0;  // F12
	winrt::com_ptr<ID3D11ComputeShader> reflectReprojectCS;
	Util::AsyncComputeShader reflectReprojectAsync;
	// (stage C) The HR_ONE_RULE build (the one same-surface test), used while History Reset: One Signal for All Effects is on.
	winrt::com_ptr<ID3D11ComputeShader> reflectReprojectOneCS;
	Util::AsyncComputeShader reflectReprojectOneAsync;
	std::unique_ptr<ConstantBuffer> reflectReprojectCB;
	void ReprojectLateRecord();
	// (stage C, C3) ViewHistory: at the frame start (Prepass) a screen reset drops every RT history (sun history4 / SIGMA, point slots, wide
	// tiles, remainder, RTAO v1 / detail / v2 / checkerboard) with History Reset: One Signal for All Effects on. The legacy 512 u / 60 degree
	// centre-ray test keeps running for the shadow-mode comparison (vh_legacy_disagree).
	void ApplyViewHistoryReset();
	bool viewHistoryResetThisFrame = false;
	// (stage C) The RTAO filter / resolve objects in use were built for this History Reset switch value (HR_ONE_RULE: the one same-surface test);
	// a switch change drops them so the getters take the other made object (both are made at the game start).
	bool aoRuleBuilt = false;
	void SyncHistoryRuleShaders();
	struct
	{
		bool valid = false;
		std::uint32_t frame = 0;
		double camera[3]{};
		double forward[3]{};
	} vhLegacyPrev;
	void ReleaseLateRecord();
	[[nodiscard]] RecordViews LateRecordViews() const;
	// (53k) Lamps in Reflections: Nearest 16 Only: a lamp grid (BuildLampGrid) after the trace's lamp list and, for ReflectShadeCS, over Light Limit
	// Fix's list in its own buffer (t17): each hit loops only over the (at most 16) lamps whose radius reaches its cell.
	static constexpr std::uint32_t kReflectNearLamps = 16;
	struct LampSphere
	{
		float x, y, z, r, lum;
	};
	struct LampGridInfo
	{
		std::uint32_t cells = 0, maxPerCell = 0, overflowCells = 0;
		float cellSize = 0.0f;
	};
	static LampGridInfo BuildLampGrid(const std::vector<LampSphere>& a_lamps, std::vector<std::uint32_t>& io_words);
	winrt::com_ptr<ID3D11Buffer> shadeLampBuffer;  // the shading pass's lamp grid (uint4 structured, dynamic)
	winrt::com_ptr<ID3D11ShaderResourceView> shadeLampSRV;
	std::uint32_t shadeLampCapacity = 0;  // uint4 elements
	std::vector<std::uint32_t> shadeLampWords;
	std::uint32_t shadeLampCount = 0;     // this frame's ReflectShadeCS lamp count (LLF's)
	std::uint32_t shadeLampAll = 0;       // LLF's light count this frame
	LampGridInfo shadeLampGrid{};
	bool BuildShadeLamps();
	std::uint32_t reflectLampAll = 0;     // lamps in LLF's list when BuildReflectLamps ran (F12)
	float reflectLampReach = 0.0f;        // the trace grid's cell size (F12)
	std::uint32_t reflectLampGridCells = 0, reflectLampGridMax = 0, reflectLampGridOverflow = 0;  // F12
	// (53h) Automatic Brightness: the factor on Off-screen Hit Brightness (1 = none), eased towards clamp(1 / ratio, 0.5, 2) while >= 1000
	// samples, back to 1 after kAutoBrightnessIdleS without samples; reset on a cell change.
	float autoBrightness = 1.0f;
	std::int64_t autoBrightnessQpc = 0;
	const void* autoBrightnessCell = nullptr;
	static constexpr double kAutoBrightnessIdleS = 5.0;
	float UpdateAutoBrightness();
	[[nodiscard]] float OffscreenBrightness() const;
	float shadeGpuMs = -1.0f;        // its GPU time (GpuPassTimers RayTracingReflectShade; -1 = not run / not timed)
	float shadeMaterialShare = -1.0f;  // share of the traced hits with material data (last read-back; -1 = none)
	float shadeRatio = -1.0f;        // (48h) geometric mean of shaded / screen brightness where hits are also on screen, last read-back (-1 = no sample)
	std::uint32_t shadeRatioGroups = 0;
	// (48h) The stable number: the per-pixel log2 ratio's mean, smoothed over ~2 s of time (frame-rate independent EMA, weighted by the
	// sample count; restarts after kShadeSmoothResetS without samples). shadeRatioArith = 48g's ratio of summed means (tooltip / F12 only).
	float shadeRatioArith = -1.0f;
	// (53o) The ratio readout by hit class (ReflectShadeCS words 8..69), summed over windows of kShadeClassWindowS and shown from the last
	// complete one: [class][pbr] (class 0 terrain, 1 static, 2 cut-out, 3 object, 4 character, 5 water record). Land dispatches and the
	// water SSR draw's dispatch both add to it; only the land dispatch feeds Automatic Brightness (as 53n).
	static constexpr std::uint32_t kShadeStatsWords = 72;
	static constexpr std::uint32_t kShadeClasses = 6;
	static constexpr double kShadeClassWindowS = 2.0;
	struct ShadeClassSums
	{
		double n = 0.0, sumLog = 0.0, sumRatio = 0.0, low = 0.0, high = 0.0;
	};
	struct ShadeClassWindow
	{
		std::array<ShadeClassSums, kShadeClasses * 2> bucket{};
		double sunTested = 0.0, sunDisagree = 0.0;
		double frames = 0.0;
		[[nodiscard]] ShadeClassSums Total(int a_class = -1, int a_pbr = -1) const;
	};
	ShadeClassWindow shadeClassAccum{}, shadeClassShown{};
	std::int64_t shadeClassWindowQpc = 0;
	bool shadeClassValid = false;
	std::array<std::uint8_t, kShadeStatsRing> shadeStatsWater{};  // (53o) the slot was written by the water SSR draw's dispatch
	bool shadeStatsWaterDispatch = false;                          // set around that dispatch
	void DrawShadeClassReadout();
	[[nodiscard]] std::string ShadeClassCompact() const;
	std::uint32_t shadeRatioPixels = 0;   // pixels in the last read-back's mean
	double shadeSmoothLog = 0.0;          // smoothed log2 ratio
	double shadeSmoothPixels = 0.0;       // smoothed pixels per read-back
	bool shadeSmoothValid = false;
	std::int64_t shadeSmoothQpc = 0;      // last read-back with samples
	float shadeRatioSmoothed = -1.0f;     // 2^shadeSmoothLog (-1 = none yet)
	static constexpr double kShadeSmoothTauS = 2.0;
	static constexpr double kShadeSmoothResetS = 5.0;
	static constexpr double kShadeSmoothFullPixels = 1000.0;  // a read-back with fewer pixels moves the mean proportionally less
	bool inLoadingPump = false;  // (48f) TransitionFrame called from the loading pump (the loading screen owns the D3D11 context)
	winrt::com_ptr<ID3D11Texture2D> aoPrevDepth;
	winrt::com_ptr<ID3D11ShaderResourceView> aoPrevDepthSRV;
	D3D11_TEXTURE2D_DESC aoPrevDepthDesc{};
	std::uint32_t aoPrevDepthFrame = UINT32_MAX;  // frame whose DepthMask aoPrevDepth holds
	int earlyNormalThisFrame = -1;                // (47u) F7 rt_early_normal: 1 deferred, 0 the 47t order, -1 no normal prep
	// (47u) "RT: Skip Updates That Cannot Affect the Image" (Settings::SkipIrrelevantUpdates). Early Prep culls with the early region (last
	// frame's exact rays, widened: relevanceLast); before this frame's trace, everything culled is checked against this frame's exact rays
	// (ResolveRelevance): plants reachable after all are refit before the TLAS, a reachable NPC redoes the frame's characters unculled.
	RayTracingRelevance::Inputs relevanceLast;
	RayTracingRelevance::Region relevanceEarly;
	std::uint32_t relevanceEarlyFrame = UINT32_MAX;
	bool relevanceEarlyOk = false;
	RayTracingRelevance::Region relevanceExact;
	std::uint32_t relNpcCulledThisFrame = 0;
	bool relFallbackThisFrame = false;
	std::uint64_t relFallbacks = 0, relLateTotal = 0;
	/// This frame's early region (null: nothing is culled this frame -- switch off, interiors, sun off, no exact region last frame).
	const RayTracingRelevance::Region* CurrentRelevance();
	/// The exact region of this exterior frame (its sun, point and RTAO inputs), kept for the next frame's early region.
	void BuildExactRelevance(const RayTracingRT::FrameInput& a_input, const float a_traceRect[4], double a_camX, double a_camY, double a_camZ);
	/// Checks what this frame culled against a_exact (null: everything is reachable) and updates what is reachable before the trace.
	/// a_world: the rect a character redo takes (null: none possible).
	void ResolveRelevance(const RayTracingRelevance::Region* a_exact, const float* a_world = nullptr);

	// (50n) PointRemainderCS b1.
	struct alignas(16) PointRemainderCB
	{
		float Params[4]{};  // x emitter radius (Light Size), y flags (uint bits: 1 history, 2 Off, 4 DLSS RR raw), z unused, w frame (uint bits)
	};
	STATIC_ASSERT_ALIGNAS_16(PointRemainderCB);

	// (46c) Interiors: the interior cell's capture, its point lights and window beams, and the engine's shadow maps.
	struct alignas(16) PointMaskCB
	{
		struct Channel
		{
			float Pos[4];    // camera-relative light position, w source slot + 1 (0 = no traced result)
			float Dir[4];    // spot direction, w falloff exponent
			float Right[4];  // w tan half width
			float Up[4];     // w tan half height
			std::uint32_t Flags[4];  // x: kMask* bits
		};
		Channel Channels[4];
	};
	STATIC_ASSERT_ALIGNAS_16(PointMaskCB);
	static constexpr std::uint32_t kMaskWrite = 1u, kMaskSpot = 2u, kMaskSkipped = 4u;  // PointMaskCS
	/// Indoors this frame (an interior cell, Ray Tracing and its point lights or (46h) RTAO indoors on): RunInteriorFrame instead of the sun.
	[[nodiscard]] bool InteriorWanted() const;
	/// (46h) RTAO indoors wanted (RTAO on, Indoors Too, its shader available, Screen Space GI on as its consumer).
	[[nodiscard]] bool AOInteriorWanted() const;
	void RunInteriorFrame();
	/// Switches the interior part off (not the rest of Ray Tracing) with a reason for the page.
	void SwitchOffInteriors(std::string a_reason);
	/// After the point-light denoiser (or without a trace: a_traced false): writes the shadow mask channels of the
	/// engine shadow lights with a source (and of every light whose shadow map was not drawn).
	void WritePointMask(bool a_traced);
	std::unique_ptr<ConstantBuffer> pointMaskCB;
	winrt::com_ptr<ID3D11ComputeShader> pointMaskCS;
	bool interiorThisFrame = false;      // this frame's trace is an interior one
	bool interiorTracedLastFrame = false;
	bool interiorRequested = false;
	std::string interiorOffReason;
	const RE::TESObjectCELL* interiorCell = nullptr;  // the interior seen last (entry time)
	std::int64_t interiorEntryQpc = 0;
	float interiorReadyMs = -1.0f;       // from entering (or the loading screen closing) to the first traced frame
	bool interiorReadyPending = false;
	// (46d) Interior capture progress in the log (every 2 s while capturing) and one line when the scene is ready.
	void LogInteriorProgress(bool a_covered);
	bool interiorSceneLogPending = false;
	std::int64_t interiorProgressQpc = 0;
	std::uint32_t maskChannelsWritten = 0;  // last frame
	bool pointMaskDone = false;             // WritePointMask ran this frame
	// Engine shadow maps left out (PointLightsSkipShadowMaps).
	bool skipLatched = false;
	std::vector<const RE::BSLight*> skipCandidates;  // last frame's engine shadow lights with a source (sorted)
	struct SkippedMap
	{
		const RE::BSLight* light;
		std::uint32_t channel;
		// (46e) The light as last frame's trace had it (its spot cone): the fallback without this frame's RT result is
		// the cone, not the whole screen lit.
		bool hasEntry = false;
		RayTracingPointLights::MaskEntry entry{};
	};
	std::vector<RayTracingPointLights::MaskEntry> skipEntries;  // (46e) last frame's mask entries, sorted by light
	std::vector<SkippedMap> skippedMaps;            // this frame
	std::vector<const RE::BSLight*> skippedLights;  // this frame, sorted (the selection's forced sources)
	std::uint32_t skippedLastFrame = 0;
	std::uint64_t skippedTotal = 0;
	std::uint64_t skipFallbackFrames = 0;           // frames whose skipped maps got only the fallback (no trace)
	// (47w) Adaptive skip (PointLightsAdaptiveSkip): per engine shadow-map light, how much of the area it lights its traced shadow covers
	// (TracePointLightsCS counts it, read back a couple of frames late). Its shadow map is skipped only while skipAllowed: set after a
	// run of good frames, cleared at once by one bad frame, and treated as not allowed when the counts are stale (unsure = draw it).
	struct CoverageState
	{
		bool skipAllowed = false;
		bool everRestored = false;   // a bad frame was seen: the long run (kCoverageRestoreFrames) is needed to skip again
		std::uint32_t goodFrames = 0;
		std::uint32_t lastSampleFrame = 0;  // globals::state->frameCount of the last read-back holding it
		float share = 0.0f;                 // last uncovered share of its lit pixels
	};
	std::unordered_map<const RE::BSLight*, CoverageState> coverageStates;
	std::uint64_t coverageSamplesSeen = 0;
	std::uint32_t restoredThisFrame = 0;     // native lights SkipShadowMap left drawn this frame because of the coverage
	std::uint32_t restoredLastFrame = 0;
	float coverageShareMax = -1.0f;          // last read-back: the largest uncovered share among the counted lights (-1 = none)
	std::uint64_t restoreEvents = 0;         // lights switched from skipped to drawn (diagnostics)
	void UpdateCoverage();
	void ClearCoverage();
	bool hooksInstalled = false;

	// (46f) Automatic switch-offs are a runtime state, not the saved setting: the user's choice stays on and is retried
	// next session (or with Retry / ticking the box off and on).
	bool pointAutoOff = false;
	bool interiorAutoOff = false;
	[[nodiscard]] bool PointLightsOn() const { return settings.PointLights && !pointAutoOff; }
	[[nodiscard]] bool InteriorsOn() const { return settings.PointLightsInteriors && !interiorAutoOff; }

	// (46f) RTAO.
	struct alignas(16) AOCompositeCB
	{
		std::uint32_t Size[4];  // render width, height, flags, debug view
		float Params[4];        // strength, this frame's weight in the history, history clamp slack, RT fade-in
		float Detail[4];        // (46t) detail strength, normal weight power (0 = the 45 degree gate only), unused x2
		float Camera[4];        // (46t) the game's CameraData (linear depth in RTAOFilterCS)
		// (47l) Temporal v2 (RTAOCommon.hlsli; appended at byte 64, the fields above unchanged). Filled every frame.
		float InvViewProj[16];   // 64: this frame's (jittered, camera-relative), as the trace's
		float PrevViewProj[16];  // 128: last frame's (jittered), relative to its own camera
		float ViewInverse[16];   // 192: this frame's view-to-world
		float CameraDelta[4];    // 256: xyz this camera minus last frame's; w pixels per unit at linear depth 1
		float Temporal[4];       // 272: min history weight, large-scale sigma (units), history-fix frames, max history length
		float Clamp[4];          // 288: statistical clamp k (both terms), minimum half width detail / large-scale, unused
	};
	STATIC_ASSERT_ALIGNAS_16(AOCompositeCB);
	static_assert(sizeof(AOCompositeCB) == 304, "RTAOCommon.hlsli RTAOCB");
	/// (49a) DeferredCompositeCS RT_SPECOCC: cbuffer RTSpecOccCB (b2).
	struct alignas(16) SpecOccCompositeCB
	{
		std::uint32_t On = 0;   // t21 holds this frame's blurred bent normal (0: the scalar specular AO, as 48n)
		float Strength = 0.0f;  // 0 - 1
		float pad[2]{};
	};
	STATIC_ASSERT_ALIGNAS_16(SpecOccCompositeCB);
	static constexpr std::uint32_t kAOFlagContact = 1u, kAOFlagDarker = 2u, kAOFlagHistory = 4u, kAOFlagSplit = 8u;  // RTAO*CS.hlsl (RTAOCommon.hlsli)
	static constexpr std::uint32_t kAOFlagDetail = 16u, kAOFlagValidity = 32u, kAOFlagDetailHistory = 64u;                         // (46t)
	[[nodiscard]] bool AOOn() const { return settings.AO && !aoAutoOff; }
	/// Switches RTAO off for this session (not the setting) with a reason for the page; the rest of Ray Tracing goes on.
	void SwitchOffAO(std::string a_reason);
	void UpdateAO();
	/// RunFrame / (46h) RunInteriorFrame, before the trace is recorded: this frame's RTAO input. False = no RTAO this frame.
	/// a_interior: the RT weight is 1 everywhere inside the interior's box (no distance fade).
	bool PrepareAO(RayTracingRT::FrameInput& a_input, const float a_traceRect[4], bool a_interior = false);
	[[nodiscard]] bool AOInteriorsOn() const { return AOOn() && settings.AOInteriors && !interiorAutoOff; }
	bool aoInteriorThisFrame = false;  // (46h) this frame's RTAO is the interior one (its mode: AOModeInterior)
	bool aoInteriorRequested = false;  // (46h) AOInteriors as last seen (ticking it again retries an interior switch-off)
	int aoModeThisFrame = -1;          // (46h) F7 rtao_mode: the mode of this frame's RTAO (-1 = not traced)
	// (46h) RTAO fade-in whenever it starts after a gap (entering an interior whose capture finished after the hand-off fade, RTAO
	// switched on, Screen Space GI back on): never a pop from SSGI's AO to RTAO, also outside the transition's own fade.
	std::uint32_t aoLastCompositeFrame = UINT32_MAX;
	std::int64_t aoRampStart = 0;
	float aoRamp = 0.0f;
	bool EnsureAOFilter(std::uint32_t a_width, std::uint32_t a_height);
	void ReleaseAOFilter();
	RayTracingRT::AOInput aoInput{};
	bool aoAutoOff = false;
	bool aoRequested = false;
	std::string aoOffReason;
	AODebugView aoDebugView = AODebugView::Off;  // not persisted
	bool aoThisFrame = false;      // this frame's trace carried RTAO (DrawAmbientOcclusion consumes it)
	bool aoComposited = false;     // DrawAmbientOcclusion mixed it into the AO this frame
	bool aoComposedLastFrame = false;
	bool aoDebugDrawn = false;     // its debug view wrote debugColor this frame (the overlay draws it)
	std::uint32_t aoWidth = 0, aoHeight = 0;
	DenoiseTexture aoLoDepth, aoLoNormal, aoFiltered, aoHistory[2], aoOut;
	// (49a) RT Specular Occlusion: the bent normal blurred (RTSpecOccCS: horizontal into specOccTemp, vertical into specOccOut; RGBA8,
	// render size, made on first use, released with the filter textures or when the switch goes off) and the composite's b2.
	DenoiseTexture specOccTemp, specOccOut;
	std::uint32_t specOccWidth = 0, specOccHeight = 0;
	std::uint64_t specOccBytes = 0;
	std::uint32_t specOccFrame = UINT32_MAX;  // State::frameCount when specOccOut was written (the composite reads it that frame only)
	bool specOccTracedThisFrame = false;      // PrepareAO asked the trace for the bent normal
	std::string specOccFault;                 // why it is off this session (shader / texture failure)
	// (49b) RT fog: the grid the fog published, this frame's input, and per texture set what was traced into it.
	FogGridInfo fogGrid{};
	RayTracingRT::FogInput fogInput{};
	struct FogRecord
	{
		std::uint32_t frame = UINT32_MAX;
		bool sun = false, lights = false;
		std::uint32_t grid[3]{};
		bool thisFrame = false;  // (R8) submitted right behind the point lights for the D3D11 side of the same frame
		std::uint64_t fence = 0;
	};
	FogRecord fogRecord[2]{};
	std::uint32_t fogSunFrames = 0, fogLightFrames = 0, fogShownSun = 0, fogShownLights = 0;  // passes per second (panel)
	std::int64_t fogCountStart = 0;
	/// Fills fogInput for this frame (a_input.fog = &fogInput, or null): the fog's grid of last frame, this frame's camera.
	void PrepareFogInput(RayTracingRT::FrameInput& a_input, bool a_sun);
	void PrepareFogGrid(RayTracingRT::FrameInput& a_input, bool a_sun);  // the 49b part of PrepareFogInput (the fog grid)
	// (R8, spec-r6-r8 4.3, RayTracing/FogWater.cpp) "New Rules: Water This Frame": this frame's water surface drawn before the trace
	// (DrawWaterSurface), the water's own lights traced in the fog list (fogInput.water), read by the water draws (BindWaterOwn, t120 / t121).
	[[nodiscard]] bool WaterThisFrameWanted() const;
	void PrepareWaterInput(RayTracingRT::FrameInput& a_input);
	bool DrawWaterSurface(std::uint32_t a_width, std::uint32_t a_height);
	bool EnsureWaterSurfaceShaders();
	void PrewarmWaterSurface(std::uint32_t& io_m, std::uint32_t& io_n);  // (R8) the surface pass's VS / PS (RayTracingSchedule.cpp prewarm)
	void BindWaterOwn(ID3D11DeviceContext* a_context, bool a_on);
	[[nodiscard]] std::string R8StatusDetail(Family a_family) const;
	winrt::com_ptr<ID3D11VertexShader> waterSurfVS;
	winrt::com_ptr<ID3D11PixelShader> waterSurfPS;
	winrt::com_ptr<ID3D11Buffer> waterSurfVertices, waterSurfCB;
	winrt::com_ptr<ID3D11ShaderResourceView> waterSurfVerticesSRV;
	winrt::com_ptr<ID3D11RasterizerState> waterSurfRS;
	std::uint32_t waterSurfVerticesBytes = 0;
	bool waterSurfFailed = false;              // its shaders or buffers could not be made this session (the status says so)
	std::uint32_t waterSurfFrame = UINT32_MAX;  // the frame the surface was drawn (the fog list traces the water's lights from it)
	std::uint32_t waterOwnFrame = UINT32_MAX;   // the frame the water's own lights were submitted (NoteFogTraced)
	std::uint64_t waterOwnFence = 0;
	bool waterOwnBound = false;                 // t120 / t121 are bound for the water draws
	std::uint32_t waterSurfShapes = 0, waterSurfSkipped = 0;  // last drawn surface: water shapes drawn, shapes skipped (no buffers, unknown format)
	// (R8 follow-up) The vertex copy per engine vertex buffer (FogWater.cpp DrawWaterSurface): a reference keeps the pointer unique while cached.
	struct WaterVbEntry
	{
		winrt::com_ptr<ID3D11Buffer> vb;
		std::uint32_t bytes = 0, offset = 0;  // offset UINT32_MAX = past the copy's cap
		bool dynamic = false, copied = false;
	};
	std::vector<WaterVbEntry> waterVbCache;
	// (R8 telemetry) Last surface pass: CPU ms (whole pass, -1 = not run) and of the vertex copies, bytes copied; layouts made (session total).
	float waterSurfCpuMs = -1.0f, waterSurfCopyMs = 0.0f;
	std::uint64_t waterSurfCopyBytes = 0, waterSurfLayouts = 0;
	/// After ExecuteFrame: what went into which set.
	void NoteFogTraced(const RayTracingRT::FrameInput& a_input, bool a_traced);
	winrt::com_ptr<ID3D11ComputeShader> specOccHCS, specOccVCS;
	std::unique_ptr<ConstantBuffer> specOccCB;
	bool EnsureSpecOcc(std::uint32_t a_width, std::uint32_t a_height);
	void ReleaseSpecOcc();
	void RunSpecOcc(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_normal, bool a_debug);
	std::uint32_t aoHistoryIndex = 0;
	bool aoHistoryValid = false;
	std::uint32_t aoHistoryFrame = 0;  // State::frameCount when the history was written (valid for the next frame only)
	std::uint64_t aoD3D11Bytes = 0;
	std::unique_ptr<ConstantBuffer> aoCB;
	winrt::com_ptr<ID3D11ComputeShader> aoTemporalCS, aoCompositeCS;
	winrt::com_ptr<ID3D11SamplerState> aoLinearSampler;
	float aoCpuMs = 0.0f;
	// (46t) Two scales, normal-guided and full-resolution filtering (RTAOFilterCS). The extra textures are made only when a
	// switch needs them (EnsureAOExtras: created into locals, kept only when all succeed); failing that, this session falls
	// back to the 46s filter (aoExtrasFault) -- RTAO and the rest of Ray Tracing go on.
	bool EnsureAOExtras(bool a_quarter, bool a_full, bool a_detail);
	void ReleaseAOExtras();
	struct AOTraceShape
	{
		bool detail = false;     // the trace carried the two scales (TraceAOCS .b / .a)
		int detailRays = 0;      // near rays per pixel
		float detailLength = 0;  // the near / far split (units)
		int alphaBudget = 0;     // AOAlphaBudget in effect
		int broadRate = 0;       // (50m) the broad ray rate traced (0 every pixel, 1 half, 2 one in four)
		std::uint32_t traceFrame = 0;  // (50m) TraceAOCS Params.x (frameIndex % 1024): which lattice carried the far sample
	};
	AOTraceShape aoShapeThisFrame{};  // what PrepareAO put into this frame's trace (DrawAmbientOcclusion filters accordingly)
	DenoiseTexture aoLoW, aoLoWBlur;                            // quarter resolution (value, weight), R8G8
	DenoiseTexture aoFullTemp;                                  // full resolution (value, weight) between the separable passes
	DenoiseTexture aoDetailFiltered, aoDetailHistory[2];        // the detail term
	std::uint32_t aoExtrasWidth = 0, aoExtrasHeight = 0;
	std::uint64_t aoExtrasBytes = 0;
	std::string aoExtrasFault;
	std::uint32_t aoDetailHistoryIndex = 0;
	bool aoDetailHistoryValid = false;
	std::uint32_t aoDetailHistoryFrame = 0;
	winrt::com_ptr<ID3D11ComputeShader> aoFDownCS, aoFBlurHCS, aoFBlurVCS, aoFUpCS, aoFFullHCS, aoFFullVCS, aoFDetailCS, aoDetailTemporalCS;
	// F7 (the last composite): filter path -1 none, 0 quarter (46s), 1 quarter (46t), 2 full resolution; its switches.
	int aoLastFilter = -1;
	int aoLastDetailRays = -1;
	float aoLastDetailLength = -1.0f;
	int aoLastNormalGuided = -1;
	int aoLastAlphaBudget = -1;
	// (47l) RTAO: Temporal v2. History lengths (R8G8_UNORM: n / 255, large / detail) and our own last-frame geometry (R32_UINT:
	// linear depth f16 | octahedral world normal 8:8), both ping-pong at render size, made on first use (failing that: 47k this
	// session), released with the filter textures or when the switch goes off. Every history resets when the switch changes, at a
	// camera cut (the camera moved more than kAOCutDistance or turned more than 60 degrees in a frame), after a gap of a frame.
	bool EnsureAOTemporalV2();
	void ReleaseAOTemporalV2();
	DenoiseTexture aoV2Length[2], aoV2Geometry[2];
	std::uint32_t aoV2Index = 0;
	std::uint32_t aoV2Width = 0, aoV2Height = 0;
	bool aoV2Valid = false;           // the textures at aoV2Index hold last frame's (written in frame aoV2Frame)
	std::uint32_t aoV2Frame = 0;
	bool aoV2Last = false;            // Temporal v2 as last composited (a change resets every history)
	std::uint64_t aoV2Bytes = 0;
	std::string aoV2Fault;
	winrt::com_ptr<ID3D11ComputeShader> aoTemporalV2CS;
	// (50m) "Broad Term: Temporal Checkerboard Reconstruction" (Settings::AOCheckerboardResolve, RTAOResolveCS): with a partial broad rate a
	// pixel not traced this frame takes its own reprojected sample from the frame(s) it was traced; the filters read that full-resolution far
	// input instead of the raw trace. Ping-pong R8G8B8A8_UNORM at render size (this frame's input = next frame's history) and, only without
	// Temporal v2 (whose geometry it reuses), its own R32_UINT geometry pair. Made only while the switch is on and the rate is partial;
	// failing them this session: the 50l fill (aoCbFault).
	bool EnsureAOCheckerboard(bool a_ownGeometry);
	void ReleaseAOCheckerboard();
	DenoiseTexture aoCbHistory[2], aoCbGeometry[2];
	std::uint32_t aoCbIndex = 0;
	std::uint32_t aoCbWidth = 0, aoCbHeight = 0;
	bool aoCbValid = false;            // aoCbHistory[aoCbIndex] holds last frame's output (frame aoCbFrame, trace frame aoCbTraceFrame)
	bool aoCbLastOwnGeometry = false;  // last frame wrote its own geometry (aoCbGeometry[aoCbIndex])
	std::uint32_t aoCbFrame = 0, aoCbTraceFrame = 0;
	int aoCbRate = 0;
	std::uint64_t aoCbBytes = 0;
	std::string aoCbFault;
	winrt::com_ptr<ID3D11ComputeShader> aoResolveCS;
	// (47r) RTAO: Filter Only Where Traced (Settings::AOPostTracedOnly). Per 8x8 tile of the render size: traced or not (RTAO_TILE_MARK),
	// then the Chebyshev distance in tiles to the nearest traced tile (RTAO_TILE_DIST, separable, capped; R8_UINT, 255 = farther); each
	// filter / history pass skips the groups farther than the reach it needs. Made on first use; failing that: 47q this session.
	bool EnsureAOTiles();
	void ReleaseAOTiles();
	DenoiseTexture aoTileMark, aoTileH, aoTileDist;
	std::uint32_t aoTilesWidth = 0, aoTilesHeight = 0;
	std::uint64_t aoTilesBytes = 0;
	std::string aoTilesFault;
	winrt::com_ptr<ID3D11ComputeShader> aoTileMarkCS, aoTileDistHCS, aoTileDistVCS, aoTemporalV2WideCS;
	// (47r) Screen Space Shadows: Tile Mask for RT Casters (Settings::SSSTileMask): per 8x8 tile of the visibility texture, which kinds of
	// pixels it has (DenoiseTileCS SSS_CASTER_TILES; R8_UINT). Null = the per-pixel mask only (47q).
	ID3D11ShaderResourceView* MakeSSSCasterTiles();
	DenoiseTexture sssCasterTiles;
	std::uint32_t sssCasterTilesWidth = 0, sssCasterTilesHeight = 0;
	std::string sssCasterTilesFault;
	winrt::com_ptr<ID3D11ComputeShader> sssCasterTilesCS;
	struct AOPrevCamera
	{
		bool valid = false;
		std::uint32_t frame = 0;
		float viewProj[16]{};
		double camera[3]{};
		float forward[3]{};
	} aoPrevCamera;
	/// The RTAO filter and mix (DrawAmbientOcclusion, inside its try / catch).
	void DrawAmbientOcclusionImpl();
};
