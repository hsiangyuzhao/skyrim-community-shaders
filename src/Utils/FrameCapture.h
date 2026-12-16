#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <deque>

/**
 * @brief (54h) When a "save this frame" press (F12, the Save frame button, the Freeze button) is written.
 *
 * Pure: no game, ImGui or D3D types (tools/frame_capture_test.cpp drives it). The overlay calls Tick once per Present,
 * before anything is drawn, whether or not the overlay is visible. Rules:
 * - Every accepted press ends in exactly one save; a press that cannot be accepted says so (Press::Rejected).
 * - Live numbers: saved once the averaging window has been fed, without a gap, for its full length with every detail timer on.
 *   Usually that is one window (0.5 s) after the press.
 * - Held numbers (frozen, and the overlay is showing them): saved at once, exactly as shown. A key press then lets go of them.
 * - Frozen but hidden: nobody can see the held numbers, so the press measures fresh ones.
 */
namespace Util::FrameCapture
{
	enum class Source
	{
		Key,          ///< F12: save; the overlay runs live afterwards
		SaveButton,   ///< "Save frame (JSON)": save, leave freezing as it is
		FreezeButton  ///< "Freeze": hold the numbers and save them
	};

	enum class Press
	{
		Accepted,
		Queued,   ///< behind a save that is still being measured
		Rejected  ///< too many waiting: not taken, the caller must say so
	};

	struct Env
	{
		double now = 0.0;            ///< seconds, monotonic
		bool overlayShown = false;   ///< the overlay is on screen this frame
		bool frozen = false;         ///< the numbers are held
		bool timersOn = false;       ///< every detail timer runs (DetailTiming, all kinds)
		bool timersDelivered = false;  ///< the GPU timers have returned results since they were switched on
		double windowSeconds = 0.5;  ///< the averaging window
	};

	struct Action
	{
		bool unfreeze = false;     ///< let go of the held numbers, before feeding
		bool feed = false;         ///< feed this frame into the display state
		bool save = false;         ///< write the frame now (after feeding)
		bool held = false;         ///< the save is of the held numbers
		bool timedOut = false;     ///< saved although the timers never delivered
		bool freezeAfter = false;  ///< hold the numbers just saved
		Source source = Source::Key;
	};

	class Machine
	{
	public:
		static constexpr std::size_t kMaxWaiting = 4;  ///< one being measured and three behind it
		static constexpr int kMinFrames = 8;           ///< GPU results come back up to 5 frames late
		static constexpr double kMinWindow = 0.25, kMaxWindow = 5.0;
		static constexpr double kExtraWait = 5.0;  ///< beyond the window, for timers that never deliver

		Press Request(Source a_source)
		{
			if (waiting.size() >= kMaxWaiting)
				return Press::Rejected;
			waiting.push_back(a_source);
			pending.store(true, std::memory_order_relaxed);
			return waiting.size() == 1 ? Press::Accepted : Press::Queued;
		}

		/// Any thread (the timers ask per draw); everything else here is render thread only.
		bool Pending() const { return pending.load(std::memory_order_relaxed); }
		std::size_t Waiting() const { return waiting.size(); }

		Action Tick(Env a_env)
		{
			Action a;
			if (unfreezeNext) {
				unfreezeNext = false;
				if (a_env.frozen) {
					a.unfreeze = true;
					a_env.frozen = false;
				}
			}

			const bool due = !waiting.empty();
			a.held = due && a_env.frozen && a_env.overlayShown;
			const bool live = due && !a.held;
			if (live && a_env.frozen) {
				a.unfreeze = true;  // frozen but hidden
				refreeze = waiting.front() == Source::FreezeButton;
			}
			a.feed = live || (a_env.overlayShown && !a_env.frozen);

			if (a.feed && a_env.timersOn) {
				if (fedFrames == 0)
					fedSince = a_env.now;
				++fedFrames;
			} else {
				fedFrames = 0;
			}

			if (!due) {
				headSince = -1.0;
				return a;
			}
			if (headSince < 0.0)
				headSince = a_env.now;

			const double window = std::clamp(a_env.windowSeconds, kMinWindow, kMaxWindow);
			const bool ready = fedFrames >= kMinFrames && a_env.now - fedSince >= window && a_env.timersDelivered;
			a.timedOut = live && !ready && a_env.now - headSince >= window + kExtraWait;
			if (!a.held && !ready && !a.timedOut)
				return a;

			a.save = true;
			a.source = waiting.front();
			waiting.pop_front();
			pending.store(!waiting.empty(), std::memory_order_relaxed);
			headSince = -1.0;
			a.freezeAfter = a.source == Source::FreezeButton && refreeze;
			refreeze = false;
			// The picture is taken of this very frame, so the held numbers stay for it and go on the next.
			const bool freezeWaiting = std::find(waiting.begin(), waiting.end(), Source::FreezeButton) != waiting.end();
			unfreezeNext = a.source == Source::Key && a.held && !freezeWaiting;
			return a;
		}

	private:
		std::deque<Source> waiting;
		std::atomic<bool> pending{ false };
		int fedFrames = 0;
		double fedSince = 0.0;
		double headSince = -1.0;
		bool unfreezeNext = false;
		bool refreeze = false;  // the Freeze button, pressed while the overlay was hidden: hold what was measured
	};
}
