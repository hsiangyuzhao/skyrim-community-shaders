// (53v; S1.2, spec-rt-refactor-2026-12.md section 1.3 / section 3.1) The published skinned-normals buffer: its one owner (Backend::CharacterNormals)
// and all of its code, moved here verbatim from Backend.cpp (the TLAS loop's per-instance / per-member entries, the buffer growth and table,
// the per-context staging, the release) and BackendSkin.cpp (the record pass). Layout: CharacterNormalsLayout.h. Behaviour unchanged (pure move).

#include "Backend.h"

#include <algorithm>
#include <bit>
#include <cstring>

namespace RayTracingRT
{
	namespace
	{
		/// The record pass's barriers (BackendSkin.cpp SkinTransition's body).
		D3D12_RESOURCE_BARRIER SkinTransition(ID3D12Resource* a_resource, D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after)
		{
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = a_resource;
			barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barrier.Transition.StateBefore = a_before;
			barrier.Transition.StateAfter = a_after;
			return barrier;
		}

		constexpr std::uint32_t kSkinGroupSize = 64;  // SkinCharactersCS numthreads (BackendSkin.cpp)
	}

	void Backend::NormalsBegin(const FrameInput& a_input, std::uint32_t a_charBase)
	{
		// (53v) This frame's table starts at the first character instance; the records are wanted only when the frame asks and the pass exists.
		auto& n = normals_;
		n.wanted = a_input.characterNormals && n.pipeline && SkinAvailable();
		n.jobs.clear();
		n.table.clear();
		n.charBase = a_charBase;
		n.inst.clear();
		n.members.clear();
		n.frameRecords = 0;
		skinStats_.surfaceGroupsLastFrame = skinStats_.surfaceGroupsMissingLastFrame = 0;
	}

	void Backend::NormalsAlphaInstance()
	{
		if (normals_.wanted) {
			normals_.inst.push_back(UINT32_MAX);
			normals_.inst.push_back(0);
		}
	}

	void Backend::NormalsGroup(const SkinGroupInstance& a_group, const std::vector<SkinDraw>& a_draws)
	{
		auto& n = normals_;
		if (!n.wanted)
			return;
		// (53v) One member entry per geometry (CommittedGeometryIndex = the build's member order, as the attribute entries above); a member
		// without normals (or not skinned yet) has none. A held BLAS: none at all.
		const bool listed = !a_group.held && a_group.members > 0 && static_cast<std::size_t>(a_group.firstMember) + a_group.members <= skinGroupMembers_.size();
		n.inst.push_back(listed ? static_cast<std::uint32_t>(n.members.size() / 2) : UINT32_MAX);
		n.inst.push_back(listed ? a_group.members : 0u);
		bool any = false;
		for (std::uint32_t m = 0; listed && m < a_group.members; ++m) {
			const std::uint32_t d = skinGroupMembers_[a_group.firstMember + m];
			std::uint32_t base = 0, triangles = 0;
			if (d < a_draws.size() && a_draws[d].shape < skins_.size()) {
				const auto& member = skins_[a_draws[d].shape];
				if (member.live && member.uploaded && member.skinned && member.normals && member.output.Valid() && member.index.Valid()) {
					base = static_cast<std::uint32_t>(n.frameRecords);
					triangles = member.triangles;
					n.jobs.push_back(SurfaceJob{ a_draws[d].shape, base });
					n.frameRecords += member.triangles;
					any = true;
				}
			}
			n.members.push_back(base);
			n.members.push_back(triangles);
		}
		++(any ? skinStats_.surfaceGroupsLastFrame : skinStats_.surfaceGroupsMissingLastFrame);
	}

	void Backend::NormalsPublish(ID3D12GraphicsCommandList4* a_list)
	{
		auto& n = normals_;
		// (53v) The record buffer at this frame's size (grown in powers of two; the old one retires behind the fence), then the table: [0] (first
		// character instance, character instances), the instance entries (member entry made absolute), the member entries.
		skinStats_.surfaceTrianglesLastFrame = 0;
		if (n.wanted) {
			const std::uint64_t surfRecords = n.frameRecords;
			if (surfRecords > 0 && (!n.records || n.capacity < surfRecords)) {
				if (n.records) {
					Retire(n.records, n.capacity * kCharSurfRecordBytes, &skinStats_.surfaceBytes);
					n.records.Reset();
					n.capacity = 0;
				}
				const std::uint64_t count = std::bit_ceil(std::max<std::uint64_t>(surfRecords, CharacterNormalsLayout::kMinCapacity));
				n.records = count <= kCharSurfMaxRecords ? CreateBuffer(count * kCharSurfRecordBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true) : nullptr;
				if (n.records) {
					n.records->SetName(L"CS RayTracing character surface records");
					n.capacity = count;
					skinStats_.surfaceBytes += count * kCharSurfRecordBytes;
				}
			}
			if (!n.records || n.capacity < surfRecords) {
				n.jobs.clear();  // no records this frame: every member reads "none"
				for (std::size_t k = 1; k < n.members.size(); k += 2)
					n.members[k] = 0;
			} else
				skinStats_.surfaceTrianglesLastFrame = surfRecords;
			const std::uint32_t chars = static_cast<std::uint32_t>(n.inst.size() / 2);
			n.table.reserve(2 + n.inst.size() + n.members.size());
			n.table.push_back(n.charBase);
			n.table.push_back(chars);
			for (std::size_t k = 0; k < n.inst.size(); k += 2) {
				n.table.push_back(n.inst[k] == UINT32_MAX ? UINT32_MAX : n.inst[k] + 1 + chars);
				n.table.push_back(n.inst[k + 1]);
			}
			n.table.insert(n.table.end(), n.members.begin(), n.members.end());
			RecordSkinSurfaces(a_list);
		}
	}

	void Backend::NormalsRelease()
	{
		normals_.pipeline.Reset();
		normals_.records.Reset();
		normals_.capacity = 0;
		normals_.jobs.clear();
		normals_.table.clear();
	}

	void Backend::RecordSkinSurfaces(ID3D12GraphicsCommandList4* a_list)
	{
		// (53v) Smooth-Surface Ray Start: one SkinSurfaceCS dispatch per job (a merged character's member shape with normals) into its records,
		// from the shape's skinned output (the pose its merged BLAS holds: skinned this frame or kept) and its indices. Both pools stay shader
		// resources (the skinning and the builds put them back); the record buffer goes to UAV and back.
		if (!normals_.wanted || normals_.jobs.empty() || !normals_.pipeline || !skinRootSignature_ || !normals_.records)
			return;
		auto toUav = SkinTransition(normals_.records.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		a_list->ResourceBarrier(1, &toUav);
		a_list->SetComputeRootSignature(skinRootSignature_.Get());
		a_list->SetPipelineState(normals_.pipeline.Get());
		const D3D12_GPU_VIRTUAL_ADDRESS surface = normals_.records->GetGPUVirtualAddress();
		for (const auto& job : normals_.jobs) {
			const auto& shape = skins_[job.shape];
			const std::uint32_t constants[4] = { shape.triangles, job.base, 0u, shape.vertices };
			a_list->SetComputeRoot32BitConstants(0, 4, constants, 0);
			a_list->SetComputeRootShaderResourceView(1, skinStaticPool_.Address(shape.index));
			a_list->SetComputeRootShaderResourceView(2, skinOutputPool_.Address(shape.output));
			a_list->SetComputeRootUnorderedAccessView(3, surface);
			a_list->Dispatch((shape.triangles + kSkinGroupSize - 1) / kSkinGroupSize, 1, 1);
		}
		auto back = SkinTransition(normals_.records.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
		a_list->ResourceBarrier(1, &back);
	}

	void Backend::StageNullCharSurface()
	{
		if (!stagingHeap_ || !device_)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC nullRaw{};
		nullRaw.Format = DXGI_FORMAT_R32_TYPELESS;
		nullRaw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		nullRaw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		nullRaw.Buffer.NumElements = 1;
		nullRaw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		device_->CreateShaderResourceView(nullptr, &nullRaw, StagingCpu(kDynPointCharSurf));
		device_->CreateShaderResourceView(nullptr, &nullRaw, StagingCpu(kDynPointCharTable));
	}

	void Backend::StageCharSurface(CommandContext& a_context)
	{
		// (53v) Smooth-Surface Ray Start: this frame's character surface table into the context's upload buffer (the context is recorded only once
		// its last submission completed), its raw SRV and the record buffer's into the staging slots t13 / t12; PublishDescriptors copies them into
		// the block. No table (not wanted, no character): null views (the shader reads 0 characters: the 53u own-body ray).
		if (!normals_.wanted || normals_.table.size() < 2 || !normals_.records) {
			StageNullCharSurface();
			return;
		}
		const std::uint32_t entries = static_cast<std::uint32_t>(normals_.table.size());
		if (!a_context.charSurfTableBuffer || !a_context.charSurfTableMapped || a_context.charSurfTableCapacity < entries) {
			if (a_context.charSurfTableBuffer) {
				if (a_context.charSurfTableMapped)
					a_context.charSurfTableBuffer->Unmap(0, nullptr);
				Retire(a_context.charSurfTableBuffer, 0, nullptr);
			}
			a_context.charSurfTableBuffer.Reset();
			a_context.charSurfTableMapped = nullptr;
			a_context.charSurfTableCapacity = 0;
			const std::uint32_t capacity = std::bit_ceil(std::max(entries, 4096u));
			auto buffer = CreateBuffer(static_cast<std::uint64_t>(capacity) * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
			void* mapped = nullptr;
			if (!buffer || FAILED(buffer->Map(0, nullptr, &mapped)) || !mapped) {
				StageNullCharSurface();
				return;
			}
			buffer->SetName(L"CS RayTracing character surface table");
			a_context.charSurfTableBuffer = buffer;
			a_context.charSurfTableMapped = mapped;
			a_context.charSurfTableCapacity = capacity;
		}
		std::memcpy(a_context.charSurfTableMapped, normals_.table.data(), static_cast<std::size_t>(entries) * 4);
		D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
		raw.Format = DXGI_FORMAT_R32_TYPELESS;
		raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		raw.Buffer.NumElements = entries;
		device_->CreateShaderResourceView(a_context.charSurfTableBuffer.Get(), &raw, StagingCpu(kDynPointCharTable));
		raw.Buffer.NumElements = static_cast<UINT>(normals_.capacity * (kCharSurfRecordBytes / 4));
		device_->CreateShaderResourceView(normals_.records.Get(), &raw, StagingCpu(kDynPointCharSurf));
	}

}
