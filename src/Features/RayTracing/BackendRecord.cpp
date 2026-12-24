// (54c) RT refactor S0.2: the Backend input recorder (BackendRecord.h; format specs\spec-batch54c.md "Backend stream").
#include "BackendRecord.h"

#include "Backend.h"
#include "BackendReplay.h"
#include "SnapshotIO.h"

#include <chrono>
#include <format>
#include <thread>

#include <nlohmann/json.hpp>

namespace RayTracingRT
{
	namespace
	{
		thread_local int t_recDepth = 0;

		/// Bytes of a recorded point-light input between its alpha byte and its wide byte: unused, always 0; older recordings carry values.
		using PointUnused = std::array<std::uint8_t, 8 * (sizeof(std::uint64_t) + sizeof(std::uint32_t)) + sizeof(std::uint32_t) + 1 + 16 * sizeof(float)>;

		/// (R8) FogInput as recorded before R8 (and still in the old arm): the stream keeps this layout; R8's fields follow it only when used.
		struct FogInputV1
		{
			FogTraceConstants constants{};
			bool sun = false;
			bool lights = false;
			bool alpha = false;
			std::uint32_t set = 0;
		};
		static_assert(sizeof(FogInputV1) == sizeof(FogTraceConstants) + 8, "the 49b FogInput layout of the recorded streams");

		/// a_list: comma-separated names.
		bool NameInList(std::string_view a_name, std::string_view a_list)
		{
			while (!a_list.empty()) {
				const auto comma = a_list.find(',');
				if (a_list.substr(0, comma) == a_name)
					return true;
				if (comma == std::string_view::npos)
					break;
				a_list.remove_prefix(comma + 1);
			}
			return false;
		}

		constexpr const char* kOpNames[] = { "?", "Initialize", "Shutdown", "EnsureTextures", "EnsureAfterReadyFence", "OnSwitchedOff", "ReleaseIdleResources",
			"SetResidencyHigh", "SetTransition", "BeginFrame", "Tick", "Prewarm", "BuildOnly", "WaitSubmitted", "ExecuteFrame", "PrepareFrame", "AbandonPrepared",
			"WaitForTrace", "WaitForSun", "WaitForAO", "WaitForReflections", "WaitForFog", "TakeSubmitSample", "ResetGpuReadings", "ResetTlasCheck", "CreateBlas",
			"ReleaseBlas", "ReleaseAllBlas", "AcquireAlphaTexture", "ReleaseAlphaTexture", "CreateAlphaInfo", "ReleaseAlphaInfo", "RecordAlphaCopies",
			"ReleaseAlphaResources", "ClearAlphaFault", "SetAlphaPrealloc", "PreallocateAlphaInfoBuffers", "CreateSkinShape", "ReleaseSkinShape",
			"CreateSkinAlphaInfo", "UpdateSkinRest", "RetainMaterial", "ReleaseSkinResources", "ClearSkinFault", "SetSkinKeep", "TakeSkinGroupEvents",
			"CreateWindSource", "ReleaseWindSource", "CreateWindBlas", "SetWindPose", "SetWindCull", "SetWindLate", "ReleaseWindResources", "ClearWindFault",
			"EnsurePointTextures", "ReleasePointResources", "ClearPointFault", "EnsureHairLayer", "ReleaseHairLayer", "ResetHairLayerFailure",
			"EnsurePointWaterTextures", "ReleasePointWaterTextures", "EnsurePointWideTextures", "ReleasePointWideTextures", "RetiredCaptureRead", "TakeProbeResult",
			"ReleaseDebugTools", "EnsurePointDepthPrev", "ReleasePointDepthPrev", "EnsurePointRemainderTexture", "ReleasePointRemainderTexture",
			"EnsurePointBlueNoise", "EnsureAOTextures", "ReleaseAOResources", "EnsureAONormalTexture", "ReleaseAONormalTexture", "EnsureAOBentTexture",
			"ReleaseAOBentTexture", "ClearAOFault", "EnsureReflectTextures", "ReleaseReflectResources", "EnsureReflectWaterTexture", "ReleaseReflectWaterTexture",
			"ClearReflectFault", "EnsureReflectSurfaceTextures", "ReleaseReflectSurfaceTextures", "EnsureFogTextures", "ReleaseFogTextures", "SetMaterialsEnabled",
			"PrepareMaterialResources", "AcquireMaterial", "AcquireTerrainMaterial", "ReleaseMaterial", "UpdateMaterials", "MaterialHousekeeping", "SetAttrCap",
			"SetAttrAdaptive", "SetMergedSkin" };
		static_assert(std::size(kOpNames) == static_cast<std::size_t>(RecOp::SetMergedSkin) + 1, "kOpNames must list every RecOp in order");

		bool IsCreation(RecOp a_op)
		{
			switch (a_op) {
			case RecOp::CreateBlas:
			case RecOp::AcquireAlphaTexture:
			case RecOp::CreateAlphaInfo:
			case RecOp::CreateSkinShape:
			case RecOp::CreateSkinAlphaInfo:
			case RecOp::CreateWindSource:
			case RecOp::CreateWindBlas:
			case RecOp::AcquireMaterial:
			case RecOp::AcquireTerrainMaterial:
				return true;
			default:
				return false;
			}
		}

		/// What the afterReady callback writes on the D3D11 side (RayTracing::DispatchDeferredAONormal: RTAO's smooth normals, the reflection rays' prep). Only
		/// these are captured and restored at that point: the callback runs after the ready signal, beside the D3D12 traces, so a write of anything
		/// else there (a trace output) would race them.
		constexpr const char* kAfterReadyResources = "AONormal,ReflectPrep";

		std::uint64_t Identity(const void* a_object) { return reinterpret_cast<std::uintptr_t>(a_object); }

		/// The packed per-frame instance record (Instance without its log label: the label only names the reference in the self-check log).
#pragma pack(push, 1)
		struct PackedInstance
		{
			std::uint32_t blas;
			double x, y, z;
			float m[9];
			std::uint8_t category;
			std::uint8_t hasExpected;
			double expectMin[3], expectMax[3];
			std::uint32_t refID;
			std::uint32_t alphaInfo;
			std::uint8_t twoSided;
			std::uint8_t moving;
			std::uint16_t material;
			std::uint32_t attrBlas;
		};
		struct PackedSkinDraw
		{
			std::uint32_t shape;
			double x, y, z;
			std::uint32_t boneOffset;
			std::uint32_t alphaInfo;
			std::uint8_t npc;
			std::uint32_t owner;
			std::uint8_t reuse;
			std::uint32_t group;
			std::uint16_t material;
			std::uint32_t supersededBy;
			std::uint8_t partClass;
		};
		// (U1-1) The draws block's second form (presence byte 2): the first form and the draw's deformation version. A stream with the first form
		// (presence byte 1) was recorded before the versions: RecGetFrameInput states the assumption it fills them by.
		struct PackedSkinDraw2
		{
			PackedSkinDraw draw;
			std::uint32_t frame;
			std::uint32_t poseFrame;
			std::uint32_t morphFrame;
			float poseBound;
		};
		// (54r F3) The third form (presence byte 3): the second and the morph's bound (SkinDraw::morphBound). A second-form stream reads it
		// unknown (-1): a morph not confirmed in its frame has no bound there, as when it was recorded.
		struct PackedSkinDraw3
		{
			PackedSkinDraw2 draw2;
			float morphBound;
		};
#pragma pack(pop)

		PackedInstance Pack(const Instance& a_i)
		{
			PackedInstance p{};
			p.blas = a_i.blas;
			p.x = a_i.x;
			p.y = a_i.y;
			p.z = a_i.z;
			std::memcpy(p.m, a_i.m, sizeof(p.m));
			p.category = static_cast<std::uint8_t>(a_i.category);
			p.hasExpected = a_i.hasExpected ? 1 : 0;
			std::memcpy(p.expectMin, a_i.expectMin, sizeof(p.expectMin));
			std::memcpy(p.expectMax, a_i.expectMax, sizeof(p.expectMax));
			p.refID = a_i.refID;
			p.alphaInfo = a_i.alphaInfo;
			p.twoSided = a_i.twoSided ? 1 : 0;
			p.moving = a_i.moving ? 1 : 0;
			p.material = a_i.material;
			p.attrBlas = a_i.attrBlas;
			return p;
		}

		PackedSkinDraw Pack(const SkinDraw& a_d)
		{
			PackedSkinDraw p{};
			p.shape = a_d.shape;
			p.x = a_d.x;
			p.y = a_d.y;
			p.z = a_d.z;
			p.boneOffset = a_d.boneOffset;
			p.alphaInfo = a_d.alphaInfo;
			p.npc = a_d.world ? 2 : (a_d.npc ? 1 : 0);  // 2: a world object
			p.owner = a_d.owner;
			p.reuse = a_d.reuse ? 1 : 0;
			p.group = a_d.group;
			p.material = a_d.material;
			p.supersededBy = a_d.supersededBy;
			p.partClass = a_d.partClass;
			return p;
		}

		void PutTextureDesc(RecWriter& a_w, ID3D11Texture2D* a_texture)
		{
			D3D11_TEXTURE2D_DESC desc{};
			if (a_texture)
				a_texture->GetDesc(&desc);
			a_w.Pod(desc);
		}

		/// One D3D11 resource read back (blocking), every subresource tightly packed (slice major, then mip). False + o_error when it cannot.
		bool ReadBack(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11Resource* a_resource, std::vector<std::uint8_t>& o_bytes, nlohmann::json& o_desc,
			std::string& o_error)
		{
			D3D11_RESOURCE_DIMENSION dim{};
			a_resource->GetType(&dim);
			if (dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
				ComPtr<ID3D11Buffer> buffer;
				a_resource->QueryInterface(IID_PPV_ARGS(&buffer));
				D3D11_BUFFER_DESC desc{};
				buffer->GetDesc(&desc);
				D3D11_BUFFER_DESC sd{};
				sd.ByteWidth = desc.ByteWidth;
				sd.Usage = D3D11_USAGE_STAGING;
				sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
				ComPtr<ID3D11Buffer> staging;
				if (FAILED(a_device->CreateBuffer(&sd, nullptr, &staging))) {
					o_error = "staging buffer";
					return false;
				}
				a_context->CopyResource(staging.Get(), buffer.Get());
				D3D11_MAPPED_SUBRESOURCE mapped{};
				if (FAILED(a_context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped))) {
					o_error = "map";
					return false;
				}
				o_bytes.assign(static_cast<const std::uint8_t*>(mapped.pData), static_cast<const std::uint8_t*>(mapped.pData) + desc.ByteWidth);
				a_context->Unmap(staging.Get(), 0);
				o_desc = { { "kind", "buffer" }, { "bytes", desc.ByteWidth }, { "usage", static_cast<int>(desc.Usage) } };
				return true;
			}
			if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
				o_error = "not a 2D texture or buffer";
				return false;
			}
			ComPtr<ID3D11Texture2D> texture;
			a_resource->QueryInterface(IID_PPV_ARGS(&texture));
			D3D11_TEXTURE2D_DESC desc{};
			texture->GetDesc(&desc);
			if (desc.SampleDesc.Count != 1) {
				o_error = "multisampled";
				return false;
			}
			D3D11_TEXTURE2D_DESC sd = desc;
			sd.Usage = D3D11_USAGE_STAGING;
			sd.BindFlags = 0;
			sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			sd.MiscFlags = 0;
			ComPtr<ID3D11Texture2D> staging;
			if (FAILED(a_device->CreateTexture2D(&sd, nullptr, &staging))) {
				o_error = "staging texture";
				return false;
			}
			a_context->CopyResource(staging.Get(), texture.Get());
			o_bytes.clear();
			nlohmann::json subs = nlohmann::json::array();
			for (std::uint32_t slice = 0; slice < desc.ArraySize; ++slice) {
				for (std::uint32_t mip = 0; mip < desc.MipLevels; ++mip) {
					const std::uint32_t w = std::max(desc.Width >> mip, 1u), h = std::max(desc.Height >> mip, 1u);
					std::uint32_t rowBytes = 0, rows = 0;
					if (!SnapshotIO::RowLayout(desc.Format, w, h, rowBytes, rows)) {
						o_error = std::format("unknown format {}", static_cast<int>(desc.Format));
						return false;
					}
					const UINT sub = D3D11CalcSubresource(mip, slice, desc.MipLevels);
					D3D11_MAPPED_SUBRESOURCE mapped{};
					if (FAILED(a_context->Map(staging.Get(), sub, D3D11_MAP_READ, 0, &mapped))) {
						o_error = "map";
						return false;
					}
					const std::size_t offset = o_bytes.size();
					o_bytes.resize(offset + static_cast<std::size_t>(rowBytes) * rows);
					for (std::uint32_t r = 0; r < rows; ++r)
						std::memcpy(o_bytes.data() + offset + static_cast<std::size_t>(r) * rowBytes, static_cast<const std::uint8_t*>(mapped.pData) + static_cast<std::size_t>(r) * mapped.RowPitch, rowBytes);
					a_context->Unmap(staging.Get(), sub);
					subs.push_back({ { "offset", offset }, { "rowBytes", rowBytes }, { "rows", rows }, { "width", w }, { "height", h } });
				}
			}
			o_desc = { { "kind", "texture2d" }, { "width", desc.Width }, { "height", desc.Height }, { "mips", desc.MipLevels }, { "array", desc.ArraySize },
				{ "format", static_cast<int>(desc.Format) }, { "formatName", SnapshotIO::FormatName(desc.Format) }, { "subresources", subs } };
			return true;
		}
	}

	const char* RecOpName(RecOp a_op)
	{
		const auto i = static_cast<std::size_t>(a_op);
		if (i < std::size(kOpNames))
			return kOpNames[i];
		switch (a_op) {
		case RecOp::CarriedState:
			return "CarriedState";
		case RecOp::Result:
			return "Result";
		case RecOp::Capture:
			return "Capture";
		case RecOp::End:
			return "End";
		default:
			return "?";
		}
	}

	// ---- Argument encoders ----
	void RecPut(RecWriter& a_w, const std::unique_ptr<ChunkGeometry>& a_g)
	{
		// Tag 1 = without a world surface block, 3 = with one (ChunkGeometry::smoothStart). Recordings from fix54m to 55b: tag 2 = with one, and the
		// model's own vertex normals after the 54c fields.
		a_w.Pod<std::uint8_t>(a_g ? (a_g->smoothStart ? 3 : 1) : 0);
		if (!a_g)
			return;
		a_w.Vec(a_g->positions);
		a_w.Vec(a_g->indices);
		a_w.Vec(a_g->alphaUV);
		a_w.Vec(a_g->attributes);
		a_w.Raw(a_g->colorSum, sizeof(a_g->colorSum));
		a_w.Pod(a_g->colorVertices);
		a_w.Pod(a_g->plainVertices);
	}
	void RecPut(RecWriter& a_w, const std::unique_ptr<SkinGeometry>& a_g)
	{
		// (54n E) Tag 2 = with the Smooth Coarse Heads request byte after the 53k fields (written only when set: other streams are unchanged).
		// (54o E2b) Tag 3 = also the face-normals byte after it (written only when set).
		// (54r F1) Tag 4 = also the weight term after them (written only when set: a stream without it reads 0, the term's absence).
		// (F2-D) Tag 5 = also the skin bit after them (written only when set).
		const bool skin = a_g && a_g->skin;
		const bool weights = a_g && (a_g->weightErr != 0.0f || a_g->weightDegenerate != 0 || skin);
		a_w.Pod<std::uint8_t>(a_g ? (skin ? 5 : weights ? 4 : a_g->faceNormals ? 3 : a_g->tessRequest ? 2 : 1) : 0);
		if (!a_g)
			return;
		a_w.Vec(a_g->vertices);
		a_w.Vec(a_g->indices);
		a_w.Vec(a_g->alphaUV);
		a_w.Vec(a_g->attributes);
		a_w.Vec(a_g->normals);
		a_w.Pod(a_g->boneCount);
		a_w.Pod<std::uint8_t>(a_g->grouped ? 1 : 0);
		a_w.Pod(a_g->inheritAttr);
		a_w.Pod<std::uint8_t>(a_g->keepRest ? 1 : 0);
		if (a_g->tessRequest || a_g->faceNormals || weights)
			a_w.Pod<std::uint8_t>(a_g->tessRequest);  // (54o E2) 0 none (tag 3 / 4 only), 1 = 54n (54n streams hold 1), 2 = welded with the crease
		if (a_g->faceNormals || weights)
			a_w.Pod<std::uint8_t>(a_g->faceNormals ? 1 : 0);  // (54o E2b)
		if (weights) {
			a_w.Pod(a_g->weightErr);  // (54r F1)
			a_w.Pod(a_g->weightDegenerate);
		}
		if (skin)
			a_w.Pod<std::uint8_t>(1);  // (F2-D)
	}
	void RecPut(RecWriter& a_w, const std::unique_ptr<WindGeometry>& a_g)
	{
		a_w.Pod<std::uint8_t>(a_g ? 1 : 0);
		if (!a_g)
			return;
		a_w.Vec(a_g->vertices);
		a_w.Vec(a_g->indices);
		a_w.Pod<std::uint8_t>(a_g->opaque ? 1 : 0);
	}
	void RecPut(RecWriter& a_w, const AlphaMaterial& a_m) { a_w.Pod(a_m); }
	void RecPut(RecWriter& a_w, ID3D11Texture2D* a_texture)
	{
		a_w.Pod(Identity(a_texture));
		PutTextureDesc(a_w, a_texture);
	}
	void RecPut(RecWriter& a_w, ID3D11ShaderResourceView* a_view)
	{
		a_w.Pod(Identity(a_view));
		D3D11_SHADER_RESOURCE_VIEW_DESC desc{};
		if (a_view)
			a_view->GetDesc(&desc);
		a_w.Pod(desc);
	}
	void RecPut(RecWriter& a_w, ID3D11ComputeShader* a_shader) { a_w.Pod(Identity(a_shader)); }
	void RecPut(RecWriter& a_w, const MaterialEmission* a_e)
	{
		a_w.Pod<std::uint8_t>(a_e ? 1 : 0);
		if (!a_e)
			return;
		a_w.Raw(a_e->ownProduct, sizeof(a_e->ownProduct));
		a_w.Pod<std::uint8_t>(a_e->emits ? 1 : 0);
		a_w.Raw(a_e->color, sizeof(a_e->color));
		a_w.Pod(a_e->mult);
		// The External Emittance source is game memory the Backend reads now and then; the stream keeps its colour at this call (the material
		// table it feeds is read by the D3D11 shading only, never by a trace).
		a_w.Pod(Identity(a_e->source));
		float source[3]{};
		if (a_e->source)
			std::memcpy(source, a_e->source, sizeof(source));
		a_w.Raw(source, sizeof(source));
		a_w.Pod(Identity(a_e->region));
		a_w.Pod<std::uint8_t>(a_e->glowMap ? 1 : 0);
		RecPut(a_w, a_e->glowTexture);
		RecPut(a_w, a_e->glowView);
	}
	void RecPut(RecWriter& a_w, const TerrainLayerSource& a_l)
	{
		for (int i = 0; i < 6; ++i) {
			RecPut(a_w, a_l.texture[i]);
			RecPut(a_w, a_l.view[i]);
		}
	}
	void RecPut(RecWriter& a_w, std::span<const float> a_values) { a_w.Span(a_values); }
	void RecPut(RecWriter& a_w, const float* a_four)
	{
		float v[4]{};
		if (a_four)
			std::memcpy(v, a_four, sizeof(v));
		a_w.Raw(v, sizeof(v));
	}

	// ---- RecScope ----
	void RecScope::Enter(Recorder* a_recorder)
	{
		recorder_ = a_recorder;
		top_ = t_recDepth == 0 && a_recorder->IsOpen();
		++t_recDepth;
	}
	void RecScope::Leave() { --t_recDepth; }

	// ---- Recorder ----
	bool Recorder::Open(const std::filesystem::path& a_folder, Backend* a_backend, std::string& o_error)
	{
		std::scoped_lock lock(mutex_);
		folder_ = a_folder;
		backend_ = a_backend;
		std::error_code ec;
		std::filesystem::create_directories(a_folder / "backend" / "blobs", ec);
		out_.open(a_folder / "backend" / "stream.bin", std::ios::binary | std::ios::trunc);
		if (!out_) {
			o_error = "cannot create backend\\stream.bin";
			return false;
		}
		out_.write(kRecMagic, sizeof(kRecMagic));
		out_.write(reinterpret_cast<const char*>(&kRecVersion), sizeof(kRecVersion));
		records_ = creations_ = bytes_ = 0;
		frames_ = 0;
		capturePrev_ = captureNext_ = recordedDone_ = false;
		recordedFrame_ = 0;
		captureRestarts_ = 0;
		captureSummary_.clear();
		error_.clear();
		blobs_.clear();
		lastInstances_.clear();
		lastInstanceCount_ = 0;
		return true;
	}

	void Recorder::Close(const std::string& a_error)
	{
		if (!out_.is_open())
			return;
		RecWriter w;
		w.Str(a_error);
		Write(RecOp::End, w);
		std::scoped_lock lock(mutex_);
		out_.close();
		if (out_.fail() && error_.empty())
			error_ = "backend\\stream.bin: the last write or the close failed (disk full?)";
		backend_ = nullptr;
		// Nothing kept once the pair is written (the per-frame instance copy, the blob index).
		std::vector<std::uint8_t>().swap(lastInstances_);
		lastInstanceCount_ = 0;
		blobs_.clear();
	}

	void Recorder::Write(RecOp a_op, const RecWriter& a_payload)
	{
		std::scoped_lock lock(mutex_);
		if (!out_.is_open())
			return;
		const auto op = static_cast<std::uint16_t>(a_op);
		const auto size = static_cast<std::uint64_t>(a_payload.bytes.size());
		out_.write(reinterpret_cast<const char*>(&op), sizeof(op));
		out_.write(reinterpret_cast<const char*>(&size), sizeof(size));
		if (size)
			out_.write(reinterpret_cast<const char*>(a_payload.bytes.data()), static_cast<std::streamsize>(size));
		if (!out_ && error_.empty())
			error_ = "write failed (disk full?)";
		++records_;
		bytes_ += sizeof(op) + sizeof(size) + size;
		if (IsCreation(a_op))
			++creations_;
	}

	std::string Recorder::StoreBlob(const void* a_data, std::size_t a_bytes)
	{
		const std::uint64_t hash = SnapshotIO::Hash(a_data, a_bytes);
		auto it = blobs_.find(hash);
		if (it != blobs_.end())
			return it->second;
		const std::string name = std::format("backend/blobs/{}.bin", SnapshotIO::Hex(hash));
		std::ofstream out(folder_ / name, std::ios::binary | std::ios::trunc);
		out.write(static_cast<const char*>(a_data), static_cast<std::streamsize>(a_bytes));
		if (!out)
			return {};
		blobs_.emplace(hash, name);
		return name;
	}

	std::string Recorder::CaptureResources(Backend& a_backend, const char* a_set, const char* a_only)
	{
		nlohmann::json line{ { "set", a_set }, { "frame", frames_ } };
		nlohmann::json resources = nlohmann::json::array();
		std::uint64_t total = 0;
		a_backend.ForEachD3D11Resource([&](std::string_view a_name, ID3D11Resource* a_resource) {
			if (a_only && !NameInList(a_name, a_only))
				return;
			nlohmann::json r{ { "name", std::string(a_name) } };
			std::vector<std::uint8_t> bytes;
			nlohmann::json desc;
			std::string error;
			if (!ReadBack(a_backend.device11_.Get(), a_backend.context11_.Get(), a_resource, bytes, desc, error)) {
				r["error"] = error;
			} else {
				const std::string file = StoreBlob(bytes.data(), bytes.size());
				r["desc"] = desc;
				r["bytes"] = bytes.size();
				r["fnv1a64"] = SnapshotIO::Hex(SnapshotIO::Hash(bytes.data(), bytes.size()));
				if (file.empty()) {
					r["error"] = "blob not written (disk full?)";
					if (error_.empty())
						error_ = std::format("{} {}: blob not written (disk full?)", a_set, std::string(a_name));
				}
				else
					r["blob"] = file;
				total += bytes.size();
			}
			resources.push_back(std::move(r));
		});
		line["resources"] = resources;
		line["bytes"] = total;
		const std::string text = line.dump();
		{
			std::ofstream index(folder_ / "backend" / "captures.jsonl", std::ios::app);
			index << text << "\n";
			index.close();
			if (index.fail() && error_.empty())
				error_ = std::format("backend\\captures.jsonl: the {} line was not written (disk full?)", a_set);
		}
		RecWriter w;
		w.Str(a_set);
		w.Pod(frames_);
		Write(RecOp::Capture, w);
		captureSummary_ += std::format("{}{} ({} resources, {:.0f} MB)", captureSummary_.empty() ? "" : "; ", a_set, resources.size(), static_cast<double>(total) / 1e6);
		return text;
	}

	void Recorder::WriteFrameInput(RecWriter& a_w, const FrameInput& a_in, bool a_afterReady)
	{
		a_w.Pod(a_in.constants);
		a_w.Pod(a_in.renderWidth);
		a_w.Pod(a_in.renderHeight);
		a_w.Pod(a_in.cameraX);
		a_w.Pod(a_in.cameraY);
		a_w.Pod(a_in.cameraZ);
		a_w.Pod(a_in.buildTriangleBudget);
		a_w.Pod<std::uint8_t>(a_in.validate ? 1 : 0);
		a_w.Pod(a_in.maxBuilds);
		a_w.Pod(a_in.buildCpuMs);
		a_w.Pod(a_in.skinUploadCpuMs);
		a_w.Pod<std::uint8_t>(a_in.deferWait ? 1 : 0);
		a_w.Pod<std::uint8_t>(a_in.sun ? 1 : 0);
		a_w.Pod<std::uint8_t>(a_in.charProbe ? 1 : 0);
		a_w.Pod<std::uint8_t>(a_afterReady ? 1 : 0);
		a_w.Pod<std::uint8_t>(a_in.reflectTags ? 1 : 0);
		a_w.Pod<std::uint8_t>(a_in.materials ? 1 : 0);
		a_w.Pod<std::uint8_t>(a_in.characterNormals ? 1 : 0);
		a_w.Pod(a_in.debugTools);
		// Instances: a bit per instance (changed since the last recorded frame), then the changed records.
		a_w.Pod<std::uint8_t>(a_in.instances ? 1 : 0);
		if (a_in.instances) {
			const auto& list = *a_in.instances;
			const auto count = static_cast<std::uint32_t>(list.size());
			std::vector<std::uint8_t> packed(list.size() * sizeof(PackedInstance));
			for (std::size_t i = 0; i < list.size(); ++i) {
				const PackedInstance p = Pack(list[i]);
				std::memcpy(packed.data() + i * sizeof(PackedInstance), &p, sizeof(p));
			}
			std::vector<std::uint8_t> mask((count + 7) / 8, 0);
			std::vector<std::uint8_t> changed;
			for (std::uint32_t i = 0; i < count; ++i) {
				const std::uint8_t* rec = packed.data() + static_cast<std::size_t>(i) * sizeof(PackedInstance);
				const bool same = i < lastInstanceCount_ && std::memcmp(rec, lastInstances_.data() + static_cast<std::size_t>(i) * sizeof(PackedInstance), sizeof(PackedInstance)) == 0;
				if (!same) {
					mask[i / 8] |= static_cast<std::uint8_t>(1u << (i % 8));
					changed.insert(changed.end(), rec, rec + sizeof(PackedInstance));
				}
			}
			a_w.Pod(count);
			a_w.Raw(mask.data(), mask.size());
			a_w.Raw(changed.data(), changed.size());
			lastInstances_ = std::move(packed);
			lastInstanceCount_ = count;
		}
		a_w.Pod<std::uint8_t>(a_in.skinDraws ? 3 : 0);  // (U1-1) 2: with the deformation versions (1: a stream before them); (54r F3) 3: and the morph's bound
		if (a_in.skinDraws) {
			std::vector<PackedSkinDraw3> draws;
			draws.reserve(a_in.skinDraws->size());
			for (const auto& d : *a_in.skinDraws)
				draws.push_back(PackedSkinDraw3{ PackedSkinDraw2{ Pack(d), d.frame, d.poseFrame, d.morphFrame, d.poseBound }, d.morphBound });
			a_w.Vec(draws);
		}
		a_w.Pod<std::uint8_t>(a_in.skinBones ? 1 : 0);
		if (a_in.skinBones)
			a_w.Vec(*a_in.skinBones);
		a_w.Pod<std::uint8_t>(a_in.pointLights ? 1 : 0);
		if (const auto* pl = a_in.pointLights) {
			a_w.Pod(pl->constants);
			a_w.Pod(pl->sourceBytes);
			if (pl->sourceBytes)
				a_w.Raw(pl->sources, pl->sourceBytes);
			a_w.Pod(pl->scan);
			a_w.Pod<std::uint8_t>(pl->alpha ? 1 : 0);
			a_w.Pod(PointUnused{});
			a_w.Pod<std::uint8_t>(pl->wide ? 1 : 0);
			a_w.Pod(std::array<std::uint8_t, 3>{});  // unused bytes of the format: always 0
			a_w.Pod<std::uint8_t>(pl->remainder ? 1 : 0);
			a_w.Pod<std::uint8_t>(pl->pairs ? 1 : 0);
			if (pl->pairs)
				a_w.Raw(pl->pairs, kPointPairs * 64);
			a_w.Pod<std::uint8_t>((pl->openings ? 1 : 0) | (pl->families ? 2 : 0));  // (55c) 2: the family header and the group-only sources follow
			if (pl->openings)
				a_w.Raw(pl->openings, (kPointOpeningProbes + kPointOpenings) * 64);
			if (pl->families) {
				a_w.Raw(pl->families, kPointFamilyRecords * 64);
				a_w.Pod(pl->group ? pl->groupCount : 0u);
				if (pl->group && pl->groupCount)
					a_w.Raw(pl->group, pl->groupCount * 64);
			}
		}
		a_w.Pod<std::uint8_t>(a_in.hair ? 1 : 0);
		if (a_in.hair)
			a_w.Pod(*a_in.hair);
		a_w.Pod<std::uint8_t>(a_in.ao ? 1 : 0);
		if (a_in.ao)
			a_w.Pod(*a_in.ao);
		a_w.Pod<std::uint8_t>(a_in.reflect ? 1 : 0);
		if (const auto* r = a_in.reflect) {
			a_w.Pod(r->constants);
			a_w.Pod<std::uint8_t>(r->alpha ? 1 : 0);
			a_w.Span(std::span<const std::uint32_t>(r->lampWords ? r->lampWords : nullptr, r->lampWords ? r->lampWordCount : 0));
		}
		// (R8) 1 = the 49b fog input (the stream format before R8, unchanged in the old arm), 2 = plus Fog This Frame / Water This Frame.
		const bool fogR8 = a_in.fog && (a_in.fog->thisFrame || a_in.fog->water);
		a_w.Pod<std::uint8_t>(a_in.fog ? (fogR8 ? 2 : 1) : 0);
		if (const auto* f = a_in.fog) {
			a_w.Pod(FogInputV1{ f->constants, f->sun, f->lights, f->alpha, f->set });
			if (fogR8) {
				a_w.Pod<std::uint8_t>(static_cast<std::uint8_t>((f->thisFrame ? 1u : 0u) | (f->water ? 2u : 0u)));
				a_w.Pod(f->waterConstants);
			}
		}
	}

	bool Recorder::ExecuteFrameHook(Backend& a_backend, const FrameInput& a_input, bool a_prepare, bool& o_result)
	{
		if (t_recDepth != 0 || !IsOpen())
			return false;  // a nested call (recorded as part of the outer one) or a closed stream: the caller runs the body as usual
		++t_recDepth;
		struct Depth
		{
			~Depth() { --t_recDepth; }
		} depth;
		const bool hasAfterReady = static_cast<bool>(a_input.afterReady);
		{
			RecWriter w;
			WriteFrameInput(w, a_input, hasAfterReady);
			Write(a_prepare ? RecOp::PrepareFrame : RecOp::ExecuteFrame, w);
		}
		if (a_prepare) {
			o_result = a_backend.PrepareFrameImpl(a_input);
			RecWriter w;
			w.Pod<std::uint8_t>(o_result ? 1 : 0);
			w.Pod<std::uint8_t>(0);
			w.Pod<std::uint8_t>(0);
			Write(RecOp::Result, w);
			return true;
		}
		++frames_;
		const bool previous = capturePrev_;
		const bool recorded = captureNext_;
		if (previous || recorded) {
			// The D3D12 work of earlier frames done first (its outputs, e.g. last frame's fog set, are read back below; the replay waits likewise).
			std::string error;
			if (!a_backend.WaitIdleForCapture(10000, error))
				error_ = "the GPU did not finish before a capture frame: " + error;
		}
		if (previous)
			CaptureResources(a_backend, "previous-entry", "DepthMask");
		if (recorded)
			CaptureResources(a_backend, "entry", nullptr);
		bool afterCalled = false, afterResult = false;
		FrameInput input = a_input;
		if (hasAfterReady) {
			input.afterReady = [&]() {
				afterResult = a_input.afterReady();
				afterCalled = true;
				if (recorded)
					CaptureResources(a_backend, "afterReady", kAfterReadyResources);
				return afterResult;
			};
		}
		o_result = a_backend.ExecuteFrameImpl(input);
		{
			RecWriter w;
			w.Pod<std::uint8_t>(o_result ? 1 : 0);
			w.Pod<std::uint8_t>(afterCalled ? 1 : 0);
			w.Pod<std::uint8_t>(afterResult ? 1 : 0);
			Write(RecOp::Result, w);
		}
		if (previous && o_result) {
			capturePrev_ = false;
			captureNext_ = true;  // the next successful frame is the recorded one
		}
		if (recorded) {
			if (o_result) {
				std::string error;
				if (!a_backend.WaitIdleForCapture(10000, error))
					error_ = "the GPU did not finish the recorded frame: " + error;
				CaptureResources(a_backend, "outputs", nullptr);
				captureNext_ = false;
				recordedDone_ = true;
				recordedFrame_ = frames_;
			} else {
				capturePrev_ = true;  // a frame that did not run: start the two capture frames again
				++captureRestarts_;
				captureNext_ = false;
			}
		}
		return true;
	}

	// ---- Backend members of the recorder seam ----
	void Backend::ForEachD3D11Resource(const std::function<void(std::string_view, ID3D11Resource*)>& a_visit) const
	{
		auto shared = [&](std::string_view a_name, const SharedTexture& a_texture) {
			if (a_texture.resource11)
				a_visit(a_name, a_texture.resource11.Get());
		};
		shared("DepthMask", depthMask_);
		shared("Visibility", visibility_);
		shared("RefNormal", refNormal_);  // (U3-3)
		shared("SurfaceIdentity", surfId_);  // (F2-D)
		shared("DebugPixel", dbgPixel_);
		shared("PointVisibility", pointVis_);
		shared("PointSources", pointIdx_);
		shared("PointWaterDist", pointWaterDist_);
		shared("PointWaterVis", pointWaterVis_);
		shared("HairLayer", hairLayer_);
		shared("PointWide", pointWide_);
		shared("PointRemainder", pointRem_);
		shared("PointBand", pointBand_);  // (R6) only while New Rules: Light Selection made it
		shared("LampNormal", lampNormal_);  // (R6) likewise
		shared("AORaw", aoRaw_);
		shared("AONormal", aoNormal_);
		shared("AOBent", aoBent_);
		shared("ReflectPrep", reflectPrep_);
		shared("ReflectOut", reflectOut_);
		shared("ReflectDir", reflectDir_);
		shared("ReflectWater", reflectWater_);
		shared("ReflectSurf0", reflectSurf0_);
		shared("ReflectSurf1", reflectSurf1_);
		for (std::uint32_t s = 0; s < 2; ++s) {
			shared(s ? "FogSun1" : "FogSun0", fogSun_[s]);
			shared(s ? "FogLightVis1" : "FogLightVis0", fogLightVis_[s]);
			shared(s ? "FogLightId1" : "FogLightId0", fogLightId_[s]);
		}
		if (alphaLayers11_)
			a_visit("AlphaLayers", alphaLayers11_.Get());
		for (std::size_t i = 0; i < matPages_.size(); ++i)
			if (matPages_[i].texture)
				a_visit(i == 0 ? "MaterialPage0" : i == 1 ? "MaterialPage1" : i == 2 ? "MaterialPage2" : i == 3 ? "MaterialPage3" : i == 4 ? "MaterialPage4" : "MaterialPage5",
					matPages_[i].texture.Get());
		if (matTable_)
			a_visit("MaterialTable", matTable_.Get());
	}

	bool Backend::WaitIdleForCapture(std::uint32_t a_ms, std::string& o_error)
	{
		if (!ready_ || !queue_) {
			o_error = "not ready";
			return false;
		}
		// The D3D12 queue may wait for D3D11 signals still in the D3D11 command buffer: flush it, hand every staged submission over, wait
		// until the submit thread has made its calls, then one signal behind everything on our queue.
		if (context11_)
			context11_->Flush();
		KickSubmits();
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(a_ms);
		for (;;) {
			{
				std::scoped_lock lock(submitMutex_);
				if (submitQueue_.empty() && !submitBusy_)
					break;
			}
			if (std::chrono::steady_clock::now() > deadline) {
				o_error = "the submit thread did not drain";
				return false;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		ComPtr<ID3D12Fence> fence;
		if (FAILED(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence))) || FAILED(queue_->Signal(fence.Get(), 1))) {
			o_error = "fence";
			return false;
		}
		HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
		if (!event) {
			o_error = "event";
			return false;
		}
		bool done = fence->GetCompletedValue() >= 1;
		if (!done && SUCCEEDED(fence->SetEventOnCompletion(1, event)))
			done = WaitForSingleObject(event, a_ms) == WAIT_OBJECT_0;
		CloseHandle(event);
		if (!done)
			o_error = "timeout";
		return done;
	}

	void Backend::WriteCarriedState(Recorder& a_recorder) const
	{
		RecWriter w;
		w.Pod<std::uint8_t>(skinKeep_ ? 1 : 0);
		w.Pod<std::uint8_t>(alphaPrealloc_ ? 1 : 0);
		w.Pod<std::uint8_t>(attrCap_ ? 1 : 0);
		w.Pod<std::uint8_t>(attrAdaptive_ ? 1 : 0);
		w.Pod(attrVramFree_);
		w.Pod<std::uint8_t>(residencyHigh_.load(std::memory_order_relaxed) ? 1 : 0);
		w.Pod<std::uint8_t>(materialsEnabled_ ? 1 : 0);
		w.Pod(msPerTriEma_);
		w.Pod(prepBaseEma_);
		w.Pod<std::uint8_t>(emitOverride_ ? 1 : 0);
		w.Pod<std::uint8_t>(ready_ ? 1 : 0);
		a_recorder.Write(RecOp::CarriedState, w);
	}

	bool Backend::ApplyCarriedState(RecReader& a_r, std::string& o_note)
	{
		skinKeep_ = a_r.Pod<std::uint8_t>() != 0;
		alphaPrealloc_ = a_r.Pod<std::uint8_t>() != 0;
		attrCap_ = a_r.Pod<std::uint8_t>() != 0;
		attrAdaptive_ = a_r.Pod<std::uint8_t>() != 0;
		attrVramFree_ = a_r.Pod<std::uint64_t>();
		residencyHigh_.store(a_r.Pod<std::uint8_t>() != 0, std::memory_order_relaxed);
		materialsEnabled_ = a_r.Pod<std::uint8_t>() != 0;
		msPerTriEma_ = a_r.Pod<double>();
		prepBaseEma_ = a_r.Pod<double>();
		const bool emitOverride = a_r.Pod<std::uint8_t>() != 0;
		const bool wasReady = a_r.Pod<std::uint8_t>() != 0;
		o_note = std::format("emitOverride {} (not replayed: it reads game forms; the material table is D3D11 shading input only), recorded Backend ready at attach: {}",
			emitOverride ? "set" : "none", wasReady);
		return !wasReady;
	}

	bool Backend::AttachRecorder(Recorder* a_recorder, std::string& o_error)
	{
		if (a_recorder && ready_) {
			o_error = "the Backend is running (a pair records from a stopped Backend: Initialize is the stream's first call)";
			return false;
		}
		recorder_ = a_recorder;
		if (a_recorder)
			WriteCarriedState(*a_recorder);
		return true;
	}

	// ---- Decoders (BackendReplay.h; tools\screplay) ----
	std::unique_ptr<ChunkGeometry> RecGetChunk(RecReader& a_r)
	{
		const auto tag = a_r.Pod<std::uint8_t>();
		if (tag == 0)
			return nullptr;
		auto g = std::make_unique<ChunkGeometry>();
		g->positions = a_r.Vec<float>();
		g->indices = a_r.Vec<std::uint32_t>();
		g->alphaUV = a_r.Vec<std::uint32_t>();
		g->attributes = a_r.Vec<std::uint32_t>();
		a_r.Raw(g->colorSum, sizeof(g->colorSum));
		g->colorVertices = a_r.Pod<double>();
		g->plainVertices = a_r.Pod<double>();
		if (tag == 2)
			(void)a_r.Vec<std::uint32_t>();  // the model's own vertex normals: not read any more
		g->smoothStart = tag >= 2;
		return g;
	}
	std::unique_ptr<SkinGeometry> RecGetSkin(RecReader& a_r)
	{
		const auto tag = a_r.Pod<std::uint8_t>();
		if (tag == 0)
			return nullptr;
		auto g = std::make_unique<SkinGeometry>();
		g->vertices = a_r.Vec<SkinVertex>();
		g->indices = a_r.Vec<std::uint32_t>();
		g->alphaUV = a_r.Vec<std::uint32_t>();
		g->attributes = a_r.Vec<std::uint32_t>();
		g->normals = a_r.Vec<std::uint32_t>();
		g->boneCount = a_r.Pod<std::uint32_t>();
		g->grouped = a_r.Pod<std::uint8_t>() != 0;
		g->inheritAttr = a_r.Pod<std::uint32_t>();
		g->keepRest = a_r.Pod<std::uint8_t>() != 0;
		if (tag >= 2)  // (54n E) the Smooth Coarse Heads request
			g->tessRequest = a_r.Pod<std::uint8_t>();  // (54o E2) 1 = 54n, 2 = welded with the crease
		if (tag >= 3)  // (54o E2b) Faces: Normals Follow Expressions
			g->faceNormals = a_r.Pod<std::uint8_t>() != 0;
		if (tag >= 4) {  // (54r F1) the weight term
			g->weightErr = a_r.Pod<float>();
			g->weightDegenerate = a_r.Pod<std::uint32_t>();
		}
		if (tag >= 5)  // (F2-D) the skin bit
			g->skin = a_r.Pod<std::uint8_t>() != 0;  // any bit: 54u streams also set bit 1 (a head mark no rule reads any more)

		return g;
	}
	std::unique_ptr<WindGeometry> RecGetWind(RecReader& a_r)
	{
		if (a_r.Pod<std::uint8_t>() == 0)
			return nullptr;
		auto g = std::make_unique<WindGeometry>();
		g->vertices = a_r.Vec<WindVertex>();
		g->indices = a_r.Vec<std::uint32_t>();
		g->opaque = a_r.Pod<std::uint8_t>() != 0;
		return g;
	}
	RecTexture RecGetTexture(RecReader& a_r)
	{
		RecTexture t;
		t.id = a_r.Pod<std::uint64_t>();
		t.desc = a_r.Pod<D3D11_TEXTURE2D_DESC>();
		return t;
	}
	RecView RecGetView(RecReader& a_r)
	{
		RecView v;
		v.id = a_r.Pod<std::uint64_t>();
		v.desc = a_r.Pod<D3D11_SHADER_RESOURCE_VIEW_DESC>();
		return v;
	}
	RecEmission RecGetEmission(RecReader& a_r)
	{
		RecEmission e;
		e.present = a_r.Pod<std::uint8_t>() != 0;
		if (!e.present)
			return e;
		a_r.Raw(e.emission.ownProduct, sizeof(e.emission.ownProduct));
		e.emission.emits = a_r.Pod<std::uint8_t>() != 0;
		a_r.Raw(e.emission.color, sizeof(e.emission.color));
		e.emission.mult = a_r.Pod<float>();
		e.sourceId = a_r.Pod<std::uint64_t>();
		a_r.Raw(e.source, sizeof(e.source));
		e.regionId = a_r.Pod<std::uint64_t>();
		e.emission.glowMap = a_r.Pod<std::uint8_t>() != 0;
		e.glowTexture = RecGetTexture(a_r);
		e.glowView = RecGetView(a_r);
		return e;
	}

	void RecGetFrameInput(RecReader& a_r, FrameInput& o_in, RecFrameStorage& io_s)
	{
		o_in = FrameInput{};
		o_in.constants = a_r.Pod<TraceConstants>();
		o_in.renderWidth = a_r.Pod<std::uint32_t>();
		o_in.renderHeight = a_r.Pod<std::uint32_t>();
		o_in.cameraX = a_r.Pod<double>();
		o_in.cameraY = a_r.Pod<double>();
		o_in.cameraZ = a_r.Pod<double>();
		o_in.buildTriangleBudget = a_r.Pod<std::uint32_t>();
		o_in.validate = a_r.Pod<std::uint8_t>() != 0;
		o_in.maxBuilds = a_r.Pod<std::uint32_t>();
		o_in.buildCpuMs = a_r.Pod<float>();
		o_in.skinUploadCpuMs = a_r.Pod<float>();
		o_in.deferWait = a_r.Pod<std::uint8_t>() != 0;
		o_in.sun = a_r.Pod<std::uint8_t>() != 0;
		o_in.charProbe = a_r.Pod<std::uint8_t>() != 0;
		io_s.afterReady = a_r.Pod<std::uint8_t>() != 0;
		o_in.reflectTags = a_r.Pod<std::uint8_t>() != 0;
		o_in.materials = a_r.Pod<std::uint8_t>() != 0;
		o_in.characterNormals = a_r.Pod<std::uint8_t>() != 0;
		o_in.debugTools = a_r.Pod<DebugToolsInput>();
		if (a_r.Pod<std::uint8_t>()) {
			const auto count = a_r.Pod<std::uint32_t>();
			std::vector<std::uint8_t> mask((count + 7) / 8);
			if (!mask.empty())
				a_r.Raw(mask.data(), mask.size());
			io_s.instances.resize(count);
			for (std::uint32_t i = 0; i < count; ++i) {
				if (!(mask[i / 8] & (1u << (i % 8))))
					continue;
				const auto p = a_r.Pod<PackedInstance>();
				Instance& d = io_s.instances[i];
				d = Instance{};
				d.blas = p.blas;
				d.x = p.x;
				d.y = p.y;
				d.z = p.z;
				std::memcpy(d.m, p.m, sizeof(d.m));
				d.category = static_cast<InstanceCategory>(p.category);
				d.hasExpected = p.hasExpected != 0;
				std::memcpy(d.expectMin, p.expectMin, sizeof(d.expectMin));
				std::memcpy(d.expectMax, p.expectMax, sizeof(d.expectMax));
				d.refID = p.refID;
				d.alphaInfo = p.alphaInfo;
				d.twoSided = p.twoSided != 0;
				d.moving = p.moving != 0;
				d.material = p.material;
				d.attrBlas = p.attrBlas;
			}
			o_in.instances = &io_s.instances;
		}
		if (const std::uint8_t form = a_r.Pod<std::uint8_t>(); form != 0) {
			// (U1-1) Form 2 carries each draw's deformation version. Form 1 (a stream recorded before the versions) has none, and the replay must
			// not take such draws as matching without saying so. THE ASSUMPTION, stated to the reader by FrameInput::skinVersionsAssumed (the
			// Backend logs it, the published table carries the flag, the Receiver Match record a bit):
			//   - each draw list that differs from the one decoded before it is a new frame (the prepare and the execute input of one frame are
			//     the same list);
			//   - a draw that is skinned (not reused) is posed and morphed in that frame;
			//   - a reused draw holds the pose of the last frame the stream gave bones for its shape, and that pose is taken as STILL: bound 0.
			//     Exact for the still-pose reuse of a paused game (bit-identical bones); the bone-noise tolerance (47p) lets it be off by its
			//     1e-4 relative bound, and an off-frame (47q) or culled (47u) reuse cannot be told from a still one in such a stream.
			std::vector<PackedSkinDraw> packed;
			std::vector<PackedSkinDraw2> packed2;
			std::vector<float> morphBounds;  // (54r F3) the third form's
			if (form == 3) {
				const auto packed3 = a_r.Vec<PackedSkinDraw3>();
				packed2.reserve(packed3.size());
				morphBounds.reserve(packed3.size());
				for (const auto& p : packed3) {
					packed2.push_back(p.draw2);
					morphBounds.push_back(p.morphBound);
				}
			} else if (form == 2)
				packed2 = a_r.Vec<PackedSkinDraw2>();
			if (form >= 2) {
				packed.reserve(packed2.size());
				for (const auto& p : packed2)
					packed.push_back(p.draw);
			} else {
				packed = a_r.Vec<PackedSkinDraw>();
				const std::size_t bytes = packed.size() * sizeof(PackedSkinDraw);
				if (io_s.assumedSkinFrame == 0 || bytes != io_s.assumedSkinDraws.size() || (bytes != 0 && std::memcmp(packed.data(), io_s.assumedSkinDraws.data(), bytes) != 0)) {
					++io_s.assumedSkinFrame;
					io_s.assumedSkinDraws.assign(reinterpret_cast<const std::uint8_t*>(packed.data()), reinterpret_cast<const std::uint8_t*>(packed.data()) + bytes);
				}
				o_in.skinVersionsAssumed = true;
			}
			io_s.skinDraws.assign(packed.size(), SkinDraw{});
			for (std::size_t i = 0; i < packed.size(); ++i) {
				const auto& p = packed[i];
				auto& d = io_s.skinDraws[i];
				if (form >= 2) {
					d.frame = packed2[i].frame;
					d.poseFrame = packed2[i].poseFrame;
					d.morphFrame = packed2[i].morphFrame;
					d.poseBound = packed2[i].poseBound;
					d.morphBound = i < morphBounds.size() ? morphBounds[i] : -1.0f;  // (54r F3)
				} else {
					d.frame = io_s.assumedSkinFrame;
					d.morphFrame = io_s.assumedSkinFrame;
					if (p.reuse == 0) {
						d.poseFrame = io_s.assumedSkinFrame;
						io_s.assumedSkinned[p.shape] = io_s.assumedSkinFrame;
					} else if (const auto last = io_s.assumedSkinned.find(p.shape); last != io_s.assumedSkinned.end()) {
						d.poseFrame = last->second;
						d.poseBound = 0.0f;
					}
				}
				d.shape = p.shape;
				d.x = p.x;
				d.y = p.y;
				d.z = p.z;
				d.boneOffset = p.boneOffset;
				d.alphaInfo = p.alphaInfo;
				d.npc = p.npc == 1;
				d.world = p.npc == 2;
				d.owner = p.owner;
				d.reuse = p.reuse != 0;
				d.group = p.group;
				d.material = p.material;
				d.supersededBy = p.supersededBy;
				d.partClass = p.partClass;
			}
			o_in.skinDraws = &io_s.skinDraws;
		}
		if (a_r.Pod<std::uint8_t>()) {
			io_s.bones = a_r.Vec<float>();
			o_in.skinBones = &io_s.bones;
		}
		if (a_r.Pod<std::uint8_t>()) {
			auto& pl = io_s.point;
			pl = PointLightInput{};
			pl.constants = a_r.Pod<PointTraceConstants>();
			pl.sourceBytes = a_r.Pod<std::uint32_t>();
			io_s.sources.resize(pl.sourceBytes);
			if (pl.sourceBytes)
				a_r.Raw(io_s.sources.data(), pl.sourceBytes);
			pl.sources = io_s.sources.data();
			pl.scan = a_r.Pod<std::uint32_t>();
			pl.alpha = a_r.Pod<std::uint8_t>() != 0;
			(void)a_r.Pod<PointUnused>();
			pl.wide = a_r.Pod<std::uint8_t>() != 0;
			(void)a_r.Pod<std::array<std::uint8_t, 3>>();  // the unused bytes (older recordings carry values)
			pl.remainder = a_r.Pod<std::uint8_t>() != 0;
			if (a_r.Pod<std::uint8_t>()) {
				io_s.pairs.resize(kPointPairs * 64);
				a_r.Raw(io_s.pairs.data(), io_s.pairs.size());
				pl.pairs = io_s.pairs.data();
			}
			const std::uint8_t more = a_r.Pod<std::uint8_t>();
			if (more & 1u) {
				io_s.openings.resize((kPointOpeningProbes + kPointOpenings) * 64);
				a_r.Raw(io_s.openings.data(), io_s.openings.size());
				pl.openings = io_s.openings.data();
			}
			if (more & 2u) {  // (55c)
				io_s.families.resize(kPointFamilyRecords * 64);
				a_r.Raw(io_s.families.data(), io_s.families.size());
				pl.families = io_s.families.data();
				pl.groupCount = a_r.Pod<std::uint32_t>();
				io_s.group.resize(static_cast<std::size_t>(pl.groupCount) * 64);
				if (pl.groupCount)
					a_r.Raw(io_s.group.data(), io_s.group.size());
				pl.group = io_s.group.data();
			}
			o_in.pointLights = &pl;
		}
		if (a_r.Pod<std::uint8_t>()) {
			io_s.hair = a_r.Pod<HairInput>();
			o_in.hair = &io_s.hair;
		}
		if (a_r.Pod<std::uint8_t>()) {
			io_s.ao = a_r.Pod<AOInput>();
			o_in.ao = &io_s.ao;
		}
		if (a_r.Pod<std::uint8_t>()) {
			io_s.reflect = ReflectInput{};
			io_s.reflect.constants = a_r.Pod<ReflectTraceConstants>();
			io_s.reflect.alpha = a_r.Pod<std::uint8_t>() != 0;
			io_s.lamps = a_r.Vec<std::uint32_t>();
			io_s.reflect.lampWords = io_s.lamps.empty() ? nullptr : io_s.lamps.data();
			io_s.reflect.lampWordCount = static_cast<std::uint32_t>(io_s.lamps.size());
			o_in.reflect = &io_s.reflect;
		}
		if (const std::uint8_t fog = a_r.Pod<std::uint8_t>(); fog != 0) {
			const auto v1 = a_r.Pod<FogInputV1>();
			io_s.fog = FogInput{};
			io_s.fog.constants = v1.constants;
			io_s.fog.sun = v1.sun;
			io_s.fog.lights = v1.lights;
			io_s.fog.alpha = v1.alpha;
			io_s.fog.set = v1.set;
			if (fog == 2) {  // (R8)
				const auto flags = a_r.Pod<std::uint8_t>();
				io_s.fog.thisFrame = (flags & 1u) != 0;
				io_s.fog.water = (flags & 2u) != 0;
				io_s.fog.waterConstants = a_r.Pod<FogTraceConstants>();
			}
			o_in.fog = &io_s.fog;
		}
		if (!a_r.Done())
			throw std::runtime_error("frame input: bytes left over (stream version mismatch?)");
	}
}

namespace RayTracingRT
{
	bool RecReadBack(ID3D11Device* a_device, ID3D11DeviceContext* a_context, ID3D11Resource* a_resource, std::vector<std::uint8_t>& o_bytes, nlohmann::json& o_desc,
		std::string& o_error)
	{
		return ReadBack(a_device, a_context, a_resource, o_bytes, o_desc, o_error);
	}
}
