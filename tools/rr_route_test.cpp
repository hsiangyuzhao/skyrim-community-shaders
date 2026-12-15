// (53ad) State-machine harness for the global DLSS RR route (src/Features/RRRoute.h).
// Build: cl /std:c++20 /EHsc /nologo /I src\Features tools\rr_route_test.cpp && rr_route_test.exe
// (S3.2) + the denoise route machine (DenoiseRoute.h) against the b90edf9c6 code; --mutate N (1..5) must FAIL.
// Models Upscaling (flag, epoch, running) and the three participants exactly as RayTracing.cpp / ScreenSpaceRayTracing.cpp call RRRoute,
// walks every trigger, prints the table and checks the invariants: every participant ends at RR (only while RR runs) or at its own
// non-RR choice; never "RR without RR"; SSRT diffuse never RR; a non-RR pick sticks.
#include "RRRoute.h"
#include "RayTracing/DenoiseRoute.h"  // (S3.2)

#include <algorithm>

#include <cstdio>
#include <cstdlib>
#include <string>

// ---------------------------------------------------------------------------------------------
// (S3.2 C2) The denoise route machine (src/Features/RayTracing/DenoiseRoute.h) against the b90edf9c6 code it replaces (the oracle,
// copied below verbatim apart from member -> parameter). Pre-registration: tools/screfrender/s32-definitions.md S32.3.
// Mutations (--mutate N, each must FAIL): 1 NonRR forced to RR; 2 recovery streak 29; 3 remainder not following the points;
// 4 a SIGMA creation failure mapped to Off; 5 the PV2 chain failure mapped to RR while RR is not running.
// ---------------------------------------------------------------------------------------------
namespace Oracle
{
	// RayTracing::ValidDenoiser (RayTracing.h:1693, DenoiserMode::Count = 5).
	int ValidDenoiser(int a_value) { return (a_value == 0 || (a_value >= 2 && a_value < 5)) ? a_value : 2; }
	// RayTracing::EffectiveDenoiser (Settings.cpp:266).
	int EffectiveDenoiser(int a_denoiser, int a_nonRR, bool a_rrActive) { return RRRoute::Effective(ValidDenoiser(a_denoiser), ValidDenoiser(a_nonRR), 3, 2, a_rrActive); }
	// RayTracing::EffectivePointDenoiser (Settings.cpp:275) without the v1 term (pointV2Failed: the S3.2 ladder, checked by its own rule).
	int EffectivePointDenoiser(int a_point, int a_nonRR, bool a_rrActive)
	{
		const int choice = std::clamp(a_point, 0, 4 - 1);
		return RRRoute::Effective(choice, std::clamp(a_nonRR, 0, 4 - 1), 3, 2, a_rrActive);
	}
	// The frame setup's sun sampling (RayTracing.cpp:4113-4120).
	struct Sampling
	{
		bool worldNoise, adaptive, singleRay;
	};
	Sampling SunSampling(int a_denoiser, bool a_sigmaMode)
	{
		const bool worldNoise = a_denoiser == 0;
		bool adaptive = a_denoiser != 0;
		bool singleRay = false;
		if (a_sigmaMode) {
			adaptive = false;
			singleRay = true;  // baseRays = 1, patterns 0
		}
		return { worldNoise, adaptive, singleRay };
	}
	// The point white noise (RayTracing.cpp:5538 / 7149).
	bool PointWhiteNoise(int a_effective) { return a_effective == 3; }
	// ScreenSpaceRayTracing::RequestedDenoiser (ScreenSpaceRayTracing.h:1190).
	int RequestedDenoiser(int a_method, int a_nonRR, bool a_specular, bool a_rrRunning)
	{
		if (a_method != 3)
			return a_method;
		if (a_specular && a_rrRunning)
			return 3;
		return a_nonRR == 3 ? 2 : a_nonRR;
	}
	// ScreenSpaceRayTracing::ResolveDenoisers' resolve lambda (ScreenSpaceRayTracing.cpp:1820-1850), diffuse then specular.
	struct Resolved
	{
		int diffuse, specular;
		const char* reason;
	};
	Resolved Resolve(int a_reqDiffuse, int a_reqSpecular, bool a_reblurDiffuse, bool a_reblurSpecular, bool a_svgfDiffuse, bool a_svgfSpecular, bool a_vr, bool a_nrdLoaded)
	{
		const char* denoiserFallbackReason = nullptr;
		auto resolve = [&](int a_requested, bool a_reblurReady, bool a_svgfOk) -> int {
			switch (a_requested) {
			case 3:
				return 0;
			case 0:
				return 0;
			case 1:
				if (a_svgfOk)
					return 1;
				denoiserFallbackReason = "SVGF failed to load (see the log).";
				return 0;
			case 2:
			default:
				if (a_reblurReady)
					return 2;
				if (a_svgfOk) {
					if (!denoiserFallbackReason) {
						if (a_vr)
							denoiserFallbackReason = "REBLUR is not available in VR.";
						else if (!a_nrdLoaded)
							denoiserFallbackReason = "the NRD feature is not loaded.";
						else
							denoiserFallbackReason = "REBLUR failed to start (see the log).";
					}
					return 1;
				}
				denoiserFallbackReason = "neither REBLUR nor SVGF could be loaded (see the log).";
				return 0;
			}
		};
		Resolved r{};
		r.diffuse = resolve(a_reqDiffuse, a_reblurDiffuse, a_svgfDiffuse);
		r.specular = resolve(a_reqSpecular, a_reblurSpecular, a_svgfSpecular);
		r.reason = denoiserFallbackReason;
		return r;
	}
}

namespace
{
	int g_mut = 0;

	// The new functions as the plugin calls them, with the mutation hooks.
	int NewSunEffective(int a_c, int a_n, bool a_run) { return DenoiseRoute::SunEffective(a_c, a_n, a_run); }
	int NewPointEffective(int a_c, int a_n, bool a_run) { return DenoiseRoute::PointEffective(a_c, a_n, a_run); }
	DenoiseRoute::SunSampling NewSunSampling(int a_eff, bool a_sigmaRunning)
	{
		if (g_mut == 4 && a_eff == DenoiseRoute::kSunSigma && !a_sigmaRunning)
			a_eff = DenoiseRoute::kSunOff;  // m4
		return DenoiseRoute::SunSamplingFor(a_eff, a_sigmaRunning);
	}
	int NewRemainder(int a_point) { return g_mut == 3 ? DenoiseRoute::kPointV2 : DenoiseRoute::RemainderMode(a_point); }
	int NewPointRun(int a_eff, bool a_chainFailed, bool a_rrDecodeFailed, bool a_run)
	{
		if (g_mut == 5 && a_eff == DenoiseRoute::kPointV2 && a_chainFailed)
			return DenoiseRoute::kPointRR;  // m5
		return DenoiseRoute::PointRun(a_eff, a_chainFailed, a_rrDecodeFailed, a_run);
	}

	int routeFailures = 0;
	void RouteFail(const char* a_what, int a_a, int a_b, int a_c, int a_d)
	{
		if (routeFailures < 12)
			std::printf("  FAIL (route machine): %s [%d %d %d %d]\n", a_what, a_a, a_b, a_c, a_d);
		++routeFailures;
	}

	// The pure-function sweeps (every input value the plugin can hand them, and the invalid ones).
	void RouteMachineSweeps()
	{
		std::uint64_t checks = 0;
		for (int v = -10; v <= 10; ++v, ++checks)
			if (DenoiseRoute::ValidSun(v) != Oracle::ValidDenoiser(v))
				RouteFail("ValidSun", v, 0, 0, 0);
		for (int c = -3; c <= 7; ++c)
			for (int n = -3; n <= 7; ++n)
				for (int run = 0; run < 2; ++run) {
					++checks;
					if (NewSunEffective(c, n, run != 0) != Oracle::EffectiveDenoiser(c, n, run != 0))
						RouteFail("SunEffective", c, n, run, 0);
					if (NewPointEffective(c, n, run != 0) != Oracle::EffectivePointDenoiser(c, n, run != 0))
						RouteFail("PointEffective", c, n, run, 0);
				}
		for (int e = -1; e <= 5; ++e)
			for (int s = 0; s < 2; ++s) {
				// sigmaMode is true only with SIGMA in effect (and its instance created); every pair is compared anyway.
				++checks;
				const auto a = NewSunSampling(e, s != 0);
				const auto b = Oracle::SunSampling(e, s != 0);
				if (a.worldNoise != b.worldNoise || a.adaptive != b.adaptive || a.singleRay != b.singleRay)
					RouteFail("SunSampling", e, s, 0, 0);
				if (DenoiseRoute::PointWhiteNoise(e) != Oracle::PointWhiteNoise(e))
					RouteFail("PointWhiteNoise", e, 0, 0, 0);
			}
		// SIGMA selected, its instance could not be created (sigmaMode false): the small filter's sampling (R2 + adaptive), never Off's.
		{
			const auto a = NewSunSampling(DenoiseRoute::kSunSigma, false);
			if (a.worldNoise || !a.adaptive || a.singleRay)
				RouteFail("SIGMA creation failure samples as Off", 4, 0, 0, 0);
		}
		for (int m = 0; m <= 5; ++m)  // (C10) + out-of-range saved values (they pass through to the REBLUR default)
			for (int n = 0; n <= 5; ++n)
				for (int sp = 0; sp < 2; ++sp)
					for (int run = 0; run < 2; ++run) {
						++checks;
						if (DenoiseRoute::SsrtRequested(m, n, sp != 0, run != 0) != Oracle::RequestedDenoiser(m, n, sp != 0, run != 0))
							RouteFail("SsrtRequested", m, n, sp, run);
					}
		for (int rd = 0; rd <= 5; ++rd)
			for (int rs = 0; rs <= 5; ++rs)
				for (int bits = 0; bits < 64; ++bits) {
					++checks;
					const bool reD = bits & 1, reS = bits & 2, svD = bits & 4, svS = bits & 8, vr = bits & 16, nrd = bits & 32;
					const auto o = Oracle::Resolve(rd, rs, reD, reS, svD, svS, vr, nrd);
					const auto d = DenoiseRoute::SsrtResolve(rd, reD, svD, vr, nrd);
					const auto s = DenoiseRoute::SsrtResolve(rs, reS, svS, vr, nrd);
					const auto reason = DenoiseRoute::SsrtCombineReason(DenoiseRoute::SsrtCombineReason(DenoiseRoute::SsrtFallback::kNone, d.reason), s.reason);
					const char* text = DenoiseRoute::SsrtFallbackText(reason);
					const bool sameText = (text == nullptr && o.reason == nullptr) || (text && o.reason && std::string(text) == o.reason);
					if (d.effective != o.diffuse || s.effective != o.specular || !sameText)
						RouteFail("SsrtResolve", rd, rs, bits, 0);
				}
		// The remainder takes the point route.
		for (int p = 0; p <= 3; ++p, ++checks)
			if (NewRemainder(p) != p)
				RouteFail("remainder does not follow the point slots", p, 0, 0, 0);
		// The point failure ladder (S3.2, DEC #1 / Q3; its own rule: the oracle had v1 here).
		for (int e = 0; e <= 3; ++e)
			for (int bits = 0; bits < 8; ++bits) {
				++checks;
				const bool chain = bits & 1, decode = bits & 2, run = bits & 4;
				const int r = NewPointRun(e, chain, decode, run);
				int want = e;
				if (e == DenoiseRoute::kPointV2 && chain)
					want = (run && !decode) ? DenoiseRoute::kPointRR : DenoiseRoute::kPointWithdraw;
				else if (e == DenoiseRoute::kPointRR && decode)
					want = DenoiseRoute::kPointWithdraw;
				if (r != want)
					RouteFail("PointRun ladder", e, chain, decode, run);
				if (r == DenoiseRoute::kPointRR && e != DenoiseRoute::kPointRR && !run)  // the ladder never introduces RR while it is not running
					RouteFail("PointRun: RR while RR is not running", e, chain, decode, run);
				if (r == DenoiseRoute::kPointV2 && chain)
					RouteFail("PointRun: v2 with its chain failed", e, chain, decode, run);
			}
		std::printf("  route machine sweeps: %llu checks, %d failing\n", static_cast<unsigned long long>(checks), routeFailures);
	}
}

namespace
{
	// Sun: 0 Off, 2 Penumbra, 3 DLSS RR, 4 SIGMA. Point: 2 Penumbra v2, 3 DLSS RR. SSRT: 0 Off, 1 SVGF, 2 REBLUR, 3 DLSS RR.
	constexpr int kSunRR = 3, kSunPenumbra = 2, kPointRR = 3, kPointV2 = 2, kSsrtRR = 3, kSsrtReblur = 2;

	struct Upscaling
	{
		bool flag = false;
		bool dlss = true;       // Upscaling method DLSS (else FSR / TAA)
		bool available = true;  // featureDLSS_RR (false: no RR / RenderDoc)
		bool resources = true;  // (53ar) the RR interop textures exist (DX12SwapChain::RRResourcesPresent)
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
		void Evaluate(bool a_ok);  // as Upscaling's RR evaluate result (defined below: the S3.2 m2 mutation)
		bool Running() const { return flag && available && dlss && resources && evalOk; }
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

	// (53ar) Exhaustive trigger sequences. A self-contained world (Upscaling + the three participants as the plugin calls RRRoute) and,
	// beside it, an independent model of what each participant must return to ("own": its last non-RR choice; the SSRT diffuse combo
	// writes SSRT's). RT (sun + point) and SSRT can each be asleep (feature off / not drawn: no reconcile) for any stretch; a menu pick
	// reconciles that page first (the menus call SyncRRRoute before their combos), as the plugin does.
	struct World
	{
		Upscaling u;
		Sun s;
		Point p;
		Ssrt q;
		int ownSun = kSunPenumbra, ownPoint = kPointV2, ownSsrt = kSsrtReblur;
		bool rtAwake = true, ssrtAwake = true;
		void SyncRT()
		{
			std::uint32_t pointSeen = s.seen;
			RRRoute::Reconcile(s.choice, s.nonRR, kSunRR, kSunPenumbra, u.flag, u.epoch, s.seen);
			if (g_mut == 1)
				s.nonRR = kSunRR;  // (S3.2) m1
			p.nonRR = kPointV2;
			RRRoute::Reconcile(p.choice, p.nonRR, kPointRR, kPointV2, u.flag, u.epoch, pointSeen);
		}
		void SyncSsrt() { RRRoute::Reconcile(q.choice, q.nonRR, kSsrtRR, kSsrtReblur, u.flag, u.epoch, q.seen); }
		void Frame()
		{
			if (rtAwake)
				SyncRT();
			if (ssrtAwake)
				SyncSsrt();
		}
		void Want(RRRoute::Want a_want)
		{
			if (a_want != RRRoute::Want::kNothing)
				u.Set(a_want == RRRoute::Want::kOn);
		}
		void PickSun(int a_v)
		{
			SyncRT();
			const int previous = s.choice;
			s.choice = a_v;
			Want(RRRoute::Pick(s.choice, s.nonRR, kSunRR, kSunPenumbra, previous, u.flag));
			SyncRT();
			if (a_v != kSunRR)
				ownSun = a_v;
		}
		void PickPoint(int a_v)
		{
			SyncRT();
			const int previous = p.choice;
			p.choice = a_v;
			Want(RRRoute::Pick(p.choice, p.nonRR, kPointRR, kPointV2, previous, u.flag));
			SyncRT();
			if (a_v != kPointRR)
				ownPoint = a_v;
		}
		void PickSsrt(int a_v)
		{
			SyncSsrt();
			const int previous = q.choice;
			q.choice = a_v;
			Want(RRRoute::Pick(q.choice, q.nonRR, kSsrtRR, kSsrtReblur, previous, u.flag));
			SyncSsrt();
			if (a_v != kSsrtRR)
				ownSsrt = a_v;
		}
		void PickDiffuse(int a_v)  // "Bounce Light (Diffuse) Denoiser", shown only while SSRT's choice is DLSS RR
		{
			SyncSsrt();
			if (q.choice != kSsrtRR)
				return;
			q.nonRR = a_v;
			ownSsrt = a_v;
		}
		void Load(bool a_flag, int a_sun, int a_sunNonRR, int a_point, int a_ssrt, int a_ssrtNonRR)
		{
			u = Upscaling{};
			u.flag = a_flag;
			u.epoch = 7;
			s = { a_sun, a_sunNonRR == kSunRR ? kSunPenumbra : a_sunNonRR, RRRoute::kNeverSeen };
			p = { a_point, kPointV2, RRRoute::kNeverSeen };
			q = { a_ssrt, a_ssrtNonRR, RRRoute::kNeverSeen };
			ownSun = a_sun == kSunRR ? s.nonRR : a_sun;
			ownPoint = kPointV2;
			ownSsrt = a_ssrt == kSsrtRR ? a_ssrtNonRR : a_ssrt;
			rtAwake = ssrtAwake = true;
			Frame();
		}
		// The invariants after a frame. Returns null or what broke.
		const char* Check() const
		{
			const bool run = u.Running();
			const int sunEff = RRRoute::Effective(s.choice, s.nonRR, kSunRR, kSunPenumbra, run);
			const int pointEff = RRRoute::Effective(p.choice, p.nonRR, kPointRR, kPointV2, run);
			const int specEff = RRRoute::Effective(q.choice, q.nonRR, kSsrtRR, kSsrtReblur, run);
			const int diffEff = q.choice == kSsrtRR ? RRRoute::NonRR(q.nonRR, kSsrtRR, kSsrtReblur) : q.choice;
			// (S3.2) The route machine equals the b90edf9c6 code on every state of the walk.
			if (NewSunEffective(s.choice, s.nonRR, run) != Oracle::EffectiveDenoiser(s.choice, s.nonRR, run) ||
				NewPointEffective(p.choice, p.nonRR, run) != Oracle::EffectivePointDenoiser(p.choice, p.nonRR, run))
				return "route machine: RT effective differs from the oracle";
			if (DenoiseRoute::SsrtRequested(q.choice, q.nonRR, true, run) != Oracle::RequestedDenoiser(q.choice, q.nonRR, true, run) ||
				DenoiseRoute::SsrtRequested(q.choice, q.nonRR, false, run) != Oracle::RequestedDenoiser(q.choice, q.nonRR, false, run))
				return "route machine: SSRT requested differs from the oracle";
			if (NewRemainder(NewPointEffective(p.choice, p.nonRR, run)) != NewPointEffective(p.choice, p.nonRR, run))
				return "route machine: the remainder does not follow the point slots";
			if ((sunEff == kSunRR && !run) || (pointEff == kPointRR && !run) || (specEff == kSsrtRR && !run))
				return "RR effective while RR is not running (grainy)";
			if (diffEff == kSsrtRR)
				return "SSRT diffuse on RR";
			if (s.nonRR == kSunRR || p.nonRR == kPointRR || q.nonRR == kSsrtRR)
				return "a NonRR value is RR";
			if (rtAwake) {
				if ((s.choice == kSunRR) != u.flag || (p.choice == kPointRR) != u.flag)
					return "RT choice does not follow the route (stuck)";
				if (run && (sunEff != kSunRR || pointEff != kPointRR))
					return "RT not on RR while RR runs";
				if (!u.flag && (s.choice != ownSun || p.choice != ownPoint))
					return "RT did not return to its own choice";
				if (u.flag && (s.nonRR != ownSun || p.nonRR != ownPoint))
					return "RT forgot its own choice under RR";
			}
			if (ssrtAwake) {
				if ((q.choice == kSsrtRR) != u.flag)
					return "SSRT choice does not follow the route (stuck)";
				if (run && specEff != kSsrtRR)
					return "SSRT specular not on RR while RR runs";
				if (!u.flag && q.choice != ownSsrt)
					return "SSRT did not return to its own choice";
				if (u.flag && q.nonRR != ownSsrt)
					return "SSRT forgot its own choice under RR";
				if (diffEff != ownSsrt)
					return "SSRT diffuse is not its own choice";
			}
			return nullptr;
		}
	};

	constexpr int kTriggers = 23;
	const char* const kTriggerNames[kTriggers] = { "checkbox on", "checkbox off", "sun Off", "sun Penumbra", "sun RR", "sun SIGMA", "point v2",
		"point RR", "ssrt Off", "ssrt SVGF", "ssrt REBLUR", "ssrt RR", "diffuse Off", "diffuse SVGF", "diffuse REBLUR", "method DLSS<->FSR/TAA",
		"RR available<->not", "RR textures present<->failed", "evaluate fails", "30 good evaluates", "RT asleep<->awake", "SSRT asleep<->awake",
		"plain frame" };
	void Apply(World& w, int a_t)
	{
		switch (a_t) {
		case 0: w.u.Set(true); break;
		case 1: w.u.Set(false); break;
		case 2: w.PickSun(0); break;
		case 3: w.PickSun(kSunPenumbra); break;
		case 4: w.PickSun(kSunRR); break;
		case 5: w.PickSun(4); break;
		case 6: w.PickPoint(kPointV2); break;
		case 7: w.PickPoint(kPointRR); break;
		case 8: w.PickSsrt(0); break;
		case 9: w.PickSsrt(1); break;
		case 10: w.PickSsrt(kSsrtReblur); break;
		case 11: w.PickSsrt(kSsrtRR); break;
		case 12: w.PickDiffuse(0); break;
		case 13: w.PickDiffuse(1); break;
		case 14: w.PickDiffuse(kSsrtReblur); break;
		case 15: w.u.dlss = !w.u.dlss; break;
		case 16: w.u.available = !w.u.available; break;
		case 17: w.u.resources = !w.u.resources; break;
		case 18: w.u.Evaluate(false); break;
		case 19:
			for (std::uint32_t i = 0; i < RRRoute::kRecoverEvaluates; ++i)
				w.u.Evaluate(true);
			break;
		case 20: w.rtAwake = !w.rtAwake; break;
		case 21: w.ssrtAwake = !w.ssrtAwake; break;
		default: break;
		}
		w.Frame();
	}

	std::uint64_t exhaustiveSteps = 0;
	bool Walk(const World& a_w, int a_depth, int* a_path, int a_len, const char* a_start)
	{
		for (int t = 0; t < kTriggers; ++t) {
			World w = a_w;
			Apply(w, t);
			++exhaustiveSteps;
			a_path[a_len] = t;
			if (const char* broke = w.Check()) {
				std::printf("  FAIL (exhaustive): %s\n    start: %s\n    sequence:", broke, a_start);
				for (int i = 0; i <= a_len; ++i)
					std::printf(" [%s]", kTriggerNames[a_path[i]]);
				std::printf("\n");
				return false;
			}
			if (a_depth > 1 && !Walk(w, a_depth - 1, a_path, a_len + 1, a_start))
				return false;
		}
		return true;
	}

	// Every saved state (route flag x sun choice / NonRR x point x SSRT choice / NonRR: 2 x 4 x 3 x 2 x 4 x 3 = 576) x every sequence of
	// a_depth triggers (23^depth), then a_random random sequences of a_randomLen triggers from random saved states.
	int Exhaustive(int a_depth, int a_random, int a_randomLen)
	{
		static constexpr int kSunValues[4] = { 0, kSunPenumbra, kSunRR, 4 };
		static constexpr int kSunNonRR[3] = { 0, kSunPenumbra, 4 };
		static constexpr int kPointValues[2] = { kPointV2, kPointRR };
		static constexpr int kSsrtValues[4] = { 0, 1, kSsrtReblur, kSsrtRR };
		static constexpr int kSsrtNonRR[3] = { 0, 1, kSsrtReblur };
		int fails = 0, starts = 0;
		int path[64];
		char start[160];
		for (int f = 0; f < 2; ++f)
			for (int a : kSunValues)
				for (int b : kSunNonRR)
					for (int c : kPointValues)
						for (int d : kSsrtValues)
							for (int e : kSsrtNonRR) {
								World w;
								w.Load(f != 0, a, b, c, d, e);
								std::snprintf(start, sizeof(start), "load flag %d sun %s/%s point %s ssrt %s/%s", f, SunName(a), SunName(b), PointName(c),
									SsrtName(d), SsrtName(e));
								++starts;
								if (const char* broke = w.Check()) {
									std::printf("  FAIL (load): %s; %s\n", broke, start);
									++fails;
									continue;
								}
								if (!Walk(w, a_depth, path, 0, start))
									++fails;
							}
		std::uint64_t rng = 0x9E3779B97F4A7C15ull;
		auto next = [&](std::uint64_t a_n) {
			rng ^= rng << 13;
			rng ^= rng >> 7;
			rng ^= rng << 17;
			return static_cast<int>(rng % a_n);
		};
		for (int r = 0; r < a_random && fails < 5; ++r) {
			World w;
			const int a = kSunValues[next(4)], b = kSunNonRR[next(3)], c = kPointValues[next(2)], d = kSsrtValues[next(4)], e = kSsrtNonRR[next(3)];
			const bool flag = next(2) != 0;
			w.Load(flag, a, b, c, d, e);
			std::snprintf(start, sizeof(start), "load flag %d sun %s/%s point %s ssrt %s/%s", flag ? 1 : 0, SunName(a), SunName(b), PointName(c),
				SsrtName(d), SsrtName(e));
			for (int i = 0; i < a_randomLen; ++i) {
				path[i] = next(kTriggers);
				Apply(w, path[i]);
				++exhaustiveSteps;
				if (const char* broke = w.Check()) {
					std::printf("  FAIL (random): %s\n    start: %s\n    sequence:", broke, start);
					for (int k = 0; k <= i; ++k)
						std::printf(" [%s]", kTriggerNames[path[k]]);
					std::printf("\n");
					++fails;
					break;
				}
			}
		}
		std::printf("  exhaustive: %d saved states x all %d-trigger sequences (%d triggers) + %d random %d-trigger sequences: %llu steps, %d failing\n",
			starts, a_depth, kTriggers, a_random, a_randomLen, static_cast<unsigned long long>(exhaustiveSteps), fails);
		return fails;
	}
}

void Upscaling::Evaluate(bool a_ok)
{
	if (g_mut == 2) {  // (S3.2) m2: the recovery streak one short
		if (!a_ok) {
			okStreak = 0;
			evalOk = false;
			return;
		}
		if (evalOk)
			return;
		if (++okStreak < RRRoute::kRecoverEvaluates - 1)
			return;
		evalOk = true;
		okStreak = 0;
		return;
	}
	RRRoute::Debounce(evalOk, okStreak, a_ok);
}

// (S3.2) The plugin's participant constants are the ones this harness models.
static_assert(DenoiseRoute::kSun.rr == kSunRR && DenoiseRoute::kSun.fallback == kSunPenumbra && DenoiseRoute::kPoint.rr == kPointRR &&
			  DenoiseRoute::kPoint.fallback == kPointV2 && DenoiseRoute::kSsrt.rr == kSsrtRR && DenoiseRoute::kSsrt.fallback == kSsrtReblur);

int main(int argc, char** argv)
{
	for (int i = 1; i + 1 < argc; ++i)
		if (std::string(argv[i]) == "--mutate")
			g_mut = std::atoi(argv[i + 1]);  // (S3.2) 1..5: must FAIL
	if (g_mut)
		std::printf("MUTATION m%d\n", g_mut);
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
	Row("RR available again");
	up.resources = false;
	Row("RR textures could not be created (53ar)");
	if (up.Running()) {
		std::printf("  FAIL: RR counted as running without its textures\n");
		++failures;
	}
	up.resources = true;
	Row("RR textures created");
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
	RouteMachineSweeps();  // (S3.2)
	failures += routeFailures;
	failures += g_mut ? Exhaustive(2, 20000, 40) : Exhaustive(4, 200000, 40);  // (53ar); (S3.2) a mutation run: a shorter walk
	std::printf(failures ? "\n%d FAILURES\n" : "\nALL INVARIANTS HOLD\n", failures);
	return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
