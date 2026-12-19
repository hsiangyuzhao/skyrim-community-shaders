#include "Deferred.h"
#include "EngineFixes/UpstreamEngineFixes.h"
#include "EngineFixes/WndProcPseudoHandleFix.h"
#include "Features/RayTracing.h"  // (49c) post-load-game probe
#include "Features/RenderDoc.h"   // (53k) RenderDoc mode: loaded before the IAT patches
#include "Features/Skin.h"
#include "Features/SkySync.h"
#include "Features/Upscaling.h"
#include "FrameAnnotations.h"
#include "Globals.h"
#include "Hooks.h"
#include "Menu.h"
#include "Menu/ThemeManager.h"
#include "ShaderCache.h"
#include "State.h"
#include "TruePBR.h"
#include "Utils/D3D.h"             // (54o) ShaderPrefetch
#include "Utils/RuntimeCompile.h"  // (54o)
#include "Utils/LightRegistry.h"  // (S2.2a-fix F3) post-load-game pass, main thread
#include "Utils/WorldThread.h"  // (54i) the plugin-load thread, the world thread's fallback
#include "Utils/WorldTiming.h"

#include "ENB/ENBSeriesAPI.h"

#define DLLEXPORT __declspec(dllexport)

std::list<std::string> errors;

bool Load();

void InitializeLog([[maybe_unused]] spdlog::level::level_enum a_level = spdlog::level::info)
{
#ifndef NDEBUG
	auto sink = std::make_shared<spdlog::sinks::msvc_sink_mt>();
#else
	auto path = logger::log_directory();
	if (!path) {
		util::report_and_fail("Failed to find standard logging directory"sv);
	}

	*path /= std::format("{}.log"sv, Plugin::NAME);
	auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path->string(), true);
#endif

#ifndef NDEBUG
	const auto level = spdlog::level::trace;
#else
	const auto level = a_level;
#endif

	auto log = std::make_shared<spdlog::logger>("global log"s, std::move(sink));
	log->set_level(level);
	log->flush_on(spdlog::level::info);

	spdlog::set_default_logger(std::move(log));
	spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] [%t] [%s:%#] %v");
}

extern "C" DLLEXPORT bool SKSEAPI SKSEPlugin_Load(const SKSE::LoadInterface* a_skse)
{
#ifndef NDEBUG
	while (!REX::W32::IsDebuggerPresent()) {};
#endif
	InitializeLog();
	logger::info("Loaded {} {}", Plugin::NAME, Plugin::VERSION.string());
	SKSE::Init(a_skse);
	Util::WorldThread::g_pluginLoadThread = static_cast<std::uint32_t>(GetCurrentThreadId());
	return Load();
}

extern "C" DLLEXPORT constinit auto SKSEPlugin_Version = []() noexcept {
	SKSE::PluginVersionData v;
	v.PluginName(Plugin::NAME.data());
	v.PluginVersion(Plugin::VERSION);
	v.UsesAddressLibrary();
	v.UsesNoStructs();
	return v;
}();

extern "C" DLLEXPORT bool SKSEAPI SKSEPlugin_Query(const SKSE::QueryInterface*, SKSE::PluginInfo* pluginInfo)
{
	pluginInfo->name = SKSEPlugin_Version.pluginName;
	pluginInfo->infoVersion = SKSE::PluginInfo::kVersion;
	pluginInfo->version = SKSEPlugin_Version.pluginVersion;
	return true;
}

void MessageHandler(SKSE::MessagingInterface::Message* message)
{
	switch (message->type) {
	case SKSE::MessagingInterface::kPostPostLoad:
		{
			if (errors.empty()) {
				// (46l) World-render split: the innermost shader-vtable wrappers go in before every other hook.
				Util::WorldTiming::InstallInner();
				Deferred::Hooks::Install();
				globals::truePBR->PostPostLoad();
				Hooks::Install();
				EngineFix::InstallOnPostPostLoadFixes();
				UpstreamEngineFixes::Install();  // (48n)
				FrameAnnotations::OnPostPostLoad();

				auto shaderCache = globals::shaderCache;

				// Run feature PostPostLoad() first so features can disable themselves if needed
				for (auto* feature : Feature::GetFeatureList()) {
					if (feature->loaded) {
						feature->PostPostLoad();
					}
				}

				// Now validate disk cache after features have had a chance to modify their state
				shaderCache->ValidateDiskCache();

				if (shaderCache->UseFileWatcher())
					shaderCache->StartFileWatcher();
			}

			break;
		}
	case SKSE::MessagingInterface::kPostLoadGame:
	case SKSE::MessagingInterface::kNewGame:
		{
			// (49c) When this arrives against the loading screen of a save load. (54k) And the preparation behind it: SKSE passes the load
			// function's result as the data pointer itself.
			if (errors.empty() && message->type == SKSE::MessagingInterface::kPostLoadGame && globals::features::rayTracing.loaded)
				globals::features::rayTracing.NotePostLoadGame(message->data != nullptr);
			// (46d) Per-character snow (Advanced Skin) starts afresh with the loaded game.
			if (errors.empty() && globals::features::skin.loaded)
				globals::features::skin.OnGameLoaded();
			// (47a2) Sky Sync's cell / sky rotation caches start afresh with the loaded game.
			if (errors.empty() && globals::features::skySync.loaded)
				globals::features::skySync.OnGameLoaded();
			// (S2.2a-fix F3) Classify Lights During Loading: a save load's lights are read behind its loading screen.
			if (errors.empty() && message->type == SKSE::MessagingInterface::kPostLoadGame)
				Util::LightRegistry::Get().OnPostLoadGame();
			break;
		}
	case SKSE::MessagingInterface::kDataLoaded:
		{
			for (auto it = errors.begin(); it != errors.end(); ++it) {
				auto& errorMessage = *it;
				RE::DebugMessageBox(std::format("Community Shaders\n{}, will disable all hooks and features", errorMessage).c_str());
			}

			if (errors.empty()) {
				globals::OnDataLoaded();
				Util::LightRegistry::Get().SetMainThread();  // (S2.2a-fix F3) the world thread, before the first frame list
				EngineFix::InstallOnDataLoadedFixes();
				FrameAnnotations::OnDataLoaded();

				auto shaderCache = globals::shaderCache;
				shaderCache->menuLoaded = true;
				while (shaderCache->IsCompiling() && !shaderCache->backgroundCompilation) {
					std::this_thread::sleep_for(100ms);
				}

				if (shaderCache->IsDiskCache()) {
					shaderCache->WriteDiskCacheInfo();
				}

				// (54o) Runtime compiles counted by when they happen (Util::RuntimeCompile): this is the render thread; from here on a compile
				// outside the precompile is a menu, loading or visible-frame compile. The recorded utility shaders start compiling into the disk
				// cache on worker threads (Util::ShaderPrefetch), after the engine's own precompile above.
				Util::RuntimeCompile::SetMainThread();
				Util::RuntimeCompile::SetDataLoaded();
				Util::RuntimeCompile::SetLoadingProvider([]() { return globals::features::rayTracing.loaded && globals::features::rayTracing.CompileLoadingTimePublic(); });
				RayTracingRT::Backend::psoHook = [](int a_kind, const char* a_name, double a_ms, bool a_background, bool a_diagnostic) {
					Util::RuntimeCompile::Note(a_kind == 1 ? Util::RuntimeCompile::Kind::kD3D12RootSig : Util::RuntimeCompile::Kind::kD3D12Pso,
						std::format("ray tracing {}", a_name ? a_name : ""), a_ms, a_diagnostic, a_background);
				};
				Util::RuntimeCompile::RegisterProgress("Utility shaders", []() {
					return Util::ShaderPrefetch::Running() ? Util::ShaderPrefetch::Progress() : std::pair<std::uint32_t, std::uint32_t>{ 0u, 0u };
				});
				Util::RuntimeCompile::RegisterProgress("Ray tracing pipelines", []() {
					return globals::features::rayTracing.loaded ? globals::features::rayTracing.PipelineProgress() : std::pair<std::uint32_t, std::uint32_t>{ 0u, 0u };
				});
				Util::ShaderPrefetch::Start();

				globals::truePBR->DataLoaded();
				for (auto* feature : Feature::GetFeatureList()) {
					if (feature->loaded) {
						feature->DataLoaded();
					}
				}
			}

			break;
		}
	}
}

bool Load()
{
	if (ENB_API::RequestENBAPI()) {
		logger::info("ENB detected, disabling all hooks and features");
		return true;
	}

	if (REL::Module::IsVR()) {
		REL::IDDatabase::get().IsVRAddressLibraryAtLeastVersion("0.193.0", true);
	}

	auto privateProfileRedirectorVersion = Util::GetDllVersion(L"Data/SKSE/Plugins/PrivateProfileRedirector.dll");
	if (privateProfileRedirectorVersion.has_value() && privateProfileRedirectorVersion.value().compare(REL::Version(0, 6, 2)) == std::strong_ordering::less) {
		stl::report_and_fail("Old version of PrivateProfileRedirector detected, 0.6.2+ required if using it."sv);
	}

	auto messaging = SKSE::GetMessagingInterface();
	messaging->RegisterListener("SKSE", MessageHandler);

	globals::OnInit();
	globals::ReInit();

	auto state = globals::state;
	state->Load();
	state->LoadTheme();  // Load theme settings from SettingsTheme.json

	// Initialize theme system - create default themes and discover existing ones
	globals::menu->CreateDefaultThemes();  // Creates JSON files if they don't exist
	auto themeManager = ThemeManager::GetSingleton();
	themeManager->DiscoverThemes();  // Discover all available themes

	auto log = spdlog::default_logger();
	log->set_level(state->GetLogLevel());

	// (53k) RenderDoc mode: renderdoc.dll before ANY of our IAT patches (WndProcPseudoHandleFix, Hooks::InstallEarlyHooks, Upscaling::Load):
	// its DllMain rewrites every matching IAT slot of every loaded module, which orphaned our device-creation hooks when it was loaded from
	// the feature list. Loaded first, our later PatchIAT calls chain on top of its hooks. Setting off: nothing happens here.
	globals::features::renderDoc.EarlyLoad();

	// Before the game window exists, so every later GWLP_WNDPROC query is covered.
	WndProcPseudoHandleFix::Install();

	const std::array incompatibleDLLs = {
		L"Data/SKSE/Plugins/ShaderTools.dll",
		L"Data/SKSE/Plugins/SSEShaderTools.dll",
		L"Data/SKSE/Plugins/SkyrimUpscaler.dll",
		L"Data/SKSE/Plugins/EVLaS.dll",
		L"Data/SKSE/Plugins/AELAS.dll",
		L"Data/SKSE/Plugins/SSEReShadeHelper.dll",
		L"Data/SKSE/Plugins/trainwreck.dll"
	};

	for (const auto dll : incompatibleDLLs) {
		if (LoadLibrary(dll)) {
			auto errorMessage = std::format("Incompatible DLL {} detected", stl::utf16_to_utf8(dll).value_or("<unicode conversion error>"s));
			logger::error("{}", errorMessage);
			errors.push_back(errorMessage);
		}
	}

	const std::array requiredDLLs = {
		REL::Module::IsVR() ? L"Data/SKSE/Plugins/EngineFixesVR.dll" : L"Data/SKSE/Plugins/EngineFixes.dll",
		L"Data/SKSE/Plugins/CrashLogger.dll"
	};

	for (const auto dll : requiredDLLs) {
		if (!LoadLibrary(dll)) {
			auto errorMessage = std::format("Required DLL {} was missing", stl::utf16_to_utf8(dll).value_or("<unicode conversion error>"s));
			logger::error("{}", errorMessage);
			errors.push_back(errorMessage);
		}
	}

	if (errors.empty()) {
		Hooks::InstallEarlyHooks();
		logger::info("Calling feature Load methods");
		for (auto* feature : Feature::GetFeatureList()) {
			if (feature->loaded) {
				feature->Load();
			}
		}
	}

	return true;
}