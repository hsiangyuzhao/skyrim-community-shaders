#include "State.h"

#include <codecvt>

#include <pystring/pystring.h>

#include "Deferred.h"
#include "EngineFixes/LandscapeSeamsFix.h"
#include "EngineFixes/UpstreamEngineFixes.h"
#include "EngineFixes/WndProcPseudoHandleFix.h"
#include "FeatureIssues.h"
#include "Features/CloudShadows.h"
#include "Features/PerformanceOverlay.h"
#include "Features/RayTracing.h"
#include "Features/RayTracing/CasterFilter.h"
#include "Features/Skin.h"
#include "Features/TerrainBlending.h"
#include "Features/TerrainHelper.h"
#include "Features/Upscaling.h"
#include "Features/VariableRateShading.h"
#include "Features/RenderDoc.h"  // (54k)
#include "Menu.h"
#include "SettingsOverrideManager.h"
#include "ShaderCache.h"
#include "TruePBR.h"
#include "Utils/Batch39Engine.h"
#include "Utils/HistoryRegistry.h"  // (stage C)
#include "Features/VolumetricLighting.h"  // (stage C)
#include "Utils/DetailTiming.h"
#include "Utils/OnScreenMessage.h"
#include "Utils/SafeWrite.h"
#include "Utils/WaterReflections.h"
#include "Utils/FileSystem.h"
#include "Utils/GpuPhaseTimeline.h"
#include "Utils/GpuTimers.h"
#include "Utils/FrameTrace.h"
#include "Utils/LightRegistry.h"
#include "Utils/LightShadowCache.h"

void State::Draw()
{
	// (batch 36) Per-draw stage switch for the overlay's GPU frame timeline. One branch while
	// the overlay table is closed.
	Util::GpuPhaseTimeline::GetSingleton()->OnDraw(currentShader, currentVertexDescriptor, currentPixelDescriptor);

	auto shaderCache = globals::shaderCache;
	auto deferred = globals::deferred;
	auto& terrainBlending = globals::features::terrainBlending;
	auto& terrainHelper = globals::features::terrainHelper;
	auto& cloudShadows = globals::features::cloudShadows;
	auto& skin = globals::features::skin;
	auto truePBR = globals::truePBR;
	auto context = globals::d3d::context;

	// Per-draw shading-rate selection; a single branch unless the opaque pass has VRS bound.
	globals::features::variableRateShading.OnDraw();

	// (perf-keptgroup) Ray Tracing's kept sun-shadow casters: every draw lands in the cascade its pass belongs to. Outside the
	// shader-cache gate below: the redirect itself runs whether or not the CS effects are toggled on. One branch while idle.
	RayTracingCasterFilter::OnDraw(context);

	// Lights' kept shadow maps: the same, for the draws of still objects. One branch while none is being drawn into.
	LightShadowCache::OnDraw(context);

	if (shaderCache->IsEnabled()) {
		if (terrainBlending.loaded)
			terrainBlending.TerrainShaderHacks();

		if (cloudShadows.loaded)
			cloudShadows.SkyShaderHacks();

		if (terrainHelper.loaded)
			terrainHelper.SetShaderResouces(context);

		if (skin.loaded) {
			skin.SetShaderResouces(context);
			// (46a) See-through clothes in water: depth copy before the water, depth swap for flagged draws.
			skin.OnDrawStatesApplied(context);
		}
		// (47i) Point Light Shadows on Water: the water distance after the water draws.
		if (globals::features::rayTracing.loaded)
			globals::features::rayTracing.OnDrawStatesApplied(context);
		// (47j) F7 water_draw_gpu_ms: GPU stamps around the runs of water draws (only while recording).
		if (Util::FrameTrace::IsRecording())
			Util::FrameTrace::OnWaterDrawState(currentShader && currentShader->shaderType.get() == RE::BSShader::Type::Water);

		// (52f) Water reflections: the SSRT tracer's inputs for the engine's water SSR pass, blurred-SSR check, diagnostics.
		WaterReflections::OnDraw(currentShader, currentPixelDescriptor);

		truePBR->SetShaderResouces(context);

		if (permutationData != permutationDataPrevious) {
			const bool timed = Util::FrameTrace::Active();
			const int64_t t0 = timed ? Util::FrameTrace::Now() : 0;
			permutationCB->Update(permutationData);
			if (timed)
				Util::FrameTrace::AddPermutationUpload(t0);
			permutationDataPrevious = permutationData;
		}

		if (currentShader && updateShader) {
			if (currentShader->shaderType.get() == RE::BSShader::Type::Utility) {
				if (currentPixelDescriptor & static_cast<uint32_t>(SIE::ShaderCache::UtilityShaderFlags::RenderShadowmask)) {
					deferred->CopyShadowData();
				}
			}
		}

		if (Util::DetailTiming::Wanted(Util::DetailTiming::Kind::ShaderTypes))
			Debug();

		updateShader = false;
	} else if (Util::DetailTiming::Wanted(Util::DetailTiming::Kind::ShaderTypes)) {
		Debug();  // (54h) the game's own shaders draw (effects toggled off): the same counters
	}
}

void State::Debug()
{
	auto lock = Lock();

	if (frameChecker.IsNewFrame()) {
		// (54h) After frames without this attribution (the overlay was hidden, a loading screen) the averages start over, from the
		// first whole frame on, instead of blending into numbers from another place and time.
		const bool stale = frameCount - lastDebugFrame > 4;
		lastDebugFrame = frameCount;
		const float take = stale ? 0.0f : shaderTypeAverage.Take();  // the counters of the frame before the pause are dropped
		const float keep = stale ? 0.0f : 1.0f - take;
		if (stale) {
			shaderTypeAverage.Restart();
			smoothWallFrameTimeMs = 0.0f;
			wallFrameTimePrimed = false;
		}
		// Smooth draw calls and frame times for all shader types
		for (int i = 0; i < magic_enum::enum_integer(RE::BSShader::Type::Total) + 1; ++i) {
			smoothDrawCalls[i] = smoothDrawCalls[i] * keep + drawCalls[i] * take;
			smoothFrameTimePerType[i] = smoothFrameTimePerType[i] * keep + frameTimePerType[i] * take;
		}

		// Wall-clock frame time on the SAME clock, the SAME coefficients and the SAME
		// cadence as the buckets just smoothed above. One new-frame detection per frame
		// means the gap between two of them is exactly one frame period, so this is a
		// real frame time and not a derived quantity - see State.h for why the overlay's
		// own smoothFrameTimeMs cannot be used as the attribution denominator.
		if (frameTimingFrequency.QuadPart == 0)
			QueryPerformanceFrequency(&frameTimingFrequency);
		if (frameTimingFrequency.QuadPart != 0) {
			LARGE_INTEGER markNow;
			QueryPerformanceCounter(&markNow);
			if (wallFrameTimePrimed) {
				const float wallMs = (markNow.QuadPart - lastFrameMarkTime.QuadPart) * 1000.0f /
				                     static_cast<float>(frameTimingFrequency.QuadPart);
				// Discard loading screens / alt-tabs / gaps where Debug() did not run.
				if (wallMs > 0.0f && wallMs <= kMaxWallFrameSampleMs) {
					if (smoothWallFrameTimeMs <= 0.0f)
						smoothWallFrameTimeMs = wallMs;  // seed, so the first frames are not a ramp from zero
					else
						smoothWallFrameTimeMs = smoothWallFrameTimeMs * keep + wallMs * take;
				}
			}
			lastFrameMarkTime = markNow;
			wallFrameTimePrimed = true;
		}

		// Reset counters for next frame
		for (auto& c : drawCalls)
			c = 0;
		for (auto& ft : frameTimePerType)
			ft = 0.0f;

		// Reset active shader tracking for developer mode
		globals::shaderCache->ResetFrameShaderTracking();

		// Start timing for this frame
		if (frameTimingFrequency.QuadPart == 0) {
			QueryPerformanceFrequency(&frameTimingFrequency);
		}
		QueryPerformanceCounter(&frameStartTime);
		frameTimingActive = true;

		// Anything our own timers already accounted for before the first draw of the frame
		// (Present/wait, the early prepasses) sits outside the draw intervals entirely, so
		// the baseline starts at whatever has accrued so far rather than at zero.
		accountedCpuSnapshotMs = Util::CpuPassTimers::GetSingleton()->GetFrameAccountedMs();
	}

	// Track time for current shader type if timing is active
	if (frameTimingActive && currentShader) {
		LARGE_INTEGER currentTime;
		QueryPerformanceCounter(&currentTime);

		// Calculate elapsed time in milliseconds
		float elapsed = (currentTime.QuadPart - frameStartTime.QuadPart) * 1000.0f / frameTimingFrequency.QuadPart;

		// Remove Community Shaders' own CPU work from this interval before charging it to
		// a shader type. The interval covers everything that happened since the previous
		// draw call, which includes our prepasses and deferred dispatch submission - so a
		// feature's CPU cost used to be billed to whichever BSShader type happened to draw
		// next, not to "Other". Subtracting it here is what lets those features have their
		// own honest rows without double counting.
		const float accounted = Util::CpuPassTimers::GetSingleton()->GetFrameAccountedMs();
		const float ourWork = std::max(0.0f, accounted - accountedCpuSnapshotMs);
		accountedCpuSnapshotMs = accounted;
		elapsed = std::max(0.0f, elapsed - ourWork);

		// Add elapsed time to the current shader type
		frameTimePerType[magic_enum::enum_integer(currentShader->shaderType.get())] += elapsed;
		frameTimePerType[magic_enum::enum_integer(RE::BSShader::Type::Total)] += elapsed;

		// Update start time for next measurement
		frameStartTime = currentTime;
	}

	if (currentShader) {
		drawCalls[magic_enum::enum_integer(currentShader->shaderType.get())]++;
		drawCalls[magic_enum::enum_integer(RE::BSShader::Type::Total)]++;
	}

	if (currentShader && updateShader && frameAnnotationsOn) {
		BeginPerfEvent(std::format("Draw: CS {}::{:x}::{}", magic_enum::enum_name(currentShader->shaderType.get()), permutationData.PixelShaderDescriptor, currentShader->fxpFilename));
		SetPerfMarker(std::format("Defines: {}", SIE::ShaderCache::GetDefinesString(*currentShader, permutationData.PixelShaderDescriptor)));
		EndPerfEvent();
	}
}

void State::UpdateFrameAnnotations()
{
	// (54k) Once per frame, so that every event begun in a frame is ended in it. The saved setting is the user's; RenderDoc mode adds to it only
	// while RenderDoc is really loaded.
	frameAnnotationsForced = globals::features::renderDoc.ForcesFrameAnnotations();
	const bool on = frameAnnotations || frameAnnotationsForced;
	if (on != frameAnnotationsOn || (on && !frameAnnotationsLogged)) {
		frameAnnotationsLogged = true;
		if (on)
			logger::warn("[State] Frame Annotations are {}: two formatted strings and a debug marker on every engine draw, a noticeable CPU cost. Off: F11 > Advanced > Developer > Frame Annotations",
				DescribeFrameAnnotations(on));
		else
			logger::info("[State] Frame Annotations are off");
	}
	frameAnnotationsOn = on;
}

std::string State::DescribeFrameAnnotations(bool a_on) const
{
	if (!a_on)
		return "off";
	std::string text = !frameAnnotations ? "on (forced: RenderDoc is loaded" : frameAnnotationsForced ? "on (the setting, and RenderDoc is loaded" : "on (the setting";
	return text + (frameAnnotationHooks ? ")" : "; the per-draw markers only after a restart)");
}

void State::Reset()
{
	for (auto* feature : Feature::GetFeatureList())
		if (feature->loaded)
			feature->Reset();
	// (S2.2 C2) The light registry: event sinks, the census pass behind a loading screen, the GPU light table (whatever features are on).
	Util::LightRegistry::Get().OnPresent();
	// (48n) Sun shadow mask cache and the terrain LOD blend ring, once per frame.
	UpstreamEngineFixes::OnFrame();
	// (49d) Landscape Seams: let go of land geometry the engine has dropped (a map walk, no allocation).
	LandscapeSeamsFix::GetInstance().Reset();
	if (!globals::game::ui->GameIsPaused())
		timer += RE::GetSecondsSinceLastFrame();
	lastModifiedPixelDescriptor = 0;
	lastModifiedVertexDescriptor = 0;
	lastPixelDescriptor = 0;
	lastVertexDescriptor = 0;
	std::memset(&permutationDataPrevious, 0xFF, sizeof(PermutationCB));
	frameCount++;
	UpdateFrameAnnotations();

	if (auto* imageSpaceManager = RE::ImageSpaceManager::GetSingleton()) {
		GET_INSTANCE_MEMBER(BSImagespaceShaderApplyReflections, imageSpaceManager);

		// Disable reflections being applied to things other than water
		if (BSImagespaceShaderApplyReflections.get()) {
			BSImagespaceShaderApplyReflections->active = false;
		}
	}

	// Disable "improved" snow shader, unsupported
	if (!globals::game::isVR) {
		RE::GetINISetting("bEnableImprovedSnow:Display")->data.b = false;
	}

	// (batch 39, items 1-2, 4) Engine INI overrides for the next frame, 16x AF swap, statistics.
	Batch39Engine::OnFrameStart();

	activeReflections = false;
}

void State::Setup()
{
	// (46p) Each one's D3D11 creations are billed to it (F7 header: our video memory per feature).
	Util::FrameTrace::SetVramScope("TruePBR");
	globals::truePBR->SetupResources();
	Util::FrameTrace::SetVramScope("State");
	SetupResources();
	for (auto* feature : Feature::GetFeatureList()) {
		if (feature->loaded) {
			Util::FrameTrace::SetVramScope(feature->GetShortName());
			feature->SetupResources();
		}
	}
	Util::FrameTrace::SetVramScope("Deferred");
	globals::deferred->SetupResources();
	Util::FrameTrace::SetVramScope({});
}

static std::filesystem::path GetConfigPath(State::ConfigMode a_configMode)
{
	switch (a_configMode) {
	case State::ConfigMode::USER:
		return Util::PathHelpers::GetSettingsUserPath();
	case State::ConfigMode::TEST:
		return Util::PathHelpers::GetSettingsTestPath();
	case State::ConfigMode::THEME:
		return Util::PathHelpers::GetSettingsThemePath();
	case State::ConfigMode::DEFAULT:
	default:
		return Util::PathHelpers::GetSettingsDefaultPath();
	}
}

void State::Load(ConfigMode a_configMode, bool a_allowReload)
{
	auto shaderCache = globals::shaderCache;
	json settings;
	bool errorDetected = false;

	const auto configFolder = GetConfigPath(a_configMode).parent_path();
	const auto configFolderPath = Util::FileName::TextOf(configFolder);
	const auto defaultConfigFile = GetConfigPath(ConfigMode::DEFAULT);
	const auto defaultConfigFilePath = Util::FileName::TextOf(defaultConfigFile);
	const auto userConfigFile = GetConfigPath(ConfigMode::USER);
	const auto userConfigFilePath = Util::FileName::TextOf(userConfigFile);

	try {
		std::filesystem::create_directories(configFolder);
	} catch (const std::filesystem::filesystem_error& e) {
		logger::warn("Error creating directory during Load ({}) : {}\n", configFolderPath, e.what());
		errorDetected = true;
	}

	// Attempt to load the config file
	auto tryLoadConfig = [&](const std::filesystem::path& file) -> bool {
		auto i = Util::SafeWrite::Open(file);
		const std::string path = Util::FileName::TextOf(file);
		logger::info("Attempting to open config file: {}", path);
		if (!i.is_open()) {
			logger::warn("Unable to open config file: {}", path);
			return false;
		}
		try {
			i >> settings;
			i.close();
			return true;
		} catch (const nlohmann::json::parse_error& e) {
			logger::warn("Error parsing json config file ({}) : {}\n", path, e.what());
			i.close();
			return false;
		}
	};

	// NEW LOADING ORDER: Default → Overrides → User

	// Step 1: Always start with default settings
	logger::info("Loading default settings from: {}", defaultConfigFilePath);
	if (!tryLoadConfig(defaultConfigFile)) {
		logger::info("No default config ({}), generating new one", defaultConfigFilePath);
		std::fill(enabledClasses, enabledClasses + magic_enum::enum_integer(RE::BSShader::Type::Total) - 1, true);
		Save(ConfigMode::DEFAULT);
		// Attempt to load the newly created config
		if (!tryLoadConfig(defaultConfigFile)) {
			logger::error("Error opening newly created default config file ({})\n", defaultConfigFilePath);
			return;
		}
	}

	// Step 2: Apply overrides (only new/changed ones) to default settings
	auto overrideManager = SettingsOverrideManager::GetSingleton();
	size_t overridesDiscovered = overrideManager->DiscoverOverrides();
	json appliedOverrides = overrideManager->LoadAppliedOverridesTracking();

	if (overridesDiscovered > 0) {
		logger::info("Discovered {} override files", overridesDiscovered);

		// Apply global overrides to main settings (only new/changed ones)
		size_t newGlobalOverrides = overrideManager->ApplyNewOverrides(settings, appliedOverrides);
		if (newGlobalOverrides > 0) {
			logger::info("Applied {} new/changed global override(s)", newGlobalOverrides);
		}
	}

	// Step 3: Apply user settings on top of default + overrides
	if (a_configMode == ConfigMode::USER) {
		json userSettings;
		auto userFile = Util::SafeWrite::Open(userConfigFile);
		if (userFile.is_open()) {
			try {
				userFile >> userSettings;
				userFile.close();

				// Merge user settings on top of (default + overrides)
				for (auto& [key, value] : userSettings.items()) {
					settings[key] = value;
				}
				logger::info("Applied user settings from: {}", userConfigFilePath);
			} catch (const nlohmann::json::parse_error& e) {
				logger::warn("Error parsing user config file: {}", e.what());
				userFile.close();
			}
		} else {
			logger::info("No user config file found at: {}", userConfigFilePath);
		}
	}

	try {
		// Load Menu settings

		if (settings["Menu"].is_object()) {
			logger::info("Loading 'Menu' settings");
			globals::menu->Load(settings["Menu"]);
		}

		if (settings["Advanced"].is_object()) {
			logger::info("Loading 'Advanced' settings");
			json& advanced = settings["Advanced"];
			if (advanced["Dump Shaders"].is_boolean())
				shaderCache->SetDump(advanced["Dump Shaders"]);
			if (advanced["Log Level"].is_number_integer())
				logLevel = magic_enum::enum_cast<spdlog::level::level_enum>(advanced["Log Level"].get<int>()).value_or(spdlog::level::info);
			if (advanced["Shader Defines"].is_string())
				SetDefines(advanced["Shader Defines"]);
			if (advanced["Compiler Threads"].is_number_integer()) {
				shaderCache->compilationThreadCount = std::clamp(advanced["Compiler Threads"].get<int32_t>(), 1, static_cast<int32_t>(std::thread::hardware_concurrency()));
				// (44j) Settings saved before 44j store the old default (max(hw-4, hw*3/4)) even when the user never
				// touched the slider; move those to the new default (hw-2). A value saved from 44j on is kept as is.
				if (!advanced.contains("Compiler Threads Rev") && shaderCache->compilationThreadCount == SIE::ShaderCache::GetLegacyDefaultCompilationThreadCount())
					shaderCache->compilationThreadCount = SIE::ShaderCache::GetDefaultCompilationThreadCount();
			}
			if (advanced.contains("Content Store") && advanced["Content Store"].is_boolean())
				enableContentStore.store(advanced["Content Store"].get<bool>(), std::memory_order_relaxed);
			if (advanced.contains("Content Store Max MB") && advanced["Content Store Max MB"].is_number_unsigned())
				contentStoreMaxMB.store(static_cast<uint32_t>(std::clamp<uint64_t>(advanced["Content Store Max MB"].get<uint64_t>(), kContentStoreMinMB, kContentStoreMaxMB)), std::memory_order_relaxed);
			if (advanced["Background Compiler Threads"].is_number_integer())
				shaderCache->backgroundCompilationThreadCount = std::clamp(advanced["Background Compiler Threads"].get<int32_t>(), 1, static_cast<int32_t>(std::thread::hardware_concurrency()));
			if (advanced["Use FileWatcher"].is_boolean())
				shaderCache->SetFileWatcher(advanced["Use FileWatcher"]);
			if (advanced["Frame Annotations"].is_boolean())
				frameAnnotations = advanced["Frame Annotations"];
			if (advanced.contains("Engine"))
				Batch39Engine::Load(advanced["Engine"]);
			// (48o) The "Performance" (47p) and "Engine Fixes" (48n) blocks are ignored: those switches are fixed now.
			if (advanced.contains("Window Compatibility"))
				WndProcPseudoHandleFix::Load(advanced["Window Compatibility"]);
		}

		if (settings["General"].is_object()) {
			logger::info("Loading 'General' settings");
			json& general = settings["General"];

			if (general["Enable Shaders"].is_boolean())
				shaderCache->SetEnabled(general["Enable Shaders"]);

			if (general["Enable Disk Cache"].is_boolean())
				shaderCache->SetDiskCache(general["Enable Disk Cache"]);

			// (54o) "Enable Async" is gone (every miss compiles in the background): an old file's key is ignored.

			// (52c) absent in older settings: the default (on) stays
			if (general.contains("Compile Lighting PS Without Optimization") && general["Compile Lighting PS Without Optimization"].is_boolean())
				SetLightingPSSkipOptimization(general["Compile Lighting PS Without Optimization"].get<bool>());
		}

		// (S2.2 C2) The light registry's own block (whatever features are loaded): Classify Lights During Loading.
		if (settings.contains("Light Registry") && settings["Light Registry"].is_object())
			Util::LightRegistry::Get().LoadSettings(settings["Light Registry"]);
		// The lights the user turned off, also when their page's feature is off at boot: saving must not lose them.
		const json lights = settings.contains("Inverse Square Lighting") ? settings["Inverse Square Lighting"] : json();
		Util::LightRegistry::Get().LoadSwitches(lights);
		if (a_configMode == ConfigMode::USER)
			Util::LightRegistry::Get().NoteSwitchesOnDisk(lights);

		if (settings["Replace Original Shaders"].is_object()) {
			logger::info("Loading 'Replace Original Shaders' settings");
			json& originalShaders = settings["Replace Original Shaders"];
			ForEachShaderTypeWithIndex([&](auto type, int classIndex) {
				auto name = magic_enum::enum_name(type);
				if (originalShaders[name].is_boolean()) {
					enabledClasses[classIndex] = originalShaders[name];
				} else {
					logger::warn("Invalid entry for shader class '{}', using default", name);
				}
			});
		}
		// Ensure 'Disable at Boot' section exists in the JSON
		if (!settings.contains("Disable at Boot") || !settings["Disable at Boot"].is_object()) {
			// Initialize to an empty object if it doesn't exist
			settings["Disable at Boot"] = json::object();
		}

		json& disabledFeaturesJson = settings["Disable at Boot"];
		logger::info("Loading 'Disable at Boot' settings");

		for (auto& [featureName, featureStatus] : disabledFeaturesJson.items()) {
			if (featureStatus.is_boolean()) {
				disabledFeatures[featureName] = featureStatus.get<bool>();
			} else {
				logger::warn("Invalid entry for feature '{}' in 'Disable at Boot', expected boolean.", featureName);
			}
		}
		for (const auto& [featureName, _] : specialFeatures) {
			if (IsFeatureDisabled(featureName)) {
				logger::info("Special Feature '{}' disabled at boot", featureName);
			}
		}
		for (auto* feature : Feature::GetFeatureList()) {
			try {
				const std::string featureName = feature->GetShortName();
				bool isDisabled = disabledFeatures.contains(featureName) && disabledFeatures[featureName];
				if (!isDisabled) {
					logger::info("Loading Feature: '{}'", featureName);

					// Load base feature settings from merged config (default + user)
					feature->Load(settings);

					// Apply new/changed feature-specific overrides if any
					if (overridesDiscovered > 0) {
						json featureJson;
						feature->SaveSettings(featureJson);  // Get current settings as JSON

						size_t newFeatureOverrides = overrideManager->ApplyNewFeatureOverrides(featureName, featureJson, appliedOverrides);
						if (newFeatureOverrides > 0) {
							logger::info("Applied {} new/changed override(s) to {}", newFeatureOverrides, feature->GetName());
							try {
								feature->LoadSettings(featureJson);  // Reload with new overrides applied
							} catch (...) {
								logger::warn("Invalid override settings for {}, keeping original settings.", feature->GetName());
							}
						}
					}
				} else {
					logger::info("Feature '{}' is disabled at boot.", featureName);
				}
			} catch (const std::exception& e) {
				feature->failedLoadedMessage = feature->failedLoadedMessage.empty() ?
				                                   (feature->GetName() + " failed to load. Check CommunityShaders.log") :
				                                   (feature->failedLoadedMessage + "\n" + feature->GetName() + " failed to load. Check CommunityShaders.log");
				logger::warn("Error loading setting for feature '{}': {}", feature->GetShortName(), e.what());
			}
		}

		// (49f) "Blend Terrain Seams" lives under "Terrain Blending" (its menu page). Read here as well, so it applies when Terrain
		// Blending is not installed (its own LoadSettings then never runs); 49d / 49e saved it as Advanced."Landscape Seams".Enabled,
		// which is used only while the new key is absent.
		{
			// (49g) "Fix Dark Bands Between Textures" is read from the same block (missing: stays on).
			auto& seams = LandscapeSeamsFix::GetInstance();
			const bool terrainBlock = settings.contains("Terrain Blending") && settings["Terrain Blending"].is_object();
			if (terrainBlock)
				seams.Load(settings["Terrain Blending"]);
			if (!(terrainBlock && settings["Terrain Blending"].contains(LandscapeSeamsFix::kSettingKey)) && settings.contains("Advanced") && settings["Advanced"].is_object() && settings["Advanced"].contains("Landscape Seams"))
				seams.LoadLegacy(settings["Advanced"]["Landscape Seams"]);
		}

		// Save updated applied overrides tracking
		if (overridesDiscovered > 0) {
			overrideManager->SaveAppliedOverridesTracking(appliedOverrides);
		}

		if (settings["Version"].is_string() && settings["Version"].get<std::string>() != Plugin::VERSION.string()) {
			logger::info("Found older config for version {}; upgrading to {}", (std::string)settings["Version"], Plugin::VERSION.string());
			Save(a_configMode);  // Use original config mode
		}

		FeatureIssues::ScanForOrphanedFeatureINIs();

		logger::info("Loading Settings Complete");
	} catch (const json::exception& e) {
		logger::info("General JSON error accessing settings: {}; recreating config", e.what());
		Save(a_configMode);
		errorDetected = true;
	} catch (const std::exception& e) {
		logger::info("General error accessing settings: {}; recreating config", e.what());
		Save(a_configMode);
		errorDetected = true;
	}
	if (errorDetected && a_allowReload)
		Load(a_configMode, false);
}

bool State::Save(ConfigMode a_configMode)
{
	Util::FrameTrace::NoteJob(Util::FrameTrace::Job::SettingsSave);  // (47p)
	const auto configFile = GetConfigPath(a_configMode);
	const std::string configPath = Util::FileName::TextOf(configFile);
	json settings;
	const std::string error = Util::SafeWrite::Make(configFile, [&] {
		std::filesystem::create_directories(Util::PathHelpers::GetCommunityShaderPath());
		settings = CurrentSettings();
		return Util::SafeWrite::AsText(Util::SafeWrite::Dump(settings, 1));
	});
	if (!error.empty()) {
		Util::OnScreenMessage::Show(std::format("Settings NOT saved: {}. The file on disk is as it was: {}", error, configPath), Util::OnScreenMessage::Kind::Error);
		return false;
	}
	if (a_configMode == ConfigMode::USER)
		Util::LightRegistry::Get().NoteSwitchesOnDisk(settings["Inverse Square Lighting"]);
	logger::info("Saved settings to {}", configPath);
	return true;
}

json State::CurrentSettings()
{
	const auto shaderCache = globals::shaderCache;
	json settings;

	globals::menu->Save(settings["Menu"]);

	json advanced;
	advanced["Dump Shaders"] = shaderCache->IsDump();
	advanced["Log Level"] = logLevel;
	advanced["Shader Defines"] = shaderDefinesString;
	advanced["Compiler Threads"] = shaderCache->compilationThreadCount;
	advanced["Compiler Threads Rev"] = 2;  // (44j) marks the value as chosen under the hw-2 default
	advanced["Background Compiler Threads"] = shaderCache->backgroundCompilationThreadCount;
	advanced["Content Store"] = enableContentStore.load(std::memory_order_relaxed);
	advanced["Content Store Max MB"] = contentStoreMaxMB.load(std::memory_order_relaxed);
	advanced["Use FileWatcher"] = shaderCache->UseFileWatcher();
	advanced["Frame Annotations"] = frameAnnotations;
	advanced["Engine"] = Batch39Engine::Save();
	advanced["Window Compatibility"] = WndProcPseudoHandleFix::Save();
	settings["Advanced"] = advanced;

	json general;
	general["Enable Shaders"] = shaderCache->IsEnabled();
	general["Enable Disk Cache"] = shaderCache->IsDiskCache();
	general["Compile Lighting PS Without Optimization"] = lightingPSSkipOptimization.load(std::memory_order_relaxed);

	settings["General"] = general;

	auto& upscaling = globals::features::upscaling;
	auto& upscalingJson = settings[upscaling.GetShortName()];
	upscaling.SaveSettings(upscalingJson);

	json originalShaders;
	ForEachShaderTypeWithIndex([&](auto type, int classIndex) {
		originalShaders[magic_enum::enum_name(type)] = enabledClasses[classIndex];
	});
	settings["Replace Original Shaders"] = originalShaders;

	json disabledFeaturesJson;
	for (const auto& [featureName, isDisabled] : disabledFeatures) {
		disabledFeaturesJson[featureName] = isDisabled;
	}
	settings["Disable at Boot"] = disabledFeaturesJson;

	Util::LightRegistry::Get().SaveSettings(settings["Light Registry"]);  // (S2.2 C2)

	settings["Version"] = Plugin::VERSION.string();

	for (auto* feature : Feature::GetFeatureList())
		feature->Save(settings);
	return settings;
}

void State::SetLightingPSSkipOptimization(bool a_enabled)
{
	if (lightingPSSkipOptimization.exchange(a_enabled, std::memory_order_relaxed) == a_enabled)
		return;
	logger::info("Compile Lighting PS Without Optimization: {}", a_enabled ? "on" : "off");
	// The in-memory cache is keyed without the flags: drop Lighting so its shaders come back through the disk cache,
	// whose file names do include the flags (a variant compiled before loads, the other one compiles once).
	if (auto* shaderCache = globals::shaderCache)
		shaderCache->Clear(RE::BSShader::Type::Lighting);
}

bool State::ValidateCache(CSimpleIniA& a_ini)
{
	bool valid = true;
	for (auto* feature : Feature::GetFeatureList())
		valid = valid && feature->ValidateCache(a_ini);
	return valid;
}

void State::WriteDiskCacheInfo(CSimpleIniA& a_ini)
{
	for (auto* feature : Feature::GetFeatureList())
		feature->WriteDiskCacheInfo(a_ini);
}

void State::SetLogLevel(spdlog::level::level_enum a_level)
{
	logLevel = a_level;
	spdlog::set_level(logLevel);
	spdlog::flush_on(logLevel);
	logger::info("Log Level set to {} ({})", magic_enum::enum_name(logLevel), magic_enum::enum_integer(logLevel));
}

spdlog::level::level_enum State::GetLogLevel()
{
	return logLevel;
}

void State::SetDefines(std::string a_defines)
{
	shaderDefines.clear();
	shaderDefinesString = "";
	std::string name = "";
	std::string definition = "";
	auto defines = pystring::split(a_defines, ";");
	for (const auto& define : defines) {
		auto cleanedDefine = pystring::strip(define);
		auto token = pystring::split(cleanedDefine, "=");
		if (token.empty() || token[0].empty())
			continue;
		if (token.size() > 2) {
			logger::warn("Define string has too many '='; ignoring {}", define);
			continue;
		}
		name = pystring::strip(token[0]);
		if (token.size() == 2) {
			definition = pystring::strip(token[1]);
		}
		shaderDefinesString += pystring::strip(define) + ";";
		shaderDefines.push_back(std::pair(name, definition));
	}
	shaderDefinesString = shaderDefinesString.substr(0, shaderDefinesString.size() - 1);
	logger::debug("Shader Defines set to {}", shaderDefinesString);
}

std::vector<std::pair<std::string, std::string>>* State::GetDefines()
{
	return &shaderDefines;
}

bool State::ShaderEnabled(const RE::BSShader::Type a_type)
{
	auto index = magic_enum::enum_integer(a_type) + 1;
	if (index < sizeof(enabledClasses)) {
		return enabledClasses[index];
	}
	return false;
}

bool State::IsShaderEnabled(const RE::BSShader& a_shader)
{
	return ShaderEnabled(a_shader.shaderType.get());
}

bool State::IsDeveloperMode()
{
	return GetLogLevel() <= spdlog::level::debug;
}

void State::ModifyRenderTarget(RE::RENDER_TARGETS::RENDER_TARGET a_target, RE::BSGraphics::RenderTargetProperties* a_properties)
{
	a_properties->supportUnorderedAccess = true;
	logger::debug("Adding UAV access to {}", magic_enum::enum_name(a_target));
}

void State::SetupResources()
{
	for (auto& c : drawCalls)
		c = 0;
	for (auto& c : smoothDrawCalls)
		c = 0;
	for (auto& ft : frameTimePerType)
		ft = 0.0f;
	for (auto& sft : smoothFrameTimePerType)
		sft = 0.0f;

	frameTimingActive = false;
	smoothWallFrameTimeMs = 0.0f;
	wallFrameTimePrimed = false;

	auto renderer = globals::game::renderer;

	permutationCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<PermutationCB>());
	sharedDataCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<SharedDataCB>());

	auto [data, size] = GetFeatureBufferData(false);
	featureDataCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc((uint32_t)size));
	delete[] data;

	// Grab main texture to get resolution
	// VR cannot use viewport->screenWidth/Height as it's the desktop preview window's resolution and not HMD
	D3D11_TEXTURE2D_DESC texDesc{};
	renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture->GetDesc(&texDesc);

	screenSize = { (float)texDesc.Width, (float)texDesc.Height };
	globals::d3d::context->QueryInterface(__uuidof(pPerf), reinterpret_cast<void**>(&pPerf));

	featureLevel = globals::d3d::device->GetFeatureLevel();

	tracyCtx = TracyD3D11Context(globals::d3d::device, globals::d3d::context);
}

void State::ModifyShaderLookup(const RE::BSShader& a_shader, uint& a_vertexDescriptor, uint& a_pixelDescriptor, bool a_forceDeferred)
{
	auto deferred = globals::deferred;

	if (a_shader.shaderType.get() != RE::BSShader::Type::Utility && a_shader.shaderType.get() != RE::BSShader::Type::ImageSpace) {
		switch (a_shader.shaderType.get()) {
		case RE::BSShader::Type::Lighting:
			{
				a_vertexDescriptor &= ~((uint32_t)SIE::ShaderCache::LightingShaderFlags::AdditionalAlphaMask |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::AmbientSpecular |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::DoAlphaTest |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::ShadowDir |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::DefShadow |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::CharacterLight |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::RimLighting |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::SoftLighting |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::BackLighting |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::Specular |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::AnisoLighting |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::BaseObjectIsSnow |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::Snow |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::TruePbr |
										(uint32_t)SIE::ShaderCache::LightingShaderFlags::LandscapeSeams);  // (49d) pixel shader only

				a_pixelDescriptor &= ~((uint32_t)SIE::ShaderCache::LightingShaderFlags::AmbientSpecular |
									   (uint32_t)SIE::ShaderCache::LightingShaderFlags::ShadowDir |
									   (uint32_t)SIE::ShaderCache::LightingShaderFlags::DefShadow |
									   (uint32_t)SIE::ShaderCache::LightingShaderFlags::CharacterLight |
									   (uint32_t)SIE::ShaderCache::LightingShaderFlags::BaseObjectIsSnow);
				if (a_pixelDescriptor & (uint32_t)SIE::ShaderCache::LightingShaderFlags::AdditionalAlphaMask) {
					a_pixelDescriptor |= (uint32_t)SIE::ShaderCache::LightingShaderFlags::DoAlphaTest;
					a_pixelDescriptor &= ~(uint32_t)SIE::ShaderCache::LightingShaderFlags::AdditionalAlphaMask;
				}

				a_pixelDescriptor &= ~((uint32_t)SIE::ShaderCache::LightingShaderFlags::Snow);

				if (deferred->deferredPass || a_forceDeferred)
					a_pixelDescriptor |= (uint32_t)SIE::ShaderCache::LightingShaderFlags::Deferred;

				{
					uint32_t technique = 0x3F & (a_vertexDescriptor >> 24);
					if (technique == (uint32_t)SIE::ShaderCache::LightingShaderTechniques::Glowmap ||
						technique == (uint32_t)SIE::ShaderCache::LightingShaderTechniques::Parallax ||
						technique == (uint32_t)SIE::ShaderCache::LightingShaderTechniques::Facegen ||
						technique == (uint32_t)SIE::ShaderCache::LightingShaderTechniques::FacegenRGBTint ||
						technique == (uint32_t)SIE::ShaderCache::LightingShaderTechniques::LODObjects ||
						technique == (uint32_t)SIE::ShaderCache::LightingShaderTechniques::LODObjectHD ||
						technique == (uint32_t)SIE::ShaderCache::LightingShaderTechniques::MultiIndexSparkle ||
						technique == (uint32_t)SIE::ShaderCache::LightingShaderTechniques::Hair)
						a_vertexDescriptor &= ~(0x3F << 24);
				}

				{
					uint32_t technique = 0x3F & (a_pixelDescriptor >> 24);
					if (technique == (uint32_t)SIE::ShaderCache::LightingShaderTechniques::Glowmap)
						a_pixelDescriptor &= ~(0x3F << 24);
				}
			}
			break;
		case RE::BSShader::Type::Water:
			{
				auto flags = ~((uint32_t)SIE::ShaderCache::WaterShaderFlags::Reflections |
							   (uint32_t)SIE::ShaderCache::WaterShaderFlags::Cubemap |
							   (uint32_t)SIE::ShaderCache::WaterShaderFlags::Interior);
				a_vertexDescriptor &= flags;
				a_pixelDescriptor &= flags;
			}
			break;
		case RE::BSShader::Type::Effect:
			{
				auto flags = ~((uint32_t)SIE::ShaderCache::EffectShaderFlags::GrayscaleToColor |
							   (uint32_t)SIE::ShaderCache::EffectShaderFlags::GrayscaleToAlpha |
							   (uint32_t)SIE::ShaderCache::EffectShaderFlags::IgnoreTexAlpha);
				a_vertexDescriptor &= flags;
				a_pixelDescriptor &= flags;

				if (deferred->deferredPass || a_forceDeferred)
					a_pixelDescriptor |= (uint32_t)SIE::ShaderCache::EffectShaderFlags::Deferred;
			}
			break;
		case RE::BSShader::Type::DistantTree:
			{
				if (deferred->deferredPass || a_forceDeferred)
					a_pixelDescriptor |= (uint32_t)SIE::ShaderCache::DistantTreeShaderFlags::Deferred;
			}
			break;
		case RE::BSShader::Type::Sky:
			{
				if (deferred->deferredPass || a_forceDeferred)
					a_pixelDescriptor |= 256;
			}
			break;
		case RE::BSShader::Type::Grass:
			{
				auto technique = a_vertexDescriptor & 0xF;
				auto flags = a_vertexDescriptor & ~0xF;
				if (technique == static_cast<uint32_t>(SIE::ShaderCache::GrassShaderTechniques::TruePbr)) {
					technique = 0;
				}
				a_vertexDescriptor = flags | technique;
			}
			break;
		}
	}
}

void State::BeginPerfEvent(std::string_view title)
{
	pPerf->BeginEvent(std::wstring(title.begin(), title.end()).c_str());
}

void State::EndPerfEvent()
{
	pPerf->EndEvent();
}

void State::SetPerfMarker(std::string_view title)
{
	pPerf->SetMarker(std::wstring(title.begin(), title.end()).c_str());
}

void State::SetAdapterDescription(const std::wstring& description)
{
	std::wstring_convert<std::codecvt_utf8<wchar_t>> converter;
	adapterDescription = converter.to_bytes(description);
}

void State::UpdateSharedData([[maybe_unused]] bool a_inWorld, [[maybe_unused]] bool a_prepass)
{
	{
		SharedDataCB data{};

		const auto shaderManager = globals::game::smState;
		const RE::NiTransform& dalcTransform = shaderManager->directionalAmbientTransform;
		Util::StoreTransform3x4NoScale(data.DirectionalAmbient, dalcTransform);

		auto shadowSceneNode = shaderManager->shadowSceneNode[0];
		auto dirLight = skyrim_cast<RE::NiDirectionalLight*>(shadowSceneNode->GetRuntimeData().sunLight->light.get());

		auto& lightRuntimeData = dirLight->GetLightRuntimeData();
		data.DirLightColor = { lightRuntimeData.diffuse.red, lightRuntimeData.diffuse.green, lightRuntimeData.diffuse.blue, 1.0f };
		data.DirLightColor *= lightRuntimeData.fade;

		auto imageSpaceManager = RE::ImageSpaceManager::GetSingleton();
		data.DirLightColor *= !globals::game::isVR ? imageSpaceManager->GetRuntimeData().data.baseData.hdr.sunlightScale : imageSpaceManager->GetVRRuntimeData().data.baseData.hdr.sunlightScale;

		const auto& direction = dirLight->GetWorldDirection();
		data.DirLightDirection = { -direction.x, -direction.y, -direction.z, 0.0f };
		data.DirLightDirection.Normalize();

		data.CameraData = Util::GetCameraData();
		data.BufferDim = { screenSize.x, screenSize.y, 1.0f / screenSize.x, 1.0f / screenSize.y };
		data.Timer = timer;

		auto temporal = Util::GetTemporal();

		data.FrameCount = frameCount * temporal;
		data.FrameCountAlwaysActive = frameCount;

		if (a_inWorld) {
			for (int i = -2; i <= 2; i++) {
				for (int k = -2; k <= 2; k++) {
					int waterTile = (i + 2) + ((k + 2) * 5);
					data.WaterData[waterTile] = Util::TryGetWaterData((float)i * 4096.0f, (float)k * 4096.0f);
				}
			}
		}

		data.InInterior = Util::IsInterior();

		if (globals::game::sky)
			data.HideSky = globals::game::sky->flags.any(RE::Sky::Flags::kHideSky);
		else
			data.HideSky = false;

		if (globals::game::ui)
			data.InMapMenu = globals::game::ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
		else
			data.InMapMenu = false;

		auto& upscaling = globals::features::upscaling;

		if (upscaling.loaded) {
			auto upscaleMethod = upscaling.GetUpscaleMethod();
			if (temporal && upscaleMethod != Upscaling::UpscaleMethod::kTAA) {
				auto renderSize = Util::ConvertToDynamic(screenSize, true);
				data.MipBias = std::log2f(renderSize.x / screenSize.x);
				// (54o) The extra DLSS bias is the "Texture Sharpness Under Upscaling" slider (default -1 = the value hardcoded before).
				if (upscaleMethod == Upscaling::UpscaleMethod::kDLSS)
					data.MipBias += std::clamp(upscaling.settings.dlssExtraMipBias, -1.0f, 0.0f);
			} else {
				data.MipBias = 0;
			}
		} else {
			data.MipBias = 0;
		}

		// (batch 39) Temporal LOD dither, extended mip bias, water cubemap hand-off. Read the same
		// way for the depth prepass (EarlyPrepasses) and the main pass (StartDeferred) of a frame.
		data.Batch39Flags = Batch39Engine::ShaderFlags();
		// (stage C) The volumetric lighting apply's history (our ISApplyVolumetricLighting) in the history registry: it drops its history tap on the
		// frame the reset bit is set.
		if (a_inWorld && globals::features::volumetricLighting.loaded && globals::features::volumetricLighting.IsVanillaVLRunning())
			Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kVanillaVl, (data.Batch39Flags & Batch39Engine::ShaderFlag::ViewHistoryReset) != 0u);

		sharedDataCB->Update(data);
	}

	{
		auto [data, size] = GetFeatureBufferData(a_inWorld);

		featureDataCB->Update(data, size);

		delete[] data;
	}

	const auto& depth = globals::game::renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kPOST_ZPREPASS_COPY];
	auto& terrainBlending = globals::features::terrainBlending;
	auto srv = (terrainBlending.loaded ? terrainBlending.blendedDepthTexture16->srv.get() : depth.depthSRV);

	globals::d3d::context->PSSetShaderResources(17, 1, &srv);
}

void State::ClearDisabledFeatures()
{
	disabledFeatures.clear();
}

bool State::SetFeatureDisabled(const std::string& featureName, bool isDisabled)
{
	bool wasPreviouslyDisabled = disabledFeatures.count(featureName) > 0 ? disabledFeatures[featureName] : false;  // Properly check if it exists
	disabledFeatures[featureName] = isDisabled;

	// Log the change
	if (wasPreviouslyDisabled != isDisabled) {
		logger::info("Set feature '{}' to: {}", featureName, isDisabled ? "Disabled" : "Enabled");
	} else {
		logger::info("Feature '{}' state remains: {}", featureName, isDisabled ? "Disabled" : "Enabled");
	}

	return disabledFeatures[featureName];  // Return the current state instead of the input parameter
}

bool State::IsFeatureDisabled(const std::string& featureName)
{
	return disabledFeatures.contains(featureName) && disabledFeatures[featureName];
}

std::unordered_map<std::string, bool>& State::GetDisabledFeatures()
{
	return disabledFeatures;
}

// --- Utility Method Implementations ---

float State::GetTotalSmoothedDrawCalls() const
{
	return static_cast<float>(smoothDrawCalls[magic_enum::enum_integer(RE::BSShader::Type::Total)]);
}

float State::GetAttributionFrameTimeMs() const
{
	if (smoothWallFrameTimeMs > 0.0f)
		return smoothWallFrameTimeMs;
	// Not primed yet (the overlay was only just shown, so Debug() has run at most once).
	// Fall back to the overlay's sampled frame time so the table shows something sane for
	// the first frames; it converges to the EMA within a few frames.
	return static_cast<float>(globals::features::performanceOverlay.state.smoothFrameTimeMs);
}

void State::LoadTheme()
{
	// Don't override if a theme preset is already selected (e.g., first-time Default Dark setup)
	if (!globals::menu->GetSettings().SelectedThemePreset.empty()) {
		logger::info("Theme preset '{}' already selected, skipping SettingsTheme.json load", globals::menu->GetSettings().SelectedThemePreset);
		return;
	}

	auto themeConfigPath = Util::PathHelpers::GetSettingsThemePath();

	if (!std::filesystem::exists(themeConfigPath)) {
		logger::info("No theme config file found at: {}", Util::FileName::TextOf(themeConfigPath));
		return;
	}

	try {
		auto themeFile = Util::SafeWrite::Open(themeConfigPath);
		if (!themeFile.is_open()) {
			logger::warn("Unable to open theme config file: {}", Util::FileName::TextOf(themeConfigPath));
			return;
		}

		json themeSettings;
		themeFile >> themeSettings;
		themeFile.close();

		if (themeSettings["Menu"].is_object()) {
			logger::info("Loading theme settings from: {}", Util::FileName::TextOf(themeConfigPath));
			globals::menu->LoadTheme(themeSettings["Menu"]);
		}
	} catch (const std::exception& e) {
		logger::warn("Error loading theme config file: {}", e.what());
	}
}

void State::SaveTheme()
{
	auto themeConfigPath = Util::PathHelpers::GetSettingsThemePath();

	try {
		std::filesystem::create_directories(themeConfigPath.parent_path());
	} catch (const std::filesystem::filesystem_error& e) {
		logger::warn("Error creating directory during SaveTheme: {}", e.what());
		return;
	}

	const std::string error = Util::SafeWrite::Make(themeConfigPath, [] {
		json themeSettings;
		globals::menu->SaveTheme(themeSettings["Menu"]);
		return Util::SafeWrite::AsText(Util::SafeWrite::Dump(themeSettings, 4) + "\n");
	});
	if (!error.empty()) {
		Util::OnScreenMessage::Show(std::format("Theme NOT saved: {}. The file on disk is as it was: {}", error, Util::FileName::TextOf(themeConfigPath)), Util::OnScreenMessage::Kind::Error);
		return;
	}

	logger::info("Theme settings saved to: {}", Util::FileName::TextOf(themeConfigPath));
}
