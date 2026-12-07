// (53ad) State-machine harness for the global DLSS RR route (src/Features/RRRoute.h).
// Build: cl /std:c++20 /EHsc /nologo /I src\Features tools\rr_route_test.cpp && rr_route_test.exe
// Models Upscaling (flag, epoch, running) and the three participants exactly as RayTracing.cpp / ScreenSpaceRayTracing.cpp call RRRoute,
// walks every trigger, prints the table and checks the invariants: every participant ends at RR (only while RR runs) or at its own
// non-RR choice; never "RR without RR"; SSRT diffuse never RR; a non-RR pick sticks.
#include "RRRoute.h"

#include <cstdio>
#include <cstdlib>
#include <string>

namespace
{
	// Sun: 0 Off, 2 Penumbra, 3 DLSS RR, 4 SIGMA. Point: 2 Penumbra v2, 3 DLSS RR. SSRT: 0 Off, 1 SVGF, 2 REBLUR, 3 DLSS RR.
	constexpr int kSunRR = 3, kSunPenumbra = 2, kPointRR = 3, kPointV2 = 2, kSsrtRR = 3, kSsrtReblur = 2;

	struct Upscaling
	{
		bool flag = false;
		bool dlss = true;       // Upscaling method DLSS (else FSR / TAA)
		bool available = true;  // featureDLSS_RR (false: no RR / RenderDoc)
		bool evalOk = true;
		std::uint32_t epoch = 0;
		void Set(bool a_on)
		{
			if (flag == a_on)
				return;
			flag = a_on;
			evalOk = true;
			++epoch;
		}
		std::uint32_t okStreak = 0;
		void Evaluate(bool a_ok) { RRRoute::Debounce(evalOk, okStreak, a_ok); }  // as Upscaling's RR evaluate result
		bool Running() const { return flag && available && dlss && evalOk; }
	} up;

	struct Sun
	{
		int choice = kSunPenumbra, nonRR = kSunPenumbra;
		std::uint32_t seen = RRRoute::kNeverSeen;
	} sun;
	struct Point
	{
		int choice = kPointV2, nonRR = kPointV2;
		std::uint32_t seen = RRRoute::kNeverSeen;
	} point;
	struct Ssrt
	{
		int choice = kSsrtReblur, nonRR = kSsrtReblur;
		std::uint32_t seen = RRRoute::kNeverSeen;
	} ssrt;

	void Sync()
	{
		RRRoute::Reconcile(sun.choice, sun.nonRR, kSunRR, kSunPenumbra, up.flag, up.epoch, sun.seen);
		std::uint32_t pointSeen = point.seen;
		RRRoute::Reconcile(point.choice, point.nonRR, kPointRR, kPointV2, up.flag, up.epoch, pointSeen);
		point.seen = pointSeen;
		RRRoute::Reconcile(ssrt.choice, ssrt.nonRR, kSsrtRR, kSsrtReblur, up.flag, up.epoch, ssrt.seen);
	}

	void Want(RRRoute::Want a_want)
	{
		if (a_want != RRRoute::Want::kNothing)
			up.Set(a_want == RRRoute::Want::kOn);
	}
	void PickSun(int a_value)
	{
		const int previous = sun.choice;
		sun.choice = a_value;
		Want(RRRoute::Pick(sun.choice, sun.nonRR, kSunRR, kSunPenumbra, previous, up.flag));
		Sync();
	}
	void PickPoint(int a_value)
	{
		const int previous = point.choice;
		point.choice = a_value;
		Want(RRRoute::Pick(point.choice, point.nonRR, kPointRR, kPointV2, previous, up.flag));
		Sync();
	}
	void PickSsrt(int a_value)
	{
		const int previous = ssrt.choice;
		ssrt.choice = a_value;
		Want(RRRoute::Pick(ssrt.choice, ssrt.nonRR, kSsrtRR, kSsrtReblur, previous, up.flag));
		Sync();
	}
	void Load(bool a_flag, int a_sun, int a_sunNonRR, int a_point, int a_ssrt, int a_ssrtNonRR)
	{
		up.flag = a_flag;
		up.evalOk = true;
		++up.epoch;
		sun = { a_sun, a_sunNonRR == kSunRR ? kSunPenumbra : a_sunNonRR, RRRoute::kNeverSeen };
		point = { a_point, kPointV2, RRRoute::kNeverSeen };  // the point NonRR is always Penumbra v2 (53b list)
		ssrt = { a_ssrt, a_ssrtNonRR, RRRoute::kNeverSeen };
		Sync();
	}

	const char* SunName(int v) { return v == 0 ? "Off" : v == 2 ? "Penumbra" : v == 3 ? "RR" : v == 4 ? "SIGMA" : "?"; }
	const char* PointName(int v) { return v == 2 ? "PenumbraV2" : v == 3 ? "RR" : "?"; }
	const char* SsrtName(int v) { return v == 0 ? "Off" : v == 1 ? "SVGF" : v == 2 ? "REBLUR" : v == 3 ? "RR" : "?"; }

	int failures = 0;
	void Row(const char* a_trigger)
	{
		Sync();
		const bool run = up.Running();
		const int sunEff = RRRoute::Effective(sun.choice, sun.nonRR, kSunRR, kSunPenumbra, run);
		const int pointEff = RRRoute::Effective(point.choice, point.nonRR, kPointRR, kPointV2, run);
		const int specEff = RRRoute::Effective(ssrt.choice, ssrt.nonRR, kSsrtRR, kSsrtReblur, run);
		const int diffEff = ssrt.choice == kSsrtRR ? RRRoute::NonRR(ssrt.nonRR, kSsrtRR, kSsrtReblur) : ssrt.choice;
		std::printf("| %-46s | %-3s %-3s | %-8s/%-8s -> %-8s | %-10s -> %-10s | %-6s/%-6s -> spec %-6s diff %-6s |\n", a_trigger, up.flag ? "on" : "off",
			run ? "run" : "---", SunName(sun.choice), SunName(sun.nonRR), SunName(sunEff), PointName(point.choice), PointName(pointEff),
			SsrtName(ssrt.choice), SsrtName(ssrt.nonRR), SsrtName(specEff), SsrtName(diffEff));
		auto check = [&](bool a_ok, const char* a_what) {
			if (!a_ok) {
				std::printf("  FAIL: %s\n", a_what);
				++failures;
			}
		};
		// Invariants.
		check((sunEff == kSunRR) == run && (pointEff == kPointRR) == run && (specEff == kSsrtRR) == run, "RR effective exactly while it runs");
		check(diffEff != kSsrtRR, "SSRT diffuse never RR");
		check(sun.nonRR != kSunRR && point.nonRR != kPointRR && ssrt.nonRR != kSsrtRR, "NonRR is never RR");
		check((sun.choice == kSunRR) == up.flag && (point.choice == kPointRR) == up.flag && (ssrt.choice == kSsrtRR) == up.flag,
			"every participant's choice follows the route flag");
	}
}

int main()
{
	std::printf("| trigger | flag run | sun choice/nonRR -> eff | point choice -> eff | ssrt choice/nonRR -> spec / diff |\n");
	Load(false, kSunPenumbra, kSunPenumbra, kPointV2, kSsrtReblur, kSsrtReblur);
	Row("load: user file (RR off, Penumbra, v2, REBLUR)");
	up.Set(true);
	Row("Upscaling checkbox on");
	up.Set(false);
	Row("Upscaling checkbox off");
	PickSun(4);
	Row("sun picks SIGMA (RR off)");
	PickPoint(kPointRR);
	Row("point picks DLSS RR");
	PickSun(0);
	Row("sun picks Off while RR on");
	PickSsrt(kSsrtRR);
	Row("SSRT picks DLSS RR");
	PickSsrt(1);
	Row("SSRT picks SVGF while RR on");
	PickSun(kSunRR);
	Row("sun picks DLSS RR");
	PickPoint(kPointV2);
	Row("point picks Penumbra v2 while RR on");
	up.Set(true);
	up.dlss = false;
	Row("RR on, Upscaling FSR/TAA (not running)");
	up.dlss = true;
	Row("back to DLSS");
	up.Evaluate(false);
	Row("RR evaluate failed (immediate fallback)");
	{
		// Intermittent failures (good / bad alternating): must stay on the non-RR denoisers every frame, no flipping.
		int flips = 0;
		for (int i = 0; i < 60; ++i) {
			const bool before = up.Running();
			up.Evaluate(i % 2 == 0);
			flips += before != up.Running() ? 1 : 0;
		}
		std::printf("  intermittent evaluates (60 frames alternating): %d flips\n", flips);
		if (flips != 0 || up.Running()) {
			std::printf("  FAIL: intermittent failure flipped the denoisers\n");
			++failures;
		}
		for (std::uint32_t i = 0; i + 1 < RRRoute::kRecoverEvaluates; ++i)
			up.Evaluate(true);
		Row("29 consecutive good evaluates (still non-RR)");
		if (up.Running()) {
			std::printf("  FAIL: recovered before 30 good evaluates\n");
			++failures;
		}
	}
	up.Evaluate(true);
	Row("30th consecutive good evaluate (back on RR)");
	if (!up.Running()) {
		std::printf("  FAIL: not recovered after 30 good evaluates\n");
		++failures;
	}
	up.available = false;
	Row("RR unavailable (no RR / RenderDoc), flag saved on");
	up.available = true;
	up.Set(false);
	Row("checkbox off again");
	Load(false, kSunRR, kSunPenumbra, kPointV2, kSsrtReblur, kSsrtReblur);
	Row("load old: RR off, sun RR, point v2 (53ab bug)");
	Load(false, kSunPenumbra, kSunPenumbra, kPointRR, kSsrtReblur, kSsrtReblur);
	Row("load old: RR off, point RR only");
	Load(true, kSunPenumbra, kSunPenumbra, kPointV2, kSsrtReblur, kSsrtReblur);
	Row("load old: RR on, sun Penumbra, point v2");
	Load(true, kSunRR, kSunRR, kPointV2, 1, 1);
	Row("load old: RR on, sun RR (NonRR RR), SSRT SVGF");
	Load(true, kSunRR, 4, kPointRR, kSsrtRR, 1);
	Row("load 53ad: RR on, all RR (sun SIGMA, SSRT SVGF)");
	up.Set(false);
	Row("then checkbox off");
	std::printf(failures ? "\n%d FAILURES\n" : "\nALL INVARIANTS HOLD\n", failures);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
