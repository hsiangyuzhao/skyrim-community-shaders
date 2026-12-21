// (54e) S0.4 device self-test (spec-s04 §4 "Self-test", Q0-4): a device and pipeline check on the real GPU, not a picture check.
//
//   - every RT root signature as serialized at its creation: its size in DWORDs computed from the blob (deserialized; the D3D12 root
//     signature cost rules: a descriptor table 1 DWORD, a root CBV / SRV / UAV 2, root constants 1 per 32-bit value, static samplers 0),
//     <= kMaxRootSignatureDwords (64; 50b lost point-light shadows to a 66-DWORD signature the driver refused);
//   - every RT pipeline state the Backend makes (the lazily made capture / debug variants created here and dropped);
//   - every shared-texture kind the Backend makes (format and D3D11 / D3D12 writer as in production), a 64 x 64 one created on this device
//     and dropped, and the live shared resources listed;
//   - a known-answer trace: a one-triangle BLAS, a one-instance TLAS (translated), SelfTestCS: one ray that must hit at t = 10 (within 1e-4
//     relative) and one that must miss. The same inline ray-query path the traces use (DXR 1.1, RayQuery in a compute shader).
// Precedent: graphics drivers' and engines' start-up capability probes (UE's RHI feature-level checks, NVIDIA's DXR samples' device checks); here
// the probe also exercises the exact objects the traces use. Its resources are its own (own allocator, list, fence) and released before it returns.

#include "Backend.h"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstring>
#include <format>

#include "RayTracing/SelfTestCS.dxil.h"  // generated at build time from Shaders/SelfTestCS.hlsl (CMakeLists.txt)

namespace RayTracingRT
{
	namespace
	{
		std::string HrString(HRESULT a_hr) { return std::format("0x{:08X}", static_cast<std::uint32_t>(a_hr)); }

		std::uint32_t RootSignatureDwords(const D3D12_ROOT_SIGNATURE_DESC& a_desc)
		{
			std::uint32_t dwords = 0;
			for (UINT i = 0; i < a_desc.NumParameters; ++i) {
				const auto& p = a_desc.pParameters[i];
				switch (p.ParameterType) {
				case D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE: dwords += 1; break;
				case D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS: dwords += p.Constants.Num32BitValues; break;
				default: dwords += 2; break;  // root CBV / SRV / UAV (a GPU virtual address)
				}
			}
			return dwords;
		}
	}

	void Backend::NoteRootSignature(const char* a_name, ID3DBlob* a_blob)
	{
		if (!a_blob)
			return;
		RootSigNote note;
		note.name = a_name;
		note.bytes = a_blob->GetBufferSize();
		ComPtr<ID3D12RootSignatureDeserializer> deserializer;
		if (SUCCEEDED(D3D12CreateRootSignatureDeserializer(a_blob->GetBufferPointer(), a_blob->GetBufferSize(), IID_PPV_ARGS(&deserializer))) && deserializer)
			note.dwords = RootSignatureDwords(*deserializer->GetRootSignatureDesc());
		else
			note.dwords = UINT32_MAX;  // could not be read back: the self-test fails it
		for (auto& n : rootSigNotes_) {
			if (n.name == note.name) {
				n = note;
				return;
			}
		}
		rootSigNotes_.push_back(note);
	}

	std::string SelfTestReport::Text() const
	{
		std::string s = std::format("Ray Tracing self-test: {} ({:.1f} ms on this thread: background start {:.1f}, shared textures {:.1f}, trace {:.1f}){}\n", passed ? "passed" : "FAILED", ms,
			msLazyPipelines, msResources, msTrace, passed ? "" : " -- " + failure);
		s += "  root signatures (DWORDs of 64, from the serialized blob):";
		for (const auto& r : rootSignatures)
			s += std::format(" {} {}{}", r.name, r.dwords == UINT32_MAX ? std::string("?") : std::to_string(r.dwords), r.ok ? "" : " (FAIL)");
		s += "\n  pipeline states:";
		std::uint32_t pipelinesOk = 0;
		for (const auto& p : pipelines)
			pipelinesOk += p.ok ? 1u : 0u;
		s += std::format(" {} of {} created", pipelinesOk, pipelines.size());
		if (lazyPending)
			s += " (the 8 made on first use: still being checked in the background)";
		for (const auto& p : pipelines)
			if (!p.ok)
				s += std::format("; {} FAILED{}", p.name, p.note.empty() ? "" : " (" + p.note + ")");
		s += "\n  shared textures / resources:";
		for (const auto& r : resources)
			s += std::format(" {}{}{};", r.name, r.ok ? "" : " FAILED", r.note.empty() ? "" : " (" + r.note + ")");
		s += std::format("\n  known-answer trace: {}; hit ray: flag {} t {:.6f} (expected 1, 10.000000) {}; miss ray: flag {} {}\n", traceRan ? "ran" : "did not run",
			hitFlag, hitT, hitOk ? "ok" : "WRONG", missFlag, missOk ? "ok" : "WRONG");
		return s;
	}

	SelfTestReport Backend::SelfTest()
	{
		SelfTestReport report;
		report.ran = true;
		const auto start = std::chrono::steady_clock::now();
		auto fail = [&](const std::string& a_reason) {
			if (report.failure.empty())
				report.failure = a_reason;
		};
		auto finish = [&]() {
			report.passed = report.failure.empty();
			report.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			return report;
		};
		if (!ready_ || !device_ || !queue_) {
			fail("the D3D12 side is not running");
			return finish();
		}

		// 1. Root signatures: each as serialized at its creation, and the object made from it.
		const std::pair<const char*, ID3D12RootSignature*> roots[] = { { "sun", rootSignature_.Get() }, { "point", pointRootSignature_.Get() },
			{ "ao", aoRootSignature_.Get() }, { "reflect", reflectRootSignature_.Get() }, { "fog", fogRootSignature_.Get() }, { "skin", skinRootSignature_.Get() },
			{ "skin-merged", skinMergedRootSignature_.Get() },  // (S1.4a C4)
			{ "wind", windRootSignature_.Get() } };
		for (const auto& [name, object] : roots) {
			SelfTestReport::RootSignature r;
			r.name = name;
			const auto note = std::find_if(rootSigNotes_.begin(), rootSigNotes_.end(), [&](const RootSigNote& n) { return n.name == name; });
			if (note == rootSigNotes_.end()) {
				fail(std::format("the {} root signature was never serialized", name));
			} else {
				r.dwords = note->dwords;
				r.bytes = note->bytes;
				if (note->dwords == UINT32_MAX)
					fail(std::format("the {} root signature could not be read back", name));
				else if (note->dwords > kMaxRootSignatureDwords)
					fail(std::format("the {} root signature is {} DWORDs (limit {})", name, note->dwords, kMaxRootSignatureDwords));
				else if (!object)
					fail(std::format("the {} root signature was not created", name));
				else
					r.ok = true;
			}
			report.rootSignatures.push_back(r);
		}

		// 2. Pipeline states: the ones made at Initialize, then the lazily made ones (created here when not made yet, then dropped).
		const std::pair<const char*, ID3D12PipelineState*> pipelines[] = { { "sun", pipeline_.Get() }, { "sun cut-outs", alphaPipeline_.Get() },
			{ "sun characters", charPipeline_.Get() }, { "sun characters cut-outs", charAlphaPipeline_.Get() }, { "sun new rules", sunRulesPipeline_[0].Get() },
			{ "sun new rules cut-outs", sunRulesPipeline_[1].Get() }, { "sun new rules characters", sunRulesPipeline_[2].Get() },
			{ "sun new rules characters cut-outs", sunRulesPipeline_[3].Get() }, { "skinning", skinPipeline_.Get() },
			{ "skin surface", normals_.pipeline.Get() }, { "skinning merged", skinMergedPipeline_.Get() }, { "skin surface merged", surfaceMergedPipeline_.Get() }, // (S1.4a C4)
			{ "point", pointPipeline_.Get() }, { "point cut-outs", pointAlphaPipeline_.Get() }, { "point new rules", pointRulesPipeline_[0].Get() },
			{ "point new rules cut-outs", pointRulesPipeline_[1].Get() },
			{ "hair", hairPipeline_.Get() }, { "hair new rules", hairRulesPipeline_.Get() }, { "ao", aoPipeline_.Get() }, { "ao cut-outs", aoAlphaPipeline_.Get() }, { "ao new rules", aoRulesPipeline_[0].Get() }, { "ao new rules cut-outs", aoRulesPipeline_[1].Get() },
			{ "reflect", reflectPipeline_.Get() },
			{ "reflect cut-outs", reflectAlphaPipeline_.Get() }, { "reflect materials", reflectMatPipeline_.Get() },
			{ "reflect materials cut-outs", reflectMatAlphaPipeline_.Get() }, { "reflect new rules", reflectRulesPipeline_[0].Get() },
			{ "reflect new rules cut-outs", reflectRulesPipeline_[1].Get() }, { "reflect new rules materials", reflectRulesPipeline_[2].Get() },
			{ "reflect new rules materials cut-outs", reflectRulesPipeline_[3].Get() }, { "fog sun", fogSunPipeline_.Get() }, { "fog sun cut-outs", fogSunAlphaPipeline_.Get() },
			{ "fog lights", fogLightPipeline_.Get() }, { "fog lights cut-outs", fogLightAlphaPipeline_.Get() }, 
			{ "fog water", fogWaterPipeline_.Get() }, { "fog water cut-outs", fogWaterAlphaPipeline_.Get() },  // (R8) Water This Frame
			{ "wind", windPipeline_.Get() } };
		for (const auto& [name, object] : pipelines) {
			report.pipelines.push_back({ name, object != nullptr, object ? "" : "not created at start" });
			if (!object)
				fail(std::format("the {} pipeline state was not created", name));
		}
		auto phase = [](std::chrono::steady_clock::time_point a_since) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - a_since).count(); };
		auto mark = std::chrono::steady_clock::now();
		// The lazily made ones on a worker thread (seconds of driver compilation; SelfTestCollect merges them).
		// (54e review F4) A detached thread, never waited for: when the previous background part is still running (the menu blocks this), it
		// is reused instead of starting another.
		if (!SelfTestBusy()) {
			auto state = std::make_shared<SelfTestLazyState>();
			auto lazy = [state, job = SelfTestLazyJob()]() {
				state->items = job();
				state->done.store(true, std::memory_order_release);
			};
			if (psoSubmit)
				psoSubmit(1000.0, "ray tracing self-test pipelines", std::move(lazy));  // (54o) the plugin: a task of the one compile queue
#ifndef SKYRIM
			else
				std::thread(std::move(lazy)).detach();  // the tools (screplay selftest-device): a thread of their own
#else
			else
				lazy();  // the plugin always sets psoSubmit (Hooks.cpp); should it not: here
#endif
			selfTestLazy_ = std::move(state);
		}
		report.lazyPending = true;
		report.msLazyPipelines = phase(mark);

		// 3. Shared textures: every kind the Backend makes (format, which API writes it), one 64 x 64 on this device; then the live ones.
		mark = std::chrono::steady_clock::now();
		{
			struct Kind
			{
				const char* name;
				DXGI_FORMAT format;
				bool d3d11Store, d3d12Store;
				DXGI_FORMAT fallback;  // production's own fallback format (UNKNOWN = none)
			};
			const Kind kinds[] = { { "depth mask", kDepthMaskFormat, true, false, DXGI_FORMAT_UNKNOWN }, { "visibility", kVisibilityFormat, false, true, DXGI_FORMAT_UNKNOWN },
				{ "point lights", kPointFormat, false, true, DXGI_FORMAT_UNKNOWN }, { "point water distance", kPointWaterDistFormat, true, false, DXGI_FORMAT_UNKNOWN },
				{ "hair layer", kHairLayerFormat, false, true, DXGI_FORMAT_UNKNOWN }, { "rtao", kAOFormat16, false, true, kAOFormat8 },
				{ "reflections (D3D11 write)", kReflectFormat, true, false, DXGI_FORMAT_UNKNOWN }, { "reflections (D3D12 write)", kReflectFormat, false, true, DXGI_FORMAT_UNKNOWN },
				{ "water surface (R8)", kWaterSurfaceFormat, true, false, DXGI_FORMAT_UNKNOWN }, { "water own lights (R8)", kWaterOwnFormat, false, true, DXGI_FORMAT_UNKNOWN },
				{ "debug pixel", DXGI_FORMAT_R32G32_UINT, true, true, DXGI_FORMAT_R32G32B32A32_UINT } };
			for (const auto& k : kinds) {
				SharedTexture probe;
				bool made = CreateSharedTexture(64, 64, k.format, k.d3d11Store, k.d3d12Store, probe, "RayTracing self-test", false);
				std::string note = std::format("format {}", static_cast<int>(k.format));
				if (!made && k.fallback != DXGI_FORMAT_UNKNOWN) {
					probe = {};
					made = CreateSharedTexture(64, 64, k.fallback, k.d3d11Store, k.d3d12Store, probe, "RayTracing self-test", false);
					note = std::format("format {} (the fallback, as production)", static_cast<int>(k.fallback));
				}
				report.resources.push_back({ k.name, made, note });
				if (!made)
					fail(std::format("the {} shared texture could not be created ({})", k.name, lastSharedError_));
			}
			std::uint32_t live = 0;
			bool liveOk = true;
			ForEachD3D11Resource([&](std::string_view, ID3D11Resource* a_resource) {
				++live;
				liveOk = liveOk && a_resource != nullptr;
			});
			report.resources.push_back({ "live shared resources", liveOk, std::format("{} present", live) });
			if (!liveOk)
				fail("a live shared resource is missing its D3D11 side");
			// (S3.3 C3) The timestamp heap and its read-back (Schedule::TsLayout): diagnostics only (the Backend runs without them), reported.
			const std::uint64_t readbackBytes = timestampReadback_ ? timestampReadback_->GetDesc().Width : 0;
			report.resources.push_back({ "timestamps", timestampHeap_ && readbackBytes == sizeof(std::uint64_t) * Schedule::TsLayout::Total(kContexts),
				std::format("{} queries, read-back {} bytes", timestampHeap_ ? Schedule::TsLayout::Total(kContexts) : 0, readbackBytes) });
		}

		report.msResources = phase(mark);
		// 4. The known-answer trace.
		mark = std::chrono::steady_clock::now();
		RunKnownAnswerTrace(report);
		report.msTrace = phase(mark);
		if (report.knownAnswerPending) {
			report.lazyPending = true;  // (54r F4) its pipeline is in the compile queue: the trace runs once it is in (SelfTestCollect)
			return finish();
		}
		KnownAnswerVerdict(report);
		return finish();
	}

	void Backend::KnownAnswerVerdict(SelfTestReport& io_report)
	{
		auto fail = [&](const std::string& a_reason) {
			if (io_report.failure.empty())
				io_report.failure = a_reason;
		};
		if (!io_report.traceRan)
			fail(io_report.failure.empty() ? "the known-answer trace did not run" : io_report.failure);
		else if (!io_report.hitOk)
			fail(std::format("the known-answer hit ray returned flag {} t {} (expected a hit at 10)", io_report.hitFlag, io_report.hitT));
		else if (!io_report.missOk)
			fail(std::format("the known-answer miss ray returned flag {} (expected a miss)", io_report.missFlag));
	}

	bool Backend::SelfTestCollect(SelfTestReport& io_report, bool a_wait)
	{
		if (!io_report.lazyPending)
			return true;
		if (selfTestLazy_) {
			if (!selfTestLazy_->done.load(std::memory_order_acquire)) {
				if (!a_wait)
					return false;
				while (!selfTestLazy_->done.load(std::memory_order_acquire))  // a_wait: tools only (screplay selftest-device)
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
			}
			const auto items = std::move(selfTestLazy_->items);
			selfTestLazy_.reset();
			for (const auto& item : items) {
				io_report.pipelines.push_back(item);
				if (!item.ok && io_report.failure.empty())
					io_report.failure = std::format("the {} pipeline state was not created ({})", item.name, item.note);
			}
		}
		if (io_report.knownAnswerPending) {
			// (54r F4) The known-answer trace once its pipeline is in (one check per call; the tools make it at once and never get here).
			RunKnownAnswerTrace(io_report);
			while (io_report.knownAnswerPending && a_wait) {
				std::this_thread::sleep_for(std::chrono::milliseconds(5));
				RunKnownAnswerTrace(io_report);
			}
			if (io_report.knownAnswerPending)
				return false;
			KnownAnswerVerdict(io_report);
		}
		io_report.lazyPending = false;
		io_report.passed = io_report.failure.empty();
		return true;
	}

	void Backend::RunKnownAnswerTrace(SelfTestReport& io_report)
	{
		auto failed = [&](const std::string& a_what, HRESULT a_hr) {
			if (io_report.failure.empty())
				io_report.failure = std::format("known-answer trace: {} ({})", a_what, HrString(a_hr));
		};
		HRESULT hr = S_OK;
		// Root signature: t0 the TLAS (root SRV), u0 the output (root UAV): 4 DWORDs.
		D3D12_ROOT_PARAMETER params[2]{};
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[0].Descriptor.ShaderRegister = 0;
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[1].Descriptor.ShaderRegister = 0;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.NumParameters = 2;
		rootDesc.pParameters = params;
		ComPtr<ID3DBlob> blob, error;
		ComPtr<ID3D12RootSignature> root;
		if (FAILED(hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error)))
			return failed("root signature serialization", hr);
		NoteRootSignature("self-test", blob.Get());
		// (54r F4) Root signature and pipeline state through the diagnostic entry: tasks of the compile queue, never made on this thread (the
		// render thread: Run Self-Test Again in play). Not in yet: the trace runs on a later frame (SelfTestCollect).
		const DiagReady rootReady = DiagnosticRootSig(knownAnswerJobs_[0], knownAnswerRoot_, blob.Get(), "self-test root");
		if (rootReady == DiagReady::kPending) {
			io_report.knownAnswerPending = true;
			return;
		}
		if (rootReady == DiagReady::kFailed)
			return failed("CreateRootSignature", knownAnswerJobs_[0] ? knownAnswerJobs_[0]->hr : E_FAIL);
		root = knownAnswerRoot_;
		{
			const auto note = std::find_if(rootSigNotes_.begin(), rootSigNotes_.end(), [](const RootSigNote& n) { return n.name == "self-test"; });
			SelfTestReport::RootSignature r;
			r.name = "self-test";
			r.dwords = note != rootSigNotes_.end() ? note->dwords : UINT32_MAX;
			r.bytes = note != rootSigNotes_.end() ? note->bytes : 0;
			r.ok = r.dwords <= kMaxRootSignatureDwords;
			io_report.rootSignatures.push_back(r);
		}
		ComPtr<ID3D12PipelineState> pso;
		{
			const DiagReady psoReady = DiagnosticPso(knownAnswerJobs_[1], knownAnswerPso_, root.Get(), g_SelfTestCS, sizeof(g_SelfTestCS), "self-test");
			if (psoReady == DiagReady::kPending) {
				io_report.rootSignatures.pop_back();  // reported again with the trace
				io_report.knownAnswerPending = true;
				return;
			}
			if (psoReady == DiagReady::kFailed)
				return failed("the self-test shader was rejected by the driver", knownAnswerJobs_[1] ? knownAnswerJobs_[1]->hr : E_FAIL);
			pso = knownAnswerPso_;
		}
		io_report.knownAnswerPending = false;
		io_report.pipelines.push_back({ "self-test", true, "" });

		// Geometry: one triangle (vertex buffer: 3 x float3), the instance translated by (2, 3, 4) (identity rotation).
		const float vertices[9] = { 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f };
		auto vb = CreateBuffer(sizeof(vertices), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
		auto instanceBuffer = CreateBuffer(sizeof(D3D12_RAYTRACING_INSTANCE_DESC), D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
		if (!vb || !instanceBuffer)
			return failed("upload buffers", E_OUTOFMEMORY);
		void* mapped = nullptr;
		if (FAILED(hr = vb->Map(0, nullptr, &mapped)) || !mapped)
			return failed("Map (vertices)", hr);
		std::memcpy(mapped, vertices, sizeof(vertices));
		vb->Unmap(0, nullptr);

		D3D12_RAYTRACING_GEOMETRY_DESC geometry{};
		geometry.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
		geometry.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
		geometry.Triangles.VertexBuffer.StartAddress = vb->GetGPUVirtualAddress();
		geometry.Triangles.VertexBuffer.StrideInBytes = 12;
		geometry.Triangles.VertexCount = 3;
		geometry.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS blasInputs{};
		blasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
		blasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
		blasInputs.NumDescs = 1;
		blasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		blasInputs.pGeometryDescs = &geometry;
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO blasInfo{};
		device_->GetRaytracingAccelerationStructurePrebuildInfo(&blasInputs, &blasInfo);
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tlasInputs{};
		tlasInputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
		tlasInputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
		tlasInputs.NumDescs = 1;
		tlasInputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		tlasInputs.InstanceDescs = instanceBuffer->GetGPUVirtualAddress();
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tlasInfo{};
		device_->GetRaytracingAccelerationStructurePrebuildInfo(&tlasInputs, &tlasInfo);
		if (blasInfo.ResultDataMaxSizeInBytes == 0 || tlasInfo.ResultDataMaxSizeInBytes == 0)
			return failed("acceleration-structure prebuild info", E_FAIL);
		auto align = [](std::uint64_t a_v) { return (a_v + 255) & ~255ull; };
		auto blas = CreateBuffer(align(blasInfo.ResultDataMaxSizeInBytes), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true);
		auto tlas = CreateBuffer(align(tlasInfo.ResultDataMaxSizeInBytes), D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE, true);
		auto scratch = CreateBuffer(align(std::max(blasInfo.ScratchDataSizeInBytes, tlasInfo.ScratchDataSizeInBytes)), D3D12_HEAP_TYPE_DEFAULT,
			D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
		auto output = CreateBuffer(256, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true);
		auto readback = CreateBuffer(256, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_STATE_COPY_DEST, false);
		if (!blas || !tlas || !scratch || !output || !readback)
			return failed("acceleration-structure / output buffers", E_OUTOFMEMORY);
		{
			D3D12_RAYTRACING_INSTANCE_DESC instance{};
			instance.Transform[0][0] = 1.0f;
			instance.Transform[1][1] = 1.0f;
			instance.Transform[2][2] = 1.0f;
			instance.Transform[0][3] = 2.0f;
			instance.Transform[1][3] = 3.0f;
			instance.Transform[2][3] = 4.0f;
			instance.InstanceMask = 0xFF;
			instance.AccelerationStructure = blas->GetGPUVirtualAddress();
			if (FAILED(hr = instanceBuffer->Map(0, nullptr, &mapped)) || !mapped)
				return failed("Map (instance)", hr);
			std::memcpy(mapped, &instance, sizeof(instance));
			instanceBuffer->Unmap(0, nullptr);
		}

		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12GraphicsCommandList4> list;
		ComPtr<ID3D12Fence> fence;
		if (FAILED(hr = device_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator))) ||
			FAILED(hr = device_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list))) ||
			FAILED(hr = device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))))
			return failed("command list / fence", hr);
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC build{};
		build.Inputs = blasInputs;
		build.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
		build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
		list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
		D3D12_RESOURCE_BARRIER uav{};
		uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		uav.UAV.pResource = nullptr;  // (54e review F3) every UAV: the BLAS and the scratch buffer the TLAS build reuses
		list->ResourceBarrier(1, &uav);
		build = {};
		build.Inputs = tlasInputs;
		build.DestAccelerationStructureData = tlas->GetGPUVirtualAddress();
		build.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
		list->BuildRaytracingAccelerationStructure(&build, 0, nullptr);
		uav.UAV.pResource = tlas.Get();
		list->ResourceBarrier(1, &uav);
		list->SetComputeRootSignature(root.Get());
		list->SetPipelineState(pso.Get());
		list->SetComputeRootShaderResourceView(0, tlas->GetGPUVirtualAddress());
		list->SetComputeRootUnorderedAccessView(1, output->GetGPUVirtualAddress());
		list->Dispatch(1, 1, 1);
		D3D12_RESOURCE_BARRIER toCopy{};
		toCopy.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		toCopy.Transition.pResource = output.Get();
		toCopy.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
		toCopy.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		toCopy.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		list->ResourceBarrier(1, &toCopy);
		list->CopyBufferRegion(readback.Get(), 0, output.Get(), 0, 16);
		if (FAILED(hr = list->Close()))
			return failed("Close", hr);
		ID3D12CommandList* lists[] = { list.Get() };
		queue_->ExecuteCommandLists(1, lists);
		// (54e review F3) Once submitted, the GPU may still use these objects when the wait below fails (Signal failed, or the 5 s timeout):
		// they are then deliberately leaked (a few KB, once) instead of released under the running work (a page fault would remove the device).
		auto leakInFlight = [&](const char* a_why) {
			for (auto* r : { vb.Get(), instanceBuffer.Get(), blas.Get(), tlas.Get(), scratch.Get(), output.Get(), readback.Get() })
				if (r)
					r->AddRef();
			allocator->AddRef();
			list->AddRef();
			pso->AddRef();
			root->AddRef();
			fence->AddRef();
			logger::warn("[RayTracing] Self-test: {}: its GPU objects may still be in use and are left allocated (not released)", a_why);
		};
		if (FAILED(hr = queue_->Signal(fence.Get(), 1))) {
			leakInFlight("Signal failed");
			return failed("Signal", hr);
		}
		if (fence->GetCompletedValue() < 1) {
			HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (!event) {
				leakInFlight("no wait event");
				return failed("CreateEvent", HRESULT_FROM_WIN32(GetLastError()));
			}
			fence->SetEventOnCompletion(1, event);
			const DWORD waited = WaitForSingleObject(event, 5000);
			CloseHandle(event);
			if (waited != WAIT_OBJECT_0) {
				leakInFlight("the GPU did not finish within 5 s");
				return failed("the GPU did not finish within 5 s", device_->GetDeviceRemovedReason());
			}
		}
		std::uint32_t words[4]{};
		const D3D12_RANGE range{ 0, 16 };
		if (FAILED(hr = readback->Map(0, &range, &mapped)) || !mapped)
			return failed("Map (read-back)", hr);
		std::memcpy(words, mapped, sizeof(words));
		const D3D12_RANGE none{ 0, 0 };
		readback->Unmap(0, &none);
		io_report.traceRan = true;
		io_report.hitFlag = words[0];
		io_report.hitT = std::bit_cast<float>(words[1]);
		io_report.missFlag = words[2];
		io_report.missT = std::bit_cast<float>(words[3]);
		io_report.hitOk = words[0] == 1u && std::abs(io_report.hitT - 10.0f) <= 1.0e-4f * 10.0f;
		io_report.missOk = words[2] == 0u;
	}
}
