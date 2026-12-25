// (54k) The load sequences against the rules of "Prepare When Arriving" (src/Features/RayTracing/ArrivalGate.h, the functions the plugin calls).
// Event orders and times are the ones the 54g / 54j logs show. Each sequence: how many cells may be captured inside the preparation, and how
// many are left for visible frames. No game, no device.
// cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\arrival_gate_test.cpp
#include "Features/RayTracing/ArrivalGate.h"

#include <cstdio>
#include <vector>

namespace G = RayTracingArrival;

namespace
{
	int failures = 0;

	struct World
	{
		G::TransitionEvents events;
		bool open = false;
		bool backend = false;             // made by the top-up, on the first load of a session
		std::vector<std::int64_t> cells;  // attached cells: the time of their fully-loaded event (0 = none: it stayed loaded)
		int captured = 0, runs = 0, early = 0;
		std::int64_t preparedFor = 0;
		G::Verdict last = G::Verdict::kNoLoadingScreen;
		double cap = 0.0;

		void Open(std::int64_t a_t)
		{
			events = {};
			events.loadingOpen = a_t;
			open = true;
			cells.clear();
			captured = runs = early = 0;
		}
		/// The cells' events, on the main thread: the plugin's step runs in each of them, long after the cells were first seen. None may be captured there.
		void Cells(int a_count, std::int64_t a_t)
		{
			cells.insert(cells.end(), static_cast<std::size_t>(a_count), a_t);
			for (int i = 0; i < a_count; ++i)
				early += G::CellMayBeCaptured(a_t != 0 && G::CellOfThisLoad(a_t, events.loadingOpen), G::PlaceOf(events), 1000) ? 1 : 0;
		}
		/// The first world frame after the loading screen.
		void WorldFrame()
		{
			if (!G::NotPreparedYet(open, false, events.loadingOpen, preparedFor))
				return;
			open = true;  // (as RayTracing::ArrivalPrepare: its last picture still stands)
			Run(G::From::kAfterLoading);
			open = false;
		}
		void Run(G::From a_from, bool a_ok = true, bool a_mainThread = true)
		{
			G::Inputs in;
			in.loadSucceeded = a_ok;
			in.loadingOpen = open;
			in.wanted = in.running = true;
			in.worldThread = a_mainThread;
			backend = backend || (open && a_mainThread);
			in.backendReady = backend;
			last = G::Decide(in);
			if (last != G::Verdict::kRun)
				return;
			++runs;
			preparedFor = events.loadingOpen;
			cap = G::CapMs(a_from);
			captured = 0;
			for (const auto t : cells)  // 60 presents of the loading-screen thread
				captured += G::CellMayBeCaptured(t != 0 && G::CellOfThisLoad(t, events.loadingOpen), G::PlaceOf(events), a_from == G::From::kAfterLoading ? 0 : 60) ? 1 : 0;
		}
		void PostLoad(std::int64_t a_t, bool a_ok = true)
		{
			if (a_ok && open)
				events.postLoadGame = a_t;
			Run(G::From::kSaveLoad, a_ok);
		}
		void Teleport(std::int64_t a_pre, std::int64_t a_finish)
		{
			events.teleportPre = a_pre;
			events.teleportFinish = a_finish;
			Run(G::From::kTeleport);
		}
		void Close(std::int64_t a_t)
		{
			open = false;
			events.loadingClose = a_t;
		}
	};

	void Check(const char* a_name, const World& a_world, int a_runs, int a_left, double a_cap)
	{
		const int left = static_cast<int>(a_world.cells.size()) - a_world.captured;
		const bool ok = a_world.runs == a_runs && left == a_left && (a_runs == 0 || a_world.cap == a_cap) && a_world.early == 0;
		failures += ok ? 0 : 1;
		std::printf("%s  %-58s runs %d, cells prepared %d, left for visible frames %d, cap %.0f ms (%s)\n", ok ? "PASS" : "FAIL", a_name, a_world.runs,
			a_world.captured, left, a_world.cap, G::Name(a_world.last));
	}
}

int main()
{
	World w;
	w.Open(1000);
	w.Cells(26, 1695);
	w.PostLoad(11047);
	Check("first save load into an exterior", w, 1, 0, 6000.0);
	w.Close(11107);
	w.WorldFrame();
	Check("... and its first world frame prepares nothing again", w, 1, 0, 6000.0);

	w.Open(20000);
	w.Cells(1, 20900);
	w.PostLoad(21500);
	Check("save load into an interior", w, 1, 0, 6000.0);
	w.Close(21560);

	w.Open(30000);
	w.Cells(1, 30800);
	w.Teleport(30100, 31000);
	Check("door", w, 1, 0, 3000.0);
	w.Close(31001);

	w.Open(40000);
	w.Cells(5, 0);      // kept loaded across the quickload: attached, no event of their own
	w.Cells(20, 41000);
	w.PostLoad(42000);
	Check("quickload in the same place", w, 1, 0, 6000.0);
	w.Close(42060);

	w.Open(50000);
	w.Cells(25, 51000);
	w.PostLoad(52000);
	Check("reload after a death / a second save", w, 1, 0, 6000.0);
	w.Teleport(52010, 52500);
	Check("... and a teleport behind the same loading screen", w, 2, 0, 3000.0);
	w.Close(52501);

	w.Open(60000);
	w.Cells(25, 61000);
	w.PostLoad(62000, false);
	Check("failed load", w, 0, 25, 0.0);
	w.Close(62060);

	w.PostLoad(70000);
	Check("post-load-game without a loading screen", w, 0, 25, 0.0);

	w.Open(80000);
	w.Cells(25, 79000);  // events of the load before
	w.Run(G::From::kSaveLoad, true, false);
	Check("message on another thread", w, 0, 25, 0.0);
	w.cells.clear();
	w.Close(80100);

	// 54j's rule set: nothing starts the preparation of a save load.
	w.Open(90000);
	w.Cells(26, 90695);
	Check("(54j: the first save load, for comparison)", w, 0, 26, 0.0);

	// Neither a teleport nor a save load: the first world frame prepares it, once.
	w.Open(100000);
	w.Cells(25, 100500);
	w.Cells(1, 0);
	Check("a new game, behind the loading screen", w, 0, 26, 0.0);
	w.Close(104000);
	w.WorldFrame();
	w.WorldFrame();
	Check("... and its first world frames", w, 1, 0, 6000.0);

	G::TransitionEvents stale;
	stale.loadingOpen = 100;
	stale.postLoadGame = 50;
	stale.teleportPre = 120;
	stale.teleportFinish = 110;
	if (G::Arrived(stale) || G::Arrived({})) {
		++failures;
		std::puts("FAIL  events of an earlier loading screen count as arrived");
	}
	std::printf("%s\n", failures ? "FAILED" : "all passed");
	return failures ? 1 : 0;
}
