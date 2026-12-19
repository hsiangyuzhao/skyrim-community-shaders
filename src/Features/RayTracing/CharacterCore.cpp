#include "CharacterCore.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <unordered_map>

// (S1.1a) The bodies below are moved from Characters.cpp (Capture from its vertex data on, MakeVertexNormals, OctEncode, ReadBoneMatrices, Apply,
// CollectDraws' add) with their engine reads replaced by the facts the callers pass. Statement order and arithmetic are kept.
namespace RayTracingCharacterCore
{
	namespace V = RayTracingSceneCore::Vertex;
	namespace SF = RayTracingSceneCore::ShaderFlag;

	namespace
	{
		constexpr std::uint32_t kPlacementSamples = 64;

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

		/// A 3x4 bone matrix applied to a point (Characters.cpp Apply).
		void Apply(const float* a_m, const float a_p[3], float o_q[3])
		{
			o_q[0] = a_m[0] * a_p[0] + a_m[1] * a_p[1] + a_m[2] * a_p[2] + a_m[3];
			o_q[1] = a_m[4] * a_p[0] + a_m[5] * a_p[1] + a_m[6] * a_p[2] + a_m[7];
			o_q[2] = a_m[8] * a_p[0] + a_m[9] * a_p[1] + a_m[10] * a_p[2] + a_m[11];
		}
	}

	std::vector<std::uint32_t> MakeVertexNormals(const std::vector<float>& a_positions, const std::vector<std::uint32_t>& a_indices, const std::uint8_t* a_bytes, std::uint32_t a_stride,
		std::uint32_t a_normalOffset, std::uint32_t a_vertexCount)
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

	bool BoneMatrices(const BoneFacts* a_bones, std::size_t a_count, const double a_origin[3], float* o_out)
	{
		for (std::size_t i = 0; i < a_count; ++i) {
			if (!a_bones[i].present)
				return false;
			const Xform& w = a_bones[i].world;
			const Xform& s = a_bones[i].skinToBone;
			const float scale = w.scale * s.scale;
			const float wt[3] = { w.translate[0], w.translate[1], w.translate[2] };
			float* out = o_out + i * 12;
			for (int r = 0; r < 3; ++r) {
				const float w0 = w.rotate[r][0], w1 = w.rotate[r][1], w2 = w.rotate[r][2];
				for (int c = 0; c < 3; ++c)
					out[r * 4 + c] = (w0 * s.rotate[0][c] + w1 * s.rotate[1][c] + w2 * s.rotate[2][c]) * scale;
				const float t = wt[r] + (w0 * s.translate[0] + w1 * s.translate[1] + w2 * s.translate[2]) * w.scale;
				out[r * 4 + 3] = static_cast<float>(static_cast<double>(t) - a_origin[r]);
			}
			for (int k = 0; k < 12; ++k)
				if (!(std::fabs(out[k]) <= 1.0e6f))  // also NaN
					return false;
		}
		return true;
	}

	SkinResult CaptureSkin(RayTracingRT::Backend& a_backend, const SkinFacts& a_facts, const SkinConfig& a_config, const InheritFacts& a_inherit, std::uint64_t a_signature,
		const RayTracingShapeClass::ShapeRecord& a_record, SkinStats a_stats, const SkinLog& a_log, SkinOut& o_out)
	{
		const SkinFacts& f = a_facts;
		auto logOther = [&](const char* a_what) {
			if (a_log.other)
				a_log.other(a_what);
		};
		auto logAlpha = [&](const std::string& a_reason) {
			if (a_log.alpha)
				a_log.alpha(a_reason);
		};
		constexpr std::uint32_t kMaxPartitions = 64;
		o_out = SkinOut{};

		// --- Vertex data: the skin partition's (skinned) or the shape's own CPU copy (rigid).
		const bool skin = f.skinned;
		const bool dynamic = f.dynamic;
		std::uint32_t vertexCount = 0;
		if (skin) {
			if (!f.refsRead || f.partitionCount == 0 || f.partitionCount > kMaxPartitions) {
				++a_stats.skipNoCpuData;
				logOther("no skin data / partitions");
				return SkinResult::Skipped;
			}
			if (f.boneCount == 0 || f.boneCount > 256) {
				++a_stats.skipBadData;
				logOther("bone count out of range");
				return SkinResult::Skipped;
			}
			if (!f.partitionsRead) {
				++a_stats.skipNoCpuData;
				logOther("skin partitions unreadable");
				return SkinResult::Skipped;
			}
			if (!f.buffer0Read) {
				++a_stats.skipNoCpuData;
				return SkinResult::Skipped;
			}
			vertexCount = f.vertexCount;
		} else {
			if (dynamic || !f.hasRendererData) {
				++a_stats.skipGeometryType;
				return SkinResult::Skipped;
			}
			vertexCount = f.vertexCount;
		}
		if (vertexCount == 0 || vertexCount > 65535) {
			++a_stats.skipBadData;
			logOther("vertex count out of range");
			return SkinResult::Skipped;
		}

		const std::uint64_t descBits = f.vertexDesc;
		const std::uint32_t stride = V::Stride(descBits);
		const auto flags = V::Flags(descBits);
		const bool rawVertices = f.hasRawVertices;
		if (stride == 0 || (!rawVertices && !dynamic)) {
			++a_stats.skipNoCpuData;
			logOther("no CPU vertex copy");
			return SkinResult::Skipped;
		}
		if (rawVertices && !f.vertexCopyRead) {
			++a_stats.skipBadData;
			logOther("vertex copy unreadable");
			return SkinResult::Skipped;
		}
		static const std::vector<std::uint8_t> kNoBytes;
		const std::vector<std::uint8_t>& bytes = rawVertices ? f.bytes : kNoBytes;
		// Next attribute offset after a given one: the size of that attribute's block.
		auto blockSize = [&](std::uint32_t a_attribute) {
			const std::uint32_t offset = V::Offset(descBits, a_attribute);
			std::uint32_t next = stride;
			for (std::uint32_t attribute = 0; attribute < V::kCount; ++attribute) {
				if (!(flags & (1u << attribute)))
					continue;
				const std::uint32_t o = V::Offset(descBits, attribute);
				if (o > offset && o < next)
					next = o;
			}
			return next > offset ? next - offset : 0u;
		};

		// Positions: the morphed ones of a BSDynamicTriShape (face), else from the vertex data.
		std::vector<float> positions(static_cast<std::size_t>(vertexCount) * 3);
		bool havePositions = false;
		if (dynamic && f.morphedRead) {
			for (std::uint32_t v = 0; v < vertexCount; ++v)
				std::copy_n(f.morphed.data() + v * 4, 3, positions.data() + v * 3);
			havePositions = true;
			++a_stats.dynamicShapes;
		}
		if (!havePositions) {
			if (!(flags & V::VF_VERTEX) || !rawVertices) {
				++a_stats.skipNoCpuData;
				logOther("no vertex positions");
				return SkinResult::Skipped;
			}
			const std::uint32_t offset = V::Offset(descBits, V::kPosition);
			const bool full = blockSize(V::kPosition) >= 12;
			if (offset + (full ? 12u : 6u) > stride) {
				++a_stats.skipBadData;
				logOther("unknown vertex layout");
				return SkinResult::Skipped;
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
				++a_stats.skipBadData;
				logOther("non-finite vertex positions");
				return SkinResult::Skipped;
			}
		}

		// --- Indices (visible partitions only) and the partition of every vertex (palette mode).
		std::vector<std::uint32_t> indices;
		std::vector<std::uint8_t> vertexPartition(vertexCount, 0xFF);
		std::vector<std::vector<std::uint16_t>> palettes;
		if (skin) {
			palettes.resize(f.partitions.size());
			for (std::size_t p = 0; p < f.partitions.size(); ++p) {
				const auto& partition = f.partitions[p];
				palettes[p] = partition.palette;
				if (!partition.visible || partition.triangles == 0 || !partition.hasBuffer)
					continue;
				if (!partition.bufferRead) {
					++a_stats.skipNoCpuData;
					logOther("no CPU index copy");
					return SkinResult::Skipped;
				}
				if (!partition.indicesRead) {
					++a_stats.skipBadData;
					return SkinResult::Skipped;
				}
				for (const auto index : partition.indices) {
					if (index >= vertexCount) {
						++a_stats.skipBadData;
						logOther("index out of range");
						return SkinResult::Skipped;
					}
					indices.push_back(index);
					if (vertexPartition[index] == 0xFF)
						vertexPartition[index] = static_cast<std::uint8_t>(p);
				}
			}
		} else {
			if (f.rigidTriangles == 0 || !f.rigidHasIndexData) {
				++a_stats.skipNoCpuData;
				return SkinResult::Skipped;
			}
			if (!f.rigidIndicesRead) {
				++a_stats.skipBadData;
				return SkinResult::Skipped;
			}
			for (const auto index : f.rigidIndices) {
				if (index >= vertexCount) {
					++a_stats.skipBadData;
					logOther("index out of range");
					return SkinResult::Skipped;
				}
				indices.push_back(index);
			}
		}
		if (indices.empty() || indices.size() / 3 > 131072) {
			++a_stats.skipBadData;
			return SkinResult::Skipped;
		}

		// --- Bones: the skin's list (world * skin-to-bone) or the shape itself (rigid).
		if (skin) {
			if (!f.boneListRead) {
				++a_stats.skipBadData;
				logOther("bone list unreadable");
				return SkinResult::Skipped;
			}
			for (const auto& bone : f.bones) {
				if (!bone.present) {
					++a_stats.skipBadData;
					logOther("a bone is missing");
					return SkinResult::Skipped;
				}
			}
		}

		// --- Weights and bone indices (as stored; which bones they name: below).
		struct Influence
		{
			std::uint8_t bones[4];
			float weights[4];
		};
		std::vector<Influence> influences(vertexCount);
		if (skin) {
			if (!(flags & V::VF_SKINNED) || !rawVertices) {
				++a_stats.skipBadData;
				logOther("skinned shape without skinning data");
				return SkinResult::Skipped;
			}
			const std::uint32_t offset = V::Offset(descBits, V::kSkinning);
			if (offset + 12 > stride) {
				++a_stats.skipBadData;
				logOther("unknown skinning layout");
				return SkinResult::Skipped;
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

		// --- Placement check: skinned sample vertices must lie in the engine's bounds (a safety check; a shape that fails it is left out, with a
		// log line). (54j) The stored bone indices are skin-wide (SkinConfig::skinWideBones); with the old rule this check also chose between that and
		// the partition's bone list.
		const double* origin = f.origin;
		std::vector<float> matrices;
		if (f.bones.empty() || (matrices.resize(f.bones.size() * 12), !BoneMatrices(f.bones.data(), f.bones.size(), origin, matrices.data()))) {
			++a_stats.skipBadData;
			logOther("bone transforms unreadable");
			return SkinResult::Skipped;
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
		auto boundOk = [](const Sphere& a_bound) {
			return std::isfinite(a_bound.radius) && a_bound.radius > 1.0f && a_bound.radius < 1.0e5f && std::isfinite(a_bound.center[0]) &&
			       std::isfinite(a_bound.center[1]) && std::isfinite(a_bound.center[2]);
		};
		const Sphere shapeBound = f.shapeBound;
		const Sphere rootBound = f.rootBound;
		auto inside = [&](const Sphere& a_bound, const float a_p[3]) {
			if (!boundOk(a_bound))
				return false;
			const double dx = a_p[0] - (a_bound.center[0] - origin[0]), dy = a_p[1] - (a_bound.center[1] - origin[1]), dz = a_p[2] - (a_bound.center[2] - origin[2]);
			const double limit = a_bound.radius * 1.5 + 64.0;
			return dx * dx + dy * dy + dz * dz <= limit * limit;
		};
		const std::uint32_t boneCount = static_cast<std::uint32_t>(f.bones.size());
		// Mode 0: through the partition's bone list, mode 1: skin-wide, as stored (the game's rule, 54j). Rigid shapes: one bone, mode 1.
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
				float p[3] = { 0.0f, 0.0f, 0.0f };
				for (int i = 0; i < 4; ++i) {
					const float w = influences[v].weights[i];
					if (w == 0.0f)
						continue;
					const std::uint32_t bone = globalBone(a_mode, v, influences[v].bones[i]);
					if (bone >= boneCount)
						return false;
					float q[3];
					Apply(matrices.data() + static_cast<std::size_t>(bone) * 12, positions.data() + static_cast<std::size_t>(v) * 3, q);
					// NiPoint3 += NiPoint3 * float (CommonLib), component by component.
					const float qw[3] = { q[0] * w, q[1] * w, q[2] * w };
					p[0] += qw[0];
					p[1] += qw[1];
					p[2] += qw[2];
				}
				if (!inside(shapeBound, p) && !inside(rootBound, p))
					++o_outside;
			}
			return true;
		};
		std::uint32_t outside[2] = { UINT32_MAX, UINT32_MAX };
		const bool checkable = boundOk(shapeBound) || boundOk(rootBound);
		auto placed = [&](int a_mode) { return evaluate(a_mode, outside[a_mode]) && (!checkable || outside[a_mode] * 10 <= sample.size()); };
		// The rule before 54j: the partition's bone list when its pose fits the (loose) bounds, else skin-wide.
		const int oldMode = skin && placed(0) ? 0 : placed(1) ? 1 : -1;
		int mode = oldMode;
		if (a_config.skinWideBones && oldMode == 0)
			mode = placed(1) ? 1 : -1;
		// (54j) What the two rules read differently here, whichever is in use: the drawn vertices with another bone on a non-zero weight.
		if (oldMode == 0) {
			for (std::uint32_t v = 0; v < vertexCount; ++v) {
				if (vertexPartition[v] == 0xFF)
					continue;
				for (int i = 0; i < 4; ++i) {
					if (influences[v].weights[i] != 0.0f && globalBone(0, v, influences[v].bones[i]) != influences[v].bones[i]) {
						++o_out.remappedVertices;
						break;
					}
				}
			}
		}
		if (mode < 0) {
			++a_stats.skipPlacement;
			if (a_log.placement) {
				PlacementFailure failure;
				failure.bones = boneCount;
				failure.partitions = static_cast<std::uint32_t>(f.partitions.size());
				failure.vertices = vertexCount;
				failure.samples = static_cast<std::uint32_t>(sample.size());
				failure.outside[0] = outside[0];
				failure.outside[1] = outside[1];
				failure.shapeRadius = shapeBound.radius;
				failure.rootRadius = rootBound.radius;
				a_log.placement(failure);
			}
			return SkinResult::Skipped;
		}
		if (skin)
			++(mode == 0 ? a_stats.paletteMode : a_stats.globalMode);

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
				// (54j) A vertex of no drawn partition is never traced: it keeps the old rule's anchor, so the two rules differ only where a drawn vertex does.
				if (oldMode == 0 && vertexPartition[v] == 0xFF && w != 0.0f)
					bone = UINT32_MAX;
				if (bone >= boneCount) {
					// An unused vertex (no visible partition) or a stray index: anchored to bone 0.
					bone = 0;
					w = i == 0 ? 1.0f : 0.0f;
				}
				out.bones |= bone << (8 * i);
				out.weights[i] = w;
			}
		}
		// (R2) A hand part: the drawn vertices' weight on hand and finger bones.
		if (skin) {
			double onHand = 0.0, all = 0.0;
			for (std::uint32_t v = 0; v < vertexCount; ++v) {
				if (vertexPartition[v] == 0xFF)
					continue;
				for (int i = 0; i < 4; ++i) {
					const float w = geometry->vertices[v].weights[i];
					all += w;
					onHand += f.bones[(geometry->vertices[v].bones >> (8 * i)) & 0xFFu].hand ? w : 0.0f;
				}
			}
			o_out.hand = onHand > 0.5 * all;
		}
		// (53v) Smooth-Surface Ray Start: the vertex normals, skinned with the positions (SkinCharactersCS).
		{
			const std::uint32_t normalOffset = (flags & V::VF_NORMAL) ? V::Offset(descBits, V::kNormal) : UINT32_MAX;
			geometry->normals = MakeVertexNormals(positions, indices, rawVertices ? bytes.data() : nullptr, stride, normalOffset, vertexCount);
			if (f.heldNormals.size() == vertexCount)
				geometry->normals = f.heldNormals;
		}
		geometry->indices = std::move(indices);

		// (48g) Capture Materials: every triangle corner's texcoord (the trace interpolates it at the hit) and the shape's material (its diffuse
		// texture: faces have their own per NPC). No face normal (the trace faces the ray: the skinned positions are not readable there).
		std::uint16_t shapeMaterial = RayTracingRT::kNoMaterial;
		// (S1.2 review S3 / S4) The row of the record's kind (Character) decides (SceneCore.h kMaterialPolicies): Capture Materials and
		// MaterialsEnabled, then (53k) Keep Materials When Characters Refresh -- a content-only re-capture (same signature: geometry, partition,
		// vertex count) with the same triangle count keeps the old shape's material (one more user) and takes over its attribute range in the
		// backend (no texcoords re-read, nothing allocated, uploaded or retired for them) -- else the acquire: no emission, no pad, no weighted copy.
		const RayTracingSceneCore::MaterialSwitches switches{ a_config.materials, false, false };
		const std::uint32_t uvOffset0 = V::Offset(descBits, V::kTexcoord0);
		RayTracingSceneCore::MaterialRequest request;
		request.readable = (flags & V::VF_UV) && uvOffset0 + 4 <= stride && rawVertices && f.hasLighting && f.alphaRead;
		request.texture = f.texture;
		request.view = f.view;
		std::copy_n(f.uv, 4, request.uv);
		request.retainMaterial = a_inherit.material;
		request.retainUsable = a_inherit.present && a_inherit.material != RayTracingRT::kNoMaterial && a_inherit.signature == a_signature &&
		                       a_inherit.triangles == geometry->indices.size() / 3 && a_inherit.handle != RayTracingRT::kInvalidSkin;
		const RayTracingSceneCore::MaterialResult acquired = RayTracingSceneCore::AcquireMaterial(a_backend, switches, a_record, request);
		shapeMaterial = acquired.material;
		if (acquired.retained) {
			geometry->inheritAttr = a_inherit.handle;
			++a_stats.refreshKeptMaterial;
		} else if (shapeMaterial != RayTracingRT::kNoMaterial) {
			const std::size_t triangles = geometry->indices.size() / 3;
			geometry->attributes.resize(triangles * RayTracingRT::kAttributeWords);
			for (std::size_t t = 0; t < triangles; ++t) {
				std::uint32_t* out = geometry->attributes.data() + t * RayTracingRT::kAttributeWords;
				for (std::size_t c = 0; c < 3; ++c) {
					std::uint32_t uv32;
					std::memcpy(&uv32, bytes.data() + static_cast<std::size_t>(geometry->indices[t * 3 + c]) * stride + uvOffset0, sizeof(uv32));
					out[c] = RayTracingRT::Attributes::SanitizeHalf2(uv32);
				}
				out[3] = RayTracingRT::kNoMaterial;  // the instance table carries the shape's material; normal bits unused
			}
		}
		o_out.material = shapeMaterial;  // (48g) released with the shape or on the failures below

		// --- Alpha-tested parts: texcoords per triangle corner, texture and record.
		RayTracingRT::AlphaMaterial material{};
		bool vertexAlpha = false;
		const bool alphaTested = f.alphaTested;
		if (alphaTested) {
			const auto test = RayTracingSceneCore::AlphaTestFunction(f.alphaFlags);
			const bool greaterTest = test == RayTracingSceneCore::kTestGreater || test == RayTracingSceneCore::kTestGreaterEqual;
			const std::uint32_t uvOffset = V::Offset(descBits, V::kTexcoord0);
			if (!greaterTest || !(flags & V::VF_UV) || uvOffset + 4 > stride || !rawVertices || !f.alphaRead) {
				logAlpha(!greaterTest ? std::format("alpha test function {} (only greater / greater-or-equal are traced): not traced", test) :
				         !(flags & V::VF_UV) || uvOffset + 4 > stride ? std::string("no texcoord set 0 in the vertex format: not traced") :
				         !rawVertices                                  ? std::string("no CPU vertex copy: not traced") :
				                                                         std::string("diffuse texture / material alpha unreadable (ReadAlpha): not traced"));  // (53az)
				++a_stats.skipAlphaFailed;
				if (o_out.material != RayTracingRT::kNoMaterial)
					a_backend.ReleaseMaterial(o_out.material);  // (48g)
				o_out.material = RayTracingRT::kNoMaterial;
				return SkinResult::Skipped;
			}
			material.threshold = static_cast<float>(f.alphaThreshold) / 255.0f;
			// (49h) "Hair: Ignore Faint Strands in RT": the trace keeps alpha >= threshold. kGreater means alpha > threshold: half a step
			// up keeps exactly that for 8-bit alpha (threshold 0 no longer turns a whole hair card solid). Hair cards keep only alpha
			// >= 0.5 (their fringe of faint strands is blended, not tested, in the picture: as a solid board it cast wide stripes).
			if (a_config.strictAlpha) {
				if (test == RayTracingSceneCore::kTestGreater)
					material.threshold = (static_cast<float>(f.alphaThreshold) + 0.5f) / 255.0f;
				if (f.hair)
					material.threshold = std::max(material.threshold, 0.5f);
			}
			material.alphaScale = f.materialAlpha;
			std::copy_n(f.uv, 4, material.uvTransform);
			// (53af) The own-hair caster rule: hair class (the same 53z classification as Diagnostics > Per Shape "class: hair") and the raster
			// alpha test as the picture draws it (stochastic own-hair alpha passes what the picture never draws).
			// (53az) kAlphaFlagCharacter: a character's record (the cut-out policies of 53az apply to characters only).
			constexpr std::uint8_t kPartHair = 3;  // RayProbe::kPartHair
			material.flags = (f.partClass == kPartHair ? RayTracingRT::kAlphaFlagHair : 0u) | RayTracingRT::kAlphaFlagCharacter |
			                 (test == RayTracingSceneCore::kTestGreater ? RayTracingRT::kAlphaFlagGreater : 0u) |
			                 (static_cast<std::uint32_t>(f.alphaThreshold & 0xFF) << RayTracingRT::kAlphaFlagRasterShift) |
			                 // (R3 / R4) the mode the material composes (NiAlphaProperty bit 0: blending on): the Backend's input, uploaded only with the family on
			                 (((f.alphaFlags & 1u) != 0u ? RayTracingRT::kAlphaModeTestBlend : RayTracingRT::kAlphaModeTest) << RayTracingRT::kAlphaModeShift);
			const std::uint32_t colorOffset = V::Offset(descBits, V::kColor);
			vertexAlpha = (flags & V::VF_COLORS) && colorOffset + 4 <= stride && (f.shaderFlags & SF::kVertexColors) &&
			              !(f.shaderFlags & (SF::kTreeAnim | SF::kLODObjects | SF::kHDLODObjects));
			RayTracingSceneCore::AlphaCorners(bytes.data(), stride, uvOffset, colorOffset, vertexAlpha, geometry->indices, geometry->alphaUV);
		}

		o_out.vertices = vertexCount;
		o_out.triangles = static_cast<std::uint32_t>(geometry->indices.size() / 3);  // (53k)
		// (53k) Update in Place: skinned shapes keep their rest vertices on the CPU (the refresh re-uploads them with new positions).
		geometry->keepRest = a_config.keepRest && skin;
		// (46m) Merge Character Parts (always, 47m): an opaque shape goes into its actor's merged BLAS; an alpha-tested one keeps
		// its own BLAS.
		o_out.grouped = !alphaTested;
		geometry->grouped = o_out.grouped;
		// (54n E) Smooth Coarse Heads in RT: a head / face part asks for the Phong 1->4 copy (the Backend decides by its median edge).
		geometry->tessRequest = a_config.tessHeads && !alphaTested && f.partClass == 2 ?  // RayProbe::kPartHead
			(a_config.faceNormals ? RayTracingRT::SkinGeometry::kTessRequestFresh : RayTracingRT::SkinGeometry::kTessRequestPhong) : std::uint8_t{ 0 };  // (54o E2)
		// (54o E2b) Characters: Face Normals Follow Expressions: a face part (its morphed positions read: what Sync Faces Every Frame follows),
		// opaque and skinned, asks for its normals to be rebuilt from its positions (the Backend, at creation and on every rest update).
		geometry->faceNormals = a_config.faceNormals && skin && dynamic && f.morphedRead && !alphaTested;
		// (S1.1b) The twin samples of a cut-out: the same vertices as the Backend's per-frame rule (DetectHairTwins), recorded at capture.
		if (alphaTested && !geometry->vertices.empty()) {
			const std::size_t count = geometry->vertices.size();
			for (std::uint32_t i = 0; i < RayTracingRT::kHairTwinSamples; ++i) {
				const std::size_t v = (static_cast<std::size_t>(i) * 2 + 1) * count / (RayTracingRT::kHairTwinSamples * 2);
				std::copy_n(geometry->vertices[v].position, 3, o_out.twinSamples + i * 3);
			}
			o_out.twinSamplesOk = true;
		}
		o_out.handle = a_backend.CreateSkinShape(std::move(geometry));
		if (o_out.handle == RayTracingRT::kInvalidSkin) {
			++a_stats.skipBackend;
			if (o_out.material != RayTracingRT::kNoMaterial)
				a_backend.ReleaseMaterial(o_out.material);  // (48g)
			o_out.material = RayTracingRT::kNoMaterial;
			return SkinResult::Skipped;
		}
		if (alphaTested) {
			o_out.alpha = true;
			o_out.texture = a_backend.AcquireAlphaTexture(f.texture, f.view);
			if (o_out.texture != RayTracingRT::kInvalidAlphaTexture)
				o_out.info = a_backend.CreateSkinAlphaInfo(o_out.handle, o_out.texture, material);
			if (o_out.texture == RayTracingRT::kInvalidAlphaTexture || o_out.info == RayTracingRT::kInvalidAlphaInfo) {
				logAlpha(o_out.texture == RayTracingRT::kInvalidAlphaTexture ? "the alpha texture could not be acquired (format / size / slots): not traced" :
				                                                               "no cut-out record could be made (records full or no texcoords): not traced");  // (53az)
				++a_stats.skipAlphaFailed;
				return SkinResult::AlphaRecordFailed;
			}
		}
		o_out.matrices = std::move(matrices);
		std::copy_n(origin, 3, o_out.origin);
		return SkinResult::Captured;
	}

	void AddDraw(const DrawShape& a_shape, const DrawActor& a_actor, bool a_npc, std::uint32_t a_owner, std::vector<RayTracingRT::SkinDraw>& o_draws, std::vector<float>& o_bones)
	{
		if (a_shape.handle == RayTracingRT::kInvalidSkin || !a_shape.matrices || a_shape.matrices->empty() || a_shape.matrices->size() != a_shape.boneCount * 12)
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
		draw.material = a_shape.material;    // (48g)
		draw.partClass = a_shape.partClass;  // (53z) the debug tools' class table
		draw.name = a_shape.name;
		draw.supersededBy = a_shape.replacedBy;  // (53k) a retiring shape's replacement (Update in Place); kInvalidSkin otherwise
		draw.npc = a_npc;
		draw.owner = a_owner;
		if (a_shape.carried) {  // (R2)
			draw.owner ^= kCarriedKey;
			draw.group |= grouped ? kCarriedGroup : 0u;
		}
		draw.reuse = a_shape.reuse && !rebase;  // (45l) last frame's BLAS: no bones uploaded
		if (!draw.reuse) {
			const std::size_t at = o_bones.size();
			o_bones.insert(o_bones.end(), a_shape.matrices->begin(), a_shape.matrices->end());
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
	}
}
