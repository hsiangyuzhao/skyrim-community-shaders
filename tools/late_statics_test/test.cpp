// late_statics_test: a place whose objects get their 3D after it was captured (a saved game loaded inside: the cell is there first), played frame by frame
// with the plugin's own scene functions (extract.pl takes them word for word out of the tree under test) and stand-ins for the engine and the ray
// tracer's memory. Asked of every frame:
//   leaves: the depth prepass and the opaque pass see every plant at the same moment of its sway. A plant drawn differently the second time fails
//           the depth test and stays black.
//   shadows: an object traced once is traced in every later frame while the game has it.
//   merge:  after the loading the place's statics are in its chunks, after few captures, and the frame-start step runs.
//   run.sh <source tree> <output directory>
// A shape stands somewhere and has a size (engine.h leaves that to its reader).
#include "shape_place.h"
#include "engine.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <deque>
#include <format>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include <ankerl/unordered_dense.h>

#include "Features/RayTracing/SceneTable.h"
#include "Features/RayTracing/SceneWalk.h"
#include "frame.inl"
#if MERGES
#	include "Features/RayTracing/StaticMerge.h"
#endif

// ---- the engine, as much as the scene's functions read ----
namespace RE
{
	struct BSTriShape;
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
	struct TESObjectCELL
	{
		bool interior = true;
		std::int32_t cx = 0, cy = 0;
		struct Coordinates
		{
			std::int32_t cellX, cellY;
		} coordinates{};
		std::vector<struct TESObjectREFR*> refs;
		bool IsInteriorCell() const { return interior; }
		bool IsExteriorCell() const { return !interior; }
		bool IsAttached() const { return true; }
		Coordinates* GetCoordinates() { return &(coordinates = { cx, cy }); }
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
		Runtime& GetRuntimeData() { return runtime; }
		std::uint32_t GetFormID() const { return 0x16A04; }
	};
	using FormID = std::uint32_t;
	struct BSTriShape : BSGeometry
	{
	};
	using Shape = BSTriShape;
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
	int lines = 0;
	template <class... A>
	void info(A&&...) { ++lines; }
	template <class... A>
	void warn(A&&...) { ++lines; }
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
namespace RayTracingCasterFilter
{
	inline void ResetMissed() {}
}

// ---- the ray tracer's memory: a mesh is built two frames after it was made ----
namespace RayTracingRT
{
	using BlasHandle = std::uint32_t;
	inline constexpr BlasHandle kInvalidBlas = UINT32_MAX;
	inline constexpr std::uint16_t kNoMaterial = 0;
	struct Backend
	{
		std::uint32_t now = 0;
		std::vector<std::uint32_t> made;
		BlasHandle Make()
		{
			made.push_back(now);
			return static_cast<BlasHandle>(made.size() - 1);
		}
		bool IsBlasBuilt(BlasHandle a_blas) const { return a_blas < made.size() && now - made[a_blas] >= 2; }
		bool IsAlphaTextureReady(std::uint32_t) const { return true; }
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
		};
		inline float Ms(const State&, Kind) { return 0.0f; }
	}
}
namespace RayTracingSceneCore
{
	struct ChunkCell
	{
		std::vector<RayTracingRT::BlasHandle> blas;
	};
	enum class FoliageMode
	{
		ShadowMap
	};
	struct SceneConfig
	{
	};
	struct ShapeState
	{
		RayTracingRT::BlasHandle blas = RayTracingRT::kInvalidBlas;
		bool registered = false, ready = false, shown = false, alpha = false, windCandidate = false;
		std::uint32_t texture = 0;
	};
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
	inline RE::NiNode* LeafNodeOf(RE::BSGeometry* a_geometry) { return a_geometry ? a_geometry->parent : nullptr; }
	inline bool Evaluate(const RE::NiNode* a_node, const Globals&, Pose& o_pose)
	{
		o_pose.timer = static_cast<const Leaf*>(a_node)->timer * 6.0f;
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
	std::int64_t g_clock = 0;  // the capture's time: 1 tick = 1 us, moved by the work done
	std::int64_t Qpc() { return g_clock; }
	double QpcMs() { return 0.001; }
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
		};
#include "cell.inl"
		void Update(RayTracingRT::Backend& a_backend, float a_budgetMs, std::uint32_t a_frame);
		bool Gather(RayTracingRT::Backend& a_backend, Cell& a_cell, std::int64_t a_deadline);
		void UpdateObjects(RayTracingRT::Backend& a_backend, std::int64_t a_deadline, bool a_allowNewMeshes);
		bool CaptureRef(RayTracingRT::Backend& a_backend, const RE::NiPointer<RE::TESObjectREFR>& a_ref, bool a_allowNewMeshes);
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
		bool AppendShape(Cell&, RE::BSTriShape*, bool) { return true; }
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
		static RE::Shape* ShapeOf(RE::NiAVObject* a_root)
		{
			auto* node = a_root->AsNode();
			return node ? static_cast<RE::Shape*>(node->children[0].object) : nullptr;
		}
		bool CaptureResumable(Cell& a_cell, const RE::TESObjectREFR* a_ref, RE::NiAVObject* a_root, std::int64_t)
		{
			g_clock += 20;
			auto* shape = ShapeOf(a_root);
			if (shape->flags & 1u) {
				a_cell.hidden.push_back({ RE::NiPointer<RE::NiAVObject>(shape), a_root, a_ref });
				return true;
			}
			a_cell.geometryOwner.push_back(static_cast<std::uint32_t>(a_cell.tracked.size() - 1));
			a_cell.geometryTraced.push_back(0);
			a_cell.geometries.emplace_back(shape);
			a_cell.AddBounds(shape->worldBound);
			++a_cell.shapes;
			RayTracingSceneTable::TheRoll().Hold(shape, RayTracingSceneTable::Class::Solid, RayTracingSceneTable::Why::Building);
			return true;
		}
		void CloseChunk(RayTracingRT::Backend& a_backend, Cell& a_cell, int a_side)
		{
			if (a_side == 0 && !a_cell.geometries.empty())
				for (std::size_t i = 0; i < a_cell.geometries.size(); i += 300)
					a_cell.blas.push_back(a_backend.Make());
		}
		void CaptureObjectRef(RayTracingRT::Backend& a_backend, const RE::NiPointer<RE::TESObjectREFR>& a_ref, RE::NiAVObject* a_root, ObjectKind a_kind, bool, bool)
		{
			g_clock += 5;
			auto entry = std::make_unique<ObjectRef>();
			entry->ref = a_ref;
			entry->root = a_root;
			entry->kind = a_kind;
			auto* geometry = ShapeOf(a_root);
			if (geometry->flags & 1u)
				entry->hidden.push_back({ RE::NiPointer<RE::NiAVObject>(geometry), a_root, a_ref.get() });
			else {
				ObjectShape shape;
				shape.geometry.reset(geometry);
				shape.root = a_root;
				auto [mesh, made] = meshBlas.try_emplace(a_ref->id % 40, 0u);
				if (made)
					mesh->second = a_backend.Make();
				shape.blas = mesh->second;
				RayTracingSceneTable::TheRoll().Hold(geometry, RayTracingSceneTable::Class::Solid, RayTracingSceneTable::Why::Building);
				entry->shapes.push_back(std::move(shape));
			}
			objectIndex_[a_ref.get()] = entry.get();
			objects_.push_back(std::move(entry));
		}
		/// The plants in the scene sway from the frame after they are taken.
		void UpdateWind(RayTracingRT::Backend& a_backend, std::int64_t, bool)
		{
			for (const auto& object : objects_)
				if (auto* leaf = object->kind == ObjectKind::Tree ? dynamic_cast<Leaf*>(ShapeOf(object->ref->root)->parent) : nullptr; leaf && !swaying.contains(leaf)) {
					swaying.insert(leaf);
					windInstances_[a_backend.Make()] = WindInstance{ RE::NiPointer<RE::BSGeometry>(ShapeOf(object->ref->root)), RE::NiPointer<RE::NiNode>(leaf), UINT32_MAX };
				}
		}
		void Traced(std::set<const RE::BSGeometry*>& o_shapes, std::size_t& o_instances) const
		{
			o_instances = 0;
			for (const auto* list : { &cells_, &retiring_ })
				for (const auto& cell : *list)
					if (cell->shown) {
						o_instances += cell->blas.size();
						for (const auto& geometry : cell->geometries)
							o_shapes.insert(geometry.get());
					}
			for (const auto* list : { &objects_, &retiringObjects_ })
				for (const auto& object : *list)
					for (const auto& shape : object->shapes)
						if (shape.ready && shape.shown && shape.away == RayTracingSceneTable::Why::None) {
							++o_instances;
							o_shapes.insert(shape.geometry.get());
						}
		}
		void EndFrame()
		{
			auto& roll = RayTracingSceneTable::TheRoll();
			for (auto& cell : retiring_) {
				for (std::size_t g = 0; g < cell->geometries.size(); ++g) {
					if (cell->geometryTraced[g])
						roll.Untrace(cell->geometries[g].get(), RayTracingSceneTable::Why::Building);
					roll.Drop(cell->geometries[g].get());
				}
				for (auto& tracked : cell->tracked)
					if (const auto it = trackedRefs_.find(tracked.ref.get()); it != trackedRefs_.end() && --it->second.count == 0)
						trackedRefs_.erase(it);
			}
			retiring_.clear();
			for (auto& object : retiringObjects_)
				for (auto& shape : object->shapes) {
					if (shape.registered)
						roll.Untrace(shape.geometry.get(), RayTracingSceneTable::Why::Building);
					roll.Drop(shape.geometry.get());
				}
			retiringObjects_.clear();
		}
		std::vector<RE::TESObjectREFR*> noted;
		std::map<std::uint32_t, RayTracingRT::BlasHandle> meshBlas;
		std::set<Leaf*> swaying;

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
		std::size_t checkCursor_ = 0, checkCell_ = 0, validationCursor_ = 0;
		std::atomic<bool> flushRequested_{ false };
		bool hold_ = false, transition_ = false, departingPending_ = false, loadGate_ = false, arrived_ = false, interiorEnabled_ = true, gatherInterior_ = false;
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
		FrameTimes times_{};
		RayTracingRT::Backend* gatherBackend_ = nullptr;
		std::vector<ObjectShape*> settling_;
		std::unordered_map<RayTracingRT::BlasHandle, WindInstance> windInstances_;
		std::uint32_t windPoseStatsFrame_ = UINT32_MAX, windCulled_ = 0;
		static constexpr std::uint32_t kCullAfterFrames = 8;
	};
#include "functions.inl"
}

using namespace RayTracingScene;
namespace
{
	int g_failures = 0;
	struct Case
	{
		const char* name;
		bool interior = true;
		bool late = true;                 // the statics' 3D comes after the cell's capture
		bool longFrames = true;           // 36 - 41 ms, now and then 33
		std::uint32_t noContextFrom = 0;  // from this frame on the frame-start step finds no free command list
		std::uint32_t pauseFrom = 0;
		std::uint32_t trickle = 0;        // after the loading one static more every so many frames
		bool blinks = false;              // one late static is hidden and shown by the game again and again
	};
	void Play(const Case& a_case)
	{
		g_clock = 0;
		RayTracingRT::Backend backend;
		auto scene = std::make_unique<Scene>();
		constexpr std::uint32_t kStatics = 3000, kPlants = 30, kFrames = 3600;
		std::vector<std::unique_ptr<RE::NiAVObject>> nodes;
		std::vector<std::unique_ptr<RE::TESObjectREFR>> refs;
		std::vector<Leaf*> leaves;
		RE::TESObjectCELL cell;
		cell.interior = a_case.interior;
		RE::Grid grid{ 1, &cell };
		RE::TES::GetSingleton()->interiorCell = a_case.interior ? &cell : nullptr;
		RE::TES::GetSingleton()->gridCells = a_case.interior ? nullptr : &grid;
		const auto load = [&](RE::TESObjectREFR* a_ref) {
			std::unique_ptr<RE::NiNode> root = a_ref->follow == Follow::Plant ? std::make_unique<Leaf>() : std::make_unique<RE::NiNode>();
			auto shape = std::make_unique<RE::Shape>();
			shape->worldBound = { { static_cast<float>(a_ref->id % 60) * 50.0f - 1500.0f, static_cast<float>(a_ref->id / 60) * 50.0f - 1200.0f, 300.0f }, 40.0f };
			root->Attach(shape.get());
			if (auto* leaf = dynamic_cast<Leaf*>(root.get()))
				leaves.push_back(leaf);
			a_ref->root = root.get();
			nodes.push_back(std::move(root));
			nodes.push_back(std::move(shape));
			scene->noted.push_back(a_ref);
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
		for (std::uint32_t i = 0; i < kPlants; ++i)
			add(Follow::Plant);
		if (!a_case.late)
			for (auto& ref : refs)
				load(ref.get());
		std::size_t next = a_case.late ? 0 : refs.size();
		std::map<const RE::BSGeometry*, bool> seen;
		std::uint32_t torn = 0, holes = 0, noEarly = 0, still = 0, longest = 0;
		std::size_t instances = 0;
		float lastTimer = 0.0f;
		std::uint32_t standing = 0;
		for (std::uint32_t frame = 1; frame <= kFrames; ++frame) {
			backend.now = frame;
			// The game's update: 3D arrives from 1.5 s on, 100 references a frame; the trees sway (not from 35 ms on, without the fix).
			const bool paused = a_case.pauseFrom && frame >= a_case.pauseFrom;
			const float dt = a_case.longFrames ? (frame % 5 == 0 ? 0.033f : 0.036f + 0.001f * static_cast<float>(frame % 6)) : 0.028f;
			for (int n = 0; frame > 45 && n < 100 && next < refs.size(); ++n)
				load(refs[next++].get());
			if (a_case.trickle && frame > 400 && frame % a_case.trickle == 0) {
				load(add(Follow::Baked));
				next = refs.size();
			}
			if (a_case.blinks && refs[7]->root)
				Scene::ShapeOf(refs[7]->root)->flags = frame > 600 && frame / 200 % 2 ? 1u : 0u;
			if (!paused && (dt < 0.035f || TREES_ON_LONG_FRAMES))
				for (auto* leaf : leaves)
					leaf->timer += dt;
			// Frame start, before anything is drawn.
			float interiorRect[4]{};
			const bool context = !a_case.noContextFrom || frame < a_case.noContextFrom;
			const bool early = (a_case.interior ? EARLY_INDOORS((*scene), interiorRect) : true) && context;
			noEarly += frame > 700 && !early ? 1u : 0u;
			if (early)
				scene->Poses(backend, frame, paused ? 0.0f : dt);
			// Shadow maps and depth prepass; then our work before the opaque pass; then the opaque pass.
			std::vector<float> depth;
			for (auto* leaf : leaves)
				depth.push_back(leaf->timer);
			scene->Update(backend, 1.0f, frame);
			g_clock += 10000;
			scene->Poses(backend, frame, paused ? 0.0f : dt);
			std::uint32_t moved = 0;
			for (std::size_t i = 0; i < leaves.size(); ++i)
				moved += leaves[i]->timer != depth[i] ? 1u : 0u;
			torn += moved ? 1u : 0u;
			// On long frames the leaves go on moving.
			if (!leaves.empty() && frame > 700) {
				standing = leaves[0]->timer == lastTimer && !paused ? standing + 1 : 0;
				lastTimer = leaves[0]->timer;
				longest = std::max(longest, standing);
				still += standing ? 1u : 0u;
			}
			std::set<const RE::BSGeometry*> traced;
			scene->Traced(traced, instances);
			std::uint32_t missing = 0;
			for (auto& [shape, was] : seen)
				missing += was && !traced.contains(shape) && !(shape->flags & 1u) && !(a_case.blinks && shape == Scene::ShapeOf(refs[7]->root)) ? 1u : 0u;
			holes += missing ? 1u : 0u;
			for (const auto* shape : traced)
				seen[shape] = true;
			scene->EndFrame();
		}
		std::uint32_t inChunks = 0;
		for (const auto& c : scene->cells_)
			inChunks += static_cast<std::uint32_t>(c->geometries.size());
		std::string bad;
		if (torn)
			bad += std::format(" leaves differ between the two passes in {} frames;", torn);
		if (still)
			bad += std::format(" leaves stand still in {} frames;", still);
		if (holes)
			bad += std::format(" a shadow is missing in {} frames;", holes);
		if (inChunks + 3 < kStatics)
			bad += std::format(" {} of {} statics in the chunks;", inChunks, kStatics);
		if (!a_case.noContextFrom && noEarly)
			bad += std::format(" no frame-start step in {} of {} frames;", noEarly, kFrames - 700);
		if (scene->stats_.recaptures > (a_case.blinks ? 5u : 3u))
			bad += std::format(" captured anew {} times;", scene->stats_.recaptures);
		if (RayTracingSceneTable::TheRoll().Faults())
			bad += std::format(" the roll's calls do not fit: {};", RayTracingSceneTable::TheRoll().Faults());
		g_failures += bad.empty() ? 0 : 1;
		std::printf("%s  %-66s chunk shapes %4u, instances %4zu, captured anew %u%s\n", bad.empty() ? "ok  " : "FAIL", a_case.name, inChunks, instances, scene->stats_.recaptures,
			bad.empty() ? "" : (" |" + bad).c_str());
	}
}

int main()
{
	Play({ .name = "indoors, 3D there at the capture, long frames", .late = false });
	Play({ .name = "indoors, 3D after the capture, 28 ms", .longFrames = false });
	Play({ .name = "indoors, 3D after the capture, long frames (the Blue Palace)" });
	Play({ .name = "the same, paused from frame 1500 on", .pauseFrom = 1500 });
	Play({ .name = "indoors, 3D there, frame-start step without a free list from 1000 on", .late = false, .noContextFrom = 1000 });
	Play({ .name = "outdoors, 3D after the capture, long frames", .interior = false });
	Play({ .name = "indoors, late, then one static more every 200 frames", .trickle = 200 });
	Play({ .name = "indoors, late, one of them hidden and shown again and again", .blinks = true });
	std::printf("%d of 8 cases fail\n", g_failures);
	return g_failures ? 1 : 0;
}
