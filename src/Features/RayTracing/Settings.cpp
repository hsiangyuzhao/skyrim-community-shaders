// (53ae) R1: moved verbatim from RayTracing.cpp (no logic change); member definitions of class RayTracing.

#include "Features/RayTracing.h"
#include <bit>  // (53k) std::bit_ceil

#include "Deferred.h"
#include "Features/RayTracing/CasterFilter.h"
#include "Features/RayTracing/Wind.h"
#include "Features/DynamicCubemaps.h"
#include "Features/ExponentialHeightFog.h"  // (49b) Particles Use RT Shadows needs its volumetric fog grid
#include "Features/GrassOptimizations.h"  // (49c) the loading-screen thread's grass uploads, the grass staging probe
#include "Features/LightLimitFix.h"  // (48g) the hit shading reads its light list
#include "Features/InteriorSun.h"    // (53h) Interior Sun cells: the reflection hits' sun ray
#include "Features/InverseSquareLighting.h"  // (53h) Brightness Fix: Lighting's attenuation follows whether ISL is loaded
#include "Features/IBL.h"           // (53o) Shading Matches Screen: Ambient as on Screen (its SH probes)
#include "Features/CloudShadows.h"  // (53o) Shading Matches Screen: Cloud Shadows
#include "Features/DynamicSnow.h"     // (53p) Shading Matches Screen: Snow
#include "Features/WetnessEffects.h"  // (53p) Shading Matches Screen: Wet Banks
#include "Features/WindowLight.h"   // (53o) Shading Matches Screen: Window Light Glass
#include "Features/Skylighting.h"    // (48g) and its probes
#include "Features/ScreenSpaceGI.h"
#include "Features/ScreenSpacePointLightShadows.h"
#include "Features/RenderDoc.h"  // (53m) RenderDoc: Keep Ray Tracing
#include "Features/ScreenSpaceRayTracing.h"
#include "Features/ScreenSpaceShadows.h"
#include "Features/Upscaling.h"
#include "Features/RRRoute.h"  // (53ad) the global DLSS RR route
#include "Features/RayTracing/DenoiseRoute.h"  // (S3.2) the denoise route machine
#include "Menu.h"  // (53p) Attribute Buffer: Grow With Free VRAM (DXGI budget)
#include "BuildLabel.h"  // (53z) the Ray Probe's header
#include "State.h"
#include "Utils/FrameTrace.h"
#include "Utils/PerfOptions.h"
#include "Utils/Batch39Engine.h"
#include "Utils/GpuTimers.h"
#include "Utils/LightCensus.h"
#include "Utils/OcclusionOwners.h"  // (A1)
#include "Utils/WaterReflections.h"
#include "Features/RayTracing/Internal.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	RayTracing::Settings,
	Enabled,
	QualityLevel,
	Characters,
	PhysicsParts,
	SettingsVersion,
	Buildings,
	Objects,
	Trees,
	Foliage,
	Cutouts,
	Hair,
	FirstPersonPlayer,
	Denoiser,
	RtContactScale,
	CustomBaseRays,
	CustomExtraRays,
	CustomFalloffStart,
	CustomFalloffEnd,
	CustomFarQuality,
	CustomTraceResolution,
	CustomNpcQuality,
	CustomDenoiseRadius,
	CustomDenoiseTaps,
	CustomDenoiseClamp,
	CustomHistory,
	CustomDenoiseHalf,
	CustomFarDenoiseScale,
	SigmaStabilizedFrames,
	PointLights,
	PointLightsPerPixel,
	PointLightsMaxSources,
	PointLightsDistance,
	PointLightsSize,
	PointLightsInteriors,
	PointLightsPerPixelInterior,
	PointLightsPlayer,
	PointLightsEffects,
	PointLightsAlphaOutdoors,
	AO,
	AOMode,
	AORayLength,
	AOStrength,
	AODistance,
	AOInteriors,
	AOModeInterior,
	LoadingPumpMs,
	BlackWindowMs)

// ---------------------------------------------------------------------------------------------
// (45l) Quality tiers, denoiser in effect
// ---------------------------------------------------------------------------------------------

RayTracing::QualityParams RayTracing::ResolveQuality() const
{
	QualityParams q;
	const int level = std::clamp(settings.QualityLevel, 0, static_cast<int>(Quality::Count) - 1);
	// (47q) The cone is the look slider (all tiers and Custom); the small Combine filter (denoiser Off) follows it, as Custom's did.
	q.coneDegrees = std::isfinite(settings.SunSize) ? std::clamp(settings.SunSize, kSunSizeMin, kSunSizeMax) : kSunSizeDefault;
	q.smallFilterRadius = q.coneDegrees > 0.4f ? 2u : 1u;
	if (level == static_cast<int>(Quality::Custom)) {
		q.baseRays = static_cast<std::uint32_t>(std::clamp(settings.CustomBaseRays, 1, 4));
		q.extraRays = static_cast<std::uint32_t>(std::clamp(settings.CustomExtraRays, 0, 8));
		q.npcFullDistance = std::isfinite(settings.CustomNpcFullDistance) ? std::clamp(settings.CustomNpcFullDistance, 0.0f, 8192.0f) : 0.0f;
		q.tracePattern = static_cast<std::uint32_t>(std::clamp(settings.CustomTraceResolution, 0, 2));
		q.farPattern = static_cast<std::uint32_t>(std::clamp(settings.CustomFarQuality, 0, 2));
		q.falloffStart = settings.CustomFalloffStart;
		q.falloffEnd = settings.CustomFalloffEnd;
		q.npcReduced = settings.CustomNpcQuality == 1;
		q.denoiseRadius = settings.CustomDenoiseRadius;
		q.denoiseTaps = static_cast<std::uint32_t>(std::clamp(settings.CustomDenoiseTaps, 1, 8));
		q.denoiseHalf = settings.CustomDenoiseHalf;
		q.farDenoiseScale = settings.CustomFarDenoiseScale;
		q.history = static_cast<float>(std::clamp(settings.CustomHistory, 1, 32));
		q.clampSigma = settings.CustomDenoiseClamp;
	} else {
		const auto& t = kTiers[level];
		q.baseRays = t.baseRays;
		q.extraRays = t.extraRays;
		q.npcFullDistance = t.npcFull;
		q.tracePattern = t.tracePattern;
		q.farPattern = t.farPattern;
		q.falloffStart = t.falloffStart;
		q.falloffEnd = t.falloffEnd;
		q.npcReduced = t.npcReduced;
		q.denoiseRadius = t.denoiseRadius;
		q.denoiseTaps = t.denoiseTaps;
		q.denoiseHalf = t.denoiseHalf;
		q.farDenoiseScale = t.farDenoiseScale;
	}
	return q;
}

RayTracing::SunPenumbraParams RayTracing::GetSunPenumbraParams() const
{
	// (53b) The same values RunFrame puts into the Penumbra denoiser's constants (cb.Denoise / Extra.w / Falloff) for this tier.
	const QualityParams q = ResolveQuality();
	SunPenumbraParams p;
	p.coneDegrees = q.coneDegrees;
	p.tanCone = std::tan(q.coneDegrees * 3.14159265f / 180.0f);
	p.maxRadiusPx = q.denoiseRadius;
	p.taps = q.denoiseTaps;
	p.falloff = q.falloffEnd > q.falloffStart;
	p.falloffStart = p.falloff ? q.falloffStart : 0.0f;
	p.falloffEnd = p.falloff ? q.falloffEnd : 0.0f;
	p.farScale = q.farDenoiseScale;
	p.contactScale = std::isfinite(settings.RtContactScale) ? std::clamp(settings.RtContactScale, 0.0f, 32.0f) : 8.0f;
	p.biasConstant = kRayBiasConstant;
	p.biasPerUnit = kRayBiasPerUnit;
	return p;
}

void RayTracing::CopyTierToCustom(int a_tier)
{
	const auto& t = kTiers[std::clamp(a_tier, 0, 4)];
	settings.CustomBaseRays = static_cast<int>(t.baseRays);
	settings.CustomExtraRays = static_cast<int>(t.extraRays);
	settings.CustomNpcFullDistance = t.npcFull;  // (47q)
	settings.CustomTraceResolution = static_cast<int>(t.tracePattern);
	settings.CustomFarQuality = static_cast<int>(t.farPattern);
	settings.CustomFalloffStart = t.falloffStart;
	settings.CustomFalloffEnd = t.falloffEnd;
	settings.CustomNpcQuality = t.npcReduced ? 1 : 0;
	settings.CustomDenoiseRadius = t.denoiseRadius;
	settings.CustomDenoiseTaps = static_cast<int>(t.denoiseTaps);
	settings.CustomDenoiseHalf = t.denoiseHalf;
	settings.CustomFarDenoiseScale = t.farDenoiseScale;
	settings.CustomHistory = 12;
	settings.CustomDenoiseClamp = 1.5f;
}

RayTracing::PointTierParams RayTracing::ResolvePointTier() const
{
	PointTierParams p;
	const int tier = std::clamp(settings.PointQuality, 0, kTierCustom);
	if (tier == kTierCustom) {
		p.k = ValidPointK(settings.PointLightsPerPixel);
		p.kInterior = ValidPointK(settings.PointLightsPerPixelInterior);
		p.maxSources = std::clamp(settings.PointLightsMaxSources, 8, static_cast<int>(RayTracingPointLights::kMaxSources));
		p.distance = std::clamp(settings.PointLightsDistance, 512.0f, 8192.0f);
		p.alphaOutdoors = settings.PointLightsAlphaOutdoors;
		p.player = settings.PointLightsPlayer;
		p.effects = settings.PointLightsEffects;
	} else {
		const auto& t = kPointTiers[tier];
		p.k = t.k;
		p.kInterior = t.kInterior;
		p.maxSources = std::min(t.maxSources, static_cast<int>(RayTracingPointLights::kMaxSources));
		p.distance = t.distance;
		p.alphaOutdoors = t.alphaOutdoors;
		p.player = t.player;
		p.effects = t.effects;
	}
	return p;
}

bool RayTracing::PointWideMayBeUsed() const
{
	const PointTierParams pt = ResolvePointTier();
	return settings.PointExtraSlots || pt.k > 4 || (settings.PointLightsInteriors && pt.kInterior > 4);
}

float RayTracing::NpcFullDistance() const
{
	// (47q) The sun's tier decides; with the sun Off the point lights' tier (Low .. Ultra = the sun's Low .. Ultra), then RTAO's. Their
	// Custom: no limit.
	if (settings.SunShadows)
		return ResolveQuality().npcFullDistance;
	const int tier = settings.PointLights ? settings.PointQuality : (settings.AO ? settings.AOQuality : kTierCustom);
	if (tier < 0 || tier >= kTierCustom)
		return 0.0f;
	return kTiers[tier + 1].npcFull;
}

RayTracing::AOTierParams RayTracing::ResolveAOTier() const
{
	AOTierParams p;
	const int tier = std::clamp(settings.AOQuality, 0, kTierCustom);
	if (tier == kTierCustom) {
		p.detailRays = std::clamp(settings.AODetailRays, 1, kAODetailRaysMax);
		p.distance = std::clamp(settings.AODistance, 1000.0f, 8192.0f);
		p.broadRate = std::clamp(settings.AOBroadRate, 0, 2);
		p.fullResFilter = settings.AOFullResFilter;
		p.temporalV2 = settings.AOTemporalV2;
		p.smoothNormals = settings.AOSmoothNormals;
	} else {
		const auto& t = kAOTiers[tier];
		p.detailRays = t.detailRays;
		p.distance = t.distance;
		p.broadRate = t.broadRate;
		p.fullResFilter = t.fullResFilter;
		p.temporalV2 = t.temporalV2;
		p.smoothNormals = t.smoothNormals;
	}
	return p;
}

void RayTracing::CopyPointTierToCustom(int a_tier)
{
	const auto& t = kPointTiers[std::clamp(a_tier, 0, kTierCustom - 1)];
	settings.PointLightsPerPixel = t.k;
	settings.PointLightsPerPixelInterior = t.kInterior;
	settings.PointLightsMaxSources = t.maxSources;
	settings.PointLightsDistance = t.distance;
	settings.PointLightsAlphaOutdoors = t.alphaOutdoors;
	settings.PointLightsPlayer = t.player;  // (47q)
	settings.PointLightsEffects = t.effects;
}

void RayTracing::CopyAOTierToCustom(int a_tier)
{
	const auto& t = kAOTiers[std::clamp(a_tier, 0, kTierCustom - 1)];
	settings.AODetailRays = t.detailRays;
	settings.AODistance = t.distance;
	settings.AOBroadRate = t.broadRate;
	settings.AOFullResFilter = t.fullResFilter;
	settings.AOTemporalV2 = t.temporalV2;
	settings.AOSmoothNormals = t.smoothNormals;
}

bool RayTracing::UpscalingRRActive()
{
	auto& upscaling = globals::features::upscaling;
	return upscaling.RRRunning();
}

RayTracing::DenoiserMode RayTracing::EffectiveDenoiser() const
{
	// (53ad) The global RR route: DLSS RR when it is the choice (Ray Reconstruction on in Upscaling or picked on a page) and actually runs;
	// selected but not running (FSR / TAA, RR unavailable, a failed evaluate), the last other choice -- never the grainy raw rays.
	// (S3.2 C2) The route machine (DenoiseRoute.h): the same function, unit-tested against the code it replaced.
	const auto mode = static_cast<DenoiserMode>(DenoiseRoute::SunEffective(settings.Denoiser, settings.SunDenoiserNonRR, UpscalingRRActive()));
	// (R9 D-15) A Penumbra that failed this session runs as Off (session-only; the saved choice stays Penumbra).
	return mode == DenoiserMode::Penumbra && !sunPenumbraFault.empty() ? DenoiserMode::Off : mode;
}

int RayTracing::EffectivePointDenoiser() const
{
	// (53ad) RR as the sun's. (S3.2 C2) DenoiseRoute.h. (S3.2 C8) The failure ladder (Penumbra v1 deleted): Penumbra v2's chain failed ->
	// DLSS RR while it runs, else DenoiseRoute::kPointWithdraw (FinishPointLights switches the point RT shadows off); the RR decode failed
	// -> kPointWithdraw.
	const int mode = DenoiseRoute::PointEffective(settings.PointDenoiser, settings.PointDenoiserNonRR, UpscalingRRActive());
	return DenoiseRoute::PointRun(mode, pointV2ChainFailed, pointV2DecodeFailed, UpscalingRRActive());
}

void RayTracing::SyncRRRoute()
{
	// (53ad) Once per change of Upscaling's Ray Reconstruction (checkbox, a pick on any page, load): on = every participant to DLSS RR (its
	// choice remembered as NonRR), off = back to its NonRR. Replaces 50b's "a saved RR on either page loads as RR on both".
	auto& upscaling = globals::features::upscaling;
	const bool on = upscaling.loaded && upscaling.settings.enableDLSSRR;
	const std::uint32_t epoch = upscaling.loaded ? upscaling.RREpoch() : 0u;
	if (rrSeenEpoch == epoch)
		return;
	std::uint32_t pointSeen = rrSeenEpoch;
	settings.Denoiser = ValidDenoiser(settings.Denoiser);
	settings.SunDenoiserNonRR = ValidDenoiser(settings.SunDenoiserNonRR);
	RRRoute::Reconcile(settings.Denoiser, settings.SunDenoiserNonRR, DenoiseRoute::kSun.rr, DenoiseRoute::kSun.fallback, on, epoch, rrSeenEpoch);
	settings.PointDenoiser = std::clamp(settings.PointDenoiser, static_cast<int>(kPointV2), kPointModeCount - 1);
	settings.PointDenoiserNonRR = kPointV2;  // (53b) the point list offers Penumbra v2 and DLSS RR only
	RRRoute::Reconcile(settings.PointDenoiser, settings.PointDenoiserNonRR, DenoiseRoute::kPoint.rr, DenoiseRoute::kPoint.fallback, on, epoch, pointSeen);
	logger::info("[RayTracing] Ray Reconstruction route {}: sun denoiser {} (non-RR {}), point lights {} (non-RR {})", on ? "on" : "off",
		settings.Denoiser, settings.SunDenoiserNonRR, settings.PointDenoiser, settings.PointDenoiserNonRR);
}

void RayTracing::OnDenoiserPicked(bool a_point, int a_previous)
{
	// (53ad) The global RR route (RRRoute::Pick); the other participants follow on the epoch change.
	auto& upscaling = globals::features::upscaling;
	const bool routeOn = upscaling.loaded && upscaling.settings.enableDLSSRR;
	const RRRoute::Want want = a_point ?
	                               RRRoute::Pick(settings.PointDenoiser, settings.PointDenoiserNonRR, DenoiseRoute::kPoint.rr, DenoiseRoute::kPoint.fallback, a_previous, routeOn) :
	                               RRRoute::Pick(settings.Denoiser, settings.SunDenoiserNonRR, DenoiseRoute::kSun.rr, DenoiseRoute::kSun.fallback, ValidDenoiser(a_previous), routeOn);
	if (want != RRRoute::Want::kNothing && upscaling.loaded) {
		upscaling.SetRayReconstruction(want == RRRoute::Want::kOn);
		logger::info("[RayTracing] {} denoiser picked: Ray Reconstruction switched {} (global route)", a_point ? "Point-light" : "Sun",
			want == RRRoute::Want::kOn ? "on" : "off");
	}
	SyncRRRoute();
}

// ---------------------------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------------------------

void RayTracing::LoadSettings(json& o_json)
{
	flightSettingsDirty = true;  // (54e review F5) the Flight Recorder notes the change on its next frame
	// Missing keys keep their defaults; keys of removed switches are ignored (and dropped on the next save).
	settings = o_json;
	// (46n) Outside the macro (it takes at most 64 members).
	{
		const Settings defaults{};
		const auto read = [&o_json](const char* a_key, auto a_default) {
			const auto it = o_json.find(a_key);
			if (it == o_json.end())
				return a_default;
			try {
				return it->template get<decltype(a_default)>();
			} catch (const std::exception&) {
				return a_default;
			}
		};
		settings.CellEventMs = read("CellEventMs", defaults.CellEventMs);
		settings.PointLightsBeamSoftness = read("PointLightsBeamSoftness", defaults.PointLightsBeamSoftness);  // (46o)
		// (53b) "Lights Without a Visible Flame" fixed at Soft: "PointLightsFlameless" / "PointLightsMeshless" are ignored.
		// (46t) RTAO ((47n) Fine Detail, Normal-Guided Filter, Single Long Ray, Character Self-Occlusion Fix and Smooth Normals v2
		// are always on: their keys are ignored and dropped on the next save)
		settings.AODetailStrength = read("AODetailStrength", defaults.AODetailStrength);
		settings.AODetailLength = read("AODetailLength", defaults.AODetailLength);
		settings.AODetailRays = read("AODetailRays", defaults.AODetailRays);
		settings.AOFullResFilter = read("AOFullResFilter", defaults.AOFullResFilter);
		settings.AOAlphaBudget = read("AOAlphaBudget", defaults.AOAlphaBudget);
		// (46y)
		// (47q) AOBroadRate; saved before 47q: from AOHalfResFar (half or every pixel).
		settings.AOBroadRate = read("AOBroadRate", read("AOHalfResFar", false) ? 1 : 0);
		// (47h) (47o) Sun Shadow: Depth Check for Translucent Surfaces, Point Light Shadows on Water and (46y) Screen-Space Shadows for
		// Non-RT Casters are permanent (their keys are ignored and dropped on the next save); Keep Screen-Space Contact Shadows is gone.
		settings.AOSmoothNormals = read("AOSmoothNormals", defaults.AOSmoothNormals);  // (47j)
		settings.AOTemporalV2 = read("AOTemporalV2", defaults.AOTemporalV2);  // (47l)
		// (50r) AOCheckerboardResolve (50m), AONoiseOnTracedGrid (50q): fixed on, their keys are ignored.
		settings.FoliageSway = read("FoliageSway", defaults.FoliageSway);  // (47l)
		// (47n)
		settings.SunShadows = read("SunShadows", defaults.SunShadows);
		settings.AOSpecOcc = read("AOSpecOcc", defaults.AOSpecOcc);  // (49a)
		settings.AOSpecOccStrength = std::clamp(read("AOSpecOccStrength", defaults.AOSpecOccStrength), 0.0f, 1.0f);
		settings.AOSteadyDetail = read("AOSteadyDetail", defaults.AOSteadyDetail);  // (53c)
		settings.AOSteadyOwnBody = read("AOSteadyOwnBody", defaults.AOSteadyOwnBody);
		settings.AOSteadyNearHits = read("AOSteadyNearHits", defaults.AOSteadyNearHits);
		settings.ParticlesRTShadows = read("ParticlesRTShadows", defaults.ParticlesRTShadows);  // (49b)
		// (53b) ParticlesSmoothSheets (50a) fixed on: its key is ignored.
		// (50b) Point Light Shadows > Denoiser (no key: Penumbra v2), the pages' last choices other than DLSS RR, Blue-Noise Sampling.
		// (53b) The point list offers Penumbra v2 and DLSS RR only: a saved Off or Penumbra loads as Penumbra v2 (Penumbra stays v2's
		// internal fallback, EffectivePointDenoiser); the last choice other than DLSS RR is then always Penumbra v2.
		settings.PointDenoiser = std::clamp(read("PointDenoiser", defaults.PointDenoiser), static_cast<int>(kPointV2), static_cast<int>(kPointModeCount) - 1);
		settings.PointDenoiserNonRR = kPointV2;
		settings.SunDenoiserNonRR = ValidDenoiser(read("SunDenoiserNonRR", defaults.SunDenoiserNonRR));
		if (settings.SunDenoiserNonRR == static_cast<int>(DenoiserMode::DLSSRR))
			settings.SunDenoiserNonRR = static_cast<int>(DenoiserMode::Penumbra);
		// (53b) PointBlueNoise, PointV2CleanHistory (50e), PointV2PreciseMatch (50g), PointV2ShortHistoryFill (50i, at the user's on) fixed:
		// their keys are ignored.
		// (50p) Fixed on / removed: PointV2FilteredClamp, PointBeamNoSoftCut, PointSteadySelection, PointMemorylessChoice, SigmaNearestCharacter,
		// SigmaThinBackFacing (always on); PointSteadyRange, PointStickySameSurface50n, PointKeepThroughTurns (gone). Their keys are ignored.
		// (50r) Fixed on: PointRemainderRay, CharactersKeepWhileRebuilding. Their keys are ignored.
		settings.PointRemainderMergeDistance = read("PointRemainderMergeDistance", defaults.PointRemainderMergeDistance);  // (50o)
		if (!std::isfinite(settings.PointRemainderMergeDistance))
			settings.PointRemainderMergeDistance = defaults.PointRemainderMergeDistance;
		settings.PointRemainderMergeDistance = std::clamp(settings.PointRemainderMergeDistance, 0.0f, RayTracingPointLights::kRemainderMergeMax);
		// (53b) PointRRWhiteNoise (50e), LoadFinish (49c) fixed on: their keys are ignored. (49b Hitch* keys: no longer read)
		settings.PointQuality = read("PointQuality", -1);
		settings.AOQuality = read("AOQuality", -1);
		// (47q) The sun's size left the tiers. Saved before 47q (no key): the cone the tier in effect had -- High / Ultra 0.5, Very Low -
		// Medium 0.27, Custom its CustomSunCone -- so the picture stays as it was.
		settings.CustomNpcFullDistance = read("CustomNpcFullDistance", defaults.CustomNpcFullDistance);
		// (48o) The confirmed fixes and speed-ups of 47n-48m (point-light noise fix and its parts, clean / kept shadow history,
		// smoother edges, curved ranking, close contact, beam range / smooth edges, stable light choice and its jitter fix, extra
		// slots, probe sharing, keep leaves moving and learn on any frame, start sun trace earlier, skip irrelevant updates, the
		// sun's uniform-tile fast path, the SSS tile mask, smooth blur width, keep buildings in the sun map, RTAO tight history and
		// filter only where traced) are fixed on; Spatial Static Chunks and Skip the Game's Shadow Maps (with Adaptive) fixed off.
		// Their keys (and 48l's PointNoiseFastHistory) are ignored and dropped on the next save.
		// (53f) RT reflections revived. 48k-53e forced the mode to 0 (Off) and wrote the loaded value back, so a saved 0 without
		// "ReflectionsModeChosen" was never the user's choice: it becomes Gap Fill (2) once; from then on the saved mode is the user's own.
		settings.ReflectionsModeChosen = read("ReflectionsModeChosen", false);
		settings.ReflectionsMode = std::clamp(read("ReflectionsMode", 2), 0, 4);  // (53k) 3 = Water Only; (53p) 4 = Mirrors (no migration)
		if (!settings.ReflectionsModeChosen && settings.ReflectionsMode == 0) {
			settings.ReflectionsMode = 2;
			logger::info("[RayTracing] RT Reflections: the saved Off dates from before 53f (forced since 48k): Gap Fill");
		}
		settings.ReflectionsModeChosen = true;
		settings.ReflectionsWater = read("ReflectionsWater", defaults.ReflectionsWater);
		settings.ReflectionsScreenFirst = read("ReflectionsScreenFirst", defaults.ReflectionsScreenFirst);
		settings.ReflectionsCharacters = read("ReflectionsCharacters", defaults.ReflectionsCharacters);
		settings.ReflectionsLeavesSeeThrough = read("ReflectionsLeavesSeeThrough", defaults.ReflectionsLeavesSeeThrough);
		settings.ReflectionsShowYourself = read("ReflectionsShowYourself", defaults.ReflectionsShowYourself);
		settings.ReflectionsWaterHalf = read("ReflectionsWaterHalf", defaults.ReflectionsWaterHalf);
		settings.ReflectionsBandResolve = read("ReflectionsBandResolve", defaults.ReflectionsBandResolve);
		settings.ReflectionsWaterFill = read("ReflectionsWaterFill", defaults.ReflectionsWaterFill);  // (53j)
		settings.ReflectionsWaterStrict = read("ReflectionsWaterStrict", defaults.ReflectionsWaterStrict);
		// (53h)
		settings.ReflectionsBrightnessFix = read("ReflectionsBrightnessFix", defaults.ReflectionsBrightnessFix);
		settings.ReflectionsOffscreenShadows = read("ReflectionsOffscreenShadows", defaults.ReflectionsOffscreenShadows);
		settings.ReflectionsAutoBrightness = read("ReflectionsAutoBrightness", defaults.ReflectionsAutoBrightness);
		settings.ReflectionsSmoothing = read("ReflectionsSmoothing", defaults.ReflectionsSmoothing);
		settings.ReflectionsFireflyClamp = read("ReflectionsFireflyClamp", defaults.ReflectionsFireflyClamp);
		settings.ReflectionsStableHitDistance = read("ReflectionsStableHitDistance", defaults.ReflectionsStableHitDistance);
		// (53k)
		settings.ReflectionsLampsNearest16 = read("ReflectionsLampsNearest16", defaults.ReflectionsLampsNearest16);
		settings.ReflectionsSkipScreenHits = read("ReflectionsSkipScreenHits", defaults.ReflectionsSkipScreenHits);
		settings.ReflectionsKeepMaterials = read("ReflectionsKeepMaterials", defaults.ReflectionsKeepMaterials);
		settings.ReflectionsOneFrameLate = read("ReflectionsOneFrameLate", defaults.ReflectionsOneFrameLate);
		settings.ReflectionsSpreadPhases = read("ReflectionsSpreadPhases", defaults.ReflectionsSpreadPhases);
		settings.ReflectionsAttrCap = read("ReflectionsAttrCap", defaults.ReflectionsAttrCap);
		settings.CharRefreshInPlace = read("CharRefreshInPlace", defaults.CharRefreshInPlace);
		settings.CharFaceSync = read("CharFaceSync", defaults.CharFaceSync);  // (54m)
		settings.CharTessHeads = read("CharTessHeads", defaults.CharTessHeads);  // (54n E)
		settings.CharFaceNormals = read("CharFaceNormals", defaults.CharFaceNormals);  // (54o E2b)
		settings.ReflectionsTraceMissed = read("ReflectionsTraceMissed", defaults.ReflectionsTraceMissed);
		settings.ReflectionsRoughLeavesSolid25 = read("ReflectionsRoughLeavesSolid25", defaults.ReflectionsRoughLeavesSolid25);
		settings.ReflectionsLampsSmoothOnly = read("ReflectionsLampsSmoothOnly", defaults.ReflectionsLampsSmoothOnly);
		settings.ReflectionsRoughLimit = std::clamp(read("ReflectionsRoughLimit", defaults.ReflectionsRoughLimit), 0.2f, 1.0f);
		settings.ReflectionsMaxDistance = std::clamp(read("ReflectionsMaxDistance", defaults.ReflectionsMaxDistance), 500.0f, 16384.0f);
		settings.ReflectionsWaterMaxDistance = std::clamp(read("ReflectionsWaterMaxDistance", defaults.ReflectionsWaterMaxDistance), 1000.0f, 32768.0f);
		settings.ReflectionsTerrain = read("ReflectionsTerrain", defaults.ReflectionsTerrain);
		// (53o) Shading Matches Screen, Use Remembered Screen Colour.
		settings.ReflectionsMatchScreen = read("ReflectionsMatchScreen", defaults.ReflectionsMatchScreen);
		settings.ReflectionsMatchPbr = read("ReflectionsMatchPbr", defaults.ReflectionsMatchPbr);
		settings.ReflectionsMatchAmbient = read("ReflectionsMatchAmbient", defaults.ReflectionsMatchAmbient);
		settings.ReflectionsMatchVertexColor = read("ReflectionsMatchVertexColor", defaults.ReflectionsMatchVertexColor);
		settings.ReflectionsMatchGlass = read("ReflectionsMatchGlass", defaults.ReflectionsMatchGlass);
		settings.ReflectionsMatchFoliage = read("ReflectionsMatchFoliage", defaults.ReflectionsMatchFoliage);
		settings.ReflectionsMatchCloud = read("ReflectionsMatchCloud", defaults.ReflectionsMatchCloud);
		settings.ReflectionsRememberColor = read("ReflectionsRememberColor", defaults.ReflectionsRememberColor);
		// (53p)
		settings.PointGiveToFires = read("PointGiveToFires", defaults.PointGiveToFires);
		settings.PointWindowFill = read("PointWindowFill", defaults.PointWindowFill);
		settings.PointWindowFillStrength = std::clamp(read("PointWindowFillStrength", defaults.PointWindowFillStrength), 0.0f, 1.0f);
		settings.PointWindowFillAfter = read("PointWindowFillAfter", defaults.PointWindowFillAfter);    // (53s)
		settings.PointWindowFillStrong = read("PointWindowFillStrong", defaults.PointWindowFillStrong);  // (53s)
		settings.PointOwnRtOnly = read("PointOwnRtOnly", defaults.PointOwnRtOnly);
		// (53r)
		settings.PointBodyBeam = read("PointBodyBeam", defaults.PointBodyBeam);
		settings.PointBodyLamp = read("PointBodyLamp", defaults.PointBodyLamp);
		settings.PointBeamOpening = read("PointBeamOpening", defaults.PointBeamOpening);  // (53am)
		// (53t)
		settings.PointBodySide = read("PointBodySide", defaults.PointBodySide);
		settings.PointBodySmooth = read("PointBodySmooth", defaults.PointBodySmooth);  // (53v) the 53t key PointBodyTerminator is ignored
		settings.PointBodyOnBody = read("PointBodyOnBody", defaults.PointBodyOnBody);
		settings.PointBodyNoBack = read("PointBodyNoBack", defaults.PointBodyNoBack);
		settings.PointDirectFillFollowLamp = read("PointDirectFillFollowLamp", defaults.PointDirectFillFollowLamp);  // (53ax) (53ay) new key, default on
		settings.PointBodyCloth = read("PointBodyCloth", defaults.PointBodyCloth);
		// (53w)
		settings.PointOwnRtNearby = read("PointOwnRtNearby", defaults.PointOwnRtNearby);
		settings.HairOwnRays = read("HairOwnRays", defaults.HairOwnRays);  // (53aj)
		settings.KeepCharactersInSunMap = read("KeepCharactersInSunMap", defaults.KeepCharactersInSunMap);
		settings.SssSkipRtCasters = read("SssSkipRtCasters", defaults.SssSkipRtCasters);  // (54n F) new key, default on
		// (A1) Direct-light occlusion owners drawn on the Ambient Occlusion and Sun Shadows pages (OcclusionOwners.h); new keys.
		{
			const OcclusionOwners::Settings ownerDefaults{};
			auto& owners = OcclusionOwners::settings;
			owners.AoRtOwnsDirect = read("A1AoRtOwnsDirect", ownerDefaults.AoRtOwnsDirect);
			owners.MicroShadows = read("A1MicroShadows", ownerDefaults.MicroShadows);
			owners.ForwardSunOwner = read("A1ForwardSunOwner", ownerDefaults.ForwardSunOwner);
			owners.ContactOnlyFollowsSkip = read("A1ContactOnlyFollowsSkip", ownerDefaults.ContactOnlyFollowsSkip);
		}
		settings.PointBodyClothMark = read("PointBodyClothMark", defaults.PointBodyClothMark);
		// (53ac) the shared Visibility rules
		settings.VisReferenceRules = read("VisReferenceRules", defaults.VisReferenceRules);
		settings.VisNoGate = read("VisNoGate", defaults.VisNoGate);
		settings.VisOwnTriSide = read("VisOwnTriSide", defaults.VisOwnTriSide);
		settings.VisHairCaster = read("VisHairCaster", defaults.VisHairCaster);
		settings.VisWaterTMin0 = read("VisWaterTMin0", defaults.VisWaterTMin0);
		settings.VisSunOwnBody = read("VisSunOwnBody", defaults.VisSunOwnBody);
		settings.VisSkipOverlays = read("VisSkipOverlays", defaults.VisSkipOverlays);
		// (53af)
		settings.VisHairOnCard = read("VisHairOnCard", defaults.VisHairOnCard);
		settings.VisHairOnly = read("VisHairOnly", defaults.VisHairOnly);
		settings.VisHairStochastic = read("VisHairStochastic", defaults.VisHairStochastic);
		settings.PointBodyMarkCheck = read("PointBodyMarkCheck", defaults.PointBodyMarkCheck);
		settings.VisNearRelease = read("VisNearRelease", defaults.VisNearRelease);  // (53ai)
		settings.VisShadingOffset = read("VisShadingOffset", defaults.VisShadingOffset);
		// (53al)
		settings.VisHairDensityOn = read("VisHairDensityOn", defaults.VisHairDensityOn);
		settings.VisHairDensity = std::clamp(read("VisHairDensity", defaults.VisHairDensity), 0.0f, 1.0f);
		settings.VisClothCoverage = read("VisClothCoverage", defaults.VisClothCoverage);
		settings.VisClothStrength = std::clamp(read("VisClothStrength", defaults.VisClothStrength), 0.0f, 1.0f);  // (53ax)
		settings.VisCoverageStochastic = read("VisCoverageStochastic", defaults.VisCoverageStochastic);
		settings.VisAy = read("VisAy", defaults.VisAy);  // (53ay)
		settings.VisAzBudget = read("VisAzBudget", defaults.VisAzBudget);  // (53az)
		settings.VisAzUnreadable = read("VisAzUnreadable", defaults.VisAzUnreadable);
		settings.VisAyProbeWindow = read("VisAyProbeWindow", defaults.VisAyProbeWindow);
		settings.VisAyExit = read("VisAyExit", defaults.VisAyExit);
		settings.VisAyThisFrame = read("VisAyThisFrame", defaults.VisAyThisFrame);
		settings.VisAySelfId = read("VisAySelfId", defaults.VisAySelfId);
		settings.VisAyHorizon = read("VisAyHorizon", defaults.VisAyHorizon);
		settings.VisOtherNoTMin = read("VisOtherNoTMin", defaults.VisOtherNoTMin);
		settings.CrashDiagnostics = read("CrashDiagnostics", defaults.CrashDiagnostics);  // (53af) E.
		settings.NewRuleRayStart = read("NewRuleRayStart", defaults.NewRuleRayStart);  // (R1 / R2)
		settings.NewRuleCharacterTable = read("NewRuleCharacterTable", defaults.NewRuleCharacterTable);
		settings.NewRuleAOOwnSheer = read("NewRuleAOOwnSheer", defaults.NewRuleAOOwnSheer);  // (fix54m)
		settings.NewRuleOwnSheet = read("NewRuleOwnSheet", defaults.NewRuleOwnSheet);
		settings.NewRuleTrustTriangle = read("NewRuleTrustTriangle", defaults.NewRuleTrustTriangle);
		settings.NewRuleSmoothWorld = read("NewRuleSmoothWorld", defaults.NewRuleSmoothWorld);  // (fix54m F4)
		settings.SkinReliefTolerance = std::clamp(read("SkinReliefTolerance", defaults.SkinReliefTolerance), 0.0f, Settings::kSkinReliefMax);  // (contract T)
		settings.DebugSoftTerminator = read("DebugSoftTerminator", defaults.DebugSoftTerminator);  // (contract S) the former key is not read
		settings.NewRuleOneStart = read("NewRuleOneStart", defaults.NewRuleOneStart);  // (A2)
		settings.NewRuleSunTransmit = read("NewRuleSunTransmit", defaults.NewRuleSunTransmit);  // (A2)
		settings.NewRuleSkinMarkNoSss = read("NewRuleSkinMarkNoSss", defaults.NewRuleSkinMarkNoSss);  // (A2)
		settings.NewRuleSkinNormalMap = read("NewRuleSkinNormalMap", defaults.NewRuleSkinNormalMap);  // (54p item 5)
		settings.NewRuleSkinNearFade = read("NewRuleSkinNearFade", defaults.NewRuleSkinNearFade);  // (V1 F2)
		settings.NewRuleHair = read("NewRuleHair", defaults.NewRuleHair);  // (R3 / R4)
		settings.NewRuleClothing = read("NewRuleClothing", defaults.NewRuleClothing);
		settings.NewRuleLightSelection = read("NewRuleLightSelection", defaults.NewRuleLightSelection);  // (R6 - R8)
		settings.NewRuleFoliage = read("NewRuleFoliage", defaults.NewRuleFoliage);
		settings.NewRuleFur = read("NewRuleFur", defaults.NewRuleFur);
		settings.NewRuleCharactersBeyond = read("NewRuleCharactersBeyond", defaults.NewRuleCharactersBeyond);
		settings.NewRuleFogThisFrame = read("NewRuleFogThisFrame", defaults.NewRuleFogThisFrame);
		settings.NewRuleWaterThisFrame = read("NewRuleWaterThisFrame", defaults.NewRuleWaterThisFrame);
		settings.SpeculativeLeafCoverage = read("SpeculativeLeafCoverage", defaults.SpeculativeLeafCoverage);
		settings.SpeculativeSplitRemainder = read("SpeculativeSplitRemainder", defaults.SpeculativeSplitRemainder);
		settings.NewRuleExtraRanksNoCrowd = read("NewRuleExtraRanksNoCrowd", defaults.NewRuleExtraRanksNoCrowd);
		settings.NewRuleR6MergedEmitters = read("NewRuleR6MergedEmitters", defaults.NewRuleR6MergedEmitters);  // (R6 fix 54m)
		settings.NewRuleR6ShadingWeights = read("NewRuleR6ShadingWeights", defaults.NewRuleR6ShadingWeights);
		settings.NewRuleR6FadeFloor = read("NewRuleR6FadeFloor", defaults.NewRuleR6FadeFloor);
		settings.NewRuleR6StableShared = read("NewRuleR6StableShared", defaults.NewRuleR6StableShared);
		settings.NewRuleR6SharedEstimate = read("NewRuleR6SharedEstimate", defaults.NewRuleR6SharedEstimate);
		settings.VisibilityRules = std::min(read("VisibilityRules", defaults.VisibilityRules), 1u);  // (S4) read by Lighting once at launch
		// (53q)
		settings.PointExtraSlots = read("PointExtraSlots", defaults.PointExtraSlots);
		// (S3.2) PointExtraTileSkip, PointV2FastPath, PointV2FastPlane, PointV2HistScale, PointV2StabSkip, PointV2Stab3x3, PointV2RemShared,
		// PointV2HalfWide, PointV2RegSweep, PointV2LiteFix, (C6) PointV2CountWork removed: their keys are ignored (s32-definitions S32.2).
		settings.PointV2TileClass = read("PointV2TileClass", defaults.PointV2TileClass);
		settings.PointV2Entry = read("PointV2Entry", defaults.PointV2Entry);
		settings.PointV2FixPerf = read("PointV2FixPerf", defaults.PointV2FixPerf);
		settings.PointV2AntiLag = read("PointV2AntiLag", defaults.PointV2AntiLag);  // (53an)
		settings.PointV2FollowOpening = read("PointV2FollowOpening", defaults.PointV2FollowOpening);  // (53ax)
		settings.PointV2RingFix = read("PointV2RingFix", defaults.PointV2RingFix);  // (53aw)
		settings.PointSteadyShadows = read("PointSteadyShadows", defaults.PointSteadyShadows);
		settings.PointShadowFade = read("PointShadowFade", defaults.PointShadowFade);
		settings.PointFadeNoFlash = read("PointFadeNoFlash", defaults.PointFadeNoFlash);  // (53s)
		settings.PointGiveSmooth = read("PointGiveSmooth", defaults.PointGiveSmooth);      // (53u)
		settings.PointJoinFade = read("PointJoinFade", defaults.PointJoinFade);            // (53u)
		settings.PointNoHardCut = read("PointNoHardCut", defaults.PointNoHardCut);
		// (S2.2 C7) PointMergeFar / PointMergeFarStrength / PointMergeFarVisible (Merge Far Lights, deleted) are no longer read: a saved value is ignored.
		settings.ReflectionsMirrorStart = std::clamp(read("ReflectionsMirrorStart", defaults.ReflectionsMirrorStart), 0.0f, 0.6f);
		settings.ReflectionsMirrorEnd = std::clamp(read("ReflectionsMirrorEnd", defaults.ReflectionsMirrorEnd), 0.02f, 0.8f);
		settings.ReflectionsMirrorScreenFirst = read("ReflectionsMirrorScreenFirst", defaults.ReflectionsMirrorScreenFirst);
		settings.ReflectionsWaterClean = read("ReflectionsWaterClean", defaults.ReflectionsWaterClean);
		settings.ReflectionsMatchLeafCopy = read("ReflectionsMatchLeafCopy", defaults.ReflectionsMatchLeafCopy);
		settings.ReflectionsMatchTreeVertex = read("ReflectionsMatchTreeVertex", defaults.ReflectionsMatchTreeVertex);
		settings.ReflectionsMatchLeafWrap = read("ReflectionsMatchLeafWrap", defaults.ReflectionsMatchLeafWrap);
		settings.ReflectionsMatchCharNormal = read("ReflectionsMatchCharNormal", defaults.ReflectionsMatchCharNormal);
		settings.ReflectionsMatchSunLeaves = read("ReflectionsMatchSunLeaves", defaults.ReflectionsMatchSunLeaves);
		settings.ReflectionsMatchSnow = read("ReflectionsMatchSnow", defaults.ReflectionsMatchSnow);
		settings.ReflectionsMatchWetBanks = read("ReflectionsMatchWetBanks", defaults.ReflectionsMatchWetBanks);
		settings.ReflectionsMatchEmission = read("ReflectionsMatchEmission", defaults.ReflectionsMatchEmission);
		settings.ReflectionsMatchNearStats = read("ReflectionsMatchNearStats", defaults.ReflectionsMatchNearStats);
		settings.ReflectionsAttrGrow = read("ReflectionsAttrGrow", defaults.ReflectionsAttrGrow);
		// (48d)
		settings.ReflectionsRoughStart = std::clamp(read("ReflectionsRoughStart", defaults.ReflectionsRoughStart), 0.0f, 0.95f);
		settings.ReflectionsRoughEnd = std::clamp(read("ReflectionsRoughEnd", defaults.ReflectionsRoughEnd), 0.05f, 1.0f);
		settings.ReflectionsFullRange = read("ReflectionsFullRange", defaults.ReflectionsFullRange);
		settings.ReflectionsBeyondSSR = read("ReflectionsBeyondSSR", defaults.ReflectionsBeyondSSR);
		settings.ReflectionsRoughSolid = read("ReflectionsRoughSolid", defaults.ReflectionsRoughSolid);
		settings.ReflectionsBestCandidate = read("ReflectionsBestCandidate", defaults.ReflectionsBestCandidate);
		settings.ReflectionsLobeCheck = read("ReflectionsLobeCheck", defaults.ReflectionsLobeCheck);
		settings.ReflectionsCubemapMatch = read("ReflectionsCubemapMatch", defaults.ReflectionsCubemapMatch);
		settings.ReflectionsHitDistance = read("ReflectionsHitDistance", defaults.ReflectionsHitDistance);
		settings.ReflectionsLoadingPrep = read("ReflectionsLoadingPrep", defaults.ReflectionsLoadingPrep);  // (48e)
		settings.ReflectionsCubemapWarmUp = read("ReflectionsCubemapWarmUp", defaults.ReflectionsCubemapWarmUp);
		settings.ReflectionsMaterials = read("ReflectionsMaterials", defaults.ReflectionsMaterials);  // (48f)
		settings.ReflectionsOffscreenColor = std::clamp(read("ReflectionsOffscreenColor", defaults.ReflectionsOffscreenColor), 0, 1);  // (48g)
		settings.ReflectionsOffscreenBrightness = std::clamp(read("ReflectionsOffscreenBrightness", defaults.ReflectionsOffscreenBrightness), 0.25f, 4.0f);
		settings.ReflectionsSunRay = read("ReflectionsSunRay", defaults.ReflectionsSunRay);
		settings.ReflectionsShadeLights = read("ReflectionsShadeLights", defaults.ReflectionsShadeLights);
		settings.ReflectionsCharacterMaterials = read("ReflectionsCharacterMaterials", defaults.ReflectionsCharacterMaterials);
		settings.ReflectionsShadeGlow = read("ReflectionsShadeGlow", defaults.ReflectionsShadeGlow);  // (48h)
		settings.ReflectionsPreferBrightCubemap = read("ReflectionsPreferBrightCubemap", defaults.ReflectionsPreferBrightCubemap);
		// (48i) The reflection Quality preset. Loading never changes a value: a saved preset whose values no longer match, or no key
		// (saved before 48i), shows the preset the values match, else Custom.
		{
			const ReflectionPresetValues live = CurrentReflectionValues();
			ReflectionPresetValues custom = live;
			if (const auto it = o_json.find("ReflectionsCustom"); it != o_json.end() && it->is_object()) {
				const json& c = *it;
				const auto field = [&c](const char* a_key, auto a_default) {
					const auto f = c.find(a_key);
					if (f == c.end())
						return a_default;
					try {
						return f->template get<decltype(a_default)>();
					} catch (const std::exception&) {
						return a_default;
					}
				};
				custom.terrain = field("Terrain", live.terrain);
				custom.fullRange = field("FullRange", live.fullRange);
				custom.roughStart = std::clamp(field("RoughStart", live.roughStart), 0.0f, 0.95f);
				custom.roughEnd = std::clamp(field("RoughEnd", live.roughEnd), 0.05f, 1.0f);
				custom.beyondSSR = field("BeyondSSR", live.beyondSSR);
				custom.roughSolid = field("RoughSolid", live.roughSolid);
				custom.materials = field("Materials", live.materials);
				custom.characters = field("CharacterMaterials", live.characters);
				custom.offscreenColor = std::clamp(field("OffscreenColor", live.offscreenColor), 0, 1);
				custom.sunRay = field("SunRay", live.sunRay);
				custom.lamps = field("ShadeLights", live.lamps);
				custom.glow = field("ShadeGlow", live.glow);
				custom.preferBright = field("PreferBrightCubemap", live.preferBright);
			}
			const int saved = read("ReflectionsQuality", -1);
			const int matched = MatchReflectionPreset();
			if (saved == kReflectionCustom)
				settings.ReflectionsQuality = kReflectionCustom;
			else if (saved >= 0 && saved < kReflectionCustom)
				settings.ReflectionsQuality = matched == saved ? saved : kReflectionCustom;
			else
				settings.ReflectionsQuality = matched;
			// In Custom the Custom values are the live ones.
			settings.ReflectionsCustom = settings.ReflectionsQuality == kReflectionCustom ? live : custom;
			if (saved != settings.ReflectionsQuality)
				logger::info("[RayTracing] RT reflections quality (48i): {} ({}; values unchanged)", kReflectionQualityNames[settings.ReflectionsQuality],
					saved < 0 ? "no saved preset: the one the saved values match" : "the saved preset's values did not match the saved values");
		}
		const float sunSize = read("SunSize", -1.0f);
		if (sunSize >= 0.0f) {
			settings.SunSize = sunSize;
		} else {
			const int level = std::clamp(read("QualityLevel", static_cast<int>(Quality::Medium)), 0, static_cast<int>(Quality::Count) - 1);
			if (level == static_cast<int>(Quality::Custom))
				settings.SunSize = read("CustomSunCone", kSunSizeDefault);
			else
				settings.SunSize = level >= static_cast<int>(Quality::High) ? 0.5f : kSunSizeDefault;
			logger::info("[RayTracing] Shadow Edge Softness (sun size, 47q): {:.2f} degrees (the sun quality's cone until 47p)", settings.SunSize);
		}
	}
	// (47m) (47x) The Skip the Game's Shadow Maps migrations (versions 7, 8) are moot: (48o) it is fixed off.
	if (settings.Denoiser == 1)
		logger::info("[RayTracing] Denoiser Temporal was removed: Penumbra");
	settings.Denoiser = ValidDenoiser(settings.Denoiser);
	// (53ad) The sun and point-light denoisers follow the global RR route (Upscaling's Ray Reconstruction) once on the next frame / menu
	// draw (SyncRRRoute), replacing 50b's "a saved RR on either page loads as RR on both".
	rrSeenEpoch = RRRoute::kNeverSeen;
	settings.SettingsVersion = Settings{}.SettingsVersion;
	settings.QualityLevel = std::clamp(settings.QualityLevel, 0, static_cast<int>(Quality::Count) - 1);
	settings.CustomBaseRays = std::clamp(settings.CustomBaseRays, 1, 4);
	settings.CustomExtraRays = std::clamp(settings.CustomExtraRays, 0, 8);
	settings.SunSize = std::isfinite(settings.SunSize) ? std::clamp(settings.SunSize, kSunSizeMin, kSunSizeMax) : kSunSizeDefault;  // (47q)
	settings.CustomNpcFullDistance = std::isfinite(settings.CustomNpcFullDistance) ? std::clamp(settings.CustomNpcFullDistance, 0.0f, 8192.0f) : 3150.0f;
	settings.AOBroadRate = std::clamp(settings.AOBroadRate, 0, 2);
	settings.CustomFalloffStart = std::isfinite(settings.CustomFalloffStart) ? std::clamp(settings.CustomFalloffStart, 0.0f, 32768.0f) : 4096.0f;
	settings.CustomFalloffEnd = std::isfinite(settings.CustomFalloffEnd) ? std::clamp(settings.CustomFalloffEnd, 0.0f, 65536.0f) : 12288.0f;
	settings.CustomFarQuality = std::clamp(settings.CustomFarQuality, 0, 2);
	settings.CustomTraceResolution = std::clamp(settings.CustomTraceResolution, 0, 2);
	settings.CustomNpcQuality = std::clamp(settings.CustomNpcQuality, 0, 1);
	settings.CustomDenoiseRadius = std::isfinite(settings.CustomDenoiseRadius) ? std::clamp(settings.CustomDenoiseRadius, 2.0f, 32.0f) : 16.0f;
	settings.CustomDenoiseTaps = std::clamp(settings.CustomDenoiseTaps, 1, 8);
	settings.CustomDenoiseClamp = std::isfinite(settings.CustomDenoiseClamp) ? std::clamp(settings.CustomDenoiseClamp, 0.5f, 4.0f) : 1.5f;
	settings.CustomHistory = std::clamp(settings.CustomHistory, 1, 32);
	settings.CustomFarDenoiseScale = std::isfinite(settings.CustomFarDenoiseScale) ? std::clamp(settings.CustomFarDenoiseScale, 0.0f, 1.0f) : 0.75f;
	settings.SigmaStabilizedFrames = std::clamp(settings.SigmaStabilizedFrames, 0, 5);
	settings.Foliage = std::clamp(settings.Foliage, 0, 2);
	// (50b) Trees and Foliage are one "Trees and Plants" choice: leaves traced without their trunks is no longer offered. Such a saved pair
	// (not the defaults, Trees false with Foliage 0) loads with the trunks traced as well (one log line); every other pair is a choice.
	if (!settings.Trees && settings.Foliage != 0) {
		settings.Trees = true;
		logger::info("[RayTracing] Trees and Plants (50b): leaves were traced without their trunks; the trunks are traced too now");
	}
	settings.RtContactScale = std::isfinite(settings.RtContactScale) ? std::clamp(settings.RtContactScale, 0.0f, 32.0f) : 8.0f;
	// (46b)
	settings.PointLightsPerPixel = ValidPointK(settings.PointLightsPerPixel);
	settings.PointLightsMaxSources = std::clamp(settings.PointLightsMaxSources, 8, static_cast<int>(RayTracingPointLights::kMaxSources));
	settings.PointLightsDistance = std::isfinite(settings.PointLightsDistance) ? std::clamp(settings.PointLightsDistance, 512.0f, 8192.0f) : 4000.0f;
	settings.PointLightsSize = std::isfinite(settings.PointLightsSize) ? std::clamp(settings.PointLightsSize, 0.0f, 32.0f) : 6.0f;
	// (46f)
	settings.AOMode = std::clamp(settings.AOMode, 0, static_cast<int>(AOModeKind::Count) - 1);
	settings.AORayLength = std::isfinite(settings.AORayLength) ? std::clamp(settings.AORayLength, kAORayLengthMin, kAORayLengthMax) : 100.0f;
	settings.AOStrength = std::isfinite(settings.AOStrength) ? std::clamp(settings.AOStrength, 0.0f, 2.0f) : 1.0f;
	settings.AODistance = std::isfinite(settings.AODistance) ? std::clamp(settings.AODistance, 1000.0f, 8192.0f) : 4000.0f;
	settings.AOModeInterior = std::clamp(settings.AOModeInterior, 0, static_cast<int>(AOModeKind::Count) - 1);  // (46h)
	// (46t)
	settings.AODetailStrength = std::isfinite(settings.AODetailStrength) ? std::clamp(settings.AODetailStrength, 0.0f, 2.0f) : 1.0f;
	settings.AODetailLength = std::isfinite(settings.AODetailLength) ? std::clamp(settings.AODetailLength, kAODetailLengthMin, kAODetailLengthMax) : 20.0f;
	settings.AODetailRays = std::clamp(settings.AODetailRays, 1, kAODetailRaysMax);
	settings.AOAlphaBudget = std::clamp(settings.AOAlphaBudget, 0, 2);
	// (46k)
	settings.LoadingPumpMs = std::isfinite(settings.LoadingPumpMs) ? std::clamp(settings.LoadingPumpMs, 2.0f, 32.0f) : 8.0f;
	settings.BlackWindowMs = std::isfinite(settings.BlackWindowMs) ? std::clamp(settings.BlackWindowMs, 0.0f, 2000.0f) : 200.0f;
	settings.CellEventMs = std::isfinite(settings.CellEventMs) ? std::clamp(settings.CellEventMs, 2.0f, 50.0f) : 12.0f;  // (46n)
	settings.PointLightsBeamSoftness = std::isfinite(settings.PointLightsBeamSoftness) ? std::clamp(settings.PointLightsBeamSoftness, 0.0f, 3.0f) : 0.5f;  // (46o)
	settings.PointLightsPerPixelInterior = ValidPointK(settings.PointLightsPerPixelInterior);
	// (47n) Point-light / RTAO tiers. Saved before 47n (no key): the tier whose values equal the saved ones, else Custom (the saved values
	// are Custom's): nothing changes on screen.
	if (settings.PointQuality < 0 || settings.PointQuality > kTierCustom) {
		settings.PointQuality = kTierCustom;
		for (int t = 0; t < kTierCustom; ++t) {
			const auto& tier = kPointTiers[t];
			// (48a) The tiers' indoor K before 48a (1 / 2 / 3 / 4) still identify a tier saved without the key; it then takes the new table.
			constexpr int kLegacyInterior[4] = { 1, 2, 3, 4 };
			const bool interiorMatches = settings.PointLightsPerPixelInterior == tier.kInterior || settings.PointLightsPerPixelInterior == kLegacyInterior[t];
			// (53aa) High's cap before 53aa (48) still identifies High.
			const bool sourcesMatch = settings.PointLightsMaxSources == tier.maxSources || (t == 2 && settings.PointLightsMaxSources == 48);
			if (settings.PointLightsPerPixel == tier.k && interiorMatches && sourcesMatch &&
				std::abs(settings.PointLightsDistance - tier.distance) < 0.5f && settings.PointLightsAlphaOutdoors == tier.alphaOutdoors) {
				settings.PointQuality = t;
				break;
			}
		}
		logger::info("[RayTracing] Point-light shadows quality (47n): {} (from the saved values)", kTierNames[settings.PointQuality + 1]);
	}
	if (settings.AOQuality < 0 || settings.AOQuality > kTierCustom) {
		settings.AOQuality = kTierCustom;
		for (int t = 0; t < kTierCustom; ++t) {
			const auto& tier = kAOTiers[t];
			if (settings.AODetailRays == tier.detailRays && std::abs(settings.AODistance - tier.distance) < 0.5f && settings.AOBroadRate == tier.broadRate &&
				settings.AOFullResFilter == tier.fullResFilter && settings.AOTemporalV2 == tier.temporalV2 && settings.AOSmoothNormals == tier.smoothNormals) {
				settings.AOQuality = t;
				break;
			}
		}
		logger::info("[RayTracing] RTAO quality (47n): {} (from the saved values)", kTierNames[settings.AOQuality + 1]);
	}
	// (S4) The first load latches "Visibility Rules" for this session (Lighting's VISIBILITY_CONTRACT; later loads change only the saved value).
	(void)VisibilityContractCompiled();
}

void RayTracing::SaveSettings(json& o_json)
{
	o_json = settings;
	// (46n) Outside the macro (it takes at most 64 members).
	o_json["CellEventMs"] = settings.CellEventMs;
	o_json["PointLightsBeamSoftness"] = settings.PointLightsBeamSoftness;  // (46o)
	// (53b) PointLightsFlameless / PointLightsMeshless: fixed at Soft, not written.
	o_json["AODetailStrength"] = settings.AODetailStrength;  // (46t)
	o_json["AODetailLength"] = settings.AODetailLength;
	o_json["AODetailRays"] = settings.AODetailRays;
	o_json["AOFullResFilter"] = settings.AOFullResFilter;
	o_json["AOAlphaBudget"] = settings.AOAlphaBudget;
	o_json["AOBroadRate"] = settings.AOBroadRate;  // (47q) replaces AOHalfResFar
	o_json["SunSize"] = settings.SunSize;          // (47q)
	o_json["CustomNpcFullDistance"] = settings.CustomNpcFullDistance;
	o_json["ReflectionsMode"] = settings.ReflectionsMode;  // (53f) the user's again (48k-53e wrote the loaded value back)
	o_json["ReflectionsModeChosen"] = true;
	o_json["ReflectionsWater"] = settings.ReflectionsWater;
	o_json["ReflectionsScreenFirst"] = settings.ReflectionsScreenFirst;
	o_json["ReflectionsCharacters"] = settings.ReflectionsCharacters;
	o_json["ReflectionsLeavesSeeThrough"] = settings.ReflectionsLeavesSeeThrough;
	o_json["ReflectionsShowYourself"] = settings.ReflectionsShowYourself;
	o_json["ReflectionsWaterHalf"] = settings.ReflectionsWaterHalf;
	o_json["ReflectionsBandResolve"] = settings.ReflectionsBandResolve;
	o_json["ReflectionsWaterFill"] = settings.ReflectionsWaterFill;  // (53j)
	o_json["ReflectionsWaterStrict"] = settings.ReflectionsWaterStrict;
	o_json["ReflectionsBrightnessFix"] = settings.ReflectionsBrightnessFix;  // (53h)
	o_json["ReflectionsOffscreenShadows"] = settings.ReflectionsOffscreenShadows;
	o_json["ReflectionsAutoBrightness"] = settings.ReflectionsAutoBrightness;
	o_json["ReflectionsSmoothing"] = settings.ReflectionsSmoothing;
	o_json["ReflectionsFireflyClamp"] = settings.ReflectionsFireflyClamp;
	o_json["ReflectionsStableHitDistance"] = settings.ReflectionsStableHitDistance;
	o_json["ReflectionsLampsNearest16"] = settings.ReflectionsLampsNearest16;  // (53k)
	o_json["ReflectionsSkipScreenHits"] = settings.ReflectionsSkipScreenHits;
	o_json["ReflectionsKeepMaterials"] = settings.ReflectionsKeepMaterials;
	o_json["ReflectionsOneFrameLate"] = settings.ReflectionsOneFrameLate;
	o_json["ReflectionsSpreadPhases"] = settings.ReflectionsSpreadPhases;
	o_json["ReflectionsAttrCap"] = settings.ReflectionsAttrCap;
	o_json["CharRefreshInPlace"] = settings.CharRefreshInPlace;
	o_json["CharFaceSync"] = settings.CharFaceSync;  // (54m)
	o_json["CharTessHeads"] = settings.CharTessHeads;  // (54n E)
	o_json["CharFaceNormals"] = settings.CharFaceNormals;  // (54o E2b)
	o_json["ReflectionsTraceMissed"] = settings.ReflectionsTraceMissed;
	o_json["ReflectionsRoughLeavesSolid25"] = settings.ReflectionsRoughLeavesSolid25;
	o_json["ReflectionsLampsSmoothOnly"] = settings.ReflectionsLampsSmoothOnly;
	o_json["ReflectionsRoughLimit"] = settings.ReflectionsRoughLimit;
	o_json["ReflectionsMaxDistance"] = settings.ReflectionsMaxDistance;
	o_json["ReflectionsWaterMaxDistance"] = settings.ReflectionsWaterMaxDistance;
	o_json["ReflectionsMatchScreen"] = settings.ReflectionsMatchScreen;  // (53o)
	o_json["ReflectionsMatchPbr"] = settings.ReflectionsMatchPbr;
	o_json["ReflectionsMatchAmbient"] = settings.ReflectionsMatchAmbient;
	o_json["ReflectionsMatchVertexColor"] = settings.ReflectionsMatchVertexColor;
	o_json["ReflectionsMatchGlass"] = settings.ReflectionsMatchGlass;
	o_json["ReflectionsMatchFoliage"] = settings.ReflectionsMatchFoliage;
	o_json["ReflectionsMatchCloud"] = settings.ReflectionsMatchCloud;
	o_json["ReflectionsRememberColor"] = settings.ReflectionsRememberColor;
	o_json["PointGiveToFires"] = settings.PointGiveToFires;  // (53p)
	o_json["PointWindowFill"] = settings.PointWindowFill;
	o_json["PointWindowFillStrength"] = settings.PointWindowFillStrength;
	o_json["PointWindowFillAfter"] = settings.PointWindowFillAfter;    // (53s)
	o_json["PointWindowFillStrong"] = settings.PointWindowFillStrong;  // (53s)
	o_json["PointOwnRtOnly"] = settings.PointOwnRtOnly;
	o_json["PointBodyBeam"] = settings.PointBodyBeam;  // (53r)
	o_json["PointBodyLamp"] = settings.PointBodyLamp;
	o_json["PointBeamOpening"] = settings.PointBeamOpening;  // (53am)
	o_json["PointBodySide"] = settings.PointBodySide;  // (53t)
	o_json["PointBodySmooth"] = settings.PointBodySmooth;  // (53v)
	o_json["PointBodyOnBody"] = settings.PointBodyOnBody;
	o_json["PointBodyNoBack"] = settings.PointBodyNoBack;
	o_json["PointDirectFillFollowLamp"] = settings.PointDirectFillFollowLamp;  // (53ax) (53ay)
	o_json["PointBodyCloth"] = settings.PointBodyCloth;
	o_json["PointOwnRtNearby"] = settings.PointOwnRtNearby;  // (53w)
	o_json["HairOwnRays"] = settings.HairOwnRays;  // (53aj)
	o_json["KeepCharactersInSunMap"] = settings.KeepCharactersInSunMap;
	o_json["SssSkipRtCasters"] = settings.SssSkipRtCasters;  // (54n F)
	o_json["A1AoRtOwnsDirect"] = OcclusionOwners::settings.AoRtOwnsDirect;  // (A1)
	o_json["A1MicroShadows"] = OcclusionOwners::settings.MicroShadows;
	o_json["A1ForwardSunOwner"] = OcclusionOwners::settings.ForwardSunOwner;
	o_json["A1ContactOnlyFollowsSkip"] = OcclusionOwners::settings.ContactOnlyFollowsSkip;
	o_json["PointBodyClothMark"] = settings.PointBodyClothMark;
	o_json["VisReferenceRules"] = settings.VisReferenceRules;  // (53ac)
	o_json["VisNoGate"] = settings.VisNoGate;
	o_json["VisOwnTriSide"] = settings.VisOwnTriSide;
	o_json["VisHairCaster"] = settings.VisHairCaster;
	o_json["VisWaterTMin0"] = settings.VisWaterTMin0;
	o_json["VisSunOwnBody"] = settings.VisSunOwnBody;
	o_json["VisSkipOverlays"] = settings.VisSkipOverlays;
	o_json["VisHairOnCard"] = settings.VisHairOnCard;  // (53af)
	o_json["VisHairOnly"] = settings.VisHairOnly;
	o_json["VisHairStochastic"] = settings.VisHairStochastic;
	o_json["PointBodyMarkCheck"] = settings.PointBodyMarkCheck;
	o_json["VisNearRelease"] = settings.VisNearRelease;  // (53ai)
	o_json["VisShadingOffset"] = settings.VisShadingOffset;
	o_json["VisHairDensityOn"] = settings.VisHairDensityOn;  // (53al)
	o_json["VisHairDensity"] = settings.VisHairDensity;
	o_json["VisClothCoverage"] = settings.VisClothCoverage;
	o_json["VisClothStrength"] = settings.VisClothStrength;  // (53ax)
	o_json["VisCoverageStochastic"] = settings.VisCoverageStochastic;
	o_json["VisAy"] = settings.VisAy;  // (53ay)
	o_json["VisAzBudget"] = settings.VisAzBudget;  // (53az)
	o_json["VisAzUnreadable"] = settings.VisAzUnreadable;
	o_json["VisAyProbeWindow"] = settings.VisAyProbeWindow;
	o_json["VisAyExit"] = settings.VisAyExit;
	o_json["VisAyThisFrame"] = settings.VisAyThisFrame;
	o_json["VisAySelfId"] = settings.VisAySelfId;
	o_json["VisAyHorizon"] = settings.VisAyHorizon;
	o_json["VisOtherNoTMin"] = settings.VisOtherNoTMin;
	o_json["CrashDiagnostics"] = settings.CrashDiagnostics;  // (53af) E.
	o_json["VisibilityRules"] = settings.VisibilityRules;  // (S4)
	o_json["NewRuleRayStart"] = settings.NewRuleRayStart;  // (R1 / R2)
	o_json["NewRuleCharacterTable"] = settings.NewRuleCharacterTable;
	o_json["NewRuleAOOwnSheer"] = settings.NewRuleAOOwnSheer;  // (fix54m)
	o_json["NewRuleOwnSheet"] = settings.NewRuleOwnSheet;
	o_json["NewRuleTrustTriangle"] = settings.NewRuleTrustTriangle;
	o_json["NewRuleSmoothWorld"] = settings.NewRuleSmoothWorld;  // (fix54m F4)
	o_json["SkinReliefTolerance"] = settings.SkinReliefTolerance;  // (contract T)
	o_json["DebugSoftTerminator"] = settings.DebugSoftTerminator;  // (contract S)
	o_json["NewRuleOneStart"] = settings.NewRuleOneStart;  // (A2)
	o_json["NewRuleSunTransmit"] = settings.NewRuleSunTransmit;  // (A2)
	o_json["NewRuleSkinMarkNoSss"] = settings.NewRuleSkinMarkNoSss;  // (A2)
	o_json["NewRuleSkinNormalMap"] = settings.NewRuleSkinNormalMap;  // (54p item 5)
	o_json["NewRuleSkinNearFade"] = settings.NewRuleSkinNearFade;  // (V1 F2)
	o_json["NewRuleHair"] = settings.NewRuleHair;  // (R3 / R4)
	o_json["NewRuleClothing"] = settings.NewRuleClothing;
	o_json["NewRuleLightSelection"] = settings.NewRuleLightSelection;  // (R6 - R8)
	o_json["NewRuleFoliage"] = settings.NewRuleFoliage;
	o_json["NewRuleFur"] = settings.NewRuleFur;
	o_json["NewRuleCharactersBeyond"] = settings.NewRuleCharactersBeyond;
	o_json["NewRuleFogThisFrame"] = settings.NewRuleFogThisFrame;
	o_json["NewRuleWaterThisFrame"] = settings.NewRuleWaterThisFrame;
	o_json["SpeculativeLeafCoverage"] = settings.SpeculativeLeafCoverage;
	o_json["SpeculativeSplitRemainder"] = settings.SpeculativeSplitRemainder;
	o_json["NewRuleExtraRanksNoCrowd"] = settings.NewRuleExtraRanksNoCrowd;
	o_json["NewRuleR6MergedEmitters"] = settings.NewRuleR6MergedEmitters;  // (R6 fix 54m)
	o_json["NewRuleR6ShadingWeights"] = settings.NewRuleR6ShadingWeights;
	o_json["NewRuleR6FadeFloor"] = settings.NewRuleR6FadeFloor;
	o_json["NewRuleR6StableShared"] = settings.NewRuleR6StableShared;
	o_json["NewRuleR6SharedEstimate"] = settings.NewRuleR6SharedEstimate;
	o_json["PointExtraSlots"] = settings.PointExtraSlots;  // (53q)
	o_json["PointV2TileClass"] = settings.PointV2TileClass;
	o_json["PointV2Entry"] = settings.PointV2Entry;
	o_json["PointV2FixPerf"] = settings.PointV2FixPerf;
	o_json["PointV2AntiLag"] = settings.PointV2AntiLag;  // (53an)
	o_json["PointV2FollowOpening"] = settings.PointV2FollowOpening;  // (53ax)
	o_json["PointV2RingFix"] = settings.PointV2RingFix;  // (53aw)
	o_json["PointSteadyShadows"] = settings.PointSteadyShadows;
	o_json["PointShadowFade"] = settings.PointShadowFade;
	o_json["PointFadeNoFlash"] = settings.PointFadeNoFlash;  // (53s)
	o_json["PointGiveSmooth"] = settings.PointGiveSmooth;    // (53u)
	o_json["PointJoinFade"] = settings.PointJoinFade;        // (53u)
	o_json["PointNoHardCut"] = settings.PointNoHardCut;
	o_json["ReflectionsMirrorStart"] = settings.ReflectionsMirrorStart;
	o_json["ReflectionsMirrorEnd"] = settings.ReflectionsMirrorEnd;
	o_json["ReflectionsMirrorScreenFirst"] = settings.ReflectionsMirrorScreenFirst;
	o_json["ReflectionsWaterClean"] = settings.ReflectionsWaterClean;
	o_json["ReflectionsMatchLeafCopy"] = settings.ReflectionsMatchLeafCopy;
	o_json["ReflectionsMatchTreeVertex"] = settings.ReflectionsMatchTreeVertex;
	o_json["ReflectionsMatchLeafWrap"] = settings.ReflectionsMatchLeafWrap;
	o_json["ReflectionsMatchCharNormal"] = settings.ReflectionsMatchCharNormal;
	o_json["ReflectionsMatchSunLeaves"] = settings.ReflectionsMatchSunLeaves;
	o_json["ReflectionsMatchSnow"] = settings.ReflectionsMatchSnow;
	o_json["ReflectionsMatchWetBanks"] = settings.ReflectionsMatchWetBanks;
	o_json["ReflectionsMatchEmission"] = settings.ReflectionsMatchEmission;
	o_json["ReflectionsMatchNearStats"] = settings.ReflectionsMatchNearStats;
	o_json["ReflectionsAttrGrow"] = settings.ReflectionsAttrGrow;
	o_json["ReflectionsTerrain"] = settings.ReflectionsTerrain;
	o_json["ReflectionsRoughStart"] = settings.ReflectionsRoughStart;  // (48d)
	o_json["ReflectionsRoughEnd"] = settings.ReflectionsRoughEnd;
	o_json["ReflectionsFullRange"] = settings.ReflectionsFullRange;
	o_json["ReflectionsBeyondSSR"] = settings.ReflectionsBeyondSSR;
	o_json["ReflectionsRoughSolid"] = settings.ReflectionsRoughSolid;
	o_json["ReflectionsBestCandidate"] = settings.ReflectionsBestCandidate;
	o_json["ReflectionsLobeCheck"] = settings.ReflectionsLobeCheck;
	o_json["ReflectionsCubemapMatch"] = settings.ReflectionsCubemapMatch;
	o_json["ReflectionsHitDistance"] = settings.ReflectionsHitDistance;
	o_json["ReflectionsLoadingPrep"] = settings.ReflectionsLoadingPrep;  // (48e)
	o_json["ReflectionsCubemapWarmUp"] = settings.ReflectionsCubemapWarmUp;
	o_json["ReflectionsMaterials"] = settings.ReflectionsMaterials;  // (48f)
	o_json["ReflectionsOffscreenColor"] = settings.ReflectionsOffscreenColor;  // (48g)
	o_json["ReflectionsOffscreenBrightness"] = settings.ReflectionsOffscreenBrightness;
	o_json["ReflectionsSunRay"] = settings.ReflectionsSunRay;
	o_json["ReflectionsShadeLights"] = settings.ReflectionsShadeLights;
	o_json["ReflectionsCharacterMaterials"] = settings.ReflectionsCharacterMaterials;
	o_json["ReflectionsShadeGlow"] = settings.ReflectionsShadeGlow;  // (48h)
	o_json["ReflectionsPreferBrightCubemap"] = settings.ReflectionsPreferBrightCubemap;
	o_json["ReflectionsQuality"] = settings.ReflectionsQuality;  // (48i)
	{
		const ReflectionPresetValues c = settings.ReflectionsQuality == kReflectionCustom ? CurrentReflectionValues() : settings.ReflectionsCustom;
		o_json["ReflectionsCustom"] = { { "Terrain", c.terrain }, { "FullRange", c.fullRange }, { "RoughStart", c.roughStart }, { "RoughEnd", c.roughEnd },
			{ "BeyondSSR", c.beyondSSR }, { "RoughSolid", c.roughSolid }, { "Materials", c.materials }, { "CharacterMaterials", c.characters },
			{ "OffscreenColor", c.offscreenColor }, { "SunRay", c.sunRay }, { "ShadeLights", c.lamps }, { "ShadeGlow", c.glow },
			{ "PreferBrightCubemap", c.preferBright } };
	}
	o_json["AOSmoothNormals"] = settings.AOSmoothNormals;  // (47j)
	o_json["AOTemporalV2"] = settings.AOTemporalV2;  // (47l)
	// (50r) AOCheckerboardResolve, AONoiseOnTracedGrid: fixed on, not written.
	o_json["FoliageSway"] = settings.FoliageSway;  // (47l)
	o_json["SunShadows"] = settings.SunShadows;  // (47n)
	o_json["PointQuality"] = settings.PointQuality;
	o_json["AOQuality"] = settings.AOQuality;
	o_json["AOSpecOcc"] = settings.AOSpecOcc;  // (49a)
	o_json["AOSpecOccStrength"] = settings.AOSpecOccStrength;
	o_json["AOSteadyDetail"] = settings.AOSteadyDetail;  // (53c)
	o_json["AOSteadyOwnBody"] = settings.AOSteadyOwnBody;
	o_json["AOSteadyNearHits"] = settings.AOSteadyNearHits;
	o_json["ParticlesRTShadows"] = settings.ParticlesRTShadows;  // (49b)
	o_json["PointDenoiser"] = settings.PointDenoiser;  // (50b)
	o_json["PointDenoiserNonRR"] = settings.PointDenoiserNonRR;
	o_json["SunDenoiserNonRR"] = settings.SunDenoiserNonRR;
	o_json["PointRemainderMergeDistance"] = settings.PointRemainderMergeDistance;  // (50o)
	// (50r) PointRemainderRay, CharactersKeepWhileRebuilding: fixed on, not written. (53b) Likewise ParticlesSmoothSheets, PointBlueNoise,
	// PointV2CleanHistory, PointV2PreciseMatch, PointV2ShortHistoryFill, PointRRWhiteNoise, LoadFinish, PointLightsWindowBeams.
}

void RayTracing::RestoreDefaultSettings()
{
	settings = {};
	{
		// (A1) the RT-page owner switches back to their defaults (the other OcclusionOwners switches belong to their own pages)
		const OcclusionOwners::Settings ownerDefaults{};
		auto& owners = OcclusionOwners::settings;
		owners.AoRtOwnsDirect = ownerDefaults.AoRtOwnsDirect;
		owners.MicroShadows = ownerDefaults.MicroShadows;
		owners.ForwardSunOwner = ownerDefaults.ForwardSunOwner;
		owners.ContactOnlyFollowsSkip = ownerDefaults.ContactOnlyFollowsSkip;
	}
	debugView = DebugView::Off;
	aoDebugView = AODebugView::Off;
	rrSeenEpoch = RRRoute::kNeverSeen;  // (53ad) the defaults follow the global RR route
}

RayTracing::ReflectionPresetValues RayTracing::CurrentReflectionValues() const
{
	ReflectionPresetValues v;
	v.terrain = settings.ReflectionsTerrain;
	v.fullRange = settings.ReflectionsFullRange;
	v.roughStart = settings.ReflectionsRoughStart;
	v.roughEnd = settings.ReflectionsRoughEnd;
	v.beyondSSR = settings.ReflectionsBeyondSSR;
	v.roughSolid = settings.ReflectionsRoughSolid;
	v.materials = settings.ReflectionsMaterials;
	v.characters = settings.ReflectionsCharacterMaterials;
	v.offscreenColor = settings.ReflectionsOffscreenColor;
	v.sunRay = settings.ReflectionsSunRay;
	v.lamps = settings.ReflectionsShadeLights;
	v.glow = settings.ReflectionsShadeGlow;
	v.preferBright = settings.ReflectionsPreferBrightCubemap;
	return v;
}

void RayTracing::ApplyReflectionValues(const ReflectionPresetValues& a_values)
{
	settings.ReflectionsTerrain = a_values.terrain;
	settings.ReflectionsFullRange = a_values.fullRange;
	settings.ReflectionsRoughStart = std::clamp(a_values.roughStart, 0.0f, 0.95f);
	settings.ReflectionsRoughEnd = std::clamp(a_values.roughEnd, 0.05f, 1.0f);
	settings.ReflectionsBeyondSSR = a_values.beyondSSR;
	settings.ReflectionsRoughSolid = a_values.roughSolid;
	settings.ReflectionsMaterials = a_values.materials;
	settings.ReflectionsCharacterMaterials = a_values.characters;
	settings.ReflectionsOffscreenColor = std::clamp(a_values.offscreenColor, 0, 1);
	settings.ReflectionsSunRay = a_values.sunRay;
	settings.ReflectionsShadeLights = a_values.lamps;
	settings.ReflectionsShadeGlow = a_values.glow;
	settings.ReflectionsPreferBrightCubemap = a_values.preferBright;
}

int RayTracing::MatchReflectionPreset() const
{
	const ReflectionPresetValues live = CurrentReflectionValues();
	for (int t = 0; t < kReflectionCustom; ++t)
		if (SameReflectionValues(live, kReflectionPresets[t], 0.005f))
			return t;
	return kReflectionCustom;
}
