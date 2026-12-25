// screfrender: the D3D12 tracer and the outputs (specs\spec-s03.md §3-§5). Generic D3D12 / DXR 1.1 code written for the reference.
#include "common.h"
#include "render.h"

#include <climits>
#include <cstdlib>
#include <sstream>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#pragma warning(push, 0)
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
#pragma warning(pop)

using Microsoft::WRL::ComPtr;
using namespace ref;

namespace
{
	void Check(HRESULT a_hr, const char* a_what)
	{
		if (FAILED(a_hr))
			throw std::runtime_error(std::format("{} failed: 0x{:08x}", a_what, static_cast<unsigned>(a_hr)));
	}

	struct alignas(16) Constants
	{
		float invViewProj[16];
		std::uint32_t width, height, matrixRowVector, spp;
		float toSun[4];
		float light[4];
		float lightRange[4];
		std::uint32_t rect[4];
		std::uint32_t policy, seed, lightIndex, passFlags;
		float lightColor[4];
		float eye[4];
		std::uint32_t carrier;
		std::uint32_t carrierHand;
		std::uint32_t pad1;
		float mipScale;  // (accept addendum 4a) PrimaryM: 2^MipBias
		float target[4];
		std::uint32_t tile[4];
		float spot[4];  // (minor 3, D5) xyz direction, w = cos half angle; w <= -1: not a spot
	};
	static_assert(sizeof(Constants) <= 512);
	constexpr std::uint32_t kCbSlot = 512;  // bytes per constant-buffer slot (D3D12 CBV alignment 256)

	struct GpuShape
	{
		std::uint32_t firstVertex, firstIndex, flags, cls;
		std::int32_t texture;
		float threshold, materialAlpha;
		std::uint32_t owner;
		float uv[4];
		float matchTolerance;
		std::uint32_t pad[3];
	};
	static_assert(sizeof(GpuShape) == 64);
	constexpr std::uint32_t kShTest = 1, kShBlend = 2, kShVertexAlpha = 4, kShZWrite = 8, kShMissingAlpha = 16, kShSkinned = 32, kShCharacter = 64, kShTwoSided = 128, kShCastShadows = 256,
	                        kShHandL = 512, kShHandR = 1024;

	class Gpu
	{
	public:
		ComPtr<ID3D12Device5> device;
		ComPtr<ID3D12CommandQueue> queue;
		ComPtr<ID3D12CommandAllocator> allocator;
		ComPtr<ID3D12GraphicsCommandList4> list;
		ComPtr<ID3D12Fence> fence;
		std::uint64_t fenceValue = 0;
		std::vector<ComPtr<ID3D12Resource>> keep;  // upload buffers until the next Flush
		std::string adapter;

		void Init()
		{
			ComPtr<IDXGIFactory6> factory;
			Check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
			ComPtr<IDXGIAdapter1> a;
			Check(factory->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&a)), "EnumAdapterByGpuPreference");
			DXGI_ADAPTER_DESC1 desc{};
			a->GetDesc1(&desc);
			{
				char name[256]{};
				WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
				adapter = name;
			}
			Check(D3D12CreateDevice(a.Get(), D3D_FEATURE_LEVEL_12_1, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
			D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5{};
			device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5));
			if (o5.RaytracingTier < D3D12_RAYTRACING_TIER_1_1)
				throw std::runtime_error("DXR tier 1.1 needed");
			D3D12_COMMAND_QUEUE_DESC qd{};
			qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			Check(device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
			Check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
			Check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
			Check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
		}
		void Flush()
		{
			Check(list->Close(), "Close");
			ID3D12CommandList* lists[] = { list.Get() };
			queue->ExecuteCommandLists(1, lists);
			Check(queue->Signal(fence.Get(), ++fenceValue), "Signal");
			HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			fence->SetEventOnCompletion(fenceValue, e);
			WaitForSingleObject(e, INFINITE);
			CloseHandle(e);
			Check(device->GetDeviceRemovedReason(), "GPU work (device removed)");
			Check(allocator->Reset(), "allocator Reset");
			Check(list->Reset(allocator.Get(), nullptr), "list Reset");
			keep.clear();
		}
		ComPtr<ID3D12Resource> Buffer(std::uint64_t a_bytes, D3D12_HEAP_TYPE a_heap, D3D12_RESOURCE_FLAGS a_flags, D3D12_RESOURCE_STATES a_state)
		{
			D3D12_HEAP_PROPERTIES hp{};
			hp.Type = a_heap;
			D3D12_RESOURCE_DESC d{};
			d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
			d.Width = std::max<std::uint64_t>(a_bytes, 256);
			d.Height = 1;
			d.DepthOrArraySize = 1;
			d.MipLevels = 1;
			d.SampleDesc.Count = 1;
			d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
			d.Flags = a_flags;
			ComPtr<ID3D12Resource> r;
			Check(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, a_state, nullptr, IID_PPV_ARGS(&r)), "CreateCommittedResource (buffer)");
			return r;
		}
		/// A default-heap buffer with the data (copied through an upload buffer kept until Flush).
		ComPtr<ID3D12Resource> Upload(const void* a_data, std::uint64_t a_bytes, D3D12_RESOURCE_FLAGS a_flags = D3D12_RESOURCE_FLAG_NONE)
		{
			auto dst = Buffer(a_bytes, D3D12_HEAP_TYPE_DEFAULT, a_flags, D3D12_RESOURCE_STATE_COMMON);
			if (a_bytes) {
				auto up = Buffer(a_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
				void* p = nullptr;
				Check(up->Map(0, nullptr, &p), "Map upload");
				std::memcpy(p, a_data, static_cast<std::size_t>(a_bytes));
				up->Unmap(0, nullptr);
				list->CopyBufferRegion(dst.Get(), 0, up.Get(), 0, a_bytes);
				keep.push_back(up);
			}
			return dst;
		}
		template <class T>
		std::vector<T> Read(ID3D12Resource* a_src, std::uint64_t a_count)
		{
			const std::uint64_t bytes = a_count * sizeof(T);
			auto rb = Buffer(bytes, D3D12_HEAP_TYPE_READBACK, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
			// Execute the pending work first: the buffer was implicitly promoted to UNORDERED_ACCESS by the dispatches and a copy from it in
			// the same list would need an explicit UAV -> COPY_SOURCE transition (a UAV barrier is not one: the copy could read stale data).
			// After the flush it has decayed to COMMON and the copy promotes it to COPY_SOURCE legally.
			Flush();
			list->CopyBufferRegion(rb.Get(), 0, a_src, 0, bytes);
			Flush();
			std::vector<T> out(static_cast<std::size_t>(a_count));
			void* p = nullptr;
			Check(rb->Map(0, nullptr, &p), "Map readback");
			std::memcpy(out.data(), p, static_cast<std::size_t>(bytes));
			rb->Unmap(0, nullptr);
			return out;
		}
		void UavBarrier()
		{
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			list->ResourceBarrier(1, &b);
		}
	};

	std::vector<char> ReadFile(const fs::path& a_p)
	{
		std::ifstream in(a_p, std::ios::binary);
		return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	}

	fs::path ExeDir()
	{
		wchar_t exe[MAX_PATH]{};
		GetModuleFileNameW(nullptr, exe, MAX_PATH);
		return fs::path(exe).parent_path();
	}

	// (S0.4 round 10, R10.7) the last HairStrandPartners call's overflow set (global triangle indices with > kMaxPartners partners), for s08canon only.
	std::vector<std::uint32_t> g_strandOverflowList;

	struct Tracer
	{
		Gpu gpu;
		ComPtr<ID3D12RootSignature> root;
		ComPtr<ID3D12PipelineState> psoPrimaryM;  // (accept addendum 4a)
		ComPtr<ID3D12PipelineState> psoPrimary, psoSun, psoPoint, psoInside, psoDump;
		ComPtr<ID3D12PipelineState> psoSunS, psoPointS, psoOrigins, psoSegs, psoSegsC;  // psoSegsC: (S0.4 round 9) -D SCREF_CLOTH=1  // (S0.4 round 8, R8.1) -D SCREF_STRAND=1 entry points
		std::vector<std::uint32_t> visiblePixels;  // per shape: matched receiver pixels (PrimaryPass; the blocker dump's "visible on screen")
		ComPtr<ID3D12DescriptorHeap> heap;
		std::vector<ComPtr<ID3D12Resource>> textures;
		ComPtr<ID3D12Resource> pos, idx, uv, valpha, vnormal, shapes, blas, tlas, rayDirT, tBound, normalWS, cb, triCanon;
		bool hairOneLayer = false;     // (S0.4 round 6, D4) render --hair-one-layer
		bool hairBackSheets = false;   // (S0.4 round 7, R7.0) render --hair-back-sheets: R6.1 (c), same-card back sheets
		bool hairStrands = false;      // (S0.4 round 8, R8.1) render --hair-strands: per-ray strand grouping (replaces (c); with --hair-one-layer)
		std::uint32_t strandTris = 0;  // the triangle count n of the TriCanon layout (Constants pad1[0] when hairStrands)
		ComPtr<ID3D12Resource> strandStats;  // u6: per pixel, hair hits past the strand buffer
		json hairOneLayerLog = json::object();
		double eye[3]{};
		ComPtr<ID3D12Resource> receiver, recvPoint, recvNormal, vis, blocker, irr;
		std::uint32_t width = 0, height = 0;
		std::uint64_t visCapacity = 0;
		int tess = 0;  // phase 2 Phong tessellation level of the characters (0 = flat)
		std::uint32_t texturesSkipped = 0;
		json timings = json::object();

		void CreatePipelines()
		{
			D3D12_DESCRIPTOR_RANGE range{};
			range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			range.NumDescriptors = UINT_MAX;  // unbounded
			range.BaseShaderRegister = 0;
			range.RegisterSpace = 1;
			range.OffsetInDescriptorsFromTableStart = 0;
			std::vector<D3D12_ROOT_PARAMETER> p;
			D3D12_ROOT_PARAMETER rp{};
			rp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
			rp.Descriptor.ShaderRegister = 0;
			p.push_back(rp);
			for (std::uint32_t t = 0; t <= 10; ++t) {
				rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
				rp.Descriptor.ShaderRegister = t;
				p.push_back(rp);
			}
			for (std::uint32_t u = 0; u <= 6; ++u) {  // (S0.4 round 8) u6 = StrandStats (unused by the rule-off kernels)
				rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
				rp.Descriptor.ShaderRegister = u;
				p.push_back(rp);
			}
			rp.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			rp.DescriptorTable.NumDescriptorRanges = 1;
			rp.DescriptorTable.pDescriptorRanges = &range;
			p.push_back(rp);
			D3D12_STATIC_SAMPLER_DESC s{};
			s.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
			s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
			s.MaxLOD = D3D12_FLOAT32_MAX;
			s.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			D3D12_ROOT_SIGNATURE_DESC rd{};
			rd.NumParameters = static_cast<UINT>(p.size());
			rd.pParameters = p.data();
			D3D12_STATIC_SAMPLER_DESC ss[2] = { s, s };
			ss[1].Filter = D3D12_FILTER_ANISOTROPIC;  // (accept addendum 4a) s1: the game's material sampler
			ss[1].MaxAnisotropy = 16;
			ss[1].ShaderRegister = 1;
			rd.NumStaticSamplers = 2;
			rd.pStaticSamplers = ss;
			ComPtr<ID3DBlob> blob, err;
			Check(D3D12SerializeRootSignature(&rd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "D3D12SerializeRootSignature");
			Check(gpu.device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)), "CreateRootSignature");
			auto pso = [&](const char* a_name) {
				const auto code = ReadFile(ExeDir() / (std::string(a_name) + ".cso"));
				if (code.empty())
					throw std::runtime_error(std::format("{}.cso missing next to the exe", a_name));
				D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
				d.pRootSignature = root.Get();
				d.CS = { code.data(), code.size() };
				ComPtr<ID3D12PipelineState> s2;
				Check(gpu.device->CreateComputePipelineState(&d, IID_PPV_ARGS(&s2)), "CreateComputePipelineState");
				return s2;
			};
			psoPrimary = pso("Primary");
			if (fs::exists(ExeDir() / "PrimaryM.cso"))
				psoPrimaryM = pso("PrimaryM");
			psoSun = pso("Sun");
			psoPoint = pso("Point");
			psoInside = pso("Inside");
			psoDump = pso("Dump");
			if (fs::exists(ExeDir() / "SunS.cso")) {  // (S0.4 round 8) the strand entry points (build.bat: -D SCREF_STRAND=1)
				psoSunS = pso("SunS");
				psoPointS = pso("PointS");
				psoOrigins = pso("OriginsS");
				psoSegs = pso("SegsS");
				if (fs::exists(ExeDir() / "SegsC.cso"))
					psoSegsC = pso("SegsC");
			}
		}

		void UploadTextures(const Scene& a_s)
		{
			D3D12_DESCRIPTOR_HEAP_DESC hd{};
			hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			hd.NumDescriptors = static_cast<UINT>(std::max<std::size_t>(a_s.textures.size(), 1));
			hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			Check(gpu.device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&heap)), "CreateDescriptorHeap");
			const UINT inc = gpu.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			std::uint64_t pending = 0;
			for (std::size_t i = 0; i < a_s.textures.size(); ++i) {
				const Texture& t = a_s.textures[i];
				ComPtr<ID3D12Resource> tex;
				D3D12_CPU_DESCRIPTOR_HANDLE h = heap->GetCPUDescriptorHandleForHeapStart();
				h.ptr += i * inc;
				std::vector<std::uint8_t> data;
				const bool ok = t.width > 0 && t.height > 0 && t.rowBytes0 > 0 &&
				                ReadBlob(fs::path(), json{ { "file", t.file.string() }, { "offset", t.offset }, { "bytes", std::max<std::uint64_t>(t.bytes, static_cast<std::uint64_t>(t.rowBytes0) * t.rows0) } }, data);
				if (ok) {
					D3D12_HEAP_PROPERTIES hp{};
					hp.Type = D3D12_HEAP_TYPE_DEFAULT;
					D3D12_RESOURCE_DESC d{};
					d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
					d.Width = static_cast<UINT64>(t.width);
					d.Height = static_cast<UINT>(t.height);
					d.DepthOrArraySize = 1;
					// The reference samples mip 0 only (SampleLevel 0, spec-s03 §3.4); the captured mips are for PrimaryM (accept addendum 4a).
					d.MipLevels = static_cast<UINT16>(std::max<std::size_t>(1, t.mipData.size()));
					d.Format = static_cast<DXGI_FORMAT>(t.format);
					d.SampleDesc.Count = 1;
					if (FAILED(gpu.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&tex))))
						tex.Reset();
					if (tex) {
						const UINT mips = d.MipLevels;
						std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fps(mips);
						std::vector<UINT> rowsM(mips);
						std::vector<UINT64> rowSizeM(mips);
						UINT64 total = 0;
						gpu.device->GetCopyableFootprints(&d, 0, mips, 0, fps.data(), rowsM.data(), rowSizeM.data(), &total);
						auto up = gpu.Buffer(total, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
						std::uint8_t* p = nullptr;
						Check(up->Map(0, nullptr, reinterpret_cast<void**>(&p)), "Map texture upload");
						for (UINT m = 0; m < mips; ++m) {
							const Texture::Mip src = t.mipData.empty() ? Texture::Mip{ 0, t.rowBytes0, t.rows0 } : t.mipData[m];
							const std::uint64_t first = t.mipData.empty() ? 0 : t.mipData[0].offset;
							for (UINT r = 0; r < rowsM[m] && r < src.rows; ++r) {
								const std::size_t at = static_cast<std::size_t>(src.offset - first) + static_cast<std::size_t>(r) * src.rowBytes, take = std::min<std::size_t>(src.rowBytes, static_cast<std::size_t>(rowSizeM[m]));
								if (at + take <= data.size())
									std::memcpy(p + fps[m].Offset + static_cast<std::size_t>(r) * fps[m].Footprint.RowPitch, data.data() + at, take);
							}
						}
						up->Unmap(0, nullptr);
						D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
						dst.pResource = tex.Get();
						dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
						src.pResource = up.Get();
						src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
						for (UINT m = 0; m < mips; ++m) {
							dst.SubresourceIndex = m;
							src.PlacedFootprint = fps[m];
							gpu.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
						}
						D3D12_RESOURCE_BARRIER b{};
						b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
						b.Transition.pResource = tex.Get();
						b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
						b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
						b.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
						gpu.list->ResourceBarrier(1, &b);
						gpu.keep.push_back(up);
						pending += total;
					}
				}
				if (!tex)
					++texturesSkipped;
				D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = tex ? static_cast<DXGI_FORMAT>(t.format) : DXGI_FORMAT_R8G8B8A8_UNORM;
				sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
				sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
				sd.Texture2D.MipLevels = 1;
				gpu.device->CreateShaderResourceView(tex.Get(), tex ? &sd : &sd, h);
				textures.push_back(tex);
				if (pending > (512ull << 20)) {
					gpu.Flush();
					pending = 0;
				}
			}
			gpu.Flush();
		}

		/// (S0.4 round 7, s04-definitions R7.0) R6.1 (c) on the resolved (a) / (b) canonical triangles (see HairCanon).
		static void HairBackSheets(const Scene& a_s, const std::vector<std::size_t>& a_hair, const std::vector<int>& a_dropped, std::vector<std::uint32_t>& io_canon, json& o_log)
		{
			auto P = [&](const Shape& s, std::uint32_t a_v) { return &a_s.positions[(static_cast<std::size_t>(s.firstVertex) + a_v) * 3]; };
			std::uint64_t backs = 0;
			json backLog = json::array();
			for (const std::size_t si : a_hair) {
				if (a_dropped[si] >= 0)
					continue;
				const Shape& S = a_s.shapes[si];
				const std::uint32_t base = S.firstIndex / 3, nT = S.triangleCount;
				auto corner = [&](std::uint32_t t, int c) { return P(S, a_s.indices[S.firstIndex + t * 3 + static_cast<std::uint32_t>(c)]); };
				// Exact positions (bitwise float triples) -> ids.
				std::map<std::array<std::uint32_t, 3>, std::uint32_t> pid;
				std::vector<std::array<std::uint32_t, 3>> tp(nT);
				for (std::uint32_t t = 0; t < nT; ++t)
					for (int c = 0; c < 3; ++c) {
						const float* q = corner(t, c);
						const std::array<std::uint32_t, 3> k{ std::bit_cast<std::uint32_t>(q[0]), std::bit_cast<std::uint32_t>(q[1]), std::bit_cast<std::uint32_t>(q[2]) };
						const auto it = pid.emplace(k, static_cast<std::uint32_t>(pid.size())).first;
						tp[t][static_cast<std::size_t>(c)] = it->second;
					}
				std::vector<std::vector<std::uint32_t>> byPos(pid.size());
				for (std::uint32_t t = 0; t < nT; ++t)
					for (int c = 0; c < 3; ++c) {
						auto& v = byPos[tp[t][static_cast<std::size_t>(c)]];
						if (v.empty() || v.back() != t)
							v.push_back(t);
					}
				// Per triangle: its position 1-ring (sorted ids: the positions of every triangle sharing a position with it), unit normal, centroid.
				std::vector<std::vector<std::uint32_t>> ring(nT);
				std::vector<std::array<double, 3>> nrm(nT), cen(nT);
				std::vector<char> okTri(nT, 0);
				for (std::uint32_t t = 0; t < nT; ++t) {
					auto& r = ring[t];
					for (int c = 0; c < 3; ++c)
						for (const std::uint32_t u : byPos[tp[t][static_cast<std::size_t>(c)]])
							for (int d = 0; d < 3; ++d)
								r.push_back(tp[u][static_cast<std::size_t>(d)]);
					std::sort(r.begin(), r.end());
					r.erase(std::unique(r.begin(), r.end()), r.end());
					const float *p0 = corner(t, 0), *p1 = corner(t, 1), *p2 = corner(t, 2);
					const double e1[3] = { double(p1[0]) - p0[0], double(p1[1]) - p0[1], double(p1[2]) - p0[2] };
					const double e2[3] = { double(p2[0]) - p0[0], double(p2[1]) - p0[1], double(p2[2]) - p0[2] };
					const double n[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
					const double l = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
					if (l > 1e-12) {
						okTri[t] = 1;
						for (int c = 0; c < 3; ++c) {
							nrm[t][static_cast<std::size_t>(c)] = n[c] / l;
							cen[t][static_cast<std::size_t>(c)] = (double(p0[c]) + p1[c] + p2[c]) / 3.0;
						}
					}
				}
				// (ii) the line through a_c along a_n meets triangle a_t (barycentric >= 0) at |s| <= 0.1 u.
				auto meets = [&](const std::array<double, 3>& a_c, const std::array<double, 3>& a_n, std::uint32_t a_t) {
					const float *p0 = corner(a_t, 0), *p1 = corner(a_t, 1), *p2 = corner(a_t, 2);
					const auto& nt = nrm[a_t];
					const double den = a_n[0] * nt[0] + a_n[1] * nt[1] + a_n[2] * nt[2];
					if (std::fabs(den) < 1e-9)
						return false;
					const double sd = ((p0[0] - a_c[0]) * nt[0] + (p0[1] - a_c[1]) * nt[1] + (p0[2] - a_c[2]) * nt[2]) / den;
					if (std::fabs(sd) > 0.1)
						return false;
					const double v0[3] = { double(p1[0]) - p0[0], double(p1[1]) - p0[1], double(p1[2]) - p0[2] };
					const double v1[3] = { double(p2[0]) - p0[0], double(p2[1]) - p0[1], double(p2[2]) - p0[2] };
					const double v2[3] = { a_c[0] + sd * a_n[0] - p0[0], a_c[1] + sd * a_n[1] - p0[1], a_c[2] + sd * a_n[2] - p0[2] };
					auto dot = [](const double* a, const double* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
					const double d00 = dot(v0, v0), d01 = dot(v0, v1), d11 = dot(v1, v1), d20 = dot(v2, v0), d21 = dot(v2, v1);
					const double dn = d00 * d11 - d01 * d01;
					if (std::fabs(dn) < 1e-24)
						return false;
					const double v = (d11 * d20 - d01 * d21) / dn, w = (d00 * d21 - d01 * d20) / dn;
					return v >= 0.0 && w >= 0.0 && 1.0 - v - w >= 0.0;
				};
				std::vector<char> dropC(nT, 0);
				std::vector<std::uint32_t> cand;
				std::uint64_t here = 0;
				for (std::uint32_t b = 0; b < nT; ++b) {
					if (io_canon[base + b] != base + b || !okTri[b])
						continue;  // an R6.1 (b) duplicate follows its canonical triangle
					// Candidates A: every triangle whose 1-ring can hold a position of B (it shares a position with a triangle that holds one).
					cand.clear();
					for (int c = 0; c < 3; ++c)
						for (const std::uint32_t T : byPos[tp[b][static_cast<std::size_t>(c)]])
							for (int d = 0; d < 3; ++d)
								for (const std::uint32_t A : byPos[tp[T][static_cast<std::size_t>(d)]])
									if (A < b)
										cand.push_back(A);
					std::sort(cand.begin(), cand.end());
					cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
					for (const std::uint32_t a : cand) {
						if (!okTri[a])
							continue;
						const std::uint32_t ca = io_canon[base + a];  // canon_b(A), resolved, inside this shape
						if (dropC[ca - base])
							continue;
						const auto &na = nrm[a], &nb = nrm[b];
						if (na[0] * nb[0] + na[1] * nb[1] + na[2] * nb[2] >= -0.9)
							continue;
						int inRing = 0;
						for (int c = 0; c < 3; ++c)
							inRing += std::binary_search(ring[a].begin(), ring[a].end(), tp[b][static_cast<std::size_t>(c)]) ? 1 : 0;
						if (inRing < 2)
							continue;
						if (!meets(cen[b], nb, a) && !meets(cen[a], na, b))
							continue;
						dropC[b] = 1;
						io_canon[base + b] = ca;
						++here;
						break;
					}
				}
				backs += here;
				if (here)
					backLog.push_back({ { "shape", S.name }, { "index", si }, { "triangles", S.triangleCount }, { "backSheets", here } });
			}
			for (std::size_t k = 0; k < io_canon.size(); ++k)
				while (io_canon[io_canon[k]] != io_canon[k])
					io_canon[k] = io_canon[io_canon[k]];  // (b) duplicates of a dropped back sheet follow it
			o_log["backSheets"] = backs;
			o_log["backSheetShapes"] = backLog;
		}

		/// (S0.4 round 8, s04-definitions R8.1) The static strand relation SR, from geometry only. Within a kept hair shape, two canonical triangles A != B
		/// are related when (i) n_A . n_B < -0.9 (unit geometric normals from the float positions, in double) and (iii) at least 2 of B's 3 exact
		/// vertex positions (bitwise float triples) lie in A's position 1-ring (the positions of every triangle of the shape that shares a position
		/// with A, A's own included), or the reverse. (R6.1 (b) coincident sheets are already one canonical triangle.) Every qualifying partner is
		/// kept; a triangle with more than kMaxPartners (64, amendment P64) is treated as unpaired (removed from every list: conservative) and counted. Production's 53bb code is
		/// not used. Output layout (appended to TriCanon): o_out[0 .. n] = list offsets per global triangle, then the partners' global indices.
		static void HairStrandPartners(const Scene& a_s, const std::vector<std::size_t>& a_hair, const std::vector<int>& a_dropped, const std::vector<std::uint32_t>& a_canon,
			std::vector<std::uint32_t>& o_out, json& o_log)
		{
			constexpr std::size_t kMaxPartners = 64;  // (amendment P64, D-11) was 16
			const std::size_t nT = a_canon.size();
			std::vector<std::vector<std::uint32_t>> part(nT);
			auto P = [&](const Shape& s, std::uint32_t a_v) { return &a_s.positions[(static_cast<std::size_t>(s.firstVertex) + a_v) * 3]; };
			std::uint64_t pairs = 0, overflowTris = 0, related = 0;
			json shapeLog = json::array();
			for (const std::size_t si : a_hair) {
				if (a_dropped[si] >= 0)
					continue;
				const Shape& S = a_s.shapes[si];
				const std::uint32_t base = S.firstIndex / 3, n = S.triangleCount;
				auto corner = [&](std::uint32_t t, int c) { return P(S, a_s.indices[S.firstIndex + t * 3 + static_cast<std::uint32_t>(c)]); };
				std::map<std::array<std::uint32_t, 3>, std::uint32_t> pid;
				std::vector<std::array<std::uint32_t, 3>> tp(n);
				for (std::uint32_t t = 0; t < n; ++t)
					for (int c = 0; c < 3; ++c) {
						const float* q = corner(t, c);
						const std::array<std::uint32_t, 3> k{ std::bit_cast<std::uint32_t>(q[0]), std::bit_cast<std::uint32_t>(q[1]), std::bit_cast<std::uint32_t>(q[2]) };
						tp[t][static_cast<std::size_t>(c)] = pid.emplace(k, static_cast<std::uint32_t>(pid.size())).first->second;
					}
				std::vector<std::vector<std::uint32_t>> byPos(pid.size());
				for (std::uint32_t t = 0; t < n; ++t)
					for (int c = 0; c < 3; ++c) {
						auto& v = byPos[tp[t][static_cast<std::size_t>(c)]];
						if (v.empty() || v.back() != t)
							v.push_back(t);
					}
				std::vector<std::vector<std::uint32_t>> ring(n);
				std::vector<std::array<double, 3>> nrm(n);
				std::vector<char> okTri(n, 0);
				for (std::uint32_t t = 0; t < n; ++t) {
					auto& r = ring[t];
					for (int c = 0; c < 3; ++c)
						for (const std::uint32_t u : byPos[tp[t][static_cast<std::size_t>(c)]])
							for (int d = 0; d < 3; ++d)
								r.push_back(tp[u][static_cast<std::size_t>(d)]);
					std::sort(r.begin(), r.end());
					r.erase(std::unique(r.begin(), r.end()), r.end());
					const float *p0 = corner(t, 0), *p1 = corner(t, 1), *p2 = corner(t, 2);
					const double e1[3] = { double(p1[0]) - p0[0], double(p1[1]) - p0[1], double(p1[2]) - p0[2] };
					const double e2[3] = { double(p2[0]) - p0[0], double(p2[1]) - p0[1], double(p2[2]) - p0[2] };
					const double nn[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
					const double l = std::sqrt(nn[0] * nn[0] + nn[1] * nn[1] + nn[2] * nn[2]);
					if (l > 1e-12) {
						okTri[t] = 1;
						for (int c = 0; c < 3; ++c)
							nrm[t][static_cast<std::size_t>(c)] = nn[c] / l;
					}
				}
				auto inRing = [&](std::uint32_t a_of, std::uint32_t a_ringOf) {
					int k = 0;
					for (int c = 0; c < 3; ++c)
						k += std::binary_search(ring[a_ringOf].begin(), ring[a_ringOf].end(), tp[a_of][static_cast<std::size_t>(c)]) ? 1 : 0;
					return k;
				};
				std::vector<std::uint32_t> cand;
				std::uint64_t here = 0;
				for (std::uint32_t b = 0; b < n; ++b) {
					if (a_canon[base + b] != base + b || !okTri[b])
						continue;
					cand.clear();
					for (int c = 0; c < 3; ++c)
						for (const std::uint32_t T : byPos[tp[b][static_cast<std::size_t>(c)]])
							for (int d = 0; d < 3; ++d)
								for (const std::uint32_t A : byPos[tp[T][static_cast<std::size_t>(d)]])
									if (A != b)
										cand.push_back(A);
					std::sort(cand.begin(), cand.end());
					cand.erase(std::unique(cand.begin(), cand.end()), cand.end());
					for (const std::uint32_t a : cand) {
						if (a_canon[base + a] != base + a || !okTri[a])
							continue;
						const auto &na = nrm[a], &nb = nrm[b];
						if (na[0] * nb[0] + na[1] * nb[1] + na[2] * nb[2] >= -0.9)
							continue;
						if (inRing(b, a) < 2 && inRing(a, b) < 2)
							continue;
						part[base + b].push_back(base + a);
					}
					if (!part[base + b].empty())
						++here;
				}
				related += here;
				shapeLog.push_back({ { "shape", S.name }, { "index", si }, { "triangles", n }, { "withPartners", here } });
			}
			// Overflow (> kMaxPartners partners): unpaired everywhere.
			g_strandOverflowList.clear();
			std::vector<char> over(nT, 0);
			for (std::size_t k = 0; k < nT; ++k)
				if (part[k].size() > kMaxPartners) {
					over[k] = 1;
					++overflowTris;
					g_strandOverflowList.push_back(static_cast<std::uint32_t>(k));
				}
			for (std::size_t k = 0; k < nT; ++k) {
				if (over[k]) {
					part[k].clear();
					continue;
				}
				std::erase_if(part[k], [&](std::uint32_t a_p) { return over[a_p] != 0; });
				pairs += part[k].size();
			}
			o_out.assign(nT + 1, 0);
			std::uint32_t acc = 0;
			for (std::size_t k = 0; k < nT; ++k) {
				o_out[k] = acc;
				acc += static_cast<std::uint32_t>(part[k].size());
			}
			o_out[nT] = acc;
			for (std::size_t k = 0; k < nT; ++k)
				o_out.insert(o_out.end(), part[k].begin(), part[k].end());
			o_log["strands"] = { { "relatedTriangles", related }, { "partnerEntries", pairs }, { "overflowTriangles", overflowTris }, { "maxPartners", kMaxPartners }, { "shapes", shapeLog } };
		}

		/// (S0.4 round 6, s04-definitions R6.1) The canonical triangle of every triangle (identity unless hairOneLayer):
		/// (a) two hair-class shapes of one owner with equal vertex / triangle counts, identical index lists and every vertex within 1e-3 u are
		///     two draw copies: the copy without blending (else the later one) maps onto the other, which composes both (GpuShape pad[0]);
		/// (b) within a kept hair shape, a triangle whose three vertices match (as a set, within 1e-3 u) those of an earlier triangle maps onto it.
		static std::vector<std::uint32_t> HairCanon(const Scene& a_s, std::vector<GpuShape>& io_gs, bool a_oneLayer, bool a_backSheets, json& o_log,
			std::vector<std::uint32_t>* o_strands = nullptr)
		{
			std::uint64_t tris = 0;
			for (const auto& s : a_s.shapes)
				tris = std::max<std::uint64_t>(tris, s.firstIndex / 3 + s.triangleCount);
			std::vector<std::uint32_t> canon(static_cast<std::size_t>(std::max<std::uint64_t>(tris, 1)));
			for (std::size_t k = 0; k < canon.size(); ++k)
				canon[k] = static_cast<std::uint32_t>(k);
			o_log = json{ { "enabled", a_oneLayer } };
			if (!a_oneLayer)
				return canon;
			constexpr double kTol = 1e-3;
			auto P = [&](const Shape& s, std::uint32_t a_v) { return &a_s.positions[(static_cast<std::size_t>(s.firstVertex) + a_v) * 3]; };
			auto close = [&](const float* a, const float* b) { return std::fabs(a[0] - b[0]) <= kTol && std::fabs(a[1] - b[1]) <= kTol && std::fabs(a[2] - b[2]) <= kTol; };
			std::vector<std::size_t> hair;
			std::uint64_t misaligned = 0;
			for (std::size_t i = 0; i < a_s.shapes.size(); ++i)
				if (a_s.shapes[i].cls == kClsHair && a_s.shapes[i].triangleCount) {
					if (a_s.shapes[i].firstIndex % 3 != 0) {
						++misaligned;
						continue;
					}
					hair.push_back(i);
				}
			std::vector<int> dropped(a_s.shapes.size(), -1);  // the shape a draw copy maps onto
			json copies = json::array();
			for (std::size_t a = 0; a < hair.size(); ++a)
				for (std::size_t b = a + 1; b < hair.size(); ++b) {
					const std::size_t ia = hair[a], ib = hair[b];
					const Shape &A = a_s.shapes[ia], &B = a_s.shapes[ib];
					if (dropped[ia] >= 0 || dropped[ib] >= 0 || A.owner != B.owner || A.vertexCount != B.vertexCount || A.triangleCount != B.triangleCount)
						continue;
					bool same = std::equal(a_s.indices.begin() + A.firstIndex, a_s.indices.begin() + A.firstIndex + A.triangleCount * 3, a_s.indices.begin() + B.firstIndex);
					for (std::uint32_t v = 0; same && v < A.vertexCount; ++v)
						same = close(P(A, v), P(B, v));
					if (!same)
						continue;
					const bool keepB = B.alpha.blend && !A.alpha.blend;
					const std::size_t keep = keepB ? ib : ia, drop = keepB ? ia : ib;
					dropped[drop] = static_cast<int>(keep);
					io_gs[keep].pad[0] = static_cast<std::uint32_t>(drop) + 1u;
					copies.push_back({ { "kept", a_s.shapes[keep].name }, { "keptShape", keep }, { "copy", a_s.shapes[drop].name }, { "copyShape", drop }, { "owner", A.owner },
						{ "triangles", A.triangleCount }, { "keptThreshold", a_s.shapes[keep].alpha.threshold }, { "copyThreshold", a_s.shapes[drop].alpha.threshold },
						{ "keptBlend", a_s.shapes[keep].alpha.blend }, { "copyBlend", a_s.shapes[drop].alpha.blend } });
				}
			// (b) coincident sheets inside every kept hair shape: sweep over the centroid x.
			std::uint64_t sheets = 0;
			json sheetLog = json::array();
			for (const std::size_t si : hair) {
				if (dropped[si] >= 0)
					continue;
				const Shape& S = a_s.shapes[si];
				const std::uint32_t base = S.firstIndex / 3;
				std::vector<std::pair<float, std::uint32_t>> order(S.triangleCount);
				auto corner = [&](std::uint32_t t, int c) { return P(S, a_s.indices[S.firstIndex + t * 3 + static_cast<std::uint32_t>(c)]); };
				for (std::uint32_t t = 0; t < S.triangleCount; ++t)
					order[t] = { (corner(t, 0)[0] + corner(t, 1)[0] + corner(t, 2)[0]) / 3.0f, t };
				std::sort(order.begin(), order.end());
				std::uint64_t here = 0;
				for (std::size_t a = 0; a < order.size(); ++a)
					for (std::size_t b = a + 1; b < order.size() && order[b].first - order[a].first <= kTol; ++b) {
						const std::uint32_t ta = std::min(order[a].second, order[b].second), tb = std::max(order[a].second, order[b].second);
						if (canon[base + tb] != base + tb)
							continue;
						bool used[3]{}, match = true;
						for (int c = 0; c < 3 && match; ++c) {
							match = false;
							for (int d = 0; d < 3 && !match; ++d)
								if (!used[d] && close(corner(tb, c), corner(ta, d)))
									used[d] = match = true;
						}
						if (!match)
							continue;
						canon[base + tb] = canon[base + ta];
						++here;
					}
				sheets += here;
				if (here)
					sheetLog.push_back({ { "shape", S.name }, { "index", si }, { "triangles", S.triangleCount }, { "coincidentSheets", here } });
			}
			for (std::size_t k = 0; k < canon.size(); ++k)
				while (canon[canon[k]] != canon[k])
					canon[k] = canon[canon[k]];  // a chain of coincident sheets ends on its first triangle
			// (S0.4 round 7, s04-definitions R7.0) R6.1 (c), same-card back sheets: within a kept hair shape, B (still its own R6.1 canonical
			// triangle) maps onto canon_b(A) of the lowest-index A < B with (i) n_A . n_B < -0.9, (ii) the line through one centroid along its
			// normal meets the other triangle within 0.1 u, (iii) >= 2 of B's exact vertex positions in A's position 1-ring, and canon_b(A) not
			// itself dropped by (c). Written from geometry (refout\s07pre\r70-report.md §4); production's ResolveHairTwins / VisLayerSkip are
			// not used. Nothing here runs unless a_backSheets (the round-6 reference is reproduced byte for byte without it).
			if (a_backSheets)
				HairBackSheets(a_s, hair, dropped, canon, o_log);
			// The draw copies follow their kept shape triangle by triangle (identical index lists).
			for (std::size_t i = 0; i < dropped.size(); ++i)
				if (dropped[i] >= 0) {
					const Shape &D = a_s.shapes[i], &K = a_s.shapes[static_cast<std::size_t>(dropped[i])];
					for (std::uint32_t t = 0; t < D.triangleCount; ++t)
						canon[D.firstIndex / 3 + t] = canon[K.firstIndex / 3 + t];
				}
			// (S0.4 round 8, s04-definitions R8.1) the static strand relation on the final canonical triangles (o_strands: offsets, then the lists).
			if (o_strands)
				HairStrandPartners(a_s, hair, dropped, canon, *o_strands, o_log);
			o_log["drawCopies"] = copies;
			o_log["coincidentSheets"] = sheets;
			o_log["sheetShapes"] = sheetLog;
			o_log["hairShapes"] = hair.size();
			o_log["skippedMisaligned"] = misaligned;
			return canon;
		}

		void UploadScene(const Scene& a_s, const Screen& a_screen)
		{
			const auto t0 = std::chrono::steady_clock::now();
			width = a_s.width;
			height = a_s.height;
			UploadTextures(a_s);
			std::vector<GpuShape> gs;
			for (const auto& s : a_s.shapes) {
				GpuShape g{};
				g.firstVertex = s.firstVertex;
				g.firstIndex = s.firstIndex;
				g.cls = s.cls;
				g.texture = s.alpha.texture;
				if (g.texture >= 0 && !textures[static_cast<std::size_t>(g.texture)])
					g.texture = -1;
				g.threshold = s.alpha.threshold;
				g.materialAlpha = s.alpha.materialAlpha;
				g.flags = (s.alpha.test ? kShTest : 0) | (s.alpha.blend ? kShBlend : 0) | (s.alpha.vertexAlpha ? kShVertexAlpha : 0) |
				          ((s.shaderFlags & (1ull << 32)) || s.source == "terrain" || !s.alpha.blend || s.alpha.test ? kShZWrite : 0) |
				          (s.alpha.missing ? kShMissingAlpha : 0) | (s.skinned ? kShSkinned : 0) | (s.character ? kShCharacter : 0) |
					((s.shaderFlags >> 36) & 1 ? kShTwoSided : 0) | ((s.shaderFlags >> 9) & 1 || s.source == "terrain" ? kShCastShadows : 0) |
					(s.hand == 1 ? kShHandL : s.hand == 2 ? kShHandR : 0);
				g.owner = s.owner;
				g.matchTolerance = static_cast<float>(s.phongDisplacement);  // 0 unless tessellated (phase 2)
				std::memcpy(g.uv, s.alpha.uv, sizeof(g.uv));
				gs.push_back(g);
			}
			// (S0.4 round 6, D4) hair counts as one layer: the coincident duplicates of hair-class shapes, found by geometry (never by name).
			std::vector<std::uint32_t> strands;
			std::vector<std::uint32_t> canon = HairCanon(a_s, gs, hairOneLayer, hairBackSheets, hairOneLayerLog, hairStrands ? &strands : nullptr);
			strandTris = static_cast<std::uint32_t>(canon.size());
			if (hairStrands)  // (S0.4 round 8) TriCanon = the canonical map, then the strand relation (HairStrandPartners); rule off: unchanged
				canon.insert(canon.end(), strands.begin(), strands.end());
			triCanon = gpu.Upload(canon.data(), canon.size() * 4);
			pos = gpu.Upload(a_s.positions.data(), a_s.positions.size() * 4);
			idx = gpu.Upload(a_s.indices.data(), a_s.indices.size() * 4);
			uv = gpu.Upload(a_s.uvs.data(), a_s.uvs.size() * 4);
			valpha = gpu.Upload(a_s.valpha.data(), a_s.valpha.size() * 4);
			vnormal = gpu.Upload(a_s.normals.data(), a_s.normals.size() * 4);
			shapes = gpu.Upload(gs.data(), gs.size() * sizeof(GpuShape));
			rayDirT = gpu.Upload(a_screen.rayDirT.data(), a_screen.rayDirT.size() * 4);
			tBound = gpu.Upload(a_screen.tBound.data(), a_screen.tBound.size() * 4);
			std::memcpy(eye, a_screen.eye, sizeof(eye));
			normalWS = gpu.Upload(a_screen.normalWS.data(), a_screen.normalWS.size() * 4);
			const std::uint64_t n = static_cast<std::uint64_t>(width) * height;
			const auto uavFlag = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			receiver = gpu.Buffer(n * 16, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_COMMON);
			recvPoint = gpu.Buffer(n * 16, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_COMMON);
			recvNormal = gpu.Buffer(n * 16, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_COMMON);
			visCapacity = 14 * n;  // (S0.4 round 2) + blocker primitive and distance
			vis = gpu.Buffer(14 * n * 4, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_COMMON);
			blocker = gpu.Buffer(n * 8, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_COMMON);
			irr = gpu.Buffer(n * 48, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_COMMON);
			strandStats = gpu.Buffer(n * 4, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_COMMON);  // (S0.4 round 8) u6
			cb = gpu.Buffer(256 * 1024, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
			gpu.Flush();

			// One BLAS: every shape its own geometry (GeometryIndex = shape index); alpha shapes non-opaque with no duplicate any-hit.
			std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geoms;
			geoms.reserve(a_s.shapes.size());
			for (std::size_t i = 0; i < a_s.shapes.size(); ++i) {
				const auto& s = a_s.shapes[i];
				D3D12_RAYTRACING_GEOMETRY_DESC g{};
				g.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
				g.Flags = (gs[i].flags & (kShTest | kShBlend | kShMissingAlpha)) ? D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION : D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
				g.Triangles.VertexBuffer.StartAddress = pos->GetGPUVirtualAddress() + static_cast<std::uint64_t>(s.firstVertex) * 12;
				g.Triangles.VertexBuffer.StrideInBytes = 12;
				g.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
				g.Triangles.VertexCount = s.vertexCount;
				g.Triangles.IndexBuffer = idx->GetGPUVirtualAddress() + static_cast<std::uint64_t>(s.firstIndex) * 4;
				g.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
				g.Triangles.IndexCount = s.triangleCount * 3;
				geoms.push_back(g);
			}
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS in{};
			in.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			in.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
			in.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			in.NumDescs = static_cast<UINT>(geoms.size());
			in.pGeometryDescs = geoms.data();
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
			gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&in, &info);
			blas = gpu.Buffer(info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
			auto scratch = gpu.Buffer(info.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_COMMON);
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC bd{};
			bd.Inputs = in;
			bd.DestAccelerationStructureData = blas->GetGPUVirtualAddress();
			bd.ScratchAccelerationStructureData = scratch->GetGPUVirtualAddress();
			gpu.list->BuildRaytracingAccelerationStructure(&bd, 0, nullptr);
			D3D12_RESOURCE_BARRIER b{};
			b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
			b.UAV.pResource = blas.Get();
			gpu.list->ResourceBarrier(1, &b);
			D3D12_RAYTRACING_INSTANCE_DESC inst{};
			inst.Transform[0][0] = inst.Transform[1][1] = inst.Transform[2][2] = 1.0f;
			inst.InstanceMask = 0xFF;
			inst.Flags = D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
			inst.AccelerationStructure = blas->GetGPUVirtualAddress();
			auto instBuf = gpu.Upload(&inst, sizeof(inst));
			D3D12_RESOURCE_BARRIER b2{};
			b2.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			b2.Transition.pResource = instBuf.Get();
			b2.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
			b2.Transition.StateAfter = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			b2.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			gpu.list->ResourceBarrier(1, &b2);
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS tin{};
			tin.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
			tin.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			tin.NumDescs = 1;
			tin.InstanceDescs = instBuf->GetGPUVirtualAddress();
			gpu.device->GetRaytracingAccelerationStructurePrebuildInfo(&tin, &info);
			tlas = gpu.Buffer(info.ResultDataMaxSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_RAYTRACING_ACCELERATION_STRUCTURE);
			auto tscratch = gpu.Buffer(info.ScratchDataSizeInBytes, D3D12_HEAP_TYPE_DEFAULT, uavFlag, D3D12_RESOURCE_STATE_COMMON);
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC td{};
			td.Inputs = tin;
			td.DestAccelerationStructureData = tlas->GetGPUVirtualAddress();
			td.ScratchAccelerationStructureData = tscratch->GetGPUVirtualAddress();
			gpu.list->BuildRaytracingAccelerationStructure(&td, 0, nullptr);
			gpu.keep.push_back(scratch);
			gpu.keep.push_back(tscratch);
			gpu.keep.push_back(instBuf);
			gpu.Flush();
			timings["uploadAndBuildMs"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
			timings["blasBytes"] = blas->GetDesc().Width;
		}

		std::uint32_t cbSlot = 0;
		void Dispatch(ID3D12PipelineState* a_pso, const Constants& a_c, std::uint32_t a_x, std::uint32_t a_y)
		{
			if ((cbSlot + 1) * kCbSlot > 256 * 1024) {
				gpu.Flush();
				cbSlot = 0;
			}
			void* p = nullptr;
			Check(cb->Map(0, nullptr, &p), "Map cb");
			std::memcpy(static_cast<std::uint8_t*>(p) + cbSlot * kCbSlot, &a_c, sizeof(a_c));
			cb->Unmap(0, nullptr);
			auto* l = gpu.list.Get();
			l->SetComputeRootSignature(root.Get());
			ID3D12DescriptorHeap* heaps[] = { heap.Get() };
			l->SetDescriptorHeaps(1, heaps);
			l->SetPipelineState(a_pso);
			l->SetComputeRootConstantBufferView(0, cb->GetGPUVirtualAddress() + cbSlot * kCbSlot);
			ID3D12Resource* srv[] = { tlas.Get(), pos.Get(), idx.Get(), uv.Get(), valpha.Get(), shapes.Get(), rayDirT.Get(), normalWS.Get(), vnormal.Get(), tBound.Get(), triCanon.Get() };
			for (UINT i = 0; i < 11; ++i)
				l->SetComputeRootShaderResourceView(1 + i, srv[i]->GetGPUVirtualAddress());
			ID3D12Resource* uav[] = { receiver.Get(), recvPoint.Get(), recvNormal.Get(), vis.Get(), blocker.Get(), irr.Get(), strandStats.Get() };
			for (UINT i = 0; i < 7; ++i)
				l->SetComputeRootUnorderedAccessView(12 + i, uav[i]->GetGPUVirtualAddress());
			l->SetComputeRootDescriptorTable(19, heap->GetGPUDescriptorHandleForHeapStart());
			l->Dispatch((a_x + 7) / 8, (a_y + 7) / 8, 1);
			gpu.UavBarrier();
			++cbSlot;
		}
		void Write(ID3D12Resource* a_buf, const void* a_data, std::uint64_t a_bytes)
		{
			gpu.Flush();  // a_buf decays to COMMON; the copy promotes it to COPY_DEST
			auto up = gpu.Buffer(a_bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
			void* p = nullptr;
			Check(up->Map(0, nullptr, &p), "Map upload");
			std::memcpy(p, a_data, static_cast<std::size_t>(a_bytes));
			up->Unmap(0, nullptr);
			gpu.list->CopyBufferRegion(a_buf, 0, up.Get(), 0, a_bytes);
			gpu.Flush();
		}
		/// A sun / point dispatch split into bands of rows (at most kTilePixels pixels each), each band executed and waited for on its own:
		/// no single GPU submission runs long enough for the Windows GPU timeout (TDR; a 4096-spp single dispatch removed the device).
		void DispatchTiled(ID3D12PipelineState* a_pso, Constants a_c, std::uint32_t a_w, std::uint32_t a_h)
		{
			constexpr std::uint32_t kTilePixels = 1u << 19;
			const std::uint32_t rows = std::max(1u, kTilePixels / std::max(1u, a_w));
			for (std::uint32_t y = 0; y < a_h; y += rows) {
				a_c.tile[0] = 0;
				a_c.tile[1] = y;
				a_c.tile[2] = a_w;
				a_c.tile[3] = std::min(rows, a_h - y);
				Dispatch(a_pso, a_c, a_w, a_c.tile[3]);
				gpu.Flush();
				++tiles;
			}
		}
		std::uint64_t tiles = 0;
		void Clear(ID3D12Resource* a_buf, std::uint64_t a_bytes)
		{
			std::vector<std::uint8_t> zero(static_cast<std::size_t>(a_bytes), 0);
			auto up = gpu.Upload(zero.data(), a_bytes);
			gpu.list->CopyBufferRegion(a_buf, 0, up.Get(), 0, a_bytes);
			gpu.Flush();
		}
	};

	/// Row-vector or column-vector use of camera.json's row-major matrices: the convention whose unprojected near-plane centre lies at the
	/// camera (camera-relative origin) is the one the matrices were written for.
	std::uint32_t MatrixConvention(const Scene& a_s)
	{
		auto unproject = [&](bool a_row, float x, float y, float z) {
			const float v[4] = { x, y, z, 1.0f };
			float r[4]{};
			for (int i = 0; i < 4; ++i)
				for (int j = 0; j < 4; ++j)
					r[i] += a_row ? v[j] * a_s.viewProjInverse[j * 4 + i] : a_s.viewProjInverse[i * 4 + j] * v[j];
			return std::array<double, 3>{ r[0] / r[3], r[1] / r[3], r[2] / r[3] };
		};
		auto len = [](const std::array<double, 3>& p) { return std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]); };
		return len(unproject(true, 0, 0, 0)) < len(unproject(false, 0, 0, 0)) ? 1u : 0u;
	}

	struct Rgb
	{
		std::uint8_t r, g, b;
	};
	Rgb ClassColour(int a_c)
	{
		// The 53z debug palette where the classes correspond (OverlayCS DbgClassColour): skin pink, hair yellow, clothing blue, static grey,
		// foliage green, unknown pale cyan; terrain brown, water blue (not in 53z).
		switch (a_c & 0x7F) {
		case kClsSkin: return { 255, 115, 178 };
		case kClsHair: return { 255, 242, 38 };
		case kClsClothing: return { 51, 115, 255 };
		case kClsTerrain: return { 140, 115, 64 };
		case kClsFoliage: return { 51, 217, 64 };
		case kClsStatic: return { 153, 153, 153 };
		case kClsWater: return { 26, 102, 204 };
		case kClsUnknown: return { 102, 230, 230 };
		case kClsGapSkinnedWorld: return { 255, 0, 255 };  // D1 gap: magenta
		case kClsGapFirstPerson: return { 255, 128, 0 };    // D3 gap: orange
		case kClsGapGrass: return { 120, 160, 40 };         // D2 grass / unknown: olive
		default: return { 0, 0, 0 };
		}
	}

	void WritePng(const fs::path& a_path, std::uint32_t a_w, std::uint32_t a_h, const std::vector<std::uint8_t>& a_rgb)
	{
		// Previews at half resolution (enough to look at; the data files are full resolution).
		const std::uint32_t w = a_w / 2, h = a_h / 2;
		std::vector<std::uint8_t> half(static_cast<std::size_t>(w) * h * 3);
		for (std::uint32_t y = 0; y < h; ++y)
			for (std::uint32_t x = 0; x < w; ++x)
				for (int c = 0; c < 3; ++c)
					half[(static_cast<std::size_t>(y) * w + x) * 3 + c] = a_rgb[(static_cast<std::size_t>(y * 2) * a_w + x * 2) * 3 + c];
		stbi_write_png(a_path.string().c_str(), static_cast<int>(w), static_cast<int>(h), 3, half.data(), static_cast<int>(w * 3));
	}

	template <class T>
	void WriteRaw(const fs::path& a_path, const std::vector<T>& a_v)
	{
		std::ofstream(a_path, std::ios::binary).write(reinterpret_cast<const char*>(a_v.data()), static_cast<std::streamsize>(a_v.size() * sizeof(T)));
	}

	struct Options
	{
		std::uint32_t spp = 64;
		int tess = 0;
		bool hanika = true;
		bool points = true;
		bool sun = true;
		std::uint32_t seed = 1;
		bool previews = true;
		bool primaryOnly = false;
		bool labelMap = false;     // (accept amendment 4) --label-map: the completeness label of every pixel and the shape list (investigation)
		bool independent = false;  // estcheck: the independent estimator (PassFlags bit 1)
		bool pointEmitters = false;  // sensitivity run: every point light a point (radius 0)
		bool hairOneLayer = false;   // (S0.4 round 6, D4) hair counts as one layer
		bool hairBackSheets = false;  // (S0.4 round 7, R7.0) R6.1 (c), with --hair-one-layer
		bool hairStrands = false;     // (S0.4 round 8, R8.1) per-ray strand grouping, with --hair-one-layer (not with --hair-back-sheets)
		std::vector<std::string> onlyLights;
	};

	Options ParseOptions(int argc, char** argv, int a_first)
	{
		Options o;
		for (int i = a_first; i < argc; ++i) {
			const std::string a = argv[i];
			if (a == "--spp" && i + 1 < argc)
				o.spp = static_cast<std::uint32_t>(std::stoul(argv[++i]));
			else if (a == "--tess" && i + 1 < argc)
				o.tess = std::stoi(argv[++i]);
			else if (a == "--seed" && i + 1 < argc)
				o.seed = static_cast<std::uint32_t>(std::stoul(argv[++i]));
			else if (a == "--no-hanika")
				o.hanika = false;
			else if (a == "--no-points")
				o.points = false;
			else if (a == "--no-sun")
				o.sun = false;
			else if (a == "--no-previews")
				o.previews = false;
			else if (a == "--hair-one-layer")
				o.hairOneLayer = true;
			else if (a == "--hair-back-sheets")
				o.hairBackSheets = true;
			else if (a == "--hair-strands")
				o.hairStrands = true;
			else if (a == "--point-emitters")
				o.pointEmitters = true;
			else if (a == "--primary-only")
				o.primaryOnly = true;
			else if (a == "--label-map")
				o.labelMap = true;
		}
		return o;
	}

	/// RLE of a light's half-float visibility over its rect: pairs (u16 value, u16 run length - 1).
	void Rle(const std::vector<float>& a_vis, std::vector<std::uint16_t>& o_out)
	{
		std::size_t i = 0;
		while (i < a_vis.size()) {
			const std::uint16_t h = FloatToHalf(a_vis[i]);
			std::size_t j = i + 1;
			while (j < a_vis.size() && j - i < 65536 && FloatToHalf(a_vis[j]) == h)
				++j;
			o_out.push_back(h);
			o_out.push_back(static_cast<std::uint16_t>(j - i - 1));
			i = j;
		}
	}

	struct RenderResult
	{
		std::vector<float> sun;            // per pixel (-1 sky / not traced)
		std::vector<std::uint32_t> sunHit;  // (S0.4 round 3) sun_blocker_hit records: pixel, shape, primitive, distance, x, y, z (7 words each)
		std::vector<std::uint8_t> recvClass, recvMatch, sunBlocker, pointBlocker;
		std::vector<std::uint32_t> recvHit;  // (S0.4 round 4) per pixel: shape, primitive, barycentrics (2 x half), flags, point x, y, z (7 words)
		std::vector<float> irr;            // 12 per pixel (kernels.hlsl u5)
		std::vector<std::uint8_t> sunBack;  // per pixel: 1 = back-facing to the sun (G-buffer N.L <= 0): not graded
		std::vector<float> sunCastOnly;    // per pixel: the cast-shadow-flagged-only sun visibility (-1 sky / not traced)
		std::vector<float> delta;          // unmatched receivers: reference distance - depth distance
		json lights = json::array();
		std::vector<std::vector<float>> pointVis;  // per light, its rect (only kept when asked)
		std::vector<std::array<std::uint32_t, 4>> rects;
		json provenance;
	};

	/// Diagnostic for a light that is zero over the whole frame (spec-s03 §4.5): the first blocker toward the lamp for up to 256 in-range
	/// pixels spread over its rect, aggregated by shape (name, NIF, material, cast-shadow flag, on screen, Window Shadows Ultimate mask).
	json DumpBlockers(Tracer& a_t, const Scene& a_s, const Constants& a_c, const std::vector<float>& a_vis, const std::array<std::uint32_t, 4>& a_rect,
		const float* a_backfacing = nullptr, std::uint32_t a_carrier = 0, std::uint32_t a_carrierHand = 0)
	{
		const std::uint32_t rw = a_rect[2] - a_rect[0];
		std::vector<std::uint32_t> inRange;
		for (std::uint32_t k = 0; k < a_vis.size(); ++k)
			if (a_vis[k] >= 0)
				inRange.push_back(k);
		const std::uint32_t count = static_cast<std::uint32_t>(std::min<std::size_t>(256, inRange.size()));
		if (!count)
			return json::object();
		std::vector<float> in(2 * 1024 + 1024, 0.0f);
		std::vector<std::uint8_t> back(count, 0);
		for (std::uint32_t i = 0; i < count; ++i) {
			const std::uint32_t k = inRange[static_cast<std::size_t>(i) * inRange.size() / count];
			back[i] = a_backfacing && a_backfacing[k] > 0.5f ? 1 : 0;
			const std::uint32_t pix = (a_rect[1] + k / rw) * a_s.width + a_rect[0] + k % rw;
			std::memcpy(&in[i * 2], &pix, 4);
		}
		a_t.Write(a_t.vis.Get(), in.data(), in.size() * 4);
		Constants cd = a_c;
		cd.spp = count;
		a_t.Dispatch(a_t.psoDump.Get(), cd, count, 1);
		const auto out = a_t.gpu.Read<float>(a_t.vis.Get(), in.size());
		struct Agg
		{
			std::uint32_t rays = 0, layers = 0;
			double t = 0;
		};
		std::map<std::uint32_t, Agg> by;
		std::uint32_t none = 0;
		// Carried lights (round-3 review A2): each front-facing sample's first blocker relative to the carrier.
		std::map<std::string, std::uint32_t> rel;
		for (std::uint32_t i = 0; i < count; ++i) {
			std::uint32_t shape;
			std::memcpy(&shape, &out[i * 2], 4);
			if (a_carrier) {
				std::string r;
				if (back[i])
					r = "back-facing pixel";
				else if (shape == 0xFFFFFFFFu)
					r = "no blocker";
				else if (shape >= a_s.shapes.size())
					r = "not a receiver";
				else {
					const Shape& sh = a_s.shapes[shape];
					if (sh.owner == a_carrier && sh.character)
						r = sh.hand == 0 ? "carrier body" : sh.hand == a_carrierHand ? "carrier holding hand / held item (should be excluded: bug)" : "carrier other hand / item in the other hand";
					else if (sh.character)
						r = "another character";
					else
						r = "world geometry";
				}
				++rel[r];
			}
			std::uint32_t layers;
			std::memcpy(&layers, &out[2 * 1024 + i], 4);
			if (shape == 0xFFFFFFFFu) {
				++none;
				continue;
			}
			if (shape == 0xFFFFFFFEu)
				continue;
			auto& g = by[shape];
			++g.rays;
			g.layers += layers;
			g.t += out[i * 2 + 1];
		}
		std::vector<std::pair<std::uint32_t, Agg>> sorted(by.begin(), by.end());
		std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) { return a.second.rays > b.second.rays; });
		json list = json::array();
		for (std::size_t i = 0; i < sorted.size() && i < 12; ++i) {
			const auto& sh = a_s.shapes[sorted[i].first];
			std::string lower = sh.model;
			std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
			const std::size_t slash = lower.find_last_of("\\/");
			const std::string base = lower.substr(slash == std::string::npos ? 0 : slash + 1);
			const bool wsuMask = lower.starts_with("masks\\");  // Window Shadows Ultimate's window mask planes (Masks\Mask.nif)
			const bool wsuMesh = base.starts_with("ws_");  // its replacement architecture meshes (ws_*.nif)
			list.push_back({ { "shape", sh.name }, { "nif", sh.model }, { "source", sh.source }, { "class", ClassName(sh.cls) }, { "rays", sorted[i].second.rays },
				{ "meanDistance", sorted[i].second.t / sorted[i].second.rays }, { "partlyTransmittingLayersBefore", sorted[i].second.layers },
				{ "alphaTest", sh.alpha.test }, { "alphaBlend", sh.alpha.blend }, { "alphaThreshold", sh.alpha.threshold }, { "alphaTexture", sh.alpha.texture },
				{ "twoSided", ((sh.shaderFlags >> 36) & 1) != 0 }, { "castShadowFlag", sh.source == "terrain" || ((sh.shaderFlags >> 9) & 1) != 0 },
				{ "shaderFlags", std::format("{:016X}", sh.shaderFlags) },
				{ "visibleOnScreenPixels", sorted[i].first < a_t.visiblePixels.size() ? a_t.visiblePixels[sorted[i].first] : 0u },
				{ "windowShadowsUltimateMask", wsuMask }, { "windowShadowsUltimateMesh", wsuMesh } });
		}
		json res{ { "sampleRays", count }, { "noBlocker", none }, { "byShape", list } };
		if (a_carrier)
			res["relativeToCarrier"] = rel;
		return res;
	}

	/// One full reference run for one origin policy.
	void RunPasses(Tracer& a_t, const Scene& a_s, const Options& a_o, std::uint32_t a_policy, bool a_keepPointVis, RenderResult& o_r, const fs::path& a_out,
		const std::string& a_suffix)
	{
		const std::uint32_t W = a_s.width, H = a_s.height;
		const std::uint64_t n = static_cast<std::uint64_t>(W) * H;
		const std::uint64_t tilesAtStart = a_t.tiles;
		Constants c{};
		std::memcpy(c.invViewProj, a_s.viewProjInverse, sizeof(c.invViewProj));
		c.width = W;
		c.height = H;
		c.matrixRowVector = MatrixConvention(a_s);
		for (int i = 0; i < 3; ++i)
			c.eye[i] = static_cast<float>(a_t.eye[i]);
		c.spp = a_o.spp;
		c.passFlags = a_o.independent ? 2u : 0u;
		c.policy = a_policy;
		c.seed = a_o.seed;
		if (a_t.hairStrands)
			c.pad1 = a_t.strandTris;  // (S0.4 round 8) the strand kernels' TriCanon layout; 0 (as before) when the rule is off
		const bool sunOn = a_o.sun && (a_s.sunDiffuse[0] + a_s.sunDiffuse[1] + a_s.sunDiffuse[2]) > 0.0f && !a_s.interior;
		json prov = json::object();
		const auto ts = std::chrono::steady_clock::now();
		if (sunOn) {
			for (int i = 0; i < 3; ++i)
				c.toSun[i] = static_cast<float>(a_s.toSun[i]);
			c.toSun[3] = static_cast<float>(std::cos(a_s.sunHalfAngleDeg * 3.14159265358979 / 180.0));
			a_t.DispatchTiled(a_t.hairStrands ? a_t.psoSunS.Get() : a_t.psoSun.Get(), c, W, H);
			o_r.sun = a_t.gpu.Read<float>(a_t.vis.Get(), n);
			{
				const auto ir = a_t.gpu.Read<float>(a_t.irr.Get(), n * 12);
				o_r.sunCastOnly.resize(n);
				o_r.sunBack.assign(n, 0);
				for (std::uint64_t i = 0; i < n; ++i) {
					o_r.sunCastOnly[i] = ir[i * 12];
					o_r.sunBack[i] = o_r.sun[i] >= 0.0f && ir[i * 12 + 1] > 0.5f ? 1 : 0;
				}
				// (S0.4 round 3) The closest fully blocking hit of the fully shadowed pixels (as points_blocker_hit for the points).
				o_r.sunHit.clear();
				for (std::uint64_t i = 0; i < n; ++i) {
					std::uint32_t shape;
					std::memcpy(&shape, &ir[i * 12 + 2], 4);
					if (!(o_r.sun[i] >= 0.0f && o_r.sun[i] < 0.01f) || shape == 0xFFFFFFFFu)
						continue;
					std::uint32_t w[7] = { static_cast<std::uint32_t>(i), shape, 0, 0, 0, 0, 0 };
					std::memcpy(&w[2], &ir[i * 12 + 3], 4);
					std::memcpy(&w[3], &ir[i * 12 + 7], 4);
					std::memcpy(&w[4], &ir[i * 12 + 4], 12);
					o_r.sunHit.insert(o_r.sunHit.end(), w, w + 7);
				}
			}
			auto bl = a_t.gpu.Read<std::uint32_t>(a_t.blocker.Get(), n * 2);
			o_r.sunBlocker.assign(n, 0);
			for (std::uint64_t i = 0; i < n; ++i)
				o_r.sunBlocker[i] = static_cast<std::uint8_t>(bl[i * 2]);
		} else {
			o_r.sun.assign(n, -1.0f);
			o_r.sunCastOnly.assign(n, -1.0f);
			o_r.sunBack.assign(n, 0);
			o_r.sunBlocker.assign(n, 0);
		}
		prov["sunMs"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - ts).count();
		prov["sun"] = sunOn ? json{ { "traced", true }, { "toSun", { a_s.toSun[0], a_s.toSun[1], a_s.toSun[2] } }, { "halfAngleDeg", a_s.sunHalfAngleDeg } }
		                    : json{ { "traced", false }, { "why", a_s.interior ? "interior" : "the engine's directional light has no diffuse (or --no-sun)" } };

		// Point lights: every census light (not hidden, intensity > 0) with its screen rect.
		a_t.Clear(a_t.irr.Get(), n * 48);
		a_t.Clear(a_t.blocker.Get(), n * 8);
		const auto tp = std::chrono::steady_clock::now();
		std::ofstream pointsFile;
		if (!a_out.empty())
			pointsFile.open(a_out / ("points" + a_suffix + ".bin"), std::ios::binary);
		std::ofstream aimFile, blockerFile, backFile, allGeomFile;
		if (!a_out.empty()) {
			backFile.open(a_out / ("points_backfacing" + a_suffix + ".bin"), std::ios::binary);
			allGeomFile.open(a_out / ("points_allgeom" + a_suffix + ".bin"), std::ios::binary);
		}
		std::ofstream hitFile, posFile;  // (S0.4 round 2) the blocker map's exact hits; (round 3) their positions
		if (!a_out.empty()) {
			posFile.open(a_out / ("points_blocker_pos" + a_suffix + ".bin"), std::ios::binary);
			blockerFile.open(a_out / ("points_blocker" + a_suffix + ".bin"), std::ios::binary);
			hitFile.open(a_out / ("points_blocker_hit" + a_suffix + ".bin"), std::ios::binary);
		}
		if (!a_out.empty())
			aimFile.open(a_out / ("points_aim" + a_suffix + ".bin"), std::ios::binary);
		std::uint64_t pointRays = 0;
		std::uint32_t lightIndex = 0;
		o_r.lights = json::array();
		for (const auto& L : a_s.lights) {
			const std::uint32_t li = lightIndex++;
			if (!a_o.points)
				break;
			json lj{ { "index", li }, { "id", L.id }, { "kind", L.kind }, { "category", L.category }, { "name", L.name } };
			// Every light with a range is traced (spec-s03 §4.0); only the frame's uploaded, enabled, visible lights with a weight enter the
			// irradiance sums (the others: visibility only, provenance "weighted": false).
			const bool weighted = L.uploaded && !L.disabled && !L.hidden && L.intensity > 0.0f;
			lj["weighted"] = weighted;
			if (!weighted)
				lj["notWeightedWhy"] = !L.uploaded ? "not in the frame's uploaded light set" : L.disabled ? "disabled by the ISL light editor" : L.hidden ? "hidden" : "weight 0";
			lj["weightSource"] = L.uploaded ? (L.colorFromWindowLight ? "light buffer (colour: CS window light, production-derived)" : "light buffer") : "raw (not uploaded)";
			if (L.radius <= 0.0f) {
				lj["traced"] = false;
				lj["why"] = "no radius";
				o_r.lights.push_back(lj);
				continue;
			}
			// Screen rect: the projection of the light sphere's bounding box (clipped); behind-camera corners make it the full screen.
			const double rel[3] = { L.pos[0] - a_s.posAdjust[0], L.pos[1] - a_s.posAdjust[1], L.pos[2] - a_s.posAdjust[2] };
			double x0 = 1e30, y0 = 1e30, x1 = -1e30, y1 = -1e30;
			bool behind = false;
			for (int k = 0; k < 8; ++k) {
				const double p[4] = { rel[0] + ((k & 1) ? L.radius : -L.radius), rel[1] + ((k & 2) ? L.radius : -L.radius), rel[2] + ((k & 4) ? L.radius : -L.radius), 1.0 };
				double r[4]{};
				for (int i = 0; i < 4; ++i)
					for (int j = 0; j < 4; ++j)
						r[i] += a_s.viewProj[i * 4 + j] * p[j];  // camera.json viewProj: column vectors (clip = VP x p)
				if (r[3] <= 1e-3) {
					behind = true;
					break;
				}
				const double sx = (r[0] / r[3] * 0.5 + 0.5) * W, sy = (0.5 - r[1] / r[3] * 0.5) * H;
				x0 = std::min(x0, sx);
				y0 = std::min(y0, sy);
				x1 = std::max(x1, sx);
				y1 = std::max(y1, sy);
			}
			std::array<std::uint32_t, 4> rect{ 0, 0, W, H };
			if (!behind) {
				rect = { static_cast<std::uint32_t>(std::clamp(std::floor(x0), 0.0, double(W))), static_cast<std::uint32_t>(std::clamp(std::floor(y0), 0.0, double(H))),
					static_cast<std::uint32_t>(std::clamp(std::ceil(x1) + 1, 0.0, double(W))), static_cast<std::uint32_t>(std::clamp(std::ceil(y1) + 1, 0.0, double(H))) };
			}
			if (rect[2] <= rect[0] || rect[3] <= rect[1]) {
				lj["traced"] = false;
				lj["why"] = "off screen";
				o_r.lights.push_back(lj);
				continue;
			}
			c.light[0] = static_cast<float>(rel[0]);
			c.light[1] = static_cast<float>(rel[1]);
			c.light[2] = static_cast<float>(rel[2]);
			c.light[3] = a_o.pointEmitters ? 0.0f : L.declaredSize;
			c.carrier = L.carried && L.hand ? L.ref : 0u;
			c.carrierHand = L.carried ? L.hand : 0u;
			for (int i = 0; i < 3; ++i)
				c.spot[i] = L.spotDir[i];
			c.spot[3] = L.spot ? L.spotCos : -2.0f;
			c.passFlags = (weighted ? 0u : 1u) | (a_o.independent ? 2u : 0u);
			c.lightRange[0] = L.radius;
			c.lightRange[1] = L.isl ? 1.0f : 0.0f;
			c.lightRange[2] = L.sizeBias;
			c.lightRange[3] = L.fadeZone;  // ISL: InverseSquareLighting.cpp:115
			for (int i = 0; i < 3; ++i)
				c.lightColor[i] = L.color[i] * L.fade;  // Lighting.hlsl:4479 colour x fade (x the attenuation)
			std::memcpy(c.rect, rect.data(), sizeof(c.rect));
			c.lightIndex = li;
			const std::uint32_t rw = rect[2] - rect[0], rh = rect[3] - rect[1];
			a_t.DispatchTiled(a_t.hairStrands ? a_t.psoPointS.Get() : a_t.psoPoint.Get(), c, rw, rh);
			const std::uint64_t rn = static_cast<std::uint64_t>(rw) * rh;
			auto v = a_t.gpu.Read<float>(a_t.vis.Get(), 14 * rn);
			auto writeHalfRle = [&](std::ofstream& a_file, std::uint64_t a_offset) {
				std::vector<float> sect(v.begin() + static_cast<std::ptrdiff_t>(a_offset), v.begin() + static_cast<std::ptrdiff_t>(a_offset + rn));
				std::vector<std::uint16_t> rle;
				Rle(sect, rle);
				const std::uint32_t header[6] = { li, rect[0], rect[1], rect[2], rect[3], static_cast<std::uint32_t>(rle.size() / 2) };
				a_file.write(reinterpret_cast<const char*>(header), sizeof(header));
				a_file.write(reinterpret_cast<const char*>(rle.data()), static_cast<std::streamsize>(rle.size() * 2));
			};
			if (backFile)
				writeHalfRle(backFile, 4 * rn);  // 1 = back-facing for this light (N.L <= 0, G-buffer normal): not graded
			if (allGeomFile && c.carrier)
				writeHalfRle(allGeomFile, 3 * rn);  // carried lights: visibility with the hand and held item blocking too
			if (blockerFile) {
				// Per light: the closest fully blocking shape per pixel (0xFFFFFFFF none), RLE of (value, count) uint32 pairs (leak metric).
				std::vector<std::uint32_t> runs;
				std::uint32_t prev = 0, count = 0;
				for (std::uint64_t k = 0; k < rn; ++k) {
					std::uint32_t b;
					std::memcpy(&b, &v[2 * rn + k], 4);
					if (!(v[k] >= 0.0f && v[k] < 0.01f))
						b = 0xFFFFFFFFu;  // kept only where the light is fully shadowed (the leak metric's pixels): the file stays small
					if (count && b == prev)
						++count;
					else {
						if (count)
							runs.insert(runs.end(), { prev, count });
						prev = b;
						count = 1;
					}
				}
				if (count)
					runs.insert(runs.end(), { prev, count });
				const std::uint32_t header[6] = { li, rect[0], rect[1], rect[2], rect[3], static_cast<std::uint32_t>(runs.size() / 2) };
				blockerFile.write(reinterpret_cast<const char*>(header), sizeof(header));
				blockerFile.write(reinterpret_cast<const char*>(runs.data()), static_cast<std::streamsize>(runs.size() * 4));
			}
			if (hitFile) {
				// (S0.4 round 2) For the same pixels as points_blocker.bin (fully shadowed, a blocking shape): the closest blocking hit's primitive
				// and its exact distance from the receiver point. Header {light, rect, count}, then count x {pixel index in the rect, primitive, t}.
				std::vector<std::uint32_t> recs;
				for (std::uint64_t k = 0; k < rn; ++k) {
					std::uint32_t b;
					std::memcpy(&b, &v[2 * rn + k], 4);
					if (!(v[k] >= 0.0f && v[k] < 0.01f) || b == 0xFFFFFFFFu)
						continue;
					std::uint32_t prim, t;
					std::memcpy(&prim, &v[5 * rn + k], 4);
					std::memcpy(&t, &v[6 * rn + k], 4);
					recs.insert(recs.end(), { static_cast<std::uint32_t>(k), prim, t });
				}
				const std::uint32_t header[6] = { li, rect[0], rect[1], rect[2], rect[3], static_cast<std::uint32_t>(recs.size() / 3) };
				hitFile.write(reinterpret_cast<const char*>(header), sizeof(header));
				hitFile.write(reinterpret_cast<const char*>(recs.data()), static_cast<std::streamsize>(recs.size() * 4));
			}
			if (posFile) {
				// (S0.4 round 3) The same pixels: {pixel index in the rect, x, y, z} of the hit (camera-relative, snapshot camera).
				std::vector<std::uint32_t> recs;
				for (std::uint64_t k = 0; k < rn; ++k) {
					std::uint32_t b;
					std::memcpy(&b, &v[2 * rn + k], 4);
					if (!(v[k] >= 0.0f && v[k] < 0.01f) || b == 0xFFFFFFFFu)
						continue;
					std::uint32_t w[4] = { static_cast<std::uint32_t>(k), 0, 0, 0 };
					for (int axis = 0; axis < 3; ++axis) {
						const double x = static_cast<double>(v[(10 + axis) * rn + k]) + static_cast<double>(v[(7 + axis) * rn + k]) * static_cast<double>(v[13 * rn + k]);
						const float xf = static_cast<float>(x);
						std::memcpy(&w[1 + axis], &xf, 4);
					}
					recs.insert(recs.end(), w, w + 4);
				}
				const std::uint32_t header[6] = { li, rect[0], rect[1], rect[2], rect[3], static_cast<std::uint32_t>(recs.size() / 4) };
				posFile.write(reinterpret_cast<const char*>(header), sizeof(header));
				posFile.write(reinterpret_cast<const char*>(recs.data()), static_cast<std::streamsize>(recs.size() * 4));
			}
			if (c.carrier) {
				std::vector<float> vis0(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(rn));
				lj["carriedFirstBlockers"] = DumpBlockers(a_t, a_s, c, vis0, rect, &v[4 * rn], c.carrier, c.carrierHand);
				const auto mv = a_s.handTrianglesMoved.find({ c.carrier, static_cast<std::uint8_t>(c.carrierHand) });
				lj["handTrianglesMovedVsHeaviestBone"] = mv == a_s.handTrianglesMoved.end() ? 0ull : mv->second;
				{
					std::uint64_t front = 0;
					double sf = 0;
					for (std::uint64_t k = 0; k < rn; ++k)
						if (v[k] >= 0 && v[4 * rn + k] < 0.5f) {
							++front;
							sf += v[k];
						}
					lj["meanVisibilityFrontFacing"] = front ? sf / front : 0.0;
					lj["frontFacingPixels"] = front;
				}
			}
			std::uint64_t inRange = 0;
			double sumVis = 0, sumCast = 0;
			for (std::uint64_t k = 0; k < rn; ++k)
				if (v[k] >= 0) {
					++inRange;
					sumVis += v[k];
					sumCast += v[rn + k];
				}
			v.resize(rn);
			pointRays += inRange * a_o.spp;
			lj["traced"] = true;
			lj["rect"] = rect;
			lj["pixelsInRange"] = inRange;
			lj["meanVisibility"] = inRange ? sumVis / inRange : 0.0;
			lj["meanVisibilityCastShadowFlaggedOnly"] = inRange ? sumCast / inRange : 0.0;
			lj["wholeFrameZero"] = inRange > 0 && sumVis / inRange < 1e-3;
			lj["aimed"] = L.aimed;
			lj["rtSource"] = L.rtSource;
			lj["game"] = { { "radius", L.radius }, { "fade", L.fade }, { "color", { L.color[0], L.color[1], L.color[2] } }, { "isl", L.isl }, { "sizeBias", L.sizeBias }, { "fadeZone", L.fadeZone }, { "shadowLight", L.shadowLight } };
			if (inRange > 0 && sumVis / inRange < 1e-3)
				lj["firstBlockers"] = DumpBlockers(a_t, a_s, c, v, rect);
			if (L.aimed && L.aimKnown) {
				// Aimed fill (spec-s03 §10): the same receivers, rays to production's aim point instead of the lamp (visibility only).
				Constants ca = c;
				for (int i = 0; i < 3; ++i)
					ca.target[i] = static_cast<float>(L.aimTarget[i] - a_s.posAdjust[i]);
				ca.target[3] = 1.0f;
				a_t.DispatchTiled(a_t.hairStrands ? a_t.psoPointS.Get() : a_t.psoPoint.Get(), ca, rw, rh);
				auto va = a_t.gpu.Read<float>(a_t.vis.Get(), rn);
				double sa = 0;
				std::uint64_t na = 0;
				for (const float x : va)
					if (x >= 0) {
						sa += x;
						++na;
					}
				lj["meanVisibilityTowardAimPoint"] = na ? sa / na : 0.0;
				lj["aimPoint"] = { L.aimTarget[0], L.aimTarget[1], L.aimTarget[2] };
				if (aimFile && na) {
					std::vector<std::uint16_t> rle;
					Rle(va, rle);
					const std::uint32_t header[6] = { li, rect[0], rect[1], rect[2], rect[3], static_cast<std::uint32_t>(rle.size() / 2) };
					aimFile.write(reinterpret_cast<const char*>(header), sizeof(header));
					aimFile.write(reinterpret_cast<const char*>(rle.data()), static_cast<std::streamsize>(rle.size() * 2));
				}
			}
			lj["sourceRadius"] = c.light[3];
			lj["sourceRadiusFrom"] = a_o.pointEmitters ? std::string("sensitivity run: point emitter") : "production's declared emitter size: " + L.sizeRule;
			lj["carried"] = L.carried;
			lj["carrierHand"] = L.hand;
			lj["carrierExcluded"] = c.carrier != 0u;
			if (c.carrier)
				lj["carrierRef"] = std::format("{:08X}", c.carrier);
			{
				// Data-quality flag: share of 64 source sample points inside closed geometry (6 axis rays all hitting back faces).
				a_t.Dispatch(a_t.psoInside.Get(), c, 64, 1);
				auto in = a_t.gpu.Read<float>(a_t.vis.Get(), 64);
				double inside = 0;
				for (const float x : in)
					inside += x;
				lj["sourceInsideClosedGeometry"] = inside / 64.0;
			}
			lj["falloff"] = L.isl ? "ISL" : "game curve 1 - (d / radius)^2";
			if (pointsFile && inRange) {
				std::vector<std::uint16_t> rle;
				Rle(v, rle);
				const std::uint32_t header[6] = { li, rect[0], rect[1], rect[2], rect[3], static_cast<std::uint32_t>(rle.size() / 2) };
				pointsFile.write(reinterpret_cast<const char*>(header), sizeof(header));
				pointsFile.write(reinterpret_cast<const char*>(rle.data()), static_cast<std::streamsize>(rle.size() * 2));
				lj["runs"] = rle.size() / 2;
			}
			if (a_keepPointVis) {
				o_r.pointVis.push_back(std::move(v));
				o_r.rects.push_back(rect);
			}
			o_r.lights.push_back(lj);
		}
		prov["pointMs"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - tp).count();
		prov["pointRays"] = pointRays;
		prov["gpuTiles"] = a_t.tiles - tilesAtStart;
		o_r.irr = a_t.gpu.Read<float>(a_t.irr.Get(), n * 12);
		auto bl = a_t.gpu.Read<std::uint32_t>(a_t.blocker.Get(), n * 2);
		o_r.pointBlocker.assign(n, 0);
		for (std::uint64_t i = 0; i < n; ++i)
			o_r.pointBlocker[i] = static_cast<std::uint8_t>(bl[i * 2]);
		o_r.provenance = prov;
	}

	bool Prepare(const fs::path& a_snapshot, int a_tess, Scene& o_s, Screen& o_screen, Tracer& o_t, json& o_prov)
	{
		std::string error;
		const auto t0 = std::chrono::steady_clock::now();
		if (!LoadScene(a_snapshot, o_s, a_tess, error)) {
			std::printf("FAILED: %s\n", error.c_str());
			return false;
		}
		std::string screenNote;
		if (!LoadScreen(o_s, o_screen, screenNote)) {
			std::printf("FAILED: %s\n", screenNote.c_str());
			return false;
		}
		{
			// (accept amendment 4, 4.1)
			const auto& w = o_s.wind;
			o_prov["foliagePose"] = { { "pose", w.enabled ? "wind.json (WindFoliageCS formula)" : "REST (SCREF_REST_FOLIAGE)" }, { "instances", w.instances }, { "instancesWithoutValues", w.withoutValues },
				{ "instancesOfAnotherFrame", w.staleFrame }, { "shapesPosed", w.shapesPosed }, { "treeAnimShapesWithoutRecord", w.treeAnimWithoutRecord }, { "verticesMoved", w.verticesMoved },
				{ "maxDisplacement", w.maxDisplacement } };
		}
		o_prov["loadMs"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		{
			// Character data check: the longest edges / Phong displacements (broken skinning shows as huge triangles).
			std::vector<const Shape*> ch;
			for (const auto& sh : o_s.shapes) {
				if (sh.character)
					ch.push_back(&sh);
				o_s.phongMaxDisplacement = std::max(o_s.phongMaxDisplacement, sh.phongDisplacement);
			}
			std::sort(ch.begin(), ch.end(), [](const Shape* a, const Shape* b) { return a->maxEdge > b->maxEdge; });
			json top = json::array();
			for (std::size_t i = 0; i < ch.size() && i < 6; ++i)
				top.push_back({ { "shape", ch[i]->name }, { "nif", ch[i]->model }, { "maxEdge", ch[i]->maxEdge }, { "phongDisplacement", ch[i]->phongDisplacement }, { "skinned", ch[i]->skinned } });
			o_prov["characterLongestEdges"] = top;
		}
		if (!screenNote.empty())
			o_prov["screenNote"] = screenNote;
		// Fidelity pairs: production's aim points of aimed fills (kSourceAim = 64 in GpuSource info[0]; spot[0..2] = the aim point, camera-
		// relative to the recorded trace camera), matched to census lights by rtSource = slot. Library snapshots: aimed lights flagged only.
		if (fs::exists(a_snapshot / "backend" / "stream.bin")) {
			const BackendSources src = ReadBackendSources(a_snapshot);
			int known = 0;
			if (src.ok)
				for (auto& L : o_s.lights) {
					if (L.rtSource < 0 || static_cast<std::size_t>(L.rtSource) >= src.gpu.size())
						continue;
					const auto& g = src.gpu[static_cast<std::size_t>(L.rtSource)];
					std::uint32_t info0;
					std::memcpy(&info0, &g[12], 4);
					if ((info0 & 64u) && !L.aimKnown) {  // (minor 3: the census aim takes precedence)
						for (int i = 0; i < 3; ++i)
							L.aimTarget[i] = g[8 + i] + src.camera[i];
						L.aimKnown = true;
						L.aimed = true;
						++known;
					}
				}
			o_prov["aimPoints"] = src.ok ? json(known) : json(src.error);
		}
		o_t.tess = a_tess;
		o_t.gpu.Init();
		o_t.CreatePipelines();
		o_t.UploadScene(o_s, o_screen);
		o_prov["gpu"] = o_t.gpu.adapter;
		o_prov["texturesNotCreated"] = o_t.texturesSkipped;
		o_prov["upload"] = o_t.timings;
		return true;
	}

	/// (accept amendment 4, 4.3) The engine's depth bias of opaque decals, read from SkyrimSE.exe 1.5.97 (static constants, 0xD891F0 / 0xD89230): the
	/// viewport MaxDepth step and the rasterizer state of depth bias mode 6 (exteriors) and 7 (sun shadows off: interiors).
	struct DecalBias
	{
		int mode;
		double viewport, constant, slope;  // MaxDepth -= viewport; DepthBias (D24 codes); SlopeScaledDepthBias
	};
	DecalBias DecalBiasOf(bool a_interior)
	{
		char off[8]{};  // counter-test: the same ray test without the bias
		std::size_t len = 0;
		if (getenv_s(&len, off, "SCREF_DECAL_NOBIAS") == 0 && off[0] == '1')
			return { -1, 0.0, 0.0, 0.0 };
		return a_interior ? DecalBias{ 7, 1.5e-5, 0.0, 0.0 } : DecalBias{ 6, 2.6e-5, -1.0, -0.65 };
	}

	struct DecalHit
	{
		std::uint32_t pixel, decal;
		float t;       // the distance the biased depth decodes to
		float tPlain;  // the geometric distance
	};

	/// Every recorded opaque decal triangle hit by the rays of the wanted pixels, with the distance its biased depth gives. Sorted by pixel.
	/// Biased depth (the viewport step, then the rasterizer state, D3D11 functional spec): z' = z (1 - v) + DepthBias 2^-24 + slope max(|dz/dx|, |dz/dy|);
	/// the clamp (-100) never acts. z is affine on screen over a plane, so the pixel derivatives come from the neighbouring rays.
	std::vector<DecalHit> DecalHits(const Scene& a_s, const Screen& a_screen, const std::vector<std::uint8_t>& a_wanted, const DecalBias& a_bias)
	{
		std::vector<DecalHit> out;
		const std::int64_t W = a_s.width, H = a_s.height;
		const double* eye = a_screen.eye;
		for (std::uint32_t di = 0; di < a_s.decals.size(); ++di) {
			const auto& D = a_s.decals[di];
			for (std::size_t tri = 0; tri + 2 < D.indices.size(); tri += 3) {
				double v[3][3];
				for (int k = 0; k < 3; ++k)
					for (int c = 0; c < 3; ++c)
						v[k][c] = double(D.positions[D.indices[tri + k] * 3 + c]) - eye[c];
				// Screen box (viewProj rows, column vectors); a triangle crossing the eye plane takes the whole screen.
				double lo[2] = { 1e30, 1e30 }, hi[2] = { -1e30, -1e30 };
				bool whole = false;
				int behind = 0;
				for (int k = 0; k < 3; ++k) {
					const float* m = a_s.viewProj;
					auto row = [&](int i) { return double(m[i * 4]) * v[k][0] + double(m[i * 4 + 1]) * v[k][1] + double(m[i * 4 + 2]) * v[k][2]; };
					const double w = row(3);
					if (w <= 1.0) {
						whole = true;
						behind += w <= 0.0 ? 1 : 0;
						continue;
					}
					const double sx = (row(0) / w * 0.5 + 0.5) * double(W), sy = (0.5 - row(1) / w * 0.5) * double(H);
					lo[0] = std::min(lo[0], sx), hi[0] = std::max(hi[0], sx);
					lo[1] = std::min(lo[1], sy), hi[1] = std::max(hi[1], sy);
				}
				if (behind == 3)
					continue;
				std::int64_t x0 = 0, x1 = W - 1, y0 = 0, y1 = H - 1;
				if (!whole) {
					if (hi[0] < -1 || hi[1] < -1 || lo[0] > double(W) + 1 || lo[1] > double(H) + 1)
						continue;
					x0 = std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(lo[0])) - 1), x1 = std::min<std::int64_t>(W - 1, static_cast<std::int64_t>(std::ceil(hi[0])) + 1);
					y0 = std::max<std::int64_t>(0, static_cast<std::int64_t>(std::floor(lo[1])) - 1), y1 = std::min<std::int64_t>(H - 1, static_cast<std::int64_t>(std::ceil(hi[1])) + 1);
				}
				const double e1[3] = { v[1][0] - v[0][0], v[1][1] - v[0][1], v[1][2] - v[0][2] }, e2[3] = { v[2][0] - v[0][0], v[2][1] - v[0][1], v[2][2] - v[0][2] };
				const double N[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
				const double plane = N[0] * v[0][0] + N[1] * v[0][1] + N[2] * v[0][2];  // N . p of the triangle's plane (eye at the origin)
				if (plane == 0.0 || (plane > 0.0 && !D.twoSided))  // front faces point at the eye: N . p < 0 (cross(e1, e2) along the normals, spec-s03 2.3)
					continue;
				// z on the plane along pixel j's ray (valid outside the triangle and behind the eye too: 1 / t is affine on screen).
				auto zAt = [&](std::int64_t a_x, std::int64_t a_y) {
					const std::size_t j = static_cast<std::size_t>(a_y * W + a_x);
					const double nd = N[0] * a_screen.rayDirT[j * 4] + N[1] * a_screen.rayDirT[j * 4 + 1] + N[2] * a_screen.rayDirT[j * 4 + 2];
					return a_screen.zA[j] + a_screen.zOffset + a_screen.zB[j] * (nd / plane);
				};
				for (std::int64_t y = y0; y <= y1; ++y)
					for (std::int64_t x = x0; x <= x1; ++x) {
						const std::size_t i = static_cast<std::size_t>(y * W + x);
						if (!a_wanted[i])
							continue;
						const double d[3] = { a_screen.rayDirT[i * 4], a_screen.rayDirT[i * 4 + 1], a_screen.rayDirT[i * 4 + 2] };
						const double nd = N[0] * d[0] + N[1] * d[1] + N[2] * d[2];
						if (nd == 0.0)
							continue;
						const double t = plane / nd;
						if (t <= 0)
							continue;
						const double q[3] = { d[0] * t - v[0][0], d[1] * t - v[0][1], d[2] * t - v[0][2] };
						auto cross = [](const double* a, const double* b, double* o) {
							o[0] = a[1] * b[2] - a[2] * b[1], o[1] = a[2] * b[0] - a[0] * b[2], o[2] = a[0] * b[1] - a[1] * b[0];
						};
						const double nn = N[0] * N[0] + N[1] * N[1] + N[2] * N[2];
						double c1[3], c2[3];
						cross(q, e2, c1);
						cross(e1, q, c2);
						const double u = (c1[0] * N[0] + c1[1] * N[1] + c1[2] * N[2]) / nn, w = (c2[0] * N[0] + c2[1] * N[1] + c2[2] * N[2]) / nn;
						if (u < 0 || w < 0 || u + w > 1)
							continue;
						const double z = zAt(x, y);
						const double dzx = std::fabs(x + 1 < W ? zAt(x + 1, y) - z : z - zAt(x - 1, y)), dzy = std::fabs(y + 1 < H ? zAt(x, y + 1) - z : z - zAt(x, y - 1));
						const double zb = z * (1.0 - a_bias.viewport) + a_bias.constant / 16777216.0 + a_bias.slope * std::max(dzx, dzy);
						const double den = zb - (a_screen.zA[i] + a_screen.zOffset);
						const double tb = den != 0.0 ? a_screen.zB[i] / den : -1.0;
						if (tb > 0)
							out.push_back({ static_cast<std::uint32_t>(i), di, static_cast<float>(tb), static_cast<float>(t) });
					}
			}
		}
		std::sort(out.begin(), out.end(), [](const DecalHit& a, const DecalHit& b) { return a.pixel != b.pixel ? a.pixel < b.pixel : a.t < b.t; });
		return out;
	}

	/// (accept amendment 4, 4.4 and addendum 4a) Grass by the G-buffer gloss code alone (true), or code and land 0-100 units behind (false). Set by the
	/// registered uniqueness test over the exterior captures; a capture that fails the same test on its own pixels falls back to code and land.
	constexpr bool kGrassGlossAlone = true;

	void PrimaryPass(Tracer& a_t, const Scene& a_s, Screen& a_screen, RenderResult& o_r, json& o_prov, const fs::path& a_labelMap = {})
	{
		const std::uint32_t W = a_s.width, H = a_s.height;
		const std::uint64_t n = static_cast<std::uint64_t>(W) * H;
		Constants c{};
		std::memcpy(c.invViewProj, a_s.viewProjInverse, sizeof(c.invViewProj));
		c.width = W;
		c.height = H;
		c.matrixRowVector = MatrixConvention(a_s);
		for (int i = 0; i < 3; ++i)
			c.eye[i] = static_cast<float>(a_t.eye[i]);
		// Phase 2: each tessellated shape's smooth surface lies within its own Phong displacement bound of the game's flat triangles (measured in
		// the tessellation: sub-triangles interpolate their vertices' displacements, so no point is further); the shape's bound joins its receiver
		// match (ShapeInfo.matchTolerance, kernels.hlsl Primary). 0 in phase 1.
		const auto t0 = std::chrono::steady_clock::now();
		a_t.Dispatch(a_t.psoPrimary.Get(), c, W, H);
		auto r = a_t.gpu.Read<std::uint32_t>(a_t.receiver.Get(), n * 4);
		if (a_s.depthFromVs)
			o_prov["depthCalibration"] = "not run: minor 3, the depth decoded with the recorded VS b12 ViewProj (D6)";
		else {
			// Depth calibration (spec-s03 §3.1): the game's depth relates to camera.json's viewProj up to a constant offset of the z mapping (the
			// frame was rasterised with a slightly different far plane; the offset shows as a t^2-growing distance difference on every static
			// surface). Measured, not assumed: the median of z_depth - z(reference hit) over static hits within 1 % of the depth distance.
			std::vector<double> eps;
			eps.reserve(1 << 20);
			for (std::uint64_t i = 0; i < n; i += 3) {
				if (!(r[i * 4 + 3] & 2u) || r[i * 4] >= a_s.shapes.size() || a_s.shapes[r[i * 4]].cls != kClsStatic)
					continue;
				float t;
				std::memcpy(&t, &r[i * 4 + 2], 4);
				const double td = a_screen.rayDirT[i * 4 + 3];
				if (td <= 0 || t <= 0 || std::fabs(t - td) > 0.01 * td)
					continue;
				eps.push_back(a_screen.depth[i] - (a_screen.zA[i] + a_screen.zB[i] / t));
			}
			double offset = 0.0, spread = 0.0;
			if (eps.size() > 1000) {
				std::nth_element(eps.begin(), eps.begin() + eps.size() / 2, eps.end());
				offset = eps[eps.size() / 2];
				std::vector<double> dev(eps.size());
				for (std::size_t k = 0; k < eps.size(); ++k)
					dev[k] = std::fabs(eps[k] - offset);
				std::nth_element(dev.begin(), dev.begin() + dev.size() / 2, dev.end());
				spread = dev[dev.size() / 2];
			}
			o_prov["depthCalibration"] = { { "zOffset", offset }, { "zOffsetInDepthCodes", offset * 16777215.0 }, { "madInDepthCodes", spread * 16777215.0 },
				{ "samples", eps.size() }, { "applied", eps.size() > 1000 } };
			if (eps.size() > 1000) {
				a_screen.ApplyDepthOffset(offset);
				a_t.gpu.Flush();
				a_t.rayDirT = a_t.gpu.Upload(a_screen.rayDirT.data(), a_screen.rayDirT.size() * 4);
				a_t.tBound = a_t.gpu.Upload(a_screen.tBound.data(), a_screen.tBound.size() * 4);
				a_t.gpu.Flush();
				a_t.Dispatch(a_t.psoPrimary.Get(), c, W, H);
				r = a_t.gpu.Read<std::uint32_t>(a_t.receiver.Get(), n * 4);
			}
		}
		auto rp = a_t.gpu.Read<float>(a_t.recvPoint.Get(), n * 4);
		auto rn = a_t.gpu.Read<float>(a_t.recvNormal.Get(), n * 4);
		o_r.delta.assign(n, 0.0f);
		std::uint64_t refFarther[kClassCount]{}, refNearer[kClassCount]{};
		std::uint64_t charDeltaHist[6]{};  // |delta| of character hits: <0.05, <0.2, <1, <4, <16, >=16 units
		o_prov["primaryMs"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
		o_prov["eye"] = { a_t.eye[0], a_t.eye[1], a_t.eye[2] };
		o_prov["receiverRays"] = "double precision from camera.json viewProj (column vectors): direction from the eye through the pixel centre, distance from the 24-bit depth code";
		o_r.recvClass.assign(n, 0);
		o_r.recvHit.resize(static_cast<std::size_t>(n) * 7);
		for (std::uint64_t i = 0; i < n; ++i) {
			o_r.recvHit[i * 7] = r[i * 4];
			o_r.recvHit[i * 7 + 1] = r[i * 4 + 1];
			std::memcpy(&o_r.recvHit[i * 7 + 2], &rp[i * 4 + 3], 4);
			o_r.recvHit[i * 7 + 3] = r[i * 4 + 3];
			std::memcpy(&o_r.recvHit[i * 7 + 4], &rp[i * 4], 12);
		}
		a_t.visiblePixels.assign(a_s.shapes.size(), 0u);
		o_r.recvMatch.assign(n, 255);
		std::uint64_t sky = 0, matched = 0, unmatchedHit = 0, unmatchedMiss = 0, water = 0;
		std::uint64_t byClass[kClassCount]{};
		// Unexplained depth pixels by distance (units): < 512, < 2048, < 8192, < 32768, beyond.
		std::uint64_t unexplainedByDist[5]{};
		for (std::uint64_t i = 0; i < n; ++i) {
			const std::uint32_t flags = r[i * 4 + 3];
			const bool hasDepth = !(r[i * 4] == 0xFFFFFFFFu && (flags >> 8) == 0);
			if (!hasDepth) {
				++sky;
				continue;
			}
			std::uint8_t cls = static_cast<std::uint8_t>((flags >> 8) & 0xFF);
			const bool match = flags & 1;
			if (!match) {
				// A water plane? (the depth point lies on it within 1 unit)
				const double p[3] = { rp[i * 4] + a_s.posAdjust[0], rp[i * 4 + 1] + a_s.posAdjust[1], rp[i * 4 + 2] + a_s.posAdjust[2] };
				for (const auto& w : a_s.waterPlanes)
					if (std::fabs(w[0] * p[0] + w[1] * p[1] + w[2] * p[2] - w[3]) < 2.0) {  // NiPlane: normal . p = constant; 2 units for the surface's waves
						cls = kClsWater;
						break;
					}
				if (cls == kClsWater)
					++water;
				else {
					(flags & 2) ? ++unmatchedHit : ++unmatchedMiss;
					if (flags & 2) {
						const float dl = rn[i * 4 + 3];
						o_r.delta[i] = dl;
						const std::uint8_t hc = r[i * 4] < a_s.shapes.size() ? a_s.shapes[r[i * 4]].cls : kClsUnknown;
						(dl > 0 ? refFarther : refNearer)[hc]++;
					}
					const double d = std::sqrt(double(rp[i * 4]) * rp[i * 4] + double(rp[i * 4 + 1]) * rp[i * 4 + 1] + double(rp[i * 4 + 2]) * rp[i * 4 + 2]);
					unexplainedByDist[d < 512 ? 0 : d < 2048 ? 1 : d < 8192 ? 2 : d < 32768 ? 3 : 4]++;
					// Known data gaps (labels, not graded; spec-s03 section 5): D1 inside a missing skinned world shape's bound sphere; D3 a
					// first-person frame's pixel within 120 units of the camera; D2 an exterior pixel the reference sees as land 0-100 units
					// behind the depth (grass / ground cover above the land).
					for (const auto& m : a_s.missingShapes) {
						const double dx = rp[i * 4] - m.centre[0], dy = rp[i * 4 + 1] - m.centre[1], dz = rp[i * 4 + 2] - m.centre[2];
						if (dx * dx + dy * dy + dz * dz <= double(m.radius) * m.radius) {
							cls = kClsGapSkinnedWorld;
							break;
						}
					}
					if (cls == kClsUnknown && a_s.firstPerson && !a_s.d3Present && d < 120.0)
						cls = kClsGapFirstPerson;
					if (cls == kClsUnknown && !a_s.interior && (flags & 2) && r[i * 4] < a_s.shapes.size() && a_s.shapes[r[i * 4]].cls == kClsTerrain &&
						o_r.delta[i] > 0.0f && o_r.delta[i] < 100.0f)
						cls = kClsGapGrass;
				}
			} else {
				++matched;
				if (r[i * 4] < a_t.visiblePixels.size())
					++a_t.visiblePixels[r[i * 4]];
			}
			o_r.recvClass[i] = cls;
			o_r.recvMatch[i] = match ? 1 : 0;
			++byClass[cls];
		}
		for (std::uint64_t i = 0; i < n; ++i) {
			if (!(r[i * 4 + 3] & 2u) || r[i * 4] >= a_s.shapes.size() || !a_s.shapes[r[i * 4]].character)
				continue;
			const float a = std::fabs(rn[i * 4 + 3]);
			charDeltaHist[a < 0.05f ? 0 : a < 0.2f ? 1 : a < 1.0f ? 2 : a < 4.0f ? 3 : a < 16.0f ? 4 : 5]++;
		}
		// |delta| / depth distance of every hit pixel (matched or not) by hit class: how far the reference surface is from the game's depth.
		std::uint64_t relHist[kClassCount][7]{};
		for (std::uint64_t i = 0; i < n; ++i) {
			if (!(r[i * 4 + 3] & 2u) || r[i * 4] >= a_s.shapes.size())
				continue;
			float t;
			std::memcpy(&t, &r[i * 4 + 2], 4);
			const float dt = t - rn[i * 4 + 3];
			const double rel = dt > 0 ? std::fabs(rn[i * 4 + 3]) / dt : 1.0;
			const int b = rel < 1e-6 ? 0 : rel < 1e-5 ? 1 : rel < 1e-4 ? 2 : rel < 1e-3 ? 3 : rel < 1e-2 ? 4 : rel < 1e-1 ? 5 : 6;
			relHist[a_s.shapes[r[i * 4]].cls][b]++;
		}
		// Static hits: median delta per distance octave (diagnostic of a systematic offset).
		{
			std::vector<std::vector<float>> oct(20);
			for (std::uint64_t i = 0; i < n; ++i) {
				if (!(r[i * 4 + 3] & 2u) || r[i * 4] >= a_s.shapes.size() || a_s.shapes[r[i * 4]].cls != kClsStatic)
					continue;
				float t;
				std::memcpy(&t, &r[i * 4 + 2], 4);
				const float dt = t - rn[i * 4 + 3];
				if (dt <= 1)
					continue;
				const int o = std::clamp(static_cast<int>(std::log2(dt)), 0, 19);
				if (oct[o].size() < 200000)
					oct[o].push_back(rn[i * 4 + 3]);
			}
			json med = json::object();
			for (int o = 0; o < 20; ++o)
				if (oct[o].size() > 100) {
					std::nth_element(oct[o].begin(), oct[o].begin() + oct[o].size() / 2, oct[o].end());
					med[std::to_string(1 << o)] = { oct[o][oct[o].size() / 2], oct[o].size() };
				}
			o_prov["staticMedianDeltaByDistance"] = med;
		}
		json rel = json::object();
		for (int k = 0; k < kClassCount; ++k) {
			bool any = false;
			for (int b = 0; b < 7; ++b)
				any = any || relHist[k][b];
			if (any)
				rel[ClassName(k)] = { relHist[k][0], relHist[k][1], relHist[k][2], relHist[k][3], relHist[k][4], relHist[k][5], relHist[k][6] };
		}
		o_prov["hitRelativeDepthDelta"] = { { "bins", "<1e-6, <1e-5, <1e-4, <1e-3, <1e-2, <1e-1, >=1e-1" }, { "byHitClass", rel } };
		json farther = json::object(), nearer = json::object();
		for (int k = 0; k < kClassCount; ++k) {
			if (refFarther[k])
				farther[ClassName(k)] = refFarther[k];
			if (refNearer[k])
				nearer[ClassName(k)] = refNearer[k];
		}
		o_prov["unmatchedReferenceFartherByHitClass"] = farther;
		o_prov["unmatchedReferenceNearerByHitClass"] = nearer;
		o_prov["characterHitAbsDepthDelta"] = { { "<0.05", charDeltaHist[0] }, { "<0.2", charDeltaHist[1] }, { "<1", charDeltaHist[2] }, { "<4", charDeltaHist[3] }, { "<16", charDeltaHist[4] }, { ">=16", charDeltaHist[5] } };
		json classes = json::object();
		for (int k = 0; k < kClassCount; ++k)
			if (byClass[k])
				classes[ClassName(k)] = byClass[k];
		{
			// Orientation check (spec-s03 §2.3): on matched pixels with a G-buffer normal, the share where the interpolated vertex normal
			// (derived or recorded) and the raw winding normal point along the G-buffer normal; per class and per derived-normal shape.
			const auto ob = a_t.gpu.Read<std::uint32_t>(a_t.blocker.Get(), n * 2);
			struct O
			{
				std::uint64_t px = 0, vertexAgree = 0, windingAgree = 0;
			};
			std::map<int, O> byCls;
			std::map<std::uint32_t, O> byShape;
			for (std::uint64_t i = 0; i < n; ++i) {
				if (o_r.recvMatch[i] != 1)
					continue;
				const float* g = &a_screen.normalWS[i * 3];
				if (g[0] * g[0] + g[1] * g[1] + g[2] * g[2] < 0.5f)
					continue;
				float dv, dw;
				std::memcpy(&dv, &ob[i * 2], 4);
				std::memcpy(&dw, &ob[i * 2 + 1], 4);
				auto& oc0 = byCls[o_r.recvClass[i]];
				++oc0.px;
				oc0.vertexAgree += dv > 0;
				oc0.windingAgree += dw > 0;
				const std::uint32_t sh = r[i * 4];
				if (sh < a_s.shapes.size() && a_s.shapes[sh].derivedNormals) {
					auto& b = byShape[sh];
					++b.px;
					b.vertexAgree += dv > 0;
					b.windingAgree += dw > 0;
				}
			}
			json oc = json::object();
			for (const auto& [k, v] : byCls)
				oc[ClassName(k)] = { { "pixels", v.px }, { "vertexNormalAgrees", v.px ? double(v.vertexAgree) / v.px : 0.0 }, { "windingNormalAgrees", v.px ? double(v.windingAgree) / v.px : 0.0 } };
			json os = json::array();
			for (const auto& [k, v] : byShape)
				if (v.px >= 100)
					os.push_back({ { "shape", a_s.shapes[k].name }, { "pixels", v.px }, { "vertexNormalAgrees", double(v.vertexAgree) / v.px }, { "windingNormalAgrees", double(v.windingAgree) / v.px } });
			o_prov["orientationVsGBuffer"] = { { "byClass", oc }, { "derivedNormalShapes", os } };
			json wo = json::array();
			for (const auto& [name, share] : a_s.windingOutliers)
				wo.push_back({ { "shape", name }, { "windingAgreesWithRecordedNormals", share } });
			o_prov["characterWindingOutliers"] = wo;
			json pd = json::array();
			auto logs = a_s.phongDisplacements;
			std::sort(logs.begin(), logs.end(), [](const auto& x, const auto& y) { return x.displacement > y.displacement; });
			for (std::size_t k = 0; k < logs.size() && k < 15; ++k)
				pd.push_back({ { "shape", logs[k].shape }, { "phongDisplacement", logs[k].displacement }, { "maxEdgeBeforeTessellation", logs[k].maxEdge } });
			o_prov["phongDisplacementTop"] = pd;
		}
		o_prov["receivers"] = { { "pixels", n }, { "sky", sky }, { "matched", matched }, { "water", water }, { "unmatchedOtherSurface", unmatchedHit },
			{ "unmatchedNoSurface", unmatchedMiss }, { "byClass", classes },
			{ "unexplainedByDistance", { { "<512", unexplainedByDist[0] }, { "<2048", unexplainedByDist[1] }, { "<8192", unexplainedByDist[2] }, { "<32768", unexplainedByDist[3] }, { ">=32768", unexplainedByDist[4] } } },
			{ "matchBound", "|t_ray - t_depth| <= max distance to the neighbouring 24-bit depth codes x 2 + 1e-4 t + 1e-3 units" } };
		// (accept_capture, tools\screfrender\accept-definitions.md A2) Geometry completeness: is every depth pixel explained by recorded geometry?
		// A depth pixel is explained when it is matched (above) or a water plane, or (near band) the reference ray hits a surface with
		// |t_ref - t_depth| <= max(1 unit, 1e-3 t_depth), or (neighbour) the reference hit point of one of its 8 neighbours lies within
		// max(1 unit, 2e-3 t_depth) of its depth point (silhouette pixels: sub-pixel raster / jitter offsets). Every other depth pixel is
		// unexplained; a missing one may be explained by a recorded opaque decal (ray test with the engine's depth bias, amendment 4). The rest get one
		// label, first rule first: the data-gap labels above (D1 skinned world, D3 first person), a character hit (hair / skinned), an alpha-tested
		// hit in front of the depth, outside the loaded cells (D4, amendment 4), the bound (radius <= 512 units) of a drawn shape the reference
		// excludes (particles / effects, billboard), grass (D2, gloss evidence, amendment 4), else other. Each label is split by the side of the reference surface:
		// "missing" = the reference surface is farther than the depth or there is none (the game drew something the recording lacks), "extra" =
		// the reference surface is nearer (cut-outs, hidden parts, pose). Sky (no depth) is counted only. Nothing above is changed by this block.
		{
			enum Lab
			{
				kLSkinnedWorld,
				kLFirstPerson,
				kLHair,
				kLSkinned,
				kLAlpha,
				kLDecal,
				kLParticles,
				kLBillboard,
				kLGrass,
				kLOutside,
				kLOther,
				kLCount
			};
			static const char* labName[kLCount] = { "skinned (world shape, no geometry: D1)", "first-person (D3)", "hair", "skinned (character)", "alpha-tested",
				"decals", "particles / effects", "billboard", "grass (D2)", "outside the loaded cells (D4)", "other" };
			constexpr double kMaxLabelBound = 512.0;
			auto hitOf = [&](std::uint64_t a_i, double o_p[3]) {
				const std::uint32_t f = r[a_i * 4 + 3];
				if (!(f & 2) || r[a_i * 4] >= a_s.shapes.size())
					return false;
				float tRef = 0;
				std::memcpy(&tRef, &r[a_i * 4 + 2], 4);
				const double tDepth = double(tRef) - rn[a_i * 4 + 3];
				if (tDepth <= 0)
					return false;
				const double k = double(tRef) / tDepth;
				for (int c = 0; c < 3; ++c)
					o_p[c] = a_t.eye[c] + (double(rp[a_i * 4 + c]) - a_t.eye[c]) * k;
				return true;
			};
			// (accept-definitions amendment 4) Pass 1: the pixels no recorded surface explains (match, water, near band, neighbour, as above). Pass 2:
			// the missing ones against the recorded opaque decals (4.3). Pass 3: labels (D1 / D3, outside the loaded cells 4.2, characters, alpha,
			// particles / effects / billboard bounds, grass 4.4, other) and the absent / offset split with the 32-unit attribution (4.7).
			std::uint64_t lab[kLCount]{}, labMissing[kLCount]{}, inBand = 0, inBandCharacter = 0, byNeighbour = 0, boundsTooLarge = 0;
			double maxBound[4]{};
			constexpr double kAttrDistance = 32.0;  // units (registered in amendment 2; the gate's limit since amendment 4)
			std::map<std::uint32_t, std::pair<std::uint64_t, double>> offsetByActor;  // owner -> (graded missing pixels, largest attribution distance)
			std::uint64_t absent = 0, absentByLabel[kLCount]{}, farCount = 0, farAbsent = 0;
			for (const auto& b : a_s.excludedBounds)
				boundsTooLarge += (b.kind != 1 && b.radius > kMaxLabelBound) ? 1 : 0;
			auto depthOf = [&](std::uint64_t a_i) {
				const double dx = double(rp[a_i * 4]) - a_t.eye[0], dy = double(rp[a_i * 4 + 1]) - a_t.eye[1], dz = double(rp[a_i * 4 + 2]) - a_t.eye[2];
				return std::sqrt(dx * dx + dy * dy + dz * dz);
			};
			std::vector<std::uint32_t> open;  // unexplained by the scene's own surfaces
			for (std::uint64_t i = 0; i < n; ++i) {
				const std::uint32_t flags = r[i * 4 + 3];
				if (r[i * 4] == 0xFFFFFFFFu && (flags >> 8) == 0)
					continue;  // sky
				if (o_r.recvMatch[i] == 1 || o_r.recvClass[i] == kClsWater)
					continue;
				const bool hit = (flags & 2) && r[i * 4] < a_s.shapes.size();
				const float delta = rn[i * 4 + 3];  // t_ref - t_depth (> 0: the reference surface is farther)
				const double tDepth = depthOf(i);
				if (hit && std::fabs(delta) <= std::max(1.0, 1e-3 * tDepth)) {
					++inBand;
					inBandCharacter += a_s.shapes[r[i * 4]].character ? 1 : 0;
					continue;
				}
				const std::int64_t x = static_cast<std::int64_t>(i % W), y = static_cast<std::int64_t>(i / W);
				const double tol = std::max(1.0, 2e-3 * tDepth);
				bool found = false;
				for (int oy = -1; oy <= 1 && !found; ++oy)
					for (int ox = -1; ox <= 1 && !found; ++ox) {
						if ((ox == 0 && oy == 0) || x + ox < 0 || y + oy < 0 || x + ox >= std::int64_t(W) || y + oy >= std::int64_t(H))
							continue;
						double q[3];
						if (!hitOf(static_cast<std::uint64_t>((y + oy) * std::int64_t(W) + x + ox), q))
							continue;
						const double ex = q[0] - rp[i * 4], ey = q[1] - rp[i * 4 + 1], ez = q[2] - rp[i * 4 + 2];
						found = ex * ex + ey * ey + ez * ez <= tol * tol;
					}
				if (found) {
					++byNeighbour;
					continue;
				}
				open.push_back(static_cast<std::uint32_t>(i));
			}
			// ---- addendum 4a c: cut-outs at the game's mip ----
			std::uint64_t mipMatch = 0, mipBand = 0, mipMissing = 0;
			const bool mipRun = a_s.mipBiasKnown && a_t.psoPrimaryM;
			if (mipRun) {
				Constants cm = c;
				cm.mipScale = std::exp2(a_s.mipBias);
				a_t.Dispatch(a_t.psoPrimaryM.Get(), cm, W, H);
				const auto rm = a_t.gpu.Read<std::uint32_t>(a_t.receiver.Get(), n * 4);
				const auto rnm = a_t.gpu.Read<float>(a_t.recvNormal.Get(), n * 4);
				a_t.Dispatch(a_t.psoPrimary.Get(), c, W, H);  // the reference's receivers again (later passes read them)
				std::size_t kept = 0;
				for (const std::uint32_t i : open) {
					const bool hit = (rm[std::size_t(i) * 4 + 3] & 2) && rm[std::size_t(i) * 4] < a_s.shapes.size();
					const bool missing = !(r[std::size_t(i) * 4 + 3] & 2) || r[std::size_t(i) * 4] >= a_s.shapes.size() || rn[std::size_t(i) * 4 + 3] > 0;
					const bool match = hit && (rm[std::size_t(i) * 4 + 3] & 1);
					if (match || (hit && std::fabs(rnm[std::size_t(i) * 4 + 3]) <= std::max(1.0, 1e-3 * depthOf(i)))) {
						++(match ? mipMatch : mipBand);
						mipMissing += missing ? 1 : 0;
						continue;
					}
					open[kept++] = i;
				}
				open.resize(kept);
			}
			auto isMissing = [&](std::uint64_t a_i) { return !(r[a_i * 4 + 3] & 2) || r[a_i * 4] >= a_s.shapes.size() || rn[a_i * 4 + 3] > 0; };
			// ---- 4.3 decals ----
			const DecalBias decalBias = DecalBiasOf(a_s.interior);
			std::uint64_t decalMatch = 0, decalBand = 0, decalNeighbour = 0;
			std::map<std::uint32_t, std::uint64_t> decalPixels;
			std::vector<std::uint8_t> state(n, 0);  // 1 wanted (an open missing pixel or its neighbour)
			for (const std::uint32_t i : open)
				if (isMissing(i)) {
					const std::int64_t x = i % W, y = i / W;
					for (int oy = -1; oy <= 1; ++oy)
						for (int ox = -1; ox <= 1; ++ox)
							if (x + ox >= 0 && y + oy >= 0 && x + ox < std::int64_t(W) && y + oy < std::int64_t(H))
								state[static_cast<std::size_t>((y + oy) * std::int64_t(W) + x + ox)] = 1;
				}
			const std::vector<DecalHit> dhits = a_s.decals.empty() ? std::vector<DecalHit>{} : DecalHits(a_s, a_screen, state, decalBias);
			auto hitsOf = [&](std::uint32_t a_i) {
				return std::equal_range(dhits.begin(), dhits.end(), DecalHit{ a_i, 0, 0, 0 }, [](const DecalHit& a, const DecalHit& b) { return a.pixel < b.pixel; });
			};
			/// 0: none, 1 match bound, 2 near band, 3 neighbour
			auto decalExplains = [&](std::uint32_t a_i, std::uint32_t& o_decal) {
				const double tDepth = depthOf(a_i);
				const auto own = hitsOf(a_i);
				double best = 1e30;
				for (auto h = own.first; h != own.second; ++h)
					if (std::fabs(h->t - tDepth) < best) {
						best = std::fabs(h->t - tDepth);
						o_decal = h->decal;
					}
				if (best <= a_screen.tBound[a_i])
					return 1;
				if (best <= std::max(1.0, 1e-3 * tDepth))
					return 2;
				const double tol = std::max(1.0, 2e-3 * tDepth);
				const std::int64_t x = a_i % W, y = a_i / W;
				for (int oy = -1; oy <= 1; ++oy)
					for (int ox = -1; ox <= 1; ++ox) {
						if ((ox == 0 && oy == 0) || x + ox < 0 || y + oy < 0 || x + ox >= std::int64_t(W) || y + oy >= std::int64_t(H))
							continue;
						const std::uint32_t j = static_cast<std::uint32_t>((y + oy) * std::int64_t(W) + x + ox);
						const auto nb = hitsOf(j);
						for (auto h = nb.first; h != nb.second; ++h) {
							double d2 = 0;
							for (int c = 0; c < 3; ++c) {
								const double q = a_t.eye[c] + double(a_screen.rayDirT[std::size_t(j) * 4 + c]) * h->t - rp[std::size_t(a_i) * 4 + c];
								d2 += q * q;
							}
							if (d2 <= tol * tol) {
								o_decal = h->decal;
								return 3;
							}
						}
					}
				return 0;
			};
			// ---- 4.4 grass ----
			const int glossCode = a_screen.gloss.empty() ? -1 : a_s.grassGlossCode;
			const bool glossEvidence = glossCode > 0;
			bool glossAlone = kGrassGlossAlone && glossEvidence;
			if (glossAlone) {
				std::vector<std::uint32_t> seen(a_s.shapes.size(), 0), coded(a_s.shapes.size(), 0);
				for (std::uint64_t i = 0; i < n; ++i)
					if (o_r.recvMatch[i] == 1 && r[i * 4] < a_s.shapes.size()) {
						++seen[r[i * 4]];
						coded[r[i * 4]] += a_screen.gloss[i] == glossCode ? 1 : 0;
					}
				for (std::size_t s = 0; s < seen.size() && glossAlone; ++s)
					glossAlone = seen[s] < 16 || coded[s] < seen[s];
			}
			std::uint64_t grassGlossLand = 0, grassGlossOnly = 0, grassLandOnly = 0, grassGlossExtra = 0;  // (over the missing pixels that reach the grass rule)
			// ---- 4.5 samples: every label's pixels, then 64 spread evenly over each ----
			std::map<std::string, std::vector<std::uint32_t>> labelled;
			std::uint64_t outsideNearEdge = 0;
			int cellLo[2] = { INT_MAX, INT_MAX }, cellHi[2] = { INT_MIN, INT_MIN };
			for (const auto& [cx, cy] : a_s.loadedCells) {
				cellLo[0] = std::min(cellLo[0], cx), cellHi[0] = std::max(cellHi[0], cx);
				cellLo[1] = std::min(cellLo[1], cy), cellHi[1] = std::max(cellHi[1], cy);
			}
			// (amendment 5, 5.6; report only, no count or label depends on it) The absent pixels by the classes known to be unresolved, first match.
			std::uint64_t absentCutout = 0, absentDistant = 0, absentBeyond = 0, absentRest = 0;
			auto cutoutBeside = [&](std::uint32_t a_i) {
				const std::int64_t x = a_i % W, y = a_i / W;
				for (int oy = -1; oy <= 1; ++oy)
					for (int ox = -1; ox <= 1; ++ox) {
						if (x + ox < 0 || y + oy < 0 || x + ox >= std::int64_t(W) || y + oy >= std::int64_t(H))
							continue;
						const std::size_t j = static_cast<std::size_t>((y + oy) * std::int64_t(W) + x + ox) * 4;
						if ((r[j + 3] & 2) && r[j] < a_s.shapes.size() && a_s.shapes[r[j]].alpha.test && !a_s.shapes[r[j]].character)
							return true;
					}
				return false;
			};
			for (const std::uint32_t i : open) {
				const bool hit = (r[std::size_t(i) * 4 + 3] & 2) && r[std::size_t(i) * 4] < a_s.shapes.size();
				const Shape* hs = hit ? &a_s.shapes[r[std::size_t(i) * 4]] : nullptr;
				const float delta = rn[std::size_t(i) * 4 + 3];
				const bool missing = isMissing(i);
				const std::uint8_t rc = o_r.recvClass[i];
				if (missing) {
					std::uint32_t decal = 0;
					if (const int how = decalExplains(i, decal)) {
						++(how == 1 ? decalMatch : how == 2 ? decalBand : decalNeighbour);
						++decalPixels[decal];
						labelled["explained by a decal"].push_back(i);
						continue;
					}
				}
				const double world[2] = { rp[std::size_t(i) * 4] + a_s.posAdjust[0], rp[std::size_t(i) * 4 + 1] + a_s.posAdjust[1] };
				const bool outside = missing && a_s.loadedCellsComplete &&
				                     !a_s.loadedCells.count({ static_cast<int>(std::floor(world[0] / 4096.0)), static_cast<int>(std::floor(world[1] / 4096.0)) });
				/// The rules that do not look at the reference hit: outside the loaded cells, effect / billboard bounds, grass; else kLOther.
				auto byEvidence = [&]() -> int {
					if (outside)
						return kLOutside;
					for (const auto& b : a_s.excludedBounds) {
						if (b.kind == 1 || b.radius > kMaxLabelBound)
							continue;
						const double dx = rp[std::size_t(i) * 4] - b.centre[0], dy = rp[std::size_t(i) * 4 + 1] - b.centre[1], dz = rp[std::size_t(i) * 4 + 2] - b.centre[2];
						if (dx * dx + dy * dy + dz * dz <= double(b.radius) * b.radius) {
							maxBound[b.kind] = std::max(maxBound[b.kind], double(b.radius));
							return b.kind == 2 ? kLParticles : kLBillboard;
						}
					}
					if (a_s.interior || !missing)
						return kLOther;
					const bool land = rc == kClsGapGrass;  // the old D2 rule: land 0-100 units behind
					if (!glossEvidence)
						return land ? kLGrass : kLOther;
					const bool gloss = a_screen.gloss[i] == glossCode;
					if (gloss || land)
						++(gloss && land ? grassGlossLand : gloss ? grassGlossOnly : grassLandOnly);
					return gloss && (land || glossAlone) ? kLGrass : kLOther;
				};
				int l = kLOther;
				if (rc == kClsGapSkinnedWorld)
					l = kLSkinnedWorld;
				else if (rc == kClsGapFirstPerson)
					l = kLFirstPerson;
				else if (hs && hs->character)
					l = hs->cls == kClsHair ? kLHair : kLSkinned;
				else if (hs && delta < 0 && hs->alpha.test)
					l = kLAlpha;
				else
					l = byEvidence();
				if (!missing) {
					grassGlossExtra += glossEvidence && a_screen.gloss[i] == glossCode ? 1 : 0;
					++lab[l];
					labelled[std::string("extra: ") + labName[l]].push_back(i);
					continue;
				}
				const bool gradedLabel = l == kLHair || l == kLSkinned || l == kLAlpha || l == kLOther;
				double best = std::numeric_limits<double>::infinity();
				std::uint32_t owner = 0;
				if (gradedLabel) {
					// (amendment 2, limit since amendment 4) Offset on a present actor: the reference hits a character shape at this pixel or one of its 8
					// neighbours; the hit point nearest the depth point names the actor, and it must lie within kAttrDistance of it.
					const std::int64_t x = static_cast<std::int64_t>(i % W), y = static_cast<std::int64_t>(i / W);
					for (int oy = -1; oy <= 1; ++oy)
						for (int ox = -1; ox <= 1; ++ox) {
							if (x + ox < 0 || y + oy < 0 || x + ox >= std::int64_t(W) || y + oy >= std::int64_t(H))
								continue;
							const std::uint64_t j = static_cast<std::uint64_t>((y + oy) * std::int64_t(W) + x + ox);
							if (!(r[j * 4 + 3] & 2) || r[j * 4] >= a_s.shapes.size() || !a_s.shapes[r[j * 4]].character)
								continue;
							double q[3];
							if (!hitOf(j, q))
								continue;
							const double ex = q[0] - rp[std::size_t(i) * 4], ey = q[1] - rp[std::size_t(i) * 4 + 1], ez = q[2] - rp[std::size_t(i) * 4 + 2];
							const double dist = std::sqrt(ex * ex + ey * ey + ez * ez);
							if (dist < best) {
								best = dist;
								owner = a_s.shapes[r[j * 4]].owner;
							}
						}
					if (best <= kAttrDistance) {
						auto& a = offsetByActor[owner];
						++a.first;
						a.second = std::max(a.second, best);
						++lab[l];
						++labMissing[l];
						labelled["offset on a present actor"].push_back(i);
						continue;
					}
					if (std::isfinite(best)) {
						++farCount;  // a character hit within 1 px, but farther than the limit: another rule or absent
						if (l == kLHair || l == kLSkinned) {
							const int e = byEvidence();
							if (e != kLOther)
								l = e;
						}
					}
				}
				++lab[l];
				++labMissing[l];
				if (l == kLOutside) {
					double edge = 0;  // distance of the depth point from the loaded square (horizontal)
					for (int ax = 0; ax < 2; ++ax) {
						const double o = std::max({ cellLo[ax] * 4096.0 - world[ax], world[ax] - (cellHi[ax] + 1) * 4096.0, 0.0 });
						edge = std::max(edge, o);
					}
					outsideNearEdge += edge <= 512.0 ? 1 : 0;
				}
				if (l == kLHair || l == kLSkinned || l == kLAlpha || l == kLOther) {
					++absent;
					++absentByLabel[l];
					const double tAbsent = depthOf(i);
					++(cutoutBeside(i) ? absentCutout : !a_screen.gloss.empty() && a_screen.gloss[i] == 0 && tAbsent > 6000.0 ? absentDistant : tAbsent > 2840.0 ? absentBeyond : absentRest);
					farAbsent += std::isfinite(best) ? 1 : 0;
					labelled[std::string("absent: ") + labName[l]].push_back(i);
				} else
					labelled[std::string("excluded: ") + labName[l]].push_back(i);
			}
			json samples = json::object();
			for (const auto& [name, px] : labelled) {
				json list = json::array();
				const std::size_t k = std::min<std::size_t>(64, px.size());
				for (std::size_t s = 0; s < k; ++s) {
					const std::uint32_t i = px[(2 * s + 1) * px.size() / (2 * k)];  // the middle of each of k equal runs
					const bool hit = (r[std::size_t(i) * 4 + 3] & 2) && r[std::size_t(i) * 4] < a_s.shapes.size();
					const Shape* hs = hit ? &a_s.shapes[r[std::size_t(i) * 4]] : nullptr;
					list.push_back({ { "x", i % W }, { "y", i / W }, { "tDepth", depthOf(i) }, { "delta", hit ? json(rn[std::size_t(i) * 4 + 3]) : json() },
						{ "gloss", a_screen.gloss.empty() ? -1 : int(a_screen.gloss[i]) }, { "hitOwner", hs ? std::format("{:08x}", hs->owner) : std::string("none") },
						{ "hitShape", hs ? hs->name : std::string() } });
				}
				samples[name] = { { "pixels", px.size() }, { "samples", list } };
			}
			if (!a_labelMap.empty()) {  // --label-map: one byte per pixel (index into labelNames + 1), and the shape under every matched pixel stays in receiver_hit
				std::vector<std::uint8_t> map(n, 0);
				json names = json::array();
				for (const auto& [name, px] : labelled) {
					names.push_back(name);
					for (const std::uint32_t i : px)
						map[i] = static_cast<std::uint8_t>(names.size());
				}
				fs::create_directories(a_labelMap);
				WriteRaw(a_labelMap / "a2_label.u8", map);
				std::ofstream(a_labelMap / "a2_label_names.json") << names.dump(1);
			}
			// ---- 4.4 how unique is the gloss code? over the receiver-matched pixels of the recorded scene ----
			json glossJson = { { "code", glossCode }, { "evidence", glossEvidence }, { "rule", !glossEvidence ? "no gloss evidence: land 0-100 units behind" : glossAlone ? "gloss code" : "gloss code and land 0-100 units behind" } };
			if (glossEvidence) {
				std::uint64_t cm[kClassCount]{}, cg[kClassCount]{};
				std::vector<std::uint32_t> sm(a_s.shapes.size(), 0), sg(a_s.shapes.size(), 0);
				for (std::uint64_t i = 0; i < n; ++i) {
					if (o_r.recvMatch[i] != 1 || r[i * 4] >= a_s.shapes.size())
						continue;
					const bool g = a_screen.gloss[i] == glossCode;
					const std::uint8_t k = a_s.shapes[r[i * 4]].cls;
					++cm[k], cg[k] += g;
					++sm[r[i * 4]], sg[r[i * 4]] += g;
				}
				json byCls = json::object();
				for (int k = 0; k < kClassCount; ++k)
					if (cm[k])
						byCls[ClassName(k)] = { { "matchedPixels", cm[k] }, { "coded", cg[k] }, { "share", double(cg[k]) / double(cm[k]) } };
				std::uint64_t seen16 = 0, full16 = 0, full16px = 0, fullSmall = 0, fullSmallPx = 0;
				double maxShare16 = 0;
				std::vector<std::uint32_t> full;
				for (std::uint32_t s = 0; s < sm.size(); ++s) {
					if (!sm[s])
						continue;
					if (sm[s] >= 16) {
						++seen16;
						maxShare16 = std::max(maxShare16, double(sg[s]) / sm[s]);
					}
					if (sg[s] != sm[s])
						continue;
					if (sm[s] >= 16)
						++full16, full16px += sm[s], full.push_back(s);
					else
						++fullSmall, fullSmallPx += sm[s];
				}
				std::sort(full.begin(), full.end(), [&](std::uint32_t a, std::uint32_t b) { return sm[a] > sm[b]; });
				json list = json::array();
				for (std::size_t k = 0; k < full.size() && k < 16; ++k)
					list.push_back({ { "shape", a_s.shapes[full[k]].name }, { "model", a_s.shapes[full[k]].model }, { "owner", std::format("{:08x}", a_s.shapes[full[k]].owner) }, { "pixels", sm[full[k]] } });
				glossJson["matchedByClass"] = byCls;
				glossJson["shapesWith16Pixels"] = seen16;
				glossJson["fullyCodedShapes16"] = { { "shapes", full16 }, { "pixels", full16px }, { "largest", list } };
				glossJson["fullyCodedShapesUnder16"] = { { "shapes", fullSmall }, { "pixels", fullSmallPx } };
				glossJson["largestShareOfAShape16"] = maxShare16;
				glossJson["missingPixels"] = { { "codeAndLand", grassGlossLand }, { "codeOnly", grassGlossOnly }, { "landOnly (graded)", grassLandOnly } };
				glossJson["extraPixelsWithCode"] = grassGlossExtra;
			}
			json missing = json::object(), extra = json::object();
			std::uint64_t total = 0;
			for (int k = 0; k < kLCount; ++k) {
				missing[labName[k]] = labMissing[k];
				extra[labName[k]] = lab[k] - labMissing[k];
				total += lab[k];
			}
			o_prov["completeness"] = { { "definition", "tools\\screfrender\\accept-definitions.md A2" }, { "amendment", 4 }, { "depthPixels", n - sky }, { "sky", sky },
				{ "matched", matched }, { "water", water }, { "explainedNearBand", inBand }, { "explainedNearBandCharacter", inBandCharacter },
				{ "explainedByNeighbour", byNeighbour }, { "unexplained", total }, { "unexplainedMissingByLabel", missing }, { "unexplainedExtraByLabel", extra },
				{ "excludedBoundsKept", a_s.excludedBounds.size() }, { "excludedBoundsTooLargeToLabel", boundsTooLarge },
				{ "largestBoundUsed", { { "particles / effects", maxBound[2] }, { "billboard", maxBound[3] } } } };
			auto& comp = o_prov["completeness"];
			json topDecals = json::array();
			{
				std::vector<std::pair<std::uint64_t, std::uint32_t>> order;
				for (const auto& [d, px] : decalPixels)
					order.push_back({ px, d });
				std::sort(order.rbegin(), order.rend());
				for (std::size_t k = 0; k < order.size() && k < 12; ++k)
					topDecals.push_back({ { "shape", a_s.decals[order[k].second].name }, { "owner", std::format("{:08x}", a_s.decals[order[k].second].owner) }, { "pixels", order[k].first } });
			}
			comp["cutoutMip"] = { { "run", mipRun }, { "mipBias", a_s.mipBias }, { "explained", mipMatch + mipBand }, { "byMatchBound", mipMatch }, { "byNearBand", mipBand }, { "ofThemMissingSide", mipMissing } };
			comp["decals"] = { { "opaqueWithMesh", a_s.decals.size() }, { "opaqueWithoutMesh", a_s.decalsWithoutMesh }, { "blended (write no depth)", a_s.decalsBlended },
				{ "biasMode", decalBias.mode }, { "viewportStep", decalBias.viewport }, { "depthBias", decalBias.constant }, { "slopeScaledDepthBias", decalBias.slope },
				{ "explained", decalMatch + decalBand + decalNeighbour }, { "byMatchBound", decalMatch }, { "byNearBand", decalBand }, { "byNeighbour", decalNeighbour },
				{ "decalsUsed", decalPixels.size() }, { "largest", topDecals } };
			comp["loadedCells"] = { { "active", a_s.loadedCellsComplete }, { "note", a_s.loadedCellsNote }, { "pixels", labMissing[kLOutside] }, { "withinEdge512", outsideNearEdge } };
			comp["grassGloss"] = glossJson;
			comp["samples"] = samples;
			// (amendment 2) Graded missing pixels split into absent (gated) and offset on a present actor (reported per actor).
			json absentLab = json::object(), byActor = json::object();
			for (int k : { kLSkinned, kLHair, kLAlpha, kLOther })
				absentLab[labName[k]] = absentByLabel[k];
			for (const auto& [owner, a] : offsetByActor)
				byActor[std::format("{:08x}", owner)] = { { "pixels", a.first }, { "largestDistance", a.second } };
			comp["gradedMissingAbsent"] = absent;
			comp["gradedMissingAbsentByLabel"] = absentLab;
			comp["gradedMissingAbsentByClass (amendment 5, report)"] = { { "cut-out edge", absentCutout }, { "distant, gloss 0", absentDistant }, { "beyond the character range", absentBeyond },
				{ "rest", absentRest } };
			comp["gradedMissingOffsetByActor"] = byActor;
			comp["attributionDistance"] = kAttrDistance;
			comp["characterHitFartherThanAttributionDistance"] = { { "pixels", farCount }, { "ofThemAbsent", farAbsent } };
			comp["attributionRule"] =
				"a graded missing pixel is offset on a present actor when the reference hits a character shape at it or one of its 8 neighbours and the hit point "
				"nearest its depth point lies within attributionDistance; else another rule or absent (gated)";
		}
	}

	void WriteOutputs(const Scene& a_s, const Options& a_o, const RenderResult& a_r, const fs::path& a_out, const std::string& a_suffix, bool a_receiverMaps)
	{
		const std::uint32_t W = a_s.width, H = a_s.height;
		const std::uint64_t n = static_cast<std::uint64_t>(W) * H;
		fs::create_directories(a_out);
		if (a_receiverMaps) {
			WriteRaw(a_out / "receiver_class.u8", a_r.recvClass);
			WriteRaw(a_out / "receiver_hit.u32", a_r.recvHit);  // (S0.4 round 4) shape, primitive, barycentrics, flags, point (7 words per pixel)
			WriteRaw(a_out / "receiver_match.u8", a_r.recvMatch);
		}
		if (!a_o.primaryOnly) {
			WriteRaw(a_out / ("sun_vis" + a_suffix + ".f32"), a_r.sun);
			{
				// (S0.4 round 3) header {count}, then count x {pixel, shape, primitive, distance from the receiver, x, y, z}
				std::ofstream f(a_out / ("sun_blocker_hit" + a_suffix + ".bin"), std::ios::binary);
				const std::uint32_t count = static_cast<std::uint32_t>(a_r.sunHit.size() / 7);
				f.write(reinterpret_cast<const char*>(&count), 4);
				f.write(reinterpret_cast<const char*>(a_r.sunHit.data()), static_cast<std::streamsize>(a_r.sunHit.size() * 4));
			}
			WriteRaw(a_out / ("sun_blocker" + a_suffix + ".u8"), a_r.sunBlocker);
			WriteRaw(a_out / ("point_blocker" + a_suffix + ".u8"), a_r.pointBlocker);
			std::vector<std::uint16_t> irrH(a_r.irr.size());
			for (std::size_t i = 0; i < irrH.size(); ++i)
				irrH[i] = FloatToHalf(a_r.irr[i]);
			// irradiance: 6 halves per pixel (unshadowed rgb, shadowed rgb); irradiance_allgeom: 3 halves (shadowed rgb, every surface blocks).
			// irradiance_castonly: 3 halves (shadowed rgb, only cast-shadow-flagged shapes block; diagnostic, spec-s03 §4.5).
			const std::size_t px = a_r.irr.size() / 12;
			std::vector<std::uint16_t> main(px * 6), all(px * 3), cast(px * 3);
			for (std::size_t i = 0; i < px; ++i) {
				for (int k = 0; k < 6; ++k)
					main[i * 6 + k] = irrH[i * 12 + k];
				for (int k = 0; k < 3; ++k) {
					all[i * 3 + k] = irrH[i * 12 + 6 + k];
					cast[i * 3 + k] = irrH[i * 12 + 9 + k];
				}
			}
			WriteRaw(a_out / ("irradiance" + a_suffix + ".f16"), main);
			WriteRaw(a_out / ("irradiance_allgeom" + a_suffix + ".f16"), all);
			WriteRaw(a_out / ("irradiance_castonly" + a_suffix + ".f16"), cast);
			WriteRaw(a_out / ("sun_vis_castonly" + a_suffix + ".f32"), a_r.sunCastOnly);
			WriteRaw(a_out / ("sun_backfacing" + a_suffix + ".u8"), a_r.sunBack);
		}
		if (!a_o.previews)
			return;
		const bool tracePreviews = !a_o.primaryOnly;
		std::vector<std::uint8_t> rgb(n * 3);
		auto put = [&](std::uint64_t i, Rgb c) {
			rgb[i * 3] = c.r;
			rgb[i * 3 + 1] = c.g;
			rgb[i * 3 + 2] = c.b;
		};
		for (std::uint64_t i = 0; i < n; ++i) {
			const float v = a_r.sun[i];
			const std::uint8_t g = v < 0 ? 0 : static_cast<std::uint8_t>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f);
			put(i, v < 0 ? Rgb{ 40, 0, 60 } : Rgb{ g, g, g });
		}
		if (tracePreviews)
			WritePng(a_out / ("sun_vis" + a_suffix + ".png"), W, H, rgb);
		for (std::uint64_t i = 0; i < n; ++i) {
			const float un = a_r.irr[i * 12] + a_r.irr[i * 12 + 1] + a_r.irr[i * 12 + 2], sh = a_r.irr[i * 12 + 3] + a_r.irr[i * 12 + 4] + a_r.irr[i * 12 + 5];
			if (un <= 1e-6f)
				put(i, { 40, 0, 60 });
			else {
				const std::uint8_t g = static_cast<std::uint8_t>(std::clamp(sh / un, 0.0f, 1.0f) * 255.0f + 0.5f);
				put(i, { g, g, g });
			}
		}
		if (tracePreviews)
			WritePng(a_out / ("point_vis" + a_suffix + ".png"), W, H, rgb);
		if (a_receiverMaps) {
			for (std::uint64_t i = 0; i < n; ++i)
				put(i, ClassColour(a_r.recvClass[i]));
			WritePng(a_out / "class.png", W, H, rgb);
			for (std::uint64_t i = 0; i < n; ++i)
				put(i, a_r.recvMatch[i] == 255 ? Rgb{ 0, 0, 0 } : a_r.recvMatch[i] ? Rgb{ 30, 30, 30 } : (a_r.recvClass[i] == kClsWater ? Rgb{ 26, 102, 204 } : Rgb{ 255, 0, 255 }));
			WritePng(a_out / "mismatch.png", W, H, rgb);
			if (!a_r.delta.empty()) {
				// red: the reference surface is farther than the game's depth (the game drew something the reference lacks); blue: nearer.
				for (std::uint64_t i = 0; i < n; ++i) {
					const float d = a_r.delta[i];
					const std::uint8_t m = static_cast<std::uint8_t>(std::clamp(std::log2(1.0f + std::fabs(d)) * 32.0f, 0.0f, 255.0f));
					put(i, d == 0.0f ? Rgb{ 20, 20, 20 } : d > 0 ? Rgb{ m, 0, 0 } : Rgb{ 0, 0, m });
				}
				WritePng(a_out / "mismatch_delta.png", W, H, rgb);
			}
		}
		for (std::uint64_t i = 0; i < n; ++i)
			put(i, ClassColour(a_r.sunBlocker[i]));
		if (tracePreviews)
			WritePng(a_out / ("sun_blocker" + a_suffix + ".png"), W, H, rgb);
	}
}

int RenderCommand(int argc, char** argv)
{
	const fs::path snapshot = argv[2], out = argv[3];
	if (out.string().find("CS-Capture") != std::string::npos) {
		std::printf("FAILED: refusing to write under D:\\CS-Capture\n");
		return 1;
	}
	const Options o = ParseOptions(argc, argv, 4);
	// Round-3 review N4: a failed run must not leave outputs that downstream steps consume. The folder is emptied first; the marker
	// COMPLETE is written last; crosscheck / phasecompare / relight refuse a folder without it.
	if (fs::exists(out))
		for (const auto& e : fs::directory_iterator(out))
			if (e.is_regular_file())
				fs::remove(e.path());
	Scene s;
	Screen screen;
	Tracer t;
	t.hairOneLayer = o.hairOneLayer;
	t.hairBackSheets = o.hairBackSheets && o.hairOneLayer;
	if (o.hairStrands && (!o.hairOneLayer || o.hairBackSheets)) {
		std::printf("FAILED: --hair-strands needs --hair-one-layer and replaces --hair-back-sheets\n");
		return 1;
	}
	t.hairStrands = o.hairStrands;
	json prov = json::object();
	const auto t0 = std::chrono::steady_clock::now();
	if (!Prepare(snapshot, o.tess, s, screen, t, prov))
		return 1;
	RenderResult r;
	PrimaryPass(t, s, screen, r, prov, o.labelMap ? out : fs::path{});
	if (o.labelMap) {
		std::ofstream f(out / "a2_shapes.jsonl");
		for (const auto& sh : s.shapes)
			f << json{ { "name", sh.name }, { "model", sh.model }, { "source", sh.source }, { "owner", std::format("{:08x}", sh.owner) }, { "class", ClassName(sh.cls) }, { "geometry", sh.geometry },
				{ "character", sh.character }, { "alphaTest", sh.alpha.test }, { "threshold", sh.alpha.threshold }, { "texture", sh.alpha.texture }, { "triangles", sh.triangleCount } }.dump()
			  << "\n";
	}
	if (o.hairOneLayer)
		prov["hairOneLayer"] = t.hairOneLayerLog;
	prov["scene"] = s.name;
	prov["minorVersion"] = s.minorVersion;
	prov["minor3"] = s.minor3;
	prov["sceneStats"] = s.stats;
	prov["warnings"] = s.warnings;
	prov["options"] = { { "spp", o.spp }, { "tess", o.tess }, { "seed", o.seed }, { "policies", o.hanika ? "offset (Wächter-Binder) + Hanika" : "offset (Wächter-Binder)" } };
	fs::create_directories(out);
	if (t.hairStrands)
		t.Clear(t.strandStats.Get(), static_cast<std::uint64_t>(s.width) * s.height * 4);
	if (!o.primaryOnly) {
		RunPasses(t, s, o, 0, false, r, out, "");
		if (t.hairStrands) {
			// (S0.4 round 8, R8.1) per pixel: hair hits past the 32-hit strand buffer, summed over the sun and point passes (sparse: pixel, count).
			const auto ov = t.gpu.Read<std::uint32_t>(t.strandStats.Get(), static_cast<std::uint64_t>(s.width) * s.height);
			std::vector<std::uint32_t> sparse;
			std::uint64_t total = 0;
			for (std::size_t i = 0; i < ov.size(); ++i)
				if (ov[i]) {
					sparse.push_back(static_cast<std::uint32_t>(i));
					sparse.push_back(ov[i]);
					total += ov[i];
				}
			std::ofstream(out / "strand_overflow.bin", std::ios::binary).write(reinterpret_cast<const char*>(sparse.data()), static_cast<std::streamsize>(sparse.size() * 4));
			prov["strandOverflow"] = { { "pixels", sparse.size() / 2 }, { "hits", total }, { "file", "strand_overflow.bin (pixel, count) pairs" } };
		}
		prov["policyOffset"] = r.provenance;
		prov["lights"] = r.lights;
		WriteOutputs(s, o, r, out, "", true);
		if (o.hanika) {
			RenderResult h;
			h.recvClass = r.recvClass;
			h.recvMatch = r.recvMatch;
			RunPasses(t, s, o, 1, false, h, out, "_hanika");
			prov["policyHanika"] = h.provenance;
			WriteOutputs(s, o, h, out, "_hanika", false);
		}
	} else {
		r.sun.assign(static_cast<std::size_t>(s.width) * s.height, -1.0f);
		r.sunBlocker.assign(r.sun.size(), 0);
		r.pointBlocker.assign(r.sun.size(), 0);
		r.irr.assign(r.sun.size() * 12, 0.0f);
		WriteOutputs(s, o, r, out, "", true);
	}
	prov["totalMs"] = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	std::uint64_t bytes = 0;
	for (const auto& e : fs::directory_iterator(out))
		if (e.is_regular_file())
			bytes += e.file_size();
	prov["outputBytes"] = bytes;
	std::ofstream(out / "provenance.json") << prov.dump(1);
	if (!o.primaryOnly)
		std::ofstream(out / "COMPLETE") << s.name << "\n";
	std::printf("%s: %.1f s, receivers matched %llu / depth pixels %llu, output %.0f MB\n", s.name.c_str(), prov["totalMs"].get<double>() / 1000.0,
		static_cast<unsigned long long>(prov["receivers"]["matched"].get<std::uint64_t>()),
		static_cast<unsigned long long>(prov["receivers"]["pixels"].get<std::uint64_t>() - prov["receivers"]["sky"].get<std::uint64_t>()), static_cast<double>(bytes) / 1e6);
	return 0;
}

namespace
{
	/// Estimator noise of one configuration: two runs with independent seeds; sigma = RMS(a - b) / sqrt(2) over the graded receivers
	/// (matched, not a gap class). Sun: visibility; points: shadowed / unshadowed irradiance (luminance), pixels with light.
	struct Noise
	{
		double sun = 0, point = 0;
		std::uint64_t sunPx = 0, pointPx = 0;
		std::map<int, std::pair<double, std::uint64_t>> pointByClass;
	};
	Noise Measure(const RenderResult& a_a, const RenderResult& a_b, const std::vector<std::uint8_t>& a_cls, const std::vector<std::uint8_t>& a_match)
	{
		Noise r;
		double ss = 0, sp = 0;
		const std::size_t n = a_cls.size();
		for (std::size_t i = 0; i < n; ++i) {
			if (a_match[i] != 1)
				continue;
			if (a_a.sun[i] >= 0 && a_b.sun[i] >= 0) {
				const double d = a_a.sun[i] - a_b.sun[i];
				ss += d * d;
				++r.sunPx;
			}
			const double un = a_a.irr[i * 12] + a_a.irr[i * 12 + 1] + a_a.irr[i * 12 + 2];
			if (un > 1e-4) {
				const double va = (a_a.irr[i * 12 + 3] + a_a.irr[i * 12 + 4] + a_a.irr[i * 12 + 5]) / un;
				const double vb = (a_b.irr[i * 12 + 3] + a_b.irr[i * 12 + 4] + a_b.irr[i * 12 + 5]) / un;
				const double d = va - vb;
				sp += d * d;
				++r.pointPx;
				auto& c = r.pointByClass[a_cls[i]];
				c.first += d * d;
				++c.second;
			}
		}
		r.sun = r.sunPx ? std::sqrt(ss / r.sunPx / 2.0) : 0.0;
		r.point = r.pointPx ? std::sqrt(sp / r.pointPx / 2.0) : 0.0;
		for (auto& [k, v] : r.pointByClass)
			v.first = v.second ? std::sqrt(v.first / v.second / 2.0) : 0.0;
		return r;
	}
}

int ConvergeCommand(int argc, char** argv)
{
	const fs::path snapshot = argv[2], out = argv[3];
	if (out.string().find("CS-Capture") != std::string::npos)
		return 1;
	Options o = ParseOptions(argc, argv, 4);
	const std::uint32_t base = o.spp ? o.spp : 16;
	Scene s;
	Screen screen;
	Tracer t;
	json prov = json::object();
	if (!Prepare(snapshot, o.tess, s, screen, t, prov))
		return 1;
	RenderResult recv;
	PrimaryPass(t, s, screen, recv, prov);
	json table = json::array();
	double prevSun = 0, prevPoint = 0;
	for (const std::uint32_t spp : { base, base * 2, base * 4 }) {
		RenderResult a, b;
		Options oa = o, ob = o;
		oa.spp = ob.spp = spp;
		oa.seed = 1000 + spp;
		ob.seed = 2000 + spp;
		const auto t0 = std::chrono::steady_clock::now();
		RunPasses(t, s, oa, 0, false, a, fs::path(), "");
		RunPasses(t, s, ob, 0, false, b, fs::path(), "");
		const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() / 2.0;
		const Noise nz = Measure(a, b, recv.recvClass, recv.recvMatch);
		json byClass = json::object();
		for (const auto& [k, v] : nz.pointByClass)
			byClass[ClassName(k)] = { { "sigma", v.first }, { "pixels", v.second } };
		json row{ { "spp", spp }, { "msPerRun", ms }, { "sunSigma", nz.sun }, { "sunPixels", nz.sunPx }, { "pointSigma", nz.point }, { "pointPixels", nz.pointPx },
			{ "pointSigmaByClass", byClass } };
		if (prevSun > 0)
			row["sunRatio"] = nz.sun / prevSun;
		if (prevPoint > 0)
			row["pointRatio"] = nz.point / prevPoint;
		prevSun = nz.sun;
		prevPoint = nz.point;
		std::printf("%s spp %u: %.0f ms/run, sun sigma %.5f (%llu px), point sigma %.5f (%llu px)%s\n", s.name.c_str(), spp, ms, nz.sun,
			static_cast<unsigned long long>(nz.sunPx), nz.point, static_cast<unsigned long long>(nz.pointPx),
			row.contains("pointRatio") ? std::format("  ratios sun {:.3f} point {:.3f} (1/sqrt2 = 0.707)", row.value("sunRatio", 0.0), row.value("pointRatio", 0.0)).c_str() : "");
		table.push_back(row);
	}
	fs::create_directories(out);
	prov["convergence"] = { { "method", "sigma(N) = RMS(run_a - run_b) / sqrt(2), independent seeds, graded receivers only (matched)" }, { "rows", table } };
	std::ofstream(out / "convergence.json") << prov.dump(1);
	return 0;
}

/// Phase 2 convergence (spec-s03 §4.2): the same scene at Phong tessellation levels L0 < L1 < ... (characters only), the same seed and spp.
/// Per receiver class (skin, hair, clothing) and channel (sun visibility, point shadowed / unshadowed ratio): the change between neighbouring
/// levels over pixels matched at both levels with the same class (silhouette pixels change receiver as the outline moves): mean, RMS,
/// 95th / 99th percentile of |change| and the share above 0.05.
int TessCheckCommand(int argc, char** argv)
{
	const fs::path snapshot = argv[2], out = argv[3];
	Options o = ParseOptions(argc, argv, 4);
	std::vector<int> levels = { 0, 1, 2, 3 };
	for (int i = 4; i + 1 < argc; ++i)
		if (std::string(argv[i]) == "--levels") {
			levels.clear();
			std::string l = argv[i + 1];
			for (std::size_t p = 0; p < l.size();) {
				const std::size_t c = l.find(',', p);
				levels.push_back(std::stoi(l.substr(p, c - p)));
				p = c == std::string::npos ? l.size() : c + 1;
			}
		}
	std::vector<float> prevSun, prevPoint;
	std::vector<std::uint8_t> prevMatch, prevCls;
	json rows = json::array();
	for (const int L : levels) {
		Scene s;
		Screen screen;
		Tracer t;
		json prov = json::object();
		if (!Prepare(snapshot, L, s, screen, t, prov))
			return 1;
		RenderResult r;
		PrimaryPass(t, s, screen, r, prov);
		Options ol = o;
		ol.seed = 77;
		RunPasses(t, s, ol, 0, false, r, fs::path(), "");
		const std::size_t n = r.sun.size();
		std::vector<float> pointRatio(n, -1.0f);
		for (std::size_t i = 0; i < n; ++i) {
			const float un = r.irr[i * 12] + r.irr[i * 12 + 1] + r.irr[i * 12 + 2];
			if (un > 1e-4f)
				pointRatio[i] = (r.irr[i * 12 + 3] + r.irr[i * 12 + 4] + r.irr[i * 12 + 5]) / un;
		}
		json row{ { "level", L }, { "triangles", s.indices.size() / 3 }, { "phongMaxDisplacement", s.phongMaxDisplacement } };
		if (!prevSun.empty()) {
			json byClass = json::object();
			for (const int cl : { static_cast<int>(kClsSkin), static_cast<int>(kClsHair), static_cast<int>(kClsClothing) }) {
				json ch = json::object();
				for (int channel = 0; channel < 2; ++channel) {
					const auto& cur = channel == 0 ? r.sun : pointRatio;
					const auto& prev = channel == 0 ? prevSun : prevPoint;
					std::vector<float> d;
					for (std::size_t i = 0; i < n; ++i)
						if (r.recvClass[i] == cl && prevCls[i] == cl && r.recvMatch[i] == 1 && prevMatch[i] == 1 && cur[i] >= 0 && prev[i] >= 0)
							d.push_back(std::fabs(cur[i] - prev[i]));
					if (d.empty())
						continue;
					double sum = 0, sq = 0;
					std::uint64_t big = 0;
					for (const float x : d) {
						sum += x;
						sq += double(x) * x;
						big += x > 0.05f;
					}
					auto pct = [&](double q) {
						std::vector<float> c2 = d;
						const std::size_t k = std::min(c2.size() - 1, static_cast<std::size_t>(q * c2.size()));
						std::nth_element(c2.begin(), c2.begin() + k, c2.end());
						return c2[k];
					};
					ch[channel == 0 ? "sun" : "point"] = { { "pixels", d.size() }, { "meanAbs", sum / d.size() }, { "rms", std::sqrt(sq / d.size()) },
						{ "p95", pct(0.95) }, { "p99", pct(0.99) }, { "shareOver0_05", static_cast<double>(big) / d.size() } };
				}
				byClass[ClassName(cl)] = ch;
			}
			row["changeFromPreviousLevel"] = byClass;
		}
		std::printf("%s level %d: %zu triangles, max displacement %.3f\n", s.name.c_str(), L, s.indices.size() / 3, s.phongMaxDisplacement);
		if (row.contains("changeFromPreviousLevel"))
			for (auto& [cl, ch] : row["changeFromPreviousLevel"].items())
				for (auto& [chn, v] : ch.items())
					std::printf("   %-8s %-5s px %8llu mean %.4f rms %.4f p95 %.4f p99 %.4f >0.05 %.4f\n", cl.c_str(), chn.c_str(),
						static_cast<unsigned long long>(v.value("pixels", 0ull)), v.value("meanAbs", 0.0), v.value("rms", 0.0), v.value("p95", 0.0), v.value("p99", 0.0),
						v.value("shareOver0_05", 0.0));
		rows.push_back(row);
		prevSun = r.sun;
		prevPoint = pointRatio;
		prevMatch = r.recvMatch;
		prevCls = r.recvClass;
	}
	// Extrapolated residual to the limit surface per class and channel (p99 of |change|): geometric continuation of the last two steps
	// (r = last / previous; residual = last x r / (1 - r)) and the conservative 1/n^2 bound of the second review (3.8 x the last step).
	json residual = json::object();
	if (rows.size() >= 3)
		for (const char* cl : { "skin", "hair", "clothing" })
			for (const char* ch : { "sun", "point" }) {
				const json& a = rows[rows.size() - 2]["changeFromPreviousLevel"];
				const json& b = rows[rows.size() - 1]["changeFromPreviousLevel"];
				if (!a.contains(cl) || !b.contains(cl) || !a[cl].contains(ch) || !b[cl].contains(ch))
					continue;
				const double sp = a[cl][ch].value("p99", 0.0), sl = b[cl][ch].value("p99", 0.0);
				const double r = sp > 0 ? sl / sp : 1.0;
				residual[std::string(cl) + " " + ch] = { { "lastStepP99", sl }, { "ratio", r }, { "geometricResidualP99", r < 1.0 ? sl * r / (1.0 - r) : -1.0 },
					{ "conservativeResidualP99", 3.8 * sl } };
				std::printf("   residual %-8s %-5s last step p99 %.4f ratio %.3f geometric %.4f conservative %.4f\n", cl, ch, sl, r, r < 1.0 ? sl * r / (1.0 - r) : -1.0, 3.8 * sl);
			}
	fs::create_directories(out);
	std::ofstream(out / "tesscheck.json") << json{ { "spp", o.spp }, { "rows", rows }, { "residual", residual }, { "note", "same seed and spp at every level; pixels matched at both levels with the same class" } }.dump(1);
	return 0;
}

/// Bias check (spec-s03 §4.1): the production spp against a high-spp run (16 x), independent seeds. Per class and channel: the mean signed
/// difference (a bias shows here; the two-seed sigma cannot show it), its standard error, and the RMS difference.
int BiasCheckCommand(int argc, char** argv)
{
	const fs::path snapshot = argv[2], out = argv[3];
	Options o = ParseOptions(argc, argv, 4);
	const std::uint32_t lo = o.spp ? o.spp : 256, hi = lo * 16;
	Scene s;
	Screen screen;
	Tracer t;
	json prov = json::object();
	if (!Prepare(snapshot, o.tess, s, screen, t, prov))
		return 1;
	RenderResult recv;
	PrimaryPass(t, s, screen, recv, prov);
	RenderResult a, b;
	Options oa = o, ob = o;
	oa.spp = lo;
	oa.seed = 11;
	RunPasses(t, s, oa, 0, false, a, fs::path(), "");
	// The high run = 16 independent runs at the low spp averaged (one dispatch at 16 x the spp exceeds the GPU timeout): 16 x lo samples per
	// pixel, each run with its own seed (its own lattice shifts).
	for (int k = 0; k < 16; ++k) {
		RenderResult part;
		ob.spp = lo;
		ob.seed = 1000 + k;
		RunPasses(t, s, ob, 0, false, part, fs::path(), "");
		if (k == 0) {
			b.sun.assign(part.sun.size(), 0.0f);
			b.irr.assign(part.irr.size(), 0.0f);
		}
		for (std::size_t i = 0; i < part.sun.size(); ++i)
			b.sun[i] += part.sun[i] / 16.0f;  // sky stays -1 (16 x -1 / 16)
		for (std::size_t i = 0; i < part.irr.size(); ++i)
			b.irr[i] += part.irr[i] / 16.0f;
	}
	const std::size_t n = recv.recvClass.size();
	json byClass = json::object();
	for (int cl = kClsSkin; cl <= kClsWater; ++cl) {
		json ch = json::object();
		for (int channel = 0; channel < 2; ++channel) {
			std::vector<float> ad;
			double sum = 0, sq = 0;
			std::uint64_t cnt = 0;
			for (std::size_t i = 0; i < n; ++i) {
				if (recv.recvMatch[i] != 1 || recv.recvClass[i] != cl)
					continue;
				double va, vb;
				if (channel == 0) {
					if (a.sun[i] < 0 || b.sun[i] < 0)
						continue;
					va = a.sun[i];
					vb = b.sun[i];
				} else {
					const double ua = a.irr[i * 12] + a.irr[i * 12 + 1] + a.irr[i * 12 + 2], ub = b.irr[i * 12] + b.irr[i * 12 + 1] + b.irr[i * 12 + 2];
					if (ua <= 1e-4 || ub <= 1e-4)
						continue;
					va = (a.irr[i * 12 + 3] + a.irr[i * 12 + 4] + a.irr[i * 12 + 5]) / ua;
					vb = (b.irr[i * 12 + 3] + b.irr[i * 12 + 4] + b.irr[i * 12 + 5]) / ub;
				}
				const double d = va - vb;
				sum += d;
				sq += d * d;
				++cnt;
				ad.push_back(static_cast<float>(std::fabs(d)));
			}
			if (!cnt)
				continue;
			const double mean = sum / cnt, rms = std::sqrt(sq / cnt);
			const std::size_t k99 = std::min(ad.size() - 1, static_cast<std::size_t>(0.99 * ad.size()));
			std::nth_element(ad.begin(), ad.begin() + k99, ad.end());
			const double p99 = ad[k99];
			ch[channel == 0 ? "sun" : "point"] = { { "pixels", cnt }, { "meanSignedDiff", mean }, { "standardErrorOfMean", rms / std::sqrt(double(cnt)) }, { "rmsDiff", rms }, { "p99AbsDiff", p99 } };
			std::printf("%s %-9s %-5s px %9llu mean(lo - hi) %+.6f (s.e. %.6f) rms %.5f\n", s.name.c_str(), ClassName(cl), channel == 0 ? "sun" : "point",
				static_cast<unsigned long long>(cnt), mean, rms / std::sqrt(double(cnt)), rms);
		}
		if (!ch.empty())
			byClass[ClassName(cl)] = ch;
	}
	fs::create_directories(out);
	std::ofstream(out / "biascheck.json") << json{ { "sppLow", lo }, { "sppHigh", hi }, { "byClass", byClass },
		{ "note", "pixel errors are spatially correlated (lattice shift per pixel is independent, so the s.e. is a fair scale only roughly)" } }.dump(1);
	return 0;
}

/// Independent-estimator check (round-3 review A3, spec-s03 §4.1): the production estimator (lattice + per-pixel shift, visible-cap /
/// cone sampling, Hash RNG) against an independent one (PCG RNG, plain random samples, sphere emitters by uniform AREA sampling with the
/// area -> solid angle conversion, the sun by rejection in the disc with its importance weight). Same integrals, different math: a sampling
/// error in either shows as a mean difference. Per class and channel: z = mean(d) / (sd(d) / sqrt(n)), flagged when |z| > 3.
int EstCheckCommand(int argc, char** argv)
{
	const fs::path snapshot = argv[2], out = argv[3];
	Options o = ParseOptions(argc, argv, 4);
	if (!o.spp)
		o.spp = 256;
	Scene s;
	Screen screen;
	Tracer t;
	json prov = json::object();
	if (!Prepare(snapshot, o.tess, s, screen, t, prov))
		return 1;
	RenderResult recv;
	PrimaryPass(t, s, screen, recv, prov);
	RenderResult a, b;
	Options oa = o, ob = o;
	oa.seed = 31;
	ob.seed = 47;
	ob.independent = true;
	RunPasses(t, s, oa, 0, false, a, fs::path(), "");
	RunPasses(t, s, ob, 0, false, b, fs::path(), "");
	const std::size_t n = recv.recvClass.size();
	json byClass = json::object();
	int flagged = 0, tested = 0;
	for (int cl = kClsSkin; cl <= kClsWater; ++cl) {
		json ch = json::object();
		for (int channel = 0; channel < 2; ++channel) {
			double sum = 0, sq = 0;
			std::uint64_t cnt = 0;
			for (std::size_t i = 0; i < n; ++i) {
				if (recv.recvMatch[i] != 1 || recv.recvClass[i] != cl)
					continue;
				double va, vb;
				if (channel == 0) {
					if (a.sun[i] < 0 || b.sun[i] < 0)
						continue;
					va = a.sun[i];
					vb = b.sun[i];
				} else {
					const double ua = a.irr[i * 12] + a.irr[i * 12 + 1] + a.irr[i * 12 + 2], ub = b.irr[i * 12] + b.irr[i * 12 + 1] + b.irr[i * 12 + 2];
					if (ua <= 1e-4 || ub <= 1e-4)
						continue;
					va = (a.irr[i * 12 + 3] + a.irr[i * 12 + 4] + a.irr[i * 12 + 5]) / ua;
					vb = (b.irr[i * 12 + 3] + b.irr[i * 12 + 4] + b.irr[i * 12 + 5]) / ub;
				}
				const double d = va - vb;
				sum += d;
				sq += d * d;
				++cnt;
			}
			if (cnt < 100)
				continue;
			const double mean = sum / cnt, var = std::max(0.0, sq / cnt - mean * mean), se = std::sqrt(var / cnt);
			const double z = se > 0 ? mean / se : 0.0;
			++tested;
			flagged += std::fabs(z) > 3.0;
			ch[channel == 0 ? "sun" : "point"] = { { "pixels", cnt }, { "meanDiff", mean }, { "standardError", se }, { "z", z }, { "flagged", std::fabs(z) > 3.0 } };
			std::printf("%s %-9s %-5s px %9llu mean(prod - indep) %+.6f se %.6f z %+.2f%s\n", s.name.c_str(), ClassName(cl), channel == 0 ? "sun" : "point",
				static_cast<unsigned long long>(cnt), mean, se, z, std::fabs(z) > 3.0 ? "  FLAGGED" : "");
		}
		if (!ch.empty())
			byClass[ClassName(cl)] = ch;
	}
	fs::create_directories(out);
	std::ofstream(out / "estcheck.json") << json{ { "spp", o.spp }, { "tested", tested }, { "flagged", flagged }, { "byClass", byClass },
		{ "method", "production (lattice, visible cap, cone, Hash) vs independent (PCG, area sampling + PBRT 5.5 pdf conversion, disc rejection + weight)" } }.dump(1);
	return 0;
}

/// (S0.4 round 7, s04-definitions R7.0 / R7.7 (6)) The render's own hair canonical triangles on the CPU (no device), for s07canon: R6.1 (a) + (b),
/// plus (c) when a_backSheets. o_copyOf[shape] = the kept shape a draw copy follows (-1 otherwise).
std::vector<std::uint32_t> HairCanonCpuStrands(const ref::Scene& a_s, bool a_backSheets, ref::json& o_log, std::vector<int>& o_copyOf, std::vector<std::uint32_t>* o_strands)
{
	std::vector<GpuShape> gs(a_s.shapes.size());
	std::vector<std::uint32_t> canon = Tracer::HairCanon(a_s, gs, true, a_backSheets, o_log, o_strands);
	o_copyOf.assign(a_s.shapes.size(), -1);
	for (std::size_t i = 0; i < gs.size(); ++i)
		if (gs[i].pad[0] != 0u)
			o_copyOf[gs[i].pad[0] - 1u] = static_cast<int>(i);
	return canon;
}
/// (S0.4 round 10, R10.7) the overflow set of the last HairCanonCpuStrands call with o_strands.
std::vector<std::uint32_t> HairStrandOverflowTris()
{
	return g_strandOverflowList;
}
std::vector<std::uint32_t> HairCanonCpu(const ref::Scene& a_s, bool a_backSheets, ref::json& o_log, std::vector<int>& o_copyOf)
{
	return HairCanonCpuStrands(a_s, a_backSheets, o_log, o_copyOf, nullptr);
}

/// (S0.4 round 8, s04-definitions R8.7) trace-segments <snapshot> origins|segments <in tsv> <out tsv>: the reference kernel (strand rule, the render's
/// own canonical map and strand relation: --hair-one-layer --hair-strands, policy 0 = --no-hanika) on given pixels / segments.
///   origins:  in "x y" per line -> out "x y ox oy oz ok selfShape selfPrim" (ShadowOrigin: the origin the Sun / Point passes use).
///   segments: in "id x y ox oy oz dx dy dz tmax" -> out "id hits groups layers hairT overflow hitSum selfGroup nonHairT" (Segs kernel).
int TraceSegmentsCommand(int argc, char** argv)
{
	if (argc < 6) {
		std::printf("usage: screfrender trace-segments <snapshot> origins|segments|cloth-segments <in tsv> <out tsv>\n");
		return 2;
	}
	const fs::path snapshot = argv[2];
	const std::string mode = argv[3];
	const fs::path inFile = argv[4], outFile = argv[5];
	if (outFile.string().find("CS-Capture") != std::string::npos) {
		std::printf("FAILED: refusing to write under D:\\CS-Capture\n");
		return 1;
	}
	Scene s;
	Screen screen;
	Tracer t;
	t.hairOneLayer = true;
	t.hairStrands = true;
	json prov = json::object();
	if (!Prepare(snapshot, 0, s, screen, t, prov))
		return 1;
	if (!t.psoSegs || (mode == "cloth-segments" && !t.psoSegsC)) {
		std::printf("FAILED: SegsS.cso / OriginsS.cso / SegsC.cso missing next to the exe\n");
		return 1;
	}
	RenderResult r;
	PrimaryPass(t, s, screen, r, prov);
	std::ifstream in(inFile);
	std::vector<std::vector<double>> rows;
	std::string line;
	while (std::getline(in, line)) {
		if (line.empty() || line[0] == '#')
			continue;
		std::istringstream ss(line);
		std::vector<double> v;
		double d;
		while (ss >> d)
			v.push_back(d);
		if (v.size() >= (mode == "origins" ? 2u : 10u))
			rows.push_back(v);
	}
	Constants c{};
	std::memcpy(c.invViewProj, s.viewProjInverse, sizeof(c.invViewProj));
	c.width = s.width;
	c.height = s.height;
	c.matrixRowVector = MatrixConvention(s);
	for (int i = 0; i < 3; ++i)
		c.eye[i] = static_cast<float>(t.eye[i]);
	c.policy = 0;
	c.pad1 = t.strandTris;
	std::ofstream out(outFile);
	constexpr std::size_t kBatch = 65536;
	// (S0.4 round 10, s04-definitions R10.1) cloth-segments: optional trailing columns (carrier, carrierHand) per segment; each group is dispatched
	// with the Constants' Carrier / CarrierHand set, as the point pass does. Rows without them (and the other modes) run with 0, as before.
	std::map<std::pair<std::uint32_t, std::uint32_t>, std::vector<std::size_t>> groups;
	for (std::size_t i = 0; i < rows.size(); ++i) {
		const bool cc = mode == "cloth-segments" && rows[i].size() >= 12u;
		groups[{ cc ? static_cast<std::uint32_t>(rows[i][10]) : 0u, cc ? static_cast<std::uint32_t>(rows[i][11]) : 0u }].push_back(i);
	}
	std::vector<std::string> lines(rows.size());
	for (const auto& [key, idx] : groups) {
		c.carrier = key.first;
		c.carrierHand = key.second;
		for (std::size_t b0 = 0; b0 < idx.size(); b0 += kBatch) {
			const std::size_t cnt = std::min(kBatch, idx.size() - b0);
			std::vector<float> buf(cnt * 16, 0.0f);
			for (std::size_t k = 0; k < cnt; ++k) {
				const auto& v = rows[idx[b0 + k]];
				const bool seg = mode != "origins";
				const std::uint32_t x = static_cast<std::uint32_t>(v[seg ? 1 : 0]), y = static_cast<std::uint32_t>(v[seg ? 2 : 1]);
				const std::uint32_t pix = y * s.width + x;
				std::memcpy(&buf[k * 16], &pix, 4);
				if (seg)
					for (int q = 0; q < 7; ++q)
						buf[k * 16 + 1 + static_cast<std::size_t>(q)] = static_cast<float>(v[3 + static_cast<std::size_t>(q)]);
			}
			t.Write(t.vis.Get(), buf.data(), buf.size() * 4);
			c.spp = static_cast<std::uint32_t>(cnt);
			t.Dispatch(mode == "origins" ? t.psoOrigins.Get() : mode == "cloth-segments" ? t.psoSegsC.Get() : t.psoSegs.Get(), c, static_cast<std::uint32_t>(cnt), 1);
			t.gpu.Flush();
			const auto o = t.gpu.Read<float>(t.vis.Get(), cnt * 16);
			auto u = [&](std::size_t k, int q) { std::uint32_t w; std::memcpy(&w, &o[k * 16 + static_cast<std::size_t>(q)], 4); return w; };
			for (std::size_t k = 0; k < cnt; ++k) {
				const auto& v = rows[idx[b0 + k]];
				auto& out_ = lines[idx[b0 + k]];
				if (mode == "origins")
					out_ = std::format("{} {} {:.9g} {:.9g} {:.9g} {} {} {} {:.9g} {:.9g} {:.9g}\n", static_cast<long long>(v[0]), static_cast<long long>(v[1]), o[k * 16 + 1], o[k * 16 + 2],
						o[k * 16 + 3], o[k * 16 + 4] > 0.5f ? 1 : 0, u(k, 5), u(k, 6), o[k * 16 + 7], o[k * 16 + 8], o[k * 16 + 9]);  // (R9.2) + the G-buffer normal
				else if (mode == "cloth-segments")
					out_ = std::format("{} {} {:.9g} {} {:.9g} {:.9g} {}\n", static_cast<long long>(v[0]), u(k, 8), o[k * 16 + 9], u(k, 10), o[k * 16 + 11], o[k * 16 + 12], u(k, 13));
				else
					out_ = std::format("{} {} {} {} {:.9g} {} {} {} {:.9g}\n", static_cast<long long>(v[0]), u(k, 8), u(k, 9), u(k, 10), o[k * 16 + 11], u(k, 12), u(k, 13), u(k, 14),
						o[k * 16 + 15]);
			}
		}
	}
	for (const auto& l : lines)
		out << l;
	std::printf("trace-segments %s %s: %zu records, strand relation %s\n", s.name.c_str(), mode.c_str(), rows.size(),
		t.hairOneLayerLog.contains("strands") ? t.hairOneLayerLog["strands"].dump().c_str() : "missing");
	return 0;
}
