// RenderDoc feature implementation providing in-application graphics debugging capabilities
#include "Features/RenderDoc.h"

#include "Globals.h"
#include "Utils/FileSystem.h"
#include "Utils/Format.h"
// Include additional core headers required by the feature implementation
#include "Menu.h"
#include "Plugin.h"
#include "State.h"
#include "Utils/UI.h"
#include <imgui.h>

// Include the real RenderDoc API and Windows headers only in the implementation
#include <Renderdoc/renderdoc_app.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <d3d11.h>
#include <dxgi.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <shellapi.h>
#include <thread>
#include <vector>
#include <windows.h>

namespace
{
	// (53k, upstream f5e10cc90) Only RenderDoc capture files are counted, listed and deleted.
	bool IsCaptureFile(const std::filesystem::directory_entry& a_entry)
	{
		std::error_code ec;
		return a_entry.is_regular_file(ec) && _wcsicmp(a_entry.path().extension().c_str(), L".rdc") == 0;
	}

	// (53m) "module.dll+0x1234" for a code address (the caller of a hooked D3D call), or the raw address.
	std::string DescribeAddress(const void* a_address)
	{
		if (!a_address)
			return "unknown";
		HMODULE module = nullptr;
		if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				static_cast<LPCWSTR>(a_address), &module) &&
			module) {
			wchar_t buf[MAX_PATH]{};
			if (GetModuleFileNameW(module, buf, static_cast<DWORD>(std::size(buf))) != 0)
				return std::format("{}+0x{:X}", Util::WStringToString(std::filesystem::path(buf).filename().wstring()),
					reinterpret_cast<uintptr_t>(a_address) - reinterpret_cast<uintptr_t>(module));
		}
		return std::format("0x{:X}", reinterpret_cast<uintptr_t>(a_address));
	}

	// (53m) Names of the HRESULTs a D3D11 call / Present can return under RenderDoc.
	std::string HrName(HRESULT a_hr)
	{
		const char* name = nullptr;
		switch (a_hr) {
		case S_OK:
			name = "S_OK";
			break;
		case DXGI_ERROR_DEVICE_REMOVED:
			name = "DXGI_ERROR_DEVICE_REMOVED";
			break;
		case DXGI_ERROR_DEVICE_HUNG:
			name = "DXGI_ERROR_DEVICE_HUNG";
			break;
		case DXGI_ERROR_DEVICE_RESET:
			name = "DXGI_ERROR_DEVICE_RESET";
			break;
		case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
			name = "DXGI_ERROR_DRIVER_INTERNAL_ERROR";
			break;
		case DXGI_ERROR_INVALID_CALL:
			name = "DXGI_ERROR_INVALID_CALL";
			break;
		case E_INVALIDARG:
			name = "E_INVALIDARG";
			break;
		case E_OUTOFMEMORY:
			name = "E_OUTOFMEMORY";
			break;
		case E_FAIL:
			name = "E_FAIL";
			break;
		default:
			break;
		}
		return name ? std::format("{} (0x{:08X})", name, static_cast<uint32_t>(a_hr)) : std::format("0x{:08X}", static_cast<uint32_t>(a_hr));
	}

	std::string WindowDescription(HWND a_window)
	{
		if (!a_window)
			return "no window";
		wchar_t cls[128]{};
		wchar_t title[128]{};
		GetClassNameW(a_window, cls, static_cast<int>(std::size(cls)));
		GetWindowTextW(a_window, title, static_cast<int>(std::size(title)));
		DWORD pid = 0;
		const DWORD tid = GetWindowThreadProcessId(a_window, &pid);
		return std::format("HWND 0x{:X}, class \"{}\", title \"{}\", owner thread {}{}", reinterpret_cast<uintptr_t>(a_window),
			Util::WStringToString(cls), Util::WStringToString(title), tid, IsWindowVisible(a_window) ? ", visible" : ", hidden");
	}
}

// Global feature instance implementation
RenderDoc* RenderDoc::GetSingleton()
{
	return &globals::features::renderDoc;
}

bool RenderDoc::IsLoaded()
{
	// (53k) Decided by EarlyLoad (after its own LoadLibrary, before any of our IAT patches); RenderDoc cannot attach meaningfully later.
	if (s_loaded >= 0)
		return s_loaded != 0;
	return GetModuleHandleW(L"renderdoc.dll") != nullptr;
}

void RenderDoc::Load()
{
	// (53k) Done in EarlyLoad (SKSEPlugin_Load, before the IAT patches). Kept as a fallback should that call ever be skipped.
	if (!earlyLoadDone)
		EarlyLoad();
}

void RenderDoc::EarlyLoad()
{
	if (earlyLoadDone)
		return;
	earlyLoadDone = true;
	// Injected by the RenderDoc UI already: treat the session as RenderDoc mode, but do not load a second copy.
	if (GetModuleHandleW(L"renderdoc.dll") && !enableRenderDocCapture) {
		s_loaded = 1;
		loadStatus = "renderdoc.dll was injected by another program (the RenderDoc UI): RenderDoc mode (no DLSS / frame generation)";
		logger::info("[RenderDoc] {}", loadStatus);
		return;
	}
	// (53m) Crash-safety marker (see the header).
	const std::filesystem::path markerPath = GetStartupMarkerPath();
	std::error_code markerEc;
	const bool markerFound = !markerPath.empty() && std::filesystem::exists(markerPath, markerEc);

	// Only load RenderDoc if the user has enabled capture
	if (!enableRenderDocCapture) {
		s_loaded = 0;
		logger::debug("[RenderDoc] RenderDoc capture disabled, skipping initialization");
		// (53m) RenderDoc turned off since the crashed start: the marker has done its job; ticking it again later is a fresh attempt.
		if (markerFound)
			RemoveStartupMarker("RenderDoc capture is off at this start");
		return;
	}

	// (53m) The last start with RenderDoc did not reach kStartupMarkerFrames frames: skip RenderDoc this session so the game starts normally
	// (DLSS / frame generation / ray tracing as usual). The setting is not changed; Retry in the menu deletes the marker.
	if (markerFound) {
		s_loaded = 0;
		skippedAfterCrash = true;
		loadStatus = "not loaded: the last start with RenderDoc crashed (or was closed before the main menu)";
		logger::warn("[RenderDoc] NOT LOADED this session: the startup marker {} is still there, so the last start with RenderDoc crashed or "
					 "was closed before {} frames in the main menu / in game. The game starts normally; \"Enable RenderDoc Capture\" stays on. "
					 "F11 > Debug > RenderDoc > Retry deletes the marker (RenderDoc then loads at the next start).",
			markerPath.string(), kStartupMarkerFrames);
		return;
	}

	// Load RenderDoc only from our expected location. Do not fall back to system PATH.
	std::filesystem::path renderdocPath = GetRenderDocDllPath();
	if (renderdocPath.empty() || !std::filesystem::exists(renderdocPath)) {
		s_loaded = GetModuleHandleW(L"renderdoc.dll") ? 1 : 0;
		loadStatus = std::format("renderdoc.dll not found at {}", renderdocPath.string());
		logger::error("[RenderDoc] Not loaded: {}", loadStatus);
		return;
	}

	// (53m) The marker goes down before renderdoc.dll is loaded (a crash from here on leaves it behind).
	if (!markerPath.empty()) {
		std::error_code dirEc;
		std::filesystem::create_directories(markerPath.parent_path(), dirEc);
		std::ofstream marker(markerPath, std::ios::trunc);
		if (marker) {
			std::time_t now = std::time(nullptr);
			std::tm local{};
			localtime_s(&local, &now);
			char stamp[32]{};
			std::strftime(stamp, sizeof(stamp), "%Y-%m-%d %H:%M:%S", &local);
			marker << "Community Shaders: RenderDoc startup marker, written " << stamp << ".\n"
				   << "Deleted after " << kStartupMarkerFrames << " frames in the main menu or in game. If it is still here at the next start,\n"
				   << "RenderDoc is not loaded for that start (F11 > Debug > RenderDoc > Retry deletes it).\n";
			marker.close();
		}
		if (marker.fail()) {
			logger::warn("[RenderDoc] Could not write the startup marker {} (crash safety off for this start)", markerPath.string());
		} else {
			s_markerPending = true;
			s_markerFrames = 0;
			logger::info("[RenderDoc] Startup marker written: {} (deleted after {} frames in the main menu or in game)", markerPath.string(),
				kStartupMarkerFrames);
		}
	}

	std::wstring widePath = renderdocPath.wstring();
	logger::info("[RenderDoc] Loading renderdoc.dll from {} (before Community Shaders' device hooks)", renderdocPath.string());
	HMODULE moduleHandle = LoadLibraryW(widePath.c_str());

	renderDocModule = moduleHandle;
	s_loaded = GetModuleHandleW(L"renderdoc.dll") ? 1 : 0;
	if (!renderDocModule) {
		loadStatus = std::format("LoadLibrary failed (error {}) for {}", GetLastError(), renderdocPath.string());
		logger::error("[RenderDoc] Not loaded: {}", loadStatus);
		if (!s_loaded && s_markerPending) {  // (53m) no RenderDoc in the process: nothing for the marker to guard
			s_markerPending = false;
			RemoveStartupMarker("renderdoc.dll did not load");
		}
		return;
	}

	// Log RenderDoc DLL version if possible. Prefer the actual loaded module path
	try {
		std::wstring dllPathW;
		// If we had a computed path and it exists, prefer that; otherwise ask the OS for the loaded module filename
		if (!renderdocPath.empty() && std::filesystem::exists(renderdocPath)) {
			dllPathW = renderdocPath.wstring();
		} else {
			wchar_t buf[MAX_PATH]{ 0 };
			if (GetModuleFileNameW((HMODULE)renderDocModule, buf, (DWORD)std::size(buf)) != 0) {
				dllPathW = std::wstring(buf);
			}
		}

		if (!dllPathW.empty()) {
			auto ver = Util::GetDllVersion(dllPathW);
			if (ver.has_value()) {
				logger::info("[RenderDoc] Loaded renderdoc.dll version {} (from {})", Util::GetFormattedVersion(*ver), Util::WStringToString(dllPathW));
			} else {
				logger::info("[RenderDoc] Loaded renderdoc.dll (version unknown) from {}", Util::WStringToString(dllPathW));
			}
		} else {
			logger::info("[RenderDoc] Loaded renderdoc.dll (module path unknown)");
		}
	} catch (...) {
		logger::info("[RenderDoc] Loaded renderdoc.dll (version lookup failed)");
	}

	// Get the API function pointer
	auto RENDERDOC_GetAPI = (pRENDERDOC_GetAPI)GetProcAddress((HMODULE)renderDocModule, "RENDERDOC_GetAPI");
	// (53k) The DLL stays loaded on an API failure: its DllMain already hooked every module (unloading it now would leave dangling IAT
	// entries); the session still runs in RenderDoc mode, only our capture controls are missing.
	if (!RENDERDOC_GetAPI) {
		loadStatus = "loaded, but RENDERDOC_GetAPI is missing (wrong renderdoc.dll?)";
		logger::error("[RenderDoc] {}", loadStatus);
		return;
	}

	// Get the API interface
	int ret = RENDERDOC_GetAPI(eRENDERDOC_API_Version_1_6_0, (void**)&renderDocApi);
	if (ret != 1 || !renderDocApi) {
		renderDocApi = nullptr;
		loadStatus = "loaded, but the 1.6.0 API interface was refused";
		logger::error("[RenderDoc] {}", loadStatus);
		return;
	}

	// Build a base capture file path template including the Skyrim runtime and version so captures are easy to identify
	try {
		auto capturesDir = GetCapturesPath();
		Util::FileHelpers::EnsureDirectoryExists(capturesDir);

		// Format runtime + game version into filename base
		auto runtimeName = std::string{ magic_enum::enum_name(REL::Module::GetRuntime()) };
		auto gameVersion = Util::GetFormattedVersion(REL::Module::get().version());

		// (53k, upstream a9bb7ddd9) RenderDoc numbers captures per process: stamp the session so older captures are not overwritten.
		std::time_t now = std::time(nullptr);
		std::tm local{};
		localtime_s(&local, &now);
		char stamp[32]{};
		std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &local);

		// Build the path using std::filesystem so we don't hardcode separators
		std::filesystem::path fileBase = capturesDir / std::format("Skyrim_{}_{}_{}", runtimeName, gameVersion, stamp);
		renderDocApi->SetCaptureFilePathTemplate(fileBase.string().c_str());
		logger::info("[RenderDoc] Captures go to {}*.rdc", fileBase.string());
	} catch (const std::exception& e) {
		logger::warn("[RenderDoc] Failed to prepare capture directory/template: {}", e.what());
	}

	renderDocApi->MaskOverlayBits(eRENDERDOC_Overlay_None, eRENDERDOC_Overlay_None);
	ApplyCaptureKey();  // (53k) our key instead of RenderDoc's F12 / Print Screen defaults (F12 is the perf JSON)

	// Initialize capture count tracking
	lastCaptureCount = renderDocApi->GetNumCaptures();
	loggedCaptureCount = lastCaptureCount;

	loadStatus = "loaded (renderdoc.dll before the device hooks)";
	logger::info("[RenderDoc] Successfully initialized: {}. RenderDoc mode: native D3D11 swap chain, no DLSS / DLSS-G / RR, FSR -> TAA, ray tracing {}. "
				 "RenderDoc's own log: %TEMP%\\RenderDoc",
		loadStatus, keepRayTracing ? "allowed (Keep Ray Tracing on)" : "not started (Keep Ray Tracing off)");
}

void RenderDoc::ApplyCaptureKey()
{
	if (!renderDocApi)
		return;
	// (53l) RenderDoc's own keys off (its key enum has no numpad keys); our key goes through Menu's hotkey path (OnCaptureKey).
	renderDocApi->SetCaptureKeys(nullptr, 0);
	logger::info("[RenderDoc] Capture key: {} (through the CS hotkey path; RenderDoc's own capture keys are off)", CaptureKeyName(captureKey));
}

std::string RenderDoc::CaptureKeyName(uint32_t a_key)
{
	if (a_key == 0)
		return "none";
	if (a_key >= VK_NUMPAD0 && a_key <= VK_NUMPAD9)
		return std::format("Num {}", a_key - VK_NUMPAD0);
	const char* name = Util::Input::KeyIdToString(a_key);
	return (name && *name) ? std::string(name) : std::format("key 0x{:02X}", a_key);
}

void RenderDoc::OnCaptureKey()
{
	// (53l) Only while RenderDoc is loaded; not while typing (e.g. the capture comment field).
	if (!renderDocApi || captureKey == 0 || ImGui::GetIO().WantTextInput)
		return;
	logger::info("[RenderDoc] Capture key {} pressed", CaptureKeyName(captureKey));
	TriggerCapture();
}

void RenderDoc::Prepass()
{
	LogNewCaptures();  // (53k)
}

void RenderDoc::LogNewCaptures()
{
	// (53k) Each new capture (our button or the capture key) once in the log, with its path. One API call a frame while RenderDoc is loaded.
	if (!renderDocApi)
		return;
	const uint32_t count = renderDocApi->GetNumCaptures();
	for (; loggedCaptureCount < count; ++loggedCaptureCount) {
		lastCapturePath = GetCapturePath(loggedCaptureCount);
		logger::info("[RenderDoc] Capture {} written: {}", loggedCaptureCount + 1, lastCapturePath);
		InvalidateCaptureCache();
	}
}

std::filesystem::path RenderDoc::GetStartupMarkerPath() const
{
	// (53m) Documents\My Games\Skyrim Special Edition\SKSE\CommunityShaders (the CS log folder, next to Perf and Captures): outside the
	// mod manager's virtual Data folder, and never inside the user's settings JSON.
	if (auto dir = logger::log_directory())
		return *dir / "CommunityShaders" / "RenderDocStartup.marker";
	return Util::PathHelpers::GetCommunityShaderPath() / "RenderDocStartup.marker";
}

void RenderDoc::RemoveStartupMarker(const char* a_why)
{
	const auto path = GetStartupMarkerPath();
	std::error_code ec;
	const bool removed = !path.empty() && std::filesystem::remove(path, ec);
	if (ec)
		logger::warn("[RenderDoc] Could not delete the startup marker {}: {}", path.string(), ec.message());
	else if (removed)
		logger::info("[RenderDoc] Startup marker deleted ({}): {}", a_why, path.string());
}

bool RenderDoc::RayTracingAllowed()
{
	return !IsLoaded() || GetSingleton()->keepRayTracing;
}

void RenderDoc::OnGamePresent(HRESULT a_hr)
{
	if (FAILED(a_hr)) {
		NoteDeviceFailure("Present (the game's swap chain)", a_hr, globals::d3d::device, nullptr);
		return;
	}
	if (!s_markerPending)
		return;
	// Frames in the main menu, or in game (not behind the loading screen, the player loaded).
	bool counts = false;
	if (auto* ui = globals::game::ui) {
		if (ui->IsMenuOpen(RE::MainMenu::MENU_NAME)) {
			counts = true;
		} else if (!ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME)) {
			auto* player = RE::PlayerCharacter::GetSingleton();
			counts = player && player->Is3DLoaded();
		}
	}
	if (counts && ++s_markerFrames >= kStartupMarkerFrames) {
		s_markerPending = false;
		GetSingleton()->RemoveStartupMarker("the game ran 300 frames in the main menu or in game with RenderDoc loaded");
	}
}

void RenderDoc::OnForeignPresent(IDXGISwapChain* a_swapChain, const void* a_caller)
{
	static std::atomic<uint32_t> s_count{ 0 };
	if (s_count.fetch_add(1, std::memory_order_relaxed) != 0 || !a_swapChain)
		return;
	DXGI_SWAP_CHAIN_DESC desc{};
	const bool haveDesc = SUCCEEDED(a_swapChain->GetDesc(&desc));
	bool gameDevice = false;
	bool isD3D11 = false;
	ID3D11Device* device = nullptr;
	if (SUCCEEDED(a_swapChain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&device))) && device) {
		isD3D11 = true;
		gameDevice = device == globals::d3d::device;
		device->Release();
	}
	HWND gameWindow = nullptr;
	DXGI_SWAP_CHAIN_DESC gameDesc{};
	if (globals::d3d::swapChain && SUCCEEDED(globals::d3d::swapChain->GetDesc(&gameDesc)))
		gameWindow = gameDesc.OutputWindow;
	logger::warn("[RenderDoc] Present on a swap chain that is not the game's (0x{:X}, the game's is 0x{:X}); our per-frame work skipped it. "
				 "Caller {}, thread {}; window: {}{}; {}x{}; device: {}",
		reinterpret_cast<uintptr_t>(a_swapChain), reinterpret_cast<uintptr_t>(globals::d3d::swapChain), DescribeAddress(a_caller),
		GetCurrentThreadId(), haveDesc ? WindowDescription(desc.OutputWindow) : std::string("GetDesc failed"),
		haveDesc && desc.OutputWindow == gameWindow ? " (the game's window)" : "", haveDesc ? desc.BufferDesc.Width : 0,
		haveDesc ? desc.BufferDesc.Height : 0, isD3D11 ? (gameDevice ? "the game's" : "another D3D11 device") : "not a D3D11 device");
}

void RenderDoc::NoteDeviceFailure(const char* a_call, HRESULT a_hr, ID3D11Device* a_device, const void* a_caller)
{
	static std::atomic<uint32_t> s_failures{ 0 };
	static std::atomic<bool> s_reasonLogged{ false };
	static std::atomic<bool> s_removedLogged{ false };
	constexpr uint32_t kLoggedFailures = 16;
	const uint32_t n = s_failures.fetch_add(1, std::memory_order_relaxed) + 1;
	ID3D11Device* device = a_device ? a_device : globals::d3d::device;
	const bool gameDevice = device && device == globals::d3d::device;
	if (n <= kLoggedFailures)
		logger::warn("[RenderDoc] {} failed: {} (failure #{}, {} device, caller {}){}", a_call, HrName(a_hr), n,
			gameDevice ? "the game's" : "another", a_caller ? DescribeAddress(a_caller) : std::string("-"),
			n == kLoggedFailures ? "; later failures are not logged" : "");
	if (!device || s_removedLogged.load(std::memory_order_relaxed))
		return;
	const HRESULT reason = device->GetDeviceRemovedReason();
	const bool first = !s_reasonLogged.exchange(true);
	if (first)
		logger::warn("[RenderDoc] First failed Present / Create: GetDeviceRemovedReason() = {}{}", HrName(reason),
			reason == S_OK ? " (the device itself is fine at this point; the call was refused)" : "");
	if (FAILED(reason) && !s_removedLogged.exchange(true) && !first)  // (on the first failure the line above already has it)
		logger::error("[RenderDoc] The graphics device was removed: GetDeviceRemovedReason() = {}, noticed at {} (failure #{})", HrName(reason),
			a_call, n);
}

void RenderDoc::DrawSettings()
{
	// Track section visibility for intelligent cache refreshing
	bool isSectionVisible = false;

	// Include enable toggle and annotation forcing logic here
	bool prevRenderDocCapture = enableRenderDocCapture;
	if (ImGui::Checkbox("Enable RenderDoc Capture", &enableRenderDocCapture)) {
		if (enableRenderDocCapture && !prevRenderDocCapture) {
			globals::state->useFrameAnnotations = globals::state->frameAnnotations;
			globals::state->frameAnnotations = true;
		}
		if (!enableRenderDocCapture && prevRenderDocCapture) {
			globals::state->frameAnnotations = globals::state->useFrameAnnotations;
		}
	}

	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Enable RenderDoc frame capture for providing debug captures to the Community Shaders team.");
		ImGui::Text("Enabling capture will force-enable frame annotations for easier debugging and will restore the previous setting when disabled.");
		// (53k) RenderDoc mode
		ImGui::Text("Needs a restart (RenderDoc is loaded at startup, before the game's graphics device is made).");
		ImGui::Text("While it is loaded: no DLSS, DLSS-G frame generation or Ray Reconstruction, no FSR (TAA instead), no Streamline;");
		ImGui::Text("  the game presents through its own D3D11 swap chain, so a capture holds the whole D3D11 frame. Ray tracing does not start");
		ImGui::Text("  unless \"RenderDoc: Keep Ray Tracing\" is ticked (its D3D12 work is never in a capture).");
		ImGui::Text("Captures: the capture key below or the Create Capture button; files in Documents\\My Games\\Skyrim Special Edition\\SKSE\\");
		ImGui::Text("  CommunityShaders\\Captures. If the game crashes: CommunityShaders.log and the logs in %%TEMP%%\\RenderDoc.");
		ImGui::Text("If a start with RenderDoc crashes, the next start skips RenderDoc by itself (the game starts normally); Retry below tries again.");
	}
	// (53m) Ray tracing in RenderDoc mode.
	ImGui::Checkbox("RenderDoc: Keep Ray Tracing", &keepRayTracing);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Off (default): while RenderDoc is loaded, ray tracing does not start (no D3D12 device in the session), so a RenderDoc");
		ImGui::Text("  start is as simple as it can be. The game's shadow maps and screen-space effects are used instead.");
		ImGui::Text("On: ray tracing starts as usual; its D3D12 work is not in a capture (its results appear as inputs of the D3D11 passes).");
		ImGui::Text("Only matters while RenderDoc is loaded. Ticked during a session: press Try Again on the Ray Tracing page (or restart).");
	}
	// (53m) Crash safety: the last start with RenderDoc did not get through.
	if (skippedAfterCrash) {
		const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
		if (!retryArmed) {
			ImGui::TextColored(palette.Warning, "RenderDoc was not loaded because the last start with it crashed; press Retry to try again.");
			ImGui::SameLine();
			if (ImGui::SmallButton("Retry")) {
				RemoveStartupMarker("Retry pressed in the menu");
				retryArmed = true;
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Deletes the crash marker. RenderDoc then loads at the next start (restart the game).");
				ImGui::Text("If that start crashes again, the start after it skips RenderDoc again.");
			}
		} else {
			ImGui::TextColored(palette.RestartNeeded, "Retry armed: RenderDoc loads at the next start (restart the game).");
		}
	}
	// (53k) Status and capture key.
	if (IsLoaded() || !loadStatus.empty())
		ImGui::TextWrapped("Status: %s", loadStatus.empty() ? (IsLoaded() ? "renderdoc.dll is loaded" : "not loaded") : loadStatus.c_str());
	if (IsLoaded())  // (53m)
		ImGui::TextWrapped("Ray Tracing this session: %s", keepRayTracing ?
		                                                       "allowed (Keep Ray Tracing is on; its D3D12 work is not in captures)" :
		                                                       "not started (Keep Ray Tracing is off; the game's shadow maps are used)");
	{
		// (53l) Any key, numpad included (as the F7 / F12 key rows); Esc keeps the old one.
		ImGui::PushID("RenderDocCaptureKey");
		ImGui::TextUnformatted("Capture Key:");
		ImGui::SameLine();
		const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;
		if (capturingCaptureKey) {
			ImGui::TextColored(palette.CurrentHotkey, "press a key... (Esc = keep)");
		} else {
			ImGui::TextColored(palette.CurrentHotkey, "%s", CaptureKeyName(captureKey).c_str());
			ImGui::SameLine();
			if (ImGui::SmallButton("Change"))
				capturingCaptureKey = true;
			ImGui::SameLine();
			if (ImGui::SmallButton("Default"))
				captureKey = kDefaultCaptureKey;
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Captures the next frame (default Num 1, the 1 on the number pad). F12 stays the performance JSON, F6 - F11 their own tools.");
			ImGui::Text("Avoid keys the game or another tool already uses: the game still gets the key.");
		}
		ImGui::PopID();
	}
	if (!lastCapturePath.empty())
		ImGui::TextWrapped("Last capture: %s", lastCapturePath.c_str());

	// The rest of the UI renders only when capture is active
	bool renderDocCaptureEnabled = enableRenderDocCapture;
	bool renderDocActive = IsAvailable();

	const auto& themeSettings = Menu::GetSingleton()->GetTheme();

	if (renderDocCaptureEnabled && !renderDocActive) {
		if (!skippedAfterCrash)  // (53m) the crash notice above says why instead
			ImGui::TextColored(themeSettings.StatusPalette.RestartNeeded, "Requires restart to enable RenderDoc capture.");
		return;
	}

	if (!renderDocCaptureEnabled && renderDocActive) {
		ImGui::TextColored(themeSettings.StatusPalette.Warning, "Requires restart to disable RenderDoc capture, performance will be severely impacted.");
		return;
	}

	if (renderDocCaptureEnabled && renderDocActive) {
		isSectionVisible = true;
		// Capture Control Section
		{
			auto captureSection = Util::SectionWrapper("Capture Control", "Manual capture creation and basic controls");
			if (captureSection) {
				ImGui::TextColored(themeSettings.StatusPalette.InfoColor, "RenderDoc capture is active.");
				ImGui::SameLine();

				std::string enabledFeaturesPreview;
				for (auto* feat : Feature::GetFeatureList()) {
					if (!feat->loaded)
						continue;

					std::string ver = feat->version.empty() ? std::string("<unknown>") : feat->version;
					if (!enabledFeaturesPreview.empty())
						enabledFeaturesPreview += '\n';
					enabledFeaturesPreview += std::format("- {} ({})", feat->GetShortName(), ver);
				}

				// Comments input for next capture
				static char commentsBuffer[kCommentsBufferSize] = { 0 };

				ImGui::InputTextWithHint("##CaptureComments", "Additional comments for next capture (optional)", commentsBuffer, sizeof(commentsBuffer));
				if (ImGui::IsItemHovered()) {
					ImGui::SetTooltip("Additional comments will be appended to automatic metadata and embedded in the .rdc file");
				}

				if (ImGui::Button("Create Capture")) {
					// Check available disk space before allowing capture
					try {
						auto capturesDir = GetCapturesDirectory();
						std::error_code ec;
						uint64_t freeSpace = std::filesystem::space(capturesDir, ec).available;
						if (ec) {
							logger::warn("[RenderDoc] Failed to check available space in '{}': {}", capturesDir, ec.message());
							freeSpace = 0;
						}

						if (freeSpace < kMinCaptureSpaceBytes) {
							ImGui::OpenPopup("Not enough disk space##RenderDoc");
						} else {
							// Set comments if provided
							if (strlen(commentsBuffer) > 0) {
								// Build complete comments with automatic metadata plus user input
								std::string userComments = std::string(commentsBuffer);

								std::string completeComments = BuildAutomaticCaptureComments(userComments);

								SetPendingCaptureComments(completeComments);
								memset(commentsBuffer, 0, sizeof(commentsBuffer));  // Clear the buffer
							}

							// Actual capture logic
							logger::info("[RenderDoc] Manual capture triggered by user");
							TriggerCapture();
						}
					} catch (const std::exception& e) {
						logger::error("[RenderDoc] Exception during capture logic: {}", e.what());
					}
				}

				if (ImGui::BeginPopup("Not enough disk space##RenderDoc")) {
					ImGui::Text("Not enough free disk space to create a capture.");
					ImGui::Text("At least {} MB of free space is required.", kMinCaptureSpaceBytes / (1024 * 1024));
					if (ImGui::Button("OK")) {
						ImGui::CloseCurrentPopup();
					}
					ImGui::EndPopup();
				}

				ImGui::SameLine();
				if (ImGui::Button("Open Capture Directory")) {
					// Open the directory where captures are saved
					try {
						auto capturesDir = GetCapturesDirectory();
						ShellExecuteA(nullptr, "open", capturesDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
					} catch (const std::exception& e) {
						logger::error("[RenderDoc] Exception while trying to open captures directory: {}", e.what());
					}
				}

				ImGui::TextDisabled("Capture Directory: %s", GetCapturesDirectory().c_str());
				if (ImGui::IsItemHovered()) {
					ImGui::SetTooltip("Right-click to copy the directory path.");
				}

				if (ImGui::BeginPopupContextItem()) {
					if (ImGui::MenuItem("Copy Directory Path")) {
						// Copy the captures directory path to clipboard
						try {
							auto capturesDir = GetCapturesDirectory();
							ImGui::SetClipboardText(capturesDir.c_str());
							logger::info("[RenderDoc] Copied captures directory path to clipboard: {}", capturesDir);
						} catch (const std::exception& e) {
							logger::error("[RenderDoc] Exception while copying directory path: {}", e.what());
						}
					}
					ImGui::EndPopup();
				}
			}
		}

		// Disk Usage Section
		{
			auto diskSection = Util::SectionWrapper("Disk Usage", "Monitor capture storage usage");
			if (diskSection) {
				uint32_t diskUsageMB = CalculateCapturesDiskUsage();
				float diskUsageGB = static_cast<float>(diskUsageMB) / 1024.0f;

				// Use color-coded value display for disk usage
				Util::ColorCodedValueConfig diskUsageConfig = Util::ColorCodedValueConfig::HighIsBad(0.1f, 1.0f, 5.0f);
				diskUsageConfig.tooltipText = "Total size of all capture files in the captures directory";

				Util::DrawColorCodedValue("Capture Size", diskUsageGB, std::format("{:.2f} GB", diskUsageGB), diskUsageConfig);

				if (diskUsageMB > 0) {
					ImGui::SameLine();
					if (ImGui::Button("Clear All Captures")) {
						ImGui::OpenPopup("Confirm Clear Captures##RenderDoc");
					}
				}

				if (ImGui::BeginPopup("Confirm Clear Captures##RenderDoc")) {
					ImGui::Text("Are you sure you want to delete all capture files?");
					ImGui::Text("This will permanently remove %u MB of capture data.", diskUsageMB);
					ImGui::Separator();

					if (ImGui::Button("Yes, Delete All")) {
						ClearFrameCaptures();
						ImGui::CloseCurrentPopup();
					}
					ImGui::SameLine();
					if (ImGui::Button("Cancel")) {
						ImGui::CloseCurrentPopup();
					}
					ImGui::EndPopup();
				}
			}
		}

		// Capture Files Section
		{
			auto filesSection = Util::SectionWrapper("Capture Files", "View and manage individual capture files");
			if (filesSection) {
				// Get cached capture files (auto-refreshes every 5 seconds)
				const auto& captureFiles = GetCachedCaptureFiles();

				// Refresh button
				if (ImGui::Button("Refresh List")) {
					ClearFailedDeletions();
					RefreshCaptureFileCache();
				}

				ImGui::SameLine();
				ImGui::TextDisabled("(%zu files)", captureFiles.size());

				if (captureFiles.empty()) {
					ImGui::TextDisabled("No capture files found.");
				} else {
					// Display custom table with double-click and hover support
					if (ImGui::BeginTable("##RenderDocCaptures", 3, ImGuiTableFlags_Borders | ImGuiTableFlags_RowBg | ImGuiTableFlags_Sortable | ImGuiTableFlags_SortTristate)) {
						// Setup headers
						ImGui::TableSetupColumn("Filename", ImGuiTableColumnFlags_DefaultSort);
						ImGui::TableSetupColumn("Size");
						ImGui::TableSetupColumn("Created", ImGuiTableColumnFlags_DefaultSort | ImGuiTableColumnFlags_PreferSortDescending);
						ImGui::TableHeadersRow();

						// Create a sorted copy of the capture files for display
						static std::vector<CaptureFileInfo> sortedCaptureFiles;
						static std::chrono::steady_clock::time_point sortedCacheLastUpdate = std::chrono::steady_clock::time_point::min();
						static ImGuiTableSortSpecs* sortSpecs = nullptr;

						// Update sorted copy if cache has been refreshed or sorting specs changed
						bool needsSortUpdate = (cacheLastUpdate != sortedCacheLastUpdate) || (sortedCaptureFiles.size() != cachedCaptureFiles.size());

						// Handle sorting
						if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs()) {
							sortSpecs = specs;
							if (specs->SpecsDirty || needsSortUpdate) {
								// Copy the current cache and sort it
								sortedCaptureFiles = cachedCaptureFiles;
								std::sort(sortedCaptureFiles.begin(), sortedCaptureFiles.end(),
									[specs](const CaptureFileInfo& a, const CaptureFileInfo& b) {
										for (int i = 0; i < specs->SpecsCount; ++i) {
											const ImGuiTableColumnSortSpecs* spec = &specs->Specs[i];
											int col = spec->ColumnIndex;
											bool ascending = spec->SortDirection == ImGuiSortDirection_Ascending;

											int cmp = 0;
											switch (col) {
											case 0:  // Filename
												cmp = a.filename.compare(b.filename);
												break;
											case 1:  // Size
												cmp = (a.fileSize < b.fileSize) ? -1 : (a.fileSize > b.fileSize) ? 1 :
											                                                                       0;
												break;
											case 2:  // Created (time)
												cmp = (a.lastWriteTime < b.lastWriteTime) ? -1 : (a.lastWriteTime > b.lastWriteTime) ? 1 :
											                                                                                           0;
												break;
											}

											if (cmp != 0) {
												return ascending ? (cmp < 0) : (cmp > 0);
											}
										}
										return false;
									});

								specs->SpecsDirty = false;
								sortedCacheLastUpdate = cacheLastUpdate;
							}
						} else if (needsSortUpdate) {
							// No sorting specs, just copy the cache (newest first by default)
							sortedCaptureFiles = cachedCaptureFiles;
							sortedCacheLastUpdate = cacheLastUpdate;
						}

						// Display rows from the sorted copy
						for (size_t i = 0; i < sortedCaptureFiles.size(); ++i) {
							const auto& file = sortedCaptureFiles[i];
							ImGui::TableNextRow();

							// Filename column with double-click and hover
							ImGui::TableSetColumnIndex(0);
							bool isSelected = false;

							// Push red color for failed deletions
							if (file.deletionFailed) {
								ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(255, 100, 100, 255));  // Red text for failed deletions
							}

							if (ImGui::Selectable(file.filename.c_str(), isSelected, ImGuiSelectableFlags_AllowDoubleClick)) {
								if (ImGui::IsMouseDoubleClicked(0)) {
									// Double-clicked - open the file
									try {
										ShellExecuteW(nullptr, L"open", file.fullPath.wstring().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
										logger::info("[RenderDoc] Opened capture file: {}", file.fullPath.string());
									} catch (const std::exception& e) {
										logger::error("[RenderDoc] Failed to open capture file '{}': {}", file.fullPath.string(), e.what());
									}
								}
							}

							// Pop color if we pushed it
							if (file.deletionFailed) {
								ImGui::PopStyleColor();
							}

							// Hover tooltip for filename
							if (ImGui::IsItemHovered()) {
								// Calculate time ago dynamically for tooltip
								std::string currentTimeAgo = Util::FormatTimeAgo(file.lastWriteTime);
								std::string tooltip = std::format("File: {}\nSize: {}\nCreated: {}",
									file.fullPath.string(), file.sizeStr, currentTimeAgo);

								// Add deletion error message if applicable
								if (file.deletionFailed && !file.deletionErrorMessage.empty()) {
									tooltip += std::format("\n\nDeletion Failed: {}", file.deletionErrorMessage);
								}

								ImGui::SetTooltip("%s", tooltip.c_str());
							}

							// Size column
							ImGui::TableSetColumnIndex(1);
							ImGui::TextUnformatted(file.sizeStr.c_str());

							// Created column - calculate time ago dynamically
							ImGui::TableSetColumnIndex(2);
							std::string currentTimeAgo = Util::FormatTimeAgo(file.lastWriteTime);
							ImGui::TextUnformatted(currentTimeAgo.c_str());
						}

						ImGui::EndTable();
					}

					ImGui::TextDisabled("Double-click a filename to open the capture file");
					ImGui::TextDisabled("Hover over filenames for file details");
				}
			}
		}

		// Intelligent cache refreshing: refresh when section becomes visible
		if (isSectionVisible && !wasSectionVisible) {
			InvalidateCaptureCache();
		}
		wasSectionVisible = isSectionVisible;
	}
}

std::string RenderDoc::GetCapturesDirectory() const
{
	auto path = GetCapturesPath();
	Util::FileHelpers::EnsureDirectoryExists(path);
	return path.string();
}

uint32_t RenderDoc::CalculateCapturesDiskUsage()
{
	try {
		auto path = GetCapturesPath();
		// Accumulate the total size of all capture files in the directory
		uint64_t totalSize = 0;
		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
			if (ec) {
				logger::warn("[RenderDoc] Failed to iterate captures directory '{}': {}", path.string(), ec.message());
				break;
			}

			if (IsCaptureFile(entry)) {  // (53k) .rdc only
				totalSize += entry.file_size(ec);
				if (ec) {
					logger::warn("[RenderDoc] Failed to get file size for '{}': {}", entry.path().string(), ec.message());
				}
			}
		}

		return static_cast<uint32_t>(totalSize / (1024 * 1024));  // Return size in MB
	} catch (const std::exception& e) {
		logger::error("[RenderDoc] Exception in CalculateCapturesDiskUsage: {}", e.what());
		return 0;
	}
}

void RenderDoc::ClearFrameCaptures()
{
	try {
		auto path = GetCapturesPath();

		// Clear previous failed deletion tracking for a fresh start
		failedDeletions.clear();

		// Remove all files in the captures directory using safe deletion
		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(path, ec)) {
			if (ec) {
				logger::warn("[RenderDoc] Failed to iterate captures directory '{}': {}", path.string(), ec.message());
				break;
			}

			if (IsCaptureFile(entry)) {  // (53k) .rdc only
				// Use safe delete with proper error handling and logging
				auto deleteResult = Util::FileHelpers::SafeDelete(entry.path().string(), "capture file");
				if (!deleteResult.success) {
					logger::warn("[RenderDoc] Failed to delete capture file '{}': {}", entry.path().string(), deleteResult.errorMessage);

					// Track this file as failed deletion
					failedDeletions[entry.path()] = deleteResult.errorMessage;
				}
			}
		}

		// Invalidate cache to refresh the UI and show failed deletions
		InvalidateCaptureCache();
	} catch (const std::exception& e) {
		logger::error("[RenderDoc] Exception in ClearFrameCaptures: {}", e.what());
	}
}

std::filesystem::path RenderDoc::GetCapturesPath() const
{
	// (53k) Documents\My Games\Skyrim Special Edition\SKSE\CommunityShaders\Captures (next to Perf), not inside the mod's Data folder.
	if (auto dir = logger::log_directory())
		return *dir / "CommunityShaders" / "Captures";
	return Util::PathHelpers::GetCommunityShaderPath() / "Captures";
}

std::filesystem::path RenderDoc::GetRenderDocDllPath() const
{
	// RenderDoc DLL should be in Data/Renderdoc/
	return Util::PathHelpers::GetDataPath() / "Renderdoc" / "renderdoc.dll";
}

void RenderDoc::SetupResources()
{
	// RenderDoc doesn't need any D3D resources
}

void RenderDoc::SaveSettings(json& o_json)
{
	o_json["Enable RenderDoc Capture"] = enableRenderDocCapture;
	// (53l) A virtual-key code under a new name; the 53k index key ("Capture Key") is dropped, so its migration below runs once.
	o_json["Capture Key VK"] = captureKey;
	o_json["Keep Ray Tracing"] = keepRayTracing;  // (53m)
	if (o_json.is_object())
		o_json.erase("Capture Key");
}

void RenderDoc::LoadSettings(json& o_json)
{
	if (o_json.contains("Keep Ray Tracing") && o_json["Keep Ray Tracing"].is_boolean())  // (53m)
		keepRayTracing = o_json["Keep Ray Tracing"];
	if (o_json.contains("Enable RenderDoc Capture") && o_json["Enable RenderDoc Capture"].is_boolean()) {
		enableRenderDocCapture = o_json["Enable RenderDoc Capture"];
	}
	if (o_json.contains("Capture Key VK") && o_json["Capture Key VK"].is_number_integer()) {
		const int vk = o_json["Capture Key VK"].get<int>();
		captureKey = (vk >= 0 && vk < 256) ? static_cast<uint32_t>(vk) : kDefaultCaptureKey;  // (53l)
	} else if (o_json.contains("Capture Key") && o_json["Capture Key"].is_number_integer()) {
		// (53l) The 53k menu index (Home / Pause / Insert / Print Screen): Home (its default) becomes Num 1, the others keep their key.
		constexpr uint32_t kOld[] = { kDefaultCaptureKey, VK_PAUSE, VK_INSERT, VK_SNAPSHOT };
		captureKey = kOld[std::clamp(o_json["Capture Key"].get<int>(), 0, 3)];
		logger::info("[RenderDoc] Capture key migrated from the 53k setting: {}", CaptureKeyName(captureKey));
	}
}

void RenderDoc::RestoreDefaultSettings()
{
	enableRenderDocCapture = false;
	captureKey = kDefaultCaptureKey;
	keepRayTracing = false;  // (53m)
}

void RenderDoc::ClearShaderCache()
{
	// RenderDoc doesn't have shaders to clear
}

void RenderDoc::RefreshCaptureFileCache()
{
	cachedCaptureFiles.clear();
	cacheValid = false;

	try {
		auto capturesPath = GetCapturesPath();
		std::error_code ec;
		for (const auto& entry : std::filesystem::directory_iterator(capturesPath, ec)) {
			if (ec || !IsCaptureFile(entry))  // (53k) .rdc only
				continue;

			CaptureFileInfo info;
			info.fullPath = entry.path();
			info.filename = entry.path().filename().string();
			info.fileSize = entry.file_size(ec);
			if (ec)
				continue;

			info.sizeStr = Util::FormatFileSize(info.fileSize);

			info.lastWriteTime = entry.last_write_time(ec);

			// Check if this file previously failed to delete
			auto failedIt = failedDeletions.find(info.fullPath);
			if (failedIt != failedDeletions.end()) {
				info.deletionFailed = true;
				info.deletionErrorMessage = failedIt->second;
			}

			cachedCaptureFiles.push_back(info);
		}

		// Sort by modification time (newest first)
		std::sort(cachedCaptureFiles.begin(), cachedCaptureFiles.end(),
			[](const CaptureFileInfo& a, const CaptureFileInfo& b) {
				return a.lastWriteTime > b.lastWriteTime;
			});

		cacheLastUpdate = std::chrono::steady_clock::now();
		cacheValid = true;

		// Apply automatic comments to any new captures
		ApplyAutomaticCommentsToNewCaptures();
	} catch (const std::exception& e) {
		logger::warn("[RenderDoc] Failed to refresh capture file cache: {}", e.what());
		cacheValid = false;
	}
}

const std::vector<CaptureFileInfo>& RenderDoc::GetCachedCaptureFiles()
{
	// Check if cache needs refresh (invalidate after 5 seconds or if not valid)
	auto now = std::chrono::steady_clock::now();
	auto cacheAge = now - cacheLastUpdate;
	auto maxAge = std::chrono::seconds(kCacheRefreshIntervalSeconds);

	if (!cacheValid || cacheAge > maxAge) {
		RefreshCaptureFileCache();
	}

	return cachedCaptureFiles;
}

void RenderDoc::InvalidateCaptureCache()
{
	cacheValid = false;
	cacheLastUpdate = std::chrono::steady_clock::time_point::min();
}

void RenderDoc::TriggerCapture()
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot trigger capture - RenderDoc API not available");
		return;
	}

	logger::info("[RenderDoc] Triggering immediate capture");
	renderDocApi->TriggerCapture();

	// Invalidate cache so it refreshes when next accessed (capture should appear in list)
	InvalidateCaptureCache();
}

void RenderDoc::SetCaptureFilePathTemplate(const std::string& a_template)
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot set capture template - RenderDoc API not available");
		return;
	}

	renderDocApi->SetCaptureFilePathTemplate(a_template.c_str());
	logger::info("[RenderDoc] Set capture file path template to: {}", a_template);
}

bool RenderDoc::IsCapturing() const
{
	if (!renderDocApi)
		return false;

	// RenderDoc API doesn't have a direct IsCapturing method, but we can check if captures are enabled
	return enableRenderDocCapture && renderDocApi != nullptr;
}

std::string RenderDoc::GetCapturePath(uint32_t a_index)
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot get capture path - RenderDoc API not available");
		return "";
	}

	uint32_t numCaptures = renderDocApi->GetNumCaptures();
	if (a_index >= numCaptures) {
		logger::warn("[RenderDoc] Capture index {} out of range ({} captures available)", a_index, numCaptures);
		return "";
	}

	// Get the required buffer size first
	uint32_t pathLength = 0;
	uint32_t result = renderDocApi->GetCapture(a_index, nullptr, &pathLength, nullptr);
	if (result == 0 || pathLength == 0) {
		logger::warn("[RenderDoc] Failed to get capture path length for index {}", a_index);
		return "";
	}

	// Allocate buffer and get the path
	std::vector<char> pathBuffer(pathLength + 1, 0);
	result = renderDocApi->GetCapture(a_index, pathBuffer.data(), &pathLength, nullptr);
	if (result == 0) {
		logger::warn("[RenderDoc] Failed to get capture path for index {}", a_index);
		return "";
	}

	return std::string(pathBuffer.data());
}

uint32_t RenderDoc::GetNumCaptures() const
{
	if (!renderDocApi)
		return 0;
	return renderDocApi->GetNumCaptures();
}

void RenderDoc::SetPendingCaptureComments(std::string a_comments)
{
	std::lock_guard<std::mutex> lock(pendingCommentsMutex);
	pendingCaptureComments = std::move(a_comments);
	logger::info("[RenderDoc] Set pending capture comments: {}", pendingCaptureComments);
}

void RenderDoc::ApplyPendingCaptureComments(uint32_t a_index)
{
	if (!renderDocApi) {
		logger::warn("[RenderDoc] Cannot apply capture comments - RenderDoc API not available");
		return;
	}

	std::lock_guard<std::mutex> lock(pendingCommentsMutex);
	if (pendingCaptureComments.empty()) {
		return;
	}

	uint32_t numCaptures = renderDocApi->GetNumCaptures();
	if (a_index >= numCaptures) {
		logger::warn("[RenderDoc] Cannot apply comments to capture {} - index out of range ({} captures available)", a_index, numCaptures);
		return;
	}

	// Get the capture file path
	std::string capturePath = GetCapturePath(a_index);
	if (capturePath.empty()) {
		logger::warn("[RenderDoc] Cannot get capture path for index {}", a_index);
		return;
	}

	// Use RenderDoc's built-in SetCaptureFileComments API to embed comments in the .rdc file
	renderDocApi->SetCaptureFileComments(capturePath.c_str(), pendingCaptureComments.c_str());
	logger::info("[RenderDoc] Applied comments to capture {}: {}", a_index, pendingCaptureComments);

	pendingCaptureComments.clear();
}

std::string RenderDoc::BuildAutomaticCaptureComments(const std::string& userComments) const
{
	std::string comments;

	// Runtime information
	auto runtime = REL::Module::GetRuntime();
	auto runtimeName = std::string{ magic_enum::enum_name(runtime) };
	auto gameVersion = Util::GetFormattedVersion(REL::Module::get().version());
	comments += std::format("Skyrim {} {}\n", runtimeName, gameVersion);

	// Plugin version
	auto pluginVersion = Util::GetFormattedVersion(Plugin::VERSION);
	comments += std::format("Community Shaders {}\n", pluginVersion);

	// Enabled features
	const auto& features = Feature::GetFeatureList();
	std::vector<std::string> enabledFeatures;
	for (auto* feature : features) {
		if (feature->loaded) {
			std::string featVersion = feature->version.empty() ? "unknown" : feature->version;
			enabledFeatures.push_back(std::format("{} ({})", feature->GetShortName(), featVersion));
		}
	}

	// Sort features alphabetically for easier comparison
	std::sort(enabledFeatures.begin(), enabledFeatures.end());

	if (!enabledFeatures.empty()) {
		comments += "Enabled Features:\n";
		for (const auto& feature : enabledFeatures) {
			comments += std::format("- {}\n", feature);
		}
	}

	// Add user comments if provided
	if (!userComments.empty()) {
		comments += "\nUser Comments:\n";
		comments += userComments;
	}

	return comments;
}

void RenderDoc::ApplyAutomaticCommentsToNewCaptures()
{
	if (!renderDocApi) {
		return;
	}

	uint32_t numCaptures = renderDocApi->GetNumCaptures();
	if (numCaptures <= lastCaptureCount) {
		return;  // No new captures
	}

	// Check for pending user comments and apply them to the first new capture
	std::string userComments;
	{
		std::lock_guard<std::mutex> lock(pendingCommentsMutex);
		if (!pendingCaptureComments.empty()) {
			userComments = std::move(pendingCaptureComments);
			pendingCaptureComments.clear();
		}
	}

	// Build automatic comments for new captures
	std::string automaticComments = BuildAutomaticCaptureComments("");

	// Apply comments to new captures: user comments to first capture, automatic to others
	for (uint32_t i = lastCaptureCount; i < numCaptures; ++i) {
		std::string capturePath = GetCapturePath(i);
		if (!capturePath.empty()) {
			// Use user comments for the first new capture, automatic for subsequent ones
			const std::string& commentsToApply = (i == lastCaptureCount && !userComments.empty()) ? userComments : automaticComments;
			renderDocApi->SetCaptureFileComments(capturePath.c_str(), commentsToApply.c_str());
			logger::info("[RenderDoc] Applied comments to capture {}: {}", i, commentsToApply);
		}
	}

	lastCaptureCount = numCaptures;
}

std::string RenderDoc::GetOverlayWarningMessage() const
{
	// (53l) The real capture key (53k still named RenderDoc's old F12 / Print Screen defaults).
	return std::format(
		"WARNING: RenderDoc capture is active, performance will be severely impacted.\n"
		"Upscaling and Framegeneration may be incompatible.\n"
		"Press {} or the Create Capture button in the RenderDoc feature settings.\n"
		"Disable RenderDoc capture in the RenderDoc feature settings.",
		CaptureKeyName(captureKey));
}

void RenderDoc::ClearFailedDeletions()
{
	failedDeletions.clear();
	logger::info("[RenderDoc] Cleared failed deletion tracking");
}
