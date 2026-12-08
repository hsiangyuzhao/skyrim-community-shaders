#include "Characters.h"

#include "CasterFilter.h"
#include "RayProbe.h"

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
		constexpr std::uint32_t kMaxNodesPerActor = 4096;
		constexpr std::uint32_t kMaxPartitions = 64;
		constexpr std::uint32_t kPlacementSamples = 64;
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

		/// (53v) A unit normal as two octahedral snorm16 halves (x low, y high; SkinCharactersCS OctDecode).
		std::uint32_t OctEncode(float a_x, float a_y, float a_z)
		{
			const float s = std::abs(a_x) + std::abs(a_y) + std::abs(a_z);
			float x = s > 1e-20f ? a_x / s : 0.0f, y = s > 1e-20f ? a_y / s : 0.0f;
			if (a_z < 0.0f) {
				const float ox = (1.0f - std::abs(y)) * (x >= 0.0f ? 1.0f : -1.0f);
				const float oy = (1.0f - std::abs(x)) * (y >= 0.0f ? 1.0f : -1.0f);
				x = ox;
				y = oy;
			}
			auto q = [](float v) { return static_cast<std::uint32_t>(static_cast<std::int32_t>(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f)) & 0xFFFF); };
			return q(x) | (q(y) << 16);
		}

		/// (53v) Smooth-Surface Ray Start: the shape's vertex normals in its own space (SkinGeometry::normals): the mesh's own (VA_NORMAL, xyz UNORM8)
		/// where it has them, else (no normal block, or a vertex with a degenerate one) the area-weighted face normals of the triangles using it,
		/// summed over every vertex at the same position (UV seams split vertices; the surface is smooth across them), turned outward from the
		/// shape's centre on the whole. Empty only when nothing could be made (the shape is traced without its smooth start).
		std::vector<std::uint32_t> MakeVertexNormals(const std::vector<float>& a_positions, const std::vector<std::uint32_t>& a_indices, const std::uint8_t* a_bytes,
			std::uint32_t a_stride, std::uint32_t a_normalOffset, std::uint32_t a_vertexCount)
		{
			std::vector<float> n(static_cast<std::size_t>(a_vertexCount) * 3, 0.0f);
			std::vector<std::uint8_t> have(a_vertexCount, 0);
			std::uint32_t missing = a_vertexCount;
			if (a_bytes && a_normalOffset != UINT32_MAX && a_normalOffset + 3 <= a_stride) {
				missing = 0;
				for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
					const std::uint8_t* p = a_bytes + static_cast<std::size_t>(v) * a_stride + a_normalOffset;
					const float x = p[0] * (2.0f / 255.0f) - 1.0f, y = p[1] * (2.0f / 255.0f) - 1.0f, z = p[2] * (2.0f / 255.0f) - 1.0f;
					const float len = std::sqrt(x * x + y * y + z * z);
					if (len > 0.5f) {
						n[v * 3 + 0] = x / len;
						n[v * 3 + 1] = y / len;
						n[v * 3 + 2] = z / len;
						have[v] = 1;
					} else
						++missing;
				}
			}
			if (missing > 0) {
				// Face normals (the winding's own sign), welded by position.
				std::vector<float> f(static_cast<std::size_t>(a_vertexCount) * 3, 0.0f);
				for (std::size_t t = 0; t + 2 < a_indices.size(); t += 3) {
					const float* a = a_positions.data() + static_cast<std::size_t>(a_indices[t]) * 3;
					const float* b = a_positions.data() + static_cast<std::size_t>(a_indices[t + 1]) * 3;
					const float* c = a_positions.data() + static_cast<std::size_t>(a_indices[t + 2]) * 3;
					const float e1[3] = { b[0] - a[0], b[1] - a[1], b[2] - a[2] }, e2[3] = { c[0] - a[0], c[1] - a[1], c[2] - a[2] };
					const float g[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
					for (int k = 0; k < 3; ++k)
						for (int c3 = 0; c3 < 3; ++c3)
							f[static_cast<std::size_t>(a_indices[t + k]) * 3 + c3] += g[c3];
				}
				std::unordered_map<std::uint64_t, std::array<float, 3>> welded;
				welded.reserve(a_vertexCount);
				auto key = [&](std::uint32_t v) {
					const float* p = a_positions.data() + static_cast<std::size_t>(v) * 3;
					auto q = [](float x) { return static_cast<std::uint64_t>(static_cast<std::int64_t>(std::lround(x * 100.0f)) & 0x1FFFFF); };
					return q(p[0]) | (q(p[1]) << 21) | (q(p[2]) << 42);
				};
				for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
					auto& s = welded[key(v)];
					for (int c3 = 0; c3 < 3; ++c3)
						s[c3] += f[static_cast<std::size_t>(v) * 3 + c3];
				}
				// Outward on the whole: the sum of n . (p - centre) over the vertices positive.
				double centre[3] = { 0.0, 0.0, 0.0 };
				for (std::uint32_t v = 0; v < a_vertexCount; ++v)
					for (int c3 = 0; c3 < 3; ++c3)
						centre[c3] += a_positions[static_cast<std::size_t>(v) * 3 + c3];
				for (double& c3 : centre)
					c3 /= std::max<std::uint32_t>(a_vertexCount, 1);
				double outward = 0.0;
				std::vector<float> computed(static_cast<std::size_t>(a_vertexCount) * 3, 0.0f);
				for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
					const auto& s = welded[key(v)];
					const float len = std::sqrt(s[0] * s[0] + s[1] * s[1] + s[2] * s[2]);
					if (len <= 1e-20f)
						continue;
					for (int c3 = 0; c3 < 3; ++c3) {
						computed[static_cast<std::size_t>(v) * 3 + c3] = s[c3] / len;
						outward += computed[static_cast<std::size_t>(v) * 3 + c3] * (a_positions[static_cast<std::size_t>(v) * 3 + c3] - centre[c3]);
					}
				}
				const float sign = outward < 0.0 ? -1.0f : 1.0f;
				for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
					if (have[v])
						continue;
					for (int c3 = 0; c3 < 3; ++c3)
						n[static_cast<std::size_t>(v) * 3 + c3] = computed[static_cast<std::size_t>(v) * 3 + c3] * sign;
				}
			}
			std::vector<std::uint32_t> packed(a_vertexCount);
			for (std::uint32_t v = 0; v < a_vertexCount; ++v) {
				const float* p = n.data() + static_cast<std::size_t>(v) * 3;
				if (!std::isfinite(p[0]) || !std::isfinite(p[1]) || !std::isfinite(p[2]) || (p[0] == 0.0f && p[1] == 0.0f && p[2] == 0.0f))
					packed[v] = OctEncode(0.0f, 0.0f, 1.0f);  // unused / degenerate: a valid unit normal (never NaN on the GPU)
				else
					packed[v] = OctEncode(p[0], p[1], p[2]);
			}
			return packed;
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
			} else if (a_geometry->GetType().get() == RE::BSGeometry::Type::kTriShape) {
				if (auto* triShape = a_geometry->AsTriShape()) {
					hash = Mix(hash, triShape->GetTrishapeRuntimeData().vertexCount);
					parts.vertexCount = triShape->GetTrishapeRuntimeData().vertexCount;
				}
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

		bool ContainsHair(const char* a_name)
		{
			if (!a_name)
				return false;
			std::string_view name(a_name);
			for (std::size_t i = 0; i + 4 <= name.size(); ++i) {
				if ((name[i] | 0x20) == 'h' && (name[i + 1] | 0x20) == 'a' && (name[i + 2] | 0x20) == 'i' && (name[i + 3] | 0x20) == 'r')
					return true;
			}
			return false;
		}

		/// (47p, "Ray tracing: leave out tiny parts that cast nothing") Eyes, brows and the mouth (teeth, tongue): tiny FaceGen
		/// parts inside or on the head. The head's own shadow covers theirs, and a hit this close to the character's own surface
		/// is ignored by the trace anyway (kCharacterSelfShadowOffset).
		bool TinyFacePart(RE::BSGeometry* a_geometry, bool a_lashes)
		{
			const auto& bound = a_geometry->worldBound;
			if (!(bound.radius > 0.0f) || bound.radius > 8.0f)
				return false;
			bool underFace = false;
			int depth = 0;
			for (RE::NiAVObject* node = a_geometry->parent; node && depth < 3; node = node->parent, ++depth) {
				if (netimmerse_cast<RE::BSFaceGenNiNode*>(node)) {
					underFace = true;
					break;
				}
			}
			if (!underFace)
				return false;
			const char* raw = a_geometry->name.c_str();
			if (!raw)
				return false;
			std::string name(raw);
			for (auto& c : name)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			for (const char* key : { "eyes", "brow", "mouth", "teeth", "tongue" })
				if (name.find(key) != std::string::npos)
					return true;
			// (49h) "Eyelashes" does not contain "eyes" (with Hair: Ignore Faint Strands in RT on).
			if (a_lashes && name.find("lash") != std::string::npos)
				return true;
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

		/// (45j) How a shape was recognised as hair: 0 = not hair, 1 = its material is the hair tint
		/// material (what the game's and Community Shaders' hair shading key on), 2 = "hair" in its name
		/// or in its diffuse texture path (wigs, hair added as armour without the hair tint material).
		int HairKind(RE::BSGeometry* a_geometry, RE::BSLightingShaderProperty* a_lighting)
		{
			if (a_lighting) {
				__try {
					auto* material = a_lighting->material;
					if (material && material->GetFeature() == RE::BSShaderMaterial::Feature::kHairTint)
						return 1;
				} __except (EXCEPTION_EXECUTE_HANDLER) {
				}
			}
			if (ContainsHair(a_geometry->name.c_str()))
				return 2;
			// (47g) The texture-path match is ignored for an invisible helper (material alpha 0).
			if (a_lighting && !InvisibleHelper(a_lighting)) {
				char path[512]{};
				__try {
					auto* material = static_cast<RE::BSLightingShaderMaterialBase*>(a_lighting->material);
					RE::NiSourceTexture* source = material ? material->diffuseTexture.get() : nullptr;
					const char* name = source ? source->name.c_str() : nullptr;
					if (name)
						strncpy_s(path, name, _TRUNCATE);
				} __except (EXCEPTION_EXECUTE_HANDLER) {
					path[0] = 0;
				}
				if (ContainsHair(path))
					return 2;
			}
			return 0;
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

		/// (53z) The diagnostics' part class of a captured shape (RayProbe::PartClass): hair and physics parts as the capture decided them, then
		/// the FaceGen head parts by their BGSHeadPart type (kFace / kEyes / kHair / kEyebrows / kFacialHair / kScar / kMisc; FaceGen names the
		/// head's shapes after them), FaceGen shapes by name, hands by name, the skin by its material (skin tint = body, FaceGen = head), else
		/// clothing / armour. Only shown by the debug tools: nothing traced depends on it.
		std::uint8_t PartClassOf(RE::BSGeometry* a_geometry, RE::BSLightingShaderProperty* a_lighting, bool a_hair, bool a_physics, RE::TESObjectREFR* a_ref)
		{
			if (a_hair)
				return RayProbe::kPartHair;
			if (a_physics)
				return RayProbe::kPartPhysics;
			const char* raw = a_geometry->name.c_str();
			std::string name(raw ? raw : "");
			switch (HeadPartTypeOf(raw, a_ref)) {
			case static_cast<int>(RE::BGSHeadPart::HeadPartType::kFace):
			case static_cast<int>(RE::BGSHeadPart::HeadPartType::kScar):
				return RayProbe::kPartHead;
			case static_cast<int>(RE::BGSHeadPart::HeadPartType::kEyes):
				return RayProbe::kPartEyes;
			case static_cast<int>(RE::BGSHeadPart::HeadPartType::kHair):
				return RayProbe::kPartHair;
			case static_cast<int>(RE::BGSHeadPart::HeadPartType::kEyebrows):
			case static_cast<int>(RE::BGSHeadPart::HeadPartType::kFacialHair):
				return RayProbe::kPartBrows;
			default:
				break;
			}
			for (auto& c : name)
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			auto has = [&](const char* a_key) { return name.find(a_key) != std::string::npos; };
			bool underFace = false;
			int depth = 0;
			for (RE::NiAVObject* node = a_geometry->parent; node && depth < 3; node = node->parent, ++depth) {
				if (netimmerse_cast<RE::BSFaceGenNiNode*>(node)) {
					underFace = true;
					break;
				}
			}
			if (underFace || has("head") || has("face")) {
				if (has("eyes") || has("eyeball"))
					return RayProbe::kPartEyes;
				if (has("brow") || has("lash") || has("beard") || has("mustache") || has("moustache") || has("goatee") || has("sideburn"))
					return RayProbe::kPartBrows;
				if (underFace || has("head"))
					return RayProbe::kPartHead;
			}
			if (has("hand") && !has("glove") && !has("gauntlet"))
				return RayProbe::kPartHands;
			const RE::BSShaderMaterial::Feature feature = MaterialFeature(a_lighting);
			if (feature == RE::BSShaderMaterial::Feature::kFaceGenRGBTint)
				return RayProbe::kPartBody;
			if (feature == RE::BSShaderMaterial::Feature::kFaceGen)
				return RayProbe::kPartHead;
			if (has("body") && !has("armor") && !has("armour") && !has("cloth"))
				return RayProbe::kPartBody;
			return RayProbe::kPartClothing;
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

		/// (46m) Bone world * skin-to-bone for every bone (NiTransform::operator*, inlined: rotate = W.R * S.R, scale = W.s * S.s,
		/// translate = W.t + (W.R * S.t) * W.s), stored as 12 floats (rotation * scale, translation relative to a_origin).
		/// One pass, no copies; SEH: false on a bad read, a missing bone, or a non-finite / huge value.
		template <class B>
		bool ReadBoneMatrices(const B* a_bones, std::size_t a_count, const double a_origin[3], float* o_out)
		{
			__try {
				for (std::size_t i = 0; i < a_count; ++i) {
					const RE::NiAVObject* node = a_bones[i].node.get();
					if (!node)
						return false;
					const RE::NiTransform& w = node->world;
					const RE::NiTransform& s = a_bones[i].skinToBone;
					const float scale = w.scale * s.scale;
					const float wt[3] = { w.translate.x, w.translate.y, w.translate.z };
					float* out = o_out + i * 12;
					for (int r = 0; r < 3; ++r) {
						const float w0 = w.rotate.entry[r][0], w1 = w.rotate.entry[r][1], w2 = w.rotate.entry[r][2];
						for (int c = 0; c < 3; ++c)
							out[r * 4 + c] = (w0 * s.rotate.entry[0][c] + w1 * s.rotate.entry[1][c] + w2 * s.rotate.entry[2][c]) * scale;
						const float t = wt[r] + (w0 * s.translate.x + w1 * s.translate.y + w2 * s.translate.z) * w.scale;
						out[r * 4 + 3] = static_cast<float>(static_cast<double>(t) - a_origin[r]);
					}
					for (int k = 0; k < 12; ++k)
						if (!(std::fabs(out[k]) <= 1.0e6f))  // also NaN
							return false;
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

		/// (46m) The read lanes: this thread plus kReadLanes - 1 workers that run per-actor reads (engine nodes, read only)
		/// while this thread waits for them at the same point of the frame. A worker that wakes after every item was
		/// taken does nothing; the join waits only for items a worker is working on. Never destroyed (its threads live
		/// until the process ends).
		class ReadPool
		{
		public:
			using Job = void (*)(void*, std::uint32_t);
			static ReadPool& Get()
			{
				static ReadPool* pool = new ReadPool();
				return *pool;
			}
			/// a_job(a_context, i) for every i < a_count; returns once all are done: the lanes that took part.
			std::uint32_t Run(std::uint32_t a_count, Job a_job, void* a_context)
			{
				if (a_count <= 1 || !Start()) {
					for (std::uint32_t i = 0; i < a_count; ++i)
						a_job(a_context, i);
					return 1;
				}
				std::uint32_t generation = 0;
				{
					std::scoped_lock lock(mutex_);
					generation = ++generation_;
					job_ = a_job;
					context_ = a_context;
					count_ = a_count;
					done_.store(0, std::memory_order_relaxed);
					helpers_.store(0, std::memory_order_relaxed);
					next_.store(static_cast<std::uint64_t>(generation) << 32, std::memory_order_release);
				}
				cv_.notify_all();
				std::uint32_t index = 0;
				while (Take(generation, a_count, index)) {
					a_job(a_context, index);
					done_.fetch_add(1, std::memory_order_acq_rel);
				}
				for (std::uint32_t spin = 0; done_.load(std::memory_order_acquire) < a_count; ++spin) {
					if (spin < 4096)
						YieldProcessor();
					else
						SwitchToThread();
				}
				return 1 + helpers_.load(std::memory_order_relaxed);
			}

		private:
			bool Take(std::uint32_t a_generation, std::uint32_t a_count, std::uint32_t& o_index)
			{
				std::uint64_t value = next_.load(std::memory_order_acquire);
				for (;;) {
					if (static_cast<std::uint32_t>(value >> 32) != a_generation || static_cast<std::uint32_t>(value) >= a_count)
						return false;
					if (next_.compare_exchange_weak(value, value + 1, std::memory_order_acq_rel)) {
						o_index = static_cast<std::uint32_t>(value);
						return true;
					}
				}
			}
			bool Start()
			{
				if (started_)
					return workers_ > 0;
				started_ = true;
				for (std::uint32_t i = 0; i + 1 < kReadLanes; ++i) {
					try {
						std::thread worker([this] { Worker(); });
						SetThreadPriority(worker.native_handle(), THREAD_PRIORITY_HIGHEST);  // short bursts the render thread waits for
						SetThreadDescription(worker.native_handle(), L"CS RayTracing character reads");
						worker.detach();
						++workers_;
					} catch (const std::exception& e) {
						logger::warn("[RayTracing] Characters: a read lane could not be started ({}); {} running", e.what(), workers_);
						break;
					}
				}
				if (workers_ == 0)
					logger::warn("[RayTracing] Characters: no read lane could be started; the reads stay on the render thread");
				return workers_ > 0;
			}
			void Worker()
			{
				std::uint32_t seen = 0;
				for (;;) {
					std::uint32_t generation = 0, count = 0;
					Job job = nullptr;
					void* context = nullptr;
					{
						std::unique_lock lock(mutex_);
						cv_.wait(lock, [&] { return generation_ != seen; });
						seen = generation = generation_;
						job = job_;
						context = context_;
						count = count_;
					}
					bool took = false;
					std::uint32_t index = 0;
					while (Take(generation, count, index)) {
						if (!took) {
							took = true;
							helpers_.fetch_add(1, std::memory_order_relaxed);
						}
						job(context, index);
						done_.fetch_add(1, std::memory_order_acq_rel);
					}
				}
			}

			std::mutex mutex_;
			std::condition_variable cv_;
			std::uint32_t generation_ = 0;
			Job job_ = nullptr;
			void* context_ = nullptr;
			std::uint32_t count_ = 0;
			std::atomic<std::uint64_t> next_{ 0 };  // generation << 32 | next item
			std::atomic<std::uint32_t> done_{ 0 };
			std::atomic<std::uint32_t> helpers_{ 0 };
			bool started_ = false;
			std::uint32_t workers_ = 0;
		};

		RE::NiPoint3 Apply(const float* a_m, const float a_p[3])
		{
			return { a_m[0] * a_p[0] + a_m[1] * a_p[1] + a_m[2] * a_p[2] + a_m[3], a_m[4] * a_p[0] + a_m[5] * a_p[1] + a_m[6] * a_p[2] + a_m[7],
				a_m[8] * a_p[0] + a_m[9] * a_p[1] + a_m[10] * a_p[2] + a_m[11] };
		}

		enum class Reject
		{
			None,
			Shader,
			GeometryType,
			PhysicsOff,
			AlphaOff,
		};
	}

	Characters::~Characters()
	{
		new std::vector<std::unique_ptr<Actor>>(std::move(actors_));
		new std::vector<std::unique_ptr<Actor>>(std::move(retiring_));
	}

	void Characters::Configure(bool a_physics, bool a_hair, bool a_alpha, bool a_firstPersonPlayer, bool a_dropTiny)
	{
		if (a_physics != physics_ || a_hair != hair_ || a_alpha != alpha_ || a_dropTiny != dropTiny_)
			RequestFlush();
		dropTiny_ = a_dropTiny;  // (47p)
		physics_ = a_physics;
		hair_ = a_hair;
		alpha_ = a_alpha;
		firstPersonPlayer_ = a_firstPersonPlayer;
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

	void Characters::ReleaseShape(RayTracingRT::Backend& a_backend, Shape& a_shape)
	{
		if (a_shape.registered)
			RayTracingCasterFilter::Remove(a_shape.geometry.get());
		a_shape.registered = false;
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

	void Characters::ReleaseActor(RayTracingRT::Backend& a_backend, Actor& a_actor)
	{
		for (auto* shapes : { &a_actor.shapes, &a_actor.retiringShapes }) {
			for (auto& shape : *shapes)
				ReleaseShape(a_backend, *shape);
			shapes->clear();
		}
	}

	void Characters::ReleaseAll(RayTracingRT::Backend& a_backend)
	{
		shapeNotes_.clear();  // (53p)
		for (auto* list : { &actors_, &retiring_ }) {
			for (auto& actor : *list)
				ReleaseActor(a_backend, *actor);
			list->clear();
		}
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

	std::string Characters::ActorName(const RE::TESObjectREFR* a_ref)
	{
		if (!a_ref)
			return "(none)";
		const char* name = SafeDisplayName(const_cast<RE::TESObjectREFR*>(a_ref));
		return std::format("'{}' ({:08X})", name ? name : "?", a_ref->GetFormID());
	}

	namespace
	{
		// (53p) The skip counter Capture raised (the reason a shape was left out), for the per-shape list.
		const char* SkipReason(const Stats& a_before, const Stats& a_after)
		{
			if (a_after.skipShader != a_before.skipShader)
				return "shader rule (no Lighting shader, decal / refraction / LOD, does not cast shadows, alpha-blended only, or invisible helper)";
			if (a_after.skipHairOff != a_before.skipHairOff)
				return "hair with Hair on the shadow map";
			if (a_after.skipPhysicsOff != a_before.skipPhysicsOff)
				return "physics part (HDT) with physics parts off";
			if (a_after.skipAlphaOff != a_before.skipAlphaOff)
				return "alpha-tested with alpha-tested casters off";
			if (a_after.skipTinyFace != a_before.skipTinyFace)
				return "tiny face part (eyes, brows, mouth)";
			if (a_after.skipNoCpuData != a_before.skipNoCpuData)
				return "no CPU copy of its vertices / indices";
			if (a_after.skipGeometryType != a_before.skipGeometryType)
				return "geometry type not supported";
			if (a_after.skipBadData != a_before.skipBadData)
				return "bad data (index / bone out of range, unknown vertex layout)";
			if (a_after.skipPlacement != a_before.skipPlacement)
				return "placement (skinned vertices outside the game's bounds)";
			if (a_after.skipBackend != a_before.skipBackend)
				return "refused by the backend (VRAM budget, size)";
			if (a_after.skipAlphaFailed != a_before.skipAlphaFailed)
				return "alpha texture / record failed";
			return "not capturable (other)";
		}
	}

	void Characters::NoteSkipped(const Actor& a_actor, const RE::BSGeometry* a_geometry, const char* a_why)
	{
		if (!a_geometry || (shapeNotes_.size() >= kShapeNotesMax && !shapeNotes_.contains(a_geometry)))
			return;
		auto& note = shapeNotes_[a_geometry];
		note.formID = a_actor.ref ? a_actor.ref->GetFormID() : 0u;
		note.shape = a_geometry->name.c_str() ? a_geometry->name.c_str() : "";
		note.why = a_why;
	}

	std::vector<std::string> Characters::ShapeReport(const RayTracingRT::Backend& a_backend) const
	{
		// (53p) Per actor: every captured shape with its kind and state, then the shapes left out (as judged when first seen; a part since
		// unequipped may still be listed).
		std::vector<std::string> lines;
		for (const auto& actor : actors_) {
			const std::uint32_t formID = actor->ref ? actor->ref->GetFormID() : 0u;
			lines.push_back(std::format("{}{}{}{}", ActorName(actor->ref.get()), actor->player ? " [player]" : "", actor->bodyOnly ? " [NPC body only: far]" : "",
				actor->culled ? " [pose held: outside the rays]" : ""));
			for (const auto& shape : actor->shapes) {
				const char* name = shape->geometry && shape->geometry->name.c_str() ? shape->geometry->name.c_str() : "";
				std::string kind = shape->skin ? "skinned" : "rigid";
				if (shape->grouped)
					kind += ", merged";
				if (shape->physics)
					kind += ", physics";
				if (shape->hair)
					kind += ", hair";
				if (shape->alpha)
					kind += ", cut-out";
				if (shape->face)
					kind += ", face";
				const char* state = "TRACED";
				if (actor->bodyOnly && !shape->BodyPart())
					state = "left out: NPC body only (far)";
				else if (!shape->registered)
					state = "waiting: not registered yet";
				else if (!shape->drawable)
					state = shape->alpha ? "waiting: cut-out texture not ready" : "waiting: not in the TLAS yet";
				else if (!a_backend.IsSkinShapeReady(shape->handle))
					state = "waiting: BLAS not built yet";
				lines.push_back(std::format("    {} | {} | class: {} | {} tris | {}{}", name, kind, RayProbe::PartClassName(shape->partClass), shape->triangles, state, shape->reuse ? " (last pose reused)" : ""));
			}
			for (const auto& [geometry, note] : shapeNotes_) {
				if (note.formID != formID)
					continue;
				if (std::any_of(actor->shapes.begin(), actor->shapes.end(), [&](const std::unique_ptr<Shape>& a_shape) { return a_shape->geometry.get() == geometry; }))
					continue;
				lines.push_back(std::format("    {} | NOT TRACED: {}", note.shape, note.why));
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
		static thread_local std::vector<std::pair<RE::NiAVObject*, int>> stack;  // (46m) per read lane, no allocation per call
		stack.clear();
		stack.emplace_back(a_actor.root.get(), 0);
		std::uint32_t visited = 0;
		while (!stack.empty() && visited < kMaxNodesPerActor) {
			auto [object, depth] = stack.back();
			stack.pop_back();
			++visited;
			if (!object || depth > 64)
				continue;
			// Hidden subtrees are not drawn (nor cast) by the game. The player's third-person root
			// is taken in first person too: the game casts the player's shadow with that model.
			if (object->GetFlags().any(RE::NiAVObject::Flag::kHidden) && !(a_actor.player && object == a_actor.root.get()))
				continue;
			if (auto* node = object->AsNode()) {
				if (netimmerse_cast<RE::NiBillboardNode*>(node))
					continue;
				for (auto& child : node->GetChildren())
					if (child)
						stack.emplace_back(child.get(), depth + 1);
				continue;
			}
			auto* geometry = object->AsGeometry();
			if (!geometry)
				continue;
			const auto type = geometry->GetType().get();
			if (type != RE::BSGeometry::Type::kTriShape && type != RE::BSGeometry::Type::kDynamicTriShape)
				continue;
			// (49m) Refresh Changed Character Shapes: the vertex sample of the shapes already captured (a new one is sampled at its capture).
			Found entry{ geometry, 0, 0 };
			if (a_content && std::any_of(a_actor.shapes.begin(), a_actor.shapes.end(), [&](const std::unique_ptr<Shape>& a_shape) { return a_shape->geometry.get() == geometry; }))
				entry.content = ContentHash(geometry, entry.samples, &entry.face);  // (53k) + the decoded sample
			entry.signature = Signature(geometry, &entry.parts);
			o_found.push_back(entry);
		}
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
				o_why = std::format("class: overlay (not traced) -- shares the vertex data of '{}' ({} vertices{})", baseName, layer.parts.vertexCount, tag);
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
				o_why = std::format("class: overlay (not traced) -- coincident with '{}' ({} vertices, {} sampled positions equal{})", baseName,
					layer.parts.vertexCount, kContentSamples, tag);
				return true;
			}
		}
		return false;
	}

	bool Characters::ReadBones(const Shape& a_shape, const double a_origin[3], std::vector<float>& o_matrices)
	{
		// (46m) One pass straight into the matrices (no copies of the nodes / transforms first).
		const std::size_t count = a_shape.bones.size();
		if (count == 0)
			return false;
		o_matrices.resize(count * 12);
		return ReadBoneMatrices(a_shape.bones.data(), count, a_origin, o_matrices.data());
	}

	void Characters::ReadActor(Actor& a_actor, bool a_scan, bool a_content)
	{
		a_actor.readOk = false;
		a_actor.scanned = a_scan;
		a_actor.bonesRead = 0;
		RE::NiAVObject* root = a_actor.root.get();
		const auto translate = root->world.translate;
		a_actor.origin[0] = translate.x;
		a_actor.origin[1] = translate.y;
		a_actor.origin[2] = translate.z;
		if (a_scan) {
			Enumerate(a_actor, a_actor.found, a_content);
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
		for (auto& shape : a_actor.shapes) {
			shape->freshOk = ReadBones(*shape, a_actor.origin, shape->fresh);
			if (shape->freshOk)
				a_actor.bonesRead += static_cast<std::uint32_t>(shape->bones.size());
		}
		a_actor.readOk = true;
	}

	std::unique_ptr<Characters::Shape> Characters::Capture(RayTracingRT::Backend& a_backend, Actor& a_actor, RE::BSGeometry* a_geometry,
		std::uint64_t a_signature, const Shape* a_inherit)
	{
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
		// Shader rules: Lighting shader, casts shadows, no decal / refraction / LOD, not only blended.
		auto* lighting = netimmerse_cast<RE::BSLightingShaderProperty*>(runtime.properties[RE::BSGeometry::States::kEffect].get());
		using F = RE::BSShaderProperty::EShaderPropertyFlag;
		if (!lighting || lighting->flags.any(F::kDecal, F::kDynamicDecal, F::kRefraction, F::kLODObjects) || lighting->flags.none(F::kCastShadows)) {
			++stats_.skipShader;
			return nullptr;
		}
		// (47g) Invisible helper meshes (material alpha 0) are not traced as solid geometry.
		if (InvisibleHelper(lighting)) {
			++stats_.skipShader;
			logOther("shader: material alpha 0 (invisible helper)");
			return nullptr;
		}
		auto* alphaProperty = netimmerse_cast<RE::NiAlphaProperty*>(runtime.properties[RE::BSGeometry::States::kProperty].get());
		const bool alphaTested = alphaProperty && alphaProperty->GetAlphaTesting();
		if (alphaProperty && !alphaTested && alphaProperty->GetAlphaBlending()) {
			++stats_.skipShader;
			return nullptr;
		}
		// (45j) Hair is its own category (its cards are not a solid surface: the hair shader's own
		// shadowing looks better), the other physics parts (capes, skirts) another one.
		const int hairKind = HairKind(a_geometry, lighting);
		const bool hair = hairKind != 0;
		const bool physics = !hair && IsPhysicsPart(a_geometry, a_actor.root.get());
		if (hair && !hair_) {
			++stats_.skipHairOff;
			return nullptr;
		}
		if (physics && !physics_) {
			++stats_.skipPhysicsOff;
			return nullptr;
		}
		if (hair)
			++(hairKind == 1 ? stats_.hairByTint : stats_.hairByName);
		if (hair && !alphaTested)
			logAlpha("hair-class shape without an alpha test (no NiAlphaProperty test): traced as a SOLID surface in the merged character BLAS");  // (53az)
		if (alphaTested && (!alpha_ || !a_backend.SkinAlphaAvailable())) {
			++stats_.skipAlphaOff;
			return nullptr;
		}
		// (47p) Tiny face parts that cast nothing visible (eyes, brows, mouth): not skinned or built at all.
		if (dropTiny_ && !hair && TinyFacePart(a_geometry, strictAlpha_)) {
			++stats_.skipTinyFace;
			return nullptr;
		}

		auto shape = std::make_unique<Shape>();
		shape->geometry = RE::NiPointer<RE::BSGeometry>(a_geometry);
		shape->signature = a_signature;
		shape->physics = physics;
		shape->hair = hair;
		shape->partClass = PartClassOf(a_geometry, lighting, hair, physics, a_actor.ref.get());  // (53z)

		// --- Vertex data: the skin partition's (skinned) or the shape's own CPU copy (rigid).
		auto* skin = runtime.skinInstance.get();
		const bool dynamic = a_geometry->GetType().get() == RE::BSGeometry::Type::kDynamicTriShape;
		std::uint32_t vertexCount = 0;
		RE::BSGraphics::VertexDesc vertexDesc{};
		const std::uint8_t* rawVertices = nullptr;
		std::vector<RE::NiSkinPartition::Partition> partitions;
		SkinRefs refs;
		std::uint64_t partitionMask = ~0ull;
		if (skin) {
			if (!ReadSkinRefs(skin, refs) || refs.partitions == 0 || refs.partitions > kMaxPartitions) {
				++stats_.skipNoCpuData;
				logOther("no skin data / partitions");
				return nullptr;
			}
			if (refs.boneCount == 0 || refs.boneCount > 256) {
				++stats_.skipBadData;
				logOther("bone count out of range");
				return nullptr;
			}
			partitions.resize(refs.partitions);
			if (!SafeCopy(partitions.data(), refs.partitionData, partitions.size() * sizeof(RE::NiSkinPartition::Partition)) || !partitions[0].buffData) {
				++stats_.skipNoCpuData;
				logOther("skin partitions unreadable");
				return nullptr;
			}
			RE::BSGraphics::TriShape buffer{};
			if (!SafeCopy(&buffer, partitions[0].buffData, sizeof(buffer))) {
				++stats_.skipNoCpuData;
				return nullptr;
			}
			vertexDesc = buffer.vertexDesc;
			rawVertices = buffer.rawVertexData;
			vertexCount = refs.vertexCount;
			partitionMask = PartitionMask(skin, refs.partitions);
			shape->skin = RE::NiPointer<RE::NiSkinInstance>(skin);
		} else {
			if (dynamic || !runtime.rendererData) {
				++stats_.skipGeometryType;
				return nullptr;
			}
			vertexDesc = runtime.rendererData->vertexDesc;
			rawVertices = runtime.rendererData->rawVertexData;
			vertexCount = a_geometry->AsTriShape() ? a_geometry->AsTriShape()->GetTrishapeRuntimeData().vertexCount : 0;
		}
		if (vertexCount == 0 || vertexCount > 65535) {
			++stats_.skipBadData;
			logOther("vertex count out of range");
			return nullptr;
		}

		std::uint64_t descBits = 0;
		std::memcpy(&descBits, &vertexDesc, sizeof(descBits));
		const std::uint32_t stride = static_cast<std::uint32_t>(descBits & 0xF) * 4;
		const auto flags = vertexDesc.GetFlags();
		if (stride == 0 || (!rawVertices && !dynamic)) {
			++stats_.skipNoCpuData;
			logOther("no CPU vertex copy");
			return nullptr;
		}
		static thread_local std::vector<std::uint8_t> bytes;
		bytes.resize(static_cast<std::size_t>(vertexCount) * stride);
		if (rawVertices && !SafeCopy(bytes.data(), rawVertices, bytes.size())) {
			++stats_.skipBadData;
			logOther("vertex copy unreadable");
			return nullptr;
		}
		// Next attribute offset after a given one: the size of that attribute's block.
		auto blockSize = [&](RE::BSGraphics::Vertex::Attribute a_attribute) {
			const std::uint32_t offset = vertexDesc.GetAttributeOffset(a_attribute);
			std::uint32_t next = stride;
			for (std::uint32_t attribute = 0; attribute < RE::BSGraphics::Vertex::VA_COUNT; ++attribute) {
				if (!(flags & (1u << attribute)))
					continue;
				const std::uint32_t o = vertexDesc.GetAttributeOffset(static_cast<RE::BSGraphics::Vertex::Attribute>(attribute));
				if (o > offset && o < next)
					next = o;
			}
			return next > offset ? next - offset : 0u;
		};

		// Positions: the morphed ones of a BSDynamicTriShape (face), else from the vertex data.
		std::vector<float> positions(static_cast<std::size_t>(vertexCount) * 3);
		bool havePositions = false;
		if (dynamic) {
			auto& dynamicData = static_cast<RE::BSDynamicTriShape*>(a_geometry)->GetDynamicTrishapeRuntimeData();
			static thread_local std::vector<float> morphed;
			morphed.resize(static_cast<std::size_t>(vertexCount) * 4);
			bool copied = false;
			{
				RE::BSSpinLockGuard lock(dynamicData.lock);
				if (dynamicData.dynamicData && dynamicData.dataSize >= morphed.size() * sizeof(float))
					copied = SafeCopy(morphed.data(), dynamicData.dynamicData, morphed.size() * sizeof(float));
			}
			if (copied) {
				for (std::uint32_t v = 0; v < vertexCount; ++v)
					std::copy_n(morphed.data() + v * 4, 3, positions.data() + v * 3);
				havePositions = true;
				++stats_.dynamicShapes;
			}
		}
		if (!havePositions) {
			if (!(flags & RE::BSGraphics::Vertex::VF_VERTEX) || !rawVertices) {
				++stats_.skipNoCpuData;
				logOther("no vertex positions");
				return nullptr;
			}
			const std::uint32_t offset = vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_POSITION);
			const bool full = blockSize(RE::BSGraphics::Vertex::VA_POSITION) >= 12;
			if (offset + (full ? 12u : 6u) > stride) {
				++stats_.skipBadData;
				logOther("unknown vertex layout");
				return nullptr;
			}
			for (std::uint32_t v = 0; v < vertexCount; ++v) {
				const std::uint8_t* p = bytes.data() + static_cast<std::size_t>(v) * stride + offset;
				if (full) {
					std::memcpy(positions.data() + v * 3, p, sizeof(float) * 3);
				} else {
					DirectX::PackedVector::HALF h[3];
					std::memcpy(h, p, sizeof(h));
					for (int a = 0; a < 3; ++a)
						positions[v * 3 + a] = DirectX::PackedVector::XMConvertHalfToFloat(h[a]);
				}
			}
		}
		for (const float value : positions) {
			if (!std::isfinite(value) || std::abs(value) > 1.0e6f) {
				++stats_.skipBadData;
				logOther("non-finite vertex positions");
				return nullptr;
			}
		}

		// --- Indices (visible partitions only) and the partition of every vertex (palette mode).
		std::vector<std::uint32_t> indices;
		std::vector<std::uint8_t> vertexPartition(vertexCount, 0xFF);
		std::vector<std::vector<std::uint16_t>> palettes;
		if (skin) {
			palettes.resize(partitions.size());
			for (std::size_t p = 0; p < partitions.size(); ++p) {
				const auto& partition = partitions[p];
				if (partition.numBones > 0 && partition.numBones <= 256 && partition.bones) {
					palettes[p].resize(partition.numBones);
					if (!SafeCopy(palettes[p].data(), partition.bones, palettes[p].size() * sizeof(std::uint16_t)))
						palettes[p].clear();
				}
				if (!(partitionMask & (1ull << p)) || partition.triangles == 0 || !partition.buffData)
					continue;
				RE::BSGraphics::TriShape buffer{};
				if (!SafeCopy(&buffer, partition.buffData, sizeof(buffer)) || !buffer.rawIndexData) {
					++stats_.skipNoCpuData;
					logOther("no CPU index copy");
					return nullptr;
				}
				static thread_local std::vector<std::uint16_t> partIndices;
				partIndices.resize(static_cast<std::size_t>(partition.triangles) * 3);
				if (!SafeCopy(partIndices.data(), buffer.rawIndexData, partIndices.size() * sizeof(std::uint16_t))) {
					++stats_.skipBadData;
					return nullptr;
				}
				for (const auto index : partIndices) {
					if (index >= vertexCount) {
						++stats_.skipBadData;
						logOther("index out of range");
						return nullptr;
					}
					indices.push_back(index);
					if (vertexPartition[index] == 0xFF)
						vertexPartition[index] = static_cast<std::uint8_t>(p);
				}
			}
		} else {
			const std::uint32_t triangles = a_geometry->AsTriShape()->GetTrishapeRuntimeData().triangleCount;
			if (triangles == 0 || !runtime.rendererData->rawIndexData) {
				++stats_.skipNoCpuData;
				return nullptr;
			}
			static thread_local std::vector<std::uint16_t> rigidIndices;
			rigidIndices.resize(static_cast<std::size_t>(triangles) * 3);
			if (!SafeCopy(rigidIndices.data(), runtime.rendererData->rawIndexData, rigidIndices.size() * sizeof(std::uint16_t))) {
				++stats_.skipBadData;
				return nullptr;
			}
			for (const auto index : rigidIndices) {
				if (index >= vertexCount) {
					++stats_.skipBadData;
					logOther("index out of range");
					return nullptr;
				}
				indices.push_back(index);
			}
		}
		if (indices.empty() || indices.size() / 3 > 131072) {
			++stats_.skipBadData;
			return nullptr;
		}

		// --- Bones: the skin's list (world * skin-to-bone) or the shape itself (rigid).
		if (skin) {
			static thread_local std::vector<RE::NiAVObject*> boneNodes;
			static thread_local std::vector<RE::NiSkinData::BoneData> boneData;
			boneNodes.resize(refs.boneCount);
			boneData.resize(refs.boneCount);
			if (!SafeCopy(boneNodes.data(), refs.bones, boneNodes.size() * sizeof(RE::NiAVObject*)) ||
				!SafeCopy(boneData.data(), refs.boneData, boneData.size() * sizeof(RE::NiSkinData::BoneData))) {
				++stats_.skipBadData;
				logOther("bone list unreadable");
				return nullptr;
			}
			shape->bones.resize(refs.boneCount);
			for (std::uint32_t i = 0; i < refs.boneCount; ++i) {
				if (!boneNodes[i]) {
					++stats_.skipBadData;
					logOther("a bone is missing");
					return nullptr;
				}
				shape->bones[i].node = RE::NiPointer<RE::NiAVObject>(boneNodes[i]);
				shape->bones[i].skinToBone = boneData[i].skinToBone;
			}
		} else {
			shape->bones.resize(1);
			shape->bones[0].node = RE::NiPointer<RE::NiAVObject>(a_geometry);
		}

		// --- Weights and bone indices (as stored: partition-local or global, decided below).
		struct Influence
		{
			std::uint8_t bones[4];
			float weights[4];
		};
		std::vector<Influence> influences(vertexCount);
		if (skin) {
			if (!(flags & RE::BSGraphics::Vertex::VF_SKINNED) || !rawVertices) {
				++stats_.skipBadData;
				logOther("skinned shape without skinning data");
				return nullptr;
			}
			const std::uint32_t offset = vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_SKINNING);
			if (offset + 12 > stride) {
				++stats_.skipBadData;
				logOther("unknown skinning layout");
				return nullptr;
			}
			for (std::uint32_t v = 0; v < vertexCount; ++v) {
				const std::uint8_t* p = bytes.data() + static_cast<std::size_t>(v) * stride + offset;
				DirectX::PackedVector::HALF h[4];
				std::memcpy(h, p, sizeof(h));
				auto& influence = influences[v];
				std::memcpy(influence.bones, p + 8, 4);
				float sum = 0.0f;
				for (int i = 0; i < 4; ++i) {
					const float w = DirectX::PackedVector::XMConvertHalfToFloat(h[i]);
					influence.weights[i] = std::isfinite(w) && w > 0.0f ? w : 0.0f;
					sum += influence.weights[i];
				}
				if (sum > 1.0e-6f) {
					for (float& w : influence.weights)
						w /= sum;
				} else {
					influence.weights[0] = 1.0f;
					influence.weights[1] = influence.weights[2] = influence.weights[3] = 0.0f;
				}
			}
		} else {
			for (auto& influence : influences) {
				influence = Influence{ { 0, 0, 0, 0 }, { 1.0f, 0.0f, 0.0f, 0.0f } };
			}
		}

		// --- Placement check: skinned sample vertices must lie in the engine's bounds. For skinned
		// shapes this also decides how the stored bone indices are read: partition-local through the
		// partition's bone palette (how the game's vertex shader reads them), or global.
		const auto rootTranslate = a_actor.root->world.translate;
		const double origin[3] = { rootTranslate.x, rootTranslate.y, rootTranslate.z };
		std::vector<float> matrices;
		if (!ReadBones(*shape, origin, matrices)) {
			++stats_.skipBadData;
			logOther("bone transforms unreadable");
			return nullptr;
		}
		std::vector<std::uint32_t> sample;
		{
			std::vector<std::uint8_t> used(vertexCount, 0);
			for (const auto index : indices)
				used[index] = 1;
			std::vector<std::uint32_t> all;
			for (std::uint32_t v = 0; v < vertexCount; ++v)
				if (used[v])
					all.push_back(v);
			const std::size_t step = std::max<std::size_t>(1, all.size() / kPlacementSamples);
			for (std::size_t i = 0; i < all.size() && sample.size() < kPlacementSamples; i += step)
				sample.push_back(all[i]);
		}
		auto boundOk = [](const RE::NiBound& a_bound) {
			return std::isfinite(a_bound.radius) && a_bound.radius > 1.0f && a_bound.radius < 1.0e5f && std::isfinite(a_bound.center.x) &&
			       std::isfinite(a_bound.center.y) && std::isfinite(a_bound.center.z);
		};
		const RE::NiBound shapeBound = a_geometry->worldBound;
		const RE::NiBound rootBound = a_actor.root->worldBound;
		auto inside = [&](const RE::NiBound& a_bound, const RE::NiPoint3& a_p) {
			if (!boundOk(a_bound))
				return false;
			const double dx = a_p.x - (a_bound.center.x - origin[0]), dy = a_p.y - (a_bound.center.y - origin[1]), dz = a_p.z - (a_bound.center.z - origin[2]);
			const double limit = a_bound.radius * 1.5 + 64.0;
			return dx * dx + dy * dy + dz * dz <= limit * limit;
		};
		const std::uint32_t boneCount = static_cast<std::uint32_t>(shape->bones.size());
		// Mode 0: palette (partition-local), mode 1: global. Rigid shapes: one bone, mode 1.
		auto globalBone = [&](int a_mode, std::uint32_t a_vertex, std::uint8_t a_local) -> std::uint32_t {
			if (a_mode == 1)
				return a_local;
			const std::uint8_t p = vertexPartition[a_vertex];
			if (p == 0xFF || p >= palettes.size() || a_local >= palettes[p].size())
				return UINT32_MAX;
			return palettes[p][a_local];
		};
		auto evaluate = [&](int a_mode, std::uint32_t& o_outside) -> bool {
			o_outside = 0;
			for (const auto v : sample) {
				RE::NiPoint3 p{};
				for (int i = 0; i < 4; ++i) {
					const float w = influences[v].weights[i];
					if (w == 0.0f)
						continue;
					const std::uint32_t bone = globalBone(a_mode, v, influences[v].bones[i]);
					if (bone >= boneCount)
						return false;
					const RE::NiPoint3 q = Apply(matrices.data() + static_cast<std::size_t>(bone) * 12, positions.data() + static_cast<std::size_t>(v) * 3);
					p += q * w;
				}
				if (!inside(shapeBound, p) && !inside(rootBound, p))
					++o_outside;
			}
			return true;
		};
		int mode = -1;
		std::uint32_t outside[2] = { UINT32_MAX, UINT32_MAX };
		const bool checkable = boundOk(shapeBound) || boundOk(rootBound);
		for (const int candidate : { 0, 1 }) {
			if (!skin && candidate == 0)
				continue;
			if (!evaluate(candidate, outside[candidate]))
				continue;
			if (!checkable || outside[candidate] * 10 <= sample.size()) {
				mode = candidate;
				break;
			}
		}
		if (mode < 0) {
			++stats_.skipPlacement;
			if (loggedPlacement_ < kLogLimit) {
				++loggedPlacement_;
				logger::warn("[RayTracing] Characters: '{}' of {:08X} left to the shadow map: skinned vertices outside the engine's bounds "
							 "({} bones, {} partitions, {} vertices; outside of {} samples: palette {}, global {}; shape bound r {:.0f}, actor bound r {:.0f})",
					a_geometry->name.c_str() ? a_geometry->name.c_str() : "", a_actor.ref ? a_actor.ref->GetFormID() : 0u, boneCount, partitions.size(),
					vertexCount, sample.size(), outside[0] == UINT32_MAX ? std::string("bad index") : std::to_string(outside[0]),
					outside[1] == UINT32_MAX ? std::string("bad index") : std::to_string(outside[1]), shapeBound.radius, rootBound.radius);
			}
			return nullptr;
		}
		if (skin)
			++(mode == 0 ? stats_.paletteMode : stats_.globalMode);

		// --- The geometry for the backend (vertices of unused partitions are kept but never indexed).
		auto geometry = std::make_unique<RayTracingRT::SkinGeometry>();
		geometry->boneCount = boneCount;
		geometry->vertices.resize(vertexCount);
		for (std::uint32_t v = 0; v < vertexCount; ++v) {
			auto& out = geometry->vertices[v];
			std::copy_n(positions.data() + static_cast<std::size_t>(v) * 3, 3, out.position);
			out.bones = 0;
			for (int i = 0; i < 4; ++i) {
				float w = influences[v].weights[i];
				std::uint32_t bone = w != 0.0f ? globalBone(mode, v, influences[v].bones[i]) : 0u;
				if (bone >= boneCount) {
					// An unused vertex (no visible partition) or a stray index: anchored to bone 0.
					bone = 0;
					w = i == 0 ? 1.0f : 0.0f;
				}
				out.bones |= bone << (8 * i);
				out.weights[i] = w;
			}
		}
		// (53v) Smooth-Surface Ray Start: the vertex normals, skinned with the positions (SkinCharactersCS).
		{
			const std::uint32_t normalOffset = (flags & RE::BSGraphics::Vertex::VF_NORMAL) ? vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_NORMAL) : UINT32_MAX;
			geometry->normals = MakeVertexNormals(positions, indices, rawVertices ? bytes.data() : nullptr, stride, normalOffset, vertexCount);
		}
		geometry->indices = std::move(indices);

		// (48g) Capture Materials: every triangle corner's texcoord (the trace interpolates it at the hit) and the shape's material (its diffuse
		// texture: faces have their own per NPC). No face normal (the trace faces the ray: the skinned positions are not readable there).
		std::uint16_t shapeMaterial = RayTracingRT::kNoMaterial;
		// (53k) Keep Materials When Characters Refresh: a content-only re-capture (same signature: geometry, partition, vertex count) with the
		// same triangle count keeps the old shape's material (one more user) and takes over its attribute range in the backend (no texcoords
		// re-read, nothing allocated, uploaded or retired for them).
		const bool inherit = a_inherit && materials_ && a_backend.MaterialsEnabled() && a_inherit->material != RayTracingRT::kNoMaterial &&
		                     a_inherit->signature == a_signature && a_inherit->triangles == geometry->indices.size() / 3 &&
		                     a_inherit->handle != RayTracingRT::kInvalidSkin && a_backend.RetainMaterial(a_inherit->material);
		if (inherit) {
			shapeMaterial = a_inherit->material;
			geometry->inheritAttr = a_inherit->handle;
			++stats_.refreshKeptMaterial;
		} else if (materials_ && a_backend.MaterialsEnabled()) {
			const std::uint32_t uvOffset0 = vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
			RawAlpha rawMaterial{};
			if ((flags & RE::BSGraphics::Vertex::VF_UV) && uvOffset0 + 4 <= stride && rawVertices && lighting && ReadAlpha(lighting, rawMaterial)) {
				shapeMaterial = a_backend.AcquireMaterial(rawMaterial.texture, rawMaterial.view, rawMaterial.uv);
				if (shapeMaterial != RayTracingRT::kNoMaterial) {
					const std::size_t triangles = geometry->indices.size() / 3;
					geometry->attributes.resize(triangles * RayTracingRT::kAttributeWords);
					for (std::size_t t = 0; t < triangles; ++t) {
						std::uint32_t* out = geometry->attributes.data() + t * RayTracingRT::kAttributeWords;
						for (std::size_t c = 0; c < 3; ++c) {
							std::uint32_t uv;
							std::memcpy(&uv, bytes.data() + static_cast<std::size_t>(geometry->indices[t * 3 + c]) * stride + uvOffset0, sizeof(uv));
							out[c] = RayTracingRT::Attributes::SanitizeHalf2(uv);
						}
						out[3] = RayTracingRT::kNoMaterial;  // the instance table carries the shape's material; normal bits unused
					}
				}
			}
		}
		shape->material = shapeMaterial;  // (48g) released with the shape (ReleaseShape) or on the failures below

		// --- Alpha-tested parts: texcoords per triangle corner, texture and record.
		RayTracingRT::AlphaMaterial material{};
		RawAlpha rawAlpha{};
		bool vertexAlpha = false;
		if (alphaTested) {
			const auto test = static_cast<RE::NiAlphaProperty::TestFunction>((alphaProperty->alphaFlags >> 10) & 7);
			const std::uint32_t uvOffset = vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_TEXCOORD0);
			if ((test != RE::NiAlphaProperty::TestFunction::kGreater && test != RE::NiAlphaProperty::TestFunction::kGreaterEqual) ||
				!(flags & RE::BSGraphics::Vertex::VF_UV) || uvOffset + 4 > stride || !rawVertices || !ReadAlpha(lighting, rawAlpha)) {
				logAlpha((test != RE::NiAlphaProperty::TestFunction::kGreater && test != RE::NiAlphaProperty::TestFunction::kGreaterEqual) ?
				             std::format("alpha test function {} (only greater / greater-or-equal are traced): not traced", static_cast<int>(test)) :
				         !(flags & RE::BSGraphics::Vertex::VF_UV) || uvOffset + 4 > stride ? std::string("no texcoord set 0 in the vertex format: not traced") :
				         !rawVertices ? std::string("no CPU vertex copy: not traced") :
				                        std::string("diffuse texture / material alpha unreadable (ReadAlpha): not traced"));  // (53az)
				++stats_.skipAlphaFailed;
				if (shape->material != RayTracingRT::kNoMaterial)
					a_backend.ReleaseMaterial(shape->material);  // (48g)
				shape->material = RayTracingRT::kNoMaterial;
				return nullptr;
			}
			material.threshold = static_cast<float>(alphaProperty->alphaThreshold) / 255.0f;
			// (49h) "Hair: Ignore Faint Strands in RT": the trace keeps alpha >= threshold. kGreater means alpha > threshold: half a step
			// up keeps exactly that for 8-bit alpha (threshold 0 no longer turns a whole hair card solid). Hair cards keep only alpha
			// >= 0.5 (their fringe of faint strands is blended, not tested, in the picture: as a solid board it cast wide stripes).
			if (strictAlpha_) {
				if (test == RE::NiAlphaProperty::TestFunction::kGreater)
					material.threshold = (static_cast<float>(alphaProperty->alphaThreshold) + 0.5f) / 255.0f;
				if (hair)
					material.threshold = std::max(material.threshold, 0.5f);
			}
			material.alphaScale = rawAlpha.materialAlpha;
			std::copy_n(rawAlpha.uv, 4, material.uvTransform);
			// (53af) The own-hair caster rule: hair class (the same 53z classification as Diagnostics > Per Shape "class: hair") and the raster
			// alpha test as the picture draws it (stochastic own-hair alpha passes what the picture never draws).
			// (53az) kAlphaFlagCharacter: a character's record (the cut-out policies of 53az apply to characters only).
			material.flags = (shape->partClass == RayProbe::kPartHair ? RayTracingRT::kAlphaFlagHair : 0u) |
			                 RayTracingRT::kAlphaFlagCharacter |
			                 (test == RE::NiAlphaProperty::TestFunction::kGreater ? RayTracingRT::kAlphaFlagGreater : 0u) |
			                 (static_cast<std::uint32_t>(alphaProperty->alphaThreshold & 0xFF) << RayTracingRT::kAlphaFlagRasterShift);
			const std::uint32_t colorOffset = vertexDesc.GetAttributeOffset(RE::BSGraphics::Vertex::VA_COLOR);
			vertexAlpha = (flags & RE::BSGraphics::Vertex::VF_COLORS) && colorOffset + 4 <= stride && lighting->flags.any(F::kVertexColors) &&
			              lighting->flags.none(F::kTreeAnim, F::kLODObjects, F::kHDLODObjects);
			geometry->alphaUV.resize(geometry->indices.size() * 2);
			for (std::size_t k = 0; k < geometry->indices.size(); ++k) {
				const std::uint8_t* vertex = bytes.data() + static_cast<std::size_t>(geometry->indices[k]) * stride;
				std::uint32_t uv;
				std::memcpy(&uv, vertex + uvOffset, sizeof(uv));
				if ((uv & 0x7C00u) == 0x7C00u)
					uv &= 0xFFFF0000u;
				if ((uv & 0x7C000000u) == 0x7C000000u)
					uv &= 0x0000FFFFu;
				const float a = vertexAlpha ? static_cast<float>(vertex[colorOffset + 3]) / 255.0f : 1.0f;
				geometry->alphaUV[k * 2] = uv;
				geometry->alphaUV[k * 2 + 1] = std::bit_cast<std::uint32_t>(a);
			}
		}

		shape->vertices = vertexCount;
		shape->triangles = static_cast<std::uint32_t>(geometry->indices.size() / 3);  // (53k)
		// (53k) Update in Place: skinned shapes keep their rest vertices on the CPU (the refresh re-uploads them with new positions).
		geometry->keepRest = inPlace_ && refreshShapes_ && skin != nullptr;
		// (46m) Merge Character Parts (always, 47m): an opaque shape goes into its actor's merged BLAS; an alpha-tested one keeps
		// its own BLAS.
		shape->grouped = !alphaTested;
		geometry->grouped = shape->grouped;
		shape->handle = a_backend.CreateSkinShape(std::move(geometry));
		if (shape->handle == RayTracingRT::kInvalidSkin) {
			++stats_.skipBackend;
			if (shape->material != RayTracingRT::kNoMaterial)
				a_backend.ReleaseMaterial(shape->material);  // (48g)
			shape->material = RayTracingRT::kNoMaterial;
			return nullptr;
		}
		if (alphaTested) {
			shape->alpha = true;
			shape->texture = a_backend.AcquireAlphaTexture(rawAlpha.texture, rawAlpha.view);
			if (shape->texture != RayTracingRT::kInvalidAlphaTexture)
				shape->info = a_backend.CreateSkinAlphaInfo(shape->handle, shape->texture, material);
			if (shape->texture == RayTracingRT::kInvalidAlphaTexture || shape->info == RayTracingRT::kInvalidAlphaInfo) {
				logAlpha(shape->texture == RayTracingRT::kInvalidAlphaTexture ? "the alpha texture could not be acquired (format / size / slots): not traced" :
				                                                               "no cut-out record could be made (records full or no texcoords): not traced");  // (53az)
				++stats_.skipAlphaFailed;
				ReleaseShape(a_backend, *shape);
				return nullptr;
			}
		}
		shape->matrices = std::move(matrices);
		std::copy_n(origin, 3, shape->origin);
		return shape;
	}

	void Characters::Update(RayTracingRT::Backend& a_backend, const float a_rect[4], double a_budgetMs, std::uint32_t a_maxCaptures, const RE::NiPoint3* a_eye)
	{
		const std::int64_t start = Qpc();
		auto msSince = [](std::int64_t a_from) { return static_cast<float>(static_cast<double>(Qpc() - a_from) * QpcMs()); };
		stats_.candidatesMs = stats_.readsMs = stats_.captureMs = stats_.commitMs = stats_.filterMs = 0.0f;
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
		if (flushRequested_.exchange(false))
			ReleaseAll(a_backend);
		// The scene dropped the caster filter (its own flush): registrations are made again.
		if (const std::uint32_t epoch = RayTracingCasterFilter::Epoch(); epoch != filterEpoch_) {
			filterEpoch_ = epoch;
			for (auto* list : { &actors_, &retiring_ })
				for (auto& actor : *list)
					for (auto* shapes : { &actor->shapes, &actor->retiringShapes })
						for (auto& shape : *shapes)
							shape->registered = false;
		}
		if (!a_backend.SkinAvailable()) {
			if (!Empty())
				ReleaseAll(a_backend);
			return;
		}
		++frame_;

		// 1. The actors to trace: in the traced area, nearest first, at most kMaxActors.
		RE::NiPoint3 eye{};
		if (a_eye)
			eye = *a_eye;
		else if (auto* camera = RE::Main::WorldRootCamera())
			eye = camera->world.translate;
		auto& candidates = candidates_;
		candidates.clear();
		auto consider = [&](RE::Actor* a_actor) {
			if (!a_actor || !a_actor->Is3DLoaded() || a_actor->IsDisabled() || a_actor->IsDeleted() || !a_actor->Get3D(false))
				return;
			const auto position = a_actor->GetPosition();
			if (position.x < a_rect[0] || position.y < a_rect[1] || position.x > a_rect[2] || position.y > a_rect[3])
				return;
			const float d2 = eye.GetSquaredDistance(position);
			const bool tracked = std::any_of(actors_.begin(), actors_.end(), [&](const std::unique_ptr<Actor>& a_entry) { return a_entry->ref.get() == a_actor; });
			const float limit = tracked ? kLeaveDistance : kEnterDistance;
			if (!std::isfinite(d2) || d2 > limit * limit)
				return;
			// (50p) F4: a tracked actor ranks at kRankHysteresis x its distance (squared here). Off: the distance (50o).
			candidates.emplace_back(rankHysteresis_ && tracked ? d2 * (kRankHysteresis * kRankHysteresis) : d2, a_actor);
		};
		auto* player = RE::PlayerCharacter::GetSingleton();
		consider(player);
		if (auto* processLists = RE::ProcessLists::GetSingleton()) {
			for (auto& handle : processLists->highActorHandles) {
				auto actor = handle.get();
				if (actor && actor.get() && actor.get() != player)
					consider(actor.get());
			}
		}
		std::sort(candidates.begin(), candidates.end(), [](const auto& a_lhs, const auto& a_rhs) { return a_lhs.first < a_rhs.first; });
		stats_.inRange = static_cast<std::uint32_t>(candidates.size());
		ranked_.clear();
		if (candidates.size() > kMaxActors) {
			ranked_ = candidates;  // (50p) D2: who the cap cut
			candidates.resize(kMaxActors);
		}

		// 2. Actors that left (or got new 3D) retire: traced this frame with their last matrices.
		{
			std::size_t keep = 0;
			for (std::size_t a = 0; a < actors_.size(); ++a) {
				auto& actor = actors_[a];
				auto* ref = actor->ref.get();
				const bool wanted = std::any_of(candidates.begin(), candidates.end(), [&](const auto& a_candidate) { return a_candidate.second == ref; });
				const bool same3D = wanted && ref->Get3D(false) == actor->root.get();
				// (50p) D2: an actor cut by the 16-character cap while still within the leave distance, or one with a new 3D (a new entry: its
				// parts are captured and built again).
				if (!wanted && ref && events_.size() < 64) {
					const auto it = std::find_if(ranked_.begin(), ranked_.end(), [&](const auto& a_entry) { return a_entry.second == ref; });
					if (it != ranked_.end()) {
						const float d = std::sqrt(std::max(eye.GetSquaredDistance(ref->GetPosition()), 0.0f));
						events_.push_back(std::format("Character {} left the ray-traced scene: cut by the {}-character cap (rank {} of {} in range, {:.1f} m)",
							ActorName(ref), kMaxActors, (it - ranked_.begin()) + 1, ranked_.size(), d / 70.0f));
					}
				} else if (wanted && !same3D && events_.size() < 64) {
					events_.push_back(std::format("Character {} got new 3D: re-captured as a new entry (its ray-traced shapes are built again)", ActorName(ref)));
				}
				if (same3D) {
					if (keep != a)
						actors_[keep] = std::move(actor);
					++keep;
				} else {
					retiring_.push_back(std::move(actor));
				}
			}
			actors_.resize(keep);
		}
		for (const auto& [d2, actorPtr] : candidates) {
			if (std::any_of(actors_.begin(), actors_.end(), [&](const std::unique_ptr<Actor>& a_entry) { return a_entry->ref.get() == actorPtr; }))
				continue;
			auto entry = std::make_unique<Actor>();
			entry->ref = RE::NiPointer<RE::TESObjectREFR>(actorPtr);
			entry->root = RE::NiPointer<RE::NiAVObject>(actorPtr->Get3D(false));
			entry->player = actorPtr == player;
			if (++actorSerial_ == 0)
				++actorSerial_;  // (46m) never 0 (0 = no merged BLAS)
			entry->serial = actorSerial_;
			entry->scanUntil = frame_;  // a new entry: scanned in full now
			actors_.push_back(std::move(entry));
		}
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
		// (47q) The NPC rule: body only beyond the distance (hysteresis both ways); the player never.
		stats_.bodyOnlyActors = stats_.refitsSkipped = 0;
		for (auto& actor : actors_) {
			if (actor->player || !(bodyOnlyDistance_ > 0.0f)) {
				actor->bodyOnly = false;
				continue;
			}
			const float d = std::sqrt(eye.GetSquaredDistance(actor->ref->GetPosition()));
			if (!std::isfinite(d))
				continue;
			if (!actor->bodyOnly && d > bodyOnlyDistance_ + kBodyOnlyHysteresis)
				actor->bodyOnly = true;
			else if (actor->bodyOnly && d < bodyOnlyDistance_ - kBodyOnlyHysteresis)
				actor->bodyOnly = false;
			stats_.bodyOnlyActors += actor->bodyOnly ? 1 : 0;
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
				scan[a] = (actor.player || frame_ <= actor.scanUntil || (frame_ + actor.serial) % kRescanFrames == 0) ? 1 : 0;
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
			stats_.lanes = ReadPool::Get().Run(count, run, &job);  // (47m) always parallel (Run itself falls back to this thread)
			for (const auto& actor : actors_) {
				stats_.bonesRead += actor->bonesRead;
				stats_.rescans += actor->scanned ? 1 : 0;
			}
			stats_.readsMs = msSince(readsStart);
		}

		// 3b. Shapes: new ones captured (within the budget), changed / gone ones retire.
		const std::int64_t captureStart = Qpc();
		const std::int64_t deadline = start + static_cast<std::int64_t>(a_budgetMs / std::max(QpcMs(), 1e-9));
		std::uint32_t captures = 0;
		std::uint32_t refreshes = 0;  // (49m) Refresh Changed Character Shapes: at most one per frame
		for (auto& actor : actors_) {
			if (!actor->readOk)
				continue;  // its reads failed this frame: its shapes stay as they were
			const auto& found = actor->found;
			// Gone or changed shapes (in place: no allocation per frame).
			{
				std::size_t keep = 0;
				for (std::size_t s = 0; s < actor->shapes.size(); ++s) {
					auto& shape = actor->shapes[s];
					const auto it = std::find_if(found.begin(), found.end(), [&](const Found& a_found) { return a_found.geometry == shape->geometry.get(); });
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
					if (same && refreshShapes_ && it->content != 0) {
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
										std::copy_n(it->samples, kContentSamples * 3, shape->samples);
										shape->capturedFrame = frame_;  // the per-shape rate limit as for a re-capture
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
						actor->retiringShapes.push_back(std::move(shape));
					}
				}
				actor->shapes.resize(keep);
			}
			// New shapes.
			for (std::size_t fi = 0; fi < found.size(); ++fi) {
				const auto& entry = found[fi];
				if (std::any_of(actor->shapes.begin(), actor->shapes.end(), [&](const std::unique_ptr<Shape>& a_shape) { return a_shape->geometry.get() == entry.geometry; }))
					continue;
				if (actor->refused.contains(entry.signature))
					continue;
				// (53ac) Skin Overlay Layers: Not Traced -- decals are not ray-tracing geometry (UE5: deferred decals stay out of the RT scene); a layer
				// coincident with the body adds no occluder of its own, only candidates (7 RaceMenu layers x 4 crossings filled the 24-candidate
				// alpha budget of every own-body ray). Judged once per signature, like any refused shape.
				if (skipOverlays_) {
					std::string why;
					if (OverlayOf(found, fi, why)) {
						++stats_.skipOverlay;
						actor->refused.insert(entry.signature);
						logger::info("[RayTracing] Characters: '{}' of {} not traced: {}", entry.geometry->name.c_str() ? entry.geometry->name.c_str() : "",
							ActorName(actor->ref.get()), why);
						NoteSkipped(*actor, entry.geometry, why.c_str());
						continue;
					}
				}
				if (actor->shapes.size() >= kMaxShapesPerActor) {
					++stats_.skipShapeCap;
					actor->refused.insert(entry.signature);
					NoteSkipped(*actor, entry.geometry, "past the shape cap per actor");  // (53p)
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
				const Stats skipsBefore = stats_;  // (53p) which skip counter Capture raises: the per-shape list's reason
				auto shape = Capture(a_backend, *actor, entry.geometry, entry.signature, replaced && keepMaterials_ ? replaced : nullptr);
				if (shape) {
					// (49m) Refresh Changed Character Shapes: the vertex sample it was captured with ((53k) and its decoded positions).
					shape->content = refreshShapes_ ? ContentHash(entry.geometry, shape->samples, &shape->face) : 0;
					shape->parts = entry.parts;
					shape->capturedFrame = frame_;
					if (replaced && inPlace_ && shape->grouped && replaced->grouped)
						replaced->replacedBy = shape->handle;
					actor->shapes.push_back(std::move(shape));  // its matrices are this frame's (read at capture)
				}
				else {
					actor->refused.insert(entry.signature);  // judged once (a changed shape has a new signature)
					NoteSkipped(*actor, entry.geometry, SkipReason(skipsBefore, stats_));  // (53p)
				}
			}
			// A refused shape is judged again only when its geometry changes identity.
			if (actor->refused.size() > 1024)
				actor->refused.clear();
		}
		stats_.captureMs = msSince(captureStart);

		// 4. This frame's bone matrices (read in 3a); a bone that could not be read keeps the last ones.
		const std::int64_t commitStart = Qpc();
		stillReused_ = 0;
		culledActors_ = 0;
		for (auto& actor : actors_) {
			// (47u) Skip Updates That Cannot Affect the Image: an NPC outside the early region (its bounds now and those of the pose its
			// BLASes hold) for kCullAfterFrames Updates keeps that pose, moved with its root (as the 47q off frame), without skinning or
			// refits; RayTracing checks it against the frame's exact rays before the trace (CulledReachable) and redoes the frame's
			// characters without culling when it is reachable after all.
			bool cullActor = false;
			if (relevance_ && relevance_->Valid() && !actor->player && actor->readOk && actor->skinBoundValid) {
				double lo[2][3], hi[2][3];
				bool reachable = true;
				if (ActorBoxes(*actor, lo, hi))
					reachable = relevance_->Meets(lo[0], hi[0]) || relevance_->Meets(lo[1], hi[1]);
				actor->outsideFrames = reachable ? 0u : std::min(actor->outsideFrames + 1u, 1000000u);
				cullActor = actor->outsideFrames >= kCullAfterFrames;
			} else {
				actor->outsideFrames = 0;
			}
			actor->culled = false;
			// (47q) A body-only NPC on its off frame (every other frame, staggered by its serial): its merged body keeps last frame's skinned
			// pose (moved with the actor's root), no skinning, no refit. Explicit user exception (2026-10-20) for distant NPCs only.
			const bool offFrame = actor->bodyOnly && ((frame_ + actor->serial) & 1u) != 0u;
			bool skipped = false;
			for (auto& shape : actor->shapes) {
				shape->reuse = false;
				if (!shape->freshOk)
					continue;  // not read (captured this frame: read at capture; or a bad read: the last ones)
				shape->freshOk = false;
				// (53k) Update in Place: new rest positions not skinned yet -> skinned this frame (no culled / off-frame / still-pose reuse), so the
				// face in the BLAS is never the old one.
				if (a_backend.SkinRestStale(shape->handle)) {
					shape->matrices.swap(shape->fresh);
					std::copy_n(actor->origin, 3, shape->origin);
					continue;
				}
				if (cullActor && shape->drawable && !shape->matrices.empty() && shape->fresh.size() == shape->matrices.size() &&
					a_backend.IsSkinShapeReady(shape->handle)) {
					std::copy_n(actor->origin, 3, shape->origin);  // (47u) the pose it holds (its matrices stay), at the root
					shape->reuse = true;
					actor->culled = true;
					continue;
				}
				if (offFrame && shape->BodyPart() && shape->drawable && !shape->matrices.empty() && shape->fresh.size() == shape->matrices.size() &&
					a_backend.IsSkinShapeReady(shape->handle)) {
					std::copy_n(actor->origin, 3, shape->origin);
					shape->reuse = true;
					skipped = skipped || std::memcmp(shape->fresh.data(), shape->matrices.data(), shape->fresh.size() * sizeof(float)) != 0;
					continue;
				}
				// (45n) Still pose: bit-identical to the matrices of last frame's draw (drawable then, so
				// skinned with them or itself reused from identical ones): last frame's skinned BLAS is
				// exact. The matrices are relative to the origin, which still moves the instance.
				// (47p) "Ray tracing: ignore bone noise": within float noise of them (BonesWithinTolerance) counts as still too; the matrices kept are
				// then the ones last skinned (never the drifting fresh ones), so noise can not add up to a visible shift.
				const bool comparable = shape->drawable && !shape->matrices.empty() && shape->fresh.size() == shape->matrices.size() &&
				                        a_backend.IsSkinShapeReady(shape->handle);
				const bool still = comparable &&
				                   (std::memcmp(shape->fresh.data(), shape->matrices.data(), shape->fresh.size() * sizeof(float)) == 0 ||
									   (bonesTolerant_ && BonesWithinTolerance(shape->fresh, shape->matrices)));
				if (!still)
					shape->matrices.swap(shape->fresh);
				std::copy_n(actor->origin, 3, shape->origin);
				if (still) {
					shape->reuse = true;
					++stillReused_;
				}
			}
			stats_.refitsSkipped += skipped ? 1 : 0;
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
		stats_.actors = static_cast<std::uint32_t>(actors_.size());
		stats_.shapes = stats_.registered = stats_.skinnedShapes = stats_.rigidShapes = stats_.physicsShapes = stats_.alphaShapes = 0;
		stats_.vertices = 0;
		stats_.hairShapes = 0;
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
			const bool staleSkeleton = !(position.GetSquaredDistance(translate) <= kStaleDistance * kStaleDistance);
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
				if (stale || excluded) {
					if (shape->registered) {
						RayTracingCasterFilter::Remove(shape->geometry.get());
						shape->registered = false;
					} else {
						shape->drawable = false;
					}
				} else {
					if (!shape->registered && a_backend.IsSkinShapeReady(shape->handle) &&
						(!shape->alpha || a_backend.IsAlphaTextureReady(shape->texture))) {
						RayTracingCasterFilter::Add(shape->geometry.get(), false, true);  // (53w) a character shape (Characters in the Sun Shadow Map)
						shape->registered = true;
					}
					shape->drawable = !shape->alpha || a_backend.IsAlphaTextureReady(shape->texture);
				}
				++stats_.shapes;
				stats_.registered += shape->registered ? 1 : 0;
				++(shape->skin ? stats_.skinnedShapes : stats_.rigidShapes);
				stats_.physicsShapes += shape->physics ? 1 : 0;
				stats_.hairShapes += shape->hair ? 1 : 0;
				stats_.alphaShapes += shape->alpha ? 1 : 0;
				stats_.vertices += shape->vertices;
			}
		}
		stats_.filterMs = msSince(filterStart);
		stats_.lastMs = msSince(start);
		stats_.maxMs = std::max(stats_.maxMs, stats_.lastMs);
	}

	void Characters::CollectDraws(std::vector<RayTracingRT::SkinDraw>& o_draws, std::vector<float>& o_bones) const
	{
		const std::int64_t start = Qpc();
		o_draws.clear();
		o_bones.clear();
		owners_.clear();
		auto add = [&](const Shape& a_shape, const Actor& a_actor, bool a_npc, std::uint32_t a_owner) {
			if (a_shape.handle == RayTracingRT::kInvalidSkin || a_shape.matrices.empty() || a_shape.matrices.size() != a_shape.bones.size() * 12)
				return;
			if (!a_shape.drawable || (a_shape.alpha && a_shape.info == RayTracingRT::kInvalidAlphaInfo))
				return;
			RayTracingRT::SkinDraw draw;
			draw.shape = a_shape.handle;
			// (46m) Merged: every draw of the actor's merged BLAS has the actor's origin. A shape whose matrices are relative to
			// another one (a bone it could not read this frame, a retiring shape of a moving actor) is rebased (and skinned).
			const bool grouped = a_shape.grouped && a_actor.serial != 0;
			const bool rebase = grouped && (a_shape.origin[0] != a_actor.origin[0] || a_shape.origin[1] != a_actor.origin[1] || a_shape.origin[2] != a_actor.origin[2]);
			const double* origin = rebase ? a_actor.origin : a_shape.origin;
			draw.x = origin[0];
			draw.y = origin[1];
			draw.z = origin[2];
			draw.group = grouped ? a_actor.serial : 0u;
			draw.boneOffset = static_cast<std::uint32_t>(o_bones.size() / 12);
			draw.alphaInfo = a_shape.alpha ? a_shape.info : RayTracingRT::kInvalidAlphaInfo;
			draw.material = a_shape.material;  // (48g)
			draw.partClass = a_shape.partClass;  // (53z) the debug tools' class table
			draw.name = a_shape.geometry ? a_shape.geometry->name.c_str() : nullptr;
			draw.supersededBy = a_shape.replacedBy;  // (53k) a retiring shape's replacement (Update in Place); kInvalidSkin otherwise
			draw.npc = a_npc;
			draw.owner = a_owner;
			draw.reuse = a_shape.reuse && !rebase;  // (45l) last frame's BLAS: no bones uploaded
			if (!draw.reuse) {
				const std::size_t at = o_bones.size();
				o_bones.insert(o_bones.end(), a_shape.matrices.begin(), a_shape.matrices.end());
				if (rebase) {
					const float delta[3] = { static_cast<float>(a_shape.origin[0] - a_actor.origin[0]), static_cast<float>(a_shape.origin[1] - a_actor.origin[1]),
						static_cast<float>(a_shape.origin[2] - a_actor.origin[2]) };
					for (std::size_t b = at; b < o_bones.size(); b += 12) {
						o_bones[b + 3] += delta[0];
						o_bones[b + 7] += delta[1];
						o_bones[b + 11] += delta[2];
					}
				}
			}
			o_draws.push_back(draw);
		};
		for (const auto* list : { &actors_, &retiring_ }) {
			for (const auto& actor : *list) {
				// (46e) One key per reference (an actor with a new 3D may also be retiring with its old one).
				const void* ref = actor->ref.get();
				std::uint32_t owner = 0;
				if (ref) {
					for (const auto& [known, key] : owners_)
						if (known == ref)
							owner = key;
					if (owner == 0) {
						owner = static_cast<std::uint32_t>(owners_.size()) + 1;
						owners_.emplace_back(ref, owner);
					}
				}
				for (const auto* shapes : { &actor->shapes, &actor->retiringShapes })
					for (const auto& shape : *shapes)
						add(*shape, *actor, !actor->player, owner);
			}
		}
		std::sort(owners_.begin(), owners_.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
		collectMs_ = static_cast<float>(static_cast<double>(Qpc() - start) * QpcMs());
	}
}

namespace RayTracingCharacters
{
	bool Characters::ActorBoxes(const Actor& a_actor, double o_lo[2][3], double o_hi[2][3])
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
			if (!ActorBoxes(*actor, lo, hi) || a_exact.Meets(lo[0], hi[0]) || a_exact.Meets(lo[1], hi[1]))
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
		for (const auto* list : { &actors_, &retiring_ }) {
			for (const auto& actor : *list) {
				if (!actor || !actor->root)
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
		}
		if (haveOthers) {
			o_others[0] = static_cast<float>(oc[0] - a_camera[0]);
			o_others[1] = static_cast<float>(oc[1] - a_camera[1]);
			o_others[2] = static_cast<float>(oc[2] - a_camera[2]);
			o_others[3] = static_cast<float>(orad);
		}
	}
}
