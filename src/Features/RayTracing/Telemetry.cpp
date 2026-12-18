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
#include "Menu.h"  // (53p) Attribute Buffer: Grow With Free VRAM (DXGI budget)
#include "BuildLabel.h"  // (53z) the Ray Probe's header
#include "State.h"
#include "Utils/FrameTrace.h"
#include "Utils/PerfOptions.h"
#include "Utils/Batch39Engine.h"
#include "Utils/GpuTimers.h"
#include "Utils/LightCensus.h"
#include "Utils/LightRegistry.h"
#include "Utils/WaterReflections.h"
#include "Features/RayTracing/Internal.h"

// ---------------------------------------------------------------------------------------------
// (45j) Profile headers
// ---------------------------------------------------------------------------------------------

std::string RayTracing::DescribeForProfile() const
{
	if (!loaded)
		return "not loaded";
	static constexpr const char* kStatus[] = { "off", "unavailable", "failed", "paused", "loading", "active" };
	static constexpr const char* kFoliage[] = { "shadow map", "ray traced", "both" };
	static constexpr const char* kDenoisers[] = { "off", "penumbra", "penumbra", "DLSS RR", "NRD SIGMA" };
	auto mode = [](bool a_rt) { return a_rt ? "RT" : "SM"; };
	const QualityParams q = ResolveQuality();
	std::string text = std::format("RT {} ({}), quality {}, buildings {}, objects {}, trees {}, foliage {}, cut-outs {}, characters {}, physics parts {}, hair {}, "
								   "first-person player {}, SSS contact {:.1f}, denoiser {}",
		settings.Enabled ? "on" : "off", kStatus[static_cast<int>(status)], settings.SunShadows ? kQualityNames[std::clamp(settings.QualityLevel, 0, 5)] : "sun off", mode(settings.Buildings),
		mode(settings.Objects), mode(settings.Trees), kFoliage[std::clamp(settings.Foliage, 0, 2)], mode(settings.Cutouts), mode(settings.Characters),
		mode(settings.PhysicsParts), mode(settings.Hair), settings.FirstPersonPlayer ? "RT" : "SM", settings.RtContactScale,
		kDenoisers[static_cast<int>(CurrentDenoiser())]);
	// What the tier sets and the denoiser in effect.
	text += std::format(", denoiser in effect {}{}, rays {}+{}, sun cone {:.2f}, pattern {} far {}, fall-off {:.0f}-{:.0f}, other characters {}, denoise radius {:.0f} "
						"taps {} {} far scale {:.2f}, history {:.0f} clamp {:.2f}, SIGMA stabilisation {}",
		kDenoisers[static_cast<int>(EffectiveDenoiser())], UpscalingRRActive() ? " (Upscaling RR on)" : "", q.baseRays, q.extraRays, q.coneDegrees,
		kPatternNames[std::min(q.tracePattern, 2u)], kPatternNames[std::min(q.farPattern, 2u)], q.falloffStart, q.falloffEnd, q.npcReduced ? "reduced" : "full",
		q.denoiseRadius, q.denoiseTaps, q.denoiseHalf ? "half res" : "full res", q.farDenoiseScale, q.history, q.clampSigma, settings.SigmaStabilizedFrames);
	// (46b) (47n) the point tier in effect
	const PointTierParams pt = ResolvePointTier();
	const AOTierParams at = ResolveAOTier();
	text += std::format(", point lights {} {} (K {}, max {}, distance {:.0f}, size {:.1f}{})",
		settings.PointLights ? "on" : "off", kTierNames[std::clamp(settings.PointQuality, 0, kTierCustom) + 1], pt.k, pt.maxSources, pt.distance,
		settings.PointLightsSize, pointOffReason.empty() ? "" : ", switched off: " + pointOffReason);
	// (46c)
	text += std::format(", indoors {} (K {}, window beams {}{})", settings.PointLightsInteriors ? "on" : "off",
		pt.kInterior, settings.PointLightsWindowBeams ? "on" : "off",
		interiorOffReason.empty() ? "" : ", switched off: " + interiorOffReason);
	// (46d)
	text += std::format(", player lights {}, spell / effect lights {}, plants block point lights outdoors {}", pt.player ? "on" : "off",
		pt.effects ? "on" : "off", pt.alphaOutdoors ? "on" : "off");
	// (46o)
	text += std::format(", window beam softness {:.2f} deg", settings.PointLightsBeamSoftness);
	// (53am)
	text += std::format(", window beam softness from the opening {} ({} beams: {} soft, {} crisp (window masks), {} crisp (patterned), {} no opening, {} waiting; {} aimed fills)",
		settings.PointBeamOpening ? "on" : "off", beamOpeningStats.beams, beamOpeningStats.soft, beamOpeningStats.masked, beamOpeningStats.patterned,
		beamOpeningStats.none, beamOpeningStats.pending, beamOpeningStats.aimed);
	// (50b)
	static constexpr const char* kPointDenoisers[5] = { "off", "penumbra", "penumbra v2", "DLSS RR", "-" };
	text += std::format(", point denoiser {} (in effect {}), point blue noise {}", kPointDenoisers[std::clamp(settings.PointDenoiser, 0, 3)],
		kPointDenoisers[pointModeThisFrame < 0 ? 4 : std::clamp(pointModeThisFrame, 0, 3)], settings.PointBlueNoise ? (backend.PointBlueNoiseFailed() ? "failed" : "on") : "off");
	text += std::format(", point RR white noise {}, v2 clean shadow history {}", settings.PointRRWhiteNoise ? "on" : "off",
		settings.PointV2CleanHistory ? (pointV2CleanFailed ? "failed" : "on") : "off");  // (50e)
	text += std::format(", v2 precise surface match {}", settings.PointV2PreciseMatch ? (pointV2MatchFailed ? "failed" : "on") : "off");  // (50g)
	text += std::format(", v2 chain {}, v2 tile classification {}, v2 entry without double work {}", pointV2ChainFailed ? "failed" : "on",
		settings.PointV2TileClass ? (pointTileClassFailed ? "failed" : "on") : "off", settings.PointV2Entry ? "on" : "off");  // (S3.2) one chain (53aa Fast Path)
	text += std::format(", v2 history fix performance mode {}", settings.PointV2FixPerf ? "on" : "off");  // (53ak)
	text += std::format(", v2 anti-lag {}", settings.PointV2AntiLag ? "on" : "off");  // (53an)
	text += std::format(", (R9) {}: 53bc front end not in this build, telemetry pv2_* {}", R9Running() ? "running" : "not running (old rules or not Penumbra v2)",
		pointV2TelFailed ? "failed" : "on under New Rules");  // (R9 revision 1 fallback)
	text += std::format(", v2 smaller sparkle check {}", settings.PointV2RingFix ? (pointV2RingFixFailed ? "failed" : "on") : "off");  // (53aw)
	text += std::format(", window beams no soft hand-off {}", settings.PointBeamNoSoftCut ? "on" : "off");  // (50k)
	text += std::format(", steady light selection {}, memoryless per-pixel choice {}, remainder ray {}", settings.PointSteadySelection ? "on" : "off",
		settings.PointMemorylessChoice ? "on" : "off", pointRemFailed ? "(50r) fixed, failed" : "(50r) fixed");  // (50n)
	text += std::format(", SIGMA nearest character blocker {}, SIGMA shadow from trace only {}", settings.SigmaNearestCharacter ? "on" : "off",
		settings.SigmaThinBackFacing ? (sigmaThinFailed ? "failed" : "on") : "off");  // (50i)
	// (48o) The fixed switches (47x - 48m) are no longer listed; the measurements stay.
	text += std::format(", buildings kept in the sun shadow map: {} draws", RayTracingCasterFilter::KeptLastFrame());
	text += std::format(" (grouping {}, lost-draw fix {}, {} target switches, {} lost)", keptGroupDraws ? "on" : "off", keptLostDrawFix ? "on" : "off",
		RayTracingCasterFilter::KeptRunStatsLastFrame().switches, RayTracingCasterFilter::RedirectLostLastFrame());  // (perf-keptgroup)
	text += std::format(", lights per pixel this frame {}{}",
		pointThisFrame ? pointK : 0u, pointWideThisFrame ? " (slots 4-5 in use)" : "");
	// (48k) (48m) Point Lights: Noise Fix and Clean Shadow History: (S3.2 C8) their Penumbra v1 variants are deleted.
	if (pointV2DecodeFailed)
		text += ", point RR decode: failed this session";  // (S3.2 C8)
	// (53f) RT reflections (water layer + land Gap Fill).
	if (settings.ReflectionsMode == 0)
		text += ", RT reflections off";
	else
		text += std::format(", RT reflections {} (quality {}; water {}{}{}{}{}, land {}, band resolve {}, characters {}, leaves see-through {})",
			settings.ReflectionsMode == 2 ? "gap fill" : (settings.ReflectionsMode == 3 ? "water only" : (settings.ReflectionsMode == 4 ? "mirrors" : "trace only")), kReflectionQualityNames[std::clamp(settings.ReflectionsQuality, 0, kReflectionCustom)],
			settings.ReflectionsWater ? "on" : "off", settings.ReflectionsScreenFirst ? ", screen first" : "", settings.ReflectionsWaterHalf ? ", half res" : "",
			settings.ReflectionsWaterFill ? ", fill uncovered" : "", settings.ReflectionsWaterStrict ? ", strict on-screen test" : "",
			GapFillConsumer() ? "on" : "off (needs SSRT specular)", settings.ReflectionsBandResolve ? "on" : "off", settings.ReflectionsCharacters ? "on" : "off",
			settings.ReflectionsLeavesSeeThrough ? "on" : "off");
	// (46f)
	static constexpr const char* kAOModes[] = { "RTAO (keeps SSGI contact AO)", "darker of RTAO and SSGI AO" };
	static constexpr const char* kAOViews[] = { "off", "raw", "filtered", "split", "raw detail", "filtered detail", "final", "normal confidence", "normal Ns", "normal Ng", "specular occlusion" };
	text += std::format(", RTAO {} {} (mode {}, ray length {:.0f}, strength {:.2f}, max distance {:.0f}, debug view {}{})", settings.AO ? "on" : "off",
		kTierNames[std::clamp(settings.AOQuality, 0, kTierCustom) + 1], kAOModes[std::clamp(settings.AOMode, 0, 1)], settings.AORayLength, settings.AOStrength,
		at.distance, kAOViews[std::clamp(static_cast<int>(aoDebugView), 0, 10)], aoOffReason.empty() ? "" : ", switched off: " + aoOffReason);
	// (46t)
	static constexpr const char* kAOBudget[] = { "blocked", "half open", "open" };
	text += std::format(", RTAO detail strength {:.2f}, detail ray length {:.0f}, detail rays {}, full-resolution filter {}, "
						"dense leaves past the alpha budget {}{}",
		settings.AODetailStrength, settings.AODetailLength, at.detailRays, at.fullResFilter ? "on" : "off", kAOBudget[std::clamp(settings.AOAlphaBudget, 0, 2)],
		aoExtrasFault.empty() ? "" : ", detail / full-res filter switched off: " + aoExtrasFault);
	// (46y)
	text += std::format(", RTAO broad ray rate {}", kBroadRateNames[std::clamp(at.broadRate, 0, 2)]);
	if (at.broadRate > 0) {  // (50m) (50q)
		text += std::format(", temporal checkerboard reconstruction {}", aoCbFault.empty() ? "(50r) fixed" : "(50r) fixed, failed");
		text += ", broad noise on the traced grid (50r) fixed";
	}
	// (47q)
	text += std::format(", NPCs all parts within {}", NpcFullDistance() > 0.0f ? std::format("{:.0f}", NpcFullDistance()) : std::string("no limit"));
	// (47l) (47n)
	text += std::format(", RTAO smooth normals {}{}, temporal v2 {}{}", at.smoothNormals ? "on" : "off",
		aoSmoothFault.empty() ? "" : " (switched off: " + aoSmoothFault + ")", at.temporalV2 ? "on" : "off", aoV2Fault.empty() ? "" : " (switched off: " + aoV2Fault + ")");
	// (46h)
	static constexpr const char* kAOModesInterior[] = { "RTAO + SSGI contact AO", "darker of both" };
	text += std::format(", RTAO indoors {} (mode {}, no distance fade: the interior's box{})", settings.AO && settings.AOInteriors ? "on" : "off",
		kAOModesInterior[std::clamp(settings.AOModeInterior, 0, 1)], AOInteriorWanted() ? "" : (settings.AO && settings.AOInteriors ? ", not available now" : ""));
	// (46k, 46n) Loading-screen preparation (always on since 47m): its budgets.
	text += std::format(", loading screens {:.0f} ms per frame, black window {:.0f} ms, {:.0f} ms per loaded cell", settings.LoadingPumpMs, settings.BlackWindowMs,
		settings.CellEventMs);
	// (46p, 46q)
	text += std::format(", residency priority {}, submit worker in effect {}", backend.ResidencyHigh() ? "high" : "normal",
		backend.SubmitWorkerInEffect() ? "yes" : "no");
	// (46s)
	static constexpr const char* kMeshless[4] = { "own", "snap (old)", "skip", "soft" };  // (50a) by mode
	text += std::format(", lights without a visible flame {}", kMeshless[std::clamp(settings.PointLightsMeshless, 0, 3)]);
	// (47l)
	text += std::format(", sway in RT shadows {}{}", settings.FoliageSway ? "on" : "off",
		settings.FoliageSway && !scene.SwayActive() ? " (not in effect: Foliage is shadow map or the wind shader is unavailable)" : "");
	text += std::format(", point shadows on water {}", pointWaterOn ? "on" : "off (resources failed)");
	// (S1.4a fix SF3) Diagnostics > Merged Skin Dispatch (A/B, not saved): which skinning path the trace was taken with.
	text += std::format(", merged skin dispatch {}", mergedSkinDispatch ? backend.MergedSkinStatus() : std::string("off (switch): one dispatch per shape"));
	// (54j) Diagnostics > Character Bones: As the Game Reads Them (A/B, not saved).
	text += std::format(", character bones {}", CharacterBonesStatus());
	// (S2.1) Diagnostics > Light Registry Mirror Check (TEMPORARY, S2.2): its state when the trace started, and the last frame's cost.
	{
		auto& registry = Util::LightRegistry::Get();
		text += std::format(", light registry mirror {} (last frame {:.3f} ms)", registry.MirrorStatus(), registry.MirrorCostLastFrameMs());
	}
	// (S2.1f) Diagnostics > Fog Waits Before Depth Write (Race Fix), A/B, not saved.
	text += std::format(", fog waits before depth write {}", FogDepthWaitStatus());
	return text;
}

// (S2.1f) Fog Waits Before Depth Write (Race Fix): what RunFrame did last frame (menu status line, F7 header).
std::string RayTracing::FogDepthWaitStatus() const
{
	if (!fogWaitBeforeDepth)
		return "off (switch): old order (the fog rays of the last frame may still read the depth this frame overwrites)";
	switch (fogDepthWait) {
	case 1:
		return std::format("on: waited for the fog list (fence {}) before the depth write last frame; it had already finished (no wait on the GPU)", fogDepthWaitFence);
	case 2:
		return std::format("on: waited for the fog list (fence {}) before the depth write last frame; it was still running when the wait was recorded "
						   "(the D3D11 queue may have waited for it)",
			fogDepthWaitFence);
	case 0:
		return "on: nothing to wait for last frame (no fog list pending, or already waited for)";
	default:
		return "on: not run last frame (Ray Tracing did not run its frame)";
	}
}

nlohmann::json RayTracing::PointSelectionJson() const
{
	const auto& ps = pointSelector.GetStats();
	return { { "traced", pointThisFrame }, { "sources", ps.sources }, { "candidates", ps.candidates }, { "fillDirectAimed", ps.fillDirectAimed },
		{ "fillDirectPoint", ps.fillDirectPoint }, { "fillFixture", ps.fillFixture }, { "fillAmbient", ps.fillAmbient }, { "negative", ps.negative },
		{ "beamsWider", ps.beamsWider }, { "portalCameraInRoom", ps.cameraInRoom }, { "portalStrict", ps.portalStrict }, { "portalAway", ps.portalAway },
		{ "portalDropped", ps.portalDropped }, { "portalBoxed", ps.portalBoxed }, { "portalBadRooms", ps.portalBadRooms },
		{ "flamelessLights", ps.fillLights }, { "flamelessNotByName", ps.fillNewVsName }, { "flamelessByNameOnly", ps.fillNameOnly },
		{ "flamelessSoftNear", ps.fillSoftNear }, { "flamelessSoftFar", ps.fillSoftFar }, { "flamelessEmitterMax", ps.fillEmitterMax },  // (50a)
		{ "fixedMerge", ps.fixedMerge }, { "fixedMergeDistance", ps.fixedMergeDistance }, { "areaGroups", ps.areaGroups }, { "areaEmitterMax", ps.areaEmitterMax } };  // (50o)
}

nlohmann::json RayTracing::PointSourcesReachingPlayerJson() const
{
	auto j = nlohmann::json::array();
	if (!pointThisFrame)
		return j;
	static constexpr const char* kKinds[3] = { "world", "player", "effect" };
	for (const auto& e : pointSelector.Reaching()) {
		j.push_back({ { "slot", e.slot }, { "kind", kKinds[std::min<std::uint32_t>(e.kind, 2u)] },
			{ "category", Util::LightCensus::CategoryName(static_cast<Util::LightCensus::Category>(e.category)) }, { "name", std::string(e.label) },
			{ "distance", std::round(e.distance) }, { "radius", std::round(e.radius) }, { "intensity", e.intensity }, { "lights", e.members },
			{ "snapped", e.snapped }, { "native", e.native }, { "spot", e.spot }, { "steady", e.steady } });
	}
	return j;
}

nlohmann::json RayTracing::DescribeJson() const
{
	nlohmann::json j;
	j["summary"] = DescribeForProfile();
	j["enabled"] = settings.Enabled;
	j["active"] = status == Status::Active;
	j["quality"] = settings.QualityLevel;
	j["sun_shadows"] = settings.SunShadows;  // (47n)
	j["point_quality"] = settings.PointQuality;
	j["ao_quality"] = settings.AOQuality;
	j["ao_spec_occ"] = settings.AOSpecOcc ? (specOccFault.empty() ? std::format("on, strength {:.2f}", settings.AOSpecOccStrength) : std::string("failed")) : std::string("off");  // (49a)
	j["ao_steady_detail"] = settings.AOSteadyDetail ? std::format("on (own body {}, near hits {})", settings.AOSteadyOwnBody ? "on" : "off",
	                                                      settings.AOSteadyNearHits ? "on" : "off") :
	                                                  std::string("off");  // (53c)
	j["buildings_rt"] = settings.Buildings;
	j["objects_rt"] = settings.Objects;
	j["trees_rt"] = settings.Trees;
	j["foliage_mode"] = settings.Foliage;
	j["cutouts_rt"] = settings.Cutouts;
	j["characters_rt"] = settings.Characters;
	j["physics_parts_rt"] = settings.PhysicsParts;
	j["hair_rt"] = settings.Hair;
	j["particles_smooth_sheets"] = settings.ParticlesSmoothSheets;  // (50a)
	j["lights_without_flame"] = settings.PointLightsMeshless;     // (50a) 0 own, 1 snap (old), 2 skip, 3 soft
	j["first_person_player_rt"] = settings.FirstPersonPlayer;
	j["characters_keep_while_rebuilding"] = "(50r) fixed";  // (50p)
	j["denoiser"] = settings.Denoiser;
	j["point_denoiser"] = settings.PointDenoiser;  // (50b) 0 off, 1 penumbra, 2 penumbra v2, 3 DLSS RR
	j["point_denoiser_effective"] = pointModeThisFrame;
	{
		// (S3.2 C3) Denoise Status: per registry entry, running + route or the reason (G8).
		nlohmann::json routes = nlohmann::json::object();
		for (const auto& line : DenoiseLines())
			routes[std::string(line.id)] = { { "running", line.running }, { "route", line.route }, { "why", line.why } };
		j["denoise_routes"] = std::move(routes);
		j["r9_cb_selftest"] = pointCBSelfTest;  // (R9 step 2) -1 not run yet, 0 the pure b1 fill equals the inline one, 1 different (see the log)
		j["r9_cb0_selftest"] = { { "result", combineCBSelfTest }, { "sites_run", combineCBSitesRun }, { "sites_bad", combineCBSitesBad } };  // (R9 step 2) b0 per upload site (bits: kCombineSite*)
	}
	// (S3.3 C7) The schedule service: deadline violations, the prewarm's coverage and misses (s33-definitions S33.4).
	j["schedule"] = { { "deadline_violations", scheduleTracker.total }, { "prewarm_n", prewarmN }, { "prewarm_m", prewarmM },
		{ "prewarm_miss_visible", compileCounts[static_cast<std::size_t>(Prewarm::CompileClass::kVisible)] },
		{ "prewarm_miss_menu", compileCounts[static_cast<std::size_t>(Prewarm::CompileClass::kMenu)] },
		{ "prewarm_compile_diagnostic", compileCounts[static_cast<std::size_t>(Prewarm::CompileClass::kDiagnostic)] },
		{ "prewarm_async_late", asyncLate }, { "prewarm_topup_ms", prewarmTopUpLastMs }, { "sigma", prewarmSigmaState },
		{ "prewarm_topups", prewarmTopUps }, { "prewarm_topup_from", prewarmTopUps ? TopUpFromName(prewarmTopUpFrom) : "none yet" },  // (54g)
		{ "prewarm_topups_missed", prewarmTopUpMissed } };
	j["point_blue_noise"] = settings.PointBlueNoise ? (backend.PointBlueNoiseFailed() ? "failed" : "on") : "off";
	j["point_rr_white_noise"] = settings.PointRRWhiteNoise;  // (50e)
	j["point_v2_clean_history"] = settings.PointV2CleanHistory ? (pointV2CleanFailed ? "failed" : "on") : "off";
	j["point_v2_precise_match"] = settings.PointV2PreciseMatch ? (pointV2MatchFailed ? "failed" : "on") : "off";  // (50g)
	j["point_v2_filtered_clamp"] = "(S3.2) fixed on";
	j["point_v2_short_history_fill"] = "(S3.2) fixed on";
	j["point_v2_fast_path"] = pointV2ChainFailed ? "(S3.2) fixed on: failed" : (pointV2FastUsed ? "(S3.2) fixed on" : "(S3.2) fixed on (not running)");
	j["point_v2_count_work"] = "(S3.2) removed";
	j["point_v2_tile_classification"] = settings.PointV2TileClass ? (pointTileClassFailed ? "failed" : (pointV2TileClassUsed ? "on" : "on (not running)")) : "off";
	j["point_v2_history_scaled_wide"] = "(S3.2) fixed off";
	j["point_v2_entry_without_double_work"] = settings.PointV2Entry ? (pointV2EntryUsed ? "on" : "on (not running)") : "off";
	j["point_v2_skip_temporal_sweep"] = "(S3.2) fixed on";
	j["point_v2_3x3_temporal"] = "(S3.2) fixed off";
	j["point_v2_history_fix_performance"] = settings.PointV2FixPerf ? (pointV2FixPerfUsed ? "on" : "on (not running)") : "off";
	j["point_v2_shared_memory_remainder"] = pointV2RemSharedFailed ? "(S3.2) fixed on: failed" : (pointV2RemSharedUsed ? "(S3.2) fixed on" : "(S3.2) fixed on (not running)");
	j["point_v2_anti_lag"] = settings.PointV2AntiLag ? (pointV2AntiLagUsed ? "on" : "on (not running)") : "off";  // (53an)
	j["point_v2_half_resolution_wide"] = "(S3.2) fixed off";
	j["point_v2_register_sweeps"] = "(S3.2) fixed on";
	j["point_v2_light_rebuild"] = "(S3.2) fixed off";
	j["point_v2_smaller_sparkle_check"] = settings.PointV2RingFix ? (pointV2RingFixFailed ? "failed" : (pointV2RingFixUsed ? "on" : "on (not running)")) : "off";  // (53aw)
	j["point_beam_no_soft_cut"] = settings.PointBeamNoSoftCut;  // (50k)
	j["point_steady_selection"] = settings.PointSteadySelection;  // (50n)
	j["point_memoryless_choice"] = settings.PointMemorylessChoice;
	j["point_remainder_ray"] = pointRemFailed ? "(50r) fixed, failed" : (pointRemBound ? "(50r) fixed, on" : "(50r) fixed, not running");
	j["point_remainder_merge_distance"] = settings.PointRemainderMergeDistance;  // (50o)
	j["point_remainder_mb"] = static_cast<double>(backend.PointRemainderBytes() + pointRemD3D11Bytes) / (1024.0 * 1024.0);
	j["sigma_nearest_character"] = settings.SigmaNearestCharacter;  // (50i)
	j["sigma_thin_back_facing"] = settings.SigmaThinBackFacing ? (sigmaThinFailed ? "failed" : "on") : "off";  // (50i)
	j["point_v2_mb"] = static_cast<double>(pointV2D3D11Bytes + backend.PointBlueNoiseBytes()) / (1024.0 * 1024.0);
	j["rt_contact_scale"] = settings.RtContactScale;
	// (48o) The fixed switches (47n - 48m) are no longer written; their measurements stay.
	j["kept_sun_caster_draws"] = RayTracingCasterFilter::KeptLastFrame();
	j["kept_sun_caster_failed"] = RayTracingCasterFilter::RedirectFailedLastFrame();
	j["kept_sun_caster_lost"] = RayTracingCasterFilter::RedirectLostLastFrame();
	{  // (perf-keptgroup) Grouping / Lost-Draw Fix and their diagnostics, last completed frame.
		const auto& s = RayTracingCasterFilter::KeptRunStatsLastFrame();
		json runs = json::array();
		for (const auto& slice : s.runs)
			runs.push_back(json(std::vector<std::uint32_t>(std::begin(slice), std::end(slice))));
		json lostEvents = json::array();
		for (const auto& e : RayTracingCasterFilter::LostEventsLastFrame())
			lostEvents.push_back({ { "engine_slice", e.intendedSlice }, { "bound_slice", e.boundSlice }, { "bound_is_engine_target", e.boundIsEngineTarget },
				{ "character", e.character }, { "change_pending", e.pending }, { "caught", e.caught } });
		j["kept_sun_caster_grouping"] = keptGroupDraws;
		j["kept_sun_caster_lost_fix"] = keptLostDrawFix;
		j["kept_sun_caster_runs_by_cascade"] = std::move(runs);  // counts of runs of 1, 2, 3-4, 5-8, 9-16, 17-32, 33+ kept draws
		j["kept_sun_caster_switches"] = s.switches;
		j["kept_sun_caster_engine_rebinds_caught"] = s.engineRebinds;
		j["kept_sun_caster_pending_at_start"] = s.pendingAtBegin;
		j["kept_sun_caster_other_target_bound_at_start"] = s.staleBound;
		j["kept_sun_caster_lost_events"] = std::move(lostEvents);
	}
	j["point_noise_fix"] = "(S3.2) Penumbra v1 deleted";  // (48k) (48m)
	j["point_v2_chain_failed"] = pointV2ChainFailed;  // (S3.2 C8) the failure ladder's latches
	j["point_rr_decode_failed"] = pointV2DecodeFailed;
	j["point_k_this_frame"] = pointThisFrame ? pointK : 0u;
	j["point_wide_slots"] = { { "in_use", pointWideThisFrame }, { "allocated", backend.PointWideReady() },
		{ "mb", static_cast<double>(backend.PointWideBytes() + pointWideD3D11Bytes) / (1024.0 * 1024.0) } };
	{
		// (48c)
		const auto& es = backend.GetStats();
		j["point_extra_slots"] = { { "this_frame", pointExtraThisFrame },
			{ "traced_pixels", es.pointTracedPixelsPerFrame }, { "extra_pixels", es.pointExtraPixelsPerFrame },
			{ "wide_want_pixels", es.pointExtraWideWantPerFrame }, { "wide_denoise_failed", pointWideDenoiseFailed } };
	}
	{
		// (48a) RT reflections step 1.
		const auto& sc = scene.GetStats();
		const auto& rs = backend.GetStats();
		j["reflections"] = { { "mode", settings.ReflectionsMode }, { "quality", kReflectionQualityNames[std::clamp(settings.ReflectionsQuality, 0, kReflectionCustom)] },  // (48i)
			{ "terrain_in_rt_scene", settings.ReflectionsTerrain }, { "off_reason", reflectOffReason },
			{ "available", backend.ReflectAvailable() }, { "traced_last_frame", rs.reflectTracedLastFrame }, { "gpu_ms", rs.lastReflectGpuMs },
			{ "pixels_per_frame", rs.reflectPixelsPerFrame }, { "textures_mb", static_cast<double>(backend.ReflectBytes()) / (1024.0 * 1024.0) },
			{ "terrain_cells", sc.terrainCells }, { "terrain_built", sc.terrainBuilt }, { "terrain_triangles", sc.terrainTriangles },
			{ "terrain_mb", static_cast<double>(sc.terrainBytes) / (1024.0 * 1024.0) }, { "terrain_quads_cpu_copy", sc.terrainQuadsCpu },
			{ "terrain_quads_from_heights", sc.terrainQuadsHeights }, { "terrain_quads_failed", sc.terrainQuadsFailed }, { "terrain_cpu_ms", sc.terrainMs },
			{ "debug_view", static_cast<int>(reflectDebugView) }, { "rough_start", settings.ReflectionsRoughStart }, { "rough_end", settings.ReflectionsRoughEnd },
			{ "full_range", settings.ReflectionsFullRange }, { "beyond_ssr", settings.ReflectionsBeyondSSR }, { "rough_solid", settings.ReflectionsRoughSolid },
			{ "best_candidate", settings.ReflectionsBestCandidate }, { "lobe_check", settings.ReflectionsLobeCheck },
			{ "cubemap_match", settings.ReflectionsCubemapMatch }, { "hit_distance", settings.ReflectionsHitDistance },
			{ "gap_fill_consumer", GapFillConsumer() }, { "gap_fill_used_last_frame", reflectGapFillUsedLastFrame },  // (48d)
			{ "cubemap_warm_up_fix", settings.ReflectionsCubemapWarmUp }, { "loading_prep", settings.ReflectionsLoadingPrep },  // (48e)
			{ "terrain_pending", scene.TerrainPending() }, { "prep_shader_ms", aoNormalReflectAsync.CompileMs() },
			{ "gap_fill_shader_ms", globals::features::screenSpaceRayTracing.raymarchSpecularRTAsync.CompileMs() },
			// (53f) Water layer + land density / resolve.
			{ "water", settings.ReflectionsWater }, { "water_state", WaterReflectionsState() }, { "water_traced", reflWaterTraced },
			{ "water_stride", reflWaterStride }, { "water_ssr_width", waterSSRWidth }, { "screen_first", settings.ReflectionsScreenFirst },
			{ "water_fill", settings.ReflectionsWaterFill }, { "water_strict", settings.ReflectionsWaterStrict },  // (53j)
			{ "band_resolve", settings.ReflectionsBandResolve }, { "characters", settings.ReflectionsCharacters },
			{ "brightness_fix", settings.ReflectionsBrightnessFix }, { "offscreen_shadows", settings.ReflectionsOffscreenShadows },  // (53h)
			{ "auto_brightness", settings.ReflectionsAutoBrightness }, { "auto_brightness_factor", autoBrightness }, { "smoothing", settings.ReflectionsSmoothing },
			{ "smoothing_ran", globals::features::screenSpaceRayTracing.rtSmoothRanThisFrame }, { "smoothing_mb", globals::features::screenSpaceRayTracing.RTSmoothMegabytes() },
			{ "firefly_clamp", settings.ReflectionsFireflyClamp }, { "stable_hit_distance", settings.ReflectionsStableHitDistance },
			{ "lamp_ray", reflectLampRayThisFrame }, { "lamp_count", reflectLampCount },
			// (53k)
			{ "lamps_nearest16", settings.ReflectionsLampsNearest16 }, { "lamp_list_all", reflectLampAll }, { "lamp_grid_cell_size", reflectLampReach }, { "lamp_grid_cells", reflectLampGridCells }, { "lamp_grid_max_per_cell", reflectLampGridMax }, { "lamp_grid_overflow_cells", reflectLampGridOverflow }, { "shade_grid_max_per_cell", shadeLampGrid.maxPerCell }, { "shade_grid_overflow_cells", shadeLampGrid.overflowCells },
			{ "shade_lamps", shadeLampCount }, { "shade_lamps_all", shadeLampAll }, { "shade_only_used_hits", settings.ReflectionsSkipScreenHits },
			{ "keep_materials", settings.ReflectionsKeepMaterials }, { "one_frame_late", settings.ReflectionsOneFrameLate }, { "late_used_frames", lateUsedFrames },
			{ "late_fallback_frames", lateFallbackFrames }, { "spread_phases", settings.ReflectionsSpreadPhases }, { "attr_cap_96", settings.ReflectionsAttrCap },
			{ "trace_missed", settings.ReflectionsTraceMissed }, { "miss_mask_frames", missMaskUsedFrames }, { "miss_mask_fallback_frames", missMaskFallbackFrames },
			{ "rough_leaves_solid_25", settings.ReflectionsRoughLeavesSolid25 }, { "lamps_smooth_only", settings.ReflectionsLampsSmoothOnly },
			{ "rough_limit", settings.ReflectionsRoughLimit }, { "max_distance", settings.ReflectionsMaxDistance }, { "water_max_distance", settings.ReflectionsWaterMaxDistance },
			{ "char_refresh_in_place", settings.CharRefreshInPlace }, { "interior_sun_ray", reflectInteriorSun && reflectSunRayThisFrame },
			{ "leaves_see_through", settings.ReflectionsLeavesSeeThrough }, { "show_yourself", settings.ReflectionsShowYourself } };
		// (48f) Capture Materials.
		const auto& ms = backend.GetMaterialStats();
		j["reflections"]["materials"] = { { "on", settings.ReflectionsMaterials }, { "wanted", MaterialsWanted() }, { "record_last_frame", backend.ReflectMaterialLastFrame() },
			{ "materials", ms.materials }, { "textures", ms.textures }, { "textures_ready", ms.texturesReady }, { "textures_pending", ms.texturesPending },
			{ "textures_refused", ms.texturesRefused }, { "textures_no_layer", ms.texturesFull }, { "pages", ms.pages },
			{ "texture_mb", static_cast<double>(ms.textureBytes) / (1024.0 * 1024.0) }, { "attr_mb", static_cast<double>(ms.attrBytes) / (1024.0 * 1024.0) },
			{ "attr_used_mb", static_cast<double>(ms.attrBytesUsed) / (1024.0 * 1024.0) }, { "attr_full", ms.attrFull }, { "copies_total", ms.copiesTotal },
			{ "copy_cpu_ms", ms.copyCpuMs }, { "surface_mb", static_cast<double>(backend.ReflectSurfaceBytes()) / (1024.0 * 1024.0) },
			{ "table_kb", static_cast<double>(ms.tableBytes) / 1024.0 }, { "copy_shader_ms", materialCopyAsync.CompileMs() },
			{ "attr_full_fragmented", ms.attrRefusedFragmented }, { "attr_growths", ms.attrGrowths }, { "page_create_ms", ms.pageCreateMs },
			{ "pages_made_in_play", ms.pagesMadeInPlay }, { "character_materials", settings.ReflectionsCharacterMaterials },
			{ "emit_materials", ms.emitMaterials }, { "emit_sourced", ms.emitSourced }, { "glow_materials", ms.glowMaterials },  // (48h)
			{ "glow_materials_ready", ms.glowMaterialsReady }, { "glow_textures", ms.glowTextures }, { "glow_textures_ready", ms.glowTexturesReady },
			{ "emit_refreshes", ms.emitRefreshes } };
		// (48g) The shading half.
		j["reflections"]["shading"] = { { "offscreen_color", settings.ReflectionsOffscreenColor == 1 ? "material" : "cubemap" },
			{ "brightness", settings.ReflectionsOffscreenBrightness }, { "sun_ray", settings.ReflectionsSunRay }, { "lamps", settings.ReflectionsShadeLights },
			{ "wanted", ShadeWanted() }, { "ran_last_frame", shadeLastFrame }, { "fade", shadeFade }, { "failed", reflectShadeFailed },
			{ "gpu_ms", Util::GpuPassTimers::GetSingleton()->LastSampleMs(Util::GpuBucket::RayTracingReflectShade) },
			{ "material_share", shadeMaterialShare }, { "ratio_shaded_over_screen", shadeRatio }, { "ratio_samples", shadeRatioGroups },
			{ "ratio_pixels", shadeRatioPixels }, { "ratio_smoothed", shadeRatioSmoothed }, { "ratio_smoothed_pixels", shadeSmoothPixels },
			{ "ratio_arithmetic_48g", shadeRatioArith },
			{ "suggested_brightness", shadeRatioSmoothed > 0.0f ? std::clamp(1.0f / shadeRatioSmoothed, 0.25f, 4.0f) : -1.0f },
			{ "glow", settings.ReflectionsShadeGlow }, { "prefer_bright_cubemap", settings.ReflectionsPreferBrightCubemap },  // (48h)
			{ "shader_ms", reflectShadeAsync.CompileMs() }, { "output_mb", static_cast<double>(shadeWidth) * shadeHeight * 8.0 / (1024.0 * 1024.0) },
			{ "late_eviction_priorities", Util::FrameTrace::DeferredEvictionPriorities() } };
		// (53o) Shading Matches Screen and the readout by hit class (the last complete 2 s window).
		{
			auto& match = j["reflections"]["shading_matches_screen"];
			match = { { "master", settings.ReflectionsMatchScreen }, { "pbr", settings.ReflectionsMatchPbr }, { "ambient", settings.ReflectionsMatchAmbient },
				{ "vertex_color", settings.ReflectionsMatchVertexColor }, { "glass", settings.ReflectionsMatchGlass }, { "foliage", settings.ReflectionsMatchFoliage },
				{ "cloud", settings.ReflectionsMatchCloud }, { "remember_screen_colour", settings.ReflectionsRememberColor },
				{ "ibl_loaded", globals::features::ibl.loaded }, { "cloud_shadows_bound", globals::features::cloudShadows.ReflectionShadowSRV() != nullptr } };
			auto& byClass = j["reflections"]["ratio_by_class"];
			byClass = nlohmann::json::object();
			byClass["valid"] = shadeClassValid;
			if (shadeClassValid) {
				static constexpr const char* kKeys[kShadeClasses] = { "terrain", "static", "cutout", "object", "character", "water" };
				const double frames = std::max(shadeClassShown.frames, 1.0);
				auto entry = [&](const ShadeClassSums& a_s) {
					return nlohmann::json{ { "geometric", a_s.n > 0.0 ? std::exp2(a_s.sumLog / a_s.n) : -1.0 }, { "arithmetic", a_s.n > 0.0 ? a_s.sumRatio / a_s.n : -1.0 },
						{ "at_clamp_low_pct", a_s.n > 0.0 ? 100.0 * a_s.low / a_s.n : -1.0 }, { "at_clamp_high_pct", a_s.n > 0.0 ? 100.0 * a_s.high / a_s.n : -1.0 },
						{ "px_per_frame", a_s.n / frames } };
				};
				byClass["all"] = entry(shadeClassShown.Total());
				byClass["pbr"] = entry(shadeClassShown.Total(-1, 1));
				byClass["not_pbr"] = entry(shadeClassShown.Total(-1, 0));
				for (std::uint32_t c = 0; c < kShadeClasses; ++c) {
					byClass[kKeys[c]] = entry(shadeClassShown.Total(static_cast<int>(c)));
					byClass[kKeys[c]]["pbr"] = entry(shadeClassShown.bucket[c * 2 + 1]);
					byClass[kKeys[c]]["not_pbr"] = entry(shadeClassShown.bucket[c * 2]);
				}
				byClass["sun_tested_px_per_frame"] = shadeClassShown.sunTested / frames;
				byClass["sun_disagree_pct"] = shadeClassShown.sunTested > 0.0 ? 100.0 * shadeClassShown.sunDisagree / shadeClassShown.sunTested : -1.0;
				byClass["frames"] = shadeClassShown.frames;
			}
		}
	}
	j["denoiser_effective"] = static_cast<int>(EffectiveDenoiser());
	j["upscaling_rr_active"] = UpscalingRRActive();
	j["sigma_stabilized_frames"] = settings.SigmaStabilizedFrames;
	{
		auto* timers = Util::GpuPassTimers::GetSingleton();
		j["gpu_pass_ms"] = { { "tiles", timers->SmoothedMs(Util::GpuBucket::RayTracingDenoise) }, { "filter", timers->SmoothedMs(Util::GpuBucket::RayTracingDenoiseFilter) },
			{ "sigma", timers->SmoothedMs(Util::GpuBucket::RayTracingSigma) }, { "combine", timers->SmoothedMs(Util::GpuBucket::RayTracingCombine) },
			{ "sync", timers->SmoothedMs(Util::GpuBucket::RayTracingSync) } };
	}
	j["denoise_gpu_ms"] = Util::GpuPassTimers::GetSingleton()->SmoothedMs(Util::GpuBucket::RayTracingDenoise) +
	                      Util::GpuPassTimers::GetSingleton()->SmoothedMs(Util::GpuBucket::RayTracingDenoiseFilter) +
	                      Util::GpuPassTimers::GetSingleton()->SmoothedMs(Util::GpuBucket::RayTracingSigma);
	const auto& stats = backend.GetStats();
	j["gpu_ms_smoothed"] = stats.smoothedGpuMs;
	j["cpu_ms"] = { { "total", cpuSmoothed.total }, { "scene", cpuSmoothed.scene }, { "characters", cpuSmoothed.characters },
		{ "instances", cpuSmoothed.instances }, { "missed", cpuSmoothed.missed }, { "execute", cpuSmoothed.execute }, { "d3d11", cpuSmoothed.d3d11 },
		{ "end_frame", cpuSmoothed.endFrame } };
	j["cpu_worst_ms"] = { { "total", cpuWorst.total }, { "scene", cpuWorst.scene }, { "characters", cpuWorst.characters },
		{ "instances", cpuWorst.instances }, { "missed", cpuWorst.missed }, { "execute", cpuWorst.execute }, { "d3d11", cpuWorst.d3d11 },
		{ "end_frame", cpuWorst.endFrame } };
	j["tlas_instances"] = stats.instancesLastFrame;
	{
		// (47q) Static chunks per cell / overlap (a statistic), the NPC rule, the sun size.
		std::uint32_t cells = 0;
		float perCell = 0.0f, overlap = 0.0f;
		scene.ChunkOverlapStats(backend, cells, perCell, overlap);
		j["static_chunks"] = { { "cells", cells }, { "per_cell", perCell }, { "pairwise_overlap", overlap } };
		const auto& ch = characters.GetStats();
		j["npc_rule"] = { { "all_parts_within", NpcFullDistance() }, { "body_only", ch.bodyOnlyActors }, { "refits_skipped", ch.refitsSkipped },
			{ "tiny_face_skipped", ch.skipTinyFace }, { "overlay_layers_skipped", ch.skipOverlay } };  // (53ac)
		j["sun_size_deg"] = settings.SunSize;
	}
	{
		// (47u)
		const auto& ws = backend.GetWindStats();
		j["speedups_47u"] = { { "early_normal_last_frame", earlyNormalThisFrame },
			{ "prev_depth_mb", aoPrevDepth ? static_cast<double>(aoPrevDepthDesc.Width) * aoPrevDepthDesc.Height * 4.0 / (1024.0 * 1024.0) : 0.0 },
			{ "wind_refits_skipped", ws.culledLastFrame }, { "wind_refits_late", ws.lateLastFrame },
			{ "wind_late_total", relLateTotal }, { "npcs_skipped", relNpcCulledThisFrame }, { "character_redos_total", relFallbacks } };
	}
	// (46b)
	{
		const auto& ps = pointSelector.GetStats();
		const PointTierParams pt = ResolvePointTier();
		j["point_lights"] = { { "enabled", settings.PointLights }, { "k", pt.k }, { "max_sources", pt.maxSources },
			{ "distance", pt.distance }, { "keep_sspls", false },
			{ "sspls_non_rt", true },  // (46y) ((50b) sspls_contact retired: fixed 8)
			{ "size", settings.PointLightsSize }, { "traced", pointThisFrame }, { "sources", ps.sources },
			{ "candidates", ps.candidates }, { "merged", ps.merged }, { "capped", ps.capped }, { "fading", ps.fading }, { "fade_waiting", ps.fadeWaiting }, { "retag_held", ps.retagHeld }, { "retag_carriers", ps.carriers }, { "retag_delayed", ps.retagDelayed }, { "fade_out_held", ps.fadeOutHeld }, { "native_lights", ps.native }, { "gpu_ms", stats.lastPointGpuMs },
			{ "rays_per_frame", stats.pointRaysPerFrame }, { "water_rays_per_frame", stats.pointWaterRaysPerFrame },  // (47j)
			 { "denoise_gpu_ms", PointDenoiserGpuMs(true) },
			{ "cpu_ms", pointCpuMs }, { "off_reason", pointOffReason }, { "player", pt.player }, { "effects", pt.effects },
			{ "alpha_outdoors", pt.alphaOutdoors }, { "player_sources", ps.player }, { "effect_sources", ps.effects },
			{ "alpha_last_frame", backend.PointAlphaLastFrame() } };
		// (46c)
		const auto& sc = scene.GetStats();
		j["interior"] = { { "enabled", settings.PointLightsInteriors }, { "k", pt.kInterior },
			{ "window_beams", settings.PointLightsWindowBeams }, { "this_frame", interiorThisFrame },
			{ "captured", sc.interior }, { "shapes", sc.interiorShapes }, { "triangles", sc.interiorTriangles }, { "capture_cpu_ms", sc.interiorGatherMs },
			{ "window_masks", sc.windowMasks }, { "ready_ms", interiorReadyMs }, { "beams", ps.beams }, { "spots", ps.spots }, { "spots_invalid", ps.spotsInvalid },
			{ "mask_channels", maskChannelsWritten }, { "shadow_maps_skipped", skippedLastFrame }, { "shadow_maps_skipped_total", skippedTotal },
			{ "fallback_frames", skipFallbackFrames }, { "off_reason", interiorOffReason },
			{ "adaptive_maps_kept", restoredLastFrame }, { "adaptive_uncovered_share_max", coverageShareMax },
			{ "adaptive_switches_to_kept", restoreEvents } };  // (47w)
		// (53am) Window Beams: Softness From the Opening: this frame's counts and every fit of the interior.
		nlohmann::json fits = nlohmann::json::array();
		for (const auto& e : beamOpenings.Entries()) {
			fits.push_back({ { "pos", { e.beam.pos[0], e.beam.pos[1], e.beam.pos[2] } }, { "dir", { e.beam.dir[0], e.beam.dir[1], e.beam.dir[2] } },
				{ "cone_deg", std::atan(e.beam.tanW) * 57.29578 }, { "done", e.done }, { "status", static_cast<std::uint32_t>(e.fit.status) },
				{ "soft", e.done && e.fit.Soft() }, { "centre", { e.centre[0], e.centre[1], e.centre[2] } }, { "depth", e.fit.h },
				{ "radius_eq", e.fit.rEq }, { "axes", { e.fit.a, e.fit.b } }, { "fill", e.fit.fill }, { "cutout_share", e.fit.cutoutShare },
				{ "edge_share", e.fit.edgeShare }, { "rays", e.fit.total }, { "near", e.fit.nearCount }, { "open", e.fit.farCount } });
		}
		j["window_beam_opening"] = { { "enabled", settings.PointBeamOpening }, { "this_frame", beamOpeningThisFrame }, { "beams", beamOpeningStats.beams },
			{ "soft", beamOpeningStats.soft }, { "crisp_masks", beamOpeningStats.masked }, { "crisp_patterned", beamOpeningStats.patterned },
			{ "no_opening", beamOpeningStats.none }, { "waiting", beamOpeningStats.pending }, { "aimed_fills", beamOpeningStats.aimed },
			{ "denoise_tan", PointBeamDenoiseTan() }, { "fits", std::move(fits) } };
	}
	// (46f)
	j["rtao"] = { { "enabled", settings.AO }, { "mode", settings.AOMode }, { "ray_length", settings.AORayLength }, { "strength", settings.AOStrength },
		{ "max_distance", ResolveAOTier().distance }, { "debug_view", static_cast<int>(aoDebugView) },
		{ "composited", aoComposited }, { "gpu_ms", stats.lastAOGpuMs }, { "rays_per_frame", stats.aoRaysPerFrame },
		{ "filter_gpu_ms", Util::GpuPassTimers::GetSingleton()->SmoothedMs(Util::GpuBucket::RayTracingAO) },
		{ "sync_gpu_ms", Util::GpuPassTimers::GetSingleton()->SmoothedMs(Util::GpuBucket::RayTracingAOSync) }, { "off_reason", aoOffReason },
		{ "interiors", settings.AOInteriors }, { "mode_interior", settings.AOModeInterior }, { "interior_wanted", AOInteriorWanted() },
		{ "indoors_this_frame", aoInteriorThisFrame }, { "fade_in", aoRamp } };  // (46h)
	// (R8 telemetry) Fog This Frame / Water This Frame (the GPU buckets run while F12 measures, whatever the overlay shows).
	{
		auto* timers = Util::GpuPassTimers::GetSingleton();
		j["fog_water_r8"] = { { "fog_this_frame", FogThisFrameWanted() }, { "water_this_frame", WaterThisFrameWanted() },
			{ "fog_sync_gpu_ms", timers->SmoothedMs(Util::GpuBucket::RayTracingFogSync) }, { "fog_age", fogAgeLast }, { "fog_ratio_used", stats.fogRatioUsed },
			{ "fog_lit_cells", stats.fogLitCells }, { "water_unanswered", stats.waterUnanswered }, { "water_lit_pixels", stats.waterLitPixels },
			{ "water_unanswered_pixels", stats.waterUnansweredPixels }, { "water_surface_cpu_ms", waterSurfCpuMs }, { "water_surface_copy_ms", waterSurfCopyMs },
			{ "water_surface_copy_bytes", waterSurfCopyBytes }, { "water_surface_gpu_ms", timers->SmoothedMs(Util::GpuBucket::RayTracingWaterSurface) },
			{ "water_surface_shapes", waterSurfShapes }, { "water_surface_skipped", waterSurfSkipped }, { "water_surface_layouts", waterSurfLayouts },
			{ "water_vertex_buffers_cached", waterVbCache.size() }, { "water_own_gpu_ms", stats.lastWaterGpuMs } };
	}
	// (R9 telemetry, specs\spec-r9.md 4.3) Whatever the overlay shows. Revision 1 fallback (refout\r9\revision-1.md, D9-48): no 53bc part is
	// ported in D2, so point_filter / moving_history / sun_pixel_penumbra are "not in this build"; anti-lag stays the main line's switch.
	{
		Util::FrameTrace::RayTracingDetail d{};
		FillPv2Telemetry(d);
		const bool running = R9Running();
		const char* notPorted = "not in this build: the 53bc front end stays on batch53bc for an in-game evaluation (R9 revision 1 fallback)";
		auto part = [&]() { return nlohmann::json{ { "on", false }, { "running", false }, { "why", notPorted } }; };
		j["r9"] = { { "point_filter", part() }, { "moving_history", part() }, { "sun_pixel_penumbra", part() },
			{ "anti_lag", { { "value", settings.PointV2AntiLag && !pointV2StabVarFailed }, { "decided_by", "Penumbra v2: Anti-Lag (Point Lights > Advanced); kept as on the main line (DN10)" } } },
			{ "parts", nlohmann::json::array() }, { "running", running }, { "bits", running ? (settings.PointV2AntiLag && !pointV2StabVarFailed ? 8 : 0) : -1 },
			{ "sun_penumbra_fault", sunPenumbraFault },
			{ "g7", { { "mv_px", d.pv2MvPx }, { "mv_l1", d.pv2MvL1 }, { "mv_l3", d.pv2MvL3 }, { "mv_l7", d.pv2MvL7 }, { "mv_l15", d.pv2MvL15 }, { "mvc_l1", d.pv2MvcL1 },
						 { "st_l1", d.pv2StL1 }, { "gap_mv", d.pv2GapMv }, { "gap_st", d.pv2GapSt }, { "clip_mv", d.pv2ClipMv }, { "age", d.pv2TelAge },
						 { "variant_failed", pointV2TelFailed }, { "counter_failed", pv2TelFailed },
						 { "words", std::vector<std::uint32_t>(std::begin(pv2TelWords), std::end(pv2TelWords)) } } },
			{ "ups_eval_gpu_ms", Upscaling::streamline.EvalGpuMs() } };
	}
	// (47l) Foliage sway.
	{
		const auto& ws = scene.GetWindStats();
		const auto& bs = backend.GetWindStats();
		const auto wind = RayTracingWind::GetStats();
		j["foliage_sway"] = { { "enabled", settings.FoliageSway }, { "active", scene.SwayActive() }, { "candidates", ws.candidates },
			{ "in_radius", ws.inRadius }, { "radius", ws.radius }, { "swaying", ws.swaying }, { "waiting", ws.waiting }, { "still", ws.still },
			{ "instances", bs.meshes }, { "sources", bs.sources }, { "source_mb", static_cast<double>(bs.sourceBytes) / (1024.0 * 1024.0) },
			{ "pending", bs.pending }, { "vertices", bs.vertices }, { "triangles", bs.triangles }, { "mb", static_cast<double>(bs.bytes) / (1024.0 * 1024.0) },
			{ "scratch_mb", static_cast<double>(bs.scratchBytes) / (1024.0 * 1024.0) }, { "builds_last_frame", bs.buildsLastFrame },
			{ "refits_last_frame", bs.refitsLastFrame }, { "refit_vertices_last_frame", bs.refitVerticesLastFrame },
			{ "deferred_last_frame", bs.deferredLastFrame }, { "still_last_frame", bs.stillLastFrame }, { "builds_total", bs.buildsTotal },
			{ "over_budget", bs.overBudget }, { "refused", bs.refused }, { "new_instances", ws.newInstances }, { "new_sources", ws.newSources },
			{ "released", ws.released }, { "poses", ws.poses }, { "pose_faults", ws.poseFaults }, { "available", wind.available },
			{ "node_reads", wind.nodeReads }, { "node_faults", wind.nodeFaults }, { "diag_compared", wind.compared },
			{ "diag_formula_matches", wind.formulaMatches }, { "diag_early_matches", wind.earlyMatches }, { "magnitude", wind.magnitude },
			{ "fade_start", wind.fadeStart }, { "fade_end", wind.fadeEnd }, { "off_reason", windOffReason } };
	}
	return j;
}
