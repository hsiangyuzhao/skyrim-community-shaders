#pragma once

// (S1.4a C4) Merged skinning exists (screplay's --switch mergedSkin tests for it); 2 = with the fix-SF3 state (MergedSkinStatus).
#define RT_BACKEND_MERGED_SKIN 2
// (S3.1a C5) Count Unanswered Lights exists (SetCountUnanswered; screplay's --switch countUnanswered tests for it).
#define RT_BACKEND_COUNT_UNANSWERED 1

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <d3d11_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include "Utils/FrameTrace.h"  // (46p) VramOwner, RtPrepWork
#include "MaterialAttributes.h"  // (48f) kNoMaterial, attribute layout
#include "RayProbe.h"           // (53z) the debug tools' probe capture
#include "CharacterVertexNormals.h"  // (54o E2c) SkinShape::faceTopology
#include "BackendRecord.h"      // (54c) the fidelity pair's recorder seam
#include "CharacterNormalsLayout.h"  // (S1.2) the published skinned-normals buffer's layout
#include "ScheduleSteps.h"        // (S3.3) the named timestamp layout (Schedule::TsLayout)

/**
 * @brief (45, RT prototype) The ray tracer's own D3D12 side: device, queue, BLAS/TLAS, trace pass.
 *
 * Interop follows Upscaling/NeuralRendering/D3D12Interop.cpp: textures are created on D3D11 with
 * NT shared handles and opened on D3D12, and one shared fence orders the two queues -- D3D11
 * signals, the D3D12 queue waits on the GPU, D3D12 signals, the D3D11 queue waits on the GPU.
 * The CPU never waits for the GPU: when every command context is still in flight the frame's
 * trace is skipped (counted in stats) instead.
 *
 * Note: D3D12CreateDevice returns one device object per adapter and process, so "our" device is
 * the same object Streamline / DLSS-G and Neural Rendering use; everything of ours on it (queue,
 * lists, fence, resources) is separate. The device is created on first use, never with Ray
 * Tracing off.
 *
 * Render thread only.
 */
namespace RayTracingRT
{
	using Microsoft::WRL::ComPtr;

	/// (50d) The D3D12 root signature budget (64 DWORDs: root constants = their count, root descriptor = 2, descriptor table = 1).
	/// Every root signature of the backend states its layout here and static_asserts it fits, and that its parameter array has
	/// exactly that many entries (50b broke the point trace by adding a root SRV to a signature already at 64).
	struct RootSignatureBudget
	{
		std::uint32_t constants;    // 32-bit root constants (one parameter when non-zero)
		std::uint32_t descriptors;  // root SRV / UAV / CBV
		std::uint32_t tables;       // descriptor tables
		[[nodiscard]] constexpr std::uint32_t Dwords() const { return constants + 2u * descriptors + tables; }
		[[nodiscard]] constexpr std::uint32_t Parameters() const { return (constants ? 1u : 0u) + descriptors + tables; }
	};
	inline constexpr std::uint32_t kMaxRootSignatureDwords = 64;

	/// Triangles of one BLAS, positions relative to the owner's origin (a cell corner).
	struct ChunkGeometry
	{
		std::vector<float> positions;  // xyz
		std::vector<std::uint32_t> indices;
		/// (45h) Alpha-tested mesh: two uints per triangle corner, in index order (x = the vertex's
		/// half2 texcoord as stored by the engine, y = its vertex alpha as float bits). Non-empty =
		/// the BLAS geometry is non-opaque and its triangles are tested against their cut-out.
		std::vector<std::uint32_t> alphaUV;
		/// (48f) RT reflections, Capture Materials: kAttributeWords uints per triangle in index order (MaterialAttributes.h). Empty = none
		/// (every BLAS before 48f, and every BLAS while RT Reflections is Off or Capture Materials is off). Kept in their own buffer for the
		/// BLAS's life (Backend::CreateBlas); a wrong size is ignored (no attributes).
		std::vector<std::uint32_t> attributes;
		/// (fix54m F4) The captured vertex normals, one octahedral snorm16 x 2 word per vertex (WorldSurfaceLayout::OctEncode) in the positions'
		/// space; 0 = the vertex has none. Empty = none captured (terrain, the wind copies, recordings before fix54m). Read by CreateBlas only
		/// (opaque BLASes: WorldSurfaceLayout::BuildBlock), never kept past it.
		std::vector<std::uint32_t> normals;
		/// (53o) Shading Matches Screen: Vertex Colour. The vertex colours of the shapes in it (sum over vertices of shapes the Lighting shader
		/// colours: kVertexColors), and the vertices of shapes it does not colour (white). Nothing added = unknown (white).
		double colorSum[3] = { 0.0, 0.0, 0.0 };
		double colorVertices = 0.0;
		double plainVertices = 0.0;
		/// (53o) The average as RGB8 | 1 << 24 (InstanceAttrs.w; TraceReflectCS), 0 = none.
		[[nodiscard]] std::uint32_t AverageColor() const
		{
			if (colorVertices <= 0.0)
				return 0u;
			const double total = colorVertices + plainVertices;
			std::uint32_t packed = 1u << 24;
			for (int c = 0; c < 3; ++c) {
				const double v = (colorSum[c] + plainVertices) / total;
				packed |= static_cast<std::uint32_t>(std::clamp(std::lround(v * 255.0), 0l, 255l)) << (8 * c);
			}
			return packed;
		}
		[[nodiscard]] std::uint32_t Triangles() const { return static_cast<std::uint32_t>(indices.size() / 3); }
		[[nodiscard]] std::uint32_t Vertices() const { return static_cast<std::uint32_t>(positions.size() / 3); }
		[[nodiscard]] bool Opaque() const { return alphaUV.empty(); }
	};

	using BlasHandle = std::uint32_t;
	inline constexpr BlasHandle kInvalidBlas = UINT32_MAX;

	// (45h) Alpha-tested casters: a texture registered for the any-hit test, and the per-shape
	// record (texture, threshold, texcoord transform) the shader finds through the instance ID.
	using AlphaTexture = std::uint32_t;
	inline constexpr AlphaTexture kInvalidAlphaTexture = UINT32_MAX;
	inline constexpr std::uint32_t kInvalidAlphaInfo = UINT32_MAX;

	/// (47q) Captured alpha corners (ChunkGeometry::alphaUV layout, 6 uints per triangle) to the traced record (4 uints per triangle:
	/// uv0, uv1, uv2, the three vertex alphas in 8 bits each). False = the size does not match a_triangles.
	bool PackAlphaCorners(std::vector<std::uint32_t>& a_corners, std::uint32_t a_triangles);
	/// (R7, spec-r6-r8 3.1) A cut-out mesh's texel density before PackAlphaCorners: median over its triangles of sqrt(texcoord area / area), texcoords
	/// per mesh unit (0 = none measurable). BackendAlpha.cpp.
	struct ChunkGeometry;
	float MedianTexelDensity(const ChunkGeometry& a_geometry);

	struct AlphaMaterial
	{
		float threshold = 0.5f;   // pass when alpha >= threshold (0-1)
		float alphaScale = 1.0f;  // material alpha
		float uvTransform[4] = { 0.0f, 0.0f, 1.0f, 1.0f };  // offset xy, scale zw
		std::uint32_t flags = 0;  // (53af) AlphaInfoGpu::flags: kAlphaFlagHair | kAlphaFlagGreater | raster threshold (0-255) << 8
	};
	// (53af) AlphaMaterial::flags (Visibility.hlsli kAlphaFlag*): the shape is hair class (the 53z part class; the own-hair caster rule's "Hair
	// Only"), its raster alpha test is "greater" (else greater-or-equal), and bits 8 - 15 its raster threshold (stochastic own-hair alpha).
	inline constexpr std::uint32_t kAlphaFlagHair = 1u;
	inline constexpr std::uint32_t kAlphaFlagGreater = 2u;
	inline constexpr std::uint32_t kAlphaFlagCharacter = 4u;  // (53az) a character's record (Visibility.hlsli kAlphaFlagCharacter)
	inline constexpr std::uint32_t kAlphaFlagShadowTwin = 8u;  // (54e, from 53bb) Visibility.hlsli kAlphaFlagShadowTwin: the dropped copy of a coincident hair pair (Hair Density Counted Once)
	// (54e) The rules word (trace Params.y >> 10) bit 7: Visibility.hlsli g_visBb kVisBbTwin (53bb layout: bits 7 - 11, of which 54e ports bit 7 only). Set by the
	// Backend itself (FrameInput::hairTwinPolicy), never by RayTracing::Settings::RulesWord (bits 0 - 6).
	inline constexpr std::uint32_t kRulesBbTwin = 128u;
	inline constexpr std::uint32_t kHairTwinSamples = 16;  // (54e) Characters.h kContentSamples (the 53bb coincidence test samples)
	inline constexpr std::uint32_t kBodyPoints = 1024;    // (R7) SkinShape::bodyPoints: rest positions kept per opaque character shape
	inline constexpr std::uint32_t kAlphaFlagRasterShift = 8u;
	// (R3 / R4, specs\spec-r3-r5.md section 1.2) The alpha material rule's bits of AlphaInfoGpu::flags (Visibility.hlsli VisLayerT). Written by the
	// Backend only while the record's family is on (FrameInput::alphaRules: hair records R3, other character records R4); with it off every bit of
	// kAlphaRuleBits is 0 and the shaders take the old branch. Bits 4 - 5 of AlphaMaterial::flags are the capture's input: the mode the shape's
	// material composes (0 = unknown: recordings made before R3; taken as test only); they are never uploaded as given.
	inline constexpr std::uint32_t kAlphaModeShift = 4u, kAlphaModeMask = 0x30u;
	inline constexpr std::uint32_t kAlphaModeTest = 1u, kAlphaModeBlend = 2u, kAlphaModeTestBlend = 3u;  // 2: blend only, or blend with test ALWAYS
	inline constexpr std::uint32_t kAlphaFlagSheer = 64u;          // a blended garment (status and debug views)
	inline constexpr std::uint32_t kAlphaOpaqueAboveShift = 16u;  // bits 16 - 23: opaque where alpha >= this / 255 (a test-only draw copy folded in; 0 none)
	inline constexpr std::uint32_t kAlphaDensityShift = 24u;      // bits 24 - 31: round(8 log2(texcoords per unit)) + 128 (0 unknown: 128 u per texture)
	inline constexpr std::uint32_t kAlphaRuleBits = 0xFFFF00F0u;   // mode, sheer, spare, opaqueAbove, density
	inline constexpr std::uint32_t kAlphaRuleHair = 1u, kAlphaRuleClothing = 2u;  // FrameInput::alphaRules: R3, R4
	// (R7, specs\spec-r6-r8.md 3.1 / 3.2) "New Rules: Foliage and Fur": FrameInput::alphaRules bits 2 (world cut-outs: the raster's own test, texel
	// density, 64 tests) and 3 (fur shell groups). Bit 7 of AlphaInfoGpu::flags (RayLibAlpha.hlsli kRLAlphaR7) marks the record; on a world record
	// bits 24 - 31 carry its density; on a character record bit 3 = a shell that never blocks, bit 6 = the innermost shell, solid. Written by
	// ApplyAlphaRules only while the family runs: 0 = the old arm.
	inline constexpr std::uint32_t kAlphaRuleWorld = 4u, kAlphaRuleFur = 8u;
	inline constexpr std::uint32_t kAlphaFlagR7 = 128u;
	inline constexpr std::uint32_t kAlphaFlagR7Solid = 64u;

	struct AlphaStats
	{
		std::uint32_t texturesFallback = 0;  // 256x256 alpha copies
		std::uint32_t texturesPending = 0;   // alpha copies not made yet
		std::uint64_t layersFull = 0;        // copy layers full: shape not ray traced
		std::uint64_t uvFull = 0;            // texcoord buffer full: shape not ray traced
		std::uint64_t infosFull = 0;
		std::uint32_t infos = 0;             // live per-shape records
		std::uint32_t instancesLastFrame = 0;
		std::uint64_t uvBytesUsed = 0;
		std::uint64_t uvBytes = 0;           // texcoord buffer (allocated on first use)
		std::uint64_t layerBytes = 0;        // 256x256 copy layers (allocated on first use)
		std::uint64_t infoBytes = 0;         // per-context upload copies of the records
	};

	// (45i) Skinned characters: a shape's vertices in the mesh's own space with their bone indices
	// and weights, skinned every frame on our queue (SkinCharactersCS) into a vertex buffer whose
	// BLAS is refit (ALLOW_UPDATE / PERFORM_UPDATE) and rebuilt now and then.
	struct SkinVertex
	{
		float position[3];
		std::uint32_t bones;  // 4 x u8 bone index (into the shape's bone list)
		float weights[4];     // normalized
	};
	static_assert(sizeof(SkinVertex) == 32);

	struct SkinGeometry
	{
		std::vector<SkinVertex> vertices;
		std::vector<std::uint32_t> indices;
		std::vector<std::uint32_t> alphaUV;  // as ChunkGeometry::alphaUV (alpha-tested parts: hair)
		// (48g) Capture Materials: kAttributeWords per triangle (MaterialAttributes.h: corner texcoords, no face normal: the trace faces the
		// ray), kept in the attribute buffer for the shape's life. Empty = none.
		std::vector<std::uint32_t> attributes;
		// (53v) Smooth-Surface Ray Start: one octahedral snorm16 x 2 unit normal per vertex (the mesh's own space; skinned with the positions).
		// Uploaded after the rest vertices; empty (or the wrong size) = none (the shape has no smooth start).
		std::vector<std::uint32_t> normals;
		std::uint32_t boneCount = 0;
		// (46m) Merge Character Parts: an opaque shape traced only inside its character's merged BLAS (SkinDraw::group);
		// it gets no BLAS of its own.
		bool grouped = false;
		// (53k) Keep Materials When Characters Refresh: a content-only re-capture of this live shape takes over its attribute range (same
		// triangle count; attributes left empty: nothing uploaded). Character Refresh: Update in Place: the rest vertices stay on the CPU after
		// the upload (UpdateSkinRest re-uploads them with new positions).
		std::uint32_t inheritAttr = UINT32_MAX;  // a SkinHandle (declared below)
		bool keepRest = false;
		// (54n E) "Characters: Smooth Coarse Heads in RT (Phong 1->4)": the capture asks for the ray-traced copy of a head / face part to be
		// Phong-tessellated (Boubekeur & Alexa 2008, alpha 3/4, each triangle into 4) with its vertex normals recomputed on the denser mesh.
		// The Backend grants it only to an opaque shape with normals whose median edge (rest pose) is longer than kSkinTessMinMedianEdge, decided
		// once here at creation (never by camera distance). Recorded (BackendRecord tag 2) only when set: streams without it are unchanged.
		// (54o E2d) The value: kTessRequestPhong (54n: the dense copy welded by position, its normals summed on the GPU) or kTessRequestFresh
		// (a face part with Characters: Face Normals Follow Expressions on: welded by the builder's crease clusters and recomputed on the GPU by
		// the same shared rule, Shaders/VertexNormalRule.hlsli; SkinTessCS row flag 2).
		std::uint8_t tessRequest = 0;
		static constexpr std::uint8_t kTessRequestPhong = 1, kTessRequestFresh = 2;
		// (54o E2c) "Characters: Face Normals Follow Expressions": a face part (morphed positions read at capture). Its vertex normals are the one
		// builder's (CharacterVertexNormals.h, crease rule: welded by position, clustered by a 60 degree crease angle, area-weighted) from its
		// own positions, at capture, at creation and on every UpdateSkinRest (Sync Faces Every Frame / Update in Place), uploaded with the positions,
		// so expressions, phonemes and blinks move the normals too; the bones then turn them as any skinned normal. Recorded (BackendRecord
		// tag 3) only when set: streams without it are unchanged.
		bool faceNormals = false;
		// (54r F1) The weight term (CharacterCore CaptureSkin, the one place): max |S - 1| of the drawn vertices (the raster's raw half weight sum S)
		// and the drawn vertices left out of it (degenerate weights). Static for the shape's life; the version entries carry it (SkinVersion).
		float weightErr = 0.0f;
		std::uint32_t weightDegenerate = 0;
		// (F2-D) The shape is skin (CharacterCore CaptureSkin: ShapeClassify.h IsSkinMaterial, the one classification). Static; the version
		// entries carry it (SkinVersion, CHAR_VERSION_SKIN_BIT). Recorded (BackendRecord tag 5) only when set.
		bool skin = false;
		[[nodiscard]] std::uint32_t Triangles() const { return static_cast<std::uint32_t>(indices.size() / 3); }
		[[nodiscard]] std::uint32_t Vertices() const { return static_cast<std::uint32_t>(vertices.size()); }
		[[nodiscard]] bool Opaque() const { return alphaUV.empty(); }
	};

	using SkinHandle = std::uint32_t;
	inline constexpr SkinHandle kInvalidSkin = UINT32_MAX;

	/// One skinned shape in this frame's TLAS: its bones are FrameInput::skinBones[boneOffset ..]
	/// (12 floats each: row-major 3x4, translation relative to x, y, z).
	struct SkinDraw
	{
		SkinHandle shape = kInvalidSkin;
		double x = 0.0, y = 0.0, z = 0.0;
		std::uint32_t boneOffset = 0;
		std::uint32_t alphaInfo = UINT32_MAX;  // alpha-tested parts: the record (CreateSkinAlphaInfo)
		bool npc = false;    // (45l) not the player: instance mask kNpcMask
		std::uint32_t owner = 0;  // (46e) the character's key (InstanceContributionToHitGroupIndex, 24 bits): point lights it carries skip it
		bool reuse = false;  // (45l) not skinned / refit this frame: last frame's BLAS (x / y / z = the origin it was skinned at)
		// (46m) Merge Character Parts: the character's key (0 = a BLAS of its own). Every draw of one group has the same
		// x / y / z, npc and owner; the group's opaque shapes are one BLAS (one geometry each), one TLAS instance.
		std::uint32_t group = 0;
		std::uint16_t material = kNoMaterial;  // (48g) Capture Materials: the shape's material (its diffuse texture; per NPC for faces)
		// (53k) Character Refresh: a retiring shape's replacement: the merged BLAS leaves this draw out once that shape is uploaded (one merged
		// build for the change, not one now and one when this shape is released). kInvalidSkin = none.
		SkinHandle supersededBy = UINT32_MAX;
		// (53z) Diagnostics: the shape's part class (RayProbe::PartClass; the debug variants' class table) and geometry name (the Ray Probe's
		// shape names; the engine's pooled string, copied only on a probe frame). Read only while a 53z tool is on.
		std::uint8_t partClass = 0;
		const char* name = nullptr;
		// (U1-1) The deformation version the producer knows of this draw (Characters; 0 = unknown). frame: the producer's frame counter of this draw
		// list (the same in every draw of a frame). poseFrame: the frame its bone pose was read from the game -- the uploaded bones' (not reused), or
		// the pose the producer takes the Backend to hold (reuse). morphFrame: the last frame the rest positions the Backend was given were known to
		// equal the game's (a face whose sync waits, a shape whose refresh waits: an older frame). poseBound (reuse only): an upper bound, in units,
		// of how far any vertex of the shape lies from where this frame's pose would put it (0: a bit-identical pose; < 0: unknown).
		std::uint32_t frame = 0;
		std::uint32_t poseFrame = 0;
		std::uint32_t morphFrame = 0;
		float poseBound = -1.0f;
		// (54r F3) When morphFrame is not frame: an upper bound, in units, of how far any vertex of the rest positions the Backend was last given
		// lies from the game's this frame (a synced face that waits for the budget: its read against what the ray tracer holds; < 0: unknown --
		// not read, or the read failed). Meaningless when morphFrame == frame (confirmed: 0).
		float morphBound = -1.0f;
	};

	/// (U1-1) A skinned shape's deformation version as a reader sees it (CharacterNormalsLayout.h, the version entries): the frames its pose and its
	/// rest positions (morph) belong to, and the bound of a pose that is not this frame's (< 0: unknown).
	struct SkinVersion
	{
		std::uint32_t poseFrame = 0;
		std::uint32_t morphFrame = 0;
		float poseBound = -1.0f;
		// (54r F3) The deformation bound THE version function (Backend::PublishedVersion) gives the reader: the pose's part plus the morph's part
		// (0 where this frame's, the producer's bound since its last confirmation where not); < 0: no bound (CharVersionRule.hlsli).
		float bound = -1.0f;
		// (54r F1) The shape's weight term max |S - 1| (SkinGeometry::weightErr); a held merged BLAS's geometry that left its member list: the
		// frame's largest (Backend::PublishedVersion).
		float weightErr = 0.0f;
		bool skin = false;  // (F2-D) the shape's skin bit (SkinGeometry::skin); a held merged BLAS's geometry without its shape: not skin (counted)
		// (F2-D) Smooth Coarse Heads: the largest Phong lift of the shape's traced sub-triangles from its flat triangles (Backend::BuildTess, at
		// creation; 0 for an untessellated shape), folded into the bound (PublishedVersion: pose + morph + this). Not a field of the entry.
		float tessLift = 0.0f;
	};

	struct SkinStats
	{
		std::uint32_t shapes = 0;             // live skinned shapes
		std::uint32_t pending = 0;            // waiting for their upload
		std::uint64_t vertices = 0;           // of the live shapes
		std::uint64_t triangles = 0;
		std::uint32_t drawsLastFrame = 0;     // skinned and in the TLAS last frame
		std::uint64_t verticesLastFrame = 0;  // skinned last frame
		std::uint32_t refitsLastFrame = 0;
		std::uint32_t buildsLastFrame = 0;    // first builds and periodic rebuilds
		std::uint32_t notReadyLastFrame = 0;  // draws not traced (not uploaded / built yet, build cap)
		std::uint32_t reusedLastFrame = 0;    // (45l) draws traced with last frame's skinning (other actors, reduced quality)
		// (46m) Merge Character Parts: merged BLASes in the TLAS last frame, of them built / refit / kept as they were,
		// shapes inside them, character instances in the TLAS (merged + own BLAS), skinning dispatches.
		std::uint32_t groupsLastFrame = 0;
		std::uint32_t groupBuildsLastFrame = 0;
		std::uint32_t groupRefitsLastFrame = 0;
		std::uint32_t groupKeptLastFrame = 0;
		std::uint32_t groupShapesLastFrame = 0;
		std::uint32_t instancesLastFrame = 0;
		std::uint32_t dispatchesLastFrame = 0;
		std::uint32_t mergedDispatchesLastFrame = 0;  // (S1.4a fix SF3) merged skinning dispatches this frame (0 = per-shape path or no skinning; F7)
		std::uint64_t buildsTotal = 0;
		std::uint64_t bytes = 0;              // rest, index and vertex buffers + BLASes (live shapes)
		std::uint64_t scratchBytes = 0;
		std::uint64_t boneBytes = 0;          // per-context bone matrix uploads
		std::uint64_t overBudget = 0;         // shapes refused: VRAM budget
		std::uint64_t refused = 0;            // shapes refused: too big / bad data
		// (53k) Merged builds last frame because a member list changed (not the periodic rebuilds); retiring draws left out of a merged BLAS
		// because their replacement was uploaded; rest-position re-uploads (Update in Place) last frame / total; attribute ranges taken over.
		std::uint32_t groupChangeBuildsLastFrame = 0;
		std::uint32_t supersededLastFrame = 0;
		std::uint32_t restUploadsLastFrame = 0;
		std::uint64_t restUploadsTotal = 0;
		std::uint64_t attrInheritedTotal = 0;
		std::uint64_t normalBytes = 0;  // rest + skinned vertex normals of the live shapes (inside bytes)
		// (54n E) Smooth Coarse Heads (Phong 1->4): live tessellated shapes, their parent and traced (sub-)triangles, their extra memory (the
		// static topology + the tessellated vertices, inside bytes; the BLAS growth is in bytes too), requests refused because the head is fine
		// enough already (median edge <= kSkinTessMinMedianEdge) or for another reason; this frame's tessellated shapes / vertices / dispatches.
		std::uint32_t tessShapes = 0;
		// (54o E2b) Faces: Normals Follow Expressions: live face shapes whose normals follow their positions, of them the welded points split at a
		// crease (summed over the session); the normal rebuilds this frame (UpdateSkinRest calls of such shapes), their vertices and CPU time.
		std::uint32_t faceNormalShapes = 0;
		std::uint64_t faceNormalSplits = 0;
		std::uint32_t faceNormalRebuildsLastFrame = 0, faceNormalVerticesLastFrame = 0;
		double faceNormalMsLastFrame = 0.0;
		double faceNormalMsTotal = 0.0;  // every rebuild this session (creation and rest updates), and their vertices
		std::uint64_t faceNormalVerticesTotal = 0, faceNormalRebuildsTotal = 0;
		std::uint64_t tessParentTriangles = 0;
		std::uint64_t tessTriangles = 0;
		std::uint64_t tessVertices = 0;
		std::uint64_t tessBytes = 0;
		std::uint64_t tessFineTotal = 0;
		std::uint64_t tessRefusedTotal = 0;
		// (U1-1) Deformation versions published last frame: character geometries in the TLAS, of them not this frame's pose or morph (stale), of
		// those without a bound (a reader takes them as unmatched).
		std::uint32_t versionGeometriesLastFrame = 0;
		std::uint32_t versionStaleLastFrame = 0;
		std::uint32_t versionUnboundLastFrame = 0;
		std::uint32_t versionWeightAssumedLastFrame = 0;  // (54r F1) a held merged BLAS's geometry without its shape: the frame's largest weight term
		std::uint32_t tessShapesLastFrame = 0;
		std::uint64_t tessVerticesLastFrame = 0;
		std::uint32_t tessDispatchesLastFrame = 0;
		float tessMedianEdgeLast = 0.0f;  // the last granted shape's median edge (rest units)
		float tessMaxLiftLast = 0.0f;     // its largest Phong displacement from the flat triangles (rest pose)
	};

	/// (53v; S1.2 review, moved from SkinStats into the normals owner unit) Smooth-Surface Ray Start: surface records made last frame
	/// (triangles; SkinSurfaceCS), the record buffer (allocated), merged characters with records last frame and those left without (a held
	/// BLAS, a shape without normals, the buffer could not grow). Backend::GetNormalsStats.
	struct NormalsStats
	{
		std::uint64_t surfaceTrianglesLastFrame = 0;
		std::uint64_t surfaceBytes = 0;
		std::uint32_t surfaceGroupsLastFrame = 0;
		std::uint32_t surfaceGroupsMissingLastFrame = 0;
		// (U1-2) Cut-out character shapes (a BLAS of their own) with surface records last frame, and their triangles (inside surfaceTrianglesLastFrame).
		std::uint32_t surfaceCutoutShapesLastFrame = 0;
		std::uint64_t surfaceCutoutTrianglesLastFrame = 0;
	};

	// (47l) Foliage sway: a tree-animated mesh posed every frame on our queue (WindFoliageCS: the game's wind formula from the
	// rest pose) into a vertex buffer whose BLAS (ALLOW_UPDATE | PREFER_FAST_TRACE, first built at the mean pose) is refit in
	// place. It is a BlasHandle like any other (TLAS instances name it); an alpha-tested mesh keeps the frozen mesh's texcoords
	// (its triangles are in the same order), so its shapes' alpha records stay as they are.
	struct WindVertex
	{
		float position[3];         // the mesh's own space (as the frozen BLAS)
		std::uint32_t normalAlpha;  // normal xyz UNORM8 as the engine stores it, vertex alpha << 24
	};
	static_assert(sizeof(WindVertex) == 16);

	// (47n) One engine mesh's rest vertices and indices (a wind source, shared by the instances of that mesh).
	struct WindGeometry
	{
		std::vector<WindVertex> vertices;
		std::vector<std::uint32_t> indices;  // the frozen mesh's, in its order
		bool opaque = true;                  // false: an alpha-tested mesh (non-opaque geometry)
		[[nodiscard]] std::uint32_t Triangles() const { return static_cast<std::uint32_t>(indices.size() / 3); }
		[[nodiscard]] std::uint32_t Vertices() const { return static_cast<std::uint32_t>(vertices.size()); }
	};

	struct WindStats
	{
		std::uint32_t meshes = 0;                 // live wind BLASes ((47n) one per swaying instance)
		std::uint32_t sources = 0;                // (47n) live wind sources (engine meshes uploaded once, shared by their instances)
		std::uint64_t sourceBytes = 0;            // (47n) their rest + index buffers (inside bytes)
		std::uint32_t pending = 0;                // not uploaded or not built yet
		std::uint64_t vertices = 0;               // of the live meshes
		std::uint64_t triangles = 0;
		std::uint64_t bytes = 0;                  // rest + index + posed vertices + BLASes (live meshes)
		std::uint64_t scratchBytes = 0;
		std::uint32_t buildsLastFrame = 0;        // first builds (mean pose)
		std::uint32_t refitsLastFrame = 0;        // in-place refits (this frame's pose)
		std::uint64_t refitVerticesLastFrame = 0;  // vertices posed for the refits
		std::uint32_t deferredLastFrame = 0;      // first builds put off (per-frame cap)
		bool stillLastFrame = false;              // no refit needed: the wind pose did not change (paused, no wind)
		std::uint32_t culledLastFrame = 0;        // (47u) refits skipped: no ray of the frame could reach the plant
		std::uint32_t lateLastFrame = 0;          // (47u) culled at Early Prep, reachable after all: refit before the TLAS
		std::uint64_t buildsTotal = 0;
		std::uint64_t overBudget = 0;             // meshes refused: VRAM budget
		std::uint64_t refused = 0;                // meshes refused: too big / bad data / not available
	};

	/// (46g) A range carved out of one of the backend's GPU pools (GpuArena): no D3D12 resource of its own.
	struct ArenaAlloc
	{
		std::uint32_t block = UINT32_MAX;
		std::uint64_t offset = 0;
		std::uint64_t size = 0;
		[[nodiscard]] bool Valid() const { return block != UINT32_MAX; }
	};

	/// (46g) Where the CPU of the last PrepareFrame (Early Prep) went (ms; -1 = not run).
	struct PrepSplit
	{
		float collect = -1;     // retired objects + pools (deferred frees, adopted blocks) + context choice
		float timestamps = -1;  // read-back of completed contexts' GPU timestamps / counters
		float reset = -1;       // command allocator + list Reset
		float build = -1;       // BLAS builds / compactions recorded
		float skin = -1;        // character uploads / skinning recorded
		float close = -1;       // barriers, timestamps, list Close
		float execute = -1;     // ExecuteCommandLists
	};

	/// (46g) The GPU pools: bytes reserved (the large buffers) and in use (allocations, frees not yet retired included).
	struct PoolStats
	{
		std::uint64_t reservedBytes = 0;
		std::uint64_t usedBytes = 0;
		std::uint32_t blocks = 0;
		std::uint32_t syncBlocksLastFrame = 0;   // created on the render thread this frame (loading screens / black screen only)
		std::uint64_t syncBlocksTotal = 0;
		std::uint64_t asyncBlocksTotal = 0;      // created on the pool thread
		std::uint64_t blocksReleased = 0;
		float pumpMsLastFrame = 0.0f;            // render-thread ms of the pool upkeep this frame (sync creations included)
		float workerLastMs = 0.0f;               // the pool thread's last block creation
		std::uint32_t allocFailsLastFrame = 0;   // allocations that had to wait for a new block
	};

	struct TraceConstants
	{
		float invViewProj[16];
		float toSun[4];      // xyz, w = tan(cone half angle)
		float params[4];     // rays, frame, flags (bit pattern), max ray length
		float renderSize[4]; // w, h, 1/w, 1/h
		float rect[4];       // camera-relative xy min / max
		float bias[4];       // constant, per unit distance, coverage probe
		float world[4];      // (45j) camera world position (world-locked noise)
		float extra[4];      // (45k) x adaptive extra rays; (45l) y / z distance fall-off start / end (units), w pattern bits
		float spheres[8];    // (45l) character bounds, camera-relative xyz + radius: [0..3] player, [4..7] the other actors (r 0 = none)
	};
	static_assert(sizeof(TraceConstants) == 52 * 4);

	/// (46b) Point-light shadow trace constants (TracePointLightsCS PLConstants).
	struct PointTraceConstants
	{
		float invViewProj[16];
		float renderSize[4];  // w, h, 1/w, 1/h
		float rect[4];        // camera-relative xy min / max
		float params[4];      // sources to scan ((53t) + 256 x the kBody2* word), frame, flags (bit pattern), K
		float bias[4];        // constant, per unit distance, character ray TMin, emitter radius
		float extra[4];       // least traced share, least absolute contribution, least share of the sun light at a sunlit pixel, unused
		float spheres[8];     // character bounds, as TraceConstants::spheres
		float sun[4];         // to the sun (world axes), its strength (brightest channel; 0 = no sun gate)
		float bounds[4];      // (46c) interior: camera-relative z min / max of the captured interior (with rect = its xy), z ray margin, w unused
	};
	static_assert(sizeof(PointTraceConstants) == 52 * 4);

	/// (46f) RTAO trace constants (TraceAOCS AOConstants).
	struct AOTraceConstants
	{
		float invViewProj[16];
		float renderSize[4];  // w, h, 1/w, 1/h
		float rect[4];        // camera-relative xy min / max
		float params[4];      // frame, flags (bit pattern), ray length (units), unused
		float fade[4];        // weight falls from x to 0 at y (units from the camera), z constant ray offset, w per unit of distance
		float extra[4];       // character ray TMin, (46t) detail length (units), near-only directions besides the long one, unused
		float spheres[8];     // character bounds, as TraceConstants::spheres
	};
	static_assert(sizeof(AOTraceConstants) == 44 * 4);

	/// (46f) This frame's RTAO trace (FrameInput::ao; null = none): its own list after the sun trace, its own fence.
	struct AOInput
	{
		AOTraceConstants constants{};
		bool alpha = false;  // alpha-tested instances tested against their cut-out (else culled)
	};

	/// (48a) RT reflections step 1 (trace only): TraceReflectCS's root constants.
	struct ReflectTraceConstants
	{
		float invViewProj[16];
		float renderSize[4];  // w, h, 1/w, 1/h
		float params[4];      // frame, flags (bit pattern), max ray length (units), unused
		float bias[4];        // constant ray offset, per unit of distance, character ray TMin, unused
		float spheres[8];     // character bounds, as TraceConstants::spheres
		float sun[4];         // (48g) RT_MATERIAL: xyz the direction to the sun (world), w 1 = trace a sun visibility ray from front-facing hits
	};
	static_assert(sizeof(ReflectTraceConstants) == 40 * 4);  // (48g) + sun (only the RT_MATERIAL variants declare it)
	/// (48a) This frame's reflection rays (FrameInput::reflect; null = none). (48d) Their own list and their own (third) fence, submitted
	/// right behind the RTAO list (or behind the trace without RTAO): the game's queue waits for them only right before the SSRT specular
	/// ray march (WaitForReflections), so the RTAO wait no longer includes them.
	struct ReflectInput
	{
		ReflectTraceConstants constants{};
		bool alpha = false;  // alpha-tested instances tested against their cut-out (else culled), as RTAO
		/// (53h) "Shadows for Off-screen Hits": the lamp list TraceReflectCS reads at t9 (uint4 words: a header + 3 per lamp, see the shader);
		/// null / 0 = none (a null SRV: the shader reads count 0). Copied into the context's upload buffer before its descriptor block is published.
		const std::uint32_t* lampWords = nullptr;
		std::uint32_t lampWordCount = 0;
	};

	/// (47w) Adaptive skip: an engine shadow-map light and its source slot this frame (PointLightInput::coverage).
	inline constexpr std::uint32_t kPointCoverageLights = 8;
	struct PointCoverageKey
	{
		const void* light = nullptr;
		std::uint32_t slot = 0;
	};
	/// (47w) Its counts as read back (per frame): pixels it lit, of which not in the pixel's top K (no traced shadow there).
	struct PointCoverage
	{
		const void* light = nullptr;
		std::uint32_t lit = 0;
		std::uint32_t uncovered = 0;
	};

	/// (46b) This frame's point-light trace (FrameInput::pointLights; null = none, the 45 frame exactly).
	struct PointLightInput
	{
		PointTraceConstants constants{};
		const void* sources = nullptr;  // RayTracingPointLights::GpuSource[kMaxSources]
		std::uint32_t sourceBytes = 0;  // of the whole array
		std::uint32_t scan = 0;         // slots to scan (> 0)
		bool alpha = false;             // (46c) alpha-tested instances (window masks) are tested against their cut-out (interiors)
		// (47w) Adaptive skip: the engine shadow-map lights whose coverage the trace counts this frame (the caller sets the shader's
		// coverage flag); read back with the timestamps (Stats::coverage). coverageCount = 0: nothing counted.
		std::array<PointCoverageKey, kPointCoverageLights> coverage{};
		std::uint32_t coverageCount = 0;
		// (47z) Stable Light Choice When the Camera Moves (the caller sets the shader's flag): last frame's PLIdx is copied before the
		// trace (t8) and this matrix (row-major: this frame's camera-relative position -> last trace's clip space) is appended to the
		// sources at record kPointReprojectRecord.
		bool reproject = false;
		float reprojectMatrix[16]{};
		// (48a) Lights per pixel 5 - 6 (the caller sets the shader's wide flags): slots 4 - 5 are written to the wide texture (u4; with
		// reproject, last frame's is copied to t9 first). Only when PointWideReady().
		bool wide = false;
		// (50i) Capture Shadow Pipeline Frames: the PL_NEARSKIP variant this frame (near-skip record; ReadPointNearSkip).
		bool nearSkip = false;
		// (50l) Stable Light Choice: Same Surface Only: this trace's DepthMask is copied (render area) into the previous-depth texture after
		// the trace (the next trace reads it at t11 when the caller sets the shader's flag). Only when EnsurePointDepthPrev() succeeded.
		bool depthPrevCopy = false;
		bool depthPrevRead = false;  // (50l) the shader reads the previous depth this trace (its flag set; only when PointDepthPrevValid())
		// (50n) Remainder Ray (Ratio Estimator): the trace writes the remainder sample (u5) into the remainder texture. Only when
		// PointRemainderReady() (the caller sets the shader's flag).
		bool remainder = false;
		// (53s) Merge Far Lights: Not Through Walls: kPointPairs wall-test records (RayTracingPointLights::Selector::PairRecords; zero = none),
		// appended to the sources at record kPointPairRecord; the trace's first 8 x 8 group answers them into counter words kPointPairWordBase..
		const void* pairs = nullptr;
		// (53am) Window Beams: Softness From the Opening: kPointOpeningProbes probe records, then kPointOpenings opening records (one per
		// source slot; RayTracingBeamOpening::Record), appended at record kPointOpeningProbeRecord (null = zeros: no probe, no opening).
		const void* openings = nullptr;
		// (R6 / R7, spec-r6-r8 0.2) The family header (record kPointHeaderRecord), the actor spheres and the stand-in capsules
		// (RayTracingFamilies::kHeaderRecords records), appended after the opening records. Null = zeros: no family runs (no kernel of the old
		// arm reads them). Not in the pair recording (a replay without them traces the old arm).
		const void* families = nullptr;
	};
	/// (53aj) Hair: Own Shadow Rays (TraceHairCS, the point root signature): its own copy of the point constants (TraceHairCS header comment
	/// for the fields it reads) and what it traces. Recorded after the point trace (its list), or after the sun on a frame without one.
	struct HairInput
	{
		PointTraceConstants constants{};
		bool points = false;  // this frame's point trace runs: its slots (PLIdx) are traced from the hair (Params.x kHairPoints)
		bool sun = false;     // the sun ray (Params.x kHairSun)
	};
	inline constexpr std::uint32_t kHairFlagPoints = 1u;  // TraceHairCS kHairPoints (cleared by Backend when the point trace does not run)
	inline constexpr std::uint32_t kHairFlagSun = 2u;
	inline constexpr std::uint32_t kHairFlagFirstPerson = 4u;
	// 8u: (53aj draft) the 3 x 3 group filter, removed (TraceHairCS header).
	inline constexpr std::uint32_t kHairFlagStoch = 16u;
	inline constexpr std::uint32_t kHairFlagOwn = 32u;       // TraceHairCS kHairOwn: hair receivers (Hair: Own Shadow Rays)
	inline constexpr std::uint32_t kHairFlagTrans = 64u;     // kHairTrans: skin receivers, transmission visibility (Advanced Skin B5)
	inline constexpr std::uint32_t kHairFlagSkinMark = 128u; // kHairSkinMark: DepthMask bit 0 is this frame's skin mark
	// (53al2) Hair Shadow Density: TraceHairCS kHairDensity, the density x 255 in bits 8 - 15 of the same word (Params.x is a bit pattern).
	inline constexpr std::uint32_t kHairFlagDensity = 0x10000u;  // (53ap) bit 16 (32 - 128: Own / Trans / SkinMark; 8 - 15: the density)
	inline constexpr std::uint32_t kHairDensityShift = 8u;
	inline constexpr std::uint32_t kHairFlagTransmit = 0x20000u;  // (53ax) TraceHairCS kHairTransmit: coverage candidates by transmittance
	inline constexpr std::uint32_t kHairFlagOneStart = 0x40000u;  // (A2) TraceHairCS kHairOneStart: RayOriginTable starts (One Start in Every Pass; the twin reads it)
	inline constexpr std::uint32_t kPointReprojectRecord = 64;  // (47z) TracePointLightsCS kReprojectRecord (after the 64 sources)
	inline constexpr std::uint32_t kPointPairRecord = 65;       // (53s) TracePointLightsCS kPairRecordBase (after the reprojection record)
	inline constexpr std::uint32_t kPointPairs = 64;            // (53s) TracePointLightsCS kPairRecords (= RayTracingPointLights::kPairRays)
	inline constexpr std::uint32_t kPointPairWordBase = 192;    // (53s) TracePointLightsCS kPairWordBase (free words 192 - 255 of the counter)
	// (R6, spec-r6-r8 2.3 "lights past the table also read R") Under the header's kFamLightSelection the wall-test area (deleted from the new
	// arm) holds the GROUP-ONLY sources: the valid lights past the table, strongest first, full GpuSource records (keep byte = presence, strength
	// byte 0), passed in PointLightInput::pairs. They never take a slot (no PLIdx id, no tag source, no denoiser history); they join the ratio
	// group (weight p C) and its CDF pick. Their count is the header record's PosRadius.x (uint bits, 0 - kPointGroupRecords). The trace skips
	// the wall test under the family bit. TracePointLightsCS / RayLibFamilies.hlsli kFamGroupRecord / kFamGroupRecords.
	inline constexpr std::uint32_t kPointGroupRecord = kPointPairRecord;  // 65
	inline constexpr std::uint32_t kPointGroupRecords = kPointPairs;      // 64
	inline constexpr std::uint32_t kPointOpeningProbeRecord = 129;  // (53am) TracePointLightsCS kOpeningProbeBase (after the wall tests)
	inline constexpr std::uint32_t kPointOpeningProbes = 2;         // (53am) TracePointLightsCS kOpeningProbeSlots (= BeamOpening kProbeSlots)
	inline constexpr std::uint32_t kPointOpeningRecord = 131;       // (53am) TracePointLightsCS kOpeningRecordBase (+ the source slot)
	inline constexpr std::uint32_t kPointOpenings = 64;             // (53am) one per source slot
	inline constexpr std::uint32_t kPointOpeningWordBase = 10;      // (53am) TracePointLightsCS kOpeningWordBase (free counter words 10 - 63; 8 / 9 = (53aj) hair)
	inline constexpr std::uint32_t kPointOpeningWords = 46;         // (53am) kPointOpeningProbes x BeamOpening kWordsPerProbe
	static_assert(kPointPairRecord + kPointPairs == kPointOpeningProbeRecord && kPointOpeningProbeRecord + kPointOpeningProbes == kPointOpeningRecord);
	// (R6 / R7, spec-r6-r8 0.2) After the opening records: the family header, kPointSpheres actor spheres (2 per record), kPointCapsuleRecords
	// stand-in capsule records (2 capsules each). TracePointLightsCS / TraceHairCS / TraceFogCS: RayLibFamilies.hlsli (same numbers).
	inline constexpr std::uint32_t kPointHeaderRecord = kPointOpeningRecord + kPointOpenings;  // 195
	inline constexpr std::uint32_t kPointSphereRecord = kPointHeaderRecord + 1;               // 196
	inline constexpr std::uint32_t kPointSphereRecords = 20;  // 40 actor spheres (16 traced + 4 reserve + 20 stand-ins)
	inline constexpr std::uint32_t kPointCapsuleRecord = kPointSphereRecord + kPointSphereRecords;  // 216
	inline constexpr std::uint32_t kPointCapsuleRecords = 256;  // 16 stand-ins x 32 capsules, 2 per record
	inline constexpr std::uint32_t kPointFamilyRecords = 1 + kPointSphereRecords + kPointCapsuleRecords;
	static_assert(kPointHeaderRecord == 195 && kPointCapsuleRecord == 216);
	inline constexpr std::uint32_t kPointSourceBufferBytes = (kPointCapsuleRecord + kPointCapsuleRecords) * 64;  // (53am) + the opening probes / records (R6 / R7) + the family records

	/// (49b) RT fog (TraceFogCS root constants b0, 48 DWORDs): the volumetric fog's near froxel grid seen from this frame's camera.
	struct FogTraceConstants
	{
		float invViewProj[16]{};      // the sun trace's jittered inverse view-projection (same as TraceConstants)
		float toSun[4]{};             // xyz to the sun, w max ray length
		std::uint32_t grid[4]{};      // near grid x, y, z (full resolution), w flags (TraceFogCS kFlag*)
		float zParams[4]{};           // slice distribution scale, offset, distribution; w the RT fade (0..1)
		float camera[4]{};            // CameraData x, z, w; w frame index
		float rect[4]{};              // camera-relative traced xy min / max
		float lights[4]{};            // sources to scan, hand-off band, ray start offset, beam exit margin
		float bounds[4]{};            // interior z min / max (camera-relative)
		float renderSize[4]{};        // w, h, 1 / w, 1 / h
	};
	static_assert(sizeof(FogTraceConstants) == 48 * 4, "FogTraceConstants must match TraceFogCS.hlsl");
	inline constexpr std::uint32_t kFogFlagInterior = 1u;  // TraceFogCS kFlagInterior
	inline constexpr std::uint32_t kFogFlagRayStart = 2u, kFogFlagCharTable = 4u;  // (R1 / R2) TraceFogCS
	inline constexpr std::uint32_t kFogFlagRest = 8u;  // (R8) TraceFogCS kFlagRest: three lights + the rest ratio (Fog This Frame)

	/// (49b) RT fog this frame: the sun pass (exteriors) and / or the point-light pass (needs this frame's point-light sources). Recorded in
	/// its own list after the reflection list, signalling the fourth fence; written into texture set `set` (0 / 1, alternating per frame:
	/// the D3D11 side reads the other set, last frame's).
	struct FogInput
	{
		FogTraceConstants constants{};
		bool sun = false;
		bool lights = false;
		bool alpha = false;  // alpha-tested casters tested against their cut-out (the sun's / point lights' alpha frame)
		std::uint32_t set = 0;
		// (R8) Fog This Frame: the list is submitted right behind the point lights (before RTAO and reflections), and the D3D11 side reads this set this
		// frame. Water This Frame: also the water's own lights (TraceFogCS FOG_WATER, one thread per render pixel, its own constants).
		bool thisFrame = false;
		bool water = false;
		FogTraceConstants waterConstants{};
	};

	/// (45f) What a TLAS instance holds, for the per-category counts and the self-check.
	enum InstanceCategory : std::uint8_t
	{
		kCategoryCell,     // a chunk of a captured cell (static / furniture / container references)
		kCategoryMovable,  // doors, activators, movable statics, lights
		kCategoryItem,     // loose items
		kCategoryTree,     // opaque parts of trees and plants
		kCategoryAlpha,    // (45h) alpha-tested shapes traced with their cut-out (leaves, banners, fences)
		kCategoryCharacter,  // (45i) skinned character shapes
		kCategoryTerrain,    // (48a) landscape quadrants of a cell, for RT reflections only (instance mask kTerrainMask)
		kInstanceCategories
	};
	inline constexpr const char* kInstanceCategoryNames[kInstanceCategories] = { "cell chunk", "door/activator/movable", "item", "tree/plant",
		"alpha-tested", "character", "terrain" };

	struct Instance
	{
		BlasHandle blas;
		double x, y, z;  // world translation of the BLAS origin
		// (45e) Rotation * scale, row-major (row r = world axis r); identity for cell chunks.
		float m[3][3] = { { 1.0f, 0.0f, 0.0f }, { 0.0f, 1.0f, 0.0f }, { 0.0f, 0.0f, 1.0f } };
		InstanceCategory category = kCategoryCell;
		// (45f) Self-check: the world box the engine's own bounds give for this instance's shapes
		// (live worldBound spheres). The instance as written into the TLAS must lie inside it.
		bool hasExpected = false;
		double expectMin[3]{}, expectMax[3]{};
		// (45g) For the self-check log: the owning reference and shape name (objects only).
		std::uint32_t refID = 0;
		const char* label = nullptr;
		// (45h) Alpha-tested: the per-shape record (CreateAlphaInfo); the instance is non-opaque.
		std::uint32_t alphaInfo = kInvalidAlphaInfo;
		// (46g) Drawn two-sided by the engine (or unknown): keeps TRIANGLE_CULL_DISABLE. Others are one-sided so that the window
		// beam rays (which may cull, Point Light Shadows > Window Beam Culling) pass the room's own shell from inside;
		// the sun, point-light and RTAO rays cull nothing (their results do not change).
		bool twoSided = true;
		// (47n) Moved since last frame (its world transform differs from the engine's previous one): its instance carries
		// kMovingInstanceKey in InstanceContributionToHitGroupIndex (TraceAOCS: RTAO's tight history near moving things).
		bool moving = false;
		// (48f) RT reflections, Capture Materials (FrameInput::materials): the instance's own material (objects, alpha shapes: one shape per
		// instance; kNoMaterial = the per-triangle material of its attributes, as cell chunks and terrain), and the BLAS whose attributes
		// describe its triangles (kInvalidBlas = `blas`; a swaying plant's wind BLAS uses its frozen mesh's: same triangles, same order).
		std::uint16_t material = kNoMaterial;
		BlasHandle attrBlas = kInvalidBlas;
	};
	/// (47n) InstanceContributionToHitGroupIndex of a moving scene instance (character instances carry their small owner keys).
	inline constexpr std::uint32_t kMovingInstanceKey = 0x800000u;
	/// (48a) RT reflections: InstanceContributionToHitGroupIndex of a terrain instance, and of a (not moving) object instance while
	/// reflections run (FrameInput::reflectTags): TraceReflectCS tells the hit types apart by them.
	inline constexpr std::uint32_t kTerrainInstanceKey = 0x400000u;
	inline constexpr std::uint32_t kObjectInstanceKey = 0x200000u;

	/// (53z) Ray-tracing occluder diagnostics (RayProbe.h, Shaders/DebugTools.hlsli): the debug variants (PL_DEBUG / SUN_DEBUG) of the traces that
	/// run this frame, with the class table, the per-pixel record (Debug Views "Characters: Shadow Blockers" / "Characters: RT Geometry") and, on a
	/// probe frame, the single-pixel record and the production outputs at that pixel copied for read-back (TakeProbeResult). Off: nothing of it.
	struct DebugToolsInput
	{
		bool on = false;                       // run the debug variants this frame
		std::uint32_t mode = 0;                // RayProbe::MakeMode (view, light, probe, class filter)
		bool probe = false;                    // a probe frame (the record and the pixel outputs are read back)
		std::uint32_t probeX = 0, probeY = 0;  // render pixel
		std::uint32_t serial = 0;              // echoed into the record (stale records are told apart)
	};
	struct FrameInput
	{
		TraceConstants constants{};
		std::uint32_t renderWidth = 0;
		std::uint32_t renderHeight = 0;
		double cameraX = 0.0, cameraY = 0.0, cameraZ = 0.0;
		const std::vector<Instance>* instances = nullptr;
		std::uint32_t buildTriangleBudget = 0;
		bool validate = false;  // (45f) run the TLAS self-check on this frame's instances
		// (45i) Skinned characters (null / empty = none: the 45h pipelines run).
		const std::vector<SkinDraw>* skinDraws = nullptr;
		const std::vector<float>* skinBones = nullptr;
		std::uint32_t maxBuilds = 0;  // (45k) BLAS builds / compactions this frame (0 = the default cap)
		float buildCpuMs = 0.0f;      // (46g) render-thread CPU for BLAS builds / compactions this frame (0 = the play default)
		float skinUploadCpuMs = 0.0f; // (46g) render-thread CPU for new character shapes this frame (0 = the play default)
		// (45l) The D3D11 queue's wait for the trace is left to WaitForTrace() (called right before the
		// first D3D11 pass that reads the result); false = waited at the end of ExecuteFrame (45k).
		bool deferWait = false;
		// (46b) Point-light shadows traced right after the sun, same list and TLAS (null = none).
		const PointLightInput* pointLights = nullptr;
		// (53aj) Hair: Own Shadow Rays (null = none): needs character instances, the alpha records of this frame and the hair layer texture.
		const HairInput* hair = nullptr;
		// (46c) false = no sun trace (interiors): only the point lights are traced against the TLAS.
		bool sun = true;
		// (53p) "Characters: RT vs Screen" without a sun trace (interiors, Sun Shadows Off): the sun shader runs as the character probe only
		// (constants.params flags kFlagCoverage | kFlagCharDebug | kFlagSunOff), on frames with character instances. false = nothing (53o).
		bool charProbe = false;
		// (46f) RTAO: recorded in its own list, submitted after the trace list, signalling the second fence (null = none).
		const AOInput* ao = nullptr;
		// (47u) "RT: Start Sun Trace Earlier": D3D11 work recorded right after the D3D11 ready signal (the sun / point traces wait for
		// that signal only, so this work runs beside them instead of before them). Called at most once, only when the ready signal was
		// issued. Returns true when it wrote something the RTAO list reads: that list then waits for a second D3D11 signal (the
		// after-ready fence). Empty = nothing (the 47t order).
		std::function<bool()> afterReady;
		// (48a) RT reflections: their rays (null = none; (48d) their own list and fence, no longer needs `ao`), and the instance tags they
		// read (object key, terrain mask; false = every instance descriptor exactly as before).
		const ReflectInput* reflect = nullptr;
		bool reflectTags = false;
		// (48f) RT reflections, Capture Materials: the per-instance attribute table (TLAS order: attribute base, triangles, material, type) is
		// written with the instance descriptors and the reflection rays read it (the RT_MATERIAL variant). false = nothing of it (48e).
		bool materials = false;
		// (49b) RT fog: its own list and fence after the reflection list (null = none).
		const FogInput* fog = nullptr;
		// (53v) The scene's character normals buffer (spec-batch53v.md "Scene: skinned normals buffer"): the merged characters' per-triangle
		// records (SkinSurfaceCS) and the TLAS-order table are made this frame and bound to the passes that read them (53v: the point trace, t12 /
		// t13). Asked for by any consumer; false = not made (null views).
		bool characterNormals = false;
		// (U1-1) The skin draws come from a recording made before the deformation versions (BackendRecord fills them by the assumption it states):
		// the published table carries the flag (CharacterNormalsLayout::kVersionFlagAssumed) and the Backend logs it once.
		bool skinVersionsAssumed = false;
		// (53z) Ray-tracing occluder diagnostics (zero cost while off: the normal variants run, nothing is uploaded).
		DebugToolsInput debugTools{};
		// (54e) S0.4 policy switch "Hair Density Counted Once" (R100; the twin part of 53bb's "Each Layer Counted Once", dbab02fae / a5f1d1d5e):
		// the Backend finds coincident hair twins among this frame's skin draws (DetectHairTwins), flags the dropped copy's alpha record
		// kAlphaFlagShadowTwin and sets the rules word's kVisBbTwin bit for the shadow traces. Default off; never set by the plugin (no menu
		// item: RayTracing.cpp leaves it false) and NOT recorded in the Backend stream (format unchanged): only tools\screplay sets it
		// (--switch hairTwin=on). Off = the 53az traces exactly.
		bool hairTwinPolicy = false;
		// (R3 / R4, specs\spec-r3-r5.md section 1.2) The alpha material rule's families: kAlphaRuleHair (R3: hair records) | kAlphaRuleClothing (R4:
		// the other character records). The Backend writes the records' mode, opaqueAbove and density bits only for a family that is on, and with
		// R3 folds coincident hair draw copies (ApplyAlphaRules). 0 = the records exactly as before. NOT recorded in the Backend stream (format
		// unchanged): tools\screplay sets it with --switch newHair=on / newClothing=on.
		std::uint32_t alphaRules = 0;
	};

	/// (54e) Hair Density Counted Once: one coincident hair pair found by Backend::DetectHairTwins (handles; the skin draw's name when it has one).
	struct HairTwinPair
	{
		std::uint32_t owner = 0;
		SkinHandle keep = kInvalidSkin, drop = kInvalidSkin;
		std::uint32_t keepInfo = kInvalidAlphaInfo, dropInfo = kInvalidAlphaInfo;
		std::uint32_t keepThreshold = 0, dropThreshold = 0;  // raster alpha thresholds (0 - 255)
		std::uint32_t vertices = 0, triangles = 0, bones = 0;
		const char* keepName = nullptr;
		const char* dropName = nullptr;
	};

	/// (54e) S0.4 device self-test (Backend::SelfTest, BackendSelfTest.cpp): a device and pipeline check, not a picture check.
	struct SelfTestReport
	{
		bool ran = false;
		bool passed = false;
		std::string failure;  // the first failed check ("" when passed)
		struct RootSignature
		{
			std::string name;
			std::uint32_t dwords = 0;  // computed from the serialized blob (deserialized), not assumed
			std::uint64_t bytes = 0;   // serialized size
			bool ok = false;           // serialized, created, <= kMaxRootSignatureDwords
		};
		std::vector<RootSignature> rootSignatures;
		struct Item
		{
			std::string name;
			bool ok = false;
			std::string note;
		};
		std::vector<Item> pipelines;  // every RT pipeline state (the lazily made ones created here, then dropped)
		std::vector<Item> resources;  // every shared-texture kind the Backend makes (a 64 x 64 one created on the device and dropped), live resources
		// The known-answer trace: one triangle in a BLAS, one TLAS instance, a hit ray (expected t = 10) and a miss ray.
		bool lazyPending = false;  // the lazily made pipeline states are still being checked on a worker thread (Backend::SelfTestCollect)
		bool knownAnswerPending = false;  // (54r F4) the known-answer trace waits for its pipeline (a task of the compile queue); lazyPending is set too
		bool traceRan = false, hitOk = false, missOk = false;
		float hitT = -1.0f, missT = -1.0f;
		std::uint32_t hitFlag = 0, missFlag = 0;
		double ms = 0.0;
		double msLazyPipelines = 0.0, msResources = 0.0, msTrace = 0.0;  // the phases that can take time
		[[nodiscard]] std::string Text() const;
	};

	/// (48f) RT reflections, Capture Materials: the per-triangle attributes (D3D12) and the material table + texture copies (D3D11).
	struct MaterialStats
	{
		std::uint64_t attrBytes = 0;          // the attribute buffer (allocated with the first attribute BLAS, kept while enabled)
		std::uint64_t attrBytesUsed = 0;      // ... in use (BLASes alive, frees behind the fence included)
		std::uint64_t attrFull = 0;           // BLASes made without attributes: the buffer was full (total)
		std::uint32_t materials = 0;          // live materials (registered shapes / terrain quadrants)
		std::uint64_t materialsFull = 0;      // refused: id space full (total)
		std::uint32_t textures = 0;           // distinct game textures registered
		std::uint32_t texturesReady = 0;      // ... copied (128x128 RGBA8 with mips)
		std::uint32_t texturesPending = 0;    // ... waiting for their copy (the backlog)
		std::uint64_t texturesRefused = 0;    // not copyable (placeholder size, cube / array textures; total)
		std::uint32_t texturesFull = 0;       // textures waiting with no layer left (every page full, the page cap reached): now
		std::uint32_t pages = 0;              // texture-copy pages (kMaterialPageLayers layers each)
		bool pageCreating = false;            // a page is being created on a worker thread
		std::uint64_t textureBytes = 0;       // the pages' memory
		std::uint64_t tableBytes = 0;         // the D3D11 material table
		std::uint32_t copiesLastFrame = 0;    // copies made by the last UpdateMaterials
		std::uint64_t copiesTotal = 0;
		float copyCpuMs = 0.0f;               // render-thread ms of the last UpdateMaterials
		std::uint64_t instanceTableBytes = 0; // the per-context instance tables (upload heaps)
		// (48g)
		std::uint32_t attrGrowths = 0;          // attribute buffer growths (64 -> 96 -> 128 MB) since the switch-on
		std::uint64_t attrRefusedFragmented = 0;  // refusals with enough free memory in total (no single range large enough)
		std::uint64_t attrLastRefusedBytes = 0;   // the last refused range
		std::uint64_t attrLargestFreeBytes = 0;   // the largest free range at that refusal
		float pageCreateMs = 0.0f;              // render-thread ms of the last texture-copy page creation
		std::uint32_t pagesMadeInPlay = 0;      // pages made while playing (not at enable / in a transition)
		// (48h) Emission ("Material Hits: Glow"): live materials that emit, of them with the glow-map technique, of those with their glow copy
		// ready; distinct glow textures registered / copied (their page layers); materials whose colour follows an External Emittance source
		// (refreshed at runtime), refreshes that changed a colour (total).
		std::uint32_t emitMaterials = 0;
		std::uint32_t glowMaterials = 0;
		std::uint32_t glowMaterialsReady = 0;
		std::uint32_t glowTextures = 0;
		std::uint32_t glowTexturesReady = 0;
		std::uint32_t emitSourced = 0;
		std::uint64_t emitRefreshes = 0;
	};
	/// (48f) Texture-copy pages: a Texture2DArray of kMaterialPageLayers layers of kMaterialTextureSize^2 RGBA8 with every mip; at most
	/// kMaterialMaxPages (ReflectDebugCS / 48g's shading bind them as t4 .. t9).
	inline constexpr std::uint32_t kMaterialTextureSize = 128;
	inline constexpr std::uint32_t kMaterialTextureMips = 8;  // 128 .. 1
	inline constexpr std::uint32_t kMaterialPageLayers = 256;
	inline constexpr std::uint32_t kMaterialMaxPages = 6;
	/// (48f) A terrain quadrant's six layer textures (base + the five blended ones; null = none) for AcquireTerrainMaterial.
	struct TerrainLayerSource
	{
		ID3D11Texture2D* texture[6]{};
		ID3D11ShaderResourceView* view[6]{};
	};
	/// (48h) A shape's emission for AcquireMaterial: 48g's own-emit product (the "Material Hits: Glow" off path, unchanged) and what
	/// Lighting.hlsl's EmitColor / glow map get (the Glow on path).
	struct MaterialEmission
	{
		float ownProduct[3]{};          // OwnEmit only: emissive colour x multiplier (exactly 48g's value)
		bool emits = false;             // OwnEmit, External Emittance or the glow-map technique
		float color[3]{};               // the emissive colour (EmitColor / multiplier)
		float mult = 0.0f;              // the emissive multiplier
		const float* source = nullptr;  // External Emittance: the source form's NiColor (r, g, b; refreshed at runtime; forms live all session)
		const void* region = nullptr;   // (53o) ... when that form is a region (RE::TESRegion; Window Light Glass)
		bool glowMap = false;           // the glow-map technique (EmitColor x glow texture)
		ID3D11Texture2D* glowTexture = nullptr;
		ID3D11ShaderResourceView* glowView = nullptr;
	};

	/// (45k) Where the CPU time of the last ExecuteFrame went, call by call (ms). The sum of these
	/// is cpuRecordMs + cpuBuildMs + cpuSkinMs; a GPU-progress wait shows up in exactly one of them.
	struct ExecuteSplit
	{
		float collect = 0;    // retired resources, timestamps, context choice
		float signal11 = 0;   // ID3D11DeviceContext4::Signal (ready)
		float flush11 = 0;    // ID3D11DeviceContext::Flush
		float wait12 = 0;     // ID3D12CommandQueue::Wait (ready)
		float reset = 0;      // command allocator + list Reset
		float tlas = 0;       // TLAS instance descriptions (incl. instance buffer)
		float alpha = 0;      // alpha record copy
		float record = 0;     // TLAS build, barriers, dispatch, close
		float execute = 0;    // ExecuteCommandLists
		float signal12 = 0;   // ID3D12CommandQueue::Signal (done)
		float wait11 = 0;     // ID3D11DeviceContext4::Wait (done)
		bool flushSkipped = false;
		// (45n) Inside collect: the retired objects the GPU is done with (released here, or only handed to the
		// release thread), and how many there were.
		float retire = 0;
		std::uint32_t retiredCount = 0;
		bool early = false;  // (45n) builds / skinning were recorded and submitted at the frame start (PrepareFrame)
		// (46g) Taken out of collect / tlas / record (they no longer include these): GPU timestamp read-back, TLAS /
		// instance buffer growth, descriptor publish, the RTAO list.
		float timestamps = 0;
		float ensure = 0;
		float publish = 0;
		float ao = 0;
	};

	/// (45f) TLAS contents and the placement self-check.
	struct TlasCheck
	{
		std::uint32_t written[kInstanceCategories]{};   // instances written into this frame's TLAS
		std::uint32_t notBuilt[kInstanceCategories]{};  // instances skipped: BLAS not built yet
		std::uint32_t checked = 0;                      // instances compared with the engine's bounds (last check)
		std::uint32_t mismatched[kInstanceCategories]{};  // ... and found outside them (last check)
		std::uint64_t mismatchedTotal = 0;
		std::uint32_t logged = 0;
		// (45g) Each misfit (reference + BLAS) is logged again at most every 30 s, 200 lines in total.
		std::unordered_map<std::uint64_t, std::int64_t> lastLogged;
	};

	struct Stats
	{
		std::uint32_t blasCount = 0;        // live BLASes with GPU memory
		std::uint32_t blasQueued = 0;       // waiting to be built
		std::uint64_t blasTriangles = 0;    // triangles in built BLASes
		std::uint64_t blasBytes = 0;
		std::uint64_t scratchBytes = 0;
		std::uint64_t tlasBytes = 0;
		std::uint64_t uploadBytes = 0;      // instance rings and in-flight geometry uploads
		std::uint64_t sharedTextureBytes = 0;
		std::uint32_t instancesLastFrame = 0;
		std::uint32_t buildsLastFrame = 0;
		std::uint32_t compactionsLastFrame = 0;
		std::uint64_t buildsTotal = 0;
		std::uint64_t compactedSavedBytes = 0;
		std::uint32_t skippedFramesBusy = 0;  // every command context still in flight
		// (50f) Early Prep's skinning did not pair with the trace's character draws (45n dropped the whole frame then, uncounted): traced
		// without the characters instead.
		std::uint32_t earlySkinMismatchFrames = 0;
		float lastGpuMs = 0.0f;               // trace + builds on our queue, from D3D12 timestamps
		float smoothedGpuMs = 0.0f;
		std::uint32_t gpuTimesRead = 0;       // (54f) lastGpuMs updates so far (the flight recorder tells a new measurement from a repeated one)
		float lastPrepGpuMs = -1.0f;          // (45l) of which builds, skinning, TLAS (the part that does not wait for D3D11)
		float lastTraceGpuMs = -1.0f;         // (45l) of which the trace dispatch
		// (S3.3 C3) Finer scopes of the last read submission (ms, -1 = not recorded there; s33-definitions S33.1 / S33.3): static BLAS builds +
		// compaction copies, skinning + wind (+ their BLAS refits), the TLAS build, the hair pass (inside the point interval), the fog list. The
		// blas / skin boundary (and the skin end without Early Prep) has no barrier: those two are approximate.
		float lastBlasGpuMs = -1.0f, lastSkinGpuMs = -1.0f, lastTlasGpuMs = -1.0f, lastHairGpuMs = -1.0f, lastFogGpuMs = -1.0f;
		float lastTessGpuMs = -1.0f;  // (54n E) the Phong passes of Smooth Coarse Heads (inside lastSkinGpuMs); -1 = none this submission
		float lastWaterGpuMs = -1.0f;  // (D2 cost audit) Water This Frame: the water's own lights dispatch (TraceFogCS FOG_WATER, inside the fog scope)
		// (45n) Our queue standing idle between the end of the builds / skinning and the start of the trace: it
		// was waiting for the game's depth copy (> 0 = the builds were not what the game queue waited for).
		float lastQueueGapMs = -1.0f;
		float earlyCpuMs = 0.0f;              // (45n) CPU of the last PrepareFrame (frame start)
		std::uint32_t retiredLastCollect = 0; // (45n) objects released (or handed to the release thread) by the last collect
		float retireLastMs = 0.0f;            // (45n) render-thread ms of that
		// (45j) CPU of the last ExecuteFrame, split: BLAS / compaction resource creation and uploads,
		// character uploads / skinning records, everything else (TLAS instances, record, submit).
		float cpuBuildMs = 0.0f;
		float cpuSkinMs = 0.0f;
		float cpuRecordMs = 0.0f;
		ExecuteSplit split{};  // (45k)
		std::uint32_t loadingBuilds = 0;  // (45k) BLAS builds submitted by BuildOnly (loading screens) since start
		PrepSplit prep{};                 // (46g) the last PrepareFrame, call by call
		PoolStats pools{};                // (46g)
		// (46b) Point-light trace: GPU ms of its dispatch (inside lastTraceGpuMs no more: lastTraceGpuMs is the sun's),
		// rays traced per frame (counter read back with the timestamps; -1 = not known), last frame traced or not.
		float lastPointGpuMs = -1.0f;
		std::int64_t pointRaysPerFrame = -1;
		std::int64_t pointWaterRaysPerFrame = -1;  // (47j) of those, traced from the water surface (RayCounter word 2)
		bool pointTracedLastFrame = false;
		// (46g) Point lights: pixels whose top-K source set changed per frame (-1 = not known); window beams per slot: sampled cone
		// pixels traced / blocked per frame (1 of 16 pixels), beamSamples counts the read-backs.
		std::int64_t pointChurnPerFrame = -1;
		// (48c) Extra Lights Where Crowded (RayCounter words 3 - 5, counted only on frames that ran it; -1 = not known): pixels with a traced
		// light, of which with an extra rank traced, and pixels where an extra rank 4 - 5 passed its cut (needs the slot 4 - 5 textures).
		std::int64_t pointTracedPixelsPerFrame = -1, pointExtraPixelsPerFrame = -1, pointExtraWideWantPerFrame = -1;
		std::int64_t pointWindowPixelsPerFrame = -1, pointWindowDisplacePerFrame = -1;  // (53p) words 6 / 7: pixels with a window fill traced, of which it pushed a non-window light out of the top K
		std::int64_t hairRaysPerFrame = -1, hairPixelsPerFrame = -1;  // (53aj) words 8 / 9: Hair: Own Shadow Rays rays, hair pixels answered (per point-trace read-back)
		// (S3.1a C5) Count Unanswered Lights, per frame (-1 = the count variants did not run): RayCounter words 56 - 63 of the point trace
		// (sites of RayLibCover.hlsli / TracePointLightsCS) and words 1 - 2 of the reflection counter.
		std::array<std::int64_t, 8> unansweredPoint{ -1, -1, -1, -1, -1, -1, -1, -1 };
		std::array<std::int64_t, 2> unansweredReflect{ -1, -1 };
		// (U1-3) Pixels without an answer per frame (the receiving surface's entry could not tell their surface: no ray), counted in the traces
		// (-1 = not known): the sun (its own counter: of them filled from a valid neighbour in the trace's group / fallen back to the engine's
		// mask), the point lights (point word 384), the hair pass's skin receivers (words 385 - 387: of them filled / fallen back: no entry),
		// RTAO (its word 1), the reflections (their word 9). The D3D11 consumers count their own fills (RayTracing::NaCounterValues).
		std::int64_t sunNoAnswerPerFrame = -1, sunFilledPerFrame = -1, sunFallbackPerFrame = -1;
		std::int64_t pointNoAnswerPerFrame = -1;
		std::int64_t hairNoAnswerPerFrame = -1, hairFilledPerFrame = -1, hairFallbackPerFrame = -1, hairLampFallbackPerFrame = -1;  // (word 388: filled, lamp fields fallen back)
		std::int64_t aoNoAnswerPerFrame = -1, reflectNoAnswerPerFrame = -1;
		// (U2-3) The ray segment's counters per frame (RayOriginTable.hlsli RO_SEG_COUNTERS_FLUSH; -1 = not known), per pass: [pass][0] candidates on the
		// receiving triangle itself from a start on the side the ray goes to (expected 0), [1] from an opaque character's outer side with the ray staying
		// there, Ng . dir > 0 (expected 0), [2] from its outer side with the ray crossing its own plane, Ng . dir <= 0 (diagnostic), [3] blocking hits at or behind the light's point, [4] segments with an empty interval.
		// Passes: kSegSun (sun counter words 3 - 7), kSegPoint (point words 389 - 393), kSegHair (394 - 398), kSegAO (RTAO words 2 - 6),
		// kSegReflect (reflection words 10 - 14), kSegFog (fog words 8 - 12, per read-back: the fog kernels count no frames of their own).
		static constexpr std::size_t kSegSun = 0, kSegPoint = 1, kSegHair = 2, kSegAO = 3, kSegReflect = 4, kSegFog = 5, kSegPasses = 6, kSegCounters = 5;
		std::array<std::array<std::int64_t, kSegCounters>, kSegPasses> segPerFrame{ { { -1, -1, -1, -1, -1 }, { -1, -1, -1, -1, -1 }, { -1, -1, -1, -1, -1 }, { -1, -1, -1, -1, -1 }, { -1, -1, -1, -1, -1 }, { -1, -1, -1, -1, -1 } } };
		std::int64_t ayBodyPixelsPerFrame = -1, ayAddedPixelsPerFrame = -1;  // (53ay) words 10 / 11: body receivers, of which found by this frame's probe alone
		std::int64_t azHairBudgetRaysPerFrame = -1, azPointBudgetPerFrame = -1, azUnreadablePerFrame = -1;  // (53az) words 12 / 13 / 14
		// (50f) Word 3 (pixels with a traced light) is counted on every point trace now. The newest read-back: the point trace it belongs to
		// (PointLightInput serial, 0 = none yet) and how many traces it covered (1 = that trace's own count, contexts are collected in
		// submission order); the latest point trace submitted; the newest trace whose read-back had an extra rank 4 - 5 wanting slots 4 - 5.
		std::uint64_t pointCounterReadTrace = 0;
		std::uint32_t pointCounterReadTraces = 0;
		std::uint64_t pointTracesSubmitted = 0;
		std::uint64_t pointExtraWideWantTrace = 0;
		std::array<std::uint32_t, 64> beamTraced{}, beamBlocked{};
		std::uint64_t beamSamples = 0;
		// (47w) Adaptive skip: the last read-back's counts per engine shadow-map light (per frame), coverageSamples counts the read-backs.
		std::array<PointCoverage, kPointCoverageLights> coverage{};
		std::uint32_t coverageCount = 0;
		std::uint64_t coverageSamples = 0;
		// (53s) Not Through Walls: the last read-back's wall-test words (token << 2 | 1 open / 2 blocked), pairSamples counts the read-backs.
		std::array<std::uint32_t, kPointPairs> pairWords{};
		std::uint64_t pairSamples = 0;
		// (53am) Softness From the Opening: the last read-back's probe words (BeamOpening.h layout), openingSamples counts the read-backs.
		std::array<std::uint32_t, kPointOpeningWords> openingWords{};
		std::uint64_t openingSamples = 0;
		// (46f) RTAO: GPU ms of its dispatch (not inside lastGpuMs' trace), rays per frame (read back late; -1 = not known), last frame traced or not.
		float lastAOGpuMs = -1.0f;
		std::int64_t aoRaysPerFrame = -1;
		bool aoTracedLastFrame = false;
		bool aoAlphaLastFrame = false;
		// (48a) RT reflections step 1: GPU ms of their dispatch (in the RTAO list, its own timestamps), pixels traced per frame (read back late;
		// -1 = not known), traced last frame.
		float lastReflectGpuMs = -1.0f;
		std::int64_t reflectPixelsPerFrame = -1;
		bool reflectTracedLastFrame = false;
		// (48d) The last ExecuteFrame submitted the reflection list and signalled its fence (a WaitForReflections is pending).
		bool reflectSubmittedLastFrame = false;
		// (49b) RT fog: the last ExecuteFrame submitted the fog list (sun / point-light passes) into set fogSetLastFrame.
		bool fogTracedLastFrame = false;
		bool fogSunLastFrame = false;
		bool fogLightsLastFrame = false;
		std::uint32_t fogSetLastFrame = 0;
		std::uint64_t fogFenceLastFrame = 0;  // the fourth fence's value behind it
		// (R8) The fog list ran right behind the point lights (Fog This Frame) and / or traced the water's own lights (Water This Frame).
		bool fogThisFrameLastFrame = false;
		bool waterOwnLastFrame = false;
		// (R8 telemetry, TraceFogCS FogCount; read back a few frames late, -1 = not counted): Fog This Frame: share of the fog cells with a light whose fourth
		// slot is the rest ratio, those cells per frame; Water This Frame: water pixels with a light, lights left without a ray (past the four) and the
		// pixels with such a light, per frame.
		float fogRatioUsed = -1.0f;
		std::int64_t fogLitCells = -1, waterLitPixels = -1, waterUnanswered = -1, waterUnansweredPixels = -1;
		// (46m) Split Trace Sync: the last ExecuteFrame signalled the sun fence between the sun and the point lights.
		bool sunSplitLastFrame = false;
		// (46p) What the submission behind lastPrepGpuMs recorded (set with it).
		Util::FrameTrace::RtPrepWork lastPrepWork{};
		bool parallelBuildsLastFrame = false;  // (46p) the last static batch was built in parallel
	};

	/// (46g) GPU memory carved out of a few large committed buffers ("blocks"), so a BLAS or a character shape
	/// costs no D3D12 resource creation on the render thread (CreateCommittedResource made resident and zeroed its
	/// memory synchronously: 15-125 ms frames right after a cell transition). Ranges are freed behind a fence value
	/// (the same rule as Backend::Retire). Blocks are created ahead of need: on the pool thread while playing, on the
	/// render thread only behind a loading / black screen. Render thread only (except the creation itself).
	struct GpuArena
	{
		struct Block
		{
			ComPtr<ID3D12Resource> resource;
			std::byte* mapped = nullptr;   // upload pools: persistently mapped
			D3D12_GPU_VIRTUAL_ADDRESS va = 0;
			std::uint64_t size = 0;
			std::uint64_t used = 0;        // allocated, deferred frees included
			D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;  // whole-buffer state (pools that transition)
			std::map<std::uint64_t, std::uint64_t> free;  // offset -> size
			std::int64_t adoptedQpc = 0;   // (46i) a new block is never given back before it could be used
			bool live = false;
		};
		struct Deferred
		{
			std::uint64_t fence;
			ArenaAlloc alloc;
			std::uint64_t* counter;  // stat to subtract alloc.size from once it is really free (may be null)
			std::uint64_t bytes;
		};

		const wchar_t* name = L"";
		const char* label = "";  // for the log
		D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT;
		D3D12_RESOURCE_STATES createState = D3D12_RESOURCE_STATE_COMMON;
		bool uav = false;
		std::uint64_t blockBytes = 0;        // usual block size (a larger request gets a block of its own size)
		std::uint64_t alignment = 256;
		std::uint64_t headroom = 0;          // free bytes kept ready while playing (grown on the pool thread)
		std::uint64_t transitionHeadroom = 0;  // ... behind loading / black screens (grown on the render thread)
		std::uint64_t maxBytes = 0;          // hard cap of the reserved total

		std::vector<Block> blocks;           // a released block's slot stays (dead) until reused
		std::vector<Deferred> deferred;
		std::uint64_t reserved = 0;
		std::uint64_t used = 0;
		std::uint64_t wantBytes = 0;         // an allocation that did not fit: the next block must hold it
		bool requestInFlight = false;
		bool failed = false;                 // a block could not be created (the owner decides what goes off)
		// (46i) Idle release: a pool gives its empty blocks back only after no allocation was asked of it for a while
		// (0 = idle since forever: Ray Tracing switched off). 46g released a block in the same upkeep that adopted it
		// whenever the pool was empty (nothing allocated yet) -- after a switch off / on the queue waited for ever.
		std::int64_t lastAskQpc = 0;
		std::int64_t waitSinceQpc = 0;       // an allocation has been waiting for a block since then (0 = none)
		bool waitLogged = false;

		bool Allocate(std::uint64_t a_bytes, ArenaAlloc& o_alloc);
		void Free(const ArenaAlloc& a_alloc, std::uint64_t a_fence, std::uint64_t* a_counter = nullptr, std::uint64_t a_bytes = 0);
		void Collect(std::uint64_t a_completed);
		void Adopt(ComPtr<ID3D12Resource> a_resource, std::byte* a_mapped, std::uint64_t a_size);
		[[nodiscard]] std::uint64_t FreeBytes() const { return reserved > used ? reserved - used : 0; }
		[[nodiscard]] D3D12_GPU_VIRTUAL_ADDRESS Address(const ArenaAlloc& a_alloc) const { return blocks[a_alloc.block].va + a_alloc.offset; }
		[[nodiscard]] ID3D12Resource* Resource(const ArenaAlloc& a_alloc) const { return blocks[a_alloc.block].resource.Get(); }
		[[nodiscard]] std::byte* Mapped(const ArenaAlloc& a_alloc) const { return blocks[a_alloc.block].mapped + a_alloc.offset; }
		void Reset()
		{
			blocks.clear();
			deferred.clear();
			reserved = used = wantBytes = 0;
			requestInFlight = failed = false;
			lastAskQpc = waitSinceQpc = 0;
			waitLogged = false;
		}
	};

	/// (S1.4a C2, specs/spec-s14.md §2.4) The steps whose command lists go to a queue: where each list is executed reads its step's
	/// assignment. Only { DIRECT, NORMAL } exists (the one queue_, Backend.cpp Initialize); any other assignment is refused (logged once)
	/// and the step keeps DIRECT / NORMAL. A later stage may add queues; until then this changes nothing.
	enum class QueueStep : std::uint8_t
	{
		EarlyPrep,  // PrepareFrame's list (Early Prep: builds, skinning ahead of the frame)
		Builds,     // ExecuteFrame's prep list (builds, compactions, skinning, TLAS)
		BuildOnly,  // BuildOnly (loading / black screens)
		Trace,      // the sun trace list
		Point,      // the point-light list
		AO,         // RTAO
		Reflect,    // reflections
		Fog,        // the fog tables
		Count
	};
	struct QueueAssignment
	{
		D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT;
		D3D12_COMMAND_QUEUE_PRIORITY priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
	};

	class Backend
	{
	public:
		~Backend();
		/// (S1.4a C2) Sets a step's queue; false (logged once per step) when the assignment does not exist (only DIRECT / NORMAL does).
		bool SetQueueAssignment(QueueStep a_step, QueueAssignment a_assignment);
		[[nodiscard]] QueueAssignment GetQueueAssignment(QueueStep a_step) const { return queueAssignment_[static_cast<std::size_t>(a_step)]; }

		/// (S0.4 round 6) tools\screplay's RT_POLICY_RECORD3 build only: the per-pixel debug record is uint4. Not part of any recorded input
		/// (the record format is unchanged); the game never calls it.
		void SetDebugPixelFourChannel(bool a_on) { dbgPixelFour_ = a_on; }

		/// Creates the device, queue, fence, pipeline. On failure fills o_reason and returns false.
		/// (54o) a_deferPipelines: everything is made here except the compute pipeline states of the start-up set, which are compiled as
		/// tasks of the compile queue (psoSubmit; the tools: the backend's own threads); the backend is not ready until PollPipelines publishes them (render thread). false = as before.
		bool Initialize(ID3D11Device* a_device, ID3D11DeviceContext* a_context, std::string& o_reason, bool a_deferPipelines = false);

		/// (54o) The deferred start-up pipelines (Initialize with a_deferPipelines).
		enum class PipelinePoll
		{
			kNone,     // no deferred start (never started, or already published)
			kPending,  // workers still compiling
			kReady,    // published now: IsReady()
			kFailed    // the start failed (o_reason); the backend is shut down
		};
		/// Render thread. a_wait: block until the workers are done (behind a loading screen only). Publishes all pipelines at once (the
		/// workers are joined first: their writes happen-before the publication) and sets ready. A pipeline the driver refused: the old
		/// synchronous creation runs again for the whole set, so every fallback and log line is exactly as before.
		/// (54o) a_mayRecreate false (a visible frame): a refused pipeline leaves the set unpublished (kPending) instead of the synchronous re-creation.
		PipelinePoll PollPipelines(bool a_wait, std::string& o_reason, bool a_mayRecreate = true);
		[[nodiscard]] bool PipelinesPending() const { return psoDeferred_; }
		struct PsoTiming
		{
			std::string name;
			std::size_t bytes = 0;
			double ms = 0.0;
			HRESULT hr = S_OK;
			std::uint32_t worker = 0;  // 0 = render thread (direct creation)
		};
		struct StartTimings
		{
			bool deferred = false;          // the last Initialize deferred its pipelines
			double deviceMs = 0.0;          // device, queue, lists, fence, heaps, pools (before CreatePipeline)
			double recordMs = 0.0;          // CreatePipeline: root signatures, descriptor heaps; with deferral the pipelines are only queued
			double psoWallMs = 0.0;         // deferred: first job start to the last job end; direct: the sum of the creations
			double psoSumMs = 0.0;          // the sum of every pipeline's creation time
			double waitedMs = -1.0;         // PollPipelines(a_wait) blocked this long (-1: never waited)
			double publishMs = 0.0;         // the publication (or the fallback re-creation)
			std::uint32_t workers = 0;
			std::uint32_t total = 0;
			bool fallbackRerun = false;     // a refused pipeline: the whole set was made again synchronously
			std::string longestName;
			double longestMs = 0.0;
		};
		[[nodiscard]] const StartTimings& GetStartTimings() const { return startTimings_; }
		/// Pipelines of the deferred start finished so far (the progress line; render thread, reads the workers' atomic counter).
		[[nodiscard]] std::uint32_t PipelinesDone() const
		{
			if (!psoDeferred_ || !psoShared_)
				return startTimings_.total;
			const std::uint32_t remaining = psoShared_->remaining.load(std::memory_order_relaxed);
			return startTimings_.total > remaining ? startTimings_.total - remaining : 0u;
		}
		/// Per pipeline, after the start-up set was published (or made directly). Render thread.
		[[nodiscard]] const std::vector<PsoTiming>& GetPsoTimings() const { return psoTimings_; }
		/// Worker threads for the deferred start (0 = hardware threads / 2, at most 8). Tools only (the plugin uses psoSubmit).
		static void SetPipelineWorkers(std::uint32_t a_workers) { psoWorkerOverride_ = a_workers; }
		/// (54o) The plugin's one compile queue (the ShaderCache's, SIE::ShaderCache::SubmitWork): every pipeline state of the deferred start (the start-up set; the diagnostic
		/// pipelines are made on demand through psoRunNow) is handed over as one task (a_costMs: estimated from the bytecode size; a_run: makes it, on a queue worker). null (the tools): the
		/// backend's own worker threads, as before.
		static inline void (*psoSubmit)(double a_costMs, const char* a_name, std::function<void()> a_run) = nullptr;
		/// (54o) The same queue for a root signature or pipeline state made on demand (CreateRootSig, CreatePso outside the deferred set): a task the
		/// calling thread waits for. null (the tools): made on the calling thread.
		static inline void (*psoRunNow)(const char* a_name, std::function<void()> a_run) = nullptr;
		/// (54o) Every D3D12 compute pipeline state of the backend is made here (start-up set, and on demand: count, near-skip, debug tools,
		/// self-test). a_name: for the log, the timings and the visible-frame compile counter.
		HRESULT CreatePso(const D3D12_COMPUTE_PIPELINE_STATE_DESC& a_desc, ComPtr<ID3D12PipelineState>& o_pso, const char* a_name);
		/// (54o) Every root signature of the backend is made here (timed, reported like the pipeline states).
		HRESULT CreateRootSig(ID3DBlob* a_blob, ComPtr<ID3D12RootSignature>& o_root, const char* a_name);
		/// (54o) Called for every pipeline state (a_kind 0) and root signature (1) the backend makes: name, ms; a_background: made by a worker
		/// (reported when published); a_diagnostic: an on-demand diagnostic set. Set by the plugin (Util::RuntimeCompile); null in tools.
		static inline void (*psoHook)(int a_kind, const char* a_name, double a_ms, bool a_background, bool a_diagnostic) = nullptr;
		/// Releases everything. a_waitForGpu: a bounded CPU wait so resources can go now (exit / disable only).
		/// (54o-b) An orderly Shutdown keeps the session pipeline cache (the device and every root signature / pipeline state made on it); a
		/// failed or removed device drops it.
		void Shutdown(bool a_waitForGpu);
		[[nodiscard]] bool IsReady() const { return ready_; }
		/// (54o-b) The session pipeline cache holds every root signature and pipeline state of the start-up set (made by an earlier start of
		/// this session on the device it keeps): a start now compiles nothing (Initialize takes them from the cache and is ready at once), so
		/// it may run on any frame. false: a start compiles, so it waits for a loading screen or a main-menu frame.
		/// (54o-b review a) Also checks the kept device: not removed and on a_gameDevice's adapter (same LUID); otherwise drops the cache.
		[[nodiscard]] bool StartupSetKept(ID3D11Device* a_gameDevice);
		/// (54o-b review b) Try Again: drops the refusals kept in the cache so the driver is asked again (that start then compiles).
		void ForgetRefusals();
		/// (54e) The D3D12 device was removed (the flight recorder's marker and its automatic save). Cheap; called only while the recorder is on.
		[[nodiscard]] bool DeviceRemoved() const { return deviceRemovedSeen_ || (device_ && FAILED(device_->GetDeviceRemovedReason())); }
		/// (54e review F2) A device removal seen by Fail(): kept across Shutdown (which drops the device in the same frame), so the next frame's
		/// Flight Recorder still sees it. Cleared only by TakeDeviceRemoved (the recorder, once it has saved).
		bool TakeDeviceRemoved()
		{
			const bool seen = DeviceRemoved();
			deviceRemovedSeen_ = false;
			return seen;
		}
		void ClearDeviceRemovedSeen() { deviceRemovedSeen_ = false; }  // (54e review F2) the recorder is off: nothing to save

		/// Shared textures sized to the game's shadow mask. Recreated when the size changes.
		bool EnsureTextures(std::uint32_t a_width, std::uint32_t a_height, std::string& o_reason);
		[[nodiscard]] ID3D11UnorderedAccessView* DepthMaskUAV() const { return depthMask_.uav11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* DepthMaskSRV() const { return depthMask_.srv11.Get(); }
		[[nodiscard]] ID3D11Texture2D* DepthMaskTexture() const { return depthMask_.resource11.Get(); }  // (47u)
		/// (47u) The after-ready fence (FrameInput::afterReady): D3D11 signals it, our queue waits for it before the RTAO list. False:
		/// not available (the caller keeps the 47t order).
		bool EnsureAfterReadyFence();
		[[nodiscard]] ID3D11ShaderResourceView* VisibilitySRV() const { return visibility_.srv11.Get(); }

		/// Queues a BLAS build for this geometry (takes it). Built over the next frames.
		BlasHandle CreateBlas(std::unique_ptr<ChunkGeometry> a_geometry)
		{  // (54c) recorded while a pair is armed (BackendRecord.h)
			RecScope rec(recorder_, RecOp::CreateBlas, a_geometry);
			return rec.Ret(CreateBlasBody(std::move(a_geometry)));
		}
		/// The BLAS goes away once the GPU is done with every submission that may use it.
		void ReleaseBlas(BlasHandle a_handle);
		void ReleaseAllBlas();
		[[nodiscard]] bool IsBlasBuilt(BlasHandle a_handle) const;
		/// (47q) The local box of a BLAS's vertices (as the self-check uses it); false = unknown handle or empty.
		bool GetBlasBounds(BlasHandle a_handle, float o_min[3], float o_max[3]) const
		{
			if (a_handle >= blas_.size() || blas_[a_handle].boundsMin[0] > blas_[a_handle].boundsMax[0])
				return false;
			std::copy_n(blas_[a_handle].boundsMin, 3, o_min);
			std::copy_n(blas_[a_handle].boundsMax, 3, o_max);
			return true;
		}

		/// (48a) Bytes of a built BLAS (0 = unknown / not built yet).
		[[nodiscard]] std::uint64_t BlasBytes(BlasHandle a_handle) const { return a_handle < blas_.size() ? blas_[a_handle].bytes : 0; }

		/// Records and submits this frame's D3D12 work between two GPU-side fence waits.
		/// Returns false when nothing was traced (busy ring or a failure; see LastError()).
		bool ExecuteFrame(const FrameInput& a_input)
		{  // (54c) recorded while a pair is armed (BackendRecord.h)
			bool result = false;
			if (a_input.alphaRules != 0u || alphaRules_ != 0u) [[unlikely]]
				ApplyAlphaRules(a_input);  // (R3 / R4) the records' rule bits for the families on (nothing while both are and were off)
			if (recorder_ && recorder_->ExecuteFrameHook(*this, a_input, false, result)) [[unlikely]]
				return result;
			if (a_input.hairTwinPolicy || !hairTwinFlagged_.empty()) [[unlikely]]
				return ExecuteFrameHairTwin(a_input);  // (54e) the S0.4 policy switch (never on in game)
			return ExecuteFrameImpl(a_input);
		}
		/// (45n) Early Prep: at the start of the frame (before the shadow maps) records and submits this frame's
		/// BLAS builds, compactions, character uploads and skinning (a_input.skinDraws / skinBones / build budget)
		/// on a command context it keeps for the frame; the next ExecuteFrame then records only the TLAS and the
		/// trace on it. Nothing waits (CPU or GPU). False = nothing submitted (ExecuteFrame then does everything).
		bool PrepareFrame(const FrameInput& a_input)
		{  // (54c) recorded while a pair is armed (BackendRecord.h)
			bool result = false;
			if ((a_input.alphaRules & kAlphaRuleHair) != 0u) [[unlikely]]
				NoteHairTwinBones(a_input);  // (R3) draw copies: the bones go with Early Prep (before the recorder: a recorded pair traces what the game shows)
			if (recorder_ && recorder_->ExecuteFrameHook(*this, a_input, true, result)) [[unlikely]]
				return result;
			if (a_input.hairTwinPolicy) [[unlikely]]
				NoteHairTwinBones(a_input);  // (54e) Hair Density Counted Once: the bones go with Early Prep (and only for draws skinned this frame)
			return PrepareFrameImpl(a_input);
		}
		/// (45n) A frame prepared by PrepareFrame that will not trace: the context is released with a D3D12
		/// signal (no D3D11 involvement). No-op when nothing is prepared.
		void AbandonPrepared();
		[[nodiscard]] bool HasPrepared() const { return prepared_; }
		/// (45n) Retired D3D12 objects the GPU is done with are released on a worker thread (freeing committed
		/// resources costs about 0.5 ms per character shape on the render thread). Worker: ms of the last batch released and objects released since start.
		[[nodiscard]] float LastWorkerReleaseMs() const { return workerReleaseMs_.load(std::memory_order_relaxed); }
		[[nodiscard]] std::uint64_t WorkerReleased() const { return workerReleased_.load(std::memory_order_relaxed); }
		/// (45l) With FrameInput::deferWait: the D3D11 queue waits (on the GPU) for the last trace now.
		/// No-op when nothing is pending. Returns the CPU ms of the call.
		float WaitForTrace();
		[[nodiscard]] bool TraceWaitPending() const { return pendingWait_ != 0; }
		/// (46m) Split Trace Sync: the D3D11 queue waits (on the GPU) for the sun trace alone (the sun fence). No-op when
		/// the last trace was not split (or the wait was taken). WaitForTrace() covers it too (the sun list runs first).
		float WaitForSun();
		[[nodiscard]] bool SunWaitPending() const { return pendingSunWait_ != 0; }
		/// (45k) Loading screens: BLAS builds and compactions only (no trace, no D3D11 interop), with a
		/// larger cap. Never waits; false when no command context is free or nothing is queued.
		/// (46g) a_cpuMs: render-thread budget for the builds / compactions / character uploads of this submission.
		bool BuildOnly(std::uint32_t a_triangleBudget, std::uint32_t a_maxBuilds, float a_cpuMs = 2.0f);
		[[nodiscard]] std::uint32_t QueuedBuilds() const { return static_cast<std::uint32_t>(buildQueue_.size()); }
		/// (46g) Character shapes created but not uploaded yet.
		[[nodiscard]] std::uint32_t PendingSkinUploads() const { return static_cast<std::uint32_t>(skinUploadQueue_.size()); }
		/// (46g) Behind a loading screen or the black screen after it: the pools grow to their larger headroom on the
		/// render thread (nothing is visible), scratch / TLAS / per-context buffers are sized ahead (Prewarm).
		void SetTransition(bool a_transition)
		{
			RecScope rec(recorder_, RecOp::SetTransition, a_transition);
			transition_ = a_transition;
		}
		/// (46i) Ray Tracing switched off: no transition, the pools forget growth they wanted and give their empty
		/// blocks back as soon as the released scene's ranges are retired (switching on again starts from clean pools).
		void OnSwitchedOff();
		/// (46i) The pools for the log: per pool reserved / used MB, blocks, a waiting allocation, a request in flight.
		[[nodiscard]] std::string PoolSummary() const;
		/// (46i) Ms the oldest waiting pool allocation has waited for a block (0 = none waits).
		[[nodiscard]] double PoolWaitMs() const;
		/// (46g) Start of a frame: the per-frame pool counters start from zero.
		void BeginFrame()
		{
			RecScope rec(recorder_, RecOp::BeginFrame);
			stats_.pools.syncBlocksLastFrame = 0;
			stats_.pools.allocFailsLastFrame = 0;
			stats_.pools.pumpMsLastFrame = 0.0f;
			stats_.prep = {};
		}
		[[nodiscard]] bool InTransition() const { return transition_; }
		/// (46g) Grows what a destination's first frames would otherwise create on the render thread: pool headroom,
		/// the shared scratch buffers, the TLAS and the free contexts' instance / bone buffers. Bounded by a_cpuMs.
		void Prewarm(float a_cpuMs, bool a_characters);
		/// (46g) Character uploads made since start (for the per-phase transition log).
		[[nodiscard]] std::uint64_t SkinUploadsTotal() const { return skinUploadsTotal_; }

		/// (46p) Trace submissions recorded so far (the newest RtPrepWork::submission).
		[[nodiscard]] std::uint64_t SubmissionsTotal() const { return submissions_; }
		/// (46p) Keep Our GPU Memory Resident: our video-memory resources (pools, TLAS, scratch, shared textures) get
		/// D3D12_RESIDENCY_PRIORITY_HIGH (else NORMAL). Applied to what exists when it changes, and to every later creation.
		void SetResidencyHigh(bool a_high);
		[[nodiscard]] bool ResidencyHigh() const { return residencyHigh_.load(std::memory_order_relaxed); }
		/// (46p) Ray Tracing switched off: the shared textures, scratch buffers and the TLAS go (behind the fence, Retire);
		/// recreated on the next switch-on. The pools already give their empty blocks back (OnSwitchedOff).
		void ReleaseIdleResources();

		/// (46q) Submit on a Worker Thread (always, 47m): every call on our D3D12 queue (ExecuteCommandLists, Signal, Wait) is
		/// handed, in order, to a submit thread at the end of each recording step; the render thread only records and does the
		/// D3D11 side (Signal / Wait). Internal fallback: should the thread not start, the calls are made right away (46p).
		[[nodiscard]] bool SubmitWorkerInEffect() const { return submitOn_; }
		/// (46q) The submit thread since the last call: batches handed over, longest batch (ms in D3D12 calls), the latest
		/// batch's wait to start (ms from hand-over), the longest single call (ms); -1 = none.
		struct SubmitSample
		{
			std::uint32_t batches = 0;
			float maxBatchMs = -1.0f;
			float lastLagMs = -1.0f;
			float maxLagMs = -1.0f;
			float maxCallMs = -1.0f;
		};
		SubmitSample TakeSubmitSample();
		/// (46q) Builds budgeted by GPU time (always, 47m): the static BLAS builds and merged-character builds of a frame are
		/// bounded by a GPU-time budget (kBudgetGpuMs, from the measured GPU ms per triangle), merged-character builds by a count
		/// too (kGroupBuildCap), and a merged character BLAS not drawn on a frame is kept kGroupGraceMs before it goes.
		struct BudgetSample
		{
			float msPerMillionTris = -1.0f;   // EMA of the measured GPU ms per million triangles built (-1 = no sample yet)
			float prepBaseMs = -1.0f;         // EMA of the prep GPU ms on frames without builds
			std::uint32_t triBudget = 0;      // this frame's static triangle budget (0 = not budgeted)
			std::uint32_t groupsDeferred = 0; // merged-character builds put off this frame (cap / budget)
			std::uint32_t groupsKept = 0;     // merged-character BLASes alive without a draw this frame (grace)
			std::uint32_t staticDeferred = 0; // static builds the budget stopped short of this frame (still queued)
		};
		[[nodiscard]] const BudgetSample& GetBudgetSample() const { return budget_; }

		/// (45e) True when ExecuteFrame will find a free command context. Only the GPU completing
		/// work can change the answer from false to true, never back, so a yes at the start of the
		/// frame still holds when the frame's trace is recorded.
		[[nodiscard]] bool HasFreeContext() const
		{
			if (!ready_ || failed_ || !fence_)
				return false;
			const std::uint64_t completed = fence_->GetCompletedValue();
			const std::uint64_t aoCompleted = AOCompleted();
			for (const auto& context : contexts_)
				if (ContextFree(context, completed, aoCompleted))
					return true;
			return false;
		}

		/// Frees retired resources the GPU is done with (also while nothing is traced).
		void Tick()
		{
			RecScope rec(recorder_, RecOp::Tick);
			if (ready_)
				CollectRetired();
		}

		// (45h) Alpha-tested casters. All of it is created on first use only (never with the switch off).
		/// The alpha variant of the trace pipeline exists (the driver accepted it).
		[[nodiscard]] bool AlphaAvailable() const { return ready_ && !failed_ && alphaPipeline_ && alphaFault_.empty(); }
		/// Registers the texture a shape's cut-out comes from: the game's texture itself when it is
		/// shareable, else a 256x256 alpha copy made on D3D11 (RecordAlphaCopies). Counted per user.
		AlphaTexture AcquireAlphaTexture(ID3D11Texture2D* a_texture, ID3D11ShaderResourceView* a_view)
		{
			RecScope rec(recorder_, RecOp::AcquireAlphaTexture, a_texture, a_view);
			return rec.Ret(AcquireAlphaTextureBody(a_texture, a_view));
		}
		void ReleaseAlphaTexture(AlphaTexture a_texture);
		[[nodiscard]] bool IsAlphaTextureReady(AlphaTexture a_texture) const;
		/// The per-shape record; a_blas must be an alpha BLAS (CreateBlas with alphaUV).
		std::uint32_t CreateAlphaInfo(BlasHandle a_blas, AlphaTexture a_texture, const AlphaMaterial& a_material)
		{
			RecScope rec(recorder_, RecOp::CreateAlphaInfo, a_blas, a_texture, a_material);
			return rec.Ret(CreateAlphaInfoBody(a_blas, a_texture, a_material));
		}
		void ReleaseAlphaInfo(std::uint32_t a_info);
		/// D3D11, before ExecuteFrame: makes up to a_max pending alpha copies with a_shader (AlphaMaskCS).
		void RecordAlphaCopies(ID3D11ComputeShader* a_shader, std::uint32_t a_max);
		/// Nothing uses the alpha resources any more (switch off and the scene released).
		[[nodiscard]] bool AlphaIdle() const { return alphaTextureIndex_.empty() && alphaInfoLive_ == 0 && alphaUvUsed_ == 0; }
		void ReleaseAlphaResources();
		/// Set when an alpha resource could not be created: the feature turns the switch off.
		[[nodiscard]] const std::string& AlphaFault() const { return alphaFault_; }
		void ClearAlphaFault()
		{
			RecScope rec(recorder_, RecOp::ClearAlphaFault);
			alphaFault_.clear();
		}
		[[nodiscard]] const AlphaStats& GetAlphaStats() const { return alphaStats_; }
		/// Format of the copy layers for AlphaMaskCS (R8_UNORM, or R8G8B8A8_UNORM where R8 is not shareable).
		[[nodiscard]] bool AlphaCopiesRgba() const { return alphaLayerFormat_ == DXGI_FORMAT_R8G8B8A8_UNORM; }

		// (45i) Skinned characters. Created on first use only (never with the switch off).
		/// The skinning shader and the character variants of the trace pipeline exist.
		/// (With the alpha variant present, its character counterpart is needed too: a frame may hold both.)
		[[nodiscard]] bool SkinAvailable() const
		{
			return ready_ && !failed_ && skinPipeline_ && charPipeline_ && (charAlphaPipeline_ || !alphaPipeline_) && skinFault_.empty();
		}
		/// Character variant with alpha-tested parts (hair) available too.
		[[nodiscard]] bool SkinAlphaAvailable() const { return SkinAvailable() && charAlphaPipeline_ && AlphaAvailable(); }
		/// Takes the geometry; its buffers are created and uploaded over the next frames (a few per
		/// frame). kInvalidSkin when refused (counted: VRAM budget, size, alpha texcoord buffer).
		SkinHandle CreateSkinShape(std::unique_ptr<SkinGeometry> a_geometry)
		{
			RecScope rec(recorder_, RecOp::CreateSkinShape, a_geometry);
			return rec.Ret(CreateSkinShapeBody(std::move(a_geometry)));
		}
#ifndef SKYRIM
		/// (54r F1) The tools only (screplay): a stream recorded before the weight term (SkinGeometry tag < 4) gives its shapes the term
		/// CharacterCore::CaptureSkin makes from the capture's own vertex data, so the replay's version entries carry it as the plugin's do.
		void ReplaySetSkinWeightErr(SkinHandle a_shape, float a_weightErr)
		{
			if (a_shape < skins_.size())
				skins_[a_shape].weightErr = a_weightErr;
		}
		/// (F2-D) The tools only: likewise the skin bit (CaptureSkin's ShapeClassify IsSkinMaterial) for a stream recorded before it (tag < 5).
		void ReplaySetSkinSkin(SkinHandle a_shape, bool a_skin)
		{
			if (a_shape < skins_.size())
				skins_[a_shape].skin = a_skin;
		}
#endif
		/// Its GPU resources go once every submission that may use them has completed.
		void ReleaseSkinShape(SkinHandle a_shape);
		/// Built at least once: from now on it is skinned, refit and traced on every frame it is drawn.
		[[nodiscard]] bool IsSkinShapeReady(SkinHandle a_shape) const;
		/// The record of an alpha-tested skinned shape (texture, threshold), as CreateAlphaInfo.
		std::uint32_t CreateSkinAlphaInfo(SkinHandle a_shape, AlphaTexture a_texture, const AlphaMaterial& a_material)
		{
			RecScope rec(recorder_, RecOp::CreateSkinAlphaInfo, a_shape, a_texture, a_material);
			return rec.Ret(CreateSkinAlphaInfoBody(a_shape, a_texture, a_material));
		}
		/// (53k) Character Refresh: Update in Place. New rest positions (3 floats per vertex, the mesh's own space as captured) for a live shape made
		/// with SkinGeometry::keepRest: not uploaded yet -> into its pending geometry; else re-uploaded into its rest range by the next RecordSkinning
		/// (before the skinning). Same handle, serial, BLAS / merged member list. False: not possible (other vertex count, no CPU copy).
		bool UpdateSkinRest(SkinHandle a_shape, const float* a_positions, std::uint32_t a_vertexCount)
		{
			RecScope rec(recorder_, RecOp::UpdateSkinRest, a_shape, std::span<const float>(a_positions, a_positions ? static_cast<std::size_t>(a_vertexCount) * 3 : 0), a_vertexCount);
			return rec.Ret(UpdateSkinRestBody(a_shape, a_positions, a_vertexCount));
		}
		/// (53k) Whether the shape has rest positions it was not skinned with yet (its next draw must skin it: no still-pose / off-frame reuse).
		[[nodiscard]] bool SkinRestStale(SkinHandle a_shape) const;
		/// (54k, scene snapshot) The rest pose this backend holds for a live keepRest shape: positions as last refreshed (UpdateSkinRest), the
		/// normals of its creation (a refresh leaves them). Null vertices: not live, not keepRest, no CPU copy. Valid until the next call.
		struct HeldRest
		{
			const std::vector<SkinVertex>* vertices = nullptr;
			const std::vector<std::uint32_t>* normals = nullptr;  // octahedral snorm16 x 2 per vertex; null = the shape has none
			std::uint32_t refreshes = 0;                          // refreshes taken after the upload
		};
		[[nodiscard]] HeldRest SkinHeldRest(SkinHandle a_shape) const;
		/// (53k) Whether a live shape could take UpdateSkinRest (made with keepRest).
		[[nodiscard]] bool SkinRestKept(SkinHandle a_shape) const;
		/// (53k) Keep Materials When Characters Refresh: one more user of a live material (the replacement shape); false when it is not live.
		bool RetainMaterial(std::uint16_t a_material)
		{
			RecScope rec(recorder_, RecOp::RetainMaterial, a_material);
			return rec.Ret(RetainMaterialBody(a_material));
		}
		[[nodiscard]] bool SkinIdle() const { return skinLive_ == 0; }
		/// Scratch and bone uploads (only when SkinIdle()).
		void ReleaseSkinResources();
		/// Set when a skinning resource could not be created: the feature turns the switch off.
		[[nodiscard]] const std::string& SkinFault() const { return skinFault_; }
		void ClearSkinFault()
		{
			RecScope rec(recorder_, RecOp::ClearSkinFault);
			skinFault_.clear();
		}
		[[nodiscard]] const SkinStats& GetSkinStats() const { return skinStats_; }
		/// (54n E) Smooth Coarse Heads can run: the Phong pipelines exist (made with the merged skinning's root signature).
		[[nodiscard]] bool SkinTessAvailable() const { return skinTessPipeline_ && skinTessNormalsPipeline_ && skinMergedRootSignature_; }
		/// (53v) The character normals' counters (the owner unit, BackendNormals.cpp).
		[[nodiscard]] const NormalsStats& GetNormalsStats() const { return normals_.stats; }
		/// (50p) "Characters: Keep Shadows While Rebuilding" (RecordSkinning's merged builds): F1 a changed member list that cannot be built this
		/// frame keeps the group's last built BLAS in the TLAS (at most kSkinHoldMaxFrames frames of budget waits, then its build is forced);
		/// F2 changed lists first, no periodic rebuild while one waits. Off: the 50o scheduling exactly.
		void SetSkinKeep(bool a_on)
		{
			RecScope rec(recorder_, RecOp::SetSkinKeep, a_on);
			skinKeep_ = a_on;
		}
		/// (S3.1a C5, s31-definitions S31.2) Diagnostics > Count Unanswered Lights (not saved, default off): on = the count variants
		/// (TracePointLights{,Alpha,NearSkip,NearSkipAlpha}Count, TraceHairCount, TraceReflectMat{,Alpha}Count; the production shaders plus
		/// RT_COUNT_UNANSWERED, outputs byte-equal: tools gate (cnt)) replace production, created on first use. Not recorded (the replay sets it
		/// with --switch countUnanswered).
		void SetCountUnanswered(bool a_on) { countWanted_ = a_on; }
		/// Whether the count variants ran in the last point / hair / reflection submission, and why not.
		[[nodiscard]] std::string CountUnansweredStatus() const;
		/// (S1.4a C4) Diagnostics > Merged Skin Dispatch: on = one skinning dispatch (and one surface-record dispatch) per frame, off = one per
		/// shape (the old path). The same outputs either way (screplay compares them byte for byte).
		void SetMergedSkin(bool a_on)
		{
			RecScope rec(recorder_, RecOp::SetMergedSkin, a_on);
			if (a_on != mergedSkin_) {  // (fix SF3) the status starts over: nothing of the other path's frames is reported
				skinningFrames_ = 0;
				mergedDispatchesLastFrame_ = 0;
				mergedSkinOff_.clear();
				mergedSurfaceOff_.clear();
			}
			mergedSkin_ = a_on;
		}
		/// (S1.4a C4; fix SF3) The merged path's state for the menu and the F7 header: off (switch), not running (pipelines, or the last skinning
		/// frame fell back: reason), idle (nothing skinned since Ray Tracing started), partly (the last surface pass fell back: reason), running.
		enum class MergedSkinState
		{
			Off,
			NotRunning,
			Idle,
			Partly,
			Running
		};
		[[nodiscard]] MergedSkinState GetMergedSkinState() const;
		/// The reason that goes with NotRunning / Partly (empty otherwise).
		[[nodiscard]] const std::string& MergedSkinReason() const;
		/// One line: "off (switch)", "not running: <reason>", "idle (no character skinned yet)", "partly: surface pass on the per-shape path
		/// (<reason>)", "running (<n> merged dispatch(es) on the last skinning frame)".
		[[nodiscard]] std::string MergedSkinStatus() const;
		/// (fix54m F2) One line for the menu: live world cut-out shapes that are two-sheet cloths, the largest gap measured.
		[[nodiscard]] std::string WorldSheetStatus() const;
		/// (fix54m F4) "New Rules: Ray Start: Smooth Start on World Surfaces": the world surface records' state (BackendNormals.cpp).
		[[nodiscard]] std::string WorldSurfStatus() const;
		[[nodiscard]] bool MergedSkinWanted() const { return mergedSkin_; }
		[[nodiscard]] std::uint32_t MergedDispatchesLastFrame() const { return mergedDispatchesLastFrame_; }
		static constexpr std::uint32_t kSkinHoldMaxFrames = 4;
		/// (50p) D1: a character group traced on the last recorded frame without an instance now (or held by F1), with the reason.
		enum class SkinGroupMiss : std::uint8_t
		{
			None = 0,
			BuildBudget,   // the GPU-time triangle budget of merged builds was used up
			BuildCap,      // kGroupBuildCap merged builds this frame already
			PoolAlloc,     // its grown BLAS could not be allocated (the pool grows on its thread)
			Prebuild,      // the driver's prebuild info was empty
			NotUploaded,   // no member uploaded / skinned this frame
			Other
		};
		struct SkinGroupEvent
		{
			std::uint32_t key = 0;    // Characters' actor serial (SkinDraw::group)
			std::uint32_t owner = 0;  // SkinDraw::owner
			bool npc = false;
			bool held = false;        // F1 kept the last built BLAS (else: no instance this frame)
			SkinGroupMiss reason = SkinGroupMiss::None;
			std::uint32_t groupBuildsNow = 0;
			std::uint64_t trisUsed = 0, triBudget = 0, trisNeeded = 0;
			bool periodicTookSlot = false;  // a periodic rebuild took this frame's first (guaranteed) merged build
			std::uint32_t holdFrames = 0;
			std::uint64_t recordFrame = 0;
		};
		/// The events since the last call (render thread; RecordSkinning may run on the recording thread).
		std::vector<SkinGroupEvent> TakeSkinGroupEvents()
		{
			RecScope rec(recorder_, RecOp::TakeSkinGroupEvents);
			std::scoped_lock lock(skinEventMutex_);
			std::vector<SkinGroupEvent> events;
			events.swap(skinEvents_);
			return events;
		}
		/// Instance mask of character instances (TraceShadowsCS kCharacterMask); every other instance is 0xFF.
		static constexpr std::uint32_t kCharacterMask = 0x02;
		/// (45l) Instance mask of the other actors' parts (TraceShadowsCS kNpcMask): the player keeps kCharacterMask.
		static constexpr std::uint32_t kNpcMask = 0x04;
		/// VRAM for skinned characters (buffers + BLASes); shapes past it keep their shadow-map shadow.
		static constexpr std::uint64_t kSkinBudgetBytes = 512ull << 20;
		static constexpr std::uint64_t kCharSurfMaxRecords = CharacterNormalsLayout::kMaxRecords;   // (53v) character normals records (128 MB at most; past it: no records)
		static constexpr std::uint64_t kCharSurfRecordBytes = CharacterNormalsLayout::kRecordBytes;  // (53v) SkinCharactersCS SKIN_SURFACE record

		// (47l) Foliage sway (BackendWind.cpp). Its pipeline is created with the others; everything else on first use only.
		/// The posing shader exists and nothing of the wind path failed.
		[[nodiscard]] bool WindAvailable() const { return ready_ && !failed_ && windPipeline_ && windFault_.empty(); }
		/// (47n) A wind source: one tree-animated engine mesh (rest vertices, indices), uploaded once and shared by its instances.
		/// Returns its index (the caller holds one reference: ReleaseWindSource), UINT32_MAX when refused (counted).
		std::uint32_t CreateWindSource(std::unique_ptr<WindGeometry> a_geometry)
		{
			RecScope rec(recorder_, RecOp::CreateWindSource, a_geometry);
			return rec.Ret(CreateWindSourceBody(std::move(a_geometry)));
		}
		/// (47n) Drops the caller's reference; the source goes (behind the fence) once no instance uses it either.
		void ReleaseWindSource(std::uint32_t a_source);
		/// (47n) One instance's wind BLAS over a source (its own posed vertices and BLAS): a BlasHandle in the Queued state, built at the
		/// mean pose of a_amplitude over the next frames, then refit whenever its pose (SetWindPose) changes. ReleaseBlas releases it
		/// like any BLAS. kInvalidBlas when refused (counted).
		BlasHandle CreateWindBlas(std::uint32_t a_source, float a_amplitude)
		{
			RecScope rec(recorder_, RecOp::CreateWindBlas, a_source, a_amplitude);
			return rec.Ret(CreateWindBlasBody(a_source, a_amplitude));
		}
		/// (47n) This frame's pose of a wind BLAS: the vertex shader's TreeParams.y (wind magnitude), .z (amplitude), .w (leaf frequency)
		/// and WindTimers.x, as the engine's BSLightingShader::SetupGeometry computes them for that instance.
		void SetWindPose(BlasHandle a_handle, float a_magnitude, float a_amplitude, float a_frequency, float a_timer);
		/// (47u) Skip Updates That Cannot Affect the Image: this frame, no ray can reach the plant (Scene, from the early region and its
		/// hysteresis): its refit is skipped (its BLAS keeps the pose it has). Set once per frame with its pose; clears the late mark.
		void SetWindCull(BlasHandle a_handle, bool a_cull);
		/// (47u) The plant's box in its mesh space, covering every pose its BLAS can hold now or after this frame's refit (rest box grown by
		/// 1.1 x the largest amplitude of the mean, the posed and this frame's pose along each axis). False: unknown (treat as reachable).
		bool GetWindReachBox(BlasHandle a_handle, float o_lo[3], float o_hi[3]) const;
		/// (47u) Culled this frame and its BLAS not at this frame's pose.
		[[nodiscard]] bool WindCulledStale(BlasHandle a_handle) const;
		/// (47u) A culled plant some ray of the frame can reach after all (the exact region): refit this frame before the TLAS (the late
		/// refits of ExecuteFrame, or RecordWind's own on a frame without Early Prep).
		void SetWindLate(BlasHandle a_handle);
		[[nodiscard]] bool WindIdle() const { return windLive_ == 0 && windSourcesLive_ == 0; }
		/// The wind scratch buffer (only when WindIdle()).
		void ReleaseWindResources();
		[[nodiscard]] const std::string& WindFault() const { return windFault_; }
		void ClearWindFault()
		{
			RecScope rec(recorder_, RecOp::ClearWindFault);
			windFault_.clear();
		}
		[[nodiscard]] const WindStats& GetWindStats() const { return windStats_; }
		/// VRAM for wind meshes (buffers + BLASes); meshes past it stay frozen.
		static constexpr std::uint64_t kWindBudgetBytes = 384ull << 20;

		// (46b) Point-light shadows. Their textures / buffers are created on first use only.
		/// The point-light trace pipeline exists (the driver accepted it) and nothing of it failed.
		[[nodiscard]] bool PointAvailable() const { return ready_ && !failed_ && pointPipeline_ && pointFault_.empty(); }
		/// (46c) The point-light trace's alpha-tested variant (cut-outs such as Window Shadows Ultimate's window masks) exists.
		[[nodiscard]] bool PointAlphaAvailable() const { return PointAvailable() && pointAlphaPipeline_ && AlphaAvailable(); }
		/// (46c) The last point-light trace used the alpha-tested variant.
		[[nodiscard]] bool PointAlphaLastFrame() const { return pointAlphaLastFrame_; }
		/// Shared textures (sized like the shadow mask) for the point-light trace. False = not available
		/// (PointFault() says why; the rest of Ray Tracing goes on).
		bool EnsurePointTextures(std::uint32_t a_width, std::uint32_t a_height);
		/// Retires the point-light textures and buffers (switch off).
		void ReleasePointResources();
		[[nodiscard]] ID3D11ShaderResourceView* PointVisibilitySRV() const { return pointVis_.srv11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* PointSourcesSRV() const { return pointIdx_.srv11.Get(); }
		[[nodiscard]] const std::string& PointFault() const { return pointFault_; }
		void ClearPointFault()
		{
			RecScope rec(recorder_, RecOp::ClearPointFault);
			pointFault_.clear();
		}
		[[nodiscard]] std::uint64_t PointBytes() const { return pointBytes_; }
		// (53aj) Hair: Own Shadow Rays: the hair layer (53ax: R16G16B16A16_UINT, render size; D3D12 UAV in the point table, D3D11 SRV at Lighting t56).
		bool EnsureHairLayer(std::uint32_t a_width, std::uint32_t a_height);
		void ReleaseHairLayer();
		/// (53ax) A failed creation is not retried at the same size (53aj retried every frame: 14k log lines in 12 min); a size change or
		/// ResetHairLayerFailure (the switches went off and on) retries. Empty = no failure.
		[[nodiscard]] const std::string& HairLayerFailure() const { return hairLayerFailure_; }
		void ResetHairLayerFailure()
		{
			RecScope rec(recorder_, RecOp::ResetHairLayerFailure);
			hairLayerFailure_.clear();
			hairLayerFailW_ = hairLayerFailH_ = 0;
		}
		[[nodiscard]] bool HairLayerReady() const { return hairLayer_.resource12 && hairPipeline_; }
		[[nodiscard]] bool HairPassAvailable() const { return PointAlphaAvailable() && hairPipeline_; }
		[[nodiscard]] ID3D11ShaderResourceView* HairLayerSRV() const { return hairLayer_.srv11.Get(); }
		[[nodiscard]] std::uint64_t HairLayerBytes() const { return hairLayerBytes_; }
		/// The last ExecuteFrame recorded the hair pass (its result is covered by WaitForTrace()).
		[[nodiscard]] bool HairRecordedLastFrame() const { return hairRecorded_; }
		/// (U3-3, refout contract "character RT shadow" U3) The per-pixel reference normal of Lighting's terminator term (RayTracing/ShadingTerminator.hlsli,
		/// PS t67; xyz = n / 2 + 1/2, w 1, 0 = none): written by the ONE trace pass of the last ExecuteFrame that wrote it (the sun's, else the point
		/// trace's: TraceShadowsCS / TracePointLightsCS via Visibility.hlsli ReferenceNormalStore), cleared before it. Null when no pass wrote it.
		[[nodiscard]] ID3D11ShaderResourceView* RefNormalSRV() const { return refNormalRecorded_ ? refNormal_.srv11.Get() : nullptr; }
		/// (contract S3) The shape is in the last frame's TLAS as a cut-out whose rays take its coverage (not a fur shell: the fur rule replaces it).
		[[nodiscard]] bool CutoutTraced(SkinHandle a_shape) const { return a_shape < skins_.size() && skins_[a_shape].live && cutoutFrame_ != 0 && skins_[a_shape].cutoutFrame == cutoutFrame_; }
		/// (F2-D) The surface identity the last frame's trace wrote (Visibility.hlsli SurfaceIdentityStore), for the D3D11 no-answer fills (t28)
		/// and (contract S3) Lighting's garment layers (PS t68); null when no pass wrote it (then no pixel has a donor there).
		[[nodiscard]] ID3D11ShaderResourceView* SurfIdSRV() const { return surfIdRecorded_ ? surfId_.srv11.Get() : nullptr; }

		/// (U3-3) Its size in bytes (render size x 4; 0 while it does not exist).
		[[nodiscard]] std::uint64_t RefNormalBytes() const { return refNormal_.resource11 ? static_cast<std::uint64_t>(textureWidth_) * textureHeight_ * 4u : 0u; }
		/// (47i) Point Light Shadows on Water: last frame's water distance (R32F; D3D11 writes it after the water draws, the trace
		/// reads it) and the visibility traced from the water (RGBA8, same slots as PLVis). Created on use, sized like the point
		/// textures; false = not available.
		bool EnsurePointWaterTextures();
		void ReleasePointWaterTextures();
		[[nodiscard]] bool PointWaterReady() const { return pointWaterDist_.resource12 && pointWaterVis_.resource12; }
		[[nodiscard]] ID3D11UnorderedAccessView* PointWaterDistUAV() const { return pointWaterDist_.uav11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* PointWaterDistSRV() const { return pointWaterDist_.srv11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* PointWaterVisSRV() const { return pointWaterVis_.srv11.Get(); }
		[[nodiscard]] std::uint64_t PointWaterBytes() const { return pointWaterBytes_; }
		/// (48a) Lights per pixel 5 - 6: the shared RGBA8 texture of slots 4 - 5 (xy source + 1, zw PLVis values) and its D3D12 copy of
		/// last frame (sticky selection). Created on first use (K > 4), sized like the point textures; released by the caller when K
		/// stays <= 4 for a while (and with the point textures). False = not available (the caller then traces 4 slots).
		bool EnsurePointWideTextures();
		void ReleasePointWideTextures();
		[[nodiscard]] bool PointWideReady() const { return pointWide_.resource12 != nullptr; }
		/// (50i) The last point trace wrote the near-skip record (PL_NEARSKIP). ReadPointNearSkip: its per-pixel slot bits (R32_UINT, 0 where
		/// the pixel was not written by that trace), after the trace completed (the caller waits: WaitSubmitted).
		[[nodiscard]] bool PointNearSkipRecorded() const { return pointNearSkipRecorded_; }
		bool ReadPointNearSkip(std::uint32_t a_width, std::uint32_t a_height, std::vector<std::uint8_t>& o_words);
		/// (53z) The debug tools' per-pixel record (Shaders/DebugTools.hlsli DbgPixel; D3D11 views, null until a debug frame made it). D3D11 reads it
		/// after WaitForTrace and clears it (the UAV) once drawn, so pixels a later trace does not reach read "not written".
		[[nodiscard]] ID3D11ShaderResourceView* DebugPixelSRV() const { return dbgPixel_.srv11.Get(); }
		[[nodiscard]] ID3D11UnorderedAccessView* DebugPixelUAV() const { return dbgPixel_.uav11.Get(); }
		/// (53z) The view (RayProbe::kView*) the last ExecuteFrame's debug dispatches wrote into the per-pixel record (0 = none).
		[[nodiscard]] std::uint32_t DebugPixelWritten() const { return dbgPixelView_; }
		/// (54e) S0.4 device self-test: root signatures (sizes from their serialized blobs), every pipeline state, every shared-texture kind and a
		/// known-answer trace on this device. Waits for its own small submission (a few ms); render thread, after Initialize. Changes no state the
		/// frames use (its resources are its own and released before it returns).
		SelfTestReport SelfTest();
		/// (54e) The self-test's background part (the lazily made pipeline states): merged into io_report once done (a_wait: block until then).
		/// Returns true when io_report is final. One check of a future per call.
		bool SelfTestCollect(SelfTestReport& io_report, bool a_wait);
		/// (54e review F4) The background part of the last self-test is still running (the menu disables "Run Self-Test Again").
		[[nodiscard]] bool SelfTestBusy() const
		{
			auto pending = [](const std::shared_ptr<DiagJob>& j) { return j && !j->done.load(std::memory_order_acquire); };
			return (selfTestLazy_ && !selfTestLazy_->done.load(std::memory_order_acquire)) || pending(knownAnswerJobs_[0]) || pending(knownAnswerJobs_[1]);  // (54r F4)
		}
		/// (54o) The next SelfTest makes the diagnostic pipelines not made yet (a user's Run Self-Test Again) or only reports them (the automatic run).
		void SetSelfTestCompilesDiagnostics(bool a_on) { selfTestCompilesDiagnostics_ = a_on; }
		bool selfTestCompilesDiagnostics_ = false;
		/// (54e) Hair Density Counted Once: the pairs the last policy-on frame found (empty with the policy off).
		[[nodiscard]] const std::vector<HairTwinPair>& HairTwinPairs() const { return hairTwinPairs_; }
		/// (54e) ... and what the last detection looked at: hair draws considered, pairs of one owner compared, and why compared pairs were not twins.
		struct HairTwinScan
		{
			std::uint32_t hairDraws = 0, pairsCompared = 0, differentShape = 0, differentOrigin = 0, noBones = 0, differentBones = 0, differentSamples = 0;
			std::vector<float> boneDeltas;  // per pair with equal counts: the largest difference of any bone matrix element (and the largest sample difference after it)
			std::vector<float> sampleDeltas;
		};
		[[nodiscard]] const HairTwinScan& HairTwinLastScan() const { return hairTwinScan_; }
		/// (R3 / R4) What the alpha material rule did on the last application (status lines; tools\screplay's report).
		struct AlphaRuleStatus
		{
			std::uint32_t families = 0;                                    // FrameInput::alphaRules applied
			std::uint32_t hairRecords = 0, clothRecords = 0;               // character records with a mode, by family
			std::uint32_t modes[4] = {};                                   // records by mode (index 0 unused)
			std::uint32_t blendUnknown = 0;                                // records whose capture did not say whether the material blends (taken as test only)
			std::uint32_t drawCopies = 0, opaqueAbove = 0, copiesSeparate = 0;  // hair draw copies folded / with opaqueAbove / left separate (other texture or transform)
			std::uint32_t densityUnknown = 0;                              // records without a texel density (128 u per texture)
			std::uint64_t hairTriangles = 0, sheetPaired = 0, sheetDuplicates = 0;  // the hair records' shapes: triangles, in a front / back pair, never counted
			// (R7) Foliage and Fur: world records under the new rule, of which without a texel density (128 u per texture) / without an instance this
			// frame (scale 1) / tested on a 256 x 256 copy; fur shell groups found, their shells, groups shadowed by the body, groups whose innermost
			// shell is solid.
			std::uint32_t worldRecords = 0, worldDensityUnknown = 0, worldNoInstance = 0, worldCopies = 0;
			std::uint32_t furGroups = 0, furShells = 0, furBody = 0, furSolid = 0;
			// (R7 Q8) World records tested on their texture's 1024 x 1024 copy; copies queued / refused (limit, no slot, creation failed); their bytes.
			std::uint32_t worldFine = 0, finePending = 0, fineRefused = 0;
			std::uint64_t fineBytes = 0;
		};
		/// (D9-55) Whether the D3D11 views of alpha sources larger than the 256 copy are kept after it is made (their 1024 copy may follow): only
		/// while Foliage (R7) is switched on, so the default path holds none. Turning it off lets the kept views go; such a texture keeps its 256
		/// copy if the switch comes back (its 1024 copy is then refused and counted).
		void SetAlphaSourcesKept(bool a_keep);
		[[nodiscard]] AlphaRuleStatus GetAlphaRuleStatus() const
		{
			std::scoped_lock alphaLock(alphaTexMutex_);
			return alphaRuleStatus_;
		}
		/// (53z) A probe frame is recorded and not read back yet.
		[[nodiscard]] bool ProbeInFlight() const { return dbgProbeInFlight_; }
		/// (53z) The completed probe frame (read back once its submission completed), once; false when none is ready.
		bool TakeProbeResult(RayProbe::Capture& o_capture);
		/// (53z) The debug pipelines / per-pixel texture compiled and created (on the first debug frame); false after a failure (logged).
		[[nodiscard]] bool DebugToolsFailed() const { return dbgFailed_; }
		/// (54r F4) The debug variants are still being made in the compile queue (the view shows nothing yet; the production trace runs).
		[[nodiscard]] bool DebugToolsPreparing() const { return dbgPreparing_; }
		/// (54r F4) Any diagnostic pipeline (debug tools, count variants, near-skip record, the self-test's known-answer trace) still in the queue.
		[[nodiscard]] bool DiagnosticsPreparing() const;
		/// (53z) Frees the per-pixel texture and the probe buffers (the tools were switched off). Render thread.
		void ReleaseDebugTools();
		[[nodiscard]] ID3D11ShaderResourceView* PointWideSRV() const { return pointWide_.srv11.Get(); }
		[[nodiscard]] std::uint64_t PointWideBytes() const { return pointWideBytes_; }
		/// (50l) Stable Light Choice: Same Surface Only: a D3D12-only R32F copy of the last traced frame's DepthMask (render area), made on
		/// first use (sized like the point textures, released with them). PointDepthPrevValid: a trace has recorded its copy since it was
		/// made (the next trace may read it). False = not available (the caller leaves the shader's flag off).
		bool EnsurePointDepthPrev();
		void ReleasePointDepthPrev();
		[[nodiscard]] bool PointDepthPrevValid() const { return pointDepthPrev_ && pointDepthPrevValid_; }
		[[nodiscard]] std::uint64_t PointDepthPrevBytes() const { return pointDepthPrev_ ? static_cast<std::uint64_t>(pointWidth_) * pointHeight_ * 4 : 0u; }
		/// (50n) Remainder Ray (Ratio Estimator): the shared RGBA8 texture of the trace's remainder sample per pixel (TracePointLightsCS u5: x the
		/// sampled light's visibility, y the remainder group is not empty, z a hash of the pixel's traced set, w the blocked ray's distance
		/// ratio). Created on first use, sized like the point textures, released with them or when the switch goes off. False = not available.
		bool EnsurePointRemainderTexture();
		void ReleasePointRemainderTexture();
		[[nodiscard]] bool PointRemainderReady() const { return pointRem_.resource12 != nullptr; }
		[[nodiscard]] ID3D11ShaderResourceView* PointRemainderSRV() const { return pointRem_.srv11.Get(); }
		[[nodiscard]] std::uint64_t PointRemainderBytes() const { return pointRem_.resource12 ? static_cast<std::uint64_t>(pointWidth_) * pointHeight_ * 4 : 0u; }
		/// (R6, spec-r6-r8 2.4) New Rules: Light Selection: the shared R32_UINT texture of each slot's band weight (TracePointLightsCS u9, PLBand; 6 x 5 bits),
		/// read by PointResolveCS. Created while the family runs (sized like the point textures), released with them. False = not available.
		bool EnsurePointBandTexture();
		void ReleasePointBandTexture();
		[[nodiscard]] bool PointBandReady() const { return pointBand_.resource12 != nullptr; }
		[[nodiscard]] ID3D11ShaderResourceView* PointBandSRV() const { return pointBand_.srv11.Get(); }
		[[nodiscard]] std::uint64_t PointBandBytes() const { return pointBand_.resource12 ? static_cast<std::uint64_t>(pointWidth_) * pointHeight_ * 4 : 0u; }
		/// (50b) Point Light Shadows > Blue-Noise Sampling: Skylighting's spatiotemporal blue noise (RGBA8, 64 slices of 128 x 128) as a raw
		/// buffer for the point trace (t10; TracePointLightsCS kFlagBlueNoise), loaded on first use and copied in the next point list. False =
		/// not available (the trace keeps the 50a pattern).
		bool EnsurePointBlueNoise();
		[[nodiscard]] bool PointBlueNoiseFailed() const { return pointBlueNoiseFailed_; }
		[[nodiscard]] std::uint64_t PointBlueNoiseBytes() const { return pointBlueNoise_ ? kPointBlueNoiseBytes : 0u; }
		static constexpr std::uint64_t kPointBlueNoiseBytes = 128ull * 128ull * 4ull * 64ull;

		// (46f) RTAO. Its pipeline is created with the others; its texture, ray counter and second fence on first use only.
		[[nodiscard]] bool AOAvailable() const { return ready_ && !failed_ && aoPipeline_ && aoFault_.empty(); }
		/// The alpha-tested variant (traced leaves / cut-outs tested against their cut-out) exists.
		[[nodiscard]] bool AOAlphaAvailable() const { return AOAvailable() && aoAlphaPipeline_ && AlphaAvailable(); }
		/// The shared RTAO texture (render size), its ray counter and the second fence. False = not available (AOFault() says why).
		bool EnsureAOTextures(std::uint32_t a_width, std::uint32_t a_height);
		/// Retires the RTAO texture and counter (switch off). The second fence stays.
		void ReleaseAOResources();
		/// (47j) RTAO: Smooth Normals: the shared R32 texture AONormalPrepCS writes (D3D11) and TraceAOCS reads (t5). Created only while
		/// RTAO and the switch are on; false = not available (the trace keeps the depth normal).
		bool EnsureAONormalTexture(std::uint32_t a_width, std::uint32_t a_height);
		void ReleaseAONormalTexture();
		[[nodiscard]] ID3D11UnorderedAccessView* AONormalUAV() const { return aoNormal_.uav11.Get(); }
		[[nodiscard]] bool HasAONormalTexture() const { return aoNormal_.resource12 != nullptr; }
		[[nodiscard]] ID3D11ShaderResourceView* AORawSRV() const { return aoRaw_.srv11.Get(); }
		/// (49a) RT Specular Occlusion: the shared bent-normal texture (TraceAOCS kFlagBent; null = none).
		[[nodiscard]] ID3D11ShaderResourceView* AOBentSRV() const { return aoBent_.srv11.Get(); }
		/// (49a) Creates / resizes the bent-normal texture (render size, with the RTAO texture); false = not available.
		bool EnsureAOBentTexture(std::uint32_t a_width, std::uint32_t a_height);
		/// (49a) Retires it (switch off; the trace then writes nothing there).
		void ReleaseAOBentTexture();
		[[nodiscard]] const std::string& AOFault() const { return aoFault_; }
		void ClearAOFault()
		{
			RecScope rec(recorder_, RecOp::ClearAOFault);
			aoFault_.clear();
		}
		[[nodiscard]] std::uint64_t AOBytes() const { return aoBytes_; }
		/// (48a) RT reflections step 1 (trace only): TraceReflectCS (in the RTAO list), the shared R32_UINT prep texture D3D11 writes (last frame's
		/// normal, roughness, confidence; AONormalPrepCS RT_REFLECT) and its R32_UINT output (hit type, distance; debug views only). Created on
		/// use, released when the switch goes off.
		[[nodiscard]] bool ReflectAvailable() const { return AOAvailable() && reflectPipeline_ && reflectFault_.empty(); }
		bool EnsureReflectTextures(std::uint32_t a_width, std::uint32_t a_height);
		void ReleaseReflectResources();
		[[nodiscard]] bool ReflectReady() const { return reflectPrep_.resource12 && reflectOut_.resource12 && reflectCounter_ && reflectCounterMapped_; }
		[[nodiscard]] ID3D11UnorderedAccessView* ReflectPrepUAV() const { return reflectPrep_.uav11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* ReflectOutSRV() const { return reflectOut_.srv11.Get(); }
		/// (48d) The second word of the hit record (octahedral ray direction, 16 + 16 bits; R32_UINT like the first).
		[[nodiscard]] ID3D11ShaderResourceView* ReflectDirSRV() const { return reflectDir_.srv11.Get(); }
		[[nodiscard]] std::uint32_t ReflectWidth() const { return reflectWidth_; }
		[[nodiscard]] std::uint32_t ReflectHeight() const { return reflectHeight_; }
		/// (53f) RT water reflections: the shared R32_FLOAT texture of last frame's water surface world height per render pixel (3e38 = no
		/// water), written by D3D11 (WaterPrepCS RT_REFLECT_WATER after the water draws), read by the next trace (t8, reflection table
		/// offset kDynReflectWater - kDynReflect). Created while RT water reflections are wanted (cleared to "no water"), released with them.
		bool EnsureReflectWaterTexture(std::uint32_t a_width, std::uint32_t a_height);
		void ReleaseReflectWaterTexture();
		[[nodiscard]] bool ReflectWaterReady() const { return reflectWater_.resource12 != nullptr; }
		[[nodiscard]] ID3D11UnorderedAccessView* ReflectWaterUAV() const { return reflectWater_.uav11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* ReflectWaterSRV() const { return reflectWater_.srv11.Get(); }
		/// (48d) The D3D11 queue waits (on the GPU) for the last reflection list (its own fence). No-op when nothing is pending; true
		/// when a wait was issued now. Right before the first D3D11 pass that reads the hit record (the SSRT specular ray march, or the
		/// reflection debug views).
		bool WaitForReflections();
		[[nodiscard]] bool ReflectWaitPending() const { return pendingReflectWait_ != 0; }
		[[nodiscard]] std::uint64_t ReflectBytes() const { return reflectBytes_; }
		[[nodiscard]] const std::string& ReflectFault() const { return reflectFault_; }
		void ClearReflectFault()
		{
			RecScope rec(recorder_, RecOp::ClearReflectFault);
			reflectFault_.clear();
		}

		// (49b) RT fog (TraceFogCS): two sets of shared RGBA8 atlases (sun; point-light visibility and source ids), D3D12 writes, D3D11 reads
		// (the set traced last frame). Created by EnsureFogTextures (when the volumetric fog creates its volumes, or once when RT starts
		// with the fog already built), never inside a normal frame.
		[[nodiscard]] bool FogAvailable() const { return fogRootSignature_ && fogSunPipeline_ && fogLightPipeline_ && fogFault_.empty(); }
		bool EnsureFogTextures(std::uint32_t a_gridX, std::uint32_t a_gridY, std::uint32_t a_gridZ);
		void ReleaseFogTextures();
		[[nodiscard]] bool FogTexturesReady(std::uint32_t a_gridX, std::uint32_t a_gridY, std::uint32_t a_gridZ) const
		{
			return fogSun_[0].resource12 && fogSun_[1].resource12 && fogGridX_ == a_gridX && fogGridY_ == a_gridY && fogGridZ_ == a_gridZ;
		}
		[[nodiscard]] ID3D11ShaderResourceView* FogSunSRV(std::uint32_t a_set) const { return fogSun_[a_set & 1u].srv11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* FogLightVisSRV(std::uint32_t a_set) const { return fogLightVis_[a_set & 1u].srv11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* FogLightIdSRV(std::uint32_t a_set) const { return fogLightId_[a_set & 1u].srv11.Get(); }
		/// (49b) The D3D11 queue waits (on the GPU) for the fog list behind fence value a_value (submitted a frame earlier, normally long done).
		/// No-op when the D3D11 queue already waited for it (the guard before the next ready signal also takes it).
		bool WaitForFog(std::uint64_t a_value);
		/// (S2.1f) The fog fence value the D3D11 queue has not waited for yet (0 = none): RunFrame waits for it before the depth write
		/// (Fog Waits Before Depth Write).
		[[nodiscard]] std::uint64_t PendingFogWait() const { return pendingFogWait_; }
		[[nodiscard]] std::uint64_t FogFenceCompleted() const { return FogCompleted(); }
		[[nodiscard]] std::uint64_t FogFenceWaited11() const { return fogWaited11_; }
		[[nodiscard]] std::uint64_t FogFenceSubmitted() const { return fogFenceValue_; }  // (R8) the last fog fence value signalled
		[[nodiscard]] std::uint64_t FogBytes() const { return fogBytes_; }
		// (R8, spec-r6-r8 4.3) Water This Frame: its two textures at the render size (made or remade here, outside any list; false = not available).
		bool EnsureWaterOwnTextures(std::uint32_t a_width, std::uint32_t a_height);
		void ReleaseWaterOwnTextures();
		[[nodiscard]] bool WaterOwnAvailable() const { return FogAvailable() && fogWaterPipeline_; }
		[[nodiscard]] bool WaterOwnReady(std::uint32_t a_width, std::uint32_t a_height) const;
		[[nodiscard]] ID3D11UnorderedAccessView* WaterSurfaceUAV() const { return waterSurface_.uav11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* WaterSurfaceSRV() const { return waterSurface_.srv11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* WaterOwnSRV() const { return waterOwn_.srv11.Get(); }
		[[nodiscard]] const std::string& FogFault() const { return fogFault_; }
		/// (R7 Q8, the replay) The 256 copy layer of an alpha texture (UINT32_MAX: none): the replay finds the captured source of its stand-in by it.
		[[nodiscard]] std::uint32_t AlphaTextureLayer(AlphaTexture a_texture) const
		{
			std::scoped_lock lock(alphaTexMutex_);
			return a_texture < alphaTextures_.size() && alphaTextures_[a_texture].live && (alphaTextures_[a_texture].gpuIndex & kAlphaFallbackBit) != 0u ?
			           alphaTextures_[a_texture].gpuIndex & ~kAlphaFallbackBit :
			           UINT32_MAX;
		}
		/// (49c) Alpha copies still to be made (D3D11, RecordAlphaCopies).
		[[nodiscard]] std::uint32_t PendingAlphaCopies() const
		{
			std::scoped_lock lock(alphaTexMutex_);
			return static_cast<std::uint32_t>(alphaCopyQueue_.size() + fineCopyQueue_.size());  // (R7 Q8) with the 1024 copies
		}
		/// (49c) Waits (CPU, at most a_ms) until the last D3D12 submission is complete. False on a time-out or no fence.
		bool WaitSubmitted(std::uint32_t a_ms);
		/// (49c) BLASes built whose compaction is still to come (compaction size not read back / not compacted yet).
		[[nodiscard]] std::uint32_t CompactionsDue() const;
		/// (49c) Logs once whether the D3D11 device has multithread protection on (ID3D11Multithread).
		void LogMultithreadProtection();
		/// (49b) Hitch fix E: per-context alpha record buffers are made at full size (kAlphaMaxInfos) and never regrown; PreallocateAlphaInfoBuffers
		/// makes the missing ones (backend start, black screen).
		void SetAlphaPrealloc(bool a_on)
		{
			RecScope rec(recorder_, RecOp::SetAlphaPrealloc, a_on);
			alphaPrealloc_ = a_on;
		}
		void PreallocateAlphaInfoBuffers();

		// (48f) RT reflections, Capture Materials (BackendMaterial.cpp). Nothing of it exists while it is not enabled.
		/// On: attribute BLASes keep their attributes, materials can be registered. Off: nothing new is registered; the attribute buffer, the
		/// texture pages and the table go once nothing uses them any more (MaterialHousekeeping).
		void SetMaterialsEnabled(bool a_on);
		/// (D2 cost audit, R3 / R4) From now on, new cut-out character shapes get the sheet pass (SheetPairing.h PairSheets: texel density
		/// and each triangle's front / back pair state; CPU at shape creation). Spent only once New Rules: Hair or Clothing has run in this session
		/// (sticky): nothing else reads that state. Shapes created earlier have none: the caller re-captures the characters when this returns true
		/// (the first call). A replay that grades the families calls it before its first op (as 78bbb3e9a's strand relation).
		bool WantSheetPairing() { return !sheetsWanted_.exchange(true); }
		[[nodiscard]] bool SheetPairingWanted() const { return sheetsWanted_.load(); }
		/// (48g) At enable time, on the render thread: the attribute buffer and the first texture-copy page (no-op once they exist).
		void PrepareMaterialResources(std::uint32_t a_frame);
		[[nodiscard]] bool MaterialsEnabled() const { return materialsEnabled_; }
		/// The RT_MATERIAL variants of the reflection shader exist.
		/// (R1 / R2) Every reflection variant has its new-rules twin.
		[[nodiscard]] bool ReflectRulesAvailable() const { return !ReflectAvailable() || (reflectRulesPipeline_[0] && reflectRulesPipeline_[1] && reflectRulesPipeline_[2] && reflectRulesPipeline_[3]); }
		/// (A2) The hair pass's new-rules twin exists (else the hair pass keeps the old starts under the new rules).
		[[nodiscard]] bool HairRulesAvailable() const { return hairRulesPipeline_ != nullptr; }
		/// (A2) The last sun trace ran a variant that reads kFlagSunTransmit (characters with cut-outs, new rules; or its SUN_DEBUG twin).
		[[nodiscard]] bool SunTransmitRead() const { return sunTransmitRead_; }
		[[nodiscard]] bool MaterialTraceAvailable() const { return ReflectAvailable() && reflectMatPipeline_ != nullptr; }
		/// A material for one shape: its diffuse texture (copied once into a 128x128 RGBA8 page layer, shared by every material using it) and
		/// texcoord transform (offset xy, scale zw). kNoMaterial when not enabled / refused (counted). Counted per user (ReleaseMaterial).
		/// (48g) / (48h) a_emission: the shape's emission (null = none): 48g's own-emit product plus the EmitColor / glow map of Lighting.hlsl;
		/// the glow texture gets its own copy layer (same pages and budget). External Emittance colours are refreshed in UpdateMaterials.
		std::uint16_t AcquireMaterial(ID3D11Texture2D* a_texture, ID3D11ShaderResourceView* a_view, const float a_uvTransform[4], const MaterialEmission* a_emission = nullptr,
			std::uint32_t a_pad = 0,  // (53o) a_pad: MaterialGpu::pad (kMatPadPbr; part of the key)
			bool a_alphaWeighted = false)  // (53p) "Leaf Colour Without Gaps": the texture copy averages by alpha (cut-outs; a copy not made yet is upgraded)
		{
			RecScope rec(recorder_, RecOp::AcquireMaterial, a_texture, a_view, static_cast<const float*>(a_uvTransform), a_emission, a_pad, a_alphaWeighted);
			return rec.Ret(AcquireMaterialBody(a_texture, a_view, a_uvTransform, a_emission, a_pad, a_alphaWeighted));
		}
		/// A terrain quadrant's material: its six layer textures (their copies' last mip is the layer's average colour) and the quadrant's
		/// average vertex colour (RGBA8). Never shared.
		std::uint16_t AcquireTerrainMaterial(const TerrainLayerSource& a_layers, std::uint32_t a_tint, std::uint32_t a_pad = 0)  // (53o) PBR quad / layer bits
		{
			RecScope rec(recorder_, RecOp::AcquireTerrainMaterial, a_layers, a_tint, a_pad);
			return rec.Ret(AcquireTerrainMaterialBody(a_layers, a_tint, a_pad));
		}
		/// (53o) Shading Matches Screen: Window Light Glass. Called at each emission refresh for a material whose External Emittance source is a
		/// region (MaterialEmission::region): true = o_rgb is the colour to use (Window Light's glass colour this frame); null = the engine's.
		using EmitOverride = bool (*)(const void* a_region, float o_rgb[3]);
		void SetEmitOverride(EmitOverride a_override) { emitOverride_ = a_override; }
		/// (53o) MaterialGpu::pad bits (ReflectShadeCS kPad*): a True PBR material; a landscape quad drawn by the PBR landscape shader, and which of
		/// its six layers are PBR tiles (bit 8 + layer).
		static constexpr std::uint32_t kMatPadPbr = 1u, kMatPadPbrQuad = 0x80u, kMatPadPbrLayerShift = 8u;
		/// Drops one user; the id (and its table entry) is recycled kMaterialRetireFrames later (a hit record of a frame in flight may name it).
		void ReleaseMaterial(std::uint16_t a_material);
		/// D3D11, render thread, never while the loading screen is presented: takes finished pages (created on a worker thread), starts the
		/// next page when layers run out (up to kMaterialMaxPages), makes up to a_maxCopies pending texture copies with a_shader
		/// (MaterialCopyCS) within a_cpuMs, uploads the table when it changed. a_frame: the frame counter (id recycling).
		void UpdateMaterials(ID3D11ComputeShader* a_shader, std::uint32_t a_maxCopies, float a_cpuMs, std::uint32_t a_frame, bool a_transition);
		/// Every frame (also while Ray Tracing waits / is off): recycles retired ids and, when not enabled and nothing is used, releases the
		/// attribute buffer, pages and table.
		void MaterialHousekeeping(std::uint32_t a_frame);
		[[nodiscard]] ID3D11ShaderResourceView* MaterialTableSRV() const { return matTableSrv_.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* MaterialPageSRV(std::uint32_t a_page) const
		{
			return a_page < matPages_.size() ? matPages_[a_page].srv.Get() : nullptr;
		}
		[[nodiscard]] const MaterialStats& GetMaterialStats() const { return matStats_; }
		/// The reflection rays' surface record (two shared R32_UINT textures D3D12 writes, D3D11 reads): sized like the hit record, created
		/// only with materials. False = not available (the rays then run the 48e variants).
		bool EnsureReflectSurfaceTextures(std::uint32_t a_width, std::uint32_t a_height);
		void ReleaseReflectSurfaceTextures();
		[[nodiscard]] bool ReflectSurfaceReady() const { return reflectSurf0_.resource12 && reflectSurf1_.resource12; }
		[[nodiscard]] ID3D11ShaderResourceView* ReflectSurf0SRV() const { return reflectSurf0_.srv11.Get(); }
		[[nodiscard]] ID3D11ShaderResourceView* ReflectSurf1SRV() const { return reflectSurf1_.srv11.Get(); }
		[[nodiscard]] std::uint64_t ReflectSurfaceBytes() const { return reflectSurfBytes_; }
		/// The last reflection list ran the RT_MATERIAL variant (its surface record is valid for this frame's hit record).
		[[nodiscard]] bool ReflectMaterialLastFrame() const { return reflectMatLastFrame_; }
		/// (47h) The RTAO trace output fell back to RGBA8 (TraceAOCS dithers its 8-bit weight then).
		[[nodiscard]] bool AOIs8Bit() const { return aoFormat_ == kAOFormat8; }
		/// The D3D11 queue waits (on the GPU) for the last RTAO trace (its second fence). No-op when nothing is pending.
		/// Right before the first D3D11 pass that reads it; never before the opaque pass. Returns the CPU ms of the call.
		float WaitForAO();
		[[nodiscard]] bool AOWaitPending() const { return pendingAOWait_ != 0; }

		/// True when the device was removed or a D3D12 call failed; the feature then turns itself off.
		[[nodiscard]] bool HasFailed() const { return failed_; }
		[[nodiscard]] const std::string& LastError() const { return lastError_; }
		[[nodiscard]] const Stats& GetStats() const { return stats_; }
		/// (47p) RT switched off: the GPU readings shown on the page and in F12 start over (no stale averages while off).
		void ResetGpuReadings()
		{
			RecScope rec(recorder_, RecOp::ResetGpuReadings);
			stats_.lastGpuMs = 0.0f;
			stats_.smoothedGpuMs = 0.0f;
			stats_.lastPrepGpuMs = -1.0f;
			stats_.lastTraceGpuMs = -1.0f;
			stats_.lastQueueGapMs = -1.0f;
			stats_.lastPointGpuMs = -1.0f;
			stats_.lastAOGpuMs = -1.0f;
			stats_.lastBlasGpuMs = stats_.lastSkinGpuMs = stats_.lastTlasGpuMs = stats_.lastHairGpuMs = stats_.lastFogGpuMs = stats_.lastWaterGpuMs = stats_.lastTessGpuMs = -1.0f;  // (S3.3 C3); (54n E) tess
			stats_.pointRaysPerFrame = -1;
			stats_.pointWaterRaysPerFrame = -1;
			stats_.pointTracedPixelsPerFrame = stats_.pointExtraPixelsPerFrame = stats_.pointExtraWideWantPerFrame = -1;  // (48c)
			stats_.pointWindowPixelsPerFrame = stats_.pointWindowDisplacePerFrame = -1;  // (53p)
			stats_.hairRaysPerFrame = stats_.hairPixelsPerFrame = -1;  // (53aj)
			stats_.unansweredPoint.fill(-1);  // (S3.1a C5)
			stats_.unansweredReflect.fill(-1);
			stats_.pointExtraWideWantTrace = 0;  // (50f)
			stats_.aoRaysPerFrame = -1;
			stats_.pointTracedLastFrame = false;
			stats_.aoTracedLastFrame = false;
		}
		[[nodiscard]] const TlasCheck& GetTlasCheck() const { return check_; }
		void ResetTlasCheck()
		{
			RecScope rec(recorder_, RecOp::ResetTlasCheck);
			check_ = {};
		}
		/// D3D12 instance mask of every scene (non-character) instance, and the flags of opaque ones.
		/// (45j) 0x01, not 0xFF: 0xFF contained kCharacterMask, so the character ray (mask 0x02) of
		/// the RT_CHARACTERS variants walked the whole static scene a second time per pixel (and the
		/// coverage view marked every static surface as a character). The scene ray's mask
		/// (0xFF without characters, 0x01 with them) still takes every scene instance.
		static constexpr std::uint32_t kInstanceMask = 0x01;
		/// (48a) Terrain instances (RT reflections only): the sun, point-light and RTAO rays never include this bit (their scene masks are
		/// 0x01, or 0xF7 where they took 0xFF), so their results are the same with or without terrain in the TLAS.
		static constexpr std::uint32_t kTerrainMask = 0x08;
		static constexpr D3D12_RAYTRACING_INSTANCE_FLAGS kInstanceFlags =
			D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE | D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE;
		[[nodiscard]] std::string AdapterDescription() const { return adapterDescription_; }

		// ---- (54c) The fidelity pair's recorder seam (BackendRecord.h / .cpp) ----
		/// Attaches (or with null detaches) the recorder. Attaching needs a stopped Backend (the stream starts with Initialize); the members
		/// a Shutdown keeps are written first (CarriedState). False + o_error when it cannot.
		bool AttachRecorder(Recorder* a_recorder, std::string& o_error);
		[[nodiscard]] Recorder* GetRecorder() const { return recorder_; }
		/// Every Backend-owned D3D11 resource (the D3D11 side of the shared textures, the alpha copy layers, the material copy pages and the
		/// material table), by a stable name. Used by the recorder (capture) and tools\screplay (restore, compare).
		void ForEachD3D11Resource(const std::function<void(std::string_view, ID3D11Resource*)>& a_visit) const;
		/// Blocking: flushes the D3D11 context, hands over every staged submission and waits on the CPU until our queue has finished it all.
		bool WaitIdleForCapture(std::uint32_t a_ms, std::string& o_error);
		/// tools\screplay: the recorded CarriedState applied to a fresh Backend before its Initialize. False when the recording did not start
		/// from a stopped Backend; o_note: what is not replayed.
		bool ApplyCarriedState(RecReader& a_reader, std::string& o_note);

	private:
		friend class Recorder;
		Recorder* recorder_ = nullptr;  // (54c) null except while a fidelity pair is armed
		void WriteCarriedState(Recorder& a_recorder) const;
		// (54c) The bodies of the calls whose public wrappers record their results (the wrappers are above; nothing else changed).
		BlasHandle CreateBlasBody(std::unique_ptr<ChunkGeometry> a_geometry);
		bool ExecuteFrameImpl(const FrameInput& a_input);
		bool PrepareFrameImpl(const FrameInput& a_input);
		// (54e) Hair Density Counted Once (FrameInput::hairTwinPolicy): twin detection, the dropped records flagged, the rules bit set on a copy of
		// the input (BackendSkin.cpp). Reached only with the policy on, or while records flagged by it are still to be cleared.
		bool ExecuteFrameHairTwin(const FrameInput& a_input);
		// (54e) The self-test's record of each RT root signature as serialized at creation (name, DWORDs from the deserialized blob, bytes).
		struct RootSigNote
		{
			std::string name;
			std::uint32_t dwords = 0;
			std::uint64_t bytes = 0;
		};
		std::vector<RootSigNote> rootSigNotes_;
		void NoteRootSignature(const char* a_name, ID3DBlob* a_blob);
		void RunKnownAnswerTrace(SelfTestReport& io_report);
		void KnownAnswerVerdict(SelfTestReport& io_report);  // (54r F4) the known-answer checks (SelfTest or, once its pipeline is in, SelfTestCollect)
		/// The lazily made pipeline states (capture / debug variants): a job that creates those not made yet and drops them (Backend.cpp: the bytecode
		/// lives there); run on a worker thread (seconds of driver compilation).
		std::function<std::vector<SelfTestReport::Item>()> SelfTestLazyJob();
		/// (54e review F4) The job's result, shared with a detached std::thread (as ~Backend treats its other threads: nothing waits for it at
		/// process exit, and the render thread never blocks on it; a run still in flight is never started twice).
		struct SelfTestLazyState
		{
			std::atomic<bool> done{ false };
			std::vector<SelfTestReport::Item> items;
		};
		std::shared_ptr<SelfTestLazyState> selfTestLazy_;
		bool deviceRemovedSeen_ = false;  // (54e review F2)
		void DetectHairTwins(const FrameInput& a_input);
		void SetAlphaInfoFlags(std::uint32_t a_info, std::uint32_t a_mask, bool a_on);
		std::vector<std::uint32_t> hairTwinFlagged_;  // alpha records carrying kAlphaFlagShadowTwin now
		std::vector<HairTwinPair> hairTwinPairs_;     // the last detection
		HairTwinScan hairTwinScan_;
		// The last bone matrices of each cut-out skin shape seen while the policy was on (key: handle; serial guards against a reused handle). A draw that
		// reuses last frame's BLAS ("reuse": a still character) carries no bones that frame; its matrices are those of its last skinning.
		struct HairTwinBones
		{
			std::uint64_t serial = 0;
			std::vector<float> matrices;
		};
		std::unordered_map<SkinHandle, HairTwinBones> hairTwinBones_;
		void NoteHairTwinBones(const FrameInput& a_input);
		// (R3 / R4) The alpha material rule (BackendSkin.cpp): the records' rule bits for the families on (FrameInput::alphaRules), recomputed when
		// the families, the records or the draw copies change. Each record's creation input (flags as captured, its skin shape).
		struct AlphaRuleSource
		{
			std::uint32_t flags = 0;  // AlphaMaterial::flags (bits 4 - 5: the capture's mode)
			SkinHandle skin = UINT32_MAX;
			std::uint64_t serial = 0;  // the skin shape's serial (a reused handle is not this shape)
			float uvPerUnit = 0.0f;    // (R7) a world record: its BLAS's texel density (Blas::uvPerUnit, mesh units)
			AlphaTexture texture = kInvalidAlphaTexture;  // (R7 Q8) the record's texture (its 1024 copy replaces the 256 layer under the world rule)
		};
		// (R3) A coincident pair of one character's hair draws (the rule of Characters::AssignTwins / DetectHairTwins): the dropped record never
		// counts; the kept one takes over what the dropped copy adds (opaqueAbove = its threshold when it is test only).
		struct DrawCopy
		{
			std::uint32_t keep = 0, drop = 0;  // alpha records
			std::uint32_t opaqueAbove = 0;
			bool operator==(const DrawCopy&) const = default;
		};
		void ApplyAlphaRules(const FrameInput& a_input);
		bool UpdateDrawCopies(const FrameInput& a_input);  // true = the set changed
		std::vector<AlphaRuleSource> alphaSource_;          // parallel to alphaInfos_ (guarded by alphaTexMutex_ as they are)
		std::uint32_t alphaRules_ = 0;                      // the families the records carry now
		std::atomic<bool> sheetsWanted_{ false };  // (D2 cost audit) new cut-out character shapes get the sheet pass (WantSheetPairing)
		std::uint64_t alphaRulesSeen_ = 0;                  // alphaInfoVersion_ after the last application
		std::vector<DrawCopy> drawCopies_;
		AlphaRuleStatus alphaRuleStatus_;
		std::uint64_t drawCopyKey_ = 0;                     // the hair draws the copies were found among (0 = look again)
		// (R7, spec-r6-r8 3.2) Fur shell groups (BackendSkin.cpp UpdateFurGroups): records whose shells never block, records of the innermost shell
		// traced solid (no body under it), and the draws they were found among (0 = look again). Counts for the status line.
		struct FurGroups
		{
			std::vector<std::uint32_t> skip, solid;
			std::uint32_t groups = 0, shells = 0, body = 0;
			bool operator==(const FurGroups&) const = default;
		};
		bool UpdateFurGroups(const FrameInput& a_input);  // true = the set changed
		FurGroups furGroups_;
		std::uint64_t furKey_ = 0;
		AlphaTexture AcquireAlphaTextureBody(ID3D11Texture2D* a_texture, ID3D11ShaderResourceView* a_view);
		std::uint32_t CreateAlphaInfoBody(BlasHandle a_blas, AlphaTexture a_texture, const AlphaMaterial& a_material);
		SkinHandle CreateSkinShapeBody(std::unique_ptr<SkinGeometry> a_geometry);
		std::uint32_t CreateSkinAlphaInfoBody(SkinHandle a_shape, AlphaTexture a_texture, const AlphaMaterial& a_material);
		bool UpdateSkinRestBody(SkinHandle a_shape, const float* a_positions, std::uint32_t a_vertexCount);
		bool RetainMaterialBody(std::uint16_t a_material);
		std::uint32_t CreateWindSourceBody(std::unique_ptr<WindGeometry> a_geometry);
		BlasHandle CreateWindBlasBody(std::uint32_t a_source, float a_amplitude);
		std::uint16_t AcquireMaterialBody(ID3D11Texture2D* a_texture, ID3D11ShaderResourceView* a_view, const float a_uvTransform[4], const MaterialEmission* a_emission,
			std::uint32_t a_pad, bool a_alphaWeighted);
		std::uint16_t AcquireTerrainMaterialBody(const TerrainLayerSource& a_layers, std::uint32_t a_tint, std::uint32_t a_pad);

		static constexpr std::size_t kContexts = 8;
		// (46g) 1024 -> 16384: with loading-screen batches a slot could be reused before its BLAS read it (an owner
		// check now drops the compaction of such a BLAS instead of reading another build's size).
		static constexpr std::uint32_t kPostbuildSlots = 16384;
		// (45e) small object meshes arrive in bursts. (45j) 48 -> 16: every build created a committed
		// resource on the render thread. (46g) Pools: no creation per build any more; a CPU-time budget per frame
		// (FrameInput::buildCpuMs, kPlayBuildCpuMs) bounds the work, this count only bounds one submission.
		static constexpr std::size_t kMaxBuildsPerFrame = 64;
		static constexpr std::uint32_t kMaxCompactionsPerFrame = 64;  // (45j) the rest wait for the next frame
		static constexpr float kPlayBuildCpuMs = 2.0f;                // (46g) BLAS builds + compactions per frame while playing
		static constexpr float kPlaySkinUploadCpuMs = 1.0f;           // (46g) new character shapes per frame while playing
		// Both on D3D11's guaranteed-shareable list; the shaders' declared types follow these.
		static constexpr DXGI_FORMAT kDepthMaskFormat = DXGI_FORMAT_R32_FLOAT;        // depth; negative = engine mask already 0
		static constexpr DXGI_FORMAT kVisibilityFormat = DXGI_FORMAT_R8G8B8A8_UNORM;  // r visibility, g coverage
		static constexpr DXGI_FORMAT kSurfIdFormat = DXGI_FORMAT_R32_UINT;            // (F2-D) the entry's per-pixel surface identity (SurfaceHit.hlsli SurfaceIdentityOf; 0 = not asked)
		static constexpr DXGI_FORMAT kRefNormalFormat = DXGI_FORMAT_R8G8B8A8_UNORM;   // (U3-3) xyz the reference normal / 2 + 1/2, w 1 (0 = none)

		struct SharedTexture
		{
			ComPtr<ID3D11Texture2D> resource11;
			ComPtr<ID3D11ShaderResourceView> srv11;
			ComPtr<ID3D11UnorderedAccessView> uav11;
			ComPtr<ID3D12Resource> resource12;
		};

		/// (53v; S1.2 review: owned by the normals unit, BackendNormals.cpp StageCharSurface / NormalsReleaseContext) A context's character surface
		/// table (TracePointLightsCS t13; uint2 entries; upload heap, persistently mapped).
		struct CharacterNormalsTable
		{
			ComPtr<ID3D12Resource> buffer;
			void* mapped = nullptr;
			std::uint32_t capacity = 0;  // entries
		};

		struct CommandContext
		{
			ComPtr<ID3D12CommandAllocator> allocator;
			ComPtr<ID3D12GraphicsCommandList4> list;
			ComPtr<ID3D12GraphicsCommandList4> traceList;  // (45l) the trace alone, behind the D3D11 wait (same allocator)
			// (46q) Submit on a Worker Thread: Early Prep records into its own allocator (the submit thread may still be
			// executing that list while the render thread records the TLAS / trace lists), and the TLAS then goes in its
			// own list (the prep list may not be reset before the submit thread has executed it). Created on first use.
			ComPtr<ID3D12CommandAllocator> prepAllocator;
			ComPtr<ID3D12GraphicsCommandList4> tlasList;
			ComPtr<ID3D12Resource> instanceBuffer;  // upload heap, persistently mapped
			void* instanceMapped = nullptr;
			std::uint32_t instanceCapacity = 0;
			std::uint64_t fenceValue = 0;
			bool timestampsPending = false;
			std::uint8_t tsScopes = 0;  // (S3.3 C3) Schedule::TsLayout pairs written and resolved by this submission, not read yet (bit = Pair)
			std::uint8_t tsEnded = 0;   // (S3.3 review SF1) pairs ended but not resolved yet (TsResolve at the end of a list moves them to tsScopes)
			// (45h) This context's copy of the alpha records (upload heap, persistently mapped).
			ComPtr<ID3D12Resource> alphaInfoBuffer;
			void* alphaInfoMapped = nullptr;
			std::uint32_t alphaInfoCapacity = 0;
			std::uint64_t alphaInfoVersion = 0;
			// (45i) This context's bone matrices (upload heap, persistently mapped).
			ComPtr<ID3D12Resource> boneBuffer;
			void* boneMapped = nullptr;
			std::uint64_t boneCapacity = 0;  // bytes
			// (S1.4a C4) Merged skinning: this context's skinning table (group rows + shape rows) and surface table (group rows + job rows), upload
			// heap, persistently mapped (the bone buffer's life: written when the context records, replaced while it is free).
			ComPtr<ID3D12Resource> skinTable;
			void* skinTableMapped = nullptr;
			std::uint64_t skinTableCapacity = 0;  // bytes
			ComPtr<ID3D12Resource> surfaceTable;
			void* surfaceTableMapped = nullptr;
			std::uint64_t surfaceTableCapacity = 0;  // bytes
			// (54n E) Smooth Coarse Heads: this context's Phong pass table (group rows + 64-byte shape rows), the same rules.
			ComPtr<ID3D12Resource> tessTable;
			void* tessTableMapped = nullptr;
			std::uint64_t tessTableCapacity = 0;  // bytes
			// (46b) This context's point-light sources (upload heap, persistently mapped) and whether its
			// submission traced them (timestamps / ray counter to read back).
			ComPtr<ID3D12Resource> pointBuffer;
			void* pointMapped = nullptr;
			std::uint32_t pointCapacity = 0;  // bytes
			// (53h) This context's reflection lamp list (upload heap, persistently mapped; t9 of the reflection table).
			ComPtr<ID3D12Resource> reflectLampBuffer;
			void* reflectLampMapped = nullptr;
			std::uint32_t reflectLampCapacity = 0;  // bytes
			bool pointPending = false;
			bool pointCounted = false;    // (S3.1a C5) this submission's point / hair trace ran the count variants
			bool reflectCounted = false;  // (S3.1a C5) this submission's reflection trace ran a count variant
			bool fogCounted = false;      // (R8 telemetry) this submission's fog list ran an R8 kernel (its counters were copied for read-back)
			std::uint64_t pointFrame = 0;     // pointFrame_ when it was submitted
			// (47w) Adaptive skip: the lights whose coverage this submission counted (PointLightInput::coverage).
			std::array<PointCoverageKey, kPointCoverageLights> coverage{};
			std::uint32_t coverageCount = 0;
			// (46f) RTAO: its own list (same allocator, recorded after the trace list), the second fence's value its
			// submission signalled (0 = none: the context is free once fenceValue completed), read-back pending.
			ComPtr<ID3D12GraphicsCommandList4> aoList;
			std::uint64_t aoFenceValue = 0;
			bool aoPending = false;
			std::uint64_t aoFrame = 0;
			bool sunCounterPending = false;  // (U1-3) the sun counter was copied for this submission (sunFrame: sunCounterFrame_ then)
			std::uint64_t sunFrame = 0;
			bool reflectPending = false;  // (48a)
			std::uint64_t reflectFrame = 0;
			// (48d) The reflection rays' own list (same allocator, recorded after the RTAO list) and the third fence's value its submission
			// signalled (0 = none).
			ComPtr<ID3D12GraphicsCommandList4> reflectList;
			std::uint64_t reflectFenceValue = 0;
			// (49b) The fog list (same allocator, recorded after the reflection list) and the fourth fence's value its submission signalled.
			ComPtr<ID3D12GraphicsCommandList4> fogList;
			std::uint64_t fogFenceValue = 0;
			// (48f) Capture Materials: this context's per-instance attribute table (upload heap, persistently mapped; uint4 per TLAS instance).
			ComPtr<ID3D12Resource> instanceAttrBuffer;
			void* instanceAttrMapped = nullptr;
			std::uint32_t instanceAttrCapacity = 0;
			bool instanceAttrWritten = false;  // this submission's TLAS wrote it
			// (fix54m F4) This context's world surface index (upload heap, persistently mapped): one uint per TLAS instance (WorldSurfaceLayout.h).
			ComPtr<ID3D12Resource> worldSurfIndex;
			void* worldSurfIndexMapped = nullptr;
			std::uint32_t worldSurfIndexCapacity = 0;
			bool worldSurfIndexWritten = false;  // this submission's TLAS wrote it
			// (53v) Smooth-Surface Ray Start: this frame's character surface table (the normals unit's, see Backend::StageCharSurface).
			CharacterNormalsTable normalsTable;
			// (53z) The debug tools' class table of this submission (upload heap, persistently mapped; words) and whether it carries a probe frame
			// (its record and pixel copies are read back with the timestamps).
			ComPtr<ID3D12Resource> dbgTableBuffer;
			void* dbgTableMapped = nullptr;
			std::uint32_t dbgTableCapacity = 0;
			bool probePending = false;
			// (46m) Split Trace Sync: the point lights' own list (same allocator, recorded after the sun list); the
			// trace timestamps of this submission then end with the sun (the point lights have their own pair).
			ComPtr<ID3D12GraphicsCommandList4> pointList;
			bool splitTrace = false;
			Util::FrameTrace::RtPrepWork work{};  // (46p) what this submission's prep recorded (read with its timestamps)
		};
		/// (46f) A context may be reused once its submission (and its RTAO list, behind the second fence) completed.
		/// (48d) ... and its reflection list (behind the third fence).
		bool ContextFree(const CommandContext& a_context, std::uint64_t a_completed, std::uint64_t a_aoCompleted) const
		{
			return (a_context.fenceValue == 0 || a_context.fenceValue <= a_completed) && a_context.aoFenceValue <= a_aoCompleted &&
			       a_context.reflectFenceValue <= ReflectCompleted() && a_context.fogFenceValue <= FogCompleted();
		}
		[[nodiscard]] std::uint64_t AOCompleted() const { return aoFence_ ? aoFence_->GetCompletedValue() : UINT64_MAX; }
		[[nodiscard]] std::uint64_t ReflectCompleted() const { return reflectFence_ ? reflectFence_->GetCompletedValue() : UINT64_MAX; }
		[[nodiscard]] std::uint64_t FogCompleted() const { return fogFence_ ? fogFence_->GetCompletedValue() : UINT64_MAX; }

		enum class BlasState : std::uint8_t
		{
			Free,
			Queued,
			Built,      // usable; compaction size not read back yet
			Ready       // compacted (or compaction not worth it)
		};

		struct Blas
		{
			BlasState state = BlasState::Free;
			std::unique_ptr<ChunkGeometry> geometry;
			ArenaAlloc alloc;  // (46g) in asPool_ (was a committed resource per BLAS)
			std::uint64_t bytes = 0;
			std::uint32_t triangles = 0;
			std::uint32_t postbuildSlot = UINT32_MAX;
			std::uint64_t buildFence = 0;
			float boundsMin[3]{}, boundsMax[3]{};  // (45f) local box of the vertices, for the self-check
			// (45h) Alpha BLAS: its texcoords in the shared texcoord buffer (uint2 elements).
			std::uint32_t uvOffset = UINT32_MAX;
			std::uint32_t uvCount = 0;
			// (48f) Its attributes in the attribute buffer (uint4 elements, one per triangle; UINT32_MAX = none).
			std::uint32_t attrOffset = UINT32_MAX;
			std::uint32_t attrCount = 0;
			// (47l) A wind BLAS: its WindMesh (winds_); never in the build queue, never compacted (Ready once first built).
			std::uint32_t wind = UINT32_MAX;
			std::uint32_t vertexColor = 0;  // (53o) ChunkGeometry::AverageColor at creation (InstanceAttrs.w)
			float uvPerUnit = 0.0f;  // (R7, spec-r6-r8 3.1) alpha BLAS: median over its triangles of sqrt(texcoord area / area), mesh units (0 unknown)
			bool twoSheet = false;   // (fix54m F2) a world cut-out made of a duplicated, flipped sheet (SheetPairing.h PairWorldSheets)
			// (fix54m F4) Its world surface block (WorldSurfaceLayout.h) in worldSurf_ (16-byte units; UINT32_MAX = none) and the block's size.
			std::uint32_t surfOffset = UINT32_MAX;
			std::uint32_t surfCount = 0;
			std::uint32_t surfRecords = 0;             // its curved triangles (the status line)
			std::vector<std::uint32_t> surfWords;      // the block until it is uploaded with the build
		};

		// (47l) Foliage sway (BackendWind.cpp).
		static constexpr std::uint32_t kWindMaxVertices = 65536;           // per mesh (16-bit indices in the game's data)
		static constexpr std::uint32_t kWindMaxTriangles = 131072;
		static constexpr std::uint32_t kWindUploadsPerFrame = 32;          // new meshes uploaded per submission (a CPU budget bounds it too)
		static constexpr std::uint32_t kWindUploadVerticesPerFrame = 300000;
		static constexpr std::uint32_t kWindBuildsPerFrame = 12;           // first builds per frame while playing (refits are never capped)
		static constexpr std::uint32_t kWindBuildsLoading = 48;            // ... behind loading screens (BuildOnly)
		static constexpr float kWindUploadCpuMs = 0.5f;                    // render-thread CPU for new meshes per frame while playing
		// (47n) A wind source (one engine mesh): rest + index buffers, refs = the scene's reference + one per instance.
		struct WindSource
		{
			bool live = false;
			bool uploaded = false;
			std::unique_ptr<WindGeometry> geometry;  // until uploaded
			ArenaAlloc rest, index;                  // skinStaticPool_
			std::uint64_t restBytes = 0, indexBytes = 0;
			std::uint32_t vertices = 0, triangles = 0;
			bool opaque = true;
			std::uint32_t refs = 0;
			float boundsMin[3]{}, boundsMax[3]{};    // rest positions (the instances' self-check box grows by their sway)
			[[nodiscard]] std::uint64_t Bytes() const { return restBytes + indexBytes; }
		};
		// (47n) A wind instance: its posed vertices and BLAS over a source, its pose this frame and the pose it was last refit to.
		struct WindMesh
		{
			bool live = false;
			bool allocated = false;  // output + BLAS ranges taken (on its first build)
			bool built = false;      // first build recorded
			BlasHandle handle = kInvalidBlas;
			std::uint32_t source = UINT32_MAX;
			ArenaAlloc output, blas;  // skinOutputPool_ (posed), asPool_ (BLAS)
			std::uint64_t outputBytes = 0, blasBytes = 0;
			std::uint64_t buildScratch = 0, updateScratch = 0;
			std::uint32_t vertices = 0, triangles = 0;
			bool opaque = true;
			float meanAmplitude = 0.0f;  // the first build's pose (0.55 x this x alpha along the normal)
			bool hasPose = false;        // SetWindPose called
			float pose[4]{};             // magnitude, amplitude, frequency, timer
			bool posed = false;          // refit to a pose at least once
			float posedPose[4]{};        // the pose of the last refit (refit again only when it changes)
			// (47u) Skip Updates That Cannot Affect the Image: this frame's cull (SetWindCull) and late mark (SetWindLate).
			bool cull = false;
			bool late = false;
			[[nodiscard]] bool Stale() const;
			[[nodiscard]] std::uint64_t Bytes() const { return outputBytes + blasBytes; }
		};
		std::vector<WindSource> windSources_;
		std::vector<std::uint32_t> freeWindSources_;
		std::uint32_t windSourcesLive_ = 0;
		void FreeWindSource(std::uint32_t a_source);
		bool CreateWindPipeline();
		void SetWindFault(std::string a_reason);
		/// Frees a wind mesh's ranges (behind the fence) and forgets it (from ReleaseBlas).
		void ReleaseWindMesh(std::uint32_t a_index);
		void UploadWindMeshes(ID3D12GraphicsCommandList4* a_list, float a_cpuMs);
		/// Uploads, first builds (mean pose, up to a_maxBuilds) and this frame's refits (a_input non-null: every instance whose pose
		/// changed since its last refit). Inside the prep interval.
		void RecordWind(ID3D12GraphicsCommandList4* a_list, const FrameInput* a_input, std::uint32_t a_maxBuilds, float a_uploadCpuMs);
		/// (47u) Early Prep frames: the plants culled at Early Prep but marked late (reachable after all), refit into the TLAS list before
		/// the TLAS build (scratch regions after the ones Early Prep used).
		void RecordLateWind(ID3D12GraphicsCommandList4* a_list);
		std::uint64_t windScratchUsed_ = 0;  // (47u) scratch bytes this frame's RecordWind used (the late refits start after them)
		std::uint32_t windLatePending_ = 0;  // (47u) plants marked late since the last RecordWind / RecordLateWind
		/// Wind meshes still to upload or to build (BuildOnly has work).
		[[nodiscard]] bool WindWorkDue() const;
		ComPtr<ID3D12RootSignature> windRootSignature_;
		ComPtr<ID3D12PipelineState> windPipeline_;  // WindFoliageCS
		std::vector<WindMesh> winds_;
		std::vector<std::uint32_t> freeWinds_;
		std::deque<std::uint32_t> windUploadQueue_;  // (47n) sources
		ComPtr<ID3D12Resource> windScratch_;
		std::uint64_t windScratchBytes_ = 0;
		std::uint32_t windLive_ = 0;
		std::string windFault_;
		WindStats windStats_{};
		bool windRecorded_ = false;  // uploads / builds / refits recorded in this frame's list
		bool windMustSubmit_ = false;  // (47l) uploads / first builds among them (marked done when recorded: the list must run; refits alone may be dropped)

		// (45h) Alpha-tested casters.
		static constexpr std::uint32_t kAlphaTextureSlots = 4096;        // bindless table (TraceShadowsCS kAlphaTextureSlots)
		static constexpr std::uint32_t kAlphaDescriptorBase = 3;         // heap: depth SRV, visibility UAV, copy layers SRV, textures
		static constexpr std::uint32_t kAlphaLayerSize = 256;
		static constexpr std::uint32_t kAlphaLayerMips = 5;              // 256 .. 16
		static constexpr std::uint32_t kAlphaMaxInfos = 65536;
		static constexpr std::uint64_t kAlphaUvBytes = 64ull << 20;      // about 4.2 M alpha-tested triangles ((47q) 16 bytes each)
		static constexpr std::uint32_t kAlphaFallbackBit = 0x80000000u;  // record texture = copy layer (TraceShadowsCS)
		static constexpr std::uint32_t kAlphaFineSize = 1024;            // (R7 Q8) world cut-out copies: 1024 x 1024 (smaller sources: their own size)
		static constexpr std::uint32_t kAlphaFineMax = 512;              // at most this many (about 1.4 MB each with mips, R8)

		struct AlphaInfoGpu
		{
			std::uint32_t uvBase;
			std::uint32_t triangles;
			std::uint32_t texture;  // bindless slot, or kAlphaFallbackBit | layer
			std::uint32_t flags;
			float threshold;
			float alphaScale;
			float textureSize;    // (47q) the bindless texture's larger side and mip count (the trace reads them instead of GetDimensions)
			float textureLevels;
			float uvTransform[4];
		};
		static_assert(sizeof(AlphaInfoGpu) == 48);

		struct AlphaTextureEntry
		{
			ComPtr<ID3D11Texture2D> texture11;        // held: the key can never be a reused address
			ComPtr<ID3D11ShaderResourceView> view11;  // source of the copy until it is made
			std::uint32_t users = 0;
			std::uint32_t gpuIndex = UINT32_MAX;
			std::uint32_t sourceSize = 0;             // larger side of the game texture (copy mip choice)
			std::uint32_t sourceMips = 1;             // (47q) its mip count (AlphaInfoGpu::textureLevels)
			bool live = false;
			bool ready = false;
			// (R7 Q8) The 1024 copy: D3D11 texture (written by AlphaMaskCS), its D3D12 view in bindless slot fineSlot.
			ComPtr<ID3D11Texture2D> fine11;
			ComPtr<ID3D12Resource> fine12;
			std::uint32_t fineSlot = UINT32_MAX, fineSize = 0, fineMips = 0;
			std::uint64_t fineBytes = 0;
			bool fineWanted = false, fineReady = false, fineFailed = false;
		};

		struct DeferredFree
		{
			std::uint64_t fence;
			std::uint32_t value;
			std::uint32_t count;  // texcoord ranges only
		};

		bool EnsureAlphaUv();
		bool EnsureAlphaLayers();
		bool AllocateAlphaUv(std::uint32_t a_count, std::uint32_t& o_offset);
		void FreeAlphaUv(std::uint32_t a_offset, std::uint32_t a_count);
		void SetAlphaFault(std::string a_reason);
		void CollectAlphaRetired(std::uint64_t a_completed);
		bool EnsureAlphaInfoBuffer(CommandContext& a_context);
		void UpdateAlphaTextureStats();

		// (48f) RT reflections, Capture Materials (BackendMaterial.cpp).
		// Attributes: one default-heap buffer of kAttrBytes made with the first attribute BLAS (only while enabled: at the switch-on's
		// re-capture or behind a loading screen), a range per BLAS (uint4 elements, freed behind the fence like the alpha texcoords).
		static constexpr std::uint64_t kAttrBytes = 64ull << 20;  // 4.19 M triangles of 16 bytes
		static constexpr std::uint32_t kMaterialRetireFrames = 4;
		static constexpr std::uint32_t kMaterialMaxIds = 0xFFF0;    // ids >= this are markers (TraceReflectCS kMatNone ..)
		bool materialsEnabled_ = false;
		ComPtr<ID3D12Resource> attr_;
		AttrRangeAllocator attrAlloc_;                     // (48g) best fit, growable (MaterialAttributes.h)
		std::uint64_t attrBytes_ = 0;                      // (48g) current capacity
		ComPtr<ID3D12Resource> attrNext_;                  // (48g) the grown buffer, taking over at the next BuildQueued
		std::uint64_t attrCopyBytes_ = 0;                  // (48g) bytes of the old buffer to copy into attrNext_
		bool attrGrowFailed_ = false;
		// (fix54m F2) World two-sheet cloths: shapes checked / paired since the start (any thread: CreateBlasBody runs on the loading thread too), the
		// largest byte written; live alpha BLASes [0] single, [1] two-sheet (render thread: ReleaseBlas / CreateBlasBody under the backend's use).
		std::atomic<std::uint32_t> worldSheetChecked_{ 0 }, worldSheetShapes_{ 0 }, worldSheetMaxByte_{ 0 };
		std::uint32_t worldSheetLive_[2] = { 0, 0 };
		// (fix54m F4) The world surface records (WorldSurfaceLayout.h; BackendNormals.cpp): one default-heap buffer of kWorldSurfBytes, a range per
		// opaque BLAS with curved triangles for its life (best fit, AttrRangeAllocator in 16-byte units), uploaded with its build. Starts at
		// kWorldSurfBytes and grows by kWorldSurfStep up to kWorldSurfMaxBytes as the attributes do (48g): a range that does not fit, or over 75 % in
		// use, makes a bigger buffer that takes over at the next BuildQueued (old content copied first: every range keeps its offset).
		static constexpr std::uint64_t kWorldSurfBytes = 64ull << 20;
		static constexpr std::uint64_t kWorldSurfStep = 32ull << 20;
		static constexpr std::uint64_t kWorldSurfMaxBytes = 256ull << 20;
		ComPtr<ID3D12Resource> worldSurf_;
		ComPtr<ID3D12Resource> worldSurfNext_;  // the grown buffer, taking over at the next BuildQueued
		std::uint64_t worldSurfLiveBytes_ = 0;   // worldSurf_'s size (what the shaders see)
		std::uint64_t worldSurfBytes_ = 0;       // the capacity the allocator hands out (worldSurfNext_'s size while one is pending)
		std::uint32_t worldSurfGrowths_ = 0;
		bool worldSurfGrowFailed_ = false;
		bool GrowWorldSurf(const char* a_why);
		void RecordWorldSurfGrowth(ID3D12GraphicsCommandList4* a_list);
		AttrRangeAllocator worldSurfAlloc_;
		bool worldSurfFailed_ = false;
		std::uint64_t worldSurfUsed_ = 0;  // 16-byte units
		std::uint64_t worldSurfPeak_ = 0;
		std::uint64_t worldSurfRefused_ = 0;
		std::uint64_t worldSurfBlocks_ = 0, worldSurfRecords_ = 0, worldSurfTriangles_ = 0;  // live: blocks, curved triangles, their BLASes' triangles
		std::uint64_t worldSurfNoNormals_ = 0;  // opaque BLASes created without captured normals (old recordings, terrain, failed reads)
		std::vector<DeferredFree> retiredWorldSurf_;
		bool AllocateWorldSurf(std::uint32_t a_count, std::uint32_t& o_offset);
		void FreeWorldSurf(std::uint32_t a_offset, std::uint32_t a_count);
		void CollectWorldSurfRetired(std::uint64_t a_completed);
		bool EnsureWorldSurfIndex(CommandContext& a_context, std::uint32_t a_instances);
		void StageWorldSurf(CommandContext& a_context);
		void StageNullWorldSurf();
		std::uint32_t attrRefusedSinceGrow_ = 0;
		// (54o det-fix) The switch-on window in frames: the a_frame of the first PrepareMaterialResources / UpdateMaterials after the switch-on
		// (a recorded call argument, so the replay takes the same growth decision at any speed). Pending = the switch-on frame not seen yet
		// (counts as inside the window, as the old wall-clock window started at the switch-on itself).
		std::uint32_t materialsEnabledFrame_ = 0;
		bool materialsEnabledFramePending_ = false;
		void AnchorMaterialsEnabledFrame(std::uint32_t a_frame)
		{
			if (materialsEnabledFramePending_) {
				materialsEnabledFrame_ = a_frame;
				materialsEnabledFramePending_ = false;
			}
		}
		static constexpr std::uint64_t kAttrGrowStep = 32ull << 20;
		static constexpr std::uint64_t kAttrMaxBytes = 128ull << 20;
		// (53k) "Attribute Buffer: Cap at 96 MB": no growth past 96 MB (a range that does not fit: that BLAS has no attributes, its hits take the
		// cubemap colour as with materials unavailable). An already larger buffer is kept until the materials are switched off.
		static constexpr std::uint64_t kAttrCappedBytes = 96ull << 20;
		bool attrCap_ = false;
		// (53p) "Attribute Buffer: Grow With Free VRAM": while at least kAttrAdaptiveFreeBytes of the VRAM budget are free, growth may go up to
		// kAttrAdaptiveMaxBytes (overrides the 96 / 128 MB limits; growth still only behind a loading screen). Less free: the old limit.
		static constexpr std::uint64_t kAttrAdaptiveMaxBytes = 256ull << 20;
		static constexpr std::uint64_t kAttrAdaptiveFreeBytes = 1536ull << 20;
		bool attrAdaptive_ = false;
		std::uint64_t attrVramFree_ = 0;  // last reported free VRAM budget (bytes; 0 = unknown)
		[[nodiscard]] std::uint64_t AttrMaxBytes() const
		{
			if (attrAdaptive_ && attrVramFree_ >= kAttrAdaptiveFreeBytes)
				return kAttrAdaptiveMaxBytes;
			return attrCap_ ? kAttrCappedBytes : kAttrMaxBytes;
		}

	public:
		void SetAttrCap(bool a_on)
		{
			RecScope rec(recorder_, RecOp::SetAttrCap, a_on);
			attrCap_ = a_on;
		}
		/// (53p) Grow With Free VRAM: on/off and the free VRAM budget now (bytes, 0 = unknown).
		void SetAttrAdaptive(bool a_on, std::uint64_t a_vramFree)
		{
			RecScope rec(recorder_, RecOp::SetAttrAdaptive, a_on, a_vramFree);
			attrAdaptive_ = a_on;
			attrVramFree_ = a_vramFree;
		}
		[[nodiscard]] std::uint64_t AttrLimitBytes() const { return AttrMaxBytes(); }
		[[nodiscard]] std::uint64_t AttrVramFree() const { return attrVramFree_; }

	private:
		// (54o det-fix) Growth allowed for this many frames after the switch-on (its re-capture): 15 s at 60 fps, as the old 15000 ms window.
		// Counted in frames, not wall time: the re-capture is metered per frame, and wall time made the decision depend on CPU load (and the
		// replay on its speed). In the seven gate captures the last switch-on growth came at most 399 frames after the switch-on (Solitude;
		// Riverwood02 +158 / +241 / +302), so 900 keeps over 2x headroom.
		static constexpr std::uint32_t kAttrEnableWindowFrames = 900;
		bool AttrGrowthAllowed() const;
		bool GrowAttributes(const char* a_why);
		void RecordAttributeGrowth(ID3D12GraphicsCommandList4* a_list);
		void LogDeviceRemovedReasons(const char* a_where, HRESULT a_hr);
		std::vector<DeferredFree> retiredAttr_;
		std::uint64_t attrUsed_ = 0;                       // uint4 elements
		bool attrFailed_ = false;                          // could not be created: no attributes until switched off and on
		bool EnsureAttributes();
		bool AllocateAttributes(std::uint32_t a_count, std::uint32_t& o_offset);
		void FreeAttributes(std::uint32_t a_offset, std::uint32_t a_count);
		void CollectAttrRetired(std::uint64_t a_completed);
		bool EnsureInstanceAttrBuffer(CommandContext& a_context, std::uint32_t a_instances);
		// Materials (D3D11 side): game textures -> page layers, materials -> table entries (MaterialCopyCS fills the layers).
		struct MaterialGpu
		{
			std::uint32_t layer;    // global page layer of the texture (page = layer / kMaterialPageLayers), 0xFFFF = none / not copied yet
			std::uint32_t flags;    // 1 terrain, 2 a texture is registered, 4 its copy is still pending
			std::uint32_t terrain[3];  // terrain: the six layers' page layers, 16 bits each (0xFFFF = none / pending)
			std::uint32_t tint;     // RGBA8 (terrain: the quadrant's average vertex colour; others white)
			std::uint32_t readyFrame;  // (48g) frame its copy (terrain: the last of its layers) became ready (ReflectShadeCS fades it in)
			std::uint32_t pad;
			float uvTransform[4];   // offset xy, scale zw
			float emissive[4];      // (48g) rgb the shape's emissive colour x multiplier (gamma units), w unused
			float emit[4];          // (48h) rgb EmitColor (colour x multiplier; External Emittance refreshed), w the multiplier
			std::uint32_t glow[4];  // (48h) glow copy layer (0xFFFF none / pending), its ready frame, kEmit* flags, 0
		};
		static_assert(sizeof(MaterialGpu) == 96);
		static constexpr std::uint32_t kEmitOn = 1u, kEmitGlowMap = 2u, kEmitGlowPending = 4u, kEmitSourced = 8u;  // (48h) MaterialGpu::glow[2]
		static constexpr std::uint32_t kEmitRefreshFrames = 8;  // (48h) External Emittance colours re-read every this many UpdateMaterials
		struct MatTexture
		{
			ComPtr<ID3D11Texture2D> texture11;        // held: the key can never be a reused address
			ComPtr<ID3D11ShaderResourceView> view11;  // source of the copy until it is made
			std::uint32_t layer = UINT32_MAX;
			std::uint32_t users = 0;
			std::uint32_t sourceSize = 0;
			std::uint32_t sourceMips = 1;
			bool live = false;
			bool ready = false;
			std::uint32_t readyFrame = 0;  // (48g)
			bool alphaWeighted = false;    // (53p) MaterialCopyCS averages colour by alpha (transparent texels do not count)
		};
		struct MatEntry
		{
			std::array<std::uint32_t, 6> textures{ UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX };
			float uvTransform[4] = { 0.0f, 0.0f, 1.0f, 1.0f };
			std::uint32_t tint = 0xFFFFFFFFu;
			float emissive[3] = { 0.0f, 0.0f, 0.0f };  // (48g)
			// (48h) The Glow path's emission; textures[1] holds the glow texture (released with the others).
			std::uint32_t emitFlags = 0;              // kEmitOn / kEmitGlowMap / kEmitSourced
			float emitColor[3] = { 0.0f, 0.0f, 0.0f };  // colour (not multiplied); for a sourced one the last value read
			float emitMult = 0.0f;
			const float* emitSource = nullptr;
			const void* emitRegion = nullptr;         // (53o) the source is this region's emittance (Window Light Glass)
			bool emitSourceDead = false;              // a read of the source faulted: not read again
			std::uint32_t pad = 0;                    // (53o) MaterialGpu::pad (kMatPad*)
			std::uint32_t users = 0;
			bool terrain = false;
			bool live = false;      // allocated (also while retired)
			bool retired = false;   // no user any more, waiting kMaterialRetireFrames for its id to be reused
		};
		struct MatKey
		{
			std::uint32_t texture;
			std::uint32_t uv[7];  // (48g) uv transform (4) + emissive (3), as bit patterns
			// (48h) The Glow path: glow texture handle, kEmit* flags, colour (zero for a sourced one: its colour changes at runtime) and
			// multiplier as bit patterns, the source pointer.
			std::uint32_t glow;
			std::uint32_t emitFlags;
			std::uint32_t emit[4];
			std::uint64_t source;
			std::uint32_t pad;  // (53o)
			bool operator==(const MatKey&) const = default;
		};
		static MatKey MakeMatKey(std::uint32_t a_texture, const float a_uv[4], const float a_emissive[3], const MatEntry& a_emit)
		{
			MatKey key{};
			key.texture = a_texture;
			for (int i = 0; i < 4; ++i)
				key.uv[i] = std::bit_cast<std::uint32_t>(a_uv[i]);
			for (int i = 0; i < 3; ++i)
				key.uv[4 + i] = std::bit_cast<std::uint32_t>(a_emissive[i]);
			key.glow = a_emit.textures[1];
			key.emitFlags = a_emit.emitFlags;
			for (int i = 0; i < 3; ++i)
				key.emit[i] = a_emit.emitSource ? 0u : std::bit_cast<std::uint32_t>(a_emit.emitColor[i]);
			key.emit[3] = std::bit_cast<std::uint32_t>(a_emit.emitMult);
			key.source = reinterpret_cast<std::uintptr_t>(a_emit.emitSource);
			key.pad = a_emit.pad;
			return key;
		}
		struct MatKeyHash
		{
			std::size_t operator()(const MatKey& a_key) const noexcept
			{
				std::size_t h = a_key.texture;
				for (const auto v : a_key.uv)
					h = h * 1000003u ^ v;
				h = h * 1000003u ^ a_key.glow;
				h = h * 1000003u ^ a_key.emitFlags;
				for (const auto v : a_key.emit)
					h = h * 1000003u ^ v;
				h = h * 1000003u ^ static_cast<std::size_t>(a_key.source);
				h = h * 1000003u ^ a_key.pad;  // (53o)
				return h;
			}
		};
		/// (48h) Re-reads the External Emittance colours (every kEmitRefreshFrames calls; SEH-guarded reads of the source forms); a changed
		/// colour marks the table dirty (never the key: the material keeps its id).
		void RefreshEmission();
		std::uint32_t emitRefreshTick_ = 0;
		EmitOverride emitOverride_ = nullptr;  // (53o)
		std::vector<std::uint8_t> glowMarks_;  // (48h) UpdateMaterialStats scratch (distinct glow textures)
		struct MatPage
		{
			ComPtr<ID3D11Texture2D> texture;
			ComPtr<ID3D11ShaderResourceView> srv;
			std::array<ComPtr<ID3D11UnorderedAccessView>, kMaterialTextureMips> uavs;
		};
		std::vector<MatTexture> matTextures_;
		std::vector<std::uint32_t> freeMatTextures_;
		std::unordered_map<ID3D11Texture2D*, std::uint32_t> matTextureIndex_;
		std::vector<MatEntry> materials_;
		std::vector<std::uint16_t> freeMaterials_;
		std::vector<std::pair<std::uint32_t, std::uint16_t>> retiredMaterials_;  // frame retired, id
		std::unordered_map<MatKey, std::uint16_t, MatKeyHash> materialIndex_;
		std::deque<std::uint32_t> matCopyQueue_;  // textures waiting for a layer / their copy
		std::vector<MatPage> matPages_;
		std::vector<std::uint32_t> freeMatLayers_;
		std::uint32_t nextMatLayer_ = 0;

		bool matPageFailed_ = false;
		ComPtr<ID3D11Buffer> matTable_;
		ComPtr<ID3D11ShaderResourceView> matTableSrv_;
		std::uint32_t matTableCapacity_ = 0;
		bool matTableDirty_ = false;
		ComPtr<ID3D11Buffer> matCopyCB_;
		ComPtr<ID3D11SamplerState> matCopySampler_;
		std::uint32_t matFrame_ = 0;
		MaterialStats matStats_{};
		std::uint32_t AcquireMatTexture(ID3D11Texture2D* a_texture, ID3D11ShaderResourceView* a_view, bool a_alphaWeighted = false);
		void ReleaseMatTexture(std::uint32_t a_texture);
		std::uint16_t AllocateMaterial();
		void RecycleMaterials(std::uint32_t a_frame, bool a_all);
		bool CreateMaterialPage(const char* a_when);
		void UploadMaterialTable();
		void UpdateMaterialStats();
		void ReleaseMaterialResources();

		// (45i) Skinned characters.
		static constexpr std::uint32_t kSkinMaxVertices = 65536;          // per shape (16-bit indices in the game's data)
		static constexpr std::uint32_t kSkinMaxTriangles = 131072;        // per shape
		static constexpr std::uint32_t kSkinMaxBones = 256;               // per shape (8-bit bone indices)
		static constexpr std::uint32_t kSkinUploadsPerFrame = 64;         // new shapes made per submission (46g: pools, a CPU budget bounds it)
		static constexpr std::uint32_t kSkinUploadVerticesPerFrame = 400000;
		static constexpr std::uint32_t kSkinBuildsPerFrame = 8;           // first builds per frame (refits are never capped)
		static constexpr std::uint32_t kSkinRebuildsPerFrame = 2;         // periodic rebuilds per frame
		static constexpr std::uint32_t kSkinRebuildFrames = 240;          // a shape is rebuilt after this many refits
		static constexpr std::uint64_t kSkinMaxBoneFloats = 4ull << 20;   // 16 MB of bone matrices per frame

		struct SkinShape
		{
			bool live = false;
			bool uploaded = false;  // buffers created and filled
			bool built = false;     // BLAS built at least once
			std::unique_ptr<SkinGeometry> geometry;  // until uploaded
			// (46g) Pool ranges (were four committed resources per shape): rest + index in skinStaticPool_, the skinned
			// vertices in skinOutputPool_, the BLAS in asPool_.
			ArenaAlloc rest, index, output, blas;
			std::uint64_t restBytes = 0, indexBytes = 0, outputBytes = 0, blasBytes = 0;
			std::uint64_t buildScratch = 0, updateScratch = 0;
			std::uint32_t vertices = 0, triangles = 0, boneCount = 0;
			std::uint32_t uvOffset = UINT32_MAX, uvCount = 0;  // alpha texcoords (hair)
			std::uint32_t attrOffset = UINT32_MAX, attrCount = 0;  // (48g) its attribute range (Capture Materials)
			std::uint32_t refits = 0;                          // since the last build
			std::uint64_t lastSubmission = 0;                  // a shape is skinned once per frame
			// (46m) Merge Character Parts: no BLAS of its own (built = inside a built merged BLAS); skinned = its skinned
			// vertices were written at least once (a merged BLAS may be refit from them on a still frame); serial = unique
			// per shape ever made (handles are reused), what a merged BLAS's member list compares.
			bool grouped = false;
			bool skinned = false;
			std::uint64_t serial = 0;
			float weightErr = 0.0f;  // (54r F1) SkinGeometry::weightErr (static)
			std::uint64_t cutoutFrame = 0;  // (contract S3) CutoutTraced: cutoutFrame_ when it last entered the TLAS as a cut-out
			bool skin = false;       // (F2-D) SkinGeometry::skin (static)
			float tessLift = 0.0f;   // (F2-D) Smooth Coarse Heads: the largest Phong lift of the traced sub-triangles (BuildTess; 0 untessellated)

			// (53k) attrOwned: its attribute range is its own (false: a replacement took it over; not freed with this shape). restCpu: the rest
			// vertices kept after the upload (keepRest); restVersion counts UpdateSkinRest calls, restApplied the version uploaded, restSkinned the
			// version its last skinning read; restQueued: in skinRestQueue_.
			bool attrOwned = true;
			std::vector<SkinVertex> restCpu;
			std::vector<std::uint32_t> restNormalsCpu;  // (54k) its normals (4 bytes per vertex), for the scene snapshot
			bool keepRest = false;
			std::uint32_t restVersion = 0, restApplied = 0, restSkinned = 0;
			bool restQueued = false;
			// (U1-1) The deformation version of its skinned vertices: the frame of the bones its last skinning read (SkinDraw::poseFrame) and the
			// morph frame the producer gave with them. Written at ONE place, RecordSkinning's skinning dispatch (every skinning kernel passes it).
			std::uint32_t poseFrame = 0, morphFrame = 0;
			// ... and of the copy its own BLAS holds (a shape with a BLAS of its own: built / refit in the frame it is skinned), with the rest
			// version that skinning read.
			std::uint32_t blasPoseFrame = 0, blasMorphFrame = 0, blasRest = 0;
			// (53v) Smooth-Surface Ray Start: the rest range holds the vertex normals after the vertices (at RestNormalOffset), the output range the
			// skinned ones after the skinned positions (at OutputNormalOffset); false = none (SkinCharactersCS skips them, no surface record).
			bool normals = false;
			// (54e) Hair Density Counted Once: kHairTwinSamples rest positions (Characters' kContentSamples sampling: vertex (2i + 1) x count / 32), taken
			// at creation (the geometry is gone after the upload) and refreshed by UpdateSkinRest; cut-out shapes only.
			bool twinSamplesOk = false;
			std::array<float, kHairTwinSamples * 3> twinSamples{};
			// (R7, spec-r6-r8 3.2) Opaque shapes: up to kBodyPoints rest positions (every n-th vertex), what the fur rule tests "a body under the
			// shells" against. Empty for cut-out shapes.
			std::vector<float> bodyPoints;
			// (R3 / R4) Cut-out shapes: the texel density (texcoords per unit before the material's transform; 0 unknown) and the sheet pairing's counts
			// (SheetPairing.h; the states themselves are in the triangles' texcoord records).
			float uvPerUnit = 0.0f;
			std::uint32_t sheetPaired = 0, sheetDuplicates = 0;
			// (54n E) Smooth Coarse Heads (Phong 1->4; SkinTessCS.hlsl). tess: granted at creation (fixed for the shape's life). The traced copy is
			// then tessVertices = vertices + edges vertices (the skinned corners, then one Phong edge point per unique edge) in tessOutput (positions,
			// then the recomputed vertex normals at TracedOutputNormalOffset) and 4 x triangles sub-triangles: sub-triangle 4t + k of parent t =
			// (a, ab, ca), (ab, b, bc), (ca, bc, c), (ab, bc, ca); parent = prim >> 2 (TessParentBary in CharacterNormals.hlsli maps the
			// barycentrics). tessStatic holds (byte offsets from its start) the sub-triangle indices at 0, the edges (uint2) at tessEdgeOff, each
			// traced vertex's weld group at tessWeldOff, the groups' first list entry (groups + 1) at tessGroupOff, and the groups' sub-triangle
			// lists at tessListOff (one entry per sub-triangle corner in the group: the 54n welded, area-weighted sum on the GPU, switch off only).
			bool tess = false;
			bool tessFlip = false;  // the shape's normals point against its winding (the builder's outward sign)
			// (54o E2c) Characters: Face Normals Follow Expressions (SkinGeometry::faceNormals): the one builder's clusters (crease rule, from the
			// capture positions) and the indices, for its rebuild on every rest update. Empty = not a followed face.
			RayTracingVertexNormals::Topology faceTopology;
			std::vector<std::uint32_t> faceIndices;
			[[nodiscard]] bool FaceNormals() const { return faceTopology.Valid(); }
			// (54o E2d) kTessRequestFresh (row flag 2): the dense copy's weld groups are the builder's crease clusters and SkinTessCS TESS_NORMALS
			// recomputes its normals by the shared rule (Shaders/VertexNormalRule.hlsli), normalised as on the CPU.
			bool tessFaceRule = false;
			std::uint32_t tessVertices = 0, tessEdges = 0, tessGroups = 0;
			std::uint64_t tessEdgeOff = 0, tessWeldOff = 0, tessGroupOff = 0, tessListOff = 0;
			std::uint64_t tessStaticBytes = 0, tessOutputBytes = 0;
			ArenaAlloc tessStatic, tessOutput;
			std::vector<std::uint32_t> tessStaticCpu;  // until uploaded
			[[nodiscard]] std::uint64_t RestNormalOffset() const { return (static_cast<std::uint64_t>(vertices) * sizeof(SkinVertex) + 255) & ~255ull; }
			[[nodiscard]] std::uint64_t OutputNormalOffset() const { return (static_cast<std::uint64_t>(vertices) * 12 + 255) & ~255ull; }
			[[nodiscard]] std::uint64_t Bytes() const { return restBytes + indexBytes + outputBytes + blasBytes + tessStaticBytes + tessOutputBytes; }
			// (54n E) What the BLAS, the surface records and the TLAS read: the tessellated copy when tess, else the skinned shape itself.
			[[nodiscard]] std::uint32_t TracedVertices() const { return tess ? tessVertices : vertices; }
			[[nodiscard]] std::uint32_t TracedTriangles() const { return tess ? triangles * 4 : triangles; }
			[[nodiscard]] const ArenaAlloc& TracedOutput() const { return tess ? tessOutput : output; }
			[[nodiscard]] const ArenaAlloc& TracedIndex() const { return tess ? tessStatic : index; }
			[[nodiscard]] bool TracedReady() const { return output.Valid() && index.Valid() && (!tess || (tessOutput.Valid() && tessStatic.Valid())); }
		};

		// (46m) Merge Character Parts: one BLAS per character (SkinDraw::group) holding its opaque shapes as geometries,
		// built when the member list changes (equip, a new or released shape) and refit in place on every frame a member
		// was skinned (one refit instead of one per shape: the per-build cost was most of the skinning's GPU time).
		struct SkinGroup
		{
			std::uint32_t key = 0;
			ArenaAlloc blas;
			std::uint64_t blasBytes = 0;  // allocated (a little above the member list's need: small additions fit in place)
			std::uint64_t buildScratch = 0, updateScratch = 0;
			std::vector<std::uint64_t> serials;  // the built BLAS's members, in geometry order
			// (U1-1) Per member, in geometry order: the deformation version its skinned vertices had when this BLAS last read them (a build or a
			// refit) and the rest version that skinning had read: uint3 (pose frame, morph frame, rest version). A held BLAS keeps them.
			std::vector<std::uint32_t> versions;
			bool built = false;
			bool seen = false;  // drawn this frame (unseen groups are released)
			std::uint32_t refits = 0;
			std::int64_t lastSeenQpc = 0;  // (46q) the grace period of Budget Builds by GPU Time
			// (50p) F1 consecutive frames its old BLAS was held for a changed member list; D1 the last record frame it had an instance and why
			// it has none this frame.
			std::uint32_t holdFrames = 0;
			std::uint64_t instancedFrame = 0;
			SkinGroupMiss miss = SkinGroupMiss::None;
			std::uint64_t missTris = 0;
		};
		struct SkinGroupInstance
		{
			D3D12_GPU_VIRTUAL_ADDRESS blas = 0;
			double x = 0.0, y = 0.0, z = 0.0;
			bool npc = false;
			std::uint32_t owner = 0;
			std::uint32_t members = 0;
			std::uint32_t firstMember = 0;  // (48g) its member draws (geometry order) at skinGroupMembers_[firstMember ..]
			bool held = false;  // (50p) F1: the last built BLAS (its geometry order is not this frame's member list: no per-member records)
			std::uint32_t firstVersion = 0, versions = 0;  // (U1-1) its geometries' published versions at skinGroupVersions_[firstVersion ..]
		};
		// (U1-1) This frame's published versions of the merged instances' geometries (SkinGroupInstance::firstVersion), made by RecordSkinning.
		std::vector<SkinVersion> skinGroupVersions_;
		// (U1-1) ... and of the draws with a BLAS of their own, by draw index (made with the same draw list; a draw not traced: unknown).
		std::vector<SkinVersion> skinDrawVersions_;
		std::uint32_t skinFrame_ = 0;       // (U1-1) the producer's frame of this frame's draws (SkinDraw::frame; 0: none / unknown)
		bool skinVersionsAssumed_ = false;  // (U1-1) the draws come from a recording without versions (BackendRecord states the assumption made)
		bool skinVersionsAssumedLogged_ = false;
		std::uint32_t skinVersionsStale_ = 0;  // (U1-1) geometries published this frame whose pose or morph is not this frame's
		/// (U1-1) A draw's geometry version as published: a_pose / a_morph / a_rest are the copy the traced BLAS holds.
		SkinVersion PublishedVersion(const SkinDraw* a_draw, const SkinShape* a_shape, std::uint32_t a_pose, std::uint32_t a_morph, std::uint32_t a_rest);
		float skinWeightErrFrameMax_ = 0.0f;  // (54r F1) this frame's largest weight term of the drawn shapes (PublishedVersion's stand-in)
		float skinTessLiftMax_ = 0.0f;        // (F2-D) the largest Smooth Coarse Heads lift made this session (PublishedVersion's stand-in)

		bool skinKeep_ = false;  // (50p)
		std::uint64_t skinRecordFrame_ = 0;  // (50p) RecordSkinning calls that reached the merged groups
		std::mutex skinEventMutex_;
		std::vector<SkinGroupEvent> skinEvents_;
		static constexpr float kSkinGroupSlack = 1.25f;  // a merged BLAS is allocated this much above its need

		bool CreateSkinPipelines();
		void SetSkinFault(std::string a_reason);
		/// (46m) Gives a merged BLAS's memory back (behind the fence) and forgets it.
		void ReleaseSkinGroup(SkinGroup& a_group);
		/// (46m) Every merged BLAS (characters released, switched off).
		void ReleaseSkinGroups();
		void UploadSkinShapes(ID3D12GraphicsCommandList4* a_list, float a_cpuMs);
		/// (53k) Update in Place: the queued rest re-uploads (before the skinning that reads them).
		void UploadSkinRest(ID3D12GraphicsCommandList4* a_list);
		std::vector<SkinHandle> skinRestQueue_;
		// (54o E2b) The face-normal rebuilds since the last rest upload (UpdateSkinRest runs between frames); moved to SkinStats there.
		std::uint32_t faceNormalRebuildsPending_ = 0, faceNormalVerticesPending_ = 0;
		double faceNormalMsPending_ = 0.0;
		static constexpr std::uint64_t kSkinRestBytesPerFrame = 8ull << 20;
		/// Skins this frame's draws, builds / refits their BLASes; o_ready[i] = draw i can be traced.
		void RecordSkinning(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, const FrameInput& a_input,
			std::vector<std::uint8_t>& o_ready);
		/// (54n E) Smooth Coarse Heads: the Phong passes (SkinTessCS: edge points, then the recomputed normals) of the tessellated shapes skinned
		/// this frame (a_shapes), between the skinning and the builds; the skinned-output blocks are UAV. Uses the merged root signature.
		void RecordSkinTess(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, const std::vector<SkinHandle>& a_shapes);
		/// (54n E) Builds the tessellated topology of a requested shape (CreateSkinShapeBody); false = not tessellated (o_fine: fine enough).
		bool BuildSkinTess(const SkinGeometry& a_geometry, SkinShape& io_shape, bool& o_fine);
		/// (54o E2b) Faces: Normals Follow Expressions: the weld clusters and lists of a face shape (at creation), and its normals from positions.
		void BuildFaceNormals(SkinGeometry& io_geometry, SkinShape& io_shape);
		double RebuildFaceNormals(const SkinShape& a_shape, const SkinVertex* a_vertices, std::uint32_t* o_normals);  // the CPU ms (also summed in SkinStats)
		std::uint32_t CreateAlphaInfoAt(std::uint32_t a_uvOffset, std::uint32_t a_triangles, AlphaTexture a_texture, const AlphaMaterial& a_material);

		struct Retired
		{
			std::uint64_t fence;
			ComPtr<ID3D12Pageable> object;
			std::uint64_t bytes;
			std::uint64_t* counter;  // stat to subtract from when released (may be null)
		};

		bool Fail(const std::string& a_operation, HRESULT a_result);
		/// The fence value after which an object retired now is no longer used by the GPU. (45n) While builds /
		/// skinning are recorded or in flight without the D3D11 ready signal behind them (split submission, Early
		/// Prep) that is the trace's done value (+2), not the D3D11 ready value (+1): the ready value is signalled
		/// by the game's queue, which is not ordered after our builds.
		[[nodiscard]] std::uint64_t RetireValue() const { return fenceValue_ + retireAhead_; }
		void Retire(ComPtr<ID3D12Pageable> a_object, std::uint64_t a_bytes, std::uint64_t* a_counter);
		void StopReleaseThread();
		void ReleaseThreadMain();
		void CollectRetired();
		void CollectCompleted(std::uint64_t a_completed, std::uint64_t a_aoCompleted);  // (50f)
		void CollectTimestamps(std::size_t a_index);
		/// (46p) a_owner: the video-memory owner it is counted under (F7 vram_*).
		ComPtr<ID3D12Resource> CreateBuffer(std::uint64_t a_bytes, D3D12_HEAP_TYPE a_heap, D3D12_RESOURCE_STATES a_state, bool a_uav,
			Util::FrameTrace::VramOwner a_owner = Util::FrameTrace::VramOwner::RtOther);
		// (46p) Parallel BLAS Builds (always, 47m: a batch's scratch slices fit this, else the shared scratch and a barrier each),
		// residency priority.
		static constexpr std::uint64_t kParallelScratchBytes = 64ull << 20;
		std::atomic<bool> residencyHigh_{ false };  // read on the pool thread too
		/// (46p) Sets a_objects' residency priority to the current one (HIGH / NORMAL); null entries are skipped.
		void ApplyResidency(ID3D12Pageable* const* a_objects, std::size_t a_count);
		void ApplyResidency(ID3D12Pageable* a_object) { ApplyResidency(&a_object, 1); }
		// (46q) RT: Submit on a Worker Thread. Calls on queue_ go through these: right away (off) or staged and handed to the
		// submit thread in order at KickSubmits() (on). A recording step stages its calls and kicks once at its end, so the
		// submit thread never executes a list whose allocator the render thread is still recording into.
		struct SubmitOp
		{
			enum class Kind : std::uint8_t
			{
				Execute,
				Signal,
				Wait
			};
			Kind kind = Kind::Execute;
			ID3D12CommandList* list = nullptr;  // owned by a command context (kept until Shutdown, which drains first)
			ID3D12Fence* fence = nullptr;       // owned by the backend
			std::uint64_t value = 0;
			const char* what = "";
		};
		struct SubmitBatch
		{
			std::vector<SubmitOp> ops;
			std::int64_t kickQpc = 0;
		};
		/// (S1.4a C2) a_step's queue (always queue_ while only DIRECT / NORMAL exists).
		[[nodiscard]] ID3D12CommandQueue* QueueFor(QueueStep a_step) const;
		HRESULT QueueExecute(QueueStep a_step, ID3D12CommandList* a_list);
		HRESULT QueueSignal(ID3D12Fence* a_fence, std::uint64_t a_value, const char* a_what);
		HRESULT QueueWait(ID3D12Fence* a_fence, std::uint64_t a_value, const char* a_what);
		void KickSubmits();
		/// A queue Signal the submit thread could not make: the fence value is set from the CPU (a D3D11 wait for it must end).
		static void SignalFromCpu(const SubmitOp& a_op);
		void StopSubmitThread();
		void SubmitThreadMain();
		/// Starts the submit thread when no prepared frame is open (it stays off after a failed start: the internal fallback).
		void ApplySubmitMode();
		/// A D3D12 call the submit thread made failed: Fail() with it (render thread). True = failed.
		bool CheckSubmitError();
		/// The prep allocator / TLAS list of a context (Submit on a Worker Thread); false = could not be created.
		bool EnsureWorkerLists(CommandContext& a_context);
		bool submitOn_ = false;
		bool submitThreadFailed_ = false;
		std::vector<SubmitOp> submitStaged_;
		std::mutex submitMutex_;
		std::condition_variable submitCv_;
		std::deque<SubmitBatch> submitQueue_;
		bool submitStop_ = false;
		bool submitBusy_ = false;
		std::int64_t submitBusyKickQpc_ = 0;  // under submitMutex_: hand-over time of the batch being executed
		bool submitStallLogged_ = false;      // under submitMutex_
		bool submitDetached_ = false;         // process exit: the thread was detached (its lock is never taken again)
		std::thread submitThread_;
		HRESULT submitError_ = S_OK;  // under submitMutex_
		std::string submitErrorWhat_;
		SubmitSample submitSample_{};  // under submitMutex_
		// (46q) The highest value only our queue signalled on the shared fence without a D3D11 ready value before it
		// (BuildOnly, AbandonPrepared), and the highest value the D3D11 queue waited for: with the submit thread the
		// D3D11 queue first waits for the former before its next ready signal, so the fence never goes backwards.
		std::uint64_t d3d12OnlySignal_ = 0;
		std::uint64_t d3d11WaitedFor_ = 0;
		// (46q) Builds budgeted by GPU time; fixed (47m) at the former settings' defaults.
		static constexpr float kBudgetGpuMs = 1.0f;
		static constexpr std::uint32_t kGroupBuildCap = 3;
		static constexpr float kGroupGraceMs = 2000.0f;
		BudgetSample budget_{};
		double msPerTriEma_ = -1.0;  // GPU ms per triangle built (static + merged-character builds)
		double prepBaseEma_ = -1.0;  // prep GPU ms on submissions without builds
		std::uint64_t frameTrisUsed_ = 0;  // triangles built in the submission being recorded (static then merged)
		/// The static triangle budget of this frame (at most a_default).
		std::uint32_t StaticTriangleBudget(std::uint32_t a_default);
		/// Feeds the cost model with a completed submission's prep GPU ms and its work.
		void LearnBuildCost(float a_prepMs, const Util::FrameTrace::RtPrepWork& a_work);
		/// Releases merged-character BLASes not drawn for longer than the grace period.
		void ReleaseUnseenSkinGroups();
		// (46p) The prep work being recorded (stored into the context with its timestamps); pool block totals at the last store.
		Util::FrameTrace::RtPrepWork recWork_{};
		std::uint64_t workBlocksSeen_ = 0;
		std::uint64_t workReleasedSeen_ = 0;
		std::uint64_t submissions_ = 0;  // (46p) trace submissions recorded (RtPrepWork::submission)
		/// (46p) Copies the skinning counts of the RecordSkinning just run (and uploads since a_uploadsBefore) into recWork_.
		void NoteSkinWork(std::uint64_t a_uploadsBefore);
		bool CheckSharedFormat(DXGI_FORMAT a_format, bool a_d3d11Store, bool a_d3d12Store, const char* a_name, bool a_fatal = true);
		bool CreateSharedTexture(std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, bool a_d3d11Store, bool a_d3d12Store,
			SharedTexture& o_texture, const char* a_name, bool a_fatal = true);
		bool CreatePipeline(std::string& o_reason);
		void WriteDescriptors();
		bool EnsureScratch(std::uint64_t a_bytes);
		/// (46p) Grows the shared scratch to a_bytes, making the new buffer before retiring the old; false (nothing changed, no Fail)
		/// when it cannot be made.
		bool TryGrowScratch(std::uint64_t a_bytes);
		bool EnsureTlas(std::uint32_t a_instances);
		bool EnsureInstanceBuffer(CommandContext& a_context, std::uint32_t a_instances);
		void ProcessCompaction(ID3D12GraphicsCommandList4* a_list, std::uint64_t a_completed, std::uint32_t a_max, std::int64_t a_deadline);
		std::uint32_t BuildQueued(ID3D12GraphicsCommandList4* a_list, std::uint32_t a_budget, std::size_t a_maxBuilds, std::int64_t a_deadline);

		// (46g) GPU pools.
		GpuArena asPool_;           // BLAS results, compacted copies, character BLASes (acceleration-structure state, never transitioned)
		GpuArena uploadPool_;       // geometry uploads (upload heap, mapped), freed behind the submission's fence
		GpuArena skinStaticPool_;   // character rest vertices + indices (copy dest -> non-pixel SRV per block)
		GpuArena skinOutputPool_;   // character skinned vertices (UAV <-> non-pixel SRV per block)
		bool transition_ = false;
		std::uint64_t skinUploadsTotal_ = 0;
		std::vector<std::uint64_t> postbuildOwner_;  // per slot: (handle + 1) of the BLAS that owns it, 0 = none
		std::array<GpuArena*, 4> Pools() { return { &asPool_, &uploadPool_, &skinStaticPool_, &skinOutputPool_ }; }
		std::array<const GpuArena*, 4> Pools() const { return { &asPool_, &uploadPool_, &skinStaticPool_, &skinOutputPool_ }; }
		void InitPools();
		/// Deferred frees, finished pool-thread blocks, growth requests (sync behind loading / black screens), empty
		/// blocks released. Every frame from CollectRetired.
		void PumpPools();
		ComPtr<ID3D12Resource> CreatePoolBuffer(const GpuArena& a_pool, std::uint64_t a_bytes, std::byte** o_mapped);
		/// Records whole-block transitions of every block in a_blocks of a_pool to a_state.
		void TransitionBlocks(ID3D12GraphicsCommandList4* a_list, GpuArena& a_pool, const std::vector<std::uint32_t>& a_blocks, D3D12_RESOURCE_STATES a_state);
		void StopPoolThread();
		void PoolThreadMain();
		struct PoolRequest
		{
			std::uint32_t pool;
			std::uint64_t bytes;
		};
		struct PoolResult
		{
			std::uint32_t pool;
			std::uint64_t bytes;
			ComPtr<ID3D12Resource> resource;
			std::byte* mapped;
		};
		std::thread poolThread_;
		std::mutex poolMutex_;
		std::condition_variable poolCv_;
		std::vector<PoolRequest> poolRequests_;
		std::vector<PoolResult> poolResults_;
		bool poolStop_ = false;
		std::atomic<float> poolWorkerMs_{ 0.0f };
		std::atomic<bool> notZeroed_{ true };  // D3D12_HEAP_FLAG_CREATE_NOT_ZEROED accepted (cleared on its first refusal)
		BlasHandle AllocateHandle();
		void CheckInstance(const D3D12_RAYTRACING_INSTANCE_DESC& a_desc, const Instance& a_instance, const Blas& a_blas, const FrameInput& a_input);

		ComPtr<ID3D11Device5> device11_;
		ComPtr<ID3D11DeviceContext4> context11_;
		ComPtr<ID3D11Fence> fence11_;
		ComPtr<ID3D12Device5> device_;
		ComPtr<ID3D12CommandQueue> queue_;
		std::array<QueueAssignment, static_cast<std::size_t>(QueueStep::Count)> queueAssignment_{};  // (S1.4a C2)
		std::array<bool, static_cast<std::size_t>(QueueStep::Count)> queueAssignmentRefusedLogged_{};
		ComPtr<ID3D12Fence> fence_;
		std::array<CommandContext, kContexts> contexts_;
		std::size_t cursor_ = 0;
		std::uint64_t fenceValue_ = 0;
		std::uint64_t lastSubmitted_ = 0;

		ComPtr<ID3D12RootSignature> rootSignature_;
		ComPtr<ID3D12PipelineState> pipeline_;
		ComPtr<ID3D12PipelineState> alphaPipeline_;  // (45h) TraceShadowsCS with RT_ALPHA
		ComPtr<ID3D12DescriptorHeap> descriptorHeap_;
		UINT descriptorSize_ = 0;

		SharedTexture depthMask_;   // kDepthMaskFormat
		SharedTexture visibility_;  // kVisibilityFormat
		SharedTexture refNormal_;   // (U3-3) kRefNormalFormat: the reference normal for Lighting's terminator term (RefNormalSRV)
		bool refNormalRecorded_ = false;  // (U3-3) the last ExecuteFrame's trace wrote it
		SharedTexture surfId_;            // (F2-D) kSurfIdFormat: the surface identity for the D3D11 no-answer fills (NaSurfIdSRV)
		bool surfIdRecorded_ = false;     // (F2-D) the last ExecuteFrame's trace wrote it
		std::uint32_t textureWidth_ = 0, textureHeight_ = 0;

		ComPtr<ID3D12Resource> tlas_;
		ComPtr<ID3D12Resource> scratch_;
		std::uint64_t tlasBytes_ = 0, scratchBytes_ = 0;
		std::uint32_t tlasCapacity_ = 0;

		ComPtr<ID3D12Resource> postbuild_;           // default heap, UAV
		ComPtr<ID3D12Resource> postbuildReadback_;   // readback heap
		const std::uint64_t* postbuildMapped_ = nullptr;
		std::uint32_t postbuildCursor_ = 0;

		ComPtr<ID3D12QueryHeap> timestampHeap_;
		ComPtr<ID3D12Resource> timestampReadback_;
		std::uint64_t timestampFrequency_ = 0;

		std::vector<Blas> blas_;
		std::vector<BlasHandle> freeHandles_;
		std::deque<BlasHandle> buildQueue_;
		std::vector<Retired> retired_;

		// (45h) Alpha-tested casters.
		std::vector<AlphaTextureEntry> alphaTextures_;
		std::vector<AlphaTexture> freeAlphaTextures_;
		std::unordered_map<const ID3D11Texture2D*, AlphaTexture> alphaTextureIndex_;
		std::deque<AlphaTexture> alphaCopyQueue_;
		std::vector<std::uint32_t> freeAlphaLayers_;
		std::uint32_t nextAlphaLayer_ = 0;  // never used so far
		std::vector<DeferredFree> retiredAlphaLayers_, retiredAlphaUv_;
		// (R7 Q8, spec-r6-r8 3.1) 1024 x 1024 alpha copies of world cut-out textures (BackendAlpha.cpp RecordFineCopy): one shared texture each,
		// read through the bindless table (AlphaTextures, slots 0 - kAlphaTextureSlots); made only while the world rule runs.
		std::deque<AlphaTexture> fineCopyQueue_;
		std::vector<std::uint32_t> freeFineSlots_;
		std::uint32_t nextFineSlot_ = 0;
		std::vector<DeferredFree> retiredFineSlots_;
		std::uint32_t fineLive_ = 0, fineRefused_ = 0;
		std::uint64_t fineBytes_ = 0;
		bool keepAlphaSources_ = false;  // (D9-55) SetAlphaSourcesKept
		bool fineRule_ = false;  // the last ApplyAlphaRules had the world rule: new textures queue their 1024 copy at once
		bool RecordFineCopy(AlphaTextureEntry& a_entry, ID3D11ComputeShader* a_shader);
		void ReleaseFineCopy(AlphaTextureEntry& a_entry);
		std::vector<AlphaInfoGpu> alphaInfos_;
		std::vector<std::uint32_t> freeAlphaInfos_;
		std::uint32_t alphaInfoLive_ = 0;
		std::uint64_t alphaInfoVersion_ = 1;
		ComPtr<ID3D12Resource> alphaUv_;
		std::map<std::uint32_t, std::uint32_t> alphaUvFree_;  // offset -> count (uint2 elements)
		std::uint64_t alphaUvUsed_ = 0;                        // elements allocated (including deferred frees)
		ComPtr<ID3D11Texture2D> alphaLayers11_;
		std::array<ComPtr<ID3D11UnorderedAccessView>, kAlphaLayerMips> alphaLayerUavs_;
		ComPtr<ID3D12Resource> alphaLayers12_;
		ComPtr<ID3D11Buffer> alphaCopyCB_;
		ComPtr<ID3D11SamplerState> alphaCopySampler_;
		DXGI_FORMAT alphaLayerFormat_ = DXGI_FORMAT_UNKNOWN;
		std::uint32_t alphaLayerCount_ = 0;
		bool alphaLayersFailed_ = false;
		std::string alphaFault_;
		AlphaStats alphaStats_{};

		// (45i) Skinned characters.
		ComPtr<ID3D12RootSignature> skinRootSignature_;
		ComPtr<ID3D12PipelineState> skinPipeline_;       // SkinCharactersCS
		// (S1.4a C4) Merged skinning (SkinMergedCS; specs/spec-s14.md §3): one dispatch per frame for the skinning and one for the surface records
		// (more only past 65 535 groups). mergedSkin_ = the Diagnostics switch (Merged Skin Dispatch; default on). (fix SF3) Why it is not running
		// though wanted, each empty when fine: mergedPipelineOff_ its pipelines could not be made (until the next device); mergedSkinOff_ the last
		// skinning frame fell back (set / cleared on every skinning frame); mergedSurfaceOff_ the last surface pass fell back (set / cleared on every
		// surface pass). skinningFrames_ = skinning frames recorded since the device or the last switch change (0 = idle).
		ComPtr<ID3D12RootSignature> skinMergedRootSignature_;
		ComPtr<ID3D12PipelineState> skinMergedPipeline_;
		ComPtr<ID3D12PipelineState> surfaceMergedPipeline_;
		// (54n E) Smooth Coarse Heads: SkinTessCS (edge points) and SkinTessCS TESS_NORMALS on skinMergedRootSignature_ (no new root signature).
		ComPtr<ID3D12PipelineState> skinTessPipeline_;
		ComPtr<ID3D12PipelineState> skinTessNormalsPipeline_;
		static constexpr float kSkinTessMinMedianEdge = 0.45f;  // a head finer than this (High Poly Head: 0.32 u) is not tessellated
		bool mergedSkin_ = true;
		std::string mergedSkinOff_;
		std::string mergedPipelineOff_;
		std::string mergedSurfaceOff_;
		std::uint64_t skinningFrames_ = 0;
		std::uint32_t mergedDispatchesLastFrame_ = 0;
		static constexpr std::uint32_t kSkinMergedBlocks = 32;  // table entries per pool (skinStaticPool_ 512 / 16 MB, skinOutputPool_ 256 / 8 MB)
		static constexpr std::uint32_t kSkinMergedDescriptors = 3 * kSkinMergedBlocks;  // rest SRVs, output SRVs, output UAVs (per range)
		// (S1.4a fix SF1) Two ranges per command context, one per pass that reads them: the skinning (RecordSkinning: PrepareFrame or ExecuteFrame)
		// and the surface records (RecordSkinSurfaces: ExecuteFrame). Each is written once per use of its context, so a range a submitted list may
		// still read (the Early Prep list) is never rewritten (WriteSkinMergedDescriptors).
		enum class SkinMergedRange : std::uint32_t
		{
			Skinning = 0,
			Surface = 1,
			Count = 2
		};
		static constexpr std::uint32_t kSkinMergedMaxGroups = 65535;  // per dispatch (D3D12 X limit)
		bool CreateSkinMergedPipelines();
		/// Writes one of this context's merged-skin descriptor ranges (every live block of both pools; null views elsewhere); false (and o_reason)
		/// when a needed block index is past the table. Returns the range's GPU handle in o_table.
		bool WriteSkinMergedDescriptors(const CommandContext& a_context, SkinMergedRange a_range, D3D12_GPU_DESCRIPTOR_HANDLE& o_table, std::string& o_reason);
		/// Grows a per-context upload table (the bone buffer's rules); false on failure.
		bool EnsureSkinTable(ComPtr<ID3D12Resource>& io_buffer, void*& io_mapped, std::uint64_t& io_capacity, std::uint64_t a_bytes, const wchar_t* a_name);
		// (53v; S1.2 owner unit) The published skinned-normals buffer ("character normals"; layout CharacterNormalsLayout.h and spec-batch53v.md
		// "Scene: skinned normals buffer"): one owner, this struct, and one file, BackendNormals.cpp. Made in a frame only when
		// FrameInput::characterNormals asks (RayTracing::CharacterNormalsWanted). Readers bind the records and the table as two ranges of their
		// descriptor table (kDynPointCharSurf / kDynPointCharTable) and read them through Shaders/CharacterNormals.hlsli. Its counters stay in
		// SkinStats (surface*: the menu and the F7 trace read them there); the per-context table upload buffers stay in CommandContext.
		struct SurfaceJob
		{
			SkinHandle shape = kInvalidSkin;
			std::uint32_t base = 0;  // first record
		};
		struct CharacterNormals
		{
			ComPtr<ID3D12PipelineState> pipeline;  // SkinCharactersCS with SKIN_SURFACE (null: no records)
			ComPtr<ID3D12Resource> records;        // kCharSurfRecordBytes per triangle, rewritten every frame for the merged characters in the TLAS (TLAS order)
			std::uint64_t capacity = 0;            // records (triangles)
			std::vector<SurfaceJob> jobs;          // this frame's record jobs
			std::vector<std::uint32_t> table;      // this frame's table (uint2 entries, CharacterNormalsLayout.h)
			bool wanted = false;                   // this frame asked for them (FrameInput::characterNormals)
			bool cutoutRecords = false;            // (U1-2) and the cut-out shapes' records: only while the receiving surface's entry is asked (NormalsBegin)
			// This frame's build in the TLAS loop (NormalsBegin / NormalsAlphaInstance / NormalsGroup, then NormalsPublish).
			std::uint32_t charBase = 0;            // the first character instance
			std::vector<std::uint32_t> inst;       // uint2 per character instance: (member entry relative to the member list, members)
			std::vector<std::uint32_t> members;    // uint2 per member: (first record, triangles)
			// (U1-1) uint2 per character instance: (version entry relative to the version list, geometries), and the version list (kVersionWords
			// per geometry; CharacterNormalsLayout.h).
			std::vector<std::uint32_t> versionInst;
			std::vector<std::uint32_t> versions;
			float versionBoundMax = 0.0f;  // the largest bound of an older pose published this frame (0: none)
			float versionWeightMax = 0.0f;  // (54r F1) the largest weight term published this frame (decoded)
			std::uint64_t frameRecords = 0;
			NormalsStats stats;  // (S1.2 review) the counters (moved from SkinStats)
		};
		CharacterNormals normals_;
		/// (S1.2 review) The record pipeline (SkinCharactersCS with SKIN_SURFACE), on the skinning root signature in a_desc; called where the
		/// skinning pipeline is made. Not fatal: characters are then traced without their smooth start.
		void NormalsCreatePipeline(D3D12_COMPUTE_PIPELINE_STATE_DESC a_desc);
		/// (S1.2 review) A context's table at shutdown (unmapped; the context is reset after).
		static void NormalsReleaseContext(CommandContext& a_context);
		/// (45i) The skinning passes' barriers (BackendSkin.cpp, BackendNormals.cpp; one copy).
		static D3D12_RESOURCE_BARRIER SkinTransition(ID3D12Resource* a_resource, D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after)
		{
			D3D12_RESOURCE_BARRIER barrier{};
			barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
			barrier.Transition.pResource = a_resource;
			barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
			barrier.Transition.StateBefore = a_before;
			barrier.Transition.StateAfter = a_after;
			return barrier;
		}
		static constexpr std::uint32_t kSkinGroupSize = 64;  // SkinCharactersCS numthreads (the skinning and record passes' dispatch size)
		void NormalsBegin(const FrameInput& a_input, std::uint32_t a_charBase);
		void NormalsAlphaInstance(const SkinVersion& a_version, SkinHandle a_shape);  // (U1-1) + its one geometry's version; (U1-2) + its surface records
		void NormalsGroup(const SkinGroupInstance& a_group, const std::vector<SkinDraw>& a_draws);
		void NormalsVersion(const SkinVersion& a_version, std::uint32_t a_firstRecord = 0);  // (U1-1) one geometry's version entry
		void NormalsPublish(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context);  // (S1.4a C4) + the context (the merged pass's table)
		void NormalsRelease();
		void RecordSkinSurfaces(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context);
		void StageCharSurface(CommandContext& a_context);
		void StageNullCharSurface();
		ComPtr<ID3D12PipelineState> charPipeline_;       // TraceShadowsCS with RT_CHARACTERS
		ComPtr<ID3D12PipelineState> charAlphaPipeline_;  // ... and RT_ALPHA
		ComPtr<ID3D12PipelineState> sunRulesPipeline_[4];  // (D9-56) the RT_NEW_RULES twins: [plain, alpha, characters, characters + alpha]
		std::vector<SkinShape> skins_;
		std::uint64_t cutoutFrame_ = 0;  // (contract S3) counts the frames' TLAS instance lists
		std::vector<SkinHandle> freeSkins_;
		std::deque<SkinHandle> skinUploadQueue_;
		ComPtr<ID3D12Resource> skinScratch_;
		std::uint64_t skinScratchBytes_ = 0;
		std::uint32_t skinLive_ = 0;
		std::string skinFault_;
		SkinStats skinStats_{};
		std::vector<std::uint8_t> skinReady_;  // per draw, this frame
		bool skinRecorded_ = false;            // uploads or builds recorded in this frame's list
		// (46m) Merge Character Parts.
		std::vector<SkinGroup> skinGroups_;
		std::vector<SkinGroupInstance> skinGroupFrame_;  // this frame's merged BLASes for the TLAS (RecordSkinning)
		std::uint64_t skinSerial_ = 0;
		std::vector<std::pair<std::uint32_t, std::uint32_t>> skinGroupDraws_;  // scratch: (group key, draw)
		std::vector<std::uint32_t> skinGroupMembers_;                         // scratch: member draws of every merged BLAS
		std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> skinGroupDescs_;          // scratch: one merged BLAS's geometries
		std::uint64_t pendingWait_ = 0;        // (45l) done value the D3D11 queue still has to wait for (deferred wait)
		// (46m) Split Trace Sync: the sun fence (shared; only the D3D12 queue signals it, between the sun and the point
		// lights), its last value and the value the D3D11 queue may still wait for (0 = none).
		ComPtr<ID3D12Fence> sunFence_;
		ComPtr<ID3D11Fence> sunFence11_;
		std::uint64_t sunFenceValue_ = 0;
		std::uint64_t pendingSunWait_ = 0;
		bool sunFenceFailed_ = false;
		// (47u) The after-ready fence: only the D3D11 queue signals it (increasing), only our queue waits for it (before the RTAO list).
		ComPtr<ID3D12Fence> afterFence_;
		ComPtr<ID3D11Fence> afterFence11_;
		std::uint64_t afterFenceValue_ = 0;
		bool afterFenceFailed_ = false;
		bool EnsureSunFence();
		// (45n) Early Prep: the context PrepareFrame recorded on (reserved: fenceValue UINT64_MAX until the trace
		// or AbandonPrepared gives it its real done value).
		bool prepared_ = false;
		std::size_t preparedContext_ = 0;
		std::uint64_t retireAhead_ = 1;
		// (45n) Release thread.
		std::thread releaseThread_;
		std::mutex releaseMutex_;
		std::condition_variable releaseCv_;
		std::vector<ComPtr<ID3D12Pageable>> releaseQueue_;
		bool releaseStop_ = false;
		std::atomic<float> workerReleaseMs_{ 0.0f };
		std::atomic<std::uint64_t> workerReleased_{ 0 };

		// (46b) Point-light shadows.
		static constexpr DXGI_FORMAT kPointFormat = DXGI_FORMAT_R8G8B8A8_UNORM;  // PLVis / PLIdx (TracePointLightsCS)
		static constexpr std::uint32_t kPointDescriptorBase = kAlphaDescriptorBase + kAlphaTextureSlots;  // depth SRV, sun visibility SRV, PLVis UAV, PLIdx UAV
		static constexpr std::uint32_t kPointDescriptors = 4;
		ComPtr<ID3D12RootSignature> pointRootSignature_;
		ComPtr<ID3D12PipelineState> pointPipeline_;
		ComPtr<ID3D12PipelineState> pointAlphaPipeline_;  // (46c) TracePointLightsCS with RT_ALPHA
		ComPtr<ID3D12PipelineState> pointRulesPipeline_[2];  // (D9-56) the RT_NEW_RULES twins: [plain, alpha]
		// (50i) Capture Shadow Pipeline Frames: the near-skip record (TracePointLightsCS PL_NEARSKIP, same root signature, created on first use),
		// a copy of the ray counter followed by one word per pixel (bound at root u2 for those traces), and its read-back.
		ComPtr<ID3D12PipelineState> pointNearSkipPipeline_, pointNearSkipAlphaPipeline_;
		ComPtr<ID3D12Resource> pointNearSkip_, pointNearSkipReadback_;
		std::uint32_t pointNearSkipWidth_ = 0, pointNearSkipHeight_ = 0, pointNearSkipTag_ = 0;
		bool pointNearSkipRecorded_ = false, pointNearSkipFailed_ = false;
		bool EnsurePointNearSkip(std::uint32_t a_width, std::uint32_t a_height, bool a_alpha);
		// (53z) Ray-tracing occluder diagnostics (RayProbe.h). The debug variants share the sun / point root signatures (their extra views are
		// more ranges in the existing tables: no root-signature DWORD added); made on the first debug frame, a failure only disables the tools.
		ComPtr<ID3D12PipelineState> dbgPointPipeline_, dbgPointAlphaPipeline_;
		ComPtr<ID3D12PipelineState> dbgSunPipeline_, dbgSunAlphaPipeline_, dbgSunCharPipeline_, dbgSunCharAlphaPipeline_;
		bool dbgPipelinesMade_ = false, dbgFailed_ = false;
		SharedTexture dbgPixel_;  // R32G32_UINT (or R32G32B32A32_UINT where the first is not shareable); COMMON between frames
		DXGI_FORMAT dbgPixelFormat_ = DXGI_FORMAT_UNKNOWN;
		bool dbgPixelFour_ = false;  // (S0.4 round 6) SetDebugPixelFourChannel
		std::uint32_t dbgPixelWidth_ = 0, dbgPixelHeight_ = 0;
		ComPtr<ID3D12Resource> dbgProbe_;          // kProbeBytes, UNORDERED_ACCESS between frames
		ComPtr<ID3D12Resource> dbgProbeReadback_;  // the record, then kDbgPixelSlots placed footprints of one texel each
		ComPtr<ID3D12Resource> dbgZero_;           // kProbeBytes of zeros (upload heap): a probe frame starts from a clean record
		std::uint32_t dbgPixelView_ = 0;
		bool dbgFrameNow_ = false, dbgProbeNow_ = false;  // the frame ExecuteFrame records: debug variants / a probe frame (RecordPointTrace reads them)
		std::vector<std::uint32_t> dbgTable_;               // this frame's class table (ExecuteFrame's instance loop)
		bool dbgProbeInFlight_ = false, dbgProbeReady_ = false;
		RayProbe::Capture dbgProbeRecording_, dbgProbeResult_;  // the probe frame in flight (names, flags) / completed
		static constexpr std::uint32_t kDbgPixelSlots = 5, kDbgPixelSlotBytes = 512;  // PLVis, PLIdx, PLWide, PLRem, sun visibility
		static constexpr std::uint32_t kDbgSlotPLVis = 0, kDbgSlotPLIdx = 1, kDbgSlotPLWide = 2, kDbgSlotPLRem = 3, kDbgSlotSun = 4;
		bool EnsureDebugTools(std::uint32_t a_width, std::uint32_t a_height);
		void StageNullDebugTools();
		bool StageDebugTools(CommandContext& a_context, const FrameInput& a_input);
		void RecordProbePixelCopy(ID3D12GraphicsCommandList4* a_list, ID3D12Resource* a_texture, D3D12_RESOURCE_STATES a_state, std::uint32_t a_slot, std::uint32_t a_x,
			std::uint32_t a_y);
		void RecordProbeRecordCopy(ID3D12GraphicsCommandList4* a_list, std::uint32_t a_firstWord, std::uint32_t a_words);
		void RecordDebugPixelBarrier(ID3D12GraphicsCommandList4* a_list, bool a_toUav);
		void CollectDebugProbe(std::size_t a_index);
		bool pointAlphaLastFrame_ = false;
		SharedTexture pointVis_, pointIdx_;
		// (47z) Stable Light Choice When the Camera Moves: last frame's PLIdx, copied in the point list right before the trace (D3D12 only;
		// COMMON between frames). Null = not available (the trace then reads zeros there: no sticky bonus, no harm).
		ComPtr<ID3D12Resource> pointIdxPrev_;
		SharedTexture pointWaterDist_, pointWaterVis_;  // (47i) Point Light Shadows on Water
		std::uint64_t pointWaterBytes_ = 0;
		SharedTexture hairLayer_;  // (53aj) Hair: Own Shadow Rays
		std::uint64_t hairLayerBytes_ = 0;
		ComPtr<ID3D12PipelineState> hairPipeline_;  // (53aj) TraceHairCS (point root signature)
		ComPtr<ID3D12PipelineState> hairRulesPipeline_;  // (A2) TraceHairRulesCS: the new rules' twin (RayOriginTable starts); null = the old kernel
		bool sunTransmitRead_ = false;  // (A2) SunTransmitRead
		// (S3.1a C5) Count Unanswered Lights: the count variants (point: plain, alpha, near-skip, near-skip alpha; reflection Mat: plain, alpha),
		// created on first use (EnsureCountPipelines); the switch, a creation failure and its reason, the last submissions' state.
		ComPtr<ID3D12PipelineState> countPointPipeline_[4], countHairPipeline_, countReflectPipeline_[4];
		bool countWanted_ = false, countCreated_ = false, countFailed_ = false;
		std::string countFailReason_;
		bool countPointLast_ = false, countReflectLast_ = false;
		bool EnsureCountPipelines();
		// (54r F4) THE entry of every diagnostic pipeline state and root signature (the debug tools, the count variants, the near-skip record, the
		// self-test's known-answer trace): made as a task of the one compile queue (psoSubmit), never on the render thread. Until it is in, its
		// caller goes on without it (the production trace runs, the menu says "preparing"). The tools (no psoSubmit) make it at once, as before.
		struct DiagJob
		{
			std::atomic<bool> done{ false };
			ComPtr<ID3D12PipelineState> pso;
			ComPtr<ID3D12RootSignature> root;
			HRESULT hr = E_PENDING;
			double ms = 0.0;
			std::string key;         // the session pipeline cache's key (render thread)
			bool published = false;  // taken over by the render thread (kept, counted)
		};
		enum class DiagReady
		{
			kPending,  // a task of the compile queue
			kReady,
			kFailed    // refused by the driver (kept: not asked again this session), or no root signature
		};
		DiagReady DiagnosticPso(std::shared_ptr<DiagJob>& io_job, ComPtr<ID3D12PipelineState>& io_pso, ID3D12RootSignature* a_root, const void* a_code, std::size_t a_size,
			const char* a_name);
		DiagReady DiagnosticRootSig(std::shared_ptr<DiagJob>& io_job, ComPtr<ID3D12RootSignature>& io_root, ID3DBlob* a_blob, const char* a_name);
		std::shared_ptr<DiagJob> dbgJobs_[6], countJobs_[9], nearSkipJobs_[2], knownAnswerJobs_[2];  // their jobs (null: not asked yet)
		ComPtr<ID3D12RootSignature> knownAnswerRoot_;                                               // (54r F4) the self-test's known-answer trace
		ComPtr<ID3D12PipelineState> knownAnswerPso_;
		bool dbgPreparing_ = false, countPreparing_ = false, nearSkipPreparing_ = false;            // the last request found a job still in the queue
		void ResetDiagnosticJobs();
		bool hairRecorded_ = false;
		// (53ax) Was R32G32_UINT (53aj): not D3D11-shareable (FORMAT_SUPPORT2 lacks SHAREABLE, CreateTexture2D E_INVALIDARG on the RTX 4070 Ti
		// SUPER), so the layer was never created. The same 64 bits as four 16-bit halves: R16G16B16A16_UINT is on D3D11's shareable list
		// (checked on the device: create shared NT, open on D3D12, D3D12 clear -> D3D11 readback). x = .x | .y << 16, y = .z | .w << 16.
		static constexpr DXGI_FORMAT kHairLayerFormat = DXGI_FORMAT_R16G16B16A16_UINT;
		std::string hairLayerFailure_;
		std::uint32_t hairLayerFailW_ = 0, hairLayerFailH_ = 0;
		std::string lastSharedError_;  // (53ax) the last non-fatal shared-texture refusal (CheckSharedFormat / CreateSharedTexture)
		// (48a) Lights per pixel 5 - 6: slots 4 - 5 (u4) and last frame's copy (t9, D3D12 only, COMMON between frames).
		SharedTexture pointWide_;
		ComPtr<ID3D12Resource> pointWidePrev_;
		std::uint64_t pointWideBytes_ = 0;
		// (50l) Stable Light Choice: Same Surface Only: the last traced frame's DepthMask (render area; t11, D3D12 only, COMMON between frames).
		ComPtr<ID3D12Resource> pointDepthPrev_;
		bool pointDepthPrevValid_ = false;
		// (50n) Remainder Ray: the remainder sample (u5; COMMON between frames, shared with D3D11 for the remainder denoiser).
		SharedTexture pointRem_;
		SharedTexture pointBand_;  // (R6) the band weights (u9; COMMON between frames, shared with D3D11 for PointResolveCS)
		// (50b) Blue-Noise Sampling: default-heap buffer (COMMON between frames), its upload buffer until the copy has run.
		ComPtr<ID3D12Resource> pointBlueNoise_, pointBlueNoiseUpload_;
		bool pointBlueNoiseCopyPending_ = false, pointBlueNoiseRetirePending_ = false, pointBlueNoiseFailed_ = false;
		static constexpr DXGI_FORMAT kPointWaterDistFormat = DXGI_FORMAT_R32_FLOAT;
		static constexpr DXGI_FORMAT kWaterSurfaceFormat = DXGI_FORMAT_R32_UINT;        // (R8) asuint of the water's camera distance (InterlockedMin), 0xFFFFFFFF = none
		static constexpr DXGI_FORMAT kWaterOwnFormat = DXGI_FORMAT_R16G16B16A16_UINT;  // (R8) the water's own lights: 7 bits source, 9 bits visibility
		std::uint32_t pointWidth_ = 0, pointHeight_ = 0;
		ComPtr<ID3D12Resource> pointCounter_;          // default heap, UAV: rays traced (monotonic, wraps)
		ComPtr<ID3D12Resource> pointCounterReadback_;  // per context one uint32 copy of it
		const std::uint32_t* pointCounterMapped_ = nullptr;
		std::uint32_t pointCounterLast_ = 0;
		// (46g) Counter words (TracePointLightsCS RayCounter): [0] rays, [1] pixels whose top-K source set changed, from
		// kPointBeamBase per slot: sampled cone pixels traced / blocked of a window beam. The whole block is read back per context.
		// (47w) From kPointCoverageBase per slot: an engine shadow-map light's lit pixels / of which not in the pixel's top K.
		static constexpr std::uint32_t kPointCounterWords = 399, kPointBeamBase = 64, kPointBeamSlots = 64, kPointCoverageBase = 256;
		static constexpr std::uint32_t kReflectReadWords = 15;  // (S3.1a C5) the reflection counter words read back per submission: 0 and 1 - 8; (U1-3) 9 no answer; (U2-3) 10 - 14 the segment's counters
		static constexpr std::uint32_t kPointNoAnswerWord = 384, kHairNoAnswerWord = 385, kHairFilledWord = 386, kHairFallbackWord = 387;  // (U1-3) TracePointLightsCS / TraceHairCS
		static constexpr std::uint32_t kHairLampFallbackWord = 388;  // (U1-3) TraceHairCS: filled skin receivers whose lamp fields stay "none" (fallen back)
		static constexpr std::uint32_t kPointSegWord = 389, kHairSegWord = 394;  // (U2-3) TracePointLightsCS / TraceHairCS: the ray segment's five counters each
		static constexpr std::uint32_t kAOReadWords = 7;  // (U1-3) the RTAO counter words read back per submission: 0 rays, 1 no-answer pixels; (U2-3) 2 - 6 the segment's counters
		static constexpr std::uint32_t kSunReadWords = 8;  // (U1-3) the sun counter (TraceShadowsCS u3): 0 no-answer pixels, 1 filled, 2 fallen back; (U2-3) 3 - 7 the segment's counters
		static_assert(kHairLampFallbackWord < kPointCounterWords);
		static_assert(kHairSegWord + 5 <= kPointCounterWords);
		// (50i) PL_NEARSKIP's per-pixel words start here in its larger copy of the counter (TracePointLightsCS kNearSkipWordBase): the words before it
		// are copied in and back; (U1-3) the no-answer words 384 - 387 stay in the real counter (the PL_NEARSKIP variants do not count them).
		static constexpr std::uint32_t kPointNearSkipBase = 384;
		static_assert(kPointNearSkipBase <= kPointNoAnswerWord);
		static_assert(kPointBeamBase + kPointBeamSlots * 2 <= kPointCoverageBase && kPointCoverageBase + kPointBeamSlots * 2 <= kPointCounterWords);
		static_assert(kPointBeamBase + kPointBeamSlots * 2 <= kPointPairWordBase && kPointPairWordBase + kPointPairs <= kPointCoverageBase);  // (53s)
		static_assert(kPointOpeningWordBase >= 10 && kPointOpeningWordBase + kPointOpeningWords <= kPointBeamBase);  // (53am) words 0 - 7 the counts, 8 / 9 (53aj) TraceHairCS
		std::array<std::uint32_t, kPointCounterWords> pointCounterWords_{};
		std::uint64_t pointCounterLastFrame_ = 0;
		bool pointCounterValid_ = false;
		std::uint64_t pointFrame_ = 0;                 // point-light frames submitted
		std::uint64_t pointBytes_ = 0;
		std::string pointFault_;
		bool CreatePointPipeline();
		void SetPointFault(std::string a_reason);
		bool EnsurePointBuffer(CommandContext& a_context, std::uint32_t a_bytes);
		/// (53h) The reflection lamp list: this context's upload buffer, then its SRV into the staging slot kDynReflectLamps (null when none).
		void StageReflectLamps(CommandContext& a_context, const FrameInput& a_input);
		void StageNullReflectLamps();
		void WritePointDescriptors();
		// (S3.3 C3) A Schedule::TsLayout pair: begin / end in the list that records the work (EndQuery only). (S3.3 review SF1) TsResolve, at the
		// end of a list, resolves the ended pairs of a_mask in one ResolveQueryData per contiguous run (no mid-list resolve) and marks them on
		// the context (CollectTimestamps reads them).
		void TsBegin(ID3D12GraphicsCommandList* a_list, std::size_t a_index, Schedule::TsLayout::Pair a_pair);
		void TsEnd(ID3D12GraphicsCommandList* a_list, std::size_t a_index, Schedule::TsLayout::Pair a_pair);
		void TsResolve(ID3D12GraphicsCommandList* a_list, std::size_t a_index, std::uint32_t a_mask);
		static constexpr std::uint32_t TsBit(Schedule::TsLayout::Pair a_pair) { return 1u << static_cast<std::uint32_t>(a_pair); }
		void CollectScopeTimestamps(std::size_t a_index);
		[[nodiscard]] std::size_t ContextIndex(const CommandContext& a_context) const { return static_cast<std::size_t>(&a_context - contexts_.data()); }
		// (53aj) Hair: Own Shadow Rays: the hair pass in a_list (DepthMask readable; a_pointRoot: the point trace was just recorded in this list, so the
		// point root signature and its roots are set and PLIdx is in UAV state).
		void RecordHairPass(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, const FrameInput& a_input, bool a_pointRoot, bool a_pointFrame,
			bool a_alphaFrame, D3D12_GPU_DESCRIPTOR_HANDLE a_table);
		void RecordPointTrace(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame,
			D3D12_GPU_DESCRIPTOR_HANDLE a_table);

		// (46f) Descriptors that change at run time (texture (re)creation) are written into a CPU-only staging heap and
		// copied into the recording context's own block of the shader-visible heap: a rewrite can never touch a
		// descriptor a submission still in flight reads (each block is only reused once its context completed).
		// Block layout: sun table (depth SRV, visibility UAV), point table (depth SRV, sun visibility SRV, PLVis UAV,
		// PLIdx UAV), RTAO table (depth SRV, AO UAV).
		// (47i) + the point table's water views (water distance SRV, water visibility UAV) after the RTAO table (offsets 6, 7 of the point table).
		// (47n) The 47l RTAO blue noise SRV (slot 11) is gone.
		// (47z) + last frame's PLIdx SRV (point table offset 9, t8).
		static constexpr std::uint32_t kDynSun = 0, kDynPoint = 2, kDynAO = 6, kDynWater = 8, kDynAONormal = 10, kDynPointPrev = 11, kDynPointWide = 12, kDynPointWidePrev = 13,
		                               kDynReflect = 14, kDynAOBent = 20, kDynFog = 21, kDynPointBlueNoise = 29, kDynPointDepthPrev = 30, kDynPointRemainder = 31,
		                               kDynReflectWater = 32, kDynReflectLamps = 33, kDynPointCharSurf = 34, kDynPointCharTable = 35, kDynDbgTable = 36, kDynDbgPixel = 37, kDynDbgProbe = 38, kDynPointHair = 39, kDynFogWater = 40, kDynFogCount = 42, kDynPointBand = 47, kDynWorldSurf = 48, kDynWorldSurfIndex = 49, kDynSunRefNormal = 50, kDynPointRefNormal = 51, kDynTraceShadeNormal = 52,
		                               kDynSunSurfId = 53, kDynPointSurfId = 54,  // (F2-D) the surface identity's UAV in the sun table (u5) and the point table (u11)
		                               kDynamicDescriptors = 55;  // (U3-1 / U3-3) + the trace tables' own view of the shading normal (sun t10, point t17): RTAO's normal prep texture only while ShadeNormalsRead (the switch-off arm of Character Table, contract E2), else null (StageTraceShadeNormal); RTAO keeps kDynAONormal. (U3-3) + the reference normal's UAV in the sun table (u4) and in the point table (u10): the writing pass's, null for the other. (fix54m F4) + the world surface records (raw SRV) and this frame's per-instance index (raw SRV): ranges of the sun table (t8 / t9) and the point table (t15 / t16). (merge refactor-d2) R6 band at slot 47 = point table offset 45 (after R8 fog slots 40-46; R6 had 40 on its own branch). (R6) + the band weights UAV (point table offset 45, u9: New Rules: Light Selection). (R8) + the fog tables' water ranges (table offsets 19 / 20: surface SRV t6, own lights UAV u3), slots 40 / 41 for set 0 and 44 / 45 for set 1, and (R8 telemetry) the counter UAV u4 (table offset 21: slots 42 / 46; 43 unused). (53aj) + the hair layer UAV (point table offset 37, u8: Hair: Own Shadow Rays). (53z) + the debug tools' class table (raw SRV), per-pixel record (UAV) and probe record (raw UAV): ranges of both the sun table (t5 / u1 / u2, offsets 36 - 38) and the point table (t14 / u6 / u7). (53v) + the point trace's character surface records (point table offset 32, t12) and table (offset 33, t13: Smooth-Surface Ray Start). (53h) + the reflection trace's lamp list SRV (reflection table offset 19, t9: Shadows for Off-screen Hits; written per context before the block is published). (53f) + the reflection trace's water height SRV (reflection table offset 18, t8). (50n) + the point trace's remainder-ray UAV (point table offset 29, u5: Remainder Ray). (50l) + the point trace's previous depth SRV (point table offset 28, t11: Stable Light Choice: Same Surface Only). (50d) + the point trace's blue noise raw SRV (point table offset 27, t10; was a root SRV in 50b, over the 64-DWORD limit). (49b) + the fog tables (2 sets x depth SRV t5, sun UAV u0, light vis UAV u1, light id UAV u2). (49a) + the RTAO bent normal UAV (RTAO table offset 14, u2). (48f) + the surface record UAVs u3 / u4 (reflection table offsets 4, 5). (47j) + the RTAO smooth normals SRV (RTAO table offset 4); (48a) + the wide slots UAV / prev SRV (point table offsets 10, 11) and the reflection table (depth SRV t1, output UAV u0, prep SRV t5; (48d) + direction UAV u2)
		static constexpr std::uint32_t kDynamicBase = kPointDescriptorBase + kPointDescriptors;  // after the (unused) 46b point slots
		ComPtr<ID3D12DescriptorHeap> stagingHeap_;
		[[nodiscard]] D3D12_CPU_DESCRIPTOR_HANDLE StagingCpu(std::uint32_t a_slot) const;
		/// Copies the staging descriptors into context a_index's block; returns the block's GPU handle.
		D3D12_GPU_DESCRIPTOR_HANDLE PublishDescriptors(std::size_t a_index);
		[[nodiscard]] static D3D12_GPU_DESCRIPTOR_HANDLE Offset(D3D12_GPU_DESCRIPTOR_HANDLE a_handle, std::uint32_t a_slots, UINT a_size)
		{
			a_handle.ptr += static_cast<UINT64>(a_size) * a_slots;
			return a_handle;
		}

		// (46f) RTAO.
		// TraceAOCS AOOut. (47h) 16-bit float when the GPU shares it (the weight's distance fade had 8-bit steps), else RGBA8
		// (TraceAOCS then dithers the weight: AOIs8Bit).
		static constexpr DXGI_FORMAT kAOFormat16 = DXGI_FORMAT_R16G16B16A16_FLOAT;
		static constexpr DXGI_FORMAT kAOFormat8 = DXGI_FORMAT_R8G8B8A8_UNORM;
		DXGI_FORMAT aoFormat_ = kAOFormat16;
		ComPtr<ID3D12RootSignature> aoRootSignature_;
		ComPtr<ID3D12PipelineState> aoPipeline_;
		ComPtr<ID3D12PipelineState> aoAlphaPipeline_;
		ComPtr<ID3D12PipelineState> aoRulesPipeline_[2];  // (D9-56) the RT_NEW_RULES twins: [plain, alpha]
		SharedTexture aoRaw_;
		SharedTexture aoNormal_;  // (47j) RTAO: Smooth Normals (R32_FLOAT, packed octahedral normal)
		SharedTexture aoBent_;    // (49a) RT Specular Occlusion: TraceAOCS u2 (RGBA8, D3D12 writes, D3D11 reads)
		std::uint32_t aoBentWidth_ = 0, aoBentHeight_ = 0;
		void WriteAOBentDescriptor();
		std::uint32_t aoNormalWidth_ = 0, aoNormalHeight_ = 0;
		void WriteAONormalDescriptor();
		/// (54n D1) This frame's sun or point trace reads the shading normal (RTAO's normal prep texture: the sun pattern word's bit 11 or the point
		/// family header's kFamSoftTerm) and the texture exists. The plugin sets those bits only under the new rules with Soft Terminator on Characters on.
		/// (54p item 5) Also Skin Facing From the Normal Map: sun bit 12, point kFamSkinMap.
		/// (U3-1 / U3-3) Only in the switch-off arm of New Rules: Character Table (contract E2): a pass whose rules word has Ray Start and Character Table
		/// (the segment's arm) reads no shading normal, whatever its bits say (there bit 11 / kFamSoftTerm asks for the reference normal instead).
		[[nodiscard]] bool ShadeNormalsRead(const FrameInput& a_input) const;
		/// (U3-3) This frame's reference normal: which trace pass writes it (RefNormalWriter), from its constants: the segment's arm with Soft Terminator.
		enum class RefNormalWriter : std::uint8_t { kNone, kSun, kPoint };
		[[nodiscard]] RefNormalWriter RefNormalWriterOf(const FrameInput& a_input, bool a_sunDispatch, bool a_pointInTraceList) const;
		/// (contract S) The reference normal's texture follows the frame's request: made when a_wanted names a writer, released when the writer pass runs
		/// (a_writerRuns) without asking. Returns the writer that can write it (kNone: none asked, or no texture).
		[[nodiscard]] RefNormalWriter MatchRefNormal(RefNormalWriter a_wanted, bool a_writerRuns);
		RefNormalWriter refNormalStaged_ = RefNormalWriter::kNone;  // the writer the two staged views name (kNone: both null)
		bool refNormalFailed_ = false;                              // its creation failed at this size: not tried again until the next one
		/// (U3-3) The two views of the reference normal (Backend kDynSunRefNormal / kDynPointRefNormal): the writer's UAV, null for the other pass.
		void StageRefNormal(RefNormalWriter a_writer);
		/// (F2-D) This frame's surface identity writer: the reference normal's rule without its switch (the sun in the segment's arm, else the point
		/// trace there); its two views (kDynSunSurfId / kDynPointSurfId): the writer's UAV, null for the other pass.
		[[nodiscard]] RefNormalWriter SurfIdWriterOf(const FrameInput& a_input, bool a_sunDispatch, bool a_pointInTraceList) const;
		void StageSurfId(RefNormalWriter a_writer);
		/// (U3-1 / U3-3) The sun / point tables' shading-normal view (kDynTraceShadeNormal, t10 / t17): RTAO's normal prep texture when a_read (ShadeNormalsRead:
		/// the switch-off arm of Character Table), else null -- in the segment's arm no trace can read the normal map or last frame's shading normal.
		void StageTraceShadeNormal(bool a_read);
		std::uint32_t aoWidth_ = 0, aoHeight_ = 0;
		ComPtr<ID3D12Resource> aoCounter_;          // default heap, UAV: rays traced (monotonic, wraps)
		ComPtr<ID3D12Resource> aoCounterReadback_;  // per context kAOReadWords uint32 copies of it
		std::uint32_t aoNoAnswerLast_ = 0;  // (U1-3) word 1 at the last read
		std::array<std::uint32_t, 5> aoSegLast_{};  // (U2-3) words 2 - 6 at the last read
		const std::uint32_t* aoCounterMapped_ = nullptr;
		std::uint32_t aoCounterLast_ = 0;
		std::uint64_t aoCounterLastFrame_ = 0;
		bool aoCounterValid_ = false;
		std::uint64_t aoFrame_ = 0;
		// (U1-3) The sun trace's counter (TraceShadowsCS u3, a root UAV: RO_SURFACE_HIT variants count their pixels without an answer, filled,
		// fallen back), monotonic, read back per context as the RTAO counter.
		ComPtr<ID3D12Resource> sunCounter_, sunCounterReadback_;
		const std::uint32_t* sunCounterMapped_ = nullptr;
		std::array<std::uint32_t, kSunReadWords> sunCounterLast_{};
		std::uint64_t sunCounterLastFrame_ = 0, sunCounterFrame_ = 0;
		bool sunCounterValid_ = false;
		[[nodiscard]] bool EnsureSunCounter();
		std::uint64_t aoBytes_ = 0;
		std::string aoFault_;
		// The second fence: only the D3D12 queue signals it (after the RTAO list); the D3D11 queue waits for it right
		// before the AO is used. Never part of the trace's ready / done pair (rt_sync is unchanged).
		ComPtr<ID3D12Fence> aoFence_;
		ComPtr<ID3D11Fence> aoFence11_;
		std::uint64_t aoFenceValue_ = 0;
		std::uint64_t pendingAOWait_ = 0;
		// (48a) RT reflections step 1.
		static constexpr DXGI_FORMAT kReflectFormat = DXGI_FORMAT_R32_UINT;
		ComPtr<ID3D12RootSignature> reflectRootSignature_;
		ComPtr<ID3D12PipelineState> reflectPipeline_;
		ComPtr<ID3D12PipelineState> reflectAlphaPipeline_;
		ComPtr<ID3D12PipelineState> reflectRulesPipeline_[4];  // (R1 / R2) the RT_NEW_RULES twins: [alpha + 2 x material]
		SharedTexture reflectPrep_, reflectOut_;
		SharedTexture reflectDir_;  // (48d) the hit record's second word
		SharedTexture reflectWater_;  // (53f) last frame's water surface world z (D3D11 WaterPrepCS writes, the trace reads t8)
		std::uint32_t reflectWaterWidth_ = 0, reflectWaterHeight_ = 0;
		// (48d) The third fence (shared like the RTAO one: D3D12 signals behind the reflection list, D3D11 waits before the ray march).
		ComPtr<ID3D12Fence> reflectFence_;
		ComPtr<ID3D11Fence> reflectFence11_;
		std::uint64_t reflectFenceValue_ = 0;
		std::uint64_t pendingReflectWait_ = 0;
		bool EnsureReflectFence();
		// (49b) Hitch fix E (49c: part of "Reserve Shaders and Memory Up Front").
		bool alphaPrealloc_ = false;
		// (49c) The alpha texture table, its copy queue and the copy layers' free lists: also used by the loading-screen thread
		// (RecordAlphaCopies there while the main thread captures in "Prepare When Arriving"). Recursive: the guarded functions call each other.
		mutable std::recursive_mutex alphaTexMutex_;
		// (49b) RT fog.
		ComPtr<ID3D12RootSignature> fogRootSignature_;
		ComPtr<ID3D12PipelineState> fogSunPipeline_, fogSunAlphaPipeline_, fogLightPipeline_, fogLightAlphaPipeline_;
		SharedTexture fogSun_[2], fogLightVis_[2], fogLightId_[2];
		// (R8, spec-r6-r8 4.3) Water This Frame: the surface (R32_UINT distance bits, D3D11 writes) and the water's own lights (RGBA16_UINT, D3D12 writes),
		// one set each (the D3D11 water draws read them in the frame they are traced, behind the fog fence). Their PSOs share the fog root signature.
		SharedTexture waterSurface_, waterOwn_;
		// (R8 telemetry) The counters (UAV u4 of the fog table, never cleared) and their read-back (one slot per context, persistently mapped).
		static constexpr std::uint32_t kFogCountWords = 13;  // (U2-3) + words 8 - 12: the ray segment's counters of the fog lamps / water lamps
		ComPtr<ID3D12Resource> fogCounter_, fogCounterReadback_;
		const std::uint32_t* fogCounterMapped_ = nullptr;
		std::array<std::uint32_t, kFogCountWords> fogCounterPrev_{};
		bool fogCounterValid_ = false;
		void CreateFogCounter();
		void ReleaseFogCounter();
		void CollectFogCounts(std::size_t a_index);
		ComPtr<ID3D12PipelineState> fogWaterPipeline_, fogWaterAlphaPipeline_;
		std::uint32_t fogGridX_ = 0, fogGridY_ = 0, fogGridZ_ = 0;
		std::uint64_t fogBytes_ = 0;
		std::string fogFault_;
		ComPtr<ID3D12Fence> fogFence_;
		ComPtr<ID3D11Fence> fogFence11_;
		std::uint64_t fogFenceValue_ = 0;
		std::uint64_t pendingFogWait_ = 0;
		std::uint64_t fogWaited11_ = 0;  // the highest fog fence value the D3D11 queue waited for
		bool CreateFogPipeline();
		void WriteWaterOwnDescriptors();  // (R8) the water ranges of both fog tables (null views without the textures)
		bool EnsureFogFence();
		void WriteFogDescriptors();
		bool RecordFogList(CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame, D3D12_GPU_DESCRIPTOR_HANDLE a_block);
		std::uint32_t reflectWidth_ = 0, reflectHeight_ = 0;
		ComPtr<ID3D12Resource> reflectCounter_;          // default heap, UAV: [0] pixels traced (monotonic, wraps)
		ComPtr<ID3D12Resource> reflectCounterReadback_;  // per context one uint32 copy of it
		const std::uint32_t* reflectCounterMapped_ = nullptr;
		std::uint32_t reflectCounterLast_ = 0;
		std::array<std::uint32_t, kReflectReadWords> reflectCounterWords_{};  // (S3.1a C5) the last read-back's words 0 - 8
		std::uint64_t reflectCounterLastFrame_ = 0;
		bool reflectCounterValid_ = false;
		std::uint64_t reflectFrame_ = 0;
		std::uint64_t reflectBytes_ = 0;
		std::string reflectFault_;
		// (48f) Capture Materials: the RT_MATERIAL variants (same root signature) and the surface record (u3 / u4).
		ComPtr<ID3D12PipelineState> reflectMatPipeline_;
		ComPtr<ID3D12PipelineState> reflectMatAlphaPipeline_;
		SharedTexture reflectSurf0_, reflectSurf1_;
		std::uint64_t reflectSurfBytes_ = 0;
		bool reflectMatLastFrame_ = false;
		void WriteReflectSurfaceDescriptors();
		bool CreateReflectPipeline();
		void WriteReflectDescriptors();
		bool RecordReflectList(CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame, D3D12_GPU_DESCRIPTOR_HANDLE a_table);
		void RecordReflectTrace(ID3D12GraphicsCommandList4* a_list, CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame,
			D3D12_GPU_DESCRIPTOR_HANDLE a_table);
		bool CreateAOPipeline();
		void SetAOFault(std::string a_reason);
		void WriteAODescriptors();
		/// After the trace list was closed: records (and closes) the RTAO list on the same context (allocator). ExecuteFrame
		/// submits it right behind the trace and signals the second fence. False = nothing recorded (failed_ on a D3D12 error).
		bool RecordAOTrace(CommandContext& a_context, std::size_t a_index, const FrameInput& a_input, bool a_alphaFrame, D3D12_GPU_DESCRIPTOR_HANDLE a_table);

		HANDLE fenceEvent_ = nullptr;
		Stats stats_{};
		TlasCheck check_{};
		std::string lastError_;
		std::string adapterDescription_;
		bool ready_ = false;
		bool failed_ = false;

		// (54o) The deferred start-up pipelines. psoRecording_: inside CreatePipeline with deferral (CreatePso queues, PsoPresent says yes).
		// The job vector is sized before the workers start and never resized while they run; each worker writes only the jobs it took
		// (PsoShared::next) and counts PsoShared::remaining down (release); the render thread reads results only after joining every worker.
		struct PsoJob
		{
			D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
			ComPtr<ID3D12RootSignature> root;  // kept alive for the worker
			ComPtr<ID3D12PipelineState>* out = nullptr;
			const char* name = "";
			ComPtr<ID3D12PipelineState> result;
			HRESULT hr = E_PENDING;
			double ms = 0.0;
			double startMs = 0.0, endMs = 0.0;  // from the workers' start
			std::uint32_t worker = 0;
		};
		// What the workers touch lives in one shared block (each worker holds a reference): at process exit the backend can drop it and
		// detach a worker that is still inside the driver without the worker ever touching the destroyed backend.
		struct PsoShared
		{
			std::vector<PsoJob> jobs;  // sized before the workers start; never resized while they run
			ComPtr<ID3D12Device5> device;
			std::atomic<std::size_t> next{ 0 };
			std::size_t production = 0;                // jobs[0, production) are the start-up set
			std::atomic<std::uint32_t> remaining{ 0 };
			std::atomic<bool> cancel{ false };
			std::atomic<std::uint32_t> inFlight{ 0 };  // (54o) compile-queue tasks running now (CancelPsoWork waits for 0)
			std::int64_t startQpc = 0;
		};
		bool psoRecording_ = false;
		bool psoDeferred_ = false;  // jobs queued and running (or done) but not published
		std::vector<PsoJob> psoJobs_;  // the queue while recording; moved into psoShared_ when the workers start
		std::shared_ptr<PsoShared> psoShared_;
#ifndef SKYRIM
		std::vector<std::thread> psoWorkers_;  // (54o) the tools only (the plugin's pipeline states are tasks of the ShaderCache's compile queue)
#endif
		StartTimings startTimings_{};
		std::vector<PsoTiming> psoTimings_;
		bool psoStartupSet_ = false;  // inside CreatePipeline (direct or recording): creations belong to the start-up set
		static inline std::uint32_t psoWorkerOverride_ = 0;

		// (54o-b) The session pipeline cache: every root signature and pipeline state CreateRootSig / CreatePso (and the deferred start's
		// publication) made, kept with the device they belong to across an orderly Shutdown, so a restart in the same session (the fidelity
		// pair's restart, a switch-on after it) takes them instead of compiling them again. Keyed by name + the bytes that define the object
		// (root signature blob; bytecode, root signature, flags); a pipeline the driver refused is kept as its result (it refuses again).
		// Dropped with the device on a failure or a removed device (Shutdown, Fail). Render thread (the mutex: CreatePso on demand elsewhere).
		struct KeptPso
		{
			ComPtr<ID3D12PipelineState> pso;
			HRESULT hr = S_OK;
		};
		mutable std::mutex keptMutex_;
		ComPtr<ID3D12Device5> keptDevice_;
		std::unordered_map<std::string, KeptPso> keptPsos_;
		std::unordered_map<std::string, ComPtr<ID3D12RootSignature>> keptRoots_;
		bool keptStartupSet_ = false;     // every start-up root signature / pipeline state is in the cache (set when a start became ready)
		bool startupUncached_ = false;    // this start made a start-up object the cache could not keep (out of memory)
		std::uint32_t startupKeptHits_ = 0;  // this start: start-up objects taken from the cache
		static std::string PsoKey(const D3D12_COMPUTE_PIPELINE_STATE_DESC& a_desc, const char* a_name);
		static std::string RootKey(ID3DBlob* a_blob, const char* a_name);
		bool TakeKeptPso(const std::string& a_key, ComPtr<ID3D12PipelineState>& o_pso, HRESULT& o_hr);
		void KeepPso(const std::string& a_key, const ComPtr<ID3D12PipelineState>& a_pso, HRESULT a_hr, bool a_startup);
		void MarkStartupSetKept();  // a start became ready: the cache holds its whole start-up set (unless one could not be kept)
		void DropKept(const char* a_why);
		void AdoptKeptDeviceLocked();  // keptMutex_ held
		static bool GameAdapterLuid(ID3D11Device* a_gameDevice, LUID& o_luid);
		// (54o-b) While recording, a queued pipeline counts as present; one the session pipeline cache already knows the driver refused does not
		// (exactly as the direct path, which resets it).
		std::vector<const ComPtr<ID3D12PipelineState>*> recordRefused_;
		[[nodiscard]] bool PsoPresent(const ComPtr<ID3D12PipelineState>& a_pso) const
		{
			return a_pso || (psoRecording_ && std::find(recordRefused_.begin(), recordRefused_.end(), std::addressof(a_pso)) == recordRefused_.end());
		}
		void StartPsoWorkers();
		void StopPsoWorkers();  // cancel and join (render thread; Shutdown)
		void CancelPsoWork();   // (54o) cancel; join the own workers, wait for the compile queue's tasks in flight
#ifndef SKYRIM
		static void PsoWorker(std::shared_ptr<PsoShared> a_shared, std::uint32_t a_index);  // (54o) the tools only
#endif
		static void RunPsoJob(PsoShared& a_shared, std::size_t a_index, std::uint32_t a_worker);
		static void RunQueuedPsoJob(const std::shared_ptr<PsoShared>& a_shared, std::size_t a_index);
		/// (54o) The estimated cold driver compile time per KB of DXIL (the development machine: pointAlpha 0.73 MB in 40.7 s serial).
		static constexpr double kPsoMsPerKb = 55.0;
	};
}
