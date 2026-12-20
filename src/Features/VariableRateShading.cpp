#include "VariableRateShading.h"

#include "Deferred.h"
#include "Features/RayTracing.h"
#include "Menu.h"
#include "ShaderCache.h"
#include "State.h"
#include "Utils/GpuTimers.h"
#include "Utils/Nvapi.h"
#include "Utils/PerfOptions.h"
#include "Utils/HistoryRegistry.h"  // (stage C, C4)
#include "Utils/ViewHistory.h"  // (stage C, C2)

// NVAPI is only used for its types; every entry point is resolved at runtime through the
// driver's nvapi_QueryInterface (Utils/Nvapi), so nothing is linked and a machine without an
// NVIDIA driver simply never finds nvapi64.dll.
#pragma warning(push, 0)
#include <nvapi.h>
#pragma warning(pop)

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VariableRateShading::Settings,
	Enabled,
	Quality,
	MotionPixels)
// (48o) DebugOverlay is not saved or loaded: it always starts off (an old saved key is ignored).

namespace
{
	constexpr uint32_t kTileSize = NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH;
	static_assert(NV_VARIABLE_PIXEL_SHADING_TILE_WIDTH == NV_VARIABLE_PIXEL_SHADING_TILE_HEIGHT);

	// Function ids from nvapi_interface.h (same vendored SDK as nvapi.h).
	constexpr uint32_t kIdGetGraphicsCapabilities = 0x52b1499a;
	constexpr uint32_t kIdSetViewportsPixelShadingRates = 0x34f7938f;
	constexpr uint32_t kIdCreateShadingRateResourceView = 0x99ca2dff;
	constexpr uint32_t kIdSetShadingRateResourceView = 0x1b0c2f83;

	using GetCapsFn = NvAPI_Status(__cdecl*)(IUnknown*, NvU32, NV_D3D1x_GRAPHICS_CAPS*);
	using SetRatesFn = NvAPI_Status(__cdecl*)(IUnknown*, NV_D3D11_VIEWPORTS_SHADING_RATE_DESC*);
	using CreateViewFn = NvAPI_Status(__cdecl*)(ID3D11Device*, ID3D11Resource*, NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC*, ID3D11NvShadingRateResourceView**);
	using SetViewFn = NvAPI_Status(__cdecl*)(IUnknown*, ID3D11NvShadingRateResourceView*);

	struct Nvapi
	{
		bool ok = false;
		std::string error;
		GetCapsFn getCaps = nullptr;
		SetRatesFn setRates = nullptr;
		CreateViewFn createView = nullptr;
		SetViewFn setView = nullptr;
	};

	/// Resolved once per process through the shared loader (Utils/Nvapi), which owns
	/// nvapi64.dll and the reference-counted NvAPI_Initialize.
	const Nvapi& GetNvapi()
	{
		static const Nvapi nvapi = [] {
			Nvapi result;
			if (!Util::Nvapi::Loaded()) {
				result.error = Util::Nvapi::LoadError() + " VRS needs an NVIDIA RTX GPU.";
				return result;
			}
			result.getCaps = reinterpret_cast<GetCapsFn>(Util::Nvapi::QueryInterface(kIdGetGraphicsCapabilities));
			result.setRates = reinterpret_cast<SetRatesFn>(Util::Nvapi::QueryInterface(kIdSetViewportsPixelShadingRates));
			result.createView = reinterpret_cast<CreateViewFn>(Util::Nvapi::QueryInterface(kIdCreateShadingRateResourceView));
			result.setView = reinterpret_cast<SetViewFn>(Util::Nvapi::QueryInterface(kIdSetShadingRateResourceView));
			if (!result.getCaps || !result.setRates || !result.createView || !result.setView) {
				result.error = "The NVIDIA driver does not expose the D3D11 VRS functions; update the driver.";
				return result;
			}
			result.ok = true;
			return result;
		}();
		return nvapi;
	}

	/// Rate-image index (log2 width * 3 + log2 height) to hardware rate. 1x4 and 4x1 do not
	/// exist; the build pass never emits them, and if it ever did they map to the finer rate.
	constexpr NV_PIXEL_SHADING_RATE kFullTable[NV_MAX_PIXEL_SHADING_RATES] = {
		NV_PIXEL_X1_PER_RASTER_PIXEL,       // 0: 1x1
		NV_PIXEL_X1_PER_1X2_RASTER_PIXELS,  // 1: 1x2
		NV_PIXEL_X1_PER_1X2_RASTER_PIXELS,  // 2: 1x4 -> 1x2
		NV_PIXEL_X1_PER_2X1_RASTER_PIXELS,  // 3: 2x1
		NV_PIXEL_X1_PER_2X2_RASTER_PIXELS,  // 4: 2x2
		NV_PIXEL_X1_PER_2X4_RASTER_PIXELS,  // 5: 2x4
		NV_PIXEL_X1_PER_2X1_RASTER_PIXELS,  // 6: 4x1 -> 2x1
		NV_PIXEL_X1_PER_4X2_RASTER_PIXELS,  // 7: 4x2
		NV_PIXEL_X1_PER_4X4_RASTER_PIXELS,  // 8: 4x4
		NV_PIXEL_X1_PER_RASTER_PIXEL, NV_PIXEL_X1_PER_RASTER_PIXEL, NV_PIXEL_X1_PER_RASTER_PIXEL,
		NV_PIXEL_X1_PER_RASTER_PIXEL, NV_PIXEL_X1_PER_RASTER_PIXEL, NV_PIXEL_X1_PER_RASTER_PIXEL,
		NV_PIXEL_X1_PER_RASTER_PIXEL
	};

	/// Alpha-tested draws: the same image capped at 2x2. A discard in a coarse pixel removes the
	/// whole block, so a 4-pixel step on a leaf or grass edge is far more visible than on a wall.
	// (47p, A) "Variable Rate Shading also for soft effects": every soft effect draw at 2x2, whatever the tile's rate.
	constexpr NV_PIXEL_SHADING_RATE kEffectsTable[NV_MAX_PIXEL_SHADING_RATES] = {
		NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS,
		NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS,
		NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS,
		NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS, NV_PIXEL_X1_PER_2X2_RASTER_PIXELS
	};

	constexpr NV_PIXEL_SHADING_RATE kAlphaTestedTable[NV_MAX_PIXEL_SHADING_RATES] = {
		NV_PIXEL_X1_PER_RASTER_PIXEL,
		NV_PIXEL_X1_PER_1X2_RASTER_PIXELS,
		NV_PIXEL_X1_PER_1X2_RASTER_PIXELS,
		NV_PIXEL_X1_PER_2X1_RASTER_PIXELS,
		NV_PIXEL_X1_PER_2X2_RASTER_PIXELS,
		NV_PIXEL_X1_PER_2X2_RASTER_PIXELS,  // 2x4 -> 2x2
		NV_PIXEL_X1_PER_2X1_RASTER_PIXELS,
		NV_PIXEL_X1_PER_2X2_RASTER_PIXELS,  // 4x2 -> 2x2
		NV_PIXEL_X1_PER_2X2_RASTER_PIXELS,  // 4x4 -> 2x2
		NV_PIXEL_X1_PER_RASTER_PIXEL, NV_PIXEL_X1_PER_RASTER_PIXEL, NV_PIXEL_X1_PER_RASTER_PIXEL,
		NV_PIXEL_X1_PER_RASTER_PIXEL, NV_PIXEL_X1_PER_RASTER_PIXEL, NV_PIXEL_X1_PER_RASTER_PIXEL,
		NV_PIXEL_X1_PER_RASTER_PIXEL
	};

	/// Pixels covered by one shading result at a rate-image index, after the table mapping.
	constexpr uint32_t kRateArea[9] = { 1, 2, 2, 2, 4, 8, 2, 8, 16 };

	constexpr const char* kRateNames[9] = { "1x1", "1x2", "1x4", "2x1", "2x2", "2x4", "4x1", "4x2", "4x4" };

	// Debug overlay colours, matching DebugOverlayCS.hlsl.
	const ImVec4 kRateColours[9] = {
		ImVec4(0.8f, 0.8f, 0.8f, 1.0f),
		ImVec4(1.0f, 0.55f, 0.0f, 1.0f),
		ImVec4(1.0f, 0.55f, 0.0f, 1.0f),
		ImVec4(1.0f, 1.0f, 0.0f, 1.0f),
		ImVec4(0.0f, 1.0f, 0.0f, 1.0f),
		ImVec4(0.1f, 0.3f, 1.0f, 1.0f),
		ImVec4(1.0f, 1.0f, 0.0f, 1.0f),
		ImVec4(0.0f, 0.9f, 1.0f, 1.0f),
		ImVec4(1.0f, 0.0f, 0.8f, 1.0f),
	};

	// Tuning constants behind the user-facing sliders.
	constexpr float kThresholdAtLowestQuality = 0.15f;  // relative RMS error allowed for half rate at Quality 0
	constexpr float kThresholdRange = 0.1f;             // Quality 1 is 10x stricter than Quality 0
	constexpr float kQuarterFactor = 2.13f;             // NVIDIA Adaptive Shading: quarter-rate error ~2.13x half-rate
	constexpr float kNormalWeight = 0.5f;               // normal chord (~radians) to luminance-error units
	constexpr float kEnvLuminance = 0.02f;              // keeps near-black tiles from reading as infinitely detailed
	constexpr float kHysteresis = 0.8f;                 // must beat 80% of the threshold to get coarser than last frame

	// (44h) Former settings, now fixed. RateCB keeps its layout (Common.hlsli is unchanged).
	constexpr uint32_t kModeAdaptive = 0;      // VRS_MODE_ADAPTIVE; the screen-edge modes were removed
	constexpr uint32_t kMaxRateLog2 = 1;       // coarsest rate 2x2
	constexpr float kPeripheryRadius = 0.8f;   // unused by the adaptive mode, written as the old default
	constexpr uint32_t kCoarsenFrames = 8;     // frames a tile must qualify before it gets coarser

	uint32_t DivideRoundUp(uint32_t a_value, uint32_t a_divisor) { return (a_value + a_divisor - 1) / a_divisor; }

	struct GpuTimerScope
	{
		GpuTimerScope() { Util::GpuPassTimers::GetSingleton()->Begin(Util::GpuBucket::VariableRateShading); }
		~GpuTimerScope() { Util::GpuPassTimers::GetSingleton()->End(Util::GpuBucket::VariableRateShading); }
		GpuTimerScope(const GpuTimerScope&) = delete;
		GpuTimerScope& operator=(const GpuTimerScope&) = delete;
	};

	void UnbindCompute(ID3D11DeviceContext* a_context, UINT a_srvCount, UINT a_uavCount)
	{
		ID3D11ShaderResourceView* nullSRVs[4]{};
		ID3D11UnorderedAccessView* nullUAVs[3]{};
		ID3D11Buffer* nullCB = nullptr;
		a_context->CSSetShaderResources(0, a_srvCount, nullSRVs);
		a_context->CSSetUnorderedAccessViews(0, a_uavCount, nullUAVs, nullptr);
		a_context->CSSetConstantBuffers(0, 1, &nullCB);
		a_context->CSSetShader(nullptr, nullptr, 0);
	}
}

void VariableRateShading::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.Quality = std::clamp(settings.Quality, 0.0f, 1.0f);
	settings.MotionPixels = std::clamp(settings.MotionPixels, 0.0f, 64.0f);
}

void VariableRateShading::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VariableRateShading::RestoreDefaultSettings()
{
	settings = {};
}

bool VariableRateShading::IsActive() const
{
	return loaded && settings.Enabled && hardwareSupported && !shaderFailed && rateCB;
}

void VariableRateShading::SetupResources()
{
	// Re-entered on every render-target re-creation: drop the previous generation first.
	EndOpaquePass();
	for (auto& view : rateImageView) {
		if (view) {
			view->Release();
			view = nullptr;
		}
	}
	tileStats = nullptr;
	tileStatsSRV = nullptr;
	tileStatsUAV = nullptr;
	tileState = nullptr;
	tileStateUAV = nullptr;
	for (uint32_t i = 0; i < 2; i++) {
		rateImage[i] = nullptr;
		rateImageSRV[i] = nullptr;
		rateImageUAV[i] = nullptr;
	}
	rateCounts = nullptr;
	rateCountsUAV = nullptr;
	for (uint32_t i = 0; i < kReadbackSlots; i++) {
		rateCountsStaging[i] = nullptr;
		readbackPending[i] = false;
	}
	hasRateCounts = false;
	lastAnalysisFrame = 0;
	lastBuildFrame = 0;
	lastBoundFrame = 0;
	hardwareSupported = false;

	if (REL::Module::IsVR()) {
		unavailableReason = "Not supported in VR.";
		return;
	}

	const Nvapi& nvapi = GetNvapi();
	if (!nvapi.ok) {
		unavailableReason = nvapi.error;
		logger::info("[VRS] Unavailable: {}", unavailableReason);
		return;
	}

	auto device = globals::d3d::device;

	NV_D3D1x_GRAPHICS_CAPS caps{};
	const NvAPI_Status capsStatus = nvapi.getCaps(device, NV_D3D1x_GRAPHICS_CAPS_VER, &caps);
	if (capsStatus != NVAPI_OK || !caps.bVariablePixelRateShadingSupported) {
		unavailableReason = capsStatus != NVAPI_OK ?
		                        std::format("Could not query GPU capabilities ({}); the game device may not be a native NVIDIA D3D11 device.", static_cast<int>(capsStatus)) :
		                        "This GPU does not support variable rate shading (needs RTX 20 series or newer).";
		logger::info("[VRS] Unavailable: {}", unavailableReason);
		return;
	}

	D3D11_TEXTURE2D_DESC mainDesc{};
	globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN].texture->GetDesc(&mainDesc);
	if (mainDesc.SampleDesc.Count > 1) {
		unavailableReason = "Multisampled render targets are not supported.";
		return;
	}

	// The rate image must cover the bound render target in 16x16 tiles; the G-buffer targets
	// are all main-sized, and dynamic resolution only shrinks the viewport inside them.
	imageTiles[0] = DivideRoundUp(mainDesc.Width, kTileSize);
	imageTiles[1] = DivideRoundUp(mainDesc.Height, kTileSize);

	auto fail = [&](const char* a_what, HRESULT a_hr) {
		unavailableReason = std::format("Could not create {} (0x{:08X}).", a_what, static_cast<uint32_t>(a_hr));
		logger::error("[VRS] {}", unavailableReason);
	};

	D3D11_TEXTURE2D_DESC texDesc{};
	texDesc.Width = imageTiles[0];
	texDesc.Height = imageTiles[1];
	texDesc.MipLevels = 1;
	texDesc.ArraySize = 1;
	texDesc.SampleDesc.Count = 1;
	texDesc.Usage = D3D11_USAGE_DEFAULT;
	texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;

	texDesc.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
	if (HRESULT hr = device->CreateTexture2D(&texDesc, nullptr, tileStats.put()); FAILED(hr))
		return fail("the tile statistics texture", hr);
	if (HRESULT hr = device->CreateShaderResourceView(tileStats.get(), nullptr, tileStatsSRV.put()); FAILED(hr))
		return fail("the tile statistics SRV", hr);
	if (HRESULT hr = device->CreateUnorderedAccessView(tileStats.get(), nullptr, tileStatsUAV.put()); FAILED(hr))
		return fail("the tile statistics UAV", hr);

	// Start from 1x1 everywhere (index 0), so the first frame is never coarse.
	std::vector<uint8_t> zeros(static_cast<size_t>(imageTiles[0]) * imageTiles[1], 0);
	D3D11_SUBRESOURCE_DATA initial{ zeros.data(), imageTiles[0], 0 };
	texDesc.Format = DXGI_FORMAT_R8_UINT;
	for (uint32_t i = 0; i < 2; i++) {
		if (HRESULT hr = device->CreateTexture2D(&texDesc, &initial, rateImage[i].put()); FAILED(hr))
			return fail("the shading-rate image", hr);
		if (HRESULT hr = device->CreateShaderResourceView(rateImage[i].get(), nullptr, rateImageSRV[i].put()); FAILED(hr))
			return fail("the shading-rate image SRV", hr);
		if (HRESULT hr = device->CreateUnorderedAccessView(rateImage[i].get(), nullptr, rateImageUAV[i].put()); FAILED(hr))
			return fail("the shading-rate image UAV", hr);

		NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC viewDesc{};
		viewDesc.version = NV_D3D11_SHADING_RATE_RESOURCE_VIEW_DESC_VER;
		viewDesc.Format = DXGI_FORMAT_R8_UINT;
		viewDesc.ViewDimension = NV_SRRV_DIMENSION_TEXTURE2D;
		viewDesc.Texture2D.MipSlice = 0;
		ID3D11NvShadingRateResourceView* view = nullptr;
		if (const NvAPI_Status status = nvapi.createView(device, rateImage[i].get(), &viewDesc, &view); status != NVAPI_OK || !view) {
			unavailableReason = std::format("NvAPI_D3D11_CreateShadingRateResourceView failed ({}).", static_cast<int>(status));
			logger::error("[VRS] {}", unavailableReason);
			return;
		}
		rateImageView[i] = view;
	}

	// R32_UINT: the build pass reads and writes it through one UAV, and typed UAV loads are
	// only guaranteed for 32-bit formats.
	std::vector<uint32_t> zeroState(static_cast<size_t>(imageTiles[0]) * imageTiles[1], 0);
	D3D11_SUBRESOURCE_DATA initialState{ zeroState.data(), imageTiles[0] * static_cast<UINT>(sizeof(uint32_t)), 0 };
	texDesc.Format = DXGI_FORMAT_R32_UINT;
	texDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	if (HRESULT hr = device->CreateTexture2D(&texDesc, &initialState, tileState.put()); FAILED(hr))
		return fail("the tile state texture", hr);
	if (HRESULT hr = device->CreateUnorderedAccessView(tileState.get(), nullptr, tileStateUAV.put()); FAILED(hr))
		return fail("the tile state UAV", hr);

	D3D11_BUFFER_DESC countsDesc{};
	countsDesc.ByteWidth = 16 * sizeof(uint32_t);
	countsDesc.Usage = D3D11_USAGE_DEFAULT;
	countsDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
	countsDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
	if (HRESULT hr = device->CreateBuffer(&countsDesc, nullptr, rateCounts.put()); FAILED(hr))
		return fail("the rate statistics buffer", hr);
	D3D11_UNORDERED_ACCESS_VIEW_DESC countsUAVDesc{};
	countsUAVDesc.Format = DXGI_FORMAT_R32_TYPELESS;
	countsUAVDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	countsUAVDesc.Buffer.NumElements = 16;
	countsUAVDesc.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
	if (HRESULT hr = device->CreateUnorderedAccessView(rateCounts.get(), &countsUAVDesc, rateCountsUAV.put()); FAILED(hr))
		return fail("the rate statistics UAV", hr);
	countsDesc.Usage = D3D11_USAGE_STAGING;
	countsDesc.BindFlags = 0;
	countsDesc.MiscFlags = 0;
	countsDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	for (uint32_t i = 0; i < kReadbackSlots; i++) {
		if (HRESULT hr = device->CreateBuffer(&countsDesc, nullptr, rateCountsStaging[i].put()); FAILED(hr))
			return fail("the rate statistics readback buffer", hr);
	}

	if (!rateCB)
		rateCB = std::make_unique<ConstantBuffer>(ConstantBufferDesc<RateCB>());

	hardwareSupported = true;
	unavailableReason.clear();
	logger::info("[VRS] NVIDIA variable rate shading available; rate image {}x{} tiles", imageTiles[0], imageTiles[1]);
}

void VariableRateShading::ClearShaderCache()
{
	analyzeCS = nullptr;
	buildCS = nullptr;
	debugCS = nullptr;
	shaderFailed = false;
}

ID3D11ComputeShader* VariableRateShading::GetShader(winrt::com_ptr<ID3D11ComputeShader>& a_shader, const wchar_t* a_path)
{
	if (!a_shader && !shaderFailed) {
		a_shader.attach(static_cast<ID3D11ComputeShader*>(Util::CompileShader(a_path, {}, "cs_5_0")));
		if (!a_shader) {
			shaderFailed = true;
			logger::error("[VRS] Failed to compile {}; variable rate shading disabled", Util::WStringToString(a_path));
		}
	}
	return a_shader.get();
}

VariableRateShading::RateCB VariableRateShading::BuildConstants(bool a_historyValid) const
{
	const float2 renderSize = Util::ConvertToDynamic(globals::state->screenSize);

	RateCB cb{};
	cb.RenderSize[0] = std::clamp(static_cast<uint32_t>(std::ceil(renderSize.x)), 1u, imageTiles[0] * kTileSize);
	cb.RenderSize[1] = std::clamp(static_cast<uint32_t>(std::ceil(renderSize.y)), 1u, imageTiles[1] * kTileSize);
	cb.RenderTiles[0] = std::min(DivideRoundUp(cb.RenderSize[0], kTileSize), imageTiles[0]);
	cb.RenderTiles[1] = std::min(DivideRoundUp(cb.RenderSize[1], kTileSize), imageTiles[1]);
	cb.ImageTiles[0] = imageTiles[0];
	cb.ImageTiles[1] = imageTiles[1];
	cb.Mode = kModeAdaptive;
	cb.MaxRateLog2 = kMaxRateLog2;
	cb.Threshold = kThresholdAtLowestQuality * std::pow(kThresholdRange, std::clamp(settings.Quality, 0.0f, 1.0f));
	cb.QuarterFactor = kQuarterFactor;
	cb.MotionPixels = std::max(settings.MotionPixels, 0.0f);
	cb.NormalWeight = kNormalWeight;  // (44h) normal detail always protected
	cb.PeripheryRadius = kPeripheryRadius;
	cb.EnvLuminance = kEnvLuminance;
	cb.HistoryValid = a_historyValid ? 1u : 0u;
	cb.Hysteresis = kHysteresis;
	cb.CoarsenFrames = kCoarsenFrames;
	// (44f) The 36d diagnostics (Coarse Ground, Full Detail Everywhere, Freeze Rates, Old Rate
	// Analysis) were removed: the analysis is always rate-aware.
	cb.RateAwareAnalysis = 1u;
	// What this frame's opaque draws were actually shaded at.
	cb.AppliedRatesValid = lastBoundFrame == frameIndex ? 1u : 0u;
	return cb;
}

void VariableRateShading::BeginOpaquePass()
{
	opaqueWindow = false;
	if (!IsActive())
		return;

	Util::CpuPassScope cpuTimer("VariableRateShading");
	auto context = globals::d3d::context;

	if (lastBuildFrame != frameIndex) {
		auto shader = GetShader(buildCS, L"Data\\Shaders\\VariableRateShading\\BuildRateImageCS.hlsl");
		if (!shader)
			return;

		RateCB cb = BuildConstants(false);
		// Last frame's statistics are only meaningful if they were measured on the frame right
		// before this one, at the same render resolution.
		// (stage C, C2) ... and not across a ViewHistory screen reset (cut, load, POV, map, render size).
		viewHistoryResetThisFrame = Util::ViewHistory::Enabled() && Util::ViewHistory::Reset(Util::ViewHistory::Consumer::kScreen);
		cb.HistoryValid = (lastAnalysisFrame != 0 && lastAnalysisFrame + 1 == frameIndex &&
							  lastAnalysisRenderSize[0] == cb.RenderSize[0] && lastAnalysisRenderSize[1] == cb.RenderSize[1] && !viewHistoryResetThisFrame) ?
		                      1u :
		                      0u;
		Util::HistoryRegistry::NoteRan(Util::HistoryRegistry::Row::kVrs, cb.HistoryValid == 0u);  // (stage C, C4)
		rateCB->Update(cb);

		const uint32_t previous = currentImage;
		currentImage ^= 1;

		{
			GpuTimerScope gpuTimer;

			UINT zero[4]{};
			context->ClearUnorderedAccessViewUint(rateCountsUAV.get(), zero);

			ID3D11ShaderResourceView* srvs[2]{ tileStatsSRV.get(), rateImageSRV[previous].get() };
			ID3D11UnorderedAccessView* uavs[3]{ rateImageUAV[currentImage].get(), rateCountsUAV.get(), tileStateUAV.get() };
			ID3D11Buffer* cbs[1]{ rateCB->CB() };
			context->CSSetShaderResources(0, 2, srvs);
			context->CSSetUnorderedAccessViews(0, 3, uavs, nullptr);
			context->CSSetConstantBuffers(0, 1, cbs);
			context->CSSetShader(shader, nullptr, 0);
			context->Dispatch(DivideRoundUp(imageTiles[0], 8), DivideRoundUp(imageTiles[1], 8), 1);
			UnbindCompute(context, 2, 3);
		}

		context->CopyResource(rateCountsStaging[readbackWrite].get(), rateCounts.get());
		readbackPending[readbackWrite] = true;
		readbackWrite = (readbackWrite + 1) % kReadbackSlots;

		lastBuildFrame = frameIndex;
	}

	// (50j) Off while DLSS Ray Reconstruction is active (user decision 2026-11-23; reviews/research-vrs-dlssrr-2026-11.md, option 1): coarse
	// shading copies one raw noise sample (RT shadows, IGN) to a 2x2 block, which RR keeps as detail and which then shimmers. The rate image
	// is still built and the analysis still runs (it sees AppliedRatesValid = 0: everything shaded at full rate), so nothing stale is left
	// for the first frame after RR is turned off; only the image is not bound (no opaque window: every draw at 1x1).
	rrSuppressed = RayTracing::UpscalingRRActive();
	if (rrSuppressed)
		return;

	const Nvapi& nvapi = GetNvapi();
	if (const NvAPI_Status status = nvapi.setView(context, static_cast<ID3D11NvShadingRateResourceView*>(rateImageView[currentImage])); status != NVAPI_OK) {
		DisableForSession(std::format("NvAPI_D3D11_RSSetShadingRateResourceView failed ({}).", static_cast<int>(status)));
		return;
	}
	imageBound = true;
	opaqueWindow = true;
	lastBoundFrame = frameIndex;
	// The rate table itself stays off until the first draw that qualifies (see OnDraw).
}

void VariableRateShading::EndOpaquePass()
{
	opaqueWindow = false;
	if (appliedTable != Table::Off)
		ApplyTable(Table::Off);
	// (47p, A) The blended pass's soft effects: the rate image stays bound (its values do not matter for kEffectsTable) until
	// EndEffectsWindow (the engine's image space starts) or Present.
	// (49k) Only with "Full Detail for Smoke and Mist" off. (53b) That switch is retired (always on): the effects window never opens
	// (soft effects at full rate).
	EndEffectsWindow();
}

void VariableRateShading::EndEffectsWindow()
{
	effectsWindow = false;
	if (appliedTable != Table::Off)
		ApplyTable(Table::Off);
	if (imageBound) {
		GetNvapi().setView(globals::d3d::context, nullptr);
		imageBound = false;
	}
}

VariableRateShading::Table VariableRateShading::ClassifyEffectDraw() const
{
	// (47p) Soft (depth-faded) blended effects only: smoke, mist, steam, glows. Never cut-outs (alpha test), membranes (shield
	// / spell outlines), blood or decals, sky objects, deferred effects, reflections; hair is a Lighting draw and never gets here.
	const auto* state = globals::state;
	const auto* shader = state->currentShader;
	if (!shader || shader->shaderType.get() != RE::BSShader::Type::Effect)
		return Table::Off;
	if (state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections))
		return Table::Off;
	using F = SIE::ShaderCache::EffectShaderFlags;
	const uint32_t flags = state->currentPixelDescriptor;
	constexpr uint32_t excluded = static_cast<uint32_t>(F::AlphaTest) | static_cast<uint32_t>(F::Membrane) | static_cast<uint32_t>(F::Blood) |
	                              static_cast<uint32_t>(F::MultBlendDecal) | static_cast<uint32_t>(F::SkyObject) | static_cast<uint32_t>(F::Deferred);
	if (!(flags & static_cast<uint32_t>(F::Soft)) || (flags & excluded) || !IsAlphaBlendedDraw())
		return Table::Off;
	return Table::Effects;
}

VariableRateShading::Table VariableRateShading::ClassifyDraw() const
{
	const auto* state = globals::state;
	const auto* shader = state->currentShader;
	if (!shader || !globals::deferred->deferredPass)
		return Table::Off;
	if (state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections))
		return Table::Off;

	using Technique = SIE::ShaderCache::LightingShaderTechniques;
	const uint32_t pixelDescriptor = state->currentPixelDescriptor;
	switch (shader->shaderType.get()) {
	case RE::BSShader::Type::Lighting:
		{
			const auto technique = static_cast<Technique>((pixelDescriptor >> 24) & 0x3F);

			// Landscape (the multi-texture ground of the loaded cells) is never coarse-shaded.
			// Terrain Blending draws it last, alpha-blended, with an alpha computed per pixel
			// from SV_Position.z against the prepass depth read at SV_Position.xy. Under a coarse
			// rate both describe the coarse-pixel centre, not the pixel: the exact-equality test
			// distant terrain relies on fails, the alpha drops to 0 for the whole block and the
			// ground turns see-through, leaving only the fog / aerial-perspective colour of its
			// depth (pale, sky-coloured blocks on distant ground, clipped to whatever stands in
			// front). One alpha per block cannot represent a per-pixel depth comparison.
			// The landscape shader is also the most sensitive to attribute extrapolation (blend
			// weights renormalised, vertex colour divided by its own maximum); Lighting.hlsl
			// reads those centroid-interpolated, which covers the other coarse-shaded draws.
			if (technique == Technique::MTLand || technique == Technique::MTLandLODBlend)
				return Table::Off;

			// Anything blended writes a per-pixel alpha; one coarse alpha per block would
			// cut or fade whole blocks (blended decals and the like).
			if (IsAlphaBlendedDraw())
				return Table::Off;

			// (44h) Cut-out draws (leaves, hair, fences) always stay at full rate: coarse shading
			// left holes in them. AdditionalAlphaMask is the 4x4 screen-door dither of a fading
			// object and MultiIndexSparkle can discard (projected sparkle), so both count as cut-outs.
			constexpr uint32_t cutOut = static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::DoAlphaTest) |
			                            static_cast<uint32_t>(SIE::ShaderCache::LightingShaderFlags::AdditionalAlphaMask);
			if ((pixelDescriptor & cutOut) || technique == Technique::MultiIndexSparkle)
				return Table::Off;
			return Table::Full;
		}
	case RE::BSShader::Type::Grass:
		// (44h) Grass is always included; cut-out grass is capped at 2x2.
		if (IsAlphaBlendedDraw())
			return Table::Off;
		return (pixelDescriptor & static_cast<uint32_t>(SIE::ShaderCache::GrassShaderFlags::AlphaTest)) ? Table::AlphaTested : Table::Full;
	case RE::BSShader::Type::DistantTree:
		// (44h) Cut-out LOD trees always stay at full rate, like other cut-outs.
		if (IsAlphaBlendedDraw() || (pixelDescriptor & static_cast<uint32_t>(SIE::ShaderCache::DistantTreeShaderFlags::AlphaTest)))
			return Table::Off;
		return Table::Full;
	default:
		// Sky, water, effects, particles, utility (shadow / depth), image space, ...
		return Table::Off;
	}
}

bool VariableRateShading::IsAlphaBlendedDraw()
{
	// The engine's requested blend mode for this draw; State::Draw runs right after
	// BSGraphics::SetDirtyStates applied it, so it describes the draw about to be issued.
	auto shadowState = globals::game::shadowState;
	GET_INSTANCE_MEMBER(alphaBlendMode, shadowState)
	return alphaBlendMode != 0;
}

void VariableRateShading::UpdateDrawState()
{
	const Table wanted = opaqueWindow ? ClassifyDraw() : (effectsWindow ? ClassifyEffectDraw() : Table::Off);
	if (wanted != appliedTable)
		ApplyTable(wanted);
}

void VariableRateShading::ApplyTable(Table a_table)
{
	const Nvapi& nvapi = GetNvapi();
	if (!nvapi.ok) {
		appliedTable = Table::Off;
		return;
	}

	NV_D3D11_VIEWPORT_SHADING_RATE_DESC viewport{};
	viewport.enableVariablePixelShadingRate = a_table != Table::Off;
	const auto& table = a_table == Table::AlphaTested ? kAlphaTestedTable : (a_table == Table::Effects ? kEffectsTable : kFullTable);
	std::copy(std::begin(table), std::end(table), std::begin(viewport.shadingRateTable));

	NV_D3D11_VIEWPORTS_SHADING_RATE_DESC desc{};
	desc.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER;
	// Zero viewports switches VRS off globally, whatever the engine's viewport count is.
	desc.numViewports = a_table == Table::Off ? 0u : 1u;
	desc.pViewports = &viewport;

	const NvAPI_Status status = nvapi.setRates(globals::d3d::context, &desc);
	appliedTable = a_table;
	if (status != NVAPI_OK && a_table != Table::Off)
		DisableForSession(std::format("NvAPI_D3D11_RSSetViewportsPixelShadingRates failed ({}).", static_cast<int>(status)));
}

void VariableRateShading::DisableForSession(std::string a_reason)
{
	logger::error("[VRS] {} Variable rate shading disabled for this session.", a_reason);
	unavailableReason = std::move(a_reason);
	hardwareSupported = false;

	const Nvapi& nvapi = GetNvapi();
	if (nvapi.ok) {
		NV_D3D11_VIEWPORTS_SHADING_RATE_DESC off{};
		off.version = NV_D3D11_VIEWPORTS_SHADING_RATE_DESC_VER;
		off.numViewports = 0;
		nvapi.setRates(globals::d3d::context, &off);
		nvapi.setView(globals::d3d::context, nullptr);
	}
	appliedTable = Table::Off;
	imageBound = false;
	opaqueWindow = false;
	effectsWindow = false;
}

void VariableRateShading::AnalyzeFrame()
{
	if (!IsActive() || lastAnalysisFrame == frameIndex)
		return;

	const bool needDebug = settings.DebugOverlay && lastBoundFrame == frameIndex;

	Util::CpuPassScope cpuTimer("VariableRateShading");
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	auto& targets = renderer->GetRuntimeData().renderTargets;
	const auto& main = targets[globals::deferred->forwardRenderTargets[0]];

	const RateCB cb = BuildConstants(false);
	rateCB->Update(cb);
	ID3D11Buffer* cbs[1]{ rateCB->CB() };

	GpuTimerScope gpuTimer;

	{
		auto shader = GetShader(analyzeCS, L"Data\\Shaders\\VariableRateShading\\AnalyzeCS.hlsl");
		if (!shader)
			return;

		ID3D11ShaderResourceView* srvs[4]{
			main.SRV,
			targets[RE::RENDER_TARGETS::kMOTION_VECTOR].SRV,
			targets[NORMALROUGHNESS].SRV,
			rateImageSRV[currentImage].get(),
		};
		ID3D11UnorderedAccessView* uavs[1]{ tileStatsUAV.get() };
		context->CSSetShaderResources(0, 4, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetConstantBuffers(0, 1, cbs);
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch(cb.RenderTiles[0], cb.RenderTiles[1], 1);
		UnbindCompute(context, 4, 1);

		lastAnalysisFrame = frameIndex;
		lastAnalysisRenderSize[0] = cb.RenderSize[0];
		lastAnalysisRenderSize[1] = cb.RenderSize[1];
	}

	if (needDebug && main.UAV) {
		auto shader = GetShader(debugCS, L"Data\\Shaders\\VariableRateShading\\DebugOverlayCS.hlsl");
		if (!shader)
			return;

		ID3D11ShaderResourceView* srvs[1]{ rateImageSRV[currentImage].get() };
		ID3D11UnorderedAccessView* uavs[1]{ main.UAV };
		context->CSSetShaderResources(0, 1, srvs);
		context->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
		context->CSSetConstantBuffers(0, 1, cbs);
		context->CSSetShader(shader, nullptr, 0);
		context->Dispatch(DivideRoundUp(cb.RenderSize[0], 8), DivideRoundUp(cb.RenderSize[1], 8), 1);
		UnbindCompute(context, 1, 1);
	}
}

void VariableRateShading::ReadBackRateCounts()
{
	if (!rateCounts)
		return;
	auto context = globals::d3d::context;
	// Oldest slot first; each map is non-blocking, an unfinished copy is simply tried again later.
	for (uint32_t n = 0; n < kReadbackSlots; n++) {
		const uint32_t slot = (readbackWrite + n) % kReadbackSlots;
		if (!readbackPending[slot])
			continue;
		D3D11_MAPPED_SUBRESOURCE mapped{};
		if (context->Map(rateCountsStaging[slot].get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK)
			continue;
		std::memcpy(lastRateCounts, mapped.pData, sizeof(lastRateCounts));
		context->Unmap(rateCountsStaging[slot].get(), 0);
		readbackPending[slot] = false;
		hasRateCounts = true;
	}
}

void VariableRateShading::Reset()
{
	// Present: nothing of the engine frame is left to draw, and the UI is about to be. The
	// NVAPI rate state survives even ID3D11DeviceContext::ClearState, so never leave it on.
	if (opaqueWindow || effectsWindow || imageBound || appliedTable != Table::Off) {
		opaqueWindow = false;
		EndEffectsWindow();  // (47p) also the effects window: never past Present
	}
	ReadBackRateCounts();
	frameIndex++;
}

void VariableRateShading::DrawSettings()
{
	const auto& palette = Menu::GetSingleton()->GetTheme().StatusPalette;

	if (!hardwareSupported) {
		ImGui::TextColored(palette.Error, "Unavailable: %s", unavailableReason.c_str());
		ImGui::Spacing();
	} else if (shaderFailed) {
		ImGui::TextColored(palette.Error, "Unavailable: a VRS shader failed to compile (see CommunityShaders.log).");
		ImGui::Spacing();
	}

	ImGui::Checkbox("Enable", &settings.Enabled);
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Lowers shading detail on flat, low-detail parts of the scene to save GPU time. Off by default because it can make parts of the image softer; needs an NVIDIA RTX 20-series or newer card.");
	}

	// (50j) Status: forced off while DLSS Ray Reconstruction runs (BeginOpaquePass).
	const bool rrNow = RayTracing::UpscalingRRActive();
	if (settings.Enabled && rrNow) {
		ImGui::TextColored(palette.Warning, "Off while Ray Reconstruction is active");
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("DLSS Ray Reconstruction needs every pixel shaded on its own: coarse 2x2 shading makes the shaded-down areas shimmer under it.");
			ImGui::Text("VRS turns itself back on as soon as Ray Reconstruction is switched off in Upscaling (your settings here are kept).");
		}
	}

	ImGui::BeginDisabled(!settings.Enabled);

	// (44h) Mode, Protect Normal Detail, Coarsen Delay, Coarsest Rate, Include Grass and Include Other
	// Cut-Out Objects were removed; see the fixed values in the anonymous namespace and ClassifyDraw.
	Util::PercentageSlider("Quality", &settings.Quality, 0.0f, 100.0f, "%.0f %%");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Higher keeps more of the screen at full detail (safer); lower saves more but can soften fine texture.");
	}

	ImGui::SliderFloat("Motion Boost", &settings.MotionPixels, 0.0f, 32.0f, settings.MotionPixels > 0.0f ? "%.0f px/frame" : "Off");
	if (auto _tt = Util::HoverTooltipWrapper()) {
		ImGui::Text("Lets fast-moving parts of the screen drop more detail, since motion hides it. Lower values = stronger effect, more savings; 0 turns it off.");
	}

	// (49k) Full Detail for Smoke and Mist: (53b) retired, always on (switch removed, key ignored).
	ImGui::TextDisabled("Never affected: the ground, cut-out objects other than grass, blended decals, shadows, sky, water, transparent effects, UI, post-processing.");

	if (IsActive() && hasRateCounts && !rrNow) {  // (50j) no tile counts while RR keeps VRS off
		uint32_t total = 0;
		float work = 0.0f;
		for (uint32_t i = 0; i < kRateIndices; i++) {
			total += lastRateCounts[i];
			work += static_cast<float>(lastRateCounts[i]) / static_cast<float>(kRateArea[i]);
		}
		if (total > 0) {
			ImGui::Text("Tiles this frame:");
			for (uint32_t i = 0; i < kRateIndices; i++) {
				if (lastRateCounts[i] == 0)
					continue;
				ImGui::SameLine();
				ImGui::TextColored(kRateColours[i], "%s %.0f%%", kRateNames[i], 100.0f * lastRateCounts[i] / total);
			}
			ImGui::Text("Opaque pixel-shader work: about %.0f%% of full rate", 100.0f * work / total);
			if (auto _tt = Util::HoverTooltipWrapper()) {
				ImGui::Text("Counts screen tiles, not objects. Anything excluded (the ground, cut-out objects other than grass) still runs at full detail, so the real saving is smaller.");
			}
		}
	}

	if (ImGui::TreeNodeEx("Debug")) {
		ImGui::Checkbox("Show Shading Rate Overlay", &settings.DebugOverlay);
		if (auto _tt = Util::HoverTooltipWrapper()) {
			ImGui::Text("Tints each 16x16 block by how coarsely it is shaded, so you can see where detail is being saved. Not saved: off again after a restart.");
		}
		if (settings.DebugOverlay) {
			const int legend[] = { 3, 1, 4 };
			for (int i = 0; i < IM_ARRAYSIZE(legend); i++) {
				if (i > 0)
					ImGui::SameLine();
				ImGui::TextColored(kRateColours[legend[i]], "%s", kRateNames[legend[i]]);
			}
		}
		ImGui::TreePop();
	}

	ImGui::EndDisabled();
}

void VariableRateShading::PrecompileAllVariants()
{
	// (54o) Its three passes whether or not VRS is on now, the debug overlay included, at the game start (the one compile queue).
	using D = std::vector<std::pair<const char*, const char*>>;
	for (const wchar_t* path : { L"Data\\Shaders\\VariableRateShading\\BuildRateImageCS.hlsl", L"Data\\Shaders\\VariableRateShading\\AnalyzeCS.hlsl",
			 L"Data\\Shaders\\VariableRateShading\\DebugOverlayCS.hlsl" })
		Util::PrecompileShaderVariant(path, D{}, "cs_5_0");
}

void VariableRateShading::PrecompileLazy()
{
	// (54o) Feature::PrecompileLazy: the two passes the first frame with VRS on uses (the debug view stays on demand).
	if (!IsActive())
		return;
	GetShader(buildCS, L"Data\\Shaders\\VariableRateShading\\BuildRateImageCS.hlsl");
	GetShader(analyzeCS, L"Data\\Shaders\\VariableRateShading\\AnalyzeCS.hlsl");
}
