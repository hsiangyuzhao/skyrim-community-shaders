#pragma once

#include "Features/RayTracing/DenoiseRegistry.h"
#include "Utils/ViewHistory.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

// (stage C, C4) The history registry: one row per temporal history in the engine (spec-stage-c-history §3 C4). It contains RT's 11
// DenoiseRegistry signals by reference (their motion source is read from DenoiseRegistry::kEntries, not copied) plus the histories outside
// it. Each row names its owner, its key, its ViewHistory policy, its motion source today and target, and its same-surface tolerance row
// (Common/HistoryReproject.hlsli, C5).
//
// Two self-tests, both reported in F11 > Ray Tracing > Ray Tracing > Diagnostics > History Registry, F7 and the log (no silent loss):
//  1. Reset coverage: every site reports per frame whether it ran and whether it dropped its history. On a frame with a screen-policy
//     ViewHistory reset, every screen row that ran must have dropped it; each miss is counted (F7 vh_reset_missed) and logged with the row.
//     With History Reset: One Signal for All Effects off, the misses are the frames the old per-feature rules fail to reset (expected).
//  2. Motion truth: the sites report the motion source the C++ actually gives their shader; a row whose registered motionToday differs is
//     logged as an error and shown in red.
namespace Util::HistoryRegistry
{
	using DenoiseRegistry::MotionSource;
	using ViewHistory::Policy;

	enum class Row : std::uint8_t
	{
		// DenoiseRegistry::Signal, in its order (by reference)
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
		kSsgi,
		// outside the denoise registry
		kRtaoDetail,
		kRtaoV2,
		kRtaoCheckerboard,
		kPointWide,
		kReflectLate,
		kReflectMissMask,
		kSsrtRtSmooth,
		kNrdCommon,
		kSsgiContactAo,
		kFogScatterNear,
		kFogScatterFar,
		kSkylighting,
		kIblFollow,
		kCubemapCapture,
		kVanillaVl,
		kDlss,
		kFsr,
		kTaa,
		kVrs,
		kNeuralNetwork,
		kNeuralStable,
		kSsrtConfidence,
		kRtaoNormalHistory,
		kSpatialFilters,
		kReceiverIdentity,
		kCount
	};
	inline constexpr std::size_t kRowCount = static_cast<std::size_t>(Row::kCount);

	enum class Key : std::uint8_t
	{
		kPixel,
		kPixelPerLight,
		kFroxel,
		kProbe,
		kTile,
		kNone
	};

	struct Info
	{
		Row id;
		std::string_view name;   ///< the status-line name
		std::string_view owner;  ///< owner feature
		Key key;
		Policy policy;
		std::optional<DenoiseRegistry::Signal> denoise;  ///< the DenoiseRegistry row it is (motion read from there)
		MotionSource motionToday;                        ///< used only when denoise is empty
		MotionSource motionTarget;                       ///< used only when denoise is empty
		std::string_view tolerance;                      ///< Common/HistoryReproject.hlsli row (C5a), or how it decides
		std::string_view resetBy;                        ///< how the row drops its history on a ViewHistory reset (new arm)
	};

	using enum MotionSource;
	inline constexpr std::array<Info, kRowCount> kRows = { {
		{ Row::kSun, "RT sun (Penumbra history4 / SIGMA)", "Ray Tracing", Key::kPixel, Policy::kScreen, DenoiseRegistry::Signal::kSun, kNone, kNone,
			"kHRHistoryRadial; filters kHRPlane + kHREdge; body mark kHRNear, kHRBodyHistory, kHRBodyPlane, kHRBodyNotNearer; trace group fill kHRRtFill + kHREdge, stable normal kHRNear",
			"history4Valid / sigmaHistoryValid cleared at the frame start (SIGMA: CLEAR_AND_RESTART)" },
		{ Row::kPointSlots, "RT point slots (Penumbra v2)", "Ray Tracing", Key::kPixelPerLight, Policy::kScreen, DenoiseRegistry::Signal::kPointSlots, kNone, kNone,
			"kHRHistoryRadial + kHRPlane; moving receivers kHRClean + kHRCleanPlane; Match kHRMatch; edge weights kHREdge; trace: stable selection kHRHistoryRadial, normal fits kHRNormal60, sun reuse kHRNear", "pointHistoryValid cleared at the frame start" },
		{ Row::kRemainder, "RT point remainder", "Ray Tracing", Key::kPixel, Policy::kScreen, DenoiseRegistry::Signal::kRemainder, kNone, kNone, "kHRHistoryRadial + kHRPlane, kHREdge",
			"pointRemHistoryValid cleared at the frame start" },
		{ Row::kHair, "RT hair (raw, no history)", "Ray Tracing", Key::kNone, Policy::kNone, DenoiseRegistry::Signal::kHair, kNone, kNone, "-", "no history" },
		{ Row::kSkinTrans, "RT skin transmission (raw, no history)", "Ray Tracing", Key::kNone, Policy::kNone, DenoiseRegistry::Signal::kSkinTrans, kNone, kNone, "-",
			"no history" },
		{ Row::kRtao, "RTAO (large-scale history)", "Ray Tracing", Key::kPixel, Policy::kScreen, DenoiseRegistry::Signal::kRtao, kNone, kNone, "kHRRtao; filters kHRRelDepth, kHRRtaoPlane, kHRRtaoPlaneNormal, kHRNormal45; specular occlusion kHRSpecOcc; trace smooth-normal keep kHRAoKeep",
			"aoHistoryValid cleared at the frame start (also without Temporal v2)" },
		{ Row::kFroxel, "RT fog visibility (froxels)", "Exponential Height Fog", Key::kFroxel, Policy::kScreen, DenoiseRegistry::Signal::kFroxel, kNone, kNone,
			"froxel reprojection (fog-owned)", "inherits the fog's history-valid flag" },
		{ Row::kReflection, "RT reflections (SSRT specular REBLUR)", "Screen Space Ray Tracing", Key::kPixel, Policy::kScreen, DenoiseRegistry::Signal::kReflection, kNone,
			kNone, "NRD internal", "rides the SSRT specular reset" },
		{ Row::kSsrtSpec, "SSRT specular (SVGF / REBLUR)", "Screen Space Ray Tracing", Key::kPixel, Policy::kScreen, DenoiseRegistry::Signal::kSsrtSpec, kNone, kNone,
			"NRD internal / SVGF: kHRSsrtPlane + kHRSsrtNormal (history), kHRSsrtFilter (a-trous); RT gather kHRGather", "historyClearPending + resetReblurSpecular" },
		{ Row::kSsrtDiff, "SSRT diffuse (SVGF / REBLUR)", "Screen Space Ray Tracing", Key::kPixel, Policy::kScreen, DenoiseRegistry::Signal::kSsrtDiff, kNone, kNone,
			"NRD internal / SVGF: kHRSsrtPlane + kHRSsrtNormal (history), kHRSsrtFilter (a-trous, variance, pre-blur), kHRSsrtSparse (sparse resolve)", "historyClearPending + resetReblurDiffuse" },
		{ Row::kSsgi, "SSGI (radiance, indirect light, AO accumulation)", "Screen Space GI", Key::kPixel, Policy::kScreen, DenoiseRegistry::Signal::kSsgi, kNone, kNone,
			"kHRSsgi; blur kHRSsgiBlur; upsample kHRSsgiUpsample", "ContactFlags bit 3 (HR_ONE_RULE shaders): no history tap, accumulation back to 1" },
		{ Row::kRtaoDetail, "RTAO detail history", "Ray Tracing", Key::kPixel, Policy::kScreen, std::nullopt, kThisFrameMV, kThisFrameMV, "kHRRtao",
			"aoDetailHistoryValid cleared at the frame start" },
		{ Row::kRtaoV2, "RTAO Temporal v2 geometry / lengths", "Ray Tracing", Key::kPixel, Policy::kScreen, std::nullopt, kThisFrameMV, kThisFrameMV, "kHRRtao; fix blur kHRFixBlur",
			"aoV2Valid cleared at the frame start" },
		{ Row::kRtaoCheckerboard, "RTAO checkerboard reconstruction", "Ray Tracing", Key::kPixel, Policy::kScreen, std::nullopt, kThisFrameMV, kThisFrameMV,
			"kHRRtao (RTAOResolveCS: HR_Agree of last frame's depth + normal, bilinear 2x2)", "its resolve history off on the reset frame" },
		{ Row::kPointWide, "RT point wide tiles", "Ray Tracing", Key::kTile, Policy::kScreen, std::nullopt, kCameraLastMVLightMotion, kRTMotionChain, "kHRHistoryRadial",
			"pointWideHistoryValid cleared at the frame start" },
		{ Row::kReflectLate, "Reflections One Frame Late", "Ray Tracing", Key::kPixel, Policy::kScreen, std::nullopt, kCamera, kThisFrameMV, "kHRNear",
			"the late record is not reprojected on the reset frame (the land Gap Fill waits for this frame's record)" },
		{ Row::kReflectMissMask, "Reflections miss mask (53k)", "Ray Tracing", Key::kPixel, Policy::kScreen, std::nullopt, kCamera, kCamera, "-",
			"the mask is not used on the reset frame (traces as 53j)" },
		{ Row::kSsrtRtSmooth, "SSRT RT-smooth history", "Screen Space Ray Tracing", Key::kPixel, Policy::kScreen, std::nullopt, kThisFrameMV, kThisFrameMV,
			"kHRSsrt", "rides the SSRT history clear" },
		{ Row::kNrdCommon, "NRD common settings (SSRT REBLUR)", "NRD", Key::kPixel, Policy::kScreen, std::nullopt, kThisFrameMV, kThisFrameMV, "NRD internal",
			"accumulationMode = CLEAR_AND_RESTART" },
		{ Row::kSsgiContactAo, "SSGI contact AO", "Screen Space GI", Key::kPixel, Policy::kScreen, std::nullopt, kThisFrameMV, kThisFrameMV, "kHRSsgi + kHRNear (uncovered test)",
			"ContactFlags bit 3 (HR_ONE_RULE shaders): this frame's value only" },
		{ Row::kFogScatterNear, "Fog scattering (near)", "Exponential Height Fog", Key::kFroxel, Policy::kScreen, std::nullopt, kCamera, kCamera,
			"froxel reprojection", "temporalHistoryValid false for the frame" },
		{ Row::kFogScatterFar, "Fog scattering (far)", "Exponential Height Fog", Key::kFroxel, Policy::kScreen, std::nullopt, kCamera, kCamera, "froxel reprojection",
			"temporalHistoryValidFar false for the frame" },
		{ Row::kSkylighting, "Skylighting accumulation", "Skylighting", Key::kProbe, Policy::kWorld, std::nullopt, kNone, kNone, "world space",
			"ViewHistory's load / teleport events (world policy)" },
		{ Row::kIblFollow, "IBL follow", "IBL", Key::kProbe, Policy::kWorld, std::nullopt, kNone, kNone, "world space",
			"through the cubemap capture's reset count" },
		{ Row::kCubemapCapture, "Dynamic cubemap captures", "Dynamic Cubemaps", Key::kProbe, Policy::kWorld, std::nullopt, kNone, kNone, "world space",
			"ViewHistory's load / teleport events (world policy)" },
		{ Row::kVanillaVl, "Volumetric lighting temporal reprojection (ISApplyVolumetricLighting, our replacement shader)", "Volumetric Lighting", Key::kPixel,
			Policy::kScreen, std::nullopt, kGameMV, kGameMV, "kHRVlHistory; blur kHRVlBlur", "SharedData Batch39Flags bit 31 (the screen reset): no history tap that frame" },
		{ Row::kDlss, "DLSS SR / RR / DLSS-G", "Upscaling", Key::kPixel, Policy::kScreenFg, std::nullopt, kGameMV, kGameMV, "DLSS internal",
			"slConstants.reset" },
		{ Row::kFsr, "FSR 3", "Upscaling", Key::kPixel, Policy::kScreen, std::nullopt, kGameMV, kGameMV, "FSR internal", "dispatch reset" },
		{ Row::kTaa, "Game TAA", "engine", Key::kPixel, Policy::kNone, std::nullopt, kGameMV, kGameMV, "engine", "engine-owned (not ours)" },
		{ Row::kVrs, "VRS rate statistics", "Variable Rate Shading", Key::kTile, Policy::kScreen, std::nullopt, kNone, kNone, "-", "HistoryValid false for the frame" },
		{ Row::kNeuralNetwork, "Neural Rendering network history (DLSS NR)", "Upscaling", Key::kPixel, Policy::kScreen, std::nullopt, kGameMV, kGameMV, "network internal; Finalize guide weights kHRNrGuide",
			"the network's reset input (frame chain rule + ViewHistory)" },
		{ Row::kNeuralStable, "Neural Rendering Stabilise history", "Upscaling", Key::kPixel, Policy::kScreen, std::nullopt, kGameMV, kGameMV, "kHRRelDepth (rel = DepthTolerance)",
			"historyValid false for the frame" },
		{ Row::kSsrtConfidence, "SSRT ambient confidence history", "Screen Space Ray Tracing", Key::kPixel, Policy::kScreen, std::nullopt, kThisFrameMV, kThisFrameMV,
			"kHRSsrtConfHistory; filter kHRSsrtConf, kHRSsrtConfNormal, kHRSsrtConfPlane", "historyClearPending (ClearDenoiserHistory clears it)" },
		{ Row::kRtaoNormalHistory, "RTAO / reflections smooth-normal history (AONormalPrep)", "Ray Tracing", Key::kPixel, Policy::kScreen, std::nullopt, kCameraPlusLastFrameMV,
			kCameraPlusLastFrameMV, "kHRAoNormalA / kHRAoNormalB (depth + normal 0.1..0.4), ring kHRAoRing; TraceReflectCS reads it with kHRReflectStale", "last frame's depth / normal record dropped at the frame start" },
		{ Row::kSpatialFilters, "Same-surface neighbour weights without a history", "several", Key::kNone, Policy::kNone, std::nullopt, kNone, kNone,
			"Screen-Space Shadows edge smoothing kHRSssEdge; Soft Sun Shadows kHRPlane + kHREdge; Subsurface Scattering kHRSssNeighbour + Burley kHRSssBurleyNormal, snow SSS kHRSnowSss", "no history" },
		{ Row::kReceiverIdentity, "Shaded fragment against the depth buffer / its record (no history)", "Lighting / Water", Key::kNone, Policy::kNone, std::nullopt, kNone,
			kNone, "kHRNear (SSPLS, RT point / water records), kHROwnSurface, kHRHairRecord, kHRHairShell", "no history" },
	} };

	inline constexpr bool kRowsInOrder = [] {
		for (std::size_t i = 0; i < kRowCount; ++i)
			if (static_cast<std::size_t>(kRows[i].id) != i)
				return false;
		for (std::size_t i = 0; i < DenoiseRegistry::kSignalCount; ++i)
			if (!kRows[i].denoise || static_cast<std::size_t>(*kRows[i].denoise) != i)
				return false;
		return true;
	}();
	static_assert(kRowsInOrder, "HistoryRegistry::kRows must be in Row order, the DenoiseRegistry rows first and in Signal order");

	[[nodiscard]] constexpr const Info& Get(Row a_row) { return kRows[static_cast<std::size_t>(a_row)]; }
	/// The row's motion source today: from DenoiseRegistry::kEntries for its 11 signals (by reference), else the row's own.
	[[nodiscard]] constexpr MotionSource MotionToday(Row a_row)
	{
		const auto& info = Get(a_row);
		return info.denoise ? DenoiseRegistry::Get(*info.denoise).motionToday : info.motionToday;
	}
	[[nodiscard]] constexpr MotionSource MotionTarget(Row a_row)
	{
		const auto& info = Get(a_row);
		return info.denoise ? DenoiseRegistry::Get(*info.denoise).motionTarget : info.motionTarget;
	}
	[[nodiscard]] std::string_view MotionName(MotionSource a_source);

	// Motion truth, compile-time part (self-test 2): the sites that pass a fixed motion source (no runtime choice) are checked here; the sites
	// whose motion depends on a bound texture report it at run time (NoteMotion). A registry edit that contradicts a fixed site fails the build.
	static_assert(MotionToday(Row::kRemainder) == MotionSource::kCamera, "PointRemainderCS gets no motion vectors (camera only)");
	static_assert(MotionToday(Row::kReflectLate) == MotionSource::kCamera, "ReflectReprojectCS reprojects by the camera only");
	static_assert(MotionToday(Row::kReflection) == MotionSource::kCamera, "the reflection row describes the one-frame-late path (camera only)");
	static_assert(MotionToday(Row::kSun) == MotionSource::kCameraPlusLastFrameMV, "CombineCS: kCombineMotionHistory always on (48o) with last frame's MVs at t7");
	static_assert(MotionToday(Row::kPointSlots) == MotionSource::kCameraLastMVLightMotion, "PV2: last frame's MVs (t6) + the per-slot light motion");
	static_assert(MotionToday(Row::kDlss) == MotionSource::kGameMV, "DLSS: the game's motion vectors");

	/// A site ran its temporal step this frame; a_dropped = it did not read any history this frame (reset, first frame, invalid).
	/// Stamped with ViewHistory's frame (a DLSS-G submit inside Present counts for the frame it presents).
	void NoteRan(Row a_row, bool a_dropped);
	/// The motion source the C++ gives this row's shader this frame (self-test 2).
	void NoteMotion(Row a_row, MotionSource a_actual);
	/// ViewHistory::BeginFrame: closes the previous frame's reset-coverage check (self-test 1).
	void EndFrame(std::uint32_t a_frame, std::uint32_t a_bits);

	struct Stats
	{
		std::uint64_t checkedResets = 0;  ///< frames with a screen reset that were checked
		std::uint64_t missed = 0;         ///< row-frames that ran and kept history on a reset frame
		std::uint32_t missedLastFrame = 0;
		std::string lastMissed;
		std::uint32_t motionMismatchRows = 0;
	};
	[[nodiscard]] Stats GetStats();

	/// F11 > Ray Tracing > Ray Tracing > Diagnostics > History Registry: the self-test lines and the table.
	void DrawDiagnostics();
}
