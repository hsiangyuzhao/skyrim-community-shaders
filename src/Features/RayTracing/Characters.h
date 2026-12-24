#pragma once

#include "Backend.h"
#include "Relevance.h"  // (47u)
#include "SceneTable.h"
#include "ShapeClassify.h"  // (S1.1b)

namespace RayTracingScene
{
	struct SkinnedRef;
}

#include <atomic>
#include <set>

/**
 * @brief (45i, RT characters) Skinned characters for the ray-traced sun shadows.
 *
 * Off (both switches off, the default) nothing here runs and the scene is exactly 45h's.
 *
 * Which actors: every one with a loaded 3D inside the traced area (the captured cells), as far as the skinning memory goes (Backend kSkinBudgetBytes;
 * RayTracingSceneTable::Admit: the player, then those a ray of the frame may meet, then the nearer; who lacks what is named). Their
 * third-person 3D (also for the player in first person: that model is the one the game casts the shadow with). And the world objects with skinned
 * shapes the scene names (Scene::SkinnedRefs): banners, chains, books.
 *
 * Which shapes: what the scene table takes (SceneTable.h Classify), of everything under the actor's 3D; the others have their reason in the roll:
 *  - skinned BSTriShape / BSDynamicTriShape (body, head, clothes, armour): vertices, bone indices
 *    and weights from the skin partition's CPU copy (dismembered partitions left out); a
 *    BSDynamicTriShape (the face) takes its morphed positions once, when captured;
 *  - rigid triangle shapes under the skeleton (weapons, shields, quivers): one "bone", the shape itself.
 * Alpha-tested parts (hair, fur trims) only with Alpha-tested casters on (traced with their
 * cut-out); otherwise they keep their shadow-map shadow. Physics parts -- HDT-SMP / HDT-PE shapes
 * (their 3D carries the HDT extra data) and hair -- only with the Physics parts switch.
 *
 * Bone matrices (bone world * skin-to-bone) are read every frame (SEH-guarded, every bone held by
 * an NiPointer) and the backend skins and refits each shape on the GPU. (54j) The stored bone indices
 * name the skin's bones directly, as the game's vertex shader reads them; a shape whose sample of
 * skinned vertices does not fit the engine's bounds is left out (logged).
 *
 * Lifetime: an actor that leaves (area, unload, new 3D, disabled) is not traced from that frame on. A shape that changes (equip,
 * dismember, new skin) is "retiring": traced once more, at this frame's pose, while its replacement is made. Both are released in
 * EndFrame() after the trace was submitted. Loading screens, interiors and switch changes drop
 * everything; the GPU resources go with the backend's fences (no CPU wait).
 *
 * Caster filter: a shape leaves the sun cascades once its BLAS is built (and, for an alpha part,
 * its texture is ready) unless "Keep Characters in the Shadow Map" is on; a shape that could not
 * be captured keeps its shadow-map shadow.
 *
 * (46m) CPU: the per-actor reads (scene graph, bone matrices) run on up to 1 + RtJobs::WorkerCount() lanes (S1.4a: RtJobs; was kReadLanes = 4) (this thread
 * and a few workers that only read the engine's nodes; joined before anything uses them, at the same point
 * of the frame as before); with the scan cache an actor's 3D is walked in full only when it may have
 * changed, its known shapes are checked every frame. Merged: an actor's opaque shapes are one BLAS
 * (SkinDraw::group = Actor::serial); a shape whose matrices are of another origin is rebased.
 *
 * Main / render thread only (NoteEquip: any thread).
 */
namespace RayTracingSnapshot
{
	struct Context;
}
namespace RayTracingCharacterCore
{
	struct SkinFacts;  // (S1.1a) CharacterCore.h
}

namespace RayTracingCharacters
{
	// (46m) Character Scan Cache: every other actor's 3D is scanned in full every kRescanFrames frames (staggered; the
	// player every frame), and for kEquipScanFrames frames after it equipped / unequipped something.
	inline constexpr std::uint32_t kRescanFrames = 8;
	inline constexpr std::uint32_t kEquipScanFrames = 30;
	// A part refused for want of room is tried again after this many Updates (somebody may have left by then).
	inline constexpr std::uint32_t kRoomWaitFrames = 8;
	// (49m) Refresh Changed Character Shapes: a shape whose vertex sample changed is re-captured at most every kRefreshMinFrames frames, one
	// shape per frame; kContentSamples vertices are sampled per shape on each full scan.
	inline constexpr std::uint32_t kRefreshMinFrames = 64;
	inline constexpr std::uint32_t kContentSamples = 16;
	// (54m) Characters: Sync Faces Every Frame. Faces (BSDynamicTriShape: FaceGen expression / lip-sync morphs) of the characters a ray
	// of the frame may meet are read whole every frame, compared with what the ray tracer holds, and a changed one is
	// uploaded in place that frame (refit with its actor's merged BLAS, as for deforming meshes in production RT). At most this many face
	// vertices per frame, nearest first (a face that waited is moved up): no spike when many NPCs talk; the rest follow next frame.
	inline constexpr std::uint32_t kFaceSyncVertexBudget = 64 * 1024;

	/// (53k) What went into a shape's signature (the refresh log names the part that changed).
	struct SigParts
	{
		std::uintptr_t renderer = 0, skin = 0, partition = 0;
		std::uint32_t vertexCount = 0;
		std::uint64_t partitionMask = 0;
	};

	struct Stats
	{
		std::uint32_t actors = 0;          // tracked now
		std::uint32_t inRange = 0;         // characters loaded in the traced area this frame
		std::uint32_t overBudget = 0;      // of them (and world objects) not wholly in the scene for want of memory (BudgetReport)
		std::uint32_t worldObjects = 0;    // world objects with skinned shapes tracked now (not in actors), and those shapes traced
		std::uint32_t worldTraced = 0;
		std::uint32_t shapes = 0;          // captured shapes now
		std::uint32_t registered = 0;      // ... traced and out of the shadow map
		std::uint32_t skinnedShapes = 0;
		std::uint32_t rigidShapes = 0;
		std::uint32_t physicsShapes = 0;
		std::uint32_t alphaShapes = 0;
		std::uint64_t vertices = 0;        // of the captured shapes
		std::uint32_t retiredShapes = 0;   // total: equip / dismember / unload changes
		std::uint32_t refreshedShapes = 0;  // (49m) total: re-captured because their vertex sample changed (Refresh Changed Character Shapes)
		// (53k) Refreshes by reason, totals and this Update's (F7 rt_ch_refresh_face / body / sig): a face's morphed positions changed, a body
		// part's skin-partition positions changed, a known shape's signature changed (equip, dismember, new skin); of the first two, updated in
		// place (no re-capture) and re-captured with the material / attribute range kept.
		std::uint32_t refreshFace = 0, refreshBody = 0, refreshSig = 0;
		std::uint32_t refreshFaceNow = 0, refreshBodyNow = 0, refreshSigNow = 0;
		std::uint32_t refreshInPlace = 0, refreshKeptMaterial = 0;
		// (54m) Sync Faces Every Frame, this Update (F7 rt_ch_face_*): faces read and compared, of them changed, uploaded (and their vertices),
		// left for next frame by the vertex budget; CPU ms of the reads / compares (summed over the read lanes) and of the uploads (this thread);
		// the frame of the last upload and the total.
		std::uint32_t faceChecked = 0, faceChanged = 0, faceSynced = 0, faceDeferred = 0;
		std::uint32_t faceSyncedVertices = 0;
		// (54r F3) This Update: synced faces whose read failed (no bound: their pixels have no answer), deferred ones given a bound (their read
		// against what the ray tracer holds); morphing shapes outside the sync checked by their content sample (confirmed / changed).
		std::uint32_t faceReadFailed = 0, faceBounded = 0, morphChecked = 0, morphConfirmed = 0;
		float faceReadMs = 0.0f, faceApplyMs = 0.0f;
		std::uint64_t faceLastSyncFrame = 0, faceSyncedTotal = 0;
		// Left to the shadow map (totals since the scene was dropped; each distinct shape once).
		std::uint32_t skipPhysicsOff = 0;  // physics part with the switch off
		std::uint32_t skipHairOff = 0;     // (45j) hair with Hair on Shadow map
		std::uint32_t hairByTint = 0;      // (45j) hair recognised by its material (hair tint), by its name / texture, by HDT data
		std::uint32_t hairByName = 0;
		std::uint32_t hairShapes = 0;      // (45j) hair shapes traced now
		std::uint32_t skipAlphaOff = 0;    // alpha-tested part without Alpha-tested casters
		std::uint32_t skipAlphaFailed = 0; // alpha-tested part whose texture / record failed
		std::uint32_t skipShader = 0;      // decal, effect shader, alpha-blended, no shadow, refraction
		std::uint32_t skipGeometryType = 0;
		std::uint32_t skipNoCpuData = 0;   // no CPU copy of the vertices / indices
		std::uint32_t skipBadData = 0;     // index or bone out of range, unknown vertex layout, limits
		std::uint32_t skipPlacement = 0;   // skinned vertices outside the engine's bounds
		std::uint32_t skipBackend = 0;     // refused by the backend (VRAM budget, size)
		std::uint32_t skipTinyFace = 0;    // (47p) eyes, brows, mouth left out (they cast nothing visible)
		std::uint32_t skipOverlay = 0;     // (53ac) skin overlay / decal layers coincident with an opaque shape of the same actor (not traced)
		// (47q) Other Characters: All Parts Within, this frame: the farther characters, traced with their merged body only.
		std::uint32_t bodyOnlyActors = 0;
		std::uint32_t paletteMode = 0;     // captures whose bone indices were read through the partition's bone list (the rule before 54j)
		std::uint32_t globalMode = 0;      // ... as skin-wide indices (the game's rule)
		std::uint32_t remappedShapes = 0;  // (54j) captured shapes now that the two rules read differently, and how many of them are traced now
		std::uint32_t remappedTraced = 0;
		std::uint32_t dynamicShapes = 0;   // BSDynamicTriShape positions taken at capture
		float lastMs = 0.0f;               // CPU this frame
		float maxMs = 0.0f;
		// (46m) This frame's CPU, step by step (ms; F7 rt_ch_*): the actors to trace; the per-actor reads (scene graph
		// scan or check of the known shapes, bone matrices; on the read lanes); new shapes captured / changed ones retired;
		// still-pose check; caster filter (CollectDraws: LastCollectMs). Counts: bone matrices read, actors whose 3D was scanned in full,
		// lanes the reads ran on (1 = this thread alone).
		float candidatesMs = 0.0f;
		float readsMs = 0.0f;
		float captureMs = 0.0f;
		// (S1.4a C3, fix SF2) capture sub-laps on the spec-s14 §8.2 cut line (definitions: RtLaps.h); read + process + commit = captureMs. Timing only.
		float captureReadMs = 0.0f, captureProcessMs = 0.0f, captureCommitMs = 0.0f;
		float commitMs = 0.0f;
		float filterMs = 0.0f;
		std::uint32_t bonesRead = 0;
		std::uint32_t rescans = 0;
		std::uint32_t lanes = 0;
	};

	class Characters
	{
	public:
		Characters() = default;
		Characters(const Characters&) = delete;
		Characters& operator=(const Characters&) = delete;
		/// Process exit: the game's objects are not released (its memory manager may be gone already).
		~Characters();

		/// a_physics: HDT-SMP / HDT-PE parts (capes, skirts); a_hair (45j): hair, split from the physics
		/// parts; a_alpha: alpha-tested parts with their cut-out (the alpha pipeline exists);
		/// a_firstPersonPlayer (45j): the player is traced in first person too (off: in first person it stays
		/// in the shadow map). A change of the first three drops everything (next Update).
		/// (46m, always since 47m) The per-actor reads run on a few read lanes (joined before anything uses them); an
		/// actor's 3D is scanned in full only when it may have changed (equip, a new actor) and every kRescanFrames
		/// frames, the known shapes are checked every frame; an actor's opaque shapes are one merged BLAS.
		/// (47p) a_dropTiny: tiny face parts (eyes, brows, mouth) are not traced (a change drops everything, like the first three).
		void Configure(bool a_physics, bool a_hair, bool a_alpha, bool a_firstPersonPlayer, bool a_dropTiny);
		/// (47p) Bone matrices within float noise of the ones the traced BLAS holds count as a still pose (no re-skinning).
		void SetBonesTolerant(bool a_on) { bonesTolerant_ = a_on; }
		/// (49m) "Refresh Changed Character Shapes": a sparse vertex sample per skinned / face shape on each full scan; a changed one is re-captured
		/// (kRefreshMinFrames, one shape per frame).
		void SetRefreshShapes(bool a_on) { refreshShapes_ = a_on; }
		/// (53k) "Character Refresh: Update in Place": a content-only refresh re-uploads the rest positions into the shape's own range (backend
		/// UpdateSkinRest; the shape's next draw is skinned, never reused, until that upload was skinned); a real re-capture's retiring shape names
		/// its replacement (SkinDraw::supersededBy). Shapes captured while it is on keep their rest vertices on the CPU (backend keepRest).
		void SetRefreshInPlace(bool a_on) { inPlace_ = a_on; }
		/// (54m) "Characters: Sync Faces Every Frame" (kFaceSyncVertexBudget). Needs Update in Place (the faces' rest copy). Off: 54l (faces follow
		/// the 49m sampled refresh only).
		void SetFaceSync(bool a_on) { faceSync_ = a_on; }
		[[nodiscard]] bool FaceSync() const { return faceSync_; }
		/// (54n E) "Characters: Smooth Coarse Heads in RT (Phong 1->4)": CharacterCore::SkinConfig::tessHeads. A change re-captures every character.
		void SetTessHeads(bool a_on)
		{
			if (a_on != tessHeads_)
				RequestFlush();
			tessHeads_ = a_on;
		}
		[[nodiscard]] bool TessHeads() const { return tessHeads_; }
		/// (54o E2b) "Characters: Face Normals Follow Expressions" (CharacterCore::SkinConfig::faceNormals). A change re-captures every character.
		void SetFaceNormals(bool a_on)
		{
			if (a_on != faceNormals_)
				RequestFlush();
			faceNormals_ = a_on;
		}
		[[nodiscard]] bool FaceNormals() const { return faceNormals_; }
		[[nodiscard]] std::uint64_t Frame() const { return frame_; }
		/// (R2) The character table: hands and held items are drawn in their character's carried group (CharacterCore::kCarriedKey). Every frame's
		/// CollectDraws reads it: no re-capture.
		void SetSplitCarried(bool a_on) { splitCarried_ = a_on; }
		/// (R2) Is the light at a_pos (world) one its carrier (Owners' key) holds: within a_reach of a light below a hand node, the hand being a part of its own.
		[[nodiscard]] bool HoldsLight(std::uint32_t a_key, const double a_pos[3], double a_reach) const;
		/// (R2) The player holds a light (and has a hand part): told by identity.
		[[nodiscard]] bool PlayerHoldsLight() const;
		[[nodiscard]] std::uint32_t PlayerKey() const { return playerKey_; }
		/// (53k) "Keep Materials When Characters Refresh": a content-only re-capture keeps the old shape's material and attribute range.
		void SetKeepMaterials(bool a_on) { keepMaterials_ = a_on; }
		/// (49h) "Hair: Ignore Faint Strands in RT": strict kGreater alpha thresholds and hair cards cut at alpha 0.5. A change re-captures
		/// every character (next Update).
		void SetStrictAlpha(bool a_on)
		{
			if (a_on != strictAlpha_)
				RequestFlush();
			strictAlpha_ = a_on;
		}
		/// (54j) "Character Bones: As the Game Reads Them": CharacterCore::SkinConfig::skinWideBones. A change re-captures every character (next
		/// Update).
		void SetSkinWideBones(bool a_on)
		{
			if (a_on != skinWideBones_)
				RequestFlush();
			skinWideBones_ = a_on;
		}
		/// Other Characters: All Parts Within: NPCs farther than this from the camera (RayTracingSceneTable::BodyOnly) are traced with their merged opaque body
		/// and armour alone, at every frame's pose; their physics parts, hair and cut-outs are Why::FarParts. The player: every part. 0 = no limit.
		void SetBodyOnlyDistance(float a_distance) { bodyOnlyDistance_ = std::isfinite(a_distance) ? std::max(a_distance, 0.0f) : 0.0f; }
		/// Drops everything on the next Update (loading screens, from any thread).
		void RequestFlush() { flushRequested_.store(true); }
		/// (48g) Capture Materials for characters (texcoords per triangle corner + the shape's material). A change re-captures them.
		void SetMaterials(bool a_on)
		{
			if (a_on != materials_) {
				materials_ = a_on;
				RequestFlush();
			}
		}
		/// (46m) An actor equipped / unequipped something (any thread): its 3D is scanned in full for the next frames.
		static void NoteEquip(const void* a_reference);
		/// a_rect: world xy min / max of the traced area (actors outside are not taken).
		/// (46g) a_budgetMs / a_maxCaptures: new shapes read this frame (larger behind loading / black screens).
		/// (46k) a_eye: the point actors are sorted by / chosen within (default the camera; behind a loading screen the camera is
		/// still at the place left, so the loading pump passes the player's position).
		void Update(RayTracingRT::Backend& a_backend, const float a_rect[4], double a_budgetMs = 1.0, std::uint32_t a_maxCaptures = 6,
			const RE::NiPoint3* a_eye = nullptr);
		/// The world objects whose skinned shapes the next Update takes (Scene::SkinnedRefs), the characters the scene met (Scene::LoadedActors) and the scene's switches; a_actors false: these alone (Characters off).
		void SetWorld(std::vector<RayTracingScene::SkinnedRef> a_refs, std::vector<RE::NiPointer<RE::TESObjectREFR>> a_loadedActors, const RayTracingSceneTable::Switches& a_switches, const RayTracingSceneTable::KindSwitches& a_kinds, bool a_actors);
		/// This frame's draws (retiring ones too) and their bone matrices.
		void CollectDraws(std::vector<RayTracingRT::SkinDraw>& o_draws, std::vector<float>& o_bones) const;
		/// (46e) The characters of the last CollectDraws: reference -> key (SkinDraw::owner, 1..), sorted by pointer.
		[[nodiscard]] const std::vector<std::pair<const void*, std::uint32_t>>& Owners() const { return owners_; }
		bool splitCarried_ = false;  // (R2) SetSplitCarried
		struct HeldLight
		{
			std::uint32_t key;
			RE::NiPoint3 position;
		};
		mutable std::vector<std::uint32_t> carriedHands_;  // (R2) the keys with a hand part in their carried group (CollectDraws)
		mutable std::vector<HeldLight> heldLights_;        // (R2) the lights below a hand node, this frame (CollectDraws)
		mutable std::uint32_t playerKey_ = 0;
		/// After this frame's trace was submitted (or skipped): releases the retiring shapes.
		void EndFrame(RayTracingRT::Backend& a_backend);
		void ReleaseAll(RayTracingRT::Backend& a_backend);
		[[nodiscard]] bool Empty() const { return actors_.empty() && retiring_.empty(); }
		[[nodiscard]] const Stats& GetStats() const { return stats_; }
		/// (45l) Bounding spheres of the traced characters, camera-relative xyz + radius (radius 0 = none):
		/// the player, and one sphere around every other actor. For the trace's character-ray culling.
		void GetBounds(const double a_camera[3], float o_player[4], float o_others[4]) const;
		void ResetPeaks() { stats_.maxMs = 0.0f; }
		/// (46m) CPU ms of the last CollectDraws.
		[[nodiscard]] float LastCollectMs() const { return collectMs_; }
		/// (45n) Still poses: a shape whose bone matrices are bit-identical to the ones its traced BLAS was skinned
		/// with (Backend::SkinPoseHeld) keeps that BLAS (no upload, skinning or refit). Count of last frame:
		[[nodiscard]] std::uint32_t StillReusedLastFrame() const { return stillReused_; }
		/// (47u) Skip Updates That Cannot Affect the Image: the early region for the next Update (null = nothing culled). An NPC (never the
		/// player) whose current bounds and the bounds of the pose its BLAS holds stay outside it for kCullAfterFrames Updates keeps its
		/// skinned BLASes (moved with its root) without skinning or refits, and nothing of it is read.
		void SetRelevance(const RayTracingRelevance::Region* a_region) { relevance_ = a_region; }
		/// (47u) Whether a_exact (this frame's rays) reaches an NPC culled by the last Update.
		[[nodiscard]] bool CulledReachable(const RayTracingRelevance::Region& a_exact) const;
		/// (47u) NPCs culled by the last Update.
		[[nodiscard]] std::uint32_t CulledLastUpdate() const { return culledActors_; }
		/// (50p) D2: this Update's / EndFrame's events (an actor cut by the cap within the leave distance, new 3D, a stale skeleton for 2 frames,
		/// shapes replaced and whether the new ones were built when the old ones went), as log text. Render thread.
		std::vector<std::string> TakeEvents()
		{
			std::vector<std::string> events;
			events.swap(events_);
			return events;
		}
		/// Who is not wholly in the ray-traced scene for want of memory, one line each: name and form id, then the parts left out (or that all are).
		[[nodiscard]] std::vector<std::string> BudgetReport() const;
		/// (50p) D1: "name (form id)" of the actor whose merged BLAS key (serial) this is, "" when no tracked / retiring actor has it.
		[[nodiscard]] std::string DescribeSerial(std::uint32_t a_serial) const;
		/// (53p) The per-shape list (Diagnostics > Details > Characters > Per Shape): one line per shape of the tracked actors, traced or not and why.
		[[nodiscard]] std::vector<std::string> ShapeReport(const RayTracingRT::Backend& a_backend) const;
		/// (S1.1b) Diagnostics > Shape Records: the character records held, those whose data class differs from the legacy decision (S11.7), the
		/// capture-time hair twin pairs, (S1.1 review SF7) the shapes the legacy rules left out (no record: hair / physics / cut-outs off, tiny face
		/// parts) and (SF1) the record work. Call CompleteRecords first.
		struct RecordCounts
		{
			std::uint32_t records = 0, disagreements = 0, undetermined = 0, twinPairs = 0, dropped = 0;
			std::uint32_t stale = 0;  // (S1.2 review S6) records whose actor's 3D changed after the capture (not compared)
			RayTracingShapeClass::RecordClock clock;
		};
		[[nodiscard]] RecordCounts RecordSummary() const;
		/// (S1.1 review SF1) Reads the class facts and classifies the records captured since the last call (on demand: the Shape Records
		/// diagnostics, the report, the Per Shape list, a snapshot; never in the capture loop).
		void CompleteRecords();
		/// (S1.1b) Log Shape Class Report: one line per character shape whose data class differs from the legacy decision, with its inputs.
		void LogShapeClassReport() const;
		/// (54b) Scene snapshot: per tracked actor and shape the raw skinning inputs (rest vertex buffer, partitions, bone palettes of the engine,
		/// current and previous; our matrices and origin), skipped shapes with the reason (characters/*); returns the summary.
		json WriteSnapshot(RayTracingSnapshot::Context& a_context) const;

	private:
		std::vector<std::string> events_;      // (50p) D2
		static constexpr std::uint32_t kCullAfterFrames = 8;  // (47u)
		const RayTracingRelevance::Region* relevance_ = nullptr;
		std::uint32_t culledActors_ = 0;
		struct Bone
		{
			RE::NiPointer<RE::NiAVObject> node;
			RE::NiTransform skinToBone;
		};
		struct Shape
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::NiPointer<RE::NiSkinInstance> skin;  // held: its bone list and partitions stay valid
			std::uint64_t signature = 0;
			std::uint64_t content = 0;        // (49m) its vertex sample when captured (0 = none)
			std::uint64_t capturedFrame = 0;  // (49m)
			RayTracingRT::SkinHandle handle = RayTracingRT::kInvalidSkin;
			std::vector<Bone> bones;
			bool alpha = false;
			RayTracingRT::AlphaTexture texture = RayTracingRT::kInvalidAlphaTexture;
			std::uint32_t info = RayTracingRT::kInvalidAlphaInfo;
			std::uint16_t material = RayTracingRT::kNoMaterial;  // (48g) Capture Materials: its diffuse texture (per NPC for faces)
			bool registered = false;
			bool held = false;              // its entry in the roll (RayTracingSceneTable::Roll)
			bool drawable = false;          // in the TLAS (an alpha part only once its texture is ready)
			bool reuse = false;             // this frame: last frame's skinned BLAS (still pose)
			std::uint32_t vertices = 0;
			std::vector<float> matrices;    // last bone matrices (12 floats each), relative to origin
			double origin[3]{};
			// (46m) This frame's read (per-actor reads, possibly on a read lane): the matrices, whether they could be read.
			std::vector<float> fresh;
			bool freshOk = false;
			bool poseUnread = false;  // this frame's bones could not be read: not traced this frame
			bool grouped = false;  // (46m) in its actor's merged BLAS (opaque, Merge Character Parts when captured)
			// (53k) Its signature's parts, its triangle count, its content sample decoded (the refresh log's largest move; face = morphed
			// positions), and the replacement a real re-capture made for it (while retiring: SkinDraw::supersededBy).
			SigParts parts{};
			std::uint32_t triangles = 0;
			std::uint32_t remappedVertices = 0;  // (54j) CharacterCore::SkinOut
			bool hand = false;                   // (R2) CharacterCore::SkinOut
			float samples[kContentSamples * 3]{};
			bool face = false;
			RayTracingRT::SkinHandle replacedBy = RayTracingRT::kInvalidSkin;
			// (S1.1b) Its record: identity, capture facts, the data-driven class and the legacy column. Every consumer reads the legacy column
			// (Hair / Physics / PartClass below); the data class and the twin relation are recorded only.
			RayTracingShapeClass::ShapeRecord record;
			// (S1.1b) Capture-time hair twins: the rest positions the Backend's per-frame rule samples (kHairTwinSamples; cut-outs only).
			float twinSamples[RayTracingRT::kHairTwinSamples * 3]{};
			bool twinSamplesOk = false;
			bool tinyChecked = false;  // (S1.1 review SF1) the capture asked the tiny-face rule (Drop Tiny Face Parts on, not hair)
			// (54m) Sync Faces Every Frame: in the sync this frame (set before the reads), this frame's read differs from what the ray tracer
			// holds, the positions read (scratch; the read lane) and the ones last given to the backend (empty = unknown: the first read syncs),
			// frames a changed face waited for the budget.
			bool faceSync = false;
			bool faceDirty = false;
			std::vector<float> faceRead;
			std::vector<float> faceHeld;
			std::uint32_t faceWait = 0;
			// (U1-1) The deformation version this producer knows (SkinDraw; the Backend stamps it on the skinning that reads these bones):
			// poseFrame: the frame `matrices` were read from the game. morphFrame: the last frame the rest positions the Backend holds were known
			// to be the game's (a synced face: compared every frame; a shape whose changed sample waits for its refresh, a face outside the sync:
			// the last frame they were). poseBound / boundFrame: on a reused frame, how far any vertex of the held pose lies from this frame's
			// read (CharacterCore::PoseDisplacementBound; < 0 unknown) and the frame it was made in. restBox: the rest positions' box.
			std::uint32_t poseFrame = 0, morphFrame = 0, boundFrame = 0;
			float poseBound = -1.0f;
			float restBox[6]{};
			bool restBoxOk = false;
			bool dynamic = false;       // the engine morphs its vertices (a BSDynamicTriShape: FaceGen head parts)
			bool morphPending = false;  // a full scan found its vertex sample changed and the refresh has not been made yet
			bool faceReadOk = false;    // this frame's face read succeeded (faceDirty false then means "equal", not "not read")
			// (54r F3) The morph's bound this frame (mesh units; SkinDraw::morphBound after the bones' scale): how far any vertex of the rest
			// positions the Backend was last given lies from the game's now -- 0 confirmed (morphFrame = this frame), a synced face waiting for
			// the budget: its read against what the ray tracer holds (faceDelta); < 0 unknown (a failed read). Reset every Update.
			float morphDelta = -1.0f;
			float faceDelta = -1.0f;       // (54r F3) this frame's read against faceHeld (the read lane; < 0: not comparable)
			bool faceReadFailed = false;   // (54r F3) a synced face whose read failed this frame (counted by SyncFaces)
			std::uint8_t morphCheck = 0;   // (54r F3) a morphing shape outside the sync: this frame's content sample against the held one (1 equal, 2 changed)
			/// (45j) Hair (legacy HairKind != 0).
			[[nodiscard]] bool Hair() const { return record.legacyHairKind != 0; }
			/// HDT physics part that is not hair (legacy).
			[[nodiscard]] bool Physics() const { return record.legacyPhysics; }
			/// (53z) RayProbe::PartClass (Diagnostics: Shadow Blockers, RT Geometry, the Ray Probe; Per Shape list; kAlphaFlagHair; SkinDraw::partClass).
			[[nodiscard]] std::uint8_t PartClass() const { return record.legacyPartClass; }
			/// (47q) Part of a far character's trace: in the merged BLAS and neither a physics part nor hair.
			[[nodiscard]] bool BodyPart() const { return grouped && !Physics() && !Hair(); }
		};
		struct Found
		{
			RE::BSGeometry* geometry;
			std::uint64_t signature;
			std::uint64_t content = 0;  // (49m) its vertex sample (full scans with Refresh Changed Character Shapes; 0 = not read)
			SigParts parts{};           // (53k)
			float samples[kContentSamples * 3]{};  // (53k) the content sample decoded (valid with content)
			bool face = false;
			RayTracingSceneTable::Why why = RayTracingSceneTable::Why::None;  // the game does not draw it now (else: the table judges it at its capture)
			bool billboard = false;     // RayTracingSceneWalk::Met
		};
		struct Actor
		{
			RE::NiPointer<RE::TESObjectREFR> ref;
			RE::NiPointer<RE::NiAVObject> root;
			bool player = false;
			bool world = false;  // a world object: its skinned shapes alone, no character key, a BLAS per shape
			std::vector<std::unique_ptr<Shape>> shapes;
			std::vector<std::unique_ptr<Shape>> retiringShapes;  // not traced any more, released in EndFrame
			RayTracingSceneTable::Kind kind;  // a world object: its reference's kind (its switch: RayTracingSceneTable::WithKind)
			ankerl::unordered_dense::map<std::uint64_t, RayTracingSceneTable::Why> refused;  // signatures of shapes judged and not taken, and why (counted once)
			ankerl::unordered_dense::map<std::uint64_t, RayTracingSceneTable::Room> sizes;   // what a shape took or needs, by signature (measured)
			std::vector<std::pair<RE::NiPointer<RE::BSGeometry>, RayTracingSceneTable::Why>> left;  // shapes met and not traced: their entries in the roll
			// (46m) Its merged BLAS's key (unique per Actor entry: a new 3D is a new entry), the origin of this frame's bone
			// matrices, full scans until this frame (equip, new), this frame's shapes found (scan or check) and bones read.
			std::uint32_t serial = 0;
			double origin[3]{};
			std::uint64_t scanUntil = 0;
			std::vector<Found> found;
			struct Part
			{
				std::uint64_t signature;
				std::uint32_t vertices;
			};
			std::vector<Part> drawn;  // the shapes the game drew of it at the last full scan (NeedOf)
			std::uint32_t bonesRead = 0;
			bool scanned = false;
			bool readOk = false;  // this frame's reads completed (otherwise its shapes stay as they were)
			bool bodyOnly = false;  // (47q) the NPC rule (with hysteresis)
			bool twinsDirty = false;  // (S1.1b) its shape set changed: the capture-time twin pass runs (AssignTwins)
			// (47u) Skip Updates: frames outside the early region, culled by this Update, and the root's bound sphere (relative to the origin)
			// of the last Update that posed it (the pose its BLASes hold while culled, moved with the origin).
			std::uint32_t outsideFrames = 0;
			bool reachable = true;       // this Update: inside the early region (or there is none)
			bool asleep = false;         // this Update: outside it for kCullAfterFrames, nothing read of it, the pose it holds moved with its root
			std::uint32_t rank = 0;     // its place in this Update's order (RayTracingSceneTable::Admit)
			bool in = false;            // there is room for it
			std::uint64_t roomWait = 0;
			std::uint64_t mergedBytes = 0;  // what its merged BLASes took last (they come back with it)
			std::string missing;          // what of it the budget leaves out, as last logged
			bool culled = false;
			bool skinBoundValid = false;
			double skinBoundOffset[3]{};
			double skinBoundRadius = 0.0;
			std::uint32_t staleFrames = 0;  // (50p) D2: consecutive Updates with a stale skeleton
			float distance = 0.0f;          // (54m) from the eye, this Update (face sync priority)
			double faceReadMs = 0.0;        // (54m) this frame's face reads / compares (its read lane)
		};
		/// (S1.1b) Capture-time hair twins of one actor (spec-s11 section 4): recorded in the shapes' records, not consumed.
		static void AssignTwins(Actor& a_actor);
		/// (50p) D2: "name (form id)" of a tracked actor.
		static std::string ActorName(const RE::TESObjectREFR* a_ref);
		/// (S1.1 snapshot minor 4; debug path) The engine reads behind the data-driven class, exposed for the snapshot writer: the BGSHeadPart type
		/// of a FaceGen shape (-1 = none), the drawn-partition mask, and the biped object a shape hangs under.
		struct SnapshotBiped
		{
			int slot = -1;  // BIPED_OBJECTS index (-1 = under no biped object)
			std::uint32_t itemFormID = 0, addonFormID = 0;
			int itemFormType = -1;
			bool isSkin = false;  // the item is the NPC's or its race's skin
		};
		static int SnapshotHeadPartType(const char* a_name, RE::TESObjectREFR* a_ref);
		/// (S1.1 review) The data rules' lookup: the NPC's head parts, then its race's defaults for its sex.
		static int SnapshotHeadPartTypeData(const char* a_name, RE::TESObjectREFR* a_ref);
		static std::uint64_t SnapshotPartitionMask(RE::NiSkinInstance* a_skin, std::uint32_t a_partitions);
		static SnapshotBiped SnapshotBipedOf(RE::BSGeometry* a_geometry, RE::TESObjectREFR* a_ref);
		static std::uint32_t InstanceMask(const Actor& a_actor)
		{
			return RayTracingSceneTable::MaskOf(a_actor.world ? RayTracingSceneTable::Class::Skin : RayTracingSceneTable::Class::Body, !a_actor.player);
		}
		/// Whether a ray of the frame may meet it: its bounds now and those of the pose it holds against the early region (true without one).
		[[nodiscard]] bool Reachable(const Actor& a_actor) const;
		/// What all its parts take (RayTracingSceneTable::Room): the ones it has, the measured size of the others, an estimate from its vertices for one
		/// not measured yet; and its merged BLASes.
		[[nodiscard]] RayTracingSceneTable::Room NeedOf(const RayTracingRT::Backend& a_backend, const Actor& a_actor) const;
		/// Who is in this frame (RayTracingSceneTable::Admit): order_, Actor::rank / in; the parts of one that is not in any more retire.
		void AdmitActors(const RayTracingRT::Backend& a_backend);
		std::vector<RayTracingSceneTable::Place> places_;
		std::vector<std::uint8_t> admitted_;
		RayTracingSceneTable::Most most_;
		bool roomRefused_ = false;   // this Update a part of a character that is in was refused for want of room, though nobody is leaving
		std::uint32_t roomRefusedRank_ = 0;
		double bytesPerVertex_ = 270.0;  // of the measured shapes (NeedOf's estimate)
		[[nodiscard]] static std::string MissingOf(const Actor& a_actor);
		/// (47u) The world boxes an NPC's BLASes can occupy: its root's bound now and the posed bound moved to its origin (+ kMargin).
		static bool ActorBoxes(const Actor& a_actor, double o_lo[2][3], double o_hi[2][3]);

		void ReleaseShape(RayTracingRT::Backend& a_backend, Shape& a_shape, RayTracingSceneTable::Why a_left = RayTracingSceneTable::Why::None);  // a_left: Roll::Drop's
		void ReleaseActor(RayTracingRT::Backend& a_backend, Actor& a_actor);
		/// The roll's entries of the shapes the last full scan met and that have no Shape: the reason each was refused for, or that it waits for its capture.
		static void HoldLeft(Actor& a_actor);
		static void DropLeft(Actor& a_actor, RayTracingSceneTable::Why a_left = RayTracingSceneTable::Why::None);
		static void Enumerate(Actor& a_actor, std::vector<Found>& o_found, bool a_content);
		/// (53ac) Is found entry a_index a skin overlay layer: alpha-tested, and coincident with an opaque (not alpha-tested) shape of the same actor --
		/// the same skin partition or renderer data with the same vertex count, or the same vertex count with every sampled position equal
		/// (ContentHash samples, within kOverlayEpsilon)? A name alone never qualifies. o_why: the reason (the log and the per-shape list).
		static bool OverlayOf(const std::vector<Found>& a_found, std::size_t a_index, std::string& o_why);
		/// (46m) One actor's reads (any read lane; touches nothing but this actor's entry): its shapes (a full scan, or a
		/// check of the known ones: still attached under the root, not hidden, signature), its known shapes' bone matrices.
		static void ReadActor(Actor& a_actor, bool a_scan, bool a_content);
		/// Reads, checks and hands a shape to the backend; nullptr when it is not taken (o_why; counted).
		/// (53k) a_inherit: a content-only re-capture of this (retiring) shape: its material and attribute range are kept (Keep Materials).
		std::unique_ptr<Shape> Capture(RayTracingRT::Backend& a_backend, Actor& a_actor, const Found& a_found,
			const Shape* a_inherit, RayTracingSceneTable::Why& o_why);
		/// (S1.1a) What Capture reads of a shape for CharacterCore::CaptureSkin (vertex data, partitions, bones, bounds, material); fills
		/// io_shape.skin and io_shape.bones.
		static void ReadSkinFacts(const Actor& a_actor, RE::BSGeometry* a_geometry, RE::BSLightingShaderProperty* a_lighting, RE::NiAlphaProperty* a_alpha, Shape& io_shape,
			RayTracingCharacterCore::SkinFacts& o_facts);
		/// (53k) The refresh log and the 10 s "top churning shapes" summary.
		void NoteRefresh(const Actor& a_actor, const Shape& a_shape, const char* a_reason, float a_move, const char* a_action);
		struct ChurnEntry
		{
			std::string label;
			std::uint32_t face = 0, body = 0, sig = 0;
			float maxMove = 0.0f;
		};
		ankerl::unordered_dense::map<const void*, ChurnEntry> churn_;
		std::int64_t churnWindowStart_ = 0;
		std::uint32_t churnLogged_ = 0;  // refresh lines logged in this window
		bool inPlace_ = true;            // (53k)
		bool faceSync_ = true;           // (54m)
		bool tessHeads_ = false;         // (54n E)
		bool faceNormals_ = true;        // (54o E2b)
		/// (54m) Sync Faces Every Frame: this frame's changed faces uploaded in place, nearest first within kFaceSyncVertexBudget.
		void SyncFaces(RayTracingRT::Backend& a_backend);
		bool keepMaterials_ = true;      // (53k)
		bool skinWideBones_ = true;      // (54j)
		/// This frame's bone matrices; false when a bone could not be read (the last ones are kept).
		static bool ReadBones(const Shape& a_shape, const double a_origin[3], std::vector<float>& o_matrices);

		std::vector<std::unique_ptr<Actor>> actors_;
		static void Untrace(Shape& a_shape, RayTracingSceneTable::Why a_why = RayTracingSceneTable::Why::NotSeen);              // out of the TLAS and of the roll's traced shapes now
		void Retire(std::unique_ptr<Actor> a_actor);
		std::vector<std::unique_ptr<Actor>> retiring_;  // traced this frame, released in EndFrame
		mutable std::vector<std::pair<const void*, std::uint32_t>> owners_;  // (46e) CollectDraws
		mutable float collectMs_ = 0.0f;  // (46m)
		std::atomic<bool> flushRequested_{ false };
		bool physics_ = false;
		bool hair_ = false;               // (45j)
		bool firstPersonPlayer_ = false;  // (45j)
		bool alpha_ = false;
		bool dropTiny_ = false;  // (47p)
		bool bonesTolerant_ = false;  // (47p) "Ray tracing: ignore bone noise"
		bool strictAlpha_ = true;     // (49h)
		bool refreshShapes_ = true;   // (49m)
		std::vector<RayTracingScene::SkinnedRef> world_;
		RayTracingSceneTable::Switches worldSwitches_{};
		RayTracingSceneTable::KindSwitches worldKinds_;
		bool actorsWanted_ = true;
		float bodyOnlyDistance_ = 0.0f;  // (47q) 0 = no limit
		bool materials_ = false;         // (48g)
		std::uint32_t stillReused_ = 0;  // (45n)
		std::uint64_t frame_ = 0;
		std::uint32_t actorSerial_ = 0;
		std::vector<RE::Actor*> candidates_;  // scratch
		std::vector<RE::NiPointer<RE::TESObjectREFR>> loadedActors_;  // SetWorld
		std::vector<std::uint32_t> order_;                            // this Update's order of actors_ (RayTracingSceneTable::Before)
		std::uint32_t loggedPlacement_ = 0;
		std::uint32_t loggedOther_ = 0;
		std::uint32_t recordSerial_ = 0;      // (S1.1b) record ids (capture order)
		RayTracingShapeClass::RecordClock recordClock_;  // (S1.1 review SF1)
		void CompleteRecord(const Actor& a_actor, Shape& a_shape);
		static bool CompleteRecordGuarded(Characters& a_self, const Actor& a_actor, Shape& a_shape);
		std::set<std::string> alphaLogged_;  // (53az) shape names whose alpha / hair-without-alpha reason was logged once
		// (53p) Why a shape was left out (recorded when it was judged: Capture returned nothing, or past the shape cap), per geometry.
		struct ShapeNote
		{
			std::uint32_t formID = 0;
			std::string shape;
			RayTracingSceneTable::Why why = RayTracingSceneTable::Why::None;
			std::string detail;  // an overlay's base part
			// (54k) For the scene snapshot: what the class rules read when the shape was judged.
			bool lighting = false, hasAlphaProperty = false;
			std::uint64_t shaderFlags = 0;
			std::uint16_t alphaFlags = 0;
			std::uint8_t alphaThreshold = 0;
			float materialAlpha = 1.0f;
		};
		ankerl::unordered_dense::map<const void*, ShapeNote> shapeNotes_;
		static constexpr std::size_t kShapeNotesMax = 1024;
		void NoteSkipped(const Actor& a_actor, const RE::BSGeometry* a_geometry, RayTracingSceneTable::Why a_why, const std::string& a_detail = std::string());
		Stats stats_{};
	};
}
