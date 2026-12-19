#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

// (S3.2 C1) The denoise registry: one entry per denoised signal (spec-rt-refactor §7.1; spec-s32 §2). Data and documentation only:
// what produces the signal, which denoiser chain runs on each route, what it needs, where it is applied and waited for, and what happens
// when it fails. The route state (what runs this frame and why) is DenoiseRoute.h; the status lines are Denoise.cpp.
//
// Precedents: an NRD instance + identifier per denoised signal (NRD integration guide); Unreal's IScreenSpaceDenoiser, one entry point per
// signal with "none / default / plugin" per signal (GScreenSpaceDenoiser); AMD FSR Ray Regeneration's per-signal flags (pattern only);
// the DLSS-RR integration guide rev. 08 (RR needs independent samples: the sampling per route); per-light history (CoD MW); multi-light
// ratio estimators (Heitz 2018, NRD SIGMA).
namespace DenoiseRegistry
{
	enum class Signal : std::uint8_t
	{
		kSun,
		kPointSlots,
		kRemainder,
		kHair,
		kSkinTrans,
		kRtao,
		kFroxel,
		kReflection,
		kSsrtSpec,
		kSsrtDiff,
		kSsgi,  // not in spec §7.1: listed so that every denoiser the user runs has a status line (Q6)
		kCount
	};
	inline constexpr std::size_t kSignalCount = static_cast<std::size_t>(Signal::kCount);

	/// The route a signal takes. kOwn = one of our filters (Penumbra, Penumbra v2, the remainder ratio filter, RTAO, the fog temporal, SVGF);
	/// kNRD = an NRD instance (SIGMA, REBLUR); kRR = raw samples to DLSS Ray Reconstruction; kNone = no denoiser.
	enum class Route : std::uint8_t
	{
		kNone,
		kOwn,
		kNRD,
		kRR,
		kCount
	};

	/// spec §7.2: eligible (sun, point slots, remainder by its point route, SSRT specular, RT reflections), conditional (hair, skin
	/// transmission: only once they have guides), never (RTAO, SSRT diffuse, fog and particles).
	enum class RrEligibility : std::uint8_t
	{
		kYes,
		kConditional,
		kNever
	};

	/// spec §15.2. Before the G-buffer: RTMotion where valid -> last frame's game vectors at constant velocity -> camera. After it: this
	/// frame's game vectors. RTMotion (S1.2 MotionService) does not exist yet: every "target" naming it is documentation of the gap.
	enum class MotionSource : std::uint8_t
	{
		kNone,
		kCamera,                   // reprojection by the camera only
		kCameraPlusLastFrameMV,    // camera + last frame's game motion vectors (receivers that moved)
		kCameraLastMVLightMotion,  // + the per-slot light motion (point slots)
		kThisFrameMV,              // this frame's game motion vectors (after the G-buffer)
		kRTMotionChain,            // target: RTMotion -> last frame's vectors at constant velocity -> camera (not built: gap)
		kGameMV                    // DLSS / RR: the game vectors fixed at the source
	};

	struct Entry
	{
		Signal id;
		std::string_view name;      // spec id ("sun", "point_slots", ...)
		std::string_view producer;  // the pass that writes the noisy signal
		RrEligibility rr;
		std::string_view rrReason;
		std::array<std::string_view, static_cast<std::size_t>(Route::kCount)> chain;  // per Route (empty: the route is not offered)
		std::string_view sampling;                                                    // the producer's sampling per route
		std::string_view historyKey;
		std::string_view guides;
		std::string_view applyPoint;
		std::string_view waitPoint;   // fence / step; deadlines are S3.3
		std::string_view timestamps;  // existing GpuBucket names; per-step scopes are S3.3
		std::string_view prewarm;     // the shader keys (S3.3 consumes them)
		std::string_view failure;     // the ladder (DenoiseRoute.h holds it as code)
		MotionSource motionToday;
		MotionSource motionTarget;
		bool followsGlobalRR;  // a participant of the global Ray Reconstruction route (DN03); DN04 coupling kept
		Signal routeFollows;   // whose route this entry takes (the remainder follows the point slots); else its own id
		std::string_view settingsKeys;
	};

	// Route index helpers for the chain table.
	inline constexpr std::size_t kNoneIdx = static_cast<std::size_t>(Route::kNone), kOwnIdx = static_cast<std::size_t>(Route::kOwn),
								 kNRDIdx = static_cast<std::size_t>(Route::kNRD), kRRIdx = static_cast<std::size_t>(Route::kRR);

	inline constexpr std::array<Entry, kSignalCount> kEntries = { {
		{ Signal::kSun, "sun", "TraceShadowsCS (D3D12) -> sun visibility", RrEligibility::kYes, "visibility as a noisy signal; RR guides from the game",
			{ "Combine small blur (Off)", "Penumbra: DenoiseTileCS + DenoiseSpatialCS H/V + CombineCS history4", "SIGMA (own NRD instance: SigmaPrepCS + NRD)",
				"raw animated rays to DLSS RR" },
			"Off: world noise, no adaptive rays; Penumbra / RR: R2 + adaptive rays; SIGMA: 1 ray, no patterns", "pixel (history4 ping-pong); SIGMA: NRD internal",
			"depth mask, tiles, blocker distance; SIGMA: viewZ, normal, IN_MV, penumbra", "CombineCS -> the engine shadow mask (min with the engine's)",
			"WaitForSun / WaitForTrace, RayTracingSync (split: SunWaitPending)", "RayTracingDenoise, RayTracingDenoiseFilter, RayTracingSigma, RayTracingCombine",
			"DenoiseTileCS, DenoiseSpatialCS x4, CombineCS (PrecompileShaders)",
			"Penumbra textures or shader fail -> small filter this session (R9 D-15: sunPenumbraFault, the saved Denoiser is kept; Sun page Retry Penumbra); SIGMA creation fails -> small filter; SIGMA run fails -> small "
			"filter this frame; RR selected, not running -> NonRR",
			MotionSource::kCameraPlusLastFrameMV, MotionSource::kRTMotionChain, true, Signal::kSun, "Denoiser, SunDenoiserNonRR, SigmaStabilizedFrames" },
		{ Signal::kPointSlots, "point_slots", "TracePointLightsCS -> PLVis / PLIdx / PLWide", RrEligibility::kYes, "per-slot visibility; white noise on the RR route",
			{ "", "Penumbra v2: [WideTiles] -> TapPack -> [TileClass x3] -> PointDenoiseV2FastCS -> StabCS -> FixCS", "",
				"PointDenoiseV2CS kV2RR: decoded rays to Lighting + a filtered copy for the effects" },
			"Penumbra v2: blue noise; RR: white noise (DN19)", "pixel x slot, keyed by source id (PLIdx)",
			"depth mask, last frame's motion vectors (t6), per-slot light motion, wide tiles", "t40 / t41 / t46 (Lighting PS); RR: raw at t40, filtered copy for effects",
			"RayTracingSyncPoint (split)", "RayTracingPointDenoise, RayTracingPointStab, RayTracingPointFix",
			"PointDenoiseV2FastCS (user variants), PointDenoiseV2StabCS, PointDenoiseV2FixCS, PointTapPackCS, PointTileClassCS x3, PointDenoiseV2CS (RR)",
			"a kept switch's variant fails -> that switch off this session; the chain fails -> RR if running, else point RT shadows off this session",
			MotionSource::kCameraLastMVLightMotion, MotionSource::kRTMotionChain, true, Signal::kPointSlots, "PointDenoiser, PointDenoiserNonRR, PointV2*" },
		{ Signal::kRemainder, "remainder", "TracePointLightsCS -> PLRem (u5)", RrEligibility::kYes, "follows the point slots' route",
			{ "", "PointRemainderCS pass 1 + REM_TEMPORAL (+REM_LDS on the PV2 chain)", "", "raw (kRemRaw)" }, "as the point slots",
			"pixel (ratio, Heitz 2018)", "depth mask", "t44", "inside the point sync", "RayTracingPointRemainder",
			"PointRemainderCS, PointRemainderCS (REM_TEMPORAL), (REM_TEMPORAL, REM_LDS)", "a shader fails -> remainder off this session (merge within 64 u)",
			MotionSource::kCamera, MotionSource::kRTMotionChain, true, Signal::kPointSlots, "(follows PointDenoiser)" },
		{ Signal::kHair, "hair", "TraceHairCS -> HairLayer u8", RrEligibility::kConditional, "needs a strand guide first (NRD hair guide); R3",
			{ "raw 1 spp (DN21)", "", "", "" }, "1 spp", "-", "strand tangent (missing)", "t56", "inside the point trace timestamp (DN20)", "-", "-", "-",
			MotionSource::kNone, MotionSource::kRTMotionChain, false, Signal::kHair, "-" },
		{ Signal::kSkinTrans, "skin_trans", "TraceHairCS (skin rays)", RrEligibility::kConditional, "VS32 open", { "raw (no denoiser)", "", "", "" }, "-",
			"-", "-", "t56 field", "as hair", "-", "-", "no entry -> the 53ag shadowed path", MotionSource::kNone, MotionSource::kRTMotionChain, false,
			Signal::kSkinTrans, "-" },
		{ Signal::kRtao, "rtao", "TraceAOCS", RrEligibility::kNever, "multiplied into ambient (SSRT-HC #3 RTAO exception)",
			{ "", "RTAOTemporal / RTAOResolve / RTAOComposite / RTSpecOcc", "", "" }, "own pattern", "pixel", "depth, normals, this frame's motion vectors",
			"AO composite (ambient)", "WaitForAO", "RayTracingAO, RayTracingAOSync", "the RTAO filter of the current switches (PrecompileShaders)",
			"any failure -> SwitchOffAO (SSGI's AO)", MotionSource::kThisFrameMV, MotionSource::kThisFrameMV, false, Signal::kRtao,
			"AOMode, AOQuality, AOTemporalV2" },
		{ Signal::kFroxel, "froxel", "TraceFogCS (one frame late)", RrEligibility::kNever, "fog and particles are never RR",
			{ "", "VolumetricFogRTVisibilityCS (fog-owned temporal)", "", "" }, "own", "froxel (+ light id per texel)", "raw sun / light atlas, history",
			"t48 / t49 / t52 next frame (Effect.hlsl)", "WaitForFog", "VolumetricFogDepth .. VolumetricFogHistory", "(Exponential Height Fog)",
			"no trace -> trust fades to the shadow map", MotionSource::kCamera, MotionSource::kRTMotionChain, false, Signal::kFroxel,
			"Exponential Height Fog RT keys, ParticlesRTShadows" },
		{ Signal::kReflection, "reflection", "TraceReflectCS + ReflectShadeCS", RrEligibility::kYes, "rides the SSRT specular chain",
			{ "", "", "SSRT specular REBLUR + Gap Fill band resolve / smoothing / firefly clamp / stable hit distance", "raw with SSRT specular" },
			"own", "NRD internal", "as SSRT specular", "SSRT composite", "WaitForReflections", "RayTracingReflectSync, RayTracingReflectShade",
			"(Reflections page)", "as SSRT specular", MotionSource::kCamera /* (54o) one frame late, camera-only reprojection (unification audit 2026-12-19) */, MotionSource::kThisFrameMV, true, Signal::kSsrtSpec,
			"ReflectionsMode, ReflectionsSmoothing, ReflectionsBandResolve, ReflectionsStableHitDistance, ReflectionsFireflyClamp" },
		{ Signal::kSsrtSpec, "ssrt_spec", "SSRT ray march (+ RT Gap Fill / Mirrors)", RrEligibility::kYes, "specular hit distance as the RR guide",
			{ "Off", "SVGF", "REBLUR specular (own NRD instance)", "raw to DLSS RR (specularUnderRR)" }, "own", "NRD internal", "NRD guides", "DeferredCompositeCS",
			"(SSRT)", "SSRTReblur, SSRTSvgf", "(SSRT)", "REBLUR unavailable -> SVGF -> Off (ResolveDenoisers)", MotionSource::kThisFrameMV,
			MotionSource::kThisFrameMV, true, Signal::kSsrtSpec, "DenoiserMethod, DenoiserMethodNonRR" },
		{ Signal::kSsrtDiff, "ssrt_diff", "SSRT ray march", RrEligibility::kNever, "SSRT diffuse is never RR (SSRT-HC #2)",
			{ "Off", "SVGF", "REBLUR diffuse (own NRD instance)", "" }, "own", "NRD internal", "NRD guides", "DeferredCompositeCS (SSRT-HC #5)", "(SSRT)",
			"SSRTReblur, SSRTSvgf", "(SSRT)", "REBLUR unavailable -> SVGF -> Off (ResolveDenoisers)", MotionSource::kThisFrameMV, MotionSource::kThisFrameMV,
			false, Signal::kSsrtDiff, "DenoiserMethod / DenoiserMethodNonRR, EnableDiffuse" },
		{ Signal::kSsgi, "ssgi", "ScreenSpaceGI", RrEligibility::kNever, "own feature, own temporal", { "Off", "SSGI temporal denoiser", "", "" }, "own",
			"pixel", "-", "ambient composite", "(SSGI)", "SSGI", "(SSGI)", "-", MotionSource::kThisFrameMV, MotionSource::kThisFrameMV, false, Signal::kSsgi,
			"Screen Space GI EnableTemporalDenoiser" },
	} };

	[[nodiscard]] constexpr const Entry& Get(Signal a_id) { return kEntries[static_cast<std::size_t>(a_id)]; }

	// Every row in Signal order (a table edit cannot silently shift the rows).
	inline constexpr bool kRowsInOrder = [] {
		for (std::size_t i = 0; i < kSignalCount; ++i)
			if (static_cast<std::size_t>(kEntries[i].id) != i)
				return false;
		return true;
	}();
	static_assert(kRowsInOrder, "DenoiseRegistry::kEntries must be in Signal order");
}
