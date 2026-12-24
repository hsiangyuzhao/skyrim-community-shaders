#pragma once

#include "Utils/LightShadowRecord.h"

#include <d3d11.h>
#include <intrin.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <bit>
#include <format>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

/**
 * @brief The game's scene as LightShadow::Record reads it: SkyrimSE.exe 1.5.97, by offset.
 *
 * No engine headers: tools/light_shadow_engine_test.cpp runs this file on objects laid out in plain memory. LightShadowCache.cpp fills in
 * EngineClasses and checks the offsets against the engine headers where those name them.
 */
namespace LightShadow
{
	template <class T>
	T At(const void* a_base, std::size_t a_offset)
	{
		T value;
		std::memcpy(&value, static_cast<const std::uint8_t*>(a_base) + a_offset, sizeof(T));
		return value;
	}

	/// The space the vertices of a mesh fill, in its own coordinates. Measured from the engine's copy of them, a number of vertices per frame.
	struct Extent
	{
		bool known = false;
		bool never = false;         ///< there is no copy, or it does not hold any more: the mesh may be anywhere
		std::uint32_t vertices = 0;
		std::uint32_t version = 1;
		Sphere sphere;
	};

	/**
	 * @brief Meshes and textures rewritten in place: their address stays, so the fields do not tell.
	 *
	 * What is in a kept map is watched (one bit per hash, only ever cleared as a whole). A write that hits a bit is noted, on whatever thread it
	 * happens; Take() hands the notes to the render thread, which keeps those that are of something in a record (RecordedResources), for this
	 * frame and the next.
	 */
	class RewrittenResources
	{
	public:
		static void Watch(const void* a_resource)
		{
			const std::size_t bit = Bit(a_resource);
			bits[bit >> 6].fetch_or(1ull << (bit & 63), std::memory_order_relaxed);
			watching.store(true, std::memory_order_relaxed);
		}
		/// Any thread.
		static void Note(const void* a_resource)
		{
			if (!watching.load(std::memory_order_relaxed))
				return;
			const std::size_t bit = Bit(a_resource);
			if (!(bits[bit >> 6].load(std::memory_order_relaxed) >> (bit & 63) & 1))
				return;
			const std::scoped_lock hold(lock);
			if (std::find(noted.begin(), noted.end(), a_resource) == noted.end())
				noted.push_back(a_resource);
			anyNoted.store(true, std::memory_order_release);
		}
		static void Take()
		{
			if (!anyNoted.load(std::memory_order_acquire))
				return;
			const std::scoped_lock hold(lock);
			std::copy_if(noted.begin(), noted.end(), std::back_inserter(now), Recorded);
			if (ever.size() > 4096)
				ever.clear();
			ever.insert(noted.begin(), noted.end());
			noted.clear();
			anyNoted.store(false, std::memory_order_relaxed);
		}
		/// True: there were writes before the frame that ends here.
		static bool NextFrame()
		{
			const bool missed = !before.empty();
			before.swap(now);
			now.clear();
			Take();
			return missed;
		}
		static void Forget()
		{
			if (!watching.load(std::memory_order_relaxed))
				return;
			watching.store(false, std::memory_order_relaxed);
			for (auto& word : bits)
				word.store(0, std::memory_order_relaxed);
			Take();
			now.clear();
			before.clear();
		}
		/// Rewritten at some time while it was watched: the engine's own copy of it may be the old one. (An address may be another's by now.)
		[[nodiscard]] static bool Ever(const void* a_resource) { return ever.contains(a_resource); }
		[[nodiscard]] static bool Any() { return !now.empty() || !before.empty(); }
		[[nodiscard]] static bool Has(const void* a_resource)
		{
			return a_resource && (std::find(now.begin(), now.end(), a_resource) != now.end() || std::find(before.begin(), before.end(), a_resource) != before.end());
		}

	private:
		static std::size_t Bit(const void* a_resource) { return static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(a_resource) >> 4) * 0x9E3779B97F4A7C15ull >> 48); }

		static bool Recorded(const void* a_resource);

		static inline std::array<std::atomic<std::uint64_t>, 1024> bits{};
		static inline std::atomic<bool> watching{ false }, anyNoted{ false };
		static inline std::mutex lock;
		static inline std::vector<const void*> noted;        // guarded by lock
		static inline std::vector<const void*> now, before;  // render thread
		static inline std::unordered_set<const void*> ever;  // render thread
	};

	/**
	 * @brief The meshes and textures of all records, each once.
	 *
	 * They are held, so that no other one can come to the same address while it is compared by address. Render thread only.
	 */
	class RecordedResources
	{
	public:
		struct Entry
		{
			winrt::com_ptr<ID3D11DeviceChild> resource;
			std::uint32_t uses = 0;
			bool idle = false;                             ///< it was used, and is not any more
			Extent extent;                                 ///< of a vertex buffer
			std::vector<std::unique_ptr<Extent>> others;   ///< ... with another number of vertices
		};
		/// One use of an entry.
		class Use
		{
		public:
			Use() = default;
			explicit Use(Entry& a_entry) :
				entry(&a_entry) { ++a_entry.uses; }
			Use(Use&& a_other) noexcept :
				entry(std::exchange(a_other.entry, nullptr)) {}
			Use& operator=(Use&& a_other) noexcept
			{
				std::swap(entry, a_other.entry);
				return *this;
			}
			~Use()
			{
				if (entry && --entry->uses == 0) {
					entry->resource = nullptr;
					entry->idle = true;
					++unused;
				}
			}

		private:
			Entry* entry = nullptr;
		};

		static Entry& Of(const void* a_resource)
		{
			auto& entry = entries[a_resource];
			if (!entry.uses) {
				unused -= entry.idle;
				entry = {};
				entry.resource.copy_from(static_cast<ID3D11DeviceChild*>(const_cast<void*>(a_resource)));
				RewrittenResources::Watch(a_resource);
			}
			return entry;
		}
		[[nodiscard]] static bool Has(const void* a_resource) { return Find(a_resource) != nullptr; }
		/// The extent of a vertex buffer that is in a record. Null: it is not, or not with so many vertices.
		[[nodiscard]] static Extent* ExtentOf(const void* a_resource, std::uint32_t a_vertices)
		{
			auto* const entry = Find(a_resource);
			return entry ? ExtentOf(*entry, a_vertices, false) : nullptr;
		}
		static Extent* ExtentOf(Entry& a_entry, std::uint32_t a_vertices, bool a_make)
		{
			if (!a_entry.extent.vertices && a_make)
				a_entry.extent.vertices = a_vertices;
			if (a_entry.extent.vertices == a_vertices)
				return &a_entry.extent;
			for (const auto& other : a_entry.others)
				if (other->vertices == a_vertices)
					return other.get();
			if (!a_make)
				return nullptr;
			a_entry.others.push_back(std::make_unique<Extent>());
			a_entry.others.back()->vertices = a_vertices;
			return a_entry.others.back().get();
		}
		/// Between frames: entries nobody uses any more go when there are many.
		static void Sweep()
		{
			if (unused > 1024 && unused * 2 > entries.size()) {
				std::erase_if(entries, [](const auto& a_pair) { return !a_pair.second.uses; });
				unused = 0;
			}
		}

	private:
		static Entry* Find(const void* a_resource)
		{
			const auto it = entries.find(a_resource);
			return it != entries.end() && it->second.uses ? &it->second : nullptr;
		}
		struct Hash
		{
			std::size_t operator()(const void* a_resource) const { return static_cast<std::size_t>((reinterpret_cast<std::uintptr_t>(a_resource) >> 4) * 0x9E3779B97F4A7C15ull >> 20); }
		};
		// Never destroyed: D3D is gone first when the game ends. A light that comes brings thousands at once: they come from a pool.
		static inline auto& pool = *new std::pmr::unsynchronized_pool_resource;
		static inline auto& entries = *new std::pmr::unordered_map<const void*, Entry, Hash>(16384, &pool);
		static inline std::size_t unused = 0;
	};
	inline bool RewrittenResources::Recorded(const void* a_resource) { return RecordedResources::Has(a_resource); }

	/// Addresses in the game.
	struct EngineClasses
	{
		/// The walks (OnVisible, vfunc 0x34) that hand over a node's children and nothing else, whose conditions NodeState holds.
		std::array<std::uintptr_t, 12> nodeWalks{};
		std::uintptr_t billboardWalk = 0;  ///< the children, turned towards the camera by the main view's walk on another thread
		std::uintptr_t bspWalk = 0;        ///< also one of nodeWalks: the children in the first two places
		std::uintptr_t shapeWalk = 0, segmentsWalk = 0, meshLodWalk = 0, lodPartsWalk = 0;
		const void* lightingRtti = nullptr;  ///< NiRTTI of BSLightingShaderProperty
		/// The vertices of a shape in its own coordinates, three numbers each, from the engine's copy. False: they are not known.
		bool (*positions)(const void* a_shape, std::vector<float>& o_positions) = nullptr;
	};

	/// What is compared is what decides, in the engine's code, whether a light's scene walk goes to an object (BSCullingProcess::Process1
	/// 140D50C80, BSParabolicCullingProcess::Process1 14132C2B0, the objects' OnVisible), whether a shadow draw is made of it (1412CA9C0,
	/// BSLightingShaderProperty 1412C7220) and what is drawn (1413088C0, 141307160 by shape type, Utility.hlsl).
	struct EngineScene
	{
		/// NiAVObject
		using Object = const void*;

		static inline EngineClasses classes;

		/// The light's walk asks for the pre-processed answer of an object (flags 12 and 20: 140D50CC0). Hemisphere and omni lights never do.
		bool preprocess = true;

		// ---- what cannot be still ------------------------------------------------------------------------------------------------------------

		enum Why : std::uint8_t
		{
			kStill = LightShadow::kMayBeStill,
			kOwnWalk = LightShadow::kOwnWalk,  ///< from a node with a walk of its own (decals, ShadowSceneNode, another plugin's), or a shape with one
			kNestedRoot = LightShadow::kNested,  ///< a root below another root (Record)
			kBillboard,
			kCharacter,
			kSkinned,
			kParticles,     ///< shape types 1, 2
			kDynamicMesh,   ///< 4, 11: vertices written every frame
			kLandLod,       ///< 9: its segments' textures come from elsewhere (1413076DA)
			kInstances,     ///< 10: draws the groups the last walk of any light or the main view found visible (140D47012)
			kLines,         ///< 12, 13
			kOtherType,
			kShaderMoves,   ///< the vertex shader moves it with time or with the player
			kNoMesh,
			kRewritable,    ///< a mesh in memory that can be written without being noticed
			kDrawnTexture,  ///< the GPU may draw on its alpha texture
			kForeignFade,   ///< its fade node is not above it, so nothing says that it still exists
			kWhyCount
		};
		static constexpr std::uint8_t kNamed = kForeignFade;  ///< Flow::Light::named: which objects these are is not known from the code
		static constexpr std::array<const char*, kWhyCount> kWhyNames = { "", "own_walk", "nested_root", "billboard", "character", "skinned", "particles", "dynamic_mesh", "land_lod", "instances",
			"lines", "other_type", "shader_moves", "no_mesh", "rewritable_mesh", "drawn_texture", "foreign_fade" };

		// ---- what is compared -----------------------------------------------------------------------------------------------------------------

		// NiAVObject flags that matter: hidden (0), always draw (11), pre-processed and its answer (12, 20), ignore fade (15), mesh LOD (27).
		static constexpr std::uint32_t kPreprocessFlags = 1u << 12 | 1u << 20;
		static constexpr std::uint32_t kHiddenFlag = 1u << 0;
		static constexpr std::uint32_t kNodeFlags = kHiddenFlag | 1u << 11 | 1u << 15;
		static constexpr std::uint32_t kShapeFlags = kNodeFlags | 1u << 27;

		struct NodeState
		{
			const void* table = nullptr;
			const void* reference = nullptr;       ///< what it is the 3D of
			const void* multiBound = nullptr;
			std::array<float, 8> multiBoundBox{};  ///< centre and size
			std::uint32_t multiBoundMode = 0;
			std::uint32_t flags = 0;
			std::int32_t active = 0;       ///< NiSwitchNode
			std::uint8_t upToDate = 1;     ///< NiSwitchNode: the walk does not have to update the active child first (140C63B24)
			std::uint8_t shown = 1;        ///< BSFadeNode: the walk goes on below it
			std::uint8_t isSwitch = 0, isFade = 0, isMultiBound = 0;
			std::uint8_t isBsp = 0;        ///< NiBSPNode: the walk goes to what is in the first two places
			std::uint8_t isRoot = 0;       ///< the walk starts from it: whether it is hidden is no part of its state (RootsOf)

			bool operator==(const NodeState&) const = default;
		};

		struct Look
		{
			const void* table;
			const void* alpha;
			const void* property;
			const void* mesh;
			const void* vertices;
			const void* indices;
			const void* skin;
			const void* material;
			const void* fadeNode;
			const void* effect;
			const void* texture;      ///< alpha tested only, with the next two and clamp
			const void* textureData;
			const void* partsData;    ///< types 6 to 8: +0x160
			float uv[8];
			std::uint64_t vertexDesc;
			std::uint64_t propertyFlags;
			std::uint64_t segments;   ///< type 8: a hash of the list
			std::uint32_t parts[8];   ///< types 5 to 8: triangle counts
			std::int32_t clamp;
			std::uint32_t alphaFlags;  ///< and the threshold
			float world[13];
			Sphere bound;
			std::uint32_t triangles;  ///< and vertices
			std::uint32_t flags;
			std::uint8_t type;
			std::uint8_t drawFlags;   ///< +0x109: another way to draw it (1413084EF)
			std::uint8_t lod;
			std::uint8_t solid;       ///< not faded: only then does it cast
			std::uint8_t effectOn;
			std::uint8_t lighting;    ///< a BSLightingShaderProperty (nothing else casts in a light's map)
			std::uint8_t root;        ///< as NodeState::isRoot
		};
		static_assert(std::is_trivially_copyable_v<Look>);
		struct ShapeState
		{
			Look look{};
			RecordedResources::Use vertices, indices, texture;  // (the scene's objects themselves are not held)
			Extent* extent = nullptr;                           ///< shared by all shapes with these vertices
		};

		// ---- Record's questions --------------------------------------------------------------------------------------------------------------

		static bool IsShape(Object a_object) { return Ask(a_object, 7) != nullptr; }  // AsGeometry
		static bool Hidden(Object a_object) { return At<std::uint32_t>(a_object, 0xF4) & 1u; }
		static std::span<const Object> Kids(Object a_object)
		{
			// NiNode::children (+0x110): the array and the count its OnVisible goes through (140C58C70).
			auto* const data = At<const Object*>(a_object, 0x118);
			return { data, data ? At<std::uint16_t>(a_object, 0x122) : std::size_t{ 0 } };
		}
		static Object Parent(Object a_object) { return At<Object>(a_object, 0x30); }
		static Sphere BoundOf(Object a_object) { return At<Sphere>(a_object, 0xE4); }

		/// The space a shape's image comes from: around its vertices and the engine's bound, which may be too small or never made. Anywhere
		/// (radius 1e30) while its vertices are not measured.
		static Sphere Space(const ShapeState& a_state) { return SpaceOf(a_state.extent, a_state.look.world, a_state.look.bound); }
		/// ... of a shape as it is now.
		static Sphere SpaceNow(Object a_object)
		{
			float world[13];
			std::memcpy(world, static_cast<const std::uint8_t*>(a_object) + 0x7C, sizeof(world));
			const void* const mesh = At<const void*>(a_object, 0x138);
			const auto* const extent = mesh ? RecordedResources::ExtentOf(At<const void*>(mesh, 0x00), At<std::uint16_t>(a_object, 0x15A)) : nullptr;
			return SpaceOf(extent, world, BoundOf(a_object));
		}
		static std::uint32_t SpaceVersion(const ShapeState& a_state) { return a_state.extent ? a_state.extent->version : 0; }
		static bool Measured(const ShapeState& a_state) { return a_state.extent && a_state.extent->known; }
		/// Measures a shape's mesh if that has not been done and this frame has vertices left (else false). Of a shape that has just been compared.
		static bool Measure(Object a_object, const ShapeState& a_state)
		{
			auto* const extent = a_state.extent;
			if (!extent || extent->known || extent->never)
				return true;
			if (verticesLeft <= 0)
				return false;
			static std::vector<float> positions;
			extent->known = classes.positions && classes.positions(a_object, positions) && Around(positions, extent->sphere);
			extent->never = !extent->known;
			++extent->version;
			verticesLeft -= static_cast<int>(At<std::uint16_t>(a_object, 0x15A));
			return true;
		}
		/// A sphere around points. False: there are none, or they are no numbers.
		static bool Around(std::span<const float> a_points, Sphere& o_sphere)
		{
			if (a_points.size() < 3)
				return false;
			float low[3] = { a_points[0], a_points[1], a_points[2] }, high[3] = { low[0], low[1], low[2] };
			for (std::size_t i = 3; i + 2 < a_points.size(); i += 3)
				for (std::size_t k = 0; k < 3; ++k)
					low[k] = std::min(low[k], a_points[i + k]), high[k] = std::max(high[k], a_points[i + k]);
			const float centre[3] = { (low[0] + high[0]) * 0.5f, (low[1] + high[1]) * 0.5f, (low[2] + high[2]) * 0.5f };
			float most = 0.0f;
			bool finite = true;
			for (std::size_t i = 0; i + 2 < a_points.size(); i += 3) {
				const float d[3] = { a_points[i] - centre[0], a_points[i + 1] - centre[1], a_points[i + 2] - centre[2] };
				const float square = d[0] * d[0] + d[1] * d[1] + d[2] * d[2];
				finite &= square >= 0.0f && square < 1e20f;
				most = std::max(most, square);
			}
			o_sphere = { centre[0], centre[1], centre[2], std::sqrt(most) };
			return finite;
		}
		/// Around a_sphere (in a shape's own coordinates) placed in the world, and around the shape's bound. a_world: rotation (row by row),
		/// translation, scale.
		static Sphere Place(const Sphere& a_sphere, const float (&a_world)[13], const Sphere& a_bound)
		{
			const auto& s = a_sphere;
			const float* const m = a_world;
			float square = 0.0f, off = 0.0f;  // of the rotation: how long it makes a vector at most
			for (int r = 0; r < 3; ++r)
				for (int k = r; k < 3; ++k) {
					const float dot = m[r * 3] * m[k * 3] + m[r * 3 + 1] * m[k * 3 + 1] + m[r * 3 + 2] * m[k * 3 + 2];
					if (k == r)
						square += dot, off = std::max(off, std::abs(dot - 1.0f));
					else
						off = std::max(off, std::abs(dot));
				}
			const float stretch = off < 1e-3f ? 1.002f : std::sqrt(square) * 1.002f, scale = m[12];
			Sphere space{ (m[0] * s.x + m[1] * s.y + m[2] * s.z) * scale + m[9], (m[3] * s.x + m[4] * s.y + m[5] * s.z) * scale + m[10], (m[6] * s.x + m[7] * s.y + m[8] * s.z) * scale + m[11],
				s.r * stretch * std::abs(scale) + 0.1f };
			if (a_bound.r > 0.0f) {
				const float d[3] = { a_bound.x - space.x, a_bound.y - space.y, a_bound.z - space.z };
				space.r = std::max(space.r, std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]) + a_bound.r);
			}
			return space;
		}
		/// Vertices measured in a frame.
		static constexpr int kVerticesPerFrame = 30000;
		static void NewFrame()
		{
			verticesLeft = kVerticesPerFrame;
			RecordedResources::Sweep();
		}

		std::uint8_t Unkept(Object a_object) const { return Unkept(a_object, IsShape(a_object)); }
		std::uint8_t Unkept(Object a_object, bool a_isShape) const { return a_isShape ? UnkeptShape(a_object) : UnkeptNode(a_object); }

		/// a_root: the walk starts from it.
		void Read(Object a_object, NodeState& o_state, bool a_root = false) const
		{
			o_state = {};
			o_state.isRoot = a_root;
			o_state.isBsp = WalkOf(a_object) == classes.bspWalk;
			o_state.isSwitch = Ask(a_object, 4) != nullptr;
			o_state.isFade = Ask(a_object, 5) != nullptr;
			o_state.isMultiBound = Ask(a_object, 6) != nullptr;
			ReadNode(a_object, o_state);
		}
		bool Same(Object a_object, const NodeState& a_state) const
		{
			if (At<const void*>(a_object, 0) != a_state.table)
				return false;  // another class: what follows would not be its fields
			NodeState now;
			now.isSwitch = a_state.isSwitch, now.isFade = a_state.isFade, now.isMultiBound = a_state.isMultiBound, now.isBsp = a_state.isBsp, now.isRoot = a_state.isRoot;
			ReadNode(a_object, now);
			return now == a_state;
		}
		/// Which children the walk goes to depends on their place in the list.
		static bool ByPlace(const NodeState& a_state) { return a_state.isSwitch || a_state.isBsp; }
		/// What Unkept's answer about a node depends on.
		static void ReadClass(Object a_object, NodeState& o_state)
		{
			o_state = {};
			o_state.table = At<const void*>(a_object, 0);
			o_state.reference = At<const void*>(a_object, 0xF8);
		}
		static bool SameClass(Object a_object, const NodeState& a_state) { return At<const void*>(a_object, 0) == a_state.table && At<const void*>(a_object, 0xF8) == a_state.reference; }
		static void ReadClass(Object a_object, ShapeState& o_state)
		{
			o_state = {};
			o_state.look.table = At<const void*>(a_object, 0);
		}
		static bool SameClass(Object a_object, const ShapeState& a_state) { return At<const void*>(a_object, 0) == a_state.look.table; }
		/// Of a shape Unkept() has nothing against.
		void Read(Object a_object, ShapeState& o_state, bool a_root = false) const
		{
			ReadLook(a_object, FadeNodeOf(a_object), a_root, o_state.look);
			const auto use = [](const void* a_resource) { return a_resource ? RecordedResources::Use(RecordedResources::Of(a_resource)) : RecordedResources::Use(); };
			o_state.indices = use(o_state.look.indices);
			o_state.texture = use(o_state.look.textureData);
			o_state.extent = nullptr;
			if (!o_state.look.vertices) {
				o_state.vertices = {};
				return;
			}
			auto& entry = RecordedResources::Of(o_state.look.vertices);
			o_state.vertices = RecordedResources::Use(entry);
			o_state.extent = RecordedResources::ExtentOf(entry, At<std::uint16_t>(a_object, 0x15A), true);
			if (!o_state.extent->never && RewrittenResources::Ever(o_state.look.vertices)) {
				o_state.extent->known = false;
				o_state.extent->never = true;
				++o_state.extent->version;
			}
		}
		bool Same(Object a_object, const ShapeState& a_state) const
		{
			if (At<const void*>(a_object, 0) != a_state.look.table)
				return false;  // another class: what follows would not be its fields
			Look now;
			ReadLook(a_object, a_state.look.fadeNode, a_state.look.root, now);
			if (std::memcmp(&now, &a_state.look, sizeof(Look)) != 0)
				return false;
			return !RewrittenResources::Any() || !Rewritten(now);
		}
		/// The names of what is not as it was.
		std::string Difference(Object a_object, const ShapeState& a_state) const
		{
			if (At<const void*>(a_object, 0) != a_state.look.table)
				return "class";
			Look now;
			ReadLook(a_object, a_state.look.fadeNode, a_state.look.root, now);
			struct Field
			{
				const char* name;
				std::size_t offset, size;
			};
#define LOOK_FIELD(a_name, a_member) Field{ a_name, offsetof(Look, a_member), sizeof(Look::a_member) }
			static constexpr Field fields[] = { LOOK_FIELD("alpha property", alpha), LOOK_FIELD("shader property", property), LOOK_FIELD("mesh", mesh), LOOK_FIELD("vertices", vertices),
				LOOK_FIELD("indices", indices), LOOK_FIELD("skin", skin), LOOK_FIELD("material", material), LOOK_FIELD("fade node", fadeNode), LOOK_FIELD("effect", effect), LOOK_FIELD("texture", texture),
				LOOK_FIELD("texture data", textureData), LOOK_FIELD("parts", partsData), LOOK_FIELD("texture placement", uv), LOOK_FIELD("vertex layout", vertexDesc), LOOK_FIELD("shader flags", propertyFlags),
				LOOK_FIELD("segments", segments), LOOK_FIELD("part sizes", parts), LOOK_FIELD("texture clamp", clamp), LOOK_FIELD("alpha flags", alphaFlags), LOOK_FIELD("transform", world), LOOK_FIELD("bound", bound),
				LOOK_FIELD("triangles", triangles), LOOK_FIELD("flags", flags), LOOK_FIELD("type", type), LOOK_FIELD("draw flags", drawFlags), LOOK_FIELD("level of detail", lod), LOOK_FIELD("fade", solid),
				LOOK_FIELD("effect texture", effectOn), LOOK_FIELD("shader", lighting) };
#undef LOOK_FIELD
			std::string text;
			for (const auto& field : fields)
				if (std::memcmp(reinterpret_cast<const char*>(&now) + field.offset, reinterpret_cast<const char*>(&a_state.look) + field.offset, field.size) != 0)
					text += (text.empty() ? "" : ", ") + std::string(field.name);
			return !text.empty() ? text : RewrittenResources::Any() && Rewritten(now) ? "contents rewritten" : "a field, for a moment";
		}
		/// What 1412CA1E8 does for every shape the walk hands to the light.
		static void Mark(Object a_object, std::uint32_t a_bit)
		{
			if (auto* const bits = Marks(a_object); bits && (*bits & a_bit) != a_bit)
				*bits |= a_bit;
		}

		/// What a walk reads of the volume a portal-strict light sees a room through (BSCompoundFrustum; 140D5A2B0, 140D5C300, 140D5C3A0), and
		/// nothing else. The engine makes these in a pool it shares between all lights and the main view and does not clear them, so what it did
		/// not write (a test's jumps where it is none, the planes that are off) is whatever another volume left there.
		static std::uint64_t VolumeHash(Object a_volume)
		{
			const auto* const groups = At<const std::uint8_t*>(a_volume, 0x00);
			const auto* const tests = At<const std::uint8_t*>(a_volume, 0x18);
			const auto count = At<std::int32_t>(a_volume, 0xBC);
			std::uint64_t hash = 0x9E3779B97F4A7C15ull;
			if (count <= 0 || !tests)
				return hash;  // the walk goes by the light's own planes alone (140D50D59)
			const auto word = [tests](std::int64_t a_test, std::size_t a_offset) { return At<std::uint32_t>(tests, static_cast<std::size_t>(a_test) * 12 + a_offset); };
			const auto planes = [&](std::uint32_t a_group) {
				if (!groups || a_group >= At<std::uint32_t>(a_volume, 0x10))
					return;
				const auto* const group = groups + a_group * std::size_t{ 0x70 };
				const auto on = At<std::uint32_t>(group, 0x60);
				for (std::size_t i = 0; i < 6; ++i)
					if (on >> i & 1)
						Mix(hash, group + i * 16, 16);
			};
			const bool linked = At<std::uint8_t>(a_volume, 0xC5) != 0;  // the jumps are worked out (140D5BC00); else the walk does that first
			const auto first = linked ? At<std::int32_t>(a_volume, 0xC0) : 0;
			const std::int32_t tested = std::min(count, At<std::int32_t>(a_volume, 0x28));
			const std::uint32_t head[4] = { static_cast<std::uint32_t>(count), static_cast<std::uint32_t>(first), At<std::uint8_t>(a_volume, 0xC4),
				linked };  // nothing to test: `first` says whether everything is seen or nothing (140D5BC73)
			Mix(hash, head, sizeof(head));
			for (std::int64_t i = std::max(first, 0); i < tested; ++i) {
				const std::uint32_t kind = word(i, 0);
				Mix(hash, &kind, sizeof(kind));
				if ((kind != 7 && kind != 8) || i + 1 >= tested)
					continue;
				const std::uint32_t test[3] = { word(i + 1, 0), linked ? word(i, 4) : 0u, linked ? word(i, 8) : 0u };  // its planes, and where to go on
				Mix(hash, test, sizeof(test));
				planes(test[0]);
				++i;
			}
			return hash;
		}

		/// Of something that is about to be read for the first time.
		static void PrefetchNew(Object a_object)
		{
			for (const std::size_t offset : { std::size_t{ 0x00 }, std::size_t{ 0x7C }, std::size_t{ 0xE4 }, std::size_t{ 0x120 }, std::size_t{ 0x150 } })
				Fetch(a_object, offset);
		}
		static void PrefetchNode(Object a_object)
		{
			Fetch(a_object, 0xE4);
			Fetch(a_object, 0x118);
		}
		static void PrefetchShape(Object a_object, const ShapeState& a_state)
		{
			for (const std::size_t offset : { std::size_t{ 0x7C }, std::size_t{ 0xE4 }, std::size_t{ 0x120 }, std::size_t{ 0x158 } })
				Fetch(a_object, offset);
			Fetch(a_state.look.property, 0x38);
			Fetch(a_state.look.property, 0x70);
			Fetch(a_state.look.material, 0x48);
			Fetch(a_state.look.mesh, 0x00);
			Fetch(a_state.look.alpha, 0x30);
			Fetch(a_state.look.fadeNode, 0x130);
		}

		// ---- the report of a self-check that failed ------------------------------------------------------------------------------------------

		/// A shape's memory: address, shape, property, material, alpha property, mesh.
		using Raw = std::array<std::uint32_t, 144>;
		struct RawPart
		{
			const char* name;
			std::size_t from, size;
		};
		static constexpr RawPart kRawParts[] = { { "object", 0x00, 0x08 }, { "shape", 0x30, 0x128 }, { "property", 0x30, 0x58 }, { "material", 0x08, 0x90 }, { "alpha", 0x30, 0x08 },
			{ "mesh", 0x00, 0x20 } };
		static_assert(0x08 + 0x128 + 0x58 + 0x90 + 0x08 + 0x20 == sizeof(Raw));
		static Raw ReadRaw(Object a_object)
		{
			Raw raw{};
			const void* const property = At<const void*>(a_object, 0x128);
			const void* const bases[] = { &a_object, a_object, property, property ? At<const void*>(property, 0x78) : nullptr, At<const void*>(a_object, 0x120), At<const void*>(a_object, 0x138) };
			auto* to = reinterpret_cast<std::uint8_t*>(raw.data());
			for (std::size_t i = 0; i < std::size(kRawParts); ++i) {
				if (bases[i])
					std::memcpy(to, static_cast<const std::uint8_t*>(bases[i]) + kRawParts[i].from, kRawParts[i].size);
				to += kRawParts[i].size;
			}
			return raw;
		}
		static std::string DescribeRaw(const Raw& a_before, const Raw& a_now)
		{
			if (a_before[0] != a_now[0] || a_before[1] != a_now[1])
				return " (not there at the last good check)";
			std::string text;
			std::size_t word = 0;
			int changed = 0;
			for (const auto& part : kRawParts)
				for (std::size_t offset = 0; offset < part.size; offset += 4, ++word)
					if (a_before[word] != a_now[word] && ++changed <= 12)
						text += std::format(" {}+{:03X}: {:08X} -> {:08X}", part.name, part.from + offset, a_before[word], a_now[word]);
			if (!changed)
				return " no field changed since the last good check: the mesh or texture itself did, or something outside these objects";
			if (changed > 12)
				text += std::format(" and {} more", changed - 12);
			return text;
		}
		static std::string Describe(Object a_object)
		{
			const auto name = [](Object a_named) {
				const char* const text = At<const char*>(a_named, 0x10);
				return text ? text : "";
			};
			std::string text = std::format("'{}'", name(a_object));
			std::uint32_t reference = 0;
			int level = 0;
			for (Object node = Parent(a_object); node && level < 64; node = Parent(node), ++level) {
				if (level < 3)
					text += std::format(" < '{}'", name(node));
				if (const void* owner = At<const void*>(node, 0xF8); owner && !reference)
					reference = At<std::uint32_t>(owner, 0x14);
			}
			return text + std::format(", reference {:08X}", reference);
		}

	private:
		static inline int verticesLeft = kVerticesPerFrame;
		static Sphere SpaceOf(const Extent* a_extent, const float (&a_world)[13], const Sphere& a_bound)
		{
			return a_extent && a_extent->known ? Place(a_extent->sphere, a_world, a_bound) : Sphere{ 0.0f, 0.0f, 0.0f, 1e30f };
		}
		static std::uint32_t* Marks(Object a_object)
		{
			const void* const property = At<const void*>(a_object, 0x128);
			auto* const lit = property ? static_cast<std::uint8_t*>(At<void*>(property, 0x70)) : nullptr;
			return lit ? reinterpret_cast<std::uint32_t*>(lit + 0x1C) : nullptr;
		}
		static void Fetch(const void* a_base, std::size_t a_offset) { _mm_prefetch(static_cast<const char*>(a_base) + a_offset, _MM_HINT_T0); }
		/// NiObject's casts: virtual functions without arguments that answer the object or null.
		static const void* Ask(Object a_object, std::size_t a_slot)
		{
			return reinterpret_cast<const void* (*)(const void*)>(At<const std::uintptr_t*>(a_object, 0)[a_slot])(a_object);
		}
		static std::uintptr_t WalkOf(Object a_object) { return At<const std::uintptr_t*>(a_object, 0)[0x34]; }

		static std::uint8_t UnkeptNode(Object a_object)
		{
			if (const std::uintptr_t walk = WalkOf(a_object); std::find(classes.nodeWalks.begin(), classes.nodeWalks.end(), walk) == classes.nodeWalks.end())
				return walk == classes.billboardWalk ? kBillboard : kOwnWalk;
			// NiAVObject::userData: the reference this is the 3D of. TESForm::formType 62: a character.
			const void* const reference = At<const void*>(a_object, 0xF8);
			return reference && At<std::uint8_t>(reference, 0x1A) == 62 ? kCharacter : kStill;
		}
		static std::uint8_t UnkeptShape(Object a_object)
		{
			std::uintptr_t walk = classes.shapeWalk;
			switch (At<std::uint8_t>(a_object, 0x150)) {
			case 3:  // BSTriShape
			case 7:  // BSMultiIndexTriShape: its second index list is for passes of kind 12, which 1412C7220 never makes for a shadow map
				break;
			case 5:  // BSMeshLODTriShape
				walk = classes.meshLodWalk;
				break;
			case 6:  // BSLODMultiIndexTriShape
				walk = classes.lodPartsWalk;
				break;
			case 8:  // BSSubIndexTriShape
				walk = classes.segmentsWalk;
				break;
			case 1:
			case 2:
				return kParticles;
			case 4:
			case 11:
				return kDynamicMesh;
			case 9:
				return kLandLod;
			case 10:
				return kInstances;
			case 12:
			case 13:
				return kLines;
			default:
				return kOtherType;
			}
			if (WalkOf(a_object) != walk)
				return kOwnWalk;
			if (At<const void*>(a_object, 0x130))
				return kSkinned;
			const void* const property = At<const void*>(a_object, 0x128);
			if (!property)
				return kStill;  // the walk does not hand it to the light
			const void* const mesh = At<const void*>(a_object, 0x138);
			if (!mesh || !At<const void*>(mesh, 0x00))
				return kNoMesh;
			for (const std::size_t offset : { std::size_t{ 0x00 }, std::size_t{ 0x08 } })
				if (auto* const buffer = At<ID3D11Buffer*>(mesh, offset)) {
					D3D11_BUFFER_DESC desc{};
					buffer->GetDesc(&desc);
					if (desc.Usage == D3D11_USAGE_DYNAMIC || desc.BindFlags & D3D11_BIND_UNORDERED_ACCESS)
						return kRewritable;
				}
			const auto flags = At<std::uint64_t>(property, 0x38);
			if (flags & 1ull << 1)  // kSkinned
				return kSkinned;
			if (flags & (1ull << 33 | 1ull << 45 | 1ull << 61))  // kLODLandscape, kBillboard, kTreeAnim
				return kShaderMoves;
			if (IsLighting(property)) {
				const void* const fadeNode = At<const void*>(property, 0x60);
				if (fadeNode && !IsAbove(fadeNode, a_object))
					return kForeignFade;
				if (const void* const texture = AlphaTexture(a_object, property))
					if (const void* const data = At<const void*>(texture, 0x48); data && At<const void*>(data, 0x00)) {
						D3D11_TEXTURE2D_DESC desc{};
						At<ID3D11Texture2D*>(data, 0x00)->GetDesc(&desc);
						if (desc.BindFlags & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS))
							return kDrawnTexture;
					}
			}
			return kStill;
		}
		static bool IsAbove(Object a_node, Object a_object)
		{
			int level = 0;
			for (Object node = Parent(a_object); node && level < 256; node = Parent(node), ++level)
				if (node == a_node)
					return true;
			return false;
		}
		static const void* FadeNodeOf(Object a_object)
		{
			const void* const property = At<const void*>(a_object, 0x128);
			return property ? At<const void*>(property, 0x60) : nullptr;
		}
		/// The diffuse texture (NiSourceTexture) if the shape is alpha tested.
		static const void* AlphaTexture(Object a_object, const void* a_property)
		{
			const void* const alpha = At<const void*>(a_object, 0x120);
			const void* const material = At<const void*>(a_property, 0x78);
			return alpha && material && At<std::uint16_t>(alpha, 0x30) & 0x200 ? At<const void*>(material, 0x48) : nullptr;
		}
		static bool IsLighting(const void* a_property)
		{
			// The answer belongs to the class, and there are few.
			static std::vector<std::pair<const void*, bool>> known;
			const void* const table = At<const void*>(a_property, 0);
			for (const auto& [seen, lighting] : known)
				if (seen == table)
					return lighting;
			bool lighting = false;
			for (const void* rtti = Ask(a_property, 2); rtti && !lighting; rtti = At<const void*>(rtti, 0x08))
				lighting = rtti == classes.lightingRtti;
			known.emplace_back(table, lighting);
			return lighting;
		}

		void ReadNode(Object a_object, NodeState& io_state) const
		{
			io_state.table = At<const void*>(a_object, 0);
			io_state.reference = At<const void*>(a_object, 0xF8);
			io_state.flags = At<std::uint32_t>(a_object, 0xF4) & (kNodeFlags | (preprocess ? kPreprocessFlags : 0u)) & ~(io_state.isRoot ? kHiddenFlag : 0u);
			if (io_state.isSwitch) {
				io_state.active = At<std::int32_t>(a_object, 0x12C);
				const auto kids = Kids(a_object);
				const auto* const revisions = At<const std::int32_t*>(a_object, 0x140);
				if (io_state.active >= 0 && static_cast<std::size_t>(io_state.active) < kids.size() && kids[io_state.active] && revisions)
					io_state.upToDate = revisions[io_state.active] == At<std::int32_t>(a_object, 0x134);
			}
			if (io_state.isFade)
				io_state.shown = At<float>(a_object, 0x130) > 0.0f && At<float>(a_object, 0x100) != 0.0f;
			if (io_state.isMultiBound) {
				io_state.multiBound = At<const void*>(a_object, 0x128);
				io_state.multiBoundMode = At<std::uint32_t>(a_object, 0x130);
				if (const void* const shape = io_state.multiBound ? At<const void*>(io_state.multiBound, 0x18) : nullptr)
					io_state.multiBoundBox = At<std::array<float, 8>>(shape, 0x1C);
			}
		}
		/// a_fadeNode: the one that is known to exist; another one is not looked into.
		void ReadLook(Object a_object, const void* a_fadeNode, bool a_root, Look& o_look) const
		{
			std::memset(&o_look, 0, sizeof(o_look));
			o_look.table = At<const void*>(a_object, 0);
			o_look.root = a_root;
			o_look.flags = At<std::uint32_t>(a_object, 0xF4) & (kShapeFlags | (preprocess ? kPreprocessFlags : 0u)) & ~(a_root ? kHiddenFlag : 0u);
			std::memcpy(o_look.world, static_cast<const std::uint8_t*>(a_object) + 0x7C, sizeof(o_look.world));
			o_look.bound = BoundOf(a_object);
			o_look.drawFlags = At<std::uint8_t>(a_object, 0x109);
			o_look.type = At<std::uint8_t>(a_object, 0x150);
			o_look.vertexDesc = At<std::uint64_t>(a_object, 0x148);
			o_look.triangles = At<std::uint32_t>(a_object, 0x158);
			ReadParts(a_object, o_look);
			o_look.skin = At<const void*>(a_object, 0x130);
			o_look.mesh = At<const void*>(a_object, 0x138);
			if (o_look.mesh) {
				o_look.vertices = At<const void*>(o_look.mesh, 0x00);
				o_look.indices = At<const void*>(o_look.mesh, 0x08);
			}
			o_look.alpha = At<const void*>(a_object, 0x120);
			if (o_look.alpha)
				o_look.alphaFlags = At<std::uint32_t>(o_look.alpha, 0x30) & 0x00FFFFFFu;
			const void* const property = At<const void*>(a_object, 0x128);
			o_look.property = property;
			if (!property)
				return;
			o_look.propertyFlags = At<std::uint64_t>(property, 0x38);
			o_look.lighting = IsLighting(property);
			if (!o_look.lighting)
				return;
			o_look.effect = At<const void*>(property, 0x68);
			o_look.effectOn = o_look.effect && At<const void*>(o_look.effect, 0x20) != nullptr;
			o_look.fadeNode = At<const void*>(property, 0x60);
			o_look.material = At<const void*>(property, 0x78);
			float opacity = 1.0f;
			if (o_look.fadeNode && o_look.fadeNode == a_fadeNode) {
				opacity = At<float>(a_fadeNode, 0x130);
				const auto level = At<std::uint8_t>(a_fadeNode, 0x152), state = At<std::uint8_t>(a_fadeNode, 0x153);
				if (o_look.type == 5 || o_look.type == 6)  // their walks and draws (1413302C0, 141330760, 141330240, 1413308F0)
					o_look.lod = static_cast<std::uint8_t>((level & 0x0F) | (state & 0x80) | ((state & 0x70) == 0x20 ? 0x10 : 0));
				else if (o_look.flags & 1u << 27)
					o_look.lod = static_cast<std::uint8_t>((level & 0x0F) | (state & 0x80));
			}
			if (o_look.material) {
				opacity *= At<float>(o_look.material, 0x80);
				if (o_look.alphaFlags & 0x200) {
					std::memcpy(o_look.uv, static_cast<const std::uint8_t*>(o_look.material) + 0x0C, sizeof(o_look.uv));
					o_look.clamp = At<std::int32_t>(o_look.material, 0x70);
					o_look.texture = At<const void*>(o_look.material, 0x48);
					if (const void* const data = o_look.texture ? At<const void*>(o_look.texture, 0x48) : nullptr)
						o_look.textureData = At<const void*>(data, 0x00);
				}
			}
			o_look.solid = opacity >= 1.0f;
		}
		static void ReadParts(Object a_object, Look& o_look)
		{
			switch (o_look.type) {
			case 5:
				std::memcpy(o_look.parts, static_cast<const std::uint8_t*>(a_object) + 0x160, 4 * sizeof(std::uint32_t));
				break;
			case 6:
				o_look.partsData = At<const void*>(a_object, 0x160);
				std::memcpy(o_look.parts, static_cast<const std::uint8_t*>(a_object) + 0x1D8, 8 * sizeof(std::uint32_t));
				break;
			case 7:
				o_look.partsData = At<const void*>(a_object, 0x160);
				o_look.parts[0] = At<std::uint32_t>(a_object, 0x168);
				break;
			case 8:
				o_look.partsData = At<const void*>(a_object, 0x160);
				o_look.parts[0] = At<std::uint32_t>(a_object, 0x168);
				o_look.parts[1] = At<std::uint32_t>(a_object, 0x16C);
				o_look.parts[2] = At<std::uint16_t>(a_object, 0x170);
				if (o_look.partsData)
					for (std::uint32_t i = 0; i < std::min(o_look.parts[0], 4096u); ++i) {  // start, triangles, on, drawn, visible
						Mix(o_look.segments, static_cast<const std::uint8_t*>(o_look.partsData) + i * std::size_t{ 0x14 }, 0x11);
					}
				break;
			default:
				break;
			}
		}
		static bool Rewritten(const Look& a_look) { return RewrittenResources::Has(a_look.vertices) || RewrittenResources::Has(a_look.indices) || RewrittenResources::Has(a_look.textureData); }

		static void Mix(std::uint64_t& io_hash, const void* a_data, std::size_t a_size)
		{
			const auto* bytes = static_cast<const std::uint8_t*>(a_data);
			for (; a_size >= 8; bytes += 8, a_size -= 8)
				io_hash = std::rotl(io_hash ^ At<std::uint64_t>(bytes, 0) * 0x9E3779B97F4A7C15ull, 31) * 0xC2B2AE3D27D4EB4Full;
			if (a_size) {
				std::uint64_t rest = 0;
				std::memcpy(&rest, bytes, a_size);
				io_hash = std::rotl(io_hash ^ rest * 0x9E3779B97F4A7C15ull, 31) * 0xC2B2AE3D27D4EB4Full;
			}
		}
	};
}
