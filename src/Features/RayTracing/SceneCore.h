#pragma once

#include "Backend.h"

#include <functional>
#include <memory>
#include <unordered_map>
#include <vector>

namespace RayTracingShapeClass
{
	struct ShapeRecord;
}

/**
 * @brief (S1.1a, RT refactor) The Scene part's capture computations as functions of plain facts (no engine types).
 *
 * Everything the Scene and Characters services hand to the Backend -- chunk, alpha, object, terrain and wind geometry, cut-out records,
 * skin shapes, materials, the frame's instances, skin draws and bone matrices -- is computed here from values the engine side reads
 * (Scene.cpp / Characters.cpp: the RE reads, the scene-graph walk and the capture decisions stay there). tools\screplay compiles this very
 * file and feeds it the same facts read from a scene snapshot ("screplay scene"), so the CPU half of a captured scene can be replayed and
 * its Backend input compared with the recorded one (tools\screfrender\s11-definitions.md gate (b)).
 *
 * The moved code keeps its arithmetic statement for statement (the plugin's Release float options apply to both builds). The one engine
 * operation it re-implements is NiTransform * NiPoint3 (TransformPoint: CommonLib's ((rotate * p) * scale) + translate, left to right).
 */
namespace RayTracingSceneCore
{
	// ---- Plain engine values ----

	/// RE::NiTransform as values (rotate row-major).
	struct Xform
	{
		float rotate[3][3]{ { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };
		float translate[3]{};
		float scale = 1.0f;
	};
	/// RE::NiBound as values.
	struct Sphere
	{
		float center[3]{};
		float radius = 0.0f;
	};
	/// NiTransform::operator*(NiPoint3): ((rotate * p) * scale) + translate, each component left to right.
	inline void TransformPoint(const Xform& a_t, const float a_p[3], float o_out[3])
	{
		for (int r = 0; r < 3; ++r) {
			const float rotated = a_t.rotate[r][0] * a_p[0] + a_t.rotate[r][1] * a_p[1] + a_t.rotate[r][2] * a_p[2];
			o_out[r] = rotated * a_t.scale + a_t.translate[r];
		}
	}

	/// BSShaderProperty::EShaderPropertyFlag bits the capture reads.
	namespace ShaderFlag
	{
		inline constexpr std::uint64_t kSkinned = 1ull << 1;
		inline constexpr std::uint64_t kCastShadows = 1ull << 9;
		inline constexpr std::uint64_t kRefraction = 1ull << 15;
		inline constexpr std::uint64_t kOwnEmit = 1ull << 22;
		inline constexpr std::uint64_t kDecal = 1ull << 26;
		inline constexpr std::uint64_t kDynamicDecal = 1ull << 27;
		inline constexpr std::uint64_t kExternalEmittance = 1ull << 29;
		inline constexpr std::uint64_t kLODLandscape = 1ull << 33;
		inline constexpr std::uint64_t kLODObjects = 1ull << 34;
		inline constexpr std::uint64_t kTwoSided = 1ull << 36;
		inline constexpr std::uint64_t kVertexColors = 1ull << 37;
		inline constexpr std::uint64_t kVertexLighting = 1ull << 42;
		inline constexpr std::uint64_t kTreeAnim = 1ull << 61;
		inline constexpr std::uint64_t kHDLODObjects = 1ull << 63;
	}

	/// BSGraphics::VertexDesc (CommonLib VertexDesc.h): attribute offsets and the flag word.
	namespace Vertex
	{
		enum Attribute : std::uint32_t
		{
			kPosition = 0,
			kTexcoord0 = 1,
			kTexcoord1 = 2,
			kNormal = 3,
			kBinormal = 4,
			kColor = 5,
			kSkinning = 6,
			kLandData = 7,
			kEyeData = 8,
			kInstanceData = 9,
			kCount = 10
		};
		inline constexpr std::uint32_t VF_VERTEX = 1u << kPosition;
		inline constexpr std::uint32_t VF_UV = 1u << kTexcoord0;
		inline constexpr std::uint32_t VF_NORMAL = 1u << kNormal;
		inline constexpr std::uint32_t VF_COLORS = 1u << kColor;
		inline constexpr std::uint32_t VF_SKINNED = 1u << kSkinning;
		inline constexpr std::uint32_t VF_LANDDATA = 1u << kLandData;
		inline std::uint32_t Flags(std::uint64_t a_desc) { return static_cast<std::uint16_t>((a_desc & 0xFFFFFF0000000000ull) >> 44); }
		inline std::uint32_t Offset(std::uint64_t a_desc, std::uint32_t a_attribute) { return static_cast<std::uint32_t>((a_desc >> (4 * a_attribute + 2)) & 0x3C); }
		inline std::uint32_t Stride(std::uint64_t a_desc) { return static_cast<std::uint32_t>(a_desc & 0xF) * 4; }
	}

	// ---- Meshes (Scene::ReadMesh / PlaceVertices) ----

	struct RawMesh
	{
		std::vector<std::uint8_t> vertexBytes;
		std::vector<std::uint32_t> indices;
		std::uint32_t vertexCount = 0;
		std::uint32_t triangleCount = 0;
		std::uint32_t stride = 0;
		std::uint32_t positionOffset = 0;
		bool fullPrecision = false;
		std::uint32_t uvOffset = UINT32_MAX;      // (45h) half2 texcoord 0, when the mesh has one
		std::uint32_t colorOffset = UINT32_MAX;   // (45h) ubyte4 vertex colour, when the mesh has one
		std::uint32_t normalOffset = UINT32_MAX;  // (47l) ubyte4 normal, when the mesh has one
		std::uint32_t landOffset = UINT32_MAX;    // (48f) landscape blend weights (6 x unorm8 used), when the mesh has them
	};
	enum class MeshSkip : std::uint8_t
	{
		None,
		NoCpuData,
		BadData
	};
	/// The vertex layout of a_desc into o_mesh (stride, position offset and precision); BadData when it cannot be read.
	MeshSkip MeshLayout(std::uint64_t a_desc, RawMesh& o_mesh);
	/// o_mesh.indices from the engine's index copy (a_copy: triangleCount * 3 u16; null = none) or the landscape grid; then the counts and the
	/// texcoord / colour / normal / land offsets. Needs o_mesh.vertexBytes, stride and position set (MeshLayout + the vertex copy).
	MeshSkip MeshFinish(std::uint64_t a_desc, std::uint32_t a_vertexCount, std::uint32_t a_triangleCount, bool a_landscape, const std::uint16_t* a_copy, RawMesh& o_mesh);

	enum class Placement : std::uint8_t
	{
		Unchecked,  // no usable world bound
		Fits,
		Fixed,      // fitted only with the other position format
		Rejected    // fitted with neither: left out
	};
	struct PlaceResult
	{
		Placement placement = Placement::Unchecked;
		float primary = 0.0f, alternate = 0.0f;  // farthest vertex with the descriptor's format / the other one (when checked and over)
		bool full = false;                       // the position format used
	};
	/// (45e) Scene::PlaceVertices: the positions placed with a_world (minus the origin; a_local: as stored), after the placement check against a_bound.
	bool PlaceVertices(const std::uint8_t* a_bytes, std::uint32_t a_count, std::uint32_t a_stride, std::uint32_t a_positionOffset, bool a_fullPrecision, const Xform& a_world,
		const Sphere& a_bound, double a_originX, double a_originY, std::vector<float>& o_positions, bool a_local, PlaceResult& o_result);

	/// (53o) Vertex colours counted (the material colours the shape): Scene AddVertexColors' rule.
	bool VertexColored(bool a_hasLighting, std::uint64_t a_shaderFlags, std::uint32_t a_stride, std::uint32_t a_colorOffset, bool a_treeForced);
	void AddVertexColors(bool a_colored, const std::uint8_t* a_bytes, std::uint32_t a_stride, std::uint32_t a_colorOffset, std::uint32_t a_vertices, double io_sum[3],
		double& io_colored, double& io_plain);

	/// (45h) Per triangle corner: the vertex's half2 texcoord as stored (non-finite halves -> 0) and its vertex alpha (1 without a_vertexAlpha).
	void AlphaCorners(const RawMesh& a_mesh, bool a_vertexAlpha, std::vector<std::uint32_t>& o_alphaUV);
	/// The same for an arbitrary vertex block (characters: their own vertex copy and index list).
	void AlphaCorners(const std::uint8_t* a_bytes, std::uint32_t a_stride, std::uint32_t a_uvOffset, std::uint32_t a_colorOffset, bool a_vertexAlpha,
		const std::vector<std::uint32_t>& a_indices, std::vector<std::uint32_t>& o_alphaUV);

	// ---- Cut-outs (Scene::GetAlphaSource) ----

	/// What GetAlphaSource reads of a shape.
	struct AlphaFacts
	{
		bool hasLighting = false;
		bool hasAlphaProperty = false;
		std::uint16_t alphaFlags = 0;
		std::uint8_t alphaThreshold = 0;
		std::uint64_t shaderFlags = 0;
		bool hasRendererData = false;
		std::uint64_t vertexDesc = 0;
		bool sourceRead = false;  // ReadAlphaSource succeeded (diffuse texture and view, material read)
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* view = nullptr;
		float materialAlpha = 1.0f;
		float uv[4]{};
		bool textureHasAlpha = false;  // (47h) the texture format keeps an alpha channel (read only for blend-only shapes)
	};
	struct AlphaSource
	{
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* view = nullptr;
		RayTracingRT::AlphaMaterial material{};
		bool vertexAlpha = false;  // the Lighting shader multiplies the vertex colour's alpha in
	};
	bool AlphaTesting(std::uint16_t a_alphaFlags);
	bool AlphaBlending(std::uint16_t a_alphaFlags);
	/// NiAlphaProperty::TestFunction: 4 = greater, 6 = greater or equal.
	inline std::uint32_t AlphaTestFunction(std::uint16_t a_alphaFlags) { return (a_alphaFlags >> 10) & 7; }
	inline constexpr std::uint32_t kTestGreater = 4;
	inline constexpr std::uint32_t kTestGreaterEqual = 6;
	/// (47h) The format keeps an alpha channel (BC1 counts as none).
	bool FormatHasAlpha(DXGI_FORMAT a_format);
	bool AlphaSourceFrom(const AlphaFacts& a_facts, bool a_allowBlend, bool a_strictStatic, AlphaSource& o_source);

	// ---- Shared meshes, shapes ----

	struct MeshKey
	{
		const void* data = nullptr;  // BSGraphics::TriShape, shared by every copy of a mesh (replay: a stand-in identity)
		std::uint32_t vertices = 0;
		std::uint32_t triangles = 0;
		std::uint8_t kind = 0;  // (45h) 0 opaque, 1 alpha-tested, 2 alpha-tested with vertex alpha
		bool operator==(const MeshKey&) const = default;
	};
	struct MeshKeyHash
	{
		std::size_t operator()(const MeshKey& a_key) const noexcept
		{
			return std::hash<const void*>()(a_key.data) ^ (static_cast<std::size_t>(a_key.vertices) << 20) ^ a_key.triangles ^ (static_cast<std::size_t>(a_key.kind) << 40);
		}
	};
	struct SharedMesh
	{
		RayTracingRT::BlasHandle blas = RayTracingRT::kInvalidBlas;
		std::uint32_t users = 0;
		std::uint32_t triangles = 0;
		std::int8_t windAlpha = 0;  // (47l) 0 not looked at, 1 some vertex alpha > 0, -1 none (never sways)
	};
	using MeshShareMap = std::unordered_map<MeshKey, SharedMesh, MeshKeyHash>;

	/// Scene::ObjectShape without its engine pointer.
	struct ShapeState
	{
		MeshKey key;
		RayTracingRT::BlasHandle blas = RayTracingRT::kInvalidBlas;
		bool registered = false;  // in the caster filter
		bool ready = false;       // (45j) BLAS (and texture) ready: in the TLAS
		bool shown = false;       // (46g) handed off: in the TLAS and (unless Foliage Both) out of the cascades
		bool twoSided = false;    // (46g) drawn two-sided by the engine: its instance keeps triangle-cull-disable (beam rays cull)
		bool foliage = false;     // (45j) a vegetation cut-out (Foliage setting)
		// (45h) Alpha-tested: its texture and record (both released with the shape).
		bool alpha = false;
		RayTracingRT::AlphaTexture texture = RayTracingRT::kInvalidAlphaTexture;
		std::uint32_t info = RayTracingRT::kInvalidAlphaInfo;
		// (47l) Foliage sway. A candidate: tree-animated, with vertex colours and normals. (47n) Its own wind BLAS (within the sway
		// radius) replaces the frozen one in its instance once built (windReady, set by UpdateWind); the frozen BLAS stays its fallback.
		bool windCandidate = false;
		bool windNone = false;  // never sways (no vertex alpha, no wind BLAS possible)
		bool windReady = false;
		RayTracingRT::BlasHandle windBlas = RayTracingRT::kInvalidBlas;
		// (47n) Its transform the last time its instance was written (moving instances: RTAO's dynamic-occluder flag).
		mutable float lastWorld[12]{};
		mutable bool lastWorldValid = false;
		// (48f) Capture Materials: its material (diffuse texture + texcoord transform; kNoMaterial = none), released with the shape.
		std::uint16_t material = RayTracingRT::kNoMaterial;
	};

	/// The mesh of a shape when its shared BLAS is made: read (engine: ReadMesh; replay: the snapshot), then placed in its own space (PlaceVertices).
	struct MeshReader
	{
		std::function<bool(RawMesh& o_mesh)> read;
		std::function<bool(const RawMesh& a_mesh, std::vector<float>& o_local)> place;
	};

	/// (48f) The material inputs of a shape (ReadAlphaSource's texture / texcoord transform, ReadShapeEmission, IsTruePbr).
	struct MaterialFacts
	{
		bool hasLighting = false;
		bool sourceRead = false;
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* view = nullptr;
		float uv[4]{};
		RayTracingRT::MaterialEmission emission{};
		bool truePbr = false;
	};
	// ---- (S1.2, RT refactor section 3.1) One material acquisition policy ----
	// Every material the Scene part acquires goes through AcquireMaterial / AcquireTerrain below, with the row of kMaterialPolicies of the path
	// the shape is captured on. The rows are today's per-path choices, unchanged (pure move): statics and objects may carry the True PBR pad and
	// their whole emission; cut-outs never carry the pad, keep Lighting.hlsl's glow emission but not their own-emit product (48h) and ask for
	// the alpha-weighted texture copy with Leaf Colour Without Gaps (53p); characters carry neither emission nor pad (48g); terrain has its own
	// Backend entry (six layers, tint, the PBR landscape pad of 53o). Precedent: RTX Remix's LegacyMaterialDefaults (one documented default
	// table per legacy material kind in place of per-path code).

	/// The capture path a material is acquired for: the kind of the record the call site registers (ShapeRecord::kind), not a data class.
	enum class MaterialPath : std::uint8_t
	{
		Static = 0,     // cell chunk member (Kind::ChunkMember)
		Object = 1,     // opaque object shape: doors, items, trunks (Kind::Object)
		Cutout = 2,     // alpha-tested / 47h blend cut-out, cell or object (Kind::AlphaObject)
		Character = 3,  // skinned or rigid character part (Kind::Character)
		Terrain = 4,    // land quadrant (Kind::Terrain)
	};
	inline constexpr std::size_t kMaterialPathCount = 5;
	[[nodiscard]] const char* MaterialPathName(MaterialPath a_path);

	/// One row per path.
	struct MaterialPolicy
	{
		bool pbrPad;                // kMatPadPbr when True PBR materials are on and the shape is a True PBR material
		bool passEmission;          // the shape's emission goes with the call (false: none, a null emission)
		bool zeroOwnEmit;           // its own-emit product is cleared first
		bool weightedFromLeafCopy;  // the texture copy averages by alpha when Leaf Colour Without Gaps is on
	};
	inline constexpr MaterialPolicy kMaterialPolicies[kMaterialPathCount] = {
		{ true, true, false, false },    // Static
		{ true, true, false, false },    // Object
		{ false, true, true, true },     // Cutout
		{ false, false, false, false },  // Character
		{ false, false, false, false },  // Terrain (AcquireTerrain: the pad comes from the landscape read)
	};
	[[nodiscard]] constexpr const MaterialPolicy& PolicyFor(MaterialPath a_path) { return kMaterialPolicies[static_cast<std::size_t>(a_path)]; }

	/// The switches the policy reads (SceneConfig::pbrMaterials / leafCopy).
	struct MaterialSwitches
	{
		bool pbrMaterials = false;
		bool leafCopy = false;
	};
	/// What one shape asks for. emission / truePbr are read only where the row uses them.
	struct MaterialRequest
	{
		MaterialPath path = MaterialPath::Static;
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* view = nullptr;
		float uv[4]{};
		RayTracingRT::MaterialEmission emission{};
		bool truePbr = false;
	};
	/// The one Backend::AcquireMaterial call of every non-terrain path (the row of a_request.path).
	std::uint16_t AcquireMaterial(RayTracingRT::Backend& a_backend, const MaterialSwitches& a_switches, const MaterialRequest& a_request);
	/// The terrain row: Backend::AcquireTerrainMaterial.
	std::uint16_t AcquireTerrain(RayTracingRT::Backend& a_backend, const RayTracingRT::TerrainLayerSource& a_layers, std::uint32_t a_tint, std::uint32_t a_pad);
	/// The material path check (Diagnostics > Shape Records "self-check", screplay records.materialPathCheck): the path matches the record's
	/// kind; an edge-only opaque record (45g) is on the Static / Object row; a 47h blend cut-out on the Cutout row.
	[[nodiscard]] bool MaterialPathMatches(const RayTracingShapeClass::ShapeRecord& a_record, MaterialPath a_path);

	/// Scene::AcquireShapeMaterial after its engine reads (a_path: Static for cell chunk members, Object for object shapes; S1.2).
	std::uint16_t AcquireShapeMaterial(RayTracingRT::Backend& a_backend, bool a_materials, bool a_pbrMaterials, const MaterialFacts& a_facts,
		MaterialPath a_path = MaterialPath::Static);

	struct CaptureConfig
	{
		bool materials = false;
		bool vertexColors = false;
		bool treeVertexColors = false;
		bool leafCopy = false;
	};
	struct AlphaCaptureStats
	{
		std::uint32_t& failedMesh;
		std::uint32_t& failedTexture;
		std::uint32_t& failedRecord;
		std::uint64_t& meshTriangles;
		std::uint32_t& overBudget;
	};
	/// The vertex-colour inputs of a shape (AddVertexColors' engine reads).
	struct ColorFacts
	{
		bool hasLighting = false;
		std::uint64_t shaderFlags = 0;
	};
	/// (45h) Scene::CaptureAlphaShape after GetAlphaSource: the shared non-opaque BLAS (made from a_read when new), texture, record, material.
	/// a_emission: reads the shape's emission for its material (called only on success with materials on, as the engine read was). False: the shape's cut-out cannot be traced.
	bool CaptureAlphaShape(RayTracingRT::Backend& a_backend, MeshShareMap& io_meshes, const CaptureConfig& a_config, AlphaCaptureStats a_stats, const MeshKey& a_key,
		std::uint32_t a_triangleCount, bool a_allowNewMeshes, const MeshReader& a_read, const AlphaSource& a_source, const ColorFacts& a_colors,
		const std::function<RayTracingRT::MaterialEmission()>& a_emission, ShapeState& o_shape);
	/// (45e) The opaque half of Scene::CaptureObjectRef for one shape: its shared BLAS (made from a_read when new). False: left out.
	bool CaptureOpaqueMesh(RayTracingRT::Backend& a_backend, MeshShareMap& io_meshes, const CaptureConfig& a_config, std::uint64_t& io_meshTriangles, std::uint32_t& io_overBudget,
		const MeshKey& a_key, bool a_allowNewMeshes, const MeshReader& a_read, const ColorFacts& a_colors, MeshShareMap::iterator& o_mesh);
	/// (47l) A foliage-sway candidate: tree-animated with vertex colours and normals.
	bool WindCandidate(bool a_hasLighting, std::uint64_t a_shaderFlags, bool a_hasRendererData, std::uint64_t a_vertexDesc);

	// ---- Cell chunks (Scene::AppendShape / FlushStaged / CloseChunk) ----

	inline constexpr std::uint32_t kChunkTriangles = 131072;

	/// The chunk-building part of a captured cell (Scene::Cell derives from it).
	struct ChunkCell
	{
		// (46n) Chunks being filled: [0] one-sided shapes (and landscape), [1] two-sided shapes. A BLAS never mixes them, so
		// a one-sided window pane (Window Shadows Ultimate) keeps its face culling for the window-beam rays.
		std::unique_ptr<RayTracingRT::ChunkGeometry> current[2];
		std::vector<std::uint32_t> currentGeometries[2];  // indices into the cell's geometry list of the shapes in current[side]
		// (47u) Spatial Static Chunks: the whole cell's shapes, packed into chunks by place once the capture is complete.
		struct StagedShape
		{
			std::uint32_t geometry = 0;  // index into the cell's geometry list
			std::uint32_t firstVertex = 0, vertices = 0;
			std::uint32_t firstIndex = 0, indices = 0;  // into stageIndices (relative to the shape's first vertex)
			float lo[3]{}, hi[3]{};
			std::uint8_t side = 0;
			std::uint32_t firstTriangle = UINT32_MAX;  // (48f) into stageAttributes (kAttributeWords per triangle); UINT32_MAX = none
			double colorSum[3] = { 0.0, 0.0, 0.0 };    // (53o) vertex colours (ChunkGeometry::colorSum)
			double colorVertices = 0.0, plainVertices = 0.0;
		};
		bool spatial = false;  // captured with Spatial Static Chunks (fixed for the capture)
		std::vector<float> stagePositions;
		std::vector<std::uint32_t> stageIndices;
		std::vector<std::uint32_t> stageAttributes;  // (48f) Capture Materials: the staged shapes' attributes, packed with them
		std::vector<StagedShape> staged;
		std::vector<RayTracingRT::BlasHandle> blas;
		// (45f) Per BLAS: the shapes (indices into the cell's geometry list) it was made from (for the self-check).
		std::vector<std::vector<std::uint32_t>> chunkGeometries;
		std::vector<std::uint8_t> chunkTwoSided;  // (46g) per BLAS: two-sided shapes (keeps triangle-cull-disable); (46n) never mixed
	};
	/// (47u) 2D Morton code of a box centre in the cell, its height below.
	std::uint64_t MortonKey(const float a_lo[3], const float a_hi[3]);
	void CloseChunk(RayTracingRT::Backend& a_backend, ChunkCell& a_cell, int a_side);
	void FlushStaged(RayTracingRT::Backend& a_backend, ChunkCell& a_cell);
	/// Scene::AppendShape after ReadMesh / PlaceVertices / the material: the placed shape into the cell's chunk (or staged). a_backend null: a
	/// full chunk is not closed here (no gather Backend). a_colors null: vertex colours not counted (off, or landscape).
	void AppendPlaced(RayTracingRT::Backend* a_backend, ChunkCell& a_cell, std::uint32_t a_geometry, const RawMesh& a_mesh, const std::vector<float>& a_placed, int a_side,
		bool a_interior, bool a_attributes, std::uint16_t a_material, const ColorFacts* a_colors, bool a_treeVertexColors);

	// ---- Terrain (Scene::ReadTerrainQuad) ----

	/// The land arrays a quadrant falls back to (TESObjectLAND::LoadedLandData): heights[289], percents[289][6] (5 read), for this quadrant.
	struct LandQuad
	{
		const float* heights = nullptr;
		const std::int8_t (*percents)[6] = nullptr;
	};
	enum class TerrainQuadSource : std::uint8_t
	{
		Cpu,
		Heights,
		Failed
	};
	/// (48a) One landscape quadrant into the cell's terrain chunk: a_meshOk = the CPU vertex copy read and placed into a_placed (289 vertices).
	TerrainQuadSource TerrainQuad(int a_quad, bool a_meshOk, const RawMesh& a_mesh, std::vector<float>& io_placed, const LandQuad& a_land, bool a_hasShape, const Sphere& a_bound,
		double a_originX, double a_originY, bool a_materials, std::uint16_t a_material, RayTracingRT::ChunkGeometry& o_chunk);

	// ---- Wind (Scene::AcquireWind) ----

	/// The wind source of a mesh from its read and placed vertices (normals + vertex alpha). False: no vertex alpha (never sways).
	bool BuildWindGeometry(const RawMesh& a_mesh, const std::vector<float>& a_local, bool a_opaque, RayTracingRT::WindGeometry& o_geometry);

	// ---- The frame's instances (Scene::CollectInstances / AppendShapeInstance) ----

	/// AppendShapeInstance after its "drawn by the game" test. a_expected: the validation frame's expected box from a_bound.
	void AppendShapeInstance(const ShapeState& a_shape, RayTracingRT::InstanceCategory a_category, const Xform& a_world, std::uint32_t a_refID, bool a_expected,
		const Sphere& a_bound, const char* a_label, std::vector<RayTracingRT::Instance>& o_instances);
	/// One cell chunk's instance (the expected box is added by the caller on validation frames).
	RayTracingRT::Instance ChunkInstance(RayTracingRT::BlasHandle a_blas, double a_x, double a_y, bool a_twoSided);
	RayTracingRT::Instance TerrainInstance(RayTracingRT::BlasHandle a_blas, double a_x, double a_y);

	// ---- Configuration ----

	/// (45j) Foliage (leaves, bushes, plants with a cut-out): kept in the shadow map (and its
	/// screen-space contact shadows), ray traced with the cut-out instead, or both (min of the two).
	enum class FoliageMode : int
	{
		ShadowMap = 0,
		RayTraced = 1,
		Both = 2
	};

	/// (45j) Per kind of object: ray traced (true) or left to the shadow map + screen-space shadows.
	struct SceneConfig
	{
		bool buildings = true;        // statics, furniture, containers baked into the cell chunks (incl. edge-only cut-outs taken as opaque)
		bool objects = true;          // doors, activators, movable statics, lights, loose items
		bool trees = false;           // opaque parts of trees and plants (trunks, branches)
		FoliageMode foliage = FoliageMode::ShadowMap;  // vegetation cut-outs (leaves, bushes)
		bool cutouts = false;         // other cut-outs (fences, banners, grilles) traced with their cut-out
		bool cutoutAsOpaque = true;   // (45g) large one-sided edge-only cut-outs (roof tiles) as opaque
		// (46c) Interiors: Window Shadows Ultimate's window masks (alpha-tested shapes with a textures\masks\ texture: the
		// window pattern of its beams) traced with their cut-out whatever the Cut-outs setting (needs the alpha pipeline).
		bool windowMasks = false;
		// (47u) Spatial Static Chunks: a cell's statics packed into chunks by place (Morton order), one- and two-sided together outdoors.
		bool spatialChunks = false;
		// (48f) RT reflections, Capture Materials: per-triangle attributes and a material per shape / terrain quadrant are captured (RT Reflections not
		// Off and the switch on). A change re-captures the scene (as every other field).
		bool materials = false;
		// (49h) "Hair: Ignore Faint Strands in RT" (same switch): a kGreater alpha test keeps alpha > threshold (half an 8-bit step up), not
		// alpha >= threshold. A change re-captures the scene.
		bool strictAlpha = false;
		// (53o) Shading Matches Screen (RT reflections): "True PBR" -- materials / landscape quads record whether they are True PBR (and the PBR
		// landscape's layers are read from its own texture list); "Vertex Colour" -- each BLAS records its shapes' average vertex colour. Both
		// only with materials; a change re-captures the scene.
		bool pbrMaterials = false;
		bool vertexColors = false;
		// (53p) "Tree Vertex Colour": tree-anim shapes count their vertex colours even without the material flag (Lighting.hlsl defines VC for
		// TREE_ANIM). Only with vertexColors; a change re-captures the scene.
		bool treeVertexColors = false;
		// (53p) "Leaf Colour Without Gaps": cut-out shapes ask for an alpha-weighted texture copy. Only with materials.
		bool leafCopy = false;
		bool operator==(const SceneConfig&) const = default;
	};

	/// (S1.1a) What RayTracing::SceneConfigFromSettings reads: the settings and the Backend / runtime states they are gated by.
	struct SceneConfigInputs
	{
		bool buildings = true, objects = true, trees = false;
		int foliage = 0;
		bool cutouts = false;
		bool alphaAvailable = false;       // Backend::AlphaAvailable
		bool pointAlphaAvailable = false;  // Backend::PointAlphaAvailable
		bool pointLightsOn = false;        // RayTracing::PointLightsOn (setting and no automatic switch-off)
		bool interiorsOn = false;          // RayTracing::InteriorsOn (likewise)
		bool spatialChunks = false;
		bool materialsWanted = false;      // RayTracing::MaterialsWanted
		bool hairFaintStrands = false;
		bool matchScreen = false, matchPbr = false, matchVertexColor = false, matchTreeVertex = false, matchLeafCopy = false;
	};
	/// (45j) The scene configuration from the settings (the plugin's mapping; tools\screplay uses it with a snapshot's settings).
	SceneConfig SceneConfigFrom(const SceneConfigInputs& a_in);

	/// (48f) A landscape quadrant's tint for its terrain material: the average of its 289 vertex colours (a_colors: 289 x 3 bytes,
	/// LoadedLandData::colors[q]), 0xFF000000 | b << 16 | g << 8 | r.
	std::uint32_t TerrainTint(const std::int8_t* a_colors);
}
