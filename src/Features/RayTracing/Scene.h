#pragma once

#include "ArrivalGate.h"  // when a cell may be captured behind a loading screen
#include "Backend.h"
#include "Relevance.h"  // (47u)
#include "SceneCore.h"  // (S1.1a) the capture computations on plain facts
#include "SceneWalk.h"
#include "ShapeClassify.h"  // (S1.1b) per-shape records
#include "StaticMerge.h"

#include <deque>

/**
 * @brief (45, RT prototype) Scene-graph capture of the loaded exterior cells.
 *
 * Each frame the TES grid is compared with the cells already captured: new cells are captured
 * over the next frames (a time budget per frame, nearest cells first), cells that left the grid
 * are dropped (their BLASes retire once the GPU is done with them). A captured cell is a few
 * BLASes of up to kChunkTriangles each, positions relative to the cell's south-west corner, so a
 * cell needs exactly one TLAS instance per chunk with an identity rotation.
 *
 * What goes in: whatever the scene table takes (SceneTable.h Judge), of every reference of the captured cells -- a cell's own and (45f) the persistent
 * ones standing in its square. A shape that is not traced has its reason in the table's roll (RayTracingSceneTable::TheRoll). (45f) Landscape is not
 * captured (kCaptureLandscape): it only receives.
 *
 * How it goes in: solid shapes of statics, furniture and containers are baked into the cell's chunks where they stand; cut-outs, solids that sway,
 * everything of other references, and statics whose parts move or switch, and for a while statics whose 3D came after their cell's capture (StaticMerge.h), get one BLAS per
 * distinct engine mesh (in its own space, shared by every copy) and one TLAS instance per shape with its world transform of the frame. A switch node's undrawn child
 * is held without an instance. Shapes moved by bones are named to Characters (SkinnedRefs).
 * A reference is taken when the game sets its 3D (NoteLoaded) and when its cell completes, and dropped when it is disabled, gets new 3D or leaves the
 * captured cells. A few references per frame are checked; one the check finds missing is taken and counted (ObjectStats::foundByCheck, 0 expected).
 *
 * A new cell is captured once it has been in the grid for a moment (its 3D streams in first).
 * Cells are re-captured (at most every 1.5 s or so) when the 3D or the enabled state of a baked reference changes, or a part
 * of one that was hidden shows (a few hundred references are re-checked per frame),
 * and everything is dropped when a loading screen opens or the player is in an interior.
 *
 * One stage. What the game draws has exactly one representative in every frame's TLAS: a live cell's chunk, a live cell's instance or an instance of the
 * object's own. A cell being captured anew is no part of the scene until it relieves the live one (next_, Relieve): nothing else sees what it has
 * collected, and whatever arrives, shows or changes meanwhile is served as if there were no such capture, before it (Capture has the order). It takes over
 * in one frame, once everything the live one stands for is ready in it or as an instance of its own; one that cannot is given up (GiveUp). A static's own instance steps back in the frame a live cell
 * has the same shape traced (Settle, ObjectShape::yields), and is released over the next frames.
 *
 * (45e) Nothing leaves the ray-traced scene in the middle of a frame. Cells leaving the grid and objects the game took away are "retiring": they are
 * still traced this frame and only released in EndFrame(), after the trace was submitted. So every caster the shadow map left out at the start of the
 * frame is in that frame's TLAS.
 *
 * Every captured geometry is held by an NiPointer while its cell is captured, so the caster
 * filter (CasterFilter.h) can never match a freed and reused address.
 *
 * Main / render thread only (SE renders on the main thread).
 */
namespace RayTracingSnapshot
{
	struct Context;
}

namespace RayTracingScene
{
	inline constexpr float kCellUnits = 4096.0f;
	/// (45f) Landscape is not an RT occluder (user decision): it stays a shadow receiver and keeps
	/// casting through the shadow map / Terrain Shadows. The capture path stays behind this switch.
	inline constexpr bool kCaptureLandscape = false;
	/// (45h) One alpha-tested mesh's BLAS is capped.
	inline constexpr std::uint32_t kAlphaMaxTriangles = 131072;

	struct SkipCounts
	{
		std::uint32_t actors = 0;          // NPCs and creatures (skinned, not in the prototype)
		std::uint32_t disabled = 0;        // disabled / deleted references or no 3D
		std::uint32_t hidden = 0;          // hidden (itself or a node above it)
		std::uint32_t otherGeometry = 0;   // particles, dynamic / multi-index / sub-index shapes
		std::uint32_t notLighting = 0;     // effect, water, sky shaders
		std::uint32_t alphaTested = 0;     // includes the leaves of trees and plants
		std::uint32_t alphaBlended = 0;
		std::uint32_t decals = 0;
		std::uint32_t skinned = 0;
		std::uint32_t noShadow = 0;        // shape does not cast shadows in the game either
		std::uint32_t noCpuData = 0;       // the engine kept no CPU copy of the vertices
		std::uint32_t badData = 0;         // index out of range, unknown vertex layout
		std::uint32_t billboard = 0;       // (45g) under a camera-facing NiBillboardNode (fire haze planes, glows)
		std::uint32_t refraction = 0;      // (45g) refraction shader (heat haze): invisible distortion
		std::uint32_t cutoutAsOpaque = 0;  // (45g) alpha-tested shapes taken as opaque (CutoutAsOpaque), not a skip
		std::uint32_t physicsParts = 0;    // (45g) statics with instances of their own
		std::uint32_t alphaAnyHit = 0;     // (45h) alpha-tested shapes traced with their cut-out, not a skip
		std::uint32_t alphaUnusable = 0;   // (45h) alpha-tested, but its texture or texcoords cannot be read
		std::uint32_t alphaBlendedTraced = 0;  // (47h) blend-only shapes traced as cut-outs (Cut-outs setting), not a skip
	};

	/// (45h) Alpha-tested casters traced with their cut-out (Alpha-tested casters switch).
	struct AlphaSceneStats
	{
		std::uint32_t captured = 0;       // shapes held now (cells and objects)
		std::uint32_t registered = 0;     // ... in the TLAS and out of the shadow map
		std::uint32_t meshes = 0;         // distinct alpha meshes (one non-opaque BLAS each)
		std::uint64_t meshTriangles = 0;
		std::uint32_t failedMesh = 0;     // mesh unreadable, too big or no texcoords (total)
		std::uint32_t failedTexture = 0;  // texture could not be registered (total)
		std::uint32_t failedRecord = 0;   // texcoord buffer / record table full (total)
	};

	/// (47l) Foliage sway: tree-animated shapes traced with their wind. (47n) A wind BLAS per swaying shape (instance) within reach,
	/// over a wind source per engine mesh (rest vertices / indices shared).
	struct WindSceneStats
	{
		std::uint32_t candidates = 0;   // tree-animated shapes with colours and normals in the scene (cells and objects)
		std::uint32_t inRadius = 0;     // ... within the sway radius (they get or keep a wind BLAS)
		std::uint32_t swaying = 0;      // ... traced with their wind BLAS this frame
		std::uint32_t waiting = 0;      // ... in reach, wind BLAS not built yet (or the per-frame cap)
		std::uint32_t still = 0;        // ... that never sway (no vertex alpha, refused)
		std::uint32_t sources = 0;      // wind sources (engine meshes)
		std::uint32_t instances = 0;    // wind BLASes (one per swaying shape)
		std::uint32_t newInstances = 0; // made this frame
		std::uint32_t newSources = 0;   // made this frame (mesh read + copy)
		std::uint32_t released = 0;     // released this frame (left the radius)
		std::uint32_t poses = 0;        // poses set this frame (Early Prep / the trace frame)
		std::uint32_t poseFaults = 0;   // ... refused (node unreadable: the last pose kept)
		float radius = 0.0f;            // this frame's sway radius (units)
	};

	/// (45j) Foliage mode and per-kind configuration: SceneCore.h (S1.1a: shared with tools\screplay with the settings mapping).
	using FoliageMode = RayTracingSceneCore::FoliageMode;
	using SceneConfig = RayTracingSceneCore::SceneConfig;

	/// (45j) CPU of the scene's per-frame work (ms), for the page and the F7 trace.
	struct FrameTimes
	{
		float update = 0.0f;        // whole Update
		float gridDiff = 0.0f;      // grid diff, re-validation of captured references, new cells
		float gather = 0.0f;        // cell capture (budgeted)
		// (S1.4a C3, fix SF2) gather sub-laps on the spec-s14 §8.1 cut line (definitions: RtLaps.h); read + process + commit = gather. Timing only.
		float gatherRead = 0.0f, gatherProcess = 0.0f, gatherCommit = 0.0f;
		float registration = 0.0f;  // caster filter registration of built cells / shapes
		float drawn = 0.0f;         // ... and in `objects`: asking whether the game draws each captured shape (SceneWalk.h AskDrawn)
		float objects = 0.0f;       // object validation + scan (doors, items, trees)
		float objectCapture = 0.0f; // ... of which new objects captured
		float instances = 0.0f;     // CollectInstances
		float missed = 0.0f;        // DescribeMissedCasters
		float endFrame = 0.0f;      // EndFrame (retiring captures released)
		float release = 0.0f;       // engine references dropped (deferred, bounded)
		std::uint32_t recaptures = 0;      // cell recaptures started this frame
		std::uint32_t objectsCaptured = 0; // object references captured this frame
		std::uint32_t missedJudged = 0;    // missed casters examined this frame
		std::uint32_t releasePending = 0;  // engine references still waiting to be dropped
	};

	/// (45g) Why a missed caster (a shape drawn into the sun cascades inside the traced area but
	/// absent from the scene) is missing; counted once per distinct shape after it was judged final.
	enum class MissReason : std::uint8_t
	{
		NeverCaptured,        // its reference was never captured (not in its cell's reference list when captured)
		ShapeSkipped,         // its reference was captured, this shape was not (hidden then, no CPU copy, placement, ...)
		RootMismatch,         // captured with older 3D (a recapture is requested)
		PersistentUnmatched,  // a persistent reference whose square has no captured cell
		AlphaTested,
		Decal,
		Skinned,
		NotLighting,
		Billboard,
		Character,
		NoOwner,              // not part of a placed reference
		NoAnswer,             // the game draws it and the roll has no answer (RayTracingSceneTable::VerdictOf): expected 0
		ByChoice,             // (45j) its kind is left to the shadow map (Ray Tracing > Advanced)
		Other,                // other shape rules (no shadow flag, geometry type, LOD flag, refraction, ...)
		Count
	};
	inline constexpr const char* kMissReasonNames[] = { "never captured", "captured but shape skipped", "3D root mismatch",
		"persistent, no captured square", "alpha-tested", "decal", "skinned", "not Lighting shader", "billboard", "character",
		"no owning reference", "NO ANSWER", "left to the shadow map (Objects in Ray Tracing)", "other shape rule" };
	static_assert(std::size(kMissReasonNames) == static_cast<std::size_t>(MissReason::Count));
	MissReason BucketOf(RayTracingSceneTable::Class a_class);

	/// A reference with shapes its bones move (banners, chains, books), and its 3D: skinned by RayTracingCharacters::Characters.
	struct SkinnedRef
	{
		RE::NiPointer<RE::TESObjectREFR> ref;
		RE::NiPointer<RE::NiAVObject> root;
		RayTracingSceneTable::Kind kind;  // its owner's switch applies to its skinned shapes too (RayTracingSceneTable::Judge)
	};

	/// (45e) Objects with their own TLAS instances, moved every frame.
	enum class ObjectKind : std::uint8_t
	{
		Movable,  // doors, activators, movable statics, lights
		Item,     // loose items
		Tree      // trees and plants: opaque (non alpha-tested) parts only
	};

	struct ObjectStats
	{
		std::uint32_t refs[3]{};            // captured references per ObjectKind (total since the last reset)
		std::uint32_t captured = 0;         // references captured now
		std::uint32_t shapes = 0;           // shapes captured (total since the last reset)
		std::uint32_t registeredShapes = 0; // shapes now in the TLAS and out of the shadow map
		std::uint32_t meshes = 0;           // distinct meshes (one BLAS each, shared by every copy)
		std::uint64_t meshTriangles = 0;
		std::uint32_t overBudget = 0;       // new meshes not captured (VRAM budget)
		std::uint32_t foundByCheck = 0;     // references the check found missing (no load event took them; 0 expected)
	};

	struct Stats
	{
		std::uint32_t cellsTracked = 0;
		std::uint32_t cellsComplete = 0;
		std::uint32_t cellsGathering = 0;
		std::uint32_t recaptures = 0;       // cells captured again after a change (total)
		std::uint32_t shapes = 0;           // captured shapes in tracked cells
		std::uint32_t landQuads = 0;
		std::uint64_t triangles = 0;        // captured triangles in tracked cells
		float lastGatherMs = 0.0f;          // CPU, this frame
		float maxGatherMs = 0.0f;           // CPU, worst frame since the last reset of the stats
		float lastCellMs = 0.0f;            // CPU, the whole capture of the last finished cell
		SkipCounts skipped{};
		// (45e) Placement check of captured shapes against the engine's own world bound.
		std::uint32_t placementChecked = 0;
		std::uint32_t placementFixed = 0;     // fitted only with the other position format (half / float)
		std::uint32_t placementRejected = 0;  // fitted with neither: left out
		std::uint32_t placementUnchecked = 0; // no usable world bound
		std::uint32_t placementLogged = 0;
		ObjectStats objects{};
		// (45f) References of the captured cells' squares that live in the worldspace's persistent cell.
		std::uint32_t persistentRefs = 0;     // found while capturing cells (total since the last reset)
		std::uint32_t persistentObjects = 0;  // taken with instances of their own
		// (45f) Missed casters described in the log (CasterFilter self-check).
		std::uint32_t missedDescribed = 0;   // lines written to the log this session
		std::uint32_t missedCapturable = 0;  // the shape itself is fine: its reference was not captured
		std::uint32_t missedRejected = 0;    // the shape was rejected (reason in the log)
		// (45g) Judged misses in the current area (distinct shapes; reset with the scene), by reason.
		std::uint32_t missedConfirmed = 0;
		std::uint32_t missedByReason[static_cast<int>(MissReason::Count)]{};
		std::uint32_t missedPending = 0;           // re-armed: cell still capturing, BLAS building, ... (total)
		AlphaSceneStats alpha{};                   // (45h)
		// (48a) Terrain for RT reflections only (SetTerrain): one BLAS per captured exterior cell (its 4 quadrants), instance mask
		// RayTracingSceneTable::Mask::kReflectionOnly (only reflection rays include it); never registered in the caster filter.
		std::uint32_t terrainCells = 0;            // cells with a terrain BLAS (built or building)
		std::uint32_t terrainBuilt = 0;            // ... of which built
		std::uint64_t terrainTriangles = 0;
		std::uint64_t terrainBytes = 0;            // the built ones' BLAS memory
		std::uint32_t terrainQuadsCpu = 0;         // quadrants read from the engine's CPU vertex copy (total since the scene was reset)
		std::uint32_t terrainQuadsHeights = 0;     // ... rebuilt from LoadedLandData::heights (no CPU copy)
		std::uint32_t terrainQuadsFailed = 0;      // ... left out: a check failed (TerrainQuadSource; logged)
		float terrainMs = 0.0f;                    // CPU of this frame's terrain capture
		// (46c) The captured interior cell (Ray Tracing's point lights indoors).
		bool interior = false;                     // an interior cell is captured / being captured
		std::uint32_t interiorShapes = 0;          // its shapes (statics, furniture, alpha-tested) captured so far
		std::uint64_t interiorTriangles = 0;
		std::uint32_t windowMasks = 0;             // Window Shadows Ultimate mask shapes traced with their cut-out (total)
		float interiorGatherMs = 0.0f;             // CPU of its capture in total
		float interiorBounds[6]{};                 // world min xyz, max xyz of what was captured
		// Statics (StaticMerge.h): in the cells' chunks (references), with instances of their own, of those waiting to go into the chunks; captures for
		// their sake and captures anew given up (both since the player came to this place: ReleaseAll); cells that stay mostly apart, and cells whose chunks are empty although they have statics.
		std::uint32_t staticsBaked = 0, staticsApart = 0, staticsWaiting = 0;
		std::uint32_t staticsStaying = 0;  // ... of those apart, late ones that are too few for a merge, or past the last merge of their cell
		std::uint32_t staticsForGood = 0;  // ... and those that come and go or whose parts move
		std::uint32_t anewGivenUp = 0;     // for want of memory, or because they could not take over in time; tried again later
		std::uint32_t staticMerges = 0;
		std::uint32_t cellsApart = 0, cellsEmpty = 0;
		// (46k) Cells of the grid (or the interior) not in the scene yet (held back by the loading-screen gate, the place being
		// left, or just appeared), and grid cells that exist but are not attached yet. The hand-off waits for both to be 0.
		std::uint32_t cellsUntracked = 0;
		std::uint32_t cellsNotAttached = 0;
	};

	/// (46k) The loading-screen gate (cells captured behind the loading screen): counters since the loading screen opened.
	struct LoadGateStats
	{
		std::uint32_t noted = 0;          // TESCellFullyLoadedEvent cells handed to the scene
		std::uint32_t captured = 0;       // cells whose capture started behind the loading screen
		std::uint32_t byEvent = 0;        // ... of which because their fully-loaded event came
		std::uint32_t waiting = 0;        // this frame: cells held back (no event yet, the player not moved yet)
		std::uint32_t unsettled = 0;      // this frame: cells held back because their references' 3D was not in place yet
		std::uint32_t unsettledTotal = 0; // checks that found a cell's 3D not in place (since the loading screen opened)
	};

	class Scene
	{
	public:
		Scene() = default;
		Scene(const Scene&) = delete;
		Scene& operator=(const Scene&) = delete;
		/// Process exit: the game's objects are not released (its memory manager may be gone already).
		~Scene()
		{
			new std::vector<std::unique_ptr<Cell>>(std::move(next_));
			new std::vector<std::unique_ptr<ObjectRef>>(std::move(leaving_));
			new std::vector<std::unique_ptr<Cell>>(std::move(cells_));
			new std::vector<std::unique_ptr<Cell>>(std::move(retiring_));
			new std::vector<std::unique_ptr<ObjectRef>>(std::move(objects_));
			new std::vector<std::unique_ptr<ObjectRef>>(std::move(retiringObjects_));
			new std::vector<RE::NiPointer<RE::TESObjectREFR>>(std::move(checkList_));
			new std::deque<RE::NiPointer<RE::TESObjectREFR>>(std::move(loaded_));
			new std::deque<std::pair<std::uint32_t, RE::NiPointer<RE::BSGeometry>>>(std::move(missAgain_));
			new std::deque<RE::NiPointer<RE::TESObjectREFR>>(std::move(cellRefs_));
			new ankerl::unordered_dense::map<const RE::TESObjectREFR*, RE::NiPointer<RE::TESObjectREFR>>(std::move(actorRefs_));
			new std::vector<RE::NiPointer<RE::BSGeometry>>(std::move(geometryGrave_));
			new std::vector<RE::NiPointer<RE::TESObjectREFR>>(std::move(refGrave_));
			new PersistentIndex(std::move(persistent_));
		}

		/// Drops everything (BLASes are retired through the backend, filter entries removed).
		void ReleaseAll(RayTracingRT::Backend& a_backend);
		/// Asks the next Update to drop everything (loading screens, from the UI thread too).
		void RequestFlush() { flushRequested_.store(true); }

		/// Per frame: grid diff, re-validation, a_budgetMs of capture, BLAS creation, filter registration.
		/// a_memoryUsed: the share of the acceleration structures' memory budget in use (past 1 the caller gives no a_budgetMs: nothing new is captured).
		void Update(RayTracingRT::Backend& a_backend, float a_budgetMs, std::uint32_t a_frame, float a_memoryUsed);

		/// TLAS instances of every chunk (the backend skips the ones not built yet). a_expected
		/// (45f): also fill each instance's box of the engine's live bounds for the self-check.
		void CollectInstances(std::vector<RayTracingRT::Instance>& o_instances, bool a_expected) const;

		/// (45f) Logs why big casters the shadow map drew inside the traced area are not in the
		/// scene (CasterFilter::TakeMissed). (45g) Misses whose cell is still being captured or whose
		/// BLAS is being built are re-armed instead of counted; judged ones are counted per
		/// MissReason and each distinct reference + shape is logged once (rate-limited, capped).
		void DescribeMissedCasters();

		/// After this frame's trace was submitted (or skipped): releases the retiring captures.
		void EndFrame(RayTracingRT::Backend& a_backend);
		/// (45j) Drops a bounded number of held engine objects (also while Ray Tracing is off or failed).
		void Housekeeping() { DrainGraves(0.3); }

		/// World-space xy rect of the captured cells (min x, min y, max x, max y); false when none.
		/// a_includeRetiring: also the cells still traced this frame but released at its end.
		bool GetLoadedRect(float o_rect[4], bool a_includeRetiring) const;
		/// (47j) GetLoadedRect when an interior cell is in the scene; false otherwise (exterior, the frame of a switch). Early RT Prep Indoors.
		bool GetInteriorRect(float o_rect[4]) const;
		/// True once at least one cell is captured with all its BLASes built.
		[[nodiscard]] bool HasCoverage() const { return cellsReady_ > 0; }

		/// (46g) Hand-off hold (cell transitions): while held, a cell / object / cut-out whose BLAS is ready is neither
		/// traced nor taken out of the cascades -- it waits for HandOff(), which switches every ready item at once (one
		/// global switch per transition instead of objects popping from the shadow map to RT one by one). Off: an item
		/// is handed off as soon as it is ready (a whole cell at once), as while walking outdoors.
		void SetHold(bool a_hold) { hold_ = a_hold; }
		/// RayTracingSceneTable's answer for a shape of a placed object (SceneTable.h Judge): the facts read here, the cut-out ones only when a rule asks.
		static RayTracingSceneTable::Answer Judge(RE::BSGeometry* a_geometry, const RayTracingSceneTable::Kind& a_owner, const RayTracingSceneTable::State& a_on);
		/// The scene's part of the state the table reads. a_cutouts false: no shape traced as a cut-out.
		[[nodiscard]] RayTracingSceneTable::State TableState(bool a_cutouts = true) const
		{
			RayTracingSceneTable::State on;
			on.buildings = config_.buildings;
			on.objects = config_.objects;
			on.trees = config_.trees;
			on.foliage = a_cutouts && config_.foliage != FoliageMode::ShadowMap;
			on.foliageBoth = on.foliage && config_.foliage == FoliageMode::Both;
			on.cutouts = a_cutouts && config_.cutouts;
			on.windowMasks = a_cutouts && config_.windowMasks && gatherInterior_;
			on.edgesAsSolid = config_.cutoutAsOpaque;
			return on;
		}
		/// The characters met in the captured cells whose 3D is loaded (the dead and the low-process ones too).
		[[nodiscard]] std::vector<RE::NiPointer<RE::TESObjectREFR>> LoadedActors() const;
		/// The references of the captured cells with skinned shapes, as they are now.
		[[nodiscard]] std::vector<SkinnedRef> SkinnedRefs() const;
		/// Any thread: the game set this reference's 3D (Hooks: TESObjectREFR's one setter).
		static void NoteLoaded(RE::TESObjectREFR* a_ref);
		/// (49c) Every reference of the complete cells has been taken (the hand-off waits for it), and how many wait.
		[[nodiscard]] bool RefsTaken() const { return stats_.cellsComplete > 0 && cellRefs_.empty() && loaded_.empty(); }
		[[nodiscard]] std::size_t RefsWaiting() const { return cellRefs_.size() + loaded_.size(); }
		[[nodiscard]] bool Held() const { return hold_; }
		struct HandOffCounts
		{
			std::uint32_t shown = 0;    // items switched now
			std::uint32_t pending = 0;  // captured items not ready yet (BLAS / texture), or cells still being captured
		};
		/// Every ready item is handed off now (registered with the caster filter on the next Update).
		HandOffCounts HandOff(const RayTracingRT::Backend& a_backend);
		/// Items held back now: ready ones and not ready ones.
		[[nodiscard]] HandOffCounts HeldCounts(const RayTracingRT::Backend& a_backend) const;
		/// (46g) Cell transitions: on the next flush the cells attached then (the place being left) are remembered and
		/// not captured again while a_on (behind the loading screen the old grid is still attached); new cells settle
		/// faster. Off forgets them.
		void SetTransition(bool a_on)
		{
			transition_ = a_on;
			if (!a_on) {
				departing_.clear();
				departingPending_ = false;  // (46i) nor taken on a later flush (a switch-off inside a transition)
			}
		}
		[[nodiscard]] std::uint32_t DepartingSkipped() const { return departingSkipped_; }
		/// (46k) A flush was asked for and the next Update has not done it yet (the stats are still the old place's).
		[[nodiscard]] bool FlushPending() const { return flushRequested_.load(); }

		/// Loading-screen gate. While a transition is on (SetTransition) and a_gate: a new cell is captured only once the player is there
		/// (ArrivalGate.h CellMayBeCaptured), and only when its references' 3D sits where the references stand (sampled).
		void SetLoadGate(bool a_gate, RayTracingArrival::Place a_place)
		{
			loadGate_ = a_gate;
			place_ = a_place;
		}
		/// The triangles of the largest captured cell: what one of them captured anew needs a second time until it takes over.
		[[nodiscard]] std::uint64_t LargestCellTriangles() const
		{
			std::uint64_t most = 0;
			for (const auto& cell : cells_)
				most = std::max<std::uint64_t>(most, cell->triangles);
			return most;
		}
		void NoteFullyLoaded(const RE::TESObjectCELL* a_cell)
		{
			if (a_cell && std::find(fullyLoaded_.begin(), fullyLoaded_.end(), a_cell) == fullyLoaded_.end()) {
				fullyLoaded_.push_back(a_cell);
				++gateStats_.noted;
			}
		}
		/// A new transition: no cell is known as fully loaded, the counters start from zero.
		void ClearLoadGate()
		{
			fullyLoaded_.clear();
			gateSeen_.clear();
			gateStats_ = {};
		}
		[[nodiscard]] const LoadGateStats& GetLoadGateStats() const { return gateStats_; }
		/// (46k) The point (world xy) lies inside a captured cell's square (exteriors) / the captured interior's box.
		[[nodiscard]] bool Covers(float a_x, float a_y) const;
		/// (46n) Cell chunks (BLAS) of the captured scene: one-sided / two-sided (they are never mixed); a_interiorOnly: interior captures only.
		void CountChunkSides(std::uint32_t& o_oneSided, std::uint32_t& o_twoSided, bool a_interiorOnly) const
		{
			o_oneSided = o_twoSided = 0;
			for (const auto& cell : cells_) {
				if (a_interiorOnly && !cell->interior)
					continue;
				for (const auto twoSided : cell->chunkTwoSided)
					++(twoSided ? o_twoSided : o_oneSided);
			}
		}

		/// (47q) Statistic only (no re-chunking): the captured cells (exterior), their chunk BLASes per cell on average, and how much the
		/// chunks of a cell overlap: the summed volume of every pair's box intersection over the summed box volumes (0 = disjoint; the
		/// boxes are the BLASes' local vertex boxes, all in their cell's frame).
		void ChunkOverlapStats(const RayTracingRT::Backend& a_backend, std::uint32_t& o_cells, float& o_chunksPerCell, float& o_overlap) const;

		/// (46c) Interiors: whether the player's interior cell may be captured (Ray Tracing's point lights indoors).
		/// Off: Update drops an interior capture (and never starts one), as before 46c.
		void SetInteriorEnabled(bool a_enabled) { interiorEnabled_ = a_enabled; }
		/// (48a) Terrain in the RT scene for reflections only. No re-capture of anything else: on, Update builds one terrain BLAS per
		/// captured exterior cell (a few per frame, within its CPU budget); off, every terrain BLAS is released on the next Update.
		void SetTerrain(bool a_terrain) { terrain_ = a_terrain; }
		[[nodiscard]] bool Terrain() const { return terrain_; }
		/// (48e) "Reflections: Prepare Behind Loading Screens": while a transition / hold is on (loading screen, black screen, warm-up before
		/// the late batch) terrain BLASes are made without the per-update cell limit (within the update's own deadline). Off: as 48d.
		void SetTerrainLoadingPrep(bool a_on) { terrainLoadingPrep_ = a_on; }
		/// (48e) Captured exterior cells whose land is loaded but whose terrain BLAS was not made yet (0 with terrain off / indoors). The
		/// hand-off waits for 0 (a made BLAS still building counts in the backend's queued builds).
		[[nodiscard]] std::uint32_t TerrainPending() const;
		[[nodiscard]] bool InteriorEnabled() const { return interiorEnabled_; }
		/// (46c) The world box of the captured interior (min xyz, max xyz, with a margin); false when no interior is captured
		/// or nothing of it yet.
		bool GetInteriorBounds(double o_min[3], double o_max[3]) const;

		[[nodiscard]] const Stats& GetStats() const { return stats_; }
		void ResetPeaks() { stats_.maxGatherMs = 0.0f; }

		/// (45j) What goes into the ray-traced scene, per kind of object (Ray Tracing > Advanced). A
		/// change re-captures everything (bounded per frame like any capture).
		void Configure(const SceneConfig& a_config)
		{
			if (!(a_config == config_)) {
				config_ = a_config;
				strictAlphaStatic.store(a_config.strictAlpha);  // (49h) read by the static GetAlphaSource
				RequestFlush();
			}
		}
		[[nodiscard]] const SceneConfig& GetConfig() const { return config_; }
		/// (45j) Alpha-tested shapes may be traced with their cut-out (some category asks for it).
		/// (46c) Also the window masks of a captured interior.
		[[nodiscard]] bool AlphaWanted() const
		{
			return config_.foliage != FoliageMode::ShadowMap || config_.cutouts || (config_.windowMasks && interiorEnabled_ && stats_.interior);
		}
		/// (45j) CPU split of the last Update / CollectInstances / DescribeMissedCasters / EndFrame.
		[[nodiscard]] const FrameTimes& GetFrameTimes() const { return times_; }

		/// (47l) Foliage sway ("Sway in RT Shadows"; the caller passes it only when the backend can pose wind meshes). No
		/// re-capture: off releases every wind mesh on the next Update (the shapes go back to their frozen BLAS), on makes them
		/// over the next frames. Without ray-traced Foliage it does nothing.
		void SetSway(bool a_sway) { sway_ = a_sway; }
		/// Wind meshes may exist (sway on, Foliage ray traced).
		[[nodiscard]] bool SwayActive() const { return sway_ && config_.foliage != FoliageMode::ShadowMap; }
		[[nodiscard]] const WindSceneStats& GetWindStats() const { return windStats_; }
		/// (54b) Scene snapshot (SceneSnapshot.h): every shape of the captured cells' references and objects, accepted or skipped with the
		/// reason, its raw engine mesh, transforms and classification inputs (geometry/shapes.jsonl, geometry/meshes.*); returns the summary.
		json WriteSnapshot(RayTracingSnapshot::Context& a_context) const;
		/// (S1.1b) Diagnostics > Shape Records: the world records held (one per captured shape), those whose data class differs from the legacy
		/// decision (S11.7), the undetermined ones, the self-check count (a cut-out whose legacy vegetation value differs from its accept decision's;
		/// 0 expected), (S1.1 review SF7) the shapes the legacy rules left out (no record) and (SF1) the record work. Call CompleteRecords first.
		struct RecordCounts
		{
			std::uint32_t records = 0, disagreements = 0, undetermined = 0, selfCheck = 0, dropped = 0;
			std::uint32_t stale = 0;  // (S1.2 review S6) records whose owner's 3D changed after the capture (not compared)
			RayTracingShapeClass::RecordClock clock;
		};
		[[nodiscard]] RecordCounts RecordSummary() const;
		/// (S1.1 review SF1) Reads the facts and classifies the records registered since the last call (on demand: the Shape Records diagnostics,
		/// the report, a snapshot; never in the capture loops).
		void CompleteRecords();
		/// (S1.1b) Log Shape Class Report: one line per world shape whose data class differs from the legacy decision (at most 2000 lines).
		void LogShapeClassReport() const;
		/// (S1.1b) The record of a captured shape (nullptr when not captured).
		[[nodiscard]] const RayTracingShapeClass::ShapeRecord* FindRecord(const RE::BSGeometry* a_geometry) const;
		/// (54b) The wind instances' current and previous poses (wind.json's instances).
		json WindSnapshot(std::uint32_t a_frame) const;
		/// (54c) Fidelity pair "CPU section": static chunk / BLAS membership and order (cells in scene order: their chunk BLASes with the shapes in
		/// each, alpha shapes, terrain; objects with their shapes' BLAS, alpha and wind handles).
		json ChunkMembership() const;
		/// (54b) The RT alpha material of a shape as GetAlphaSource makes it (threshold, material alpha, texcoord transform, flags).
		static json SnapshotAlphaMaterial(RE::BSGeometry* a_geometry);
		/// (54b) Reflection material inputs of a shape (what AcquireShapeMaterial reads: diffuse texture + texcoord transform, emission / External
		/// Emittance / glow map, True PBR); the textures go to the snapshot's texture store. Defined in Scene.cpp (its readers live there).
		static json SnapshotMaterial(RayTracingSnapshot::Context& a_context, RE::BSGeometry* a_geometry);
		/// (54b) A land quadrant's material inputs (the six layer textures, PBR or vanilla layout; the quadrant's vertex colours are in the land blob).
		static json SnapshotTerrainMaterial(RayTracingSnapshot::Context& a_context, RE::BSTriShape* a_shape);
		/// (47n) This frame's pose of every wind BLAS (each plant's own wind, RayTracingWind::Evaluate), once per frame per BLAS:
		/// Early Prep (before the frame's prep list), and again before the trace frame for BLASes made since. Render thread.
		/// Reads only: the leaves are moved by the game's update, before anything of the frame is drawn.
		void UpdateWindPoses(RayTracingRT::Backend& a_backend, std::uint32_t a_frame, const RayTracingRelevance::Region* a_relevance = nullptr);
		/// (47u) Skip Updates That Cannot Affect the Image: the plants culled this frame (their refit skipped) that a_exact (this frame's
		/// rays) reaches after all are marked late (refit before the TLAS); null = every culled one. Returns how many.
		std::uint32_t MarkLateWind(RayTracingRT::Backend& a_backend, const RayTracingRelevance::Region* a_exact);
		/// (47u) Plants culled at the last UpdateWindPoses.
		[[nodiscard]] std::uint32_t WindCulledLastFrame() const { return windCulled_; }

	private:
		std::uint32_t windCulled_ = 0;  // (47u)
		// (45e) Objects: one BLAS per distinct engine mesh (in the shape's own space), one TLAS
		// instance per shape with the shape's world transform of the frame.
		// (S1.1a) SceneCore.h: the shared-mesh key and entry.
		using MeshKey = RayTracingSceneCore::MeshKey;
		using MeshKeyHash = RayTracingSceneCore::MeshKeyHash;
		using SharedMesh = RayTracingSceneCore::SharedMesh;
		// (47n) Foliage sway: a wind source per engine mesh (the backend's, shared by its instances) and a wind instance (BLAS) per
		// swaying shape with its leaf-animation node (held, so its per-plant values stay readable).
		struct WindSourceRef
		{
			std::uint32_t source = UINT32_MAX;
			std::uint32_t users = 0;  // shapes with a wind BLAS over it
		};
		struct WindInstance
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			RE::NiPointer<RE::NiNode> node;  // the shader property's BSLeafAnimNode / BSTreeNode (null: none)
			std::uint32_t poseFrame = UINT32_MAX;
			std::uint32_t outsideFrames = 0;  // (47u) consecutive frames outside the early region (culled from kCullAfterFrames on)
		};
		// (S1.1a) Its plain state is SceneCore's ShapeState (key, BLAS, flags, alpha record, wind, last transform, material).
		struct ObjectShape : RayTracingSceneCore::ShapeState
		{
			RE::NiPointer<RE::BSGeometry> geometry;  // holds the mesh (the key) alive too
			const RE::NiAVObject* root = nullptr;    // its reference's 3D when it was captured (compared, never read)
			std::uint8_t also = 0;                   // RayTracingSceneTable::Also
			RayTracingSceneTable::Why away = RayTracingSceneTable::Why::None;  // why there is no instance of it now (Settle); None: there is
			bool yields = false;                     // a static's own: steps back while a live cell has the same shape traced
		};

		/// A hidden node a walk met, and whose 3D it is in.
		struct HiddenNode
		{
			RE::NiPointer<RE::NiAVObject> node;
			const RE::NiAVObject* root = nullptr;
			const RE::TESObjectREFR* ref = nullptr;
			bool operator==(const HiddenNode& a_other) const { return node == a_other.node; }
		};

		struct TrackedRef
		{
			RE::NiPointer<RE::TESObjectREFR> ref;
			const RE::NiAVObject* root = nullptr;
			bool disabled = false;
			bool baked = false;  // in the cell's chunks
		};

		// (S1.1a) The chunk-building part (current chunks, BLASes per chunk) is SceneCore's ChunkCell.
		struct Cell : RayTracingSceneCore::ChunkCell
		{
			RE::TESObjectCELL* cell = nullptr;
			RE::FormID formID = 0;
			std::int32_t x = 0, y = 0;
			bool gathering = true;
			bool landDone = false;
			std::size_t cursor = 0;
			bool snapshotTaken = false;
			bool dirty = false;
			std::uint32_t seenFrame = 0;
			std::uint32_t completedFrame = 0;
			const void* landSignature = nullptr;
			std::vector<RE::NiPointer<RE::TESObjectREFR>> pending;
			std::vector<TrackedRef> tracked;
			std::vector<RE::NiPointer<RE::BSGeometry>> geometries;
			// Per geometry: its reference (in `tracked`), and whether its entry in the roll is traced (it is not while the game does not draw it).
			std::vector<std::uint32_t> geometryOwner;
			std::vector<std::uint8_t> geometryTraced;
			// (48f) Capture Materials: the materials its chunk shapes hold (one per shape; released with the capture).
			std::vector<std::uint16_t> materials;
			std::uint16_t terrainMaterials[4] = { RayTracingRT::kNoMaterial, RayTracingRT::kNoMaterial, RayTracingRT::kNoMaterial, RayTracingRT::kNoMaterial };
			// (45j) Resumable capture: shapes of pending[cursor] already taken, and its 3D then.
			std::uint32_t shapeSkip = 0;
			const RE::NiAVObject* resumeRoot = nullptr;
			// (45h) Shapes of the cell with a BLAS per mesh and an instance each: cut-outs, and solids that sway.
			std::vector<ObjectShape> ownShapes;
			std::vector<RE::NiPointer<RE::BSGeometry>> left;     // shapes met and not traced (held: their entries in the roll name them)
			std::vector<HiddenNode> hidden;                     // the topmost hidden nodes met: captured anew when one shows
			std::vector<SkinnedRef> skinned;                    // its baked references with skinned shapes
			std::uint32_t bakedRefs = 0;                        // tracked references in its chunks
			bool live = false;  // in cells_: its references are in trackedRefs_
			bool shown = false;  // (46g) handed off: its chunks are traced (all built), its shapes leave the cascades
			bool filterRegistered = false;
			bool replacing = false;  // (45e) live, and being captured anew (next_)
			std::uint32_t givenUp = 0, lastTry = 0;  // its captures anew that were given up, and the frame of the last (GiveUp)
			// (48a) Terrain for RT reflections only (Scene::SetTerrain): its own BLAS, never in `blas` (so never registered in the caster
			// filter, never in a chunk of the statics), its land when captured (LandSignature) and its size.
			RayTracingRT::BlasHandle terrainBlas = RayTracingRT::kInvalidBlas;
			std::vector<RE::NiPointer<RE::BSGeometry>> terrainLeft;  // its quadrants' entries in the roll (Why::ReflectionsOnly)
			const void* terrainSignature = nullptr;
			std::uint32_t terrainTriangles = 0;
			bool terrainTried = false;  // tried with this land (no geometry: not retried until the land changes)
			std::uint32_t shapes = 0;
			std::uint32_t landQuads = 0;
			std::uint64_t triangles = 0;
			double gatherMs = 0.0;
			// (46c) An interior cell: x / y are only the origin of its chunks (the 4096 square the player entered in);
			// its extent is the box of what was captured.
			bool interior = false;
			bool hasBounds = false;
			double boundsMin[3]{}, boundsMax[3]{};
			void AddBounds(const RE::NiBound& a_bound)
			{
				if (!std::isfinite(a_bound.radius) || a_bound.radius <= 0.0f || a_bound.radius > 100000.0f || !std::isfinite(a_bound.center.x) ||
					!std::isfinite(a_bound.center.y) || !std::isfinite(a_bound.center.z))
					return;
				const double c[3] = { a_bound.center.x, a_bound.center.y, a_bound.center.z };
				for (int a = 0; a < 3; ++a) {
					boundsMin[a] = hasBounds ? std::min(boundsMin[a], c[a] - a_bound.radius) : c[a] - a_bound.radius;
					boundsMax[a] = hasBounds ? std::max(boundsMax[a], c[a] + a_bound.radius) : c[a] + a_bound.radius;
				}
				hasBounds = true;
			}
		};

		void Release(RayTracingRT::Backend& a_backend, Cell& a_cell);
		/// Moves the cells matching a_predicate out of cells_ into retiring_.
		template <class Predicate>
		void RetireIf(Predicate a_predicate)
		{
			std::vector<std::unique_ptr<Cell>> keep;
			keep.reserve(cells_.size());
			for (auto& cell : cells_) {
				if (a_predicate(*cell))
					retiring_.push_back(std::move(cell));
				else
					keep.push_back(std::move(cell));
			}
			cells_ = std::move(keep);
		}
		static const void* LandSignature(RE::TESObjectCELL* a_cell);
		bool Validate(const Cell& a_cell) const;
		/// (46d) An interior cell is loaded: attached, or the player stands in it with its 3D loaded.
		static bool InteriorLoaded(const RE::TESObjectCELL* a_cell);
		/// Captures until the deadline; true when the cell is finished.
		bool Gather(RayTracingRT::Backend& a_backend, Cell& a_cell, std::int64_t a_deadline);
		/// A shape the walk met (SceneWalk.h): the table's answer; one that is not taken by the scene is left with its reason (Leave).
		RayTracingSceneTable::Answer Meet(const RayTracingSceneWalk::Met& a_met, const RayTracingSceneTable::Kind& a_kind, std::vector<RE::NiPointer<RE::BSGeometry>>& io_left,
			std::vector<HiddenNode>& io_hidden, const RE::NiAVObject* a_root, const RE::TESObjectREFR* a_ref);
		/// One shape of a static into the cell: its chunks, an own instance, or its reason. False: out of time (CaptureResumable).
		bool CaptureLeaf(Cell& a_cell, const RayTracingSceneWalk::Met& a_met);
		/// A met shape that is not traced: into the roll with its reason, held in io_left. Forget: out of both.
		void Leave(std::vector<RE::NiPointer<RE::BSGeometry>>& io_left, RE::BSGeometry* a_geometry, RayTracingSceneTable::Class a_class, RayTracingSceneTable::Why a_why);
		void Forget(std::vector<RE::NiPointer<RE::BSGeometry>>& io_left);
		static bool Sways(RE::BSGeometry* a_geometry);
		/// One of these nodes is hidden no more; with a_shown: its references are added there.
		static bool Unhidden(const std::vector<HiddenNode>& a_hidden, std::vector<std::pair<const RE::TESObjectREFR*, const RE::NiAVObject*>>* o_shown = nullptr);
		/// A shape with an instance of its own: its mesh's shared BLAS (made when new), material, record and entry in the roll. False: o_why.
		bool CaptureOwn(RayTracingRT::Backend& a_backend, RE::BSTriShape* a_shape, const RayTracingSceneTable::Answer& a_answer, const RayTracingSceneTable::Kind& a_kind,
			RayTracingRT::InstanceCategory a_category, const RE::TESObjectREFR* a_ref, const RE::NiAVObject* a_root, bool a_allowNewMeshes, ObjectShape& o_shape,
			RayTracingSceneTable::Why& o_why);
		RayTracingSceneTable::Why captureWhy_ = RayTracingSceneTable::Why::BadData;  // why the last read, placement or record failed
		/// This frame's state of a shape with an instance of its own: built, handed off, drawn by the game (a_away); the roll follows.
		void Settle(const RayTracingRT::Backend& a_backend, ObjectShape& a_shape, RayTracingSceneTable::Why a_away);
		/// Settle for all of these, asking the game's 3D for each (SceneWalk.h AskDrawn).
		void SettleAll(const RayTracingRT::Backend& a_backend, const std::vector<ObjectShape*>& a_shapes);
		/// The same for the solids baked into a built cell's chunks. One the game hides makes the cell captured anew, without its reference: that one gets
		/// instances of its own at once and for good (ownStatics_), so it causes this once.
		void SettleBaked(Cell& a_cell, bool a_traced);
		std::vector<ObjectShape*> settling_;  // scratch
		/// (45j) Captures a reference, or the part of it that fits before a_deadline (at least one
		/// shape); false = not finished, resumed from the next shape on the next frame.
		bool CaptureResumable(Cell& a_cell, const RE::TESObjectREFR* a_ref, RE::NiAVObject* a_root, std::int64_t a_deadline);
		std::uint32_t leafIndex_ = 0, leafSkip_ = 0;
		bool gatherAborted_ = false;
		std::int64_t gatherDeadline_ = 0;
		// (S1.2 review S6) The cell reference whose 3D the resumable capture walks (and that root): the owner its shapes' records keep.
		const RE::TESObjectREFR* gatherRef_ = nullptr;
		const RE::NiAVObject* gatherRoot_ = nullptr;
		bool AppendShape(Cell& a_cell, RE::BSTriShape* a_shape, bool a_landscape);
		/// Decodes the positions (world minus the origin, or local with a_local) after checking
		/// them against the shape's world bound; false = left out (counted in the stats).
		bool PlaceVertices(RE::BSGeometry* a_shape, const std::uint8_t* a_bytes, std::uint32_t a_count, std::uint32_t a_stride,
			std::uint32_t a_positionOffset, bool a_fullPrecision, double a_originX, double a_originY, std::vector<float>& o_positions,
			bool a_local);
		void CloseChunk(RayTracingRT::Backend& a_backend, Cell& a_cell, int a_side);

		/// The engine's CPU copy of a shape's mesh, read and validated (SceneCore.h).
		using RawMesh = RayTracingSceneCore::RawMesh;
		// (47l) Foliage sway.
		/// Per frame after the objects: the candidates within the sway radius get a wind BLAS (a few new ones per frame unless
		/// a_allowNew is false), those beyond it give theirs back; windReady. With sway off (or Foliage not ray traced) every wind BLAS
		/// and source is released.
		void UpdateWind(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNew);
		void VisitWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape, std::int64_t a_deadline, bool a_allowNew, const double a_camera[3], float a_radius, bool a_sways);
		/// The shape's own wind BLAS (its mesh's wind source made when new); false = not possible now (windNone set when never).
		bool AcquireWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape, bool a_allowNewSource);
		void ReleaseWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape);
		/// (47l) A captured shape: whether it may sway (tree-animated, colours, normals).
		static void MarkWindCandidate(ObjectShape& a_shape, RE::BSTriShape* a_triShape);
		bool sway_ = false;
		std::unordered_map<MeshKey, WindSourceRef, MeshKeyHash> windSources_;
		std::unordered_map<RayTracingRT::BlasHandle, WindInstance> windInstances_;
		WindSceneStats windStats_{};
		std::uint32_t windNewSourcesThisFrame_ = 0, windNewInstancesThisFrame_ = 0;
		std::uint32_t windPoseStatsFrame_ = UINT32_MAX;
		std::uint32_t windPauseUntil_ = 0;  // (47n) the wind VRAM budget was hit: no new wind BLAS before this frame
		static constexpr std::uint32_t kWindBudgetPauseFrames = 120;
		bool windWasOn_ = false;          // the last UpdateWind ran with sway on (off: every shape's wind state is reset once)
		static constexpr std::uint32_t kWindNewSourcesPerFrame = 8;          // wind sources made per frame while playing (CPU: read + copy)
		static constexpr std::uint32_t kWindNewSourcesTransition = 64;       // ... behind loading screens / during a held hand-off
		static constexpr std::uint32_t kWindNewInstancesPerFrame = 48;       // wind BLASes made per frame while playing
		static constexpr std::uint32_t kWindNewInstancesTransition = 512;    // ... behind loading screens / during a held hand-off
		static constexpr std::uint32_t kCullAfterFrames = 8;  // (47u) frames outside the early region before a plant's refits stop
		static constexpr float kWindMaxRadius = 8192.0f;   // the sway radius at most (units); else the engine's fade end + kWindRadiusMargin
		static constexpr float kWindRadiusMargin = 256.0f;
		static constexpr float kWindReleaseScale = 1.15f;  // a wind BLAS is given back beyond radius x this + kWindRadiusMargin (hysteresis)
		bool ReadMesh(RE::BSTriShape* a_shape, bool a_landscape, RawMesh& o_mesh);
		void Count(const RayTracingSceneTable::Answer& a_answer);
		/// (46c) A Window Shadows Ultimate window mask: its diffuse texture is under textures\masks\.
		static bool IsWindowMask(RE::BSGeometry* a_geometry);
		/// (45j) Vegetation (leaves, bushes, plants): tree-animated, owned by a tree / flora / grass
		/// reference, or a plant word in its texture, its name or its model path. Such shapes are never
		/// taken as opaque occluders (their cut-out is real), and they follow the Foliage setting.
		static bool IsVegetation(RE::BSGeometry* a_geometry);
		/// (S1.1b) Every fact the world rules read (the record build).
		static RayTracingShapeClass::WorldFacts ReadWorldFacts(RE::BSGeometry* a_geometry, bool a_land, RE::TESObjectREFR** o_owner);
		/// (S1.2 review S3) The record of a shape about to be captured, built before its material is decided (the material policy reads its kind):
		/// kind, category, (cut-outs) the accept decision's foliage value (the self-check, SF2) and (S6) the owner seen now (no engine read).
		static RayTracingShapeClass::ShapeRecord NewRecord(RayTracingShapeClass::Kind a_kind, RayTracingRT::InstanceCategory a_category, bool a_acceptFoliage,
			const RE::TESObjectREFR* a_ownerRef, const RE::NiAVObject* a_ownerRoot);
		/// (S1.1b) Registers the record of a captured shape (review SF1: no engine read; completed by CompleteRecords); reference-counted per
		/// geometry like capturedGeometries_.
		void AddRecord(RE::BSGeometry* a_geometry, RayTracingShapeClass::ShapeRecord&& a_record);
		/// (S1.2 review S4) The material switches of SceneConfig, the same at every material site.
		[[nodiscard]] RayTracingSceneCore::MaterialSwitches MaterialSwitchesOf() const { return { config_.materials, config_.pbrMaterials, config_.leafCopy }; }
		void CompleteRecord(const RE::BSGeometry* a_geometry, RayTracingShapeClass::ShapeRecord& a_record);
		static bool CompleteRecordGuarded(Scene& a_self, const RE::BSGeometry* a_geometry, RayTracingShapeClass::ShapeRecord& a_record);
		RayTracingShapeClass::RecordClock recordClock_;  // (S1.1 review SF1)
		void DropRecord(const RE::BSGeometry* a_geometry);
		/// (46g) The engine draws it two-sided (BSLightingShaderProperty kTwoSided).
		static bool IsTwoSided(const RE::BSGeometry* a_geometry);
		bool gatherInterior_ = false;  // (46c) the cell being captured is an interior
		bool interiorEnabled_ = false;  // (46c)
		bool terrain_ = false;          // (48a)
		bool terrainLoadingPrep_ = true;  // (48e)
		/// (48a) Builds / releases the cells' terrain BLASes (SetTerrain), within a_deadline (QPC).
		void UpdateTerrain(RayTracingRT::Backend& a_backend, std::int64_t a_deadline);
		bool ReadTerrainQuad(Cell& a_cell, int a_quad, RE::BSTriShape* a_shape, const RE::TESObjectLAND::LoadedLandData& a_land, RayTracingRT::ChunkGeometry& o_chunk,
			std::uint16_t a_material = RayTracingRT::kNoMaterial);
		/// (48f) Capture Materials: the shape's material (its Lighting material's diffuse texture and texcoord transform), registered with the
		/// backend; kNoMaterial when materials are off or the shape has none. The caller releases it (ReleaseMaterial).
		/// (S1.2) The row of a_record's kind decides (cell statics, objects; land quadrants of cell chunks: none).
		std::uint16_t AcquireShapeMaterial(RayTracingRT::Backend& a_backend, RE::BSGeometry* a_geometry, const RayTracingShapeClass::ShapeRecord& a_record) const;
		/// (48f) A terrain quadrant's material (its landscape material's six textures, the quadrant's average vertex colour).
		std::uint16_t AcquireTerrainMaterial(RayTracingRT::Backend& a_backend, RE::BSTriShape* a_shape, const RE::TESObjectLAND::LoadedLandData& a_land, int a_quad) const;
		void ReleaseTerrain(RayTracingRT::Backend& a_backend, Cell& a_cell);
		/// (45h) The shape's cut-out as the ray tracer needs it: the game's diffuse texture, threshold,
		/// material alpha and texcoord transform; false when it cannot be traced (SEH-guarded).
		using AlphaSource = RayTracingSceneCore::AlphaSource;
		/// (47h) a_allowBlend: also a blend-only shape with a fully opaque material and an alpha channel (threshold 0.5).
		static bool GetAlphaSource(RE::BSGeometry* a_geometry, AlphaSource& o_source, bool a_allowBlend = false);
		/// (49h) SceneConfig::strictAlpha for GetAlphaSource (static; set by Configure, read by the capture lanes).
		static inline std::atomic<bool> strictAlphaStatic{ false };
		/// (45h) An alpha-tested shape as an object shape (shared non-opaque mesh BLAS, texture,
		/// record); false = not possible (counted), the caller then asks the table without cut-outs. a_record: the shape's record (S1.2: its material).
		bool CaptureAlphaShape(RayTracingRT::Backend& a_backend, RE::BSTriShape* a_shape, bool a_allowNewMeshes, const RayTracingShapeClass::ShapeRecord& a_record,
			ObjectShape& o_shape);
		/// Releases an object / alpha shape: filter entry, mesh reference, texture and record.
		void ReleaseShape(RayTracingRT::Backend& a_backend, ObjectShape& a_shape);
		/// Appends the TLAS instance of an object / alpha shape (when it is drawn and, for alpha shapes, registered).
		static void AppendShapeInstance(const ObjectShape& a_shape, RayTracingRT::InstanceCategory a_category, std::uint32_t a_refID, bool a_expected,
			std::vector<RayTracingRT::Instance>& o_instances);
		/// (45f) The grid cell's references plus the persistent-cell references standing in its square.
		void CollectCellRefs(RE::TESObjectCELL* a_cell, std::int32_t a_x, std::int32_t a_y, std::vector<RE::NiPointer<RE::TESObjectREFR>>& o_refs,
			std::uint32_t* o_persistent) const;
		/// (45f) The captured cell whose square holds the reference (its parent cell, or by position
		/// for references of the persistent cell); nullptr when none.
		[[nodiscard]] const Cell* CapturedCellOf(RE::TESObjectREFR* a_ref) const;

		struct ObjectRef
		{
			RE::NiPointer<RE::TESObjectREFR> ref;
			const RE::NiAVObject* root = nullptr;
			ObjectKind kind = ObjectKind::Movable;
			std::vector<ObjectShape> shapes;
			std::vector<RE::NiPointer<RE::BSGeometry>> left;     // as Cell::left
			std::vector<HiddenNode> hidden;                      // as Cell::hidden
			bool starved = false;  // a shape was left out for the memory budget: captured anew when there is room
			bool skinned = false;  // it has skinned shapes (SkinnedRefs)
			bool isStatic = false;  // a static with instances of its own (ownStatics_)
			RayTracingSceneTable::Kind tableKind;
		};

		// (stage)
		std::vector<std::unique_ptr<Cell>> next_;           // cells being captured anew: seen by nothing but Gather, UpdateWind and Relieve
		std::vector<std::unique_ptr<ObjectRef>> leaving_;  // statics' own instances a cell stands for now: not traced, released a few per frame
		/// All its chunks can be traced. The one place that says so.
		[[nodiscard]] static bool Built(const RayTracingRT::Backend& a_backend, const Cell& a_cell);
		[[nodiscard]] static bool ShapeReady(const RayTracingRT::Backend& a_backend, const ObjectShape& a_shape);
		/// Its references into trackedRefs_ (what the live captures have).
		void Track(Cell& a_cell);
		/// Everything that is captured in a frame, and the order of it. The one place that says so.
		void Capture(RayTracingRT::Backend& a_backend, float a_budgetMs, std::int64_t a_deadline);
		/// Every object's state in the game, then the references whose 3D the game set. True: there were some.
		bool TakeArrivals(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNewMeshes);
		/// The nearest live cell that is to be captured for the first time and has settled.
		[[nodiscard]] Cell* NearestToCapture() const;
		/// The references of the cells that completed. True: there were some.
		bool TakeCellRefs(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNewMeshes);
		void CheckRefs(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNewMeshes);
		/// a_next goes, the live capture goes on standing; tried again later (RayTracingStaticMerge::MayBegin).
		void GiveUp(std::unique_ptr<Cell> a_next, const char* a_why);
		/// Everything a_live stands for now is ready in a_next or as an instance of its own.
		[[nodiscard]] bool Relievable(const RayTracingRT::Backend& a_backend, const Cell& a_live, const Cell& a_next) const;
		/// The game hid or showed a part of a static that is in a cell's chunks: it comes and goes, so it gets instances of its own at once and for good. With
		/// other 3D than a_root by now it is a load event, and nothing is done here.
		void ComesAndGoes(const RE::TESObjectREFR* a_ref, const RE::NiAVObject* a_root);
		/// The captures that can take over do: the live one leaves the stage, both in this frame. One that cannot for long is given up.
		void Relieve(const RayTracingRT::Backend& a_backend);
		/// This frame's state of a live cell: handed off once built, its chunks and its instances traced where the game draws them.
		void SettleCell(const RayTracingRT::Backend& a_backend, Cell& a_cell);
		void LeaveStage(Cell& a_cell);
		/// After the cells: this frame's state of every object's instances; the late statics a cell stands for now go to leaving_.
		void SettleObjects(const RayTracingRT::Backend& a_backend);
		void ReleaseLeaving(RayTracingRT::Backend& a_backend, double a_budgetMs);
		/// The shapes of an object that it does not have yet (all of a new one's; a part that shows now): what it has stays as it is.
		void CaptureShapes(RayTracingRT::Backend& a_backend, ObjectRef& a_object, bool a_allowNewMeshes);
		// (end of stage)
		/// Takes a reference that is in a captured cell and not in the scene yet. False: nothing to take.
		bool CaptureRef(RayTracingRT::Backend& a_backend, const RE::NiPointer<RE::TESObjectREFR>& a_ref, bool a_allowNewMeshes);
		void CaptureObjectRef(RayTracingRT::Backend& a_backend, const RE::NiPointer<RE::TESObjectREFR>& a_ref, RE::NiAVObject* a_root, ObjectKind a_kind,
			bool a_movedStatic, bool a_allowNewMeshes);
		void TakeLoaded(std::deque<RE::NiPointer<RE::TESObjectREFR>>& io_refs);
		void ReleaseObject(RayTracingRT::Backend& a_backend, ObjectRef& a_object);
		void AppendObjectInstances(const std::vector<std::unique_ptr<ObjectRef>>& a_objects, std::vector<RayTracingRT::Instance>& o_instances,
			bool a_expected) const;

		std::vector<std::unique_ptr<Cell>> cells_;
		std::vector<std::unique_ptr<Cell>> retiring_;  // traced this frame, released in EndFrame
		std::vector<std::unique_ptr<ObjectRef>> objects_;
		std::vector<std::unique_ptr<ObjectRef>> retiringObjects_;  // traced this frame, released in EndFrame
		ankerl::unordered_dense::map<const RE::TESObjectREFR*, ObjectRef*> objectIndex_;  // references in objects_
		std::unordered_map<MeshKey, SharedMesh, MeshKeyHash> meshes_;
		std::deque<RE::NiPointer<RE::TESObjectREFR>> loaded_;    // references whose 3D the game set (NoteLoaded)
		std::deque<RE::NiPointer<RE::TESObjectREFR>> cellRefs_;  // the references of cells that completed
		ankerl::unordered_dense::map<const RE::TESObjectREFR*, RE::NiPointer<RE::TESObjectREFR>> actorRefs_;
		std::vector<RE::NiPointer<RE::TESObjectREFR>> checkList_;  // the cell the check walks
		std::size_t checkCursor_ = 0, checkCell_ = 0;
		std::atomic<bool> flushRequested_{ false };
		// (46g) Hand-off hold and the cells of the place being left.
		bool hold_ = false;
		bool transition_ = false;
		bool departingPending_ = false;  // the next Update takes the attached cells as departing (after a flush)
		std::vector<const RE::TESObjectCELL*> departing_;
		std::uint32_t departingSkipped_ = 0;
		// (46k) Loading-screen gate.
		bool loadGate_ = false;
		RayTracingArrival::Place place_ = RayTracingArrival::Place::kOnTheWay;
		std::vector<const RE::TESObjectCELL*> fullyLoaded_;
		std::vector<std::pair<const RE::TESObjectCELL*, std::uint32_t>> gateSeen_;  // cell, frame it was first seen attached
		LoadGateStats gateStats_{};
		/// (46k) Sampled static references of the cell: is their 3D where they stand (world translate = position)?
		static bool TransformsSettled(RE::TESObjectCELL* a_cell);
		std::size_t validationCursor_ = 0;
		std::uint32_t cellsReady_ = 0;
		Stats stats_{};
		RayTracingRT::Backend* gatherBackend_ = nullptr;
		std::uint32_t currentFrame_ = 0;
		std::uint32_t missedRejectedLogged_ = 0;  // (45f) rejected-shape misses described in the log
		// (45g) Missed-caster bookkeeping.
		static constexpr std::uint32_t kMissedLogCap = 200;      // log lines per session
		static constexpr std::uint32_t kMissedLogBurst = 8;      // new lines per window
		static constexpr double kMissedLogWindowMs = 10000.0;
		ankerl::unordered_dense::set<const RE::BSGeometry*> missedJudged_;  // judged in this area (counted once)
		ankerl::unordered_dense::set<std::uint64_t> missedLogged_;          // reference + shape name, whole session
		struct Asked
		{
			std::uint32_t frame = 0;
			RayTracingSceneTable::Why why = RayTracingSceneTable::Why::None;
		};
		ankerl::unordered_dense::map<const RE::BSGeometry*, Asked> missAsked_;  // missed shapes: the frame they were noted first (with another standing: anew)
		std::deque<std::pair<std::uint32_t, RE::NiPointer<RE::BSGeometry>>> missAgain_;  // pending ones: noted again from this frame on, if still drawn
		std::deque<std::string> missedBacklog_;  // judged misses waiting for the log's rate limit
		std::int64_t missedWindowStart_ = 0;
		std::uint32_t missedWindowCount_ = 0;
		SceneConfig config_{};  // (45j)
		mutable FrameTimes times_{};  // (45j)
		// (45j) Indices for the missed-caster diagnosis (no linear walks over every captured shape).
		ankerl::unordered_dense::map<const RE::BSGeometry*, std::uint32_t> capturedGeometries_;
		// (S1.1b) The records of the captured shapes (with their capture count), the record id serial, the self-check count.
		ankerl::unordered_dense::map<const RE::BSGeometry*, std::pair<RayTracingShapeClass::ShapeRecord, std::uint32_t>> records_;
		std::uint32_t recordSerial_ = 0;
		struct TrackedEntry
		{
			std::uint32_t count = 0;
			const RE::NiAVObject* root = nullptr;  // of the latest capture
			bool baked = false;                    // ... in the cell's chunks
		};
		ankerl::unordered_dense::map<const RE::TESObjectREFR*, TrackedEntry> trackedRefs_;
		void IndexGeometry(const RE::BSGeometry* a_geometry, bool a_add);
		// (45j) Persistent references of the worldspace by cell square, rebuilt only when the
		// persistent cell changes.
		struct PersistentIndex
		{
			const RE::TESObjectCELL* sky = nullptr;
			std::size_t references = SIZE_MAX;
			std::uint32_t builtFrame = 0;
			ankerl::unordered_dense::map<std::uint64_t, std::vector<RE::NiPointer<RE::TESObjectREFR>>> bySquare;
		};
		mutable PersistentIndex persistent_;
		void RefreshPersistent(bool a_force) const;
		// (45j) Engine objects whose last holder may be us: dropped a bounded number per frame (a
		// whole cell at once ran thousands of engine destructors on the render thread).
		std::vector<RE::NiPointer<RE::BSGeometry>> geometryGrave_;
		std::vector<RE::NiPointer<RE::TESObjectREFR>> refGrave_;
		void Bury(Cell& a_cell);
		void DrainGraves(double a_budgetMs);
		// Statics with instances of their own: for good (their parts move or switch, or the game hid or showed a part of them since: SettleBaked), or until
		// their cell is captured anew (their 3D came after its capture: StaticMerge.h).
		struct OwnStatic
		{
			const RE::NiAVObject* root = nullptr;
			bool late = false;  // its cell's next capture takes it; else for good
		};
		ankerl::unordered_dense::map<const RE::TESObjectREFR*, OwnStatic> ownStatics_;
		std::unordered_map<const RE::TESObjectCELL*, RayTracingStaticMerge::State> merge_;  // per captured cell
		/// Counts the statics apart per cell, and says so when a cell stays that way.
		void CountStatics();
	};
}
