#include "Utils/ViewHistory.h"

#include "Features/DynamicCubemaps.h"
#include "Features/Skylighting.h"
#include "Features/Upscaling.h"
#include "Features/Upscaling/WorldCamera.h"
#include "Globals.h"
#include "Utils/HistoryRegistry.h"  // (stage C, C4)
#include "State.h"

#include <cmath>
#include <deque>
#include <format>
#include <mutex>

namespace Util::ViewHistory
{
	namespace
	{
		struct Event
		{
			std::uint64_t seq = 0;
			std::uint32_t bits = 0;
			std::string reason;
		};

		struct CameraPose
		{
			bool valid = false;
			bool orthographic = false;
			float pos[3]{};
			float fwd[3]{};
			float proj[16]{};
		};

		struct StateData
		{
			std::mutex lock;
			std::deque<Event> events;  // the last kMaxEvents events (consumers read the ones after their last sequence number)
			std::uint64_t seq = 0;     // the newest event's sequence number
			std::uint64_t latchedSeq = 0;
			std::uint64_t consumedSeq[static_cast<std::size_t>(Consumer::kCount)]{};
			Frame frame;
			Stats stats;
			CameraPose begin;      // this frame's camera at BeginFrame
			CameraPose prevWorld;  // the last world camera (NoteWorldCamera)
			std::uint32_t renderW = 0, renderH = 0;
			// Moved from Upscaling (52g): the polled engine states of the previous ConfigureUpscaling.
			bool wasLoading = false;
			bool wasPaused = false;
			int firstPerson = -1;
			std::uint64_t nextMismatchLog = 1;
			std::uint64_t nextDisagreeLog = 1;
		};

		constexpr std::size_t kMaxEvents = 256;

		StateData& S()
		{
			static StateData s;
			return s;
		}

		// The events that also drive Streamline's own (legacy) reset: exactly the RequestTemporalReset calls before stage C.
		constexpr std::uint32_t kLegacyDlssEvents = kLoad | kPauseEnd | kPovSwitch | kMapContext | kFgResume;

		void PushLocked(StateData& s, std::uint32_t a_bits, std::string_view a_reason)
		{
			s.events.push_back(Event{ ++s.seq, a_bits, std::string(a_reason) });
			while (s.events.size() > kMaxEvents)
				s.events.pop_front();
		}

		// The world camera, read ONLY through UpscalingCamera::GetWorldCamera (contract "世界相机单一来源"): posAdjust, the normalised forward
		// axis of the inverse view, the unjittered projection (Streamline's reading of the same camera).
		CameraPose WorldPose()
		{
			const auto camera = UpscalingCamera::GetWorldCamera();
			CameraPose pose;
			pose.pos[0] = camera.posAdjust.x;
			pose.pos[1] = camera.posAdjust.y;
			pose.pos[2] = camera.posAdjust.z;
			const float f[3] = { camera.viewInverse._31, camera.viewInverse._32, camera.viewInverse._33 };
			const float fwdLength = std::sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
			for (int i = 0; i < 3; ++i)
				pose.fwd[i] = f[i] / std::max(fwdLength, 1e-6f);
			std::memcpy(pose.proj, &camera.projectionUnjittered._11, sizeof(pose.proj));
			pose.orthographic = std::abs(camera.projectionUnjittered._44) > 0.5f;
			pose.valid = std::isfinite(pose.pos[0]) && std::isfinite(pose.pos[1]) && std::isfinite(pose.pos[2]);
			return pose;
		}

		std::string JoinReasons(const StateData& s, std::uint64_t a_after, std::uint32_t a_mask, std::uint32_t& o_bits)
		{
			std::string reasons;
			o_bits = 0;
			for (const auto& e : s.events) {
				if (e.seq <= a_after || (e.bits & a_mask) == 0u)
					continue;
				o_bits |= e.bits & a_mask;
				if (reasons.find(e.reason) == std::string::npos)
					reasons += reasons.empty() ? e.reason : std::format(" + {}", e.reason);
			}
			return reasons;
		}
	}

	bool Enabled()
	{
		return globals::features::upscaling.settings.historyResetOneSignal;
	}

	std::string BitNames(std::uint32_t a_bits)
	{
		static constexpr const char* kNames[kBitCount] = { "cut", "teleport", "load", "pov", "map", "pause end", "fg resume", "resolution" };
		std::string out;
		for (std::uint32_t i = 0; i < kBitCount; ++i)
			if (a_bits & (1u << i))
				out += out.empty() ? kNames[i] : std::format(" / {}", kNames[i]);
		return out.empty() ? std::string("none") : out;
	}

	static void NoteEventImpl(std::uint32_t a_bits, std::string_view a_reason, bool a_legacy)
	{
		if (a_bits == 0u)
			return;
		{
			auto& s = S();
			std::scoped_lock l(s.lock);
			PushLocked(s, a_bits, a_reason);
		}
		// The old arm (and the shadow-mode comparison) keeps Streamline's own request exactly as before stage C.
		if (a_legacy && (a_bits & kLegacyDlssEvents))
			Upscaling::streamline.RequestTemporalReset(a_reason);
		// World policy (new arm): world-space histories (Skylighting accumulation, the dynamic cubemap captures, and through their reset count IBL
		// follow) reset at the event itself, as their own loading-screen sinks did (those sinks stand down while the switch is on).
		if (Enabled() && (a_bits & kWorldMask)) {
			if (globals::features::skylighting.loaded)
				globals::features::skylighting.queuedResetSkylighting = true;
			if (globals::features::dynamicCubemaps.loaded) {
				globals::features::dynamicCubemaps.resetCapture[0] = true;
				globals::features::dynamicCubemaps.resetCapture[1] = true;
			}
			HistoryRegistry::NoteRan(HistoryRegistry::Row::kSkylighting, true);
			HistoryRegistry::NoteRan(HistoryRegistry::Row::kCubemapCapture, true);
		}
	}

	void NoteEvent(std::uint32_t a_bits, std::string_view a_reason)
	{
		NoteEventImpl(a_bits, a_reason, true);
	}

	void PollEngineEvents()
	{
		// (52g; always on since 53a; moved here in stage C) The events after which the previous frame has nothing to do with this one.
		// Called from ConfigureUpscaling, which runs before this frame's DLSS constants are submitted, so the reset lands in this frame.
		auto& s = S();
		auto* ui = globals::game::ui;
		const bool loading = ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
		const bool paused = ui && ui->GameIsPaused();
		auto* camera = RE::PlayerCamera::GetSingleton();
		const int firstPerson = camera ? (camera->IsInFirstPerson() ? 1 : 0) : -1;
		if (s.wasLoading && !loading)
			Upscaling::streamline.RequestTemporalReset("loading screen ended");  // old arm only: ViewHistory's kLoad is the loading-screen event below
		else if (s.wasPaused && !paused)
			NoteEvent(kPauseEnd, "menu closed");
		if (s.firstPerson >= 0 && firstPerson >= 0 && firstPerson != s.firstPerson)
			NoteEvent(kPovSwitch, firstPerson ? "switched to first person" : "switched to third person");
		s.wasLoading = loading;
		s.wasPaused = paused;
		s.firstPerson = firstPerson;
	}

	namespace
	{
		// The engine events of the one signal: a loading screen's end (kLoad) and the end of a player teleport (kTeleport: doors, fast travel,
		// coc, scripted moves; PositionPlayerEvent kFinish, the event RayTracing's ArrivalPrepare(kTeleport) follows).
		struct EngineSinks :
			RE::BSTEventSink<RE::MenuOpenCloseEvent>,
			RE::BSTEventSink<RE::PositionPlayerEvent>
		{
			RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent* a_event, RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override
			{
				if (a_event && a_event->menuName == RE::LoadingMenu::MENU_NAME && !a_event->opening)
					NoteEventImpl(kLoad, "loading screen ended", false);  // Streamline's old-arm request comes from PollEngineEvents
				return RE::BSEventNotifyControl::kContinue;
			}
			RE::BSEventNotifyControl ProcessEvent(const RE::PositionPlayerEvent* a_event, RE::BSTEventSource<RE::PositionPlayerEvent>*) override
			{
				if (a_event && a_event->type.get() == RE::PositionPlayerEvent::EVENT_TYPE::kFinish)
					NoteEventImpl(kTeleport, "teleport (player moved by the game)", false);
				return RE::BSEventNotifyControl::kContinue;
			}
		};
		EngineSinks g_sinks;
		bool g_menuSinkRegistered = false;
		bool g_playerSinkRegistered = false;
	}

	void RegisterSinks()
	{
		if (!g_menuSinkRegistered) {
			if (auto* ui = RE::UI::GetSingleton()) {
				ui->AddEventSink<RE::MenuOpenCloseEvent>(&g_sinks);
				g_menuSinkRegistered = true;
			}
		}
		if (!g_playerSinkRegistered) {
			if (auto* player = RE::PlayerCharacter::GetSingleton()) {
				player->AsPositionPlayerEventSource()->AddEventSink(&g_sinks);
				g_playerSinkRegistered = true;
			}
		}
		// One log line per change (kDataLoaded, then each retry from BeginFrame that connects one); never silent: the status line shows it too.
		static int s_logged = -1;
		const int state = (g_menuSinkRegistered ? 1 : 0) | (g_playerSinkRegistered ? 2 : 0);
		if (state != s_logged) {
			s_logged = state;
			const auto text = std::format("[ViewHistory] engine sinks: loading screen {}, teleport {}", g_menuSinkRegistered ? "registered" : "not yet (retried every frame)",
				g_playerSinkRegistered ? "registered" : "not yet (retried every frame)");
			if (state == 3)
				logger::info("{}", text);
			else
				logger::warn("{}", text);
		}
	}

	void BeginFrame()
	{
		// (stage C) The engine sinks until both are connected (the player singleton may not exist at kDataLoaded; RayTracing::RegisterEventSinks and
		// the light registry retry the same way).
		if (!g_menuSinkRegistered || !g_playerSinkRegistered)
			RegisterSinks();
		auto& s = S();
		// (stage C, C4) Close the previous frame's reset-coverage self-test (every site of that frame has reported by now, a DLSS-G submit
		// inside Present included).
		{
			const Frame previous = ThisFrame();
			HistoryRegistry::EndFrame(previous.frame, previous.bits);
		}
		const std::uint32_t frameNow = globals::state ? globals::state->frameCount : 0u;
		const CameraPose pose = WorldPose();

		// The render size (upscaler quality mode): screen size x the upscaler's scale this frame.
		std::uint32_t renderW = 0, renderH = 0;
		if (globals::state) {
			const auto& scale = globals::features::upscaling.resolutionScale;
			renderW = static_cast<std::uint32_t>(globals::state->screenSize.x * scale.x + 0.5f);
			renderH = static_cast<std::uint32_t>(globals::state->screenSize.y * scale.y + 0.5f);
		}

		std::scoped_lock l(s.lock);
		// (52g thresholds, Streamline's formula) A camera that jumped since the last world frame: 300 units in one frame (sprinting 10-20,
		// a galloping horse about 30, a fast third-person orbit 100-150) or more than 50 degrees (a fast flick is 10-30 at 45-55 fps). The
		// orthographic world map is left to the map's own event.
		if (pose.valid && !pose.orthographic && s.prevWorld.valid) {
			const float dx = pose.pos[0] - s.prevWorld.pos[0], dy = pose.pos[1] - s.prevWorld.pos[1], dz = pose.pos[2] - s.prevWorld.pos[2];
			const float moved = std::sqrt(dx * dx + dy * dy + dz * dz);
			const float cosTurn = pose.fwd[0] * s.prevWorld.fwd[0] + pose.fwd[1] * s.prevWorld.fwd[1] + pose.fwd[2] * s.prevWorld.fwd[2];
			if (moved > kCutDistance)
				PushLocked(s, kCut, std::format("camera cut (moved {:.0f} units in one frame)", moved));
			else if (cosTurn < kCutCosAngle)
				PushLocked(s, kCut, std::format("camera cut (turned {:.0f} degrees in one frame)", std::acos(std::clamp(cosTurn, -1.0f, 1.0f)) * 57.29578f));
		}
		if (renderW && renderH) {
			if (s.renderW && (renderW != s.renderW || renderH != s.renderH))
				PushLocked(s, kResolutionChange, std::format("render size {}x{} -> {}x{}", s.renderW, s.renderH, renderW, renderH));
			s.renderW = renderW;
			s.renderH = renderH;
		}

		Frame f;
		f.frame = frameNow;
		f.reasons = JoinReasons(s, s.latchedSeq, 0xFFFFFFFFu, f.bits);
		s.latchedSeq = s.seq;
		f.cameraValid = pose.valid && !pose.orthographic;
		f.epoch = s.frame.epoch;
		f.framesSinceReset = s.frame.framesSinceReset;
		++s.stats.frames;
		if (f.bits & kScreenMask) {
			++f.epoch;
			f.framesSinceReset = 0;
			++s.stats.resets;
			s.stats.lastResetFrame = frameNow;
			s.stats.lastResetBits = f.bits;
			s.stats.lastResetReasons = f.reasons;
			logger::info("[ViewHistory] history reset: {} ({}; frame {}; {})", f.reasons, BitNames(f.bits), frameNow,
				Enabled() ? "one signal for all effects (new)" : "per-feature rules (old) in effect; shadow mode");
		} else {
			++f.framesSinceReset;
			if (f.bits)
				logger::info("[ViewHistory] {} ({}; frame {}): no screen-space reset", f.reasons, BitNames(f.bits), frameNow);
		}
		s.frame = std::move(f);
		s.begin = pose;
	}

	void NoteWorldCamera()
	{
		auto& s = S();
		const CameraPose world = WorldPose();
		const std::uint32_t frameNow = globals::state ? globals::state->frameCount : 0u;
		std::scoped_lock l(s.lock);
		if (s.frame.frame == frameNow && s.begin.valid && world.valid) {
			// The same tolerance as Streamline's camera-read check (54o): 0.5 units, 0.05 degrees, projection 1e-3 relative.
			const float dx = s.begin.pos[0] - world.pos[0], dy = s.begin.pos[1] - world.pos[1], dz = s.begin.pos[2] - world.pos[2];
			const float posDelta = std::sqrt(dx * dx + dy * dy + dz * dz);
			const float c = s.begin.fwd[0] * world.fwd[0] + s.begin.fwd[1] * world.fwd[1] + s.begin.fwd[2] * world.fwd[2];
			const float angleDeg = std::acos(std::clamp(c, -1.0f, 1.0f)) * 57.29578f;
			bool projectionDiffers = false;
			for (int i = 0; i < 16; ++i)
				projectionDiffers |= std::abs(s.begin.proj[i] - world.proj[i]) > 1e-3f * std::max(1.0f, std::abs(world.proj[i]));
			++s.stats.cameraChecks;
			if (posDelta > 0.5f || angleDeg > 0.05f || projectionDiffers) {
				s.frame.cameraMismatch = true;
				++s.stats.cameraMismatches;
				s.stats.lastMismatchUnits = posDelta;
				s.stats.lastMismatchDegrees = angleDeg;
				if (s.stats.cameraMismatches >= s.nextMismatchLog) {
					s.nextMismatchLog *= 2;
					logger::warn("[ViewHistory] camera check: the EarlyPrepasses camera was not this frame's world camera ({} of {} frames so far; this one: "
								 "{:.1f} units, {:.2f} degrees, projection {})",
						s.stats.cameraMismatches, s.stats.cameraChecks, posDelta, angleDeg, projectionDiffers ? "differs" : "same");
				}
			}
		}
		if (world.valid)
			s.prevWorld = world;
	}

	std::uint32_t ResetBits(Consumer a_consumer)
	{
		auto& s = S();
		std::scoped_lock l(s.lock);
		if (!globals::state || s.frame.frame != globals::state->frameCount)
			return 0u;
		return s.frame.bits & ConsumerMask(a_consumer);
	}

	std::uint32_t ConsumeReset(Consumer a_consumer, std::string* o_reasons)
	{
		auto& s = S();
		std::scoped_lock l(s.lock);
		const auto index = static_cast<std::size_t>(a_consumer);
		if (index >= std::size(s.consumedSeq))
			return 0u;
		std::uint32_t bits = 0;
		std::string reasons = JoinReasons(s, s.consumedSeq[index], ConsumerMask(a_consumer), bits);
		s.consumedSeq[index] = s.seq;
		if (o_reasons)
			*o_reasons = std::move(reasons);
		return bits;
	}

	void NoteLegacyDecision(std::string_view a_consumer, bool a_legacy, bool a_viewHistory, std::string_view a_legacyReason, std::string_view a_viewHistoryReason)
	{
		if (a_legacy == a_viewHistory)
			return;
		auto& s = S();
		std::scoped_lock l(s.lock);
		++s.frame.legacyDisagree;
		++s.stats.legacyDisagree;
		s.stats.lastDisagree = std::format("{} frame {}: old rule {} ({}), one signal {} ({})", a_consumer, globals::state ? globals::state->frameCount : 0u,
			a_legacy ? "reset" : "kept", a_legacy ? a_legacyReason : "-", a_viewHistory ? "reset" : "kept", a_viewHistory ? a_viewHistoryReason : "-");
		if (s.stats.legacyDisagree <= 32 || s.stats.legacyDisagree >= s.nextDisagreeLog) {
			if (s.stats.legacyDisagree > 32)
				s.nextDisagreeLog *= 2;
			else
				s.nextDisagreeLog = 64;
			logger::info("[ViewHistory] shadow mode: {} (disagreement {})", s.stats.lastDisagree, s.stats.legacyDisagree);
		}
	}

	Frame ThisFrame()
	{
		auto& s = S();
		std::scoped_lock l(s.lock);
		return s.frame;
	}

	Stats GetStats()
	{
		auto& s = S();
		std::scoped_lock l(s.lock);
		return s.stats;
	}

	std::string StatusLine()
	{
		const Stats st = GetStats();
		const Frame f = ThisFrame();
		std::string line = Enabled() ? "one signal for all effects (new)" : "per-feature rules (old); the one signal runs in shadow mode";
		if (!g_menuSinkRegistered || !g_playerSinkRegistered)
			line += std::format("; engine events NOT connected yet (loading screen {}, teleport {}; retried every frame)", g_menuSinkRegistered ? "ok" : "missing",
				g_playerSinkRegistered ? "ok" : "missing");
		if (st.lastResetFrame == UINT32_MAX)
			line += "; no reset yet this session";
		else
			line += std::format("; last: {} ({}), {} frames ago", st.lastResetReasons, BitNames(st.lastResetBits), f.framesSinceReset);
		line += std::format("; camera check: {} mismatches in {} frames", st.cameraMismatches, st.cameraChecks);
		if (st.cameraMismatches)
			line += std::format(" (last {:.1f} units, {:.2f} degrees: the camera source is wrong)", st.lastMismatchUnits, st.lastMismatchDegrees);
		line += std::format("; old rules disagreed {} times", st.legacyDisagree);
		if (!st.lastDisagree.empty())
			line += std::format(" (last: {})", st.lastDisagree);
		return line;
	}
}
