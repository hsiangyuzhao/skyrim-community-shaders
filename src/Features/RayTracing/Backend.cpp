#include "Backend.h"

#include "Utils/D3D.h"
#include "Utils/Dred.h"  // (53af) E.
#include "SheetPairing.h"  // (fix54m F2) PairWorldSheets
#include "WorldSurfaceLayout.h"  // (fix54m F4) BuildBlock

#include <algorithm>
#include <bit>
#include <cstring>

#include <dxgi1_4.h>
#include <fstream>  // (50b) the point trace's blue noise
#include <iterator>
#include <span>  // (54r F4)

// Generated at build time from Shaders/TraceShadowsCS.hlsl by the Windows SDK's dxc (CMakeLists.txt).
#include "RayTracing/TraceShadowsCS.dxil.h"
// (45h) The same shader with RT_ALPHA: non-opaque (alpha-tested) triangles are tested against their cut-out.
#include "RayTracing/TraceShadowsAlphaCS.dxil.h"
// (45i) With RT_CHARACTERS (and RT_ALPHA): skinned characters traced by a second, character-only ray.
#include "RayTracing/TraceShadowsCharAlphaCS.dxil.h"
#include "RayTracing/TraceShadowsCharCS.dxil.h"
// (46b) Point-light shadows (TracePointLightsCS).
#include "RayTracing/TracePointLightsCS.dxil.h"
// (46c) The same with RT_ALPHA: alpha-tested instances (Window Shadows Ultimate's window masks) tested against their cut-out.
#include "RayTracing/TracePointLightsAlphaCS.dxil.h"
#include "RayTracing/TracePointLightsNearSkipAlphaCS.dxil.h"  // (50i)
#include "RayTracing/TracePointLightsNearSkipCS.dxil.h"       // (50i)
#include "RayTracing/TracePointLightsDebugAlphaCS.dxil.h"     // (53z)
#include "RayTracing/TracePointLightsDebugCS.dxil.h"          // (53z)
#include "RayTracing/TraceShadowsDebugAlphaCS.dxil.h"         // (53z)
#include "RayTracing/TraceShadowsDebugCS.dxil.h"              // (53z)
#include "RayTracing/TraceShadowsDebugCharAlphaCS.dxil.h"     // (53z)
#include "RayTracing/TraceShadowsDebugCharCS.dxil.h"          // (53z)
// (53aj) Hair: Own Shadow Rays (TraceHairCS, RT_ALPHA).
#include "RayTracing/TraceHairCS.dxil.h"
#include "RayTracing/TraceHairRulesCS.dxil.h"  // (A2) the hair pass's new-rules twin
// (46f) RTAO (TraceAOCS) and its alpha-tested variant.
#include "RayTracing/TraceAOAlphaCS.dxil.h"
#include "RayTracing/TraceAOCS.dxil.h"
// (48a) RT reflections step 1 (TraceReflectCS) and its alpha-tested variant.
#include "RayTracing/TraceReflectAlphaCS.dxil.h"
#include "RayTracing/TraceReflectCS.dxil.h"
#include "RayTracing/TraceReflectMatAlphaCS.dxil.h"  // (48f)
#include "RayTracing/TraceReflectMatCS.dxil.h"
// (49b) RT fog: sun / point-light passes, each with its alpha-tested variant.
#include "RayTracing/TraceFogLightsAlphaCS.dxil.h"
#include "RayTracing/TraceFogLightsCS.dxil.h"
#include "RayTracing/TraceFogSunAlphaCS.dxil.h"
#include "RayTracing/TraceFogSunCS.dxil.h"
#include "RayTracing/TraceFogWaterAlphaCS.dxil.h"
#include "RayTracing/TraceFogWaterCS.dxil.h"
// (S3.1a C5) Count Unanswered Lights: the count variants (RT_COUNT_UNANSWERED).
#include "RayTracing/TraceHairCountCS.dxil.h"
#include "RayTracing/TracePointLightsAlphaCountCS.dxil.h"
#include "RayTracing/TracePointLightsCountCS.dxil.h"
#include "RayTracing/TracePointLightsNearSkipAlphaCountCS.dxil.h"
#include "RayTracing/TracePointLightsNearSkipCountCS.dxil.h"
#include "RayTracing/TraceReflectMatAlphaCountCS.dxil.h"
#include "RayTracing/TraceReflectMatAlphaRulesCountCS.dxil.h"
#include "RayTracing/TraceReflectMatCountCS.dxil.h"
#include "RayTracing/TraceReflectMatRulesCountCS.dxil.h"
// (R1 / R2) The reflection kernel's new-rules twins (RT_NEW_RULES).
#include "RayTracing/TraceReflectAlphaRulesCS.dxil.h"
#include "RayTracing/TraceReflectMatAlphaRulesCS.dxil.h"
#include "RayTracing/TraceReflectMatRulesCS.dxil.h"
#include "RayTracing/TraceReflectRulesCS.dxil.h"
// (D9-56) The sun, RTAO and point-light kernels' new-rules twins (RT_NEW_RULES).
#include "RayTracing/TraceAOAlphaRulesCS.dxil.h"
#include "RayTracing/TraceAORulesCS.dxil.h"
#include "RayTracing/TracePointLightsAlphaRulesCS.dxil.h"
#include "RayTracing/TracePointLightsRulesCS.dxil.h"
#include "RayTracing/TraceShadowsAlphaRulesCS.dxil.h"
#include "RayTracing/TraceShadowsCharAlphaRulesCS.dxil.h"
#include "RayTracing/TraceShadowsCharRulesCS.dxil.h"
#include "RayTracing/TraceShadowsRulesCS.dxil.h"

namespace RayTracingRT
{
	namespace
	{
		constexpr UINT kRootConstants = sizeof(TraceConstants) / 4;

		std::string HrString(HRESULT a_hr) { return std::format("0x{:08X}", static_cast<std::uint32_t>(a_hr)); }

		D3D12_RESOURCE_BARRIER Transition(ID3D12Resource* a_resource, D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after)
		{
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = a_resource;
			barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barrier.Transition.StateBefore = a_before;
			barrier.Transition.StateAfter = a_after;
			return barrier;
		}

		/// (U3-1 / U3-3) A trace's constants word params[1] (frame % 1024 + 1024 x the rules word, RayTracing::TraceRulesWord): the rules word has New Rules:
		/// Ray Start (bit 10) and Character Table (bit 11), i.e. the pass runs the segment's arm (RayOriginTable.hlsli g_roSegArm).
		bool SegmentArmOf(float a_param1)
		{
			constexpr std::uint32_t kArm = (1u << 10u) | (1u << 11u);
			return ((static_cast<std::uint32_t>(a_param1) >> 10u) & kArm) == kArm;
		}

		D3D12_RESOURCE_BARRIER UavBarrier(ID3D12Resource* a_resource = nullptr)
		{
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			barrier.UAV.pResource = a_resource;
			return barrier;
		}

		std::uint64_t Align(std::uint64_t a_value, std::uint64_t a_alignment) { return (a_value + a_alignment - 1) & ~(a_alignment - 1); }

		// (48f) The per-instance attribute table (TraceReflectCS RT_MATERIAL InstanceAttrs, uint4 per TLAS instance): attribute base (uint4
		// elements; UINT32_MAX = none), its triangle count, the instance material | type << 16, (53o) its BLAS's average vertex colour (RGB8 |
		// 1 << 24; 0 = none: TraceReflectCS kFlagVertexColor).
		constexpr std::uint32_t kInstanceAttrTerrain = 1u, kInstanceAttrCharacter = 2u, kInstanceAttrCharacterGroup = 3u;  // (48g) group
		// (54n E) Smooth Coarse Heads: .w of a character entry whose BLAS holds the Phong-tessellated copy (sub-triangle 4t + k of attribute triangle t;
		// TraceReflectCS CharacterSurfaceRecord maps it back with TessParentBary). Characters never read .w otherwise.
		constexpr std::uint32_t kInstanceAttrTessellated = 0x80000000u;
		void WriteInstanceAttr(std::uint32_t* a_table, std::uint32_t a_index, std::uint32_t a_base, std::uint32_t a_triangles, std::uint16_t a_material, std::uint32_t a_type,
			std::uint32_t a_vertexColor = 0)
		{
			std::uint32_t* entry = a_table + static_cast<std::size_t>(a_index) * 4;
			entry[0] = a_base;
			entry[1] = a_triangles;
			entry[2] = static_cast<std::uint32_t>(a_material) | (a_type << 16);
			entry[3] = a_vertexColor;
		}

		std::int64_t QpcNow()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}

		double QpcToMs(std::int64_t a_ticks)
		{
			static const double toMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
			}();
			return static_cast<double>(a_ticks) * toMs;
		}

		// (46g) A CPU budget in QPC ticks.
		std::int64_t MsToQpc(double a_ms)
		{
			static const double perMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return static_cast<double>(f.QuadPart) / 1000.0;
			}();
			return static_cast<std::int64_t>(a_ms * perMs);
		}

		// (54o) CreatePso's names of the twins' slots.
		constexpr const char* kSunRulesNames[4] = { "sunRulesPipeline_[0]", "sunRulesPipeline_[1]", "sunRulesPipeline_[2]", "sunRulesPipeline_[3]" };
		constexpr const char* kReflectRulesNames[4] = { "reflectRulesPipeline_[0]", "reflectRulesPipeline_[1]", "reflectRulesPipeline_[2]",
			"reflectRulesPipeline_[3]" };
	}

	// ---------------------------------------------------------------------------------------------
	// (54o) The deferred start: the start-up pipeline states are tasks of the plugin's one compile queue (the ShaderCache's)
	// ---------------------------------------------------------------------------------------------
	// Precedents: Microsoft D3D12 docs (ID3D12Device is free-threaded; "Multi-engine and multi-adapter / Multithreading": create pipeline
	// state objects on worker threads); NVIDIA "DX12 Do's and Don'ts" (create PSOs early, on parallel threads, not on the render thread);
	// UE PSO precaching (compile at load, publish when complete, never block the render thread on a first use). The backend is not ready
	// until the whole set is published on the render thread, so no frame can see a half-made set.

	// ---------------------------------------------------------------------------------------------
	// (54o-b) The session pipeline cache (Backend.h keptPsos_): a restart in the same session compiles nothing
	// ---------------------------------------------------------------------------------------------

	namespace
	{
		std::uint64_t Fnv1a(const void* a_data, std::size_t a_size)
		{
			std::uint64_t h = 14695981039346656037ull;
			const auto* p = static_cast<const std::uint8_t*>(a_data);
			for (std::size_t i = 0; i < a_size; ++i) {
				h ^= p[i];
				h *= 1099511628211ull;
			}
			return h;
		}

		// (54o-b review c) The bytecode's hash once per array: every pipeline's bytecode is a compiled-in array (g_*CS, fixed address and
		// contents for the process), so its hash is computed the first time it is seen (the game start's precompile, behind the loading
		// screen) and every later key (a restart on a visible frame) is a lookup, never a pass over the bytes again.
		std::uint64_t BytecodeHash(const void* a_code, std::size_t a_size)
		{
			if (!a_code)
				return 0ull;
			static std::mutex memoMutex;
			static std::unordered_map<const void*, std::pair<std::size_t, std::uint64_t>> memo;
			std::scoped_lock lock(memoMutex);
			auto& entry = memo[a_code];
			if (entry.first != a_size || entry.second == 0ull) {
				entry.first = a_size;
				entry.second = Fnv1a(a_code, a_size) | 1ull;  // never 0: 0 marks "not computed"
			}
			return entry.second;
		}
	}

	std::string Backend::PsoKey(const D3D12_COMPUTE_PIPELINE_STATE_DESC& a_desc, const char* a_name)
	{
		return std::format("{}|{}|{:x}|{}|{}", a_name ? a_name : "", static_cast<const void*>(a_desc.pRootSignature),
			BytecodeHash(a_desc.CS.pShaderBytecode, a_desc.CS.BytecodeLength), a_desc.CS.BytecodeLength, static_cast<std::uint32_t>(a_desc.Flags));
	}

	bool Backend::StartupSetKept(ID3D11Device* a_gameDevice)
	{
		// (54o-b review a) A start is compile-free only when the cache holds the whole start-up set AND the device it belongs to is still
		// usable for this game device: not removed (GetDeviceRemovedReason S_OK) and on the game's adapter (same LUID). Otherwise the cache is
		// dropped here, so the start that follows compiles and therefore waits for a loading screen / main-menu frame.
		ComPtr<ID3D12Device5> kept;
		{
			std::scoped_lock lock(keptMutex_);
			if (!keptStartupSet_ || !keptDevice_)
				return false;
			kept = keptDevice_;
		}
		if (FAILED(kept->GetDeviceRemovedReason())) {
			DropKept("the kept device was removed while ray tracing was off");
			return false;
		}
		LUID gameLuid{};
		if (!GameAdapterLuid(a_gameDevice, gameLuid)) {
			DropKept("the game's adapter could not be read");
			return false;
		}
		const LUID keptLuid = kept->GetAdapterLuid();
		if (keptLuid.LowPart != gameLuid.LowPart || keptLuid.HighPart != gameLuid.HighPart) {
			DropKept("the kept device is on another adapter than the game");
			return false;
		}
		return true;
	}

	bool Backend::GameAdapterLuid(ID3D11Device* a_gameDevice, LUID& o_luid)
	{
		if (!a_gameDevice)
			return false;
		ComPtr<IDXGIDevice> dxgiDevice;
		ComPtr<IDXGIAdapter> adapter;
		if (FAILED(a_gameDevice->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)))
			return false;
		DXGI_ADAPTER_DESC desc{};
		if (FAILED(adapter->GetDesc(&desc)))
			return false;
		o_luid = desc.AdapterLuid;
		return true;
	}

	void Backend::ForgetRefusals()
	{
		// (54o-b review b) Try Again: a refusal kept in the cache is retried (the driver is asked again). The start-up set is then no longer
		// complete in the cache, so that start compiles and waits for a loading screen / main-menu frame.
		std::scoped_lock lock(keptMutex_);
		std::size_t erased = 0;
		for (auto it = keptPsos_.begin(); it != keptPsos_.end();) {
			if (FAILED(it->second.hr)) {
				it = keptPsos_.erase(it);
				++erased;
			} else
				++it;
		}
		if (erased != 0) {
			keptStartupSet_ = false;
			logger::info("[RayTracing] (54o-b) Try Again: {} pipeline states the driver refused are asked for again (the start waits for a loading screen)", erased);
		}
	}

	std::string Backend::RootKey(ID3DBlob* a_blob, const char* a_name)
	{
		return std::format("{}|{:x}|{}", a_name ? a_name : "", Fnv1a(a_blob->GetBufferPointer(), a_blob->GetBufferSize()), a_blob->GetBufferSize());
	}

	bool Backend::TakeKeptPso(const std::string& a_key, ComPtr<ID3D12PipelineState>& o_pso, HRESULT& o_hr)
	{
		std::scoped_lock lock(keptMutex_);
		if (!device_ || keptDevice_.Get() != device_.Get())
			return false;
		const auto it = keptPsos_.find(a_key);
		if (it == keptPsos_.end())
			return false;
		o_pso = it->second.pso;
		o_hr = it->second.hr;
		return true;
	}

	void Backend::KeepPso(const std::string& a_key, const ComPtr<ID3D12PipelineState>& a_pso, HRESULT a_hr, bool a_startup)
	{
		// A refusal is kept as its result (the driver refuses the same object again); out of memory is not a refusal: not kept.
		if (!device_ || a_hr == E_OUTOFMEMORY || (SUCCEEDED(a_hr) && !a_pso)) {
			if (a_startup)
				startupUncached_ = true;
			return;
		}
		std::scoped_lock lock(keptMutex_);
		AdoptKeptDeviceLocked();
		keptPsos_[a_key] = { a_pso, a_hr };
	}

	void Backend::MarkStartupSetKept()
	{
		// Render thread, the moment a start becomes ready: every start-up root signature and pipeline state went through CreateRootSig /
		// CreatePso / the publication above, so the cache holds the whole set unless one could not be kept.
		std::scoped_lock lock(keptMutex_);
		keptStartupSet_ = !startupUncached_ && keptDevice_ && keptDevice_.Get() == device_.Get();
	}

	void Backend::AdoptKeptDeviceLocked()
	{
		// keptMutex_ held. The cache belongs to one device: another device (a new one after a drop) starts it empty.
		if (keptDevice_.Get() == device_.Get())
			return;
		keptPsos_.clear();
		keptRoots_.clear();
		keptStartupSet_ = false;
		keptDevice_ = device_;
	}

	void Backend::DropKept(const char* a_why)
	{
		std::scoped_lock lock(keptMutex_);
		if (!keptDevice_ && keptPsos_.empty() && keptRoots_.empty())
			return;
		logger::info("[RayTracing] (54o-b) Session pipeline cache dropped ({}): {} pipeline states, {} root signatures; the next start compiles them again",
			a_why, keptPsos_.size(), keptRoots_.size());
		keptPsos_.clear();
		keptRoots_.clear();
		keptStartupSet_ = false;
		keptDevice_.Reset();
	}

	HRESULT Backend::CreatePso(const D3D12_COMPUTE_PIPELINE_STATE_DESC& a_desc, ComPtr<ID3D12PipelineState>& o_pso, const char* a_name)
	{
		// (54o-b) Made earlier this session on this device: taken from the cache (no compile, no queue task, nothing counted).
		const std::string key = PsoKey(a_desc, a_name);
		{
			ComPtr<ID3D12PipelineState> kept;
			HRESULT keptHr = E_FAIL;
			if (TakeKeptPso(key, kept, keptHr)) {
				o_pso = kept;
				if (psoRecording_ && FAILED(keptHr))
					recordRefused_.push_back(std::addressof(o_pso));  // PsoPresent: not present (the direct path resets it)
				if (psoStartupSet_) {
					++startupKeptHits_;
					psoTimings_.push_back({ a_name ? a_name : "", a_desc.CS.BytecodeLength, 0.0, keptHr, 0u });
				}
				return keptHr;
			}
		}
		if (psoRecording_) {
			// Queued: the worker makes it; o_pso stays empty until PollPipelines publishes the set.
			PsoJob job;
			job.desc = a_desc;
			job.root = a_desc.pRootSignature;
			job.out = &o_pso;
			job.name = a_name ? a_name : "";
			psoJobs_.push_back(std::move(job));
			return S_OK;
		}
		if (!device_)
			return E_FAIL;

		const std::int64_t t0 = QpcNow();
		o_pso.Reset();
		HRESULT hr = E_FAIL;
		// (54o) In the plugin a task of the one compile queue (the ShaderCache's), which this thread waits for; the tools make it here.
		auto make = [&]() { hr = device_->CreateComputePipelineState(&a_desc, IID_PPV_ARGS(&o_pso)); };  // RT_PSO_HELPER
		if (psoRunNow)
			psoRunNow(a_name ? a_name : "pipeline state", make);
		else
			make();
		const double ms = QpcToMs(QpcNow() - t0);
		KeepPso(key, o_pso, hr, psoStartupSet_);  // (54o-b)
		if (psoStartupSet_) {
			psoTimings_.push_back({ a_name ? a_name : "", a_desc.CS.BytecodeLength, ms, hr, 0u });
			startTimings_.psoSumMs += ms;
			startTimings_.psoWallMs += ms;
			if (ms > startTimings_.longestMs) {
				startTimings_.longestMs = ms;
				startTimings_.longestName = a_name ? a_name : "";
			}
		}
		if (psoHook)
			psoHook(0, a_name ? a_name : "", ms, false, !psoStartupSet_);
		return hr;
	}

	HRESULT Backend::CreateRootSig(ID3DBlob* a_blob, ComPtr<ID3D12RootSignature>& o_root, const char* a_name)
	{
		if (!device_ || !a_blob)
			return E_FAIL;
		// (54o-b) Made earlier this session on this device: taken from the cache (no compile, no queue task, nothing counted).
		const std::string key = RootKey(a_blob, a_name);
		{
			std::scoped_lock lock(keptMutex_);
			if (keptDevice_.Get() == device_.Get()) {
				const auto it = keptRoots_.find(key);
				if (it != keptRoots_.end() && it->second) {
					o_root = it->second;
					if (psoStartupSet_)
						++startupKeptHits_;
					return S_OK;
				}
			}
		}
		const std::int64_t t0 = QpcNow();
		o_root.Reset();
		HRESULT hr = E_FAIL;
		// (54o) In the plugin a task of the one compile queue (the ShaderCache's), which this thread waits for; the tools make it here.
		auto make = [&]() { hr = device_->CreateRootSignature(0, a_blob->GetBufferPointer(), a_blob->GetBufferSize(), IID_PPV_ARGS(&o_root)); };  // RT_PSO_HELPER
		if (psoRunNow)
			psoRunNow(a_name ? a_name : "root signature", make);
		else
			make();
		if (psoHook)
			psoHook(1, a_name ? a_name : "", QpcToMs(QpcNow() - t0), false, !psoStartupSet_);
		if (SUCCEEDED(hr) && o_root) {  // (54o-b) a refused root signature fails the start: never kept
			std::scoped_lock lock(keptMutex_);
			AdoptKeptDeviceLocked();
			keptRoots_[key] = o_root;
		} else if (psoStartupSet_)
			startupUncached_ = true;
		return hr;
	}

	Backend::DiagReady Backend::DiagnosticPso(std::shared_ptr<DiagJob>& io_job, ComPtr<ID3D12PipelineState>& io_pso, ID3D12RootSignature* a_root, const void* a_code,
		std::size_t a_size, const char* a_name)
	{
		// (54r F4) THE entry of the diagnostic pipeline states (Backend.h DiagJob). A visible frame never waits for a driver compile here.
		if (io_pso)
			return DiagReady::kReady;
		if (io_job) {
			if (!io_job->done.load(std::memory_order_acquire))
				return DiagReady::kPending;
			if (!io_job->published) {
				io_job->published = true;
				KeepPso(io_job->key, io_job->pso, io_job->hr, false);  // the session pipeline cache (54o-b)
				if (psoHook)
					psoHook(0, a_name ? a_name : "", io_job->ms, true, true);  // made by a task of the queue: background work, reported now
			}
			if (FAILED(io_job->hr) || !io_job->pso)
				return DiagReady::kFailed;
			io_pso = io_job->pso;
			return DiagReady::kReady;
		}
		if (!device_ || !a_root)
			return DiagReady::kFailed;
		D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
		desc.pRootSignature = a_root;
		desc.CS.pShaderBytecode = a_code;
		desc.CS.BytecodeLength = a_size;
		if (!psoSubmit) {
			// The tools (screplay): no compile queue and no visible frame; made here, as before.
			const HRESULT hr = CreatePso(desc, io_pso, a_name);
			if (FAILED(hr))
				io_pso.Reset();
			io_job = std::make_shared<DiagJob>();
			io_job->hr = hr;
			io_job->pso = io_pso;
			io_job->published = true;
			io_job->done.store(true, std::memory_order_release);
			return io_pso ? DiagReady::kReady : DiagReady::kFailed;
		}
		auto job = std::make_shared<DiagJob>();
		job->key = PsoKey(desc, a_name);
		{
			ComPtr<ID3D12PipelineState> kept;
			HRESULT keptHr = E_FAIL;
			if (TakeKeptPso(job->key, kept, keptHr)) {  // made earlier this session on this device: no task
				job->pso = kept;
				job->hr = keptHr;
				job->published = true;
				job->done.store(true, std::memory_order_release);
				io_job = std::move(job);
				if (FAILED(keptHr) || !kept)
					return DiagReady::kFailed;
				io_pso = kept;
				return DiagReady::kReady;
			}
		}
		// The task holds its own references (device, root signature; the bytecode is static) and touches only its job.
		psoSubmit(static_cast<double>(a_size) / 1024.0 * kPsoMsPerKb, a_name ? a_name : "diagnostic pipeline state",
			[job, device = device_, root = ComPtr<ID3D12RootSignature>(a_root), desc]() mutable {
				desc.pRootSignature = root.Get();
				const std::int64_t t0 = QpcNow();
				job->hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&job->pso));  // RT_PSO_HELPER: (54r F4) the diagnostic entry's task
				job->ms = QpcToMs(QpcNow() - t0);
				job->done.store(true, std::memory_order_release);
			});
		io_job = std::move(job);
		return DiagReady::kPending;
	}

	Backend::DiagReady Backend::DiagnosticRootSig(std::shared_ptr<DiagJob>& io_job, ComPtr<ID3D12RootSignature>& io_root, ID3DBlob* a_blob, const char* a_name)
	{
		// (54r F4) The diagnostic root signatures (the self-test's known-answer trace): the same entry as DiagnosticPso.
		if (io_root)
			return DiagReady::kReady;
		if (io_job) {
			if (!io_job->done.load(std::memory_order_acquire))
				return DiagReady::kPending;
			if (!io_job->published) {
				io_job->published = true;
				if (SUCCEEDED(io_job->hr) && io_job->root) {
					std::scoped_lock lock(keptMutex_);
					AdoptKeptDeviceLocked();
					keptRoots_[io_job->key] = io_job->root;
				}
				if (psoHook)
					psoHook(1, a_name ? a_name : "", io_job->ms, true, true);
			}
			if (FAILED(io_job->hr) || !io_job->root)
				return DiagReady::kFailed;
			io_root = io_job->root;
			return DiagReady::kReady;
		}
		if (!device_ || !a_blob)
			return DiagReady::kFailed;
		if (!psoSubmit) {
			const HRESULT hr = CreateRootSig(a_blob, io_root, a_name);
			if (FAILED(hr))
				io_root.Reset();
			io_job = std::make_shared<DiagJob>();
			io_job->hr = hr;
			io_job->root = io_root;
			io_job->published = true;
			io_job->done.store(true, std::memory_order_release);
			return io_root ? DiagReady::kReady : DiagReady::kFailed;
		}
		auto job = std::make_shared<DiagJob>();
		job->key = RootKey(a_blob, a_name);
		{
			std::scoped_lock lock(keptMutex_);
			if (keptDevice_.Get() == device_.Get()) {
				const auto it = keptRoots_.find(job->key);
				if (it != keptRoots_.end() && it->second) {
					io_root = it->second;
					job->root = it->second;
					job->hr = S_OK;
					job->published = true;
					job->done.store(true, std::memory_order_release);
					io_job = std::move(job);
					return DiagReady::kReady;
				}
			}
		}
		psoSubmit(1.0, a_name ? a_name : "diagnostic root signature", [job, device = device_, blob = ComPtr<ID3DBlob>(a_blob)]() {
			const std::int64_t t0 = QpcNow();
			job->hr = device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&job->root));  // RT_PSO_HELPER: (54r F4) the diagnostic entry's task
			job->ms = QpcToMs(QpcNow() - t0);
			job->done.store(true, std::memory_order_release);
		});
		io_job = std::move(job);
		return DiagReady::kPending;
	}

	void Backend::ResetDiagnosticJobs()
	{
		// (54r F4) A task still in the queue finishes into its own job and is dropped.
		for (auto list : { std::span<std::shared_ptr<DiagJob>>(dbgJobs_), std::span<std::shared_ptr<DiagJob>>(countJobs_),
				 std::span<std::shared_ptr<DiagJob>>(nearSkipJobs_), std::span<std::shared_ptr<DiagJob>>(knownAnswerJobs_) })
			for (auto& j : list)
				j.reset();
		knownAnswerRoot_.Reset();
		knownAnswerPso_.Reset();
		dbgPreparing_ = countPreparing_ = nearSkipPreparing_ = false;
	}

	bool Backend::DiagnosticsPreparing() const
	{
		auto pending = [](const std::shared_ptr<DiagJob>& j) { return j && !j->done.load(std::memory_order_acquire); };
		for (auto list : { std::span<const std::shared_ptr<DiagJob>>(dbgJobs_), std::span<const std::shared_ptr<DiagJob>>(countJobs_),
				 std::span<const std::shared_ptr<DiagJob>>(nearSkipJobs_), std::span<const std::shared_ptr<DiagJob>>(knownAnswerJobs_) })
			for (const auto& j : list)
				if (pending(j))
					return true;
		return false;
	}

	void Backend::RunPsoJob(PsoShared& s, std::size_t a_index, std::uint32_t a_worker)
	{
		// Touches only the shared block: the job it was given and the counters. The device is free-threaded; the job holds its root
		// signature. Never the backend itself (it may be gone at process exit).
		PsoJob& job = s.jobs[a_index];
		const std::int64_t t0 = QpcNow();
		job.hr = s.device ? s.device->CreateComputePipelineState(&job.desc, IID_PPV_ARGS(&job.result)) : E_FAIL;  // RT_PSO_HELPER
		const std::int64_t t1 = QpcNow();
		job.ms = QpcToMs(t1 - t0);
		job.startMs = QpcToMs(t0 - s.startQpc);
		job.endMs = QpcToMs(t1 - s.startQpc);
		job.worker = a_worker;
		// Release: the render thread's acquire load of the counter (a release sequence of RMWs) sees this job's writes.
		s.remaining.fetch_sub(1, std::memory_order_release);
		s.remaining.notify_all();
	}

#ifndef SKYRIM
	// (54o) The tools only (screplay: no plugin, no compile queue). The plugin (SKYRIM defined) has no PSO threads of its own: every pipeline
	// state is a task of the ShaderCache's compile queue (psoSubmit).
	void Backend::PsoWorker(std::shared_ptr<PsoShared> a_shared, std::uint32_t a_index)
	{
		// The backend's own workers (largest first: the vector is sorted).
		PsoShared& s = *a_shared;
		for (;;) {
			if (s.cancel.load(std::memory_order_relaxed))
				return;
			const std::size_t i = s.next.fetch_add(1, std::memory_order_relaxed);
			if (i >= s.jobs.size())
				return;
			RunPsoJob(s, i, a_index + 1);
		}
	}
#endif

	void Backend::RunQueuedPsoJob(const std::shared_ptr<PsoShared>& a_shared, std::size_t a_index)
	{
		// (54o) A task of the plugin's one compile queue. inFlight first, then cancel (both sequentially consistent): a cancel that StopPsoWorkers
		// stores before it reads inFlight == 0 is seen here, so nothing runs after the backend let its root signatures go.
		PsoShared& s = *a_shared;
		s.inFlight.fetch_add(1);
		if (!s.cancel.load())
			RunPsoJob(s, a_index, 1);
		s.inFlight.fetch_sub(1);
		s.inFlight.notify_all();
	}

	void Backend::StartPsoWorkers()
	{
		// Largest first (longest-processing-time order: the shortest wall time when every job must finish; the bytecode size stands in for
		// the driver's compile time). (54o) Only the start-up set: the diagnostic pipelines (Count Unanswered Lights, Capture Shadow Pipeline
		// Frames' near-skip, the debug tools) are made when the user turns that diagnostic on (CreatePso, counted as a diagnostic).
		std::stable_sort(psoJobs_.begin(), psoJobs_.end(), [](const PsoJob& a, const PsoJob& b) { return a.desc.CS.BytecodeLength > b.desc.CS.BytecodeLength; });
		const auto production = static_cast<std::uint32_t>(psoJobs_.size());
		std::uint32_t workers = 0;  // (54o) the plugin: the ShaderCache's compile queue runs them (no threads of the backend's own)
#ifndef SKYRIM
		if (!psoSubmit) {
			workers = psoWorkerOverride_;
			if (workers == 0) {
				const std::uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
				workers = std::clamp(hw / 2u, 1u, 8u);
			}
			workers = std::min<std::uint32_t>(workers, static_cast<std::uint32_t>(std::max<std::size_t>(psoJobs_.size(), 1)));
		}
#endif
		startTimings_.workers = workers;
		startTimings_.total = production;
		auto shared = std::make_shared<PsoShared>();
		shared->jobs = std::move(psoJobs_);
		psoJobs_.clear();
		shared->production = production;
		shared->device = device_;
		shared->remaining.store(production, std::memory_order_relaxed);
		shared->startQpc = QpcNow();
		psoShared_ = shared;
		psoDeferred_ = true;
		if (psoSubmit) {
			// (54o) One task per pipeline state into the plugin's one compile queue (its largest-first order across every type and its cap on
			// parallel pipeline compiles); the estimated cost from the bytecode size (the cold driver compile of the development machine).
			for (std::size_t i = 0; i < shared->jobs.size(); ++i) {
				const auto& job = shared->jobs[i];
				psoSubmit(static_cast<double>(job.desc.CS.BytecodeLength) / 1024.0 * kPsoMsPerKb, job.name, [shared, i]() { RunQueuedPsoJob(shared, i); });
			}
			return;
		}
#ifndef SKYRIM
		psoWorkers_.reserve(workers);
		for (std::uint32_t w = 0; w < workers; ++w)
			psoWorkers_.emplace_back(&Backend::PsoWorker, shared, w);  // std::thread's start synchronizes-with the writes above
#else
		// The plugin always sets psoSubmit before the first start (Hooks.cpp, the game start); should it not: made here, on this thread.
		logger::error("[RayTracing] (54o) no compile queue for the pipeline states: made on the calling thread");
		for (std::size_t i = 0; i < shared->jobs.size(); ++i)
			RunPsoJob(*shared, i, 0);
#endif
	}

	void Backend::CancelPsoWork()
	{
		// Cancel, then wait for what is compiling now (each finishes at most the pipeline it is compiling): the backend's own workers are
		// joined, the compile queue's tasks drained (a task not started yet sees the cancel and does nothing).
		if (psoShared_)
			psoShared_->cancel.store(true);
#ifndef SKYRIM
		for (auto& t : psoWorkers_)
			if (t.joinable())
				t.join();
		psoWorkers_.clear();
#endif
		if (psoShared_) {
			auto& inFlight = psoShared_->inFlight;
			for (std::uint32_t n = inFlight.load(); n != 0; n = inFlight.load())
				inFlight.wait(n);
		}
	}

	void Backend::StopPsoWorkers()
	{
		// Shutdown / a new Initialize: cancel and wait for the compiles in flight.
		CancelPsoWork();
		psoShared_.reset();
		psoJobs_.clear();
		psoDeferred_ = false;
	}

	Backend::PipelinePoll Backend::PollPipelines(bool a_wait, std::string& o_reason, bool a_mayRecreate)
	{
		if (!psoDeferred_)
			return PipelinePoll::kNone;
		auto& remaining = psoShared_->remaining;
		if (remaining.load(std::memory_order_acquire) != 0) {
			if (!a_wait)
				return PipelinePoll::kPending;
			const std::int64_t w0 = QpcNow();
			for (std::uint32_t r = remaining.load(std::memory_order_acquire); r != 0; r = remaining.load(std::memory_order_acquire))
				remaining.wait(r, std::memory_order_acquire);
			startTimings_.waitedMs = QpcToMs(QpcNow() - w0);
		}
		// Every job is done (the acquire above): its results are read and moved here.
		if (!a_mayRecreate) {
			// (54o) A refused pipeline means the whole set is made again on this thread: not on a visible frame (the backend stays waiting; the
			// next loading screen or main-menu frame publishes it).
			for (const auto& job : psoShared_->jobs)
				if (FAILED(job.hr) || !job.result)
					return PipelinePoll::kPending;
		}
		psoDeferred_ = false;
		const std::int64_t p0 = QpcNow();
		bool allMade = true;
		double wall = 0.0;
		psoTimings_.clear();
		auto& jobs = psoShared_->jobs;
		const std::size_t production = psoShared_->production;
		for (std::size_t i = 0; i < production; ++i) {
			const auto& job = jobs[i];
			psoTimings_.push_back({ job.name, job.desc.CS.BytecodeLength, job.ms, job.hr, job.worker });
			if (psoHook)
				psoHook(0, job.name, job.ms, true, false);  // made by a worker: background work, reported now
			startTimings_.psoSumMs += job.ms;
			wall = std::max(wall, job.endMs);
			if (job.ms > startTimings_.longestMs) {
				startTimings_.longestMs = job.ms;
				startTimings_.longestName = job.name;
			}
			if (FAILED(job.hr) || !job.result)
				allMade = false;
		}
		startTimings_.psoWallMs = wall;
		if (allMade) {
			// Every pipeline was made, so CreateFogPipeline's check skipped while recording (sun and lights present) holds.
			for (std::size_t i = 0; i < production; ++i) {
				KeepPso(PsoKey(jobs[i].desc, jobs[i].name), jobs[i].result, jobs[i].hr, true);  // (54o-b) the session pipeline cache
				*jobs[i].out = std::move(jobs[i].result);
			}
		} else {
			// A pipeline the driver refused: the whole start-up set again, synchronously and exactly as before (its fallbacks, its log lines;
			// the ones already compiled come from the driver's cache; each a task of the compile queue this thread waits for). Behind the
			// loading screen or at the main menu only (a_mayRecreate).
			std::string failed;
			for (std::size_t i = 0; i < production; ++i)
				if (FAILED(jobs[i].hr) || !jobs[i].result)
					failed += std::format("{}{} ({})", failed.empty() ? "" : ", ", jobs[i].name, HrString(jobs[i].hr));
			logger::warn("[RayTracing] (54o) Background start: the driver refused {}; the start-up pipelines are made again the old way", failed);
			CancelPsoWork();
			psoShared_.reset();
			startTimings_.fallbackRerun = true;
			psoTimings_.clear();
			startTimings_.psoSumMs = 0.0;
			startTimings_.psoWallMs = 0.0;
			startTimings_.longestMs = 0.0;
			std::string reason;
			psoStartupSet_ = true;
			const bool ok = CreatePipeline(reason);
			psoStartupSet_ = false;
			if (!ok) {
				o_reason = reason;
				logger::warn("[RayTracing] Not available: {}", o_reason);
				Shutdown(false);
				return PipelinePoll::kFailed;
			}
		}
		startTimings_.publishMs = QpcToMs(QpcNow() - p0);
		ready_ = true;
		failed_ = false;
		MarkStartupSetKept();  // (54o-b)
		logger::info("[RayTracing] D3D12 ready on {} (DXR tier 1.1, SM 6.5, {} command contexts, timestamps {})", adapterDescription_, kContexts,
			timestampFrequency_ != 0);
		psoShared_.reset();  // every task has finished (remaining is 0)
		return PipelinePoll::kReady;
	}

	// Process exit: no GPU wait (the GPU work of a closing game does not matter any more).
	// (45n) The release thread is gone at process exit (and may have died holding its lock): not joined.
	Backend::~Backend()
	{
		if (releaseThread_.joinable())
			releaseThread_.detach();
		if (poolThread_.joinable())
			poolThread_.detach();  // (46g) likewise
		if (submitThread_.joinable()) {
			submitThread_.detach();  // (46q) likewise (and its lock is not taken again: Shutdown checks submitDetached_)
			submitDetached_ = true;
		}
		submitStaged_.clear();
		submitOn_ = false;
		// (54o) Process exit while the start-up pipelines are still compiling (quit from the main menu): the workers may already be gone
		// (killed by ExitProcess, possibly inside the driver), so they are not waited for: detached, and the block they use is never freed;
		// the rest is released as before (Shutdown).
		if (psoShared_) {
			psoShared_->cancel.store(true);
#ifndef SKYRIM
			for (auto& t : psoWorkers_)
				if (t.joinable())
					t.detach();
			psoWorkers_.clear();
#endif
			std::ignore = new std::shared_ptr<PsoShared>(std::move(psoShared_));  // never released here: a killed worker never drops its reference either
			psoDeferred_ = false;
		}
		Shutdown(false);
	}

	bool Backend::Fail(const std::string& a_operation, HRESULT a_result)
	{
		lastError_ = std::format("{} failed ({})", a_operation, HrString(a_result));
		if (device_) {
			const HRESULT removed = device_->GetDeviceRemovedReason();
			if (FAILED(removed))
				lastError_ += std::format(", device removed reason {}", HrString(removed));
		}
		logger::error("[RayTracing] {}", lastError_);
		if (device_ && FAILED(device_->GetDeviceRemovedReason())) {
			Util::Dred::ReportDeviceRemoved(device_.Get(), std::format("Ray Tracing ({})", a_operation));  // (53af) E.
			deviceRemovedSeen_ = true;  // (54e review F2) sticky: survives Shutdown (device_.Reset()) for the Flight Recorder's next frame
		}
		failed_ = true;
		return false;
	}

	bool Backend::Initialize(ID3D11Device* a_device, ID3D11DeviceContext* a_context, std::string& o_reason, bool a_deferPipelines)
	{
		RecScope rec_(recorder_, RecOp::Initialize);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		Shutdown(false);
		const std::int64_t initQpc = QpcNow();  // (54o)
		{
			const bool keepDeferredFlag = a_deferPipelines;
			startTimings_.deferred = keepDeferredFlag;
			startTimings_.deviceMs = startTimings_.recordMs = startTimings_.psoWallMs = startTimings_.psoSumMs = startTimings_.publishMs = 0.0;
			startTimings_.waitedMs = -1.0;
			startTimings_.workers = startTimings_.total = 0;

			startTimings_.fallbackRerun = false;
			startTimings_.longestName.clear();
			startTimings_.longestMs = 0.0;
			psoTimings_.clear();
			startupKeptHits_ = 0;        // (54o-b)
			startupUncached_ = false;
		}
		failed_ = false;
		lastError_.clear();
		auto fail = [&](std::string a_reason) {
			o_reason = std::move(a_reason);
			logger::warn("[RayTracing] Not available: {}", o_reason);
			Shutdown(false);
			return false;
		};

		if (!a_device || !a_context)
			return fail("no D3D11 device");
		if (FAILED(a_device->QueryInterface(IID_PPV_ARGS(&device11_))) || FAILED(a_context->QueryInterface(IID_PPV_ARGS(&context11_))))
			return fail("D3D11.4 device / context interfaces missing (needs Windows 10 1703 or newer)");

		ComPtr<IDXGIDevice> dxgiDevice;
		ComPtr<IDXGIAdapter> adapter;
		if (FAILED(a_device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) || FAILED(dxgiDevice->GetAdapter(&adapter)))
			return fail("could not get the game's DXGI adapter");
		DXGI_ADAPTER_DESC adapterDesc{};
		adapter->GetDesc(&adapterDesc);
		{
			char name[128]{};
			WideCharToMultiByte(CP_UTF8, 0, adapterDesc.Description, -1, name, sizeof(name) - 1, nullptr, nullptr);
			adapterDescription_ = name;
		}

		// Same adapter as the game (the LUID check guards against a hybrid-GPU surprise).
		ComPtr<ID3D12Device> device;
		HRESULT hr = S_OK;
		{
			// (54o-b) The device the session pipeline cache belongs to (kept across an orderly Shutdown): its root signatures and pipeline
			// states stay usable (the same object D3D12CreateDevice would hand back: one device per adapter). A removed one, or one on another
			// adapter than the game's (54o-b review a: checked before it is reused), is dropped and a new device made.
			std::scoped_lock lock(keptMutex_);
			if (keptDevice_ && SUCCEEDED(keptDevice_->GetDeviceRemovedReason())) {
				const LUID keptLuid = keptDevice_->GetAdapterLuid();
				if (keptLuid.LowPart == adapterDesc.AdapterLuid.LowPart && keptLuid.HighPart == adapterDesc.AdapterLuid.HighPart)
					keptDevice_.As(&device);
			}
		}
		if (!device) {
			DropKept("no usable device kept");
			Util::Dred::EnableBeforeDeviceCreation();  // (53af) E.: before the process's first D3D12 device
			hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device));
			if (FAILED(hr))
				return fail(std::format("D3D12CreateDevice failed ({})", HrString(hr)));
		}
		const LUID luid = device->GetAdapterLuid();
		if (luid.LowPart != adapterDesc.AdapterLuid.LowPart || luid.HighPart != adapterDesc.AdapterLuid.HighPart)
			return fail("D3D12 device is on a different adapter than the game");
		if (FAILED(device.As(&device_)))
			return fail("ID3D12Device5 not available (driver too old for DXR)");

		D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5{};
		if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &options5, sizeof(options5))) ||
			options5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
			return fail(std::format("GPU / driver reports DXR tier {} (needs 1.1 for inline ray queries)",
				options5.RaytracingTier == D3D12_RAYTRACING_TIER_NOT_SUPPORTED ? std::string("none") :
				options5.RaytracingTier == D3D12_RAYTRACING_TIER_1_0           ? std::string("1.0") :
				                                                                  std::to_string(static_cast<int>(options5.RaytracingTier))));
		D3D12_FEATURE_DATA_SHADER_MODEL shaderModel{ D3D_SHADER_MODEL_6_5 };
		if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &shaderModel, sizeof(shaderModel))) ||
			shaderModel.HighestShaderModel < D3D_SHADER_MODEL_6_5)
			return fail("shader model 6.5 not supported");

		D3D12_COMMAND_QUEUE_DESC queueDesc{};
		queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		// (47m) Normal priority (the 46p high-priority experiment is gone).
		queueDesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
		hr = device_->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue_));
		if (FAILED(hr))
			return fail(std::format("CreateCommandQueue failed ({})", HrString(hr)));
		queue_->SetName(L"CS RayTracing Queue");

		for (auto& context : contexts_) {
			if (FAILED(hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&context.allocator))))
				return fail(std::format("CreateCommandAllocator failed ({})", HrString(hr)));
			ComPtr<ID3D12GraphicsCommandList> list;
			if (FAILED(hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.allocator.Get(), nullptr, IID_PPV_ARGS(&list))))
				return fail(std::format("CreateCommandList failed ({})", HrString(hr)));
			if (FAILED(list.As(&context.list)))
				return fail("ID3D12GraphicsCommandList4 not available");
			context.list->Close();
			Util::Dred::Name(context.allocator.Get(), std::format("CS RayTracing allocator {}", &context - contexts_.data()));  // (53af) E.
			Util::Dred::Name(context.list.Get(), std::format("CS RayTracing list {} (build)", &context - contexts_.data()));
			// (45l) The trace's own list (same allocator, recorded after the first one is closed).
			ComPtr<ID3D12GraphicsCommandList> traceList;
			if (FAILED(hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.allocator.Get(), nullptr, IID_PPV_ARGS(&traceList))))
				return fail(std::format("CreateCommandList failed ({})", HrString(hr)));
			if (FAILED(traceList.As(&context.traceList)))
				return fail("ID3D12GraphicsCommandList4 not available");
			context.traceList->Close();
			Util::Dred::Name(context.traceList.Get(), std::format("CS RayTracing list {} (sun trace)", &context - contexts_.data()));
			// (46f) RTAO's own list (same allocator, recorded after the trace list is closed).
			ComPtr<ID3D12GraphicsCommandList> aoList;
			if (FAILED(hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.allocator.Get(), nullptr, IID_PPV_ARGS(&aoList))))
				return fail(std::format("CreateCommandList failed ({})", HrString(hr)));
			if (FAILED(aoList.As(&context.aoList)))
				return fail("ID3D12GraphicsCommandList4 not available");
			context.aoList->Close();
			Util::Dred::Name(context.aoList.Get(), std::format("CS RayTracing list {} (RTAO)", &context - contexts_.data()));
			// (48d) The reflection rays' own list (same allocator, recorded after the RTAO list is closed).
			ComPtr<ID3D12GraphicsCommandList> reflectList;
			if (FAILED(hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.allocator.Get(), nullptr, IID_PPV_ARGS(&reflectList))))
				return fail(std::format("CreateCommandList failed ({})", HrString(hr)));
			if (FAILED(reflectList.As(&context.reflectList)))
				return fail("ID3D12GraphicsCommandList4 not available");
			context.reflectList->Close();
			Util::Dred::Name(context.reflectList.Get(), std::format("CS RayTracing list {} (reflections)", &context - contexts_.data()));
			// (49b) The fog list (same allocator, recorded after the reflection list is closed). Optional: without it there is no RT fog.
			ComPtr<ID3D12GraphicsCommandList> fogList;
			if (SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.allocator.Get(), nullptr, IID_PPV_ARGS(&fogList))) &&
				SUCCEEDED(fogList.As(&context.fogList))) {
				context.fogList->Close();
				Util::Dred::Name(context.fogList.Get(), std::format("CS RayTracing list {} (fog)", &context - contexts_.data()));
			}
			else
				context.fogList.Reset();
			// (46m) Split Trace Sync: the point lights' own list (same allocator, recorded after the sun list is closed).
			// Optional: without it the trace is never split.
			ComPtr<ID3D12GraphicsCommandList> pointList;
			if (SUCCEEDED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, context.allocator.Get(), nullptr, IID_PPV_ARGS(&pointList))) &&
				SUCCEEDED(pointList.As(&context.pointList))) {
				context.pointList->Close();
				Util::Dred::Name(context.pointList.Get(), std::format("CS RayTracing list {} (point lights)", &context - contexts_.data()));
			}
			else
				context.pointList.Reset();
		}

		if (FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence_))))
			return fail(std::format("CreateFence failed ({})", HrString(hr)));
		fence_->SetName(L"CS RayTracing fence");  // (53af) E.
		HANDLE sharedFence = nullptr;
		if (FAILED(hr = device_->CreateSharedHandle(fence_.Get(), nullptr, GENERIC_ALL, nullptr, &sharedFence)))
			return fail(std::format("shared fence handle failed ({})", HrString(hr)));
		hr = device11_->OpenSharedFence(sharedFence, IID_PPV_ARGS(&fence11_));
		CloseHandle(sharedFence);
		if (FAILED(hr))
			return fail(std::format("D3D11 could not open the shared fence ({})", HrString(hr)));
		fenceEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

		// Diagnostics only: the GPU time of our own queue's submissions.
		{
			D3D12_QUERY_HEAP_DESC heapDesc{};
			heapDesc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
			static_assert(Schedule::TsLayout::Total(kContexts) == 192, "S3.3: the timestamp heap is kContexts x 24 (s33-definitions S33.3)");
			heapDesc.Count = static_cast<UINT>(Schedule::TsLayout::Total(kContexts));  // (S3.3 C3) 24 per context (Schedule::TsLayout): the 10 below + 5 finer pairs + 4 spare. (45l) per context: prep begin / end, trace begin / end; (46b) + point lights begin / end after them; (46f) + RTAO; (48a) + reflections
			UINT64 frequency = 0;
			timestampReadback_ = CreateBuffer(sizeof(std::uint64_t) * Schedule::TsLayout::Total(kContexts), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
			if (FAILED(device_->CreateQueryHeap(&heapDesc, IID_PPV_ARGS(&timestampHeap_))) || !timestampReadback_ ||
				FAILED(queue_->GetTimestampFrequency(&frequency)) || frequency == 0) {
				timestampHeap_.Reset();
				timestampReadback_.Reset();
				timestampFrequency_ = 0;
			} else {
				timestampFrequency_ = frequency;
			}
		}

		postbuild_ = CreateBuffer(sizeof(std::uint64_t) * kPostbuildSlots, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
		postbuildReadback_ = CreateBuffer(sizeof(std::uint64_t) * kPostbuildSlots, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
		if (!postbuild_ || !postbuildReadback_)
			return fail("could not create the BLAS compaction buffers");
		{
			void* mapped = nullptr;
			if (FAILED(postbuildReadback_->Map(0, nullptr, &mapped)) || !mapped)
				return fail("could not map the BLAS compaction readback buffer");
			postbuildMapped_ = static_cast<const std::uint64_t*>(mapped);
		}
		InitPools();  // (46g)

		// (54o) The start-up set: timed per pipeline; with a_deferPipelines only queued here (CreatePso), compiled by the workers.
		startTimings_.deviceMs = QpcToMs(QpcNow() - initQpc);
		const std::int64_t recordQpc = QpcNow();
		std::string pipelineReason;
		psoStartupSet_ = true;
		recordRefused_.clear();  // (54o-b)
		psoRecording_ = a_deferPipelines;
		const bool pipelineMade = CreatePipeline(pipelineReason);
		psoRecording_ = false;
		recordRefused_.clear();
		psoStartupSet_ = false;
		startTimings_.recordMs = QpcToMs(QpcNow() - recordQpc);
		if (!pipelineMade) {
			psoJobs_.clear();
			return fail(pipelineReason);
		}
		if (!a_deferPipelines || psoJobs_.empty()) {
			// (54o-b) Also a deferred start with nothing queued: the whole start-up set came from the session pipeline cache, so it is ready now.
			startTimings_.total = static_cast<std::uint32_t>(psoTimings_.size());
			startTimings_.workers = a_deferPipelines ? 0u : 1u;
		}
		if (startupKeptHits_ != 0)
			logger::info("[Precompile] (54o-b) Ray tracing start: {} root signatures / pipeline states from the session pipeline cache (nothing compiled for them){}",
				startupKeptHits_, a_deferPipelines ? std::format("; {} pipeline states queued in the compile queue", psoJobs_.size()) : std::string());
		if (a_deferPipelines && !psoJobs_.empty()) {
			StartPsoWorkers();
			logger::info("[Precompile] Ray tracing D3D12 start: device and heaps {:.1f} ms, root signatures {:.1f} ms; {} pipeline states queued in the compile queue "
						 "(the backend is ready when all are made)",
				startTimings_.deviceMs, startTimings_.recordMs, startTimings_.total);
			return true;
		}

		ready_ = true;
		failed_ = false;
		MarkStartupSetKept();  // (54o-b)
		logger::info("[RayTracing] D3D12 ready on {} (DXR tier 1.1, SM 6.5, {} command contexts, timestamps {})",
			adapterDescription_, kContexts, timestampFrequency_ != 0);
		return true;
	}

	bool Backend::CreatePipeline(std::string& o_reason)
	{
		// (53z) + the debug tools' views (SUN_DEBUG: class table t5, per-pixel record u1, probe record u2), more ranges of the same table (the
		// table stays 1 DWORD: the signature is unchanged in size); the normal variants never read them (null views until the tools run).
		// (53ac) + the character surface records / table (RT_CHARACTERS: t6 / t7; Sun: Own Body From the Smooth Surface): the point table's t12 /
		// t13 descriptors (kDynPointCharSurf / kDynPointCharTable, staged per context by StageCharSurface), two more ranges of this table (no root DWORD).
		// (fix54m F4) + the world surface records (t8) and this frame's per-instance index (t9), raw buffers (New Rules: Ray Start: Smooth Start on
		// World Surfaces; RayOrigin.hlsli): two more ranges of this table (no root DWORD; null views until StageWorldSurf writes them).
		// (54n D1) + the shading normal (t10: RTAO's normal prep texture, kDynAONormal; Soft Terminator on Characters): one more
		// range of this table (no root DWORD; a null view until the texture exists).
		// (U3-3) + the reference normal UAV (u4: Lighting's terminator term; Visibility.hlsli ReferenceNormalStore): one more range (no root DWORD; a null
		// view unless the sun trace writes it this frame, StageRefNormal).
		// (F2-D) + the surface identity UAV (u5: Visibility.hlsli SurfaceIdentityStore; a null view unless the sun trace writes it, StageSurfId).
		D3D12_DESCRIPTOR_RANGE ranges[12]{};
		ranges[11].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[11].NumDescriptors = 1;
		ranges[11].BaseShaderRegister = 5;
		ranges[11].OffsetInDescriptorsFromTableStart = kDynSunSurfId - kDynSun;
		ranges[10].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[10].NumDescriptors = 1;
		ranges[10].BaseShaderRegister = 4;
		ranges[10].OffsetInDescriptorsFromTableStart = kDynSunRefNormal - kDynSun;
		ranges[9].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[9].NumDescriptors = 1;
		ranges[9].BaseShaderRegister = 10;
		ranges[9].OffsetInDescriptorsFromTableStart = kDynTraceShadeNormal - kDynSun;  // (U3) the trace tables' own view (StageTraceShadeNormal)
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[0].NumDescriptors = 1;
		ranges[0].BaseShaderRegister = 1;
		ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[1].NumDescriptors = 1;
		ranges[1].BaseShaderRegister = 0;
		ranges[1].OffsetInDescriptorsFromTableStart = 1;
		ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[2].NumDescriptors = 1;
		ranges[2].BaseShaderRegister = 5;
		ranges[2].OffsetInDescriptorsFromTableStart = kDynDbgTable - kDynSun;
		ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[3].NumDescriptors = 1;
		ranges[3].BaseShaderRegister = 1;
		ranges[3].OffsetInDescriptorsFromTableStart = kDynDbgPixel - kDynSun;
		ranges[4].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[4].NumDescriptors = 1;
		ranges[4].BaseShaderRegister = 2;
		ranges[4].OffsetInDescriptorsFromTableStart = kDynDbgProbe - kDynSun;
		ranges[5].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[5].NumDescriptors = 1;
		ranges[5].BaseShaderRegister = 6;
		ranges[5].OffsetInDescriptorsFromTableStart = kDynPointCharSurf - kDynSun;
		ranges[6].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[6].NumDescriptors = 1;
		ranges[6].BaseShaderRegister = 7;
		ranges[6].OffsetInDescriptorsFromTableStart = kDynPointCharTable - kDynSun;
		ranges[7].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[7].NumDescriptors = 1;
		ranges[7].BaseShaderRegister = 8;
		ranges[7].OffsetInDescriptorsFromTableStart = kDynWorldSurf - kDynSun;
		ranges[8].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[8].NumDescriptors = 1;
		ranges[8].BaseShaderRegister = 9;
		ranges[8].OffsetInDescriptorsFromTableStart = kDynWorldSurfIndex - kDynSun;

		// (45h) Alpha-tested casters (only the RT_ALPHA variant uses them): t2 per-shape records,
		// t3 texcoords, t4 the 256x256 copy layers, t0 space1 the bindless game textures, s0.
		D3D12_DESCRIPTOR_RANGE alphaRanges[2]{};
		alphaRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[0].NumDescriptors = 1;
		alphaRanges[0].BaseShaderRegister = 4;
		alphaRanges[0].OffsetInDescriptorsFromTableStart = 0;
		alphaRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[1].NumDescriptors = kAlphaTextureSlots;
		alphaRanges[1].BaseShaderRegister = 0;
		alphaRanges[1].RegisterSpace = 1;
		alphaRanges[1].OffsetInDescriptorsFromTableStart = 1;

		// (50d) 64-DWORD budget: constants, TLAS t0 / t2 / t3, two tables; (U1-3) + the counter u3 (a root UAV: 62 DWORDs).
		static constexpr RootSignatureBudget kBudget{ kRootConstants, 4, 2 };
		static_assert(kBudget.Dwords() <= kMaxRootSignatureDwords, "the sun trace root signature is over 64 DWORDs");
		D3D12_ROOT_PARAMETER params[7]{};
		static_assert(std::extent_v<decltype(params)> == kBudget.Parameters());
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[0].Constants.ShaderRegister = 0;
		params[0].Constants.Num32BitValues = kRootConstants;
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[1].Descriptor.ShaderRegister = 0;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable.NumDescriptorRanges = static_cast<UINT>(std::extent_v<decltype(ranges)>);
		params[2].DescriptorTable.pDescriptorRanges = ranges;
		params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[3].Descriptor.ShaderRegister = 2;
		params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[4].Descriptor.ShaderRegister = 3;
		params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[5].DescriptorTable.NumDescriptorRanges = 2;
		params[5].DescriptorTable.pDescriptorRanges = alphaRanges;
		params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		// (U1-3) The counter (TraceShadowsCS SunCounter u3: the RO_SURFACE_HIT variants' pixels without an answer, filled, fallen back), bound on
		// every sun dispatch (sunCounter_).
		params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[6].Descriptor.ShaderRegister = 3;
		params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		D3D12_STATIC_SAMPLER_DESC sampler{};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ShaderRegister = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

		D3D12_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.NumParameters = kBudget.Parameters();
		rootDesc.pParameters = params;
		rootDesc.NumStaticSamplers = 1;
		rootDesc.pStaticSamplers = &sampler;
		ComPtr<ID3DBlob> blob, error;
		HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
		if (SUCCEEDED(hr))
			NoteRootSignature("sun", blob.Get());  // (54e) the self-test root signature record
		if (FAILED(hr)) {
			o_reason = std::format("root signature serialization failed ({}): {}", HrString(hr),
				error ? std::string(static_cast<const char*>(error->GetBufferPointer()), error->GetBufferSize()) : std::string());
			return false;
		}
		if (FAILED(hr = CreateRootSig(blob.Get(), rootSignature_, "rootSignature_"))) {
			o_reason = std::format("CreateRootSignature failed ({})", HrString(hr));
			return false;
		}

		D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = rootSignature_.Get();
		psoDesc.CS.pShaderBytecode = g_TraceShadowsCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceShadowsCS);
		if (FAILED(hr = CreatePso(psoDesc, pipeline_, "pipeline_"))) {
			o_reason = std::format("the ray query shader was rejected by the driver ({})", HrString(hr));
			return false;
		}

		D3D12_DESCRIPTOR_HEAP_DESC heapDesc{};
		heapDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
		// (46f) + one block of the run-time descriptors per command context (PublishDescriptors).
		// (S1.4a C4; fix SF1) + the merged skinning's two descriptor ranges per command context (skinning, surface records:
		// WriteSkinMergedDescriptors), after the dynamic blocks.
		heapDesc.NumDescriptors = kDynamicBase + static_cast<UINT>(kContexts) * kDynamicDescriptors +
		                          static_cast<UINT>(kContexts) * static_cast<UINT>(SkinMergedRange::Count) * kSkinMergedDescriptors;
		heapDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
		if (FAILED(hr = device_->CreateDescriptorHeap(&heapDesc, IID_PPV_ARGS(&descriptorHeap_)))) {
			o_reason = std::format("CreateDescriptorHeap failed ({})", HrString(hr));
			return false;
		}
		descriptorSize_ = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		// (46f) The CPU-only staging heap the run-time descriptors are written to (null views until their textures exist).
		{
			D3D12_DESCRIPTOR_HEAP_DESC stagingDesc{};
			stagingDesc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			stagingDesc.NumDescriptors = kDynamicDescriptors;
			stagingDesc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
			if (FAILED(hr = device_->CreateDescriptorHeap(&stagingDesc, IID_PPV_ARGS(&stagingHeap_)))) {
				o_reason = std::format("CreateDescriptorHeap (staging) failed ({})", HrString(hr));
				return false;
			}
			D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
			nullSrv.Format = kDepthMaskFormat;
			nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullSrv.Texture2D.MipLevels = 1;
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynSun));
			nullUav.Format = kVisibilityFormat;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynSun + 1));
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynPoint));
			nullSrv.Format = kVisibilityFormat;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynPoint + 1));
			nullUav.Format = kPointFormat;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPoint + 2));
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPoint + 3));
			nullSrv.Format = kDepthMaskFormat;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynAO));
			nullUav.Format = aoFormat_;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynAO + 1));
			// (53aj) Hair: Own Shadow Rays: the hair layer UAV (u8; filled while its texture exists).
			nullUav.Format = kHairLayerFormat;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointHair));
			// (R6) New Rules: Light Selection: the band weights UAV (u9; filled while its texture exists).
			nullUav.Format = DXGI_FORMAT_R32_UINT;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointBand));
			// (U3-3) The reference normal's UAVs (sun u4, point u10): null unless that pass writes it this frame (StageRefNormal).
			nullUav.Format = kRefNormalFormat;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynSunRefNormal));
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointRefNormal));
			// (F2-D) The surface identity's UAVs (sun u5, point u11): null unless that pass writes it this frame (StageSurfId).
			nullUav.Format = kSurfIdFormat;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynSunSurfId));
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointSurfId));
			// (U3) The trace tables' shading-normal view (sun t10, point t17): null unless ShadeNormalsRead (StageTraceShadeNormal).
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynTraceShadeNormal));
			// (47i) Point Light Shadows on Water.
			nullSrv.Format = kPointWaterDistFormat;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynWater));
			nullUav.Format = kPointFormat;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynWater + 1));
			// (47j) RTAO: Smooth Normals (filled when its texture exists).
			nullSrv.Format = kDepthMaskFormat;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynAONormal));
			// (49a) RT Specular Occlusion: the bent normal (filled when its texture exists; a null UAV drops the writes).
			nullUav.Format = kAOFormat8;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynAOBent));
			// (47z) Last frame's PLIdx (filled with the point textures).
			nullSrv.Format = kPointFormat;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynPointPrev));
			// (48a) Lights per pixel 5 - 6 (filled while their texture exists).
			nullUav.Format = kPointFormat;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointWide));
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynPointWidePrev));
			// (48a) RT reflections: depth SRV (t1), output UAV (u0), prep SRV (t5) (filled while their textures exist).
			nullSrv.Format = kDepthMaskFormat;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynReflect));
			nullUav.Format = kReflectFormat;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynReflect + 1));
			nullSrv.Format = kReflectFormat;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynReflect + 2));
			// (48d) The hit record's direction word (u2).
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynReflect + 3));
			// (48f) The surface record (u3, u4; filled while Capture Materials has its textures).
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynReflect + 4));
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynReflect + 5));
			// (53f) The water height SRV (t8; filled while RT water reflections have their texture; a null view reads 0, never used then).
			nullSrv.Format = kPointWaterDistFormat;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynReflectWater));
			// (53h) The lamp list SRV (t9; written per context by StageReflectLamps; a null view reads count 0).
			StageNullReflectLamps();
			// (49b) RT fog: per set the depth SRV (t5, copied from the sun table each frame) and the three atlas UAVs (filled while they exist).
			for (std::uint32_t set = 0; set < 2; ++set) {
				nullSrv.Format = kDepthMaskFormat;
				device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynFog + set * 4));
				nullUav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
				for (std::uint32_t k = 1; k < 4; ++k)
					device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynFog + set * 4 + k));
			}
			// (R8) The fog tables' water ranges (surface SRV t6, own lights UAV u3; filled while Water This Frame has its textures).
			CreateFogCounter();  // (R8 telemetry) the counters (u4), written with the water ranges
			WriteWaterOwnDescriptors();
			// (50d) The point trace's blue noise (t10, raw buffer; filled once it is loaded, EnsurePointBlueNoise).
			D3D12_SHADER_RESOURCE_VIEW_DESC nullRaw{};
			nullRaw.Format = DXGI_FORMAT_R32_TYPELESS;
			nullRaw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
			nullRaw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullRaw.Buffer.NumElements = 1;
			nullRaw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
			device_->CreateShaderResourceView(nullptr, &nullRaw, StagingCpu(kDynPointBlueNoise));
			// (50l) The point trace's previous depth (t11; filled while its texture exists, EnsurePointDepthPrev).
			nullSrv.Format = kDepthMaskFormat;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynPointDepthPrev));
			// (50n) The point trace's remainder sample (u5; filled while its texture exists, EnsurePointRemainderTexture).
			nullUav.Format = kPointFormat;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointRemainder));
			// (53v) The character surface records / table (t12 / t13, raw; written per context by StageCharSurface; null: no record).
			StageNullCharSurface();
			StageNullWorldSurf();  // (fix54m F4) the world surface records / index (sun t8 / t9, points t15 / t16; written per context by StageWorldSurf)
			StageNullDebugTools();  // (53z) the debug tools' views (written per context by StageDebugTools while they run)
		}

		// (45h) Null views in every alpha slot (the copy layers and the bindless table are filled on use).
		{
			auto cpu = descriptorHeap_->GetCPUDescriptorHandleForHeapStart();
			cpu.ptr += static_cast<SIZE_T>(descriptorSize_) * (kAlphaDescriptorBase - 1);
			D3D12_SHADER_RESOURCE_VIEW_DESC nullArray{};
			nullArray.Format = DXGI_FORMAT_R8_UNORM;
			nullArray.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
			nullArray.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullArray.Texture2DArray.MipLevels = 1;
			nullArray.Texture2DArray.ArraySize = 1;
			device_->CreateShaderResourceView(nullptr, &nullArray, cpu);
			D3D12_SHADER_RESOURCE_VIEW_DESC nullTexture{};
			nullTexture.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			nullTexture.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullTexture.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullTexture.Texture2D.MipLevels = 1;
			for (std::uint32_t slot = 0; slot < kAlphaTextureSlots; ++slot) {
				cpu.ptr += descriptorSize_;
				device_->CreateShaderResourceView(nullptr, &nullTexture, cpu);
			}
		}

		// (45h) The alpha variant: not fatal when the driver refuses it (the switch then stays unavailable).
		psoDesc.CS.pShaderBytecode = g_TraceShadowsAlphaCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceShadowsAlphaCS);
		if (FAILED(hr = CreatePso(psoDesc, alphaPipeline_, "alphaPipeline_"))) {
			alphaPipeline_.Reset();
			logger::warn("[RayTracing] The alpha-tested ray query shader was rejected by the driver ({}); Alpha-tested casters unavailable", HrString(hr));
		}

		// (45i) The character variants and the skinning shader: not fatal either (Characters then stays unavailable).
		psoDesc.CS.pShaderBytecode = g_TraceShadowsCharCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceShadowsCharCS);
		if (FAILED(hr = CreatePso(psoDesc, charPipeline_, "charPipeline_"))) {
			charPipeline_.Reset();
			logger::warn("[RayTracing] The character ray query shader was rejected by the driver ({}); Characters unavailable", HrString(hr));
		}
		psoDesc.CS.pShaderBytecode = g_TraceShadowsCharAlphaCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceShadowsCharAlphaCS);
		if (FAILED(hr = CreatePso(psoDesc, charAlphaPipeline_, "charAlphaPipeline_"))) {
			charAlphaPipeline_.Reset();
			logger::warn("[RayTracing] The character + alpha ray query shader was rejected by the driver ({}); alpha-tested character parts unavailable",
				HrString(hr));
		}
		// (D9-56) The new rules' twins (RT_NEW_RULES; [plain, cut-outs, characters, characters + cut-outs]): each compiles the new arm only, the
		// ones above the old arm only. A twin the driver refuses leaves that variant on the old rules (logged).
		{
			const std::pair<const BYTE*, SIZE_T> twins[4] = { { g_TraceShadowsRulesCS, sizeof(g_TraceShadowsRulesCS) },
				{ g_TraceShadowsAlphaRulesCS, sizeof(g_TraceShadowsAlphaRulesCS) }, { g_TraceShadowsCharRulesCS, sizeof(g_TraceShadowsCharRulesCS) },
				{ g_TraceShadowsCharAlphaRulesCS, sizeof(g_TraceShadowsCharAlphaRulesCS) } };
			for (std::size_t i = 0; i < 4; ++i) {
				psoDesc.CS.pShaderBytecode = twins[i].first;
				psoDesc.CS.BytecodeLength = twins[i].second;
				if (FAILED(hr = CreatePso(psoDesc, sunRulesPipeline_[i], kSunRulesNames[i]))) {
					sunRulesPipeline_[i].Reset();
					logger::warn("[RayTracing] (D9-56) The sun's new-rules ray query shader {} was rejected by the driver ({}); that variant keeps the old rules", i, HrString(hr));
				}
			}
		}
		if (PsoPresent(charPipeline_) && !CreateSkinPipelines())  // (54o) PsoPresent: queued counts while recording
			charPipeline_.Reset();
		// (46b) The point-light trace: not fatal either (point-light shadows then stay unavailable).
		if (!CreatePointPipeline())
			pointPipeline_.Reset();
		// (46f) RTAO: not fatal either (RTAO then stays unavailable).
		if (!CreateAOPipeline())
			aoPipeline_.Reset();
		// (48a) RT reflections step 1: not fatal either (the switch then stays unavailable); rides in the RTAO list.
		if (PsoPresent(aoPipeline_) && !CreateReflectPipeline())
			reflectPipeline_.Reset();
		// (49b) RT fog: not fatal either (the fog then keeps the shadow map).
		if (!CreateFogPipeline()) {
			fogSunPipeline_.Reset();
			fogLightPipeline_.Reset();
		}
		// (47l) Foliage sway: not fatal either (wind meshes then stay frozen).
		if (!CreateWindPipeline())
			windPipeline_.Reset();
		return true;
	}

	bool Backend::CreatePointPipeline()
	{
		// Its own root signature: constants b0, TLAS t0, table (depth t1, sun visibility t2, PLVis u0, PLIdx u1), sources t3, ray counter u2;
		// (46c) the alpha-tested variant also: records t4, texcoords t5, table (copy layers t6, bindless game textures t0 space1), s0.
		// 52 + 2 + 1 + 2 + 2 + 2 + 2 + 1 = 64 DWORDs (the limit).
		// (47i) + the water views in the same table (water distance t7, water visibility u3; past the RTAO table in the block).
		// (47z) + last frame's PLIdx (t8) in the same table (past the RTAO normals SRV in the block).
		// (48a) + the wide slots (u4) and last frame's copy (t9) in the same table (after the 47z SRV in the block).
		// (50d) + the blue noise (t10, raw buffer) in the same table (the last slot of the block). 50b had it as a root SRV, which made the
		// signature 66 DWORDs: the driver refused it and point-light shadows switched themselves off.
		// (50l) + the previous depth (t11, raw R32F texture) in the same table (one more range: the table stays 1 DWORD; 64 in all).
		// (50n) + the remainder sample (u5) in the same table (one more range: the table stays 1 DWORD; 64 in all).
		static constexpr RootSignatureBudget kBudget{ sizeof(PointTraceConstants) / 4, 5, 2 };
		static_assert(kBudget.Dwords() <= kMaxRootSignatureDwords, "the point-light trace root signature is over 64 DWORDs");
		// (53v) + the character surface records (t12) and table (t13), raw buffers, in the same table (two more ranges: the table stays 1 DWORD;
		// 64 in all).
		// (53z) + the debug tools' views (PL_DEBUG: class table t14, per-pixel record u6, probe record u7) in the same table (three more ranges:
		// the table stays 1 DWORD; 64 in all, checked offline by tools/harness53z rootsig53z).
		// (53aj) + the hair layer (u8, TraceHairCS: Hair: Own Shadow Rays) in the same table (one more range: the table stays 1 DWORD; 64 in all,
		// tools/harness53z rootsig53aj).
		// (fix54m F4) + the world surface records (t15) and this frame's per-instance index (t16), raw buffers, in the same table (two more ranges:
		// the table stays 1 DWORD; 64 in all).
		// (54n D1) + the shading normal (t17: RTAO's normal prep texture, kDynAONormal at table offset 8; Soft Terminator on
		// Characters) in the same table (one more range: the table stays 1 DWORD; 64 in all).
		// (U3-3) + the reference normal UAV (u10; a null view unless the point trace writes it this frame, StageRefNormal).
		// (F2-D) + the surface identity UAV (u11; a null view unless the point trace writes it this frame, StageSurfId).
		D3D12_DESCRIPTOR_RANGE ranges[22]{};
		ranges[21].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[21].NumDescriptors = 1;
		ranges[21].BaseShaderRegister = 11;
		ranges[21].OffsetInDescriptorsFromTableStart = kDynPointSurfId - kDynPoint;
		ranges[20].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[20].NumDescriptors = 1;
		ranges[20].BaseShaderRegister = 10;
		ranges[20].OffsetInDescriptorsFromTableStart = kDynPointRefNormal - kDynPoint;
		ranges[19].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[19].NumDescriptors = 1;
		ranges[19].BaseShaderRegister = 17;
		ranges[19].OffsetInDescriptorsFromTableStart = kDynTraceShadeNormal - kDynPoint;  // (U3) the trace tables' own view (StageTraceShadeNormal)
		ranges[17].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[17].NumDescriptors = 1;
		ranges[17].BaseShaderRegister = 15;
		ranges[17].OffsetInDescriptorsFromTableStart = kDynWorldSurf - kDynPoint;
		ranges[18].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[18].NumDescriptors = 1;
		ranges[18].BaseShaderRegister = 16;
		ranges[18].OffsetInDescriptorsFromTableStart = kDynWorldSurfIndex - kDynPoint;
		// (R6) + the band weights (u9, PLBand: New Rules: Light Selection) in the same table (one more range: the table stays 1 DWORD; 64 in all).
		ranges[16].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[16].NumDescriptors = 1;
		ranges[16].BaseShaderRegister = 9;
		// (merge refactor-d2) slot 47 (offset 45): the R8 fog water / counter slots are 40-42 and 44-46 (two fog sets, stride 4).
		static_assert(kDynPointBand > kDynFogCount + 4 && kDynPointBand < kDynamicDescriptors);
		ranges[16].OffsetInDescriptorsFromTableStart = kDynPointBand - kDynPoint;
		ranges[15].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[15].NumDescriptors = 1;
		ranges[15].BaseShaderRegister = 8;
		ranges[15].OffsetInDescriptorsFromTableStart = kDynPointHair - kDynPoint;
		ranges[12].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[12].NumDescriptors = 1;
		ranges[12].BaseShaderRegister = 14;
		ranges[12].OffsetInDescriptorsFromTableStart = kDynDbgTable - kDynPoint;
		ranges[13].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[13].NumDescriptors = 1;
		ranges[13].BaseShaderRegister = 6;
		ranges[13].OffsetInDescriptorsFromTableStart = kDynDbgPixel - kDynPoint;
		ranges[14].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[14].NumDescriptors = 1;
		ranges[14].BaseShaderRegister = 7;
		ranges[14].OffsetInDescriptorsFromTableStart = kDynDbgProbe - kDynPoint;
		ranges[10].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[10].NumDescriptors = 1;
		ranges[10].BaseShaderRegister = 12;
		ranges[10].OffsetInDescriptorsFromTableStart = kDynPointCharSurf - kDynPoint;
		ranges[11].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[11].NumDescriptors = 1;
		ranges[11].BaseShaderRegister = 13;
		ranges[11].OffsetInDescriptorsFromTableStart = kDynPointCharTable - kDynPoint;
		ranges[9].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[9].NumDescriptors = 1;
		ranges[9].BaseShaderRegister = 5;
		ranges[9].OffsetInDescriptorsFromTableStart = kDynPointRemainder - kDynPoint;
		ranges[8].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[8].NumDescriptors = 1;
		ranges[8].BaseShaderRegister = 11;
		ranges[8].OffsetInDescriptorsFromTableStart = kDynPointDepthPrev - kDynPoint;
		ranges[7].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[7].NumDescriptors = 1;
		ranges[7].BaseShaderRegister = 10;
		ranges[7].OffsetInDescriptorsFromTableStart = kDynPointBlueNoise - kDynPoint;
		ranges[5].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[5].NumDescriptors = 1;
		ranges[5].BaseShaderRegister = 4;
		ranges[5].OffsetInDescriptorsFromTableStart = kDynPointWide - kDynPoint;
		ranges[6].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[6].NumDescriptors = 1;
		ranges[6].BaseShaderRegister = 9;
		ranges[6].OffsetInDescriptorsFromTableStart = kDynPointWidePrev - kDynPoint;
		ranges[4].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[4].NumDescriptors = 1;
		ranges[4].BaseShaderRegister = 8;
		ranges[4].OffsetInDescriptorsFromTableStart = kDynPointPrev - kDynPoint;
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[0].NumDescriptors = 2;
		ranges[0].BaseShaderRegister = 1;
		ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[1].NumDescriptors = 2;
		ranges[1].BaseShaderRegister = 0;
		ranges[1].OffsetInDescriptorsFromTableStart = 2;
		ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[2].NumDescriptors = 1;
		ranges[2].BaseShaderRegister = 7;
		ranges[2].OffsetInDescriptorsFromTableStart = kDynWater - kDynPoint;
		ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[3].NumDescriptors = 1;
		ranges[3].BaseShaderRegister = 3;
		ranges[3].OffsetInDescriptorsFromTableStart = kDynWater + 1 - kDynPoint;
		D3D12_DESCRIPTOR_RANGE alphaRanges[2]{};
		alphaRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[0].NumDescriptors = 1;
		alphaRanges[0].BaseShaderRegister = 6;
		alphaRanges[0].OffsetInDescriptorsFromTableStart = 0;
		alphaRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[1].NumDescriptors = kAlphaTextureSlots;
		alphaRanges[1].BaseShaderRegister = 0;
		alphaRanges[1].RegisterSpace = 1;
		alphaRanges[1].OffsetInDescriptorsFromTableStart = 1;
		D3D12_ROOT_PARAMETER params[8]{};
		static_assert(std::extent_v<decltype(params)> == kBudget.Parameters());
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[0].Constants.ShaderRegister = 0;
		params[0].Constants.Num32BitValues = sizeof(PointTraceConstants) / 4;
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[1].Descriptor.ShaderRegister = 0;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable.NumDescriptorRanges = static_cast<UINT>(std::extent_v<decltype(ranges)>);
		params[2].DescriptorTable.pDescriptorRanges = ranges;
		params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[3].Descriptor.ShaderRegister = 3;
		params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[4].Descriptor.ShaderRegister = 2;
		params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[5].Descriptor.ShaderRegister = 4;
		params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[6].Descriptor.ShaderRegister = 5;
		params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[7].DescriptorTable.NumDescriptorRanges = 2;
		params[7].DescriptorTable.pDescriptorRanges = alphaRanges;
		params[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_STATIC_SAMPLER_DESC sampler{};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ShaderRegister = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.NumParameters = kBudget.Parameters();
		rootDesc.pParameters = params;
		rootDesc.NumStaticSamplers = 1;
		rootDesc.pStaticSamplers = &sampler;
		ComPtr<ID3DBlob> blob, error;
		HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
		if (SUCCEEDED(hr))
			NoteRootSignature("point", blob.Get());  // (54e) the self-test root signature record
		if (FAILED(hr) || FAILED(hr = CreateRootSig(blob.Get(), pointRootSignature_, "pointRootSignature_"))) {
			logger::warn("[RayTracing] Point-light root signature failed ({}); point-light shadows unavailable", HrString(hr));
			pointRootSignature_.Reset();
			return false;
		}
		D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = pointRootSignature_.Get();
		psoDesc.CS.pShaderBytecode = g_TracePointLightsCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TracePointLightsCS);
		if (FAILED(hr = CreatePso(psoDesc, pointPipeline_, "pointPipeline_"))) {
			logger::warn("[RayTracing] The point-light ray query shader was rejected by the driver ({}); point-light shadows unavailable", HrString(hr));
			pointPipeline_.Reset();
			pointRootSignature_.Reset();
			return false;
		}
		// (46c) The alpha-tested variant: not fatal (window masks are then left out of the interior scene).
		psoDesc.CS.pShaderBytecode = g_TracePointLightsAlphaCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TracePointLightsAlphaCS);
		if (FAILED(hr = CreatePso(psoDesc, pointAlphaPipeline_, "pointAlphaPipeline_"))) {
			logger::warn("[RayTracing] The alpha-tested point-light ray query shader was rejected by the driver ({}); window masks unavailable", HrString(hr));
			pointAlphaPipeline_.Reset();
		}
		// (D9-56) The new rules' twins (RT_NEW_RULES; [plain, cut-outs]): each compiles the new arm only (R1 / R2 and the R6 table), the two above
		// the old arm only. Made here with the others (never on a visible frame); a twin the driver refuses leaves that variant on the old kernel
		// (logged), which then runs the old rules.
		{
			const std::pair<const BYTE*, SIZE_T> twins[2] = { { g_TracePointLightsRulesCS, sizeof(g_TracePointLightsRulesCS) },
				{ g_TracePointLightsAlphaRulesCS, sizeof(g_TracePointLightsAlphaRulesCS) } };
			for (std::size_t i = 0; i < 2; ++i) {
				psoDesc.CS.pShaderBytecode = twins[i].first;
				psoDesc.CS.BytecodeLength = twins[i].second;
				if (FAILED(hr = CreatePso(psoDesc, pointRulesPipeline_[i], i == 0 ? "pointRulesPipeline_[0]" : "pointRulesPipeline_[1]"))) {
					pointRulesPipeline_[i].Reset();
					logger::warn("[RayTracing] (D9-56) The point-light new-rules ray query shader {} was rejected by the driver ({}); that variant keeps the old rules", i,
						HrString(hr));
				}
			}
		}
		// (53aj) Hair: Own Shadow Rays (TraceHairCS, RT_ALPHA): not fatal (hair then keeps the 53w rule).
		psoDesc.CS.pShaderBytecode = g_TraceHairCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceHairCS);
		if (FAILED(hr = CreatePso(psoDesc, hairPipeline_, "hairPipeline_"))) {
			logger::warn("[RayTracing] The hair shadow ray shader (TraceHairCS) was rejected by the driver ({}); Hair: Own Shadow Rays unavailable", HrString(hr));
			hairPipeline_.Reset();
		}
		// (A2) The hair pass's new-rules twin (RayOriginTable starts and TMin), made here with the others (never on a visible frame): a twin the
		// driver refuses leaves the hair pass on the old kernel (logged; the menu's status says so).
		psoDesc.CS.pShaderBytecode = g_TraceHairRulesCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceHairRulesCS);
		if (FAILED(hr = device_->CreateComputePipelineState(&psoDesc, IID_PPV_ARGS(&hairRulesPipeline_)))) {
			logger::warn("[RayTracing] (A2) The hair new-rules shader (TraceHairRulesCS) was rejected by the driver ({}); hair keeps the old starts", HrString(hr));
			hairRulesPipeline_.Reset();
		}
		// (46f) Its table's null views were written into the staging heap (CreatePipeline) until the textures exist.
		return true;
	}

	bool Backend::EnsureCountPipelines()
	{
		// (S3.1a C5) Count Unanswered Lights: the count variants on the root signatures of their production twins (no root-signature change: the
		// counters are words of the RayCounter UAVs already bound). Created on first use; a failure is kept with its reason (the production
		// shaders go on).
		if (countCreated_)
			return true;
		if (countFailed_)
			return false;
		if (!pointRootSignature_ || !reflectRootSignature_)
			return false;
		struct Variant
		{
			ComPtr<ID3D12PipelineState>* pso;
			ID3D12RootSignature* root;
			const void* code;
			std::size_t size;
			const char* name;
		};
		std::size_t failed = 0;
		const Variant variants[] = {
			{ &countPointPipeline_[0], pointRootSignature_.Get(), g_TracePointLightsCountCS, sizeof(g_TracePointLightsCountCS), "TracePointLightsCountCS" },
			{ &countPointPipeline_[1], pointRootSignature_.Get(), g_TracePointLightsAlphaCountCS, sizeof(g_TracePointLightsAlphaCountCS), "TracePointLightsAlphaCountCS" },
			{ &countPointPipeline_[2], pointRootSignature_.Get(), g_TracePointLightsNearSkipCountCS, sizeof(g_TracePointLightsNearSkipCountCS), "TracePointLightsNearSkipCountCS" },
			{ &countPointPipeline_[3], pointRootSignature_.Get(), g_TracePointLightsNearSkipAlphaCountCS, sizeof(g_TracePointLightsNearSkipAlphaCountCS),
				"TracePointLightsNearSkipAlphaCountCS" },
			{ &countHairPipeline_, pointRootSignature_.Get(), g_TraceHairCountCS, sizeof(g_TraceHairCountCS), "TraceHairCountCS" },
			{ &countReflectPipeline_[0], reflectRootSignature_.Get(), g_TraceReflectMatCountCS, sizeof(g_TraceReflectMatCountCS), "TraceReflectMatCountCS" },
			{ &countReflectPipeline_[1], reflectRootSignature_.Get(), g_TraceReflectMatAlphaCountCS, sizeof(g_TraceReflectMatAlphaCountCS), "TraceReflectMatAlphaCountCS" },
			{ &countReflectPipeline_[2], reflectRootSignature_.Get(), g_TraceReflectMatRulesCountCS, sizeof(g_TraceReflectMatRulesCountCS), "TraceReflectMatRulesCountCS" },
			{ &countReflectPipeline_[3], reflectRootSignature_.Get(), g_TraceReflectMatAlphaRulesCountCS, sizeof(g_TraceReflectMatAlphaRulesCountCS),
				"TraceReflectMatAlphaRulesCountCS" },
		};
		static_assert(std::size(variants) == std::size(countJobs_));
		// (54r F4) Each a task of the compile queue (DiagnosticPso), never made on this thread: until all are in, no count variant runs (the
		// production shaders do; the status says "preparing").
		bool pending = false;
		for (std::size_t i = 0; i < std::size(variants); ++i)
			pending |= DiagnosticPso(countJobs_[i], *variants[i].pso, variants[i].root, variants[i].code, variants[i].size, variants[i].name) == DiagReady::kPending;
		countPreparing_ = pending;
		if (pending)
			return false;
		for (std::size_t i = 0; i < std::size(variants); ++i) {
			const auto& v = variants[i];
			const HRESULT hr = countJobs_[i] ? countJobs_[i]->hr : E_FAIL;
			if (!*v.pso) {
				// (R1/R2 review) A variant the driver rejects leaves out only its own submissions (they take the production shader); the
				// other variants, the old rules' among them, keep counting.
				v.pso->Reset();
				countFailReason_ += std::format("{}{} was rejected by the driver ({})", countFailReason_.empty() ? "" : "; ", v.name, HrString(hr));
				++failed;
			}
		}
		if (failed != 0)
			logger::warn("[RayTracing] Count Unanswered Lights: {} of {} count variants missing ({}); the production shaders go on there", failed,
				std::size(variants), countFailReason_);
		else
			logger::info("[RayTracing] Count Unanswered Lights: the 9 count variants were created");
		countFailed_ = failed == std::size(variants);
		countCreated_ = !countFailed_;
		return countCreated_;
	}

	std::string Backend::CountUnansweredStatus() const
	{
		if (!countWanted_)
			return "off (switch)";
		if (countFailed_)
			return "not running: " + countFailReason_;
		if (countPreparing_)
			return "preparing: the count variants are being compiled in the background (the production shaders run meanwhile)";  // (54r F4)
		if (!countCreated_)
			return "not running: no point-light, hair or reflection trace since it was switched on";
		if (!countPointLast_ && !countReflectLast_)
			return "not running: the last point-light trace used a debug tool's shader, or no trace ran (point lights or reflections off)";
		return std::format("running (point lights and hair: {}; reflection hits: {}){}", countPointLast_ ? "yes" : "no", countReflectLast_ ? "yes" : "no",
			countFailReason_.empty() ? std::string() : "; not counted: " + countFailReason_);
	}

	bool Backend::EnsurePointNearSkip(std::uint32_t a_width, std::uint32_t a_height, bool a_alpha)
	{
		// (50i) Capture Shadow Pipeline Frames: the PL_NEARSKIP pipelines (the point root signature, unchanged: the record goes into a larger
		// buffer bound at the existing root UAV u2, so no root-signature change) and the buffers at the trace's size. Created on the first
		// captured frame; a failure leaves the capture without the record (never the normal trace).
		if (pointNearSkipFailed_ || !pointRootSignature_ || !pointCounter_ || a_width == 0 || a_height == 0)
			return false;
		if (!pointNearSkipPipeline_ || !pointNearSkipAlphaPipeline_) {
			// (54r F4) Tasks of the compile queue (DiagnosticPso): a captured frame before they are in goes without the record.
			const DiagReady plain = DiagnosticPso(nearSkipJobs_[0], pointNearSkipPipeline_, pointRootSignature_.Get(), g_TracePointLightsNearSkipCS,
				sizeof(g_TracePointLightsNearSkipCS), "pointNearSkipPipeline_");
			const DiagReady cut = DiagnosticPso(nearSkipJobs_[1], pointNearSkipAlphaPipeline_, pointRootSignature_.Get(), g_TracePointLightsNearSkipAlphaCS,
				sizeof(g_TracePointLightsNearSkipAlphaCS), "pointNearSkipAlphaPipeline_");
			nearSkipPreparing_ = plain == DiagReady::kPending || cut == DiagReady::kPending;
			if (nearSkipPreparing_)
				return false;
			const HRESULT hr = plain == DiagReady::kFailed ? (nearSkipJobs_[0] ? nearSkipJobs_[0]->hr : E_FAIL) : (nearSkipJobs_[1] ? nearSkipJobs_[1]->hr : E_FAIL);
			if (plain == DiagReady::kFailed || cut == DiagReady::kFailed) {
				logger::warn("[RayTracing] The point-light near-skip capture shader was rejected ({}); captures go on without that record", HrString(hr));
				pointNearSkipPipeline_.Reset();
				pointNearSkipAlphaPipeline_.Reset();
				pointNearSkipFailed_ = true;
				return false;
			}
		}
		if (a_alpha && !pointNearSkipAlphaPipeline_)
			return false;
		if (!pointNearSkip_ || pointNearSkipWidth_ != a_width || pointNearSkipHeight_ != a_height) {
			if (pointNearSkip_)
				Retire(pointNearSkip_, 0, nullptr);
			if (pointNearSkipReadback_)
				Retire(pointNearSkipReadback_, 0, nullptr);
			pointNearSkip_.Reset();
			pointNearSkipReadback_.Reset();
			const std::uint64_t pixels = static_cast<std::uint64_t>(a_width) * a_height;
			pointNearSkip_ = CreateBuffer((kPointNearSkipBase + pixels) * sizeof(std::uint32_t), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
			pointNearSkipReadback_ = CreateBuffer(pixels * sizeof(std::uint32_t), D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
			if (!pointNearSkip_ || !pointNearSkipReadback_) {
				pointNearSkip_.Reset();
				pointNearSkipReadback_.Reset();
				pointNearSkipFailed_ = true;
				logger::warn("[RayTracing] The point-light near-skip capture buffers could not be created; captures go on without that record");
				return false;
			}
			pointNearSkipWidth_ = a_width;
			pointNearSkipHeight_ = a_height;
		}
		return true;
	}

	bool Backend::ReadPointNearSkip(std::uint32_t a_width, std::uint32_t a_height, std::vector<std::uint8_t>& o_words)
	{
		RecScope rec_(recorder_, RecOp::ReadPointNearSkip, a_width, a_height);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (50i) The last PL_NEARSKIP trace's words (after it completed): the slot bits where the word carries that trace's frame tag, else 0
		// (pixels that trace did not reach keep an older frame's word).
		if (!pointNearSkipRecorded_ || !pointNearSkipReadback_ || a_width != pointNearSkipWidth_ || a_height != pointNearSkipHeight_)
			return false;
		const std::size_t pixels = static_cast<std::size_t>(a_width) * a_height;
		void* mapped = nullptr;
		const D3D12_RANGE range{ 0, pixels * sizeof(std::uint32_t) };
		if (FAILED(pointNearSkipReadback_->Map(0, &range, &mapped)) || !mapped)
			return false;
		o_words.resize(pixels * sizeof(std::uint32_t));
		const auto* src = static_cast<const std::uint32_t*>(mapped);
		auto* dst = reinterpret_cast<std::uint32_t*>(o_words.data());
		for (std::size_t i = 0; i < pixels; ++i)
			dst[i] = (src[i] >> 16u) == pointNearSkipTag_ ? (src[i] & 0x3Fu) : 0u;
		const D3D12_RANGE none{ 0, 0 };
		pointNearSkipReadback_->Unmap(0, &none);
		return true;
	}

	void Backend::SetPointFault(std::string a_reason)
	{
		if (pointFault_.empty()) {
			pointFault_ = std::move(a_reason);
			logger::warn("[RayTracing] Point-light shadows: {}", pointFault_);
		}
	}

	bool Backend::EnsurePointTextures(std::uint32_t a_width, std::uint32_t a_height)
	{
		RecScope rec_(recorder_, RecOp::EnsurePointTextures, a_width, a_height);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!PointAvailable() || !depthMask_.resource12)
			return false;
		if (a_width == pointWidth_ && a_height == pointHeight_ && pointVis_.resource12 && pointIdx_.resource12 && pointCounter_ && pointCounterMapped_)
			return true;
		ReleasePointResources();
		if (!CreateSharedTexture(a_width, a_height, kPointFormat, false, true, pointVis_, "RayTracing PointVisibility", false) ||
			!CreateSharedTexture(a_width, a_height, kPointFormat, false, true, pointIdx_, "RayTracing PointSources", false)) {
			pointVis_ = {};
			pointIdx_ = {};
			SetPointFault("could not create its shared textures (see the log)");
			return false;
		}
		pointCounter_ = CreateBuffer(kPointCounterWords * sizeof(std::uint32_t), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
		pointCounterReadback_ = CreateBuffer(sizeof(std::uint32_t) * kPointCounterWords * kContexts, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
		void* mapped = nullptr;
		if (!pointCounter_ || !pointCounterReadback_ || FAILED(pointCounterReadback_->Map(0, nullptr, &mapped)) || !mapped) {
			pointVis_ = {};
			pointIdx_ = {};
			pointCounter_.Reset();
			pointCounterReadback_.Reset();
			SetPointFault("could not create its ray counter");
			return false;
		}
		pointCounterMapped_ = static_cast<const std::uint32_t*>(mapped);
		pointCounterValid_ = false;
		{
			// (47z) Stable Light Choice When the Camera Moves: last frame's PLIdx (D3D12 only). Not fatal: without it the trace reads zeros.
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			desc.Width = a_width;
			desc.Height = a_height;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.Format = kPointFormat;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			const HRESULT hrPrev = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&pointIdxPrev_));
			if (FAILED(hrPrev)) {
				pointIdxPrev_.Reset();
				logger::warn("[RayTracing] Point-light previous sources texture failed ({}); Stable Light Choice When the Camera Moves reads nothing", HrString(hrPrev));
			} else {
				pointIdxPrev_->SetName(L"RayTracing PointSourcesPrev");
				if (ResidencyHigh())
					ApplyResidency(pointIdxPrev_.Get());
			}
		}
		pointWidth_ = a_width;
		pointHeight_ = a_height;
		pointBytes_ = static_cast<std::uint64_t>(a_width) * a_height * (pointIdxPrev_ ? 12 : 8);  // (47z) + last frame's PLIdx
		WritePointDescriptors();
		logger::info("[RayTracing] Point-light textures {}x{}", a_width, a_height);
		return true;
	}

	bool Backend::EnsurePointWaterTextures()
	{
		RecScope rec_(recorder_, RecOp::EnsurePointWaterTextures);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!PointAvailable() || !pointVis_.resource12 || pointWidth_ == 0 || pointHeight_ == 0)
			return false;
		if (PointWaterReady()) {
			D3D11_TEXTURE2D_DESC d{};
			pointWaterDist_.resource11->GetDesc(&d);
			if (d.Width == pointWidth_ && d.Height == pointHeight_)
				return true;
		}
		ReleasePointWaterTextures();
		if (!CreateSharedTexture(pointWidth_, pointHeight_, kPointWaterDistFormat, true, false, pointWaterDist_, "RayTracing PointWaterDistance", false) ||
			!CreateSharedTexture(pointWidth_, pointHeight_, kPointFormat, false, true, pointWaterVis_, "RayTracing PointWaterVisibility", false)) {
			pointWaterDist_ = {};
			pointWaterVis_ = {};
			logger::warn("[RayTracing] Point Light Shadows on Water: could not create its textures; the water keeps the old path");
			return false;
		}
		// No water known yet: distance 0 everywhere (the Water shader never matches it).
		const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
		if (device11_) {
			ComPtr<ID3D11DeviceContext> context11;
			device11_->GetImmediateContext(&context11);
			if (context11)
				context11->ClearUnorderedAccessViewFloat(pointWaterDist_.uav11.Get(), zero);
		}
		pointWaterBytes_ = static_cast<std::uint64_t>(pointWidth_) * pointHeight_ * 8;
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kPointWaterDistFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(pointWaterDist_.resource12.Get(), &srvDesc, StagingCpu(kDynWater));
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kPointFormat;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(pointWaterVis_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynWater + 1));
		logger::info("[RayTracing] Point Light Shadows on Water: textures {}x{}", pointWidth_, pointHeight_);
		return true;
	}

	void Backend::ReleasePointWaterTextures()
	{
		RecScope rec_(recorder_, RecOp::ReleasePointWaterTextures);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (pointWaterDist_.resource12)
			Retire(pointWaterDist_.resource12, 0, nullptr);
		if (pointWaterVis_.resource12)
			Retire(pointWaterVis_.resource12, 0, nullptr);
		pointWaterDist_ = {};
		pointWaterVis_ = {};
		pointWaterBytes_ = 0;
		if (stagingHeap_ && device_) {
			D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
			nullSrv.Format = kPointWaterDistFormat;
			nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullSrv.Texture2D.MipLevels = 1;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynWater));
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = kPointFormat;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynWater + 1));
		}
	}

	bool Backend::EnsureHairLayer(std::uint32_t a_width, std::uint32_t a_height)
	{
		RecScope rec_(recorder_, RecOp::EnsureHairLayer, a_width, a_height);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (53aj) Hair: Own Shadow Rays: the hair layer at render size (the point textures' size: the traced pixels are the same).
		if (!HairPassAvailable() || a_width == 0 || a_height == 0)
			return false;
		if (hairLayer_.resource12) {
			D3D11_TEXTURE2D_DESC d{};
			hairLayer_.resource11->GetDesc(&d);
			if (d.Width == a_width && d.Height == a_height)
				return true;
		}
		// (53ax) A refusal at this size is final until the size or the switches change (ResetHairLayerFailure).
		if (!hairLayerFailure_.empty() && hairLayerFailW_ == a_width && hairLayerFailH_ == a_height)
			return false;
		ReleaseHairLayer();
		lastSharedError_.clear();
		if (!CreateSharedTexture(a_width, a_height, kHairLayerFormat, false, true, hairLayer_, "RayTracing HairLayer", false)) {
			hairLayer_ = {};
			hairLayerFailure_ = lastSharedError_.empty() ? std::string("shared texture refused") : lastSharedError_;
			hairLayerFailW_ = a_width;
			hairLayerFailH_ = a_height;
			logger::warn("[RayTracing] Hair: Own Shadow Rays: could not create the hair layer {}x{} ({}); hair keeps the 53w rule (not retried until the size or the switches change)",
				a_width, a_height, hairLayerFailure_);
			return false;
		}
		hairLayerFailure_.clear();
		hairLayerFailW_ = hairLayerFailH_ = 0;
		// Nothing traced yet: distance 0 everywhere (Lighting never matches it; the frame tag is 0, never a live tag either).
		const UINT zero[4] = { 0, 0, 0, 0 };
		if (device11_) {
			ComPtr<ID3D11DeviceContext> context11;
			device11_->GetImmediateContext(&context11);
			if (context11)
				context11->ClearUnorderedAccessViewUint(hairLayer_.uav11.Get(), zero);
		}
		hairLayerBytes_ = static_cast<std::uint64_t>(a_width) * a_height * 8;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kHairLayerFormat;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(hairLayer_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynPointHair));
		logger::info("[RayTracing] Hair: Own Shadow Rays: hair layer {}x{}", a_width, a_height);
		return true;
	}

	void Backend::ReleaseHairLayer()
	{
		RecScope rec_(recorder_, RecOp::ReleaseHairLayer);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (hairLayer_.resource12)
			Retire(hairLayer_.resource12, 0, nullptr);
		hairLayer_ = {};
		hairLayerBytes_ = 0;
		hairRecorded_ = false;
		if (stagingHeap_ && device_) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = kHairLayerFormat;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointHair));
		}
	}

	void Backend::RecordHairPass(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, const FrameInput& a_input, bool a_pointRoot, bool a_pointFrame,
		bool a_alphaFrame, D3D12_GPU_DESCRIPTOR_HANDLE a_table)
	{
		// (53aj) Hair: Own Shadow Rays (TraceHairCS header). Needs this frame's alpha records (the camera probe takes each hair candidate only where
		// the picture draws it), the TLAS with the characters and the point root signature's resources; a frame without them leaves the hair layer as
		// it is (its tag is then stale: Lighting keeps the 53w rule).
		const HairInput* hair = a_input.hair;
		if (!hair || !HairLayerReady() || !a_alphaFrame || !alphaUv_ || !a_context.alphaInfoBuffer || !a_context.pointBuffer || !pointCounter_ || !tlas_)
			return;
		const bool points = hair->points && a_pointFrame;
		if (!points && !hair->sun)
			return;
		PointTraceConstants constants = hair->constants;
		std::uint32_t flags = 0;
		std::memcpy(&flags, &constants.params[0], sizeof(flags));
		if (!points)
			flags &= ~kHairFlagPoints;
		std::memcpy(&constants.params[0], &flags, sizeof(flags));
		if (a_pointRoot) {
			// PLIdx: the point trace's writes before this pass reads them (same list).
			D3D12_RESOURCE_BARRIER idxUav{};
			idxUav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			idxUav.UAV.pResource = pointIdx_.resource12.Get();
			a_list->ResourceBarrier(1, &idxUav);
		}
		D3D12_RESOURCE_BARRIER pre = Transition(hairLayer_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		a_list->ResourceBarrier(1, &pre);
		TsBegin(a_list, ContextIndex(a_context), Schedule::TsLayout::Pair::kHair);  // (S3.3 C3) after the PLIdx barrier and the layer's transition: exact
		// Every root parameter set here (the point trace may have run the variant without the alpha roots, or the near-skip counter copy at root 4).
		a_list->SetComputeRootSignature(pointRootSignature_.Get());
		// (A2) The new rules' twin when the rules word (params[1] = frame % 1024 + 1024 x word) has Ray Start (R1, word bit 10).
		const bool hairRules = ((static_cast<std::uint32_t>(constants.params[1]) >> 10u) & (1u << 10u)) != 0u && hairRulesPipeline_;
		a_list->SetPipelineState(a_context.pointCounted && countHairPipeline_ ? countHairPipeline_.Get() : (hairRules ? hairRulesPipeline_.Get() : hairPipeline_.Get()));  // (S3.1a C5)
		a_list->SetComputeRoot32BitConstants(0, sizeof(PointTraceConstants) / 4, &constants, 0);
		a_list->SetComputeRootShaderResourceView(1, tlas_->GetGPUVirtualAddress());
		a_list->SetComputeRootDescriptorTable(2, a_table);
		a_list->SetComputeRootShaderResourceView(3, a_context.pointBuffer->GetGPUVirtualAddress());
		a_list->SetComputeRootUnorderedAccessView(4, pointCounter_->GetGPUVirtualAddress());
		a_list->SetComputeRootShaderResourceView(5, a_context.alphaInfoBuffer->GetGPUVirtualAddress());
		a_list->SetComputeRootShaderResourceView(6, alphaUv_->GetGPUVirtualAddress());
		auto alphaTable = descriptorHeap_->GetGPUDescriptorHandleForHeapStart();
		alphaTable.ptr += static_cast<UINT64>(descriptorSize_) * (kAlphaDescriptorBase - 1);
		a_list->SetComputeRootDescriptorTable(7, alphaTable);
		a_list->Dispatch((a_input.renderWidth + 7) / 8, (a_input.renderHeight + 7) / 8, 1);
		D3D12_RESOURCE_BARRIER post = Transition(hairLayer_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
		a_list->ResourceBarrier(1, &post);
		TsEnd(a_list, ContextIndex(a_context), Schedule::TsLayout::Pair::kHair);
		hairRecorded_ = true;
	}

	bool Backend::EnsurePointWideTextures()
	{
		RecScope rec_(recorder_, RecOp::EnsurePointWideTextures);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (48a) Lights per pixel 5 - 6.
		if (!PointAvailable() || !pointVis_.resource12 || pointWidth_ == 0 || pointHeight_ == 0)
			return false;
		if (PointWideReady()) {
			D3D11_TEXTURE2D_DESC d{};
			pointWide_.resource11->GetDesc(&d);
			if (d.Width == pointWidth_ && d.Height == pointHeight_)
				return true;
		}
		ReleasePointWideTextures();
		if (!CreateSharedTexture(pointWidth_, pointHeight_, kPointFormat, false, true, pointWide_, "RayTracing PointWideSlots", false)) {
			pointWide_ = {};
			logger::warn("[RayTracing] Lights per pixel above 4: could not create the slot 4 - 5 texture; 4 lights per pixel are traced");
			return false;
		}
		{
			D3D12_HEAP_PROPERTIES heap{};
			heap.Type = D3D12_HEAP_TYPE_DEFAULT;
			D3D12_RESOURCE_DESC desc{};
			desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			desc.Width = pointWidth_;
			desc.Height = pointHeight_;
			desc.DepthOrArraySize = 1;
			desc.MipLevels = 1;
			desc.Format = kPointFormat;
			desc.SampleDesc.Count = 1;
			desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			const HRESULT hrPrev = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&pointWidePrev_));
			if (FAILED(hrPrev)) {
				pointWidePrev_.Reset();  // not fatal: the sticky selection reads zeros for slots 4 - 5
				logger::warn("[RayTracing] Point-light previous wide slots texture failed ({})", HrString(hrPrev));
			} else {
				pointWidePrev_->SetName(L"RayTracing PointWideSlotsPrev");
				if (ResidencyHigh())
					ApplyResidency(pointWidePrev_.Get());
			}
		}
		pointWideBytes_ = static_cast<std::uint64_t>(pointWidth_) * pointHeight_ * (pointWidePrev_ ? 8 : 4);
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kPointFormat;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(pointWide_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynPointWide));
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kPointFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(pointWidePrev_.Get(), &srvDesc, StagingCpu(kDynPointWidePrev));
		logger::info("[RayTracing] Lights per pixel above 4: slot 4 - 5 textures {}x{} ({})", pointWidth_, pointHeight_,
			std::format("{:.1f} MB", static_cast<double>(pointWideBytes_) / (1024.0 * 1024.0)));
		return true;
	}

	void Backend::ReleasePointWideTextures()
	{
		RecScope rec_(recorder_, RecOp::ReleasePointWideTextures);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (pointWide_.resource12)
			Retire(pointWide_.resource12, 0, nullptr);
		if (pointWidePrev_)
			Retire(pointWidePrev_, 0, nullptr);
		pointWide_ = {};
		pointWidePrev_.Reset();
		pointWideBytes_ = 0;
		if (stagingHeap_ && device_) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = kPointFormat;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointWide));
			D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
			nullSrv.Format = kPointFormat;
			nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullSrv.Texture2D.MipLevels = 1;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynPointWidePrev));
		}
	}

	bool Backend::EnsurePointDepthPrev()
	{
		RecScope rec_(recorder_, RecOp::EnsurePointDepthPrev);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (50l) Stable Light Choice: Same Surface Only. D3D12 only (the trace alone reads it), render area of the point textures.
		if (!PointAvailable() || !pointVis_.resource12 || pointWidth_ == 0 || pointHeight_ == 0)
			return false;
		if (pointDepthPrev_)
			return true;
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
		desc.Width = pointWidth_;
		desc.Height = pointHeight_;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.Format = kDepthMaskFormat;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
		const HRESULT hr = device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&pointDepthPrev_));
		if (FAILED(hr)) {
			pointDepthPrev_.Reset();
			logger::warn("[RayTracing] Point lights: previous depth texture failed ({}); Stable Light Choice: Same Surface Only is not available", HrString(hr));
			return false;
		}
		pointDepthPrev_->SetName(L"RayTracing PointDepthPrev");
		if (ResidencyHigh())
			ApplyResidency(pointDepthPrev_.Get());
		pointDepthPrevValid_ = false;  // nothing copied into it yet
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kDepthMaskFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(pointDepthPrev_.Get(), &srvDesc, StagingCpu(kDynPointDepthPrev));
		logger::info("[RayTracing] Point lights: previous depth texture {}x{} ({:.1f} MB)", pointWidth_, pointHeight_,
			static_cast<double>(PointDepthPrevBytes()) / (1024.0 * 1024.0));
		return true;
	}

	void Backend::ReleasePointDepthPrev()
	{
		RecScope rec_(recorder_, RecOp::ReleasePointDepthPrev);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (pointDepthPrev_)
			Retire(pointDepthPrev_, 0, nullptr);
		pointDepthPrev_.Reset();
		pointDepthPrevValid_ = false;
		if (stagingHeap_ && device_) {
			D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
			nullSrv.Format = kDepthMaskFormat;
			nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullSrv.Texture2D.MipLevels = 1;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynPointDepthPrev));
		}
	}

	bool Backend::EnsurePointRemainderTexture()
	{
		RecScope rec_(recorder_, RecOp::EnsurePointRemainderTexture);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (50n) Remainder Ray (Ratio Estimator): shared with D3D11 (the remainder denoiser reads it), render area of the point textures.
		if (!PointAvailable() || !pointVis_.resource12 || pointWidth_ == 0 || pointHeight_ == 0)
			return false;
		if (PointRemainderReady()) {
			D3D11_TEXTURE2D_DESC d{};
			pointRem_.resource11->GetDesc(&d);
			if (d.Width == pointWidth_ && d.Height == pointHeight_)
				return true;
		}
		ReleasePointRemainderTexture();
		if (!CreateSharedTexture(pointWidth_, pointHeight_, kPointFormat, false, true, pointRem_, "RayTracing PointRemainder", false)) {
			pointRem_ = {};
			logger::warn("[RayTracing] Point lights: could not create the remainder-ray texture; Remainder Ray is not available");
			return false;
		}
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kPointFormat;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(pointRem_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynPointRemainder));
		logger::info("[RayTracing] Point lights: remainder-ray texture {}x{} ({:.1f} MB)", pointWidth_, pointHeight_,
			static_cast<double>(PointRemainderBytes()) / (1024.0 * 1024.0));
		return true;
	}

	void Backend::ReleasePointRemainderTexture()
	{
		RecScope rec_(recorder_, RecOp::ReleasePointRemainderTexture);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (pointRem_.resource12)
			Retire(pointRem_.resource12, 0, nullptr);
		pointRem_ = {};
		if (stagingHeap_ && device_) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = kPointFormat;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointRemainder));
		}
	}

	bool Backend::EnsurePointBandTexture()
	{
		// (R6, spec-r6-r8 2.4) The band weights: shared with D3D11 (PointResolveCS reads them), render area of the point textures. Not recorded
		// by the pair recorder: only the new arm creates it (the replay makes it itself for --switch r6=on).
		if (!PointAvailable() || !pointVis_.resource12 || pointWidth_ == 0 || pointHeight_ == 0)
			return false;
		if (PointBandReady()) {
			D3D11_TEXTURE2D_DESC d{};
			pointBand_.resource11->GetDesc(&d);
			if (d.Width == pointWidth_ && d.Height == pointHeight_)
				return true;
		}
		ReleasePointBandTexture();
		if (!CreateSharedTexture(pointWidth_, pointHeight_, DXGI_FORMAT_R32_UINT, false, true, pointBand_, "RayTracing PointBand", false)) {
			pointBand_ = {};
			logger::warn("[RayTracing] Point lights: could not create the band-weight texture; New Rules: Light Selection is not available");
			return false;
		}
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R32_UINT;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(pointBand_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynPointBand));
		logger::info("[RayTracing] Point lights: band-weight texture {}x{} ({:.1f} MB)", pointWidth_, pointHeight_, static_cast<double>(PointBandBytes()) / (1024.0 * 1024.0));
		return true;
	}

	void Backend::ReleasePointBandTexture()
	{
		if (pointBand_.resource12)
			Retire(pointBand_.resource12, 0, nullptr);
		pointBand_ = {};
		if (stagingHeap_ && device_) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = DXGI_FORMAT_R32_UINT;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPointBand));
		}
	}

	void Backend::ReleasePointResources()
	{
		RecScope rec_(recorder_, RecOp::ReleasePointResources);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		ReleasePointWaterTextures();  // (47i) sized like them
		ReleasePointWideTextures();   // (48a) likewise
		ReleasePointRemainderTexture();  // (50n) likewise
		ReleasePointBandTexture();  // (R6) likewise
		ReleaseHairLayer();  // (53aj) likewise
		// A submission in flight may still use them: D3D12 keeps them until it is done.
		if (pointVis_.resource12)
			Retire(pointVis_.resource12, 0, nullptr);
		if (pointIdx_.resource12)
			Retire(pointIdx_.resource12, 0, nullptr);
		if (pointIdxPrev_)  // (47z)
			Retire(pointIdxPrev_, 0, nullptr);
		pointIdxPrev_.Reset();
		ReleasePointDepthPrev();  // (50l) sized like them
		if (pointCounterReadback_ && pointCounterMapped_)
			pointCounterReadback_->Unmap(0, nullptr);
		pointCounterMapped_ = nullptr;
		if (pointCounter_)
			Retire(pointCounter_, 0, nullptr);
		if (pointCounterReadback_)
			Retire(pointCounterReadback_, 0, nullptr);
		if (pointNearSkip_)  // (50i)
			Retire(pointNearSkip_, 0, nullptr);
		if (pointNearSkipReadback_)
			Retire(pointNearSkipReadback_, 0, nullptr);
		pointNearSkip_.Reset();
		pointNearSkipReadback_.Reset();
		pointNearSkipRecorded_ = false;
		pointCounter_.Reset();
		pointCounterReadback_.Reset();
		pointVis_ = {};
		pointIdx_ = {};
		pointWidth_ = pointHeight_ = 0;
		pointBytes_ = 0;
		pointCounterValid_ = false;
		for (auto& context : contexts_)
			context.pointPending = false;
		stats_.pointRaysPerFrame = -1;
		stats_.pointWaterRaysPerFrame = -1;  // (47j)
		stats_.pointTracedPixelsPerFrame = stats_.pointExtraPixelsPerFrame = stats_.pointExtraWideWantPerFrame = -1;  // (48c)
		stats_.pointExtraWideWantTrace = 0;  // (50f)
		stats_.lastPointGpuMs = -1.0f;
		if (stagingHeap_ && device_) {
			// Back to null views (staging: the blocks of submissions in flight keep what they were recorded with).
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = kPointFormat;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPoint + 2));
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynPoint + 3));
			D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};  // (47z)
			nullSrv.Format = kPointFormat;
			nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullSrv.Texture2D.MipLevels = 1;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynPointPrev));
		}
	}

	void Backend::WritePointDescriptors()
	{
		if (!stagingHeap_ || !pointPipeline_)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kDepthMaskFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(depthMask_.resource12.Get(), &srvDesc, StagingCpu(kDynPoint));
		srvDesc.Format = kVisibilityFormat;
		device_->CreateShaderResourceView(visibility_.resource12.Get(), &srvDesc, StagingCpu(kDynPoint + 1));  // the sun trace (the sun gate)
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kPointFormat;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(pointVis_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynPoint + 2));
		device_->CreateUnorderedAccessView(pointIdx_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynPoint + 3));
		// (47z) Last frame's PLIdx (t8; null view without the copy texture).
		srvDesc.Format = kPointFormat;
		device_->CreateShaderResourceView(pointIdxPrev_.Get(), &srvDesc, StagingCpu(kDynPointPrev));
	}


	// (50b) Point Light Shadows > Blue-Noise Sampling.
	bool Backend::EnsurePointBlueNoise()
	{
		RecScope rec_(recorder_, RecOp::EnsurePointBlueNoise);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (pointBlueNoise_)
			return true;
		if (pointBlueNoiseFailed_ || !device_ || !pointPipeline_)
			return false;
		// Skylighting's asset (DirectX 10 DDS header: RGBA8, 2D, 64 slices of 128 x 128, one mip), as one raw buffer in the file's own layout.
		static constexpr const wchar_t* kPath = L"Data\\Shaders\\Skylighting\\SpatiotemporalBlueNoise\\stbn_vec3_2Dx1D_128x128x64.dds";
		static constexpr std::uint32_t kSize = 128, kSlices = 64, kHeaderBytes = 4 + 124 + 20;
		auto fail = [&](const std::string& a_why) {
			pointBlueNoiseFailed_ = true;
			logger::warn("[RayTracing] Point lights: Blue-Noise Sampling unavailable ({}); the 50a sampling pattern is used", a_why);
			return false;
		};
		std::vector<std::uint8_t> file;
		{
			std::ifstream in(kPath, std::ios::binary);
			if (!in)
				return fail("Data\\Shaders\\Skylighting\\SpatiotemporalBlueNoise\\stbn_vec3_2Dx1D_128x128x64.dds not found");
			file.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		}
		auto u32 = [&](std::size_t a_offset) {
			std::uint32_t v = 0;
			std::memcpy(&v, file.data() + a_offset, sizeof(v));
			return v;
		};
		if (file.size() < kHeaderBytes + kPointBlueNoiseBytes || std::memcmp(file.data(), "DDS ", 4) != 0 || std::memcmp(file.data() + 84, "DX10", 4) != 0 ||
			u32(12) != kSize || u32(16) != kSize || u32(28) > 1u || u32(128) != static_cast<std::uint32_t>(DXGI_FORMAT_R8G8B8A8_UNORM) || u32(132) != 3u ||
			u32(140) != kSlices)
			return fail("unexpected file layout");
		auto buffer = CreateBuffer(kPointBlueNoiseBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON, false);
		auto upload = CreateBuffer(kPointBlueNoiseBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
		void* mapped = nullptr;
		if (!buffer || !upload || FAILED(upload->Map(0, nullptr, &mapped)) || !mapped)
			return fail("its buffers could not be created");
		std::memcpy(mapped, file.data() + kHeaderBytes, kPointBlueNoiseBytes);
		upload->Unmap(0, nullptr);
		buffer->SetName(L"CS RayTracing point blue noise");
		pointBlueNoise_ = std::move(buffer);
		pointBlueNoiseUpload_ = std::move(upload);
		pointBlueNoiseCopyPending_ = true;
		pointBlueNoiseRetirePending_ = false;
		// (50d) Its raw view in the point table (t10). Blocks published from now on reference it; the copy goes out in the next point
		// list before its trace (RecordPointTrace), and every later list on our queue orders after that one.
		D3D12_SHADER_RESOURCE_VIEW_DESC rawSrv{};
		rawSrv.Format = DXGI_FORMAT_R32_TYPELESS;
		rawSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		rawSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		rawSrv.Buffer.NumElements = static_cast<UINT>(kPointBlueNoiseBytes / 4);
		rawSrv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		device_->CreateShaderResourceView(pointBlueNoise_.Get(), &rawSrv, StagingCpu(kDynPointBlueNoise));
		logger::info("[RayTracing] Point lights: blue noise {}x{}x{} loaded", kSize, kSize, kSlices);
		return true;
	}
	bool Backend::EnsurePointBuffer(CommandContext& a_context, std::uint32_t a_bytes)
	{
		if (a_context.pointBuffer && a_context.pointMapped && a_context.pointCapacity >= a_bytes)
			return true;
		if (a_context.pointBuffer) {
			if (a_context.pointMapped)
				a_context.pointBuffer->Unmap(0, nullptr);
			Retire(a_context.pointBuffer, 0, nullptr);
		}
		a_context.pointBuffer.Reset();
		a_context.pointMapped = nullptr;
		a_context.pointCapacity = 0;
		auto buffer = CreateBuffer(a_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
		void* mapped = nullptr;
		if (!buffer || FAILED(buffer->Map(0, nullptr, &mapped)) || !mapped)
			return false;
		a_context.pointBuffer = buffer;
		a_context.pointMapped = mapped;
		a_context.pointCapacity = a_bytes;
		return true;
	}

	void Backend::StageNullReflectLamps()
	{
		if (!stagingHeap_ || !device_)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
		nullSrv.Format = DXGI_FORMAT_UNKNOWN;
		nullSrv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		nullSrv.Buffer.NumElements = 1;
		nullSrv.Buffer.StructureByteStride = 16;
		device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynReflectLamps));
	}

	void Backend::StageReflectLamps(CommandContext& a_context, const FrameInput& a_input)
	{
		// (53h) Shadows for Off-screen Hits: this frame's lamp list into the context's upload buffer (the context is recorded only once its
		// last submission completed, so the GPU no longer reads it), its SRV into the staging slot; PublishDescriptors copies it into the block.
		const auto* reflect = a_input.reflect;
		const std::uint32_t words = reflect && reflect->lampWords ? reflect->lampWordCount : 0u;
		if (words < 4 || (words & 3u) != 0) {
			StageNullReflectLamps();
			return;
		}
		const std::uint32_t bytes = words * 4u;
		if (!a_context.reflectLampBuffer || !a_context.reflectLampMapped || a_context.reflectLampCapacity < bytes) {
			if (a_context.reflectLampBuffer) {
				if (a_context.reflectLampMapped)
					a_context.reflectLampBuffer->Unmap(0, nullptr);
				Retire(a_context.reflectLampBuffer, 0, nullptr);
			}
			a_context.reflectLampBuffer.Reset();
			a_context.reflectLampMapped = nullptr;
			a_context.reflectLampCapacity = 0;
			const std::uint32_t capacity = std::max(bytes, 16u * 1024u);
			auto buffer = CreateBuffer(capacity, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
			void* mapped = nullptr;
			if (!buffer || FAILED(buffer->Map(0, nullptr, &mapped)) || !mapped) {
				StageNullReflectLamps();
				return;
			}
			a_context.reflectLampBuffer = buffer;
			a_context.reflectLampMapped = mapped;
			a_context.reflectLampCapacity = capacity;
		}
		std::memcpy(a_context.reflectLampMapped, reflect->lampWords, bytes);
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_UNKNOWN;
		srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Buffer.FirstElement = 0;
		srv.Buffer.NumElements = words / 4u;
		srv.Buffer.StructureByteStride = 16;
		device_->CreateShaderResourceView(a_context.reflectLampBuffer.Get(), &srv, StagingCpu(kDynReflectLamps));
	}

	// ---------------------------------------------------------------------------------------------
	// (53z) Ray-tracing occluder diagnostics (RayProbe.h, Shaders/DebugTools.hlsli)
	// ---------------------------------------------------------------------------------------------

	void Backend::StageNullDebugTools()
	{
		if (!stagingHeap_ || !device_)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC nullRaw{};
		nullRaw.Format = DXGI_FORMAT_R32_TYPELESS;
		nullRaw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		nullRaw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		nullRaw.Buffer.NumElements = 1;
		nullRaw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		device_->CreateShaderResourceView(nullptr, &nullRaw, StagingCpu(kDynDbgTable));
		D3D12_UNORDERED_ACCESS_VIEW_DESC nullTexture{};
		nullTexture.Format = DXGI_FORMAT_R32G32_UINT;
		nullTexture.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(nullptr, nullptr, &nullTexture, StagingCpu(kDynDbgPixel));
		D3D12_UNORDERED_ACCESS_VIEW_DESC nullRawUav{};
		nullRawUav.Format = DXGI_FORMAT_R32_TYPELESS;
		nullRawUav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		nullRawUav.Buffer.NumElements = 1;
		nullRawUav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		device_->CreateUnorderedAccessView(nullptr, nullptr, &nullRawUav, StagingCpu(kDynDbgProbe));
	}

	bool Backend::EnsureDebugTools(std::uint32_t a_width, std::uint32_t a_height)
	{
		// The debug variants (same root signatures), the probe buffers once, the per-pixel texture at the shared textures' size. A failure turns the
		// tools off for the session (logged); the traces go on with their normal variants.
		if (dbgFailed_ || !device_ || a_width == 0 || a_height == 0)
			return false;
		if (!dbgPipelinesMade_) {
			// (54r F4) The debug variants are tasks of the compile queue (DiagnosticPso), never made on this thread (a first diagnostic view used to
			// stall the game for the driver's compile). Until all six are in, this frame runs the production variants and the view says "preparing".
			struct Variant
			{
				ID3D12RootSignature* root;
				const void* code;
				std::size_t size;
				ComPtr<ID3D12PipelineState>* pipeline;
				const char* name;
			};
			const Variant variants[] = {
				{ rootSignature_.Get(), g_TraceShadowsDebugCS, sizeof(g_TraceShadowsDebugCS), &dbgSunPipeline_, "sun" },
				{ rootSignature_.Get(), g_TraceShadowsDebugAlphaCS, sizeof(g_TraceShadowsDebugAlphaCS), &dbgSunAlphaPipeline_, "sun (cut-outs)" },
				{ rootSignature_.Get(), g_TraceShadowsDebugCharCS, sizeof(g_TraceShadowsDebugCharCS), &dbgSunCharPipeline_, "sun (characters)" },
				{ rootSignature_.Get(), g_TraceShadowsDebugCharAlphaCS, sizeof(g_TraceShadowsDebugCharAlphaCS), &dbgSunCharAlphaPipeline_, "sun (characters, cut-outs)" },
				{ pointRootSignature_.Get(), g_TracePointLightsDebugCS, sizeof(g_TracePointLightsDebugCS), &dbgPointPipeline_, "point-light" },
				{ pointRootSignature_.Get(), g_TracePointLightsDebugAlphaCS, sizeof(g_TracePointLightsDebugAlphaCS), &dbgPointAlphaPipeline_, "point-light (cut-outs)" },
			};
			static_assert(std::size(variants) == std::size(dbgJobs_));
			bool pending = false;
			for (std::size_t i = 0; i < std::size(variants); ++i)
				if (variants[i].root)  // no root signature: that trace has no debug variant
					pending |= DiagnosticPso(dbgJobs_[i], *variants[i].pipeline, variants[i].root, variants[i].code, variants[i].size, variants[i].name) == DiagReady::kPending;
			dbgPreparing_ = pending;
			if (pending)
				return false;
			dbgPipelinesMade_ = true;
			for (std::size_t i = 0; i < std::size(variants); ++i)
				if (variants[i].root && !*variants[i].pipeline)
					logger::warn("[RayTracing] Diagnostics: the {} debug variant was rejected by the driver ({}); that trace runs without the debug tools", variants[i].name,
						HrString(dbgJobs_[i] ? dbgJobs_[i]->hr : E_FAIL));
			if (!dbgSunPipeline_ && !dbgPointPipeline_) {
				logger::warn("[RayTracing] Diagnostics: no debug variant was accepted; the debug tools stay off this session");
				dbgFailed_ = true;
				return false;
			}
			logger::info("[RayTracing] Diagnostics: debug variants ready (sun {}, point lights {})", dbgSunPipeline_ ? "yes" : "no", dbgPointPipeline_ ? "yes" : "no");
		}
		if (!dbgProbe_ || !dbgProbeReadback_ || !dbgZero_) {
			dbgProbe_ = CreateBuffer(RayProbe::kProbeBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
			dbgProbeReadback_ = CreateBuffer(RayProbe::kProbeBytes + kDbgPixelSlots * kDbgPixelSlotBytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
			dbgZero_ = CreateBuffer(RayProbe::kProbeBytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
			void* zero = nullptr;
			if (dbgZero_ && SUCCEEDED(dbgZero_->Map(0, nullptr, &zero)) && zero) {
				std::memset(zero, 0, RayProbe::kProbeBytes);
				dbgZero_->Unmap(0, nullptr);
			} else
				dbgZero_.Reset();
			if (dbgProbe_)
				dbgProbe_->SetName(L"CS RayTracing debug probe record");
			if (!dbgProbe_ || !dbgProbeReadback_ || !dbgZero_) {
				logger::warn("[RayTracing] Diagnostics: the probe buffers could not be created; the debug tools stay off this session");
				dbgFailed_ = true;
				return false;
			}
		}
		if (!dbgPixel_.resource12 || dbgPixelWidth_ != a_width || dbgPixelHeight_ != a_height || (dbgPixelFour_ && dbgPixelFormat_ != DXGI_FORMAT_R32G32B32A32_UINT)) {
			if (dbgPixel_.resource12)
				Retire(dbgPixel_.resource12, 0, nullptr);
			dbgPixel_ = {};
			dbgPixelWidth_ = dbgPixelHeight_ = 0;
			// R32G32_UINT where it is shareable, else the four-channel format (the shader writes .xy of either).
			dbgPixelFormat_ = dbgPixelFour_ ? DXGI_FORMAT_R32G32B32A32_UINT : DXGI_FORMAT_R32G32_UINT;
			bool made = CreateSharedTexture(a_width, a_height, dbgPixelFormat_, true, true, dbgPixel_, "RayTracing DebugPixel", false);
			if (!made) {
				dbgPixel_ = {};
				dbgPixelFormat_ = DXGI_FORMAT_R32G32B32A32_UINT;
				made = CreateSharedTexture(a_width, a_height, dbgPixelFormat_, true, true, dbgPixel_, "RayTracing DebugPixel", false);
			}
			if (!made) {
				dbgPixel_ = {};
				logger::warn("[RayTracing] Diagnostics: the per-pixel debug texture could not be created; the debug tools stay off this session");
				dbgFailed_ = true;
				return false;
			}
			dbgPixelWidth_ = a_width;
			dbgPixelHeight_ = a_height;
			const UINT zero[4] = { 0, 0, 0, 0 };
			context11_->ClearUnorderedAccessViewUint(dbgPixel_.uav11.Get(), zero);  // before this frame's ready signal: ordered before the trace
			logger::info("[RayTracing] Diagnostics: per-pixel debug texture {}x{} (format {})", a_width, a_height, static_cast<int>(dbgPixelFormat_));
		}
		return true;
	}

	std::function<std::vector<SelfTestReport::Item>()> Backend::SelfTestLazyJob()
	{
		// (54e) The device self-test: the pipeline states made on first use (Capture Shadow Pipeline Frames' near-skip record, the 53z debug variants).
		// Made ones are reported as they are; the others are created with the same root signatures and dropped. Creating them takes seconds (about
		// 2.8 s on an RTX 4070 Ti SUPER, warm driver cache), so this runs on a worker thread (pipeline creation is free-threaded; the job holds its
		// own references to the device and root signatures, and the bytecode is static).
		struct Entry
		{
			const char* name;
			bool made;
			ComPtr<ID3D12RootSignature> root;
			const void* code;
			std::size_t size;
		};
		std::vector<Entry> entries = {
			{ "point near-skip", pointNearSkipPipeline_ != nullptr, pointRootSignature_, g_TracePointLightsNearSkipCS, sizeof(g_TracePointLightsNearSkipCS) },
			{ "point near-skip cut-outs", pointNearSkipAlphaPipeline_ != nullptr, pointRootSignature_, g_TracePointLightsNearSkipAlphaCS, sizeof(g_TracePointLightsNearSkipAlphaCS) },
			{ "debug sun", dbgSunPipeline_ != nullptr, rootSignature_, g_TraceShadowsDebugCS, sizeof(g_TraceShadowsDebugCS) },
			{ "debug sun cut-outs", dbgSunAlphaPipeline_ != nullptr, rootSignature_, g_TraceShadowsDebugAlphaCS, sizeof(g_TraceShadowsDebugAlphaCS) },
			{ "debug sun characters", dbgSunCharPipeline_ != nullptr, rootSignature_, g_TraceShadowsDebugCharCS, sizeof(g_TraceShadowsDebugCharCS) },
			{ "debug sun characters cut-outs", dbgSunCharAlphaPipeline_ != nullptr, rootSignature_, g_TraceShadowsDebugCharAlphaCS, sizeof(g_TraceShadowsDebugCharAlphaCS) },
			{ "debug point", dbgPointPipeline_ != nullptr, pointRootSignature_, g_TracePointLightsDebugCS, sizeof(g_TracePointLightsDebugCS) },
			{ "debug point cut-outs", dbgPointAlphaPipeline_ != nullptr, pointRootSignature_, g_TracePointLightsDebugAlphaCS, sizeof(g_TracePointLightsDebugAlphaCS) },
		};
		// (54o) The automatic run (a loading screen's black frames) makes none of them: diagnostic pipelines are made only when the user turns that
		// diagnostic on, or runs the self-test (Run Self-Test Again), as tasks of the one compile queue.
		return [device = device_, entries = std::move(entries), compile = selfTestCompilesDiagnostics_]() {
			std::vector<SelfTestReport::Item> items;
			for (const auto& e : entries) {
				if (e.made) {
					items.push_back({ e.name, true, "made" });
					continue;
				}
				if (!compile) {
					items.push_back({ e.name, true, "not made (a diagnostic: made when it is turned on, or by Run Self-Test Again)" });
					continue;
				}
				if (!e.root) {
					items.push_back({ e.name, false, "no root signature" });
					continue;
				}
				D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
				desc.pRootSignature = e.root.Get();
				desc.CS.pShaderBytecode = e.code;
				desc.CS.BytecodeLength = e.size;
				ComPtr<ID3D12PipelineState> pipeline;
				const HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline));  // RT_PSO_HELPER: the self-test worker (its own device reference; reported in the self-test)
				items.push_back({ e.name, SUCCEEDED(hr), SUCCEEDED(hr) ? "created for the test" : std::format("rejected ({})", HrString(hr)) });
			}
			return items;
		};
	}

	bool Backend::StageDebugTools(CommandContext& a_context, const FrameInput& a_input)
	{
		// This frame's class table (built by the instance loop) with its header into the context's upload buffer, and the three views into the
		// staging slots (PublishDescriptors copies them into the block).
		if (dbgTable_.size() < RayProbe::kTableHeaderWords)
			return false;
		const bool probe = a_input.debugTools.probe && !dbgProbeInFlight_;
		dbgTable_[RayProbe::kTableWordMode] = a_input.debugTools.mode & (probe ? ~0u : ~0x100u);
		dbgTable_[RayProbe::kTableWordPixel] = (a_input.debugTools.probeX & 0xFFFFu) | ((a_input.debugTools.probeY & 0xFFFFu) << 16);
		dbgTable_[RayProbe::kTableWordSerial] = a_input.debugTools.serial;
		const std::uint32_t words = static_cast<std::uint32_t>(dbgTable_.size());
		if (!a_context.dbgTableBuffer || !a_context.dbgTableMapped || a_context.dbgTableCapacity < words) {
			if (a_context.dbgTableBuffer) {
				if (a_context.dbgTableMapped)
					a_context.dbgTableBuffer->Unmap(0, nullptr);
				Retire(a_context.dbgTableBuffer, 0, nullptr);
			}
			a_context.dbgTableBuffer.Reset();
			a_context.dbgTableMapped = nullptr;
			a_context.dbgTableCapacity = 0;
			const std::uint32_t capacity = std::bit_ceil(std::max(words, 4096u));
			auto buffer = CreateBuffer(static_cast<std::uint64_t>(capacity) * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
			void* mapped = nullptr;
			if (!buffer || FAILED(buffer->Map(0, nullptr, &mapped)) || !mapped)
				return false;
			buffer->SetName(L"CS RayTracing debug class table");
			a_context.dbgTableBuffer = buffer;
			a_context.dbgTableMapped = mapped;
			a_context.dbgTableCapacity = capacity;
		}
		std::memcpy(a_context.dbgTableMapped, dbgTable_.data(), static_cast<std::size_t>(words) * 4);
		D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
		raw.Format = DXGI_FORMAT_R32_TYPELESS;
		raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		raw.Buffer.NumElements = words;
		device_->CreateShaderResourceView(a_context.dbgTableBuffer.Get(), &raw, StagingCpu(kDynDbgTable));
		D3D12_UNORDERED_ACCESS_VIEW_DESC pixel{};
		pixel.Format = dbgPixelFormat_;
		pixel.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(dbgPixel_.resource12.Get(), nullptr, &pixel, StagingCpu(kDynDbgPixel));
		D3D12_UNORDERED_ACCESS_VIEW_DESC record{};
		record.Format = DXGI_FORMAT_R32_TYPELESS;
		record.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		record.Buffer.NumElements = RayProbe::kProbeWords;
		record.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		device_->CreateUnorderedAccessView(dbgProbe_.Get(), nullptr, &record, StagingCpu(kDynDbgProbe));
		return true;
	}

	void Backend::RecordDebugPixelBarrier(ID3D12GraphicsCommandList4* a_list, bool a_toUav)
	{
		const D3D12_RESOURCE_BARRIER barrier = a_toUav ? Transition(dbgPixel_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) :
		                                                 Transition(dbgPixel_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
		a_list->ResourceBarrier(1, &barrier);
	}

	void Backend::RecordProbePixelCopy(ID3D12GraphicsCommandList4* a_list, ID3D12Resource* a_texture, D3D12_RESOURCE_STATES a_state, std::uint32_t a_slot,
		std::uint32_t a_x, std::uint32_t a_y)
	{
		// One texel of a production output (RGBA8) into its placed footprint after the record (512-byte aligned, 256-byte rows).
		if (!a_texture || !dbgProbeReadback_ || a_slot >= kDbgPixelSlots)
			return;
		const D3D12_RESOURCE_DESC desc = a_texture->GetDesc();
		if (a_x >= desc.Width || a_y >= desc.Height)
			return;
		const D3D12_RESOURCE_BARRIER pre = Transition(a_texture, a_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
		a_list->ResourceBarrier(1, &pre);
		D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
		dst.pResource = dbgProbeReadback_.Get();
		dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
		dst.PlacedFootprint.Offset = RayProbe::kProbeBytes + static_cast<UINT64>(a_slot) * kDbgPixelSlotBytes;
		dst.PlacedFootprint.Footprint.Format = desc.Format;
		dst.PlacedFootprint.Footprint.Width = 1;
		dst.PlacedFootprint.Footprint.Height = 1;
		dst.PlacedFootprint.Footprint.Depth = 1;
		dst.PlacedFootprint.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
		src.pResource = a_texture;
		src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
		src.SubresourceIndex = 0;
		D3D12_BOX box{ a_x, a_y, 0, a_x + 1, a_y + 1, 1 };
		a_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
		const D3D12_RESOURCE_BARRIER post = Transition(a_texture, D3D12_RESOURCE_STATE_COPY_SOURCE, a_state);
		a_list->ResourceBarrier(1, &post);
		switch (a_slot) {
		case kDbgSlotPLVis:
			dbgProbeRecording_.plVis.valid = true;
			break;
		case kDbgSlotPLIdx:
			dbgProbeRecording_.plIdx.valid = true;
			break;
		case kDbgSlotPLWide:
			dbgProbeRecording_.plWide.valid = true;
			break;
		case kDbgSlotPLRem:
			dbgProbeRecording_.plRem.valid = true;
			break;
		default:
			dbgProbeRecording_.sunVis.valid = true;
			break;
		}
	}

	void Backend::RecordProbeRecordCopy(ID3D12GraphicsCommandList4* a_list, std::uint32_t a_firstWord, std::uint32_t a_words)
	{
		if (!dbgProbe_ || !dbgProbeReadback_)
			return;
		const D3D12_RESOURCE_BARRIER pre = Transition(dbgProbe_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		a_list->ResourceBarrier(1, &pre);
		a_list->CopyBufferRegion(dbgProbeReadback_.Get(), static_cast<UINT64>(a_firstWord) * 4, dbgProbe_.Get(), static_cast<UINT64>(a_firstWord) * 4,
			static_cast<UINT64>(a_words) * 4);
		const D3D12_RESOURCE_BARRIER post = Transition(dbgProbe_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		a_list->ResourceBarrier(1, &post);
	}

	void Backend::CollectDebugProbe(std::size_t a_index)
	{
		auto& context = contexts_[a_index];
		if (!context.probePending)
			return;
		context.probePending = false;
		dbgProbeInFlight_ = false;
		if (!dbgProbeReadback_)
			return;
		void* mapped = nullptr;
		const std::size_t bytes = RayProbe::kProbeBytes + kDbgPixelSlots * kDbgPixelSlotBytes;
		const D3D12_RANGE range{ 0, bytes };
		if (FAILED(dbgProbeReadback_->Map(0, &range, &mapped)) || !mapped)
			return;
		auto& capture = dbgProbeRecording_;
		capture.words.resize(RayProbe::kProbeWords);
		std::memcpy(capture.words.data(), mapped, RayProbe::kProbeBytes);
		auto texel = [&](RayProbe::PixelReadback& o_pixel, std::uint32_t a_slot) {
			if (o_pixel.valid)
				std::memcpy(o_pixel.rgba.data(), static_cast<const std::byte*>(mapped) + RayProbe::kProbeBytes + a_slot * kDbgPixelSlotBytes, 4);
		};
		texel(capture.plVis, kDbgSlotPLVis);
		texel(capture.plIdx, kDbgSlotPLIdx);
		texel(capture.plWide, kDbgSlotPLWide);
		texel(capture.plRem, kDbgSlotPLRem);
		texel(capture.sunVis, kDbgSlotSun);
		const D3D12_RANGE none{ 0, 0 };
		dbgProbeReadback_->Unmap(0, &none);
		dbgProbeResult_ = std::move(capture);
		capture = {};
		dbgProbeReady_ = true;
	}

	bool Backend::TakeProbeResult(RayProbe::Capture& o_capture)
	{
		RecScope rec_(recorder_, RecOp::TakeProbeResult);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!dbgProbeReady_)
			return false;
		dbgProbeReady_ = false;
		o_capture = std::move(dbgProbeResult_);
		dbgProbeResult_ = {};
		return true;
	}

	void Backend::ReleaseDebugTools()
	{
		RecScope rec_(recorder_, RecOp::ReleaseDebugTools);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (dbgPixel_.resource12)
			Retire(dbgPixel_.resource12, 0, nullptr);
		dbgPixel_ = {};
		dbgPixelWidth_ = dbgPixelHeight_ = 0;
		dbgPixelView_ = 0;
		for (auto& context : contexts_) {
			if (context.dbgTableBuffer) {
				if (context.dbgTableMapped)
					context.dbgTableBuffer->Unmap(0, nullptr);
				Retire(context.dbgTableBuffer, 0, nullptr);
			}
			context.dbgTableBuffer.Reset();
			context.dbgTableMapped = nullptr;
			context.dbgTableCapacity = 0;
			context.probePending = false;
		}
		if (dbgProbe_)
			Retire(dbgProbe_, 0, nullptr);
		if (dbgProbeReadback_)
			Retire(dbgProbeReadback_, 0, nullptr);
		if (dbgZero_)
			Retire(dbgZero_, 0, nullptr);
		dbgProbe_.Reset();
		dbgProbeReadback_.Reset();
		dbgZero_.Reset();
		dbgProbeInFlight_ = dbgProbeReady_ = false;
		dbgProbeRecording_ = {};
		dbgProbeResult_ = {};
		dbgTable_.clear();
		dbgTable_.shrink_to_fit();
		StageNullDebugTools();
	}

	void Backend::RecordPointTrace(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame,
		D3D12_GPU_DESCRIPTOR_HANDLE a_table)
	{
		// (46b) After the sun trace, in the same list: depth stays readable, the point textures are in UAV state
		// (the caller's barriers). The sources were copied into this context's upload buffer.
		const auto& pl = *a_input.pointLights;
		const UINT queryBase = static_cast<UINT>(Schedule::TsLayout::Point(kContexts, a_index));
		if (timestampHeap_)
			a_list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase);
		// (46c) The alpha-tested variant only when asked (interiors), the frame holds alpha-tested instances and their
		// records are in this context's copy (a_alphaFrame); every other frame runs exactly the 46b shader (cut-outs culled).
		const bool alpha = pl.alpha && a_alphaFrame && pointAlphaPipeline_ && alphaUv_ && a_context.alphaInfoBuffer;
		pointAlphaLastFrame_ = alpha;
		// (50i) Capture Shadow Pipeline Frames: the PL_NEARSKIP variant (same root signature: the larger counter copy at root u2). The counter
		// words are copied in before and back after, so the F7 counts go on as with the normal variant.
		const bool nearSkip = pl.nearSkip && EnsurePointNearSkip(a_input.renderWidth, a_input.renderHeight, alpha);
		pointNearSkipRecorded_ = nearSkip;
		if (nearSkip) {
			pointNearSkipTag_ = static_cast<std::uint32_t>(pl.constants.params[1]) & 1023u;  // (53ay) params[1] carries the 53ay word above the frame
			D3D12_RESOURCE_BARRIER pre[2] = { Transition(pointCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
				Transition(pointNearSkip_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST) };
			a_list->ResourceBarrier(2, pre);
			a_list->CopyBufferRegion(pointNearSkip_.Get(), 0, pointCounter_.Get(), 0, sizeof(std::uint32_t) * kPointNearSkipBase);
			D3D12_RESOURCE_BARRIER post[2] = { Transition(pointCounter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				Transition(pointNearSkip_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) };
			a_list->ResourceBarrier(2, post);
		}
		a_list->SetComputeRootSignature(pointRootSignature_.Get());
		// (53z) The debug variant of the same shader (PL_DEBUG: the production trace with its output path) while a debug tool runs (the capture-only
		// near-skip record keeps precedence).
		ID3D12PipelineState* dbgPoint = (dbgFrameNow_ && !nearSkip) ? (alpha ? dbgPointAlphaPipeline_.Get() : dbgPointPipeline_.Get()) : nullptr;
		// (S3.1a C5) Count Unanswered Lights: the count variant of the pipeline chosen (not beside a debug tool: the debug variants carry no counters).
		const std::size_t countVariant = (nearSkip ? 2u : 0u) + (alpha ? 1u : 0u);
		const bool count = countWanted_ && !dbgPoint && EnsureCountPipelines() && countPointPipeline_[countVariant];
		a_context.pointCounted = count;
		countPointLast_ = count;
		if (count)
			a_list->SetPipelineState(countPointPipeline_[countVariant].Get());
		else 		if (nearSkip)
			a_list->SetPipelineState(alpha ? pointNearSkipAlphaPipeline_.Get() : pointNearSkipPipeline_.Get());
		else if (dbgPoint)
			a_list->SetPipelineState(dbgPoint);
		else {
			// (D9-56) The new rules' twin when the rules word (Params.y >> 10) carries kRulesRayStart (RayOrigin.hlsli, bit 10).
			const bool pointRules = ((static_cast<std::uint32_t>(pl.constants.params[1]) >> 10u) & (1u << 10u)) != 0u;
			ID3D12PipelineState* twin = pointRules ? pointRulesPipeline_[alpha ? 1 : 0].Get() : nullptr;
			a_list->SetPipelineState(twin ? twin : (alpha ? pointAlphaPipeline_.Get() : pointPipeline_.Get()));
		}
		a_list->SetComputeRoot32BitConstants(0, sizeof(PointTraceConstants) / 4, &pl.constants, 0);
		a_list->SetComputeRootShaderResourceView(1, tlas_->GetGPUVirtualAddress());
		a_list->SetComputeRootDescriptorTable(2, a_table);  // (46f) this context's copy of the point table
		a_list->SetComputeRootShaderResourceView(3, a_context.pointBuffer->GetGPUVirtualAddress());
		a_list->SetComputeRootUnorderedAccessView(4, (nearSkip ? pointNearSkip_ : pointCounter_)->GetGPUVirtualAddress());
		// (50b) Blue-Noise Sampling: the upload buffer of a copy recorded in an earlier list goes now (this list orders after it on our
		// queue); a pending copy goes out first in this list (the buffer is promoted from COMMON to COPY_DEST, then made a shader resource).
		// (50d) t10 is in the point table (a null raw view until the buffer exists; the shader reads t10 only with kFlagBlueNoise).
		if (pointBlueNoiseRetirePending_) {
			if (pointBlueNoiseUpload_)
				Retire(pointBlueNoiseUpload_, 0, nullptr);
			pointBlueNoiseUpload_.Reset();
			pointBlueNoiseRetirePending_ = false;
		}
		if (pointBlueNoiseCopyPending_ && pointBlueNoise_ && pointBlueNoiseUpload_) {
			a_list->CopyBufferRegion(pointBlueNoise_.Get(), 0, pointBlueNoiseUpload_.Get(), 0, kPointBlueNoiseBytes);
			D3D12_RESOURCE_BARRIER toSrv = Transition(pointBlueNoise_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			a_list->ResourceBarrier(1, &toSrv);
			pointBlueNoiseCopyPending_ = false;
			pointBlueNoiseRetirePending_ = true;
		}
		if (alpha) {
			a_list->SetComputeRootShaderResourceView(5, a_context.alphaInfoBuffer->GetGPUVirtualAddress());
			a_list->SetComputeRootShaderResourceView(6, alphaUv_->GetGPUVirtualAddress());
			auto alphaTable = descriptorHeap_->GetGPUDescriptorHandleForHeapStart();
			alphaTable.ptr += static_cast<UINT64>(descriptorSize_) * (kAlphaDescriptorBase - 1);
			a_list->SetComputeRootDescriptorTable(7, alphaTable);
		}
		// (47i) Point Light Shadows on Water: last frame's water distance (D3D11 wrote it) read, the water visibility written.
		const bool water = PointWaterReady();
		if (water) {
			D3D12_RESOURCE_BARRIER waterPre[2] = {
				Transition(pointWaterDist_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				Transition(pointWaterVis_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			};
			a_list->ResourceBarrier(2, waterPre);
		}
		// (47z) Stable Light Choice When the Camera Moves: last frame's PLIdx copied before this trace overwrites it (the trace reads it at
		// the reprojected pixel, which another lane of this dispatch may already have written in PLIdx itself).
		const bool prevCopy = pl.reproject && pointIdxPrev_;
		if (prevCopy) {
			D3D12_RESOURCE_BARRIER copyPre[2] = {
				Transition(pointIdx_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
				Transition(pointIdxPrev_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
			};
			a_list->ResourceBarrier(2, copyPre);
			a_list->CopyResource(pointIdxPrev_.Get(), pointIdx_.resource12.Get());
			D3D12_RESOURCE_BARRIER copyPost[2] = {
				Transition(pointIdx_.resource12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				Transition(pointIdxPrev_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			};
			a_list->ResourceBarrier(2, copyPost);
		}
		// (48a) Lights per pixel 5 - 6: slots 4 - 5 written (UAV), last frame's copied first for the sticky selection (as above).
		const bool wide = pl.wide && PointWideReady();
		const bool widePrevCopy = wide && pl.reproject && pointWidePrev_;
		if (wide) {
			if (widePrevCopy) {
				D3D12_RESOURCE_BARRIER widePre[2] = {
					Transition(pointWide_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE),
					Transition(pointWidePrev_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST),
				};
				a_list->ResourceBarrier(2, widePre);
				a_list->CopyResource(pointWidePrev_.Get(), pointWide_.resource12.Get());
				D3D12_RESOURCE_BARRIER widePost[2] = {
					Transition(pointWide_.resource12.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
					Transition(pointWidePrev_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				};
				a_list->ResourceBarrier(2, widePost);
			} else {
				D3D12_RESOURCE_BARRIER widePre = Transition(pointWide_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				a_list->ResourceBarrier(1, &widePre);
			}
		}
		// (50n) Remainder Ray: the remainder sample written (u5); COMMON again after the dispatch (D3D11's remainder denoiser reads it).
		const bool remainder = pl.remainder && PointRemainderReady();
		if (remainder) {
			D3D12_RESOURCE_BARRIER remPre = Transition(pointRem_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			a_list->ResourceBarrier(1, &remPre);
		}
		// (R6) The band weights (u9): UNORDERED_ACCESS while the texture exists (written only under the header's kFamLightSelection); COMMON after.
		const bool bandBound = PointBandReady();
		if (bandBound) {
			D3D12_RESOURCE_BARRIER bandPre = Transition(pointBand_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			a_list->ResourceBarrier(1, &bandPre);
		}
		// (50l) Stable Light Choice: Same Surface Only: the last traced frame's depth read at t11 (only with the shader's flag: it was copied after
		// that trace, below).
		const bool depthPrevRead = pl.depthPrevRead && pointDepthPrev_ && pointDepthPrevValid_;
		if (depthPrevRead) {
			D3D12_RESOURCE_BARRIER readPre = Transition(pointDepthPrev_.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			a_list->ResourceBarrier(1, &readPre);
		}
		if (dbgPoint)
			RecordDebugPixelBarrier(a_list, true);
		a_list->Dispatch((a_input.renderWidth + 7) / 8, (a_input.renderHeight + 7) / 8, 1);
		if (dbgPoint) {
			// (53z) The per-pixel record back to COMMON; on a probe frame the production outputs at the pixel (as this trace left them) and the
			// point section of the record are copied for read-back.
			RecordDebugPixelBarrier(a_list, false);
			const std::uint32_t view = a_input.debugTools.mode & 0xFu;
			const std::uint32_t light = (a_input.debugTools.mode >> 4) & 0xFu;
			if (view == RayProbe::kViewBlockers && light != RayProbe::kLightSun)
				dbgPixelView_ = view;
			if (dbgProbeNow_) {
				const std::uint32_t x = a_input.debugTools.probeX, y = a_input.debugTools.probeY;
				RecordProbePixelCopy(a_list, pointVis_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kDbgSlotPLVis, x, y);
				RecordProbePixelCopy(a_list, pointIdx_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kDbgSlotPLIdx, x, y);
				if (wide)
					RecordProbePixelCopy(a_list, pointWide_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kDbgSlotPLWide, x, y);
				if (remainder)
					RecordProbePixelCopy(a_list, pointRem_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kDbgSlotPLRem, x, y);
				RecordProbeRecordCopy(a_list, 0, RayProbe::kProbeSun);
				dbgProbeRecording_.pointTraced = true;
			}
		}
		if (prevCopy) {
			D3D12_RESOURCE_BARRIER prevPost = Transition(pointIdxPrev_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			a_list->ResourceBarrier(1, &prevPost);
		}
		// (50l) ... then this trace's depth (the render area of DepthMask, read-only here: a read-to-read state change, as the D3D11 queue may read
		// it meanwhile with Split Trace Sync) copied into it for the next trace.
		const bool depthPrevCopy = pl.depthPrevCopy && pointDepthPrev_ && depthMask_.resource12;
		if (depthPrevCopy) {
			constexpr auto kReadCopy = static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_COPY_SOURCE);
			D3D12_RESOURCE_BARRIER copyPre[2] = {
				Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, kReadCopy),
				Transition(pointDepthPrev_.Get(), depthPrevRead ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON,
					D3D12_RESOURCE_STATE_COPY_DEST),
			};
			a_list->ResourceBarrier(2, copyPre);
			D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
			dst.pResource = pointDepthPrev_.Get();
			dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			dst.SubresourceIndex = 0;
			src.pResource = depthMask_.resource12.Get();
			src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
			src.SubresourceIndex = 0;
			D3D12_BOX box{};
			box.right = std::min(a_input.renderWidth, pointWidth_);
			box.bottom = std::min(a_input.renderHeight, pointHeight_);
			box.back = 1;
			a_list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
			D3D12_RESOURCE_BARRIER copyPost[2] = {
				Transition(depthMask_.resource12.Get(), kReadCopy, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				Transition(pointDepthPrev_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON),
			};
			a_list->ResourceBarrier(2, copyPost);
			pointDepthPrevValid_ = true;
		} else if (depthPrevRead) {
			D3D12_RESOURCE_BARRIER readPost = Transition(pointDepthPrev_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			a_list->ResourceBarrier(1, &readPost);
		}
		if (wide) {
			D3D12_RESOURCE_BARRIER widePost[2] = {
				Transition(pointWide_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
				Transition(pointWidePrev_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			};
			a_list->ResourceBarrier(widePrevCopy ? 2 : 1, widePost);
		}
		if (remainder) {
			D3D12_RESOURCE_BARRIER remPost = Transition(pointRem_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
			a_list->ResourceBarrier(1, &remPost);
		}
		if (bandBound) {
			D3D12_RESOURCE_BARRIER bandPost = Transition(pointBand_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
			a_list->ResourceBarrier(1, &bandPost);
		}
		if (water) {
			D3D12_RESOURCE_BARRIER waterPost[2] = {
				Transition(pointWaterDist_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
				Transition(pointWaterVis_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			};
			a_list->ResourceBarrier(2, waterPost);
		}
		// (53aj) Hair: Own Shadow Rays: right behind the point trace (its slots in PLIdx), inside its timestamps (the F7 point-trace ms include it).
		RecordHairPass(a_list, a_context, a_input, true, true, a_alphaFrame, a_table);
		if (timestampHeap_)
			a_list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 1);
		if (nearSkip) {
			// (50i) The counter words back into the real counter, the per-pixel words into the read-back.
			D3D12_RESOURCE_BARRIER pre[2] = { Transition(pointNearSkip_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE),
				Transition(pointCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST) };
			a_list->ResourceBarrier(2, pre);
			a_list->CopyBufferRegion(pointCounter_.Get(), 0, pointNearSkip_.Get(), 0, sizeof(std::uint32_t) * kPointNearSkipBase);
			a_list->CopyBufferRegion(pointNearSkipReadback_.Get(), 0, pointNearSkip_.Get(), sizeof(std::uint32_t) * kPointNearSkipBase,
				sizeof(std::uint32_t) * static_cast<std::uint64_t>(pointNearSkipWidth_) * pointNearSkipHeight_);
			D3D12_RESOURCE_BARRIER post[2] = { Transition(pointNearSkip_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				Transition(pointCounter_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS) };
			a_list->ResourceBarrier(2, post);
		}
		// The ray counter's value after this frame, into this context's read-back slot.
		D3D12_RESOURCE_BARRIER toCopy = Transition(pointCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		a_list->ResourceBarrier(1, &toCopy);
		a_list->CopyBufferRegion(pointCounterReadback_.Get(), sizeof(std::uint32_t) * kPointCounterWords * a_index, pointCounter_.Get(), 0,
			sizeof(std::uint32_t) * kPointCounterWords);  // (46g) rays, top-K churn, per-slot beam pixels
		D3D12_RESOURCE_BARRIER toUav = Transition(pointCounter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		a_list->ResourceBarrier(1, &toUav);
		TsResolve(a_list, a_index, TsBit(Schedule::TsLayout::Pair::kHair));  // (S3.3 review SF1) the hair pair, at the end of the point work
		if (timestampHeap_ && timestampReadback_)
			a_list->ResolveQueryData(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase, 2, timestampReadback_.Get(), sizeof(std::uint64_t) * queryBase);
		a_context.pointPending = true;
		a_context.pointFrame = ++pointFrame_;
		stats_.pointTracesSubmitted = pointFrame_;  // (50f)
		// (47w) Adaptive skip: which light each counted slot held in this submission (read back with its counters).
		a_context.coverage = pl.coverage;
		a_context.coverageCount = std::min(pl.coverageCount, kPointCoverageLights);
	}

	// ---------------------------------------------------------------------------------------------
	// (46f) RTAO
	// ---------------------------------------------------------------------------------------------

	bool Backend::CreateAOPipeline()
	{
		// Its own root signature: constants b0, TLAS t0, table (depth t1, AO u0), ray counter u1;
		// the alpha-tested variant also: records t2, texcoords t3, table (copy layers t4, bindless game textures t0 space1), s0.
		// 44 + 2 + 1 + 2 + 2 + 2 + 1 = 54 DWORDs.
		D3D12_DESCRIPTOR_RANGE ranges[6]{};  // (49a) + the bent normal; (U1-2) + the character surface records and table
		// (U1-2) The receiving surface's entry (SurfaceHit.hlsli) reads the character surface records (t6) and the table with the deformation
		// versions (t7): the staged slots the sun and point tables already hold, two more ranges of this table, no root DWORD (still 54).
		ranges[4].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[4].NumDescriptors = 1;
		ranges[4].BaseShaderRegister = 6;
		ranges[4].OffsetInDescriptorsFromTableStart = kDynPointCharSurf - kDynAO;
		ranges[5].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[5].NumDescriptors = 1;
		ranges[5].BaseShaderRegister = 7;
		ranges[5].OffsetInDescriptorsFromTableStart = kDynPointCharTable - kDynAO;
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[0].NumDescriptors = 1;
		ranges[0].BaseShaderRegister = 1;
		ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[1].NumDescriptors = 1;
		ranges[1].BaseShaderRegister = 0;
		ranges[1].OffsetInDescriptorsFromTableStart = 1;
		// (47j) RTAO: Smooth Normals (t5), after the water views in the block.
		ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[2].NumDescriptors = 1;
		ranges[2].BaseShaderRegister = 5;
		ranges[2].OffsetInDescriptorsFromTableStart = kDynAONormal - kDynAO;
		// (49a) RT Specular Occlusion: the bent normal (u2), at the end of the block.
		ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[3].NumDescriptors = 1;
		ranges[3].BaseShaderRegister = 2;
		ranges[3].OffsetInDescriptorsFromTableStart = kDynAOBent - kDynAO;
		// (47n) The 47l blue-noise view (t6) is gone.
		D3D12_DESCRIPTOR_RANGE alphaRanges[2]{};
		alphaRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[0].NumDescriptors = 1;
		alphaRanges[0].BaseShaderRegister = 4;
		alphaRanges[0].OffsetInDescriptorsFromTableStart = 0;
		alphaRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[1].NumDescriptors = kAlphaTextureSlots;
		alphaRanges[1].BaseShaderRegister = 0;
		alphaRanges[1].RegisterSpace = 1;
		alphaRanges[1].OffsetInDescriptorsFromTableStart = 1;
		// (50d) 64-DWORD budget: constants, TLAS t0 / u1 / t2 / t3, two tables.
		static constexpr RootSignatureBudget kBudget{ sizeof(AOTraceConstants) / 4, 4, 2 };
		static_assert(kBudget.Dwords() <= kMaxRootSignatureDwords, "the RTAO trace root signature is over 64 DWORDs");
		D3D12_ROOT_PARAMETER params[7]{};
		static_assert(std::extent_v<decltype(params)> == kBudget.Parameters());
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[0].Constants.ShaderRegister = 0;
		params[0].Constants.Num32BitValues = sizeof(AOTraceConstants) / 4;
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[1].Descriptor.ShaderRegister = 0;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable.NumDescriptorRanges = static_cast<UINT>(std::extent_v<decltype(ranges)>);  // (47j) + the smooth normals; (49a) + the bent normal; (U1-2) + the character surface
		params[2].DescriptorTable.pDescriptorRanges = ranges;
		params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[3].Descriptor.ShaderRegister = 1;
		params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[4].Descriptor.ShaderRegister = 2;
		params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[5].Descriptor.ShaderRegister = 3;
		params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[6].DescriptorTable.NumDescriptorRanges = 2;
		params[6].DescriptorTable.pDescriptorRanges = alphaRanges;
		params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_STATIC_SAMPLER_DESC sampler{};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ShaderRegister = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.NumParameters = kBudget.Parameters();
		rootDesc.pParameters = params;
		rootDesc.NumStaticSamplers = 1;
		rootDesc.pStaticSamplers = &sampler;
		ComPtr<ID3DBlob> blob, error;
		HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
		if (SUCCEEDED(hr))
			NoteRootSignature("ao", blob.Get());  // (54e) the self-test root signature record
		if (FAILED(hr) || FAILED(hr = CreateRootSig(blob.Get(), aoRootSignature_, "aoRootSignature_"))) {
			logger::warn("[RayTracing] RTAO root signature failed ({}); ray-traced ambient occlusion unavailable", HrString(hr));
			aoRootSignature_.Reset();
			return false;
		}
		D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = aoRootSignature_.Get();
		psoDesc.CS.pShaderBytecode = g_TraceAOCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceAOCS);
		if (FAILED(hr = CreatePso(psoDesc, aoPipeline_, "aoPipeline_"))) {
			logger::warn("[RayTracing] The RTAO ray query shader was rejected by the driver ({}); ray-traced ambient occlusion unavailable", HrString(hr));
			aoPipeline_.Reset();
			aoRootSignature_.Reset();
			return false;
		}
		psoDesc.CS.pShaderBytecode = g_TraceAOAlphaCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceAOAlphaCS);
		if (FAILED(hr = CreatePso(psoDesc, aoAlphaPipeline_, "aoAlphaPipeline_"))) {
			logger::warn("[RayTracing] The alpha-tested RTAO ray query shader was rejected by the driver ({}); RTAO ignores cut-outs", HrString(hr));
			aoAlphaPipeline_.Reset();
		}
		// (D9-56) The new rules' twins (RT_NEW_RULES; [plain, cut-outs]); a refused one leaves that variant on the old rules (logged).
		psoDesc.CS.pShaderBytecode = g_TraceAORulesCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceAORulesCS);
		if (FAILED(hr = CreatePso(psoDesc, aoRulesPipeline_[0], "aoRulesPipeline_[0]"))) {
			logger::warn("[RayTracing] (D9-56) The RTAO new-rules ray query shader was rejected by the driver ({}); RTAO keeps the old rules", HrString(hr));
			aoRulesPipeline_[0].Reset();
		}
		psoDesc.CS.pShaderBytecode = g_TraceAOAlphaRulesCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceAOAlphaRulesCS);
		if (FAILED(hr = CreatePso(psoDesc, aoRulesPipeline_[1], "aoRulesPipeline_[1]"))) {
			logger::warn("[RayTracing] (D9-56) The alpha-tested RTAO new-rules ray query shader was rejected by the driver ({}); it keeps the old rules", HrString(hr));
			aoRulesPipeline_[1].Reset();
		}
		return true;
	}

	void Backend::SetAOFault(std::string a_reason)
	{
		if (aoFault_.empty()) {
			aoFault_ = std::move(a_reason);
			logger::warn("[RayTracing] RTAO: {}", aoFault_);
		}
	}

	bool Backend::EnsureAOTextures(std::uint32_t a_width, std::uint32_t a_height)
	{
		RecScope rec_(recorder_, RecOp::EnsureAOTextures, a_width, a_height);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!AOAvailable() || !depthMask_.resource12)
			return false;
		HRESULT hr;
		if (!aoFence_ || !aoFence11_) {
			// The second fence: shared like the first (D3D12 signals, D3D11 waits on the GPU).
			aoFence_.Reset();
			aoFence11_.Reset();
			if (FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&aoFence_)))) {
				aoFence_.Reset();
				SetAOFault(std::format("could not create its fence ({})", HrString(hr)));
				return false;
			}
			HANDLE shared = nullptr;
			if (FAILED(hr = device_->CreateSharedHandle(aoFence_.Get(), nullptr, GENERIC_ALL, nullptr, &shared))) {
				aoFence_.Reset();
				SetAOFault(std::format("could not share its fence ({})", HrString(hr)));
				return false;
			}
			hr = device11_->OpenSharedFence(shared, IID_PPV_ARGS(&aoFence11_));
			CloseHandle(shared);
			if (FAILED(hr)) {
				aoFence_.Reset();
				aoFence11_.Reset();
				SetAOFault(std::format("D3D11 could not open its fence ({})", HrString(hr)));
				return false;
			}
			aoFenceValue_ = 0;
			pendingAOWait_ = 0;
		}
		if (a_width == aoWidth_ && a_height == aoHeight_ && aoRaw_.resource12 && aoCounter_ && aoCounterMapped_)
			return true;
		ReleaseAOResources();
		// (47h) 16-bit float first (no 8-bit steps in the weight's distance fade); RGBA8 (dithered weight) where it cannot be shared.
		aoFormat_ = kAOFormat16;
		if (!CreateSharedTexture(a_width, a_height, kAOFormat16, false, true, aoRaw_, "RayTracing RTAO", false)) {
			aoRaw_ = {};
			aoFormat_ = kAOFormat8;
			if (!CreateSharedTexture(a_width, a_height, kAOFormat8, false, true, aoRaw_, "RayTracing RTAO", false)) {
				aoRaw_ = {};
				SetAOFault("could not create its shared texture (see the log)");
				return false;
			}
		}
		aoCounter_ = CreateBuffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
		aoCounterReadback_ = CreateBuffer(sizeof(std::uint32_t) * kAOReadWords * kContexts, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
		void* mapped = nullptr;
		if (!aoCounter_ || !aoCounterReadback_ || FAILED(aoCounterReadback_->Map(0, nullptr, &mapped)) || !mapped) {
			aoRaw_ = {};
			aoCounter_.Reset();
			aoCounterReadback_.Reset();
			SetAOFault("could not create its ray counter");
			return false;
		}
		aoCounterMapped_ = static_cast<const std::uint32_t*>(mapped);
		aoCounterValid_ = false;
		aoWidth_ = a_width;
		aoHeight_ = a_height;
		aoBytes_ = static_cast<std::uint64_t>(a_width) * a_height * (AOIs8Bit() ? 4 : 8);
		WriteAODescriptors();
		logger::info("[RayTracing] RTAO texture {}x{} ({})", a_width, a_height, AOIs8Bit() ? "RGBA8, dithered weight" : "RGBA16F");
		return true;
	}

	/// (U1-3) The sun trace's counter (root UAV u3 of every sun dispatch) and its read-back (kSunReadWords per context), made once.
	bool Backend::EnsureSunCounter()
	{
		if (sunCounter_ && sunCounterMapped_)
			return true;
		sunCounter_ = CreateBuffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
		sunCounterReadback_ = CreateBuffer(sizeof(std::uint32_t) * kSunReadWords * kContexts, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
		void* mapped = nullptr;
		if (!sunCounter_ || !sunCounterReadback_ || FAILED(sunCounterReadback_->Map(0, nullptr, &mapped)) || !mapped) {
			sunCounter_.Reset();
			sunCounterReadback_.Reset();
			return false;
		}
		sunCounterMapped_ = static_cast<const std::uint32_t*>(mapped);
		sunCounterValid_ = false;
		return true;
	}

	void Backend::ReleaseAOResources()
	{
		RecScope rec_(recorder_, RecOp::ReleaseAOResources);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// A submission in flight may still use them: D3D12 keeps them until it is done (Retire).
		if (aoRaw_.resource12)
			Retire(aoRaw_.resource12, 0, nullptr);
		if (aoCounterReadback_ && aoCounterMapped_)
			aoCounterReadback_->Unmap(0, nullptr);
		aoCounterMapped_ = nullptr;
		if (aoCounter_)
			Retire(aoCounter_, 0, nullptr);
		if (aoCounterReadback_)
			Retire(aoCounterReadback_, 0, nullptr);
		aoCounter_.Reset();
		aoCounterReadback_.Reset();
		ReleaseAONormalTexture();  // (47j)
		ReleaseAOBentTexture();    // (49a)
		aoRaw_ = {};
		aoWidth_ = aoHeight_ = 0;
		aoBytes_ = 0;
		aoCounterValid_ = false;
		for (auto& context : contexts_)
			context.aoPending = false;
		stats_.aoRaysPerFrame = -1;
		stats_.aoNoAnswerPerFrame = -1;  // (U1-3)
		stats_.lastAOGpuMs = -1.0f;
		stats_.aoTracedLastFrame = false;
		if (stagingHeap_ && device_) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = aoFormat_;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynAO + 1));
		}
	}

	void Backend::WriteAODescriptors()
	{
		if (!stagingHeap_ || !aoPipeline_)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kDepthMaskFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(depthMask_.resource12.Get(), &srvDesc, StagingCpu(kDynAO));
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = aoFormat_;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(aoRaw_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynAO + 1));
	}

	// (47j) RTAO: Smooth Normals.
	bool Backend::EnsureAONormalTexture(std::uint32_t a_width, std::uint32_t a_height)
	{
		RecScope rec_(recorder_, RecOp::EnsureAONormalTexture, a_width, a_height);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!AOAvailable() || !stagingHeap_)
			return false;
		if (a_width == aoNormalWidth_ && a_height == aoNormalHeight_ && aoNormal_.resource12)
			return true;
		ReleaseAONormalTexture();
		if (!CreateSharedTexture(a_width, a_height, kDepthMaskFormat, true, false, aoNormal_, "RayTracing RTAO Normals", false)) {
			aoNormal_ = {};
			return false;
		}
		aoNormalWidth_ = a_width;
		aoNormalHeight_ = a_height;
		WriteAONormalDescriptor();
		logger::info("[RayTracing] RTAO smooth normals texture {}x{}", a_width, a_height);
		return true;
	}

	void Backend::ReleaseAONormalTexture()
	{
		RecScope rec_(recorder_, RecOp::ReleaseAONormalTexture);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// A submission in flight may still read it: D3D12 keeps it until it is done (Retire).
		if (aoNormal_.resource12)
			Retire(aoNormal_.resource12, 0, nullptr);
		aoNormal_ = {};
		aoNormalWidth_ = aoNormalHeight_ = 0;
		if (stagingHeap_ && device_) {
			D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
			nullSrv.Format = kDepthMaskFormat;
			nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullSrv.Texture2D.MipLevels = 1;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynAONormal));
		}
	}

	bool Backend::ShadeNormalsRead(const FrameInput& a_input) const
	{
		if (!aoNormal_.resource12)
			return false;
		constexpr std::uint32_t kSunSoftTerm = 2048u;     // RayTracing.cpp kPatternSoftTerm (TraceShadowsCS Extra.w)
		constexpr std::uint32_t kPointSoftTerm = 1u << 15;  // FamilyBits.h kFamSoftTerm (header record bytes 48 - 51)
		constexpr std::uint32_t kSunSkinMap = 4096u;      // (54p item 5) RayTracing.cpp kPatternSkinMap (TraceShadowsCS Extra.w)
		constexpr std::uint32_t kPointSkinMap = 1u << 16;  // (54p item 5) FamilyBits.h kFamSkinMap
		// (U3-1 / U3-3) The segment's arm (rules word bits 10 and 11: Ray Start and Character Table) reads no shading normal (contract E2: only the
		// switch-off arm keeps the trace-side terminator term and the Skin Facing rule).
		if (a_input.sun && !SegmentArmOf(a_input.constants.params[1]) && (std::bit_cast<std::uint32_t>(a_input.constants.extra[3]) & (kSunSoftTerm | kSunSkinMap)) != 0u)
			return true;
		const auto* pl = a_input.pointLights;
		if (!pl || SegmentArmOf(pl->constants.params[1]))
			return false;
		// The header word the trace reads: the sources' own record when they reach it (older recordings), else the families copy (ExecuteFrameImpl).
		const std::uint8_t* header = nullptr;
		if (pl->sources && pl->sourceBytes >= kPointHeaderRecord * 64 + 52)
			header = static_cast<const std::uint8_t*>(pl->sources) + kPointHeaderRecord * 64;
		else if (pl->families)
			header = static_cast<const std::uint8_t*>(pl->families);
		if (!header)
			return false;
		std::uint32_t bits = 0;
		std::memcpy(&bits, header + 48, sizeof(bits));
		return (bits & (kPointSoftTerm | kPointSkinMap)) != 0u;
	}

	Backend::RefNormalWriter Backend::RefNormalWriterOf(const FrameInput& a_input, bool a_sunDispatch, bool a_pointInTraceList) const
	{
		// (U3-3) The bit that asks for the reference normal in the segment's arm: the sun pattern word's bit 11 (RayTracing.cpp kPatternSoftTerm) / the
		// point family header's kFamSoftTerm (Soft Terminator on Characters: Lighting's term). The sun trace writes it whenever it runs (every pixel of
		// the frame reaches its receiver section); the point trace only on a frame without a sun dispatch (it is then in this list, never split).
		constexpr std::uint32_t kSunSoftTerm = 2048u;
		constexpr std::uint32_t kPointSoftTerm = 1u << 15;
		if (a_sunDispatch)
			return (SegmentArmOf(a_input.constants.params[1]) && (std::bit_cast<std::uint32_t>(a_input.constants.extra[3]) & kSunSoftTerm) != 0u) ? RefNormalWriter::kSun : RefNormalWriter::kNone;
		const auto* pl = a_input.pointLights;
		if (!a_pointInTraceList || !pl || !SegmentArmOf(pl->constants.params[1]))
			return RefNormalWriter::kNone;
		const std::uint8_t* header = nullptr;
		if (pl->sources && pl->sourceBytes >= kPointHeaderRecord * 64 + 52)
			header = static_cast<const std::uint8_t*>(pl->sources) + kPointHeaderRecord * 64;
		else if (pl->families)
			header = static_cast<const std::uint8_t*>(pl->families);
		if (!header)
			return RefNormalWriter::kNone;
		std::uint32_t bits = 0;
		std::memcpy(&bits, header + 48, sizeof(bits));
		return (bits & kPointSoftTerm) != 0u ? RefNormalWriter::kPoint : RefNormalWriter::kNone;
	}

	Backend::RefNormalWriter Backend::MatchRefNormal(RefNormalWriter a_wanted, bool a_writerRuns)
	{
		// (contract S) A debug item's texture: it exists only while this frame's constants ask for it (made on the first such frame, released on the
		// first frame whose writer pass runs without asking). Not fatal: without it no pass writes one and Lighting's term is 1.
		const std::uint64_t bytes = static_cast<std::uint64_t>(textureWidth_) * textureHeight_ * 4u;
		if (a_wanted == RefNormalWriter::kNone) {
			if (a_writerRuns && refNormal_.resource12) {
				Retire(refNormal_.resource12, 0, nullptr);
				refNormal_ = {};
				stats_.sharedTextureBytes -= std::min(stats_.sharedTextureBytes, bytes);
			}
			return a_wanted;
		}
		if (!refNormal_.resource12 && !refNormalFailed_) {
			if (CreateSharedTexture(textureWidth_, textureHeight_, kRefNormalFormat, false, true, refNormal_, "RayTracing RefNormal", false)) {
				stats_.sharedTextureBytes += bytes;
			} else {
				refNormal_ = {};
				refNormalFailed_ = true;
				logger::warn("[RayTracing] The reference normal texture {}x{} could not be made: Lighting's terminator term stays 1", textureWidth_, textureHeight_);
			}
		}
		return refNormal_.resource12 ? a_wanted : RefNormalWriter::kNone;
	}

	void Backend::StageTraceShadeNormal(bool a_read)
	{
		if (!stagingHeap_)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kDepthMaskFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(a_read ? aoNormal_.resource12.Get() : nullptr, &srvDesc, StagingCpu(kDynTraceShadeNormal));
	}

	Backend::RefNormalWriter Backend::SurfIdWriterOf(const FrameInput& a_input, bool a_sunDispatch, bool a_pointInTraceList) const
	{
		// (F2-D) The surface identity's writer: the reference normal's rule without its switch -- the sun trace when it runs in the segment's arm
		// (every pixel of the frame reaches its receiver section), else the point trace in the segment's arm (then in this list, never split).
		if (!surfId_.resource12)
			return RefNormalWriter::kNone;
		if (a_sunDispatch)
			return SegmentArmOf(a_input.constants.params[1]) ? RefNormalWriter::kSun : RefNormalWriter::kNone;
		const auto* pl = a_input.pointLights;
		return (a_pointInTraceList && pl && SegmentArmOf(pl->constants.params[1])) ? RefNormalWriter::kPoint : RefNormalWriter::kNone;
	}

	void Backend::StageSurfId(RefNormalWriter a_writer)
	{
		if (!stagingHeap_)
			return;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kSurfIdFormat;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Resource* sun = a_writer == RefNormalWriter::kSun ? surfId_.resource12.Get() : nullptr;
		ID3D12Resource* point = a_writer == RefNormalWriter::kPoint ? surfId_.resource12.Get() : nullptr;
		device_->CreateUnorderedAccessView(sun, nullptr, &uavDesc, StagingCpu(kDynSunSurfId));
		device_->CreateUnorderedAccessView(point, nullptr, &uavDesc, StagingCpu(kDynPointSurfId));
	}

	void Backend::StageRefNormal(RefNormalWriter a_writer)
	{
		if (!stagingHeap_ || (a_writer == RefNormalWriter::kNone && refNormalStaged_ == RefNormalWriter::kNone))
			return;  // both views are null already
		refNormalStaged_ = a_writer;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kRefNormalFormat;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		ID3D12Resource* sun = a_writer == RefNormalWriter::kSun ? refNormal_.resource12.Get() : nullptr;
		ID3D12Resource* point = a_writer == RefNormalWriter::kPoint ? refNormal_.resource12.Get() : nullptr;
		device_->CreateUnorderedAccessView(sun, nullptr, &uavDesc, StagingCpu(kDynSunRefNormal));
		device_->CreateUnorderedAccessView(point, nullptr, &uavDesc, StagingCpu(kDynPointRefNormal));
	}

	void Backend::WriteAONormalDescriptor()
	{
		if (!stagingHeap_ || !aoNormal_.resource12)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kDepthMaskFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(aoNormal_.resource12.Get(), &srvDesc, StagingCpu(kDynAONormal));
	}

	// (49a) RT Specular Occlusion: the bent normal TraceAOCS writes (kFlagBent) and RTSpecOccCS (D3D11) blurs.
	bool Backend::EnsureAOBentTexture(std::uint32_t a_width, std::uint32_t a_height)
	{
		RecScope rec_(recorder_, RecOp::EnsureAOBentTexture, a_width, a_height);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!AOAvailable() || !stagingHeap_ || !aoPipeline_)
			return false;
		if (a_width == aoBentWidth_ && a_height == aoBentHeight_ && aoBent_.resource12)
			return true;
		ReleaseAOBentTexture();
		if (!CreateSharedTexture(a_width, a_height, kAOFormat8, false, true, aoBent_, "RayTracing RTAO Bent Normal", false)) {
			aoBent_ = {};
			return false;
		}
		aoBentWidth_ = a_width;
		aoBentHeight_ = a_height;
		WriteAOBentDescriptor();
		logger::info("[RayTracing] RT specular occlusion bent-normal texture {}x{} (RGBA8)", a_width, a_height);
		return true;
	}

	void Backend::ReleaseAOBentTexture()
	{
		RecScope rec_(recorder_, RecOp::ReleaseAOBentTexture);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// A submission in flight may still write it: D3D12 keeps it until it is done (Retire).
		if (aoBent_.resource12)
			Retire(aoBent_.resource12, 0, nullptr);
		aoBent_ = {};
		aoBentWidth_ = aoBentHeight_ = 0;
		if (stagingHeap_ && device_) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = kAOFormat8;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynAOBent));
		}
	}

	void Backend::WriteAOBentDescriptor()
	{
		if (!stagingHeap_ || !aoBent_.resource12)
			return;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kAOFormat8;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(aoBent_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynAOBent));
	}

	bool Backend::RecordAOTrace(CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame, D3D12_GPU_DESCRIPTOR_HANDLE a_table)
	{
		if (!a_input.ao || !AOAvailable() || !aoRaw_.resource12 || !aoCounter_ || !aoCounterMapped_ || !aoFence_ || !aoFence11_ || !a_context.aoList ||
			!depthMask_.resource12 || !tlas_)
			return false;
		// Same allocator as the prep and trace lists (both closed by now); reset with it once the context is reused.
		auto* list = a_context.aoList.Get();
		HRESULT hr;
		if (FAILED(hr = list->Reset(a_context.allocator.Get(), nullptr))) {
			Fail("RTAO command list Reset", hr);
			return false;
		}
		ID3D12DescriptorHeap* heaps[] = { descriptorHeap_.Get() };
		list->SetDescriptorHeaps(1, heaps);
		// (47j) The smooth normals texture (when it exists) is read like the depth.
		const bool normals = aoNormal_.resource12 != nullptr;
		// (49a) The bent-normal texture (when it exists) is written like the AO texture.
		ID3D12Resource* const bent = aoBent_.resource12.Get();
		D3D12_RESOURCE_BARRIER pre[4] = {
			Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(aoRaw_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		};
		UINT preCount = 2;
		if (normals)
			pre[preCount++] = Transition(aoNormal_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (bent)
			pre[preCount++] = Transition(bent, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->ResourceBarrier(preCount, pre);
		const UINT queryBase = static_cast<UINT>(Schedule::TsLayout::AO(kContexts, a_index));
		if (timestampHeap_)
			list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase);
		// The alpha-tested variant only when asked, the frame holds alpha-tested instances and their records are in this
		// context's copy; otherwise the cut-outs are culled (as the point lights' 46b shader).
		const bool alpha = a_input.ao->alpha && a_alphaFrame && aoAlphaPipeline_ && alphaUv_ && a_context.alphaInfoBuffer;
		stats_.aoAlphaLastFrame = alpha;
		list->SetComputeRootSignature(aoRootSignature_.Get());
		// (D9-56) The new rules' twin when the flags carry them (TraceAOCS kFlagRayStart).
		const bool aoRules = (std::bit_cast<std::uint32_t>(a_input.ao->constants.params[1]) & 262144u) != 0u;
		ID3D12PipelineState* aoTwin = aoRules ? aoRulesPipeline_[alpha ? 1 : 0].Get() : nullptr;
		list->SetPipelineState(aoTwin ? aoTwin : (alpha ? aoAlphaPipeline_.Get() : aoPipeline_.Get()));
		list->SetComputeRoot32BitConstants(0, sizeof(AOTraceConstants) / 4, &a_input.ao->constants, 0);
		list->SetComputeRootShaderResourceView(1, tlas_->GetGPUVirtualAddress());
		list->SetComputeRootDescriptorTable(2, a_table);
		list->SetComputeRootUnorderedAccessView(3, aoCounter_->GetGPUVirtualAddress());
		if (alpha) {
			list->SetComputeRootShaderResourceView(4, a_context.alphaInfoBuffer->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(5, alphaUv_->GetGPUVirtualAddress());
			auto alphaTable = descriptorHeap_->GetGPUDescriptorHandleForHeapStart();
			alphaTable.ptr += static_cast<UINT64>(descriptorSize_) * (kAlphaDescriptorBase - 1);
			list->SetComputeRootDescriptorTable(6, alphaTable);
		}
		list->Dispatch((a_input.renderWidth + 15) / 16, (a_input.renderHeight + 7) / 8, 1);  // (47q) TraceAOCS 16 x 8, swizzled in the shader
		if (timestampHeap_)
			list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 1);
		D3D12_RESOURCE_BARRIER post[4] = {
			Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(aoRaw_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
		};
		UINT postCount = 2;
		if (normals)
			post[postCount++] = Transition(aoNormal_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
		if (bent)
			post[postCount++] = Transition(bent, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
		list->ResourceBarrier(postCount, post);
		// The ray counter's value after this frame, into this context's read-back slot.
		D3D12_RESOURCE_BARRIER toCopy = Transition(aoCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		list->ResourceBarrier(1, &toCopy);
		list->CopyBufferRegion(aoCounterReadback_.Get(), sizeof(std::uint32_t) * kAOReadWords * a_index, aoCounter_.Get(), 0, sizeof(std::uint32_t) * kAOReadWords);  // (U1-3) + word 1
		D3D12_RESOURCE_BARRIER toUav = Transition(aoCounter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		list->ResourceBarrier(1, &toUav);
		if (timestampHeap_ && timestampReadback_)
			list->ResolveQueryData(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase, 2, timestampReadback_.Get(), sizeof(std::uint64_t) * queryBase);
		// (48d) The reflection rays are no longer in this list (their own list and fence: RecordReflectList).
		if (FAILED(hr = list->Close())) {
			Fail("RTAO command list Close", hr);
			return false;
		}
		return true;
	}

	// ---------------------------------------------------------------------------------------------
	// (48a) RT reflections step 1 (trace only)
	// ---------------------------------------------------------------------------------------------

	bool Backend::CreateReflectPipeline()
	{
		// Its own root signature: constants b0, TLAS t0, table (depth t1, output u0, prep t5), ray counter u1; the alpha-tested variant
		// also: records t2, texcoords t3, table (copy layers t4, bindless game textures t0 space1), s0 (as RTAO's).
		// 36 + 2 + 1 + 2 + 2 + 2 + 1 = 46 DWORDs. (48d) The table also holds the direction word's UAV (u2, offset 3).
		// (48f) + the surface record (u3 / u4, table offsets 4, 5), the instance table t6 and the attributes t7 (root SRVs): 50 DWORDs. Only the
		// RT_MATERIAL variants reference them; the 48e variants run unchanged with this root signature.
		// (53f) + the water height SRV (t8, table offset kDynReflectWater - kDynReflect): one more range in the same table, so the root
		// signature stays 54 DWORDs. (53h) + the lamp list SRV (t9, table offset kDynReflectLamps - kDynReflect = 19): again one more range in
		// the same table, still 54 DWORDs (verified offline: tools\aocap\reflectrootsig53h).
		D3D12_DESCRIPTOR_RANGE ranges[10]{};
		ranges[7].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[7].NumDescriptors = 1;
		ranges[7].BaseShaderRegister = 9;
		ranges[7].OffsetInDescriptorsFromTableStart = kDynReflectLamps - kDynReflect;
		// (U1-2) The receiving surface's entry (SurfaceHit.hlsli): the character surface records (t10) and the table with the deformation versions
		// (t11), the staged slots the sun and point tables already hold: two more ranges of this table, still 54 DWORDs.
		ranges[8].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[8].NumDescriptors = 1;
		ranges[8].BaseShaderRegister = 10;
		ranges[8].OffsetInDescriptorsFromTableStart = kDynPointCharSurf - kDynReflect;
		ranges[9].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[9].NumDescriptors = 1;
		ranges[9].BaseShaderRegister = 11;
		ranges[9].OffsetInDescriptorsFromTableStart = kDynPointCharTable - kDynReflect;
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[0].NumDescriptors = 1;
		ranges[0].BaseShaderRegister = 1;
		ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[6].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[6].NumDescriptors = 1;
		ranges[6].BaseShaderRegister = 8;
		ranges[6].OffsetInDescriptorsFromTableStart = kDynReflectWater - kDynReflect;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[1].NumDescriptors = 1;
		ranges[1].BaseShaderRegister = 0;
		ranges[1].OffsetInDescriptorsFromTableStart = 1;
		ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[2].NumDescriptors = 1;
		ranges[2].BaseShaderRegister = 5;
		ranges[2].OffsetInDescriptorsFromTableStart = 2;
		ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[3].NumDescriptors = 1;
		ranges[3].BaseShaderRegister = 2;
		ranges[3].OffsetInDescriptorsFromTableStart = 3;
		for (int r = 4; r < 6; ++r) {
			ranges[r].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
			ranges[r].NumDescriptors = 1;
			ranges[r].BaseShaderRegister = static_cast<UINT>(r - 1);  // u3, u4
			ranges[r].OffsetInDescriptorsFromTableStart = static_cast<UINT>(r);
		}
		D3D12_DESCRIPTOR_RANGE alphaRanges[2]{};
		alphaRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[0].NumDescriptors = 1;
		alphaRanges[0].BaseShaderRegister = 4;
		alphaRanges[0].OffsetInDescriptorsFromTableStart = 0;
		alphaRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[1].NumDescriptors = kAlphaTextureSlots;
		alphaRanges[1].BaseShaderRegister = 0;
		alphaRanges[1].RegisterSpace = 1;
		alphaRanges[1].OffsetInDescriptorsFromTableStart = 1;
		// (50d) 64-DWORD budget: constants, TLAS t0 / u1 / t2 / t3 / t6 / t7, two tables.
		static constexpr RootSignatureBudget kBudget{ sizeof(ReflectTraceConstants) / 4, 6, 2 };
		static_assert(kBudget.Dwords() <= kMaxRootSignatureDwords, "the reflection trace root signature is over 64 DWORDs");
		D3D12_ROOT_PARAMETER params[9]{};
		static_assert(std::extent_v<decltype(params)> == kBudget.Parameters());
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[0].Constants.ShaderRegister = 0;
		params[0].Constants.Num32BitValues = sizeof(ReflectTraceConstants) / 4;
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[1].Descriptor.ShaderRegister = 0;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable.NumDescriptorRanges = static_cast<UINT>(std::extent_v<decltype(ranges)>);  // (U1-2) + the character surface
		params[2].DescriptorTable.pDescriptorRanges = ranges;
		params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[3].Descriptor.ShaderRegister = 1;
		params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[4].Descriptor.ShaderRegister = 2;
		params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[5].Descriptor.ShaderRegister = 3;
		params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[6].DescriptorTable.NumDescriptorRanges = 2;
		params[6].DescriptorTable.pDescriptorRanges = alphaRanges;
		params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[7].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // (48f) instance table t6
		params[7].Descriptor.ShaderRegister = 6;
		params[7].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[8].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;  // (48f) attributes t7
		params[8].Descriptor.ShaderRegister = 7;
		params[8].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_STATIC_SAMPLER_DESC sampler{};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ShaderRegister = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.NumParameters = kBudget.Parameters();
		rootDesc.pParameters = params;
		rootDesc.NumStaticSamplers = 1;
		rootDesc.pStaticSamplers = &sampler;
		ComPtr<ID3DBlob> blob, error;
		HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
		if (SUCCEEDED(hr))
			NoteRootSignature("reflect", blob.Get());  // (54e) the self-test root signature record
		if (FAILED(hr) || FAILED(hr = CreateRootSig(blob.Get(), reflectRootSignature_, "reflectRootSignature_"))) {
			logger::warn("[RayTracing] Reflection root signature failed ({}); RT reflections unavailable", HrString(hr));
			reflectRootSignature_.Reset();
			return false;
		}
		D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = reflectRootSignature_.Get();
		psoDesc.CS.pShaderBytecode = g_TraceReflectCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceReflectCS);
		if (FAILED(hr = CreatePso(psoDesc, reflectPipeline_, "reflectPipeline_"))) {
			logger::warn("[RayTracing] The reflection ray query shader was rejected by the driver ({}); RT reflections unavailable", HrString(hr));
			reflectPipeline_.Reset();
			reflectRootSignature_.Reset();
			return false;
		}
		psoDesc.CS.pShaderBytecode = g_TraceReflectAlphaCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceReflectAlphaCS);
		if (FAILED(hr = CreatePso(psoDesc, reflectAlphaPipeline_, "reflectAlphaPipeline_"))) {
			logger::warn("[RayTracing] The alpha-tested reflection ray query shader was rejected by the driver ({}); reflection rays ignore cut-outs", HrString(hr));
			reflectAlphaPipeline_.Reset();
		}
		// (48f) Capture Materials: the RT_MATERIAL variants (the surface record). Without them the rays run the 48e variants (no material record).
		psoDesc.CS.pShaderBytecode = g_TraceReflectMatCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceReflectMatCS);
		if (FAILED(hr = CreatePso(psoDesc, reflectMatPipeline_, "reflectMatPipeline_"))) {
			logger::warn("[RayTracing] The reflection material shader was rejected by the driver ({}); reflection materials unavailable", HrString(hr));
			reflectMatPipeline_.Reset();
		}
		psoDesc.CS.pShaderBytecode = g_TraceReflectMatAlphaCS;
		psoDesc.CS.BytecodeLength = sizeof(g_TraceReflectMatAlphaCS);
		if (PsoPresent(reflectMatPipeline_) && FAILED(hr = CreatePso(psoDesc, reflectMatAlphaPipeline_, "reflectMatAlphaPipeline_"))) {
			logger::warn("[RayTracing] The alpha-tested reflection material shader was rejected by the driver ({}); frames with cut-outs run without materials",
				HrString(hr));
			reflectMatAlphaPipeline_.Reset();
		}
		// (R1 / R2) The new rules' twins. A missing one: the old kernel runs, which ignores the new rules' flags.
		const std::pair<const void*, std::size_t> rules[4] = { { g_TraceReflectRulesCS, sizeof(g_TraceReflectRulesCS) }, { g_TraceReflectAlphaRulesCS, sizeof(g_TraceReflectAlphaRulesCS) },
			{ g_TraceReflectMatRulesCS, sizeof(g_TraceReflectMatRulesCS) }, { g_TraceReflectMatAlphaRulesCS, sizeof(g_TraceReflectMatAlphaRulesCS) } };
		for (std::size_t i = 0; i < std::size(rules); ++i) {
			psoDesc.CS.pShaderBytecode = rules[i].first;
			psoDesc.CS.BytecodeLength = rules[i].second;
			if (FAILED(hr = CreatePso(psoDesc, reflectRulesPipeline_[i], kReflectRulesNames[i]))) {
				logger::warn("[RayTracing] The reflection shader {} with the new rules was rejected by the driver ({}); reflections keep the old rules there", i, HrString(hr));
				reflectRulesPipeline_[i].Reset();
			}
		}
		return true;
	}

	bool Backend::EnsureReflectTextures(std::uint32_t a_width, std::uint32_t a_height)
	{
		RecScope rec_(recorder_, RecOp::EnsureReflectTextures, a_width, a_height);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!ReflectAvailable() || !stagingHeap_ || !depthMask_.resource12)
			return false;
		if (a_width == reflectWidth_ && a_height == reflectHeight_ && ReflectReady())
			return true;
		// (48d) The third fence first (kept across resizes, like the RTAO one).
		if (!EnsureReflectFence())
			return false;
		ReleaseReflectResources();
		// (48d) The hit record is two R32_UINT words (type / confidence / distance, and the octahedral ray direction): the format the 48a
		// prep and output already share, so no new shared format has to be accepted by the driver. A failure switches the reflections off
		// (the reason on the page); everything then runs exactly as with RT Reflections Off.
		if (!CreateSharedTexture(a_width, a_height, kReflectFormat, true, false, reflectPrep_, "RayTracing ReflectPrep", false) ||
			!CreateSharedTexture(a_width, a_height, kReflectFormat, false, true, reflectOut_, "RayTracing ReflectOut", false) ||
			!CreateSharedTexture(a_width, a_height, kReflectFormat, false, true, reflectDir_, "RayTracing ReflectDir", false)) {
			reflectPrep_ = {};
			reflectOut_ = {};
			reflectDir_ = {};
			reflectFault_ = "could not create its shared textures (see the log)";
			logger::warn("[RayTracing] RT reflections: {}", reflectFault_);
			return false;
		}
		reflectCounter_ = CreateBuffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
		reflectCounterReadback_ = CreateBuffer(sizeof(std::uint32_t) * kReflectReadWords * kContexts, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
		void* mapped = nullptr;
		if (!reflectCounter_ || !reflectCounterReadback_ || FAILED(reflectCounterReadback_->Map(0, nullptr, &mapped)) || !mapped) {
			reflectPrep_ = {};
			reflectOut_ = {};
			reflectDir_ = {};
			reflectCounter_.Reset();
			reflectCounterReadback_.Reset();
			reflectFault_ = "could not create its ray counter";
			logger::warn("[RayTracing] RT reflections: {}", reflectFault_);
			return false;
		}
		reflectCounterMapped_ = static_cast<const std::uint32_t*>(mapped);
		reflectCounterValid_ = false;
		reflectWidth_ = a_width;
		reflectHeight_ = a_height;
		reflectBytes_ = static_cast<std::uint64_t>(a_width) * a_height * 12;  // (48d) prep + two record words
		WriteReflectDescriptors();
		logger::info("[RayTracing] RT reflections: textures {}x{} ({:.1f} MB)", a_width, a_height, static_cast<double>(reflectBytes_) / (1024.0 * 1024.0));
		return true;
	}

	void Backend::ReleaseReflectResources()
	{
		RecScope rec_(recorder_, RecOp::ReleaseReflectResources);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// A submission in flight may still use them: D3D12 keeps them until it is done (Retire).
		if (reflectPrep_.resource12)
			Retire(reflectPrep_.resource12, 0, nullptr);
		if (reflectOut_.resource12)
			Retire(reflectOut_.resource12, 0, nullptr);
		if (reflectDir_.resource12)
			Retire(reflectDir_.resource12, 0, nullptr);  // (48d)
		ReleaseReflectSurfaceTextures();  // (48f) sized with them
		ReleaseReflectWaterTexture();     // (53f)
		if (reflectCounterReadback_ && reflectCounterMapped_)
			reflectCounterReadback_->Unmap(0, nullptr);
		reflectCounterMapped_ = nullptr;
		if (reflectCounter_)
			Retire(reflectCounter_, 0, nullptr);
		if (reflectCounterReadback_)
			Retire(reflectCounterReadback_, 0, nullptr);
		reflectCounter_.Reset();
		reflectCounterReadback_.Reset();
		reflectPrep_ = {};
		reflectOut_ = {};
		reflectDir_ = {};
		reflectWidth_ = reflectHeight_ = 0;
		reflectBytes_ = 0;
		reflectCounterValid_ = false;
		for (auto& context : contexts_)
			context.reflectPending = false;
		stats_.lastReflectGpuMs = -1.0f;
		stats_.reflectPixelsPerFrame = -1;
		stats_.reflectNoAnswerPerFrame = -1;  // (U1-3)
		stats_.reflectTracedLastFrame = false;
		stats_.reflectSubmittedLastFrame = false;
		if (stagingHeap_ && device_) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = kReflectFormat;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynReflect + 1));
			device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynReflect + 3));  // (48d)
			D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
			nullSrv.Format = kReflectFormat;
			nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullSrv.Texture2D.MipLevels = 1;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynReflect + 2));
		}
	}

	void Backend::WriteReflectDescriptors()
	{
		if (!stagingHeap_ || !reflectPipeline_ || !reflectOut_.resource12 || !reflectPrep_.resource12 || !reflectDir_.resource12)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kDepthMaskFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(depthMask_.resource12.Get(), &srvDesc, StagingCpu(kDynReflect));
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kReflectFormat;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(reflectOut_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynReflect + 1));
		srvDesc.Format = kReflectFormat;
		device_->CreateShaderResourceView(reflectPrep_.resource12.Get(), &srvDesc, StagingCpu(kDynReflect + 2));
		device_->CreateUnorderedAccessView(reflectDir_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynReflect + 3));  // (48d)
	}

	bool Backend::EnsureReflectWaterTexture(std::uint32_t a_width, std::uint32_t a_height)
	{
		RecScope rec_(recorder_, RecOp::EnsureReflectWaterTexture, a_width, a_height);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (53f) RT water reflections: last frame's water surface height (R32_FLOAT, the format Point Light Shadows on Water already shares).
		if (!ReflectAvailable() || !stagingHeap_ || a_width == 0 || a_height == 0)
			return false;
		if (reflectWater_.resource12 && reflectWaterWidth_ == a_width && reflectWaterHeight_ == a_height)
			return true;
		ReleaseReflectWaterTexture();
		if (!CreateSharedTexture(a_width, a_height, kPointWaterDistFormat, true, false, reflectWater_, "RayTracing ReflectWaterHeight", false)) {
			reflectWater_ = {};
			logger::warn("[RayTracing] RT water reflections: could not create the water height texture; no water rays");
			return false;
		}
		// No water known yet.
		const float none[4] = { 3.0e38f, 3.0e38f, 3.0e38f, 3.0e38f };
		if (device11_) {
			ComPtr<ID3D11DeviceContext> context11;
			device11_->GetImmediateContext(&context11);
			if (context11)
				context11->ClearUnorderedAccessViewFloat(reflectWater_.uav11.Get(), none);
		}
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kPointWaterDistFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(reflectWater_.resource12.Get(), &srvDesc, StagingCpu(kDynReflectWater));
		reflectWaterWidth_ = a_width;
		reflectWaterHeight_ = a_height;
		logger::info("[RayTracing] RT water reflections: water height texture {}x{}", a_width, a_height);
		return true;
	}

	void Backend::ReleaseReflectWaterTexture()
	{
		RecScope rec_(recorder_, RecOp::ReleaseReflectWaterTexture);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (reflectWater_.resource12)
			Retire(reflectWater_.resource12, 0, nullptr);
		reflectWater_ = {};
		reflectWaterWidth_ = reflectWaterHeight_ = 0;
		if (stagingHeap_ && device_) {
			D3D12_SHADER_RESOURCE_VIEW_DESC nullSrv{};
			nullSrv.Format = kPointWaterDistFormat;
			nullSrv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
			nullSrv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
			nullSrv.Texture2D.MipLevels = 1;
			device_->CreateShaderResourceView(nullptr, &nullSrv, StagingCpu(kDynReflectWater));
		}
	}

	bool Backend::EnsureReflectFence()
	{
		// (48d) The third fence: shared like the RTAO one (D3D12 signals behind the reflection list, D3D11 waits on the GPU). Created once.
		if (reflectFence_ && reflectFence11_)
			return true;
		reflectFence_.Reset();
		reflectFence11_.Reset();
		HRESULT hr;
		if (FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&reflectFence_)))) {
			reflectFence_.Reset();
			reflectFault_ = std::format("could not create its fence ({})", HrString(hr));
			logger::warn("[RayTracing] RT reflections: {}", reflectFault_);
			return false;
		}
		HANDLE shared = nullptr;
		if (FAILED(hr = device_->CreateSharedHandle(reflectFence_.Get(), nullptr, GENERIC_ALL, nullptr, &shared))) {
			reflectFence_.Reset();
			reflectFault_ = std::format("could not share its fence ({})", HrString(hr));
			logger::warn("[RayTracing] RT reflections: {}", reflectFault_);
			return false;
		}
		hr = device11_->OpenSharedFence(shared, IID_PPV_ARGS(&reflectFence11_));
		CloseHandle(shared);
		if (FAILED(hr)) {
			reflectFence_.Reset();
			reflectFence11_.Reset();
			reflectFault_ = std::format("D3D11 could not open its fence ({})", HrString(hr));
			logger::warn("[RayTracing] RT reflections: {}", reflectFault_);
			return false;
		}
		reflectFenceValue_ = 0;
		pendingReflectWait_ = 0;
		return true;
	}

	bool Backend::RecordReflectList(CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame, D3D12_GPU_DESCRIPTOR_HANDLE a_table)
	{
		// (48d) The reflection rays' own list (same allocator as the prep / trace / RTAO lists, all closed by now), submitted behind the
		// RTAO list (or behind the trace) and signalling the third fence: the RTAO fence no longer waits for them.
		stats_.reflectTracedLastFrame = false;
		reflectMatLastFrame_ = false;  // (48f)
		if (!a_input.reflect || !ReflectAvailable() || !ReflectReady() || !reflectFence_ || !reflectFence11_ || !a_context.reflectList || !depthMask_.resource12 ||
			!tlas_)
			return false;
		auto* list = a_context.reflectList.Get();
		HRESULT hr;
		if (FAILED(hr = list->Reset(a_context.allocator.Get(), nullptr))) {
			Fail("reflection command list Reset", hr);
			return false;
		}
		ID3D12DescriptorHeap* heaps[] = { descriptorHeap_.Get() };
		list->SetDescriptorHeaps(1, heaps);
		RecordReflectTrace(list, a_context, a_index, a_input, a_alphaFrame, a_table);
		if (FAILED(hr = list->Close())) {
			Fail("reflection command list Close", hr);
			stats_.reflectTracedLastFrame = false;
			return false;
		}
		return true;
	}

	void Backend::RecordReflectTrace(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame,
		D3D12_GPU_DESCRIPTOR_HANDLE a_table)
	{
		// (48d) In its own list (every shared texture in COMMON between lists): its own transitions, timestamps and counter.
		D3D12_RESOURCE_BARRIER pre[4] = {
			Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(reflectPrep_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(reflectOut_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			Transition(reflectDir_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		};
		a_list->ResourceBarrier(4, pre);
		// (53f) The water height (written by D3D11 after last frame's water draws): read by the water class.
		ID3D12Resource* water = reflectWater_.resource12.Get();
		if (water) {
			D3D12_RESOURCE_BARRIER waterPre = Transition(water, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			a_list->ResourceBarrier(1, &waterPre);
		}
		const UINT queryBase = static_cast<UINT>(Schedule::TsLayout::Reflect(kContexts, a_index));
		if (timestampHeap_)
			a_list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase);
		const bool alpha = a_input.reflect->alpha && a_alphaFrame && reflectAlphaPipeline_ && alphaUv_ && a_context.alphaInfoBuffer;
		// (48f) Capture Materials: the RT_MATERIAL variant where this context's instance table was written, the attribute buffer and the surface
		// record exist (and, on a frame with cut-outs, its alpha twin); otherwise the 48e variant (the D3D11 side then sees no material record).
		const bool material = a_input.materials && a_context.instanceAttrWritten && a_context.instanceAttrBuffer && attr_ && ReflectSurfaceReady() &&
		                      (alpha ? reflectMatAlphaPipeline_ != nullptr : reflectMatPipeline_ != nullptr);
		reflectMatLastFrame_ = material;
		if (material) {
			D3D12_RESOURCE_BARRIER surfPre[2] = {
				Transition(reflectSurf0_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				Transition(reflectSurf1_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			};
			a_list->ResourceBarrier(2, surfPre);
		}
		ID3D12PipelineState* pipeline = alpha ? reflectAlphaPipeline_.Get() : reflectPipeline_.Get();
		if (material)
			pipeline = alpha ? reflectMatAlphaPipeline_.Get() : reflectMatPipeline_.Get();
		// (R1 / R2) The new rules (TraceReflectCS kFlagRayStart, kFlagCharTable).
		const std::size_t variant = (alpha ? 1u : 0u) + (material ? 2u : 0u);
		const bool rules = (std::bit_cast<std::uint32_t>(a_input.reflect->constants.params[1]) & 0x600000u) != 0u && reflectRulesPipeline_[variant];
		if (rules)
			pipeline = reflectRulesPipeline_[variant].Get();
		// (S3.1a C5) Count Unanswered Lights: the Mat variants' count twins (the other variants have no sun or lamp rays).
		const std::size_t countVariant = (alpha ? 1u : 0u) + (rules ? 2u : 0u);
		const bool count = material && countWanted_ && EnsureCountPipelines() && countReflectPipeline_[countVariant];
		a_context.reflectCounted = count;
		countReflectLast_ = count;
		if (count)
			pipeline = countReflectPipeline_[countVariant].Get();
		a_list->SetComputeRootSignature(reflectRootSignature_.Get());
		a_list->SetPipelineState(pipeline);
		a_list->SetComputeRoot32BitConstants(0, sizeof(ReflectTraceConstants) / 4, &a_input.reflect->constants, 0);
		a_list->SetComputeRootShaderResourceView(1, tlas_->GetGPUVirtualAddress());
		a_list->SetComputeRootDescriptorTable(2, a_table);
		a_list->SetComputeRootUnorderedAccessView(3, reflectCounter_->GetGPUVirtualAddress());
		if (alpha) {
			a_list->SetComputeRootShaderResourceView(4, a_context.alphaInfoBuffer->GetGPUVirtualAddress());
			a_list->SetComputeRootShaderResourceView(5, alphaUv_->GetGPUVirtualAddress());
			auto alphaTable = descriptorHeap_->GetGPUDescriptorHandleForHeapStart();
			alphaTable.ptr += static_cast<UINT64>(descriptorSize_) * (kAlphaDescriptorBase - 1);
			a_list->SetComputeRootDescriptorTable(6, alphaTable);
		}
		if (material) {
			a_list->SetComputeRootShaderResourceView(7, a_context.instanceAttrBuffer->GetGPUVirtualAddress());
			a_list->SetComputeRootShaderResourceView(8, attr_->GetGPUVirtualAddress());
		}
		a_list->Dispatch((a_input.renderWidth + 7) / 8, (a_input.renderHeight + 7) / 8, 1);
		if (timestampHeap_)
			a_list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 1);
		if (material) {
			D3D12_RESOURCE_BARRIER surfPost[2] = {
				Transition(reflectSurf0_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
				Transition(reflectSurf1_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			};
			a_list->ResourceBarrier(2, surfPost);
		}
		D3D12_RESOURCE_BARRIER post[4] = {
			Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(reflectPrep_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(reflectOut_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			Transition(reflectDir_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
		};
		a_list->ResourceBarrier(4, post);
		if (water) {
			D3D12_RESOURCE_BARRIER waterPost = Transition(water, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			a_list->ResourceBarrier(1, &waterPost);
		}
		D3D12_RESOURCE_BARRIER toCopy = Transition(reflectCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
		a_list->ResourceBarrier(1, &toCopy);
		a_list->CopyBufferRegion(reflectCounterReadback_.Get(), sizeof(std::uint32_t) * kReflectReadWords * a_index, reflectCounter_.Get(), 0,
			sizeof(std::uint32_t) * kReflectReadWords);  // (S3.1a C5) word 0 and the Count Unanswered Lights words 1 - 8; (U1-3) 9
		D3D12_RESOURCE_BARRIER toUav = Transition(reflectCounter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		a_list->ResourceBarrier(1, &toUav);
		if (timestampHeap_ && timestampReadback_)
			a_list->ResolveQueryData(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase, 2, timestampReadback_.Get(), sizeof(std::uint64_t) * queryBase);
		a_context.reflectPending = true;
		a_context.reflectFrame = ++reflectFrame_;
		stats_.reflectTracedLastFrame = true;
	}

	float Backend::WaitForAO()
	{
		RecScope rec_(recorder_, RecOp::WaitForAO);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (46f) The second fence (GPU-side): right before the first D3D11 pass that reads the RTAO result.
		if (pendingAOWait_ == 0 || !context11_ || !aoFence11_)
			return 0.0f;
		const std::int64_t start = QpcNow();
		const std::uint64_t value = pendingAOWait_;
		pendingAOWait_ = 0;
		if (FAILED(context11_->Wait(aoFence11_.Get(), value)))
			Fail("D3D11 Wait (RTAO)", E_FAIL);
		return static_cast<float>(QpcToMs(QpcNow() - start));
	}

	// ---------------------------------------------------------------------------------------------
	// (49b) RT fog (TraceFogCS)
	// ---------------------------------------------------------------------------------------------

	bool Backend::CreateFogPipeline()
	{
		// Its own root signature: constants b0 (48), TLAS t0 (2), table (depth t5, sun u0, light vis u1, light ids u2) (1), sources t1 (2);
		// the alpha-tested variants also records t2 (2), texcoords t3 (2), table (copy layers t4, bindless t0 space1) (1), s0. 58 DWORDs.
		D3D12_DESCRIPTOR_RANGE ranges[5]{};
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[0].NumDescriptors = 1;
		ranges[0].BaseShaderRegister = 5;
		ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[1].NumDescriptors = 3;
		ranges[1].BaseShaderRegister = 0;
		ranges[1].OffsetInDescriptorsFromTableStart = 1;
		// (R8) Water This Frame: the surface SRV t6 and the own-lights UAV u3, at kDynFogWater (set 0: offset 19 from kDynFog; set 1: kDynFog + 4 + 19). Ranges inside
		// the existing table: the root signature stays 58 DWORDs.
		static_assert(kDynFogWater - kDynFog == 19 && kDynFogWater + 5 < kDynamicDescriptors);
		ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[2].NumDescriptors = 1;
		ranges[2].BaseShaderRegister = 6;
		ranges[2].OffsetInDescriptorsFromTableStart = kDynFogWater - kDynFog;
		ranges[3].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[3].NumDescriptors = 1;
		ranges[3].BaseShaderRegister = 3;
		ranges[3].OffsetInDescriptorsFromTableStart = kDynFogWater - kDynFog + 1;
		// (R8 telemetry) The counters, UAV u4 (raw buffer) at kDynFogCount (set 0: offset 21; set 1: kDynFog + 4 + 21). Inside the same table: still 58 DWORDs.
		static_assert(kDynFogCount - kDynFog == 21 && kDynFogCount + 4 < kDynamicDescriptors);
		ranges[4].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[4].NumDescriptors = 1;
		ranges[4].BaseShaderRegister = 4;
		ranges[4].OffsetInDescriptorsFromTableStart = kDynFogCount - kDynFog;
		D3D12_DESCRIPTOR_RANGE alphaRanges[2]{};
		alphaRanges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[0].NumDescriptors = 1;
		alphaRanges[0].BaseShaderRegister = 4;
		alphaRanges[0].OffsetInDescriptorsFromTableStart = 0;
		alphaRanges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		alphaRanges[1].NumDescriptors = kAlphaTextureSlots;
		alphaRanges[1].BaseShaderRegister = 0;
		alphaRanges[1].RegisterSpace = 1;
		alphaRanges[1].OffsetInDescriptorsFromTableStart = 1;
		// (50d) 64-DWORD budget: constants, TLAS t0 / t1 / t2 / t3, two tables.
		static constexpr RootSignatureBudget kBudget{ sizeof(FogTraceConstants) / 4, 4, 2 };
		static_assert(kBudget.Dwords() <= kMaxRootSignatureDwords, "the RT fog root signature is over 64 DWORDs");
		D3D12_ROOT_PARAMETER params[7]{};
		static_assert(std::extent_v<decltype(params)> == kBudget.Parameters());
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[0].Constants.ShaderRegister = 0;
		params[0].Constants.Num32BitValues = sizeof(FogTraceConstants) / 4;
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[1].Descriptor.ShaderRegister = 0;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[2].DescriptorTable.NumDescriptorRanges = 5;  // (R8) + the water ranges and the counters
		params[2].DescriptorTable.pDescriptorRanges = ranges;
		params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[3].Descriptor.ShaderRegister = 1;
		params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[4].Descriptor.ShaderRegister = 2;
		params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[5].Descriptor.ShaderRegister = 3;
		params[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[6].DescriptorTable.NumDescriptorRanges = 2;
		params[6].DescriptorTable.pDescriptorRanges = alphaRanges;
		params[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_STATIC_SAMPLER_DESC sampler{};
		sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
		sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
		sampler.MaxLOD = D3D12_FLOAT32_MAX;
		sampler.ShaderRegister = 0;
		sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.NumParameters = kBudget.Parameters();
		rootDesc.pParameters = params;
		rootDesc.NumStaticSamplers = 1;
		rootDesc.pStaticSamplers = &sampler;
		ComPtr<ID3DBlob> blob, error;
		HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
		if (SUCCEEDED(hr))
			NoteRootSignature("fog", blob.Get());  // (54e) the self-test root signature record
		if (FAILED(hr) || FAILED(hr = CreateRootSig(blob.Get(), fogRootSignature_, "fogRootSignature_"))) {
			logger::warn("[RayTracing] RT fog root signature failed ({}); the volumetric fog keeps the shadow map", HrString(hr));
			fogRootSignature_.Reset();
			return false;
		}
		struct Variant
		{
			const void* code;
			std::size_t size;
			ComPtr<ID3D12PipelineState>* pso;
			const char* name;
			const char* fullName;  // (54o) CreatePso's name
		};
		const Variant variants[] = {
			{ g_TraceFogSunCS, sizeof(g_TraceFogSunCS), &fogSunPipeline_, "sun", "fogSunPipeline_" },
			{ g_TraceFogSunAlphaCS, sizeof(g_TraceFogSunAlphaCS), &fogSunAlphaPipeline_, "sun (alpha-tested)", "fogSunAlphaPipeline_" },
			{ g_TraceFogLightsCS, sizeof(g_TraceFogLightsCS), &fogLightPipeline_, "point lights", "fogLightPipeline_" },
			{ g_TraceFogLightsAlphaCS, sizeof(g_TraceFogLightsAlphaCS), &fogLightAlphaPipeline_, "point lights (alpha-tested)", "fogLightAlphaPipeline_" },
			{ g_TraceFogWaterCS, sizeof(g_TraceFogWaterCS), &fogWaterPipeline_, "water lights (R8)", "fogWaterPipeline_" },
			{ g_TraceFogWaterAlphaCS, sizeof(g_TraceFogWaterAlphaCS), &fogWaterAlphaPipeline_, "water lights (R8, alpha-tested)", "fogWaterAlphaPipeline_" },
		};
		for (const auto& v : variants) {
			D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
			psoDesc.pRootSignature = fogRootSignature_.Get();
			psoDesc.CS.pShaderBytecode = v.code;
			psoDesc.CS.BytecodeLength = v.size;
			if (FAILED(hr = CreatePso(psoDesc, *v.pso, v.fullName))) {
				logger::warn("[RayTracing] The RT fog {} shader was rejected by the driver ({})", v.name, HrString(hr));
				v.pso->Reset();
			}
		}
		if (!PsoPresent(fogSunPipeline_) || !PsoPresent(fogLightPipeline_)) {  // (54o) a queued one is checked at the publication
			fogFault_ = "its ray query shaders were rejected by the driver";
			return false;
		}
		return true;
	}

	bool Backend::EnsureFogFence()
	{
		// The fourth fence: shared like the reflection one (D3D12 signals behind the fog list, D3D11 waits on the GPU a frame later).
		if (fogFence_ && fogFence11_)
			return true;
		fogFence_.Reset();
		fogFence11_.Reset();
		HRESULT hr;
		if (FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fogFence_)))) {
			fogFence_.Reset();
			fogFault_ = std::format("could not create its fence ({})", HrString(hr));
			logger::warn("[RayTracing] RT fog: {}", fogFault_);
			return false;
		}
		HANDLE shared = nullptr;
		if (FAILED(hr = device_->CreateSharedHandle(fogFence_.Get(), nullptr, GENERIC_ALL, nullptr, &shared))) {
			fogFence_.Reset();
			fogFault_ = std::format("could not share its fence ({})", HrString(hr));
			logger::warn("[RayTracing] RT fog: {}", fogFault_);
			return false;
		}
		hr = device11_->OpenSharedFence(shared, IID_PPV_ARGS(&fogFence11_));
		CloseHandle(shared);
		if (FAILED(hr)) {
			fogFence_.Reset();
			fogFence11_.Reset();
			fogFault_ = std::format("D3D11 could not open its fence ({})", HrString(hr));
			logger::warn("[RayTracing] RT fog: {}", fogFault_);
			return false;
		}
		fogFenceValue_ = 0;
		pendingFogWait_ = 0;
		fogWaited11_ = 0;
		return true;
	}

	bool Backend::EnsureFogTextures(std::uint32_t a_gridX, std::uint32_t a_gridY, std::uint32_t a_gridZ)
	{
		RecScope rec_(recorder_, RecOp::EnsureFogTextures, a_gridX, a_gridY, a_gridZ);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!FogAvailable() || !stagingHeap_ || a_gridX == 0 || a_gridY == 0 || a_gridZ == 0)
			return false;
		if (FogTexturesReady(a_gridX, a_gridY, a_gridZ))
			return true;
		ReleaseFogTextures();
		if (!EnsureFogFence())
			return false;
		const std::uint32_t halfX = (a_gridX + 1) / 2, halfY = (a_gridY + 1) / 2;
		const std::uint32_t sunH = a_gridY * ((a_gridZ + 1) / 2), lightH = halfY * a_gridZ;
		for (std::uint32_t set = 0; set < 2; ++set) {
			if (!CreateSharedTexture(a_gridX, sunH, DXGI_FORMAT_R8G8B8A8_UNORM, false, true, fogSun_[set], "RayTracing Fog Sun", false) ||
				!CreateSharedTexture(halfX, lightH, DXGI_FORMAT_R8G8B8A8_UNORM, false, true, fogLightVis_[set], "RayTracing Fog Light Visibility", false) ||
				!CreateSharedTexture(halfX, lightH, DXGI_FORMAT_R8G8B8A8_UNORM, false, true, fogLightId_[set], "RayTracing Fog Light Ids", false)) {
				ReleaseFogTextures();
				fogFault_ = "could not create its shared textures";
				logger::warn("[RayTracing] RT fog: {}", fogFault_);
				return false;
			}
		}
		fogGridX_ = a_gridX;
		fogGridY_ = a_gridY;
		fogGridZ_ = a_gridZ;
		fogBytes_ = 2ull * 4ull * (static_cast<std::uint64_t>(a_gridX) * sunH + 2ull * halfX * lightH);
		WriteFogDescriptors();
		logger::info("[RayTracing] RT fog textures for a {}x{}x{} froxel grid ({:.1f} MB, two sets)", a_gridX, a_gridY, a_gridZ, fogBytes_ / 1048576.0);
		return true;
	}

	void Backend::ReleaseFogTextures()
	{
		RecScope rec_(recorder_, RecOp::ReleaseFogTextures);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// A submission in flight may still write them: D3D12 keeps them until it is done (Retire).
		for (std::uint32_t set = 0; set < 2; ++set) {
			for (auto* tex : { &fogSun_[set], &fogLightVis_[set], &fogLightId_[set] }) {
				if (tex->resource12)
					Retire(tex->resource12, 0, nullptr);
				*tex = {};
			}
		}
		fogGridX_ = fogGridY_ = fogGridZ_ = 0;
		fogBytes_ = 0;
		if (stagingHeap_ && device_) {
			D3D12_UNORDERED_ACCESS_VIEW_DESC nullUav{};
			nullUav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
			nullUav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
			for (std::uint32_t set = 0; set < 2; ++set)
				for (std::uint32_t k = 1; k < 4; ++k)
					device_->CreateUnorderedAccessView(nullptr, nullptr, &nullUav, StagingCpu(kDynFog + set * 4 + k));
		}
	}

	void Backend::WriteFogDescriptors()
	{
		if (!stagingHeap_)
			return;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		for (std::uint32_t set = 0; set < 2; ++set) {
			ID3D12Resource* const textures[3] = { fogSun_[set].resource12.Get(), fogLightVis_[set].resource12.Get(), fogLightId_[set].resource12.Get() };
			for (std::uint32_t k = 0; k < 3; ++k)
				device_->CreateUnorderedAccessView(textures[k], nullptr, &uavDesc, StagingCpu(kDynFog + set * 4 + 1 + k));
		}
	}

	bool Backend::RecordFogList(CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame, D3D12_GPU_DESCRIPTOR_HANDLE a_block)
	{
		// Its own list (same allocator as the prep / trace / RTAO / reflection lists, all closed by now), submitted last, signalling the
		// fourth fence. Every shared texture is in COMMON between lists.
		stats_.fogTracedLastFrame = stats_.fogSunLastFrame = stats_.fogLightsLastFrame = false;
		stats_.waterOwnLastFrame = false;  // (R8)
		const FogInput* fog = a_input.fog;
		a_context.fogCounted = false;  // (R8 telemetry)
		if (!fog || !FogAvailable() || !fogFence_ || !fogFence11_ || !a_context.fogList || !depthMask_.resource12 || !tlas_)
			return false;
		const std::uint32_t set = fog->set & 1u;
		// (R8) Water This Frame: the water's own lights may run without the fog (its textures then are not needed).
		const bool fogTex = (fog->sun || fog->lights) && FogTexturesReady(fog->constants.grid[0], fog->constants.grid[1], fog->constants.grid[2]) &&
		                    fogLightVis_[set].resource12 && fogLightId_[set].resource12;
		const bool water = fog->water && fogWaterPipeline_ && waterSurface_.resource12 && waterOwn_.resource12 && a_input.pointLights && a_context.pointBuffer &&
		                   stats_.pointTracedLastFrame;
		if (!fogTex && !water)
			return false;
		const bool lights = fogTex && fog->lights && a_input.pointLights && a_context.pointBuffer && stats_.pointTracedLastFrame;
		const bool sun = fogTex && fog->sun;
		if (!sun && !lights && !water)
			return false;
		auto* list = a_context.fogList.Get();
		HRESULT hr;
		if (FAILED(hr = list->Reset(a_context.allocator.Get(), nullptr))) {
			Fail("fog command list Reset", hr);
			return false;
		}
		ID3D12DescriptorHeap* heaps[] = { descriptorHeap_.Get() };
		list->SetDescriptorHeaps(1, heaps);
		// (R8) The fog atlases only with the fog (always, before R8), then the water textures.
		D3D12_RESOURCE_BARRIER pre[6] = {
			Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(fogSun_[set].resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			Transition(fogLightVis_[set].resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			Transition(fogLightId_[set].resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		};
		UINT preCount = fogTex ? 4u : 1u;
		if (water) {
			pre[preCount++] = Transition(waterSurface_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			pre[preCount++] = Transition(waterOwn_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		}
		list->ResourceBarrier(preCount, pre);
		TsBegin(list, a_index, Schedule::TsLayout::Pair::kFog);  // (S3.3 C3) after the four transitions: exact
		list->SetComputeRootSignature(fogRootSignature_.Get());
		list->SetComputeRoot32BitConstants(0, sizeof(FogTraceConstants) / 4, &fog->constants, 0);
		list->SetComputeRootShaderResourceView(1, tlas_->GetGPUVirtualAddress());
		list->SetComputeRootDescriptorTable(2, Offset(a_block, kDynFog + set * 4, descriptorSize_));
		const bool alpha = fog->alpha && a_alphaFrame && alphaUv_ && a_context.alphaInfoBuffer;
		if (alpha) {
			list->SetComputeRootShaderResourceView(4, a_context.alphaInfoBuffer->GetGPUVirtualAddress());
			list->SetComputeRootShaderResourceView(5, alphaUv_->GetGPUVirtualAddress());
			auto alphaTable = descriptorHeap_->GetGPUDescriptorHandleForHeapStart();
			alphaTable.ptr += static_cast<UINT64>(descriptorSize_) * (kAlphaDescriptorBase - 1);
			list->SetComputeRootDescriptorTable(6, alphaTable);
		}
		const std::uint32_t gx = fog->constants.grid[0], gy = fog->constants.grid[1], gz = fog->constants.grid[2];
		constexpr std::uint32_t kSlicesPerThread = 8;  // TraceFogCS kSlicesPerThread
		if (sun) {
			list->SetPipelineState(alpha && fogSunAlphaPipeline_ ? fogSunAlphaPipeline_.Get() : fogSunPipeline_.Get());
			list->Dispatch((gx + 7) / 8, (gy + 7) / 8, (gz + kSlicesPerThread - 1) / kSlicesPerThread);
		}
		if (lights) {
			list->SetComputeRootShaderResourceView(3, a_context.pointBuffer->GetGPUVirtualAddress());
			list->SetPipelineState(alpha && fogLightAlphaPipeline_ ? fogLightAlphaPipeline_.Get() : fogLightPipeline_.Get());
			list->Dispatch(((gx + 1) / 2 + 7) / 8, ((gy + 1) / 2 + 7) / 8, (gz + kSlicesPerThread - 1) / kSlicesPerThread);
		}
		if (water) {
			// (R8) The water's own lights: one thread per render pixel (TraceFogCS FOG_WATER), with its own constants.
			const auto& wc = fog->waterConstants;
			list->SetComputeRoot32BitConstants(0, sizeof(FogTraceConstants) / 4, &wc, 0);
			list->SetComputeRootShaderResourceView(3, a_context.pointBuffer->GetGPUVirtualAddress());
			list->SetPipelineState(alpha && fogWaterAlphaPipeline_ ? fogWaterAlphaPipeline_.Get() : fogWaterPipeline_.Get());
			const auto w = static_cast<std::uint32_t>(wc.renderSize[0]), h = static_cast<std::uint32_t>(wc.renderSize[1]);
			TsBegin(list, a_index, Schedule::TsLayout::Pair::kWater);  // (D2 cost audit) F7 water_own_gpu_ms
			list->Dispatch((w + 7) / 8, (h + 7) / 8, 1);
			TsEnd(list, a_index, Schedule::TsLayout::Pair::kWater);
		}
		// (R8 telemetry) The R8 kernels' counters to this context's read-back slot (CollectFogCounts). The old arm's list does not copy.
		const bool counted = fogCounter_ && fogCounterReadback_ && (water || (lights && (fog->constants.grid[3] & kFogFlagRest) != 0u));
		if (counted) {
			D3D12_RESOURCE_BARRIER toCopy = Transition(fogCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
			list->ResourceBarrier(1, &toCopy);
			list->CopyBufferRegion(fogCounterReadback_.Get(), sizeof(std::uint32_t) * kFogCountWords * a_index, fogCounter_.Get(), 0, sizeof(std::uint32_t) * kFogCountWords);
			D3D12_RESOURCE_BARRIER toUav = Transition(fogCounter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			list->ResourceBarrier(1, &toUav);
		}
		D3D12_RESOURCE_BARRIER post[6] = {
			Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(fogSun_[set].resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			Transition(fogLightVis_[set].resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			Transition(fogLightId_[set].resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
		};
		UINT postCount = fogTex ? 4u : 1u;
		if (water) {
			post[postCount++] = Transition(waterSurface_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			post[postCount++] = Transition(waterOwn_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
		}
		list->ResourceBarrier(postCount, post);
		TsEnd(list, a_index, Schedule::TsLayout::Pair::kFog);
		TsResolve(list, a_index, TsBit(Schedule::TsLayout::Pair::kFog) | TsBit(Schedule::TsLayout::Pair::kWater));  // (S3.3 review SF1) the end of the fog list
		if (FAILED(hr = list->Close())) {
			contexts_[a_index].tsScopes = static_cast<std::uint8_t>(contexts_[a_index].tsScopes & ~(TsBit(Schedule::TsLayout::Pair::kFog) | TsBit(Schedule::TsLayout::Pair::kWater)));  // (S3.3 review N2)
			Fail("fog command list Close", hr);
			return false;
		}
		stats_.fogSunLastFrame = sun;
		stats_.fogLightsLastFrame = lights;
		stats_.fogSetLastFrame = set;
		stats_.waterOwnLastFrame = water;  // (R8)
		a_context.fogCounted = counted;
		return true;
	}

	bool Backend::WaitForFog(std::uint64_t a_value)
	{
		RecScope rec_(recorder_, RecOp::WaitForFog, a_value);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// The fourth fence (GPU-side): right before the D3D11 fog pass that reads last frame's set.
		if (a_value == 0 || !context11_ || !fogFence11_ || fogWaited11_ >= a_value)
			return false;
		if (pendingFogWait_ <= a_value)
			pendingFogWait_ = 0;
		fogWaited11_ = a_value;
		if (FAILED(context11_->Wait(fogFence11_.Get(), a_value))) {
			Fail("D3D11 Wait (fog)", E_FAIL);
			return false;
		}
		return true;
	}

	bool Backend::WaitForReflections()
	{
		RecScope rec_(recorder_, RecOp::WaitForReflections);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (48d) The third fence (GPU-side): right before the first D3D11 pass that reads the hit record.
		if (pendingReflectWait_ == 0 || !context11_ || !reflectFence11_)
			return false;
		const std::uint64_t value = pendingReflectWait_;
		pendingReflectWait_ = 0;
		if (FAILED(context11_->Wait(reflectFence11_.Get(), value))) {
			Fail("D3D11 Wait (reflections)", E_FAIL);
			return false;
		}
		return true;
	}

	void Backend::Shutdown(bool a_waitForGpu)
	{
		RecScope rec_(recorder_, RecOp::Shutdown, a_waitForGpu);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		StopPsoWorkers();  // (54o) a deferred start still compiling: cancelled and joined before anything it uses goes
		// (46q) Everything handed to the submit thread goes out first (its lists and fences are released below).
		if (queue_)
			StopSubmitThread();
		else {
			submitStaged_.clear();
			submitOn_ = false;
		}
		if (!submitDetached_) {
			// (46q) Not at process exit: the submit thread was detached there and may have died holding the lock.
			std::scoped_lock lock(submitMutex_);
			submitError_ = S_OK;
			submitErrorWhat_.clear();
		}
		d3d12OnlySignal_ = d3d11WaitedFor_ = 0;
		if (a_waitForGpu && fence_ && fenceEvent_ && lastSubmitted_ && fence_->GetCompletedValue() < lastSubmitted_) {
			if (SUCCEEDED(fence_->SetEventOnCompletion(lastSubmitted_, fenceEvent_)))
				WaitForSingleObject(fenceEvent_, 2000);
		}
		// (46f) The last RTAO list (behind the second fence) too.
		if (a_waitForGpu && aoFence_ && fenceEvent_ && aoFenceValue_ && aoFence_->GetCompletedValue() < aoFenceValue_) {
			if (SUCCEEDED(aoFence_->SetEventOnCompletion(aoFenceValue_, fenceEvent_)))
				WaitForSingleObject(fenceEvent_, 2000);
		}
		// (48d) And the last reflection list (behind the third fence).
		if (a_waitForGpu && reflectFence_ && fenceEvent_ && reflectFenceValue_ && reflectFence_->GetCompletedValue() < reflectFenceValue_) {
			if (SUCCEEDED(reflectFence_->SetEventOnCompletion(reflectFenceValue_, fenceEvent_)))
				WaitForSingleObject(fenceEvent_, 2000);
		}
		// (54o-b) An orderly shutdown keeps the session pipeline cache (with its device reference); a failure or a removed device drops it.
		if (failed_ || deviceRemovedSeen_ || (device_ && FAILED(device_->GetDeviceRemovedReason())))
			DropKept(failed_ ? "the backend failed" : "the device was removed");
		ready_ = false;
		// (45n) Whatever the release thread still holds goes first (it never touches anything else of ours).
		StopReleaseThread();
		StopPoolThread();  // (46g) before the device goes
		for (auto* pool : Pools())
			pool->Reset();
		postbuildOwner_.clear();
		transition_ = false;
		prepared_ = false;
		preparedContext_ = 0;
		retireAhead_ = 1;
		if (postbuildReadback_ && postbuildMapped_)
			postbuildReadback_->Unmap(0, nullptr);
		postbuildMapped_ = nullptr;
		blas_.clear();
		freeHandles_.clear();
		buildQueue_.clear();
		retired_.clear();
		for (auto& context : contexts_) {
			if (context.instanceBuffer && context.instanceMapped)
				context.instanceBuffer->Unmap(0, nullptr);
			if (context.alphaInfoBuffer && context.alphaInfoMapped)
				context.alphaInfoBuffer->Unmap(0, nullptr);
			if (context.boneBuffer && context.boneMapped)
				context.boneBuffer->Unmap(0, nullptr);
			if (context.skinTable && context.skinTableMapped)
				context.skinTable->Unmap(0, nullptr);  // (S1.4a C4)
			if (context.surfaceTable && context.surfaceTableMapped)
				context.surfaceTable->Unmap(0, nullptr);
			if (context.tessTable && context.tessTableMapped)
				context.tessTable->Unmap(0, nullptr);  // (54n E)
			if (context.pointBuffer && context.pointMapped)
				context.pointBuffer->Unmap(0, nullptr);
			if (context.reflectLampBuffer && context.reflectLampMapped)
				context.reflectLampBuffer->Unmap(0, nullptr);  // (53h)
			if (context.instanceAttrBuffer && context.instanceAttrMapped)
				context.instanceAttrBuffer->Unmap(0, nullptr);  // (48f)
			NormalsReleaseContext(context);  // (53v)
			if (context.dbgTableBuffer && context.dbgTableMapped)
				context.dbgTableBuffer->Unmap(0, nullptr);  // (53z)
			context = {};
		}
		// (46b)
		if (pointCounterReadback_ && pointCounterMapped_)
			pointCounterReadback_->Unmap(0, nullptr);
		pointCounterMapped_ = nullptr;
		pointNearSkip_.Reset();  // (50i)
		pointNearSkipReadback_.Reset();
		pointNearSkipPipeline_.Reset();
		pointNearSkipAlphaPipeline_.Reset();
		pointNearSkipRecorded_ = false;
		pointCounter_.Reset();
		pointCounterReadback_.Reset();
		pointVis_ = {};
		pointIdx_ = {};
		pointWide_ = {};  // (48a)
		// (53z) The debug tools.
		dbgPointPipeline_.Reset();
		dbgPointAlphaPipeline_.Reset();
		dbgSunPipeline_.Reset();
		dbgSunAlphaPipeline_.Reset();
		dbgSunCharPipeline_.Reset();
		dbgSunCharAlphaPipeline_.Reset();
		dbgPipelinesMade_ = dbgFailed_ = false;
		ResetDiagnosticJobs();  // (54r F4) every diagnostic job of this device (a new start asks again)
		dbgPixel_ = {};
		dbgPixelWidth_ = dbgPixelHeight_ = 0;
		dbgProbe_.Reset();
		dbgProbeReadback_.Reset();
		dbgZero_.Reset();
		dbgProbeInFlight_ = dbgProbeReady_ = false;
		dbgPixelView_ = 0;
		pointRem_ = {};   // (50n)
		pointBand_ = {};  // (R6)
		pointWidePrev_.Reset();
		pointBlueNoise_.Reset();  // (50b)
		pointBlueNoiseUpload_.Reset();
		pointBlueNoiseCopyPending_ = pointBlueNoiseRetirePending_ = false;
		pointWideBytes_ = 0;
		pointWidth_ = pointHeight_ = 0;
		pointBytes_ = 0;
		pointCounterValid_ = false;
		pointFrame_ = 0;
		pointFault_.clear();
		pointPipeline_.Reset();
		pointAlphaPipeline_.Reset();
		for (auto& p : pointRulesPipeline_)  // (D9-56)
			p.Reset();
		pointAlphaLastFrame_ = false;
		hairPipeline_.Reset();  // (53aj)
		hairRulesPipeline_.Reset();  // (A2)
		for (auto& p : countPointPipeline_)  // (S3.1a C5)
			p.Reset();
		countHairPipeline_.Reset();
		for (auto& p : countReflectPipeline_)
			p.Reset();
		countCreated_ = countFailed_ = false;
		countFailReason_.clear();
		countPointLast_ = countReflectLast_ = false;
		hairRecorded_ = false;
		pointRootSignature_.Reset();
		// (U1-3)
		if (sunCounterReadback_ && sunCounterMapped_)
			sunCounterReadback_->Unmap(0, nullptr);
		sunCounterMapped_ = nullptr;
		sunCounter_.Reset();
		sunCounterReadback_.Reset();
		sunCounterValid_ = false;
		// (46f)
		if (aoCounterReadback_ && aoCounterMapped_)
			aoCounterReadback_->Unmap(0, nullptr);
		aoCounterMapped_ = nullptr;
		aoCounter_.Reset();
		aoCounterReadback_.Reset();
		aoRaw_ = {};
		aoWidth_ = aoHeight_ = 0;
		aoBytes_ = 0;
		aoCounterValid_ = false;
		aoFrame_ = 0;
		aoFault_.clear();
		aoPipeline_.Reset();
		aoAlphaPipeline_.Reset();
		for (auto& p : aoRulesPipeline_)  // (D9-56)
			p.Reset();
		aoRootSignature_.Reset();
		aoFence11_.Reset();
		aoFence_.Reset();
		aoFenceValue_ = 0;
		pendingAOWait_ = 0;
		aoNormal_ = {};  // (47j)
		aoBent_ = {};    // (49a)
		aoBentWidth_ = aoBentHeight_ = 0;
		aoNormalWidth_ = aoNormalHeight_ = 0;
		// (48a)
		if (reflectCounterReadback_ && reflectCounterMapped_)
			reflectCounterReadback_->Unmap(0, nullptr);
		reflectCounterMapped_ = nullptr;
		reflectCounter_.Reset();
		reflectCounterReadback_.Reset();
		reflectPrep_ = {};
		reflectOut_ = {};
		reflectDir_ = {};  // (48d)
		reflectFence11_.Reset();
		reflectFence_.Reset();
		reflectFenceValue_ = 0;
		pendingReflectWait_ = 0;
		// (49b) RT fog.
		for (std::uint32_t set = 0; set < 2; ++set) {
			fogSun_[set] = {};
			fogLightVis_[set] = {};
			fogLightId_[set] = {};
		}
		fogGridX_ = fogGridY_ = fogGridZ_ = 0;
		fogBytes_ = 0;
		ReleaseFogCounter();  // (R8 telemetry)
		waterSurface_ = {};  // (R8)
		waterOwn_ = {};
		fogFault_.clear();
		fogFence11_.Reset();
		fogFence_.Reset();
		fogFenceValue_ = 0;
		pendingFogWait_ = 0;
		fogWaited11_ = 0;
		fogSunPipeline_.Reset();
		fogSunAlphaPipeline_.Reset();
		fogLightPipeline_.Reset();
		fogLightAlphaPipeline_.Reset();
		fogRootSignature_.Reset();
		reflectWidth_ = reflectHeight_ = 0;
		reflectBytes_ = 0;
		reflectCounterValid_ = false;
		reflectFrame_ = 0;
		reflectFault_.clear();
		reflectPipeline_.Reset();
		reflectAlphaPipeline_.Reset();
		reflectRootSignature_.Reset();
		// (48f) Capture Materials.
		reflectMatPipeline_.Reset();
		reflectMatAlphaPipeline_.Reset();
		for (auto& p : reflectRulesPipeline_)
			p.Reset();
		reflectSurf0_ = {};
		reflectSurf1_ = {};
		reflectSurfBytes_ = 0;
		reflectMatLastFrame_ = false;
		attr_.Reset();  // the GPU is done (or the process ends): no retire
		worldSurf_.Reset();  // (fix54m F4) likewise
		worldSurfNext_.Reset();
		worldSurfLiveBytes_ = worldSurfBytes_ = 0;
		worldSurfAlloc_.Reset(0);
		retiredWorldSurf_.clear();
		worldSurfUsed_ = worldSurfBlocks_ = worldSurfRecords_ = worldSurfTriangles_ = 0;
		worldSurfFailed_ = false;
		ReleaseMaterialResources();
		matStats_ = {};
		attrFailed_ = false;
		stagingHeap_.Reset();
		depthMask_ = {};
		visibility_ = {};
		textureWidth_ = textureHeight_ = 0;
		tlas_.Reset();
		scratch_.Reset();
		tlasBytes_ = scratchBytes_ = 0;
		tlasCapacity_ = 0;
		postbuild_.Reset();
		postbuildReadback_.Reset();
		timestampHeap_.Reset();
		timestampReadback_.Reset();
		descriptorHeap_.Reset();
		alphaPipeline_.Reset();
		pipeline_.Reset();
		for (auto& p : sunRulesPipeline_)  // (D9-56)
			p.Reset();
		// (45h) (49c) under the alpha lock (the loading-screen thread may be in RecordAlphaCopies)
		std::scoped_lock alphaShutdownLock(alphaTexMutex_);
		alphaTextures_.clear();
		freeAlphaTextures_.clear();
		alphaTextureIndex_.clear();
		alphaCopyQueue_.clear();
		freeAlphaLayers_.clear();
		nextAlphaLayer_ = 0;
		fineCopyQueue_.clear();  // (R7 Q8) the 1024 copies went with alphaTextures_
		freeFineSlots_.clear();
		nextFineSlot_ = 0;
		retiredFineSlots_.clear();
		fineLive_ = fineRefused_ = 0;
		fineBytes_ = 0;
		retiredAlphaLayers_.clear();
		retiredAlphaUv_.clear();
		alphaInfos_.clear();
		freeAlphaInfos_.clear();
		alphaInfoLive_ = 0;
		alphaInfoVersion_ = 1;
		alphaUv_.Reset();
		alphaUvFree_.clear();
		alphaUvUsed_ = 0;
		for (auto& uav : alphaLayerUavs_)
			uav.Reset();
		alphaLayers11_.Reset();
		alphaLayers12_.Reset();
		alphaCopyCB_.Reset();
		alphaCopySampler_.Reset();
		alphaLayerFormat_ = DXGI_FORMAT_UNKNOWN;
		alphaLayerCount_ = 0;
		alphaLayersFailed_ = false;
		alphaFault_.clear();
		alphaStats_ = {};
		// (45i)
		skins_.clear();
		freeSkins_.clear();
		skinUploadQueue_.clear();
		skinScratch_.Reset();
		skinScratchBytes_ = 0;
		skinLive_ = 0;
		skinFault_.clear();
		skinStats_ = {};
		skinReady_.clear();
		// (47l) Wind meshes (their ranges went with the pools above).
		winds_.clear();
		freeWinds_.clear();
		windSources_.clear();  // (47n)
		freeWindSources_.clear();
		windSourcesLive_ = 0;
		windUploadQueue_.clear();
		windScratch_.Reset();
		windScratchBytes_ = 0;
		windLive_ = 0;
		windFault_.clear();
		windStats_ = {};
		windRecorded_ = false;
		windMustSubmit_ = false;
		windPipeline_.Reset();
		windRootSignature_.Reset();
		// (46m) Merged BLASes (their pool is gone with the pools above) and the sun fence.
		skinGroups_.clear();
		skinGroupFrame_.clear();
		sunFence11_.Reset();
		sunFence_.Reset();
		sunFenceValue_ = 0;
		pendingSunWait_ = 0;
		sunFenceFailed_ = false;
		afterFence11_.Reset();  // (47u)
		afterFence_.Reset();
		afterFenceValue_ = 0;
		afterFenceFailed_ = false;
		charAlphaPipeline_.Reset();
		charPipeline_.Reset();
		NormalsRelease();  // (53v)
		skinMergedPipeline_.Reset();  // (S1.4a C4)
		surfaceMergedPipeline_.Reset();
		skinTessPipeline_.Reset();  // (54n E)
		skinTessNormalsPipeline_.Reset();
		skinMergedRootSignature_.Reset();
		mergedSkinOff_.clear();
		mergedPipelineOff_.clear();  // (fix SF3)
		mergedSurfaceOff_.clear();
		skinningFrames_ = 0;
		skinPipeline_.Reset();
		skinRootSignature_.Reset();
		rootSignature_.Reset();
		fence11_.Reset();
		fence_.Reset();
		queue_.Reset();
		device_.Reset();
		context11_.Reset();
		device11_.Reset();
		if (fenceEvent_)
			CloseHandle(fenceEvent_);
		fenceEvent_ = nullptr;
		fenceValue_ = lastSubmitted_ = 0;
		cursor_ = 0;
		stats_ = {};
		check_ = {};
	}

	ComPtr<ID3D12Resource> Backend::CreateBuffer(std::uint64_t a_bytes, D3D12_HEAP_TYPE a_heap, D3D12_RESOURCE_STATES a_state, bool a_uav,
		Util::FrameTrace::VramOwner a_owner)
	{
		D3D12_HEAP_PROPERTIES heap{};
		heap.Type = a_heap;
		D3D12_RESOURCE_DESC desc{};
		desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		desc.Width = std::max<std::uint64_t>(a_bytes, 256);
		desc.Height = 1;
		desc.DepthOrArraySize = 1;
		desc.MipLevels = 1;
		desc.SampleDesc.Count = 1;
		desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		desc.Flags = a_uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
		ComPtr<ID3D12Resource> resource;
		if (FAILED(device_->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, a_state, nullptr, IID_PPV_ARGS(&resource))))
			return nullptr;
		// (53af) E.: a default debug name for DRED's page-fault report (callers that know better rename it).
		Util::Dred::Name(resource.Get(), std::format("CS RayTracing buffer ({} heap{}, {} bytes)", a_heap == D3D12_HEAP_TYPE_UPLOAD ? "upload" : a_heap == D3D12_HEAP_TYPE_READBACK ? "readback" : "default",
											  a_uav ? ", UAV" : "", desc.Width));
		// (46p) Counted per owner (upload / read-back heaps are system memory: their own owners).
		const auto owner = a_heap == D3D12_HEAP_TYPE_UPLOAD ? Util::FrameTrace::VramOwner::RtUpload :
		                   a_heap == D3D12_HEAP_TYPE_READBACK ? Util::FrameTrace::VramOwner::RtReadback :
		                                                         a_owner;
		Util::FrameTrace::TagVram(resource.Get(), owner, (desc.Width + 0xFFFFull) & ~0xFFFFull);
		if (a_heap == D3D12_HEAP_TYPE_DEFAULT && ResidencyHigh())
			ApplyResidency(resource.Get());  // (46p)
		return resource;
	}

	void Backend::ApplyResidency(ID3D12Pageable* const* a_objects, std::size_t a_count)
	{
		// (46p) Keep Our GPU Memory Resident. The device is free-threaded (the pool thread calls this too).
		ComPtr<ID3D12Device1> device1;
		if (!device_ || FAILED(device_.As(&device1)))
			return;
		std::vector<ID3D12Pageable*> objects;
		objects.reserve(a_count);
		for (std::size_t i = 0; i < a_count; ++i)
			if (a_objects[i])
				objects.push_back(a_objects[i]);
		if (objects.empty())
			return;
		const D3D12_RESIDENCY_PRIORITY priority = ResidencyHigh() ? D3D12_RESIDENCY_PRIORITY_HIGH : D3D12_RESIDENCY_PRIORITY_NORMAL;
		const std::vector<D3D12_RESIDENCY_PRIORITY> priorities(objects.size(), priority);
		const HRESULT hr = device1->SetResidencyPriority(static_cast<UINT>(objects.size()), objects.data(), priorities.data());
		static bool logged = false;
		if (FAILED(hr) && !logged) {
			logged = true;
			logger::warn("[RayTracing] SetResidencyPriority failed ({})", HrString(hr));
		}
	}

	void Backend::SetResidencyHigh(bool a_high)
	{
		RecScope rec_(recorder_, RecOp::SetResidencyHigh, a_high);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (residencyHigh_.load(std::memory_order_relaxed) == a_high)
			return;
		residencyHigh_.store(a_high, std::memory_order_relaxed);
		if (!ready_)
			return;
		// What exists now (upload / read-back heaps are system memory: not listed).
		std::vector<ID3D12Pageable*> objects;
		for (auto* pool : Pools()) {
			if (pool->heap == D3D12_HEAP_TYPE_UPLOAD)
				continue;
			for (const auto& block : pool->blocks)
				if (block.live && block.resource)
					objects.push_back(block.resource.Get());
		}
		for (auto* resource : { tlas_.Get(), scratch_.Get(), skinScratch_.Get(), alphaUv_.Get(), alphaLayers12_.Get(), postbuild_.Get(), pointCounter_.Get(),
				 aoCounter_.Get(), depthMask_.resource12.Get(), visibility_.resource12.Get(), pointVis_.resource12.Get(), pointIdx_.resource12.Get(),
				 aoRaw_.resource12.Get(), aoNormal_.resource12.Get(), aoBent_.resource12.Get(), pointWide_.resource12.Get(), pointWidePrev_.Get(), pointRem_.resource12.Get(), pointBand_.resource12.Get(), fogSun_[0].resource12.Get(), fogSun_[1].resource12.Get(),
				 fogLightVis_[0].resource12.Get(), fogLightVis_[1].resource12.Get(), fogLightId_[0].resource12.Get(), fogLightId_[1].resource12.Get() })
			if (resource)
				objects.push_back(resource);
		ApplyResidency(objects.data(), objects.size());
		logger::info("[RayTracing] Residency priority {} for {} resources", a_high ? "high" : "normal", objects.size());
	}

	void Backend::ReleaseIdleResources()
	{
		RecScope rec_(recorder_, RecOp::ReleaseIdleResources);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (46p) Free When Off. Retire keeps each D3D12 object until the GPU is done with it.
		if (!ready_)
			return;
		if (scratch_) {
			Retire(scratch_, scratchBytes_, &stats_.scratchBytes);
			scratch_.Reset();
			scratchBytes_ = 0;
		}
		if (tlas_) {
			Retire(tlas_, tlasBytes_, &stats_.tlasBytes);
			tlas_.Reset();
			tlasBytes_ = 0;
			tlasCapacity_ = 0;
		}
		if (skinScratch_) {
			Retire(skinScratch_, skinScratchBytes_, &skinStats_.scratchBytes);
			skinScratch_.Reset();
			skinScratchBytes_ = 0;
		}
		if (windScratch_) {  // (47l) recreated by the next refit
			Retire(windScratch_, windScratchBytes_, &windStats_.scratchBytes);
			windScratch_.Reset();
			windScratchBytes_ = 0;
		}
		if (depthMask_.resource12)
			Retire(depthMask_.resource12, 0, nullptr);
		if (visibility_.resource12)
			Retire(visibility_.resource12, 0, nullptr);
		if (refNormal_.resource12)
			Retire(refNormal_.resource12, 0, nullptr);  // (U3-3)
		refNormal_ = {};
		refNormalRecorded_ = false;
		if (surfId_.resource12)
			Retire(surfId_.resource12, 0, nullptr);  // (F2-D)
		surfId_ = {};
		surfIdRecorded_ = false;
		depthMask_ = {};
		visibility_ = {};
		textureWidth_ = textureHeight_ = 0;
		stats_.sharedTextureBytes = 0;
		logger::info("[RayTracing] Switched off: shared textures, scratch and TLAS released (46p Free When Off)");
	}

	bool Backend::CheckSharedFormat(DXGI_FORMAT a_format, bool a_d3d11Store, bool a_d3d12Store, const char* a_name, bool a_fatal)
	{
		// A D3D11 texture shared with D3D12 needs a format the driver marks as shareable: the
		// two-channel formats (R32G32, R8G8, ...) are not on the guaranteed list and the driver
		// refuses them with E_INVALIDARG. Every bit this texture relies on is checked here so a
		// refusal names the exact reason instead of failing inside CreateTexture2D.
		UINT support11 = 0;
		if (FAILED(device11_->CheckFormatSupport(a_format, &support11)))
			support11 = 0;
		D3D11_FEATURE_DATA_FORMAT_SUPPORT2 support11b{ a_format, 0 };
		if (FAILED(device11_->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &support11b, sizeof(support11b))))
			support11b.OutFormatSupport2 = 0;
		D3D12_FEATURE_DATA_FORMAT_SUPPORT support12{ a_format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE };
		if (FAILED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support12, sizeof(support12))))
			support12 = { a_format, D3D12_FORMAT_SUPPORT1_NONE, D3D12_FORMAT_SUPPORT2_NONE };

		std::string missing;
		auto need = [&](bool a_ok, const char* a_what) {
			if (!a_ok)
				missing += missing.empty() ? std::string(a_what) : std::string(", ") + a_what;
		};
		need((support11b.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_SHAREABLE) != 0, "D3D11 shareable");
		need((support11 & D3D11_FORMAT_SUPPORT_TEXTURE2D) != 0, "D3D11 texture2D");
		need((support11 & D3D11_FORMAT_SUPPORT_SHADER_LOAD) != 0, "D3D11 shader load");
		need((support11 & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW) != 0, "D3D11 typed UAV");
		need(!a_d3d11Store || (support11b.OutFormatSupport2 & D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0, "D3D11 typed UAV store");
		need((support12.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) != 0, "D3D12 texture2D");
		need((support12.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_LOAD) != 0, "D3D12 shader load");
		need(!a_d3d12Store || (support12.Support1 & D3D12_FORMAT_SUPPORT1_TYPED_UNORDERED_ACCESS_VIEW) != 0, "D3D12 typed UAV");
		need(!a_d3d12Store || (support12.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE) != 0, "D3D12 typed UAV store");

		const std::string bits = std::format("format {}, D3D11 support 0x{:08X} / 0x{:08X}, D3D12 support 0x{:08X} / 0x{:08X}",
			static_cast<int>(a_format), support11, support11b.OutFormatSupport2, static_cast<std::uint32_t>(support12.Support1),
			static_cast<std::uint32_t>(support12.Support2));
		if (!missing.empty()) {
			const std::string error = std::format("{}: the GPU / driver lacks {} ({})", a_name, missing, bits);
			if (!a_fatal) {
				logger::info("[RayTracing] {}", error);
				lastSharedError_ = error;  // (53ax)
				return false;
			}
			lastError_ = error;
			logger::error("[RayTracing] {}", lastError_);
			failed_ = true;
			return false;
		}
		logger::info("[RayTracing] {}: {}", a_name, bits);
		return true;
	}

	bool Backend::CreateSharedTexture(std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, bool a_d3d11Store, bool a_d3d12Store,
		SharedTexture& o_texture, const char* a_name, bool a_fatal)
	{
		if (!CheckSharedFormat(a_format, a_d3d11Store, a_d3d12Store, a_name, a_fatal))
			return false;
		// (46b) Not fatal (point lights): a failure is logged and only that part goes off.
		auto fail = [&](const std::string& a_operation, HRESULT a_result) {
			if (a_fatal)
				return this->Fail(a_operation, a_result);
			logger::warn("[RayTracing] {} failed ({})", a_operation, HrString(a_result));
			lastSharedError_ = std::format("{} failed ({})", a_operation, HrString(a_result));  // (53ax)
			return false;
		};
		// Same creation path as Neural Rendering's D3D12Interop (proven in game): D3D11 creates the
		// texture with an NT handle, D3D12 opens it (state COMMON, no simultaneous access).
		D3D11_TEXTURE2D_DESC desc{};
		desc.Width = a_width;
		desc.Height = a_height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
		SharedTexture texture;
		const std::string what = std::format("{} ({}x{}, format {})", a_name, a_width, a_height, static_cast<int>(a_format));
		HRESULT hr = device11_->CreateTexture2D(&desc, nullptr, &texture.resource11);
		if (FAILED(hr))
			return fail(std::format("CreateTexture2D (shared) {}", what), hr);
		Util::SetResourceName(texture.resource11.Get(), a_name);
		if (FAILED(hr = device11_->CreateShaderResourceView(texture.resource11.Get(), nullptr, &texture.srv11)) ||
			FAILED(hr = device11_->CreateUnorderedAccessView(texture.resource11.Get(), nullptr, &texture.uav11)))
			return fail(std::format("shared texture views {}", what), hr);
		ComPtr<IDXGIResource1> dxgiResource;
		if (FAILED(hr = texture.resource11.As(&dxgiResource)))
			return fail("IDXGIResource1", hr);
		HANDLE handle = nullptr;
		if (FAILED(hr = dxgiResource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle)))
			return fail(std::format("CreateSharedHandle {}", what), hr);
		hr = device_->OpenSharedHandle(handle, IID_PPV_ARGS(&texture.resource12));
		CloseHandle(handle);
		if (FAILED(hr))
			return fail(std::format("OpenSharedHandle {}", what), hr);
		Util::Dred::Name(texture.resource12.Get(), std::format("CS RayTracing shared {}", what));  // (53af) E.
		if (ResidencyHigh())
			ApplyResidency(texture.resource12.Get());  // (46p) the D3D11 side: FrameTrace's create hook (eviction priority)
		o_texture = std::move(texture);
		return true;
	}

	bool Backend::EnsureTextures(std::uint32_t a_width, std::uint32_t a_height, std::string& o_reason)
	{
		RecScope rec_(recorder_, RecOp::EnsureTextures, a_width, a_height);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!ready_)
			return false;
		if (a_width == textureWidth_ && a_height == textureHeight_ && depthMask_.resource12 && visibility_.resource12)
			return true;
		// The old pair may still be read by a submission in flight: D3D12 keeps them until it is done.
		if (depthMask_.resource12)
			Retire(depthMask_.resource12, 0, nullptr);
		if (visibility_.resource12)
			Retire(visibility_.resource12, 0, nullptr);
		if (refNormal_.resource12)
			Retire(refNormal_.resource12, 0, nullptr);  // (U3-3)
		refNormal_ = {};
		refNormalRecorded_ = false;
		if (surfId_.resource12)
			Retire(surfId_.resource12, 0, nullptr);  // (F2-D)
		surfId_ = {};
		surfIdRecorded_ = false;
		depthMask_ = {};
		visibility_ = {};
		textureWidth_ = textureHeight_ = 0;
		// Only formats on D3D11's guaranteed-shareable list (R32_FLOAT and R8G8B8A8_UNORM are also
		// what Neural Rendering shares in game). DepthMask: depth, sign bit = engine mask already 0
		// (written by D3D11, read by D3D12). Visibility: r visibility, g coverage (written by D3D12).
		if (!CreateSharedTexture(a_width, a_height, kDepthMaskFormat, true, false, depthMask_, "RayTracing DepthMask") ||
			!CreateSharedTexture(a_width, a_height, kVisibilityFormat, false, true, visibility_, "RayTracing Visibility")) {
			o_reason = lastError_;
			return false;
		}
		refNormalFailed_ = false;  // (contract S) the reference normal is made on use (MatchRefNormal)
		// (F2-D) The per-pixel surface identity (Visibility.hlsli SurfaceIdentityStore): written by D3D12 (one trace pass per frame), read by the
		// D3D11 no-answer fills (NoAnswerFill.hlsli NaSurfId, t28). Not fatal: without it no pass writes one and those fills take no donor.
		if (!CreateSharedTexture(a_width, a_height, kSurfIdFormat, false, true, surfId_, "RayTracing SurfaceIdentity", false)) {
			surfId_ = {};
			logger::warn("[RayTracing] The surface identity texture {}x{} could not be made: pixels without an answer take no donor in the D3D11 fills", a_width, a_height);
		}
		textureWidth_ = a_width;
		textureHeight_ = a_height;
		stats_.sharedTextureBytes = static_cast<std::uint64_t>(a_width) * a_height * (4 + 4);
		if (surfId_.resource12)
			stats_.sharedTextureBytes += static_cast<std::uint64_t>(a_width) * a_height * 4;  // (F2-D)
		WriteDescriptors();
		if (pointVis_.resource12)
			WritePointDescriptors();  // (46b) the depth SRV of its table
		if (aoRaw_.resource12)
			WriteAODescriptors();  // (46f) likewise
		if (reflectOut_.resource12)
			WriteReflectDescriptors();  // (48a) likewise
		logger::info("[RayTracing] Shared textures {}x{}", a_width, a_height);
		return true;
	}

	void Backend::WriteDescriptors()
	{
		// (46f) Into the staging heap; each submission records with its own copy (PublishDescriptors).
		D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = kDepthMaskFormat;
		srvDesc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srvDesc.Texture2D.MipLevels = 1;
		device_->CreateShaderResourceView(depthMask_.resource12.Get(), &srvDesc, StagingCpu(kDynSun));
		D3D12_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
		uavDesc.Format = kVisibilityFormat;
		uavDesc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
		device_->CreateUnorderedAccessView(visibility_.resource12.Get(), nullptr, &uavDesc, StagingCpu(kDynSun + 1));
	}

	D3D12_CPU_DESCRIPTOR_HANDLE Backend::StagingCpu(std::uint32_t a_slot) const
	{
		auto cpu = stagingHeap_->GetCPUDescriptorHandleForHeapStart();
		cpu.ptr += static_cast<SIZE_T>(descriptorSize_) * a_slot;
		return cpu;
	}

	D3D12_GPU_DESCRIPTOR_HANDLE Backend::PublishDescriptors(std::size_t a_index)
	{
		// (46f) The context's block is used only by its own submissions, and a context is recorded only once its last
		// submission (and RTAO list) completed: this copy never rewrites a descriptor the GPU may still read.
		const UINT block = kDynamicBase + static_cast<UINT>(a_index) * kDynamicDescriptors;
		auto dst = descriptorHeap_->GetCPUDescriptorHandleForHeapStart();
		dst.ptr += static_cast<SIZE_T>(descriptorSize_) * block;
		device_->CopyDescriptorsSimple(kDynamicDescriptors, dst, stagingHeap_->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		auto gpu = descriptorHeap_->GetGPUDescriptorHandleForHeapStart();
		gpu.ptr += static_cast<UINT64>(descriptorSize_) * block;
		return gpu;
	}

	void Backend::Retire(ComPtr<ID3D12Pageable> a_object, std::uint64_t a_bytes, std::uint64_t* a_counter)
	{
		if (!a_object)
			return;
		// The next value anyone signals: the done value of the list being recorded, or the next
		// frame's D3D11 signal, which the D3D11 queue only reaches after waiting for every
		// D3D12 submission so far. Either way everything that may use the object is finished.
		// (45n) RetireValue: +2 while builds / skinning go out without the D3D11 ready signal behind them.
		retired_.push_back(Retired{ RetireValue(), std::move(a_object), a_bytes, a_counter });
	}

	void Backend::CollectRetired()
	{
		if (!fence_)
			return;
		const std::int64_t start = QpcNow();
		const std::uint64_t completed = fence_->GetCompletedValue();
		// (45n) Release Thread: the objects are only moved out here; their (costly) final Release runs on the
		// worker. The D3D12 device is free-threaded and nothing else of ours references a retired object.
		std::vector<ComPtr<ID3D12Pageable>> handOff;
		std::uint32_t count = 0;
		std::erase_if(retired_, [&](Retired& a_entry) {
			if (a_entry.fence > completed)
				return false;
			if (a_entry.counter)
				*a_entry.counter -= std::min(*a_entry.counter, a_entry.bytes);
			++count;
			if (a_entry.object)
				handOff.push_back(std::move(a_entry.object));
			return true;
		});
		if (!handOff.empty()) {
			{
				std::scoped_lock lock(releaseMutex_);
				if (!releaseThread_.joinable()) {
					releaseStop_ = false;
					releaseThread_ = std::thread([this] { ReleaseThreadMain(); });
				}
				for (auto& object : handOff)
					releaseQueue_.push_back(std::move(object));
			}
			releaseCv_.notify_one();
		}
		CollectAlphaRetired(completed);
		CollectAttrRetired(completed);  // (48f)
		CollectWorldSurfRetired(completed);  // (fix54m F4)
		stats_.retiredLastCollect = count;
		stats_.retireLastMs = static_cast<float>(QpcToMs(QpcNow() - start));
		PumpPools();  // (46g) deferred pool frees, finished blocks, growth
	}

	void Backend::ReleaseThreadMain()
	{
		SetThreadDescription(GetCurrentThread(), L"CS RayTracing release");
		std::vector<ComPtr<ID3D12Pageable>> batch;
		for (;;) {
			{
				std::unique_lock lock(releaseMutex_);
				releaseCv_.wait(lock, [this] { return releaseStop_ || !releaseQueue_.empty(); });
				batch.swap(releaseQueue_);
				if (batch.empty() && releaseStop_)
					return;
			}
			const std::int64_t start = QpcNow();
			const auto n = batch.size();
			batch.clear();  // the final Release of each object
			workerReleaseMs_.store(static_cast<float>(QpcToMs(QpcNow() - start)), std::memory_order_relaxed);
			workerReleased_.fetch_add(n, std::memory_order_relaxed);
		}
	}

	void Backend::StopReleaseThread()
	{
		if (!releaseThread_.joinable()) {
			releaseQueue_.clear();
			return;
		}
		{
			std::scoped_lock lock(releaseMutex_);
			releaseStop_ = true;
		}
		releaseCv_.notify_one();
		if (releaseThread_.joinable())
			releaseThread_.join();  // drains the queue first
		std::scoped_lock lock(releaseMutex_);
		releaseQueue_.clear();
		releaseStop_ = false;
	}

	void Backend::CollectCompleted(std::uint64_t a_completed, std::uint64_t a_aoCompleted)
	{
		// (50f) Every finished context, oldest submission first (index order collected a newer one before an older one after the ring wrapped:
		// the older read-back was then skipped and the newer one averaged over both, hiding a single frame's count).
		std::array<std::size_t, kContexts> order{};
		std::size_t count = 0;
		for (std::size_t i = 0; i < kContexts; ++i)
			if (contexts_[i].fenceValue != 0 && contexts_[i].fenceValue <= a_completed && contexts_[i].aoFenceValue <= a_aoCompleted &&
				contexts_[i].reflectFenceValue <= ReflectCompleted() && contexts_[i].fogFenceValue <= FogCompleted())
				order[count++] = i;
		std::sort(order.begin(), order.begin() + count, [this](std::size_t a, std::size_t b) { return contexts_[a].fenceValue < contexts_[b].fenceValue; });
		for (std::size_t k = 0; k < count; ++k)
			CollectTimestamps(order[k]);
	}

	void Backend::TsBegin(ID3D12GraphicsCommandList* a_list, std::size_t a_index, Schedule::TsLayout::Pair a_pair)
	{
		if (!timestampHeap_ || !a_list || a_index >= kContexts)  // (S3.3 review N1)
			return;
		a_list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(Schedule::TsLayout::New(kContexts, a_index, a_pair)));
	}

	void Backend::TsEnd(ID3D12GraphicsCommandList* a_list, std::size_t a_index, Schedule::TsLayout::Pair a_pair)
	{
		// (S3.3 review SF1) EndQuery only: the pair is resolved once at the end of a list (TsResolve), as the prep pair is in the trace list.
		if (!timestampHeap_ || !timestampReadback_ || !a_list || a_index >= kContexts)
			return;
		const std::size_t base = Schedule::TsLayout::New(kContexts, a_index, a_pair);
		a_list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(base + 1));
		contexts_[a_index].tsEnded |= static_cast<std::uint8_t>(TsBit(a_pair));
	}

	void Backend::TsResolve(ID3D12GraphicsCommandList* a_list, std::size_t a_index, std::uint32_t a_mask)
	{
		// (S3.3 review SF1) At the end of a list, after every EndQuery it holds (the pairs of a_mask ended in it, or in an earlier list of the
		// same queue, as the prep pair): one ResolveQueryData per contiguous run of pairs (New(i, p) = block + 2p).
		if (!timestampHeap_ || !timestampReadback_ || !a_list || a_index >= kContexts)
			return;
		auto& context = contexts_[a_index];
		const std::uint32_t bits = context.tsEnded & a_mask;
		constexpr std::uint32_t kPairs = static_cast<std::uint32_t>(Schedule::TsLayout::Pair::kCount);
		for (std::uint32_t p = 0; p < kPairs;) {
			if (!((bits >> p) & 1u)) {
				++p;
				continue;
			}
			std::uint32_t q = p;
			while (q + 1 < kPairs && ((bits >> (q + 1)) & 1u))
				++q;
			const std::size_t base = Schedule::TsLayout::New(kContexts, a_index, static_cast<Schedule::TsLayout::Pair>(p));
			a_list->ResolveQueryData(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(base), 2 * (q - p + 1), timestampReadback_.Get(),
				sizeof(std::uint64_t) * base);
			p = q + 1;
		}
		context.tsEnded = static_cast<std::uint8_t>(context.tsEnded & ~bits);
		context.tsScopes = static_cast<std::uint8_t>(context.tsScopes | bits);
	}

	void Backend::CollectScopeTimestamps(std::size_t a_index)
	{
		// (S3.3 C3) Once per submission (its bits are cleared here): every pair it recorded, -1 for the ones it did not.
		auto& context = contexts_[a_index];
		const std::uint32_t scopes = context.tsScopes;
		if (scopes == 0)
			return;
		context.tsScopes = 0;
		using Pair = Schedule::TsLayout::Pair;
		constexpr std::size_t kPairs = static_cast<std::size_t>(Pair::kCount);
		float* const out[kPairs] = { &stats_.lastBlasGpuMs, &stats_.lastSkinGpuMs, &stats_.lastTlasGpuMs, &stats_.lastHairGpuMs, &stats_.lastFogGpuMs,
			&stats_.lastWaterGpuMs, &stats_.lastTessGpuMs };
		for (float* ms : out)
			*ms = -1.0f;
		if (!timestampReadback_ || timestampFrequency_ == 0)
			return;
		const SIZE_T offset = sizeof(std::uint64_t) * Schedule::TsLayout::New(kContexts, a_index, Pair::kBlas);
		D3D12_RANGE range{ offset, offset + sizeof(std::uint64_t) * 2 * kPairs };
		void* mapped = nullptr;
		if (FAILED(timestampReadback_->Map(0, &range, &mapped)) || !mapped)
			return;
		const auto* t = reinterpret_cast<const std::uint64_t*>(static_cast<const std::byte*>(mapped) + offset);
		const double toMs = 1000.0 / static_cast<double>(timestampFrequency_);
		for (std::size_t p = 0; p < kPairs; ++p)
			if ((scopes >> p) & 1u)
				*out[p] = t[2 * p + 1] >= t[2 * p] ? static_cast<float>(static_cast<double>(t[2 * p + 1] - t[2 * p]) * toMs) : -1.0f;
		D3D12_RANGE none{ 0, 0 };
		timestampReadback_->Unmap(0, &none);
	}

	void Backend::CollectTimestamps(std::size_t a_index)
	{
		auto& context = contexts_[a_index];
		CollectDebugProbe(a_index);  // (53z) a probe frame's record and pixel copies
		CollectScopeTimestamps(a_index);  // (S3.3 C3)
		CollectFogCounts(a_index);  // (R8 telemetry)
		// (U1-3) The sun trace's no-answer counter (words 0 - 2 per frame since the last read).
		if (context.sunCounterPending) {
			context.sunCounterPending = false;
			if (sunCounterMapped_) {
				const std::uint32_t* words = sunCounterMapped_ + static_cast<std::size_t>(kSunReadWords) * a_index;
				if (sunCounterValid_ && context.sunFrame > sunCounterLastFrame_) {
					const auto frames = static_cast<std::uint32_t>(context.sunFrame - sunCounterLastFrame_);
					stats_.sunNoAnswerPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[0] - sunCounterLast_[0]) / frames);
					stats_.sunFilledPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[1] - sunCounterLast_[1]) / frames);
					stats_.sunFallbackPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[2] - sunCounterLast_[2]) / frames);
					for (std::size_t i = 0; i < Stats::kSegCounters; ++i)  // (U2-3) the ray segment's counters
						stats_.segPerFrame[Stats::kSegSun][i] = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[3 + i] - sunCounterLast_[3 + i]) / frames);
				}
				if (!sunCounterValid_ || context.sunFrame > sunCounterLastFrame_) {
					std::copy_n(words, kSunReadWords, sunCounterLast_.begin());
					sunCounterLastFrame_ = context.sunFrame;
					sunCounterValid_ = true;
				}
			}
		}
		// (46b) The point-light trace of this submission: its ray counter (rays per frame since the last read)
		// and its two timestamps (read below with the others).
		const bool pointPending = context.pointPending;
		context.pointPending = false;
		if (pointPending && pointCounterMapped_) {
			const std::uint32_t* words = pointCounterMapped_ + static_cast<std::size_t>(kPointCounterWords) * a_index;
			const std::uint32_t value = words[0];
			if (pointCounterValid_ && context.pointFrame > pointCounterLastFrame_) {
				const auto frames = static_cast<std::uint32_t>(context.pointFrame - pointCounterLastFrame_);
				stats_.pointRaysPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(value - pointCounterLast_) / frames);
				// (46g) Top-K churn and the window beams' sampled pixels (traced / blocked), per frame.
				// (S3.1a C5) Count Unanswered Lights: words 56 - 63 per frame when this submission ran the count variants (-1 otherwise).
				for (std::size_t w = 0; w < stats_.unansweredPoint.size(); ++w)
					stats_.unansweredPoint[w] = context.pointCounted ? static_cast<std::int64_t>(static_cast<std::uint32_t>(words[56 + w] - pointCounterWords_[56 + w]) / frames) : -1;
				stats_.pointChurnPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[1] - pointCounterWords_[1]) / frames);
				stats_.pointWaterRaysPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[2] - pointCounterWords_[2]) / frames);  // (47j)
				// (48c) Extra Lights Where Crowded (words 4 - 5 move only on frames that ran it: the caller knows whether it did). (50f) Word 3
				// (pixels with a traced light) on every point trace.
				stats_.pointTracedPixelsPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[3] - pointCounterWords_[3]) / frames);
				stats_.pointExtraPixelsPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[4] - pointCounterWords_[4]) / frames);
				stats_.pointExtraWideWantPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[5] - pointCounterWords_[5]) / frames);
				stats_.pointWindowPixelsPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[6] - pointCounterWords_[6]) / frames);  // (53p)
				stats_.pointWindowDisplacePerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[7] - pointCounterWords_[7]) / frames);
				stats_.hairRaysPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[8] - pointCounterWords_[8]) / frames);  // (53aj)
				stats_.hairPixelsPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[9] - pointCounterWords_[9]) / frames);
				stats_.ayBodyPixelsPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[10] - pointCounterWords_[10]) / frames);  // (53ay)
				stats_.ayAddedPixelsPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[11] - pointCounterWords_[11]) / frames);
				stats_.azHairBudgetRaysPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[12] - pointCounterWords_[12]) / frames);  // (53az)
				stats_.azPointBudgetPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[13] - pointCounterWords_[13]) / frames);
				stats_.azUnreadablePerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(words[14] - pointCounterWords_[14]) / frames);
				// (U1-3) Pixels without an answer: the point trace's, the hair pass's skin receivers' (of them filled / fallen back).
				auto perFrame = [&](std::uint32_t a_word) { return static_cast<std::int64_t>(static_cast<std::uint32_t>(words[a_word] - pointCounterWords_[a_word]) / frames); };
				stats_.pointNoAnswerPerFrame = perFrame(kPointNoAnswerWord);
				stats_.hairNoAnswerPerFrame = perFrame(kHairNoAnswerWord);
				stats_.hairFilledPerFrame = perFrame(kHairFilledWord);
				stats_.hairFallbackPerFrame = perFrame(kHairFallbackWord);
				stats_.hairLampFallbackPerFrame = perFrame(kHairLampFallbackWord);
				for (std::uint32_t i = 0; i < Stats::kSegCounters; ++i) {  // (U2-3) the ray segment's counters (the PL_NEARSKIP variants leave them: their frames count 0)
					stats_.segPerFrame[Stats::kSegPoint][i] = perFrame(kPointSegWord + i);
					stats_.segPerFrame[Stats::kSegHair][i] = perFrame(kHairSegWord + i);
				}
				// (50f) Which trace(s) this read-back covers; a want in any of them (the undivided count) marks the newest.
				stats_.pointCounterReadTrace = context.pointFrame;
				stats_.pointCounterReadTraces = frames;
				if (words[5] != pointCounterWords_[5])
					stats_.pointExtraWideWantTrace = context.pointFrame;
				for (std::uint32_t slot = 0; slot < kPointBeamSlots; ++slot) {
					const std::uint32_t w = kPointBeamBase + slot * 2;
					stats_.beamTraced[slot] = static_cast<std::uint32_t>(words[w] - pointCounterWords_[w]) / frames;
					stats_.beamBlocked[slot] = static_cast<std::uint32_t>(words[w + 1] - pointCounterWords_[w + 1]) / frames;
				}
				++stats_.beamSamples;
				// (47w) Adaptive skip: the counted lights' lit / uncovered pixels per frame. Several frames in one read-back (contexts
				// collected together) are averaged under this submission's slot assignment (slots stay with their light while it lives).
				stats_.coverageCount = 0;
				for (std::uint32_t c = 0; c < context.coverageCount && c < kPointCoverageLights; ++c) {
					const auto& key = context.coverage[c];
					if (!key.light || key.slot >= kPointBeamSlots)
						continue;
					const std::uint32_t w = kPointCoverageBase + key.slot * 2;
					auto& out = stats_.coverage[stats_.coverageCount++];
					out.light = key.light;
					out.lit = static_cast<std::uint32_t>(words[w] - pointCounterWords_[w]) / frames;
					out.uncovered = static_cast<std::uint32_t>(words[w + 1] - pointCounterWords_[w + 1]) / frames;
				}
				if (context.coverageCount > 0)
					++stats_.coverageSamples;
			}
			// (53s) Not Through Walls: this submission's wall-test answers (the words hold their tokens: any read-back may carry them).
			std::copy_n(words + kPointPairWordBase, kPointPairs, stats_.pairWords.begin());
			++stats_.pairSamples;
			// (53am) Softness From the Opening: this submission's probe answers (tokens in their first words: any read-back may carry them).
			std::copy_n(words + kPointOpeningWordBase, kPointOpeningWords, stats_.openingWords.begin());
			++stats_.openingSamples;
			if (!pointCounterValid_ || context.pointFrame > pointCounterLastFrame_) {
				pointCounterLast_ = value;
				std::copy_n(words, kPointCounterWords, pointCounterWords_.begin());
				pointCounterLastFrame_ = context.pointFrame;
				pointCounterValid_ = true;
			}
		}
		// (46f) This submission's RTAO list: its ray counter and its two timestamps (own pair, after the point lights').
		if (context.aoPending) {
			context.aoPending = false;
			if (aoCounterMapped_) {
				const std::uint32_t value = aoCounterMapped_[static_cast<std::size_t>(kAOReadWords) * a_index];
				const std::uint32_t noAnswer = aoCounterMapped_[static_cast<std::size_t>(kAOReadWords) * a_index + 1u];  // (U1-3)
				if (aoCounterValid_ && context.aoFrame > aoCounterLastFrame_) {
					stats_.aoRaysPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(value - aoCounterLast_) / (context.aoFrame - aoCounterLastFrame_));
					stats_.aoNoAnswerPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(noAnswer - aoNoAnswerLast_) / (context.aoFrame - aoCounterLastFrame_));
					for (std::size_t i = 0; i < Stats::kSegCounters; ++i)  // (U2-3) the ray segment's counters
						stats_.segPerFrame[Stats::kSegAO][i] = static_cast<std::int64_t>(static_cast<std::uint32_t>(aoCounterMapped_[static_cast<std::size_t>(kAOReadWords) * a_index + 2u + i] - aoSegLast_[i]) / (context.aoFrame - aoCounterLastFrame_));
				}
				if (!aoCounterValid_ || context.aoFrame > aoCounterLastFrame_) {
					aoCounterLast_ = value;
					aoNoAnswerLast_ = noAnswer;
					for (std::size_t i = 0; i < Stats::kSegCounters; ++i)
						aoSegLast_[i] = aoCounterMapped_[static_cast<std::size_t>(kAOReadWords) * a_index + 2u + i];
					aoCounterLastFrame_ = context.aoFrame;
					aoCounterValid_ = true;
				}
			}
			if (timestampReadback_ && timestampFrequency_ != 0) {
				const SIZE_T aoOffset = sizeof(std::uint64_t) * Schedule::TsLayout::AO(kContexts, a_index);
				D3D12_RANGE aoRange{ aoOffset, aoOffset + sizeof(std::uint64_t) * 2 };
				void* aoMapped = nullptr;
				if (SUCCEEDED(timestampReadback_->Map(0, &aoRange, &aoMapped)) && aoMapped) {
					const auto* t = reinterpret_cast<const std::uint64_t*>(static_cast<const std::byte*>(aoMapped) + aoOffset);
					const std::uint64_t ab = t[0], ae = t[1];
					D3D12_RANGE none{ 0, 0 };
					timestampReadback_->Unmap(0, &none);
					if (ae >= ab)
						stats_.lastAOGpuMs = static_cast<float>(static_cast<double>(ae - ab) * 1000.0 / static_cast<double>(timestampFrequency_));
				}
			}
		}
		// (48a) This submission's reflection rays (in the RTAO list): pixels traced and their two timestamps.
		if (context.reflectPending) {
			context.reflectPending = false;
			if (reflectCounterMapped_) {
				const std::uint32_t* rwords = reflectCounterMapped_ + static_cast<std::size_t>(kReflectReadWords) * a_index;  // (S3.1a C5)
				const std::uint32_t value = rwords[0];
				if (reflectCounterValid_ && context.reflectFrame > reflectCounterLastFrame_)
				{
					stats_.reflectPixelsPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(value - reflectCounterLast_) / (context.reflectFrame - reflectCounterLastFrame_));
					for (std::size_t w = 0; w < stats_.unansweredReflect.size(); ++w)  // (S3.1a C5) words 1 - 2, -1 when no count variant ran
						stats_.unansweredReflect[w] = context.reflectCounted ?
						                                  static_cast<std::int64_t>(static_cast<std::uint32_t>(rwords[1 + w] - reflectCounterWords_[1 + w]) / (context.reflectFrame - reflectCounterLastFrame_)) :
						                                  -1;
					stats_.reflectNoAnswerPerFrame = static_cast<std::int64_t>(static_cast<std::uint32_t>(rwords[9] - reflectCounterWords_[9]) / (context.reflectFrame - reflectCounterLastFrame_));  // (U1-3)
					for (std::size_t i = 0; i < Stats::kSegCounters; ++i)  // (U2-3) the ray segment's counters
						stats_.segPerFrame[Stats::kSegReflect][i] = static_cast<std::int64_t>(static_cast<std::uint32_t>(rwords[10 + i] - reflectCounterWords_[10 + i]) / (context.reflectFrame - reflectCounterLastFrame_));
				}
				if (!reflectCounterValid_ || context.reflectFrame > reflectCounterLastFrame_) {
					reflectCounterLast_ = value;
					std::copy_n(rwords, kReflectReadWords, reflectCounterWords_.begin());
					reflectCounterLastFrame_ = context.reflectFrame;
					reflectCounterValid_ = true;
				}
			}
			if (timestampReadback_ && timestampFrequency_ != 0) {
				const SIZE_T offset = sizeof(std::uint64_t) * Schedule::TsLayout::Reflect(kContexts, a_index);
				D3D12_RANGE range{ offset, offset + sizeof(std::uint64_t) * 2 };
				void* mapped = nullptr;
				if (SUCCEEDED(timestampReadback_->Map(0, &range, &mapped)) && mapped) {
					const auto* t = reinterpret_cast<const std::uint64_t*>(static_cast<const std::byte*>(mapped) + offset);
					const std::uint64_t rb = t[0], re = t[1];
					D3D12_RANGE none{ 0, 0 };
					timestampReadback_->Unmap(0, &none);
					if (re >= rb)
						stats_.lastReflectGpuMs = static_cast<float>(static_cast<double>(re - rb) * 1000.0 / static_cast<double>(timestampFrequency_));
				}
			}
		}
		if (!context.timestampsPending || !timestampReadback_ || timestampFrequency_ == 0)
			return;
		context.timestampsPending = false;
		float pointMs = 0.0f;
		if (pointPending) {
			const SIZE_T pointOffset = sizeof(std::uint64_t) * Schedule::TsLayout::Point(kContexts, a_index);
			D3D12_RANGE pointRange{ pointOffset, pointOffset + sizeof(std::uint64_t) * 2 };
			void* pointMapped = nullptr;
			if (SUCCEEDED(timestampReadback_->Map(0, &pointRange, &pointMapped)) && pointMapped) {
				const auto* t = reinterpret_cast<const std::uint64_t*>(static_cast<const std::byte*>(pointMapped) + pointOffset);
				const std::uint64_t pb = t[0], pe = t[1];
				D3D12_RANGE none{ 0, 0 };
				timestampReadback_->Unmap(0, &none);
				if (pe >= pb)
					pointMs = static_cast<float>(static_cast<double>(pe - pb) * 1000.0 / static_cast<double>(timestampFrequency_));
			}
			stats_.lastPointGpuMs = pointMs;
		} else {
			stats_.lastPointGpuMs = -1.0f;
		}
		// (45l) Four per context: the prep submission (builds, skinning, TLAS) and the trace. Their sum is the
		// GPU work of our queue; the gap between them (the wait for the D3D11 depth copy) is not counted.
		const SIZE_T offset = sizeof(std::uint64_t) * Schedule::TsLayout::Prep(a_index);
		D3D12_RANGE range{ offset, offset + sizeof(std::uint64_t) * 4 };
		void* mapped = nullptr;
		if (FAILED(timestampReadback_->Map(0, &range, &mapped)) || !mapped)
			return;
		const auto* ticks = reinterpret_cast<const std::uint64_t*>(static_cast<const std::byte*>(mapped) + offset);
		const std::uint64_t prepBegin = ticks[0], prepEnd = ticks[1], begin = ticks[2], end = ticks[3];
		D3D12_RANGE written{ 0, 0 };
		timestampReadback_->Unmap(0, &written);
		if (end <= begin || prepEnd < prepBegin)
			return;
		const double toMs = 1000.0 / static_cast<double>(timestampFrequency_);
		stats_.lastPrepGpuMs = static_cast<float>(static_cast<double>(prepEnd - prepBegin) * toMs);
		stats_.lastPrepWork = context.work;  // (46p)
		LearnBuildCost(stats_.lastPrepGpuMs, context.work);  // (46q)
		// (46b) The trace interval holds the point-light dispatch: the sun's part alone, the point lights on their own.
		// (46m) Split Trace Sync: the interval ended with the sun already.
		stats_.lastTraceGpuMs = std::max(static_cast<float>(static_cast<double>(end - begin) * toMs) - (context.splitTrace ? 0.0f : pointMs), 0.0f);
		stats_.lastGpuMs = stats_.lastPrepGpuMs + stats_.lastTraceGpuMs + pointMs;
		// (45n) Our queue idle between the builds / skinning and the trace (waiting for the game's depth copy).
		stats_.lastQueueGapMs = begin >= prepEnd ? static_cast<float>(static_cast<double>(begin - prepEnd) * toMs) : 0.0f;
		stats_.smoothedGpuMs = stats_.smoothedGpuMs > 0.0f ? stats_.smoothedGpuMs * 0.95f + stats_.lastGpuMs * 0.05f : stats_.lastGpuMs;
		++stats_.gpuTimesRead;  // (54f) the flight recorder's "a new measurement arrived"
	}

	BlasHandle Backend::AllocateHandle()
	{
		if (!freeHandles_.empty()) {
			const BlasHandle handle = freeHandles_.back();
			freeHandles_.pop_back();
			return handle;
		}
		blas_.emplace_back();
		return static_cast<BlasHandle>(blas_.size() - 1);
	}

	BlasHandle Backend::CreateBlasBody(std::unique_ptr<ChunkGeometry> a_geometry)
	{
		if (!ready_ || !a_geometry || a_geometry->Triangles() == 0)
			return kInvalidBlas;
		// (45h) An alpha BLAS keeps its texcoords in the shared buffer ((47q) packed: 2 entries of 8 bytes per triangle).
		std::uint32_t uvOffset = UINT32_MAX, uvCount = 0;
		float uvPerUnit = 0.0f;
		std::uint32_t sheetByte = 0u;  // (fix54m F2)
		if (!a_geometry->Opaque()) {
			uvPerUnit = MedianTexelDensity(*a_geometry);  // (R7) before the corners are packed
			uvCount = a_geometry->Triangles() * 2;
			if (!PackAlphaCorners(a_geometry->alphaUV, a_geometry->Triangles()) || !AlphaAvailable() || !AllocateAlphaUv(uvCount, uvOffset))
				return kInvalidBlas;
			// (fix54m F2) A two-sheet cloth (a duplicated, flipped sheet): its measured gap in each triangle's top byte (RayOrigin.hlsli RO_SHEET_SKIP).
			// Read only by the new rules' restarted rays under "New Rules: Ray Start: Own Reversed Sheet"; no other reader of world records uses the byte.
			const auto sheets = RayTracingSheets::PairWorldSheets(a_geometry->positions, a_geometry->indices, a_geometry->alphaUV);
			sheetByte = RayTracingSheets::WorldSheetByte(sheets);
			if (sheetByte != 0u)
				RayTracingSheets::WriteWorldSheetByte(a_geometry->alphaUV, sheetByte);
			worldSheetChecked_.fetch_add(1, std::memory_order_relaxed);
			if (sheetByte != 0u) {
				worldSheetShapes_.fetch_add(1, std::memory_order_relaxed);
				std::uint32_t prev = worldSheetMaxByte_.load(std::memory_order_relaxed);
				while (prev < sheetByte && !worldSheetMaxByte_.compare_exchange_weak(prev, sheetByte, std::memory_order_relaxed)) {
				}
			}
		}
		// (48f) Capture Materials: its attributes get their own range for the BLAS's life (none when not enabled, the size is wrong or the
		// buffer is full: the BLAS is made all the same, its hits then carry no material).
		std::uint32_t attrOffset = UINT32_MAX, attrCount = 0;
		if (!a_geometry->attributes.empty()) {
			const std::uint32_t triangles = a_geometry->Triangles();
			if (materialsEnabled_ && a_geometry->attributes.size() == static_cast<std::size_t>(triangles) * kAttributeWords && AllocateAttributes(triangles, attrOffset))
				attrCount = triangles;
			else {
				attrOffset = UINT32_MAX;
				a_geometry->attributes = {};
			}
		}
		// (fix54m F4) An opaque BLAS with captured vertex normals: its world surface block (WorldSurfaceLayout.h; curved triangles only), a range of
		// worldSurf_ for its life (none: flat everywhere, no normals, or the buffer is full: its triangles then start flat). The normals are not kept.
		std::vector<std::uint32_t> surfWords;
		std::uint32_t surfOffset = UINT32_MAX, surfRecords = 0;
		if (a_geometry->Opaque()) {
			if (a_geometry->normals.size() == static_cast<std::size_t>(a_geometry->Vertices())) {
				WorldSurfaceLayout::BlockStats surfStats;
				surfWords = WorldSurfaceLayout::BuildBlock(a_geometry->positions, a_geometry->indices, a_geometry->normals, &surfStats);
				if (!surfWords.empty() && AllocateWorldSurf(static_cast<std::uint32_t>(surfWords.size() / 4), surfOffset)) {
					surfRecords = surfStats.records;
					++worldSurfBlocks_;
					worldSurfRecords_ += surfStats.records;
					worldSurfTriangles_ += surfStats.triangles;
				} else {
					surfWords = {};
					surfOffset = UINT32_MAX;
				}
			} else if (!a_geometry->normals.empty()) {
				++worldSurfNoNormals_;  // normals out of step with the vertices (none captured: the switch off, nothing counted)
			}
		}
		a_geometry->normals = {};
		const BlasHandle handle = AllocateHandle();
		auto& blas = blas_[handle];
		blas = {};
		blas.state = BlasState::Queued;
		blas.triangles = a_geometry->Triangles();
		blas.surfOffset = surfOffset;
		blas.surfCount = static_cast<std::uint32_t>(surfWords.size() / 4);
		blas.surfRecords = surfRecords;
		blas.surfWords = std::move(surfWords);
		blas.uvOffset = uvOffset;
		blas.uvCount = uvCount;
		blas.attrOffset = attrOffset;
		blas.attrCount = attrCount;
		blas.vertexColor = a_geometry->AverageColor();  // (53o)
		blas.uvPerUnit = uvPerUnit;                      // (R7)
		blas.twoSheet = sheetByte != 0u;                 // (fix54m F2)
		if (!a_geometry->Opaque())
			++worldSheetLive_[blas.twoSheet ? 1 : 0];
		// (45f) Local box of the vertices the triangles use (for the TLAS self-check).
		for (int a = 0; a < 3; ++a) {
			blas.boundsMin[a] = FLT_MAX;
			blas.boundsMax[a] = -FLT_MAX;
		}
		const auto& positions = a_geometry->positions;
		for (const auto index : a_geometry->indices) {
			const std::size_t v = static_cast<std::size_t>(index) * 3;
			if (v + 2 >= positions.size())
				continue;
			for (int a = 0; a < 3; ++a) {
				blas.boundsMin[a] = std::min(blas.boundsMin[a], positions[v + a]);
				blas.boundsMax[a] = std::max(blas.boundsMax[a], positions[v + a]);
			}
		}
		blas.geometry = std::move(a_geometry);
		buildQueue_.push_back(handle);
		++stats_.blasQueued;
		return handle;
	}

	void Backend::ReleaseBlas(BlasHandle a_handle)
	{
		RecScope rec_(recorder_, RecOp::ReleaseBlas, a_handle);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (a_handle >= blas_.size() || blas_[a_handle].state == BlasState::Free)
			return;
		auto& blas = blas_[a_handle];
		if (blas.wind != UINT32_MAX) {
			// (47l) A wind BLAS: its mesh's ranges (BLAS included) go behind the fence; it was never queued nor compacted.
			ReleaseWindMesh(blas.wind);
			blas = {};
			freeHandles_.push_back(a_handle);
			return;
		}
		if (blas.state == BlasState::Queued) {
			std::erase(buildQueue_, a_handle);
			stats_.blasQueued -= std::min<std::uint32_t>(stats_.blasQueued, 1);
		} else {
			stats_.blasTriangles -= std::min<std::uint64_t>(stats_.blasTriangles, blas.triangles);
			stats_.blasCount -= std::min<std::uint32_t>(stats_.blasCount, 1);
		}
		if (blas.alloc.Valid())
			asPool_.Free(blas.alloc, RetireValue(), &stats_.blasBytes, blas.bytes);
		if (blas.postbuildSlot < kPostbuildSlots && blas.postbuildSlot < postbuildOwner_.size())
			postbuildOwner_[blas.postbuildSlot] = 0;
		if (blas.uvOffset != UINT32_MAX) {
			FreeAlphaUv(blas.uvOffset, blas.uvCount);
			auto& live = worldSheetLive_[blas.twoSheet ? 1 : 0];
			live -= std::min<std::uint32_t>(live, 1);  // (fix54m F2)
		}
		if (blas.attrOffset != UINT32_MAX)
			FreeAttributes(blas.attrOffset, blas.attrCount);  // (48f)
		if (blas.surfOffset != UINT32_MAX) {  // (fix54m F4)
			FreeWorldSurf(blas.surfOffset, blas.surfCount);
			worldSurfBlocks_ -= std::min<std::uint64_t>(worldSurfBlocks_, 1);
			worldSurfRecords_ -= std::min<std::uint64_t>(worldSurfRecords_, blas.surfRecords);
			worldSurfTriangles_ -= std::min<std::uint64_t>(worldSurfTriangles_, blas.triangles);
		}
		blas = {};
		freeHandles_.push_back(a_handle);
	}

	void Backend::ReleaseAllBlas()
	{
		RecScope rec_(recorder_, RecOp::ReleaseAllBlas);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		for (BlasHandle handle = 0; handle < blas_.size(); ++handle)
			ReleaseBlas(handle);
	}

	bool Backend::IsBlasBuilt(BlasHandle a_handle) const
	{
		return a_handle < blas_.size() && (blas_[a_handle].state == BlasState::Built || blas_[a_handle].state == BlasState::Ready);
	}

	bool Backend::WaitSubmitted(std::uint32_t a_ms)
	{
		RecScope rec_(recorder_, RecOp::WaitSubmitted, a_ms);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (49c) "Prepare When Arriving": the main thread waits for its own build submissions only (never for D3D11 or the game).
		if (!fence_ || lastSubmitted_ == 0)
			return false;
		KickSubmits();
		if (fence_->GetCompletedValue() >= lastSubmitted_)
			return true;
		HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!event)
			return false;
		bool done = false;
		if (SUCCEEDED(fence_->SetEventOnCompletion(lastSubmitted_, event)))
			done = WaitForSingleObject(event, a_ms) == WAIT_OBJECT_0;
		CloseHandle(event);
		return done;
	}

	std::uint32_t Backend::CompactionsDue() const
	{
		std::uint32_t due = 0;
		for (const auto& blas : blas_)
			if (blas.state == BlasState::Built && blas.postbuildSlot != UINT32_MAX)
				++due;
		return due;
	}

	void Backend::LogMultithreadProtection()
	{
		// (49c) Documentation of the loading-screen thread's D3D11 work: Community Shaders never changes this; the loading-screen thread's
		// copies are serialised by our own gate (RayTracing::loadThreadMutex), not by the runtime.
		static bool logged = false;
		if (logged || !context11_)
			return;
		logged = true;
		ComPtr<ID3D11Multithread> multithread;
		if (SUCCEEDED(context11_.As(&multithread)) && multithread)
			logger::info("[RayTracing] D3D11 multithread protection: {} (not changed by Community Shaders)", multithread->GetMultithreadProtected() ? "on" : "off");
		else
			logger::info("[RayTracing] D3D11 multithread protection: interface not available");
	}

	bool Backend::EnsureScratch(std::uint64_t a_bytes)
	{
		if (scratch_ && scratchBytes_ >= a_bytes)
			return true;
		if (scratch_)
			Retire(scratch_, scratchBytes_, &stats_.scratchBytes);
		const std::uint64_t bytes = Align(std::max<std::uint64_t>(a_bytes, 8ull << 20), 64 * 1024);
		scratch_ = CreateBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true, Util::FrameTrace::VramOwner::RtScratch);
		if (!scratch_) {
			scratchBytes_ = 0;
			return Fail("scratch buffer", E_OUTOFMEMORY);
		}
		scratch_->SetName(L"CS RayTracing Scratch");
		scratchBytes_ = bytes;
		stats_.scratchBytes += bytes;
		return true;
	}

	bool Backend::TryGrowScratch(std::uint64_t a_bytes)
	{
		// (46p) Parallel BLAS Builds: the new scratch first; the old one is retired only once it exists. No Fail() on refusal.
		if (scratch_ && scratchBytes_ >= a_bytes)
			return true;
		const std::uint64_t bytes = Align(std::max<std::uint64_t>(a_bytes, 8ull << 20), 64 * 1024);
		auto fresh = CreateBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true, Util::FrameTrace::VramOwner::RtScratch);
		if (!fresh)
			return false;
		if (scratch_)
			Retire(scratch_, scratchBytes_, &stats_.scratchBytes);
		scratch_ = std::move(fresh);
		scratch_->SetName(L"CS RayTracing Scratch");
		scratchBytes_ = bytes;
		stats_.scratchBytes += bytes;
		return true;
	}

	bool Backend::EnsureTlas(std::uint32_t a_instances)
	{
		if (tlas_ && tlasCapacity_ >= a_instances)
			return true;
		const std::uint32_t capacity = std::max<std::uint32_t>(256, std::bit_ceil(a_instances));
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
		inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
		inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
		inputs.NumDescs = capacity;
		inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
		device_->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
		if (tlas_)
			Retire(tlas_, tlasBytes_, &stats_.tlasBytes);
		const std::uint64_t bytes = Align(info.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
		tlas_ = CreateBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true, Util::FrameTrace::VramOwner::RtTlas);
		if (!tlas_ || !EnsureScratch(info.ScratchDataSizeInBytes)) {
			tlasBytes_ = 0;
			tlasCapacity_ = 0;
			return Fail("TLAS buffer", E_OUTOFMEMORY);
		}
		tlas_->SetName(L"CS RayTracing TLAS");
		tlasBytes_ = bytes;
		stats_.tlasBytes += bytes;
		tlasCapacity_ = capacity;
		return true;
	}

	bool Backend::EnsureInstanceBuffer(CommandContext& a_context, std::uint32_t a_instances)
	{
		if (a_context.instanceBuffer && a_context.instanceCapacity >= a_instances)
			return true;
		const std::uint32_t capacity = std::max<std::uint32_t>(256, std::bit_ceil(a_instances));
		const std::uint64_t bytes = static_cast<std::uint64_t>(capacity) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC);
		if (a_context.instanceBuffer) {
			a_context.instanceBuffer->Unmap(0, nullptr);
			// This context's previous submission has completed (the context is free), so it can go now.
			stats_.uploadBytes -= std::min<std::uint64_t>(stats_.uploadBytes, static_cast<std::uint64_t>(a_context.instanceCapacity) * sizeof(D3D12_RAYTRACING_INSTANCE_DESC));
			a_context.instanceBuffer.Reset();
			a_context.instanceMapped = nullptr;
			a_context.instanceCapacity = 0;
		}
		a_context.instanceBuffer = CreateBuffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
		if (!a_context.instanceBuffer || FAILED(a_context.instanceBuffer->Map(0, nullptr, &a_context.instanceMapped)))
			return Fail("instance buffer", E_OUTOFMEMORY);
		a_context.instanceCapacity = capacity;
		stats_.uploadBytes += bytes;
		return true;
	}

	void Backend::ProcessCompaction(ID3D12GraphicsCommandList4* a_list, std::uint64_t a_completed, std::uint32_t a_max, std::int64_t a_deadline)
	{
		stats_.compactionsLastFrame = 0;
		std::uint32_t created = 0;
		for (std::size_t h = 0; h < blas_.size(); ++h) {
			auto& blas = blas_[h];
			if (blas.state != BlasState::Built || blas.buildFence == 0 || blas.buildFence > a_completed)
				continue;
			// (45j) A bounded number per frame; the rest stay usable (Built) until a later frame. (46g) And a CPU budget.
			if (created >= a_max || (created > 0 && QpcNow() >= a_deadline))
				break;
			// (46g) The slot may have been taken by a newer build since (owner check): no compaction then.
			const bool slotOwned = blas.postbuildSlot < kPostbuildSlots && blas.postbuildSlot < postbuildOwner_.size() &&
			                       postbuildOwner_[blas.postbuildSlot] == static_cast<std::uint64_t>(h) + 1;
			const std::uint64_t compactedSize = slotOwned ? postbuildMapped_[blas.postbuildSlot] : 0;
			if (slotOwned)
				postbuildOwner_[blas.postbuildSlot] = 0;
			blas.postbuildSlot = UINT32_MAX;
			const std::uint64_t bytes = Align(compactedSize, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
			// Not worth a second range when it saves under 10 %.
			if (compactedSize == 0 || bytes * 10 >= blas.bytes * 9) {
				blas.state = BlasState::Ready;
				continue;
			}
			ArenaAlloc compacted;
			if (!asPool_.Allocate(bytes, compacted)) {
				// (46g) The pool grows (next frames); this BLAS stays usable uncompacted.
				++stats_.pools.allocFailsLastFrame;
				blas.state = BlasState::Ready;
				continue;
			}
			++created;
			a_list->CopyRaytracingAccelerationStructure(asPool_.Address(compacted), asPool_.Address(blas.alloc),
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_COPY_MODE_COMPACT);
			stats_.compactedSavedBytes += blas.bytes - bytes;
			asPool_.Free(blas.alloc, RetireValue(), &stats_.blasBytes, blas.bytes);
			blas.alloc = compacted;
			blas.bytes = bytes;
			stats_.blasBytes += bytes;
			blas.state = BlasState::Ready;
			++stats_.compactionsLastFrame;
			++recWork_.compactions;  // (46p)
			recWork_.compactBytes += bytes;
		}
	}

	void Backend::RecordAttributeGrowth(ID3D12GraphicsCommandList4* a_list)
	{
		// (48g) The pending bigger buffer takes over: copy the old content (every range keeps its offset), retire the old buffer.
		if (!attrNext_ || !attr_ || !a_list)
			return;
		D3D12_RESOURCE_BARRIER before[2] = { Transition(attr_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
			Transition(attrNext_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST) };
		a_list->ResourceBarrier(2, before);
		a_list->CopyBufferRegion(attrNext_.Get(), 0, attr_.Get(), 0, attrCopyBytes_);
		D3D12_RESOURCE_BARRIER after[2] = { Transition(attr_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(attrNext_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) };
		a_list->ResourceBarrier(2, after);
		Retire(attr_, 0, nullptr);
		attr_ = std::move(attrNext_);
		attrNext_.Reset();
		attrCopyBytes_ = 0;
	}

	void Backend::RecordWorldSurfGrowth(ID3D12GraphicsCommandList4* a_list)
	{
		// The pending bigger buffer takes over: copy the old content (every range keeps its offset), retire the old buffer (as RecordAttributeGrowth).
		if (!worldSurfNext_ || !worldSurf_ || !a_list)
			return;
		D3D12_RESOURCE_BARRIER before[2] = { Transition(worldSurf_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE),
			Transition(worldSurfNext_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST) };
		a_list->ResourceBarrier(2, before);
		a_list->CopyBufferRegion(worldSurfNext_.Get(), 0, worldSurf_.Get(), 0, worldSurfLiveBytes_);
		D3D12_RESOURCE_BARRIER after[2] = { Transition(worldSurf_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(worldSurfNext_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE) };
		a_list->ResourceBarrier(2, after);
		Retire(worldSurf_, 0, nullptr);
		worldSurf_ = std::move(worldSurfNext_);
		worldSurfNext_.Reset();
		worldSurfLiveBytes_ = worldSurfBytes_;
	}

	std::uint32_t Backend::BuildQueued(ID3D12GraphicsCommandList4* a_list, std::uint32_t a_budget, std::size_t a_maxBuilds, std::int64_t a_deadline)
	{
		std::uint32_t built = 0;
		std::vector<std::uint32_t> slots;
		RecordAttributeGrowth(a_list);  // (48g) before any attribute upload of this batch (they may use the grown range)
		RecordWorldSurfGrowth(a_list);  // (fix54m F4) likewise for the world surface records
		if (!buildQueue_.empty() && (asPool_.failed || uploadPool_.failed)) {
			// Out of video memory for a new block: as when a BLAS buffer could not be created before 46g.
			Fail(asPool_.failed ? "BLAS pool block" : "upload pool block", E_OUTOFMEMORY);
			return 0;
		}

		// (45e) This frame's batch: up to the triangle budget (one submission stays TDR-safe) and a_maxBuilds builds.
		// (46g) Each BLAS is a range of asPool_ and its geometry a range of uploadPool_ (no resource creation): the
		// render-thread cost is the size query and the copy, bounded by a_deadline. A BLAS whose range does not fit
		// waits in the queue for the pool's next block.
		struct Pending
		{
			BlasHandle handle;
			ArenaAlloc result;
			ArenaAlloc upload;
			std::uint64_t vertexOffset;  // inside the upload range
			std::uint64_t indexOffset;
			std::uint64_t uvOffset;  // (45h) alpha texcoords (alpha BLASes only)
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info;
			std::uint64_t attrOffset = 0;  // (48f) attributes (BLASes with an attribute range only)
			std::uint64_t surfOffset = 0;  // (fix54m F4) the world surface block (BLASes with a block only)
		};
		std::vector<Pending> batch;
		std::uint32_t batchTriangles = 0;
		std::uint64_t scratchNeed = 0;
		std::uint64_t scratchSum = 0;  // (46p) every build its own slice
		while (!buildQueue_.empty() && batch.size() < a_maxBuilds && (batch.empty() || (batchTriangles < a_budget && QpcNow() < a_deadline))) {
			const BlasHandle handle = buildQueue_.front();
			auto& blas = blas_[handle];
			if (blas.state != BlasState::Queued || !blas.geometry) {
				buildQueue_.pop_front();
				continue;
			}
			const ChunkGeometry& geometry = *blas.geometry;
			D3D12_RAYTRACING_GEOMETRY_DESC geometryDesc{};
			geometryDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			geometryDesc.Flags = geometry.Opaque() ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE : D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
			geometryDesc.Triangles.VertexBuffer.StrideInBytes = sizeof(float) * 3;
			geometryDesc.Triangles.VertexCount = geometry.Vertices();
			geometryDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geometryDesc.Triangles.IndexCount = static_cast<UINT>(geometry.indices.size());
			geometryDesc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
			inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
			inputs.NumDescs = 1;
			inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			inputs.pGeometryDescs = &geometryDesc;
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
			device_->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
			if (info.ResultDataMaxSizeInBytes == 0) {
				// Degenerate input: drop it rather than retry forever.
				buildQueue_.pop_front();
				blas.geometry.reset();
				blas.state = BlasState::Ready;
				stats_.blasQueued -= std::min<std::uint32_t>(stats_.blasQueued, 1);
				++stats_.blasCount;
				continue;
			}
			Pending entry{ handle, {}, {}, 0, 0, 0, info };
			if (!asPool_.Allocate(info.ResultDataMaxSizeInBytes, entry.result)) {
				++stats_.pools.allocFailsLastFrame;
				break;
			}
			entry.indexOffset = Align(geometry.positions.size() * sizeof(float), 256);
			std::uint64_t uploadBytes = entry.indexOffset + geometry.indices.size() * sizeof(std::uint32_t);
			if (!geometry.Opaque()) {
				entry.uvOffset = Align(uploadBytes, 256);
				uploadBytes = entry.uvOffset + geometry.alphaUV.size() * sizeof(std::uint32_t);
			}
			const bool withAttributes = blas.attrOffset != UINT32_MAX && !geometry.attributes.empty();  // (48f)
			if (withAttributes) {
				entry.attrOffset = Align(uploadBytes, 256);
				uploadBytes = entry.attrOffset + geometry.attributes.size() * sizeof(std::uint32_t);
			}
			const bool withSurface = blas.surfOffset != UINT32_MAX && !blas.surfWords.empty();  // (fix54m F4)
			if (withSurface) {
				entry.surfOffset = Align(uploadBytes, 256);
				uploadBytes = entry.surfOffset + blas.surfWords.size() * sizeof(std::uint32_t);
			}
			if (!uploadPool_.Allocate(uploadBytes, entry.upload)) {
				asPool_.Free(entry.result, 0);  // never used
				++stats_.pools.allocFailsLastFrame;
				break;
			}
			std::byte* mapped = uploadPool_.Mapped(entry.upload);
			std::memcpy(mapped, geometry.positions.data(), geometry.positions.size() * sizeof(float));
			std::memcpy(mapped + entry.indexOffset, geometry.indices.data(), geometry.indices.size() * sizeof(std::uint32_t));
			if (!geometry.Opaque())
				std::memcpy(mapped + entry.uvOffset, geometry.alphaUV.data(), geometry.alphaUV.size() * sizeof(std::uint32_t));
			if (withAttributes)
				std::memcpy(mapped + entry.attrOffset, geometry.attributes.data(), geometry.attributes.size() * sizeof(std::uint32_t));
			if (withSurface)
				std::memcpy(mapped + entry.surfOffset, blas.surfWords.data(), blas.surfWords.size() * sizeof(std::uint32_t));
			scratchNeed = std::max(scratchNeed, info.ScratchDataSizeInBytes);
			scratchSum += Align(info.ScratchDataSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);  // (46p)
			batchTriangles += geometry.Triangles();
			buildQueue_.pop_front();
			batch.push_back(entry);
		}
		if (batch.empty())
			return 0;
		// Freed once this submission completes.
		for (const auto& entry : batch)
			uploadPool_.Free(entry.upload, RetireValue());
		// (46p) Parallel BLAS Builds: each build its own scratch slice, no barrier between them (one at the batch end, below),
		// while the slices fit kParallelScratchBytes; else one shared scratch and a barrier before each build (46o).
		bool parallel = batch.size() > 1 && scratchSum <= kParallelScratchBytes;  // (47m) always on
		// The larger scratch is made before the old one goes; if it cannot be made (video memory full) this batch is built one by
		// one in the scratch there is, as before -- never a reason to switch ray tracing off.
		if (parallel && !TryGrowScratch(scratchSum))
			parallel = false;
		stats_.parallelBuildsLastFrame = parallel;
		if (!EnsureScratch(parallel ? scratchSum : scratchNeed)) {
			for (auto it = batch.rbegin(); it != batch.rend(); ++it) {
				asPool_.Free(it->result, 0);
				buildQueue_.push_front(it->handle);
			}
			return 0;
		}

		// (45h) Texcoords of alpha BLASes into the shared buffer (a range per BLAS, fixed for its life).
		{
			bool any = false;
			for (const auto& entry : batch)
				any = any || (!blas_[entry.handle].geometry->Opaque() && blas_[entry.handle].uvOffset != UINT32_MAX);
			if (any && alphaUv_) {
				auto toCopy = Transition(alphaUv_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
				a_list->ResourceBarrier(1, &toCopy);
				for (const auto& entry : batch) {
					const auto& blas = blas_[entry.handle];
					if (blas.geometry->Opaque() || blas.uvOffset == UINT32_MAX)
						continue;
					a_list->CopyBufferRegion(alphaUv_.Get(), static_cast<std::uint64_t>(blas.uvOffset) * 8, uploadPool_.Resource(entry.upload),
						entry.upload.offset + entry.uvOffset, static_cast<std::uint64_t>(blas.uvCount) * 8);
				}
				auto back = Transition(alphaUv_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				a_list->ResourceBarrier(1, &back);
			}
		}
		// (48f) Attributes into their buffer likewise (a range per BLAS, fixed for its life; uploaded with the build, inside its budget).
		{
			bool any = false;
			for (const auto& entry : batch)
				any = any || (blas_[entry.handle].attrOffset != UINT32_MAX && !blas_[entry.handle].geometry->attributes.empty());
			if (any && attr_) {
				auto toCopy = Transition(attr_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
				a_list->ResourceBarrier(1, &toCopy);
				for (const auto& entry : batch) {
					const auto& blas = blas_[entry.handle];
					if (blas.attrOffset == UINT32_MAX || blas.geometry->attributes.empty())
						continue;
					a_list->CopyBufferRegion(attr_.Get(), static_cast<std::uint64_t>(blas.attrOffset) * 16, uploadPool_.Resource(entry.upload),
						entry.upload.offset + entry.attrOffset, static_cast<std::uint64_t>(blas.attrCount) * 16);
				}
				auto back = Transition(attr_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				a_list->ResourceBarrier(1, &back);
			}
		}

		// (fix54m F4) World surface blocks into their buffer likewise (a range per BLAS, fixed for its life).
		{
			bool any = false;
			for (const auto& entry : batch)
				any = any || (blas_[entry.handle].surfOffset != UINT32_MAX && !blas_[entry.handle].surfWords.empty());
			if (any && worldSurf_) {
				auto toCopy = Transition(worldSurf_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
				a_list->ResourceBarrier(1, &toCopy);
				for (const auto& entry : batch) {
					auto& blas = blas_[entry.handle];
					if (blas.surfOffset == UINT32_MAX || blas.surfWords.empty())
						continue;
					a_list->CopyBufferRegion(worldSurf_.Get(), static_cast<std::uint64_t>(blas.surfOffset) * 16, uploadPool_.Resource(entry.upload),
						entry.upload.offset + entry.surfOffset, blas.surfWords.size() * sizeof(std::uint32_t));
					blas.surfWords = {};
				}
				auto back = Transition(worldSurf_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				a_list->ResourceBarrier(1, &back);
			}
		}
		std::uint64_t scratchOffset = 0;  // (46p) Parallel BLAS Builds: this build's slice
		for (const auto& entry : batch) {
			auto& blas = blas_[entry.handle];
			const ChunkGeometry& geometry = *blas.geometry;
			const D3D12_GPU_VIRTUAL_ADDRESS upload = uploadPool_.Address(entry.upload);

			D3D12_RAYTRACING_GEOMETRY_DESC geometryDesc{};
			geometryDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			// (45h) Alpha-tested meshes are non-opaque: the trace tests each candidate against its cut-out.
			geometryDesc.Flags = geometry.Opaque() ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE : D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
			geometryDesc.Triangles.VertexBuffer.StartAddress = upload;
			geometryDesc.Triangles.VertexBuffer.StrideInBytes = sizeof(float) * 3;
			geometryDesc.Triangles.VertexCount = geometry.Vertices();
			geometryDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geometryDesc.Triangles.IndexBuffer = upload + entry.indexOffset;
			geometryDesc.Triangles.IndexCount = static_cast<UINT>(geometry.indices.size());
			geometryDesc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
			inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
			inputs.NumDescs = 1;
			inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			inputs.pGeometryDescs = &geometryDesc;

			if (built > 0 && !parallel) {
				// The builds share one scratch buffer.
				auto barrier = UavBarrier(scratch_.Get());
				a_list->ResourceBarrier(1, &barrier);
			}

			const std::uint32_t slot = postbuildCursor_;
			postbuildCursor_ = (postbuildCursor_ + 1) % kPostbuildSlots;
			// (46g) A BLAS still waiting for its compaction size in this slot loses its compaction (never reads another's).
			if (slot < postbuildOwner_.size()) {
				if (const std::uint64_t owner = postbuildOwner_[slot]; owner != 0 && owner - 1 < blas_.size() && blas_[owner - 1].postbuildSlot == slot)
					blas_[owner - 1].postbuildSlot = UINT32_MAX;
				postbuildOwner_[slot] = static_cast<std::uint64_t>(entry.handle) + 1;
			}
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_DESC postbuild{};
			postbuild.InfoType = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_POSTBUILD_INFO_COMPACTED_SIZE;
			postbuild.DestBuffer = postbuild_->GetGPUVirtualAddress() + sizeof(std::uint64_t) * slot;

			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
			buildDesc.Inputs = inputs;
			buildDesc.DestAccelerationStructureData = asPool_.Address(entry.result);
			buildDesc.ScratchAccelerationStructureData = scratch_->GetGPUVirtualAddress() + (parallel ? scratchOffset : 0);
			scratchOffset += Align(entry.info.ScratchDataSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
			a_list->BuildRaytracingAccelerationStructure(&buildDesc, 1, &postbuild);

			const std::uint64_t bytes = entry.result.size;
			// (46p) This submission's prep work.
			++recWork_.builds;
			recWork_.buildsAlpha += geometry.Opaque() ? 0u : 1u;
			recWork_.buildTriangles += blas.triangles;
			recWork_.buildBytes += bytes;
			blas.geometry.reset();
			blas.alloc = entry.result;
			blas.bytes = bytes;
			blas.state = BlasState::Built;
			blas.postbuildSlot = slot;
			blas.buildFence = 0;  // set at submit
			slots.push_back(slot);
			stats_.blasBytes += bytes;
			stats_.blasTriangles += blas.triangles;
			stats_.blasQueued -= std::min<std::uint32_t>(stats_.blasQueued, 1);
			++stats_.blasCount;
			++stats_.buildsTotal;
			++built;
		}

		if (!slots.empty()) {
			D3D12_RESOURCE_BARRIER barriers[2] = { UavBarrier(), Transition(postbuild_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE) };
			a_list->ResourceBarrier(2, barriers);
			for (const std::uint32_t slot : slots)
				a_list->CopyBufferRegion(postbuildReadback_.Get(), sizeof(std::uint64_t) * slot, postbuild_.Get(), sizeof(std::uint64_t) * slot, sizeof(std::uint64_t));
			auto back = Transition(postbuild_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			a_list->ResourceBarrier(1, &back);
		}
		return built;
	}

	void Backend::CheckInstance(const D3D12_RAYTRACING_INSTANCE_DESC& a_desc, const Instance& a_instance, const Blas& a_blas, const FrameInput& a_input)
	{
		// (45f) The instance exactly as the GPU will see it (camera-relative transform as written,
		// local box of the BLAS vertices), back in world units, against the box of the engine's
		// own live bound spheres of the shapes it was made from. Every vertex lies inside its
		// shape's bound sphere, so a correct instance can never stick out of that box.
		++check_.checked;
		const double camera[3] = { a_input.cameraX, a_input.cameraY, a_input.cameraZ };
		double worldMin[3] = { DBL_MAX, DBL_MAX, DBL_MAX }, worldMax[3] = { -DBL_MAX, -DBL_MAX, -DBL_MAX };
		const bool empty = a_blas.boundsMin[0] > a_blas.boundsMax[0];
		if (!empty) {
			for (int corner = 0; corner < 8; ++corner) {
				const float local[3] = { (corner & 1) ? a_blas.boundsMax[0] : a_blas.boundsMin[0], (corner & 2) ? a_blas.boundsMax[1] : a_blas.boundsMin[1],
					(corner & 4) ? a_blas.boundsMax[2] : a_blas.boundsMin[2] };
				for (int r = 0; r < 3; ++r) {
					const double p = static_cast<double>(a_desc.Transform[r][0]) * local[0] + static_cast<double>(a_desc.Transform[r][1]) * local[1] +
					                 static_cast<double>(a_desc.Transform[r][2]) * local[2] + static_cast<double>(a_desc.Transform[r][3]) + camera[r];
					worldMin[r] = std::min(worldMin[r], p);
					worldMax[r] = std::max(worldMax[r], p);
				}
			}
		}
		double worst = 0.0;
		for (int a = 0; a < 3; ++a) {
			if (empty)
				break;
			worst = std::max(worst, a_instance.expectMin[a] - worldMin[a]);
			worst = std::max(worst, worldMax[a] - a_instance.expectMax[a]);
		}
		const double extent = std::max({ a_instance.expectMax[0] - a_instance.expectMin[0], a_instance.expectMax[1] - a_instance.expectMin[1],
			a_instance.expectMax[2] - a_instance.expectMin[2] });
		double margin = 64.0 + extent * 0.05;
		// (47q) A wind BLAS's box is its rest box grown by its sway's reach (1.1 x |amplitude|): the game's leaves sway that far out of the
		// engine's rest bounds too.
		if (a_blas.wind != UINT32_MAX && a_blas.wind < winds_.size() && winds_[a_blas.wind].live)
			margin += 1.1 * std::abs(static_cast<double>(winds_[a_blas.wind].meanAmplitude));
		if (!empty && worst <= margin)
			return;
		// (47q) The world box of a rotated local box is larger than the shape: a rotated tree (trunk or leaves, frozen or swaying) stuck
		// out of the engine's box by up to ~40 % of its size (47p log: 150-435 units, every one far beyond the sway radius). Checked again
		// in the BLAS's own space: the engine's box taken there (its 8 corners through the inverse transform) must hold the BLAS box. A
		// misplaced instance fails both.
		if (!empty) {
			const double m[3][3] = { { a_desc.Transform[0][0], a_desc.Transform[0][1], a_desc.Transform[0][2] },
				{ a_desc.Transform[1][0], a_desc.Transform[1][1], a_desc.Transform[1][2] }, { a_desc.Transform[2][0], a_desc.Transform[2][1], a_desc.Transform[2][2] } };
			const double det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
			                   m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
			if (std::abs(det) > 1e-12 && std::isfinite(det)) {
				const double inv[3][3] = {
					{ (m[1][1] * m[2][2] - m[1][2] * m[2][1]) / det, (m[0][2] * m[2][1] - m[0][1] * m[2][2]) / det, (m[0][1] * m[1][2] - m[0][2] * m[1][1]) / det },
					{ (m[1][2] * m[2][0] - m[1][0] * m[2][2]) / det, (m[0][0] * m[2][2] - m[0][2] * m[2][0]) / det, (m[0][2] * m[1][0] - m[0][0] * m[1][2]) / det },
					{ (m[1][0] * m[2][1] - m[1][1] * m[2][0]) / det, (m[0][1] * m[2][0] - m[0][0] * m[2][1]) / det, (m[0][0] * m[1][1] - m[0][1] * m[1][0]) / det },
				};
				double localMin[3] = { DBL_MAX, DBL_MAX, DBL_MAX }, localMax[3] = { -DBL_MAX, -DBL_MAX, -DBL_MAX };
				for (int corner = 0; corner < 8; ++corner) {
					const double w[3] = { (corner & 1) ? a_instance.expectMax[0] : a_instance.expectMin[0], (corner & 2) ? a_instance.expectMax[1] : a_instance.expectMin[1],
						(corner & 4) ? a_instance.expectMax[2] : a_instance.expectMin[2] };
					const double d[3] = { w[0] - camera[0] - a_desc.Transform[0][3], w[1] - camera[1] - a_desc.Transform[1][3], w[2] - camera[2] - a_desc.Transform[2][3] };
					for (int r = 0; r < 3; ++r) {
						const double l = inv[r][0] * d[0] + inv[r][1] * d[1] + inv[r][2] * d[2];
						localMin[r] = std::min(localMin[r], l);
						localMax[r] = std::max(localMax[r], l);
					}
				}
				const double scale = std::cbrt(std::abs(det));
				const double localMargin = margin / std::max(scale, 1e-6);
				double localWorst = 0.0;
				for (int a = 0; a < 3; ++a) {
					localWorst = std::max(localWorst, localMin[a] - static_cast<double>(a_blas.boundsMin[a]));
					localWorst = std::max(localWorst, static_cast<double>(a_blas.boundsMax[a]) - localMax[a]);
				}
				if (localWorst <= localMargin)
					return;
			}
		}
		const auto category = std::min<std::uint32_t>(a_instance.category, kInstanceCategories - 1);
		++check_.mismatched[category];
		++check_.mismatchedTotal;
		// (45g) Logged again every 30 s per reference + BLAS (an animated or camera-dependent
		// transform then shows as a drifting box), 200 lines in total.
		if (check_.logged >= 200)
			return;
		{
			LARGE_INTEGER now, frequency;
			QueryPerformanceCounter(&now);
			QueryPerformanceFrequency(&frequency);
			const std::uint64_t key = (static_cast<std::uint64_t>(a_instance.refID) << 32) ^ a_instance.blas;
			const auto it = check_.lastLogged.find(key);
			if (it != check_.lastLogged.end() && now.QuadPart - it->second < frequency.QuadPart * 30)
				return;
			check_.lastLogged[key] = now.QuadPart;
		}
		++check_.logged;
		if (empty) {
			logger::warn("[RayTracing] TLAS self-check: {} instance (BLAS {}, {} triangles) has no vertices in use", kInstanceCategoryNames[category],
				a_instance.blas, a_blas.triangles);
			return;
		}
		logger::warn("[RayTracing] TLAS self-check: {} instance (BLAS {}, {} triangles{}) spans ({:.0f}, {:.0f}, {:.0f}) .. ({:.0f}, {:.0f}, {:.0f}) "
					 "in the world (size {:.0f} x {:.0f} x {:.0f}, origin ({:.1f}, {:.1f}, {:.1f})), the engine's bounds of its shapes span ({:.0f}, {:.0f}, {:.0f}) .. "
					 "({:.0f}, {:.0f}, {:.0f}): sticks out by {:.0f} units (camera ({:.0f}, {:.0f}, {:.0f}), mask 0x{:02X}, flags 0x{:X})",
			kInstanceCategoryNames[category], a_instance.blas, a_blas.triangles,
			a_instance.refID ? std::format(", reference {:08X} shape '{}'", a_instance.refID, a_instance.label ? a_instance.label : "") : std::string(),
			worldMin[0], worldMin[1], worldMin[2], worldMax[0], worldMax[1], worldMax[2], worldMax[0] - worldMin[0], worldMax[1] - worldMin[1],
			worldMax[2] - worldMin[2], a_instance.x, a_instance.y, a_instance.z, a_instance.expectMin[0], a_instance.expectMin[1], a_instance.expectMin[2],
			a_instance.expectMax[0], a_instance.expectMax[1], a_instance.expectMax[2], worst, camera[0], camera[1], camera[2],
			static_cast<std::uint32_t>(a_desc.InstanceMask), static_cast<std::uint32_t>(a_desc.Flags));
	}

	bool Backend::ExecuteFrameImpl(const FrameInput& a_input)
	{
		if (!ready_ || failed_)
			return false;
		stats_.fogTracedLastFrame = false;  // (49b) set again only when this call submits the fog list
		const HRESULT removed = device_->GetDeviceRemovedReason();
		if (FAILED(removed))
			return Fail("D3D12 device", removed);
		// (46q) Submit on a Worker Thread: a call the thread made failed; the mode (not while a prepared frame is open); the
		// calls staged below go to the thread once, on every way out.
		if (CheckSubmitError())
			return false;
		ApplySubmitMode();
		struct KickOnExit
		{
			Backend* backend;
			~KickOnExit() { backend->KickSubmits(); }
		} kickOnExit{ this };

		const std::int64_t cpuStart = QpcNow();
		// (45k) Every call that can wait for the GPU is timed on its own (stats_.split, F7 trace).
		ExecuteSplit split{};
		std::int64_t mark = cpuStart;
		auto lap = [&](float& a_field) {
			const std::int64_t now = QpcNow();
			a_field += static_cast<float>(QpcToMs(now - mark));
			mark = now;
		};
		CollectRetired();
		const std::uint64_t completed = fence_->GetCompletedValue();
		const std::uint64_t aoCompleted = AOCompleted();  // (46f)
		// (45n) Early Prep: the builds and skinning of this frame are already on the GPU, recorded on the
		// context PrepareFrame kept; only the TLAS and the trace are recorded here.
		const bool early = prepared_;
		split.early = early;
		split.retire = stats_.retireLastMs;
		split.retiredCount = stats_.retiredLastCollect;
		// While this frame records (and, with Early Prep, since PrepareFrame) retired objects wait for the
		// trace's done value. Back to the ready value once the frame is submitted or dropped.
		struct AheadReset
		{
			Backend* backend;
			~AheadReset()
			{
				if (!backend->prepared_)
					backend->retireAhead_ = 1;
			}
		} aheadReset{ this };
		// (S1.4a C5, hardening) +3 = the next frame's ready value: its D3D11 signal follows GPU waits on this frame's RTAO / reflection / fog
		// fences, and any other later value is signalled on our queue after them. +2 (this frame's done value) is signalled before the RTAO /
		// reflection / fog lists; no object retired here is used by them (S1.3 fog report, lead 2), this removes the dependence on that argument.
		retireAhead_ = 3;

		// A free command context, without waiting on the CPU.
		std::size_t index = kContexts;
		if (early) {
			index = preparedContext_;
		} else {
			for (std::size_t offset = 0; offset < kContexts; ++offset) {
				const std::size_t candidate = (cursor_ + offset) % kContexts;
				if (ContextFree(contexts_[candidate], completed, aoCompleted)) {
					index = candidate;
					break;
				}
			}
		}
		lap(split.collect);
		CollectCompleted(completed, aoCompleted);  // (50f) in submission order
		lap(split.timestamps);  // (46g)
		if (index == kContexts) {
			++stats_.skippedFramesBusy;
			return false;
		}
		auto& context = contexts_[index];
		if (!early)
			cursor_ = (index + 1) % kContexts;
		lap(split.collect);

		static const std::vector<Instance> kNoInstances;
		const std::vector<Instance>& instances = a_input.instances ? *a_input.instances : kNoInstances;

		// (45l) Recording first; the D3D11 ready Signal and the D3D12 queue Wait come after it. The
		// builds, skinning and the TLAS go out at once (they read nothing D3D11 writes)
		// and only the trace list waits for D3D11's depth copy, so the D3D11 queue later waits for the
		// trace alone instead of everything (GPU-side ordering only; the CPU never waits).
		// (45n) Early Prep: the allocator holds the prep list (in flight): not reset; the list is reset
		// for the TLAS alone (a list may be reset once it was submitted).
		HRESULT hr;
		if (!early && FAILED(hr = context.allocator->Reset()))
			return Fail("command allocator Reset", hr);
		// (46q) Early Prep on the submit thread: the prep list may not have been executed yet (and has its own allocator):
		// the TLAS goes in its own list on the main allocator.
		auto* list = (early && submitOn_ && context.tlasList) ? context.tlasList.Get() : context.list.Get();
		if (FAILED(hr = list->Reset(context.allocator.Get(), nullptr)))
			return Fail("command list Reset", hr);
		lap(split.reset);
		const UINT queryBase = static_cast<UINT>(Schedule::TsLayout::Prep(index));

		// (45i) Skinned characters: uploads, skinning, BLAS builds / refits (none without draws).
		static const std::vector<SkinDraw> kNoSkinDraws;
		const std::vector<SkinDraw>& skinDraws = a_input.skinDraws && SkinAvailable() ? *a_input.skinDraws : kNoSkinDraws;
		if (early) {
			// skinReady_ is PrepareFrame's, for the same draws. (50f) Should they not pair (45n returned false here: the whole frame, sun and
			// every point light, went untraced and uncounted), this frame is traced without the characters: no skinned instance and no merged
			// one is put in the TLAS (their skinning on the prep list still runs; nothing reads it this frame). Counted.
			if (skinReady_.size() != skinDraws.size()) {
				skinReady_.assign(skinDraws.size(), 0);
				skinGroupFrame_.clear();
				++stats_.earlySkinMismatchFrames;
			}
		} else {
			if (timestampHeap_)
				list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase);
			context.tsScopes = 0;  // (S3.3 C3) this submission's finer scopes (Early Prep: PrepareFrame cleared them)
			context.tsEnded = 0;
			TsBegin(list, index, Schedule::TsLayout::Pair::kBlas);

			const std::int64_t buildStart = QpcNow();
			const std::uint32_t maxBuilds = a_input.maxBuilds ? a_input.maxBuilds : static_cast<std::uint32_t>(kMaxBuildsPerFrame);
			const std::int64_t buildDeadline = buildStart + MsToQpc(a_input.buildCpuMs > 0.0f ? a_input.buildCpuMs : kPlayBuildCpuMs);  // (46g)
			recWork_ = {};  // (46p)
			ProcessCompaction(list, completed, a_input.maxBuilds ? a_input.maxBuilds : kMaxCompactionsPerFrame, buildDeadline);
			const std::uint32_t builtNow =
				BuildQueued(list, a_input.buildCpuMs > 0.0f ? a_input.buildTriangleBudget : StaticTriangleBudget(a_input.buildTriangleBudget), maxBuilds, buildDeadline);  // (46q)
			// (S3.3 C3) No barrier here: the skinning may start before the last build retires (blas end / skin begin are approximate).
			TsEnd(list, index, Schedule::TsLayout::Pair::kBlas);
			TsBegin(list, index, Schedule::TsLayout::Pair::kSkin);
			frameTrisUsed_ = recWork_.buildTriangles;
			budget_.staticDeferred = static_cast<std::uint32_t>(buildQueue_.size());
			stats_.buildsLastFrame = builtNow;
			const std::int64_t buildEnd = QpcNow();

			skinReady_.assign(skinDraws.size(), 0);
			skinRecorded_ = false;
			skinGroupFrame_.clear();  // (46m)
			if (!skinDraws.empty() || !skinUploadQueue_.empty()) {
				const std::uint64_t uploadsBefore = skinUploadsTotal_;
				RecordSkinning(list, context, a_input, skinReady_);
				NoteSkinWork(uploadsBefore);  // (46p)
			} else if (!skinGroups_.empty())
				ReleaseUnseenSkinGroups();  // (46m) no character drawn; (46q) with the budget on, after a grace period
			RecordWind(list, &a_input, kWindBuildsPerFrame, kWindUploadCpuMs);  // (47l) foliage sway: uploads, first builds, this frame's refits
			TsEnd(list, index, Schedule::TsLayout::Pair::kSkin);  // (S3.3 C3) no barrier before it: approximate
			const std::int64_t skinEnd = QpcNow();
			stats_.cpuBuildMs = static_cast<float>(QpcToMs(buildEnd - buildStart));
			stats_.cpuSkinMs = static_cast<float>(QpcToMs(skinEnd - buildEnd));
			if (failed_) {
				list->Close();
				return false;
			}
		}
		if (early) {
			// (47u) Skip Updates That Cannot Affect the Image: plants culled at Early Prep that this frame's rays can reach after all.
			RecordLateWind(list);
			if (failed_) {
				list->Close();
				return false;
			}
		}
		mark = QpcNow();

		// TLAS over every built BLAS that has an instance this frame.
		std::uint32_t instanceCount = 0;
		const auto maxInstances = static_cast<std::uint32_t>(instances.size() + skinDraws.size());
		if (!EnsureTlas(maxInstances) || !EnsureInstanceBuffer(context, maxInstances)) {
			// (47l) Wind uploads / first builds are marked done when recorded: a list holding them must run, so
			// one that cannot takes the feature down (as the alpha record buffer below) instead of leaving BLASes never built.
			if (windMustSubmit_)
				return Fail("TLAS / instance buffer (with foliage sway work recorded)", E_OUTOFMEMORY);
			list->Close();
			return false;
		}
		lap(split.ensure);  // (46g)
		auto* descs = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(context.instanceMapped);
		for (auto& count : check_.written)
			count = 0;
		for (auto& count : check_.notBuilt)
			count = 0;
		if (a_input.validate) {
			check_.checked = 0;
			for (auto& count : check_.mismatched)
				count = 0;
		}
		std::uint32_t alphaInstances = 0;
		// (48f) Capture Materials: the per-instance attribute table in TLAS order (TraceReflectCS RT_MATERIAL reads it by CommittedInstanceIndex).
		// Without it (not enabled, no attribute buffer, the upload buffer failed) the reflection rays run the 48e variant.
		context.instanceAttrWritten = false;
		std::uint32_t* instanceAttrs = nullptr;
		// (48g) + one entry per member geometry of the merged character BLASes, after the instances (at most one per skin draw).
		const std::uint32_t geometryBase = maxInstances;
		std::uint32_t geometryEntries = 0;
		if (a_input.materials && attr_ && reflectMatPipeline_ && EnsureInstanceAttrBuffer(context, maxInstances + static_cast<std::uint32_t>(skinDraws.size())))
			instanceAttrs = static_cast<std::uint32_t*>(context.instanceAttrMapped);
		// (fix54m F4) The world surface index (one uint per TLAS instance: its BLAS's block + 1, 0 = none), zeroed for the frame; only while blocks exist.
		context.worldSurfIndexWritten = false;
		std::uint32_t* surfIndex = nullptr;
		if (worldSurf_ && worldSurfBlocks_ > 0 && EnsureWorldSurfIndex(context, maxInstances)) {
			surfIndex = static_cast<std::uint32_t*>(context.worldSurfIndexMapped);
			std::memset(surfIndex, 0, static_cast<std::size_t>(context.worldSurfIndexCapacity) * 4);
		}
		// (53z) The debug tools' class table (header, then one uint2 per written instance in TLAS order, then the merged characters' member words)
		// and, on a probe frame, the instances' names. Nothing of it while the tools are off.
		const bool dbgTable = a_input.debugTools.on && !dbgFailed_;
		const bool dbgNames = dbgTable && a_input.debugTools.probe && !dbgProbeInFlight_;
		std::vector<std::uint32_t> dbgMembers;
		if (dbgTable)
			dbgTable_.assign(RayProbe::kTableHeaderWords, 0u);
		if (dbgNames)
			dbgProbeRecording_ = {};
		for (const auto& instance : instances) {
			const auto category = std::min<std::uint32_t>(instance.category, kInstanceCategories - 1);
			if (instance.blas >= blas_.size()) {
				++check_.notBuilt[category];
				continue;
			}
			const auto& blas = blas_[instance.blas];
			if ((blas.state != BlasState::Built && blas.state != BlasState::Ready) || !blas.alloc.Valid()) {
				++check_.notBuilt[category];
				continue;
			}
			// (45h) Alpha-tested: only with the alpha pipeline and its buffers, and a live record.
			const bool alpha = instance.alphaInfo != kInvalidAlphaInfo;
			if (alpha && (!alphaPipeline_ || !alphaUv_ || instance.alphaInfo >= alphaInfos_.size() || instance.alphaInfo + 1 >= (1u << 24))) {
				++check_.notBuilt[category];
				continue;
			}
			D3D12_RAYTRACING_INSTANCE_DESC desc{};
			for (int r = 0; r < 3; ++r)
				for (int c = 0; c < 3; ++c)
					desc.Transform[r][c] = instance.m[r][c];
			desc.Transform[0][3] = static_cast<float>(instance.x - a_input.cameraX);
			desc.Transform[1][3] = static_cast<float>(instance.y - a_input.cameraY);
			desc.Transform[2][3] = static_cast<float>(instance.z - a_input.cameraZ);
			desc.InstanceMask = kInstanceMask;
			desc.InstanceContributionToHitGroupIndex = instance.moving ? kMovingInstanceKey : 0u;  // (47n) TraceAOCS dynamic-occluder flag
			desc.Flags = instance.twoSided ? kInstanceFlags : D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE;  // (46g)
			// (48a) RT reflections: object instances carry kObjectInstanceKey (the reflection hit-type view; no other ray compares it with
			// anything but kMovingInstanceKey / a character key), terrain its own mask (only reflection rays include it). Without
			// reflections (reflectTags false) every descriptor is exactly as before.
			if (a_input.reflectTags && !instance.moving &&
				(category == kCategoryMovable || category == kCategoryItem || category == kCategoryTree))
				desc.InstanceContributionToHitGroupIndex = kObjectInstanceKey;
			if (category == kCategoryTerrain) {
				desc.InstanceMask = kTerrainMask;
				desc.InstanceContributionToHitGroupIndex = kTerrainInstanceKey;
				desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE;
			}
			if (alpha) {
				// The shader finds the record through the instance ID (0 = opaque); no force-opaque flag.
				desc.InstanceID = instance.alphaInfo + 1;
				desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
				++alphaInstances;
			}
			desc.AccelerationStructure = asPool_.Address(blas.alloc);
			if (a_input.validate && instance.hasExpected)
				CheckInstance(desc, instance, blas, a_input);
			// (fix54m F4) Its world surface block: one-sided opaque instances only (the reference's Hanika receivers, spec-s03 3.5: a cut-out or two-sided
			// surface has no closed smooth surface); a wind BLAS reads its frozen mesh's (same triangles in the same order).
			if (surfIndex && !alpha && !instance.twoSided && category != kCategoryTerrain && instanceCount < context.worldSurfIndexCapacity) {
				const BlasHandle surfHandle = instance.attrBlas != kInvalidBlas ? instance.attrBlas : instance.blas;
				if (surfHandle < blas_.size() && blas_[surfHandle].state != BlasState::Free && blas_[surfHandle].surfOffset != UINT32_MAX &&
					blas_[surfHandle].triangles == blas.triangles)
					surfIndex[instanceCount] = blas_[surfHandle].surfOffset + 1u;
			}
			++check_.written[category];
			if (instanceAttrs) {
				// (48f) Its attributes: the BLAS that describes its triangles (a wind BLAS: its frozen mesh), when it has them and the count fits.
				const BlasHandle attrHandle = instance.attrBlas != kInvalidBlas ? instance.attrBlas : instance.blas;
				std::uint32_t attrBase = UINT32_MAX, attrTriangles = 0;
				if (attrHandle < blas_.size() && blas_[attrHandle].state != BlasState::Free && blas_[attrHandle].attrOffset != UINT32_MAX &&
					blas_[attrHandle].attrCount == blas.triangles) {
					attrBase = blas_[attrHandle].attrOffset;
					attrTriangles = blas_[attrHandle].attrCount;
				}
				const std::uint32_t vertexColor = (attrHandle < blas_.size() && blas_[attrHandle].state != BlasState::Free) ? blas_[attrHandle].vertexColor : 0u;  // (53o)
				WriteInstanceAttr(instanceAttrs, instanceCount, attrBase, attrTriangles, instance.material, category == kCategoryTerrain ? kInstanceAttrTerrain : 0u,
					category == kCategoryTerrain ? 0u : vertexColor);
			}
			if (dbgTable) {
				dbgTable_.push_back(RayProbe::InstanceWord(category == kCategoryTree || category == kCategoryAlpha ? RayProbe::kPartFoliage : RayProbe::kPartStatic, 0, 0));
				dbgTable_.push_back(0u);
				if (dbgNames) {
					RayProbe::InstanceName name;
					name.name = instance.label ? instance.label : "";
					name.refID = instance.refID;
					name.category = kInstanceCategoryNames[category];
					name.partClass = static_cast<std::uint8_t>(dbgTable_[dbgTable_.size() - 2] & 0xFFu);
					dbgProbeRecording_.instances.push_back(std::move(name));
				}
			}
			descs[instanceCount++] = desc;
		}
		// (45i) Skinned characters: identity rotation (the skinning put the vertices in world axes),
		// translated to their origin, instance mask kCharacterMask (the player) or kNpcMask (45l, the
		// other actors): the scene ray skips them.
		std::uint32_t characterInstances = 0;
		// A frame with alpha-tested scene instances needs the character + alpha variant.
		const bool charactersTraceable = charPipeline_ && (alphaInstances == 0 || charAlphaPipeline_);
		std::uint32_t charactersTraced = 0;  // (46m) shapes (a merged BLAS counts its members)
		// (53v) Smooth-Surface Ray Start: the character instances' surface table (TLAS order from the first character instance) and this frame's
		// record jobs (the merged characters' member shapes with normals, laid out one after another). Only the merged BLASes take records: the
		// receiver probe accepts opaque hits only, and every opaque character shape is merged (47m); a held BLAS's geometry order is the last
		// build's, so it gets none.
		NormalsBegin(a_input, instanceCount);  // (S1.2) the owner unit (BackendNormals.cpp)
		++cutoutFrame_;  // (contract S3) CutoutTraced
		for (std::size_t d = 0; d < skinDraws.size(); ++d) {
			if (!skinReady_[d] || !charactersTraceable) {
				++check_.notBuilt[kCategoryCharacter];
				continue;
			}
			const auto& draw = skinDraws[d];
			if (draw.group != 0)
				continue;  // (46m) in its character's merged BLAS (below)
			// (45n) With Early Prep a shape may have been released since it was skinned (switch change).
			if (draw.shape >= skins_.size() || !skins_[draw.shape].live || !skins_[draw.shape].blas.Valid()) {
				++check_.notBuilt[kCategoryCharacter];
				continue;
			}
			const auto& skin = skins_[draw.shape];
			const bool alpha = skin.uvOffset != UINT32_MAX;
			if (alpha && (!charAlphaPipeline_ || !alphaPipeline_ || !alphaUv_ || draw.alphaInfo >= alphaInfos_.size() || draw.alphaInfo + 1 >= (1u << 24))) {
				++check_.notBuilt[kCategoryCharacter];
				continue;
			}
			D3D12_RAYTRACING_INSTANCE_DESC desc{};
			desc.Transform[0][0] = desc.Transform[1][1] = desc.Transform[2][2] = 1.0f;
			desc.Transform[0][3] = static_cast<float>(draw.x - a_input.cameraX);
			desc.Transform[1][3] = static_cast<float>(draw.y - a_input.cameraY);
			desc.Transform[2][3] = static_cast<float>(draw.z - a_input.cameraZ);
			desc.InstanceMask = draw.npc ? kNpcMask : kCharacterMask;
			// (46e) Inline ray queries have no hit groups: the field carries the character's key (TracePointLightsCS).
			desc.InstanceContributionToHitGroupIndex = draw.owner & 0xFFFFFFu;
			desc.Flags = kInstanceFlags;
			if (alpha) {
				desc.InstanceID = draw.alphaInfo + 1;
				desc.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
				++alphaInstances;
				if ((alphaInfos_[draw.alphaInfo].flags & kAlphaFlagR7) == 0u)
					skins_[draw.shape].cutoutFrame = cutoutFrame_;  // (contract S3)
			}
			desc.AccelerationStructure = asPool_.Address(skin.blas);
			++check_.written[kCategoryCharacter];
			if (instanceAttrs)
				WriteInstanceAttr(instanceAttrs, instanceCount, skin.attrOffset, skin.attrCount, draw.material, kInstanceAttrCharacter,
					skin.tess ? kInstanceAttrTessellated : 0u);  // (48g) its texcoords + material
			// (53v) an alpha-tested shape: no record (the receiver probe never commits it); (U1-1) its version: its own BLAS's copy
			NormalsAlphaInstance(d < skinDrawVersions_.size() ? skinDrawVersions_[d] : SkinVersion{}, alpha ? draw.shape : kInvalidSkin);
			if (dbgTable) {
				const std::uint32_t partClass = draw.partClass != 0 ? draw.partClass : RayProbe::kPartUnknown;
				dbgTable_.push_back(RayProbe::InstanceWord(partClass, RayProbe::kInstCharacter | (draw.npc ? RayProbe::kInstNpc : 0u), 0));
				dbgTable_.push_back(0u);
				if (dbgNames) {
					RayProbe::InstanceName name;
					name.name = draw.name ? draw.name : "";
					name.category = kInstanceCategoryNames[kCategoryCharacter];
					name.partClass = static_cast<std::uint8_t>(partClass);
					name.character = true;
					name.npc = draw.npc;
					name.tess = skin.tess;  // (54n E) its primitives are sub-triangles (parent = prim >> 2)
					name.owner = draw.owner & 0xFFFFFFu;
					dbgProbeRecording_.instances.push_back(std::move(name));
				}
			}
			descs[instanceCount++] = desc;
			++characterInstances;
			++charactersTraced;
		}
		// (46m) Merged BLASes: one opaque instance per character (its opaque shapes), same mask / key / origin rules.
		for (const auto& group : skinGroupFrame_) {
			if (!charactersTraceable || group.blas == 0) {
				check_.notBuilt[kCategoryCharacter] += group.members;
				continue;
			}
			D3D12_RAYTRACING_INSTANCE_DESC desc{};
			desc.Transform[0][0] = desc.Transform[1][1] = desc.Transform[2][2] = 1.0f;
			desc.Transform[0][3] = static_cast<float>(group.x - a_input.cameraX);
			desc.Transform[1][3] = static_cast<float>(group.y - a_input.cameraY);
			desc.Transform[2][3] = static_cast<float>(group.z - a_input.cameraZ);
			desc.InstanceMask = group.npc ? kNpcMask : kCharacterMask;
			desc.InstanceContributionToHitGroupIndex = group.owner & 0xFFFFFFu;
			desc.Flags = kInstanceFlags;
			desc.AccelerationStructure = group.blas;
			check_.written[kCategoryCharacter] += group.members;
			if (instanceAttrs) {
				// (48g) The group entry points at one entry per member geometry (CommittedGeometryIndex order = the build's member order).
				// (50p) A held BLAS (F1): its geometry order is the last build's, not this frame's members: no per-member records.
				if (!group.held && group.members > 0 && geometryEntries + group.members <= skinDraws.size() &&
					static_cast<std::size_t>(group.firstMember) + group.members <= skinGroupMembers_.size()) {
					WriteInstanceAttr(instanceAttrs, instanceCount, geometryBase + geometryEntries, group.members, kNoMaterial, kInstanceAttrCharacterGroup);
					for (std::uint32_t m = 0; m < group.members; ++m) {
						const std::uint32_t d = skinGroupMembers_[group.firstMember + m];
						std::uint32_t base = UINT32_MAX, triangles = 0;
						std::uint32_t tessellated = 0;  // (54n E)
						std::uint16_t material = kNoMaterial;
						if (d < skinDraws.size() && skinDraws[d].shape < skins_.size() && skins_[skinDraws[d].shape].live) {
							const auto& member = skins_[skinDraws[d].shape];
							base = member.attrOffset;
							triangles = member.attrOffset != UINT32_MAX ? member.attrCount : 0u;
							material = skinDraws[d].material;
							tessellated = member.tess ? kInstanceAttrTessellated : 0u;
						}
						WriteInstanceAttr(instanceAttrs, geometryBase + geometryEntries + m, base, triangles, material, kInstanceAttrCharacter, tessellated);
					}
					geometryEntries += group.members;
				} else {
					WriteInstanceAttr(instanceAttrs, instanceCount, UINT32_MAX, 0, kNoMaterial, kInstanceAttrCharacter);
				}
			}
			NormalsGroup(group, skinDraws);  // (53v) its member entries and record jobs (BackendNormals.cpp)
			if (dbgTable) {
				// Per member geometry (GeometryIndex = the build's member order); a held BLAS's order is the last build's: no member classes.
				const bool listed = !group.held && group.members > 0 && static_cast<std::size_t>(group.firstMember) + group.members <= skinGroupMembers_.size();
				const std::uint32_t flags = RayProbe::kInstCharacter | (group.npc ? RayProbe::kInstNpc : 0u) | (listed ? RayProbe::kInstMembers : 0u);
				dbgTable_.push_back(RayProbe::InstanceWord(listed ? RayProbe::kPartBody : RayProbe::kPartUnknown, flags, listed ? group.members : 0u));
				dbgTable_.push_back(static_cast<std::uint32_t>(dbgMembers.size()));  // relative; made absolute after the loop
				RayProbe::InstanceName name;
				for (std::uint32_t m = 0; listed && m < group.members; ++m) {
					const std::uint32_t d = skinGroupMembers_[group.firstMember + m];
					const bool valid = d < skinDraws.size();
					const std::uint32_t partClass = valid && skinDraws[d].partClass != 0 ? skinDraws[d].partClass : RayProbe::kPartUnknown;
					dbgMembers.push_back(partClass);
					if (dbgNames) {
						name.members.emplace_back(valid && skinDraws[d].name ? skinDraws[d].name : "");
						name.memberClasses.push_back(static_cast<std::uint8_t>(partClass));
						name.memberTess.push_back(valid && skinDraws[d].shape < skins_.size() && skins_[skinDraws[d].shape].live && skins_[skinDraws[d].shape].tess ? 1 : 0);  // (54n E)
					}
				}
				if (dbgNames) {
					name.name = listed ? "(merged character)" : "(merged character, held BLAS: member order unknown)";
					name.category = kInstanceCategoryNames[kCategoryCharacter];
					name.partClass = listed ? RayProbe::kPartBody : RayProbe::kPartUnknown;
					name.character = true;
					name.npc = group.npc;
					name.owner = group.owner & 0xFFFFFFu;
					dbgProbeRecording_.instances.push_back(std::move(name));
				}
			}
			descs[instanceCount++] = desc;
			++characterInstances;
			charactersTraced += group.members;
		}
		// (53z) The class table's instance count and absolute member offsets.
		if (dbgTable) {
			const std::uint32_t count = static_cast<std::uint32_t>((dbgTable_.size() - RayProbe::kTableHeaderWords) / 2);
			const std::uint32_t memberBase = static_cast<std::uint32_t>(dbgTable_.size());
			for (std::uint32_t i = 0; i < count; ++i) {
				const std::size_t at = RayProbe::kTableHeaderWords + i * 2;
				if (((dbgTable_[at] >> 8) & RayProbe::kInstMembers) != 0u)
					dbgTable_[at + 1] += memberBase;
			}
			dbgTable_[RayProbe::kTableWordCount] = count;
			dbgTable_.insert(dbgTable_.end(), dbgMembers.begin(), dbgMembers.end());
		}
		skinStats_.drawsLastFrame = charactersTraced;
		skinStats_.instancesLastFrame = characterInstances;
		NormalsPublish(list, context);  // (53v) the record buffer, the table and the record pass (BackendNormals.cpp)

		stats_.instancesLastFrame = instanceCount;
		context.instanceAttrWritten = instanceAttrs != nullptr;  // (48f)
		context.worldSurfIndexWritten = surfIndex != nullptr;  // (fix54m F4)
		recWork_.tlasInstances = instanceCount;  // (46p)
		lap(split.tlas);
		// (45h) The alpha pipeline only on frames that hold alpha-tested instances (and their records
		// are in this context's copy); every other frame runs exactly the opaque pipeline.
		bool alphaFrame = alphaInstances > 0;
		if (alphaFrame && !EnsureAlphaInfoBuffer(context)) {
			// (45i) Character uploads / builds recorded in this list must run (later refits rely on
			// them): a list that cannot be submitted takes the whole feature down instead.
			// (47l) Wind uploads / builds likewise (a wind BLAS is marked built when its build is recorded).
			if ((skinRecorded_ || windMustSubmit_) && !early)
				return Fail("alpha record buffer (with character work recorded)", E_OUTOFMEMORY);
			// Nothing written above can be traced without its record: drop the frame's trace.
			list->Close();
			return false;
		}
		alphaStats_.instancesLastFrame = alphaInstances;
		lap(split.alpha);

		{
			// Builds and compaction copies above must be finished before the TLAS reads them.
			auto barrier = UavBarrier();
			list->ResourceBarrier(1, &barrier);
		}
		TsBegin(list, index, Schedule::TsLayout::Pair::kTlas);  // (S3.3 C3) after the barrier: exact (also with Early Prep)
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tlasDesc{};
		tlasDesc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
		tlasDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
		tlasDesc.Inputs.NumDescs = instanceCount;
		tlasDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		tlasDesc.Inputs.InstanceDescs = context.instanceBuffer->GetGPUVirtualAddress();
		tlasDesc.DestAccelerationStructureData = tlas_->GetGPUVirtualAddress();
		tlasDesc.ScratchAccelerationStructureData = scratch_->GetGPUVirtualAddress();
		list->BuildRaytracingAccelerationStructure(&tlasDesc, 0, nullptr);
		{
			auto barrier = UavBarrier(tlas_.Get());
			list->ResourceBarrier(1, &barrier);
		}
		TsEnd(list, index, Schedule::TsLayout::Pair::kTlas);  // (S3.3 C3)
		// (45n) Early Prep: prep begin / end were written by PrepareFrame (the TLAS list is not timed by the prep pair).
		if (timestampHeap_ && !early)
			list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 1);

		// The trace: in its own list behind the wait.
		if (FAILED(hr = list->Close()))
			return Fail("command list Close", hr);
		lap(split.record);
		{
			// (46g) This first ExecuteCommandLists (builds / TLAS) counts as execute too (it was inside record before).
			ID3D12CommandList* prepLists[] = { list };
			QueueExecute(QueueStep::Builds, prepLists[0]);  // (46q) right away, or staged for the submit thread
		}
		lap(split.execute);
		ID3D12GraphicsCommandList4* traceList = context.traceList.Get();
		if (FAILED(hr = traceList->Reset(context.allocator.Get(), nullptr)))
			return Fail("trace command list Reset", hr);
		if (timestampHeap_)
			traceList->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 2);

		hairRecorded_ = false;  // (53aj) set again by RecordHairPass
		context.pointCounted = false;  // (S3.1a C5) set again by RecordPointTrace / RecordReflectTrace
		context.reflectCounted = false;
		// (46b) Point lights this frame: textures, counter and this context's copy of the sources.
		const bool pointFrame = a_input.pointLights && a_input.pointLights->scan > 0 && a_input.pointLights->sources && PointAvailable() && pointVis_.resource12 &&
		                        pointIdx_.resource12 && pointCounter_ && pointCounterMapped_ &&
		                        EnsurePointBuffer(context, std::max<std::uint32_t>(a_input.pointLights->sourceBytes, kPointSourceBufferBytes));  // (53s) + the wall tests
		if (pointFrame) {
			std::memcpy(context.pointMapped, a_input.pointLights->sources, a_input.pointLights->sourceBytes);
			// (47z) Stable Light Choice When the Camera Moves: the reprojection matrix after the sources (TracePointLightsCS kReprojectRecord).
			if (a_input.pointLights->reproject && a_input.pointLights->sourceBytes <= kPointReprojectRecord * 64)
				std::memcpy(static_cast<std::byte*>(context.pointMapped) + kPointReprojectRecord * 64, a_input.pointLights->reprojectMatrix, 64);
			// (53s) Not Through Walls: the wall-test records, every frame (zero = none: this context's buffer keeps older frames' otherwise).
			if (a_input.pointLights->sourceBytes <= kPointPairRecord * 64) {
				auto* dst = static_cast<std::byte*>(context.pointMapped) + kPointPairRecord * 64;
				if (a_input.pointLights->pairs)
					std::memcpy(dst, a_input.pointLights->pairs, kPointPairs * 64);
				else
					std::memset(dst, 0, kPointPairs * 64);
			}
			// (53am) Softness From the Opening: the probe and opening records, every frame (zero = none).
			if (a_input.pointLights->sourceBytes <= kPointOpeningProbeRecord * 64) {
				auto* dst = static_cast<std::byte*>(context.pointMapped) + kPointOpeningProbeRecord * 64;
				if (a_input.pointLights->openings)
					std::memcpy(dst, a_input.pointLights->openings, (kPointOpeningProbes + kPointOpenings) * 64);
				else
					std::memset(dst, 0, (kPointOpeningProbes + kPointOpenings) * 64);
			}
			// (R6 / R7) The family header, spheres and capsules, every frame (zero = no family: the old arm never reads them).
			if (a_input.pointLights->sourceBytes <= kPointHeaderRecord * 64) {
				auto* dst = static_cast<std::byte*>(context.pointMapped) + kPointHeaderRecord * 64;
				if (a_input.pointLights->families)
					std::memcpy(dst, a_input.pointLights->families, kPointFamilyRecords * 64);
				else
					std::memset(dst, 0, kPointFamilyRecords * 64);
			}
		}
		stats_.pointTracedLastFrame = pointFrame;
		// (46m) Split Trace Sync: the sun alone in this list (the sun fence is signalled behind it), the point lights in
		// their own list after it; the D3D11 queue can start on the sun's result while the point lights still run. (47m) Always
		// when the sun and the point lights are both traced (the single-wait list stays for the other frames).
		const bool splitSun = a_input.sun && pointFrame && context.pointList && EnsureSunFence();
		context.splitTrace = splitSun;
		stats_.sunSplitLastFrame = splitSun;
		const bool pointsInTraceList = pointFrame && !splitSun;

		D3D12_RESOURCE_BARRIER pre[4] = {
			Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
			Transition(visibility_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			Transition(pointVis_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			Transition(pointIdx_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
		};
		traceList->ResourceBarrier(pointsInTraceList ? 4 : 2, pre);
		// (54n D1) Soft Terminator on Characters: the shading normal (RTAO's normal prep texture) is read like the depth by this list's sun and point traces.
		const bool shadeNormals = ShadeNormalsRead(a_input);
		if (shadeNormals) {
			D3D12_RESOURCE_BARRIER toRead = Transition(aoNormal_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			traceList->ResourceBarrier(1, &toRead);
		}

		lap(split.record);
		ID3D12DescriptorHeap* heaps[] = { descriptorHeap_.Get() };
		traceList->SetDescriptorHeaps(1, heaps);
		// (49b) RT fog: its tables start with the depth SRV (the sun table's, copied into both fog sets before the block is published).
		if (a_input.fog && FogAvailable()) {
			device_->CopyDescriptorsSimple(1, StagingCpu(kDynFog), StagingCpu(kDynSun), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			device_->CopyDescriptorsSimple(1, StagingCpu(kDynFog + 4), StagingCpu(kDynSun), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
		}
		// (53h) The reflection lamp list of this context (its SRV goes into the block below).
		StageReflectLamps(context, a_input);
		StageCharSurface(context);  // (53v) the character surface records / table (t12 / t13)
		StageWorldSurf(context);  // (fix54m F4) the world surface records / index
		// (53z) The debug tools: their views into the block (class table, per-pixel record, probe record) for the debug variants below. A probe
		// frame starts from a zeroed record (a shorter ray list than the last probe's leaves nothing stale behind).
		dbgPixelView_ = 0;
		dbgFrameNow_ = a_input.debugTools.on && !dbgTable_.empty() && EnsureDebugTools(textureWidth_, textureHeight_) && StageDebugTools(context, a_input);
		dbgProbeNow_ = dbgFrameNow_ && a_input.debugTools.probe && !dbgProbeInFlight_;
		if (!dbgFrameNow_ && a_input.debugTools.on)
			StageNullDebugTools();
		if (dbgProbeNow_) {
			dbgProbeRecording_.serial = a_input.debugTools.serial;
			dbgProbeRecording_.pixelX = a_input.debugTools.probeX;
			dbgProbeRecording_.pixelY = a_input.debugTools.probeY;
			dbgProbeRecording_.renderWidth = a_input.renderWidth;
			dbgProbeRecording_.renderHeight = a_input.renderHeight;
			D3D12_RESOURCE_BARRIER zeroPre = Transition(dbgProbe_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
			traceList->ResourceBarrier(1, &zeroPre);
			traceList->CopyBufferRegion(dbgProbe_.Get(), 0, dbgZero_.Get(), 0, RayProbe::kProbeBytes);
			D3D12_RESOURCE_BARRIER zeroPost = Transition(dbgProbe_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			traceList->ResourceBarrier(1, &zeroPost);
		}
		// (U3-3) The reference normal's writer this frame (its UAV staged into that pass's table, null into the other's).
		const bool sunDispatch = a_input.sun || (a_input.charProbe && characterInstances > 0);
		const RefNormalWriter refWriter = MatchRefNormal(RefNormalWriterOf(a_input, sunDispatch, pointsInTraceList), sunDispatch || pointsInTraceList);
		StageRefNormal(refWriter);
		StageTraceShadeNormal(shadeNormals);  // (U3-1 / U3-3) the traces see the shading normal only in the switch-off arm (contract E2)
		refNormalRecorded_ = refWriter != RefNormalWriter::kNone;
		const RefNormalWriter idWriter = SurfIdWriterOf(a_input, sunDispatch, pointsInTraceList);  // (F2-D)
		StageSurfId(idWriter);
		surfIdRecorded_ = idWriter != RefNormalWriter::kNone;
		// (46f) This context's copy of the run-time descriptors (sun, point and RTAO tables).
		const D3D12_GPU_DESCRIPTOR_HANDLE block = PublishDescriptors(index);
		if (refNormalRecorded_) {
			// (U3-3) Cleared to "none" (0), then written by its pass at the pixels whose receiver has a reference normal (Visibility.hlsli ReferenceNormalStore).
			D3D12_RESOURCE_BARRIER toUav = Transition(refNormal_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			traceList->ResourceBarrier(1, &toUav);
			const std::uint32_t slot = refWriter == RefNormalWriter::kSun ? kDynSunRefNormal : kDynPointRefNormal;
			const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			traceList->ClearUnorderedAccessViewFloat(Offset(block, slot, descriptorSize_), StagingCpu(slot), refNormal_.resource12.Get(), zero, 0, nullptr);
			D3D12_RESOURCE_BARRIER cleared = UavBarrier(refNormal_.resource12.Get());
			traceList->ResourceBarrier(1, &cleared);
		}
		if (surfIdRecorded_) {
			// (F2-D) Cleared to "not asked" (0), then written by its pass at the pixels the entry was asked at (Visibility.hlsli SurfaceIdentityStore).
			D3D12_RESOURCE_BARRIER toUav = Transition(surfId_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			traceList->ResourceBarrier(1, &toUav);
			const std::uint32_t slot = idWriter == RefNormalWriter::kSun ? kDynSunSurfId : kDynPointSurfId;
			const UINT zero[4] = { 0u, 0u, 0u, 0u };
			traceList->ClearUnorderedAccessViewUint(Offset(block, slot, descriptorSize_), StagingCpu(slot), surfId_.resource12.Get(), zero, 0, nullptr);
			D3D12_RESOURCE_BARRIER cleared = UavBarrier(surfId_.resource12.Get());
			traceList->ResourceBarrier(1, &cleared);
		}
		lap(split.publish);  // (46g)
		sunTransmitRead_ = false;  // (A2) set below by the sun variant this frame
		if ((a_input.sun || (a_input.charProbe && characterInstances > 0)) && !EnsureSunCounter())
			return Fail("the sun trace's counter", E_OUTOFMEMORY);  // (U1-3) bound on every sun dispatch (root UAV u3)
		if (a_input.sun || (a_input.charProbe && characterInstances > 0)) {  // (53p) or the character probe alone
			traceList->SetComputeRootSignature(rootSignature_.Get());
			// (45i) The character variants only on frames with character instances: every other frame
			// runs exactly the 45h pipelines.
			const bool characterFrame = characterInstances > 0;
			// (53z) The debug variant of the same shader (SUN_DEBUG: the production trace with its output path) while a debug tool runs.
			ID3D12PipelineState* dbgSun = nullptr;
			if (dbgFrameNow_)
				dbgSun = characterFrame ? (alphaFrame ? dbgSunCharAlphaPipeline_.Get() : dbgSunCharPipeline_.Get()) :
				                          (alphaFrame ? dbgSunAlphaPipeline_.Get() : dbgSunPipeline_.Get());
			sunTransmitRead_ = dbgSun != nullptr && characterFrame && alphaFrame;  // (A2) SUN_DEBUG char + cut-outs reads kFlagSunTransmit too
			if (dbgSun)
				traceList->SetPipelineState(dbgSun);
			else {
				// (D9-56) The new rules' twin when the rules word (Params.y >> 10) carries kRulesRayStart (RayOrigin.hlsli, bit 10).
				const bool sunRules = ((static_cast<std::uint32_t>(a_input.constants.params[1]) >> 10u) & (1u << 10u)) != 0u;
				const std::size_t twin = (characterFrame ? 2u : 0u) + (alphaFrame ? 1u : 0u);
				ID3D12PipelineState* old = characterFrame ? (alphaFrame ? charAlphaPipeline_.Get() : charPipeline_.Get()) : (alphaFrame ? alphaPipeline_.Get() : pipeline_.Get());
				traceList->SetPipelineState(sunRules && sunRulesPipeline_[twin] ? sunRulesPipeline_[twin].Get() : old);
				sunTransmitRead_ = sunRules && twin == 3u && sunRulesPipeline_[3];  // (A2) the only production variant that reads kFlagSunTransmit
			}
			traceList->SetComputeRoot32BitConstants(0, kRootConstants, &a_input.constants, 0);
			traceList->SetComputeRootShaderResourceView(1, tlas_->GetGPUVirtualAddress());
			traceList->SetComputeRootDescriptorTable(2, Offset(block, kDynSun, descriptorSize_));
			traceList->SetComputeRootUnorderedAccessView(6, sunCounter_->GetGPUVirtualAddress());  // (U1-3)
			if (alphaFrame) {
				traceList->SetComputeRootShaderResourceView(3, context.alphaInfoBuffer->GetGPUVirtualAddress());
				traceList->SetComputeRootShaderResourceView(4, alphaUv_->GetGPUVirtualAddress());
				auto table = descriptorHeap_->GetGPUDescriptorHandleForHeapStart();
				table.ptr += static_cast<UINT64>(descriptorSize_) * (kAlphaDescriptorBase - 1);
				traceList->SetComputeRootDescriptorTable(5, table);
			}
			if (dbgSun)
				RecordDebugPixelBarrier(traceList, true);
			traceList->Dispatch((a_input.renderWidth + 7) / 8, (a_input.renderHeight + 7) / 8, 1);
			{
				// (U1-3) The counter's words after this dispatch, into this context's read-back slot.
				D3D12_RESOURCE_BARRIER toCopy = Transition(sunCounter_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
				traceList->ResourceBarrier(1, &toCopy);
				traceList->CopyBufferRegion(sunCounterReadback_.Get(), sizeof(std::uint32_t) * kSunReadWords * index, sunCounter_.Get(), 0, sizeof(std::uint32_t) * kSunReadWords);
				D3D12_RESOURCE_BARRIER toUav = Transition(sunCounter_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
				traceList->ResourceBarrier(1, &toUav);
				context.sunCounterPending = true;
				context.sunFrame = ++sunCounterFrame_;
			}
			if (dbgSun) {
				RecordDebugPixelBarrier(traceList, false);
				const std::uint32_t view = a_input.debugTools.mode & 0xFu;
				const std::uint32_t light = (a_input.debugTools.mode >> 4) & 0xFu;
				if ((view == RayProbe::kViewBlockers && light == RayProbe::kLightSun && a_input.sun) ||
					((view == RayProbe::kViewGeometry || view == RayProbe::kViewReceiver) && characterFrame))  // (U1-2) + Receiver Match
					dbgPixelView_ = view;
				if (dbgProbeNow_) {
					RecordProbePixelCopy(traceList, visibility_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kDbgSlotSun, a_input.debugTools.probeX,
						a_input.debugTools.probeY);
					RecordProbeRecordCopy(traceList, RayProbe::kProbeSun, RayProbe::kProbeWords - RayProbe::kProbeSun);
					dbgProbeRecording_.sunTraced = true;
				}
			}
		}
		if (pointsInTraceList) {
			// (46b) The point lights read the sun's result (sunlit pixels skip weak point lights).
			// (46c) Without a sun trace (interiors) the texture is only transitioned; the shader does not read it (no sun gate).
			D3D12_RESOURCE_BARRIER toRead = Transition(visibility_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			traceList->ResourceBarrier(1, &toRead);
			RecordPointTrace(traceList, context, index, a_input, alphaFrame, Offset(block, kDynPoint, descriptorSize_));
		} else if (!pointFrame) {
			pointAlphaLastFrame_ = false;
			// (53aj) Hair: Own Shadow Rays on a frame without a point trace: the sun ray alone, after the sun trace (depth readable, same list).
			if (a_input.hair && a_input.hair->sun && a_input.sun && PointAvailable() && pointVis_.resource12 && pointIdx_.resource12 && pointCounter_ &&
				EnsurePointBuffer(context, kPointSourceBufferBytes))
				RecordHairPass(traceList, context, a_input, false, false, alphaFrame, Offset(block, kDynPoint, descriptorSize_));
		}

		D3D12_RESOURCE_BARRIER post[4] = {
			Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
			Transition(visibility_.resource12.Get(), pointsInTraceList ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
				D3D12_RESOURCE_STATE_COMMON),
			Transition(pointVis_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			Transition(pointIdx_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
		};
		traceList->ResourceBarrier(pointsInTraceList ? 4 : 2, post);
		if (refNormalRecorded_) {  // (U3-3) its writer ran in this list (the sun, or the point trace on a frame without the sun: never split)
			D3D12_RESOURCE_BARRIER back = Transition(refNormal_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
			traceList->ResourceBarrier(1, &back);
		}
		if (surfIdRecorded_) {  // (F2-D) likewise
			D3D12_RESOURCE_BARRIER back = Transition(surfId_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
			traceList->ResourceBarrier(1, &back);
		}
		if (shadeNormals) {  // (54n D1)
			D3D12_RESOURCE_BARRIER back = Transition(aoNormal_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			traceList->ResourceBarrier(1, &back);
		}

		if (timestampHeap_ && timestampReadback_) {
			// (46m) Split: this interval ends with the sun (the point lights keep their own pair).
			traceList->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 3);
			traceList->ResolveQueryData(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase, 4, timestampReadback_.Get(),
				sizeof(std::uint64_t) * 4 * index);
			context.timestampsPending = true;
			// (46p) The prep work these timestamps measure, with the pool blocks adopted / released since the last one.
			const std::uint64_t blocks = stats_.pools.asyncBlocksTotal + stats_.pools.syncBlocksTotal;
			recWork_.poolBlocks = static_cast<std::uint32_t>(blocks - std::min(blocks, workBlocksSeen_));
			recWork_.poolReleased = static_cast<std::uint32_t>(stats_.pools.blocksReleased - std::min(stats_.pools.blocksReleased, workReleasedSeen_));
			workBlocksSeen_ = blocks;
			workReleasedSeen_ = stats_.pools.blocksReleased;
			recWork_.early = early ? 1 : 0;
			recWork_.valid = 1;
			recWork_.submission = ++submissions_;
			context.work = recWork_;
		}
		// (S3.3 review SF1) The prep / TLAS pairs (the prep list's, or with Early Prep PrepareFrame's and the TLAS list's: the same queue, as
		// the prep pair) and the sun-only hair pair, resolved once at the end of the trace list.
		TsResolve(traceList, index,
			TsBit(Schedule::TsLayout::Pair::kBlas) | TsBit(Schedule::TsLayout::Pair::kSkin) | TsBit(Schedule::TsLayout::Pair::kTlas) | TsBit(Schedule::TsLayout::Pair::kHair) | TsBit(Schedule::TsLayout::Pair::kTess));
		if (FAILED(hr = traceList->Close()))
			return Fail("command list Close", hr);
		if (splitSun) {
			// (46m) The point lights' list: the sun's result (the sun gate) and the depth are read-only on both queues now.
			auto* pointList = context.pointList.Get();
			if (FAILED(hr = pointList->Reset(context.allocator.Get(), nullptr)))
				return Fail("point-light command list Reset", hr);
			pointList->SetDescriptorHeaps(1, heaps);
			D3D12_RESOURCE_BARRIER pointPre[4] = {
				Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				Transition(visibility_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE),
				Transition(pointVis_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
				Transition(pointIdx_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS),
			};
			pointList->ResourceBarrier(4, pointPre);
			if (shadeNormals) {  // (54n D1)
				D3D12_RESOURCE_BARRIER toRead = Transition(aoNormal_.resource12.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				pointList->ResourceBarrier(1, &toRead);
			}
			RecordPointTrace(pointList, context, index, a_input, alphaFrame, Offset(block, kDynPoint, descriptorSize_));
			D3D12_RESOURCE_BARRIER pointPost[4] = {
				Transition(depthMask_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
				Transition(visibility_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON),
				Transition(pointVis_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
				Transition(pointIdx_.resource12.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON),
			};
			pointList->ResourceBarrier(4, pointPost);
			if (shadeNormals) {  // (54n D1)
				D3D12_RESOURCE_BARRIER back = Transition(aoNormal_.resource12.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
				pointList->ResourceBarrier(1, &back);
			}
			if (FAILED(hr = pointList->Close()))
				return Fail("point-light command list Close", hr);
		}
		lap(split.record);
		// (53z) A probe frame: read back once this context's submission completed (CollectDebugProbe).
		context.probePending = dbgProbeNow_ && (dbgProbeRecording_.sunTraced || dbgProbeRecording_.pointTraced);
		if (context.probePending)
			dbgProbeInFlight_ = true;
		// (46f) RTAO: its own list on this context (recorded now, submitted right behind the trace).
		const bool aoFrame = a_input.ao && RecordAOTrace(context, index, a_input, alphaFrame, Offset(block, kDynAO, descriptorSize_));
		if (failed_)
			return false;
		stats_.aoTracedLastFrame = aoFrame;
		// (48d) The reflection rays: their own list on this context (recorded now, submitted behind the RTAO list / the trace).
		stats_.reflectSubmittedLastFrame = false;
		const bool reflectFrame = a_input.reflect && RecordReflectList(context, index, a_input, alphaFrame, Offset(block, kDynReflect, descriptorSize_));
		if (failed_)
			return false;
		if (!reflectFrame)
		{
			stats_.reflectTracedLastFrame = false;
			stats_.unansweredReflect.fill(-1);  // (S3.1a-fix SF3) no reflection trace this frame: no count (not the last counted value)
		}
		// (49b) RT fog: its own list on this context (recorded now, submitted last, signalling the fourth fence).
		const bool fogFrame = a_input.fog && RecordFogList(context, index, a_input, alphaFrame, block);
		if (failed_)
			return false;
		stats_.fogTracedLastFrame = fogFrame;
		lap(split.ao);  // (46g)

		// (46f) A second-fence wait never issued last frame (the AO was not used): the D3D11 queue takes it before this
		// ready signal, so every value of the shared fence still orders after all earlier D3D12 work (Retire relies on it).
		if (pendingAOWait_ != 0) {
			const std::uint64_t aoValue = pendingAOWait_;
			pendingAOWait_ = 0;
			if (FAILED(hr = context11_->Wait(aoFence11_.Get(), aoValue)))
				return Fail("D3D11 Wait (RTAO)", hr);
		}
		// (48d) Likewise the third fence (the reflection list was not read last frame: Trace Only without a debug view, no consumer).
		if (pendingReflectWait_ != 0) {
			const std::uint64_t reflectValue = pendingReflectWait_;
			pendingReflectWait_ = 0;
			if (FAILED(hr = context11_->Wait(reflectFence11_.Get(), reflectValue)))
				return Fail("D3D11 Wait (reflections)", hr);
		}
		// (49b) Likewise the fourth fence (the fog did not read last frame's set: fog off, or its pass did not run).
		if (pendingFogWait_ != 0) {
			const std::uint64_t fogValue = pendingFogWait_;
			pendingFogWait_ = 0;
			if (FAILED(hr = context11_->Wait(fogFence11_.Get(), fogValue)))
				return Fail("D3D11 Wait (fog)", hr);
			fogWaited11_ = std::max(fogWaited11_, fogValue);
		}
		// (46h) Likewise a trace wait never issued (an interior frame with RTAO only leaves it to the AO pass; the callers take it
		// before the next trace, this is the guard): the D3D11 ready signal below must follow the last D3D12 done value.
		if (pendingWait_ != 0) {
			const std::uint64_t traceValue = pendingWait_;
			pendingWait_ = 0;
			if (FAILED(hr = context11_->Wait(fence11_.Get(), traceValue)))
				return Fail("D3D11 Wait", hr);
			d3d11WaitedFor_ = std::max(d3d11WaitedFor_, traceValue);
		}

		// GPU-side ordering only: the trace waits for everything D3D11 recorded so far (the depth /
		// mask copy, the alpha copies); the D3D11 queue later waits for the trace.
		// (46q) With the submit thread our queue may signal a build-only / abandoned value after this ready value reaches the
		// GPU: the D3D11 queue first waits for it (GPU-side), so the shared fence never goes backwards.
		if (submitOn_ && d3d12OnlySignal_ > d3d11WaitedFor_) {
			if (FAILED(hr = context11_->Wait(fence11_.Get(), d3d12OnlySignal_)))
				return Fail("D3D11 Wait (build-only value)", hr);
			d3d11WaitedFor_ = d3d12OnlySignal_;
		}
		const std::uint64_t readyValue = ++fenceValue_;
		if (FAILED(hr = context11_->Signal(fence11_.Get(), readyValue)))
			return Fail("D3D11 Signal", hr);
		lap(split.signal11);
		// (45k) The Signal submits the D3D11 work recorded so far by itself (no explicit Flush).
		split.flushSkipped = true;
		lap(split.flush11);
		if (FAILED(hr = QueueWait(fence_.Get(), readyValue, "D3D12 queue Wait")))
			return Fail("D3D12 queue Wait", hr);
		lap(split.wait12);
		// (47u) Start Sun Trace Earlier: the D3D11 work that may run beside the traces (RTAO's normal prep), recorded only now; when the
		// RTAO list reads it, the D3D11 queue signals the after-ready fence behind it and our queue waits for that before the RTAO list.
		std::uint64_t afterValue = 0;
		if (a_input.afterReady) {
			const bool aoReads = a_input.afterReady();
			if (aoReads && (aoFrame || reflectFrame) && afterFence11_ && afterFence_) {  // (48d) or the reflection list reads it
				afterValue = ++afterFenceValue_;
				if (FAILED(hr = context11_->Signal(afterFence11_.Get(), afterValue)))
					return Fail("D3D11 Signal (after ready)", hr);
			}
		}
		QueueExecute(QueueStep::Trace, traceList);
		pendingSunWait_ = 0;
		if (splitSun) {
			// (46m) The sun fence between the sun and the point lights (only our queue signals it, in increasing order).
			const std::uint64_t sunValue = ++sunFenceValue_;
			if (FAILED(hr = QueueSignal(sunFence_.Get(), sunValue, "D3D12 queue Signal (sun)")))
				return Fail("D3D12 queue Signal (sun)", hr);
			QueueExecute(QueueStep::Point, context.pointList.Get());
			pendingSunWait_ = sunValue;
		}
		lap(split.execute);
		const std::uint64_t doneValue = ++fenceValue_;
		if (FAILED(hr = QueueSignal(fence_.Get(), doneValue, "D3D12 queue Signal")))
			return Fail("D3D12 queue Signal", hr);
		lap(split.signal12);
		context.fenceValue = doneValue;
		lastSubmitted_ = doneValue;
		prepared_ = false;  // (45n) the kept context now has its done value
		// (R8, spec-r6-r8 4.2.2) Fog This Frame / Water This Frame: the fog list right behind the sun and the point lights (it needs only the depth mask,
		// the TLAS and the sources), before RTAO and the reflections, so the D3D11 side can read it in this frame (EHF's pass after FinishPrepass,
		// the water draws). Its own fence as before. Off: last, as 49b.
		const bool fogEarly = fogFrame && (a_input.fog->thisFrame || a_input.fog->water);
		stats_.fogThisFrameLastFrame = fogFrame && a_input.fog->thisFrame;  // the fog grid of this frame (its reader is this frame's EHF pass)
		if (fogEarly) {
			QueueExecute(QueueStep::Fog, context.fogList.Get());
			const std::uint64_t fogValue = ++fogFenceValue_;
			if (FAILED(hr = QueueSignal(fogFence_.Get(), fogValue, "D3D12 queue Signal (fog)")))
				return Fail("D3D12 queue Signal (fog)", hr);
			context.fogFenceValue = fogValue;
			pendingFogWait_ = fogValue;
			stats_.fogFenceLastFrame = fogValue;
		}
		// (46f) RTAO right behind the trace, signalling the second fence (the D3D11 queue waits for it only right
		// before the AO is used: WaitForAO). Not part of doneValue: rt_sync waits for the sun / point lights alone.
		if (aoFrame) {
			if (afterValue != 0 && FAILED(hr = QueueWait(afterFence_.Get(), afterValue, "D3D12 queue Wait (after ready)")))
				return Fail("D3D12 queue Wait (after ready)", hr);
			QueueExecute(QueueStep::AO, context.aoList.Get());
			const std::uint64_t aoValue = ++aoFenceValue_;
			if (FAILED(hr = QueueSignal(aoFence_.Get(), aoValue, "D3D12 queue Signal (RTAO)")))
				return Fail("D3D12 queue Signal (RTAO)", hr);
			context.aoFenceValue = aoValue;
			context.aoPending = true;
			context.aoFrame = ++aoFrame_;
			pendingAOWait_ = aoValue;
		}
		// (48d) The reflection rays right behind it (or behind the trace without RTAO), signalling the third fence: the D3D11 queue waits
		// for it only right before the SSRT specular ray march (WaitForReflections). The RTAO fence above is signalled before they run,
		// so the RTAO wait (rtao_sync) no longer includes them.
		if (reflectFrame) {
			if (!aoFrame && afterValue != 0 && FAILED(hr = QueueWait(afterFence_.Get(), afterValue, "D3D12 queue Wait (after ready)")))
				return Fail("D3D12 queue Wait (after ready)", hr);
			QueueExecute(QueueStep::Reflect, context.reflectList.Get());
			const std::uint64_t reflectValue = ++reflectFenceValue_;
			if (FAILED(hr = QueueSignal(reflectFence_.Get(), reflectValue, "D3D12 queue Signal (reflections)")))
				return Fail("D3D12 queue Signal (reflections)", hr);
			context.reflectFenceValue = reflectValue;
			pendingReflectWait_ = reflectValue;
			stats_.reflectSubmittedLastFrame = true;
		}
		// (49b) The fog rays last (behind the reflection list / RTAO / the trace), signalling the fourth fence: no D3D11 pass of this frame
		// waits for them; the volumetric fog reads them next frame (WaitForFog, or the guard above before the next ready signal).
		if (fogFrame && !fogEarly) {
			QueueExecute(QueueStep::Fog, context.fogList.Get());
			const std::uint64_t fogValue = ++fogFenceValue_;
			if (FAILED(hr = QueueSignal(fogFence_.Get(), fogValue, "D3D12 queue Signal (fog)")))
				return Fail("D3D12 queue Signal (fog)", hr);
			context.fogFenceValue = fogValue;
			pendingFogWait_ = fogValue;
			stats_.fogFenceLastFrame = fogValue;
		}
		for (auto& blas : blas_)
			if (blas.state == BlasState::Built && blas.buildFence == 0)
				blas.buildFence = doneValue;
		if (a_input.deferWait) {
			pendingWait_ = doneValue;
		} else {
			pendingWait_ = 0;
			pendingSunWait_ = 0;
			if (FAILED(hr = context11_->Wait(fence11_.Get(), doneValue)))
				return Fail("D3D11 Wait", hr);
			d3d11WaitedFor_ = std::max(d3d11WaitedFor_, doneValue);
		}
		lap(split.wait11);
		stats_.split = split;
		stats_.cpuRecordMs = static_cast<float>(QpcToMs(QpcNow() - cpuStart)) - (early ? 0.0f : stats_.cpuBuildMs + stats_.cpuSkinMs);
		return true;
	}

	bool Backend::PrepareFrameImpl(const FrameInput& a_input)
	{
		// (45n) Early Prep. Same work and order as the first half of ExecuteFrame (split submission), only
		// earlier in the frame: the D3D12 queue gets the builds and skinning while the game's queue still
		// draws the shadow maps, so by the time the depth copy is ready only the TLAS and the trace remain.
		// The context stays reserved (fenceValue UINT64_MAX: never "free") until ExecuteFrame or
		// AbandonPrepared gives it a real done value. No fence value is signalled here: the shared fence is
		// only ever signalled in increasing order (D3D11 ready, then D3D12 done behind a wait for it).
		// (46g) Every step is timed on its own (stats_.prep, F7 rt_e_*).
		if (!ready_ || failed_ || prepared_)
			return false;
		const HRESULT removed = device_->GetDeviceRemovedReason();
		if (FAILED(removed))
			return Fail("D3D12 device", removed);
		if (CheckSubmitError())  // (46q)
			return false;
		ApplySubmitMode();
		struct KickOnExit
		{
			Backend* backend;
			~KickOnExit() { backend->KickSubmits(); }
		} kickOnExit{ this };
		const std::int64_t cpuStart = QpcNow();
		PrepSplit split{};
		std::int64_t mark = cpuStart;
		auto lap = [&](float& a_field) {
			const std::int64_t now = QpcNow();
			a_field = std::max(a_field, 0.0f) + static_cast<float>(QpcToMs(now - mark));
			mark = now;
		};
		struct SplitStore
		{
			Backend* backend;
			PrepSplit* split;
			~SplitStore() { backend->stats_.prep = *split; }
		} splitStore{ this, &split };
		CollectRetired();
		const std::uint64_t completed = fence_->GetCompletedValue();
		const std::uint64_t aoCompleted = AOCompleted();  // (46f)
		std::size_t index = kContexts;
		for (std::size_t offset = 0; offset < kContexts; ++offset) {
			const std::size_t candidate = (cursor_ + offset) % kContexts;
			if (ContextFree(contexts_[candidate], completed, aoCompleted)) {
				index = candidate;
				break;
			}
		}
		lap(split.collect);
		CollectCompleted(completed, aoCompleted);  // (50f) in submission order
		lap(split.timestamps);
		if (index == kContexts)
			return false;
		auto& context = contexts_[index];
		HRESULT hr;
		if (FAILED(hr = context.allocator->Reset()))
			return Fail("command allocator Reset", hr);
		// (46q) Submit on a Worker Thread: the prep list records into the context's second allocator (the render thread records
		// the TLAS / trace lists into the first one while the submit thread may still be executing this list).
		const bool worker = submitOn_ && EnsureWorkerLists(context);
		if (submitOn_ && !worker)
			return false;  // ExecuteFrame does all of it later in the frame
		if (worker && FAILED(hr = context.prepAllocator->Reset()))
			return Fail("command allocator Reset (prep)", hr);
		auto* list = context.list.Get();
		if (FAILED(hr = list->Reset(worker ? context.prepAllocator.Get() : context.allocator.Get(), nullptr)))
			return Fail("command list Reset", hr);
		cursor_ = (index + 1) % kContexts;
		context.fenceValue = UINT64_MAX;
		context.timestampsPending = false;
		prepared_ = true;
		preparedContext_ = index;
		retireAhead_ = 2;  // everything retired from now until the trace waits for its done value
		lap(split.reset);

		const UINT queryBase = static_cast<UINT>(Schedule::TsLayout::Prep(index));
		if (timestampHeap_)
			list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase);
		context.tsScopes = 0;  // (S3.3 C3) this submission's finer scopes start here (the TLAS list adds its pair)
		context.tsEnded = 0;
		TsBegin(list, index, Schedule::TsLayout::Pair::kBlas);
		const std::int64_t buildStart = QpcNow();
		const std::uint32_t maxBuilds = a_input.maxBuilds ? a_input.maxBuilds : static_cast<std::uint32_t>(kMaxBuildsPerFrame);
		const std::int64_t buildDeadline = buildStart + MsToQpc(a_input.buildCpuMs > 0.0f ? a_input.buildCpuMs : kPlayBuildCpuMs);
		recWork_ = {};  // (46p)
		ProcessCompaction(list, completed, a_input.maxBuilds ? a_input.maxBuilds : kMaxCompactionsPerFrame, buildDeadline);
		stats_.buildsLastFrame =
			BuildQueued(list, a_input.buildCpuMs > 0.0f ? a_input.buildTriangleBudget : StaticTriangleBudget(a_input.buildTriangleBudget), maxBuilds, buildDeadline);  // (46q)
		TsEnd(list, index, Schedule::TsLayout::Pair::kBlas);  // (S3.3 C3) no barrier: approximate
		TsBegin(list, index, Schedule::TsLayout::Pair::kSkin);
		frameTrisUsed_ = recWork_.buildTriangles;
		budget_.staticDeferred = static_cast<std::uint32_t>(buildQueue_.size());
		const std::int64_t buildEnd = QpcNow();
		mark = buildEnd;
		split.build = static_cast<float>(QpcToMs(buildEnd - buildStart));
		static const std::vector<SkinDraw> kNoSkinDraws;
		const std::vector<SkinDraw>& skinDraws = a_input.skinDraws && SkinAvailable() ? *a_input.skinDraws : kNoSkinDraws;
		skinReady_.assign(skinDraws.size(), 0);
		skinRecorded_ = false;
		skinGroupFrame_.clear();  // (46m)
		if (!skinDraws.empty() || !skinUploadQueue_.empty()) {
			const std::uint64_t uploadsBefore = skinUploadsTotal_;
			RecordSkinning(list, context, a_input, skinReady_);
			NoteSkinWork(uploadsBefore);  // (46p)
		} else if (!skinGroups_.empty())
			ReleaseUnseenSkinGroups();  // (46m) no character drawn; (46q) with the budget on, after a grace period
		RecordWind(list, &a_input, kWindBuildsPerFrame, kWindUploadCpuMs);  // (47l) foliage sway: uploads, first builds, this frame's refits
		const std::int64_t skinEnd = QpcNow();
		split.skin = static_cast<float>(QpcToMs(skinEnd - buildEnd));
		mark = skinEnd;
		stats_.cpuBuildMs = split.build;
		stats_.cpuSkinMs = split.skin;
		if (failed_) {
			list->Close();
			return false;  // the feature turns itself off (Shutdown drops the reservation)
		}
		{
			// Builds and compaction copies are complete before anything later on the queue reads them.
			auto barrier = UavBarrier();
			list->ResourceBarrier(1, &barrier);
		}
		TsEnd(list, index, Schedule::TsLayout::Pair::kSkin);  // (S3.3 C3) after the barrier: exact
		if (timestampHeap_)
			list->EndQuery(timestampHeap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, queryBase + 1);
		if (FAILED(hr = list->Close()))
			return Fail("command list Close", hr);
		lap(split.close);
		QueueExecute(QueueStep::EarlyPrep, list);  // (46q) right away, or handed to the submit thread on the way out
		lap(split.execute);
		stats_.earlyCpuMs = static_cast<float>(QpcToMs(QpcNow() - cpuStart));
		return true;
	}

	void Backend::AbandonPrepared()
	{
		RecScope rec_(recorder_, RecOp::AbandonPrepared);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!prepared_)
			return;
		prepared_ = false;
		retireAhead_ = 1;
		if (!ready_ || failed_ || !queue_ || !fence_)
			return;
		// Two values at once: everything retired since PrepareFrame waits for "+2" (RetireValue). Only the
		// D3D12 queue signals here, behind the prep list; no D3D11 signal with a lower value is outstanding
		// (every earlier ready value was waited for by an earlier trace before its done value).
		fenceValue_ += 2;
		const HRESULT hr = QueueSignal(fence_.Get(), fenceValue_, "D3D12 queue Signal (abandoned frame)");  // (46q)
		KickSubmits();
		if (FAILED(hr)) {
			Fail("D3D12 queue Signal (abandoned frame)", hr);
			return;
		}
		d3d12OnlySignal_ = fenceValue_;
		contexts_[preparedContext_].fenceValue = fenceValue_;
		lastSubmitted_ = fenceValue_;
		for (auto& blas : blas_)
			if (blas.state == BlasState::Built && blas.buildFence == 0)
				blas.buildFence = fenceValue_;
	}

	float Backend::WaitForTrace()
	{
		RecScope rec_(recorder_, RecOp::WaitForTrace);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (45l) The deferred D3D11 wait (GPU-side): right before the first D3D11 pass that reads the trace.
		// (46m) The done value follows the sun fence's value on our queue: a sun wait not taken is covered.
		pendingSunWait_ = 0;
		if (pendingWait_ == 0 || !context11_ || !fence11_)
			return 0.0f;
		const std::int64_t start = QpcNow();
		const std::uint64_t value = pendingWait_;
		pendingWait_ = 0;
		if (FAILED(context11_->Wait(fence11_.Get(), value)))
			Fail("D3D11 Wait", E_FAIL);
		d3d11WaitedFor_ = std::max(d3d11WaitedFor_, value);  // (46q)
		const float ms = static_cast<float>(QpcToMs(QpcNow() - start));
		stats_.split.wait11 += ms;
		return ms;
	}

	float Backend::WaitForSun()
	{
		RecScope rec_(recorder_, RecOp::WaitForSun);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (46m) Split Trace Sync: the D3D11 queue waits (GPU-side) for the sun list alone; the point lights may still run.
		if (pendingSunWait_ == 0 || !context11_ || !sunFence11_)
			return 0.0f;
		const std::int64_t start = QpcNow();
		const std::uint64_t value = pendingSunWait_;
		pendingSunWait_ = 0;
		if (FAILED(context11_->Wait(sunFence11_.Get(), value)))
			Fail("D3D11 Wait (sun)", E_FAIL);
		const float ms = static_cast<float>(QpcToMs(QpcNow() - start));
		stats_.split.wait11 += ms;
		return ms;
	}

	bool Backend::EnsureSunFence()
	{
		// (46m) Shared like the others: the D3D12 queue signals it after the sun list, the D3D11 queue waits for it on the GPU.
		if (sunFence_ && sunFence11_)
			return true;
		if (sunFenceFailed_ || !device_ || !device11_)
			return false;
		sunFence_.Reset();
		sunFence11_.Reset();
		HRESULT hr;
		if (FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&sunFence_)))) {
			sunFence_.Reset();
			sunFenceFailed_ = true;
			logger::warn("[RayTracing] Split Trace Sync unavailable: could not create the sun fence ({})", HrString(hr));
			return false;
		}
		HANDLE shared = nullptr;
		if (FAILED(hr = device_->CreateSharedHandle(sunFence_.Get(), nullptr, GENERIC_ALL, nullptr, &shared))) {
			sunFence_.Reset();
			sunFenceFailed_ = true;
			logger::warn("[RayTracing] Split Trace Sync unavailable: could not share the sun fence ({})", HrString(hr));
			return false;
		}
		hr = device11_->OpenSharedFence(shared, IID_PPV_ARGS(&sunFence11_));
		CloseHandle(shared);
		if (FAILED(hr)) {
			sunFence_.Reset();
			sunFence11_.Reset();
			sunFenceFailed_ = true;
			logger::warn("[RayTracing] Split Trace Sync unavailable: D3D11 could not open the sun fence ({})", HrString(hr));
			return false;
		}
		sunFenceValue_ = 0;
		pendingSunWait_ = 0;
		return true;
	}

	bool Backend::EnsureAfterReadyFence()
	{
		RecScope rec_(recorder_, RecOp::EnsureAfterReadyFence);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (47u) Start Sun Trace Earlier: shared like the others; the D3D11 queue signals it after the work recorded behind the ready
		// signal (FrameInput::afterReady), our queue waits for it on the GPU before the RTAO list (which reads that work's output).
		if (afterFence_ && afterFence11_)
			return true;
		if (afterFenceFailed_ || !ready_ || !device_ || !device11_)
			return false;
		afterFence_.Reset();
		afterFence11_.Reset();
		HRESULT hr;
		if (FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&afterFence_)))) {
			afterFence_.Reset();
			afterFenceFailed_ = true;
			logger::warn("[RayTracing] Start Sun Trace Earlier unavailable: could not create its fence ({})", HrString(hr));
			return false;
		}
		HANDLE shared = nullptr;
		if (FAILED(hr = device_->CreateSharedHandle(afterFence_.Get(), nullptr, GENERIC_ALL, nullptr, &shared))) {
			afterFence_.Reset();
			afterFenceFailed_ = true;
			logger::warn("[RayTracing] Start Sun Trace Earlier unavailable: could not share its fence ({})", HrString(hr));
			return false;
		}
		hr = device11_->OpenSharedFence(shared, IID_PPV_ARGS(&afterFence11_));
		CloseHandle(shared);
		if (FAILED(hr)) {
			afterFence_.Reset();
			afterFence11_.Reset();
			afterFenceFailed_ = true;
			logger::warn("[RayTracing] Start Sun Trace Earlier unavailable: D3D11 could not open its fence ({})", HrString(hr));
			return false;
		}
		afterFenceValue_ = 0;
		return true;
	}

	bool Backend::BuildOnly(std::uint32_t a_triangleBudget, std::uint32_t a_maxBuilds, float a_cpuMs)
	{
		RecScope rec_(recorder_, RecOp::BuildOnly, a_triangleBudget, a_maxBuilds, a_cpuMs);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		// (45k) Loading screens: the queued BLAS builds (and due compactions) go out on our own queue
		// with a larger cap; nothing D3D11 is involved (no shared texture, no fence wait on either
		// side), and nothing waits on the CPU. The usual per-submission cap keeps it TDR-safe.
		if (!ready_ || failed_)
			return false;
		const HRESULT removed = device_->GetDeviceRemovedReason();
		if (FAILED(removed))
			return Fail("D3D12 device", removed);
		if (CheckSubmitError())  // (46q)
			return false;
		ApplySubmitMode();
		struct KickOnExit
		{
			Backend* backend;
			~KickOnExit() { backend->KickSubmits(); }
		} kickOnExit{ this };
		CollectRetired();
		const std::uint64_t completed = fence_->GetCompletedValue();
		const std::uint64_t aoCompleted = AOCompleted();  // (46f)
		bool compactionDue = false;
		for (const auto& blas : blas_) {
			if (blas.state == BlasState::Built && blas.buildFence != 0 && blas.buildFence <= completed) {
				compactionDue = true;
				break;
			}
		}
		// (46g) Character shapes created behind a loading / black screen are uploaded here too (no draws needed).
		const bool uploadsDue = !skinUploadQueue_.empty() && SkinAvailable();
		const bool windDue = WindWorkDue();  // (47l) wind meshes made behind a loading screen: uploaded and first built (mean pose) here
		if (buildQueue_.empty() && !compactionDue && !uploadsDue && !windDue)
			return false;
		std::size_t index = kContexts;
		for (std::size_t offset = 0; offset < kContexts; ++offset) {
			const std::size_t candidate = (cursor_ + offset) % kContexts;
			if (ContextFree(contexts_[candidate], completed, aoCompleted)) {
				index = candidate;
				break;
			}
		}
		if (index == kContexts)
			return false;
		CollectCompleted(completed, aoCompleted);  // (50f) in submission order
		auto& context = contexts_[index];
		cursor_ = (index + 1) % kContexts;
		HRESULT hr;
		if (FAILED(hr = context.allocator->Reset()))
			return Fail("command allocator Reset", hr);
		auto* list = context.list.Get();
		if (FAILED(hr = list->Reset(context.allocator.Get(), nullptr)))
			return Fail("command list Reset", hr);
		const std::int64_t buildStart = QpcNow();
		const std::int64_t deadline = buildStart + MsToQpc(a_cpuMs);
		ProcessCompaction(list, completed, a_maxBuilds, deadline);
		const std::uint32_t built = BuildQueued(list, a_triangleBudget, a_maxBuilds, deadline);
		stats_.loadingBuilds += built;
		const std::int64_t buildEnd = QpcNow();
		stats_.cpuBuildMs = static_cast<float>(QpcToMs(buildEnd - buildStart));
		if (uploadsDue) {
			UploadSkinShapes(list, std::max(a_cpuMs * 0.5f, 1.0f));
			// Builds / copies done before anything later on the queue reads them.
			auto barrier = UavBarrier();
			list->ResourceBarrier(1, &barrier);
		}
		if (windDue) {
			// (47l) No wind pose here (nothing is drawn): first builds only, more of them behind loading / black screens.
			RecordWind(list, nullptr, transition_ ? kWindBuildsLoading : kWindBuildsPerFrame, std::max(a_cpuMs * 0.5f, 1.0f));
			if (windRecorded_) {
				auto barrier = UavBarrier();
				list->ResourceBarrier(1, &barrier);
			}
		}
		stats_.cpuSkinMs = static_cast<float>(QpcToMs(QpcNow() - buildEnd));
		if (FAILED(hr = list->Close()))
			return Fail("command list Close", hr);
		if (failed_)
			return false;
		QueueExecute(QueueStep::BuildOnly, list);  // (46q)
		const std::uint64_t doneValue = ++fenceValue_;
		hr = QueueSignal(fence_.Get(), doneValue, "D3D12 queue Signal (build only)");
		KickSubmits();
		if (FAILED(hr))
			return Fail("D3D12 queue Signal", hr);
		d3d12OnlySignal_ = doneValue;
		context.fenceValue = doneValue;
		context.timestampsPending = false;
		context.tsScopes = 0;  // (S3.3 C3) the build-only list is not timed
		context.tsEnded = 0;
		lastSubmitted_ = doneValue;
		for (auto& blas : blas_)
			if (blas.state == BlasState::Built && blas.buildFence == 0)
				blas.buildFence = doneValue;
		return true;
	}

	// ---- (46q) RT: Submit on a Worker Thread -------------------------------------------------------------------------

	bool Backend::SetQueueAssignment(QueueStep a_step, QueueAssignment a_assignment)
	{
		const auto i = static_cast<std::size_t>(a_step);
		if (i >= queueAssignment_.size())
			return false;
		if (a_assignment.type != D3D12_COMMAND_LIST_TYPE_DIRECT || a_assignment.priority != D3D12_COMMAND_QUEUE_PRIORITY_NORMAL) {
			// (S1.4a C2) Only the one DIRECT / NORMAL queue exists: the step keeps it.
			if (!queueAssignmentRefusedLogged_[i]) {
				queueAssignmentRefusedLogged_[i] = true;
				logger::warn("[RayTracing] Queue assignment of step {} (type {}, priority {}) does not exist; the step stays on the direct queue", i,
					static_cast<int>(a_assignment.type), static_cast<int>(a_assignment.priority));
			}
			return false;
		}
		queueAssignment_[i] = a_assignment;
		return true;
	}

	ID3D12CommandQueue* Backend::QueueFor(QueueStep a_step) const
	{
		// (S1.4a C2) Every accepted assignment is DIRECT / NORMAL (SetQueueAssignment): the one queue.
		(void)a_step;
		return queue_.Get();
	}

	HRESULT Backend::QueueExecute(QueueStep a_step, ID3D12CommandList* a_list)
	{
		if (!submitOn_) {
			QueueFor(a_step)->ExecuteCommandLists(1, &a_list);
			return S_OK;
		}
		submitStaged_.push_back(SubmitOp{ SubmitOp::Kind::Execute, a_list, nullptr, 0, "D3D12 ExecuteCommandLists" });
		return S_OK;
	}

	HRESULT Backend::QueueSignal(ID3D12Fence* a_fence, std::uint64_t a_value, const char* a_what)
	{
		if (!submitOn_)
			return queue_->Signal(a_fence, a_value);
		submitStaged_.push_back(SubmitOp{ SubmitOp::Kind::Signal, nullptr, a_fence, a_value, a_what });
		return S_OK;
	}

	HRESULT Backend::QueueWait(ID3D12Fence* a_fence, std::uint64_t a_value, const char* a_what)
	{
		if (!submitOn_)
			return queue_->Wait(a_fence, a_value);
		submitStaged_.push_back(SubmitOp{ SubmitOp::Kind::Wait, nullptr, a_fence, a_value, a_what });
		return S_OK;
	}

	void Backend::KickSubmits()
	{
		if (submitStaged_.empty())
			return;
		if (!submitThread_.joinable() || !queue_) {
			// No thread (cannot happen while submitOn_): the calls go out right here, in order.
			for (const auto& op : submitStaged_) {
				if (!queue_)
					break;
				HRESULT hr = S_OK;
				switch (op.kind) {
				case SubmitOp::Kind::Execute:
					{
						ID3D12CommandList* lists[] = { op.list };
						queue_->ExecuteCommandLists(1, lists);
						break;
					}
				case SubmitOp::Kind::Signal:
					hr = queue_->Signal(op.fence, op.value);
					if (FAILED(hr))
						SignalFromCpu(op);
					break;
				case SubmitOp::Kind::Wait:
					hr = queue_->Wait(op.fence, op.value);
					break;
				}
				if (FAILED(hr)) {
					std::scoped_lock lock(submitMutex_);
					if (SUCCEEDED(submitError_)) {
						submitError_ = hr;
						submitErrorWhat_ = op.what;
					}
				}
			}
			submitStaged_.clear();
			return;
		}
		SubmitBatch batch;
		batch.ops.swap(submitStaged_);
		batch.kickQpc = QpcNow();
		{
			std::scoped_lock lock(submitMutex_);
			submitQueue_.push_back(std::move(batch));
		}
		submitCv_.notify_one();
	}

	void Backend::SignalFromCpu(const SubmitOp& a_op)
	{
		// (46q) Last resort for a queue Signal that failed on the submit thread (device removed / out of memory): the D3D11 queue may
		// already wait (GPU-side) for this value, issued before the hand-over. The value is set from the CPU so that wait ends; the
		// feature then turns itself off (CheckSubmitError at the next recording step). A frame may show stale shadows; no GPU hang.
		if (!a_op.fence || a_op.fence->GetCompletedValue() >= a_op.value)
			return;
		const HRESULT hr = a_op.fence->Signal(a_op.value);
		logger::error("[RayTracing] Submit thread: {} failed; fence value {} set from the CPU ({})", a_op.what, a_op.value, SUCCEEDED(hr) ? "ok" : HrString(hr));
	}

	void Backend::StopSubmitThread()
	{
		if (!submitThread_.joinable()) {
			KickSubmits();  // runs them right here (no thread)
			submitOn_ = false;
			return;
		}
		KickSubmits();
		{
			std::scoped_lock lock(submitMutex_);
			submitStop_ = true;
		}
		submitCv_.notify_all();
		submitThread_.join();  // the thread executes everything handed over before it ends
		std::scoped_lock lock(submitMutex_);
		submitStop_ = false;
		submitBusy_ = false;
		submitQueue_.clear();
		submitOn_ = false;
	}

	void Backend::SubmitThreadMain()
	{
		SetThreadDescription(GetCurrentThread(), L"CS RT Submit");
		// Mostly asleep; when the render thread hands a batch over it should go out at once (the game's queue waits for it).
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
		std::unique_lock lock(submitMutex_);
		for (;;) {
			submitCv_.wait(lock, [this] { return submitStop_ || !submitQueue_.empty(); });
			if (submitQueue_.empty()) {
				if (submitStop_)
					break;
				continue;
			}
			SubmitBatch batch = std::move(submitQueue_.front());
			submitQueue_.pop_front();
			submitBusy_ = true;
			submitBusyKickQpc_ = batch.kickQpc;
			ID3D12CommandQueue* queue = queue_.Get();  // released only after this thread is joined (Shutdown)
			lock.unlock();
			const std::int64_t start = QpcNow();
			float maxCall = 0.0f;
			HRESULT error = S_OK;
			const char* errorWhat = "";
			for (const auto& op : batch.ops) {
				if (!queue)
					break;
				const std::int64_t callStart = QpcNow();
				HRESULT hr = S_OK;
				switch (op.kind) {
				case SubmitOp::Kind::Execute:
					{
						ID3D12CommandList* lists[] = { op.list };
						queue->ExecuteCommandLists(1, lists);
						break;
					}
				case SubmitOp::Kind::Signal:
					hr = queue->Signal(op.fence, op.value);
					if (FAILED(hr))
						SignalFromCpu(op);  // the D3D11 queue may already wait for this value (GPU-side): never leave it waiting
					break;
				case SubmitOp::Kind::Wait:
					hr = queue->Wait(op.fence, op.value);
					break;
				}
				maxCall = std::max(maxCall, static_cast<float>(QpcToMs(QpcNow() - callStart)));
				if (FAILED(hr) && SUCCEEDED(error)) {
					error = hr;
					errorWhat = op.what;
				}
			}
			const std::int64_t end = QpcNow();
			lock.lock();
			submitBusy_ = false;
			auto& s = submitSample_;
			++s.batches;
			const float batchMs = static_cast<float>(QpcToMs(end - start));
			const float lagMs = static_cast<float>(QpcToMs(start - batch.kickQpc));
			s.maxBatchMs = std::max(s.maxBatchMs, batchMs);
			s.lastLagMs = lagMs;
			s.maxLagMs = std::max(s.maxLagMs, lagMs);
			s.maxCallMs = std::max(s.maxCallMs, maxCall);
			if (FAILED(error) && SUCCEEDED(submitError_)) {
				submitError_ = error;
				submitErrorWhat_ = errorWhat;
			}
		}
	}

	void Backend::ApplySubmitMode()
	{
		// (47m) Always wanted (the setting is gone); the render-thread mode stays only as the fallback when the thread cannot start.
		if (prepared_ || submitOn_)
			return;
		if (submitThreadFailed_ || !queue_)
			return;
		if (!submitThread_.joinable()) {
			try {
				submitThread_ = std::thread(&Backend::SubmitThreadMain, this);
			} catch (const std::exception& e) {
				submitThreadFailed_ = true;
				logger::warn("[RayTracing] Submit on a Worker Thread unavailable: could not start the thread ({}); calls stay on the render thread", e.what());
				return;
			}
		}
		submitOn_ = true;
		logger::info("[RayTracing] Submit on a Worker Thread: on");
	}

	bool Backend::CheckSubmitError()
	{
		HRESULT hr = S_OK;
		std::string what;
		{
			std::scoped_lock lock(submitMutex_);
			// (46q) Watchdog: a batch handed over more than 1 s ago and not finished (a D3D12 call stuck): logged once per stall.
			const std::int64_t oldest = !submitQueue_.empty() ? submitQueue_.front().kickQpc : (submitBusy_ ? submitBusyKickQpc_ : 0);
			if (oldest != 0 && QpcToMs(QpcNow() - oldest) > 1000.0) {
				if (!submitStallLogged_) {
					submitStallLogged_ = true;
					logger::warn("[RayTracing] Submit on a Worker Thread: a batch handed over {:.0f} ms ago has not gone out yet ({} queued)",
						QpcToMs(QpcNow() - oldest), submitQueue_.size());
				}
			} else
				submitStallLogged_ = false;
			if (SUCCEEDED(submitError_))
				return false;
			hr = submitError_;
			what = submitErrorWhat_;
			submitError_ = S_OK;
		}
		Fail(std::format("{} (submit thread)", what), hr);
		return true;
	}

	bool Backend::EnsureWorkerLists(CommandContext& a_context)
	{
		if (a_context.prepAllocator && a_context.tlasList)
			return true;
		if (!device_)
			return false;
		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12GraphicsCommandList> list;
		ComPtr<ID3D12GraphicsCommandList4> list4;
		if (FAILED(device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
			FAILED(device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, a_context.allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
			FAILED(list.As(&list4))) {
			logger::warn("[RayTracing] Submit on a Worker Thread: could not create a command list; Early Prep is skipped on that context");
			return false;
		}
		list4->Close();
		Util::Dred::Name(allocator.Get(), "CS RayTracing prep allocator");  // (53af) E.
		Util::Dred::Name(list4.Get(), "CS RayTracing list (TLAS / early prep)");
		a_context.prepAllocator = allocator;
		a_context.tlasList = list4;
		return true;
	}

	Backend::SubmitSample Backend::TakeSubmitSample()
	{
		RecScope rec_(recorder_, RecOp::TakeSubmitSample);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		std::scoped_lock lock(submitMutex_);
		SubmitSample s = submitSample_;
		submitSample_ = {};
		return s;
	}

	// ---- (46q) Builds budgeted by GPU time (always, 47m) ----------------------------------------------------------------

	std::uint32_t Backend::StaticTriangleBudget(std::uint32_t a_default)
	{
		constexpr double kDefaultMsPerTri = 8.0e-6;  // 8 ms per million: about 1 ms for the 46p default batch
		constexpr double kMinTriangles = 16384.0;     // always some progress
		const double perTri = msPerTriEma_ > 0.0 ? msPerTriEma_ : kDefaultMsPerTri;
		const double upper = std::max(static_cast<double>(a_default), kMinTriangles);
		const double triangles = std::clamp(static_cast<double>(kBudgetGpuMs) / perTri, kMinTriangles, upper);
		budget_.triBudget = static_cast<std::uint32_t>(triangles);
		return budget_.triBudget;
	}

	void Backend::LearnBuildCost(float a_prepMs, const Util::FrameTrace::RtPrepWork& a_work)
	{
		if (!a_work.valid || !std::isfinite(a_prepMs) || a_prepMs < 0.0f || a_prepMs > 1000.0f)
			return;  // (46q) a wrapped / garbage timestamp pair does not feed the model
		if (a_work.windBuilds > 0)
			return;  // (47l) wind first builds are not static triangles: such a submission feeds neither the base nor the per-triangle cost
		// (47l) Wind refits run on (nearly) every submission: they are part of the base, with or without static builds.
		const std::uint64_t triangles = a_work.buildTriangles + a_work.groupTriangles;
		if (triangles == 0 && a_work.compactions == 0) {
			prepBaseEma_ = prepBaseEma_ < 0.0 ? a_prepMs : prepBaseEma_ * 0.9 + a_prepMs * 0.1;
		} else if (triangles >= 4096 && prepBaseEma_ >= 0.0) {
			double sample = std::max(static_cast<double>(a_prepMs) - prepBaseEma_, 0.0) / static_cast<double>(triangles);
			sample = std::clamp(sample, 5.0e-7, 2.0e-4);
			if (msPerTriEma_ > 0.0)
				sample = std::clamp(sample, msPerTriEma_ * 0.25, msPerTriEma_ * 4.0);  // one paging-slowed frame does not set it
			msPerTriEma_ = msPerTriEma_ < 0.0 ? sample : msPerTriEma_ * 0.75 + sample * 0.25;
		}
		budget_.msPerMillionTris = msPerTriEma_ > 0.0 ? static_cast<float>(msPerTriEma_ * 1.0e6) : -1.0f;
		budget_.prepBaseMs = static_cast<float>(prepBaseEma_);
	}

	void Backend::ReleaseUnseenSkinGroups()
	{
		skinGroupFrame_.clear();
		const std::int64_t now = QpcNow();
		const std::int64_t grace = MsToQpc(kGroupGraceMs);
		std::uint32_t kept = 0;
		for (std::size_t g = 0; g < skinGroups_.size();) {
			auto& group = skinGroups_[g];
			group.seen = false;
			if (group.lastSeenQpc != 0 && now - group.lastSeenQpc < grace) {
				++kept;
				++g;
				continue;
			}
			ReleaseSkinGroup(group);
			skinGroups_[g] = std::move(skinGroups_.back());
			skinGroups_.pop_back();
		}
		budget_.groupsKept = kept;
	}
}

namespace RayTracingRT
{
	std::string Backend::WorldSheetStatus() const
	{
		// (fix54m F2) Menu: how many live world cut-out shapes are two-sheet cloths, and the largest measured gap since the start.
		const std::uint32_t maxByte = worldSheetMaxByte_.load(std::memory_order_relaxed);
		const float gap = maxByte >= RayTracingSheets::kWorldSheetByteBase ?
		                      static_cast<float>(maxByte - RayTracingSheets::kWorldSheetByteBase) * RayTracingSheets::kWorldSheetGapCap / static_cast<float>(255u - RayTracingSheets::kWorldSheetByteBase) :
		                      0.0f;
		return std::format("Own Reversed Sheet: {} of {} loaded cut-out shapes are two-sheet cloths (largest gap {:.2f} u since the start).", worldSheetLive_[1],
			worldSheetLive_[0] + worldSheetLive_[1], gap);
	}
}
