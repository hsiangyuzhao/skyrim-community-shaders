#include "Upscaling.h"

#include "Deferred.h"
#include "Hooks.h"
#include "State.h"
#include "Upscaling/DX12SwapChain.h"
#include "Upscaling/FidelityFX.h"
#include "Upscaling/MotionVectors.h"  // (54a)
#include "Upscaling/NeuralRendering/Integration.h"
#include "Upscaling/NeuralRendering/Renderer.h"
#include "Upscaling/NeuralRendering/Runtime.h"
#include "Upscaling/Streamline.h"
#include "Upscaling/WorldCamera.h"  // (54o) the world camera status
#include "RenderDoc.h"  // (53k) RenderDoc mode
#include "RRRoute.h"    // (53ad) the RR evaluate debounce
#include "VR.h"
#include <Windows.h>
#include <algorithm>
#include <directx/d3dx12.h>
#include <format>

#include "Features/PostProcessing.h"

#include "Features/RayTracing.h"  // (53o) the late RT reflection debug overlay
#include "Features/ScreenSpaceRayTracing.h"
#include "Features/SubsurfaceScattering.h"
#include "Utils/Dred.h"  // (53af) E.
#include "Utils/EngineTiming.h"
#include "Utils/FrameTrace.h"
#include "Utils/ViewHistory.h"  // (stage C, C1)
#include "Utils/GpuPhaseTimeline.h"
#include "Utils/GpuTimers.h"
#include "Utils/LatencyPacer.h"
#include "Utils/DisplayHDRInfo.h"

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Upscaling::NeuralRenderingSettings,
	enabled,
	intensity,
	localToneStrength,
	localStructureStrength,
	skinStructureStrength,
	style,
	useAutoMask,
	uiCorrection,
	allowWithFrameGeneration,
	runBeforeUpscaling,
	modelResolutionPercent,
	jitterAwareMotion,
	padToNetworkGrid,
	toneMatchedInput,
	inputPrecision,
	tonePreservationBefore,
	tonePreservationAfter,
	tuningAtCreate,
	modelResolutionPercentAfter,
	residualMode,
	protectSky,
	maskSkyValue,
	stabilize)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Upscaling::Settings,
	upscaleMethod,
	upscaleMethodNoDLSS,
	qualityMode,
	frameGenerationMode,
	frameGenerationBackend,
	frameGenerationMultiplier,
	frameGenerationAllowInMenus,
	streamlineLogLevel,
	sharpnessFSR,
	sharpnessRCAS,
	DLSSPreset,
	enableDLSSRR,
	DLSSDPreset,
	reflexMode,
	reflexFrameLimit,
	reflexPacerMarginMs,
	neuralRendering,
	motionVectorsTreeSway,
	motionVectorsDLSSInternalDilation,
	worldCameraSingleSource,
	historyResetOneSignal,
	dlssExtraMipBias);

decltype(&D3D11CreateDeviceAndSwapChain) ptrD3D11CreateDeviceAndSwapChainUpscaling;

/**
 * @brief Creates a Direct3D 11 device and swap chain, with support for advanced upscaling and frame generation features.
 *
 * This function intercepts the standard D3D11 device and swap chain creation process to enable integration with Streamline and FidelityFX technologies, as well as optional D3D12 proxying for frame generation. It adjusts swap chain flags for tearing support, manages feature checks, and conditionally routes device creation through Streamline or FidelityFX proxies based on runtime settings and hardware capabilities. If frame generation is enabled and supported, a D3D12 proxy is used; otherwise, the standard D3D11 creation path is followed.
 *
 * @return HRESULT indicating the success or failure of device and swap chain creation.
 */
HRESULT WINAPI hk_D3D11CreateDeviceAndSwapChainUpscaling(
	IDXGIAdapter* pAdapter,
	D3D_DRIVER_TYPE DriverType,
	HMODULE Software,
	UINT Flags,
	[[maybe_unused]] const D3D_FEATURE_LEVEL* pFeatureLevels,
	[[maybe_unused]] UINT FeatureLevels,
	UINT SDKVersion,
	DXGI_SWAP_CHAIN_DESC* pSwapChainDesc,
	IDXGISwapChain** ppSwapChain,
	ID3D11Device** ppDevice,
	D3D_FEATURE_LEVEL* pFeatureLevel,
	ID3D11DeviceContext** ppImmediateContext)
{
	DXGI_ADAPTER_DESC adapterDesc;
	pAdapter->GetDesc(&adapterDesc);
	globals::state->SetAdapterDescription(adapterDesc.Description);

	auto& upscaling = globals::features::upscaling;
	upscaling.LoadUpscalingSDKs();

	if (upscaling.IsBackendInitialized())
		upscaling.CheckBackendFeatures(pAdapter);

	// Use better swap effect to prevent tearing and improve performance
	pSwapChainDesc->SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;

	// bool shouldProxy = !globals::game::isVR || upscaling.streamline.featureDLSS;
	// if (shouldProxy)
	// 	if (!pSwapChainDesc->Windowed)
	// 		shouldProxy = false;

	auto refreshRate = Upscaling::GetRefreshRate(pSwapChainDesc->OutputWindow);
	upscaling.refreshRate = refreshRate;

	// if (shouldProxy) {
	// 	if (upscaling.settings.frameGenerationMode)
	// 		if (refreshRate >= 120)
	// 			shouldProxy = true;
	// 		else
	// 			shouldProxy = false;
	// 	else
	// 		shouldProxy = false;
	// 	if (upscaling.settings.upscaleMethod == (uint)Upscaling::UpscaleMethod::kDLSS)
	// 		shouldProxy = true;
	// }

	bool shouldProxy = true;
	// (53k) RenderDoc mode: the native D3D11 swap chain (no D3D12 proxy, no Streamline / FidelityFX frame generation), so the D3D11 device
	// presents and a capture holds the whole D3D11 frame. Off (renderdoc.dll not in the process): unchanged.
	if (RenderDoc::IsLoaded()) {
		shouldProxy = false;
		logger::info("[Upscaling] RenderDoc is loaded: native D3D11 swap chain (no DLSS / DLSS-G / RR / FSR frame generation this session)");
	}

	upscaling.lowRefreshRate = refreshRate < 120;
	upscaling.isWindowed = pSwapChainDesc->Windowed;

	const D3D_FEATURE_LEVEL featureLevel = D3D_FEATURE_LEVEL_11_1;

	const bool dlssGStartupUnavailable = upscaling.IsDLSSGBackend() && !upscaling.HasFrameGenModule();
	if (dlssGStartupUnavailable)
		logger::error("[Upscaling] DLSS-G was selected at startup but its required Streamline features are unavailable; using the native D3D11 path for this session");

	if (shouldProxy && upscaling.isWindowed && !dlssGStartupUnavailable) {
		logger::info("[Upscaling] Using D3D12 proxy");

		if (upscaling.HasFrameGenModule() || upscaling.streamline.featureDLSS) {
			DX::ThrowIfFailed(D3D11CreateDevice(
				pAdapter,
				DriverType,
				Software,
				Flags,
				&featureLevel,
				1,
				SDKVersion,
				ppDevice,
				pFeatureLevel,
				ppImmediateContext));

			upscaling.SetProxyD3D11Device(*ppDevice);
			upscaling.SetProxyD3D11DeviceContext(*ppImmediateContext);
			upscaling.CreateProxySwapChain(pAdapter, *pSwapChainDesc);
			upscaling.CreateProxyInterop();

			*ppSwapChain = upscaling.GetProxySwapChain();

			upscaling.d3d12SwapChainActive = true;

			if (upscaling.IsBackendInitialized()) {
				if (upscaling.IsDLSSGBackend() && upscaling.streamline.featureDLSS_G && upscaling.streamline.featureReflex && upscaling.streamline.featurePCL) {
					// DLSS-G registered the native D3D12 device and loaded its
					// feature functions before command queue/swap-chain creation.
				} else {
					// Preserve the existing FSR/DLSS Streamline setup. FFX owns
					// the swap chain in this branch, so do not change its creation
					// ordering here.
					auto d3d12Device = upscaling.dx12SwapChain.d3d12Device.get();
					upscaling.UpgradeBackendInterface((void**)&d3d12Device);
					upscaling.UpgradeBackendInterface((void**)&(*ppSwapChain));
					upscaling.SetBackendD3DDevice((void*)d3d12Device);
				}
				if (!upscaling.IsDLSSGBackend())
					upscaling.PostBackendDevice();
			}

			return S_OK;
		} else {
			logger::warn("[Upscaling] Skipping proxy");
			if (upscaling.GetFrameGenerationBackend() == Upscaling::FrameGenerationBackend::kFSR3FG)
				upscaling.fidelityFXMissing = true;
		}
	}

	auto ret = ptrD3D11CreateDeviceAndSwapChainUpscaling(pAdapter,
		DriverType,
		Software,
		Flags,
		&featureLevel,
		1,
		SDKVersion,
		pSwapChainDesc,
		ppSwapChain,
		ppDevice,
		pFeatureLevel,
		ppImmediateContext);

	// if (upscaling.IsBackendInitialized()) {
	// 	upscaling.UpgradeBackendInterface((void**)&(*ppDevice));
	// 	upscaling.UpgradeBackendInterface((void**)&(*ppSwapChain));
	// 	upscaling.SetBackendD3DDevice(*ppDevice);
	// 	upscaling.PostBackendDevice();
	// }

	return ret;
}

void Upscaling::DrawSettings()
{
	// (45a) Layout: Upscaling / Frame Generation / Latency / Neural Rendering (collapsed) /
	// Advanced / Diagnostics (collapsed), then the HDR pointer.
	DrawUpscalingSettings();

	if (!globals::game::isVR) {
		DrawFrameGenerationSettings();
		DrawLatencySettings();
	} else if (ImGui::TreeNodeEx("Frame Generation", ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Text("Frame Generation is not available on your system.\nThis requires either NVIDIA DLSS-G or AMD FSR 3.1 Frame Generation support and D3D12 interop.");
		ImGui::TreePop();
	}

	DrawNeuralRenderingSettings();
	DrawAdvancedSettings();

	// (44a) Native HDR output and the Display / HDR info moved to their own page.
	if (!globals::game::isVR)
		ImGui::TextDisabled("HDR output and Display / HDR info: see the HDR Output page (Display).");
}

void Upscaling::DrawUpscalingSettings()
{
	if (!ImGui::TreeNodeEx("Upscaling", ImGuiTreeNodeFlags_DefaultOpen))
		return;

	// Display upscaling options in the UI
	const char* upscaleModes[] = { "None", "TAA", "AMD FSR 3.1", "NVIDIA DLSS" };

	// Determine available modes
	bool featureDLSS = streamline.featureDLSS;

	uint32_t* currentUpscaleMode = &settings.upscaleMethod;
	uint32_t availableModes = 2;  // None, TAA and FSR (FSR is always available)
	if (featureDLSS)
		availableModes = 3;  // Add DLSS if available
	else
		currentUpscaleMode = &settings.upscaleMethodNoDLSS;

	*currentUpscaleMode = std::min(availableModes, *currentUpscaleMode);

	if (ImGui::BeginCombo("Method", upscaleModes[*currentUpscaleMode])) {
		for (uint32_t mode = 0; mode <= availableModes; ++mode) {
			const bool isSelected = mode == *currentUpscaleMode;
			if (ImGui::Selectable(upscaleModes[mode], isSelected))
				*currentUpscaleMode = mode;
			if (isSelected)
				ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::TextUnformatted("How edges are smoothed (anti-aliasing). None = off, TAA = the game's own. FSR/DLSS can also render at a lower resolution and upscale it for more FPS (DLSS needs an NVIDIA RTX card).");

	// Check the current upscale method
	auto upscaleMethod = GetUpscaleMethod();

	// Display upscaling settings if applicable
	if (upscaleMethod != UpscaleMethod::kNONE && upscaleMethod != UpscaleMethod::kTAA) {
		const char* upscalePresetsDLSS[] = { "Ultra Performance", "Performance", "Balanced", "Quality", "DLAA" };
		const char* upscalePresets[] = { "Ultra Performance", "Performance", "Balanced", "Quality", "Native AA" };

		// Compute a safe preset index (4 - qualityMode) clamped to [0,4] to avoid negative/overflow indexing
		int presetIndex = 0;
		if (settings.qualityMode <= 4)
			presetIndex = 4 - static_cast<int>(settings.qualityMode);
		presetIndex = std::clamp(presetIndex, 0, 4);

		const char* baseLabel = upscaleMethod == UpscaleMethod::kDLSS ? upscalePresetsDLSS[presetIndex] : upscalePresets[presetIndex];

		// Format the label with preset name and resolution scale
		std::string labelWithScale = std::format("{} ( {:.2f}x )", baseLabel, (resolutionScale.x + resolutionScale.y) * 0.5f);

		ImGui::SliderInt("Upscale Preset", (int*)&settings.qualityMode, 0, 4, labelWithScale.c_str(), ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted("Internal render resolution (the number is the upscale factor). Toward Performance = more FPS but softer image; DLAA/Native AA = full resolution, best quality, slowest.");

		if (upscaleMethod == UpscaleMethod::kFSR) {
			ImGui::SliderFloat("Sharpness", &settings.sharpnessFSR, 0.0f, 1.0f, "%.1f");
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted("FSR's own sharpening after upscaling. Higher = crisper, but too high adds halos and shimmer.");
		} else if (upscaleMethod == UpscaleMethod::kDLSS) {
			DrawSharpeningSettings();

			const bool rayReconstructionActive = settings.enableDLSSRR && streamline.featureDLSS_RR;
			if (rayReconstructionActive)
				ImGui::BeginDisabled();

			const char* presets[] = {
				"F (Legacy forced override)",
				"J (Forced override)",
				"K (Forced override)",
				"L (Forced override)",
				"M (Forced override)",
				"Streamline 2.12 documented mapping (K/K/K/M/L)"
			};
			int dlssPresetIndex = static_cast<int>(settings.DLSSPreset);
			if (ImGui::Combo("DLSS SR Model Preset", &dlssPresetIndex, presets, IM_ARRAYSIZE(presets)))
				settings.DLSSPreset = static_cast<uint>(dlssPresetIndex);

			if (rayReconstructionActive)
				ImGui::EndDisabled();

			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextUnformatted("Which DLSS AI model to use. F-M force one model for every preset; the last option picks per preset (K for DLAA/Quality/Balanced, M for Performance, L for Ultra Performance).");
				if (rayReconstructionActive)
					ImGui::TextUnformatted("Not used while Ray Reconstruction is on: it has its own model (below).");
			}

			if (streamline.featureDLSS_RR) {
				bool rr = settings.enableDLSSRR;
				if (ImGui::Checkbox("Ray Reconstruction", &rr))
					SetRayReconstruction(rr);  // (53ad) the global route
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::TextUnformatted("Swaps regular DLSS for Ray Reconstruction (RR), which also cleans up noisy reflections and lighting. Costs more GPU time than regular DLSS.");
					ImGui::TextUnformatted("One switch for everything that can use RR: on, the RT sun and point-light shadows and the SSRT reflections (specular) all go to RR;");
					ImGui::TextUnformatted("off, each returns to the denoiser it had before (Penumbra / Penumbra v2 / REBLUR ...). Picking DLSS RR in any of their Denoiser lists");
					ImGui::TextUnformatted("does the same as this box. SSRT bounce light (diffuse) and RT ambient occlusion always keep their own denoiser.");
				}
				if (const char* why = RRNotRunningReason())
					ImGui::TextColored({ 1.0f, 0.85f, 0.3f, 1.0f }, "Ray Reconstruction is not running: %s Everything uses its own denoiser meanwhile.", why);
				if (settings.enableDLSSRR) {
					// (45k) D, E and F are offered; the combo index maps onto the stable enum values.
					const char* dlssdPresets[] = {
						"D (previous default)",
						"E (latest transformer, DoF guide)",
						"F (DLSS 4.5, NVIDIA's current default)"
					};
					static constexpr DLSSDModelPreset kDlssdChoices[] = { DLSSDModelPreset::kD, DLSSDModelPreset::kE, DLSSDModelPreset::kF };
					int dlssdPresetIndex = 0;
					for (int c = 0; c < 3; ++c) {
						if (settings.DLSSDPreset == static_cast<uint>(kDlssdChoices[c]))
							dlssdPresetIndex = c;
					}
					if (ImGui::Combo("DLSS RR Model Preset", &dlssdPresetIndex, dlssdPresets, IM_ARRAYSIZE(dlssdPresets)))
						settings.DLSSDPreset = static_cast<uint>(kDlssdChoices[std::clamp(dlssdPresetIndex, 0, 2)]);

					if (auto _tt = Util::HoverTooltipWrapper()) {
						ImGui::TextUnformatted("Which Ray Reconstruction AI model to use. Switches instantly, so you can compare.");
						ImGui::TextUnformatted("F = newest model and NVIDIA's default. E = the transformer model the SDK calls latest (DoF guide). D = the older model this mod used before.");
					}
				}
			}

			// (54o, feasibility 2026-12-19 option A) The extra mip bias DLSS gets on top of log2(render / output).
			ImGui::SliderFloat("Texture Sharpness Under Upscaling", &settings.dlssExtraMipBias, -1.0f, 0.0f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextUnformatted("How sharp textures are sampled while DLSS renders at a lower resolution. -1 (default, as before): one mip sharper than");
				ImGui::TextUnformatted("the resolution ratio alone, NVIDIA's DLSS guide (section 3.5) recommendation. 0: just the resolution ratio, as Intel XeSS recommends.");
				ImGui::TextUnformatted("Towards 0 calms shimmer and moire on fine repeating patterns (fishnet, lace, woven or silky clothing, fences) at the cost of");
				ImGui::TextUnformatted("slightly softer textures everywhere (the guide's 3.5.1 caveat on high-frequency textures). Applies at once, no shader rebuild.");
			}
			{
				const float ratioBias = std::log2(std::max(resolutionScale.x, 1e-3f));
				ImGui::TextDisabled("  Now: texture mip bias %.2f (resolution ratio %.2f, extra %.2f).", ratioBias + settings.dlssExtraMipBias, ratioBias, settings.dlssExtraMipBias);
			}
		}
	}

	ImGui::TreePop();
}

void Upscaling::DrawSharpeningSettings()
{
	ImGui::SliderFloat("Sharpening", &settings.sharpnessRCAS, 0.0f, 1.0f, settings.sharpnessRCAS > 0.0f ? "%.2f" : "Off", ImGuiSliderFlags_AlwaysClamp);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("Extra sharpening of the DLSS image (AMD RCAS, run right after DLSS on the scene itself; works with HDR on or off, about 0.1 ms).");
		ImGui::TextUnformatted("0 = off. Higher = crisper edges and fine detail; too high gives halos around edges and grain in noisy areas.");
	}
}

void Upscaling::DrawFrameGenerationSettings()
{
	if (!ImGui::TreeNodeEx("Frame Generation", ImGuiTreeNodeFlags_DefaultOpen))
		return;

	const auto configuredBackend = GetConfiguredFrameGenerationBackend();
	const auto activeBackend = GetFrameGenerationBackend();

	bool frameGenerationOn = settings.frameGenerationMode != 0;
	if (ImGui::Checkbox("Frame Generation", &frameGenerationOn))
		settings.frameGenerationMode = frameGenerationOn ? 1u : 0u;
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("Inserts generated frames between the real ones for smoother motion. Adds some input lag.");
		if (activeBackend == FrameGenerationBackend::kDLSSG)
			ImGui::TextUnformatted("DLSS-G: switches live in both directions, e.g. off for Neural Rendering and back on later, no restart.");
		else
			ImGui::TextUnformatted("FSR 3.1: only set up at game start. If the game started with it off, switching it on needs a restart.");
	}

	if (activeBackend == FrameGenerationBackend::kDLSSG) {
		// Only what DLSS-G reported for this session is offered. The saved preference is
		// left alone when it is above that, so it comes back in a session that allows it.
		const uint32_t reportedFramesMax = streamline.GetDLSSGFramesToGenerateMax();
		const uint availableMultiplierMax = reportedFramesMax > 0 ?
		                                        std::clamp(static_cast<uint>(reportedFramesMax) + 1u, kMinFrameGenerationMultiplier, kMaxFrameGenerationMultiplier) :
		                                        kMinFrameGenerationMultiplier;
		const uint shownMultiplier = std::clamp(settings.frameGenerationMultiplier, kMinFrameGenerationMultiplier, availableMultiplierMax);
		const auto previewLabel = std::format("{}x", shownMultiplier);
		if (ImGui::BeginCombo("Frame Generation Multiplier", previewLabel.c_str())) {
			for (uint multiplier = kMinFrameGenerationMultiplier; multiplier <= availableMultiplierMax; ++multiplier) {
				const bool isSelected = multiplier == shownMultiplier;
				const auto itemLabel = std::format("{}x", multiplier);
				if (ImGui::Selectable(itemLabel.c_str(), isSelected)) {
					settings.frameGenerationMultiplier = multiplier;
					// Picking a multiplier -- even the one that was refused -- is the
					// explicit request to try it again.
					streamline.ClearDLSSGMultiFrameRejection();
				}
				if (isSelected)
					ImGui::SetItemDefaultFocus();
			}
			ImGui::EndCombo();
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("Generated frames per real frame: 2x adds one, 3x two, 4x three. Applies instantly.");
			ImGui::TextUnformatted("Only what DLSS-G allows on this system is listed (RTX 40: 2x unless unlocked; RTX 50: up to 4x).");
			ImGui::TextUnformatted("At the same frame limit, higher = fewer real frames, so more input lag.");
			if (reportedFramesMax == 0)
				ImGui::TextUnformatted("Multipliers above 2x are listed once DLSS-G reports this system's limit.");
			else if (reportedFramesMax == 1)
				ImGui::TextUnformatted("DLSS-G reports 2x as this system's limit.");
		}

		if (reportedFramesMax > 0 && settings.frameGenerationMultiplier > availableMultiplierMax) {
			ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
			ImGui::Text("Saved choice %ux is above this session's limit; using %ux.", settings.frameGenerationMultiplier, availableMultiplierMax);
			ImGui::PopStyleColor();
		}
		if (const uint32_t rejectedFrames = streamline.GetDLSSGRejectedFramesToGenerate(); rejectedFrames > 0) {
			ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
			ImGui::Text("DLSS-G refused %ux and fell back to 2x. Select it again to retry.", rejectedFrames + 1);
			ImGui::PopStyleColor();
		}
	}

	// One status line: what is wrong if anything is, otherwise what is running.
	{
		const char* backendName = activeBackend == FrameGenerationBackend::kDLSSG ? "DLSS-G" : "FSR 3.1";
		std::vector<std::string> problems;

		const bool backendPendingRestart = frameGenerationBackendLatched && configuredBackend != frameGenerationBackendAtStartup;
		// Only the FSR path still reads its enable state once. On DLSS-G the toggle is live
		// in both directions, so warning about a restart there would be wrong.
		const bool enabledPendingRestart = frameGenerationBackendLatched &&
		                                   activeBackend != FrameGenerationBackend::kDLSSG &&
		                                   (settings.frameGenerationMode != (frameGenerationEnabledAtStartup ? 1u : 0u));

		if (configuredBackend == activeBackend) {
			if (activeBackend == FrameGenerationBackend::kDLSSG && !IsDLSSGAvailable())
				problems.emplace_back("DLSS-G is not available through Streamline");
			else if (activeBackend == FrameGenerationBackend::kFSR3FG && !fidelityFX.featureFSR3FG)
				problems.emplace_back("FSR 3.1 frame generation is not available");
		}
		if (!isWindowed)
			problems.emplace_back("requires windowed mode");
		if (fidelityFXMissing && activeBackend == FrameGenerationBackend::kFSR3FG)
			problems.emplace_back("FidelityFX DLLs are not loaded");
		if (backendPendingRestart || enabledPendingRestart)
			problems.emplace_back("restart the game to apply");

		if (!problems.empty()) {
			std::string line = "Status: ";
			for (size_t i = 0; i < problems.size(); ++i) {
				if (i)
					line += "; ";
				line += problems[i];
			}
			ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
			ImGui::TextWrapped("%s", line.c_str());
			ImGui::PopStyleColor();
		} else if (IsFrameGenerationActive()) {
			ImGui::Text("Status: %s running at %ux", backendName, GetFrameGenerationAppliedMultiplier());
		} else {
			ImGui::TextDisabled("Status: %s available, not generating now", backendName);
		}
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("Running: the multiplier the backend accepted, not just the setting.");
			ImGui::TextUnformatted("Not generating: switched off, or paused here (main menu, loading screens, and pause menus unless Frame Generation in Menus is on).");
		}
	}

	ImGui::Checkbox("Frame Generation in Menus", &settings.frameGenerationAllowInMenus);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("Keeps frame generation on in pause menus (inventory, journal, system menu), so FPS doesn't drop when one opens.");
		ImGui::TextUnformatted("Main menu and loading screens are always excluded. Off by default: menus feel laggier with it.");
	}

	ImGui::SeparatorText("Backend (restart)");
	{
		const char* frameGenerationBackends[] = { "AMD FSR 3.1", "NVIDIA DLSS-G" };
		int backendIndex = static_cast<int>(configuredBackend);
		if (ImGui::Combo("Frame Generation Backend", &backendIndex, frameGenerationBackends, IM_ARRAYSIZE(frameGenerationBackends)))
			settings.frameGenerationBackend = static_cast<uint>(backendIndex);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("Chosen when the game starts; changing it takes effect after a restart (its availability is checked then too).");
			ImGui::TextUnformatted("DLSS-G: the Frame Generation switch above works live in both directions.");
			ImGui::TextUnformatted("FSR 3.1: if the game started with Frame Generation off, switching it on needs a restart.");
		}
		if (configuredBackend != activeBackend)
			ImGui::TextDisabled("This session runs %s until the restart.", activeBackend == FrameGenerationBackend::kDLSSG ? "DLSS-G" : "FSR 3.1");
	}

	ImGui::TreePop();
}

void Upscaling::DrawLatencySettings()
{
	if (!ImGui::TreeNodeEx("Latency (NVIDIA Reflex)", ImGuiTreeNodeFlags_DefaultOpen))
		return;

	if (!streamline.featureReflex) {
		ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
		ImGui::Text("Reflex is not available through Streamline on this system.");
		ImGui::PopStyleColor();
		// The frame-rate cap still applies (kept by a timer after each frame, VSync off only).
		int frameLimit = static_cast<int>(settings.reflexFrameLimit);
		if (ImGui::SliderInt("Frame Limit", &frameLimit, 0, 240, frameLimit > 0 ? "%d presented fps" : "Off (automatic cap)", ImGuiSliderFlags_AlwaysClamp))
			settings.reflexFrameLimit = static_cast<uint>(std::max(frameLimit, 0));
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted("Without Reflex this cap is kept by a simple timer after each frame (VSync off only). Off = just under the refresh rate.");
		ImGui::TreePop();
		return;
	}

	const char* reflexModes[] = { "Off", "On", "On + Boost" };
	int reflexModeIndex = static_cast<int>(std::min(settings.reflexMode, 2u));
	if (ImGui::Combo("Reflex Low Latency", &reflexModeIndex, reflexModes, IM_ARRAYSIZE(reflexModes)))
		settings.reflexMode = static_cast<uint>(reflexModeIndex);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("Reduces input lag by stopping the CPU from queuing frames ahead of the GPU.");
		ImGui::TextUnformatted("Boost also keeps GPU clocks high: slightly less lag for more power use; mostly useful when the GPU isn't fully busy.");
	}

	if (IsFrameGenerationRequestedNow() && settings.reflexMode == 0) {
		ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
		ImGui::Text("Held at On: Frame Generation requires Reflex.");
		ImGui::PopStyleColor();
		if (auto _tt = Util::HoverTooltipWrapper())
			ImGui::TextUnformatted("DLSS-G needs Reflex, or input lag gets much worse. Your choice is kept and applies again once Frame Generation is off.");
	}

	int reflexFrameLimit = static_cast<int>(settings.reflexFrameLimit);
	if (ImGui::SliderInt("Reflex Frame Limit", &reflexFrameLimit, 0, 240,
			reflexFrameLimit > 0 ? "%d presented fps" : "Off (automatic cap)", ImGuiSliderFlags_AlwaysClamp))
		settings.reflexFrameLimit = static_cast<uint>(std::max(reflexFrameLimit, 0));
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("The one frame-rate cap. It counts frames shown, including generated ones: 120 at 2x renders 60 real frames (40 at 3x, 30 at 4x).");
		ImGui::TextUnformatted("Best cap for VRR/G-Sync, with the least added lag. Keep it below the monitor's max refresh, and low enough to hold steady.");
		ImGui::TextUnformatted("Off = automatic cap just under the refresh rate: 224 at 240 Hz while frame generation runs, 216 without it (menus).");
		ImGui::TextUnformatted("Without Reflex (not an NVIDIA card) the same cap is kept by a simple timer after each frame instead (VSync off only).");
	}

	ImGui::Text("Display reports %.0f Hz", refreshRate);
	if (settings.reflexFrameLimit == 0 && GetEffectiveReflexFrameLimit() > 0) {
		ImGui::SameLine();
		ImGui::Text("- automatic cap %u fps", GetEffectiveReflexFrameLimit());
	}
	if (settings.reflexFrameLimit > 0) {
		if (IsFrameGenerationRequestedNow()) {
			const uint multiplier = GetFrameGenerationAppliedMultiplier();
			ImGui::SameLine();
			ImGui::Text("- about %u presented from %u rendered at %ux",
				settings.reflexFrameLimit, settings.reflexFrameLimit / multiplier, multiplier);
		}
		if (settings.reflexFrameLimit > refreshRate) {
			ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
			ImGui::Text("Above the refresh rate: presentation leaves the variable-refresh window.");
			ImGui::PopStyleColor();
		}
	}

	sl::ReflexState reflexState{};
	if (streamline.GetReflexState(reflexState) && reflexState.latencyReportAvailable) {
		// The report is a 64-entry ring whose fill order is Streamline's business, so
		// pick the newest complete frame by frameID rather than assuming an end.
		const sl::ReflexReport* newest = nullptr;
		for (const auto& report : reflexState.frameReport) {
			if (report.gpuRenderEndTime > report.simStartTime && report.simStartTime != 0 &&
				(newest == nullptr || report.frameID > newest->frameID))
				newest = &report;
		}
		if (newest) {
			// Simulation start to GPU render end: the span Reflex itself acts on, and
			// the only one assembled entirely from markers this tree places.
			ImGui::Text("Reported latency %.1f ms",
				static_cast<double>(newest->gpuRenderEndTime - newest->simStartTime) / 1000.0);
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted("Driver-measured time from game update to GPU finish for the latest frame. Excludes the monitor, so use it to compare settings, not as total input lag.");
		}
	}

	ImGui::TreePop();
}

void Upscaling::DrawAdvancedSettings()
{
	if (!ImGui::TreeNodeEx("Advanced"))
		return;

	if (!globals::game::isVR && streamline.featureReflex) {
		// Frame-start pacer (always on with Reflex): its safety margin.
		ImGui::SliderFloat("Pacer safety margin", &settings.reflexPacerMarginMs, -2.0f, 8.0f, "%.1f ms", ImGuiSliderFlags_AlwaysClamp);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("The frame-start pacer waits before the game reads input until the graphics card is about to need the next frame,");
			ImGui::TextUnformatted("and never lets the CPU get more than one frame ahead. This is the extra CPU time it keeps in hand:");
			ImGui::TextUnformatted("raise it if the frame rate drops; lower it for a little less lag.");
		}
	}

	// Streamline log level selection
	const char* logLevels[] = { "Off", "Default", "Verbose" };
	int logLevelIdx = static_cast<int>(std::min(settings.streamlineLogLevel, 2u));
	if (ImGui::Combo("Streamline Logging (restart)", &logLevelIdx, logLevels, IM_ARRAYSIZE(logLevels))) {
		settings.streamlineLogLevel = static_cast<uint>(logLevelIdx);
	}
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::TextUnformatted("How much the NVIDIA Streamline backend writes to its log. Useful for debugging DLSS/DLSS-G issues.");
		ImGui::TextUnformatted("Takes effect after a restart.");
	}

	// (46p) "Pacer: Smooth GPU Phase" (48o) removed, fixed off (its reflexPacerSmoothPhase key is ignored).

	// (54o, official #3060, contract "世界相机单一来源") Camera (A/B): where every consumer takes the world camera from (UpscalingCamera::GetWorldCamera).
	// Alphabetically before Motion Vectors (A/B).
	{
		ImGui::SeparatorText("Camera (A/B)");
		static constexpr const char* kCamera[] = { "Frame Buffer (old)", "World Camera (new)" };
		int camera = settings.worldCameraSingleSource ? 1 : 0;
		if (ImGui::Combo("World Camera", &camera, kCamera, IM_ARRAYSIZE(kCamera)))
			settings.worldCameraSingleSource = camera == 1;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("Where every effect that needs the world camera (position, direction, projection, last frame's view) reads it: DLSS SR, Ray Reconstruction,");
			ImGui::TextUnformatted("DLSS and FSR frame generation, motion blur, depth of field, Ray Tracing, Light Limit Fix, NRD, SSGI, SSS, SSRT, Screen Space and Volumetric");
			ImGui::TextUnformatted("Shadows, fog, skin, skylighting, dynamic cubemaps, grass, water reflections and the light lists.");
			ImGui::TextUnformatted("Frame Buffer (old): each effect reads what it read before: the game's per-frame constants or camera state at that moment, which can be a");
			ImGui::TextUnformatted("shadow, first-person, screen-space or menu camera instead of the world camera (official #3060: distant terrain jumping while walking).");
			ImGui::TextUnformatted("World Camera (new): one source for all of them: the engine's camera table entry for the world camera, and the last per-frame constants");
			ImGui::TextUnformatted("upload checked to be that camera.");
		}
		{
			const auto up = UpscalingCamera::GetUploadStats();
			const auto line = std::format("  World camera constants: {} matched uploads last frame ({} in total); reads before the frame's first match, given the table-built "
										  "constants: {}; reads with no camera table (VR), given PerFrame as it is: {}.",
				up.matchedLastFrame, up.matched, up.tableBuiltReads, up.unverifiedReads);
			if (settings.worldCameraSingleSource && up.framesWithoutMatch >= 600) {
				ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
				ImGui::TextWrapped("%s No upload has matched for %u frames: check this in play (0 matched uploads in play = the check never matches).", line.c_str(), up.framesWithoutMatch);
				ImGui::PopStyleColor();
			} else {
				ImGui::TextDisabled("%s", line.c_str());
			}
		}
		{
			// (54s F5 fix) The depth reconstruction's camera (UpscalingCamera::GetDepthCamera, DepthCameraSelect::Resolve): which prepass upload and
			// depth range it took, and every frame it had to fall back (the world camera with the last selected frame's depth range).
			const auto dc = UpscalingCamera::GetDepthCameraStats();
			const auto line = std::format("  Depth reconstruction camera: last frame {} ({} prepass uploads, {} of them the main camera), depth range {:.9g} to {:.9g}. Frames: main-camera "
										  "prepass upload {}; fallback to the world camera: no main-camera upload {}, no world / character draw {}, read before the prepass {}; "
										  "world and character draws at different viewports (error) {}; draws at more than one viewport {}.",
				DepthCameraSelect::OutcomeName(dc.lastOutcome), dc.lastUploads, dc.lastMainUploads, dc.minDepth, dc.maxDepth, dc.selectedFrames, dc.noMainUploadFrames,
				dc.noDrawsFrames, dc.noPrepassFrames, dc.worldCharacterConflictFrames, dc.mixedViewportFrames);
			if (dc.lastOutcome != DepthCameraSelect::Outcome::kSelected || dc.worldCharacterConflictFrames > 0) {
				ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
				ImGui::TextWrapped("%s", line.c_str());
				ImGui::PopStyleColor();
			} else {
				ImGui::TextDisabled("%s", line.c_str());
			}
		}
		const auto& cr = streamline.cameraRead;
		if (cr.submits == 0) {
			ImGui::TextDisabled("  Camera read: nothing submitted yet (DLSS / DLSS-G not running).");
		} else {
			const double pct = 100.0 * static_cast<double>(cr.mismatches) / static_cast<double>(cr.submits);
			const auto text = std::format("  Camera read: the old read was not the world camera in {} of {} submissions ({:.1f}%){}. World camera from: table {}, "
										  "snapshot {}, none {}. In effect: {}.",
				cr.mismatches, cr.submits, pct,
				cr.mismatches ? std::format("; last {:.1f} units, {:.2f} degrees, projection {}", cr.lastPosDelta, cr.lastAngleDeg, cr.lastProjectionDiffers ? "differs" : "same") : std::string{},
				cr.sources[0], cr.sources[1], cr.sources[2], settings.worldCameraSingleSource ? "world camera (new)" : "frame buffer (old)");
			if (cr.mismatches) {
				ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
				ImGui::TextWrapped("%s", text.c_str());
				ImGui::PopStyleColor();
			} else {
				ImGui::TextDisabled("%s", text.c_str());
			}
		}
	}

	// (stage C, C1) History Reset (A/B): alphabetically after Camera (A/B), before Motion Vectors (A/B).
	{
		ImGui::SeparatorText("History Reset (A/B)");
		static constexpr const char* kReset[] = { "Each Effect's Own Rule (old)", "One Signal for All Effects (new)" };
		int reset = settings.historyResetOneSignal ? 1 : 0;
		if (ImGui::Combo("History Reset: One Signal for All Effects", &reset, kReset, IM_ARRAYSIZE(kReset)))
			settings.historyResetOneSignal = reset == 1;
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("When the previous frame has nothing to do with this one (a camera cut, a loading screen, a first/third-person switch, the map,");
			ImGui::TextUnformatted("a change of the upscaler's quality mode), every effect that blends in earlier frames must throw them away.");
			ImGui::TextUnformatted("One Signal for All Effects (new): one check per frame (camera moved more than 300 units or turned more than 50 degrees, plus those");
			ImGui::TextUnformatted("events) that DLSS, FSR, the ray-traced shadows / ambient occlusion / reflections, SSGI, SSRT, the volumetric fog and VRS all follow.");
			ImGui::TextUnformatted("Each Effect's Own Rule (old): as before: DLSS has its own check, ray tracing another (512 units / 60 degrees, not for every effect),");
			ImGui::TextUnformatted("SSGI, SSRT and the fog mostly keep their history, FSR never resets.");
			ImGui::TextUnformatted("New also judges \"is last frame's pixel the same surface\" with one test for every effect (Common/HistoryReproject.hlsli); old: each");
			ImGui::TextUnformatted("effect's own test. Switching rebuilds a few small SSGI / reflection shaders once.");
			ImGui::TextUnformatted("Status: F11 > Ray Tracing > Ray Tracing > Diagnostics > History Reset (last).");
		}
		ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
		ImGui::TextWrapped("  Status: %s", Util::ViewHistory::StatusLine().c_str());
		ImGui::PopStyleColor();
	}

	// (54a) Motion Vectors (A/B): DLSS dilation, wind-swayed foliage sway.
	MotionVectors::DrawSwitches();

	if (ImGui::TreeNodeEx("Diagnostics")) {
		// (54a) Debug View: Motion Vectors (Game), Idle Objects: First-Move Check, Motion-Vector Texture (alphabetical, first).
		MotionVectors::DrawDiagnostics();
		if (!globals::game::isVR && streamline.featureReflex) {
			const auto& pacer = Util::LatencyPacer::Last();
			if (pacer.tracking)
				ImGui::TextWrapped("Pacer: %d frame(s) on the GPU at frame start (%d after the wait), GPU period %.1f ms, CPU reserve %.1f ms (backstop -%.1f), slept %.1f ms "
								   "(+%.1f ms bound, cut %.1f ms), waited inside D3D11 %.1f ms, hidden wait %.1f ms (learned %.1f ms of at most %.1f, not taken %.1f, "
								   "fast decay %.1f)",
					pacer.inFlight, pacer.inFlightAfter, pacer.gpuPeriodMs, pacer.leadMs, pacer.backstopMs, pacer.sleepMs, pacer.capWaitMs, pacer.overSleepCutMs,
					pacer.stallMs, pacer.hiddenWaitMs, pacer.correctionMs, pacer.learnedCapMs, pacer.learnedCutMs, pacer.decayMs);
			else
				ImGui::TextDisabled("Pacer: waiting for the D3D12 swap chain");
			if (!Util::EngineTiming::ProbesInstalled())
				ImGui::TextDisabled("Reflex markers: engine probes %s, the old marker placement is used", Util::EngineTiming::ProbeStatus());
		}
		ImGui::Text("Our D3D11 textures / buffers alive: %.0f MB", static_cast<double>(Util::FrameTrace::OurD3D11LiveBytes()) / (1024.0 * 1024.0));
		ImGui::Separator();
		// FidelityFX section
		if (ImGui::Selectable("AMD FidelityFX DLLs (click to open folder)")) {
			ShellExecuteW(nullptr, L"open", FidelityFX::PluginDir, nullptr, nullptr, SW_SHOWNORMAL);
		}
		std::vector<std::string> headers = { "DLL Name", "Version" };
		std::vector<std::vector<std::string>> ffRows;
		for (const auto& [name, dllVersion] : FidelityFX::dllVersions)
			ffRows.push_back({ name, dllVersion });
		std::vector<Util::TableSortFunc> ffSorters = { nullptr, Util::VersionSortComparator };
		Util::ShowSortedStringTableStrings(
			"ffx_dll_versions",
			headers,
			ffRows,
			0,
			true,
			ffSorters);

		// Streamline section
		if (ImGui::Selectable("NVIDIA Streamline DLLs (click to open folder)")) {
			ShellExecuteW(nullptr, L"open", Streamline::PluginDir, nullptr, nullptr, SW_SHOWNORMAL);
		}
		std::vector<std::vector<std::string>> slRows;
		for (const auto& [name, dllVersion] : Streamline::dllVersions)
			slRows.push_back({ name, dllVersion });
		std::vector<Util::TableSortFunc> slSorters = { nullptr, Util::VersionSortComparator };
		Util::ShowSortedStringTableStrings(
			"sl_dll_versions",
			headers,
			slRows,
			0,
			true,
			slSorters);
		ImGui::TreePop();
	}

	ImGui::TreePop();
}

void Upscaling::DrawNeuralRenderingSettings()
{
	auto upscaleMethod = GetUpscaleMethod();

	if (upscaleMethod == UpscaleMethod::kDLSS && !globals::game::isVR && ImGui::TreeNodeEx("Neural Rendering (DLSS 5, experimental)")) {
		auto& nr = settings.neuralRendering;
		ImGui::Checkbox("Enable Neural Rendering", &nr.enabled);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::TextUnformatted("NVIDIA's DLSS 5 AI filter that re-lights the finished image (before the HUD is drawn). Experimental.");
			ImGui::TextUnformatted("Very expensive: roughly 37-39% of frame time on an RTX 5090/4090.");
		}

		if (nr.enabled) {
			// Everything that can stop the pass, stated rather than left to a silent no-op.
			{
				const auto& frameStatus = NeuralRendering::GetFrameStatus();
				if (frameStatus.blockedReason[0] != '\0' && std::string_view(frameStatus.blockedReason) != "switched off") {
					ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
					ImGui::TextWrapped("Not running: %s.", frameStatus.blockedReason);
					ImGui::PopStyleColor();
				}
			}

			// Probe as soon as the feature is switched on, rather than waiting for the frame path
			// to reach it. The runtime is otherwise only probed from inside Renderer::Apply, and
			// that happens *after* the D3D12 interop is brought up -- so an interop failure used
			// to leave this panel reading "not probed", which says nothing about the one thing
			// the user can actually act on: whether the DLL is there. Probe() resets on entry, so
			// this is only safe while nothing has been initialised, which NotProbed guarantees.
			// A failed probe moves the status off NotProbed, so this does not retry every frame.
			if (NeuralRendering::Runtime::Instance().Status() == NeuralRendering::RuntimeStatus::NotProbed)
				NeuralRendering::Runtime::Instance().Probe();

			const auto status = NeuralRendering::Runtime::Instance().Status();
			const auto& detail = NeuralRendering::Runtime::Instance().Detail();

			if (NeuralRendering::Renderer::Instance().IsFailureLatched()) {
				ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
				ImGui::Text("A pass failed and the feature latched off. See the [DLSSNR] lines in the log.");
				ImGui::PopStyleColor();
				if (auto _tt = Util::HoverTooltipWrapper())
					ImGui::TextUnformatted("After a failure it stays off instead of retrying every frame. The log line says what failed; Reset Neural Rendering tries again.");
			}
			if (status == NeuralRendering::RuntimeStatus::Initialized) {
				ImGui::Text("Runtime %s%s", NeuralRendering::Runtime::Instance().Version().c_str(),
					NeuralRendering::Runtime::Instance().Is310916() ? " (310.9.16: driven with the 310.8 parameters)" : "");  // (49h)
			} else {
				ImGui::PushStyleColor(ImGuiCol_Text, Util::Colors::GetWarning());
				ImGui::Text("Runtime %s%s%s", NeuralRendering::ToString(status),
					detail.empty() ? "" : ": ", detail.c_str());
				ImGui::PopStyleColor();
			}
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextUnformatted("Not included: place nvngx_dlssnr.dll (version 310.8.x, or 310.9.16 since 49h) in Data/Shaders/Upscaling/Streamline yourself. The log line [DLSSNR] runtime ... shows its version and SHA-256.");
				ImGui::TextUnformatted("NVIDIA's DLL runs on RTX 50 only; older cards need a community-rebuilt DLL.");
			}

			ImGui::SliderFloat("Intensity", &nr.intensity, 0.f, 1.f, "%.2f");
			ImGui::SliderFloat("Local Tone Strength", &nr.localToneStrength, 0.f, 1.f, "%.2f");
			ImGui::SliderFloat("Local Structure Strength", &nr.localStructureStrength, 0.f, 1.f, "%.2f");
			ImGui::SliderFloat("Skin Structure Strength", &nr.skinStructureStrength, 0.f, 1.f, "%.2f");

			int style = static_cast<int>(nr.style);
			if (ImGui::SliderInt("Style", &style, 0, 3, "%d", ImGuiSliderFlags_AlwaysClamp))
				nr.style = static_cast<uint>(std::clamp(style, 0, 3));

			// (45a) Pinned in code, no longer shown (LoadSettings / PinNeuralRenderingOptions): Auto Mask
			// on, UI Correction on, tuning at creation on, Allow with Frame Generation on, Log-Ratio
			// residual, pad to the network grid, tone-matched 8-bit input, jitter-aware motion,
			// Protect Sky off.
			const bool hdrForcesBefore = HDROutput::IsOutputActive() || HDROutput::WillSceneBeHDR();
			const bool before = nr.runBeforeUpscaling || hdrForcesBefore;

			if (hdrForcesBefore)
				ImGui::BeginDisabled();
			ImGui::Checkbox(hdrForcesBefore ? "Run before upscaling (HDR: forced)" : "Run before upscaling", &nr.runBeforeUpscaling);
			if (hdrForcesBefore)
				ImGui::EndDisabled();
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextUnformatted("Off (default): runs on the finished image at screen resolution, just before the HUD.");
				ImGui::TextUnformatted("On: runs on the internal resolution image (2560x1440 at Quality on a 4K screen) before DLSS upscales it, so it costs less. The model is shown the scene with the game's own exposure and colour grading applied.");
				if (hdrForcesBefore)
					ImGui::TextUnformatted("HDR output is on: always before upscaling (the after-upscaling model only knows SDR).");
			}

			// (batch 42a) 100 / 67 / 50 / 40, one value per placement (after upscaling defaults to 50).
			{
				const char* modelResolutions[] = { "100%", "67%", "50%", "40%" };
				constexpr uint kModelPercents[] = { 100u, 67u, 50u, 40u };
				uint& percent = before ? nr.modelResolutionPercent : nr.modelResolutionPercentAfter;
				int modelIndex = 0;
				for (int i = 0; i < static_cast<int>(std::size(kModelPercents)); ++i)
					if (percent == kModelPercents[i] || (percent == 75u && kModelPercents[i] == 67u))
						modelIndex = i;
				if (ImGui::Combo(before ? "Model Resolution (before upscaling)" : "Model Resolution (after upscaling)",
						&modelIndex, modelResolutions, IM_ARRAYSIZE(modelResolutions)))
					percent = kModelPercents[std::clamp(modelIndex, 0, static_cast<int>(std::size(kModelPercents)) - 1)];
				if (auto _tt = Util::HoverTooltipWrapper()) {
					ImGui::TextUnformatted("Size the AI model works at, as a share of its input. Lower = cheaper (roughly with the pixel count): 50% is about a quarter of the model's time.");
					ImGui::TextUnformatted("After upscaling on a 4K screen: 67% = 2560x1440 (same cost as Quality before upscaling), 50% = 1920x1080, 40% = 1536x864.");
					ImGui::TextUnformatted("The picture itself stays full resolution: only the model's changes are made smaller and scaled back up (following depth and colour, so edges stay clean). Lower = those changes are softer.");
					ImGui::TextUnformatted("Separate values for before and after upscaling (defaults 100% and 50%).");
				}
			}

			if (before)
				ImGui::TextDisabled("Curve from: %s", NeuralRendering::ToneSourceText());

			float& toneStrength = before ? nr.tonePreservationBefore : nr.tonePreservationAfter;
			ImGui::SliderFloat(before ? "Tone Preservation (before upscaling)" : "Tone Preservation (after upscaling)",
				&toneStrength, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextUnformatted("Keeps the overall brightness and colour of each area as it was, while keeping the model's local lighting and detail.");
				ImGui::TextUnformatted("0 = the model's result as is. 1 = large-scale tone fully locked to the input. Separate values for before and after upscaling (defaults 0.5 and 0).");
			}

			// (49h)
			ImGui::Checkbox("Stabilise Neural Rendering", &nr.stabilize);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::TextUnformatted("Off (default): the model's result as is.");
				ImGui::TextUnformatted("On: the change the model makes is blended with last frame's change (following motion, checked against depth, and never outside what nearby pixels show this frame), so its re-lighting flickers and crawls less. Fast motion keeps this frame's change. Costs one small extra pass and two frame-sized textures.");
			}

			{
				const auto& frameStatus = NeuralRendering::GetFrameStatus();
				const auto& nrRenderer = NeuralRendering::Renderer::Instance();
				if (frameStatus.running) {
					ImGui::Text("Now: %s, %ux%u, model %u%% = %ux%u, network %ux%u", frameStatus.beforeUpscaling ? "before upscaling" : "after upscaling",
						frameStatus.width, frameStatus.height, frameStatus.modelPercent, frameStatus.workWidth, frameStatus.workHeight,
						frameStatus.paddedWidth, frameStatus.paddedHeight);
					if (nrRenderer.ModelGpuMs() > 0.0f)
						ImGui::Text("Model GPU time: %.2f ms (on its own device)", nrRenderer.ModelGpuMs());
					// (batch 42a) The three overlay rows, when the overlay's GPU table is up.
					auto* timers = Util::GpuPassTimers::GetSingleton();
					const float prepareMs = timers->SmoothedMs(Util::GpuBucket::NeuralRendering);
					const float modelMs = timers->SmoothedMs(Util::GpuBucket::NeuralRenderingModel);
					const float finalizeMs = timers->SmoothedMs(Util::GpuBucket::NeuralRenderingFinalize);
					if (prepareMs + modelMs + finalizeMs > 0.0f)
						ImGui::Text("Frame cost: %.2f ms = prepare %.2f + model %.2f + finalize %.2f", prepareMs + modelMs + finalizeMs,
							prepareMs, modelMs, finalizeMs);
					else
						ImGui::TextDisabled("Frame cost: open the Performance Overlay's GPU table to measure");
				} else {
					ImGui::TextDisabled("Now: not running");
				}
			}

			if (ImGui::Button("Reset Neural Rendering", { -1, 0 }))
				NeuralRendering::Reset();
			if (auto _tt = Util::HoverTooltipWrapper())
				ImGui::TextUnformatted("Shuts Neural Rendering down and restarts it on the next frame. Use after replacing the DLL or after a failure.");
		}
		ImGui::TreePop();
	}
}

void Upscaling::SaveSettingsValues(json& o_json) const
{
	o_json = settings;
}

void Upscaling::SaveSettings(json& o_json)
{
	SaveSettingsValues(o_json);
	auto iniSettingCollection = globals::game::iniPrefSettingCollection;
	if (iniSettingCollection) {
		auto setting = iniSettingCollection->GetSetting("bUseTAA:Display");
		if (setting) {
			iniSettingCollection->WriteSetting(setting);
		}
	}
}

namespace
{
	// (45a) Neural Rendering options taken off the page and pinned. Their JSON keys still load (and
	// are saved with these values); the code paths that read them are unchanged.
	void PinNeuralRenderingOptions(Upscaling::NeuralRenderingSettings& a_nr)
	{
		a_nr.useAutoMask = true;
		a_nr.uiCorrection = true;
		a_nr.tuningAtCreate = true;  // so Intensity / strengths / Style actually reach the model
		a_nr.allowWithFrameGeneration = true;  // T0: must coexist with frame generation
		a_nr.residualMode = 1;  // Log-Ratio Split
		a_nr.padToNetworkGrid = true;
		a_nr.toneMatchedInput = true;
		a_nr.inputPrecision = 0;  // 8-bit
		a_nr.jitterAwareMotion = true;
		a_nr.protectSky = false;
	}
}

void Upscaling::LoadSettings(json& o_json)
{
	// (44a) HDR Output is its own feature now; 43b saved its settings here (hdrOutput).
	HDROutput::StashLegacyUpscalingJson(o_json);
	settings = o_json;
	// (53ad) Every RR participant reconciles with the loaded route once (RRRoute::Reconcile).
	rrEvaluateOk = true;
	++rrEpoch;
	PinNeuralRenderingOptions(settings.neuralRendering);

	// (45o) Sharpening is one RCAS strength (0 = off). Once, from a profile that still has the old method
	// (45a-45n: 0 Off, 1 RCAS, 2 NIS) or only the NIS strength (before 45a: 0 = off, else NIS): Off -> 0,
	// RCAS -> its strength, NIS -> RCAS at the default strength. Those keys are dropped on the next save.
	if (o_json.is_object() && (o_json.contains("sharpeningMethodDLSS") || o_json.contains("sharpnessDLSS"))) {
		uint method = 0;
		if (o_json.contains("sharpeningMethodDLSS") && o_json["sharpeningMethodDLSS"].is_number_unsigned())
			method = o_json["sharpeningMethodDLSS"].get<uint>();
		else if (!o_json.contains("sharpeningMethodDLSS") && o_json["sharpnessDLSS"].is_number() && o_json["sharpnessDLSS"].get<float>() > 0.0f)
			method = 2;
		if (method == 0)
			settings.sharpnessRCAS = 0.0f;
		else if (method != 1)
			settings.sharpnessRCAS = Settings{}.sharpnessRCAS;
		logger::info("[Upscaling] Sharpening method {} migrated: RCAS strength {:.2f}", method, settings.sharpnessRCAS);
	}
	settings.sharpnessRCAS = std::isfinite(settings.sharpnessRCAS) ? std::clamp(settings.sharpnessRCAS, 0.0f, 1.0f) : Settings{}.sharpnessRCAS;
	if (o_json.is_object() && o_json.contains("frameLimitMode"))
		logger::info("[Upscaling] Legacy Frame Limiter setting dropped: the Reflex Frame Limit ({}) is the only cap (0 = automatic)", settings.reflexFrameLimit);
	settings.reflexPacerMarginMs = std::isfinite(settings.reflexPacerMarginMs) ? std::clamp(settings.reflexPacerMarginMs, -2.0f, 8.0f) : 1.0f;

	// Sanitize loaded settings to ensure enum indices are valid
	constexpr auto enumCount = 4;  // UpscaleMethod has 4 values: kNONE, kTAA, kFSR, kDLSS
	if (settings.upscaleMethod >= static_cast<uint>(enumCount)) {
		logger::warn("[Upscaling] Loaded upscaleMethod {} out of range, clamping to {}", settings.upscaleMethod, enumCount ? enumCount - 1 : 0);
		settings.upscaleMethod = enumCount ? enumCount - 1 : 0;
	}
	if (settings.upscaleMethodNoDLSS >= static_cast<uint>(enumCount)) {
		logger::warn("[Upscaling] Loaded upscaleMethodNoDLSS {} out of range, clamping to {}", settings.upscaleMethodNoDLSS, enumCount ? enumCount - 1 : 0);
		settings.upscaleMethodNoDLSS = enumCount ? enumCount - 1 : 0;
	}
	if (settings.frameGenerationMode > 1) {
		logger::warn("[Upscaling] Loaded frameGenerationMode {} out of range, clamping to enabled", settings.frameGenerationMode);
		settings.frameGenerationMode = 1;
	}
	if (settings.frameGenerationMultiplier < kMinFrameGenerationMultiplier ||
		settings.frameGenerationMultiplier > kMaxFrameGenerationMultiplier) {
		logger::warn("[Upscaling] Loaded frameGenerationMultiplier {} out of range, falling back to {}x",
			settings.frameGenerationMultiplier, kMinFrameGenerationMultiplier);
		settings.frameGenerationMultiplier = kMinFrameGenerationMultiplier;
	}
	constexpr auto frameGenerationBackendCount = static_cast<uint>(FrameGenerationBackend::kCount);
	if (settings.frameGenerationBackend >= frameGenerationBackendCount) {
		logger::warn("[Upscaling] Loaded frameGenerationBackend {} out of range, falling back to FSR 3.1", settings.frameGenerationBackend);
		settings.frameGenerationBackend = static_cast<uint>(FrameGenerationBackend::kFSR3FG);
	}
	constexpr auto dlssPresetCount = static_cast<uint>(DLSSModelPreset::kCount);
	if (settings.DLSSPreset >= dlssPresetCount) {
		const auto fallback = static_cast<uint>(DLSSModelPreset::kK);
		logger::warn("[Upscaling] Loaded DLSSPreset {} out of range, falling back to K ({})", settings.DLSSPreset, fallback);
		settings.DLSSPreset = fallback;
	}
	// D, E and F are the selectable Ray Reconstruction models (45k: E added). The enum keeps its
	// original values so a saved profile is never silently remapped onto a different model;
	// kDefault (not offered) is coerced to D, which is what the RR path ran hardcoded before
	// the setting existed.
	if (settings.DLSSDPreset != static_cast<uint>(DLSSDModelPreset::kD) && settings.DLSSDPreset != static_cast<uint>(DLSSDModelPreset::kE) &&
		settings.DLSSDPreset != static_cast<uint>(DLSSDModelPreset::kF)) {
		const auto fallback = static_cast<uint>(DLSSDModelPreset::kD);
		logger::warn("[Upscaling] Loaded DLSSDPreset {} is not a selectable model, falling back to D ({})", settings.DLSSDPreset, fallback);
		settings.DLSSDPreset = fallback;
	}
	auto iniSettingCollection = globals::game::iniPrefSettingCollection;
	if (iniSettingCollection) {
		auto setting = iniSettingCollection->GetSetting("bUseTAA:Display");
		if (setting) {
			iniSettingCollection->ReadSetting(setting);
		}
	}
}

void Upscaling::RestoreDefaultSettings()
{
	settings = {};
	PinNeuralRenderingOptions(settings.neuralRendering);
	rrEvaluateOk = true;
	++rrEpoch;  // (53ad)
}

void Upscaling::DataLoaded()
{
	// Fix screenshots fix from Engine Fixes
	RE::GetINISetting("bUseTAA:Display")->data.b = false;
}

void Upscaling::Load()
{
	*(uintptr_t*)&ptrD3D11CreateDeviceAndSwapChainUpscaling = SKSE::PatchIAT(hk_D3D11CreateDeviceAndSwapChainUpscaling, "d3d11.dll", "D3D11CreateDeviceAndSwapChain");
}

struct BSImageSpace_Init_FXAA
{
	static void thunk()
	{
		func();

		// Force FXAA off safely
		auto fxaaEnabled = reinterpret_cast<bool*>(REL::RelocationID(513281, 391028).address());
		*fxaaEnabled = false;
	}
	static inline REL::Relocation<decltype(thunk)> func;
};
void Upscaling::PostPostLoad()
{
	bool isGOG = !GetModuleHandle(L"steam_api64.dll");
	stl::detour_thunk<MenuManagerDrawInterfaceStartHook>(REL::RelocationID(79947, 82084));

	// Calculates resolution and jitter
	stl::write_thunk_call<Main_UpdateJitter>(REL::RelocationID(75460, 77245).address() + REL::Relocate(0xE5, isGOG ? 0x133 : 0xE2, 0x104));

	// Disables the original dynamic resolution system
	REL::safe_write(REL::RelocationID(35556, 36555).address() + REL::Relocate(0x2D, 0x2D, 0x25), REL::NOP5, sizeof(REL::NOP5));

	// Performs upscaling in between volumetric lighting and post processing
	stl::write_thunk_call<Main_PostProcessing>(REL::RelocationID(100430, 107148).address() + REL::Relocate(0x1F0, 0x1E7, 0x206));

	// Patches RSSetScissorRect calls to use dynamic resolution
	// This is a PC-specific function hence it was missing
	if (!globals::game::isVR)
		stl::detour_thunk<SetScissorRect>(REL::RelocationID(75564, 77365));

	// Patches facegen texture generation to not use dynamic resolution
	stl::detour_thunk<BSFaceGenManager_UpdatePendingCustomizationTextures>(REL::RelocationID(26455, 27041));

	// Patches precipitation camera to not use dynamic resolution
	stl::write_thunk_call<Main_RenderPrecipitation>(REL::RelocationID(35560, 36559).address() + REL::Relocate(0x3A1, 0x3A1, 0x2FA));

	// Forces FXAA off
	stl::detour_thunk<BSImageSpace_Init_FXAA>(REL::RelocationID(98974, 105626));

	logger::info("[Upscaling] Installed hooks");
}

Upscaling::UpscaleMethod Upscaling::GetUpscaleMethod()
{
	const auto method = (UpscaleMethod)(streamline.featureDLSS ? settings.upscaleMethod : settings.upscaleMethodNoDLSS);
	// (53k, upstream 15dc9d0de) FSR 3 does not work under RenderDoc: TAA while renderdoc.dll is in the process.
	return method == UpscaleMethod::kFSR && RenderDoc::IsLoaded() ? UpscaleMethod::kTAA : method;
}

void Upscaling::SetRayReconstruction(bool a_on)
{
	// (53ad) The global RR route: every participant (RT sun / point lights, SSRT specular) follows on the epoch change (RRRoute::Reconcile).
	if (settings.enableDLSSRR == a_on)
		return;
	settings.enableDLSSRR = a_on;
	rrEvaluateOk = true;
	++rrEpoch;
	logger::info("[Upscaling] Ray Reconstruction {} (global route, epoch {})", a_on ? "on" : "off", rrEpoch);
}

bool Upscaling::RRRunning()
{
	// (53ar) + the RR interop textures exist: without them the evaluate is skipped (no result, so rrEvaluateOk stays true), and a failed
	// creation is retried only when RR is switched; the participants must then run their own denoisers, not raw rays.
	return loaded && settings.enableDLSSRR && streamline.featureDLSS_RR && GetUpscaleMethod() == UpscaleMethod::kDLSS && d3d12SwapChainActive &&
	       dx12SwapChain.RRResourcesPresent() && rrEvaluateOk;
}

const char* Upscaling::RRUnavailableReason() const
{
	if (!loaded)
		return "Upscaling is not loaded.";
	if (RenderDoc::IsLoaded())
		return "RenderDoc mode: no DLSS this session.";
	if (!streamline.featureDLSS_RR)
		return "DLSS Ray Reconstruction is not available on this setup (needs an NVIDIA RTX GPU and the DLSS RR files).";
	return nullptr;
}

const char* Upscaling::RRNotRunningReason()
{
	if (!settings.enableDLSSRR || RRRunning())
		return nullptr;
	if (const char* reason = RRUnavailableReason())
		return reason;
	if (GetUpscaleMethod() != UpscaleMethod::kDLSS)
		return "Upscaling is not set to DLSS.";
	if (!d3d12SwapChainActive)
		return "the DLSS interop is not active.";
	if (!dx12SwapChain.RRResourcesPresent())
		return "its textures are not created yet, or could not be created (low video memory? see the log; switch RR off and on to retry).";
	return "the last Ray Reconstruction evaluate failed (see the log).";
}

bool Upscaling::RRCombo(const char* a_label, int* a_index, const char* const a_items[], int a_count, int a_rrIndex)
{
	auto& upscaling = globals::features::upscaling;
	const char* unavailable = upscaling.RRUnavailableReason();
	const int current = std::clamp(*a_index, 0, a_count - 1);
	bool picked = false;
	if (ImGui::BeginCombo(a_label, a_items[current])) {
		for (int i = 0; i < a_count; ++i) {
			const bool disabled = i == a_rrIndex && unavailable != nullptr;
			if (ImGui::Selectable(a_items[i], i == current, disabled ? ImGuiSelectableFlags_Disabled : 0) && i != current) {
				*a_index = i;
				picked = true;
			}
			if (disabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
				ImGui::SetTooltip("%s", unavailable);
			if (i == current)
				ImGui::SetItemDefaultFocus();
		}
		ImGui::EndCombo();
	}
	return picked;
}

void Upscaling::CreateUpscalingTextureResources(UpscaleMethod a_upscalemethod, bool a_enableDLSSRR)
{
	logger::debug("[Upscaling] Creating texture resources for method {} ({}), DLSS-RR enabled: {}", static_cast<int>(a_upscalemethod), magic_enum::enum_name(a_upscalemethod), a_enableDLSSRR);

	auto renderer = globals::game::renderer;
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	D3D11_TEXTURE2D_DESC texDesc{};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
	main.texture->GetDesc(&texDesc);
	main.SRV->GetDesc(&srvDesc);
	main.UAV->GetDesc(&uavDesc);

	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	// (46p) Save GPU Memory (always, 47m): DLSS writes its masks into the D3D12 interop pair (reactiveMaskShared12 /
	// transparencyCompositionMaskShared12); these two D3D11 ones are read only by FSR.
	if (a_upscalemethod == UpscaleMethod::kFSR) {
		texDesc.Format = DXGI_FORMAT_R8_UNORM;
		srvDesc.Format = texDesc.Format;
		uavDesc.Format = texDesc.Format;

		if (!reactiveMaskTexture) {
			reactiveMaskTexture = std::make_unique<Texture2D>(texDesc);
			reactiveMaskTexture->CreateSRV(srvDesc);
			reactiveMaskTexture->CreateUAV(uavDesc);
		}

		if (!transparencyCompositionMaskTexture) {
			transparencyCompositionMaskTexture = std::make_unique<Texture2D>(texDesc);
			transparencyCompositionMaskTexture->CreateSRV(srvDesc);
			transparencyCompositionMaskTexture->CreateUAV(uavDesc);
		}
	}

	// Motion vector copy texture is only needed for DLSS
	if (a_upscalemethod == UpscaleMethod::kDLSS) {
		if (!motionVectorCopyTexture) {
			auto& motionVector = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];

			D3D11_TEXTURE2D_DESC motionTexDesc{};
			motionVector.texture->GetDesc(&motionTexDesc);

			texDesc.Format = motionTexDesc.Format;
			srvDesc.Format = texDesc.Format;
			uavDesc.Format = texDesc.Format;

			motionVectorCopyTexture = std::make_unique<Texture2D>(motionTexDesc);
			motionVectorCopyTexture->CreateSRV(srvDesc);
			motionVectorCopyTexture->CreateUAV(uavDesc);
		}
	}
}

void Upscaling::DestroyUpscalingTextureResources(UpscaleMethod a_upscalemethod)
{
	logger::debug("[Upscaling] Destroying texture resources for method {} ({})", static_cast<int>(a_upscalemethod), magic_enum::enum_name(a_upscalemethod));

	// Clean up D3D11 textures that are no longer needed
	// Only destroy textures when switching away from methods that use them
	// (batch 16, item 3) These three were the one place in the repo that already released
	// correctly, but by hand: null the three views, then `delete`. As unique_ptrs a single
	// reset() does the same thing, and the members can no longer be leaked by a future edit
	// that forgets the delete.
	if (a_upscalemethod != UpscaleMethod::kFSR) {  // (46p) not read with DLSS either (Save GPU Memory, always since 47m)
		reactiveMaskTexture.reset();
		transparencyCompositionMaskTexture.reset();
	}

	// Motion vector copy texture is only needed for DLSS - destroy when switching away from DLSS
	if (a_upscalemethod != UpscaleMethod::kDLSS) {
		motionVectorCopyTexture.reset();
	}
}

void Upscaling::CopyRenderedArea(ID3D11DeviceContext* a_context, ID3D11Resource* a_dst, ID3D11Resource* a_src) const
{
	if (!a_context || !a_dst || !a_src)
		return;
	const auto screenSize = globals::state->screenSize;
	if ((resolutionScale.x >= 1.0f && resolutionScale.y >= 1.0f) || screenSize.x < 1.0f || screenSize.y < 1.0f) {
		a_context->CopyResource(a_dst, a_src);
		return;
	}
	D3D11_BOX box{};
	box.right = static_cast<UINT>(std::min(screenSize.x, std::ceil(screenSize.x * resolutionScale.x) + 1.0f));
	box.bottom = static_cast<UINT>(std::min(screenSize.y, std::ceil(screenSize.y * resolutionScale.y) + 1.0f));
	box.back = 1;
	a_context->CopySubresourceRegion(a_dst, 0, 0, 0, 0, a_src, 0, &box);
}

void Upscaling::CheckResources(UpscaleMethod a_upscalemethod)
{
	// (46p) Save GPU Memory (always, 47m): the RR-only interop textures follow Ray Reconstruction (created at once when it goes on).
	if (d3d12SwapChainActive)
		dx12SwapChain.SetRRResourcesWanted(settings.enableDLSSRR);

	static auto previousUpscaleMode = UpscaleMethod::kTAA;
	static bool previousFrameGenMode = false;
	static bool previousRR = false;

	bool frameGenModeCurrent = (IsFrameGenerationEnabled() && d3d12SwapChainActive);
	bool frameGenModeChanged = frameGenModeCurrent != previousFrameGenMode;
	bool upscaleModeChanged = (previousUpscaleMode != a_upscalemethod);
	bool rrChanged = (settings.enableDLSSRR != previousRR);

	if (upscaleModeChanged || frameGenModeChanged || rrChanged) {
		logger::debug("[Upscaling] Resource change detected - Upscale: {} ({}) -> {} ({}), FrameGen: {} -> {} (d3d12Active={}), DLSS RR: {} -> {}",
			static_cast<int>(previousUpscaleMode), magic_enum::enum_name(previousUpscaleMode), static_cast<int>(a_upscalemethod), magic_enum::enum_name(a_upscalemethod), previousFrameGenMode, frameGenModeCurrent, d3d12SwapChainActive, previousRR, settings.enableDLSSRR);

		// Destroy previous upscaling method resources (only if they were actually active)
		if (upscaleModeChanged) {
			DestroyUpscalingTextureResources(a_upscalemethod);

			// Only destroy SDK resources if the previous method was actually performing upscaling
			if (previousUpscalingWasActive) {
				if (previousUpscaleMode == UpscaleMethod::kDLSS)
					if (previousRR)
					streamline.DestroyDLSSRRResources(true);
				else
					streamline.DestroyDLSSResources(true);
				else if (previousUpscaleMode == UpscaleMethod::kFSR)
					fidelityFX.DestroyFSRResources();
			}
			if (a_upscalemethod == UpscaleMethod::kFSR)
				fidelityFX.CreateFSRResources();
		}

		if (a_upscalemethod == UpscaleMethod::kDLSS) {
			if (!upscaleModeChanged && rrChanged) {
				if (previousRR)
					streamline.DestroyDLSSRRResources();
				else
					streamline.DestroyDLSSResources();
			}
		}

		// Create new upscaling method resources
		if (upscaleModeChanged || rrChanged) {
			CreateUpscalingTextureResources(a_upscalemethod, settings.enableDLSSRR);
		}

		// Update tracking for next call
		previousUpscaleMode = a_upscalemethod;
		previousFrameGenMode = (IsFrameGenerationEnabled() && d3d12SwapChainActive);
		previousRR = settings.enableDLSSRR;
		previousUpscalingWasActive = IsUpscalingActive();
	}
}

ID3D11ComputeShader* Upscaling::GetEncodeTexturesCS()
{
	auto upscaleMethod = GetUpscaleMethod();
	uint methodIndex = (uint)upscaleMethod;

	if (!encodeTexturesCS[methodIndex]) {
		logger::debug("Compiling EncodeTexturesCS.hlsl for upscale method {}", methodIndex);

		std::vector<std::pair<const char*, const char*>> defines;

		// Add upscale method define
		switch (upscaleMethod) {
		case UpscaleMethod::kDLSS:
			defines.push_back({ "DLSS", "" });
			break;
		case UpscaleMethod::kFSR:
			defines.push_back({ "FSR", "" });
			break;
		default:
			// No define for NONE or TAA
			break;
		}

		encodeTexturesCS[methodIndex].attach((ID3D11ComputeShader*)Util::CompileShader(L"Data/Shaders/Upscaling/EncodeTexturesCS.hlsl", defines, "cs_5_0"));
	}
	return encodeTexturesCS[methodIndex].get();
}

ID3D11PixelShader* Upscaling::GetDepthRefractionUpscalePS()
{
	if (!depthRefractionUpscalePS) {
		logger::debug("Compiling DepthRefractionUpscalePS.hlsl");
		std::vector<std::pair<const char*, const char*>> defines = { { "PSHADER", "" } };
		depthRefractionUpscalePS.attach((ID3D11PixelShader*)Util::CompileShader(L"Data/Shaders/Upscaling/DepthRefractionUpscalePS.hlsl", defines, "ps_5_0"));
	}

	return depthRefractionUpscalePS.get();
}

ID3D11PixelShader* Upscaling::GetUnderwaterMaskUpscalePS()
{
	if (!underwaterMaskUpscalePS) {
		logger::debug("Compiling UnderwaterMaskPS.hlsl");
		std::vector<std::pair<const char*, const char*>> defines = { { "PSHADER", "" } };
		underwaterMaskUpscalePS.attach((ID3D11PixelShader*)Util::CompileShader(L"Data/Shaders/Upscaling/UnderwaterMaskUpscalePS.hlsl", defines, "ps_5_0"));
	}

	return underwaterMaskUpscalePS.get();
}

ID3D11VertexShader* Upscaling::GetUpscaleVS()
{
	if (!upscaleVS) {
		logger::debug("Compiling UpscaleVS.hlsl");
		upscaleVS.attach((ID3D11VertexShader*)Util::CompileShader(L"Data/Shaders/Upscaling/UpscaleVS.hlsl", { { "VSHADER", "" } }, "vs_5_0"));
	}

	return upscaleVS.get();
}

int32_t GetJitterPhaseCount(int32_t renderWidth, int32_t displayWidth)
{
	const float basePhaseCount = 8.0f;
	const int32_t jitterPhaseCount = int32_t(basePhaseCount * pow((float(displayWidth) / renderWidth), 2.0f));
	return jitterPhaseCount;
}

// Calculate halton number for index and base.
static float Halton(int32_t index, int32_t base)
{
	float f = 1.0f, result = 0.0f;

	for (int32_t currentIndex = index; currentIndex > 0;) {
		f /= (float)base;
		result = result + f * (float)(currentIndex % base);
		currentIndex = (uint32_t)(floorf((float)(currentIndex) / (float)(base)));
	}

	return result;
}

void GetJitterOffset(float* outX, float* outY, int32_t index, int32_t phaseCount)
{
	const float x = Halton((index % phaseCount) + 1, 2) - 0.5f;
	const float y = Halton((index % phaseCount) + 1, 3) - 0.5f;

	*outX = x;
	*outY = y;
}

void Upscaling::ConfigureTAA()
{
	auto upscaleMethod = GetUpscaleMethod();

	auto imageSpaceManager = RE::ImageSpaceManager::GetSingleton();
	GET_INSTANCE_MEMBER(BSImagespaceShaderISTemporalAA, imageSpaceManager);

	// Disable water TAA when upscaling is enabled
	bool* enableWaterTAA = reinterpret_cast<bool*>(reinterpret_cast<uintptr_t>(BSImagespaceShaderISTemporalAA) + 0x38LL);
	*enableWaterTAA = upscaleMethod == UpscaleMethod::kNONE || upscaleMethod == UpscaleMethod::kTAA;

	// Force enable TAA if needed
	BSImagespaceShaderISTemporalAA->taaEnabled = upscaleMethod != UpscaleMethod::kNONE;
}

void Upscaling::ConfigureUpscaling(RE::BSGraphics::State* a_viewport)
{
	auto upscaleMethod = GetUpscaleMethod();
	const bool mapRenderingContext = IsDLSSGMapRenderingContext();
	if (mapRenderingContext != dlssGMapRenderingContextActive) {
		if (mapRenderingContext) {
			// The map uses a different camera domain. Reset SR on its first frame,
			// while the Present state machine keeps FG off for that token only.
			Util::ViewHistory::NoteEvent(Util::ViewHistory::kMapContext, "map opened");  // (stage C) + Streamline's own request
			logger::info("[Upscaling] MapMenu opened; resetting DLSS SR while frame generation remains off for one token");
		} else {
			// ConfigureUpscaling runs before the deferred constants and DLSS SR
			// dispatch for this world frame, so the reset reaches SR before it can
			// consume the preceding map-camera history.
			Util::ViewHistory::NoteEvent(Util::ViewHistory::kMapContext, "map closed");
			logger::info("[Upscaling] MapMenu closed; resetting DLSS SR history for the first world frame");
		}
		dlssGMapRenderingContextActive = mapRenderingContext;
	}

	// (52g; always on since 53a) Temporal reset on camera cuts: the events after which the previous frame has nothing to do with this one
	// (loading screen end, menu close, POV switch). (stage C, C1) Detected by ViewHistory now (one detector; it also feeds Streamline's own
	// request for the old arm). ConfigureUpscaling runs before this frame's constants are submitted, so the reset lands in this frame.
	Util::ViewHistory::PollEngineEvents();

	// Delete or create resources as necessary
	CheckResources(upscaleMethod);

	// The game defaults this to a non-zero value
	auto fDRClampOffset = RE::GetINISetting("fDRClampOffset:Display");
	fDRClampOffset->data.f = 0.0f;

	// Cache original TAA values for UI
	projectionPosScaleX = a_viewport->projectionPosScaleX;
	projectionPosScaleY = a_viewport->projectionPosScaleY;

	// Get full screen size
	auto state = globals::state;
	auto screenSize = state->screenSize;

	auto screenWidth = static_cast<int>(screenSize.x);
	auto screenHeight = static_cast<int>(screenSize.y);

	if (upscaleMethod != UpscaleMethod::kNONE && upscaleMethod != UpscaleMethod::kTAA) {
		float2 resolutionScaleBase = { 1.0f, 1.0f };

		if (upscaleMethod == UpscaleMethod::kDLSS && !settings.enableDLSSRR) {
			resolutionScaleBase = streamline.GetInputResolutionScale((uint32_t)screenSize.x, (uint32_t)screenSize.y, settings.qualityMode);
		} else if (upscaleMethod == UpscaleMethod::kDLSS && settings.enableDLSSRR) {
			resolutionScaleBase = streamline.GetInputResolutionScaleRR((uint32_t)screenSize.x, (uint32_t)screenSize.y, settings.qualityMode);
		} else if (upscaleMethod == UpscaleMethod::kFSR) {
			resolutionScaleBase = fidelityFX.GetInputResolutionScale((uint32_t)screenSize.x, (uint32_t)screenSize.y, settings.qualityMode);
		}

		auto renderWidth = static_cast<int>(screenWidth * resolutionScaleBase.x);
		auto renderHeight = static_cast<int>(screenHeight * resolutionScaleBase.y);

		// Use precise scale if the integer conversion doesn't change the dimensions
		if (renderWidth == screenWidth && renderHeight == screenHeight) {
			// For DLAA and other 1:1 modes, ensure exactly 1.0
			resolutionScale.x = 1.0f;
			resolutionScale.y = 1.0f;
		} else {
			resolutionScale.x = static_cast<float>(renderWidth) / static_cast<float>(screenWidth);
			resolutionScale.y = static_cast<float>(renderHeight) / static_cast<float>(screenHeight);
		}

		auto phaseCount = GetJitterPhaseCount(renderWidth, screenWidth);

		GetJitterOffset(&jitter.x, &jitter.y, state->frameCount, phaseCount);

		if (globals::game::isVR)
			a_viewport->projectionPosScaleX = -jitter.x / renderWidth;
		else
			a_viewport->projectionPosScaleX = -2.0f * jitter.x / renderWidth;

		a_viewport->projectionPosScaleY = 2.0f * jitter.y / renderHeight;
	} else {
		resolutionScale = { 1.0f, 1.0f };

		if (globals::game::isVR)
			jitter.x = -a_viewport->projectionPosScaleX * screenWidth;
		else
			jitter.x = -a_viewport->projectionPosScaleX * screenWidth / 2.0f;

		jitter.y = a_viewport->projectionPosScaleY * screenHeight / 2.0f;
	}

	auto& runtimeData = a_viewport->GetRuntimeData();

	runtimeData.dynamicResolutionPreviousWidthRatio = dynamicResolutionWidthRatio;
	runtimeData.dynamicResolutionPreviousHeightRatio = dynamicResolutionHeightRatio;
	runtimeData.dynamicResolutionWidthRatio = resolutionScale.x;
	runtimeData.dynamicResolutionHeightRatio = resolutionScale.y;

	dynamicResolutionWidthRatio = resolutionScale.x;
	dynamicResolutionHeightRatio = resolutionScale.y;
	UpdateRenderAllocSize();  // (46q)

	// Disable dynamic resolution unless the game explicitly enables it
	if (!globals::game::isVR)
		runtimeData.dynamicResolutionLock = 1;

	// If running in VR and an external upscaler is active, force-disable
	// the engine's depth-buffer culling immediately. This ensures that
	// enabling upscaling at runtime (after game load) does not leave the
	// VR depth-buffer culling enabled which can cause incorrect occlusion.
	if (globals::game::isVR) {
		auto& vr = globals::features::vr;
		if (IsUpscalingActive()) {
			if (vr.gDepthBufferCulling) {
				if (*vr.gDepthBufferCulling) {
					*vr.gDepthBufferCulling = false;
					logger::info("[Upscaling] VR detected - forcing depth buffer culling OFF due to active downscaling upscaler (scale={})", resolutionScale.x);
				}
			} else {
				logger::warn("[Upscaling] VR depth buffer culling pointer is null, cannot force disable");
			}
		}
	}
}

void Upscaling::SetupResources()
{
	QueryPerformanceFrequency(&qpf);

	auto renderer = globals::game::renderer;
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	D3D11_TEXTURE2D_DESC texDesc{};
	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};

	main.texture->GetDesc(&texDesc);
	main.SRV->GetDesc(&srvDesc);
	main.UAV->GetDesc(&uavDesc);

	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	srvDesc.Format = texDesc.Format;
	uavDesc.Format = texDesc.Format;

	D3D11_DEPTH_STENCIL_DESC depthStencilDesc = {};
	depthStencilDesc.DepthEnable = true;                           // Enable depth testing
	depthStencilDesc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;  // Write to all depth bits
	depthStencilDesc.DepthFunc = D3D11_COMPARISON_ALWAYS;          // Always pass depth test (write all depths)

	if (globals::game::isVR) {
		depthStencilDesc.StencilEnable = true;     // Enable stencil testing
		depthStencilDesc.StencilReadMask = 0xFF;   // Read all stencil bits
		depthStencilDesc.StencilWriteMask = 0xFF;  // Write to all stencil bits

		// Configure front-facing stencil operations
		depthStencilDesc.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;       // Replace on stencil fail
		depthStencilDesc.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;  // Replace on depth fail
		depthStencilDesc.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;    // Replace on pass
		depthStencilDesc.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;       // Always pass stencil test

		// Configure back-facing stencil operations (same as front)
		depthStencilDesc.BackFace.StencilFailOp = depthStencilDesc.FrontFace.StencilFailOp;
		depthStencilDesc.BackFace.StencilDepthFailOp = depthStencilDesc.FrontFace.StencilDepthFailOp;
		depthStencilDesc.BackFace.StencilPassOp = depthStencilDesc.FrontFace.StencilPassOp;
		depthStencilDesc.BackFace.StencilFunc = depthStencilDesc.FrontFace.StencilFunc;
	} else {
		depthStencilDesc.StencilEnable = false;  // Disable stencil testing
	}

	DX::ThrowIfFailed(globals::d3d::device->CreateDepthStencilState(&depthStencilDesc, upscaleDepthStencilState.put()));

	// Create jitter offset constant buffer for depth upscaling
	jitterCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<JitterCB>());

	// Create upscaling data constant buffer for encode textures compute shader
	upscalingDataCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<UpscalingDataCB>());

	// Create blend state for depth upscaling
	D3D11_BLEND_DESC blendDesc = {};
	blendDesc.AlphaToCoverageEnable = false;
	blendDesc.IndependentBlendEnable = false;
	blendDesc.RenderTarget[0].BlendEnable = false;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	DX::ThrowIfFailed(globals::d3d::device->CreateBlendState(&blendDesc, upscaleBlendState.put()));

	// Create rasterizer state for fullscreen rendering
	D3D11_RASTERIZER_DESC rasterizerDesc = {};
	rasterizerDesc.FillMode = D3D11_FILL_SOLID;
	rasterizerDesc.CullMode = D3D11_CULL_NONE;
	rasterizerDesc.FrontCounterClockwise = false;
	rasterizerDesc.DepthBias = 0;
	rasterizerDesc.DepthBiasClamp = 0.0f;
	rasterizerDesc.SlopeScaledDepthBias = 0.0f;
	rasterizerDesc.DepthClipEnable = false;
	rasterizerDesc.ScissorEnable = false;
	rasterizerDesc.MultisampleEnable = false;
	rasterizerDesc.AntialiasedLineEnable = false;
	DX::ThrowIfFailed(globals::d3d::device->CreateRasterizerState(&rasterizerDesc, upscaleRasterizerState.put()));

	CheckResources(GetUpscaleMethod());

	if (d3d12SwapChainActive)
		dx12SwapChain.CreateSharedResources();

	// (batch 43) Native HDR: the fp16 scene target and the image-space target upgrade (HDR session only).
	if (d3d12SwapChainActive)
		HDROutput::SetupResources();

	copyDepthToSharedBufferPS.attach((ID3D11PixelShader*)Util::CompileShader(L"Data\\Shaders\\Upscaling\\CopyDepthToSharedBufferPS.hlsl", { { "PSHADER", "" } }, "ps_5_0"));
}

void Upscaling::ClearShaderCache()
{
	HDROutput::ClearShaderCache();
	for (int i = 0; i < 5; ++i) {
		encodeTexturesCS[i] = nullptr;  // com_ptr automatically releases
	}

	rcas.ClearShaderCache();
	MotionVectors::ClearShaderCache();   // (54a) the debug view
	depthRefractionUpscalePS = nullptr;  // com_ptr automatically releases
	underwaterMaskUpscalePS = nullptr;   // com_ptr automatically releases
	upscaleVS = nullptr;                 // com_ptr automatically releases
}

void Upscaling::CopySharedD3D12Resources()
{
	globals::state->BeginPerfEvent("Copy Shared D3D12 Resources");

	auto renderer = globals::game::renderer;
	auto context = globals::d3d::context;

	if (IsDLSSGBackend()) {
		// Capture this while the rendering scale for the current frame is still
		// active. PostDisplay restores the game's viewport ratios before Present,
		// so deriving the extent there would incorrectly produce output size.
		const auto screenSize = globals::state->screenSize;
		const auto depthDesc = dx12SwapChain.depthBufferShared12->resource->GetDesc();
		const auto motionVectorDesc = dx12SwapChain.motionVectorBufferShared12->resource->GetDesc();
		const auto maxInputWidth = static_cast<uint32_t>(std::min(depthDesc.Width, motionVectorDesc.Width));
		const auto maxInputHeight = std::min(depthDesc.Height, motionVectorDesc.Height);
		const auto inputWidth = std::clamp(
			static_cast<uint32_t>(std::lround(screenSize.x * resolutionScale.x)),
			1u,
			maxInputWidth);
		const auto inputHeight = std::clamp(
			static_cast<uint32_t>(std::lround(screenSize.y * resolutionScale.y)),
			1u,
			maxInputHeight);
		dx12SwapChain.SetDLSSGInputExtent(inputWidth, inputHeight, streamline.GetLatchedFrameTokenIndex());
	}

	auto& motionVector = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
	// (46p) Copy Only the Rendered Area: DLSS / DLSS-G / RR read these only inside the render rect (their input extent).
	CopyRenderedArea(context, dx12SwapChain.motionVectorBufferShared12->resource11, motionVector.texture);
	if (dx12SwapChain.motionVectorFrameGenerationShared12) {
		// Preserve the engine's original MV field for DLSS-G before the DLSS SR
		// encode pass overwrites its own interop buffer with depth-aware dilation.
		CopyRenderedArea(context, dx12SwapChain.motionVectorFrameGenerationShared12->resource11, motionVector.texture);
	}
	// (46p) Ray Reconstruction's inputs: only while they exist (with Save GPU Memory, only with RR on).
	if (dx12SwapChain.albedoShared12 && dx12SwapChain.reflectanceShared12) {
		auto& albedo = renderer->GetRuntimeData().renderTargets[ALBEDO];
		CopyRenderedArea(context, dx12SwapChain.albedoShared12->resource11, albedo.texture);
		auto& reflectance = renderer->GetRuntimeData().renderTargets[REFLECTANCE];
		CopyRenderedArea(context, dx12SwapChain.reflectanceShared12->resource11, reflectance.texture);
	}

	if (settings.enableDLSSRR) {
		auto& ssrt = globals::features::screenSpaceRayTracing;
		if (ssrt.loaded && ssrt.settings.EnableSpecular && ssrt.texHitDistance && dx12SwapChain.specHitDistanceShared12) {
			{
				// (46q) The SSRT texture may be render-sized (SSRT/SSGI Buffers at Render Resolution): its whole extent, top-left.
				D3D11_TEXTURE2D_DESC sharedDesc{};
				dx12SwapChain.specHitDistanceShared12->resource11->GetDesc(&sharedDesc);
				if (ssrt.texHitDistance->desc.Width == sharedDesc.Width && ssrt.texHitDistance->desc.Height == sharedDesc.Height) {
					context->CopyResource(dx12SwapChain.specHitDistanceShared12->resource11, ssrt.texHitDistance->resource.get());
				} else {
					const D3D11_BOX box{ 0, 0, 0, std::min(ssrt.texHitDistance->desc.Width, sharedDesc.Width), std::min(ssrt.texHitDistance->desc.Height, sharedDesc.Height), 1 };
					context->CopySubresourceRegion(dx12SwapChain.specHitDistanceShared12->resource11, 0, 0, 0, 0, ssrt.texHitDistance->resource.get(), 0, &box);
				}
			}
		} else if (dx12SwapChain.specHitDistanceShared12) {
			// (50e) SSRT specular off: Ray Reconstruction still gets this texture tagged as the specular hit distance, and it held
			// whatever SSRT wrote last (or nothing at all). Fill it with SSRT's own "no hit" value (65536 units, ssrt_raymarch) every
			// frame (one clear of an R32 texture: no measurable cost; robust against the texture being recreated).
			auto* target = dx12SwapChain.specHitDistanceShared12.get();
			constexpr float kNoHit[4] = { 65536.0f, 65536.0f, 65536.0f, 65536.0f };
			if (target->rtv)
				context->ClearRenderTargetView(target->rtv, kNoHit);
			else if (target->uav)
				context->ClearUnorderedAccessViewFloat(target->uav, kNoHit);
		}

		auto& sss = globals::features::subsurfaceScattering;
		if (sss.loaded) {
			if (sss.sssGuide && dx12SwapChain.sssGuide) {
				// (46q) Render-sized with Size Buffers to Render Resolution: its extent, top-left.
				D3D11_TEXTURE2D_DESC sharedDesc{};
				dx12SwapChain.sssGuide->resource11->GetDesc(&sharedDesc);
				if (sss.sssGuide->desc.Width == sharedDesc.Width && sss.sssGuide->desc.Height == sharedDesc.Height) {
					context->CopyResource(dx12SwapChain.sssGuide->resource11, sss.sssGuide->resource.get());
				} else {
					const D3D11_BOX box{ 0, 0, 0, std::min(sss.sssGuide->desc.Width, sharedDesc.Width), std::min(sss.sssGuide->desc.Height, sharedDesc.Height), 1 };
					context->CopySubresourceRegion(dx12SwapChain.sssGuide->resource11, 0, 0, 0, 0, sss.sssGuide->resource.get(), 0, &box);
				}
			}
		}
	}

	auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

	{
		// Set up viewport for fullscreen rendering
		auto screenSize = globals::state->screenSize;

		D3D11_VIEWPORT viewport = {};
		viewport.TopLeftX = 0.0f;
		viewport.TopLeftY = 0.0f;
		// (46p) The render rect (+1 texel): DLSS / DLSS-G read the shared depth only inside it (Copy Only the Rendered Area, always since 47m).
		viewport.Width = std::min(screenSize.x, std::ceil(screenSize.x * resolutionScale.x) + 1.0f);
		viewport.Height = std::min(screenSize.y, std::ceil(screenSize.y * resolutionScale.y) + 1.0f);
		viewport.MinDepth = 0.0f;
		viewport.MaxDepth = 1.0f;
		context->RSSetViewports(1, &viewport);

		// Set up Input Assembler for fullscreen triangle
		context->IASetInputLayout(nullptr);
		context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
		context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		// Set up vertex shader
		context->VSSetShader(GetUpscaleVS(), nullptr, 0);

		// Set up rasterizer and blend states
		context->RSSetState(upscaleRasterizerState.get());
		context->OMSetBlendState(upscaleBlendState.get(), nullptr, 0xffffffff);

		// Set up pixel shader resources
		ID3D11ShaderResourceView* views[1] = { depth.depthSRV };
		context->PSSetShaderResources(0, ARRAYSIZE(views), views);

		// Set render target view for pixel shader output
		ID3D11RenderTargetView* rtvs[1] = { dx12SwapChain.depthBufferShared12->rtv };
		context->OMSetRenderTargets(ARRAYSIZE(rtvs), rtvs, nullptr);

		context->PSSetShader(copyDepthToSharedBufferPS.get(), nullptr, 0);

		context->Draw(3, 0);
	}

	// Clean up
	ID3D11ShaderResourceView* views[1] = { nullptr };
	context->PSSetShaderResources(0, ARRAYSIZE(views), views);

	context->OMSetRenderTargets(0, nullptr, nullptr);
	context->PSSetShader(nullptr, nullptr, 0);
	context->VSSetShader(nullptr, nullptr, 0);

	if (IsDLSSGBackend())
		dx12SwapChain.MarkDLSSGSceneResourcesReady(streamline.GetLatchedFrameTokenIndex());

	globals::state->EndPerfEvent();
}

void UpdateCameraData()
{
	using func_t = decltype(&UpdateCameraData);
	static REL::Relocation<func_t> func{ RELOCATION_ID(75472, 77258) };
	func();
}

void Upscaling::PostDisplay()
{
	auto viewport = globals::game::graphicsState;

	viewport->projectionPosScaleX = projectionPosScaleX;
	viewport->projectionPosScaleY = projectionPosScaleY;

	auto& runtimeData = viewport->GetRuntimeData();

	runtimeData.dynamicResolutionPreviousWidthRatio = 1;
	runtimeData.dynamicResolutionPreviousHeightRatio = 1;
	runtimeData.dynamicResolutionWidthRatio = 1;
	runtimeData.dynamicResolutionHeightRatio = 1;
	runtimeData.dynamicResolutionLock = 1;

	globals::game::renderer->UpdateViewPort(0, 0, 1);
	UpdateCameraData();

	if (d3d12SwapChainActive)
		SetUIBuffer();

	globals::state->UpdateSharedData(false, false);
}

bool Upscaling::ApplyReflexSettings(bool a_force)
{
	if (!streamline.featureReflex)
		return false;

	uint mode = std::min(settings.reflexMode, static_cast<uint>(sl::ReflexMode::eLowLatencyWithBoost));

	// NVIDIA requires Reflex to be at least on whenever DLSS-G is generating, and effectively
	// no shipping game exposes the combination of frame generation on with Reflex off. The
	// reason is structural rather than a recommendation: DLSS-G paces its own presentation, and
	// without Reflex holding the render queue the game runs ahead of a display cadence it no
	// longer controls, which is the case where generation adds the most latency. Held here
	// rather than by rewriting the setting, so the user's own choice survives switching
	// generation back off.
	if (IsFrameGenerationRequestedNow() && mode == static_cast<uint>(sl::ReflexMode::eOff))
		mode = static_cast<uint>(sl::ReflexMode::eLowLatency);

	const uint frameLimit = GetEffectiveReflexFrameLimit();
	if (!a_force && mode == reflexModeApplied && frameLimit == reflexFrameLimitApplied)
		return true;

	// Reflex takes a frame *period*, not a rate. Zero stays zero, which is how it is told the
	// limiter is off; anything else rounds down to whole microseconds, so the cap is at or
	// fractionally below the requested rate rather than above it.
	const uint32_t frameLimitUs = frameLimit > 0 ? static_cast<uint32_t>(1000000u / frameLimit) : 0u;

	if (!streamline.SetReflexOptions(static_cast<sl::ReflexMode>(mode), frameLimitUs))
		return false;

	// Only logged when the mode moves. Dragging the frame-limit slider applies on every step,
	// and logging each one buried the rest of the session in a hundred near-identical lines.
	// The cap is carried on the mode line and shown live in the panel, which is where it is
	// actually read; the per-step value goes to debug.
	const bool modeChanged = mode != reflexModeApplied;

	// Only cached on success, so a rejected call is retried on the next frame instead of being
	// silently remembered as applied.
	reflexModeApplied = mode;
	reflexFrameLimitApplied = frameLimit;

	const auto limitText = frameLimit > 0 ? std::format("{} fps ({} us)", frameLimit, frameLimitUs) : std::string("off");
	if (modeChanged)
		logger::info("[Streamline] Reflex mode {}, frame limit {}",
			magic_enum::enum_name(static_cast<sl::ReflexMode>(mode)), limitText);
	else
		logger::debug("[Streamline] Reflex frame limit {}", limitText);
	return true;
}

bool Upscaling::IsLatencyPacerEnabled() const
{
	return !REL::Module::IsVR();
}

bool Upscaling::WantsReflexMarkersAtRenderStart() const
{
	return true;
}

uint Upscaling::GetEffectiveReflexFrameLimit() const
{
	if (settings.reflexFrameLimit > 0 || refreshRate < 30.0)
		return settings.reflexFrameLimit;
	// (45m) NVIDIA's own VRR cap rule (refresh - refresh^2/3600): 224 at 240 Hz, 138 at 144 Hz. It is
	// a presented-frame cap like the slider, so with frame generation running it almost never binds;
	// in menus (generation off) it keeps the frame rate inside the VRR window.
	double cap = refreshRate - refreshRate * refreshRate / 3600.0;
	// (45n) Without frame generation running (menus, generation off) the game itself reaches the cap, and at
	// 224 of 240 Hz the graphics card is barely the limit: a frame of queue builds up (1-2 ms of lag). 90 % of
	// the refresh rate (216 at 240 Hz, 129 at 144 Hz) keeps it clearly CPU-capped. Generating: unchanged.
	if (!IsFrameGenerationActive())
		cap = std::min(cap, std::floor(refreshRate * 0.9));
	return static_cast<uint>(std::max(cap, 30.0));
}

std::string Upscaling::DescribeLatencyForTrace()
{
	sl::ReflexState state{};
	const bool stateOk = streamline.GetReflexState(state);
	const uint modeApplied = reflexModeApplied;
	static constexpr const char* kModes[] = { "Off", "On", "On+Boost" };
	auto modeName = [](uint m) { return m < 3 ? kModes[m] : "not applied"; };
	return std::format(
		"Reflex available {}, functions ready {}, PCL ready {}; mode set {} / applied {}; frame limit set {} / effective {} / applied {} fps (presented); "
		"pacer {} (margin {:.1f} ms, smooth GPU phase {}; 47m: learned sleep capped at 1.5 x recent waits and bounded by the predicted completion), "
		"markers at render start {} (probes {}); "
		"lowLatencyAvailable {}, latencyReportAvailable {}; "
		"frame generation requested {} at {}x; spin limiter {} (fallback without Reflex, syncInterval 0 path); refresh {:.0f} Hz",
		streamline.featureReflex ? "yes" : "no", streamline.reflexFunctionsReady ? "yes" : "no", streamline.pclFunctionsReady ? "yes" : "no",
		modeName(std::min(settings.reflexMode, 2u)), modeName(modeApplied), settings.reflexFrameLimit, GetEffectiveReflexFrameLimit(),
		reflexFrameLimitApplied == UINT_MAX ? -1 : static_cast<int>(reflexFrameLimitApplied),
		IsLatencyPacerEnabled() ? "on" : "off", settings.reflexPacerMarginMs, "off",
		WantsReflexMarkersAtRenderStart() ? "on" : "off",
		Util::EngineTiming::ProbesInstalled() ? "installed" : Util::EngineTiming::ProbeStatus(),
		stateOk ? (state.lowLatencyAvailable ? "yes" : "no") : "?", stateOk ? (state.latencyReportAvailable ? "yes" : "no") : "?",
		IsFrameGenerationRequestedNow() ? "yes" : "no", GetFrameGenerationAppliedMultiplier(), streamline.reflexFunctionsReady ? "off" : "on",
		refreshRate);
}

void Upscaling::TimerSleepQPC(int64_t targetQPC)
{
	LARGE_INTEGER currentQPC;
	do {
		QueryPerformanceCounter(&currentQPC);
	} while (currentQPC.QuadPart < targetQPC);
}

void Upscaling::FrameLimiter()
{
	if (d3d12SwapChainActive) {
		// The waitable belongs to whoever owns pacing. On the DLSS-G backend, unless the swap
		// chain was created with FRAME_LATENCY_WAITABLE_OBJECT (its flags are the game's own),
		// that is the SL pacer, and the DLSS-G guide (section 12.1) states the application must
		// then not wait on it: the handle is the one the pacer consumes, and the two would
		// compete for its signals -- more of them per rendered frame the higher the multiplier.
		// Reflex's sleep is the frame-start pacing there. FSR keeps the original wait. The
		// proxy test mirrors the one DX12SwapChain::CreateSwapChain uses to pick Streamline.
		const bool streamlineProxySwapChain = IsDLSSGBackend() && streamline.featureDLSS_G && streamline.featureReflex && streamline.featurePCL;
		const bool appOwnsWaitable = (dx12SwapChain.swapChainDesc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) != 0;
		if (!streamlineProxySwapChain || appOwnsWaitable) {
			HANDLE waitableObject = GetFrameLatencyWaitableObject();
			WaitForSingleObject(waitableObject, INFINITE);
		}

		// (45o) One cap only. With Reflex available, Reflex keeps it (and the frame-start pacer paces) before
		// input is sampled. Without Reflex (not an NVIDIA card) this spin after Present keeps the same cap
		// (GetEffectiveReflexFrameLimit: the user's Frame Limit, or the automatic one); never both at once.
		const uint cap = streamline.reflexFunctionsReady ? 0u : GetEffectiveReflexFrameLimit();
		if (cap > 0) {
			// Use integer arithmetic for more precise timing
			const bool generatingNow = IsFrameGenerationRequestedNow() &&
			                           (!globals::game::ui->GameIsPaused() || IsFrameGenerationAllowedWhilePaused());
			// The cap counts presented frames: rendered frames are paced to it divided by the multiplier
			// the backend is running.
			const double presentMultiplier = generatingNow ? static_cast<double>(GetFrameGenerationAppliedMultiplier()) : 1.0;
			int64_t targetFrameTimeNS = int64_t(1000000000.0 / (static_cast<double>(cap) / presentMultiplier));
			int64_t targetFrameTicks = (targetFrameTimeNS * qpf.QuadPart) / 1000000000LL;

			static LARGE_INTEGER lastFrame = {};
			LARGE_INTEGER timeNow;
			QueryPerformanceCounter(&timeNow);

			int64_t delta = timeNow.QuadPart - lastFrame.QuadPart;
			if (delta < targetFrameTicks) {
				TimerSleepQPC(lastFrame.QuadPart + targetFrameTicks);
			}
			QueryPerformanceCounter(&lastFrame);
		}
	}
}

/*
* Copyright (c) 2022-2023 NVIDIA CORPORATION. All rights reserved
*
* Permission is hereby granted, free of charge, to any person obtaining a copy
* of this software and associated documentation files (the "Software"), to deal
* in the Software without restriction, including without limitation the rights
* to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
* copies of the Software, and to permit persons to whom the Software is
* furnished to do so, subject to the following conditions:
*
* The above copyright notice and this permission notice shall be included in all
* copies or substantial portions of the Software.
*
* THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
* IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
* FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
* AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
* LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
* OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
* SOFTWARE.
*/

double Upscaling::GetRefreshRate(HWND a_window)
{
	HMONITOR monitor = MonitorFromWindow(a_window, MONITOR_DEFAULTTONEAREST);
	MONITORINFOEXW info;
	info.cbSize = sizeof(info);
	if (GetMonitorInfoW(monitor, &info) != 0) {
		// using the CCD get the associated path and display configuration
		UINT32 requiredPaths, requiredModes;
		if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &requiredPaths, &requiredModes) == ERROR_SUCCESS) {
			std::vector<DISPLAYCONFIG_PATH_INFO> paths(requiredPaths);
			std::vector<DISPLAYCONFIG_MODE_INFO> modes2(requiredModes);
			if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &requiredPaths, paths.data(), &requiredModes, modes2.data(), nullptr) == ERROR_SUCCESS) {
				// iterate through all the paths until find the exact source to match
				for (auto& p : paths) {
					DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName;
					sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
					sourceName.header.size = sizeof(sourceName);
					sourceName.header.adapterId = p.sourceInfo.adapterId;
					sourceName.header.id = p.sourceInfo.id;
					if (DisplayConfigGetDeviceInfo(&sourceName.header) == ERROR_SUCCESS) {
						// find the matched device which is associated with current device
						// there may be the possibility that display may be duplicated and windows may be one of them in such scenario
						// there may be two callback because source is same target will be different
						// as window is on both the display so either selecting either one is ok
						// get the refresh rate
						UINT numerator = p.targetInfo.refreshRate.Numerator;
						UINT denominator = p.targetInfo.refreshRate.Denominator;
						return (double)numerator / (double)denominator;
					}
				}
			}
		}
	}
	logger::error("Failed to retrieve refresh rate from swap chain");
	return 60;
}

bool Upscaling::IsFrameGenerationActive() const
{
	const bool backendActive = IsDLSSGBackend() ? streamline.IsDLSSGActive() : fidelityFX.isFrameGenActive;
	return d3d12SwapChainActive && IsFrameGenerationRequestedNow() && backendActive && !globals::game::isVR;
}

bool Upscaling::IsUpscalingActive()
{
	auto method = GetUpscaleMethod();

	// Only consider vendor upscalers (FSR/DLSS) as "active" when the
	// selected method actually produces a downscale. If the renderer is
	// currently running at 1:1 (no downscale) then depth-buffer culling and
	// other VR-sensitive behavior can remain enabled.
	if (!(method == UpscaleMethod::kFSR || method == UpscaleMethod::kDLSS)) {
		return false;
	}

	// resolutionScale.x represents renderWidth / displayWidth.
	return resolutionScale.x < .99f;
}

/**
 * @brief Retrieves the current frame time for frame generation.
 *
 * Returns the frame time from the D3D12 swap chain if frame generation is active; otherwise, returns 0.
 *
 * @return float The current frame time in seconds, or 0 if frame generation is inactive.
 */
float Upscaling::GetFrameGenerationFrameTime() const
{
	if (!IsFrameGenerationActive())
		return 0.0f;

	// Get the current frame time from D3D12 swapchain
	if (dx12SwapChain.swapChain) {
		// Get frame time from the D3D12 SwapChain
		return GetFrameTime();
	}

	return 0.0f;
}

/**
 * @brief Measured DLSS-G presentation cadence for the Performance Overlay.
 *
 * @return presented frames per rendered frame (>1 while multi-frame generation runs),
 *         or 0 when frame generation is inactive or the backend reports no cadence
 *         (FSR 3 frame generation never does).
 */
float Upscaling::GetFrameGenerationPresentMultiplier() const
{
	if (!IsFrameGenerationActive() || !IsDLSSGBackend())
		return 0.0f;
	return dx12SwapChain.GetMeasuredPresentMultiplier();
}

uint Upscaling::GetFrameGenerationAppliedMultiplier() const
{
	if (IsDLSSGBackend())
		return std::max(streamline.GetDLSSGAppliedFramesToGenerate(), 1u) + 1u;
	return 2u;  // FSR 3.1 frame generation is single-frame only.
}

uint32_t Upscaling::GetRequestedDLSSGFramesToGenerate() const
{
	return std::clamp(settings.frameGenerationMultiplier, kMinFrameGenerationMultiplier, kMaxFrameGenerationMultiplier) - 1u;
}

// Unified interface methods
void Upscaling::LoadUpscalingSDKs()
{
	// Initialize upscaling SDK components during plugin startup
	// This ensures all SDKs are available before any D3D device creation
	LatchFrameGenerationBackend();
	// (53k) RenderDoc mode: neither Streamline nor the FidelityFX frame-generation runtime (both hook / own the swap chain).
	if (RenderDoc::IsLoaded()) {
		logger::info("[Upscaling] RenderDoc is loaded: Streamline and the FidelityFX frame-generation runtime are not loaded this session");
		return;
	}
	streamline.SelectDLSSGBackendAtBoot(IsDLSSGBackend());
	streamline.LoadInterposer();
	if (!IsDLSSGBackend())
		fidelityFX.LoadFFX();  // Only the cold-selected FSR3 frame-generation path owns these DLLs.
	else
		logger::info("[Upscaling] Skipping FidelityFX frame-generation runtime because DLSS-G is selected for this session");
}

void Upscaling::LatchFrameGenerationBackend()
{
	if (frameGenerationBackendLatched)
		return;

	frameGenerationBackendAtStartup = GetConfiguredFrameGenerationBackend();
	frameGenerationEnabledAtStartup = settings.frameGenerationMode != 0 && !RenderDoc::IsLoaded();  // (53k) RenderDoc mode: no frame generation
	frameGenerationBackendLatched = true;

	logger::info("[Upscaling] Frame generation backend latched at startup: {} (enabled={})",
		magic_enum::enum_name(frameGenerationBackendAtStartup),
		frameGenerationEnabledAtStartup);
}

Upscaling::FrameGenerationBackend Upscaling::GetConfiguredFrameGenerationBackend() const
{
	const auto backend = static_cast<FrameGenerationBackend>(settings.frameGenerationBackend);
	if (backend >= FrameGenerationBackend::kCount)
		return FrameGenerationBackend::kFSR3FG;
	return backend;
}

Upscaling::FrameGenerationBackend Upscaling::GetFrameGenerationBackend() const
{
	return frameGenerationBackendLatched ? frameGenerationBackendAtStartup : GetConfiguredFrameGenerationBackend();
}

bool Upscaling::IsFrameGenerationEnabled() const
{
	if (!frameGenerationBackendLatched)
		return settings.frameGenerationMode != 0;

	// A DLSS-G session always stands frame generation up, whether or not the setting is on.
	//
	// It costs nothing to do so: the proxy swap chain is created for any windowed DLSS-G
	// session already, and CreateProxyInterop allocates the frame-generation motion-vector
	// buffer on IsDLSSGBackend() alone -- so the resources this query appeared to gate were
	// never actually keyed to the setting. What it did gate was the ability to turn generation
	// back on, which produced the case this removes: switching generation off to use Neural
	// Rendering, then needing two more launches to get it back -- one to set the toggle, one to
	// boot with it set.
	//
	// The FSR path keeps the startup latch. Its swap chain is FidelityFX's own and it has no
	// equivalent of SetDLSSGMode to suspend and resume generation within a session.
	if (IsDLSSGBackend() && HasFrameGenModule())
		return true;

	return frameGenerationEnabledAtStartup;
}

// (batch 29) What the frame actually wants, as opposed to what the session was configured for.
//
// The two have to stay separate. IsFrameGenerationEnabled decides whether frame-generation
// resources exist at all, and CreateUpscalingTextureResources rebuilds its whole working set
// whenever that answer changes -- so letting the live setting reach it would tear down and
// recreate textures in the middle of a frame every time the checkbox moved. This one carries the
// live setting and is read only by paths that decide something for the current frame.
//
// Asymmetric on purpose, and the asymmetry is physical rather than cautious. Turning frame
// generation off needs nothing new: DLSS-G already goes to eOff every time a menu opens, with
// eRetainResourcesWhenOff so it can come back cheaply. Turning it on needs the D3D11-to-D3D12
// proxy swapchain, and that is created once, at device creation, from the latched state -- with
// no proxy there is nothing to present generated frames through. So the boot state still gates
// the on direction, and the live setting only ever subtracts.
bool Upscaling::IsFrameGenerationRequestedNow() const
{
	return IsFrameGenerationEnabled() && settings.frameGenerationMode != 0;
}

bool Upscaling::IsDLSSGBackend() const
{
	return GetFrameGenerationBackend() == FrameGenerationBackend::kDLSSG;
}

bool Upscaling::IsDLSSGAvailable() const
{
	return streamline.IsDLSSGReady();
}

bool Upscaling::IsFrameGenerationAllowedWhilePaused() const
{
	if (!settings.frameGenerationAllowInMenus)
		return false;

	// The main menu and loading screens are never eligible: there is no world scene behind
	// them, so generation would be interpolating between two images of a menu. Everything
	// else that pauses -- inventory, the journal, the system menu -- is a real rendered frame
	// with the world still behind it, which is what the setting opens up.
	auto* ui = globals::game::ui;
	return ui != nullptr &&
	       !ui->IsMenuOpen(RE::MainMenu::MENU_NAME) &&
	       !ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
}

bool Upscaling::IsDLSSGMapRenderingContext()
{
	auto* ui = globals::game::ui;
	return ui != nullptr &&
		d3d12SwapChainActive &&
		IsDLSSGBackend() &&
		IsFrameGenerationEnabled() &&
		GetUpscaleMethod() == UpscaleMethod::kDLSS &&
		!settings.enableDLSSRR &&
		ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
}

void Upscaling::PresentFrameGeneration(bool a_useFrameGeneration)
{
	if (!IsDLSSGBackend()) {
		fidelityFX.Present(a_useFrameGeneration);
		return;
	}

	if (!IsDLSSGAvailable()) {
		static bool unavailableLogged = false;
		if (a_useFrameGeneration && !unavailableLogged) {
			logger::warn("[Upscaling] DLSS-G is selected but its Streamline interface is unavailable");
			unavailableLogged = true;
		}
		return;
	}

	// (47m) DLSS-G's resources are always retained when it is off (the 46p "free when off" experiment is gone).
	streamline.SetDLSSGMode(a_useFrameGeneration, true, GetRequestedDLSSGFramesToGenerate());
}

void Upscaling::CheckFrameConstants()
{
	streamline.CheckFrameConstants();
}

void Upscaling::SetUIBuffer()
{
	dx12SwapChain.SetUIBuffer();
}

HANDLE Upscaling::GetFrameLatencyWaitableObject() const
{
	return dx12SwapChain.GetFrameLatencyWaitableObject();
}

float Upscaling::GetFrameTime() const
{
	return dx12SwapChain.GetFrameTime();
}

// Backend interface methods
bool Upscaling::IsBackendInitialized() const
{
	return streamline.initialized;
}

void Upscaling::CheckBackendFeatures(IDXGIAdapter* adapter)
{
	streamline.CheckFeatures(adapter);
}

void Upscaling::UpgradeBackendInterface(void** ppInterface)
{
	if (const auto result = streamline.UpgradeInterface(ppInterface); result != sl::Result::eOk)
		logger::warn("[Streamline] Failed to upgrade a D3D12 interface ({})", magic_enum::enum_name(result));
}

void Upscaling::SetBackendD3DDevice(void* device)
{
	if (const auto result = streamline.SetD3DDevice(device); result != sl::Result::eOk)
		logger::warn("[Streamline] Failed to register the D3D12 device ({})", magic_enum::enum_name(result));
}

void Upscaling::PostBackendDevice()
{
	streamline.PostDevice();
}

// Module availability methods
bool Upscaling::HasFrameGenModule() const
{
	if (IsDLSSGBackend())
		// This query is used before PostDevice() to decide whether the proxy
		// swap chain must be created. Function pointers are not ready yet, so
		// use the feature support result latched by CheckFeatures().
		return streamline.featureDLSS_G && streamline.featureReflex && streamline.featurePCL;
	return fidelityFX.featureFSR3FG;
}

// Proxy interface methods
void Upscaling::SetProxyD3D11Device(ID3D11Device* device)
{
	dx12SwapChain.SetD3D11Device(device);
}

void Upscaling::SetProxyD3D11DeviceContext(ID3D11DeviceContext* context)
{
	dx12SwapChain.SetD3D11DeviceContext(context);
}

void Upscaling::CreateProxySwapChain(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC swapChainDesc)
{
	dx12SwapChain.CreateSwapChain(adapter, swapChainDesc);
}

void Upscaling::CreateProxyInterop()
{
	dx12SwapChain.CreateInterop();
}

IDXGISwapChain* Upscaling::GetProxySwapChain()
{
	return dx12SwapChain.GetSwapChainProxy();
}

void Upscaling::Upscale()
{
	auto upscaleMethod = GetUpscaleMethod();

	auto state = globals::state;
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;

	context->OMSetRenderTargets(0, nullptr, nullptr);  // Unbind all bound render targets

	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	auto& motionVector = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];

	// (53o) RT reflections' RT Shading vs Screen in Water Only (written at the water SSR draw, after the deferred overlay): over the finished scene.
	if (globals::features::rayTracing.loaded)
		globals::features::rayTracing.DrawLateReflectionOverlay();

	auto dispatchCount = Util::GetScreenDispatchCount(true);

	{
		state->BeginPerfEvent("Encode Upscaling Textures");

		auto& temporalAAMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kTEMPORAL_AA_MASK];
		auto& normals = renderer->GetRuntimeData().renderTargets[globals::deferred->forwardRenderTargets[2]];
		auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];
		auto& normalroughness = renderer->GetRuntimeData().renderTargets[NORMALROUGHNESS];

		{
			// Set up upscaling data constant buffer
			auto renderSize = Util::ConvertToDynamic(globals::state->screenSize);
			UpscalingDataCB upscalingData;
			upscalingData.trueSamplingDim = renderSize;
			upscalingData.dlssInternalDilation = settings.motionVectorsDLSSInternalDilation ? 1u : 0u;  // (54a) read by the DLSS variant only

			upscalingDataCB->Update(upscalingData);
			auto upscalingBuffer = upscalingDataCB->CB();
			context->CSSetConstantBuffers(0, 1, &upscalingBuffer);

			ID3D11ShaderResourceView* views[5] = { temporalAAMask.SRV, normals.SRV, motionVector.SRV, depth.depthSRV, normalroughness.SRV };
			context->CSSetShaderResources(0, ARRAYSIZE(views), views);

			bool isDLSS = (upscaleMethod == UpscaleMethod::kDLSS);

			ID3D11UnorderedAccessView* reactiveMaskUAV = isDLSS ? dx12SwapChain.reactiveMaskShared12->uav : reactiveMaskTexture->uav.get();
			ID3D11UnorderedAccessView* transparencyUAV = isDLSS ? dx12SwapChain.transparencyCompositionMaskShared12->uav : transparencyCompositionMaskTexture->uav.get();
			ID3D11UnorderedAccessView* motionVectorUAV = isDLSS ? dx12SwapChain.motionVectorBufferShared12->uav : nullptr;
			ID3D11UnorderedAccessView* packedNormalUAV = isDLSS && dx12SwapChain.packedNormalShared12 ? dx12SwapChain.packedNormalShared12->uav : nullptr;  // (46p) RR only

			ID3D11UnorderedAccessView* uavs[4] = { reactiveMaskUAV, transparencyUAV, motionVectorUAV, packedNormalUAV };
			context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

			context->CSSetShader(GetEncodeTexturesCS(), nullptr, 0);

			context->Dispatch(dispatchCount.x, dispatchCount.y, 1);
		}

		ID3D11ShaderResourceView* views[5] = { nullptr, nullptr, nullptr, nullptr, nullptr };
		context->CSSetShaderResources(0, ARRAYSIZE(views), views);

		ID3D11UnorderedAccessView* uavs[4] = { nullptr, nullptr, nullptr, nullptr };
		context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

		ID3D11Buffer* nullBuffer = nullptr;
		context->CSSetConstantBuffers(7, 1, &nullBuffer);

		ID3D11ComputeShader* shader = nullptr;
		context->CSSetShader(shader, nullptr, 0);

		state->EndPerfEvent();
	}

	{
		state->BeginPerfEvent("Upscaling");

		if ((upscaleMethod == UpscaleMethod::kDLSS) && d3d12SwapChainActive) {
			HRESULT hr = dx12SwapChain.d3d12Device->GetDeviceRemovedReason();
			if (hr != S_OK) {
				logger::error("D3D12 device removed: 0x{:08X}", static_cast<uint32_t>(hr));
				Util::Dred::ReportDeviceRemoved(dx12SwapChain.d3d12Device.get(), "Upscaling (DLSS)");  // (53af) E.
				settings.upscaleMethod = (uint)UpscaleMethod::kTAA;
				d3d12SwapChainActive = false;
				return;
			}
			auto renderSize = Util::ConvertToDynamic(globals::state->screenSize);

			Util::FrameTrace::Lap lap;  // (46o) ups_* sub-timers (the 500 ms post-load stalls)
			// Copy input color texture to shared D3D12 resource
			CopyRenderedArea(context, dx12SwapChain.inputColorBufferShared12->resource11, main.texture);  // (46p) DLSS reads its input extent only
			lap.Mark(Util::FrameTrace::Split::UpsCopyIn);

			// Wait for D3D11 to finish
			DX::ThrowIfFailed(context->QueryInterface(IID_PPV_ARGS(dx12SwapChain.d3d11Context.put())));
			auto fence = dx12SwapChain.fenceValue;
			logger::trace("Signaling shared fence {} before upscaling", fence);
			DX::ThrowIfFailed(dx12SwapChain.d3d11Context->Signal(dx12SwapChain.d3d11Fence.get(), fence));
			lap.Mark(Util::FrameTrace::Split::UpsSignal11);
			logger::trace("Waiting for shared fence {} before upscaling", fence);
			DX::ThrowIfFailed(dx12SwapChain.commandQueue->Wait(dx12SwapChain.d3d12Fence.get(), fence));
			dx12SwapChain.fenceValue++;
			lap.Mark(Util::FrameTrace::Split::UpsWait12);

			auto frameIndex = dx12SwapChain.frameIndex;

			// Reset command allocator and list
			DX::ThrowIfFailed(dx12SwapChain.dlssCommandAllocator[frameIndex]->Reset());
			DX::ThrowIfFailed(dx12SwapChain.dlssCommandList[frameIndex]->Reset(dx12SwapChain.dlssCommandAllocator[frameIndex].get(), nullptr));
			lap.Mark(Util::FrameTrace::Split::UpsReset);

			std::optional<Util::EngineTiming::PassScope> streamlinePass;  // (46n) the Streamline evaluate, apart from the copies around it
			streamlinePass.emplace("Upscaling.Streamline");
			if (!settings.enableDLSSRR) {
				streamline.Upscale(
					dx12SwapChain.inputColorBufferShared12->resource.get(),
					dx12SwapChain.motionVectorBufferShared12->resource.get(),
					dx12SwapChain.depthBufferShared12->resource.get(),
					dx12SwapChain.reactiveMaskShared12->resource.get(),
					dx12SwapChain.transparencyCompositionMaskShared12->resource.get(),
					dx12SwapChain.outputColorBufferShared12->resource.get(),
					dx12SwapChain.dlssCommandList[frameIndex].get()
				);
			} else if (dx12SwapChain.RRResourcesPresent()) {  // (46p) created with RR (Save GPU Memory)
				logger::debug("Call DLSS RR");
				const auto rrResult = streamline.RayReconstruction(
					dx12SwapChain.inputColorBufferShared12->resource.get(),
					dx12SwapChain.motionVectorBufferShared12->resource.get(),
					dx12SwapChain.depthBufferShared12->resource.get(),
					dx12SwapChain.albedoShared12->resource.get(),
					dx12SwapChain.reflectanceShared12->resource.get(),
					dx12SwapChain.packedNormalShared12->resource.get(),
					dx12SwapChain.specHitDistanceShared12->resource.get(),
					dx12SwapChain.colorBeforeTransparencySnapshot->resource.get(),
					dx12SwapChain.sssGuide->resource.get(),
					dx12SwapChain.outputColorBufferShared12->resource.get(),
					dx12SwapChain.dlssCommandList[frameIndex].get()
				);
				// (53ad) A failed evaluate: RRRunning() is false at once (the participants run their own denoisers); back on RR only after
				// RRRoute::kRecoverEvaluates consecutive good evaluates (no frame-to-frame flipping on intermittent failures).
				if (rrResult.has_value() && RRRoute::Debounce(rrEvaluateOk, rrEvaluateOkStreak, *rrResult))
					logger::info("[Upscaling] Ray Reconstruction evaluate {}: RR participants {}",
						rrEvaluateOk ? "healthy again (30 good frames)" : "failed", rrEvaluateOk ? "back on RR" : "use their own denoisers");
			}

			lap.Skip();  // the Streamline call itself is split inside it (sl_setopts / sl_evaluate)
			// Close and execute command list
			DX::ThrowIfFailed(dx12SwapChain.dlssCommandList[frameIndex]->Close());

			ID3D12CommandList* commandLists[] = { dx12SwapChain.dlssCommandList[frameIndex].get() };
			dx12SwapChain.commandQueue->ExecuteCommandLists(1, commandLists);
			lap.Mark(Util::FrameTrace::Split::UpsEcl);
			streamlinePass.reset();

			// Wait for D3D12 to finish
			fence = dx12SwapChain.fenceValue;
			logger::trace("Signaling shared fence {} after upscaling", fence);
			DX::ThrowIfFailed(dx12SwapChain.commandQueue->Signal(dx12SwapChain.d3d12Fence.get(), fence));
			lap.Mark(Util::FrameTrace::Split::UpsSignal12);
			logger::trace("Waiting for shared fence {} after upscaling", fence);
			DX::ThrowIfFailed(dx12SwapChain.d3d11Context->Wait(dx12SwapChain.d3d11Fence.get(), fence));
			dx12SwapChain.fenceValue++;
			lap.Mark(Util::FrameTrace::Split::UpsWait11);

			// Back to the main buffer: (45a) through RCAS when Sharpening is above 0 (the linear scene,
			// before post-processing and Neural Rendering after upscaling, so SDR and HDR share it), a
			// plain copy at 0 or if RCAS could not run.
			bool sharpened = false;
			if (settings.sharpnessRCAS > 0.0f && main.UAV) {
				// FSR's slider-to-RCAS mapping (upstream 83635b4f8): con = exp2(2 * slider - 2).
				const float rcasSharpness = exp2(2.0f * std::min(settings.sharpnessRCAS, 1.0f) - 2.0f);
				D3D11_TEXTURE2D_DESC mainDesc{};
				main.texture->GetDesc(&mainDesc);
				D3D11_UNORDERED_ACCESS_VIEW_DESC mainUavDesc{};
				main.UAV->GetDesc(&mainUavDesc);
				// The shader writes a RWTexture2D; any other view shape (VR arrays) takes the copy.
				if (mainUavDesc.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D)
					sharpened = rcas.ApplySharpen(dx12SwapChain.outputColorBufferShared12->srv, main.UAV, mainDesc.Width, mainDesc.Height, rcasSharpness);
			}
			if (!sharpened)
				context->CopyResource(main.texture, dx12SwapChain.outputColorBufferShared12->resource11);
			lap.Mark(Util::FrameTrace::Split::UpsRcas);
		} else if (upscaleMethod == UpscaleMethod::kFSR) {
			fidelityFX.Upscale(main.texture, reactiveMaskTexture->resource.get(), transparencyCompositionMaskTexture->resource.get(), motionVector.texture, settings.sharpnessFSR);
		}

		state->EndPerfEvent();
	}
}

void Upscaling::PerformUpscaling()
{
	{ Util::EngineTiming::PassScope pass("Upscaling.Upscale"); Upscale(); }  // (46n)
	{ Util::EngineTiming::PassScope pass("Upscaling.Depth"); UpscaleDepth(); }

	auto& runtimeData = globals::game::graphicsState->GetRuntimeData();

	// Disable dynamic resolution past this point
	runtimeData.dynamicResolutionLock = 1;

	// Updates the PerFrame constant buffer so that dynamic resolution settings are disabled
	{ Util::EngineTiming::PassScope pass("Upscaling.CameraData"); UpdateCameraData(); }
}

void Upscaling::UpscaleDepth()
{
	if (resolutionScale.x != 1.0f) {
		globals::state->BeginPerfEvent("Render Target Upscaling");

		auto& renderer = globals::game::renderer;
		auto context = globals::d3d::context;

		// Set up Input Assembler for fullscreen triangle (no vertex/index buffers needed)
		context->IASetInputLayout(nullptr);
		context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
		context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
		context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

		// Set up vertex shader that generates fullscreen triangle using SV_VertexID
		context->VSSetShader(GetUpscaleVS(), nullptr, 0);

		// Set up viewport for fullscreen rendering
		auto screenSize = globals::state->screenSize;

		D3D11_VIEWPORT viewport = {};
		viewport.TopLeftX = 0.0f;
		viewport.TopLeftY = 0.0f;
		viewport.Width = screenSize.x;
		viewport.Height = screenSize.y;
		viewport.MinDepth = 0.0f;
		viewport.MaxDepth = 1.0f;
		context->RSSetViewports(1, &viewport);

		// Set rasterizer state
		context->RSSetState(upscaleRasterizerState.get());

		// Set blend state
		context->OMSetBlendState(upscaleBlendState.get(), nullptr, 0xffffffff);

		// Set up pixel shader resources
		auto deferred = globals::deferred;

		ID3D11SamplerState* samplers[] = { deferred->linearSampler.get() };
		context->PSSetSamplers(0, ARRAYSIZE(samplers), samplers);

		// Set up jitter constant buffer for upscaling
		JitterCB jitterData;
		jitterData.jitter = jitter;

		jitterCB->Update(jitterData);
		auto bufferArray = jitterCB->CB();
		context->PSSetConstantBuffers(0, 1, &bufferArray);

		auto& depth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

		{
			auto& refractionNormals = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kREFRACTION_NORMALS];
			auto& saoCameraZ = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kSAO_CAMERAZ];

			auto& depthCopy = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN_COPY];

			// Sometimes this is not already copied e.g. map menu
			context->CopyResource(depthCopy.texture, depth.texture);

			// Clear stencil to be 0xFF
			if (globals::game::isVR)
				context->ClearDepthStencilView(depthCopy.views[0], D3D11_CLEAR_STENCIL, 1.0f, 0xFF);

			// Set depth stencil state to write 0x00
			context->OMSetDepthStencilState(upscaleDepthStencilState.get(), 0x00);

			// (46p) Copy Only the Rendered Area: DepthRefractionUpscalePS clamps its UVs to the render rect (bilinear: +1 texel).
			CopyRenderedArea(context, refractionNormals.textureCopy, refractionNormals.texture);

			ID3D11ShaderResourceView* srvs[] = { refractionNormals.SRVCopy, depthCopy.depthSRV, depthCopy.stencilSRV };
			context->PSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

			ID3D11RenderTargetView* rtvs[] = { refractionNormals.RTV, saoCameraZ.RTV };
			context->OMSetRenderTargets(ARRAYSIZE(rtvs), rtvs, depth.views[0]);

			context->PSSetShader(GetDepthRefractionUpscalePS(), nullptr, 0);
			context->Draw(3, 0);

			// Depth copy is also used on VR
			if (globals::game::isVR)
				context->CopyResource(depthCopy.texture, depth.texture);
		}

		{
			viewport.Width = screenSize.x * 0.5f;
			viewport.Height = screenSize.y * 0.5f;
			context->RSSetViewports(1, &viewport);

			auto& underwaterMask = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kUNDERWATER_MASK];

			context->CopyResource(underwaterMask.textureCopy, underwaterMask.texture);

			context->OMSetDepthStencilState(nullptr, 0x00);

			ID3D11ShaderResourceView* srvs[] = { underwaterMask.SRVCopy };
			context->PSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

			ID3D11RenderTargetView* rtvs[] = { underwaterMask.RTV };
			context->OMSetRenderTargets(ARRAYSIZE(rtvs), rtvs, nullptr);

			context->PSSetShader(GetUnderwaterMaskUpscalePS(), nullptr, 0);
			context->Draw(3, 0);
		}

		ID3D11ShaderResourceView* nullPSResources[3] = { nullptr, nullptr, nullptr };
		context->PSSetShaderResources(0, ARRAYSIZE(nullPSResources), nullPSResources);

		globals::state->EndPerfEvent();
	}
}

void Upscaling::SnapshotBeforeTransparency()
{
	if (!d3d12SwapChainActive)
		return;

	auto context = globals::d3d::context;

	auto renderer = globals::game::renderer;
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];

	if (dx12SwapChain.colorBeforeTransparencySnapshot)  // (46p) only while RR's textures exist
		CopyRenderedArea(context, dx12SwapChain.colorBeforeTransparencySnapshot->resource11, main.texture);
}

void Upscaling::Main_UpdateJitter::thunk(RE::BSGraphics::State* a_state)
{
	globals::features::upscaling.ConfigureTAA();
	func(a_state);
	globals::features::upscaling.ConfigureUpscaling(a_state);
}

void Upscaling::MenuManagerDrawInterfaceStartHook::thunk(int64_t a1)
{
	{
		Util::GpuPhaseScope gpuPhase(Util::GpuScope::CsUpscaling);  // (batch 36) timeline row
		Util::EngineTiming::PassScope pass("Upscaling.PostDisplay");  // (46n)
		globals::features::upscaling.PostDisplay();
	}
	func(a1);
}

void Upscaling::Main_PostProcessing::thunk(RE::ImageSpaceManager* a_this, uint32_t a3, RE::RENDER_TARGET a_target, void* a_4, bool a_5)
{
	// (batch 36) Everything of ours in here (upscaling, sharpening, the copies and syncs around
	// them) is one row of the overlay's GPU frame timeline; the vanilla post chain in func()
	// is left to the engine's imagespace row.
	auto* gpuTimeline = Util::GpuPhaseTimeline::GetSingleton();
	gpuTimeline->Push(Util::GpuScope::CsUpscaling);

	// (54a) The render size while the frame's dynamic-resolution window is still open (PerformUpscaling closes it).
	const float2 motionVectorRenderSize = Util::ConvertToDynamic(globals::state->screenSize);

	// (54b) Ray Tracing > Diagnostics > Capture Scene Snapshot: the firing frame's final screen targets, before any overlay or upscaling.
	if (globals::features::rayTracing.loaded)
		globals::features::rayTracing.SnapshotAfterGBuffer(motionVectorRenderSize);

	// (53z) Ray Tracing's character diagnostics (Shadow Blockers / RT Geometry, the Ray Probe crosshair): over the finished scene, after the
	// forward pass (hair, see-through surfaces) and before anything is upscaled or post-processed. No-op unless one of them is on.
	if (globals::features::rayTracing.loaded)
		globals::features::rayTracing.DrawLateCharacterOverlay();

	auto& postProcessing = globals::features::postProcessing;
	if (postProcessing.loaded) {
		Util::EngineTiming::PassScope pass("PostProcessing.BeforeUpscaling");  // (46n)
		postProcessing.DrawBeforeUpscaling();
	}

	auto& upscaling = globals::features::upscaling;
	auto upscaleMethod = upscaling.GetUpscaleMethod();

	if (upscaling.d3d12SwapChainActive && (upscaling.IsFrameGenerationEnabled() || upscaleMethod == UpscaleMethod::kDLSS))
		{ Util::EngineTiming::PassScope pass("Upscaling.CopyShared"); upscaling.CopySharedD3D12Resources(); }  // (46n)

	if (upscaling.d3d12SwapChainActive) {
		dx12SwapChain.upscalingFenceValue++;
		logger::trace("[Upscaling Begin] Clearing queue using upscaling fence {}", dx12SwapChain.upscalingFenceValue);
		DX::ThrowIfFailed(dx12SwapChain.commandQueue->Signal(dx12SwapChain.upscalingFence.get(), dx12SwapChain.upscalingFenceValue));
		DX::ThrowIfFailed(dx12SwapChain.commandQueue->Wait(dx12SwapChain.upscalingFence.get(), dx12SwapChain.upscalingFenceValue));
	}

	// (batch 38a) Every frame, whatever the upscaler: decides what Neural Rendering does this frame
	// (and releases or rebuilds it), and with "Run before upscaling" on runs it here, on the HDR
	// scene DLSS is about to read. Inert while Advanced > Batch 38 is off.
	if (!globals::game::isVR)
		{ Util::EngineTiming::PassScope pass("NeuralRendering.Before"); NeuralRendering::BeforeUpscaling(); }  // (46n)

	if (upscaleMethod != UpscaleMethod::kNONE && upscaleMethod != UpscaleMethod::kTAA)
		{ Util::EngineTiming::PassScope pass("Upscaling.Perform"); upscaling.PerformUpscaling(); }  // (46n)

	// (54a) Motion vectors: the frame's first-move counts, the format log, the "Motion Vectors (Game)" debug view (over the
	// upscaled scene, so DLSS / RR do not filter it; post-processing still tone-maps it).
	{ Util::EngineTiming::PassScope pass("Upscaling.MotionVectors"); MotionVectors::OnBeforePostProcessing(motionVectorRenderSize); }

	auto imageSpaceManager = RE::ImageSpaceManager::GetSingleton();
	GET_INSTANCE_MEMBER(BSImagespaceShaderISTemporalAA, imageSpaceManager);

	BSImagespaceShaderISTemporalAA->taaEnabled = upscaleMethod == UpscaleMethod::kTAA;

	// (batch 43) Native HDR: the image-space chain draws into an fp16 frame-buffer target.
	{ Util::EngineTiming::PassScope pass("HDROutput.Begin"); HDROutput::BeginPostProcessing(); }  // (46n)
	gpuTimeline->Pop(Util::GpuScope::CsUpscaling);
	func(a_this, a3, a_target, a_4, a_5);
	HDROutput::EndPostProcessing(static_cast<int>(a_target));
	gpuTimeline->Push(Util::GpuScope::CsUpscaling);

	if (upscaling.d3d12SwapChainActive) {
		dx12SwapChain.upscalingFenceValue++;
		logger::trace("[NIS] Clearing queue using upscaling fence {}", dx12SwapChain.upscalingFenceValue);
		DX::ThrowIfFailed(dx12SwapChain.commandQueue->Signal(dx12SwapChain.upscalingFence.get(), dx12SwapChain.upscalingFenceValue));
		DX::ThrowIfFailed(dx12SwapChain.commandQueue->Wait(dx12SwapChain.upscalingFence.get(), dx12SwapChain.upscalingFenceValue));
	}

	// (batch 26b) Neural Rendering takes the scene from the currently bound render target.
	// (45o) DLSS sharpening (RCAS) runs at the DLSS copy-back, before this.
	if (!globals::game::isVR)
		{ Util::EngineTiming::PassScope pass("NeuralRendering.ApplyLdr"); NeuralRendering::ApplyLdr(); }  // (46n)

	if (upscaling.d3d12SwapChainActive) {
		dx12SwapChain.upscalingFenceValue++;
		logger::trace("[Upscaling End] Clearing queue using upscaling fence {}", dx12SwapChain.upscalingFenceValue);
		DX::ThrowIfFailed(dx12SwapChain.commandQueue->Signal(dx12SwapChain.upscalingFence.get(), dx12SwapChain.upscalingFenceValue));
		DX::ThrowIfFailed(dx12SwapChain.commandQueue->Wait(dx12SwapChain.upscalingFence.get(), dx12SwapChain.upscalingFenceValue));
	}

	// Disable TAA in some menus
	BSImagespaceShaderISTemporalAA->taaEnabled = false;

	gpuTimeline->Pop(Util::GpuScope::CsUpscaling);
}

void Upscaling::SetScissorRect::thunk(RE::BSGraphics::Renderer* This, int a_left, int a_top, int a_right, int a_bottom)
{
	auto viewport = globals::game::graphicsState;
	auto& runtimeData = viewport->GetRuntimeData();

	if (!runtimeData.dynamicResolutionLock) {
		a_left = static_cast<int>(a_left * runtimeData.dynamicResolutionWidthRatio);
		a_right = static_cast<int>(a_right * runtimeData.dynamicResolutionWidthRatio);

		a_top = static_cast<int>(a_top * runtimeData.dynamicResolutionHeightRatio);
		a_bottom = static_cast<int>(a_bottom * runtimeData.dynamicResolutionHeightRatio);
	}

	func(This, a_left, a_top, a_right, a_bottom);
}

void Upscaling::Main_RenderPrecipitation::thunk()
{
	auto& runtimeData = globals::game::graphicsState->GetRuntimeData();
	runtimeData.dynamicResolutionLock = 1;
	func();
	runtimeData.dynamicResolutionLock = 0;
}

void Upscaling::BSFaceGenManager_UpdatePendingCustomizationTextures::thunk()
{
	auto& runtimeData = globals::game::graphicsState->GetRuntimeData();
	runtimeData.dynamicResolutionLock = 1;
	func();
	runtimeData.dynamicResolutionLock = 0;
}

// ---- (46q) Render-resolution sizing -----------------------------------------------------------------------------------

void Upscaling::UpdateRenderAllocSize()
{
	const auto screen = globals::state->screenSize;
	if (screen.x < 1.0f || screen.y < 1.0f)
		return;
	const auto sw = static_cast<uint32_t>(screen.x), sh = static_cast<uint32_t>(screen.y);
	uint32_t w = sw, h = sh;
	if (resolutionScale.x < 1.0f || resolutionScale.y < 1.0f) {
		// Every consumer rounds the render size its own way (truncation, lround, ceil + 1): two texels of margin.
		w = std::min(sw, static_cast<uint32_t>(std::ceil(screen.x * resolutionScale.x)) + 2u);
		h = std::min(sh, static_cast<uint32_t>(std::ceil(screen.y * resolutionScale.y)) + 2u);
	}
	if (renderAllocW == 0 || w > renderAllocW || h > renderAllocH) {
		// Larger (or the first frame): at once, so nothing renders past a buffer's edge.
		renderAllocW = renderAllocW == 0 ? w : std::max(renderAllocW, w);
		renderAllocH = renderAllocH == 0 ? h : std::max(renderAllocH, h);
		renderAllocPendingFrames = 0;
	} else if (w != renderAllocW || h != renderAllocH) {
		// Smaller: only once it held for 60 frames (a menu or loading frame at another scale does not re-create everything).
		if (w == renderAllocPendingW && h == renderAllocPendingH) {
			if (++renderAllocPendingFrames >= 60) {
				renderAllocW = w;
				renderAllocH = h;
				renderAllocPendingFrames = 0;
			}
		} else {
			renderAllocPendingW = w;
			renderAllocPendingH = h;
			renderAllocPendingFrames = 1;
		}
	} else {
		renderAllocPendingFrames = 0;
	}
	Util::FrameTrace::On46qRenderRes(1, 1, renderAllocW, renderAllocH);  // fixed (47m): both render-resolution sets always on
}

std::pair<uint32_t, uint32_t> Upscaling::GetRenderAllocSize(bool /*a_ssrtSet*/) const
{
	const auto screen = globals::state->screenSize;
	if (screen.x < 1.0f || screen.y < 1.0f)
		return { UINT32_MAX, UINT32_MAX };  // (46q) no screen size yet: no limit (every caller takes the min with its own output size)
	const auto sw = static_cast<uint32_t>(screen.x), sh = static_cast<uint32_t>(screen.y);
	if (renderAllocW == 0 || renderAllocH == 0 || globals::game::isVR)
		return { sw, sh };
	return { std::min(renderAllocW, sw), std::min(renderAllocH, sh) };
}

void Upscaling::PrecompileAllVariants()
{
	// (54o) The encode pass for every upscale method (none / TAA, FSR, DLSS) and RCAS (output sharpening may be turned on later), at the game
	// start (the one compile queue): a method change or sharpening switched on takes made objects.
	Util::PrecompileShaderVariant(L"Data/Shaders/Upscaling/EncodeTexturesCS.hlsl", std::vector<std::pair<const char*, const char*>>{}, "cs_5_0");
	Util::PrecompileShaderVariant(L"Data/Shaders/Upscaling/EncodeTexturesCS.hlsl", std::vector<std::pair<const char*, const char*>>{ { "FSR", "" } }, "cs_5_0");
	Util::PrecompileShaderVariant(L"Data/Shaders/Upscaling/EncodeTexturesCS.hlsl", std::vector<std::pair<const char*, const char*>>{ { "DLSS", "" } }, "cs_5_0");
	Util::PrecompileShaderVariant(L"Data/Shaders/Upscaling/RCAS/RCAS.hlsl", std::vector<std::pair<const char*, const char*>>{}, "cs_5_0");
	using D = std::vector<std::pair<const char*, const char*>>;
	// The motion-vector debug view (Upscaling > Diagnostics).
	Util::PrecompileShaderVariant(L"Data/Shaders/Upscaling/MotionVectorViewCS.hlsl", D{}, "cs_5_0");
	// DLSS Neural Rendering's passes (it may be switched on later): the same paths and defines as its LazyComputeShader getters.
	for (const wchar_t* path : { L"Data\\Shaders\\Upscaling\\NeuralRendering\\PrepareGuidesCS.hlsl", L"Data\\Shaders\\Upscaling\\NeuralRendering\\ToneCurveCS.hlsl",
			 L"Data\\Shaders\\Upscaling\\NeuralRendering\\PrepareColorCS.hlsl", L"Data\\Shaders\\Upscaling\\NeuralRendering\\StabilizeCS.hlsl",
			 L"Data\\Shaders\\Upscaling\\NeuralRendering\\CopyDepthGuideCS.hlsl" })
		Util::PrecompileShaderVariant(path, D{}, "cs_5_0");
	// (stage C) Stabilise's HR_ONE_RULE build (History Reset: One Signal for All Effects on).
	Util::PrecompileShaderVariant(L"Data\\Shaders\\Upscaling\\NeuralRendering\\StabilizeCS.hlsl", D{ { "HR_ONE_RULE", "" } }, "cs_5_0");
	Util::PrecompileShaderVariant(L"Data\\Shaders\\Upscaling\\NeuralRendering\\FinalizeCS.hlsl", D{}, "cs_5_0");
	Util::PrecompileShaderVariant(L"Data\\Shaders\\Upscaling\\NeuralRendering\\FinalizeCS.hlsl", D{ { "STATS", "" } }, "cs_5_0");
	Util::PrecompileShaderVariant(L"Data\\Shaders\\Upscaling\\NeuralRendering\\FinalizeCS.hlsl", D{ { "RATIO", "" } }, "cs_5_0");
	// (stage C) Finalize's HR_ONE_RULE builds (History Reset: One Signal for All Effects on).
	Util::PrecompileShaderVariant(L"Data\\Shaders\\Upscaling\\NeuralRendering\\FinalizeCS.hlsl", D{ { "HR_ONE_RULE", "" } }, "cs_5_0");
	Util::PrecompileShaderVariant(L"Data\\Shaders\\Upscaling\\NeuralRendering\\FinalizeCS.hlsl", D{ { "STATS", "" }, { "HR_ONE_RULE", "" } }, "cs_5_0");
	Util::PrecompileShaderVariant(L"Data\\Shaders\\Upscaling\\NeuralRendering\\FinalizeCS.hlsl", D{ { "RATIO", "" }, { "HR_ONE_RULE", "" } }, "cs_5_0");
	// The HDR output passes (a native-HDR session only: fixed at the swap chain's creation).
	if (HDROutput::IsSession()) {
		Util::PrecompileShaderVariant(L"Data\\Shaders\\HDROutput\\HDROutputCS.hlsl", D{ { "RESOLVE_SDR", "" } }, "cs_5_0", "CSResolveSDR");
		Util::PrecompileShaderVariant(L"Data\\Shaders\\HDROutput\\HDROutputCS.hlsl", D{ { "ENCODE_SCENE", "" } }, "cs_5_0", "CSEncodeScene");
		Util::PrecompileShaderVariant(L"Data\\Shaders\\HDROutput\\HDROutputCS.hlsl", D{ { "COMPOSITE", "" } }, "cs_5_0", "CSComposite");
	}
}

void Upscaling::PrecompileLazy()
{
	// (54o) Feature::PrecompileLazy: the shaders the first upscaled frame and the first underwater frame use (the encode pass for the
	// current upscale method), and RCAS when DLSS output sharpening is on.
	GetEncodeTexturesCS();
	GetUpscaleVS();
	GetDepthRefractionUpscalePS();
	GetUnderwaterMaskUpscalePS();
	if (settings.sharpnessRCAS > 0.0f)
		rcas.EnsureResources();
}
