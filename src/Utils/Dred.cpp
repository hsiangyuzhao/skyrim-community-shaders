#include "Dred.h"

#include "Utils/FileSystem.h"

#include <atomic>
#include <fstream>
#include <mutex>
#include <wrl/client.h>

namespace Util::Dred
{
	namespace
	{
		std::once_flag g_enableOnce;
		std::atomic<bool> g_enabled{ false };
		std::atomic<bool> g_reported{ false };

		/// The Ray Tracing setting "CrashDiagnostics" as SettingsUser.json holds it (false when missing or unreadable: default off).
		bool SettingOn()
		{
			try {
				const std::filesystem::path path = Util::PathHelpers::GetSettingsUserPath();
				std::ifstream file(path);
				if (!file.is_open())
					return false;
				const json j = json::parse(file, nullptr, false, true);
				if (j.is_discarded() || !j.is_object())
					return false;
				const auto feature = j.find("Ray Tracing");
				if (feature == j.end() || !feature->is_object())
					return false;
				const auto value = feature->find("CrashDiagnostics");
				if (value == feature->end() || !value->is_boolean())
					return false;
				return value->get<bool>();
			} catch (...) {
				return false;
			}
		}

		std::string Narrow(const wchar_t* a_w, const char* a_a)
		{
			if (a_w && a_w[0]) {
				const int n = WideCharToMultiByte(CP_UTF8, 0, a_w, -1, nullptr, 0, nullptr, nullptr);
				if (n > 1) {
					std::string s(static_cast<std::size_t>(n - 1), '\0');
					WideCharToMultiByte(CP_UTF8, 0, a_w, -1, s.data(), n, nullptr, nullptr);
					return s;
				}
			}
			return (a_a && a_a[0]) ? std::string(a_a) : std::string("(unnamed)");
		}

		const char* OpName(D3D12_AUTO_BREADCRUMB_OP a_op)
		{
			static constexpr const char* kNames[] = { "SetMarker", "BeginEvent", "EndEvent", "DrawInstanced", "DrawIndexedInstanced",
				"ExecuteIndirect", "Dispatch", "CopyBufferRegion", "CopyTextureRegion", "CopyResource", "CopyTiles", "ResolveSubresource",
				"ClearRenderTargetView", "ClearUnorderedAccessView", "ClearDepthStencilView", "ResourceBarrier", "ExecuteBundle", "Present",
				"ResolveQueryData", "BeginSubmission", "EndSubmission", "DecodeFrame", "ProcessFrames", "AtomicCopyBufferUint",
				"AtomicCopyBufferUint64", "ResolveSubresourceRegion", "WriteBufferImmediate", "DecodeFrame1", "SetProtectedResourceSession",
				"DecodeFrame2", "ProcessFrames1", "BuildRaytracingAccelerationStructure", "EmitRaytracingAccelerationStructurePostbuildInfo",
				"CopyRaytracingAccelerationStructure", "DispatchRays", "InitializeMetaCommand", "ExecuteMetaCommand", "EstimateMotion",
				"ResolveMotionVectorHeap", "SetPipelineState1", "InitializeExtensionCommand", "ExecuteExtensionCommand", "DispatchMesh",
				"EncodeFrame", "ResolveEncoderOutputMetadata", "Barrier", "BeginCommandList", "DispatchGraph", "SetProgram" };
			const auto i = static_cast<std::size_t>(a_op);
			return i < std::size(kNames) ? kNames[i] : "(op)";
		}

		const char* AllocationName(D3D12_DRED_ALLOCATION_TYPE a_type)
		{
			switch (a_type) {
			case D3D12_DRED_ALLOCATION_TYPE_COMMAND_QUEUE:
				return "command queue";
			case D3D12_DRED_ALLOCATION_TYPE_COMMAND_ALLOCATOR:
				return "command allocator";
			case D3D12_DRED_ALLOCATION_TYPE_PIPELINE_STATE:
				return "pipeline state";
			case D3D12_DRED_ALLOCATION_TYPE_COMMAND_LIST:
				return "command list";
			case D3D12_DRED_ALLOCATION_TYPE_FENCE:
				return "fence";
			case D3D12_DRED_ALLOCATION_TYPE_DESCRIPTOR_HEAP:
				return "descriptor heap";
			case D3D12_DRED_ALLOCATION_TYPE_HEAP:
				return "heap";
			case D3D12_DRED_ALLOCATION_TYPE_QUERY_HEAP:
				return "query heap";
			case D3D12_DRED_ALLOCATION_TYPE_COMMAND_SIGNATURE:
				return "command signature";
			case D3D12_DRED_ALLOCATION_TYPE_RESOURCE:
				return "resource";
			case D3D12_DRED_ALLOCATION_TYPE_STATE_OBJECT:
				return "state object";
			default:
				return "other";
			}
		}

		void LogAllocations(const char* a_title, const D3D12_DRED_ALLOCATION_NODE1* a_node)
		{
			std::uint32_t n = 0;
			for (; a_node && n < 64; a_node = a_node->pNext, ++n)
				logger::critical("[DRED]   {} #{}: '{}' ({}, type {})", a_title, n, Narrow(a_node->ObjectNameW, a_node->ObjectNameA), AllocationName(a_node->AllocationType),
					static_cast<std::uint32_t>(a_node->AllocationType));
			if (n == 0)
				logger::critical("[DRED]   {}: none", a_title);
			else if (a_node)
				logger::critical("[DRED]   {}: more not listed", a_title);
		}
	}

	void EnableBeforeDeviceCreation()
	{
		std::call_once(g_enableOnce, [] {
			if (!SettingOn()) {
				logger::info("[DRED] Crash Diagnostics (DRED) is off (Ray Tracing > Diagnostics); D3D12 device removals are reported without breadcrumbs");
				return;
			}
			Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings1> settings1;
			HRESULT hr = D3D12GetDebugInterface(IID_PPV_ARGS(&settings1));
			if (SUCCEEDED(hr) && settings1) {
				settings1->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
				settings1->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
				settings1->SetBreadcrumbContextEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
				g_enabled = true;
				logger::info("[DRED] Crash Diagnostics (DRED) enabled: auto-breadcrumbs, page-fault reporting and breadcrumb contexts (the D3D12 debug layer stays off)");
				return;
			}
			Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedDataSettings> settings;
			hr = D3D12GetDebugInterface(IID_PPV_ARGS(&settings));
			if (SUCCEEDED(hr) && settings) {
				settings->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
				settings->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON);
				g_enabled = true;
				logger::info("[DRED] Crash Diagnostics (DRED) enabled: auto-breadcrumbs and page-fault reporting (DRED 1.1: no breadcrumb contexts on this system)");
				return;
			}
			logger::warn("[DRED] Crash Diagnostics (DRED) could not be enabled (D3D12GetDebugInterface 0x{:08X})", static_cast<std::uint32_t>(hr));
		});
	}

	bool Enabled()
	{
		return g_enabled.load();
	}

	void Name(ID3D12Object* a_object, std::string_view a_name)
	{
		if (!g_enabled.load() || !a_object || a_name.empty())  // off: no object names either (zero DRED-related calls)
			return;
		const int n = MultiByteToWideChar(CP_UTF8, 0, a_name.data(), static_cast<int>(a_name.size()), nullptr, 0);
		if (n <= 0)
			return;
		std::wstring w(static_cast<std::size_t>(n), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, a_name.data(), static_cast<int>(a_name.size()), w.data(), n);
		a_object->SetName(w.c_str());
	}

	void ReportDeviceRemoved(ID3D12Device* a_device, std::string_view a_where)
	{
		if (!a_device || g_reported.exchange(true))
			return;
		const HRESULT reason = a_device->GetDeviceRemovedReason();
		logger::critical("[DRED] D3D12 device removed (noticed by {}): GetDeviceRemovedReason 0x{:08X}", a_where, static_cast<std::uint32_t>(reason));
		Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData1> dred;
		if (!g_enabled.load() || FAILED(a_device->QueryInterface(IID_PPV_ARGS(&dred))) || !dred) {
			logger::critical("[DRED] No DRED data ({})", g_enabled.load() ? "ID3D12DeviceRemovedExtendedData1 unavailable" : "Crash Diagnostics (DRED) was off at device creation");
			spdlog::default_logger()->flush();
			return;
		}
		// Breadcrumbs: per command list the ops recorded and the GPU's last completed one. A list stopped mid-way (completed < count) is where
		// the GPU was when it faulted; finished and never-started lists get one summary line each.
		D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT1 crumbs{};
		HRESULT hr = dred->GetAutoBreadcrumbsOutput1(&crumbs);
		if (FAILED(hr)) {
			logger::critical("[DRED] GetAutoBreadcrumbsOutput1 failed (0x{:08X})", static_cast<std::uint32_t>(hr));
		} else {
			std::uint32_t lists = 0;
			for (const D3D12_AUTO_BREADCRUMB_NODE1* node = crumbs.pHeadAutoBreadcrumbNode; node && lists < 256; node = node->pNext, ++lists) {
				const std::uint32_t count = node->BreadcrumbCount;
				const std::uint32_t done = node->pLastBreadcrumbValue ? *node->pLastBreadcrumbValue : 0u;
				const std::string queue = Narrow(node->pCommandQueueDebugNameW, node->pCommandQueueDebugNameA);
				const std::string list = Narrow(node->pCommandListDebugNameW, node->pCommandListDebugNameA);
				const char* state = done >= count ? "finished" : (done == 0 ? "not started" : "STOPPED MID-WAY");
				logger::critical("[DRED] list '{}' on queue '{}': {} of {} ops completed ({})", list, queue, done, count, state);
				if (done >= count || !node->pCommandHistory)
					continue;
				const std::uint32_t first = done >= 4u ? done - 4u : 0u;
				const std::uint32_t last = std::min(count, done + 6u);  // the history ring keeps the last 65536 ops (LastOpIndex = (count - 1) % 65536)
				for (std::uint32_t i = first; i < last; ++i) {
					std::string context;
					for (UINT c = 0; c < node->BreadcrumbContextsCount && node->pBreadcrumbContexts; ++c)
						if (node->pBreadcrumbContexts[c].BreadcrumbIndex == i && node->pBreadcrumbContexts[c].pContextString)
							context = Narrow(node->pBreadcrumbContexts[c].pContextString, nullptr);
					logger::critical("[DRED]     op {}{}: {}{}{}", i, i == done ? " <- the GPU stopped here (first op not completed)" : (i < done ? " (done)" : ""),
						OpName(node->pCommandHistory[i % 65536u]), context.empty() ? "" : " | context: ", context);
				}
			}
			if (lists == 0)
				logger::critical("[DRED] no breadcrumb nodes");
		}
		D3D12_DRED_PAGE_FAULT_OUTPUT1 fault{};
		hr = dred->GetPageFaultAllocationOutput1(&fault);
		if (FAILED(hr)) {
			logger::critical("[DRED] GetPageFaultAllocationOutput1 failed (0x{:08X})", static_cast<std::uint32_t>(hr));
		} else {
			logger::critical("[DRED] page fault GPU VA 0x{:016X}{}", static_cast<std::uint64_t>(fault.PageFaultVA), fault.PageFaultVA == 0 ? " (none reported)" : "");
			LogAllocations("live allocation at that address", fault.pHeadExistingAllocationNode);
			LogAllocations("recently freed allocation at that address", fault.pHeadRecentFreedAllocationNode);
		}
		spdlog::default_logger()->flush();
	}
}
