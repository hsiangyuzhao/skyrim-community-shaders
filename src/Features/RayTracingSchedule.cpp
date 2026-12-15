// (S3.3) RT refactor S3.3, the schedule service (spec-s33, s33-definitions): the runtime deadline check of the step table
// (Features/RayTracing/ScheduleSteps.h). Nothing here reorders work: today's order already meets every deadline (the table's
// static_asserts); this counts and reports a step that finished after its consumer, or whose cross-queue wait is missing.
#include "RayTracing.h"

#include "Features/RayTracing/DenoiseRoute.h"
#include "Features/ScreenSpaceShadows.h"
#include "Menu.h"
#include "State.h"
#include "Utils/GpuTimers.h"
#include "Utils/UI.h"

#include <algorithm>
#include <cassert>
#include <chrono>
#include <format>

void RayTracing::ScheduleViolation(Schedule::Step a_step, std::string_view a_rule)
{
	const Schedule::StepRow& row = Schedule::Get(a_step);
	auto& logged = scheduleLogged[static_cast<std::size_t>(a_step)];
	if (!logged) {
		logged = true;  // once per step per session; the counter keeps counting (Schedule Status, F7 sched_deadline_violations)
		logger::error("[RayTracing] Schedule: {} {} (frame {}; counted, nothing reordered; s33-definitions S33.2)", row.name, a_rule,
			globals::state ? globals::state->frameCount : 0u);
	}
	[[maybe_unused]] constexpr bool kDeadlineMet = false;
	assert(kDeadlineMet && "Schedule: a ray-tracing step missed its deadline (see the log)");
}

void RayTracing::ScheduleDone(Schedule::Step a_step)
{
	const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
	if (scheduleTracker.StepDone(a_step, frame))
		ScheduleViolation(a_step, "finished after the consumer it must precede had already run this frame");
}

void RayTracing::ScheduleConsumer(Schedule::Consumer a_consumer)
{
	using Schedule::Consumer;
	using Schedule::Step;
	const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
	// Rule 2: a step that finished this frame on the D3D12 queue, whose D3D11 wait is still pending at its consumer.
	auto waitMissing = [&](Step a_step, bool a_pending) {
		if (scheduleTracker.WaitMissing(a_step, a_consumer, frame, a_pending))
			ScheduleViolation(a_step, "was read with its cross-queue wait still pending");
	};
	switch (a_consumer) {
	case Consumer::kOpaqueLighting:
		waitMissing(Step::kTrace, pending.splitSun ? backend.SunWaitPending() : backend.TraceWaitPending());
		waitMissing(Step::kPoint, backend.TraceWaitPending());
		break;
	case Consumer::kDeferredComposite:
		waitMissing(Step::kAO, backend.AOWaitPending());
		break;
	case Consumer::kSsrtSpecular:
		waitMissing(Step::kReflect, backend.ReflectWaitPending());
		break;
	default:
		break;
	}
	scheduleTracker.ConsumerRan(a_consumer, frame);
}

namespace
{
	// (S3.3 C4) The schedule's buckets (ScheduleSteps.h keeps its own enum so the table stays pure) onto the GPU pass timers.
	Util::GpuBucket ToGpuBucket(Schedule::Bucket a_bucket)
	{
		using B = Schedule::Bucket;
		using G = Util::GpuBucket;
		switch (a_bucket) {
		case B::kSunTile:
			return G::RayTracingDenoise;
		case B::kSunFilter:
			return G::RayTracingDenoiseFilter;
		case B::kSunSigma:
			return G::RayTracingSigma;
		case B::kSunCombine:
			return G::RayTracingCombine;
		case B::kSunSync:
			return G::RayTracingSync;
		case B::kPointSync:
			return G::RayTracingSyncPoint;
		case B::kPointMain:
			return G::RayTracingPointDenoise;
		case B::kPointStab:
			return G::RayTracingPointStab;
		case B::kPointFix:
			return G::RayTracingPointFix;
		case B::kRemainder:
			return G::RayTracingPointRemainder;
		case B::kAOFilter:
			return G::RayTracingAO;
		case B::kAOSync:
			return G::RayTracingAOSync;
		case B::kAONormalPrep:
			return G::RayTracingAONormalPrep;
		case B::kReflectSync:
			return G::RayTracingReflectSync;
		case B::kReflectShade:
			return G::RayTracingReflectShade;
		case B::kReflectSmooth:
			return G::RayTracingReflectSmooth;
		case B::kWaterPrep:
			return G::RayTracingWaterPrep;
		case B::kSsrt:
			return G::SSRTReblur;
		case B::kSsgi:
			return G::SSGI;
		case B::kFroxel:
			return G::VolumetricFogNear;
		default:
			return G::Count;
		}
	}
}

void RayTracing::FillScheduleDetail(Util::FrameTrace::RayTracingDetail& a_detail) const
{
	// (S3.3 C4) Per registry entry: the sum of its denoiser buckets that ran (-1 when none did). The timers sample only while F7 records or
	// the GPU table is on screen, as every other bucket column.
	const auto* timers = Util::GpuPassTimers::GetSingleton();
	static_assert(Schedule::kEntryCosts.size() == std::tuple_size_v<decltype(a_detail.dnGpuMs)>);
	for (std::size_t e = 0; e < Schedule::kEntryCosts.size(); ++e) {
		float sum = -1.0f;
		for (const Schedule::Bucket bucket : Schedule::kEntryCosts[e].buckets) {
			if (bucket == Schedule::Bucket::kNone)
				continue;
			const Util::GpuBucket gpu = ToGpuBucket(bucket);
			if (gpu == Util::GpuBucket::Count)
				continue;
			if (const float ms = timers->LastSampleMsIfRan(gpu); ms >= 0.0f)
				sum = std::max(sum, 0.0f) + ms;
		}
		a_detail.dnGpuMs[e] = sum;
	}
	// (S3.3 C7) The schedule counters.
	a_detail.schedViolations = scheduleTracker.total;  // session total (the row is written before this frame's consumers run)
	a_detail.prewarmN = prewarmN;
	a_detail.prewarmM = prewarmM;
	a_detail.prewarmMissVisible = compileCounts[static_cast<std::size_t>(Prewarm::CompileClass::kVisible)];
	a_detail.prewarmMissMenu = compileCounts[static_cast<std::size_t>(Prewarm::CompileClass::kMenu)];
	a_detail.prewarmAsyncLate = asyncLate;
}

// ---------------------------------------------------------------------------------------------
// (S3.3 C5) Prewarm (Prewarm.h, s33-definitions S33.4)
// ---------------------------------------------------------------------------------------------

Prewarm::View RayTracing::PrewarmViewNow() const
{
	Prewarm::View v;
	v.rtWanted = loaded && RtWanted();
	v.sunOn = SunOn();
	const int sun = ValidDenoiser(settings.Denoiser), sunNonRR = ValidDenoiser(settings.SunDenoiserNonRR);
	constexpr int kPenumbra = static_cast<int>(DenoiserMode::Penumbra), kSigma = static_cast<int>(DenoiserMode::Sigma),
				  kRR = static_cast<int>(DenoiserMode::DLSSRR);
	v.sunPenumbra = sun == kPenumbra || (sun == kRR && sunNonRR == kPenumbra);
	v.sunSigma = sigmaFault.empty() && (sun == kSigma || (sun == kRR && sunNonRR == kSigma));
	v.sigmaThin = settings.SigmaThinBackFacing && !sigmaThinFailed;
	v.pointLights = settings.PointLights;
	v.bodyMark = PointLightsOn() && (settings.PointBodyBeam || settings.PointBodyLamp);
	v.pointRemFailed = pointRemFailed;
	v.pointRemLdsFailed = pointV2RemSharedFailed;
	v.ao = settings.AO;
	const AOTierParams tier = ResolveAOTier();
	v.aoFullRes = tier.fullResFilter;
	v.aoSpecOcc = settings.AOSpecOcc;
	v.aoTemporalV2 = settings.AOTemporal && tier.temporalV2;
	v.aoBroad = tier.broadRate > 0;
	v.aoSmoothNormals = tier.smoothNormals && aoSmoothFault.empty();
	v.waterPoint = PointLightsOn() && pointWaterOn;
	v.sssCasterTiles = SunOn() && globals::features::screenSpaceShadows.loaded;
	v.pointChoice = DenoiseRoute::ClampPoint(settings.PointDenoiser);
	v.pointNonRR = DenoiseRoute::ClampPoint(settings.PointDenoiserNonRR);
	v.pointChainFailed = pointV2ChainFailed;
	v.pointDecodeFailed = pointV2DecodeFailed;
	return v;
}

winrt::com_ptr<ID3D11ComputeShader>& RayTracing::PrewarmSlot(Prewarm::Id a_id)
{
	using Prewarm::Id;
	switch (a_id) {
	case Id::kPrepare:
		return prepareCS;
	case Id::kPrepareBody:
		return prepareBodyCS;
	case Id::kCombine:
		return combineCS;
	case Id::kForwardMerge:
		return forwardMergeCS;
	case Id::kDenoiseTile:
		return denoiseTileCS;
	case Id::kDenoiseHalfH:
		return denoiseHalfHCS;
	case Id::kDenoiseH:
		return denoiseHCS;
	case Id::kDenoiseHalfV:
		return denoiseHalfVCS;
	case Id::kDenoiseV:
		return denoiseVCS;
	case Id::kSigmaPrep:
		return sigmaPrepCS;
	case Id::kSigmaPrepThin:
		return sigmaThinPrepCS;
	case Id::kPointRem:
		return pointRemCS;
	case Id::kPointRemTemporal:
		return pointRemTemporalCS;
	case Id::kPointRemTemporalLds:
		return pointRemTemporalLdsCS;
	case Id::kPointMask:
		return pointMaskCS;
	case Id::kAOTemporal:
		return aoTemporalCS;
	case Id::kAOComposite:
		return aoCompositeCS;
	case Id::kAOFFullH:
		return aoFFullHCS;
	case Id::kAOFFullV:
		return aoFFullVCS;
	case Id::kAOFDown:
		return aoFDownCS;
	case Id::kAOFBlurH:
		return aoFBlurHCS;
	case Id::kAOFBlurV:
		return aoFBlurVCS;
	case Id::kAOFUp:
		return aoFUpCS;
	case Id::kAOFDetail:
		return aoFDetailCS;
	case Id::kAODetailTemporal:
		return aoDetailTemporalCS;
	case Id::kSpecOccH:
		return specOccHCS;
	case Id::kSpecOccV:
		return specOccVCS;
	case Id::kAOTemporalV2:
		return aoTemporalV2CS;
	case Id::kAOTileMark:
		return aoTileMarkCS;
	case Id::kAOTileDistH:
		return aoTileDistHCS;
	case Id::kAOTileDistV:
		return aoTileDistVCS;
	case Id::kAOTemporalV2Wide:
		return aoTemporalV2WideCS;
	case Id::kAOResolve:
		return aoResolveCS;
	case Id::kAONormalPrep:
		return aoNormalCS;
	case Id::kWaterPrep:
		return waterPrepCS;
	case Id::kSSSCasterTiles:
	default:
		return sssCasterTilesCS;
	}
}

bool RayTracing::PrewarmCompile(Prewarm::Id a_id)
{
	// The same getter, file, defines and label as the pass that uses it (the same compiled shader and disk-cache entry).
	const Prewarm::Row& row = Prewarm::Get(a_id);
	auto& slot = PrewarmSlot(a_id);
	if (slot)
		return true;
	std::wstring path = L"Data\\Shaders\\RayTracing\\";
	for (const char c : row.file)
		path.push_back(static_cast<wchar_t>(c));
	const std::string label(row.label), defines(row.defines);
	return (defines.empty() ? GetShader(slot, path.c_str(), label.c_str()) : GetShaderDefined(slot, path.c_str(), label.c_str(), defines.c_str())) != nullptr;
}

void RayTracing::PrewarmPointPlans(const Prewarm::View& a_view, std::uint32_t& io_m, std::uint32_t& io_n)
{
	// (G-f, G-g) Every route the settings reach x every runtime input (Prewarm::PointInput): planned, its shaders compiled, the S3.2 failure
	// ladder run on a failure exactly as FinishPointLightsV2 runs it (PointV2ApplyFailure), the settled plan and its shaders left in
	// pointV2Plans: the visible frame only looks them up.
	std::vector<std::string> keys;  // distinct pass shaders (file|defines): m and n
	std::vector<bool> keysReady;
	const Prewarm::Modes modes = Prewarm::PointModes(a_view);
	for (std::size_t r = 0; r < modes.count; ++r) {
		const int mode = modes.mode[r];
		for (std::uint32_t bits = 0; bits < Prewarm::kPointRuntimeCombos; ++bits) {
			for (int attempt = 0; attempt < 16; ++attempt) {
				if ((mode == kPointV2 && pointV2ChainFailed) || (mode != kPointV2 && pointV2DecodeFailed))
					break;
				const PointV2Plan::In in = Prewarm::PointInput(PointV2PlanInput(mode, false, false, false), mode, bits, pointWideDenoiseFailed);
				const std::uint64_t key = PointV2Plan::Key(in);
				auto it = pointV2Plans.find(key);
				if (it == pointV2Plans.end()) {
					if (pointV2Plans.size() >= kPointV2PlanCap)
						pointV2Plans.clear();
					it = pointV2Plans.emplace(key, PointV2PlanEntry{ PointV2Plan::Build(in) }).first;
				}
				PointV2PlanEntry& entry = it->second;
				const PointV2Plan::Plan& plan = entry.plan;
				bool replan = false, failed = plan.passes.size() > entry.shaders.size();
				for (std::size_t i = 0; i < plan.passes.size() && !failed && !replan; ++i) {
					const auto& pass = plan.passes[i];
					ID3D11ComputeShader* shader = entry.shadersReady ? entry.shaders[i] : PointV2PassShader(pass);
					const std::string passKey = pass.file + "|" + pass.defines;
					const auto found = std::find(keys.begin(), keys.end(), passKey);
					if (found == keys.end()) {
						keys.push_back(passKey);
						keysReady.push_back(shader != nullptr);
					} else if (shader)
						keysReady[static_cast<std::size_t>(found - keys.begin())] = true;
					if (shader) {
						entry.shaders[i] = shader;
						continue;
					}
					bool wide = in.wide;
#ifndef S33_MUTATE_LADDER  // (schedule_test mirrors this: the prewarm without the ladder)
					if (!PointV2ApplyFailure(PointV2Plan::OnShaderFailed(plan, pass.shader, wide), pass, wide))
						failed = true;
					else
						replan = true;
#else
					failed = true;
#endif
				}
				if (failed) {
					// The chain / decode itself: the ladder's next rung for the session (as FinishPointLightsV2: FinishPointLights then takes it).
					(mode == kPointV2 ? pointV2ChainFailed : pointV2DecodeFailed) = true;
					logger::error("[RayTracing] Point Light Shadows denoiser {}: a shader did not compile at the prewarm (the next rung of the ladder from now on)",
						mode == kPointRR ? "DLSS RR" : "Penumbra v2");
					break;
				}
				if (!replan) {
					entry.shadersReady = true;
					break;
				}
			}
		}
	}
	io_m += static_cast<std::uint32_t>(keys.size());
	for (const bool ready : keysReady)
		io_n += ready ? 1u : 0u;
}

void RayTracing::RunPrewarm(PrewarmWhen a_when)
{
	// (S3.3 C5) Main menu (PrecompileShaders, once) and, from C6, the first loading-screen frame of every loading screen. Runs to the end:
	// no time slice, nothing spread over visible frames (spec-s33 2.5). Keys already compiled return at once.
	if (!loaded || !RtWanted())
		return;
	const auto start = std::chrono::steady_clock::now();
	prewarmActive = true;
	const std::uint64_t compiledBefore = compileCounts[static_cast<std::size_t>(Prewarm::CompileClass::kPrewarm)];
	std::uint32_t m = 0, n = 0;
	// Non-point keys. A failing key takes its session latch as the pass would (the same log line), and the keys are worked out again with
	// the latch (SIGMA thin -> plain, REM_LDS -> plain temporal): at most a few rounds.
	Prewarm::KeySet done;
	for (int round = 0; round < 4; ++round) {
		const Prewarm::KeySet keys = Prewarm::NonPointKeys(PrewarmViewNow());
		bool changed = false;
		for (std::size_t i = 0; i < keys.count; ++i) {
			const Prewarm::Id id = keys.ids[i];
			if (done.Has(id))
				continue;
			done.Add(id);
			if (PrewarmCompile(id))
				continue;
			switch (id) {
			case Prewarm::Id::kSigmaPrepThin:
				sigmaThinFailed = true;
				logger::warn("[RayTracing] SigmaPrepCS (SIGMA_THIN_TRACE) did not compile: SIGMA: Shadow From Trace Only is off this session");
				changed = true;
				break;
			case Prewarm::Id::kPointRemTemporalLds:
				pointV2RemSharedFailed = true;
				logger::warn("[RayTracing] PointRemainderCS (REM_LDS) did not compile: Shared-Memory Remainder is off this session");
				changed = true;
				break;
			case Prewarm::Id::kPointRem:
			case Prewarm::Id::kPointRemTemporal:
				if (!pointRemFailed) {
					pointRemFailed = true;
					logger::warn("[RayTracing] PointRemainderCS did not compile: Remainder Ray is off this session");
				}
				break;
			case Prewarm::Id::kWaterPrep:
				logger::warn("[RayTracing] Point Light Shadows on Water: WaterPrepCS did not compile; switched off");
				pointWaterOn = false;
				break;
			case Prewarm::Id::kAONormalPrep:
				aoSmoothFault = "AONormalPrepCS did not compile";
				logger::warn("[RayTracing] RTAO: Smooth Normals: {}; switched off for this session", aoSmoothFault);
				if (backend.HasAONormalTexture())
					backend.ReleaseAONormalTexture();
				break;
			default:
				break;  // the getter logged it; the pass that uses it falls back as before
			}
		}
		if (!changed)
			break;
	}
	{
		const Prewarm::KeySet keys = Prewarm::NonPointKeys(PrewarmViewNow());
		m += static_cast<std::uint32_t>(keys.count);
		for (std::size_t i = 0; i < keys.count; ++i)
			n += PrewarmSlot(keys.ids[i]) ? 1u : 0u;
	}
	PrewarmPointPlans(PrewarmViewNow(), m, n);
	prewarmActive = false;
	prewarmM = m;
	prewarmN = n;
	prewarmCompiled = static_cast<std::uint32_t>(compileCounts[static_cast<std::size_t>(Prewarm::CompileClass::kPrewarm)] - compiledBefore);
	prewarmLastMs = static_cast<float>(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
	prewarmLastTopUp = a_when == PrewarmWhen::kTopUp;
	++prewarmRuns;
	logger::info("[Precompile] S3.3 {}: {} of {} ready, compiled {}, {:.1f} ms", a_when == PrewarmWhen::kTopUp ? "top-up" : "main menu", n, m, prewarmCompiled,
		prewarmLastMs);
}

void RayTracing::NoteShaderCompile(const wchar_t* a_path, const char* a_defines, const char* a_name)
{
	// (S3.3 C5 / C7) Every RT getter about to compile (its slot is empty): counted by class (Prewarm::Classify).
	std::string file;
	if (a_path)
		for (const wchar_t c : Prewarm::FileOfW(a_path))
			file.push_back(static_cast<char>(c));
	const bool covered = Prewarm::Covers(file, a_defines ? std::string_view(a_defines) : std::string_view());
	const Prewarm::CompileClass c = Prewarm::Classify(prewarmActive, CompileIsLoadingTime(), covered, CompileWithMenuOpen());
	++compileCounts[static_cast<std::size_t>(c)];
	if (c == Prewarm::CompileClass::kVisible || c == Prewarm::CompileClass::kMenu) {
		const std::string key = file + "|" + (a_defines ? a_defines : "");
		if (std::find(missLogged.begin(), missLogged.end(), key) == missLogged.end()) {
			missLogged.push_back(key);
			logger::warn("[RayTracing] Schedule: {} compiled on a {} frame (not prewarmed; s33-definitions S33.4)", a_name ? a_name : file.c_str(),
				c == Prewarm::CompileClass::kVisible ? "visible" : "F11 menu");
		}
	}
}

bool RayTracing::CompileIsLoadingTime() const
{
	// Behind a loading screen, on the loading pump's frames or at the main menu: load work, not a miss.
	if (loadingOpen.load() || phase == Phase::Loading)
		return true;
	auto* ui = globals::game::ui;  // (RE::UI::IsMenuOpen is not const)
	return ui && ui->IsMenuOpen(RE::MainMenu::MENU_NAME);
}

bool RayTracing::CompileWithMenuOpen() const
{
	return globals::menu && globals::menu->IsEnabled;
}

// ---------------------------------------------------------------------------------------------
// (S3.3 C6) The loading-screen top-up (G-h), SIGMA (G-a, Q3), async late (G-e)
// ---------------------------------------------------------------------------------------------

void RayTracing::TopUpPrewarm()
{
	const auto start = std::chrono::steady_clock::now();
	RunPrewarm(PrewarmWhen::kTopUp);
	// (Q3) The SIGMA instance only when the settings reach it now (the sun on, SIGMA the denoiser in effect); its size is the shadow mask's,
	// known from the first world frame on. Not reached: nothing made, no VRAM.
	if (!SunOn() || EffectiveDenoiser() != DenoiserMode::Sigma)
		prewarmSigmaState = "not reached by the settings (no instance, no VRAM)";
	else if (!maskTemp)
		prewarmSigmaState = "reached, made on the first world frame (no render size before it)";
	else if (EnsureSigma())
		prewarmSigmaState = std::format("ready ({:.1f} MB)", static_cast<double>(sigmaBytes) / (1024.0 * 1024.0));
	else
		prewarmSigmaState = "failed: " + (sigmaFault.empty() ? std::string("see the log") : sigmaFault);
	const float ms = static_cast<float>(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
	prewarmTopUpLastMs = ms;
	prewarmTopUpMsPending = ms;
	++prewarmTopUps;
	logger::info("[RayTracing] Schedule: loading screen top-up {:.1f} ms (shaders {:.1f} ms; SIGMA {})", ms, std::max(prewarmLastMs, 0.0f), prewarmSigmaState);
}

void RayTracing::CountAsyncLate()
{
	// The first world frame after a loading screen: a reflection shader requested in the background (PrewarmReflectionShaders, 48e) and
	// still compiling is "async late" (the effect waits for it; nothing stalls). Counted once per loading screen.
	if (loadingOpen.load()) {
		asyncLatePending = true;
		return;
	}
	if (!asyncLatePending || !globals::state || lastPrepassFrame != globals::state->frameCount)
		return;
	asyncLatePending = false;
	std::uint32_t late = 0;
	for (Util::AsyncComputeShader* async : { &aoNormalReflectAsync, &waterPrepReflectAsync, &reflectShadeAsync, &reflectReprojectAsync })
		late += async->GetStatus() == Util::AsyncComputeShader::Status::Compiling ? 1u : 0u;
	if (late > 0) {
		asyncLate += late;
		logger::info("[RayTracing] Schedule: {} reflection shader(s) still compiling in the background at the first world frame (async late)", late);
	}
}

// ---------------------------------------------------------------------------------------------
// (S3.3 C7) F11 > Ray Tracing > (main page) > Diagnostics > Schedule Status
// ---------------------------------------------------------------------------------------------

void RayTracing::DrawScheduleStatus()
{
	ImGui::SeparatorText("Schedule Status");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Read-only. The ray-tracing frame's schedule (54-S3.3): every step must finish before the pass that reads it (checked each");
		ImGui::Text("  frame; nothing is reordered), the shaders the current settings can use are compiled behind the main menu and every loading");
		ImGui::Text("  screen (never on a visible frame), and the GPU time of each part on Ray Tracing's own queue. Also in the F7 trace");
		ImGui::Text("  (sched_*, prewarm_*, rt_blas / skin / tlas / hair / fog_gpu_ms, dn_*_gpu_ms) and in F12 (schedule).");
	}
	const auto warn = ImVec4(1.0f, 0.5f, 0.3f, 1.0f);
	auto line = [&](bool a_warn, const std::string& a_text) {
		if (a_warn)
			ImGui::PushStyleColor(ImGuiCol_Text, warn);
		ImGui::TextWrapped("%s", a_text.c_str());
		if (a_warn)
			ImGui::PopStyleColor();
	};
	const bool running = loaded && RtWanted() && status == Status::Active;
	const std::string notRunning = running ? std::string() : " (Ray Tracing is not running: nothing is checked now)";
	// Deadlines.
	{
		const auto& t = scheduleTracker;
		line(t.total > 0, std::format("Deadlines: {} of {} steps checked each frame, violations {}{}{}", Schedule::Tracker::RuntimeChecked(), Schedule::kStepCount, t.total,
							  t.total > 0 ? std::format(" (last: {})", Schedule::Get(t.last).name) : std::string(), notRunning));
	}
	// Prewarm.
	{
		const auto count = [&](Prewarm::CompileClass a_c) { return compileCounts[static_cast<std::size_t>(a_c)]; };
		const std::uint64_t visible = count(Prewarm::CompileClass::kVisible), menu = count(Prewarm::CompileClass::kMenu);
		if (prewarmRuns == 0)
			line(false, "Prewarm: not run yet (runs at the main menu and on the first frame of every loading screen)");
		else
			line(visible > 0 || prewarmN < prewarmM,
				std::format("Prewarm: {} of {} ready (last run: {}, {} compiled, {:.1f} ms); visible-frame compiles {}, F11-menu compiles {}, diagnostic {}, async late {}",
					prewarmN, prewarmM, prewarmLastTopUp ? "loading-screen top-up" : "main menu", prewarmCompiled, prewarmLastMs, visible, menu,
					count(Prewarm::CompileClass::kDiagnostic), asyncLate));
		line(false, prewarmTopUps == 0 ? std::string("Loading-screen top-up: not run yet (the first frame of every loading screen)") :
		                                 std::format("Loading-screen top-up: last {:.1f} ms ({} so far; it may lengthen a loading screen after a settings change)",
											 prewarmTopUpLastMs, prewarmTopUps));
	}
	// SIGMA (Q3): made at the top-up only when the settings reach it.
	{
		std::string sigmaLine;
		if (sigma && sigma->IsValid() && sigmaOut.texture)
			sigmaLine = std::format("ready, {:.1f} MB", static_cast<double>(sigmaBytes) / (1024.0 * 1024.0));
		else if (!SunOn() || EffectiveDenoiser() != DenoiserMode::Sigma)
			sigmaLine = "not reached by the settings: no instance, no VRAM";
		else
			sigmaLine = prewarmSigmaState;
		line(!sigmaFault.empty(), "SIGMA instance: " + sigmaLine);
	}
	line(false, "Not prewarmed: diagnostics on demand (debug views and overlays, capture packs, the count / near-skip / debug-tool pipelines); "
	            "SSGI, SSRT REBLUR / SVGF and the volumetric fog compile their own shaders");
	// GPU scopes (D3D12 timestamps, always on; a few frames old).
	{
		const auto& s = backend.GetStats();
		auto ms = [](float a_ms) { return a_ms < 0.0f ? std::string("-") : std::format("{:.2f}", a_ms); };
		line(false, std::format("GPU scopes (ms): static BLAS builds {}, skinning + wind {}, TLAS {}, hair {}, fog {}. Approximate boundaries: BLAS end / "
		                        "skinning start, and skinning end without Early Prep. Denoisers per registry entry: F7 dn_*_gpu_ms",
						ms(s.lastBlasGpuMs), ms(s.lastSkinGpuMs), ms(s.lastTlasGpuMs), ms(s.lastHairGpuMs), ms(s.lastFogGpuMs)));
	}
}
