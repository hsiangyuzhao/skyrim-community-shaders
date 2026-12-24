#pragma once

#include "PoseBound.h"  // (U1-1) a reused pose's displacement bound
#include "SceneCore.h"

#include <functional>
#include <string>
#include <vector>

/**
 * @brief (S1.1a, RT refactor) The Characters service's capture computations as functions of plain facts (no engine types): a shape's skin
 * geometry, cut-out record and material (Characters::Capture after its classification), the bone matrices (ReadBoneMatrices) and a frame's
 * skin draw (CollectDraws). Characters.cpp reads the facts from the engine; tools\screplay reads them from a scene snapshot. See SceneCore.h.
 */
namespace RayTracingCharacterCore
{
	using RayTracingSceneCore::Sphere;
	using RayTracingSceneCore::Xform;

	/// One bone of a shape: its node's world transform and the skin's skin-to-bone transform (rigid shapes: the shape itself, identity).
	struct BoneFacts
	{
		bool present = false;  // the bone node exists (a skin may list bones its model does not have: the game skips them)
		bool hand = false;     // (R2) a hand or finger bone, by its name
		Xform world;
		Xform skinToBone;
	};
	/// (46m) Bone world * skin-to-bone for every bone, translation relative to a_origin (12 floats each, row-major 3x4; zero for a bone that is not
	/// there). False: a value is out of range.
	bool BoneMatrices(const BoneFacts* a_bones, std::size_t a_count, const double a_origin[3], float* o_out);

	/// One skin partition (NiSkinPartition::Partition).
	struct PartitionFacts
	{
		std::uint16_t numBones = 0;
		std::vector<std::uint16_t> palette;  // its bone palette (empty: none or unreadable)
		std::uint32_t triangles = 0;
		bool hasBuffer = false;   // buffData
		bool visible = true;      // (BSDismemberSkinInstance) drawn
		bool bufferRead = false;  // its BSGraphics::TriShape copied and with a CPU index copy
		bool indicesRead = false; // that index copy read
		std::vector<std::uint16_t> indices;
	};

	/// What Characters::Capture reads of a shape after its classification (the shader rules, hair / physics / tiny part decisions).
	struct SkinFacts
	{
		bool skinned = false;
		bool world = false;    // of a world object (a BLAS of its own, a world cut-out record), not of a character
		bool dynamic = false;  // BSDynamicTriShape (FaceGen: morphed positions)
		// Skinned: the skin instance's refs and partitions.
		bool refsRead = false;
		std::uint32_t partitionCount = 0;
		std::uint32_t boneCount = 0;
		bool partitionsRead = false;  // the partition array copied and partition 0 has a buffer
		bool buffer0Read = false;     // partition 0's BSGraphics::TriShape copied
		// Rigid: the shape's renderer data.
		bool hasRendererData = false;
		std::uint64_t vertexDesc = 0;
		bool hasRawVertices = false;
		std::uint32_t vertexCount = 0;
		bool vertexCopyRead = false;      // the CPU vertex copy (vertexCount * stride bytes) read
		std::vector<std::uint8_t> bytes;  // ... it
		bool morphedRead = false;         // dynamic: the morphed positions (4 floats per vertex) read
		std::vector<float> morphed;
		std::vector<std::uint32_t> heldNormals;  // (54k) tools\screplay only (empty in the game): the normals the backend held (snapshot "heldRest"), instead of ones made here
		std::vector<PartitionFacts> partitions;
		std::uint32_t rigidTriangles = 0;
		bool rigidHasIndexData = false;
		bool rigidIndicesRead = false;
		std::vector<std::uint16_t> rigidIndices;
		bool boneListRead = false;     // skinned: the bone node and bone data arrays copied
		std::vector<BoneFacts> bones;  // skinned: the skin's bones; rigid: one, the shape itself
		Sphere shapeBound, rootBound;
		double origin[3]{};  // the actor root's world translation
		// Material and cut-out.
		bool hasLighting = false;
		std::uint64_t shaderFlags = 0;
		bool alphaTested = false;
		std::uint16_t alphaFlags = 0;
		std::uint8_t alphaThreshold = 0;
		bool alphaRead = false;  // ReadAlpha: the diffuse texture, view and material read
		ID3D11Texture2D* texture = nullptr;
		ID3D11ShaderResourceView* view = nullptr;
		float materialAlpha = 1.0f;
		float uv[4]{};
		// The classification's decisions the capture uses (legacy column in S1.1b).
		bool hair = false;
		std::uint8_t partClass = 0;
		// (F6-3) The material's feature (BSShaderMaterial::Feature, kNone 0 when unreadable) as the capture read it (Characters::Capture: the read
		// its classification made). The skin bit is decided from it at capture, never from the shape's record: the game fills the record's facts
		// only when the record is completed later (CompleteRecords, on demand).
		int materialFeature = 0;
	};
	struct SkinConfig
	{
		bool strictAlpha = false;
		bool materials = false;
		bool keepRest = false;  // (53k) Update in Place with Refresh: skinned shapes keep their rest vertices on the CPU
		// (54j) The stored vertex bone indices name the skin's bones directly, for every partition and vertex format: the game has one setter
		// (BSShader's NiBoneMatrixSetterI, SE 1.5.97 +131F630; every shader's vtable has it) that binds the whole skin's matrices once per skin
		// instance, NiSkinPartition::LoadBinary uploads the file's vertex block unchanged, and Skinned.hlsli indexes with the stored bytes. A
		// partition's own bone list is only loaded, never applied. False = before 54j: that list first, accepted by the loose placement check.
		bool skinWideBones = true;
		bool tessHeads = false;  // (54n E) Characters: Smooth Coarse Heads in RT (Phong 1->4): head / face parts ask for SkinGeometry::tessRequest
		// (54o E2b) "Characters: Face Normals Follow Expressions": face parts ask for SkinGeometry::faceNormals (normals rebuilt from their own
		// positions, crease-split, at creation and on every rest update); a smoothed head's request is then kTessRequestFresh (its Phong copy
		// welded with the crease too). Off: 54n.
		bool faceNormals = true;
	};
	/// (S1.1a) The Characters config CaptureSkin uses, from its setters' values (RayTracing.cpp: materials = MaterialsWanted() and Reflections
	/// Character Materials; strictAlpha = Hair: Ignore Faint Strands; inPlace / refreshShapes = Update in Place / Refresh Shapes).
	inline SkinConfig SkinConfigFrom(bool a_strictAlpha, bool a_materials, bool a_inPlace, bool a_refreshShapes, bool a_skinWideBones = true, bool a_tessHeads = false, bool a_faceNormals = true)
	{
		return SkinConfig{ a_strictAlpha, a_materials, a_inPlace && a_refreshShapes, a_skinWideBones, a_tessHeads, a_faceNormals };
	}
	/// (53k) Keep Materials When Characters Refresh: the shape this one replaces (valid: a content-only re-capture of a live shape).
	struct InheritFacts
	{
		bool present = false;
		std::uint16_t material = RayTracingRT::kNoMaterial;
		std::uint64_t signature = 0;
		std::uint32_t triangles = 0;
		RayTracingRT::SkinHandle handle = RayTracingRT::kInvalidSkin;
	};
	struct SkinStats
	{
		std::uint32_t& skipNoCpuData;
		std::uint32_t& skipBadData;
		std::uint32_t& skipGeometryType;
		std::uint32_t& dynamicShapes;
		std::uint32_t& skipPlacement;
		std::uint32_t& paletteMode;
		std::uint32_t& globalMode;
		std::uint32_t& refreshKeptMaterial;
		std::uint32_t& skipAlphaFailed;
		std::uint32_t& skipBackend;
	};
	/// The placement check's numbers when it left the shape out (the caller's log).
	struct PlacementFailure
	{
		std::uint32_t bones = 0, partitions = 0, vertices = 0, samples = 0;
		std::uint32_t outside[2]{ UINT32_MAX, UINT32_MAX };
		float shapeRadius = 0.0f, rootRadius = 0.0f;
	};
	struct SkinLog
	{
		std::function<void(const char*)> other;               // "left to the shadow map: <what>"
		std::function<void(const std::string&)> alpha;        // (53az) "alpha unreadable: <reason>"
		std::function<void(const PlacementFailure&)> placement;
	};
	enum class SkinResult : std::uint8_t
	{
		Captured,
		Skipped,           // left out (SkinOut::why); nothing held
		AlphaRecordFailed  // the shape was created but its texture / record failed: the caller releases o_out's handles (ReleaseShape)
	};
	struct SkinOut
	{
		RayTracingSceneTable::Why why = RayTracingSceneTable::Why::None;  // Skipped / AlphaRecordFailed: the reason
		RayTracingRT::SkinHandle handle = RayTracingRT::kInvalidSkin;
		std::uint16_t material = RayTracingRT::kNoMaterial;
		bool alpha = false;
		RayTracingRT::AlphaTexture texture = RayTracingRT::kInvalidAlphaTexture;
		std::uint32_t info = RayTracingRT::kInvalidAlphaInfo;
		std::uint32_t vertices = 0;
		std::uint32_t triangles = 0;
		std::uint32_t remappedVertices = 0;  // (54j) drawn vertices the old and the new bone rule read differently (whichever is in use)
		bool grouped = false;
		bool hand = false;  // (R2) more than half of its drawn skin weight is on hand / finger bones
		std::vector<float> matrices;
		double origin[3]{};
		// (S1.1b) Capture-time hair twins: the rest positions the Backend's per-frame rule samples (kHairTwinSamples; cut-outs only).
		float twinSamples[RayTracingRT::kHairTwinSamples * 3]{};
		bool twinSamplesOk = false;
		// (U1-1) The box of the rest positions given to the Backend (min x y z, max x y z): PoseDisplacementBound's domain.
		float restBox[6]{};
		bool restBoxOk = false;
		// (54r F1) max |S - 1| over the drawn vertices (S: the sum of the four raw half weights the raster blends with; 0: rigid, or every S is 1)
		// and the drawn vertices left out of it (positive weight sum <= 1e-6: the trace takes weights[0] = 1, the raster's point is degenerate).
		float weightErr = 0.0f;
		std::uint32_t weightDegenerate = 0;
		// (F2-D) The shape is skin: THE skin classification (ShapeClassify.h IsSkinMaterial of the captured material feature, SkinFacts), decided here once;
		// the version entries carry it to the receiving surface's entry (SurfaceHit kSurfSkin: "is it skin" is the found triangle's).
		bool skin = false;
	};
	// (U1-1) PositionBox / PoseDisplacementBound (a reused pose's displacement bound): PoseBound.h, included above.
	/// Characters::Capture from the vertex data on: positions, indices of the visible partitions, weights, the placement check, normals,
	/// texcoords and material, the cut-out, CreateSkinShape / AcquireAlphaTexture / CreateSkinAlphaInfo.
	/// a_record: the shape's record (built before the capture): its kind's row of the one material policy decides the material (S1.2).
	SkinResult CaptureSkin(RayTracingRT::Backend& a_backend, const SkinFacts& a_facts, const SkinConfig& a_config, const InheritFacts& a_inherit, std::uint64_t a_signature,
		const RayTracingShapeClass::ShapeRecord& a_record, SkinStats a_stats, const SkinLog& a_log, SkinOut& o_out);

	/// What CollectDraws reads of a captured shape and its actor.
	struct DrawShape
	{
		RayTracingRT::SkinHandle handle = RayTracingRT::kInvalidSkin;
		const std::vector<float>* matrices = nullptr;
		std::size_t boneCount = 0;
		bool drawable = false;
		bool alpha = false;
		std::uint32_t info = RayTracingRT::kInvalidAlphaInfo;
		bool grouped = false;
		double origin[3]{};
		std::uint16_t material = RayTracingRT::kNoMaterial;
		std::uint8_t partClass = 0;
		const char* name = nullptr;
		RayTracingRT::SkinHandle replacedBy = RayTracingRT::kInvalidSkin;
		std::uint32_t rank = 0;   // SkinDraw::rank
		bool reuse = false;
		bool world = false;    // of a world object
		bool carried = false;  // (R2) drawn in its character's carried group (hands, held items)
		// (U1-1) SkinDraw's deformation version (Backend.h): the producer's frame, the frame the matrices were read, the frame the rest positions
		// were last known to be the game's, and (reuse) the bound of the held pose against this frame's read (< 0: unknown).
		std::uint32_t frame = 0, poseFrame = 0, morphFrame = 0;
		float poseBound = -1.0f;
		float morphBound = -1.0f;  // (54r F3) SkinDraw::morphBound (skinned units; meaningful when morphFrame is not frame)
	};
	struct DrawActor
	{
		std::uint32_t serial = 0;
		double origin[3]{};
	};
	/// (R2, specs\spec-r1-r2.md) The carried group of a character: its own merged BLAS and instance, key ^ kCarriedKey (Visibility.hlsli), so a light
	/// the character carries skips its hand and the held item by identity. Keys are small (Characters::Owners, 1..): bit 23 is free.
	inline constexpr std::uint32_t kCarriedKey = 0x800000u, kCarriedGroup = 0x80000000u;
	/// CollectDraws' add: one shape's draw (and its bones unless reused). Nothing for an undrawable shape.
	void AddDraw(const DrawShape& a_shape, const DrawActor& a_actor, bool a_npc, std::uint32_t a_owner, std::vector<RayTracingRT::SkinDraw>& o_draws, std::vector<float>& o_bones);
}
