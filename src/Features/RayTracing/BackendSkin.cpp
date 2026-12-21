// (45i) Skinned characters on the ray tracer's D3D12 side.
//
// A skinned shape is uploaded once (a few per frame): its rest vertices with bone indices and
// weights, its indices, a vertex buffer the skinning writes and a BLAS buffer sized for builds
// with ALLOW_UPDATE. Every frame it is drawn, SkinCharactersCS skins it with this frame's bone
// matrices (FrameInput::skinBones, copied into the command context's own upload buffer) and its
// BLAS is refit in place (PERFORM_UPDATE); the first build and a periodic rebuild (every
// kSkinRebuildFrames refits, a few per frame) use a full build. First builds are capped per
// frame; refits are not, so a shape that was traced once is traced on every frame it is drawn
// (the caster filter relies on that). Every resource goes through Retire(): released once the GPU
// passed the fence of the last submission that may use it. The CPU never waits.

#include "Backend.h"
#include "SheetPairing.h"
#include "CharacterVertexNormals.h"  // (54o E2c) the one builder of character vertex normals (face parts rebuilt on rest updates)
#include "ShapeClassify.h"  // (A2) HairTwinTest: the one hair-twin test

#include "Utils/D3D.h"

#include <algorithm>
#include <bit>
#include <unordered_map>

// Generated at build time from Shaders/SkinCharactersCS.hlsl by the Windows SDK's dxc (CMakeLists.txt). (53v) The SKIN_SURFACE variant (the
// surface record pass) is the normals unit's (BackendNormals.cpp).
#include "RayTracing/SkinCharactersCS.dxil.h"
#include "RayTracing/SkinMergedCS.dxil.h"         // (S1.4a C4)
#include "RayTracing/SkinSurfaceMergedCS.dxil.h"  // (S1.4a C4) the surface records' merged pass (recorded in BackendNormals.cpp)
#include "RayTracing/SkinTessCS.dxil.h"         // (54n E) Smooth Coarse Heads: the Phong edge points
#include "RayTracing/SkinTessNormalsCS.dxil.h"  // (54n E) and the recomputed normals

namespace RayTracingRT
{
	namespace
	{
		// (53ax) The cut-out (non-opaque) character geometry: each candidate reported once per ray (DXR NO_DUPLICATE_ANYHIT_INVOCATION, which inline
		// RayQuery honours too). The coverage candidates multiply a ray's transmittance (Visibility.hlsli g_visTransmit): a triangle reported twice
		// would darken twice (the DXR translucent-shadow precedent requires the flag). The same flags at the size query, the build and the refit.
		constexpr D3D12_RAYTRACING_GEOMETRY_FLAGS kSkinCutoutGeometryFlags = D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION;

		std::string Hr(HRESULT a_hr) { return std::format("0x{:08X}", static_cast<std::uint32_t>(a_hr)); }

		std::uint64_t AlignUp(std::uint64_t a_value, std::uint64_t a_alignment) { return (a_value + a_alignment - 1) & ~(a_alignment - 1); }

		// (S1.2 review) SkinTransition and kSkinGroupSize: Backend members (Backend.h), shared with the normals unit.
		constexpr std::uint32_t kSkinVertexBytes = sizeof(SkinVertex);
		constexpr std::uint32_t kSkinOutputStride = sizeof(float) * 3;

		// (46q) QPC ticks per ms (the grace period of merged character BLASes).
		double QpcPerMs()
		{
			static const double perMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return static_cast<double>(f.QuadPart) / 1000.0;
			}();
			return perMs;
		}
	}

	bool Backend::CreateSkinPipelines()
	{
		// (50d) 64-DWORD budget: constants, t0 / t1 / u0.
		static constexpr RootSignatureBudget kBudget{ 4, 3, 0 };
		static_assert(kBudget.Dwords() <= kMaxRootSignatureDwords, "the skinning root signature is over 64 DWORDs");
		D3D12_ROOT_PARAMETER params[4]{};
		static_assert(std::extent_v<decltype(params)> == kBudget.Parameters());
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[0].Constants.ShaderRegister = 0;
		params[0].Constants.Num32BitValues = kBudget.constants;
		params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[1].Descriptor.ShaderRegister = 0;
		params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[2].Descriptor.ShaderRegister = 1;
		params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[3].Descriptor.ShaderRegister = 0;
		params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.NumParameters = kBudget.Parameters();
		rootDesc.pParameters = params;
		ComPtr<ID3DBlob> blob, error;
		HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
		if (SUCCEEDED(hr))
			NoteRootSignature("skin", blob.Get());  // (54e) the self-test root signature record
		if (FAILED(hr) || FAILED(hr = CreateRootSig(blob.Get(), skinRootSignature_, "skinRootSignature_"))) {
			skinRootSignature_.Reset();
			logger::warn("[RayTracing] Characters unavailable: the skinning root signature failed ({})", Hr(hr));
			return false;
		}
		D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = skinRootSignature_.Get();
		psoDesc.CS.pShaderBytecode = g_SkinCharactersCS;
		psoDesc.CS.BytecodeLength = sizeof(g_SkinCharactersCS);
		if (FAILED(hr = CreatePso(psoDesc, skinPipeline_, "skinPipeline_"))) {
			skinPipeline_.Reset();
			skinRootSignature_.Reset();
			logger::warn("[RayTracing] Characters unavailable: the skinning shader was rejected by the driver ({})", Hr(hr));
			return false;
		}
		// (53v) The surface record pass (same root signature): the normals unit (BackendNormals.cpp). Not fatal.
		NormalsCreatePipeline(psoDesc);
		CreateSkinMergedPipelines();  // (S1.4a C4) not fatal either
		return true;
	}

	bool Backend::CreateSkinMergedPipelines()
	{
		// (S1.4a C4, SkinMergedCS.hlsl) b0 4 constants, t1 Bones and t2 Table (root SRVs), one table (rest SRVs t0 space1, output SRVs t0 space2,
		// output UAVs u0 space1; kSkinMergedBlocks each), u0 Surface (root UAV): 11 DWORDs. Not fatal: the per-shape path stays.
		static constexpr RootSignatureBudget kBudget{ 4, 3, 1 };
		static_assert(kBudget.Dwords() <= kMaxRootSignatureDwords, "the merged skinning root signature is over 64 DWORDs");
		D3D12_DESCRIPTOR_RANGE ranges[3]{};
		ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[0].NumDescriptors = kSkinMergedBlocks;
		ranges[0].BaseShaderRegister = 0;
		ranges[0].RegisterSpace = 1;
		ranges[0].OffsetInDescriptorsFromTableStart = 0;
		ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
		ranges[1].NumDescriptors = kSkinMergedBlocks;
		ranges[1].BaseShaderRegister = 0;
		ranges[1].RegisterSpace = 2;
		ranges[1].OffsetInDescriptorsFromTableStart = kSkinMergedBlocks;
		ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
		ranges[2].NumDescriptors = kSkinMergedBlocks;
		ranges[2].BaseShaderRegister = 0;
		ranges[2].RegisterSpace = 1;
		ranges[2].OffsetInDescriptorsFromTableStart = 2 * kSkinMergedBlocks;
		D3D12_ROOT_PARAMETER params[5]{};
		static_assert(std::extent_v<decltype(params)> == kBudget.Parameters());
		params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
		params[0].Constants.ShaderRegister = 0;
		params[0].Constants.Num32BitValues = kBudget.constants;
		params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[1].Descriptor.ShaderRegister = 1;
		params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
		params[2].Descriptor.ShaderRegister = 2;
		params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
		params[3].DescriptorTable.NumDescriptorRanges = 3;
		params[3].DescriptorTable.pDescriptorRanges = ranges;
		params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
		params[4].Descriptor.ShaderRegister = 0;
		for (auto& p : params)
			p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
		D3D12_ROOT_SIGNATURE_DESC rootDesc{};
		rootDesc.NumParameters = kBudget.Parameters();
		rootDesc.pParameters = params;
		ComPtr<ID3DBlob> blob, error;
		HRESULT hr = D3D12SerializeRootSignature(&rootDesc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error);
		if (SUCCEEDED(hr))
			NoteRootSignature("skin-merged", blob.Get());  // the self-test's root signature record (G-root)
		if (FAILED(hr) || FAILED(hr = CreateRootSig(blob.Get(), skinMergedRootSignature_, "skinMergedRootSignature_"))) {
			skinMergedRootSignature_.Reset();
			mergedPipelineOff_ = std::format("its root signature failed ({})", Hr(hr));
			logger::warn("[RayTracing] Characters: Merged Skin Dispatch unavailable: {}; one dispatch per shape", mergedPipelineOff_);
			return false;
		}
		D3D12_COMPUTE_PIPELINE_STATE_DESC psoDesc{};
		psoDesc.pRootSignature = skinMergedRootSignature_.Get();
		psoDesc.CS.pShaderBytecode = g_SkinMergedCS;
		psoDesc.CS.BytecodeLength = sizeof(g_SkinMergedCS);
		if (SUCCEEDED(hr = CreatePso(psoDesc, skinMergedPipeline_, "skinMergedPipeline_"))) {
			psoDesc.CS.pShaderBytecode = g_SkinSurfaceMergedCS;
			psoDesc.CS.BytecodeLength = sizeof(g_SkinSurfaceMergedCS);
			hr = CreatePso(psoDesc, surfaceMergedPipeline_, "surfaceMergedPipeline_");
		}
		if (FAILED(hr)) {
			skinMergedPipeline_.Reset();
			surfaceMergedPipeline_.Reset();
			skinMergedRootSignature_.Reset();
			mergedPipelineOff_ = std::format("the driver rejected its shader ({})", Hr(hr));
			logger::warn("[RayTracing] Characters: Merged Skin Dispatch unavailable: {}; one dispatch per shape", mergedPipelineOff_);
			return false;
		}
		// (54n E) Smooth Coarse Heads (SkinTessCS): the same root signature. Not fatal: without them no shape is tessellated.
		psoDesc.CS.pShaderBytecode = g_SkinTessCS;
		psoDesc.CS.BytecodeLength = sizeof(g_SkinTessCS);
		if (SUCCEEDED(hr = CreatePso(psoDesc, skinTessPipeline_, "skinTessPipeline_"))) {
			psoDesc.CS.pShaderBytecode = g_SkinTessNormalsCS;
			psoDesc.CS.BytecodeLength = sizeof(g_SkinTessNormalsCS);
			hr = CreatePso(psoDesc, skinTessNormalsPipeline_, "skinTessNormalsPipeline_");
		}
		if (FAILED(hr)) {
			skinTessPipeline_.Reset();
			skinTessNormalsPipeline_.Reset();
			logger::warn("[RayTracing] Characters: Smooth Coarse Heads unavailable: the driver rejected its shader ({})", Hr(hr));
		}
		return true;
	}

	bool Backend::EnsureSkinTable(ComPtr<ID3D12Resource>& io_buffer, void*& io_mapped, std::uint64_t& io_capacity, std::uint64_t a_bytes, const wchar_t* a_name)
	{
		// (S1.4a C4) The bone buffer's rules (RecordSkinning): the context is free while it records, so a too small table is replaced at once.
		if (io_buffer && io_capacity >= a_bytes)
			return true;
		if (io_buffer) {
			if (io_mapped)
				io_buffer->Unmap(0, nullptr);
			skinStats_.boneBytes -= std::min(skinStats_.boneBytes, io_capacity);
			io_buffer.Reset();
			io_mapped = nullptr;
			io_capacity = 0;
		}
		const std::uint64_t capacity = std::bit_ceil(std::max<std::uint64_t>(a_bytes, 16 * 1024));
		io_buffer = CreateBuffer(capacity, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
		if (!io_buffer || FAILED(io_buffer->Map(0, nullptr, &io_mapped)) || !io_mapped) {
			io_buffer.Reset();
			io_mapped = nullptr;
			return false;
		}
		io_buffer->SetName(a_name);
		io_capacity = capacity;
		skinStats_.boneBytes += capacity;  // counted with the bone buffers (the skinning's upload memory)
		return true;
	}

	bool Backend::WriteSkinMergedDescriptors(const CommandContext& a_context, SkinMergedRange a_range, D3D12_GPU_DESCRIPTOR_HANDLE& o_table, std::string& o_reason)
	{
		// (S1.4a C4) One of this context's ranges (after the dynamic blocks): [0, 32) rest SRVs of skinStaticPool_, [32, 64) output SRVs and
		// [64, 96) output UAVs of skinOutputPool_, a view per live block, null views elsewhere. A slot's block is the same resource for every list
		// that uses it (a block is given back only when empty).
		// (fix SF1) D3D12 rule: our root signatures are version 1.0, so every descriptor table is DESCRIPTORS_VOLATILE: a descriptor may change
		// while the list that references it is being recorded, but must stay unchanged from that list's submission (ExecuteCommandLists) until the
		// GPU has finished it (D3D12 docs, "Root Signature Version 1.1" > descriptor volatility). So a range is written only while no submitted
		// list can read it: each pass that reads one has its own range per context (SkinMergedRange), a context records again only once its
		// previous lists are done (ContextFree), and RecordSkinning / RecordSkinSurfaces each run at most once per use of a context. (Before,
		// under Early Prep, PrepareFrame wrote the one range for the prep list, which may already be executing, and ExecuteFrame's surface pass
		// rewrote it.)
		if (skinStaticPool_.blocks.size() > kSkinMergedBlocks || skinOutputPool_.blocks.size() > kSkinMergedBlocks) {
			o_reason = std::format("a pool has more blocks ({} / {}) than its table ({}) this frame", skinStaticPool_.blocks.size(), skinOutputPool_.blocks.size(),
				kSkinMergedBlocks);
			return false;
		}
		const auto index = static_cast<UINT>(&a_context - contexts_.data());
		const UINT range = index * static_cast<UINT>(SkinMergedRange::Count) + static_cast<UINT>(a_range);
		const UINT base = kDynamicBase + static_cast<UINT>(kContexts) * kDynamicDescriptors + range * kSkinMergedDescriptors;
		auto cpu = descriptorHeap_->GetCPUDescriptorHandleForHeapStart();
		cpu.ptr += static_cast<SIZE_T>(descriptorSize_) * base;
		auto at = [&](UINT a_slot) {
			auto h = cpu;
			h.ptr += static_cast<SIZE_T>(descriptorSize_) * a_slot;
			return h;
		};
		D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
		srv.Format = DXGI_FORMAT_R32_TYPELESS;
		srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
		uav.Format = DXGI_FORMAT_R32_TYPELESS;
		uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
		uav.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
		auto writeSrv = [&](const GpuArena& a_pool, UINT a_first) {
			for (UINT b = 0; b < kSkinMergedBlocks; ++b) {
				const bool live = b < a_pool.blocks.size() && a_pool.blocks[b].live && a_pool.blocks[b].resource;
				srv.Buffer.NumElements = live ? static_cast<UINT>(a_pool.blocks[b].size / 4) : 1;
				device_->CreateShaderResourceView(live ? a_pool.blocks[b].resource.Get() : nullptr, &srv, at(a_first + b));
			}
		};
		writeSrv(skinStaticPool_, 0);
		writeSrv(skinOutputPool_, kSkinMergedBlocks);
		for (UINT b = 0; b < kSkinMergedBlocks; ++b) {
			const bool live = b < skinOutputPool_.blocks.size() && skinOutputPool_.blocks[b].live && skinOutputPool_.blocks[b].resource;
			uav.Buffer.NumElements = live ? static_cast<UINT>(skinOutputPool_.blocks[b].size / 4) : 1;
			device_->CreateUnorderedAccessView(live ? skinOutputPool_.blocks[b].resource.Get() : nullptr, nullptr, &uav, at(2 * kSkinMergedBlocks + b));
		}
		o_table = descriptorHeap_->GetGPUDescriptorHandleForHeapStart();
		o_table.ptr += static_cast<UINT64>(descriptorSize_) * base;
		return true;
	}

	Backend::MergedSkinState Backend::GetMergedSkinState() const
	{
		// (S1.4a fix SF3) In this order: the switch, the pipelines, nothing skinned yet (since the device or the last switch change), the last
		// skinning frame's fallback, the last surface pass's fallback.
		if (!mergedSkin_)
			return MergedSkinState::Off;
		if (!mergedPipelineOff_.empty())
			return MergedSkinState::NotRunning;
		if (skinningFrames_ == 0)
			return MergedSkinState::Idle;
		if (!mergedSkinOff_.empty())
			return MergedSkinState::NotRunning;
		if (!mergedSurfaceOff_.empty())
			return MergedSkinState::Partly;
		return MergedSkinState::Running;
	}

	const std::string& Backend::MergedSkinReason() const
	{
		static const std::string none;
		switch (GetMergedSkinState()) {
		case MergedSkinState::NotRunning:
			return !mergedPipelineOff_.empty() ? mergedPipelineOff_ : mergedSkinOff_;
		case MergedSkinState::Partly:
			return mergedSurfaceOff_;
		default:
			return none;
		}
	}

	std::string Backend::MergedSkinStatus() const
	{
		switch (GetMergedSkinState()) {
		case MergedSkinState::Off:
			return "off (switch): one dispatch per shape";
		case MergedSkinState::NotRunning:
			return std::format("not running: {} (one dispatch per shape)", MergedSkinReason());
		case MergedSkinState::Idle:
			return "idle (no character skinned yet)";
		case MergedSkinState::Partly:
			return std::format("partly: surface pass on the per-shape path ({})", MergedSkinReason());
		default:
			return std::format("running ({} merged dispatch(es) on the last skinning frame)", mergedDispatchesLastFrame_);
		}
	}

	void Backend::SetSkinFault(std::string a_reason)
	{
		if (!skinFault_.empty())
			return;
		skinFault_ = std::move(a_reason);
		logger::error("[RayTracing] Characters: {} -- switched off", skinFault_);
	}

	bool Backend::BuildSkinTess(const SkinGeometry& a_geometry, SkinShape& io_shape, bool& o_fine)
	{
		// (54n E) Smooth Coarse Heads (Phong 1->4, SkinTessCS.hlsl). Topology only (the positions are the skinned ones, every frame): the unique
		// edges, the sub-triangles, the weld groups (the one builder's position weld, CharacterVertexNormals.h, for the corners; an edge point's group = its edge's two corner
		// groups, so a UV seam's duplicated edge points share one normal) and each group's sub-triangle corners. Decided here once per shape.
		o_fine = false;
		const std::uint32_t vertices = a_geometry.Vertices(), triangles = a_geometry.Triangles();
		if (!SkinTessAvailable() || !a_geometry.Opaque() || a_geometry.normals.size() != vertices || vertices == 0 || triangles == 0)
			return false;
		const auto& idx = a_geometry.indices;
		auto pos = [&](std::uint32_t a_v) { return a_geometry.vertices[a_v].position; };
		std::unordered_map<std::uint64_t, std::uint32_t> edgeIds;
		edgeIds.reserve(static_cast<std::size_t>(triangles) * 2);
		std::vector<std::uint32_t> edges;
		std::vector<std::uint32_t> mids(static_cast<std::size_t>(triangles) * 3);
		std::vector<float> lengths;
		for (std::uint32_t t = 0; t < triangles; ++t) {
			for (std::uint32_t k = 0; k < 3; ++k) {
				const std::uint32_t i = idx[t * 3 + k], j = idx[t * 3 + (k + 1) % 3];
				const std::uint64_t key = (static_cast<std::uint64_t>(std::min(i, j)) << 32) | std::max(i, j);
				auto [it, added] = edgeIds.try_emplace(key, static_cast<std::uint32_t>(edges.size() / 2));
				if (added) {
					edges.push_back(std::min(i, j));
					edges.push_back(std::max(i, j));
					const float* a = pos(i);
					const float* b = pos(j);
					const float d[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] };
					lengths.push_back(std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]));
				}
				mids[t * 3 + k] = it->second;
			}
		}
		const std::uint32_t edgeCount = static_cast<std::uint32_t>(edges.size() / 2);
		if (edgeCount == 0)
			return false;
		std::vector<float> sorted = lengths;
		std::nth_element(sorted.begin(), sorted.begin() + sorted.size() / 2, sorted.end());
		const float median = sorted[sorted.size() / 2];
		if (!(median > kSkinTessMinMedianEdge)) {
			o_fine = true;
			return false;
		}
		const std::uint32_t traced = vertices + edgeCount;
		if (traced > kSkinMaxVertices || static_cast<std::uint64_t>(triangles) * 4 > kSkinMaxTriangles)
			return false;
		// Weld groups: the corners by the one builder's clusters (CharacterVertexNormals.h: Rule::Crease for the face rule, Rule::Weld for 54n), an edge
		// point by its two corners' clusters.
		std::vector<std::uint32_t> weld(traced);
		std::uint32_t groups = 0;
		{
			const RayTracingVertexNormals::Topology corners = RayTracingVertexNormals::MakeTopology(
				RayTracingVertexNormals::Positions{ a_geometry.vertices.front().position, sizeof(SkinVertex) / sizeof(float) }, vertices, idx,
				a_geometry.tessRequest == SkinGeometry::kTessRequestFresh ? RayTracingVertexNormals::Rule::Crease : RayTracingVertexNormals::Rule::Weld);
			std::copy(corners.cluster.begin(), corners.cluster.end(), weld.begin());
			groups = corners.clusters;
			std::unordered_map<std::uint64_t, std::uint32_t> byPair;
			byPair.reserve(edgeCount);
			for (std::uint32_t e = 0; e < edgeCount; ++e) {
				const std::uint32_t ga = weld[edges[e * 2]], gb = weld[edges[e * 2 + 1]];
				const auto [it, added] = byPair.try_emplace((static_cast<std::uint64_t>(std::min(ga, gb)) << 32) | std::max(ga, gb), groups);
				if (added)
					++groups;
				weld[vertices + e] = it->second;
			}
		}
		// Sub-triangles: 4t + k of parent (a, b, c) = (a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca) (winding kept).
		std::vector<std::uint32_t> sub(static_cast<std::size_t>(triangles) * 12);
		for (std::uint32_t t = 0; t < triangles; ++t) {
			const std::uint32_t a = idx[t * 3], b = idx[t * 3 + 1], c = idx[t * 3 + 2];
			const std::uint32_t ab = vertices + mids[t * 3], bc = vertices + mids[t * 3 + 1], ca = vertices + mids[t * 3 + 2];
			const std::uint32_t s[12] = { a, ab, ca, ab, b, bc, ca, bc, c, ab, bc, ca };
			std::copy_n(s, 12, sub.data() + static_cast<std::size_t>(t) * 12);
		}
		// Each group's sub-triangle corners (CSR).
		std::vector<std::uint32_t> starts(static_cast<std::size_t>(groups) + 1, 0);
		for (const std::uint32_t v : sub)
			++starts[weld[v] + 1];
		for (std::uint32_t g = 0; g < groups; ++g) {
			if (starts[g + 1] > 128)  // SkinTessCS kMaxRing
				return false;
			starts[g + 1] += starts[g];
		}
		std::vector<std::uint32_t> lists(starts[groups]);
		{
			std::vector<std::uint32_t> fill(starts.begin(), starts.end() - 1);
			for (std::size_t k = 0; k < sub.size(); ++k)
				lists[fill[weld[sub[k]]]++] = static_cast<std::uint32_t>(k / 3);
		}
		// The shape's sign (the builder's outward sign) and the Phong lift at rest (reported).
		auto decode = [](std::uint32_t a_p, float o_n[3]) {
			float x = static_cast<float>(static_cast<std::int16_t>(a_p & 0xFFFFu)) / 32767.0f, y = static_cast<float>(static_cast<std::int16_t>(a_p >> 16)) / 32767.0f;
			float z = 1.0f - std::abs(x) - std::abs(y);
			const float t = std::max(-z, 0.0f);
			x += x >= 0.0f ? -t : t;
			y += y >= 0.0f ? -t : t;
			const float l = std::sqrt(x * x + y * y + z * z);
			o_n[0] = l > 0.0f ? x / l : 0.0f;
			o_n[1] = l > 0.0f ? y / l : 0.0f;
			o_n[2] = l > 0.0f ? z / l : 1.0f;
		};
		double agree = 0.0;
		for (std::uint32_t t = 0; t < triangles; ++t) {
			const RayTracingVertexNormals::Positions p{ a_geometry.vertices.front().position, sizeof(SkinVertex) / sizeof(float) };
			const auto f = RayTracingVertexNormalRule::VN_FaceWeighted(RayTracingVertexNormals::At(p, idx[t * 3]), RayTracingVertexNormals::At(p, idx[t * 3 + 1]),
				RayTracingVertexNormals::At(p, idx[t * 3 + 2]));  // (54o E2d) the shared rule's face term (the GPU sum's sign)
			const float g[3] = { f.x, f.y, f.z };
			for (std::uint32_t k = 0; k < 3; ++k) {
				float n[3];
				decode(a_geometry.normals[idx[t * 3 + k]], n);
				agree += static_cast<double>(g[0] * n[0] + g[1] * n[1] + g[2] * n[2]);
			}
		}
		float maxLift = 0.0f;
		for (std::uint32_t e = 0; e < edgeCount; ++e) {
			const float* pa = pos(edges[e * 2]);
			const float* pb = pos(edges[e * 2 + 1]);
			float na[3], nb[3];
			decode(a_geometry.normals[edges[e * 2]], na);
			decode(a_geometry.normals[edges[e * 2 + 1]], nb);
			const float h[3] = { 0.5f * (pb[0] - pa[0]), 0.5f * (pb[1] - pa[1]), 0.5f * (pb[2] - pa[2]) };
			const float da = h[0] * na[0] + h[1] * na[1] + h[2] * na[2];   // (m - pa) . na
			const float db = -(h[0] * nb[0] + h[1] * nb[1] + h[2] * nb[2]);  // (m - pb) . nb
			float lift[3];
			for (int k = 0; k < 3; ++k)
				lift[k] = 0.75f * 0.5f * (-da * na[k] - db * nb[k]);
			maxLift = std::max(maxLift, std::sqrt(lift[0] * lift[0] + lift[1] * lift[1] + lift[2] * lift[2]));
		}
		// The static block (byte offsets from its start): sub-triangle indices, edges, weld groups, group starts, lists.
		auto align = [](std::uint64_t a_v, std::uint64_t a_a) { return (a_v + a_a - 1) & ~(a_a - 1); };
		const std::uint64_t edgeOff = align(sub.size() * 4, 16);
		const std::uint64_t weldOff = align(edgeOff + edges.size() * 4, 16);
		const std::uint64_t groupOff = align(weldOff + weld.size() * 4, 16);
		const std::uint64_t listOff = align(groupOff + starts.size() * 4, 16);
		const std::uint64_t bytes = align(listOff + lists.size() * 4, 256);
		io_shape.tessStaticCpu.assign(bytes / 4, 0u);
		std::copy(sub.begin(), sub.end(), io_shape.tessStaticCpu.begin());
		std::copy(edges.begin(), edges.end(), io_shape.tessStaticCpu.begin() + static_cast<std::ptrdiff_t>(edgeOff / 4));
		std::copy(weld.begin(), weld.end(), io_shape.tessStaticCpu.begin() + static_cast<std::ptrdiff_t>(weldOff / 4));
		std::copy(starts.begin(), starts.end(), io_shape.tessStaticCpu.begin() + static_cast<std::ptrdiff_t>(groupOff / 4));
		std::copy(lists.begin(), lists.end(), io_shape.tessStaticCpu.begin() + static_cast<std::ptrdiff_t>(listOff / 4));
		io_shape.tess = true;
		io_shape.tessLift = maxLift;  // (F2-D) the one place the lift is made: PublishedVersion folds it into the bound
		skinTessLiftMax_ = std::max(skinTessLiftMax_, maxLift);
		io_shape.tessFlip = agree < 0.0;
		io_shape.tessFaceRule = a_geometry.tessRequest == SkinGeometry::kTessRequestFresh;  // (54o E2d) row flag 2
		io_shape.tessVertices = traced;
		io_shape.tessEdges = edgeCount;
		io_shape.tessGroups = groups;
		io_shape.tessEdgeOff = edgeOff;
		io_shape.tessWeldOff = weldOff;
		io_shape.tessGroupOff = groupOff;
		io_shape.tessListOff = listOff;
		io_shape.tessStaticBytes = bytes;
		io_shape.tessOutputBytes = align(static_cast<std::uint64_t>(traced) * 12, 256) + align(static_cast<std::uint64_t>(traced) * 4, 256);
		skinStats_.tessMedianEdgeLast = median;
		skinStats_.tessMaxLiftLast = maxLift;
		static std::uint32_t logged = 0;  // the first ones (a head is re-made only when its character is captured again)
		if (logged++ < 24)
			logger::info("[RayTracing] Characters: Smooth Coarse Heads: a head part of {} vertices / {} triangles (median edge {:.3f} u) traced as {} vertices / {} "
					 "sub-triangles; largest Phong lift at rest {:.3f} u; {:.0f} KB extra (topology + vertices)",
			vertices, triangles, median, traced, triangles * 4, maxLift, static_cast<double>(bytes + io_shape.tessOutputBytes) / 1024.0);
		return true;
	}

	void Backend::BuildFaceNormals(SkinGeometry& io_geometry, SkinShape& io_shape)
	{
		// (54o E2c) Characters: Face Normals Follow Expressions. A face part's normals are the one builder's (CharacterVertexNormals.h, crease
		// rule) from its own positions: made here at creation (the capture made the same ones; a recording made before 54o carries others) and
		// again on every rest update (UpdateSkinRestBody) with the clusters kept here (from the capture positions, so a fold stays the same fold).
		const std::uint32_t vertices = io_geometry.Vertices();
		if (!io_geometry.faceNormals || vertices == 0 || io_geometry.Triangles() == 0 || io_geometry.normals.size() != vertices)
			return;
		namespace VN = RayTracingVertexNormals;
		const VN::Positions p{ io_geometry.vertices.front().position, sizeof(SkinVertex) / sizeof(float) };
		VN::Topology topo = VN::MakeTopology(p, vertices, io_geometry.indices, VN::Rule::Crease);
		const std::uint32_t splits = topo.splits;
		io_shape.faceTopology = std::move(topo);
		io_shape.faceIndices = io_geometry.indices;
		RebuildFaceNormals(io_shape, io_geometry.vertices.data(), io_geometry.normals.data());
		skinStats_.faceNormalSplits += splits;
	}

	double Backend::RebuildFaceNormals(const SkinShape& a_shape, const SkinVertex* a_vertices, std::uint32_t* o_normals)
	{
		// (54o E2c) The one builder (crease rule) on these positions with the shape's clusters.
		LARGE_INTEGER begin;
		QueryPerformanceCounter(&begin);
		namespace VN = RayTracingVertexNormals;
		const std::uint32_t vertices = static_cast<std::uint32_t>(a_shape.faceTopology.cluster.size());
		const std::vector<std::uint32_t> normals = VN::Build(a_shape.faceTopology, VN::Rule::Crease, VN::Positions{ a_vertices->position, sizeof(SkinVertex) / sizeof(float) }, vertices, a_shape.faceIndices);
		std::copy(normals.begin(), normals.end(), o_normals);
		LARGE_INTEGER end;
		QueryPerformanceCounter(&end);
		const double ms = static_cast<double>(end.QuadPart - begin.QuadPart) / QpcPerMs();
		skinStats_.faceNormalMsTotal += ms;
		skinStats_.faceNormalVerticesTotal += vertices;
		++skinStats_.faceNormalRebuildsTotal;
		return ms;
	}

	SkinHandle Backend::CreateSkinShapeBody(std::unique_ptr<SkinGeometry> a_geometry)
	{
		if (!SkinAvailable() || !a_geometry)
			return kInvalidSkin;
		const SkinGeometry& geometry = *a_geometry;
		const std::uint32_t vertices = geometry.Vertices();
		const std::uint32_t triangles = geometry.Triangles();
		const bool opaque = geometry.Opaque();
		auto refuse = [&]() {
			++skinStats_.refused;
			return kInvalidSkin;
		};
		if (vertices == 0 || triangles == 0 || vertices > kSkinMaxVertices || triangles > kSkinMaxTriangles || geometry.indices.size() % 3 != 0 ||
			geometry.boneCount == 0 || geometry.boneCount > kSkinMaxBones)
			return refuse();
		for (const auto index : geometry.indices)
			if (index >= vertices)
				return refuse();
		for (const auto& vertex : geometry.vertices) {
			for (int i = 0; i < 4; ++i) {
				if (vertex.weights[i] != 0.0f && ((vertex.bones >> (8 * i)) & 0xFFu) >= geometry.boneCount)
					return refuse();
				if (!std::isfinite(vertex.weights[i]))
					return refuse();
			}
			if (!std::isfinite(vertex.position[0]) || !std::isfinite(vertex.position[1]) || !std::isfinite(vertex.position[2]))
				return refuse();
		}
		if (!opaque && (!SkinAlphaAvailable() || !PackAlphaCorners(a_geometry->alphaUV, triangles)))  // (47q) packed: 2 entries per triangle
			return refuse();
		// (R3 / R4, spec-r3-r5 sections 1.3 and 2.2) One pass per cut-out shape: the texel density and each triangle's sheet state (front / back pair,
		// duplicate), written into the free top byte of its texcoord record. Read only by records with an alpha mode (the families on); the old arm's
		// shaders mask that byte out. (D2 cost audit) Only once Hair or Clothing has run this session (WantSheetPairing):
		// before that no record reads the byte, so the pass is skipped (the byte stays 0, which the old arm masks out anyway).
		RayTracingSheets::Result sheets;
		if (!opaque && sheetsWanted_.load(std::memory_order_relaxed)) {
			sheets = RayTracingSheets::PairSheets(geometry.vertices, geometry.indices, a_geometry->alphaUV);
			RayTracingSheets::WriteSheetState(a_geometry->alphaUV, sheets.state);
		}
		// (46m) Merge Character Parts: an opaque shape traced inside its character's merged BLAS has none of its own.
		const bool grouped = geometry.grouped && opaque;

		SkinShape shape;
		shape.live = true;
		shape.grouped = grouped;
		shape.keepRest = geometry.keepRest;  // (53k)
		shape.serial = ++skinSerial_;
		shape.weightErr = geometry.weightErr;  // (54r F1) the version entries carry it (PublishedVersion)
		shape.skin = geometry.skin;            // (F2-D) likewise the skin bit
		shape.headSkin = geometry.headSkin;    // (F6-2) and the head skin bit
		shape.vertices = vertices;
		shape.triangles = triangles;
		shape.boneCount = geometry.boneCount;
		shape.uvPerUnit = sheets.uvPerUnit;  // (R3 / R4)
		shape.sheetPaired = sheets.paired;
		shape.sheetDuplicates = sheets.duplicates;
		if (!opaque) {
			// (54e) Hair Density Counted Once: the coincidence samples (DetectHairTwins). Nothing reads them unless that policy is on.
			for (std::uint32_t i = 0; i < kHairTwinSamples; ++i) {
				const std::size_t v = (static_cast<std::size_t>(i) * 2 + 1) * vertices / (kHairTwinSamples * 2);
				std::copy_n(geometry.vertices[v].position, 3, shape.twinSamples.data() + i * 3);
			}
			shape.twinSamplesOk = true;
		} else if (geometry.boneCount > 0) {
			// (R7) the fur rule's body test (UpdateFurGroups): every n-th rest position of an opaque skinned shape
			const std::uint32_t step = std::max<std::uint32_t>(1u, (vertices + kBodyPoints - 1) / kBodyPoints);
			shape.bodyPoints.reserve(static_cast<std::size_t>(vertices / step + 1) * 3);
			for (std::uint32_t v = 0; v < vertices; v += step)
				shape.bodyPoints.insert(shape.bodyPoints.end(), geometry.vertices[v].position, geometry.vertices[v].position + 3);
		}
		shape.restBytes =AlignUp(static_cast<std::uint64_t>(vertices) * kSkinVertexBytes, 256);
		shape.indexBytes = AlignUp(static_cast<std::uint64_t>(triangles) * 3 * sizeof(std::uint32_t), 256);
		shape.outputBytes = AlignUp(static_cast<std::uint64_t>(vertices) * kSkinOutputStride, 256);
		// (53v) Smooth-Surface Ray Start: the vertex normals after the rest vertices and after the skinned positions (4 bytes each).
		shape.normals = geometry.normals.size() == vertices;
		if (shape.normals) {
			const std::uint64_t normalBytes = AlignUp(static_cast<std::uint64_t>(vertices) * sizeof(std::uint32_t), 256);
			shape.restBytes = shape.RestNormalOffset() + normalBytes;
			shape.outputBytes = shape.OutputNormalOffset() + normalBytes;
		}
		// (54o E2b) Faces: Normals Follow Expressions: only when the capture asked (a face part with the switch on); before the Phong copy, whose
		// sign and lift read these normals.
		if (shape.normals && geometry.faceNormals)
			BuildFaceNormals(*a_geometry, shape);
		// (54n E) Smooth Coarse Heads: only when the capture asked (a head / face part with the switch on); otherwise nothing here runs.
		if (geometry.tessRequest) {
			bool fine = false;
			if (!BuildSkinTess(geometry, shape, fine))
				++(fine ? skinStats_.tessFineTotal : skinStats_.tessRefusedTotal);
		}
		if (!grouped) {
			// Sizes up front (the budget is checked before anything is created).
			D3D12_RAYTRACING_GEOMETRY_DESC geometryDesc{};
			geometryDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			geometryDesc.Flags = opaque ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE : kSkinCutoutGeometryFlags;  // (53ax) as the build below
			geometryDesc.Triangles.VertexBuffer.StrideInBytes = kSkinOutputStride;
			geometryDesc.Triangles.VertexCount = shape.TracedVertices();  // (54n E) the tessellated copy when granted
			geometryDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geometryDesc.Triangles.IndexCount = shape.TracedTriangles() * 3;
			geometryDesc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
			inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
			inputs.NumDescs = 1;
			inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			inputs.pGeometryDescs = &geometryDesc;
			D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
			device_->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
			if (info.ResultDataMaxSizeInBytes == 0 || info.ScratchDataSizeInBytes == 0)
				return refuse();
			shape.blasBytes = AlignUp(info.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
			shape.buildScratch = AlignUp(info.ScratchDataSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
			shape.updateScratch = AlignUp(std::max<std::uint64_t>(info.UpdateScratchDataSizeInBytes, 256), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
		}
		if (skinStats_.bytes + shape.Bytes() > kSkinBudgetBytes) {
			++skinStats_.overBudget;
			return kInvalidSkin;
		}
		if (!opaque) {
			shape.uvCount = triangles * 2;  // (47q)
			if (!AllocateAlphaUv(shape.uvCount, shape.uvOffset))
				return refuse();
		}
		// (48g) Capture Materials: the shape's per-triangle texcoords get an attribute range for its life (none: the hits show no material).
		// (53k) Keep Materials When Characters Refresh: a content-only re-capture takes over the live old shape's range (same triangles, same
		// corner texcoords: nothing re-read or uploaded); the old shape, still traced this frame, reads the same range and no longer frees it.
		const SkinHandle inherit = a_geometry->inheritAttr;
		if (materialsEnabled_ && inherit < skins_.size() && skins_[inherit].live && skins_[inherit].attrOwned && skins_[inherit].attrOffset != UINT32_MAX &&
			skins_[inherit].attrCount == triangles && skins_[inherit].triangles == triangles) {
			shape.attrOffset = skins_[inherit].attrOffset;
			shape.attrCount = triangles;
			skins_[inherit].attrOwned = false;
			a_geometry->attributes = {};
			++skinStats_.attrInheritedTotal;
		} else if (materialsEnabled_ && a_geometry->attributes.size() == static_cast<std::size_t>(triangles) * kAttributeWords && AllocateAttributes(triangles, shape.attrOffset))
			shape.attrCount = triangles;
		else {
			shape.attrOffset = UINT32_MAX;
			a_geometry->attributes = {};
		}
		shape.geometry = std::move(a_geometry);

		SkinHandle handle;
		if (!freeSkins_.empty()) {
			handle = freeSkins_.back();
			freeSkins_.pop_back();
		} else {
			handle = static_cast<SkinHandle>(skins_.size());
			skins_.emplace_back();
		}
		skinStats_.bytes += shape.Bytes();
		if (shape.normals)
			skinStats_.normalBytes += 2 * AlignUp(static_cast<std::uint64_t>(vertices) * sizeof(std::uint32_t), 256);  // (53v)
		skinStats_.vertices += vertices;
		skinStats_.triangles += triangles;
		skinStats_.faceNormalShapes += shape.FaceNormals() ? 1u : 0u;  // (54o E2b)
		if (shape.tess) {  // (54n E)
			++skinStats_.tessShapes;
			skinStats_.tessParentTriangles += triangles;
			skinStats_.tessTriangles += shape.TracedTriangles();
			skinStats_.tessVertices += shape.tessVertices;
			skinStats_.tessBytes += shape.tessStaticBytes + shape.tessOutputBytes;
		}
		skins_[handle] = std::move(shape);
		++skinLive_;
		skinStats_.shapes = skinLive_;
		skinUploadQueue_.push_back(handle);
		skinStats_.pending = static_cast<std::uint32_t>(skinUploadQueue_.size());
		return handle;
	}

	void Backend::ReleaseSkinShape(SkinHandle a_shape)
	{
		RecScope rec_(recorder_, RecOp::ReleaseSkinShape, a_shape);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (a_shape >= skins_.size() || !skins_[a_shape].live)
			return;
		auto& shape = skins_[a_shape];
		if (!shape.uploaded) {
			std::erase(skinUploadQueue_, a_shape);
			skinStats_.pending = static_cast<std::uint32_t>(skinUploadQueue_.size());
		}
		if (shape.restQueued)
			std::erase(skinRestQueue_, a_shape);  // (53k)
		// (46g) Pool ranges, back once every submission that may use them completed.
		skinStaticPool_.Free(shape.rest, RetireValue());
		skinStaticPool_.Free(shape.index, RetireValue());
		skinOutputPool_.Free(shape.output, RetireValue());
		skinStaticPool_.Free(shape.tessStatic, RetireValue());  // (54n E) invalid ranges are ignored
		skinOutputPool_.Free(shape.tessOutput, RetireValue());
		if (shape.FaceNormals())  // (54o E2b)
			skinStats_.faceNormalShapes -= std::min<std::uint32_t>(skinStats_.faceNormalShapes, 1);
		if (shape.tess) {
			skinStats_.tessShapes -= std::min<std::uint32_t>(skinStats_.tessShapes, 1);
			skinStats_.tessParentTriangles -= std::min<std::uint64_t>(skinStats_.tessParentTriangles, shape.triangles);
			skinStats_.tessTriangles -= std::min<std::uint64_t>(skinStats_.tessTriangles, shape.TracedTriangles());
			skinStats_.tessVertices -= std::min<std::uint64_t>(skinStats_.tessVertices, shape.tessVertices);
			skinStats_.tessBytes -= std::min<std::uint64_t>(skinStats_.tessBytes, shape.tessStaticBytes + shape.tessOutputBytes);
		}
		asPool_.Free(shape.blas, RetireValue());
		if (shape.uvOffset != UINT32_MAX)
			FreeAlphaUv(shape.uvOffset, shape.uvCount);
		if (shape.attrOffset != UINT32_MAX && shape.attrOwned)
			FreeAttributes(shape.attrOffset, shape.attrCount);  // (48g); (53k) not when its replacement took the range over
		skinStats_.bytes -= std::min(skinStats_.bytes, shape.Bytes());
		if (shape.normals)
			skinStats_.normalBytes -= std::min<std::uint64_t>(skinStats_.normalBytes, 2 * AlignUp(static_cast<std::uint64_t>(shape.vertices) * sizeof(std::uint32_t), 256));  // (53v)
		skinStats_.vertices -= std::min<std::uint64_t>(skinStats_.vertices, shape.vertices);
		skinStats_.triangles -= std::min<std::uint64_t>(skinStats_.triangles, shape.triangles);
		shape = {};
		freeSkins_.push_back(a_shape);
		skinLive_ -= std::min<std::uint32_t>(skinLive_, 1);
		skinStats_.shapes = skinLive_;
	}

	bool Backend::IsSkinShapeReady(SkinHandle a_shape) const
	{
		return a_shape < skins_.size() && skins_[a_shape].live && skins_[a_shape].built;
	}

	std::uint32_t Backend::CreateSkinAlphaInfoBody(SkinHandle a_shape, AlphaTexture a_texture, const AlphaMaterial& a_material)
	{
		if (a_shape >= skins_.size() || !skins_[a_shape].live || skins_[a_shape].uvOffset == UINT32_MAX)
			return kInvalidAlphaInfo;
		const std::uint32_t slot = CreateAlphaInfoAt(skins_[a_shape].uvOffset, skins_[a_shape].triangles, a_texture, a_material);
		if (slot != kInvalidAlphaInfo) {
			std::scoped_lock alphaLock(alphaTexMutex_);
			alphaSource_[slot].skin = a_shape;  // (R3 / R4) its texel density and sheet counts
			alphaSource_[slot].serial = skins_[a_shape].serial;
		}
		return slot;
	}

	bool Backend::UpdateSkinRestBody(SkinHandle a_shape, const float* a_positions, std::uint32_t a_vertexCount)
	{
		// (53k) Character Refresh: Update in Place.
		if (a_shape >= skins_.size() || !a_positions || !skinFault_.empty() || failed_)
			return false;
		auto& shape = skins_[a_shape];
		if (!shape.live || !shape.keepRest || a_vertexCount != shape.vertices)
			return false;
		for (std::uint32_t i = 0; i < a_vertexCount * 3; ++i)
			if (!std::isfinite(a_positions[i]) || std::abs(a_positions[i]) > 1.0e6f)
				return false;
		std::vector<SkinVertex>* target = nullptr;
		if (!shape.uploaded) {
			if (!shape.geometry || shape.geometry->vertices.size() != a_vertexCount)
				return false;
			target = &shape.geometry->vertices;  // the pending upload carries them
		} else {
			if (shape.restCpu.size() != a_vertexCount)
				return false;
			target = &shape.restCpu;
		}
		for (std::uint32_t v = 0; v < a_vertexCount; ++v)
			std::copy_n(a_positions + static_cast<std::size_t>(v) * 3, 3, (*target)[v].position);
		// (54o E2b) Faces: Normals Follow Expressions: the normals from the new positions, uploaded with them (UploadSkinRest). Bounded by the
		// callers' own budgets (Sync Faces Every Frame: kFaceSyncVertexBudget vertices per frame; the refresh: its capture budget).
		if (shape.FaceNormals() && shape.normals) {
			std::vector<std::uint32_t>* normals = shape.uploaded ? &shape.restNormalsCpu : &shape.geometry->normals;
			if (normals->size() == a_vertexCount) {
				faceNormalMsPending_ += RebuildFaceNormals(shape, target->data(), normals->data());
				++faceNormalRebuildsPending_;
				faceNormalVerticesPending_ += a_vertexCount;
			}
		}
		if (shape.twinSamplesOk) {
			for (std::uint32_t i = 0; i < kHairTwinSamples; ++i) {  // (54e) the coincidence samples follow the new rest pose
				const std::size_t v = (static_cast<std::size_t>(i) * 2 + 1) * a_vertexCount / (kHairTwinSamples * 2);
				std::copy_n(a_positions + v * 3, 3, shape.twinSamples.data() + i * 3);
			}
		}
		if (!shape.bodyPoints.empty()) {  // (R7) the body test's points follow the new rest pose
			const std::uint32_t step = std::max<std::uint32_t>(1u, (a_vertexCount + kBodyPoints - 1) / kBodyPoints);
			std::size_t k = 0;
			for (std::uint32_t v = 0; v < a_vertexCount && k + 3 <= shape.bodyPoints.size(); v += step, k += 3)
				std::copy_n(a_positions + static_cast<std::size_t>(v) * 3, 3, shape.bodyPoints.data() + k);
		}
		if (shape.uploaded) {
			++shape.restVersion;
			if (!shape.restQueued) {
				shape.restQueued = true;
				skinRestQueue_.push_back(a_shape);
			}
		}
		return true;
	}

	bool Backend::SkinRestStale(SkinHandle a_shape) const
	{
		return a_shape < skins_.size() && skins_[a_shape].live && skins_[a_shape].restVersion != skins_[a_shape].restSkinned;
	}

	bool Backend::SkinRestKept(SkinHandle a_shape) const
	{
		return a_shape < skins_.size() && skins_[a_shape].live && skins_[a_shape].keepRest;
	}

	Backend::HeldRest Backend::SkinHeldRest(SkinHandle a_shape) const
	{
		HeldRest held;
		if (!SkinRestKept(a_shape))
			return held;
		const auto& shape = skins_[a_shape];
		const auto* vertices = shape.uploaded ? &shape.restCpu : (shape.geometry ? &shape.geometry->vertices : nullptr);
		const auto* normals = shape.uploaded ? &shape.restNormalsCpu : (shape.geometry ? &shape.geometry->normals : nullptr);
		if (!vertices || vertices->size() != shape.vertices)
			return held;
		held.vertices = vertices;
		held.normals = shape.normals && normals && normals->size() == shape.vertices ? normals : nullptr;
		held.refreshes = shape.restVersion;
		return held;
	}

	void Backend::UploadSkinRest(ID3D12GraphicsCommandList4* a_list)
	{
		// (53k) Update in Place: the queued shapes' rest vertices into their own rest ranges (the pools' blocks to copy dest and back, as the
		// first upload). Read by this frame's skinning, which follows in the same list. Within kSkinRestBytesPerFrame (the rest waits).
		skinStats_.restUploadsLastFrame = 0;
		skinStats_.faceNormalRebuildsLastFrame = std::exchange(faceNormalRebuildsPending_, 0u);  // (54o E2b)
		skinStats_.faceNormalVerticesLastFrame = std::exchange(faceNormalVerticesPending_, 0u);
		skinStats_.faceNormalMsLastFrame = std::exchange(faceNormalMsPending_, 0.0);
		if (skinRestQueue_.empty())
			return;
		struct Pending
		{
			SkinHandle handle;
			ArenaAlloc upload;
			std::uint64_t normalBytes = 0;  // (54o E2b) a followed face: its normals after the vertices in the upload
		};
		std::vector<Pending> batch;
		std::uint64_t bytes = 0;
		std::size_t taken = 0;
		for (; taken < skinRestQueue_.size(); ++taken) {
			const SkinHandle handle = skinRestQueue_[taken];
			if (handle >= skins_.size() || !skins_[handle].live || !skins_[handle].uploaded || skins_[handle].restCpu.empty()) {
				if (handle < skins_.size())
					skins_[handle].restQueued = false;
				continue;
			}
			auto& shape = skins_[handle];
			const std::uint64_t vertexBytes = shape.restCpu.size() * sizeof(SkinVertex);
			const std::uint64_t normalBytes = shape.FaceNormals() && shape.normals && shape.restNormalsCpu.size() == shape.restCpu.size() ? shape.restNormalsCpu.size() * sizeof(std::uint32_t) : 0;
			const std::uint64_t size = vertexBytes + normalBytes;
			if (!batch.empty() && bytes + size > kSkinRestBytesPerFrame)
				break;
			Pending entry{ handle, {}, normalBytes };
			if (!uploadPool_.Allocate(size, entry.upload)) {
				++stats_.pools.allocFailsLastFrame;
				break;  // next frame (the shape keeps being skinned with its old rest positions meanwhile: stale, so never reused)
			}
			std::memcpy(uploadPool_.Mapped(entry.upload), shape.restCpu.data(), vertexBytes);
			if (normalBytes)
				std::memcpy(uploadPool_.Mapped(entry.upload) + vertexBytes, shape.restNormalsCpu.data(), normalBytes);
			bytes += size;
			batch.push_back(entry);
		}
		skinRestQueue_.erase(skinRestQueue_.begin(), skinRestQueue_.begin() + static_cast<std::ptrdiff_t>(taken));  // the rest stay queued
		if (batch.empty())
			return;
		std::vector<std::uint32_t> blocks;
		for (const auto& entry : batch)
			blocks.push_back(skins_[entry.handle].rest.block);
		std::sort(blocks.begin(), blocks.end());
		blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
		TransitionBlocks(a_list, skinStaticPool_, blocks, D3D12_RESOURCE_STATE_COPY_DEST);
		for (const auto& entry : batch) {
			auto& shape = skins_[entry.handle];
			a_list->CopyBufferRegion(skinStaticPool_.Resource(shape.rest), shape.rest.offset, uploadPool_.Resource(entry.upload), entry.upload.offset,
				shape.restCpu.size() * sizeof(SkinVertex));
			if (entry.normalBytes)  // (54o E2b) the rebuilt normals into the rest range's normals (RestNormalOffset)
				a_list->CopyBufferRegion(skinStaticPool_.Resource(shape.rest), shape.rest.offset + shape.RestNormalOffset(), uploadPool_.Resource(entry.upload),
					entry.upload.offset + shape.restCpu.size() * sizeof(SkinVertex), entry.normalBytes);
		}
		TransitionBlocks(a_list, skinStaticPool_, blocks, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		skinRecorded_ = true;
		for (const auto& entry : batch) {
			auto& shape = skins_[entry.handle];
			uploadPool_.Free(entry.upload, RetireValue());
			shape.restApplied = shape.restVersion;
			shape.restQueued = false;
			++skinStats_.restUploadsLastFrame;
			++skinStats_.restUploadsTotal;
		}
	}

	void Backend::ReleaseSkinResources()
	{
		RecScope rec_(recorder_, RecOp::ReleaseSkinResources);  // (54c) the pair recorder (BackendRecord.h; nothing without one)
		if (!SkinIdle())
			return;
		ReleaseSkinGroups();  // (46m)
		bool any = false;
		if (skinScratch_) {
			Retire(skinScratch_, skinScratchBytes_, &skinStats_.scratchBytes);
			skinScratch_.Reset();
			skinScratchBytes_ = 0;
			any = true;
		}
		for (auto& context : contexts_) {
			// (S1.4a C4) The merged skinning's tables go the same way.
			auto retireTable = [&](ComPtr<ID3D12Resource>& io_buffer, void*& io_mapped, std::uint64_t& io_capacity) {
				if (!io_buffer)
					return;
				if (io_mapped)
					io_buffer->Unmap(0, nullptr);
				Retire(io_buffer, io_capacity, &skinStats_.boneBytes);
				io_buffer.Reset();
				io_mapped = nullptr;
				io_capacity = 0;
				any = true;
			};
			retireTable(context.skinTable, context.skinTableMapped, context.skinTableCapacity);
			retireTable(context.surfaceTable, context.surfaceTableMapped, context.surfaceTableCapacity);
			retireTable(context.tessTable, context.tessTableMapped, context.tessTableCapacity);  // (54n E)
			if (!context.boneBuffer)
				continue;
			if (context.boneMapped)
				context.boneBuffer->Unmap(0, nullptr);
			// The context may still be in flight: the buffer goes with its fence.
			Retire(context.boneBuffer, context.boneCapacity, &skinStats_.boneBytes);
			context.boneBuffer.Reset();
			context.boneMapped = nullptr;
			context.boneCapacity = 0;
			any = true;
		}
		skinUploadQueue_.clear();
		skinRestQueue_.clear();  // (53k)
		skinStats_.pending = 0;
		if (any)
			logger::info("[RayTracing] Characters: buffers released");
	}

	void Backend::UploadSkinShapes(ID3D12GraphicsCommandList4* a_list, float a_cpuMs)
	{
		if (skinUploadQueue_.empty())
			return;
		RecordAttributeGrowth(a_list);  // (48g) a grown attribute buffer takes over before any attribute upload into it
		// (46g) Each shape takes four pool ranges (rest + index, skinned vertices, BLAS) and one upload range: no
		// resource creation on the render thread (four committed resources per shape were the 40-125 ms frames after
		// a transition, with the old "at least one shape" rule). A CPU budget bounds the copies; a shape whose ranges
		// do not fit waits at the front of the queue for the pools' next block.
		LARGE_INTEGER frequency, start;
		QueryPerformanceFrequency(&frequency);
		QueryPerformanceCounter(&start);
		const auto deadline = start.QuadPart + static_cast<std::int64_t>(static_cast<double>(frequency.QuadPart) * a_cpuMs / 1000.0);
		struct Pending
		{
			SkinHandle handle;
			ArenaAlloc upload;
			std::uint64_t indexOffset, uvOffset, attrOffset;  // inside the upload range ((48g) attributes)
			std::uint64_t tessOffset = 0;  // (54n E) the tessellated topology
		};
		std::vector<Pending> batch;
		std::uint32_t batchVertices = 0;
		while (!skinUploadQueue_.empty() && batch.size() < kSkinUploadsPerFrame && (batch.empty() || batchVertices < kSkinUploadVerticesPerFrame)) {
			if (!batch.empty()) {
				LARGE_INTEGER now;
				QueryPerformanceCounter(&now);
				if (now.QuadPart > deadline)
					break;
			}
			const SkinHandle handle = skinUploadQueue_.front();
			if (handle >= skins_.size() || !skins_[handle].live || skins_[handle].uploaded || !skins_[handle].geometry) {
				skinUploadQueue_.pop_front();
				continue;
			}
			auto& shape = skins_[handle];
			const auto& geometry = *shape.geometry;
			Pending entry{ handle, {}, 0, 0, 0 };
			// (53v) The rest range: the vertices, then (with normals) the vertex normals from RestNormalOffset.
			const std::uint64_t restCopy = shape.normals ? shape.RestNormalOffset() + geometry.normals.size() * sizeof(std::uint32_t) : geometry.vertices.size() * sizeof(SkinVertex);
			entry.indexOffset = AlignUp(restCopy, 256);
			std::uint64_t uploadBytes = entry.indexOffset + geometry.indices.size() * sizeof(std::uint32_t);
			if (!geometry.Opaque()) {
				entry.uvOffset = AlignUp(uploadBytes, 256);
				uploadBytes = entry.uvOffset + geometry.alphaUV.size() * sizeof(std::uint32_t);
			}
			if (shape.attrOffset != UINT32_MAX && !geometry.attributes.empty()) {
				entry.attrOffset = AlignUp(uploadBytes, 256);  // (48g)
				uploadBytes = entry.attrOffset + geometry.attributes.size() * sizeof(std::uint32_t);
			}
			if (shape.tess) {
				entry.tessOffset = AlignUp(uploadBytes, 256);  // (54n E)
				uploadBytes = entry.tessOffset + shape.tessStaticBytes;
			}
			ArenaAlloc rest, index, output, blas;
			ArenaAlloc tessStatic, tessOutput;  // (54n E)
			// (46m) A merged shape has no BLAS of its own (its character's merged BLAS holds it).
			const bool ok = skinStaticPool_.Allocate(shape.restBytes, rest) && skinStaticPool_.Allocate(shape.indexBytes, index) &&
			                skinOutputPool_.Allocate(shape.outputBytes, output) && (shape.grouped || asPool_.Allocate(shape.blasBytes, blas)) &&
			                (!shape.tess || (skinStaticPool_.Allocate(shape.tessStaticBytes, tessStatic) && skinOutputPool_.Allocate(shape.tessOutputBytes, tessOutput))) &&
			                uploadPool_.Allocate(uploadBytes, entry.upload);
			if (!ok) {
				// Nothing recorded with them: back at once.
				skinStaticPool_.Free(rest, 0);
				skinStaticPool_.Free(index, 0);
				skinOutputPool_.Free(output, 0);
				skinStaticPool_.Free(tessStatic, 0);
				skinOutputPool_.Free(tessOutput, 0);
				asPool_.Free(blas, 0);
				uploadPool_.Free(entry.upload, 0);
				++stats_.pools.allocFailsLastFrame;
				for (auto* pool : { &skinStaticPool_, &skinOutputPool_, &asPool_, &uploadPool_ }) {
					if (pool->failed) {
						SetSkinFault(std::format("could not grow the {} pool for a skinned shape ({} vertices, {} triangles, {:.1f} MB)", pool->label,
							shape.vertices, shape.triangles, static_cast<double>(shape.Bytes()) / (1024.0 * 1024.0)));
						break;
					}
				}
				break;
			}
			std::byte* mapped = uploadPool_.Mapped(entry.upload);
			std::memcpy(mapped, geometry.vertices.data(), geometry.vertices.size() * sizeof(SkinVertex));
			if (shape.normals)
				std::memcpy(mapped + shape.RestNormalOffset(), geometry.normals.data(), geometry.normals.size() * sizeof(std::uint32_t));  // (53v)
			std::memcpy(mapped + entry.indexOffset, geometry.indices.data(), geometry.indices.size() * sizeof(std::uint32_t));
			if (!geometry.Opaque())
				std::memcpy(mapped + entry.uvOffset, geometry.alphaUV.data(), geometry.alphaUV.size() * sizeof(std::uint32_t));
			if (shape.attrOffset != UINT32_MAX && !geometry.attributes.empty())
				std::memcpy(mapped + entry.attrOffset, geometry.attributes.data(), geometry.attributes.size() * sizeof(std::uint32_t));  // (48g)
			if (shape.tess)
				std::memcpy(mapped + entry.tessOffset, shape.tessStaticCpu.data(), shape.tessStaticBytes);  // (54n E)
			shape.rest = rest;
			shape.tessStatic = tessStatic;
			shape.tessOutput = tessOutput;
			shape.index = index;
			shape.output = output;
			shape.blas = blas;
			skinUploadQueue_.pop_front();
			batchVertices += geometry.Vertices();
			batch.push_back(entry);
		}
		skinStats_.pending = static_cast<std::uint32_t>(skinUploadQueue_.size());
		if (batch.empty())
			return;

		// The copies: every touched vertex-pool block to copy dest, the copies, back to shader resource.
		std::vector<std::uint32_t> blocks;
		for (const auto& entry : batch) {
			blocks.push_back(skins_[entry.handle].rest.block);
			blocks.push_back(skins_[entry.handle].index.block);
			if (skins_[entry.handle].tess)
				blocks.push_back(skins_[entry.handle].tessStatic.block);  // (54n E)
		}
		std::sort(blocks.begin(), blocks.end());
		blocks.erase(std::unique(blocks.begin(), blocks.end()), blocks.end());
		TransitionBlocks(a_list, skinStaticPool_, blocks, D3D12_RESOURCE_STATE_COPY_DEST);
		bool anyUv = false;
		for (const auto& entry : batch) {
			auto& shape = skins_[entry.handle];
			const auto& geometry = *shape.geometry;
			ID3D12Resource* upload = uploadPool_.Resource(entry.upload);
			a_list->CopyBufferRegion(skinStaticPool_.Resource(shape.rest), shape.rest.offset, upload, entry.upload.offset,
				shape.normals ? shape.RestNormalOffset() + geometry.normals.size() * sizeof(std::uint32_t) : geometry.vertices.size() * sizeof(SkinVertex));  // (53v) + the normals
			a_list->CopyBufferRegion(skinStaticPool_.Resource(shape.index), shape.index.offset, upload, entry.upload.offset + entry.indexOffset,
				geometry.indices.size() * sizeof(std::uint32_t));
			if (shape.tess)
				a_list->CopyBufferRegion(skinStaticPool_.Resource(shape.tessStatic), shape.tessStatic.offset, upload, entry.upload.offset + entry.tessOffset, shape.tessStaticBytes);  // (54n E)
			anyUv = anyUv || (!geometry.Opaque() && shape.uvOffset != UINT32_MAX);
		}
		TransitionBlocks(a_list, skinStaticPool_, blocks, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		if (anyUv && alphaUv_) {
			auto toCopy = SkinTransition(alphaUv_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
			a_list->ResourceBarrier(1, &toCopy);
			for (const auto& entry : batch) {
				const auto& shape = skins_[entry.handle];
				if (shape.geometry->Opaque() || shape.uvOffset == UINT32_MAX)
					continue;
				a_list->CopyBufferRegion(alphaUv_.Get(), static_cast<std::uint64_t>(shape.uvOffset) * 8, uploadPool_.Resource(entry.upload),
					entry.upload.offset + entry.uvOffset, static_cast<std::uint64_t>(shape.uvCount) * 8);
			}
			auto back = SkinTransition(alphaUv_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			a_list->ResourceBarrier(1, &back);
		}
		// (48g) Capture Materials: the shapes' attributes into their ranges (inside this upload's budget, like the alpha texcoords).
		if (attr_) {
			bool anyAttr = false;
			for (const auto& entry : batch)
				anyAttr = anyAttr || (skins_[entry.handle].attrOffset != UINT32_MAX && !skins_[entry.handle].geometry->attributes.empty());
			if (anyAttr) {
				auto toCopy = SkinTransition(attr_.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
				a_list->ResourceBarrier(1, &toCopy);
				for (const auto& entry : batch) {
					const auto& shape = skins_[entry.handle];
					if (shape.attrOffset == UINT32_MAX || shape.geometry->attributes.empty())
						continue;
					a_list->CopyBufferRegion(attr_.Get(), static_cast<std::uint64_t>(shape.attrOffset) * 16, uploadPool_.Resource(entry.upload),
						entry.upload.offset + entry.attrOffset, static_cast<std::uint64_t>(shape.attrCount) * 16);
				}
				auto back = SkinTransition(attr_.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
				a_list->ResourceBarrier(1, &back);
			}
		}
		skinRecorded_ = true;
		for (const auto& entry : batch) {
			auto& shape = skins_[entry.handle];
			uploadPool_.Free(entry.upload, RetireValue());  // read by this submission only
			shape.uploaded = true;
			if (shape.keepRest) {
				shape.restCpu = std::move(shape.geometry->vertices);  // (53k) Update in Place re-uploads them with new positions
				if (shape.normals)
					shape.restNormalsCpu = std::move(shape.geometry->normals);  // (54k) SkinHeldRest
			}
			shape.geometry.reset();
			shape.tessStaticCpu = {};  // (54n E) on the GPU now
			++skinUploadsTotal_;
		}
	}

	void Backend::ReleaseSkinGroup(SkinGroup& a_group)
	{
		// (46m) The merged BLAS may still be read by a submission in flight: back to the pool behind the fence.
		if (a_group.blas.Valid()) {
			asPool_.Free(a_group.blas, RetireValue());
			skinStats_.bytes -= std::min(skinStats_.bytes, a_group.blasBytes);
		}
		a_group.blas = {};
		a_group.blasBytes = 0;
		a_group.serials.clear();
		a_group.built = false;
		a_group.refits = 0;
	}

	void Backend::ReleaseSkinGroups()
	{
		for (auto& group : skinGroups_)
			ReleaseSkinGroup(group);
		skinGroups_.clear();
		skinGroupFrame_.clear();
	}

	void Backend::NoteSkinWork(std::uint64_t a_uploadsBefore)
	{
		// (46p) RecordSkinning just ran: its per-frame counts are this submission's.
		recWork_.skinUploads += static_cast<std::uint32_t>(skinUploadsTotal_ - std::min(skinUploadsTotal_, a_uploadsBefore));
		recWork_.skinBuilds += skinStats_.buildsLastFrame;
		recWork_.skinRefits += skinStats_.refitsLastFrame;
		recWork_.groupBuilds += skinStats_.groupBuildsLastFrame;
		recWork_.groupRefits += skinStats_.groupRefitsLastFrame;
		recWork_.skinDispatches += skinStats_.dispatchesLastFrame;
		recWork_.skinVertices += skinStats_.verticesLastFrame;
	}

	void Backend::RecordSkinTess(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, const std::vector<SkinHandle>& a_shapes)
	{
		// (54n E) Smooth Coarse Heads (SkinTessCS.hlsl): one row per tessellated shape skinned this frame, the edge-point pass, a UAV barrier, the
		// normals pass. Every skinned-output block is UAV here (RecordSkinning), so the skinned positions / normals are read through the UAVs. A
		// frame that cannot record it leaves the traced copy as it was (last frame's pose): the BLAS is still refit from it (never undefined data).
		if (!SkinTessAvailable())
			return;
		std::uint32_t groups = 0;
		for (const SkinHandle h : a_shapes)
			groups += (skins_[h].tessVertices + kSkinGroupSize - 1) / kSkinGroupSize;
		if (groups == 0)
			return;
		const std::uint64_t rowsOffset = AlignUp(static_cast<std::uint64_t>(groups) * 4, 256);
		const std::uint64_t tableBytes = rowsOffset + a_shapes.size() * 64;
		D3D12_GPU_DESCRIPTOR_HANDLE table{};
		std::string reason;
		if (!WriteSkinMergedDescriptors(a_context, SkinMergedRange::Skinning, table, reason) ||
			!EnsureSkinTable(a_context.tessTable, a_context.tessTableMapped, a_context.tessTableCapacity, tableBytes, L"CS RayTracing smooth heads table"))
			return;
		auto* groupRows = static_cast<std::uint32_t*>(a_context.tessTableMapped);
		auto* rows = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(a_context.tessTableMapped) + rowsOffset);
		std::uint32_t firstGroup = 0;
		for (std::uint32_t row = 0; row < a_shapes.size(); ++row) {
			const auto& shape = skins_[a_shapes[row]];
			const std::uint32_t shapeGroups = (shape.tessVertices + kSkinGroupSize - 1) / kSkinGroupSize;
			const auto at = [&](std::uint64_t a_rel) { return static_cast<std::uint32_t>(shape.tessStatic.offset + a_rel); };
			const std::uint32_t r[16] = { shape.tessVertices, shape.vertices, shape.triangles, (shape.tessFlip ? 1u : 0u) | (shape.tessFaceRule ? 2u : 0u), shape.output.block,
				static_cast<std::uint32_t>(shape.output.offset), shape.tessOutput.block, static_cast<std::uint32_t>(shape.tessOutput.offset), shape.tessStatic.block,
				at(shape.tessEdgeOff), at(shape.tessWeldOff), at(shape.tessGroupOff), at(shape.tessListOff), at(0), firstGroup, 0u };
			std::memcpy(rows + static_cast<std::size_t>(row) * 16, r, sizeof(r));
			for (std::uint32_t g = 0; g < shapeGroups; ++g)
				groupRows[firstGroup + g] = row;
			firstGroup += shapeGroups;
			skinStats_.tessVerticesLastFrame += shape.tessVertices;
		}
		const std::size_t index = static_cast<std::size_t>(&a_context - contexts_.data());
		TsBegin(a_list, index, Schedule::TsLayout::Pair::kTess);
		D3D12_RESOURCE_BARRIER uav{};
		uav.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;  // every UAV (the skinned-output blocks)
		a_list->ResourceBarrier(1, &uav);  // the skinning's writes before the edge points read them
		ID3D12DescriptorHeap* heaps[] = { descriptorHeap_.Get() };
		a_list->SetDescriptorHeaps(1, heaps);
		a_list->SetComputeRootSignature(skinMergedRootSignature_.Get());
		a_list->SetComputeRootShaderResourceView(1, a_context.tessTable->GetGPUVirtualAddress());  // t1 unused here
		a_list->SetComputeRootShaderResourceView(2, a_context.tessTable->GetGPUVirtualAddress());
		a_list->SetComputeRootDescriptorTable(3, table);
		for (ID3D12PipelineState* pipeline : { skinTessPipeline_.Get(), skinTessNormalsPipeline_.Get() }) {
			a_list->SetPipelineState(pipeline);
			for (std::uint32_t base = 0; base < groups; base += kSkinMergedMaxGroups) {
				const std::uint32_t constants[4] = { base, 0u, static_cast<std::uint32_t>(rowsOffset), 0u };
				a_list->SetComputeRoot32BitConstants(0, 4, constants, 0);
				a_list->Dispatch(std::min(groups - base, kSkinMergedMaxGroups), 1, 1);
				++skinStats_.tessDispatchesLastFrame;
			}
			a_list->ResourceBarrier(1, &uav);  // the edge points before the normals read them; the normals before the builds
		}
		TsEnd(a_list, index, Schedule::TsLayout::Pair::kTess);
		skinStats_.tessShapesLastFrame = static_cast<std::uint32_t>(a_shapes.size());
	}

	void Backend::RecordSkinning(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, const FrameInput& a_input,
		std::vector<std::uint8_t>& o_ready)
	{
		skinStats_.refitsLastFrame = skinStats_.buildsLastFrame = skinStats_.notReadyLastFrame = skinStats_.reusedLastFrame = 0;
		skinStats_.verticesLastFrame = 0;
		skinStats_.groupsLastFrame = skinStats_.groupBuildsLastFrame = skinStats_.groupRefitsLastFrame = skinStats_.groupKeptLastFrame = 0;
		skinStats_.groupShapesLastFrame = skinStats_.dispatchesLastFrame = skinStats_.mergedDispatchesLastFrame = 0;
		skinStats_.groupChangeBuildsLastFrame = skinStats_.supersededLastFrame = 0;  // (53k)
		skinGroupFrame_.clear();
		// (U1-1) This frame's producer frame (every draw carries it) and whether the draws' versions are a recording's assumption.
		skinGroupVersions_.clear();
		skinDrawVersions_.clear();
		skinFrame_ = a_input.skinDraws && !a_input.skinDraws->empty() ? a_input.skinDraws->front().frame : 0u;
		skinVersionsAssumed_ = a_input.skinVersionsAssumed;
		// (54r F1) The largest weight term of this frame's drawn shapes: the stand-in of a held merged BLAS's geometry without its shape (ruling 5).
		skinWeightErrFrameMax_ = 0.0f;
		skinStats_.versionWeightAssumedLastFrame = 0;
		if (a_input.skinDraws)
			for (const auto& draw : *a_input.skinDraws)
				if (draw.shape < skins_.size() && skins_[draw.shape].live)
					skinWeightErrFrameMax_ = std::max(skinWeightErrFrameMax_, skins_[draw.shape].weightErr);
		if (skinVersionsAssumed_ && !skinVersionsAssumedLogged_) {
			skinVersionsAssumedLogged_ = true;
			logger::info("[RayTracing] Characters: deformation versions ASSUMED: this recording predates them. Every skinned draw is taken as posed and morphed "
						 "in its own frame; a reused draw is taken as holding a STILL pose (the one last skinned, displacement bound 0): exact for a paused "
						 "game, off by the bone-noise tolerance otherwise, and wrong for an off-frame or culled reuse, which such a recording cannot tell.");
		}
		UploadSkinShapes(a_list, a_input.skinUploadCpuMs > 0.0f ? a_input.skinUploadCpuMs : kPlaySkinUploadCpuMs);
		if (skinFault_.empty() && !failed_)
			UploadSkinRest(a_list);  // (53k) Update in Place: before the skinning that reads the new rest positions
		if (!skinFault_.empty() || failed_) {
			if (!skinGroups_.empty())
				ReleaseSkinGroups();
			return;
		}
		budget_.groupsDeferred = 0;  // (46q)
		budget_.groupsKept = 0;
		if (!a_input.skinDraws || a_input.skinDraws->empty()) {
			if (!skinGroups_.empty())
				ReleaseUnseenSkinGroups();  // (46m) no character drawn: no merged BLAS kept; (46q) with the budget on, after a grace period
			return;
		}
		const auto& draws = *a_input.skinDraws;
		// (45l) Draws that reuse last frame's skinned BLAS (other actors on their off frame, Characters
		// "reduced"): nothing to record, traced as built. (46m) A merged shape's still pose: its skinned vertices
		// are kept (its merged BLAS is ready once the group is, below).
		std::size_t reused = 0;
		for (std::size_t d = 0; d < draws.size(); ++d) {
			const auto& draw = draws[d];
			if (!draw.reuse)
				continue;
			const bool valid = draw.shape < skins_.size() && skins_[draw.shape].live && skins_[draw.shape].uploaded;
			const bool usable = valid && (skins_[draw.shape].grouped ? (draw.group != 0 && skins_[draw.shape].skinned) : skins_[draw.shape].built);
			if (usable) {
				if (!skins_[draw.shape].grouped)
					o_ready[d] = 1;
				++reused;
			} else {
				++skinStats_.notReadyLastFrame;
			}
		}
		skinStats_.reusedLastFrame = static_cast<std::uint32_t>(reused);
		const std::uint64_t boneFloats = a_input.skinBones ? a_input.skinBones->size() : 0;
		const bool bonesOk = boneFloats != 0 && boneFloats <= kSkinMaxBoneFloats && boneFloats % 12 == 0;
		const std::uint64_t submission = fenceValue_ + 1;  // this frame's done value: unique per recorded frame

		struct Op
		{
			std::size_t draw;
			bool build;
			std::uint64_t scratchOffset;
		};
		std::vector<Op> ops;                    // shapes with a BLAS of their own: skinned, then built / refit
		std::vector<std::size_t> groupSkins;    // (46m) merged shapes skinned this frame (their group's BLAS is built / refit below)
		ops.reserve(draws.size());
		groupSkins.reserve(draws.size());
		std::uint32_t builds = 0, rebuilds = 0;
		std::uint64_t scratchTotal = 0;
		for (std::size_t d = 0; d < draws.size(); ++d) {
			const auto& draw = draws[d];
			if (draw.reuse)
				continue;
			if (!bonesOk || draw.shape >= skins_.size() || !skins_[draw.shape].live || !skins_[draw.shape].uploaded) {
				++skinStats_.notReadyLastFrame;
				continue;
			}
			auto& shape = skins_[draw.shape];
			if (shape.lastSubmission == submission)
				continue;  // the same shape twice: skinned once
			if ((static_cast<std::uint64_t>(draw.boneOffset) + shape.boneCount) * 12 > boneFloats) {
				++skinStats_.notReadyLastFrame;
				continue;
			}
			if (shape.grouped) {
				// (46m) Only traced inside its character's merged BLAS.
				if (draw.group == 0) {
					++skinStats_.notReadyLastFrame;
					continue;
				}
				groupSkins.push_back(d);
				shape.lastSubmission = submission;
				continue;
			}
			bool build = !shape.built;
			if (build) {
				if (builds >= kSkinBuildsPerFrame) {
					++skinStats_.notReadyLastFrame;
					continue;
				}
				++builds;
			} else if (shape.refits >= kSkinRebuildFrames && rebuilds < kSkinRebuildsPerFrame) {
				build = true;
				++rebuilds;
			}
			ops.push_back(Op{ d, build, scratchTotal });
			scratchTotal += AlignUp(build ? shape.buildScratch : shape.updateScratch, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
			shape.lastSubmission = submission;
		}

		// (46m) Merged BLASes. Members: the group's uploaded shapes skinned now, or before with a still pose (their skinned
		// vertices are this frame's). Built when the member list changed (by shape serial: handles are reused), refit in place
		// when a member was skinned now, kept as it is otherwise. A member list of another origin than the group's first
		// member (cannot happen: Characters rebases) is left out.
		struct GroupOp
		{
			std::size_t group;
			bool build, update;
			std::uint64_t scratchOffset;
			std::size_t firstMember, memberCount;
			bool held;             // (50p) F1: the last built BLAS kept (firstMember / memberCount: the members it holds; may be 0)
			std::size_t leadDraw;  // (50p) the draw whose origin the instance takes (the group's first member)
		};
		std::vector<GroupOp> groupOps;
		// (46q) Builds budgeted by GPU time: merged builds this frame and the triangles the whole budget allows.
		std::uint32_t groupBuildsNow = 0;
		const double groupPerTri = msPerTriEma_ > 0.0 ? msPerTriEma_ : 8.0e-6;
		const std::uint64_t groupTriBudget = static_cast<std::uint64_t>(std::max(16384.0, static_cast<double>(kBudgetGpuMs) / groupPerTri));
		for (auto& group : skinGroups_)
			group.seen = false;
		skinGroupDraws_.clear();
		skinGroupMembers_.clear();
		for (std::size_t d = 0; d < draws.size(); ++d)
			if (draws[d].group != 0)
				skinGroupDraws_.emplace_back(draws[d].group, static_cast<std::uint32_t>(d));
		std::sort(skinGroupDraws_.begin(), skinGroupDraws_.end());
		auto groupGeometry = [&](const SkinShape& a_shape) {
			D3D12_RAYTRACING_GEOMETRY_DESC desc{};
			desc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			desc.Flags = D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
			desc.Triangles.VertexBuffer.StartAddress = skinOutputPool_.Address(a_shape.TracedOutput());  // (54n E) the tessellated copy when granted
			desc.Triangles.VertexBuffer.StrideInBytes = kSkinOutputStride;
			desc.Triangles.VertexCount = a_shape.TracedVertices();
			desc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			desc.Triangles.IndexBuffer = skinStaticPool_.Address(a_shape.TracedIndex());
			desc.Triangles.IndexCount = a_shape.TracedTriangles() * 3;
			desc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
			return desc;
		};
		// (50p) Two steps: every group's member list first (GroupPlan), then the build decisions -- in key order as before, or with
		// "Characters: Keep Shadows While Rebuilding" (skinKeep_) changed member lists first (F2). A dropped group's members stay in
		// skinGroupMembers_ unreferenced (50o shrank the list; the ranges in use are the same).
		struct GroupPlan
		{
			std::size_t group, first, count;
			bool anySkinned, same;
		};
		std::vector<GroupPlan> plans;
		++skinRecordFrame_;
		const std::uint64_t recordFrame = skinRecordFrame_;
		for (std::size_t i = 0; i < skinGroupDraws_.size();) {
			const std::uint32_t key = skinGroupDraws_[i].first;
			std::size_t end = i;
			while (end < skinGroupDraws_.size() && skinGroupDraws_[end].first == key)
				++end;
			std::size_t g = 0;
			while (g < skinGroups_.size() && skinGroups_[g].key != key)
				++g;
			if (g == skinGroups_.size()) {
				skinGroups_.emplace_back();
				skinGroups_.back().key = key;
			}
			skinGroups_[g].seen = true;
			skinGroups_[g].miss = SkinGroupMiss::None;
			skinGroups_[g].missTris = 0;
			const std::size_t first = skinGroupMembers_.size();
			const SkinDraw* lead = nullptr;
			bool anySkinned = false;
			for (std::size_t k = i; k < end; ++k) {
				const std::uint32_t d = skinGroupDraws_[k].second;
				const auto& draw = draws[d];
				if (draw.shape >= skins_.size())
					continue;
				const auto& shape = skins_[draw.shape];
				if (!shape.live || !shape.uploaded || !shape.grouped)
					continue;
				const bool skinnedNow = !draw.reuse && shape.lastSubmission == submission;
				if (!skinnedNow && !(draw.reuse && shape.skinned))
					continue;  // counted above (not ready)
				// (53k) Character Refresh: a retiring shape whose replacement is uploaded and skinned now (a member of this frame's list) leaves
				// the list now: the change costs one merged build, not a second one when the old shape is released.
				if (draw.supersededBy < skins_.size() && skins_[draw.supersededBy].live && skins_[draw.supersededBy].uploaded && skins_[draw.supersededBy].grouped &&
					skins_[draw.supersededBy].lastSubmission == submission) {
					++skinStats_.supersededLastFrame;
					continue;
				}
				if (std::find_if(skinGroupMembers_.begin() + first, skinGroupMembers_.end(), [&](std::uint32_t a_member) { return draws[a_member].shape == draw.shape; }) !=
					skinGroupMembers_.end())
					continue;  // the same shape twice: one geometry
				if (lead && (draw.x != lead->x || draw.y != lead->y || draw.z != lead->z)) {
					++skinStats_.notReadyLastFrame;
					continue;
				}
				if (!lead)
					lead = &draw;
				anySkinned = anySkinned || skinnedNow;
				skinGroupMembers_.push_back(d);
			}
			i = end;
			const std::size_t count = skinGroupMembers_.size() - first;
			if (count == 0) {
				skinGroups_[g].miss = SkinGroupMiss::NotUploaded;  // (50p) D1
				continue;
			}
			// By serial: a member that only moved in the character's list (equip changes the order) keeps the BLAS.
			std::sort(skinGroupMembers_.begin() + static_cast<std::ptrdiff_t>(first), skinGroupMembers_.end(),
				[&](std::uint32_t a_lhs, std::uint32_t a_rhs) { return skins_[draws[a_lhs].shape].serial < skins_[draws[a_rhs].shape].serial; });
			const auto& group = skinGroups_[g];
			bool same = group.built && group.serials.size() == count;
			for (std::size_t m = 0; same && m < count; ++m)
				same = skins_[draws[skinGroupMembers_[first + m]].shape].serial == group.serials[m];
			plans.push_back(GroupPlan{ g, first, count, anySkinned, same });
		}
		// (R2, review) A character's carried group (hands, held items: key | kCarriedBit, CharacterCore kCarriedGroup) is planned right after its body
		// group, the two count as one for the order below, and they are decided together: when the split starts (the switch, a crowd coming into range)
		// every body loses its hands at once; in key order all bodies were rebuilt before any carried group (hands and weapons missing for frames), and a
		// carried group built beside a body that keeps its last BLAS doubles the hands (a carried torch then blocks its own light).
		constexpr std::uint32_t kCarriedBit = 0x80000000u;
		auto bodyKey = [&](const GroupPlan& a_plan) { return skinGroups_[a_plan.group].key & ~kCarriedBit; };
		auto isCarried = [&](const GroupPlan& a_plan) { return (skinGroups_[a_plan.group].key & kCarriedBit) != 0u; };
		std::stable_sort(plans.begin(), plans.end(), [&](const GroupPlan& a_lhs, const GroupPlan& a_rhs) {
			const std::uint32_t l = bodyKey(a_lhs), r = bodyKey(a_rhs);
			return l != r ? l < r : (!isCarried(a_lhs) && isCarried(a_rhs));
		});
		std::vector<std::uint32_t> pairChanged, bodyBuilt, bodyHeld;  // body keys
		for (const auto& plan : plans)
			if (!plan.same)
				pairChanged.push_back(bodyKey(plan));
		auto has = [](const std::vector<std::uint32_t>& a_list, std::uint32_t a_key) { return std::find(a_list.begin(), a_list.end(), a_key) != a_list.end(); };
		// (50p) F2: changed member lists before the rest (stable: key order within each part). Off: key order (50o).
		if (skinKeep_)
			std::stable_partition(plans.begin(), plans.end(), [&](const GroupPlan& a_plan) { return has(pairChanged, bodyKey(a_plan)); });
		bool changedWaiting = false;     // (50p) F2: a changed member list could not be built this frame
		bool periodicTookSlot = false;   // (50p) D1: this frame's first merged build was a periodic rebuild
		auto noteEvent = [&](const SkinGroup& a_group, std::size_t a_leadDraw, bool a_held, SkinGroupMiss a_reason, std::uint64_t a_tris) {
			SkinGroupEvent e;
			e.key = a_group.key;
			e.owner = draws[a_leadDraw].owner;
			e.npc = draws[a_leadDraw].npc;
			e.held = a_held;
			e.reason = a_reason;
			e.groupBuildsNow = groupBuildsNow;
			e.trisUsed = frameTrisUsed_;
			e.triBudget = groupTriBudget;
			e.trisNeeded = a_tris;
			e.periodicTookSlot = periodicTookSlot;
			e.holdFrames = a_group.holdFrames;
			e.recordFrame = recordFrame;
			std::scoped_lock lock(skinEventMutex_);
			if (skinEvents_.size() < 256)
				skinEvents_.push_back(e);
		};
		for (const auto& plan : plans) {
			const std::size_t g = plan.group, first = plan.first, count = plan.count;
			const bool same = plan.same, anySkinned = plan.anySkinned;
			auto& group = skinGroups_[g];
			std::uint64_t triangles = 0;
			for (std::size_t m = 0; m < count; ++m)
				triangles += skins_[draws[skinGroupMembers_[first + m]].shape].TracedTriangles();  // (54n E)
			// (50p) F1: a changed member list that cannot be built now keeps the last built BLAS (allocated, its own copy of the geometry) in
			// the TLAS at this frame's origin, without a refit (its pose is the last build / refit's; removed members still in it) -- as a
			// body-only NPC's off frame (47q). Only the members it holds count as traced; new members keep their shadow-map shadow. False: no
			// BLAS to keep (first build, released), or the switch is off: no instance this frame (50o).
			auto hold = [&](SkinGroupMiss a_reason) {
				group.miss = a_reason;
				group.missTris = triangles;
				if (!skinKeep_ || !group.built || !group.blas.Valid() || group.serials.empty())
					return false;
				const std::size_t heldFirst = skinGroupMembers_.size();
				for (std::size_t m = 0; m < count; ++m) {
					const std::uint32_t d = skinGroupMembers_[first + m];
					if (std::find(group.serials.begin(), group.serials.end(), skins_[draws[d].shape].serial) != group.serials.end())
						skinGroupMembers_.push_back(d);
				}
				++group.holdFrames;
				skinStats_.notReadyLastFrame += static_cast<std::uint32_t>(count - (skinGroupMembers_.size() - heldFirst));  // the new members
				groupOps.push_back(GroupOp{ g, false, false, scratchTotal, heldFirst, skinGroupMembers_.size() - heldFirst, true, skinGroupMembers_[first] });
				noteEvent(group, skinGroupMembers_[first], true, a_reason, triangles);
				if (!isCarried(plan))
					bodyHeld.push_back(bodyKey(plan));
				changedWaiting = true;
				return true;
			};
			bool build = !same;
			bool periodic = false;
			if (same)
				group.holdFrames = 0;
			if (!build && anySkinned && group.refits >= kSkinRebuildFrames && rebuilds < kSkinRebuildsPerFrame && !(skinKeep_ && changedWaiting)) {
				build = true;  // periodic rebuild (a refit loosens the BVH as the pose drifts); (50p) F2: not while a changed list waits
				periodic = true;
				++rebuilds;
			}
			if (build) {
				// (46q) Builds budgeted by GPU time: at most kGroupBuildCap merged builds a frame, within the GPU-time budget left after the
				// static builds (the first one always goes). A periodic rebuild put off is a refit; a changed member list waits (its
				// character is not traced this frame, as a shape over kSkinBuildsPerFrame; (50p) F1: or keeps its last built BLAS, and after
				// kSkinHoldMaxFrames such frames its build is forced: a removed part lingers at most that long).
				const bool forced = skinKeep_ && !same && group.holdFrames >= kSkinHoldMaxFrames;
				// (R2, review) A changed carried group goes with its body: built in the frame its body is built (past the cap: at most one per body
				// build, and small); while the body keeps its last BLAS a carried group never built waits too, so the hands are not traced twice.
				const bool carried = isCarried(plan);
				const bool withBody = carried && !same && has(bodyBuilt, bodyKey(plan));
				const bool bodyHolds = carried && !same && !group.built && has(bodyHeld, bodyKey(plan));
				const bool fits = !bodyHolds && (groupBuildsNow == 0 || withBody ||
													(groupBuildsNow < kGroupBuildCap && frameTrisUsed_ + triangles <= groupTriBudget));
				if (fits || forced) {
					if (groupBuildsNow == 0)
						periodicTookSlot = periodic;
					++groupBuildsNow;
					frameTrisUsed_ += triangles;
				} else {
					++budget_.groupsDeferred;
					if (!same) {
						const SkinGroupMiss reason = groupBuildsNow >= kGroupBuildCap ? SkinGroupMiss::BuildCap : SkinGroupMiss::BuildBudget;
						if (hold(reason))
							continue;
						changedWaiting = true;
						skinStats_.notReadyLastFrame += static_cast<std::uint32_t>(count);
						continue;
					}
					build = false;
				}
			}
			const bool update = !build && anySkinned;
			if (build) {
				skinGroupDescs_.clear();
				for (std::size_t m = 0; m < count; ++m)
					skinGroupDescs_.push_back(groupGeometry(skins_[draws[skinGroupMembers_[first + m]].shape]));
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs{};
				inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
				inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
				inputs.NumDescs = static_cast<UINT>(count);
				inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				inputs.pGeometryDescs = skinGroupDescs_.data();
				D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info{};
				device_->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);
				const std::uint64_t need = AlignUp(info.ResultDataMaxSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
				if (need == 0 || info.ScratchDataSizeInBytes == 0) {
					if (!same && hold(SkinGroupMiss::Prebuild))
						continue;
					group.miss = SkinGroupMiss::Prebuild;
					skinStats_.notReadyLastFrame += static_cast<std::uint32_t>(count);
					continue;
				}
				if (!group.blas.Valid() || group.blasBytes < need) {
					const std::uint64_t bytes = AlignUp(static_cast<std::uint64_t>(static_cast<double>(need) * kSkinGroupSlack),
						D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
					ArenaAlloc fresh;
					if (!asPool_.Allocate(bytes, fresh)) {
						// The pool grows on its thread: tried again next frame (the old BLAS, if any, stays allocated).
						++stats_.pools.allocFailsLastFrame;
						if (hold(SkinGroupMiss::PoolAlloc))  // (50p) F1: a periodic rebuild never gets here (it fits in place: same list)
							continue;
						group.miss = SkinGroupMiss::PoolAlloc;
						skinStats_.notReadyLastFrame += static_cast<std::uint32_t>(count);
						continue;
					}
					if (group.blas.Valid()) {
						asPool_.Free(group.blas, RetireValue());
						skinStats_.bytes -= std::min(skinStats_.bytes, group.blasBytes);
					}
					group.blas = fresh;
					group.blasBytes = bytes;
					group.built = false;
					skinStats_.bytes += bytes;
				}
				group.buildScratch = AlignUp(info.ScratchDataSizeInBytes, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
				group.updateScratch =
					AlignUp(std::max<std::uint64_t>(info.UpdateScratchDataSizeInBytes, 256), D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
				group.holdFrames = 0;  // (50p)
			}
			groupOps.push_back(GroupOp{ g, build, update, scratchTotal, first, count, false, skinGroupMembers_[first] });
			if (build && !isCarried(plan))
				bodyBuilt.push_back(bodyKey(plan));  // (R2, review) its carried group follows
			if (build && !same)
				++skinStats_.groupChangeBuildsLastFrame;  // (53k) F7 rt_ch_change_group_builds
			if (build || update)
				scratchTotal += AlignUp(build ? group.buildScratch : group.updateScratch, D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT);
		}
		// (50p) D1: a group traced on the last recorded frame that is drawn now but has no instance (a hold is reported where it happens).
		for (const auto& op : groupOps)
			skinGroups_[op.group].instancedFrame = recordFrame;
		for (const auto& group : skinGroups_) {
			if (!group.seen || group.instancedFrame == 0 || group.instancedFrame == recordFrame || group.instancedFrame + 1 != recordFrame)
				continue;
			std::size_t leadDraw = SIZE_MAX;
			for (const auto& [key, d] : skinGroupDraws_)
				if (key == group.key) {
					leadDraw = d;
					break;
				}
			if (leadDraw != SIZE_MAX)
				noteEvent(group, leadDraw, false, group.miss == SkinGroupMiss::None ? SkinGroupMiss::Other : group.miss, group.missTris);
		}

		auto finishGroups = [&]() {
			// Groups no character drew this frame: their BLAS goes (behind the fence). (46q) Only once it was not drawn for the
			// grace period (a character out of view for a moment keeps it: no rebuild when seen again).
			const std::int64_t now = Util::FrameTrace::Now();
			const std::int64_t grace = static_cast<std::int64_t>(static_cast<double>(kGroupGraceMs) * QpcPerMs());
			for (std::size_t g = 0; g < skinGroups_.size();) {
				if (skinGroups_[g].seen) {
					skinGroups_[g].lastSeenQpc = now;
					++g;
					continue;
				}
				if (skinGroups_[g].lastSeenQpc != 0 && now - skinGroups_[g].lastSeenQpc < grace) {
					++budget_.groupsKept;
					++g;
					continue;
				}
				ReleaseSkinGroup(skinGroups_[g]);
				skinGroups_[g] = std::move(skinGroups_.back());
				skinGroups_.pop_back();
			}
		};
		auto dropRecorded = [&]() {
			for (const auto& op : ops)
				skins_[draws[op.draw].shape].lastSubmission = 0;
			for (const auto d : groupSkins)
				skins_[draws[d].shape].lastSubmission = 0;
		};

		const bool skinning = !ops.empty() || !groupSkins.empty();
		if (skinning) {
			// This frame's bone matrices into the context's own upload buffer (the context is free).
			const std::uint64_t boneBytes = boneFloats * sizeof(float);
			if (!a_context.boneBuffer || a_context.boneCapacity < boneBytes) {
				if (a_context.boneBuffer) {
					if (a_context.boneMapped)
						a_context.boneBuffer->Unmap(0, nullptr);
					skinStats_.boneBytes -= std::min(skinStats_.boneBytes, a_context.boneCapacity);
					a_context.boneBuffer.Reset();
					a_context.boneMapped = nullptr;
					a_context.boneCapacity = 0;
				}
				const std::uint64_t capacity = std::bit_ceil(std::max<std::uint64_t>(boneBytes, 64 * 1024));
				a_context.boneBuffer = CreateBuffer(capacity, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
				if (!a_context.boneBuffer || FAILED(a_context.boneBuffer->Map(0, nullptr, &a_context.boneMapped)) || !a_context.boneMapped) {
					a_context.boneBuffer.Reset();
					a_context.boneMapped = nullptr;
					dropRecorded();
					SetSkinFault("could not create the bone matrix buffer");
					return;
				}
				a_context.boneBuffer->SetName(L"CS RayTracing character bones");
				a_context.boneCapacity = capacity;
				skinStats_.boneBytes += capacity;
			}
			std::memcpy(a_context.boneMapped, a_input.skinBones->data(), boneBytes);
		}

		if (scratchTotal > 0 && (!skinScratch_ || skinScratchBytes_ < scratchTotal)) {
			// Scratch: a region per build / refit, so they need no barriers between them.
			if (skinScratch_)
				Retire(skinScratch_, skinScratchBytes_, &skinStats_.scratchBytes);
			skinScratch_.Reset();
			skinScratchBytes_ = 0;
			const std::uint64_t bytes = AlignUp(std::max<std::uint64_t>(scratchTotal + scratchTotal / 4, 4ull << 20), 64 * 1024);
			skinScratch_ = CreateBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, true, Util::FrameTrace::VramOwner::RtScratch);
			if (!skinScratch_) {
				dropRecorded();
				SetSkinFault(std::format("could not create a {:.1f} MB scratch buffer", static_cast<double>(bytes) / (1024.0 * 1024.0)));
				return;
			}
			skinScratch_->SetName(L"CS RayTracing character scratch");
			skinScratchBytes_ = bytes;
			skinStats_.scratchBytes += bytes;
		}

		if (skinning) {
			skinRecorded_ = true;
			// Skinning. (46g) The skinned-vertex pool blocks these shapes live in go to UAV as a whole (the other shapes in
			// them are not read meanwhile: a BLAS holds its own copy of the vertices; the builds / refits below, merged ones
			// too, read the skinned vertices only after the blocks went back).
			std::vector<std::uint32_t> outputBlocks;
			outputBlocks.reserve(ops.size() + groupSkins.size());
			for (const auto& op : ops)
				outputBlocks.push_back(skins_[draws[op.draw].shape].output.block);
			for (const auto d : groupSkins)
				outputBlocks.push_back(skins_[draws[d].shape].output.block);
			// (54n E) Smooth Coarse Heads: the tessellated shapes skinned now; their traced copies are written below (UAV with the rest).
			std::vector<SkinHandle> tessShapes;
			auto noteTess = [&](std::size_t a_draw) {
				const SkinHandle h = draws[a_draw].shape;
				if (skins_[h].tess && skins_[h].TracedReady()) {
					tessShapes.push_back(h);
					outputBlocks.push_back(skins_[h].tessOutput.block);
				}
			};
			for (const auto& op : ops)
				noteTess(op.draw);
			for (const auto d : groupSkins)
				noteTess(d);
			std::sort(outputBlocks.begin(), outputBlocks.end());
			outputBlocks.erase(std::unique(outputBlocks.begin(), outputBlocks.end()), outputBlocks.end());
			TransitionBlocks(a_list, skinOutputPool_, outputBlocks, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			auto skinned = [&](std::size_t a_draw) {
				auto& shape = skins_[draws[a_draw].shape];
				shape.skinned = true;
				shape.restSkinned = shape.restApplied;  // (53k) the rest positions this skinning read
				// (U1-1) THE write of a shape's deformation version: the frame of the bones this skinning reads, and the producer's morph frame when
				// the rest positions it read are the last ones the producer gave (else the morph stays the one last stamped: an update still waits).
				// Every skinning kernel passes here: the merged dispatch, the per-shape dispatch, and the tessellated copy made from either below.
				shape.poseFrame = draws[a_draw].poseFrame;
				if (shape.restApplied == shape.restVersion)
					shape.morphFrame = draws[a_draw].morphFrame;
				skinStats_.verticesLastFrame += shape.vertices;
				++skinStats_.dispatchesLastFrame;  // (S1.4a C4) shapes skinned (one dispatch each on the per-shape path)
			};
			// (S1.4a C4) Merged Skin Dispatch: one table row per shape, its groups after the previous shape's (SkinMergedCS.hlsl), one dispatch
			// (per 65 535 groups). The same work per vertex as below; the per-shape path stays for the switch and as the fallback.
			bool merged = false;
			mergedDispatchesLastFrame_ = 0;
			mergedSkinOff_.clear();  // (fix SF3) the reason describes this skinning frame only
			++skinningFrames_;
			if (mergedSkin_ && skinMergedPipeline_) {
				D3D12_GPU_DESCRIPTOR_HANDLE table{};
				const std::size_t shapes = ops.size() + groupSkins.size();
				std::uint32_t groups = 0;
				for (const auto& op : ops)
					groups += (skins_[draws[op.draw].shape].vertices + kSkinGroupSize - 1) / kSkinGroupSize;
				for (const auto d : groupSkins)
					groups += (skins_[draws[d].shape].vertices + kSkinGroupSize - 1) / kSkinGroupSize;
				const std::uint64_t rowsOffset = AlignUp(static_cast<std::uint64_t>(groups) * 4, 256);
				const std::uint64_t tableBytes = rowsOffset + shapes * 48;
				if (WriteSkinMergedDescriptors(a_context, SkinMergedRange::Skinning, table, mergedSkinOff_) &&
					EnsureSkinTable(a_context.skinTable, a_context.skinTableMapped, a_context.skinTableCapacity, tableBytes, L"CS RayTracing merged skinning table")) {
					auto* groupRows = static_cast<std::uint32_t*>(a_context.skinTableMapped);
					auto* rows = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(a_context.skinTableMapped) + rowsOffset);
					std::uint32_t row = 0, firstGroup = 0;
					auto addRow = [&](std::size_t a_draw) {
						const auto& draw = draws[a_draw];
						const auto& shape = skins_[draw.shape];
						const std::uint32_t shapeGroups = (shape.vertices + kSkinGroupSize - 1) / kSkinGroupSize;
						const std::uint32_t r[12] = { shape.vertices, draw.boneOffset, shape.boneCount, shape.normals ? 1u : 0u, shape.rest.block,
							static_cast<std::uint32_t>(shape.rest.offset), shape.output.block, static_cast<std::uint32_t>(shape.output.offset), firstGroup, 0u, 0u, 0u };
						std::memcpy(rows + static_cast<std::size_t>(row) * 12, r, sizeof(r));
						for (std::uint32_t g = 0; g < shapeGroups; ++g)
							groupRows[firstGroup + g] = row;
						firstGroup += shapeGroups;
						++row;
					};
					for (const auto& op : ops)
						addRow(op.draw);
					for (const auto d : groupSkins)
						addRow(d);
					ID3D12DescriptorHeap* heaps[] = { descriptorHeap_.Get() };
					a_list->SetDescriptorHeaps(1, heaps);
					a_list->SetComputeRootSignature(skinMergedRootSignature_.Get());
					a_list->SetPipelineState(skinMergedPipeline_.Get());
					a_list->SetComputeRootShaderResourceView(1, a_context.boneBuffer->GetGPUVirtualAddress());
					a_list->SetComputeRootShaderResourceView(2, a_context.skinTable->GetGPUVirtualAddress());
					a_list->SetComputeRootDescriptorTable(3, table);
					for (std::uint32_t base = 0; base < groups; base += kSkinMergedMaxGroups) {
						const std::uint32_t constants[4] = { base, 0u, static_cast<std::uint32_t>(rowsOffset), 0u };
						a_list->SetComputeRoot32BitConstants(0, 4, constants, 0);
						a_list->Dispatch(std::min(groups - base, kSkinMergedMaxGroups), 1, 1);
						++mergedDispatchesLastFrame_;
							++skinStats_.mergedDispatchesLastFrame;
					}
					for (const auto& op : ops)
						skinned(op.draw);
					for (const auto d : groupSkins)
						skinned(d);
					merged = true;
				} else if (mergedSkinOff_.empty())
					mergedSkinOff_ = "its table could not be created this frame";
			}
			if (!merged) {
				a_list->SetComputeRootSignature(skinRootSignature_.Get());
				a_list->SetPipelineState(skinPipeline_.Get());
				a_list->SetComputeRootShaderResourceView(2, a_context.boneBuffer->GetGPUVirtualAddress());  // (46m) once: the same for every shape
				auto dispatch = [&](std::size_t a_draw) {
					const auto& draw = draws[a_draw];
					auto& shape = skins_[draw.shape];
					const std::uint32_t constants[4] = { shape.vertices, draw.boneOffset, shape.boneCount, shape.normals ? 1u : 0u };  // (53v) w: skin the normals too
					a_list->SetComputeRoot32BitConstants(0, 4, constants, 0);
					a_list->SetComputeRootShaderResourceView(1, skinStaticPool_.Address(shape.rest));
					a_list->SetComputeRootUnorderedAccessView(3, skinOutputPool_.Address(shape.output));
					a_list->Dispatch((shape.vertices + kSkinGroupSize - 1) / kSkinGroupSize, 1, 1);
					skinned(a_draw);
				};
				for (const auto& op : ops)
					dispatch(op.draw);
				for (const auto d : groupSkins)
					dispatch(d);
			}
			skinStats_.tessShapesLastFrame = 0;
			skinStats_.tessVerticesLastFrame = 0;
			skinStats_.tessDispatchesLastFrame = 0;
			if (!tessShapes.empty())
				RecordSkinTess(a_list, a_context, tessShapes);  // (54n E)
			TransitionBlocks(a_list, skinOutputPool_, outputBlocks, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		}

		// BLAS builds and in-place refits (shapes with a BLAS of their own).
		const D3D12_GPU_VIRTUAL_ADDRESS scratch = skinScratch_ ? skinScratch_->GetGPUVirtualAddress() : 0;
		for (const auto& op : ops) {
			auto& shape = skins_[draws[op.draw].shape];
			D3D12_RAYTRACING_GEOMETRY_DESC geometryDesc{};
			geometryDesc.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
			geometryDesc.Flags = shape.uvOffset == UINT32_MAX ? D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE : kSkinCutoutGeometryFlags;  // (53ax)
			geometryDesc.Triangles.VertexBuffer.StartAddress = skinOutputPool_.Address(shape.TracedOutput());  // (54n E)
			geometryDesc.Triangles.VertexBuffer.StrideInBytes = kSkinOutputStride;
			geometryDesc.Triangles.VertexCount = shape.TracedVertices();
			geometryDesc.Triangles.VertexFormat = DXGI_FORMAT_R32G32B32_FLOAT;
			geometryDesc.Triangles.IndexBuffer = skinStaticPool_.Address(shape.TracedIndex());
			geometryDesc.Triangles.IndexCount = shape.TracedTriangles() * 3;
			geometryDesc.Triangles.IndexFormat = DXGI_FORMAT_R32_UINT;
			D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
			buildDesc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
			buildDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
			buildDesc.Inputs.NumDescs = 1;
			buildDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
			buildDesc.Inputs.pGeometryDescs = &geometryDesc;
			buildDesc.DestAccelerationStructureData = asPool_.Address(shape.blas);
			buildDesc.ScratchAccelerationStructureData = scratch + op.scratchOffset;
			if (!op.build) {
				buildDesc.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
				buildDesc.SourceAccelerationStructureData = buildDesc.DestAccelerationStructureData;  // in place
			}
			a_list->BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);
			// (U1-1) Its BLAS holds the vertices just skinned: the version's copy (not a second version).
			shape.blasPoseFrame = shape.poseFrame;
			shape.blasMorphFrame = shape.morphFrame;
			shape.blasRest = shape.restSkinned;
			if (op.build) {
				shape.built = true;
				shape.refits = 0;
				++skinStats_.buildsLastFrame;
				++skinStats_.buildsTotal;
			} else {
				++shape.refits;
				++skinStats_.refitsLastFrame;
			}
			o_ready[op.draw] = 1;
		}

		// (46m) Merged BLASes: built / refit in place (one call per character), then this frame's instances.
		for (const auto& op : groupOps) {
			auto& group = skinGroups_[op.group];
			if (op.build || op.update) {
				skinRecorded_ = true;
				skinGroupDescs_.clear();
				for (std::size_t m = 0; m < op.memberCount; ++m)
					skinGroupDescs_.push_back(groupGeometry(skins_[draws[skinGroupMembers_[op.firstMember + m]].shape]));
				D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc{};
				buildDesc.Inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
				buildDesc.Inputs.Flags = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE | D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
				buildDesc.Inputs.NumDescs = static_cast<UINT>(op.memberCount);
				buildDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
				buildDesc.Inputs.pGeometryDescs = skinGroupDescs_.data();
				buildDesc.DestAccelerationStructureData = asPool_.Address(group.blas);
				buildDesc.ScratchAccelerationStructureData = scratch + op.scratchOffset;
				if (op.update) {
					buildDesc.Inputs.Flags |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PERFORM_UPDATE;
					buildDesc.SourceAccelerationStructureData = buildDesc.DestAccelerationStructureData;  // in place
				}
				a_list->BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);
				if (op.build) {
					group.built = true;
					group.refits = 0;
					group.serials.clear();
					for (std::size_t m = 0; m < op.memberCount; ++m) {
						auto& shape = skins_[draws[skinGroupMembers_[op.firstMember + m]].shape];
						group.serials.push_back(shape.serial);
						shape.built = true;  // traced from now on (the caster filter may take it out of the shadow map)
						recWork_.groupTriangles += shape.TracedTriangles();  // (46p)
					}
					++skinStats_.groupBuildsLastFrame;
					++skinStats_.buildsTotal;
				} else {
					++group.refits;
					++skinStats_.groupRefitsLastFrame;
				}
				// (U1-1) The BLAS just read every member's skinned vertices (a build, or a refit of the same member list): the versions' copies,
				// in geometry order. A kept or held BLAS keeps the ones of its last build / refit.
				group.versions.resize(op.memberCount * 3);
				for (std::size_t m = 0; m < op.memberCount; ++m) {
					const auto& shape = skins_[draws[skinGroupMembers_[op.firstMember + m]].shape];
					group.versions[m * 3] = shape.poseFrame;
					group.versions[m * 3 + 1] = shape.morphFrame;
					group.versions[m * 3 + 2] = shape.restSkinned;
				}
			} else {
				++skinStats_.groupKeptLastFrame;
			}
			for (std::size_t m = 0; m < op.memberCount; ++m)
				o_ready[skinGroupMembers_[op.firstMember + m]] = 1;
			const auto& lead = draws[op.leadDraw];  // (50p) the group's first member (50o: the same draw)
			SkinGroupInstance instance;
			instance.held = op.held;
			instance.blas = asPool_.Address(group.blas);
			instance.x = lead.x;
			instance.y = lead.y;
			instance.z = lead.z;
			instance.npc = lead.npc;
			instance.owner = lead.owner;
			instance.members = static_cast<std::uint32_t>(op.memberCount);
			instance.firstMember = static_cast<std::uint32_t>(op.firstMember);  // (48g)
			// (U1-1) The versions this instance's geometries are published with: one per geometry of the BLAS in the TLAS (the last build's order).
			// A held BLAS: its geometries are the last build's members; one that left the member list, or whose shape is another one now, has no
			// draw to take a bound from.
			instance.firstVersion = static_cast<std::uint32_t>(skinGroupVersions_.size());
			const std::size_t geometries = group.versions.size() / 3;
			for (std::size_t g = 0; g < geometries; ++g) {
				const SkinDraw* member = nullptr;
				if (!op.held && g < op.memberCount)
					member = &draws[skinGroupMembers_[op.firstMember + g]];
				for (std::size_t m = 0; op.held && !member && m < op.memberCount && g < group.serials.size(); ++m)
					if (skins_[draws[skinGroupMembers_[op.firstMember + m]].shape].serial == group.serials[g])
						member = &draws[skinGroupMembers_[op.firstMember + m]];
				// (54r F3) Through the version function also without a member (its bound, its weight term's stand-in).
				skinGroupVersions_.push_back(PublishedVersion(member, member ? &skins_[member->shape] : nullptr, group.versions[g * 3], group.versions[g * 3 + 1],
					group.versions[g * 3 + 2]));
			}
			instance.versions = static_cast<std::uint32_t>(geometries);
			skinGroupFrame_.push_back(instance);
			++skinStats_.groupsLastFrame;
			skinStats_.groupShapesLastFrame += instance.members;
		}
		// (U1-1) The published versions of the draws with a BLAS of their own (skinned and built / refit now, or reused as built).
		skinDrawVersions_.assign(draws.size(), SkinVersion{});
		for (std::size_t d = 0; d < draws.size(); ++d) {
			const auto& draw = draws[d];
			if (draw.group != 0 || draw.shape >= skins_.size() || !o_ready[d])
				continue;
			const auto& shape = skins_[draw.shape];
			skinDrawVersions_[d] = PublishedVersion(&draw, &shape, shape.blasPoseFrame, shape.blasMorphFrame, shape.blasRest);
		}
		finishGroups();
	}

	SkinVersion Backend::PublishedVersion(const SkinDraw* a_draw, const SkinShape* a_shape, std::uint32_t a_pose, std::uint32_t a_morph, std::uint32_t a_rest)
	{
		// (U1-1) What a reader may take the traced geometry for. The pose is this frame's when the BLAS read vertices skinned with this frame's
		// bones (bound 0); a reused draw's bound holds only for the pose the producer names, so only when the BLAS holds exactly that pose. The
		// morph: the producer's frame when the BLAS holds the rest positions the Backend was last given, else the frame stamped with the copy.
		// (54r F3) THE version function: it also gives the deformation bound the reader accepts with -- the pose's part plus the morph's part:
		// 0 where this frame's; a morph not confirmed this frame: the producer's bound since its last confirmation (SkinDraw::morphBound: a face
		// that waits for the budget), valid only while the BLAS holds the rest positions it describes; none known: no bound.
		// (54r F1) And the shape's weight term (static); a held merged BLAS's geometry without its shape (a_draw null): the frame's largest.
		SkinVersion version;
		version.poseFrame = a_pose;
		version.morphFrame = a_morph;
		if (skinFrame_ != 0 && a_pose == skinFrame_)
			version.poseBound = 0.0f;
		else if (a_draw && a_draw->reuse && a_pose != 0 && a_draw->poseFrame == a_pose && a_draw->poseBound >= 0.0f)
			version.poseBound = a_draw->poseBound;
		const bool restHeld = a_draw && a_shape && a_rest == a_shape->restVersion;
		if (restHeld && a_draw->morphFrame != 0)
			version.morphFrame = a_draw->morphFrame;
		float morphBound = -1.0f;
		if (skinFrame_ != 0 && version.morphFrame == skinFrame_)
			morphBound = 0.0f;
		else if (restHeld && a_draw->morphBound >= 0.0f)
			morphBound = a_draw->morphBound;
		version.bound = version.poseBound >= 0.0f && morphBound >= 0.0f ? version.poseBound + morphBound : -1.0f;
		if (a_shape && a_draw) {
			version.weightErr = a_shape->weightErr;
			version.skin = a_shape->skin;  // (F2-D)
			version.headSkin = a_shape->headSkin;  // (F6-2)
		} else {
			version.weightErr = skinWeightErrFrameMax_;
			++skinStats_.versionWeightAssumedLastFrame;
		}
		// (F2-D, roadmap "F2-D 修订" item 2) Smooth Coarse Heads: the traced head is its sub-triangles lifted off the flat triangles the raster
		// draws, by at most the shape's largest Phong lift (BuildSkinTess, the one place): a third part of the bound (pose + morph + lift), also
		// for a geometry of this frame's version. A held merged BLAS's geometry without its shape: the largest lift made this session.
		const float tessLift = (a_shape && a_draw) ? (a_shape->tess ? a_shape->tessLift : 0.0f) : skinTessLiftMax_;
		if (version.bound >= 0.0f)
			version.bound += tessLift;
		return version;

	}
}

namespace RayTracingRT
{
	// ---------------------------------------------------------------------------------------------
	// (54e) S0.4 policy switch "Hair Density Counted Once" (R100), ported from the audited 53bb "Each Layer Counted Once" (dbab02fae,
	// a5f1d1d5e): its twin part only (kVisBbTwin). 53bb found the twins on the CPU side (Characters::ResolveHairTwins); the replay has no
	// CPU half, so the Backend finds them here from what it already holds. Reached only through ExecuteFrame with FrameInput::hairTwinPolicy
	// (tools\screplay --switch hairTwin=on; the plugin never sets it) or while records it flagged are still to be cleared.
	// ---------------------------------------------------------------------------------------------

	void Backend::SetAlphaInfoFlags(std::uint32_t a_info, std::uint32_t a_mask, bool a_on)
	{
		std::scoped_lock alphaLock(alphaTexMutex_);  // (53bb) as CreateAlphaInfoAt
		if (a_info >= alphaInfos_.size() || alphaInfos_[a_info].triangles == 0)
			return;
		const std::uint32_t flags = a_on ? (alphaInfos_[a_info].flags | a_mask) : (alphaInfos_[a_info].flags & ~a_mask);
		if (flags == alphaInfos_[a_info].flags)
			return;
		alphaInfos_[a_info].flags = flags;
		++alphaInfoVersion_;  // every context uploads its copy again
	}

	void Backend::DetectHairTwins(const FrameInput& a_input)
	{
		// A pair of one character's hair cut-outs is one physical layer drawn twice (KS Hairdos: Feather.nif blended + tested > 40 and FeatherHl.nif
		// tested > 200; multi-pass hair, Scheuermann / ATI 2004, Nguyen & Donnelly / NVIDIA 2005) when, among this frame's skin draws of the same owner
		// whose alpha records are hair (kAlphaFlagHair), the two have the same vertex, triangle and bone counts, the same draw origin, identical bone
		// matrices at their boneOffsets (53bb: the same bone nodes in the same order; the matrices are what the Backend holds) and every sampled rest
		// position equal within kTwinEpsilon (53bb's kContentSamples sampling and epsilon). Never by name. The dropped copy: the higher raster alpha
		// threshold (53bb's rule when the blend mode is unknown: KS Feather 40 vs FeatherHl 200 -> FeatherHl), else the later draw. Its record is
		// flagged kAlphaFlagShadowTwin: the shadow rays skip it (Visibility.hlsli VisLayerSkip), the camera probes keep it.
		hairTwinPairs_.clear();
		hairTwinScan_ = {};
		std::vector<std::uint32_t> drop;
		const bool on = a_input.hairTwinPolicy && a_input.skinDraws;
		if (on) {
			const auto& draws = *a_input.skinDraws;
			// Each draw's bone matrices: those of its last skinning (NoteHairTwinBones: this frame's, or an earlier frame's for a still character).
			auto bonesOf = [&](const SkinDraw& a_draw, std::uint32_t a_count) -> const float* {
				const auto it = hairTwinBones_.find(a_draw.shape);
				if (it == hairTwinBones_.end() || a_draw.shape >= skins_.size() || it->second.serial != skins_[a_draw.shape].serial ||
					it->second.matrices.size() != static_cast<std::size_t>(a_count) * 12)
					return nullptr;
				return it->second.matrices.data();
			};
			struct Candidate
			{
				std::size_t draw;
				const SkinShape* shape;
				std::uint32_t info;
				std::uint32_t threshold;
			};
			std::vector<Candidate> hair;
			{
				std::scoped_lock alphaLock(alphaTexMutex_);
				for (std::size_t d = 0; d < draws.size(); ++d) {
					const SkinDraw& draw = draws[d];
					if (draw.owner == 0 || draw.alphaInfo >= alphaInfos_.size() || draw.shape >= skins_.size())
						continue;
					const AlphaInfoGpu& record = alphaInfos_[draw.alphaInfo];
					const SkinShape& shape = skins_[draw.shape];
					if (record.triangles == 0 || (record.flags & kAlphaFlagHair) == 0u || !shape.live || !shape.twinSamplesOk)
						continue;
					hair.push_back({ d, &shape, draw.alphaInfo, (record.flags >> kAlphaFlagRasterShift) & 0xFFu });
				}
			}
			hairTwinScan_.hairDraws = static_cast<std::uint32_t>(hair.size());
			std::vector<std::uint8_t> dropped(hair.size(), 0);
			for (std::size_t i = 0; i < hair.size(); ++i) {
				for (std::size_t j = i + 1; j < hair.size(); ++j) {
					const SkinDraw& da = draws[hair[i].draw];
					const SkinDraw& db = draws[hair[j].draw];
					const SkinShape& a = *hair[i].shape;
					const SkinShape& b = *hair[j].shape;
					if (da.owner != db.owner || hair[i].info == hair[j].info)
						continue;
					++hairTwinScan_.pairsCompared;
					// (A2) The one hair-twin test (ShapeClassify.h HairTwinTest): first its counts (the scan reports each reason).
					if (RayTracingShapeClass::HairTwinTest(a.vertices, a.triangles, a.boneCount, b.vertices, b.triangles, b.boneCount, true, nullptr, nullptr, 0, true) ==
						RayTracingShapeClass::TwinTest::DifferentShape) {
						++hairTwinScan_.differentShape;
						continue;
					}
					if (da.x != db.x || da.y != db.y || da.z != db.z) {
						++hairTwinScan_.differentOrigin;
						continue;
					}
					const std::size_t floats = static_cast<std::size_t>(a.boneCount) * 12;
					const float* boneA = bonesOf(da, a.boneCount);
					const float* boneB = bonesOf(db, b.boneCount);
					if (boneA && boneB) {
						float delta = 0.0f, sampleDelta = 0.0f;
						for (std::size_t k = 0; k < floats; ++k)
							delta = std::max(delta, std::abs(boneA[k] - boneB[k]));
						for (std::size_t k = 0; k < a.twinSamples.size(); ++k)
							sampleDelta = std::max(sampleDelta, std::abs(a.twinSamples[k] - b.twinSamples[k]));
						hairTwinScan_.boneDeltas.push_back(delta);
						hairTwinScan_.sampleDeltas.push_back(sampleDelta);
					}
					if (!boneA || !boneB) {
						++hairTwinScan_.noBones;
						continue;
					}
					const auto test = RayTracingShapeClass::HairTwinTest(a.vertices, a.triangles, a.boneCount, b.vertices, b.triangles, b.boneCount,
						std::memcmp(boneA, boneB, floats * sizeof(float)) == 0, a.twinSamples.data(), b.twinSamples.data(), a.twinSamples.size(), true);
					if (test == RayTracingShapeClass::TwinTest::DifferentBones) {
						++hairTwinScan_.differentBones;
						continue;
					}
					if (test != RayTracingShapeClass::TwinTest::Twins) {
						++hairTwinScan_.differentSamples;
						continue;
					}
					const std::size_t gone = hair[i].threshold > hair[j].threshold ? i : j;
					const std::size_t kept = gone == i ? j : i;
					if (!dropped[gone]) {
						HairTwinPair pair;
						pair.owner = da.owner;
						pair.keep = draws[hair[kept].draw].shape;
						pair.drop = draws[hair[gone].draw].shape;
						pair.keepInfo = hair[kept].info;
						pair.dropInfo = hair[gone].info;
						pair.keepThreshold = hair[kept].threshold;
						pair.dropThreshold = hair[gone].threshold;
						pair.vertices = a.vertices;
						pair.triangles = a.triangles;
						pair.bones = a.boneCount;
						pair.keepName = draws[hair[kept].draw].name;
						pair.dropName = draws[hair[gone].draw].name;
						hairTwinPairs_.push_back(pair);
						drop.push_back(hair[gone].info);
					}
					dropped[gone] = 1;
				}
			}
		}
		// Flags follow this frame's set: new twins flagged, records no longer twins (or the policy off) cleared.
		for (const std::uint32_t info : hairTwinFlagged_)
			if (std::find(drop.begin(), drop.end(), info) == drop.end())
				SetAlphaInfoFlags(info, kAlphaFlagShadowTwin, false);
		for (const std::uint32_t info : drop)
			SetAlphaInfoFlags(info, kAlphaFlagShadowTwin, true);
		hairTwinFlagged_ = std::move(drop);
	}

	void Backend::NoteHairTwinBones(const FrameInput& a_input)
	{
		// Cut-out draws skinned this frame (not "reuse"): their matrices (boneOffset counts matrices of 12 floats; SkinDraw). Shapes no longer live go.
		if (!a_input.skinDraws || !a_input.skinBones)
			return;
		const auto& bones = *a_input.skinBones;
		for (const SkinDraw& draw : *a_input.skinDraws) {
			if (draw.reuse || draw.alphaInfo == kInvalidAlphaInfo || draw.shape >= skins_.size() || !skins_[draw.shape].live)
				continue;
			const SkinShape& shape = skins_[draw.shape];
			const std::size_t offset = static_cast<std::size_t>(draw.boneOffset) * 12, floats = static_cast<std::size_t>(shape.boneCount) * 12;
			if (floats == 0 || offset + floats > bones.size())
				continue;
			auto& entry = hairTwinBones_[draw.shape];
			entry.serial = shape.serial;
			entry.matrices.assign(bones.begin() + static_cast<std::ptrdiff_t>(offset), bones.begin() + static_cast<std::ptrdiff_t>(offset + floats));
		}
		std::erase_if(hairTwinBones_, [&](const auto& a_entry) { return a_entry.first >= skins_.size() || !skins_[a_entry.first].live || skins_[a_entry.first].serial != a_entry.second.serial; });
	}

	bool Backend::ExecuteFrameHairTwin(const FrameInput& a_input)
	{
		if (a_input.hairTwinPolicy)
			NoteHairTwinBones(a_input);  // frames without Early Prep skin here
		DetectHairTwins(a_input);
		if (!a_input.hairTwinPolicy)
			return ExecuteFrameImpl(a_input);  // only the flags of an earlier policy frame were cleared
		// The rules word (Params.y = frame + 1024 x word, exact in a float) gets kRulesBbTwin in the sun, point and hair constants of a copy.
		auto withTwin = [](float& io_params1) {
			io_params1 = static_cast<float>(static_cast<std::uint32_t>(io_params1) | (kRulesBbTwin << 10));
		};
		FrameInput input = a_input;
		withTwin(input.constants.params[1]);
		PointLightInput point{};
		if (a_input.pointLights) {
			point = *a_input.pointLights;
			withTwin(point.constants.params[1]);
			input.pointLights = &point;
		}
		HairInput hair{};
		if (a_input.hair) {
			hair = *a_input.hair;
			withTwin(hair.constants.params[1]);
			input.hair = &hair;
		}
		return ExecuteFrameImpl(input);
	}

	// ---------------------------------------------------------------------------------------------
	// (R3 / R4, specs\spec-r3-r5.md sections 1.2 and 2.2) The alpha material rule: each character record's mode (what the game's alpha test and
	// blending compose), opaqueAbove (a folded test-only draw copy) and texel density, written only for the families on (FrameInput::alphaRules).
	// The shaders read them in the new arm's character query (Visibility.hlsli VisLayerT); with every family off the bits are 0 = the old arm.
	// ---------------------------------------------------------------------------------------------

	bool Backend::UpdateDrawCopies(const FrameInput& a_input)
	{
		// The pairs of one character's hair draws that are one physical layer drawn twice: Characters::AssignTwins' rule at capture (= DetectHairTwins':
		// same owner, vertex / triangle / bone counts, draw origin, bone matrices, sampled rest positions within 1e-3; never by name), run here so that
		// recordings made before R3 get it too. Looked at again only when the set of hair draws changes (or a pair could not be compared for lack of
		// bones: a still character's first frames).
		if (!a_input.skinDraws)
			return false;
		const auto& draws = *a_input.skinDraws;
		struct Candidate
		{
			const SkinDraw* draw;
			const SkinShape* shape;
			std::uint32_t info;
			AlphaInfoGpu record;
			std::uint32_t mode;  // the capture's (0 unknown)
		};
		std::vector<Candidate> hair;
		std::uint64_t key = 0x9E3779B97F4A7C15ull;
		{
			std::scoped_lock alphaLock(alphaTexMutex_);
			for (const SkinDraw& draw : draws) {
				if (draw.owner == 0 || draw.alphaInfo >= alphaInfos_.size() || draw.shape >= skins_.size())
					continue;
				const AlphaInfoGpu& record = alphaInfos_[draw.alphaInfo];
				const SkinShape& shape = skins_[draw.shape];
				if (record.triangles == 0 || (record.flags & kAlphaFlagHair) == 0u || !shape.live || !shape.twinSamplesOk)
					continue;
				const std::uint32_t mode = draw.alphaInfo < alphaSource_.size() ? (alphaSource_[draw.alphaInfo].flags & kAlphaModeMask) >> kAlphaModeShift : 0u;
				hair.push_back({ &draw, &shape, draw.alphaInfo, record, mode });
				key = (key ^ shape.serial) * 0x100000001B3ull;
				key = (key ^ (static_cast<std::uint64_t>(draw.owner) << 32 | draw.alphaInfo)) * 0x100000001B3ull;
			}
		}
		key |= 1u;  // never 0 (0 = look again)
		if (key == drawCopyKey_)
			return false;
		auto bonesOf = [&](const SkinDraw& a_draw, std::uint32_t a_count) -> const float* {
			const auto it = hairTwinBones_.find(a_draw.shape);
			if (it == hairTwinBones_.end() || a_draw.shape >= skins_.size() || it->second.serial != skins_[a_draw.shape].serial ||
				it->second.matrices.size() != static_cast<std::size_t>(a_count) * 12)
				return nullptr;
			return it->second.matrices.data();
		};
		std::vector<DrawCopy> copies;
		std::vector<std::uint8_t> dropped(hair.size(), 0);
		bool incomplete = false;
		std::uint32_t separate = 0;
		for (std::size_t i = 0; i < hair.size(); ++i) {
			for (std::size_t j = i + 1; j < hair.size(); ++j) {
				const Candidate& a = hair[i];
				const Candidate& b = hair[j];
				if (a.draw->owner != b.draw->owner || a.info == b.info || dropped[i] || dropped[j])
					continue;
				// (A2) The one hair-twin test (ShapeClassify.h HairTwinTest): its counts first (before the bones are looked up).
				if (RayTracingShapeClass::HairTwinTest(a.shape->vertices, a.shape->triangles, a.shape->boneCount, b.shape->vertices, b.shape->triangles,
						b.shape->boneCount, true, nullptr, nullptr, 0, true) == RayTracingShapeClass::TwinTest::DifferentShape)
					continue;
				if (a.draw->x != b.draw->x || a.draw->y != b.draw->y || a.draw->z != b.draw->z)
					continue;
				const float* boneA = bonesOf(*a.draw, a.shape->boneCount);
				const float* boneB = bonesOf(*b.draw, b.shape->boneCount);
				if (!boneA || !boneB) {
					incomplete = true;
					continue;
				}
				if (RayTracingShapeClass::HairTwinTest(a.shape->vertices, a.shape->triangles, a.shape->boneCount, b.shape->vertices, b.shape->triangles,
						b.shape->boneCount, std::memcmp(boneA, boneB, static_cast<std::size_t>(a.shape->boneCount) * 12 * sizeof(float)) == 0,
						a.shape->twinSamples.data(), b.shape->twinSamples.data(), a.shape->twinSamples.size(), true) != RayTracingShapeClass::TwinTest::Twins)
					continue;
				// Different textures or texcoord transforms: two real layers, counted separately (spec section 2.2).
				if (a.record.texture != b.record.texture || std::memcmp(a.record.uvTransform, b.record.uvTransform, sizeof(a.record.uvTransform)) != 0) {
					++separate;
					continue;
				}
				// Which copy keeps the layer (the game composes both copies: the reference's min of the two transmittances):
				//  - one tested only, the other blending: the blending one, and opaqueAbove = the tested copy's threshold (its pass is opaque there);
				//  - else the lower threshold (it passes where the other does; for two blending copies the same 1 - a).
				const std::uint32_t thrA = (a.record.flags >> kAlphaFlagRasterShift) & 0xFFu, thrB = (b.record.flags >> kAlphaFlagRasterShift) & 0xFFu;
				const bool blendA = a.mode == kAlphaModeBlend || a.mode == kAlphaModeTestBlend, blendB = b.mode == kAlphaModeBlend || b.mode == kAlphaModeTestBlend;
				std::size_t keep;
				std::uint32_t opaqueAbove = 0;
				if (blendA != blendB) {
					keep = blendA ? i : j;
					opaqueAbove = std::max(blendA ? thrB : thrA, 1u);
				} else
					keep = thrA <= thrB ? i : j;
				const std::size_t gone = keep == i ? j : i;
				dropped[gone] = 1;
				copies.push_back({ hair[keep].info, hair[gone].info, opaqueAbove });
			}
		}
		drawCopyKey_ = incomplete ? 0 : key;
		alphaRuleStatus_.copiesSeparate = separate;
		if (copies == drawCopies_)
			return false;
		drawCopies_ = std::move(copies);
		return true;
	}

	bool Backend::UpdateFurGroups(const FrameInput& a_input)
	{
		// (R7, specs\spec-r6-r8.md 3.2) Fur shells, from data only: in one character, at least 3 cut-out shapes with the same vertex, triangle and
		// bone counts and the same texture and texcoord transform, whose sampled rest positions differ (distinct layers, not draw copies: R3).
		// Order: the innermost shell is the one whose samples spread least around their own centroid (a shell offset outward along the normals
		// encloses the inner ones). Rule: the group is not traced; if an opaque shape of the same character lies under the innermost shell's
		// samples within the group's thickness (most samples), that body casts the shadow; otherwise the innermost shell is traced solid.
		// Looked at again only when the set of the characters' cut-out draws changes.
		static constexpr std::size_t kMinShells = 3;
		static constexpr float kDistinct = 1.0e-3f;
		static constexpr float kBodySlack = 2.0f;  // game units added to the thickness: the body test uses every n-th vertex, not the surface
		if (!a_input.skinDraws)
			return false;
		const auto& draws = *a_input.skinDraws;
		struct Shell
		{
			std::uint32_t owner, info;
			const SkinShape* shape;
			AlphaInfoGpu record;
		};
		std::vector<Shell> shells;
		std::uint64_t key = 0xC2B2AE3D27D4EB4Full;
		{
			std::scoped_lock alphaLock(alphaTexMutex_);
			for (const SkinDraw& draw : draws) {
				if (draw.owner == 0 || draw.shape >= skins_.size())
					continue;
				const SkinShape& shape = skins_[draw.shape];
				key = (key ^ shape.serial) * 0x100000001B3ull;
				key = (key ^ (static_cast<std::uint64_t>(draw.owner) << 32 | draw.alphaInfo)) * 0x100000001B3ull;
				if (draw.alphaInfo >= alphaInfos_.size() || !shape.live || !shape.twinSamplesOk)
					continue;
				const AlphaInfoGpu& record = alphaInfos_[draw.alphaInfo];
				if (record.triangles == 0)
					continue;
				shells.push_back({ draw.owner, draw.alphaInfo, &shape, record });
			}
		}
		key |= 1u;
		if (key == furKey_)
			return false;
		furKey_ = key;
		FurGroups found;
		std::vector<std::string> lines;
		std::vector<std::uint8_t> used(shells.size(), 0);
		for (std::size_t i = 0; i < shells.size(); ++i) {
			if (used[i])
				continue;
			const Shell& a = shells[i];
			std::vector<std::size_t> group{ i };
			for (std::size_t j = i + 1; j < shells.size(); ++j) {
				const Shell& b = shells[j];
				if (used[j] || b.owner != a.owner || b.info == a.info || b.shape->vertices != a.shape->vertices || b.shape->triangles != a.shape->triangles ||
					b.shape->boneCount != a.shape->boneCount || b.record.texture != a.record.texture ||
					std::memcmp(b.record.uvTransform, a.record.uvTransform, sizeof(a.record.uvTransform)) != 0)
					continue;
				bool distinct = true;  // from every shell already in the group: a draw copy (same samples) is R3's, not a shell
				for (const std::size_t k : group) {
					float delta = 0.0f;
					for (std::size_t s = 0; s < a.shape->twinSamples.size(); ++s)
						delta = std::max(delta, std::abs(shells[k].shape->twinSamples[s] - b.shape->twinSamples[s]));
					distinct = distinct && delta > kDistinct;
				}
				if (distinct)
					group.push_back(j);
			}
			if (group.size() < kMinShells)
				continue;
			for (const std::size_t k : group)
				used[k] = 1;
			auto spread = [&](std::size_t a_k) {
				const auto& s = shells[a_k].shape->twinSamples;
				double c[3] = {};
				for (std::uint32_t v = 0; v < kHairTwinSamples; ++v)
					for (int x = 0; x < 3; ++x)
						c[x] += s[v * 3 + x] / double(kHairTwinSamples);
				double sum = 0.0;
				for (std::uint32_t v = 0; v < kHairTwinSamples; ++v)
					sum += std::sqrt((s[v * 3] - c[0]) * (s[v * 3] - c[0]) + (s[v * 3 + 1] - c[1]) * (s[v * 3 + 1] - c[1]) + (s[v * 3 + 2] - c[2]) * (s[v * 3 + 2] - c[2]));
				return sum;
			};
			std::size_t inner = group[0];
			for (const std::size_t k : group)
				if (spread(k) < spread(inner))
					inner = k;
			// The group's thickness: the largest distance of a sample from its innermost counterpart.
			const auto& in = shells[inner].shape->twinSamples;
			float thickness = 0.0f;
			for (const std::size_t k : group)
				for (std::uint32_t v = 0; v < kHairTwinSamples; ++v) {
					const auto& s = shells[k].shape->twinSamples;
					const float dx = s[v * 3] - in[v * 3], dy = s[v * 3 + 1] - in[v * 3 + 1], dz = s[v * 3 + 2] - in[v * 3 + 2];
					thickness = std::max(thickness, std::sqrt(dx * dx + dy * dy + dz * dz));
				}
			// A body under the innermost shell: an opaque shape of the same character with a rest point within the thickness of most samples.
			const float reach = thickness + kBodySlack;
			std::uint32_t covered = 0;
			{
				std::scoped_lock alphaLock(alphaTexMutex_);
				for (std::uint32_t v = 0; v < kHairTwinSamples; ++v) {
					bool closeBy = false;
					for (const SkinDraw& draw : draws) {
						if (closeBy || draw.owner != a.owner || draw.alphaInfo != UINT32_MAX || draw.shape >= skins_.size())
							continue;
						const auto& body = skins_[draw.shape].bodyPoints;
						for (std::size_t p = 0; p + 2 < body.size() && !closeBy; p += 3) {
							const float dx = body[p] - in[v * 3], dy = body[p + 1] - in[v * 3 + 1], dz = body[p + 2] - in[v * 3 + 2];
							closeBy = dx * dx + dy * dy + dz * dz <= reach * reach;
						}
					}
					covered += closeBy ? 1u : 0u;
				}
			}
			const bool body = covered * 4 >= kHairTwinSamples * 3;
			++found.groups;
			found.shells += static_cast<std::uint32_t>(group.size());
			found.body += body ? 1u : 0u;
			for (const std::size_t k : group)
				(k == inner && !body ? found.solid : found.skip).push_back(shells[k].info);
			lines.push_back(std::format("[RayTracing] (R7) fur shells: character {:06X}, {} shells of {} triangles, thickness {:.2f} u, {}", a.owner, group.size(),
				a.shape->triangles, thickness, body ? "shadowed by the body" : "innermost shell traced solid"));
		}
		if (found == furGroups_)
			return false;
		furGroups_ = std::move(found);
		for (const auto& line : lines)
			logger::info("{}", line);
		return true;
	}

	void Backend::ApplyAlphaRules(const FrameInput& a_input)
	{
		const std::uint32_t rules = a_input.alphaRules & (kAlphaRuleHair | kAlphaRuleClothing | kAlphaRuleWorld | kAlphaRuleFur);
		bool copiesChanged = false;
		if ((rules & kAlphaRuleHair) != 0u) {
			NoteHairTwinBones(a_input);  // frames without Early Prep (PrepareFrame notes them otherwise)
			copiesChanged = UpdateDrawCopies(a_input);
		} else if (!drawCopies_.empty() || drawCopyKey_ != 0) {
			drawCopies_.clear();
			drawCopyKey_ = 0;
			copiesChanged = true;
		}
		// (R7) the fur shell groups (UpdateFurGroups)
		bool furChanged = false;
		if ((rules & kAlphaRuleFur) != 0u)
			furChanged = UpdateFurGroups(a_input);
		else if (furKey_ != 0 || !furGroups_.skip.empty() || !furGroups_.solid.empty()) {
			furGroups_ = {};
			furKey_ = 0;
			furChanged = true;
		}
		std::scoped_lock alphaLock(alphaTexMutex_);
		if (rules == alphaRules_ && !copiesChanged && !furChanged && alphaRulesSeen_ == alphaInfoVersion_)
			return;
		const std::uint32_t separate = alphaRuleStatus_.copiesSeparate;
		AlphaRuleStatus status{};
		status.families = rules;
		status.copiesSeparate = (rules & kAlphaRuleHair) != 0u ? separate : 0u;
		std::unordered_map<std::uint32_t, std::uint32_t> keepAbove;
		std::vector<std::uint32_t> drops;
		for (const DrawCopy& copy : drawCopies_) {
			drops.push_back(copy.drop);
			if (copy.opaqueAbove)
				keepAbove[copy.keep] = copy.opaqueAbove;
		}
		status.drawCopies = static_cast<std::uint32_t>(drops.size());
		status.opaqueAbove = static_cast<std::uint32_t>(keepAbove.size());
		// (R7, spec-r6-r8 3.1) World records: the instance scale of each record (its one instance this frame), for the texel density per world unit.
		std::vector<float> worldScale;
		if ((rules & kAlphaRuleWorld) != 0u && a_input.instances) {
			worldScale.assign(alphaInfos_.size(), 0.0f);
			for (const Instance& instance : *a_input.instances) {
				if (instance.alphaInfo >= worldScale.size() || instance.category == kCategoryCharacter)
					continue;
				const float(&m)[3][3] = instance.m;
				const double det = double(m[0][0]) * (double(m[1][1]) * m[2][2] - double(m[1][2]) * m[2][1]) - double(m[0][1]) * (double(m[1][0]) * m[2][2] - double(m[1][2]) * m[2][0]) +
				                   double(m[0][2]) * (double(m[1][0]) * m[2][1] - double(m[1][1]) * m[2][0]);
				const double s = std::cbrt(std::abs(det));
				if (std::isfinite(s) && s > 1e-4)
					worldScale[instance.alphaInfo] = static_cast<float>(s);
			}
		}
		const bool furManaged = ((rules | alphaRules_) & kAlphaRuleFur) != 0u;
		status.furGroups = furGroups_.groups;
		status.furShells = furGroups_.shells;
		status.furBody = furGroups_.body;
		status.furSolid = static_cast<std::uint32_t>(furGroups_.solid.size());
		bool changed = false;
		for (std::size_t slot = 0; slot < alphaInfos_.size() && slot < alphaSource_.size(); ++slot) {
			AlphaInfoGpu& info = alphaInfos_[slot];
			const AlphaRuleSource& source = alphaSource_[slot];
			if (info.triangles == 0)
				continue;
			if ((source.flags & kAlphaFlagCharacter) == 0u) {
				// World records never take a mode (their BLASes lack NO_DUPLICATE_ANYHIT_INVOCATION: spec-r3-r5 1.4). (R7) Under Foliage and Fur they carry
				// the new binary rule (bit 7) and their texel density per world unit: the BLAS's median texcoords per mesh unit x the material's
				// texcoord scale / the instance scale.
				std::uint32_t bits = 0;
				// (R7 Q8) Under the world rule the record reads its texture's 1024 copy once made (queued here); otherwise, and without the rule,
				// exactly what CreateAlphaInfoAt gave it (the 256 layer and the source's size / mips: the old arm unchanged).
				if (source.texture < alphaTextures_.size() && alphaTextures_[source.texture].live) {
					AlphaTextureEntry& tex = alphaTextures_[source.texture];
					const bool fine = (rules & kAlphaRuleWorld) != 0u && tex.fineReady;
					if ((rules & kAlphaRuleWorld) != 0u && !tex.fineReady && !tex.fineWanted && !tex.fineFailed && tex.sourceSize > kAlphaLayerSize) {
						tex.fineWanted = true;
						fineCopyQueue_.push_back(source.texture);
					}
					const std::uint32_t texture = fine ? tex.fineSlot : tex.gpuIndex;
					const float size = static_cast<float>(fine ? tex.fineSize : tex.sourceSize);
					const float levels = static_cast<float>(fine ? tex.fineMips : tex.sourceMips);
					if (texture != info.texture || size != info.textureSize || levels != info.textureLevels) {
						info.texture = texture;
						info.textureSize = size;
						info.textureLevels = levels;
						changed = true;
					}
					status.worldFine += fine && (rules & kAlphaRuleWorld) != 0u ? 1u : 0u;
				}
				if ((rules & kAlphaRuleWorld) != 0u) {
					const float uvScale = std::sqrt(std::abs(info.uvTransform[2] * info.uvTransform[3]));
					float instanceScale = slot < worldScale.size() ? worldScale[slot] : 0.0f;
					if (instanceScale <= 0.0f) {
						++status.worldNoInstance;
						instanceScale = 1.0f;
					}
					const std::uint32_t density = RayTracingSheets::DensityByte(source.uvPerUnit * uvScale / instanceScale);
					status.worldDensityUnknown += density == 0u ? 1u : 0u;
					status.worldCopies += (info.texture & kAlphaFallbackBit) != 0u ? 1u : 0u;
					++status.worldRecords;
					bits = kAlphaFlagR7 | (density << kAlphaDensityShift);
				}
				const std::uint32_t flags = (info.flags & ~kAlphaRuleBits) | bits;
				if (flags != info.flags) {
					info.flags = flags;
					changed = true;
				}
				continue;
			}
			const bool hair = (source.flags & kAlphaFlagHair) != 0u;
			const bool on = (rules & (hair ? kAlphaRuleHair : kAlphaRuleClothing)) != 0u;
			const SkinShape* shape = source.skin < skins_.size() && skins_[source.skin].live && skins_[source.skin].serial == source.serial ? &skins_[source.skin] : nullptr;
			std::uint32_t bits = 0;
			// (R3 step 1, tools\dxrdup on driver 621.47) The product over a ray's layers needs each triangle reported once per ray. The DXR spec words
			// NO_DUPLICATE_ANYHIT_INVOCATION for any-hit shaders; for inline RayQuery candidates it held in all 120 measured cases (without the flag
			// ~40 % of rays through long hair cards met a triangle twice). Only character records, whose cut-out BLAS carries the flag
			// (kSkinCutoutGeometryFlags), are ever given a mode: a measured driver behaviour, not a spec guarantee.
			if (on && shape) {
				std::uint32_t mode = (source.flags & kAlphaModeMask) >> kAlphaModeShift;
				if (mode == 0u) {
					mode = kAlphaModeTest;  // recordings made before R3: the capture did not say whether the material blends
					++status.blendUnknown;
				}
				++status.modes[mode];
				bits |= mode << kAlphaModeShift;
				if (!hair && mode != kAlphaModeTest)
					bits |= kAlphaFlagSheer;
				const float scale = std::sqrt(std::abs(info.uvTransform[2] * info.uvTransform[3]));
				const std::uint32_t density = RayTracingSheets::DensityByte(shape->uvPerUnit * scale);
				status.densityUnknown += density == 0u ? 1u : 0u;
				bits |= density << kAlphaDensityShift;
				if (hair) {
					++status.hairRecords;
					status.hairTriangles += shape->triangles;
					status.sheetPaired += shape->sheetPaired;
					status.sheetDuplicates += shape->sheetDuplicates;
					if (std::find(drops.begin(), drops.end(), static_cast<std::uint32_t>(slot)) != drops.end())
						bits |= kAlphaFlagShadowTwin;  // the dropped draw copy: shadow rays skip it
					if (const auto it = keepAbove.find(static_cast<std::uint32_t>(slot)); it != keepAbove.end())
						bits |= std::min(it->second, 255u) << kAlphaOpaqueAboveShift;
				} else
					++status.clothRecords;
			}
			// (R7, spec-r6-r8 3.2) A fur shell: never blocks (bit 3), or the innermost shell without a body under it, solid (bit 6); no mode (the
			// group's rule replaces R4's for these records).
			if ((rules & kAlphaRuleFur) != 0u) {
				const auto s = static_cast<std::uint32_t>(slot);
				if (std::find(furGroups_.skip.begin(), furGroups_.skip.end(), s) != furGroups_.skip.end())
					bits = kAlphaFlagR7 | kAlphaFlagShadowTwin;
				else if (std::find(furGroups_.solid.begin(), furGroups_.solid.end(), s) != furGroups_.solid.end())
					bits = kAlphaFlagR7 | kAlphaFlagR7Solid;
			}
			// Bit 3 is this rule's on hair records, except where the replay-only R100 policy (DetectHairTwins) flagged the record.
			const bool policyOwns = std::find(hairTwinFlagged_.begin(), hairTwinFlagged_.end(), static_cast<std::uint32_t>(slot)) != hairTwinFlagged_.end();
			const std::uint32_t managed = kAlphaRuleBits | ((hair && !policyOwns) || (!hair && furManaged) ? kAlphaFlagShadowTwin : 0u);
			const std::uint32_t flags = (info.flags & ~managed) | bits;
			if (flags != info.flags) {
				info.flags = flags;
				changed = true;
			}
		}
		if (changed)
			++alphaInfoVersion_;  // every context uploads its copy again
		alphaRules_ = rules;
		alphaRulesSeen_ = alphaInfoVersion_;
		fineRule_ = (rules & kAlphaRuleWorld) != 0u;  // (R7 Q8)
		status.finePending = static_cast<std::uint32_t>(fineCopyQueue_.size());
		status.fineRefused = fineRefused_;
		status.fineBytes = fineBytes_;
		alphaRuleStatus_ = status;
	}
}
