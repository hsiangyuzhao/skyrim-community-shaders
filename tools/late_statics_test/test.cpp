// late_statics_test: a place whose objects get their 3D after it was captured (a saved game loaded inside: the cell is there first), played frame by frame
// with the plugin's own scene functions (extract.pl takes them word for word out of the tree under test) and stand-ins for the engine and the ray
// tracer's memory. Asked of every frame, of the instances the scene gives out (CollectInstances):
//   S1  a shape the game draws has exactly one representative: a cell's chunk, a cell's instance or its object's own instance. It is without one in no
//       more frames than in the same play with no cell ever captured anew, but for the two its mesh takes to be built (in that play the other instances of
//       the mesh, which are merged here, happen to keep it in memory); once the place stands, in no more than an instance needs to be built.
//       One it has while the game goes on drawing it is never lost, not for a frame.
//   S2, S3  so also for what arrives, shows or changes while a cell is being captured anew, however long that capture and its building take.
//   leaves  the depth prepass and the opaque pass see every plant at the same moment of its sway; a swaying shape does not fall back to its rest shape.
//   merge   after the loading the statics are in the chunks and few instances are left, after few captures; what comes and goes or has moving parts
//       keeps instances of its own; the frame-start step runs from the first frame on; the work and the releasing of a frame are bounded.
//   memory  over its budget nothing new is made (a_budgetMs 0). A cell being captured anew never takes the last of it: it is given up, and what arrives
//       is not held up by it.
// The plays: one cell (a place loaded from a saved game), and a walk through a world of 9 x 9 cells of which 5 x 5 are loaded, where cells are captured
// for the first time and anew side by side, chunks are built late, and memory runs short.
// And the ways into a place (Arrive), with the plugin's own rules of when a cell may be captured (ArrivalGate.h): a save load, a door, fast travel, a quickload,
// and a loading screen that says nothing of the player. In the first world frame every static that can be is in the chunks and has its one representative, and in
// the 800 frames after it nothing is captured, merged or built any more.
//   run.sh <source tree> <output directory> [seeds of the random plays, 40]
#include "shape_place.h"
#include "engine.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "Features/RayTracing/SceneTable.h"
#include "Features/RayTracing/SceneWalk.h"
#include "frame.inl"
#if LEVEL > 0
#	include "merge.inl"  // StaticMerge.h
#endif
#include "Features/RayTracing/ArrivalGate.h"

// ---- the engine, as much as the scene's functions read ----
std::int64_t g_walk = 0, g_walked = 0;  // what the walk over the scene takes: us each time a reference is asked; in all
namespace RE
{
	template <class T>
	struct NiPointer
	{
		T* p = nullptr;
		NiPointer() = default;
		explicit NiPointer(T* a_p) : p(a_p) {}
		NiPointer(std::nullptr_t) {}
		T* get() const { return p; }
		T* operator->() const { return p; }
		T& operator*() const { return *p; }
		explicit operator bool() const { return p != nullptr; }
		void reset(T* a_p = nullptr) { p = a_p; }
		bool operator==(const NiPointer& a_o) const { return p == a_o.p; }
	};
	struct BSTriShape : BSGeometry
	{
	};
	BSTriShape* Placed::AsTriShape() { return static_cast<BSTriShape*>(static_cast<BSGeometry*>(this)); }
	using FormID = std::uint32_t;
	struct TESObjectCELL
	{
		bool interior = true;
		std::int32_t cx = 0, cy = 0;
		struct Coordinates
		{
			std::int32_t cellX, cellY;
		} coordinates{};
		struct Land
		{
			struct
			{
				NiPointer<BSTriShape> geom[4];
			}* loadedData = nullptr;
		};
		struct Runtime
		{
			Land* cellLand = nullptr;
		} runtime;
		std::vector<struct TESObjectREFR*> refs;
		Runtime& GetRuntimeData() { return runtime; }
		bool IsInteriorCell() const { return interior; }
		bool IsExteriorCell() const { return !interior; }
		bool attached = true;
		std::uint32_t stood = 0;  // the frame its capture was first traced in
		bool IsAttached() const { return attached; }
		Coordinates* GetCoordinates() { return &(coordinates = { cx, cy }); }
		std::uint32_t GetFormID() const { return 0x16A04 + static_cast<std::uint32_t>(cx * 64 + cy); }
	};
	struct TESObjectREFR
	{
		RayTracingSceneTable::Follow follow = RayTracingSceneTable::Follow::Baked;
		TESObjectCELL* cell = nullptr;
		NiAVObject* root = nullptr;
		bool disabled = false;
		std::uint32_t id = 0;
		bool IsDisabled() const
		{
			g_walked += g_walk;
			return disabled;
		}
		bool IsDeleted() const { return false; }
		NiAVObject* Get3D() const { return root; }
		TESObjectCELL* GetParentCell() const { return cell; }
		NiPoint3 GetPosition() const { return {}; }
		std::uint32_t GetFormID() const { return id; }
	};
	struct Grid
	{
		std::uint32_t length = 1;
		std::vector<TESObjectCELL*> all;
		TESObjectCELL* GetCell(std::uint32_t a_x, std::uint32_t a_y) const { return all[a_x * length + a_y]; }
	};
	struct World
	{
		TESObjectCELL* GetSkyCell() const { return nullptr; }
	};
	struct TES
	{
		TESObjectCELL* interiorCell = nullptr;
		Grid* gridCells = nullptr;
		struct Runtime
		{
			World* worldSpace = nullptr;
		} runtime;
		Runtime& GetRuntimeData2() { return runtime; }
		static TES* GetSingleton()
		{
			static TES tes;
			return &tes;
		}
	};
	struct PlayerCharacter : TESObjectREFR
	{
		static PlayerCharacter* GetSingleton()
		{
			static PlayerCharacter player;
			return &player;
		}
	};
}
namespace UpscalingCamera
{
	struct World
	{
		void* rootCamera = nullptr;
		RE::NiPoint3 rootPosition;
	};
	inline World g_camera{ &g_camera, {} };
	inline World GetWorldCamera() { return g_camera; }
}
namespace logger
{
	template <class... A>
	void info(A&&...)
	{}
	int warnings = 0;
	template <class... A>
	void warn(A&&...)
	{
		++warnings;
	}
}

namespace RayTracingRelevance
{
	enum class Rays
	{
		Reflection
	};
	struct Region
	{
		bool Valid() const { return false; }
		bool Meets(const double*, const double*, std::uint32_t, Rays) const { return true; }
	};
	inline void TransformBox(const float (&)[3][3], const double*, const float*, const float*, double*, double*) {}
}

// ---- the ray tracer's memory: a mesh is built two frames after it was made, a chunk after as many as the play says ----
namespace RayTracingRT
{
	using BlasHandle = std::uint32_t;
	inline constexpr BlasHandle kInvalidBlas = UINT32_MAX;
	inline constexpr std::uint16_t kNoMaterial = 0;
	enum InstanceCategory
	{
		kCategoryCell,
		kCategoryMovable,
		kCategoryItem,
		kCategoryTree,
		kCategoryAlpha
	};
	struct Instance
	{
		BlasHandle blas = kInvalidBlas;
		const RE::BSGeometry* geometry = nullptr;  // null: a chunk (Backend::holds)
		bool atRest = false;
		double expectMin[3], expectMax[3];
		bool hasExpected = false;
	};
	inline constexpr std::uint32_t kMeshFrames = 2, kWindFrames = 7;  // (a swaying copy is made after the mesh, some per frame)
	struct Backend
	{
		std::uint32_t now = 0, chunkDelay = kMeshFrames;
		struct Blas
		{
			std::uint32_t due;
			std::uint32_t size;  // a mesh 2, a chunk 1 a shape
			bool live = true;
		};
		std::uint32_t used = 0;
		// Builds one after the other, as Backend::BuildQueued: a chunk is a frame's worth, 64 meshes are another.
		// What waits (ChunkGeometry::waits) comes after the rest.
		double chunkTurn = 1.0;
		double queueEnds = 0.0, waitingEnds = 0.0;
		std::uint32_t QueuedBuilds() const { return std::max(queueEnds, waitingEnds) > now ? 1u : 0u; }
		BlasHandle Queue(std::uint32_t a_delay, std::uint32_t a_size, double a_frames, bool a_waits = false)
		{
			const double begins = std::max({ queueEnds, a_waits ? waitingEnds : 0.0, static_cast<double>(now) });
			(a_waits ? waitingEnds : queueEnds) = begins + a_frames;
			return Make(static_cast<std::uint32_t>(begins) - now + a_delay, a_size);
		}
		bool WindAvailable() const { return true; }
		void ReleaseWindSource(std::uint32_t) {}
		std::vector<Blas> made;
		std::unordered_map<BlasHandle, std::vector<const RE::BSGeometry*>> holds;
		std::uint32_t dead = 0;  // uses of a released one
		BlasHandle Make(std::uint32_t a_delay = kMeshFrames, std::uint32_t a_size = 2)
		{
			used += a_size;
			made.push_back({ now + a_delay, a_size });
			return static_cast<BlasHandle>(made.size() - 1);
		}
		bool IsBlasBuilt(BlasHandle a_blas) const { return a_blas < made.size() && now >= made[a_blas].due; }
		bool IsAlphaTextureReady(std::uint32_t) const { return true; }
		void ReleaseBlas(BlasHandle a_blas)
		{
			if (a_blas < made.size() && std::exchange(made[a_blas].live, false))
				used -= made[a_blas].size;
		}
		void ReleaseMaterial(std::uint16_t) {}
		void SetWindCull(BlasHandle, bool) {}
		void SetWindPose(BlasHandle, float, float, float, float) {}
		bool GetWindReachBox(BlasHandle, float*, float*) const { return false; }
	};
	namespace Laps
	{
		struct State
		{
		};
		struct Session
		{
			explicit Session(State&) {}
			void End() {}
		};
		enum Kind
		{
			Read,
			Process,
			Commit
		};
		struct Scope
		{
			explicit Scope(Kind) {}
			~Scope() {}
		};
		inline float Ms(const State&, Kind) { return 0.0f; }
	}
}
namespace RayTracingSceneCore
{
	struct Part
	{
		void reset() {}
	};
	struct ChunkCell
	{
		Part current[2];
		std::vector<std::uint32_t> currentGeometries[2];
		std::vector<RayTracingRT::BlasHandle> blas;
		std::vector<std::vector<std::uint32_t>> chunkGeometries;
		std::vector<std::uint8_t> chunkTwoSided;
		bool waits = false;
	};
	struct ShapeState
	{
		RayTracingRT::BlasHandle blas = RayTracingRT::kInvalidBlas;
		bool registered = false, ready = false, shown = false, alpha = false, foliage = false;
		std::uint32_t texture = 0;
		bool windCandidate = false, windNone = false, windReady = false;
		RayTracingRT::BlasHandle windBlas = RayTracingRT::kInvalidBlas;
	};
	enum class FoliageMode
	{
		ShadowMap
	};
	struct SceneConfig
	{
	};
	inline int ToXform(const RE::NiTransform&) { return 0; }
	inline int ToSphere(const RE::NiBound&) { return 0; }
	inline RayTracingRT::Instance ChunkInstance(RayTracingRT::BlasHandle a_blas, double, double, bool) { return { a_blas }; }
	inline RayTracingRT::Instance TerrainInstance(RayTracingRT::BlasHandle a_blas, double, double) { return { a_blas }; }
}
/// A plant's leaf node: what the game's tree update moves and both passes read.
struct Leaf : RE::NiNode
{
	float timer = 47.0f, frequency = 1.0f;
};
namespace RayTracingWind
{
	struct Globals
	{
		bool valid = true;
		float fadeStart = 2000.0f, fadeEnd = 3000.0f;
	};
	inline bool Available() { return true; }
	inline bool TreeAnimsEnabled() { return true; }
	inline void SetActive(bool) {}
	struct Pose
	{
		float magnitude = 3, amplitude = 2, frequency = 1, timer = 0;
	};
	inline Globals FrameGlobals(std::uint32_t) { return {}; }
	inline RE::NiNode* LeafNodeOf(RE::BSGeometry* a_geometry) { return a_geometry ? dynamic_cast<Leaf*>(a_geometry->parent) : nullptr; }
	inline bool Evaluate(const RE::NiNode* a_node, const Globals&, Pose& o_pose)
	{
		o_pose.timer = a_node ? static_cast<const Leaf*>(a_node)->timer * 6.0f : 0.0f;
		return true;
	}
	inline void NoteEarly(const RE::NiNode*, const Pose&, std::uint32_t) {}
	inline bool ReadTimer(const RE::NiNode* a_node, float& o_timer)
	{
		o_timer = static_cast<const Leaf*>(a_node)->timer;
		return true;
	}
	inline bool WriteTimer(RE::NiNode* a_node, float a_timer)
	{
		static_cast<Leaf*>(a_node)->timer = a_timer;
		return true;
	}
	inline bool ReadFrequency(const RE::NiNode* a_node, float& o_frequency)
	{
		o_frequency = static_cast<const Leaf*>(a_node)->frequency;
		return true;
	}
}

namespace RayTracingScene
{
	inline constexpr float kCellUnits = 4096.0f;
	inline constexpr bool kCaptureLandscape = false;
	std::int64_t g_clock = 0;  // the scene's time: 1 tick = 1 us, moved by the work done
	std::int64_t Qpc() { return g_clock + g_walked; }
	double QpcMs() { return 0.001; }
	constexpr std::int64_t kShapeCost = 100, kReleaseCost = 4;
	using RayTracingSceneTable::Follow;
	Follow FollowOf(RE::TESObjectREFR* a_ref) { return a_ref->follow; }
	bool LandscapeCaptured() { return false; }
	bool PartsMove(RE::NiAVObject* a_object, int = 0) { return netimmerse_cast<RE::NiSwitchNode*>(a_object) != nullptr; }
	constexpr std::uint32_t kPlantMask = 0;
#include "types.inl"
	ObjectKind ToObjectKind(Follow a_follow) { return a_follow == Follow::Item ? ObjectKind::Item : (a_follow == Follow::Plant ? ObjectKind::Tree : ObjectKind::Movable); }

	class Scene
	{
	public:
		struct ObjectShape : RayTracingSceneCore::ShapeState
		{
			RE::NiPointer<RE::BSGeometry> geometry;
			const RE::NiAVObject* root = nullptr;
			std::uint8_t also = 0;
			RayTracingSceneTable::Why away = RayTracingSceneTable::Why::None;
			bool yields = false;
		};
#include "cell.inl"
#if LEVEL > 2
		void Update(RayTracingRT::Backend& a_backend, float a_budgetMs, std::uint32_t a_frame, float a_memoryUsed);
		void VisitWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape, std::int64_t a_deadline, bool a_allowNew, const double a_camera[3], float a_radius, bool a_sways);
#else
		void VisitWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape, std::int64_t a_deadline, bool a_allowNew, const double a_camera[3], float a_radius);
		void Update(RayTracingRT::Backend& a_backend, float a_budgetMs, std::uint32_t a_frame);
		void Update(RayTracingRT::Backend& a_backend, float a_budgetMs, std::uint32_t a_frame, float) { Update(a_backend, a_budgetMs, a_frame); }
#endif
		void UpdateWind(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNew);
		bool Gather(RayTracingRT::Backend& a_backend, Cell& a_cell, std::int64_t a_deadline);
#if LEVEL < 2
		void UpdateObjects(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNewMeshes);
#endif
		bool CaptureRef(RayTracingRT::Backend& a_backend, const RE::NiPointer<RE::TESObjectREFR>& a_ref, bool a_allowNewMeshes);
		void CaptureObjectRef(RayTracingRT::Backend& a_backend, const RE::NiPointer<RE::TESObjectREFR>& a_ref, RE::NiAVObject* a_root, ObjectKind a_kind, bool a_movedStatic,
			bool a_allowNewMeshes);
		bool CaptureResumable(Cell& a_cell, const RE::TESObjectREFR* a_ref, RE::NiAVObject* a_root, std::int64_t a_deadline);
		bool CaptureLeaf(Cell& a_cell, const RayTracingSceneWalk::Met& a_met);
		RayTracingSceneTable::Answer Meet(const RayTracingSceneWalk::Met& a_met, const RayTracingSceneTable::Kind& a_kind, std::vector<RE::NiPointer<RE::BSGeometry>>& io_left,
			std::vector<HiddenNode>& io_hidden, const RE::NiAVObject* a_root, const RE::TESObjectREFR* a_ref);
		void Leave(std::vector<RE::NiPointer<RE::BSGeometry>>& io_left, RE::BSGeometry* a_geometry, RayTracingSceneTable::Class a_class, RayTracingSceneTable::Why a_why);
		void Forget(std::vector<RE::NiPointer<RE::BSGeometry>>& io_left);
		void Settle(const RayTracingRT::Backend& a_backend, ObjectShape& a_shape, RayTracingSceneTable::Why a_away);
		void SettleAll(const RayTracingRT::Backend& a_backend, const std::vector<ObjectShape*>& a_shapes);
		void SettleBaked(Cell& a_cell, bool a_traced);
		static bool Unhidden(const std::vector<HiddenNode>& a_hidden, std::vector<std::pair<const RE::TESObjectREFR*, const RE::NiAVObject*>>* o_shown = nullptr);
		const Cell* CapturedCellOf(RE::TESObjectREFR* a_ref) const;
		bool GetInteriorBounds(double o_min[3], double o_max[3]) const;
		bool GetInteriorRect(float o_rect[4]) const;
		bool GetLoadedRect(float o_rect[4], bool a_includeRetiring) const;
		bool Validate(const Cell& a_cell) const;
		bool HasCoverage() const { return cellsReady_ > 0; }
		void CollectInstances(std::vector<RayTracingRT::Instance>& o_instances, bool a_expected) const;
		void AppendObjectInstances(const std::vector<std::unique_ptr<ObjectRef>>& a_objects, std::vector<RayTracingRT::Instance>& o_instances, bool a_expected) const;
		static void AppendShapeInstance(const ObjectShape& a_shape, RayTracingRT::InstanceCategory a_category, std::uint32_t a_refID, bool a_expected,
			std::vector<RayTracingRT::Instance>& o_instances);
		HandOffCounts HandOff(const RayTracingRT::Backend& a_backend);
		HandOffCounts HeldCounts(const RayTracingRT::Backend& a_backend) const;
		void EndFrame(RayTracingRT::Backend& a_backend);
		void Bury(Cell& a_cell);
#if TREES_ON_LONG_FRAMES
		void UpdateWindPoses(RayTracingRT::Backend& a_backend, std::uint32_t a_frame, const RayTracingRelevance::Region* a_relevance = nullptr);
		void Poses(RayTracingRT::Backend& a_backend, std::uint32_t a_frame, float) { UpdateWindPoses(a_backend, a_frame); }
#else
		void UpdateWindPoses(RayTracingRT::Backend& a_backend, std::uint32_t a_frame, bool a_keepMoving = false, float a_dt = 0.0f, bool a_learnAnyFrame = false,
			const RayTracingRelevance::Region* a_relevance = nullptr);
		void UpdateWindSharedRate();
		void Poses(RayTracingRT::Backend& a_backend, std::uint32_t a_frame, float a_dt) { UpdateWindPoses(a_backend, a_frame, true, a_dt, true); }
#endif

		// ---- stand-ins ----
		template <class Predicate>
		void RetireIf(Predicate a_predicate)
		{
			std::vector<std::unique_ptr<Cell>> keep;
			for (auto& cell : cells_)
				(a_predicate(*cell) ? retiring_ : keep).push_back(std::move(cell));
			cells_ = std::move(keep);
		}
		void ReleaseAll(RayTracingRT::Backend&) {}
		static const void* LandSignature(RE::TESObjectCELL*) { return nullptr; }
		static bool InteriorLoaded(const RE::TESObjectCELL*) { return true; }
		static bool TransformsSettled(RE::TESObjectCELL*) { return true; }
		void UpdateTerrain(RayTracingRT::Backend&, std::int64_t) {}
		void ReleaseTerrain(RayTracingRT::Backend&, Cell&) {}
		void IndexGeometry(const RE::BSGeometry*, bool) {}
		void DropRecord(const RE::BSGeometry*) {}
		void Count(const RayTracingSceneTable::Answer&) {}
		int TableState(bool = true) const { return 0; }
		static bool Sways(RE::BSGeometry* a_geometry) { return a_geometry->sways; }
		static RayTracingSceneTable::Answer Judge(RE::BSGeometry* a_geometry, const RayTracingSceneTable::Kind&, int)
		{
			return { a_geometry->cutout ? RayTracingSceneTable::Class::Cutout : RayTracingSceneTable::Class::Solid };
		}
		void DrainGraves(double)
		{
			geometryGrave_.clear();
			refGrave_.clear();
		}
		void CollectCellRefs(RE::TESObjectCELL* a_cell, std::int32_t, std::int32_t, std::vector<RE::NiPointer<RE::TESObjectREFR>>& o_refs, std::uint32_t*) const
		{
			for (auto* ref : a_cell->refs)
				o_refs.emplace_back(ref);
		}
		void TakeLoaded(std::deque<RE::NiPointer<RE::TESObjectREFR>>& io_refs)
		{
			if (!cells_.empty())
				for (auto* ref : noted)
					io_refs.emplace_back(ref);
			noted.clear();
		}
		bool AppendShape(Cell& a_cell, RE::BSTriShape* a_shape, bool)
		{
			g_clock += kShapeCost;
			a_cell.currentGeometries[0].push_back(static_cast<std::uint32_t>(a_cell.geometries.size()));
			a_cell.geometryOwner.push_back(static_cast<std::uint32_t>(a_cell.tracked.size() - 1));
			a_cell.geometryTraced.push_back(0);
			a_cell.geometries.emplace_back(a_shape);
			a_cell.AddBounds(a_shape->worldBound);
			++a_cell.shapes;
			if (a_cell.currentGeometries[0].size() >= 300)
				CloseChunk(*gatherBackend_, a_cell, 0);
			return true;
		}
		void CloseChunk(RayTracingRT::Backend& a_backend, Cell& a_cell, int a_side)
		{
			if (a_cell.currentGeometries[a_side].empty())
				return;
			a_cell.blas.push_back(a_backend.Queue(a_backend.chunkDelay, static_cast<std::uint32_t>(a_cell.currentGeometries[a_side].size()), a_backend.chunkTurn, a_cell.waits));
			auto& held = a_backend.holds[a_cell.blas.back()];
			for (const auto g : a_cell.currentGeometries[a_side])
				held.push_back(a_cell.geometries[g].get());
			a_cell.chunkGeometries.push_back(std::move(a_cell.currentGeometries[a_side]));
			a_cell.currentGeometries[a_side].clear();
			a_cell.chunkTwoSided.push_back(0);
		}
		bool CaptureOwn(RayTracingRT::Backend& a_backend, RE::BSTriShape* a_shape, const RayTracingSceneTable::Answer& a_answer, const RayTracingSceneTable::Kind&,
			RayTracingRT::InstanceCategory, const RE::TESObjectREFR*, const RE::NiAVObject* a_root, bool a_allowNewMeshes, ObjectShape& o_shape, RayTracingSceneTable::Why& o_why)
		{
			if (!a_allowNewMeshes && !meshes.contains(a_shape->mesh)) {
				o_why = RayTracingSceneTable::Why::Budget;
				return false;
			}
			g_clock += kShapeCost;
			auto& mesh = meshes[a_shape->mesh];
			if (mesh.users++ == 0)
				mesh.blas = a_backend.Queue(RayTracingRT::kMeshFrames, 2, 1.0 / 64.0);
			o_shape = ObjectShape{};
			o_shape.geometry.reset(a_shape);
			o_shape.also = a_answer.also;
			o_shape.root = a_root;
			o_shape.blas = mesh.blas;
			o_shape.alpha = a_shape->cutout;
			o_shape.windCandidate = a_shape->sways;
			RayTracingSceneTable::TheRoll().Hold(a_shape, a_answer.cls, RayTracingSceneTable::Why::Building);
			return true;
		}
		void ReleaseShape(RayTracingRT::Backend& a_backend, ObjectShape& a_shape)
		{
			g_clock += kReleaseCost;
			auto& roll = RayTracingSceneTable::TheRoll();
			if (a_shape.registered)
				roll.Untrace(a_shape.geometry.get(), RayTracingSceneTable::Why::NotSeen);
			roll.Drop(a_shape.geometry.get());
			a_shape.registered = false;
			if (a_shape.windBlas != RayTracingRT::kInvalidBlas) {
				a_backend.ReleaseBlas(a_shape.windBlas);
				windInstances_.erase(a_shape.windBlas);
			}
			if (const auto it = meshes.find(a_shape.geometry->mesh); --it->second.users == 0) {
				a_backend.ReleaseBlas(it->second.blas);
				meshes.erase(it);
			}
		}
		void ReleaseObject(RayTracingRT::Backend& a_backend, ObjectRef& a_object)
		{
			for (auto& shape : a_object.shapes)
				ReleaseShape(a_backend, shape);
			a_object.shapes.clear();
			Forget(a_object.left);
			++released;
		}
		void Release(RayTracingRT::Backend& a_backend, Cell& a_cell)
		{
			auto& roll = RayTracingSceneTable::TheRoll();
			for (const auto blas : a_cell.blas)
				a_backend.ReleaseBlas(blas);
			for (std::size_t g = 0; g < a_cell.geometries.size(); ++g) {
				if (a_cell.geometryTraced[g])
					roll.Untrace(a_cell.geometries[g].get(), RayTracingSceneTable::Why::NotSeen);
				roll.Drop(a_cell.geometries[g].get(), RayTracingSceneTable::Why::NotSeen);
			}
			Forget(a_cell.left);
			for (auto& shape : a_cell.ownShapes)
				ReleaseShape(a_backend, shape);
			a_cell.ownShapes.clear();
			Bury(a_cell);
		}
		static bool SwayActive() { return true; }
		void ReleaseWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape)
		{
			a_shape.windReady = false;
			if (a_shape.windBlas == RayTracingRT::kInvalidBlas)
				return;
			a_backend.ReleaseBlas(a_shape.windBlas);
			windInstances_.erase(a_shape.windBlas);
			a_shape.windBlas = RayTracingRT::kInvalidBlas;
		}
		/// A mesh of its own that sways, traced once it is built.
		bool AcquireWind(RayTracingRT::Backend& a_backend, ObjectShape& a_shape, bool)
		{
			++windNewInstancesThisFrame_;
			a_shape.windBlas = a_backend.Make(RayTracingRT::kWindFrames);
			windInstances_[a_shape.windBlas] = WindInstance{ a_shape.geometry, RE::NiPointer<RE::NiNode>(RayTracingWind::LeafNodeOf(a_shape.geometry.get())), UINT32_MAX };
			return true;
		}
		/// A cell is being captured anew: 0 no, else the share of it that is done (above 1: it waits to be built).
		float Anew() const
		{
#if LEVEL > 1
			for (const auto& cell : next_)
#else
			for (const auto& cell : cells_)
				if (cell->replaces)
#endif
					return !cell->gathering ? 1.5f : cell->pending.empty() ? 0.01f : std::max(0.01f, static_cast<float>(cell->cursor) / static_cast<float>(cell->pending.size()));
			return 0.0f;
		}

		std::vector<RE::TESObjectREFR*> noted;
		struct Mesh
		{
			RayTracingRT::BlasHandle blas = RayTracingRT::kInvalidBlas;
			std::uint32_t users = 0;
		};
		std::unordered_map<unsigned, Mesh> meshes;
		std::uint32_t released = 0;

		std::vector<std::unique_ptr<Cell>> cells_, retiring_;
		std::vector<std::unique_ptr<ObjectRef>> objects_, retiringObjects_;
		std::unordered_map<const RE::TESObjectREFR*, ObjectRef*> objectIndex_;
		struct Key
		{
			int kind;
		};
		std::vector<std::pair<Key, int>> meshes_;
		std::deque<RE::NiPointer<RE::TESObjectREFR>> loaded_, cellRefs_;
		std::map<const RE::TESObjectREFR*, RE::NiPointer<RE::TESObjectREFR>> actorRefs_;
		std::vector<RE::NiPointer<RE::TESObjectREFR>> checkList_;
		std::vector<RE::NiPointer<RE::BSGeometry>> geometryGrave_;
		std::vector<RE::NiPointer<RE::TESObjectREFR>> refGrave_;
		std::size_t checkCursor_ = 0, checkCell_ = 0, validationCursor_ = 0;
		std::atomic<bool> flushRequested_{ false };
		bool hold_ = false, transition_ = false, departingPending_ = false, loadGate_ = false, interiorEnabled_ = true, gatherInterior_ = false, terrain_ = false;
#if PLACE
		RayTracingArrival::Place place_ = RayTracingArrival::Place::kOnTheWay;
#else
		bool arrived_ = false;
#endif
		std::vector<const RE::TESObjectCELL*> departing_, fullyLoaded_;
		std::uint32_t departingSkipped_ = 0, cellsReady_ = 0, currentFrame_ = 0;
		std::vector<std::pair<const RE::TESObjectCELL*, std::uint32_t>> gateSeen_;
		LoadGateStats gateStats_{};
		struct Clock
		{
			void Frame() {}
		} recordClock_;
		Stats stats_{};
		WindSceneStats windStats_{};
		mutable FrameTimes times_{};
		RayTracingRT::Backend* gatherBackend_ = nullptr;
		std::vector<ObjectShape*> settling_;
		std::uint32_t leafIndex_ = 0, leafSkip_ = 0;
		bool gatherAborted_ = false;
		std::int64_t gatherDeadline_ = 0;
		const RE::TESObjectREFR* gatherRef_ = nullptr;
		const RE::NiAVObject* gatherRoot_ = nullptr;
		RayTracingSceneTable::Why captureWhy_ = RayTracingSceneTable::Why::BadData;
		std::unordered_map<RayTracingRT::BlasHandle, WindInstance> windInstances_;
		struct WindSource
		{
			std::uint32_t source;
		};
		std::map<int, WindSource> windSources_;
		bool windWasOn_ = false;
		std::uint32_t windNewSourcesThisFrame_ = 0, windNewInstancesThisFrame_ = 0, windPauseUntil_ = 0;
		std::uint32_t windPoseStatsFrame_ = UINT32_MAX, windCulled_ = 0;
		static constexpr std::uint32_t kCullAfterFrames = 8;
	};
}
namespace RayTracingSceneCore
{
	inline void AppendShapeInstance(const RayTracingScene::Scene::ObjectShape& a_shape, RayTracingRT::InstanceCategory, int, std::uint32_t, bool, int, const char*,
		std::vector<RayTracingRT::Instance>& o_instances)
	{
		// (as SceneCore.cpp's)
		if (!a_shape.shown || (a_shape.alpha && !a_shape.ready))
			return;
		const bool wind = a_shape.windReady && a_shape.windBlas != RayTracingRT::kInvalidBlas;
		o_instances.push_back({ wind ? a_shape.windBlas : a_shape.blas, a_shape.geometry.get(), a_shape.windCandidate && !wind });
	}
}
namespace RayTracingScene
{
#include "functions.inl"
}

using namespace RayTracingScene;
namespace
{
	int g_failures = 0, g_cases = 0, g_seeds = 40;
#if LEVEL > 0
	const std::uint32_t kApartReal = RayTracingStaticMerge::kApartStatics;  // (the plays set it to 1: main)
#endif
	constexpr std::uint32_t kEnd = 2600;

	enum Do
	{
		kArriveStatics,   // n statics get their 3D
		kArriveMovables,  // n doors / items
		kShowLatePart,    // a hidden part of a late static shows
		kHideStatic,      // a static is hidden by the game
		kShowStatic,      // ... and shown again
		kNew3D,           // a static gets other 3D
		kDisable,
		kEnable,
		kLeave,           // (outdoors) the cell leaves the grid
		kReturn,
		kRoom,            // the memory budget from now on (0: none)
		kCost,            // what the walk over the scene takes from now on (Case::walkCost)
		kCamera,          // the camera goes to x = n: plants leave the sway radius, or stand in the ring where only what sways goes on
	};
	struct Act
	{
		std::uint32_t frame;  // UINT32_MAX: once the cell is being captured anew and `share` of it is done
		Do what;
		std::uint32_t n = 1;
		float share = 0.0f;
	};
	struct Case
	{
		std::string name;
		bool interior = true, late = true, longFrames = true;
		std::uint32_t noContextFrom = 0, pauseFrom = 0;
		std::uint32_t heldUntil = 0;     // the loading screen stays
		std::uint32_t holdFrom = 0, holdTo = 0;  // a hand-off is held in the middle of the game
		std::uint32_t chunkDelay = 2;    // frames until a chunk is built (55c: tens)
		double chunkTurn = 1.0;          // frames a chunk takes of the build queue (3: as many as the end of a capture closes at once: a full one, and one of each side)
		std::uint32_t trickle = 0;       // one static more every so many frames from frame 400 on
		bool trickleOn = false;          // ... to the end: past the last merge
		std::vector<Act> acts;
		std::uint32_t captures = 2;      // captured anew at most so often
		std::uint32_t seed = 0;          // random acts
		std::uint32_t meshes = 0;        // odd: a mesh for each shape (the random plays: by their seed)
		std::uint32_t moreOwn = 4;       // statics that may keep instances of their own
		std::uint32_t walkCost = 0;      // us each time a reference is asked: 1 uses up the budget of a frame before anything is captured
		std::uint32_t walk = 0;          // the world of cells, one step every so many frames until frame kEnd - 900
		std::uint32_t room = 0;          // the memory budget
		std::uint32_t mesh = RayTracingRT::kMeshFrames;  // frames more than in the play without a capture anew that are nobody's fault
	};
	struct Shape : RE::BSTriShape
	{
		std::uint32_t gap = 0, since = 0;     // frames without a representative; the frame it began to be drawn
		std::vector<std::uint32_t> longest;  // the longest gap of each time it was drawn
		bool drawn = false, sampled = false, had = false;
		std::uint32_t standing = 0, standingFrame = 0;  // its representatives in a frame
		void Stand(std::uint32_t a_frame)
		{
			standing = standingFrame == a_frame ? standing + 1 : 1;
			standingFrame = a_frame;
		}
	};
	struct Result
	{
		std::vector<Act> acts;                 // with the frames they were done in
		std::vector<std::vector<std::uint32_t>> longest;  // per shape, in the order they were made: Shape::longest
		std::vector<float> memory;             // the share of the memory budget in use, per frame
		std::string bad;
		std::uint32_t inChunks = 0, recaptures = 0;
		std::uint32_t relieved = 0;  // the frame a new capture took over for the first time
		std::size_t instances = 0;
	};

	float Distance(const Shape& a_shape)
	{
		const auto& eye = UpscalingCamera::g_camera.rootPosition;
		const auto& bound = a_shape.worldBound;
		return std::hypot(bound.center.x - eye.x, bound.center.y - eye.y, bound.center.z - eye.z) - bound.radius;
	}

	/// a_anew false: no cell is ever captured anew. a_memory: the share in use as it was in another run (memory is then as short, in the same frames, for
	/// both; that it is never a capture anew that makes it short is judged by itself).
	Result Run(const Case& a_case, const std::vector<Act>& a_acts, bool a_anew, const std::vector<std::vector<std::uint32_t>>* a_reference, const std::vector<float>* a_memory = nullptr)
	{
		Result result;
		g_clock = 0;
		g_walk = a_case.walkCost;
		RayTracingRT::Backend backend;
		backend.chunkDelay = a_case.chunkDelay;
		backend.chunkTurn = a_case.chunkTurn;
		auto owner = std::make_unique<Scene>();
		auto& scene = *owner;
		constexpr std::uint32_t kStatics = 900, kMovables = 40, kPlants = 12;
		std::vector<std::unique_ptr<RE::NiAVObject>> nodes;
		std::vector<std::unique_ptr<Shape>> shapes;
		std::vector<std::unique_ptr<RE::TESObjectREFR>> refs;
		std::vector<Leaf*> leaves;
		std::set<const RE::TESObjectREFR*> apart;  // come and go, or have moving parts
		const bool walking = a_case.walk > 0;
		constexpr int kWorld = 9, kLoaded = 5;
		std::vector<std::unique_ptr<RE::TESObjectCELL>> world;
		for (int i = 0; i < (walking ? kWorld * kWorld : 1); ++i) {
			world.push_back(std::make_unique<RE::TESObjectCELL>());
			world.back()->interior = a_case.interior;
			world.back()->cx = i / kWorld;
			world.back()->cy = i % kWorld;
			world.back()->attached = !walking;
		}
		auto& cell = *world[0];
		RE::Grid grid{ walking ? static_cast<std::uint32_t>(kLoaded) : 1u, { &cell } };
		RE::TES::GetSingleton()->interiorCell = a_case.interior ? &cell : nullptr;
		RE::TES::GetSingleton()->gridCells = a_case.interior ? nullptr : &grid;
		bool away = false;
		std::uint32_t room = a_case.room;
		// Meshes are shared (every 40th static has the same) in every other random play. In the ones where memory runs short they are not: without a capture anew
		// hundreds of own instances keep the shared meshes in memory, and what arrives with no memory left would find its mesh there; that is no delay of ours.
		const bool ownMeshes = (a_case.seed ? a_case.seed : a_case.meshes) % 2 != 0;
		scene.hold_ = scene.transition_ = a_case.heldUntil > 0;
		const std::uint32_t faults = RayTracingSceneTable::TheRoll().Faults();
		// A static: two solid parts, every third also a cut-out, every eighth a part that is hidden at first, some of the cut-outs sway.
		const auto load = [&](RE::TESObjectREFR* a_ref) {
			std::unique_ptr<RE::NiNode> root;
			if (a_ref->follow == Follow::Plant)
				root = std::make_unique<Leaf>();
			else if (a_ref->follow == Follow::Baked && a_ref->id % 50 == 7) {  // a switch node: moving parts
				auto node = std::make_unique<RE::NiSwitchNode>();
				node->index = -1;
				root = std::move(node);
				apart.insert(a_ref);
			} else
				root = std::make_unique<RE::NiNode>();
			const auto part = [&](unsigned a_mesh, bool a_cutout, bool a_sways, bool a_hidden) {
				auto shape = std::make_unique<Shape>();
				shape->worldBound = { { static_cast<float>(a_ref->id % 60) * 50.0f - 1500.0f, static_cast<float>(a_ref->id / 60) * 50.0f - 1200.0f, 300.0f }, 40.0f };
				shape->mesh = ownMeshes ? 1000000 + static_cast<unsigned>(shapes.size()) : a_mesh;
				shape->cutout = a_cutout;
				shape->sways = a_sways;
				shape->flags = a_hidden ? 1u : 0u;
				root->Attach(shape.get());
				shapes.push_back(std::move(shape));
			};
			const unsigned kind = a_ref->id % 40;
			part(kind * 4, false, a_ref->follow == Follow::Plant, false);
			if (a_ref->follow == Follow::Baked) {
				part(kind * 4 + 1, false, false, false);
				if (a_ref->id % 3 == 0)
					part(kind * 4 + 2, true, a_ref->id % 9 == 0, false);
				if (a_ref->id % 8 == 0)
					part(1000 + a_ref->id, false, false, true);
			}
			if (auto* leaf = dynamic_cast<Leaf*>(root.get()))
				leaves.push_back(leaf);
			a_ref->root = root.get();
			nodes.push_back(std::move(root));
			scene.noted.push_back(a_ref);
		};
		const auto add = [&](Follow a_follow, RE::TESObjectCELL* a_cell = nullptr) {
			auto ref = std::make_unique<RE::TESObjectREFR>();
			ref->follow = a_follow;
			ref->cell = a_cell ? a_cell : &cell;
			if (walking && !a_cell)  // in one of the loaded cells
				ref->cell = grid.all[refs.size() * 7 % grid.all.size()];
			ref->id = static_cast<std::uint32_t>(refs.size());
			ref->cell->refs.push_back(ref.get());
			refs.push_back(std::move(ref));
			return refs.back().get();
		};
		constexpr std::uint32_t kCellStatics = 24, kCellMovables = 6, kCellPlants = 2;
		for (auto& c : world) {
			for (std::uint32_t i = 0; i < (walking ? kCellStatics : kStatics); ++i)
				add(Follow::Baked, c.get());
			for (std::uint32_t i = 0; i < (walking ? kCellMovables : kMovables); ++i)
				add(i % 2 ? Follow::Movable : Follow::Item, c.get());
			for (std::uint32_t i = 0; i < (walking ? kCellPlants : kPlants); ++i)
				add(Follow::Plant, c.get());
		}
		std::deque<RE::TESObjectREFR*> arriving;
		// The loaded cells around (a_x, a_y). One that enters has two thirds of its 3D at once, the rest comes over the next frames; one that leaves loses it.
		const auto stand = [&](int a_x, int a_y) {
			grid.all.clear();
			for (int x = a_x - kLoaded / 2; x <= a_x + kLoaded / 2; ++x)
				for (int y = a_y - kLoaded / 2; y <= a_y + kLoaded / 2; ++y)
					grid.all.push_back(world[static_cast<std::size_t>(x * kWorld + y)].get());
			for (auto& c : world) {
				const bool in = std::find(grid.all.begin(), grid.all.end(), c.get()) != grid.all.end();
				if (std::exchange(c->attached, in) == in)
					continue;
				c->stood = 0;
				for (auto* ref : c->refs) {
					apart.erase(ref);
					if (!in)
						ref->root = nullptr;
					else if (ref->id % 3 && !ref->disabled)
						load(ref);
					else if (!ref->disabled)
						arriving.push_back(ref);
				}
			}
			std::erase_if(arriving, [](const auto* a_ref) { return !a_ref->cell->attached; });
		};
		const std::vector<std::pair<int, int>> path{ { 2, 2 }, { 3, 2 }, { 4, 2 }, { 4, 3 }, { 4, 4 }, { 5, 5 }, { 6, 5 }, { 5, 5 }, { 4, 5 }, { 3, 4 }, { 2, 4 }, { 2, 3 }, { 3, 3 }, { 4, 4 }, { 5, 3 }, { 6, 2 }, { 6, 3 }, { 6, 4 } };
		std::size_t step = 0;
		std::size_t next = walking ? refs.size() : 0;
		if (!a_case.late && !walking)
			for (; next < refs.size(); ++next)
				load(refs[next].get());
		const std::size_t placed = refs.size();
		// Acts take the statics from the front (collected early in a capture) and from the back in turn.
		std::uint32_t taken = 0, showed = 0;
		std::vector<RE::TESObjectREFR*> hidden, disabled;
		const auto aStatic = [&](std::uint32_t a_every) {
			for (;;) {
				const std::uint32_t k = taken++;
				auto* ref = refs[walking ? k * 37 % placed : (k % 2 ? kStatics - 1 - k / 2 * 5 % 400 : k / 2 * 5 % 400) / a_every * a_every].get();
				if (ref->root && ref->follow == Follow::Baked && !ref->disabled && std::find(hidden.begin(), hidden.end(), ref) == hidden.end())
					return ref;
			}
		};
		// The scene has met this 3D: only then can it know that a part of it came or went. (One hidden or shown while it still waits among the arrivals is
		// simply as it is when it is taken.)
		const auto met = [&](const RE::TESObjectREFR* a_ref) {
			const auto object = scene.objectIndex_.find(a_ref);
			const auto tracked = scene.trackedRefs_.find(a_ref);
			return (object != scene.objectIndex_.end() && object->second->root == a_ref->root) ||
			       (tracked != scene.trackedRefs_.end() && tracked->second.baked && tracked->second.root == a_ref->root);
		};
		const auto act = [&](const Act& a_act) {
			switch (a_act.what) {
			case kArriveStatics:
			case kArriveMovables:
				for (std::uint32_t i = 0; i < a_act.n; ++i)
					load(add(a_act.what == kArriveStatics ? Follow::Baked : i % 2 ? Follow::Movable : Follow::Item));
				break;
			case kShowLatePart:
				{
					const std::uint32_t k = showed++;
					auto* ref = refs[walking ? k * 40 % placed / 8 * 8 : (k % 2 ? 112 - k % 50 : k) * 8].get();
					if (ref->root && ref->follow == Follow::Baked && !ref->disabled) {
						auto* part = ref->root->AsNode()->children.back().object;
						part->flags = 0;
						if (met(ref))
							apart.insert(ref);
					}
					break;
				}
			case kHideStatic:
				{
					auto* ref = aStatic(1);
					ref->root->flags = 1;
					hidden.push_back(ref);
					if (met(ref))
						apart.insert(ref);
					break;
				}
			case kShowStatic:
				std::erase_if(hidden, [](const auto* a_ref) { return !a_ref->root; });
				if (!hidden.empty()) {
					hidden.front()->root->flags = 0;
					hidden.erase(hidden.begin());
				}
				break;
			case kNew3D:
				{
					auto* ref = aStatic(1);
					apart.erase(ref);
					load(ref);
					break;
				}
			case kDisable:
				disabled.push_back(aStatic(1));
				disabled.back()->disabled = true;
				break;
			case kEnable:
				if (!disabled.empty()) {
					disabled.front()->disabled = false;
					apart.erase(disabled.front());
					if (disabled.front()->cell->attached)
						load(disabled.front());
					disabled.erase(disabled.begin());
				}
				break;
			case kLeave:
				away = true;
				cell.attached = false;
				cell.stood = 0;
				grid.all[0] = nullptr;
				break;
			case kReturn:
				away = false;
				cell.attached = true;
				grid.all[0] = &cell;
				for (auto& ref : refs)  // loaded again: other 3D
					if (ref->root && !ref->disabled) {
						apart.erase(ref.get());
						load(ref.get());
					}
				hidden.clear();
				break;
			case kRoom:
				room = a_act.n;
				break;
			case kCost:
				g_walk = a_act.n;
				break;
			case kCamera:
				UpscalingCamera::g_camera.rootPosition = { static_cast<float>(a_act.n), 0.0f, 0.0f };
				break;
			}
		};
		const auto givenUp = [&]() -> std::uint32_t {
#if LEVEL > 2
			return scene.stats_.anewGivenUp;
#else
			return 0;
#endif
		};
		std::vector<Act> waiting = a_acts;
		std::mt19937 random(a_case.seed);
		std::uint32_t torn = 0, still = 0, noEarly = 0, twice = 0, twiceMost = 0, rest = 0, deadUses = 0, stood = 0, late = 0, lateMost = 0;
		std::int64_t releaseMost = 0, workMost = 0;
		std::uint32_t lost = 0, overFrames = 0, overAnew = 0, stuckMost = 0, first = 0, beyond = 0, crowded = 0;
		std::map<const void*, std::uint32_t> anewSince;
		float lastTimer = 0.0f;
		std::vector<RayTracingRT::Instance> instances;
		const auto as = [](const RE::BSGeometry* a_geometry) { return static_cast<Shape*>(const_cast<RE::BSGeometry*>(a_geometry)); };
		for (std::uint32_t frame = 1; frame <= kEnd; ++frame) {
			backend.now = frame;
			// ---- the game's update ----
			const bool paused = a_case.pauseFrom && frame >= a_case.pauseFrom;
			const float dt = a_case.longFrames ? (frame % 5 == 0 ? 0.033f : 0.036f + 0.001f * static_cast<float>(frame % 6)) : 0.028f;
			for (int n = 0; frame > 45 && n < 50 && next < placed; ++n)
				load(refs[next++].get());
			if (walking && (frame == 1 || (frame % a_case.walk == 0 && frame < kEnd - 900))) {
				stand(path[step % path.size()].first, path[step % path.size()].second);
				++step;
			}
			for (int n = 0; n < 3 && !arriving.empty(); ++n) {
				load(arriving.front());
				arriving.pop_front();
			}
			if (a_case.trickle && frame > 400 && frame % a_case.trickle == 0 && (a_case.trickleOn || frame < kEnd - 700))
				act({ frame, kArriveStatics });
			const float anew = scene.Anew();
			for (std::size_t i = 0; i < waiting.size();)
				if (waiting[i].frame == frame || (waiting[i].frame == UINT32_MAX && anew > 0.0f && anew >= waiting[i].share)) {
					act(waiting[i]);
					result.acts.push_back(waiting[i]);
					result.acts.back().frame = frame;
					waiting.erase(waiting.begin() + static_cast<std::ptrdiff_t>(i));
				} else
					++i;
			if (a_case.seed && a_anew && frame > 200 && frame < kEnd - 900 && random() % (anew > 0.0f ? 6 : 40) == 0) {
				Act chosen{ frame, static_cast<Do>(random() % 8), 1 + random() % 6 };
				if (random() % 12 == 0 && ownMeshes && frame < kEnd - 1400 && givenUp() < 2)  // memory runs short in the middle of a capture anew, or is there again
					chosen = { frame, kRoom, room == 0 && anew > 0.0f ? backend.used + backend.used / 9 + 40 : 0u };
				else if (random() % 12 == 0)
					chosen = { frame, kCamera, std::array{ 0u, 2500u, 3700u, 5000u }[random() % 4] };
				if (a_case.walkCost && frame < kEnd - 1400 && random() % 4 == 0)
					chosen = { frame, kCost, std::array{ 0u, 1u, 3u }[random() % 3] };
				act(chosen);
				result.acts.push_back(chosen);
			}
			if (a_case.seed && frame == kEnd - 1400)
				room = 0, g_walk = a_case.walkCost;  // there is memory and time again in the end
			if (!paused && (dt < 0.035f || TREES_ON_LONG_FRAMES))
				for (auto* leaf : leaves)
					leaf->timer += dt;
			if (a_case.holdFrom == frame && frame)
				scene.hold_ = scene.transition_ = true;
			if ((a_case.heldUntil == frame || a_case.holdTo == frame) && frame) {
				scene.HandOff(backend);
				scene.hold_ = scene.transition_ = false;
			}
			// ---- frame start, before anything is drawn ----
			float interiorRect[4]{};
			const bool context = !a_case.noContextFrom || frame < a_case.noContextFrom;
			const bool early = (a_case.interior ? EARLY_INDOORS(scene, interiorRect) : true) && context;
			noEarly += stood && frame > stood && !away && !early ? 1u : 0u;
			if (early)
				scene.Poses(backend, frame, paused ? 0.0f : dt);
			// ---- shadow maps and depth prepass; our work; the opaque pass ----
			std::vector<float> depth;
			for (auto* leaf : leaves)
				depth.push_back(leaf->timer);
			if (!a_anew)
				for (auto& c : scene.cells_)
					c->completedFrame = frame;
#if LEVEL > 1
			std::map<const void*, std::size_t> done;
			for (const auto& c : scene.next_)
				done[c.get()] = c->cursor * 100 + c->shapeSkip;
			const bool queued = backend.QueuedBuilds() > 0;
			std::set<const RE::TESObjectREFR*> came(scene.noted.begin(), scene.noted.end());  // (what a hidden or shown part adds later in the update is the next frame's)
			for (const auto& ref : scene.loaded_)
				came.insert(ref.get());
			const std::uint32_t begun = scene.stats_.recaptures;
#endif
			const auto workFrom = g_clock;
			const float used = a_memory ? (*a_memory)[frame - 1] : room ? static_cast<float>(backend.used) / static_cast<float>(room) : 0.0f;
			result.memory.push_back(used);
			const bool over = used > 1.0f;
			scene.Update(backend, over ? 0.0f : 1.0f, frame, used);
			overFrames += over ? 1u : 0u;
#if LEVEL > 1
			const bool waits = queued || std::any_of(scene.loaded_.begin(), scene.loaded_.end(), [&](const auto& a_ref) { return came.contains(a_ref.get()); }) || !scene.cellRefs_.empty() || std::any_of(scene.cells_.begin(), scene.cells_.end(), [&](const auto& a_cell) {
				return a_cell->gathering && frame - a_cell->seenFrame >= (scene.hold_ ? 3u : kSettleFrames);
			});
			const bool wentOn = std::any_of(scene.next_.begin(), scene.next_.end(), [&](const auto& a_cell) { return a_cell->cursor * 100 + a_cell->shapeSkip > done[a_cell.get()]; });
			first += waits && wentOn ? 1u : 0u;
			// Something arrived: a capture anew has what is left of the budget (1000 us and the shape it was at), nothing beyond.
			beyond += wentOn && scene.times_.objectsCaptured > 0 && g_clock - workFrom > 1200 ? 1u : 0u;
			crowded += used > 0.9f && scene.stats_.recaptures > begun ? 1u : 0u;
#endif
			overAnew += over && scene.Anew() > 0.0f ? 1u : 0u;
			if (!result.relieved && scene.stats_.recaptures && anew > 0.0f && scene.Anew() == 0.0f)
				result.relieved = frame;
			workMost = std::max(workMost, g_clock - workFrom);
			g_clock += 10000;
			scene.Poses(backend, frame, paused ? 0.0f : dt);
			std::uint32_t moved = 0;
			for (std::size_t i = 0; i < leaves.size(); ++i)
				moved += leaves[i]->timer != depth[i] ? 1u : 0u;
			torn += moved ? 1u : 0u;
			if (!leaves.empty() && frame > 700) {
				still += leaves[0]->timer == lastTimer && !paused ? 1u : 0u;
				lastTimer = leaves[0]->timer;
			}
			// ---- who stands for whom ----
			scene.CollectInstances(instances, false);
			std::uint32_t resting = 0;
			for (const auto& instance : instances) {
				deadUses += backend.made[instance.blas].live ? 0u : 1u;
				if (instance.geometry) {
					auto* shape = as(instance.geometry);
					shape->Stand(frame);
					if (shape->sways && Distance(*shape) > (RayTracingWind::Globals{}.fadeEnd + Scene::kWindRadiusMargin) * Scene::kWindReleaseScale + Scene::kWindRadiusMargin)
						shape->sampled = false;  // it does not move out there
					else if (instance.atRest)
						resting += shape->sampled ? 1u : 0u;
					else if (shape->sways)
						shape->sampled = true;
				} else
					for (const auto* geometry : backend.holds[instance.blas])
						as(geometry)->Stand(frame);
			}
			rest += resting;
			if (!stood && scene.HasCoverage())
				stood = frame;
			for (const auto& c : scene.cells_)
				if (c->shown && !c->cell->stood)
					c->cell->stood = frame;
			// The place stands: nothing is being captured for the first time, and nothing waits.
			const bool calm = stood && !scene.hold_ && !over && scene.loaded_.size() < 3 && scene.cellRefs_.empty() &&
			                  std::none_of(scene.cells_.begin(), scene.cells_.end(), [](const auto& a_cell) { return a_cell->gathering; });
#if LEVEL > 1
			for (const auto& c : scene.next_)
				stuckMost = std::max(stuckMost, frame - anewSince.try_emplace(c.get(), frame).first->second);
			std::erase_if(anewSince, [&](const auto& a_entry) { return std::none_of(scene.next_.begin(), scene.next_.end(), [&](const auto& a_cell) { return a_cell.get() == a_entry.first; }); });
#endif
			std::uint32_t doubled = 0;
			for (auto& ref : refs) {
				if (!ref->root)
					continue;
				for (auto& child : ref->root->AsNode()->children) {
					auto& shape = *static_cast<Shape*>(child.object);
					const bool draws = ref->cell->attached && !ref->disabled && !(ref->root->flags & 1u) && !(shape.flags & 1u);
					if (!draws) {
						shape.drawn = shape.sampled = shape.had = false;
						shape.gap = 0;
						continue;
					}
					if (!shape.drawn) {
						shape.since = frame;
						shape.longest.push_back(0);
					}
					shape.drawn = true;
					const std::uint32_t n = shape.standingFrame == frame ? shape.standing : 0u;
					doubled += n > 1 ? 1u : 0u;
					lost += shape.had && !n ? 1u : 0u;
					shape.had = n > 0;
					// (With no memory left nothing new is made, in either run: such frames are nobody's delay. That no capture anew is under way then, and that
					// what has a representative keeps it, is judged by itself.)
					shape.gap = n ? 0u : shape.gap + (over ? 0u : 1u);
					shape.longest.back() = std::max(shape.longest.back(), shape.gap);
					// An own instance is there within the frames it takes to build (six statics at once: three frames of capturing, then the builds), whoever is being captured anew.
					if (n == 0 && calm && ref->cell->stood && shape.since > ref->cell->stood + 60 && shape.gap > 8) {
						late += shape.gap == 9 ? 1u : 0u;
						lateMost = std::max(lateMost, shape.gap);
					}
				}
			}
			twice += doubled ? 1u : 0u;
			twiceMost = std::max(twiceMost, doubled);
			const auto before = g_clock;
			scene.EndFrame(backend);
			if (!away && !walking)  // (a cell that leaves the grid goes whole, as before)
				releaseMost = std::max(releaseMost, g_clock - before);
			else if (away)
				stood = 0;  // a place anew when it comes back
		}
		for (const auto& c : scene.cells_)
			result.inChunks += static_cast<std::uint32_t>(c->geometries.size());
		UpscalingCamera::g_camera.rootPosition = {};
		result.recaptures = scene.stats_.recaptures;
		result.instances = instances.size();
		for (const auto& shape : shapes)
			result.longest.push_back(shape->longest);
		// Everything let go of: the roll (one for all plays) is empty again.
		const auto letGo = [&] {
			for (auto* list : { &scene.cells_, &scene.retiring_
#if LEVEL > 1
					 , &scene.next_
#endif
				 })
				for (auto& c : *list)
					scene.Release(backend, *c);
			for (auto* list : { &scene.objects_, &scene.retiringObjects_
#if LEVEL > 1
					 , &scene.leaving_
#endif
				 })
				for (auto& object : *list)
					scene.ReleaseObject(backend, *object);
			return RayTracingSceneTable::TheRoll().Size();
		};
		if (!a_anew) {
			letGo();
			return result;
		}
		auto& bad = result.bad;
		if (torn)
			bad += std::format(" leaves differ between the two passes in {} frames;", torn);
		if (still)
			bad += std::format(" leaves stand still in {} frames;", still);
		if (rest)
			bad += std::format(" a swaying shape is at rest again {} times;", rest);
		if (twice)
			bad += std::format(" S1: a shape has two representatives in {} frames (up to {});", twice, twiceMost);
		if (lost)
			bad += std::format(" S1: a shape lost its representative {} times;", lost);
		if (workMost > 1700)
			bad += std::format(" {} us of capturing in one frame;", workMost);
		if (late)
			bad += std::format(" S1: {} shapes without one after they were to be there (up to {} frames);", late, lateMost);
		// (Not where the walk costs: without a capture anew a changed cell stays marked, its references are asked no more, and every frame has more time left.
		// The order itself is judged in every play: `first`.)
		if (a_reference && !a_case.walkCost) {
			std::uint32_t worse = 0, most = 0;
			for (std::size_t i = 0; i < std::min(result.longest.size(), a_reference->size()); ++i)
				for (std::size_t k = 0; k < std::min(result.longest[i].size(), (*a_reference)[i].size()); ++k)
					if (const auto with = result.longest[i][k], without = (*a_reference)[i][k]; with > without + a_case.mesh) {
						++worse;
						most = std::max(most, with - without);
					}
			if (worse)
				bad += std::format(" S1: {} shapes without one for longer than if no cell were captured anew (up to {} frames more);", worse, most);
		}
		if (first)
			bad += std::format(" S3: a capture anew went on in {} frames although something else waited;", first);
		if (beyond)
			bad += std::format(" S3: a capture anew went beyond the budget in {} frames with arrivals;", beyond);
		if (LEVEL > 2 && crowded)
			bad += std::format(" {} captures anew begun without room;", crowded);
		if (deadUses)
			bad += std::format(" released memory traced {} times;", deadUses);
		if (!a_case.noContextFrom && !a_case.heldUntil && noEarly)
			bad += std::format(" no frame-start step in {} frames;", noEarly);
		if (stuckMost > 1000)
			bad += std::format(" a capture anew under way for {} frames;", stuckMost);
		if (LEVEL > 2 && overAnew)
			bad += std::format(" memory ran out with a capture anew under way in {} frames;", overAnew);
		if (a_case.room && scene.Anew() > 0.0f)
			bad += " a capture anew is still there in the end;";
		if (!a_case.walk && result.recaptures > a_case.captures)
			bad += std::format(" captured anew {} times;", result.recaptures);
		if (RayTracingSceneTable::TheRoll().Faults() != faults)
			bad += std::format(" the roll's calls do not fit: {};", RayTracingSceneTable::TheRoll().Faults() - faults);
		if (releaseMost > 1500)
			bad += std::format(" {} us of releasing in one frame;", releaseMost);
		// In the end: what is drawn and never came and went is in the chunks; own instances are the cut-outs', the movables' and what is apart for good.
		std::size_t statics = 0, solids = 0, others = 0;
		for (const auto& ref : refs) {
			if (!ref->root || ref->disabled || !ref->cell->attached)
				continue;
			statics += ref->follow == Follow::Baked ? 1 : 0;
			for (const auto& child : ref->root->AsNode()->children) {
				const auto& shape = *static_cast<const Shape*>(child.object);
				(ref->follow == Follow::Baked && !shape.cutout && !apart.contains(ref.get()) ? solids : others) += shape.flags & 1u ? 0 : 1;
			}
		}
		const std::size_t mayStay = static_cast<std::size_t>(a_case.moreOwn) * 4 + 12;
		bool retries = false;  // a cell whose captures anew were given up so late that the next is still to come
#if LEVEL > 2
		for (const auto& c : scene.cells_)
			retries = retries || (c->givenUp && c->lastTry + (RayTracingStaticMerge::kSettledFrames << std::min(c->givenUp, RayTracingStaticMerge::kMostDoublings)) + 600 > kEnd);
#endif
		if (!a_case.room && !retries && result.inChunks + mayStay < solids)
			bad += std::format(" {} of {} solid parts in the chunks;", result.inChunks, solids);
		if (!a_case.room && !retries && result.instances > others + 20 + scene.cells_.size() + mayStay)
			bad += std::format(" {} instances ({} needed);", result.instances, others);
#if LEVEL > 1
		const auto& stats = scene.stats_;
		if (stats.staticsApart != stats.staticsWaiting + stats.staticsStaying + stats.staticsForGood)
			bad += " the counts of the statics do not add up;";
		if (!a_case.trickleOn && a_case.trickle && a_case.trickle < RayTracingStaticMerge::kQuietFrames && stats.staticsStaying > 0)
			bad += " the merges are used up while the arrivals go on;";
		std::uint32_t merged = 0;
		for (const auto* ref : apart)
			merged += !ref->disabled && ref->root && ref->cell->attached && !scene.objectIndex_.contains(ref) ? 1u : 0u;
		if (merged && !a_case.room)
			bad += std::format(" {} statics that come and go or have moving parts have no instances of their own;", merged);
		if ((a_case.trickleOn && stats.staticsStaying == 0) || (!a_case.seed && !a_case.room && stats.staticsWaiting > 0))
			bad += std::format(" {} statics are said to stay past the last merge, {} to wait;", stats.staticsStaying, stats.staticsWaiting);
#	if LEVEL < 3
		if (stats.reliefsForced)
			bad += std::format(" {} cells took over before everything was ready;", stats.reliefsForced);
#	else
		const bool plenty = !a_case.room && !a_case.seed && std::none_of(a_acts.begin(), a_acts.end(), [](const Act& a_act) { return a_act.what == kRoom; });
		if (plenty && stats.anewGivenUp)
			bad += std::format(" {} captures anew given up without need;", stats.anewGivenUp);
#	endif
#endif
		if (const auto left = letGo())
			bad += std::format(" {} shapes left in the roll;", left);
		return result;
	}

	/// The frame a new capture takes over for the first time.
	std::uint32_t Relieved(const Case& a_case) { return Run(a_case, a_case.acts, true, nullptr).relieved; }

	void Play(const Case& a_case)
	{
		++g_cases;
		const Result reference = [&] {
			// First as it is, to learn when its acts happen; then the same acts in the same frames without a capture anew; then judged.
			const Result first = Run(a_case, a_case.acts, true, nullptr);
			Case quiet = a_case;
			quiet.seed = 0;
			quiet.meshes = a_case.seed ? a_case.seed : a_case.meshes;
			return Run(quiet, first.acts, false, nullptr, &first.memory);
		}();
		const Result result = Run(a_case, a_case.acts, true, &reference.longest);
		g_failures += result.bad.empty() ? 0 : 1;
		if (!result.bad.empty() || !a_case.seed)
			std::printf("%s  %-74s chunk shapes %4u, instances %4zu, captured anew %u%s\n", result.bad.empty() ? "ok  " : "FAIL", a_case.name.c_str(), result.inChunks, result.instances,
				result.recaptures, result.bad.empty() ? "" : (" |" + result.bad).c_str());
	}

#if LEVEL > 1
	/// A way into a place. Times in frames after the loading screen opened; 0: it does not happen.
	struct Way
	{
		std::string name;
		bool interior = true;
		std::uint32_t event = 0;              // the cells' fully-loaded events, on the main thread: the plugin's step runs at once
		std::uint32_t first3D = 1, last3D = 2;  // the statics get their 3D between
		std::uint32_t there = 0;              // the teleport's end / the post-load-game message
		RayTracingArrival::From from = RayTracingArrival::From::kSaveLoad;
		std::uint32_t closes = 0;             // the loading screen, when nothing was there to hold it
		std::uint32_t rounds = 1000;          // the preparation is cut off after so many (its time limit)
		std::uint32_t lateOnes = 0;           // statics that get their 3D 50 frames into the game, in one cell
		std::uint32_t chunkDelay = 2;
	};

	void Arrive(const Way& a_way)
	{
		++g_cases;
		namespace Gate = RayTracingArrival;
		RayTracingStaticMerge::kApartStatics = kApartReal;
		g_clock = 0;
		g_walk = 0;
		RayTracingRT::Backend backend;
		backend.chunkDelay = a_way.chunkDelay;
		auto owner = std::make_unique<Scene>();
		auto& scene = *owner;
		const int side = a_way.interior ? 1 : 5;
		const std::uint32_t perCell = a_way.interior ? 900 : 130;
		std::vector<std::unique_ptr<RE::TESObjectCELL>> cells;
		std::vector<std::unique_ptr<RE::TESObjectREFR>> refs;
		std::vector<std::unique_ptr<RE::NiAVObject>> nodes;
		std::vector<std::unique_ptr<Shape>> shapes;
		RE::Grid grid{ static_cast<std::uint32_t>(side), {} };
		for (int i = 0; i < side * side; ++i) {
			cells.push_back(std::make_unique<RE::TESObjectCELL>());
			cells.back()->interior = a_way.interior;
			cells.back()->cx = i / side;
			cells.back()->cy = i % side;
			grid.all.push_back(cells.back().get());
		}
		const auto add = [&](RE::TESObjectCELL* a_cell, Follow a_follow) {
			refs.push_back(std::make_unique<RE::TESObjectREFR>());
			auto* ref = refs.back().get();
			ref->follow = a_follow;
			ref->cell = a_cell;
			ref->id = static_cast<std::uint32_t>(refs.size() - 1);
			a_cell->refs.push_back(ref);
			return ref;
		};
		for (auto& cell : cells) {
			for (std::uint32_t i = 0; i < perCell; ++i)
				add(cell.get(), Follow::Baked);
			for (std::uint32_t i = 0; i < 12; ++i)
				add(cell.get(), i % 2 ? Follow::Movable : Follow::Item);
		}
		std::size_t moving = 0;
		const auto load = [&](RE::TESObjectREFR* a_ref) {
			std::unique_ptr<RE::NiNode> root;
			if (a_ref->follow == Follow::Baked && a_ref->id % 50 == 7) {
				auto node = std::make_unique<RE::NiSwitchNode>();
				node->index = -1;
				root = std::move(node);
				++moving;
			} else
				root = std::make_unique<RE::NiNode>();
			for (int part = 0; part < (a_ref->id % 3 ? 1 : 2); ++part) {
				auto shape = std::make_unique<Shape>();
				shape->worldBound = { { static_cast<float>(a_ref->id % 60) * 50.0f, 0.0f, 300.0f }, 40.0f };
				shape->mesh = a_ref->id % 40 * 2 + static_cast<unsigned>(part);
				shape->cutout = part == 1;
				root->Attach(shape.get());
				shapes.push_back(std::move(shape));
			}
			a_ref->root = root.get();
			nodes.push_back(std::move(root));
			scene.noted.push_back(a_ref);
		};
		RE::TES::GetSingleton()->interiorCell = a_way.interior ? cells[0].get() : nullptr;
		RE::TES::GetSingleton()->gridCells = a_way.interior ? nullptr : &grid;

		// ---- behind the loading screen: the main thread runs what the plugin does in the game's events, nothing in between ----
		constexpr std::uint32_t kOpen = 1000;
		std::uint32_t frame = kOpen;
		Gate::TransitionEvents events;
		events.loadingOpen = kOpen;
		std::int64_t preparedFor = 0;
		scene.hold_ = scene.transition_ = scene.loadGate_ = true;
		const auto update = [&](float a_budgetMs) {
#	if PLACE
			scene.place_ = Gate::PlaceOf(events);
#	else
			scene.arrived_ = Gate::Arrived(events);
#	endif
			++backend.now;
			scene.Update(backend, a_budgetMs, frame, 0.1f);
			scene.EndFrame(backend);
			g_clock += 2000;
		};
		const auto built = [&] {
			return std::all_of(backend.made.begin(), backend.made.end(), [&](const auto& a_blas) { return !a_blas.live || a_blas.due <= backend.now; });
		};
		const auto complete = [&] {  // (as RayTracing::ArrivalDone, and DestinationReady after it)
			return scene.stats_.cellsTracked > 0 && scene.stats_.cellsGathering == 0 && scene.stats_.cellsUntracked == 0 && scene.loaded_.empty() && scene.cellRefs_.empty() &&
			       backend.QueuedBuilds() == 0 && built();
		};
		bool capped = false;
		// The preparation (RayTracing::ArrivalLoop). Frames are counted by the loading screen's own presents: on a world frame there are none.
		const auto prepare = [&](bool a_worldFrame) {
			preparedFor = events.loadingOpen;
			const std::uint32_t most = std::min(a_way.rounds, 400u);
			std::uint32_t round = 0;
			do {
				frame += !a_worldFrame && round % 3 == 2 ? 1u : 0u;
				update(40.0f);
			} while (!complete() && ++round < most);
			capped = !complete();
		};
		const std::uint32_t end = a_way.there ? a_way.there : a_way.closes;
		const std::size_t statics = refs.size();
		std::size_t loaded = 0;
		for (std::uint32_t t = 1; t <= end; ++t) {
			frame = kOpen + t;
			const std::size_t to = t < a_way.first3D ? 0 : t >= a_way.last3D ? statics : statics * (t - a_way.first3D + 1) / (a_way.last3D - a_way.first3D + 1);
			for (; loaded < to; ++loaded)
				load(refs[statics - 1 - loaded].get());  // (from the back: a cell captured too early meets those without 3D first)
			if (t == a_way.event) {
				for (auto& cell : cells)
					scene.fullyLoaded_.push_back(cell.get());
				update(7.2f);  // RayTracing::CellEventStep
			}
			if (t == a_way.there) {
				(a_way.from == Gate::From::kSaveLoad ? events.postLoadGame : events.teleportFinish) = frame;
				prepare(false);
			}
		}

		// ---- the world is rendered ----
		events.loadingClose = ++frame;
		scene.transition_ = false;
		const bool capExpected = a_way.rounds < 400;
		std::string bad;
		std::vector<RayTracingRT::Instance> instances;
		const auto as = [](const RE::BSGeometry* a_geometry) { return static_cast<Shape*>(const_cast<RE::BSGeometry*>(a_geometry)); };
#	if AFTER_LOADING
		if (Gate::NotPreparedYet(false, false, events.loadingOpen, preparedFor)) {
			scene.transition_ = true;
			prepare(true);
			scene.transition_ = false;
		}
#	endif
		bool handedOff = false;
		std::uint32_t handOff = 0, twice = 0, without = 0, workMost = 0;
		std::size_t madeAt = 0;
		const std::uint32_t firstFrame = frame;
		std::vector<RE::TESObjectREFR*> lateOnes;
		for (std::uint32_t n = 0; n < 1600; ++n, ++frame) {
			if (!handedOff && complete()) {
				handedOff = true;
				handOff = n;
				scene.HandOff(backend);
				scene.hold_ = false;
			}
			if (n == 50)
				for (std::uint32_t i = 0; i < a_way.lateOnes; ++i) {
					lateOnes.push_back(add(cells[0].get(), Follow::Baked));
					lateOnes.back()->id += lateOnes.back()->id % 50 == 7 ? 1u : 0u;  // (none with moving parts)
					load(lateOnes.back());
				}
			const std::int64_t before = g_clock;
			update(handedOff ? 1.0f : 8.0f);
			if (handedOff && n > handOff)
				workMost = std::max(workMost, static_cast<std::uint32_t>(g_clock - before - 2000));
			if (n == 0)
				madeAt = backend.made.size();
			scene.CollectInstances(instances, false);
			for (const auto& instance : instances)
				if (instance.geometry)
					as(instance.geometry)->Stand(frame);
				else
					for (const auto* geometry : backend.holds[instance.blas])
						as(geometry)->Stand(frame);
			for (const auto& shape : shapes) {
				const std::uint32_t count = shape->standingFrame == frame ? shape->standing : 0u;
				twice += count > 1 ? 1u : 0u;
				without += count == 0 && handedOff && (n < 50 || n > 60) ? 1u : 0u;
			}
			if (n == 0 && !capExpected) {
				const auto& s = scene.stats_;
				if (!handedOff)
					bad += " the first world frame is not handed off;";
				if (s.staticsWaiting + s.staticsStaying > 0 || s.staticsBaked + moving != perCell * cells.size())
					bad += std::format(" in the first world frame {} of {} statics are in the chunks, {} late ones apart;", s.staticsBaked, perCell * cells.size() - moving,
						s.staticsWaiting + s.staticsStaying);
			}
		}
		const auto& s = scene.stats_;
		if (twice)
			bad += std::format(" S1: two representatives {} times;", twice);
		if (without)
			bad += std::format(" S1: without a representative {} times;", without);
		if (workMost > 1700)
			bad += std::format(" {} us of capturing in one frame;", workMost);
		const bool merges = a_way.lateOnes >= kApartReal;
		if (s.recaptures != (merges ? 1u : 0u) || s.staticMerges != (merges ? 1u : 0u))
			bad += std::format(" {} cells captured anew in the game, {} merges;", s.recaptures, s.staticMerges);
		if (!a_way.lateOnes && !capExpected && backend.made.size() != madeAt)
			bad += std::format(" {} meshes and chunks built in the game;", backend.made.size() - madeAt);
		if (s.staticsWaiting || s.staticsStaying != (merges ? 0u : a_way.lateOnes))
			bad += std::format(" {} late statics said to stay apart, {} to wait;", s.staticsStaying, s.staticsWaiting);
		if (capExpected && !capped)
			bad += " the time limit was not reached;";
		if (capExpected && s.staticsBaked + moving != perCell * cells.size())
			bad += std::format(" {} statics in the chunks in the end;", s.staticsBaked);
		for (auto* list : { &scene.cells_, &scene.retiring_, &scene.next_ })
			for (auto& c : *list)
				scene.Release(backend, *c);
		for (auto* list : { &scene.objects_, &scene.retiringObjects_, &scene.leaving_ })
			for (auto& object : *list)
				scene.ReleaseObject(backend, *object);
		if (const auto left = RayTracingSceneTable::TheRoll().Size())
			bad += std::format(" {} shapes left in the roll;", left);
		RayTracingStaticMerge::kApartStatics = 1;
		g_failures += bad.empty() ? 0 : 1;
		std::printf("%s  %-74s statics in chunks %4u, handed off in world frame %u, first %u, captured anew %u%s\n", bad.empty() ? "ok  " : "FAIL", ("way in: " + a_way.name).c_str(),
			s.staticsBaked, handOff + 1, firstFrame - kOpen, s.recaptures, bad.empty() ? "" : (" |" + bad).c_str());
	}

	void Ways()
	{
		using From = RayTracingArrival::From;
		for (const bool interior : { true, false }) {
			const std::string where = interior ? ", indoors" : ", outdoors (25 cells)";
			Arrive({ .name = "a save load, the events long before the 3D" + where, .interior = interior, .event = 5, .first3D = 60, .last3D = 90, .there = 100 });
			Arrive({ .name = "the same, chunks built 25 frames later" + where, .interior = interior, .event = 5, .first3D = 60, .last3D = 90, .there = 100, .chunkDelay = 25 });
			Arrive({ .name = "a door, the event after the 3D" + where, .interior = interior, .event = 50, .first3D = 30, .last3D = 45, .there = 60, .from = From::kTeleport });
			Arrive({ .name = "fast travel, the events in the middle of the 3D" + where, .interior = interior, .event = 50, .first3D = 40, .last3D = 58, .there = 60, .from = From::kTeleport });
			Arrive({ .name = "a quickload, no events" + where, .interior = interior, .there = 60 });
			Arrive({ .name = "no word of the player, the events before the 3D" + where, .interior = interior, .event = 5, .first3D = 60, .last3D = 90, .closes = 100 });
			Arrive({ .name = "no word of the player, no events" + where, .interior = interior, .first3D = 60, .last3D = 90, .closes = 100 });
			Arrive({ .name = "a save load cut off by the time limit" + where, .interior = interior, .event = 5, .first3D = 60, .last3D = 90, .there = 100, .rounds = 1 });
		}
		Arrive({ .name = "a door, one static comes late", .event = 50, .first3D = 30, .last3D = 45, .there = 60, .from = From::kTeleport, .lateOnes = 1 });
		Arrive({ .name = "a door, one fewer late ones than are merged", .event = 50, .first3D = 30, .last3D = 45, .there = 60, .from = From::kTeleport, .lateOnes = kApartReal - 1 });
		Arrive({ .name = "a door, as many late ones as are merged", .event = 50, .first3D = 30, .last3D = 45, .there = 60, .from = From::kTeleport, .lateOnes = kApartReal });
	}
#else
	void Ways() {}
#endif

	/// A cell that keeps most of its statics apart is named in the log, one that does not is not.
	void Told()
	{
#if LEVEL > 0
		++g_cases;
		using namespace RayTracingStaticMerge;
		std::string bad;
		State state;
#	if LEVEL > 1
		state.late = 5;
#	else
		state.waiting = 5;
#	endif
		state.lastArrival = 1000;
		if (state.Due(1000 + kQuietFrames - 1, 800))
			bad += " merged before the arrivals stopped;";
		if (!state.Due(1000 + kQuietFrames, 800))
			bad += " not merged once they stopped;";
		if (!state.Due(1000, 1000 - kPatienceFrames) || state.Due(1000, 1000 - kPatienceFrames + 1))
			bad += " patience;";
		for (std::uint32_t merges = 0; merges < kMaxMerges; ++merges) {
			state.merges = merges;
			state.lastArrival = 0;
			if (state.Due(5000, 5000 - (kSettledFrames << merges) + 1) || !state.Due(5000, 5000 - (kSettledFrames << merges)))
				bad += std::format(" the distance of merge {};", merges + 1);
		}
		state.merges = kMaxMerges;
		if (state.Due(100000, 0))
			bad += " merged past the last one;";
		state.merges = 0;
		kApartStatics = kApartReal;
		state.late = kApartReal - 1;
		if (state.Due(100000, 0) || state.Waiting())
			bad += " a few late ones are merged;";
		state.late = kApartReal;
		if (!state.Due(100000, 0) || state.Waiting() != kApartReal)
			bad += " many late ones are not merged;";
		state.apart = 300;
		if (!state.StaysApart(kApartFrames, 0, 900))
			bad += " 300 of 1200 apart are not told;";
		if (state.StaysApart(kApartFrames - 1, 0, 900))
			bad += " told too early;";
		state.apart = 20;
		if (state.StaysApart(kApartFrames, 0, 900))
			bad += " 20 signs of a town are told;";
		kApartStatics = 1;
		g_failures += bad.empty() ? 0 : 1;
		std::printf("%s  when a cell is due, and when it is told%s\n", bad.empty() ? "ok  " : "FAIL", bad.empty() ? "" : (" |" + bad).c_str());
#endif
	}
}

int main(int a_argc, char** a_argv)
{
	if (a_argc > 1)
		g_seeds = std::atoi(a_argv[1]);
	Ways();
#if LEVEL > 0
	RayTracingStaticMerge::kApartStatics = 1;
#endif
	const std::uint32_t anew = UINT32_MAX;
	Play({ .name = "indoors, 3D there at the capture, long frames", .late = false, .captures = 0 });
	Play({ .name = "indoors, 3D after the capture, 28 ms", .longFrames = false });
	Play({ .name = "indoors, 3D after the capture, long frames (the Blue Palace)" });
	Play({ .name = "the same, paused from frame 1500 on", .pauseFrom = 1500 });
	Play({ .name = "indoors, 3D there, frame-start step without a free list from 1000 on", .late = false, .noContextFrom = 1000, .captures = 0 });
	Play({ .name = "outdoors, 3D after the capture, long frames", .interior = false });
	for (const std::uint32_t delay : { 2u, 60u }) {
		const std::string built = delay > 2 ? ", chunks built 60 frames later" : "";
		const auto during = [&](const char* a_what, std::vector<Act> a_acts, std::uint32_t a_captures = 3, std::uint32_t a_more = 4) {
			Play({ .name = std::string("captured anew: ") + a_what + built, .chunkDelay = delay, .acts = std::move(a_acts), .captures = a_captures, .moreOwn = a_more });
		};
		during("200 statics arrive", { { anew, kArriveStatics, 100, 0.2f }, { anew, kArriveStatics, 100, 0.25f } });
		during("200 doors and items arrive", { { anew, kArriveMovables, 100, 0.2f }, { anew, kArriveMovables, 100, 0.25f } });
		during("statics arrive while it waits to be built", { { anew, kArriveStatics, 30, 1.5f } });
		during("hidden parts of late statics show", { { anew, kShowLatePart, 1, 0.1f }, { anew, kShowLatePart, 1, 0.5f }, { anew, kShowLatePart, 1, 0.9f }, { anew, kShowLatePart, 1, 1.5f } });
		during("statics are hidden and shown", { { anew, kHideStatic, 1, 0.1f }, { anew, kHideStatic, 1, 0.5f }, { anew, kShowStatic, 1, 0.6f }, { anew, kHideStatic, 1, 0.9f }, { anew, kShowStatic, 1, 1.5f } }, 4, 6);
		during("statics get other 3D", { { anew, kNew3D, 1, 0.1f }, { anew, kNew3D, 1, 0.5f }, { anew, kNew3D, 1, 1.5f } }, 4);
	}
	Play({ .name = "standing: hidden parts show, statics hidden and shown", .late = false, .acts = { { 500, kShowLatePart }, { 520, kHideStatic }, { 540, kShowStatic }, { 800, kShowLatePart }, { 900, kHideStatic }, { 1300, kShowStatic } }, .captures = 3, .moreOwn = 6 });
	Play({ .name = "the loading screen stays until frame 1200", .heldUntil = 1200 });
	Play({ .name = "a hand-off held from frame 420 to 700, in the middle of a capture", .holdFrom = 420, .holdTo = 700 });
	Play({ .name = "outdoors: the cell leaves the grid while it is captured anew, and comes back", .interior = false, .acts = { { anew, kLeave, 1, 0.5f }, { 900, kReturn } }, .captures = 3 });
	// A static hidden while it is in the cell's chunks (so the new capture is without it) shows again around the frame of the handover: the old chunk stands
	// for it until its own instance is built.
	{
		Case late{ .name = "", .late = false, .chunkDelay = 20, .acts = { { 500, kHideStatic } }, .captures = 3, .moreOwn = 6, .mesh = 0 };
		const std::uint32_t handover = Relieved(late);
		for (const int before : { 3, 2, 1, 0 }) {
			auto play = late;
			play.name = std::format("a hidden static shows {} frames before the handover (frame {})", before, handover);
			play.acts.push_back({ handover - static_cast<std::uint32_t>(before), kShowStatic });
			Play(play);
		}
	}
	for (const std::uint32_t x : { 3000u, 3700u, 4300u })
		Play({ .name = std::format("plants in the ring where only what sways goes on (camera at {}) when the cell is captured anew", x), .acts = { { 600, kArriveStatics, 8 }, { 610, kCamera, x } }, .captures = 3 });
	Play({ .name = "doors arrive while the chunks of the new capture are in the queue", .chunkTurn = 3.0, .acts = { { 700, kArriveStatics, 20 }, { anew, kArriveMovables, 6, 1.1f } }, .meshes = 1, .mesh = 0 });
	Play({ .name = "the walk over the scene takes the whole budget", .acts = { { 700, kArriveStatics, 40 }, { anew, kArriveMovables, 40, 0.3f } }, .captures = 3, .walkCost = 1 });
	Play({ .name = "a walk, one cell every 160 frames, the walk over the scene takes the whole budget", .interior = false, .moreOwn = 30, .walkCost = 1, .walk = 160 });
	Play({ .name = "memory for one capture, not for two: doors with new meshes arrive", .acts = { { 700, kArriveStatics, 20 }, { 1000, kArriveMovables, 40 } }, .captures = 6, .moreOwn = 0, .room = 1500 });
	Play({ .name = "memory runs short during a capture anew, and is there again", .acts = { { anew, kRoom, 900, 0.5f }, { anew, kArriveStatics, 30, 0.6f }, { 1500, kRoom, 0 } }, .captures = 6 });
	for (const std::uint32_t delay : { 2u, 25u, 60u }) {
		const std::string built = std::format(", chunks built {} frames later", delay);
		Play({ .name = "a walk, one cell every 240 frames" + built, .interior = false, .chunkDelay = delay, .moreOwn = 30, .walk = 240 });
		Play({ .name = "a walk, one cell every 100 frames" + built, .interior = false, .chunkDelay = delay, .moreOwn = 30, .walk = 100 });
		Play({ .name = "the walk with little memory" + built, .interior = false, .chunkDelay = delay, .moreOwn = 30, .walk = 160, .room = 1500 });
	}
	Play({ .name = "one static more every 200 frames", .trickle = 200, .captures = 3, .moreOwn = 9 });
	Play({ .name = "one static more every 20 frames", .trickle = 20, .captures = 3, .moreOwn = 80 });
	Play({ .name = "one static more every 60 frames, to the end", .trickle = 60, .trickleOn = true, .captures = 3, .moreOwn = 80 });
	Told();
	for (int seed = 1; seed <= g_seeds; ++seed)
		Play({ .name = std::format("random play {}", seed), .interior = seed % 4 != 0, .longFrames = true, .chunkDelay = seed % 3 == 0 ? 60u : 2u, .captures = 24, .seed = static_cast<std::uint32_t>(seed), .moreOwn = 60 });
	for (int seed = 1; seed <= g_seeds; ++seed)
		Play({ .name = std::format("random walk {}", seed), .interior = false, .chunkDelay = std::array{ 2u, 25u, 60u }[static_cast<std::size_t>(seed) % 3], .seed = 100000u + static_cast<std::uint32_t>(seed), .moreOwn = 90, .walkCost = seed % 5 == 0 ? 1u : 0u,
			.walk = std::array{ 90u, 130u, 200u, 320u }[static_cast<std::size_t>(seed) % 4],
			// (shared meshes, seed even: one that is still in memory without a capture anew is built again, after the chunk of a cell just captured for the first time)
			.mesh = RayTracingRT::kMeshFrames + (seed % 2 ? 0u : 1u) });
	std::printf("%d of %d cases fail (%d of them random plays)\n", g_failures, g_cases, 2 * g_seeds);
	return g_failures ? 1 : 0;
}
