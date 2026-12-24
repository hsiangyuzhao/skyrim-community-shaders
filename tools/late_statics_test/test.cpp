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
#	include "Features/RayTracing/StaticMerge.h"
#endif

// ---- the engine, as much as the scene's functions read ----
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
		bool IsAttached() const { return true; }
		Coordinates* GetCoordinates() { return &(coordinates = { cx, cy }); }
		std::uint32_t GetFormID() const { return 0x16A04; }
	};
	struct TESObjectREFR
	{
		RayTracingSceneTable::Follow follow = RayTracingSceneTable::Follow::Baked;
		TESObjectCELL* cell = nullptr;
		NiAVObject* root = nullptr;
		bool disabled = false;
		std::uint32_t id = 0;
		bool IsDisabled() const { return disabled; }
		bool IsDeleted() const { return false; }
		NiAVObject* Get3D() const { return root; }
		TESObjectCELL* GetParentCell() const { return cell; }
		NiPoint3 GetPosition() const { return {}; }
		std::uint32_t GetFormID() const { return id; }
	};
	struct Grid
	{
		std::uint32_t length = 1;
		TESObjectCELL* only = nullptr;
		TESObjectCELL* GetCell(std::uint32_t, std::uint32_t) const { return only; }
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
	inline World GetWorldCamera() { return {}; }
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
namespace RayTracingArrival
{
	inline bool CellMayBeCaptured(bool, bool, std::uint32_t) { return true; }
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
			bool live = true;
		};
		std::vector<Blas> made;
		std::unordered_map<BlasHandle, std::vector<const RE::BSGeometry*>> holds;
		std::uint32_t dead = 0;  // uses of a released one
		BlasHandle Make(std::uint32_t a_delay = kMeshFrames)
		{
			made.push_back({ now + a_delay });
			return static_cast<BlasHandle>(made.size() - 1);
		}
		bool IsBlasBuilt(BlasHandle a_blas) const { return a_blas < made.size() && now >= made[a_blas].due; }
		bool IsAlphaTextureReady(std::uint32_t) const { return true; }
		void ReleaseBlas(BlasHandle a_blas)
		{
			if (a_blas < made.size())
				made[a_blas].live = false;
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
	};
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
	std::int64_t Qpc() { return g_clock; }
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
		void Update(RayTracingRT::Backend& a_backend, float a_budgetMs, std::uint32_t a_frame);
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
			a_cell.blas.push_back(a_backend.Make(a_backend.chunkDelay));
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
				mesh.blas = a_backend.Make();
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
		/// Every swaying shape gets a mesh of its own that sways, traced once it is built (UpdateWind, VisitWind).
		void UpdateWind(RayTracingRT::Backend& a_backend, std::int64_t, bool)
		{
			const auto visit = [&](ObjectShape& a_shape) {
				if (!a_shape.windCandidate)
					return;
				if (a_shape.windBlas == RayTracingRT::kInvalidBlas) {
					a_shape.windBlas = a_backend.Make(RayTracingRT::kWindFrames);
					windInstances_[a_shape.windBlas] = WindInstance{ a_shape.geometry, RE::NiPointer<RE::NiNode>(RayTracingWind::LeafNodeOf(a_shape.geometry.get())), UINT32_MAX };
				}
				a_shape.windReady = a_shape.ready && a_backend.IsBlasBuilt(a_shape.windBlas);
			};
			for (const auto& cell : cells_)
				std::for_each(cell->ownShapes.begin(), cell->ownShapes.end(), visit);
#if LEVEL > 1
			for (const auto& cell : next_)
				std::for_each(cell->ownShapes.begin(), cell->ownShapes.end(), visit);
#endif
			for (const auto& object : objects_)
				std::for_each(object->shapes.begin(), object->shapes.end(), visit);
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
		bool hold_ = false, transition_ = false, departingPending_ = false, loadGate_ = false, arrived_ = false, interiorEnabled_ = true, gatherInterior_ = false, terrain_ = false;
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
		std::uint32_t trickle = 0;       // one static more every so many frames from frame 400 on
		bool trickleOn = false;          // ... to the end: past the last merge
		std::vector<Act> acts;
		std::uint32_t captures = 2;      // captured anew at most so often
		std::uint32_t seed = 0;          // random acts
		std::uint32_t moreOwn = 4;       // statics that may keep instances of their own
	};
	struct Shape : RE::BSTriShape
	{
		std::uint32_t gap = 0, longest = 0, since = 0;  // frames without a representative: now, at most; the frame it began to be drawn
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
		std::vector<std::uint32_t> longest;    // per shape, in the order they were made
		std::string bad;
		std::uint32_t inChunks = 0, recaptures = 0;
		std::size_t instances = 0;
	};

	/// a_anew false: no cell is ever captured anew.
	Result Run(const Case& a_case, const std::vector<Act>& a_acts, bool a_anew, const std::vector<std::uint32_t>* a_reference)
	{
		Result result;
		g_clock = 0;
		RayTracingRT::Backend backend;
		backend.chunkDelay = a_case.chunkDelay;
		auto owner = std::make_unique<Scene>();
		auto& scene = *owner;
		constexpr std::uint32_t kStatics = 900, kMovables = 40, kPlants = 12;
		std::vector<std::unique_ptr<RE::NiAVObject>> nodes;
		std::vector<std::unique_ptr<Shape>> shapes;
		std::vector<std::unique_ptr<RE::TESObjectREFR>> refs;
		std::vector<Leaf*> leaves;
		std::set<const RE::TESObjectREFR*> apart;  // come and go, or have moving parts
		RE::TESObjectCELL cell;
		cell.interior = a_case.interior;
		RE::Grid grid{ 1, &cell };
		RE::TES::GetSingleton()->interiorCell = a_case.interior ? &cell : nullptr;
		RE::TES::GetSingleton()->gridCells = a_case.interior ? nullptr : &grid;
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
				shape->mesh = a_mesh;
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
		const auto add = [&](Follow a_follow) {
			auto ref = std::make_unique<RE::TESObjectREFR>();
			ref->follow = a_follow;
			ref->cell = &cell;
			ref->id = static_cast<std::uint32_t>(refs.size());
			cell.refs.push_back(ref.get());
			refs.push_back(std::move(ref));
			return refs.back().get();
		};
		for (std::uint32_t i = 0; i < kStatics; ++i)
			add(Follow::Baked);
		for (std::uint32_t i = 0; i < kMovables; ++i)
			add(i % 2 ? Follow::Movable : Follow::Item);
		for (std::uint32_t i = 0; i < kPlants; ++i)
			add(Follow::Plant);
		std::size_t next = 0;
		if (!a_case.late)
			for (; next < refs.size(); ++next)
				load(refs[next].get());
		const std::size_t placed = refs.size();
		// Acts take the statics from the front (collected early in a capture) and from the back in turn.
		std::uint32_t taken = 0, showed = 0;
		std::vector<RE::TESObjectREFR*> hidden, disabled;
		const auto aStatic = [&](std::uint32_t a_every) {
			for (;;) {
				const std::uint32_t k = taken++;
				auto* ref = refs[(k % 2 ? kStatics - 1 - k / 2 * 5 % 400 : k / 2 * 5 % 400) / a_every * a_every].get();
				if (ref->root && !ref->disabled && std::find(hidden.begin(), hidden.end(), ref) == hidden.end())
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
					auto* ref = refs[(k % 2 ? 112 - k % 50 : k) * 8].get();
					if (ref->root && !ref->disabled) {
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
					load(disabled.front());
					disabled.erase(disabled.begin());
				}
				break;
			case kLeave:
				grid.only = nullptr;
				break;
			case kReturn:
				grid.only = &cell;
				for (auto& ref : refs)  // loaded again: other 3D
					if (ref->root && !ref->disabled) {
						apart.erase(ref.get());
						load(ref.get());
					}
				hidden.clear();
				break;
			}
		};
		std::vector<Act> waiting = a_acts;
		std::mt19937 random(a_case.seed);
		std::uint32_t torn = 0, still = 0, noEarly = 0, twice = 0, twiceMost = 0, rest = 0, deadUses = 0, stood = 0, late = 0, lateMost = 0;
		std::int64_t releaseMost = 0, workMost = 0;
		std::uint32_t lost = 0;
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
				const Act chosen{ frame, static_cast<Do>(random() % 8), 1 + random() % 6 };
				act(chosen);
				result.acts.push_back(chosen);
			}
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
			noEarly += stood && frame > stood && grid.only && !early ? 1u : 0u;
			if (early)
				scene.Poses(backend, frame, paused ? 0.0f : dt);
			// ---- shadow maps and depth prepass; our work; the opaque pass ----
			std::vector<float> depth;
			for (auto* leaf : leaves)
				depth.push_back(leaf->timer);
			if (!a_anew)
				for (auto& c : scene.cells_)
					c->completedFrame = frame;
			const auto workFrom = g_clock;
			scene.Update(backend, 1.0f, frame);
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
					if (instance.atRest)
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
			std::uint32_t doubled = 0;
			for (auto& ref : refs) {
				if (!ref->root)
					continue;
				for (auto& child : ref->root->AsNode()->children) {
					auto& shape = *static_cast<Shape*>(child.object);
					const bool draws = grid.only && !ref->disabled && !(ref->root->flags & 1u) && !(shape.flags & 1u);
					if (!draws) {
						shape.drawn = shape.sampled = shape.had = false;
						shape.gap = 0;
						continue;
					}
					if (!shape.drawn)
						shape.since = frame;
					shape.drawn = true;
					const std::uint32_t n = shape.standingFrame == frame ? shape.standing : 0u;
					doubled += n > 1 ? 1u : 0u;
					lost += shape.had && !n ? 1u : 0u;
					shape.had = n > 0;
					shape.gap = n ? 0u : shape.gap + 1;
					shape.longest = std::max(shape.longest, shape.gap);
					// The place stands: an own instance is there within the frames it takes to build, whoever is being captured anew.
					if (n == 0 && stood && shape.since > stood + 60 && !scene.hold_ && scene.loaded_.size() < 3 && shape.gap > 5) {
						late += shape.gap == 6 ? 1u : 0u;
						lateMost = std::max(lateMost, shape.gap);
					}
				}
			}
			twice += doubled ? 1u : 0u;
			twiceMost = std::max(twiceMost, doubled);
			const auto before = g_clock;
			scene.EndFrame(backend);
			if (grid.only)  // (a cell that leaves the grid goes whole, as before)
				releaseMost = std::max(releaseMost, g_clock - before);
			else
				stood = 0;  // a place anew when it comes back
		}
		for (const auto& c : scene.cells_)
			result.inChunks += static_cast<std::uint32_t>(c->geometries.size());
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
		if (a_reference) {
			std::uint32_t worse = 0, most = 0;
			for (std::size_t i = 0; i < std::min(result.longest.size(), a_reference->size()); ++i)
				if (result.longest[i] > (*a_reference)[i] + RayTracingRT::kMeshFrames) {
					++worse;
					most = std::max(most, result.longest[i] - (*a_reference)[i]);
				}
			if (worse)
				bad += std::format(" S1: {} shapes without one for longer than if no cell were captured anew (up to {} frames more);", worse, most);
		}
		if (deadUses)
			bad += std::format(" released memory traced {} times;", deadUses);
		if (!a_case.noContextFrom && !a_case.heldUntil && noEarly)
			bad += std::format(" no frame-start step in {} frames;", noEarly);
		if (result.recaptures > a_case.captures)
			bad += std::format(" captured anew {} times;", result.recaptures);
		if (RayTracingSceneTable::TheRoll().Faults() != faults)
			bad += std::format(" the roll's calls do not fit: {};", RayTracingSceneTable::TheRoll().Faults() - faults);
		if (releaseMost > 1500)
			bad += std::format(" {} us of releasing in one frame;", releaseMost);
		// In the end: what is drawn and never came and went is in the chunks; own instances are the cut-outs', the movables' and what is apart for good.
		std::size_t statics = 0, solids = 0, others = 0;
		for (const auto& ref : refs) {
			if (!ref->root || ref->disabled)
				continue;
			statics += ref->follow == Follow::Baked ? 1 : 0;
			for (const auto& child : ref->root->AsNode()->children) {
				const auto& shape = *static_cast<const Shape*>(child.object);
				(ref->follow == Follow::Baked && !shape.cutout && !apart.contains(ref.get()) ? solids : others) += shape.flags & 1u ? 0 : 1;
			}
		}
		const std::size_t mayStay = static_cast<std::size_t>(a_case.moreOwn) * 4 + 12;
		if (result.inChunks + mayStay < solids)
			bad += std::format(" {} of {} solid parts in the chunks;", result.inChunks, solids);
		if (result.instances > others + 20 + mayStay)
			bad += std::format(" {} instances ({} needed);", result.instances, others);
#if LEVEL > 1
		const auto& stats = scene.stats_;
		if (stats.staticsApart != stats.staticsWaiting + stats.staticsStaying + stats.staticsForGood)
			bad += " the counts of the statics do not add up;";
		if (!a_case.trickleOn && a_case.trickle && a_case.trickle < RayTracingStaticMerge::kQuietFrames && stats.staticsStaying > 0)
			bad += " the merges are used up while the arrivals go on;";
		std::uint32_t merged = 0;
		for (const auto* ref : apart)
			merged += !ref->disabled && ref->root && !scene.objectIndex_.contains(ref) ? 1u : 0u;
		if (merged)
			bad += std::format(" {} statics that come and go or have moving parts have no instances of their own;", merged);
		if ((a_case.trickleOn && stats.staticsStaying == 0) || (!a_case.seed && stats.staticsWaiting > 0))
			bad += std::format(" {} statics are said to stay past the last merge, {} to wait;", stats.staticsStaying, stats.staticsWaiting);
		if (stats.reliefsForced)
			bad += std::format(" {} cells took over before everything was ready;", stats.reliefsForced);
#endif
		if (const auto left = letGo())
			bad += std::format(" {} shapes left in the roll;", left);
		return result;
	}

	void Play(const Case& a_case)
	{
		++g_cases;
		const Result reference = [&] {
			// First as it is, to learn when its acts happen; then the same acts in the same frames without a capture anew; then judged.
			const Result first = Run(a_case, a_case.acts, true, nullptr);
			Case quiet = a_case;
			quiet.seed = 0;
			return Run(quiet, first.acts, false, nullptr);
		}();
		const Result result = Run(a_case, a_case.acts, true, &reference.longest);
		g_failures += result.bad.empty() ? 0 : 1;
		if (!result.bad.empty() || !a_case.seed)
			std::printf("%s  %-74s chunk shapes %4u, instances %4zu, captured anew %u%s\n", result.bad.empty() ? "ok  " : "FAIL", a_case.name.c_str(), result.inChunks, result.instances,
				result.recaptures, result.bad.empty() ? "" : (" |" + result.bad).c_str());
	}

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
		state.apart = 300;
		if (!state.StaysApart(kApartFrames, 0, 900))
			bad += " 300 of 1200 apart are not told;";
		if (state.StaysApart(kApartFrames - 1, 0, 900))
			bad += " told too early;";
		state.apart = 20;
		if (state.StaysApart(kApartFrames, 0, 900))
			bad += " 20 signs of a town are told;";
		g_failures += bad.empty() ? 0 : 1;
		std::printf("%s  when a cell is due, and when it is told%s\n", bad.empty() ? "ok  " : "FAIL", bad.empty() ? "" : (" |" + bad).c_str());
#endif
	}
}

int main(int a_argc, char** a_argv)
{
	if (a_argc > 1)
		g_seeds = std::atoi(a_argv[1]);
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
	Play({ .name = "one static more every 200 frames", .trickle = 200, .captures = 3, .moreOwn = 9 });
	Play({ .name = "one static more every 20 frames", .trickle = 20, .captures = 3, .moreOwn = 80 });
	Play({ .name = "one static more every 60 frames, to the end", .trickle = 60, .trickleOn = true, .captures = 3, .moreOwn = 80 });
	Told();
	for (int seed = 1; seed <= g_seeds; ++seed)
		Play({ .name = std::format("random play {}", seed), .interior = seed % 4 != 0, .longFrames = true, .chunkDelay = seed % 3 == 0 ? 60u : 2u, .captures = 24, .seed = static_cast<std::uint32_t>(seed), .moreOwn = 60 });
	std::printf("%d of %d cases fail (%d of them random plays)\n", g_failures, g_cases, g_seeds);
	return g_failures ? 1 : 0;
}
