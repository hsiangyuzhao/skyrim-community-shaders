#include "SceneCore.h"
#include "ShapeClassify.h"
#include "WorldSurfaceLayout.h"

#include <DirectXPackedVector.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstring>

// (S1.1a) The bodies below are moved from Scene.cpp (ReadMesh, PlaceVertices, AddVertexColors, GetAlphaSource, CaptureAlphaShape, CaptureObjectRef,
// AppendShape, FlushStaged, CloseChunk, MortonKey, ReadTerrainQuad, AcquireWind, AppendShapeInstance, AcquireShapeMaterial) with their engine
// reads replaced by the facts the callers pass. Statement order and arithmetic are kept.
namespace RayTracingSceneCore
{
	MeshSkip MeshLayout(std::uint64_t a_desc, RawMesh& o_mesh)
	{
		const std::uint32_t stride = Vertex::Stride(a_desc);
		const auto flags = Vertex::Flags(a_desc);
		if (!(flags & Vertex::VF_VERTEX) || stride == 0)
			return MeshSkip::BadData;
		// Size of the position block = distance to the next attribute: 16 bytes (float3 + w) for
		// full-precision meshes, 8 (half3 + w) otherwise.
		const std::uint32_t positionOffset = Vertex::Offset(a_desc, Vertex::kPosition);
		std::uint32_t next = stride;
		for (std::uint32_t attribute = 1; attribute < Vertex::kCount; ++attribute) {
			if (!(flags & (1u << attribute)))
				continue;
			const std::uint32_t offset = Vertex::Offset(a_desc, attribute);
			if (offset > positionOffset && offset < next)
				next = offset;
		}
		const std::uint32_t positionBytes = next - positionOffset;
		const bool fullPrecision = positionBytes >= 12;
		if (positionOffset + (fullPrecision ? 12u : 6u) > stride)
			return MeshSkip::BadData;
		if (!fullPrecision && positionBytes < 6)
			return MeshSkip::BadData;
		o_mesh.stride = stride;
		o_mesh.positionOffset = positionOffset;
		o_mesh.fullPrecision = fullPrecision;
		return MeshSkip::None;
	}

	MeshSkip MeshFinish(std::uint64_t a_desc, std::uint32_t a_vertexCount, std::uint32_t a_triangleCount, bool a_landscape, const std::uint16_t* a_copy, RawMesh& o_mesh)
	{
		// Indices: the mesh's own, or the 16x16 quad grid every landscape quadrant uses. (45e) A
		// landscape quadrant always gets the generated grid, whatever index data it carries: the
		// game draws land with its own shared index buffer, and the quadrant's CPU index copy is not
		// a plain triangle list of these 289 vertices (the upstream ray tracer ignores it as well).
		std::uint32_t triangleCount = a_triangleCount;
		o_mesh.indices.clear();
		if (a_landscape && a_vertexCount == 289) {
			o_mesh.indices.reserve(16 * 16 * 6);
			for (std::uint32_t y = 0; y < 16; ++y) {
				for (std::uint32_t x = 0; x < 16; ++x) {
					const std::uint32_t v0 = y * 17 + x, v1 = v0 + 1, v2 = v0 + 17, v3 = v2 + 1;
					o_mesh.indices.insert(o_mesh.indices.end(), { v0, v1, v2, v1, v3, v2 });
				}
			}
			triangleCount = 16 * 16 * 2;
		} else if (a_copy && triangleCount > 0) {
			const std::size_t count = static_cast<std::size_t>(triangleCount) * 3;
			o_mesh.indices.reserve(count);
			for (std::size_t i = 0; i < count; ++i) {
				const std::uint16_t index = a_copy[i];
				if (index >= a_vertexCount)
					return MeshSkip::BadData;
				o_mesh.indices.push_back(index);
			}
		} else {
			return MeshSkip::NoCpuData;
		}

		o_mesh.vertexCount = a_vertexCount;
		o_mesh.triangleCount = triangleCount;
		const auto flags = Vertex::Flags(a_desc);
		const std::uint32_t stride = o_mesh.stride;
		// (45h) Texcoord 0 (half2) and vertex colour (ubyte4) for alpha-tested shapes.
		o_mesh.uvOffset = UINT32_MAX;
		o_mesh.colorOffset = UINT32_MAX;
		if (flags & Vertex::VF_UV) {
			const std::uint32_t offset = Vertex::Offset(a_desc, Vertex::kTexcoord0);
			if (offset + 4 <= stride)
				o_mesh.uvOffset = offset;
		}
		if (flags & Vertex::VF_COLORS) {
			const std::uint32_t offset = Vertex::Offset(a_desc, Vertex::kColor);
			if (offset + 4 <= stride)
				o_mesh.colorOffset = offset;
		}
		// (47l) The normal (ubyte4, xyz UNORM) for the foliage sway's wind mesh.
		o_mesh.normalOffset = UINT32_MAX;
		if (flags & Vertex::VF_NORMAL) {
			const std::uint32_t offset = Vertex::Offset(a_desc, Vertex::kNormal);
			if (offset + 4 <= stride)
				o_mesh.normalOffset = offset;
		}
		// (48f) Landscape blend weights (the Lighting shader's LandBlendWeights1.xyzw / 2.xy: six unorm8 bytes used) for the terrain attributes.
		o_mesh.landOffset = UINT32_MAX;
		if (flags & Vertex::VF_LANDDATA) {
			const std::uint32_t offset = Vertex::Offset(a_desc, Vertex::kLandData);
			if (offset + 6 <= stride)
				o_mesh.landOffset = offset;
		}
		return MeshSkip::None;
	}

	bool PlaceVertices(const std::uint8_t* a_bytes, std::uint32_t a_count, std::uint32_t a_stride, std::uint32_t a_positionOffset, bool a_fullPrecision, const Xform& a_world,
		const Sphere& a_bound, double a_originX, double a_originY, std::vector<float>& o_positions, bool a_local, PlaceResult& o_result)
	{
		auto decode = [&](std::uint32_t a_index, bool a_full, float o_p[3]) {
			const std::uint8_t* vertex = a_bytes + static_cast<std::size_t>(a_index) * a_stride + a_positionOffset;
			if (a_full) {
				std::memcpy(o_p, vertex, sizeof(float) * 3);
				return;
			}
			DirectX::PackedVector::HALF h[3];
			std::memcpy(h, vertex, sizeof(h));
			o_p[0] = DirectX::PackedVector::XMConvertHalfToFloat(h[0]);
			o_p[1] = DirectX::PackedVector::XMConvertHalfToFloat(h[1]);
			o_p[2] = DirectX::PackedVector::XMConvertHalfToFloat(h[2]);
		};
		const Sphere& bound = a_bound;

		// (45e) Placement check: the shape's vertices, placed with its world transform, must lie in
		// the bound sphere the engine itself computed for it (worldBound, used for its culling).
		// Shapes that fail with the vertex format read from the descriptor are tried with the other
		// position format; if neither fits they are left out (and keep their shadow-map shadow)
		// instead of putting triangles in the wrong place.
		auto maxDistance = [&](bool a_full) -> float {
			float worst = 0.0f;
			for (std::uint32_t i = 0; i < a_count; ++i) {
				float local[3], p[3];
				decode(i, a_full, local);
				TransformPoint(a_world, local, p);
				const float dx = p[0] - bound.center[0], dy = p[1] - bound.center[1], dz = p[2] - bound.center[2];
				const float d2 = dx * dx + dy * dy + dz * dz;
				if (!std::isfinite(d2))
					return FLT_MAX;
				worst = std::max(worst, d2);
			}
			return std::sqrt(worst);
		};
		const bool checkable = std::isfinite(bound.radius) && bound.radius > 0.0f && bound.radius < 1.0e6f && std::isfinite(bound.center[0]) &&
		                       std::isfinite(bound.center[1]) && std::isfinite(bound.center[2]);
		const float limit = bound.radius * 1.5f + 32.0f;
		bool full = a_fullPrecision;
		o_result = PlaceResult{};
		if (checkable) {
			o_result.placement = Placement::Fits;
			const float primary = maxDistance(full);
			if (primary > limit) {
				const bool alternateFits = !full ? a_positionOffset + 12u <= a_stride : true;
				const float alternate = alternateFits ? maxDistance(!full) : FLT_MAX;
				o_result.primary = primary;
				o_result.alternate = alternate;
				if (alternate <= limit) {
					full = !full;
					o_result.placement = Placement::Fixed;
				} else {
					o_result.placement = Placement::Rejected;
					o_result.full = full;
					return false;
				}
			}
		}
		o_result.full = full;

		o_positions.clear();
		o_positions.reserve(static_cast<std::size_t>(a_count) * 3);
		for (std::uint32_t i = 0; i < a_count; ++i) {
			float local[3];
			decode(i, full, local);
			if (a_local) {
				o_positions.push_back(local[0]);
				o_positions.push_back(local[1]);
				o_positions.push_back(local[2]);
				continue;
			}
			float p[3];
			TransformPoint(a_world, local, p);
			o_positions.push_back(static_cast<float>(static_cast<double>(p[0]) - a_originX));
			o_positions.push_back(static_cast<float>(static_cast<double>(p[1]) - a_originY));
			o_positions.push_back(p[2]);
		}
		return true;
	}

	bool VertexColored(bool a_hasLighting, std::uint64_t a_shaderFlags, std::uint32_t a_stride, std::uint32_t a_colorOffset, bool a_treeForced)
	{
		return a_hasLighting && a_colorOffset != UINT32_MAX && a_colorOffset + 3 <= a_stride &&
		       ((a_shaderFlags & ShaderFlag::kVertexColors) || (a_treeForced && (a_shaderFlags & ShaderFlag::kTreeAnim)));  // (53p) TREE_ANIM forces VC
	}

	void AddVertexColors(bool a_colored, const std::uint8_t* a_bytes, std::uint32_t a_stride, std::uint32_t a_colorOffset, std::uint32_t a_vertices, double io_sum[3],
		double& io_colored, double& io_plain)
	{
		if (!a_colored) {
			io_plain += static_cast<double>(a_vertices);
			return;
		}
		double sum[3] = { 0.0, 0.0, 0.0 };
		for (std::uint32_t v = 0; v < a_vertices; ++v) {
			const std::uint8_t* c = a_bytes + static_cast<std::size_t>(v) * a_stride + a_colorOffset;
			for (int k = 0; k < 3; ++k)
				sum[k] += static_cast<double>(c[k]) / 255.0;
		}
		for (int k = 0; k < 3; ++k)
			io_sum[k] += sum[k];
		io_colored += static_cast<double>(a_vertices);
	}

	void AppendVertexNormals(const RawMesh& a_mesh, const Xform* a_world, std::vector<std::uint32_t>& io_out)
	{
		// (fix54m F4) Without a normal (no VF_NORMAL, or a stride too short for it) every vertex gets 0: its triangles get no smooth record.
		const bool has = a_mesh.normalOffset != UINT32_MAX && a_mesh.normalOffset + 3u <= a_mesh.stride &&
		                 a_mesh.vertexBytes.size() >= static_cast<std::size_t>(a_mesh.vertexCount) * a_mesh.stride;
		io_out.reserve(io_out.size() + a_mesh.vertexCount);
		for (std::uint32_t v = 0; v < a_mesh.vertexCount; ++v) {
			if (!has) {
				io_out.push_back(0u);
				continue;
			}
			const std::uint8_t* b = a_mesh.vertexBytes.data() + static_cast<std::size_t>(v) * a_mesh.stride + a_mesh.normalOffset;
			const float n[3] = { static_cast<float>(b[0]) / 127.5f - 1.0f, static_cast<float>(b[1]) / 127.5f - 1.0f, static_cast<float>(b[2]) / 127.5f - 1.0f };
			float w[3] = { n[0], n[1], n[2] };
			if (a_world)
				for (int r = 0; r < 3; ++r)
					w[r] = a_world->rotate[r][0] * n[0] + a_world->rotate[r][1] * n[1] + a_world->rotate[r][2] * n[2];
			io_out.push_back(WorldSurfaceLayout::OctEncode(w[0], w[1], w[2]));
		}
	}

	void AlphaCorners(const std::uint8_t* a_bytes, std::uint32_t a_stride, std::uint32_t a_uvOffset, std::uint32_t a_colorOffset, bool a_vertexAlpha,
		const std::vector<std::uint32_t>& a_indices, std::vector<std::uint32_t>& o_alphaUV)
	{
		o_alphaUV.resize(a_indices.size() * 2);
		for (std::size_t k = 0; k < a_indices.size(); ++k) {
			const std::uint8_t* vertex = a_bytes + static_cast<std::size_t>(a_indices[k]) * a_stride;
			std::uint32_t uv;
			std::memcpy(&uv, vertex + a_uvOffset, sizeof(uv));
			if ((uv & 0x7C00u) == 0x7C00u)
				uv &= 0xFFFF0000u;
			if ((uv & 0x7C000000u) == 0x7C000000u)
				uv &= 0x0000FFFFu;
			const float alpha = a_vertexAlpha ? static_cast<float>(vertex[a_colorOffset + 3]) / 255.0f : 1.0f;
			o_alphaUV[k * 2] = uv;
			o_alphaUV[k * 2 + 1] = std::bit_cast<std::uint32_t>(alpha);
		}
	}

	void AlphaCorners(const RawMesh& a_mesh, bool a_vertexAlpha, std::vector<std::uint32_t>& o_alphaUV)
	{
		AlphaCorners(a_mesh.vertexBytes.data(), a_mesh.stride, a_mesh.uvOffset, a_mesh.colorOffset, a_vertexAlpha, a_mesh.indices, o_alphaUV);
	}

	bool AlphaTesting(std::uint16_t a_alphaFlags) { return (a_alphaFlags >> 9) & 1; }
	bool AlphaBlending(std::uint16_t a_alphaFlags) { return a_alphaFlags & 1; }

	bool FormatHasAlpha(DXGI_FORMAT a_format)
	{
		switch (a_format) {
		case DXGI_FORMAT_BC2_TYPELESS:
		case DXGI_FORMAT_BC2_UNORM:
		case DXGI_FORMAT_BC2_UNORM_SRGB:
		case DXGI_FORMAT_BC3_TYPELESS:
		case DXGI_FORMAT_BC3_UNORM:
		case DXGI_FORMAT_BC3_UNORM_SRGB:
		case DXGI_FORMAT_BC7_TYPELESS:
		case DXGI_FORMAT_BC7_UNORM:
		case DXGI_FORMAT_BC7_UNORM_SRGB:
		case DXGI_FORMAT_R8G8B8A8_TYPELESS:
		case DXGI_FORMAT_R8G8B8A8_UNORM:
		case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
		case DXGI_FORMAT_B8G8R8A8_TYPELESS:
		case DXGI_FORMAT_B8G8R8A8_UNORM:
		case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
			return true;
		default:
			return false;
		}
	}

	namespace
	{
		// (47h) Blend-only shapes traced as cut-outs (Cut-outs setting): a material at least this opaque, and this alpha threshold.
		constexpr float kBlendCutoutMinMaterialAlpha = 254.0f / 255.0f;
		constexpr float kBlendCutoutThreshold = 0.5f;
		constexpr std::uint32_t kAlphaMaxTriangles = 131072;
	}

	bool AlphaSourceFrom(const AlphaFacts& a_facts, bool a_allowBlend, bool a_strictStatic, AlphaSource& o_source)
	{
		if (!a_facts.hasLighting || !a_facts.hasAlphaProperty)
			return false;
		// (47h) a_allowBlend: a blend-only shape (no alpha test) whose material is fully opaque and whose diffuse texture has an alpha
		// channel: that alpha is its shape (a trellis, a carved arch), traced as a cut-out at half alpha.
		const bool testing = AlphaTesting(a_facts.alphaFlags);
		const bool blendOnly = a_allowBlend && !testing && AlphaBlending(a_facts.alphaFlags);
		if (!testing && !blendOnly)
			return false;
		if (!blendOnly) {
			// The Lighting shader keeps a pixel when alpha >= its threshold: only the "greater" tests map to that.
			const auto test = AlphaTestFunction(a_facts.alphaFlags);
			if (test != kTestGreater && test != kTestGreaterEqual)
				return false;
		}
		if (!a_facts.hasRendererData)
			return false;
		const auto vertexFlags = Vertex::Flags(a_facts.vertexDesc);
		if (!(vertexFlags & Vertex::VF_UV))
			return false;
		if (!a_facts.sourceRead)
			return false;
		if (blendOnly && (!(a_facts.materialAlpha >= kBlendCutoutMinMaterialAlpha) || !a_facts.textureHasAlpha))
			return false;
		o_source.texture = a_facts.texture;
		o_source.view = a_facts.view;
		o_source.material.threshold = blendOnly ? kBlendCutoutThreshold : static_cast<float>(a_facts.alphaThreshold) / 255.0f;
		// (49h) Strict "greater" test (same switch as Hair: Ignore Faint Strands in RT): threshold 0 no longer keeps fully transparent texels.
		if (!blendOnly && a_strictStatic && AlphaTestFunction(a_facts.alphaFlags) == kTestGreater)
			o_source.material.threshold = (static_cast<float>(a_facts.alphaThreshold) + 0.5f) / 255.0f;
		o_source.material.alphaScale = a_facts.materialAlpha;
		std::copy_n(a_facts.uv, 4, o_source.material.uvTransform);
		// Lighting.hlsl: alpha *= vertex colour alpha, except for tree-animated and LOD shapes.
		o_source.vertexAlpha = (vertexFlags & Vertex::VF_COLORS) && (a_facts.shaderFlags & ShaderFlag::kVertexColors) &&
		                       !(a_facts.shaderFlags & (ShaderFlag::kTreeAnim | ShaderFlag::kLODObjects | ShaderFlag::kHDLODObjects));
		return true;
	}

	// (S1.2 review S3 / S4) kMaterialPolicies is indexed by the record kind.
	static_assert(static_cast<std::size_t>(RayTracingShapeClass::Kind::ChunkMember) == 0 && static_cast<std::size_t>(RayTracingShapeClass::Kind::Object) == 1 &&
				  static_cast<std::size_t>(RayTracingShapeClass::Kind::AlphaObject) == 2 && static_cast<std::size_t>(RayTracingShapeClass::Kind::Terrain) == 3 &&
				  static_cast<std::size_t>(RayTracingShapeClass::Kind::Character) == 4 && kMaterialRows == 5,
		"kMaterialPolicies rows follow RayTracingShapeClass::Kind");

	namespace
	{
		bool RowWanted(const RayTracingRT::Backend& a_backend, const MaterialSwitches& a_switches, const MaterialPolicy& a_row)
		{
			return a_switches.materials && (!a_row.askBackend || a_backend.MaterialsEnabled());
		}
	}

	bool MaterialWanted(const RayTracingRT::Backend& a_backend, const MaterialSwitches& a_switches, const RayTracingShapeClass::ShapeRecord& a_record)
	{
		const MaterialPolicy& row = PolicyFor(a_record.kind);
		return row.shapeEntry && RowWanted(a_backend, a_switches, row);
	}

	MaterialResult AcquireMaterial(RayTracingRT::Backend& a_backend, const MaterialSwitches& a_switches, const RayTracingShapeClass::ShapeRecord& a_record,
		const MaterialRequest& a_request)
	{
		// (S1.2) The row of the shape's record kind decides; each row issues exactly the Backend calls its path made before (statics / objects:
		// 48f / 48g / 53o; cut-outs: 48h / 53p; characters: 48g, the 53k retain first).
		MaterialResult result;
		const MaterialPolicy& row = PolicyFor(a_record.kind);
		if (!row.shapeEntry || !RowWanted(a_backend, a_switches, row))
			return result;
		// (53k) Keep Materials When Characters Refresh: the replaced shape's material, one more user (no texture copy, no new handle).
		if (row.retainOnRefresh && a_request.retainUsable && a_backend.RetainMaterial(a_request.retainMaterial)) {
			result.material = a_request.retainMaterial;
			result.retained = true;
			return result;
		}
		if (!a_request.readable)
			return result;
		// (53o) Shading Matches Screen: True PBR (TruePBR.cpp's test: kVertexLighting marks a PBR material, feature default / landscape LOD blend).
		std::uint32_t pad = 0;
		if (row.pbrPad && a_switches.pbrMaterials && a_request.truePbr)
			pad |= RayTracingRT::Backend::kMatPadPbr;
		RayTracingRT::MaterialEmission emission = a_request.emission;
		if (row.zeroOwnEmit)
			std::fill_n(emission.ownProduct, 3, 0.0f);  // (48h) cut-outs: Lighting.hlsl's emission for "Material Hits: Glow" only, as 48g
		float uv[4];
		std::copy_n(a_request.uv, 4, uv);
		const bool weighted = row.weightedFromLeafCopy && a_switches.leafCopy;  // (53p)
		result.material = a_backend.AcquireMaterial(a_request.texture, a_request.view, uv, row.passEmission ? &emission : nullptr, pad, weighted);
		return result;
	}

	bool TerrainMaterialWanted(const RayTracingRT::Backend& a_backend, const MaterialSwitches& a_switches)
	{
		return RowWanted(a_backend, a_switches, PolicyFor(RayTracingShapeClass::Kind::Terrain));
	}

	std::uint16_t AcquireTerrain(RayTracingRT::Backend& a_backend, const MaterialSwitches& a_switches, const RayTracingRT::TerrainLayerSource& a_layers, std::uint32_t a_tint,
		std::uint32_t a_pad)
	{
		// (S1.2) The terrain row: six layer textures, the quadrant's tint, the PBR landscape pad (53o) read by the caller with the layers (only
		// with True PBR materials on).
		const MaterialPolicy& row = PolicyFor(RayTracingShapeClass::Kind::Terrain);
		if (!RowWanted(a_backend, a_switches, row))
			return RayTracingRT::kNoMaterial;
		return a_backend.AcquireTerrainMaterial(a_layers, a_tint, row.pbrPad && a_switches.pbrMaterials ? a_pad : 0u);
	}

	std::uint16_t AcquireShapeMaterial(RayTracingRT::Backend& a_backend, const MaterialSwitches& a_switches, const RayTracingShapeClass::ShapeRecord& a_record,
		const MaterialFacts& a_facts)
	{
		// (48f) The diffuse texture the Lighting shader samples, with its texcoord transform (ReadAlphaSource reads the same fields).
		MaterialRequest request;
		request.readable = a_facts.hasLighting && a_facts.sourceRead;
		request.texture = a_facts.texture;
		request.view = a_facts.view;
		std::copy_n(a_facts.uv, 4, request.uv);
		request.emission = a_facts.emission;
		request.truePbr = a_facts.truePbr;
		return AcquireMaterial(a_backend, a_switches, a_record, request).material;
	}

	bool CaptureAlphaShape(RayTracingRT::Backend& a_backend, MeshShareMap& io_meshes, const CaptureConfig& a_config, AlphaCaptureStats a_stats, const MeshKey& a_key,
		std::uint32_t a_triangleCount, bool a_allowNewMeshes, const MeshReader& a_read, const AlphaSource& a_source, const ColorFacts& a_colors,
		const std::function<RayTracingRT::MaterialEmission()>& a_emission, const MaterialSwitches& a_switches, const RayTracingShapeClass::ShapeRecord& a_record,
		ShapeState& o_shape)
	{
		const MeshKey& key = a_key;
		auto releaseIfUnused = [&](MeshShareMap::iterator a_it) {
			if (a_it->second.users == 0) {
				a_backend.ReleaseBlas(a_it->second.blas);
				a_stats.meshTriangles -= std::min<std::uint64_t>(a_stats.meshTriangles, a_it->second.triangles);
				io_meshes.erase(a_it);
			}
		};
		auto it = io_meshes.find(key);
		if (it == io_meshes.end()) {
			if (!a_allowNewMeshes) {
				++a_stats.overBudget;
				return false;
			}
			static thread_local RawMesh mesh;
			static thread_local std::vector<float> local;
			if (a_triangleCount == 0 || a_triangleCount > kAlphaMaxTriangles || !a_read.read(mesh) || mesh.uvOffset == UINT32_MAX || mesh.triangleCount > kAlphaMaxTriangles) {
				++a_stats.failedMesh;
				return false;
				}
				if (!a_read.place(mesh, local)) {
				++a_stats.failedMesh;
				return false;
				}
			auto geometry = std::make_unique<RayTracingRT::ChunkGeometry>();
			geometry->positions = local;
			geometry->indices = mesh.indices;
			// Per triangle corner: the vertex's half2 texcoord as stored (non-finite halves -> 0) and
			// its vertex alpha (1 when the Lighting shader ignores it).
			const bool vertexAlpha = key.kind == 2 && mesh.colorOffset != UINT32_MAX;
			AlphaCorners(mesh, vertexAlpha, geometry->alphaUV);
			// (48f) Capture Materials: texcoords + face normal per triangle (the material is the shape's own: the instance carries it).
			if (a_config.materials && a_backend.MaterialsEnabled())
				RayTracingRT::Attributes::AppendMeshAttributes(mesh.vertexBytes.data(), mesh.stride, mesh.uvOffset, mesh.vertexCount, local.data(), mesh.indices.data(),
					mesh.indices.size(), RayTracingRT::kNoMaterial, geometry->attributes);
			if (a_config.vertexColors)  // (53o)
				AddVertexColors(VertexColored(a_colors.hasLighting, a_colors.shaderFlags, mesh.stride, mesh.colorOffset, a_config.treeVertexColors), mesh.vertexBytes.data(),
					mesh.stride, mesh.colorOffset, mesh.vertexCount, geometry->colorSum, geometry->colorVertices, geometry->plainVertices);
			const auto handle = a_backend.CreateBlas(std::move(geometry));
			if (handle == RayTracingRT::kInvalidBlas) {
				++a_stats.failedRecord;
				return false;
			}
			it = io_meshes.emplace(key, SharedMesh{ handle, 0, mesh.triangleCount }).first;
			a_stats.meshTriangles += mesh.triangleCount;
		}
		const auto texture = a_backend.AcquireAlphaTexture(a_source.texture, a_source.view);
		if (texture == RayTracingRT::kInvalidAlphaTexture) {
			++a_stats.failedTexture;
			releaseIfUnused(it);
			return false;
		}
		const auto info = a_backend.CreateAlphaInfo(it->second.blas, texture, a_source.material);
		if (info == RayTracingRT::kInvalidAlphaInfo) {
			++a_stats.failedRecord;
			a_backend.ReleaseAlphaTexture(texture);
			releaseIfUnused(it);
			return false;
		}
		++it->second.users;
		o_shape = ShapeState{};
		o_shape.key = key;
		o_shape.blas = it->second.blas;
		o_shape.alpha = true;
		o_shape.texture = texture;
		o_shape.info = info;
		o_shape.material = RayTracingRT::kNoMaterial;
		if (MaterialWanted(a_backend, a_switches, a_record)) {  // (48f)
			// (48h) Cut-outs get Lighting.hlsl's emission too (only for "Material Hits: Glow": their own-emit product stays 0, as 48g); (53p) the
			// alpha-weighted copy with Leaf Colour Without Gaps. (S1.2) The row of the record's kind (AlphaObject) decides.
			MaterialRequest request;
			request.readable = true;  // the alpha source was read (GetAlphaSource)
			request.texture = a_source.texture;
			request.view = a_source.view;
			std::copy_n(a_source.material.uvTransform, 4, request.uv);
			request.emission = PolicyFor(a_record.kind).passEmission && a_emission ? a_emission() : RayTracingRT::MaterialEmission{};
			o_shape.material = AcquireMaterial(a_backend, a_switches, a_record, request).material;
		}
		return true;
	}

	bool CaptureOpaqueMesh(RayTracingRT::Backend& a_backend, MeshShareMap& io_meshes, const CaptureConfig& a_config, std::uint64_t& io_meshTriangles, std::uint32_t& io_overBudget,
		const MeshKey& a_key, bool a_allowNewMeshes, const MeshReader& a_read, const ColorFacts& a_colors, MeshShareMap::iterator& o_mesh)
	{
		auto it = io_meshes.find(a_key);
		if (it == io_meshes.end()) {
			// A mesh seen for the first time: its BLAS in the shape's own space, shared by every
			// object that uses the same engine mesh (all copies of a tree, a door, a plate).
			if (!a_allowNewMeshes) {
				++io_overBudget;
				return false;
			}
			static thread_local RawMesh mesh;
			static thread_local std::vector<float> local;
			if (!a_read.read(mesh))
				return false;
			if (!a_read.place(mesh, local))
				return false;
			auto geometry = std::make_unique<RayTracingRT::ChunkGeometry>();
			geometry->positions = local;
			geometry->indices = mesh.indices;
			if (a_config.vertexNormals)
				AppendVertexNormals(mesh, nullptr, geometry->normals);  // (fix54m F4) the smooth start (shared mesh: its own space)
			// (48f) Capture Materials: texcoords + face normal per triangle (shared mesh: the material is each shape's own, on its instance).
			if (a_config.materials && a_backend.MaterialsEnabled())
				RayTracingRT::Attributes::AppendMeshAttributes(mesh.vertexBytes.data(), mesh.stride, mesh.uvOffset, mesh.vertexCount, local.data(), mesh.indices.data(),
					mesh.indices.size(), RayTracingRT::kNoMaterial, geometry->attributes);
			if (a_config.vertexColors)  // (53o)
				AddVertexColors(VertexColored(a_colors.hasLighting, a_colors.shaderFlags, mesh.stride, mesh.colorOffset, a_config.treeVertexColors), mesh.vertexBytes.data(),
					mesh.stride, mesh.colorOffset, mesh.vertexCount, geometry->colorSum, geometry->colorVertices, geometry->plainVertices);
			const auto handle = a_backend.CreateBlas(std::move(geometry));
			if (handle == RayTracingRT::kInvalidBlas)
				return false;
			it = io_meshes.emplace(a_key, SharedMesh{ handle, 0, mesh.triangleCount }).first;
			io_meshTriangles += mesh.triangleCount;
		}
		++it->second.users;
		o_mesh = it;
		return true;
	}

	bool WindCandidate(bool a_hasLighting, std::uint64_t a_shaderFlags, bool a_hasRendererData, std::uint64_t a_vertexDesc)
	{
		if (!a_hasLighting || !(a_shaderFlags & ShaderFlag::kTreeAnim) || !a_hasRendererData)
			return false;
		// The Lighting vertex shader sways along the vertex normal by the vertex alpha: both must be in the mesh.
		const auto flags = Vertex::Flags(a_vertexDesc);
		return (flags & Vertex::VF_COLORS) && (flags & Vertex::VF_NORMAL);
	}

	std::uint64_t MortonKey(const float a_lo[3], const float a_hi[3])
	{
		// (47u) 2D Morton code of the box centre within the 4096-unit cell (x, y; 16 bits each over 8192 units: shapes may stick out), then
		// the centre's height as the low bits: neighbours in the cell end up next to each other in the order.
		auto spread = [](std::uint64_t a_v) {
			a_v &= 0xFFFFull;
			a_v = (a_v | (a_v << 8)) & 0x00FF00FFull;
			a_v = (a_v | (a_v << 4)) & 0x0F0F0F0Full;
			a_v = (a_v | (a_v << 2)) & 0x33333333ull;
			a_v = (a_v | (a_v << 1)) & 0x55555555ull;
			return a_v;
		};
		auto quantize = [](float a_value, float a_lo, float a_span) {
			const float t = std::clamp((a_value - a_lo) / a_span, 0.0f, 1.0f);
			return static_cast<std::uint64_t>(t * 65535.0f);
		};
		const float cx = 0.5f * (a_lo[0] + a_hi[0]), cy = 0.5f * (a_lo[1] + a_hi[1]), cz = 0.5f * (a_lo[2] + a_hi[2]);
		const std::uint64_t morton = spread(quantize(cx, -2048.0f, 8192.0f)) | (spread(quantize(cy, -2048.0f, 8192.0f)) << 1);
		return (morton << 16) | quantize(cz, -32768.0f, 65536.0f);
	}

	void CloseChunk(RayTracingRT::Backend& a_backend, ChunkCell& a_cell, int a_side)
	{
		// (46n) One side's chunk: one-sided shapes (a_side 0) and two-sided ones (1) never share a BLAS. 46g marked a whole chunk
		// two-sided (triangle-cull-disable) if any shape in it was, which switched the face culling of the window-beam rays off
		// for the one-sided glass pane Window Shadows Ultimate puts in front of its window mask: every beam was fully blocked.
		auto& current = a_cell.current[a_side];
		auto& shapes = a_cell.currentGeometries[a_side];
		if (!current || current->Triangles() == 0) {
			current.reset();
			shapes.clear();
			return;
		}
		const auto handle = a_backend.CreateBlas(std::move(current));
		if (handle != RayTracingRT::kInvalidBlas) {
			a_cell.blas.push_back(handle);
			a_cell.chunkGeometries.push_back(std::move(shapes));
			a_cell.chunkTwoSided.push_back(a_side == 1 ? 1 : 0);
		}
		shapes.clear();
		current.reset();
	}

	void FlushStaged(RayTracingRT::Backend& a_backend, ChunkCell& a_cell)
	{
		// (47u) Spatial Static Chunks: the cell's shapes in Morton order of their box centres, filled into chunks of kChunkTriangles as
		// before (a chunk closes once it holds at least that many). One- and two-sided shapes stay apart indoors (the window beams' face
		// culling); outdoors they were staged on one side (no ray culls faces there).
		// (48f) The order and the per-shape append live in MaterialAttributes.h (StagedOrder / AppendStagedShape), so the offline check runs this
		// very code: a shape's attributes follow its triangles into the chunk in the same order.
		std::vector<std::uint64_t> keys;
		keys.reserve(a_cell.staged.size());
		for (const auto& shape : a_cell.staged)
			keys.push_back((static_cast<std::uint64_t>(shape.side) << 63) | (MortonKey(shape.lo, shape.hi) >> 1));
		// Attributes only when every staged shape has them (a chunk's attributes must match its triangles one to one).
		bool attributes = !a_cell.stageAttributes.empty();
		for (const auto& shape : a_cell.staged)
			attributes = attributes && shape.firstTriangle != UINT32_MAX;
		for (const std::uint32_t i : RayTracingRT::Attributes::StagedOrder(keys)) {
			const auto& shape = a_cell.staged[i];
			const int side = shape.side;
			if (!a_cell.current[side])
				a_cell.current[side] = std::make_unique<RayTracingRT::ChunkGeometry>();
			auto& chunk = *a_cell.current[side];
			// No per-shape reserve (an exact reserve per shape would copy the whole chunk again for every shape): geometric growth.
			// (fix54m F4) The shape's vertex normals go with its vertices (in step: stageNormals has one word per staged vertex).
			// Nothing when the scene captures no normals (SceneConfig::vertexNormals off: the chunk carries none).
			if (!a_cell.stageNormals.empty()) {
				if (chunk.normals.size() != static_cast<std::size_t>(chunk.Vertices()))
					chunk.normals.resize(chunk.Vertices(), 0u);
				if (a_cell.stageNormals.size() * 3 == a_cell.stagePositions.size())
					chunk.normals.insert(chunk.normals.end(), a_cell.stageNormals.begin() + shape.firstVertex, a_cell.stageNormals.begin() + shape.firstVertex + shape.vertices);
				else
					chunk.normals.insert(chunk.normals.end(), shape.vertices, 0u);
			}
			RayTracingRT::Attributes::AppendStagedShape(a_cell.stagePositions.data(), shape.firstVertex, shape.vertices, a_cell.stageIndices.data(), shape.firstIndex,
				shape.indices, attributes ? a_cell.stageAttributes.data() : nullptr, shape.firstTriangle, chunk.positions, chunk.indices,
				attributes ? &chunk.attributes : nullptr);
			for (int k = 0; k < 3; ++k)  // (53o) its vertex colours go with it
				chunk.colorSum[k] += shape.colorSum[k];
			chunk.colorVertices += shape.colorVertices;
			chunk.plainVertices += shape.plainVertices;
			a_cell.currentGeometries[side].push_back(shape.geometry);
			if (chunk.Triangles() >= kChunkTriangles)
				CloseChunk(a_backend, a_cell, side);
		}
		a_cell.stagePositions = {};
		a_cell.stageNormals = {};
		a_cell.stageIndices = {};
		a_cell.stageAttributes = {};
		a_cell.staged = {};
	}

	void AppendPlaced(RayTracingRT::Backend* a_backend, ChunkCell& a_cell, std::uint32_t a_geometry, const RawMesh& a_mesh, const std::vector<float>& a_placed, int a_side,
		bool a_interior, bool a_attributes, std::uint16_t a_material, const ColorFacts* a_colors, bool a_treeVertexColors, const std::vector<std::uint32_t>* a_normals)
	{
		const RawMesh& mesh = a_mesh;
		const std::vector<float>& placed = a_placed;
		const int side = a_side;
		// (fix54m F4) Its vertex normals, in step with its placed vertices (0 each when not captured: its triangles get no smooth record).
		const std::uint32_t vertexCount = static_cast<std::uint32_t>(placed.size() / 3);
		auto appendNormals = [&](std::vector<std::uint32_t>& o_out) {
			if (a_normals && a_normals->size() == vertexCount)
				o_out.insert(o_out.end(), a_normals->begin(), a_normals->end());
			else
				o_out.insert(o_out.end(), vertexCount, 0u);
		};
		auto colored = [&] { return VertexColored(a_colors->hasLighting, a_colors->shaderFlags, mesh.stride, mesh.colorOffset, a_treeVertexColors); };
		if (a_cell.spatial) {
			// (47u) Spatial Static Chunks: staged; packed by place when the cell is complete (FlushStaged).
			ChunkCell::StagedShape staged;
			staged.geometry = a_geometry;
			staged.firstVertex = static_cast<std::uint32_t>(a_cell.stagePositions.size() / 3);
			staged.vertices = static_cast<std::uint32_t>(placed.size() / 3);
			staged.firstIndex = static_cast<std::uint32_t>(a_cell.stageIndices.size());
			staged.indices = static_cast<std::uint32_t>(mesh.indices.size());
			// Outdoors no ray culls faces (window beams are interior only): one- and two-sided shapes may share a chunk there.
			staged.side = a_interior ? static_cast<std::uint8_t>(side) : 0u;
			for (int a = 0; a < 3; ++a) {
				staged.lo[a] = FLT_MAX;
				staged.hi[a] = -FLT_MAX;
			}
			for (std::size_t v = 0; v + 2 < placed.size(); v += 3)
				for (int a = 0; a < 3; ++a) {
					staged.lo[a] = std::min(staged.lo[a], placed[v + a]);
					staged.hi[a] = std::max(staged.hi[a], placed[v + a]);
				}
			if (a_attributes) {
				// (48f) Staged with the shape; FlushStaged moves them with its triangles (same order).
				staged.firstTriangle = static_cast<std::uint32_t>(a_cell.stageAttributes.size() / RayTracingRT::kAttributeWords);
				if (!RayTracingRT::Attributes::AppendMeshAttributes(mesh.vertexBytes.data(), mesh.stride, mesh.uvOffset, mesh.vertexCount, placed.data(), mesh.indices.data(),
						mesh.indices.size(), a_material, a_cell.stageAttributes))
					staged.firstTriangle = UINT32_MAX;
			}
			if (a_colors)  // (53o)
				AddVertexColors(colored(), mesh.vertexBytes.data(), mesh.stride, mesh.colorOffset, mesh.vertexCount, staged.colorSum, staged.colorVertices, staged.plainVertices);
			if (a_normals)
				appendNormals(a_cell.stageNormals);  // (fix54m F4)
			a_cell.stagePositions.insert(a_cell.stagePositions.end(), placed.begin(), placed.end());
			a_cell.stageIndices.insert(a_cell.stageIndices.end(), mesh.indices.begin(), mesh.indices.end());
			a_cell.staged.push_back(staged);
			return;
		}
		if (!a_cell.current[side])
			a_cell.current[side] = std::make_unique<RayTracingRT::ChunkGeometry>();
		auto& chunk = *a_cell.current[side];
		if (a_attributes) {
			// (48f) Before the triangles go in: a shape whose attributes cannot be made (never: ReadMesh checked the indices) breaks the chunk's
			// one-to-one match, so the chunk then carries none (CreateBlas ignores a wrong size).
			if (!RayTracingRT::Attributes::AppendMeshAttributes(mesh.vertexBytes.data(), mesh.stride, mesh.uvOffset, mesh.vertexCount, placed.data(), mesh.indices.data(),
					mesh.indices.size(), a_material, chunk.attributes))
				chunk.attributes.clear();
		}
		if (a_colors)  // (53o)
			AddVertexColors(colored(), mesh.vertexBytes.data(), mesh.stride, mesh.colorOffset, mesh.vertexCount, chunk.colorSum, chunk.colorVertices, chunk.plainVertices);
		if (a_normals) {  // (fix54m F4) in step with the vertices; none at all when the scene captures no normals
			if (chunk.normals.size() != static_cast<std::size_t>(chunk.Vertices()))
				chunk.normals.resize(chunk.Vertices(), 0u);
			appendNormals(chunk.normals);
		}
		const std::uint32_t base = chunk.Vertices();
		chunk.positions.insert(chunk.positions.end(), placed.begin(), placed.end());
		chunk.indices.reserve(chunk.indices.size() + mesh.indices.size());
		for (const auto index : mesh.indices)
			chunk.indices.push_back(base + index);
		a_cell.currentGeometries[side].push_back(a_geometry);
		if (chunk.Triangles() >= kChunkTriangles && a_backend)
			CloseChunk(*a_backend, a_cell, side);
	}

	TerrainQuadSource TerrainQuad(int a_quad, bool a_meshOk, const RawMesh& a_mesh, std::vector<float>& io_placed, const LandQuad& a_land, bool a_hasShape, const Sphere& a_bound,
		double a_originX, double a_originY, bool a_materials, std::uint16_t a_material, RayTracingRT::ChunkGeometry& o_chunk)
	{
		const RawMesh& mesh = a_mesh;
		std::vector<float>& placed = io_placed;
		const bool ok = a_meshOk;
		TerrainQuadSource source = TerrainQuadSource::Cpu;
		if (!ok) {
			placed.clear();
			const float qx = static_cast<float>(a_quad & 1) * 2048.0f, qy = static_cast<float>(a_quad >> 1) * 2048.0f;
			bool finite = true;
			for (std::uint32_t i = 0; i < 289; ++i) {
				const float z = a_land.heights[i];
				finite = finite && std::isfinite(z) && std::abs(z) < 1.0e6f;
				placed.push_back(qx + static_cast<float>(i % 17) * 128.0f);
				placed.push_back(qy + static_cast<float>(i / 17) * 128.0f);
				placed.push_back(z);
			}
			bool agrees = finite;
			if (agrees && a_hasShape) {
				const auto& b = a_bound;
				if (std::isfinite(b.radius) && b.radius > 0.0f) {
					const double cx = a_originX + qx + 1024.0, cy = a_originY + qy + 1024.0;
					agrees = std::abs(cx - b.center[0]) < 1024.0 && std::abs(cy - b.center[1]) < 1024.0;
				}
			}
			if (!agrees)
				return TerrainQuadSource::Failed;
			source = TerrainQuadSource::Heights;
		}
		const std::uint32_t base = o_chunk.Vertices();
		o_chunk.positions.insert(o_chunk.positions.end(), placed.begin(), placed.end());
		for (std::uint32_t y = 0; y < 16; ++y) {
			for (std::uint32_t x = 0; x < 16; ++x) {
				const std::uint32_t v0 = base + y * 17 + x, v1 = v0 + 1, v2 = v0 + 17, v3 = v2 + 1;
				o_chunk.indices.insert(o_chunk.indices.end(), { v0, v1, v2, v1, v3, v2 });
			}
		}
		if (a_materials) {
			// (48f) Capture Materials: per triangle the three corners' layer weights (5 bits x 6) and the quadrant's material | face normal. The
			// weights come from the vertex copy's landscape blend weights (what the Lighting shader blends with); without them (heights path,
			// or all zero) from LoadedLandData::percents, read as 0..100 for the five blended layers over the base (an approximation).
			std::array<std::uint32_t, 289> weights{};
			for (std::uint32_t i = 0; i < 289; ++i) {
				float w[6]{};
				bool fromVertex = false;
				if (ok && mesh.landOffset != UINT32_MAX) {
					const std::uint8_t* bytes = mesh.vertexBytes.data() + static_cast<std::size_t>(i) * mesh.stride + mesh.landOffset;
					float sum = 0.0f;
					for (int k = 0; k < 6; ++k) {
						w[k] = static_cast<float>(bytes[k]);
						sum += w[k];
					}
					fromVertex = sum >= 8.0f;
				}
				if (!fromVertex) {
					float layers = 0.0f;
					for (int k = 0; k < 5; ++k) {
						w[k + 1] = std::min(static_cast<float>(static_cast<std::uint8_t>(a_land.percents[i][k])), 100.0f);
						layers += w[k + 1];
					}
					w[0] = std::max(100.0f - layers, 0.0f);
				}
				weights[i] = RayTracingRT::Attributes::PackTerrainWeights(w);
			}
			const std::size_t first = o_chunk.attributes.size();
			o_chunk.attributes.resize(first + 16 * 16 * 2 * RayTracingRT::kAttributeWords);
			std::uint32_t* out = o_chunk.attributes.data() + first;
			const float* positions = o_chunk.positions.data();
			const std::uint32_t* indices = o_chunk.indices.data() + o_chunk.indices.size() - 16 * 16 * 6;
			for (std::uint32_t t = 0; t < 16 * 16 * 2; ++t) {
				const std::uint32_t c0 = indices[t * 3], c1 = indices[t * 3 + 1], c2 = indices[t * 3 + 2];
				out[t * 4 + 0] = weights[c0 - base];
				out[t * 4 + 1] = weights[c1 - base];
				out[t * 4 + 2] = weights[c2 - base];
				out[t * 4 + 3] = RayTracingRT::Attributes::MaterialWord(a_material,
					RayTracingRT::Attributes::PackFaceNormal(positions + static_cast<std::size_t>(c0) * 3, positions + static_cast<std::size_t>(c1) * 3,
						positions + static_cast<std::size_t>(c2) * 3));
			}
		}
		return source;
	}

	bool BuildWindGeometry(const RawMesh& a_mesh, const std::vector<float>& a_local, bool a_opaque, RayTracingRT::WindGeometry& o_geometry)
	{
		const RawMesh& mesh = a_mesh;
		const std::vector<float>& local = a_local;
		o_geometry.vertices.resize(mesh.vertexCount);
		bool anyAlpha = false;
		for (std::uint32_t v = 0; v < mesh.vertexCount; ++v) {
			const std::uint8_t* vertex = mesh.vertexBytes.data() + static_cast<std::size_t>(v) * mesh.stride;
			auto& out = o_geometry.vertices[v];
			out.position[0] = local[static_cast<std::size_t>(v) * 3];
			out.position[1] = local[static_cast<std::size_t>(v) * 3 + 1];
			out.position[2] = local[static_cast<std::size_t>(v) * 3 + 2];
			std::uint32_t normal;
			std::memcpy(&normal, vertex + mesh.normalOffset, sizeof(normal));
			const std::uint8_t alpha = vertex[mesh.colorOffset + 3];
			out.normalAlpha = (normal & 0x00FFFFFFu) | (static_cast<std::uint32_t>(alpha) << 24);
			anyAlpha = anyAlpha || alpha != 0;
		}
		if (!anyAlpha)
			return false;
		o_geometry.indices = mesh.indices;
		o_geometry.opaque = a_opaque;
		return true;
	}

	void AppendShapeInstance(const ShapeState& a_shape, RayTracingRT::InstanceCategory a_category, const Xform& a_world, std::uint32_t a_refID, bool a_expected,
		const Sphere& a_bound, const char* a_label, std::vector<RayTracingRT::Instance>& o_instances)
	{
		// (45h) An alpha shape only once its BLAS and texture are ready. (46g) Any shape only once handed off.
		if (!a_shape.shown || (a_shape.alpha && !a_shape.ready))
			return;
		// This frame's transform: doors swing, items fall, activators animate.
		const Xform& world = a_world;
		// (47l) Foliage sway: its wind BLAS once built (same triangles in the same order: the alpha record stays valid), else the frozen one.
		const auto blas = a_shape.windReady && a_shape.windBlas != RayTracingRT::kInvalidBlas ? a_shape.windBlas : a_shape.blas;
		RayTracingRT::Instance instance{ blas, world.translate[0], world.translate[1], world.translate[2] };
		for (int r = 0; r < 3; ++r)
			for (int c = 0; c < 3; ++c)
				instance.m[r][c] = world.rotate[r][c] * world.scale;
		instance.category = a_shape.alpha ? RayTracingRT::kCategoryAlpha : a_category;
		instance.twoSided = a_shape.alpha || a_shape.twoSided;  // (46g)
		{
			// (47n) Moved since the last frame it was traced (a door swinging, an item falling): RTAO keeps a tight history where its
			// rays hit it. Compared with our own copy of its last transform (the engine's previousWorld is not refreshed for idle objects).
			const float now[12] = { world.translate[0], world.translate[1], world.translate[2], world.scale, world.rotate[0][0], world.rotate[0][1], world.rotate[0][2],
				world.rotate[1][0], world.rotate[1][1], world.rotate[1][2], world.rotate[2][0], world.rotate[2][2] };
			bool moved = false;
			if (a_shape.lastWorldValid) {
				for (int i = 0; i < 12 && !moved; ++i)
					moved = std::abs(now[i] - a_shape.lastWorld[i]) > (i < 3 ? 0.01f : 1e-4f);
			}
			std::copy_n(now, 12, a_shape.lastWorld);
			a_shape.lastWorldValid = true;
			instance.moving = moved;
		}
		if (a_shape.alpha)
			instance.alphaInfo = a_shape.info;
		// (48f) Capture Materials: the shape's own material, and the frozen mesh's attributes (also for its wind BLAS: same triangles, same order).
		instance.material = a_shape.material;
		instance.attrBlas = a_shape.blas;
		if (a_expected) {
			instance.refID = a_refID;
			instance.label = a_label;
			const auto& b = a_bound;
			if (std::isfinite(b.radius) && b.radius > 0.0f) {
				instance.hasExpected = true;
				const float center[3] = { b.center[0], b.center[1], b.center[2] };
				for (int a = 0; a < 3; ++a) {
					instance.expectMin[a] = static_cast<double>(center[a]) - b.radius;
					instance.expectMax[a] = static_cast<double>(center[a]) + b.radius;
				}
			}
		}
		o_instances.push_back(instance);
	}

	RayTracingRT::Instance ChunkInstance(RayTracingRT::BlasHandle a_blas, double a_x, double a_y, bool a_twoSided)
	{
		RayTracingRT::Instance instance{ a_blas, a_x, a_y, 0.0 };
		instance.category = RayTracingRT::kCategoryCell;
		instance.twoSided = a_twoSided;  // (46g)
		return instance;
	}

	RayTracingRT::Instance TerrainInstance(RayTracingRT::BlasHandle a_blas, double a_x, double a_y)
	{
		// (48a) Its terrain (RT reflections only; kCategoryTerrain: its own instance mask). Not a caster: no expected box.
		RayTracingRT::Instance instance{ a_blas, a_x, a_y, 0.0 };
		instance.category = RayTracingRT::kCategoryTerrain;
		instance.twoSided = false;
		return instance;
	}

	SceneConfig SceneConfigFrom(const SceneConfigInputs& a_in)
	{
		SceneConfig config;
		config.buildings = a_in.buildings;
		config.objects = a_in.objects;
		config.trees = a_in.trees;
		const bool alpha = a_in.alphaAvailable;
		config.foliage = alpha ? static_cast<FoliageMode>(std::clamp(a_in.foliage, 0, 2)) : FoliageMode::ShadowMap;
		config.cutouts = alpha && a_in.cutouts;
		config.cutoutAsOpaque = true;
		// (46c) Window Shadows Ultimate's window masks indoors: with the alpha-tested point-light trace only.
		config.windowMasks = alpha && a_in.pointAlphaAvailable && a_in.pointLightsOn && a_in.interiorsOn;
		config.spatialChunks = a_in.spatialChunks;  // (47u) a change re-captures the scene
		config.materials = a_in.materialsWanted;      // (48f) likewise
		config.strictAlpha = a_in.hairFaintStrands;   // (49h) likewise
		// (53o) Shading Matches Screen: True PBR / Vertex Colour are captured with the scene (likewise re-captured on a change).
		config.pbrMaterials = config.materials && a_in.matchScreen && a_in.matchPbr;
		config.vertexColors = config.materials && a_in.matchScreen && a_in.matchVertexColor;
		config.treeVertexColors = config.vertexColors && a_in.matchScreen && a_in.matchTreeVertex;  // (53p)
		config.leafCopy = config.materials && a_in.matchScreen && a_in.matchLeafCopy;                // (53p)
		config.vertexNormals = a_in.smoothWorld;  // (fix54m F4) a change re-captures the scene
		return config;
	}

	std::uint32_t TerrainTint(const std::int8_t* a_colors)
	{
		double sum[3]{};
		for (std::uint32_t i = 0; i < 289; ++i)
			for (int c = 0; c < 3; ++c)
				sum[c] += static_cast<std::uint8_t>(a_colors[i * 3 + c]);
		std::uint32_t tint = 0xFF000000u;
		for (int c = 0; c < 3; ++c)
			tint |= static_cast<std::uint32_t>(std::clamp(std::lround(sum[c] / 289.0), 0l, 255l)) << (8 * c);
		return tint;
	}
}
