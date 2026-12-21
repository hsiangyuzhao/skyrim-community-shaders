// (53v; S1.2, spec-rt-refactor-2026-12.md section 1.3 / section 3.1) The published skinned-normals buffer: its one owner (Backend::CharacterNormals)
// and all of its code, moved here verbatim from Backend.cpp (the TLAS loop's per-instance / per-member entries, the buffer growth and table,
// the per-context staging, the release) and BackendSkin.cpp (the record pass). Layout: CharacterNormalsLayout.h. Behaviour unchanged (pure move).

// (S1.2 review) Also the record pipeline's creation, the counters (NormalsStats, moved from SkinStats) and the per-context table buffer
// (CommandContext::normalsTable). SkinTransition / kSkinGroupSize are Backend members shared with BackendSkin.cpp. Known remaining copies,
// for R1 (moving them changes DXIL or is HLSL): SkinCharactersCS.hlsl's OctDecode and record-size literal 32u; the literals 8u / 32u /
// 0xFFFFFFFFu in CharacterNormals.hlsli.

#include "Backend.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <format>

// (53v) Generated at build time from Shaders/SkinCharactersCS.hlsl with SKIN_SURFACE (CMakeLists.txt): the surface record pass.
#include "RayTracing/SkinSurfaceCS.dxil.h"

namespace RayTracingRT
{
	void Backend::NormalsCreatePipeline(D3D12_COMPUTE_PIPELINE_STATE_DESC a_desc)
	{
		// (53v) The surface record pass (the skinning root signature): not fatal (characters are then traced without their smooth start).
		a_desc.CS.pShaderBytecode = g_SkinSurfaceCS;
		a_desc.CS.BytecodeLength = sizeof(g_SkinSurfaceCS);
		HRESULT hr;
		if (FAILED(hr = CreatePso(a_desc, normals_.pipeline, "normals_.pipeline"))) {
			normals_.pipeline.Reset();
			logger::warn("[RayTracing] Characters: the surface record shader was rejected by the driver ({}); Own Body: Smooth-Surface Ray Start unavailable",
				std::format("0x{:08X}", static_cast<std::uint32_t>(hr)));
		}
	}

	void Backend::NormalsReleaseContext(CommandContext& a_context)
	{
		if (a_context.normalsTable.buffer && a_context.normalsTable.mapped)
			a_context.normalsTable.buffer->Unmap(0, nullptr);  // (53v)
	}

	void Backend::NormalsBegin(const FrameInput& a_input, std::uint32_t a_charBase)
	{
		// (53v) This frame's table starts at the first character instance; the records are wanted only when the frame asks and the pass exists.
		auto& n = normals_;
		// (U1-1) The table carries the deformation versions, so it is made whenever the frame asks, also without the record pass (then no geometry
		// has a record). Under the new rules the frame always asks while a character is drawn (RayTracing: NewRayStart), no setting involved.
		n.wanted = a_input.characterNormals && SkinAvailable();
		// (U1-2) The cut-out shapes' records have one reader, the receiving surface's entry (SurfaceHit.hlsli): compiled into the new rules' twins and
		// asked only while the rules word (Params.y >> 10 of the sun and the point trace) carries kRulesRayStart and kRulesCharTable
		// (RayOriginTable.hlsli bits 10 / 11). Under the old rules, or with the character table off, nothing reads them: not made.
		constexpr std::uint32_t kEntryRules = (1u << 10u) | (1u << 11u);
		const auto entryAsked = [&](float a_paramsY) { return ((static_cast<std::uint32_t>(a_paramsY) >> 10u) & kEntryRules) == kEntryRules; };
		n.cutoutRecords = n.wanted && (((a_input.sun || a_input.charProbe) && entryAsked(a_input.constants.params[1])) ||
		                                  (a_input.pointLights && entryAsked(a_input.pointLights->constants.params[1])));
		n.jobs.clear();
		n.table.clear();
		n.charBase = a_charBase;
		n.inst.clear();
		n.members.clear();
		n.versionInst.clear();  // (U1-1)
		n.versions.clear();
		n.versionBoundMax = 0.0f;
		n.versionWeightMax = 0.0f;  // (54r F1)
		skinStats_.versionGeometriesLastFrame = skinStats_.versionStaleLastFrame = skinStats_.versionUnboundLastFrame = 0;
		n.frameRecords = 0;
		normals_.stats.surfaceGroupsLastFrame = normals_.stats.surfaceGroupsMissingLastFrame = 0;
		normals_.stats.surfaceCutoutShapesLastFrame = 0;
		normals_.stats.surfaceCutoutTrianglesLastFrame = 0;
	}

	void Backend::NormalsAlphaInstance(const SkinVersion& a_version, SkinHandle a_shape)
	{
		auto& n = normals_;
		std::uint32_t firstRecord = 0;  // + 1; 0 = none
		if (n.wanted) {
			n.inst.push_back(UINT32_MAX);  // no member entry: a reader of the merged characters' records (the smooth start) never meets a cut-out
			n.inst.push_back(0);
			// (U1-1) Its one geometry's version (a shape with a BLAS of its own).
			n.versionInst.push_back(static_cast<std::uint32_t>(n.versions.size() / CharacterNormalsLayout::kVersionWords));
			n.versionInst.push_back(1u);
			// (U1-2) Its surface records (the receiving surface's geometric normal comes from the triangle the BLAS holds: a cut-out receiver --
			// a hair card, lace -- has one too): a record job like a merged member's, found through its version entry (the fourth word).
			if (n.cutoutRecords && n.pipeline && a_shape < skins_.size()) {
				const auto& shape = skins_[a_shape];
				if (shape.live && shape.uploaded && shape.skinned && shape.normals && shape.TracedReady()) {
					firstRecord = static_cast<std::uint32_t>(n.frameRecords) + 1u;
					n.jobs.push_back(SurfaceJob{ a_shape, static_cast<std::uint32_t>(n.frameRecords) });
					n.frameRecords += shape.TracedTriangles();
					++n.stats.surfaceCutoutShapesLastFrame;
					n.stats.surfaceCutoutTrianglesLastFrame += shape.TracedTriangles();
				}
			}
		}
		NormalsVersion(a_version, firstRecord);
	}

	void Backend::NormalsVersion(const SkinVersion& a_version, std::uint32_t a_firstRecord)
	{
		// (U1-1) One geometry's version entry (CharacterNormalsLayout.h) and the diagnostics' counts (made with or without the table).
		// (54r F3) Current / bounded: THE rule the shaders read the entry with (Shaders/CharVersionRule.hlsli, included by the layout header);
		// the bound is the version function's (PublishedVersion: the pose's part plus the morph's).
		std::uint32_t boundBits = CharacterNormalsLayout::kVersionNoBound;
		if (a_version.bound >= 0.0f)
			std::memcpy(&boundBits, &a_version.bound, sizeof(boundBits));
		const bool current = CHAR_VERSION_CURRENT(a_version.poseFrame, a_version.morphFrame, skinFrame_);
		const bool bound = CHAR_VERSION_BOUNDED(a_version.poseFrame, a_version.morphFrame, skinFrame_, boundBits);
		++skinStats_.versionGeometriesLastFrame;
		skinStats_.versionStaleLastFrame += current ? 0u : 1u;
		skinStats_.versionUnboundLastFrame += (current || bound) ? 0u : 1u;
		if (CHAR_VERSION_TAKES_BOUND(a_version.poseFrame, a_version.morphFrame, skinFrame_, boundBits))  // (F2-D) a current one's lift too
			normals_.versionBoundMax = std::max(normals_.versionBoundMax, a_version.bound);  // the widest search a reader needs
		// (54r F1) The weight term as the reader decodes it (rounded up), and the largest of the frame (the readers' search window).
		const std::uint32_t weightCode = CharacterNormalsLayout::WeightCode(a_version.weightErr);
		normals_.versionWeightMax = std::max(normals_.versionWeightMax, CharacterNormalsLayout::WeightDecode(weightCode));
		if (!normals_.wanted)
			return;
		normals_.versions.push_back(a_version.poseFrame);
		normals_.versions.push_back(a_version.morphFrame);
		normals_.versions.push_back(boundBits);
		// (U1-2) A cut-out shape's first surface record + 1 (0: none; a merged member's are in its member entry); (F2-D) the skin bit and (54r F1)
		// the weight code above it.
		normals_.versions.push_back((a_firstRecord & CHAR_VERSION_RECORD_MASK) | (a_version.skin ? CHAR_VERSION_SKIN_BIT : 0u) | (weightCode << CHAR_WEIGHT_CODE_SHIFT));
		// (F6-2) The fifth word: the geometry's flags (CHAR_VERSION_HEAD_SKIN_BIT); the sixth: 0 (the entry stays uint2-aligned).
		normals_.versions.push_back(a_version.headSkin ? CHAR_VERSION_HEAD_SKIN_BIT : 0u);
		normals_.versions.push_back(0u);

	}

	void Backend::NormalsGroup(const SkinGroupInstance& a_group, const std::vector<SkinDraw>& a_draws)
	{
		auto& n = normals_;
		// (U1-1) The versions of the geometries its BLAS holds (RecordSkinning made them; a held BLAS has them too: it has no records, not no version).
		const bool versioned = static_cast<std::size_t>(a_group.firstVersion) + a_group.versions <= skinGroupVersions_.size();
		if (n.wanted) {
			n.versionInst.push_back(static_cast<std::uint32_t>(n.versions.size() / CharacterNormalsLayout::kVersionWords));
			n.versionInst.push_back(versioned ? a_group.versions : 0u);
		}
		for (std::uint32_t g = 0; versioned && g < a_group.versions; ++g)
			NormalsVersion(skinGroupVersions_[a_group.firstVersion + g]);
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
				if (n.pipeline && member.live && member.uploaded && member.skinned && member.normals && member.TracedReady()) {
					base = static_cast<std::uint32_t>(n.frameRecords);
					triangles = member.TracedTriangles();  // (54n E) one record per sub-triangle when tessellated
					n.jobs.push_back(SurfaceJob{ a_draws[d].shape, base });
					n.frameRecords += member.TracedTriangles();
					any = true;
				}
			}
			n.members.push_back(base);
			n.members.push_back(triangles);
		}
		++(any ? normals_.stats.surfaceGroupsLastFrame : normals_.stats.surfaceGroupsMissingLastFrame);
	}

	void Backend::NormalsPublish(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context)
	{
		auto& n = normals_;
		// (53v) The record buffer at this frame's size (grown in powers of two; the old one retires behind the fence), then the table: [0] (first
		// character instance, character instances), the instance entries (member entry made absolute), the member entries.
		normals_.stats.surfaceTrianglesLastFrame = 0;
		mergedSurfaceOff_.clear();  // (S1.4a fix SF3) the reason describes this frame's surface pass only (none: no reason)
		if (n.wanted) {
			const std::uint64_t surfRecords = n.frameRecords;
			if (surfRecords > 0 && (!n.records || n.capacity < surfRecords)) {
				if (n.records) {
					Retire(n.records, n.capacity * kCharSurfRecordBytes, &normals_.stats.surfaceBytes);
					n.records.Reset();
					n.capacity = 0;
				}
				const std::uint64_t count = std::bit_ceil(std::max<std::uint64_t>(surfRecords, CharacterNormalsLayout::kMinCapacity));
				n.records = count <= kCharSurfMaxRecords ? CreateBuffer(count * kCharSurfRecordBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, true) : nullptr;
				if (n.records) {
					n.records->SetName(L"CS RayTracing character surface records");
					n.capacity = count;
					normals_.stats.surfaceBytes += count * kCharSurfRecordBytes;
				}
			}
			if (!n.records || n.capacity < surfRecords) {
				n.jobs.clear();  // no records this frame: every member reads "none"
				for (std::size_t k = 1; k < n.members.size(); k += 2)
					n.members[k] = 0;
				for (std::size_t k = 3; k < n.versions.size(); k += CharacterNormalsLayout::kVersionWords)
					n.versions[k] &= ~CHAR_VERSION_RECORD_MASK;  // (U1-2) ... and every cut-out shape ((54r F1) its weight code stays)
			} else
				normals_.stats.surfaceTrianglesLastFrame = surfRecords;
			const std::uint32_t chars = static_cast<std::uint32_t>(n.inst.size() / 2);
			// (U1-1) The versions lie between the instance entries and the member entries (CharacterNormalsLayout.h): the version header, an entry
			// per character instance, the version list. A reader of the records alone follows the instance entries' absolute member index as before.
			const std::uint32_t versionFirst = 3 + 2 * chars;  // in uint2 entries
			const std::uint32_t memberFirst = versionFirst + static_cast<std::uint32_t>(n.versions.size() / 2);
			n.table.reserve(2 * static_cast<std::size_t>(memberFirst) + n.members.size());
			n.table.push_back(n.charBase);
			n.table.push_back(chars);
			for (std::size_t k = 0; k < n.inst.size(); k += 2) {
				n.table.push_back(n.inst[k] == UINT32_MAX ? UINT32_MAX : n.inst[k] + memberFirst);
				n.table.push_back(n.inst[k + 1]);
			}
			n.table.push_back(skinFrame_);
			n.table.push_back(skinVersionsAssumed_ ? CharacterNormalsLayout::kVersionFlagAssumed : 0u);
			std::uint32_t boundMaxBits = 0;
			std::memcpy(&boundMaxBits, &n.versionBoundMax, sizeof(boundMaxBits));
			n.table.push_back(boundMaxBits);
			std::uint32_t weightMaxBits = 0;  // (54r F1) the largest weight term published: the readers' search window
			std::memcpy(&weightMaxBits, &n.versionWeightMax, sizeof(weightMaxBits));
			n.table.push_back(weightMaxBits);
			for (std::size_t k = 0; k < n.versionInst.size(); k += 2) {
				n.table.push_back(versionFirst + n.versionInst[k] * (CharacterNormalsLayout::kVersionWords / 2));
				n.table.push_back(n.versionInst[k + 1]);
			}
			n.table.insert(n.table.end(), n.versions.begin(), n.versions.end());
			n.table.insert(n.table.end(), n.members.begin(), n.members.end());
			RecordSkinSurfaces(a_list, a_context);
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

	void Backend::RecordSkinSurfaces(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context)
	{
		// (53v) Smooth-Surface Ray Start: one SkinSurfaceCS dispatch per job (a merged character's member shape with normals) into its records,
		// from the shape's skinned output (the pose its merged BLAS holds: skinned this frame or kept) and its indices. Both pools stay shader
		// resources (the skinning and the builds put them back); the record buffer goes to UAV and back.
		if (!normals_.wanted || normals_.jobs.empty() || !normals_.pipeline || !skinRootSignature_ || !normals_.records)
			return;
		auto toUav = SkinTransition(normals_.records.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
		a_list->ResourceBarrier(1, &toUav);
		const D3D12_GPU_VIRTUAL_ADDRESS surface = normals_.records->GetGPUVirtualAddress();
		// (S1.4a C4) Merged Skin Dispatch: one row per job, one dispatch (per 65 535 groups; SkinMergedCS.hlsl SKIN_SURFACE). The per-shape path
		// below for the switch and as the fallback.
		bool merged = false;
		if (mergedSkin_ && surfaceMergedPipeline_) {
			std::uint32_t groups = 0;
			for (const auto& job : normals_.jobs)
				groups += (skins_[job.shape].TracedTriangles() + kSkinGroupSize - 1) / kSkinGroupSize;
			const std::uint64_t rowsOffset = (static_cast<std::uint64_t>(groups) * 4 + 255) & ~255ull;
			const std::uint64_t tableBytes = rowsOffset + normals_.jobs.size() * 48;
			D3D12_GPU_DESCRIPTOR_HANDLE table{};
			if (WriteSkinMergedDescriptors(a_context, SkinMergedRange::Surface, table, mergedSurfaceOff_) &&
				EnsureSkinTable(a_context.surfaceTable, a_context.surfaceTableMapped, a_context.surfaceTableCapacity, tableBytes, L"CS RayTracing merged surface table")) {
				auto* groupRows = static_cast<std::uint32_t*>(a_context.surfaceTableMapped);
				auto* rows = reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(a_context.surfaceTableMapped) + rowsOffset);
				std::uint32_t row = 0, firstGroup = 0;
				for (const auto& job : normals_.jobs) {
					const auto& shape = skins_[job.shape];
					const std::uint32_t jobGroups = (shape.TracedTriangles() + kSkinGroupSize - 1) / kSkinGroupSize;
					const std::uint32_t r[12] = { shape.TracedTriangles(), job.base, 0u, shape.TracedVertices(), shape.TracedIndex().block,
						static_cast<std::uint32_t>(shape.TracedIndex().offset), shape.TracedOutput().block, static_cast<std::uint32_t>(shape.TracedOutput().offset), firstGroup, 0u, 0u, 0u };
					std::memcpy(rows + static_cast<std::size_t>(row) * 12, r, sizeof(r));
					for (std::uint32_t g = 0; g < jobGroups; ++g)
						groupRows[firstGroup + g] = row;
					firstGroup += jobGroups;
					++row;
				}
				ID3D12DescriptorHeap* heaps[] = { descriptorHeap_.Get() };
				a_list->SetDescriptorHeaps(1, heaps);
				a_list->SetComputeRootSignature(skinMergedRootSignature_.Get());
				a_list->SetPipelineState(surfaceMergedPipeline_.Get());
				a_list->SetComputeRootShaderResourceView(1, a_context.surfaceTable->GetGPUVirtualAddress());  // t1 unused here
				a_list->SetComputeRootShaderResourceView(2, a_context.surfaceTable->GetGPUVirtualAddress());
				a_list->SetComputeRootDescriptorTable(3, table);
				a_list->SetComputeRootUnorderedAccessView(4, surface);
				for (std::uint32_t base = 0; base < groups; base += kSkinMergedMaxGroups) {
					const std::uint32_t constants[4] = { base, 0u, static_cast<std::uint32_t>(rowsOffset), 0u };
					a_list->SetComputeRoot32BitConstants(0, 4, constants, 0);
					a_list->Dispatch(std::min(groups - base, kSkinMergedMaxGroups), 1, 1);
				}
				merged = true;
			} else if (mergedSurfaceOff_.empty())
				mergedSurfaceOff_ = "its surface table could not be created this frame";
		}
		if (!merged) {
			a_list->SetComputeRootSignature(skinRootSignature_.Get());
			a_list->SetPipelineState(normals_.pipeline.Get());
			for (const auto& job : normals_.jobs) {
				const auto& shape = skins_[job.shape];
				const std::uint32_t constants[4] = { shape.TracedTriangles(), job.base, 0u, shape.TracedVertices() };  // (54n E)
				a_list->SetComputeRoot32BitConstants(0, 4, constants, 0);
				a_list->SetComputeRootShaderResourceView(1, skinStaticPool_.Address(shape.TracedIndex()));
				a_list->SetComputeRootShaderResourceView(2, skinOutputPool_.Address(shape.TracedOutput()));
				a_list->SetComputeRootUnorderedAccessView(3, surface);
				a_list->Dispatch((shape.TracedTriangles() + kSkinGroupSize - 1) / kSkinGroupSize, 1, 1);
			}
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
		// (U1-1) The table also carries the deformation versions: staged whenever it was made, with a null record view when no record exists (its
		// member entries then all read "none").
		if (!normals_.wanted || normals_.table.size() < 2) {
			StageNullCharSurface();
			return;
		}
		const std::uint32_t entries = static_cast<std::uint32_t>(normals_.table.size());
		if (!a_context.normalsTable.buffer || !a_context.normalsTable.mapped || a_context.normalsTable.capacity < entries) {
			if (a_context.normalsTable.buffer) {
				if (a_context.normalsTable.mapped)
					a_context.normalsTable.buffer->Unmap(0, nullptr);
				Retire(a_context.normalsTable.buffer, 0, nullptr);
			}
			a_context.normalsTable.buffer.Reset();
			a_context.normalsTable.mapped = nullptr;
			a_context.normalsTable.capacity = 0;
			const std::uint32_t capacity = std::bit_ceil(std::max(entries, 4096u));
			auto buffer = CreateBuffer(static_cast<std::uint64_t>(capacity) * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
			void* mapped = nullptr;
			if (!buffer || FAILED(buffer->Map(0, nullptr, &mapped)) || !mapped) {
				StageNullCharSurface();
				return;
			}
			buffer->SetName(L"CS RayTracing character surface table");
			a_context.normalsTable.buffer = buffer;
			a_context.normalsTable.mapped = mapped;
			a_context.normalsTable.capacity = capacity;
		}
		std::memcpy(a_context.normalsTable.mapped, normals_.table.data(), static_cast<std::size_t>(entries) * 4);
		D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
		raw.Format = DXGI_FORMAT_R32_TYPELESS;
		raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		raw.Buffer.NumElements = entries;
		device_->CreateShaderResourceView(a_context.normalsTable.buffer.Get(), &raw, StagingCpu(kDynPointCharTable));
		raw.Buffer.NumElements = normals_.records ? static_cast<UINT>(normals_.capacity * (kCharSurfRecordBytes / 4)) : 1u;
		device_->CreateShaderResourceView(normals_.records.Get(), &raw, StagingCpu(kDynPointCharSurf));
	}

}

// ---------------------------------------------------------------------------------------------
// (fix54m F4) The world surface records (WorldSurfaceLayout.h): "New Rules: Ray Start: Smooth Start on World Surfaces" (RayOrigin.hlsli
// RoSmoothStart). One default-heap buffer, created on first use; a block per opaque BLAS with curved triangles, allocated at CreateBlas, uploaded
// with its build (Backend::BuildQueued), freed behind the fence at ReleaseBlas. Per frame a uint per TLAS instance (the block + 1, 0 = none).

namespace RayTracingRT
{
	bool Backend::AllocateWorldSurf(std::uint32_t a_count, std::uint32_t& o_offset)
	{
		if (a_count == 0 || worldSurfFailed_ || !ready_ || failed_)
			return false;
		if (!worldSurf_) {
			worldSurfLiveBytes_ = worldSurfBytes_ = kWorldSurfBytes;
			worldSurf_ = CreateBuffer(kWorldSurfBytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
			if (!worldSurf_) {
				worldSurfFailed_ = true;
				logger::warn("[RayTracing] World smooth start: could not create the {} MB world surface buffer; world surfaces start flat", kWorldSurfBytes >> 20);
				return false;
			}
			worldSurf_->SetName(L"CS RayTracing world surface records");
			worldSurfAlloc_.Reset(static_cast<std::uint32_t>(kWorldSurfBytes / 16));
			worldSurfUsed_ = 0;
		}
		if (!worldSurfAlloc_.Allocate(a_count, o_offset) && !(GrowWorldSurf("a range did not fit") && worldSurfAlloc_.Allocate(a_count, o_offset))) {
			++worldSurfRefused_;
			return false;
		}
		worldSurfUsed_ += a_count;
		if (worldSurfUsed_ * 16 > worldSurfBytes_ * 3 / 4)
			GrowWorldSurf("over 75 % in use");
		worldSurfPeak_ = std::max(worldSurfPeak_, worldSurfUsed_);
		return true;
	}

	bool Backend::GrowWorldSurf(const char* a_why)
	{
		// A bigger buffer (+ kWorldSurfStep, up to kWorldSurfMaxBytes); one still pending (nothing uploaded into it yet: the uploads come after the
		// copy in BuildQueued) is replaced by the bigger one.
		if (!worldSurf_ || worldSurfGrowFailed_ || worldSurfBytes_ >= kWorldSurfMaxBytes)
			return false;
		const std::uint64_t bytes = std::min<std::uint64_t>(worldSurfBytes_ + kWorldSurfStep, kWorldSurfMaxBytes);
		auto next = CreateBuffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, false);
		if (!next) {
			worldSurfGrowFailed_ = true;
			logger::warn("[RayTracing] World smooth start: could not grow the world surface buffer to {} MB; it stays at {} MB", bytes >> 20, worldSurfBytes_ >> 20);
			return false;
		}
		next->SetName(L"CS RayTracing world surface records");
		worldSurfNext_ = std::move(next);
		worldSurfBytes_ = bytes;
		worldSurfAlloc_.Grow(static_cast<std::uint32_t>(bytes / 16));
		++worldSurfGrowths_;
		logger::info("[RayTracing] World smooth start: world surface buffer grown to {} MB ({}; {:.1f} MB in use)", bytes >> 20, a_why,
			static_cast<double>(worldSurfUsed_) * 16.0 / (1024.0 * 1024.0));
		return true;
	}

	void Backend::FreeWorldSurf(std::uint32_t a_offset, std::uint32_t a_count)
	{
		if (a_count)
			retiredWorldSurf_.push_back(DeferredFree{ RetireValue(), a_offset, a_count });
	}

	void Backend::CollectWorldSurfRetired(std::uint64_t a_completed)
	{
		std::erase_if(retiredWorldSurf_, [&](const DeferredFree& a_entry) {
			if (a_entry.fence > a_completed)
				return false;
			worldSurfUsed_ -= std::min<std::uint64_t>(worldSurfUsed_, a_entry.count);
			if (worldSurf_)
				worldSurfAlloc_.Free(static_cast<std::uint32_t>(a_entry.value), a_entry.count);
			return true;
		});
	}

	bool Backend::EnsureWorldSurfIndex(CommandContext& a_context, std::uint32_t a_instances)
	{
		if (a_context.worldSurfIndex && a_context.worldSurfIndexMapped && a_context.worldSurfIndexCapacity >= a_instances)
			return true;
		if (a_context.worldSurfIndex) {
			// This context's previous submission has completed (it is the free one).
			a_context.worldSurfIndex->Unmap(0, nullptr);
			a_context.worldSurfIndex.Reset();
		}
		a_context.worldSurfIndexMapped = nullptr;
		a_context.worldSurfIndexCapacity = 0;
		const std::uint32_t capacity = std::max<std::uint32_t>(1024, std::bit_ceil(a_instances));
		auto buffer = CreateBuffer(static_cast<std::uint64_t>(capacity) * 4, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ, false);
		void* mapped = nullptr;
		if (!buffer || FAILED(buffer->Map(0, nullptr, &mapped)) || !mapped)
			return false;
		buffer->SetName(L"CS RayTracing world surface index");
		a_context.worldSurfIndex = buffer;
		a_context.worldSurfIndexMapped = mapped;
		a_context.worldSurfIndexCapacity = capacity;
		return true;
	}

	void Backend::StageNullWorldSurf()
	{
		if (!stagingHeap_ || !device_)
			return;
		D3D12_SHADER_RESOURCE_VIEW_DESC nullRaw{};
		nullRaw.Format = DXGI_FORMAT_R32_TYPELESS;
		nullRaw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		nullRaw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		nullRaw.Buffer.NumElements = 1;
		nullRaw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		device_->CreateShaderResourceView(nullptr, &nullRaw, StagingCpu(kDynWorldSurf));
		device_->CreateShaderResourceView(nullptr, &nullRaw, StagingCpu(kDynWorldSurfIndex));
	}

	void Backend::StageWorldSurf(CommandContext& a_context)
	{
		// Null views without records or without this frame's index (the shader reads 0: no record, the flat start).
		if (!worldSurf_ || !a_context.worldSurfIndexWritten || !a_context.worldSurfIndex) {
			StageNullWorldSurf();
			return;
		}
		D3D12_SHADER_RESOURCE_VIEW_DESC raw{};
		raw.Format = DXGI_FORMAT_R32_TYPELESS;
		raw.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
		raw.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
		raw.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
		raw.Buffer.NumElements = static_cast<UINT>(worldSurfLiveBytes_ / 4);
		device_->CreateShaderResourceView(worldSurf_.Get(), &raw, StagingCpu(kDynWorldSurf));
		raw.Buffer.NumElements = a_context.worldSurfIndexCapacity;
		device_->CreateShaderResourceView(a_context.worldSurfIndex.Get(), &raw, StagingCpu(kDynWorldSurfIndex));
	}

	std::string Backend::WorldSurfStatus() const
	{
		if (worldSurfFailed_)
			return "the world surface buffer could not be made: world surfaces start flat.";
		const double mb = static_cast<double>(worldSurfUsed_) * 16.0 / (1024.0 * 1024.0);
		const double peak = static_cast<double>(worldSurfPeak_) * 16.0 / (1024.0 * 1024.0);
		std::string s = std::format("{} world shapes with curved triangles, {} of their {} triangles curved; records {:.1f} MB in use (peak {:.1f}) of {} MB (grown {} times)",
			worldSurfBlocks_, worldSurfRecords_, worldSurfTriangles_, mb, peak, worldSurfBytes_ >> 20, worldSurfGrowths_);
		if (worldSurfRefused_)
			s += std::format("; {} shapes did not fit (they start flat)", worldSurfRefused_);
		if (worldSurfNoNormals_)
			s += std::format("; {} opaque shapes without vertex normals", worldSurfNoNormals_);
		return s + ".";
	}
}
