#pragma once

#include <cstdint>

/**
 * @brief (54k) The rules of "Prepare When Arriving": when a loading screen's destination is complete enough to be prepared on the main
 * thread, and when a cell may be captured behind it. Pure (no game, no device): tools/arrival_gate_test.cpp drives the load sequences
 * through exactly these functions.
 *
 * Three moments start the preparation, all on the main thread. Two with the game's loading screen still up:
 *  - a teleport's PositionPlayer finish (doors, fast travel; 49c);
 *  - (54k) SKSE's post-load-game message of a save load that succeeded: SKSE sends it when the game's load function has returned, so the cells
 *    are attached, their references have their 3D and the player stands at the saved place. The main thread hides the LoadingMenu only
 *    after the message's handlers have returned (54g: message +19873 / hide +19937 ms, 54j: +10047 / +10107 ms, same thread), so the
 *    loading screen waits for the work, and the fade-in starts after it.
 * Save loads have no teleport events at all; a new game's message (kNewGame) comes before the world is loaded and starts nothing.
 *  - the first world frame after a loading screen that had neither (a new game, or a way the game moves the player without these events), before
 *    anything of that frame is presented: what the player sees until it is done is still the loading screen's last picture (NotPreparedYet).
 *
 * No cell is captured behind a loading screen before the player is there. A cell's fully-loaded event says that its references are known, not that they
 * have their 3D: in a save load it comes seconds before (03:45 log of 12-25: +434 ms, the 3D by +18329 ms), and a cell captured then is captured empty.
 */
namespace RayTracingArrival
{
	/// The engine events of one loading screen (QPC times, 0 = not seen).
	struct TransitionEvents
	{
		std::int64_t loadingOpen = 0, loadingClose = 0, teleportPre = 0, teleportFinish = 0, fastTravelEnd = 0, loadGame = 0;
		std::int64_t postLoadGame = 0;  ///< (54k) SKSE's post-load-game of a load that succeeded
		std::int64_t firstCell = 0, lastCell = 0;
		std::uint32_t cells = 0;
		bool pending = false;  ///< its events line is not logged yet
	};

	/// The player stands at the destination: the teleport finished, or the save was loaded.
	constexpr bool Arrived(const TransitionEvents& a_events)
	{
		if (a_events.loadingOpen == 0)
			return false;
		return (a_events.teleportFinish >= a_events.loadingOpen && a_events.teleportFinish >= a_events.teleportPre) ||
		       a_events.loadGame >= a_events.loadingOpen || a_events.postLoadGame >= a_events.loadingOpen;
	}

	/// Where the player is, as far as the events of this loading screen say.
	enum class Place
	{
		kOnTheWay,   ///< not there yet: what is loaded has no 3D, or not all of it
		kArrived,    ///< at the destination, the loading screen still up
		kWorldShown  ///< the loading screen has closed: the world is rendered from where the player is
	};

	constexpr Place PlaceOf(const TransitionEvents& a_events)
	{
		if (a_events.loadingOpen != 0 && a_events.loadingClose >= a_events.loadingOpen)
			return Place::kWorldShown;
		return Arrived(a_events) ? Place::kArrived : Place::kOnTheWay;
	}

	/// A queued fully-loaded cell belongs to this loading screen (the queue is filled from any thread).
	constexpr bool CellOfThisLoad(std::int64_t a_cellQpc, std::int64_t a_loadingOpen) { return a_loadingOpen != 0 && a_cellQpc >= a_loadingOpen; }

	/// Frames an attached cell without its own event waits after it was first seen, once the player has arrived.
	inline constexpr std::uint32_t kGateArrivedFrames = 20;

	/// Behind a loading screen a cell is captured once the player is there, never before: at once when its own event came (or the world is shown), else
	/// a moment later.
	constexpr bool CellMayBeCaptured(bool a_fullyLoaded, Place a_place, std::uint32_t a_framesSeen)
	{
		return a_place == Place::kWorldShown || (a_place == Place::kArrived && (a_fullyLoaded || a_framesSeen >= kGateArrivedFrames));
	}

	enum class From
	{
		kTeleport,     ///< PositionPlayer finish
		kSaveLoad,     ///< SKSE's post-load-game
		kAfterLoading  ///< the first world frame after a loading screen that had neither
	};

	/// A world frame is about to be made: was the destination of the last loading screen (opened at a_opened) never prepared? a_preparedFor: the loading
	/// screen the last preparation belongs to.
	constexpr bool NotPreparedYet(bool a_loadingOpen, bool a_handedOff, std::int64_t a_opened, std::int64_t a_preparedFor)
	{
		return !a_loadingOpen && !a_handedOff && a_opened != 0 && a_preparedFor != a_opened;
	}

	/// At most this long on the main thread. A save load has everything to do at once (its cells finish on job threads, and the first one of a
	/// session finds empty memory pools); past the cap the rest would go to visible frames, so it gets the longer one. So has a new game.
	constexpr double CapMs(From a_from) { return a_from == From::kTeleport ? 3000.0 : 6000.0; }

	struct Inputs
	{
		bool loadSucceeded = true;   ///< SKSE's result (save loads)
		bool loadingOpen = false;    ///< the loading screen is up (or its last picture still stands: From::kAfterLoading)
		bool worldThread = false;    ///< this is the thread that renders the world
		bool wanted = false;         ///< Ray Tracing has work to do with the current settings
		bool running = false;        ///< not off / unavailable / failed (the top-up starts it on a first load)
		bool backendReady = false;
		bool faulted = false;        ///< an earlier step behind a loading screen faulted: off for the session
		bool stepRunning = false;    ///< a cell-event step is on the stack
		bool d3d11WaitPending = false;  ///< the last world frame left a D3D11 wait (needs the context the loading screen is using)
	};

	enum class Verdict
	{
		kRun,
		kNoLoadingScreen,  ///< nothing to hide the work behind
		kLoadFailed,
		kOtherThread,
		kNotWanted,
		kNotRunning,
		kBackendNotReady,
		kFaulted,
		kStepRunning,
		kWaitPending
	};

	constexpr Verdict Decide(const Inputs& a_in)
	{
		if (!a_in.loadingOpen)
			return Verdict::kNoLoadingScreen;
		if (!a_in.loadSucceeded)
			return Verdict::kLoadFailed;
		if (!a_in.worldThread)
			return Verdict::kOtherThread;
		if (!a_in.wanted)
			return Verdict::kNotWanted;
		if (!a_in.running)
			return Verdict::kNotRunning;
		if (!a_in.backendReady)
			return Verdict::kBackendNotReady;
		if (a_in.faulted)
			return Verdict::kFaulted;
		if (a_in.stepRunning)
			return Verdict::kStepRunning;
		if (a_in.d3d11WaitPending)
			return Verdict::kWaitPending;
		return Verdict::kRun;
	}

	constexpr const char* Name(Verdict a_verdict)
	{
		switch (a_verdict) {
		case Verdict::kRun:
			return "run";
		case Verdict::kNoLoadingScreen:
			return "no loading screen up";
		case Verdict::kLoadFailed:
			return "the game reports that the load failed";
		case Verdict::kOtherThread:
			return "not on the thread the world is rendered on";
		case Verdict::kNotWanted:
			return "Ray Tracing off";
		case Verdict::kNotRunning:
			return "Ray Tracing not running";
		case Verdict::kBackendNotReady:
			return "backend not ready";
		case Verdict::kFaulted:
			return "off after a fault";
		case Verdict::kStepRunning:
			return "a cell-event step is running";
		case Verdict::kWaitPending:
			return "a D3D11 wait of the last world frame still pending";
		}
		return "?";
	}
}
