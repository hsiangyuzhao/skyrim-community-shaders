#include "DX12SwapChain.h"
#include "Utils/Dred.h"  // (53af) E.
#include "Utils/EngineTiming.h"
#include "Utils/FrameTrace.h"
#include "Utils/LatencyPacer.h"
#include "Utils/Screenshot.h"

#include <FidelityFX/api/include/dx12/ffx_api_dx12.hpp>
#include <dxgi1_6.h>

#include "../../Deferred.h"
#include "../../EngineFixes/WndProcPseudoHandleFix.h"
#include "../Upscaling.h"
#include "FidelityFX.h"
#include "HDROutput.h"
#include "Streamline.h"
#include "Utils/ViewHistory.h"  // (stage C, C1)

namespace
{
	/// (53af) E.: DX::ThrowIfFailed, but a failure on a removed device first logs the DRED report (once per process; flushed before the throw).
	void ThrowIfFailedDred(ID3D12Device* a_device, HRESULT a_hr, const char* a_where)
	{
		if (FAILED(a_hr)) {
			if (a_device && FAILED(a_device->GetDeviceRemovedReason()))
				Util::Dred::ReportDeviceRemoved(a_device, a_where);
			DX::ThrowIfFailed(a_hr);
		}
	}
}

void DX12SwapChain::CreateD3D12Device(IDXGIAdapter* a_adapter)
{
	Util::Dred::EnableBeforeDeviceCreation();  // (53af) E.: before the process's first D3D12 device
	DX::ThrowIfFailed(D3D12CreateDevice(a_adapter, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&d3d12Device)));

	auto& upscaling = globals::features::upscaling;
	const bool useDLSSG = upscaling.IsDLSSGBackend() && upscaling.streamline.featureDLSS_G && upscaling.streamline.featureReflex && upscaling.streamline.featurePCL;
	ID3D12Device* deviceForQueueCreation = d3d12Device.get();
	if (useDLSSG) {
		// Streamline requires the native device immediately after creation and
		// before any hooked queue/swap-chain APIs are used.
		upscaling.SetBackendD3DDevice(d3d12Device.get());
		upscaling.PostBackendDevice();

		// Manual hooking requires the proxy device before CreateCommandQueue;
		// all host resources below continue to use the native device.
		upscaling.UpgradeBackendInterface(reinterpret_cast<void**>(&deviceForQueueCreation));
	}
	if (deviceForQueueCreation == d3d12Device.get())
		d3d12DeviceProxy.copy_from(deviceForQueueCreation);
	else
		d3d12DeviceProxy.attach(deviceForQueueCreation);

	D3D12_COMMAND_QUEUE_DESC queueDesc = {};
	queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	queueDesc.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
	queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	queueDesc.NodeMask = 0;

	DX::ThrowIfFailed(d3d12DeviceProxy->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&commandQueueProxy)));
	if (useDLSSG) {
		void* nativeQueue = nullptr;
		const auto nativeQueueResult = upscaling.streamline.GetNativeInterface(commandQueueProxy.get(), &nativeQueue);
		if (nativeQueueResult != sl::Result::eOk) {
			logger::critical("[Streamline] Failed to retrieve the native D3D12 command queue ({})", magic_enum::enum_name(nativeQueueResult));
			DX::ThrowIfFailed(E_FAIL);
		}
		commandQueue.attach(static_cast<ID3D12CommandQueue*>(nativeQueue));
	} else {
		commandQueue.copy_from(commandQueueProxy.get());
	}
	commandQueue->SetName(L"CS Upscaling / DLSS-G queue");  // (53af) E.

	for (int i = 0; i < 2; i++) {
		DX::ThrowIfFailed(d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&commandAllocators[i])));
		DX::ThrowIfFailed(d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, commandAllocators[i].get(), nullptr, IID_PPV_ARGS(&commandLists[i])));
		commandLists[i]->Close();

		DX::ThrowIfFailed(d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&dlssCommandAllocator[i])));
		DX::ThrowIfFailed(d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, dlssCommandAllocator[i].get(), nullptr, IID_PPV_ARGS(&dlssCommandList[i])));
		dlssCommandList[i]->Close();
		Util::Dred::Name(commandAllocators[i].get(), std::format("CS Upscaling present allocator {}", i));  // (53af) E.
		Util::Dred::Name(commandLists[i].get(), std::format("CS Upscaling present list {}", i));
		Util::Dred::Name(dlssCommandAllocator[i].get(), std::format("CS Upscaling DLSS allocator {}", i));
		Util::Dred::Name(dlssCommandList[i].get(), std::format("CS Upscaling DLSS list {}", i));

	}
}

void DX12SwapChain::CreateSwapChain(IDXGIAdapter* adapter, DXGI_SWAP_CHAIN_DESC a_swapChainDesc)
{
	CreateD3D12Device(adapter);

	IDXGIFactory4* dxgiFactory;
	DX::ThrowIfFailed(adapter->GetParent(IID_PPV_ARGS(&dxgiFactory)));

	swapChainDesc = {};
	swapChainDesc.Width = a_swapChainDesc.BufferDesc.Width;
	swapChainDesc.Height = a_swapChainDesc.BufferDesc.Height;
	swapChainDesc.Format = a_swapChainDesc.BufferDesc.Format;
	swapChainDesc.SampleDesc.Count = 1;
	swapChainDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
	swapChainDesc.BufferCount = 2;
	swapChainDesc.SwapEffect = a_swapChainDesc.SwapEffect;
	swapChainDesc.Flags = a_swapChainDesc.Flags;

	auto& upscaling = globals::features::upscaling;
	const bool useDLSSG = upscaling.IsDLSSGBackend() && upscaling.streamline.featureDLSS_G && upscaling.streamline.featureReflex && upscaling.streamline.featurePCL;

	// (batch 43, 44a) Native HDR: a 10-bit chain on an HDR-capable display ("Display format: Auto"),
	// or with HDR saved on in "8-bit (legacy)", so HDR switches live. DLSS-G takes HDR10 as
	// R10G10B10A2 + G2084/P2020 (Streamline DLSS-G guide, section 11); it does not take scRGB.
	const DXGI_FORMAT gameFormat = swapChainDesc.Format;
	if (useDLSSG && HDROutput::WantsTenBitSwapChain(a_swapChainDesc.OutputWindow)) {
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support{ DXGI_FORMAT_R10G10B10A2_UNORM, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE };
		const bool supported = SUCCEEDED(d3d12Device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
		                       (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) && (support.Support1 & D3D12_FORMAT_SUPPORT1_DISPLAY);
		if (supported) {
			logger::info("[HDR] HDR output is on: swap chain format {} -> {} (R10G10B10A2_UNORM)", static_cast<uint32_t>(swapChainDesc.Format),
				static_cast<uint32_t>(DXGI_FORMAT_R10G10B10A2_UNORM));
			swapChainDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
		} else {
			logger::warn("[HDR] R10G10B10A2_UNORM is not a displayable render-target format here; keeping format {}", static_cast<uint32_t>(swapChainDesc.Format));
			HDROutput::NoteTenBitFailure("R10G10B10A2 is not a displayable render-target format on this GPU");
		}
	}

	if (useDLSSG) {
		// DLSS-G owns the presentation path through Streamline. The factory
		// must be upgraded before CreateSwapChainForHwnd; creating an FFX
		// swapchain first and upgrading it afterwards would nest two owners.
		IDXGIFactory4* proxyFactory = dxgiFactory;
		upscaling.UpgradeBackendInterface(reinterpret_cast<void**>(&proxyFactory));

		winrt::com_ptr<IDXGISwapChain1> proxySwapChain;
		HRESULT created = proxyFactory->CreateSwapChainForHwnd(commandQueueProxy.get(), a_swapChainDesc.OutputWindow, &swapChainDesc, nullptr, nullptr, proxySwapChain.put());
		if (FAILED(created) && swapChainDesc.Format != gameFormat) {
			// (44a) The 10-bit chain was refused: fall back to the game's own format now and remember it.
			logger::warn("[HDR] Creating the 10-bit swap chain failed (0x{:08X}); retrying with format {}", static_cast<uint32_t>(created), static_cast<uint32_t>(gameFormat));
			HDROutput::NoteTenBitFailure("creating the 10-bit DLSS-G swap chain failed");
			swapChainDesc.Format = gameFormat;
			proxySwapChain = nullptr;
			created = proxyFactory->CreateSwapChainForHwnd(commandQueueProxy.get(), a_swapChainDesc.OutputWindow, &swapChainDesc, nullptr, nullptr, proxySwapChain.put());
		}
		DX::ThrowIfFailed(created);
		DX::ThrowIfFailed(proxySwapChain->QueryInterface(IID_PPV_ARGS(&swapChain)));
		void* nativeInterface = nullptr;
		if (upscaling.streamline.GetNativeInterface(swapChain, &nativeInterface) == sl::Result::eOk) {
			auto* nativeBase = static_cast<IDXGISwapChain*>(nativeInterface);
			DX::ThrowIfFailed(nativeBase->QueryInterface(IID_PPV_ARGS(&nativeSwapChain)));
			nativeBase->Release();
		} else {
			logger::warn("[Streamline] Failed to retrieve the native DLSS-G swap chain interface");
		}
		logger::info("[Upscaling] Created Streamline DLSS-G proxy swap chain");
	} else {
		ffx::CreateContextDescFrameGenerationSwapChainForHwndDX12 ffxSwapChainDesc{};

		ffxSwapChainDesc.desc = &swapChainDesc;
		ffxSwapChainDesc.dxgiFactory = dxgiFactory;
		ffxSwapChainDesc.fullscreenDesc = nullptr;
		ffxSwapChainDesc.gameQueue = commandQueue.get();
		ffxSwapChainDesc.hwnd = a_swapChainDesc.OutputWindow;
		ffxSwapChainDesc.swapchain = &swapChain;

		auto& fidelityFX = upscaling.fidelityFX;
		if (ffx::CreateContext(fidelityFX.swapChainContext, nullptr, ffxSwapChainDesc) != ffx::ReturnCode::Ok)
			logger::critical("[FidelityFX] Failed to create swap chain context!");
		nativeSwapChain.copy_from(swapChain);
	}

	DX::ThrowIfFailed(swapChain->GetBuffer(0, IID_PPV_ARGS(&swapChainBuffers[0])));
	DX::ThrowIfFailed(swapChain->GetBuffer(1, IID_PPV_ARGS(&swapChainBuffers[1])));

	frameIndex = swapChain->GetCurrentBackBufferIndex();

	// Everything a variable refresh rate depends on, in one line, because none of it is
	// decided here: the swap effect is forced by the device-creation hook, and the flags are
	// whatever the game's own swap-chain description carried in -- which is where SSE Display
	// Tweaks puts ALLOW_TEARING. Without that flag DXGI will not present outside a vertical
	// blank, and G-Sync has nothing to follow no matter what the driver is set to.
	logger::info("[Upscaling] Proxy swap chain: {}x{} format={} buffers={} swapEffect={} flags=0x{:X} allowTearing={}",
		swapChainDesc.Width, swapChainDesc.Height, static_cast<uint32_t>(swapChainDesc.Format),
		swapChainDesc.BufferCount, static_cast<uint32_t>(swapChainDesc.SwapEffect), swapChainDesc.Flags,
		(swapChainDesc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING) != 0);

	HDROutput::OnSwapChainCreated();

	if (!useDLSSG)
		upscaling.fidelityFX.SetupFrameGeneration();
}

void DX12SwapChain::CreateInterop()
{
	HANDLE sharedFenceHandle;
	DX::ThrowIfFailed(d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&d3d12Fence)));
	DX::ThrowIfFailed(d3d12Device->CreateSharedHandle(d3d12Fence.get(), nullptr, GENERIC_ALL, nullptr, &sharedFenceHandle));
	DX::ThrowIfFailed(d3d11Device->OpenSharedFence(sharedFenceHandle, IID_PPV_ARGS(&d3d11Fence)));
	CloseHandle(sharedFenceHandle);

	DX::ThrowIfFailed(d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&upscalingFence)));

	swapChainProxy = new DXGISwapChainProxy(swapChain);

	D3D11_TEXTURE2D_DESC texDesc11{};
	texDesc11.Width = swapChainDesc.Width;
	texDesc11.Height = swapChainDesc.Height;
	texDesc11.MipLevels = 1;
	texDesc11.ArraySize = 1;
	texDesc11.Format = swapChainDesc.Format;
	texDesc11.SampleDesc.Count = 1;
	texDesc11.SampleDesc.Quality = 0;
	texDesc11.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	// (batch 43) HDR session only: the HDR passes write the back buffer and the HUD-less image directly.
	const bool hdrSession = HDROutput::IsSession();
	if (hdrSession)
		texDesc11.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;

	swapChainBufferWrapped = std::make_unique<WrappedResource>(texDesc11, d3d11Device.get(), d3d12Device.get());
	Util::Dred::Name(swapChainBufferWrapped->resource.get(), "CS Upscaling shared swapChainBufferWrapped");  // (53af) E.

	// FSR uses this as a premultiplied UI target. DLSS-G uses it as a
	// HUD-less snapshot, so CopyResource requires the final-color format.
	if (!globals::features::upscaling.IsDLSSGBackend())
		texDesc11.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
	uiBufferWrapped = std::make_unique<WrappedResource>(texDesc11, d3d11Device.get(), d3d12Device.get());
	Util::Dred::Name(uiBufferWrapped->resource.get(), "CS Upscaling shared uiBufferWrapped");  // (53af) E.

	if (hdrSession) {
		// The HDR10 image the swap chain is filled from while HDR output is on (the back buffer
		// above is then the input: the SDR frame, or what Present-hook mods drew).
		D3D11_TEXTURE2D_DESC outputDesc = texDesc11;
		outputDesc.Format = swapChainDesc.Format;
		outputDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
		hdrOutputWrapped = std::make_unique<WrappedResource>(outputDesc, d3d11Device.get(), d3d12Device.get());
		Util::Dred::Name(hdrOutputWrapped->resource.get(), "CS Upscaling shared hdrOutputWrapped");  // (53af) E.
	}
}

DXGISwapChainProxy* DX12SwapChain::GetSwapChainProxy()
{
	return swapChainProxy;
}

void DX12SwapChain::SetD3D11Device(ID3D11Device* a_d3d11Device)
{
	DX::ThrowIfFailed(a_d3d11Device->QueryInterface(IID_PPV_ARGS(&d3d11Device)));
}

void DX12SwapChain::SetD3D11DeviceContext(ID3D11DeviceContext* a_d3d11Context)
{
	DX::ThrowIfFailed(a_d3d11Context->QueryInterface(IID_PPV_ARGS(&d3d11Context)));
}

HRESULT DX12SwapChain::GetBuffer(void** ppSurface)
{
	*ppSurface = swapChainBufferWrapped->resource11;
	return S_OK;
}

HRESULT DX12SwapChain::Present(UINT SyncInterval, UINT Flags)
{
	Util::FrameTrace::Lap lap;  // (46o) M5: the Present split (recording / overlay only)
	auto& upscaling = globals::features::upscaling;
	auto* ui = globals::game::ui;
	const bool mapMenuOpen = ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
	const bool mapRenderingContext = upscaling.IsDLSSGMapRenderingContext();
	// MapMenu normally pauses the game. Staged map recovery makes it safe to
	// request DLSS-G after native and DLSS-SR-only warm-up frames.
	const bool frameGenerationRequested = upscaling.IsFrameGenerationRequestedNow() &&
		(!ui->GameIsPaused() || mapRenderingContext || upscaling.IsFrameGenerationAllowedWhilePaused());
	bool useFrameGeneration = frameGenerationRequested;

	if (upscaling.IsDLSSGBackend() && upscaling.IsDLSSGAvailable()) {
		// DLSS-G intercepts Present asynchronously. Apply a menu/off transition
		// before selecting or writing the next native back buffer; doing it after
		// the copy allows one more buffer to enter the old presentation mode.
		useFrameGeneration = UpdateDLSSGPresentationState(frameGenerationRequested, mapMenuOpen, mapRenderingContext);
		// SR inputs are evaluate-local now, so a short FG suspension can retain
		// resources without exposing DLSS-G to SR's depth/MV tags. (47m) Always retained (the 46p "Free Frame Generation
		// Memory When Off" experiment is gone).
		upscaling.PresentFrameGeneration(useFrameGeneration);

		// The interposer can advance the native swap-chain index when its mode
		// changes. Re-query it after SetOptions instead of carrying the index from
		// the preceding generated Present into the first non-generated frame.
		frameIndex = swapChain->GetCurrentBackBufferIndex();
	}

	lap.Mark(Util::FrameTrace::Split::PresentFg);
	// (batch 43) Native HDR: the last D3D11 work of the frame, after every Present hook has drawn.
	// Returns the HDR10 image to show instead of the back buffer, or nullptr.
	ID3D12Resource* hdrSource = HDROutput::CompositeForPresent();
	// (44e) Screenshot: exactly the image copied to the swap chain below (HDR10 when hdrSource is set).
	if (auto* finalImage = hdrSource ? (hdrOutputWrapped ? hdrOutputWrapped->resource11 : nullptr) : (swapChainBufferWrapped ? swapChainBufferWrapped->resource11 : nullptr))
		Util::Screenshot::OnFinalImage(finalImage, hdrSource != nullptr);

	lap.Mark(Util::FrameTrace::Split::PresentHdr);
	// Wait for D3D11 to finish
	// (45m) The frame's D3D11 work is all handed over here: the end of the CPU span the pacer reserves.
	Util::LatencyPacer::OnD3D11Submitted();
	DX::ThrowIfFailed(d3d11Context->Signal(d3d11Fence.get(), fenceValue));
	lap.Mark(Util::FrameTrace::Split::PresentSignal11);
	ThrowIfFailedDred(d3d12Device.get(), commandQueue->Wait(d3d12Fence.get(), fenceValue), "DX12SwapChain::Present (queue wait)");
	fenceValue++;

	// New frame, reset
	ThrowIfFailedDred(d3d12Device.get(), commandAllocators[frameIndex]->Reset(), "DX12SwapChain::Present (allocator reset)");
	ThrowIfFailedDred(d3d12Device.get(), commandLists[frameIndex]->Reset(commandAllocators[frameIndex].get(), nullptr), "DX12SwapChain::Present (list reset)");

	// Copy shared texture to swap chain buffer
	{
		auto fakeSwapChain = hdrSource ? hdrSource : swapChainBufferWrapped->resource.get();
		auto realSwapChain = swapChainBuffers[frameIndex].get();
		{
			std::vector<D3D12_RESOURCE_BARRIER> barriers;
			barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(fakeSwapChain, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE));
			barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(realSwapChain, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST));
			commandLists[frameIndex]->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
		}

		commandLists[frameIndex]->CopyResource(realSwapChain, fakeSwapChain);

		{
			std::vector<D3D12_RESOURCE_BARRIER> barriers;
			barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(fakeSwapChain, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON));
			barriers.push_back(CD3DX12_RESOURCE_BARRIER::Transition(realSwapChain, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT));
			commandLists[frameIndex]->ResourceBarrier(static_cast<UINT>(barriers.size()), barriers.data());
		}
	}

	// FSR configures and dispatches frame generation on this command list, so
	// preserve its established ordering. DLSS-G only changes Streamline options
	// and was handled above before the back-buffer copy.
	if (!upscaling.IsDLSSGBackend())
		upscaling.PresentFrameGeneration(useFrameGeneration);

	if (upscaling.IsDLSSGBackend() && upscaling.IsDLSSGAvailable() && useFrameGeneration) {
		// Deferred normally submits constants after the current per-frame camera
		// buffer has been cached.  This is the late fallback for render paths
		// which skip that pass, using the already-latched frame token.
		upscaling.streamline.CheckFrameConstantsForLatchedFrame();

		// DLSS-G consumes these resources from the presenting command list.
		// Streamline owns the tag construction; this call keeps the manual
		// hooking state explicit without routing FSR resources through SL.
		Streamline::DLSSGFrameResources frameResources{};
		frameResources.depth = depthBufferShared12->resource.get();
		frameResources.motionVectors = motionVectorFrameGenerationShared12 ? motionVectorFrameGenerationShared12->resource.get() : nullptr;
		// FinalColor remains scene plus UI. This snapshot is only the HUD-less
		// input consumed by DLSS-G's normal gameplay path.
		frameResources.hudless = uiBufferWrapped->resource.get();
		// Depth and motion vectors only contain valid data in the active render
		// region. Their resources are output-sized for interop, so using the full
		// resource extent here makes DLSS-G sample stale pixels outside that
		// region whenever an upscaler renders below output resolution.
		frameResources.depthExtent = { 0, 0, GetDLSSGInputWidth(), GetDLSSGInputHeight() };
		frameResources.motionVectorsExtent = frameResources.depthExtent;
		frameResources.hudlessExtent = { 0, 0, swapChainDesc.Width, swapChainDesc.Height };
		upscaling.streamline.TagDLSSGResources(frameResources, commandLists[frameIndex].get());
	}

	ThrowIfFailedDred(d3d12Device.get(), commandLists[frameIndex]->Close(), "DX12SwapChain::Present (list close)");

	// Marker placement follows PCL rather than the frame-generation backend. The simulation
	// markers in Main_Update are no longer backend-gated either, and half a marker set is worse
	// than none: Reflex pairs submit and present against simulation to derive the latency it
	// then paces from. PCL is pure measurement, so this costs nothing on the FSR path.
	const bool markLatency = upscaling.streamline.pclFunctionsReady;
	// (44f, A) With "Reflex Markers at Render Start", RENDERSUBMIT_START went out when the engine
	// started rendering the frame; only RENDERSUBMIT_END is sent here, right before Present.
	const bool submitStartedEarlier = Util::EngineTiming::RenderStartMarked();

	if (markLatency && !submitStartedEarlier)
		upscaling.streamline.SetPCLMarker(sl::PCLMarker::eRenderSubmitStart);

	ID3D12CommandList* commandListsToExecute[] = { commandLists[frameIndex].get() };
	commandQueue->ExecuteCommandLists(1, commandListsToExecute);

	if (markLatency)
		upscaling.streamline.SetPCLMarker(sl::PCLMarker::eRenderSubmitEnd);
	lap.Mark(Util::FrameTrace::Split::PresentCopy);

	// Present the frame
	if (markLatency)
		upscaling.streamline.SetPCLMarker(sl::PCLMarker::ePresentStart);
	// The other half of the variable-refresh question, and the half that cannot be read from
	// the swap-chain description: what the game actually asks for each Present. A sync interval
	// of anything but zero means every present waits for a vertical blank regardless of the
	// flags above, which is what an in-game VSync setting produces. Logged once.
	static bool loggedPresentParameters = false;
	if (!loggedPresentParameters) {
		logger::info("[Upscaling] First Present: syncInterval={} flags=0x{:X} allowTearing={}",
			SyncInterval, Flags, (Flags & DXGI_PRESENT_ALLOW_TEARING) != 0);
		loggedPresentParameters = true;
	}

	// (44d) Which modules the swap chains' Present leads into (overlays hook it there): logged at the
	// first Present and whenever it changes, checked about every ten seconds.
	static uint32_t presentProbeCounter = 0;
	if (presentProbeCounter++ % 1200 == 0) {
		Util::FrameTrace::NoteJob(Util::FrameTrace::Job::PresentProbe);  // (47p)
		IDXGISwapChain4* native = GetNativeSwapChain();
		WndProcPseudoHandleFix::ProbePresentHooks(swapChain, native && native != swapChain ? "D3D12 Streamline proxy" : "D3D12");
		if (native && native != swapChain)
			WndProcPseudoHandleFix::ProbePresentHooks(native, "D3D12 native (below Streamline)");
	}

	lap.Skip();
	const auto presentResult = swapChain->Present(SyncInterval, Flags);
	lap.Mark(Util::FrameTrace::Split::PresentSl);
	if (markLatency)
		upscaling.streamline.SetPCLMarker(sl::PCLMarker::ePresentEnd);
	if (upscaling.IsDLSSGBackend()) {
		if (SUCCEEDED(presentResult) && upscaling.IsDLSSGAvailable() &&
			(useFrameGeneration || dlssGPresentationState == DLSSGPresentationState::kMapSuspended)) {
			sl::DLSSGState dlssGState{};
			const bool dlssGStateValid = upscaling.streamline.GetDLSSGState(dlssGState);
			if (dlssGStateValid) {
				Util::FrameTrace::OnFramesPresented(dlssGState.numFramesActuallyPresented);
				// Presented frames since the previous query == presented frames for this
				// rendered frame, because this is the only per-Present query. Feed the
				// Performance Overlay a smoothed cadence so it can report a measured
				// post-FG frame time instead of assuming a fixed 2x multiplier.
				//
				// The smoothing restarts whenever the applied multiplier moves, so after a
				// hot switch from 2x to 4x it is seeded from the first sample at the new
				// mode instead of drifting up over a second of frames from the old value.
				const uint32_t appliedFrames = upscaling.streamline.GetDLSSGAppliedFramesToGenerate();
				if (appliedFrames != measuredPresentMultiplierFrames) {
					measuredPresentMultiplier = 0.0f;
					measuredPresentMultiplierFrames = appliedFrames;
				}
				if (dlssGState.numFramesActuallyPresented > 0) {
					const float sample = static_cast<float>(dlssGState.numFramesActuallyPresented);
					measuredPresentMultiplier = measuredPresentMultiplier > 0.0f ?
					                                measuredPresentMultiplier * 0.95f + sample * 0.05f :
					                                sample;
				}
				if (dlssGPresentationState == DLSSGPresentationState::kMapSuspended &&
					dlssGState.numFramesActuallyPresented > 1 &&
					!dlssGMapUnexpectedGeneratedFramesLogged) {
					logger::warn("[DLSS-G] Streamline presented {} frames while MapMenu generation was disabled", dlssGState.numFramesActuallyPresented);
					dlssGMapUnexpectedGeneratedFramesLogged = true;
				}
			}
		} else if (SUCCEEDED(presentResult) && upscaling.IsDLSSGAvailable() &&
				   upscaling.streamline.GetDLSSGFramesToGenerateMax() == 0) {
			// Not generating and the multi-frame ceiling is still unknown (loading screens,
			// main menu, generation switched off): ask for it here, on the presenting thread and
			// after a real Present, so the multiplier list is complete before gameplay starts.
			// While generating, the query above already carries the ceiling.
			upscaling.streamline.RefreshDLSSGCapabilities();
		}
	}
	ThrowIfFailedDred(d3d12Device.get(), presentResult, "DX12SwapChain::Present (Present)");

	// Wait for D3D12 to finish
	ThrowIfFailedDred(d3d12Device.get(), commandQueue->Signal(d3d12Fence.get(), fenceValue), "DX12SwapChain::Present (queue signal)");
	DX::ThrowIfFailed(d3d11Context->Wait(d3d11Fence.get(), fenceValue));
	// (45m) The next frame's D3D11 work cannot start on the GPU before this value: the pacer follows it.
	Util::LatencyPacer::OnFrameEndSignaled(d3d12Fence.get(), fenceValue);
	fenceValue++;
	CollectRetiredWrapped();  // (46p)

	// Update the frame index
	frameIndex = swapChain->GetCurrentBackBufferIndex();

	float clearColor[4]{ 0, 0, 0, 0 };
	d3d11Context->ClearRenderTargetView(uiBufferWrapped->rtv, clearColor);

	// (batch 43) Per-frame reset and colour-space changes for the next frame.
	HDROutput::AfterPresent();

	// If VSync is disabled, use frame limiter to prevent tearing and optimise pacing
	if (SyncInterval == 0)
		upscaling.FrameLimiter();
	lap.Mark(Util::FrameTrace::Split::PresentPost);

	return S_OK;
}

HRESULT DX12SwapChain::GetDevice(REFIID uuid, void** ppDevice)
{
	if (uuid == __uuidof(ID3D11Device) || uuid == __uuidof(ID3D11Device1) || uuid == __uuidof(ID3D11Device2) || uuid == __uuidof(ID3D11Device3) || uuid == __uuidof(ID3D11Device4) || uuid == __uuidof(ID3D11Device5)) {
		*ppDevice = d3d11Device.get();
		return S_OK;
	}

	return GetNativeSwapChain()->GetDevice(uuid, ppDevice);
}

HANDLE DX12SwapChain::GetFrameLatencyWaitableObject()
{
	return GetNativeSwapChain()->GetFrameLatencyWaitableObject();
}

IDXGISwapChain4* DX12SwapChain::GetNativeSwapChain() const
{
	return nativeSwapChain ? nativeSwapChain.get() : swapChain;
}

float DX12SwapChain::GetFrameTime() const
{
	// Calculate frame time based on swap chain presentation
	static float lastPresentTime = 0.0f;
	static float frameTime = 1.0f / 60.0f;  // Default to 60 fps
	static LARGE_INTEGER frequency = {};
	static LARGE_INTEGER currentTime = {};

	if (frequency.QuadPart == 0) {
		QueryPerformanceFrequency(&frequency);
	}

	QueryPerformanceCounter(&currentTime);
	float time = static_cast<float>(currentTime.QuadPart) / static_cast<float>(frequency.QuadPart);

	if (lastPresentTime > 0.0f) {
		frameTime = time - lastPresentTime;
	}
	lastPresentTime = time;

	return frameTime;
}

WrappedResource::WrappedResource(D3D11_TEXTURE2D_DESC a_texDesc, ID3D11Device5* a_d3d11Device, ID3D12Device* a_d3d12Device)
{
	// Create D3D11 shared texture directly instead of wrapping D3D12 resource
	a_texDesc.MiscFlags |= D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
	DX::ThrowIfFailed(a_d3d11Device->CreateTexture2D(&a_texDesc, nullptr, &resource11));

	// Get shared handle from D3D11 texture to enable D3D12 access
	winrt::com_ptr<IDXGIResource1> dxgiResource;
	DX::ThrowIfFailed(resource11->QueryInterface(IID_PPV_ARGS(dxgiResource.put())));
	HANDLE sharedHandle = nullptr;
	DX::ThrowIfFailed(dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &sharedHandle));

	// Open the shared D3D11 texture as D3D12 resource
	DX::ThrowIfFailed(a_d3d12Device->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(resource.put())));
	CloseHandle(sharedHandle);

	if (a_texDesc.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = a_texDesc.Format;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MostDetailedMip = 0;
		srvDesc.Texture2D.MipLevels = 1;

		DX::ThrowIfFailed(a_d3d11Device->CreateShaderResourceView(resource11, &srvDesc, &srv));
	}

	if (a_texDesc.BindFlags & D3D11_BIND_UNORDERED_ACCESS) {
		if (a_texDesc.ArraySize > 1) {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = a_texDesc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
			uavDesc.Texture2DArray.FirstArraySlice = 0;
			uavDesc.Texture2DArray.ArraySize = a_texDesc.ArraySize;

			DX::ThrowIfFailed(a_d3d11Device->CreateUnorderedAccessView(resource11, &uavDesc, &uav));
		} else {
			D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
			uavDesc.Format = a_texDesc.Format;
			uavDesc.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
			uavDesc.Texture2D.MipSlice = 0;

			DX::ThrowIfFailed(a_d3d11Device->CreateUnorderedAccessView(resource11, &uavDesc, &uav));
		}
	}

	if (a_texDesc.BindFlags & D3D11_BIND_RENDER_TARGET) {
		D3D11_RENDER_TARGET_VIEW_DESC rtvDesc = {};
		rtvDesc.Format = a_texDesc.Format;
		rtvDesc.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
		rtvDesc.Texture2D.MipSlice = 0;
		DX::ThrowIfFailed(a_d3d11Device->CreateRenderTargetView(resource11, &rtvDesc, &rtv));
	}
}

WrappedResource::~WrappedResource()
{
	if (resource11) {
		resource11->Release();
		resource11 = nullptr;
	}
	if (srv) {
		srv->Release();
		srv = nullptr;
	}
	if (uav) {
		uav->Release();
		uav = nullptr;
	}
	if (rtv) {
		rtv->Release();
		rtv = nullptr;
	}
	// resource (winrt::com_ptr) will be automatically released
}

DXGISwapChainProxy::DXGISwapChainProxy(IDXGISwapChain4* a_swapChain)
{
	swapChain = a_swapChain;
}

/****IUknown****/
// (53t) Crash fix: the proxy's vtable is IDXGISwapChain's only (slots 0 - 17). It used to hand itself out for every interface the inner
// chain supports, so a caller asking for IDXGISwapChain1 - 4 (DisplayHDRInfo's IDXGISwapChain3::GetDesc1, slot 18, after a display change)
// called past the end of the vtable. Now the proxy comes back only for the interfaces it implements; any other request gets the inner
// chain's own interface (its QueryInterface result, unchanged: the caller holds a reference on the inner chain) or its failure. No code of
// ours asks the proxy for a higher interface (the D3D12 paths use DX12SwapChain::swapChain / GetNativeSwapChain directly).
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::QueryInterface(REFIID riid, void** ppvObj)
{
	if (!ppvObj)
		return E_POINTER;
	*ppvObj = nullptr;
	const bool proxyInterface = riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) ||
	                            riid == __uuidof(IDXGISwapChain);
	const HRESULT ret = swapChain->QueryInterface(riid, ppvObj);
	if (SUCCEEDED(ret) && *ppvObj && proxyInterface)
		*ppvObj = this;  // the inner chain's reference stands for the proxy's (AddRef / Release forward to the inner chain)
	return ret;
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::AddRef()
{
	return swapChain->AddRef();
}

ULONG STDMETHODCALLTYPE DXGISwapChainProxy::Release()
{
	return swapChain->Release();
}

/****IDXGIObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateData(_In_ REFGUID Name, UINT DataSize, _In_reads_bytes_(DataSize) const void* pData)
{
	return globals::features::upscaling.dx12SwapChain.GetNativeSwapChain()->SetPrivateData(Name, DataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetPrivateDataInterface(_In_ REFGUID Name, _In_opt_ const IUnknown* pUnknown)
{
	return globals::features::upscaling.dx12SwapChain.GetNativeSwapChain()->SetPrivateDataInterface(Name, pUnknown);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetPrivateData(_In_ REFGUID Name, _Inout_ UINT* pDataSize, _Out_writes_bytes_(*pDataSize) void* pData)
{
	return globals::features::upscaling.dx12SwapChain.GetNativeSwapChain()->GetPrivateData(Name, pDataSize, pData);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetParent(_In_ REFIID riid, _COM_Outptr_ void** ppParent)
{
	return globals::features::upscaling.dx12SwapChain.GetNativeSwapChain()->GetParent(riid, ppParent);
}

/****IDXGIDeviceSubObject****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDevice(_In_ REFIID riid, _COM_Outptr_ void** ppDevice)
{
	return globals::features::upscaling.dx12SwapChain.GetDevice(riid, ppDevice);
}

/****IDXGISwapChain****/
HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::Present(UINT SyncInterval, UINT Flags)
{
	return globals::features::upscaling.dx12SwapChain.Present(SyncInterval, Flags);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetBuffer(UINT, _In_ REFIID, _COM_Outptr_ void** ppSurface)
{
	return globals::features::upscaling.dx12SwapChain.GetBuffer(ppSurface);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::SetFullscreenState(BOOL Fullscreen, _In_opt_ IDXGIOutput* pTarget)
{
	return swapChain->SetFullscreenState(Fullscreen, pTarget);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFullscreenState(_Out_opt_ BOOL* pFullscreen, _COM_Outptr_opt_result_maybenull_ IDXGIOutput** ppTarget)
{
	return globals::features::upscaling.dx12SwapChain.GetNativeSwapChain()->GetFullscreenState(pFullscreen, ppTarget);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetDesc(_Out_ DXGI_SWAP_CHAIN_DESC* pDesc)
{
	return swapChain->GetDesc(pDesc);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeBuffers(UINT BufferCount, UINT Width, UINT Height, DXGI_FORMAT NewFormat, UINT SwapChainFlags)
{
	return swapChain->ResizeBuffers(BufferCount, Width, Height, NewFormat, SwapChainFlags);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::ResizeTarget(_In_ const DXGI_MODE_DESC* pNewTargetParameters)
{
	return globals::features::upscaling.dx12SwapChain.GetNativeSwapChain()->ResizeTarget(pNewTargetParameters);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetContainingOutput(_COM_Outptr_ IDXGIOutput** ppOutput)
{
	return globals::features::upscaling.dx12SwapChain.GetNativeSwapChain()->GetContainingOutput(ppOutput);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetFrameStatistics(_Out_ DXGI_FRAME_STATISTICS* pStats)
{
	return globals::features::upscaling.dx12SwapChain.GetNativeSwapChain()->GetFrameStatistics(pStats);
}

HRESULT STDMETHODCALLTYPE DXGISwapChainProxy::GetLastPresentCount(_Out_ UINT* pLastPresentCount)
{
	return globals::features::upscaling.dx12SwapChain.GetNativeSwapChain()->GetLastPresentCount(pLastPresentCount);
}

void DX12SwapChain::SetUIBuffer()
{
	auto& upscaling = globals::features::upscaling;

	// (batch 43) Native HDR: the scene goes into the back buffer here (HDR10 or SDR).
	HDROutput::OnUIStartBeforeHUDLess();

	if (upscaling.IsDLSSGBackend()) {
		dlssGHUDLessFrameIndex = UINT32_MAX;
		auto* ui = globals::game::ui;
		const bool mapMenuOpen = ui->IsMenuOpen(RE::MapMenu::MENU_NAME);
		const bool mapRenderingContext = upscaling.IsDLSSGMapRenderingContext();
		// This is the gate that actually decides whether a paused frame can generate. Without
		// the HUD-less snapshot below, dlssGHUDLessFrameIndex stays at UINT32_MAX and
		// UpdateDLSSGPresentationState holds generation waiting for a resource that is never
		// produced -- which is why relaxing only the Present gate changed nothing.
		const bool sceneSupportsFrameGeneration = mapRenderingContext ||
			((!ui->GameIsPaused() || upscaling.IsFrameGenerationAllowedWhilePaused()) && !mapMenuOpen);
		if (sceneSupportsFrameGeneration &&
			upscaling.IsFrameGenerationRequestedNow() &&
			upscaling.IsDLSSGAvailable()) {
			// Capture the scene immediately before UI rendering. Keep the game
			// framebuffer bound so FinalColor remains scene plus UI.
			// (batch 43) With HDR output on, the HUD-less image is the HDR10-encoded scene, written
			// straight from the fp16 scene in the same encoding as FinalColor.
			if (!HDROutput::WriteHUDLess(uiBufferWrapped.get()))
				d3d11Context->CopyResource(uiBufferWrapped->resource11, swapChainBufferWrapped->resource11);
			dlssGHUDLessFrameIndex = upscaling.streamline.GetLatchedFrameTokenIndex();
		}
		HDROutput::OnUIStartAfterHUDLess();
		return;
	}

	if (globals::game::ui->GameIsPaused())
		return;

	auto& data = globals::game::renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGET::kFRAMEBUFFER];
	data.RTV = uiBufferWrapped->rtv;
	d3d11Context->OMSetRenderTargets(1, &data.RTV, nullptr);
}

void DX12SwapChain::RequestDLSSGResume(const char* a_reason)
{
	if (dlssGPresentationState != DLSSGPresentationState::kGameplay)
		return;  // already suspended or warming up (map, resume): that path re-syncs anyway
	dlssGPresentationState = DLSSGPresentationState::kResumePending;
	dlssGResumeWarmupFrameIndex = UINT32_MAX;
	logger::info("[DLSS-G] {}: generation off for one aligned frame before resuming", a_reason);
}

void DX12SwapChain::MarkDLSSGSceneResourcesReady(uint32_t a_frameIndex)
{
	auto& upscaling = globals::features::upscaling;
	const bool unsupportedMapFrame = globals::game::ui->IsMenuOpen(RE::MapMenu::MENU_NAME) &&
		!upscaling.IsDLSSGMapRenderingContext();
	dlssGSceneResourcesFrameIndex = unsupportedMapFrame ? UINT32_MAX : a_frameIndex;
}

bool DX12SwapChain::DLSSGResourcesReadyForFrame(uint32_t a_frameIndex) const
{
	return a_frameIndex != UINT32_MAX &&
	       dlssGInputExtentFrameIndex == a_frameIndex &&
	       dlssGSceneResourcesFrameIndex == a_frameIndex &&
	       dlssGHUDLessFrameIndex == a_frameIndex;
}

bool DX12SwapChain::UpdateDLSSGPresentationState(bool a_frameGenerationRequested, bool a_mapMenuOpen, bool a_mapRenderingContext)
{
	auto& streamline = globals::features::upscaling.streamline;
	bool holdEnded = false;  // (52g)
	auto resourcesReadyForFrame = [&](uint32_t a_frameIndex) {
		if (DLSSGResourcesReadyForFrame(a_frameIndex)) {
			if (dlssGWaitingForResources) {
				logger::info("[DLSS-G] Token {} has aligned extent, scene, and HUD-less resources; frame generation may resume", a_frameIndex);
				dlssGWaitingForResources = false;
				holdEnded = true;
			}
			return true;
		}

		if (!dlssGWaitingForResources) {
			logger::info("[DLSS-G] Holding frame generation at token {} until extent={}, scene={}, and HUD-less={} resources align",
				a_frameIndex,
				dlssGInputExtentFrameIndex,
				dlssGSceneResourcesFrameIndex,
				dlssGHUDLessFrameIndex);
			dlssGWaitingForResources = true;
		}
		return false;
	};

	if (a_mapMenuOpen && a_mapRenderingContext) {
		if (dlssGPresentationState != DLSSGPresentationState::kMapWarmup &&
			dlssGPresentationState != DLSSGPresentationState::kMapGenerating) {
			dlssGPresentationState = DLSSGPresentationState::kMapWarmup;
			dlssGResumeWarmupFrameIndex = streamline.GetLatchedFrameTokenIndex();
			logger::info("[DLSS-G] MapMenu DLSS SR reset frame {} captured; retaining resources while generation remains off for this Present", dlssGResumeWarmupFrameIndex);
			return false;
		}

		if (!a_frameGenerationRequested)
			return false;

		const uint32_t tokenFrameIndex = streamline.GetLatchedFrameTokenIndex();
		if (!resourcesReadyForFrame(tokenFrameIndex))
			return false;

		if (dlssGPresentationState == DLSSGPresentationState::kMapWarmup) {
			if (tokenFrameIndex == dlssGResumeWarmupFrameIndex)
				return false;

			dlssGPresentationState = DLSSGPresentationState::kMapGenerating;
			dlssGResumeWarmupFrameIndex = UINT32_MAX;
			logger::info("[DLSS-G] Resuming MapMenu frame generation at aligned token {}", tokenFrameIndex);
			return true;
		}

		return true;
	}

	if (a_mapMenuOpen) {
		if (dlssGPresentationState != DLSSGPresentationState::kMapSuspended) {
			logger::info("[DLSS-G] Suspending frame generation for MapMenu at token {}", streamline.GetLatchedFrameTokenIndex());
			dlssGPresentationState = DLSSGPresentationState::kMapSuspended;
			dlssGResumeWarmupFrameIndex = UINT32_MAX;
			dlssGMapUnexpectedGeneratedFramesLogged = false;
		}
		return false;
	}

	if (dlssGPresentationState == DLSSGPresentationState::kMapSuspended ||
		dlssGPresentationState == DLSSGPresentationState::kMapWarmup ||
		dlssGPresentationState == DLSSGPresentationState::kMapGenerating) {
		dlssGPresentationState = DLSSGPresentationState::kResumePending;
		dlssGResumeWarmupFrameIndex = UINT32_MAX;
		logger::info("[DLSS-G] MapMenu closed; waiting for aligned world-frame resources before resuming");
	}

	if (!a_frameGenerationRequested) {
		dlssGWaitingForResources = false;
		return false;
	}

	const uint32_t tokenFrameIndex = streamline.GetLatchedFrameTokenIndex();
	if (!resourcesReadyForFrame(tokenFrameIndex))
		return false;

	// (52g; always on since 53a) Temporal reset on camera cuts: generation resuming after a hold (a menu, a missing HUD-less frame) would
	// interpolate from the frame before the hold. This Present stays without generation (the map-close warm-up path) and the reset goes into
	// the next frame's constants, the first one generated from again.
	if (holdEnded && dlssGPresentationState == DLSSGPresentationState::kGameplay) {
		Util::ViewHistory::NoteEvent(Util::ViewHistory::kFgResume, "frame generation resumes after a hold");  // (stage C) + Streamline's own request
		dlssGPresentationState = DLSSGPresentationState::kResumePending;
		dlssGResumeWarmupFrameIndex = tokenFrameIndex;
		return false;
	}

	if (dlssGPresentationState == DLSSGPresentationState::kResumePending) {
		if (dlssGResumeWarmupFrameIndex == UINT32_MAX) {
			dlssGResumeWarmupFrameIndex = tokenFrameIndex;
			logger::info("[DLSS-G] Captured warm-up world frame {}; keeping generation disabled for this Present", tokenFrameIndex);
			return false;
		}

		if (tokenFrameIndex == dlssGResumeWarmupFrameIndex)
			return false;

		dlssGPresentationState = DLSSGPresentationState::kGameplay;
		dlssGResumeWarmupFrameIndex = UINT32_MAX;
		logger::info("[DLSS-G] Resuming frame generation on aligned world frame {}", tokenFrameIndex);
	}

	return true;
}

void DX12SwapChain::SetDLSSGInputExtent(uint32_t a_width, uint32_t a_height, uint32_t a_frameIndex)
{
	const auto inputWidth = std::max(1u, a_width);
	const auto inputHeight = std::max(1u, a_height);
	if (dlssGInputWidth != inputWidth || dlssGInputHeight != inputHeight) {
		logger::info("[DLSS-G] Input extent changed from {}x{} to {}x{} at token {}",
			dlssGInputWidth,
			dlssGInputHeight,
			inputWidth,
			inputHeight,
			a_frameIndex);
	}
	dlssGInputWidth = inputWidth;
	dlssGInputHeight = inputHeight;
	dlssGInputExtentFrameIndex = a_frameIndex;
}

uint32_t DX12SwapChain::GetDLSSGInputWidth() const
{
	return dlssGInputWidth != 0 ? dlssGInputWidth : swapChainDesc.Width;
}

uint32_t DX12SwapChain::GetDLSSGInputHeight() const
{
	return dlssGInputHeight != 0 ? dlssGInputHeight : swapChainDesc.Height;
}

bool DX12SwapChain::HasValidDLSSGInputExtent() const
{
	return dlssGInputWidth != 0 && dlssGInputHeight != 0 && dlssGInputExtentFrameIndex != UINT32_MAX;
}

void DX12SwapChain::CreateSharedResources()
{
	dlssGInputWidth = 0;
	dlssGInputHeight = 0;
	dlssGInputExtentFrameIndex = UINT32_MAX;
	dlssGSceneResourcesFrameIndex = UINT32_MAX;
	dlssGHUDLessFrameIndex = UINT32_MAX;
	dlssGWaitingForResources = false;

	auto renderer = globals::game::renderer;

	// Create depth buffer
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC texDesc{};
	main.texture->GetDesc(&texDesc);
	sharedMainDesc = texDesc;  // (46p)
	inputColorBufferShared12 = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
	Util::Dred::Name(inputColorBufferShared12->resource.get(), "CS Upscaling shared inputColorBufferShared12");  // (53af) E.
	outputColorBufferShared12 = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
	Util::Dred::Name(outputColorBufferShared12->resource.get(), "CS Upscaling shared outputColorBufferShared12");  // (53af) E.

	texDesc.Format = DXGI_FORMAT_R32_FLOAT;
	depthBufferShared12 = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
	Util::Dred::Name(depthBufferShared12->resource.get(), "CS Upscaling shared depthBufferShared12");  // (53af) E.

	texDesc.Format = DXGI_FORMAT_R8_UNORM;
	reactiveMaskShared12 = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
	Util::Dred::Name(reactiveMaskShared12->resource.get(), "CS Upscaling shared reactiveMaskShared12");  // (53af) E.
	transparencyCompositionMaskShared12 = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
	Util::Dred::Name(transparencyCompositionMaskShared12->resource.get(), "CS Upscaling shared transparencyCompositionMaskShared12");  // (53af) E.

	// (46p) The Ray Reconstruction-only six: here as before when wanted (DLSS RR on), else none.
	packedNormalShared12.reset();  // (46p) the old size's go first; a failed creation leaves none (logged once)
	colorBeforeTransparencySnapshot.reset();
	specHitDistanceShared12.reset();
	sssGuide.reset();
	albedoShared12.reset();
	reflectanceShared12.reset();
	if (rrResourcesWanted) {
		rrCreateFailed = false;
		CreateRRResources();
	} else {
		packedNormalShared12.reset();
		colorBeforeTransparencySnapshot.reset();
		specHitDistanceShared12.reset();
		sssGuide.reset();
		albedoShared12.reset();
		reflectanceShared12.reset();
	}

	// Create motion vector buffer
	auto& motionVector = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMOTION_VECTOR];
	motionVector.texture->GetDesc(&texDesc);
	motionVectorBufferShared12 = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
	Util::Dred::Name(motionVectorBufferShared12->resource.get(), "CS Upscaling shared motionVectorBufferShared12");  // (53af) E.
	if (globals::features::upscaling.IsDLSSGBackend()) {
		motionVectorFrameGenerationShared12 = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
		Util::Dred::Name(motionVectorFrameGenerationShared12->resource.get(), "CS Upscaling shared motionVectorFrameGenerationShared12");  // (53af) E.
		logger::info("[DLSS-G] Created an isolated original motion-vector buffer; DLSS SR keeps its existing depth-aware motion-vector path");
	} else {
		// (batch 16, item 3) Explicit, because this is the one resource here that is
		// conditional: without the reset, switching off the DLSS-G backend and re-entering
		// this function would leave the previous frame-generation motion-vector buffer
		// resident with nothing left that reads it. Every other member above is unconditional
		// and so is freed by its own reassignment.
		motionVectorFrameGenerationShared12.reset();
	}
}

bool DX12SwapChain::CreateRRResources()
{
	// (46p) Same descriptions as before 46p (kMAIN's, then the formats below). All six or none: built into locals, assigned
	// only when every one succeeded (RRResourcesPresent checks all six).
	std::unique_ptr<WrappedResource> packedNormal, snapshot, specHit, guide, albedo, reflectance;
	try {
		D3D11_TEXTURE2D_DESC texDesc = sharedMainDesc;
		packedNormal = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
		Util::Dred::Name(packedNormal->resource.get(), "CS Upscaling shared packedNormal");  // (53af) E.
		snapshot = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
		Util::Dred::Name(snapshot->resource.get(), "CS Upscaling shared snapshot");  // (53af) E.
		texDesc.Format = DXGI_FORMAT_R32_FLOAT;
		specHit = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
		Util::Dred::Name(specHit->resource.get(), "CS Upscaling shared specHit");  // (53af) E.
		texDesc.Format = DXGI_FORMAT_R16_FLOAT;
		guide = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
		Util::Dred::Name(guide->resource.get(), "CS Upscaling shared guide");  // (53af) E.
		texDesc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
		albedo = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
		Util::Dred::Name(albedo->resource.get(), "CS Upscaling shared albedo");  // (53af) E.
		texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		reflectance = std::make_unique<WrappedResource>(texDesc, d3d11Device.get(), d3d12Device.get());
		Util::Dred::Name(reflectance->resource.get(), "CS Upscaling shared reflectance");  // (53af) E.
	} catch (const std::exception& e) {
		if (!rrCreateFailed)
			logger::error("[Upscaling] (46p) Ray Reconstruction interop textures could not be created ({}); tried again when RR is switched", e.what());
		rrCreateFailed = true;
		return false;
	}
	packedNormalShared12 = std::move(packedNormal);
	colorBeforeTransparencySnapshot = std::move(snapshot);
	specHitDistanceShared12 = std::move(specHit);
	sssGuide = std::move(guide);
	albedoShared12 = std::move(albedo);
	reflectanceShared12 = std::move(reflectance);
	rrCreateFailed = false;
	return true;
}

bool DX12SwapChain::RRResourcesPresent() const
{
	return packedNormalShared12 && colorBeforeTransparencySnapshot && specHitDistanceShared12 && sssGuide && albedoShared12 && reflectanceShared12;
}

void DX12SwapChain::SetRRResourcesWanted(bool a_wanted)
{
	const bool changed = a_wanted != rrResourcesWanted;
	rrResourcesWanted = a_wanted;
	if (changed)
		rrCreateFailed = false;  // a failed creation is tried again only after RR is switched
	if (sharedMainDesc.Width == 0 || !d3d11Device || !d3d12Device)
		return;  // CreateSharedResources follows the wish
	const bool any = packedNormalShared12 || colorBeforeTransparencySnapshot || specHitDistanceShared12 || sssGuide || albedoShared12 || reflectanceShared12;
	if (a_wanted && !RRResourcesPresent() && !rrCreateFailed) {
		if (CreateRRResources())
			logger::info("[Upscaling] (46p) Ray Reconstruction interop textures created");
	} else if (!a_wanted && any) {
		// Earlier frames' RR evaluations may still read them on the D3D12 queue: kept until the interop fence passes a value
		// signalled after this frame's work (the next frame's first signal at the latest).
		const UINT64 fence = fenceValue + 4;
		for (auto* member : { &packedNormalShared12, &colorBeforeTransparencySnapshot, &specHitDistanceShared12, &sssGuide, &albedoShared12, &reflectanceShared12 })
			if (*member)
				retiredWrapped.push_back(RetiredWrapped{ std::move(*member), fence });
		logger::info("[Upscaling] (46p) Ray Reconstruction off: its interop textures go once the GPU is done with them");
	} else if (changed) {
		logger::debug("[Upscaling] (46p) RR interop textures wanted: {}", a_wanted);
	}
}

void DX12SwapChain::CollectRetiredWrapped()
{
	if (retiredWrapped.empty() || !d3d12Fence)
		return;
	const UINT64 completed = d3d12Fence->GetCompletedValue();
	std::erase_if(retiredWrapped, [completed](const RetiredWrapped& a_entry) { return completed != UINT64_MAX && a_entry.fence <= completed; });
}
