// (S3.3) RT refactor S3.3, the schedule service (spec-s33, s33-definitions): the runtime deadline check of the step table
// (Features/RayTracing/ScheduleSteps.h). Nothing here reorders work: today's order already meets every deadline (the table's
// static_asserts); this counts and reports a step that finished after its consumer, or whose cross-queue wait is missing.
#include <set>
#include "RayTracing.h"

#include "Features/RayTracing/DenoiseRoute.h"
#include "Features/ScreenSpaceShadows.h"
#include "Menu.h"
#include "State.h"
#include "Utils/RuntimeCompile.h"  // (54o)
#include "Utils/D3D.h"  // (54r F4) PrecompileShaderVariant / ShaderObjectFailed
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
	case Consumer::kFogThisFrame:  // (R8) this frame's fog list, read by EHF's froxel pass after FinishPrepass
		waitMissing(Step::kFogThisFrame, backend.FogFenceWaited11() < backend.FogFenceSubmitted());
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
	a_detail.prewarmMissVisible = Util::RuntimeCompile::SessionCount(Util::RuntimeCompile::When::kVisible);  // (54o) the one compile counter
	a_detail.prewarmAsyncLate = asyncLate;
}

// ---------------------------------------------------------------------------------------------
// (S3.3 C5) Prewarm (Prewarm.h, s33-definitions S33.4)
// ---------------------------------------------------------------------------------------------

Prewarm::Inputs RayTracing::PrewarmInputsNow() const
{
	// (S3.3 review SF5) The values Prewarm::ViewOf maps (the one settings -> prewarm mapping, also checked by tools/schedule_test.cpp).
	Prewarm::Inputs in;
	in.rtWanted = loaded && RtWanted();
	in.sunOn = SunOn();
	in.sunDenoiser = ValidDenoiser(settings.Denoiser);
	in.sunNonRR = ValidDenoiser(settings.SunDenoiserNonRR);
	in.sigmaFaulted = !sigmaFault.empty();
	in.sigmaThinSetting = settings.SigmaThinBackFacing;
	in.sigmaThinFailed = sigmaThinFailed;
	in.pointLights = settings.PointLights;
	in.pointLightsOn = PointLightsOn();
	in.bodyBeam = settings.PointBodyBeam;
	in.bodyLamp = settings.PointBodyLamp;
	in.pointRemFailed = pointRemFailed;
	in.pointRemLdsFailed = pointV2RemSharedFailed;
	in.pointWaterOn = pointWaterOn;
	in.pointChoice = DenoiseRoute::ClampPoint(settings.PointDenoiser);
	in.pointNonRR = DenoiseRoute::ClampPoint(settings.PointDenoiserNonRR);
	in.pointChainFailed = pointV2ChainFailed;
	in.pointDecodeFailed = pointV2DecodeFailed;
	in.ao = settings.AO;
	in.aoTemporal = settings.AOTemporal;
	in.aoSpecOcc = settings.AOSpecOcc;
	const AOTierParams tier = ResolveAOTier();
	in.tierFullRes = tier.fullResFilter;
	in.tierTemporalV2 = tier.temporalV2;
	in.tierSmoothNormals = tier.smoothNormals;
	in.tierBroadRate = tier.broadRate;
	in.aoSmoothFaulted = !aoSmoothFault.empty();
	in.sssLoaded = globals::features::screenSpaceShadows.loaded;
	// (S3.3 review SF4) The alpha copies, wanted for cut-outs or characters. (54g, analysis-54f 4a) From the settings, not from the device:
	// before 54g this needed backend.AlphaAvailable() and the scene's current config, so the main-menu prewarm (no backend yet) left both
	// AlphaMaskCS variants out and the first load compiled one on a visible frame. Reachable = the scene config the settings give with the
	// alpha pipeline assumed present (SceneConfigFrom), or characters; both formats are keyed (Prewarm.h), so the device's format is not needed.
	// A device that then refuses the alpha pipeline costs two small compiles that are never used.
	in.alphaCopies = AlphaCopiesReachable();
	in.alphaRgba = backend.AlphaCopiesRgba();
	return in;
}
bool RayTracing::AlphaCopiesReachable() const
{
	// (54g) The settings' answer to "can a frame make alpha copies?" (Prewarm key kAlphaMask / kAlphaMaskRgba): SceneConfigFromSettings'
	// mapping with the alpha / point-alpha pipelines assumed (the device decides later; nothing here reads it), plus characters.
	RayTracingSceneCore::SceneConfigInputs in;
	in.foliage = settings.Foliage;
	in.cutouts = settings.Cutouts;
	in.alphaAvailable = true;
	in.pointAlphaAvailable = true;
	in.pointLightsOn = PointLightsOn();
	in.interiorsOn = InteriorsOn();
	const RayTracingScene::SceneConfig config = RayTracingSceneCore::SceneConfigFrom(in);
	return config.foliage != RayTracingScene::FoliageMode::ShadowMap || config.cutouts || config.windowMasks || settings.Characters;
}

Prewarm::View RayTracing::PrewarmViewNow() const
{
	return Prewarm::ViewOf(PrewarmInputsNow());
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
	case Id::kPointResolve:
		return pointResolveCS;  // (R6)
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
	case Id::kAlphaMask:
		return alphaMaskVariants[0];  // (S3.3 follow-up) one slot per copy format
	case Id::kAlphaMaskRgba:
		return alphaMaskVariants[1];
	case Id::kSSSCasterTiles:
	default:
		return sssCasterTilesCS;
	}
}

bool RayTracing::PrewarmReady(Prewarm::Id a_id)
{
	return PrewarmSlot(a_id) != nullptr;
}
bool RayTracing::PrewarmCompile(Prewarm::Id a_id)
{
	// The same getter, file, defines and label as the pass that uses it (the same compiled shader and disk-cache entry).
	if (a_id == Prewarm::Id::kAlphaMask || a_id == Prewarm::Id::kAlphaMaskRgba) {
		// (S3.3 follow-up) Both variants, each into its own slot (alphaMaskCS, which the loading-screen thread reads, is not touched here).
		return AlphaMaskVariant(a_id == Prewarm::Id::kAlphaMaskRgba) != nullptr;
	}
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

void RayTracing::PrecompileAllVariants()
{
	// (54o) Every D3D11 shader of the ray tracer any setting, runtime state or debug view reaches, at the game start (the one compile queue:
	// Util::PrecompileShaderVariant; the getters below take the made objects): the prewarm table (every row, not only the current settings'
	// keys), its diagnostic rows (the overlays, the RTAO capture pack), the contract and water surface shaders, the background (async) ones,
	// and the point chain's passes over its whole input domain (both denoisers x every combination of its settings x the 256 runtime inputs x
	// telemetry x the point debug views; the failure latches off: their rungs are the failure ladder's). Same file and define strings as the
	// getters (GetShader / GetShaderDefined split the list at ',' with empty values).
	const auto t0 = std::chrono::steady_clock::now();
	auto variant = [](std::string_view a_file, std::string_view a_defines, const char* a_target = "cs_5_0", const char* a_entry = "main") {
		std::wstring path = L"Data\\Shaders\\RayTracing\\";
		for (const char c : a_file)
			path.push_back(static_cast<wchar_t>(c));
		std::vector<std::pair<std::string, std::string>> defines;
		for (std::size_t start = 0; start <= a_defines.size();) {
			const std::size_t comma = a_defines.find(',', start);
			const std::size_t end = comma == std::string_view::npos ? a_defines.size() : comma;
			if (end > start)
				defines.emplace_back(std::string(a_defines.substr(start, end - start)), std::string());
			start = end + 1;
		}
		globals::features::rayTracing.A2NewPathDefines(path.c_str(), defines);  // (A2) a depth-normal twin: the same list its getter compiles
		Util::PrecompileShaderVariant(path.c_str(), defines, a_target, a_entry);
	};
	for (const auto& row : Prewarm::kRows) {
		variant(row.file, row.defines);
		// (stage C) The shaders with a same-surface test (Prewarm::HistoryRuleFile) also as their HR_ONE_RULE build (History Reset: One Signal for All Effects on; the getters append
		// the define last): a switch change takes the other made object.
		if (Prewarm::HistoryRuleFile(row.file))
			variant(row.file, std::string(row.defines).empty() ? std::string("HR_ONE_RULE") : std::string(row.defines) + ",HR_ONE_RULE");
	}
	for (const auto& row : Prewarm::kExcluded)
		if (row.file != "WaterSurfaceDraw.hlsl")
			variant(row.file, row.defines);
	variant("WaterSurfaceDraw.hlsl", "", "vs_5_0", "VSMain");
	variant("WaterSurfaceDraw.hlsl", "", "ps_5_0", "PSMain");
	// The background (AsyncComputeShader) ones: the same requests as PollAsyncShader's callers.
	variant("AONormalPrepCS.hlsl", "RT_REFLECT");
	variant("AONormalPrepCS.hlsl", "RT_REFLECT,HR_ONE_RULE");  // (stage C) History Reset: One Signal for All Effects on
	variant("WaterPrepCS.hlsl", "RT_REFLECT_WATER");
	for (const char* file : { "MaterialCopyCS.hlsl", "ReflectReprojectCS.hlsl", "ReflectShadeCS.hlsl", "ReflectDebugCS.hlsl" })
		variant(file, "");
	variant("ReflectReprojectCS.hlsl", "HR_ONE_RULE");  // (stage C) History Reset: One Signal for All Effects on
	// The point chain's fixed pre-passes (PointV2PassShader's members).
	variant("PointWideTilesCS.hlsl", "");
	variant("PointWideTilesCS.hlsl", "PL_TILE_DILATE");
	variant("PointTapPackCS.hlsl", "");
	variant("PointTileClassCS.hlsl", "");
	variant("PointTileClassCS.hlsl", "PL_TILE_DILATE_H");
	variant("PointTileClassCS.hlsl", "PL_TILE_DILATE_V");
	// The main / Stab / Fix passes: every plan of the domain (distinct file + defines only).
	std::set<std::string> seen;
	std::uint32_t plans = 0;
	for (const int mode : { kPointV2, kPointRR }) {
		for (std::uint32_t s = 0; s < 64u; ++s) {
			PointV2Plan::In base;
			base.mode = mode;
			base.tileClass = (s & 1u) != 0;
			base.entry = (s & 2u) != 0;
			base.antiLag = (s & 4u) != 0;
			base.fixPerf = (s & 8u) != 0;
			base.ringFix = (s & 16u) != 0;
			base.followOpening = (s & 32u) != 0;
			for (std::uint32_t bits = 0; bits < Prewarm::kPointRuntimeCombos; ++bits) {
				for (const bool tel : { false, true }) {
					for (int view = 0; view < 3; ++view) {
						base.tel = tel;
						PointV2Plan::In in = Prewarm::PointInput(base, mode, bits, false);
						in.debug = view != 0;
						in.debugMoving = view == 2;
						const PointV2Plan::Plan plan = PointV2Plan::Build(in);
						++plans;
						for (const auto& pass : plan.passes) {
							if (pass.shader != PointV2Plan::Shader::kMain && pass.shader != PointV2Plan::Shader::kStab && pass.shader != PointV2Plan::Shader::kFix)
								continue;
							if (seen.insert(pass.file + "|" + pass.defines).second) {
								variant(pass.file, pass.defines);
								if (Prewarm::HistoryRuleFile(pass.file))  // (stage C) + the HR_ONE_RULE build
									variant(pass.file, pass.defines.empty() ? std::string("HR_ONE_RULE") : pass.defines + ",HR_ONE_RULE");
							}
						}
					}
				}
			}
		}
	}
	logger::info("[Precompile] Ray tracing D3D11 shaders: {} table rows, {} diagnostic / outside rows, {} point-chain passes from {} plans ({:.0f} ms to plan)",
		Prewarm::kRows.size(), Prewarm::kExcluded.size(), seen.size(), plans,
		std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}
void RayTracing::PrewarmPointPlans(const Prewarm::View& a_view, std::uint32_t& io_m, std::uint32_t& io_n)
{
	// (G-f, G-g) Every route the settings reach x every runtime input (Prewarm::PointInput): planned, its shaders compiled, the S3.2 failure
	// ladder run on a failure (Prewarm::RunPointLadder, the loop tools/schedule_test.cpp (D) runs too; PointV2ApplyFailure, the rungs
	// FinishPointLightsV2 takes), the settled plan and its shaders left in pointV2Plans: the visible frame only looks them up.
	const Prewarm::Modes modes = Prewarm::PointModes(a_view);
	// (R9 review 4) The G7 counters (PL_TEL) follow New Rules, a menu switch: while the launch latched the contract (Visibility Rules = New),
	// both values are planned, so switching New Rules in the session finds its variants ready (no compile on an F11 / visible frame).
	const bool telReachable = settings.VisibilityRules == 1u && VisibilityContractCompiled();
	const std::uint32_t telCount = telReachable ? 2u : 1u;
	// (S3.3 review N4) Room for this run before it starts: the cache is never cleared in the middle of a run (it would drop its own entries).
	if (pointV2Plans.size() + modes.count * Prewarm::kPointRuntimeCombos * telCount > kPointV2PlanCap)
		pointV2Plans.clear();
	std::vector<std::string> keys;  // (S3.3 review N5) distinct pass shaders of the settled plans (m; all ready: n)
	for (std::size_t r = 0; r < modes.count; ++r) {
		const int mode = modes.mode[r];
		for (std::uint32_t combo = 0; combo < Prewarm::kPointRuntimeCombos * telCount; ++combo) {
			const std::uint32_t bits = combo % Prewarm::kPointRuntimeCombos;
			const bool tel = telReachable ? combo >= Prewarm::kPointRuntimeCombos : (NewRuleBits() != 0u);
			if ((mode == kPointV2 && pointV2ChainFailed) || (mode != kPointV2 && pointV2DecodeFailed))
				break;
			PointV2PlanEntry* entry = nullptr;
			const Prewarm::LadderEnd end = Prewarm::RunPointLadder(
				[&](bool& o_wide) -> const PointV2Plan::Plan* {
					PointV2Plan::In base = PointV2PlanInput(mode, false, false, false);
					base.tel = tel;  // as PointV2PlanInput: the key keeps tel and telFailed apart
					const PointV2Plan::In in = Prewarm::PointInput(base, mode, bits, pointWideDenoiseFailed);
					o_wide = in.wide;
					const std::uint64_t key = PointV2Plan::Key(in);
					auto it = pointV2Plans.find(key);
					if (it == pointV2Plans.end())
						it = pointV2Plans.emplace(key, PointV2PlanEntry{ PointV2Plan::Build(in) }).first;
					entry = &it->second;
					return entry->plan.passes.size() > entry->shaders.size() ? nullptr : &entry->plan;
				},
				[&](std::size_t a_i) {
					ID3D11ComputeShader* shader = entry->shadersReady ? entry->shaders[a_i] : PointV2PassShader(entry->plan.passes[a_i]);
					if (shader)
						entry->shaders[a_i] = shader;
					return shader != nullptr;
				},
				[&](PointV2Plan::Fallback a_fallback, const PointV2Plan::Pass& a_pass, bool& io_wide) { return PointV2ApplyFailure(a_fallback, a_pass, io_wide); });
			if (end == Prewarm::LadderEnd::kReady) {
				entry->shadersReady = true;
				for (const auto& pass : entry->plan.passes) {
					std::string passKey = pass.file + "|" + pass.defines;
					if (std::find(keys.begin(), keys.end(), passKey) == keys.end())
						keys.push_back(std::move(passKey));
				}
				continue;
			}
			// The chain / decode itself: the ladder's next rung for the session (as FinishPointLightsV2: FinishPointLights then takes it).
			(mode == kPointV2 ? pointV2ChainFailed : pointV2DecodeFailed) = true;
			logger::error("[RayTracing] Point Light Shadows denoiser {}: a shader did not compile at the prewarm (the next rung of the ladder from now on)",
				mode == kPointRR ? "DLSS RR" : "Penumbra v2");
			break;
		}
	}
	io_m += static_cast<std::uint32_t>(keys.size());
	io_n += static_cast<std::uint32_t>(keys.size());
}

void RayTracing::RunPrewarm(PrewarmWhen a_when)
{
	// (S3.3 C5) Main menu (PrecompileShaders, once) and, from C6, the first loading-screen frame of every loading screen. Runs to the end:
	// no time slice, nothing spread over visible frames (spec-s33 2.5). Keys already compiled return at once.
	if (!loaded || !RtWanted())
		return;
	const auto start = std::chrono::steady_clock::now();
	prewarmActive = true;
	Util::RuntimeCompile::PrewarmGuard prewarmGuard;  // (54o) its compiles are precompile work in the one counter
	const std::uint64_t compiledBefore = Util::RuntimeCompile::SessionCount(Util::RuntimeCompile::When::kPrewarm);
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
			n += PrewarmReady(keys.ids[i]) ? 1u : 0u;
	}
	PrewarmPointPlans(PrewarmViewNow(), m, n);
	PrewarmContract(m, n);  // (S4 review S2)
	PrewarmWaterSurface(m, n);  // (R8) Water This Frame
	prewarmActive = false;
	prewarmM = m;
	prewarmN = n;
	prewarmCompiled = static_cast<std::uint32_t>(Util::RuntimeCompile::SessionCount(Util::RuntimeCompile::When::kPrewarm) - compiledBefore);
	prewarmLastMs = static_cast<float>(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
	prewarmLastTopUp = a_when == PrewarmWhen::kTopUp;
	++prewarmRuns;
	logger::info("[Precompile] S3.3 {}: {} of {} ready, compiled {}, {:.1f} ms", a_when == PrewarmWhen::kTopUp ? "top-up" : "main menu", n, m, prewarmCompiled,
		prewarmLastMs);
}

void RayTracing::NoteShaderCompile(const wchar_t* a_path, const char* a_defines, const char* a_name)
{
	// (S3.3 C5 / C7, 54o) Every RT getter about to compile (its slot is empty and no object is made). The compile itself is classified and
	// counted by Util::RuntimeCompile (the one counter: a frame with F11 open is a visible frame); here only a diagnostic key is marked for it
	// (Prewarm::IsDiagnosticKey) and a visible-frame miss is logged by name.
	std::string file;
	if (a_path)
		for (const wchar_t c : Prewarm::FileOfW(a_path))
			file.push_back(static_cast<char>(c));
	const bool diagnostic = IsDiagnosticShader(a_path, a_defines);  // (54r F4) the getters hand a diagnostic to the queue first: not expected here
	if (diagnostic)
		Util::RuntimeCompile::MarkNextDiagnostic();
	if (!diagnostic && Util::RuntimeCompile::ClassifyNow(false) == Util::RuntimeCompile::When::kVisible) {
		if (const std::uint32_t n = MissToLog(file + "|" + (a_defines ? a_defines : "")); n != 0)
			logger::warn("[RayTracing] Schedule: {} compiled on a visible frame (F11 open counts; not prewarmed; s33-definitions S33.4; time {} this session)",
				a_name ? a_name : file.c_str(), n);
	}
}

bool RayTracing::IsDiagnosticShader(const wchar_t* a_path, const char* a_defines)
{
	std::string file;
	if (a_path)
		for (const wchar_t c : Prewarm::FileOfW(a_path))
			file.push_back(static_cast<char>(c));
	return Prewarm::IsDiagnosticKey(file, a_defines ? std::string_view(a_defines) : std::string_view());
}

bool RayTracing::DiagnosticShaderNotReady(const wchar_t* a_path, const char* a_defines, const std::vector<std::pair<const char*, const char*>>& a_list, const char* a_name)
{
	// (54r F4) THE entry of the D3D11 diagnostic shaders (OverlayCS's views, RTAOCapturePackCS): a task of the one compile queue, never compiled
	// on this thread (the render thread: a debug view's first frame used to wait for fxc).
	if (!IsDiagnosticShader(a_path, a_defines))
		return false;
	const std::string name = a_name ? a_name : "a diagnostic shader";
	if (Util::ShaderObjectFailed(a_path, a_list, "cs_5_0")) {
		if (diagShaderFailed.insert(name).second)
			logger::error("[RayTracing] Could not compile {} (diagnostic; compiled in the background): that view stays empty", name);
		return true;
	}
	Util::PrecompileShaderVariant(a_path, a_list, "cs_5_0");  // once per key (made, or already a task: nothing)
	diagShaderPreparing = name;
	diagShaderPreparingFrame = globals::state ? globals::state->frameCount : 0u;
	return true;
}

std::string RayTracing::DiagnosticsPreparingText() const
{
	// (54r F4) The menu's line while a diagnostic is still compiling in the background (its view or count shows nothing yet; the picture and
	// the production traces are unaffected).
	std::string s;
	const std::uint32_t frame = globals::state ? globals::state->frameCount : 0u;
	if (!diagShaderPreparing.empty() && frame - diagShaderPreparingFrame <= 2u)
		s = diagShaderPreparing;
	if (backend.DiagnosticsPreparing())
		s += std::string(s.empty() ? "" : ", ") + "the ray tracer's diagnostic variants";
	if (!s.empty())
		s = "Preparing (compiling in the background; the view stays empty until then): " + s;
	for (const auto& f : diagShaderFailed)
		s += std::string(s.empty() ? "" : "; ") + "could not compile " + f;
	return s;
}

std::uint32_t RayTracing::MissToLog(const std::string& a_key)
{
	// (54i) Every miss used to be logged once per item, which hid that the contract's records were made again after every loading screen. Now
	// the first 20 of an item and then at every doubling (an item that fails on each frame must not flood the log). 0 = do not log.
	const std::uint32_t n = ++missCounts[a_key];
	return n <= 20u || std::has_single_bit(n) ? n : 0u;
}

void RayTracing::NoteFirstUse(const char* a_what, bool a_covered)
{
	// (S3.3 review SF3, 54o) A first-use creation that is not a shader compile (the NRD SIGMA instance, the contract's records): recorded in the
	// one compile counter (Util::RuntimeCompile; a_covered false = a diagnostic), and a visible-frame one logged by name.
	const bool visible = a_covered && Util::RuntimeCompile::ClassifyNow(false) == Util::RuntimeCompile::When::kVisible;
	Util::RuntimeCompile::Note(Util::RuntimeCompile::Kind::kD3D11Create, std::string("ray tracing first use: ") + a_what, 0.0, !a_covered);
	if (visible) {
		if (const std::uint32_t n = MissToLog(std::string("first use|") + a_what); n != 0)
			logger::warn("[RayTracing] Schedule: {} made on a visible frame (F11 open counts; not prewarmed; s33-definitions S33.4; time {} this session)", a_what, n);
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



// ---------------------------------------------------------------------------------------------
// (S3.3 C6) The loading-screen top-up (G-h), SIGMA (G-a, Q3), async late (G-e)
// ---------------------------------------------------------------------------------------------

const char* RayTracing::TopUpFromName(TopUpFrom a_from)
{
	switch (a_from) {
	case TopUpFrom::kArrival:
		return "main thread, Prepare When Arriving";
	case TopUpFrom::kCellEvent:
		return "main thread, a cell finished loading";
	case TopUpFrom::kPostLoadGame:
		return "main thread, post-load-game";
	case TopUpFrom::kPumpFrame:
	default:
		return "loading-screen frame on the world thread";
	}
}

void RayTracing::MainThreadTopUp(TopUpFrom a_from)
{
	// (54g, analysis-54f 4a) The top-up of a loading screen that has no pump frame on the world thread (54f: every loading screen was presented
	// by the loading-screen thread, prewarm_topup_ms stayed -1 and AlphaMaskCS compiled on a visible frame). Once per loading screen, whichever
	// comes first: the pump frame (Reset), Prepare When Arriving, a cell finishing loading, SKSE's post-load-game message. Main thread only (the
	// thread the world is rendered on); never inside a cell-event step.
	if (!loaded || !loadingOpen.load() || !RtWanted() || cellEventActive)
		return;
	const auto thread = static_cast<std::uint32_t>(GetCurrentThreadId());
	if (renderThreadId.load() == 0 || thread != renderThreadId.load()) {
		if (!mainTopUpForeignLogged) {
			mainTopUpForeignLogged = true;
			logger::warn("[RayTracing] Schedule: the top-up was asked from thread {} ({}), the world is rendered on thread {}: not run there", thread,
				TopUpFromName(a_from), renderThreadId.load());
		}
		return;
	}
	if (status == Status::Unavailable || status == Status::Failed)
		return;
	std::int64_t openQpc = 0;
	{
		std::scoped_lock lock(eventsMutex);
		openQpc = events.loadingOpen;
	}
	if (openQpc == 0 || prewarmTopUpSeen == openQpc)
		return;
	prewarmTopUpSeen = openQpc;
	TopUpPrewarm(a_from);
	// The first load after the main menu: the backend now runs, so the cell events of this loading screen prepare the destination (Off only
	// meant "not started yet": RtWanted holds). As LoadingPump does after its EnsureBackend, and the first world frame would.
	if (status == Status::Off && backend.IsReady() && !backend.HasFailed()) {
		status = Status::Waiting;
		statusReason = "preparing behind the loading screen";
	}
}

void RayTracing::TopUpPrewarm(TopUpFrom a_from)
{
	const auto start = std::chrono::steady_clock::now();
	// (S3.3 review SF4) The backend first (LoadingPump starts it next anyway): the alpha copies' availability and format are known after it.
	// (54g) Backend::Initialize uses the D3D11 immediate context only for one QueryInterface (Backend.cpp, ID3D11DeviceContext4; IUnknown is
	// thread-safe); everything else is D3D12 objects, shared fences and device calls: also from the main thread.
	EnsureBackend();
	RunPrewarm(PrewarmWhen::kTopUp);
	prewarmTopUpFrom = a_from;
	++prewarmTopUpsFrom[static_cast<std::size_t>(a_from)];
	prewarmSigmaPending = false;
	// (Q3) The SIGMA instance only when the settings reach it now (the sun on, SIGMA the denoiser in effect). (S3.3 review SF3) Its size is
	// the shadow mask's: MaskTemp is made here as RunFrame makes it (also on the first load after the main menu), then the instance. Not
	// reached: nothing made, no VRAM.
	if (!SunOn() || EffectiveDenoiser() != DenoiserMode::Sigma)
		prewarmSigmaState = "not reached by the settings (no instance, no VRAM)";
	else if (a_from != TopUpFrom::kPumpFrame) {
		// (54g) NRD's Init uses the immediate context, which the loading-screen thread owns now: a later pump frame of this loading screen on
		// the world thread makes it (TopUpSigma), else the first world frame (counted as before).
		prewarmSigmaPending = true;
		prewarmSigmaState = "reached, not made by this top-up (it ran on the main thread, NRD needs the D3D11 context): made at a later loading-screen "
		                    "frame on the world thread if there is one, else on the first world frame (counted as a visible-frame creation)";
	} else
		TopUpSigma();
	const float ms = static_cast<float>(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
	prewarmTopUpLastMs = ms;
	prewarmTopUpMsPending = ms;
	++prewarmTopUps;
	logger::info("[RayTracing] Schedule: loading screen top-up {:.1f} ms from the {} (shaders {:.1f} ms; SIGMA {})", ms, TopUpFromName(a_from),
		std::max(prewarmLastMs, 0.0f), prewarmSigmaState);
}

void RayTracing::TopUpSigma()
{
	prewarmSigmaPending = false;
	if (!SunOn() || EffectiveDenoiser() != DenoiserMode::Sigma)
		prewarmSigmaState = "not reached by the settings (no instance, no VRAM)";
	else if (!EnsureMaskTempNow())
		prewarmSigmaState = "reached, but the shadow mask is not available yet: made on the first world frame (counted)";
	else {
		const bool was = sigma && sigma->IsValid() && sigmaOut.texture;
		prewarmActive = true;  // the instance made here is the prewarm's own
		const bool ok = EnsureSigma();
		prewarmActive = false;
		if (ok)
			prewarmSigmaState = std::format("ready ({:.1f} MB{})", static_cast<double>(sigmaBytes) / (1024.0 * 1024.0), was ? "" : ", made in this top-up");
		else
			prewarmSigmaState = "failed: " + (sigmaFault.empty() ? std::string("see the log") : sigmaFault);
	}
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
	// (S3.3 review N6) A loading screen that had no top-up: counted and logged (Schedule Status), nothing else changes. (54g review NIT3) Against
	// the loading screen's own key (events.loadingOpen), not pumpOpenSeen: Reset updates that only after this call, so a loading screen with no
	// present at all was counted as missed even when a main-thread event ran its top-up.
	std::int64_t openQpc = 0;
	{
		std::scoped_lock lock(eventsMutex);
		openQpc = events.loadingOpen;
	}
	if (loaded && RtWanted() && prewarmTopUpSeen != openQpc) {
		++prewarmTopUpMissed;
		logger::info("[RayTracing] Schedule: this loading screen had no top-up (no loading-screen frame on the world thread and no main-thread event: "
		             "Prepare When Arriving, a cell load, post-load-game; {} frame(s) on the loading-screen thread, {} mid-teleport)",
			pumpForeignFrames, pumpMidTeleport);
	}
	std::uint32_t late = 0;
	for (Util::AsyncComputeShader* async : { &aoNormalReflectAsync, &waterPrepReflectAsync, &reflectShadeAsync, &reflectReprojectAsync, &reflectReprojectOneAsync })  // (stage C) + the HR_ONE_RULE build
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
		using Util::RuntimeCompile::When;  // (54o) the one compile counter
		const std::uint64_t visible = Util::RuntimeCompile::SessionCount(When::kVisible);
		if (prewarmRuns == 0)
			line(false, "Prewarm: not run yet (runs at the main menu and on the first frame of every loading screen)");
		else
			line(visible > 0 || prewarmN < prewarmM,
				std::format("Prewarm: {} of {} ready (last run: {}, {} compiled, {:.1f} ms); compiles or creations on a visible frame (F11 open counts) {}, diagnostic {}, async late {}",
					prewarmN, prewarmM, prewarmLastTopUp ? "loading-screen top-up" : "main menu", prewarmCompiled, prewarmLastMs, visible,
					Util::RuntimeCompile::SessionCount(When::kDiagnostic), asyncLate));
		line(false, prewarmTopUps == 0 ? std::string("Loading-screen top-up: not run yet (the first frame of every loading screen)") :
		                                 std::format("Loading-screen top-up: last {:.1f} ms from the {} ({} so far: {} on a loading-screen frame, {} at Prepare When "
		                                             "Arriving, {} at a cell load, {} at post-load-game; it may lengthen a loading screen after a settings change)",
											 prewarmTopUpLastMs, TopUpFromName(prewarmTopUpFrom), prewarmTopUps, prewarmTopUpsFrom[0], prewarmTopUpsFrom[1],
											 prewarmTopUpsFrom[2], prewarmTopUpsFrom[3]));
		if (prewarmTopUpMissed > 0)  // (S3.3 review N6)
			line(true, std::format("Loading screens without a top-up: {} (neither a loading-screen frame on the world thread nor a main-thread event; see the log)",
								   prewarmTopUpMissed));
	}
	// SIGMA (Q3): made at the top-up only when the settings reach it.
	{
		std::string sigmaLine;
		if (sigma && sigma->IsValid() && sigmaOut.texture)
			sigmaLine = std::format("ready, {:.1f} MB{}", static_cast<double>(sigmaBytes) / (1024.0 * 1024.0),
				prewarmSigmaState.find("on a visible frame") != std::string::npos ?
					" (made on a visible frame: the loading screen's top-up ran on the main thread, which cannot make it; counted above)" :
					"");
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
		line(false, std::format("GPU scopes (ms): static BLAS builds {}, skinning + wind {}, TLAS {}, hair {} (inside the point trace, or the sun trace when no point light traced), fog {}. Approximate boundaries: BLAS end / "
		                        "skinning start, and skinning end without Early Prep. Denoisers per registry entry: F7 dn_*_gpu_ms",
						ms(s.lastBlasGpuMs), ms(s.lastSkinGpuMs), ms(s.lastTlasGpuMs), ms(s.lastHairGpuMs), ms(s.lastFogGpuMs)));
	}
}
