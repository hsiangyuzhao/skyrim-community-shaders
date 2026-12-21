#include "RayTracing.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read
#include <bit>  // (53k) std::bit_ceil

#include "Deferred.h"
#include "Features/RayTracing/CasterFilter.h"
#include "Features/RayTracing/Wind.h"
#include "Features/RayTracing/RtJobs.h"  // (S1.4a C1) the job pool starts with the resources (its worker count goes into the log)
#include "Features/RayTracing/SelectorMirror.h"  // (S3.1a C7) TEMPORARY: the Mirror Check's kind "selector"
#include "Features/RayTracing/FamilyBits.h"      // (R6) the header record's family bits
#include "Features/RayTracing/LightRec.h"  // (S3.1b C12) a standalone snapshot's light-input recording closes at the next frame start
#include "Utils/LightRegistry.h"  // (S3.1a C6) PeekPresenceShare (the unanswered count)
#include "Features/DynamicCubemaps.h"
#include "Features/ExponentialHeightFog.h"  // (49b) Particles Use RT Shadows needs its volumetric fog grid
#include "Features/GrassOptimizations.h"  // (49c) the loading-screen thread's grass uploads, the grass staging probe
#include "Features/LightLimitFix.h"  // (48g) the hit shading reads its light list
#include "Features/InteriorSun.h"    // (53h) Interior Sun cells: the reflection hits' sun ray
#include "Features/InverseSquareLighting.h"  // (53h) Brightness Fix: Lighting's attenuation follows whether ISL is loaded
#include "Features/IBL.h"           // (53o) Shading Matches Screen: Ambient as on Screen (its SH probes)
#include "Features/CloudShadows.h"  // (53o) Shading Matches Screen: Cloud Shadows
#include "Features/DynamicSnow.h"     // (53p) Shading Matches Screen: Snow
#include "Features/WetnessEffects.h"  // (53p) Shading Matches Screen: Wet Banks
#include "Features/WindowLight.h"   // (53o) Shading Matches Screen: Window Light Glass
#include "Features/Skylighting.h"    // (48g) and its probes
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpacePointLightShadows.h"
#include "Features/RenderDoc.h"  // (53m) RenderDoc: Keep Ray Tracing
#include "Features/ScreenSpaceRayTracing.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/Skin.h"  // (53aj B5) Transmission Not Cut by Shadows: the skin receivers of the hair pass
#include "Utils/Screenshot.h"  // (53ax) the Ray Probe's centre crop
#include "Features/Upscaling.h"
#include "Features/RRRoute.h"  // (53ad) the global DLSS RR route
#include "Features/RayTracing/DenoiseRoute.h"  // (S3.2) the denoise route machine
#include "Menu.h"  // (53p) Attribute Buffer: Grow With Free VRAM (DXGI budget)
#include "BuildLabel.h"  // (53z) the Ray Probe's header
#include "State.h"
#include "Utils/FrameTrace.h"
#include "Utils/RuntimeCompile.h"  // (54o)
#include "ShaderCache.h"            // (54o) the compile queue's waiting rule behind a loading screen
#include "Utils/PerfOptions.h"
#include "Utils/Batch39Engine.h"
#include "Utils/GpuTimers.h"
#include "Utils/LightCensus.h"
#include "Utils/OcclusionOwners.h"  // (A1) direct-light occlusion owners
#include "Utils/WaterReflections.h"
#include "Utils/HistoryRegistry.h"  // (stage C, C4)
#include "Utils/ViewHistory.h"  // (stage C, C3)
#include "Features/RayTracing/Internal.h"  // (53ae) R1: the tables shared with Settings.cpp / Menu*.cpp / Telemetry.cpp

namespace
{
	constexpr float kCaptureBudgetMs = 1.0f;      // CPU per frame for capturing new cells (45j: 1.5 -> 1.0, resumable per shape)
	constexpr std::uint32_t kBuildBudget = 131072;  // triangles of BLAS builds per frame (about one chunk)
	constexpr float kHandOffBand = 2048.0f;       // half a cell: RT fades back to the cascades here
	constexpr float kMaxRayLength = 16384.0f;
	constexpr std::uint64_t kAccelerationBudgetBytes = 1200ull << 20;  // BLAS + scratch; spec target is 1.5 GB in total
	constexpr std::uint32_t kFlagSkipShadowed = 1u, kFlagCoverage = 2u, kFlagFirstPerson = 4u;  // TraceShadowsCS
	constexpr std::uint32_t kFlagWorldNoise = 8u, kFlagStableNormal = 16u, kFlagAlphaFootprint = 32u;  // TraceShadowsCS (45j)
	constexpr std::uint32_t kFlagDebug = 2u;  // Common.hlsli
	constexpr std::uint32_t kFlagCombineSSS = 4u, kFlagHistoryValid = 32u, kFlagTraceSkipped = 64u;  // Common.hlsli (45j)
	// (45k) Denoiser and the trace flags it needs.
	constexpr std::uint32_t kFlagR2Noise = 64u, kFlagAdaptive = 128u, kFlagBlockerDist = 256u, kFlagRtSurface = 512u;  // TraceShadowsCS
	constexpr std::uint32_t kFlagPenumbra = 128u, kFlagCombineBlockerDist = 256u;                                       // Common.hlsli
	// (45l) Cost switches of the trace and the denoiser stages.
	constexpr std::uint32_t kFlagBlockerEdges = 1024u, kFlagCharCull = 2048u, kFlagFalloff = 4096u;  // TraceShadowsCS
	constexpr std::uint32_t kFlagSunOwnBody = 262144u, kFlagSunOwnTriSide = 524288u, kFlagSunHairCaster = 1048576u;  // (53ac) TraceShadowsCS: Sun: Own Body From the Smooth Surface
	constexpr std::uint32_t kFlagSunHairOnCard = 2097152u, kFlagSunHairOnly = 4194304u, kFlagSunHairStoch = 8388608u;  // (53af) TraceShadowsCS: under kFlagSunHairCaster
	constexpr std::uint32_t kFlagSunNearRelease = 16777216u, kFlagSunShadeOffset = 33554432u;  // (53ai) TraceShadowsCS: own-body terminator rules
	constexpr std::uint32_t kFlagSunHairDensity = 67108864u, kFlagSunClothCov = 134217728u;  // (53al) TraceShadowsCS: thin see-through layers (density: world[3])
	constexpr std::uint32_t kFlagSunOtherTMin0 = 268435456u;  // (53ao) TraceShadowsCS: Other Actors: No Character TMin
	constexpr std::uint32_t kFlagSunLayers = 536870912u;      // (R3 / R4) TraceShadowsCS: moded alpha records multiply (not on the SIGMA route)
	constexpr std::uint32_t kFlagSunTransmit = 0x40000000u;   // (A2) TraceShadowsCS: coverage candidates by their expected value (not on the SIGMA route)
	constexpr std::uint32_t kPatternNpcReduced = 16u;                                                  // TraceShadowsCS Extra.w
	constexpr std::uint32_t kPatternRoSheet = 256u, kPatternRoTrust = 512u, kPatternRoSmooth = 1024u;  // (fix54m) TraceShadowsCS Extra.w: RayOrigin.hlsli kRoFixSheet / kRoFixTrust << 8
	constexpr std::uint32_t kPatternSoftTerm = 2048u;  // (54n D1) TraceShadowsCS Extra.w: RayOrigin.hlsli kRoFixSoftTerm << 8 (Backend::ShadeNormalsRead)
	constexpr std::uint32_t kPatternSkinMap = 4096u;   // (54p item 5) TraceShadowsCS Extra.w: RayOrigin.hlsli kRoFixSkinMap << 8 (Backend::ShadeNormalsRead)
	constexpr std::uint32_t kPatternSkinFade = 8192u;  // (V1 F2) TraceShadowsCS Extra.w: RayOrigin.hlsli kRoFixSkinFade << 8 (not on the SIGMA route)
	constexpr std::uint32_t kFlagSpatial = 512u, kFlagDenoiseHalf = 1024u, kFlagSigma = 2048u, kFlagFalloffDenoise = 4096u;  // Common.hlsli
	constexpr std::uint32_t kCombineFlagUniformTiles = 8192u;  // (47r) Common.hlsli kFlagUniformTiles: CombineCS fast path (t6 = the denoiser's tiles)
	// (47y) Common.hlsli: CombineCS motion-vector history candidate (t7 = the motion vectors), CombineCS no-history smoothing, DenoiseSpatialCS
	// per-pixel penumbra radius between tile centres.
	constexpr std::uint32_t kCombineFlagMotionHistory = 16384u, kCombineFlagNoHistorySmooth = 32768u, kCombineFlagSmoothTileRadius = 65536u;
	constexpr std::uint32_t kCombineFlagSunCodes = 131072u;  // (U1-3) Common.hlsli kFlagSunCodes: Visibility.y carries the trace's no-answer codes (not a coverage frame)
	constexpr float kBlockerRange = 4096.0f;    // TraceShadowsCS kBlockerRange
	// (45k) Loading screens: build budgets (frame time does not matter there), warm-up after them.
	constexpr std::uint32_t kLoadingBuildTriangles = 1u << 20;  // per submission (TDR-safe: about 8 frames' worth of normal builds)
	constexpr std::uint32_t kLoadingMaxBuilds = 128;  // (46g) 64 -> 128 (a CPU budget per frame now; 8 contexts x 128 stay within the postbuild slots)
	// (46g) Transition budgets: render-thread ms per frame. Loading / black screen: nothing visible; WarmUp: visible, not handed off.
	constexpr float kLoadingBuildCpuMs = 12.0f, kBlackBuildCpuMs = 10.0f;
	constexpr float kBlackCaptureBudgetMs = 8.0f;
	constexpr float kBlackSkinUploadCpuMs = 6.0f;
	constexpr double kBlackMaxMs = 4000.0;  // a Fader Menu open longer than this after a loading screen is not the black screen
	constexpr double kLateHoldMs = 4000.0;  // items not ready at the hand-off wait at most this long for the late batch
	constexpr double kWarmUpTimeoutMs = 5000.0;
	constexpr double kFadeInMs = 500.0;
	constexpr std::uint32_t kAlphaCopiesPerFrame = 16;  // (45h) 256x256 alpha copies made per frame (5 small dispatches each)
	// (49c) "Finish Loading Work Behind the Loading Screen".
	constexpr float kArrivalCaptureMs = 40.0f;        // per iteration: capture / object scan
	constexpr float kArrivalBuildMs = 30.0f;          // per iteration: BLAS build recording (one submission each, TDR-safe size)
	constexpr std::uint32_t kArrivalWaitMs = 50;      // longest wait for our own D3D12 submissions per iteration
	constexpr double kArrivalNoProgressMs = 400.0;    // nothing changed and nothing in flight this long: done
	constexpr double kLoadThreadBudgetMs = 8.0;       // the loading-screen thread's D3D11 work per present
	constexpr std::uint32_t kLoadThreadCopiesMax = 64;  // alpha copies per present there
	constexpr std::uint32_t kBlackAlphaCopies = 256;  // alpha copies per frame while the screen is black after the loading screen
	constexpr double kReadyNoProgressMs = 500.0;      // the hand-off's no-progress rule
	// (48f) Capture Materials: 128x128 texture copies per frame (one dispatch each) while playing / in the black screen and warm-up after a loading
	// screen, each with a render-thread CPU cap (the first copy of a frame always goes).
	constexpr std::uint32_t kMaterialCopiesPerFrame = 12, kMaterialCopiesTransition = 256;
	constexpr float kMaterialCopyCpuMs = 0.3f, kMaterialCopyCpuMsTransition = 4.0f;
	// (48g) The shading half: the Off-screen Hit Color switch fades over this long; a material fades in over this many frames once its copy
	// is ready (no pop when the copies arrive after entering an area).
	constexpr double kShadeFadeMs = 400.0;
	constexpr float kShadeFadeInFrames = 30.0f;
	constexpr float kCharacterSelfShadowOffset = 6.0f;  // hits on characters nearer than this along the sun ray are ignored (units)

	struct LoadingMenuSink : RE::BSTEventSink<RE::MenuOpenCloseEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
		{
			// Load game, fast travel, door into another worldspace: every captured cell is stale.
			// (45k) Also when it closes: the warm-up starts.
			if (a_event && a_event->menuName == RE::LoadingMenu::MENU_NAME)
				globals::features::rayTracing.OnLoadingScreen(a_event->opening);
			// (46g) The black screen after a loading screen (the fade back in).
			if (a_event && a_event->menuName == RE::FaderMenu::MENU_NAME)
				globals::features::rayTracing.OnFader(a_event->opening);
			return RE::BSEventNotifyControl::kContinue;
		}
	};
	LoadingMenuSink g_loadingSink;

	// (46k) The engine's own transition events: cells fully loaded (behind the loading screen), the teleport's stages, the end
	// of a fast travel, a loaded game. The handlers only record (Ray Tracing acts on them on the render thread).
	struct TransitionEventSink :
		RE::BSTEventSink<RE::TESCellFullyLoadedEvent>,
		RE::BSTEventSink<RE::TESFastTravelEndEvent>,
		RE::BSTEventSink<RE::TESLoadGameEvent>,
		RE::BSTEventSink<RE::PositionPlayerEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESCellFullyLoadedEvent* a_event, RE::BSTEventSource<RE::TESCellFullyLoadedEvent>*) override
		{
			if (a_event && a_event->cell)
				globals::features::rayTracing.OnCellFullyLoaded(a_event->cell);
			return RE::BSEventNotifyControl::kContinue;
		}
		RE::BSEventNotifyControl ProcessEvent(const RE::TESFastTravelEndEvent*, RE::BSTEventSource<RE::TESFastTravelEndEvent>*) override
		{
			globals::features::rayTracing.OnFastTravelEnd();
			return RE::BSEventNotifyControl::kContinue;
		}
		RE::BSEventNotifyControl ProcessEvent(const RE::TESLoadGameEvent*, RE::BSTEventSource<RE::TESLoadGameEvent>*) override
		{
			globals::features::rayTracing.OnLoadGame();
			return RE::BSEventNotifyControl::kContinue;
		}
		RE::BSEventNotifyControl ProcessEvent(const RE::PositionPlayerEvent* a_event, RE::BSTEventSource<RE::PositionPlayerEvent>*) override
		{
			if (a_event)
				globals::features::rayTracing.OnPositionPlayer(static_cast<int>(a_event->type.get()));
			return RE::BSEventNotifyControl::kContinue;
		}
	};
	TransitionEventSink g_transitionSink;

	// (46m) Equip / unequip: that actor's 3D is walked in full for the next frames (Character Scan Cache). Records only.
	struct EquipEventSink : RE::BSTEventSink<RE::TESEquipEvent>
	{
		RE::BSEventNotifyControl ProcessEvent(const RE::TESEquipEvent* a_event, RE::BSTEventSource<RE::TESEquipEvent>*) override
		{
			if (a_event && a_event->actor)
				RayTracingCharacters::Characters::NoteEquip(a_event->actor.get());
			return RE::BSEventNotifyControl::kContinue;
		}
	};
	EquipEventSink g_equipSink;
	constexpr double kEventsLogAfterCloseMs = 6000.0;  // (46k) the events line at the latest this long after the loading screen closed
	constexpr std::size_t kMaxQueuedCellEvents = 4096;

	// (47i) WaterPrepCS (Point Light Shadows on Water).
	struct alignas(16) WaterPrepConstants
	{
		float InvViewProj[16];  // row-major, as the trace's
		float RenderSize[4];    // xy size, zw 1 / size
	};
	// (53f) WaterPrepCS RT_REFLECT_WATER (RT water reflections: + the water height).
	struct alignas(16) WaterPrepReflectConstants
	{
		float InvViewProj[16];
		float RenderSize[4];
		float Camera[4];  // z: the camera's world z of InvViewProj's frame
	};
	// (53r) PrepareCS RT_BODY_MARK (b1).
	struct alignas(16) BodyMarkConstants
	{
		float PrevViewProj[16];  // row-major: last frame's unjittered view-projection, taking this frame's camera-relative positions
		float Params[4];         // x 1 = PrevViewProj valid
	};

	// (46b) Point-light shadows.
	constexpr std::uint32_t kPointWideIdleFrames = 600;  // (48a) point frames at K <= 4 before the slot 4 - 5 textures are freed
	constexpr float kPointMinShare = 0.02f;          // a light under 2 % of the pixel's point light is not traced
	constexpr float kPointMinContribution = 1e-3f;   // nor one that hardly lights it at all
	constexpr float kPointHistoryWeight = 0.25f;     // this frame's weight in the denoiser's history blend
	constexpr float kPointMaxFilterRadius = 12.0f;   // px
	constexpr float kPointSunShare = 0.05f;          // at a sunlit pixel a point light under 5 % of the sun's light there is not traced
	constexpr std::uint32_t kPointFlagCharacters = 1u, kPointFlagFirstPerson = 2u, kPointFlagCharCull = 4u;  // TracePointLightsCS
	constexpr std::uint32_t kPointFlagSticky = 8u;  // (46g) TracePointLightsCS ((47q) 16 = cull front: always, 32 = cull back: gone since 47n)
	constexpr std::uint32_t kPointFlagBeamOpening = 16u;  // (53am) TracePointLightsCS: Window Beams: Softness From the Opening (free since 47q)
	constexpr std::uint32_t kPointFlagRtSurface = 64u;  // (46y) TracePointLightsCS: mark traced-caster surfaces for SSPLS
	constexpr std::uint32_t kPointFlagWater = 128u;     // (47i) TracePointLightsCS: trace the sources from last frame's water too
	constexpr std::uint32_t kPointFlagSunProbe = 256u;  // (47q) TracePointLightsCS: reuse the sun pass's surface probe (its alpha variant)
	constexpr std::uint32_t kPointFlagSunCodes = 32u;  // (U1-3) TracePointLightsCS kFlagSunCodes: the sun output carries its no-answer codes (as Combine's kFlagSunCodes)
	constexpr std::uint32_t kPointFlagCoverage = 512u;  // (47w) TracePointLightsCS: count the engine shadow-map lights' uncovered pixels
	constexpr std::uint32_t kPointFlagCurvedRanking = 1024u;  // (47x) TracePointLightsCS: wider-fit normal + wrapped facing in the ranking
	constexpr std::uint32_t kPointFlagCloseContact = 2048u;   // (47x) TracePointLightsCS: character ray TMin 2 units (its kCloseContactTMin)
	constexpr std::uint32_t kPointFlagBeamRange = 4096u;        // (47z) TracePointLightsCS: beams rank 0 past their radius, not in the share total
	constexpr std::uint32_t kPointFlagStickyReproject = 8192u;  // (47z) TracePointLightsCS: sticky sources read where the surface was last frame
	constexpr std::uint32_t kPointDenoiseSmooth = 4u;          // (47x) PointDenoiseCS: per-slot rotated Poisson taps (Smoother Shadow Edges)
	constexpr std::uint32_t kPointDenoiseMotion = 8u, kPointDenoiseNoHistorySmooth = 16u;  // (47y) PointDenoiseCS: motion-vector history (t6), no-history smoothing
	// (48a) TracePointLightsCS: slots 4 - 5 (u4), last frame's slots 4 - 5 valid, Window Beams: Smooth Edges. PointDenoiseCS: slots 4 - 5
	// (t7 / u4), their history (t8) valid, Window Beams: Smooth Edges.
	constexpr std::uint32_t kPointFlagWide = 16384u, kPointFlagWidePrev = 32768u, kPointFlagBeamSmooth = 65536u;
	constexpr std::uint32_t kPointDenoiseWide = 32u, kPointDenoiseWideHistory = 64u, kPointDenoiseBeamSmooth = 128u;
	// (48c) TracePointLightsCS kFlagExtra: Extra Lights Where Crowded (K < 6: ranks K..5 traced where they hold kExtraShare of the pixel's point light).
	constexpr std::uint32_t kPointFlagExtra = 131072u;
	// (48k) Point Lights: Noise Fix. TracePointLightsCS: Decorrelated Sampling (every slot's disc sample from the beam pattern), Consistent
	// Dark Side (a ray from a traced surface whose smoothed normal faces away from the light is blocked). PointDenoiseCS (PL_FIX variant):
	// Decorrelated Sampling (taps rotated by a hash), Stable Penumbra (the beam path for every point slot), Close Blockers: Minimum Blur.
	constexpr std::uint32_t kPointFlagNoiseDecorrelate = 262144u, kPointFlagNoiseDarkSide = 524288u;
	// (49m) TracePointLightsCS: Dark Side Test Tolerant, Grazing-Angle Offset, Soft Hand-Off for Weak Lights
	// ((50b) 4194304u was Smooth Shadow Edges (extra rays), deleted with its trace loop; (53r) reused below).
	constexpr std::uint32_t kPointFlagDarkTolerant = 1048576u, kPointFlagGrazeOffset = 2097152u, kPointFlagSoftCut = 8388608u;
	constexpr std::uint32_t kPointFlagBeamNoSoftCut = 67108864u;  // (50k) TracePointLightsCS: Window Beams: No Soft Hand-Off
	// ((50n) 134217728u was (50l) Weak-Light Cut: Hysteresis at the Floor, deleted; (53r) reused below.)
	// (53r) TracePointLightsCS: Window Light / Lamp Light: No Patches on Bodies (body pixels: DepthMask's lowest bit, PrepareCS RT_BODY_MARK).
	constexpr std::uint32_t kPointFlagBodyBeam = 4194304u, kPointFlagBodyLamp = 134217728u;
	// (53t) TracePointLightsCS kBody2*: the second flag word, sent as Params.x = sources to scan + 256 x these (0 = 53s's value).
	constexpr std::uint32_t kPointBody2Side = 1u, kPointBody2Smooth = 2u, kPointBody2NoBack = 4u, kPointBody2Cloth = 8u, kPointBody2OnBody = 16u;  // (53v) Smooth (was 53t Terminator), OnBody
	constexpr std::uint32_t kPointBody2DebugNormal = 32u;  // (53v) Debug View "Point Lights: Character Smooth Normal"
	constexpr std::uint32_t kPointBody2ClothMark = 64u;    // (53w) Hair and Clothing: Works With Characters on Shadow Map (DepthMask bit 1)
	constexpr std::uint32_t kPointBody2NoGate = 128u;      // (53ac) the shared Visibility rules (TracePointLightsCS kBody2*)
	constexpr std::uint32_t kPointBody2OwnTriSide = 256u;
	constexpr std::uint32_t kPointBody2HairCaster = 512u;
	constexpr std::uint32_t kPointBody2WaterTMin0 = 1024u;
	constexpr std::uint32_t kPointBody2HairOnCard = 2048u, kPointBody2HairOnly = 4096u, kPointBody2HairStoch = 8192u;  // (53af) under kPointBody2HairCaster
	constexpr std::uint32_t kPointBody2NearRelease = 16384u, kPointBody2ShadeOffset = 32768u;  // (53ai) the last bits params[0] (scan + 256 x bodyRules, a float) keeps exact
	// (53al) TracePointLightsCS Params.w above K (bits 0 - 2; kParamHairDensity / kParamClothCov), the hair density x 255 in bits 5 - 12.
	constexpr std::uint32_t kPointParamHairDensity = 8u, kPointParamClothCov = 16u;
	constexpr std::uint32_t kPointParamOtherTMin0 = 8192u;  // (53ao) TracePointLightsCS kParamOtherTMin0 (above the density bits 5 - 12)
	// (53ax) TracePointLightsCS kParamTransmit (bit 14) and Own Clothing Cut-outs: Shadow Strength x 255 in bits 15 - 22 (all exact in a float).
	constexpr std::uint32_t kPointParamTransmit = 16384u, kPointParamClothStrengthShift = 15u;
	constexpr std::uint32_t kPointParamAimOwnLamp = 8388608u;  // (53ax) bit 23: Direct Fills: Own-Body Shadow Toward the Lamp
	/// (S1.2, D4) The one "need character normals" rule: does a reader of the published skinned-normals buffer (Backend::CharacterNormals,
	/// CharacterNormalsLayout.h) run this frame? The sun (TraceShadowsCS): Own Body From the Smooth Surface (53ac) or Other Actors: No
	/// Character TMin (53ao: VisNearOthers' entering test); the point lights (TracePointLightsCS, characters traced): Own Body Smooth-Surface
	/// Ray Start or its debug view (53v) or Other Actors: No Character TMin (53ao). Evaluated where the two passes are prepared: the point
	/// pass writes its part (PreparePointLights), the sun ORs its part after (same value and order as before S1.2).
	constexpr bool CharacterNormalsWanted(std::uint32_t a_sunFlags, std::uint32_t a_pointFlags, std::uint32_t a_pointBodyRules, std::uint32_t a_pointParams)
	{
		const bool sun = (a_sunFlags & (kFlagSunOtherTMin0 | kFlagSunOwnBody)) != 0u;
		const bool point = (a_pointFlags & kPointFlagCharacters) != 0u &&
		                   ((a_pointBodyRules & (kPointBody2Smooth | kPointBody2DebugNormal)) != 0u || (a_pointParams & kPointParamOtherTMin0) != 0u);
		return sun || point;
	}
	constexpr std::uint32_t kPointFlagMemoryless = 536870912u;   // (50n) TracePointLightsCS: Memoryless Per-Pixel Choice (GPU)
	constexpr std::uint32_t kPointFlagRemainder = 1073741824u;   // (50n) TracePointLightsCS: Remainder Ray (Ratio Estimator)
	constexpr std::uint32_t kPointFlagStickySameSurface = 268435456u;  // (50l) TracePointLightsCS: Stable Light Choice: Same Surface Only
	constexpr std::uint32_t kPointFlagBlueNoise = 16777216u;  // (50b) TracePointLightsCS: Blue-Noise Sampling (t10)
	constexpr std::uint32_t kPointFlagWhiteNoise = 33554432u;  // (50e) TracePointLightsCS: RR: White-Noise Sampling (the DLSS RR route only)
	// (49m) PointDenoiseCS: the trace wrote the fractional encoding (kFlagEdgeRays / kFlagSoftCut).
	constexpr std::uint32_t kPointDenoiseFractional = 65536u;
	constexpr std::uint32_t kPointDenoiseNoiseDecorrelate = 256u, kPointDenoiseNoiseStable = 512u, kPointDenoiseNoiseCloseBlur = 1024u;
	// (48m) PointDenoiseCS PL_CLEAN: Moving Characters: Clean Shadow History used / its moving test runs (t6 bound; also for the debug views).
	constexpr std::uint32_t kPointDenoiseClean = 4096u, kPointDenoiseCleanDetect = 8192u;
	// (49i) PointDenoiseCS PL_FIX: Smooth Hard Edges / Steady Edges (Point Lights > Advanced).
	constexpr std::uint32_t kPointDenoiseSmoothHard = 16384u, kPointDenoiseSteadyEdges = 32768u;
	// (47w) Adaptive skip thresholds (per frame, read back). Bad: more than 1 % of its lit pixels uncovered (and at least 32 pixels, so a
	// light lighting a handful of pixels does not flip on noise), or 4096 uncovered pixels whatever the share. Good: under 0.25 % and
	// under 1024 pixels. Skip again after kCoverageEnterFrames good frames (first time) or kCoverageRestoreFrames (after a bad frame);
	// the counts are stale (unsure: draw the map) kCoverageStaleFrames frames after the last read-back holding the light.
	constexpr float kCoverageBadShare = 0.01f, kCoverageGoodShare = 0.0025f;
	constexpr std::uint32_t kCoverageBadMinPixels = 32, kCoverageBadPixels = 4096, kCoverageGoodPixels = 1024;
	constexpr std::uint32_t kCoverageEnterFrames = 10, kCoverageRestoreFrames = 60, kCoverageStaleFrames = 15, kCoverageForgetFrames = 600;
	constexpr std::uint32_t kFlagProbeShare = 8192u;    // (47q) TraceShadowsCS: write the probe as the point pass makes it (Output.w 64 / 128)
	constexpr std::uint32_t kFlagProbeShareOpaque = 16384u;  // (47r) TraceShadowsCS: ... for the non-alpha point variant (no hit / opaque hit only)
	constexpr std::uint32_t kFlagCharNearest = 32768u;  // (50i) TraceShadowsCS: SIGMA: Nearest Character Blocker (closest-hit character ray, SIGMA only)
	constexpr std::uint32_t kFlagCharDebug = 65536u, kFlagSunOff = 131072u;  // (53p) TraceShadowsCS: Characters: RT vs Screen; the probe only (no sun rays)
	constexpr std::uint32_t kPointDenoiseHistory = 1u, kPointDenoiseDebug = 2u;                             // PointDenoiseCS
	constexpr float kBeamRayMargin = 64.0f;  // (46c) a window beam's ray goes this far past the interior's box
	// (46f) RTAO.
	// (48a) RT reflections step 1: TraceReflectCS flags, and how far a reflection ray looks (about 117 m; past it: a miss).
	constexpr std::uint32_t kReflectTraceCharacters = 1u, kReflectTraceFirstPerson = 2u, kReflectTraceTerrain = 4u, kReflectTraceRoughSolid = 8u;  // (48d) + Rough Rays: Leaves Solid
	constexpr std::uint32_t kReflectTraceWater = 16u, kReflectTraceLeavesSolid = 64u, kReflectTraceNoPlayer = 128u;  // (53f) + water class (stride in bits 8-11), leaves solid, no player
	constexpr std::uint32_t kReflectTraceWaterFill = 32u;  // (53j) Water: Fill Newly Uncovered Water (TraceReflectCS kFlagWaterFill)
	constexpr std::uint32_t kReflectTraceLampRay = 4096u;  // (53h) Shadows for Off-screen Hits: the strongest lamp's shadow ray (RT_MATERIAL, t9)
	constexpr std::uint32_t kReflectTraceLampNear = 8192u;  // (53k) Lamps in Reflections: Nearest 16 Only (TraceReflectCS kFlagLampNear)
	constexpr std::uint32_t kReflectTraceRangeLimit = 16384u, kReflectTraceRoughSolid25 = 32768u, kReflectTraceLampsSmooth = 65536u;  // (53k)
	constexpr std::uint32_t kReflectTraceSunAlpha = 0x20000u, kReflectTraceVertexColor = 0x40000u;  // (53o) Shading Matches Screen: Leaves, Vertex Colour
	constexpr std::uint32_t kReflectTraceCharNormal = 0x80000u, kReflectTraceSunAlphaAll = 0x100000u;  // (53p) Characters Facing the Ray, Sun Through Leaves
	constexpr float kReflectMaxRayLength = 8192.0f;
	constexpr float kAOFadeStartShare = 0.75f;  // the RT weight falls from 75 % of the distance to 0 at it (back to SSGI AO)
	constexpr float kAOHistoryWeight = 0.2f;    // this frame's weight in the clamped history blend
	constexpr float kAOClampSlack = 0.08f;      // the history may stray this far outside this frame's filtered 3x3 range
	constexpr std::uint32_t kAOTraceCharacters = 1u, kAOTraceFirstPerson = 2u;  // TraceAOCS
	constexpr std::uint32_t kAOGapFrames = 30;  // (46h) RTAO not mixed in for more than this many frames: it fades in again
	constexpr double kAOFadeInMs = 400.0;
	// (46t) Two scales and the RTAO filters.
	constexpr float kAONormalPower = 8.0f;  // Normal-Guided: tap weight dot(N, N_tap)^8 (0.6 at 20 degrees, 0.06 at the 45 degree gate)
	constexpr std::uint32_t kAOTraceDetail = 4u, kAOTraceAlphaHalf = 8u, kAOTraceAlphaOpen = 16u;  // TraceAOCS
	constexpr std::uint32_t kAOTraceSingleRay = 32u, kAOTraceHalfFar = 64u;  // (46y) TraceAOCS (two scales only)
	constexpr std::uint32_t kAOTraceDither8 = 128u, kAOTraceSelfFix = 256u;  // (47h) TraceAOCS: RGBA8 output dither, Character Self-Occlusion Fix
	constexpr std::uint32_t kAOTraceSmoothNormals = 512u;  // (47j) TraceAOCS: RTAO: Smooth Normals (AONormalPrepCS)
	constexpr std::uint32_t kAOTraceSmoothNormals2 = 1024u;  // (47k) TraceAOCS: RTAO: Smooth Normals v2 (offset along Ns, projection; always since 47n)
	constexpr std::uint32_t kAOTraceDynamicFlag = 2048u;     // (47n) TraceAOCS: mark pixels whose rays hit characters / moving objects (.b + 0.6)
	constexpr std::uint32_t kAOTraceQuarterFar = 4096u;      // (47q) TraceAOCS: the broad ray on one pixel of each 2x2, rotating
	constexpr std::uint32_t kAOTraceBent = 8192u;            // (49a) TraceAOCS: RT Specular Occlusion (the bent normal, u2)
	constexpr std::uint32_t kAOTraceCaptureHit = 16384u;     // (50p) TraceAOCS: Capture RTAO Frames: u2 holds the long ray's blocker record instead
	constexpr std::uint32_t kAOTraceNoiseGrid = 32768u;      // (50q) TraceAOCS: Broad Term: Noise on the Traced Pixels' Own Grid (partial broad rates)
	constexpr std::uint32_t kAOTraceOwnNotDynamic = 65536u;  // (53c) TraceAOCS: Own Body Is Not a Moving Occluder
	constexpr std::uint32_t kAOTraceActorMarks = 1048576u, kReflectTraceActorMarks = 0x800000u;     // (R1 / R2) DepthMask's low bits are marks (ActorMarks)
	constexpr std::uint32_t kAOTraceRayStart = 262144u, kAOTraceCharTable = 524288u;              // (R1 / R2) TraceAOCS kFlagRayStart / kFlagCharTable
	constexpr std::uint32_t kAOTraceOwnSheer = 0x200000u, kAOTraceRoSheet = 0x400000u, kAOTraceRoTrust = 0x800000u;  // (fix54m) TraceAOCS kFlagOwnSheer / kFlagRoSheet / kFlagRoTrust
	constexpr std::uint32_t kAOTraceSheerStrengthShift = 24u;  // (fix54m) TraceAOCS: the own sheer garment's strength x 255 in bits 24 - 31
	constexpr std::uint32_t kReflectTraceRayStart = 0x200000u, kReflectTraceCharTable = 0x400000u;  // (R1 / R2) TraceReflectCS
	constexpr std::uint32_t kReflectTraceOneStart = 0x1000000u;  // (A2) TraceReflectCS kFlagOneStart (RT_NEW_RULES variants)
	constexpr std::uint32_t kPointSourceCarriedHand = 1u << 24;                                     // (R2) PLSource.Info.w above the key (Visibility.hlsli)
	constexpr std::uint32_t kAOTraceNearDynamic = 131072u;   // (53c) TraceAOCS: Only Near Hits Shorten the Detail History (.b far-only code)
	constexpr std::uint32_t kAOFlagNormalDebug = 128u;       // (47k) RTAOCompositeCS: t5 holds this frame's Smooth Normals debug view
	// (47l) RTAO: Temporal v2. (TraceAOCS 2048 = the removed Blue-Noise Rays: never set since 47m.)
	constexpr std::uint32_t kAOFlagTemporalV2 = 256u;        // RTAOCommon.hlsli: Temporal v2 (RTAOTemporalCS RTAO_TEMPORAL_V2, the filters' world sigma)
	constexpr std::uint32_t kAOFlagGeometryValid = 512u;     // RTAOCommon.hlsli: last frame's geometry / history lengths valid
	constexpr std::uint32_t kAOFlagDynamicHistory = 1024u;   // (47n) RTAOCommon.hlsli: RTAO: Tight History Near Moving Things
	constexpr std::uint32_t kAOFlagTileSkip = 2048u;          // (47r) RTAOCommon.hlsli: RTAO: Filter Only Where Traced (t10 = the tile distances)
	constexpr std::uint32_t kAOFlagContactOnce = 4096u;       // (49h) RTAOCommon.hlsli: RTAO: Count Contact Once
	constexpr std::uint32_t kAOFlagDetailNearDynamic = 8192u; // (53c) RTAOCommon.hlsli: Only Near Hits Shorten the Detail History
	constexpr float kAOMinHistoryWeight = 0.1f;   // this frame's weight never below 1 / 10 (a = max(1 / (n + 1), 0.1))
	constexpr float kAOHistoryFixFrames = 4.0f;   // the history fix fades out over the first 4 frames of a pixel's history
	constexpr float kAOMaxHistoryLength = 32.0f;  // n is stored up to this (only n < 9 changes the weight)
	constexpr float kAOClampK = 2.0f;      // statistical clamp (both terms): mean +- 2 x the 5x5 standard deviation of this frame's filtered value
	constexpr float kAOClampMinDetail = 0.01f;  // ... at least +- 0.01 (detail term)
	constexpr float kAOClampMinLarge = 0.02f;   // ... at least +- 0.02 (large-scale term: its 5x5 is smooth, its frame-to-frame noise is not)
	constexpr float kAOWorldSigmaShare = 0.05f;   // the large-scale blur's sigma: 5 % of the ray length (100 units: 5 units), 2 - 10
	constexpr float kAOCutDistance = 512.0f;      // a camera cut: moved more than this in a frame (units) ...
	constexpr float kAOCutCos = 0.5f;             // ... or turned more than 60 degrees
	// (47j) AONormalPrepCS.
	struct alignas(16) AONormalConstants
	{
		float InvViewProj[16];
		float PrevViewProj[16];
		float PrevInvViewProj[16];
		float PrevViewInverse[16];
		float CameraDelta[4];
		float RenderSize[4];
		// (47k) x: 1 = Smooth Normals v2; y: debug view written to u1 (0 none, 1 confidence, 2 Ns, 3 Ng); zw unused.
		std::uint32_t Flags[4];
		// (47p) "RTAO: skip the normal prep where it is not used": the trace's rect (camera-relative xy min / max) and x = the distance
		// where its weight reaches 0, y = 1 to skip the pixels the trace never reads (outside the rect / beyond x, with a margin).
		float SkipRect[4];
		float SkipFade[4];
		// (48d) RT_REFLECT only (the plain variant declares the prefix): the pixel selection (roughness fade start / end, SSR distance
		// limit in units or 0) and x frame, y bit 0 = the material from the more confident candidate.
		float ReflectSelect[4];
		std::uint32_t ReflectFlags[4];
	};

	// (46c) BSShadowFrustumLight / BSShadowParabolicLight::RenderShadowmaps (vfunc 0x0A): Ray Tracing may skip the shadow
	// maps of lights it fully handles this frame (Point Lights > Stop Engine Shadow Maps, interiors only).
	struct FrustumLightRenderShadowmaps
	{
		static void thunk(RE::BSShadowLight* a_light, void* a2)
		{
			if (globals::features::rayTracing.loaded && globals::features::rayTracing.SkipShadowMap(a_light))
				return;
			func(a_light, a2);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	/// (49c) Probe, log only: the LoadingMenu's hide messages (time and thread). Nothing is delayed or changed; kForceHide is passed on as is.
	struct LoadingMenuProcessMessage
	{
		static RE::UI_MESSAGE_RESULTS thunk(RE::LoadingMenu* a_menu, RE::UIMessage& a_message)
		{
			const auto type = a_message.type.get();
			if ((type == RE::UI_MESSAGE_TYPE::kHide || type == RE::UI_MESSAGE_TYPE::kForceHide) && globals::features::rayTracing.loaded)
				globals::features::rayTracing.NoteLoadingHideMessage(type == RE::UI_MESSAGE_TYPE::kForceHide);
			return func(a_menu, a_message);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};
	/// The shadow mask channel of a shadow light (UINT32_MAX when unreadable).
	std::uint32_t ReadShadowChannel(RE::BSShadowLight* a_light)
	{
		__try {
			return a_light->GetRuntimeData().shadowLightIndex;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return UINT32_MAX;
		}
	}
	struct ParabolicLightRenderShadowmaps
	{
		static void thunk(RE::BSShadowLight* a_light, void* a2)
		{
			if (globals::features::rayTracing.loaded && globals::features::rayTracing.SkipShadowMap(a_light))
				return;
			func(a_light, a2);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct GpuBucketScope
	{
		explicit GpuBucketScope(Util::GpuBucket a_bucket) :
			bucket(a_bucket) { Util::GpuPassTimers::GetSingleton()->Begin(bucket); }
		~GpuBucketScope()
		{
			if (open)
				Util::GpuPassTimers::GetSingleton()->End(bucket);
		}
		GpuBucketScope(const GpuBucketScope&) = delete;
		GpuBucketScope& operator=(const GpuBucketScope&) = delete;
		// (45k) Another timed pass in between (GPU timer intervals cannot nest).
		void Pause()
		{
			if (open)
				Util::GpuPassTimers::GetSingleton()->End(bucket);
			open = false;
		}
		void Resume()
		{
			if (!open)
				Util::GpuPassTimers::GetSingleton()->Begin(bucket);
			open = true;
		}
		Util::GpuBucket bucket;
		bool open = true;
	};

	std::int64_t Qpc()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart;
	}

	double QpcMs()
	{
		static const double toMs = [] {
			LARGE_INTEGER f;
			QueryPerformanceFrequency(&f);
			return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
		}();
		return toMs;
	}
}

void RayTracing::OnLoadingScreen(bool a_open)
{
	{
		// (46k) The transition's event record (a previous one not logged yet is logged now, marked as cut short).
		std::scoped_lock lock(eventsMutex);
		const std::int64_t now = Qpc();
		if (a_open) {
			if (events.pending)
				logger::info("[RayTracing] Transition events (cut short by the next loading screen): {}", DescribeTransitionEvents(events));
			events = {};
			events.loadingOpen = now;
			events.pending = true;
			// (49c) Probes of this transition.
			cellEventThreads.clear();
			hideMessageQpc = postLoadGameQpc = 0;
			hideMessageThread = postLoadGameThread = 0;
		} else if (events.pending) {
			events.loadingClose = now;
		}
	}
	if (a_open) {
		scene.RequestFlush();
		characters.RequestFlush();  // (45i)
		loadingOpen.store(true);
		if (globals::features::grassOptimizations.loaded)
			globals::features::grassOptimizations.bucketStore.ResetStaging();  // (49c) log-only grass staging times
	} else {
		loadingOpen.store(false);
		loadingClosed.store(true);
		// (49c) Safety: the loading-screen thread's D3D11 work ends with the loading screen (normally already closed by ArrivalPrepare).
		if (loadThreadGate.load())
			CloseLoadingThreadGate();
	}
}

void RayTracing::NoteLoadingHideMessage(bool a_force)
{
	// (49c) Probe (log only): when the LoadingMenu is told to hide, on which thread (save loads have no teleport end to prepare at).
	std::scoped_lock lock(eventsMutex);
	if (hideMessageQpc != 0)
		return;
	hideMessageQpc = Qpc();
	hideMessageThread = static_cast<std::uint32_t>(GetCurrentThreadId());
	hideMessageForce = a_force;
}

void RayTracing::NotePostLoadGame(bool a_succeeded)
{
	// (49c) Probe: SKSE's post-load-game message.
	{
		std::scoped_lock lock(eventsMutex);
		postLoadGameQpc = Qpc();
		postLoadGameThread = static_cast<std::uint32_t>(GetCurrentThreadId());
		if (a_succeeded && loadingOpen.load())
			events.postLoadGame = postLoadGameQpc;  // (54k) the player stands at the saved place (Arrived)
	}
	// (54g) A save load's last main-thread moment behind its loading screen: the top-up, if no cell event ran it.
	MainThreadTopUp(TopUpFrom::kPostLoadGame);
	// (54k) A save load has no teleport end, and its cells finish on job threads: everything is prepared here (ArrivalGate.h: why this moment
	// is the right one). The game hides the loading screen on this thread after this returns.
	ArrivalPrepare(RayTracingArrival::From::kSaveLoad, a_succeeded);
}

void RayTracing::OnFader(bool a_open)
{
	(a_open ? faderOpenQpc : faderCloseQpc).store(Qpc());
	faderOpen.store(a_open);
}

void RayTracing::OnCellFullyLoaded(const RE::TESObjectCELL* a_cell)
{
	{
		std::scoped_lock lock(eventsMutex);
		const std::int64_t now = Qpc();
		if (events.pending && events.loadingOpen != 0) {
			++events.cells;
			if (events.firstCell == 0)
				events.firstCell = now;
			events.lastCell = now;
		}
		if (cellEvents.size() < kMaxQueuedCellEvents)
			cellEvents.emplace_back(a_cell, now);
		// (49c) Probe: which threads deliver the cell events (per transition).
		if (events.pending && events.loadingOpen != 0) {
			const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId());
			auto it = std::find_if(cellEventThreads.begin(), cellEventThreads.end(), [&](const auto& a_entry) { return a_entry.first == thread; });
			if (it == cellEventThreads.end() && cellEventThreads.size() < 16)
				cellEventThreads.emplace_back(thread, 1u);
			else if (it != cellEventThreads.end())
				++it->second;
		}
	}
	PrepareOnCellEvent();  // (46n) outside the lock (the step drains the queue)
}

namespace
{
	/// (46n) Runs a_fn under an SEH guard (a fault in the scene graph must not take the game down mid-load). No C++ objects
	/// with destructors live in this frame (C2712); C++ exceptions are caught inside a_fn.
	bool SehInvoke(void (*a_fn)(void*), void* a_ctx, unsigned long& o_code)
	{
		__try {
			a_fn(a_ctx);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			o_code = GetExceptionCode();
			return false;
		}
	}

	constexpr double kFadeFullMs = 1000.0;  // (46n) the fade-in's first second: the picture is still almost black
	constexpr double kFadeEndMs = 3000.0;   // the fade lasts about 3 s (46m log: the Fader Menu closed 2.7-3.2 s after the loading screen)
}

void RayTracing::PrepareOnCellEvent()
{
	// (46n) The engine fires TESCellFullyLoadedEvent on the thread loading the cells. When that is the world's thread (the main
	// thread in SE) and a loading screen is up, the cell is captured and built right here, within CellEventMs: the loading
	// screen itself is presented from another thread, so nothing else runs our preparation behind it.
	if (!loadingOpen.load())
		return;
	const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId());
	if (renderThreadId.load() == 0 || thread != renderThreadId.load()) {
		// Another thread: only an atomic counter and one log line (everything else here belongs to the world's thread).
		cellEventForeign.fetch_add(1, std::memory_order_relaxed);
		if (!cellEventForeignLogged.exchange(true))
			logger::warn("[RayTracing] Cells finish loading on thread {}, the world is rendered on thread {}: nothing is prepared from the cell events",
				thread, renderThreadId.load());
		return;
	}
	if (cellEventActive)
		return;
	// (54g) The loading screen's shader top-up and the backend (save loads have no teleport end): once per loading screen.
	MainThreadTopUp(TopUpFrom::kCellEvent);
	{
		std::scoped_lock lock(eventsMutex);
		if (events.loadingOpen != cellEventOpenSeen) {
			cellEventOpenSeen = events.loadingOpen;
			cellEventLog = {};
		}
	}
	if (!RtWanted() || cellEventBroken)  // (47m) loading pump and prepare on cell load: always on
		return;
	++cellEventLog.events;
	const char* skip = nullptr;
	if (status == Status::Unavailable || status == Status::Failed || status == Status::Off)
		skip = "Ray Tracing not running";
	else if (!backend.IsReady() || backend.HasFailed())
		skip = "backend not ready";
	else if (backend.TraceWaitPending() || backend.SunWaitPending() || backend.AOWaitPending())
		skip = "a D3D11 wait of the last frame still pending";  // that would need the D3D11 context the loading screen is using
	if (skip) {
		++cellEventLog.skipped;
		cellEventLog.lastSkip = skip;
		return;
	}
	{
		std::scoped_lock lock(eventsMutex);
		if (events.teleportPre != 0 && events.teleportPre > events.teleportFinish)
			++cellEventLog.midTeleport;
	}
	cellEventActive = true;
	cellEventBudgetMs = std::clamp(settings.CellEventMs, 2.0f, 50.0f);
	const std::int64_t start = Qpc();
	unsigned long code = 0;
	const bool ok = SehInvoke(&RayTracing::CellEventStepThunk, this, code);
	const double ms = static_cast<double>(Qpc() - start) * QpcMs();
	cellEventActive = false;
	++cellEventLog.steps;
	cellEventLog.cpuMs += ms;
	cellEventLog.maxMs = std::max(cellEventLog.maxMs, ms);
	if (!ok) {
		// The scene may be half-updated: Ray Tracing goes off at the next world frame (Disable binds D3D11 state: not from here).
		cellEventBroken = true;
		cellEventFault = std::format("fault 0x{:08X} while preparing a cell behind the loading screen (preparing on cell load stopped for this session)", code);
		logger::error("[RayTracing] {}", cellEventFault);
	}
}

void RayTracing::CellEventStepThunk(void* a_self)
{
	auto* self = static_cast<RayTracing*>(a_self);
	try {
		self->CellEventStep(self->cellEventBudgetMs);
	} catch (const std::exception& e) {
		self->cellEventBroken = true;
		self->cellEventFault = std::format("exception while preparing a cell behind the loading screen: {}", e.what());
		logger::error("[RayTracing] {}", self->cellEventFault);
	}
}

void RayTracing::CellEventStep(float a_budgetMs)
{
	// As the loading pump, minus everything that touches D3D11 (the loading screen owns the immediate context now) and the
	// characters (actors are not in place yet): the transition phase, the queued cell events into the scene, the capture, pool
	// headroom, the BLAS builds on our own queue. Nothing traced, nothing waited for.
	const std::int64_t start = Qpc();
	if (status != Status::Waiting) {
		status = Status::Waiting;
		statusReason = "preparing behind the loading screen";
	}
	if (backend.HasPrepared())
		backend.AbandonPrepared();
	UpdatePhase();
	DrainTransitionEvents();
	backend.SetTransition(true);
	scene.SetInteriorEnabled(InteriorWanted());
	ConfigureForLoading();
	const auto& gate = scene.GetLoadGateStats();
	const std::uint32_t capturedBefore = gate.captured;
	const std::uint32_t shapesBefore = scene.GetStats().shapes;
	const std::uint64_t buildsBefore = backend.GetStats().buildsTotal;
	{
		const auto& stats = backend.GetStats();
		overVramBudget = stats.blasBytes + stats.scratchBytes > kAccelerationBudgetBytes;
	}
	scene.Update(backend, overVramBudget ? 0.0f : a_budgetMs * 0.6f, globals::state->frameCount);
	const auto elapsed = [&]() { return static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs()); };
	if (const float left = a_budgetMs - elapsed(); left > 1.0f)
		backend.Prewarm(std::min(2.0f, left * 0.25f), false);
	backend.BuildOnly(kLoadingBuildTriangles, kLoadingMaxBuilds, std::max(a_budgetMs - elapsed(), 1.0f));
	backend.Tick();
	scene.EndFrame(backend);
	const auto& gateAfter = scene.GetLoadGateStats();
	cellEventLog.cellsCaptured += gateAfter.captured >= capturedBefore ? gateAfter.captured - capturedBefore : 0u;
	const std::uint32_t shapesAfter = scene.GetStats().shapes;
	cellEventLog.shapes += shapesAfter > shapesBefore ? shapesAfter - shapesBefore : 0u;
	const std::uint64_t buildsAfter = backend.GetStats().buildsTotal;
	cellEventLog.builds += buildsAfter > buildsBefore ? buildsAfter - buildsBefore : 0u;
}

void RayTracing::ConfigureForLoading()
{
	// (54g) The scene's per-kind configuration, as UpdateAlphaCasters sets it on a world frame (no D3D11 context call: the attribute budget, the
	// backend's material switch, the scene config, terrain and sway). On a load after world frames these are already set (no change, no re-capture); on the first load after
	// the main menu the backend was just made by the top-up and the scene still had its default config, so it would otherwise be captured here
	// and captured again on the first world frame.
	ApplyAttrBudget();  // (54g review NIT4) the attribute buffer's cap / growth before this load's builds, as on a world frame
	if (backend.IsReady()) {
		backend.SetMaterialsEnabled(MaterialsWanted());
		if (backend.MaterialsEnabled())
			backend.PrepareMaterialResources(globals::state->frameCount);
	}
	scene.Configure(SceneConfigFromSettings());
	scene.SetTerrain(ReflectionsWanted() && settings.ReflectionsTerrain);
	scene.SetTerrainLoadingPrep(settings.ReflectionsLoadingPrep);
	scene.SetSway(settings.FoliageSway && backend.WindAvailable());
	characters.SetMaterials(MaterialsWanted() && settings.ReflectionsCharacterMaterials);  // (54k) as UpdateAlphaCasters sets it
}

float RayTracing::FadeInFactor(double a_sinceCloseMs) const
{
	if (!faderOpen.load() || a_sinceCloseMs < 0.0 || a_sinceCloseMs > kBlackMaxMs)
		return 0.0f;
	if (a_sinceCloseMs <= kFadeFullMs)
		return 1.0f;
	return static_cast<float>(std::clamp(1.0 - (a_sinceCloseMs - kFadeFullMs) / (kFadeEndMs - kFadeFullMs), 0.0, 1.0));
}

void RayTracing::OnPositionPlayer(int a_stage)
{
	const bool finish = a_stage == static_cast<int>(RE::PositionPlayerEvent::EVENT_TYPE::kFinish);
	{
		std::scoped_lock lock(eventsMutex);
		const std::int64_t now = Qpc();
		if (a_stage == static_cast<int>(RE::PositionPlayerEvent::EVENT_TYPE::kPre))
			events.teleportPre = now;
		else if (finish)
			events.teleportFinish = now;
	}
	// (49c) The teleport's end: the game closes its loading screen 1 - 2 ms after this returns (49a log: finish +6191 / closed +6192 ms), so
	// work done here keeps the real loading screen up (its own thread keeps animating it).
	if (finish)
		ArrivalPrepare(RayTracingArrival::From::kTeleport, true);
}

ID3D11ComputeShader* RayTracing::AlphaMaskShader()
{
	// (49c) The 45h alpha copy shader, for the transition frames and (compiled beforehand on the main thread) the loading-screen thread.
	// (S3.3 follow-up) The variant of the copies' format, from its own slot (both are prewarmed in the top-up: a format change when the layers
	// are first made only switches the pointer).
	const bool rgba = backend.AlphaCopiesRgba();
	auto* shader = AlphaMaskVariant(rgba);
	if (alphaMaskCS.get() != shader || alphaMaskRgba != rgba) {
		alphaMaskCS = nullptr;
		if (shader)
			alphaMaskCS.copy_from(shader);
		alphaMaskRgba = rgba;
	}
	return alphaMaskCS.get();
}

ID3D11ComputeShader* RayTracing::AlphaMaskVariant(bool a_rgba)
{
	auto& slot = alphaMaskVariants[a_rgba ? 1 : 0];
	if (!slot && !alphaMaskFailed[a_rgba ? 1 : 0]) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (a_rgba)
			defines.emplace_back("ALPHA_RGBA", "");
		NoteShaderCompile(L"Data\\Shaders\\RayTracing\\AlphaMaskCS.hlsl", a_rgba ? "ALPHA_RGBA" : nullptr, "AlphaMaskCS");  // (S3.3 review SF4)
		slot.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\RayTracing\\AlphaMaskCS.hlsl", defines, "cs_5_0")));
		if (!slot)
			alphaMaskFailed[a_rgba ? 1 : 0] = true;
	}
	return slot.get();
}

void RayTracing::ArrivalPrepare(RayTracingArrival::From a_from, bool a_loadSucceeded)
{
	// (49c) "Prepare When Arriving". Main thread, inside the PositionPlayer finish event, the game's loading screen still up and presented by its
	// own thread. Everything of the destination that needs the scene graph or D3D12 is done here: the queued cell events, the full capture, an
	// uncapped object scan, the characters whose 3D is attached, the BLAS builds and compactions (waiting only for our own D3D12 fence), pool
	// growth, the full-size alpha record buffers. No D3D11 immediate-context call (the loading-screen thread owns it): the cut-out copies and the
	// grass uploads are made by that thread meanwhile (LoadingThreadWork). At most CapMs; a fault switches the path off for the session.
	// (54k) Also from SKSE's post-load-game message (save loads: first load, quickload, another save, the reload after a death).
	std::int64_t openQpc = 0;
	{
		std::scoped_lock lock(eventsMutex);
		openQpc = events.loadingOpen;
	}
	namespace Gate = RayTracingArrival;
	const bool saveLoad = a_from == Gate::From::kSaveLoad;
	arrivalLog = {};
	arrivalLog.openQpc = openQpc;
	arrivalLog.from = a_from;
	// (54g) The loading screen's shader top-up (once per loading screen; main thread only), whether or not the rest runs. It starts the backend
	// on the first load of a session, so it comes before the decision.
	MainThreadTopUp(TopUpFrom::kArrival);
	const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId());
	Gate::Inputs in;
	in.loadSucceeded = a_loadSucceeded;
	in.loadingOpen = loadingOpen.load();
	in.switchedOn = LoadOn(settings.LoadPrepareArrival);
	in.worldThread = renderThreadId.load() != 0 && thread == renderThreadId.load();
	in.wanted = RtWanted();
	in.running = !(status == Status::Unavailable || status == Status::Failed || status == Status::Off);
	in.backendReady = backend.IsReady() && !backend.HasFailed();
	in.faulted = cellEventBroken;
	in.stepRunning = cellEventActive;
	in.d3d11WaitPending = in.backendReady && (backend.TraceWaitPending() || backend.SunWaitPending() || backend.AOWaitPending());
	if (const auto verdict = Gate::Decide(in); verdict != Gate::Verdict::kRun) {
		// (A teleport without a loading screen is ordinary; a save load without one is worth a line.)
		if (verdict == Gate::Verdict::kNoLoadingScreen && !saveLoad)
			return;
		arrivalLog.skipped = Gate::Name(verdict);
		if (verdict == Gate::Verdict::kOtherThread)
			arrivalLog.skipped += std::format(" (this one is {}, the world's is {})", thread, renderThreadId.load());
		else if (verdict == Gate::Verdict::kFaulted && !cellEventFault.empty())
			arrivalLog.skipped += ": " + cellEventFault;
		if (verdict != Gate::Verdict::kSwitchedOff)
			logger::info("[RayTracing] Prepare When Arriving{}: not run ({})", saveLoad ? " (save load)" : "", arrivalLog.skipped);
		return;
	}
	backend.LogMultithreadProtection();
	// The loading-screen thread's work: the alpha copy shader must exist before (never compiled there).
	const bool threadCopies = LoadOn(settings.LoadThreadCopies);
	if (threadCopies && (scene.AlphaWanted() || settings.Characters) && backend.AlphaAvailable())
		AlphaMaskShader();
	arrivalPresents.store(0);
	arrivalActive.store(true);
	if (threadCopies) {
		std::scoped_lock lock(loadThreadMutex);
		loadThreadLog = {};
		loadThreadGate.store(true);
	}
	cellEventActive = true;  // a cell event during it does not start a step of its own
	const std::int64_t start = Qpc();
	unsigned long code = 0;
	const bool ok = SehInvoke(&RayTracing::ArrivalLoopThunk, this, code);
	scene.SetScanUncapped(false);
	cellEventActive = false;
	// The gate closes (waiting for the loading-screen thread's work in flight) before the main thread returns to the game, which renders next.
	CloseLoadingThreadGate();
	arrivalActive.store(false);
	arrivalLog.ran = true;
	arrivalLog.ms = static_cast<double>(Qpc() - start) * QpcMs();
	arrivalLog.loadingPresents = arrivalPresents.load();
	if (!ok) {
		cellEventBroken = true;
		cellEventFault = std::format("fault 0x{:08X} while preparing on arrival (preparing behind the loading screen stopped for this session)", code);
		arrivalLog.result = cellEventFault;
		logger::error("[RayTracing] {}", cellEventFault);
	}
	arrivalTraceMs = std::max(arrivalTraceMs, 0.0f) + static_cast<float>(arrivalLog.ms);  // (54k) a save load can be followed by a teleport
	const auto& a = arrivalLog;
	const auto& t = loadThreadLog;  // the gate is closed: the loading-screen thread no longer writes it
	logger::info("[RayTracing] Prepare When Arriving ({}, main thread, the game's loading screen still up): {:.0f} ms, {}; {} rounds, {} cells, {} shapes, {} BLAS built, "
				 "{} character shapes uploaded, waited {:.0f} ms for our own GPU work, up to {} cut-out copies queued; the loading screen was presented {} times "
				 "meanwhile (its own thread){}; loading-screen thread: {}",
		saveLoad ? "save load" : "teleport", a.ms, a.result, a.iterations, a.cells, a.shapes, a.builds, a.characterShapes, a.waitMs, a.alphaQueued, a.loadingPresents,
		a.loadingClosedAtMs >= 0.0 ? std::format("; the loading screen closed {:.0f} ms into it (loadingOpen flipped)", a.loadingClosedAtMs) :
		                             std::string("; the loading screen was still open at the end"),
		!threadCopies     ? std::string("off") :
		t.presents == 0   ? std::string("did not present while it ran (nothing copied there)") :
		                    std::format("{} presents with work, {} cut-out copies ({:.1f} ms), {} grass uploads ({:.1f} ms), longest present work {:.1f} ms", t.presents,
								t.alphaCopies, t.alphaMs, t.grassApplies, t.grassMs, t.maxMs));
}

void RayTracing::ArrivalLoopThunk(void* a_self)
{
	auto* self = static_cast<RayTracing*>(a_self);
	try {
		self->ArrivalLoop();
	} catch (const std::exception& e) {
		self->cellEventBroken = true;
		self->cellEventFault = std::format("exception while preparing on arrival: {}", e.what());
		self->arrivalLog.result = self->cellEventFault;
		logger::error("[RayTracing] {}", self->cellEventFault);
	}
}

void RayTracing::ArrivalLoop()
{
	const std::int64_t start = Qpc();
	const auto elapsedMs = [&]() { return static_cast<double>(Qpc() - start) * QpcMs(); };
	if (status != Status::Waiting) {
		status = Status::Waiting;
		statusReason = "preparing behind the loading screen";
	}
	if (backend.HasPrepared())
		backend.AbandonPrepared();
	// (54k) The per-kind configuration first, as on a world frame. On the first load of a session no world frame has set it yet: a scene or a
	// character captured with the defaults would be dropped and captured again on the first visible frame.
	ConfigureForLoading();
	UpdateCharacters();
	const double capMs = RayTracingArrival::CapMs(arrivalLog.from);
	const std::uint32_t cellsBefore = scene.GetStats().cellsTracked;
	const std::uint32_t shapesBefore = scene.GetStats().shapes;
	const std::uint64_t buildsBefore = backend.GetStats().buildsTotal;
	const std::uint64_t uploadsBefore = backend.SkinUploadsTotal();
	scene.SetScanUncapped(true);
	std::string waiting;
	std::uint64_t lastSignature = 0;
	std::int64_t lastProgressQpc = start;
	bool alphaReserved = false;
	for (;;) {
		++arrivalLog.iterations;
		UpdatePhase();
		DrainTransitionEvents();
		backend.SetTransition(true);
		scene.SetInteriorEnabled(InteriorWanted());
		{
			const auto& stats = backend.GetStats();
			overVramBudget = stats.blasBytes + stats.scratchBytes > kAccelerationBudgetBytes;
		}
		scene.Update(backend, overVramBudget ? 0.0f : kArrivalCaptureMs, globals::state->frameCount);
		// Characters whose 3D is attached now (the teleport is over; the main thread, which attaches 3D, is ours). The rest come later.
		if (settings.Characters && backend.SkinAvailable()) {
			float world[4];
			if (scene.GetLoadedRect(world, true)) {
				RE::NiPoint3 eye{};
				auto* player = RE::PlayerCharacter::GetSingleton();
				if (player)
					eye = player->GetPosition();
				characters.SetRelevance(nullptr);
				characters.Update(backend, world, 10.0, 64u, player ? &eye : nullptr);
			}
		}
		// 49b E (Reserve Shaders and Memory Up Front): the alpha record buffers at full size (D3D12 upload heaps), once.
		if (!alphaReserved && ReserveOn()) {
			backend.PreallocateAlphaInfoBuffers();
			alphaReserved = true;
			// 49b D: the slot 4 - 5 textures (device calls only, no immediate context), kept for the session once made.
			if (settings.PointLights && !pointWideDenoiseFailed && pointVis[0].texture && !pointWide[0].texture) {
				D3D11_TEXTURE2D_DESC d{};
				pointVis[0].texture->GetDesc(&d);
				if (EnsurePointWide(d.Width, d.Height))
					logger::info("[RayTracing] Reserve Up Front: slot 4 - 5 textures made behind the loading screen ({}x{})", d.Width, d.Height);
			}
		}
		// The alpha copy layers may have been made just now (their format picks the shader variant): the loading-screen thread's shader is
		// (re)compiled here, under its lock (it skips a present meanwhile).
		if (loadThreadGate.load() && backend.AlphaAvailable() && backend.PendingAlphaCopies() > 0 && (!alphaMaskCS || alphaMaskRgba != backend.AlphaCopiesRgba())) {
			std::scoped_lock lock(loadThreadMutex);
			AlphaMaskShader();
		}
		backend.Prewarm(2.0f, settings.Characters);
		const bool submitted = backend.BuildOnly(kLoadingBuildTriangles, kLoadingMaxBuilds, kArrivalBuildMs);
		backend.Tick();
		scene.EndFrame(backend);
		characters.EndFrame(backend);
		arrivalLog.alphaQueued = std::max(arrivalLog.alphaQueued, backend.PendingAlphaCopies());
		const double elapsed = elapsedMs();
		if (!loadingOpen.load() && arrivalLog.loadingClosedAtMs < 0.0)
			arrivalLog.loadingClosedAtMs = elapsed;
		if (ArrivalDone(elapsed, waiting)) {
			arrivalLog.result = "done";
			break;
		}
		if (elapsed >= capMs) {
			arrivalLog.result = std::format("time limit {:.0f} ms reached (waiting for: {})", capMs, waiting);
			break;
		}
		// No progress and nothing in flight for a while: done as far as it goes (the rest follows after the loading screen).
		const auto& sc = scene.GetStats();
		const std::uint64_t signature = (static_cast<std::uint64_t>(sc.shapes) * 0x9E3779B97F4A7C15ull) ^ (backend.GetStats().buildsTotal << 20) ^
		                                (static_cast<std::uint64_t>(backend.PendingAlphaCopies()) << 40) ^ (backend.SkinUploadsTotal() << 8) ^
		                                (static_cast<std::uint64_t>(sc.cellsTracked) << 50) ^ scene.ScansSinceChange() ^ (static_cast<std::uint64_t>(backend.CompactionsDue()) << 30);
		const std::int64_t now = Qpc();
		if (signature != lastSignature) {
			lastSignature = signature;
			lastProgressQpc = now;
		} else if (static_cast<double>(now - lastProgressQpc) * QpcMs() >= kArrivalNoProgressMs && (sc.cellsUntracked == 0 || elapsed > 1500.0)) {
			// (Cells waiting for the gate's frames -- the loading screen's own frames advance the count -- are not "no progress" in the first 1.5 s.)
			arrivalLog.result = std::format("no progress for {:.0f} ms (waiting for: {})", kArrivalNoProgressMs, waiting);
			break;
		}
		// Our own GPU work in flight (builds, compactions): wait for it, briefly. Otherwise the cells settle over the loading screen's frames.
		if (backend.QueuedBuilds() > 0 || backend.CompactionsDue() > 0 || backend.PendingSkinUploads() > 0 || submitted) {
			const std::int64_t waitStart = Qpc();
			backend.WaitSubmitted(kArrivalWaitMs);
			arrivalLog.waitMs += static_cast<double>(Qpc() - waitStart) * QpcMs();
		} else {
			Sleep(2);
		}
	}
	scene.SetScanUncapped(false);
	const auto& sc = scene.GetStats();
	arrivalLog.cells = sc.cellsTracked > cellsBefore ? sc.cellsTracked - cellsBefore : sc.cellsTracked;
	arrivalLog.shapes = sc.shapes > shapesBefore ? sc.shapes - shapesBefore : 0u;
	arrivalLog.builds = static_cast<std::uint32_t>(backend.GetStats().buildsTotal - buildsBefore);
	arrivalLog.characterShapes = static_cast<std::uint32_t>(backend.SkinUploadsTotal() - uploadsBefore);
}

bool RayTracing::ArrivalDone(double a_elapsedMs, std::string& o_waiting)
{
	// (49c) The destination as complete as it can be behind the loading screen.
	if (scene.FlushPending()) {
		o_waiting = "the place left still being released";
		return false;
	}
	if (Util::IsInterior() && !InteriorWanted())
		return true;
	const auto& sc = scene.GetStats();
	const bool sceneMatches = !(Util::IsInterior() && InteriorWanted() && RE::TES::GetSingleton() && RE::TES::GetSingleton()->interiorCell) || sc.interior;
	std::string w;
	const auto add = [&](std::string a_item) { w += (w.empty() ? "" : ", ") + a_item; };
	if (!sceneMatches)
		add("the interior not in the scene yet");
	if (sc.cellsTracked == 0)
		add("no cell captured yet");
	if (sc.cellsGathering > 0)
		add(std::format("{} cells capturing", sc.cellsGathering));
	if (sc.cellsUntracked > 0)
		add(std::format("{} cells not in place yet", sc.cellsUntracked));
	if (sc.cellsNotAttached > 0 && a_elapsedMs < 1500.0)
		add(std::format("{} grid cells not attached", sc.cellsNotAttached));
	if (!scene.ScanPassComplete())
		add("object scan not through every cell");
	if (backend.QueuedBuilds() > 0)
		add(std::format("{} BLAS queued", backend.QueuedBuilds()));
	if (backend.CompactionsDue() > 0)
		add(std::format("{} compactions", backend.CompactionsDue()));
	if (backend.PendingSkinUploads() > 0)
		add(std::format("{} character shapes", backend.PendingSkinUploads()));
	// The loading-screen thread's copies, while it is presenting (none for 300 ms: it is not, they are made after the loading screen).
	if (loadThreadGate.load() && backend.PendingAlphaCopies() > 0 && (arrivalPresents.load() > 0 || a_elapsedMs < 300.0))
		add(std::format("{} cut-out copies (loading-screen thread)", backend.PendingAlphaCopies()));
	if (loadThreadGate.load() && globals::features::grassOptimizations.loaded && globals::features::grassOptimizations.bucketStore.PendingCount() > 0 &&
		(arrivalPresents.load() > 0 || a_elapsedMs < 300.0))
		add("grass uploads (loading-screen thread)");
	o_waiting = w;
	return w.empty();
}

void RayTracing::LoadingThreadWork()
{
	// (49c) "Use the Loading Screen's Thread for GPU Copies". Called from the Present hook of the thread presenting the loading screen, between its
	// frames, only while ArrivalPrepare holds the main thread (the gate). That thread owns the D3D11 immediate context during loading; the main
	// thread makes no immediate-context call in ArrivalPrepare, and the gate closes -- waiting for this function under loadThreadMutex -- before the
	// main thread returns to the game. Community Shaders does not change ID3D11Multithread protection (logged); this gate is the serialisation.
	// The alpha table is shared with the main thread's capture: Backend's alpha lock guards it.
	if (!loadThreadGate.load(std::memory_order_acquire))
		return;
	std::unique_lock lock(loadThreadMutex, std::try_to_lock);
	if (!lock.owns_lock() || !loadThreadGate.load())
		return;
	const std::int64_t start = Qpc();
	const auto elapsedMs = [&]() { return static_cast<double>(Qpc() - start) * QpcMs(); };
	bool worked = false;
	if (backend.IsReady() && !backend.HasFailed() && backend.AlphaAvailable() && alphaMaskCS && alphaMaskRgba == backend.AlphaCopiesRgba()) {
		const std::uint32_t before = backend.PendingAlphaCopies();
		if (before > 0) {
			backend.RecordAlphaCopies(alphaMaskCS.get(), kLoadThreadCopiesMax);
			const std::uint32_t after = backend.PendingAlphaCopies();
			const std::uint32_t made = before > after ? before - after : 0u;
			loadThreadLog.alphaCopies += made;
			loadThreadCopiesTrace.fetch_add(made, std::memory_order_relaxed);
			loadThreadLog.alphaMs += elapsedMs();
			worked = true;
		}
	}
	if (elapsedMs() < kLoadThreadBudgetMs && globals::features::grassOptimizations.loaded) {
		const std::int64_t grassStart = Qpc();
		const float ms = globals::features::grassOptimizations.ApplyFromLoadingThread();
		if (ms >= 0.0f) {
			++loadThreadLog.grassApplies;
			loadThreadLog.grassMs += static_cast<double>(Qpc() - grassStart) * QpcMs();
			worked = true;
		}
	}
	if (worked) {
		++loadThreadLog.presents;
		loadThreadLog.maxMs = std::max(loadThreadLog.maxMs, elapsedMs());
	}
}

void RayTracing::CloseLoadingThreadGate()
{
	// (49c) No new loading-screen-thread work from now; wait for the one in flight (it holds loadThreadMutex for its whole run).
	loadThreadGate.store(false, std::memory_order_release);
	std::scoped_lock lock(loadThreadMutex);
}

void RayTracing::OnFastTravelEnd()
{
	std::scoped_lock lock(eventsMutex);
	events.fastTravelEnd = Qpc();
}

void RayTracing::OnLoadGame()
{
	std::scoped_lock lock(eventsMutex);
	events.loadGame = Qpc();
}

bool RayTracing::Arrived() const
{
	std::scoped_lock lock(eventsMutex);
	return RayTracingArrival::Arrived(events);
}

void RayTracing::RegisterEventSinks()
{
	if (!eventSinksRegistered) {
		if (auto* holder = RE::ScriptEventSourceHolder::GetSingleton()) {
			holder->AddEventSink<RE::TESCellFullyLoadedEvent>(&g_transitionSink);
			holder->AddEventSink<RE::TESFastTravelEndEvent>(&g_transitionSink);
			holder->AddEventSink<RE::TESLoadGameEvent>(&g_transitionSink);
			holder->AddEventSink<RE::TESEquipEvent>(&g_equipSink);  // (46m)
			eventSinksRegistered = true;
		}
	}
	if (!playerSinkRegistered) {
		if (auto* player = RE::PlayerCharacter::GetSingleton()) {
			player->AsPositionPlayerEventSource()->AddEventSink(&g_transitionSink);
			playerSinkRegistered = true;
		}
	}
}

void RayTracing::DrainTransitionEvents()
{
	// (46k) Render thread. Only cells that finished loading after this transition's loading screen opened count.
	std::vector<std::pair<const RE::TESObjectCELL*, std::int64_t>> queued;
	std::int64_t openQpc = 0;
	{
		std::scoped_lock lock(eventsMutex);
		queued.swap(cellEvents);
		openQpc = events.loadingOpen;
	}
	if (!inTransition)
		return;
	for (const auto& [cell, qpc] : queued)
		if (RayTracingArrival::CellOfThisLoad(qpc, openQpc))
			scene.NoteFullyLoaded(cell);
}

std::string RayTracing::DescribeTransitionEvents(const TransitionEvents& a_events) const
{
	// Ms after the loading screen opened ("-" = not seen).
	const std::int64_t base = a_events.loadingOpen;
	auto at = [&](std::int64_t a_qpc) -> std::string {
		if (a_qpc == 0 || base == 0)
			return "-";
		return std::format("{:+.0f}", static_cast<double>(a_qpc - base) * QpcMs());
	};
	const std::int64_t faderOpened = faderOpenQpc.load(), faderClosed = faderCloseQpc.load();
	std::string line = std::format("ms after the loading screen opened: teleport start {} / finish {}; fast travel end {}; game loaded {}; "
								   "cells fully loaded {} (first {}, last {}); loading screen closed {}",
		at(a_events.teleportPre), at(a_events.teleportFinish), at(a_events.fastTravelEnd), at(a_events.loadGame), a_events.cells, at(a_events.firstCell),
		at(a_events.lastCell), at(a_events.loadingClose));
	// The Fader Menu's last open / close around this loading screen (it may open before the loading screen, for a door).
	const bool faderRecent = faderOpened != 0 && base != 0 && static_cast<double>(base - faderOpened) * QpcMs() < 10000.0;
	line += std::format("; fader opened {}, closed {}", faderRecent ? at(faderOpened) : std::string("-"),
		faderClosed > faderOpened && faderRecent ? at(faderClosed) : std::string("-"));
	if (a_events.loadingClose != 0 && faderRecent && faderClosed > a_events.loadingClose)
		line += std::format(" (the fade-in ended {:.0f} ms after the loading screen closed)", static_cast<double>(faderClosed - a_events.loadingClose) * QpcMs());
	return line;
}

void RayTracing::MaybeLogTransitionEvents()
{
	// (46k) Once the transition is over (the Fader Menu closed after the loading screen, or 6 s after it closed): one line,
	// also with Ray Tracing off (the control run for the loading screen's length).
	std::string line;
	{
		std::scoped_lock lock(eventsMutex);
		if (!events.pending || events.loadingClose == 0)
			return;
		const std::int64_t now = Qpc();
		const bool faded = faderCloseQpc.load() > events.loadingClose && !faderOpen.load();
		if (!faded && static_cast<double>(now - events.loadingClose) * QpcMs() < kEventsLogAfterCloseMs)
			return;
		events.pending = false;
		line = DescribeTransitionEvents(events);
		// (49c) Probes (log only): cell-event threads, the LoadingMenu hide message, SKSE's post-load-game message, the engine's grass hand-over.
		const auto rel = [&](std::int64_t a_qpc) { return a_qpc ? std::format("{:+.0f}", static_cast<double>(a_qpc - events.loadingOpen) * QpcMs()) : std::string("-"); };
		std::string threads;
		for (const auto& [thread, count] : cellEventThreads)
			threads += std::format("{}{} on thread {}", threads.empty() ? "" : ", ", count, thread);
		line += std::format("; cell events {}; LoadingMenu hide message {}{} (thread {}); SKSE post-load-game {} (thread {}); main thread {}",
			threads.empty() ? std::string("none") : threads, rel(hideMessageQpc), hideMessageForce ? " (forced)" : "", hideMessageThread, rel(postLoadGameQpc),
			postLoadGameThread, renderThreadId.load());
		if (globals::features::grassOptimizations.loaded)
			line += "; " + globals::features::grassOptimizations.DescribeStaging(events.loadingOpen, events.loadingClose);
	}
	lastEventsSummary = line;
	logger::info("[RayTracing] Transition events (Ray Tracing {}): {}", settings.Enabled ? "on" : "off", line);
}

void RayTracing::UpdatePhase()
{
	// (45k) Render thread, once per frame. (46g) Loading (menu open: capture / build the destination, nothing traced)
	// -> Black (closed, the Fader Menu still open: nothing visible, large budgets) -> WarmUp (visible, not ready yet)
	// -> the hand-off: every ready cell / object switches from the shadow map to RT at once, one global fade (in the
	// black screen when the scene is ready by then) -> Play. Items not ready at the hand-off wait for one late batch.
	const bool open = loadingOpen.load();
	const bool closed = loadingClosed.exchange(false);
	const auto& sc = scene.GetStats();
	const auto& stats = backend.GetStats();
	const std::int64_t now = Qpc();
	auto beginTransition = [&]() {
		handedOff = false;
		lateHold = false;
		inTransition = true;
		fade = 0.0f;
		pointSelector.ForgetHistory();  // (46s) per-light positions / groups of the place left behind
		pointR6.Clear();  // (R6)
		RayTracingSelectorMirror::ForgetHistory();  // (S3.1a C7) TEMPORARY
		++pairEpoch;                    // (53s) and the wall tests' scene
		ClearCoverage();                // (47w) the adaptive skip states belong to it too
		scene.SetHold(true);
		for (auto& entry : transitionLog)
			entry = {};
		transitionLogSlot = -1;
		handOffSummary.clear();
		// (46k)
		scene.ClearLoadGate();
	};
	if (open && phase != Phase::Loading) {
		if (transitionLogSlot >= 0)
			TransitionLogFlush();  // a transition interrupted by the next one
		phase = Phase::Loading;
		loadShapesAtOpen = sc.shapes;
		loadBuildsAtOpen = static_cast<std::uint32_t>(stats.buildsTotal);
		beginTransition();
		scene.SetTransition(true);  // the cells attached now (the place being left) are not captured again
	}
	if (!open && (closed || phase == Phase::Loading)) {
		if (!inTransition)
			beginTransition();
		phase = faderOpen.load() ? Phase::Black : Phase::WarmUp;
		scene.SetTransition(false);
		warmUpStart = now;
		loadShapesAtClose = sc.shapes;
		loadBuildsAtClose = static_cast<std::uint32_t>(stats.buildsTotal);
		fade = 0.0f;
	}
	const double sinceClose = static_cast<double>(now - warmUpStart) * QpcMs();
	// (46k) The Fader Menu stays open through the whole fade-in and cannot tell when the fade starts: only the first
	// BlackWindowMs after the loading screen closed count as black (large budgets).
	const double blackLimit = std::clamp(static_cast<double>(settings.BlackWindowMs), 0.0, kBlackMaxMs);
	if (phase == Phase::Black && (!faderOpen.load() || sinceClose > blackLimit))
		phase = Phase::WarmUp;
	blackScreen = inTransition && !open && phase != Phase::Loading && faderOpen.load() && sinceClose <= blackLimit;
	scene.SetLoadGate(true, Arrived());  // (46k) the loading pump: always on (47m)

	if ((phase == Phase::Black || phase == Phase::WarmUp) && !handedOff) {
		// (46k) Only once the destination itself is captured and built (46h handed off the place left: its stats were
		// still the old ones on the first frame after the loading screen), or at the time-out.
		const bool ready = DestinationReady(sinceClose);
		if (ready || sinceClose > kWarmUpTimeoutMs) {
			const bool inBlack = phase == Phase::Black;
			HandOffNow(ready ? (inBlack ? "in the black screen" : "visible") : (inBlack ? "in the black screen, timed out" : "visible, timed out"));
			phase = Phase::Play;
			lastTimeToReadyMs = static_cast<float>(sinceClose);
			lastLoadingSummary = std::format("behind the loading screen {} shapes captured, {} BLAS built; after it {} shapes, {} BLAS; {}",
				loadShapesAtClose > loadShapesAtOpen ? loadShapesAtClose - loadShapesAtOpen : 0u,
				loadBuildsAtClose > loadBuildsAtOpen ? loadBuildsAtClose - loadBuildsAtOpen : 0u, sc.shapes > loadShapesAtClose ? sc.shapes - loadShapesAtClose : 0u,
				static_cast<std::uint32_t>(stats.buildsTotal) > loadBuildsAtClose ? static_cast<std::uint32_t>(stats.buildsTotal) - loadBuildsAtClose : 0u,
				handOffSummary);
			logger::info("[RayTracing] Loading screen: {}", lastLoadingSummary);
		}
	}
	// (46g) The late batch: everything that became ready since the hand-off, switched at once (never one by one),
	// when the queue has drained or kLateHoldMs after the hand-off. From then on cells hand off as they complete.
	if (handedOff && lateHold) {
		const bool drained = sc.cellsGathering == 0 && backend.QueuedBuilds() == 0;
		const auto held = scene.HeldCounts(backend);
		if (drained || now >= lateHoldUntil || (held.shown == 0 && held.pending == 0)) {
			const auto counts = scene.HandOff(backend);
			lateHold = false;
			scene.SetHold(false);
			inTransition = false;
			logger::info("[RayTracing] Late batch {:.0f} ms after the hand-off: {} items switched to RT at once, {} still not ready (they follow as they complete)",
				static_cast<double>(now - handOffQpc) * QpcMs(), counts.shown, counts.pending);
			handOffSummary += std::format("; late batch +{:.0f} ms: {} items, {} left", static_cast<double>(now - handOffQpc) * QpcMs(), counts.shown, counts.pending);
		}
	}
	fade = handedOff ? static_cast<float>(std::clamp(static_cast<double>(now - handOffQpc) * QpcMs() / kFadeInMs, 0.0, 1.0)) : 0.0f;
}

bool RayTracing::DestinationReady(double a_sinceCloseMs) const
{
	if (!backend.IsReady() || scene.FlushPending())
		return false;  // the scene's numbers are still the place left
	if (Util::IsInterior() && !InteriorWanted())
		return true;  // indoors with nothing of Ray Tracing wanted there: nothing to prepare
	const auto& sc = scene.GetStats();
	// (46d) Indoors the scene must be the interior's: behind a door's loading screen the old exterior is still
	// captured (the interior cell is only known once it closes).
	const bool sceneMatches = !(Util::IsInterior() && InteriorWanted() && RE::TES::GetSingleton() && RE::TES::GetSingleton()->interiorCell) || sc.interior;
	if (!sceneMatches || sc.cellsTracked == 0 || sc.cellsGathering > 0 || sc.cellsUntracked > 0)
		return false;
	// Grid cells still attaching (the engine names no state for that: a grid cell that never attaches -- the edge of a
	// small worldspace -- would hold the hand-off for ever, so they count only for the first 1.5 s after the loading screen).
	if (sc.cellsNotAttached > 0 && a_sinceCloseMs < 1500.0)
		return false;
	if (backend.QueuedBuilds() > 0 || backend.PendingSkinUploads() > 0) {
		readyWaiting = std::format("{} BLAS queued, {} character shapes waiting", backend.QueuedBuilds(), backend.PendingSkinUploads());
		return false;
	}
	// (48e) RT reflections: the destination's terrain BLASes too (made behind the loading screen; their builds are in QueuedBuilds).
	if (settings.ReflectionsLoadingPrep && scene.TerrainPending() > 0)
		return false;
	// (46k) The player stands in what was captured (not in the place left, nor beside it).
	auto* player = RE::PlayerCharacter::GetSingleton();
	if (!player)
		return false;
	const auto position = player->GetPosition();
	if (!(std::isfinite(position.x) && std::isfinite(position.y) && scene.Covers(position.x, position.y)))
		return false;
	if (!settings.LoadFinish)
		return true;  // 48o / 49a
	// (49c) The destination complete, not only its cells: every complete cell scanned for objects (trees, doors, items), no cut-out copy left,
	// every held item ready (BLAS built, texture copied). 49a handed off with 243 - 288 items still pending that then built in the visible
	// frames. A no-progress rule keeps an item that never becomes ready from holding the hand-off: nothing changed for kReadyNoProgressMs.
	const std::uint32_t alphaPending = backend.PendingAlphaCopies();
	const auto held = scene.HeldCounts(backend);
	const bool scanned = scene.ScanPassComplete();
	if (scanned && alphaPending == 0 && held.pending == 0) {
		readyStalled = false;
		return true;
	}
	readyWaiting = std::format("{}{} cut-out copies, {} items not ready", scanned ? "" : "object scan not through every cell, ", alphaPending, held.pending);
	const std::uint64_t signature = (static_cast<std::uint64_t>(sc.shapes) * 0x9E3779B97F4A7C15ull) ^ (backend.GetStats().buildsTotal << 20) ^
	                                (static_cast<std::uint64_t>(alphaPending) << 40) ^ (static_cast<std::uint64_t>(held.pending) << 8) ^ scene.ScansSinceChange();
	const std::int64_t now = Qpc();
	if (signature != readySignature || readySignatureQpc == 0) {
		readySignature = signature;
		readySignatureQpc = now;
		return false;
	}
	if (static_cast<double>(now - readySignatureQpc) * QpcMs() < kReadyNoProgressMs)
		return false;
	readyStalled = true;  // logged with the hand-off
	return true;
}

void RayTracing::HandOffNow(const char* a_when)
{
	const auto& sc = scene.GetStats();
	const std::int64_t now = Qpc();
	const auto counts = scene.HandOff(backend);
	handedOff = true;
	++pairEpoch;  // (53s) the wall tests' scene changed
	handOffQpc = now;
	handOffThisFrame = true;
	lateHold = true;
	lateHoldUntil = now + static_cast<std::int64_t>(kLateHoldMs / std::max(QpcMs(), 1e-9));
	handOffPendingTrace = static_cast<std::int32_t>(counts.pending);
	handOffSummary = std::format("hand-off {:.0f} ms after the loading screen closed ({}): {} items switched to RT at once, {} pending ({} BLAS queued, "
								 "{} cells capturing, {} character shapes waiting, {} cut-out copies){}",
		static_cast<double>(now - warmUpStart) * QpcMs(), a_when, counts.shown, counts.pending, backend.QueuedBuilds(), sc.cellsGathering,
		backend.PendingSkinUploads(), backend.PendingAlphaCopies(),
		!settings.LoadFinish ? std::string() :
		readyStalled         ? std::format("; no progress for {:.0f} ms while waiting for: {} (handed off anyway)", kReadyNoProgressMs, readyWaiting) :
		counts.pending > 0   ? std::format("; last wait: {}", readyWaiting) :
		                       std::string());
	readyStalled = false;
	readySignatureQpc = 0;
	logger::info("[RayTracing] {}", handOffSummary);
	// (49c) The fallback: whatever is still pending now is built in visible frames at the play budgets. Say why it was not done behind the
	// loading screen.
	if (settings.LoadFinish && (counts.pending > 0 || std::strstr(a_when, "visible"))) {
		std::string why;
		std::int64_t openQpc = 0;
		{
			std::scoped_lock lock(eventsMutex);
			openQpc = events.loadingOpen;
		}
		if (arrivalLog.openQpc != openQpc)
			why = "neither a teleport's end nor SKSE's post-load-game message on the main thread behind this loading screen: nothing could be prepared behind it";
		else if (!arrivalLog.ran)
			why = std::format("preparation behind the loading screen did not run ({})", arrivalLog.skipped);
		else
			why = std::format("preparation behind the loading screen ended: {}", arrivalLog.result);
		logger::info("[RayTracing] Loading-screen fallback: {} items left for visible frames (hand-off {}); {}", counts.pending, a_when, why);
	}
}

void RayTracing::TransitionFrame()
{
	// (46g) Behind the loading screen, in the black screen after it, or visible but not handed off yet: the destination
	// is captured and built (large budgets while nothing is visible), its characters prepared and uploaded, the pools /
	// scratch / TLAS / per-context buffers grown ahead. Nothing is traced (the shadow map has every caster); the render
	// thread never waits on the GPU.
	const std::int64_t start = Qpc();
	lastFadeFactor = 0.0f;  // (46n) set below on fade-in frames
	backend.WaitForTrace();
	backend.WaitForAO();  // (46f)
	backend.WaitForReflections();  // (48d)
	const bool loading = phase == Phase::Loading;
	const bool visible = phase == Phase::WarmUp && !blackScreen;
	// (46k) Budgets. The loading pump (behind the loading screen): its own CPU per frame (LoadingPumpMs), split between the
	// capture, the characters, the pools and the builds. Visible frames: what playing uses (never bulk work on a visible
	// frame). (47m) The pump is always on (46i's moderate budgets without it are gone).
	const float pumpMs = std::clamp(settings.LoadingPumpMs, 2.0f, 32.0f);
	float capture = kBlackCaptureBudgetMs, charactersMs = kBlackCaptureBudgetMs, prewarmMs = 4.0f, buildMs = kBlackBuildCpuMs;
	std::uint32_t charactersMax = 64u, buildTriangles = kLoadingBuildTriangles, buildCount = kLoadingMaxBuilds;
	if (loading) {
		capture = pumpMs * 0.4f;
		charactersMs = pumpMs * 0.15f;
		prewarmMs = std::min(2.0f, pumpMs * 0.15f);
		buildMs = kLoadingBuildCpuMs;  // what is left of the pump's budget (below)
	} else if (visible) {
		capture = kCaptureBudgetMs;
		charactersMs = 1.0f;
		charactersMax = 6u;
		prewarmMs = 0.0f;
		buildMs = 2.0f;
		buildTriangles = kBuildBudget;
		buildCount = 64u;
		// (46n) The fade-in (the Fader Menu still open): the picture is almost black for its first second and dim until about 3 s.
		// The budgets start at the black screen's and shrink to the visible ones over that time.
		const float f = FadeInFactor(static_cast<double>(start - warmUpStart) * QpcMs());
		if (f > 0.0f) {
			const auto mix = [f](float a_visible, float a_black) { return a_visible + (a_black - a_visible) * f; };
			capture = mix(capture, kBlackCaptureBudgetMs);
			charactersMs = mix(charactersMs, kBlackCaptureBudgetMs);
			charactersMax = static_cast<std::uint32_t>(std::lround(mix(static_cast<float>(charactersMax), 64.0f)));
			prewarmMs = mix(prewarmMs, 4.0f);
			buildMs = mix(buildMs, kBlackBuildCpuMs);
			buildTriangles = static_cast<std::uint32_t>(mix(static_cast<float>(buildTriangles), static_cast<float>(kLoadingBuildTriangles)));
			buildCount = static_cast<std::uint32_t>(std::lround(mix(static_cast<float>(buildCount), static_cast<float>(kLoadingMaxBuilds))));
		}
		lastFadeFactor = f;
	}
	// (49c) Cut-out texture copies of the destination before the hand-off (49a / 49b made them only once playing: no cut-out could be ready at the
	// hand-off). Never behind the loading screen from here (the loading-screen thread does those itself, LoadingThreadWork); many while the screen
	// is black, the play rate on visible frames (shapes captured after the loading screen: the fallback).
	if (!loading && !inLoadingPump && settings.LoadFinish && (scene.AlphaWanted() || settings.Characters) && backend.AlphaAvailable() &&
		backend.PendingAlphaCopies() > 0) {
		if (auto* shader = AlphaMaskShader())
			backend.RecordAlphaCopies(shader, (!visible || lastFadeFactor > 0.0f) ? kBlackAlphaCopies : kAlphaCopiesPerFrame);
	}
	// (49b) Hitch fix E: the alpha record buffers at full size now, not on the first frames with many new cut-out shapes.
	if (ReserveOn())
		backend.PreallocateAlphaInfoBuffers();
	// (49b) Hitch fix D: the slot 4 - 5 textures while the picture is dark (not behind the loading screen: no D3D11 work there).
	if (!loading && (!visible || lastFadeFactor > 0.0f) && ReserveOn() && PointWideMayBeUsed() && settings.PointLights && !pointWideDenoiseFailed &&
		pointVis[0].texture && !pointWide[0].texture) {
		D3D11_TEXTURE2D_DESC d{};
		pointVis[0].texture->GetDesc(&d);
		if (EnsurePointWide(d.Width, d.Height))
			logger::info("[RayTracing] Reserve Up Front: slot 4 - 5 textures made in the dark part of the transition ({}x{})", d.Width, d.Height);
	}
	{
		const auto& stats = backend.GetStats();
		overVramBudget = stats.blasBytes + stats.scratchBytes > kAccelerationBudgetBytes;
	}
	scene.Update(backend, overVramBudget ? 0.0f : capture, globals::state->frameCount);
	const std::int64_t charactersStart = Qpc();
	if (settings.Characters && backend.SkinAvailable()) {
		float world[4];
		if (scene.GetLoadedRect(world, true)) {
			// (46k) Behind the loading screen the camera is still at the place left: actors are chosen around the player.
			RE::NiPoint3 eye{};
			auto* player = loading ? RE::PlayerCharacter::GetSingleton() : nullptr;
			if (player)
				eye = player->GetPosition();
			characters.SetRelevance(nullptr);  // (47u) nothing traced here
			characters.Update(backend, world, static_cast<double>(charactersMs), charactersMax, player ? &eye : nullptr);
		}
	}
	cpuLast.characters = static_cast<float>(static_cast<double>(Qpc() - charactersStart) * QpcMs());
	if (prewarmMs > 0.0f)
		backend.Prewarm(prewarmMs, settings.Characters);
	// (48f) Capture Materials: the texture copies of the destination. Never behind the loading screen itself (it is presented from another thread and
	// owns the immediate context); the larger budget in the black screen and the dim part of the fade-in, the play budget once it is visible.
	if (!loading)
		RunMaterialCopies(!visible || lastFadeFactor > 0.0f);
	if (loading)
		buildMs = std::max(pumpMs - static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs()), 1.0f);
	backend.BuildOnly(buildTriangles, buildCount, buildMs);
	backend.Tick();
	cpuLast.scene = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
}

void RayTracing::TransitionLogFrame(float a_rtCpuMs)
{
	// (46g) Per-phase work of a transition, logged in one line once the first 3 s after the hand-off are over.
	const std::int64_t now = Qpc();
	int slot = -1;
	const double sinceHandOff = handedOff ? static_cast<double>(now - handOffQpc) * QpcMs() : -1.0;
	if (inTransition || (handedOff && sinceHandOff < 3000.0 && transitionLogSlot >= 0)) {
		// (46k) Black = the black window only (also after a hand-off in it); everything else after the loading screen is visible.
		if (phase == Phase::Loading)
			slot = 0;
		else if (phase == Phase::Black || blackScreen)
			slot = 1;
		else if (!handedOff)
			slot = lastFadeFactor > 0.0f ? 2 : 3;  // (46n) fading in (larger budgets) / visible
		else if (sinceHandOff < 3000.0)
			slot = 4;
	}
	if (slot < 0) {
		if (transitionLogSlot >= 0)
			TransitionLogFlush();
		return;
	}
	const auto& stats = backend.GetStats();
	auto& entry = transitionLog[slot];
	if (!entry.seen) {
		entry.seen = true;
		entry.wallStartQpc = static_cast<double>(now);
		entry.buildsAtStart = stats.buildsTotal;
		entry.uploadsAtStart = backend.SkinUploadsTotal();
		entry.poolBlocksSync = stats.pools.syncBlocksTotal;
		entry.poolBlocksAsync = stats.pools.asyncBlocksTotal;
	}
	++entry.frames;
	entry.rtCpuMs += std::max(a_rtCpuMs, 0.0f);
	entry.wallEndQpc = static_cast<double>(now);
	entry.buildsAtEnd = stats.buildsTotal;
	entry.uploadsAtEnd = backend.SkinUploadsTotal();
	entry.shapesAtEnd = scene.GetStats().shapes;
	transitionLogSlot = slot;
}

void RayTracing::TransitionLogFlush()
{
	static constexpr const char* kNames[5] = { "loading screen", "black screen", "fading in before the hand-off", "visible before the hand-off",
		"visible, first 3 s after the hand-off" };
	static_assert(std::size(kNames) == std::tuple_size_v<decltype(transitionLog)>);
	const auto& stats = backend.GetStats();
	std::string line;
	for (int i = 0; i < static_cast<int>(std::size(kNames)); ++i) {
		const auto& e = transitionLog[i];
		if (!e.seen) {
			line += std::format("{}{}: none", line.empty() ? "" : "; ", kNames[i]);
			continue;
		}
		line += std::format("{}{}: {} frames, {:.0f} ms, RT CPU {:.0f} ms, {} BLAS built, {} character shapes uploaded, scene {} shapes", line.empty() ? "" : "; ",
			kNames[i], e.frames, (e.wallEndQpc - e.wallStartQpc) * QpcMs(), e.rtCpuMs, e.buildsAtEnd - e.buildsAtStart, e.uploadsAtEnd - e.uploadsAtStart,
			e.shapesAtEnd);
	}
	logger::info("[RayTracing] Transition work: {}; pools {:.0f} MB reserved ({} blocks made behind loading / black screens, {} on the pool thread); {}",
		line, static_cast<double>(stats.pools.reservedBytes) / (1024.0 * 1024.0), stats.pools.syncBlocksTotal, stats.pools.asyncBlocksTotal,
		handOffSummary.empty() ? std::string("no hand-off") : handOffSummary);
	// (46k) The loading pump and the loading-screen gate of this transition.
	const auto& gate = scene.GetLoadGateStats();
	logger::info("[RayTracing] Loading pump ({:.0f} ms per frame, black window {:.0f} ms): {} frames, RT CPU {:.0f} ms ({} frames on another thread, {} in the middle "
				 "of the teleport: skipped); {} fully-loaded cells reported, {} cells captured behind the loading screen ({} after their event, the rest once the "
				 "player had arrived), {} checks found a cell's 3D not in place yet",
		settings.LoadingPumpMs, static_cast<double>(settings.BlackWindowMs), pumpFrames, pumpCpuTotalMs, pumpForeignFrames, pumpMidTeleport, gate.noted, gate.captured,
		gate.byEvent, gate.unsettledTotal);
	// (46n) The preparation from the cell events (main thread, behind the loading screen) and the fade-in budgets.
	{
		const auto& c = cellEventLog;
		logger::info("[RayTracing] Cell-event preparation ({}, {:.0f} ms per event): {} events, {} steps run ({:.0f} ms CPU, longest {:.1f} ms, "
					 "{} in the middle of the teleport), {} events on another thread, {} skipped{}; {} cells captured, {} shapes, {} BLAS built in the steps",
			cellEventBroken ? "off after a fault" : "on", settings.CellEventMs, c.events, c.steps, c.cpuMs, c.maxMs, c.midTeleport, cellEventForeign.exchange(0, std::memory_order_relaxed), c.skipped,
			c.lastSkip.empty() ? std::string() : std::format(" (last: {})", c.lastSkip), c.cellsCaptured, c.shapes, c.builds);
		cellEventLog = {};
	}
	for (auto& entry : transitionLog)
		entry = {};
	transitionLogSlot = -1;
}

void RayTracing::UpdateBeamShares()
{
	// (46n) The window beams' sampled-cone counters (read back a few frames later) feed the warm-up report. (47m) The 46g
	// Window Beam Guard that also read them is gone (it was off by default since 46o).
	const auto& stats = backend.GetStats();
	const std::uint32_t frame = globals::state->frameCount;
	if (stats.beamSamples != beamSamplesSeen) {
		beamSamplesSeen = stats.beamSamples;
		if (beamSharePending && frame - beamShareFrom < 0x80000000u) {  // (46n) the warm-up report
			for (std::uint32_t slot = 0; slot < lastSlotBeams.size(); ++slot) {
				const auto* light = lastSlotBeams[slot];
				if (!light)
					continue;
				auto& share = beamShares[light];
				share.traced += stats.beamTraced[slot];
				share.blocked += stats.beamBlocked[slot];
			}
		}
	}
	// (46n) After the warm-up of an interior: the blocked share of every beam that was sampled, once.
	if (beamSharePending && frame - beamShareUntil < 0x80000000u) {
		beamSharePending = false;
		std::vector<std::pair<const RE::BSLight*, BeamShare>> list(beamShares.begin(), beamShares.end());
		std::sort(list.begin(), list.end(), [](const auto& a_l, const auto& a_r) { return a_l.second.traced > a_r.second.traced; });
		std::string text;
		std::uint64_t traced = 0, blocked = 0;
		for (const auto& [light, share] : list) {
			traced += share.traced;
			blocked += share.blocked;
			if (text.size() < 1200)
				text += std::format("{}{}: {:.0f} % of {}", text.empty() ? "" : ", ", static_cast<const void*>(light),
					share.traced ? 100.0 * static_cast<double>(share.blocked) / static_cast<double>(share.traced) : 0.0, share.traced);
		}
		logger::info("[RayTracing] Window beams after the warm-up (Window Beam Culling mode {}): {} beams sampled, {:.0f} % of all sampled cone pixels blocked{}{}",
			EffectiveBeamCull(), list.size(), traced ? 100.0 * static_cast<double>(blocked) / static_cast<double>(traced) : 0.0,
			text.empty() ? "" : "; per beam: ", text);
		beamShares.clear();
	}
}

bool RayTracing::ClaimScreenSpaceShadows()
{
	// (45k) Decided before Ray Tracing's own Prepass (Screen Space Shadows runs first in the list).
	sssClaimed = false;
	if (!RtWanted() || !SunOn() || status != Status::Active || !typedUavLoadR8 || Util::IsInterior() || phase == Phase::Loading || !handedOff)
		return false;
	sssClaimed = true;
	return true;
}

void RayTracing::ApplyAttrBudget()
{
	// (54g review NIT4: moved out of UpdateAlphaCasters, unchanged, so CellEventStep applies the same budget before the first load's builds.)
	backend.SetAttrCap(settings.ReflectionsAttrCap);  // (53k) Attribute Buffer: Cap at 96 MB (future growth only)
	// (53p) Attribute Buffer: Grow With Free VRAM -- the free VRAM budget, read every 60 frames (DXGI, local segment).
	static std::uint64_t vramFree = 0;
	static std::uint32_t vramFrame = 0;
	const std::uint32_t frame = globals::state->frameCount;
	if (settings.ReflectionsAttrGrow && (vramFree == 0 || frame - vramFrame >= 60u)) {
		vramFrame = frame;
		vramFree = 0;
		if (auto adapter = Menu::GetSingleton()->GetDXGIAdapter3()) {
			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			if (SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)) && info.Budget > info.CurrentUsage)
				vramFree = info.Budget - info.CurrentUsage;
		}
	}
	backend.SetAttrAdaptive(settings.ReflectionsAttrGrow, settings.ReflectionsAttrGrow ? vramFree : 0);
}

void RayTracing::UpdateAlphaCasters()
{
	// (45h, 45j) Alpha-tested shapes are traced with their cut-out when Foliage is Ray traced / Both
	// or Cut-outs is Ray traced. Turned on (again) by the user: an earlier automatic switch-off is forgotten.
	const bool wanted = settings.Foliage != static_cast<int>(RayTracingScene::FoliageMode::ShadowMap) || settings.Cutouts;
	if (wanted && !alphaRequested) {
		backend.ClearAlphaFault();
		alphaOffReason.clear();
	}
	// Any failure of its D3D12 / D3D11 resources switches it off (the rest of Ray Tracing goes on).
	auto switchOff = [&](std::string a_reason) {
		alphaOffReason = std::move(a_reason);
		settings.Foliage = static_cast<int>(RayTracingScene::FoliageMode::ShadowMap);
		settings.Cutouts = false;
		logger::warn("[RayTracing] Ray-traced foliage / cut-outs switched off: {}", alphaOffReason);
	};
	if (wanted && !backend.AlphaFault().empty())
		switchOff(backend.AlphaFault());
	else if (wanted && backend.IsReady() && !backend.AlphaAvailable())
		switchOff("the GPU driver did not accept the alpha-tested ray query shader");
	alphaRequested = settings.Foliage != static_cast<int>(RayTracingScene::FoliageMode::ShadowMap) || settings.Cutouts;
	// (48f) Capture Materials: the backend accepts materials / attributes before the scene captures with them (its config below).
	settings.ReflectionsMode = std::clamp(settings.ReflectionsMode, 0, 4);  // (53f) the 48k forced Off is gone; (53k) 3 = Water Only; (53p) 4 = Mirrors
	ApplyAttrBudget();
	if (backend.IsReady())
		backend.SetMaterialsEnabled(MaterialsWanted());
	if (backend.IsReady() && backend.MaterialsEnabled())
		backend.PrepareMaterialResources(globals::state->frameCount);  // (48g) attribute buffer + first page at enable time, render thread
	characters.SetMaterials(MaterialsWanted() && settings.ReflectionsCharacterMaterials);  // (48g) a change re-captures the characters
	scene.Configure(SceneConfigFromSettings());  // a change re-captures the scene
	const bool alphaInUse = scene.AlphaWanted() || (settings.Characters && backend.SkinAlphaAvailable());
	if (!alphaInUse && backend.IsReady() && backend.AlphaIdle())
		backend.ReleaseAlphaResources();

	// (47l) Foliage sway. Turned on (again) by the user: an earlier automatic switch-off is forgotten; a fault of its D3D12 side
	// switches it off (the leaves then stay frozen as in 47k, the rest of Ray Tracing goes on). No re-capture either way.
	if (settings.FoliageSway && !windRequested) {
		backend.ClearWindFault();
		windOffReason.clear();
	}
	if (settings.FoliageSway && !backend.WindFault().empty()) {
		windOffReason = backend.WindFault();
		settings.FoliageSway = false;
		logger::warn("[RayTracing] Sway in RT Shadows switched off: {}", windOffReason);
	}
	windRequested = settings.FoliageSway;
	scene.SetSway(settings.FoliageSway && backend.WindAvailable());
	if (!scene.SwayActive() && backend.IsReady() && backend.WindIdle())
		backend.ReleaseWindResources();

	// (48a) RT reflections step 1. Turned on (again): an earlier automatic switch-off is forgotten. Off: no terrain (the next scene
	// Update releases every terrain BLAS), no textures, no dispatch.
	if (settings.ReflectionsMode != 0 && !reflectRequested) {
		backend.ClearReflectFault();
		reflectOffReason.clear();
	}
	reflectRequested = settings.ReflectionsMode != 0;
	scene.SetTerrain(ReflectionsWanted() && settings.ReflectionsTerrain);
	scene.SetTerrainLoadingPrep(settings.ReflectionsLoadingPrep);  // (48e)
	if (!ReflectionsWanted() && backend.IsReady() && backend.ReflectBytes())
		backend.ReleaseReflectResources();
	if (!ReflectWaterWanted() && backend.IsReady() && backend.ReflectWaterReady()) {
		backend.ReleaseReflectWaterTexture();  // (53f)
		reflWaterValid = false;
	}
	// (48f) Capture Materials off (or RT Reflections Off): no surface record; the rest goes once the re-captured scene no longer uses it.
	if (backend.IsReady()) {
		if (!ShadeWanted() && shadeTexture)
			ReleaseShadeResources();  // (48g)
		if (!MaterialsWanted() && backend.ReflectSurfaceBytes())
			backend.ReleaseReflectSurfaceTextures();
		backend.MaterialHousekeeping(globals::state->frameCount);
	}
}

void RayTracing::FillWind(RayTracingRT::FrameInput& a_input)
{
	// (47n) This frame's pose of every wind BLAS, each plant with its own wind (the engine's per-node values, read after
	// BSTreeManager::Update): at Early Prep, and again before the trace frame for wind BLASes made since (once per BLAS per frame).
	(void)a_input;
	if (!scene.SwayActive() || !globals::state || !backend.IsReady())
		return;
	// (47q) Keep Leaves Moving on Long Frames: this frame's game time step (0 while the game is paused: nothing advanced).
	const bool paused = globals::game::ui && globals::game::ui->GameIsPaused();
	scene.UpdateWindPoses(backend, globals::state->frameCount, settings.FoliageKeepMoving, paused ? 0.0f : RE::GetSecondsSinceLastFrame(),
		settings.FoliageKeepMoving && settings.FoliageLearnAnyFrame, CurrentRelevance());
}

const RayTracingRelevance::Region* RayTracing::CurrentRelevance()
{
	// (47u) Skip Updates That Cannot Affect the Image: the early region, built once a frame from last frame's exact rays (an exterior sun
	// frame), widened for this frame's camera turn and movement (corner tangents x 1.35 -- about 8 degrees more on each side at the
	// user's field of view -- and 384 units), point sources grown by 384 units. Not in interiors, with the sun off, after any frame that
	// did not trace the sun (loading, menus without a world frame): then nothing is culled.
	const std::uint32_t frame = globals::state->frameCount;
	if (relevanceEarlyFrame != frame) {
		relevanceEarlyFrame = frame;
		relevanceEarlyOk = false;
		relNpcCulledThisFrame = 0;
		relFallbackThisFrame = false;
		auto* sky = globals::game::sky;
		if (SunOn() && !Util::IsInterior() && sky && sky->mode.get() == RE::Sky::Mode::kFull && phase == Phase::Play &&
			relevanceLast.valid && relevanceLast.frame + 1 == frame) {
			relevanceEarly.Build(relevanceLast, 1.35, 384.0, 384.0);
			relevanceEarlyOk = relevanceEarly.Valid() && !relevanceEarly.All();
		}
	}
	return relevanceEarlyOk ? &relevanceEarly : nullptr;
}

void RayTracing::BuildExactRelevance(const RayTracingRT::FrameInput& a_input, const float a_traceRect[4], double a_camX, double a_camY, double a_camZ)
{
	// (47u) Every ray this exterior frame traces: the sun's (from the trace rect toward the sun, kMaxRayLength), the point lights' (to a
	// point of their emitter ball; beam / aimed sources cannot be bounded: everything) and the short ones (RTAO, probes). The frustum is
	// the shaders' own (invViewProj), widened by 3 % (the start offsets grow 0.15 % of the distance) with a 64-unit margin.
	RayTracingRelevance::Inputs in;
	in.valid = true;
	in.frame = globals::state->frameCount;
	in.camera[0] = a_camX;
	in.camera[1] = a_camY;
	in.camera[2] = a_camZ;
	std::copy_n(a_input.constants.invViewProj, 16, in.invViewProj);
	in.sun = a_input.sun;
	for (int a = 0; a < 3; ++a)
		in.toSun[a] = a_input.constants.toSun[a];
	in.sunLength = static_cast<double>(kMaxRayLength) + 64.0;
	in.sunSpread = static_cast<double>(std::max(a_input.constants.toSun[3], 0.0f)) * 1.05 + 1e-3;
	in.rect[0] = a_traceRect[0] + a_camX;
	in.rect[1] = a_traceRect[1] + a_camY;
	in.rect[2] = a_traceRect[2] + a_camX;
	in.rect[3] = a_traceRect[3] + a_camY;
	const double aoLength = a_input.ao ? static_cast<double>(std::max(a_input.ao->constants.params[2], 0.0f)) : 0.0;
	in.nearReach = std::max(aoLength + 64.0, 160.0);  // RTAO's long ray; probes <= 96 units
	if (a_input.pointLights && a_input.pointLights->sources) {
		const auto* sources = static_cast<const RayTracingPointLights::GpuSource*>(a_input.pointLights->sources);
		const std::uint32_t count = std::min<std::uint32_t>(a_input.pointLights->scan, a_input.pointLights->sourceBytes / sizeof(RayTracingPointLights::GpuSource));
		const double emitter = std::max(a_input.pointLights->constants.bias[3], 0.0f);
		in.targets.reserve(count);
		for (std::uint32_t s = 0; s < count; ++s) {
			const auto& src = sources[s];
			if (src.info[0] & (RayTracingPointLights::kSourceBeam | RayTracingPointLights::kSourceAim)) {
				in.all = true;
				break;
			}
			const double radius = (src.info[0] & RayTracingPointLights::kSourceEmitter) ? std::max(static_cast<double>(src.spot[3]), emitter) : emitter;
			if (!std::isfinite(radius) || !std::isfinite(src.posRadius[0]) || !std::isfinite(src.posRadius[1]) || !std::isfinite(src.posRadius[2])) {
				in.all = true;
				break;
			}
			in.targets.push_back({ src.posRadius[0] + a_camX, src.posRadius[1] + a_camY, src.posRadius[2] + a_camZ, radius });
		}
	}
	relevanceExact.Build(in, 1.03, 64.0, 16.0);
	relevanceLast = std::move(in);
}

void RayTracing::ResolveRelevance(const RayTracingRelevance::Region* a_exact, const float* a_world)
{
	// (47u) Plants: every culled one this frame's rays reach -> late (RecordLateWind before the TLAS on an Early Prep frame, RecordWind's
	// own refits otherwise). NPCs: any culled one reachable -> this frame's characters again without culling (the Early Prep context is
	// given up first: its list ran; ExecuteFrame then records skinning and the late refits itself).
	if (scene.WindCulledLastFrame() > 0) {
		const std::uint32_t late = scene.MarkLateWind(backend, a_exact);
		relLateTotal += late;
	}
	relNpcCulledThisFrame = characters.CulledLastUpdate();
	if (relNpcCulledThisFrame == 0 || (a_exact && !characters.CulledReachable(*a_exact)))
		return;
	if (!a_world) {
		// Cannot happen (NPCs are culled only on exterior sun frames, which pass their rect); counted, never silently.
		relFallbackThisFrame = true;
		++relFallbacks;
		return;
	}
	relFallbackThisFrame = true;
	++relFallbacks;
	if (backend.HasPrepared())
		backend.AbandonPrepared();
	earlyThisFrame = false;
	charactersUpdatedEarly = false;
	skinDraws.clear();
	skinBones.clear();
	characters.SetRelevance(nullptr);
	if (a_world && settings.Characters && backend.SkinAvailable()) {
		characters.Update(backend, a_world, blackScreen ? 6.0 : 1.0, blackScreen ? 32u : 6u);
		characters.CollectDraws(skinDraws, skinBones);
	}
	relNpcCulledThisFrame = 0;
}

RayTracingScene::SceneConfig RayTracing::SceneConfigFromSettings() const
{
	// (S1.1a) The mapping itself: SceneCore::SceneConfigFrom (shared with tools\screplay).
	RayTracingSceneCore::SceneConfigInputs in;
	in.buildings = settings.Buildings;
	in.objects = settings.Objects;
	in.trees = settings.Trees;
	in.foliage = settings.Foliage;
	in.cutouts = settings.Cutouts;
	in.alphaAvailable = backend.AlphaAvailable();
	in.pointAlphaAvailable = backend.PointAlphaAvailable();
	in.pointLightsOn = PointLightsOn();
	in.interiorsOn = InteriorsOn();
	in.spatialChunks = settings.SpatialStaticChunks;
	in.materialsWanted = MaterialsWanted();
	in.hairFaintStrands = settings.HairFaintStrands;
	in.matchScreen = settings.ReflectionsMatchScreen;
	in.matchPbr = settings.ReflectionsMatchPbr;
	in.matchVertexColor = settings.ReflectionsMatchVertexColor;
	in.matchTreeVertex = settings.ReflectionsMatchTreeVertex;
	in.matchLeafCopy = settings.ReflectionsMatchLeafCopy;
	in.smoothWorld = NewRayStart() && settings.NewRuleSmoothWorld;  // (fix54m F4)
	return RayTracingSceneCore::SceneConfigFrom(in);
}

void RayTracing::UpdateCharacters()
{
	// (45i) Turned on (again) by the user: an earlier automatic switch-off is forgotten.
	if (settings.Characters && !charactersRequested) {
		backend.ClearSkinFault();
		charactersOffReason.clear();
	}
	// Any failure of its D3D12 resources switches it off (the rest of Ray Tracing goes on).
	if (settings.Characters && !backend.SkinFault().empty()) {
		charactersOffReason = backend.SkinFault();
		settings.Characters = false;
		logger::warn("[RayTracing] Characters switched off: {}", charactersOffReason);
	} else if (settings.Characters && backend.IsReady() && !backend.SkinAvailable()) {
		charactersOffReason = "the GPU driver did not accept the character skinning / ray query shaders";
		settings.Characters = false;
		logger::warn("[RayTracing] Characters switched off: {}", charactersOffReason);
	}
	charactersRequested = settings.Characters;
	if (!settings.Characters || !backend.SkinAvailable()) {
		if (!characters.Empty())
			characters.ReleaseAll(backend);
		if (backend.IsReady() && backend.SkinIdle())
			backend.ReleaseSkinResources();
		return;
	}
	// (45j) Alpha-tested parts (fur trims, cut-out cloth; hair when Hair is ray traced) whenever the
	// alpha pipeline exists; a change of the first three re-captures the characters.
	// (46m) Read lanes, scan cache and merged BLASes are always on (47m).
	characters.SetStrictAlpha(settings.HairFaintStrands);  // (49h) a change re-captures the characters
	characters.Configure(settings.PhysicsParts, settings.Hair, backend.SkinAlphaAvailable(), settings.FirstPersonPlayer, PerfOptions::settings.RtDropTinyParts);
	characters.SetBonesTolerant(PerfOptions::settings.RtBonesTolerant);  // (47p)
	characters.SetRefreshShapes(settings.CharRefreshShapes);              // (49m)
	characters.SetRefreshInPlace(settings.CharRefreshInPlace);            // (53k)
	characters.SetFaceSync(settings.CharFaceSync);                        // (54m)
	characters.SetTessHeads(settings.CharTessHeads);                     // (54n E) a change re-captures the characters
	characters.SetFaceNormals(settings.CharFaceNormals);                 // (54o E2b) a change re-captures the characters
	characters.SetSplitCarried(NewCharacterTable());  // (R2)
	characters.SetSkipOverlays(settings.VisReferenceRules && settings.VisSkipOverlays);  // (53ac) a change re-captures the characters
	characters.SetSkinWideBones(charSkinWideBones);                      // (54j) a change re-captures the characters
	// (D2 cost audit, R3 / R4) The sheet pass (PairSheets) only once New Rules: Hair or Clothing has run in this session (no CPU before). The first
	// time: every character is captured again, so the shapes made before carry it too (as the other capture switches above).
	if (AlphaRuleBits() != 0u && backend.WantSheetPairing())
		characters.RequestFlush();
	characters.SetKeepMaterials(settings.ReflectionsKeepMaterials);       // (53k)
	characters.SetBodyOnlyDistance(NpcFullDistance());                   // (47q) the NPC rule
	// (50p) Characters: Keep Shadows While Rebuilding (F1 / F2 in the backend's merged builds, F4 the 16-character cap's rank hysteresis).
	backend.SetSkinKeep(settings.CharactersKeepWhileRebuilding);
	characters.SetRankHysteresis(settings.CharactersKeepWhileRebuilding);
	backend.SetMergedSkin(mergedSkinDispatch);  // (S1.4a C4) Diagnostics > Merged Skin Dispatch (A/B)
	backend.SetCountUnanswered(countUnanswered);  // (S3.1a C5) Diagnostics > Count Unanswered Lights
}

void RayTracing::DataLoaded()
{
	if (!loadingFlushRegistered) {
		if (auto* ui = RE::UI::GetSingleton()) {
			ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_loadingSink);
			loadingFlushRegistered = true;
		}
	}
	// (46k) The engine's transition events; the main thread until a Prepass names the render thread (the same one in SE). (54g, analysis-54f
	// 4a) The game's main thread (RE::Main::threadID), not the thread SKSE's data-loaded message arrives on (SE's data-loading thread): with
	// that seed the first save load's cell events were refused and nothing was prepared behind its loading screen.
	RegisterEventSinks();
	if (renderThreadId.load() == 0) {
		const char* source = nullptr;
		renderThreadId.store(Util::LightRegistry::WorldThreadId(&source));
		logger::info("[RayTracing] World thread {} from {}; kDataLoaded arrived on thread {}", renderThreadId.load(), source, GetCurrentThreadId());
	}
}

void RayTracing::PostPostLoad()
{
	// (46c) Inert unless Stop Engine Shadow Maps is on indoors (SkipShadowMap answers false otherwise). SE / AE only
	// (Ray Tracing does not run in VR).
	if (hooksInstalled || REL::Module::IsVR())
		return;
	// (49c) Log-only probe of the LoadingMenu's hide message (IMenu::ProcessMessage, slot 4).
	stl::write_vfunc<0x4, LoadingMenuProcessMessage>(RE::VTABLE_LoadingMenu[0]);
	stl::write_vfunc<0xA, FrustumLightRenderShadowmaps>(RE::VTABLE_BSShadowFrustumLight[0]);
	stl::write_vfunc<0xA, ParabolicLightRenderShadowmaps>(RE::VTABLE_BSShadowParabolicLight[0]);
	hooksInstalled = true;
	logger::info("[RayTracing] Hooked the spot / omni shadow map rendering (used only with Stop Engine Shadow Maps)");
}

bool RayTracing::SkipShadowMap(RE::BSShadowLight* a_light)
{
	// Render thread, while the engine draws its shadow maps (after LatchFrame decided this frame).
	if (!skipLatched || !a_light || skippedMaps.size() >= 4)
		return false;
	if (!std::binary_search(skipCandidates.begin(), skipCandidates.end(), static_cast<const RE::BSLight*>(a_light)))
		return false;
	// (47w) Adaptive skip: (48o) fixed off (as is Skip the Game's Shadow Maps itself, so this function is never reached).
	const std::uint32_t channel = ReadShadowChannel(a_light);
	if (channel > 3)
		return false;
	SkippedMap skipped{ a_light, channel };
	// (46e) Its cone from last frame's trace (the fallback, should this frame's RT result be missing).
	const auto it = std::lower_bound(skipEntries.begin(), skipEntries.end(), static_cast<const RE::BSLight*>(a_light),
		[](const RayTracingPointLights::MaskEntry& a_entry, const RE::BSLight* a_key) { return a_entry.light < a_key; });
	if (it != skipEntries.end() && it->light == a_light) {
		skipped.hasEntry = true;
		skipped.entry = *it;
	}
	skippedMaps.push_back(skipped);
	skippedLights.insert(std::upper_bound(skippedLights.begin(), skippedLights.end(), static_cast<const RE::BSLight*>(a_light)), a_light);
	++skippedTotal;
	return true;
}

void RayTracing::UpdateCoverage()
{
	// (47w) Adaptive skip: fold in the newest read-back of the trace's per-light coverage counts (render thread, LatchFrame).
	const auto& stats = backend.GetStats();
	const std::uint32_t frame = globals::state->frameCount;
	if (stats.coverageSamples != coverageSamplesSeen) {
		coverageSamplesSeen = stats.coverageSamples;
		coverageShareMax = -1.0f;
		for (std::uint32_t i = 0; i < stats.coverageCount && i < stats.coverage.size(); ++i) {
			const auto& c = stats.coverage[i];
			auto& state = coverageStates[static_cast<const RE::BSLight*>(c.light)];
			// Frames since the last read-back holding this light (several frames can arrive in one read-back): the good run counts frames.
			const std::uint32_t frames = state.lastSampleFrame != 0 ? std::clamp<std::uint32_t>(frame - state.lastSampleFrame, 1u, 8u) : 1u;
			state.lastSampleFrame = frame;
			state.share = c.lit > 0 ? static_cast<float>(c.uncovered) / static_cast<float>(c.lit) : 0.0f;
			coverageShareMax = std::max(coverageShareMax, state.share);
			const bool bad = (state.share > kCoverageBadShare && c.uncovered >= kCoverageBadMinPixels) || c.uncovered >= kCoverageBadPixels;
			const bool good = state.share < kCoverageGoodShare && c.uncovered < kCoverageGoodPixels;
			if (bad) {
				if (state.skipAllowed)
					++restoreEvents;
				state.skipAllowed = false;
				state.everRestored = true;
				state.goodFrames = 0;
			} else if (good) {
				state.goodFrames += frames;
				if (!state.skipAllowed && state.goodFrames >= (state.everRestored ? kCoverageRestoreFrames : kCoverageEnterFrames))
					state.skipAllowed = true;
			} else {
				state.goodFrames = 0;  // between the two thresholds: the current state holds, the good run starts over
			}
		}
	}
	// Lights not counted for a long time (gone, another cell): forgotten.
	if ((frame & 63u) == 0u) {
		for (auto it = coverageStates.begin(); it != coverageStates.end();) {
			if (frame - it->second.lastSampleFrame > kCoverageForgetFrames)
				it = coverageStates.erase(it);
			else
				++it;
		}
	}
}

void RayTracing::ClearCoverage()
{
	coverageStates.clear();
	coverageShareMax = -1.0f;
}

void RayTracing::SetupResources()
{
	combineCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<CombineCB>());
	pointDenoiseCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PointDenoiseCB>());  // (46b)
	pointRemCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PointRemainderCB>());    // (50n)
	pointMaskCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PointMaskCB>());        // (46c)
	aoCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<AOCompositeCB>());            // (46f)
	specOccCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SpecOccCompositeCB>());  // (49a)
	RayTracingRT::Jobs::Start();  // (S1.4a C1) workers = clamp(hardware threads / 4, 1, 3), logged

	// Screen Space Shadows hand-off reads its R8 texture through a UAV.
	D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support{ DXGI_FORMAT_R8_UNORM, 0 };
	if (SUCCEEDED(globals::d3d::device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support, sizeof(support))))
		typedUavLoadR8 = (support.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD) != 0;
}

void RayTracing::ClearShaderCache()
{
	prepareCS = nullptr;
	prepareBodyCS = nullptr;  // (53r)
	combineCS = nullptr;
	vcForwardCS = nullptr;  // (S4) the next prewarm or translation compiles it again (counted)
	overlayCS = nullptr;
	overlayCharCS = nullptr;
	overlayOwnerCS = nullptr;  // (53p)
	ownerTex = nullptr;
	ownerUAV = nullptr;
	ownerSRV = nullptr;
	ownerWidth = ownerHeight = 0;
	alphaMaskCS = nullptr;
	alphaMaskVariants = {};  // (S3.3 follow-up)
	alphaMaskFailed = {};
	denoiseTileCS = nullptr;
	denoiseHCS = nullptr;
	denoiseVCS = nullptr;
	denoiseHalfHCS = nullptr;
	denoiseHalfVCS = nullptr;
	sigmaPrepCS = nullptr;
	sigmaThinPrepCS = nullptr;  // (50i)
	pointV2PassShaders.clear();  // (S3.2 C5) the Penumbra v2 / DLSS RR / Off passes
	pointV2Plans.clear();        // (S3.2 N5) their shader pointers with them
	pointTapPackCS = nullptr;
	pointRemTemporalLdsCS = nullptr;
	pointTileClassCS = nullptr;
	pointTileClassHCS = nullptr;
	pointTileClassVCS = nullptr;
	pointRemCS = nullptr;  // (50n)
	pointRemTemporalCS = nullptr;
	aoNormalReflectCS = nullptr;
	reflectDebugCS = nullptr;
	aoNormalReflectAsync.Reset();  // (48e) compiled again in the background on the next request
	reflectDebugAsync.Reset();
	pointMaskCS = nullptr;     // (46c)
	forwardMergeCS = nullptr;  // (47z)
	// (46f)
	aoTemporalCS = nullptr;
	aoCompositeCS = nullptr;
	// (46t)
	for (auto* shader : { &aoFDownCS, &aoFBlurHCS, &aoFBlurVCS, &aoFUpCS, &aoFFullHCS, &aoFFullVCS, &aoFDetailCS, &aoDetailTemporalCS })
		*shader = nullptr;
	aoTemporalV2CS = nullptr;  // (47l)
	specOccHCS = nullptr;  // (49a)
	specOccVCS = nullptr;
	aoCapPackCS = nullptr;  // (50p)
	for (auto* shader : { &aoTileMarkCS, &aoTileDistHCS, &aoTileDistVCS, &aoTemporalV2WideCS, &sssCasterTilesCS })  // (47r)
		*shader = nullptr;
}

void RayTracing::PrecompileShaders()
{
	// (46p) What the first traced frame would compile on the spot (26.6 ms in 46o's post-load log). (S3.3 C5) Driven by the Prewarm.h key
	// table (the 46p list plus SIGMA, AO Smooth Normals, the water prep and the SSS caster tiles), the point plans with their failure
	// ladder; RayTracingSchedule.cpp.
	RunPrewarm(PrewarmWhen::kMainMenu);
}

bool RayTracing::PointDenoiserDebugView() const
{
	return (debugView >= DebugView::PLCandidates && debugView <= DebugView::PLDenoised) || debugView == DebugView::PLMoving ||
	       debugView == DebugView::PLFilterPath || debugView == DebugView::PLCharNormal;  // (48m) + its two views; (53v) + Character Smooth Normal
}

void RayTracing::SetCharacterProbe(RayTracingRT::FrameInput& a_input, bool a_characters)
{
	// (53p) Only for the view and only with characters in the scene (the probe needs the character pipeline). The constants: the
	// sun shader's view-ray probe (kFlagCoverage) with the character classes (kFlagCharDebug), no sun rays (kFlagSunOff); bias as outdoors.
	// (53z) "Characters: RT Geometry" too: its primary rays run in the sun shader's debug variant (the probe frame then carries them).
	if ((debugView != DebugView::CharVsScreen && !CharRecordView()) || !a_characters)
		return;
	a_input.charProbe = true;
	a_input.constants.toSun[0] = 0.0f;
	a_input.constants.toSun[1] = 0.0f;
	a_input.constants.toSun[2] = 1.0f;
	a_input.constants.toSun[3] = 0.0f;
	const std::uint32_t flags = kFlagCoverage | kFlagCharDebug | kFlagSunOff;
	a_input.constants.params[0] = 1.0f;
	a_input.constants.params[1] = static_cast<float>(frameIndex % 1024);
	std::memcpy(&a_input.constants.params[2], &flags, sizeof(float));
	a_input.constants.params[3] = kMaxRayLength;
	a_input.constants.bias[0] = kRayBiasConstant;
	a_input.constants.bias[1] = kRayBiasPerUnit;
	a_input.constants.bias[2] = 8.0f;
	a_input.constants.bias[3] = kCharacterSelfShadowOffset;
	std::fill_n(a_input.constants.extra, 4, 0.0f);
	charProbeFrame = globals::state->frameCount;
}

ID3D11ComputeShader* RayTracing::PointV2PassShader(const PointV2Plan::Pass& a_pass)
{
	// (S3.2 C5) A pass of PointV2Plan: the fixed pre-pass shaders keep their members; the main / Stab / Fix passes by "file|defines" (the
	// same file + define strings as the 50b - 53ax getters: the same compiled shaders and disk-cache entries).
	switch (a_pass.shader) {
	case PointV2Plan::Shader::kWideTiles:
		return GetShader(pointWideTilesCS, L"Data\\Shaders\\RayTracing\\PointWideTilesCS.hlsl", "PointWideTilesCS");
	case PointV2Plan::Shader::kWideDilate:
		return GetShaderDefined(pointWideDilateCS, L"Data\\Shaders\\RayTracing\\PointWideTilesCS.hlsl", "PointWideTilesCS (PL_TILE_DILATE)", "PL_TILE_DILATE");
	case PointV2Plan::Shader::kTapPack:
		return GetShader(pointTapPackCS, L"Data\\Shaders\\RayTracing\\PointTapPackCS.hlsl", "PointTapPackCS");
	case PointV2Plan::Shader::kTileClass:
		return GetShaderDefined(pointTileClassCS, L"Data\\Shaders\\RayTracing\\PointTileClassCS.hlsl", "PointTileClassCS", nullptr);
	case PointV2Plan::Shader::kTileClassH:
		return GetShaderDefined(pointTileClassHCS, L"Data\\Shaders\\RayTracing\\PointTileClassCS.hlsl", "PointTileClassCS (dilate H)", "PL_TILE_DILATE_H");
	case PointV2Plan::Shader::kTileClassV:
		return GetShaderDefined(pointTileClassVCS, L"Data\\Shaders\\RayTracing\\PointTileClassCS.hlsl", "PointTileClassCS (dilate V)", "PL_TILE_DILATE_V");
	case PointV2Plan::Shader::kMain:
	case PointV2Plan::Shader::kStab:
	case PointV2Plan::Shader::kFix:
		break;
	default:
		return nullptr;  // (the oracle's passes: never planned)
	}
	auto& slot = pointV2PassShaders[a_pass.file + "|" + a_pass.defines];
	if (slot)
		return slot.get();
	const std::wstring path = L"Data\\Shaders\\RayTracing\\" + std::wstring(a_pass.file.begin(), a_pass.file.end());
	const std::string name = a_pass.file.substr(0, a_pass.file.rfind('.')) + (a_pass.defines.empty() ? std::string() : " [" + a_pass.defines + "]");
	return a_pass.defines.empty() ? GetShader(slot, path.c_str(), name.c_str()) : GetShaderDefined(slot, path.c_str(), name.c_str(), a_pass.defines.c_str());
}

PointV2Plan::In RayTracing::PointV2PlanInput(int a_mode, bool a_wide, bool a_motion, bool a_debug) const
{
	PointV2Plan::In in;
	in.mode = a_mode;
	in.wide = a_wide;
	in.motion = a_motion;
	in.debug = a_debug;
	in.debugMoving = debugView == DebugView::PLMoving;
	in.cleanFailed = pointV2CleanFailed;
	in.matchFailed = pointV2MatchFailed;
	in.k4 = pointK <= 4;
	in.wideSRV = backend.PointWideSRV() != nullptr;
	in.wideTilesFailed = pointWideTilesFailed;
	in.tileClass = settings.PointV2TileClass;
	in.tileClassFailed = pointTileClassFailed;
	in.entry = settings.PointV2Entry;
	in.antiLag = settings.PointV2AntiLag;
	in.antiLagFailed = pointV2StabVarFailed;
	in.fixPerf = settings.PointV2FixPerf;
	in.fixPerfFailed = pointV2FixPerfFailed;
	in.ringFix = settings.PointV2RingFix;
	in.ringFixFailed = pointV2RingFixFailed;
	in.followOpening = settings.PointV2FollowOpening;
	in.beamOpening = beamOpeningThisFrame;
	in.history = pointHistoryValid && prevCameraValid;
	in.wideHistoryValid = pointWideHistoryValid;
	in.lenValid = pointLenValid;
	// (R9) The G7 counters under New Rules, whatever the overlay shows; (D2 cost audit) only while F7 records or an F12 save is measured (+ the
	// read-back tail): no PL_TEL work in normal play. Both values are prewarmed (PrewarmPointPlans), so starting a trace compiles nothing.
	in.tel = NewRuleBits() != 0u && Util::FrameTrace::TelemetryActive();
	in.telFailed = pointV2TelFailed;
	return in;
}

float RayTracing::PointDenoiserGpuMs(bool a_smoothed) const
{
	auto* timers = Util::GpuPassTimers::GetSingleton();
	if (a_smoothed)
		return std::max(timers->SmoothedMs(Util::GpuBucket::RayTracingPointDenoise), 0.0f) + std::max(timers->SmoothedMs(Util::GpuBucket::RayTracingPointStab), 0.0f) +
		       std::max(timers->SmoothedMs(Util::GpuBucket::RayTracingPointFix), 0.0f);
	return std::max(timers->LastSampleMs(Util::GpuBucket::RayTracingPointDenoise), 0.0f) + std::max(timers->LastSampleMsIfRan(Util::GpuBucket::RayTracingPointStab), 0.0f) +
	       std::max(timers->LastSampleMsIfRan(Util::GpuBucket::RayTracingPointFix), 0.0f);
}

// (stage C) RT compute shaders whose same-surface tests have an HR_ONE_RULE build (History Reset: One Signal for All Effects on).
static bool RTHistoryRuleFile(const wchar_t* a_path)
{
	if (!a_path)
		return false;
	const wchar_t* slash = std::wcsrchr(a_path, L'\\');
	std::string file;
	for (const wchar_t* c = slash ? slash + 1 : a_path; *c; ++c)
		file.push_back(static_cast<char>(*c));
	return Prewarm::HistoryRuleFile(file);
}

static bool RTHistoryRuleBuild(const wchar_t* a_path)
{
	return RTHistoryRuleFile(a_path) && Util::ViewHistory::Enabled();
}

// (stage C) AONormalPrepCS RT_REFLECT (the reflection rays' background build), with HR_ONE_RULE while the switch is on.
static std::vector<std::pair<std::string, std::string>> AONormalReflectDefines()
{
	std::vector<std::pair<std::string, std::string>> defines{ { "RT_REFLECT", "" } };
	if (RTHistoryRuleBuild(L"Data\\Shaders\\RayTracing\\AONormalPrepCS.hlsl"))
		defines.emplace_back("HR_ONE_RULE", "");
	return defines;
}

void RayTracing::SyncHistoryRuleShaders()
{
	const bool oneRule = Util::ViewHistory::Enabled();
	if (oneRule == aoRuleBuilt)
		return;
	aoRuleBuilt = oneRule;
	for (auto* shader : { &aoFFullHCS, &aoFFullVCS, &aoFDownCS, &aoFBlurHCS, &aoFBlurVCS, &aoFUpCS, &aoFDetailCS, &aoTileMarkCS, &aoTileDistHCS, &aoTileDistVCS, &aoResolveCS, &aoNormalCS, &aoNormalReflectCS, &prepareCS, &prepareBodyCS, &combineCS, &denoiseHCS, &denoiseVCS,
			 &denoiseHalfHCS, &denoiseHalfVCS, &pointRemCS, &pointRemTemporalCS, &pointRemTemporalLdsCS, &aoTemporalCS, &aoDetailTemporalCS, &aoTemporalV2CS, &aoTemporalV2WideCS,
			 &specOccHCS, &specOccVCS })
		*shader = nullptr;
	// The point chain's passes (PointDenoiseV2* by plan): their objects and the plans that hold them.
	pointV2PassShaders.clear();
	pointV2Plans.clear();
}

bool RayTracing::A2NewPathTwin(const wchar_t* a_path) const
{
	if (!a_path || !VisibilityContractCompiled())
		return false;
	static constexpr const wchar_t* kTwins[] = { L"\\AONormalPrepCS.hlsl", L"\\CombineCS.hlsl", L"\\DenoiseSpatialCS.hlsl", L"\\PointDenoiseV2CS.hlsl",
		L"\\PointDenoiseV2FastCS.hlsl", L"\\PointDenoiseV2FixCS.hlsl", L"\\PointDenoiseV2StabCS.hlsl", L"\\PointRemainderCS.hlsl", L"\\PrepareCS.hlsl",
		L"\\RTAOResolveCS.hlsl", L"\\RTAOTemporalCS.hlsl", L"\\SigmaPrepCS.hlsl" };
	const std::wstring_view path(a_path);
	for (const wchar_t* twin : kTwins)
		if (path.ends_with(twin))
			return true;
	return false;
}

void RayTracing::A2NewPathDefines(const wchar_t* a_path, std::vector<std::pair<const char*, const char*>>& io_defines) const
{
	if (A2NewPathTwin(a_path))
		io_defines.emplace_back("RT_NEW_PATH", "");
}

void RayTracing::A2NewPathDefines(const wchar_t* a_path, std::vector<std::pair<std::string, std::string>>& io_defines) const
{
	if (A2NewPathTwin(a_path))
		io_defines.emplace_back("RT_NEW_PATH", "");
}

ID3D11ComputeShader* RayTracing::GetShader(winrt::com_ptr<ID3D11ComputeShader>& a_shader, const wchar_t* a_path, const char* a_name)
{
	if (!a_shader) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (RTHistoryRuleBuild(a_path))
			defines.emplace_back("HR_ONE_RULE", "");  // (stage C)
		// (A2) A depth-normal twin compiles its new-path variant (RT_NEW_PATH, latched at launch, after HR_ONE_RULE as the precompile appends it); the
		// compile record keeps the getter's own key.
		A2NewPathDefines(a_path, defines);
		if (!Util::ShaderObjectMade(a_path, defines, "cs_5_0")) {  // (54o) a made object (the game start's precompile) is no compile
			if (DiagnosticShaderNotReady(a_path, nullptr, defines, a_name))
				return nullptr;                                    // (54r F4) a diagnostic: a task of the compile queue, not ready yet
			NoteShaderCompile(a_path, nullptr, a_name);            // (S3.3) prewarm / loading / menu / visible
		}
		a_shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(a_path, defines, "cs_5_0")));
		if (!a_shader)
			logger::error("[RayTracing] Could not compile {}", a_name);
	}
	return a_shader.get();
}

// ---------------------------------------------------------------------------------------------
// Lifetime
// ---------------------------------------------------------------------------------------------

void RayTracing::Disable(Status a_status, std::string a_reason)
{
	status = a_status;
	statusReason = a_reason.empty() ? std::string("unknown error (see the log)") : std::move(a_reason);
	lastFailureReason = statusReason;
	activeThisFrame = false;
	pending.active = false;  // (45l)
	// (46b) No point-light tags, nothing bound for the pixel shaders.
	pointSelector.Clear();
	pointR6.Clear();  // (R6)
	RayTracingSelectorMirror::Clear();  // (S3.1a C7) TEMPORARY
	pointThisFrame = false;
	pointHistoryValid = false;
	UnbindPointLights();
	// (46c) Nothing indoors either: the engine draws every shadow map again from the next frame on.
	interiorThisFrame = false;
	interiorTracedLastFrame = false;
	skipLatched = false;
	skipCandidates.clear(); skipEntries.clear();
	ClearCoverage();  // (47w)
	aoThisFrame = false;  // (46f) SSGI's own AO from the next frame on
	aoHistoryValid = false;
	aoDetailHistoryValid = false;  // (46t)
	aoV2Valid = false;  // (47l)
	RayTracingCasterFilter::Clear();
	characters.ReleaseAll(backend);  // (45i) (a backend that is gone ignores the handles)
	scene.ReleaseAll(backend);
	// After a D3D12 failure the device is gone or unusable: no GPU wait, drop everything.
	if (backend.HasFailed())
		backend.Shutdown(false);
	logger::warn("[RayTracing] Off: {}", statusReason);
}

bool RayTracing::BeginDeferredStart(const char* a_where)
{
	// (54o) The deferred start: Initialize makes the device, queue, lists, fence and root signatures here (milliseconds) and queues the pipeline
	// states as tasks of the compile queue; the backend becomes ready when PollPipelines publishes them (EnsureBackend).
	backendTried = true;
	bgStartWhere = a_where;
	bgStartQpc = std::chrono::steady_clock::now().time_since_epoch().count();
	bgReadyMs = -1.0;
	std::string reason;
	try {
		if (!backend.Initialize(globals::d3d::device, globals::d3d::context, reason, true)) {
			status = Status::Unavailable;
			statusReason = reason;
			lastFailureReason = reason;
			return false;
		}
	} catch (const std::exception& e) {
		status = Status::Unavailable;
		statusReason = std::format("exception during start-up: {}", e.what());
		lastFailureReason = statusReason;
		logger::error("[RayTracing] {}", statusReason);
		backend.Shutdown(false);
		return false;
	}
	if (backend.IsReady())
		logger::info("[RayTracing] (54o-b) Start at {}: {} pipeline states from the session pipeline cache (nothing compiled)", a_where, backend.GetStartTimings().total);
	else
		logger::info("[RayTracing] (54o) Deferred start at {}: {} pipeline states in the compile queue", a_where, backend.GetStartTimings().total);
	return true;
}

void RayTracing::StartBackendEarly(const char* a_where)
{
	// (54o) The game start (render thread, after the render targets: before the main menu, so the game start's wait covers the pipeline states
	// with every other compile), and again on main-menu / loading-screen frames when it did not run then (nothing once tried).
	if (!loaded || !RtWanted() || backend.IsReady() || backend.PipelinesPending() || backendTried)
		return;
	if (!RenderDoc::RayTracingAllowed())
		return;  // EnsureBackend reports it (the same path as before)
	BeginDeferredStart(a_where);
}

bool RayTracing::EnsureBackend()
{
	if (backend.IsReady()) {
		std::string unused;
		backend.PollPipelines(false, unused);  // (54o) the diagnostic set, kept once done (never waits)
		return true;
	}
	// (53m) RenderDoc mode: no D3D12 device unless "RenderDoc: Keep Ray Tracing" is ticked (F11 > Debug > RenderDoc). The same path as a
	// start-up that could not create its device: the game's shadows, Try Again on the page (after ticking it) starts it.
	if (!RenderDoc::RayTracingAllowed()) {
		if (status != Status::Unavailable) {
			status = Status::Unavailable;
			statusReason = "RenderDoc is loaded and \"RenderDoc: Keep Ray Tracing\" (F11 > Debug > RenderDoc) is off, so ray tracing does not start this session";
			lastFailureReason = statusReason;
			logger::info("[RayTracing] Not started: RenderDoc is loaded and \"RenderDoc: Keep Ray Tracing\" is off (no D3D12 device)");
		}
		return false;
	}
	// (54o) The one start: the deferred start, its root signatures and pipeline states tasks of the one compile queue (the ShaderCache's).
	// Behind a loading screen the game start's waiting rule applies (it waits for what is left, unless the skip key was pressed); anywhere else
	// nothing waits and nothing is compiled on the frame: it goes on without ray tracing (Waiting) and is counted as late.
	const bool behindLoadingScreen = loadingOpen.load() || phase == Phase::Loading;
	auto* ui = globals::game::ui;
	const bool mainMenuOpen = ui && ui->IsMenuOpen(RE::MainMenu::MENU_NAME);
	if (!backend.PipelinesPending() && !backendTried) {
		// Not started yet, or stopped since (switched on later, Try Again, the fidelity pair's restart, a switch-on after it).
		// (54o-b) The one rule for every such start: it waits only when it would compile. When the session pipeline cache holds every root
		// signature and pipeline state of the start-up set (an earlier start of this session made them on the device it keeps), the start
		// compiles nothing and runs now, on this frame, and is ready at once. Otherwise its root signatures (tasks of the compile queue this
		// thread waits for) and pipeline states would be compiled: never on a visible frame (F11 open included). There the backend stays
		// off with a status line and starts behind the next loading screen (or on a main-menu frame: Hooks.cpp's StartBackendEarly).
		// (54o-b review a) StartupSetKept also checks the kept device (not removed, the game's adapter); a device lost while ray tracing was
		// off drops the cache there, so this start compiles and waits like any other.
		const bool compileFree = backend.StartupSetKept(globals::d3d::device);
		if (!behindLoadingScreen && !mainMenuOpen && !compileFree) {
			if (status != Status::Unavailable && status != Status::Failed) {
				status = Status::Waiting;
				statusReason = "starts behind the next loading screen (its root signatures and pipeline states are never made on a visible frame)";
			}
			return false;
		}
		if (!BeginDeferredStart(behindLoadingScreen ? "a loading screen" : mainMenuOpen ? "the main menu" : "a visible frame (from the session pipeline cache)"))
			return false;
		if (backend.IsReady()) {
			// (54o-b) Everything came from the session pipeline cache: ready now, nothing compiled.
			bgReadyMs = static_cast<double>(std::chrono::steady_clock::now().time_since_epoch().count() - bgStartQpc) * 1000.0 /
			            static_cast<double>(std::chrono::steady_clock::period::den) * static_cast<double>(std::chrono::steady_clock::period::num);
			logger::info("[RayTracing] Started at once at {} ({:.1f} ms): every root signature and pipeline state from the session pipeline cache, nothing compiled",
				bgStartWhere, bgReadyMs);
			return true;
		}
		if (compileFree && !behindLoadingScreen && !mainMenuOpen)
			logger::warn("[RayTracing] (54o-b) The session pipeline cache did not cover this start on a visible frame: any root signature it lacked was "
						 "made on this frame (a task of the compile queue this thread waited for, counted as a visible-frame compile) and {} pipeline "
						 "states are queued in the compile queue; ray tracing waits for them (late frames counted)",
				backend.GetStartTimings().total);
	}
	if (backend.PipelinesPending()) {
		std::string reason;
		if (behindLoadingScreen && backend.PipelinesDone() < backend.GetStartTimings().total) {
			const double waited = globals::shaderCache->WaitForCompilation("Ray tracing behind the loading screen");
			if (waited > 0.0)
				Util::RuntimeCompile::NotePsoWait(waited, "the compile queue (ray tracing pipeline states)");
		}
		// A refused pipeline is made again (the old synchronous way, tasks this thread waits for) only behind a loading screen or at the main menu.
		const auto poll = backend.PollPipelines(false, reason, behindLoadingScreen || mainMenuOpen);
		if (poll == RayTracingRT::Backend::PipelinePoll::kFailed) {
			status = Status::Unavailable;
			statusReason = reason;
			lastFailureReason = reason;
			return false;
		}
		if (poll == RayTracingRT::Backend::PipelinePoll::kPending) {
			if (!mainMenuOpen && !behindLoadingScreen) {  // behind a loading screen only after the skip key: not a late frame
				++bgLateFrames;
				bgLateLast = globals::menu && globals::menu->IsEnabled ? "F11 open" : "visible frame";
				if (bgLateFrames <= 3 || std::has_single_bit(bgLateFrames))
					logger::warn("[RayTracing] (54o) Ray tracing wanted on a {} but its pipeline states are still compiling ({} of {}): not traced this frame "
								 "(frame {} so far; nothing waits, nothing is created on this frame)",
						bgLateLast, backend.PipelinesDone(), backend.GetStartTimings().total, bgLateFrames);
			}
			if (status != Status::Unavailable && status != Status::Failed) {
				status = Status::Waiting;
				statusReason = std::format("starting: pipeline states {} of {} compiled in the background", backend.PipelinesDone(), backend.GetStartTimings().total);
			}
			return false;
		}
		if (poll == RayTracingRT::Backend::PipelinePoll::kReady) {
			const auto& t = backend.GetStartTimings();
			bgReadyMs = static_cast<double>(std::chrono::steady_clock::now().time_since_epoch().count() - bgStartQpc) * 1000.0 / static_cast<double>(std::chrono::steady_clock::period::den) * static_cast<double>(std::chrono::steady_clock::period::num);
			logger::info("[Precompile] Ray tracing pipelines: {} ready {:.0f} ms after the start at {} (device {:.1f} ms, root signatures {:.1f} ms, pipelines {:.0f} ms "
						 "in the one compile queue, {:.0f} ms of compiles, longest {:.0f} ms {}){}",
				t.total, bgReadyMs, bgStartWhere, t.deviceMs, t.recordMs, t.psoWallMs, t.psoSumMs, t.longestMs, t.longestName,
				t.fallbackRerun ? "; a refused pipeline: the set was made again the old way" : "");
			logger::info("[RayTracing] Started");
			return true;
		}
	}
	// Never sit at "Starting": a start-up that already failed shows its reason (and Try Again).
	if (status != Status::Unavailable && status != Status::Failed) {
		status = Status::Unavailable;
		statusReason = lastFailureReason.empty() ? std::string("start-up failed (see the log)") : lastFailureReason;
	}
	return false;
}

void RayTracing::ReleaseD3D11Resources()
{
	maskTemp = nullptr;
	maskTempUAV = nullptr;
	debugColor = nullptr;
	debugColorUAV = nullptr;
	debugColorSRV = nullptr;
	ReleaseDenoiser();
	ReleaseSigma();
	ReleasePointDenoiser();  // (46b)
	ReleaseAOFilter();       // (46f)
	ReleaseNaCounter();      // (U1-3)
	sunFallback = {};        // (U1-3)
	sunFallbackWidth = sunFallbackHeight = 0;
	ReleaseForwardShadowMap();             // (47z)
	RayTracingCasterFilter::ReleaseKept();
	pointPrevValid = false;
	prevCameraValid = false;
	maskDesc = {};
	maskDescValid = false;  // (47n)
	maskTempBytes = 0;
	d3d11Bytes = 0;
}

void RayTracing::ReleaseSunOnlyResources()
{
	// (47n) Sun "Off" outdoors for a while: the sun's work texture and its denoisers go (made again when the sun is back). The point
	// lights' and RTAO's textures, the scene and the shared depth / visibility textures stay.
	const std::uint64_t before = d3d11Bytes;
	ReleaseDenoiser();
	ReleaseSigma();
	if (maskTemp) {
		maskTemp = nullptr;
		maskTempUAV = nullptr;
		d3d11Bytes -= std::min(d3d11Bytes, maskTempBytes);
		maskTempBytes = 0;
	}
	history4Valid = false;
	sigmaHistoryValid = false;
	sunOffReleased = true;
	logger::info("[RayTracing] Sun shadows Off: the sun's work texture and denoisers released ({})", Megabytes(before - std::min(before, d3d11Bytes)));
}

void RayTracing::ReleaseDenoiser()
{
	for (auto* t : { &denoiseTiles, &denoiseH, &denoiseOut, &denoiseHalfIn, &history4[0], &history4[1] })
		*t = {};
	history4Valid = false;
	d3d11Bytes -= std::min(d3d11Bytes, denoiseBytes);
	denoiseBytes = 0;
	if (sssCasterTiles.texture) {  // (47r)
		d3d11Bytes -= std::min<std::uint64_t>(d3d11Bytes, static_cast<std::uint64_t>(sssCasterTilesWidth) * sssCasterTilesHeight);
		sssCasterTiles = {};
		sssCasterTilesWidth = sssCasterTilesHeight = 0;
	}
}

namespace
{
	bool CreateDenoiseTexture(RayTracing* a_self, winrt::com_ptr<ID3D11Texture2D>& o_texture, winrt::com_ptr<ID3D11ShaderResourceView>& o_srv,
		winrt::com_ptr<ID3D11UnorderedAccessView>& o_uav, std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, const char* a_name)
	{
		(void)a_self;
		D3D11_TEXTURE2D_DESC d{};
		d.Width = std::max(a_width, 1u);
		d.Height = std::max(a_height, 1u);
		d.MipLevels = 1;
		d.ArraySize = 1;
		d.Format = a_format;
		d.SampleDesc = { 1, 0 };
		d.Usage = D3D11_USAGE_DEFAULT;
		d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
		auto* device = globals::d3d::device;
		if (FAILED(device->CreateTexture2D(&d, nullptr, o_texture.put())) || FAILED(device->CreateShaderResourceView(o_texture.get(), nullptr, o_srv.put())) ||
			FAILED(device->CreateUnorderedAccessView(o_texture.get(), nullptr, o_uav.put())))
			return false;
		Util::SetResourceName(o_texture.get(), a_name);
		return true;
	}
}

bool RayTracing::EnsureDenoiser(bool a_half)
{
	// (45k) Denoiser Penumbra: created on first use (render-target size of the shadow
	// mask). (45l) The filter textures are half size with a half-resolution filter.
	if (denoiseTiles.texture && denoiseH.texture && denoiseOut.texture && history4[0].texture && history4[1].texture && denoiseIsHalf == a_half &&
		(!a_half || denoiseHalfIn.texture))
		return true;
	if (!maskTemp)
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	maskTemp->GetDesc(&desc);
	ReleaseDenoiser();
	auto create = [&](DenoiseTexture& o_texture, std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, std::uint32_t a_bytesPerPixel,
					  const char* a_name) {
		if (!CreateDenoiseTexture(this, o_texture.texture, o_texture.srv, o_texture.uav, a_width, a_height, a_format, a_name))
			return false;
		denoiseBytes += static_cast<std::uint64_t>(a_width) * a_height * a_bytesPerPixel;
		return true;
	};
	const std::uint32_t fw = a_half ? (desc.Width + 1) / 2 : desc.Width, fh = a_half ? (desc.Height + 1) / 2 : desc.Height;
	bool ok = create(denoiseTiles, (desc.Width + 7) / 8, (desc.Height + 7) / 8, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, "RayTracing DenoiseTiles") &&
	          create(denoiseH, fw, fh, DXGI_FORMAT_R16G16_FLOAT, 4, "RayTracing DenoiseH") &&
	          create(denoiseOut, fw, fh, DXGI_FORMAT_R16G16_FLOAT, 4, "RayTracing Denoised") &&
	          create(history4[0], desc.Width, desc.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, "RayTracing History4") &&
	          create(history4[1], desc.Width, desc.Height, DXGI_FORMAT_R16G16B16A16_FLOAT, 8, "RayTracing History4");
	if (ok && a_half)
		ok = create(denoiseHalfIn, fw, fh, DXGI_FORMAT_R16G16_FLOAT, 4, "RayTracing DenoiseHalfIn");
	if (!ok) {
		ReleaseDenoiser();
		// (R9 D-15) Session-only: the saved Denoiser is never changed.
		sunPenumbraFault = "its textures could not be created";
		logger::warn("[RayTracing] Denoiser: could not create its textures; the sun runs without Penumbra this session (Sun page: Retry Penumbra)");
		return false;
	}
	denoiseIsHalf = a_half;
	d3d11Bytes += denoiseBytes;
	history4Valid = false;
	return true;
}

ID3D11ComputeShader* RayTracing::GetShaderDefined(winrt::com_ptr<ID3D11ComputeShader>& a_shader, const wchar_t* a_path, const char* a_name, const char* a_define)
{
	if (!a_shader) {
		std::vector<std::pair<const char*, const char*>> defines;
		if (a_define) {
			// (45l) Several defines separated by ','.
			static thread_local std::vector<std::string> parts;
			parts.clear();
			std::string all = a_define;
			for (std::size_t start = 0; start <= all.size();) {
				const std::size_t comma = all.find(',', start);
				const std::size_t end = comma == std::string::npos ? all.size() : comma;
				if (end > start)
					parts.push_back(all.substr(start, end - start));
				start = end + 1;
			}
			for (const auto& part : parts)
				defines.emplace_back(part.c_str(), "");
		}
		if (RTHistoryRuleBuild(a_path))
			defines.emplace_back("HR_ONE_RULE", "");  // (stage C) appended last, as PrecompileAllVariants makes it
		A2NewPathDefines(a_path, defines);  // (A2) the depth-normal twin's new-path variant (latched at launch); the record keeps a_define
		if (!Util::ShaderObjectMade(a_path, defines, "cs_5_0")) {  // (54o) a made object (the game start's precompile) is no compile
			if (DiagnosticShaderNotReady(a_path, a_define, defines, a_name))
				return nullptr;                                    // (54r F4) a diagnostic: a task of the compile queue, not ready yet
			NoteShaderCompile(a_path, a_define, a_name);           // (S3.3)
		}
		a_shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(a_path, defines, "cs_5_0")));
		if (!a_shader)
			logger::error("[RayTracing] Could not compile {}", a_name);
	}
	return a_shader.get();
}

void RayTracing::ReleaseSigma()
{
	sigma.reset();
	for (auto* t : { &sigmaViewZ, &sigmaNormal, &sigmaMotion, &sigmaPenumbra, &sigmaOut })
		*t = {};
	d3d11Bytes -= std::min(d3d11Bytes, sigmaBytes);
	sigmaBytes = 0;
	sigmaHistoryValid = false;
}

bool RayTracing::EnsureSigma()
{
	// (45l) Denoiser NRD SIGMA: its own NRD instance (SIGMA_SHADOW, identifier 45) and its inputs at the
	// size of the shadow mask; the render rect is passed every frame.
	if (sigma && sigma->IsValid() && sigmaOut.texture)
		return true;
	if (!maskTemp || !sigmaFault.empty())
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	maskTemp->GetDesc(&desc);
	ReleaseSigma();
	try {
		auto create = [&](DenoiseTexture& o_texture, DXGI_FORMAT a_format, std::uint32_t a_bytesPerPixel, const char* a_name) {
			if (!CreateDenoiseTexture(this, o_texture.texture, o_texture.srv, o_texture.uav, desc.Width, desc.Height, a_format, a_name))
				return false;
			sigmaBytes += static_cast<std::uint64_t>(desc.Width) * desc.Height * a_bytesPerPixel;
			return true;
		};
		const bool ok = create(sigmaViewZ, DXGI_FORMAT_R32_FLOAT, 4, "RayTracing SIGMA ViewZ") &&
		                create(sigmaNormal, DXGI_FORMAT_R10G10B10A2_UNORM, 4, "RayTracing SIGMA NormalRoughness") &&
		                create(sigmaMotion, DXGI_FORMAT_R16G16_FLOAT, 4, "RayTracing SIGMA Motion") &&
		                create(sigmaPenumbra, DXGI_FORMAT_R16_FLOAT, 2, "RayTracing SIGMA Penumbra") &&
		                create(sigmaOut, DXGI_FORMAT_R8_UNORM, 1, "RayTracing SIGMA Shadow");
		if (!ok)
			throw std::runtime_error("could not create its textures");
		sigma = std::make_unique<NRDReblurIntegration>();
		if (!sigma->Init(desc.Width, desc.Height, nrd::Denoiser::SIGMA_SHADOW, 45))
			throw std::runtime_error("NRD did not create the SIGMA instance");
		sigma->SetTimingGroup("NRD SIGMA (RT shadows)");
	} catch (const std::exception& e) {
		sigmaFault = e.what();
		logger::warn("[RayTracing] NRD SIGMA: {}; Denoiser set to Penumbra", sigmaFault);
		ReleaseSigma();
		settings.Denoiser = static_cast<int>(DenoiserMode::Penumbra);
		return false;
	}
	d3d11Bytes += sigmaBytes;
	sigmaHistoryValid = false;
	logger::info("[RayTracing] NRD SIGMA ready ({}x{}, {})", desc.Width, desc.Height, Megabytes(sigmaBytes));
	NoteFirstUse("the NRD SIGMA instance", true);  // (S3.3 review SF3) prewarm (top-up), loading, menu or visible
	if (prewarmSigmaPending && !prewarmActive) {
		// (54g review SF3) A main-thread top-up left it: made here instead (a pump frame's TopUpSigma sets its own text).
		prewarmSigmaPending = false;
		prewarmSigmaState = std::format("ready ({:.1f} MB), made outside the top-up ({})", static_cast<double>(sigmaBytes) / (1024.0 * 1024.0),
			CompileIsLoadingTime() ? "behind the loading screen" : "on a visible frame, counted");
	}
	return true;
}

bool RayTracing::RunSigma(const float a_toSun[3])
{
	// (45l) Prepare SIGMA's inputs from the trace and the depth, then its dispatches. CommonSettings are
	// our own (not the NRD service's: its per-frame cache feeds the SSRT instances' history): matrices as
	// the NRD service builds them, jitter from Upscaling, frameIndex +1 per SIGMA frame only (hard constraint
	// #4; timeDeltaBetweenFrames is left to NRD).
	// (50i, 50j) SIGMA: Shadow From Trace Only (No N.L Forcing): the SIGMA_THIN_TRACE variant (off, or it failing: the 50h shader exactly).
	ID3D11ComputeShader* prep = nullptr;
	sigmaThinUsed = false;
	if (settings.SigmaThinBackFacing && !sigmaThinFailed) {
		prep = GetShaderDefined(sigmaThinPrepCS, L"Data\\Shaders\\RayTracing\\SigmaPrepCS.hlsl", "SigmaPrepCS (shadow from trace only)", "SIGMA_THIN_TRACE");
		if (prep)
			sigmaThinUsed = true;
		else {
			sigmaThinFailed = true;
			logger::warn("[RayTracing] SigmaPrepCS (SIGMA_THIN_TRACE) did not compile: SIGMA: Shadow From Trace Only is off this session");
		}
	}
	if (!prep)
		prep = GetShader(sigmaPrepCS, L"Data\\Shaders\\RayTracing\\SigmaPrepCS.hlsl", "SigmaPrepCS");
	if (!prep || !sigma)
		return false;
	auto* context = globals::d3d::context;
	const std::uint32_t width = pending.width, height = pending.height;
	{
		ID3D11Buffer* cbs[1] = { combineCB->CB() };
		ID3D11ShaderResourceView* srvs[2] = { backend.VisibilitySRV(), backend.DepthMaskSRV() };
		ID3D11UnorderedAccessView* uavs[4] = { sigmaViewZ.uav.get(), sigmaNormal.uav.get(), sigmaMotion.uav.get(), sigmaPenumbra.uav.get() };
		context->CSSetConstantBuffers(0, 1, cbs);
		context->CSSetShaderResources(0, 2, srvs);
		context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
		context->CSSetShader(prep, nullptr, 0);
		context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
		ID3D11ShaderResourceView* nullSrvs[2]{};
		ID3D11UnorderedAccessView* nullUavs[4]{};
		context->CSSetShaderResources(0, 2, nullSrvs);
		context->CSSetUnorderedAccessViews(0, 4, nullUavs, nullptr);
	}

	D3D11_TEXTURE2D_DESC desc{};
	sigmaOut.texture->GetDesc(&desc);
	nrd::CommonSettings common{};
	const auto& fb = *UpscalingCamera::GetWorldCamera().frameBuffer;  // (54o) the world camera (UpscalingCamera)
	const Matrix viewMat = fb.GetCameraView().Transpose();
	const Matrix projMat = fb.GetCameraProj().Transpose();
	const float3 cameraWorldPos = float3(fb.GetCameraPosAdjust());
	const DirectX::XMMATRIX translationMat = DirectX::XMMatrixTranslation(-cameraWorldPos.x, -cameraWorldPos.y, -cameraWorldPos.z);
	const Matrix worldToView = DirectX::XMMatrixMultiply(translationMat, viewMat);
	std::memcpy(common.viewToClipMatrix, &projMat, sizeof(float) * 16);
	std::memcpy(common.worldToViewMatrix, &worldToView, sizeof(float) * 16);
	const bool restart = !sigmaHistoryValid;
	Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kSun, restart);  // (stage C, C4)
	std::memcpy(common.viewToClipMatrixPrev, restart ? static_cast<const void*>(&projMat) : sigmaPrevProj, sizeof(float) * 16);
	std::memcpy(common.worldToViewMatrixPrev, restart ? static_cast<const void*>(&worldToView) : sigmaPrevWorldToView, sizeof(float) * 16);
	const auto jitter = globals::features::upscaling.jitter;
	common.cameraJitter[0] = jitter.x;
	common.cameraJitter[1] = jitter.y;
	common.cameraJitterPrev[0] = restart ? jitter.x : sigmaPrevJitter[0];
	common.cameraJitterPrev[1] = restart ? jitter.y : sigmaPrevJitter[1];
	common.motionVectorScale[0] = 1.0f;
	common.motionVectorScale[1] = 1.0f;
	common.motionVectorScale[2] = 0.0f;
	common.isMotionVectorInWorldSpace = false;
	common.resourceSize[0] = common.resourceSizePrev[0] = static_cast<std::uint16_t>(desc.Width);
	common.resourceSize[1] = common.resourceSizePrev[1] = static_cast<std::uint16_t>(desc.Height);
	common.rectSize[0] = static_cast<std::uint16_t>(width);
	common.rectSize[1] = static_cast<std::uint16_t>(height);
	common.rectSizePrev[0] = restart ? common.rectSize[0] : sigmaPrevRect[0];
	common.rectSizePrev[1] = restart ? common.rectSize[1] : sigmaPrevRect[1];
	common.frameIndex = sigmaFrame++;
	common.denoisingRange = 1e6f;
	common.accumulationMode = restart ? nrd::AccumulationMode::CLEAR_AND_RESTART : nrd::AccumulationMode::CONTINUE;
	sigma->SetCommonSettings(common);

	nrd::SigmaSettings sigmaSettings{};
	sigmaSettings.lightDirection[0] = a_toSun[0];
	sigmaSettings.lightDirection[1] = a_toSun[1];
	sigmaSettings.lightDirection[2] = a_toSun[2];
	sigmaSettings.planeDistanceSensitivity = 0.02f;
	sigmaSettings.maxStabilizedFrameNum = static_cast<std::uint32_t>(std::clamp(settings.SigmaStabilizedFrames, 0, 5));
	sigma->SetDenoiserSettings(&sigmaSettings);

	sigma->SetNamedSRV(nrd::ResourceType::IN_VIEWZ, sigmaViewZ.srv.get());
	sigma->SetNamedSRV(nrd::ResourceType::IN_NORMAL_ROUGHNESS, sigmaNormal.srv.get());
	sigma->SetNamedSRV(nrd::ResourceType::IN_MV, sigmaMotion.srv.get());
	sigma->SetNamedSRV(nrd::ResourceType::IN_PENUMBRA, sigmaPenumbra.srv.get());
	sigma->SetNamedSRV(nrd::ResourceType::OUT_SHADOW_TRANSLUCENCY, sigmaOut.srv.get());  // its history
	sigma->SetNamedUAV(nrd::ResourceType::OUT_SHADOW_TRANSLUCENCY, sigmaOut.uav.get());
	if (sunCapture.Wants()) [[unlikely]]  // (50i) Capture Sun Shadow (SIGMA) Frames: the inputs (the output after the dispatch)
		CaptureSigmaDispatch(common, sigmaSettings);
	const bool ok = sigma->Dispatch();
	if (sunCapture.Wants()) [[unlikely]]
		sunCapture.AfterDispatch();
	ID3D11Buffer* cbs[1] = { combineCB->CB() };
	context->CSSetConstantBuffers(0, 1, cbs);  // NRD bound its own
	std::memcpy(sigmaPrevProj, &projMat, sizeof(sigmaPrevProj));
	std::memcpy(sigmaPrevWorldToView, &worldToView, sizeof(sigmaPrevWorldToView));
	sigmaPrevJitter[0] = jitter.x;
	sigmaPrevJitter[1] = jitter.y;
	sigmaPrevRect[0] = common.rectSize[0];
	sigmaPrevRect[1] = common.rectSize[1];
	sigmaHistoryValid = ok;
	return ok;
}

namespace
{
	/// (46q) Size Buffers to Render Resolution: the work textures (MaskTemp, DebugColor, the shared DepthMask / Visibility, the
	/// denoisers sized from MaskTemp) at the upscaler's render size instead of the shadow mask's. Every pass is pixel-indexed over
	/// min(render size, this size); the combine copies that box into the full-size mask.
	void ShrinkToRenderAlloc(D3D11_TEXTURE2D_DESC& a_desc)
	{
		const auto [w, h] = globals::features::upscaling.GetRenderAllocSize(false);
		a_desc.Width = std::min<UINT>(a_desc.Width, w);
		a_desc.Height = std::min<UINT>(a_desc.Height, h);
	}
}

bool RayTracing::EnsureD3D11Resources(const D3D11_TEXTURE2D_DESC& a_maskDesc, bool a_maskTemp)
{
	// (47n) The size is tracked on its own (maskDescValid): MaskTemp is the sun's (and the interiors' mask channels'); with the sun
	// "Off" outdoors it is not made (and released after a calm period, ReleaseSunOnlyResources).
	const bool same = maskDescValid && a_maskDesc.Width == maskDesc.Width && a_maskDesc.Height == maskDesc.Height && a_maskDesc.Format == maskDesc.Format;
	if (same && (maskTemp || !a_maskTemp)) {
		EnsureDebugColor();  // (46q)
		return true;
	}
	if (!same)
		ReleaseD3D11Resources();

	DXGI_FORMAT uavFormat = a_maskDesc.Format;
	if (uavFormat == DXGI_FORMAT_R8G8B8A8_TYPELESS)
		uavFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
	if (uavFormat != DXGI_FORMAT_R8G8B8A8_UNORM && uavFormat != DXGI_FORMAT_B8G8R8A8_UNORM && uavFormat != DXGI_FORMAT_R16G16B16A16_FLOAT &&
		uavFormat != DXGI_FORMAT_R10G10B10A2_UNORM) {
		Disable(Status::Unavailable, std::format("unexpected shadow mask format {}", static_cast<int>(a_maskDesc.Format)));
		return false;
	}
	maskDesc = a_maskDesc;
	maskDescValid = true;
	if (!a_maskTemp) {
		EnsureDebugColor();
		return true;
	}

	auto* device = globals::d3d::device;
	D3D11_TEXTURE2D_DESC desc = a_maskDesc;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.SampleDesc = { 1, 0 };
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = 0;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = uavFormat;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, maskTemp.put())) ||
		FAILED(device->CreateUnorderedAccessView(maskTemp.get(), &uavDesc, maskTempUAV.put()))) {
		Disable(Status::Unavailable, "could not create the shadow mask work texture");
		return false;
	}
	Util::SetResourceName(maskTemp.get(), "RayTracing MaskTemp");

	maskTempBytes = static_cast<std::uint64_t>(desc.Width) * desc.Height * 4;
	d3d11Bytes += maskTempBytes;
	sunOffReleased = false;
	// (46q) The debug texture: only while a debug view is on (Size Buffers to Render Resolution, always since 47m); a failure
	// to make it is not fatal (the debug view then shows nothing).
	EnsureDebugColor();
	return true;
}

bool RayTracing::EnsureMaskTempNow()
{
	// (S3.3 review SF3) RunFrame's sizing (the shadow mask render target, Size Buffers to Render Resolution), so the top-up can make SIGMA
	// before the first world frame. A later size change remakes both on that frame, as before.
	if (maskTemp)
		return true;
	auto* renderer = globals::game::renderer;
	if (!renderer)
		return false;
	auto& mask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];
	if (!mask.texture)
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	mask.texture->GetDesc(&desc);
	ShrinkToRenderAlloc(desc);
	return EnsureD3D11Resources(desc, true) && maskTemp;
}

bool RayTracing::EnsureDebugColor()
{
	const bool wanted = debugView != DebugView::Off || aoDebugView != AODebugView::Off || reflectDebugView != ReflectDebugView::Off;
	if (!wanted) {
		if (debugColor) {
			d3d11Bytes -= std::min<std::uint64_t>(d3d11Bytes, static_cast<std::uint64_t>(maskDesc.Width) * maskDesc.Height * 4);
			debugColor = nullptr;
			debugColorUAV = nullptr;
			debugColorSRV = nullptr;
		}
		return true;
	}
	if (debugColor || !maskDescValid)
		return debugColor != nullptr;
	// (47n) From the tracked size (MaskTemp may be absent with the sun "Off").
	D3D11_TEXTURE2D_DESC debugDesc = maskDesc;
	debugDesc.MipLevels = 1;
	debugDesc.ArraySize = 1;
	debugDesc.SampleDesc = { 1, 0 };
	debugDesc.Usage = D3D11_USAGE_DEFAULT;
	debugDesc.CPUAccessFlags = 0;
	debugDesc.MiscFlags = 0;
	debugDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	debugDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
	// Into locals first: a failure leaves no half-made texture behind (the debug views then draw nothing).
	winrt::com_ptr<ID3D11Texture2D> texture;
	winrt::com_ptr<ID3D11UnorderedAccessView> uav;
	winrt::com_ptr<ID3D11ShaderResourceView> srv;
	auto* device = globals::d3d::device;
	if (!device || FAILED(device->CreateTexture2D(&debugDesc, nullptr, texture.put())) || FAILED(device->CreateUnorderedAccessView(texture.get(), nullptr, uav.put())) ||
		FAILED(device->CreateShaderResourceView(texture.get(), nullptr, srv.put()))) {
		logger::warn("[RayTracing] Could not create the debug texture; debug views draw nothing");
		return false;
	}
	Util::SetResourceName(texture.get(), "RayTracing DebugColor");
	debugColor = texture;
	debugColorUAV = uav;
	debugColorSRV = srv;
	d3d11Bytes += static_cast<std::uint64_t>(debugDesc.Width) * debugDesc.Height * 4;
	return true;
}

// ---------------------------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------------------------

// (49b) Hitch fix E: the backend's per-frame switch (before the early prep records any build). (49c) B removed.
void RayTracing::UpdateHitchState()
{
	if (!backend.IsReady())
		return;
	backend.SetAlphaPrealloc(ReserveOn());
}

void RayTracing::LatchFrame()
{
	UpdateHitchState();  // (49b)
	// Decided before the engine draws the sun cascades. The covered casters leave the cascades
	// only while the trace ran last frame (so it is running), and never while the disagreement view
	// compares against a complete shadow map.
	// (45e) Also only when this frame's trace is certain to run: a D3D12 command context is free
	// now (it stays free until the trace is recorded), the scene has built cells, and the sky /
	// exterior conditions RunFrame checks hold. Otherwise the shadow map keeps every caster and a
	// frame that cannot trace falls back to it cleanly.
	// (46b) Until this frame's trace: no point-light result for the pixel shaders (passes before the prepass, e.g.
	// reflections, see last frame's Light Limit Fix tags; with t40 / t41 null they take the old path).
	UnbindPointLights();
	// (46c) Stop Engine Shadow Maps (interiors): the spot / omni shadow lights RT handled last frame are not drawn
	// into shadow maps this frame -- only when this frame's interior trace is as certain as the sun's is below (a
	// free D3D12 context, the interior captured, last frame traced indoors). Their mask channels are written by RT
	// after the trace (or with the fallback, should it not run after all).
	skippedMaps.clear();
	skippedLights.clear();
	restoredThisFrame = 0;  // (47w)
	UpdateCoverage();       // (47w) the newest read-back's coverage counts decide which maps may be skipped this frame
	skipLatched =RtWanted() && PointLightsOn() && InteriorsOn() &&
	              settings.PointLightsSkipShadowMaps && hooksInstalled && status == Status::Active && phase == Phase::Play && !loadingOpen.load() &&
	              interiorTracedLastFrame && Util::IsInterior() && backend.HasFreeContext() && scene.HasCoverage() && !skipCandidates.empty();
	auto* sky = globals::game::sky;
	// (45k) Not during a loading screen or the warm-up after it (nor while the RT result still fades in).
	const bool active = RtWanted() && SunOn() && status == Status::Active && phase == Phase::Play && fade >= 1.0f &&
	                    debugView != DebugView::Disagreement && !Util::IsInterior() && sky && sky->mode.get() == RE::Sky::Mode::kFull &&
	                    backend.HasFreeContext() && scene.HasCoverage();
	// (45f) Watch for big casters the scene lacks while Ray Tracing runs (also when nothing is left out).
	const bool watch = RtWanted() && SunOn() && status == Status::Active;
	RayTracingCasterFilter::SetOptions(keptGroupDraws, keptLostDrawFix);  // (perf-keptgroup) Sun Shadows > Diagnostics > RT Casters in the Game's Sun Shadow Map
	RayTracingCasterFilter::Latch(active, filterRect, watch, settings.KeepBuildingsInSunMap, settings.KeepCharactersInSunMap);  // (47z) keep: Keep Buildings in the Game's Sun Shadow Map; (53w) and the characters
	filterLatched = RayTracingCasterFilter::IsLatched();
	RunEarlyPrep();
}

void RayTracing::RunEarlyPrep()
{
	// (45n) Early Prep: this frame's characters (bones, captures) and the D3D12 builds / skinning go out now,
	// before the game draws its shadow maps, instead of after the depth prepass. Same frame, same data (the
	// game's update is finished; rendering does not move bones), so nothing becomes stale; only the TLAS and
	// the trace are left for Prepass. Nothing waits. Whenever a condition fails (loading screens, the warm-up after
	// them, no exterior sky) Prepass does all of it later in the frame (the fallback).
	// (46p) Per-frame backend switches: Keep Our GPU Memory Resident (Upscaling > Save GPU Memory).
	if (backend.IsReady()) {
		backend.SetResidencyHigh(true);  // fixed (47m): Keep Our GPU Memory Resident
	}
	earlyThisFrame = false;
	charactersUpdatedEarly = false;
	earlyCpuMs = 0.0f;
	earlyCharactersMs = 0.0f;
	if (backend.IsReady() && beginFrameIndex != globals::state->frameCount) {
		beginFrameIndex = globals::state->frameCount;
		backend.BeginFrame();  // (46g) per-frame pool / Early Prep counters
	}
	if (backend.IsReady() && backend.HasPrepared())
		backend.AbandonPrepared();  // a frame that never reached its Prepass
	auto* sky = globals::game::sky;
	// (47j) Early RT Prep Indoors: in an interior traced by Ray Tracing (its own interior frame), once the interior is in the scene
	// with its captured box (the characters are taken within that box, as RunInteriorFrame does). Always since 47m.
	const bool interior = Util::IsInterior();
	float interiorRect[4]{};
	const bool earlyIndoors = interior && InteriorWanted() && scene.HasCoverage() && scene.GetInteriorRect(interiorRect);
	if (!RtWanted() || status != Status::Active || phase != Phase::Play || loadingOpen.load() || !backend.IsReady() ||
		(interior ? !earlyIndoors : (!sky || sky->mode.get() != RE::Sky::Mode::kFull)) || !backend.HasFreeContext())
		return;
	const std::int64_t start = Qpc();
	try {
		skinDraws.clear();
		skinBones.clear();
		if (settings.Characters && backend.SkinAvailable()) {
			float world[4];
			characters.SetRelevance(interior ? nullptr : CurrentRelevance());  // (47u)
			if (interior)
				characters.Update(backend, interiorRect, blackScreen ? 6.0 : 1.0, blackScreen ? 32u : 6u);
			else if (scene.GetLoadedRect(world, false))
				characters.Update(backend, world, blackScreen ? 6.0 : 1.0, blackScreen ? 32u : 6u);
			characters.CollectDraws(skinDraws, skinBones);
			charactersUpdatedEarly = true;
		}
		earlyCharactersMs = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
		RayTracingRT::FrameInput input;
		input.buildTriangleBudget = kBuildBudget;
		input.skinDraws = &skinDraws;
		input.skinBones = &skinBones;
		// (46g) Leftovers in the black screen get the larger budgets (nothing visible yet).
		input.buildCpuMs = blackScreen ? kBlackBuildCpuMs : 0.0f;
		input.skinUploadCpuMs = blackScreen ? kBlackSkinUploadCpuMs : 0.0f;
		backend.SetAlphaSourcesKept(FamilyRuns(Family::kFoliage));  // (D9-55) views of large alpha sources only while Foliage (R7) runs
		input.alphaRules = AlphaRuleInput();  // (R3 / R4; R7 world cut-outs and fur)
		FillWind(input);  // (47l)
		earlyThisFrame = backend.PrepareFrame(input);
		if (!earlyThisFrame && backend.HasFailed())
			Disable(Status::Failed, backend.LastError());
	} catch (const std::exception& e) {
		Disable(Status::Failed, std::format("exception: {}", e.what()));
	}
	earlyCpuMs = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
}

bool RayTracing::ComputeRects(float o_traceRect[4], float o_coreRect[4], double a_camX, double a_camY)
{
	float world[4];
	if (!scene.GetLoadedRect(world, true))
		return false;
	o_traceRect[0] = static_cast<float>(world[0] - a_camX);
	o_traceRect[1] = static_cast<float>(world[1] - a_camY);
	o_traceRect[2] = static_cast<float>(world[2] - a_camX);
	o_traceRect[3] = static_cast<float>(world[3] - a_camY);
	// Casters fully inside this world rect leave the cascades (CasterFilter): it stops short of the
	// hand-off band, so the band, where the shadow map still counts, keeps their shadow-map shadow.
	// (45e) Without the retiring cells: the next frame's trace rect still holds every cell that is
	// captured now (cells leave only through "retiring", which is traced for one more frame), so
	// the cascades never leave out a caster the next trace would fade out in its band.
	float core[4];
	if (!scene.GetLoadedRect(core, false)) {
		o_coreRect[0] = o_coreRect[1] = FLT_MAX;
		o_coreRect[2] = o_coreRect[3] = -FLT_MAX;
		return true;
	}
	const float inset = kHandOffBand + 256.0f;
	o_coreRect[0] = core[0] + inset;
	o_coreRect[1] = core[1] + inset;
	o_coreRect[2] = core[2] - inset;
	o_coreRect[3] = core[3] - inset;
	return true;
}

void RayTracing::Prepass()
{
	if (lightRecSnapshot) {
		// (S3.1b C12) A standalone snapshot records one Select; it closes at this frame start (B8: after that frame's mirror record). (B8.N3)
		// Its section says whether a selection was recorded.
		lightRecSnapshot = false;
		RayTracingLightRec::End(&pointSelector);
		const auto frames = RayTracingLightRec::Frames();
		const auto error = RayTracingLightRec::Error();
		if (frames > 0 && error.empty())
			sceneSnapshot.Section("lightrec", true, {}, json{ { "note", "lightrec\\ (this frame's point-light selection: header, start blob, one frame, mirror, end blob; outside the manifest)" }, { "bytes", RayTracingLightRec::Bytes() } });
		else
			sceneSnapshot.Section("lightrec", false, !error.empty() ? "lightrec: " + error : std::string("no point-light selection ran in the snapshot frame"));
	}
	PairFrameStart();  // (54c) Capture Fidelity Pair: its phases (reads last frame's activeThisFrame; fires the pair's snapshot before SnapshotFrameStart)
	if (flightRecorderOn || flightRecorderStarted) [[unlikely]]
		FlightRecordFrame();  // (54e) the last frame's record (before this frame resets its flags)
	LogDenoiseRoutes();  // (S3.2 SF2) last frame's denoise routes: one log line per transition (never per frame)
	flightLatch = {};  // (54f) this frame's trace fills it again (all zero = nothing traced)
	if (!selfTestDone || selfTestRequested || selfTestReport.lazyPending) [[unlikely]]
		RunSelfTestIfDue();  // (54e) the device self-test: once, then only on the menu button
	activeThisFrame = false;
	SnapshotFrameStart();  // (54b) Capture Scene Snapshot: fires here (before Light Limit Fix gathers its lights), finishes the files
	combinedThisFrame = false;
	sunMaskWrittenThisFrame = false;  // (47h)
	bodyMarkThisFrame = false;        // (53r) set by this frame's PreparePointLights
	pending.active = false;
	frameStart = Qpc();
	SyncRRRoute();  // (53ad) the global RR route, before this frame's denoiser choices
	RecordMotionFrame();  // (50f) the matrices of this frame's motion vectors (next frame's moving test)
	UpdateHitchState();  // (49b)
	// (46n) A step of the cell-event preparation faulted behind the loading screen: off here, on the world's frame.
	if (!cellEventFault.empty() && status != Status::Failed && status != Status::Unavailable)
		Disable(Status::Failed, std::exchange(cellEventFault, {}));
	// (46b) Point lights: nothing published until this frame's trace is submitted; the history only follows
	// a frame that was denoised.
	pointSelector.Publish(false);
	pointThisFrame = false;
	visCountedThisFrame = false;  // (S3.1a C3)
	pointK = 0;
	beamOpeningThisFrame = false;  // (53am)
	pointWideThisFrame = false;  // (48a)
	pointExtraThisFrame = false;  // (48c)
	pointRemThisFrame = false;  // (50n)
	waterTraced = false;  // (47i)
	waterLodSkip = false;  // (47l) set again by this frame's point-light preparation
	pointCpuMs = 0.0f;
	// (50f) Also after a frame whose prepared point trace could not go out (no free context, a failed submission): nothing of the history
	// was touched and no FinishFrame moved prevViewProj, so it reprojects from its own camera (pointSkippedTrace; the slot motion of that
	// frame's selection is carried, CarrySkippedMotion). Any other frame without a denoise ends it as before.
	SyncHistoryRuleShaders();  // (stage C) the RTAO filter / resolve build for the History Reset switch
	ApplyViewHistoryReset();  // (stage C, C3) before the point rule below, so a reset also ends the motion carry
	pointHistoryValid = pointHistoryValid && (pointDenoised || pointSkippedTrace);
	if (!pointHistoryValid)
		pointMotionCarryOn = false;
	pointSkippedTrace = false;
	pointDenoised = false;
	pointHistoryUsed = false;
	pointEarlySkin = false;
	// (50f) A frame that wanted point lights after a denoised one counts as "not traced" unless a later step names its reason.
	pointDrop = RtWanted() && PointLightsOn() && pointGoodLast ? kPLDropNotTraced : kPLDropNotRunning;
	UnbindPointLights();
	// (46c) This frame's shadow maps are drawn: the latch ends here (skippedMaps stays for this frame's mask write).
	skipLatched = false;
	interiorThisFrame = false;
	interiorTracedLastFrame = false;  // set again by this frame's interior trace (FinishFrame)
	skipCandidates.clear();           // likewise (the lights it handled: next frame's shadow maps may skip them)
	skipEntries.clear();              // (46e) their cones (copied into skippedMaps by SkipShadowMap already)
	pointMaskDone = false;
	maskChannelsWritten = 0;
	skippedLastFrame = static_cast<std::uint32_t>(skippedMaps.size());
	restoredLastFrame = restoredThisFrame;  // (47w)
	// (46f) RTAO: nothing for the AO consumers until this frame's trace carries it.
	aoThisFrame = false;
	aoInteriorThisFrame = false;  // (46h)
	aoModeThisFrame = -1;
	aoComposedLastFrame = aoComposited;  // the F7 row is written before this frame's AO pass (ReportFrame)
	aoComposited = false;
	aoDebugDrawn = false;
	reflectDebugDrawn = false;  // (48a)
	// (53k) One Frame Late: the record that went out last frame and the camera it was traced with (reprojected at RunFrame's start).
	lateRecordPrev = reflectThisFrame && reflectRecordCam.valid && reflectRecordCam.frame + 1 == globals::state->frameCount ? reflectRecordCam : RecordCamera{};
	lateValidThisFrame = false;
	lateUsedThisFrame = false;
	missMaskUsedThisFrame = false;
	reflectThisFrame = false;   // (48d)
	reflectGapFillUsedLastFrame = reflectGapFillUsed;
	reflectGapFillUsed = false;
	shadeLastFrame = shadeThisFrame;  // (48g)
	shadeThisFrame = false;
	aoCpuMs = 0.0f;
	// (45n) Whatever path this Prepass takes: an Early Prep context that the trace did not use is released
	// (D3D12 signal only), and the frame-start flags end with this frame.
	struct EarlyPrepEnd
	{
		RayTracing* rt;
		~EarlyPrepEnd()
		{
			if (rt->backend.IsReady() && rt->backend.HasPrepared())
				rt->backend.AbandonPrepared();
			rt->earlyThisFrame = false;
			rt->charactersUpdatedEarly = false;
		}
	} earlyPrepEnd{ this };
	// (46c) A light whose shadow map was left out this frame always gets its mask channel written: by this frame's
	// trace, or (no trace after all: error, switch-off) with the unshadowed fallback -- never the stale shadow map.
	struct SkippedMapsEnd
	{
		RayTracing* rt;
		~SkippedMapsEnd()
		{
			if (!rt->pending.active && !rt->skippedMaps.empty() && !rt->pointMaskDone)
				rt->WritePointMask(false);
		}
	} skippedMapsEnd{ this };

	// (46k) The world is rendered this frame (the loading pump stays idle), on this thread.
	lastPrepassFrame = globals::state->frameCount;
	pumpThisFrame = false;
	if (const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId()); thread != renderThreadId.load()) {
		if (renderThreadId.load() != 0)
			logger::info("[RayTracing] The world is rendered on thread {} (was {})", thread, renderThreadId.load());
		renderThreadId.store(thread);
	}

	if (!RtWanted() || status == Status::Unavailable || status == Status::Failed) {
		pointGoodLast = false;  // (50f) no point-light outcome on these frames (ReportFrame does not run)
		pointDropRun = 0;
	}
	if (pairRestartThisFrame) {
		// (54c) Capture Fidelity Pair: this frame takes the switch-off path and stops the Backend; the next frame starts it again, recorded.
		pairRestartThisFrame = false;
		if (sssClaimed)
			globals::features::screenSpaceShadows.DrawDeferred(nullptr, 0.0f, 0.0f, 0.0f);
		sssClaimed = false;
		PairRestart();
		return;
	}
	if (!RtWanted()) {  // (47n) also with sun, point lights and RTAO all "Off"
		if (sssClaimed)
			globals::features::screenSpaceShadows.DrawDeferred(nullptr, 0.0f, 0.0f, 0.0f);
		sssClaimed = false;
		SwitchedOffFrame();
		return;
	}
	if (status == Status::Unavailable || status == Status::Failed) {
		scene.Housekeeping();
		if (sssClaimed)
			globals::features::screenSpaceShadows.DrawDeferred(nullptr, 0.0f, 0.0f, 0.0f);
		sssClaimed = false;
		return;
	}

	if (backend.IsReady() && beginFrameIndex != globals::state->frameCount) {
		beginFrameIndex = globals::state->frameCount;  // (46g) no Early Prep call this frame (loading screens)
		backend.BeginFrame();
	}
	cpuLast = {};
	UpdatePhase();
	DrainTransitionEvents();  // (46k)
	// (46g) Pools grow on the render thread only while nothing is visible.
	if (backend.IsReady())
		backend.SetTransition(phase == Phase::Loading || phase == Phase::Black || blackScreen);
	scene.SetInteriorEnabled(InteriorWanted());  // (46c) also behind loading screens: an interior is captured there
	PrepassFrame();
}

void RayTracing::SwitchedOffFrame()
{
	{
		phase = Phase::Play;
		fade = 1.0f;
		// (46g) No transition hold while off (the scene is released anyway).
		handedOff = true;
		inTransition = false;
		lateHold = false;
		blackScreen = false;
		scene.SetHold(false);
		scene.SetTransition(false);
		if (backend.IsReady()) {
			backend.WaitForTrace();  // (45l) a deferred wait left over (GPU-side only)
			backend.WaitForAO();     // (46f) likewise the second fence
			backend.WaitForReflections();  // (48d) and the third
		}
		if (status != Status::Off) {
			// Switched off: the scene goes (BLASes retire on the GPU's schedule); the device stays.
			// (46b) The point lights' textures too. (46f) And RTAO's.
			pointSelector.Clear();
			pointR6.Clear();  // (R6)
			RayTracingSelectorMirror::Clear();  // (S3.1a C7) TEMPORARY
			ReleasePointDenoiser();
			ReleaseAOFilter();
			if (backend.IsReady()) {
				backend.ReleasePointResources();
				backend.ReleaseAOResources();
			}
			RayTracingCasterFilter::Clear();
			characters.ReleaseAll(backend);  // (45i)
			if (backend.IsReady()) {
				scene.ReleaseAll(backend);
				backend.OnSwitchedOff();  // (46i) clean pools for the next switch-on (see GpuArena::lastAskQpc)
			}
			// (46p) Save GPU Memory (always, 47m): the shadow-mask work textures, the denoisers, the shared textures, scratch and
			// the TLAS go too (made again on the next switch-on; D3D12 ones behind the fence).
			ReleaseD3D11Resources();
			if (backend.IsReady())
				backend.ReleaseIdleResources();
			// (46i) Switching on again starts like a fresh entry: the interior's entry time, the stuck-state diagnostic.
			interiorCell = nullptr;
			interiorReadyPending = false;
			interiorSceneLogPending = false;
			waitingSinceQpc = 0;
			waitingLogged = false;
			status = Status::Off;
			statusReason.clear();
			lastTlasLog = 0;
			// (47p) No stale averages on the page, the overlay or in F12 while off (they were the last ones before the switch-off).
			cpuLast = {};
			cpuSmoothed = {};
			cpuWorst = {};
			lastCpuMs = 0.0f;
			if (backend.IsReady())
				backend.ResetGpuReadings();
			logger::info("[RayTracing] Switched off");
		}
		scene.Housekeeping();  // (45j) engine objects of the released scene, a bounded number per frame
		// Switching back on is a fresh attempt (also after a failure), never a silent "Starting".
		backendTried = false;
		if (backend.IsReady()) {
			backend.Tick();
			if (backend.AlphaIdle())
				backend.ReleaseAlphaResources();  // (45h) once the GPU is done with the released scene
			backend.SetMaterialsEnabled(false);  // (48f) the released scene's materials and attributes go
			ReleaseShadeResources();  // (48g)
			backend.MaterialHousekeeping(globals::state->frameCount);
			if (backend.SkinIdle())
				backend.ReleaseSkinResources();  // (45i)
		}
		traceSample = {};
		activeNoBlasSince = 0;
		activeNoBlasLogged = false;
		// (46k) Queued fully-loaded cells are of no use while off.
		std::scoped_lock lock(eventsMutex);
		cellEvents.clear();
	}
}

void RayTracing::PrepassFrame()
{
	try {
		if ((phase == Phase::Loading || phase == Phase::Black || (phase == Phase::WarmUp && !handedOff)) && backend.IsReady()) {
			// (45k) Behind the loading screen: capture and build with a large budget, trace nothing. (46g) Also the black
			// screen after it and the visible frames before the hand-off (TransitionFrame).
			TransitionFrame();
		} else {
			RunFrame();
		}
		// (45e) Captures that left the scene this frame go only now, after the trace was submitted.
		if (backend.IsReady()) {
			const std::int64_t endStart = Qpc();
			scene.EndFrame(backend);
			characters.EndFrame(backend);  // (45i)
			cpuLast.endFrame = static_cast<float>(static_cast<double>(Qpc() - endStart) * QpcMs());
		}
	} catch (const std::exception& e) {
		Disable(Status::Failed, std::format("exception: {}", e.what()));
	}
	if (pending.active) {
		// (45l) The rest after every other feature's prepass (FinishPrepass).
		prepassCpuMs = static_cast<float>(static_cast<double>(Qpc() - frameStart) * QpcMs());
		return;
	}
	// (45k) Screen Space Shadows claimed but not drawn by the trace (nothing traced this frame): the
	// normal ray march, without the caster mask.
	if (sssClaimed)
		globals::features::screenSpaceShadows.DrawDeferred(nullptr, 0.0f, 0.0f, 0.0f);
	sssClaimed = false;
	lastCpuMs = static_cast<float>(static_cast<double>(Qpc() - frameStart) * QpcMs());
	ReportFrame();
}

void RayTracing::Reset()
{
	// (46k) Present hook, once per presented frame, before the real Present (State::Reset; frameCount is still this frame's).
	RegisterEventSinks();
	MaybeLogTransitionEvents();
	PrewarmReflectionShaders();  // (48e) also at the main menu and behind loading screens
	CountAsyncLate();  // (S3.3 C6) the first world frame after a loading screen: async reflection shaders not ready yet
	{
		std::int64_t openQpc = 0;
		{
			std::scoped_lock lock(eventsMutex);
			openQpc = events.loadingOpen;
		}
		if (openQpc != pumpOpenSeen) {
			// A new loading screen: the pump's counters are this transition's.
			pumpOpenSeen = openQpc;
			pumpFrames = pumpForeignFrames = pumpMidTeleport = 0;
			pumpCpuTotalMs = 0.0;
		}
	}
	if (lastPrepassFrame == globals::state->frameCount || !loadingOpen.load())
		return;  // the world was rendered this frame (Prepass did its work), or no loading screen is up
	// A presented frame without a world render behind a loading screen. Scene-graph access only on the thread that renders
	// the world (the main thread in SE), never in the middle of the teleport.
	const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId());
	if (renderThreadId.load() == 0 || thread != renderThreadId.load()) {
		++pumpForeignFrames;
		if (!pumpForeignLogged) {
			pumpForeignLogged = true;
			logger::warn("[RayTracing] The loading screen is presented on thread {}, the world on thread {}: the loading pump does not run there", thread,
				renderThreadId.load());
		}
		// (49c) This is the loading-screen thread: while "Prepare When Arriving" holds the main thread, it makes the D3D11 copies.
		if (arrivalActive.load())
			arrivalPresents.fetch_add(1, std::memory_order_relaxed);
		LoadingThreadWork();
		return;
	}
	if (!RtWanted()) {
		if (status != Status::Off)
			SwitchedOffFrame();  // (46k) switched off behind the loading screen: the same clean reset as on a world frame
		return;
	}
	if (status == Status::Unavailable || status == Status::Failed)
		return;
	{
		std::scoped_lock lock(eventsMutex);
		if (events.teleportPre != 0 && events.teleportPre > events.teleportFinish) {
			++pumpMidTeleport;
			return;
		}
	}
	// (S3.3 C6) Once per loading screen, on its first pump frame: the shader prewarm's top-up (settings changed since the last one, G-h) and
	// the SIGMA instance when the sun reaches SIGMA (G-a). May lengthen this loading screen after a cache miss (load work goes into loading).
	// (54g) Unless a main-thread event of this loading screen ran it already (MainThreadTopUp); a SIGMA instance it left is made here.
	if (prewarmTopUpSeen != pumpOpenSeen) {
		prewarmTopUpSeen = pumpOpenSeen;
		TopUpPrewarm(TopUpFrom::kPumpFrame);
	} else if (prewarmSigmaPending)
		TopUpSigma();
	LoadingPump();
}

void RayTracing::LoadingPump()
{
	// (46k) Behind the loading screen: the destination's cells (as they finish loading), their BLASes, its characters and the
	// pools / scratch / TLAS, within LoadingPumpMs of CPU per frame. D3D12 only: no D3D11 pass, nothing traced, nothing waits.
	const std::int64_t start = Qpc();
	activeThisFrame = false;
	combinedThisFrame = false;
	sunMaskWrittenThisFrame = false;  // (47h)
	pending.active = false;
	flightLatch = {};  // (54f) nothing is traced behind a loading screen: the record after it must not show the last frame before it
	flightWords = {};
	// (46p) Per-frame backend switches: Keep Our GPU Memory Resident (Upscaling > Save GPU Memory).
	if (backend.IsReady()) {
		backend.SetResidencyHigh(true);  // fixed (47m): Keep Our GPU Memory Resident
	}
	earlyThisFrame = false;
	charactersUpdatedEarly = false;
	earlyCpuMs = 0.0f;
	earlyCharactersMs = 0.0f;
	if (!EnsureBackend())
		return;
	if (status != Status::Waiting) {
		status = Status::Waiting;
		statusReason = "preparing behind the loading screen";
	}
	if (beginFrameIndex != globals::state->frameCount) {
		beginFrameIndex = globals::state->frameCount;
		backend.BeginFrame();
	}
	if (backend.HasPrepared())
		backend.AbandonPrepared();
	cpuLast = {};
	try {
		// The per-kind choices first (as RunFrame): a scene captured here with another configuration would be captured again.
		UpdateAlphaCasters();
		UpdateCharacters();
		UpdatePointLights();
		UpdateAO();
		UpdatePhase();
		DrainTransitionEvents();
		backend.SetTransition(true);
		scene.SetInteriorEnabled(InteriorWanted());
		inLoadingPump = true;  // (48f) no D3D11 work from here
		TransitionFrame();
		inLoadingPump = false;
		const std::int64_t endStart = Qpc();
		scene.EndFrame(backend);
		characters.EndFrame(backend);
		cpuLast.endFrame = static_cast<float>(static_cast<double>(Qpc() - endStart) * QpcMs());
	} catch (const std::exception& e) {
		Disable(Status::Failed, std::format("exception: {}", e.what()));
	}
	inLoadingPump = false;  // (48f) also after an exception
	pumpThisFrame = true;
	pumpCpuMs = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
	++pumpFrames;
	pumpCpuTotalMs += pumpCpuMs;
	lastCpuMs = pumpCpuMs;
	ReportFrame();
}

void RayTracing::FinishPrepass()
{
	if (!pending.active)
		return;
	const std::int64_t start = Qpc();
	try {
		FinishFrame();
	} catch (const std::exception& e) {
		Disable(Status::Failed, std::format("exception: {}", e.what()));
	}
	if (!skippedMaps.empty() && !pointMaskDone)
		WritePointMask(false);  // (46c) see Prepass
	if (sssClaimed)
		globals::features::screenSpaceShadows.DrawDeferred(nullptr, 0.0f, 0.0f, 0.0f);
	sssClaimed = false;
	// The CPU of this frame: Prepass plus this second half (the other features' prepasses in between are theirs).
	lastCpuMs = prepassCpuMs + static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
	ReportFrame();
}

void RayTracing::ReportFrame()
{
	NotePointOutcome();     // (50f) F7 rt_pl_drop_reason, the short drop-out log line
	ReadPointCleanStats();  // (50f) the moving-pixel counts of a few frames ago
	ReadPv2Tel();  // (R9) the G7 counters of a few frames ago
	ReadNaCounter();  // (U1-3) the D3D11 no-answer fills and fall-backs of a few frames ago
	LogCharacterEvents();   // (50p) D1 / D2
	if (pointCapture.Busy()) [[unlikely]] {
		// (50h) Capture Shadow Pipeline Frames: this frame's end (a frame without the denoiser is recorded with its reason), the read-backs.
		const std::uint32_t frame = globals::state->frameCount;
		pointCapture.FrameEnd(frame, PointCaptureFrameState());
		pointCapture.Tick(frame);
	}
	if (sunCapture.Busy()) [[unlikely]] {
		// (50i) Capture Sun Shadow (SIGMA) Frames: a frame without SIGMA is recorded with the reason, the read-backs.
		const std::uint32_t frame = globals::state->frameCount;
		json state;
		state["sigma_this_frame"] = pending.sigma;
		state["sigma_history_valid"] = sigmaHistoryValid;
		state["sun_shadows"] = settings.SunShadows;
		state["denoiser"] = settings.Denoiser;
		state["status"] = static_cast<int>(status);
		sunCapture.FrameEnd(frame, std::move(state));
		sunCapture.Tick(frame);
	}
	const auto& stats = backend.GetStats();
	if (status != loggedStatus) {
		static constexpr const char* kNames[] = { "off", "unavailable", "failed", "paused", "loading the scene", "active" };
		const auto& sc = scene.GetStats();
		logger::info("[RayTracing] {}{}{} (cells {}, {:.2f} M triangles, {} BLAS, {:.0f} MB)", kNames[static_cast<int>(status)],
			statusReason.empty() ? "" : ": ", statusReason, sc.cellsComplete, static_cast<double>(sc.triangles) / 1e6, stats.blasCount,
			static_cast<double>(stats.blasBytes + stats.scratchBytes + stats.tlasBytes) / (1024.0 * 1024.0));
		loggedStatus = status;
	}
	LogStuckWaiting();  // (46i)
	{
		// (46k) "Active" while not a single BLAS exists (46h arrived in Solitude that way: cells without geometry counted as
		// covered while the pools never built the rest): one warning with what the scene and the pools hold.
		const auto& sc = scene.GetStats();
		if (RtWanted() && status == Status::Active && stats.blasCount == 0 && sc.triangles > 0) {
			const std::int64_t now = Qpc();
			if (activeNoBlasSince == 0)
				activeNoBlasSince = now;
			if (!activeNoBlasLogged && static_cast<double>(now - activeNoBlasSince) * QpcMs() > 2000.0) {
				activeNoBlasLogged = true;
				logger::warn("[RayTracing] Active for 2 s without a single BLAS: cells {} tracked, {} complete, {} gathering, {:.2f} M triangles captured; {} BLAS "
							 "queued, {} built so far; hold {}, handed off {}, phase {}; pools: {}",
					sc.cellsTracked, sc.cellsComplete, sc.cellsGathering, static_cast<double>(sc.triangles) / 1e6, backend.QueuedBuilds(), stats.buildsTotal,
					scene.Held(), handedOff, static_cast<int>(phase), backend.IsReady() ? backend.PoolSummary() : std::string("-"));
			}
		} else {
			activeNoBlasSince = 0;
			activeNoBlasLogged = false;
		}
	}
	lastCpuMs += earlyCpuMs;  // (45n) the frame-start part (Early Prep) belongs to this frame too
	TransitionLogFrame(lastCpuMs);  // (46g)
	traceSample.cpuMs = lastCpuMs;
	traceSample.gpuMs = activeThisFrame ? stats.lastGpuMs : -1.0f;
	traceSample.builds = activeThisFrame ? stats.buildsLastFrame : 0;
	traceSample.instances = activeThisFrame ? stats.instancesLastFrame : 0;
	Util::FrameTrace::OnRayTracing(traceSample.gpuMs, traceSample.cpuMs, traceSample.builds);
	PublishCpuSplit();
}

void RayTracing::LogStuckWaiting()
{
	// (46i) On, playing (no loading screen involved), and still nothing traced after 10 s: one line that says what
	// the scene waits for (cells, the build queue, the GPU pools, the hand-off). Logged once per wait.
	if (!RtWanted() || status != Status::Waiting || inTransition || phase != Phase::Play) {
		waitingSinceQpc = 0;
		waitingLogged = false;
		return;
	}
	const std::int64_t now = Qpc();
	if (waitingSinceQpc == 0) {
		waitingSinceQpc = now;
		return;
	}
	const double waitedMs = static_cast<double>(now - waitingSinceQpc) * QpcMs();
	if (waitingLogged || waitedMs < 10000.0)
		return;
	waitingLogged = true;
	const auto& sc = scene.GetStats();
	const auto& st = backend.GetStats();
	logger::warn("[RayTracing] Still loading the scene after {:.0f} s ({}): cells {} tracked, {} gathering, {} complete, {} shapes; {} BLAS built, {} queued, "
				 "{} character shapes waiting; hold {}, handed off {}, interior {}; pools: {}",
		waitedMs / 1000.0, statusReason, sc.cellsTracked, sc.cellsGathering, sc.cellsComplete, sc.shapes, st.blasCount, backend.QueuedBuilds(),
		backend.PendingSkinUploads(), scene.Held(), handedOff, Util::IsInterior(), backend.IsReady() ? backend.PoolSummary() : std::string("-"));
}

void RayTracing::PublishCpuSplit()
{
	// (45j) Where this frame's CPU went: the page (smoothed / worst) and the F7 trace (every frame).
	const auto& times = scene.GetFrameTimes();
	const auto& stats = backend.GetStats();
	cpuLast.total = lastCpuMs;
	cpuLast.scene = times.update;
	cpuLast.instances = times.instances;
	cpuLast.missed = times.missed;
	auto blend = [](float& a_smoothed, float& a_worst, float a_value) {
		a_smoothed = a_smoothed * 0.95f + a_value * 0.05f;
		a_worst = std::max(a_worst, a_value);
	};
	blend(cpuSmoothed.total, cpuWorst.total, cpuLast.total);
	blend(cpuSmoothed.scene, cpuWorst.scene, cpuLast.scene);
	blend(cpuSmoothed.characters, cpuWorst.characters, cpuLast.characters);
	blend(cpuSmoothed.instances, cpuWorst.instances, cpuLast.instances);
	blend(cpuSmoothed.missed, cpuWorst.missed, cpuLast.missed);
	blend(cpuSmoothed.execute, cpuWorst.execute, cpuLast.execute);
	blend(cpuSmoothed.d3d11, cpuWorst.d3d11, cpuLast.d3d11);
	blend(cpuSmoothed.endFrame, cpuWorst.endFrame, cpuLast.endFrame);

	Util::FrameTrace::RayTracingDetail detail;
	if (RtWanted() && status != Status::Unavailable && status != Status::Failed) {
		detail.scene = times.update;
		detail.gridDiff = times.gridDiff;
		detail.gather = times.gather;
		detail.gatherRead = times.gatherRead;  // (S1.4a C3)
		detail.gatherProcess = times.gatherProcess;
		detail.gatherCommit = times.gatherCommit;
		detail.registration = times.registration;
		detail.objects = times.objects;
		detail.objectCapture = times.objectCapture;
		detail.instances = times.instances;
		detail.missed = times.missed;
		detail.characters = cpuLast.characters;
		detail.execute = cpuLast.execute;
		detail.executeBuild = stats.cpuBuildMs;
		detail.executeSkin = stats.cpuSkinMs;
		detail.d3d11 = cpuLast.d3d11;
		detail.endFrame = cpuLast.endFrame;
		detail.release = times.release;
		detail.recaptures = times.recaptures;
		detail.objectsCaptured = times.objectsCaptured;
		detail.missedJudged = times.missedJudged;
		detail.releasePending = times.releasePending;
		detail.tlasInstances = activeThisFrame ? stats.instancesLastFrame : 0;
		detail.cellsGathering = scene.GetStats().cellsGathering;
		// (45k)
		if (activeThisFrame) {
			const auto& x = stats.split;
			detail.xCollect = x.collect;
			detail.xSignal11 = x.signal11;
			detail.xFlush11 = x.flush11;
			detail.xWait12 = x.wait12;
			detail.xReset = x.reset;
			detail.xTlas = x.tlas;
			detail.xAlpha = x.alpha;
			detail.xRecord = x.record;
			detail.xExecute = x.execute;
			detail.xSignal12 = x.signal12;
			detail.xWait11 = x.wait11;
		}
		detail.denoiser = settings.Denoiser;
		detail.phase = static_cast<int>(phase);
		// (45l) Per pass.
		auto* timers = Util::GpuPassTimers::GetSingleton();
		// (46d) A pass that did not run this frame reports 0, not the last sample it left (stale for as long as it is off).
		const bool combined = activeThisFrame && combinedThisFrame;
		auto passMs = [&](bool a_ran, Util::GpuBucket a_bucket) { return a_ran ? timers->LastSampleMs(a_bucket) : 0.0f; };
		detail.tileGpuMs = passMs(combined && pending.spatial, Util::GpuBucket::RayTracingDenoise);
		detail.filterGpuMs = passMs(combined && pending.spatial, Util::GpuBucket::RayTracingDenoiseFilter);
		detail.sigmaGpuMs = passMs(combined && pending.sigma, Util::GpuBucket::RayTracingSigma);
		detail.combineGpuMs = passMs(combined && !pending.interior, Util::GpuBucket::RayTracingCombine);
		detail.syncGpuMs = passMs(combined && pending.traceSync, Util::GpuBucket::RayTracingSync);  // (46h) RTAO-only interior frames: no rt_sync
		float denoise = -1.0f;
		for (const float part : { detail.tileGpuMs, detail.filterGpuMs, detail.sigmaGpuMs })
			if (part >= 0.0f)
				denoise = std::max(denoise, 0.0f) + part;
		detail.denoiseGpuMs = denoise;
		FillScheduleDetail(detail);  // (S3.3 C4) dn_*_gpu_ms; (C7) the schedule counters
		detail.prewarmTopUpMs = prewarmTopUpMsPending;  // (S3.3 C7) the top-up on the first row after it
		prewarmTopUpMsPending = -1.0f;
		if (activeThisFrame) {
			detail.prepGpuMs = stats.lastPrepGpuMs;
			detail.prepWork = stats.lastPrepWork;  // (46p) the same submission's work
		if (detail.prepWork.valid && backend.SubmissionsTotal() >= detail.prepWork.submission)
			detail.prepWork.sampleAge = static_cast<std::uint32_t>(backend.SubmissionsTotal() - detail.prepWork.submission);
			detail.traceGpuMs = stats.lastTraceGpuMs;
			// (S3.3 C3) The finer scopes of the same read-back.
			detail.blasGpuMs = stats.lastBlasGpuMs;
			detail.skinGpuMs = stats.lastSkinGpuMs;
			detail.tlasGpuMs = stats.lastTlasGpuMs;
			detail.hairGpuMs = stats.lastHairGpuMs;
			detail.fogGpuMs = stats.lastFogGpuMs;
		}
		detail.quality = settings.QualityLevel;
		detail.denoiserEffective = static_cast<int>(lastEffectiveDenoiser);
		detail.skinDraws = backend.GetSkinStats().drawsLastFrame;
		detail.skinReused = backend.GetSkinStats().reusedLastFrame;
		// (45n)
		detail.early = activeThisFrame && stats.split.early ? 1 : 0;
		detail.earlyMs = earlyCpuMs;
		detail.retireMs = stats.retireLastMs;
		detail.retiredCount = stats.retiredLastCollect;
		detail.workerReleaseMs = backend.LastWorkerReleaseMs();
		detail.queueGapGpuMs = activeThisFrame ? stats.lastQueueGapMs : -1.0f;
		detail.stillReused = characters.StillReusedLastFrame();
		// (46b) Point-light shadows.
		const auto& ps = pointSelector.GetStats();
		detail.plK = pointThisFrame ? static_cast<int>(pointK) : 0;
		detail.plSources = pointThisFrame ? ps.sources : 0;
		detail.plCandidates = ps.candidates;
		detail.plGpuMs = pointThisFrame ? stats.lastPointGpuMs : 0.0f;
		{
			// (53aa) Per pass (disjoint buckets); rt_pl_denoise_gpu_ms keeps its old meaning: main (with the tiles / tap pack) + Stab + Fix.
			const bool dn = pointThisFrame && pointDenoised;
			const bool v2 = dn && pointModeThisFrame != kPointPenumbra;
			detail.plDnMainGpuMs = passMs(dn, Util::GpuBucket::RayTracingPointDenoise);
			detail.plDnStabGpuMs = v2 && pointV2StabUsed ? timers->LastSampleMsIfRan(Util::GpuBucket::RayTracingPointStab) : -1.0f;
			detail.plDnFixGpuMs = v2 && pointV2FillUsed ? timers->LastSampleMsIfRan(Util::GpuBucket::RayTracingPointFix) : -1.0f;
			detail.plDnRemGpuMs = dn ? timers->LastSampleMsIfRan(Util::GpuBucket::RayTracingPointRemainder) : -1.0f;
			auto sum = [](std::initializer_list<float> a_parts) {
				float total = -1.0f;
				for (const float part : a_parts)
					if (part >= 0.0f)
						total = std::max(total, 0.0f) + part;
				return total;
			};
			detail.plDenoiseGpuMs = sum({ detail.plDnMainGpuMs, detail.plDnStabGpuMs, detail.plDnFixGpuMs });
			detail.plDnTotalGpuMs = sum({ detail.plDnMainGpuMs, detail.plDnStabGpuMs, detail.plDnFixGpuMs, detail.plDnRemGpuMs });
		}
		detail.plRays = pointThisFrame ? stats.pointRaysPerFrame : 0u;
		detail.plWaterRays = pointThisFrame ? stats.pointWaterRaysPerFrame : 0;  // (47j)
		// (47l) Foliage sway (-1 = off): wind BLASes alive, their vertices, refits recorded for this frame's trace.
		if (scene.SwayActive()) {
			const auto& ws = backend.GetWindStats();
			detail.windMeshes = ws.meshes;
			detail.windVertices = static_cast<std::int64_t>(ws.vertices);
			detail.windRefits = activeThisFrame || earlyThisFrame ? ws.refitsLastFrame : 0;
			const auto& sw = scene.GetWindStats();  // (47n)
			detail.windInRadius = sw.inRadius;
			detail.windSources = ws.sources;
			detail.windBuilds = activeThisFrame || earlyThisFrame ? ws.buildsLastFrame : 0;
			detail.windRefitVertices = activeThisFrame || earlyThisFrame ? static_cast<std::int64_t>(ws.refitVerticesLastFrame) : 0;
			detail.windRadius = sw.radius;
			detail.windCatchups = static_cast<int>(sw.catchups);  // (47q)
			detail.windFrozenUnlearned = static_cast<int>(sw.frozenUnlearned);  // (47r)
			detail.windSharedCatchups = static_cast<int>(sw.catchupsShared);
		}
		// (47q) The NPC rule and tiny face parts (characters traced), static chunks (a statistic, refreshed every 120 frames).
		if (settings.Characters && backend.SkinAvailable()) {
			const auto& ch = characters.GetStats();
			detail.npcBodyOnly = static_cast<int>(ch.bodyOnlyActors);
			detail.npcRefitSkipped = static_cast<int>(ch.refitsSkipped);
			detail.skipTinyFace = PerfOptions::settings.RtDropTinyParts ? static_cast<std::int64_t>(ch.skipTinyFace) : -1;
		}
		if (globals::state->frameCount - chunkStatsFrame >= 120u || chunkStatsFrame == UINT32_MAX) {
			chunkStatsFrame = globals::state->frameCount;
			scene.ChunkOverlapStats(backend, chunkStatsCells, chunkStatsPerCell, chunkStatsOverlap);
		}
		if (chunkStatsCells > 0) {
			detail.chunkCells = static_cast<int>(chunkStatsCells);
			detail.chunksPerCell = chunkStatsPerCell;
			detail.chunkOverlap = chunkStatsOverlap;
		}
		// (47u) Start Sun Trace Earlier, Skip Updates That Cannot Affect the Image, Spatial Static Chunks.
		detail.earlyNormal = earlyNormalThisFrame;
		{
			const auto& ws = backend.GetWindStats();
			detail.relWindCulled = scene.SwayActive() ? static_cast<int>(ws.culledLastFrame) : 0;
			detail.relWindLate = scene.SwayActive() ? static_cast<int>(ws.lateLastFrame) : 0;
			detail.relNpcCulled = static_cast<int>(relNpcCulledThisFrame);
			detail.relFallback = relFallbackThisFrame ? 1 : 0;
		}
		detail.plCpuMs = PointLightsOn() ? pointCpuMs : -1.0f;
		// (46c)
		// (46h) 2 = indoors traced: point lights and / or RTAO.
		detail.rtInterior = interiorThisFrame ? ((pointThisFrame || (aoThisFrame && aoInteriorThisFrame)) ? 2 : 1) : 0;
		detail.plBeams = pointThisFrame ? ps.beams : 0;
		detail.plCarried = pointThisFrame ? ps.carried : 0;  // (46e)
		detail.smSkipped = static_cast<std::uint32_t>(skippedMaps.size());
		detail.maskChannels = maskChannelsWritten;
		detail.interiorShapes = scene.GetStats().interior ? scene.GetStats().interiorShapes : 0;
		// (46f) RTAO (-1 = not run this frame).
		const bool aoTraced = activeThisFrame && stats.aoTracedLastFrame && AOOn();
		detail.rtaoGpuMs = aoTraced ? stats.lastAOGpuMs : -1.0f;
		detail.rtaoFilterGpuMs = aoComposedLastFrame ? std::max(timers->LastSampleMs(Util::GpuBucket::RayTracingAO), 0.0f) : -1.0f;
		detail.rtaoSyncGpuMs = aoComposedLastFrame ? std::max(timers->LastSampleMs(Util::GpuBucket::RayTracingAOSync), 0.0f) : -1.0f;
		detail.rtaoRays = aoTraced ? stats.aoRaysPerFrame : 0;
		// (R8 telemetry) Fog This Frame / Water This Frame, whatever the overlay shows (the GPU buckets run while F7 records or F12 measures).
		detail.fogSyncGpuMs = fogAgeLast >= 0 ? std::max(timers->LastSampleMs(Util::GpuBucket::RayTracingFogSync), 0.0f) : -1.0f;
		detail.fogAge = fogAgeLast;
		// (R9 telemetry) whatever the overlay shows. No 53bc part is ported in D2 (revision 1 fallback): the bits are 8 (anti-lag) or 0.
		detail.r9Bits = R9Running() ? (settings.PointV2AntiLag && !pointV2StabVarFailed ? 8 : 0) : -1;
		FillPv2Telemetry(detail);
		detail.fogRatioUsed = stats.fogRatioUsed;
		detail.fogLitCells = stats.fogLitCells;
		detail.waterUnanswered = stats.waterUnanswered;
		detail.waterLitPixels = stats.waterLitPixels;
		detail.waterUnansweredPixels = stats.waterUnansweredPixels;
		if (waterSurfCpuMs >= 0.0f) {
			detail.waterSurfCpuMs = waterSurfCpuMs;
			detail.waterSurfCopyMs = waterSurfCopyMs;
			detail.waterSurfCopyKb = static_cast<float>(static_cast<double>(waterSurfCopyBytes) / 1024.0);
			detail.waterSurfGpuMs = std::max(timers->LastSampleMs(Util::GpuBucket::RayTracingWaterSurface), 0.0f);
			detail.waterSurfShapes = static_cast<int>(waterSurfShapes);
		}
		// (D2 cost audit) Water This Frame's GPU cost: its own lights (D3D12 scope) + the surface pass (D3D11 bucket); -1 when neither ran.
		{
			const float own = stats.lastWaterGpuMs;
			const float surface = waterSurfCpuMs >= 0.0f ? timers->LastSampleMsIfRan(Util::GpuBucket::RayTracingWaterSurface) : -1.0f;
			detail.waterOwnGpuMs = own;
			detail.waterGpuMs = own < 0.0f && surface < 0.0f ? -1.0f : std::max(own, 0.0f) + std::max(surface, 0.0f);
		}
		// (48a) RT reflections step 1 (-1 = not traced this frame). (48d) Their own list: no longer tied to RTAO.
		if (activeThisFrame && stats.reflectTracedLastFrame) {
			detail.reflGpuMs = stats.lastReflectGpuMs;
			const double pixels = static_cast<double>(reflectInput.constants.renderSize[0]) * reflectInput.constants.renderSize[1];
			detail.reflTracedPct = stats.reflectPixelsPerFrame >= 0 && pixels > 0.0 ? static_cast<float>(100.0 * static_cast<double>(stats.reflectPixelsPerFrame) / pixels) : -1.0f;
		}
		// (48d) Gap Fill (the row is written before this frame's SSRT pass: last frame's): used by the ray march (1 / 0; -1 = mode not Gap
		// Fill) and the game queue's wait for the reflection list right before it.
		detail.reflFill = LandFillMode() ? (reflectGapFillUsedLastFrame ? 1 : 0) : -1;
		detail.reflSyncGpuMs = reflectGapFillUsedLastFrame ? std::max(timers->LastSampleMs(Util::GpuBucket::RayTracingReflectSync), 0.0f) : -1.0f;
		// (48f) Capture Materials (-1 = off).
		if (backend.MaterialsEnabled()) {
			const auto& ms = backend.GetMaterialStats();
			detail.matCopies = static_cast<int>(ms.copiesLastFrame);
			detail.matPending = static_cast<int>(ms.texturesPending);
			detail.matTextures = static_cast<int>(ms.texturesReady);
			detail.matAttrMb = static_cast<float>(static_cast<double>(ms.attrBytesUsed) / (1024.0 * 1024.0));
		}
		// (48g) The shading half (last frame's; -1 = not run).
		if (shadeLastFrame) {
			detail.shadeGpuMs = timers->LastSampleMs(Util::GpuBucket::RayTracingReflectShade);
			detail.shadeMaterialPct = shadeMaterialShare >= 0.0f ? shadeMaterialShare * 100.0f : -1.0f;
			detail.shadeRatio = shadeRatio;                  // (48h) this read-back's geometric mean
			detail.shadeRatioSmoothed = shadeRatioSmoothed;  // (48h) the ~2 s average the panel shows
		}
		// (46h) Where this frame's RTAO was traced and its mode (-1 = not traced this frame).
		detail.rtaoIndoors = aoTraced && aoThisFrame ? (aoInteriorThisFrame ? 1 : 0) : -1;
		detail.rtaoMode = aoTraced && aoThisFrame ? aoModeThisFrame : -1;
		// (46t) The last composite's filter (the F7 row is written before this frame's AO pass, as rtao_filter_gpu_ms).
		detail.rtaoFilter = aoComposedLastFrame ? aoLastFilter : -1;
		detail.rtaoDetailRays = aoComposedLastFrame ? aoLastDetailRays : -1;
		detail.rtaoDetailLength = aoComposedLastFrame ? aoLastDetailLength : -1.0f;
		detail.rtaoNormalGuided = aoComposedLastFrame ? aoLastNormalGuided : -1;
		detail.rtaoAlphaBudget = aoComposedLastFrame ? aoLastAlphaBudget : -1;
		// (46g) Transitions, Early Prep split, pools.
		detail.black = blackScreen ? 1 : 0;
		detail.pump = pumpThisFrame ? 1 : 0;  // (46k)
		detail.pumpMs = pumpThisFrame ? pumpCpuMs : -1.0f;
		detail.handOff = handOffThisFrame ? 1 : 0;
		detail.sinceCloseMs = inTransition || fade < 1.0f ? static_cast<float>(static_cast<double>(Qpc() - warmUpStart) * QpcMs()) : -1.0f;
		if (scene.Held()) {
			const auto held = scene.HeldCounts(backend);
			detail.heldReady = static_cast<int>(held.shown);
			detail.heldPending = static_cast<int>(held.pending);
		}
		const auto& e = stats.prep;
		detail.eCollect = e.collect;
		detail.eTimestamps = e.timestamps;
		detail.eReset = e.reset;
		detail.eBuild = e.build;
		detail.eSkin = e.skin;
		detail.eClose = e.close;
		detail.eExecute = e.execute;
		if (activeThisFrame) {
			detail.xTimestamps = stats.split.timestamps;
			detail.xEnsure = stats.split.ensure;
			detail.xPublish = stats.split.publish;
			detail.xAo = stats.split.ao;
		}
		detail.poolMs = stats.pools.pumpMsLastFrame;
		detail.poolSyncBlocks = stats.pools.syncBlocksLastFrame;
		detail.poolMb = static_cast<float>(static_cast<double>(stats.pools.reservedBytes) / (1024.0 * 1024.0));
		detail.poolAllocFails = stats.pools.allocFailsLastFrame;
		detail.poolWorkerMs = stats.pools.workerLastMs;
		detail.plSlotChanges = ps.slotChanges;
		detail.plMerged = ps.merged;
		detail.plRejRadius = ps.byReason[1];
		detail.plRejIntensity = ps.byReason[2];
		detail.plKept = ps.kept;
		detail.plChurn = pointThisFrame ? stats.pointChurnPerFrame : -1;
		// (48c) Extra Lights Where Crowded: pixels with an extra rank traced / pixels with a traced light (newest read-back).
		detail.plExtraPct = pointThisFrame && pointExtraThisFrame && stats.pointTracedPixelsPerFrame > 0 && stats.pointExtraPixelsPerFrame >= 0 ?
		                        static_cast<float>(100.0 * static_cast<double>(stats.pointExtraPixelsPerFrame) / static_cast<double>(stats.pointTracedPixelsPerFrame)) :
		                        -1.0f;
		detail.plBeamsExcluded = 0;  // fixed (47m): the Window Beam Guard is gone
		detail.visUnansweredLights = pointThisFrame && visCountedThisFrame ? visUnansweredLights : -1;  // (S3.1a C3) N5
		{
			// (S3.1a C5) Count Unanswered Lights: the count variants' words (Backend stats; -1 = off or not run).
			const auto& up = stats.unansweredPoint;
			const auto& ur = stats.unansweredReflect;
			detail.visUnansweredPrepass = countUnanswered && pointThisFrame && up[0] >= 0 ? up[0] + up[1] + up[2] : -1;
			detail.visUnansweredWater = countUnanswered && pointThisFrame && up[3] >= 0 ? up[3] + up[4] : -1;
			detail.visUnansweredHair = countUnanswered && pointThisFrame && up[5] >= 0 ? up[5] : -1;
			detail.visUnansweredReflect = countUnanswered && activeThisFrame && stats.reflectTracedLastFrame && ur[0] >= 0 ? ur[0] + ur[1] : -1;  // (S3.1a-fix SF3) as the other reflection columns
		}
		// (S4) The visibility contract (F7 vc_arm, vc_translate_ms, vc_debug_view).
		if (ContractInBuild() && globals::state) {
			// Reported at the prepass, before this frame's forward draws: records translated this frame or the last one count.
			detail.vcArm = ContractFault() ? 3 : vcRecordsFrame != UINT32_MAX && globals::state->frameCount - vcRecordsFrame <= 1u ? 1 : 2;
			detail.vcTranslateMs = Util::GpuPassTimers::GetSingleton()->LastSampleMsIfRan(Util::GpuBucket::RayTracingContractTranslate);
			detail.vcDebugView = static_cast<int>(vcDebugView);
		}
		if (pointThisFrame) {  // (46x)
			detail.plFillDirect = static_cast<int>(ps.fillDirectAimed + ps.fillDirectPoint);
			detail.plFillAmbient = static_cast<int>(ps.fillAmbient);
			detail.plPortalAway = static_cast<int>(ps.portalAway);
			detail.plPortalDropped = static_cast<int>(ps.portalDropped);
			detail.plPortalBoxed = static_cast<int>(ps.portalBoxed);
		}
		// (46m) Characters step by step (this frame's Update / CollectDraws), merged BLASes, the split sync.
		if (activeThisFrame && settings.Characters && cpuLast.characters >= 0.0f) {
			const auto& ch = characters.GetStats();
			detail.chCandidates = ch.candidatesMs;
			detail.chReads = ch.readsMs;
			detail.chCapture = ch.captureMs;
			detail.chCaptureRead = ch.captureReadMs;  // (S1.4a C3)
			detail.chCaptureProcess = ch.captureProcessMs;
			detail.chCaptureCommit = ch.captureCommitMs;
			detail.chCommit = ch.commitMs;
			detail.chFilter = ch.filterMs;
			detail.chCollect = characters.LastCollectMs();
			detail.chBones = ch.bonesRead;
			detail.chRescans = ch.rescans;
			detail.chLanes = ch.lanes;
			detail.chActors = ch.actors;
			detail.chShapes = ch.shapes;
			const auto& sk = backend.GetSkinStats();
			detail.skinGroups = sk.groupsLastFrame;
			detail.skinGroupBuilds = sk.groupBuildsLastFrame;
			detail.skinGroupRefits = sk.groupRefitsLastFrame;
			detail.skinInstances = sk.instancesLastFrame;
			detail.skinDispatches = sk.dispatchesLastFrame;
			detail.skinMergedDispatches = sk.mergedDispatchesLastFrame;  // (S1.4a fix SF3)
			detail.fogDepthWait = fogDepthWait;  // (S2.1f)
			detail.visOvercapCharacters = ch.inRange > RayTracingCharacters::kMaxActors ? static_cast<int64_t>(ch.inRange - RayTracingCharacters::kMaxActors) : 0;  // (S3.1a C3) N13
			detail.chRefreshFace = static_cast<int>(ch.refreshFaceNow);  // (53k)
			detail.chRefreshBody = static_cast<int>(ch.refreshBodyNow);
			detail.chRefreshSig = static_cast<int>(ch.refreshSigNow);
			detail.chChangeGroupBuilds = static_cast<int>(sk.groupChangeBuildsLastFrame);
			if (settings.CharFaceSync) {  // (54m)
				detail.chFaceChecked = static_cast<int>(ch.faceChecked);
				detail.chFaceChanged = static_cast<int>(ch.faceChanged);
				detail.chFaceSynced = static_cast<int>(ch.faceSynced);
				detail.chFaceDeferred = static_cast<int>(ch.faceDeferred);
				detail.chFaceVertices = static_cast<int>(ch.faceSyncedVertices);
				detail.chFaceKb = static_cast<float>(ch.faceSyncedVertices) * sizeof(RayTracingRT::SkinVertex) / 1024.0f;
				detail.chFaceReadMs = ch.faceReadMs;
				detail.chFaceApplyMs = ch.faceApplyMs;
			}
			detail.skinRestUploads = static_cast<int>(sk.restUploadsLastFrame);
			if (settings.CharTessHeads) {  // (54n E)
				detail.chTessHeads = static_cast<int>(sk.tessShapes);
				detail.chTessTris = static_cast<int>(sk.tessTriangles);
				detail.chTessVerticesFrame = static_cast<int>(sk.tessVerticesLastFrame);
				detail.chTessKb = static_cast<float>(static_cast<double>(sk.tessBytes) / 1024.0);
				detail.chTessGpuMs = backend.GetStats().lastTessGpuMs;
			}
		}
		if (activeThisFrame && settings.ReflectionsMode != 0) {  // (53k)
			detail.reflShadeLamps = shadeLastFrame ? static_cast<int>(shadeLampCount) : -1;
			detail.reflShadeLampsAll = shadeLastFrame ? static_cast<int>(shadeLampAll) : -1;
			detail.reflLate = settings.ReflectionsOneFrameLate ? (lateUsedThisFrame ? 1 : 0) : -1;
			detail.reflMissMask = settings.ReflectionsTraceMissed ? (missMaskUsedThisFrame ? 1 : 0) : -1;
			// (53o) The readout by hit class (last complete 2 s window).
			if (shadeClassValid) {
				const auto all = shadeClassShown.Total();
				if (all.n > 0.0) {
					detail.reflRatioGeo2s = static_cast<float>(std::exp2(all.sumLog / all.n));
					detail.reflRatioArith2s = static_cast<float>(all.sumRatio / all.n);
					detail.reflClampPct = static_cast<float>(100.0 * (all.low + all.high) / all.n);
				}
				if (shadeClassShown.sunTested > 0.0)
					detail.reflSunDisagreePct = static_cast<float>(100.0 * shadeClassShown.sunDisagree / shadeClassShown.sunTested);
				detail.reflRatioClasses = ShadeClassCompact();
			}
		}
		if (combined && pending.traceSync) {
			const float sun = passMs(true, Util::GpuBucket::RayTracingSync);
			const float points = pending.splitSun ? passMs(true, Util::GpuBucket::RayTracingSyncPoint) : 0.0f;
			detail.syncSplit = pending.splitSun ? 1 : 0;
			detail.syncSunGpuMs = sun;
			detail.syncPlGpuMs = points;
			detail.syncGpuMs = std::max(sun, 0.0f) + std::max(points, 0.0f);  // rt_sync_gpu_ms: the whole wait, as before
		}
	}
	detail.sssGpuMs = Util::GpuPassTimers::GetSingleton()->LastSampleMs(Util::GpuBucket::ScreenSpaceShadows);
	// (45k) A slow D3D12 record + submit names its slowest call in the log (at most every 2 s).
	if (activeThisFrame && cpuLast.execute > 4.0f) {
		static std::int64_t lastSpikeLog = 0;
		const std::int64_t now = Qpc();
		if (static_cast<double>(now - lastSpikeLog) * QpcMs() > 2000.0) {
			lastSpikeLog = now;
			const auto& x = stats.split;
			// (45n) "collect" = releasing retired D3D12 objects (x.retire of it) + the context choice (never waits).
			const std::pair<const char*, float> parts[] = { { "collect (retired objects + context choice)", x.collect }, { "D3D11 Signal", x.signal11 }, { "D3D11 Flush", x.flush11 },
				{ "D3D12 queue Wait", x.wait12 }, { "allocator/list Reset", x.reset }, { "BLAS creation", stats.cpuBuildMs }, { "characters", stats.cpuSkinMs },
				{ "TLAS instances", x.tlas }, { "alpha records", x.alpha }, { "recording", x.record }, { "ExecuteCommandLists", x.execute },
				{ "D3D12 Signal", x.signal12 }, { "D3D11 Wait", x.wait11 } };
			const auto* worst = &parts[0];
			for (const auto& part : parts)
				if (part.second > worst->second)
					worst = &part;
			logger::info("[RayTracing] D3D12 record + submit took {:.1f} ms; slowest: {} {:.1f} ms (Signal11 {:.2f}, Flush11 {:.2f}, Wait12 {:.2f}, Execute {:.2f}, "
						 "Signal12 {:.2f}, Wait11 {:.2f}, builds {:.2f}, characters {:.2f}; retired objects {} in {:.2f} ms, early prep {})",
				cpuLast.execute, worst->first, worst->second, x.signal11, x.flush11, x.wait12, x.execute, x.signal12, x.wait11, stats.cpuBuildMs, stats.cpuSkinMs,
				x.retiredCount, x.retire, x.early ? "yes" : "no");
		}
	}
	// (49b) Hitch fixes in effect, the build queue, and the RT fog passes of this frame (F7 rt_hitch_mode, rt_builds_waiting, rt_fog_*).
	if (backend.IsReady()) {
		const auto& fs = backend.GetStats();
		// (49c) Bits: 4 / 8 / 16 Reserve Shaders and Memory Up Front (49b D / E / F), 32 Prepare When Arriving, 64 the loading-screen thread's copies.
		detail.hitchMode = (ReserveOn() ? (4 | 8 | 16) : 0) | (LoadOn(settings.LoadPrepareArrival) ? 32 : 0) | (LoadOn(settings.LoadThreadCopies) ? 64 : 0);
		detail.buildsWaiting = static_cast<int>(backend.QueuedBuilds());
		detail.fogSun = fs.fogTracedLastFrame && fs.fogSunLastFrame ? 1 : 0;
		detail.fogLights = fs.fogTracedLastFrame && fs.fogLightsLastFrame ? 1 : 0;
	}
	// (49c) Loading Screens columns (once each).
	detail.arrivalMs = arrivalTraceMs;
	arrivalTraceMs = -1.0f;
	if (const std::uint32_t copies = loadThreadCopiesTrace.exchange(0); copies > 0)
		detail.loadThreadCopies = static_cast<int>(copies);
	detail.handOffPending = handOffPendingTrace;
	handOffPendingTrace = -1;
	// (50f) Point-light drop-outs: this frame's outcome; the moving-pixel share and the trace's lit-pixel count, each once on arrival.
	detail.plDropReason = pumpThisFrame ? kPLDropNotRunning : pointDrop;
	// (53ah) rt_pl_dn_probe ... rt_pl_dn_count_age: (S3.2 C6) Count Filter Work removed, the columns stay -1.
	if (pointCleanStatsNew) {
		detail.plMovingPct = pointCleanStats[1] > 0 ? static_cast<float>(100.0 * static_cast<double>(pointCleanStats[2]) / static_cast<double>(pointCleanStats[1])) : 0.0f;
		detail.plMovingAge = static_cast<int>(globals::state->frameCount - pointCleanStatsFrame);
	}
	if (backend.IsReady()) {
		const auto& ps50 = backend.GetStats();
		if (ps50.pointCounterReadTrace != 0 && ps50.pointCounterReadTrace != pointIdReadSeen) {
			pointIdReadSeen = ps50.pointCounterReadTrace;
			if (ps50.pointCounterReadTraces == 1 && ps50.pointTracedPixelsPerFrame >= 0) {  // one trace's own count
				detail.plIdPixels = ps50.pointTracedPixelsPerFrame;
				const auto& traced = pointTraceFrames[pointIdReadSeen % pointTraceFrames.size()];
				detail.plIdAge = traced.first == pointIdReadSeen ? static_cast<int>(globals::state->frameCount - traced.second) : -1;
			}
		}
	}
	Util::FrameTrace::OnRayTracingDetail(detail);
	{
		// (46q) Submit on a Worker Thread / Budget Builds by GPU Time.
		Util::FrameTrace::Q46 q{};
		if (backend.IsReady()) {
			const auto sub = backend.TakeSubmitSample();
			q.subOn = backend.SubmitWorkerInEffect() ? 1 : 0;
			q.subBatches = sub.batches;
			q.subMaxBatchMs = sub.maxBatchMs;
			q.subMaxLagMs = sub.maxLagMs;
			q.subMaxCallMs = sub.maxCallMs;
			const auto& bud = backend.GetBudgetSample();
			q.budOn = 1;  // fixed (47m): builds always budgeted by GPU time
			q.budMsPerMtri = bud.msPerMillionTris;
			q.budTris = bud.triBudget;
			q.budStaticQueued = bud.staticDeferred;
			q.budGroupsDeferred = bud.groupsDeferred;
			q.budGroupsKept = bud.groupsKept;
		}
		Util::FrameTrace::On46qRt(q);
	}
	handOffThisFrame = false;
}

void RayTracing::RunFrame()
{
	if (!EnsureBackend())
		return;
	// (45l) A deferred D3D11 wait that was never issued (a frame without FinishPrepass): before this
	// frame's depth copy overwrites what the last trace read. (46f) Likewise RTAO's (it reads the same depth copy).
	backend.WaitForTrace();
	backend.WaitForAO();
	backend.WaitForReflections();  // (48d) the reflection list reads the same depth copy and the reflection prep
	// (S2.1f) Fog Waits Before Depth Write (Race Fix): last frame's fog list reads DepthMask (the fog table's t5) on the D3D12 queue, and this
	// frame's PrepareDepthMask writes it on the D3D11 queue. D3D12 multi-engine synchronization: a resource read on one queue and written on
	// another needs the writing queue to wait on the reader's fence signal before the write (ID3D11DeviceContext4::Wait, GPU-side, no CPU
	// stall), as the trace / RTAO / reflection waits above. Before 54-S2.1f the fog fence was waited only later (AcquireFogTrace, or the guard
	// in ExecuteFrame), after the depth write: frame N's fog rays could read frame N+1's depth. Off = that old order.
	fogDepthWait = -1;
	fogDepthWaitFence = 0;
	if (fogWaitBeforeDepth) {
		const std::uint64_t fogPending = backend.PendingFogWait();
		fogDepthWait = 0;
		if (fogPending != 0 && backend.FogFenceWaited11() < fogPending) {
			const bool done = backend.FogFenceCompleted() >= fogPending;  // read before the wait: was the D3D11 queue going to stall?
			if (backend.WaitForFog(fogPending)) {
				fogDepthWait = done ? 1 : 2;
				fogDepthWaitFence = fogPending;
			}
		}
	}
	ReprojectLateRecord();  // (53k) One Frame Late: last frame's (now complete) record into this frame's pixels, before this frame's trace
	UpdateAlphaCasters();  // (45h, 45j) per-kind choices: a change re-captures the scene
	UpdateCharacters();                                // (45i)
	UpdatePointLights();                               // (46b)
	UpdateAO();                                        // (46f)
	if (status == Status::Off || status == Status::Unavailable)
		status = Status::Waiting;

	auto* sky = globals::game::sky;
	// (46c) Indoors with the point lights on: the interior's own frame (no sun).
	reflectInteriorSun = false;  // (53h) set by RunInteriorFrame in Interior Sun cells
	scene.SetInteriorEnabled(InteriorWanted());
	if (Util::IsInterior() && InteriorWanted()) {
		try {
			RunInteriorFrame();
		} catch (const std::exception& e) {
			pending.active = false;
			SwitchOffInteriors(std::format("exception: {}", e.what()));
		}
		return;
	}
	if (Util::IsInterior() || !sky || sky->mode.get() != RE::Sky::Mode::kFull) {
		status = Status::Inactive;
		statusReason = Util::IsInterior() ? "interior" : "no sky";
		NotePointStop(kPLDropNoScene);  // (50l)
		scene.Update(backend, kCaptureBudgetMs, globals::state->frameCount);  // drops exterior cells in interiors
		if (!characters.Empty())
			characters.ReleaseAll(backend);  // (45i) nothing is left out of the shadow maps here
		backend.Tick();
		return;
	}

	auto* renderer = globals::game::renderer;
	auto& mask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	if (!mask.texture || !mask.SRV || !depth.depthSRV) {
		status = Status::Inactive;
		statusReason = "shadow mask not available";
		NotePointStop(kPLDropNoTargets);  // (50l)
		return;
	}
	D3D11_TEXTURE2D_DESC desc{};
	mask.texture->GetDesc(&desc);
	ShrinkToRenderAlloc(desc);  // (46q) Size Buffers to Render Resolution
	const bool sunOn = SunOn();  // (47n) Sun "Off": no MaskTemp, no sun trace / denoiser / combine (RunNoSunFrame)
	if (!EnsureD3D11Resources(desc, sunOn)) {
		NotePointStop(kPLDropNoTargets);  // (50l)
		return;
	}
	std::string reason;
	if (!backend.EnsureTextures(desc.Width, desc.Height, reason)) {
		Disable(Status::Failed, reason);
		return;
	}

	// VRAM guard: past the budget no new cells are captured (they keep their shadow-map shadows).
	{
		const auto& stats = backend.GetStats();
		overVramBudget = stats.blasBytes + stats.scratchBytes > kAccelerationBudgetBytes;
	}
	scene.Update(backend, overVramBudget ? 0.0f : (blackScreen ? kBlackCaptureBudgetMs : kCaptureBudgetMs), globals::state->frameCount);

	const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection (reconstruction and its pairs)
	const float4 camera = fb.GetCameraPosAdjust(0);
	const double camX = camera.x, camY = camera.y, camZ = camera.z;
	float traceRect[4], coreRect[4];
	if (!ComputeRects(traceRect, coreRect, camX, camY)) {
		status = Status::Waiting;
		statusReason = "waiting for loaded cells";
		NotePointStop(kPLDropNoScene);  // (50l)
		backend.Tick();
		return;
	}
	std::copy_n(coreRect, 4, filterRect);
	// (45l) Quality tier (or Custom) and the denoiser in effect (DLSS RR whenever Upscaling's RR runs).
	const QualityParams quality = ResolveQuality();
	lastQuality = quality;
	const DenoiserMode denoiser = EffectiveDenoiser();
	lastEffectiveDenoiser = denoiser;
	// (46p) Save GPU Memory: the denoiser not in effect gives its textures back (made again on first use) -- only once the
	// effective one has held for 120 frames of play (RR can flip it on map / menu warm-up frames: no free / remake churn).
	if (denoiser == denoiserStableMode) {
		denoiserStableFrames = std::min(denoiserStableFrames + 1, 1000000);
	} else {
		denoiserStableMode = denoiser;
		denoiserStableFrames = 0;
	}
	auto* denoiserUi = globals::game::ui;
	const bool playCalm = phase == Phase::Play && !loadingOpen.load() && denoiserUi && !denoiserUi->GameIsPaused() && !denoiserUi->IsMenuOpen(RE::MapMenu::MENU_NAME);
	const bool denoiserCalm = denoiserStableFrames >= 120 && playCalm;
	if (sunOn && denoiserCalm) {  // (47m) always (was Save GPU Memory > Free Ray Tracing Memory When Off)
		if (denoiser != DenoiserMode::Penumbra && (denoiseTiles.texture || history4[0].texture))
			ReleaseDenoiser();
		if (denoiser != DenoiserMode::Sigma && (sigma || sigmaOut.texture))
			ReleaseSigma();
	}
	// (47n) Sun "Off": its work texture and denoisers go once it has stayed off for 120 frames of play.
	sunOffFrames = sunOn ? 0u : std::min(sunOffFrames + (playCalm ? 1u : 0u), 1000000u);
	if (!sunOn && sunOffFrames >= 120 && (maskTemp || denoiseTiles.texture || history4[0].texture || sigma || sigmaOut.texture))
		ReleaseSunOnlyResources();
	const bool penumbra = denoiser == DenoiserMode::Penumbra;
	const bool rrMode = denoiser == DenoiserMode::DLSSRR;
	bool sigmaMode = sunOn && denoiser == DenoiserMode::Sigma;
	if (sigmaMode && !EnsureSigma())
		sigmaMode = false;
	// (45f) TLAS self-check twice a second or so; missed casters noted by the shadow map are described.
	const bool validate = frameIndex % 30 == 0;
	scene.CollectInstances(instances, validate);
	scene.DescribeMissedCasters();
	// (45i) Characters in the traced area: capture, bone matrices, draws (none with the switch off).
	// Other actors at reduced quality only get fewer rays (they are skinned every frame like the player).
	const std::int64_t charactersStart = Qpc();
	const bool charactersWanted = settings.Characters && backend.SkinAvailable();
	if (charactersUpdatedEarly && charactersWanted) {
		// (45n) Early Prep: already done at the frame start (skinDraws / skinBones are that frame's).
		cpuLast.characters = earlyCharactersMs;
	} else {
		if (backend.HasPrepared() && (charactersWanted || charactersUpdatedEarly)) {
			// Prepared without these draws (should not happen): the trace must not pair other ready flags.
			backend.AbandonPrepared();
			earlyThisFrame = false;
		}
		skinDraws.clear();
		skinBones.clear();
		if (settings.Characters && backend.SkinAvailable()) {
			float world[4];
			characters.SetRelevance(CurrentRelevance());  // (47u)
			if (scene.GetLoadedRect(world, false))
				characters.Update(backend, world, blackScreen ? 6.0 : 1.0, blackScreen ? 32u : 6u);
			// Every captured (and retiring) shape is traced, also on a frame without an update.
			characters.CollectDraws(skinDraws, skinBones);
		}
		cpuLast.characters = static_cast<float>(static_cast<double>(Qpc() - charactersStart) * QpcMs());
	}

	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	const std::uint32_t width = std::min<std::uint32_t>(static_cast<std::uint32_t>(renderSize.x), desc.Width);
	const std::uint32_t height = std::min<std::uint32_t>(static_cast<std::uint32_t>(renderSize.y), desc.Height);
	if (width == 0 || height == 0) {
		NotePointStop(kPLDropNoTargets);  // (50l)
		return;
	}
	if (!sunOn) {
		// (47n) Sun "Off": point lights and RTAO only (as indoors), the cascades and Screen Space Shadows untouched.
		RunNoSunFrame(depth.depthSRV, mask.SRV, traceRect, camX, camY, camZ, width, height, validate);
		return;
	}

	auto* accumulator = *globals::game::currentAccumulator.get();
	auto* shadowSceneNode = accumulator ? accumulator->GetRuntimeData().activeShadowSceneNode : nullptr;
	auto* sunLight = shadowSceneNode && shadowSceneNode->GetRuntimeData().sunLight ? skyrim_cast<RE::NiDirectionalLight*>(shadowSceneNode->GetRuntimeData().sunLight->light.get()) : nullptr;
	if (!sunLight) {
		status = Status::Inactive;
		statusReason = "no sun light";
		NotePointStop(kPLDropNoScene);  // (50l)
		return;
	}
	auto direction = sunLight->GetWorldDirection();
	float3 toSun = { -direction.x, -direction.y, -direction.z };
	toSun.Normalize();
	// (46b) The sun's (or the moon's) brightness, for the point lights' sun gate.
	float sunStrength = 0.0f;
	{
		const auto& sunData = sunLight->GetLightRuntimeData();
		sunStrength = std::max({ sunData.diffuse.red, sunData.diffuse.green, sunData.diffuse.blue });
		if (!std::isfinite(sunStrength) || sunStrength < 0.0f)
			sunStrength = 0.0f;
	}

	const auto& invViewProj = fb.GetCameraViewProjInverse(0);
	static_assert(sizeof(invViewProj) == sizeof(float) * 16);

	RayTracingRT::FrameInput input;
	std::memcpy(input.constants.invViewProj, &invViewProj, sizeof(input.constants.invViewProj));
	input.constants.toSun[0] = toSun.x;
	input.constants.toSun[1] = toSun.y;
	input.constants.toSun[2] = toSun.z;
	input.constants.toSun[3] = std::tan(quality.coneDegrees * 3.14159265f / 180.0f);
	std::uint32_t traceFlags = 0;
	if (debugView != DebugView::Disagreement && debugView != DebugView::RawVisibility)
		traceFlags |= kFlagSkipShadowed;
	if (debugView == DebugView::Coverage || debugView == DebugView::HitDepth)
		traceFlags |= kFlagCoverage;
	// (53p) Characters: RT vs Screen: the coverage probe with the character classes in .y (the sun result itself unchanged).
	if (debugView == DebugView::CharVsScreen && !skinDraws.empty()) {
		traceFlags |= kFlagCoverage | kFlagCharDebug;
		charProbeFrame = globals::state->frameCount;
	}
	// (45i) First person: no character ray for the arms / weapon (inside the third-person body).
	if (auto* playerCamera = RE::PlayerCamera::GetSingleton(); !skinDraws.empty() && playerCamera && playerCamera->IsInFirstPerson())
		traceFlags |= kFlagFirstPerson;
	// Noise / adaptive rays: world-locked noise and no extra rays only with Off; animated noise (R2-stepped) and
	// extra rays with every denoiser that averages frames. DLSS RR and SIGMA need fresh noise every real frame;
	// SIGMA takes one ray per pixel (its input is one shadow ray's penumbra).
	// (S3.2 C2) The route machine's sampling for the route in effect (DenoiseRoute::SunSamplingFor; the same rule).
	const DenoiseRoute::SunSampling sunSampling = DenoiseRoute::SunSamplingFor(static_cast<int>(denoiser), sigmaMode);
	const bool worldNoise = sunSampling.worldNoise;
	const bool adaptive = sunSampling.adaptive;
	std::uint32_t baseRays = quality.baseRays, tracePattern = quality.tracePattern, farPattern = quality.farPattern;
	if (sunSampling.singleRay) {
		baseRays = 1;
		tracePattern = farPattern = 0;
	}
	if (worldNoise)
		traceFlags |= kFlagWorldNoise;
	else
		traceFlags |= kFlagR2Noise;  // (45k) decorrelated animated rays
	traceFlags |= kFlagStableNormal | kFlagAlphaFootprint;
	if (adaptive && quality.extraRays > 0)
		traceFlags |= kFlagAdaptive;
	const bool blockerDist = (penumbra || sigmaMode) && !(traceFlags & kFlagCoverage);
	if (blockerDist)
		traceFlags |= kFlagBlockerDist;
	// (45l) Closest hit only at the edges (Penumbra with extra rays); SIGMA keeps it on the first ray everywhere.
	if (blockerDist && penumbra && (traceFlags & kFlagAdaptive))
		traceFlags |= kFlagBlockerEdges;
	// (50i) SIGMA: Nearest Character Blocker: SIGMA's penumbra input from the nearest character blocker (NRD README "Distance to occluder").
	if (sigmaMode && blockerDist && settings.SigmaNearestCharacter)
		traceFlags |= kFlagCharNearest;
	const bool falloff = quality.falloffEnd > quality.falloffStart;
	if (falloff)
		traceFlags |= kFlagFalloff;
	// (45l) The character ray only where the sun ray passes a character's bounds.
	if (!skinDraws.empty()) {
		const double cam[3] = { camX, camY, camZ };
		characters.GetBounds(cam, &input.constants.spheres[0], &input.constants.spheres[4]);
		traceFlags |= kFlagCharCull;
		// (53ac) Sun: Own Body From the Smooth Surface (the shared Visibility rules; reads the character surface records, requested below).
		if (settings.VisReferenceRules && settings.VisSunOwnBody)
			traceFlags |= kFlagSunOwnBody | (settings.VisOwnTriSide ? kFlagSunOwnTriSide : 0u) | (settings.VisHairCaster ? kFlagSunHairCaster : 0u) |
			              (settings.VisHairCaster && settings.VisHairOnCard ? kFlagSunHairOnCard : 0u) |  // (53af) A. / B. / C.
			              (settings.VisHairCaster && settings.VisHairOnly ? kFlagSunHairOnly : 0u) | (settings.VisHairCaster && settings.VisHairStochastic ? kFlagSunHairStoch : 0u) |
			              (settings.VisNearRelease && !NewRayStart() ? kFlagSunNearRelease : 0u) |  // (53ai); not in the new rules (spec-r1-r2 7.5, SC51)
			              // (53ai) not with SIGMA: its penumbra input reads the visibility as lit (>= 0.5) or shadowed, no partial light
			              (settings.VisShadingOffset && !sigmaMode ? kFlagSunShadeOffset : 0u);
		// (53al) Hair Shadow Density (other actors' hair too: not tied to the own-body rule) and Own Clothing Cut-outs: Average Coverage (needs
		// the own-body receiver). Both resolved per ray (0 / 1), so they are right on the SIGMA route as well.
		// (53ax) World.w = the hair density x 255 (bits 0 - 7) + Own Clothing Cut-outs: Shadow Strength x 255 (bits 8 - 15), exact in a float.
		std::uint32_t sunWorldW = static_cast<std::uint32_t>(std::lround(std::clamp(settings.VisClothStrength, 0.0f, 1.0f) * 255.0f)) << 8;
		if (settings.VisReferenceRules && settings.VisHairDensityOn) {
			traceFlags |= kFlagSunHairDensity;
			sunWorldW |= static_cast<std::uint32_t>(std::lround(std::clamp(settings.VisHairDensity, 0.0f, 1.0f) * 255.0f));
		}
		input.constants.world[3] = static_cast<float>(sunWorldW);
		if (settings.VisReferenceRules && settings.VisOtherNoTMin)
			traceFlags |= kFlagSunOtherTMin0;  // (53ao) Other Actors: No Character TMin (the TMin for the receiving character only)
		// (R3 / R4, decision D-10) The records' alpha modes multiply the sun ray's light on the Penumbra and RR routes (the output is a fraction). SIGMA reads
		// its input as lit / shadowed until its translucent instance exists (R3 step 7): there the moded records keep the old per-ray rules.
		if (AlphaRuleBits() != 0u && !sigmaMode)
			traceFlags |= kFlagSunLayers;
		// (A2) "New Rules: Sun: Hair and Sheer Cloth Without Coin Flip": the sun takes the coverage candidates by their expected value, as the lamps and
		// the hair pass do with "Clothing and Hair Shadows: Stochastic (Old)" off (one value source for hair transmittance). Not on the SIGMA route.
		if (SunTransmitWhyNot() == nullptr && !sigmaMode)
			traceFlags |= kFlagSunTransmit;
		if (settings.VisReferenceRules && settings.VisSunOwnBody && settings.VisClothCoverage)
			traceFlags |= kFlagSunClothCov;
	}
	// (45k) Screen Space Shadows "non-RT casters only": the trace marks the surfaces that are traced casters.
	const bool sssNonRT = sssClaimed;
	if (sssNonRT)
		traceFlags |= kFlagRtSurface;
	input.constants.extra[0] = (traceFlags & kFlagAdaptive) ? static_cast<float>(quality.extraRays) : 0.0f;
	input.constants.extra[1] = quality.falloffStart;
	input.constants.extra[2] = quality.falloffEnd;
	const std::uint32_t patternBits = (tracePattern & 3u) | ((farPattern & 3u) << 2) | (quality.npcReduced ? kPatternNpcReduced : 0u) |
	                                  (NewRayStart() && settings.NewRuleOwnSheet ? kPatternRoSheet : 0u) | (NewRayStart() && settings.NewRuleTrustTriangle ? kPatternRoTrust : 0u) |
	                                  (NewRayStart() && settings.NewRuleSmoothWorld ? kPatternRoSmooth : 0u) |
	                                  // (fix54m); (54n D1) the switch-off arm's trace-side term: not on the SIGMA route (its penumbra input is lit / shadowed). (U3-3) In
	                                  // the segment's arm (Character Table on) the bit asks for the reference normal of Lighting's term: every route.
	                                  (SoftTerminatorWhyNot() == nullptr && (NewCharacterTable() || !sigmaMode) ? kPatternSoftTerm : 0u) |
	                                  (SkinMapSend() ? kPatternSkinMap : 0u) |  // (54p item 5) every route: it changes ray verdicts only
	                                  (SkinFadeWhyNot() == nullptr && !sigmaMode ? kPatternSkinFade : 0u);  // (V1 F2) a partial shadow: not on the SIGMA route (lit / shadowed input)
	std::memcpy(&input.constants.extra[3], &patternBits, sizeof(float));
	input.constants.params[0] = static_cast<float>(baseRays);
	input.constants.params[1] = static_cast<float>(frameIndex % 1024 + 1024u * TraceRulesWord());  // (53ay) + the 53ay rules word (TraceShadowsCS: >> 10)
	std::memcpy(&input.constants.params[2], &traceFlags, sizeof(float));
	input.constants.params[3] = kMaxRayLength;
	input.constants.renderSize[0] = static_cast<float>(width);
	input.constants.renderSize[1] = static_cast<float>(height);
	input.constants.renderSize[2] = 1.0f / static_cast<float>(width);
	input.constants.renderSize[3] = 1.0f / static_cast<float>(height);
	std::copy_n(traceRect, 4, input.constants.rect);
	const float biasConstant = kRayBiasConstant, biasPerUnit = kRayBiasPerUnit;
	input.constants.bias[0] = biasConstant;
	input.constants.bias[1] = biasPerUnit;
	input.constants.bias[2] = 8.0f;
	input.constants.bias[3] = skinDraws.empty() ? 0.0f : kCharacterSelfShadowOffset;  // (45i) character ray TMin (character variants only)
	input.constants.world[0] = static_cast<float>(camX);  // (45j) world-locked noise
	input.constants.world[1] = static_cast<float>(camY);
	input.constants.world[2] = static_cast<float>(camZ);
	input.renderWidth = width;
	input.renderHeight = height;
	input.cameraX = camX;
	input.cameraY = camY;
	input.cameraZ = camZ;
	input.instances = &instances;
	input.buildTriangleBudget = kBuildBudget;
	input.validate = validate;
	input.skinDraws = &skinDraws;  // (45i) empty: the 45h pipelines run
	input.buildCpuMs = blackScreen ? kBlackBuildCpuMs : 0.0f;  // (46g)
	input.skinUploadCpuMs = blackScreen ? kBlackSkinUploadCpuMs : 0.0f;
	FillWind(input);  // (47l)
	input.skinBones = &skinBones;
	input.deferWait = true;  // (45l) FinishFrame waits (after the other features' prepasses)
	// (46b) Point-light shadows: this frame's sources, traced right after the sun in the same submission.
	{
		const std::int64_t pointStart = Qpc();
		try {
			if (!PreparePointLights(input, traceRect, camX, camY, camZ, sunStrength))
				input.pointLights = nullptr;
		} catch (const std::exception& e) {
			input.pointLights = nullptr;
			SwitchOffPointLights(std::format("exception in the light selection: {}", e.what()));
		}
		pointCpuMs = static_cast<float>(static_cast<double>(Qpc() - pointStart) * QpcMs());
		// (50f) F7 rt_pl_drop_reason: nothing selected (or no resources), or prepared (not traced until the trace goes out).
		if (PointLightsOn())
			pointDrop = input.pointLights ? kPLDropNotTraced : kPLDropPrepare;
	}
	PrepareHair(input, traceRect);  // (53aj) Hair: Own Shadow Rays (after the point lights: their slots are what the hair traces)
	// (53ac) The sun's own-body rule reads the scene's character surface records too (made this frame only when someone asks).
	// (53ac) and DepthMask's skin mark (PrepareCS RT_BODY_MARK): the rule is for opaque skin receivers only (a hair / cut-out pixel over the
	// scalp would otherwise take the scalp's smooth start and own-body skip). Made for the sun too, the point flags untouched.
	if (CharacterNormalsWanted(traceFlags, 0u, 0u, 0u) || (NewRayStart() && !skinDraws.empty()))  // (R1) the receiver's smooth start
		input.characterNormals = true;  // (S1.2, D4) the sun's part (53ac own body, 53ao VisNearOthers' entering test), ORed onto the point pass's
	if (traceFlags & kFlagSunOwnBody)
		bodyMarkThisFrame = true;
	// (47q) The point pass reuses the sun's surface probe (both mark the traced-caster surfaces; same depth, rect and probe ray): the sun
	// writes the probe as the point pass makes it where it probed, the point pass (its cut-out variant) takes it there, traces it elsewhere.
	// (47r) "Point Lights: Reuse the Sun's Surface Probe Everywhere" (PointProbeShareAll): the non-alpha variant too (Low / Medium
	// outdoors): the sun marks only the pixels whose probe hit nothing or a forced-opaque instance (kFlagProbeShareOpaque). Exact.
	if (input.pointLights && (traceFlags & kFlagRtSurface)) {  // (48o) PointProbeShareAll always on
		std::uint32_t pointFlags;
		std::memcpy(&pointFlags, &pointInput.constants.params[2], sizeof(pointFlags));
		if (pointFlags & kPointFlagRtSurface) {
			pointFlags |= kPointFlagSunProbe;
			traceFlags |= kFlagProbeShare | (pointInput.alpha ? 0u : kFlagProbeShareOpaque);
			std::memcpy(&pointInput.constants.params[2], &pointFlags, sizeof(pointFlags));
			std::memcpy(&input.constants.params[2], &traceFlags, sizeof(float));
		}
	}
	// (U1-3) The sun gate reads the sun output's no-answer codes only on the frames that carry them: a traced sun, not a coverage debug view (its
	// class owns .y) -- the frames Combine reads them on (kCombineFlagSunCodes).
	if (input.pointLights && input.sun && !(traceFlags & kFlagCoverage)) {
		std::uint32_t pointFlags;
		std::memcpy(&pointFlags, &pointInput.constants.params[2], sizeof(pointFlags));
		pointFlags |= kPointFlagSunCodes;
		std::memcpy(&pointInput.constants.params[2], &pointFlags, sizeof(pointFlags));
	}
	// (46f) RTAO: its own list right behind the trace, its own fence (the D3D11 queue waits for it in DrawAmbientOcclusion).
	{
		const std::int64_t aoStart = Qpc();
		try {
			if (!PrepareAO(input, traceRect))
				input.ao = nullptr;
		} catch (const std::exception& e) {
			input.ao = nullptr;
			SwitchOffAO(std::format("exception: {}", e.what()));
		}
		aoCpuMs = static_cast<float>(static_cast<double>(Qpc() - aoStart) * QpcMs());
	}
	PrepareReflections(input);  // (48d) their own list and fence (no longer inside the RTAO batch)
	// (47u) Skip Updates That Cannot Affect the Image: this frame's exact rays (kept for the next frame's early region); what was culled
	// and is reachable after all is updated before the trace.
	{
		BuildExactRelevance(input, traceRect, camX, camY, camZ);
		float charWorld[4];
		const bool haveWorld = scene.GetLoadedRect(charWorld, false);
		ResolveRelevance(relevanceExact.Valid() ? &relevanceExact : nullptr, haveWorld ? charWorld : nullptr);
	}

	auto* context = globals::d3d::context;
	auto* screenSpaceShadows = &globals::features::screenSpaceShadows;
	// Screen Space Shadows inside the traced area ("non-RT casters only"): the texture holds only non-traced
	// casters (and traced ones within their contact range), merged with the mask as min() so shared shadows
	// are not darkened twice.
	const bool combineSSS = typedUavLoadR8 && screenSpaceShadows->loaded && screenSpaceShadows->bendSettings.Enable && screenSpaceShadows->screenSpaceShadowsTexture;
	// Penumbra: spatial filter + clamped history (History4).
	const bool historyStage = penumbra && EnsureDenoiser(quality.denoiseHalf);
	if (!historyStage)
		history4Valid = false;
	if (!sigmaMode)
		sigmaHistoryValid = false;
	const bool debug = debugView != DebugView::Off;

	// (R9 step 2, spec-r9 2.2 item 4) b0 from the pure fill (RayTracing/DenoiseCB.h, shared with the dnreplay harness's sun runner): a pure move.
	const auto& viewProjUnjittered = fb.GetCameraViewProjUnjittered(0);
	RayTracingDenoiseCB::CombineSunInputs cbIn;
	cbIn.camera.invViewProj = reinterpret_cast<const float*>(&invViewProj);
	cbIn.camera.rect = traceRect;
	cbIn.camera.prevValid = prevCameraValid;
	cbIn.camera.prevViewProj = prevViewProj;
	cbIn.camera.viewProj = reinterpret_cast<const float*>(&fb.GetCameraViewProj(0));
	cbIn.camera.camera[0] = camX;
	cbIn.camera.camera[1] = camY;
	cbIn.camera.camera[2] = camZ;
	std::copy_n(prevCamera, 3, cbIn.camera.prevCamera);
	cbIn.viewProjUnjittered = reinterpret_cast<const float*>(&viewProjUnjittered);
	cbIn.prevViewProjUnjittered = prevViewProjUnjittered;
	cbIn.rr = rrMode;
	cbIn.sigma = sigmaMode;
	cbIn.smallFilterRadius = quality.smallFilterRadius;
	cbIn.debug = debug;
	cbIn.combineSSS = combineSSS;
	cbIn.traceSkipped = (traceFlags & kFlagSkipShadowed) != 0u;
	cbIn.blockerDist = blockerDist;
	cbIn.historyStage = historyStage;
	cbIn.historyValid = history4Valid && prevCameraValid;
	Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kSun, !cbIn.historyValid);  // (stage C, C4)
	cbIn.denoiseHalf = quality.denoiseHalf;
	cbIn.falloff = falloff;
	cbIn.coneTan = input.constants.toSun[3];
	cbIn.denoiseRadius = quality.denoiseRadius;
	cbIn.history = quality.history;
	cbIn.clampSigma = quality.clampSigma;
	cbIn.fade = fade;
	cbIn.denoiseTaps = quality.denoiseTaps;
	cbIn.falloffStart = quality.falloffStart;
	cbIn.falloffEnd = quality.falloffEnd;
	cbIn.farDenoiseScale = quality.farDenoiseScale;
	cbIn.farPattern = farPattern;
	{
		const float4 cameraData = Util::GetCameraData();
		cbIn.cameraData[0] = cameraData.x;
		cbIn.cameraData[1] = cameraData.y;
		cbIn.cameraData[2] = cameraData.z;
		cbIn.cameraData[3] = cameraData.w;
	}
	cbIn.toSun[0] = toSun.x;
	cbIn.toSun[1] = toSun.y;
	cbIn.toSun[2] = toSun.z;
	cbIn.width = width;
	cbIn.height = height;
	cbIn.debugView = static_cast<std::uint32_t>(debugView);
	cbIn.frame = frameIndex;
	const CombineCB cb = RayTracingDenoiseCB::FillCombineSun(cbIn);
	const std::uint32_t combineFlags = RayTracingDenoiseCB::CombineFlags(cb);
	UpdateCombineCB(cb);

	auto* prepare = GetShader(prepareCS, L"Data\\Shaders\\RayTracing\\PrepareCS.hlsl", "PrepareCS");
	auto* combine = GetShader(combineCS, L"Data\\Shaders\\RayTracing\\CombineCS.hlsl", "CombineCS");
	if (!prepare || !combine) {
		Disable(Status::Failed, "a Ray Tracing shader did not compile (see the log)");
		return;
	}

	GpuBucketScope gpuTimer(Util::GpuBucket::RayTracing);

	// 0. (45h) Alpha copies of textures D3D12 cannot open (before the trace: the D3D12 queue waits for this).
	const std::int64_t d3d11Start = Qpc();
	if ((scene.AlphaWanted() || settings.Characters) && backend.AlphaAvailable()) {
		AlphaMaskShader();  // (S3.3 follow-up) the variant's own slot (prewarmed in the top-up)
		// Once, whether it failed here or in the top-up's prewarm.
		const bool alphaOn = settings.Cutouts || settings.Foliage != static_cast<int>(RayTracingScene::FoliageMode::ShadowMap);
		if (!alphaMaskCS && alphaOn) {
			// Without it the copies are never made: those shapes would only wait (they keep the shadow map).
			alphaOffReason = "the alpha copy shader (AlphaMaskCS) did not compile";
			logger::error("[RayTracing] Alpha-tested casters: {} -- switched off", alphaOffReason);
			settings.Foliage = static_cast<int>(RayTracingScene::FoliageMode::ShadowMap);
			settings.Cutouts = false;
		}
		if (alphaMaskCS)
			backend.RecordAlphaCopies(alphaMaskCS.get(), kAlphaCopiesPerFrame);
	}
	RunMaterialCopies(false);  // (48f) Capture Materials: texture copies (D3D11, per-frame budget)

	// 0b. (47j) RTAO: Smooth Normals, from last frame's depth still in DepthMask (before step 1 overwrites it); (47u) or, with Start Sun
	// Trace Earlier, right behind the ready signal from its copy. 1. Depth + engine mask -> the tracer's shared texture.
	PrepareDepthMask(context, prepare, depth.depthSRV, mask.SRV, width, height, input);
	// (53ac) No skin mark this frame: the sun's own-body rule is off (its receivers would not be known to be skin).
	if ((traceFlags & kFlagSunOwnBody) && !bodyMarkMade) {
		traceFlags &= ~(kFlagSunOwnBody | kFlagSunOwnTriSide | kFlagSunHairCaster | kFlagSunHairOnCard | kFlagSunHairOnly | kFlagSunHairStoch |
						kFlagSunNearRelease | kFlagSunShadeOffset);  // (53ai)
		std::memcpy(&input.constants.params[2], &traceFlags, sizeof(float));
	}

	// 2. D3D12: builds, skinning and the TLAS (not waiting for D3D11), then the trace (waiting for the
	// depth copy above, GPU-side). The D3D11 queue waits for the trace in FinishFrame.
	const std::int64_t executeStart = Qpc();
	cpuLast.d3d11 = static_cast<float>(static_cast<double>(executeStart - d3d11Start) * QpcMs());
	PrepareFogInput(input, input.sun);  // (49b)
	const std::uint32_t busyBefore = backend.GetStats().skippedFramesBusy, skinBefore = backend.GetStats().earlySkinMismatchFrames;  // (50f)
	FillDebugTools(input);  // (53z) the debug tools (nothing while off)
	SnapshotTrace(input);  // (54b) the scene snapshot's trace-time sections (only on its firing frame)
	if (flightRecorderOn) [[unlikely]]
		NoteFlightWords(input);  // (54e) the flight recorder: this frame's trace switch words
	backend.SetAlphaSourcesKept(FamilyRuns(Family::kFoliage));  // (D9-55) views of large alpha sources only while Foliage (R7) runs
	input.alphaRules = AlphaRuleInput();  // (R3 / R4; R7 world cut-outs and fur) the records' alpha material rule
	const bool traced = backend.ExecuteFrame(input);
	NoteDebugTools(input, traced);  // (53z)
	NotePointTrace(input, traced, busyBefore, skinBefore);  // (50f)
	NoteFogTraced(input, traced);  // (49b)
	if (flightRecorderOn) [[unlikely]]
		NoteFlightTrace(input, traced);  // (54f) the recorder's copy of this frame's trace (fog, characters, builds)
	FlushDeferredAONormal();  // (47u) the frame never reached its ready signal: the deferred normal prep now (nothing else reads it)
	const std::int64_t executeEnd = Qpc();
	cpuLast.execute = static_cast<float>(static_cast<double>(executeEnd - executeStart) * QpcMs());
	if (!traced && backend.HasFailed()) {
		Disable(Status::Failed, backend.LastError());
		return;
	}
	if (!traced) {
		// (45e) No trace this frame: the engine's mask stays as it is. Never combine an older
		// trace (it was made from another frame's depth and camera, which is what made the
		// ray-traced shadow jump or vanish while moving). LatchFrame only lets the shadow map
		// drop casters when a free context guaranteed this frame's trace, so this frame's shadow
		// map is complete -- unless that guarantee was broken, which is counted.
		if (filterLatched)
			++latchedWithoutTrace;
		history4Valid = false;
		sigmaHistoryValid = false;
		++frameIndex;
		return;
	}
	if (!scene.HasCoverage() && !filterLatched) {
		// The first BLASes are being built: leave the mask and Screen Space Shadows alone.
		backend.WaitForTrace();
		status = Status::Waiting;
		statusReason = "building the scene";
		history4Valid = false;
		sigmaHistoryValid = false;
		++frameIndex;
		return;
	}

	// (46f) RTAO went out right behind it (second fence): DrawAmbientOcclusion uses it after Screen Space GI.
	aoThisFrame = input.ao != nullptr && backend.GetStats().aoTracedLastFrame;
	reflectThisFrame = input.reflect != nullptr && backend.GetStats().reflectSubmittedLastFrame;  // (48d)
	flightLatch.aoTraced = aoThisFrame;  // (54f) the recorder's copy (DrawAmbientOcclusion consumes aoThisFrame)
	flightLatch.reflectTraced = reflectThisFrame;
	aoModeThisFrame = aoThisFrame ? std::clamp(settings.AOMode, 0, static_cast<int>(AOModeKind::Count) - 1) : -1;  // (46h)
	if (!aoThisFrame)
		aoHistoryValid = false;
	// (46b) The point lights went out with it: Light Limit Fix (next in the prepass list) may tag its lights.
	pointThisFrame = input.pointLights != nullptr && backend.GetStats().pointTracedLastFrame;
	if (input.pointLights && !pointThisFrame)
		NotePointStop(kPLDropNoPointList);  // (50l) the trace went out without the point lights
	pointSelector.Publish(pointThisFrame);
	if (!pointThisFrame) {
		pointK = 0;
		pointWideThisFrame = false;  // (48a)
		pointExtraThisFrame = false;  // (48c)
		pointRemThisFrame = false;  // (50n)
	}

	// (45l) The D3D11 side of this frame: FinishFrame (now, or after the other prepasses with Late Sync).
	pending.active = true;
	pending.interior = false;
	pending.noSun = false;  // (47n)
	pending.traceSync = true;
	pending.splitSun = backend.GetStats().sunSplitLastFrame && backend.SunWaitPending();  // (46m)
	std::memcpy(pending.cbBytes.data(), &cb, sizeof(cb));
	pending.combineFlags = combineFlags;
	pending.width = width;
	pending.height = height;
	pending.writeSSS = combineSSS;
	pending.debug = debug;
	pending.penumbra = historyStage;
	pending.spatial = historyStage;
	pending.half = pending.spatial && quality.denoiseHalf;
	pending.sigma = sigmaMode;
	pending.sunTraceFlags = traceFlags;  // (50i)
	pending.sssNonRT = sssNonRT;
	pending.biasConstant = biasConstant;
	pending.biasPerUnit = biasPerUnit;
	pending.toSun[0] = toSun.x;
	pending.toSun[1] = toSun.y;
	pending.toSun[2] = toSun.z;
	pending.camera[0] = camX;
	pending.camera[1] = camY;
	pending.camera[2] = camZ;
	std::memcpy(pending.viewProj, &fb.GetCameraViewProj(0), sizeof(pending.viewProj));
	std::memcpy(pending.invViewProj, &fb.GetCameraViewProjInverse(0), sizeof(pending.invViewProj));  // (50g) PointDenoiseV2CS PL_MATCH
	std::memcpy(pending.viewProjUnjittered, &viewProjUnjittered, sizeof(pending.viewProjUnjittered));

	activeThisFrame = true;
	status = Status::Active;
	statusReason.clear();
	++frameIndex;

	// (45f) What the TLAS holds, in the log: on the first active frame and then every 30 s.
	const std::int64_t now = Qpc();
	if (lastTlasLog == 0 || static_cast<double>(now - lastTlasLog) * QpcMs() > 30000.0) {
		lastTlasLog = now;
		const auto& check = backend.GetTlasCheck();
		const auto& sc = scene.GetStats();
		std::uint32_t notBuilt = 0;
		for (const auto count : check.notBuilt)
			notBuilt += count;
		std::uint32_t mismatched = 0;
		for (const auto count : check.mismatched)
			mismatched += count;
		std::string reasons;
		for (int r = 0; r < static_cast<int>(RayTracingScene::MissReason::Count); ++r) {
			if (sc.missedByReason[r])
				reasons += std::format("{}{} {}", reasons.empty() ? "" : ", ", RayTracingScene::kMissReasonNames[r], sc.missedByReason[r]);
		}
		logger::info("[RayTracing] TLAS: {} cell chunks, {} doors/activators/movable, {} items, {} trees/plants, {} alpha-tested ({} instances not built yet); "
					 "every instance mask 0x{:02X}, flags 0x{:X} (triangle cull disable, force opaque); self-check: {} of {} instances outside the "
					 "engine's bounds (cell chunks {}, objects {}; {} in total); missed casters in this area {} ({}; {} re-checked later while pending, "
					 "{} recaptures requested); alpha-tested shapes taken as opaque {}, traced with their cut-out {}; persistent references taken: {} statics, {} objects",
			check.written[RayTracingRT::kCategoryCell], check.written[RayTracingRT::kCategoryMovable], check.written[RayTracingRT::kCategoryItem],
			check.written[RayTracingRT::kCategoryTree], check.written[RayTracingRT::kCategoryAlpha], notBuilt, RayTracingRT::Backend::kInstanceMask,
			static_cast<std::uint32_t>(RayTracingRT::Backend::kInstanceFlags), mismatched, check.checked, check.mismatched[RayTracingRT::kCategoryCell],
			mismatched - check.mismatched[RayTracingRT::kCategoryCell], check.mismatchedTotal, sc.missedConfirmed, reasons.empty() ? "none" : reasons,
			sc.missedPending, sc.missedRecaptures, sc.skipped.cutoutAsOpaque, sc.alpha.registered, sc.persistentRefs, sc.persistentObjects);
		if (settings.Characters) {
			// (45i)
			const auto& ch = characters.GetStats();
			const auto& sk = backend.GetSkinStats();
			logger::info("[RayTracing] Characters: {} actors ({} in range), {} of {} shapes traced ({} skinned, {} rigid, {} physics, {} alpha-tested), "
						 "{} in the TLAS, {:.2f} M vertices skinned, {} refits / {} builds / {} reused last frame, {:.0f} MB; left to the shadow map: physics off {}, "
						 "alpha off {}, alpha failed {}, shader {}, type {}, no CPU data {}, bad data {}, placement {}, budget/size {}, tiny face parts {}; bone "
						 "indices palette {}, global {}, read differently by the two bone rules {}; (47q) NPCs body only {} (all parts within {}), of them not refit this frame {}",
				ch.actors, ch.inRange, ch.registered, ch.shapes, ch.skinnedShapes, ch.rigidShapes, ch.physicsShapes, ch.alphaShapes, sk.drawsLastFrame,
				static_cast<double>(sk.verticesLastFrame) / 1e6, sk.refitsLastFrame, sk.buildsLastFrame, sk.reusedLastFrame,
				static_cast<double>(sk.bytes + sk.scratchBytes + sk.boneBytes) / (1024.0 * 1024.0), ch.skipPhysicsOff, ch.skipAlphaOff, ch.skipAlphaFailed,
				ch.skipShader, ch.skipGeometryType, ch.skipNoCpuData, ch.skipBadData, ch.skipPlacement, ch.skipBackend, ch.skipTinyFace, ch.paletteMode,
				ch.globalMode, ch.remappedShapes, ch.bodyOnlyActors, NpcFullDistance() > 0.0f ? std::format("{:.0f} units", NpcFullDistance()) : std::string("no limit"),
				ch.refitsSkipped);
		}
		// (47q) Static chunks (a statistic: no re-chunking).
		std::uint32_t cells = 0;
		float perCell = 0.0f, overlap = 0.0f;
		scene.ChunkOverlapStats(backend, cells, perCell, overlap);
		logger::info("[RayTracing] Static chunks (47q statistic): {} exterior cells, {:.2f} chunk BLASes per cell, pairwise box overlap {:.3f} "
					 "(intersection / summed volume; 0 = disjoint)",
			cells, perCell, overlap);
	}
}

void RayTracing::RunNoSunFrame(ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_mask, const float a_traceRect[4], double a_camX, double a_camY,
	double a_camZ, std::uint32_t a_width, std::uint32_t a_height, bool a_validate)
{
	// (47n) Outdoors with Sun Shadows "Off": the point lights (no sun gate: sunStrength 0) and RTAO over the same scene and TLAS, as an
	// interior frame does it; nothing of the sun is traced, denoised or combined, the engine's mask and Screen Space Shadows stay as the
	// game made them (LatchFrame / ClaimScreenSpaceShadows leave the cascades and SSS alone while the sun is Off).
	const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection (reconstruction and its pairs)
	const auto& invViewProj = fb.GetCameraViewProjInverse(0);
	RayTracingRT::FrameInput input;
	std::memcpy(input.constants.invViewProj, &invViewProj, sizeof(input.constants.invViewProj));
	input.constants.renderSize[0] = static_cast<float>(a_width);
	input.constants.renderSize[1] = static_cast<float>(a_height);
	input.constants.renderSize[2] = 1.0f / static_cast<float>(a_width);
	input.constants.renderSize[3] = 1.0f / static_cast<float>(a_height);
	std::copy_n(a_traceRect, 4, input.constants.rect);
	if (!skinDraws.empty()) {
		const double cam[3] = { a_camX, a_camY, a_camZ };
		characters.GetBounds(cam, &input.constants.spheres[0], &input.constants.spheres[4]);
	}
	input.renderWidth = a_width;
	input.renderHeight = a_height;
	input.cameraX = a_camX;
	input.cameraY = a_camY;
	input.cameraZ = a_camZ;
	input.instances = &instances;
	input.buildTriangleBudget = kBuildBudget;
	input.validate = a_validate;
	input.skinDraws = &skinDraws;
	input.skinBones = &skinBones;
	input.deferWait = true;
	input.sun = false;
	SetCharacterProbe(input, !skinDraws.empty());  // (53p) Characters: RT vs Screen
	input.buildCpuMs = blackScreen ? kBlackBuildCpuMs : 0.0f;
	input.skinUploadCpuMs = blackScreen ? kBlackSkinUploadCpuMs : 0.0f;
	FillWind(input);
	{
		const std::int64_t pointStart = Qpc();
		try {
			if (!PreparePointLights(input, a_traceRect, a_camX, a_camY, a_camZ, 0.0f, false))
				input.pointLights = nullptr;
		} catch (const std::exception& e) {
			input.pointLights = nullptr;
			SwitchOffPointLights(std::format("exception in the light selection: {}", e.what()));
		}
		pointCpuMs = static_cast<float>(static_cast<double>(Qpc() - pointStart) * QpcMs());
		// (50f) F7 rt_pl_drop_reason: nothing selected (or no resources), or prepared (not traced until the trace goes out).
		if (PointLightsOn())
			pointDrop = input.pointLights ? kPLDropNotTraced : kPLDropPrepare;
	}
	PrepareHair(input, a_traceRect);  // (53aj) Hair: Own Shadow Rays (the point lights only: the sun is Off)
	{
		const std::int64_t aoStart = Qpc();
		try {
			if (!PrepareAO(input, a_traceRect))
				input.ao = nullptr;
		} catch (const std::exception& e) {
			input.ao = nullptr;
			SwitchOffAO(std::format("exception: {}", e.what()));
		}
		aoCpuMs = static_cast<float>(static_cast<double>(Qpc() - aoStart) * QpcMs());
	}
	PrepareReflections(input);  // (48d) their own list and fence (no longer inside the RTAO batch)
	if (!input.pointLights && !input.ao && !reflectWantedThisFrame) {  // (48d) or reflection rays
		// Nothing to trace (no shadow-casting light in view, RTAO off): the queued builds go on, nothing waits.
		if (backend.HasPrepared()) {
			backend.AbandonPrepared();
			earlyThisFrame = false;
		}
		backend.BuildOnly(kBuildBudget, 64u, blackScreen ? kBlackBuildCpuMs : 2.0f);
		backend.Tick();
		status = Status::Active;
		statusReason = "sun Off, no shadow-casting light in view";
		history4Valid = false;
		sigmaHistoryValid = false;
		++frameIndex;
		return;
	}

	// The constants PrepareCS and the point-light denoiser read (Common.hlsli).
	// (R9 step 2, spec-r9 2.2 item 4) b0 from the pure fill (RayTracing/DenoiseCB.h, shared with the dnreplay harness): a pure move.
	RayTracingDenoiseCB::CombinePointInputs cbIn;
	cbIn.camera.invViewProj = reinterpret_cast<const float*>(&invViewProj);
	cbIn.camera.rect = a_traceRect;
	cbIn.camera.prevValid = prevCameraValid;
	cbIn.camera.prevViewProj = prevViewProj;
	cbIn.camera.viewProj = reinterpret_cast<const float*>(&fb.GetCameraViewProj(0));
	cbIn.camera.camera[0] = a_camX;
	cbIn.camera.camera[1] = a_camY;
	cbIn.camera.camera[2] = a_camZ;
	std::copy_n(prevCamera, 3, cbIn.camera.prevCamera);
	cbIn.width = a_width;
	cbIn.height = a_height;
	cbIn.debugView = static_cast<std::uint32_t>(debugView);
	cbIn.frame = frameIndex;
	const CombineCB cb = RayTracingDenoiseCB::FillCombinePoint(cbIn);
	const bool debug = PointDenoiserDebugView();  // (48m) the point views, + Moving Pixels / Filter Path
	UpdateCombineCB(cb);

	auto* prepare = GetShader(prepareCS, L"Data\\Shaders\\RayTracing\\PrepareCS.hlsl", "PrepareCS");
	if (!prepare) {
		Disable(Status::Failed, "a Ray Tracing shader did not compile (see the log)");
		return;
	}
	GpuBucketScope gpuTimer(Util::GpuBucket::RayTracing);
	auto* context = globals::d3d::context;
	const std::int64_t d3d11Start = Qpc();
	if ((scene.AlphaWanted() || settings.Characters) && backend.AlphaAvailable()) {
		AlphaMaskShader();  // (S3.3 follow-up) the variant's own slot (prewarmed in the top-up)
		if (alphaMaskCS)
			backend.RecordAlphaCopies(alphaMaskCS.get(), kAlphaCopiesPerFrame);
	}
	RunMaterialCopies(false);  // (48f) Capture Materials: texture copies (D3D11, per-frame budget)
	ResolveRelevance(nullptr);  // (47u) no exact region on a sun "Off" frame: everything left stale by Skip Updates is updated now
	PrepareDepthMask(context, prepare, a_depth, a_mask, a_width, a_height, input);  // (47u) (47j) normal prep + PrepareCS
	const std::int64_t executeStart = Qpc();
	cpuLast.d3d11 = static_cast<float>(static_cast<double>(executeStart - d3d11Start) * QpcMs());
	PrepareFogInput(input, input.sun);  // (49b)
	const std::uint32_t busyBefore = backend.GetStats().skippedFramesBusy, skinBefore = backend.GetStats().earlySkinMismatchFrames;  // (50f)
	FillDebugTools(input);  // (53z) the debug tools (nothing while off)
	SnapshotTrace(input);  // (54b) the scene snapshot's trace-time sections (only on its firing frame)
	if (flightRecorderOn) [[unlikely]]
		NoteFlightWords(input);  // (54e) the flight recorder: this frame's trace switch words
	backend.SetAlphaSourcesKept(FamilyRuns(Family::kFoliage));  // (D9-55) views of large alpha sources only while Foliage (R7) runs
	input.alphaRules = AlphaRuleInput();  // (R3 / R4; R7 world cut-outs and fur) the records' alpha material rule
	const bool traced = backend.ExecuteFrame(input);
	NoteDebugTools(input, traced);  // (53z)
	NotePointTrace(input, traced, busyBefore, skinBefore);  // (50f)
	NoteFogTraced(input, traced);  // (49b)
	if (flightRecorderOn) [[unlikely]]
		NoteFlightTrace(input, traced);  // (54f) the recorder's copy of this frame's trace (fog, characters, builds)
	FlushDeferredAONormal();  // (47u)
	cpuLast.execute = static_cast<float>(static_cast<double>(Qpc() - executeStart) * QpcMs());
	if (!traced && backend.HasFailed()) {
		Disable(Status::Failed, backend.LastError());
		return;
	}
	history4Valid = false;  // nothing of the sun's history survives an "Off" frame
	sigmaHistoryValid = false;
	if (!traced) {
		// (50f) The point history is decided in the next Prepass (kept when only the submission was missing: NotePointTrace).
		++frameIndex;
		return;
	}
	pointThisFrame = input.pointLights != nullptr && backend.GetStats().pointTracedLastFrame;
	if (input.pointLights && !pointThisFrame)
		NotePointStop(kPLDropNoPointList);  // (50l) the trace went out without the point lights
	pointSelector.Publish(pointThisFrame);
	if (!pointThisFrame) {
		pointK = 0;
		pointWideThisFrame = false;  // (48a)
		pointExtraThisFrame = false;  // (48c)
		pointRemThisFrame = false;  // (50n)
	}
	aoThisFrame = input.ao != nullptr && backend.GetStats().aoTracedLastFrame;
	reflectThisFrame = input.reflect != nullptr && backend.GetStats().reflectSubmittedLastFrame;  // (48d)
	flightLatch.aoTraced = aoThisFrame;  // (54f) the recorder's copy (DrawAmbientOcclusion consumes aoThisFrame)
	flightLatch.reflectTraced = reflectThisFrame;
	aoModeThisFrame = aoThisFrame ? std::clamp(settings.AOMode, 0, static_cast<int>(AOModeKind::Count) - 1) : -1;
	if (!aoThisFrame)
		aoHistoryValid = false;

	pending.active = true;
	pending.interior = false;
	pending.noSun = true;
	pending.traceSync = pointThisFrame;  // RTAO only: DrawAmbientOcclusion's wait covers the trace (as indoors)
	pending.splitSun = false;
	std::memcpy(pending.cbBytes.data(), &cb, sizeof(cb));
	pending.combineFlags = 0;
	pending.width = a_width;
	pending.height = a_height;
	pending.writeSSS = pending.penumbra = pending.spatial = pending.half = pending.sigma = pending.sssNonRT = false;
	pending.debug = debug;
	pending.camera[0] = a_camX;
	pending.camera[1] = a_camY;
	pending.camera[2] = a_camZ;
	std::memcpy(pending.viewProj, &fb.GetCameraViewProj(0), sizeof(pending.viewProj));
	std::memcpy(pending.invViewProj, &fb.GetCameraViewProjInverse(0), sizeof(pending.invViewProj));  // (50g) PointDenoiseV2CS PL_MATCH
	std::memcpy(pending.viewProjUnjittered, &fb.GetCameraViewProjUnjittered(0), sizeof(pending.viewProjUnjittered));

	activeThisFrame = true;
	status = Status::Active;
	statusReason = pointThisFrame ? (aoThisFrame ? "sun Off: point lights + RTAO" : "sun Off: point lights") : (aoThisFrame ? "sun Off: RTAO" : "sun Off");
	++frameIndex;
}

void RayTracing::FinishFrame()
{
	// (45l) The D3D11 side of a traced frame. GPU-side ordering only: nothing here waits on the CPU.
	if (!pending.active)
		return;
	pending.active = false;
	const std::int64_t start = Qpc();
	auto* context = globals::d3d::context;
	auto* timers = Util::GpuPassTimers::GetSingleton();
	auto* renderer = globals::game::renderer;
	auto& mask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];
	auto* screenSpaceShadows = &globals::features::screenSpaceShadows;
	const std::uint32_t width = pending.width, height = pending.height;
	const UINT groupsX = (width + 7) / 8, groupsY = (height + 7) / 8;

	// 1. The D3D11 queue waits for the trace (on the GPU). Timed: the GPU stall it causes.
	// (46h) Not on an interior frame that traced RTAO only: nothing here reads the trace then, and the AO list behind it on
	// the same queue signals the second fence after it, so DrawAmbientOcclusion's wait covers it (rt_sync is not extended).
	// (46m) Split Trace Sync: here the sun alone; the point lights' part right before their denoiser (step 5).
	if (pending.traceSync) {
		timers->Begin(Util::GpuBucket::RayTracingSync);
		if (pending.splitSun)
			backend.WaitForSun();
		else
			backend.WaitForTrace();
		timers->End(Util::GpuBucket::RayTracingSync);
		ScheduleDone(Schedule::Step::kTrace);  // (S3.3 C2)
		if (!pending.splitSun && pointThisFrame)
			ScheduleDone(Schedule::Step::kPoint);
	}
	// Every return before step 5 still leaves no point-light wait behind: the next trace (RunFrame) takes it first.
	// (47n) A sun "Off" frame needs no MaskTemp (nothing is combined into the mask).
	if (backend.HasFailed() || !mask.texture || !mask.SRV || (!maskTemp && !pending.noSun)) {
		// (50f) Counted, and this frame's light tags withdrawn (nothing is bound for them: every reader falls back anyway, now also by tag).
		if (pointThisFrame) {
			pointDrop = kPLDropFinishFrame;
			pointSelector.Publish(false);
		}
		++finishFrameEarlyOuts;
		if (backend.HasFailed())
			Disable(Status::Failed, backend.LastError());
		history4Valid = false;
		sigmaHistoryValid = false;
		return;
	}
	if (pending.interior || pending.noSun) {
		// (46c) Indoors: the point lights only (denoiser, pixel shader binding), then the engine shadow lights' mask channels.
		// (47n) Outdoors with the sun "Off": the point lights only (their mask channels are not written outdoors, as with the sun).
		if (pointThisFrame) {
			try {
				FinishPointLights();
			} catch (const std::exception& e) {
				SwitchOffPointLights(std::format("exception in the denoiser: {}", e.what()));
			}
		}
		BindHairLayer();  // (53aj) the trace was waited for in step 1
		BindRefNormal();  // (U3-3) likewise
		if (pending.interior)
			WritePointMask(pointThisFrame && pointDenoised);
		interiorTracedLastFrame = pending.interior && pointThisFrame && pointDenoised;
		if (interiorTracedLastFrame) {
			for (const auto& entry : pointSelector.MaskEntries()) {
				skipCandidates.push_back(entry.light);
				skipEntries.push_back(entry);
			}
			std::sort(skipCandidates.begin(), skipCandidates.end());
			std::sort(skipEntries.begin(), skipEntries.end(),
				[](const RayTracingPointLights::MaskEntry& a, const RayTracingPointLights::MaskEntry& b) { return a.light < b.light; });
		}
		std::copy_n(pending.viewProj, 16, prevViewProj);
		std::copy_n(pending.invViewProj, 16, prevInvViewProj);  // (50g)
		std::copy_n(pending.viewProjUnjittered, 16, prevViewProjUnjittered);
		std::copy_n(pending.camera, 3, prevCamera);
		prevCameraValid = true;
		combinedThisFrame = true;
		if (pending.debug)
			lastOverlayFrame = frameIndex - 1;
		cpuLast.d3d11 += static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
		return;
	}
	CombineCB cb;
	std::memcpy(&cb, pending.cbBytes.data(), sizeof(cb));
	std::uint32_t combineFlags = pending.combineFlags;
	auto setFlags = [&]() {
		RayTracingDenoiseCB::SetCombineFlags(cb, combineFlags);  // (R9 step 2) the pure fill (DenoiseCB.h)
		UpdateCombineCB(cb);
	};
	// (U1-3) Every frame but the coverage debug views' (their class owns Visibility.y): the trace's no-answer codes are there to be read (the old
	// rules never write one, so reading them changes nothing there).
	if (!(pending.sunTraceFlags & kFlagCoverage)) {
		combineFlags |= kCombineFlagSunCodes;
		setFlags();
	}
	ID3D11Buffer* cbs[1] = { combineCB->CB() };

	// 2. (45k) Screen Space Shadows "non-RT casters only", now that the trace marked the traced casters.
	if (pending.sssNonRT && sssClaimed) {
		// (47r) Tile Mask for RT Casters: the per-tile summary first (timed with Screen Space Shadows: its cost is theirs).
		ID3D11ShaderResourceView* casterTiles = MakeSSSCasterTiles();  // (48o) always on
		// (54n F) "Screen Space Shadows: Skip Ray-Traced Casters": an occluder sample the trace marked (kOutRtSurface: in the RT scene, world
		// or character, hair and cut-outs included) casts no screen-space shadow at any distance: contact range 0 (bend_sss_gpu
		// SSS_RT_CASTER_FILTER cuts it once (i + 1) x world_per_sample > 0, i.e. always). The sun ray of the RT scene is the only answer for
		// those occluders; non-RT casters (grass, terrain, untraced objects) keep the full march. Off: 54m (RT Caster Contact Length).
		const float contactScale = settings.SssSkipRtCasters ? 0.0f : settings.RtContactScale;
		screenSpaceShadows->DrawDeferred(backend.VisibilitySRV(), contactScale, pending.biasConstant, pending.biasPerUnit, casterTiles);
		sssDrawnFrame = globals::state->frameCount;
		sssDrawnSkip = settings.SssSkipRtCasters;
		sssClaimed = false;
	}

	// 3. (45k) Denoiser Penumbra: tiles, then the horizontal and vertical penumbra filter of this frame
	// ((45l) at half resolution with the half input the tile pass writes).
	if (pending.spatial) {
		auto* tileShader = GetShader(denoiseTileCS, L"Data\\Shaders\\RayTracing\\DenoiseTileCS.hlsl", "DenoiseTileCS");
		auto* hShader = pending.half ? GetShaderDefined(denoiseHalfHCS, L"Data\\Shaders\\RayTracing\\DenoiseSpatialCS.hlsl", "DenoiseSpatialCS (half)", "DENOISE_HALF") :
		                               GetShaderDefined(denoiseHCS, L"Data\\Shaders\\RayTracing\\DenoiseSpatialCS.hlsl", "DenoiseSpatialCS", nullptr);
		auto* vShader = pending.half ? GetShaderDefined(denoiseHalfVCS, L"Data\\Shaders\\RayTracing\\DenoiseSpatialCS.hlsl", "DenoiseSpatialCS (half, vertical)", "DENOISE_HALF,DENOISE_VERTICAL") :
		                               GetShaderDefined(denoiseVCS, L"Data\\Shaders\\RayTracing\\DenoiseSpatialCS.hlsl", "DenoiseSpatialCS (vertical)", "DENOISE_VERTICAL");
		if (!tileShader || !hShader || !vShader) {
			// (R9 D-15) Session-only: the saved Denoiser is never changed.
			sunPenumbraFault = "a shader did not compile (see the log)";
			logger::warn("[RayTracing] Denoiser Penumbra: a shader did not compile; the sun runs without Penumbra this session (Sun page: Retry Penumbra)");
			history4Valid = false;
			combineFlags &= ~(kFlagPenumbra | kFlagHistoryValid | kFlagSpatial | kFlagDenoiseHalf);
			pending.penumbra = false;
			setFlags();
		} else {
			context->CSSetConstantBuffers(0, 1, cbs);
			ID3D11UnorderedAccessView* nullUavs[2]{};
			timers->Begin(Util::GpuBucket::RayTracingDenoise);
			{
				ID3D11ShaderResourceView* srvs[2] = { backend.VisibilitySRV(), backend.DepthMaskSRV() };
				ID3D11UnorderedAccessView* uavs[2] = { denoiseTiles.uav.get(), pending.half ? denoiseHalfIn.uav.get() : nullptr };
				context->CSSetShaderResources(0, 2, srvs);
				context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
				context->CSSetShader(tileShader, nullptr, 0);
				context->Dispatch(groupsX, groupsY, 1);
				context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
			}
			timers->End(Util::GpuBucket::RayTracingDenoise);
			timers->Begin(Util::GpuBucket::RayTracingDenoiseFilter);
			const UINT fx = pending.half ? ((width + 1) / 2 + 7) / 8 : groupsX, fy = pending.half ? ((height + 1) / 2 + 7) / 8 : groupsY;
			// (U1-3) t3: the trace's output at full resolution for both full-resolution passes (DenoiseSpatialCS SunCodes: a pixel without an answer
			// is no sample of its neighbours); the half passes read the half input, which the tile pass made without them.
			ID3D11ShaderResourceView* sunCodes = pending.half ? nullptr : backend.VisibilitySRV();
			ID3D11ShaderResourceView* nullSrvs4[4]{};
			{
				ID3D11ShaderResourceView* srvs[4] = { pending.half ? denoiseHalfIn.srv.get() : backend.VisibilitySRV(), backend.DepthMaskSRV(), denoiseTiles.srv.get(), sunCodes };
				ID3D11UnorderedAccessView* uav = denoiseH.uav.get();
				context->CSSetShaderResources(0, 4, srvs);
				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				context->CSSetShader(hShader, nullptr, 0);
				context->Dispatch(fx, fy, 1);
				context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
				context->CSSetShaderResources(0, 4, nullSrvs4);
			}
			{
				ID3D11ShaderResourceView* srvs[4] = { denoiseH.srv.get(), backend.DepthMaskSRV(), denoiseTiles.srv.get(), sunCodes };
				ID3D11UnorderedAccessView* uav = denoiseOut.uav.get();
				context->CSSetShaderResources(0, 4, srvs);
				context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
				context->CSSetShader(vShader, nullptr, 0);
				context->Dispatch(fx, fy, 1);
				context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
				context->CSSetShaderResources(0, 4, nullSrvs4);
			}
			timers->End(Util::GpuBucket::RayTracingDenoiseFilter);
		}
	}

	// 3b. (45l) Denoiser NRD SIGMA.
	if (pending.sigma) {
		timers->Begin(Util::GpuBucket::RayTracingSigma);
		const bool ok = RunSigma(pending.toSun);
		timers->End(Util::GpuBucket::RayTracingSigma);
		if (!ok) {
			// This frame: the small filter instead; the history restarts.
			combineFlags &= ~kFlagSigma;
			cb.Band[1] = static_cast<float>(lastQuality.smallFilterRadius);
			setFlags();
		}
	}
	const bool penumbraActive = (combineFlags & kFlagPenumbra) != 0u;
	const bool sigmaActive = (combineFlags & kFlagSigma) != 0u;

	// 4. Merge into the engine's mask, Screen Space Shadows inside the traced area.
	timers->Begin(Util::GpuBucket::RayTracingCombine);
	{
		auto* combine = GetShader(combineCS, L"Data\\Shaders\\RayTracing\\CombineCS.hlsl", "CombineCS");
		const std::uint32_t read4 = history4Index, write4 = history4Index ^ 1u;
		const bool writeSSS = pending.writeSSS;
		// (47r) Sun: Fast Path for Uniform Tiles: the denoiser's tiles at t6 (Penumbra, this frame's tile pass ran).
		const bool uniformTiles = penumbraActive && (combineFlags & kFlagSpatial) && !sigmaActive && denoiseTiles.srv;
		if (uniformTiles) {
			combineFlags |= kCombineFlagUniformTiles;
			setFlags();
		}
		// (47y) Moving Characters: Keep Shadow History: last frame's motion vectors at t7 (this frame's G-buffer is not drawn yet).
		ID3D11ShaderResourceView* motionSRV = (penumbraActive && (combineFlags & kCombineFlagMotionHistory)) ?
		                                          renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMOTION_VECTOR].SRV :
		                                          nullptr;
		if ((combineFlags & kCombineFlagMotionHistory) && !motionSRV) {
			combineFlags &= ~kCombineFlagMotionHistory;
			setFlags();
		}
		// (stage C, C4) Motion self-test: what the Penumbra combine is actually given (registered: camera + last frame's MVs).
		if (penumbraActive)
			Util::HistoryRegistry::NoteMotion(Util::HistoryRegistry::Row::kSun, (combineFlags & kCombineFlagMotionHistory) ? DenoiseRegistry::MotionSource::kCameraPlusLastFrameMV : DenoiseRegistry::MotionSource::kCamera);
		ID3D11ShaderResourceView* srvs[8] = { mask.SRV, backend.VisibilitySRV(), backend.DepthMaskSRV(), sigmaActive ? sigmaOut.srv.get() : nullptr,
			(combineFlags & kFlagSpatial) ? denoiseOut.srv.get() : nullptr, penumbraActive ? history4[read4].srv.get() : nullptr,
			uniformTiles ? denoiseTiles.srv.get() : nullptr, motionSRV };
		// (U1-3) The "fallen back" plane (u3), the mask's work size, made on first use (a failure leaves Lighting's t66 unbound: read as 0, every
		// pixel of the area answered, as before).
		{
			D3D11_TEXTURE2D_DESC maskDescNow{};
			maskTemp->GetDesc(&maskDescNow);
			if (!sunFallback.texture || sunFallbackWidth != maskDescNow.Width || sunFallbackHeight != maskDescNow.Height) {
				sunFallback = {};
				sunFallbackWidth = sunFallbackHeight = 0;
				if (CreateDenoiseTexture(this, sunFallback.texture, sunFallback.srv, sunFallback.uav, maskDescNow.Width, maskDescNow.Height, DXGI_FORMAT_R8_UNORM, "RayTracing SunFallback")) {
					sunFallbackWidth = maskDescNow.Width;
					sunFallbackHeight = maskDescNow.Height;
				} else {
					sunFallback = {};
				}
			}
			ID3D11ShaderResourceView* nullPs60[1]{};
			context->PSSetShaderResources(66, 1, nullPs60);  // a UAV write needs it unbound (bound again below)
		}
		ID3D11UnorderedAccessView* uavs[5] = {
			maskTempUAV.get(),
			writeSSS ? screenSpaceShadows->screenSpaceShadowsTexture->uav.get() : nullptr,
			pending.debug ? debugColorUAV.get() : nullptr,
			sunFallback.uav.get(),
			penumbraActive ? history4[write4].uav.get() : nullptr
		};
		// Screen Space Shadows bound its texture to PS t45 in its own Prepass; a UAV write needs it unbound.
		ID3D11ShaderResourceView* nullPs[1]{};
		if (writeSSS)
			context->PSSetShaderResources(45, 1, nullPs);
		context->CSSetConstantBuffers(0, 1, cbs);
		context->CSSetShaderResources(0, 8, srvs);
		context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
		context->CSSetShader(combine, nullptr, 0);
		context->Dispatch(groupsX, groupsY, 1);
		ID3D11ShaderResourceView* nullSrvs[8]{};
		ID3D11UnorderedAccessView* nullUavs[5]{};
		context->CSSetShaderResources(0, 8, nullSrvs);
		context->CSSetUnorderedAccessViews(0, 5, nullUavs, nullptr);
		if (penumbraActive) {
			history4Index = write4;
			history4Valid = true;
		}
		context->CSSetShader(nullptr, nullptr, 0);
		ID3D11Buffer* nullCb[1]{};
		context->CSSetConstantBuffers(0, 1, nullCb);
		if (writeSSS) {
			ID3D11ShaderResourceView* sssView = screenSpaceShadows->screenSpaceShadowsTexture->srv.get();
			context->PSSetShaderResources(45, 1, &sssView);
		}
		// (U1-3) The "fallen back" plane for Lighting's A1 owner of the sun (LightLimitFix.hlsli A1SunFallback, PS t66): read only while this
		// frame's mask is Ray Tracing's (A1SunOwnerBand.y > 0, set with this pass); the view left bound on other frames is never sampled.
		if (sunFallback.srv) {
			ID3D11ShaderResourceView* fallbackView = sunFallback.srv.get();
			context->PSSetShaderResources(66, 1, &fallbackView);
		}
		// Only the render area was written; the rest of the work texture is never read.
		D3D11_BOX box{ 0, 0, 0, width, height, 1 };
		context->CopySubresourceRegion(mask.texture, 0, 0, 0, 0, maskTemp.get(), 0, &box);
		sunMaskWrittenThisFrame = true;  // (47h) forward Lighting surfaces may check their depth against it (SunMaskDepthCheckActive)
		sunMaskFrame = globals::state->frameCount;
	}
	timers->End(Util::GpuBucket::RayTracingCombine);
	if (sunMaskWrittenThisFrame)
		ScheduleDone(Schedule::Step::kSunDenoise);  // (S3.3 C2) tiles + filter / SIGMA + combine into the mask
	// 5. (46m) Split Trace Sync: the rest of the trace (the point lights) before anything reads it.
	if (pending.splitSun) {
		timers->Begin(Util::GpuBucket::RayTracingSyncPoint);
		backend.WaitForTrace();
		timers->End(Util::GpuBucket::RayTracingSyncPoint);
		if (pointThisFrame)
			ScheduleDone(Schedule::Step::kPoint);  // (S3.3 C2)
		if (backend.HasFailed()) {
			Disable(Status::Failed, backend.LastError());
			return;
		}
	}
	// (46b) Point-light shadows: denoise, then bind them for the pixel shaders.
	if (pointThisFrame) {
		try {
			FinishPointLights();
		} catch (const std::exception& e) {
			SwitchOffPointLights(std::format("exception in the denoiser: {}", e.what()));
		}
	}
	BindHairLayer();  // (53aj) after the whole trace was waited for (step 1, or step 5 with Split Trace Sync)
	BindRefNormal();  // (U3-3) likewise
	// This frame's camera is the history's next time.
	std::copy_n(pending.viewProj, 16, prevViewProj);
	std::copy_n(pending.invViewProj, 16, prevInvViewProj);  // (50g)
	std::copy_n(pending.viewProjUnjittered, 16, prevViewProjUnjittered);
	std::copy_n(pending.camera, 3, prevCamera);
	prevCameraValid = true;
	combinedThisFrame = true;
	if (pending.debug)
		lastOverlayFrame = frameIndex - 1;
	cpuLast.d3d11 += static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
}

void RayTracing::DrawDebugOverlay()
{
	// (53p) Reflection Owner: the water follows this view (its chain colours in the owner palette; set before the water draws).
	WaterReflections::SetOwnerView(reflectDebugView == ReflectDebugView::Owner);
	if (reflectDebugView == ReflectDebugView::Owner) {
		DrawReflectionOwnerOverlay();
		return;
	}
	// (53p) "Characters: RT vs Screen": decoded straight from this frame's trace visibility (.y), outdoors, Sun Shadows Off and indoors
	// alike (indoors the trace ran as the character probe alone: SetCharacterProbe). Nothing else draws for this view.
	if (debugView == DebugView::CharVsScreen) {
		if (!RtWanted() || charProbeFrame != globals::state->frameCount || !backend.VisibilitySRV() || !combineCB)
			return;
		auto* overlayChar = GetShaderDefined(overlayCharCS, L"Data\\Shaders\\RayTracing\\OverlayCS.hlsl", "OverlayCS CHAR_VS_SCREEN", "CHAR_VS_SCREEN");
		const auto& target = globals::game::renderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]];
		if (!overlayChar || !target.UAV)
			return;
		// The trace waited for (the point lights / RTAO read it earlier this frame); the overlay needs only Size from the constants.
		backend.WaitForTrace();
		const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
		CombineCB lastCB{};
		std::memcpy(&lastCB, lastCombineCB.data(), sizeof(CombineCB));
		const CombineCB cb = RayTracingDenoiseCB::WithRenderSize(lastCB, static_cast<std::uint32_t>(renderSize.x), static_cast<std::uint32_t>(renderSize.y));  // (R9 step 2) pure fill
		UpdateCombineCB(cb);
		auto* context = globals::d3d::context;
		ID3D11Buffer* cbs[1] = { combineCB->CB() };
		ID3D11ShaderResourceView* srvs[1] = { backend.VisibilitySRV() };
		ID3D11UnorderedAccessView* uavs[1] = { target.UAV };
		context->CSSetConstantBuffers(0, 1, cbs);
		context->CSSetShaderResources(0, 1, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetShader(overlayChar, nullptr, 0);
		context->Dispatch((static_cast<UINT>(renderSize.x) + 7) / 8, (static_cast<UINT>(renderSize.y) + 7) / 8, 1);
		ID3D11ShaderResourceView* nullSrvs[1]{};
		ID3D11UnorderedAccessView* nullUavs[1]{};
		ID3D11Buffer* nullCb[1]{};
		context->CSSetShaderResources(0, 1, nullSrvs);
		context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		context->CSSetConstantBuffers(0, 1, nullCb);
		context->CSSetShader(nullptr, nullptr, 0);
		return;
	}
	// (46f) RTAO's views (Raw / Filtered / the split line) wrote debugColor this frame, whatever the shadow view.
	if (!(RtWanted() && (aoDebugDrawn || reflectDebugDrawn))) {  // (48a) or the reflection rays' view
		// (53z) The two character diagnostics draw late (DrawLateCharacterOverlay): nothing of theirs here.
		if (!RtWanted() || debugView == DebugView::Off || BlockerRecordView() || CharRecordView() || !combinedThisFrame ||
			lastOverlayFrame + 1 != frameIndex)
			return;
		// (46c) Indoors only the point-light views have content (nothing of the sun was traced or combined).
		if (interiorThisFrame && (debugView < DebugView::PLCandidates || !pointDenoised))
			return;
	}
	auto* overlay = GetShader(overlayCS, L"Data\\Shaders\\RayTracing\\OverlayCS.hlsl", "OverlayCS");
	auto* renderer = globals::game::renderer;
	const auto& main = renderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]];
	if (!overlay || !main.UAV || !debugColorSRV)
		return;
	auto* context = globals::d3d::context;
	ID3D11Buffer* cbs[1] = { combineCB->CB() };
	ID3D11ShaderResourceView* srvs[1] = { debugColorSRV.get() };
	ID3D11UnorderedAccessView* uavs[1] = { main.UAV };
	context->CSSetConstantBuffers(0, 1, cbs);
	context->CSSetShaderResources(0, 1, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetShader(overlay, nullptr, 0);
	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	context->Dispatch((static_cast<UINT>(renderSize.x) + 7) / 8, (static_cast<UINT>(renderSize.y) + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[1]{};
	ID3D11UnorderedAccessView* nullUavs[1]{};
	ID3D11Buffer* nullCb[1]{};
	context->CSSetShaderResources(0, 1, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	context->CSSetConstantBuffers(0, 1, nullCb);
	context->CSSetShader(nullptr, nullptr, 0);
}

void RayTracing::DrawLateReflectionOverlay()
{
	// (53o) Only for RT Shading vs Screen written this frame by the water SSR draw (Water Only): over the finished scene (water included).
	if (reflectDebugView != ReflectDebugView::ShadeVsScreen || reflectDebugWaterFrame != globals::state->frameCount || !RtWanted() || !debugColorSRV)
		return;
	auto* overlay = GetShader(overlayCS, L"Data\\Shaders\\RayTracing\\OverlayCS.hlsl", "OverlayCS");
	const auto& main = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	if (!overlay || !main.UAV || !combineCB)
		return;
	auto* context = globals::d3d::context;
	ID3D11Buffer* cbs[1] = { combineCB->CB() };
	ID3D11ShaderResourceView* srvs[1] = { debugColorSRV.get() };
	ID3D11UnorderedAccessView* uavs[1] = { main.UAV };
	context->CSSetConstantBuffers(0, 1, cbs);
	context->CSSetShaderResources(0, 1, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetShader(overlay, nullptr, 0);
	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	context->Dispatch((static_cast<UINT>(renderSize.x) + 7) / 8, (static_cast<UINT>(renderSize.y) + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[1]{};
	ID3D11UnorderedAccessView* nullUavs[1]{};
	ID3D11Buffer* nullCb[1]{};
	context->CSSetShaderResources(0, 1, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	context->CSSetConstantBuffers(0, 1, nullCb);
	context->CSSetShader(nullptr, nullptr, 0);
}

// ---------------------------------------------------------------------------------------------
// (53z) Ray-tracing occluder diagnostics: Debug Views "Characters: Shadow Blockers" / "Characters: RT Geometry" and the Ray Probe.
// The production traces' debug variants (Shaders/DebugTools.hlsli) record what they decided; this draws the per-pixel record over the
// finished scene and writes the probe record. Precedent: UE5 ray-tracing debug view modes, Nsight AS viewer, PIX pixel history.
// ---------------------------------------------------------------------------------------------

namespace
{
	struct CharDebugConstants
	{
		float InvViewProj[16];     // the trace's (camera-relative)
		float Spheres[8];          // the characters' bounds (camera-relative xyz, radius; 0 = none)
		std::uint32_t Size[4];     // render width, height, view (RayProbe::kView*; 0 = crosshair only), flags (1 crosshair)
		std::uint32_t Params[4];   // class filter (RT Geometry), unused
	};
	static_assert(sizeof(CharDebugConstants) % 16 == 0);
}

bool RayTracing::DebugToolsWanted() const
{
	return BlockerRecordView() || CharRecordView() || rayProbeEnabled;  // (54e) + Deciding Family
}

void RayTracing::RequestRayProbe()
{
	rayProbeRequested.store(true);
}

void RayTracing::FillDebugTools(RayTracingRT::FrameInput& a_input)
{
	// Off: nothing (the normal variants run; the backend's debug resources are released once).
	if (!DebugToolsWanted()) {
		if (dbgToolsActive) {
			backend.ReleaseDebugTools();
			dbgToolsActive = false;
		}
		rayProbeRequested.store(false);
		rayProbeWaiting = false;
		return;
	}
	dbgToolsActive = true;
	auto& d = a_input.debugTools;
	d.on = true;
	std::uint32_t view = RayProbe::kViewNone, light = 0, filter = 0;
	if (BlockerRecordView()) {  // (54e) Deciding Family reads the same record
		view = RayProbe::kViewBlockers;
		light = static_cast<std::uint32_t>(std::clamp(dbgBlockerLight, 0, 7));
	} else if (debugView == DebugView::CharRtGeometry) {
		view = RayProbe::kViewGeometry;
		filter = static_cast<std::uint32_t>(std::clamp(dbgGeometryClass, 0, static_cast<int>(RayProbe::kPartPhysics)));
	} else if (debugView == DebugView::CharReceiver) {  // (U1-2) the sun trace's debug variant writes the record
		view = RayProbe::kViewReceiver;
		light = RayProbe::kLightSun;
	}
	const bool probe = rayProbeEnabled && rayProbeRequested.load() && !rayProbeWaiting && !backend.ProbeInFlight() && a_input.renderWidth > 0 &&
	                   a_input.renderHeight > 0;
	if (probe) {
		rayProbeRequested.store(false);
		d.probe = true;
		d.serial = ++rayProbeSerial;
		d.probeX = a_input.renderWidth / 2;
		d.probeY = a_input.renderHeight / 2;
		rayProbeMeta.camera[0] = a_input.cameraX;
		rayProbeMeta.camera[1] = a_input.cameraY;
		rayProbeMeta.camera[2] = a_input.cameraZ;
		if (rayProbeLabelFrame != globals::state->frameCount)
			rayProbeMeta.lights.clear();  // no point selection this frame: no traced slot to name
		rayProbeWaiting = true;
		rayProbeWaitFrames = 0;
		rayProbeStatus = std::format("Ray Probe #{}: traced, waiting for the read-back...", d.serial);
		// (53ax) Milliseconds in the name (presses within one second overwrote each other) and a 512 x 512 centre crop of this frame's
		// presented image next to the txt / json, with the same base name.
		rayProbeStamp = Util::Screenshot::MakeStamp();
		if (const auto logDir = logger::log_directory())
			Util::Screenshot::RequestCrop(*logDir / "CommunityShaders" / "Perf" / std::format("ray-probe-{}.png", rayProbeStamp), 512);
	}
	d.mode = RayProbe::MakeMode(view, light, probe, filter);
	std::memcpy(dbgInvViewProj, a_input.constants.invViewProj, sizeof(dbgInvViewProj));
	std::copy_n(a_input.constants.spheres, 8, dbgSpheres);
	dbgRenderWidth = a_input.renderWidth;
	dbgRenderHeight = a_input.renderHeight;
}

void RayTracing::NoteDebugTools(const RayTracingRT::FrameInput& a_input, bool a_traced)
{
	if (!a_input.debugTools.on)
		return;
	const std::uint32_t written = a_traced ? backend.DebugPixelWritten() : 0u;
	if (written != 0u) {
		dbgPixelFrame = globals::state->frameCount;
		dbgPixelView = written;
	}
	// A probe frame that traced nothing (Ray Tracing not running at that pixel) comes back at once.
	if (a_input.debugTools.probe && !backend.ProbeInFlight()) {
		RayProbe::Capture none;
		if (!backend.TakeProbeResult(none)) {
			rayProbeWaiting = false;
			rayProbeStatus = std::format("Ray Probe #{}: nothing was traced on that frame (no sun or point-light trace ran here); no file written",
				a_input.debugTools.serial);
		}
	}
}

void RayTracing::PollRayProbe()
{
	if (!rayProbeWaiting)
		return;
	RayProbe::Capture capture;
	if (!backend.TakeProbeResult(capture)) {
		if (++rayProbeWaitFrames > 600) {
			rayProbeWaiting = false;
			rayProbeStatus = "Ray Probe: the read-back did not arrive (the trace was dropped); press the key again";
		}
		return;
	}
	rayProbeWaiting = false;
	capture.lights = std::move(rayProbeMeta.lights);
	std::copy_n(rayProbeMeta.camera, 3, capture.camera);
	rayProbeMeta = {};
	RayProbe::Header header;
	header.build = BuildLabel::kBuild;
	{
		const auto now = std::chrono::system_clock::now();
		const std::time_t t = std::chrono::system_clock::to_time_t(now);
		std::tm local{};
		localtime_s(&local, &t);
		char text[32];
		std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &local);
		header.time = text;
	}
	const auto location = Util::FrameTrace::CurrentLocation();
	header.location = std::format("{} {} ({}, {}, {}), weather {}, hour {:.2f}{}", location.interior ? "interior" : location.world, location.cell, location.x,
		location.y, location.z, location.weather, location.hour, location.interior ? "" : " (exterior)");
	header.rayTracing = DescribeForProfile();
	try {
		json settingsJson;
		SaveSettings(settingsJson);
		header.settings = settingsJson;
	} catch (...) {
	}
	auto result = std::make_shared<RayProbe::Result>(RayProbe::Decode(capture, header));
	rayProbeStatus = result->mismatches.empty() ? std::format("Ray Probe #{}: written (self-check OK)", capture.serial) :
	                                              std::format("Ray Probe #{}: written -- SELF-CHECK MISMATCH: {}", capture.serial, result->mismatches.front());
	if (!result->mismatches.empty())
		logger::warn("[RayTracing] Ray Probe #{}: {} self-check mismatch(es): {}", capture.serial, result->mismatches.size(), result->mismatches.front());
	const auto dir = logger::log_directory();
	if (!dir) {
		rayProbeStatus = "Ray Probe: no log directory; nothing written";
		return;
	}
	std::filesystem::path path = *dir / "CommunityShaders" / "Perf";
	// (53ax) The stamp made when the probe frame was staged (milliseconds; the centre crop has the same base name).
	const std::string stamp = rayProbeStamp.empty() ? Util::Screenshot::MakeStamp() : rayProbeStamp;
	rayProbeStamp.clear();
	// The files on a worker thread (the record can hold a few hundred candidates).
	std::thread([result, path, name = stamp]() {
		std::string error;
		if (!RayProbe::WriteFiles(*result, path, name, error))
			logger::warn("[RayTracing] Ray Probe: {}", error);
		else
			logger::info("[RayTracing] Ray Probe written: ray-probe-{}.json / .txt ({})", name, result->summary);
	}).detach();
	rayProbeStatus += std::format(" -- ray-probe-{}.json / .txt / .png in SKSE\\CommunityShaders\\Perf", stamp);
}

void RayTracing::DrawLateCharacterOverlay()
{
	// After the forward pass (hair, see-through surfaces) and before upscaling: the per-pixel record of this frame's trace (Shadow Blockers / RT
	// Geometry) and the Ray Probe's crosshair. Afterwards the record is cleared, so pixels the next trace does not reach read "not written".
	PollRayProbe();
	if (!loaded || !globals::state)
		return;
	const bool view = (BlockerRecordView() || CharRecordView()) && dbgPixelFrame == globals::state->frameCount &&
	                  backend.DebugPixelSRV() != nullptr;
	const bool crosshair = rayProbeEnabled;
	if (!view && !crosshair)
		return;
	auto* overlay = GetShaderDefined(overlayDbgCS, L"Data\\Shaders\\RayTracing\\OverlayCS.hlsl", "OverlayCS CHAR_DEBUG", "CHAR_DEBUG");
	auto* renderer = globals::game::renderer;
	const auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	const auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	if (!overlay || !main.UAV || !depth.depthSRV)
		return;
	if (!dbgOverlayCB)
		dbgOverlayCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<CharDebugConstants>());
	if (view)
		backend.WaitForTrace();  // the record is this frame's trace output (normally waited for long before)
	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	CharDebugConstants cb{};
	std::memcpy(cb.InvViewProj, dbgInvViewProj, sizeof(cb.InvViewProj));
	std::copy_n(dbgSpheres, 8, cb.Spheres);
	cb.Size[0] = static_cast<std::uint32_t>(renderSize.x);
	cb.Size[1] = static_cast<std::uint32_t>(renderSize.y);
	cb.Size[2] = view ? (debugView == DebugView::CharFamily && dbgPixelView == RayProbe::kViewBlockers ? 3u : (dbgPixelView == RayProbe::kViewReceiver ? 4u : dbgPixelView)) : 0u;  // (54e) 3 = Deciding Family; (U1-2) 4 = Receiver Match (OverlayCS)
	cb.Size[3] = crosshair ? 1u : 0u;
	cb.Params[0] = debugView == DebugView::CharRtGeometry ? static_cast<std::uint32_t>(std::clamp(dbgGeometryClass, 0, 15)) : 0u;
	dbgOverlayCB->Update(cb);
	auto* context = globals::d3d::context;
	// The depth is read as an SRV: nothing of the output merger may hold it (or the scene) meanwhile.
	ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT]{};
	ID3D11DepthStencilView* dsv = nullptr;
	context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv);
	context->OMSetRenderTargets(0, nullptr, nullptr);
	ID3D11Buffer* cbs[1] = { dbgOverlayCB->CB() };
	ID3D11ShaderResourceView* srvs[2] = { view ? backend.DebugPixelSRV() : nullptr, depth.depthSRV };
	ID3D11UnorderedAccessView* uavs[1] = { main.UAV };
	context->CSSetConstantBuffers(1, 1, cbs);
	context->CSSetShaderResources(1, 2, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetShader(overlay, nullptr, 0);
	context->Dispatch((cb.Size[0] + 7) / 8, (cb.Size[1] + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[2]{};
	ID3D11UnorderedAccessView* nullUavs[1]{};
	ID3D11Buffer* nullCb[1]{};
	context->CSSetShaderResources(1, 2, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	context->CSSetConstantBuffers(1, 1, nullCb);
	context->CSSetShader(nullptr, nullptr, 0);
	context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, dsv);
	for (auto* rtv : rtvs)
		if (rtv)
			rtv->Release();
	if (dsv)
		dsv->Release();
	if (view && backend.DebugPixelUAV()) {
		const UINT zero[4] = { 0, 0, 0, 0 };
		context->ClearUnorderedAccessViewUint(backend.DebugPixelUAV(), zero);
	}
}

// (53p) "Reflection Owner" (Reflections > Diagnostics > Reflection Debug View): the land part. The SSRT specular march wrote its owner mix
// into ownerTex (u3, ReflectOwnerUAV); OverlayCS REFLECTION_OWNER draws every non-sky pixel: that mix (or the dynamic cubemap where the march
// did not run / found nothing: DeferredCompositeCS's fallback), grey where the surface has no reflectance, x the brightness of the
// reflectance (Fresnel x strength). Water draws itself afterwards in the same palette (WaterReflections::SetOwnerView).
ID3D11UnorderedAccessView* RayTracing::ReflectOwnerUAV(std::uint32_t a_width, std::uint32_t a_height)
{
	if (reflectDebugView != ReflectDebugView::Owner || a_width == 0 || a_height == 0)
		return nullptr;
	auto* device = globals::d3d::device;
	auto* context = globals::d3d::context;
	if (!device || !context)
		return nullptr;
	if (!ownerTex || ownerWidth != a_width || ownerHeight != a_height) {
		ownerTex = nullptr;
		ownerUAV = nullptr;
		ownerSRV = nullptr;
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_width;
		desc.Height = a_height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		desc.SampleDesc = { 1, 0 };
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		if (FAILED(device->CreateTexture2D(&desc, nullptr, texture.put())) || FAILED(device->CreateUnorderedAccessView(texture.get(), nullptr, uav.put())) ||
			FAILED(device->CreateShaderResourceView(texture.get(), nullptr, srv.put()))) {
			logger::warn("[RayTracing] Reflection Owner: could not create its {}x{} texture; the land part stays undrawn", a_width, a_height);
			return nullptr;
		}
		Util::SetResourceName(texture.get(), "RayTracing ReflectionOwner");
		ownerTex = texture;
		ownerUAV = uav;
		ownerSRV = srv;
		ownerWidth = a_width;
		ownerHeight = a_height;
		ownerClearedFrame = UINT32_MAX;
	}
	if (ownerClearedFrame != globals::state->frameCount) {
		const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		context->ClearUnorderedAccessViewFloat(ownerUAV.get(), zero);
		ownerClearedFrame = globals::state->frameCount;
	}
	return ownerUAV.get();
}

void RayTracing::DrawReflectionOwnerOverlay()
{
	auto* overlay = GetShaderDefined(overlayOwnerCS, L"Data\\Shaders\\RayTracing\\OverlayCS.hlsl", "OverlayCS REFLECTION_OWNER", "REFLECTION_OWNER");
	auto* renderer = globals::game::renderer;
	const auto& target = renderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[0]];
	const auto& reflectance = renderer->GetRuntimeData().renderTargets[REFLECTANCE];
	const auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	if (!overlay || !target.UAV || !reflectance.SRV || !depth.depthSRV || !combineCB)
		return;
	// No march output this frame (SSRT specular off / not run): the texture is cleared so every reflecting pixel reads as the cubemap.
	if (ownerClearedFrame != globals::state->frameCount && ownerUAV) {
		const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		globals::d3d::context->ClearUnorderedAccessViewFloat(ownerUAV.get(), zero);
		ownerClearedFrame = globals::state->frameCount;
	}
	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	CombineCB lastCB{};
	std::memcpy(&lastCB, lastCombineCB.data(), sizeof(CombineCB));
	const CombineCB cb = RayTracingDenoiseCB::FillReflectionOwner(lastCB, static_cast<std::uint32_t>(renderSize.x), static_cast<std::uint32_t>(renderSize.y),
		globals::features::dynamicCubemaps.loaded, ownerSRV != nullptr);  // (R9 step 2) pure fill  // OverlayCS REFLECTION_OWNER: the composite's fallback is the dynamic cubemap
	UpdateCombineCB(cb);
	auto* context = globals::d3d::context;
	ID3D11Buffer* cbs[1] = { combineCB->CB() };
	ID3D11ShaderResourceView* srvs[3] = { ownerSRV.get(), reflectance.SRV, depth.depthSRV };
	ID3D11UnorderedAccessView* uavs[1] = { target.UAV };
	context->CSSetConstantBuffers(0, 1, cbs);
	context->CSSetShaderResources(0, 3, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetShader(overlay, nullptr, 0);
	context->Dispatch((static_cast<UINT>(renderSize.x) + 7) / 8, (static_cast<UINT>(renderSize.y) + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[3]{};
	ID3D11UnorderedAccessView* nullUavs[1]{};
	ID3D11Buffer* nullCb[1]{};
	context->CSSetShaderResources(0, 3, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	context->CSSetConstantBuffers(0, 1, nullCb);
	context->CSSetShader(nullptr, nullptr, 0);
}

// ---------------------------------------------------------------------------------------------
// (46b) Point-light shadows
// ---------------------------------------------------------------------------------------------

void RayTracing::SwitchOffPointLights(std::string a_reason)
{
	// Only the point lights: the sun keeps going. The page shows why; Retry (or ticking the box off and on) retries.
	// (46f) A runtime state, not the setting: a later save keeps the user's choice, and the next session tries again.
	pointOffReason = std::move(a_reason);
	pointAutoOff = true;
	pointSelector.Clear();
	pointR6.Clear();  // (R6)
	RayTracingSelectorMirror::Clear();  // (S3.1a C7) TEMPORARY
	pointThisFrame = false;
	pointHistoryValid = false;
	UnbindPointLights();
	logger::warn("[RayTracing] Point-light shadows switched off: {}", pointOffReason);
}

void RayTracing::UpdatePointLights()
{
	// Turned on (again) by the user (or Retry): an earlier automatic switch-off is forgotten.
	if (settings.PointLights && !pointRequested) {
		backend.ClearPointFault();
		pointOffReason.clear();
		pointAutoOff = false;
		pointV2ChainFailed = pointV2DecodeFailed = false;  // (S3.2 C8) the denoiser ladder tries again (its shaders compile again)
	}
	if (PointLightsOn() && !backend.PointFault().empty())
		SwitchOffPointLights(backend.PointFault());
	else if (PointLightsOn() && backend.IsReady() && !backend.PointAvailable())
		SwitchOffPointLights("the GPU driver did not accept the point-light ray query shader");
	pointRequested = settings.PointLights;
	// (46c) Interiors switched on (again) by the user: an earlier automatic switch-off is forgotten.
	if (settings.PointLightsInteriors && !interiorRequested) {
		interiorOffReason.clear();
		interiorAutoOff = false;
	}
	interiorRequested = settings.PointLightsInteriors;
	if (!PointLightsOn()) {
		pointSelector.Clear();
		pointR6.Clear();  // (R6)
		RayTracingSelectorMirror::Clear();  // (S3.1a C7) TEMPORARY
		if (pointVis[0].texture)
			ReleasePointDenoiser();
		if (backend.IsReady() && backend.PointBytes())
			backend.ReleasePointResources();
	}
}

void RayTracing::UnbindPointLights()
{
	UnbindContract();  // (S4) t54 / t58
	++vcInputGeneration;
	if (hairBound) {  // (53aj) t56
		ID3D11ShaderResourceView* nullHair = nullptr;
		globals::d3d::context->PSSetShaderResources(56, 1, &nullHair);
		hairBound = false;
	}
	if (refNormalBound) {  // (U3-3) t67
		ID3D11ShaderResourceView* nullRef = nullptr;
		globals::d3d::context->PSSetShaderResources(kRefNormalSlot, 1, &nullRef);
		refNormalBound = false;
	}
	if (!pointBound)
		return;
	ID3D11ShaderResourceView* nulls[4]{};
	globals::d3d::context->PSSetShaderResources(40, 4, nulls);  // (47i) + the water's t42 / t43
	globals::d3d::context->PSSetShaderResources(46, 1, nulls);  // (48a) slots 4 - 5
	globals::d3d::context->PSSetShaderResources(44, 1, nulls);  // (50n) the remainder ratio
	pointBound = false;
	pointRemBound = false;
}

// ---------------------------------------------------------------------------------------------
// (53aj) Hair: Own Shadow Rays (TraceHairCS; Lighting PointLightShadows.hlsli HairEntry / HairSun)
// ---------------------------------------------------------------------------------------------

void RayTracing::PrepareHair(RayTracingRT::FrameInput& a_input, const float a_traceRect[4])
{
	a_input.hair = nullptr;
	hairTagThisFrame = 0;
	// Hair in the BVH (Characters and Hair = Ray traced), the point root signature's resources (point-light shadows on), the shader.
	// (53aj B5) Or Advanced Skin's "Transmission Not Cut by Shadows" (the skin receivers' transmission visibility; Characters = Ray traced).
	const auto& skinFeature = globals::features::skin;
	const bool trans = skinFeature.loaded && skinFeature.settings.EnableSkin && skinFeature.settings.UseSSS && skinFeature.settings.TransmissionUnshadowed;
	const bool hairOwn = settings.HairOwnRays && settings.Hair;
	const bool wanted = (hairOwn || trans) && settings.Characters && PointLightsOn() && backend.HairPassAvailable();
	if (!wanted) {
		if (backend.HairLayerBytes() != 0)
			backend.ReleaseHairLayer();
		backend.ResetHairLayerFailure();  // (53ax) switching it off and on again retries a refused creation
		// (53ax) The menu status line: why it does not run.
		if (!(hairOwn || trans))
			hairStatus = settings.HairOwnRays ? "not running: Hair is not set to Ray traced" : "off";
		else if (!settings.Characters)
			hairStatus = "not running: Characters is not set to Ray traced";
		else if (!PointLightsOn())
			hairStatus = "not running: point-light shadows are off";
		else
			hairStatus = "not running: the hair shader / cut-out records are not available (see CommunityShaders.log)";
		return;
	}
	if (!a_input.skinDraws || a_input.skinDraws->empty()) {  // no character in the BVH this frame
		hairStatus = "waiting: no character in the ray-tracing scene this frame";
		return;
	}
	// No alpha-tested hair-class shape this frame (bald, helmets, hoods): no hair receivers to probe for (Lighting keeps the 53w rule).
	const bool hairFrame = hairOwn && std::any_of(a_input.skinDraws->begin(), a_input.skinDraws->end(), [](const RayTracingRT::SkinDraw& d) {
		return d.partClass == RayProbe::kPartHair && d.alphaInfo != RayTracingRT::kInvalidAlphaInfo;
	});
	if (!hairFrame && !trans) {
		hairStatus = "waiting: no cut-out hair on the characters this frame (bald, helmet, hood)";
		return;
	}
	const bool points = a_input.pointLights != nullptr;
	const bool sun = a_input.sun;
	if (!points && !sun) {
		hairStatus = "waiting: no traced point light or sun this frame";
		return;
	}
	const std::uint32_t width = std::max(a_input.renderWidth, 1u), height = std::max(a_input.renderHeight, 1u);
	if (!backend.EnsureHairLayer(width, height)) {
		hairStatus = backend.HairLayerFailure().empty() ? std::string("not running: the hair layer is not available") :
		                                                  std::format("NOT RUNNING: the hair layer could not be created ({})", backend.HairLayerFailure());
		return;
	}
	hairStatus = std::format("running: hair layer {}x{}{}{}", width, height, hairFrame ? ", hair receivers" : "", trans ? ", skin transmission receivers" : "");
	auto& c = hairInput.constants;
	std::uint32_t pointFlags = 0;
	if (points) {
		// The point trace's constants (matrix, rect, spheres, emitter radius, carrier clearance, beam cone): its slots are what the hair traces.
		c = pointInput.constants;
		std::memcpy(&pointFlags, &c.params[2], sizeof(pointFlags));
	} else {
		// The sun alone: the fields TraceHairCS reads besides the sun's.
		c = {};
		std::memcpy(c.invViewProj, a_input.constants.invViewProj, sizeof(c.invViewProj));
		std::copy_n(a_input.constants.renderSize, 4, c.renderSize);
		std::copy_n(a_traceRect, 4, c.rect);
		std::copy_n(a_input.constants.spheres, 8, c.spheres);
		c.bias[0] = kRayBiasConstant;
		c.bias[1] = kRayBiasPerUnit;
		c.bias[2] = kCharacterSelfShadowOffset;
		c.bias[3] = settings.PointLightsSize;
		c.extra[3] = std::clamp(settings.CarrierClearance, 0.0f, 64.0f);
		c.bounds[0] = -1e9f;
		c.bounds[1] = 1e9f;
		c.bounds[2] = kBeamRayMargin;
		if (settings.PointRRWhiteNoise && DenoiseRoute::PointWhiteNoise(EffectivePointDenoiser()))  // (S3.2 C2)
			pointFlags = kPointFlagWhiteNoise;
	}
	std::uint32_t flags = (points ? RayTracingRT::kHairFlagPoints : 0u) | (sun ? RayTracingRT::kHairFlagSun : 0u);
	if (auto* playerCamera = RE::PlayerCamera::GetSingleton(); playerCamera && playerCamera->IsInFirstPerson())
		flags |= RayTracingRT::kHairFlagFirstPerson;
	if (settings.VisReferenceRules && settings.VisHairCaster && settings.VisHairStochastic)  // (53af) C. for the wearer's own hair cards
		flags |= RayTracingRT::kHairFlagStoch;
	flags |= (hairFrame ? RayTracingRT::kHairFlagOwn : 0u) | (trans ? RayTracingRT::kHairFlagTrans : 0u);  // kHairFlagSkinMark: PrepareDepthMask
	// (53al2) Hair Shadow Density: other hair cards (and the own ones, VisOwnCutBlocks) shadow hair pixels by density x coverage, as everywhere else.
	if (settings.VisReferenceRules && settings.VisHairDensityOn)
		flags |= RayTracingRT::kHairFlagDensity | (static_cast<std::uint32_t>(std::lround(std::clamp(settings.VisHairDensity, 0.0f, 1.0f) * 255.0f)) << RayTracingRT::kHairDensityShift);
	if (!settings.VisCoverageStochastic)
		flags |= RayTracingRT::kHairFlagTransmit;  // (53ax)
	if (NewRayStart() && settings.NewRuleOneStart && backend.HairRulesAvailable()) {
		flags |= RayTracingRT::kHairFlagOneStart;  // (A2) One Start in Every Pass (the twin TraceHairRulesCS reads it)
		oneStartHairFrame = globals::state->frameCount;
	}
	const std::uint32_t tag = frameIndex % 255u + 1u;  // 1 - 255 (0 = the cleared layer)
	std::memcpy(&c.params[0], &flags, sizeof(float));
	c.params[1] = static_cast<float>(frameIndex % 1024 + 1024u * TraceRulesWord());  // (53az) + the rules word (TraceHairCS: the 53az cut-out policies)
	std::memcpy(&c.params[2], &pointFlags, sizeof(float));
	c.params[3] = static_cast<float>(tag);
	std::copy_n(a_input.constants.toSun, 3, c.sun);
	c.sun[3] = sun ? std::max(a_input.constants.toSun[3], 0.0f) : 0.0f;  // tan of the sun cone's half angle (the sun trace's)
	c.extra[0] = kMaxRayLength;
	hairInput.points = points;
	hairInput.sun = sun;
	hairTagThisFrame = tag;
	a_input.hair = &hairInput;
}

void RayTracing::BindRefNormal()
{
	// (U3-3, refout contract "character RT shadow" U3) After WaitForTrace: the reference normal its one writer pass traced this frame (Backend
	// RefNormalSRV: null when no pass wrote it -- Soft Terminator off, Character Table off, no trace) for Lighting's terminator term
	// (RayTracing/ShadingTerminator.hlsli RTTerminator, PS t67). Unbound (UnbindPointLights) it reads 0: no reference normal, the term is 1.
	ID3D11ShaderResourceView* view = SoftTerminatorInLighting() ? backend.RefNormalSRV() : nullptr;
	if (!view) {
		if (refNormalBound) {  // a frame without one: not last frame's
			ID3D11ShaderResourceView* nullRef = nullptr;
			globals::d3d::context->PSSetShaderResources(kRefNormalSlot, 1, &nullRef);
			refNormalBound = false;
		}
		return;
	}
	globals::d3d::context->PSSetShaderResources(kRefNormalSlot, 1, &view);
	refNormalBound = true;
	refNormalFrames += 1;
}

void RayTracing::BindHairLayer()
{
	// After WaitForTrace (FinishFrame): the hair pass of this frame's submission is done.
	if (hairTagThisFrame == 0 || !backend.HairRecordedLastFrame())
		return;
	ID3D11ShaderResourceView* view = backend.HairLayerSRV();
	if (!view)
		return;
	globals::d3d::context->PSSetShaderResources(56, 1, &view);
	hairBound = true;
	hairBoundTag = hairTagThisFrame;
	hairBoundFrame = globals::state ? globals::state->frameCount : 0u;
	++vcInputGeneration;  // (S4) the contract's records follow the hair layer
	ScheduleDone(Schedule::Step::kHairBind);  // (S3.3 C2)
}

std::uint32_t RayTracing::HairOwnStrictBits() const
{
	if (!loaded || !hairBound || !globals::state || hairBoundFrame != globals::state->frameCount)
		return 0u;
	return 16u | (hairBoundTag << 24);  // PointLightShadows.hlsli kStrictFlagHairOwn, the tag in bits 24 - 31
}

// ---------------------------------------------------------------------------------------------
// (47i) Point Light Shadows on Water: the water's distance after the water draws (next frame's trace input)
// ---------------------------------------------------------------------------------------------

void RayTracing::OnEndDeferred()
{
	waterEndDeferredFrame = globals::state ? globals::state->frameCount : 0u;
	if (pointCapture.Busy() && globals::state) [[unlikely]] {
		// (50h) Capture: what Lighting found at t40 / t41 / t46 once the deferred (G-buffer) draws are done.
		json bound = PointCaptureFrameState();
		pointCapture.Annotate(globals::state->frameCount, "state_after_deferred", std::move(bound));
	}
}

bool RayTracing::WaterTracking() const
{
	return pointWaterOn && PointLightsOn() && backend.PointWaterReady();
}

void RayTracing::OnDrawStatesApplied(ID3D11DeviceContext* a_context)
{
	// (R8) Water This Frame: a water draw reads this frame's water lights (t120 / t121) behind the fog fence (the fog list is submitted behind the
	// point lights, normally long done: a GPU-side wait). Without them this frame the views are unbound (Water.hlsl keeps the 47i path).
	if (waterOwnFrame != UINT32_MAX || waterOwnBound) {
		const auto* current = globals::state->currentShader;
		if (current && current->shaderType.get() == RE::BSShader::Type::Water) {
			const bool on = waterOwnFrame == globals::state->frameCount && backend.WaterOwnSRV();
			if (on && backend.FogFenceWaited11() < waterOwnFence) {  // (R8 telemetry) a wait the fog did not take first: fog_sync_gpu_ms too
				auto* timers = Util::GpuPassTimers::GetSingleton();
				timers->Begin(Util::GpuBucket::RayTracingFogSync);
				backend.WaitForFog(waterOwnFence);
				timers->End(Util::GpuBucket::RayTracingFogSync);
			}
			BindWaterOwn(a_context, on);
		}
	}
	// (53f) RT water reflections need the same prep (the water height for the next frame's water rays), with or without the point lights.
	const bool reflWater = ReflectWaterWanted() && backend.ReflectWaterReady();
	if (!WaterTracking() && !reflWater)
		return;
	const uint32_t frame = globals::state->frameCount;
	const auto* shader = globals::state->currentShader;
	if (shader && shader->shaderType.get() == RE::BSShader::Type::Water) {
		// (47l) Distant LOD water (Water technique 9, ShaderCache::WaterShaderTechniques::Lod) lies beyond the loaded cells, out of
		// every point-light source's reach (sources within PointLightsDistance of the camera, radius at most 4096): its distances
		// are never traced from nor matched. Frames that draw only LOD water skip the prep (and its depth copy).
		constexpr uint32_t kWaterTechniqueLod = 9;
		const bool lodOnly = waterLodSkip && ((globals::state->currentPixelDescriptor >> 11) & 0xF) == kWaterTechniqueLod;
		if (waterEndDeferredFrame == frame && !lodOnly) {
			waterSeenFrame = frame;
			waterPrepPending = true;
			// (47p) The water's bound for the prep gate.
			if (waterGateBoundsFrame != frame) {
				waterGateBoundsFrame = frame;
				waterGateBounds.clear();
			}
			if (const auto* pass = Batch39Engine::CurrentPass(); pass && pass->geometry && waterGateBounds.size() < 256)
				waterGateBounds.push_back(pass->geometry->worldBound);
			else
				waterGateBounds.push_back(RE::NiBound{ {}, -1.0f });  // unknown: always reachable
		}
		return;
	}
	if (waterPrepPending && waterSeenFrame == frame) {
		waterPrepPending = false;
		// (53f) Without the point lights' part only the water height is made (the point gate below does not apply to it).
		if (!WaterTracking()) {
			PrepWaterDistance(a_context, false, true);
			return;
		}
		// (47p) Skipped while no traced point light reaches any water drawn, this frame or the last (the next frame then traces
		// nothing from the water: exactly what it would trace when no light reaches it).
		if (PerfOptions::settings.WaterPrepGate) {
			bool reach = false;
			constexpr double kMargin = 1024.0;
			for (const auto& b : waterGateBounds) {
				if (!(b.radius >= 0.0f)) {
					reach = true;
					break;
				}
				for (const auto& l : waterGateLights) {
					const double dx = l[0] - b.center.x, dy = l[1] - b.center.y, dz = l[2] - b.center.z;
					const double r = l[3] + static_cast<double>(b.radius) + kMargin;
					if (dx * dx + dy * dy + dz * dz <= r * r) {
						reach = true;
						break;
					}
				}
				if (reach)
					break;
			}
			const bool skip = !reach && !waterGateReachLast;
			waterGateReachLast = reach;
			if (skip) {
				++waterGateSkips;
				if (reflWater)
					PrepWaterDistance(a_context, false, true);  // (53f) the water height still
				return;
			}
		} else {
			waterGateReachLast = true;
		}
		PrepWaterDistance(a_context, true, reflWater);
	}
}

void RayTracing::PrepWaterDistance(ID3D11DeviceContext* a_context, bool a_point, bool a_reflect)
{
	// (53f) a_point: the point lights' water distance (47i); a_reflect: the water height of RT water reflections (WaterPrepCS RT_REFLECT_WATER,
	// u1). One dispatch for both; the plain variant (point only) is unchanged.
	auto& main = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
	a_point = a_point && backend.PointWaterDistUAV() && waterRenderWidth != 0 && waterRenderHeight != 0;
	a_reflect = a_reflect && backend.ReflectWaterUAV() && reflWaterWidth != 0 && reflWaterHeight != 0 && !waterPrepReflectFailed;
	if (a_point && a_reflect && (waterRenderWidth != reflWaterWidth || waterRenderHeight != reflWaterHeight))
		a_reflect = false;  // sizes differ for a frame (a resize): the point part first
	if (!main.texture || !main.depthSRV || !backend.DepthMaskSRV() || (!a_point && !a_reflect))
		return;
	const std::uint32_t prepWidth = a_point ? waterRenderWidth : reflWaterWidth;
	const std::uint32_t prepHeight = a_point ? waterRenderHeight : reflWaterHeight;
	D3D11_TEXTURE2D_DESC desc{};
	main.texture->GetDesc(&desc);
	if (desc.SampleDesc.Count != 1)
		return;
	if (!waterDepthCopy || desc.Width != waterDepthCopyDesc.Width || desc.Height != waterDepthCopyDesc.Height || desc.Format != waterDepthCopyDesc.Format) {
		waterDepthCopy = nullptr;
		waterDepthCopySRV = nullptr;
		D3D11_TEXTURE2D_DESC copyDesc = desc;
		copyDesc.Usage = D3D11_USAGE_DEFAULT;
		copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		copyDesc.CPUAccessFlags = 0;
		copyDesc.MiscFlags = 0;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		main.depthSRV->GetDesc(&srvDesc);
		auto* device = globals::d3d::device;
		if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, waterDepthCopy.put())) ||
			FAILED(device->CreateShaderResourceView(waterDepthCopy.get(), &srvDesc, waterDepthCopySRV.put()))) {
			waterDepthCopy = nullptr;
			waterDepthCopySRV = nullptr;
			logger::warn("[RayTracing] Point Light Shadows on Water: could not create the depth copy ({}x{}, format {})", desc.Width, desc.Height, static_cast<int>(desc.Format));
			pointWaterOn = false;
			return;
		}
		waterDepthCopyDesc = desc;
	}
	ID3D11ComputeShader* shader = nullptr;
	ID3D11Buffer* constants = nullptr;
	if (a_reflect) {
		// (53f) The RT_REFLECT_WATER variant (the point distance at u0 too when a_point; unbound u0 drops its writes).
		// (53k) Compiled in the background (started by PrewarmReflectionShaders at the main menu / loading screens), never synchronously on a
		// visible frame: until it is ready there is no water height (no water rays this frame), as on a frame without water.
		if (!waterPrepReflectCS) {
			bool failed = false;
			if (!PollAsyncShader(waterPrepReflectAsync, waterPrepReflectCS, L"Data\\Shaders\\RayTracing\\WaterPrepCS.hlsl", { { "RT_REFLECT_WATER", "" } },
					"Ray Tracing WaterPrepCS (RT_REFLECT_WATER)", failed)) {
				if (failed) {
					logger::warn("[RayTracing] RT water reflections: WaterPrepCS (RT_REFLECT_WATER) did not compile; no water rays");
					waterPrepReflectFailed = true;
				}
				reflWaterValid = false;
				if (!a_point)
					return;
				a_reflect = false;
			}
		}
	}
	if (a_reflect) {
		if (!waterPrepReflectCB)
			waterPrepReflectCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<WaterPrepReflectConstants>());
		WaterPrepReflectConstants cb{};
		std::memcpy(cb.InvViewProj, reflWaterInvViewProj, sizeof(cb.InvViewProj));
		cb.RenderSize[0] = static_cast<float>(prepWidth);
		cb.RenderSize[1] = static_cast<float>(prepHeight);
		cb.RenderSize[2] = 1.0f / static_cast<float>(prepWidth);
		cb.RenderSize[3] = 1.0f / static_cast<float>(prepHeight);
		cb.Camera[2] = static_cast<float>(reflWaterCamZ);
		waterPrepReflectCB->Update(cb);
		shader = waterPrepReflectCS.get();
		constants = waterPrepReflectCB->CB();
	} else {
		if (!waterPrepCS) {
			NoteShaderCompile(L"Data\\Shaders\\RayTracing\\WaterPrepCS.hlsl", nullptr, "WaterPrepCS");  // (S3.3) prewarmed (G-c)
			waterPrepCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\RayTracing\\WaterPrepCS.hlsl", {}, "cs_5_0")));
			if (!waterPrepCS) {
				logger::warn("[RayTracing] Point Light Shadows on Water: WaterPrepCS did not compile; switched off");
				pointWaterOn = false;
				return;
			}
		}
		if (!waterPrepCB)
			waterPrepCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<WaterPrepConstants>());
		WaterPrepConstants cb{};
		std::memcpy(cb.InvViewProj, waterInvViewProj, sizeof(cb.InvViewProj));
		cb.RenderSize[0] = static_cast<float>(waterRenderWidth);
		cb.RenderSize[1] = static_cast<float>(waterRenderHeight);
		cb.RenderSize[2] = 1.0f / static_cast<float>(waterRenderWidth);
		cb.RenderSize[3] = 1.0f / static_cast<float>(waterRenderHeight);
		waterPrepCB->Update(cb);
		shader = waterPrepCS.get();
		constants = waterPrepCB->CB();
	}

	GpuBucketScope waterTimer(Util::GpuBucket::RayTracingWaterPrep);  // (47j) F7 water_prep_gpu_ms
	// (53f) This frame's reflection trace reads the water height texture: it must be done before it is rewritten (normally long done:
	// the water SSR draw already waited; no-op then).
	if (a_reflect)
		backend.WaitForReflections();
	// The depth as it is after the water (GPU copy in command order), then the water's distance where it lies in front of the
	// opaque depth (the trace's DepthMask).
	a_context->CopyResource(waterDepthCopy.get(), main.texture);
	ID3D11Buffer* cbs[1] = { constants };
	ID3D11ShaderResourceView* srvs[2] = { waterDepthCopySRV.get(), backend.DepthMaskSRV() };
	ID3D11UnorderedAccessView* uavs[2] = { a_point ? backend.PointWaterDistUAV() : nullptr, a_reflect ? backend.ReflectWaterUAV() : nullptr };
	a_context->CSSetConstantBuffers(0, 1, cbs);
	a_context->CSSetShaderResources(0, 2, srvs);
	a_context->CSSetUnorderedAccessViews(0, a_reflect ? 2 : 1, uavs, nullptr);
	a_context->CSSetShader(shader, nullptr, 0);
	a_context->Dispatch((prepWidth + 7) / 8, (prepHeight + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[2]{};
	ID3D11UnorderedAccessView* nullUavs[2]{};
	ID3D11Buffer* nullCbs[1]{};
	a_context->CSSetShaderResources(0, 2, nullSrvs);
	a_context->CSSetUnorderedAccessViews(0, a_reflect ? 2 : 1, nullUavs, nullptr);
	a_context->CSSetConstantBuffers(0, 1, nullCbs);
	a_context->CSSetShader(nullptr, nullptr, 0);
	// Binding the UAV unbound the pixel shaders' view of it: back for any later water draw this frame.
	if (a_point && pointBound && waterTraced) {
		ID3D11ShaderResourceView* views[2] = { backend.PointWaterVisSRV(), backend.PointWaterDistSRV() };
		a_context->PSSetShaderResources(42, 2, views);
	}
	if (a_point) {
		waterPrepFrame = globals::state->frameCount;
		waterDistValid = true;
	}
	if (a_reflect) {
		reflWaterPrepFrame = globals::state->frameCount;
		reflWaterValid = true;
	}
}

// (47j) RTAO: Smooth Normals. The trace runs after the depth prepass, before this frame's G-buffer: last frame's normals
// (NORMALROUGHNESS is cleared only in StartDeferred) reprojected by the camera and the motion vectors, checked against last
// frame's depth (the trace's DepthMask, before PrepareCS overwrites it) and blended toward the depth normal by that confidence.
void RayTracing::DispatchAONormal(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_prevDepth, std::uint32_t a_width,
	std::uint32_t a_height, bool a_writeDebug, bool a_reflect)
{
	auto* renderer = globals::game::renderer;
	auto& normal = renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS];
	auto& motion = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMOTION_VECTOR];
	// (47l) F7 rtao_normal_prep_gpu_ms: its own GPU bucket. Buckets do not nest and every caller (RunFrame, RunNoSunFrame, RunInteriorFrame,
	// and (47u) the deferred dispatch inside ExecuteFrame) is inside the Ray Tracing bucket's scope: that interval pauses around this one.
	auto* gpuTimers = Util::GpuPassTimers::GetSingleton();
	gpuTimers->End(Util::GpuBucket::RayTracing);
	gpuTimers->Begin(Util::GpuBucket::RayTracingAONormalPrep);
	ID3D11Buffer* cbs[1] = { aoNormalCB->CB() };
	ID3D11ShaderResourceView* srvs[4] = { a_depth, a_prevDepth, normal.SRV, motion.SRV };
	ID3D11UnorderedAccessView* uavs[2] = { backend.AONormalUAV(), a_writeDebug ? aoNormalDebug.uav.get() : nullptr };
	a_context->CSSetConstantBuffers(0, 1, cbs);
	a_context->CSSetShaderResources(0, 4, srvs);
	a_context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
	// (48a) RT reflections: the RT_REFLECT variant also reads last frame's REFLECTANCE (t4) and writes the reflection prep (u2).
	const bool reflect = a_reflect && aoNormalReflectCS && backend.ReflectPrepUAV();
	if (reflect) {
		// (53k) t5: last frame's screen-miss mask (only read with ReflectFlags.w bit 1).
		ID3D11ShaderResourceView* reflectSrvs[2] = { renderer->GetRuntimeData().renderTargets[REFLECTANCE].SRV, missMaskUsedThisFrame ? missMask.srv.get() : nullptr };
		ID3D11UnorderedAccessView* prep = backend.ReflectPrepUAV();
		a_context->CSSetShaderResources(4, 2, reflectSrvs);
		a_context->CSSetUnorderedAccessViews(2, 1, &prep, nullptr);
	}
	a_context->CSSetShader(reflect ? aoNormalReflectCS.get() : aoNormalCS.get(), nullptr, 0);
	a_context->Dispatch((a_width + 7) / 8, (a_height + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[6]{};
	ID3D11UnorderedAccessView* nullUavs[3]{};
	ID3D11Buffer* nullCbs[1]{};
	a_context->CSSetShaderResources(0, reflect ? 6 : 4, nullSrvs);
	a_context->CSSetUnorderedAccessViews(0, reflect ? 3 : 2, nullUavs, nullptr);
	gpuTimers->End(Util::GpuBucket::RayTracingAONormalPrep);
	gpuTimers->Begin(Util::GpuBucket::RayTracing);
	if (a_writeDebug)
		aoNormalDebugFrame = globals::state->frameCount;
	a_context->CSSetConstantBuffers(0, 1, nullCbs);
	a_context->CSSetShader(nullptr, nullptr, 0);
}

const char* RayTracing::SoftTerminatorWhyNot() const
{
	if (!settings.NewRuleSoftTerminator)
		return "off";
	if (!NewRayStart())
		return "the new rules' Ray Start (R1) is not in effect";
	// (U3-3) With Character Table on the term is Lighting's (RayTracing/ShadingTerminator.hlsli, the traces' reference normal): no shading normal prep.
	// Off (contract E2): the former trace-side term, which reads the prep.
	if (!NewCharacterTable() && !aoSmoothFault.empty())
		return "the shading normal prep failed this session (RTAO: Smooth Normals fault)";
	return nullptr;
}

const char* RayTracing::SunTransmitWhyNot() const
{
	if (!settings.NewRuleSunTransmit)
		return "off";
	if (!NewRayStart())
		return "the new rules' Ray Start (R1) is not in effect (the old sun rules keep the coin flip)";
	if (settings.VisCoverageStochastic)
		return "Clothing and Hair Shadows: Stochastic (Old) is on: every light keeps the coin flip";
	if (settings.SunShadows && EffectiveDenoiser() == DenoiserMode::Sigma)
		return "the sun is denoised by SIGMA, whose input is lit or shadowed (no partial light)";
	return nullptr;
}

const char* RayTracing::SkinMapWhyNot() const
{
	if (!settings.NewRuleSkinNormalMap)
		return "off";
	if (!NewRayStart())
		return "the new rules' Ray Start (R1) is not in effect";
	// (U3-1) Geometric visibility no longer reads the normal map: under the new rules with Character Table on the rule has no reader. Only the
	// switch-off arm of Character Table keeps it (contract E2) until the switch is removed (U6).
	if (NewCharacterTable())
		return "no reader: geometric visibility does not read the normal map with New Rules: Character Table on (the switch is kept until its removal)";
	if (!aoSmoothFault.empty())
		return "the shading normal prep failed this session (RTAO: Smooth Normals fault)";
	return nullptr;
}

const char* RayTracing::SkinFadeWhyNot() const
{
	if (!settings.NewRuleSkinNearFade)
		return "off";
	if (SkinMapWhyNot() != nullptr)
		return "Skin Facing From the Normal Map does not run (see its status)";
	return nullptr;
}

bool RayTracing::SkinMapSend()
{
	if (SkinMapWhyNot() != nullptr)
		return false;
	skinMapSentFrame = globals::state->frameCount;
	return true;
}

bool RayTracing::EarlyNormalPrepPossible(std::uint32_t a_width, std::uint32_t a_height)
{
	// (47u) Start Sun Trace Earlier: the normal prep may go behind the ready signal only when its "last frame's depth" can come from the
	// copy (aoPrevDepth holds exactly last frame's DepthMask, at the same size) and the after-ready fence exists. Otherwise the 47t order.
	if (!aoSmoothFault.empty() || !ResolveAOTier().smoothNormals || !aoPrevDepth || !aoPrevDepthSRV)
		return false;
	const std::uint32_t frame = globals::state->frameCount;
	if (aoPrevDepthFrame == UINT32_MAX || aoPrevDepthFrame + 1 != frame || aoNormalPrev.frame != aoPrevDepthFrame || aoNormalPrev.width != a_width ||
		aoNormalPrev.height != a_height)
		return false;
	auto* depthMask = backend.DepthMaskTexture();
	if (!depthMask)
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	depthMask->GetDesc(&desc);
	if (desc.Width != aoPrevDepthDesc.Width || desc.Height != aoPrevDepthDesc.Height || desc.Format != aoPrevDepthDesc.Format)
		return false;
	return backend.EnsureAfterReadyFence();
}

bool RayTracing::DispatchDeferredAONormal()
{
	// (47u) Inside ExecuteFrame, right after the D3D11 ready signal (or after it, when the frame never got that far): the normal prep with
	// last frame's depth from its copy, then this frame's DepthMask kept for the next one. True when the RTAO list reads what it wrote.
	if (!aoNormalDeferred.active)
		return false;
	aoNormalDeferred.active = false;
	auto* context = globals::d3d::context;
	DispatchAONormal(context, aoNormalDeferred.depth, aoPrevDepthSRV.get(), aoNormalDeferred.width, aoNormalDeferred.height, aoNormalDeferred.writeDebug,
		aoNormalDeferred.reflect);
	FinishDepthMaskFrame(aoNormalDeferred.width, aoNormalDeferred.height);
	return aoNormalsThisFrame || reflectPrepThisFrame;  // (48a) the reflection rays read it too
}

void RayTracing::FinishDepthMaskFrame(std::uint32_t a_width, std::uint32_t a_height)
{
	// (47u) After PrepareCS wrote this frame's DepthMask (and the normal prep read last frame's): remembered for the next frame's normal
	// prep, and -- with Start Sun Trace Earlier and Smooth Normals -- copied to aoPrevDepth (D3D11 only; the next frame's normal prep reads
	// it behind the ready signal while PrepareCS has already overwritten DepthMask). The copy reads DepthMask while the D3D12 traces read
	// it too (read / read).
	RememberAONormalFrame(a_width, a_height);
	auto* depthMask = backend.DepthMaskTexture();
	const bool wanted = aoSmoothFault.empty() && ResolveAOTier().smoothNormals && AOOn() && depthMask;
	if (!wanted) {
		aoPrevDepthFrame = UINT32_MAX;
		if (aoPrevDepth) {
			d3d11Bytes -= std::min<std::uint64_t>(d3d11Bytes, static_cast<std::uint64_t>(aoPrevDepthDesc.Width) * aoPrevDepthDesc.Height * 4);
			aoPrevDepth = nullptr;
			aoPrevDepthSRV = nullptr;
		}
		return;
	}
	D3D11_TEXTURE2D_DESC desc{};
	depthMask->GetDesc(&desc);
	if (!aoPrevDepth || desc.Width != aoPrevDepthDesc.Width || desc.Height != aoPrevDepthDesc.Height || desc.Format != aoPrevDepthDesc.Format) {
		if (aoPrevDepth)
			d3d11Bytes -= std::min<std::uint64_t>(d3d11Bytes, static_cast<std::uint64_t>(aoPrevDepthDesc.Width) * aoPrevDepthDesc.Height * 4);
		aoPrevDepth = nullptr;
		aoPrevDepthSRV = nullptr;
		D3D11_TEXTURE2D_DESC copyDesc = desc;
		copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		copyDesc.MiscFlags = 0;
		copyDesc.CPUAccessFlags = 0;
		copyDesc.Usage = D3D11_USAGE_DEFAULT;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		auto* device = globals::d3d::device;
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		if (!device || FAILED(device->CreateTexture2D(&copyDesc, nullptr, texture.put())) || FAILED(device->CreateShaderResourceView(texture.get(), &srvDesc, srv.put()))) {
			aoPrevDepthFrame = UINT32_MAX;
			logger::warn("[RayTracing] Start Sun Trace Earlier: could not create the depth copy ({}x{}); the normal prep keeps its old place", desc.Width, desc.Height);
			return;
		}
		Util::SetResourceName(texture.get(), "RayTracing RTAO PrevDepth");
		aoPrevDepth = texture;
		aoPrevDepthSRV = srv;
		aoPrevDepthDesc = desc;
		d3d11Bytes += static_cast<std::uint64_t>(desc.Width) * desc.Height * 4;
	}
	globals::d3d::context->CopyResource(aoPrevDepth.get(), depthMask);
	aoPrevDepthFrame = globals::state->frameCount;
}

bool RayTracing::CopyBodyPrevDepth(ID3D11DeviceContext* a_context, std::uint32_t a_width, std::uint32_t a_height)
{
	// (53v) No Shadow Ghost Next to Bodies: DepthMask still holds last frame's depth when PrepareCS wrote it last frame at this size; copied
	// (read / read with the D3D12 traces) so the tight mark can read it while it overwrites DepthMask. False: no previous depth this frame.
	auto* depthMask = backend.DepthMaskTexture();
	auto* device = globals::d3d::device;
	if (!depthMask || !device || !a_context || depthMaskFrame == UINT64_MAX || depthMaskFrame + 1 != globals::state->frameCount || depthMaskWidth != a_width ||
		depthMaskHeight != a_height)
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	depthMask->GetDesc(&desc);
	if (!bodyPrevDepth || desc.Width != bodyPrevDepthDesc.Width || desc.Height != bodyPrevDepthDesc.Height || desc.Format != bodyPrevDepthDesc.Format) {
		if (bodyPrevDepth)
			d3d11Bytes -= std::min<std::uint64_t>(d3d11Bytes, static_cast<std::uint64_t>(bodyPrevDepthDesc.Width) * bodyPrevDepthDesc.Height * 4);
		bodyPrevDepth = nullptr;
		bodyPrevDepthSRV = nullptr;
		D3D11_TEXTURE2D_DESC copyDesc = desc;
		copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		copyDesc.MiscFlags = 0;
		copyDesc.CPUAccessFlags = 0;
		copyDesc.Usage = D3D11_USAGE_DEFAULT;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = desc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		winrt::com_ptr<ID3D11Texture2D> texture;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, texture.put())) || FAILED(device->CreateShaderResourceView(texture.get(), &srvDesc, srv.put()))) {
			static bool warned = false;
			if (!std::exchange(warned, true))
				logger::warn("[RayTracing] No Shadow Ghost Next to Bodies: could not create the previous-depth copy ({}x{}); the mark runs without it", desc.Width, desc.Height);
			return false;
		}
		Util::SetResourceName(texture.get(), "RayTracing Body PrevDepth");
		bodyPrevDepth = texture;
		bodyPrevDepthSRV = srv;
		bodyPrevDepthDesc = desc;
		d3d11Bytes += static_cast<std::uint64_t>(desc.Width) * desc.Height * 4;
	}
	if (!bodyPrevDepth)
		return false;
	a_context->CopyResource(bodyPrevDepth.get(), depthMask);
	return true;
}

bool RayTracing::FirstPersonCopy(std::uint32_t a_slot)
{
	// (54r F2) kMAIN's depth into fpDepth[a_slot] (made at its size and format; typeless depth formats get their depth-channel view).
	auto* device = globals::d3d::device;
	auto* context = globals::d3d::context;
	auto* source = globals::game::renderer ? globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN].texture : nullptr;
	if (!device || !context || !source)
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	source->GetDesc(&desc);
	if (!fpDepth[a_slot] || desc.Width != fpDepthDesc.Width || desc.Height != fpDepthDesc.Height || desc.Format != fpDepthDesc.Format) {
		DXGI_FORMAT view = DXGI_FORMAT_UNKNOWN;
		switch (desc.Format) {
		case DXGI_FORMAT_R24G8_TYPELESS:
			view = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
			break;
		case DXGI_FORMAT_R32G8X24_TYPELESS:
			view = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
			break;
		case DXGI_FORMAT_R32_TYPELESS:
			view = DXGI_FORMAT_R32_FLOAT;
			break;
		case DXGI_FORMAT_R16_TYPELESS:
			view = DXGI_FORMAT_R16_UNORM;
			break;
		default:
			break;
		}
		for (std::uint32_t s = 0; s < 2; ++s) {
			if (fpDepth[s])
				d3d11Bytes -= std::min<std::uint64_t>(d3d11Bytes, static_cast<std::uint64_t>(fpDepthDesc.Width) * fpDepthDesc.Height * 4);
			fpDepth[s] = nullptr;
			fpDepthSRV[s] = nullptr;
		}
		fpDepthDesc = {};
		if (view == DXGI_FORMAT_UNKNOWN || desc.SampleDesc.Count != 1) {
			static bool warned = false;
			if (!std::exchange(warned, true))
				logger::warn("[RayTracing] First-person marks: the main depth's format {} cannot be copied for a view; the first-person view's marks are not left out",
					static_cast<int>(desc.Format));
			return false;
		}
		D3D11_TEXTURE2D_DESC copyDesc = desc;
		copyDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		copyDesc.MiscFlags = 0;
		copyDesc.CPUAccessFlags = 0;
		copyDesc.Usage = D3D11_USAGE_DEFAULT;
		copyDesc.MipLevels = 1;
		copyDesc.ArraySize = 1;
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = view;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;
		for (std::uint32_t s = 0; s < 2; ++s) {
			winrt::com_ptr<ID3D11Texture2D> texture;
			winrt::com_ptr<ID3D11ShaderResourceView> srv;
			if (FAILED(device->CreateTexture2D(&copyDesc, nullptr, texture.put())) || FAILED(device->CreateShaderResourceView(texture.get(), &srvDesc, srv.put()))) {
				fpDepth[0] = fpDepth[1] = nullptr;
				fpDepthSRV[0] = fpDepthSRV[1] = nullptr;
				static bool warned = false;
				if (!std::exchange(warned, true))
					logger::warn("[RayTracing] First-person marks: could not create the depth copies ({}x{}); the first-person view's marks are not left out", desc.Width,
						desc.Height);
				return false;
			}
			Util::SetResourceName(texture.get(), s == 0 ? "RayTracing FirstPerson DepthBefore" : "RayTracing FirstPerson DepthAfter");
			fpDepth[s] = texture;
			fpDepthSRV[s] = srv;
			d3d11Bytes += static_cast<std::uint64_t>(desc.Width) * desc.Height * 4;
		}
		fpDepthDesc = desc;
	}
	if (!fpDepth[a_slot])
		return false;
	context->CopyResource(fpDepth[a_slot].get(), source);
	return true;
}

void RayTracing::FirstPersonViewBegin()
{
	// (54r F2) Before the engine draws the first-person view: only in first person, with the new rules' character table and its marks.
	fpDepthBegun = false;
	auto* camera = RE::PlayerCamera::GetSingleton();
	if (!loaded || !camera || !camera->IsInFirstPerson() || !NewCharacterTable() || !ActorMarks())
		return;
	fpDepthBegun = FirstPersonCopy(0);
}

void RayTracing::FirstPersonViewEnd()
{
	// (54r F2) After it: the second copy; both are next frame's PrepareCS input (t5 / t6), read once.
	if (!std::exchange(fpDepthBegun, false))
		return;
	fpDepthFresh = FirstPersonCopy(1);
	fpViewsCopied += fpDepthFresh ? 1u : 0u;
}

bool RayTracing::ActorMarks() const
{
	if (!NewRayStart() || skinDraws.empty() || !prepareBodyCS || !globals::game::renderer)
		return false;
	auto& runtime = globals::game::renderer->GetRuntimeData();
	return runtime.renderTargets[RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS].SRV && runtime.renderTargets[RE::RENDER_TARGET::kMOTION_VECTOR].SRV;
}

void RayTracing::PrepareDepthMask(ID3D11DeviceContext* a_context, ID3D11ComputeShader* a_prepare, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_mask,
	std::uint32_t a_width, std::uint32_t a_height, RayTracingRT::FrameInput& a_input)
{
	// (47j) RTAO's Smooth Normals read last frame's depth; (47u) with Start Sun Trace Earlier from aoPrevDepth, behind the ready signal.
	earlyNormalThisFrame = -1;
	bool defer = false;
	reflectPrepThisFrame = false;  // (48a)
	// (48d) Also for the reflection rays alone (RTAO off): the prep (RT_REFLECT variant) then writes only their input.
	// (54n D1) Soft Terminator on Characters: the sun / point traces read the prep's shading normals, so the prep runs (also without RTAO and
	// reflections) and never behind the ready signal (those traces start at it).
	// (54p item 5) Skin Facing From the Normal Map reads the same shading normals.
	// (U3-3) Only the switch-off arm of Character Table reads the shading normals in the traces (contract E2): with the table on, neither runs there.
	softWantedThisFrame = (SoftTerminatorWhyNot() == nullptr && !NewCharacterTable()) || SkinMapWhyNot() == nullptr;
	softNormalsThisFrame = false;
	if (a_input.ao || reflectWantedThisFrame || softWantedThisFrame) {
		const bool possible = !softWantedThisFrame && EarlyNormalPrepPossible(a_width, a_height);
		RunAONormalPrep(a_context, a_depth, a_width, a_height, possible, a_input.ao != nullptr);
		defer = possible && aoNormalDeferred.active;
		earlyNormalThisFrame = aoNormalsThisFrame ? (defer ? 1 : 0) : -1;
	}
	if (softWantedThisFrame) {
		// (54n D1) A frame without this frame's shading normals (the first after a resize or camera cut: no last frame to reproject; a fault):
		// "none" everywhere, so the traces keep the hard horizon instead of reading an older frame's normals.
		if (!softNormalsThisFrame && backend.HasAONormalTexture() && backend.AONormalUAV()) {
			const UINT zero[4] = { 0u, 0u, 0u, 0u };
			a_context->ClearUnorderedAccessViewUint(backend.AONormalUAV(), zero);
		}
		++(softNormalsThisFrame ? softNormalsFrames : softNormalsMissed);
	} else {
		softNormalsFrames = softNormalsMissed = 0;
	}
	// (48a) RT reflections: their rays go out only on a frame whose prep wrote their input. (48d) Their own list: RTAO not needed.
	a_input.reflect = (reflectWantedThisFrame && reflectPrepThisFrame) ? &reflectInput : nullptr;
	// Depth + engine mask -> the tracer's shared texture (combineCB holds this frame's constants).
	// (53r) With No Patches on Bodies on (this frame's point flags): the RT_BODY_MARK variant also writes the skin mark (DepthMask's lowest
	// bit) from last frame's G-buffer masks and motion vectors (both still last frame's here: the G-buffer pass has not cleared them yet).
	{
		// (R1 / R2) The new rules read both marks in every trace, in every path (sun, no sun, interior), whatever the old body rules' switches say.
		// Locals: the old rules' own mark state stays as they left it.
		const bool newMarks = NewRayStart() && !skinDraws.empty();
		const bool oldMark = std::exchange(bodyMarkThisFrame, false);
		const bool bodyMark = oldMark || newMarks;
		const bool markTight = (newMarks && !oldMark) || bodyMarkTight;
		const bool markActors = newMarks || bodyClothMark;
		ID3D11ComputeShader* shader = a_prepare;
		ID3D11ShaderResourceView* bodySrvs[2]{};
		bool bodyPrevValid = false;  // (53v)
		if (bodyMark) {
			auto& runtime = globals::game::renderer->GetRuntimeData();
			bodySrvs[0] = runtime.renderTargets[RE::RENDER_TARGETS::kRAWINDIRECT_PREVIOUS].SRV;  // Deferred's MASKS
			bodySrvs[1] = runtime.renderTargets[RE::RENDER_TARGET::kMOTION_VECTOR].SRV;
			ID3D11ComputeShader* body = (bodySrvs[0] && bodySrvs[1]) ?
			                                GetShaderDefined(prepareBodyCS, L"Data\\Shaders\\RayTracing\\PrepareCS.hlsl", "PrepareCS (body mark)", "RT_BODY_MARK") :
			                                nullptr;
			if (body) {
				if (!bodyMarkCB)
					bodyMarkCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<BodyMarkConstants>());
				// Last frame's unjittered view-projection takes positions relative to last frame's camera: this frame's camera-relative
				// position + (camera now - camera then) folded into its translation column (FillCleanMotion's fold).
				const auto& fb = *UpscalingCamera::GetWorldCamera().frameBuffer;  // (54o) the world camera (UpscalingCamera)
				BodyMarkConstants cb{};
				float prev[16];
				std::memcpy(prev, &fb.GetCameraPreviousViewProjUnjittered(0), sizeof(prev));
				const float4 posNow = fb.GetCameraPosAdjust(0), posPrev = fb.GetCameraPreviousPosAdjust(0);
				const double d[3] = { static_cast<double>(posNow.x) - posPrev.x, static_cast<double>(posNow.y) - posPrev.y, static_cast<double>(posNow.z) - posPrev.z };
				bool finite = true;
				for (int row = 0; row < 4; ++row) {
					const float* m = prev + row * 4;
					cb.PrevViewProj[row * 4 + 0] = m[0];
					cb.PrevViewProj[row * 4 + 1] = m[1];
					cb.PrevViewProj[row * 4 + 2] = m[2];
					cb.PrevViewProj[row * 4 + 3] = static_cast<float>(static_cast<double>(m[3]) + m[0] * d[0] + m[1] * d[1] + m[2] * d[2]);
					for (int c = 0; c < 4; ++c)
						finite = finite && std::isfinite(cb.PrevViewProj[row * 4 + c]);
				}
				cb.Params[0] = finite ? 1.0f : 0.0f;  // not finite: the motion candidate alone
				// (53af) D. Skin Mark: Checked Against Last Frame (needs last frame's depth: copied for it too).
				const bool markCheck = finite && settings.PointBodyMarkCheck;
				// (53v) No Shadow Ghost Next to Bodies: the tight mark, and last frame's depth for its static-pixel check (copied before this dispatch).
				cb.Params[1] = markTight ? 1.0f : 0.0f;
				bodyPrevValid = (markTight || markCheck) && finite && CopyBodyPrevDepth(a_context, a_width, a_height);
				if (markCheck && bodyPrevValid)
					cb.Params[0] = 2.0f;
				cb.Params[2] = bodyPrevValid ? 1.0f : 0.0f;
				cb.Params[3] = markActors ? 1.0f : 0.0f;  // (53w) the actor mark (Lighting's Masks.y = 0.5) into DepthMask bit 1
				bodyMarkCB->Update(cb);
				shader = body;
			}
		}
		const bool marking = shader != a_prepare;
		bodyMarkMade = marking;  // (53ac)
		// (53aj B5) The hair pass's skin receivers: only the marked pixels while DepthMask holds this frame's skin mark, else every character surface.
		if (a_input.hair) {
			std::uint32_t hairFlags;
			std::memcpy(&hairFlags, &hairInput.constants.params[0], sizeof(hairFlags));
			hairFlags = marking ? (hairFlags | RayTracingRT::kHairFlagSkinMark) : (hairFlags & ~RayTracingRT::kHairFlagSkinMark);
			std::memcpy(&hairInput.constants.params[0], &hairFlags, sizeof(hairFlags));
		}
		if (bodyMark && !marking) {
			// No mark (no shader / target): the lowest bit is not a mark this frame, so the trace must not read it as one.
			std::uint32_t pointFlags;
			std::memcpy(&pointFlags, &pointInput.constants.params[2], sizeof(pointFlags));
			pointFlags &= ~(kPointFlagBodyBeam | kPointFlagBodyLamp);
			std::memcpy(&pointInput.constants.params[2], &pointFlags, sizeof(pointFlags));
		}
		ID3D11Buffer* cbs[2] = { combineCB->CB(), marking ? bodyMarkCB->CB() : nullptr };
		// (54r F2) Last frame's first-person view (its depth before / after: FirstPersonViewBegin / End), read once, with the new rules' character
		// table only: the marks it drew are left out (PrepareCS MarkAt). Not first person last frame: null views (both read 0, no change).
		const bool fpRead = std::exchange(fpDepthFresh, false) && marking && NewCharacterTable() && fpDepthSRV[0] && fpDepthSRV[1];
		fpViewsRead += fpRead ? 1u : 0u;
		ID3D11ShaderResourceView* srvs[7] = { a_depth, a_mask, marking ? bodySrvs[0] : nullptr, marking ? bodySrvs[1] : nullptr,
			marking && bodyPrevValid ? bodyPrevDepthSRV.get() : nullptr,  // (53v) t4
			fpRead ? fpDepthSRV[0].get() : nullptr, fpRead ? fpDepthSRV[1].get() : nullptr };  // (54r F2) t5 / t6
		ID3D11UnorderedAccessView* uavs[1] = { backend.DepthMaskUAV() };
		a_context->CSSetConstantBuffers(0, marking ? 2 : 1, cbs);
		a_context->CSSetShaderResources(0, marking ? 7 : 2, srvs);
		a_context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		a_context->CSSetShader(shader, nullptr, 0);
		a_context->Dispatch((a_width + 7) / 8, (a_height + 7) / 8, 1);
		depthMaskFrame = globals::state->frameCount;  // (53v) DepthMask holds this frame's depth (the next tight mark's previous depth)
		depthMaskWidth = a_width;
		depthMaskHeight = a_height;
		ID3D11ShaderResourceView* nullSrvs[7]{};
		ID3D11UnorderedAccessView* nullUavs[1]{};
		ID3D11Buffer* nullCbs[1]{};
		a_context->CSSetShaderResources(0, marking ? 7 : 2, nullSrvs);
		a_context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
		if (marking)
			a_context->CSSetConstantBuffers(1, 1, nullCbs);
		a_context->CSSetShader(nullptr, nullptr, 0);
	}
	if (defer)
		a_input.afterReady = [this]() { return DispatchDeferredAONormal(); };
	else
		FinishDepthMaskFrame(a_width, a_height);  // DepthMask now holds this frame's depth
}

void RayTracing::FlushDeferredAONormal()
{
	// (47u) After ExecuteFrame: a deferred normal prep the frame never reached (no ready signal) runs now; RTAO did not go out then.
	if (!aoNormalDeferred.active)
		return;
	if (backend.HasFailed()) {
		aoNormalDeferred.active = false;
		return;
	}
	DispatchDeferredAONormal();
}

bool RayTracing::RunAONormalPrep(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_depth, std::uint32_t a_width, std::uint32_t a_height, bool a_defer,
	bool a_ao)
{
	aoNormalsThisFrame = false;
	aoNormalDeferred.active = false;
	reflectPrepThisFrame = false;  // (48a)
	// (47k) The Smooth Normals debug views: their texture only while one of them is on.
	const int normalView = aoDebugView == AODebugView::NormalConfidence ? 1 : (aoDebugView == AODebugView::NormalNs ? 2 : (aoDebugView == AODebugView::NormalNg ? 3 : 0));
	// (47n) Smooth Normals is a tier knob; a fault (its texture / shader) keeps it off for this session.
	// (48d) a_ao: this frame traces RTAO (false: the reflection rays alone use the prep; RTAO's smooth normals texture is not needed).
	const bool tierSmooth = a_ao && ResolveAOTier().smoothNormals && aoSmoothFault.empty();
	// (48a) RT reflections: the same prep (RT_REFLECT variant) feeds the reflection rays; it then runs even where the tier does not want
	// smooth normals for RTAO (RTAO keeps its depth normal then: its flag below only with the tier).
	const bool reflect = reflectWantedThisFrame && aoSmoothFault.empty();
	const bool soft = softWantedThisFrame && aoSmoothFault.empty();  // (54n D1) the sun / point traces read the texture
	const bool smooth = tierSmooth || reflect || soft;
	if ((!normalView || !tierSmooth) && aoNormalDebug.texture) {
		aoNormalDebug = {};
		aoNormalDebugWidth = aoNormalDebugHeight = 0;
	}
	if (!smooth) {
		if (backend.HasAONormalTexture())
			backend.ReleaseAONormalTexture();  // only while it is wanted
		return false;
	}
	const uint32_t frame = globals::state->frameCount;
	// Last frame's depth in DepthMask at the same size, and its camera.
	const bool prevValid = aoNormalPrev.frame != UINT32_MAX && aoNormalPrev.frame + 1 == frame && aoNormalPrev.width == a_width && aoNormalPrev.height == a_height;
	Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kRtaoNormalHistory, !prevValid);  // (stage C)
	auto* renderer = globals::game::renderer;
	auto& normal = renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS];
	auto& motion = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMOTION_VECTOR];
	if (!prevValid || !a_depth || !normal.SRV || !motion.SRV || !backend.DepthMaskSRV())
		return false;
	// (48d) RTAO's texture (u0) only when RTAO reads it; for the reflection rays alone u0 stays unbound (its writes are dropped).
	if ((tierSmooth || soft) && !backend.EnsureAONormalTexture(a_width, a_height)) {
		aoSmoothFault = "its shared texture could not be created";
		logger::warn("[RayTracing] RTAO: Smooth Normals: {}; switched off for this session", aoSmoothFault);
		return false;
	}
	if (!tierSmooth && !soft && backend.HasAONormalTexture())
		backend.ReleaseAONormalTexture();
	// (48e) The plain variant only where RTAO's smooth normals read it (synchronous on first use, as before 48d); for the reflection rays
	// alone it is not needed (48d compiled it anyway).
	if ((tierSmooth || soft) && !aoNormalCS) {
		// (A2) The depth-normal twin compiles its new-path variant (RT_NEW_PATH, latched at launch); the record keeps the getter's own key.
		std::vector<std::pair<const char*, const char*>> defines;
		if (RTHistoryRuleBuild(L"Data\\Shaders\\RayTracing\\AONormalPrepCS.hlsl"))
			defines.emplace_back("HR_ONE_RULE", "");  // (stage C)
		A2NewPathDefines(L"Data\\Shaders\\RayTracing\\AONormalPrepCS.hlsl", defines);
		if (!Util::ShaderObjectMade(L"Data\\Shaders\\RayTracing\\AONormalPrepCS.hlsl", defines, "cs_5_0"))  // (54o) made at the game start: no compile
			NoteShaderCompile(L"Data\\Shaders\\RayTracing\\AONormalPrepCS.hlsl", nullptr, "AONormalPrepCS");  // (S3.3) prewarmed (G-b)
		aoNormalCS.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\RayTracing\\AONormalPrepCS.hlsl", defines, "cs_5_0")));
		if (!aoNormalCS) {
			aoSmoothFault = "AONormalPrepCS did not compile";
			logger::warn("[RayTracing] RTAO: Smooth Normals: {}; switched off for this session", aoSmoothFault);
			backend.ReleaseAONormalTexture();
			return false;
		}
	}
	// (48a) The RT_REFLECT variant (a failure only keeps the reflection rays off; RTAO is unaffected). (48e) Compiled in the background:
	// until it is ready the reflection rays are not prepared (this frame runs as without reflections).
	bool reflectPrep = reflect;
	if (reflectPrep && !aoNormalReflectCS) {
		bool failed = false;
		if (!PollAsyncShader(aoNormalReflectAsync, aoNormalReflectCS, L"Data\\Shaders\\RayTracing\\AONormalPrepCS.hlsl", AONormalReflectDefines(),
				"Ray Tracing AONormalPrepCS (RT_REFLECT)", failed) &&
			failed) {
			reflectOffReason = "AONormalPrepCS (RT_REFLECT) did not compile";
			logger::warn("[RayTracing] RT reflections: {}", reflectOffReason);
		}
	}
	reflectPrep = reflectPrep && aoNormalReflectCS && backend.ReflectPrepUAV();
	if (!tierSmooth && !reflectPrep && !soft)
		return false;
	if (!aoNormalCB)
		aoNormalCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<AONormalConstants>());
	const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection (reconstruction and its pairs)
	const float4 camera = fb.GetCameraPosAdjust(0);
	AONormalConstants cb{};
	std::memcpy(cb.InvViewProj, &fb.GetCameraViewProjInverse(0), sizeof(cb.InvViewProj));
	std::copy_n(aoNormalPrev.viewProj, 16, cb.PrevViewProj);
	std::copy_n(aoNormalPrev.invViewProj, 16, cb.PrevInvViewProj);
	std::copy_n(aoNormalPrev.viewInverse, 16, cb.PrevViewInverse);
	cb.CameraDelta[0] = static_cast<float>(static_cast<double>(camera.x) - aoNormalPrev.camera[0]);
	cb.CameraDelta[1] = static_cast<float>(static_cast<double>(camera.y) - aoNormalPrev.camera[1]);
	cb.CameraDelta[2] = static_cast<float>(static_cast<double>(camera.z) - aoNormalPrev.camera[2]);
	cb.RenderSize[0] = static_cast<float>(a_width);
	cb.RenderSize[1] = static_cast<float>(a_height);
	cb.RenderSize[2] = 1.0f / static_cast<float>(a_width);
	cb.RenderSize[3] = 1.0f / static_cast<float>(a_height);
	// (47k) v2 and the debug view (its RGBA8 texture created on demand; a failure only drops the view).
	if (normalView && (!aoNormalDebug.texture || aoNormalDebugWidth != a_width || aoNormalDebugHeight != a_height)) {
		aoNormalDebug = {};
		if (CreateDenoiseTexture(this, aoNormalDebug.texture, aoNormalDebug.srv, aoNormalDebug.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing RTAO NormalDebug")) {
			aoNormalDebugWidth = a_width;
			aoNormalDebugHeight = a_height;
		} else {
			aoNormalDebug = {};
		}
	}
	const bool writeDebug = normalView && aoNormalDebug.uav;
	cb.Flags[0] = 1u | 2u;  // (47n) v2 always; (47r) bit 2: the motion candidate reuses the camera one's search
	cb.Flags[1] = writeDebug ? static_cast<std::uint32_t>(normalView) : 0u;
	// (48d) The reflection pixel selection (RT_REFLECT only reads it).
	if (reflectPrep) {
		// (53k) RT Reflection Roughness Limit: the fade from limit - 0.25 to the limit, never past the saved Rough Fade Start / End.
		const float start = EffectiveRoughStart();
		cb.ReflectSelect[0] = settings.ReflectionsFullRange ? 2.0f : start;
		cb.ReflectSelect[1] = settings.ReflectionsFullRange ? 3.0f : std::max(EffectiveRoughEnd(), start + 0.05f);
		if (MirrorsMode()) {  // (53p) the mirror ramp (AONormalPrepCS ReflectFlags.z bit 2)
			cb.ReflectSelect[0] = MirrorStart();
			cb.ReflectSelect[1] = MirrorEnd();
		}
		cb.ReflectSelect[2] = settings.ReflectionsBeyondSSR ? 0.0f : ReflectionDistanceLimit();
		cb.ReflectFlags[0] = static_cast<std::uint32_t>(frameIndex % 1024u);
		cb.ReflectFlags[1] = settings.ReflectionsBestCandidate ? 1u : 0u;
		cb.ReflectFlags[2] = (ReflectLandWanted() ? 1u : 0u) | (settings.ReflectionsBandResolve ? 2u : 0u) | (MirrorsMode() ? 4u : 0u);  // (53f) land on, Band Resolve; (53p) Mirrors
		// (53k) Spread Phases; Trace Only Where the Screen Missed (last frame's mask at this size, no camera cut since).
		// (53o) Not while RT Shading vs Screen is shown: it compares exactly the hits the screen also has, which the mask leaves out.
		missMaskUsedThisFrame = settings.ReflectionsTraceMissed && !MirrorsMode() && reflectDebugView != ReflectDebugView::ShadeVsScreen && ReflectLandWanted() &&
		                        MissMaskValid(a_width, a_height, cb.CameraDelta);
		cb.ReflectFlags[3] = (settings.ReflectionsSpreadPhases ? 1u : 0u) | (missMaskUsedThisFrame ? 2u : 0u);
	}
	// (47p) Pixels the trace does not read (its weight is 0 there: outside its rect or beyond the fade end) keep "no smooth normal".
	if (PerfOptions::settings.RtaoNormalFold && !writeDebug && !soft) {
		std::copy_n(aoInput.constants.rect, 4, cb.SkipRect);
		cb.SkipFade[0] = aoInput.constants.fade[1];
		cb.SkipFade[1] = 1.0f;
	}
	aoNormalCB->Update(cb);
	if (a_defer) {
		// (47u) Start Sun Trace Earlier: everything above is this frame's (constants, the trace's flags below); the dispatch itself goes
		// behind the D3D11 ready signal (DispatchDeferredAONormal), reading last frame's depth from its own copy (aoPrevDepth).
		aoNormalDeferred = { true, a_depth, a_width, a_height, writeDebug, reflectPrep };
	} else {
		DispatchAONormal(a_context, a_depth, backend.DepthMaskSRV(), a_width, a_height, writeDebug, reflectPrep);
	}
	reflectPrepThisFrame = reflectPrep;  // (48a)
	softNormalsThisFrame = soft && !a_defer;  // (54n D1) dispatched before the ready signal (PrepareDepthMask never defers it then)
	if (!tierSmooth)
		return true;  // (48a) only the reflection rays read it: RTAO keeps its depth normal (its flags unchanged)
	// The trace reads it.
	std::uint32_t flags;
	std::memcpy(&flags, &aoInput.constants.params[1], sizeof(flags));
	flags |= kAOTraceSmoothNormals | kAOTraceSmoothNormals2;  // (47n) v2 always
	std::memcpy(&aoInput.constants.params[1], &flags, sizeof(flags));
	aoNormalsThisFrame = true;
	return true;
}

void RayTracing::RememberAONormalFrame(std::uint32_t a_width, std::uint32_t a_height)
{
	const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection (reconstruction and its pairs)
	const float4 camera = fb.GetCameraPosAdjust(0);
	aoNormalPrev.frame = globals::state->frameCount;
	aoNormalPrev.width = a_width;
	aoNormalPrev.height = a_height;
	std::memcpy(aoNormalPrev.viewProj, &fb.GetCameraViewProj(0), sizeof(aoNormalPrev.viewProj));
	std::memcpy(aoNormalPrev.invViewProj, &fb.GetCameraViewProjInverse(0), sizeof(aoNormalPrev.invViewProj));
	std::memcpy(aoNormalPrev.viewInverse, &fb.GetCameraViewInverse(0), sizeof(aoNormalPrev.viewInverse));
	aoNormalPrev.camera[0] = camera.x;
	aoNormalPrev.camera[1] = camera.y;
	aoNormalPrev.camera[2] = camera.z;
}

void RayTracing::ReleasePointDenoiser()
{
	UnbindPointLights();
	ReleasePointCleanCounter();  // (50f)
	ReleasePv2Tel();  // (R9)
	for (auto* t : { &pointVis[0], &pointVis[1], &pointIdx[0], &pointIdx[1], &pointDist[0], &pointDist[1] })
		*t = {};
	pointHistoryValid = false;
	d3d11Bytes -= std::min(d3d11Bytes, pointD3D11Bytes);
	pointD3D11Bytes = 0;
	ReleasePointWide();  // (48a)
	ReleasePointV2();    // (50b)
	ReleasePointRemainder();  // (50n)
	ReleasePointResolve();    // (R6)
}

void RayTracing::ReleasePointRemainder()
{
	// (50n) Both sides: the denoised ratio and scratch here, the trace's texture in the backend. The pixel shaders' t44 is unbound first.
	if (pointRemBound) {
		ID3D11ShaderResourceView* nullSrv = nullptr;
		globals::d3d::context->PSSetShaderResources(44, 1, &nullSrv);
		pointRemBound = false;
	}
	pointRem[0] = {};
	pointRem[1] = {};
	pointRemScratch = {};
	d3d11Bytes -= std::min(d3d11Bytes, pointRemD3D11Bytes);
	pointRemD3D11Bytes = 0;
	if (backend.IsReady() && backend.PointRemainderReady())
		backend.ReleasePointRemainderTexture();
	pointRemThisFrame = false;
	pointRemHistoryValid = false;
}

bool RayTracing::EnsurePointRemainder(std::uint32_t a_width, std::uint32_t a_height)
{
	// (50n) Remainder Ray: the trace's texture (backend, shared) and the denoiser's (render size). A fresh output holds no history.
	if (pointRemFailed)
		return false;
	if (!backend.EnsurePointRemainderTexture())
		return false;
	if (pointRem[0].texture && pointRem[1].texture && pointRemScratch.texture) {
		D3D11_TEXTURE2D_DESC d{};
		pointRem[0].texture->GetDesc(&d);
		if (d.Width == a_width && d.Height == a_height)
			return true;
	}
	pointRem[0] = {};
	pointRem[1] = {};
	pointRemScratch = {};
	d3d11Bytes -= std::min(d3d11Bytes, pointRemD3D11Bytes);
	pointRemD3D11Bytes = 0;
	pointRemHistoryValid = false;
	bool ok = true;
	for (int i = 0; i < 2 && ok; ++i)
		ok = CreateDenoiseTexture(this, pointRem[i].texture, pointRem[i].srv, pointRem[i].uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing PointRemainder");
	if (ok)
		ok = CreateDenoiseTexture(this, pointRemScratch.texture, pointRemScratch.srv, pointRemScratch.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM,
			"RayTracing PointRemainderScratch");
	if (!ok) {
		pointRem[0] = {};
		pointRem[1] = {};
		pointRemScratch = {};
		pointRemFailed = true;
		backend.ReleasePointRemainderTexture();
		logger::warn("[RayTracing] Remainder Ray: could not create the denoiser's textures; off this session");
		return false;
	}
	pointRemD3D11Bytes = static_cast<std::uint64_t>(a_width) * a_height * (4 + 4 + 4);
	d3d11Bytes += pointRemD3D11Bytes;
	return true;
}

void RayTracing::DenoisePointRemainder(std::uint32_t a_write, std::uint32_t a_read, bool a_history, int a_mode)
{
	// (50n) Remainder Ray (Ratio Estimator): PointRemainderCS pass 1 (reprojection + spatial) into the scratch, pass 2 (the 50i temporal step)
	// into pointRem[a_write]; t44 for this frame's pixel shaders. Not this frame (switch off, no texture, a failure): t44 null (Lighting's
	// branch is never taken then: the tags carry kTagRemainder only on remainder frames; a null t44 reads 0 = no sample anyway).
	auto* context = globals::d3d::context;
	ID3D11ComputeShader* pass1 = nullptr;
	pointV2RemSharedUsed = false;  // (53ak) (status line: set below when it runs)
	ID3D11ComputeShader* pass2 = nullptr;
	if (pointRemThisFrame && backend.PointRemainderSRV() && pointRem[a_write].texture && pointRemScratch.texture) {
		pass1 = GetShaderDefined(pointRemCS, L"Data\\Shaders\\RayTracing\\PointRemainderCS.hlsl", "PointRemainderCS", nullptr);
		// (53ak) Penumbra v2: Shared-Memory Remainder (S3.2: fixed on; the chain ran this frame): REM_LDS, the same result; failing: the plain pass.
		pointV2RemSharedUsed = pointV2FastUsed && a_mode == kPointV2 && !pointV2RemSharedFailed;  // (S3.2) fixed on (PointV2Plan remLds)
		if (pointV2RemSharedUsed &&
			!(pass2 = GetShaderDefined(pointRemTemporalLdsCS, L"Data\\Shaders\\RayTracing\\PointRemainderCS.hlsl", "PointRemainderCS (temporal, REM_LDS)", "REM_TEMPORAL,REM_LDS"))) {
			pointV2RemSharedUsed = false;
			pointV2RemSharedFailed = true;
			logger::warn("[RayTracing] PointRemainderCS (REM_LDS) did not compile: Shared-Memory Remainder is off this session");
		}
		if (!pass2)
			pass2 = GetShaderDefined(pointRemTemporalCS, L"Data\\Shaders\\RayTracing\\PointRemainderCS.hlsl", "PointRemainderCS (temporal)", "REM_TEMPORAL");
		if (!pass1 || !pass2) {
			pointRemFailed = true;
			logger::warn("[RayTracing] PointRemainderCS did not compile: Remainder Ray is off this session");
		}
	}
	if (!pass1 || !pass2) {
		ID3D11ShaderResourceView* nullSrv = nullptr;
		context->PSSetShaderResources(44, 1, &nullSrv);
		pointRemBound = false;
		pointRemHistoryValid = false;
		if (pointCapture.Wants()) [[unlikely]] {  // (50n) Capture: why there is no remainder this frame
			json rem;
			rem["this_frame"] = false;
			rem["failed"] = pointRemFailed;
			rem["traced"] = pointRemThisFrame;
			pointCapture.Annotate(globals::state->frameCount, "remainder", std::move(rem));
		}
		return;
	}
	constexpr std::uint32_t kRemHistory = 1u, kRemOff = 2u, kRemRaw = 4u, kRemStable = 8u;  // PointRemainderCS
	const bool history = a_history && pointRemHistoryValid && a_mode != kPointOff && a_mode != kPointRR;
	Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kRemainder, !history);  // (stage C, C4)
	Util::HistoryRegistry::NoteMotion(Util::HistoryRegistry::Row::kRemainder, DenoiseRegistry::MotionSource::kCamera);  // camera only: no motion vectors bound
	// (R6 fix 54m) Stable Shared Estimate: the trace wrote the group weight in PLRem.z (kFamStableShared, the same test in FamilyBits).
	const bool stable = pointR6ThisFrame && R6StableShared();
	constexpr std::uint32_t kRemNaMarks = 16u;  // (U1-3) PointRemainderCS: DepthMask's marks for the no-answer donor search (ActorMarks)
	const std::uint32_t flags = (history ? kRemHistory : 0u) | (a_mode == kPointOff ? kRemOff : 0u) | (a_mode == kPointRR ? kRemRaw : 0u) | (stable ? kRemStable : 0u) |
	                            (ActorMarks() ? kRemNaMarks : 0u);
	PointRemainderCB cb{};
	cb.Params[0] = std::max(settings.PointLightsSize, 0.5f);
	std::memcpy(&cb.Params[1], &flags, sizeof(float));
	std::memcpy(&cb.Params[3], &frameIndex, sizeof(float));
	pointRemCB->Update(cb);
	const bool capture = pointCapture.Wants();
	if (capture) [[unlikely]] {
		// (50n) Capture: the remainder's inputs (the trace's raw samples, the history) and, after pass 2, its output; its constants (b0 is the
		// record's cb0, the slot denoiser's RayTracingCB) and state.
		pointCapture.CopyExtra(backend.PointRemainderSRV(), false, "PLRem", "r0");
		if (history)
			pointCapture.CopyExtra(pointRem[a_read].srv.get(), false, "HistRem", "r1");
		json rem;
		rem["this_frame"] = true;
		rem["history"] = history;
		rem["flags"] = flags;
		rem["mode"] = a_mode;
		rem["params"] = { cb.Params[0], flags, 0.0f, frameIndex };
		rem["shader_file"] = "PointRemainderCS.hlsl";
		rem["passes"] = { "PointRemainderCS (r0 PLRem t0, DepthMask t1, r1 HistRem t2 -> scratch)", "REM_TEMPORAL (scratch t0, DepthMask t1, r0 PLRem t2 -> r2 OutRem)" };
		pointCapture.Annotate(globals::state->frameCount, "remainder", std::move(rem));
	}
	ID3D11Buffer* cbs[2] = { combineCB->CB(), pointRemCB->CB() };
	ID3D11Buffer* nullCbs[2]{};
	ID3D11ShaderResourceView* nullSrvs[3]{};
	ID3D11UnorderedAccessView* nullUav = nullptr;
	const UINT groupsX = (pending.width + 7) / 8, groupsY = (pending.height + 7) / 8;
	context->CSSetConstantBuffers(0, 2, cbs);
	{
		ID3D11ShaderResourceView* srvs[3] = { backend.PointRemainderSRV(), backend.DepthMaskSRV(), history ? pointRem[a_read].srv.get() : nullptr };
		// (U1-3) u1: the no-answer counter (PointRemainderCS: a pixel without an answer filled from its donor or not; nullptr: uncounted).
		ID3D11UnorderedAccessView* uavs1[2] = { pointRemScratch.uav.get(), NaCounterUAV() };
		ID3D11UnorderedAccessView* nullUavs1[2]{};
		context->CSSetShaderResources(0, 3, srvs);
		context->CSSetUnorderedAccessViews(0, 2, uavs1, nullptr);
		context->CSSetShader(pass1, nullptr, 0);
		context->Dispatch(groupsX, groupsY, 1);
		context->CSSetShaderResources(0, 3, nullSrvs);
		context->CSSetUnorderedAccessViews(0, 2, nullUavs1, nullptr);
	}
	{
		ID3D11ShaderResourceView* srvs[3] = { pointRemScratch.srv.get(), backend.DepthMaskSRV(), backend.PointRemainderSRV() };
		ID3D11UnorderedAccessView* uav = pointRem[a_write].uav.get();
		context->CSSetShaderResources(0, 3, srvs);
		context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
		context->CSSetShader(pass2, nullptr, 0);
		context->Dispatch(groupsX, groupsY, 1);
		context->CSSetShaderResources(0, 3, nullSrvs);
		context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	}
	context->CSSetConstantBuffers(0, 2, nullCbs);
	context->CSSetShader(nullptr, nullptr, 0);
	if (capture) [[unlikely]]
		pointCapture.CopyExtra(pointRem[a_write].uav.get(), true, "OutRem", "r2");
	ID3D11ShaderResourceView* view = pointRem[a_write].srv.get();
	context->PSSetShaderResources(44, 1, &view);
	pointRemBound = true;
	pointRemHistoryValid = a_mode != kPointOff && a_mode != kPointRR;
}

void RayTracing::ReleasePointV2()
{
	// (50b) The history lengths and the DLSS RR raw-ray textures (unbound first: t40 / t46 may hold the raw ones).
	if (pointBound && pointRRBound)
		UnbindPointLights();
	ReleasePointV2Scratch();  // (50i)
	ReleasePointV2Fast();     // (53aa)
	ReleasePointTileClass();  // (53ah)
	pointLen[0] = {};
	pointLen[1] = {};
	pointRaw = {};
	pointRawWide = {};
	pointWideTileRaw = {};   // (53s)
	pointWideTileNear = {};
	pointLenValid = false;
	pointRRBound = false;
	pointEffectSwapped = false;
	d3d11Bytes -= std::min(d3d11Bytes, pointV2D3D11Bytes);
	pointV2D3D11Bytes = 0;
}

void RayTracing::ReleasePointV2Scratch()
{
	// (50i) History Clamp From Filtered Neighbourhood / Short-History Fill scratch textures.
	pointV2Spatial = {};
	pointV2SpatialWide = {};
	pointV2Hist = {};
	pointV2Radius = {};
	d3d11Bytes -= std::min(d3d11Bytes, pointV2ScratchBytes);
	pointV2ScratchBytes = 0;
}

void RayTracing::ReleasePointV2Fast()
{
	// (53aa) Penumbra v2: Fast Path textures (the shaders stay: the reset with the others).
	pointTapPacked = {};
	pointUnormRampSRV = nullptr;
	pointUnormRamp = nullptr;
	d3d11Bytes -= std::min(d3d11Bytes, pointV2FastBytes);
	pointV2FastBytes = 0;
}

bool RayTracing::EnsurePointV2Fast(std::uint32_t a_width, std::uint32_t a_height)
{
	// (53aa) Penumbra v2: Fast Path: the packed taps (R32G32_UINT, 8 bytes per pixel at the render size: about 29.5 MB at 2560 x 1440; a
	// size change recreates it, nothing in it outlives the frame) and the UNORM byte ramp (256 bytes: R8_UNORM texel b = byte b, which the
	// fast shader reads into a table so a ray byte becomes exactly the float the UNORM view returns).
	if (pointTapPacked.texture && pointUnormRampSRV) {
		D3D11_TEXTURE2D_DESC d{};
		pointTapPacked.texture->GetDesc(&d);
		if (d.Width == a_width && d.Height == a_height)
			return true;
	}
	ReleasePointV2Fast();
	auto* device = globals::d3d::device;
	std::array<std::uint8_t, 256> ramp{};
	for (std::uint32_t b = 0; b < 256; ++b)
		ramp[b] = static_cast<std::uint8_t>(b);
	D3D11_TEXTURE2D_DESC rd{};
	rd.Width = 256;
	rd.Height = 1;
	rd.MipLevels = 1;
	rd.ArraySize = 1;
	rd.Format = DXGI_FORMAT_R8_UNORM;
	rd.SampleDesc = { 1, 0 };
	rd.Usage = D3D11_USAGE_IMMUTABLE;
	rd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
	const D3D11_SUBRESOURCE_DATA init{ ramp.data(), 256, 0 };
	const bool ok = SUCCEEDED(device->CreateTexture2D(&rd, &init, pointUnormRamp.put())) &&
	                SUCCEEDED(device->CreateShaderResourceView(pointUnormRamp.get(), nullptr, pointUnormRampSRV.put())) &&
	                CreateDenoiseTexture(this, pointTapPacked.texture, pointTapPacked.srv, pointTapPacked.uav, a_width, a_height, DXGI_FORMAT_R32G32_UINT,
						"RayTracing PointTapPacked");
	if (!ok) {
		ReleasePointV2Fast();
		return false;
	}
	Util::SetResourceName(pointUnormRamp.get(), "RayTracing PointUnormRamp");
	pointV2FastBytes = static_cast<std::uint64_t>(a_width) * a_height * 8 + 256;
	d3d11Bytes += pointV2FastBytes;
	return true;
}

bool RayTracing::EnsurePointV2Scratch(std::uint32_t a_width, std::uint32_t a_height)
{
	// (50i) Created on first use (either switch on), at the render size; 16 bytes per pixel (about 44 MB at 2560 x 1440). A size change
	// recreates them (nothing in them outlives the frame).
	if (pointV2Spatial.texture) {
		D3D11_TEXTURE2D_DESC d{};
		pointV2Spatial.texture->GetDesc(&d);
		if (d.Width == a_width && d.Height == a_height)
			return true;
		ReleasePointV2Scratch();
	}
	const bool ok =
		CreateDenoiseTexture(this, pointV2Spatial.texture, pointV2Spatial.srv, pointV2Spatial.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing PointV2Spatial") &&
		CreateDenoiseTexture(this, pointV2SpatialWide.texture, pointV2SpatialWide.srv, pointV2SpatialWide.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM,
			"RayTracing PointV2SpatialWide") &&
		CreateDenoiseTexture(this, pointV2Hist.texture, pointV2Hist.srv, pointV2Hist.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing PointV2Hist") &&
		CreateDenoiseTexture(this, pointV2Radius.texture, pointV2Radius.srv, pointV2Radius.uav, a_width, a_height, DXGI_FORMAT_R32_UINT, "RayTracing PointV2Radius");
	if (!ok) {
		ReleasePointV2Scratch();
		return false;
	}
	pointV2ScratchBytes = static_cast<std::uint64_t>(a_width) * a_height * 16;
	d3d11Bytes += pointV2ScratchBytes;
	return true;
}

bool RayTracing::EnsurePointWideTiles(std::uint32_t a_width, std::uint32_t a_height)
{
	// (53s) Extra Lights: Skip Where Unused: one texel per 8 x 8 px tile of the render area (recreated when that changes); the two shaders.
	const std::uint32_t tw = (a_width + 7) / 8, th = (a_height + 7) / 8;
	if (pointWideTileRaw.texture && pointWideTileNear.texture) {
		D3D11_TEXTURE2D_DESC d{};
		pointWideTileRaw.texture->GetDesc(&d);
		if (d.Width == tw && d.Height == th)
			return true;
	}
	pointWideTileRaw = {};
	pointWideTileNear = {};
	if (!GetShader(pointWideTilesCS, L"Data\\Shaders\\RayTracing\\PointWideTilesCS.hlsl", "PointWideTilesCS") ||
		!GetShaderDefined(pointWideDilateCS, L"Data\\Shaders\\RayTracing\\PointWideTilesCS.hlsl", "PointWideTilesCS (PL_TILE_DILATE)", "PL_TILE_DILATE") ||
		!CreateDenoiseTexture(this, pointWideTileRaw.texture, pointWideTileRaw.srv, pointWideTileRaw.uav, tw, th, DXGI_FORMAT_R32_UINT, "RayTracing PointWideTileRaw") ||
		!CreateDenoiseTexture(this, pointWideTileNear.texture, pointWideTileNear.srv, pointWideTileNear.uav, tw, th, DXGI_FORMAT_R32_UINT, "RayTracing PointWideTileNear")) {
		pointWideTileRaw = {};
		pointWideTileNear = {};
		pointWideTilesFailed = true;
		logger::warn("[RayTracing] Extra Lights: Skip Where Unused: its shaders / textures failed: off this session (the denoiser reads slots 4 - 5 everywhere, as 53r)");
		return false;
	}
	return true;
}

bool RayTracing::EnsurePointV2(std::uint32_t a_width, std::uint32_t a_height, bool a_rr, bool a_wide)
{
	// (50b) pointLen (both, R32_UINT) for every mode of PointDenoiseV2CS; pointRaw only for DLSS RR, pointRawWide for DLSS RR with slots 4 - 5.
	// Created on first use, at the point textures' size; a size change drops them all (no history length).
	auto sizeOf = [](const DenoiseTexture& a_t, std::uint32_t& o_w, std::uint32_t& o_h) {
		D3D11_TEXTURE2D_DESC d{};
		a_t.texture->GetDesc(&d);
		o_w = d.Width;
		o_h = d.Height;
	};
	if (pointLen[0].texture) {
		std::uint32_t w = 0, h = 0;
		sizeOf(pointLen[0], w, h);
		if (w != a_width || h != a_height)
			ReleasePointV2();
	}
	bool ok = true;
	if (!pointLen[0].texture || !pointLen[1].texture) {
		pointLenValid = false;
		for (int i = 0; i < 2 && ok; ++i)
			ok = CreateDenoiseTexture(this, pointLen[i].texture, pointLen[i].srv, pointLen[i].uav, a_width, a_height, DXGI_FORMAT_R32_UINT, "RayTracing PointLen");
	}
	if (ok && a_rr && !pointRaw.texture)
		ok = CreateDenoiseTexture(this, pointRaw.texture, pointRaw.srv, pointRaw.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing PointRaw");
	if (ok && a_rr && a_wide && !pointRawWide.texture)
		ok = CreateDenoiseTexture(this, pointRawWide.texture, pointRawWide.srv, pointRawWide.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing PointRawWide");
	if (!ok) {
		ReleasePointV2();
		return false;
	}
	d3d11Bytes -= std::min(d3d11Bytes, pointV2D3D11Bytes);
	pointV2D3D11Bytes = static_cast<std::uint64_t>(a_width) * a_height * 4 * (2 + (pointRaw.texture ? 1 : 0) + (pointRawWide.texture ? 1 : 0));
	d3d11Bytes += pointV2D3D11Bytes;
	return true;
}

void RayTracing::BindEffectPointVisibility()
{
	// (50b) DLSS RR mode: the effect draw reads the filtered copy (pointVis / pointWide of this frame) at t40 / t46 instead of the raw rays.
	if (!pointBound || !pointRRBound || !pointDenoised)
		return;
	// (R6) With the band resolve, the effect draws read the resolved filtered copy; if that one did not resolve, they keep the resolved decoded rays
	// already bound (never an unresolved copy).
	if (pointResolvedBound && !pointResolvedFxReady)
		return;
	const std::uint32_t latest = pointWrite ^ 1u;  // FinishPointLights flipped it after writing
	ID3D11ShaderResourceView* vis = pointVis[latest].srv.get();
	ID3D11ShaderResourceView* wide = pointWideThisFrame ? pointWide[latest].srv.get() : nullptr;
	if (pointResolvedBound) {
		vis = pointResolvedFx.srv.get();
		if (wide)
			wide = pointResolvedFxWide.srv.get();
	}
	globals::d3d::context->PSSetShaderResources(40, 1, &vis);
	globals::d3d::context->PSSetShaderResources(46, 1, &wide);
	pointEffectSwapped = true;
}

void RayTracing::RestoreEffectPointVisibility()
{
	// (50b) Back to the raw rays for the Lighting draws that follow.
	if (!pointEffectSwapped)
		return;
	pointEffectSwapped = false;
	if (!pointBound || !pointRRBound)
		return;
	ID3D11ShaderResourceView* vis = pointRaw.srv.get();
	ID3D11ShaderResourceView* wide = pointWideThisFrame ? pointRawWide.srv.get() : nullptr;
	if (pointResolvedBound) {  // (R6) the resolved decoded rays (FinishPointLightsV2)
		vis = pointResolved.srv.get();
		if (wide)
			wide = pointResolvedWide.srv.get();
	}
	globals::d3d::context->PSSetShaderResources(40, 1, &vis);
	globals::d3d::context->PSSetShaderResources(46, 1, &wide);
}

bool RayTracing::EnsurePointResolve(std::uint32_t a_width, std::uint32_t a_height, bool a_wide, bool a_effects)
{
	// (R6) The resolved slot values (RGBA8, render size; slots 4 - 5 only while K > 4; (DLSS RR) a second pair for the effect draws' filtered copy).
	// A failure turns New Rules: Light Selection off this session.
	auto fits = [&](const DenoiseTexture& a_t) {
		if (!a_t.texture)
			return false;
		D3D11_TEXTURE2D_DESC d{};
		a_t.texture->GetDesc(&d);
		return d.Width == a_width && d.Height == a_height;
	};
	auto ensure = [&](DenoiseTexture& a_t, const char* a_name) {
		if (fits(a_t))
			return true;
		a_t = {};
		return CreateDenoiseTexture(this, a_t.texture, a_t.srv, a_t.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, a_name);
	};
	DenoiseTexture& main = a_effects ? pointResolvedFx : pointResolved;
	DenoiseTexture& wide = a_effects ? pointResolvedFxWide : pointResolvedWide;
	bool ok = ensure(main, a_effects ? "RayTracing PointResolvedFx" : "RayTracing PointResolved");
	if (ok && a_wide)
		ok = ensure(wide, a_effects ? "RayTracing PointResolvedFxWide" : "RayTracing PointResolvedWide");
	if (!ok) {
		ReleasePointResolve();
		pointR6Fault = "its resolve textures could not be created (see the log)";
		logger::warn("[RayTracing] New Rules: Light Selection: could not create the resolve textures; off this session");
	}
	return ok;
}

void RayTracing::ReleasePointResolve()
{
	pointResolved = {};
	pointResolvedWide = {};
	pointResolvedFx = {};
	pointResolvedFxWide = {};
	pointResolvedBound = false;
	pointResolvedFxReady = false;
}

bool RayTracing::ResolvePointBand(ID3D11ShaderResourceView* a_slots, ID3D11ShaderResourceView* a_wide, ID3D11ShaderResourceView* a_remainder, bool a_effects)
{
	// (R6, spec-r6-r8 0.4 / 2.3) PointResolveCS: V = w V_slot + (1 - w) R per slot (PLBand), after the denoiser and the remainder, before anything reads
	// the slot values. a_effects (DLSS RR): the effect draws' filtered copy into pointResolvedFx. False (nothing written): the caller shows the slots
	// as traced (band weight 1) and reports why (pointResolveFailWhy).
	if (!a_slots || !a_remainder || !backend.PointBandSRV() || pending.width == 0 || pending.height == 0) {
		pointResolveFailWhy = !a_remainder ? "no remainder ratio this frame" : (!backend.PointBandSRV() ? "no band-weight texture" : "no slot values");
		return false;
	}
	if (!EnsurePointResolve(pending.width, pending.height, a_wide != nullptr, a_effects)) {
		pointResolveFailWhy = "its textures could not be created";
		return false;
	}
	auto* shader = GetShader(pointResolveCS, L"Data\\Shaders\\RayTracing\\PointResolveCS.hlsl", "PointResolveCS");
	if (!shader) {
		pointR6Fault = "its resolve shader (PointResolveCS) did not compile (see the log)";
		pointResolveFailWhy = "its shader did not compile";
		ReleasePointResolve();
		return false;
	}
	DenoiseTexture& main = a_effects ? pointResolvedFx : pointResolved;
	DenoiseTexture& wide = a_effects ? pointResolvedFxWide : pointResolvedWide;
	auto* context = globals::d3d::context;
	// (U1-3) t4 - t6: the trace's raw PLVis / PLIdx and DepthMask, b0 / b1 the frame's RayTracingCB and point CB (positions, the marks flag): a pixel
	// without an answer that took its donor's slots takes the donor's band weights (RayTracing/PointNoAnswer.hlsli, the denoiser's donor).
	ID3D11ShaderResourceView* srvs[7] = { a_slots, a_wide, backend.PointBandSRV(), a_remainder, backend.PointVisibilitySRV(), backend.PointSourcesSRV(), backend.DepthMaskSRV() };
	ID3D11UnorderedAccessView* uavs[2] = { main.uav.get(), a_wide ? wide.uav.get() : nullptr };
	ID3D11Buffer* cbs[2] = { combineCB->CB(), pointDenoiseCB->CB() };
	ID3D11Buffer* nullCbs[2]{};
	context->CSSetConstantBuffers(0, 2, cbs);
	context->CSSetShaderResources(0, 7, srvs);
	context->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
	context->CSSetShader(shader, nullptr, 0);
	context->Dispatch((pending.width + 7) / 8, (pending.height + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[7]{};
	ID3D11UnorderedAccessView* nullUavs[2]{};
	context->CSSetShaderResources(0, 7, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
	context->CSSetConstantBuffers(0, 2, nullCbs);
	context->CSSetShader(nullptr, nullptr, 0);
	return true;
}

void RayTracing::TakeR6TraceCounters(std::int64_t& o_enter, std::int64_t& o_leave, std::int64_t& o_fadeDropped, std::int64_t& o_capLights)
{
	const bool any = r6Trace.frames > 0;
	o_enter = any ? static_cast<std::int64_t>(r6Trace.enter) : -1;
	o_leave = any ? static_cast<std::int64_t>(r6Trace.leave) : -1;
	o_fadeDropped = any ? static_cast<std::int64_t>(r6Trace.fadeDropped) : -1;
	o_capLights = any ? static_cast<std::int64_t>(r6Trace.capLights / r6Trace.frames) : -1;  // the mean per selection since the last row
	r6Trace = {};
}

void RayTracing::ReleasePointWide()
{
	// (48a) Both sides: the denoised slots 4 - 5 here, the trace's texture in the backend. The pixel shaders' t46 is unbound first.
	if (pointBound) {
		ID3D11ShaderResourceView* nullSrv = nullptr;
		globals::d3d::context->PSSetShaderResources(46, 1, &nullSrv);
	}
	pointWide[0] = {};
	pointWide[1] = {};
	d3d11Bytes -= std::min(d3d11Bytes, pointWideD3D11Bytes);
	pointWideD3D11Bytes = 0;
	if (backend.IsReady() && backend.PointWideReady())
		backend.ReleasePointWideTextures();
	pointWideThisFrame = false;
	pointWideTraced = false;
	pointWideHistoryValid = false;
	pointWideIdleFrames = 0;
}

bool RayTracing::EnsurePointWide(std::uint32_t a_width, std::uint32_t a_height)
{
	// (48a) Lights per pixel 5 - 6: created on first use; a fresh texture holds no last frame (no sticky / history from it).
	const bool backendWasReady = backend.PointWideReady();
	if (!backend.EnsurePointWideTextures())
		return false;
	if (!backendWasReady)
		pointWideTraced = false;
	if (pointWide[0].texture && pointWide[1].texture) {
		D3D11_TEXTURE2D_DESC d{};
		pointWide[0].texture->GetDesc(&d);
		if (d.Width == a_width && d.Height == a_height)
			return true;
	}
	pointWide[0] = {};
	pointWide[1] = {};
	d3d11Bytes -= std::min(d3d11Bytes, pointWideD3D11Bytes);
	pointWideD3D11Bytes = 0;
	pointWideHistoryValid = false;
	bool ok = true;
	for (int i = 0; i < 2 && ok; ++i)
		ok = CreateDenoiseTexture(this, pointWide[i].texture, pointWide[i].srv, pointWide[i].uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing PointWide");
	if (!ok) {
		pointWide[0] = {};
		pointWide[1] = {};
		logger::warn("[RayTracing] Lights per pixel above 4: could not create the denoiser's slot 4 - 5 textures; 4 lights per pixel are traced");
		return false;
	}
	pointWideD3D11Bytes = static_cast<std::uint64_t>(a_width) * a_height * 2 * 4;
	d3d11Bytes += pointWideD3D11Bytes;
	return true;
}

bool RayTracing::EnsurePointDenoiser(std::uint32_t a_width, std::uint32_t a_height)
{
	if (pointVis[0].texture && pointVis[1].texture && pointIdx[0].texture && pointIdx[1].texture && pointDist[0].texture && pointDist[1].texture) {
		D3D11_TEXTURE2D_DESC d{};
		pointVis[0].texture->GetDesc(&d);
		if (d.Width == a_width && d.Height == a_height)
			return true;
	}
	ReleasePointDenoiser();
	bool ok = true;
	for (int i = 0; i < 2 && ok; ++i) {
		ok = CreateDenoiseTexture(this, pointVis[i].texture, pointVis[i].srv, pointVis[i].uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing PointVis") &&
		     CreateDenoiseTexture(this, pointIdx[i].texture, pointIdx[i].srv, pointIdx[i].uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing PointIdx") &&
		     CreateDenoiseTexture(this, pointDist[i].texture, pointDist[i].srv, pointDist[i].uav, a_width, a_height, DXGI_FORMAT_R16_FLOAT, "RayTracing PointDist");
	}
	if (!ok) {
		ReleasePointDenoiser();
		SwitchOffPointLights("could not create the denoiser textures");
		return false;
	}
	pointD3D11Bytes = static_cast<std::uint64_t>(a_width) * a_height * 2 * (4 + 4 + 2);
	d3d11Bytes += pointD3D11Bytes;
	pointHistoryValid = false;
	pointWrite = 0;
	return true;
}

// (53am) Window Beams: Softness From the Opening. Feeds the last read-back's probe answers, sends this frame's probes (records 0 - 1 of
// beamOpeningRecords: up to two per trace, two passes per beam, a few frames each), and writes the opening record of every traced beam with
// a soft opening (records 2 + slot; kSourceOpening on the source). Aimed fills aiming at such a beam take its record too. Off, outdoors, or
// without window beams: no records (the trace reads none: 53ai). The fits belong to the interior (cell, transition epoch, capture state).
void RayTracing::UpdateBeamOpenings(const float a_traceRect[4], double a_camX, double a_camY, double a_camZ, bool a_interior, std::uint32_t a_scan)
{
	beamOpeningThisFrame = false;
	beamOpeningStats = {};
	pointInput.openings = nullptr;
	if (!a_interior) {
		if (!beamOpenings.Entries().empty())
			beamOpenings.Clear();
		return;
	}
	if (!settings.PointBeamOpening || !settings.PointLightsWindowBeams)
		return;
	double lo[3], hi[3];
	if (!scene.HasCoverage() || !scene.GetInteriorBounds(lo, hi))
		return;  // the interior is not captured yet (the probes would measure a partial room): the slider meanwhile
	{
		std::uint64_t key = pairEpoch * 0x9E3779B97F4A7C15ull;
		if (auto* player = RE::PlayerCharacter::GetSingleton())
			if (auto* cell = player->GetParentCell())
				key ^= reinterpret_cast<std::uintptr_t>(cell);
		key ^= scene.HasCoverage() ? 0x5bd1e995ull : 0ull;
		beamOpenings.SetScene(key | 1ull);
	}
	const std::uint32_t frame = globals::state->frameCount;
	const auto& bs = backend.GetStats();
	if (bs.openingSamples != beamOpeningSamplesSeen) {
		beamOpeningSamplesSeen = bs.openingSamples;
		beamOpenings.Feed(bs.openingWords.data(), frame);
	}
	const double camera[3] = { a_camX, a_camY, a_camZ };
	// The box the trace's probe and beam rays use: the traced rect (camera-relative xy) and the interior's z.
	RayTracingBeamOpening::Box box;
	box.lo[0] = a_traceRect[0] + a_camX;
	box.lo[1] = a_traceRect[1] + a_camY;
	box.lo[2] = lo[2];
	box.hi[0] = a_traceRect[2] + a_camX;
	box.hi[1] = a_traceRect[3] + a_camY;
	box.hi[2] = hi[2];
	const auto& slotBeams = pointSelector.SlotBeams();
	std::vector<RayTracingBeamOpening::BeamDesc> beams;
	std::array<int, RayTracingPointLights::kMaxSources> beamOf{};
	beamOf.fill(-1);
	for (std::uint32_t s = 0; s < a_scan && s < RayTracingPointLights::kMaxSources; ++s) {
		const auto& src = pointSources[s];
		if (!(src.info[0] & RayTracingPointLights::kSourceBeam) || !slotBeams[s])
			continue;
		RayTracingBeamOpening::BeamDesc d;
		d.key = slotBeams[s];
		for (int k = 0; k < 3; ++k) {
			d.pos[k] = static_cast<double>(src.posRadius[k]) + camera[k];
			d.dir[k] = src.spot[k];
		}
		const double dl = std::sqrt(d.dir[0] * d.dir[0] + d.dir[1] * d.dir[1] + d.dir[2] * d.dir[2]);
		if (!(dl > 1e-6) || !std::isfinite(src.spot[3]) || src.spot[3] <= 0.0f)
			continue;
		for (int k = 0; k < 3; ++k)
			d.dir[k] /= dl;
		d.tanW = src.spot[3];
		d.radius = std::max(static_cast<double>(src.posRadius[3]), 1.0);
		beamOf[s] = static_cast<int>(beams.size());
		beams.push_back(d);
	}
	if (beams.empty())
		return;
	beamOpeningRecords.fill(RayTracingBeamOpening::Record{});
	beamOpenings.Frame(beams, box, camera, frame, beamOpeningRecords.data());
	beamOpeningStats.beams = static_cast<std::uint32_t>(beams.size());
	for (std::uint32_t s = 0; s < a_scan && s < RayTracingPointLights::kMaxSources; ++s) {
		if (beamOf[s] < 0)
			continue;
		const auto* e = beamOpenings.Find(slotBeams[s]);
		if (beamOpenings.OpeningRecord(slotBeams[s], camera, frame, beamOpeningRecords[RayTracingRT::kPointOpeningProbes + s])) {
			pointSources[s].info[0] |= RayTracingPointLights::kSourceOpening;
			beamOpeningThisFrame = true;
			++beamOpeningStats.soft;
		} else if (!e || !e->done) {
			++beamOpeningStats.pending;
		} else if (e->fit.masked) {
			++beamOpeningStats.masked;
		} else if (e->fit.patterned) {
			++beamOpeningStats.patterned;
		} else {
			++beamOpeningStats.none;
		}
	}
	// Aimed fills (the floor patch of a light shaft: rays to a window spot) aiming at a beam with an opening: the same opening.
	for (std::uint32_t s = 0; s < a_scan && s < RayTracingPointLights::kMaxSources; ++s) {
		const auto& src = pointSources[s];
		if (!(src.info[0] & RayTracingPointLights::kSourceAim))
			continue;
		for (std::uint32_t b = 0; b < a_scan && b < RayTracingPointLights::kMaxSources; ++b) {
			if (!(pointSources[b].info[0] & RayTracingPointLights::kSourceOpening) || !(pointSources[b].info[0] & RayTracingPointLights::kSourceBeam))
				continue;
			const float dx = src.spot[0] - pointSources[b].posRadius[0], dy = src.spot[1] - pointSources[b].posRadius[1], dz = src.spot[2] - pointSources[b].posRadius[2];
			if (dx * dx + dy * dy + dz * dz <= 4.0f) {
				beamOpeningRecords[RayTracingRT::kPointOpeningProbes + s] = beamOpeningRecords[RayTracingRT::kPointOpeningProbes + b];
				pointSources[s].info[0] |= RayTracingPointLights::kSourceOpening;
				++beamOpeningStats.aimed;
				break;
			}
		}
	}
	pointInput.openings = beamOpeningRecords.data();
}

bool RayTracing::PreparePointLights(RayTracingRT::FrameInput& a_input, const float a_traceRect[4], double a_camX, double a_camY, double a_camZ, float a_sunStrength,
	bool a_interior)
{
	pointK = 0;
	beamOpeningThisFrame = false;  // (53am) set again by UpdateBeamOpenings
	pointWideThisFrame = false;  // (48a)
	pointExtraThisFrame = false;  // (48c)
	pointRemThisFrame = false;  // (50n)
	pointR6ThisFrame = false;  // (R6)
	waterTraced = false;  // (47i)
	waterGateLights.clear();  // (47p)
	if (!PointLightsOn() || !backend.PointAvailable())  // (47n) no MaskTemp needed (the sun may be "Off")
		return false;
	// (46c) Sized to the render area (2560x1440 behind DLSS Quality at 4K), not to the shadow mask (the output size): the
	// trace and the pixel shaders only ever address the render area. Recreated when the render size changes.
	const std::uint32_t width = std::max(a_input.renderWidth, 1u), height = std::max(a_input.renderHeight, 1u);
	if (!backend.EnsurePointTextures(width, height)) {
		if (!backend.PointFault().empty())
			SwitchOffPointLights(backend.PointFault());
		return false;
	}
	if (!EnsurePointDenoiser(width, height))
		return false;

	RayTracingPointLights::Config config;
	config.ssplsNonRT = true;  // (46y) Screen-Space Shadows for Non-RT Casters: permanent (47o)
	config.waterBed = pointWaterOn;  // (47h) Point Light Shadows on Water: permanent (47o) unless its resources failed
	config.ssplsContact = settings.PointLightsSSPLSContact;
	// (50p) SSPLS: Only Where Ray Tracing Has No Answer (Screen Space Point Light Shadows page). R1: indoors a light with a traced shadow at a
	// pixel gets no SSPLS there (no kSSPLSNonRT in its tag: Lighting's rtShadow test skips it; the RT scene holds the whole interior);
	// outdoors it keeps SSPLS only for the casters the ray tracer does not see (grass, terrain, LOD: not in the TLAS) with contact length 0
	// (no traced caster counts at all: the 46y contact segment was wrong more often than right -- halos, view-dependent). R3: spot / beam
	// lights carry their mask source. (50r) Fixed on whenever SSPLS runs; the 50q R1 diagnostic (keep SSPLS beside traced lights indoors)
	// is removed.
	if (globals::features::screenSpacePointLightShadows.RtNoAnswerOnlyWanted()) {
		config.ssplsNonRT = !a_interior;
		config.ssplsContact = 0.0f;
		config.maskSourceTags = true;
	}
	const PointTierParams tier = ResolvePointTier();  // (47n)
	config.maxSources = static_cast<std::uint32_t>(std::clamp(tier.maxSources, 8, static_cast<int>(RayTracingPointLights::kMaxSources)));
	config.maxDistance = tier.distance;
	config.clearance = settings.PointLightsClearance;
	// (46c) Indoors: spot shadow lights, window beams, the lights whose shadow map was left out this frame.
	config.interior = a_interior;
	config.beams = settings.PointLightsWindowBeams;
	// (46d) The player's lights (never shadowed by the player's own body) and ownerless spell / effect lights.
	// (47q) Tier knobs: the player's lights from Medium up, spell / effect lights in High and Ultra (Custom: the two keys). NPC-carried
	// lights are always traced.
	config.player = tier.player;
	config.effects = tier.effects;
	// (46s)
	config.meshless = static_cast<std::uint32_t>(std::clamp(settings.PointLightsMeshless, 0, 3));  // (50a) + Soft
	// (53p) Give to Nearby Fires; Window Fill Lights: Trace Soft (+ strength). Window fills only indoors (outdoors the
	// window-fill category is the glow of panes seen from outside; nothing to shadow).
	config.giveToFires = settings.PointGiveToFires;
	config.giveSmooth = settings.PointGiveToFires && settings.PointGiveSmooth;  // (53u) Smooth Hand-overs
	config.windowFill = settings.PointWindowFill && config.interior;
	config.windowFillStrength = settings.PointWindowFillStrength;
	config.windowFillAfter = settings.PointWindowFillAfter;    // (53s) Window Fills After Candles
	config.windowFillStrong = settings.PointWindowFillStrong;  // (53s) Window Fill Lights: Only Strong Ones
	// (46x) Direct fills' emitter. (47m) Native shadow lights, stable selection, steady flickering lights, merge hysteresis, direct
	// fills, plugin-only fill fixtures, wider window beams, portals and room boxes are always on.
	config.directEmitter = std::min(std::max(settings.PointLightsSize, 0.0f) * 4.0f, 64.0f);
	config.steadySelection = settings.PointSteadySelection;  // (50n) Steady Light Selection (CPU)
	// (50n) Remainder Ray: this frame's trace samples the remainder (both textures made on first use; failing that: off this frame). Decided here,
	// before the selection: the admission band and the light tags (kTagRemainder, LLF reads them before the denoiser) follow it.
	// (50r) The switch is fixed on (its "switched off: release the memory" branch is gone).
	pointRemThisFrame = !pointRemFailed && EnsurePointRemainder(width, height);
	config.remainder = pointRemThisFrame;
	// (50o) With the remainder ray: the history-free merge within this distance; merged groups cast as an area light (at least the Light Size).
	config.remainderMergeDistance = settings.PointRemainderMergeDistance;
	pointR6.SetMergedEmitters(settings.NewRuleR6MergedEmitters);  // (R6 fix 54m) the producer only (not a Config field: Config is serialised)
	config.emitter = std::max(settings.PointLightsSize, 0.0f);
	// (53q) Steady Light Shadows (master off = 53p for every part).
	config.steadyShadows = settings.PointSteadyShadows;
	config.shadowFade = settings.PointSteadyShadows && settings.PointShadowFade;
	config.fadeNoFlash = settings.PointFadeNoFlash;  // (53s) Fade Without Flashes (with shadowFade)
	config.joinFade = settings.PointJoinFade;        // (53u) Lights Joining a Group Fade In (with shadowFade and fadeNoFlash)
	config.noHardCut = settings.PointSteadyShadows && settings.PointNoHardCut;
	// (S2.2 C7) Merge Far Lights (B3) and its Not Through Walls wall test are deleted (Light Merge Distance stays).
	// B1: SSPLS's ray as a share of the light distance (Lighting: min(distance x RayLength, 0.95 x distance)); 0 when SSPLS does not run.
	{
		const auto& sspls = globals::features::screenSpacePointLightShadows;
		config.ssplsFraction = (sspls.loaded && sspls.settings.Enable) ? std::clamp(sspls.settings.RayLength, 0.0f, 0.95f) : 0.0f;
	}
	// (53aa) 53x: High's 64-source cap lives in kPointTiers; Merge Far Lights no longer raises it (it did from 48 here).
	double reachPoint[3]{};
	if (auto* player = RE::PlayerCharacter::GetSingleton()) {
		const auto p = player->GetPosition();
		if (std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z)) {
			reachPoint[0] = p.x;
			reachPoint[1] = p.y;
			reachPoint[2] = p.z + 64.0;  // about the chest
			config.reachPoint = reachPoint;
		}
	}
	UpdateBeamShares();
	config.forced = a_interior && !skippedLights.empty() ? &skippedLights : nullptr;
	// (46e) The characters in this frame's TLAS: a light one of them carries skips that character's body.
	config.owners = (a_input.skinDraws && !a_input.skinDraws->empty()) ? &characters.Owners() : nullptr;
	// (46q) Carrier Casts Shadows (always, 47m): the player in third person is its own lights' carrier too (first person: as 46p,
	// the player's body is never tested against its own lights; the first-person arm would cover most of the view).
	{
		auto* playerCamera = RE::PlayerCamera::GetSingleton();
		// (R2) In first person too once the player's hand and held item are told by identity (the carried group).
		config.playerCarrier = playerCamera && (!playerCamera->IsInFirstPerson() || (NewCharacterTable() && characters.PlayerHoldsLight()));
	}
	// (53z) The Ray Probe: a probe frame labels every source slot (its light list).
	const bool labelSlots = rayProbeEnabled && rayProbeRequested.load();
	config.labelSlots = labelSlots;
	const double camera[3] = { a_camX, a_camY, a_camZ };
	const float worldRect[4] = { static_cast<float>(a_traceRect[0] + a_camX), static_cast<float>(a_traceRect[1] + a_camY),
		static_cast<float>(a_traceRect[2] + a_camX), static_cast<float>(a_traceRect[3] + a_camY) };
	const auto& viewProj = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraViewProj(0);
	static_assert(sizeof(viewProj) == sizeof(float) * 16);
	float viewProjF[16];
	std::memcpy(viewProjF, &viewProj, sizeof(viewProjF));
	// (R6, specs\spec-r6-r8.md 2) New Rules: Light Selection: the producer (R6Producer.h) makes this frame's table in place of the old Selector, when the
	// family runs (FamilyWhyNot: switch, Visibility Rules New, Ray Start, Ray Tracing / Point Light Shadows on, the remainder ratio) and this frame's
	// remainder is bound (the trace's new arm needs it) and the band texture exists. Switching either way clears both selections (and the Mirror
	// Check's frozen copy): the slots mean other lights now, every slot's denoiser history is dropped (slot motion 255).
	pointR6ThisFrame = false;
	const bool r6Wanted = FamilyRuns(Family::kLightSelection) && pointRemThisFrame;
	if (r6Wanted && !backend.EnsurePointBandTexture() && !pointR6Fault)
		pointR6Fault = "the band-weight texture could not be created (see the log)";
	const bool r6 = r6Wanted && !pointR6Fault && backend.PointBandReady();
	if (!settings.NewRuleLightSelection && backend.PointBandReady())
		backend.ReleasePointBandTexture();  // switched off: the memory back
	if (r6 != pointR6Last) {
		pointSelector.Clear();
		RayTracingSelectorMirror::Clear();
		pointR6.Clear();
		pointR6Last = r6;
	}
	std::uint32_t scan = 0;
	std::uint32_t groupCount = 0;
	if (r6) {
		scan = RayTracingPointLights::SelectOnEngineR6(pointSelector, pointR6, config, camera, worldRect, globals::state->frameCount, pointSources.data());
		groupCount = std::min(pointR6.GroupCount(), RayTracingR6::kGroupRecords);
		std::copy_n(pointR6.Group(), RayTracingR6::kGroupRecords, pointGroup.begin());
		pointR6ThisFrame = true;
		const auto& counts = pointR6.Counts();
		r6Trace.enter += counts.enter;
		r6Trace.leave += counts.leave;
		r6Trace.fadeDropped += counts.fadeDropped;
		r6Trace.capLights += counts.capLights;
		++r6Trace.frames;
	} else {
		scan = pointSelector.Select(config, camera, viewProjF, worldRect, globals::state->frameCount, pointSources.data());
		// (S3.1a C7) TEMPORARY: the Mirror Check's kind "selector" (the frozen Selector beside the live one; legacy wins).
		scan = RayTracingSelectorMirror::Run(config, camera, viewProjF, worldRect, globals::state->frameCount, pointSources.data(), pointSelector, scan);
		// (S3.1b B8.SF2) The light-input recording: whether the mirror replaced this frame's outputs (nothing unless a capture records).
		RayTracingLightRec::Mirror(globals::state->frameCount, RayTracingSelectorMirror::AdoptedFrame() == globals::state->frameCount);
	}
	// (R6 / R7, spec-r6-r8 0.2) The family header record (Info.x = family bits, bytes 48 - 51; R6: PosRadius.x = the group-only record count as uint
	// bits, bytes 0 - 3). A bit only for a family whose producer made this frame's data: R6's when the producer ran (the speculative second bucket
	// is not in this build: never sent).
	{
		std::uint32_t bits = FamilyBits() & ~(RayTracingFamilies::kFamLightSelection | RayTracingFamilies::kFamSplitRemainder);
		if (NewRayStart())  // (fix54m) the R1 world-receiver fixes of the point kernel
			bits |= (settings.NewRuleOwnSheet ? RayTracingFamilies::kFamRoSheet : 0u) | (settings.NewRuleTrustTriangle ? RayTracingFamilies::kFamRoTrust : 0u) |
			        (settings.NewRuleSmoothWorld ? RayTracingFamilies::kFamRoSmooth : 0u) |
			        (SoftTerminatorWhyNot() == nullptr ? RayTracingFamilies::kFamSoftTerm : 0u) |  // (fix54m F4); (54n D1)
			        (settings.NewRuleOneStart ? RayTracingFamilies::kFamOneStart : 0u) |      // (A2) One Start in Every Pass
			        (SkinMapSend() ? RayTracingFamilies::kFamSkinMap : 0u) |  // (54p item 5)
			        (SkinFadeWhyNot() == nullptr ? RayTracingFamilies::kFamSkinFade : 0u);  // (V1 F2)
		if (NewRayStart() && settings.NewRuleOneStart && pointWaterOn)
			oneStartWaterFrame = globals::state->frameCount;  // (A2) the point kernel's new-rules twin reads the bit (its water rays, where water is in view)
		if (pointR6ThisFrame)
			bits |= RayTracingFamilies::kFamLightSelection;
		std::memset(pointFamilies.data(), 0, 64);
		std::memcpy(pointFamilies.data() + 48, &bits, sizeof(bits));
		const std::uint32_t group = pointR6ThisFrame ? groupCount : 0u;
		std::memcpy(pointFamilies.data(), &group, sizeof(group));
	}
	// (R2) A light its carrier holds (within the carrier clearance of a light below a hand node): the traces skip the carried group by identity (Visibility.hlsli VisCarrierSkip).
	// Every other light of a carrier (a spell, glowing armour) keeps the carrier clearance; the player's in first person the exclusion of the player.
	// Set after the selection: its outputs stay comparable with the frozen selector's.
	if (NewCharacterTable()) {
		auto* playerCamera = RE::PlayerCamera::GetSingleton();
		const bool firstPerson = playerCamera && playerCamera->IsInFirstPerson();
		// (R6) The group-only records too (their rays skip the carried group the same way).
		const std::uint32_t tableRecords = std::min<std::uint32_t>(scan, static_cast<std::uint32_t>(pointSources.size()));
		const std::uint32_t groupRecords = pointR6ThisFrame ? std::min<std::uint32_t>(groupCount, static_cast<std::uint32_t>(pointGroup.size())) : 0u;
		for (std::uint32_t i = 0; i < tableRecords + groupRecords; ++i) {
			auto& source = i < tableRecords ? pointSources[i] : pointGroup[i - tableRecords];
			const std::uint32_t owner = source.info[3] & 0xFFFFFFu;
			if (owner == 0)
				continue;
			const double at[3] = { source.posRadius[0] + a_camX, source.posRadius[1] + a_camY, source.posRadius[2] + a_camZ };
			if (characters.HoldsLight(owner, at, std::clamp(settings.CarrierClearance, 0.0f, 64.0f))) {
				source.info[3] |= kPointSourceCarriedHand;
			} else if (firstPerson && owner == characters.PlayerKey()) {
				source.info[0] |= RayTracingPointLights::kSourceNoPlayer;
				source.info[3] = 0;
			}
		}
	}
	// (S3.1a C3) The unanswered-light count (N5): lights read as lit with presence > 0 (Light Limit Fix's fade; < 0 = Lights Fade In and Out
	// off: present) and no source.
	{
		const auto [unanswered, native] = pointSelector.CountUnanswered([](const RE::BSLight* a_light) { return Util::LightRegistry::Get().PeekPresenceShare(a_light) != 0.0f; });
		visUnansweredLights = unanswered;
		visUnansweredNative = native;
		visCountedThisFrame = true;
	}
	if (labelSlots) {
		rayProbeMeta.lights.clear();
		rayProbeLabelFrame = globals::state->frameCount;
		for (const auto& l : pointSelector.SlotLabels()) {
			RayProbe::LightLabel label;
			label.slot = l.slot;
			label.label = l.label;
			label.censusId = l.censusId;
			label.kind = l.kind == 1 ? "the player's" : (l.kind == 2 ? "spell / effect" : "world light");
			label.category = Util::LightCensus::CategoryName(static_cast<Util::LightCensus::Category>(l.category));
			label.native = l.native;
			label.spot = l.spot;
			label.members = l.members;
			label.radius = l.radius;
			label.intensity = l.intensity;
			std::copy_n(l.pos, 3, label.pos);
			rayProbeMeta.lights.push_back(std::move(label));
		}
	}
	lastSlotBeams = pointSelector.SlotBeams();  // (46g) the warm-up report reads the counters of these slots a few frames later
	// (47p) The water prep gate's sources (world position, reach).
	waterGateLights.clear();
	for (std::uint32_t s = 0; s < scan && s < pointSources.size(); ++s) {
		const auto& p = pointSources[s].posRadius;
		waterGateLights.push_back({ p[0] + a_camX, p[1] + a_camY, p[2] + a_camZ, static_cast<double>(std::max(p[3], 0.0f)) });
	}
	pointEmitterMask = pointSelector.EmitterSlots();  // (46x)
	pointEmitterRadius = config.directEmitter;
	if (scan == 0)
		return false;

	std::uint32_t K = static_cast<std::uint32_t>(ValidPointK(a_interior ? tier.kInterior : tier.k));
	// (48a) Lights per pixel 5 - 6: slots 4 - 5 in their own textures, made on the first such frame (failing that: 4 slots). Freed again
	// after kPointWideIdleFrames point frames at K <= 4 (outdoors, a lower tier), so K <= 4 costs nothing once they are gone.
	// (48c) Extra Lights Where Crowded (K < 6): the extra ranks K..3 go to the main slots; ranks 4 - 5 need the slot 4 - 5 textures, kept (made)
	// while the trace reports pixels whose extra rank 4 - 5 passed its cut (read back a few frames late; counted also while the textures are
	// missing), freed like 48a after kPointWideIdleFrames point frames without. (48c) After the slot 4 - 5 denoiser failed: 4 slots.
	const bool extra = settings.PointExtraSlots && K < 6;  // (48c) Extra Lights Where Crowded: (53q) a switch again (default on)
	// (50f) Held over the read-back's blind window: the want of the trace about to go out is unknown for as many traces as are in flight
	// (submitted, not read back yet: latency), so slots 4 - 5 stay on until the read-backs show no want for as many traces after the last
	// one that had it. 48c followed each read-back alone: a want of a few pixels that came and went switched slots 4 - 5 per frame (ranks
	// 5 - 6 lost their ray that frame, their history restarted on the next).
	const auto& wideStats = backend.GetStats();
	const std::uint64_t wideLatency =
		wideStats.pointTracesSubmitted > wideStats.pointCounterReadTrace ? wideStats.pointTracesSubmitted - wideStats.pointCounterReadTrace : 0u;
	const bool extraWide = extra && wideStats.pointExtraWideWantTrace != 0 && wideStats.pointCounterReadTrace >= wideStats.pointExtraWideWantTrace &&
	                       wideStats.pointCounterReadTrace - wideStats.pointExtraWideWantTrace <= wideLatency;
	const bool wantWide = !pointWideDenoiseFailed && (K > 4 || extraWide);
	const bool wide = wantWide && EnsurePointWide(width, height);
	if (K > 4 && !wide)
		K = 4;
	pointExtraThisFrame = extra;
	if (wide) {
		pointWideIdleFrames = 0;
	} else if (backend.PointWideReady() || pointWide[0].texture) {
		// (49b) Hitch fix D: kept for the session once made (no free / re-create churn: +15.8 MB at most).
		if ((!ReserveOn() || !PointWideMayBeUsed()) && ++pointWideIdleFrames >= kPointWideIdleFrames) {  // (53q) Extra off: not kept for it
			logger::info("[RayTracing] Lights per pixel above 4: unused for {} frames, slot 4 - 5 textures freed", kPointWideIdleFrames);
			ReleasePointWide();
		}
	}
	const bool widePrev = wide && pointWideTraced;
	pointNextWide = wide;  // (50f) pointWideTraced follows once this trace is submitted (CommitPointTraceState)
	pointWideThisFrame = wide;
	pointInput.wide = wide;
	pointInput.nearSkip = pointCapture.Wants();  // (50i) the capture-only near-skip record (Capture Shadow Pipeline Frames)
	auto& c = pointInput.constants;
	std::memcpy(c.invViewProj, a_input.constants.invViewProj, sizeof(c.invViewProj));
	std::copy_n(a_input.constants.renderSize, 4, c.renderSize);
	std::copy_n(a_traceRect, 4, c.rect);
	std::uint32_t flags = 0;
	if (a_input.skinDraws && !a_input.skinDraws->empty()) {
		flags |= kPointFlagCharacters | kPointFlagCharCull;
		if (auto* playerCamera = RE::PlayerCamera::GetSingleton(); playerCamera && playerCamera->IsInFirstPerson())
			flags |= kPointFlagFirstPerson;
	}
	flags |= kPointFlagSticky;  // (46g) Stable Light Selection: fixed (47m)
	// (46y) Screen-Space Shadows for Non-RT Casters: the trace marks the pixels whose surface is a traced caster (PLIdx.w bit 7).
	if (globals::features::screenSpacePointLightShadows.loaded && globals::features::screenSpacePointLightShadows.settings.Enable)
		flags |= kPointFlagRtSurface;
	// (46n) Window Beam Culling: fixed (47m) at "Faces Toward the Room" ((47q) no flag: the shader always culls so).
	// (47i) Point Light Shadows on Water: the water distance of last frame (its prep ran after last frame's water draws) is traced
	// from; with no prep last frame (no water drawn) the distance is cleared, so the Water shader never matches a stale one.
	std::memcpy(waterInvViewProj, a_input.constants.invViewProj, sizeof(waterInvViewProj));
	waterRenderWidth = width;
	waterRenderHeight = height;
	// (47l) Distant LOD water may be left out of the prep this frame only when the loaded cells' edge lies farther from the camera than
	// any point-light source reaches (sources within PointLightsDistance of the camera, radius at most 4096; 512 units of margin).
	waterLodSkip = false;
	if (!a_interior) {  // (47l) Skip Distant LOD Water: always (47m)
		float core[4];
		if (scene.GetLoadedRect(core, false)) {
			const double edge = std::min({ a_camX - core[0], a_camY - core[1], core[2] - a_camX, core[3] - a_camY });
			waterLodSkip = edge > static_cast<double>(tier.distance) + 4096.0 + 512.0;
		}
	}
	if (pointWaterOn && !WaterThisFrameWanted()) {  // (R8) Water This Frame traces the water itself (TraceFogCS FOG_WATER)
		if (backend.EnsurePointWaterTextures()) {
			const uint32_t frame = globals::state->frameCount;
			if (waterPrepFrame != UINT32_MAX && frame - waterPrepFrame == 1u && waterDistValid) {
				flags |= kPointFlagWater;
				waterTraced = true;
			} else if (waterDistValid) {
				const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
				globals::d3d::context->ClearUnorderedAccessViewFloat(backend.PointWaterDistUAV(), zero);
				waterDistValid = false;
			}
		}
	} else if (backend.PointWaterReady()) {
		backend.ReleasePointWaterTextures();
		waterDistValid = false;
	}
	// (47w) Adaptive skip coverage counts: (48o) never (Skip the Game's Shadow Maps and Adaptive are fixed off).
	pointInput.coverageCount = 0;
	// (48o) Always on: (47x) Trace Lights on Curved Surfaces Reliably; (47z) Window Beams: Respect Their Range; (48a) Window Beams: Smooth
	// Edges; (48k) Noise Fix: Decorrelated Sampling, Consistent Dark Side. (49h) Close-Contact Shadows on Characters: a switch again (default on).
	if constexpr (Settings::PointCloseContact)
		flags |= kPointFlagCloseContact;
	flags |= kPointFlagCurvedRanking | kPointFlagBeamRange | kPointFlagBeamSmooth | kPointFlagNoiseDecorrelate;
	// (49m) Dark Side Test (0 Off / 1 Original = 48k-49j / 2 Tolerant), Grazing-Angle Offset, Smooth Shadow Edges (extra rays), Soft Hand-Off
	// for Weak Lights. The last two switch the trace to the fractional encoding, which the denoiser of this frame must read too.
	if constexpr (Settings::PointDarkSideTest >= 1)
		flags |= kPointFlagNoiseDarkSide;
	if constexpr (Settings::PointDarkSideTest >= 2)
		flags |= kPointFlagDarkTolerant;
	if constexpr (Settings::PointGrazingOffset)
		flags |= kPointFlagGrazeOffset;
	if constexpr (Settings::PointSoftCut)
		flags |= kPointFlagSoftCut;
	if constexpr (Settings::PointSoftCut && Settings::PointBeamNoSoftCut)  // (50k) (50p) fixed on
		flags |= kPointFlagBeamNoSoftCut;
	if constexpr (Settings::PointMemorylessChoice)  // (50n) Memoryless Per-Pixel Choice (GPU) (50p) fixed on
		flags |= kPointFlagMemoryless;
	pointInput.remainder = pointRemThisFrame;  // (50n) Remainder Ray (Ratio Estimator)
	if (pointRemThisFrame)
		flags |= kPointFlagRemainder;
	pointFractionalThisFrame = settings.PointSoftCut;  // (50b) Smooth Shadow Edges (extra rays) deleted
	// (53r) Window Light / Lamp Light: No Patches on Bodies (their partial shadows ride the fractional encoding of kPointFlagSoftCut). The
	// body mark (PrepareCS RT_BODY_MARK, in PrepareDepthMask right after this) is made only while one of them is on: off, DepthMask is 53q's.
	// (53t) Items 1 - 4 inside the 53r rules (the shader applies them only with a 53r flag; the mark failing clears those).
	std::uint32_t bodyRules = 0;
	if constexpr (Settings::PointSoftCut) {
		if (settings.PointBodyBeam)
			flags |= kPointFlagBodyBeam;
		if (settings.PointBodyLamp)
			flags |= kPointFlagBodyLamp;
		bodyMarkThisFrame = settings.PointBodyBeam || settings.PointBodyLamp;
		bodyMarkTight = bodyMarkThisFrame && settings.PointBodyOnBody;  // (53v) item 6
		bodyClothMark = bodyMarkThisFrame && settings.PointBodyCloth && settings.PointBodyClothMark;  // (53w)
		if (bodyMarkThisFrame) {
			bodyRules = (settings.PointBodySide ? kPointBody2Side : 0u) | (settings.PointBodySmooth ? kPointBody2Smooth : 0u) | (settings.PointBodyOnBody ? kPointBody2OnBody : 0u) |
			            (settings.PointBodyNoBack ? kPointBody2NoBack : 0u) | (settings.PointBodyCloth ? kPointBody2Cloth : 0u) |
			            (bodyClothMark ? kPointBody2ClothMark : 0u) |  // (53w)
			            (debugView == DebugView::PLCharNormal ? kPointBody2DebugNormal : 0u);  // (53v) the debug view
			// (53ac) The shared Visibility rules (master Reference Rules (Debug); each item off = 53aa).
			if (settings.VisReferenceRules)
				bodyRules |= (settings.VisNoGate ? kPointBody2NoGate : 0u) | (settings.VisOwnTriSide ? kPointBody2OwnTriSide : 0u) |
				             (settings.VisHairCaster ? kPointBody2HairCaster : 0u) |
				             (settings.VisHairCaster && settings.VisHairOnCard ? kPointBody2HairOnCard : 0u) |  // (53af) A. / B. / C.
				             (settings.VisHairCaster && settings.VisHairOnly ? kPointBody2HairOnly : 0u) |
				             (settings.VisHairCaster && settings.VisHairStochastic ? kPointBody2HairStoch : 0u) |
				             (settings.VisNearRelease && !NewRayStart() ? kPointBody2NearRelease : 0u) | (settings.VisShadingOffset ? kPointBody2ShadeOffset : 0u);  // (53ai)
		}
	}
	// (53ac) Water: Characters Shadow From the Surface (independent of the body rules: the water rays have no receiver character).
	if (settings.VisReferenceRules && settings.VisWaterTMin0)
		bodyRules |= kPointBody2WaterTMin0;
	// (50b) Blue-Noise Sampling (loaded on first use; its copy goes out in this frame's point list before the trace).
	if (settings.PointBlueNoise && backend.EnsurePointBlueNoise())
		flags |= kPointFlagBlueNoise;
	// (50e) RR: White-Noise Sampling: on the DLSS RR route (the denoiser of this frame, decided as FinishPointLights will) the disc samples
	// come from an independent hash per pixel, frame, slot and source (Ray Reconstruction wants uncorrelated per-pixel noise; the tiled
	// blue noise is a screen-space pattern shared by the lights). Other denoisers: unchanged.
	if (settings.PointRRWhiteNoise && DenoiseRoute::PointWhiteNoise(EffectivePointDenoiser()))  // (S3.2 C2)
		flags |= kPointFlagWhiteNoise;
	if (wide)  // (48a)
		flags |= kPointFlagWide | (widePrev ? kPointFlagWidePrev : 0u);
	if (extra)  // (48c)
		flags |= kPointFlagExtra;
	// (47z) Stable Light Choice When the Camera Moves: last trace's camera -> this frame's camera-relative positions to last trace's clip
	// space, one matrix (last view-projection x the translation by the camera's move), appended to the sources (Backend). The trace
	// reads its copy of last frame's PLIdx there. Without a last camera: 47y (the same pixel).
	pointInput.reproject = false;
	// (48c) This frame's jitter in NDC (x right, y up), the offset between the jittered and the unjittered view-projection of the same frame:
	// jittered row r = unjittered row r + j_r x row 3 (r = 0, 1), so j_r = (difference . row 3) / |row 3|^2. Not finite or more than 4 px:
	// none (a matrix that is not a jittered copy). Recorded every trace, so the first frame after the switch goes on has last frame's too.
	float jitterNow[2] = { 0.0f, 0.0f };
	{
		const auto& unjittered = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraViewProjUnjittered(0);
		float unjitteredF[16];
		std::memcpy(unjitteredF, &unjittered, sizeof(unjitteredF));
		double w2 = 0.0;
		for (int c4 = 0; c4 < 4; ++c4)
			w2 += static_cast<double>(viewProjF[12 + c4]) * viewProjF[12 + c4];
		for (int r = 0; r < 2 && w2 > 1e-20; ++r) {
			double dot = 0.0;
			for (int c4 = 0; c4 < 4; ++c4)
				dot += (static_cast<double>(viewProjF[r * 4 + c4]) - unjitteredF[r * 4 + c4]) * viewProjF[12 + c4];
			const double j = dot / w2;
			const double limit = 8.0 / static_cast<double>(r == 0 ? width : height);  // 4 px in NDC (2 / size per px)
			jitterNow[r] = std::isfinite(j) && std::abs(j) <= limit ? static_cast<float>(j) : 0.0f;
		}
	}
	if (pointPrevValid) {  // (48o) Stable Light Choice When the Camera Moves always on
		const double delta[3] = { a_camX - pointPrevCamera[0], a_camY - pointPrevCamera[1], a_camZ - pointPrevCamera[2] };
		for (int r = 0; r < 4; ++r) {
			const float* row = pointPrevViewProj + r * 4;
			pointInput.reprojectMatrix[r * 4 + 0] = row[0];
			pointInput.reprojectMatrix[r * 4 + 1] = row[1];
			pointInput.reprojectMatrix[r * 4 + 2] = row[2];
			pointInput.reprojectMatrix[r * 4 + 3] = static_cast<float>(static_cast<double>(row[3]) + row[0] * delta[0] + row[1] * delta[1] + row[2] * delta[2]);
		}
		// (48c) Stable Light Choice: Jitter Fix. Last trace's matrix is jittered by its jitter, this frame's positions come from pixel centres
		// under this frame's jitter: a still camera landed (this jitter - last jitter) off the pixel centre, often in the neighbour (48b).
		// Shift the result by this frame's jitter minus last frame's (clip.xy += delta x clip.w: rows 0 / 1 += delta x row 3), so a still
		// camera maps every pixel centre onto itself; a moving camera keeps the true motion. (48o) Always on.
		{
			const float jx = jitterNow[0] - pointPrevJitter[0], jy = jitterNow[1] - pointPrevJitter[1];
			for (int c4 = 0; c4 < 4; ++c4) {
				const float w = pointInput.reprojectMatrix[12 + c4];
				pointInput.reprojectMatrix[0 + c4] += jx * w;
				pointInput.reprojectMatrix[4 + c4] += jy * w;
			}
		}
		pointInput.reproject = true;
		flags |= kPointFlagStickyReproject;
	}
	// (50p) (50l) Stable Light Choice: Same Surface Only removed (no sticky choice with Memoryless Per-Pixel Choice, fixed on): no depth copy,
	// no check; a copy left from an earlier session state goes.
	pointInput.depthPrevCopy = false;
	pointInput.depthPrevRead = false;
	if (backend.PointDepthPrevBytes() != 0)
		backend.ReleasePointDepthPrev();
	// (50f) This trace's camera becomes the next one's "last trace" only once it is submitted (CommitPointTraceState): 47z kept it here, so
	// after a trace that did not go out the next one reprojected the older trace's PLIdx with the skipped frame's camera.
	std::copy_n(viewProjF, 16, pointNextViewProj);
	pointNextJitter[0] = jitterNow[0];  // (48c)
	pointNextJitter[1] = jitterNow[1];
	pointNextCamera[0] = a_camX;
	pointNextCamera[1] = a_camY;
	pointNextCamera[2] = a_camZ;
	c.params[0] = static_cast<float>(scan + 256u * bodyRules);  // (53t) scan <= 64; the shader takes the low 8 bits
	c.params[1] = static_cast<float>(frameIndex % 1024 + 1024u * TraceRulesWord());  // (53ay) + the 53ay rules word (TracePointLightsCS PLFrame / g_visAy)
	std::memcpy(&c.params[2], &flags, sizeof(float));
	// (53al) K | Hair Shadow Density (the density x 255 << 5) | Own Clothing Cut-outs: Average Coverage (the latter needs the body rules' receiver).
	std::uint32_t paramWord = K;
	if (settings.VisReferenceRules && settings.VisHairDensityOn)
		paramWord |= kPointParamHairDensity | (static_cast<std::uint32_t>(std::lround(std::clamp(settings.VisHairDensity, 0.0f, 1.0f) * 255.0f)) << 5);
	if (settings.VisReferenceRules && settings.VisOtherNoTMin)
		paramWord |= kPointParamOtherTMin0;  // (53ao) Other Actors: No Character TMin
	if (settings.VisReferenceRules && settings.VisClothCoverage && bodyMarkThisFrame)
		paramWord |= kPointParamClothCov;
	paramWord |= static_cast<std::uint32_t>(std::lround(std::clamp(settings.VisClothStrength, 0.0f, 1.0f) * 255.0f)) << kPointParamClothStrengthShift;  // (53ax)
	if (!settings.VisCoverageStochastic)
		paramWord |= kPointParamTransmit;  // (53ax) deterministic transmittance (off: the 53al coin flip)
	if (settings.PointDirectFillFollowLamp)
		paramWord |= kPointParamAimOwnLamp;  // (53ax)
	c.params[3] = static_cast<float>(paramWord);
	c.bias[0] = kRayBiasConstant;
	c.bias[1] = kRayBiasPerUnit;
	c.bias[2] = kCharacterSelfShadowOffset;
	c.bias[3] = settings.PointLightsSize;
	c.extra[0] = kPointMinShare;
	c.extra[1] = kPointMinContribution;
	c.extra[2] = kPointSunShare;
	c.extra[3] = std::clamp(settings.CarrierClearance, 0.0f, 64.0f);  // (46q) Carrier Casts Shadows: fixed (47m); (47n) the shader's < 0 path is gone
	std::copy_n(a_input.constants.spheres, 8, c.spheres);
	std::copy_n(a_input.constants.toSun, 3, c.sun);
	c.sun[3] = a_sunStrength;
	// (46c) The interior's box (z; the rect is its xy): window beams' rays end where they leave it.
	c.bounds[0] = -1e9f;
	c.bounds[1] = 1e9f;
	c.bounds[2] = kBeamRayMargin;
	// (46o) Window beams' angular size: their rays are jittered inside this cone (tan of the half angle; 0 = 46n).
	pointBeamTan = settings.PointLightsWindowBeams && settings.PointLightsBeamSoftness > 0.0f ?
	                   std::tan(std::clamp(settings.PointLightsBeamSoftness, 0.0f, 3.0f) * 0.017453293f) :
	                   0.0f;
	c.bounds[3] = pointBeamTan;
	pointBeamMask = 0;
	for (std::uint32_t s = 0; s < scan && s < 64; ++s)
		if (pointSources[s].info[0] & (RayTracingPointLights::kSourceBeam | RayTracingPointLights::kSourceAim))  // (46x) aimed direct fills: beam-like rays
			pointBeamMask |= 1ull << s;
	if (a_interior) {
		double lo[3], hi[3];
		if (scene.GetInteriorBounds(lo, hi)) {
			c.bounds[0] = static_cast<float>(lo[2] - a_camZ);
			c.bounds[1] = static_cast<float>(hi[2] - a_camZ);
		}
	}
	// (53am) Window Beams: Softness From the Opening: probes, fits and this frame's opening records (marks the sources). With openings the
	// trace's flag; with the slider at 0 only the beams with an opening are soft (the others keep their 46n encoding), so the denoisers'
	// beam mask holds just those.
	UpdateBeamOpenings(a_traceRect, a_camX, a_camY, a_camZ, a_interior, scan);
	if (beamOpeningThisFrame) {
		flags |= kPointFlagBeamOpening;
		std::memcpy(&c.params[2], &flags, sizeof(float));
		if (pointBeamTan <= 0.0f) {
			pointBeamMask = 0;
			for (std::uint32_t s = 0; s < scan && s < 64; ++s)
				if (pointSources[s].info[0] & RayTracingPointLights::kSourceOpening)
					pointBeamMask |= 1ull << s;
		}
	}
	pointInput.sources = pointSources.data();
	pointInput.sourceBytes = static_cast<std::uint32_t>(sizeof(pointSources));
	// (S2.2 C7) The wall-test records stay zero (Merge Far Lights: Not Through Walls deleted; the shader treats them as none).
	pointInput.pairs = pointPairs.data();
	// (R6) Under the header's kFamLightSelection the wall-test area holds the group-only records (Backend.h kPointGroupRecord).
	if (pointR6ThisFrame)
		pointInput.pairs = pointGroup.data();
	pointInput.families = pointFamilies.data();  // (R6 / R7) the family header and records (zeros: no family this frame)
	pointInput.scan = scan;
	// (46d) Outdoors too (leaves, bushes, cut-outs as the per-kind menu traces them), with the switch.
	pointInput.alpha = (a_interior || tier.alphaOutdoors) && backend.PointAlphaAvailable();
	a_input.pointLights = &pointInput;
	// (53v) Own Body: Smooth-Surface Ray Start reads the scene's character normals buffer (made this frame only when asked).
	a_input.characterNormals = CharacterNormalsWanted(0u, flags, bodyRules, paramWord) || (NewRayStart() && (flags & kPointFlagCharacters) != 0u);  // (S1.2, D4) the point pass's part (53v smooth start / debug view, 53ao)
	pointK = K;
	return true;
}

void RayTracing::FinishPointLights()
{
	// (50b) Point Light Shadows > Denoiser: Penumbra v2 / DLSS RR (also while Upscaling's Ray Reconstruction runs). (S3.2 C8) Penumbra v1
	// is deleted (no setting reached it: it was only v2's fallback). The failure ladder instead (DenoiseRoute::PointRun, s32-definitions
	// S32.2): the Penumbra v2 chain failed -> DLSS RR while it runs, else the point RT shadows switch off for the session (the reason on the
	// page, an error in the log); the DLSS RR decode failed -> off. A failure inside this frame's denoiser takes the next rung at once.
	for (int rung = 0; rung < 3; ++rung) {
		const int mode = EffectivePointDenoiser();
		if (mode == DenoiseRoute::kPointWithdraw) {
			const std::string reason = pointV2DecodeFailed ?
			                               "its denoiser (PointDenoiseV2CS, decode for DLSS Ray Reconstruction) could not start this session (see the log)" :
			                               "the Penumbra v2 denoiser could not start this session (see the log) and DLSS Ray Reconstruction is not running";
			logger::error("[RayTracing] Point Light Shadows: {}: the point-light RT shadows are off (Retry on the page tries again)", reason);
			SwitchOffPointLights(reason);
			return;
		}
		const bool chainFailed = pointV2ChainFailed, decodeFailed = pointV2DecodeFailed;
		FinishPointLightsV2(mode);
		if (pointV2ChainFailed == chainFailed && pointV2DecodeFailed == decodeFailed)
			return;  // ran (or left early with the tags withdrawn)
	}
}

bool RayTracing::PointV2ApplyFailure(PointV2Plan::Fallback a_fallback, const PointV2Plan::Pass& a_pass, bool& io_wide)
{
	// (S3.3 C5) A Penumbra v2 / decode pass that did not compile (PointV2Plan::OnShaderFailed): the part it belongs to off this session (its
	// latch and log line, the S3.2 SF1 narrow fallbacks), or false for the chain / decode itself. FinishPointLightsV2 and the prewarm
	// (RunPrewarm, G-f) share it, so a variant that fails latches the same way in loading as on a visible frame.
	switch (a_fallback) {
	case PointV2Plan::Fallback::kMatch:
		pointV2MatchFailed = true;
		logger::warn("[RayTracing] {} [{}] did not compile: Penumbra v2: Precise Surface Match is off this session", a_pass.file, a_pass.defines);
		break;
	case PointV2Plan::Fallback::kClean:
		pointV2CleanFailed = true;
		logger::warn("[RayTracing] {} [{}] did not compile: Moving Characters: Clean Shadow History is off this session", a_pass.file, a_pass.defines);
		break;
	case PointV2Plan::Fallback::kWide:
		if (!pointWideDenoiseFailed) {
			pointWideDenoiseFailed = true;
			logger::warn("[RayTracing] {} [{}] did not compile: 4 lights per pixel are traced from now on", a_pass.file, a_pass.defines);
		}
		io_wide = false;
		break;
	case PointV2Plan::Fallback::kWideTiles:
		pointWideTilesFailed = true;
		logger::warn("[RayTracing] Extra Lights: Skip Where Unused: {} did not compile: off this session", a_pass.file);
		break;
	case PointV2Plan::Fallback::kTileClass:
		pointTileClassFailed = true;
		ReleasePointTileClass();
		logger::warn("[RayTracing] Penumbra v2: Tile Classification: its shaders or buffers failed: off this session");
		break;
	case PointV2Plan::Fallback::kAntiLag:
		pointV2StabVarFailed = true;
		logger::warn("[RayTracing] PointDenoiseV2StabCS (PL_ANTILAG) did not compile: Penumbra v2: Anti-Lag is off this session");
		break;
	case PointV2Plan::Fallback::kRingFix:
		pointV2RingFixFailed = true;
		logger::warn("[RayTracing] PointDenoiseV2FixCS (PL_FIXRING) did not compile: Smaller Sparkle Check is off this session");
		break;
	case PointV2Plan::Fallback::kFixPerf:
		pointV2FixPerfFailed = true;
		logger::warn("[RayTracing] PointDenoiseV2FixCS (PL_FIXPERF) did not compile: History Fix Performance Mode is off this session");
		break;
	case PointV2Plan::Fallback::kTel:
		pointV2TelFailed = true;
		// (R9 review 5) The counters go first on a failing main / Stab pass (they never decide a picture; a kept switch tried first would
		// change the picture when PL_TEL is the cause). The defines are logged: when a kept switch was the cause, the next failure names it.
		logger::warn("[RayTracing] (R9) {} [{}] did not compile: the Penumbra v2 telemetry (PL_TEL) is off this session first (F7 pv2_* stay -1); "
			"if the variant without it fails too, the next switch goes", a_pass.file, a_pass.defines);
		break;
	default:
		return false;  // kFail: the chain (Penumbra v2) or the decode (DLSS RR / Off): the caller takes the ladder's next rung
	}
	return true;
}

void RayTracing::FinishPointLightsV2(int a_mode)
{
	// (50b) PointDenoiseV2CS: DLSS RR (Lighting reads the decoded rays; the filtered copy for the lit effects) or Off (3x3 only, no history).
	// (S3.2 C5) Penumbra v2 is one chain (PointV2Plan.h: the 53aa Fast Path with the user's switches, s32-definitions S32.2): the plan says
	// the passes, their shaders and bindings; this function gets the shaders and textures, fills the constants and runs the plan. A kept
	// switch's variant failing: that switch off this session (as before). The chain itself failing (or the DLSS RR decode): its latch for the
	// session, and FinishPointLights takes the next rung of the ladder (S3.2 C8: DLSS RR while it runs, else the point RT shadows off).
	// (R9 step 2) kV2Off / kV2RR / kV2LenHistory: RayTracingDenoiseCB::kFlagV2* (the fill moved to DenoiseCB.h).
	// (R9 step 2) CombineCB's flag bits and constants, as DenoiseCB.h's pure fill uses them.
	static_assert(RayTracingDenoiseCB::kCombineDebug == kFlagDebug && RayTracingDenoiseCB::kCombineSSS == kFlagCombineSSS && RayTracingDenoiseCB::kCombineHistoryValid == kFlagHistoryValid &&
				  RayTracingDenoiseCB::kCombineTraceSkipped == kFlagTraceSkipped && RayTracingDenoiseCB::kCombinePenumbra == kFlagPenumbra && RayTracingDenoiseCB::kCombineBlockerDist == kFlagCombineBlockerDist &&
				  RayTracingDenoiseCB::kCombineSpatial == kFlagSpatial && RayTracingDenoiseCB::kCombineDenoiseHalf == kFlagDenoiseHalf && RayTracingDenoiseCB::kCombineSigma == kFlagSigma &&
				  RayTracingDenoiseCB::kCombineFalloffDenoise == kFlagFalloffDenoise && RayTracingDenoiseCB::kCombineMotionHistory == kCombineFlagMotionHistory &&
				  RayTracingDenoiseCB::kCombineNoHistorySmooth == kCombineFlagNoHistorySmooth && RayTracingDenoiseCB::kCombineSmoothTileRadius == kCombineFlagSmoothTileRadius &&
				  RayTracingDenoiseCB::kHandOffBand == kHandOffBand && RayTracingDenoiseCB::kBlockerRange == kBlockerRange);
	static_assert(RayTracingDenoiseCB::kFlagV2Off == 131072u && RayTracingDenoiseCB::kFlagV2RR == 262144u && RayTracingDenoiseCB::kFlagV2LenHistory == 524288u);
	static_assert(RayTracingDenoiseCB::kFlagHistory == kPointDenoiseHistory && RayTracingDenoiseCB::kFlagDebug == kPointDenoiseDebug && RayTracingDenoiseCB::kFlagMotion == kPointDenoiseMotion &&
				  RayTracingDenoiseCB::kFlagWide == kPointDenoiseWide && RayTracingDenoiseCB::kFlagWideHistory == kPointDenoiseWideHistory && RayTracingDenoiseCB::kFlagClean == kPointDenoiseClean &&
				  RayTracingDenoiseCB::kFlagCleanDetect == kPointDenoiseCleanDetect && RayTracingDenoiseCB::kFlagFractional == kPointDenoiseFractional);
	bool wide = pointWideThisFrame && backend.PointWideSRV() && pointWide[0].texture && pointWide[1].texture;
	// (50e) Moving Characters: Clean Shadow History: the PL_CLEAN twin, with last frame's motion vectors (t6); also for the Moving Pixels view.
	ID3D11ShaderResourceView* const motionSRV = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMOTION_VECTOR].SRV;
	const bool plDebug = PointDenoiserDebugView() && debugColorUAV;
	const bool rr = a_mode == kPointRR;
	const bool history = pointHistoryValid && prevCameraValid;
	// (stage C, C4) History registry: the point slots and the wide tiles; motion = last frame's MVs (t6) when bound, plus the slot light motion.
	Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kPointSlots, !history);
	if (wide)
		Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kPointWide, !(history && pointWideHistoryValid));
	Util::HistoryRegistry::NoteMotion(Util::HistoryRegistry::Row::kPointSlots, motionSRV ? DenoiseRegistry::MotionSource::kCameraLastMVLightMotion : DenoiseRegistry::MotionSource::kCamera);
	auto planInput = [&]() { return PointV2PlanInput(a_mode, wide, motionSRV != nullptr, plDebug); };
	// The plan, its shaders and textures. Each narrow failure turns its part off this session and plans again (at most once per part).
	// (S3.2 N5) The plan and its shaders come from pointV2Plans (built once per input, PointV2Plan::Key): no per-frame allocation.
	PointV2PlanEntry* entry = nullptr;
	const char* failure = nullptr;
	bool ready = false;  // the plan's shaders and textures are there
	for (int attempt = 0; attempt < 16 && !failure; ++attempt) {
		const PointV2Plan::In in = planInput();
		const std::uint64_t key = PointV2Plan::Key(in);
		auto it = pointV2Plans.find(key);
		if (it == pointV2Plans.end()) {
			if (pointV2Plans.size() >= kPointV2PlanCap)
				pointV2Plans.clear();  // (not reached in play: the prewarm plans at most 2 x 256 inputs, S3.3 G-g)
			it = pointV2Plans.emplace(key, PointV2PlanEntry{ PointV2Plan::Build(in) }).first;
		}
		entry = &it->second;
		const PointV2Plan::Plan& plan = entry->plan;
		if (plan.passes.size() > entry->shaders.size()) {
			failure = "too many passes";
			break;
		}
		if (plan.wideTiles && !EnsurePointWideTiles(pending.width, pending.height))
			continue;  // (53s) pointWideTilesFailed: without the tile mask from now on
		if (plan.tileClass && !EnsurePointTileClass(pending.width, pending.height)) {
			pointTileClassFailed = true;
			ReleasePointTileClass();
			logger::warn("[RayTracing] Penumbra v2: Tile Classification: its shaders or buffers failed: off this session");
			continue;
		}
		bool replan = false;
		for (std::size_t i = 0; i < plan.passes.size() && !entry->shadersReady && !replan && !failure; ++i) {
			const auto& pass = plan.passes[i];
			if ((entry->shaders[i] = PointV2PassShader(pass)))
				continue;
			// A shader that did not compile: the part it belongs to off this session (PointV2Plan::OnShaderFailed, S3.2 SF1: the narrow
			// fallbacks of spec-s32 section 2.3, in the chain as in DLSS RR / Off), or the chain / decode itself (the ladder's next rung).
			if (!PointV2ApplyFailure(PointV2Plan::OnShaderFailed(plan, pass.shader, wide), pass, wide))  // (S3.3 C5) shared with the prewarm's ladder
				failure = plan.chain ? "a Penumbra v2 shader did not compile" : "PointDenoiseV2CS did not compile";
			replan = true;
		}
		if (replan || failure)
			continue;
		entry->shadersReady = true;
		if (!EnsurePointV2(pending.width, pending.height, rr, wide))
			failure = "its textures could not be created";
		else if (plan.chain && !(EnsurePointV2Scratch(pending.width, pending.height) && EnsurePointV2Fast(pending.width, pending.height)))
			failure = "its scratch textures could not be created";
		else
			ready = true;
		break;
	}
	if (!wide && pointWideThisFrame) {
		pointWideThisFrame = false;
		pointWideHistoryValid = false;
	}
	if (failure || !ready) {
		(a_mode == kPointV2 ? pointV2ChainFailed : pointV2DecodeFailed) = true;  // (S3.2 C8) FinishPointLights takes the next rung (PointRun)
		ReleasePointV2();
		ReleasePointV2Fast();
		logger::error("[RayTracing] Point Light Shadows denoiser {}: {}", rr ? "DLSS RR" : (a_mode == kPointOff ? "Off" : "Penumbra v2"),
			failure ? failure : "its fallbacks ran out");
		return;
	}
	const PointV2Plan::Plan& plan = entry->plan;
	const auto& passShaders = entry->shaders;
	if (!pointVis[0].texture || !backend.PointVisibilitySRV() || !backend.PointSourcesSRV()) {
		// (50f) Counted, the tags withdrawn (nothing bound for them).
		pointDrop = kPLDropFinishPoints;
		++finishPointEarlyOuts;
		pointSelector.Publish(false);
		return;
	}
	if (!plan.chain && pointTapPacked.texture)
		ReleasePointV2Fast();  // not used in this mode: the memory back
	if (!plan.tileClass && pointTileClassBuffer[0])
		ReleasePointTileClass();  // (53ah) switched off / not used: the memory back
	const bool clean = plan.clean, cleanUsed = plan.cleanUsed, match = plan.match;
	auto* context = globals::d3d::context;
	auto* timers = Util::GpuPassTimers::GetSingleton();
	const std::uint32_t write = pointWrite, read = pointWrite ^ 1u;
	// (R9 step 2, spec-r9 2.2 item 4) b1 from the pure fill (RayTracing/DenoiseCB.h, shared with the dnreplay harness): a pure move.
	const std::uint32_t cbFrame = globals::state->frameCount;
	const MotionFrame& cbRecord = motionFrames[(cbFrame - 1u) & 1u];
	RayTracingDenoiseCB::PointInputs cbIn;
	cbIn.emitterSize = settings.PointLightsSize;
	cbIn.historyWeight = kPointHistoryWeight;  // (not read by PointDenoiseV2CS)
	cbIn.maxFilterRadius = kPointMaxFilterRadius;  // a converged slot's largest radius (young slots up to the shader's kYoungMaxRadius)
	cbIn.history = history;
	cbIn.debug = plDebug;
	cbIn.motion = motionSRV != nullptr;
	cbIn.clean = clean;  // (50e) only read by the PL_CLEAN twin; (50f) the moving test only with last frame's motion-vector matrices
	cbIn.cleanUsed = cleanUsed;
	cbIn.cleanRecord = cbRecord.frame != 0 && cbRecord.frame + 1u == cbFrame ? &cbRecord : nullptr;
	std::copy_n(pending.camera, 3, cbIn.camera);
	cbIn.cleanHistIsPrev = pointHistoryValid && prevCameraValid && pointHistFrame + 1u == cbFrame;
	cbIn.match = match;  // (50g) the history frame's rays (prevViewProj's frame = the last denoised one whenever the history is used)
	cbIn.matchHistInv = prevInvViewProj;
	cbIn.fractional = pointFractionalThisFrame;
	cbIn.wide = wide;
	cbIn.wideHistory = plan.wideHistory;
	cbIn.off = a_mode == kPointOff;
	cbIn.rr = rr;
	cbIn.lenHistory = plan.lenHistory;
	cbIn.switchFlags = plan.switchFlags;  // (53ax) Follow Opening Softness; (53s) Extra Lights: Skip Where Unused (fixed on, S3.2)
	cbIn.naMarks = ActorMarks();  // (U1-3) the no-answer donor search's same-surface test reads DepthMask's marks only then
	cbIn.k = pointK;
	cbIn.beamMask = pointBeamMask;
	cbIn.beamTan = pointBeamMask ? PointBeamDenoiseTan() : 0.0f;  // (53am) kTanMax with openings
	cbIn.emitterMask = pointEmitterMask;
	cbIn.emitterRadius = pointEmitterRadius;
	cbIn.frameIndex = frameIndex;  // the taps' rotation per frame
	cbIn.slotMotion = pointSelector.SlotMotion().data();  // (46d) + (50f) the motion of a selection whose trace did not go out
	cbIn.motionCarry = pointMotionCarryOn ? pointMotionCarry.data() : nullptr;
	cbIn.fillEmitter = pointSelector.FillEmitterBytes().data();
	static_assert(RayTracingPointLights::kMaxSources == RayTracingDenoiseCB::kSlots);
	const PointDenoiseCB cb = RayTracingDenoiseCB::FillPoint(cbIn);
	std::uint32_t flags;  // b1 flag word (the capture records it)
	std::memcpy(&flags, &cb.Params[2], sizeof(flags));
	pointDenoiseCB->Update(cb);

	// The plan's symbols -> this frame's views. (50f) u8: the PL_CLEAN twin's per-frame counts (cleared before the main pass, copied for the
	// read-back after it).
	ID3D11UnorderedAccessView* counterUAV = nullptr;
	ID3D11UnorderedAccessView* pv2TelUAVThisPass = nullptr;  // (R9)
	auto srvOf = [&](PointV2Plan::Res a_res) -> ID3D11ShaderResourceView* {
		using R = PointV2Plan::Res;
		switch (a_res) {
		case R::kPLVis: return backend.PointVisibilitySRV();
		case R::kPLSources: return backend.PointSourcesSRV();
		case R::kDepthMask: return backend.DepthMaskSRV();
		case R::kMotion: return motionSRV;
		case R::kPLWide: return backend.PointWideSRV();
		case R::kVisRead: return pointVis[read].srv.get();
		case R::kIdxRead: return pointIdx[read].srv.get();
		case R::kDistRead: return pointDist[read].srv.get();
		case R::kWideRead: return pointWide[read].srv.get();
		case R::kLenRead: return pointLen[read].srv.get();
		case R::kVisWrite: return pointVis[write].srv.get();
		case R::kWideWrite: return pointWide[write].srv.get();
		case R::kLenWrite: return pointLen[write].srv.get();
		case R::kWideTileRaw: return pointWideTileRaw.srv.get();
		case R::kWideTileNear: return pointWideTileNear.srv.get();
		case R::kTapPacked: return pointTapPacked.srv.get();
		case R::kUnormRamp: return pointUnormRampSRV.get();
		case R::kTileClass0: return pointTileClassSRV[0].get();
		case R::kTileClass1: return pointTileClassSRV[1].get();
		case R::kSpatial: return pointV2Spatial.srv.get();
		case R::kSpatialWide: return pointV2SpatialWide.srv.get();
		case R::kHist: return pointV2Hist.srv.get();
		case R::kRadius: return pointV2Radius.srv.get();
		default: return nullptr;
		}
	};
	auto uavOf = [&](PointV2Plan::Res a_res) -> ID3D11UnorderedAccessView* {
		using R = PointV2Plan::Res;
		switch (a_res) {
		case R::kVisWrite: return pointVis[write].uav.get();
		case R::kIdxWrite: return pointIdx[write].uav.get();
		case R::kDistWrite: return pointDist[write].uav.get();
		case R::kDebugColor: return debugColorUAV.get();
		case R::kWideWrite: return pointWide[write].uav.get();
		case R::kLenWrite: return pointLen[write].uav.get();
		case R::kRaw: return pointRaw.uav.get();
		case R::kRawWide: return pointRawWide.uav.get();
		case R::kCleanCounter: return counterUAV;
		case R::kPv2Tel: return pv2TelUAVThisPass;
		case R::kNaCounter: return NaCounterUAV();  // (U1-3) the no-answer fills / fall-backs (nullptr: uncounted)
		case R::kWideTileRaw: return pointWideTileRaw.uav.get();
		case R::kWideTileNear: return pointWideTileNear.uav.get();
		case R::kTapPacked: return pointTapPacked.uav.get();
		case R::kTileClass0: return pointTileClassUAV[0].get();
		case R::kTileClass1: return pointTileClassUAV[1].get();
		case R::kSpatial: return pointV2Spatial.uav.get();
		case R::kSpatialWide: return pointV2SpatialWide.uav.get();
		case R::kHist: return pointV2Hist.uav.get();
		case R::kRadius: return pointV2Radius.uav.get();
		default: return nullptr;
		}
	};
	auto bucketOf = [](PointV2Plan::Bucket a_bucket) {
		return a_bucket == PointV2Plan::Bucket::kStab ? Util::GpuBucket::RayTracingPointStab :
		       (a_bucket == PointV2Plan::Bucket::kFix ? Util::GpuBucket::RayTracingPointFix : Util::GpuBucket::RayTracingPointDenoise);
	};
	// (53aa) Timestamps per pass: RayTracingPointDenoise = the tiles, the pack and the main pass; the Stab and the Fix pass their own buckets
	// (F7 rt_pl_dn_*; rt_pl_denoise_gpu_ms stays their sum).
	ID3D11Buffer* cbs[2] = { combineCB->CB(), pointDenoiseCB->CB() };
	ID3D11Buffer* nullCbs[2]{};
	const std::uint32_t tw = (pending.width + 7) / 8, th = (pending.height + 7) / 8;
	PointV2Plan::Bucket bucket = PointV2Plan::Bucket::kDenoise;
	timers->Begin(bucketOf(bucket));
	for (std::size_t i = 0; i < plan.passes.size(); ++i) {
		const auto& pass = plan.passes[i];
		if (pass.bucket != bucket) {
			timers->End(bucketOf(bucket));
			bucket = pass.bucket;
			timers->Begin(bucketOf(bucket));
		}
		std::array<ID3D11ShaderResourceView*, 15> srvs{};
		std::array<ID3D11UnorderedAccessView*, 12> uavs{};
		const bool mainPass = pass.shader == PointV2Plan::Shader::kMain;
		if (mainPass)
			counterUAV = clean ? PointCleanCounterBegin() : nullptr;
		const bool telPass = pass.shader == PointV2Plan::Shader::kStab && plan.tel;
		if (telPass)
			pv2TelUAVThisPass = Pv2TelBegin();
		for (std::uint32_t s = 0; s < pass.srvCount; ++s)
			srvs[s] = srvOf(pass.srv[s]);
		for (std::uint32_t u = 0; u < pass.uavCount; ++u)
			uavs[u] = uavOf(pass.uav[u]);
		if (mainPass && pointCapture.Wants()) [[unlikely]] {
			// (50h) Capture Shadow Pipeline Frames: the main pass's inputs t0 - t10 and the chain's final outputs (recorded after the last pass).
			// (S3.2) A capture no longer forces the 53w chain. (S3.2 SF3) shader_file / shader_defines name the main pass as it ran (the file and
			// defines of this tree), the whole chain is in the meta (chain_passes, chain_format 2): a replay tool must run the chain, not the file
			// alone (plreplay refuses such frames; plsoft verify replays them).
			std::array<ID3D11UnorderedAccessView*, 9> outputs{};
			const std::uint32_t outputCount = counterUAV ? 9u : 8u;
			for (std::uint32_t u = 0; u < outputCount; ++u)
				outputs[u] = uavOf(pass.uav[u]);
			CapturePointDispatch(cb, pass.file, pass.defines, srvs.data(), 11, outputs.data(), outputCount, a_mode, flags, &plan);
		}
		if (pass.setCB)
			context->CSSetConstantBuffers(0, 2, cbs);
		context->CSSetShaderResources(0, pass.srvCount, srvs.data());
		context->CSSetUnorderedAccessViews(0, pass.uavCount, uavs.data(), nullptr);
		context->CSSetShader(passShaders[i], nullptr, 0);
		switch (pass.dims) {
		case PointV2Plan::Dims::kTiles:
			context->Dispatch(tw, th, 1);
			break;
		case PointV2Plan::Dims::kTilesDiv8:
			context->Dispatch((tw + 7) / 8, (th + 7) / 8, 1);
			break;
		case PointV2Plan::Dims::kTilesDiv4X:
			context->Dispatch((tw + 3) / 4, th, 1);
			break;
		default:
			context->Dispatch((pending.width + 7) / 8, (pending.height + 7) / 8, 1);
			break;
		}
		std::array<ID3D11ShaderResourceView*, 15> nullSrvs{};
		std::array<ID3D11UnorderedAccessView*, 12> nullUavs{};
		context->CSSetShaderResources(0, pass.srvCount, nullSrvs.data());
		context->CSSetUnorderedAccessViews(0, pass.uavCount, nullUavs.data(), nullptr);
		if (mainPass && counterUAV)
			PointCleanCounterEnd();
		if (telPass && pv2TelUAVThisPass)
			Pv2TelEnd();
	}
	timers->End(bucketOf(bucket));
	pointV2StabUsed = plan.chain;
	pointV2FillUsed = plan.chain;
	pointV2FastUsed = plan.chain;
	pointV2TileClassUsed = plan.tileClass;
	pointV2EntryUsed = plan.entry;
	pointV2AntiLagUsed = plan.antiLag;  // (53an)
	pointV2FixPerfUsed = plan.fixPerf;
	pointV2RingFixUsed = plan.ringFix;  // (53aw)
	{
		const bool telRan = plan.tel && pv2TelUAV;  // (R9)
		if (telRan && !pv2TelRan) {
			// (R9 review 6) Counting starts (again): no read-back of an earlier stretch is shown as this one's.
			pv2TelFrame = 0;
			for (auto& stagedFrame : pv2TelStagingFrame)
				if (stagedFrame != std::max(globals::state->frameCount, 1u))  // this frame's copy (Pv2TelEnd) stays
					stagedFrame = 0;
		}
		pv2TelRan = telRan;
	}
	context->CSSetConstantBuffers(0, 2, nullCbs);
	context->CSSetShader(nullptr, nullptr, 0);
	if (pointCapture.Wants()) [[unlikely]]
		pointCapture.AfterDispatch();  // (50h) the outputs
	ScheduleDone(Schedule::Step::kPointDenoise);  // (S3.3 C2)
	timers->Begin(Util::GpuBucket::RayTracingPointRemainder);  // (53aa)
	DenoisePointRemainder(write, read, history, a_mode);  // (50n) t44
	timers->End(Util::GpuBucket::RayTracingPointRemainder);
	ScheduleDone(Schedule::Step::kRemainder);  // (S3.3 C2)

	// For the pixel shaders of this frame: the denoised slots, or (DLSS RR) the decoded rays (the effect draws swap in the filtered copy).
	ID3D11ShaderResourceView* slotView = rr ? pointRaw.srv.get() : pointVis[write].srv.get();
	ID3D11ShaderResourceView* wideView = wide ? (rr ? pointRawWide.srv.get() : pointWide[write].srv.get()) : nullptr;
	// (R6, spec-r6-r8 0.4) New Rules: Light Selection: PointResolveCS blends each slot with the remainder ratio by its band weight (V = w V_slot +
	// (1 - w) R) into textures of its own; Lighting, PointMaskCS and the effect draws read those, the denoiser's history stays the slot's own value.
	pointResolvedBound = false;
	pointResolvedFxReady = false;
	pointResolveFailedThisFrame = false;
	if (pointR6ThisFrame) {
		if (ResolvePointBand(slotView, wideView, pointRemBound ? pointRem[write].srv.get() : nullptr)) {
			slotView = pointResolved.srv.get();
			if (wideView)
				wideView = pointResolvedWide.srv.get();
			pointResolvedBound = true;
			// (R6, DLSS RR) The effect draws read the filtered copy (BindEffectPointVisibility): resolved the same way, else they keep the resolved
			// decoded rays (no swap), never an unresolved copy.
			if (rr)
				pointResolvedFxReady = ResolvePointBand(pointVis[write].srv.get(), wide ? pointWide[write].srv.get() : nullptr, pointRem[write].srv.get(), true);
		} else {
			// (R6) The trace went out with band weights, the resolve did not run: the slots as traced (band weight forced to 1; untraced band-0
			// slots carry no source, so their lights read the ratio, or no sample without it). Counted, on the status line.
			pointResolveFailedThisFrame = true;
			++pointResolveFailures;
			if (pointResolveFailures <= 8)
				logger::warn("[RayTracing] New Rules: Light Selection: the band resolve did not run this frame ({}): slots shown as traced", pointResolveFailWhy ? pointResolveFailWhy : "unknown");
		}
	}
	const bool water = waterTraced && backend.PointWaterReady();
	ID3D11ShaderResourceView* views[4] = { slotView, pointIdx[write].srv.get(), water ? backend.PointWaterVisSRV() : nullptr,
		water ? backend.PointWaterDistSRV() : nullptr };
	context->PSSetShaderResources(40, 4, views);
	++vcInputGeneration;  // (S4) t41 rebound: the contract's records are translated again
	context->PSSetShaderResources(46, 1, &wideView);
	pointRRBound = rr;
	pointEffectSwapped = false;
	pointLenValid = true;
	pointHistoryUsed = history || a_mode == kPointOff;  // (50f) (Off never has one: not counted as a frame without history)
	pointHistFrame = globals::state->frameCount;
	pointMotionCarryOn = false;
	pointModeThisFrame = a_mode;
	pointWideHistoryValid = wide;
	pointBound = true;
	pointWrite ^= 1u;
	pointHistoryValid = true;
	pointDenoised = true;
}

// ---------------------------------------------------------------------------------------------
// (50h) Capture Shadow Pipeline Frames (Point Lights > Diagnostics): the point-light shadow pipeline's real data for offline replay
// ---------------------------------------------------------------------------------------------

void RayTracing::UpdateCombineCB(const CombineCB& a_cb)
{
	combineCB->Update(a_cb);
	std::memcpy(lastCombineCB.data(), &a_cb, sizeof(CombineCB));
}

namespace
{
	json Matrix16(const float* a_m)
	{
		json rows = json::array();
		for (int r = 0; r < 4; ++r)
			rows.push_back({ a_m[r * 4 + 0], a_m[r * 4 + 1], a_m[r * 4 + 2], a_m[r * 4 + 3] });
		return rows;
	}
}

void RayTracing::CapturePointDispatch(const PointDenoiseCB& a_cb, const std::string& a_shaderFile, const std::string& a_defines, ID3D11ShaderResourceView* const* a_srvs,
	std::uint32_t a_srvCount, ID3D11UnorderedAccessView* const* a_uavs, std::uint32_t a_uavCount, int a_mode, std::uint32_t a_flags, const PointV2Plan::Plan* a_plan)
{
	static constexpr const char* kModeNames[kPointModeCount] = { "Off", "Penumbra", "Penumbra v2", "DLSS RR" };
	RayTracingPointCapture::Dispatch d;
	d.shaderFile = a_shaderFile.c_str();  // (copied into the record before this returns)
	d.defines = a_defines;
	d.width = pending.width;
	d.height = pending.height;
	d.cb0 = lastCombineCB.data();
	d.cb0Bytes = sizeof(CombineCB);
	d.cb1 = &a_cb;
	d.cb1Bytes = sizeof(PointDenoiseCB);
	d.srvs = a_srvs;
	d.srvCount = a_srvCount;
	d.uavs = a_uavs;
	d.uavCount = a_uavCount;
	json& m = d.meta;
	m["denoiser"] = kModeNames[std::clamp(a_mode, 0, kPointModeCount - 1)];
	m["denoiser_mode"] = a_mode;
	m["denoise_flags"] = a_flags;
	m["denoise_flags_hex"] = std::format("0x{:08X}", a_flags);
	m["history_valid"] = (a_flags & kPointDenoiseHistory) != 0u;
	m["K"] = pointK;
	m["wide_this_frame"] = pointWideThisFrame;
	m["fractional"] = pointFractionalThisFrame;
	m["frame_index"] = frameIndex;
	m["frame_count"] = globals::state->frameCount;
	m["frame_time_ms_engine"] = RE::GetSecondsSinceLastFrame() * 1000.0f;
	m["internal_resolution"] = { pending.width, pending.height };
	m["output_resolution"] = { globals::state->screenSize.x, globals::state->screenSize.y };
	m["interior"] = pending.interior;
	m["debug_view"] = static_cast<int>(debugView);
	m["settings"] = { { "PointV2CleanHistory", settings.PointV2CleanHistory }, { "PointV2PreciseMatch", settings.PointV2PreciseMatch },
		{ "PointV2FilteredClamp", settings.PointV2FilteredClamp }, { "PointV2ShortHistoryFill", settings.PointV2ShortHistoryFill }, { "PointBeamNoSoftCut", settings.PointBeamNoSoftCut },
		{ "PointBlueNoise", settings.PointBlueNoise }, { "PointRRWhiteNoise", settings.PointRRWhiteNoise }, { "PointLightsSize", settings.PointLightsSize },
		{ "PointDenoiser", settings.PointDenoiser },  // (50p) the 50l switches removed
		{ "PointSteadySelection", settings.PointSteadySelection }, { "PointMemorylessChoice", settings.PointMemorylessChoice },
		{ "PointRemainderRay", "(50r) fixed" }, { "point_rem_this_frame", pointRemThisFrame },  // (50n)
		{ "PointRemainderMergeDistance", settings.PointRemainderMergeDistance } };  // (50o)
	// (S3.2 C9) The Penumbra v2 chain that produced the recorded outputs (a capture no longer forces the 53w chain): its passes (file +
	// defines, in order) and the kept switches. (S3.2 SF3) shader_file / shader_defines are the main pass of this chain as it ran.
	if (a_plan) {
		m["chain"] = PointV2Plan::Describe(*a_plan);
		json passes = json::array();
		for (const auto& pass : a_plan->passes)
			passes.push_back({ { "file", pass.file }, { "defines", pass.defines } });
		m["chain_passes"] = std::move(passes);
		m["chain_switches"] = { { "PointV2TileClass", a_plan->tileClass }, { "PointV2Entry", a_plan->entry }, { "PointV2AntiLag", a_plan->antiLag },
			{ "PointV2FixPerf", a_plan->fixPerf }, { "PointV2RingFix", a_plan->ringFix }, { "PointV2FollowOpening", settings.PointV2FollowOpening },
			{ "wide_tiles", a_plan->wideTiles }, { "rem_lds", a_plan->remLds } };
		m["chain_format"] = 2;  // (S3.2) absent = b90edf9c6 and before (the 53w chain: PointDenoiseV2CS [PL_STAB,PL_FILL] + Stab + Fix)
	}
	{
		const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection (reconstruction and its pairs)
		json cam;
		cam["position_world"] = { pending.camera[0], pending.camera[1], pending.camera[2] };
		float view[16];
		std::memcpy(view, &fb.GetCameraView(0), sizeof(view));
		cam["view"] = Matrix16(view);  // world (camera-relative) -> view, row-major as the shaders read it
		cam["view_proj"] = Matrix16(pending.viewProj);
		cam["view_proj_unjittered"] = Matrix16(pending.viewProjUnjittered);
		cam["inv_view_proj"] = Matrix16(pending.invViewProj);
		cam["prev_view_proj"] = Matrix16(prevViewProj);
		cam["prev_inv_view_proj"] = Matrix16(prevInvViewProj);
		cam["prev_position_world"] = { prevCamera[0], prevCamera[1], prevCamera[2] };
		m["camera"] = std::move(cam);
	}
	{
		// Per source slot: what the trace and the denoiser know of it (positions relative to this frame's trace camera).
		json slots = json::array();
		for (std::uint32_t s = 0; s < RayTracingPointLights::kMaxSources; ++s) {
			const auto& src = pointSources[s];
			const std::uint32_t motion = (a_cb.Motion[s / 4] >> ((s % 4) * 8)) & 0xFFu;
			const std::uint32_t fill = (a_cb.FillEmitter[s / 4] >> ((s % 4) * 8)) & 0xFFu;
			if (src.posRadius[3] <= 0.0f && src.info[0] == 0u && motion == 0u)
				continue;
			json e;
			e["slot"] = s;
			e["id"] = s + 1;  // the source id in PLIdx (slot + 1)
			e["pos_radius"] = { src.posRadius[0], src.posRadius[1], src.posRadius[2], src.posRadius[3] };
			e["atten"] = { src.atten[0], src.atten[1], src.atten[2], src.atten[3] };
			e["spot"] = { src.spot[0], src.spot[1], src.spot[2], src.spot[3] };
			e["info"] = { src.info[0], src.info[1], src.info[2], src.info[3] };
			e["beam"] = ((pointBeamMask >> s) & 1ull) != 0;
			e["own_emitter"] = ((pointEmitterMask >> s) & 1ull) != 0;
			e["fill_emitter_byte"] = fill;
			e["motion_byte"] = motion;
			slots.push_back(std::move(e));
		}
		m["slots"] = std::move(slots);
		m["beam_tan"] = pointBeamTan;
		m["beam_denoise_tan"] = PointBeamDenoiseTan();  // (53am)
		m["beam_opening"] = beamOpeningThisFrame;
		m["emitter_radius"] = pointEmitterRadius;
	}
	pointCapture.BeforeDispatch(globals::state->frameCount, d);
	// (50i) The trace's near-skip record (TracePointLightsCS PL_NEARSKIP): per pixel, the slots whose ray was lit only because the character
	// ray ignored a character hit nearer than its TMin. Read after the D3D12 work completed (a CPU wait: captures stutter anyway).
	if (backend.PointNearSkipRecorded()) {
		backend.WaitSubmitted(2000);
		std::vector<std::uint8_t> words;
		if (backend.ReadPointNearSkip(pending.width, pending.height, words))
			pointCapture.AttachData(globals::state->frameCount, "NearSkip", "x1", DXGI_FORMAT_R32_UINT, pending.width, pending.height, std::move(words));
	}
}

json RayTracing::PointCaptureFrameState() const
{
	json j;
	j["point_denoised"] = pointDenoised;
	j["point_this_frame"] = pointThisFrame;
	j["point_bound"] = pointBound;
	j["point_rr_bound"] = pointRRBound;
	j["point_mode_this_frame"] = pointModeThisFrame;
	j["point_wide_this_frame"] = pointWideThisFrame;
	j["point_history_valid"] = pointHistoryValid;
	j["point_history_used"] = pointHistoryUsed;
	j["drop_reason"] = PointDropName(pointDrop);  // (50l) codes 8 - 11 too
	j["drop_code"] = pointDrop;
	j["tags_published"] = pointSelector.Published();
	j["interior"] = interiorThisFrame;
	j["status"] = static_cast<int>(status);
	// What Lighting finds at t40 / t41 / t46 right now (the end of Ray Tracing's frame work, before the scene's Lighting draws).
	auto name = [&](ID3D11ShaderResourceView* a_view) -> std::string {
		if (!a_view)
			return "null";
		for (int i = 0; i < 2; ++i) {
			if (a_view == pointVis[i].srv.get())
				return std::format("pointVis[{}] (denoised)", i);
			if (a_view == pointIdx[i].srv.get())
				return std::format("pointIdx[{}]", i);
			if (a_view == pointWide[i].srv.get())
				return std::format("pointWide[{}] (denoised)", i);
		}
		if (a_view == pointRaw.srv.get())
			return "pointRaw (DLSS RR raw rays)";
		if (a_view == pointRawWide.srv.get())
			return "pointRawWide (DLSS RR raw rays)";
		return "other";
	};
	ID3D11ShaderResourceView* views[2]{};
	ID3D11ShaderResourceView* wideView = nullptr;
	globals::d3d::context->PSGetShaderResources(40, 2, views);
	globals::d3d::context->PSGetShaderResources(46, 1, &wideView);
	j["ps_t40"] = name(views[0]);
	j["ps_t41"] = name(views[1]);
	j["ps_t46"] = name(wideView);
	for (auto* v : views)
		if (v)
			v->Release();
	if (wideView)
		wideView->Release();
	return j;
}

std::uint64_t RayTracing::PointCaptureBytesPerFrame() const
{
	// Per pixel of the render size: PLVis, PLIdx, DepthMask, motion vectors, HistVis, HistIdx, HistLen (4 bytes each), HistDist (2); OutVis,
	// OutIdx, OutLen (4), OutDist (2); slots 4 - 5: PLWide, HistWide, OutWide (4 each); DLSS RR: OutRaw (+ OutRawWide). Plus the final PNG
	// (~1.5 bytes per output pixel) and the small files.
	std::uint64_t w = pending.width, h = pending.height;
	if ((w == 0 || h == 0) && pointVis[0].texture) {
		D3D11_TEXTURE2D_DESC desc{};
		pointVis[0].texture->GetDesc(&desc);
		w = desc.Width;
		h = desc.Height;
	}
	if (w == 0 || h == 0) {
		w = static_cast<std::uint64_t>(globals::state->screenSize.x);
		h = static_cast<std::uint64_t>(globals::state->screenSize.y);
	}
	std::uint64_t perPixel = 4 * 7 + 2 + 4 * 3 + 2;
	if (pointWideThisFrame || pointWide[0].texture)
		perPixel += 12;
	if (EffectivePointDenoiser() == kPointRR)
		perPixel += pointWide[0].texture ? 8 : 4;
	if (!pointRemFailed)  // (50r) Remainder Ray fixed on
		perPixel += 12;  // (50n) PLRem, HistRem, OutRem
	const std::uint64_t output = static_cast<std::uint64_t>(globals::state->screenSize.x) * static_cast<std::uint64_t>(globals::state->screenSize.y);
	return w * h * perPixel + output * 3 / 2 + 64 * 1024;
}

// ---------------------------------------------------------------------------------------------
// (50i) Capture Sun Shadow (SIGMA) Frames (Sun Shadows > Diagnostics): NRD SIGMA's real inputs and output for offline inspection
// ---------------------------------------------------------------------------------------------

void RayTracing::CaptureSigmaDispatch(const nrd::CommonSettings& a_common, const nrd::SigmaSettings& a_sigma)
{
	// Before SIGMA's dispatches: what SigmaPrepCS read (the sun trace's Visibility, DepthMask) and wrote (SIGMA's four inputs), and SIGMA's
	// history (its output texture before it is overwritten); after them (AfterDispatch): OUT_SHADOW_TRANSLUCENCY. The NRD settings exactly as
	// passed, the RayTracingCB bytes (b0 of SigmaPrepCS), the presented frame (the shared final-image tap).
	static constexpr const char* kSrvNames[7] = { "Visibility", "DepthMask", "IN_VIEWZ", "IN_NORMAL_ROUGHNESS", "IN_MV", "IN_PENUMBRA",
		"OUT_SHADOW_TRANSLUCENCY_prev" };
	static constexpr const char* kUavNames[1] = { "OUT_SHADOW_TRANSLUCENCY" };
	ID3D11ShaderResourceView* srvs[7] = { backend.VisibilitySRV(), backend.DepthMaskSRV(), sigmaViewZ.srv.get(), sigmaNormal.srv.get(), sigmaMotion.srv.get(),
		sigmaPenumbra.srv.get(), sigmaHistoryValid ? sigmaOut.srv.get() : nullptr };
	ID3D11UnorderedAccessView* uavs[1] = { sigmaOut.uav.get() };
	RayTracingPointCapture::Dispatch d;
	d.shaderFile = "SigmaPrepCS.hlsl + NRD SIGMA_SHADOW";
	d.defines = sigmaThinUsed ? "SIGMA_THIN_TRACE" : "";
	d.width = pending.width;
	d.height = pending.height;
	d.cb0 = lastCombineCB.data();
	d.cb0Bytes = sizeof(CombineCB);
	d.srvs = srvs;
	d.srvCount = 7;
	d.uavs = uavs;
	d.uavCount = 1;
	d.srvNames = kSrvNames;
	d.uavNames = kUavNames;
	d.skipUav = -1;
	json& m = d.meta;
	json c;
	c["view_to_clip"] = Matrix16(a_common.viewToClipMatrix);
	c["view_to_clip_prev"] = Matrix16(a_common.viewToClipMatrixPrev);
	c["world_to_view"] = Matrix16(a_common.worldToViewMatrix);
	c["world_to_view_prev"] = Matrix16(a_common.worldToViewMatrixPrev);
	c["world_prev_to_world"] = Matrix16(a_common.worldPrevToWorldMatrix);
	c["motion_vector_scale"] = { a_common.motionVectorScale[0], a_common.motionVectorScale[1], a_common.motionVectorScale[2] };
	c["camera_jitter"] = { a_common.cameraJitter[0], a_common.cameraJitter[1] };
	c["camera_jitter_prev"] = { a_common.cameraJitterPrev[0], a_common.cameraJitterPrev[1] };
	c["resource_size"] = { a_common.resourceSize[0], a_common.resourceSize[1] };
	c["resource_size_prev"] = { a_common.resourceSizePrev[0], a_common.resourceSizePrev[1] };
	c["rect_size"] = { a_common.rectSize[0], a_common.rectSize[1] };
	c["rect_size_prev"] = { a_common.rectSizePrev[0], a_common.rectSizePrev[1] };
	c["rect_origin"] = { a_common.rectOrigin[0], a_common.rectOrigin[1] };
	c["view_z_scale"] = a_common.viewZScale;
	c["time_delta_between_frames"] = a_common.timeDeltaBetweenFrames;
	c["denoising_range"] = a_common.denoisingRange;
	c["disocclusion_threshold"] = a_common.disocclusionThreshold;
	c["frame_index"] = a_common.frameIndex;
	c["accumulation_mode"] = static_cast<int>(a_common.accumulationMode);
	c["accumulation_mode_name"] = a_common.accumulationMode == nrd::AccumulationMode::CONTINUE ? "CONTINUE" :
	                              (a_common.accumulationMode == nrd::AccumulationMode::RESTART ? "RESTART" : "CLEAR_AND_RESTART");
	c["is_motion_vector_in_world_space"] = a_common.isMotionVectorInWorldSpace;
	m["nrd_common_settings"] = std::move(c);
	m["nrd_sigma_settings"] = { { "light_direction", { a_sigma.lightDirection[0], a_sigma.lightDirection[1], a_sigma.lightDirection[2] } },
		{ "plane_distance_sensitivity", a_sigma.planeDistanceSensitivity }, { "max_stabilized_frame_num", a_sigma.maxStabilizedFrameNum } };
	m["sigma_history_valid"] = sigmaHistoryValid;
	m["sigma_frame"] = sigmaFrame;
	m["frame_index"] = frameIndex;
	m["frame_count"] = globals::state->frameCount;
	m["frame_time_ms_engine"] = RE::GetSecondsSinceLastFrame() * 1000.0f;
	m["internal_resolution"] = { pending.width, pending.height };
	m["output_resolution"] = { globals::state->screenSize.x, globals::state->screenSize.y };
	m["interior"] = pending.interior;
	m["sun_trace_flags"] = pending.sunTraceFlags;
	m["settings"] = { { "SigmaStabilizedFrames", settings.SigmaStabilizedFrames }, { "SigmaNearestCharacter", settings.SigmaNearestCharacter },
		{ "SigmaThinBackFacing", settings.SigmaThinBackFacing }, { "SunSize", settings.SunSize }, { "QualityLevel", settings.QualityLevel } };
	m["note"] =
		"Visibility (TraceShadowsCS u0): x visibility, y coverage, z sqrt(blocker distance / 4096) (blocker distance mode), w flags / 255. "
		"DepthMask: |value| = depth, negative = the engine's sun mask already 0 (trace skipped). IN_* as SigmaPrepCS wrote them (see its header).";
	sunCapture.BeforeDispatch(globals::state->frameCount, d);
}

std::uint64_t RayTracing::SunCaptureBytesPerFrame() const
{
	// Per pixel of the render size: Visibility 4, DepthMask 4, IN_VIEWZ 4, IN_NORMAL_ROUGHNESS 4, IN_MV 4, IN_PENUMBRA 2, the output twice
	// (history and result) 1 + 1; plus the final PNG (~1.5 bytes per output pixel) and the small files.
	std::uint64_t w = pending.width, h = pending.height;
	if (w == 0 || h == 0) {
		w = static_cast<std::uint64_t>(globals::state->screenSize.x);
		h = static_cast<std::uint64_t>(globals::state->screenSize.y);
	}
	const std::uint64_t output = static_cast<std::uint64_t>(globals::state->screenSize.x) * static_cast<std::uint64_t>(globals::state->screenSize.y);
	return w * h * 24 + output * 3 / 2 + 64 * 1024;
}

// ---------------------------------------------------------------------------------------------
// (50p) Capture RTAO Frames (Ambient Occlusion > Diagnostics): the RTAO pipeline's real data for offline inspection (tools\aocap)
// ---------------------------------------------------------------------------------------------

std::uint64_t RayTracing::AOCaptureBytesPerFrame() const
{
	// The slim format (RTAOCapturePackCS): 14 bytes per render pixel per frame (Pack0 - 2 RGBA8, Pack3 RG8), the presented PNG on every 16th
	// frame (~1.5 bytes per output pixel), the small files. The geometry set (DepthMask, NormalRoughness, Motion, AONormals: 16 bytes per pixel)
	// comes on top on the first frame and after a camera move: AOCaptureBytesTotal.
	std::uint64_t w = aoWidth, h = aoHeight;
	if (w == 0 || h == 0) {
		w = pending.width;
		h = pending.height;
	}
	if (w == 0 || h == 0) {
		w = static_cast<std::uint64_t>(globals::state->screenSize.x);
		h = static_cast<std::uint64_t>(globals::state->screenSize.y);
	}
	const std::uint64_t output = static_cast<std::uint64_t>(globals::state->screenSize.x) * static_cast<std::uint64_t>(globals::state->screenSize.y);
	return w * h * 14 + output * 3 / 2 / kAOCapImageEvery + 64 * 1024;
}

std::uint64_t RayTracing::AOCaptureBytesTotal(std::uint32_t a_frames) const
{
	// A still camera: the geometry set once (16 bytes per render pixel), plus one presented PNG at full size for the first frame.
	std::uint64_t w = aoWidth, h = aoHeight;
	if (w == 0 || h == 0) {
		w = static_cast<std::uint64_t>(globals::state->screenSize.x);
		h = static_cast<std::uint64_t>(globals::state->screenSize.y);
	}
	return AOCaptureBytesPerFrame() * a_frames + w * h * 16;
}

// ---------------------------------------------------------------------------------------------
// (50f) Point-light drop-outs: the moving test's interval, per-frame counts, history across a skipped trace
// ---------------------------------------------------------------------------------------------

void RayTracing::RecordMotionFrame()
{
	// The engine's FrameBuffer of this frame: its motion vectors are written (in this frame's G-buffer pass, after the prepass) as
	// (-0.5, 0.5) x (CameraViewProjUnjittered x position - CameraPreviousViewProjUnjittered x previous position), the previous position
	// relative to CameraPreviousPosAdjust (MotionBlur.hlsli, RunGrass.hlsl). Next frame's moving test reads exactly those vectors.
	const std::uint32_t frame = globals::state->frameCount;
	auto& r = motionFrames[frame & 1u];
	if (r.frame == frame && frame != 0)
		return;
	const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection (reconstruction and its pairs)
	static_assert(sizeof(fb.GetCameraViewProjInverse(0)) == sizeof(r.invViewProj));
	std::memcpy(r.invViewProj, &fb.GetCameraViewProjInverse(0), sizeof(r.invViewProj));
	std::memcpy(r.viewProjUnjittered, &fb.GetCameraViewProjUnjittered(0), sizeof(r.viewProjUnjittered));
	std::memcpy(r.prevViewProjUnjittered, &fb.GetCameraPreviousViewProjUnjittered(0), sizeof(r.prevViewProjUnjittered));
	const float4 posNow = fb.GetCameraPosAdjust(0), posPrev = fb.GetCameraPreviousPosAdjust(0);
	r.camera[0] = posNow.x;
	r.camera[1] = posNow.y;
	r.camera[2] = posNow.z;
	r.prevCamera[0] = posPrev.x;  // (w holds fDRClampOffset)
	r.prevCamera[1] = posPrev.y;
	r.prevCamera[2] = posPrev.z;
	r.frame = frame;
}

ID3D11UnorderedAccessView* RayTracing::PointCleanCounterBegin()
{
	if (!pointCleanCounter && !pointCleanCounterFailed) {
		auto* device = globals::d3d::device;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = 16;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		HRESULT hr = device->CreateBuffer(&desc, nullptr, pointCleanCounter.put());
		if (SUCCEEDED(hr)) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavDesc.Buffer.NumElements = 4;
			uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			hr = device->CreateUnorderedAccessView(pointCleanCounter.get(), &uavDesc, pointCleanCounterUAV.put());
		}
		D3D11_BUFFER_DESC stagingDesc{};
		stagingDesc.ByteWidth = 16;
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		for (auto& staging : pointCleanStaging)
			if (SUCCEEDED(hr))
				hr = device->CreateBuffer(&stagingDesc, nullptr, staging.put());
		if (FAILED(hr)) {
			ReleasePointCleanCounter();
			pointCleanCounterFailed = true;  // the denoiser runs as before, only its counts are missing
			logger::warn("[RayTracing] Point lights: could not create the moving-pixel counter (0x{:08X}); F7 rt_pl_moving_pct stays -1",
				static_cast<std::uint32_t>(hr));
			return nullptr;
		}
	}
	if (!pointCleanCounterUAV)
		return nullptr;
	const UINT zero[4]{};
	globals::d3d::context->ClearUnorderedAccessViewUint(pointCleanCounterUAV.get(), zero);
	return pointCleanCounterUAV.get();
}

void RayTracing::PointCleanCounterEnd()
{
	const std::uint32_t slot = pointCleanCursor % kPointCleanRing;
	if (!pointCleanCounter || !pointCleanStaging[slot])
		return;
	globals::d3d::context->CopyResource(pointCleanStaging[slot].get(), pointCleanCounter.get());
	pointCleanStagingFrame[slot] = std::max(globals::state->frameCount, 1u);
	pointCleanCursor = (pointCleanCursor + 1) % kPointCleanRing;
}

void RayTracing::ReadPointCleanStats()
{
	// The oldest written copy that is at least two frames old, without waiting (as ReadShadeStats).
	pointCleanStatsNew = false;
	auto* context = globals::d3d::context;
	const std::uint32_t frame = globals::state->frameCount;
	for (std::uint32_t i = 0; i < kPointCleanRing; ++i) {
		const std::uint32_t slot = (pointCleanCursor + i) % kPointCleanRing;
		if (pointCleanStagingFrame[slot] == 0 || frame - pointCleanStagingFrame[slot] < 2 || !pointCleanStaging[slot])
			continue;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (context->Map(pointCleanStaging[slot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK || !mapped.pData)
			continue;
		std::memcpy(pointCleanStats, mapped.pData, sizeof(pointCleanStats));
		context->Unmap(pointCleanStaging[slot].get(), 0);
		pointCleanStatsFrame = pointCleanStagingFrame[slot];
		pointCleanStagingFrame[slot] = 0;
		pointCleanStatsNew = true;
		break;
	}
}

void RayTracing::ReleasePointCleanCounter()
{
	pointCleanCounterUAV = nullptr;
	pointCleanCounter = nullptr;
	for (auto& staging : pointCleanStaging)
		staging = nullptr;
	pointCleanStagingFrame.fill(0);
	pointCleanCursor = 0;
}

// (R9 telemetry, specs\spec-r9.md 4.3) The G7 counters of PointDenoiseV2StabCS PL_TEL: the moving-pixel counter's pattern (clear, one add per
// word per group, copy, map a few frames later without waiting).
ID3D11UnorderedAccessView* RayTracing::Pv2TelBegin()
{
	if (!pv2Tel && !pv2TelFailed) {
		auto* device = globals::d3d::device;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = sizeof(pv2TelWords);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		HRESULT hr = device->CreateBuffer(&desc, nullptr, pv2Tel.put());
		if (SUCCEEDED(hr)) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavDesc.Buffer.NumElements = static_cast<UINT>(std::size(pv2TelWords));
			uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			hr = device->CreateUnorderedAccessView(pv2Tel.get(), &uavDesc, pv2TelUAV.put());
		}
		D3D11_BUFFER_DESC stagingDesc{};
		stagingDesc.ByteWidth = sizeof(pv2TelWords);
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		for (auto& staging : pv2TelStaging)
			if (SUCCEEDED(hr))
				hr = device->CreateBuffer(&stagingDesc, nullptr, staging.put());
		if (FAILED(hr)) {
			ReleasePv2Tel();
			pv2TelFailed = true;  // the denoiser runs as before, only the counts are missing
			logger::warn("[RayTracing] (R9) could not create the Penumbra v2 telemetry counter (0x{:08X}); F7 pv2_* stay -1", static_cast<std::uint32_t>(hr));
			return nullptr;
		}
		logger::info("[RayTracing] (R9) Penumbra v2 telemetry counter created ({} words, {} read-back copies)", std::size(pv2TelWords), kPointCleanRing);
	}
	if (!pv2TelUAV)
		return nullptr;
	const UINT zero[4]{};
	globals::d3d::context->ClearUnorderedAccessViewUint(pv2TelUAV.get(), zero);
	return pv2TelUAV.get();
}

void RayTracing::Pv2TelEnd()
{
	const std::uint32_t slot = pv2TelCursor % kPointCleanRing;
	if (!pv2Tel || !pv2TelStaging[slot])
		return;
	globals::d3d::context->CopyResource(pv2TelStaging[slot].get(), pv2Tel.get());
	pv2TelStagingFrame[slot] = std::max(globals::state->frameCount, 1u);
	pv2TelCursor = (pv2TelCursor + 1) % kPointCleanRing;
}

void RayTracing::ReadPv2Tel()
{
	auto* context = globals::d3d::context;
	const std::uint32_t frame = globals::state->frameCount;
	for (std::uint32_t i = 0; i < kPointCleanRing; ++i) {
		const std::uint32_t slot = (pv2TelCursor + i) % kPointCleanRing;
		if (pv2TelStagingFrame[slot] == 0 || frame - pv2TelStagingFrame[slot] < 2 || !pv2TelStaging[slot])
			continue;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (context->Map(pv2TelStaging[slot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK || !mapped.pData)
			continue;
		std::memcpy(pv2TelWords, mapped.pData, sizeof(pv2TelWords));
		context->Unmap(pv2TelStaging[slot].get(), 0);
		pv2TelFrame = pv2TelStagingFrame[slot];
		pv2TelStagingFrame[slot] = 0;
		break;
	}
}

void RayTracing::ReleasePv2Tel()
{
	pv2TelUAV = nullptr;
	pv2Tel = nullptr;
	for (auto& staging : pv2TelStaging)
		staging = nullptr;
	pv2TelStagingFrame.fill(0);
	pv2TelCursor = 0;
	pv2TelFrame = 0;
}

ID3D11UnorderedAccessView* RayTracing::NaCounterUAV()
{
	constexpr UINT kWords = 8;  // NoAnswerFill.hlsli kNaWords
	static_assert(std::tuple_size_v<decltype(naCounterValues)> == kWords);
	if (!naCounter && !naCounterFailed) {
		auto* device = globals::d3d::device;
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = kWords * sizeof(std::uint32_t);
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		HRESULT hr = device->CreateBuffer(&desc, nullptr, naCounter.put());
		if (SUCCEEDED(hr)) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavDesc.Buffer.NumElements = kWords;
			uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			hr = device->CreateUnorderedAccessView(naCounter.get(), &uavDesc, naCounterUAV.put());
		}
		D3D11_BUFFER_DESC stagingDesc{};
		stagingDesc.ByteWidth = kWords * sizeof(std::uint32_t);
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		for (auto& staging : naCounterStaging)
			if (SUCCEEDED(hr))
				hr = device->CreateBuffer(&stagingDesc, nullptr, staging.put());
		if (FAILED(hr)) {
			ReleaseNaCounter();
			naCounterFailed = true;  // the passes run as before, only these counts are missing
			logger::warn("[RayTracing] (U1-3) could not create the no-answer counter (0x{:08X}); its diagnostics stay unknown", static_cast<std::uint32_t>(hr));
			return nullptr;
		}
	}
	if (!naCounterUAV)
		return nullptr;
	// The first use in this frame: the last frame's words go to the read-back ring, then the buffer starts from 0 (every pass of a frame adds).
	const std::uint32_t frame = std::max(globals::state->frameCount, 1u);
	if (naCounterClearedFrame != frame) {
		auto* context = globals::d3d::context;
		if (naCounterClearedFrame != 0) {
			const std::uint32_t slot = naCounterCursor % kPointCleanRing;
			if (naCounterStaging[slot]) {
				context->CopyResource(naCounterStaging[slot].get(), naCounter.get());
				naCounterStagingFrame[slot] = naCounterClearedFrame;
				naCounterCursor = (naCounterCursor + 1) % kPointCleanRing;
			}
		}
		const UINT zero[4]{};
		context->ClearUnorderedAccessViewUint(naCounterUAV.get(), zero);
		naCounterClearedFrame = frame;
	}
	return naCounterUAV.get();
}

void RayTracing::ReadNaCounter()
{
	auto* context = globals::d3d::context;
	const std::uint32_t frame = globals::state->frameCount;
	for (std::uint32_t i = 0; i < kPointCleanRing; ++i) {
		const std::uint32_t slot = (naCounterCursor + i) % kPointCleanRing;
		if (naCounterStagingFrame[slot] == 0 || frame - naCounterStagingFrame[slot] < 2 || !naCounterStaging[slot])
			continue;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (context->Map(naCounterStaging[slot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK || !mapped.pData)
			continue;
		std::uint32_t words[8]{};
		std::memcpy(words, mapped.pData, sizeof(words));
		context->Unmap(naCounterStaging[slot].get(), 0);
		for (std::size_t w = 0; w < naCounterValues.size(); ++w)
			naCounterValues[w] = words[w];
		naCounterValuesFrame = naCounterStagingFrame[slot];
		naCounterStagingFrame[slot] = 0;
		break;
	}
}

void RayTracing::ReleaseNaCounter()
{
	naCounterUAV = nullptr;
	naCounter = nullptr;
	for (auto& staging : naCounterStaging)
		staging = nullptr;
	naCounterStagingFrame.fill(0);
	naCounterCursor = 0;
	naCounterClearedFrame = 0;
	naCounterValues.fill(-1);
	naCounterValuesFrame = 0;
}

bool RayTracing::R9Running() const
{
	return loaded && settings.Enabled && settings.PointLights && NewRuleBits() != 0u && pointBound && pointModeThisFrame == kPointV2;
}

void RayTracing::FillPv2Telemetry(Util::FrameTrace::RayTracingDetail& a_detail) const
{
	// The newest read-back (a few frames old); -1 while none arrived or the counters do not run (old rules, DLSS RR, the variant failed).
	if (!R9Running() || !pv2TelRan || pv2TelFrame == 0)
		return;
	const std::uint32_t* w = pv2TelWords;
	auto pct = [](std::uint32_t a_n, std::uint32_t a_of) { return a_of ? 100.0f * static_cast<float>(a_n) / static_cast<float>(a_of) : -1.0f; };
	auto sum64 = [&](int a_lo) { return static_cast<double>(w[a_lo]) + 4294967296.0 * static_cast<double>(w[a_lo + 1]); };
	a_detail.pv2MvPx = w[0];
	a_detail.pv2MvL1 = pct(w[1], w[0]);
	a_detail.pv2MvL3 = pct(w[2], w[0]);
	a_detail.pv2MvL7 = pct(w[3], w[0]);
	a_detail.pv2MvL15 = pct(w[4], w[0]);
	a_detail.pv2MvcL1 = -1.0f;  // no character mark reaches the denoiser (gap, spec-r9 4.3)
	a_detail.pv2StL1 = pct(w[6], w[5]);
	a_detail.pv2GapMv = w[0] ? static_cast<float>(sum64(7) / 255.0 / w[0]) : -1.0f;
	a_detail.pv2GapSt = w[5] ? static_cast<float>(sum64(9) / 255.0 / w[5]) : -1.0f;
	a_detail.pv2ClipMv = w[13] ? static_cast<float>(sum64(11) / 255.0 / w[13]) : -1.0f;
	a_detail.pv2TelAge = static_cast<int>(globals::state->frameCount - pv2TelFrame);
}

bool RayTracing::EnsurePointTileClass(std::uint32_t a_width, std::uint32_t a_height)
{
	// (53ah) Penumbra v2: Tile Classification: two raw buffers of 16 uints per 8 x 8 tile of the render area (64 bytes: about 3.7 MB each at
	// 2560 x 1440). A size change recreates them; nothing in them outlives the frame.
	const std::uint32_t tiles = ((a_width + 7) / 8) * ((a_height + 7) / 8);
	if (pointTileClassBuffer[0] && pointTileClassBuffer[1] && pointTileClassTiles == tiles)
		return true;
	ReleasePointTileClass();
	auto* device = globals::d3d::device;
	D3D11_BUFFER_DESC desc{};
	desc.ByteWidth = tiles * 64;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
	desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.NumElements = tiles * 16;
	uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
	srvDesc.BufferEx.NumElements = tiles * 16;
	srvDesc.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
	for (std::uint32_t i = 0; i < 2; ++i) {
		if (FAILED(device->CreateBuffer(&desc, nullptr, pointTileClassBuffer[i].put())) ||
			FAILED(device->CreateUnorderedAccessView(pointTileClassBuffer[i].get(), &uavDesc, pointTileClassUAV[i].put())) ||
			FAILED(device->CreateShaderResourceView(pointTileClassBuffer[i].get(), &srvDesc, pointTileClassSRV[i].put()))) {
			ReleasePointTileClass();
			return false;
		}
		Util::SetResourceName(pointTileClassBuffer[i].get(), i == 0 ? "RayTracing PointTileClass" : "RayTracing PointTileClassTmp");
	}
	pointTileClassTiles = tiles;
	pointTileClassBytes = static_cast<std::uint64_t>(tiles) * 64 * 2;
	d3d11Bytes += pointTileClassBytes;
	return true;
}

void RayTracing::ReleasePointTileClass()
{
	for (std::uint32_t i = 0; i < 2; ++i) {
		pointTileClassSRV[i] = nullptr;
		pointTileClassUAV[i] = nullptr;
		pointTileClassBuffer[i] = nullptr;
	}
	pointTileClassTiles = 0;
	d3d11Bytes -= std::min(d3d11Bytes, pointTileClassBytes);
	pointTileClassBytes = 0;
}

void RayTracing::NotePointTrace(const RayTracingRT::FrameInput& a_input, bool a_traced, std::uint32_t a_busyBefore, std::uint32_t a_skinBefore)
{
	const auto& st = backend.GetStats();
	if (st.earlySkinMismatchFrames != a_skinBefore)
		pointEarlySkin = true;
	if (!a_input.pointLights)
		return;  // nothing prepared (pointDrop says why)
	if (!a_traced) {
		// (50l) Not for want of a context: the recording / submission itself gave up (TLAS, alpha records, submit thread) -> its own code.
		pointDrop = st.skippedFramesBusy != a_busyBefore ? kPLDropBusy : kPLDropSubmitFailed;
		// Nothing of the denoiser's history was touched and FinishFrame will not run (prevViewProj stays the history's camera): the history
		// stays valid into the next frame, with this selection's slot motion carried.
		if (!backend.HasFailed()) {
			CarrySkippedMotion();
			pointSkippedTrace = true;
		}
		return;
	}
	if (st.pointTracedLastFrame) {
		if (pointCapture.InSession()) [[unlikely]] {
			// (50h) Capture: this trace's constants and its source buffer exactly as Backend uploads it (the sources, then the Stable Light
			// Choice reprojection matrix at record kPointReprojectRecord when reproject is set).
			const auto& pl = *a_input.pointLights;
			std::vector<std::uint8_t> upload(std::max<std::size_t>(pl.sourceBytes, RayTracingRT::kPointSourceBufferBytes), 0);
			if (pl.sources)
				std::memcpy(upload.data(), pl.sources, pl.sourceBytes);
			if (pl.reproject && pl.sourceBytes <= RayTracingRT::kPointReprojectRecord * 64)
				std::memcpy(upload.data() + RayTracingRT::kPointReprojectRecord * 64, pl.reprojectMatrix, 64);
			if (pl.pairs && pl.sourceBytes <= RayTracingRT::kPointPairRecord * 64)  // (53s) the wall-test records
				std::memcpy(upload.data() + RayTracingRT::kPointPairRecord * 64, pl.pairs, RayTracingRT::kPointPairs * 64);
			if (pl.openings && pl.sourceBytes <= RayTracingRT::kPointOpeningProbeRecord * 64)  // (53am) the opening probes / records
				std::memcpy(upload.data() + RayTracingRT::kPointOpeningProbeRecord * 64, pl.openings, (RayTracingRT::kPointOpeningProbes + RayTracingRT::kPointOpenings) * 64);
			std::uint32_t traceFlags = 0;
			std::memcpy(&traceFlags, &pl.constants.params[2], sizeof(traceFlags));
			json info;
			info["scan"] = pl.scan;
			info["K"] = static_cast<std::uint32_t>(pl.constants.params[3]) & 7u;  // (53al) params[3] also carries the 53al bits
			info["param_word"] = static_cast<std::uint32_t>(pl.constants.params[3]);
			info["trace_flags"] = traceFlags;
			info["trace_flags_hex"] = std::format("0x{:08X}", traceFlags);
			info["sticky"] = (traceFlags & kPointFlagSticky) != 0u;
			info["sticky_reproject"] = (traceFlags & kPointFlagStickyReproject) != 0u;
			info["wide"] = pl.wide;
			info["extra_ranks"] = (traceFlags & kPointFlagExtra) != 0u;
			info["blue_noise"] = (traceFlags & kPointFlagBlueNoise) != 0u;
			info["white_noise"] = (traceFlags & kPointFlagWhiteNoise) != 0u;
			info["soft_cut_fractional"] = (traceFlags & kPointFlagSoftCut) != 0u;
			info["alpha"] = pl.alpha;
			info["reproject"] = pl.reproject;
			info["reproject_matrix"] = Matrix16(pl.reprojectMatrix);
			info["source_bytes"] = pl.sourceBytes;
			info["traces_submitted"] = st.pointTracesSubmitted;
			pointCapture.NoteTrace(globals::state->frameCount, &pl.constants, sizeof(pl.constants), upload.data(), static_cast<std::uint32_t>(upload.size()), std::move(info));
		}
		CommitPointTraceState();
		pointTraceFrames[st.pointTracesSubmitted % pointTraceFrames.size()] = { st.pointTracesSubmitted, globals::state->frameCount };
	}
}

void RayTracing::CarrySkippedMotion()
{
	const auto& motion = pointSelector.SlotMotion();
	for (std::size_t s = 0; s < motion.size(); ++s)
		pointMotionCarry[s] = pointMotionCarryOn ? static_cast<std::uint8_t>(std::min(255u, static_cast<std::uint32_t>(pointMotionCarry[s]) + motion[s])) : motion[s];
	pointMotionCarryOn = true;
}

void RayTracing::CommitPointTraceState()
{
	std::copy_n(pointNextViewProj, 16, pointPrevViewProj);
	pointPrevJitter[0] = pointNextJitter[0];
	pointPrevJitter[1] = pointNextJitter[1];
	std::copy_n(pointNextCamera, 3, pointPrevCamera);
	pointPrevValid = true;
	pointWideTraced = pointNextWide;
}

void RayTracing::NotePointOutcome()
{
	if (pumpThisFrame)
		return;  // a loading-screen frame: no world rendered
	if (pointDenoised)
		pointDrop = pointEarlySkin ? kPLDropEarlySkin : (pointHistoryUsed ? kPLDropOk : kPLDropNoHistory);
	if (pointDenoised && pointEarlySkin)
		LogPointMiss(true);  // (50p) D3: used, but without the characters this frame (one line, rate-limited as the 50l ones)
	const bool dropped = !pointDenoised && pointDrop >= kPLDropNotTraced;
	if (pointDenoised) {
		if (pointGoodLast && pointDropRun > 0 && pointDropRun <= 3) {
			// 1 - 3 frames without the point-light result between denoised frames: one line (at most every 2 s; the others counted).
			++pointShortDrops;
			const std::int64_t now = Qpc();
			if (pointDropLogQpc == 0 || static_cast<double>(now - pointDropLogQpc) * QpcMs() > 2000.0) {
				std::string reasons;
				for (std::uint32_t i = 0; i < pointDropRun; ++i)
					reasons += std::format("{}{}", i ? ", " : "", PointDropName(pointDropRunReasons[i]));
				logger::info("[RayTracing] Point-light shadows missing for {} frame(s) between denoised frames ({}); this frame {} history; {} such gaps so far ({} not logged)",
					pointDropRun, reasons, pointHistoryUsed ? "kept the" : "without", pointShortDrops, pointShortDrops - 1 - pointShortDropsLogged);
				++pointShortDropsLogged;
				pointDropLogQpc = now;
			}
		}
		pointDropRun = 0;
		pointGoodLast = true;
	} else if (dropped && pointGoodLast) {
		if (pointDropRun < 3)
			pointDropRunReasons[pointDropRun] = pointDrop;
		++pointDropRun;
		// (50l) One line per such frame (rate-limited), for the first kPointMissLogRun frames of a gap: a longer gap is a state (no light in
		// view, a switch, a cell being captured), not a one-frame fall-back; its last line says so and the rest of it is not logged.
		if (pointDropRun <= kPointMissLogRun)
			LogPointMiss();
	} else if (!dropped) {
		pointGoodLast = false;  // not wanted this frame: no gap to report
		pointDropRun = 0;
	}
}

const char* RayTracing::PointDropName(int a_code)
{
	// (50l) kPLDrop* (F7 rt_pl_drop_reason, the capture's drop_reason, the log lines).
	static constexpr const char* kNames[] = { "not running", "ok", "not traced", "D3D12 busy", "early-prep skin mismatch", "no light selected / resources",
		"FinishFrame early-out", "denoiser early-out", "no history", "no shadow mask / depth / work textures", "nothing to trace in yet (interior not captured, cells, sun)",
		"trace not recorded / submitted", "trace went out without the point lights" };
	return kNames[std::clamp(a_code + 1, 0, static_cast<int>(std::size(kNames)) - 1)];
}

std::string RayTracing::LogStamp()
{
	// (50p) Local time (to match "it flickered around HH:MM:SS"), the in-game hour and the frame number (the 50l lines' prefix).
	std::tm local{};
	const auto wall = std::chrono::system_clock::now();
	const std::time_t t = std::chrono::system_clock::to_time_t(wall);
	localtime_s(&local, &t);
	const auto ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(wall.time_since_epoch()).count() % 1000);
	float gameHour = -1.0f;
	if (auto* calendar = RE::Calendar::GetSingleton())
		gameHour = calendar->GetHour();
	std::string gameTime = "?";
	if (gameHour >= 0.0f && std::isfinite(gameHour)) {
		const int minutes = static_cast<int>(gameHour * 60.0f) % (24 * 60);
		gameTime = std::format("{:02}:{:02}", minutes / 60, minutes % 60);
	}
	return std::format("{:02}:{:02}:{:02}.{:03} (game {}), frame {}", local.tm_hour, local.tm_min, local.tm_sec, ms, gameTime, globals::state->frameCount);
}

void RayTracing::LogCharacterEvents()
{
	// (50p) D1 (the backend's merged character groups: no instance this frame, or F1 holding the last built BLAS) and D2 (Characters::Update /
	// EndFrame events). Rate-limited as LogPointMiss: at most kLines lines per kWindowMs, the rest counted and reported with the next line.
	static constexpr std::uint32_t kLines = 12;
	static constexpr double kWindowMs = 10000.0;
	std::vector<std::string> lines;
	static constexpr const char* kMiss[] = { "-", "build budget (GPU time of merged builds used up)", "build cap (3 merged builds this frame already)",
		"pool allocation (the BLAS pool is growing)", "empty prebuild info", "not uploaded / skinned this frame", "other" };
	for (const auto& e : backend.TakeSkinGroupEvents()) {
		std::string who = characters.DescribeSerial(e.key);
		if (who.empty())
			who = std::format("group {} (owner key {})", e.key, e.owner);
		const char* reason = kMiss[std::min<std::size_t>(static_cast<std::size_t>(e.reason), std::size(kMiss) - 1)];
		const std::string numbers = std::format("merged builds this frame {}, triangles {} / {} (needed {}), periodic rebuild took the first slot: {}", e.groupBuildsNow,
			e.trisUsed, e.triBudget, e.trisNeeded, e.periodicTookSlot ? "yes" : "no");
		if (e.held)
			lines.push_back(std::format("Character {} kept its last ray-traced shape (rebuild waiting, {} of {} frames): {}; {}", who, e.holdFrames,
				RayTracingRT::Backend::kSkinHoldMaxFrames, reason, numbers));
		else
			lines.push_back(std::format("Character {} not in the RT scene this frame: {}; {}", who, reason, numbers));
	}
	for (auto& text : characters.TakeEvents())
		lines.push_back(std::move(text));
	if (lines.empty())
		return;
	const std::int64_t now = Qpc();
	const std::string stamp = LogStamp();
	for (const auto& line : lines) {
		if (charLogWindowQpc == 0 || static_cast<double>(now - charLogWindowQpc) * QpcMs() > kWindowMs) {
			charLogWindowQpc = now;
			charLogLines = 0;
		}
		if (charLogLines >= kLines) {
			++charLogSuppressed;
			continue;
		}
		++charLogLines;
		std::string suppressed;
		if (charLogSuppressed != 0) {
			suppressed = std::format(" ({} earlier character line(s) not logged)", charLogSuppressed);
			charLogSuppressed = 0;
		}
		logger::info("[RayTracing] {}: {}{}", stamp, line, suppressed);
	}
}

void RayTracing::LogPointMiss(bool a_earlySkin)
{
	// (50l) A frame that wanted the point-light shadows after a denoised one but did not use them (every light took its old shadow): one line,
	// with the local time (to match "it flickered around HH:MM:SS"), the in-game hour, the frame number and the reason code. At most
	// kPointMissLogLines lines per kPointMissLogWindowMs; the rest are counted and reported with the next line that is written.
	static constexpr std::uint32_t kPointMissLogLines = 12;
	static constexpr double kPointMissLogWindowMs = 10000.0;
	const std::int64_t now = Qpc();
	if (pointMissLogWindowQpc == 0 || static_cast<double>(now - pointMissLogWindowQpc) * QpcMs() > kPointMissLogWindowMs) {
		pointMissLogWindowQpc = now;
		pointMissLogLines = 0;
	}
	if (pointMissLogLines >= kPointMissLogLines) {
		++pointMissLogSuppressed;
		return;
	}
	++pointMissLogLines;
	std::tm local{};
	const auto wall = std::chrono::system_clock::now();
	const std::time_t t = std::chrono::system_clock::to_time_t(wall);
	localtime_s(&local, &t);
	const auto ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(wall.time_since_epoch()).count() % 1000);
	float gameHour = -1.0f;
	if (auto* calendar = RE::Calendar::GetSingleton())
		gameHour = calendar->GetHour();
	std::string gameTime = "?";
	if (gameHour >= 0.0f && std::isfinite(gameHour)) {
		const int minutes = static_cast<int>(gameHour * 60.0f) % (24 * 60);
		gameTime = std::format("{:02}:{:02}", minutes / 60, minutes % 60);
	}
	std::string suppressed;
	if (pointMissLogSuppressed != 0) {
		suppressed = std::format("; {} earlier such frame(s) not logged", pointMissLogSuppressed);
		pointMissLogSuppressed = 0;
	}
	if (a_earlySkin) {
		// (50p) D3: reason 3 on a denoised frame: the point-light shadows were used, but the trace ran without the characters (the early
		// prep's character draws did not match this frame's): every character's ray-traced point-light shadow is missing for this frame.
		logger::info("[RayTracing] Point-light shadows without characters: {:02}:{:02}:{:02}.{:03} (game {}), frame {}, reason {} ({}){}{}", local.tm_hour, local.tm_min,
			local.tm_sec, ms, gameTime, globals::state->frameCount, static_cast<int>(kPLDropEarlySkin), PointDropName(kPLDropEarlySkin), interiorThisFrame ? ", interior" : "", suppressed);
		return;
	}
	logger::info("[RayTracing] Point-light shadows not used: {:02}:{:02}:{:02}.{:03} (game {}), frame {}, reason {} ({}), frame {} of this gap{}{}{}", local.tm_hour,
		local.tm_min, local.tm_sec, ms, gameTime, globals::state->frameCount, pointDrop, PointDropName(pointDrop), pointDropRun,
		interiorThisFrame ? ", interior" : "", suppressed, pointDropRun == kPointMissLogRun ? "; a longer gap: not logged further until they are used again" : "");
}

// ---------------------------------------------------------------------------------------------
// (46f) Ray-traced ambient occlusion (RTAO)
// ---------------------------------------------------------------------------------------------

void RayTracing::SwitchOffAO(std::string a_reason)
{
	// Only RTAO: the sun and the point lights keep going. A runtime state (the saved setting stays on and is retried
	// next session); the page shows why, Retry (or ticking the box off and on) tries again now.
	aoOffReason = std::move(a_reason);
	aoAutoOff = true;
	aoThisFrame = false;
	aoHistoryValid = false;
	aoV2Valid = false;  // (47l)
	logger::warn("[RayTracing] Ray-traced ambient occlusion switched off: {}", aoOffReason);
}

void RayTracing::UpdateAO()
{
	// Turned on (again) by the user (or Retry): an earlier automatic switch-off is forgotten.
	if (settings.AO && !aoRequested) {
		backend.ClearAOFault();
		aoOffReason.clear();
		aoExtrasFault.clear();  // (46t)
		aoV2Fault.clear();      // (47l)
		aoSmoothFault.clear();  // (47n)
		aoAutoOff = false;
	}
	if (!ResolveAOTier().temporalV2)
		aoV2Fault.clear();  // (47l) turned off: turning it on again retries its shader / textures
	if (AOOn() && !backend.AOFault().empty())
		SwitchOffAO(backend.AOFault());
	else if (AOOn() && backend.IsReady() && !backend.AOAvailable())
		SwitchOffAO("the GPU driver did not accept the RTAO ray query shader");
	aoRequested = settings.AO;
	// (46h) RTAO indoors ticked (again) by the user, or its Retry Indoors: an earlier automatic switch-off of the interior part
	// (shared with the point lights' interiors: one interior capture) is forgotten.
	if (settings.AO && settings.AOInteriors && !aoInteriorRequested) {
		interiorOffReason.clear();
		interiorAutoOff = false;
	}
	aoInteriorRequested = settings.AO && settings.AOInteriors;
	if (!AOOn()) {
		aoHistoryValid = false;
		if (aoOut.texture)
			ReleaseAOFilter();
		if (backend.IsReady() && backend.AOBytes())
			backend.ReleaseAOResources();
	}
}

void RayTracing::ReleaseAOFilter()
{
	for (auto* t : { &aoLoDepth, &aoLoNormal, &aoFiltered, &aoHistory[0], &aoHistory[1], &aoOut })
		*t = {};
	aoWidth = aoHeight = 0;
	aoHistoryValid = false;
	d3d11Bytes -= std::min(d3d11Bytes, aoD3D11Bytes);
	aoD3D11Bytes = 0;
	ReleaseAOExtras();  // (46t)
	ReleaseAOTemporalV2();  // (47l)
	ReleaseAOCheckerboard();  // (50m)
	ReleaseAOTiles();  // (47r)
	ReleaseSpecOcc();  // (49a)
	if (aoPrevDepth) {  // (47u)
		d3d11Bytes -= std::min<std::uint64_t>(d3d11Bytes, static_cast<std::uint64_t>(aoPrevDepthDesc.Width) * aoPrevDepthDesc.Height * 4);
		aoPrevDepth = nullptr;
		aoPrevDepthSRV = nullptr;
	}
	aoPrevDepthFrame = UINT32_MAX;
	aoNormalDeferred.active = false;
}

void RayTracing::ReleaseAOCheckerboard()
{
	// (50m)
	for (auto* t : { &aoCbHistory[0], &aoCbHistory[1], &aoCbGeometry[0], &aoCbGeometry[1] })
		*t = {};
	aoCbWidth = aoCbHeight = 0;
	aoCbValid = false;
	d3d11Bytes -= std::min(d3d11Bytes, aoCbBytes);
	aoCbBytes = 0;
}

bool RayTracing::EnsureAOCheckerboard(bool a_ownGeometry)
{
	// (50m) Broad Term: Temporal Checkerboard Reconstruction. Optional: failing its textures this session keeps the 50l fill (aoCbFault).
	if (!aoCbFault.empty())
		return false;
	const std::uint32_t width = aoWidth, height = aoHeight;
	if (!width || !height)
		return false;
	if (aoCbWidth != width || aoCbHeight != height)
		ReleaseAOCheckerboard();
	auto create = [&](DenoiseTexture& o_texture, DXGI_FORMAT a_format, std::uint32_t a_bytesPerPixel, const char* a_name) {
		DenoiseTexture t;
		if (!CreateDenoiseTexture(this, t.texture, t.srv, t.uav, width, height, a_format, a_name))
			return false;
		o_texture = std::move(t);
		const std::uint64_t bytes = static_cast<std::uint64_t>(width) * height * a_bytesPerPixel;
		aoCbBytes += bytes;
		d3d11Bytes += bytes;
		return true;
	};
	bool ok = true;
	for (auto& t : aoCbHistory)
		ok = ok && (t.texture || create(t, DXGI_FORMAT_R8G8B8A8_UNORM, 4, "RayTracing RTAO Checkerboard History"));
	if (a_ownGeometry) {
		for (auto& t : aoCbGeometry)
			ok = ok && (t.texture || create(t, DXGI_FORMAT_R32_UINT, 4, "RayTracing RTAO Checkerboard Geometry"));
	} else if (aoCbGeometry[0].texture || aoCbGeometry[1].texture) {
		// Temporal v2 provides the geometry: its own pair goes.
		const std::uint64_t bytes = static_cast<std::uint64_t>(width) * height * 4 * ((aoCbGeometry[0].texture ? 1 : 0) + (aoCbGeometry[1].texture ? 1 : 0));
		aoCbGeometry[0] = {};
		aoCbGeometry[1] = {};
		aoCbBytes -= std::min(aoCbBytes, bytes);
		d3d11Bytes -= std::min(d3d11Bytes, bytes);
	}
	if (!ok) {
		ReleaseAOCheckerboard();
		aoCbFault = "could not create its textures (the neighbour fill of 50l is used)";
		logger::warn("[RayTracing] RTAO: Broad Term: Temporal Checkerboard Reconstruction: {}", aoCbFault);
		return false;
	}
	aoCbWidth = width;
	aoCbHeight = height;
	return true;
}

void RayTracing::ReleaseAOTemporalV2()
{
	for (auto* t : { &aoV2Length[0], &aoV2Length[1], &aoV2Geometry[0], &aoV2Geometry[1] })
		*t = {};
	aoV2Width = aoV2Height = 0;
	aoV2Valid = false;
	d3d11Bytes -= std::min(d3d11Bytes, aoV2Bytes);
	aoV2Bytes = 0;
}

bool RayTracing::EnsureAOTemporalV2()
{
	// (47l) Optional: on failure this session keeps the 47k history (aoV2Fault), RTAO itself goes on.
	if (!aoV2Fault.empty())
		return false;
	const std::uint32_t width = aoWidth, height = aoHeight;
	if (!width || !height)
		return false;
	if (aoV2Length[0].texture && aoV2Length[1].texture && aoV2Geometry[0].texture && aoV2Geometry[1].texture && aoV2Width == width && aoV2Height == height)
		return true;
	ReleaseAOTemporalV2();
	DenoiseTexture length0, length1, geometry0, geometry1;
	const bool ok = CreateDenoiseTexture(this, length0.texture, length0.srv, length0.uav, width, height, DXGI_FORMAT_R8G8_UNORM, "RayTracing RTAO History Length") &&
	                CreateDenoiseTexture(this, length1.texture, length1.srv, length1.uav, width, height, DXGI_FORMAT_R8G8_UNORM, "RayTracing RTAO History Length") &&
	                CreateDenoiseTexture(this, geometry0.texture, geometry0.srv, geometry0.uav, width, height, DXGI_FORMAT_R32_UINT, "RayTracing RTAO Geometry") &&
	                CreateDenoiseTexture(this, geometry1.texture, geometry1.srv, geometry1.uav, width, height, DXGI_FORMAT_R32_UINT, "RayTracing RTAO Geometry");
	if (!ok) {
		aoV2Fault = "could not create its history-length / geometry textures (the 47k history is used)";
		logger::warn("[RayTracing] RTAO: Temporal v2: {}", aoV2Fault);
		return false;
	}
	aoV2Length[0] = std::move(length0);
	aoV2Length[1] = std::move(length1);
	aoV2Geometry[0] = std::move(geometry0);
	aoV2Geometry[1] = std::move(geometry1);
	aoV2Width = width;
	aoV2Height = height;
	aoV2Valid = false;
	aoV2Bytes = static_cast<std::uint64_t>(width) * height * (2 + 4) * 2;
	d3d11Bytes += aoV2Bytes;
	return true;
}

void RayTracing::ReleaseAOExtras()
{
	for (auto* t : { &aoLoW, &aoLoWBlur, &aoFullTemp, &aoDetailFiltered, &aoDetailHistory[0], &aoDetailHistory[1] })
		*t = {};
	aoExtrasWidth = aoExtrasHeight = 0;
	aoDetailHistoryValid = false;
	d3d11Bytes -= std::min(d3d11Bytes, aoExtrasBytes);
	aoExtrasBytes = 0;
}

void RayTracing::ReleaseAOTiles()
{
	// (47r)
	for (auto* t : { &aoTileMark, &aoTileH, &aoTileDist })
		*t = {};
	aoTilesWidth = aoTilesHeight = 0;
	d3d11Bytes -= std::min(d3d11Bytes, aoTilesBytes);
	aoTilesBytes = 0;
}

bool RayTracing::EnsureAOTiles()
{
	// (47r) RTAO: Filter Only Where Traced: three R8_UINT textures of one texel per 8x8 tile (a few tens of KB). Failing them this session
	// the filter runs everywhere (47q).
	if (!aoTilesFault.empty())
		return false;
	const std::uint32_t tw = (aoWidth + 7) / 8, th = (aoHeight + 7) / 8;
	if (!tw || !th)
		return false;
	if (aoTileDist.texture && aoTilesWidth == tw && aoTilesHeight == th)
		return true;
	ReleaseAOTiles();
	DenoiseTexture mark, h, dist;
	bool ok = CreateDenoiseTexture(this, mark.texture, mark.srv, mark.uav, tw, th, DXGI_FORMAT_R8_UINT, "RayTracing RTAO Tile Mark") &&
	          CreateDenoiseTexture(this, h.texture, h.srv, h.uav, tw, th, DXGI_FORMAT_R8_UINT, "RayTracing RTAO Tile Distance H") &&
	          CreateDenoiseTexture(this, dist.texture, dist.srv, dist.uav, tw, th, DXGI_FORMAT_R8_UINT, "RayTracing RTAO Tile Distance");
	if (!ok) {
		aoTilesFault = "could not create its tile textures (the filter runs everywhere, as 47q)";
		logger::warn("[RayTracing] RTAO: Filter Only Where Traced: {}", aoTilesFault);
		return false;
	}
	aoTileMark = std::move(mark);
	aoTileH = std::move(h);
	aoTileDist = std::move(dist);
	aoTilesWidth = tw;
	aoTilesHeight = th;
	aoTilesBytes = static_cast<std::uint64_t>(tw) * th * 3;
	d3d11Bytes += aoTilesBytes;
	return true;
}

ID3D11ShaderResourceView* RayTracing::MakeSSSCasterTiles()
{
	// (47r) Screen Space Shadows: Tile Mask for RT Casters. One texel per 8x8 tile of the whole visibility texture (the contact-shadow pass
	// reads the mask by its own size); failing the texture or the shader this session: null (the per-pixel mask, 47q).
	if (!sssCasterTilesFault.empty())
		return nullptr;
	auto* visibility = backend.VisibilitySRV();
	if (!visibility)
		return nullptr;
	winrt::com_ptr<ID3D11Resource> resource;
	visibility->GetResource(resource.put());
	auto texture = resource.try_as<ID3D11Texture2D>();
	if (!texture)
		return nullptr;
	D3D11_TEXTURE2D_DESC desc{};
	texture->GetDesc(&desc);
	const std::uint32_t tw = (desc.Width + 7) / 8, th = (desc.Height + 7) / 8;
	if (!sssCasterTiles.texture || sssCasterTilesWidth != tw || sssCasterTilesHeight != th) {
		if (sssCasterTiles.texture)
			d3d11Bytes -= std::min<std::uint64_t>(d3d11Bytes, static_cast<std::uint64_t>(sssCasterTilesWidth) * sssCasterTilesHeight);
		sssCasterTiles = {};
		DenoiseTexture tiles;
		if (!CreateDenoiseTexture(this, tiles.texture, tiles.srv, tiles.uav, tw, th, DXGI_FORMAT_R8_UINT, "RayTracing SSS Caster Tiles")) {
			sssCasterTilesFault = "could not create its texture";
			logger::warn("[RayTracing] Screen Space Shadows: Tile Mask for RT Casters: {} (the per-pixel mask is used)", sssCasterTilesFault);
			return nullptr;
		}
		sssCasterTiles = std::move(tiles);
		sssCasterTilesWidth = tw;
		sssCasterTilesHeight = th;
		d3d11Bytes += static_cast<std::uint64_t>(tw) * th;
	}
	auto* shader = GetShaderDefined(sssCasterTilesCS, L"Data\\Shaders\\RayTracing\\DenoiseTileCS.hlsl", "DenoiseTileCS (SSS caster tiles)", "SSS_CASTER_TILES");
	if (!shader) {
		sssCasterTilesFault = "its shader did not compile";
		logger::warn("[RayTracing] Screen Space Shadows: Tile Mask for RT Casters: {} (the per-pixel mask is used)", sssCasterTilesFault);
		return nullptr;
	}
	auto* context = globals::d3d::context;
	auto* timers = Util::GpuPassTimers::GetSingleton();
	timers->Begin(Util::GpuBucket::ScreenSpaceShadows);
	ID3D11UnorderedAccessView* uav = sssCasterTiles.uav.get();
	context->CSSetShaderResources(0, 1, &visibility);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShader(shader, nullptr, 0);
	context->Dispatch(tw, th, 1);
	ID3D11ShaderResourceView* nullSrv = nullptr;
	ID3D11UnorderedAccessView* nullUav = nullptr;
	context->CSSetShaderResources(0, 1, &nullSrv);
	context->CSSetUnorderedAccessViews(0, 1, &nullUav, nullptr);
	context->CSSetShader(nullptr, nullptr, 0);
	timers->End(Util::GpuBucket::ScreenSpaceShadows);
	return sssCasterTiles.srv.get();
}

bool RayTracing::EnsureAOExtras(bool a_quarter, bool a_full, bool a_detail)
{
	// (46t) Optional: on failure this session keeps the 46s filter (aoExtrasFault), RTAO itself goes on. Each group of
	// textures is created into locals and kept only when the whole group succeeded.
	if (!aoExtrasFault.empty())
		return false;
	const std::uint32_t width = aoWidth, height = aoHeight;
	if (!width || !height)
		return false;
	if (aoExtrasWidth != width || aoExtrasHeight != height) {
		ReleaseAOExtras();
		aoExtrasWidth = width;
		aoExtrasHeight = height;
	}
	const std::uint32_t lw = (width + 1) / 2, lh = (height + 1) / 2;
	std::uint64_t bytes = 0;
	bool ok = true;
	auto create = [&](DenoiseTexture& o_texture, std::uint32_t a_w, std::uint32_t a_h, DXGI_FORMAT a_format, std::uint32_t a_bytesPerPixel, const char* a_name) {
		if (!ok || !CreateDenoiseTexture(this, o_texture.texture, o_texture.srv, o_texture.uav, a_w, a_h, a_format, a_name)) {
			ok = false;
			return;
		}
		bytes += static_cast<std::uint64_t>(a_w) * a_h * a_bytesPerPixel;
	};
	if (a_quarter && !aoLoW.texture) {
		DenoiseTexture lo, loBlur;
		create(lo, lw, lh, DXGI_FORMAT_R16G16_UNORM, 4, "RayTracing RTAO LoW");
		create(loBlur, lw, lh, DXGI_FORMAT_R16G16_UNORM, 4, "RayTracing RTAO LoWBlur");
		if (ok) {
			aoLoW = std::move(lo);
			aoLoWBlur = std::move(loBlur);
		}
	}
	if (ok && a_full && !aoFullTemp.texture) {
		DenoiseTexture temp;
		create(temp, width, height, DXGI_FORMAT_R16G16_UNORM, 4, "RayTracing RTAO FullTemp");
		if (ok)
			aoFullTemp = std::move(temp);
	}
	if (ok && a_detail && !aoDetailFiltered.texture) {
		DenoiseTexture filtered, history0, history1;
		create(filtered, width, height, DXGI_FORMAT_R16_UNORM, 2, "RayTracing RTAO Detail");
		create(history0, width, height, DXGI_FORMAT_R16_UNORM, 2, "RayTracing RTAO Detail History");
		create(history1, width, height, DXGI_FORMAT_R16_UNORM, 2, "RayTracing RTAO Detail History");
		if (ok) {
			aoDetailFiltered = std::move(filtered);
			aoDetailHistory[0] = std::move(history0);
			aoDetailHistory[1] = std::move(history1);
			aoDetailHistoryValid = false;
		}
	}
	aoExtrasBytes += bytes;
	d3d11Bytes += bytes;
	if (!ok) {
		ReleaseAOExtras();
		aoExtrasFault = "could not create the textures of its detail / full-resolution filter (the 46s filter is used)";
		logger::warn("[RayTracing] RTAO: {}", aoExtrasFault);
		return false;
	}
	return true;
}

bool RayTracing::EnsureAOFilter(std::uint32_t a_width, std::uint32_t a_height)
{
	// Render-sized (the render area at the origin, as every consumer of SSGI's AO addresses it); the filter's
	// quarter-resolution grid is half width, half height (the SSRT confidence filter's).
	if (aoOut.texture && aoWidth == a_width && aoHeight == a_height)
		return true;
	ReleaseAOFilter();
	const std::uint32_t lw = (a_width + 1) / 2, lh = (a_height + 1) / 2;
	std::uint64_t bytes = 0;
	auto create = [&](DenoiseTexture& o_texture, std::uint32_t a_w, std::uint32_t a_h, DXGI_FORMAT a_format, std::uint32_t a_bytesPerPixel, const char* a_name) {
		if (!CreateDenoiseTexture(this, o_texture.texture, o_texture.srv, o_texture.uav, a_w, a_h, a_format, a_name))
			return false;
		bytes += static_cast<std::uint64_t>(a_w) * a_h * a_bytesPerPixel;
		return true;
	};
	const bool ok = create(aoLoDepth, lw, lh, DXGI_FORMAT_R32_FLOAT, 4, "RayTracing RTAO LoDepth") &&
	                create(aoLoNormal, lw, lh, DXGI_FORMAT_R8G8B8A8_SNORM, 4, "RayTracing RTAO LoNormal") &&
	                create(aoFiltered, a_width, a_height, DXGI_FORMAT_R16_UNORM, 2, "RayTracing RTAO Filtered") &&
	                create(aoHistory[0], a_width, a_height, DXGI_FORMAT_R16_UNORM, 2, "RayTracing RTAO History") &&
	                create(aoHistory[1], a_width, a_height, DXGI_FORMAT_R16_UNORM, 2, "RayTracing RTAO History") &&
	                create(aoOut, a_width, a_height, DXGI_FORMAT_R16_UNORM, 2, "RayTracing RTAO Out");
	if (!ok) {
		ReleaseAOFilter();
		SwitchOffAO("could not create its filter textures");
		return false;
	}
	if (!aoLinearSampler) {
		D3D11_SAMPLER_DESC sd{};
		sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
		sd.MaxLOD = D3D11_FLOAT32_MAX;
		if (FAILED(globals::d3d::device->CreateSamplerState(&sd, aoLinearSampler.put()))) {
			ReleaseAOFilter();
			SwitchOffAO("could not create its sampler");
			return false;
		}
	}
	aoWidth = a_width;
	aoHeight = a_height;
	aoD3D11Bytes = bytes;
	d3d11Bytes += aoD3D11Bytes;
	aoHistoryValid = false;
	return true;
}

bool RayTracing::PrepareAO(RayTracingRT::FrameInput& a_input, const float a_traceRect[4], bool a_interior)
{
	aoCapHitThisFrame = false;  // (50p)
	aoCapTraceFlags = 0;
	if (!AOOn() || !backend.AOAvailable())
		return false;
	if (a_interior && !AOInteriorsOn())  // (46h)
		return false;
	// Only with a consumer: Screen Space GI's AO is what RTAO replaces / joins (its composite reads it).
	const auto& ssgi = globals::features::screenSpaceGI;
	if (!ssgi.loaded || !ssgi.settings.Enabled)
		return false;
	const std::uint32_t width = std::max(a_input.renderWidth, 1u), height = std::max(a_input.renderHeight, 1u);
	if (!backend.EnsureAOTextures(width, height)) {
		if (!backend.AOFault().empty())
			SwitchOffAO(backend.AOFault());
		return false;
	}
	if (!EnsureAOFilter(width, height))
		return false;
	auto& c = aoInput.constants;
	std::memcpy(c.invViewProj, a_input.constants.invViewProj, sizeof(c.invViewProj));
	std::copy_n(a_input.constants.renderSize, 4, c.renderSize);
	std::copy_n(a_traceRect, 4, c.rect);
	std::uint32_t flags = 0;
	if (!skinDraws.empty()) {
		flags |= kAOTraceCharacters;
		if (auto* playerCamera = RE::PlayerCamera::GetSingleton(); playerCamera && playerCamera->IsInFirstPerson())
			flags |= kAOTraceFirstPerson;
	}
	const float rayLength = std::clamp(settings.AORayLength, kAORayLengthMin, kAORayLengthMax);
	// (46t) Two scales: the near / far split at the Detail Ray Length (at most half the Ray Length, so the far part keeps a
	// range of its own). Only when its textures exist (else this session stays with the 46s single ray and filter).
	// (47n) Fine Detail (two scales) always: without its textures there is no RTAO (the single-ray path is gone).
	const AOTierParams tier = ResolveAOTier();
	AOTraceShape shape{};
	shape.alphaBudget = std::clamp(settings.AOAlphaBudget, 0, 2);
	shape.detail = EnsureAOExtras(!tier.fullResFilter, tier.fullResFilter, true);
	if (!shape.detail) {
		SwitchOffAO(aoExtrasFault.empty() ? std::string("could not create its Fine Detail textures") : aoExtrasFault);
		return false;
	}
	shape.detailRays = std::clamp(tier.detailRays, 1, kAODetailRaysMax);
	shape.detailLength = std::min(std::clamp(settings.AODetailLength, kAODetailLengthMin, kAODetailLengthMax), rayLength * 0.5f);
	// (46y) Single Long Ray (always, 47n) / Half-Resolution Broad Term (a tier knob: the far part on a checkerboard; the filter's far
	// weight .b = 0 elsewhere).
	flags |= kAOTraceDetail | kAOTraceSingleRay;
	if (tier.broadRate == 1)
		flags |= kAOTraceHalfFar;
	else if (tier.broadRate == 2)
		flags |= kAOTraceQuarterFar;  // (47q) one pixel of each 2x2, rotating over 4 frames
	// (50q) Broad Term: Noise on the Traced Pixels' Own Grid: with a partial rate the ray-direction noise is evaluated on the traced lattice's
	// own dense grid (TraceAOCS kFlagNoiseGrid; capture ao-20261128-212309: the screen-pixel IGN clumps on the checkerboard). Every pixel:
	// not set (the trace would use the screen pixel anyway). (50r) Fixed on (switch removed).
	if (tier.broadRate > 0)  // (50r) fixed on
		flags |= kAOTraceNoiseGrid;
	flags |= shape.alphaBudget == 1 ? kAOTraceAlphaHalf : (shape.alphaBudget == 2 ? kAOTraceAlphaOpen : 0u);
	// (47h) The trace output fell back to RGBA8: dither its weight. Character Self-Occlusion Fix (always, 47n; only with characters in
	// the TLAS).
	if (backend.AOIs8Bit())
		flags |= kAOTraceDither8;
	if (flags & kAOTraceCharacters)
		flags |= kAOTraceSelfFix;
	// (47n) RTAO: Tight History Near Moving Things: the trace marks pixels whose rays hit a character or a moving object (.b).
	flags |= kAOTraceDynamicFlag;  // (48o) always on
	// (53c) Steady Detail AO on Characters (both parts off, or the main switch off: 53b exactly).
	if (settings.AOSteadyDetail && settings.AOSteadyOwnBody)
		flags |= kAOTraceOwnNotDynamic;
	if (settings.AOSteadyDetail && settings.AOSteadyNearHits)
		flags |= kAOTraceNearDynamic;
	flags |= (NewRayStart() ? kAOTraceRayStart : 0u) | (NewCharacterTable() ? kAOTraceCharTable : 0u) | (ActorMarks() ? kAOTraceActorMarks : 0u);  // (R1 / R2)
	// (fix54m) The R1 fixes of the AO kernel; with the own sheer garment rule its strength (Own Clothing Cut-outs: Shadow Strength) in bits 24 - 31.
	if (NewRayStart()) {
		if (settings.NewRuleAOOwnSheer)
			flags |= kAOTraceOwnSheer | (static_cast<std::uint32_t>(std::lround(std::clamp(settings.VisClothStrength, 0.0f, 1.0f) * 255.0f)) << kAOTraceSheerStrengthShift);
		flags |= (settings.NewRuleOwnSheet ? kAOTraceRoSheet : 0u) | (settings.NewRuleTrustTriangle ? kAOTraceRoTrust : 0u);
	}
	// (49a) RT Specular Occlusion: the trace also writes the bent normal (its shared texture at render size). Off (or failed): the
	// texture goes, the trace writes nothing there (null UAV) and the composite keeps the scalar specular AO.
	specOccTracedThisFrame = false;
	if (settings.AOSpecOcc && specOccFault.empty()) {
		if (backend.EnsureAOBentTexture(width, height))
			specOccTracedThisFrame = true;
		else {
			specOccFault = "could not create its shared bent-normal texture";
			logger::warn("[RayTracing] RT Specular Occlusion: {}", specOccFault);
		}
	} else if (backend.AOBentSRV() && !aoCapture.Wants()) {  // (50p) kept while a capture uses it
		backend.ReleaseAOBentTexture();
	}
	// (50p) Capture RTAO Frames: the bent-normal texture carries the long ray's blocker record this frame (TraceAOCS kFlagCaptureHit; the
	// D3D12 root signature is unchanged). RT Specular Occlusion pauses for the captured frames (its blur is skipped, the composite keeps the
	// scalar specular AO); without a capture nothing changes. Made for the capture when RT Specular Occlusion is off (released after it).
	if (aoCapture.Wants()) [[unlikely]] {
		if (backend.EnsureAOBentTexture(width, height)) {
			aoCapHitThisFrame = true;
			specOccTracedThisFrame = false;
		}
	}
	if (specOccTracedThisFrame)
		flags |= kAOTraceBent;
	if (aoCapHitThisFrame)
		flags |= kAOTraceCaptureHit;
	aoCapTraceFlags = flags;
	shape.broadRate = tier.broadRate;                                // (50m) RTAOResolveCS: which pixels carry this frame's far sample
	shape.traceFrame = static_cast<std::uint32_t>(frameIndex % 1024);
	aoShapeThisFrame = shape;
	c.params[0] = static_cast<float>(frameIndex % 1024);
	std::memcpy(&c.params[1], &flags, sizeof(float));
	c.params[2] = rayLength;
	c.params[3] = 0.0f;
	const float distance = std::clamp(tier.distance, 1000.0f, 8192.0f);
	c.fade[0] = distance * kAOFadeStartShare;
	c.fade[1] = distance;
	if (a_interior) {
		// (46h) Indoors the whole interior is in the TLAS (no terrain / grass / LOD to hand back to SSGI): no distance fade.
		// The weight starts to fall only beyond the camera's farthest corner of the interior's box, so it is 1 for every
		// surface inside it (the trace's rect test still leaves whatever lies outside the box to SSGI's AO).
		const auto& sc = scene.GetStats();
		const float4 camera = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraPosAdjust(0);
		const float cam[3] = { camera.x, camera.y, camera.z };
		float farthest = 0.0f;
		for (int axis = 0; axis < 3; ++axis) {
			const float d = std::max(std::abs(sc.interiorBounds[axis] - cam[axis]), std::abs(sc.interiorBounds[axis + 3] - cam[axis]));
			farthest += d * d;
		}
		farthest = std::sqrt(farthest);
		if (!std::isfinite(farthest) || farthest < 1.0f)
			farthest = 65536.0f;  // no box yet: no fade within any interior
		c.fade[0] = farthest + 64.0f;
		c.fade[1] = farthest + 1024.0f;
	}
	c.fade[2] = kRayBiasConstant;
	c.fade[3] = kRayBiasPerUnit;
	c.extra[0] = kCharacterSelfShadowOffset;
	c.extra[1] = shape.detail ? shape.detailLength : 0.0f;                         // (46t)
	c.extra[2] = shape.detail ? static_cast<float>(shape.detailRays - 1) : 0.0f;  // (46t) near-only directions besides the long one
	c.extra[3] = 0.0f;
	std::copy_n(a_input.constants.spheres, 8, c.spheres);
	// Leaves / cut-outs the per-kind menu traces block AO rays with their cut-out (bounded candidates per ray).
	aoInput.alpha = backend.AOAlphaAvailable();
	a_input.ao = &aoInput;
	return true;
}

// ---------------------------------------------------------------------------------------------
// (48a) RT reflections step 1 (trace only)
// ---------------------------------------------------------------------------------------------

bool RayTracing::ReflectionsWanted() const
{
	// (48d) Trace Only (1) or Gap Fill (2). (53f) The consumers: the water reflection chain's layer (1) and / or the land Gap Fill (SSRT
	// specular + its cubemap fallback + Dynamic Cubemaps). Neither: nothing is traced; the textures and terrain go as with Off.
	if (!(settings.ReflectionsMode >= 1 && settings.ReflectionsMode <= 4) || !backend.ReflectAvailable() || !reflectOffReason.empty())
		return false;
	return ReflectWaterWanted() || ReflectLandWanted();
}

bool RayTracing::ReflectLandWanted() const
{
	// (53f) Land pixels trace for the Gap Fill consumer (Trace Only: always, to measure).
	return settings.ReflectionsMode == 1 || (LandFillMode() && GapFillConsumer());  // (53p) + Mirrors
}

bool RayTracing::ReflectWaterWanted() const
{
	// (53f) Water mirror rays: the Water switch, the 53e water reflection chain on (layer (1) lives in it), and the engine's water SSR pass
	// able to run (Dynamic Cubemaps' Enable Screen Space Reflections: without it the pass returns nothing and the chain never runs).
	const auto& dc = globals::features::dynamicCubemaps;
	return settings.ReflectionsMode != 0 && settings.ReflectionsWater && WaterReflections::ChainActive() && dc.loaded && dc.settings.EnabledSSR &&
	       backend.ReflectAvailable() && reflectOffReason.empty();
}

bool RayTracing::MaterialsWanted() const
{
	// (48f) Whenever RT Reflections is not Off (so Trace Only <-> Gap Fill never re-captures), with the switch on and the RT_MATERIAL shaders
	// accepted by the driver. Off: nothing of it (48e).
	return settings.ReflectionsMode != 0 && settings.ReflectionsMaterials && backend.IsReady() && backend.MaterialTraceAvailable() && reflectOffReason.empty();
}

void RayTracing::RunMaterialCopies(bool a_transition)
{
	// (48f) D3D11, on the render thread, never while the loading screen is presented (it owns the immediate context from another thread): finished
	// pages, new layers, the texture copies within a per-frame budget (larger in the black screen / warm-up after a loading screen, when nothing
	// or little is visible), the material table. The copy shader is compiled in the background; until then only the bookkeeping runs.
	if (!backend.IsReady() || !backend.MaterialsEnabled() || inLoadingPump)
		return;
	if (!materialCopyCS && !materialCopyFailed) {
		bool failed = false;
		PollAsyncShader(materialCopyAsync, materialCopyCS, L"Data\\Shaders\\RayTracing\\MaterialCopyCS.hlsl", {}, "Ray Tracing MaterialCopyCS", failed);
		if (failed) {
			materialCopyFailed = true;
			logger::error("[RayTracing] Reflection materials: MaterialCopyCS did not compile; textures stay uncopied (RT Albedo shows them as pending)");
		}
	}
	// (53o) Shading Matches Screen: Window Light Glass (the emission refresh asks Window Light for a region's glass colour).
	backend.SetEmitOverride(MatchOn(settings.ReflectionsMatchGlass) ? &WindowLight::GlassColor : nullptr);
	const std::uint32_t copies = a_transition ? kMaterialCopiesTransition : kMaterialCopiesPerFrame;
	const float cpuMs = a_transition ? kMaterialCopyCpuMsTransition : kMaterialCopyCpuMs;
	backend.UpdateMaterials(materialCopyCS.get(), copies, cpuMs, globals::state->frameCount, a_transition);
}

bool RayTracing::GapFillConsumer()
{
	const auto& ssrt = globals::features::screenSpaceRayTracing;
	const auto& cubemaps = globals::features::dynamicCubemaps;
	return ssrt.loaded && ssrt.settings.EnableSpecular && ssrt.settings.UseDynamicCubemapsAsFallbackSpecular && cubemaps.loaded && !ssrt.rtGapFillFailed;
}

float RayTracing::ReflectionDistanceLimit()
{
	// (48d) The SSR distance limit along the view axis (units; 0 = none): past it the composite never reads the specular result.
	const auto& ssrt = globals::features::screenSpaceRayTracing;
	if (!ssrt.loaded || !ssrt.settings.EnableSpecular || !ssrt.DistanceLimitOnChain(true))
		return 0.0f;
	return ssrt.DistanceLimitUnits();
}

void RayTracing::PrepareReflections(RayTracingRT::FrameInput& a_input)
{
	// (48d) In every trace path, after RTAO (their own list and fence). The rays go out only when the normal prep also writes their input
	// (PrepareDepthMask).
	reflectWantedThisFrame = false;
	a_input.reflectTags = false;
	a_input.materials = false;  // (48f)
	reflectSunRayThisFrame = false;  // (48g)
	try {
		PrepareReflectionsImpl(a_input);
	} catch (const std::exception& e) {
		reflectWantedThisFrame = false;
		a_input.reflectTags = false;
		a_input.materials = false;
		reflectOffReason = std::format("exception: {}", e.what());
		logger::warn("[RayTracing] RT reflections switched off: {}", reflectOffReason);
	}
}

void RayTracing::PrepareReflectionsImpl(RayTracingRT::FrameInput& a_input)
{
	if (!ReflectionsWanted())
		return;
	const std::uint32_t width = std::max(a_input.renderWidth, 1u), height = std::max(a_input.renderHeight, 1u);
	if (!backend.EnsureReflectTextures(width, height)) {
		if (!backend.ReflectFault().empty()) {
			reflectOffReason = backend.ReflectFault();
			logger::warn("[RayTracing] RT reflections switched off: {}", reflectOffReason);
		}
		return;
	}
	auto& c = reflectInput.constants;
	std::memcpy(c.invViewProj, a_input.constants.invViewProj, sizeof(c.invViewProj));
	std::copy_n(a_input.constants.renderSize, 4, c.renderSize);
	std::uint32_t flags = 0;
	const bool firstPerson = [] {
		auto* playerCamera = RE::PlayerCamera::GetSingleton();
		return playerCamera && playerCamera->IsInFirstPerson();
	}();
	if (!skinDraws.empty() && settings.ReflectionsCharacters) {  // (53f) "Characters in Reflections"
		flags |= kReflectTraceCharacters;
		if (firstPerson)
			flags |= kReflectTraceFirstPerson;
	}
	if (firstPerson && !settings.ReflectionsShowYourself)
		flags |= kReflectTraceNoPlayer;  // (53f) "Show Yourself (first person)" off
	if (!settings.ReflectionsLeavesSeeThrough)
		flags |= kReflectTraceLeavesSolid;  // (53f)
	if (scene.Terrain() && scene.GetStats().terrainBuilt > 0)
		flags |= kReflectTraceTerrain;
	if (settings.ReflectionsRoughSolid)
		flags |= kReflectTraceRoughSolid;  // (48d)
	flags |= (NewRayStart() ? kReflectTraceRayStart : 0u) | (NewCharacterTable() ? kReflectTraceCharTable : 0u) | (ActorMarks() ? kReflectTraceActorMarks : 0u);  // (R1 / R2)
	if (NewRayStart() && settings.NewRuleOneStart) {
		flags |= kReflectTraceOneStart;  // (A2) One Start in Every Pass
		if (backend.ReflectRulesAvailable())
			oneStartReflectFrame = globals::state->frameCount;  // the new-rules reflection kernel reads it this frame
	}
	// (53f) Water mirror rays: last frame's water height prep (after last frame's water draws) is this frame's input; with no prep last frame
	// (no water drawn, or the texture just made) the water class stays off (a stale height is never traced).
	reflWaterTraced = false;
	reflWaterCamZ = a_input.cameraZ;
	std::memcpy(reflWaterInvViewProj, a_input.constants.invViewProj, sizeof(reflWaterInvViewProj));
	reflWaterWidth = width;
	reflWaterHeight = height;
	if (ReflectWaterWanted() && backend.EnsureReflectWaterTexture(width, height)) {
		const std::uint32_t frame = globals::state->frameCount;
		// The stride: the water SSR image reads every (render / SSR width)-th pixel (iReflectionResolutionDivider); Half Resolution doubles it.
		std::uint32_t stride = 1;
		if (waterSSRWidth > 0 && waterSSRFrame != UINT32_MAX && frame - waterSSRFrame < 120u)
			stride = std::clamp(static_cast<std::uint32_t>(std::lround(static_cast<double>(width) / waterSSRWidth)), 1u, 2u);
		if (settings.ReflectionsWaterHalf)
			stride *= 2;
		reflWaterStride = stride;
		if (reflWaterValid && reflWaterPrepFrame != UINT32_MAX && frame - reflWaterPrepFrame == 1u) {
			flags |= kReflectTraceWater | (stride << 8);
			if (settings.ReflectionsWaterFill)
				flags |= kReflectTraceWaterFill;  // (53j)
			reflWaterTraced = true;
		}
	}
	c.params[0] = static_cast<float>(frameIndex % 1024);
	std::memcpy(&c.params[1], &flags, sizeof(float));
	c.params[2] = kReflectMaxRayLength;
	c.params[3] = static_cast<float>(a_input.cameraZ);  // (53f) water heights are absolute world z
	c.bias[0] = kRayBiasConstant;
	c.bias[1] = kRayBiasPerUnit;
	c.bias[2] = kCharacterSelfShadowOffset;
	c.bias[3] = 0.0f;
	// (53k) Max Distance (land / water; at 8192 / 16384 = 53j's ranges: the flag stays off), Rough Rays: Leaves Solid from 0.25, Lamps Only on
	// Smooth Surfaces.
	{
		const auto land = static_cast<std::uint32_t>(std::clamp(settings.ReflectionsMaxDistance, 500.0f, 16384.0f));
		const auto waterLimit = static_cast<std::uint32_t>(std::clamp(settings.ReflectionsWaterMaxDistance, 1000.0f, 32768.0f));
		if (land < static_cast<std::uint32_t>(kReflectMaxRayLength) || waterLimit < static_cast<std::uint32_t>(2.0f * kReflectMaxRayLength)) {
			const std::uint32_t packed = std::min(land, 65535u) | (std::min(waterLimit, 65535u) << 16);
			std::memcpy(&c.bias[3], &packed, sizeof(float));
			flags |= kReflectTraceRangeLimit;
		}
		if (settings.ReflectionsRoughLeavesSolid25)
			flags |= kReflectTraceRoughSolid25;
		if (settings.ReflectionsLampsSmoothOnly)
			flags |= kReflectTraceLampsSmooth;
		// (53o) Shading Matches Screen: the leaf cards' alpha-tested sun ray, the instances' vertex colour into the record.
		if (MatchOn(settings.ReflectionsMatchFoliage))
			flags |= kReflectTraceSunAlpha;
		if (MatchOn(settings.ReflectionsMatchVertexColor))
			flags |= kReflectTraceVertexColor;
		if (MatchOn(settings.ReflectionsMatchCharNormal))
			flags |= kReflectTraceCharNormal;  // (53p)
		if (MatchOn(settings.ReflectionsMatchSunLeaves))
			flags |= kReflectTraceSunAlphaAll;  // (53p)
		std::memcpy(&c.params[1], &flags, sizeof(float));
	}
	std::copy_n(a_input.constants.spheres, 8, c.spheres);
	reflectInput.alpha = backend.AOAlphaAvailable();
	a_input.reflectTags = true;
	// (48f) Capture Materials: the surface record (sized like the hit record) and the per-instance table with this frame's TLAS.
	a_input.materials = MaterialsWanted() && backend.MaterialsEnabled() && backend.EnsureReflectSurfaceTextures(width, height);
	// (48g) The sun visibility ray of the material variant (sun path only: interiors and the sun-off path have no sun trace), and the shading
	// pass's output, made with the surface record (enable time / a resize).
	// (53h) Shadows for Off-screen Hits: in Interior Sun cells the same ray with the interior's sun (RunInteriorFrame noted its direction).
	const bool interiorSun = !a_input.sun && reflectInteriorSun && settings.ReflectionsOffscreenShadows;
	const float* toSun = interiorSun ? reflectInteriorToSun : a_input.constants.toSun;
	const float sunLength = std::sqrt(toSun[0] * toSun[0] + toSun[1] * toSun[1] + toSun[2] * toSun[2]);
	const bool sunRay = a_input.materials && (a_input.sun || interiorSun) && settings.ReflectionsSunRay && sunLength > 0.5f;
	for (int a = 0; a < 3; ++a)
		c.sun[a] = sunLength > 1e-6f ? toSun[a] / sunLength : 0.0f;
	c.sun[3] = sunRay ? 1.0f : 0.0f;
	reflectSunRayThisFrame = sunRay;
	// (53h) The strongest lamp's shadow ray (material variant, with Material Hits: Lamps): the lamp list for t9 and the flag.
	reflectLampRayThisFrame = false;
	reflectInput.lampWords = nullptr;
	reflectInput.lampWordCount = 0;
	if (a_input.materials && settings.ReflectionsOffscreenShadows && settings.ReflectionsShadeLights && BuildReflectLamps(a_input, sunLength > 0.5f ? 1.0f : 0.0f)) {
		flags |= kReflectTraceLampRay | (settings.ReflectionsLampsNearest16 ? kReflectTraceLampNear : 0u);  // (53k) + the reach bound entry
		std::memcpy(&c.params[1], &flags, sizeof(float));
		reflectInput.lampWords = reflectLampWords.data();
		reflectInput.lampWordCount = static_cast<std::uint32_t>(reflectLampWords.size());
		reflectLampRayThisFrame = true;
	}
	if (a_input.materials && ShadeWanted())
		EnsureShadeResources(width, height);
	reflectWantedThisFrame = true;
	// (53k) One Frame Late: the camera this record is traced with (next frame reprojects it).
	reflectRecordCam.valid = ReflectLandWanted();
	reflectRecordCam.frame = globals::state->frameCount;
	reflectRecordCam.width = width;
	reflectRecordCam.height = height;
	std::memcpy(reflectRecordCam.invViewProj, a_input.constants.invViewProj, sizeof(reflectRecordCam.invViewProj));
	std::memcpy(reflectRecordCam.viewProj, &UpscalingCamera::GetDepthCamera().frameBuffer->GetCameraViewProj(0), sizeof(reflectRecordCam.viewProj));  // (54r F5) paired with invViewProj
	reflectRecordCam.camera[0] = a_input.cameraX;
	reflectRecordCam.camera[1] = a_input.cameraY;
	reflectRecordCam.camera[2] = a_input.cameraZ;
}

bool RayTracing::PollAsyncShader(Util::AsyncComputeShader& a_async, winrt::com_ptr<ID3D11ComputeShader>& a_shader, const wchar_t* a_path,
	const std::vector<std::pair<std::string, std::string>>& a_defines, std::string_view a_label, bool& a_failed)
{
	// (48e) Never blocks (Request is a no-op while the job exists).
	a_failed = false;
	// (A2) A depth-normal twin (AONormalPrepCS RT_REFLECT): its new-path variant when Visibility Rules New was latched at launch.
	auto defines = a_defines;
	globals::features::rayTracing.A2NewPathDefines(a_path, defines);  // (static helper: the one RayTracing instance)
	a_async.Request(a_path, defines, a_label);
	switch (a_async.GetStatus()) {
	case Util::AsyncComputeShader::Status::Ready:
		a_shader.copy_from(a_async.Poll());
		return a_shader != nullptr;
	case Util::AsyncComputeShader::Status::Failed:
		a_failed = true;
		return false;
	default:
		return false;
	}
}

void RayTracing::PrewarmReflectionShaders()
{
	// (48e) Started as soon as RT Reflections is not Off (main menu, loading screens, play): the first frame that needs them finds them
	// ready instead of compiling them on the render thread. Each request is a no-op once its job exists.
	if (!RtWanted() || settings.ReflectionsMode == 0)
		return;
	if (!aoNormalReflectCS && reflectOffReason.empty()) {
		bool failed = false;
		PollAsyncShader(aoNormalReflectAsync, aoNormalReflectCS, L"Data\\Shaders\\RayTracing\\AONormalPrepCS.hlsl", AONormalReflectDefines(),
			"Ray Tracing AONormalPrepCS (RT_REFLECT)", failed);
	}
	if (LandFillMode())  // (53p) + Mirrors
		globals::features::screenSpaceRayTracing.PrewarmRTGapFill();
	// (53k) The water height variant (was a synchronous compile on the first water frame) and One Frame Late's reprojection.
	if (settings.ReflectionsWater && !waterPrepReflectCS && !waterPrepReflectFailed) {
		bool failed = false;
		PollAsyncShader(waterPrepReflectAsync, waterPrepReflectCS, L"Data\\Shaders\\RayTracing\\WaterPrepCS.hlsl", { { "RT_REFLECT_WATER", "" } },
			"Ray Tracing WaterPrepCS (RT_REFLECT_WATER)", failed);
		if (failed)
			waterPrepReflectFailed = true;
	}
	// (stage C) The build for the current History Reset switch (HR_ONE_RULE while it is on; both builds are made at the game start).
	const bool oneRule = Util::ViewHistory::Enabled();
	if (settings.ReflectionsMode == 2 && settings.ReflectionsOneFrameLate && !(oneRule ? reflectReprojectOneCS : reflectReprojectCS)) {
		bool failed = false;
		if (oneRule)
			PollAsyncShader(reflectReprojectOneAsync, reflectReprojectOneCS, L"Data\\Shaders\\RayTracing\\ReflectReprojectCS.hlsl", { { "HR_ONE_RULE", "" } },
				"Ray Tracing ReflectReprojectCS (HR_ONE_RULE)", failed);
		else
			PollAsyncShader(reflectReprojectAsync, reflectReprojectCS, L"Data\\Shaders\\RayTracing\\ReflectReprojectCS.hlsl", {}, "Ray Tracing ReflectReprojectCS", failed);
	}
	// (48g) The shading pass (Gap Fill + Capture Materials + Off-screen Hit Color: Material), in the background as well.
	if ((settings.ReflectionsMode >= 2 && settings.ReflectionsMode <= 4) && settings.ReflectionsMaterials && settings.ReflectionsOffscreenColor == 1 && !reflectShadeCS && !reflectShadeFailed) {
		bool failed = false;
		PollAsyncShader(reflectShadeAsync, reflectShadeCS, L"Data\\Shaders\\RayTracing\\ReflectShadeCS.hlsl", {}, "Ray Tracing ReflectShadeCS", failed);
		if (failed)
			reflectShadeFailed = true;
	}
}

void RayTracing::DrawReflectionDebugViews()
{
	// (48d) Right before the SSRT specular pass: the reflection list's wait (third fence), then the hit type / distance / confidence view.
	// The "RT Reflection Use" view is written by the ray march itself (AcquireReflectionGapFill).
	if (!reflectThisFrame || reflectDebugView == ReflectDebugView::Off || reflectDebugView == ReflectDebugView::Use || reflectDebugView == ReflectDebugView::ShadeVsScreen ||
		reflectDebugView == ReflectDebugView::Owner)  // (53p) drawn by DrawReflectionOwnerOverlay
		return;
	try {
		auto* timers = Util::GpuPassTimers::GetSingleton();
		timers->Begin(Util::GpuBucket::RayTracingReflectSync);
		backend.WaitForReflections();
		timers->End(Util::GpuBucket::RayTracingReflectSync);
		DrawReflectionDebug();
	} catch (const std::exception& e) {
		logger::warn("[RayTracing] Reflection debug view failed: {}", e.what());
		reflectDebugView = ReflectDebugView::Off;
	}
}

bool RayTracing::AcquireReflectionGapFill(std::uint32_t a_width, std::uint32_t a_height, ReflectionGapFill& o_fill, ID3D11ShaderResourceView* a_screenColor,
	ID3D11ShaderResourceView* a_depth)
{
	// (48d) Only this frame's record, at the ray march's size; anything else (not traced, first frame after a resize / load, Trace Only,
	// Off, a failure) leaves the ray march on its old path.
	o_fill = {};
	// (53k) Reflections One Frame Late: last frame's record, reprojected at this frame's start (ReprojectLateRecord), at this size: no wait.
	// Otherwise (off, a camera cut, a resize, no record last frame) this frame's record as 53j.
	const bool late = settings.ReflectionsOneFrameLate && lateValidThisFrame && lateWidth == a_width && lateHeight == a_height && settings.ReflectionsMode == 2 &&
	                  RtWanted() && !backend.HasFailed();
	if (!late) {
		if (!LandFillMode() || !reflectThisFrame || !RtWanted() || !backend.ReflectDirSRV() || !backend.ReflectOutSRV())
			return false;
		if (backend.ReflectWidth() != a_width || backend.ReflectHeight() != a_height)
			return false;
		if (static_cast<std::uint32_t>(reflectInput.constants.renderSize[0]) != a_width || static_cast<std::uint32_t>(reflectInput.constants.renderSize[1]) != a_height)
			return false;
		auto* timers = Util::GpuPassTimers::GetSingleton();
		timers->Begin(Util::GpuBucket::RayTracingReflectSync);
		backend.WaitForReflections();  // no-op when a debug view already took it
		timers->End(Util::GpuBucket::RayTracingReflectSync);
		if (backend.HasFailed())
			return false;
		ScheduleDone(Schedule::Step::kReflect);  // (S3.3 C2)
	}
	lateUsedThisFrame = late;
	const RecordViews record = late ? LateRecordViews() : CurrentRecordViews();
	o_fill.hit = record.out;
	o_fill.dir = record.dir;
	o_fill.depthMask = backend.DepthMaskSRV();  // (U1-3) the band resolve's marks for a record without an answer
	o_fill.marks = ActorMarks();
	if (reflectDebugView == ReflectDebugView::Use && EnsureDebugColor() && debugColorUAV) {
		o_fill.debug = debugColorUAV.get();
		o_fill.flags |= kGapFillDebug;
		reflectDebugDrawn = true;
	}
	if (settings.ReflectionsBeyondSSR)
		o_fill.flags |= kGapFillBeyond;
	if (settings.ReflectionsLobeCheck)
		o_fill.flags |= kGapFillLobe;
	if (settings.ReflectionsCubemapMatch)
		o_fill.flags |= kGapFillMatch;
	if (settings.ReflectionsHitDistance)
		o_fill.flags |= kGapFillHitDistance;
	if (settings.ReflectionsCubemapWarmUp)
		o_fill.flags |= kGapFillWarmUp;  // (48e)
	if (settings.ReflectionsRememberColor)
		o_fill.flags |= kGapFillRemember;  // (53o) Use Remembered Screen Colour (acts only with Cubemap Match and the material colour)
	// (53f) The RT weight's roughness ramp (the prep's selection ramp; Full Roughness Range: g = 1) and the band resolve.
	{
		const float start = EffectiveRoughStart();  // (53k) RT Reflection Roughness Limit
		o_fill.roughStart = settings.ReflectionsFullRange ? 2.0f : start;
		o_fill.roughEnd = settings.ReflectionsFullRange ? 3.0f : std::max(EffectiveRoughEnd(), start + 0.05f);
		// (53p) Mirrors: the mirror ramp; the RT colour owns it (unless Screen First (old)); no miss mask, no band resolve, no RT Smoothing (every
		// pixel of the ramp traced its own mirror ray).
		const bool mirrors = MirrorsMode();
		if (mirrors) {
			o_fill.roughStart = MirrorStart();
			o_fill.roughEnd = MirrorEnd();
			if (!settings.ReflectionsMirrorScreenFirst)
				o_fill.flags |= kGapFillMirrorOwn | kGapFillStrict;
		}
		if (!mirrors && settings.ReflectionsTraceMissed && EnsureMissMask(a_width, a_height)) {
			o_fill.missMask = missMask.uav.get();
			o_fill.flags |= kGapFillMissMask;
		}
		o_fill.resolve = (settings.ReflectionsBandResolve ? kGapFillResolveOn : 0u) |
		                 (settings.ReflectionsFireflyClamp ? kGapFillResolveFirefly : 0u) |  // (53h)
		                 (settings.ReflectionsSmoothing ? kGapFillResolveSmooth : 0u) |
		                 (settings.ReflectionsStableHitDistance ? kGapFillResolveStableDist : 0u);
		if (mirrors)
			o_fill.resolve &= ~(kGapFillResolveOn | kGapFillResolveSmooth);  // (53p)
	}
	// (48g) Off-screen Hit Color: the switch fades over ~0.4 s (no pop either way); the shading pass runs while it is above 0 (or for the
	// "RT Shading vs Screen" view) and the ray march blends the shaded colours in by their availability x this fade.
	UpdateShadeFade();
	if (ShadeWanted() && backend.ReflectMaterialLastFrame() && ShadeReflections(a_width, a_height, a_screenColor, a_depth, false, late ? &record : nullptr)) {
		ScheduleDone(Schedule::Step::kReflectShade);  // (S3.3 C2)
		o_fill.shade = shadeSRV.get();
		o_fill.shadeScale = OffscreenBrightness();  // (53h) x Automatic Brightness
		if (shadeFade > 0.0f) {
			o_fill.flags |= kGapFillMaterial;
			if (settings.ReflectionsPreferBrightCubemap)
				o_fill.flags |= kGapFillPreferBright;  // (48h)
		}
	}
	reflectGapFillUsed = true;
	ScheduleConsumer(Schedule::Consumer::kSsrtSpecular);  // (S3.3 C2) the SSRT specular ray march reads them next
	return true;
}

void RayTracing::UpdateShadeFade()
{
	// (48g) moved here in 53f: the Off-screen Hit Color fade, advanced once a frame by whichever consumer comes first.
	const std::uint32_t frame = globals::state->frameCount;
	if (shadeFadeFrame == frame)
		return;
	shadeFadeFrame = frame;
	const std::int64_t now = Qpc();
	const double dtMs = shadeFadeQpc != 0 ? std::clamp(static_cast<double>(now - shadeFadeQpc) * QpcMs(), 0.0, 100.0) : 0.0;
	shadeFadeQpc = now;
	const float target = settings.ReflectionsOffscreenColor == 1 && MaterialsWanted() ? 1.0f : 0.0f;
	const float step = static_cast<float>(dtMs / kShadeFadeMs);
	shadeFade = target > shadeFade ? std::min(target, shadeFade + step) : std::max(target, shadeFade - step);
	UpdateAutoBrightness();  // (53h) once a frame as well
}

float RayTracing::UpdateAutoBrightness()
{
	// (53h) "Automatic Brightness": Off-screen Hit Brightness x clamp(1 / the measured shading / screen ratio, 0.5, 2). The ratio is measured
	// before the slider and this factor (ReflectShadeCS's stats), so there is no feedback loop. Used only while the 2 s average rests on
	// >= 1000 compared pixels; 5 s without samples: back to 1. Eased with a 1 s time constant (the ratio is already a 2 s average). A new
	// interior cell or worldspace (not every exterior cell border) starts afresh at 1, the ratio's average too.
	const std::int64_t now = Qpc();
	const double dt = autoBrightnessQpc != 0 ? std::clamp(static_cast<double>(now - autoBrightnessQpc) * QpcMs() / 1000.0, 0.0, 0.5) : 0.0;
	autoBrightnessQpc = now;
	const void* place = nullptr;
	if (auto* tes = RE::TES::GetSingleton(); tes && tes->interiorCell)
		place = tes->interiorCell;
	else if (auto* player = RE::PlayerCharacter::GetSingleton(); player)
		place = player->GetWorldspace();
	if (place != autoBrightnessCell) {
		autoBrightnessCell = place;
		autoBrightness = 1.0f;
		shadeSmoothValid = false;
		shadeRatioSmoothed = -1.0f;
		return autoBrightness;
	}
	if (!settings.ReflectionsAutoBrightness) {
		autoBrightness = 1.0f;
		return autoBrightness;
	}
	const bool recent = shadeSmoothQpc != 0 && static_cast<double>(now - shadeSmoothQpc) * QpcMs() / 1000.0 < kAutoBrightnessIdleS;
	const bool usable = shadeSmoothValid && recent && shadeRatioSmoothed > 0.0f && shadeSmoothPixels >= 1000.0;
	const float target = usable ? std::clamp(1.0f / shadeRatioSmoothed, 0.5f, 2.0f) : 1.0f;
	autoBrightness += (target - autoBrightness) * static_cast<float>(1.0 - std::exp(-dt / 1.0));
	if (!std::isfinite(autoBrightness))
		autoBrightness = 1.0f;
	autoBrightness = std::clamp(autoBrightness, 0.5f, 2.0f);
	return autoBrightness;
}

float RayTracing::OffscreenBrightness() const
{
	// (53h) The slider (a trim now) x the automatic factor (1 with Automatic Brightness off).
	return std::clamp(settings.ReflectionsOffscreenBrightness, 0.25f, 4.0f) * (settings.ReflectionsAutoBrightness ? autoBrightness : 1.0f);
}

RayTracing::LampGridInfo RayTracing::BuildLampGrid(const std::vector<LampSphere>& a_lamps, std::vector<std::uint32_t>& io_words)
{
	// (53k) Lamps in Reflections: Nearest 16 Only. A uniform grid over every lamp's radius sphere (camera-relative), at most 16 x 16 x 8 cells of
	// at least 128 units; each cell lists the lamps whose sphere touches its box (in list order) -- at most kReflectNearLamps: past that the
	// ones with the most light at the cell's centre (luminance / distance^2), counted as overflow. Appended to io_words (uint4-aligned):
	// G0 (origin xyz, cell size as floats), G1 (cells x, y, z, total), the cell words (first << 8 | count; 4 per uint4), the indices (4 per uint4).
	// A hit outside the grid touches no sphere; inside, its cell holds every lamp with light there (unless the cell overflowed).
	LampGridInfo info{};
	while (io_words.size() % 4)
		io_words.push_back(0u);
	auto putF = [&](float a_value) {
		std::uint32_t bits;
		std::memcpy(&bits, &a_value, sizeof(bits));
		io_words.push_back(bits);
	};
	double lo[3] = { 1e30, 1e30, 1e30 }, hi[3] = { -1e30, -1e30, -1e30 };
	for (const auto& l : a_lamps) {
		if (!(l.r > 0.0f) || !std::isfinite(l.r) || !std::isfinite(l.x) || !std::isfinite(l.y) || !std::isfinite(l.z))
			continue;
		const double c[3] = { l.x, l.y, l.z };
		for (int a = 0; a < 3; ++a) {
			lo[a] = std::min(lo[a], c[a] - l.r * 1.001 - 1.0);
			hi[a] = std::max(hi[a], c[a] + l.r * 1.001 + 1.0);
		}
	}
	std::uint32_t dims[3] = { 0, 0, 0 };
	double cell = 128.0;
	if (lo[0] < hi[0]) {
		cell = std::max({ (hi[0] - lo[0]) / 16.0, (hi[1] - lo[1]) / 16.0, (hi[2] - lo[2]) / 8.0, 128.0 });
		for (int a = 0; a < 3; ++a)
			dims[a] = std::clamp(static_cast<std::uint32_t>(std::ceil((hi[a] - lo[a]) / cell)), 1u, a == 2 ? 8u : 16u);
	} else {
		lo[0] = lo[1] = lo[2] = 0.0;
	}
	const std::uint32_t cells = dims[0] * dims[1] * dims[2];
	putF(static_cast<float>(lo[0]));
	putF(static_cast<float>(lo[1]));
	putF(static_cast<float>(lo[2]));
	putF(static_cast<float>(cell));
	io_words.push_back(dims[0]);
	io_words.push_back(dims[1]);
	io_words.push_back(dims[2]);
	io_words.push_back(cells);
	std::vector<std::vector<std::uint32_t>> lists(cells);
	for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(a_lamps.size()); ++i) {
		const auto& l = a_lamps[i];
		if (!(l.r > 0.0f) || !std::isfinite(l.r) || cells == 0)
			continue;
		const double c[3] = { l.x, l.y, l.z };
		std::uint32_t c0[3], c1[3];
		for (int a = 0; a < 3; ++a) {
			c0[a] = static_cast<std::uint32_t>(std::clamp(std::floor((c[a] - l.r * 1.001 - 1.0 - lo[a]) / cell), 0.0, static_cast<double>(dims[a] - 1)));
			c1[a] = static_cast<std::uint32_t>(std::clamp(std::floor((c[a] + l.r * 1.001 + 1.0 - lo[a]) / cell), 0.0, static_cast<double>(dims[a] - 1)));
		}
		const double r2 = (static_cast<double>(l.r) * 1.001 + 1.0) * (static_cast<double>(l.r) * 1.001 + 1.0);
		for (std::uint32_t z = c0[2]; z <= c1[2]; ++z)
			for (std::uint32_t y = c0[1]; y <= c1[1]; ++y)
				for (std::uint32_t x = c0[0]; x <= c1[0]; ++x) {
					// The sphere touches the cell's box (closest point within the radius).
					const std::uint32_t xyz[3] = { x, y, z };
					double d2 = 0.0;
					for (int a = 0; a < 3; ++a) {
						const double b0 = lo[a] + xyz[a] * cell, b1 = b0 + cell;
						const double q = std::clamp(c[a], b0, b1) - c[a];
						d2 += q * q;
					}
					if (d2 <= r2)
						lists[(static_cast<std::size_t>(z) * dims[1] + y) * dims[0] + x].push_back(i);
				}
	}
	std::vector<std::uint32_t> indices;
	const std::size_t cellsAt = io_words.size();
	io_words.resize(cellsAt + ((cells + 3) / 4) * 4, 0u);
	for (std::uint32_t k = 0; k < cells; ++k) {
		auto& list = lists[k];
		if (list.size() > kReflectNearLamps) {
			// Overflow: the lamps with the most light at the cell's centre, back in list order.
			const std::uint32_t z = k / (dims[0] * dims[1]), y = (k / dims[0]) % dims[1], x = k % dims[0];
			const double centre[3] = { lo[0] + (x + 0.5) * cell, lo[1] + (y + 0.5) * cell, lo[2] + (z + 0.5) * cell };
			auto weight = [&](std::uint32_t a_i) {
				const auto& l = a_lamps[a_i];
				const double dx = l.x - centre[0], dy = l.y - centre[1], dz = l.z - centre[2];
				return static_cast<double>(l.lum) / std::max(dx * dx + dy * dy + dz * dz, 1.0);
			};
			std::nth_element(list.begin(), list.begin() + kReflectNearLamps, list.end(), [&](std::uint32_t a, std::uint32_t b) { return weight(a) > weight(b); });
			list.resize(kReflectNearLamps);
			std::sort(list.begin(), list.end());
			++info.overflowCells;
		}
		info.maxPerCell = std::max<std::uint32_t>(info.maxPerCell, static_cast<std::uint32_t>(list.size()));
		io_words[cellsAt + k] = (static_cast<std::uint32_t>(indices.size()) << 8) | static_cast<std::uint32_t>(list.size());
		indices.insert(indices.end(), list.begin(), list.end());
	}
	io_words.insert(io_words.end(), indices.begin(), indices.end());
	while (io_words.size() % 4)
		io_words.push_back(0u);
	info.cells = cells;
	info.cellSize = static_cast<float>(cell);
	return info;
}

bool RayTracing::BuildReflectLamps(const RayTracingRT::FrameInput& a_input, float a_sunPresent)
{
	// (53h) Shadows for Off-screen Hits: Light Limit Fix's last uploaded lights (the list ReflectShadeCS shades with), relative to this trace's
	// camera, the kMaxLamps nearest by (distance - radius); header = (count, gate share, sun raw luminance, ambient raw luminance). The gate
	// is a rough "does this lamp carry a real part of the hit's light" test in the game's raw colour units (exterior rain: the sky light and
	// the sun dominate most hits, so few rays go out).
	static constexpr std::uint32_t kMaxLamps = 128;
	static constexpr float kGateShare = 0.25f;
	reflectLampCount = 0;
	auto& llf = globals::features::lightLimitFix;
	if (!llf.loaded || llf.lastLights.empty())
		return false;
	const double offset[3] = { static_cast<double>(llf.lastLightsEye.x) - a_input.cameraX, static_cast<double>(llf.lastLightsEye.y) - a_input.cameraY,
		static_cast<double>(llf.lastLightsEye.z) - a_input.cameraZ };
	struct Pick
	{
		float key;
		std::uint32_t index;
	};
	std::vector<Pick> picks;
	picks.reserve(llf.lastLights.size());
	for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(llf.lastLights.size()); ++i) {
		const auto& l = llf.lastLights[i];
		const std::uint32_t flags = static_cast<std::uint32_t>(l.lightFlags.underlying());
		if ((flags & static_cast<std::uint32_t>(LightLimitFix::LightFlags::Disabled)) || !(l.radius > 1e-3f) || !std::isfinite(l.radius))
			continue;
		const double x = l.positionWS[0].data.x + offset[0], y = l.positionWS[0].data.y + offset[1], z = l.positionWS[0].data.z + offset[2];
		const double d = std::sqrt(x * x + y * y + z * z);
		if (!std::isfinite(d))
			continue;
		picks.push_back({ static_cast<float>(d - l.radius), i });
	}
	reflectLampAll = static_cast<std::uint32_t>(picks.size());
	reflectLampReach = 0.0f;
	if (picks.empty())
		return false;
	// (53k) Lamps in Reflections: Nearest 16 Only keeps 53j's list (the lamp grid appended below limits each hit to the lamps that reach it).
	const bool nearOnly = settings.ReflectionsLampsNearest16;
	if (picks.size() > kMaxLamps) {
		std::nth_element(picks.begin(), picks.begin() + kMaxLamps, picks.end(), [](const Pick& a, const Pick& b) { return a.key < b.key; });
		picks.resize(kMaxLamps);
	}
	float sunRaw = 0.0f, ambientRaw = 0.0f;
	{
		auto* accumulator = *globals::game::currentAccumulator.get();
		auto* shadowSceneNode = accumulator ? accumulator->GetRuntimeData().activeShadowSceneNode : nullptr;
		auto* sunLight = shadowSceneNode && shadowSceneNode->GetRuntimeData().sunLight ? skyrim_cast<RE::NiDirectionalLight*>(shadowSceneNode->GetRuntimeData().sunLight->light.get()) : nullptr;
		if (sunLight && a_sunPresent > 0.0f) {
			const auto& data = sunLight->GetLightRuntimeData();
			sunRaw = (0.2125f * data.diffuse.red + 0.7154f * data.diffuse.green + 0.0721f * data.diffuse.blue) * data.fade;
		}
		if (auto* smState = globals::game::smState) {
			const auto& t = smState->directionalAmbientTransform.translate;  // the ambient's average over the sphere
			ambientRaw = 0.2125f * t.x + 0.7154f * t.y + 0.0721f * t.z;
		}
		if (!std::isfinite(sunRaw) || sunRaw < 0.0f)
			sunRaw = 0.0f;
		if (!std::isfinite(ambientRaw) || ambientRaw < 0.0f)
			ambientRaw = 0.0f;
	}
	const std::uint32_t count = static_cast<std::uint32_t>(picks.size());
	reflectLampWords.assign(4 + count * 12, 0u);
	auto put = [&](std::size_t a_at, float a_value) { std::memcpy(&reflectLampWords[a_at], &a_value, sizeof(float)); };
	reflectLampWords[0] = count;
	put(1, kGateShare);
	put(2, sunRaw);
	put(3, ambientRaw);
	for (std::uint32_t k = 0; k < count; ++k) {
		const auto& l = llf.lastLights[picks[k].index];
		const std::size_t at = 4 + static_cast<std::size_t>(k) * 12;
		put(at + 0, static_cast<float>(l.positionWS[0].data.x + offset[0]));
		put(at + 1, static_cast<float>(l.positionWS[0].data.y + offset[1]));
		put(at + 2, static_cast<float>(l.positionWS[0].data.z + offset[2]));
		put(at + 3, l.radius);
		put(at + 4, (0.2125f * l.color.x + 0.7154f * l.color.y + 0.0721f * l.color.z) * l.fade);
		put(at + 5, l.invRadius);
		put(at + 6, l.fadeZone);
		put(at + 7, l.sizeBias);
		reflectLampWords[at + 8] = static_cast<std::uint32_t>(l.lightFlags.underlying());
	}
	if (nearOnly) {
		// (53k) The lamp grid (TraceReflectCS kFlagLampNear): the listed lamps' radius spheres, camera-relative.
		std::vector<LampSphere> spheres(count);
		for (std::uint32_t k = 0; k < count; ++k) {
			const auto& l = llf.lastLights[picks[k].index];
			spheres[k] = { static_cast<float>(l.positionWS[0].data.x + offset[0]), static_cast<float>(l.positionWS[0].data.y + offset[1]),
				static_cast<float>(l.positionWS[0].data.z + offset[2]), l.radius, (0.2125f * l.color.x + 0.7154f * l.color.y + 0.0721f * l.color.z) * l.fade };
		}
		const auto grid = BuildLampGrid(spheres, reflectLampWords);
		reflectLampReach = grid.cellSize;
		reflectLampGridCells = grid.cells;
		reflectLampGridMax = grid.maxPerCell;
		reflectLampGridOverflow = grid.overflowCells;
	}
	reflectLampCount = count;
	return true;
}

bool RayTracing::AcquireWaterReflections(ID3D11DeviceContext* a_context, std::uint32_t a_ssrWidth, WaterReflectionRT& o_rt, ID3D11ShaderResourceView* a_screenColor)
{
	// (53f) The engine's water SSR draw. Records the SSR image width (the next frame's water stride); with this frame's water rays traced
	// and RT Reflections = Gap Fill: the GPU wait for the reflection list, the material colours (ReflectShadeCS, unless the land Gap Fill
	// already ran it this frame) and layer (1)'s inputs.
	(void)a_context;
	o_rt = {};
	const std::uint32_t frame = globals::state->frameCount;
	if (a_ssrWidth > 0) {
		waterSSRWidth = a_ssrWidth;
		waterSSRFrame = frame;
	}
	try {
		if (!(settings.ReflectionsMode >= 2 && settings.ReflectionsMode <= 4) || !reflWaterTraced || !reflectThisFrame || !RtWanted() || !ReflectWaterWanted() || !backend.ReflectOutSRV())
			return false;
		const std::uint32_t width = backend.ReflectWidth(), height = backend.ReflectHeight();
		if (width == 0 || height == 0 || width > 0xFFFFu || height > 0xFFFFu)
			return false;
		auto* timers = Util::GpuPassTimers::GetSingleton();
		timers->Begin(Util::GpuBucket::RayTracingReflectSync);
		backend.WaitForReflections();  // no-op when the land Gap Fill / a debug view / the water prep already took it
		timers->End(Util::GpuBucket::RayTracingReflectSync);
		if (backend.HasFailed())
			return false;
		UpdateShadeFade();
		bool shaded = shadeFrame == frame && shadeThisFrame && !lateUsedThisFrame;  // (53k) One Frame Late: the land shaded last frame's record
		if (!shaded && ShadeWanted() && backend.ReflectMaterialLastFrame()) {
			auto& main = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
			// (53o) With the draw's ColorTex (the colour the water shows on screen): the water records' brightness comparison (readout by
			// class, not Automatic Brightness: that stays the land dispatch's, as 53n) and the RT Shading vs Screen view in Water Only.
			shadeStatsWaterDispatch = true;
			shaded = main.depthSRV && ShadeReflections(width, height, a_screenColor, main.depthSRV, true, nullptr, lateUsedThisFrame);
			shadeStatsWaterDispatch = false;
		}
		o_rt.record = backend.ReflectOutSRV();
		o_rt.shade = shaded && shadeFade > 0.0f ? shadeSRV.get() : nullptr;
		o_rt.packedSize = width | (height << 16);
		o_rt.flags = (settings.ReflectionsScreenFirst ? 1u : 0u) | (o_rt.shade ? 2u : 0u) | (std::clamp(reflWaterStride, 1u, 15u) << 8) |
		              (settings.ReflectionsFireflyClamp ? 4u : 0u) |  // (53h) WaterRT::kRTFirefly
		              (settings.ReflectionsWaterFill ? 8u : 0u) | (settings.ReflectionsWaterStrict ? 16u : 0u) |  // (53j) WaterRT::kRTFill / kRTStrict
		              (settings.ReflectionsWaterClean ? 32u : 0u);  // (53p) WaterRT::kRTClean "Water: One Clean Path"
		o_rt.brightness = OffscreenBrightness();  // (53h) x Automatic Brightness
		reflWaterUsedFrame = frame;
		return true;
	} catch (const std::exception& e) {
		logger::warn("[RayTracing] RT water reflections failed: {}", e.what());
		return false;
	}
}

std::string RayTracing::WaterReflectionsState() const
{
	// (53f) Why layer (1) does not run (empty = it runs). Menu paths checked against DrawReflectionsPage / the RT master header.
	if (!loaded)
		return "off - Ray Tracing is not loaded (F11 > Advanced > Disable at Boot: Ray Tracing)";
	if (!settings.Enabled)
		return "off - Ray Tracing master off (F11 > Ray Tracing > Ray Tracing > checkbox \"Ray Tracing\")";
	if (settings.ReflectionsMode == 0)
		return "off - F11 > Ray Tracing > Reflections > RT Reflections is Off";
	if (settings.ReflectionsMode == 1)
		return "off - Trace Only is ticked (F11 > Ray Tracing > Reflections > Diagnostics)";
	if (!settings.ReflectionsWater)
		return "off - F11 > Ray Tracing > Reflections > Water is unticked";
	if (!WaterReflections::ChainActive())
		return "off - needs F11 > Water > Water Effects > Water Reflections > Water Reflection Chain";
	{
		const auto& dc = globals::features::dynamicCubemaps;
		if (!dc.loaded)
			return "off - needs Dynamic Cubemaps (F11 > Advanced > Disable at Boot: Dynamic Cubemaps is ticked)";
		if (!dc.settings.EnabledSSR)
			return "off - needs F11 > Materials > Dynamic Cubemaps > Enable Screen Space Reflections";
	}
	if (!reflectOffReason.empty())
		return "off - switched off: " + reflectOffReason;
	if (!backend.IsReady())
		return "off - Ray Tracing is not running (see F11 > Ray Tracing > Ray Tracing, Status)";
	if (!backend.ReflectAvailable())
		return "off - the GPU driver did not accept the reflection ray query shader";
	const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
	if (reflWaterUsedFrame == UINT32_MAX || frame - reflWaterUsedFrame > 60u)
		return "waiting - no water rays in the last second (no water in view, a loading screen, or the frame after a resize)";
	return {};
}

bool RayTracing::ShadeWanted() const
{
	// (48g) Gap Fill with materials, and the Material colour selected (or still fading out), or the comparison view.
	if (!(settings.ReflectionsMode >= 2 && settings.ReflectionsMode <= 4) || !MaterialsWanted() || reflectShadeFailed)
		return false;
	return settings.ReflectionsOffscreenColor == 1 || shadeFade > 0.0f || reflectDebugView == ReflectDebugView::ShadeVsScreen;
}

bool RayTracing::EnsureShadeResources(std::uint32_t a_width, std::uint32_t a_height)
{
	// (48g) RGBA16F at render size (1440p 28 MB) + a 32-byte stats buffer and its staging ring: made with the surface record (enable time / a
	// resize), on the render thread; never per frame.
	if (shadeTexture && shadeWidth == a_width && shadeHeight == a_height)
		return true;
	ReleaseShadeResources();
	auto* device = globals::d3d::device;
	if (!device || a_width == 0 || a_height == 0)
		return false;
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = a_width;
	desc.Height = a_height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	HRESULT hr = device->CreateTexture2D(&desc, nullptr, shadeTexture.put());
	if (SUCCEEDED(hr))
		hr = device->CreateShaderResourceView(shadeTexture.get(), nullptr, shadeSRV.put());
	if (SUCCEEDED(hr))
		hr = device->CreateUnorderedAccessView(shadeTexture.get(), nullptr, shadeUAV.put());
	if (SUCCEEDED(hr)) {
		D3D11_BUFFER_DESC statsDesc{};
		statsDesc.ByteWidth = kShadeStatsWords * 4;  // (53o) 8 words (48g) + the class split and the sun check
		statsDesc.Usage = D3D11_USAGE_DEFAULT;
		statsDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
		statsDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
		hr = device->CreateBuffer(&statsDesc, nullptr, shadeStats.put());
		if (SUCCEEDED(hr)) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = DXGI_FORMAT_R32_TYPELESS;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
			uavDesc.Buffer.NumElements = kShadeStatsWords;
			uavDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
			hr = device->CreateUnorderedAccessView(shadeStats.get(), &uavDesc, shadeStatsUAV.put());
		}
		D3D11_BUFFER_DESC stagingDesc{};
		stagingDesc.ByteWidth = kShadeStatsWords * 4;
		stagingDesc.Usage = D3D11_USAGE_STAGING;
		stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		for (auto& staging : shadeStatsStaging)
			if (SUCCEEDED(hr))
				hr = device->CreateBuffer(&stagingDesc, nullptr, staging.put());
	}
	if (FAILED(hr)) {
		ReleaseShadeResources();
		reflectShadeFailed = true;
		logger::warn("[RayTracing] Reflection shading: could not create its textures (0x{:08X}); off-screen hits keep the cubemap colour",
			static_cast<std::uint32_t>(hr));
		return false;
	}
	Util::SetResourceName(shadeTexture.get(), "RayTracing ReflectShade");
	shadeWidth = a_width;
	shadeHeight = a_height;
	shadeStatsFrame.fill(0);
	shadeStatsWater.fill(0);  // (53o)
	logger::info("[RayTracing] Reflection shading: output {}x{} ({:.1f} MB)", a_width, a_height, static_cast<double>(a_width) * a_height * 8.0 / (1024.0 * 1024.0));
	return true;
}

void RayTracing::ReleaseShadeResources()
{
	shadeUAV = nullptr;
	shadeSRV = nullptr;
	shadeTexture = nullptr;
	shadeStatsUAV = nullptr;
	shadeStats = nullptr;
	for (auto& staging : shadeStatsStaging)
		staging = nullptr;
	shadeStatsFrame.fill(0);
	shadeStatsWater.fill(0);  // (53o)
	shadeWidth = shadeHeight = 0;
	shadeThisFrame = false;
	ReleaseMissMask();  // (53k)
	ReleaseLateRecord();  // (53k) One Frame Late
}

bool RayTracing::ShadeReflections(std::uint32_t a_width, std::uint32_t a_height, ID3D11ShaderResourceView* a_screenColor, ID3D11ShaderResourceView* a_depth,
	bool a_bindShared, const RecordViews* a_record, bool a_waterOnly)
{
	// (48g) After the reflection list's wait (AcquireReflectionGapFill), right before the SSRT specular ray march. Never blocks: the shader
	// compiles in the background (until then the ray march keeps the cubemap path); the stats are read back a few frames late.
	shadeThisFrame = false;
	const RecordViews record = a_record ? *a_record : CurrentRecordViews();
	if (!a_depth || !record.out || !record.dir || !record.surf0 || !record.surf1 || !backend.MaterialTableSRV() || !EnsureShadeResources(a_width, a_height))
		return false;
	if (!reflectShadeCS) {
		bool failed = false;
		if (!PollAsyncShader(reflectShadeAsync, reflectShadeCS, L"Data\\Shaders\\RayTracing\\ReflectShadeCS.hlsl", {}, "Ray Tracing ReflectShadeCS", failed)) {
			if (failed) {
				reflectShadeFailed = true;
				logger::error("[RayTracing] Reflection shading: ReflectShadeCS did not compile; off-screen hits keep the cubemap colour");
			}
			return false;
		}
	}
	ReadShadeStats();
	struct alignas(16) ReflectShadeConstants
	{
		std::uint32_t Size[4];
		float Params[4];
		float LampBound[4];   // (53k)
		float LampParams[4];  // (53k)
		float DepthInvViewProj[16];  // (54r F5) the depth prepass's projection: the pixel's surface from its depth, and the hit's forward projection
		float DepthViewProj[16];
	};
	if (!reflectShadeCB)
		reflectShadeCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ReflectShadeConstants>());
	if (!reflectDebugSampler) {
		D3D11_SAMPLER_DESC samplerDesc{};
		samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
		samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
		samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
		globals::d3d::device->CreateSamplerState(&samplerDesc, reflectDebugSampler.put());
	}
	auto& skylighting = globals::features::skylighting;
	auto& llf = globals::features::lightLimitFix;
	const bool sky = skylighting.loaded && skylighting.texProbeArray && skylighting.texProbeArray->srv && skylighting.stbn_vec3_2Dx1D_128x128x64;
	bool lamps = settings.ReflectionsShadeLights && llf.loaded && llf.lights && llf.lights->srv && llf.lightCount > 0;
	// (53k) Lamps in Reflections: Nearest 16 Only: the lamp grid over LLF's list (t17); BuildShadeLamps false (no buffer): the full loop as 53j.
	shadeLampAll = lamps ? llf.lightCount : 0u;
	shadeLampCount = shadeLampAll;
	const bool nearLamps = lamps && settings.ReflectionsLampsNearest16 && BuildShadeLamps();
	const bool debug = reflectDebugView == ReflectDebugView::ShadeVsScreen && EnsureDebugColor() && debugColorUAV;
	const bool stats = shadeStats && shadeStatsUAV;
	// (53o) Shading Matches Screen: IBL's two SH probes (t18 / t19) and Cloud Shadows' cube (t20) where their features run.
	auto& ibl = globals::features::ibl;
	const bool iblBound = MatchOn(settings.ReflectionsMatchAmbient) && ibl.loaded && ibl.diffuseIBLTexture && ibl.diffuseSkyIBLTexture &&
	                      ibl.diffuseIBLTexture->srv && ibl.diffuseSkyIBLTexture->srv;
	ID3D11ShaderResourceView* cloudSrv = nullptr;
	if (MatchOn(settings.ReflectionsMatchCloud))
		cloudSrv = globals::features::cloudShadows.ReflectionShadowSRV();
	// (53p) Snow: Dynamic Snow running (its cold mask at t21 when it uses one); Wet Banks: Wetness Effects running.
	auto& dynamicSnow = globals::features::dynamicSnow;
	const bool snowSrvOk = MatchOn(settings.ReflectionsMatchSnow) && dynamicSnow.loaded;
	ID3D11ShaderResourceView* snowMaskSrv = snowSrvOk ? dynamicSnow.ColdMaskSRV() : nullptr;
	const bool wetBanks = MatchOn(settings.ReflectionsMatchWetBanks) && globals::features::wetnessEffects.loaded;
	ReflectShadeConstants cb{};
	{
		const auto& depthFb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) never the PerFrame bound at the dispatch
		std::memcpy(cb.DepthInvViewProj, &depthFb.GetCameraViewProjInverse(0), sizeof(cb.DepthInvViewProj));
		std::memcpy(cb.DepthViewProj, &depthFb.GetCameraViewProj(0), sizeof(cb.DepthViewProj));
	}
	cb.Size[0] = a_width;
	cb.Size[1] = a_height;
	cb.Size[2] = globals::state->frameCount;
	const bool water = reflWaterTraced && backend.ReflectWaterSRV();  // (53f) water mirror rays in this frame's record
	cb.Size[3] = (sky ? 1u : 0u) | (lamps ? 2u : 0u) | (debug && a_screenColor ? 4u : 0u) | (stats && a_screenColor ? 8u : 0u) | (reflectSunRayThisFrame ? 16u : 0u) |
	              (settings.ReflectionsShadeGlow ? 32u : 0u) |  // (48h) Material Hits: Glow
	              (water ? (64u | (reflWaterStride << 8)) : 0u) |  // (53f)
	              (settings.ReflectionsBrightnessFix ? 0x1000u : 0u) |  // (53h) Brightness Fix
	              (reflectLampRayThisFrame && lamps ? 0x2000u : 0u) |  // (53h) the strongest lamp's shadow ray ran (ReflectOut bits 11 / 12)
	              (globals::features::inverseSquareLighting.loaded ? 0x4000u : 0u) |  // (53h) Lighting.hlsl has ISL
	              (nearLamps ? 0x8000u : 0u) |  // (53k) Nearest 16 Only: the lamp grid at t17, LampParams.x the floor
	              (settings.ReflectionsSkipScreenHits ? 0x10000u : 0u) |  // (53k) Skip Hits Seen on Screen
	              // (53k) water records are never skipped (water stays as 53j; kFlagSkipWater unused)
	              (a_waterOnly ? 0x40000u : 0u) |  // (53k) One Frame Late: this frame's water records only
	              (MatchOn(settings.ReflectionsMatchPbr) ? 0x80000u : 0u) |  // (53o) Shading Matches Screen: True PBR
	              (MatchOn(settings.ReflectionsMatchAmbient) ? 0x100000u : 0u) | (iblBound ? 0x200000u : 0u) |  // Ambient as on Screen, IBL bound
	              (MatchOn(settings.ReflectionsMatchVertexColor) ? 0x400000u : 0u) |  // Vertex Colour
	              (MatchOn(settings.ReflectionsMatchFoliage) ? 0x800000u : 0u) |  // Leaves
	              (cloudSrv ? 0x1000000u : 0u) |  // Cloud Shadows
	              (MatchOn(settings.ReflectionsMatchLeafWrap) ? 0x2000000u : 0u) |  // (53p) Leaf Wrap
	              (snowSrvOk ? 0x4000000u : 0u) |  // (53p) Snow
	              (wetBanks ? 0x8000000u : 0u) |  // (53p) Wet Banks
	              (MatchOn(settings.ReflectionsMatchEmission) ? 0x10000000u : 0u) |  // (53p) Emission as on Screen
	              (MatchOn(settings.ReflectionsMatchNearStats) ? 0x80u : 0u);  // (53p) Readout Within 2048 Units
	cb.Params[0] = kShadeFadeInFrames;
	cb.Params[1] = std::clamp(shadeFade, 0.0f, 1.0f);
	cb.Params[2] = lamps ? static_cast<float>(llf.lightCount) : 0.0f;
	cb.Params[3] = static_cast<float>(reflWaterCamZ);  // (53f)
	if (nearLamps) {
		cb.LampParams[0] = kShadeLampFloor;
	}
	reflectShadeCB->Update(cb);
	auto* context = globals::d3d::context;
	auto* timers = Util::GpuPassTimers::GetSingleton();
	timers->Begin(Util::GpuBucket::RayTracingReflectShade);
	if (stats) {
		const UINT zero[4] = { 0, 0, 0, 0 };
		context->ClearUnorderedAccessViewUint(shadeStatsUAV.get(), zero);
	}
	ID3D11ShaderResourceView* srvs[22] = { record.out, record.dir, record.surf0, record.surf1, backend.MaterialTableSRV() };
	srvs[16] = water ? backend.ReflectWaterSRV() : nullptr;  // (53f)
	for (std::uint32_t page = 0; page < RayTracingRT::kMaterialMaxPages; ++page)
		srvs[5 + page] = backend.MaterialPageSRV(page);
	srvs[11] = sky ? skylighting.texProbeArray->srv.get() : nullptr;
	srvs[12] = sky ? skylighting.stbn_vec3_2Dx1D_128x128x64.get() : nullptr;
	srvs[13] = lamps ? llf.lights->srv.get() : nullptr;
	srvs[17] = nearLamps ? shadeLampSRV.get() : nullptr;  // (53k) the lamp grid
	srvs[14] = a_depth;
	srvs[15] = a_screenColor;
	srvs[18] = iblBound ? ibl.diffuseIBLTexture->srv.get() : nullptr;  // (53o)
	srvs[19] = iblBound ? ibl.diffuseSkyIBLTexture->srv.get() : nullptr;
	srvs[20] = cloudSrv;
	srvs[21] = snowMaskSrv;  // (53p)
	ID3D11UnorderedAccessView* uavs[3] = { shadeUAV.get(), stats ? shadeStatsUAV.get() : nullptr, debug ? debugColorUAV.get() : nullptr };
	// The ray march's constant buffers (SharedData b5 / b6, FrameBuffer b12) stay; b0 and s0 are put back afterwards.
	winrt::com_ptr<ID3D11Buffer> previousCb;
	winrt::com_ptr<ID3D11SamplerState> previousSampler;
	context->CSGetConstantBuffers(0, 1, previousCb.put());
	context->CSGetSamplers(0, 1, previousSampler.put());
	// (53f) At the water SSR draw (a pixel-shader pass) the CS stage may hold anything at b5 / b6 / b12: bind SharedData and this frame's
	// FrameBuffer for the dispatch and put the previous ones back.
	std::array<winrt::com_ptr<ID3D11Buffer>, 3> previousShared{};
	if (a_bindShared) {
		context->CSGetConstantBuffers(5, 1, previousShared[0].put());
		context->CSGetConstantBuffers(6, 1, previousShared[1].put());
		context->CSGetConstantBuffers(12, 1, previousShared[2].put());
		ID3D11Buffer* shared[2] = { globals::state->sharedDataCB->CB(), globals::state->featureDataCB->CB() };
		context->CSSetConstantBuffers(5, 2, shared);
		ID3D11Buffer* frameBuffer[1] = { *globals::game::perFrame.get() };
		context->CSSetConstantBuffers(12, 1, frameBuffer);
	}
	ID3D11Buffer* cbs[1] = { reflectShadeCB->CB() };
	ID3D11SamplerState* sampler = reflectDebugSampler.get();
	context->CSSetConstantBuffers(0, 1, cbs);
	context->CSSetSamplers(0, 1, &sampler);
	context->CSSetShaderResources(0, 22, srvs);
	context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
	context->CSSetShader(reflectShadeCS.get(), nullptr, 0);
	context->Dispatch((a_width + 7) / 8, (a_height + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[22]{};
	ID3D11UnorderedAccessView* nullUavs[3]{};
	context->CSSetShaderResources(0, 22, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	ID3D11Buffer* restoreCb = previousCb.get();
	ID3D11SamplerState* restoreSampler = previousSampler.get();
	context->CSSetConstantBuffers(0, 1, &restoreCb);
	context->CSSetSamplers(0, 1, &restoreSampler);
	if (a_bindShared) {
		ID3D11Buffer* restoreShared[2] = { previousShared[0].get(), previousShared[1].get() };
		context->CSSetConstantBuffers(5, 2, restoreShared);
		ID3D11Buffer* restoreFrame = previousShared[2].get();
		context->CSSetConstantBuffers(12, 1, &restoreFrame);
	}
	context->CSSetShader(nullptr, nullptr, 0);
	if (stats) {
		const std::uint32_t slot = shadeStatsCursor % kShadeStatsRing;
		context->CopyResource(shadeStatsStaging[slot].get(), shadeStats.get());
		shadeStatsFrame[slot] = std::max(globals::state->frameCount, 1u);
		shadeStatsWater[slot] = shadeStatsWaterDispatch ? 1u : 0u;  // (53o)
		shadeStatsCursor = (shadeStatsCursor + 1) % kShadeStatsRing;
	}
	timers->End(Util::GpuBucket::RayTracingReflectShade);
	// (53o) Only when the view was really written (it needs the screen colour): the overlay never shows a stale texture (another view's colours).
	if (debug && a_screenColor) {
		reflectDebugDrawn = true;
		if (shadeStatsWaterDispatch && settings.ReflectionsMode == 3)
			reflectDebugWaterFrame = globals::state->frameCount;  // (53o) composited by DrawLateReflectionOverlay
	}
	shadeThisFrame = true;
	shadeFrame = globals::state->frameCount;  // (53f) once a frame
	return true;
}

float RayTracing::EffectiveRoughEnd() const
{
	// (53k) RT Reflection Roughness Limit (0.50 default): the end never past the saved Rough Fade End; at 0.65 with the 0.30 / 0.65 preset = 53j.
	const float end = std::clamp(settings.ReflectionsRoughEnd, 0.05f, 1.0f);
	return std::min(end, std::clamp(settings.ReflectionsRoughLimit, 0.2f, 1.0f));
}

float RayTracing::EffectiveRoughStart() const
{
	// (53k) The fade starts 0.25 below the limit (or at the saved Rough Fade Start, whichever is lower).
	const float start = std::clamp(settings.ReflectionsRoughStart, 0.0f, 0.95f);
	return std::min(start, std::max(std::clamp(settings.ReflectionsRoughLimit, 0.2f, 1.0f) - 0.25f, 0.0f));
}

bool RayTracing::EnsureMissMask(std::uint32_t a_width, std::uint32_t a_height)
{
	// (53k) Made with the gap fill at render size (2227x1253: 2.7 MB); a new size starts without a valid mask.
	if (missMask.texture && missMaskWidth == a_width && missMaskHeight == a_height)
		return true;
	ReleaseMissMask();
	if (a_width == 0 || a_height == 0)
		return false;
	auto* device = globals::d3d::device;
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = a_width;
	desc.Height = a_height;
	desc.MipLevels = 1;
	desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R8_UINT;
	desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	if (FAILED(device->CreateTexture2D(&desc, nullptr, missMask.texture.put())) || FAILED(device->CreateShaderResourceView(missMask.texture.get(), nullptr, missMask.srv.put())) ||
		FAILED(device->CreateUnorderedAccessView(missMask.texture.get(), nullptr, missMask.uav.put()))) {
		ReleaseMissMask();
		return false;
	}
	missMaskWidth = a_width;
	missMaskHeight = a_height;
	return true;
}

void RayTracing::ReleaseMissMask()
{
	missMask = {};
	missMaskWidth = missMaskHeight = 0;
	missMaskFrame = UINT32_MAX;
}

void RayTracing::NoteMissMaskWritten(std::uint32_t a_width, std::uint32_t a_height)
{
	if (a_width == missMaskWidth && a_height == missMaskHeight)
		missMaskFrame = globals::state->frameCount;
}

bool RayTracing::MissMaskValid(std::uint32_t a_width, std::uint32_t a_height, const float a_cameraDelta[4])
{
	// (53k) Written by last frame's march at this size, and no camera cut since (moved more than kAOCutDistance or turned more than 60
	// degrees): otherwise this frame traces as 53j (the next march writes a fresh mask).
	bool valid = missMask.srv && missMaskFrame != UINT32_MAX && missMaskFrame + 1 == globals::state->frameCount && missMaskWidth == a_width &&
	             missMaskHeight == a_height && aoNormalPrev.frame + 1 == globals::state->frameCount;
	// (stage C, C3) One Signal for All Effects: a ViewHistory screen reset instead of the 512 u / 60 degree test below (old arm).
	if (valid && Util::ViewHistory::Enabled()) {
		valid = !Util::ViewHistory::Reset(Util::ViewHistory::Consumer::kScreen);
	} else if (valid) {
		const double moved = std::sqrt(static_cast<double>(a_cameraDelta[0]) * a_cameraDelta[0] + static_cast<double>(a_cameraDelta[1]) * a_cameraDelta[1] +
										static_cast<double>(a_cameraDelta[2]) * a_cameraDelta[2]);
		// The centre ray's direction through both frames' inverse view-projections (row-major, as the shaders read them).
		auto forward = [](const float* a_m, double o_dir[3]) {
			double p[2][3]{};
			for (int k = 0; k < 2; ++k) {
				const double v[4] = { 0.0, 0.0, k == 0 ? 0.25 : 0.75, 1.0 };
				double h[4]{};
				for (int r = 0; r < 4; ++r)
					h[r] = a_m[r * 4 + 0] * v[0] + a_m[r * 4 + 1] * v[1] + a_m[r * 4 + 2] * v[2] + a_m[r * 4 + 3] * v[3];
				for (int a = 0; a < 3; ++a)
					p[k][a] = std::abs(h[3]) > 1e-12 ? h[a] / h[3] : 0.0;
			}
			double len = 0.0;
			for (int a = 0; a < 3; ++a) {
				o_dir[a] = p[1][a] - p[0][a];
				len += o_dir[a] * o_dir[a];
			}
			len = std::sqrt(len);
			for (int a = 0; a < 3; ++a)
				o_dir[a] = len > 1e-12 ? o_dir[a] / len : 0.0;
		};
		float now[16];
		std::memcpy(now, &UpscalingCamera::GetDepthCamera().frameBuffer->GetCameraViewProjInverse(0), sizeof(now));  // (54r F5)
		double a[3], b[3];
		forward(now, a);
		forward(aoNormalPrev.invViewProj, b);
		const double cosTurn = a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
		valid = std::isfinite(moved) && moved <= kAOCutDistance && cosTurn >= kAOCutCos;
	}
	++(valid ? missMaskUsedFrames : missMaskFallbackFrames);
	Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kReflectMissMask, !valid);  // (stage C, C4)
	return valid;
}

void RayTracing::ApplyViewHistoryReset()
{
	// The legacy rule (53k / 47l), kept for the shadow-mode comparison only: the camera moved more than kAOCutDistance or the centre ray turned
	// more than 60 degrees since the previous frame. It reset RTAO v2, the miss mask and the one-frame-late reflections, nothing else.
	const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection
	const float4 cameraPos = fb.GetCameraPosAdjust(0);
	float m[16];
	std::memcpy(m, &fb.GetCameraViewProjInverse(0), sizeof(m));
	double p[2][3]{};
	for (int k = 0; k < 2; ++k) {
		const double v[4] = { 0.0, 0.0, k == 0 ? 0.25 : 0.75, 1.0 };
		double h[4]{};
		for (int r = 0; r < 4; ++r)
			h[r] = m[r * 4 + 0] * v[0] + m[r * 4 + 1] * v[1] + m[r * 4 + 2] * v[2] + m[r * 4 + 3] * v[3];
		for (int a = 0; a < 3; ++a)
			p[k][a] = std::abs(h[3]) > 1e-12 ? h[a] / h[3] : 0.0;
	}
	double forward[3]{};
	{
		double len = 0.0;
		for (int a = 0; a < 3; ++a) {
			forward[a] = p[1][a] - p[0][a];
			len += forward[a] * forward[a];
		}
		len = std::sqrt(len);
		for (int a = 0; a < 3; ++a)
			forward[a] = len > 1e-12 ? forward[a] / len : 0.0;
	}
	const std::uint32_t frameNow = globals::state->frameCount;
	bool legacyCut = false;
	double moved = 0.0, cosTurn = 1.0;
	if (vhLegacyPrev.valid && vhLegacyPrev.frame + 1 == frameNow) {
		const double dx = cameraPos.x - vhLegacyPrev.camera[0], dy = cameraPos.y - vhLegacyPrev.camera[1], dz = cameraPos.z - vhLegacyPrev.camera[2];
		moved = std::sqrt(dx * dx + dy * dy + dz * dz);
		cosTurn = forward[0] * vhLegacyPrev.forward[0] + forward[1] * vhLegacyPrev.forward[1] + forward[2] * vhLegacyPrev.forward[2];
		legacyCut = !std::isfinite(moved) || moved > kAOCutDistance || cosTurn < kAOCutCos;
	}
	vhLegacyPrev.valid = true;
	vhLegacyPrev.frame = frameNow;
	vhLegacyPrev.camera[0] = cameraPos.x;
	vhLegacyPrev.camera[1] = cameraPos.y;
	vhLegacyPrev.camera[2] = cameraPos.z;
	std::copy_n(forward, 3, vhLegacyPrev.forward);

	const auto frame = Util::ViewHistory::ThisFrame();
	const bool reset = frame.frame == frameNow && (frame.bits & Util::ViewHistory::kScreenMask) != 0u;
	Util::ViewHistory::NoteLegacyDecision("Ray Tracing (512 u / 60 deg cut test)", legacyCut, reset,
		legacyCut ? std::format("moved {:.0f} units, turned {:.0f} degrees", moved, std::acos(std::clamp(cosTurn, -1.0, 1.0)) * 57.29578) : std::string(), frame.reasons);

	viewHistoryResetThisFrame = Util::ViewHistory::Enabled() && reset;
	if (!viewHistoryResetThisFrame)
		return;
	// Every RT screen-space history, before any of this frame's passes reads it (each is set again after the pass that writes it).
	history4Valid = false;        // sun Penumbra history4 (cbIn.historyValid)
	sigmaHistoryValid = false;    // SIGMA: CLEAR_AND_RESTART
	pointHistoryValid = false;    // point slots (Penumbra v2, RR route)
	pointWideHistoryValid = false;
	pointRemHistoryValid = false;  // remainder
	aoHistoryValid = false;        // RTAO large-scale (also without Temporal v2: the old cut was inside "v2 &&")
	aoDetailHistoryValid = false;  // RTAO detail
	aoV2Valid = false;             // RTAO Temporal v2 geometry / lengths
	aoCbValid = false;             // RTAO checkerboard reconstruction
	aoNormalPrev.frame = UINT32_MAX;  // RTAO / reflections smooth normals: last frame's depth and normal (AONormalPrepCS)
}

RayTracing::RecordViews RayTracing::LateRecordViews() const
{
	return RecordViews{ lateRecord[0].srv.get(), lateRecord[1].srv.get(), lateRecord[2].srv.get(), lateRecord[3].srv.get() };
}

void RayTracing::ReleaseLateRecord()
{
	for (auto& t : lateRecord)
		t = {};
	lateWidth = lateHeight = 0;
	lateValidThisFrame = false;
}

void RayTracing::ReprojectLateRecord()
{
	// (53k) Reflections One Frame Late. Off / not Gap Fill / no land consumer: its textures go. A camera cut (moved more than kAOCutDistance or
	// turned more than 60 degrees), a resize, a frame without last frame's land record, a missing input: lateValidThisFrame stays false and the
	// land Gap Fill waits for this frame's record as 53j.
	if (!settings.ReflectionsOneFrameLate || settings.ReflectionsMode != 2 || !ReflectLandWanted() || !reflectOffReason.empty()) {
		if (lateRecord[0].texture)
			ReleaseLateRecord();
		return;
	}
	const auto& prev = lateRecordPrev;
	auto* renderer = globals::game::renderer;
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	const std::uint32_t width = prev.width, height = prev.height;
	if (!prev.valid || width == 0 || height == 0 || !depth.depthSRV || !backend.ReflectOutSRV() || !backend.ReflectDirSRV() || !backend.DepthMaskSRV() ||
		backend.ReflectWidth() != width || backend.ReflectHeight() != height) {
		++lateFallbackFrames;
		return;
	}
	const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection (reconstruction and its pairs)
	const float4 camera = fb.GetCameraPosAdjust(0);
	const double delta[3] = { camera.x - prev.camera[0], camera.y - prev.camera[1], camera.z - prev.camera[2] };
	float invViewProj[16];
	std::memcpy(invViewProj, &fb.GetCameraViewProjInverse(0), sizeof(invViewProj));
	// (stage C, C3) One Signal for All Effects: a ViewHistory screen reset instead of the 512 u / 60 degree test below (old arm).
	if (Util::ViewHistory::Enabled()) {
		if (Util::ViewHistory::Reset(Util::ViewHistory::Consumer::kScreen)) {
			Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kReflectLate, true);  // (stage C, C4)
			++lateFallbackFrames;
			return;
		}
	} else {
		// Camera cut: the centre rays of both frames (as MissMaskValid).
		auto forward = [](const float* a_m, double o_dir[3]) {
			double p[2][3]{};
			for (int k = 0; k < 2; ++k) {
				const double v[4] = { 0.0, 0.0, k == 0 ? 0.25 : 0.75, 1.0 };
				double h[4]{};
				for (int r = 0; r < 4; ++r)
					h[r] = a_m[r * 4 + 0] * v[0] + a_m[r * 4 + 1] * v[1] + a_m[r * 4 + 2] * v[2] + a_m[r * 4 + 3] * v[3];
				for (int a = 0; a < 3; ++a)
					p[k][a] = std::abs(h[3]) > 1e-12 ? h[a] / h[3] : 0.0;
			}
			double len = 0.0;
			for (int a = 0; a < 3; ++a) {
				o_dir[a] = p[1][a] - p[0][a];
				len += o_dir[a] * o_dir[a];
			}
			len = std::sqrt(len);
			for (int a = 0; a < 3; ++a)
				o_dir[a] = len > 1e-12 ? o_dir[a] / len : 0.0;
		};
		double a[3], b[3];
		forward(invViewProj, a);
		forward(prev.invViewProj, b);
		const double moved = std::sqrt(delta[0] * delta[0] + delta[1] * delta[1] + delta[2] * delta[2]);
		if (!std::isfinite(moved) || moved > kAOCutDistance || a[0] * b[0] + a[1] * b[1] + a[2] * b[2] < kAOCutCos) {
			Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kReflectLate, true);  // (stage C, C4)
			++lateFallbackFrames;
			return;
		}
	}
	// (stage C) The build for the current History Reset switch (HR_ONE_RULE: the one same-surface test).
	const bool oneRule = Util::ViewHistory::Enabled();
	auto& reprojectCS = oneRule ? reflectReprojectOneCS : reflectReprojectCS;
	if (!reprojectCS) {
		bool failed = false;
		const bool ready = oneRule ? PollAsyncShader(reflectReprojectOneAsync, reflectReprojectOneCS, L"Data\\Shaders\\RayTracing\\ReflectReprojectCS.hlsl",
												 { { "HR_ONE_RULE", "" } }, "Ray Tracing ReflectReprojectCS (HR_ONE_RULE)", failed) :
		                             PollAsyncShader(reflectReprojectAsync, reflectReprojectCS, L"Data\\Shaders\\RayTracing\\ReflectReprojectCS.hlsl", {}, "Ray Tracing ReflectReprojectCS", failed);
		if (!ready) {
			if (failed) {
				logger::warn("[RayTracing] Reflections One Frame Late: ReflectReprojectCS did not compile; the land Gap Fill keeps waiting for this frame's record");
				settings.ReflectionsOneFrameLate = false;
			}
			++lateFallbackFrames;
			return;
		}
	}
	Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kReflectLate, false);  // (stage C, C4) reprojected this frame (camera only)
	Util::HistoryRegistry::NoteMotion(Util::HistoryRegistry::Row::kReflectLate, DenoiseRegistry::MotionSource::kCamera);
	if (!lateRecord[0].texture || lateWidth != width || lateHeight != height) {
		ReleaseLateRecord();
		auto* device = globals::d3d::device;
		for (auto& t : lateRecord) {
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = width;
			desc.Height = height;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R32_UINT;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			if (FAILED(device->CreateTexture2D(&desc, nullptr, t.texture.put())) || FAILED(device->CreateShaderResourceView(t.texture.get(), nullptr, t.srv.put())) ||
				FAILED(device->CreateUnorderedAccessView(t.texture.get(), nullptr, t.uav.put()))) {
				ReleaseLateRecord();
				++lateFallbackFrames;
				return;
			}
		}
		lateWidth = width;
		lateHeight = height;
		logger::info("[RayTracing] Reflections One Frame Late: record copies {}x{} ({:.1f} MB)", width, height, static_cast<double>(width) * height * 16.0 / (1024.0 * 1024.0));
	}
	struct alignas(16) ReprojectConstants
	{
		float InvViewProj[16];
		float PrevViewProj[16];
		float PrevInvViewProj[16];
		float CameraDelta[4];
		std::uint32_t Size[4];
	};
	if (!reflectReprojectCB)
		reflectReprojectCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ReprojectConstants>());
	ReprojectConstants cb{};
	std::copy_n(invViewProj, 16, cb.InvViewProj);
	std::copy_n(prev.viewProj, 16, cb.PrevViewProj);
	std::copy_n(prev.invViewProj, 16, cb.PrevInvViewProj);
	for (int a = 0; a < 3; ++a)
		cb.CameraDelta[a] = static_cast<float>(delta[a]);
	cb.Size[0] = width;
	cb.Size[1] = height;
	reflectReprojectCB->Update(cb);
	auto* context = globals::d3d::context;
	ID3D11Buffer* cbs[1] = { reflectReprojectCB->CB() };
	ID3D11ShaderResourceView* srvs[6] = { depth.depthSRV, backend.DepthMaskSRV(), backend.ReflectOutSRV(), backend.ReflectDirSRV(), backend.ReflectSurf0SRV(),
		backend.ReflectSurf1SRV() };
	ID3D11UnorderedAccessView* uavs[4] = { lateRecord[0].uav.get(), lateRecord[1].uav.get(), lateRecord[2].uav.get(), lateRecord[3].uav.get() };
	auto* timers = Util::GpuPassTimers::GetSingleton();
	timers->End(Util::GpuBucket::RayTracing);
	timers->Begin(Util::GpuBucket::RayTracingReflectSync);  // (its own small cost, on the reflection rows)
	context->CSSetConstantBuffers(0, 1, cbs);
	context->CSSetShaderResources(0, 6, srvs);
	context->CSSetUnorderedAccessViews(0, 4, uavs, nullptr);
	context->CSSetShader(reprojectCS.get(), nullptr, 0);
	context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[6]{};
	ID3D11UnorderedAccessView* nullUavs[4]{};
	ID3D11Buffer* nullCb = nullptr;
	context->CSSetShaderResources(0, 6, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 4, nullUavs, nullptr);
	context->CSSetConstantBuffers(0, 1, &nullCb);
	context->CSSetShader(nullptr, nullptr, 0);
	timers->End(Util::GpuBucket::RayTracingReflectSync);
	timers->Begin(Util::GpuBucket::RayTracing);
	lateValidThisFrame = true;
	++lateUsedFrames;
}

RayTracing::RecordViews RayTracing::CurrentRecordViews() const
{
	return RecordViews{ backend.ReflectOutSRV(), backend.ReflectDirSRV(), backend.ReflectSurf0SRV(), backend.ReflectSurf1SRV() };
}

bool RayTracing::BuildShadeLamps()
{
	// (53k) Lamps in Reflections: Nearest 16 Only. The lamp grid over Light Limit Fix's list as uploaded this frame (lastLights mirrors its buffer;
	// positions relative to its eye = this frame's camera, as ReflectShadeCS reads them). The shader indexes LLF's own buffer (t13) through it,
	// so with <= 16 lamps reaching a hit it adds exactly the lamps 53j added, in the same order. Disabled lights are left out (the loop skips
	// them). False: no buffer (the caller keeps 53j's full loop).
	auto& llf = globals::features::lightLimitFix;
	shadeLampCount = 0;
	const std::uint32_t total = std::min<std::uint32_t>(static_cast<std::uint32_t>(llf.lastLights.size()), llf.lightCount);
	if (!llf.loaded || total == 0)
		return false;
	std::vector<LampSphere> spheres(total);
	for (std::uint32_t i = 0; i < total; ++i) {
		const auto& l = llf.lastLights[i];
		const bool disabled = (static_cast<std::uint32_t>(l.lightFlags.underlying()) & static_cast<std::uint32_t>(LightLimitFix::LightFlags::Disabled)) != 0;
		spheres[i] = { l.positionWS[0].data.x, l.positionWS[0].data.y, l.positionWS[0].data.z, disabled ? 0.0f : l.radius,
			(0.2125f * l.color.x + 0.7154f * l.color.y + 0.0721f * l.color.z) * l.fade };
	}
	shadeLampWords.clear();
	shadeLampGrid = BuildLampGrid(spheres, shadeLampWords);
	const auto elements = static_cast<std::uint32_t>(shadeLampWords.size() / 4);
	auto* device = globals::d3d::device;
	auto* context = globals::d3d::context;
	if (!shadeLampBuffer || shadeLampCapacity < elements) {
		shadeLampBuffer = nullptr;
		shadeLampSRV = nullptr;
		shadeLampCapacity = 0;
		const std::uint32_t capacity = std::max<std::uint32_t>(std::bit_ceil(elements), 1024u);
		D3D11_BUFFER_DESC desc{};
		desc.ByteWidth = capacity * 16u;
		desc.Usage = D3D11_USAGE_DYNAMIC;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		desc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		desc.StructureByteStride = 16;
		if (FAILED(device->CreateBuffer(&desc, nullptr, shadeLampBuffer.put()))) {
			shadeLampBuffer = nullptr;
			return false;
		}
		D3D11_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_UNKNOWN;
		srv.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srv.Buffer.FirstElement = 0;
		srv.Buffer.NumElements = capacity;
		if (FAILED(device->CreateShaderResourceView(shadeLampBuffer.get(), &srv, shadeLampSRV.put()))) {
			shadeLampBuffer = nullptr;
			shadeLampSRV = nullptr;
			return false;
		}
		shadeLampCapacity = capacity;
	}
	D3D11_MAPPED_SUBRESOURCE mapped{};
	if (FAILED(context->Map(shadeLampBuffer.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped)) || !mapped.pData)
		return false;
	std::memcpy(mapped.pData, shadeLampWords.data(), shadeLampWords.size() * sizeof(std::uint32_t));
	context->Unmap(shadeLampBuffer.get(), 0);
	shadeLampCount = total;
	return true;
}

void RayTracing::ReadShadeStats()
{
	// (48g) The oldest written staging copy that is at least two frames old, without waiting (DO_NOT_WAIT): the material share and the
	// brightness ratio for the panel / F7 / F12.
	auto* context = globals::d3d::context;
	const std::uint32_t frame = globals::state->frameCount;
	for (std::uint32_t i = 0; i < kShadeStatsRing; ++i) {
		const std::uint32_t slot = (shadeStatsCursor + i) % kShadeStatsRing;
		if (shadeStatsFrame[slot] == 0 || frame - shadeStatsFrame[slot] < 2 || !shadeStatsStaging[slot])
			continue;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (context->Map(shadeStatsStaging[slot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK || !mapped.pData)
			continue;
		std::uint32_t values[kShadeStatsWords]{};
		std::memcpy(values, mapped.pData, sizeof(values));
		context->Unmap(shadeStatsStaging[slot].get(), 0);
		shadeStatsFrame[slot] = 0;
		// (53o) The class split and the sun check, summed into the current window (both dispatches).
		{
			for (std::uint32_t b = 0; b < kShadeClasses * 2; ++b) {
				const std::uint32_t* w = values + 8 + b * 5;
				auto& s = shadeClassAccum.bucket[b];
				s.n += static_cast<double>(w[0]);
				s.sumLog += static_cast<double>(static_cast<std::int32_t>(w[1])) / 32.0;
				s.sumRatio += static_cast<double>(w[2]) / 64.0;
				s.low += static_cast<double>(w[3]);
				s.high += static_cast<double>(w[4]);
			}
			shadeClassAccum.sunTested += static_cast<double>(values[68]);
			shadeClassAccum.sunDisagree += static_cast<double>(values[69]);
			shadeClassAccum.frames += 1.0;
			const std::int64_t nowQpc = Qpc();
			if (shadeClassWindowQpc == 0)
				shadeClassWindowQpc = nowQpc;
			if (static_cast<double>(nowQpc - shadeClassWindowQpc) * QpcMs() / 1000.0 >= kShadeClassWindowS) {
				shadeClassShown = shadeClassAccum;
				shadeClassValid = true;
				shadeClassAccum = {};
				shadeClassWindowQpc = nowQpc;
			}
		}
		const double hits = static_cast<double>(values[0]) + static_cast<double>(values[1]);
		shadeMaterialShare = hits > 0.0 ? static_cast<float>(static_cast<double>(values[0]) / hits) : -1.0f;
		// (53o) The water SSR draw's dispatch (with its screen colour) adds to the class readout only: the 48g / 48h ratio and Automatic
		// Brightness stay the land dispatch's (53n had no comparison there).
		if (shadeStatsWater[slot]) {
			shadeStatsWater[slot] = 0;
			break;
		}
		shadeRatioGroups = values[4];
		shadeRatioArith = values[4] > 0 && values[3] > 0 ? static_cast<float>(static_cast<double>(values[2]) / static_cast<double>(values[3])) : -1.0f;
		// (48h) The geometric mean (per-pixel log2 ratios, clamped to +-4 on the GPU; [5] signed x 32, [6] pixels), then smoothed over ~2 s of
		// time: a single frame's mean jumps with the changing, stochastic set of hits that are also on screen.
		shadeRatioPixels = values[6];
		const std::int64_t now = Qpc();
		if (values[6] > 0) {
			const double frameLog = static_cast<double>(static_cast<std::int32_t>(values[5])) / 32.0 / static_cast<double>(values[6]);
			shadeRatio = static_cast<float>(std::exp2(frameLog));
			const double dt = shadeSmoothQpc != 0 ? static_cast<double>(now - shadeSmoothQpc) * QpcMs() / 1000.0 : 1e9;
			if (!shadeSmoothValid || dt > kShadeSmoothResetS) {
				shadeSmoothLog = frameLog;
				shadeSmoothPixels = static_cast<double>(values[6]);
				shadeSmoothValid = true;
			} else {
				const double alpha = (1.0 - std::exp(-std::clamp(dt, 0.0, 0.5) / kShadeSmoothTauS)) *
				                     std::min(1.0, static_cast<double>(values[6]) / kShadeSmoothFullPixels);
				shadeSmoothLog += (frameLog - shadeSmoothLog) * alpha;
				shadeSmoothPixels += (static_cast<double>(values[6]) - shadeSmoothPixels) * (1.0 - std::exp(-std::clamp(dt, 0.0, 0.5) / kShadeSmoothTauS));
			}
			shadeSmoothQpc = now;
			shadeRatioSmoothed = static_cast<float>(std::exp2(shadeSmoothLog));
		} else {
			shadeRatio = -1.0f;
			if (shadeSmoothValid && shadeSmoothQpc != 0 && static_cast<double>(now - shadeSmoothQpc) * QpcMs() / 1000.0 > kShadeSmoothResetS) {
				shadeSmoothValid = false;  // nothing comparable for a while: the next sample starts afresh
				shadeRatioSmoothed = -1.0f;
			}
		}
		break;
	}
}

RayTracing::ShadeClassSums RayTracing::ShadeClassWindow::Total(int a_class, int a_pbr) const
{
	// (53o) a_class / a_pbr -1 = all.
	ShadeClassSums sum{};
	for (std::uint32_t b = 0; b < kShadeClasses * 2; ++b) {
		if ((a_class >= 0 && static_cast<int>(b / 2) != a_class) || (a_pbr >= 0 && static_cast<int>(b % 2) != a_pbr))
			continue;
		sum.n += bucket[b].n;
		sum.sumLog += bucket[b].sumLog;
		sum.sumRatio += bucket[b].sumRatio;
		sum.low += bucket[b].low;
		sum.high += bucket[b].high;
	}
	return sum;
}

std::string RayTracing::ShadeClassCompact() const
{
	// (53o) F7: "T0.31/0.29 S0.52/- ..." per class: geometric mean not PBR / PBR (- = under 50 samples), no commas.
	if (!shadeClassValid)
		return "-";
	static constexpr const char* kLetters[kShadeClasses] = { "T", "S", "C", "O", "H", "W" };
	std::string s;
	for (std::uint32_t c = 0; c < kShadeClasses; ++c) {
		if (!s.empty())
			s += ' ';
		s += kLetters[c];
		for (std::uint32_t p = 0; p < 2; ++p) {
			const auto& b = shadeClassShown.bucket[c * 2 + p];
			s += p ? "/" : "";
			s += b.n >= 50.0 ? std::format("{:.2f}", std::exp2(b.sumLog / b.n)) : std::string("-");
		}
	}
	return s;
}

void RayTracing::DrawReflectionDebug()
{
	// (48d) After the reflection list's own wait: the hit type / distance / normal confidence view into debugColor.
	if (reflectDebugView == ReflectDebugView::Off || reflectDebugView == ReflectDebugView::Use || reflectDebugView == ReflectDebugView::ShadeVsScreen ||
		reflectDebugView == ReflectDebugView::Owner || !debugColorUAV ||
		!backend.ReflectOutSRV())
		return;
	if (!reflectDebugCS) {
		// (48e) In the background: the view simply stays undrawn until the shader is ready.
		bool failed = false;
		if (!PollAsyncShader(reflectDebugAsync, reflectDebugCS, L"Data\\Shaders\\RayTracing\\ReflectDebugCS.hlsl", {}, "Ray Tracing ReflectDebugCS", failed)) {
			if (failed) {
				logger::error("[RayTracing] Could not compile ReflectDebugCS");
				reflectDebugView = ReflectDebugView::Off;
			}
			return;
		}
	}
	struct alignas(16) ReflectDebugConstants
	{
		std::uint32_t Size[4];
		float Params[4];
	};
	if (!reflectDebugCB)
		reflectDebugCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<ReflectDebugConstants>());
	const std::uint32_t width = static_cast<std::uint32_t>(reflectInput.constants.renderSize[0]);
	const std::uint32_t height = static_cast<std::uint32_t>(reflectInput.constants.renderSize[1]);
	if (width == 0 || height == 0)
		return;
	ReflectDebugConstants cb{};
	cb.Size[0] = width;
	cb.Size[1] = height;
	cb.Size[2] = static_cast<std::uint32_t>(reflectDebugView);
	cb.Params[0] = kReflectMaxRayLength;
	// (48f) RT Albedo: the surface record, the material table and the copy pages (t1 .. t9, s0); w = this frame's record is valid.
	const bool albedo = reflectDebugView == ReflectDebugView::Albedo;
	ID3D11ShaderResourceView* srvs[10] = { backend.ReflectOutSRV() };
	std::uint32_t srvCount = 1;
	if (albedo) {
		const bool record = backend.ReflectMaterialLastFrame() && backend.ReflectSurf0SRV() && backend.ReflectSurf1SRV() && backend.MaterialTableSRV();
		cb.Size[3] = record ? 1u : 0u;
		if (record) {
			srvs[1] = backend.ReflectSurf0SRV();
			srvs[2] = backend.ReflectSurf1SRV();
			srvs[3] = backend.MaterialTableSRV();
			for (std::uint32_t page = 0; page < RayTracingRT::kMaterialMaxPages; ++page)
				srvs[4 + page] = backend.MaterialPageSRV(page);
		}
		srvCount = 10;
		if (!reflectDebugSampler) {
			D3D11_SAMPLER_DESC samplerDesc{};
			samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
			samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
			samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
			globals::d3d::device->CreateSamplerState(&samplerDesc, reflectDebugSampler.put());
		}
	}
	reflectDebugCB->Update(cb);
	auto* context = globals::d3d::context;
	ID3D11Buffer* cbs[1] = { reflectDebugCB->CB() };
	ID3D11UnorderedAccessView* uavs[1] = { debugColorUAV.get() };
	winrt::com_ptr<ID3D11SamplerState> previousSampler;
	if (albedo) {
		context->CSGetSamplers(0, 1, previousSampler.put());
		ID3D11SamplerState* sampler = reflectDebugSampler.get();
		context->CSSetSamplers(0, 1, &sampler);
	}
	context->CSSetConstantBuffers(0, 1, cbs);
	context->CSSetShaderResources(0, srvCount, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetShader(reflectDebugCS.get(), nullptr, 0);
	context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[10]{};
	ID3D11UnorderedAccessView* nullUavs[1]{};
	ID3D11Buffer* nullCbs[1]{};
	context->CSSetShaderResources(0, srvCount, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	context->CSSetConstantBuffers(0, 1, nullCbs);
	if (albedo) {
		ID3D11SamplerState* restore = previousSampler.get();
		context->CSSetSamplers(0, 1, &restore);
	}
	context->CSSetShader(nullptr, nullptr, 0);
	reflectDebugDrawn = true;
}

void RayTracing::DrawAmbientOcclusion()
{
	// (46t) A render hook: nothing may escape it. On an exception only RTAO goes off (SSGI's own AO is used).
	const bool composited = aoThisFrame;  // (50p) the capture's frame state: whether this frame had an RTAO trace to filter
	try {
		DrawAmbientOcclusionImpl();
	} catch (const std::exception& e) {
		SwitchOffAO(std::format("its filter failed ({})", e.what()));
	} catch (...) {
		SwitchOffAO("its filter failed (unknown error)");
	}
	if (aoCapture.Busy()) [[unlikely]] {
		// (50p) Capture RTAO Frames: this frame's end (a frame without the filter is recorded with the reason), the read-backs. Only members
		// are touched after Tick (it may finish the session; the final-image tap is the class's own concern).
		const std::uint32_t frame = globals::state->frameCount;
		json state;
		state["rtao_trace_this_frame"] = composited;
		state["rtao_on"] = AOOn();
		state["rtao_off_reason"] = aoOffReason;
		state["ssgi_ran"] = globals::features::screenSpaceGI.loaded && globals::features::screenSpaceGI.ranThisFrame;
		state["status"] = static_cast<int>(status);
		aoCapture.FrameEnd(frame, std::move(state));
		aoCapture.Tick(frame);
		if (!aoCapture.Busy()) {
			ReleaseAOCaptureTextures();
			aoCapGeomValid = false;  // the next capture records its geometry on its first frame
		}
	}
}

bool RayTracing::EnsureAOCaptureTextures(std::uint32_t a_width, std::uint32_t a_height)
{
	// (50p) The other filter path's textures, only during a capture (released when it ends): the full-resolution path's temp, or the quarter
	// chain's two half-size textures (it borrows aoLoDepth / aoLoNormal, unused by the full-resolution path), and the output.
	D3D11_TEXTURE2D_DESC desc{};
	if (aoCapAltFiltered.texture) {
		aoCapAltFiltered.texture->GetDesc(&desc);
		if (desc.Width == a_width && desc.Height == a_height)
			return true;
	}
	ReleaseAOCaptureTextures();
	const std::uint32_t lw = (a_width + 1) / 2, lh = (a_height + 1) / 2;
	std::uint64_t bytes = 0;
	auto create = [&](DenoiseTexture& o_texture, std::uint32_t a_w, std::uint32_t a_h, DXGI_FORMAT a_format, std::uint32_t a_bytesPerPixel, const char* a_name) {
		if (!CreateDenoiseTexture(this, o_texture.texture, o_texture.srv, o_texture.uav, a_w, a_h, a_format, a_name))
			return false;
		bytes += static_cast<std::uint64_t>(a_w) * a_h * a_bytesPerPixel;
		return true;
	};
	const bool ok = create(aoCapAltFiltered, a_width, a_height, DXGI_FORMAT_R16_UNORM, 2, "RayTracing RTAO Capture Other Path") &&
	                create(aoCapFullTemp, a_width, a_height, DXGI_FORMAT_R16G16_UNORM, 4, "RayTracing RTAO Capture FullTemp") &&
	                create(aoCapLoW, lw, lh, DXGI_FORMAT_R16G16_UNORM, 4, "RayTracing RTAO Capture LoW") &&
	                create(aoCapLoWBlur, lw, lh, DXGI_FORMAT_R16G16_UNORM, 4, "RayTracing RTAO Capture LoWBlur") &&
	                create(aoCapPack[0], a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, 4, "RayTracing RTAO Capture Pack0") &&
	                create(aoCapPack[1], a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, 4, "RayTracing RTAO Capture Pack1") &&
	                create(aoCapPack[2], a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, 4, "RayTracing RTAO Capture Pack2") &&
	                create(aoCapPack[3], a_width, a_height, DXGI_FORMAT_R8G8_UNORM, 2, "RayTracing RTAO Capture Pack3");
	aoCapBytes = bytes;
	d3d11Bytes += bytes;
	if (!ok) {
		ReleaseAOCaptureTextures();
		logger::warn("[RayTracing] RTAO capture: could not create the other filter path's textures (recorded without it)");
	}
	return ok;
}

void RayTracing::ReleaseAOCaptureTextures()
{
	if (!aoCapAltFiltered.texture && !aoCapFullTemp.texture && !aoCapLoW.texture && !aoCapLoWBlur.texture && !aoCapPack[0].texture && aoCapBytes == 0)
		return;
	for (auto* t : { &aoCapAltFiltered, &aoCapFullTemp, &aoCapLoW, &aoCapLoWBlur, &aoCapPack[0], &aoCapPack[1], &aoCapPack[2], &aoCapPack[3] })
		*t = {};
	d3d11Bytes -= std::min(d3d11Bytes, aoCapBytes);
	aoCapBytes = 0;
}

void RayTracing::DrawAmbientOcclusionImpl()
{
	if (!aoThisFrame)
		return;
	aoThisFrame = false;
	// (48d) The reflection debug views moved to DrawReflectionDebugViews (their own fence, right before the SSRT specular pass).
	auto& ssgi = globals::features::screenSpaceGI;
	// SSGI did not run this frame (switched off since the trace, shaders recompiling): its own (cleared) AO stays; the
	// pending second-fence wait is taken before the next trace (Backend::ExecuteFrame / RunFrame).
	if (!ssgi.loaded || !ssgi.settings.Enabled || !ssgi.ranThisFrame || !ssgi.GetOwnAoSRV() || !aoOut.texture || !backend.AORawSRV())
		return;
	const std::int64_t start = Qpc();
	auto* context = globals::d3d::context;
	auto* timers = Util::GpuPassTimers::GetSingleton();

	// 1. The D3D11 queue waits for the RTAO trace (second fence, on the GPU). Timed: the stall it causes.
	timers->Begin(Util::GpuBucket::RayTracingAOSync);
	backend.WaitForAO();
	timers->End(Util::GpuBucket::RayTracingAOSync);
	// (46h) An interior frame with RTAO only left the trace's wait for here: the trace list ran before the AO list on the
	// same queue, so its fence value is reached by now (no stall); taken so it does not wait for the next frame.
	backend.WaitForTrace();
	if (backend.HasFailed()) {
		Disable(Status::Failed, backend.LastError());
		return;
	}

	auto* temporal = GetShader(aoTemporalCS, L"Data\\Shaders\\RayTracing\\RTAOTemporalCS.hlsl", "RTAOTemporalCS");
	auto* composite = GetShader(aoCompositeCS, L"Data\\Shaders\\RayTracing\\RTAOCompositeCS.hlsl", "RTAOCompositeCS");
	if (!temporal || !composite) {
		SwitchOffAO("a filter shader did not compile (see the log)");
		return;
	}

	auto* renderer = globals::game::renderer;
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	auto& normal = renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS];
	auto& motion = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kMOTION_VECTOR];
	if (!depth.depthSRV || !normal.SRV || !motion.SRV)
		return;

	// (46t) RTAOFilterCS: two scales, normal-guided weights (both always since 47n; the 46s SSRT-confidence filter path is gone),
	// quarter or full resolution (a tier knob).
	const AOTraceShape shape = aoShapeThisFrame;
	const AOTierParams aoTier = ResolveAOTier();
	const bool detail = shape.detail && aoDetailFiltered.texture && aoDetailHistory[0].texture && aoDetailHistory[1].texture;
	const bool fullRes = aoTier.fullResFilter && EnsureAOExtras(false, true, false) && aoFullTemp.texture;
	const bool quarterOwn = !fullRes && EnsureAOExtras(true, false, false) && aoLoW.texture && aoLoWBlur.texture;
	if (!detail || !(fullRes || quarterOwn)) {
		// The trace carried two scales (its .r is the far term only) but their filter textures are gone: no RTAO from now on.
		SwitchOffAO(aoExtrasFault.empty() ? std::string("its Fine Detail filter textures are missing") : aoExtrasFault);
		return;
	}

	ID3D11ComputeShader *down = nullptr, *blurH = nullptr, *blurV = nullptr, *up = nullptr, *fullH = nullptr, *fullV = nullptr;
	ID3D11ComputeShader *detailCS = nullptr, *detailTemporal = nullptr;
	const wchar_t* kFilter = L"Data\\Shaders\\RayTracing\\RTAOFilterCS.hlsl";
	if (fullRes) {
		fullH = GetShaderDefined(aoFFullHCS, kFilter, "RTAOFilterCS (full, horizontal)", "RTAO_FULL");
		fullV = GetShaderDefined(aoFFullVCS, kFilter, "RTAOFilterCS (full, vertical)", "RTAO_FULL,RTAO_VERTICAL");
	} else {
		down = GetShaderDefined(aoFDownCS, kFilter, "RTAOFilterCS (down)", "RTAO_DOWN");
		blurH = GetShaderDefined(aoFBlurHCS, kFilter, "RTAOFilterCS (blur)", "RTAO_BLUR");
		blurV = GetShaderDefined(aoFBlurVCS, kFilter, "RTAOFilterCS (blur, vertical)", "RTAO_BLUR,RTAO_VERTICAL");
		up = GetShaderDefined(aoFUpCS, kFilter, "RTAOFilterCS (up)", "RTAO_UP");
	}
	if (detail) {
		detailCS = GetShaderDefined(aoFDetailCS, kFilter, "RTAOFilterCS (detail)", "RTAO_DETAIL");
		detailTemporal = GetShaderDefined(aoDetailTemporalCS, L"Data\\Shaders\\RayTracing\\RTAOTemporalCS.hlsl", "RTAOTemporalCS (detail)", "RTAO_DETAIL_HISTORY");
	}
	if ((fullRes && (!fullH || !fullV)) || (!fullRes && (!down || !blurH || !blurV || !up)) || (detail && (!detailCS || !detailTemporal))) {
		SwitchOffAO("a filter shader did not compile (see the log)");
		return;
	}

	const std::uint32_t width = aoWidth, height = aoHeight;
	const UINT groupsX = (width + 7) / 8, groupsY = (height + 7) / 8;
	const UINT loX = ((width + 1) / 2 + 7) / 8, loY = ((height + 1) / 2 + 7) / 8;
	// (47l) RTAO: Temporal v2 (needs Temporal; its shader and textures on first use, failing them this session keeps the 47k
	// history). A change of the switch, a camera cut (moved more than kAOCutDistance or turned more than 60 degrees since the last
	// frame) or a gap of a frame resets every history; this frame's camera is kept for the next one.
	const std::uint32_t frameNow = globals::state->frameCount;
	const bool wantV2 = settings.AOTemporal && aoTier.temporalV2 && aoV2Fault.empty();
	ID3D11ComputeShader* temporalV2 = nullptr;
	if (wantV2) {
		temporalV2 = GetShaderDefined(aoTemporalV2CS, L"Data\\Shaders\\RayTracing\\RTAOTemporalCS.hlsl", "RTAOTemporalCS (v2)", "RTAO_TEMPORAL_V2");
		if (!temporalV2) {
			aoV2Fault = "its shader did not compile (the 47k history is used)";
			logger::warn("[RayTracing] RTAO: Temporal v2: {}", aoV2Fault);
		}
	}
	const bool v2 = wantV2 && temporalV2 && EnsureAOTemporalV2();
	if (!v2 && aoV2Length[0].texture)
		ReleaseAOTemporalV2();
	if (v2 != aoV2Last) {
		aoHistoryValid = false;
		aoDetailHistoryValid = false;
		aoV2Valid = false;
		aoV2Last = v2;
	}
	const auto& fbAO = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection (reconstruction and its pairs)
	const float4 cameraPos = fbAO.GetCameraPosAdjust(0);
	float forward[3]{};
	{
		// The view direction: two points on the centre ray (the matrices as the shaders read them: row r = floats r * 4 .. r * 4 + 3).
		float m[16];
		std::memcpy(m, &fbAO.GetCameraViewProjInverse(0), sizeof(m));
		float p[2][3]{};
		for (int k = 0; k < 2; ++k) {
			const float v[4] = { 0.0f, 0.0f, k == 0 ? 0.25f : 0.75f, 1.0f };
			float h[4]{};
			for (int r = 0; r < 4; ++r)
				h[r] = m[r * 4] * v[0] + m[r * 4 + 1] * v[1] + m[r * 4 + 2] * v[2] + m[r * 4 + 3] * v[3];
			for (int i = 0; i < 3; ++i)
				p[k][i] = std::abs(h[3]) > 1e-20f ? h[i] / h[3] : 0.0f;
		}
		const float d[3] = { p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2] };
		const float len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
		if (len > 1e-6f && std::isfinite(len))
			for (int i = 0; i < 3; ++i)
				forward[i] = d[i] / len;
	}
	const bool prevCameraUsable = aoPrevCamera.valid && aoPrevCamera.frame + 1 == frameNow;
	// (stage C, C3) Old arm only: with One Signal for All Effects on, ApplyViewHistoryReset (Prepass) dropped every RTAO history already.
	if (v2 && prevCameraUsable && !Util::ViewHistory::Enabled()) {
		const double dx = cameraPos.x - aoPrevCamera.camera[0], dy = cameraPos.y - aoPrevCamera.camera[1], dz = cameraPos.z - aoPrevCamera.camera[2];
		const float turn = forward[0] * aoPrevCamera.forward[0] + forward[1] * aoPrevCamera.forward[1] + forward[2] * aoPrevCamera.forward[2];
		if (dx * dx + dy * dy + dz * dz > static_cast<double>(kAOCutDistance) * kAOCutDistance || turn < kAOCutCos) {
			aoHistoryValid = false;
			aoDetailHistoryValid = false;
			aoV2Valid = false;
		}
	}
	const bool geometryValid = v2 && prevCameraUsable && aoV2Valid && aoV2Frame + 1 == frameNow && aoV2Width == width && aoV2Height == height;
	const bool historyValid = settings.AOTemporal && aoHistoryValid && aoHistoryFrame + 1 == globals::state->frameCount;
	const bool detailHistoryValid = detail && settings.AOTemporal && aoDetailHistoryValid && aoDetailHistoryFrame + 1 == globals::state->frameCount;
	// (stage C, C4) History registry: RTAO large-scale, detail, Temporal v2 (the checkerboard below).
	if (settings.AOTemporal)
		Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kRtao, !historyValid);
	if (detail && settings.AOTemporal)
		Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kRtaoDetail, !detailHistoryValid);
	if (v2)
		Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kRtaoV2, !geometryValid);
	const std::uint32_t read = aoHistoryIndex, write = aoHistoryIndex ^ 1u;
	const std::uint32_t detailRead = aoDetailHistoryIndex, detailWrite = aoDetailHistoryIndex ^ 1u;
	ID3D11ShaderResourceView* contact = ssgi.contactAoThisFrame;
	const bool debugOverlay = aoDebugView != AODebugView::Off && debugColorUAV;

	AOCompositeCB cb{};
	cb.Size[0] = width;
	cb.Size[1] = height;
	// (46h) The mode of this frame's trace: AOMode outdoors, AOModeInterior indoors.
	cb.Size[2] = (contact ? kAOFlagContact : 0u) | (aoModeThisFrame == static_cast<int>(AOModeKind::Darker) ? kAOFlagDarker : 0u) |
	             (historyValid ? kAOFlagHistory : 0u) | (aoDebugView == AODebugView::Split ? kAOFlagSplit : 0u) |
	             (detail ? (kAOFlagDetail | kAOFlagValidity) : 0u) | (detailHistoryValid ? kAOFlagDetailHistory : 0u);
	if (contact && settings.AOContactOnce)
		cb.Size[2] |= kAOFlagContactOnce;  // (49h)
	// (47k) The Smooth Normals debug view of this frame (AONormalPrepCS), when it was written at this size.
	const bool normalDebug = debugOverlay && aoNormalDebug.srv && aoNormalDebugFrame == globals::state->frameCount && aoNormalDebugWidth == width &&
	                         aoNormalDebugHeight == height;
	if (normalDebug)
		cb.Size[2] |= kAOFlagNormalDebug;
	// (49b) The shaders keep the 49a view numbers: Specular Occlusion is 11 (48o removed "Temporal v2: History", 10, from the menu).
	cb.Size[3] = debugOverlay ? (aoDebugView == AODebugView::SpecularOcclusion ? 11u : static_cast<std::uint32_t>(aoDebugView)) : 0u;
	cb.Params[0] = std::clamp(settings.AOStrength, 0.0f, 2.0f);
	cb.Params[1] = kAOHistoryWeight;
	cb.Params[2] = kAOClampSlack;
	{
		// (46h) The RT weight: the transition's fade (one global hand-off) times RTAO's own fade-in after a gap.
		const std::uint32_t now = globals::state->frameCount;
		if (aoLastCompositeFrame == UINT32_MAX || now - aoLastCompositeFrame > kAOGapFrames)
			aoRampStart = Qpc();
		aoLastCompositeFrame = now;
		aoRamp = static_cast<float>(std::clamp(static_cast<double>(Qpc() - aoRampStart) * QpcMs() / kAOFadeInMs, 0.0, 1.0));
	}
	cb.Params[3] = fade * aoRamp;
	cb.Detail[0] = std::clamp(settings.AODetailStrength, 0.0f, 2.0f);
	cb.Detail[1] = kAONormalPower;  // (47n) Normal-Guided Filter always
	{
		const float4 cameraData = Util::GetCameraData();
		cb.Camera[0] = cameraData.x;
		cb.Camera[1] = cameraData.y;
		cb.Camera[2] = cameraData.z;
		cb.Camera[3] = cameraData.w;
	}
	// (47l) Temporal v2: its flags and constants (the matrices every frame; without last frame's camera its own matrix, unused then).
	if (v2)
		cb.Size[2] |= kAOFlagTemporalV2 | (geometryValid ? kAOFlagGeometryValid : 0u);
	cb.Size[2] |= kAOFlagDynamicHistory;  // (48o) always on;  // (47n) v2: n <= 1 and a 3x3 clamp; the 47k history: half of this frame, no slack
	// (53c) Only Near Hits Shorten the Detail History: the detail term's own flag (this frame's trace wrote the far-only code with the same
	// setting, kAOTraceNearDynamic).
	if (settings.AOSteadyDetail && settings.AOSteadyNearHits)
		cb.Size[2] |= kAOFlagDetailNearDynamic;
	// (47r) RTAO: Filter Only Where Traced: the tile passes' shaders and textures (failing them: everywhere, as 47q); never with a debug view.
	ID3D11ComputeShader *tileMarkCS = nullptr, *tileDistHCS = nullptr, *tileDistVCS = nullptr, *temporalWide = nullptr;
	bool tileSkip = aoDebugView == AODebugView::Off && !debugOverlay && EnsureAOTiles();
	if (tileSkip) {
		tileMarkCS = GetShaderDefined(aoTileMarkCS, kFilter, "RTAOFilterCS (tile mark)", "RTAO_TILE_MARK");
		tileDistHCS = GetShaderDefined(aoTileDistHCS, kFilter, "RTAOFilterCS (tile distance)", "RTAO_TILE_DIST");
		tileDistVCS = GetShaderDefined(aoTileDistVCS, kFilter, "RTAOFilterCS (tile distance, vertical)", "RTAO_TILE_DIST,RTAO_VERTICAL");
		if (v2)
			temporalWide = GetShaderDefined(aoTemporalV2WideCS, L"Data\\Shaders\\RayTracing\\RTAOTemporalCS.hlsl", "RTAOTemporalCS (v2, 16x16)", "RTAO_TEMPORAL_V2,RTAO_WIDE");
		if (!tileMarkCS || !tileDistHCS || !tileDistVCS || (v2 && !temporalWide)) {
			aoTilesFault = "a tile shader did not compile (the filter runs everywhere, as 47q)";
			logger::warn("[RayTracing] RTAO: Filter Only Where Traced: {}", aoTilesFault);
			tileSkip = false;
		}
	}
	if (tileSkip)
		cb.Size[2] |= kAOFlagTileSkip;
	std::memcpy(cb.InvViewProj, &fbAO.GetCameraViewProjInverse(0), sizeof(cb.InvViewProj));
	if (prevCameraUsable)
		std::copy_n(aoPrevCamera.viewProj, 16, cb.PrevViewProj);
	else
		std::memcpy(cb.PrevViewProj, &fbAO.GetCameraViewProj(0), sizeof(cb.PrevViewProj));
	std::memcpy(cb.ViewInverse, &fbAO.GetCameraViewInverse(0), sizeof(cb.ViewInverse));
	cb.CameraDelta[0] = prevCameraUsable ? static_cast<float>(static_cast<double>(cameraPos.x) - aoPrevCamera.camera[0]) : 0.0f;
	cb.CameraDelta[1] = prevCameraUsable ? static_cast<float>(static_cast<double>(cameraPos.y) - aoPrevCamera.camera[1]) : 0.0f;
	cb.CameraDelta[2] = prevCameraUsable ? static_cast<float>(static_cast<double>(cameraPos.z) - aoPrevCamera.camera[2]) : 0.0f;
	{
		const float projY = std::abs(fbAO.GetCameraProj(0)._22);
		cb.CameraDelta[3] = 0.5f * static_cast<float>(height) * (std::isfinite(projY) && projY > 1e-3f ? projY : 1.0f);
	}
	cb.Temporal[0] = kAOMinHistoryWeight;
	cb.Temporal[1] = std::clamp(std::clamp(settings.AORayLength, kAORayLengthMin, kAORayLengthMax) * kAOWorldSigmaShare, 2.0f, 10.0f);
	cb.Temporal[2] = kAOHistoryFixFrames;
	cb.Temporal[3] = kAOMaxHistoryLength;
	cb.Clamp[0] = kAOClampK;
	cb.Clamp[1] = kAOClampMinDetail;
	cb.Clamp[2] = kAOClampMinLarge;
	// (50m) Broad Term: Temporal Checkerboard Reconstruction (RTAOResolveCS), only with a partial broad rate this frame. Its history is
	// last frame's output when that frame ran it at this size and rate, the trace's frame value advanced by one (the lattice sequence),
	// the camera is continuous (no cut) and the geometry it validates against is last frame's (Temporal v2's, or its own without v2).
	// (50r) Fixed on (switch removed). Failed: no pass, no textures, the filters read the raw trace (50l).
	ID3D11ComputeShader* resolveCS = nullptr;
	bool resolve = false;
	if (shape.broadRate > 0 && aoCbFault.empty()) {  // (50r) fixed on
		resolveCS = GetShader(aoResolveCS, L"Data\\Shaders\\RayTracing\\RTAOResolveCS.hlsl", "RTAOResolveCS");
		if (!resolveCS) {
			aoCbFault = "its shader did not compile (the neighbour fill of 50l is used)";
			logger::warn("[RayTracing] RTAO: Broad Term: Temporal Checkerboard Reconstruction: {}", aoCbFault);
		} else {
			resolve = EnsureAOCheckerboard(!v2);
		}
	}
	if (!resolve && (aoCbHistory[0].texture || aoCbHistory[1].texture))
		ReleaseAOCheckerboard();
	if (resolve) {
		bool cut = false;
		if (Util::ViewHistory::Enabled()) {
			cut = Util::ViewHistory::Reset(Util::ViewHistory::Consumer::kScreen);  // (stage C, C3)
		} else if (prevCameraUsable) {
			const double dx = cameraPos.x - aoPrevCamera.camera[0], dy = cameraPos.y - aoPrevCamera.camera[1], dz = cameraPos.z - aoPrevCamera.camera[2];
			const float turn = forward[0] * aoPrevCamera.forward[0] + forward[1] * aoPrevCamera.forward[1] + forward[2] * aoPrevCamera.forward[2];
			cut = dx * dx + dy * dy + dz * dz > static_cast<double>(kAOCutDistance) * kAOCutDistance || turn < kAOCutCos;
		}
		const bool geometryOk = v2 ? geometryValid : aoCbLastOwnGeometry;
		const bool resolveHistory = aoCbValid && aoCbFrame + 1 == frameNow && aoCbRate == shape.broadRate && shape.traceFrame == (aoCbTraceFrame + 1u) % 1024u &&
		                            prevCameraUsable && !cut && geometryOk;
		cb.Detail[2] = static_cast<float>(shape.traceFrame);
		cb.Detail[3] = static_cast<float>(static_cast<std::uint32_t>(shape.broadRate) | (resolveHistory ? 4u : 0u) | (v2 ? 0u : 8u));
		Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kRtaoCheckerboard, !resolveHistory);  // (stage C, C4)
	}
	// (U1-3) RTAOCommon.hlsli kFlagNaMarks: DepthMask's low bits are marks (as this frame's trace read them: its kAOTraceActorMarks), for the
	// same-surface test of a pixel without an answer (NoAnswerFill.hlsli).
	constexpr std::uint32_t kAOFlagNaMarks = 16384u;
	{
		std::uint32_t aoTraceFlags = 0;
		std::memcpy(&aoTraceFlags, &aoInput.constants.params[1], sizeof(aoTraceFlags));
		if (aoTraceFlags & kAOTraceActorMarks)
			cb.Size[2] |= kAOFlagNaMarks;
	}
	aoCB->Update(cb);
	aoPrevCamera.valid = true;
	aoPrevCamera.frame = frameNow;
	std::memcpy(aoPrevCamera.viewProj, &fbAO.GetCameraViewProj(0), sizeof(aoPrevCamera.viewProj));
	aoPrevCamera.camera[0] = cameraPos.x;
	aoPrevCamera.camera[1] = cameraPos.y;
	aoPrevCamera.camera[2] = cameraPos.z;
	std::copy_n(forward, 3, aoPrevCamera.forward);

	// (50p) Capture RTAO Frames: the meta of this frame now (the constants as this frame's passes read them); after the composite the channels
	// are packed into four small textures (RTAOCapturePackCS) and copied, the geometry inputs only on the capture's first frame and when the
	// camera moved. The other filter path runs on the same input into capture-only textures. Nothing of it without a capture.
	const bool capture = aoCapture.Wants();
	const bool captureAlt = capture && EnsureAOCaptureTextures(width, height);
	json captureMeta;
	if (capture) [[unlikely]] {
		json& m = captureMeta;
		m["frame_index"] = frameIndex;
		m["frame_count"] = frameNow;
		m["frame_time_ms_engine"] = RE::GetSecondsSinceLastFrame() * 1000.0f;
		m["trace_frame"] = shape.traceFrame;  // TraceAOCS Params.x (frameIndex % 1024): the lattice and the noise
		m["broad_rate"] = shape.broadRate;     // 0 every pixel, 1 half, 2 one in four
		m["lattice_rule"] =
			"broad (far) sample at pixel (x, y): rate 0 always; rate 1 ((x + y + trace_frame) & 1) == 0; rate 2 quad == [0, 3, 1, 2][trace_frame & 3] "
			"with quad = (x & 1) | ((y & 1) << 1) (TraceAOCS main farHere). Pack1 .b bit 4 (kCapFarHere) records it per pixel.";
		m["trace_flags"] = aoCapTraceFlags;
		m["trace_flags_hex"] = std::format("0x{:08X}", aoCapTraceFlags);
		m["hit_record_this_frame"] = aoCapHitThisFrame;
		m["filter_path"] = fullRes ? "full" : "quarter";
		m["other_path_recorded"] = captureAlt;
		m["other_path"] = fullRes ? "quarter" : "full";
		m["resolve_ran"] = resolve;
		m["resolve_history_valid"] = resolve && (static_cast<std::uint32_t>(cb.Detail[3]) & 4u) != 0u;
		m["temporal_v2"] = v2;
		m["v2_geometry_valid"] = geometryValid;
		m["history_valid"] = historyValid;
		m["detail"] = detail;
		m["detail_history_valid"] = detailHistoryValid;
		m["tile_skip"] = tileSkip;
		m["composite_flags"] = cb.Size[2];
		m["composite_flags_hex"] = std::format("0x{:08X}", cb.Size[2]);
		m["internal_resolution"] = { width, height };
		m["output_resolution"] = { globals::state->screenSize.x, globals::state->screenSize.y };
		m["interior"] = Util::IsInterior();
		m["spec_occ_paused"] = aoCapHitThisFrame && settings.AOSpecOcc;
		{
			const auto jitter = globals::features::upscaling.jitter;
			m["jitter"] = { jitter.x, jitter.y };  // Upscaling's this frame (pixels, as NRD gets it)
		}
		{
			json cam;
			float mat[16];
			cam["position_world"] = { cameraPos.x, cameraPos.y, cameraPos.z };
			cam["forward"] = { forward[0], forward[1], forward[2] };
			std::memcpy(mat, &fbAO.GetCameraView(0), sizeof(mat));
			cam["view"] = Matrix16(mat);
			std::memcpy(mat, &fbAO.GetCameraProj(0), sizeof(mat));
			cam["proj"] = Matrix16(mat);
			std::memcpy(mat, &fbAO.GetCameraViewProj(0), sizeof(mat));
			cam["view_proj"] = Matrix16(mat);
			std::memcpy(mat, &fbAO.GetCameraViewProjUnjittered(0), sizeof(mat));
			cam["view_proj_unjittered"] = Matrix16(mat);
			cam["inv_view_proj"] = Matrix16(cb.InvViewProj);
			cam["prev_view_proj"] = Matrix16(cb.PrevViewProj);  // last frame's (jittered, relative to its own camera); this frame's when none
			cam["prev_usable"] = prevCameraUsable;
			cam["camera_delta"] = { cb.CameraDelta[0], cb.CameraDelta[1], cb.CameraDelta[2] };
			m["camera"] = std::move(cam);
		}
		const auto& tc = aoInput.constants;
		m["trace_constants"] = { { "params", { tc.params[0], tc.params[1], tc.params[2], tc.params[3] } }, { "fade", { tc.fade[0], tc.fade[1], tc.fade[2], tc.fade[3] } },
			{ "extra", { tc.extra[0], tc.extra[1], tc.extra[2], tc.extra[3] } }, { "rect", { tc.rect[0], tc.rect[1], tc.rect[2], tc.rect[3] } },
			{ "render_size", { tc.renderSize[0], tc.renderSize[1] } } };
		m["settings"] = { { "AOQuality", settings.AOQuality }, { "AOBroadRate", aoTier.broadRate }, { "AODetailRays", aoTier.detailRays },
			{ "AODistance", aoTier.distance }, { "AOTemporalV2", aoTier.temporalV2 }, { "AOSmoothNormals", aoTier.smoothNormals },
			{ "AOFullResFilter", aoTier.fullResFilter }, { "AOCheckerboardResolve", "(50r) fixed" },
			{ "AONoiseOnTracedGrid", "(50r) fixed" }, { "AORayLength", settings.AORayLength },
			{ "AODetailLength", settings.AODetailLength }, { "AOStrength", settings.AOStrength }, { "AODetailStrength", settings.AODetailStrength },
			{ "AOAlphaBudget", settings.AOAlphaBudget }, { "AOSpecOcc", settings.AOSpecOcc }, { "AOMode", settings.AOMode }, { "AOModeInterior", settings.AOModeInterior },
			{ "AOSteadyDetail", settings.AOSteadyDetail }, { "AOSteadyOwnBody", settings.AOSteadyOwnBody }, { "AOSteadyNearHits", settings.AOSteadyNearHits },
			{ "ao_mode_this_frame", aoModeThisFrame }, { "debug_view", static_cast<int>(aoDebugView) } };
		m["note"] =
			"Slim format (RTAOCapturePackCS): Pack0 RGBA8 = the raw trace (r far sample 1 open / 0 blocked, g RT weight, b 0.4 x far weight + 0.6 moving "
			"flag (53c: or 115 / 127 / 139 = far weight 0 / 0.5 / 1 with a moving occluder beyond the detail length only, trace flag 0x20000), a near "
			"visibility); Pack1 RGBA8 = rg the long ray's blocker distance / ray length in 16 bits (r high byte, 65535 not blocked), b flags "
			"(1 long ray, 2 character, 4 far sample here, 8 segment fallback, 16 near blocked, 32 dynamic, 64 traced) / 255, a Temporal v2 history "
			"length; Pack2 RGBA8 = r RTAOResolveCS far sample, g its age / 255 (255 none), b the filtered broad term (filter_path), a the other filter "
			"path; Pack3 RG8 = r the broad term after the history, g the final AO (occlusion = 1 - visibility, what the lighting reads). A pass that did "
			"not run reads 0 (see resolve_ran / temporal_v2 / other_path_recorded / hit_record_this_frame). Geometry (geometry_recorded): t0 DepthMask "
			"(|value| = the trace's depth), t1 NormalRoughness, t2 Motion, x0 AONormals (packed octahedral smooth normal, TraceAOCS t5).";
	}

	ID3D11ShaderResourceView* nullSrvs[6]{};
	ID3D11UnorderedAccessView* nullUavs[3]{};
	auto clear = [&]() {
		context->CSSetShaderResources(0, 6, nullSrvs);
		context->CSSetUnorderedAccessViews(0, 3, nullUavs, nullptr);
	};
	auto dispatch = [&](ID3D11ComputeShader* a_shader, std::initializer_list<ID3D11ShaderResourceView*> a_srvs,
						std::initializer_list<ID3D11UnorderedAccessView*> a_uavs, UINT a_x, UINT a_y) {
		context->CSSetShaderResources(0, static_cast<UINT>(a_srvs.size()), a_srvs.begin());
		context->CSSetUnorderedAccessViews(0, static_cast<UINT>(a_uavs.size()), a_uavs.begin(), nullptr);
		context->CSSetShader(a_shader, nullptr, 0);
		context->Dispatch(a_x, a_y, 1);
		clear();
	};
	clear();
	timers->Begin(Util::GpuBucket::RayTracingAO);
	ID3D11Buffer* cbs[1] = { aoCB->CB() };
	context->CSSetConstantBuffers(0, 1, cbs);
	// (U1-3) t11 the raw trace (RTAOCommon.hlsli NaRaw: its no-answer code, where a pass's t0 is another input), t12 DepthMask (the marks) for
	// every pass below up to the composite.
	{
		ID3D11ShaderResourceView* naViews[2] = { backend.AORawSRV(), backend.DepthMaskSRV() };
		context->CSSetShaderResources(11, 2, naViews);
	}
	if (tileSkip) {
		// 1b. (47r) Which 8x8 tiles were traced, then the distance (tiles) to the nearest one; t10 for every pass below.
		const UINT tw = (width + 7) / 8, th = (height + 7) / 8;
		dispatch(tileMarkCS, { backend.AORawSRV() }, { aoTileMark.uav.get() }, tw, th);
		ID3D11ShaderResourceView* tileIn = aoTileMark.srv.get();
		context->CSSetShaderResources(6, 1, &tileIn);
		dispatch(tileDistHCS, {}, { aoTileH.uav.get() }, (tw + 7) / 8, (th + 7) / 8);
		tileIn = aoTileH.srv.get();
		context->CSSetShaderResources(6, 1, &tileIn);
		dispatch(tileDistVCS, {}, { aoTileDist.uav.get() }, (tw + 7) / 8, (th + 7) / 8);
		ID3D11ShaderResourceView* tileViews[2] = { nullptr, nullptr };
		context->CSSetShaderResources(6, 1, tileViews);
		ID3D11ShaderResourceView* distView = aoTileDist.srv.get();
		context->CSSetShaderResources(10, 1, &distView);
	}
	// 1c. (50m) Broad Term: Temporal Checkerboard Reconstruction: the far input of the filters below (down / up / full horizontal) with
	//     every pixel filled (traced: this frame's sample; not traced: its own reprojected sample, or weight 0 = 50l's neighbour fill).
	//     The detail filter, the history pass and the composite keep reading the raw trace.
	ID3D11ShaderResourceView* farInput = backend.AORawSRV();
	if (resolve) {
		const std::uint32_t cbRead = aoCbIndex, cbWrite = aoCbIndex ^ 1u;
		dispatch(resolveCS,
			{ backend.AORawSRV(), aoCbHistory[cbRead].srv.get(), motion.SRV, v2 ? aoV2Geometry[aoV2Index].srv.get() : aoCbGeometry[cbRead].srv.get(), depth.depthSRV,
				normal.SRV },
			{ aoCbHistory[cbWrite].uav.get(), v2 ? nullptr : aoCbGeometry[cbWrite].uav.get() }, groupsX, groupsY);
		farInput = aoCbHistory[cbWrite].srv.get();
		aoCbIndex = cbWrite;
		aoCbValid = true;
		aoCbFrame = frameNow;
		aoCbTraceFrame = shape.traceFrame;
		aoCbRate = shape.broadRate;
		aoCbLastOwnGeometry = !v2;
	} else {
		aoCbValid = false;
	}
	if (fullRes) {
		// 2. (46t) Full render resolution: a separable 21-tap edge-aware filter (plane-predicted depth, normal), with two
		//    scales weighted by the far samples' weights.
		dispatch(fullH, { farInput, depth.depthSRV, normal.SRV }, { aoFullTemp.uav.get() }, groupsX, groupsY);
		dispatch(fullV, { nullptr, depth.depthSRV, normal.SRV, nullptr, nullptr, aoFullTemp.srv.get() }, { aoFiltered.uav.get() }, groupsX, groupsY);
	} else {
		// 2. (46t) The quarter-resolution chain with the far samples' weights (two scales) and normal-guided taps.
		dispatch(down, { farInput, depth.depthSRV, normal.SRV }, { aoLoW.uav.get(), aoLoDepth.uav.get(), aoLoNormal.uav.get() }, loX, loY);
		dispatch(blurH, { nullptr, nullptr, nullptr, aoLoDepth.srv.get(), aoLoNormal.srv.get(), aoLoW.srv.get() }, { aoLoWBlur.uav.get() }, loX, loY);
		dispatch(blurV, { nullptr, nullptr, nullptr, aoLoDepth.srv.get(), aoLoNormal.srv.get(), aoLoWBlur.srv.get() }, { aoLoW.uav.get() }, loX, loY);
		dispatch(up, { farInput, depth.depthSRV, normal.SRV, aoLoDepth.srv.get(), aoLoNormal.srv.get(), aoLoW.srv.get() }, { aoFiltered.uav.get() },
			groupsX, groupsY);
	}
	if (captureAlt) [[unlikely]] {
		// (50p) Capture RTAO Frames: the other filter path on the same far input, into capture-only textures (nothing below reads them). The
		// quarter chain borrows aoLoDepth / aoLoNormal, which the full-resolution path that ran does not use.
		if (fullRes) {
			auto* altDown = GetShaderDefined(aoFDownCS, kFilter, "RTAOFilterCS (down)", "RTAO_DOWN");
			auto* altBlurH = GetShaderDefined(aoFBlurHCS, kFilter, "RTAOFilterCS (blur)", "RTAO_BLUR");
			auto* altBlurV = GetShaderDefined(aoFBlurVCS, kFilter, "RTAOFilterCS (blur, vertical)", "RTAO_BLUR,RTAO_VERTICAL");
			auto* altUp = GetShaderDefined(aoFUpCS, kFilter, "RTAOFilterCS (up)", "RTAO_UP");
			if (altDown && altBlurH && altBlurV && altUp) {
				dispatch(altDown, { farInput, depth.depthSRV, normal.SRV }, { aoCapLoW.uav.get(), aoLoDepth.uav.get(), aoLoNormal.uav.get() }, loX, loY);
				dispatch(altBlurH, { nullptr, nullptr, nullptr, aoLoDepth.srv.get(), aoLoNormal.srv.get(), aoCapLoW.srv.get() }, { aoCapLoWBlur.uav.get() }, loX, loY);
				dispatch(altBlurV, { nullptr, nullptr, nullptr, aoLoDepth.srv.get(), aoLoNormal.srv.get(), aoCapLoWBlur.srv.get() }, { aoCapLoW.uav.get() }, loX, loY);
				dispatch(altUp, { farInput, depth.depthSRV, normal.SRV, aoLoDepth.srv.get(), aoLoNormal.srv.get(), aoCapLoW.srv.get() }, { aoCapAltFiltered.uav.get() },
					groupsX, groupsY);
			}
		} else {
			auto* altH = GetShaderDefined(aoFFullHCS, kFilter, "RTAOFilterCS (full, horizontal)", "RTAO_FULL");
			auto* altV = GetShaderDefined(aoFFullVCS, kFilter, "RTAOFilterCS (full, vertical)", "RTAO_FULL,RTAO_VERTICAL");
			if (altH && altV) {
				dispatch(altH, { farInput, depth.depthSRV, normal.SRV }, { aoCapFullTemp.uav.get() }, groupsX, groupsY);
				dispatch(altV, { nullptr, depth.depthSRV, normal.SRV, nullptr, nullptr, aoCapFullTemp.srv.get() }, { aoCapAltFiltered.uav.get() }, groupsX, groupsY);
			}
		}
	}
	// 3. Optional: the clamped history (after the spatial filter; the history is held inside this frame's filtered
	//    3x3 range plus a small slack). Temporal off: the filtered result is used as it is.
	DenoiseTexture* blended = &aoFiltered;
	DenoiseTexture* detailBlended = detail ? &aoDetailFiltered : nullptr;
	ID3D11SamplerState* sampler = aoLinearSampler.get();
	context->CSSetSamplers(0, 1, &sampler);
	if (v2) {
		// (47l) Temporal v2: the detail term's spatial filter first, then one pass blends both terms with their histories (history
		// lengths, our own last-frame geometry for the disocclusion test, statistical clamp of each term, history fix) and
		// writes this frame's geometry and lengths for the next one. Nothing is blurred after it.
		if (detail)
			dispatch(detailCS, { backend.AORawSRV(), depth.depthSRV, normal.SRV }, { aoDetailFiltered.uav.get() }, groupsX, groupsY);
		const std::uint32_t v2Read = aoV2Index, v2Write = aoV2Index ^ 1u;
		// (47n) t9: the raw trace (its moving-occluder flag); u4: the "Temporal v2: History" debug view ((48o) gone: never bound).
		ID3D11ShaderResourceView* srvs[10] = { aoFiltered.srv.get(), aoHistory[read].srv.get(), motion.SRV, detail ? aoDetailFiltered.srv.get() : nullptr,
			detail ? aoDetailHistory[detailRead].srv.get() : nullptr, aoV2Length[v2Read].srv.get(), aoV2Geometry[v2Read].srv.get(), depth.depthSRV, normal.SRV,
			backend.AORawSRV() };
		ID3D11UnorderedAccessView* uavs[5] = { aoHistory[write].uav.get(), detail ? aoDetailHistory[detailWrite].uav.get() : nullptr,
			aoV2Length[v2Write].uav.get(), aoV2Geometry[v2Write].uav.get(), nullptr };
		context->CSSetShaderResources(0, 10, srvs);
		context->CSSetUnorderedAccessViews(0, 5, uavs, nullptr);
		// (47r) With Filter Only Where Traced: 16x16 groups (the same per-pixel work, less of the apron loaded twice).
		if (tileSkip) {
			context->CSSetShader(temporalWide, nullptr, 0);
			context->Dispatch((width + 15) / 16, (height + 15) / 16, 1);
		} else {
			context->CSSetShader(temporalV2, nullptr, 0);
			context->Dispatch(groupsX, groupsY, 1);
		}
		ID3D11ShaderResourceView* nullSrvs10[10]{};
		ID3D11UnorderedAccessView* nullUavs5[5]{};
		context->CSSetShaderResources(0, 10, nullSrvs10);
		context->CSSetUnorderedAccessViews(0, 5, nullUavs5, nullptr);
		blended = &aoHistory[write];
		aoHistoryIndex = write;
		aoHistoryValid = true;
		aoHistoryFrame = frameNow;
		if (detail) {
			detailBlended = &aoDetailHistory[detailWrite];
			aoDetailHistoryIndex = detailWrite;
			aoDetailHistoryValid = true;
			aoDetailHistoryFrame = frameNow;
		} else {
			aoDetailHistoryValid = false;
		}
		aoV2Index = v2Write;
		aoV2Valid = true;
		aoV2Frame = frameNow;
	} else if constexpr (Settings::AOTemporal) {
		aoV2Valid = false;  // (47l)
		dispatch(temporal, { aoFiltered.srv.get(), aoHistory[read].srv.get(), motion.SRV, backend.AORawSRV() }, { aoHistory[write].uav.get() }, groupsX, groupsY);
		blended = &aoHistory[write];
		aoHistoryIndex = write;
		aoHistoryValid = true;
		aoHistoryFrame = globals::state->frameCount;
	} else {
		aoHistoryValid = false;
		aoV2Valid = false;  // (47l)
	}
	if (v2) {
		// (47l) The detail term was done above.
	} else if (detail) {
		// (46t) The detail term: this frame's near rays, 5x5 edge-aware at full resolution, then its own clamped history.
		dispatch(detailCS, { backend.AORawSRV(), depth.depthSRV, normal.SRV }, { aoDetailFiltered.uav.get() }, groupsX, groupsY);
		if constexpr (Settings::AOTemporal) {
			dispatch(detailTemporal, { aoDetailFiltered.srv.get(), aoDetailHistory[detailRead].srv.get(), motion.SRV, backend.AORawSRV() },
				{ aoDetailHistory[detailWrite].uav.get() }, groupsX, groupsY);
			detailBlended = &aoDetailHistory[detailWrite];
			aoDetailHistoryIndex = detailWrite;
			aoDetailHistoryValid = true;
			aoDetailHistoryFrame = globals::state->frameCount;
		} else {
			aoDetailHistoryValid = false;
		}
	} else {
		aoDetailHistoryValid = false;
	}
	ID3D11SamplerState* nullSampler = nullptr;
	context->CSSetSamplers(0, 1, &nullSampler);
	// 4. The mix with SSGI's AO into the texture its consumers read (DeferredComposite, SSRT) for this frame.
	{
		// (U1-3) t13 / t14: this frame's filtered textures, read at a pixel without an answer (the history passes keep its value out of their
		// history: RTAOCompositeCS NaFiltered / NaDetailFiltered).
		ID3D11ShaderResourceView* naFiltered[2] = { aoFiltered.srv.get(), detail ? aoDetailFiltered.srv.get() : nullptr };
		context->CSSetShaderResources(13, 2, naFiltered);
	}
	dispatch(composite, { blended->srv.get(), backend.AORawSRV(), ssgi.GetOwnAoSRV(), contact, detailBlended ? detailBlended->srv.get() : nullptr,
							normalDebug ? aoNormalDebug.srv.get() : nullptr },
		{ aoOut.uav.get(), debugOverlay ? debugColorUAV.get() : nullptr, NaCounterUAV() }, groupsX, groupsY);  // (U1-3) u2: the no-answer counts
	{
		ID3D11ShaderResourceView* nullNa[2]{};
		context->CSSetShaderResources(11, 2, nullNa);  // (U1-3)
		context->CSSetShaderResources(13, 2, nullNa);  // (U1-3)
	}
	if (capture) [[unlikely]] {
		// (50p) Capture RTAO Frames: pack this frame's channels (still under this frame's constants, b0), then record the packs and, on the first
		// frame / after a camera move, the geometry inputs.
		static constexpr float kAOCapMove = 0.5f;         // units (about 7 mm): a still camera's float noise stays below
		static constexpr float kAOCapTurnCos = 0.9999996f;  // cos(0.05 degrees)
		bool packed = false;
		if (aoCapPack[0].uav && aoCapPack[3].uav) {
			if (auto* pack = GetShader(aoCapPackCS, L"Data\\Shaders\\RayTracing\\RTAOCapturePackCS.hlsl", "RTAOCapturePackCS")) {
				ID3D11ShaderResourceView* packIn[8] = { backend.AORawSRV(), aoCapHitThisFrame ? backend.AOBentSRV() : nullptr,
					v2 ? aoV2Length[aoV2Index].srv.get() : nullptr, resolve ? aoCbHistory[aoCbIndex].srv.get() : nullptr, aoFiltered.srv.get(),
					captureAlt ? aoCapAltFiltered.srv.get() : nullptr, blended->srv.get(), aoOut.srv.get() };
				ID3D11UnorderedAccessView* packOut[4] = { aoCapPack[0].uav.get(), aoCapPack[1].uav.get(), aoCapPack[2].uav.get(), aoCapPack[3].uav.get() };
				context->CSSetShaderResources(0, 8, packIn);
				context->CSSetUnorderedAccessViews(0, 4, packOut, nullptr);
				context->CSSetShader(pack, nullptr, 0);
				context->Dispatch(groupsX, groupsY, 1);
				ID3D11ShaderResourceView* nullIn[8]{};
				ID3D11UnorderedAccessView* nullOut[4]{};
				context->CSSetShaderResources(0, 8, nullIn);
				context->CSSetUnorderedAccessViews(0, 4, nullOut, nullptr);
				packed = true;
			}
		}
		const float dx = cameraPos.x - aoCapGeomPos[0], dy = cameraPos.y - aoCapGeomPos[1], dz = cameraPos.z - aoCapGeomPos[2];
		const float turn = forward[0] * aoCapGeomForward[0] + forward[1] * aoCapGeomForward[1] + forward[2] * aoCapGeomForward[2];
		const bool geometry = !aoCapGeomValid || dx * dx + dy * dy + dz * dz > kAOCapMove * kAOCapMove || turn < kAOCapTurnCos;
		if (geometry) {
			aoCapGeomValid = true;
			aoCapGeomPos[0] = cameraPos.x;
			aoCapGeomPos[1] = cameraPos.y;
			aoCapGeomPos[2] = cameraPos.z;
			std::copy_n(forward, 3, aoCapGeomForward);
		}
		static constexpr const char* kSrvNames[3] = { "DepthMask", "NormalRoughness", "Motion" };
		static constexpr const char* kUavNames[4] = { "Pack0", "Pack1", "Pack2", "Pack3" };
		ID3D11ShaderResourceView* srvs[3] = { backend.DepthMaskSRV(), normal.SRV, motion.SRV };
		ID3D11UnorderedAccessView* uavs[4] = { aoCapPack[0].uav.get(), aoCapPack[1].uav.get(), aoCapPack[2].uav.get(), aoCapPack[3].uav.get() };
		RayTracingPointCapture::Dispatch d;
		d.shaderFile = "TraceAOCS (D3D12) + RTAOResolveCS / RTAOFilterCS / RTAOTemporalCS / RTAOCompositeCS -> RTAOCapturePackCS";
		d.defines = fullRes ? "RTAO_FULL" : "RTAO_DOWN,RTAO_BLUR,RTAO_UP";
		d.width = width;
		d.height = height;
		d.cb0 = &cb;
		d.cb0Bytes = sizeof(cb);
		d.cb0Name = "AOCompositeCB";
		d.cb1 = &aoInput.constants;
		d.cb1Bytes = sizeof(aoInput.constants);
		d.cb1Name = "AOTraceConstants";
		d.srvs = srvs;
		d.srvCount = geometry ? 3u : 0u;
		d.uavs = uavs;
		d.uavCount = packed ? 4u : 0u;
		d.srvNames = kSrvNames;
		d.uavNames = kUavNames;
		d.skipUav = -1;
		captureMeta["geometry_recorded"] = geometry;
		captureMeta["packed"] = packed;
		d.meta = std::move(captureMeta);
		aoCapture.BeforeDispatch(frameNow, d);
		if (geometry && backend.HasAONormalTexture() && backend.AONormalUAV())
			aoCapture.CopyExtra(backend.AONormalUAV(), true, "AONormals", "x0");
		aoCapture.AfterDispatch();  // the packs
	}
	if (tileSkip) {
		ID3D11ShaderResourceView* nullTile = nullptr;
		context->CSSetShaderResources(10, 1, &nullTile);
	}
	// 5. (49a) RT Specular Occlusion: this frame's bent normal, blurred for the deferred composite (after the mix: its debug view
	//    reads the final AO). Same constant buffer (b0).
	if (specOccTracedThisFrame && backend.AOBentSRV())
		RunSpecOcc(context, depth.depthSRV, normal.SRV, debugOverlay && aoDebugView == AODebugView::SpecularOcclusion);
	specOccTracedThisFrame = false;
	timers->End(Util::GpuBucket::RayTracingAO);
	ID3D11Buffer* nullCb[1]{};
	context->CSSetConstantBuffers(0, 1, nullCb);
	context->CSSetShader(nullptr, nullptr, 0);

	ssgi.aoOverride = aoOut.srv.get();
	aoComposited = true;
	ScheduleDone(Schedule::Step::kAO);  // (S3.3 C2) the D3D12 list waited for (aoFence_) and filtered
	aoDebugDrawn = debugOverlay;
	// (46t) F7: what this composite used.
	aoLastFilter = fullRes ? 2 : 1;
	aoLastDetailRays = detail ? shape.detailRays : 0;
	aoLastDetailLength = detail ? shape.detailLength : 0.0f;
	aoLastNormalGuided = 1;
	aoLastAlphaBudget = shape.alphaBudget;
	aoCpuMs += static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
}

// ---------------------------------------------------------------------------------------------
// (49a) RT Specular Occlusion (S1)
// ---------------------------------------------------------------------------------------------

bool RayTracing::EnsureSpecOcc(std::uint32_t a_width, std::uint32_t a_height)
{
	if (specOccOut.texture && specOccWidth == a_width && specOccHeight == a_height)
		return true;
	ReleaseSpecOcc();
	if (!CreateDenoiseTexture(this, specOccTemp.texture, specOccTemp.srv, specOccTemp.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing Specular Occlusion Temp") ||
		!CreateDenoiseTexture(this, specOccOut.texture, specOccOut.srv, specOccOut.uav, a_width, a_height, DXGI_FORMAT_R8G8B8A8_UNORM, "RayTracing Specular Occlusion")) {
		ReleaseSpecOcc();
		return false;
	}
	specOccWidth = a_width;
	specOccHeight = a_height;
	specOccBytes = static_cast<std::uint64_t>(a_width) * a_height * 8;
	d3d11Bytes += specOccBytes;
	return true;
}

void RayTracing::ReleaseSpecOcc()
{
	specOccTemp = {};
	specOccOut = {};
	specOccWidth = specOccHeight = 0;
	d3d11Bytes -= std::min(d3d11Bytes, specOccBytes);
	specOccBytes = 0;
	specOccFrame = UINT32_MAX;
}

void RayTracing::RunSpecOcc(ID3D11DeviceContext* a_context, ID3D11ShaderResourceView* a_depth, ID3D11ShaderResourceView* a_normal, bool a_debug)
{
	if (!specOccFault.empty())
		return;
	auto* h = GetShader(specOccHCS, L"Data\\Shaders\\RayTracing\\RTSpecOccCS.hlsl", "RTSpecOccCS (horizontal)");
	auto* v = GetShaderDefined(specOccVCS, L"Data\\Shaders\\RayTracing\\RTSpecOccCS.hlsl", "RTSpecOccCS (vertical)", "RTSO_VERTICAL");
	if (!h || !v) {
		specOccFault = "its blur shader did not compile (see the log)";
		logger::warn("[RayTracing] RT Specular Occlusion: {}", specOccFault);
		return;
	}
	if (!EnsureSpecOcc(aoWidth, aoHeight)) {
		specOccFault = "could not create its blur textures";
		logger::warn("[RayTracing] RT Specular Occlusion: {}", specOccFault);
		return;
	}
	const UINT groupsX = (aoWidth + 7) / 8, groupsY = (aoHeight + 7) / 8;
	ID3D11ShaderResourceView* nullSrvs[4]{};
	ID3D11UnorderedAccessView* nullUavs[2]{};
	ID3D11ShaderResourceView* srvH[3] = { backend.AOBentSRV(), a_depth, a_normal };
	ID3D11UnorderedAccessView* uavH[1] = { specOccTemp.uav.get() };
	a_context->CSSetShaderResources(0, 3, srvH);
	a_context->CSSetUnorderedAccessViews(0, 1, uavH, nullptr);
	a_context->CSSetShader(h, nullptr, 0);
	a_context->Dispatch(groupsX, groupsY, 1);
	a_context->CSSetShaderResources(0, 4, nullSrvs);
	a_context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
	ID3D11ShaderResourceView* srvV[4] = { specOccTemp.srv.get(), a_depth, a_normal, aoOut.srv.get() };
	ID3D11UnorderedAccessView* uavV[2] = { specOccOut.uav.get(), a_debug ? debugColorUAV.get() : nullptr };
	a_context->CSSetShaderResources(0, 4, srvV);
	a_context->CSSetUnorderedAccessViews(0, 2, uavV, nullptr);
	a_context->CSSetShader(v, nullptr, 0);
	a_context->Dispatch(groupsX, groupsY, 1);
	a_context->CSSetShaderResources(0, 4, nullSrvs);
	a_context->CSSetUnorderedAccessViews(0, 2, nullUavs, nullptr);
	specOccFrame = globals::state->frameCount;
}

void RayTracing::BindSpecOccComposite(ID3D11DeviceContext* a_context)
{
	// This frame's blur only (the composite runs in the same frame, after DrawAmbientOcclusion); anything else: the scalar AO.
	const bool on = settings.AOSpecOcc && specOccOut.srv && specOccFrame == globals::state->frameCount;
	SpecOccCompositeCB cb{};
	cb.On = on ? 1u : 0u;
	cb.Strength = std::clamp(settings.AOSpecOccStrength, 0.0f, 1.0f);
	if (specOccCB) {
		specOccCB->Update(cb);
		ID3D11Buffer* buffer = specOccCB->CB();
		a_context->CSSetConstantBuffers(2, 1, &buffer);
	}
	ID3D11ShaderResourceView* srv = on ? specOccOut.srv.get() : nullptr;
	a_context->CSSetShaderResources(21, 1, &srv);
}

bool RayTracing::SunOwnerArea(float o_rect[4], float& o_band, float& o_fade) const
{
	// (A1) Only a sun mask Ray Tracing wrote this frame (sunMaskWrittenThisFrame, reset at the frame start and behind loading screens):
	// the area and fade are the ones CombineCS used for it (pending.cbBytes holds that frame's CombineCB until the next trace).
	if (!loaded || !sunMaskWrittenThisFrame)
		return false;
	CombineCB cb;
	std::memcpy(&cb, pending.cbBytes.data(), sizeof(cb));
	std::copy_n(cb.Rect, 4, o_rect);
	o_band = cb.Band[0];
	o_fade = std::clamp(cb.Extra[0], 0.0f, 1.0f);
	return o_fade > 0.0f;
}

bool RayTracing::AoDirectOwnerCompiled() const
{
	// (A1 item 1) Ray Tracing and Screen Space GI loaded and the switch on; nothing per frame here (Lighting decides per light).
	return loaded && OcclusionOwners::settings.AoRtOwnsDirect && globals::features::screenSpaceGI.loaded;
}


// ---------------------------------------------------------------------------------------------
// (46c) Interiors
// ---------------------------------------------------------------------------------------------

// (49b) RT fog / particles (TraceFogCS on the D3D12 side, VolumetricFogRTVisibilityCS in Exponential Height Fog)
void RayTracing::PrepareFogGrid(RayTracingRT::FrameInput& a_input, bool a_sun)
{
	a_input.fog = nullptr;
	fogInput.thisFrame = false;  // (R8)
	fogInput.water = false;
	if (!globals::state)
		return;
	const std::uint32_t frame = globals::state->frameCount;
	const FogGridInfo g = fogGrid;
	// The grid the fog built last frame (it builds after this prepass); a pause in its builds = no RT fog until it builds again.
	if (g.frame == UINT32_MAX || frame - g.frame > 1u || g.x == 0 || g.y == 0 || g.z == 0)
		return;
	// (R8) Fog This Frame: the grid was published for this frame (EHF's EarlyPrepass); one published last frame is not traced.
	if (g.thisFrame && g.frame != frame)
		return;
	const bool sun = a_sun && g.sun;
	const bool lights = g.lights && a_input.pointLights != nullptr;
	if (!sun && !lights)
		return;
	// The textures exist once the fog created its volumes (EnsureFogResources); here only when Ray Tracing started after that (once).
	if (!backend.FogTexturesReady(g.x, g.y, g.z) && !backend.EnsureFogTextures(g.x, g.y, g.z))
		return;
	auto& c = fogInput.constants;
	std::memcpy(c.invViewProj, a_input.constants.invViewProj, sizeof(c.invViewProj));
	c.toSun[0] = a_input.constants.toSun[0];
	c.toSun[1] = a_input.constants.toSun[1];
	c.toSun[2] = a_input.constants.toSun[2];
	c.toSun[3] = kMaxRayLength;
	const bool interior = Util::IsInterior();
	c.grid[0] = g.x;
	c.grid[1] = g.y;
	c.grid[2] = g.z;
	c.grid[3] = (interior ? RayTracingRT::kFogFlagInterior : 0u) | (NewRayStart() ? RayTracingRT::kFogFlagRayStart : 0u) |
	            (NewCharacterTable() ? RayTracingRT::kFogFlagCharTable : 0u);  // (R1 / R2)
	if (g.thisFrame)
		c.grid[3] |= RayTracingRT::kFogFlagRest;  // (R8, spec-r6-r8 4.2.5) three lights + the rest ratio
	c.zParams[0] = g.zParams[0];
	c.zParams[1] = g.zParams[1];
	c.zParams[2] = g.zParams[2];
	c.zParams[3] = std::clamp(fade, 0.0f, 1.0f);
	const auto cameraData = Util::GetCameraData();
	c.camera[0] = cameraData.x;
	c.camera[1] = cameraData.z;
	c.camera[2] = cameraData.w;
	c.camera[3] = static_cast<float>(frame % 65536u);
	const auto* point = a_input.pointLights;
	if (sun || !point)
		std::copy_n(a_input.constants.rect, 4, c.rect);
	else
		std::copy_n(point->constants.rect, 4, c.rect);
	c.lights[0] = point ? static_cast<float>(point->scan) : 0.0f;  // (53t) params[0] also carries the second flag word now
	c.lights[1] = kHandOffBand;
	c.lights[2] = 2.0f;  // ray start offset (units): the froxel point is in the air, this only steps off a surface it may sit on
	c.lights[3] = point ? point->constants.bounds[2] : 0.0f;
	c.bounds[0] = point ? point->constants.bounds[0] : 0.0f;
	c.bounds[1] = point ? point->constants.bounds[1] : 0.0f;
	c.bounds[2] = c.bounds[3] = 0.0f;
	c.renderSize[0] = static_cast<float>(a_input.renderWidth);
	c.renderSize[1] = static_cast<float>(a_input.renderHeight);
	c.renderSize[2] = a_input.renderWidth ? 1.0f / static_cast<float>(a_input.renderWidth) : 0.0f;
	c.renderSize[3] = a_input.renderHeight ? 1.0f / static_cast<float>(a_input.renderHeight) : 0.0f;
	fogInput.sun = sun;
	fogInput.lights = lights;
	fogInput.alpha = sun || (point && point->alpha);
	fogInput.thisFrame = g.thisFrame;  // (R8) submitted right behind the point lights
	fogInput.set = frame & 1u;
	a_input.fog = &fogInput;
}

void RayTracing::NoteFogTraced(const RayTracingRT::FrameInput& a_input, bool a_traced)
{
	if (!globals::state)
		return;
	const auto& st = backend.GetStats();
	const std::int64_t now = Qpc();
	if (fogCountStart == 0)
		fogCountStart = now;
	// (R8) Water This Frame: the water draws of this frame wait for this fence and read the water's own lights.
	if (a_traced && a_input.fog && st.fogTracedLastFrame && st.waterOwnLastFrame) {
		waterOwnFrame = globals::state->frameCount;
		waterOwnFence = st.fogFenceLastFrame;
	}
	if (a_traced && a_input.fog && st.fogTracedLastFrame) {
		auto& r = fogRecord[st.fogSetLastFrame & 1u];
		r.frame = globals::state->frameCount;
		r.sun = st.fogSunLastFrame;
		r.lights = st.fogLightsLastFrame;
		r.grid[0] = a_input.fog->constants.grid[0];
		r.grid[1] = a_input.fog->constants.grid[1];
		r.grid[2] = a_input.fog->constants.grid[2];
		r.fence = st.fogFenceLastFrame;
		r.thisFrame = st.fogThisFrameLastFrame;  // (R8)
		if (r.thisFrame)
			ScheduleDone(Schedule::Step::kFogThisFrame);  // (R8) S7b: submitted behind the point lights, before its reader this frame
		fogSunFrames += r.sun ? 1u : 0u;
		fogLightFrames += r.lights ? 1u : 0u;
	}
	if (static_cast<double>(now - fogCountStart) * QpcMs() >= 1000.0) {
		fogShownSun = fogSunFrames;
		fogShownLights = fogLightFrames;
		fogSunFrames = fogLightFrames = 0;
		fogCountStart = now;
	}
}

RayTracing::FogTrace RayTracing::AcquireFogTrace(std::uint32_t a_gridX, std::uint32_t a_gridY, std::uint32_t a_gridZ)
{
	FogTrace t;
	if (!loaded || !settings.Enabled || !globals::state)
		return t;
	const std::uint32_t frame = globals::state->frameCount;
	// (R8, spec-r6-r8 4.2.4) Fog This Frame: this frame's set, traced right behind the point lights; else last frame's (49b).
	const bool thisFrame = fogGrid.thisFrame && fogGrid.frame == frame;
	const std::uint32_t set = (thisFrame ? frame : frame - 1u) & 1u;
	const FogRecord& r = fogRecord[set];
	fogAgeLast = -1;
	if (r.frame != (thisFrame ? frame : frame - 1u) || r.thisFrame != thisFrame || r.grid[0] != a_gridX || r.grid[1] != a_gridY || r.grid[2] != a_gridZ || (!r.sun && !r.lights))
		return t;
	if (!backend.FogTexturesReady(a_gridX, a_gridY, a_gridZ))
		return t;
	// GPU-side, for work submitted a frame ago (usually already taken by the guard before this frame's ready signal: then a no-op). (R8) Or this
	// frame's fog list: submitted behind the point lights, its wait is taken here, before the froxel pass reads it.
	// (R8 telemetry) F7 fog_sync_gpu_ms: the game queue standing still at this wait (both arms).
	{
		auto* timers = Util::GpuPassTimers::GetSingleton();
		timers->Begin(Util::GpuBucket::RayTracingFogSync);
		backend.WaitForFog(r.fence);
		timers->End(Util::GpuBucket::RayTracingFogSync);
	}
	if (thisFrame) {
		// (R8) S7b is checked at run time: its step was stamped when the list was submitted (NoteFogTraced); here rule 1 (submitted after this
		// reader) and rule 2 (read with the fog fence wait still pending, RayTracingSchedule.cpp) apply.
		ScheduleConsumer(Schedule::Consumer::kFogThisFrame);
	} else {
	// (S3.3 review SF2) S7 is checked statically: the wait above and these stamps are one call (by construction), so a runtime check
	// could never fire. The stamps stay (no-ops for a static step) to keep the consumer visible in the table.
	ScheduleDone(Schedule::Step::kFog);  // (S3.3 C2) last frame's fog list, waited for before EHF's froxel pass reads it
	ScheduleConsumer(Schedule::Consumer::kFogNextFrame);
	}
	fogAgeLast = thisFrame ? 0 : 1;
	t.thisFrame = thisFrame;
	t.sun = r.sun;
	t.lights = r.lights;
	t.sunSRV = backend.FogSunSRV(set);
	t.lightVisSRV = backend.FogLightVisSRV(set);
	t.lightIdSRV = backend.FogLightIdSRV(set);
	std::copy_n(r.grid, 3, t.grid);
	return t;
}

std::uint32_t RayTracing::FogLightId(const RE::BSLight* a_light) const
{
	if (!a_light || !pointThisFrame)
		return 0;
	const std::uint32_t tag = pointSelector.TagFor(a_light) & RayTracingPointLights::kTagSourceMask;
	if (tag != 0)
		return tag;
	// Window beams (spot shadow lights) are not tagged: their slot from the selector's beam table.
	const auto& beams = pointSelector.SlotBeams();
	for (std::uint32_t s = 0; s < RayTracingPointLights::kMaxSources; ++s)
		if (beams[s] == a_light)
			return s + 1;
	return 0;
}

bool RayTracing::EnsureFogResources(std::uint32_t a_gridX, std::uint32_t a_gridY, std::uint32_t a_gridZ)
{
	if (!loaded || !settings.Enabled || !backend.FogAvailable())
		return false;
	return backend.EnsureFogTextures(a_gridX, a_gridY, a_gridZ);
}

std::string RayTracing::FogStatusText() const
{
	if (!loaded || !settings.Enabled)
		return "Ray Tracing is off: the shadow map is used.";
	if (!backend.FogAvailable())
		return backend.FogFault().empty() ? std::string("not available (Ray Tracing has not started)") : "not available: " + backend.FogFault();
	const bool recent = fogCountStart != 0 && static_cast<double>(Qpc() - fogCountStart) * QpcMs() < 2000.0;
	if (!recent)
		return "waiting for Ray Tracing";
	return std::format("traced: sun {} / light {} frames in the last second ({:.1f} MB)", fogShownSun, fogShownLights, backend.FogBytes() / 1048576.0);
}

bool RayTracing::InteriorWanted() const
{
	if (!RtWanted() || !backend.IsReady())
		return false;
	// (46h) The interior is captured for its point lights, or for RTAO indoors (or both: one capture, one trace).
	return (PointLightsOn() && InteriorsOn() && backend.PointAvailable()) || AOInteriorWanted();
}

bool RayTracing::AOInteriorWanted() const
{
	const auto& ssgi = globals::features::screenSpaceGI;
	return RtWanted() && AOInteriorsOn() && backend.IsReady() && backend.AOAvailable() && ssgi.loaded && ssgi.settings.Enabled;
}

void RayTracing::SwitchOffInteriors(std::string a_reason)
{
	// Only the interior part: outdoors goes on. The page shows why; ticking the box again retries.
	// (46f) A runtime state, not the setting (the saved choice stays on and is tried again next session).
	interiorOffReason = std::move(a_reason);
	interiorAutoOff = true;
	scene.SetInteriorEnabled(false);  // the next Update drops the interior capture
	pointSelector.Clear();
	pointR6.Clear();  // (R6)
	RayTracingSelectorMirror::Clear();  // (S3.1a C7) TEMPORARY
	pointThisFrame = false;
	pointHistoryValid = false;
	interiorTracedLastFrame = false;
	skipCandidates.clear(); skipEntries.clear();
	ClearCoverage();  // (47w)
	UnbindPointLights();
	if (status == Status::Active && Util::IsInterior()) {
		status = Status::Inactive;
		statusReason = "interior";
	}
	logger::warn("[RayTracing] Interiors switched off: {}", interiorOffReason);
}

void RayTracing::RunInteriorFrame()
{
	// Indoors: no sun. The interior cell is captured (Scene, interior mode) and only the point lights are traced,
	// then denoised and their engine shadow lights' mask channels written (FinishFrame, pending.interior).
	interiorThisFrame = true;
	// (53h) Shadows for Off-screen Hits: an Interior Sun cell (sunlight through its windows) gives the reflection hits' sun ray its direction.
	reflectInteriorSun = false;
	if (globals::features::interiorSun.loaded && globals::features::interiorSun.isInteriorWithSun) {
		auto* accumulator = *globals::game::currentAccumulator.get();
		auto* shadowSceneNode = accumulator ? accumulator->GetRuntimeData().activeShadowSceneNode : nullptr;
		auto* sunLight = shadowSceneNode && shadowSceneNode->GetRuntimeData().sunLight ? skyrim_cast<RE::NiDirectionalLight*>(shadowSceneNode->GetRuntimeData().sunLight->light.get()) : nullptr;
		if (sunLight) {
			const auto direction = sunLight->GetWorldDirection();
			const float length = std::sqrt(direction.x * direction.x + direction.y * direction.y + direction.z * direction.z);
			if (std::isfinite(length) && length > 1e-6f) {
				reflectInteriorToSun[0] = -direction.x / length;
				reflectInteriorToSun[1] = -direction.y / length;
				reflectInteriorToSun[2] = -direction.z / length;
				reflectInteriorSun = true;
			}
		}
	}
	auto* renderer = globals::game::renderer;
	auto& mask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	if (!mask.texture || !mask.SRV || !depth.depthSRV) {
		status = Status::Inactive;
		statusReason = "shadow mask not available";
		NotePointStop(kPLDropNoTargets);  // (50l)
		return;
	}
	D3D11_TEXTURE2D_DESC desc{};
	mask.texture->GetDesc(&desc);
	ShrinkToRenderAlloc(desc);  // (46q) Size Buffers to Render Resolution
	if (!EnsureD3D11Resources(desc)) {
		NotePointStop(kPLDropNoTargets);  // (50l)
		return;
	}
	std::string reason;
	if (!backend.EnsureTextures(desc.Width, desc.Height, reason)) {
		Disable(Status::Failed, reason);
		return;
	}

	// Entry time (the cell, or the loading screen closing after it): to the first traced frame.
	auto* tes = RE::TES::GetSingleton();
	const RE::TESObjectCELL* cell = tes ? tes->interiorCell : nullptr;
	if (cell != interiorCell) {
		interiorCell = cell;
		interiorEntryQpc = Qpc();
		interiorReadyPending = true;
		interiorSceneLogPending = true;
		interiorProgressQpc = Qpc();
	}
	if (phase == Phase::WarmUp && warmUpStart > interiorEntryQpc)
		interiorEntryQpc = warmUpStart;

	{
		const auto& stats = backend.GetStats();
		overVramBudget = stats.blasBytes + stats.scratchBytes > kAccelerationBudgetBytes;
	}
	scene.Update(backend, overVramBudget ? 0.0f : (blackScreen ? kBlackCaptureBudgetMs : kCaptureBudgetMs), globals::state->frameCount);

	const auto& fb = *UpscalingCamera::GetDepthCamera().frameBuffer;  // (54r F5) the depth prepass's projection (reconstruction and its pairs)
	const float4 camera = fb.GetCameraPosAdjust(0);
	const double camX = camera.x, camY = camera.y, camZ = camera.z;
	float world[4];
	if (!scene.HasCoverage() || !scene.GetLoadedRect(world, true)) {
		// (46d) The interior's BLASes are built here: outdoors the trace submission (ExecuteFrame) builds the
		// queue even before any cell is covered, but indoors nothing is traced until the interior is covered,
		// so without this its queued builds never ran (46c: "capturing the interior" for ever). Our own queue,
		// nothing waits on the CPU; a larger cap while warming up after the loading screen.
		if (backend.HasPrepared()) {  // (47j) an Early Prep context this frame does not trace with
			backend.AbandonPrepared();
			earlyThisFrame = false;
		}
		backend.BuildOnly(blackScreen ? kLoadingBuildTriangles : kBuildBudget * 2, blackScreen ? kLoadingMaxBuilds : 64u, blackScreen ? kBlackBuildCpuMs : 2.0f);
		backend.Tick();
		status = Status::Waiting;
		statusReason = "capturing the interior";
		NotePointStop(kPLDropNoScene);  // (50l)
		LogInteriorProgress(false);
		return;
	}
	LogInteriorProgress(true);
	const float traceRect[4] = { static_cast<float>(world[0] - camX), static_cast<float>(world[1] - camY), static_cast<float>(world[2] - camX),
		static_cast<float>(world[3] - camY) };
	const bool validate = frameIndex % 30 == 0;
	scene.CollectInstances(instances, validate);

	// Characters (as outdoors, within the interior's box).
	const std::int64_t charactersStart = Qpc();
	const bool charactersWanted = settings.Characters && backend.SkinAvailable();
	if (charactersUpdatedEarly && charactersWanted && backend.HasPrepared()) {
		// (47j) Early RT Prep Indoors: already done at the frame start (skinDraws / skinBones are this frame's); the prepared
		// context (builds, skinning) is used by ExecuteFrame as outdoors.
		cpuLast.characters = earlyCharactersMs;
	} else {
		if (backend.HasPrepared() && (charactersWanted || charactersUpdatedEarly)) {
			// Prepared without these draws: the trace must not pair other ready flags (as outdoors).
			backend.AbandonPrepared();
			earlyThisFrame = false;
		}
		charactersUpdatedEarly = false;
		skinDraws.clear();
		skinBones.clear();
		if (charactersWanted) {
			characters.SetRelevance(nullptr);  // (47u) interiors: nothing culled
			characters.Update(backend, world, blackScreen ? 6.0 : 1.0, blackScreen ? 32u : 6u);
			characters.CollectDraws(skinDraws, skinBones);
		}
		cpuLast.characters = static_cast<float>(static_cast<double>(Qpc() - charactersStart) * QpcMs());
	}

	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	const std::uint32_t width = std::min<std::uint32_t>(static_cast<std::uint32_t>(renderSize.x), desc.Width);
	const std::uint32_t height = std::min<std::uint32_t>(static_cast<std::uint32_t>(renderSize.y), desc.Height);
	if (width == 0 || height == 0) {
		NotePointStop(kPLDropNoTargets);  // (50l)
		return;
	}

	const auto& invViewProj = fb.GetCameraViewProjInverse(0);
	RayTracingRT::FrameInput input;
	std::memcpy(input.constants.invViewProj, &invViewProj, sizeof(input.constants.invViewProj));
	input.constants.renderSize[0] = static_cast<float>(width);
	input.constants.renderSize[1] = static_cast<float>(height);
	input.constants.renderSize[2] = 1.0f / static_cast<float>(width);
	input.constants.renderSize[3] = 1.0f / static_cast<float>(height);
	std::copy_n(traceRect, 4, input.constants.rect);
	if (!skinDraws.empty()) {
		const double cam[3] = { camX, camY, camZ };
		characters.GetBounds(cam, &input.constants.spheres[0], &input.constants.spheres[4]);
	}
	input.renderWidth = width;
	input.renderHeight = height;
	input.cameraX = camX;
	input.cameraY = camY;
	input.cameraZ = camZ;
	input.instances = &instances;
	input.buildTriangleBudget = kBuildBudget;
	input.validate = validate;
	input.skinDraws = &skinDraws;
	input.skinBones = &skinBones;
	input.deferWait = true;
	input.sun = false;
	SetCharacterProbe(input, !skinDraws.empty());  // (53p) Characters: RT vs Screen (indoors with point lights only)
	input.buildCpuMs = blackScreen ? kBlackBuildCpuMs : 0.0f;  // (46g)
	input.skinUploadCpuMs = blackScreen ? kBlackSkinUploadCpuMs : 0.0f;
	FillWind(input);  // (47l)
	// (46h) The point lights only with their own Indoors Too (the interior may be captured for RTAO alone).
	if (PointLightsOn() && InteriorsOn()) {
		const std::int64_t pointStart = Qpc();
		try {
			if (!PreparePointLights(input, traceRect, camX, camY, camZ, 0.0f, true))
				input.pointLights = nullptr;
		} catch (const std::exception& e) {
			input.pointLights = nullptr;
			SwitchOffPointLights(std::format("exception in the light selection: {}", e.what()));
		}
		pointCpuMs = static_cast<float>(static_cast<double>(Qpc() - pointStart) * QpcMs());
		// (50f) F7 rt_pl_drop_reason: nothing selected (or no resources), or prepared (not traced until the trace goes out).
		if (PointLightsOn())
			pointDrop = input.pointLights ? kPLDropNotTraced : kPLDropPrepare;
	}
	PrepareHair(input, traceRect);  // (53aj) Hair: Own Shadow Rays (the point lights only indoors)
	// (46h) RTAO indoors: its own list right behind the point lights, its own fence (as outdoors). Traced whether or not a
	// light is in view (else the AO would switch between RT and SSGI as lights come and go).
	{
		const std::int64_t aoStart = Qpc();
		try {
			if (!PrepareAO(input, traceRect, true))
				input.ao = nullptr;
		} catch (const std::exception& e) {
			input.ao = nullptr;
			SwitchOffAO(std::format("exception: {}", e.what()));
		}
		aoCpuMs = static_cast<float>(static_cast<double>(Qpc() - aoStart) * QpcMs());
	}
	PrepareReflections(input);  // (48d) their own list and fence (no longer inside the RTAO batch)
	if (!input.pointLights && !input.ao && !reflectWantedThisFrame) {  // (48d) or reflection rays
		// Nothing to trace (no shadow-casting light in view, no RTAO): the queued builds go on, nothing waits.
		if (backend.HasPrepared()) {  // (47j) an Early Prep context this frame does not trace with
			backend.AbandonPrepared();
			earlyThisFrame = false;
		}
		backend.BuildOnly(kBuildBudget, 64u, blackScreen ? kBlackBuildCpuMs : 2.0f);
		backend.Tick();
		status = Status::Active;
		statusReason = "interior, no shadow-casting light in view";
		++frameIndex;
		return;
	}

	// The constants PrepareCS and the point-light denoiser read (Common.hlsli).
	// (R9 step 2, spec-r9 2.2 item 4) b0 from the pure fill (RayTracing/DenoiseCB.h, shared with the dnreplay harness): a pure move.
	RayTracingDenoiseCB::CombinePointInputs cbIn;
	cbIn.camera.invViewProj = reinterpret_cast<const float*>(&invViewProj);
	cbIn.camera.rect = traceRect;
	cbIn.camera.prevValid = prevCameraValid;
	cbIn.camera.prevViewProj = prevViewProj;
	cbIn.camera.viewProj = reinterpret_cast<const float*>(&fb.GetCameraViewProj(0));
	cbIn.camera.camera[0] = camX;
	cbIn.camera.camera[1] = camY;
	cbIn.camera.camera[2] = camZ;
	std::copy_n(prevCamera, 3, cbIn.camera.prevCamera);
	cbIn.width = width;
	cbIn.height = height;
	cbIn.debugView = static_cast<std::uint32_t>(debugView);
	cbIn.frame = frameIndex;
	const CombineCB cb = RayTracingDenoiseCB::FillCombinePoint(cbIn);
	const bool debug = PointDenoiserDebugView();  // (48m) the point views, + Moving Pixels / Filter Path
	UpdateCombineCB(cb);

	auto* prepare = GetShader(prepareCS, L"Data\\Shaders\\RayTracing\\PrepareCS.hlsl", "PrepareCS");
	if (!prepare) {
		Disable(Status::Failed, "a Ray Tracing shader did not compile (see the log)");
		return;
	}
	GpuBucketScope gpuTimer(Util::GpuBucket::RayTracing);
	auto* context = globals::d3d::context;
	const std::int64_t d3d11Start = Qpc();
	// Alpha copies (window masks) before the trace: the D3D12 queue waits for this.
	if (scene.AlphaWanted() && backend.AlphaAvailable()) {
		AlphaMaskShader();  // (S3.3 follow-up) the variant's own slot (prewarmed in the top-up)
		if (alphaMaskCS)
			backend.RecordAlphaCopies(alphaMaskCS.get(), kAlphaCopiesPerFrame);
	}
	RunMaterialCopies(false);  // (48f) Capture Materials: texture copies (D3D11, per-frame budget)
	// (47j) RTAO: Smooth Normals, from last frame's depth still in DepthMask (before PrepareCS overwrites it); (47u) or behind the ready
	// signal from its copy (Start Sun Trace Earlier).
	ResolveRelevance(nullptr);  // (47u) indoors: everything left stale by Skip Updates is updated now
	PrepareDepthMask(context, prepare, depth.depthSRV, mask.SRV, width, height, input);
	const std::int64_t executeStart = Qpc();
	cpuLast.d3d11 = static_cast<float>(static_cast<double>(executeStart - d3d11Start) * QpcMs());
	PrepareFogInput(input, input.sun);  // (49b)
	const std::uint32_t busyBefore = backend.GetStats().skippedFramesBusy, skinBefore = backend.GetStats().earlySkinMismatchFrames;  // (50f)
	FillDebugTools(input);  // (53z) the debug tools (nothing while off)
	SnapshotTrace(input);  // (54b) the scene snapshot's trace-time sections (only on its firing frame)
	if (flightRecorderOn) [[unlikely]]
		NoteFlightWords(input);  // (54e) the flight recorder: this frame's trace switch words
	backend.SetAlphaSourcesKept(FamilyRuns(Family::kFoliage));  // (D9-55) views of large alpha sources only while Foliage (R7) runs
	input.alphaRules = AlphaRuleInput();  // (R3 / R4; R7 world cut-outs and fur) the records' alpha material rule
	const bool traced = backend.ExecuteFrame(input);
	NoteDebugTools(input, traced);  // (53z)
	NotePointTrace(input, traced, busyBefore, skinBefore);  // (50f)
	NoteFogTraced(input, traced);  // (49b)
	if (flightRecorderOn) [[unlikely]]
		NoteFlightTrace(input, traced);  // (54f) the recorder's copy of this frame's trace (fog, characters, builds)
	FlushDeferredAONormal();  // (47u)
	cpuLast.execute = static_cast<float>(static_cast<double>(Qpc() - executeStart) * QpcMs());
	if (!traced && backend.HasFailed()) {
		Disable(Status::Failed, backend.LastError());
		return;
	}
	if (!traced) {
		// (50f) The point history is decided in the next Prepass (kept when only the submission was missing: NotePointTrace).
		++frameIndex;
		return;
	}
	pointThisFrame = input.pointLights != nullptr && backend.GetStats().pointTracedLastFrame;
	if (input.pointLights && !pointThisFrame)
		NotePointStop(kPLDropNoPointList);  // (50l) the trace went out without the point lights
	pointSelector.Publish(pointThisFrame);
	if (!pointThisFrame) {
		pointK = 0;
		pointWideThisFrame = false;  // (48a)
		pointExtraThisFrame = false;  // (48c)
		pointRemThisFrame = false;  // (50n)
	}
	// (46h) RTAO went out right behind it (second fence): DrawAmbientOcclusion uses it after Screen Space GI.
	aoThisFrame = input.ao != nullptr && backend.GetStats().aoTracedLastFrame;
	reflectThisFrame = input.reflect != nullptr && backend.GetStats().reflectSubmittedLastFrame;  // (48d)
	flightLatch.aoTraced = aoThisFrame;  // (54f) the recorder's copy (DrawAmbientOcclusion consumes aoThisFrame)
	flightLatch.reflectTraced = reflectThisFrame;
	aoInteriorThisFrame = aoThisFrame;
	aoModeThisFrame = aoThisFrame ? std::clamp(settings.AOModeInterior, 0, static_cast<int>(AOModeKind::Count) - 1) : -1;
	if (!aoThisFrame)
		aoHistoryValid = false;

	pending.active = true;
	pending.interior = true;
	pending.noSun = false;  // (47n)
	pending.traceSync = pointThisFrame;  // (46h) RTAO only: no rt_sync (DrawAmbientOcclusion's wait covers the trace)
	pending.splitSun = false;  // (46m) no sun trace indoors
	std::memcpy(pending.cbBytes.data(), &cb, sizeof(cb));
	pending.combineFlags = 0;
	pending.width = width;
	pending.height = height;
	pending.writeSSS = pending.penumbra = pending.spatial = pending.half = pending.sigma = pending.sssNonRT = false;
	pending.debug = debug;
	pending.camera[0] = camX;
	pending.camera[1] = camY;
	pending.camera[2] = camZ;
	std::memcpy(pending.viewProj, &fb.GetCameraViewProj(0), sizeof(pending.viewProj));
	std::memcpy(pending.invViewProj, &fb.GetCameraViewProjInverse(0), sizeof(pending.invViewProj));  // (50g) PointDenoiseV2CS PL_MATCH
	std::memcpy(pending.viewProjUnjittered, &fb.GetCameraViewProjUnjittered(0), sizeof(pending.viewProjUnjittered));

	activeThisFrame = true;
	status = Status::Active;
	statusReason = pointThisFrame ? (aoThisFrame ? "interior: point lights + RTAO" : "interior: point lights") : (aoThisFrame ? "interior: RTAO" : "interior");
	++frameIndex;
	if (interiorReadyPending) {
		interiorReadyPending = false;
		interiorReadyMs = static_cast<float>(static_cast<double>(Qpc() - interiorEntryQpc) * QpcMs());
		const auto& sc = scene.GetStats();
		const auto& st = backend.GetStats();
		std::uint32_t oneSided = 0, twoSided = 0;  // (46n)
		scene.CountChunkSides(oneSided, twoSided, true);
		logger::info("[RayTracing] Interior ready {:.0f} ms after entering: {} shapes, {:.2f} M triangles, {} BLAS, {:.0f} MB, capture {:.1f} ms CPU, {} window masks; "
					 "box {:.0f} x {:.0f} x {:.0f}; cell chunks {} one-sided, {} two-sided (never mixed since 46n)",
			interiorReadyMs, sc.interiorShapes, static_cast<double>(sc.interiorTriangles) / 1e6, st.blasCount,
			static_cast<double>(st.blasBytes + st.scratchBytes + st.tlasBytes) / (1024.0 * 1024.0), sc.interiorGatherMs, sc.windowMasks,
			sc.interiorBounds[3] - sc.interiorBounds[0], sc.interiorBounds[4] - sc.interiorBounds[1], sc.interiorBounds[5] - sc.interiorBounds[2], oneSided,
			twoSided);
		// (46n) The beams' blocked share, read back from 60 to 300 frames from now.
		beamShares.clear();
		beamShareFrom = globals::state->frameCount + 60;
		beamShareUntil = globals::state->frameCount + 300;
		beamSharePending = true;
	}
}

void RayTracing::LogInteriorProgress(bool a_covered)
{
	// (46d) The interior's capture in the log: every 2 s until it is covered, then one "ready" line.
	const auto& sc = scene.GetStats();
	const auto& st = backend.GetStats();
	if (a_covered) {
		if (!interiorSceneLogPending)
			return;
		interiorSceneLogPending = false;
		logger::info("[RayTracing] Interior scene ready {:.0f} ms after entering: {} shapes, {:.2f} M triangles, {} BLAS built ({} queued), {:.0f} MB, "
					 "box {:.0f} x {:.0f} x {:.0f}",
			static_cast<double>(Qpc() - interiorEntryQpc) * QpcMs(), sc.interiorShapes, static_cast<double>(sc.interiorTriangles) / 1e6, st.blasCount,
			st.blasQueued, static_cast<double>(st.blasBytes + st.scratchBytes + st.tlasBytes) / (1024.0 * 1024.0), sc.interiorBounds[3] - sc.interiorBounds[0],
			sc.interiorBounds[4] - sc.interiorBounds[1], sc.interiorBounds[5] - sc.interiorBounds[2]);
		return;
	}
	const std::int64_t now = Qpc();
	if (static_cast<double>(now - interiorProgressQpc) * QpcMs() < 2000.0)
		return;
	interiorProgressQpc = now;
	auto* tes = RE::TES::GetSingleton();
	const auto* cell = tes ? tes->interiorCell : nullptr;
	logger::info("[RayTracing] Interior capture: {:.0f} ms after entering; cell {} ({}), scene interior {}, cells {} ({} gathering, {} complete), {} shapes, "
				 "{} BLAS built, {} queued, phase {}; pools: {}",
		static_cast<double>(now - interiorEntryQpc) * QpcMs(), cell ? std::format("{:08X}", cell->GetFormID()) : std::string("none"),
		cell ? (cell->IsAttached() ? "attached" : "not attached") : "-", scene.InteriorEnabled() ? "on" : "off", sc.cellsTracked, sc.cellsGathering,
		sc.cellsComplete, sc.interiorShapes, st.blasCount, st.blasQueued, static_cast<int>(phase), backend.PoolSummary());
}

void RayTracing::WritePointMask(bool a_traced)
{
	pointMaskDone = true;
	auto* renderer = globals::game::renderer;
	auto& mask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSHADOW_MASK];
	auto depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	if (!mask.texture || !mask.SRV || !depth.depthSRV || !pointMaskCB || !combineCB)
		return;
	D3D11_TEXTURE2D_DESC desc{};
	mask.texture->GetDesc(&desc);
	ShrinkToRenderAlloc(desc);  // (46q) Size Buffers to Render Resolution
	if (!maskTemp || desc.Width != maskDesc.Width || desc.Height != maskDesc.Height || desc.Format != maskDesc.Format) {
		if (!EnsureD3D11Resources(desc))
			return;
	}
	const bool rt = a_traced && pointThisFrame && pointDenoised && pointVis[0].texture;
	PointMaskCB cb{};
	std::uint32_t written = 0;
	if (rt) {
		for (const auto& e : pointSelector.MaskEntries()) {
			auto& ch = cb.Channels[std::min<std::uint32_t>(e.channel, 3)];
			std::copy_n(e.pos, 3, ch.Pos);
			ch.Pos[3] = static_cast<float>(e.source);
			std::copy_n(e.dir, 3, ch.Dir);
			ch.Dir[3] = e.falloff;
			std::copy_n(e.right, 3, ch.Right);
			ch.Right[3] = e.semiWidth;
			std::copy_n(e.up, 3, ch.Up);
			ch.Up[3] = e.semiHeight;
			ch.Flags[0] |= kMaskWrite | (e.spot ? kMaskSpot : 0u);
		}
	}
	const float4 cameraNow = UpscalingCamera::GetWorldCamera().frameBuffer->GetCameraPosAdjust(0);
	for (const auto& skipped : skippedMaps) {
		auto& ch = cb.Channels[std::min<std::uint32_t>(skipped.channel, 3)];
		// (46e) No traced entry for this channel this frame: its cone from last frame's (else a skipped spot light, a
		// window beam, would light the whole screen for this frame).
		if (!(ch.Flags[0] & kMaskWrite) && skipped.hasEntry) {
			const auto& e = skipped.entry;
			ch.Pos[0] = static_cast<float>(e.world[0] - cameraNow.x);
			ch.Pos[1] = static_cast<float>(e.world[1] - cameraNow.y);
			ch.Pos[2] = static_cast<float>(e.world[2] - cameraNow.z);
			ch.Pos[3] = 0.0f;  // no traced result
			std::copy_n(e.dir, 3, ch.Dir);
			ch.Dir[3] = e.falloff;
			std::copy_n(e.right, 3, ch.Right);
			ch.Right[3] = e.semiWidth;
			std::copy_n(e.up, 3, ch.Up);
			ch.Up[3] = e.semiHeight;
			ch.Flags[0] |= e.spot ? kMaskSpot : 0u;
		}
		ch.Flags[0] |= kMaskWrite | kMaskSkipped;
	}
	for (const auto& ch : cb.Channels)
		written += (ch.Flags[0] & kMaskWrite) ? 1 : 0;
	if (!skippedMaps.empty() && !rt)
		++skipFallbackFrames;
	if (written == 0)
		return;
	auto* shader = GetShader(pointMaskCS, L"Data\\Shaders\\RayTracing\\PointMaskCS.hlsl", "PointMaskCS");
	if (!shader) {
		if (!skippedMaps.empty())
			logger::error("[RayTracing] PointMaskCS did not compile: the shadow maps left out this frame cannot be replaced");
		SwitchOffInteriors("the shadow mask shader (PointMaskCS) did not compile");
		return;
	}
	// (48a) Slots 4 - 5 (t4) when this frame denoised them (Channels[0].Flags.y = PointMaskCS kWide).
	const std::uint32_t latest = pointWrite ^ 1u;  // FinishPointLights flipped it after writing
	const bool wideMask = rt && pointWideThisFrame && pointWideHistoryValid && pointWide[latest].srv;
	cb.Channels[0].Flags[1] = wideMask ? 1u : 0u;
	pointMaskCB->Update(cb);

	// This frame's camera and render size (also when nothing was traced).
	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);
	const std::uint32_t width = std::min<std::uint32_t>(static_cast<std::uint32_t>(renderSize.x), desc.Width);
	const std::uint32_t height = std::min<std::uint32_t>(static_cast<std::uint32_t>(renderSize.y), desc.Height);
	if (width == 0 || height == 0)
		return;
	{
		const CombineCB c = RayTracingDenoiseCB::FillOverlayOnly(reinterpret_cast<const float*>(&UpscalingCamera::GetDepthCamera().frameBuffer->GetCameraViewProjInverse(0)), width, height,
			static_cast<std::uint32_t>(debugView), frameIndex);  // (R9 step 2) pure fill
		UpdateCombineCB(c);
	}
	auto* context = globals::d3d::context;
	ID3D11Buffer* cbs[2] = { combineCB->CB(), pointMaskCB->CB() };
	// (50b) DLSS RR mode: the decoded rays, as Lighting reads them (Ray Reconstruction cleans the shadow-mask lights too).
	const bool rawMask = pointRRBound && pointRaw.srv;
	ID3D11ShaderResourceView* srvs[5] = { mask.SRV, depth.depthSRV, rt ? (rawMask ? pointRaw.srv.get() : pointVis[latest].srv.get()) : nullptr,
		rt ? pointIdx[latest].srv.get() : nullptr, wideMask ? ((rawMask && pointRawWide.srv) ? pointRawWide.srv.get() : pointWide[latest].srv.get()) : nullptr };
	// (R6) New Rules: Light Selection: the resolved slot values (PointResolveCS), as Lighting reads them.
	if (rt && pointResolvedBound && pointResolved.srv) {
		srvs[2] = pointResolved.srv.get();
		if (wideMask && pointResolvedWide.srv)
			srvs[4] = pointResolvedWide.srv.get();
	}
	ID3D11UnorderedAccessView* uavs[1] = { maskTempUAV.get() };
	context->CSSetConstantBuffers(0, 2, cbs);
	context->CSSetShaderResources(0, 5, srvs);
	context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
	context->CSSetShader(shader, nullptr, 0);
	context->Dispatch((width + 7) / 8, (height + 7) / 8, 1);
	ID3D11ShaderResourceView* nullSrvs[5]{};
	ID3D11UnorderedAccessView* nullUavs[1]{};
	ID3D11Buffer* nullCbs[2]{};
	context->CSSetShaderResources(0, 5, nullSrvs);
	context->CSSetUnorderedAccessViews(0, 1, nullUavs, nullptr);
	context->CSSetConstantBuffers(0, 2, nullCbs);
	context->CSSetShader(nullptr, nullptr, 0);
	D3D11_BOX box{ 0, 0, 0, width, height, 1 };
	context->CopySubresourceRegion(mask.texture, 0, 0, 0, 0, maskTemp.get(), 0, &box);
	maskChannelsWritten = written;
}

bool RayTracing::SunMaskDepthCheckActive() const
{
	// (47h) Only within the frame the mask was written (a stale flag after Ray Tracing stopped running never applies).
	return RtWanted() && SunOn() && sunMaskWrittenThisFrame && globals::state && sunMaskFrame == globals::state->frameCount;
}

std::uint32_t RayTracing::PointLightTag(const RE::BSLight* a_light) const
{
	std::uint32_t tag = pointSelector.TagFor(a_light);
	// (47z) Its engine shadow map was left out this frame (Skip the Game's Shadow Maps): where a pixel did not trace it, PointMaskCS
	// wrote its mask channel unshadowed, so the SSPLS Coverage view counts it as no shadow (red), not as a shadow map (orange). Only
	// that view reads the bit (Lighting.hlsl); no shading depends on it.
	if (a_light && !skippedLights.empty() && std::binary_search(skippedLights.begin(), skippedLights.end(), a_light))
		tag |= RayTracingPointLights::kTagMapSkipped;
	// (48a) Lights per pixel 5 - 6 this frame: Lighting also looks in slots 4 - 5 (t46, bound by FinishPointLights).
	// (50p) Also on a spot / beam light's mask source (R3): PointMaskCS reads slots 4 - 5 too then.
	if (pointWideThisFrame && (tag & (RayTracingPointLights::kTagSourceMask | RayTracingPointLights::kTagMaskSourceMask)))
		tag |= RayTracingPointLights::kTagWide;
	// (50n) Remainder Ray this frame: Lighting gives a light with a source that is not in the pixel's slots the remainder ratio (t44).
	if (pointRemThisFrame && (tag & RayTracingPointLights::kTagSourceMask))
		tag |= RayTracingPointLights::kTagRemainder;
	if (pointCapture.InSession() && a_light) [[unlikely]] {
		// (50h) Capture: the tag Lighting gets for this light this frame (source id = tag & 0x7F, 0 = no ray-traced shadow).
		json e;
		e["light"] = std::format("{:016X}", reinterpret_cast<std::uintptr_t>(a_light));
		e["tag"] = tag;
		e["source_id"] = tag & RayTracingPointLights::kTagSourceMask;
		e["published"] = pointSelector.Published();
		if (const auto* niLight = a_light->light.get()) {
			const auto& t = niLight->world.translate;
			e["world"] = { t.x, t.y, t.z };
			const auto& rd = niLight->GetLightRuntimeData();
			e["radius"] = rd.radius.x;
			e["fade"] = rd.fade;
			e["diffuse"] = { rd.diffuse.red, rd.diffuse.green, rd.diffuse.blue };
		}
		pointCapture.NoteTag(globals::state->frameCount, std::move(e));
	}
	return tag;
}

std::uint32_t RayTracing::PointLightTagGone(const RE::BSLight* a_light) const
{
	// (53q) As PointLightTag without anything that reads the light (the capture record): the light may be gone.
	if (!loaded)
		return 0;
	std::uint32_t tag = pointSelector.TagFor(a_light);
	if (pointWideThisFrame && (tag & (RayTracingPointLights::kTagSourceMask | RayTracingPointLights::kTagMaskSourceMask)))
		tag |= RayTracingPointLights::kTagWide;
	if (pointRemThisFrame && (tag & RayTracingPointLights::kTagSourceMask))
		tag |= RayTracingPointLights::kTagRemainder;
	return tag;
}

ID3D11ShaderResourceView* RayTracing::ForwardShadowMap(ID3D11ShaderResourceView* a_cascades)
{
	// (47z) Keep Buildings in the Game's Sun Shadow Map. No redirected draw this frame (switch off, Ray Tracing not latched, interior,
	// nothing kept): the engine's cascades, exactly as 47y.
	forwardMergedLastFrame = false;
	if (!a_cascades || !loaded || !globals::state)
		return a_cascades;
	auto* kept = RayTracingCasterFilter::KeptCascades(a_cascades);
	if (!kept)
		return a_cascades;
	const std::uint32_t frame = globals::state->frameCount;
	if (forwardMergedFrame == frame && forwardMergedFrom == a_cascades && forwardMergedSRV) {
		forwardMergedLastFrame = true;
		return forwardMergedSRV.get();  // a second mask draw this frame: already merged
	}
	winrt::com_ptr<ID3D11Resource> resource;
	a_cascades->GetResource(resource.put());
	winrt::com_ptr<ID3D11Texture2D> texture;
	if (!resource || FAILED(resource->QueryInterface(IID_PPV_ARGS(texture.put()))))
		return a_cascades;
	D3D11_TEXTURE2D_DESC desc{};
	texture->GetDesc(&desc);
	if (!forwardMerged || forwardMergedDesc.Width != desc.Width || forwardMergedDesc.Height != desc.Height || forwardMergedDesc.ArraySize != desc.ArraySize) {
		ReleaseForwardShadowMap();
		D3D11_TEXTURE2D_DESC mergedDesc{};
		mergedDesc.Width = desc.Width;
		mergedDesc.Height = desc.Height;
		mergedDesc.MipLevels = 1;
		mergedDesc.ArraySize = desc.ArraySize;
		mergedDesc.Format = DXGI_FORMAT_R32_FLOAT;
		mergedDesc.SampleDesc = { 1, 0 };
		mergedDesc.Usage = D3D11_USAGE_DEFAULT;
		mergedDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		auto* device = globals::d3d::device;
		HRESULT hr = device->CreateTexture2D(&mergedDesc, nullptr, forwardMerged.put());
		if (SUCCEEDED(hr)) {
			D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
			srvDesc.Format = DXGI_FORMAT_R32_FLOAT;
			srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
			srvDesc.Texture2DArray.MipLevels = 1;
			srvDesc.Texture2DArray.ArraySize = desc.ArraySize;
			hr = device->CreateShaderResourceView(forwardMerged.get(), &srvDesc, forwardMergedSRV.put());
		}
		if (SUCCEEDED(hr)) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
			uavDesc.Format = DXGI_FORMAT_R32_FLOAT;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.ArraySize = desc.ArraySize;
			hr = device->CreateUnorderedAccessView(forwardMerged.get(), &uavDesc, forwardMergedUAV.put());
		}
		if (FAILED(hr)) {
			logger::warn("[RayTracing] Keep Buildings in the Game's Sun Shadow Map: could not create the merged cascades ({}x{} x {}, hr {:08X})", desc.Width,
				desc.Height, desc.ArraySize, static_cast<std::uint32_t>(hr));
			ReleaseForwardShadowMap();
			return a_cascades;
		}
		Util::SetResourceName(forwardMerged.get(), "RayTracing Forward Sun Cascades");
		forwardMergedDesc = mergedDesc;
	}
	auto* shader = GetShader(forwardMergeCS, L"Data\\Shaders\\RayTracing\\ForwardShadowMergeCS.hlsl", "ForwardShadowMergeCS");
	if (!shader)
		return a_cascades;
	auto* context = globals::d3d::context;
	// The merged array may still be bound for the pixel shaders (last frame's t18): not as SRV while it is written.
	ID3D11ShaderResourceView* nullSrv[2]{};
	context->PSSetShaderResources(18, 1, nullSrv);
	ID3D11ShaderResourceView* srvs[2]{ a_cascades, kept };
	ID3D11UnorderedAccessView* uav = forwardMergedUAV.get();
	context->CSSetShader(shader, nullptr, 0);
	context->CSSetShaderResources(0, 2, srvs);
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, desc.ArraySize);
	uav = nullptr;
	context->CSSetUnorderedAccessViews(0, 1, &uav, nullptr);
	context->CSSetShaderResources(0, 2, nullSrv);
	context->CSSetShader(nullptr, nullptr, 0);
	forwardMergedFrame = frame;
	forwardMergedFrom = a_cascades;
	forwardMergedLastFrame = true;
	return forwardMergedSRV.get();
}

void RayTracing::ReleaseForwardShadowMap()
{
	forwardMerged = nullptr;
	forwardMergedSRV = nullptr;
	forwardMergedUAV = nullptr;
	forwardMergedDesc = {};
	forwardMergedFrame = UINT32_MAX;
	forwardMergedFrom = nullptr;
}

bool RayTracing::SunTracingActive() const
{
	// (49h stage 1, S4a) For the A4 sun-bits distance (UpstreamEngineFixes): the RT sun shadows are drawn this frame.
	return loaded && RtWanted() && SunOn() && status == Status::Active && handedOff;
}
