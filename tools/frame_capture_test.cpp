// (54h) The F12 / Save frame state machine (src/Utils/FrameCapture.h) and the "do the detail timers run" predicate
// (src/Utils/DetailTiming.h). Build: cl /std:c++20 /EHsc /O2 /W4 /nologo /I src tools\frame_capture_test.cpp && frame_capture_test.exe
#include "Utils/DetailTiming.h"
#include "Utils/FrameCapture.h"

#include <cmath>
#include <cstdio>
#include <random>
#include <string>
#include <vector>

namespace
{
	int g_failures = 0;
	int g_checks = 0;
	void Check(bool a_ok, const std::string& a_what)
	{
		++g_checks;
		if (!a_ok) {
			++g_failures;
			std::printf("  FAIL: %s\n", a_what.c_str());
		}
	}

	using namespace Util::FrameCapture;

	struct Save
	{
		double time;
		Action action;
		double fedSeconds;  // live numbers: how long the display state had been fed without a gap, all timers on
		bool frozenShown;   // the overlay was showing held numbers on that frame
	};

	/// What PerformanceOverlay::CaptureTick does with the machine, without the game.
	struct Game
	{
		Machine machine;
		bool overlay = true;         // overlay on screen
		bool sections = false;       // every detail table open: all timers run without a capture
		bool frozen = false;
		bool timersWork = true;
		double now = 100.0, dt = 1.0 / 60.0, window = 0.5;
		int timerFrames = 0;
		double fedSince = -1.0;
		std::vector<Save> saves;
		int accepted = 0, refused = 0;

		void Press(Source a_source = Source::Key)
		{
			if (a_source == Source::FreezeButton) {  // the button toggles
				if (frozen) {
					frozen = false;
					return;
				}
				frozen = true;
			}
			if (machine.Request(a_source) == Util::FrameCapture::Press::Rejected)
				++refused;
			else
				++accepted;
		}

		void Frame()
		{
			now += dt;
			Env env;
			env.now = now;
			env.overlayShown = overlay;
			env.frozen = frozen;
			env.timersOn = (overlay && sections) || machine.Pending();
			timerFrames = env.timersOn ? timerFrames + 1 : 0;
			env.timersDelivered = timersWork && timerFrames > 5;
			env.windowSeconds = window;
			const bool wasFrozenShown = frozen && overlay;
			const Action a = machine.Tick(env);
			if (a.unfreeze)
				frozen = false;
			if (a.feed && env.timersOn) {
				if (fedSince < 0.0)
					fedSince = now;
			} else {
				fedSince = -1.0;
			}
			if (a.save)
				saves.push_back({ now, a, fedSince < 0.0 ? 0.0 : now - fedSince, wasFrozenShown && frozen });
			if (a.freezeAfter)
				frozen = true;
		}

		void Run(double a_seconds)
		{
			for (const double end = now + a_seconds; now < end;)
				Frame();
		}
	};

	void Scenarios()
	{
		{  // the overlay hidden, menu closed, detail timing off
			Game g;
			g.overlay = false;
			g.Press();
			g.Run(2.0);
			Check(g.saves.size() == 1 && !g.saves[0].action.held && !g.saves[0].action.timedOut && g.saves[0].fedSeconds >= 0.5, "hidden: one fresh save over a full window");
			Check(!g.machine.Pending() && !g.frozen, "hidden: idle and not frozen afterwards");
		}
		{  // the overlay showing
			Game g;
			g.Run(1.0);
			g.Press();
			g.Run(2.0);
			Check(g.saves.size() == 1 && !g.frozen, "shown: one save, the overlay stays live");
			g.Press();
			g.Run(2.0);
			Check(g.saves.size() == 2 && !g.frozen, "shown: the next press is a save again, not an unfreeze");
		}
		{  // every table open already: the window is full, no waiting
			Game g;
			g.sections = true;
			g.Run(1.0);
			const double t = g.now;
			g.Press();
			g.Run(1.0);
			Check(g.saves.size() == 1 && g.saves[0].time - t < g.dt * 1.5, "all tables open: saved on the next frame");
		}
		{  // held numbers on screen
			Game g;
			g.sections = true;
			g.Run(1.0);
			g.Press(Source::FreezeButton);
			g.Run(1.0);
			Check(g.saves.size() == 1 && g.saves[0].action.held && g.frozen, "Freeze button: saves what it holds and stays frozen");
			g.Press();
			g.Frame();
			Check(g.saves.size() == 2 && g.saves[1].action.held && g.saves[1].frozenShown && g.frozen, "F12 while frozen: saves the held numbers, still shown on the picture's frame");
			g.Frame();
			Check(!g.frozen, "F12 while frozen: live again on the next frame");
			g.Run(2.0);
			Check(g.saves.size() == 2, "F12 while frozen: exactly one save");
		}
		{  // the save button does not unfreeze
			Game g;
			g.sections = true;
			g.Run(1.0);
			g.Press(Source::FreezeButton);
			g.Run(0.1);
			g.Press(Source::SaveButton);
			g.Run(1.0);
			Check(g.saves.size() == 2 && g.frozen, "Save button while frozen: saved, still frozen");
			g.Press(Source::FreezeButton);
			g.Run(1.0);
			Check(g.saves.size() == 2 && !g.frozen, "Unfreeze button: live, no save");
		}
		{  // two presses while frozen: the held numbers, then fresh ones
			Game g;
			g.sections = true;
			g.Run(1.0);
			g.Press(Source::FreezeButton);
			g.Run(0.1);
			g.Press();
			g.Press();
			g.Run(2.0);
			Check(g.saves.size() == 3 && g.saves[1].action.held && !g.saves[2].action.held && g.saves[2].fedSeconds >= 0.5 && !g.frozen, "F12 twice while frozen");
		}
		{  // frozen, then hidden
			Game g;
			g.sections = true;
			g.Run(1.0);
			g.Press(Source::FreezeButton);
			g.Run(0.1);
			g.overlay = false;
			g.Run(5.0);
			g.Press();
			g.Run(2.0);
			Check(g.saves.size() == 2 && !g.saves[1].action.held && g.saves[1].fedSeconds >= 0.5 && !g.frozen, "frozen but hidden: measures fresh numbers");
		}
		{  // the menu page's Freeze button with the overlay hidden
			Game g;
			g.overlay = false;
			g.Press(Source::FreezeButton);
			g.Run(2.0);
			Check(g.saves.size() == 1 && !g.saves[0].action.held && g.frozen, "Freeze button while hidden: measured, then held");
		}
		{  // many quick presses
			Game g;
			g.overlay = false;
			for (int i = 0; i < 6; ++i)
				g.Press();
			g.Run(5.0);
			Check(g.accepted == 4 && g.refused == 2 && g.saves.size() == 4, "six presses at once: four files, two refusals that are said");
		}
		{  // the timers never deliver
			Game g;
			g.overlay = false;
			g.timersWork = false;
			g.Press();
			g.Run(8.0);
			Check(g.saves.size() == 1 && g.saves[0].action.timedOut, "no GPU results: saved after the time limit, marked");
		}
		{  // the overlay hidden halfway through a measurement
			Game g;
			g.Press();
			g.Run(0.2);
			g.overlay = false;
			g.Run(2.0);
			Check(g.saves.size() == 1 && g.saves[0].fedSeconds >= 0.5, "hidden while measuring");
		}
		{  // 20 fps and a 2 s window
			Game g;
			g.dt = 0.05;
			g.window = 2.0;
			g.overlay = false;
			g.Press();
			g.Run(1.9);
			Check(g.saves.empty(), "2 s window: not before it is full");
			g.Run(0.5);
			Check(g.saves.size() == 1, "2 s window: saved");
		}
	}

	/// Random button mashing: every accepted press is one file, every other one was refused; live saves cover a full window.
	void Fuzz()
	{
		std::mt19937 rng(54);
		for (int run = 0; run < 20000; ++run) {
			Game g;
			g.overlay = rng() & 1;
			g.sections = rng() & 1;
			g.dt = 0.004 + (rng() % 40) * 0.001;
			int requests = 0;
			for (int i = 0; i < 400; ++i) {
				switch (rng() % 40) {
				case 0:
				case 1:
					++requests;
					g.Press();
					break;
				case 2:
					++requests;
					g.Press(Source::SaveButton);
					break;
				case 3:
					requests += g.frozen ? 0 : 1;
					g.Press(Source::FreezeButton);
					break;
				case 4:
					g.overlay = !g.overlay;
					break;
				}
				g.Frame();
			}
			g.Run(40.0 * g.dt + 12.0);
			bool ok = g.accepted + g.refused == requests && static_cast<int>(g.saves.size()) == g.accepted && !g.machine.Pending();
			for (const auto& s : g.saves)
				ok = ok && (s.action.held ? s.frozenShown : (s.action.timedOut || s.fedSeconds >= 0.5 - 1e-9));
			// A key press as the last thing leaves a visible overlay live.
			g.overlay = true;
			g.Press();
			g.Run(3.0);
			ok = ok && !g.frozen;
			Check(ok, "fuzz run " + std::to_string(run));
			if (!ok)
				return;
		}
	}

	void Predicate()
	{
		using namespace Util::DetailTiming;
		for (int bits = 0; bits < 512; ++bits) {
			Inputs in;
			in.ready = bits & 1;
			in.overlayVisible = bits & 2;
			in.showInOverlay = bits & 4;
			in.measurePerEffect = bits & 8;
			in.denoiserSection = bits & 16;
			in.driverWaitTiming = bits & 32;
			in.traceRecording = bits & 64;
			in.capturePending = bits & 128;
			in.traceLight = bits & 256;  // (54k) the light trace forces the driver waits and the pass timers only (53az)
			const bool full = (in.traceRecording && !in.traceLight) || in.capturePending;
			const bool shown = in.overlayVisible && in.showInOverlay;
			for (Kind k : { Kind::Tables, Kind::PassTimers, Kind::Denoiser, Kind::ShaderTypes, Kind::DriverWaits }) {
				// The gates before 54h, for the overlay alone.
				const bool old = shown && (k == Kind::ShaderTypes || (k == Kind::DriverWaits && in.driverWaitTiming) || ((k == Kind::Tables || k == Kind::PassTimers) && in.measurePerEffect) ||
											 (k == Kind::Denoiser && in.measurePerEffect && in.denoiserSection));
				const bool forced = full || (in.traceRecording && (k == Kind::DriverWaits || k == Kind::PassTimers));
				Check(Util::DetailTiming::Wanted(k, in) == (in.ready && (forced || old)), "predicate " + std::to_string(bits) + "/" + std::to_string(static_cast<int>(k)));
			}
		}
	}

	void Averages()
	{
		Util::DetailTiming::Average average;
		float value = 1000.0f, sum = 0.0f;  // a value from before the pause
		for (int n = 1; n <= 15; ++n) {
			const float sample = static_cast<float>((n * 7) % 11);
			sum += sample;
			const float w = average.Take();
			value = value * (1.0f - w) + sample * w;
			Check(std::abs(value - sum / n) < 1e-3f, "warm-up = the plain mean, sample " + std::to_string(n));
		}
		for (int n = 0; n < 50; ++n)
			average.Take();
		Check(average.Take() == 0.05f, "the usual weight after the warm-up");
	}
}

int main()
{
	Scenarios();
	Averages();
	Predicate();
	Fuzz();
	std::printf("%s: %d checks, %d failures\n", g_failures ? "FAILED" : "PASSED", g_checks, g_failures);
	return g_failures ? 1 : 0;
}
