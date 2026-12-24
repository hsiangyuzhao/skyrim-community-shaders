#include "Characters.h"
#include "SceneWalk.h"
#include "Features/Upscaling/WorldCamera.h"  // (54o) the one world-camera read

#include "CharacterCore.h"   // (S1.1a)
#include "SceneCoreEngine.h"  // (S1.1a)

#include "CasterFilter.h"
#include "Scene.h"
#include "RayProbe.h"
#include "RtJobs.h"  // (S1.4a C1) the read lanes are RtJobs fork-join
#include "RtLaps.h"  // (S1.4a C3) capture sub-laps

#include <DirectXPackedVector.h>
#include <array>
#include <unordered_map>
#include <bit>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace RayTracingCharacters
{
	using RayTracingRT::SkinVertex;

	namespace
	{
		constexpr std::uint32_t kMaxPartitions = 64;
		constexpr std::uint32_t kLogLimit = 16;
		constexpr float kStaleDistance = 512.0f;          // skeleton root this far from its actor: not animated, not traced

		std::int64_t Qpc()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}

		double QpcMs()
		{
			static const double toMs = [] {
				LARGE_INTEGER f;
				QueryPerformanceFrequency(&f);
				return f.QuadPart > 0 ? 1000.0 / static_cast<double>(f.QuadPart) : 0.0;
			}();
			return toMs;
		}

		/// Copies engine-owned memory; false instead of a crash if a mod left a bad pointer.
		bool SafeCopy(void* a_destination, const void* a_source, std::size_t a_bytes)
		{
			if (!a_source || a_bytes == 0)
				return false;
			__try {
				std::memcpy(a_destination, a_source, a_bytes);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// The skin instance's pointers, read once (SEH: a mod can leave them dangling).
		struct SkinRefs
		{
			RE::NiSkinData* data = nullptr;
			RE::NiSkinPartition* partition = nullptr;
			RE::NiAVObject** bones = nullptr;
			std::uint32_t boneCount = 0;
			RE::NiSkinData::BoneData* boneData = nullptr;
			std::uint32_t partitions = 0;
			RE::NiSkinPartition::Partition* partitionData = nullptr;
			std::uint32_t vertexCount = 0;
		};

		bool ReadSkinRefs(RE::NiSkinInstance* a_skin, SkinRefs& o_refs)
		{
			__try {
				o_refs.data = a_skin->skinData.get();
				o_refs.partition = a_skin->skinPartition.get();
				o_refs.bones = a_skin->bones;
				if (!o_refs.data || !o_refs.partition || !o_refs.bones)
					return false;
				o_refs.boneCount = o_refs.data->bones;
				o_refs.boneData = o_refs.data->boneData;
				o_refs.partitions = o_refs.partition->numPartitions;
				o_refs.partitionData = o_refs.partition->partitions.data();
				o_refs.vertexCount = o_refs.partition->vertexCount;
				return o_refs.boneData != nullptr && o_refs.partitionData != nullptr;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// Bit i = partition i drawn (BSDismemberSkinInstance: dismembered partitions are not).
		std::uint64_t PartitionMask(RE::NiSkinInstance* a_skin, std::uint32_t a_partitions)
		{
			const std::uint32_t count = std::min(a_partitions, kMaxPartitions);
			std::uint64_t mask = count >= 64 ? ~0ull : ((1ull << count) - 1);
			auto* dismember = netimmerse_cast<RE::BSDismemberSkinInstance*>(a_skin);
			if (!dismember)
				return mask;
			__try {
				const auto& runtime = dismember->GetRuntimeData();
				if (runtime.partitions && static_cast<std::uint32_t>(runtime.numPartitions) == a_partitions) {
					for (std::uint32_t i = 0; i < count; ++i)
						if (!runtime.partitions[i].editorVisible)
							mask &= ~(1ull << i);
				}
			} __except (EXCEPTION_EXECUTE_HANDLER) {
			}
			return mask;
		}

		std::uint64_t Mix(std::uint64_t a_hash, std::uint64_t a_value)
		{
			a_hash ^= a_value + 0x9E3779B97F4A7C15ull + (a_hash << 6) + (a_hash >> 2);
			return a_hash;
		}

		/// Identity of what a shape looks like now: a change (equip, dismember, new skin) recaptures it.
		/// (53k) o_parts: what went into it (the refresh log names the part that changed).
		std::uint64_t Signature(RE::BSGeometry* a_geometry, SigParts* o_parts = nullptr)
		{
			SigParts parts{};
			const auto& runtime = a_geometry->GetGeometryRuntimeData();
			std::uint64_t hash = Mix(0, reinterpret_cast<std::uintptr_t>(a_geometry));
			hash = Mix(hash, reinterpret_cast<std::uintptr_t>(runtime.rendererData));
			parts.renderer = reinterpret_cast<std::uintptr_t>(runtime.rendererData);
			if (auto* skin = runtime.skinInstance.get()) {
				hash = Mix(hash, reinterpret_cast<std::uintptr_t>(skin));
				parts.skin = reinterpret_cast<std::uintptr_t>(skin);
				SkinRefs refs;
				if (ReadSkinRefs(skin, refs)) {
					hash = Mix(hash, reinterpret_cast<std::uintptr_t>(refs.partition));
					hash = Mix(hash, refs.vertexCount);
					parts.partitionMask = PartitionMask(skin, refs.partitions);
					hash = Mix(hash, parts.partitionMask);
					parts.partition = reinterpret_cast<std::uintptr_t>(refs.partition);
					parts.vertexCount = refs.vertexCount;
				}
			} else if (auto* triShape = a_geometry->AsTriShape()) {
				hash = Mix(hash, triShape->GetTrishapeRuntimeData().vertexCount);
				parts.vertexCount = triShape->GetTrishapeRuntimeData().vertexCount;
			}
			if (o_parts)
				*o_parts = parts;
			return hash;
		}

		/// (53k) The first part of a signature that differs, as log text.
		const char* SigChange(const SigParts& a_old, const SigParts& a_new)
		{
			if (a_old.renderer != a_new.renderer)
				return "vertex data (renderer data)";
			if (a_old.skin != a_new.skin)
				return "skin instance";
			if (a_old.partition != a_new.partition)
				return "skin partition";
			if (a_old.vertexCount != a_new.vertexCount)
				return "vertex count";
			if (a_old.partitionMask != a_new.partitionMask)
				return "visible partitions (dismember)";
			return "identity";
		}

		/// (49m) Refresh Changed Character Shapes: a sample of the positions Capture reads, kContentSamples vertices spread over the shape
		/// (a face's morphed positions; else the skin partition's CPU vertex copy, 8 bytes at the position: half3 + one more half, or the
		/// first two floats). 0 = none (a rigid shape, or nothing readable). Read without the engine's lock: a torn read only means one early
		/// re-capture.
		/// (53k) o_samples (optional, kContentSamples x 3 floats): the sampled positions decoded (face: x y z; skin partition: half x y z, or the
		/// float x y of a full-precision layout with z 0), for the refresh log's "largest sample move". o_face: the face's morphed positions were read.
		std::uint64_t ContentHash(RE::BSGeometry* a_geometry, float* o_samples = nullptr, bool* o_face = nullptr)
		{
			if (o_samples)
				std::fill_n(o_samples, kContentSamples * 3, 0.0f);
			if (o_face)
				*o_face = false;
			const auto& runtime = a_geometry->GetGeometryRuntimeData();
			auto* skin = runtime.skinInstance.get();
			if (!skin)
				return 0;
			SkinRefs refs;
			if (!ReadSkinRefs(skin, refs) || refs.vertexCount == 0 || refs.partitions == 0)
				return 0;
			const std::uint32_t count = refs.vertexCount;
			std::uint64_t hash = Mix(0x51ED27A3ull, count);
			bool any = false;
			if (a_geometry->GetType().get() == RE::BSGeometry::Type::kDynamicTriShape) {
				auto& dynamicData = static_cast<RE::BSDynamicTriShape*>(a_geometry)->GetDynamicTrishapeRuntimeData();
				const auto* base = static_cast<const std::uint8_t*>(dynamicData.dynamicData);
				if (base && dynamicData.dataSize >= static_cast<std::size_t>(count) * 16) {
					for (std::uint32_t i = 0; i < kContentSamples; ++i) {
						const std::size_t v = (static_cast<std::size_t>(i) * 2 + 1) * count / (kContentSamples * 2);
						std::uint64_t bits[2]{};
						if (SafeCopy(bits, base + v * 16, 12)) {
							hash = Mix(Mix(hash, bits[0]), bits[1]);
							any = true;
							if (o_samples)
								std::memcpy(o_samples + i * 3, bits, sizeof(float) * 3);
						}
					}
					if (o_face)
						*o_face = any;
				}
			}
			if (!any) {
				RE::NiSkinPartition::Partition partition{};
				if (!SafeCopy(&partition, refs.partitionData, sizeof(partition)) || !partition.buffData)
					return 0;
				RE::BSGraphics::TriShape buffer{};
				if (!SafeCopy(&buffer, partition.buffData, sizeof(buffer)) || !buffer.rawVertexData)
					return 0;
				std::uint64_t descBits = 0;
				std::memcpy(&descBits, &buffer.vertexDesc, sizeof(descBits));
				const std::uint32_t stride = static_cast<std::uint32_t>(descBits & 0xF) * 4;
				const std::uint32_t offset = buffer.vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
				if (stride == 0 || !(buffer.vertexDesc.GetFlags() & RE::BSGraphics::Vertex::VF_VERTEX) || offset + 8 > stride)
					return 0;
				const bool fullPrecision = (buffer.vertexDesc.GetFlags() & RE::BSGraphics::Vertex::VF_FULLPREC) != 0;
				for (std::uint32_t i = 0; i < kContentSamples; ++i) {
					const std::size_t v = (static_cast<std::size_t>(i) * 2 + 1) * count / (kContentSamples * 2);
					std::uint64_t bits = 0;
					if (SafeCopy(&bits, buffer.rawVertexData + v * stride + offset, 8)) {
						hash = Mix(hash, bits);
						any = true;
						if (o_samples) {
							if (fullPrecision) {
								std::memcpy(o_samples + i * 3, &bits, sizeof(float) * 2);
							} else {
								DirectX::PackedVector::HALF h[4];
								std::memcpy(h, &bits, sizeof(h));
								for (int a = 0; a < 3; ++a)
									o_samples[i * 3 + a] = DirectX::PackedVector::XMConvertHalfToFloat(h[a]);
							}
						}
					}
				}
			}
			return any ? (hash == 0 ? 1 : hash) : 0;
		}

		/// (53k) Character Refresh: Update in Place. The rest positions Capture would read now (a face's morphed positions under its lock, else
		/// the skin partition's CPU vertex copy at the position attribute, float3 or half3), a_vertexCount x 3 floats. False: not readable.
		bool ReadRestPositions(RE::BSGeometry* a_geometry, std::uint32_t a_vertexCount, std::vector<float>& o_positions)
		{
			const auto& runtime = a_geometry->GetGeometryRuntimeData();
			auto* skin = runtime.skinInstance.get();
			if (!skin || a_vertexCount == 0)
				return false;
			SkinRefs refs;
			if (!ReadSkinRefs(skin, refs) || refs.vertexCount != a_vertexCount || refs.partitions == 0)
				return false;
			o_positions.resize(static_cast<std::size_t>(a_vertexCount) * 3);
			if (a_geometry->GetType().get() == RE::BSGeometry::Type::kDynamicTriShape) {
				auto& dynamicData = static_cast<RE::BSDynamicTriShape*>(a_geometry)->GetDynamicTrishapeRuntimeData();
				static thread_local std::vector<float> morphed;
				morphed.resize(static_cast<std::size_t>(a_vertexCount) * 4);
				bool copied = false;
				{
					RE::BSSpinLockGuard lock(dynamicData.lock);
					if (dynamicData.dynamicData && dynamicData.dataSize >= morphed.size() * sizeof(float))
						copied = SafeCopy(morphed.data(), dynamicData.dynamicData, morphed.size() * sizeof(float));
				}
				if (copied) {
					for (std::uint32_t v = 0; v < a_vertexCount; ++v)
						std::copy_n(morphed.data() + static_cast<std::size_t>(v) * 4, 3, o_positions.data() + static_cast<std::size_t>(v) * 3);
					return true;
				}
				// Capture falls back to the partition's copy too.
			}
			RE::NiSkinPartition::Partition partition{};
			if (!SafeCopy(&partition, refs.partitionData, sizeof(partition)) || !partition.buffData)
				return false;
			RE::BSGraphics::TriShape buffer{};
			if (!SafeCopy(&buffer, partition.buffData, sizeof(buffer)) || !buffer.rawVertexData)
				return false;
			const auto& desc = buffer.vertexDesc;
			std::uint64_t descBits = 0;
			std::memcpy(&descBits, &desc, sizeof(descBits));
			const std::uint32_t stride = static_cast<std::uint32_t>(descBits & 0xF) * 4;
			const auto flags = desc.GetFlags();
			if (stride == 0 || !(flags & RE::BSGraphics::Vertex::VF_VERTEX))
				return false;
			const std::uint32_t offset = desc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
			// Capture's blockSize rule: the position block is full precision when the next attribute starts >= 12 bytes later.
			std::uint32_t next = stride;
			for (std::uint32_t attribute = 0; attribute < RE::BSGraphics::Vertex::VA_COUNT; ++attribute) {
				if (!(flags & (1u << attribute)))
					continue;
				const std::uint32_t o = desc.GetAttributeOffset(static_cast<RE::BSGraphics::Vertex::Attribute>(attribute));
				if (o > offset && o < next)
					next = o;
			}
			const bool full = next > offset && next - offset >= 12;
			if (offset + (full ? 12u : 6u) > stride)
				return false;
			static thread_local std::vector<std::uint8_t> bytes;
			bytes.resize(static_cast<std::size_t>(a_vertexCount) * stride);
			if (!SafeCopy(bytes.data(), buffer.rawVertexData, bytes.size()))
				return false;
			for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
				const std::uint8_t* p = bytes.data() + static_cast<std::size_t>(v) * stride + offset;
				if (full) {
					std::memcpy(o_positions.data() + static_cast<std::size_t>(v) * 3, p, sizeof(float) * 3);
				} else {
					DirectX::PackedVector::HALF h[3];
					std::memcpy(h, p, sizeof(h));
					for (int a = 0; a < 3; ++a)
						o_positions[static_cast<std::size_t>(v) * 3 + a] = DirectX::PackedVector::XMConvertHalfToFloat(h[a]);
				}
			}
			for (const float value : o_positions)
				if (!std::isfinite(value) || std::abs(value) > 1.0e6f)
					return false;
			return true;
		}

		bool HasHdtData(RE::NiAVObject* a_node)
		{
			const std::uint16_t count = a_node->GetExtraDataSize();
			for (std::uint16_t i = 0; i < count && i < 64; ++i) {
				auto* extra = a_node->GetExtraDataAt(i);
				const char* name = extra ? extra->GetName().c_str() : nullptr;
				if (name && (std::strncmp(name, "HDT", 3) == 0 || std::strncmp(name, "hdt", 3) == 0))
					return true;
			}
			return false;
		}

		/// (47p) Bone matrices (3x4, units relative to the actor's origin) equal within float noise: every value within
		/// 1e-4 x max(1, |value|) of the other (rotation 1e-4, translation 0.01 units at 100 units: far below a pixel).
		bool BonesWithinTolerance(const std::vector<float>& a_fresh, const std::vector<float>& a_skinned)
		{
			for (std::size_t i = 0; i < a_fresh.size(); ++i) {
				const float reference = a_skinned[i];
				if (!(std::abs(a_fresh[i] - reference) <= 1e-4f * std::max(1.0f, std::abs(reference))))
					return false;
			}
			return true;
		}

		/// HDT-SMP / HDT-PE parts (their 3D carries the HDT extra data).
		bool IsPhysicsPart(RE::BSGeometry* a_geometry, RE::NiAVObject* a_root)
		{
			int depth = 0;
			for (RE::NiAVObject* node = a_geometry; node && depth < 64; node = node->parent, ++depth) {
				if (HasHdtData(node))
					return true;
				if (node == a_root)
					break;
			}
			return false;
		}

		/// (47g) True when the NIF material alpha (not the fade / property alpha, so actors fading in are unaffected) is
		/// <= 1/255: an invisible helper such as an HDT-SMP collision shape (VirtualGroundBDO, colHeadBDO, colWig*BDO).
		bool InvisibleHelper(RE::BSLightingShaderProperty* a_lighting)
		{
			if (!a_lighting)
				return false;
			__try {
				auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				return material && material->materialAlpha <= 1.0f / 255.0f;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// (S1.1b) The diffuse texture's name as the legacy hair rule reads it (RayTracingShapeClass::LegacyHairKind; "" when unreadable). SEH: no
		/// C++ objects here.
		void ReadHairDiffusePath(RE::BSLightingShaderProperty* a_lighting, char (&o_path)[512])
		{
			o_path[0] = 0;
			if (!a_lighting)
				return;
			__try {
				auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				RE::NiSourceTexture* source = material ? material->diffuseTexture.get() : nullptr;
				const char* name = source ? source->name.c_str() : nullptr;
				if (name)
					strncpy_s(o_path, name, _TRUNCATE);
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				o_path[0] = 0;
			}
		}

		/// (S1.1b) The NIF material alpha (1 when unreadable).
		float ReadMaterialAlpha(RE::BSLightingShaderProperty* a_lighting)
		{
			if (!a_lighting)
				return 1.0f;
			__try {
				auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				return material ? material->materialAlpha : 1.0f;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return 1.0f;
			}
		}

		/// (53z) The BGSHeadPart type of the actor's head part (or extra part) whose editor ID is the shape's name (FaceGen names the head's
		/// shapes after their head parts), -1 when none matches.
		int HeadPartTypeOf(const char* a_name, RE::TESObjectREFR* a_ref)
		{
			if (!a_name || !a_name[0] || !a_ref)
				return -1;
			__try {
				auto* actor = a_ref->As<RE::Actor>();
				auto* npc = actor ? actor->GetActorBase() : nullptr;
				if (!npc || !npc->headParts || npc->numHeadParts <= 0)
					return -1;
				for (std::int32_t i = 0; i < npc->numHeadParts; ++i) {
					RE::BGSHeadPart* part = npc->headParts[i];
					if (!part)
						continue;
					const char* edid = part->formEditorID.c_str();
					if (edid && _stricmp(edid, a_name) == 0)
						return static_cast<int>(part->type.underlying());
					for (RE::BGSHeadPart* extra : part->extraParts) {
						const char* extraId = extra ? extra->formEditorID.c_str() : nullptr;
						if (extraId && _stricmp(extraId, a_name) == 0)
							return static_cast<int>(extra->type.underlying());
					}
				}
			} __except (EXCEPTION_EXECUTE_HANDLER) {
			}
			return -1;
		}

		/// (53z) The shader material's feature (kNone when unreadable).
		RE::BSShaderMaterial::Feature MaterialFeature(RE::BSLightingShaderProperty* a_lighting)
		{
			if (!a_lighting)
				return RE::BSShaderMaterial::Feature::kNone;
			__try {
				auto* material = a_lighting->material;
				return material ? material->GetFeature() : RE::BSShaderMaterial::Feature::kNone;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return RE::BSShaderMaterial::Feature::kNone;
			}
		}

		/// (53z) A BSFaceGenNiNode among the first 3 parents (TinyFacePart's and PartClassOf's walk).
		bool UnderFaceGen(RE::BSGeometry* a_geometry)
		{
			int depth = 0;
			for (RE::NiAVObject* node = a_geometry->parent; node && depth < 3; node = node->parent, ++depth) {
				if (netimmerse_cast<RE::BSFaceGenNiNode*>(node))
					return true;
			}
			return false;
		}

		/// (S1.1 review) The data rules' head-part type: the NPC's own head parts (HeadPartTypeOf), then its race's default head parts for its sex,
		/// which the engine uses for the types the NPC does not override (default eyes, brows, hair). -1 when none matches. The join is FaceGen's
		/// naming convention (editor ID == shape name; a declared convention rule, s11-definitions amendment 8).
		int HeadPartTypeDataOf(const char* a_name, RE::TESObjectREFR* a_ref)
		{
			const int own = HeadPartTypeOf(a_name, a_ref);
			if (own >= 0 || !a_name || !a_name[0] || !a_ref)
				return own;
			__try {
				auto* actor = a_ref->As<RE::Actor>();
				auto* npc = actor ? actor->GetActorBase() : nullptr;
				auto* race = npc ? npc->race : nullptr;
				if (!race)
					return -1;
				const auto sex = npc->GetSex();
				if (sex != RE::SEX::kMale && sex != RE::SEX::kFemale)
					return -1;
				auto* face = race->faceRelatedData[sex];
				if (!face || !face->headParts)
					return -1;
				for (RE::BGSHeadPart* part : *face->headParts) {
					if (!part)
						continue;
					const char* edid = part->formEditorID.c_str();
					if (edid && _stricmp(edid, a_name) == 0)
						return static_cast<int>(part->type.underlying());
					for (RE::BGSHeadPart* extra : part->extraParts) {
						const char* extraId = extra ? extra->formEditorID.c_str() : nullptr;
						if (extraId && _stricmp(extraId, a_name) == 0)
							return static_cast<int>(extra->type.underlying());
					}
				}
			} __except (EXCEPTION_EXECUTE_HANDLER) {
			}
			return -1;
		}

		/// (S1.1b, review SF1) The facts only the data-driven rules need, read for a kept shape when its record is completed (on demand, outside the
		/// capture loop; Characters::CompleteRecords). The legacy decisions were made at capture from dc2a236c9's own reads (Capture).
		RayTracingShapeClass::CharacterFacts ReadClassFacts(RE::BSGeometry* a_geometry, RE::BSLightingShaderProperty* a_lighting, RE::NiAlphaProperty* a_alpha,
			RE::NiAVObject* a_root, RE::TESObjectREFR* a_ref)
		{
			RayTracingShapeClass::CharacterFacts f;
			const char* raw = a_geometry->name.c_str();
			f.name = raw ? raw : "";
			char path[512];
			ReadHairDiffusePath(a_lighting, path);
			f.diffusePath = path;
			f.materialFeature = static_cast<int>(MaterialFeature(a_lighting));
			f.materialAlpha = ReadMaterialAlpha(a_lighting);
			f.invisibleHelper = InvisibleHelper(a_lighting);
			f.underFaceGen = UnderFaceGen(a_geometry);
			f.boundRadius = a_geometry->worldBound.radius;
			f.physics = IsPhysicsPart(a_geometry, a_root);
			f.headPartType = HeadPartTypeOf(raw, a_ref);
			f.headPartTypeData = HeadPartTypeDataOf(raw, a_ref);
			if (a_alpha) {
				f.alphaTest = a_alpha->GetAlphaTesting();
				f.alphaBlend = a_alpha->GetAlphaBlending();
				f.alphaFunc = static_cast<std::uint8_t>((a_alpha->alphaFlags >> 10) & 7);
				f.alphaThreshold = a_alpha->alphaThreshold;
			}
			f.shaderFlags = a_lighting ? static_cast<std::uint64_t>(a_lighting->flags.underlying()) : 0;
			return f;
		}

		struct RawAlpha
		{
			ID3D11Texture2D* texture;
			ID3D11ShaderResourceView* view;
			float materialAlpha;
			float uv[4];
		};

		bool ReadAlpha(RE::BSLightingShaderProperty* a_lighting, RawAlpha& o_source)
		{
			__try {
				auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
				if (!material)
					return false;
				RE::NiSourceTexture* source = material->diffuseTexture.get();
				if (!source || !source->rendererTexture)
					return false;
				o_source.texture = source->rendererTexture->texture;
				o_source.view = source->rendererTexture->resourceView;
				o_source.materialAlpha = material->materialAlpha;
				o_source.uv[0] = material->texCoordOffset[0].x;
				o_source.uv[1] = material->texCoordOffset[0].y;
				o_source.uv[2] = material->texCoordScale[0].x;
				o_source.uv[3] = material->texCoordScale[0].y;
				return o_source.texture != nullptr && o_source.view != nullptr;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// (46m) Every bone's node world transform and skin-to-bone transform (S1.1a: the matrices are CharacterCore::BoneMatrices). SEH: a node may be gone.
		template <class B>
		bool ReadBoneFacts(const B* a_bones, std::size_t a_count, RayTracingCharacterCore::BoneFacts* o_facts)
		{
			__try {
				for (std::size_t i = 0; i < a_count; ++i) {
					const RE::NiAVObject* node = a_bones[i].node.get();
					o_facts[i].present = node != nullptr;
					if (!node)
						continue;
					o_facts[i].world = RayTracingSceneCore::ToXform(node->world);
					o_facts[i].skinToBone = RayTracingSceneCore::ToXform(a_bones[i].skinToBone);
				}
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// (46m) A known shape is still drawn under its actor's root: attached all the way up to it, nothing hidden on the way
		/// (the player's third-person root may be hidden: Enumerate's rule). SEH: a detached part's former parents may be gone.
		bool Attached(RE::NiAVObject* a_geometry, RE::NiAVObject* a_root, bool a_player)
		{
			__try {
				int depth = 0;
				for (RE::NiAVObject* node = a_geometry; node && depth < 64; node = node->parent, ++depth) {
					if (node->GetFlags().any(RE::NiAVObject::Flag::kHidden) && !(a_player && node == a_root))
						return false;
					if (node == a_root)
						return true;
				}
				return false;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		/// (46m) Equip / unequip events (any thread): the references, read (never dereferenced) by the next Update.
		std::mutex g_equipMutex;
		std::vector<const void*> g_equipQueue;
		constexpr std::size_t kEquipQueueMax = 256;

	}

	Characters::~Characters()
	{
		new std::vector<std::unique_ptr<Actor>>(std::move(actors_));
		new std::vector<std::unique_ptr<Actor>>(std::move(retiring_));
	}

	void Characters::SetWorld(std::vector<RayTracingScene::SkinnedRef> a_refs, std::vector<RE::NiPointer<RE::TESObjectREFR>> a_loadedActors, const RayTracingSceneTable::State& a_state)
	{
		loadedActors_ = std::move(a_loadedActors);
		world_ = std::move(a_refs);
		if (!a_state.SameForCharacters(state_))
			RequestFlush();
		worldStale_ = worldStale_ || a_state != state_;
		state_ = a_state;
	}

	void Characters::NoteEquip(const void* a_reference)
	{
		if (!a_reference)
			return;
		std::scoped_lock lock(g_equipMutex);
		if (g_equipQueue.size() >= kEquipQueueMax)
			g_equipQueue.erase(g_equipQueue.begin(), g_equipQueue.begin() + static_cast<std::ptrdiff_t>(kEquipQueueMax / 2));
		g_equipQueue.push_back(a_reference);
	}

	void Characters::ReleaseShape(RayTracingRT::Backend& a_backend, Shape& a_shape, RayTracingSceneTable::Why a_left)
	{
		if (a_shape.geometry) {
			auto& roll = RayTracingSceneTable::TheRoll();
			if (a_shape.registered)
				roll.Untrace(a_shape.geometry.get(), RayTracingSceneTable::Why::NotSeen);
			if (a_shape.held)
				roll.Drop(a_shape.geometry.get(), a_left);
		}
		a_shape.registered = a_shape.held = false;
		if (a_shape.info != RayTracingRT::kInvalidAlphaInfo)
			a_backend.ReleaseAlphaInfo(a_shape.info);
		if (a_shape.texture != RayTracingRT::kInvalidAlphaTexture)
			a_backend.ReleaseAlphaTexture(a_shape.texture);
		a_shape.info = RayTracingRT::kInvalidAlphaInfo;
		a_shape.texture = RayTracingRT::kInvalidAlphaTexture;
		if (a_shape.material != RayTracingRT::kNoMaterial)
			a_backend.ReleaseMaterial(a_shape.material);  // (48g)
		a_shape.material = RayTracingRT::kNoMaterial;
		if (a_shape.handle != RayTracingRT::kInvalidSkin)
			a_backend.ReleaseSkinShape(a_shape.handle);
		a_shape.handle = RayTracingRT::kInvalidSkin;
	}

	void Characters::DropLeft(Actor& a_actor, RayTracingSceneTable::Why a_left)
	{
		for (const auto& [geometry, why] : a_actor.left)
			RayTracingSceneTable::TheRoll().Drop(geometry.get(), a_left);
		a_actor.left.clear();
	}

	void Characters::HoldLeft(Actor& a_actor)
	{
		using RayTracingSceneTable::Why;
		auto& roll = RayTracingSceneTable::TheRoll();
		std::size_t at = 0;
		bool same = true;
		static thread_local std::vector<std::pair<RE::BSGeometry*, Why>> now;
		now.clear();
		for (const auto& found : a_actor.found) {
			if (std::any_of(a_actor.shapes.begin(), a_actor.shapes.end(), [&](const std::unique_ptr<Shape>& a_shape) { return a_shape->geometry.get() == found.geometry; }))
				continue;
			const auto it = a_actor.refused.find(found.signature);
			now.emplace_back(found.geometry, found.why != Why::None ? found.why : it != a_actor.refused.end() ? it->second : a_actor.in ? Why::Building : Why::Budget);
			same = same && at < a_actor.left.size() && a_actor.left[at].first.get() == found.geometry && a_actor.left[at].second == now.back().second;
			++at;
		}
		if (same && at == a_actor.left.size()) {
			for (const auto& [geometry, why] : a_actor.left)
				roll.Set(geometry.get(), why);  // (the scene's entry of a world object may have been made anew)
			return;
		}
		std::vector<std::pair<RE::NiPointer<RE::BSGeometry>, Why>> next;
		next.reserve(now.size());
		for (const auto& [geometry, why] : now) {
			roll.Hold(geometry, RayTracingSceneTable::ClassOf(why, a_actor.world), why);
			next.emplace_back(RE::NiPointer<RE::BSGeometry>(geometry), why);
		}
		DropLeft(a_actor);
		a_actor.left = std::move(next);
	}

	void Characters::ReleaseActor(RayTracingRT::Backend& a_backend, Actor& a_actor)
	{
		// (a world object's shapes keep the scene's entry)
		const auto left = a_actor.world ? RayTracingSceneTable::Why::Building : RayTracingSceneTable::Why::None;
		DropLeft(a_actor, left);
		for (auto* shapes : { &a_actor.shapes, &a_actor.retiringShapes }) {
			for (auto& shape : *shapes)
				ReleaseShape(a_backend, *shape, left);
			shapes->clear();
		}
	}

	void Characters::Untrace(Shape& a_shape, RayTracingSceneTable::Why a_why)
	{
		if (a_shape.registered)
			RayTracingSceneTable::TheRoll().Untrace(a_shape.geometry.get(), a_why);
		a_shape.registered = a_shape.drawable = a_shape.reuse = false;
	}

	void Characters::Retire(std::unique_ptr<Actor> a_actor)
	{
		for (auto* shapes : { &a_actor->shapes, &a_actor->retiringShapes })
			for (auto& shape : *shapes)
				Untrace(*shape);
		retiring_.push_back(std::move(a_actor));
	}

	void Characters::ReleaseAll(RayTracingRT::Backend& a_backend)
	{
		shapeNotes_.clear();  // (53p)
		for (auto* list : { &actors_, &retiring_ }) {
			for (auto& actor : *list)
				ReleaseActor(a_backend, *actor);
			list->clear();
		}
		world_.clear();
		loadedActors_.clear();
		const float maxMs = stats_.maxMs;
		stats_ = {};
		stats_.maxMs = maxMs;
	}

	void Characters::EndFrame(RayTracingRT::Backend& a_backend)
	{
		for (auto& actor : retiring_)
			ReleaseActor(a_backend, *actor);
		retiring_.clear();
		for (auto& actor : actors_) {
			if (!actor->retiringShapes.empty() && events_.size() < 64) {
				// (50p) D2: shapes replaced (equip, a changed part): whether the parts captured for it in the last 2 frames were built by the time
				// the old ones go (not built yet: its merged BLAS must change while the new parts wait for their upload / build).
				std::uint32_t fresh = 0, ready = 0;
				for (const auto& shape : actor->shapes) {
					if (shape->capturedFrame + 1 >= frame_) {
						++fresh;
						ready += a_backend.IsSkinShapeReady(shape->handle) ? 1 : 0;
					}
				}
				events_.push_back(std::format("Character {}: {} shape(s) replaced and released now; new shapes captured in the last 2 frames: {}, of which built: {}",
					ActorName(actor->ref.get()), actor->retiringShapes.size(), fresh, ready));
			}
			for (auto& shape : actor->retiringShapes)
				ReleaseShape(a_backend, *shape);
			actor->retiringShapes.clear();
		}
	}

	/// (50p) The reference's display name, SEH-protected (no C++ objects here: __try cannot unwind them).
	static const char* SafeDisplayName(RE::TESObjectREFR* a_ref)
	{
		__try {
			return a_ref->GetDisplayFullName();
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return nullptr;
		}
	}

	int Characters::SnapshotHeadPartType(const char* a_name, RE::TESObjectREFR* a_ref) { return HeadPartTypeOf(a_name, a_ref); }

	int Characters::SnapshotHeadPartTypeData(const char* a_name, RE::TESObjectREFR* a_ref) { return HeadPartTypeDataOf(a_name, a_ref); }

	std::uint64_t Characters::SnapshotPartitionMask(RE::NiSkinInstance* a_skin, std::uint32_t a_partitions) { return PartitionMask(a_skin, a_partitions); }

	Characters::SnapshotBiped Characters::SnapshotBipedOf(RE::BSGeometry* a_geometry, RE::TESObjectREFR* a_ref)
	{
		// (S1.1 snapshot minor 4) The third-person biped object whose part clone is an ancestor of the shape (SEH: a mod can leave it dangling).
		SnapshotBiped out;
		if (!a_geometry || !a_ref)
			return out;
		__try {
			auto* biped = a_ref->GetBiped(false).get();
			if (!biped)
				return out;
			const RE::TESForm* skinNpc = nullptr;
			const RE::TESForm* skinRace = nullptr;
			if (auto* actor = a_ref->As<RE::Actor>()) {
				if (auto* npc = actor->GetActorBase()) {
					skinNpc = npc->skin;
					if (npc->race)
						skinRace = npc->race->skin;
				}
			}
			for (int slot = 0; slot < RE::BIPED_OBJECTS::kTotal && out.slot < 0; ++slot) {
				const auto& object = biped->objects[slot];
				const RE::NiAVObject* clone = object.partClone.get();
				if (!clone)
					continue;
				int depth = 0;
				for (const RE::NiAVObject* up = a_geometry; up && depth < 64; up = up->parent, ++depth) {
					if (up != clone)
						continue;
					out.slot = slot;
					out.itemFormID = object.item ? object.item->GetFormID() : 0;
					out.itemFormType = object.item ? static_cast<int>(object.item->GetFormType()) : -1;
					out.addonFormID = object.addon ? object.addon->GetFormID() : 0;
					out.isSkin = object.item && (object.item == skinNpc || object.item == skinRace);
					break;
				}
			}
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			out = SnapshotBiped{};
		}
		return out;
	}

	std::string Characters::ActorName(const RE::TESObjectREFR* a_ref)
	{
		if (!a_ref)
			return "(none)";
		const char* name = SafeDisplayName(const_cast<RE::TESObjectREFR*>(a_ref));
		return std::format("'{}' ({:08X})", name ? name : "?", a_ref->GetFormID());
	}

	namespace
	{
		// (S1.1 review SF7) The four skips the legacy class rules decide (HairKind / IsPhysicsPart / the alpha test / TinyFacePart).
		bool LegacyDropReason(RayTracingSceneTable::Why a_why)
		{
			using RayTracingSceneTable::Why;
			return a_why == Why::HairOff || a_why == Why::PhysicsOff || a_why == Why::CharacterCutoutsOff || a_why == Why::FacePart;
		}
	}

	void Characters::NoteSkipped(const Actor& a_actor, const RE::BSGeometry* a_geometry, RayTracingSceneTable::Why a_why, const std::string& a_detail)
	{
		if (!a_geometry || (shapeNotes_.size() >= kShapeNotesMax && !shapeNotes_.contains(a_geometry)))
			return;
		auto& note = shapeNotes_[a_geometry];
		note.formID = a_actor.ref ? a_actor.ref->GetFormID() : 0u;
		note.shape = a_geometry->name.c_str() ? a_geometry->name.c_str() : "";
		note.why = a_why;
		note.detail = a_detail;
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		auto* alpha = netimmerse_cast<RE::NiAlphaProperty*>(runtime.properties[RE::BSGeometry::States::kProperty].get());
		note.lighting = lighting != nullptr;
		note.shaderFlags = lighting ? lighting->flags.underlying() : 0;
		note.materialAlpha = ReadMaterialAlpha(lighting);
		note.hasAlphaProperty = alpha != nullptr;
		note.alphaFlags = alpha ? alpha->alphaFlags : std::uint16_t{ 0 };
		note.alphaThreshold = alpha ? alpha->alphaThreshold : std::uint8_t{ 0 };
	}

	void Characters::AssignTwins(Actor& a_actor)
	{
		// (S1.1b, spec-s11 section 4) The draw copies' rule at capture: two cut-outs of the actor's legacy hair class with equal vertex / triangle / bone
		// counts, the same bone nodes in the same order and every sampled rest position within 1e-3; the dropped copy has the higher raster
		// threshold, else the later capture. Recorded (twinOf / twinRole); nothing consumes it.
		std::vector<RayTracingShapeClass::TwinFacts> facts;
		facts.reserve(a_actor.shapes.size());
		for (std::uint32_t i = 0; i < a_actor.shapes.size(); ++i) {
			auto& shape = *a_actor.shapes[i];
			shape.record.twinOf = UINT32_MAX;
			shape.record.twinRole = RayTracingShapeClass::TwinRole::None;
			auto& f = facts.emplace_back();
			f.index = i;
			f.hairPart = shape.PartClass() == RayTracingShapeClass::kPartHair;
			f.cutout = shape.alpha;
			f.vertices = shape.vertices;
			f.triangles = shape.triangles;
			f.bones = static_cast<std::uint32_t>(shape.bones.size());
			for (const auto& bone : shape.bones)
				f.boneNodes.push_back(reinterpret_cast<std::uintptr_t>(bone.node.get()));
			std::copy_n(shape.twinSamples, RayTracingShapeClass::kTwinSamples * 3, f.samples);
			f.samplesValid = shape.twinSamplesOk;
			f.threshold = shape.record.alphaThreshold;
			f.captureOrder = shape.record.recordId;
		}
		for (const auto& pair : RayTracingShapeClass::FindHairTwins(facts)) {
			auto& keep = a_actor.shapes[pair.keep]->record;
			auto& drop = a_actor.shapes[pair.drop]->record;
			keep.twinRole = RayTracingShapeClass::TwinRole::Keep;
			keep.twinOf = drop.recordId;
			drop.twinRole = RayTracingShapeClass::TwinRole::Drop;
			drop.twinOf = keep.recordId;
		}
	}

	void Characters::CompleteRecord(const Actor& a_actor, Shape& a_shape)
	{
		// (S1.1 review SF1) The class facts of a kept shape (ReadClassFacts, the biped object, the owner role) and its data class. The legacy
		// column was decided at capture; only the tiny-face field is filled here when the capture did not ask that rule (recorded only).
		// (S1.2 review S6) The actor's 3D changed since the capture (the test Characters::Update uses: Get3D(false) against the root it holds):
		// the shape's facts no longer describe what was captured. Stale: not read, left out of the counts.
		if (a_actor.ref && a_shape.record.ownerRoot != reinterpret_cast<std::uintptr_t>(a_actor.ref->Get3D(false))) {
			a_shape.record.stale = true;
			return;
		}
		auto* geometry = a_shape.geometry.get();
		const auto& runtime = geometry->GetGeometryRuntimeData();
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		auto* alphaProperty = netimmerse_cast<RE::NiAlphaProperty*>(runtime.properties[RE::BSGeometry::States::kProperty].get());
		RayTracingShapeClass::CharacterFacts facts = ReadClassFacts(geometry, lighting, alphaProperty, a_actor.root.get(), a_actor.ref.get());
		const auto biped = SnapshotBipedOf(geometry, a_actor.ref.get());
		facts.bipedSlot = biped.slot;
		facts.itemFormID = biped.itemFormID;
		facts.addonFormID = biped.addonFormID;
		facts.itemFormType = biped.itemFormType;
		facts.isSkinItem = biped.isSkin;
		auto* actorForm = a_actor.ref ? a_actor.ref->As<RE::Actor>() : nullptr;
		facts.ownerRole = a_actor.player ? RayTracingShapeClass::OwnerRole::Player :
		                  (actorForm && actorForm->IsPlayerTeammate() ? RayTracingShapeClass::OwnerRole::Follower : RayTracingShapeClass::OwnerRole::Other);
		auto& record = a_shape.record;
		if (auto* base = a_actor.ref ? a_actor.ref->GetBaseObject() : nullptr) {
			record.baseFormID = base->GetFormID();
			record.baseFormType = static_cast<std::uint8_t>(base->GetFormType());
		}
		RayTracingShapeClass::FillCharacterFacts(facts, record);
		if (!a_shape.tinyChecked && !a_shape.Hair())
			record.legacyTinyFace = RayTracingShapeClass::LegacyTinyFace(facts, strictAlpha_);
		RayTracingShapeClass::ClassifyCharacter(facts, record);
	}

	bool Characters::CompleteRecordGuarded(Characters& a_self, const Actor& a_actor, Shape& a_shape)
	{
		// SEH: the reads walk the shape's parents and the actor's base and biped (a mod can leave them dangling).
		__try {
			a_self.CompleteRecord(a_actor, a_shape);
			return true;
		} __except (EXCEPTION_EXECUTE_HANDLER) {
			return false;
		}
	}

	void Characters::CompleteRecords()
	{
		const std::int64_t start = Qpc();
		std::uint32_t done = 0;
		for (auto* list : { &actors_, &retiring_ })
			for (auto& actor : *list)
				for (auto* shapes : { &actor->shapes, &actor->retiringShapes })
					for (auto& shape : *shapes) {
						if (!shape->record.pending || !shape->geometry)
							continue;
						if (!CompleteRecordGuarded(*this, *actor, *shape))
							shape->record.dataClass = RayTracingShapeClass::DataClass::Undetermined;  // unreadable: stays undetermined
						shape->record.pending = false;
						++done;
					}
		if (done > 0)
			recordClock_.AddComplete(static_cast<double>(Qpc() - start) * QpcMs());
	}

	Characters::RecordCounts Characters::RecordSummary() const
	{
		RecordCounts counts;
		counts.clock = recordClock_;
		for (const auto& [geometry, note] : shapeNotes_)  // (S1.1 review SF7) left out by the legacy rules (no record)
			counts.dropped += LegacyDropReason(note.why) ? 1u : 0u;
		for (const auto& actor : actors_) {
			for (const auto& shape : actor->shapes) {
				++counts.records;
				counts.twinPairs += shape->record.twinRole == RayTracingShapeClass::TwinRole::Drop ? 1u : 0u;
				if (shape->record.stale) {  // (S1.2 review S6) its 3D changed after the capture: not compared
					++counts.stale;
					continue;
				}
				counts.disagreements += RayTracingShapeClass::Disagreements(shape->record).empty() ? 0u : 1u;
				counts.undetermined += shape->record.dataClass == RayTracingShapeClass::DataClass::Undetermined ? 1u : 0u;
			}
		}
		return counts;
	}

	void Characters::LogShapeClassReport() const
	{
		std::uint32_t lines = 0;
		for (const auto& actor : actors_) {
			for (const auto& shape : actor->shapes) {
				const auto& r = shape->record;
				const auto differs = RayTracingShapeClass::Disagreements(r);
				if (differs.empty())
					continue;
				std::string what;
				for (const char* d : differs)
					what += std::string(what.empty() ? "" : ", ") + d;
				logger::info("[RayTracing] Shape class: {} '{}' legacy {} | data {} ({}, {}) | differs: {} | inputs: feature {}, material alpha {:.3f}, head part {}, biped slot {} "
							 "(item {:08X}, skin {}), owner {}, alpha test {} blend {}",
					ActorName(actor->ref.get()), r.name, RayTracingShapeClass::LegacySummary(r), RayTracingShapeClass::DataClassName(r.dataClass),
					RayTracingShapeClass::RuleName(r.dataRule), RayTracingShapeClass::ConfidenceName(r.confidence), what, r.materialFeature, r.materialAlpha, r.headPartType,
					r.bipedSlot, r.itemFormID, r.isSkinItem, static_cast<int>(r.ownerRole), r.alphaTest, r.alphaBlend);
				++lines;
			}
		}
		logger::info("[RayTracing] Shape class report (characters): {} shape(s) whose data class differs from the legacy decision", lines);
		// (S1.1 review SF7) Records without a data class, by the missing input (never counted as a difference), and the shapes left out before a
		// record, by reason (the legacy rules' four skips are the comparable ones).
		std::map<std::string, std::uint32_t> undetermined, dropped;
		for (const auto& actor : actors_)
			for (const auto& shape : actor->shapes)
				if (shape->record.dataClass == RayTracingShapeClass::DataClass::Undetermined)
					++undetermined[RayTracingShapeClass::RuleName(shape->record.dataRule)];
		for (const auto& [geometry, note] : shapeNotes_)
			++dropped[std::string(LegacyDropReason(note.why) ? "legacy rule: " : "other: ") + RayTracingSceneTable::Text(note.why)];
		for (const auto& [rule, count] : undetermined)
			logger::info("[RayTracing] Shape records (characters): undetermined by missing input {}: {}", rule, count);
		for (const auto& [why, count] : dropped)
			logger::info("[RayTracing] Shape records (characters): left out before a record, {}: {}", why, count);
	}

	std::vector<std::string> Characters::ShapeReport(const RayTracingRT::Backend& a_backend) const
	{
		// (53p) Per actor: every captured shape with its kind and state, then the shapes left out (as judged when first seen; a part since
		// unequipped may still be listed).
		std::vector<std::string> lines;
		for (const auto& actor : actors_) {
			const std::uint32_t formID = actor->ref ? actor->ref->GetFormID() : 0u;
			lines.push_back(std::format("{}{}{}{}", ActorName(actor->ref.get()), actor->player ? " [player]" : "", actor->bodyOnly ? " [far: its body only]" : "",
				actor->culled ? " [pose held: outside the rays]" : ""));
			for (const auto& shape : actor->shapes) {
				const char* name = shape->geometry && shape->geometry->name.c_str() ? shape->geometry->name.c_str() : "";
				std::string kind = shape->skin ? "skinned" : "rigid";
				if (shape->grouped)
					kind += ", merged";
				if (shape->Physics())
					kind += ", physics";
				if (shape->Hair())
					kind += ", hair";
				if (shape->alpha)
					kind += ", cut-out";
				if (shape->face)
					kind += ", face";
				if (shape->remappedVertices > 0)  // (54j)
					kind += std::format(", bones read differently by the old rule ({} of {} vertices)", shape->remappedVertices, shape->vertices);
				const char* state = RayTracingSceneTable::TheRoll().Find(shape->geometry.get()).Lamps() ? "TRACED" : "TRACED, but not by the point lights (their quality leaves cut-outs out outdoors)";
				if (actor->bodyOnly && !shape->BodyPart())
					state = "left out: a part of a far character";
				else if (!shape->registered)
					state = "waiting: not registered yet";
				else if (!shape->drawable)
					state = shape->alpha ? "waiting: cut-out texture not ready" : "waiting: not in the TLAS yet";
				else if (!a_backend.IsSkinShapeReady(shape->handle))
					state = "waiting: BLAS not built yet";
				lines.push_back(std::format("    {} | {} | class: {} | data: {} ({}) | {} tris | {}{}", name, kind, RayProbe::PartClassName(shape->PartClass()),
					RayTracingShapeClass::DataClassName(shape->record.dataClass), RayTracingShapeClass::RuleName(shape->record.dataRule), shape->triangles, state, shape->reuse ? " (last pose reused)" : ""));
			}
			for (const auto& [geometry, note] : shapeNotes_) {
				if (note.formID != formID)
					continue;
				if (std::any_of(actor->shapes.begin(), actor->shapes.end(), [&](const std::unique_ptr<Shape>& a_shape) { return a_shape->geometry.get() == geometry; }))
					continue;
				lines.push_back(std::format("    {} | NOT TRACED: {}{}", note.shape, RayTracingSceneTable::Text(note.why), note.detail));
			}
		}
		if (lines.empty())
			lines.push_back("(no characters tracked)");
		return lines;
	}

	void Characters::NoteRefresh(const Actor& a_actor, const Shape& a_shape, const char* a_reason, float a_move, const char* a_action)
	{
		// (53k) Per-reason refresh lines (at most kChurnLines per window; the rest only counted) and the window's per-shape counts for the summary.
		static constexpr std::uint32_t kChurnLines = 8;
		auto& entry = churn_[a_shape.geometry.get()];
		if (entry.label.empty()) {
			const char* name = a_shape.geometry ? a_shape.geometry->name.c_str() : nullptr;
			entry.label = std::format("{} '{}'", ActorName(a_actor.ref.get()), name ? name : "");
		}
		const bool sig = std::strcmp(a_reason, "face morph") != 0 && std::strcmp(a_reason, "body shape") != 0;
		if (sig)
			++entry.sig;
		else if (std::strcmp(a_reason, "face morph") == 0)
			++entry.face;
		else
			++entry.body;
		entry.maxMove = std::max(entry.maxMove, a_move);
		if (churnLogged_ < kChurnLines && events_.size() < 64) {
			++churnLogged_;
			events_.push_back(sig ? std::format("Character shape {} changed its {}: {}", entry.label, a_reason, a_action) :
			                        std::format("Character shape {} refreshed ({}, largest sample move {:.2f} units): {}", entry.label, a_reason, a_move, a_action));
		}
	}

	std::string Characters::DescribeSerial(std::uint32_t a_serial) const
	{
		for (const auto* list : { &actors_, &retiring_ })
			for (const auto& actor : *list)
				if (actor->serial == a_serial)
					return ActorName(actor->ref.get());
		return {};
	}

	void Characters::Enumerate(Actor& a_actor, std::vector<Found>& o_found, bool a_content)
	{
		o_found.clear();
		// The player's third-person root is taken in first person too: the game casts the player's shadow with that model.
		RayTracingSceneWalk::Walk(a_actor.root.get(), a_actor.player, [&](const RayTracingSceneWalk::Met& a_met) {
			auto* geometry = a_met.geometry;
			if (a_actor.world && !geometry->GetGeometryRuntimeData().skinInstance)
				return true;  // the scene has it, and its entry in the roll
			// (49m) Refresh Changed Character Shapes: the vertex sample of the shapes already captured (a new one is sampled at its capture).
			Found entry{ geometry, 0, 0 };
			entry.why = RayTracingSceneTable::NotDrawn(a_met.hiddenBy != nullptr, a_met.inactive);
			if (entry.why == RayTracingSceneTable::Why::None)
				entry.why = a_actor.off;
			entry.billboard = a_met.billboard;
			if (a_content && entry.why == RayTracingSceneTable::Why::None && std::any_of(a_actor.shapes.begin(), a_actor.shapes.end(), [&](const std::unique_ptr<Shape>& a_shape) { return a_shape->geometry.get() == geometry; }))
				entry.content = ContentHash(geometry, entry.samples, &entry.face);  // (53k) + the decoded sample
			entry.signature = Signature(geometry, &entry.parts);
			o_found.push_back(entry);
			return true;
		});
	}

	namespace
	{
		/// (53ac) The shape's alpha mode as Capture judges it: 0 = opaque (no test, not blend-only), 1 = alpha-tested, 2 = other (blend-only,
		/// no Lighting shader: never traced, so never the base of an overlay).
		int AlphaMode(RE::BSGeometry* a_geometry)
		{
			__try {
				const auto& runtime = a_geometry->GetGeometryRuntimeData();
				if (!netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get()))
					return 2;
				auto* alpha = netimmerse_cast<RE::NiAlphaProperty*>(runtime.properties[RE::BSGeometry::States::kProperty].get());
				if (alpha && alpha->GetAlphaTesting())
					return 1;
				if (alpha && alpha->GetAlphaBlending())
					return 2;
				return 0;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return 2;
			}
		}

		/// (53ac) RaceMenu's overlay shape names ("Body [Ovl3]", "Hands [SOvl0]"): logged, never a reason on their own.
		bool OverlayName(const char* a_name)
		{
			if (!a_name)
				return false;
			const std::string_view name(a_name);
			return name.find("[Ovl") != std::string_view::npos || name.find("[SOvl") != std::string_view::npos;
		}
	}

	bool Characters::OverlayOf(const std::vector<Found>& a_found, std::size_t a_index, std::string& o_why)
	{
		static constexpr float kOverlayEpsilon = 1.0e-3f;  // units: a copy of the same vertex data (half or float), not a nearby surface
		const Found& layer = a_found[a_index];
		if (!layer.geometry || AlphaMode(layer.geometry) != 1 || layer.parts.vertexCount == 0)
			return false;
		float layerSamples[kContentSamples * 3]{};
		bool layerFace = false;
		bool layerRead = false;
		for (std::size_t i = 0; i < a_found.size(); ++i) {
			const Found& base = a_found[i];
			if (i == a_index || !base.geometry || base.parts.vertexCount != layer.parts.vertexCount || AlphaMode(base.geometry) != 0)
				continue;
			const char* baseName = base.geometry->name.c_str() ? base.geometry->name.c_str() : "";
			const char* tag = OverlayName(layer.geometry->name.c_str()) ? ", RaceMenu overlay name" : "";
			if ((layer.parts.partition != 0 && layer.parts.partition == base.parts.partition) || (layer.parts.renderer != 0 && layer.parts.renderer == base.parts.renderer)) {
				o_why = std::format(" -- shares the vertex data of '{}' ({} vertices{})", baseName, layer.parts.vertexCount, tag);
				return true;
			}
			if (!layerRead) {
				layerRead = true;
				if (ContentHash(layer.geometry, layerSamples, &layerFace) == 0)
					return false;  // its positions cannot be read: never dropped on a guess
			}
			float baseSamples[kContentSamples * 3]{};
			bool baseFace = false;
			if (ContentHash(base.geometry, baseSamples, &baseFace) == 0 || baseFace != layerFace)
				continue;
			bool same = true;
			for (std::uint32_t k = 0; k < kContentSamples * 3 && same; ++k)
				same = std::abs(layerSamples[k] - baseSamples[k]) <= kOverlayEpsilon;
			if (same) {
				o_why = std::format(" -- coincident with '{}' ({} vertices, {} sampled positions equal{})", baseName,
					layer.parts.vertexCount, kContentSamples, tag);
				return true;
			}
		}
		return false;
	}

	bool Characters::ReadBones(const Shape& a_shape, const double a_origin[3], std::vector<float>& o_matrices)
	{
		// (46m) One pass straight into the matrices (no copies of the nodes / transforms first). (S1.1a) The transforms are read here, the
		// matrices made by CharacterCore::BoneMatrices.
		const std::size_t count = a_shape.bones.size();
		if (count == 0)
			return false;
		o_matrices.resize(count * 12);
		static thread_local std::vector<RayTracingCharacterCore::BoneFacts> facts;
		facts.resize(count);
		if (!ReadBoneFacts(a_shape.bones.data(), count, facts.data()))
			return false;
		return RayTracingCharacterCore::BoneMatrices(facts.data(), count, a_origin, o_matrices.data());
	}

	void Characters::ReadActor(Actor& a_actor, bool a_scan, bool a_content)
	{
		a_actor.readOk = false;
		a_actor.scanned = a_scan;
		a_actor.bonesRead = 0;
		for (auto* shapes : { &a_actor.shapes, &a_actor.retiringShapes })
			for (auto& shape : *shapes)
				shape->freshOk = false;  // until its bones are read below
		RE::NiAVObject* root = a_actor.root.get();
		const auto translate = root->world.translate;
		a_actor.origin[0] = translate.x;
		a_actor.origin[1] = translate.y;
		a_actor.origin[2] = translate.z;
		if (a_actor.asleep) {
			a_actor.readOk = true;
			return;
		}
		if (a_scan) {
			Enumerate(a_actor, a_actor.found, a_content);
			a_actor.drawn.clear();
			for (const auto& found : a_actor.found)
				if (found.why == RayTracingSceneTable::Why::None)
					a_actor.drawn.push_back({ found.signature, found.parts.vertexCount });
		} else {
			// The known shapes only: still attached under the root and not hidden, their signature (a changed one is
			// captured again by Update, a gone one retires). New shapes are found by the next full scan.
			a_actor.found.clear();
			for (const auto& shape : a_actor.shapes) {
				RE::BSGeometry* geometry = shape->geometry.get();
				if (geometry && Attached(geometry, root, a_actor.player)) {
					Found entry{ geometry, 0, 0 };  // (49m) no content sample between full scans
					entry.signature = Signature(geometry, &entry.parts);
					a_actor.found.push_back(entry);
				}
			}
		}
		for (auto* shapes : { &a_actor.shapes, &a_actor.retiringShapes })
			for (auto& shape : *shapes) {
				shape->freshOk = ReadBones(*shape, a_actor.origin, shape->fresh);
				if (shape->freshOk)
					a_actor.bonesRead += static_cast<std::uint32_t>(shape->bones.size());
			}
		// (54m) Sync Faces Every Frame: the whole morphed position buffer (under the engine's lock), compared bit for bit with what the ray
		// tracer holds. A few thousand vertices: a copy and a memcmp, on this read lane.
		bool anyFace = false;
		for (const auto& shape : a_actor.shapes)
			anyFace = anyFace || shape->faceSync;
		if (anyFace) {
			const std::int64_t faceStart = Qpc();
			for (auto& shape : a_actor.shapes) {
				if (!shape->faceSync)
					continue;
				if (!ReadRestPositions(shape->geometry.get(), shape->vertices, shape->faceRead)) {
					shape->faceDirty = false;
					shape->faceReadFailed = true;  // (54r F3) no bound this frame (counted by SyncFaces)
					continue;
				}
				shape->faceReadOk = true;  // (U1-1) read: "not dirty" now means equal to what the ray tracer holds
				shape->faceDirty = shape->faceHeld.size() != shape->faceRead.size() ||
				                   std::memcmp(shape->faceHeld.data(), shape->faceRead.data(), shape->faceRead.size() * sizeof(float)) != 0;
				// (54r F3) How far the game's face is from what the ray tracer holds: the bound of a face that waits for the budget (strict: both
				// whole copies). Not comparable (nothing held yet, another size): unknown.
				shape->faceDelta = shape->faceDirty ? RayTracingCharacterCore::PositionsDistanceMax(shape->faceHeld.data(), shape->faceRead.data(), shape->faceHeld.size(),
				                                          shape->faceRead.size()) :
				                                      0.0f;
			}
			a_actor.faceReadMs = static_cast<double>(Qpc() - faceStart) * QpcMs();
		}
		// (54r F3) A morphing shape outside the sync (a far face, a dead one's head, a shape without readable morphs): its content sample, every
		// frame, against the one the ray tracer's rest positions were taken with: the cheap confirmation that keeps an unchanged one this frame's.
		for (auto& shape : a_actor.shapes) {
			shape->morphCheck = 0;
			if (shape->faceSync || !shape->dynamic || shape->content == 0 || !shape->geometry)
				continue;
			shape->morphCheck = ContentHash(shape->geometry.get()) == shape->content ? 1 : 2;
		}
		a_actor.readOk = true;
	}

	void Characters::ReadSkinFacts(const Actor& a_actor, RE::BSGeometry* a_geometry, RE::BSLightingShaderProperty* a_lighting, RE::NiAlphaProperty* a_alpha, Shape& io_shape,
		RayTracingCharacterCore::SkinFacts& o_facts)
	{
		// (S1.1a) Everything Characters::Capture read of a shape before 54's seam, in the same order and with the same guards; a read that
		// fails stops the reads that depend on it (CharacterCore::CaptureSkin then rejects the shape at the matching step).
		auto& f = o_facts;
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		auto* skin = runtime.skinInstance.get();
		f.skinned = skin != nullptr;
		f.dynamic = a_geometry->GetType().get() == RE::BSGeometry::Type::kDynamicTriShape;
		const std::uint8_t* rawVertices = nullptr;
		std::vector<RE::NiSkinPartition::Partition> partitions;
		SkinRefs refs;
		std::uint64_t partitionMask = ~0ull;
		if (skin) {
			f.refsRead = ReadSkinRefs(skin, refs);
			f.partitionCount = refs.partitions;
			f.boneCount = refs.boneCount;
			if (!f.refsRead || refs.partitions == 0 || refs.partitions > kMaxPartitions || refs.boneCount == 0 || refs.boneCount > 256)
				return;
			partitions.resize(refs.partitions);
			f.partitionsRead = SafeCopy(partitions.data(), refs.partitionData, partitions.size() * sizeof(RE::NiSkinPartition::Partition)) && partitions[0].buffData;
			if (!f.partitionsRead)
				return;
			RE::BSGraphics::TriShape buffer{};
			f.buffer0Read = SafeCopy(&buffer, partitions[0].buffData, sizeof(buffer));
			if (!f.buffer0Read)
				return;
			f.vertexDesc = RayTracingSceneCore::DescBits(buffer.vertexDesc);
			rawVertices = buffer.rawVertexData;
			f.vertexCount = refs.vertexCount;
			partitionMask = PartitionMask(skin, refs.partitions);
			io_shape.skin = RE::NiPointer<RE::NiSkinInstance>(skin);
		} else {
			f.hasRendererData = runtime.rendererData != nullptr;
			if (f.dynamic || !runtime.rendererData)
				return;
			f.vertexDesc = RayTracingSceneCore::DescBits(runtime.rendererData->vertexDesc);
			rawVertices = runtime.rendererData->rawVertexData;
			f.vertexCount = a_geometry->AsTriShape() ? a_geometry->AsTriShape()->GetTrishapeRuntimeData().vertexCount : 0;
		}
		const std::uint32_t vertexCount = f.vertexCount;
		f.hasRawVertices = rawVertices != nullptr;
		const std::uint32_t stride = RayTracingSceneCore::Vertex::Stride(f.vertexDesc);
		if (vertexCount == 0 || vertexCount > 65535 || stride == 0 || (!rawVertices && !f.dynamic))
			return;
		if (rawVertices) {
			f.bytes.resize(static_cast<std::size_t>(vertexCount) * stride);
			f.vertexCopyRead = SafeCopy(f.bytes.data(), rawVertices, f.bytes.size());
			if (!f.vertexCopyRead)
				return;
		}
		// Positions: the morphed ones of a BSDynamicTriShape (face).
		if (f.dynamic) {
			auto& dynamicData = static_cast<RE::BSDynamicTriShape*>(a_geometry)->GetDynamicTrishapeRuntimeData();
			f.morphed.resize(static_cast<std::size_t>(vertexCount) * 4);
			{
				RE::BSSpinLockGuard lock(dynamicData.lock);
				if (dynamicData.dynamicData && dynamicData.dataSize >= f.morphed.size() * sizeof(float))
					f.morphedRead = SafeCopy(f.morphed.data(), dynamicData.dynamicData, f.morphed.size() * sizeof(float));
			}
		}
		// Indices (visible partitions) and the bone palettes.
		if (skin) {
			f.partitions.resize(partitions.size());
			for (std::size_t p = 0; p < partitions.size(); ++p) {
				const auto& partition = partitions[p];
				auto& out = f.partitions[p];
				out.numBones = partition.numBones;
				if (partition.numBones > 0 && partition.numBones <= 256 && partition.bones) {
					out.palette.resize(partition.numBones);
					if (!SafeCopy(out.palette.data(), partition.bones, out.palette.size() * sizeof(std::uint16_t)))
						out.palette.clear();
				}
				out.triangles = partition.triangles;
				out.hasBuffer = partition.buffData != nullptr;
				out.visible = (partitionMask & (1ull << p)) != 0;
				if (!out.visible || partition.triangles == 0 || !partition.buffData)
					continue;
				RE::BSGraphics::TriShape buffer{};
				out.bufferRead = SafeCopy(&buffer, partition.buffData, sizeof(buffer)) && buffer.rawIndexData;
				if (!out.bufferRead)
					return;
				out.indices.resize(static_cast<std::size_t>(partition.triangles) * 3);
				out.indicesRead = SafeCopy(out.indices.data(), buffer.rawIndexData, out.indices.size() * sizeof(std::uint16_t));
				if (!out.indicesRead)
					return;
			}
		} else {
			f.rigidTriangles = a_geometry->AsTriShape()->GetTrishapeRuntimeData().triangleCount;
			f.rigidHasIndexData = runtime.rendererData->rawIndexData != nullptr;
			if (f.rigidTriangles == 0 || !f.rigidHasIndexData)
				return;
			f.rigidIndices.resize(static_cast<std::size_t>(f.rigidTriangles) * 3);
			f.rigidIndicesRead = SafeCopy(f.rigidIndices.data(), runtime.rendererData->rawIndexData, f.rigidIndices.size() * sizeof(std::uint16_t));
			if (!f.rigidIndicesRead)
				return;
		}
		// Bones: the skin's list (world * skin-to-bone) or the shape itself (rigid).
		if (skin) {
			static thread_local std::vector<RE::NiAVObject*> boneNodes;
			static thread_local std::vector<RE::NiSkinData::BoneData> boneData;
			boneNodes.resize(refs.boneCount);
			boneData.resize(refs.boneCount);
			f.boneListRead = SafeCopy(boneNodes.data(), refs.bones, boneNodes.size() * sizeof(RE::NiAVObject*)) &&
			                 SafeCopy(boneData.data(), refs.boneData, boneData.size() * sizeof(RE::NiSkinData::BoneData));
			if (!f.boneListRead)
				return;
			io_shape.bones.resize(refs.boneCount);
			f.bones.resize(refs.boneCount);
			for (std::uint32_t i = 0; i < refs.boneCount; ++i) {
				if (!boneNodes[i])
					continue;  // f.bones[i].present stays false (CharacterCore: refused only when a drawn vertex hangs on it)
				io_shape.bones[i].node = RE::NiPointer<RE::NiAVObject>(boneNodes[i]);
				io_shape.bones[i].skinToBone = boneData[i].skinToBone;
				f.bones[i].present = true;
				f.bones[i].skinToBone = RayTracingSceneCore::ToXform(boneData[i].skinToBone);
				const std::string_view boneName = boneNodes[i]->name.c_str() ? boneNodes[i]->name.c_str() : "";
				f.bones[i].hand = boneName.find(" Hand") != std::string_view::npos || boneName.find(" Finger") != std::string_view::npos;  // (R2)
			}
		} else {
			io_shape.bones.resize(1);
			io_shape.bones[0].node = RE::NiPointer<RE::NiAVObject>(a_geometry);
			f.bones.resize(1);
			f.bones[0].present = true;
		}
		// The bone transforms of this frame (SEH: a node may be gone).
		if (!ReadBoneFacts(io_shape.bones.data(), io_shape.bones.size(), f.bones.data()))
			f.bones.clear();  // "bone transforms unreadable"
		f.shapeBound = RayTracingSceneCore::ToSphere(a_geometry->worldBound);
		f.rootBound = RayTracingSceneCore::ToSphere(a_actor.root->worldBound);
		const auto rootTranslate = a_actor.root->world.translate;
		f.origin[0] = rootTranslate.x;
		f.origin[1] = rootTranslate.y;
		f.origin[2] = rootTranslate.z;
		// Material and cut-out inputs.
		f.hasLighting = a_lighting != nullptr;
		f.shaderFlags = a_lighting ? a_lighting->flags.underlying() : 0;
		if (a_alpha) {
			f.alphaFlags = a_alpha->alphaFlags;
			f.alphaThreshold = a_alpha->alphaThreshold;
		}
		RawAlpha raw{};
		f.alphaRead = a_lighting && ReadAlpha(a_lighting, raw);
		if (f.alphaRead) {
			f.texture = raw.texture;
			f.view = raw.view;
			f.materialAlpha = raw.materialAlpha;
			std::copy_n(raw.uv, 4, f.uv);
		}
	}

	std::unique_ptr<Characters::Shape> Characters::Capture(RayTracingRT::Backend& a_backend, Actor& a_actor, const Found& a_found,
		const Shape* a_inherit, RayTracingSceneTable::Why& o_why)
	{
		auto* const a_geometry = a_found.geometry;
		const std::uint64_t a_signature = a_found.signature;
		auto logOther = [&](const char* a_what) {
			if (loggedOther_ < kLogLimit) {
				++loggedOther_;
				logger::info("[RayTracing] Characters: '{}' of {:08X} left to the shadow map: {}", a_geometry->name.c_str() ? a_geometry->name.c_str() : "",
					a_actor.ref ? a_actor.ref->GetFormID() : 0u, a_what);
			}
		};
		// (53az) "[RayTracing] alpha unreadable: <shape> <reason>", once per shape name (alphaLogged_, at most 256 names).
		auto logAlpha = [&](const std::string& a_reason) {
			const std::string name = a_geometry->name.c_str() ? a_geometry->name.c_str() : "";
			if (alphaLogged_.size() < 256 && alphaLogged_.insert(name).second)
				logger::info("[RayTracing] alpha unreadable: '{}' of {:08X}: {}", name, a_actor.ref ? a_actor.ref->GetFormID() : 0u, a_reason);
		};
		const auto& runtime = a_geometry->GetGeometryRuntimeData();
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		auto* alphaProperty = netimmerse_cast<RE::NiAlphaProperty*>(runtime.properties[RE::BSGeometry::States::kProperty].get());
		const bool alphaTested = alphaProperty && alphaProperty->GetAlphaTesting();
		// (45j) Hair is its own category (its cards are not a solid surface: the hair shader's own
		// shadowing looks better), the other physics parts (capes, skirts) another one.
		// (S1.1b) The record's legacy column comes from the moved legacy rules (ShapeClassify.cpp); consumers read only it. (S1.1 review SF1) The
		// legacy decisions read exactly what dc2a236c9 read, in its order and only when it did: HairKind (the material feature, the name, then
		// -- neither hair -- the helper test and the diffuse path), IsPhysicsPart for non-hair shapes, the skips, TinyFacePart (the bound radius,
		// then in range the FaceGen walk) with Drop Tiny Face Parts on, and PartClassOf's reads once the shape is kept (S1.2 review S2: for
		// shapes that are neither hair nor physics, the walk only when the head-part type did not decide). The facts only the data
		// rules need (material alpha, biped object, owner role, ...) are read when the record is completed, outside this loop (CompleteRecords).
		RayTracingShapeClass::CharacterFacts classFacts;
		const char* rawName = a_geometry->name.c_str();
		classFacts.name = rawName ? rawName : "";
		classFacts.materialFeature = static_cast<int>(MaterialFeature(lighting));
		int hairKind = 0;
		bool physics = false, walked = false, tinyChecked = false, tiny = false;
		struct Reads
		{
			std::function<bool()> invisible, hair, physics, facePart;
			bool Invisible() const { return invisible(); }
			bool Hair() const { return hair(); }
			bool Physics() const { return physics(); }
			bool FacePart() const { return facePart(); }
			bool Plant() const { return false; }
			bool WindowMask() const { return false; }
			bool Readable() const { return false; }
			bool billboard = false;
			bool Billboard() const { return billboard; }
		} reads;
		reads.billboard = a_found.billboard;
		reads.invisible = [&] { return classFacts.invisibleHelper = InvisibleHelper(lighting); };
		reads.hair = [&] {
			if (!RayTracingShapeClass::IsHairMaterial(classFacts.materialFeature) && !RayTracingShapeClass::ContainsHair(classFacts.name.c_str())) {
				char path[512];
				ReadHairDiffusePath(lighting, path);
				classFacts.diffusePath = path;
			}
			hairKind = RayTracingShapeClass::LegacyHairKind(classFacts);
			return hairKind != 0;
		};
		reads.physics = [&] { return physics = classFacts.physics = IsPhysicsPart(a_geometry, a_actor.root.get()); };
		// (47p) Tiny face parts (eyes, brows, mouth).
		reads.facePart = [&] {
			classFacts.boundRadius = a_geometry->worldBound.radius;
			if (classFacts.boundRadius > 0.0f && classFacts.boundRadius <= 8.0f) {
				classFacts.underFaceGen = UnderFaceGen(a_geometry);
				walked = true;
			}
			tinyChecked = true;
			return tiny = RayTracingShapeClass::LegacyTinyFace(classFacts, strictAlpha_);
		};
		RayTracingSceneTable::Facts tableFacts;
		tableFacts.type = static_cast<std::uint8_t>(a_geometry->GetType().get());
		tableFacts.lighting = lighting != nullptr;
		tableFacts.shaderFlags = lighting ? static_cast<std::uint64_t>(lighting->flags.underlying()) : 0;
		tableFacts.skinned = runtime.skinInstance != nullptr;
		tableFacts.alphaTest = alphaTested;
		tableFacts.alphaBlend = alphaProperty && alphaProperty->GetAlphaBlending();
		const auto answer = a_actor.world ? RayTracingScene::Scene::Judge(a_geometry, a_actor.kind, state_) : RayTracingSceneTable::Judge(tableFacts, a_actor.kind, state_, reads);
		if (!OnSkinPath(answer)) {
			using RayTracingSceneTable::Why;
			o_why = answer.Traced() ? Why::GeometryUnread : answer.why;
			++(o_why == Why::HairOff ? stats_.skipHairOff : o_why == Why::PhysicsOff ? stats_.skipPhysicsOff : o_why == Why::CharacterCutoutsOff ? stats_.skipAlphaOff :
				o_why == Why::FacePart ? stats_.skipTinyFace : stats_.skipShader);
			if (o_why == Why::Invisible)
				logOther("shader: material alpha 0 (invisible helper)");
			return nullptr;
		}
		const bool hair = hairKind != 0;
		if (hair)
			++(hairKind == 1 ? stats_.hairByTint : stats_.hairByName);
		if (hair && !alphaTested)
			logAlpha("hair-class shape without an alpha test (no NiAlphaProperty test): traced as a SOLID surface in the merged character BLAS");  // (53az)
		// (53z) PartClassOf's reads for the kept shape, only where it made them (S1.2 review S2): hair and physics parts returned before
		// either; the FaceGen walk only when the head-part type is not one of its switch's cases (and not already walked above). The record's
		// facts are read at completion (ReadClassFacts).
		const std::int64_t recordStart = Qpc();
		if (!hair && !physics && !a_actor.world) {
			classFacts.headPartType = HeadPartTypeOf(rawName, a_actor.ref.get());
			if (!walked && !RayTracingShapeClass::LegacyHeadPartDecides(classFacts.headPartType))
				classFacts.underFaceGen = UnderFaceGen(a_geometry);
		}

		std::optional<RayTracingRT::Laps::Scope> recordLap(std::in_place, RayTracingRT::Laps::Commit);  // (S1.4a C3, fix SF2) the record stays (spec-s14 §8.2)
		auto shape = std::make_unique<Shape>();
		shape->geometry = RE::NiPointer<RE::BSGeometry>(a_geometry);
		shape->signature = a_signature;
		shape->also = answer.also;
		{
			auto& record = shape->record;
			record.recordId = ++recordSerial_;
			record.kind = RayTracingShapeClass::Kind::Character;
			record.geometryId = reinterpret_cast<std::uintptr_t>(a_geometry);
			record.refFormID = a_actor.ref ? a_actor.ref->GetFormID() : 0u;
			record.ownerSerial = a_actor.serial;
			record.ownerRef = reinterpret_cast<std::uintptr_t>(a_actor.ref.get());  // (S1.2 review S6) the 3D the shape belongs to, at capture
			record.ownerRoot = reinterpret_cast<std::uintptr_t>(a_actor.root.get());
			record.name = classFacts.name;
			record.twoSided = lighting->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kTwoSided);
			if (alphaProperty) {  // the twin pass's threshold (AssignTwins)
				record.alphaTest = alphaTested;
				record.alphaBlend = alphaProperty->GetAlphaBlending();
				record.alphaFunc = static_cast<std::uint8_t>((alphaProperty->alphaFlags >> 10) & 7);
				record.alphaThreshold = alphaProperty->alphaThreshold;
			}
			record.legacyHairKind = static_cast<std::uint8_t>(hairKind);
			record.legacyPhysics = physics;
			record.legacyTinyFace = tiny;
			record.legacyPartClass = a_actor.world ? static_cast<std::uint8_t>(RayProbe::kPartStatic) : RayTracingShapeClass::LegacyPartClass(classFacts, hair, physics);  // (53z)
			record.legacyCategory = RayTracingRT::kCategoryCharacter;
			record.blasGeometryFlags = alphaTested ? 1 : 0;  // NO_DUPLICATE_ANYHIT on character cut-outs (BackendSkin.cpp, 53ax): documented, not changed
			record.pending = true;                           // the class facts and the data class: CompleteRecords
		}
		shape->tinyChecked = tinyChecked;
		recordClock_.Add(static_cast<double>(Qpc() - recordStart) * QpcMs());
		recordLap.reset();

		// (S1.1a) The engine reads of the vertex data, partitions, bones and material (SEH-guarded) into SceneCore facts; the capture itself in
		// CharacterCore::CaptureSkin. shape->skin and shape->bones (the per-frame bone reads) are filled here.
		RayTracingCharacterCore::SkinFacts facts;
		ReadSkinFacts(a_actor, a_geometry, lighting, alphaProperty, *shape, facts);
		facts.world = a_actor.world;
		facts.alphaTested = answer.Cutout();
		facts.hair = shape->Hair();
		facts.partClass = shape->PartClass();
		facts.materialFeature = classFacts.materialFeature;  // (F6-3) the skin bit's input, read above (the record's own copy is filled at completion)
		RayTracingCharacterCore::InheritFacts inherit;
		if (a_inherit) {
			inherit.present = true;
			inherit.material = a_inherit->material;
			inherit.signature = a_inherit->signature;
			inherit.triangles = a_inherit->triangles;
			inherit.handle = a_inherit->handle;
		}
		RayTracingCharacterCore::SkinLog log;
		log.other = logOther;
		log.alpha = logAlpha;
		log.placement = [&](const RayTracingCharacterCore::PlacementFailure& a_failure) {
			if (loggedPlacement_ < kLogLimit) {
				++loggedPlacement_;
				logger::warn("[RayTracing] Characters: '{}' of {:08X} left to the shadow map: skinned vertices outside the engine's bounds "
							 "({} bones, {} partitions, {} vertices; outside of {} samples: palette {}, global {}; shape bound r {:.0f}, actor bound r {:.0f})",
					a_geometry->name.c_str() ? a_geometry->name.c_str() : "", a_actor.ref ? a_actor.ref->GetFormID() : 0u, a_failure.bones, a_failure.partitions,
					a_failure.vertices, a_failure.samples, a_failure.outside[0] == UINT32_MAX ? std::string("bad index") : std::to_string(a_failure.outside[0]),
					a_failure.outside[1] == UINT32_MAX ? std::string("bad index") : std::to_string(a_failure.outside[1]), a_failure.shapeRadius, a_failure.rootRadius);
			}
		};
		const RayTracingCharacterCore::SkinConfig config = RayTracingCharacterCore::SkinConfigFrom(strictAlpha_, materials_, inPlace_, refreshShapes_, skinWideBones_, tessHeads_, faceNormals_);
		RayTracingCharacterCore::SkinOut out;
		// (S1.4a C3, fix SF2) Proc = the pure skin build S1.4c moves to a job (spec-s14 §8.2); its Backend calls count as Commit (RecScope).
		std::optional<RayTracingRT::Laps::Scope> processLap(std::in_place, RayTracingRT::Laps::Process);
		const auto result = RayTracingCharacterCore::CaptureSkin(a_backend, facts, config, inherit, a_signature, shape->record,
			RayTracingCharacterCore::SkinStats{ stats_.skipNoCpuData, stats_.skipBadData, stats_.skipGeometryType, stats_.dynamicShapes, stats_.skipPlacement, stats_.paletteMode,
				stats_.globalMode, stats_.refreshKeptMaterial, stats_.skipAlphaFailed, stats_.skipBackend },
			log, out);
		processLap.reset();
		RayTracingRT::Laps::Scope commitLap(RayTracingRT::Laps::Commit);  // (S1.4a C3, fix SF2) the shape from the build: commit (spec-s14 §8.2)
		o_why = out.why;
		if (result == RayTracingCharacterCore::SkinResult::Skipped)
			return nullptr;
		shape->handle = out.handle;
		shape->material = out.material;
		shape->alpha = out.alpha;
		shape->texture = out.texture;
		shape->info = out.info;
		shape->vertices = out.vertices;
		shape->triangles = out.triangles;
		shape->remappedVertices = out.remappedVertices;  // (54j)
		shape->hand = out.hand;                          // (R2)
		shape->grouped = out.grouped;
		if (result == RayTracingCharacterCore::SkinResult::AlphaRecordFailed) {
			ReleaseShape(a_backend, *shape);
			return nullptr;
		}
		// (S1.1 review SF8) The Backend handles have one owner, this Shape (handle, material, info, texture): the record keeps no copy.
		shape->record.alphaMode = out.alpha ? 1 : 0;
		if (out.twinSamplesOk) {
			std::copy_n(out.twinSamples, RayTracingRT::kHairTwinSamples * 3, shape->twinSamples);
			shape->twinSamplesOk = true;
		}
		shape->matrices = std::move(out.matrices);
		std::copy_n(out.origin, 3, shape->origin);
		// (U1-1) Captured now: its bones and its rest positions are this frame's read.
		shape->poseFrame = shape->morphFrame = static_cast<std::uint32_t>(frame_);
		shape->morphDelta = 0.0f;  // (54r F3) captured from this frame's positions
		std::copy_n(out.restBox, 6, shape->restBox);
		shape->restBoxOk = out.restBoxOk;
		// (54r F1) Drawn vertices whose weights the trace cannot normalize are not in the shape's weight term: named once per capture.
		if (out.weightDegenerate != 0)
			logger::info("[RayTracing] Characters: {} has {} drawn vertices with no usable skin weight (left out of its weight term {:.3g})",
				shape->geometry ? shape->geometry->name.c_str() : "a shape", out.weightDegenerate, out.weightErr);
		shape->dynamic = a_geometry && a_geometry->GetType().get() == RE::BSGeometry::Type::kDynamicTriShape;
		return shape;
	}

	void Characters::SyncFaces(RayTracingRT::Backend& a_backend)
	{
		// (54m) Deforming geometry in production RT updates its BLAS every frame it deforms (NVIDIA RTX best practices: refit deforming BLASes per
		// frame; UE5: skinned / morph-target meshes update their RT geometry every frame; DXR PERFORM_UPDATE). Here: the new rest positions go into
		// the shape's own range (UpdateSkinRest), which makes this frame skin the shape (SkinRestStale) and refit its actor's merged BLAS. The
		// per-frame cost is bounded in vertices (stable over average), nearest first; a face that waited moves up one rank per frame it waited.
		const std::int64_t start = Qpc();
		struct Pending
		{
			float key;
			Actor* actor;
			Shape* shape;
		};
		static thread_local std::vector<Pending> pending;
		pending.clear();
		for (auto& actor : actors_) {
			if (!actor->readOk)
				continue;
			for (auto& shape : actor->shapes) {
				if (!shape->faceSync)
					continue;
				++stats_.faceChecked;
				if (!shape->faceDirty)
					continue;
				++stats_.faceChanged;
				pending.push_back({ actor->player ? 0.0f : actor->distance / (1.0f + static_cast<float>(shape->faceWait)), actor.get(), shape.get() });
			}
		}
		std::stable_sort(pending.begin(), pending.end(), [](const Pending& a, const Pending& b) { return a.key < b.key; });
		std::uint32_t vertices = 0;
		for (const auto& entry : pending) {
			auto& shape = *entry.shape;
			// The first face always goes (one face is never over the budget); then within it.
			if (vertices > 0 && vertices + shape.vertices > kFaceSyncVertexBudget) {
				++shape.faceWait;
				++stats_.faceDeferred;
				// (54r F3) It waits: the ray tracer holds faceHeld, the game shows faceRead: their largest distance bounds every vertex.
				shape.morphDelta = shape.faceDelta;
				stats_.faceBounded += shape.faceDelta >= 0.0f ? 1u : 0u;
				continue;
			}
			if (!a_backend.UpdateSkinRest(shape.handle, shape.faceRead.data(), shape.vertices)) {
				shape.faceDirty = false;  // not taken (not live / not kept / a value out of range): tried again next frame from a new read
				shape.faceReadOk = false;  // (U1-1) ... and what the ray tracer holds is not this frame's face
				shape.morphDelta = shape.faceDelta;  // (54r F3) it still holds faceHeld: the same bound as a face that waits
				stats_.faceBounded += shape.faceDelta >= 0.0f ? 1u : 0u;
				continue;
			}
			vertices += shape.vertices;
			shape.faceHeld.swap(shape.faceRead);
			// (54r F3) Its content sample follows what the ray tracer now holds (a face leaving the sync is then checked against it).
			if (shape.content != 0 && shape.geometry)
				shape.content = ContentHash(shape.geometry.get(), shape.samples);
			shape.faceDirty = false;
			shape.faceWait = 0;
			shape.restBoxOk = RayTracingCharacterCore::PositionBox(shape.faceHeld.data(), shape.vertices, 3, shape.restBox);  // (U1-1) the new rest positions' box
			// (S1.1b) The twin samples follow the new rest positions (as the old refresh path and the Backend's UpdateSkinRest do).
			if (shape.twinSamplesOk) {
				for (std::uint32_t i = 0; i < RayTracingRT::kHairTwinSamples; ++i) {
					const std::size_t v = (static_cast<std::size_t>(i) * 2 + 1) * shape.vertices / (RayTracingRT::kHairTwinSamples * 2);
					std::copy_n(shape.faceHeld.data() + v * 3, 3, shape.twinSamples + i * 3);
				}
				entry.actor->twinsDirty = true;
			}
			++stats_.faceSynced;
			++stats_.faceSyncedTotal;
			stats_.faceLastSyncFrame = frame_;
		}
		stats_.faceSyncedVertices = vertices;
		// (U1-1) The morph frame of the synced faces: this frame's where this frame's read equals what the ray tracer holds (unchanged, or just
		// given to it). A face that waits for the budget, was not read, or was not taken keeps the last frame it was.
		// (54r F3) ... and confirmed: no displacement. A face whose read failed has no bound (no answer at its pixels): counted.
		for (auto& actor : actors_)
			for (auto& shape : actor->shapes) {
				if (shape->faceSync && shape->faceReadOk && !shape->faceDirty) {
					shape->morphFrame = static_cast<std::uint32_t>(frame_);
					shape->morphDelta = 0.0f;
				}
				stats_.faceReadFailed += shape->faceSync && shape->faceReadFailed ? 1u : 0u;
			}
		stats_.faceApplyMs = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
	}

	void Characters::Update(RayTracingRT::Backend& a_backend, const float a_rect[4], double a_budgetMs, std::uint32_t a_maxCaptures, const RE::NiPoint3* a_eye)
	{
		const std::int64_t start = Qpc();
		auto msSince = [](std::int64_t a_from) { return static_cast<float>(static_cast<double>(Qpc() - a_from) * QpcMs()); };
		recordClock_.Frame();  // (S1.1 review SF1)
		stats_.candidatesMs = stats_.readsMs = stats_.captureMs = stats_.commitMs = stats_.filterMs = 0.0f;
		stats_.captureReadMs = stats_.captureProcessMs = stats_.captureCommitMs = 0.0f;  // (S1.4a C3)
		stats_.bonesRead = stats_.rescans = stats_.lanes = 0;
		stats_.refreshFaceNow = stats_.refreshBodyNow = stats_.refreshSigNow = 0;  // (53k)
		// (53k) Every 10 s: the shapes refreshed most often in that window (one line), then a new window.
		{
			const double windowMs = churnWindowStart_ != 0 ? static_cast<double>(start - churnWindowStart_) * QpcMs() : 0.0;
			if (churnWindowStart_ == 0) {
				churnWindowStart_ = start;
			} else if (windowMs >= 10000.0) {
				if (!churn_.empty() && events_.size() < 64) {
					std::vector<const ChurnEntry*> top;
					for (const auto& [key, entry] : churn_)
						top.push_back(&entry);
					std::sort(top.begin(), top.end(), [](const ChurnEntry* a, const ChurnEntry* b) { return a->face + a->body + a->sig > b->face + b->body + b->sig; });
					std::string text = std::format("Top churning character shapes, last {:.0f} s ({} shapes):", windowMs / 1000.0, churn_.size());
					for (std::size_t i = 0; i < top.size() && i < 5; ++i)
						text += std::format(" {} x{} (face {}, body {}, signature {}, largest move {:.2f} u);", top[i]->label, top[i]->face + top[i]->body + top[i]->sig,
							top[i]->face, top[i]->body, top[i]->sig, top[i]->maxMove);
					events_.push_back(std::move(text));
				}
				churn_.clear();
				churnLogged_ = 0;
				churnWindowStart_ = start;
			}
		}
		if (flushRequested_.exchange(false)) {
			auto world = std::move(world_);
			auto loaded = std::move(loadedActors_);
			ReleaseAll(a_backend);
			world_ = std::move(world);  // what SetWorld gave for this Update stays
			loadedActors_ = std::move(loaded);
		}
		++frame_;

		// 1. The characters: every loaded one in the traced area.
		RE::NiPoint3 eye{};
		if (a_eye)
			eye = *a_eye;
		else if (const auto worldCamera = UpscalingCamera::GetWorldCamera(); worldCamera.rootCamera)  // (54o) the world camera (off: the root node, as before)
			eye = worldCamera.rootPosition;
		auto& candidates = candidates_;
		candidates.clear();
		ankerl::unordered_dense::set<const RE::TESObjectREFR*> seen;
		auto consider = [&](RE::Actor* a_actor) {
			if (!a_actor || !a_actor->Is3DLoaded() || a_actor->IsDisabled() || a_actor->IsDeleted() || !a_actor->Get3D(false))
				return;
			const auto position = a_actor->GetPosition();
			if (!RayTracingSceneTable::InArea({ a_rect[0], a_rect[1], a_rect[2], a_rect[3] }, position.x, position.y))
				return;
			if (seen.insert(a_actor).second)
				candidates.push_back(a_actor);
		};
		auto* player = RE::PlayerCharacter::GetSingleton();
		consider(player);
		if (auto* processLists = RE::ProcessLists::GetSingleton()) {
			for (auto& handle : processLists->highActorHandles) {
				auto actor = handle.get();
				if (actor)
					consider(actor.get());
			}
		}
		for (const auto& ref : loadedActors_)  // those of no high process too: the dead, the far
			consider(ref->As<RE::Actor>());
		stats_.inRange = static_cast<std::uint32_t>(candidates.size());

		// The world objects with skinned shapes, whatever their distance: their 3D now.
		ankerl::unordered_dense::map<const RE::TESObjectREFR*, const RE::NiAVObject*> worldNow;
		for (const auto& entry : world_)
			worldNow.emplace(entry.ref.get(), entry.root.get());

		// 2. Actors that left (or got new 3D) retire: the game does not draw that 3D any more, so it is not traced either.
		{
			std::size_t keep = 0;
			for (std::size_t a = 0; a < actors_.size(); ++a) {
				auto& actor = actors_[a];
				auto* ref = actor->ref.get();
				if (actor->world) {
					const auto it = worldNow.find(ref);
					if (it != worldNow.end() && it->second == actor->root.get() && !worldStale_) {
						worldNow.erase(it);
						if (keep != a)
							actors_[keep] = std::move(actor);
						++keep;
					} else
						Retire(std::move(actor));
					continue;
				}
				const bool wanted = seen.erase(ref) != 0;  // what is left in it afterwards is not tracked yet
				const bool same3D = wanted && ref->Get3D(false) == actor->root.get();
				// (50p) D2: one with a new 3D is a new entry: its parts are captured and built again.
				if (wanted && !same3D && events_.size() < 64) {
					events_.push_back(std::format("Character {} got new 3D: re-captured as a new entry (its ray-traced shapes are built again)", ActorName(ref)));
				}
				if (same3D) {
					if (keep != a)
						actors_[keep] = std::move(actor);
					++keep;
				} else {
					Retire(std::move(actor));
					if (wanted)
						seen.insert(ref);
				}
			}
			actors_.resize(keep);
			worldStale_ = false;
		}
		auto enter = [&](RE::NiPointer<RE::TESObjectREFR> a_ref, RE::NiPointer<RE::NiAVObject> a_root, bool a_player, const RayTracingSceneTable::Kind& a_kind) {
			auto entry = std::make_unique<Actor>();
			entry->ref = std::move(a_ref);
			entry->root = std::move(a_root);
			entry->player = a_player;
			entry->world = !a_kind.Character();
			entry->kind = a_kind;
			entry->off = RayTracingSceneTable::WholeOff(a_kind, true, state_);
			if (++actorSerial_ == 0)
				++actorSerial_;  // (46m) never 0 (0 = no merged BLAS)
			entry->serial = actorSerial_;
			entry->scanUntil = frame_;  // a new entry: scanned in full now
			actors_.push_back(std::move(entry));
		};
		for (RE::Actor* actorPtr : candidates)
			if (seen.contains(actorPtr))
				enter(RE::NiPointer<RE::TESObjectREFR>(actorPtr), RE::NiPointer<RE::NiAVObject>(actorPtr->Get3D(false)), actorPtr == player, { RayTracingSceneTable::Follow::Actor });
		for (const auto& entry : world_)
			if (worldNow.contains(entry.ref.get()))  // not tracked yet
				enter(entry.ref, entry.root, false, entry.kind);
		// (46m) Equip / unequip since the last frame: those actors' 3D is scanned in full for the next frames.
		{
			std::vector<const void*> equipped;
			{
				std::scoped_lock lock(g_equipMutex);
				equipped.swap(g_equipQueue);
			}
			for (const void* reference : equipped)
				for (auto& actor : actors_)
					if (actor->ref.get() == reference)
						actor->scanUntil = frame_ + kEquipScanFrames;
		}
		// (47q) Other Characters: All Parts Within: the farther ones keep their body alone (hysteresis both ways); the player and world objects every part.
		stats_.bodyOnlyActors = 0;
		constexpr std::uint32_t kFarSwitches = 2;
		std::uint32_t switched = 0;
		for (auto& actor : actors_) {
			if (actor->player || actor->world || !(bodyOnlyDistance_ > 0.0f)) {
				actor->bodyOnly = false;
				continue;
			}
			const float d = std::sqrt(eye.GetSquaredDistance(actor->ref->GetPosition()));
			if (!std::isfinite(d))
				continue;
			// Its part list changes, so its merged BLAS is built again: at most kFarSwitches characters a frame.
			if (const bool only = RayTracingSceneTable::BodyOnly(actor->bodyOnly, d, bodyOnlyDistance_); only != actor->bodyOnly && (actor->shapes.empty() || switched++ < kFarSwitches))
				actor->bodyOnly = only;
			stats_.bodyOnlyActors += actor->bodyOnly ? 1 : 0;
		}
		// (54m) Sync Faces Every Frame: which faces the read lanes read whole this frame: those of the characters a ray may meet. A face = a shape whose
		// morphed positions its capture read (Shape::face) and whose rest copy the backend kept (Update in Place).
		stats_.faceChecked = stats_.faceChanged = stats_.faceSynced = stats_.faceDeferred = stats_.faceSyncedVertices = 0;
		stats_.faceReadFailed = stats_.faceBounded = stats_.morphChecked = stats_.morphConfirmed = 0;  // (54r F3)
		stats_.faceReadMs = stats_.faceApplyMs = 0.0f;
		for (auto& actor : actors_) {
			const float d = std::sqrt(eye.GetSquaredDistance(actor->ref->GetPosition()));
			actor->distance = std::isfinite(d) ? d : FLT_MAX;
			actor->reachable = Reachable(*actor);
			actor->outsideFrames = actor->reachable ? 0u : std::min(actor->outsideFrames + 1u, 1000000u);
			actor->asleep = actor->outsideFrames >= kCullAfterFrames && frame_ > actor->scanUntil && !actor->shapes.empty();
			actor->faceReadMs = 0.0;
			const bool band = faceSync_ && inPlace_ && refreshShapes_ && (actor->player || actor->outsideFrames < kCullAfterFrames);
			for (auto& shape : actor->shapes) {
				shape->faceSync = band && shape->face && shape->vertices > 0 && a_backend.SkinRestKept(shape->handle);
				shape->faceDirty = false;
				shape->faceReadOk = false;  // (U1-1) until this frame's read
				shape->morphDelta = shape->faceDelta = -1.0f;  // (54r F3) until this frame's confirmation or bound
				shape->faceReadFailed = false;
				shape->morphCheck = 0;
				if (!shape->faceSync) {
					shape->faceWait = 0;
					if (!shape->faceHeld.empty()) {  // left the band: what it holds is not followed any more
						shape->faceHeld = {};
						shape->faceRead = {};
					}
				}
			}
		}
		stats_.candidatesMs = msSince(start);

		// 3a. (46m) The per-actor reads (shapes, bone matrices) on the read lanes, joined here: the engine's nodes are only
		// read (as before, at the same point of the frame), each lane writes only the entry of the actor it took.
		{
			const std::int64_t readsStart = Qpc();
			static thread_local std::vector<std::uint8_t> scan;
			scan.assign(actors_.size(), 0);
			for (std::size_t a = 0; a < actors_.size(); ++a) {
				const auto& actor = *actors_[a];
				scan[a] = !actor.asleep && (actor.player || frame_ <= actor.scanUntil || (frame_ + actor.serial) % kRescanFrames == 0) ? 1 : 0;
			}
			struct ReadJob
			{
				std::vector<std::unique_ptr<Actor>>* actors;
				const std::uint8_t* scan;
				bool content;  // (49m) Refresh Changed Character Shapes: vertex samples on full scans
			} job{ &actors_, scan.data(), refreshShapes_ };
			auto run = [](void* a_context, std::uint32_t a_index) {
				auto& readJob = *static_cast<ReadJob*>(a_context);
				auto& actor = *(*readJob.actors)[a_index];
				try {
					ReadActor(actor, readJob.scan[a_index] != 0, readJob.content);
				} catch (...) {
					actor.readOk = false;  // (allocation failure) this actor stays as it was this frame
				}
			};
			const auto count = static_cast<std::uint32_t>(actors_.size());
			stats_.lanes = RayTracingRT::Jobs::Run(count, run, &job);  // (47m) always parallel (Run itself falls back to this thread); (S1.4a C1) RtJobs fork-join, the 46m contract
			for (const auto& actor : actors_) {
				stats_.bonesRead += actor->bonesRead;
				stats_.rescans += actor->scanned ? 1 : 0;
			}
			stats_.readsMs = msSince(readsStart);
			// (54m) Sync Faces Every Frame: the reads summed over the lanes, then this frame's changed faces into the backend (before the shape
			// checks below, which leave a synced face to it).
			for (const auto& actor : actors_)
				stats_.faceReadMs += static_cast<float>(actor->faceReadMs);
			SyncFaces(a_backend);
		}

		AdmitActors(a_backend);

		// 3b. Shapes: new ones captured (within the budget), changed / gone ones retire.
		const std::int64_t captureStart = Qpc();
		RayTracingRT::Laps::State captureLaps;  // (S1.4a C3) capture sub-laps (RtLaps.h)
		RayTracingRT::Laps::Session captureSession(captureLaps);
		const std::int64_t deadline = start + static_cast<std::int64_t>(a_budgetMs / std::max(QpcMs(), 1e-9));
		std::uint32_t captures = 0;
		roomRefused_ = false;
		std::uint32_t refreshes = 0;  // (49m) Refresh Changed Character Shapes: at most one per frame
		for (const std::uint32_t at : order_) {  // the first in order gets the capture budget and the memory first
			auto& actor = actors_[at];
			if (!actor->readOk || actor->asleep)
				continue;  // its reads failed this frame: its shapes stay as they were
			// The parts a far character goes without give their memory back; near again, they are captured again.
			if (!actor->bodyOnly)
				std::erase_if(actor->refused, [](const auto& a_entry) { return a_entry.second == RayTracingSceneTable::Why::FarParts; });
			else
				for (std::size_t s = 0; s < actor->shapes.size();) {
					auto& shape = actor->shapes[s];
					if (shape->BodyPart() || shape->registered || shape->drawable) {
						++s;
						continue;
					}
					actor->refused[shape->signature] = RayTracingSceneTable::Why::FarParts;
					actor->scanUntil = std::max(actor->scanUntil, frame_ + 1);
					actor->twinsDirty = true;
					actor->retiringShapes.push_back(std::move(shape));
					actor->shapes.erase(actor->shapes.begin() + static_cast<std::ptrdiff_t>(s));
				}
			const auto& found = actor->found;

			bool gone = false;
			// Gone or changed shapes (in place: no allocation per frame).
			{
				std::size_t keep = 0;
				for (std::size_t s = 0; s < actor->shapes.size(); ++s) {
					auto& shape = actor->shapes[s];
					const auto it = std::find_if(found.begin(), found.end(), [&](const Found& a_found) { return a_found.geometry == shape->geometry.get() && a_found.why == RayTracingSceneTable::Why::None; });
					bool same = it != found.end() && it->signature == shape->signature;
					// (53k) A known shape whose signature changed (equip / dismember / new skin on the same geometry): re-captured below.
					if (it != found.end() && !same) {
						++stats_.refreshSig;
						++stats_.refreshSigNow;
						NoteRefresh(*actor, *shape, SigChange(shape->parts, it->parts), 0.0f, "re-captured");
					}
					// (49m) Refresh Changed Character Shapes: same identity, but its vertex sample (read on this full scan) differs from the one
					// it was captured with -> re-captured below (rate-limited; the old one is still traced this frame).
					// (53k) Update in Place: the new rest positions into the shape's own range instead (same handle, serial, merged member list:
					// the next skin + refit picks them up; no capture budget used). Keep Materials: a re-capture keeps material and attributes.
					if (same && refreshShapes_ && it->content != 0 && !shape->faceSync) {  // (54m) a synced face follows every frame (SyncFaces)
						// (U1-1) This full scan's sample against the one the ray tracer's rest positions were captured with: a changed one waits for
						// its refresh below (the morph frame stays); an equal one of a morphing shape outside the sync is this frame's knowledge of it.
						shape->morphPending = shape->content != 0 && it->content != shape->content;
						if (shape->dynamic && shape->content != 0 && !shape->morphPending) {
							shape->morphFrame = static_cast<std::uint32_t>(frame_);
							shape->morphDelta = 0.0f;  // (54r F3)
						}
						if (shape->content == 0) {
							shape->content = it->content;  // captured without a sample (switch turned on later): adopt this one
							std::copy_n(it->samples, kContentSamples * 3, shape->samples);
							shape->face = it->face;
						} else if (it->content != shape->content && refreshes == 0 && frame_ >= shape->capturedFrame + kRefreshMinFrames) {
							const bool inPlace = inPlace_ && a_backend.SkinRestKept(shape->handle);
							if (inPlace || captures == 0) {
								float move = 0.0f;
								for (std::uint32_t k = 0; k < kContentSamples * 3; ++k)
									move = std::max(move, std::abs(it->samples[k] - shape->samples[k]));
								const bool face = it->face;
								bool updated = false;
								if (inPlace) {
									static thread_local std::vector<float> positions;
									if (ReadRestPositions(shape->geometry.get(), shape->vertices, positions) &&
										a_backend.UpdateSkinRest(shape->handle, positions.data(), shape->vertices)) {
										updated = true;
										shape->content = it->content;
										// (S1.1b) The twin samples follow the new rest positions (as the Backend's UpdateSkinRest does for its own).
										if (shape->twinSamplesOk) {
											for (std::uint32_t i = 0; i < RayTracingRT::kHairTwinSamples; ++i) {
												const std::size_t v = (static_cast<std::size_t>(i) * 2 + 1) * shape->vertices / (RayTracingRT::kHairTwinSamples * 2);
												std::copy_n(positions.data() + v * 3, 3, shape->twinSamples + i * 3);
											}
											actor->twinsDirty = true;
										}
										std::copy_n(it->samples, kContentSamples * 3, shape->samples);
										shape->capturedFrame = frame_;  // the per-shape rate limit as for a re-capture
										// (U1-1) The ray tracer holds this frame's rest positions again.
										shape->morphPending = false;
										shape->morphFrame = static_cast<std::uint32_t>(frame_);
										shape->morphDelta = 0.0f;  // (54r F3)
										shape->restBoxOk = RayTracingCharacterCore::PositionBox(positions.data(), shape->vertices, 3, shape->restBox);
										++stats_.refreshInPlace;
									}
								}
								if (!updated && captures == 0)
									same = false;
								// Neither (no capture budget left this frame): tried again on a later scan, not counted.
								if (updated || !same) {
									++(face ? stats_.refreshFace : stats_.refreshBody);
									++(face ? stats_.refreshFaceNow : stats_.refreshBodyNow);
									++refreshes;
									++stats_.refreshedShapes;
									NoteRefresh(*actor, *shape, face ? "face morph" : "body shape", move,
										updated ? "updated in place" : (keepMaterials_ && materials_ ? "re-captured (material kept)" : "re-captured"));
								}
							}
						}
					}
					if (same) {
						if (keep != s)
							actor->shapes[keep] = std::move(shape);
						++keep;
					} else {
						++stats_.retiredShapes;
						if (it == found.end()) {
							Untrace(*shape, RayTracingSceneTable::Why::Hidden);  // the game does not draw it any more
							gone = true;
						}
						actor->twinsDirty = true;  // (S1.1b)
						actor->retiringShapes.push_back(std::move(shape));
					}
				}
				actor->shapes.resize(keep);
			}
			if (gone && !actor->scanned) {  // what became of it goes into the roll now
				Enumerate(*actor, actor->found, false);
				actor->scanned = true;
			}
			// New shapes.
			for (std::size_t fi = 0; actor->in && fi < found.size(); ++fi) {
				const auto& entry = found[fi];
				if (std::any_of(actor->shapes.begin(), actor->shapes.end(), [&](const std::unique_ptr<Shape>& a_shape) { return a_shape->geometry.get() == entry.geometry; }))
					continue;
				if (entry.why != RayTracingSceneTable::Why::None)
					continue;
				if (const auto refused = actor->refused.find(entry.signature); refused != actor->refused.end()) {
					if (refused->second != RayTracingSceneTable::Why::Budget)
						continue;
					const auto& need = actor->sizes[entry.signature];
					if (frame_ < actor->roomWait || need.bytes > a_backend.SkinBytesFree() || need.records > a_backend.SkinRecordsFree())
						continue;  // whoever gives way for it is still leaving
					actor->refused.erase(refused);
				}
				// (53ac) Skin overlay layers (OverlayOf) are not traced: decals are not ray-tracing geometry (UE5: deferred decals stay out of the RT scene); a layer
				// coincident with the body adds no occluder of its own, only candidates (7 RaceMenu layers x 4 crossings filled the 24-candidate
				// alpha budget of every own-body ray). Judged once per signature, like any refused shape.
				if (std::string why; !actor->world && OverlayOf(found, fi, why)) {
					++stats_.skipOverlay;
					const auto overlay = RayTracingSceneTable::OverlayAnswer();
					actor->refused[entry.signature] = overlay.why;
					logger::info("[RayTracing] Characters: '{}' of {} not traced: {}{}", entry.geometry->name.c_str() ? entry.geometry->name.c_str() : "",
						ActorName(actor->ref.get()), RayTracingSceneTable::Text(overlay.why), why);
					NoteSkipped(*actor, entry.geometry, overlay.why, why);
					continue;
				}
				if (captures >= a_maxCaptures || (captures > 0 && Qpc() >= deadline)) {
					actor->scanUntil = std::max(actor->scanUntil, frame_ + 1);  // (46m) shapes left to capture: scanned again next frame
					break;
				}
				++captures;
				// (53k) The shape this one replaces (retired this frame from the same geometry): Keep Materials (content-only refresh) and, with
				// Update in Place, the old one leaves the merged BLAS once this one is uploaded (SkinDraw::supersededBy).
				Shape* replaced = nullptr;
				for (auto& old : actor->retiringShapes)
					if (old->geometry.get() == entry.geometry)
						replaced = old.get();
				auto why = RayTracingSceneTable::Why::None;
				auto shape = Capture(a_backend, *actor, entry, replaced && keepMaterials_ ? replaced : nullptr, why);
				if (shape) {
					// (49m) Refresh Changed Character Shapes: the vertex sample it was captured with ((53k) and its decoded positions).
					shape->content = refreshShapes_ ? ContentHash(entry.geometry, shape->samples, &shape->face) : 0;
					RayTracingRT::Laps::Scope joinLap(RayTracingRT::Laps::Commit);  // (S1.4a C3, fix SF2) joining the actor: commit (spec-s14 §8.2)
					shape->parts = entry.parts;
					shape->capturedFrame = frame_;
					actor->sizes[entry.signature] = { a_backend.SkinShapeBytes(shape->handle), a_backend.SkinShapeRecords(shape->handle) };
					if (replaced && inPlace_ && shape->grouped && replaced->grouped)
						replaced->replacedBy = shape->handle;
					actor->twinsDirty = true;  // (S1.1b)
					RayTracingSceneTable::TheRoll().Hold(entry.geometry,
						actor->world ? (shape->alpha ? RayTracingSceneTable::Class::SkinCutout : RayTracingSceneTable::Class::Skin) :
						               (shape->alpha ? RayTracingSceneTable::Class::BodyCutout : RayTracingSceneTable::Class::Body),
						RayTracingSceneTable::Why::Building);
					shape->held = true;
					actor->shapes.push_back(std::move(shape));  // its matrices are this frame's (read at capture)
				}
				else {
					// Judged once (a changed shape has a new signature); one the memory budget left out again when there is room.
					if (why == RayTracingSceneTable::Why::Budget && a_backend.SkinBytesRefused() == 0)
						why = RayTracingSceneTable::Why::BadData;  // refused for its size or layout, not for want of memory
					actor->refused[entry.signature] = why;
					if (why == RayTracingSceneTable::Why::Budget) {
						actor->sizes[entry.signature] = { a_backend.SkinBytesRefused(), a_backend.SkinRecordsRefused() };
						if (!roomRefused_)
							roomRefusedRank_ = actor->rank;
						roomRefused_ = true;
						actor->roomWait = frame_ + kRoomWaitFrames;
					}
					NoteSkipped(*actor, entry.geometry, why);  // (53p)
				}
			}
			if (actor->scanned)
				HoldLeft(*actor);
			// (S1.1b) Capture-time hair twins: only when the actor's shape set changed (never per frame).
			if (actor->twinsDirty) {
				actor->twinsDirty = false;
				RayTracingRT::Laps::Scope twinLap(RayTracingRT::Laps::Commit);  // (S1.4a C3, fix SF2) twins stay at the commit (spec-s14 §8.2)
				AssignTwins(*actor);
			}
			// A refused shape is judged again only when its geometry changes identity.
			if (actor->refused.size() > 1024 || actor->sizes.size() > 1024) {
				actor->refused.clear();
				actor->sizes.clear();
			}
		}
		captureSession.End();
		stats_.captureMs = msSince(captureStart);
		stats_.captureReadMs = RayTracingRT::Laps::Ms(captureLaps, RayTracingRT::Laps::Read);
		stats_.captureProcessMs = RayTracingRT::Laps::Ms(captureLaps, RayTracingRT::Laps::Process);
		stats_.captureCommitMs = RayTracingRT::Laps::Ms(captureLaps, RayTracingRT::Laps::Commit);

		// 4. This frame's bone matrices (read in 3a); a bone that could not be read keeps the last ones.
		const std::int64_t commitStart = Qpc();
		stillReused_ = 0;
		culledActors_ = 0;
		const std::uint32_t frame32 = static_cast<std::uint32_t>(frame_);
		for (auto& actor : actors_) {
			// Parts on their way out (replaced, or out for want of memory): once more, at this frame's pose, or not at all.
			for (auto& shape : actor->retiringShapes) {
				shape->reuse = false;
				if (shape->freshOk && shape->fresh.size() == shape->matrices.size()) {
					shape->freshOk = false;
					shape->matrices.swap(shape->fresh);
					shape->poseFrame = frame32;
					std::copy_n(actor->origin, 3, shape->origin);
				} else if (shape->poseFrame != frame32)
					Untrace(*shape);  // no pose of this frame: not traced
			}
			// (47u) Skip Updates That Cannot Affect the Image: an NPC outside the early region (its bounds now and those of the pose its
			// BLASes hold) for kCullAfterFrames Updates keeps that pose, moved with its root, unread (asleep), without skinning or
			// refits; RayTracing checks it against the frame's exact rays before the trace (CulledReachable) and redoes the frame's
			// characters without culling when it is reachable after all.
			const bool cullActor = actor->outsideFrames >= kCullAfterFrames;
			actor->culled = false;
			if (actor->asleep) {
				for (auto& shape : actor->shapes) {
					shape->poseUnread = false;
					shape->freshOk = false;
					shape->poseBound = -1.0f;
					shape->reuse = shape->drawable && !a_backend.SkinRestStale(shape->handle) && a_backend.SkinPoseHeld(shape->handle, shape->poseFrame);
					std::copy_n(actor->origin, 3, shape->origin);
				}
				actor->culled = true;
				++culledActors_;
				continue;
			}
			// (U1-1) A reused shape keeps the pose its matrices hold (poseFrame stays): how far that pose lies from this frame's read, for the
			// receivers that still match it (fresh: this frame's read; matrices: the held pose; both relative to the origin the instance moves
			// with). Every part alike, a smoothed head (Smooth Coarse Heads) too: this is the move of its flat triangles, its lift off them is added in one
			// place (Backend::PublishedVersion).
			auto heldBound = [&](Shape& a_shape) {
				a_shape.boundFrame = frame32;
				if (std::memcmp(a_shape.fresh.data(), a_shape.matrices.data(), a_shape.fresh.size() * sizeof(float)) == 0)
					a_shape.poseBound = 0.0f;
				else if (a_shape.restBoxOk)
					a_shape.poseBound = RayTracingCharacterCore::PoseDisplacementBound(a_shape.fresh.data(), a_shape.matrices.data(), a_shape.matrices.size() / 12, a_shape.restBox);
			};
			for (auto& shape : actor->shapes) {
				shape->reuse = false;
				shape->poseBound = -1.0f;  // (U1-1)
				// (U1-1) The morph of a shape the engine does not morph: the game's unless a changed sample waits for its refresh. (A synced face:
				// SyncFaces; a morphing shape outside the sync: its full scans.)
				if (!shape->faceSync && !shape->dynamic && !shape->morphPending) {
					shape->morphFrame = frame32;
					shape->morphDelta = 0.0f;  // (54r F3)
				}
				// (54r F3) A morphing shape outside the sync: this frame's content sample equals the one its rest positions were taken with
				// (ReadActor): confirmed this frame. A changed one waits for its refresh (the full scans): no bound until then.
				if (!shape->faceSync && shape->dynamic && shape->morphCheck != 0) {
					++stats_.morphChecked;
					if (shape->morphCheck == 1 && !shape->morphPending) {
						shape->morphFrame = frame32;
						shape->morphDelta = 0.0f;
						++stats_.morphConfirmed;
					}
				}
				shape->poseUnread = !shape->freshOk && shape->poseFrame != frame32;  // (one captured this frame has this frame's pose)
				if (!shape->freshOk)
					continue;
				shape->freshOk = false;
				// (53k) Update in Place: new rest positions not skinned yet -> skinned this frame (no culled / still-pose reuse), so the
				// face in the BLAS is never the old one.
				// (54z) THE condition of every reuse below: the traced BLAS holds the pose these matrices are (poseFrame). A draw nothing was recorded
				// for (a frame without a trace, a loading screen), or one no merged BLAS has read, left it at an older pose: skinned now.
				if (a_backend.SkinRestStale(shape->handle) || !a_backend.SkinPoseHeld(shape->handle, shape->poseFrame)) {
					shape->matrices.swap(shape->fresh);
					shape->poseFrame = frame32;  // (U1-1) this frame's read
					std::copy_n(actor->origin, 3, shape->origin);
					continue;
				}
				if (cullActor && shape->drawable && !shape->matrices.empty() && shape->fresh.size() == shape->matrices.size() &&
					a_backend.IsSkinShapeReady(shape->handle)) {
					std::copy_n(actor->origin, 3, shape->origin);  // (47u) the pose it holds (its matrices stay), at the root
					shape->reuse = true;
					heldBound(*shape);  // (U1-1)
					actor->culled = true;
					continue;
				}
				// (45n) Still pose: bit-identical to the matrices the traced BLAS was skinned with (the condition
				// above): that BLAS is exact. The matrices are relative to the origin, which still moves the instance.
				// (47p) "Ray tracing: ignore bone noise": within float noise of them (BonesWithinTolerance) counts as still too; the matrices kept are
				// then the ones the BLAS holds (never the drifting fresh ones), so noise can not add up to a visible shift.
				const bool comparable = shape->drawable && !shape->matrices.empty() && shape->fresh.size() == shape->matrices.size() &&
				                        a_backend.IsSkinShapeReady(shape->handle);
				const bool still = comparable &&
				                   (std::memcmp(shape->fresh.data(), shape->matrices.data(), shape->fresh.size() * sizeof(float)) == 0 ||
									   (bonesTolerant_ && BonesWithinTolerance(shape->fresh, shape->matrices)));
				if (still)
					heldBound(*shape);  // (U1-1) 0 for a bit-identical pose; within the bone tolerance (47p): its bound
				if (!still) {
					shape->matrices.swap(shape->fresh);
					shape->poseFrame = frame32;  // (U1-1) this frame's read
				}
				std::copy_n(actor->origin, 3, shape->origin);
				if (still) {
					shape->reuse = true;
					++stillReused_;
				}
			}
			if (actor->culled) {
				++culledActors_;
			} else if (actor->root && actor->readOk) {
				// (47u) The bound of the pose its BLASes hold from now on (relative to the origin).
				const auto& bound = actor->root->worldBound;
				actor->skinBoundValid = std::isfinite(bound.radius) && bound.radius > 0.0f && std::isfinite(bound.center.x) && std::isfinite(bound.center.y) &&
				                        std::isfinite(bound.center.z);
				if (actor->skinBoundValid) {
					actor->skinBoundOffset[0] = static_cast<double>(bound.center.x) - actor->origin[0];
					actor->skinBoundOffset[1] = static_cast<double>(bound.center.y) - actor->origin[1];
					actor->skinBoundOffset[2] = static_cast<double>(bound.center.z) - actor->origin[2];
					actor->skinBoundRadius = bound.radius;
				}
			}
		}
		stats_.commitMs = msSince(commitStart);

		// 5. Caster filter: a shape leaves the sun cascades once it is traced.
		const std::int64_t filterStart = Qpc();
		stats_.worldObjects = static_cast<std::uint32_t>(std::count_if(actors_.begin(), actors_.end(), [](const auto& a_actor) { return a_actor->world; }));
		stats_.actors = static_cast<std::uint32_t>(std::count_if(actors_.begin(), actors_.end(), [](const auto& a_actor) { return !a_actor->world && a_actor->off == RayTracingSceneTable::Why::None; }));
		stats_.worldTraced = 0;
		stats_.shapes = stats_.registered = stats_.skinnedShapes = stats_.rigidShapes = stats_.physicsShapes = stats_.alphaShapes = 0;
		stats_.vertices = 0;
		stats_.hairShapes = 0;
		stats_.remappedShapes = stats_.remappedTraced = 0;  // (54j)
		using RayTracingSceneTable::Why;
		// (45j) In first person (weapons drawn especially) camera mods hide or fold the third-person
		// arms outside the shadow pass: the traced player then lost its arms. By default the player
		// stays in the shadow map in first person (still traced on the frame it switches).
		auto* playerCamera = RE::PlayerCamera::GetSingleton();
		const bool firstPerson = playerCamera && playerCamera->IsInFirstPerson();
		for (auto& actor : actors_) {
			// A skeleton that is not where its actor is (not animated: stale) is not traced: its
			// shapes go back to the shadow map (still traced this frame if they had left it).
			const auto position = actor->ref->GetPosition();
			const auto translate = actor->root->world.translate;
			const bool staleSkeleton = !actor->world && !(position.GetSquaredDistance(translate) <= kStaleDistance * kStaleDistance);
			const bool stale = staleSkeleton || (actor->player && firstPerson && !firstPersonPlayer_);
			// (50p) D2: a skeleton not where its actor is for 2 Updates in a row (its parts went back to the shadow map).
			actor->staleFrames = staleSkeleton ? actor->staleFrames + 1 : 0;
			if (actor->staleFrames == 2 && events_.size() < 64)
				events_.push_back(std::format("Character {}: skeleton not at the actor for 2 frames ({:.0f} units away): back to the shadow map while it lasts",
					ActorName(actor->ref.get()), std::sqrt(std::max(position.GetSquaredDistance(translate), 0.0f))));
			for (auto& shape : actor->shapes) {
				// (47q) A body-only NPC's physics parts, hair and cut-out parts: back to the engine cascades and out of the TLAS (as a stale
				// skeleton's: still traced this frame if they had left the cascades, so no frame without their shadow).
				const bool excluded = actor->bodyOnly && !shape->BodyPart();
				auto& roll = RayTracingSceneTable::TheRoll();
				const bool ready = a_backend.IsSkinShapeReady(shape->handle) && (!shape->alpha || a_backend.IsAlphaTextureReady(shape->texture));
				if (shape->registered && (shape->poseUnread || !ready)) {
					roll.Untrace(shape->geometry.get(), shape->poseUnread ? Why::PoseUnread : Why::Building);
					shape->registered = false;
				}
				if (shape->poseUnread) {
					roll.Set(shape->geometry.get(), Why::PoseUnread);
					shape->drawable = shape->reuse = false;  // never at an older pose
				} else if (stale || excluded) {
					const auto why = excluded ? Why::FarParts : staleSkeleton ? Why::StaleSkeleton : Why::FirstPersonOff;
					if (shape->registered) {
						roll.Untrace(shape->geometry.get(), why);
						shape->registered = false;
					} else {
						roll.Set(shape->geometry.get(), why);
						shape->drawable = false;
					}
				} else {
					if (!shape->registered && ready) {
						roll.Trace(shape->geometry.get(), shape->also);
						shape->registered = true;
					} else if (!shape->registered)
						roll.Set(shape->geometry.get(), Why::Building);
					shape->drawable = !shape->alpha || a_backend.IsAlphaTextureReady(shape->texture);
				}
				if (actor->world) {
					stats_.worldTraced += shape->registered ? 1 : 0;
					continue;
				}
				++stats_.shapes;
				stats_.registered += shape->registered ? 1 : 0;
				++(shape->skin ? stats_.skinnedShapes : stats_.rigidShapes);
				stats_.physicsShapes += shape->Physics() ? 1 : 0;
				stats_.hairShapes += shape->Hair() ? 1 : 0;
				stats_.alphaShapes += shape->alpha ? 1 : 0;
				stats_.vertices += shape->vertices;
				stats_.remappedShapes += shape->remappedVertices > 0 ? 1 : 0;
				stats_.remappedTraced += shape->remappedVertices > 0 && shape->registered ? 1 : 0;
			}
		}
		// The memory budget never leaves anything out silently: who, and which parts, once per change.
		stats_.overBudget = 0;
		for (auto& actor : actors_) {
			std::string missing = MissingOf(*actor);
			stats_.overBudget += missing.empty() ? 0u : 1u;
			if (missing != actor->missing) {
				logger::info("[RayTracing] Memory budget: {} {}", ActorName(actor->ref.get()), missing.empty() ? "is wholly in the ray-traced scene again" : "is not in the ray-traced scene with: " + missing);
				actor->missing = std::move(missing);
			}
		}
		stats_.filterMs = msSince(filterStart);

		stats_.lastMs = msSince(start);
		stats_.maxMs = std::max(stats_.maxMs, stats_.lastMs);
	}

	namespace
	{
		/// (R2) Below a hand's attach node (SHIELD: torch and shield, WEAPON: a drawn weapon) or a hand bone. Asked every frame: the engine moves a weapon
		/// between its sheath and its hand.
		bool UnderHand(const RE::NiAVObject* a_object, const RE::NiAVObject* a_root)
		{
			for (const RE::NiAVObject* node = a_object ? a_object->parent : nullptr; node && node != a_root; node = node->parent) {
				const std::string_view nodeName = node->name.c_str() ? node->name.c_str() : "";
				if (nodeName == "SHIELD" || nodeName == "WEAPON" || nodeName.find(" Hand") != std::string_view::npos)
					return true;
			}
			return false;
		}

		void CollectLights(RE::NiAVObject* a_object, std::vector<RE::NiPoint3>& o_lights, int a_depth = 0)
		{
			if (!a_object || a_depth > 32)
				return;
			if (auto* light = netimmerse_cast<RE::NiLight*>(a_object)) {
				o_lights.push_back(light->world.translate);
				return;
			}
			if (auto* node = a_object->AsNode())
				for (auto& child : node->GetChildren())
					CollectLights(child.get(), o_lights, a_depth + 1);
		}
	}

	bool Characters::HoldsLight(std::uint32_t a_key, const double a_pos[3], double a_reach) const
	{
		if (std::find(carriedHands_.begin(), carriedHands_.end(), a_key) == carriedHands_.end())
			return false;
		return std::any_of(heldLights_.begin(), heldLights_.end(), [&](const HeldLight& a_light) {
			const double d[3] = { a_pos[0] - a_light.position.x, a_pos[1] - a_light.position.y, a_pos[2] - a_light.position.z };
			return a_light.key == a_key && d[0] * d[0] + d[1] * d[1] + d[2] * d[2] <= a_reach * a_reach;
		});
	}

	bool Characters::PlayerHoldsLight() const
	{
		return playerKey_ != 0 && std::any_of(heldLights_.begin(), heldLights_.end(), [&](const HeldLight& a_light) { return a_light.key == playerKey_; }) &&
		       std::find(carriedHands_.begin(), carriedHands_.end(), playerKey_) != carriedHands_.end();
	}

	void Characters::CollectDraws(std::vector<RayTracingRT::SkinDraw>& o_draws, std::vector<float>& o_bones) const
	{
		const std::int64_t start = Qpc();
		o_draws.clear();
		o_bones.clear();
		owners_.clear();
		carriedHands_.clear();
		heldLights_.clear();
		playerKey_ = 0;
		auto add = [&](const Shape& a_shape, const Actor& a_actor, bool a_npc, std::uint32_t a_owner) {
			// (S1.1a) The draw: CharacterCore::AddDraw.
			RayTracingCharacterCore::DrawShape shape;
			shape.handle = a_shape.handle;
			shape.matrices = &a_shape.matrices;
			shape.boneCount = a_shape.bones.size();
			shape.drawable = a_shape.drawable;
			shape.alpha = a_shape.alpha;
			shape.info = a_shape.info;
			shape.grouped = a_shape.grouped;
			std::copy_n(a_shape.origin, 3, shape.origin);
			shape.material = a_shape.material;
			shape.partClass = a_shape.PartClass();
			shape.name = a_shape.geometry ? a_shape.geometry->name.c_str() : nullptr;
			shape.replacedBy = a_shape.replacedBy;
			shape.reuse = a_shape.reuse;
			// (U1-1) Its deformation version; the bound only when it was made for this frame's read (a retiring shape has none).
			shape.frame = static_cast<std::uint32_t>(frame_);
			shape.poseFrame = a_shape.poseFrame;
			shape.morphFrame = a_shape.morphFrame;
			shape.poseBound = a_shape.boundFrame == shape.frame ? a_shape.poseBound : -1.0f;
			// (54r F3) The morph's bound in skinned units (the held pose's bones scale it); only when the morph is not this frame's.
			shape.morphBound = a_shape.morphFrame == shape.frame ? 0.0f :
			                   RayTracingCharacterCore::MorphDisplacementBound(a_shape.morphDelta, a_shape.matrices.data(), a_shape.matrices.size() / 12,
								   a_shape.restBoxOk ? a_shape.restBox : nullptr);
			// (R2) The carried group: the hand parts and the items held.
			shape.world = a_actor.world;
			shape.rank = a_actor.rank;
			shape.carried = splitCarried_ && a_owner != 0 && (a_shape.hand || (!a_shape.skin && UnderHand(a_shape.geometry.get(), a_actor.root.get())));
			if (shape.carried && shape.drawable && a_shape.hand && std::find(carriedHands_.begin(), carriedHands_.end(), a_owner) == carriedHands_.end())
				carriedHands_.push_back(a_owner);
			RayTracingCharacterCore::DrawActor actor;
			actor.serial = a_actor.serial;
			std::copy_n(a_actor.origin, 3, actor.origin);
			RayTracingCharacterCore::AddDraw(shape, actor, a_npc, a_owner, o_draws, o_bones);
		};
		for (const auto& actor : actors_) {
			if (actor->off != RayTracingSceneTable::Why::None)
				continue;  // met for the roll alone
			// (46e) One key per reference.
			const void* ref = actor->ref.get();
			std::uint32_t owner = 0;
			if (ref && !actor->world) {
				owner = static_cast<std::uint32_t>(owners_.size()) + 1;
				owners_.emplace_back(ref, owner);
			}
			if (actor->player)
				playerKey_ = owner;  // (R2)
			if (splitCarried_ && owner != 0 && actor->root) {
				std::vector<RE::NiPoint3> lights;
				for (const char* hand : { "SHIELD", "WEAPON", "NPC L Hand [LHnd]", "NPC R Hand [RHnd]" })
					CollectLights(actor->root->GetObjectByName(hand), lights);
				for (const auto& position : lights)
					heldLights_.push_back({ owner, position });
			}
			for (const auto* shapes : { &actor->shapes, &actor->retiringShapes })
				for (const auto& shape : *shapes)
					add(*shape, *actor, !actor->player && !actor->world, owner);
		}
		std::sort(owners_.begin(), owners_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		collectMs_ = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
	}
}

namespace RayTracingCharacters
{
	bool Characters::Reachable(const Actor& a_actor) const
	{
		double lo[2][3], hi[2][3];
		if (!relevance_ || !relevance_->Valid() || a_actor.player || !ActorBoxes(a_actor, lo, hi))
			return true;
		const std::uint32_t mask = InstanceMask(a_actor);
		return relevance_->Meets(lo[0], hi[0], mask) || relevance_->Meets(lo[1], hi[1], mask);
	}

	RayTracingSceneTable::Room Characters::NeedOf(const RayTracingRT::Backend& a_backend, const Actor& a_actor) const
	{
		RayTracingSceneTable::Room need;
		need.bytes = a_actor.mergedBytes;
		for (const auto& shape : a_actor.shapes) {
			need.bytes += a_backend.SkinShapeBytes(shape->handle);
			need.records += a_backend.SkinShapeRecords(shape->handle);
		}
		for (const auto& found : a_actor.drawn) {
			if (std::any_of(a_actor.shapes.begin(), a_actor.shapes.end(), [&](const std::unique_ptr<Shape>& a_shape) { return a_shape->signature == found.signature; }))
				continue;
			if (const auto refused = a_actor.refused.find(found.signature); refused != a_actor.refused.end() && refused->second != RayTracingSceneTable::Why::Budget)
				continue;
			if (const auto size = a_actor.sizes.find(found.signature); size != a_actor.sizes.end()) {
				need.bytes += size->second.bytes;
				need.records += size->second.records;
			} else {
				need.bytes += static_cast<std::uint64_t>(found.vertices * bytesPerVertex_);
				need.records += found.vertices * 3u / 2u;
			}
		}
		return need;
	}

	void Characters::AdmitActors(const RayTracingRT::Backend& a_backend)
	{
		std::uint64_t vertices = 0, bytes = 0;
		places_.clear();
		std::size_t in = 0;
		std::uint32_t last = 0;
		bool leaving = false;
		for (const auto& actor : actors_) {
			const std::uint64_t merged = a_backend.SkinGroupBytes(actor->serial);
			if (actor->in && merged != 0)
				actor->mergedBytes = merged;
			const auto need = NeedOf(a_backend, *actor);
			places_.push_back({ actor->distance, actor->player, actor->outsideFrames < kCullAfterFrames, actor->in, need });
			for (const auto& shape : actor->shapes) {
				vertices += shape->vertices;
				bytes += a_backend.SkinShapeBytes(shape->handle);
			}
			bytes += merged;
			in += actor->in ? 1 : 0;
			last = actor->in ? std::max(last, actor->rank) : last;
			leaving = leaving || !actor->retiringShapes.empty();
		}
		if (vertices > 200000)
			bytesPerVertex_ = static_cast<double>(bytes) / static_cast<double>(vertices);
		most_.Frame(roomRefused_ && !leaving && retiring_.empty(), roomRefusedRank_ >= last, in);
		RayTracingSceneTable::Admit(places_, { RayTracingRT::Backend::kSkinBudgetBytes, RayTracingRT::Backend::kCharSurfMaxRecords }, most_.most, order_, admitted_);
		for (std::uint32_t rank = 0; rank < order_.size(); ++rank)
			actors_[order_[rank]]->rank = rank;
		for (std::size_t a = 0; a < actors_.size(); ++a) {
			auto& actor = *actors_[a];
			const bool was = std::exchange(actor.in, admitted_[a] != 0);
			if (actor.in != was)
				actor.scanUntil = std::max(actor.scanUntil, frame_ + 1);  // scanned in full: its parts are captured, or their entries in the roll say why not
			if (actor.in || !was)
				continue;
			for (auto& shape : actor.shapes) {
				actor.sizes[shape->signature] = { a_backend.SkinShapeBytes(shape->handle), a_backend.SkinShapeRecords(shape->handle) };
				actor.retiringShapes.push_back(std::move(shape));  // traced this frame at this frame's pose, released in EndFrame
			}
			actor.shapes.clear();
		}
	}

	std::string Characters::MissingOf(const Actor& a_actor)
	{
		std::string parts;
		for (const auto& [geometry, why] : a_actor.left)
			if (why == RayTracingSceneTable::Why::Budget)
				parts += std::format("{}'{}'", parts.empty() ? "" : ", ", geometry->name.c_str() ? geometry->name.c_str() : "");
		return parts.empty() || !a_actor.shapes.empty() ? parts : "all its parts (" + parts + ")";
	}

	std::vector<std::string> Characters::BudgetReport() const
	{
		std::vector<std::string> lines;
		for (const auto& actor : actors_)
			if (!actor->missing.empty())
				lines.push_back(std::format("{}: {}", ActorName(actor->ref.get()), actor->missing));
		return lines;
	}

	bool Characters::ActorBoxes(
const Actor& a_actor, double o_lo[2][3], double o_hi[2][3])
	{
		// (47u) As GetBounds' margin (weapons, hair, a pose a frame ahead of the bound), a little wider.
		constexpr double kMargin = 128.0;
		if (!a_actor.root || !a_actor.skinBoundValid)
			return false;
		const auto& bound = a_actor.root->worldBound;
		if (!std::isfinite(bound.radius) || !(bound.radius > 0.0f))
			return false;
		const double now[3] = { bound.center.x, bound.center.y, bound.center.z };
		const double r0 = static_cast<double>(bound.radius) + kMargin, r1 = a_actor.skinBoundRadius + kMargin;
		for (int a = 0; a < 3; ++a) {
			if (!std::isfinite(now[a]))
				return false;
			o_lo[0][a] = now[a] - r0;
			o_hi[0][a] = now[a] + r0;
			const double held = a_actor.origin[a] + a_actor.skinBoundOffset[a];
			o_lo[1][a] = held - r1;
			o_hi[1][a] = held + r1;
		}
		return true;
	}

	bool Characters::CulledReachable(const RayTracingRelevance::Region& a_exact) const
	{
		for (const auto& actor : actors_) {
			if (!actor->culled)
				continue;
			double lo[2][3], hi[2][3];
			if (!ActorBoxes(*actor, lo, hi) || a_exact.Meets(lo[0], hi[0], InstanceMask(*actor)) || a_exact.Meets(lo[1], hi[1], InstanceMask(*actor)))
				return true;
		}
		return false;
	}

	void Characters::GetBounds(const double a_camera[3], float o_player[4], float o_others[4]) const
	{
		// (45l) The engine's world bound of each actor's 3D, with a margin (weapons, hair, a pose that
		// is a frame ahead of the bound); the other actors are merged into one sphere.
		constexpr float kMargin = 96.0f;
		constexpr float kFallbackRadius = 160.0f;
		std::fill_n(o_player, 4, 0.0f);
		std::fill_n(o_others, 4, 0.0f);
		bool haveOthers = false;
		double oc[3]{};
		double orad = 0.0;
		for (const auto& actor : actors_) {
			if (!actor || !actor->root || actor->world || actor->off != RayTracingSceneTable::Why::None)
				continue;
			const auto& bound = actor->root->worldBound;
			const auto& translate = actor->root->world.translate;
			double c[3];
			double r;
			if (std::isfinite(bound.radius) && bound.radius > 1.0f && bound.radius < 4096.0f) {
				c[0] = bound.center.x;
				c[1] = bound.center.y;
				c[2] = bound.center.z;
				r = bound.radius + kMargin;
			} else {
				c[0] = translate.x;
				c[1] = translate.y;
				c[2] = translate.z + 64.0;
				r = kFallbackRadius;
			}
			if (!std::isfinite(c[0]) || !std::isfinite(c[1]) || !std::isfinite(c[2]))
				continue;
			if (actor->player) {
				o_player[0] = static_cast<float>(c[0] - a_camera[0]);
				o_player[1] = static_cast<float>(c[1] - a_camera[1]);
				o_player[2] = static_cast<float>(c[2] - a_camera[2]);
				o_player[3] = static_cast<float>(std::max(r, static_cast<double>(o_player[3])));
				continue;
			}
			if (!haveOthers) {
				std::copy_n(c, 3, oc);
				orad = r;
				haveOthers = true;
				continue;
			}
			// Smallest sphere holding both.
			const double d[3] = { c[0] - oc[0], c[1] - oc[1], c[2] - oc[2] };
			const double dist = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
			if (dist + r <= orad)
				continue;
			if (dist + orad <= r) {
				std::copy_n(c, 3, oc);
				orad = r;
				continue;
			}
			const double newRadius = 0.5 * (dist + orad + r);
			const double k = (newRadius - orad) / std::max(dist, 1e-6);
			for (int i = 0; i < 3; ++i)
				oc[i] += d[i] * k;
			orad = newRadius;
		}
		if (haveOthers) {
			o_others[0] = static_cast<float>(oc[0] - a_camera[0]);
			o_others[1] = static_cast<float>(oc[1] - a_camera[1]);
			o_others[2] = static_cast<float>(oc[2] - a_camera[2]);
			o_others[3] = static_cast<float>(orad);
		}
	}
}
