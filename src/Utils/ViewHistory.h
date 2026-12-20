#pragma once

#include <cstdint>
#include <string>
#include <string_view>

// (stage C, C1) ViewHistory: the one "the previous frame is not this view" signal for every temporal history (spec-stage-c-history §3 C1).
//
// One state per frame, computed once at the top of Deferred::EarlyPrepasses (before the first temporal consumer of the frame) from the world
// camera, plus the engine events that make the previous frame meaningless (loading screen, menu, POV switch, map, frame generation resuming,
// render-size change). Each consumer asks with its policy (screen / screen+fg / world) instead of keeping a private detector.
//
// Precedents: Unreal FSceneView::bCameraCut (one per view, read by TAA / TSR, Lumen and the screen-space denoisers); NRD
// CommonSettings::accumulationMode (RESTART / CLEAR_AND_RESTART from the engine's camera-cut signal); the DLSS programming guide's one
// `reset` flag for scene changes / camera cuts; FSR 2/3's `reset` dispatch flag.
//
// Switch: F11 > Display > Upscaling > Advanced > History Reset (A/B) > "History Reset: One Signal for All Effects" (Upscaling::Settings::
// historyResetOneSignal). Old = every feature's own rule exactly as before (par54o); the detectors here still run (shadow mode, counters).
namespace Util::ViewHistory
{
	/// What happened since the previous frame (bits).
	enum Bits : std::uint32_t
	{
		kCut = 1u << 0,               ///< the world camera moved more than kCutDistance or turned more than kCutAngle since the previous world frame
		kTeleport = 1u << 1,          ///< the player was moved by the game (PositionPlayerEvent kFinish: doors, fast travel, coc, scripts)
		kLoad = 1u << 2,              ///< a loading screen ended
		kPovSwitch = 1u << 3,         ///< first person <-> third person
		kMapContext = 1u << 4,        ///< the world map opened or closed (a different camera domain)
		kPauseEnd = 1u << 5,          ///< a pausing menu closed (DLSS / DLSS-G only)
		kFgResume = 1u << 6,          ///< frame generation resumes after a hold (DLSS-G only)
		kResolutionChange = 1u << 7,  ///< the render size changed (upscaler quality mode)
		kBitCount = 8
	};

	inline constexpr std::uint32_t kScreenMask = kCut | kTeleport | kLoad | kPovSwitch | kMapContext | kResolutionChange;
	inline constexpr std::uint32_t kWorldMask = kTeleport | kLoad;
	/// DLSS SR / RR / DLSS-G: the screen policy plus pause end and FG resume (today's DLSS events). The render-size change is left out: DLSS
	/// re-creates its feature when the render size changes and never had a reset for it, so its reset frames stay identical (gate C-G1).
	inline constexpr std::uint32_t kDlssMask = (kScreenMask | kPauseEnd | kFgResume) & ~kResolutionChange;
	/// (V2 M4) Motion Blur: the screen policy plus pause end (a frame after a pausing menu may reproject against a camera from before it).
	inline constexpr std::uint32_t kMotionBlurMask = kScreenMask | kPauseEnd;

	/// The one threshold (the DLSS values, user-tested since 52g). RayTracing's 512 u / 60 degrees is retired behind the switch.
	inline constexpr float kCutDistance = 300.0f;
	inline constexpr float kCutCosAngle = 0.6427876f;  // cos 50 degrees

	enum class Policy : std::uint8_t
	{
		kScreen,    ///< cut, teleport, load, POV switch, map, resolution change: every screen-space history
		kScreenFg,  ///< screen + pause end + FG resume: DLSS / DLSS-G only (today's behaviour)
		kWorld,     ///< teleport, load: world-space data that stays valid across a cut in the same place
		kNone       ///< not reset (auto exposure: a time constant, not reprojected)
	};

	/// Who asks. Per-consumer masks live in ConsumerMask (one table, not per-feature code).
	enum class Consumer : std::uint8_t
	{
		kDlss,    ///< DLSS SR / RR / DLSS-G (screen+fg, minus resolution change)
		kFsr,     ///< FSR 3 upscaler (screen)
		kScreen,  ///< every other screen-space history: RT sun / points / remainder / RTAO / reflections / fog, SSGI, SSRT, NRD, EHF, VRS
		kWorld,   ///< Skylighting accumulation, dynamic cubemap captures (and IBL follow through their reset count)
		kMotionBlur,  ///< (V2 M4) Motion Blur: skips the frame (screen + pause end): its per-frame motion would span the cut
		kCount
	};

	[[nodiscard]] constexpr std::uint32_t ConsumerMask(Consumer a_consumer)
	{
		switch (a_consumer) {
		case Consumer::kDlss:
			return kDlssMask;
		case Consumer::kFsr:
		case Consumer::kScreen:
			return kScreenMask;
		case Consumer::kWorld:
			return kWorldMask;
		case Consumer::kMotionBlur:
			return kMotionBlurMask;
		default:
			return 0u;
		}
	}

	[[nodiscard]] constexpr Policy ConsumerPolicy(Consumer a_consumer)
	{
		switch (a_consumer) {
		case Consumer::kDlss:
			return Policy::kScreenFg;
		case Consumer::kFsr:
		case Consumer::kScreen:
			return Policy::kScreen;
		case Consumer::kWorld:
			return Policy::kWorld;
		case Consumer::kMotionBlur:
			return Policy::kScreen;
		default:
			return Policy::kNone;
		}
	}

	/// The switch (Upscaling::Settings::historyResetOneSignal). New = every consumer reads this signal; old = the per-feature rules.
	[[nodiscard]] bool Enabled();

	/// Any thread. An event for the next frame (latched at BeginFrame; once-per-submit consumers see it at their next ConsumeReset).
	/// The DLSS-relevant events also feed Streamline's legacy reset (the old arm and the shadow-mode comparison).
	void NoteEvent(std::uint32_t a_bits, std::string_view a_reason);

	/// ConfigureUpscaling (Main_UpdateJitter): loading screen end, pause end, POV switch (moved from Upscaling; same order, same frame).
	void PollEngineEvents();

	/// Registers the engine sinks (kDataLoaded): a loading screen's end (kLoad) and a player teleport's end (kTeleport). On either, while
	/// the switch is on, the world-policy consumers (Skylighting accumulation, dynamic cubemap captures) are reset synchronously.
	void RegisterSinks();

	/// Deferred::EarlyPrepasses, after UpdateSharedData: compares this frame's camera with the previous world camera, latches the events.
	void BeginFrame();

	/// Main_RenderWorld_BlendedDecals, after the world batches drew: keeps the world camera (GetWorldCamera) for the next BeginFrame and checks
	/// that BeginFrame's camera was the world camera (vh_camera_mismatch).
	void NoteWorldCamera();

	/// This frame's latched bits for a consumer's policy (0 before this frame's BeginFrame). Per-frame consumers.
	[[nodiscard]] std::uint32_t ResetBits(Consumer a_consumer);
	[[nodiscard]] inline bool Reset(Consumer a_consumer) { return ResetBits(a_consumer) != 0u; }

	/// Once-per-submit consumers (DLSS, FSR): every event of the consumer's policy since its last call, latched or not. A second call in the
	/// same frame returns 0; a frame without a call keeps the events for the next one.
	std::uint32_t ConsumeReset(Consumer a_consumer, std::string* o_reasons = nullptr);

	/// Shadow mode (gate C-G1): a legacy detector's decision next to this signal's, for the frame. A disagreement is counted (F7
	/// vh_legacy_disagree) and logged with both reasons.
	void NoteLegacyDecision(std::string_view a_consumer, bool a_legacy, bool a_viewHistory, std::string_view a_legacyReason, std::string_view a_viewHistoryReason);

	/// "bit0 / bit1 / ..." names of a bit set.
	[[nodiscard]] std::string BitNames(std::uint32_t a_bits);

	struct Frame
	{
		std::uint32_t frame = UINT32_MAX;       ///< State::frameCount of BeginFrame
		std::uint32_t bits = 0;                 ///< everything latched this frame (all policies)
		std::uint32_t epoch = 0;                ///< +1 on every frame with a screen-policy reset
		std::uint32_t framesSinceReset = 0;     ///< frames since the last screen-policy reset
		std::string reasons;                    ///< as Streamline's temporalResetReason
		bool cameraValid = false;               ///< BeginFrame read a perspective camera
		bool cameraMismatch = false;            ///< BeginFrame's camera differed from this frame's world camera
		std::uint32_t legacyDisagree = 0;       ///< legacy decisions that differed from this signal this frame
	};
	/// The current frame's state (the last BeginFrame).
	[[nodiscard]] Frame ThisFrame();

	struct Stats
	{
		std::uint64_t frames = 0;
		std::uint64_t resets = 0;            ///< frames with a screen-policy reset
		std::uint64_t cameraChecks = 0;
		std::uint64_t cameraMismatches = 0;  ///< must stay 0 on the user's routes
		std::uint64_t legacyDisagree = 0;
		std::uint32_t lastResetFrame = UINT32_MAX;
		std::uint32_t lastResetBits = 0;
		std::string lastResetReasons;
		float lastMismatchUnits = 0.0f, lastMismatchDegrees = 0.0f;
		std::string lastDisagree;
	};
	[[nodiscard]] Stats GetStats();

	/// One line for F11 > Ray Tracing > Ray Tracing > Diagnostics > History Reset (last).
	[[nodiscard]] std::string StatusLine();
}
