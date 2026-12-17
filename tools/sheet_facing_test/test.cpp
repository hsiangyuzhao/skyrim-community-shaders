// (R3 step 2, specs\spec-r3-r5.md section 2.2) sheet_facing_test: fixes which facing of a front / back sheet pair counts, against the real driver.
// The reference (tools\screfrender) counts the sheet whose geometric normal cross(p1 - p0, p2 - p0) points toward the light, i.e. along the shadow
// ray's direction. The shaders count a state-1 hair hit only when CandidateTriangleFrontFace() == kSheetCountFront (Visibility.hlsli), which must equal
// RayTracingSheets::kSheetCountFrontFace (SheetPairing.h). This test traces random triangles and random rays with the character cut-out setup
// (geometry NO_DUPLICATE_ANYHIT_INVOCATION, PREFER_FAST_TRACE | ALLOW_UPDATE, instance TRIANGLE_CULL_DISABLE, identity and translated instances, query
// FORCE_NON_OPAQUE) and checks, for every ray that met its triangle, that (FrontFace == kSheetCountFrontFace) == SheetCounts(p0, p1, p2, dir).
// Exit 0 = every ray agrees (and at least 99 % of the rays met their triangle); 1 = a disagreement; 2 = a harness failure.
// Build: build.bat <out folder>; run: run.sh <out folder> (GPU, under refout\HEAVY.lock, only while SkyrimSE.exe is not running).
#include "Features/RayTracing/SheetPairing.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;

#define CHECK(x)                                                                                                            \
	do {                                                                                                                    \
		const HRESULT hr_ = (x);                                                                                            \
		if (FAILED(hr_)) {                                                                                                  \
			std::printf("FAILED 0x%08lx at line %d: %s\n", static_cast<unsigned long>(hr_), __LINE__, #x);                  \
			std::exit(2);                                                                                                   \
		}                                                                                                                   \
	} while (0)

namespace
{
	ComPtr<ID3D12Device5> g_dev;
	ComPtr<ID3D12CommandQueue> g_queue;
	ComPtr<ID3D12CommandAllocator> g_alloc;
	ComPtr<ID3D12GraphicsCommandList4> g_cl;
	ComPtr<ID3D12Fence> g_fence;
	UINT64 g_fenceValue = 0;
	HANDLE g_event = nullptr;

	ComPtr<ID3D12Resource> Buffer(D3D12_HEAP_TYPE a_heap, UINT64 a_size, D3D12_RESOURCE_FLAGS a_flags, D3D12_RESOURCE_STATES a_state)
	{
		D3D12_HEAP_PROPERTIES hp{};
		hp.Type = a_heap;
		D3D12_RESOURCE_DESC d{};
		d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
		d.Width = a_size < 256 ? 256 : a_size;
		d.Height = 1;
		d.DepthOrArraySize = 1;
		d.MipLevels = 1;
		d.SampleDesc.Count = 1;
		d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
		d.Flags = a_flags;
		ComPtr<ID3D12Resource> r;
		CHECK(g_dev->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, a_state, nullptr, IID_PPV_ARGS(&r)));
		return r;
	}
	ComPtr<ID3D12Resource> Upload(const void* a_data, size_t a_size)
	{
		auto r = Buffer(D3D12_HEAP_TYPE_UPLOAD, a_size, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
		void* p = nullptr;
		CHECK(r->Map(0, nullptr, &p));
		std::memcpy(p, a_data, a_size);
		r->Unmap(0, nullptr);
		return r;
	}
	ComPtr<ID3D12Resource> AS(UINT64 a_size) { return Buffer(D3D12_HEAP_TYPE_DEFAULT, a_size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE); }
	ComPtr<ID3D12Resource> Scratch(UINT64 a_size) { return Buffer(D3D12_HEAP_TYPE_DEFAULT, a_size, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS); }
	void UavBarrier(ID3D12Resource* a_r)
	{
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
		b.UAV.pResource = a_r;
		g_cl->ResourceBarrier(1, &b);
	}
	void SubmitAndWait()
	{
		CHECK(g_cl->Close());
		ID3D12CommandList* l[] = { g_cl.Get() };
		g_queue->ExecuteCommandLists(1, l);
		CHECK(g_queue->Signal(g_fence.Get(), ++g_fenceValue));
		CHECK(g_fence->SetEventOnCompletion(g_fenceValue, g_event));
		WaitForSingleObject(g_event, INFINITE);
		CHECK(g_dev->GetDeviceRemovedReason());
		CHECK(g_alloc->Reset());
		CHECK(g_cl->Reset(g_alloc.Get(), nullptr));
	}
	std::vector<char> ReadFile(const std::string& a_path)
	{
		FILE* f = nullptr;
		if (fopen_s(&f, a_path.c_str(), "rb") || !f) {
			std::printf("cannot open %s\n", a_path.c_str());
			std::exit(2);
		}
		std::fseek(f, 0, SEEK_END);
		std::vector<char> b(static_cast<size_t>(std::ftell(f)));
		std::fseek(f, 0, SEEK_SET);
		if (std::fread(b.data(), 1, b.size(), f) != b.size())
			std::exit(2);
		std::fclose(f);
		return b;
	}
	struct Ray
	{
		float origin[3];
		std::uint32_t target;
		float dir[3];
		float tMax;
	};
	static_assert(sizeof(Ray) == 32);
}

int main(int, char** argv)
{
	ComPtr<IDXGIFactory6> factory;
	CHECK(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
	ComPtr<IDXGIAdapter1> adapter;
	CHECK(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter)));
	DXGI_ADAPTER_DESC1 ad{};
	adapter->GetDesc1(&ad);
	LARGE_INTEGER umd{};
	adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd);
	std::printf("adapter: %ls, UMD driver %u.%u.%u.%u\n", ad.Description, HIWORD(umd.HighPart), LOWORD(umd.HighPart), HIWORD(umd.LowPart), LOWORD(umd.LowPart));
	CHECK(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&g_dev)));
	D3D12_COMMAND_QUEUE_DESC qd{};
	qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
	CHECK(g_dev->CreateCommandQueue(&qd, IID_PPV_ARGS(&g_queue)));
	CHECK(g_dev->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&g_alloc)));
	CHECK(g_dev->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc.Get(), nullptr, IID_PPV_ARGS(&g_cl)));
	CHECK(g_dev->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&g_fence)));
	g_event = CreateEventW(nullptr, FALSE, FALSE, nullptr);

	std::string dir = argv[0];
	dir = dir.substr(0, dir.find_last_of("\\/") + 1);
	const auto cso = ReadFile(dir + "kernel.cso");
	ComPtr<ID3D12RootSignature> rs;
	CHECK(g_dev->CreateRootSignature(0, cso.data(), cso.size(), IID_PPV_ARGS(&rs)));
	D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
	pd.pRootSignature = rs.Get();
	pd.CS = { cso.data(), cso.size() };
	ComPtr<ID3D12PipelineState> pso;
	CHECK(g_dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso)));

	// Random separated triangles (a box of 2048 cells, one triangle per cell: no other triangle in the way of its ray).
	std::mt19937 rng(20261217u);
	std::uniform_real_distribution<float> u(0.0f, 1.0f);
	constexpr std::uint32_t kSide = 16, kTriangles = kSide * kSide * 8;
	constexpr float kCell = 10.0f;
	std::vector<float> vertices;
	std::vector<std::uint32_t> indices;
	for (std::uint32_t t = 0; t < kTriangles; ++t) {
		const float cx = (float(t % kSide) + 0.5f) * kCell, cy = (float((t / kSide) % kSide) + 0.5f) * kCell, cz = (float(t / (kSide * kSide)) + 0.5f) * kCell;
		for (int c = 0; c < 3; ++c) {
			vertices.push_back(cx + (u(rng) - 0.5f) * 6.0f);
			vertices.push_back(cy + (u(rng) - 0.5f) * 6.0f);
			vertices.push_back(cz + (u(rng) - 0.5f) * 6.0f);
			indices.push_back(t * 3 + c);
		}
	}
	auto vb = Upload(vertices.data(), vertices.size() * 4);
	auto ib = Upload(indices.data(), indices.size() * 4);
	D3D12_RAYTRACING_GEOMETRY_DESC g{};
	g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
	g.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION;  // BackendSkin kSkinCutoutGeometryFlags
	g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
	g.Triangles.VertexCount = static_cast<UINT>(vertices.size() / 3);
	g.Triangles.VertexBuffer = { vb->GetGPUVirtualAddress(), 12 };
	g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
	g.Triangles.IndexCount = static_cast<UINT>(indices.size());
	g.Triangles.IndexBuffer = ib->GetGPUVirtualAddress();
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in{};
	in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
	in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
	in.NumDescs = 1;
	in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
	in.pGeometryDescs = &g;
	D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO pre{};
	g_dev->GetRaytracingAccelerationStructurePrebuildInfo(&in, &pre);
	auto blas = AS(pre.ResultDataMaxSizeInBytes);
	auto scratch = Scratch(pre.ScratchDataSizeInBytes);
	D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd{};
	bd.Inputs = in;
	bd.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
	bd.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
	g_cl->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
	UavBarrier(blas.Get());
	SubmitAndWait();

	const auto out = Buffer(D3D12_HEAP_TYPE_DEFAULT, kTriangles * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
	const auto outRb = Buffer(D3D12_HEAP_TYPE_READBACK, kTriangles * 4, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
	std::uint64_t met = 0, agree = 0, disagree = 0, total = 0, front = 0;
	for (int pass = 0; pass < 2; ++pass) {
		// pass 0: identity instance (the characters' setup: positions already in the instance's space); pass 1: a translated instance.
		const float shift[3] = { pass ? 1234.5f : 0.0f, pass ? -321.25f : 0.0f, pass ? 77.0f : 0.0f };
		D3D12_RAYTRACING_INSTANCE_DESC inst{};
		inst.Transform[0][0] = inst.Transform[1][1] = inst.Transform[2][2] = 1.0f;
		inst.Transform[0][3] = shift[0];
		inst.Transform[1][3] = shift[1];
		inst.Transform[2][3] = shift[2];
		inst.InstanceMask = 0xFF;
		inst.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;  // Backend.cpp: character cut-out instances
		inst.AccelerationStructure = blas->GetGPUVirtualAddress();
		auto instBuf = Upload(&inst, sizeof(inst));
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tin{};
		tin.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
		tin.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
		tin.NumDescs = 1;
		tin.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
		tin.InstanceDescs = instBuf->GetGPUVirtualAddress();
		D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO tpre{};
		g_dev->GetRaytracingAccelerationStructurePrebuildInfo(&tin, &tpre);
		auto tlas = AS(tpre.ResultDataMaxSizeInBytes);
		auto tscratch = Scratch(tpre.ScratchDataSizeInBytes);
		D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC tbd{};
		tbd.Inputs = tin;
		tbd.DestAccelerationStructureData = tlas->GetGPUVirtualAddress();
		tbd.ScratchAccelerationStructureData = tscratch->GetGPUVirtualAddress();
		g_cl->BuildRaytracingAccelerationStructure(&tbd, 0, nullptr);
		UavBarrier(tlas.Get());
		// One ray per triangle: from a random point 2 - 4 units off the triangle (either side) through a random interior point.
		std::vector<Ray> rays(kTriangles);
		for (std::uint32_t t = 0; t < kTriangles; ++t) {
			const float* p0 = &vertices[t * 9];
			const float* p1 = p0 + 3;
			const float* p2 = p0 + 6;
			float b1 = u(rng), b2 = u(rng);
			if (b1 + b2 > 1.0f) {
				b1 = 1.0f - b1;
				b2 = 1.0f - b2;
			}
			const float b0 = 1.0f - b1 - b2;
			float target[3], d[3];
			float len = 0.0f;
			do {
				for (int k = 0; k < 3; ++k)
					d[k] = u(rng) * 2.0f - 1.0f;
				len = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
			} while (len < 0.2f || len > 1.0f);
			for (int k = 0; k < 3; ++k) {
				target[k] = b0 * p0[k] + b1 * p1[k] + b2 * p2[k];
				d[k] /= len;
			}
			const float reach = 2.0f + 2.0f * u(rng);
			Ray& r = rays[t];
			for (int k = 0; k < 3; ++k) {
				r.origin[k] = target[k] - d[k] * reach + shift[k];
				r.dir[k] = d[k];
			}
			r.target = t;
			r.tMax = reach * 2.0f;
		}
		auto rayBuf = Upload(rays.data(), rays.size() * sizeof(Ray));
		g_cl->SetPipelineState(pso.Get());
		g_cl->SetComputeRootSignature(rs.Get());
		const std::uint32_t c[4] = { kTriangles, 0, 0, 0 };
		g_cl->SetComputeRoot32BitConstants(0, 4, c, 0);
		g_cl->SetComputeRootShaderResourceView(1, tlas->GetGPUVirtualAddress());
		g_cl->SetComputeRootShaderResourceView(2, rayBuf->GetGPUVirtualAddress());
		g_cl->SetComputeRootUnorderedAccessView(3, out->GetGPUVirtualAddress());
		g_cl->Dispatch((kTriangles + 63) / 64, 1, 1);
		D3D12_RESOURCE_BARRIER b{};
		b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
		b.Transition.pResource = out.Get();
		b.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
		g_cl->ResourceBarrier(1, &b);
		g_cl->CopyResource(outRb.Get(), out.Get());
		std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
		g_cl->ResourceBarrier(1, &b);
		SubmitAndWait();
		std::vector<std::uint32_t> res(kTriangles);
		void* p = nullptr;
		CHECK(outRb->Map(0, nullptr, &p));
		std::memcpy(res.data(), p, res.size() * 4);
		outRb->Unmap(0, nullptr);
		std::uint64_t passAgree = 0, passDisagree = 0, passMet = 0;
		for (std::uint32_t t = 0; t < kTriangles; ++t) {
			++total;
			if (res[t] == 0u)
				continue;
			++passMet;
			const bool isFront = res[t] == 1u;
			front += isFront ? 1u : 0u;
			const bool counts = RayTracingSheets::SheetCounts(&vertices[t * 9], &vertices[t * 9 + 3], &vertices[t * 9 + 6], rays[t].dir);
			if ((isFront == RayTracingSheets::kSheetCountFrontFace) == counts)
				++passAgree;
			else
				++passDisagree;
		}
		std::printf("%s instance: %u rays, met %llu, the shader's facing rule agrees with the reference's normal rule on %llu, disagrees on %llu\n",
			pass ? "translated" : "identity", kTriangles, static_cast<unsigned long long>(passMet), static_cast<unsigned long long>(passAgree),
			static_cast<unsigned long long>(passDisagree));
		met += passMet;
		agree += passAgree;
		disagree += passDisagree;
	}
	std::printf("front-face reports: %llu of %llu met; kSheetCountFrontFace = %s\n", static_cast<unsigned long long>(front), static_cast<unsigned long long>(met),
		RayTracingSheets::kSheetCountFrontFace ? "true" : "false");
	const bool ok = disagree == 0 && met * 100 >= total * 99;
	std::printf("%s\n", ok ? "PASS" : "FAIL");
	return ok ? 0 : 1;
}
