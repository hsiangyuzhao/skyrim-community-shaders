#pragma once

// (53af) E. Crash Diagnostics (DRED): Device Removed Extended Data on the process's one D3D12 device (shared by Ray Tracing, the DLSS-G /
// Streamline swap chain and neural rendering). Microsoft, "Use DRED to diagnose GPU faults" (D3D12 docs): the settings interface is set
// before the device is created (auto-breadcrumbs, page-fault reporting, breadcrumb context strings, all FORCED_ON); after a removal the
// breadcrumbs (last completed GPU op per command list) and the page fault (faulting GPU VA, live / recently freed allocations by debug name)
// are read from ID3D12DeviceRemovedExtendedData1. The D3D12 debug layer is NOT enabled. Behaviour does not change.

#include <d3d12.h>
#include <string_view>

namespace Util::Dred
{
	/// Before the first D3D12CreateDevice of the process (every creation site calls it; the first call does the work, once). Reads the
	/// Ray Tracing setting "CrashDiagnostics" from SettingsUser.json directly (feature settings are not loaded yet at swap-chain creation);
	/// default off. Logs once whether DRED was enabled.
	void EnableBeforeDeviceCreation();

	/// True when EnableBeforeDeviceCreation turned DRED on.
	bool Enabled();

	/// After a device removal was noticed (a_where: who noticed): logs the removal reason, the DRED breadcrumbs and page-fault data once per
	/// process, then flushes the log. Safe to call from every detection site; later calls return at once.
	void ReportDeviceRemoved(ID3D12Device* a_device, std::string_view a_where);

	/// SetName with a narrow string (no-op for null objects).
	void Name(ID3D12Object* a_object, std::string_view a_name);
}
