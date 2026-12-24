// Offline check of src/Utils/LightShadowWindow.h: medians against sorted samples, maxima, per-light bookkeeping, clearing, the log line; and what a
// frame of it costs together with the clock reads of GpuPhaseTimeline::LightWorkScope.
// Build (x64 Native Tools prompt, in the repo): cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src tools\light_shadow_window_test.cpp && light_shadow_window_test.exe
#include "Utils/LightShadowWindow.h"

#include <cmath>
#include <cstdio>
#include <limits>
#include <memory>
#include <random>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace Util::LightShadowWindow;

namespace
{
	int g_failures = 0;
	void Check(bool a_ok, const char* a_what)
	{
		if (!a_ok) {
			++g_failures;
			std::printf("FAIL %s\n", a_what);
		}
	}

	std::int64_t Now()
	{
		LARGE_INTEGER t;
		QueryPerformanceCounter(&t);
		return t.QuadPart;
	}
}

int main()
{
	std::mt19937 rng(54);
	// Medians: within half a bin of the lower median of the sorted samples; maxima and counts exact.
	for (int round = 0; round < 2000; ++round) {
		const float width = round % 2 ? 0.01f : 16.0f;
		Series series(width);
		std::vector<float> all(1 + rng() % 400);
		std::uniform_real_distribution<float> value(0.0f, width * 1500.0f);
		for (auto& v : all) {
			v = value(rng);
			series.Add(v);
		}
		std::sort(all.begin(), all.end());
		Check(std::abs(series.Median() - all[(all.size() - 1) / 2]) <= width * 0.502f, "median");
		Check(series.Max() == all.back() && series.Count() == all.size(), "max / count");
		series.Clear();
		Check(series.Median() == 0.0f && series.Max() == 0.0f && series.Count() == 0, "clear");
	}
	{
		Series series(0.01f);
		series.Add(1000.0f);  // above every bin
		Check(series.Median() == 1000.0f && series.Max() == 1000.0f, "above the bins");
		series.Clear();
		series.Add(-1.0f);
		series.Add(std::numeric_limits<float>::quiet_NaN());
		Check(series.Median() == 0.0f && series.Max() == 0.0f && series.Count() == 2, "negative and NaN count as 0");
	}
	auto window = std::make_unique<Window>();
	int ids[12]{};
	{
		// Two lights, one of them in every second frame only.
		for (int i = 0; i < 100; ++i) {
			const LightWork work[2] = { { &ids[0], 0x000CC20D, true, false, 1.005f, 0.0f, 4.005f, 4000 }, { &ids[1], 0x13000007, false, true, 0.505f, 0.105f, 1.005f, 1000 } };
			window->Add(work, i % 2 ? 2 : 1);
		}
		Check(window->Frames() == 100 && window->LightCount() == 2, "frames and lights");
		Check(window->At(0).cost.draws.Count() == 100 && window->At(1).cost.draws.Count() == 50, "frames per light");
		Check(window->Frame().draws.Max() == 5000.0f && std::abs(window->Frame().collectMs.Max() - 1.51f) < 1e-4f, "frame totals are sums");
		const auto line = window->Describe("SolitudeBluePalace", 60.0);
		std::printf("%s\n", line.c_str());
		Check(line.starts_with("SolitudeBluePalace, 60 s, 100 frames, median / max: 1 / 2 lights, collect ") && line.find('\n') == std::string::npos, "the line's head");
		Check(line.find("| 000CC20D spot 100 frames: ") != std::string::npos && line.find("| 13000007 point 50 frames: ") != std::string::npos && line.find("with its kept map, 50 times: collect 0.50 / 0.50 ms (check 0.10 / 0.10)") != std::string::npos, "the line's lights");
		// The order of the lights in a frame does not matter.
		const LightWork swapped[2] = { { &ids[1], 0x13000007, false, false, 0.5f, 0.0f, 1.0f, 1000 }, { &ids[0], 0x000CC20D, true, false, 1.0f, 0.0f, 4.0f, 4000 } };
		window->Add(swapped, 2);
		Check(window->LightCount() == 2 && window->At(0).cost.draws.Count() == 101, "same lights, another order");
	}
	{
		window->Clear();
		Check(window->Frames() == 0 && window->LightCount() == 0, "cleared");
		LightWork work[12];
		for (int i = 0; i < 12; ++i)
			work[i] = { &ids[i], static_cast<std::uint32_t>(i), false, false, 1.0f, 0.0f, 1.0f, 10 };
		window->Add(work, 12);
		Check(window->LightCount() == Window::kLights && window->Frame().draws.Max() == 120.0f, "more lights than slots: totals keep them");
		Check(window->Describe("", 1.0).starts_with("?, 1 s, 1 frames"), "no scene name");
		window->Clear();
		window->Add(work + 4, 1);
		Check(window->LightCount() == 1 && window->At(0).light == &ids[4] && window->At(0).cost.draws.Count() == 1, "a cleared slot starts from nothing");
	}
	{
		// Cost per frame with four lights: 16 clock reads and one Add; and of the line.
		LARGE_INTEGER frequency;
		QueryPerformanceFrequency(&frequency);
		const double toUs = 1e6 / static_cast<double>(frequency.QuadPart);
		constexpr int kFrames = 200000;
		window->Clear();
		LightWork work[4];
		const std::int64_t start = Now();
		for (int f = 0; f < kFrames; ++f) {
			for (int l = 0; l < 4; ++l) {
				work[l] = { &ids[l], 1, false };
				const std::int64_t a = Now(), b = Now(), c = Now(), d = Now();
				work[l].collectMs = static_cast<float>(static_cast<double>(b - a) * toUs) + static_cast<float>(f % 700) * 0.01f;
				work[l].drawMs = static_cast<float>(static_cast<double>(d - c) * toUs) + static_cast<float>(f % 1300) * 0.01f;
				work[l].draws = static_cast<std::uint32_t>(f % 9000);
			}
			window->Add(work, 4);
		}
		const double frameUs = static_cast<double>(Now() - start) * toUs / kFrames;
		const std::int64_t line = Now();
		const auto text = window->Describe("Scene", 60.0);
		window->Clear();
		std::printf("cost: %.2f us per frame (4 lights), %.0f us per line\n", frameUs, static_cast<double>(Now() - line) * toUs);
		Check(!text.empty(), "text");
	}
	if (g_failures)
		std::printf("%d FAILED\n", g_failures);
	else
		std::printf("all passed\n");
	return g_failures ? 1 : 0;
}
