#pragma once

#include "Feature.h"
#include <filesystem>
#include <mutex>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

using json = nlohmann::json;

// Forward declarations
struct ID3D11Device;
struct RENDERDOC_API_1_6_0;

// Structure to hold capture file information for UI display
struct CaptureFileInfo
{
	std::string filename;
	std::string sizeStr;
	uint64_t fileSize;
	std::filesystem::file_time_type lastWriteTime;
	std::filesystem::path fullPath;
	bool deletionFailed = false;
	std::string deletionErrorMessage;
};

class RenderDoc : public Feature
{
public:
	static RenderDoc* GetSingleton();

	// Core RenderDoc functionality
	bool IsAvailable() const { return renderDocApi != nullptr; }
	/// The persisted enable setting. Unlike IsAvailable() this is valid as soon as
	/// State::Load has run, i.e. before any feature's Load() -- which is what makes it the
	/// right gate for load-order-sensitive decisions like skipping the Streamline
	/// interposer (Upscaling loads before RenderDoc in the feature list).
	bool IsCaptureEnabled() const { return enableRenderDocCapture; }
	/// (53k, upstream 15dc9d0de) renderdoc.dll is in the process, loaded by us (EarlyLoad) or injected by the RenderDoc UI. Fixed once
	/// EarlyLoad ran (before any IAT patch and any feature Load); before that it asks the OS each time.
	static bool IsLoaded();
	/// (53k) RenderDoc mode: called from SKSEPlugin_Load right after State::Load (the setting is known), BEFORE Hooks::InstallEarlyHooks and
	/// every feature's Load() patch SkyrimSE.exe's IAT -- RenderDoc's DllMain overwrites every matching IAT slot, so loading it later orphaned our
	/// device-creation hooks. Our later PatchIAT calls then chain on top of RenderDoc's hooks.
	void EarlyLoad();
	void TriggerCapture();
	void SetCaptureFilePathTemplate(const std::string& a_template);
	std::string GetCapturesDirectory() const;
	bool IsCapturing() const;
	std::string GetCapturePath(uint32_t a_index);
	uint32_t GetNumCaptures() const;
	uint32_t CalculateCapturesDiskUsage();
	void ClearFrameCaptures();
	void SetPendingCaptureComments(std::string a_comments);
	void ApplyPendingCaptureComments(uint32_t a_index);

	// Feature overrides
	std::string GetName() override { return "RenderDoc"; }
	std::string GetShortName() override { return "RenderDoc"; }
	std::string_view GetCategory() const override { return "Debug"; }
	bool IsCore() const override { return true; }
	bool IsInMenu() const override { return true; }
	std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { "In-application RenderDoc capture support and convenience UI.", { "Attach comments to captures that appear in RenderDoc UI", "Open captures folder", "Capture file management" } };
	}
	bool SupportsVR() override { return true; }
	std::string_view GetShaderDefineName() override { return ""; }
	bool HasShaderDefine(RE::BSShader::Type) override { return false; };

	// Settings & UI
	void DrawSettings() override;
	void RestoreDefaultSettings() override;
	void LoadSettings(json& o_json) override;
	void SaveSettings(json& o_json) override;

	// Resources
	void SetupResources() override;
	void ClearShaderCache() override;

	// Lifecycle
	void Load() override;
	void Prepass() override;  // (53k) logs each new capture's path

	// Helper methods
	std::filesystem::path GetCapturesPath() const;
	std::filesystem::path GetRenderDocDllPath() const;
	std::string BuildAutomaticCaptureComments(const std::string& userComments) const;
	void ApplyAutomaticCommentsToNewCaptures();
	void ClearFailedDeletions();

	/**
	 * Gets the warning message to display when RenderDoc capture is active
	 * @return Formatted warning message for overlay display
	 */
	std::string GetOverlayWarningMessage() const;

private:
	// Cache management for capture files
	void RefreshCaptureFileCache();
	const std::vector<CaptureFileInfo>& GetCachedCaptureFiles();
	void InvalidateCaptureCache();  // Force cache refresh

public:
	RenderDoc() = default;
	~RenderDoc() = default;

	// Delete copy/move operations
	RenderDoc(const RenderDoc&) = delete;
	RenderDoc& operator=(const RenderDoc&) = delete;
	RenderDoc(RenderDoc&&) = delete;
	RenderDoc& operator=(RenderDoc&&) = delete;

	// RenderDoc library and API
	void* renderDocModule = nullptr;
	RENDERDOC_API_1_6_0* renderDocApi = nullptr;

	// Pending comments to attach to the next capture (applied when a new capture is detected)
	std::string pendingCaptureComments;
	mutable std::mutex pendingCommentsMutex;

	// RenderDoc capture enable setting
	bool enableRenderDocCapture = false;
	// (53k) Our capture key (never F12 = perf JSON, nor F6 / F7 / F8 / F9 / F10 / F11). (53l) A Windows virtual-key code, default Numpad 1
	// (RenderDoc's own SetCaptureKeys has no numpad keys): RenderDoc's keys are turned off (SetCaptureKeys(nullptr, 0)) and Menu's hotkey
	// path calls OnCaptureKey on its release. 0 = none. Rebound in the menu like the F7 / F12 keys (capturingCaptureKey; Esc = keep).
	static constexpr uint32_t kDefaultCaptureKey = 0x61;  // VK_NUMPAD1
	uint32_t captureKey = kDefaultCaptureKey;
	bool capturingCaptureKey = false;
	/// (53l) The capture key's name for the menu: "Num 1" for the numpad digits, else Util::Input::KeyIdToString; "none" for 0.
	static std::string CaptureKeyName(uint32_t a_key);
	/// (53l) Menu hotkey path: the capture key was released (ignored while RenderDoc is not loaded or a text field has focus).
	void OnCaptureKey();
	void ApplyCaptureKey();
	bool earlyLoadDone = false;
	std::string loadStatus;          // (53k) the menu's status line (load success / failure, why)
	std::string lastCapturePath;     // (53k) the newest capture file (logged once)
	uint32_t loggedCaptureCount = 0;
	void LogNewCaptures();
	static inline int s_loaded = -1;  // (53k) IsLoaded() cache: -1 not decided yet

	// Track the last capture count we've processed for automatic comments
	uint32_t lastCaptureCount = 0;

	// Cache for capture file information to avoid frequent filesystem access
	std::vector<CaptureFileInfo> cachedCaptureFiles;
	std::chrono::steady_clock::time_point cacheLastUpdate;
	bool cacheValid = false;
	bool wasSectionVisible = false;  // Track if RenderDoc section was visible last frame

	// Track files that failed to delete for UI feedback
	std::unordered_map<std::filesystem::path, std::string> failedDeletions;

	static constexpr uint64_t kMinCaptureSpaceBytes = 100ULL * 1024ULL * 1024ULL;  // 100 MB minimum free space
	static constexpr uint32_t kCacheRefreshIntervalSeconds = 5;                    // Cache refresh interval
	static constexpr size_t kCommentsBufferSize = 1024;                            // Size of comments input buffer
};
