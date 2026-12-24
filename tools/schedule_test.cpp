// (S3.3 C8) The schedule service's harness (s33-definitions S33.6). Pure: the step table, the deadline tracker, the timestamp layout and the
// prewarm key table (src/Features/RayTracing/ScheduleSteps.h, Prewarm.h, PointV2Plan.h); no game, no device.
// Build: cl /std:c++20 /EHsc /O2 /W4 /WX /nologo /I src\Features tools\schedule_test.cpp
// Run:   perl tools/schedule_sites.pl src > sites.txt && schedule_test.exe --sites sites.txt [--user prewarm-user.txt]
// (A) deadlines: the table and kFrameOrder (the static_asserts, rechecked with readable output) and the Tracker's two rules.
// (B) prewarm coverage: every pass the point chain can plan under a settings / latch combination is in that combination's prewarm keys;
//     (review SF5) for random settings / latch inputs, every key of every frame those inputs can trace (FramesOf, derived here; the keys
//     of a frame: Prewarm::UsedKeys, the call-site conditions written once) is in the production mapping NonPointKeys(ViewOf(inputs));
//     every getter call site in the source (schedule_sites.pl) is a table row, a point-chain file or a stated exclusion.
// (C) allocations: 10^6 simulated frames of the per-frame schedule work under a counting operator new: 0.
// (D) the failure ladder at prewarm (the production loop Prewarm::RunPointLadder): for every single failing pass shader, the latches it
//     leaves equal the ones a session of visible frames would reach (modelled here), and the frame then plans without the failing shader.
// (C) does not cover the Schedule Status lines: they allocate while F11 > Diagnostics is open only (s33-definitions S33.9).
// Mutations (-D, each must FAIL): S33_MUTATE_ORDER, S33_MUTATE_REM, S33_MUTATE_SIGMA, S33_MUTATE_ALLOC, S33_MUTATE_LADDER, S33_MUTATE_SITE, S33_MUTATE_LENVALID, S33_MUTATE_ALPHAFMT (Prewarm.h: one alpha copy variant, by the format the top-up read), S33_MUTATE_BODYMARK (Prewarm.h: the body-mark PrepareCS only with point lights on), S33_MUTATE_FOG (R8: the fog list after the froxel pass).
#include "RayTracing/Prewarm.h"
#include "RayTracing/ScheduleSteps.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <new>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace
{
	bool g_countNew = false;
	std::size_t g_news = 0;
}

void* operator new(std::size_t a_size)
{
	if (g_countNew)
		++g_news;
	if (void* p = std::malloc(a_size ? a_size : 1))
		return p;
	throw std::bad_alloc();
}
void operator delete(void* a_p) noexcept { std::free(a_p); }
void operator delete(void* a_p, std::size_t) noexcept { std::free(a_p); }

namespace
{
	int g_failures = 0;
	void Fail(const std::string& a_what)
	{
		++g_failures;
		std::printf("  FAIL: %s\n", a_what.c_str());
	}

	using Schedule::Consumer;
	using Schedule::Step;

	const char* ConsumerName(Consumer a_c)
	{
		static const char* const kNames[] = { "none", "trace list", "D3D12 AO list", "opaque lighting", "deferred composite", "SSRT specular", "water draw",
			"fog next frame", "own feature", "fog this frame" };
		return kNames[static_cast<std::size_t>(a_c)];
	}

	// ---------------------------------------------------------------------------------------------
	// (A) Deadlines
	// ---------------------------------------------------------------------------------------------
	void TestDeadlines()
	{
		std::printf("(A) deadlines\n");
		for (const auto& row : Schedule::kSteps)
			std::printf("    %-34s %-6s before %-18s %s\n", std::string(row.name).c_str(), row.d3d12 ? "D3D12" : "D3D11", ConsumerName(row.deadline),
				row.check == Schedule::Check::kRuntime ? "runtime" : "static");
		if (!Schedule::RowsInOrder())
			Fail("kSteps not in Step order");
		if (!Schedule::EverySignalScheduled())
			Fail("a denoise registry signal has no step");
		for (const auto& row : Schedule::kSteps) {
			const int s = Schedule::OrderOf(Schedule::StepNode(row.id)), c = Schedule::OrderOf(Schedule::ConsumerNode(row.deadline));
			if (s < 0 || c < 0 || s >= c)
				Fail(std::string(row.name) + " is not before its consumer (" + ConsumerName(row.deadline) + ") in kFrameOrder");
		}
		if (!Schedule::OrderMeetsDeadlines())
			Fail("OrderMeetsDeadlines() false");
		// The Tracker's rules.
		{
			Schedule::Tracker t;
			t.ConsumerRan(Consumer::kOpaqueLighting, 10);
			if (!t.StepDone(Step::kSunDenoise, 10))
				Fail("rule 1: a step finishing after its consumer this frame was not counted");
			if (t.StepDone(Step::kSunDenoise, 11))
				Fail("rule 1: a step finishing before its consumer (next frame) was counted");
			if (t.StepDone(Step::kWaterPrep, 11) || t.StepDone(Step::kBuilds, 10))
				Fail("rule 1: a statically checked step was counted");
			t.ConsumerRan(Consumer::kDeferredComposite, 11);
			if (t.StepDone(Step::kSunDenoise, 12))
				Fail("rule 1: another consumer's frame counted");
			Schedule::Tracker w;
			w.StepDone(Step::kAO, 20);
			if (!w.WaitMissing(Step::kAO, Consumer::kDeferredComposite, 20, true))
				Fail("rule 2: a pending wait at the consumer was not counted");
			if (w.WaitMissing(Step::kAO, Consumer::kDeferredComposite, 20, false))
				Fail("rule 2: no pending wait was counted");
			if (w.WaitMissing(Step::kAO, Consumer::kDeferredComposite, 21, true))
				Fail("rule 2: a step not done this frame was counted");
			if (w.WaitMissing(Step::kAO, Consumer::kOpaqueLighting, 20, true))
				Fail("rule 2: another consumer counted the step");
			if (t.total != 1 || w.total != 1 || t.violations[static_cast<std::size_t>(Step::kSunDenoise)] != 1)
				Fail("violation totals wrong");
		}
		std::printf("    %zu of %zu steps checked at run time\n", Schedule::Tracker::RuntimeChecked(), Schedule::kStepCount);
	}

	// ---------------------------------------------------------------------------------------------
	// (B) Prewarm coverage
	// ---------------------------------------------------------------------------------------------
	std::string PassKey(const PointV2Plan::Pass& a_p) { return a_p.file + "|" + a_p.defines; }

	/// The prewarm's point keys for a view and its settings / latches base (RayTracing::PrewarmPointPlans without compiling).
	/// ... and the plan-cache keys it fills (PointV2Plan::Key; RayTracing::PrewarmPointPlans builds every entry and marks it ready).
	std::set<std::uint64_t> PrewarmPlanKeys(const Prewarm::View& a_v, const PointV2Plan::In& a_base, bool a_wideFailed)
	{
		std::set<std::uint64_t> keys;
		const Prewarm::Modes modes = Prewarm::PointModes(a_v);
		for (std::size_t r = 0; r < modes.count; ++r)
			for (std::uint32_t bits = 0; bits < Prewarm::kPointRuntimeCombos; ++bits)
				keys.insert(PointV2Plan::Key(Prewarm::PointInput(a_base, modes.mode[r], bits, a_wideFailed)));
		return keys;
	}

	std::set<std::string> PrewarmPointKeys(const Prewarm::View& a_v, const PointV2Plan::In& a_base, bool a_wideFailed)
	{
		std::set<std::string> keys;
		const Prewarm::Modes modes = Prewarm::PointModes(a_v);
		for (std::size_t r = 0; r < modes.count; ++r)
			for (std::uint32_t bits = 0; bits < Prewarm::kPointRuntimeCombos; ++bits)
				for (const auto& pass : PointV2Plan::Build(Prewarm::PointInput(a_base, modes.mode[r], bits, a_wideFailed)).passes)
					keys.insert(PassKey(pass));
		return keys;
	}

	/// The point latches as one word (bit i = latch i), and the base input they give.
	constexpr int kLatches = 8;  // clean, match, wideTiles, tileClass, antiLag, fixPerf, ringFix, wide (pointWideDenoiseFailed)
	PointV2Plan::In BaseFor(std::uint32_t a_switches, std::uint32_t a_latches)
	{
		PointV2Plan::In in;
		in.tileClass = (a_switches & 1u) != 0;
		in.entry = (a_switches & 2u) != 0;
		in.antiLag = (a_switches & 4u) != 0;
		in.fixPerf = (a_switches & 8u) != 0;
		in.ringFix = (a_switches & 16u) != 0;
		in.followOpening = (a_switches & 32u) != 0;
		in.cleanFailed = (a_latches & 1u) != 0;
		in.matchFailed = (a_latches & 2u) != 0;
		in.wideTilesFailed = (a_latches & 4u) != 0;
		in.tileClassFailed = (a_latches & 8u) != 0;
		in.antiLagFailed = (a_latches & 16u) != 0;
		in.fixPerfFailed = (a_latches & 32u) != 0;
		in.ringFixFailed = (a_latches & 64u) != 0;
		return in;
	}

	void TestPointCoverage()
	{
		std::printf("(B) point coverage\n");
		std::vector<std::uint32_t> latchSets{ 0u, (1u << kLatches) - 1u };
		for (int l = 0; l < kLatches; ++l)
			latchSets.push_back(1u << l);
		std::uint64_t inputs = 0, passes = 0, missing = 0, planMissing = 0;
		for (const auto& [choice, nonRR] : { std::pair{ 2, 2 }, std::pair{ 3, 2 } })
			for (std::uint32_t sw = 0; sw < 64; ++sw)
				for (const std::uint32_t latches : latchSets) {
					Prewarm::View v;
					v.rtWanted = v.pointLights = true;
					v.pointChoice = choice;
					v.pointNonRR = nonRR;
					const bool wideFailed = (latches & 128u) != 0;
					const PointV2Plan::In baseIn = BaseFor(sw, latches);
					const std::set<std::string> prewarmed = PrewarmPointKeys(v, baseIn, wideFailed);
					const std::set<std::uint64_t> plans = PrewarmPlanKeys(v, baseIn, wideFailed);
					// What a visible frame can plan: the route's modes (RR while it runs, the non-RR choice otherwise), every runtime field set
					// directly (not through Prewarm::PointInput).
					for (const int mode : { choice, nonRR }) {
						for (std::uint32_t r = 0; r < (1u << 8); ++r) {
							PointV2Plan::In in = baseIn;
							in.mode = mode;
							in.wide = (r & 1u) && !wideFailed;
							in.motion = (r & 2u) != 0;
							in.k4 = (r & 4u) != 0;
							in.wideSRV = (r & 8u) != 0;
							in.beamOpening = (r & 16u) != 0;
							in.history = (r & 32u) != 0;
							in.wideHistoryValid = (r & 64u) != 0;
							in.lenValid = (r & 128u) != 0;
							++inputs;
							if (!plans.count(PointV2Plan::Key(in)) && ++planMissing <= 5)
								Fail("plan " + std::to_string(PointV2Plan::Key(in)) + " not built at prewarm (mode " + std::to_string(mode) + ")");
							for (const auto& pass : PointV2Plan::Build(in).passes) {
								++passes;
								if (!prewarmed.count(PassKey(pass))) {
									if (++missing <= 5)
										Fail("point pass " + PassKey(pass) + " not prewarmed (mode " + std::to_string(mode) + ")");
								}
							}
						}
					}
				}
		std::printf("    %llu inputs, %llu passes, %llu not prewarmed, %llu plans not built at prewarm\n", static_cast<unsigned long long>(inputs),
			static_cast<unsigned long long>(passes), static_cast<unsigned long long>(missing), static_cast<unsigned long long>(planMissing));
		// The RR decode only when RR is selected (the over-prewarm fixed).
		{
			Prewarm::View v;
			v.rtWanted = v.pointLights = true;
			const Prewarm::Modes m = Prewarm::PointModes(v);
			if (m.count != 1 || m.mode[0] != PointV2Plan::kModeV2)
				Fail("Penumbra v2 chosen, RR not selected: the routes must be Penumbra v2 alone");
		}
	}

	/// (S3.3 review SF5) The frames a session with these settings and latches can trace, derived here from Inputs on its own (not through
	/// Prewarm::ViewOf): the sun route each way it can run (the choice; under DLSS RR the RR route and the non-RR choice; SIGMA faulted:
	/// nothing of its own), the remainder with and without REM_LDS (REM_LDS only where the Penumbra v2 chain can run), every feature on.
	std::vector<Prewarm::FrameUse> FramesOf(const Prewarm::Inputs& a_in)
	{
		std::vector<Prewarm::FrameUse> frames;
		if (!a_in.rtWanted)
			return frames;
		using Prewarm::SunRoute;
		auto routeOf = [&](int a_denoiser) {
			if (a_denoiser == Prewarm::kSunPenumbra)
				return SunRoute::kPenumbra;
			if (a_denoiser == Prewarm::kSunSigma)
				return a_in.sigmaFaulted ? SunRoute::kOther : SunRoute::kSigma;
			return SunRoute::kOther;
		};
		std::vector<SunRoute> suns{ routeOf(a_in.sunDenoiser) };
		if (a_in.sunDenoiser == Prewarm::kSunRR)
			suns.push_back(routeOf(a_in.sunNonRR));
		const bool pointFrame = a_in.pointLightsOn;
		const bool v2Reachable = !a_in.pointChainFailed && (a_in.pointChoice == PointV2Plan::kModeV2 ||
																   (a_in.pointChoice == PointV2Plan::kModeRR && a_in.pointNonRR == PointV2Plan::kModeV2));
		// (S3.3 follow-up) The copies' format can change after the top-up read it (the layers are made later): a frame may use either variant.
		// Characters on Ray traced: a frame has some or none; PrepareDepthMask makes the marks on a frame with a point trace or a traced character.
		for (const bool characters : { false, true })
		for (const bool rgba : { false, true })
		for (const SunRoute sun : suns)
			for (const bool lds : { false, true }) {
				if ((lds && (!v2Reachable || a_in.pointRemLdsFailed)) || (characters && !a_in.characters))
					continue;
				Prewarm::FrameUse f;
				f.sunOn = a_in.sunOn;
				f.sun = sun;
				f.sigmaThin = a_in.sigmaThinSetting && !a_in.sigmaThinFailed;
				f.pointLights = pointFrame;
				f.bodyMark = pointFrame || characters;
				f.remainder = pointFrame && !a_in.pointRemFailed;
				f.remLds = lds;
				f.water = pointFrame && a_in.pointWaterOn;
				f.ao = a_in.ao;
				f.aoFullRes = a_in.tierFullRes;
				f.aoSpecOcc = a_in.aoSpecOcc;
				f.aoTemporalV2 = a_in.aoTemporal && a_in.tierTemporalV2;
				f.aoBroad = a_in.tierBroadRate > 0;
				f.aoSmoothNormals = a_in.tierSmoothNormals && !a_in.aoSmoothFaulted;
				f.sssCasterTiles = a_in.sunOn && a_in.sssLoaded;
				f.alpha = a_in.alphaCopies;
				f.alphaRgba = rgba;
				frames.push_back(f);
			}
		return frames;
	}

	std::uint64_t MaskOf(const Prewarm::KeySet& a_k)
	{
		std::uint64_t m = 0;
		for (std::size_t i = 0; i < a_k.count; ++i)
			m |= 1ull << static_cast<unsigned>(a_k.ids[i]);
		return m;
	}

	void TestNonPointCoverage()
	{
		std::printf("(B) non-point coverage (production Prewarm::ViewOf + NonPointKeys vs the frames the inputs can trace)\n");
		static_assert(Prewarm::kIdCount <= 64);
		std::uint64_t inputs = 0, frames = 0, missing = 0, state = 0x9E3779B97F4A7C15ull;
		auto next = [&]() {
			state ^= state << 13;
			state ^= state >> 7;
			state ^= state << 17;
			return state;
		};
		constexpr int kSun[3] = { Prewarm::kSunPenumbra, Prewarm::kSunRR, Prewarm::kSunSigma };
		constexpr int kNonRR[2] = { Prewarm::kSunPenumbra, Prewarm::kSunSigma };
		constexpr int kPoint[2] = { PointV2Plan::kModeV2, PointV2Plan::kModeRR };
		for (int sample = 0; sample < 400000; ++sample) {
			const std::uint64_t r = next();
			Prewarm::Inputs in;
			in.rtWanted = true;
			bool* const bits[] = { &in.sunOn, &in.sigmaFaulted, &in.sigmaThinSetting, &in.sigmaThinFailed, &in.pointLights, &in.pointLightsOn, &in.characters,
				&in.pointRemFailed, &in.pointRemLdsFailed, &in.pointWaterOn, &in.pointChainFailed, &in.pointDecodeFailed, &in.ao, &in.aoTemporal,
				&in.aoSpecOcc, &in.tierFullRes, &in.tierTemporalV2, &in.tierSmoothNormals, &in.aoSmoothFaulted, &in.sssLoaded, &in.alphaCopies, &in.alphaRgba };
			for (std::size_t i = 0; i < std::size(bits); ++i)
				*bits[i] = (r >> i) & 1u;
			in.pointLightsOn = in.pointLightsOn && in.pointLights;  // PointLightsOn = the setting and no auto-off
			in.sunDenoiser = kSun[(r >> 32) % 3];
			in.sunNonRR = kNonRR[(r >> 40) & 1u];
			in.pointChoice = kPoint[(r >> 41) & 1u];
			in.tierBroadRate = static_cast<int>((r >> 42) % 3);
			++inputs;
			const std::uint64_t prewarmed = MaskOf(Prewarm::NonPointKeys(Prewarm::ViewOf(in)));
			for (const auto& f : FramesOf(in)) {
				++frames;
				const std::uint64_t used = MaskOf(Prewarm::UsedKeys(f));
				if ((used & ~prewarmed) != 0 && ++missing <= 5) {
					std::string names;
					for (std::size_t id = 0; id < Prewarm::kIdCount; ++id)
						if ((used & ~prewarmed) >> id & 1u)
							names += std::string(Prewarm::kRows[id].label) + "; ";
					Fail("sample " + std::to_string(sample) + ": used but not prewarmed: " + names);
				}
			}
		}
		std::printf("    %llu random inputs (fixed seed), %llu frames, %llu with a key not prewarmed\n", static_cast<unsigned long long>(inputs),
			static_cast<unsigned long long>(frames), static_cast<unsigned long long>(missing));
		// The table: unique keys, every row covered, no exclusion that is also a row.
		for (std::size_t i = 0; i < Prewarm::kRows.size(); ++i) {
			for (std::size_t j = i + 1; j < Prewarm::kRows.size(); ++j)
				if (Prewarm::kRows[i].file == Prewarm::kRows[j].file && Prewarm::kRows[i].defines == Prewarm::kRows[j].defines)
					Fail("duplicate table key " + std::string(Prewarm::kRows[i].label));
			if (!Prewarm::Covers(Prewarm::kRows[i].file, Prewarm::kRows[i].defines))
				Fail("row not covered: " + std::string(Prewarm::kRows[i].label));
		}
		for (const auto& e : Prewarm::kExcluded)
			if (Prewarm::Covers(e.file, e.defines))
				Fail("excluded key is also covered: " + std::string(e.file) + "|" + std::string(e.defines));
	}

	void TestSites(const std::string& a_path)
	{
		std::printf("(B) call sites (%s)\n", a_path.c_str());
		std::vector<std::string> lines;
		{
			std::ifstream in(a_path);
			for (std::string line; std::getline(in, line);)
				if (!line.empty())
					lines.push_back(line);
		}
#ifdef S33_MUTATE_SITE
		lines.push_back("FakeNewPassCS.hlsl|");  // (mutation: a new getter site nobody put in the table)
#endif
		if (lines.empty()) {
			Fail("no call sites read (run tools/schedule_sites.pl)");
			return;
		}
		std::size_t rows = 0, points = 0, excluded = 0;
		for (const auto& line : lines) {
			const std::size_t bar = line.find('|');
			const std::string file = line.substr(0, bar), defines = bar == std::string::npos ? std::string() : line.substr(bar + 1);
			bool isExcluded = false, isRow = false;
			for (const auto& e : Prewarm::kExcluded)
				isExcluded = isExcluded || (e.file == file && (defines == "*" || e.defines == defines));
			for (const auto& r : Prewarm::kRows)
				isRow = isRow || (r.file == file && (defines == "*" || r.defines == defines));
			if (isRow)
				++rows;
			else if (Prewarm::IsPointFile(file))
				++points;
			else if (isExcluded)
				++excluded;
			else
				Fail("call site " + line + " is neither prewarmed nor excluded");
		}
		std::printf("    %zu sites: %zu table rows, %zu point-chain, %zu excluded\n", lines.size(), rows, points, excluded);
	}

	// ---------------------------------------------------------------------------------------------
	// (C) Allocations
	// ---------------------------------------------------------------------------------------------
	void TestAllocations()
	{
		std::printf("(C) allocations\n");
		Schedule::Tracker t;
		Prewarm::View v;
		v.rtWanted = v.sunOn = v.sunPenumbra = v.pointLights = v.ao = true;
		std::uint64_t sink = 0;
		g_news = 0;
		g_countNew = true;
		for (std::uint32_t frame = 1; frame <= 1000000u; ++frame) {
			// A frame in today's order: the steps, then their consumers (rule 1 never fires), the cross-queue checks (rule 2, no wait pending).
			for (const Step s : { Step::kTrace, Step::kPoint, Step::kSunDenoise, Step::kPointDenoise, Step::kRemainder, Step::kHairBind })
				sink += t.StepDone(s, frame) ? 1u : 0u;
			sink += t.WaitMissing(Step::kTrace, Consumer::kOpaqueLighting, frame, false) ? 1u : 0u;
			t.ConsumerRan(Consumer::kOpaqueLighting, frame);
			sink += t.StepDone(Step::kAO, frame) ? 1u : 0u;
			t.ConsumerRan(Consumer::kDeferredComposite, frame);
			sink += t.StepDone(Step::kReflect, frame) ? 1u : 0u;
			sink += t.StepDone(Step::kReflectShade, frame) ? 1u : 0u;
			t.ConsumerRan(Consumer::kSsrtSpecular, frame);
			sink += t.StepDone(Step::kFog, frame) ? 1u : 0u;
			t.ConsumerRan(Consumer::kFogNextFrame, frame);
			sink += t.StepDone(Step::kFogThisFrame, frame) ? 1u : 0u;  // (R8) S7b before its reader
			sink += t.WaitMissing(Step::kFogThisFrame, Consumer::kFogThisFrame, frame, false) ? 1u : 0u;
			t.ConsumerRan(Consumer::kFogThisFrame, frame);
			// The timestamp layout, the compile classifier, the key table.
			sink += Schedule::TsLayout::New(8, frame % 8, static_cast<Schedule::TsLayout::Pair>(frame % 5));
			sink += Prewarm::Covers("RTAOFilterCS.hlsl", "RTAO_DOWN") ? 1u : 0u;  // (54o) the compile classes are Util::RuntimeCompile's
			sink += Prewarm::NonPointKeys(v).count + Prewarm::PointModes(v).count;
#ifdef S33_MUTATE_ALLOC  // (mutation: a per-frame string, as a status line built with std::format would)
			sink += std::string("Deadlines: violations ").append(std::to_string(frame)).append(" (last: S10 sun denoise)").size();
#endif
		}
		g_countNew = false;
		std::printf("    10^6 frames: %zu allocations, %llu violations (sink %llu)\n", g_news, static_cast<unsigned long long>(t.total),
			static_cast<unsigned long long>(sink));
		if (g_news != 0)
			Fail("the per-frame schedule work allocated");
		if (t.total != 0)
			Fail("today's order counted a violation");
	}

	// ---------------------------------------------------------------------------------------------
	// (D) The failure ladder at prewarm
	// ---------------------------------------------------------------------------------------------
	struct Latches
	{
		PointV2Plan::In in;  // the latch fields
		bool wideFailed = false, chainFailed = false;
		[[nodiscard]] bool operator==(const Latches& a_o) const
		{
			return in.cleanFailed == a_o.in.cleanFailed && in.matchFailed == a_o.in.matchFailed && in.wideTilesFailed == a_o.in.wideTilesFailed &&
			       in.tileClassFailed == a_o.in.tileClassFailed && in.antiLagFailed == a_o.in.antiLagFailed && in.fixPerfFailed == a_o.in.fixPerfFailed &&
			       in.ringFixFailed == a_o.in.ringFixFailed && wideFailed == a_o.wideFailed && chainFailed == a_o.chainFailed;
		}
	};
	void CopyLatches(PointV2Plan::In& io_in, const PointV2Plan::In& a_from)
	{
		io_in.cleanFailed = a_from.cleanFailed;
		io_in.matchFailed = a_from.matchFailed;
		io_in.wideTilesFailed = a_from.wideTilesFailed;
		io_in.tileClassFailed = a_from.tileClassFailed;
		io_in.antiLagFailed = a_from.antiLagFailed;
		io_in.fixPerfFailed = a_from.fixPerfFailed;
		io_in.ringFixFailed = a_from.ringFixFailed;
	}
	/// The visible frames' ladder, modelled here (FinishPointLightsV2's rungs: plan with the latches, the first failing pass's
	/// OnShaderFailed rung, its latch, plan again; kFail: the chain / decode for the session). a_failing never compiles.
	void Ladder(Latches& io_l, PointV2Plan::In a_in, const std::string& a_failing)
	{
		for (int attempt = 0; attempt < 16 && !io_l.chainFailed; ++attempt) {
			CopyLatches(a_in, io_l.in);
			a_in.wide = a_in.wide && !io_l.wideFailed;
			const PointV2Plan::Plan plan = PointV2Plan::Build(a_in);
			bool replan = false;
			for (const auto& pass : plan.passes) {
				if (PassKey(pass) != a_failing)
					continue;
				const PointV2Plan::Fallback f = PointV2Plan::OnShaderFailed(plan, pass.shader, a_in.wide);
				if (f == PointV2Plan::Fallback::kFail)
					io_l.chainFailed = true;
				else {
					if (f == PointV2Plan::Fallback::kWide)
						io_l.wideFailed = true;
					PointV2Plan::ApplyFallback(io_l.in, f);
					replan = true;
				}
				break;
			}
			if (!replan)
				return;
		}
	}
	/// The prewarm's ladder: the production loop (Prewarm::RunPointLadder, as RayTracing::PrewarmPointPlans calls it), with a_failing never
	/// compiling and the latch of each rung applied as PointV2ApplyFailure applies it (PointV2Plan::ApplyFallback; kWide: 4 lights per pixel).
	void PrewarmLadder(Latches& io_l, const PointV2Plan::In& a_base, int a_mode, std::uint32_t a_bits, const std::string& a_failing)
	{
		if (io_l.chainFailed)
			return;
		PointV2Plan::Plan plan;
		const Prewarm::LadderEnd end = Prewarm::RunPointLadder(
			[&](bool& o_wide) -> const PointV2Plan::Plan* {
				PointV2Plan::In in = Prewarm::PointInput(a_base, a_mode, a_bits, io_l.wideFailed);
				CopyLatches(in, io_l.in);
				o_wide = in.wide;
				plan = PointV2Plan::Build(in);
				return &plan;
			},
			[&](std::size_t a_i) { return PassKey(plan.passes[a_i]) != a_failing; },
			[&](PointV2Plan::Fallback a_f, const PointV2Plan::Pass&, bool& io_wide) {
				if (a_f == PointV2Plan::Fallback::kFail)
					return false;
				if (a_f == PointV2Plan::Fallback::kWide) {
					io_l.wideFailed = true;
					io_wide = false;
				}
				PointV2Plan::ApplyFallback(io_l.in, a_f);
				return true;
			});
		if (end != Prewarm::LadderEnd::kReady)
			io_l.chainFailed = true;
	}

	void TestLadder()
	{
		std::printf("(D) failure ladder at prewarm\n");
		const PointV2Plan::In user = BaseFor(63u, 0u);  // the user's kept switches all on (s32-definitions S32.1), no latch
		std::uint64_t cases = 0, differ = 0;
		for (const int mode : { PointV2Plan::kModeV2, PointV2Plan::kModeRR }) {
			Prewarm::View v;
			v.rtWanted = v.pointLights = true;
			v.pointChoice = mode;
			std::set<std::string> keys = PrewarmPointKeys(v, user, false);
			for (const auto& failing : keys) {
				++cases;
				// The prewarm: every runtime input in turn, the latches carried (one session).
				Latches pre;
				pre.in = user;
				for (std::uint32_t bits = 0; bits < Prewarm::kPointRuntimeCombos; ++bits)
					PrewarmLadder(pre, user, mode, bits, failing);
				// Visible frames: the same inputs (a session meets them in some order; the latches only ever add).
				Latches vis;
				vis.in = user;
				for (std::uint32_t bits = Prewarm::kPointRuntimeCombos; bits-- > 0;)
					Ladder(vis, Prewarm::PointInput(user, mode, bits, vis.wideFailed), failing);
				bool settled = true;
				if (!pre.chainFailed)
					for (std::uint32_t bits = 0; bits < Prewarm::kPointRuntimeCombos && settled; ++bits) {
						PointV2Plan::In in = Prewarm::PointInput(user, mode, bits, pre.wideFailed);
						CopyLatches(in, pre.in);
						for (const auto& pass : PointV2Plan::Build(in).passes)
							settled = settled && PassKey(pass) != failing;
					}
				if (!(pre == vis) || !settled) {
					if (++differ <= 5)
						Fail("mode " + std::to_string(mode) + ", " + failing + " failing: the prewarm's latches differ from the visible frames' or the plan still uses it");
				}
			}
		}
		std::printf("    %llu single-shader failures, %llu where the prewarm's ladder differs\n", static_cast<unsigned long long>(cases),
			static_cast<unsigned long long>(differ));
	}

	// ---------------------------------------------------------------------------------------------
	// The user's prewarm (golden: refout\s33\prewarm-user.txt; s32-definitions S32.1 snapshot, SHA-256 checked by the runner)
	// ---------------------------------------------------------------------------------------------
	std::string UserPrewarm()
	{
		// SettingsUser.json (S32.1): Enabled, SunShadows, PointLights, AO on; Denoiser 2 / SunDenoiserNonRR 2; PointDenoiser 2 / NonRR 2;
		// AOQuality 1 (kAOTiers[1]: broad rate 1, Temporal v2, Smooth Normals, half-res filter); AOSpecOcc on;
		// RTAO's history and SigmaThinBackFacing fixed on; Penumbra v2's kept switches all on; Screen Space Shadows loaded (Disable at Boot empty);
		// Cutouts on, Foliage 1, Characters on (alpha copies wanted; their format is the device's: R8 shown); no failure latch (the 12-15 log).
		Prewarm::Inputs in;
		in.rtWanted = in.sunOn = in.pointLights = in.pointLightsOn = in.characters = in.ao = in.aoTemporal = in.aoSpecOcc = true;
		in.sigmaThinSetting = true;
		in.pointWaterOn = true;
		in.tierTemporalV2 = in.tierSmoothNormals = true;
		in.tierBroadRate = 1;
		in.sssLoaded = true;
		in.alphaCopies = true;
		const Prewarm::View v = Prewarm::ViewOf(in);
		std::string s = "== S3.3 prewarm, user settings (s32-definitions S32.1) ==\n-- non-point keys --\n";
		const Prewarm::KeySet keys = Prewarm::NonPointKeys(v);
		for (std::size_t i = 0; i < keys.count; ++i)
			s += std::string(Prewarm::Get(keys.ids[i]).label) + "  [" + std::string(Prewarm::Get(keys.ids[i]).file) + "|" + std::string(Prewarm::Get(keys.ids[i]).defines) + "]\n";
		const std::set<std::string> points = PrewarmPointKeys(v, BaseFor(63u, 0u), false);
		s += "-- point routes: " + std::to_string(Prewarm::PointModes(v).count) + " (Penumbra v2) --\n";
		for (const auto& k : points)
			s += k + "\n";
		s += "m = " + std::to_string(keys.count + points.size()) + " (" + std::to_string(keys.count) + " + " + std::to_string(points.size()) + ")\n";
		return s;
	}
}

int main(int argc, char** argv)
{
	std::string sites, userOut;
	for (int i = 1; i + 1 < argc; ++i) {
		if (std::strcmp(argv[i], "--sites") == 0)
			sites = argv[i + 1];
		if (std::strcmp(argv[i], "--user") == 0)
			userOut = argv[i + 1];
	}
	TestDeadlines();
	TestPointCoverage();
	TestNonPointCoverage();
	if (sites.empty())
		Fail("--sites missing");
	else
		TestSites(sites);
	TestAllocations();
	TestLadder();
	const std::string user = UserPrewarm();
	if (!userOut.empty())
		std::ofstream(userOut, std::ios::binary) << user;
	else
		std::printf("%s", user.c_str());
	std::printf(g_failures ? "\nFAIL (%d)\n" : "\nPASS\n", g_failures);
	return g_failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
